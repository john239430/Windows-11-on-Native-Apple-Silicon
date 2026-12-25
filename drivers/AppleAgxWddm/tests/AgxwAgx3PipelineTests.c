/* SPDX-License-Identifier: MIT */
/*
 * Host unit tests for KMD Wave 5:
 *   - Fix 2: Separate TA (+0x00/+0x08) vs Fragment (+0x10/+0x18) HW timestamps
 *   - Fix 3: Same-VM Depth-8 Back-to-Back On-Chip Hardware Pipelining (Option 2A)
 *
 * Exercises production core/agxw_agx3_job.c directly over an in-memory UAT +
 * minimal firmware stub (zero WDK headers, strict C11, ASan/UBSan clean).
 */
#include "agxw_agx3_compute.h"
#include "agxw_agx3_job.h"
#include "agxw_agx3_sksm.h"
#include "agxw_agx3_translate.h"
#include "agxw_agx3_uapi.h"
#include "agxw_kernel_uat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_PAGE UINT64_C(0x4000)
#define TEST_JOB_HIGH UINT64_C(0xfffffc20c1000000)
#define TEST_JOB_LOW UINT64_C(0x7000300000)
#define TEST_DESC_RING_HIGH (TEST_JOB_HIGH + UINT64_C(0x90000))
#define TEST_DESC_RING_LOW (TEST_JOB_LOW + UINT64_C(0x40000))
#define TEST_DESC_RING_BYTES ((AGXW_G17_JOB_MAX_INFLIGHT - 1u) * UINT64_C(0x8000))
#define TEST_QUEUE_HIGH UINT64_C(0xfffffc20c0000000)
#define TEST_JOB_LIST (TEST_QUEUE_HIGH + UINT64_C(0x20000))
#define TEST_ENTRY_HIGH UINT64_C(0xfffffc2000390000)
#define TEST_ENTRY_LOW UINT64_C(0x70005f0000)
#define TEST_CONTROL 0x18000u
#define TEST_OUTER_STATE 0x240u
#define TEST_OUTER_SPACING 0x10u
#define TEST_GFX_DATA_BYTES UINT64_C(0x134000)
#define TEST_REGISTRATION (0x127430u - 0x4c000u)
#define TEST_SCHEDULER_POINTERS (0x1257e0u - 0x4c000u)
#define TEST_CTX 5u
/* Submitted counts of the job's allocators: shader pool and parameter buffer. */
#define TEST_POOL_SUBMITTED 0x20000u
#define TEST_POOL_COMPLETED 0x1c054u
#define TEST_POOL_DONE 0x1234u /* what the firmware counted before a reset; one more after it */
#define TEST_PB_SUBMITTED 0x14000u

static int g_checks = 0;
static int g_failures = 0;

static void check(int ok, const char *msg)
{
    g_checks++;
    if (!ok)
    {
        fprintf(stderr, "FAIL: %s\n", msg);
        g_failures++;
    }
}

static uint32_t rd32(const uint8_t *p, size_t off)
{
    uint32_t v = 0;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static uint64_t rd64(const uint8_t *p, size_t off)
{
    uint64_t v = 0;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static void wr32(uint8_t *p, size_t off, uint32_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

static void wr64(uint8_t *p, size_t off, uint64_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

/* ---- Minimal in-memory page/memory pool for clean ASan teardown ---- */

#define MAX_ALLOCS 512u
struct alloc_rec
{
    void *raw;
    void *ptr;
    uint64_t pa;
    uint64_t bytes;
};

struct test_env
{
    struct alloc_rec allocs[MAX_ALLOCS];
    uint32_t alloc_count;
    uint64_t next_pa;
    uint64_t ticks;
    uint32_t doorbells;
    uint32_t tlbi_count;
    int auto_install_done;

    struct agxw_g17_boot boot;
    struct agxw_kernel_uat_mapper user_vm;
    struct agxw_g17_job job;

    uint8_t *gfx_data;
    uint8_t *ttbs;
    uint8_t *priv_cluster;
    uint8_t *shared_cluster;
    uint8_t *pb_table;
    uint8_t *uma_table;
    uint32_t pending_poll_reports;
    uint32_t pending_poll_frag_signals;
    /* The allocators' submitted counts as they stood at the newest doorbell. */
    uint64_t pool_at_doorbell;
    uint32_t pb_at_doorbell;
    /* The firmware's own GPU recovery (agxw_g17_job_recover). */
    int recoverable;
    int halted;
    int recover_status;    /* what the handshake returns once a halt is answered */
    int recover_stuck;     /* the queues do not follow their targets */
    uint32_t recover_again; /* resets that end in another halt */
    int recover_keep_list; /* the scheduler lists still name an ended job */
    uint32_t recoveries;
    uint32_t doorbells_at_recovery;
};

static uint8_t *env_alloc(struct test_env *e, uint64_t bytes, uint64_t *pa_out)
{
    void *raw;
    uintptr_t aligned;
    if (e->alloc_count >= MAX_ALLOCS || bytes == 0u || (bytes & (TEST_PAGE - 1u)) != 0u)
        return NULL;
    raw = malloc((size_t)bytes + (size_t)TEST_PAGE);
    if (raw == NULL)
        return NULL;
    aligned = ((uintptr_t)raw + (uintptr_t)(TEST_PAGE - 1u)) & ~(uintptr_t)(TEST_PAGE - 1u);
    memset((void *)aligned, 0, (size_t)bytes);
    e->allocs[e->alloc_count].raw = raw;
    e->allocs[e->alloc_count].ptr = (void *)aligned;
    e->allocs[e->alloc_count].pa = e->next_pa;
    e->allocs[e->alloc_count].bytes = bytes;
    e->alloc_count++;
    if (pa_out != NULL)
        *pa_out = e->next_pa;
    e->next_pa += bytes;
    return (uint8_t *)aligned;
}

static void env_free_all(struct test_env *e)
{
    for (uint32_t i = 0; i < e->alloc_count; i++)
        free(e->allocs[i].raw);
    e->alloc_count = 0;
}

static int32_t uat_alloc_page(void *ctx, uint32_t level, struct agxw_kernel_uat_page *out)
{
    struct test_env *e = (struct test_env *)ctx;
    uint64_t pa = 0;
    uint8_t *cpu;
    (void)level;
    cpu = env_alloc(e, TEST_PAGE, &pa);
    if (cpu == NULL)
        return -1;
    out->physical_address = pa;
    out->cpu_cookie = (uint64_t)(uintptr_t)cpu;
    out->platform_cookie = pa;
    return 0;
}

static void uat_free_page(void *ctx, const struct agxw_kernel_uat_page *page)
{
    (void)ctx;
    (void)page;
}

static int32_t uat_read64(void *ctx, const struct agxw_kernel_uat_page *page,
                          uint32_t offset, uint64_t *out_value)
{
    const uint8_t *p = (const uint8_t *)(uintptr_t)page->cpu_cookie;
    (void)ctx;
    if (p == NULL || offset + 8u > TEST_PAGE)
        return -1;
    *out_value = rd64(p, offset);
    return 0;
}

static int32_t uat_write64(void *ctx, const struct agxw_kernel_uat_page *page,
                           uint32_t offset, uint64_t value)
{
    uint8_t *p = (uint8_t *)(uintptr_t)page->cpu_cookie;
    (void)ctx;
    if (p == NULL || offset + 8u > TEST_PAGE)
        return -1;
    wr64(p, offset, value);
    return 0;
}

static void uat_barrier(void *ctx)
{
    (void)ctx;
}

static uint64_t boot_counter(void *ctx)
{
    struct test_env *e = (struct test_env *)ctx;
    e->ticks += 24u;
    return e->ticks;
}

static void boot_sleep_us(void *ctx, uint32_t us)
{
    struct test_env *e = (struct test_env *)ctx;
    e->ticks += (uint64_t)us * 24u;
}

static void boot_barrier(void *ctx)
{
    (void)ctx;
}

static int job_allocate(void *ctx, uint32_t purpose, uint64_t bytes,
                        struct agxw_g17_job_memory *out)
{
    struct test_env *e = (struct test_env *)ctx;
    uint64_t pa = 0;
    uint8_t *cpu;
    (void)purpose;
    cpu = env_alloc(e, bytes, &pa);
    if (cpu == NULL)
        return -1;
    out->cpu = cpu;
    out->physical = pa;
    out->bytes = bytes;
    return 0;
}

/* ---- Minimal stubs for the 7 agxw_g17_boot_* symbols called by agxw_agx3_job.c ---- */

static struct test_env *g_active_env = NULL;

int agxw_g17_boot_send_control(struct agxw_g17_boot *b, uint32_t role, uint64_t payload)
{
    struct test_env *e = g_active_env;
    (void)b;
    (void)role;
    (void)payload;
    if (e != NULL)
    {
        e->doorbells++;
        if (e->job.graph.cpu != NULL)
        {
            e->pool_at_doorbell = rd64(e->job.graph.cpu, TEST_POOL_SUBMITTED);
            e->pb_at_doorbell = rd32(e->job.graph.cpu, TEST_PB_SUBMITTED);
        }
        /* First doorbell during agxw_g17_job_open is install(): acknowledge queues 10/11. */
        if (!e->auto_install_done && e->job.queues.cpu != NULL)
        {
            static const uint8_t qids[2] = {10u, 11u};
            static const uint32_t ptr_at[2] = {0x4000u, 0xc000u};
            e->auto_install_done = 1;
            for (uint32_t s = 0; s < 2u; s++)
            {
                const size_t slot_off = TEST_REGISTRATION + (size_t)qids[s] * 0x28u;
                wr64(e->gfx_data, slot_off + 0x00u, 1u);
                wr64(e->gfx_data, slot_off + 0x08u, TEST_ENTRY_HIGH + (uint64_t)s * 0x20000u);
                wr64(e->gfx_data, slot_off + 0x10u, TEST_ENTRY_LOW + (uint64_t)s * 0x20000u);
                wr64(e->gfx_data, slot_off + 0x18u, UINT64_C(4) << 32);
                wr64(e->gfx_data, slot_off + 0x20u, s);
                wr64(e->gfx_data, TEST_SCHEDULER_POINTERS + (size_t)qids[s] * 8u,
                     TEST_QUEUE_HIGH + TEST_CONTROL);
                wr32(e->job.queues.cpu, ptr_at[s] + 0x00u, 1u);
                wr32(e->job.queues.cpu, ptr_at[s] + 0x30u, 1u);
            }
            wr32(e->job.queues.cpu, TEST_CONTROL, 0x00040100u);
            wr64(e->job.queues.cpu, TEST_CONTROL + 0x12u,
                 (UINT64_C(1) << 10) | (UINT64_C(1) << 11));
            wr32(e->priv_cluster, TEST_OUTER_STATE + 0u * TEST_OUTER_SPACING, e->job.outer_head);
            wr32(e->priv_cluster, TEST_OUTER_STATE + 1u * TEST_OUTER_SPACING, e->job.outer_head);
        }
    }
    return 0;
}

int agxw_g17_boot_poll(struct agxw_g17_boot *b)
{
    if (b != NULL && g_active_env != NULL)
    {
        if (g_active_env->pending_poll_reports != 0u)
        {
            b->trace.reports_drained += g_active_env->pending_poll_reports;
            g_active_env->pending_poll_reports = 0u;
        }
        if (g_active_env->pending_poll_frag_signals != 0u)
        {
            b->signalled[0] |= (UINT64_C(1) << 10) | (UINT64_C(1) << 11);
            g_active_env->pending_poll_frag_signals = 0u;
        }
        if (g_active_env->halted)
            return AGXW_G17_BOOT_ERR_REPORT;
    }
    return 0;
}

int agxw_g17_boot_recoverable(const struct agxw_g17_boot *b)
{
    return b != NULL && !b->faulted && g_active_env != NULL && g_active_env->recoverable;
}

int agxw_g17_boot_recovery_pending(const struct agxw_g17_boot *b)
{
    return b != NULL && g_active_env != NULL && g_active_env->halted;
}

struct agxw_g17_recovery_event *agxw_g17_boot_recovery_event(struct agxw_g17_boot *b)
{
    if (b == NULL || b->recovery_log.count == 0u)
        return NULL;
    return &b->recovery_log.events[(b->recovery_log.count - 1u) % AGXW_G17_RECOVERY_LOG_EVENTS];
}

static void recovery_event(struct agxw_g17_boot *b, uint32_t kind)
{
    struct agxw_g17_recovery_event *event;
    b->recovery_log.count++;
    event = agxw_g17_boot_recovery_event(b);
    memset(event, 0, sizeof(*event));
    event->ordinal = b->recovery_log.count;
    event->kind = kind;
}

void agxw_g17_boot_recovery_no_halt(struct agxw_g17_boot *b)
{
    if (agxw_g17_boot_recoverable(b))
        recovery_event(b, AGXW_G17_RECOVERY_EVENT_NO_HALT);
}

/* The firmware's side: with the host's targets published it resets the GPU and
 * leaves every queue at its target, its kicks consumed. */
int agxw_g17_boot_recover(struct agxw_g17_boot *b, void (*on_halted)(void *ctx), void *ctx)
{
    static const uint32_t ptr_at[2] = {0x4000u, 0xc000u};
    struct test_env *e = g_active_env;
    if (b == NULL || e == NULL || !e->recoverable || !e->halted)
        return AGXW_G17_BOOT_ERR_BUSY;
    e->recoveries++;
    e->doorbells_at_recovery = e->doorbells;
    recovery_event(b, AGXW_G17_RECOVERY_EVENT_HALT);
    wr64(e->job.graph.cpu, TEST_POOL_COMPLETED, TEST_POOL_DONE);
    on_halted(ctx);
    wr64(e->job.graph.cpu, TEST_POOL_COMPLETED, TEST_POOL_DONE + 1u);
    if (e->recover_status != 0)
        return e->recover_status;
    if (e->recover_again != 0u)
    {
        e->recover_again--;
        return 0;
    }
    e->halted = 0;
    if (e->recover_stuck)
        return 0;
    if (e->job.graphics_ready)
    {
        for (uint32_t s = 0; s < 2u; s++)
        {
            const uint32_t target = rd32(e->job.queues.cpu, ptr_at[s] + 0x50u);
            wr32(e->job.queues.cpu, ptr_at[s] + 0x00u, target);
            wr32(e->job.queues.cpu, ptr_at[s] + 0x30u, target);
        }
        wr64(e->job.job_list.cpu, 0u, e->recover_keep_list ? TEST_JOB_HIGH + 0x8100u : 0u);
        wr64(e->job.job_list.cpu, 8u, e->recover_keep_list ? TEST_JOB_HIGH + 0x8100u : TEST_JOB_LIST);
    }
    if (e->job.compute_installed)
    {
        uint8_t *g = e->job.compute_graph.cpu;
        const uint32_t target = rd32(g, AGXW_G17_COMPUTE_POINTERS + 0x50u);
        wr32(g, AGXW_G17_COMPUTE_POINTERS + 0x00u, target);
        wr32(g, AGXW_G17_COMPUTE_POINTERS + 0x30u, target);
        wr64(e->job.compute_list.cpu, 0u, e->recover_keep_list ? UINT64_C(0xdeadbeef) : 0u);
        wr64(e->job.compute_list.cpu, 8u, AGXW_G17_COMPUTE_LIST);
    }
    wr32(e->priv_cluster, TEST_OUTER_STATE + 0u * TEST_OUTER_SPACING, e->job.outer_head);
    wr32(e->priv_cluster, TEST_OUTER_STATE + 1u * TEST_OUTER_SPACING, e->job.outer_head);
    return 0;
}

void agxw_g17_boot_sleep(struct agxw_g17_boot *b, uint32_t us)
{
    if (b != NULL && b->ops.sleep_us != NULL)
        b->ops.sleep_us(b->ops.context, us);
}

void agxw_g17_boot_invalidate(struct agxw_g17_boot *b)
{
    (void)b;
    if (g_active_env != NULL)
        g_active_env->tlbi_count++;
}

void agxw_g17_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    (void)status;
    (void)detail;
    if (b != NULL)
        b->faulted = 1;
}

int agxw_g17_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1)
{
    (void)b;
    (void)ctx;
    (void)ttb0;
    (void)ttb1;
    return 0;
}

void agxw_g17_boot_read_live(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    (void)b;
    if (out != NULL)
        memset(out, 0, sizeof(*out));
}

int agxw_g17_boot_read_context(const struct agxw_g17_boot *b, uint32_t ctx, uint64_t out[2])
{
    (void)b;
    (void)ctx;
    if (out != NULL)
    {
        out[0] = 0u;
        out[1] = 0u;
    }
    return 0;
}

void agxw_g17_boot_invalidate_asid(struct agxw_g17_boot *b, uint32_t asid)
{
    (void)b;
    (void)asid;
}

int agxw_g17_boot_m5_host_port_render(struct agxw_g17_boot *boot, uint8_t frag_qid,
                                      uint64_t frag_va, uint8_t ta_qid, uint64_t ta_va,
                                      uint8_t priority, int configured)
{
    (void)boot;
    (void)frag_qid;
    (void)frag_va;
    (void)ta_qid;
    (void)ta_va;
    (void)priority;
    (void)configured;
    return 0;
}

int agxw_g17_boot_m5_host_port_compute(struct agxw_g17_boot *boot, uint8_t qid, uint64_t va,
                                       uint8_t priority, int configure)
{
    (void)boot;
    (void)qid;
    (void)va;
    (void)priority;
    (void)configure;
    return 0;
}

int agxw_g17_boot_m5_host_port_advance(struct agxw_g17_boot *boot, uint8_t qid)
{
    (void)boot;
    (void)qid;
    return 0;
}

uint64_t agxw_g17_initdata_doorbell(uint64_t va, int *valid)
{
    (void)va;
    if (valid != NULL)
        *valid = 0;
    return 0u;
}

/* ---- Build a valid drm_asahi_cmd_render payload ---- */

static void build_render_cmd(uint8_t out[AGXW_G17_UAPI_RENDER_SIZE], uint16_t width,
                             uint16_t height, uint16_t layers, uint8_t samples, uint64_t vdm_va)
{
    memset(out, 0, AGXW_G17_UAPI_RENDER_SIZE);
    /* vdm_base @ 0x08, scissor_base @ 0x30, depth_bias_base @ 0x38 */
    wr64(out, 0x08u, vdm_va);
    wr64(out, 0x30u, UINT64_C(0x1000180000));
    wr64(out, 0x38u, UINT64_C(0x10002d8000));
    /* width @ 0x94, height @ 0x96, layers @ 0x98, utile_w @ 0x9c, utile_h @ 0x9d, samples @ 0x9e, sample_size @ 0x9f */
    out[0x94u] = (uint8_t)(width & 0xffu);
    out[0x95u] = (uint8_t)(width >> 8);
    out[0x96u] = (uint8_t)(height & 0xffu);
    out[0x97u] = (uint8_t)(height >> 8);
    out[0x98u] = (uint8_t)(layers & 0xffu);
    out[0x99u] = (uint8_t)(layers >> 8);
    out[0x9cu] = 32u;
    out[0x9du] = 32u;
    out[0x9eu] = samples;
    out[0x9fu] = 8u;
    /* Programs in USC exec window (0x10000000000 + offset): bg/eot/pbg/peot @ 0xa8..0xc0 */
    wr32(out, 0xa8u, 0x170000u);
    wr32(out, 0xb0u, 0x170400u);
    wr32(out, 0xb8u, 0x170000u);
    wr32(out, 0xc0u, 0x170400u);
}

static int map_user_page(struct test_env *e, uint64_t va)
{
    static const struct ntasi_agx_uat_prot rw = {1, 2, 1, 0, 2, 0, 1};
    struct ntasi_agx_uat_path_snapshot journal[1];
    uint64_t pa = 0;
    if (env_alloc(e, TEST_PAGE, &pa) == NULL)
        return -1;
    return agxw_kernel_uat_map_pages(&e->user_vm, va, &pa, 1u, &rw, journal, 1u);
}

static int setup_env(struct test_env *e)
{
    static const struct ntasi_agx_uat_params geom = {42, 42};
    struct agxw_kernel_uat_ops uops = {e, uat_alloc_page, uat_free_page,
                                       uat_read64, uat_write64, uat_barrier, NULL};
    struct agxw_kernel_uat_page kroot0, kroot1, uroot, uempty;
    uint64_t pa;

    memset(e, 0, sizeof(*e));
    e->next_pa = UINT64_C(0x800000000);
    g_active_env = e;

    /* Allocate firmware/boot views. */
    e->gfx_data = env_alloc(e, TEST_GFX_DATA_BYTES, &pa);
    e->ttbs = env_alloc(e, TEST_PAGE, &pa);
    e->priv_cluster = env_alloc(e, UINT64_C(0x20000), &pa);
    e->shared_cluster = env_alloc(e, UINT64_C(0x20000), &pa);
    e->pb_table = env_alloc(e, TEST_PAGE, &pa);
    e->uma_table = env_alloc(e, TEST_PAGE, &pa);
    if (!e->gfx_data || !e->ttbs || !e->priv_cluster || !e->shared_cluster ||
        !e->pb_table || !e->uma_table)
        return -1;

    /* Configure kernel UAT mapper (42/42 over lower + upper firmware VA space). */
    if (uat_alloc_page(e, 0u, &kroot0) != 0 || uat_alloc_page(e, 0u, &kroot1) != 0)
        return -1;
    agxw_kernel_uat_init(&e->boot.mapper, &uops);
    if (agxw_kernel_uat_configure_geometry(&e->boot.mapper, &kroot0, &kroot1,
                                           0u, UINT64_MAX - (TEST_PAGE - 1u),
                                           &geom) != 0)
        return -1;

    /* Configure user VM mapper (42/42). */
    if (uat_alloc_page(e, 0u, &uroot) != 0 || uat_alloc_page(e, 0u, &uempty) != 0)
        return -1;
    agxw_kernel_uat_init(&e->user_vm, &uops);
    if (agxw_kernel_uat_configure_geometry(&e->user_vm, &uroot, &uempty,
                                           UINT64_C(0x4000), (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                           &geom) != 0)
        return -1;

    /* Map client buffers named by build_render_cmd() into user_vm. */
    if (map_user_page(e, UINT64_C(0x1000100000)) != 0 ||
        map_user_page(e, UINT64_C(0x1000104000)) != 0 ||
        map_user_page(e, UINT64_C(0x1000180000)) != 0 ||
        map_user_page(e, UINT64_C(0x10002d8000)) != 0 ||
        map_user_page(e, UINT64_C(0x10000170000)) != 0)
        return -1;

    /* Populate running boot state for agxw_g17_job_open(). */
    e->boot.running = 1;
    e->boot.ticks_per_us = 24u;
    e->boot.trace.stage = AGXW_G17_STAGE_RUNNING;
    e->boot.ops.context = e;
    e->boot.ops.counter = boot_counter;
    e->boot.ops.sleep_us = boot_sleep_us;
    e->boot.ops.barrier = boot_barrier;
    e->boot.config.uat_ops = uops;
    e->boot.config.regions[AGXW_G17_REGION_DATA_GFX].cpu = e->gfx_data;
    e->boot.config.regions[AGXW_G17_REGION_DATA_GFX].size = TEST_GFX_DATA_BYTES;
    e->boot.config.regions[AGXW_G17_REGION_TTBS].cpu = e->ttbs;
    e->boot.config.regions[AGXW_G17_REGION_TTBS].size = TEST_PAGE;
    e->boot.graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu = e->priv_cluster;
    e->boot.graph.buffers[AGXW_G17_SHARED_CLUSTER].cpu = e->shared_cluster;
    e->boot.graph.buffers[AGXW_G17_PB_DESCRIPTOR].cpu = e->pb_table;
    e->boot.graph.buffers[AGXW_G17_UMA_DESCRIPTOR].cpu = e->uma_table;

    /* Publish TTBAT[TEST_CTX] for our external VM. */
    wr64(e->ttbs, (size_t)TEST_CTX * 16u, uroot.physical_address | 1u | ((uint64_t)TEST_CTX << 48));
    wr64(e->ttbs, (size_t)TEST_CTX * 16u + 8u,
         uempty.physical_address | 1u | ((uint64_t)TEST_CTX << 48));
    return 0;
}

/* Every render counts two shader pool stages and one parameter buffer use, every
 * dispatch one stage, and the newest doorbell already saw them. */
static int submissions_counted(const struct test_env *e, uint32_t renders, uint32_t dispatches)
{
    const uint64_t pool = 2u * (uint64_t)renders + dispatches;
    return rd64(e->job.graph.cpu, TEST_POOL_SUBMITTED) == pool && e->pool_at_doorbell == pool &&
           rd32(e->job.graph.cpu, TEST_PB_SUBMITTED) == renders && e->pb_at_doorbell == renders;
}

/* Simulate firmware completing generation `gen`.
 * If `drain_to_idle` is 0, keep JOB_LIST non-empty and outer/inner behind
 * to verify pipelined retirement while later generations remain active. */
static void fw_complete_gen(struct test_env *e, uint32_t gen, int drain_to_idle,
                            uint64_t ta_start, uint64_t ta_end,
                            uint64_t frag_start, uint64_t frag_end)
{
    const uint32_t slot = (gen - 1u) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u);
    const size_t sched = 0x8000u + (size_t)slot * 0x400u;
    const size_t ts = 0x38000u + (size_t)slot * 0x20u;
    const uint32_t stamp = gen * 0x100u;
    static const uint32_t ptr_at[2] = {0x4000u, 0xc000u};

    wr64(e->job.graph.cpu, ts + 0u, ta_start);
    wr64(e->job.graph.cpu, ts + 8u, ta_end);
    wr64(e->job.graph.cpu, ts + 16u, frag_start);
    wr64(e->job.graph.cpu, ts + 24u, frag_end);

    wr32(e->job.graph.cpu, sched + 0x0cu, 2u); /* completed = 2 */
    wr32(e->job.graph.cpu, sched + 0x94u, 0u); /* linked = 0 */
    /* Wave 5C: per-slot STAMPS_A (STAMPS_A + slot * 0x100 + queue_id * 4). */
    wr32(e->job.signals.cpu, 0x4000u + (size_t)slot * 0x100u + 10u * 4u, stamp);
    wr32(e->job.signals.cpu, 0x4000u + (size_t)slot * 0x100u + 11u * 4u, stamp);
    /* STAMPS_B stays 0, matching real 25G76 firmware! */

    if (drain_to_idle)
    {
        const uint32_t head = agxw_g17_graphics_pointer_head(gen);
        wr64(e->job.job_list.cpu, 0u, 0u);
        wr64(e->job.job_list.cpu, 8u, TEST_JOB_LIST);
        wr32(e->priv_cluster, TEST_OUTER_STATE + 0u * TEST_OUTER_SPACING, e->job.outer_head);
        wr32(e->priv_cluster, TEST_OUTER_STATE + 1u * TEST_OUTER_SPACING, e->job.outer_head);
        for (uint32_t s = 0; s < 2u; s++)
        {
            wr32(e->job.queues.cpu, ptr_at[s] + 0x00u, head);
            wr32(e->job.queues.cpu, ptr_at[s] + 0x30u, head);
        }
    }
    else
    {
        /* Simulate newer pipelined work still linked in JOB_LIST. */
        wr64(e->job.job_list.cpu, 0u, TEST_JOB_HIGH + 0x8100u);
        wr64(e->job.job_list.cpu, 8u, TEST_JOB_HIGH + 0x8100u);
    }

    e->boot.signalled[0] |= (UINT64_C(1) << 10) | (UINT64_C(1) << 11);
    e->boot.trace.reports_drained++;
}

static void test_memory_plan(void)
{
    struct agxw_g17_job_request plan[AGXW_G17_JOB_PLAN_MAX];
    uint32_t n_def, n_max;
    int found_ring = 0;

    n_def = agxw_g17_job_memory_plan_ex(256u, 256u, 1u, 32u, 32u,
                                        AGXW_G17_JOB_PB_BLOCKS_DEFAULT, plan,
                                        AGXW_G17_JOB_PLAN_MAX);
    check(n_def > 0u && n_def <= AGXW_G17_JOB_PLAN_MAX, "default memory plan fits");
    for (uint32_t i = 0; i < n_def; i++)
    {
        if (plan[i].purpose == AGXW_G17_JOB_MEM_KERNEL && plan[i].bytes == TEST_DESC_RING_BYTES)
            found_ring = 1;
    }
    check(found_ring, "memory plan includes descriptor ring");

    n_max = agxw_g17_job_memory_plan_ex(256u, 256u, 1u, 32u, 32u,
                                        AGXW_G17_JOB_PB_BLOCKS_MAX, plan,
                                        AGXW_G17_JOB_PLAN_MAX);
    check(n_max > n_def && n_max <= AGXW_G17_JOB_PLAN_MAX,
          "max-PB memory plan still fits within AGXW_G17_JOB_PLAN_MAX");
}

static void test_pipeline_depth2_depth4_depth8(void)
{
    struct test_env *e = (struct test_env *)calloc(1u, sizeof(*e));
    struct agxw_g17_job_ops jops;
    struct agxw_g17_job_vm vm;
    uint8_t cmd_same[AGXW_G17_UAPI_RENDER_SIZE];
    uint8_t cmd_same2[AGXW_G17_UAPI_RENDER_SIZE];
    uint8_t cmd_diff_geom[AGXW_G17_UAPI_RENDER_SIZE];
    uint8_t cmd_diff_msaa[AGXW_G17_UAPI_RENDER_SIZE];
    uint64_t tag = 0;
    uint64_t ta_s = 0, ta_e = 0, fr_s = 0, fr_e = 0;
    int r;

    check(e != NULL, "allocated test_env");
    if (e == NULL)
        return;
    check(setup_env(e) == 0, "setup_env succeeded");

    build_render_cmd(cmd_same, 256u, 256u, 1u, 1u, UINT64_C(0x1000100000));
    build_render_cmd(cmd_same2, 256u, 256u, 1u, 1u, UINT64_C(0x1000104000));
    build_render_cmd(cmd_diff_geom, 512u, 256u, 1u, 1u, UINT64_C(0x1000100000));
    build_render_cmd(cmd_diff_msaa, 256u, 256u, 1u, 2u, UINT64_C(0x1000100000));

    memset(&jops, 0, sizeof(jops));
    jops.context = e;
    jops.allocate = job_allocate;

    vm.mapper = &e->user_vm;
    vm.context = TEST_CTX;
    vm.ttb0 = rd64(e->ttbs, (size_t)TEST_CTX * 16u);
    vm.ttb1 = rd64(e->ttbs, (size_t)TEST_CTX * 16u + 8u);

    /* Open job (installs queues 10/11, allocates desc_ring). */
    r = agxw_g17_job_open(&e->job, &e->boot, &jops, e->gfx_data, &vm, cmd_same, sizeof(cmd_same));
    check(r == 0, "agxw_g17_job_open succeeded");
    if (r != 0)
    {
        fprintf(stderr, "agxw_g17_job_open failed: r=%d stage=%u status=%d detail=0x%llx tr=%d\n",
                r, e->job.trace.failed_stage, e->job.trace.status,
                (unsigned long long)e->job.trace.detail, e->job.refusal.translate_status);
        env_free_all(e);
        free(e);
        return;
    }
    check(e->job.desc_ring.cpu != NULL && e->job.desc_ring.bytes == TEST_DESC_RING_BYTES,
          "desc_ring allocated");
    check(submissions_counted(e, 1u, 0u), "gen 1 counted on both allocators before the install doorbell");
    {
        uint64_t pa_hi = 0, pte_hi = 0, pa_lo = 0, pte_lo = 0;
        check(agxw_kernel_uat_translate(&e->boot.mapper, TEST_DESC_RING_HIGH, &pa_hi, &pte_hi) == 0 &&
                  agxw_kernel_uat_translate(&e->boot.mapper, TEST_DESC_RING_LOW, &pa_lo, &pte_lo) == 0 &&
                  pa_hi == pa_lo && pa_hi == e->job.desc_ring.physical,
              "desc_ring high and low aliases map identical backing");
    }

    /* Fix 2: Gen 1 descriptors separate TA (+0x00/+0x08) and Frag (+0x10/+0x18) timestamps. */
    check(rd64(e->job.graph.cpu, 0x08feu) == TEST_JOB_HIGH + 0x38000u &&
              rd64(e->job.graph.cpu, 0x0906u) == TEST_JOB_HIGH + 0x38008u &&
              rd64(e->job.graph.cpu, 0x4000u + 0x2198u) == TEST_JOB_HIGH + 0x38010u &&
              rd64(e->job.graph.cpu, 0x4000u + 0x21a0u) == TEST_JOB_HIGH + 0x38018u,
          "gen 1 separates TA (+0x00/+0x08) and Frag (+0x10/+0x18) timestamps");

    /* Gen 1 runs solo (must retire before pipelining is permitted). */
    r = agxw_g17_job_submit(&e->job, NULL, 0u, 0x1001u, NULL);
    check(r == 0 && e->job.inflight_count == 1u && e->job.inflight_generation == 1u,
          "gen 1 submitted solo");
    check(submissions_counted(e, 1u, 0u), "gen 1 is counted once");
    check(agxw_g17_job_can_pipeline(&e->job, cmd_same, sizeof(cmd_same)) == 0,
          "cannot pipeline behind gen 1 before gen 1 retires");

    fw_complete_gen(e, 1u, 1, 1000u, 1450u, 1500u, 2900u);
    r = agxw_g17_job_service(&e->job, &tag);
    check(r == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1001u && e->job.inflight_count == 0u &&
              e->job.generation == 1u && e->job.succeeded == 1u,
          "gen 1 retired cleanly");
    check(agxw_g17_job_read_timestamps(&e->job, 1u, &ta_s, &ta_e, &fr_s, &fr_e) == 1 &&
              ta_s == 1000u && ta_e == 1450u && fr_s == 1500u && fr_e == 2900u,
          "gen 1 read_timestamps returns distinct TA and Frag intervals");
    check(agxw_g17_job_retirement_proven(&e->job) == 1, "gen 1 idle retirement proven");

    /* ---- Depth-4 same-VM pipelining: Gen 2 (idle) + Gen 3, 4, 5 (pipelined) ---- */
    r = agxw_g17_job_prepare_graphics(&e->job, cmd_same, sizeof(cmd_same));
    check(r == 0, "prepare_graphics gen 2 succeeded");
    r = agxw_g17_job_submit(&e->job, cmd_same, sizeof(cmd_same), 0x1002u, NULL);
    check(r == 0 && e->job.inflight_count == 1u && e->job.inflight_generation == 2u &&
              e->job.submitted_generation == 2u,
          "gen 2 submitted to slot 1");
    check(submissions_counted(e, 2u, 0u), "gen 2 counted on both allocators");

    /* Geometry-mismatch and split-mode refusal checks while in flight. */
    check(agxw_g17_job_can_pipeline(&e->job, cmd_same2, sizeof(cmd_same2)) == 1,
          "can_pipeline accepts matching geometry while gen 2 is in flight");
    check(agxw_g17_job_can_pipeline(&e->job, cmd_diff_geom, sizeof(cmd_diff_geom)) == 0,
          "can_pipeline refuses width mismatch");
    check(agxw_g17_job_can_pipeline(&e->job, cmd_diff_msaa, sizeof(cmd_diff_msaa)) == 0,
          "can_pipeline refuses MSAA utile_config mismatch");
    e->job.ops.split_delay_us = 10u;
    check(agxw_g17_job_can_pipeline(&e->job, cmd_same2, sizeof(cmd_same2)) == 0,
          "can_pipeline refuses split mode");
    e->job.ops.split_delay_us = 0u;

    /* Submit Gen 3, 4, 5 back-to-back WITHOUT retiring Gen 2 or draining outer ring! */
    for (uint32_t gen = 3u; gen <= 5u; gen++)
    {
        const uint8_t *cmd = (gen & 1u) ? cmd_same2 : cmd_same;
        r = agxw_g17_job_prepare_graphics(&e->job, cmd, AGXW_G17_UAPI_RENDER_SIZE);
        check(r == 0, "pipelined prepare_graphics succeeded");
        r = agxw_g17_job_submit(&e->job, cmd, AGXW_G17_UAPI_RENDER_SIZE, 0x1000u + gen, NULL);
        check(r == 0, "pipelined submit succeeded");
    }
    check(e->job.inflight_count == 4u && e->job.inflight_generation == 2u &&
              e->job.submitted_generation == 5u,
          "depth-4 pipeline holds generations 2..5 in FIFO order");

    /* Verify SKSM explicit Frag(N-1) barrier on pipelined TA(3..5), NOT on idle TA(2). */
    for (uint32_t gen = 2u; gen <= 5u; gen++)
    {
        const uint32_t slot = (gen - 1u) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u);
        const size_t entry_off = (gen & 255u) * AGXW_G17_SKSM_ENTRY_BYTES;
        const uint8_t *ta_ent = e->job.entries[0].cpu + entry_off;
        const uint32_t valid = rd32(ta_ent, 0x20u);
        const uint64_t dep0 = rd64(ta_ent, 0x28u);
        const uint64_t dep1 = rd64(ta_ent, 0x30u);
        const uint64_t kinds = rd64(ta_ent, 0x180u);
        const uint64_t want_ta_hi =
            slot == 0u ? TEST_JOB_HIGH : TEST_DESC_RING_HIGH + (uint64_t)(slot - 1u) * 0x8000u;
        const uint64_t want_ta_lo =
            slot == 0u ? TEST_JOB_LOW : TEST_DESC_RING_LOW + (uint64_t)(slot - 1u) * 0x8000u;
        const uint64_t rce0_addr = (rd64(ta_ent, 0x150u) & ((UINT64_C(1) << 38) - 1u)) << 5;
        const uint8_t *desc = e->job.desc_ring.cpu + (size_t)(slot - 1u) * 0x8000u;

        check(rd64(ta_ent, 0x10u) == want_ta_hi && rce0_addr == want_ta_lo + 0x60u,
              "SKSM TA entry points to distinct per-slot descriptor high/low VAs");
        if (gen == 2u)
        {
            check(valid == 0x1u && dep0 == ((UINT64_C(10) << 40) | 1u) && kinds == 0x1u,
                  "idle TA(2) has only implicit TA(1) predecessor");
        }
        else
        {
            check(valid == 0x3u && dep0 == ((UINT64_C(11) << 40) | (gen - 1u)) &&
                      dep1 == ((UINT64_C(10) << 40) | (gen - 1u)) && kinds == 0x5u,
                  "pipelined TA(N) encodes explicit {queue 11, N-1, kind=1} barrier");
        }
        /* Per-slot separated timestamps and per-slot STAMPS_A/B in desc_ring. */
        check(rd64(desc, 0x08feu) == TEST_JOB_HIGH + 0x38000u + (uint64_t)slot * 0x20u &&
                  rd64(desc, 0x4000u + 0x2198u) ==
                      TEST_JOB_HIGH + 0x38000u + (uint64_t)slot * 0x20u + 16u,
              "per-slot descriptor encodes slot-indexed separate TA and Frag timestamps");
        check(rd64(desc, 0x08a6u) ==
                      TEST_JOB_HIGH + 0x80000u + 0x4000u + (uint64_t)slot * 0x100u + 10u * 4u &&
                  rd64(desc, 0x4000u + 0x2140u) ==
                      TEST_JOB_HIGH + 0x80000u + 0x4000u + (uint64_t)slot * 0x100u + 11u * 4u,
              "per-slot descriptor encodes isolated per-slot STAMPS_A pointers");
    }

    /* Before Gen 2 completes: service must return PENDING. */
    r = agxw_g17_job_service(&e->job, &tag);
    check(r == AGXW_G17_JOB_SERVICE_PENDING, "service returns PENDING while Gen 2 runs");

    /* Complete Gen 2 ONLY while Gen 3..5 remain active in JOB_LIST. */
    fw_complete_gen(e, 2u, 0, 2000u, 2300u, 2400u, 4400u);
    r = agxw_g17_job_service(&e->job, &tag);
    check(r == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1002u && e->job.inflight_count == 3u &&
              e->job.inflight_generation == 3u && e->job.generation == 2u &&
              e->job.succeeded == 0u,
          "Gen 2 retires pipelined while Gen 3..5 stay active");
    check(agxw_g17_job_generation_retired_proven(&e->job, 2u) == 1 &&
              agxw_g17_job_retirement_proven(&e->job) == 0,
          "Gen 2 per-gen proof holds while full idle proof stays false");
    check(agxw_g17_job_needs_settle(&e->job) == 0,
          "needs_settle is 0 for still-running Gen 3 despite preserved signalled[0]");
    /* Wave 5D regression: unrelated GFX1 perf reports (reports_drained++) must
     * NOT spuriously trigger needs_settle() while Gen 3 runs. */
    e->pending_poll_reports = 1u;
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_PENDING &&
              agxw_g17_job_needs_settle(&e->job) == 0,
          "GFX1 perf report does not spuriously trigger needs_settle");
    /* TA-only stamp for Gen 3 must also NOT trigger needs_settle before Fragment completes. */
    wr32(e->job.signals.cpu, 0x4000u + 2u * 0x100u + 10u * 4u, 3u * 0x100u);
    check(agxw_g17_job_needs_settle(&e->job) == 0,
          "TA-only stamp on Gen 3 does not spuriously trigger needs_settle");
    /* Late GFX0 queue-11 mailbox reports (even multiple) arriving while Gen 3's
     * own hardware fragment stamps/completed have not landed MUST NOT trigger
     * needs_settle() — preventing 50 us DeviceLock spins and 250 us timer storms! */
    e->pending_poll_frag_signals = 2u;
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_PENDING &&
              agxw_g17_job_needs_settle(&e->job) == 0,
          "late GFX0 frag signals do not spuriously trigger needs_settle before Gen 3 stamps land");
    /* Once Gen 3's own hardware fragment stamp STAMPS_A[slot 2][11] lands (even
     * before STAMPS_B / completed == 2 settle), needs_settle() MUST return 1! */
    wr32(e->job.signals.cpu, 0x4000u + 2u * 0x100u + 11u * 4u, 3u * 0x100u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_PENDING &&
              agxw_g17_job_needs_settle(&e->job) == 1,
          "Gen 3 hardware fragment STAMPS_A activates needs_settle while STAMPS_B/completed settle");
    check(agxw_g17_job_read_timestamps(&e->job, 2u, &ta_s, &ta_e, &fr_s, &fr_e) == 1 &&
              ta_s == 2000u && ta_e == 2300u && fr_s == 2400u && fr_e == 4400u,
          "Gen 2 timestamps read accurately from slot 1");
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_PENDING,
          "Gen 3 stays PENDING until hardware completes it");

    /* Batch-complete Gen 3 AND Gen 4 together while Gen 5 stays active. */
    fw_complete_gen(e, 3u, 0, 3000u, 3250u, 3300u, 5300u);
    fw_complete_gen(e, 4u, 0, 4000u, 4200u, 4250u, 6250u);
    r = agxw_g17_job_service(&e->job, &tag);
    check(r == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1003u && e->job.inflight_count == 2u,
          "Gen 3 retires from coalesced batch");
    r = agxw_g17_job_service(&e->job, &tag);
    check(r == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1004u && e->job.inflight_count == 1u,
          "Gen 4 retires immediately in same coalesced batch");
    check(agxw_g17_job_read_timestamps(&e->job, 3u, &ta_s, &ta_e, &fr_s, &fr_e) == 1 &&
              ta_e - ta_s == 250u && fr_e - fr_s == 2000u,
          "Gen 3 separate TA/Frag deltas intact");
    check(agxw_g17_job_read_timestamps(&e->job, 4u, &ta_s, &ta_e, &fr_s, &fr_e) == 1 &&
              ta_e - ta_s == 200u && fr_e - fr_s == 2000u,
          "Gen 4 separate TA/Frag deltas intact");

    /* Gen 5 (last in-flight slot): non-empty JOB_LIST MUST keep it PENDING (full idle proof). */
    fw_complete_gen(e, 5u, 0, 5000u, 5100u, 5150u, 7150u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_PENDING,
          "last in-flight generation requires full idle JOB_LIST/outer/inner");
    check(agxw_g17_job_needs_settle(&e->job) == 1,
          "needs_settle activates when last slot completed==2/stamps landed");

    /* Now drain JOB_LIST/outer/inner to idle -> Gen 5 retires and job returns to idle. */
    fw_complete_gen(e, 5u, 1, 5000u, 5100u, 5150u, 7150u);
    r = agxw_g17_job_service(&e->job, &tag);
    check(r == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1005u && e->job.inflight_count == 0u &&
              e->job.generation == 5u && e->job.succeeded == 1u,
          "Gen 5 drains pipeline cleanly to idle");
    check(agxw_g17_job_retirement_proven(&e->job) == 1 &&
              agxw_g17_job_handoff_ready(&e->job) == 1,
          "idle retirement_proven and handoff_ready both hold after drain");

    /* ---- Full-depth wraparound (Gen 6..5+MAX_INFLIGHT -> wraps slot 0 at Gen MAX_INFLIGHT+1) ---- */
    {
        const uint32_t wrap_start = 6u;
        const uint32_t wrap_end = wrap_start + AGXW_G17_JOB_MAX_INFLIGHT - 1u;
        const uint32_t wrap_slot0_gen = AGXW_G17_JOB_MAX_INFLIGHT + 1u;
        for (uint32_t gen = wrap_start; gen <= wrap_end; gen++)
        {
            r = agxw_g17_job_prepare_graphics(&e->job, cmd_same, sizeof(cmd_same));
            check(r == 0, "full-depth prepare_graphics succeeded");
            r = agxw_g17_job_submit(&e->job, cmd_same, sizeof(cmd_same), 0x1000u + gen, NULL);
            check(r == 0, "full-depth submit succeeded");
        }
        check(e->job.inflight_count == AGXW_G17_JOB_MAX_INFLIGHT &&
                  e->job.inflight_generation == wrap_start &&
                  e->job.submitted_generation == wrap_end,
              "full-depth pipeline filled all slots across slot-0 wraparound");
        /* Slot 0 (Gen MAX_INFLIGHT+1) lives in j->graph.cpu and has explicit Frag(MAX_INFLIGHT) barrier! */
        {
            const uint8_t *ta_wrap =
                e->job.entries[0].cpu + wrap_slot0_gen * AGXW_G17_SKSM_ENTRY_BYTES;
            check(rd64(ta_wrap, 0x10u) == TEST_JOB_HIGH &&
                      rd64(ta_wrap, 0x28u) == ((UINT64_C(11) << 40) | (wrap_slot0_gen - 1u)),
                  "wrapped slot-0 gen reuses slot 0 in graph with explicit Frag(N-1) barrier");
        }
        /* (MAX_INFLIGHT+1)th in-flight submit must be refused cleanly without faulting. */
        check(agxw_g17_job_can_pipeline(&e->job, cmd_same, sizeof(cmd_same)) == 0,
              "can_pipeline refuses when pipeline ring is full");
        check(agxw_g17_job_submit(&e->job, cmd_same, sizeof(cmd_same), 0x1000u + wrap_end + 1u,
                                  NULL) == AGXW_G17_JOB_ERR_STATE &&
                  !e->job.faulted,
              "overflow submit refused without faulting live pipeline");

        /* Drain wrap_start..wrap_end in FIFO order. */
        for (uint32_t gen = wrap_start; gen <= wrap_end; gen++)
        {
            fw_complete_gen(e, gen, gen == wrap_end ? 1 : 0,
                            (uint64_t)gen * 1000u, (uint64_t)gen * 1000u + 111u,
                            (uint64_t)gen * 1000u + 200u, (uint64_t)gen * 1000u + 999u);
            r = agxw_g17_job_service(&e->job, &tag);
            check(r == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1000u + gen,
                  "full-depth FIFO retirement matches exact generation tag");
        }
        check(e->job.inflight_count == 0u && e->job.generation == wrap_end &&
                  agxw_g17_job_retirement_proven(&e->job) == 1,
              "full-depth pipeline drained cleanly to idle");
        check(submissions_counted(e, wrap_end, 0u), "every accepted render counted, the refused one not");
    }

    env_free_all(e);
    free(e);
    g_active_env = NULL;
}

static void test_target_geometry_cache(void)
{
    struct test_env *e = (struct test_env *)calloc(1u, sizeof(*e));
    struct agxw_g17_job_ops jops;
    struct agxw_g17_job_vm vm;
    const struct agxw_g17_job_object *objs[AGXW_G17_JOB_MAX_USER_OBJECTS];
    uint8_t cmds[AGXW_G17_JOB_TARGET_CACHE_SLOTS + 2u][AGXW_G17_UAPI_RENDER_SIZE];
    uint16_t dims[AGXW_G17_JOB_TARGET_CACHE_SLOTS + 2u][2];
    uint64_t tag = 0;
    uint32_t gen = 1u;
    uint32_t obj_count_base, obj_count_full, allocs_before;
    uint64_t slot0_va, slot1_va;
    int r;

    check(e != NULL, "target cache: allocated test_env");
    if (e == NULL)
        return;
    check(setup_env(e) == 0, "target cache: setup_env succeeded");
    for (unsigned i = 0; i < AGXW_G17_JOB_TARGET_CACHE_SLOTS; i++)
    {
        dims[i][0] = (uint16_t)(256u + i * 16u);
        dims[i][1] = (uint16_t)(256u + (i % 4u) * 32u);
    }
    dims[AGXW_G17_JOB_TARGET_CACHE_SLOTS][0] = 288u;
    dims[AGXW_G17_JOB_TARGET_CACHE_SLOTS][1] = 224u;
    dims[AGXW_G17_JOB_TARGET_CACHE_SLOTS + 1u][0] = 4096u;
    dims[AGXW_G17_JOB_TARGET_CACHE_SLOTS + 1u][1] = 2160u;
    for (unsigned i = 0; i < AGXW_G17_JOB_TARGET_CACHE_SLOTS + 2u; i++)
        build_render_cmd(cmds[i], dims[i][0], dims[i][1], 1u, 1u, UINT64_C(0x1000100000));

    memset(&jops, 0, sizeof(jops));
    jops.context = e;
    jops.allocate = job_allocate;
    vm.mapper = &e->user_vm;
    vm.context = TEST_CTX;
    vm.ttb0 = rd64(e->ttbs, (size_t)TEST_CTX * 16u);
    vm.ttb1 = rd64(e->ttbs, (size_t)TEST_CTX * 16u + 8u);

    r = agxw_g17_job_open(&e->job, &e->boot, &jops, e->gfx_data, &vm, cmds[0], sizeof(cmds[0]));
    check(r == 0 && e->job.target_cache_count == 1u && e->job.active_target_slot == 0u,
          "target cache: open initializes slot 0 only");
    obj_count_base = agxw_g17_job_collect_objects(&e->job, objs, AGXW_G17_JOB_MAX_USER_OBJECTS);
    check(obj_count_base > 0u, "target cache: base collect_objects succeeded");
    slot0_va = e->job.target.va;

    /* Retire gen 1 solo. */
    check(agxw_g17_job_submit(&e->job, NULL, 0u, 0x2001u, NULL) == 0, "target cache: gen 1 submit");
    fw_complete_gen(e, 1u, 1, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED,
          "target cache: gen 1 retired");

    /* Fill slots 1..15 lazily via 15 distinct geometries. */
    for (unsigned i = 1u; i < AGXW_G17_JOB_TARGET_CACHE_SLOTS; i++)
    {
        gen++;
        r = agxw_g17_job_prepare_graphics(&e->job, cmds[i], sizeof(cmds[i]));
        check(r == 0 && e->job.target_cache_count == i + 1u && e->job.active_target_slot == i &&
                  e->job.target_cache_misses == i,
              "target cache: lazy miss populates next cache slot");
        r = agxw_g17_job_submit(&e->job, cmds[i], sizeof(cmds[i]), 0x2000u + gen, NULL);
        check(r == 0, "target cache: submit after miss succeeded");
        fw_complete_gen(e, gen, 1, 100u, 200u, 250u, 400u);
        check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED,
              "target cache: miss gen retired");
    }
    slot1_va = e->job.target_cache_extra[0].target.va;
    obj_count_full = agxw_g17_job_collect_objects(&e->job, objs, AGXW_G17_JOB_MAX_USER_OBJECTS);
    check(obj_count_full == obj_count_base + (AGXW_G17_JOB_TARGET_CACHE_SLOTS - 1u) * 3u,
          "target cache: 15 extra slots add exactly 45 unique user objects");

    /* Switching back to slot 0 and slot 1 must be pure O(1) hits with zero allocations. */
    allocs_before = e->alloc_count;
    gen++;
    check(agxw_g17_job_prepare_graphics(&e->job, cmds[0], sizeof(cmds[0])) == 0 &&
              e->job.active_target_slot == 0u && e->job.target_cache_hits == 1u &&
              e->job.target_cache_misses == (AGXW_G17_JOB_TARGET_CACHE_SLOTS - 1u) &&
              e->alloc_count == allocs_before && e->job.parameters.tilemap == slot0_va,
          "target cache: switch back to slot 0 is zero-alloc cache hit");
    check(agxw_g17_job_submit(&e->job, cmds[0], sizeof(cmds[0]), 0x2000u + gen, NULL) == 0,
          "target cache: slot 0 hit submit succeeded");

    /* Cross-geometry pipelining: submit cached slot 1 while slot 0 is in flight! */
    check(agxw_g17_job_can_pipeline(&e->job, cmds[1], sizeof(cmds[1])) == 1,
          "target cache: can_pipeline admits cached geometry slot 1 while slot 0 runs");
    check(agxw_g17_job_can_pipeline(&e->job, cmds[AGXW_G17_JOB_TARGET_CACHE_SLOTS],
                                    sizeof(cmds[0])) == 1,
          "target cache: can_pipeline admits zero-growth idle LRU reuse while in flight");
    check(agxw_g17_job_can_pipeline(&e->job, cmds[AGXW_G17_JOB_TARGET_CACHE_SLOTS + 1u],
                                    sizeof(cmds[0])) == 0,
          "target cache: can_pipeline refuses oversized geometry needing growth while in flight");
    gen++;
    check(agxw_g17_job_prepare_graphics(&e->job, cmds[1], sizeof(cmds[1])) == 0 &&
              agxw_g17_job_submit(&e->job, cmds[1], sizeof(cmds[1]), 0x2000u + gen, NULL) == 0 &&
              e->job.inflight_count == 2u && e->job.active_target_slot == 1u &&
              e->job.parameters.tilemap == slot1_va && e->job.target_cache_hits == 2u,
          "target cache: pipelined cross-geometry submit switches cleanly to slot 1");
    fw_complete_gen(e, gen - 1u, 0, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED &&
              tag == 0x2000u + gen - 1u,
          "target cache: first cross-geometry pipelined gen retired");
    fw_complete_gen(e, gen, 1, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED &&
              tag == 0x2000u + gen && e->job.inflight_count == 0u,
          "target cache: second cross-geometry pipelined gen drained to idle");

    /* Bug #3 regression: prepare_graphics while pipelined MUST NOT be reused by
     * a subsequent solo submit after inflight_pop() drains the pipeline. */
    gen++;
    check(agxw_g17_job_prepare_graphics(&e->job, cmds[0], sizeof(cmds[0])) == 0 &&
              agxw_g17_job_submit(&e->job, cmds[0], sizeof(cmds[0]), 0x2000u + gen, NULL) == 0 &&
              e->job.inflight_count == 1u && e->job.active_target_slot == 0u,
          "reused_prepared: slot 0 running solo");
    /* Prepare slot 1 while slot 0 is in flight (pipelined prepare skips prepare_target). */
    check(agxw_g17_job_prepare_graphics(&e->job, cmds[1], sizeof(cmds[1])) == 0 &&
              e->job.prepared_valid == 1u && e->job.prepared_pipelined == 1u &&
              e->job.active_target_slot == 0u,
          "reused_prepared: pipelined prepare caches prepared_pipelined=1 without mutating slot");
    /* Retire slot 0 -> inflight_pop() must clear prepared_valid. */
    fw_complete_gen(e, gen, 1, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED &&
              e->job.inflight_count == 0u && e->job.prepared_valid == 0u,
          "reused_prepared: inflight_pop clears prepared_valid");
    /* Now submit cmds[1] solo: must run prepare_target() and switch active_target_slot to 1! */
    gen++;
    check(agxw_g17_job_submit(&e->job, cmds[1], sizeof(cmds[1]), 0x2000u + gen, NULL) == 0 &&
              e->job.active_target_slot == 1u && e->job.parameters.tilemap == slot1_va,
          "reused_prepared: solo submit after drained pipeline switches to slot 1");
    fw_complete_gen(e, gen, 1, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED,
          "reused_prepared: solo slot 1 retired cleanly");

    /* Next small geometry (288x224) evicts LRU slot with ZERO growth (zero new allocations!). */
    allocs_before = e->alloc_count;
    gen++;
    check(agxw_g17_job_prepare_graphics(&e->job, cmds[AGXW_G17_JOB_TARGET_CACHE_SLOTS],
                                        sizeof(cmds[0])) == 0 &&
              e->job.target_cache_count == AGXW_G17_JOB_TARGET_CACHE_SLOTS &&
              e->job.target_cache_misses == AGXW_G17_JOB_TARGET_CACHE_SLOTS &&
              e->job.retired_target_count == 0u && e->alloc_count == allocs_before,
          "target cache: small eviction reuses LRU slot with zero growth");
    check(agxw_g17_job_submit(&e->job, cmds[AGXW_G17_JOB_TARGET_CACHE_SLOTS], sizeof(cmds[0]),
                              0x2000u + gen, NULL) == 0,
          "target cache: evicted slot submit succeeded");
    fw_complete_gen(e, gen, 1, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED,
          "target cache: evicted slot retired");

    /* Huge geometry (4096x2160) grows evicted LRU slot cleanly into retired_targets. */
    gen++;
    check(agxw_g17_job_prepare_graphics(&e->job, cmds[AGXW_G17_JOB_TARGET_CACHE_SLOTS + 1u],
                                        sizeof(cmds[0])) == 0 &&
              e->job.retired_target_count > 0u,
          "target cache: oversized miss grows LRU slot and retains prior backing");
    check(agxw_g17_job_submit(&e->job, cmds[AGXW_G17_JOB_TARGET_CACHE_SLOTS + 1u],
                              sizeof(cmds[0]), 0x2000u + gen, NULL) == 0,
          "target cache: oversized submit succeeded");
    fw_complete_gen(e, gen, 1, 100u, 200u, 250u, 400u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED,
          "target cache: oversized gen retired");

    /* Unpublish TTBAT[TEST_CTX] and verify agxw_g17_job_scrub re-encodes all 16 cached deflakes. */
    wr64(e->ttbs, (size_t)TEST_CTX * 16u, 0u);
    wr64(e->ttbs, (size_t)TEST_CTX * 16u + 8u, 0u);
    check(agxw_g17_job_scrub(&e->job) == 0 && e->job.scrubbed == 1u,
          "target cache: scrub succeeds across all 16 cached target slots");

    env_free_all(e);
    free(e);
    g_active_env = NULL;
}

/* Bug #2 regression: 120 cycles of VidMm non-leaf PDE replacement + reconcile
 * must recycle orphaned UAT tables via free_page without exhausting a bounded pool. */
#define RECYCLE_POOL_CAP 8u
struct recycle_uat_pool
{
    uint8_t pages[RECYCLE_POOL_CAP][TEST_PAGE];
    uint64_t pas[RECYCLE_POOL_CAP];
    uint8_t in_use[RECYCLE_POOL_CAP];
    uint32_t allocated;
    uint32_t live;
    uint32_t high_water;
    uint32_t frees;
    uint32_t tlbis;
    uint8_t root0[TEST_PAGE];
    uint8_t root1[TEST_PAGE];
    uint64_t root0_pa;
    uint64_t root1_pa;
};

static int32_t recycle_alloc(void *ctx, uint32_t level, struct agxw_kernel_uat_page *out)
{
    struct recycle_uat_pool *p = (struct recycle_uat_pool *)ctx;
    (void)level;
    for (uint32_t i = 0; i < RECYCLE_POOL_CAP; i++)
    {
        if (!p->in_use[i])
        {
            memset(p->pages[i], 0, TEST_PAGE);
            p->in_use[i] = 1u;
            p->allocated++;
            p->live++;
            if (p->live > p->high_water)
                p->high_water = p->live;
            out->physical_address = p->pas[i];
            out->cpu_cookie = (uint64_t)(uintptr_t)p->pages[i];
            out->platform_cookie = p->pas[i];
            return 0;
        }
    }
    return -1;
}

static void recycle_free(void *ctx, const struct agxw_kernel_uat_page *page)
{
    struct recycle_uat_pool *p = (struct recycle_uat_pool *)ctx;
    for (uint32_t i = 0; i < RECYCLE_POOL_CAP; i++)
    {
        if (p->pas[i] == page->physical_address && p->in_use[i])
        {
            p->in_use[i] = 0u;
            p->live--;
            p->frees++;
            return;
        }
    }
}

static int32_t recycle_read(void *ctx, const struct agxw_kernel_uat_page *page, uint32_t off,
                            uint64_t *val)
{
    (void)ctx;
    memcpy(val, (const uint8_t *)(uintptr_t)page->cpu_cookie + off, sizeof(*val));
    return 0;
}

static int32_t recycle_write(void *ctx, const struct agxw_kernel_uat_page *page, uint32_t off,
                             uint64_t val)
{
    (void)ctx;
    memcpy((uint8_t *)(uintptr_t)page->cpu_cookie + off, &val, sizeof(val));
    return 0;
}

static void recycle_tlbi(void *ctx)
{
    ((struct recycle_uat_pool *)ctx)->tlbis++;
}

static int32_t recycle_resolve(void *ctx, uint64_t pa, struct agxw_kernel_uat_page *out)
{
    struct recycle_uat_pool *p = (struct recycle_uat_pool *)ctx;
    if (pa == p->root0_pa)
    {
        out->physical_address = pa;
        out->cpu_cookie = (uint64_t)(uintptr_t)p->root0;
        out->platform_cookie = pa;
        return 0;
    }
    if (pa == p->root1_pa)
    {
        out->physical_address = pa;
        out->cpu_cookie = (uint64_t)(uintptr_t)p->root1;
        out->platform_cookie = pa;
        return 0;
    }
    for (uint32_t i = 0; i < RECYCLE_POOL_CAP; i++)
    {
        if (p->in_use[i] && p->pas[i] == pa)
        {
            out->physical_address = pa;
            out->cpu_cookie = (uint64_t)(uintptr_t)p->pages[i];
            out->platform_cookie = pa;
            return 0;
        }
    }
    return -1;
}

static void test_uat_table_recycle_churn(void)
{
    static const struct ntasi_agx_uat_params geom = {42u, 42u};
    static const struct ntasi_agx_uat_prot prot = {1, 2, 1, 0, 2, 0, 1};
    struct recycle_uat_pool *p = (struct recycle_uat_pool *)calloc(1u, sizeof(*p));
    struct agxw_kernel_uat_mapper *m =
        (struct agxw_kernel_uat_mapper *)calloc(1u, sizeof(*m));
    struct ntasi_agx_uat_path_snapshot journal[4];
    struct agxw_kernel_uat_ops ops = {p, recycle_alloc, recycle_free, recycle_read,
                                      recycle_write, recycle_tlbi, recycle_resolve};
    struct agxw_kernel_uat_page r0, r1;
    uint64_t va = UINT64_C(0x1000400000);
    uint64_t target_pa = UINT64_C(0x20000000);
    uint64_t out_pa = 0u, out_pte = 0u;
    int rc;

    if (p == NULL || m == NULL)
    {
        free(p);
        free(m);
        return;
    }
    p->root0_pa = UINT64_C(0x10000000);
    p->root1_pa = UINT64_C(0x10004000);
    for (uint32_t i = 0; i < RECYCLE_POOL_CAP; i++)
        p->pas[i] = UINT64_C(0x10010000) + (uint64_t)i * TEST_PAGE;

    r0.physical_address = p->root0_pa;
    r0.cpu_cookie = (uint64_t)(uintptr_t)p->root0;
    r0.platform_cookie = p->root0_pa;
    r1.physical_address = p->root1_pa;
    r1.cpu_cookie = (uint64_t)(uintptr_t)p->root1;
    r1.platform_cookie = p->root1_pa;

    agxw_kernel_uat_init(m, &ops);
    rc = agxw_kernel_uat_configure_geometry(m, &r0, &r1, TEST_PAGE,
                                            (UINT64_C(1) << 42) - UINT64_C(0x8000), &geom);
    check(rc == AGXW_KERNEL_UAT_OK, "uat recycle: configure_geometry succeeded");

    rc = agxw_kernel_uat_map_pages(m, va, &target_pa, 1u, &prot, journal, 4u);
    check(rc == AGXW_KERNEL_UAT_OK && p->live == 2u, "uat recycle: initial map uses 2 tables");

    /* Simulate 120 VidMm root PDE clears + driver reconciles with an 8-table pool. */
    for (uint32_t round = 0; round < 120u; round++)
    {
        memset(p->root0, 0, TEST_PAGE);
        rc = agxw_kernel_uat_reconcile_pages(m, va, &target_pa, 1u, &prot, journal, 4u);
        if (rc != AGXW_KERNEL_UAT_OK)
        {
            check(0, "uat recycle: reconcile succeeded across 120 churn cycles");
            break;
        }
    }
    check(rc == AGXW_KERNEL_UAT_OK && p->live == 2u && p->high_water <= 4u && p->frees >= 240u,
          "uat recycle: 120 churn cycles recycled all orphaned tables with bounded pool");
    check(agxw_kernel_uat_translate(m, va, &out_pa, &out_pte) == AGXW_KERNEL_UAT_OK &&
              out_pa == target_pa,
          "uat recycle: final translation matches target PA");

    free(m);
    free(p);
}

/* ---- Iteration 3: M5 compute resources, matrix ops, and depth-8 compute pipelining ---- */

static int test_read_physical(void *ctx, uint64_t pa, void *out, uint32_t bytes)
{
    struct test_env *e = (struct test_env *)ctx;
    for (uint32_t i = 0; i < e->alloc_count; i++)
    {
        const struct alloc_rec *a = &e->allocs[i];
        if (pa >= a->pa && pa + bytes <= a->pa + a->bytes)
        {
            memcpy(out, (const uint8_t *)a->ptr + (pa - a->pa), bytes);
            return 0;
        }
    }
    return -1;
}

static void build_compute_cmd(uint8_t out[AGXW_G17_UAPI_COMPUTE_SIZE], uint32_t flags,
                              uint64_t cdm_va, uint64_t cdm_bytes)
{
    memset(out, 0, AGXW_G17_UAPI_COMPUTE_SIZE);
    wr32(out, 0x00u, flags);
    wr64(out, 0x08u, cdm_va);
    wr64(out, 0x10u, cdm_va + cdm_bytes);
}

static void write_valid_cdm_stream(uint8_t *page)
{
    /* Minimal valid M5 direct compute launch (40 B) + strong flush (4 B) + terminate (4 B) = 48 B. */
    memset(page, 0, 48u);
    wr32(page, 0x0cu, 0x40000001u); /* word 3: program ptr control */
    wr32(page, 0x1cu, 32u);         /* word 7: local_x */
    wr32(page, 0x20u, 1u);          /* word 8: local_y */
    wr32(page, 0x24u, 1u);          /* word 9: local_z */
    wr32(page, 0x28u, 0x6000017eu); /* strong memory-scoped CDM barrier */
    wr32(page, 0x2cu, 0x40000000u); /* CDM terminate */
}

static void fw_ack_compute_install(struct test_env *e)
{
    const size_t reg_off = TEST_REGISTRATION + (size_t)AGXW_G17_COMPUTE_QUEUE_ID * 0x28u;
    wr64(e->gfx_data, reg_off + 0x00u, 1u);
    wr64(e->gfx_data, reg_off + 0x08u, AGXW_G17_COMPUTE_ENTRY);
    wr64(e->gfx_data, reg_off + 0x10u, AGXW_G17_COMPUTE_ENTRY_LOW);
    wr64(e->gfx_data, reg_off + 0x18u, UINT64_C(4) << 32);
    wr64(e->gfx_data, reg_off + 0x20u, 2u);
    wr64(e->gfx_data, TEST_SCHEDULER_POINTERS + (size_t)AGXW_G17_COMPUTE_QUEUE_ID * 8u,
         AGXW_G17_COMPUTE_GRAPH + AGXW_G17_COMPUTE_CONTROL);
    wr32(e->job.compute_graph.cpu, AGXW_G17_COMPUTE_CONTROL, 0x00040100u);
    wr64(e->job.compute_graph.cpu, AGXW_G17_COMPUTE_CONTROL + 0x12u,
         UINT64_C(1) << AGXW_G17_COMPUTE_QUEUE_ID);
    wr32(e->job.compute_graph.cpu, AGXW_G17_COMPUTE_POINTERS + 0x00u, 1u);
    wr32(e->job.compute_graph.cpu, AGXW_G17_COMPUTE_POINTERS + 0x30u, 1u);
    wr32(e->priv_cluster, TEST_OUTER_STATE + 0u * TEST_OUTER_SPACING, e->job.outer_head);
    wr32(e->priv_cluster, TEST_OUTER_STATE + 1u * TEST_OUTER_SPACING, e->job.outer_head);
}

static void fw_complete_compute_gen(struct test_env *e, uint32_t gen, int drain_to_idle,
                                    uint64_t ts_start, uint64_t ts_end)
{
    const uint32_t slot = (gen - 1u) & (AGXW_G17_COMPUTE_MAX_INFLIGHT - 1u);
    const size_t sched_off = agxw_g17_compute_slot_sched_offset(slot);
    const size_t sig_off = agxw_g17_compute_slot_signals_offset(slot);
    const uint32_t head = agxw_g17_compute_pointer_head(gen);

    wr64(e->job.compute_signals.cpu, sig_off + 0x100u, ts_start);
    wr64(e->job.compute_signals.cpu, sig_off + 0x108u, ts_end);
    wr32(e->job.compute_signals.cpu, sig_off + 0x40u, gen * 0x100u);
    wr32(e->job.compute_descriptor.cpu, sched_off + 0x0cu, 1u);
    wr32(e->job.compute_descriptor.cpu, sched_off + 0x94u, 0u);
    e->boot.signalled[0] |= (UINT64_C(1) << AGXW_G17_COMPUTE_QUEUE_ID);

    if (drain_to_idle)
    {
        wr32(e->job.compute_graph.cpu, AGXW_G17_COMPUTE_POINTERS + 0x00u, head);
        wr32(e->job.compute_graph.cpu, AGXW_G17_COMPUTE_POINTERS + 0x30u, head);
        wr64(e->job.compute_list.cpu, 0u, 0u);
        wr64(e->job.compute_list.cpu, 8u, AGXW_G17_COMPUTE_LIST);
        wr32(e->priv_cluster, TEST_OUTER_STATE + 0u * TEST_OUTER_SPACING, e->job.outer_head);
        wr32(e->priv_cluster, TEST_OUTER_STATE + 1u * TEST_OUTER_SPACING, e->job.outer_head);
    }
    else
    {
        wr64(e->job.compute_list.cpu, 0u, UINT64_C(0xdeadbeef));
        wr64(e->job.compute_list.cpu, 8u, AGXW_G17_COMPUTE_LIST + 0x100u);
    }
}

static void test_compute_resource_planning(void)
{
    struct agxw_g17_compute_resource_plan plan;
    struct agxw_g17_uapi_compute_program progs[2];
    const uint64_t usc_cap = UINT64_C(19) * UINT64_C(0x200000);

    /* Empty resource list (flush-only compute stream) -> succeeds with valid == 0. */
    check(agxw_g17_compute_plan_resources(NULL, 0u, usc_cap, &plan) == 0 && plan.valid == 0u,
          "compute_plan: empty resource list valid==0");

    /* Single normal program (64 B primary, 1024 threads, no shared). */
    memset(progs, 0, sizeof(progs));
    progs[0].primary_bytes = 64u;
    progs[0].threads = 1024u;
    check(agxw_g17_compute_plan_resources((const uint8_t *)progs, sizeof(progs[0]), usc_cap,
                                          &plan) == 0,
          "compute_plan: normal 1024-thread program succeeds");
    check(plan.valid == 1u && plan.resource_flags == UINT64_C(0x54b) &&
              plan.pressure >= 96u && plan.pressure <= 512u && plan.minimum_bytes <= usc_cap,
          "compute_plan: normal program produces resource_flags=0x54b and clamped pressure");

    /* Multi-program with high scratch (4 KiB/thread -> 128 KiB/warp -> primary_large=3) and 32 KiB shared. */
    progs[1].primary_bytes = 4096u;
    progs[1].threadgroup_bytes = 32768u;
    progs[1].threads = 256u;
    check(agxw_g17_compute_plan_resources((const uint8_t *)progs, sizeof(progs), usc_cap, &plan) ==
              0,
          "compute_plan: multi-program with scratch+shared succeeds");
    check(plan.valid == 1u && ((plan.resource_flags >> 10) & 0xffu) == 3u &&
              ((plan.resource_flags >> 22) & 0x3u) == 1u && plan.minimum_bytes <= usc_cap,
          "compute_plan: multi-program folds max primary_large=3 and shared_large=1");

    /* Capacity exceeded -> AGXW_G17_COMPUTE_ENOTSUPP. */
    check(agxw_g17_compute_plan_resources((const uint8_t *)progs, sizeof(progs), 4096u, &plan) ==
              AGXW_G17_COMPUTE_ENOTSUPP,
          "compute_plan: capacity exceeded returns ENOTSUPP");

    /* Invalid inputs: zero threads, nonzero flags, bad stride. */
    progs[0].threads = 0u;
    check(agxw_g17_compute_plan_resources((const uint8_t *)progs, sizeof(progs[0]), usc_cap,
                                          &plan) == AGXW_G17_COMPUTE_EINVAL,
          "compute_plan: threads==0 rejected");
    progs[0].threads = 64u;
    progs[0].flags = 1u;
    check(agxw_g17_compute_plan_resources((const uint8_t *)progs, sizeof(progs[0]), usc_cap,
                                          &plan) == AGXW_G17_COMPUTE_EINVAL,
          "compute_plan: nonzero flags rejected");
    check(agxw_g17_compute_plan_resources((const uint8_t *)progs, 12u, usc_cap, &plan) ==
              AGXW_G17_COMPUTE_EINVAL,
          "compute_plan: unaligned byte length rejected");
}

static void test_compute_matrix_descriptor_and_sksm(void)
{
    uint8_t *desc = (uint8_t *)calloc(1u, AGXW_G17_COMPUTE_DESCRIPTOR_OBJECT_BYTES);
    uint8_t *sigs = (uint8_t *)calloc(1u, AGXW_G17_COMPUTE_SIGNALS_OBJECT_BYTES);
    struct agxw_g17_compute_owner owner = {
        .storage = UINT64_C(0x1000200000),
        .context_id = 5u,
        .usc_control = UINT64_C(0xfffffc20c101c000),
    };
    struct agxw_g17_translated_compute cmd;
    struct agxw_g17_sksm_prepared sksm_plain, sksm_mat;

    check(desc != NULL && sigs != NULL, "matrix desc: allocations succeeded");
    if (desc == NULL || sigs == NULL)
    {
        free(desc);
        free(sigs);
        return;
    }

    memset(&cmd, 0, sizeof(cmd));
    cmd.control_stream_base = UINT64_C(0x1000100000);
    cmd.control_stream_end = UINT64_C(0x1000100030);
    cmd.control_stream_terminator = UINT64_C(0x100010002c);
    cmd.matrix_ops = 0u;

    check(agxw_g17_compute_encode_descriptor_object(desc, &owner, &cmd, 1u) == 0,
          "matrix desc: plain encode succeeded");
    check(rd32(desc, 0x748u) == ((40u * 12u) << 16 | 40u),
          "matrix desc: plain register header encodes 40 regs");
    check(rd32(desc, 0x40u + 10u * 12u) == 0x1a458u &&
              rd64(desc, 0x40u + 10u * 12u + 4u) == UINT64_C(0x10c08860),
          "matrix desc: 25G76 descriptor_flag_60a=0 encodes 0x10c08860");
    check(rd32(desc, 0x40u + 22u * 12u) == 0x107a1u &&
              rd64(desc, 0x40u + 22u * 12u + 4u) == UINT64_C(0xff0000),
          "matrix desc: plain 0x107a1 omits bit 25");
    check(agxw_g17_compute_prepare_entry_slot(1u, 0u, 0u, &sksm_plain) == 0,
          "matrix desc: plain SKSM entry succeeded");

    cmd.matrix_ops = 1u;
    cmd.resource_plan.valid = 1u;
    cmd.resource_plan.resource_flags = UINT64_C(0x94b);
    cmd.resource_plan.pressure = 192u;
    check(agxw_g17_compute_encode_descriptor_object(desc, &owner, &cmd, 2u) == 0,
          "matrix desc: matrix encode succeeded");
    check(rd32(desc, 0x748u) == ((42u * 12u) << 16 | 42u),
          "matrix desc: matrix register header encodes 42 regs");
    check(rd32(desc, 0x40u + 0u * 12u) == 0x17f1u && rd64(desc, 0x40u + 0u * 12u + 4u) == 1u,
          "matrix desc: matrix prog[0] is {0x17f1, 1}");
    check(rd32(desc, 0x40u + 34u * 12u) == 0x17e9u && rd64(desc, 0x40u + 34u * 12u + 4u) == 1u,
          "matrix desc: matrix prog[34] is {0x17e9, 1}");
    check(rd32(desc, 0x40u + 23u * 12u) == 0x107a1u &&
              rd64(desc, 0x40u + 23u * 12u + 4u) == (UINT64_C(0xff0000) | (UINT64_C(1) << 25)),
          "matrix desc: matrix 0x107a1 sets bit 25");
    check(rd32(desc, 0x40u + 8u * 12u) == 0x0d4a1u &&
              rd64(desc, 0x40u + 8u * 12u + 4u) == UINT64_C(0x94b),
          "matrix desc: resource_plan resource_flags written to 0x0d4a1");
    check(rd32(desc, 0x40u + 10u * 12u) == 0x0a599u &&
              rd64(desc, 0x40u + 10u * 12u + 4u) == ((UINT64_C(192) << 32) | UINT64_C(0x00400020)),
          "matrix desc: resource_plan pressure written to 0x0a599");
    check(agxw_g17_compute_prepare_entry_slot(2u, 1u, 1u, &sksm_mat) == 0,
          "matrix desc: matrix SKSM entry succeeded");
    check((rd64(sksm_plain.bytes, 0u) & (UINT64_C(1) << 63)) == 0u &&
              (rd64(sksm_mat.bytes, 0u) & (UINT64_C(1) << 63)) != 0u,
          "matrix desc: SKSM flag_bit63 set only when matrix_ops!=0");

    free(sigs);
    free(desc);
}

static void test_compute_pipeline_depth8_and_wrap(void)
{
    struct test_env *e = (struct test_env *)calloc(1u, sizeof(*e));
    struct agxw_g17_job_vm vm;
    struct agxw_g17_job_ops jops;
    struct agxw_g17_compute_resource_plan plan;
    uint8_t render_cmd[AGXW_G17_UAPI_RENDER_SIZE];
    uint8_t comp_cmd[AGXW_G17_UAPI_COMPUTE_SIZE];
    uint8_t *cdm_page = NULL;
    uint64_t cdm_pa = 0u, tag = 0u, ts0 = 0u, ts1 = 0u;
    const uint64_t cdm_va = UINT64_C(0x1000108000);
    static const struct ntasi_agx_uat_prot rw = {1, 2, 1, 0, 2, 0, 1};
    struct ntasi_agx_uat_path_snapshot journal[1];

    check(e != NULL, "compute pipe: test_env allocated");
    if (e == NULL)
        return;
    check(setup_env(e) == 0, "compute pipe: setup_env succeeded");

    cdm_page = env_alloc(e, TEST_PAGE, &cdm_pa);
    check(cdm_page != NULL, "compute pipe: CDM stream page allocated");
    write_valid_cdm_stream(cdm_page);
    check(agxw_kernel_uat_map_pages(&e->user_vm, cdm_va, &cdm_pa, 1u, &rw, journal, 1u) == 0,
          "compute pipe: CDM stream page mapped into user VM");

    memset(&vm, 0, sizeof(vm));
    vm.mapper = &e->user_vm;
    vm.context = TEST_CTX;
    vm.ttb0 = rd64(e->ttbs, (size_t)TEST_CTX * 16u);
    vm.ttb1 = rd64(e->ttbs, (size_t)TEST_CTX * 16u + 8u);

    memset(&jops, 0, sizeof(jops));
    jops.context = e;
    jops.allocate = job_allocate;
    jops.read_physical = test_read_physical;

    build_render_cmd(render_cmd, 256u, 256u, 1u, 1u, UINT64_C(0x1000100000));
    check(agxw_g17_job_open(&e->job, &e->boot, &jops, e->gfx_data, &vm, render_cmd,
                            sizeof(render_cmd)) == 0,
          "compute pipe: job_open succeeded");
    check(agxw_g17_job_submit(&e->job, NULL, 0u, 100u, NULL) == 0,
          "compute pipe: render gen 1 submitted");
    fw_complete_gen(e, 1u, 1, 1000u, 1100u, 1200u, 1300u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED && tag == 100u,
          "compute pipe: render gen 1 retired");

    /* Compute gen 1: installs Queue 12, runs solo, cannot pipeline during install. */
    build_compute_cmd(comp_cmd, AGXW_G17_COMPUTE_VISIBLE_COMPLETION, cdm_va, 48u);
    check(agxw_g17_job_submit_compute_ex(&e->job, comp_cmd, sizeof(comp_cmd), NULL, 201u) == 0,
          "compute pipe: compute gen 1 (install) submitted");
    check(submissions_counted(e, 1u, 1u), "compute pipe: gen 1 counted before the install doorbell");
    check(agxw_g17_job_can_pipeline_compute(&e->job) == 0,
          "compute pipe: cannot pipeline during COMPUTE_INSTALL");
    fw_ack_compute_install(e);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_PENDING &&
              e->job.compute_installed == 1 &&
              e->job.inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE,
          "compute pipe: install acked and gen 1 dispatched");
    check(agxw_g17_job_can_pipeline_compute(&e->job) == 0,
          "compute pipe: cannot pipeline before gen 1 retires");
    fw_complete_compute_gen(e, 1u, 1, 2000u, 2500u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED && tag == 201u,
          "compute pipe: compute gen 1 retired");
    check(agxw_g17_job_read_compute_timestamps(&e->job, 1u, &ts0, &ts1) == 1 &&
              ts0 == 2000u && ts1 == 2500u,
          "compute pipe: gen 1 timestamps read back");

    /* Pipeline 8 compute dispatches (gen 2..9) simultaneously onto Queue 12. */
    memset(&plan, 0, sizeof(plan));
    plan.valid = 1u;
    plan.resource_flags = UINT64_C(0x54b);
    plan.pressure = 180u;
    plan.minimum_bytes = 0x200000u;

    for (uint32_t g = 2u; g <= 9u; g++)
    {
        const uint32_t flags = (g & 1u)
                                   ? (AGXW_G17_COMPUTE_USES_MATRIX |
                                      AGXW_G17_COMPUTE_VISIBLE_COMPLETION)
                                   : AGXW_G17_COMPUTE_VISIBLE_COMPLETION;
        build_compute_cmd(comp_cmd, flags, cdm_va, 48u);
        if (g > 2u)
            check(agxw_g17_job_can_pipeline_compute(&e->job) == 1,
                  "compute pipe: can_pipeline_compute true while depth < 8");
        check(agxw_g17_job_submit_compute_ex(&e->job, comp_cmd, sizeof(comp_cmd), &plan,
                                             200u + g) == 0,
              "compute pipe: pipelined compute gen submitted");
    }
    check(e->job.inflight_count == 8u && e->job.compute_submitted_generation == 9u &&
              agxw_g17_job_can_pipeline_compute(&e->job) == 0,
          "compute pipe: depth-8 saturated and blocks 9th concurrent");

    /* Slot 0 runtime tail [0x1000, 0x4000) and full 16 KiB ZERO page [0x8000, 0xc000)
     * must remain completely untouched across all 8 slots, while slots 1..7 live at
     * isolated 16 KiB pages in compute_desc_ring. */
    {
        int tail_ok = 1, zero_ok = 1, ring_ok = 1;
        for (size_t off = 0x1000u; off < 0x4000u; off++)
            if (e->job.compute_descriptor.cpu[off] != 0u)
                tail_ok = 0;
        for (size_t off = 0x8000u; off < 0xc000u; off++)
            if (e->job.compute_descriptor.cpu[off] != 0u)
                zero_ok = 0;
        for (uint32_t s = 1u; s < AGXW_G17_COMPUTE_MAX_INFLIGHT; s++)
        {
            const uint8_t *slot_p =
                e->job.compute_desc_ring.cpu + (size_t)(s - 1u) * AGXW_G17_COMPUTE_DESC_SLOT_BYTES;
            if (rd32(slot_p, 0u) != 3u)
                ring_ok = 0;
            for (size_t off = 0x1000u; off < AGXW_G17_COMPUTE_DESC_SLOT_BYTES; off++)
                if (slot_p[off] != 0u)
                    ring_ok = 0;
        }
        check(tail_ok, "compute pipe: slot 0 runtime tail [0x1000, 0x4000) untouched");
        check(zero_ok, "compute pipe: full 16 KiB ZERO page [0x8000, 0xc000) untouched");
        check(ring_ok, "compute pipe: slots 1..7 isolated at 16 KiB stride in desc_ring");
    }

    /* Retire gen 2..5 while gen 6..9 stay in flight, then pipeline gen 10..13 (slot wraparound!). */
    for (uint32_t g = 2u; g <= 5u; g++)
    {
        fw_complete_compute_gen(e, g, 0, (uint64_t)g * 1000u, (uint64_t)g * 1000u + 300u);
        check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED &&
                  tag == 200u + g,
              "compute pipe: pipelined gen retired in FIFO order");
        check(agxw_g17_job_compute_generation_retired_proven(&e->job, g) == 1,
              "compute pipe: pipelined retirement proven while newer gens in flight");
        check(agxw_g17_job_read_compute_timestamps(&e->job, g, &ts0, &ts1) == 1 &&
                  ts0 == (uint64_t)g * 1000u && ts1 == (uint64_t)g * 1000u + 300u,
              "compute pipe: per-slot compute timestamps preserved");
    }
    check(e->job.inflight_count == 4u && agxw_g17_job_can_pipeline_compute(&e->job) == 1,
          "compute pipe: 4 slots freed after retiring gen 2..5");

    for (uint32_t g = 10u; g <= 13u; g++)
    {
        build_compute_cmd(comp_cmd, AGXW_G17_COMPUTE_VISIBLE_COMPLETION, cdm_va, 48u);
        check(agxw_g17_job_submit_compute_ex(&e->job, comp_cmd, sizeof(comp_cmd), &plan,
                                             200u + g) == 0,
              "compute pipe: wrapped gen 10..13 pipelined cleanly");
    }
    check(e->job.inflight_count == 8u && e->job.compute_submitted_generation == 13u,
          "compute pipe: wrapped depth-8 active (gen 6..13)");

    /* Drain gen 6..13 to idle. */
    for (uint32_t g = 6u; g <= 13u; g++)
    {
        fw_complete_compute_gen(e, g, g == 13u, (uint64_t)g * 1000u, (uint64_t)g * 1000u + 450u);
        check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED &&
                  tag == 200u + g,
              "compute pipe: draining gen 6..13 retired");
    }
    check(e->job.inflight_count == 0u && e->job.compute_generation == 13u &&
              agxw_g17_job_retirement_proven(&e->job) == 1 &&
              agxw_g17_job_handoff_ready(&e->job) == 1,
          "compute pipe: full drain proven and handoff ready");
    check(submissions_counted(e, 1u, 13u), "compute pipe: every dispatch counted once");

    env_free_all(e);
    free(e);
}

static int zls_test_covers(void *ctx, uint64_t address, uint64_t size,
                           enum agxw_g17_gpu_access access)
{
    const uint64_t *bounds = (const uint64_t *)ctx;
    (void)access;
    return address >= bounds[0] && size <= bounds[1] && address + size <= bounds[0] + bounds[1];
}

static uint64_t find_reg(const struct agxw_g17_register_write *regs, size_t n, uint32_t num)
{
    for (size_t i = 0; i < n; i++)
        if (regs[i].number == num)
            return regs[i].value;
    return UINT64_MAX;
}

static void test_layered_render_and_zls(void)
{
    struct agxw_g17_target_layout l1 = {0}, l4 = {0};
    struct agxw_g17_render_parameters p;
    struct agxw_g17_render_controls c;
    struct agxw_g17_register_write ta[AGXW_G17_TA_REGISTER_COUNT];
    struct agxw_g17_register_write fr[AGXW_G17_FRAGMENT_REGISTER_COUNT];
    struct agxw_g17_render_command cmd;
    struct agxw_g17_translate_space space = {0};
    uint64_t bounds[2] = {UINT64_C(0x100000000), UINT64_C(0x2000000)};

    /* 1. Single-layer vs layered target layout: layermeta precedes heapmeta by 0x100 when layers > 1. */
    check(agxw_g17_render_target_layout(256u, 256u, 1u, 32u, 32u, 1u, &l1) == 0 &&
              l1.layermeta_offset == l1.heapmeta_offset && l1.heapmeta_bytes == 0x200u,
          "layered layout: single-layer layermeta == heapmeta");
    check(agxw_g17_render_target_layout(256u, 256u, 4u, 32u, 32u, 1u, &l4) == 0 &&
              l4.heapmeta_offset == l4.layermeta_offset + 0x100u && l4.heapmeta_bytes == 0x200u,
          "layered layout: multi-layer places 0x100 layermeta before 0x200 heapmeta");

    /* 2. TA and fragment registers publish distinct layermeta vs heapmeta and layer bits. */
    memset(&p, 0, sizeof(p));
    memset(&c, 0, sizeof(c));
    agxw_g17_source_rsrc8(&p);
    p.width = 256u;
    p.height = 256u;
    p.layers = 4u;
    p.context_base = UINT64_C(0x1000000000);
    p.tilemap = UINT64_C(0x1000260000);
    p.layermeta = p.tilemap + l4.layermeta_offset;
    p.heapmeta = p.tilemap + l4.heapmeta_offset;
    p.tpc = UINT64_C(0x1000280000);
    p.deflake_3 = UINT64_C(0x1000068000);
    p.deflake_2 = UINT64_C(0x1000068040);
    p.deflake_1 = UINT64_C(0x1000068340);
    p.encoder = UINT64_C(0x1000018000);
    p.tile_config = 0x281u;
    p.process_empty_tiles = 0u;
    check(agxw_g17_build_ta_registers(&p, &c, ta) == 0,
          "layered TA registers build cleanly");
    check(agxw_g17_build_fragment_registers(&p, &c, fr) == 0,
          "layered fragment registers build cleanly");
    check(find_reg(ta, AGXW_G17_TA_REGISTER_COUNT, 0x1c079u) == (p.layermeta - p.context_base) &&
              find_reg(ta, AGXW_G17_TA_REGISTER_COUNT, 0x1c9d8u) == (p.layermeta - p.context_base) &&
              find_reg(ta, AGXW_G17_TA_REGISTER_COUNT, 0x1c031u) ==
                  ((p.heapmeta - p.context_base) | UINT64_C(0x8000000000000000)) &&
              find_reg(ta, AGXW_G17_TA_REGISTER_COUNT, 0x10169u) == 0xd003u &&
              find_reg(ta, AGXW_G17_TA_REGISTER_COUNT, 0x1c9e8u) == 0x4003u,
          "layered TA registers separate layermeta/heapmeta and set layer_mode");
    check(find_reg(fr, AGXW_G17_FRAGMENT_REGISTER_COUNT, 0x16060u) == p.layermeta &&
              find_reg(fr, AGXW_G17_FRAGMENT_REGISTER_COUNT, 0x16098u) == p.heapmeta &&
              (find_reg(fr, AGXW_G17_FRAGMENT_REGISTER_COUNT, 0x16068u) & (UINT64_C(1) << 32)) != 0u,
          "layered fragment registers separate layermeta/heapmeta and set tile_state layer bit");

    /* 3. ZLS admission: compressed D16_UNORM, mismatching RTV/DSV dimensions, and layered ZLS. */
    space.context = bounds;
    space.covers = zls_test_covers;
    memset(&cmd, 0, sizeof(cmd));
    cmd.width = 64u;
    cmd.height = 64u;
    cmd.layers = 1u;
    cmd.utile_width = 32u;
    cmd.utile_height = 32u;
    cmd.samples = 1u;
    cmd.depth.base = bounds[0];
    cmd.depth.compression_base = bounds[0] + 0x10000u;
    cmd.depth_dimensions = 63u | (63u << 16);
    cmd.zls_control = (UINT64_C(2) << 25) | 0x44u | 0x80000u;
    cmd.depth_clear = 0xffffu;
    check(agxw_g17_admit_reference_render(&cmd) == 0 &&
              agxw_g17_validate_m5_reference_depth(&cmd, &space) == 0,
          "ZLS admits compressed D16_UNORM");

    /* Small 8x8 renderArea over 64x64 compressed D32F DSV (mismatching RTV/DSV size). */
    cmd.width = 8u;
    cmd.height = 8u;
    cmd.zls_control = 0x44u | 0x88000u;
    cmd.depth_clear = 0x3f800000u;
    check(agxw_g17_validate_m5_reference_depth(&cmd, &space) == 0,
          "ZLS admits mismatching render/DSV dimensions including <16x16 renderArea");

    /* Layered 4-layer D32F ZLS: valid page-aligned stride passes, short stride refuses. */
    cmd.width = 64u;
    cmd.height = 64u;
    cmd.layers = 4u;
    cmd.depth.compression_base = 0u;
    cmd.zls_control = 0x88000u;
    cmd.depth.stride = ((1u - 1u) << 14) | 1u; /* 16 KiB per 64x64 D32F layer */
    check(agxw_g17_admit_reference_render(&cmd) == 0 &&
              agxw_g17_validate_m5_reference_depth(&cmd, &space) == 0,
          "ZLS admits 4-layer D32F with valid layer stride");
    cmd.depth.stride = 0u; /* 128 B < 16 KiB data_bytes */
    check(agxw_g17_validate_m5_reference_depth(&cmd, &space) == AGXW_G17_TRANSLATE_ZLS_FIELDS,
          "ZLS refuses layered depth with stride smaller than one layer");

    /* 4. RENDER_DBIAS_IS_INT propagates into aux_fb_flags (0x14c000) even for non-Z16 depth. */
    {
        uint8_t raw_cmd[AGXW_G17_UAPI_RENDER_SIZE];
        struct agxw_g17_render_parameters prof_p;
        struct agxw_g17_render_parameters out_p;
        struct agxw_g17_render_controls prof_c;
        struct agxw_g17_render_controls out_c;
        uint64_t usc_req[2] = {0, 0};
        uint64_t full_bounds[2] = {UINT64_C(0x1000000000), UINT64_C(0x10100000000)};
        struct agxw_g17_translate_space full_space = {
            full_bounds,
            zls_test_covers,
            UINT64_C(0x10000000000),
            UINT64_C(0x4000),
            UINT64_C(0x20000000000),
        };

        memset(&prof_p, 0, sizeof(prof_p));
        memset(&prof_c, 0, sizeof(prof_c));
        memset(&out_p, 0, sizeof(out_p));
        memset(&out_c, 0, sizeof(out_c));
        agxw_g17_source_rsrc8(&prof_p);
        prof_p.context_base = UINT64_C(0x1000000000);
        prof_p.tilemap = UINT64_C(0x1000260000);
        prof_p.tpc = UINT64_C(0x1000280000);
        prof_p.deflake_3 = UINT64_C(0x1000068000);
        prof_p.deflake_2 = UINT64_C(0x1000068040);
        prof_p.deflake_1 = UINT64_C(0x1000068340);
        build_render_cmd(raw_cmd, 64u, 64u, 1u, 1u, UINT64_C(0x1000100000));
        check(agxw_g17_translate_render(
                  raw_cmd, sizeof(raw_cmd), NULL, NULL, &full_space,
                  &prof_p, &prof_c, &out_p, &out_c, usc_req) == 0 &&
                  out_p.aux_fb_flags == UINT64_C(0x10c000),
              "M5 reference render without DBIAS_IS_INT keeps aux_fb_flags 0x10c000");

        wr32(raw_cmd, 0x00u, AGXW_G17_RENDER_DBIAS_IS_INT);
        memset(&out_p, 0, sizeof(out_p));
        memset(&out_c, 0, sizeof(out_c));
        check(agxw_g17_translate_render(
                  raw_cmd, sizeof(raw_cmd), NULL, NULL, &full_space,
                  &prof_p, &prof_c, &out_p, &out_c, usc_req) == 0 &&
                  out_p.aux_fb_flags == UINT64_C(0x14c000),
              "M5 reference render with DBIAS_IS_INT propagates bit 18 into aux_fb_flags");
    }
}

/* A desktop's order: a dispatch opens the job, the first render installs the
 * graphics queues later. */
static void test_compute_first_submission_counts(void)
{
    struct test_env *e = (struct test_env *)calloc(1u, sizeof(*e));
    struct agxw_g17_job_vm vm;
    struct agxw_g17_job_ops jops;
    uint8_t render_cmd[AGXW_G17_UAPI_RENDER_SIZE];
    uint8_t comp_cmd[AGXW_G17_UAPI_COMPUTE_SIZE];
    uint8_t *cdm_page;
    uint64_t cdm_pa = 0u, tag = 0u;
    const uint64_t cdm_va = UINT64_C(0x1000108000);
    static const struct ntasi_agx_uat_prot rw = {1, 2, 1, 0, 2, 0, 1};
    struct ntasi_agx_uat_path_snapshot journal[1];

    check(e != NULL && setup_env(e) == 0, "compute first: setup_env succeeded");
    if (e == NULL)
        return;
    cdm_page = env_alloc(e, TEST_PAGE, &cdm_pa);
    write_valid_cdm_stream(cdm_page);
    check(agxw_kernel_uat_map_pages(&e->user_vm, cdm_va, &cdm_pa, 1u, &rw, journal, 1u) == 0,
          "compute first: CDM stream page mapped");
    memset(&vm, 0, sizeof(vm));
    vm.mapper = &e->user_vm;
    vm.context = TEST_CTX;
    vm.ttb0 = rd64(e->ttbs, (size_t)TEST_CTX * 16u);
    vm.ttb1 = rd64(e->ttbs, (size_t)TEST_CTX * 16u + 8u);
    memset(&jops, 0, sizeof(jops));
    jops.context = e;
    jops.allocate = job_allocate;
    jops.read_physical = test_read_physical;
    build_render_cmd(render_cmd, 256u, 256u, 1u, 1u, UINT64_C(0x1000100000));
    build_compute_cmd(comp_cmd, AGXW_G17_COMPUTE_VISIBLE_COMPLETION, cdm_va, 48u);

    check(agxw_g17_job_open_compute(&e->job, &e->boot, &jops, e->gfx_data, &vm, comp_cmd,
                                    sizeof(comp_cmd)) == 0,
          "compute first: open_compute succeeded");
    check(agxw_g17_job_submit_compute_ex(&e->job, comp_cmd, sizeof(comp_cmd), NULL, 1u) == 0,
          "compute first: dispatch submitted");
    check(submissions_counted(e, 0u, 1u), "compute first: the dispatch is counted once");
    fw_ack_compute_install(e);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_PENDING,
          "compute first: install acknowledged");
    fw_complete_compute_gen(e, 1u, 1, 2000u, 2500u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED && tag == 1u,
          "compute first: dispatch retired");
    /* The fake firmware answers the graphics install on the next doorbell. */
    e->auto_install_done = 0;
    check(agxw_g17_job_prepare_graphics(&e->job, render_cmd, sizeof(render_cmd)) == 0,
          "compute first: graphics queues installed");
    check(agxw_g17_job_submit(&e->job, render_cmd, sizeof(render_cmd), 2u, NULL) == 0,
          "compute first: first render submitted");
    check(submissions_counted(e, 1u, 1u), "compute first: the first render is counted once");
    fw_complete_gen(e, 1u, 1, 3000u, 3100u, 3200u, 3300u);
    check(agxw_g17_job_service(&e->job, &tag) == AGXW_G17_JOB_SERVICE_RETIRED && tag == 2u,
          "compute first: first render retired");
    check(agxw_g17_job_prepare_graphics(&e->job, render_cmd, sizeof(render_cmd)) == 0 &&
              agxw_g17_job_submit(&e->job, render_cmd, sizeof(render_cmd), 3u, NULL) == 0,
          "compute first: second render submitted");
    check(submissions_counted(e, 2u, 1u), "compute first: the second render is counted once");
    env_free_all(e);
    free(e);
    g_active_env = NULL;
}

/* ---- The firmware halted the GPU (agxw_g17_job_recover) ---- */

#define RECOVER_CDM_VA UINT64_C(0x1000108000)

struct recover_case
{
    struct test_env *e;
    uint8_t render[AGXW_G17_UAPI_RENDER_SIZE];
    uint8_t compute[AGXW_G17_UAPI_COMPUTE_SIZE];
    uint32_t draw;     /* newest generation of each queue */
    uint32_t dispatch;
    uint64_t tag;
};

static int recover_submit_draw(struct recover_case *c)
{
    const int r = agxw_g17_job_submit(&c->e->job, c->draw == 0u ? NULL : c->render,
                                      c->draw == 0u ? 0u : sizeof(c->render),
                                      0x1000u + c->draw + 1u, NULL);
    if (r == 0)
        c->draw++;
    return r;
}

static int recover_submit_dispatch(struct recover_case *c)
{
    const int r = agxw_g17_job_submit_compute_ex(&c->e->job, c->compute, sizeof(c->compute), NULL,
                                                 0x2000u + c->dispatch + 1u);
    if (r == 0)
        c->dispatch++;
    return r;
}

/* A running job object: one draw retired and, if asked, one dispatch. */
static int recover_begin(struct recover_case *c, int with_compute)
{
    static const struct ntasi_agx_uat_prot rw = {1, 2, 1, 0, 2, 0, 1};
    struct ntasi_agx_uat_path_snapshot journal[1];
    struct agxw_g17_job_vm vm;
    struct agxw_g17_job_ops jops;
    struct test_env *e;
    uint8_t *cdm_page;
    uint64_t cdm_pa = 0u;

    memset(c, 0, sizeof(*c));
    c->e = e = (struct test_env *)calloc(1u, sizeof(*e));
    if (e == NULL || setup_env(e) != 0)
        return -1;
    e->recoverable = 1;
    if ((cdm_page = env_alloc(e, TEST_PAGE, &cdm_pa)) == NULL)
        return -1;
    write_valid_cdm_stream(cdm_page);
    if (agxw_kernel_uat_map_pages(&e->user_vm, RECOVER_CDM_VA, &cdm_pa, 1u, &rw, journal, 1u) != 0)
        return -1;
    memset(&vm, 0, sizeof(vm));
    vm.mapper = &e->user_vm;
    vm.context = TEST_CTX;
    vm.ttb0 = rd64(e->ttbs, (size_t)TEST_CTX * 16u);
    vm.ttb1 = rd64(e->ttbs, (size_t)TEST_CTX * 16u + 8u);
    memset(&jops, 0, sizeof(jops));
    jops.context = e;
    jops.allocate = job_allocate;
    jops.read_physical = test_read_physical;
    build_render_cmd(c->render, 256u, 256u, 1u, 1u, UINT64_C(0x1000100000));
    build_compute_cmd(c->compute, AGXW_G17_COMPUTE_VISIBLE_COMPLETION, RECOVER_CDM_VA, 48u);
    if (agxw_g17_job_open(&e->job, &e->boot, &jops, e->gfx_data, &vm, c->render,
                          sizeof(c->render)) != 0 ||
        recover_submit_draw(c) != 0)
        return -1;
    fw_complete_gen(e, 1u, 1, 1000u, 1100u, 1200u, 1300u);
    if (agxw_g17_job_service(&e->job, &c->tag) != AGXW_G17_JOB_SERVICE_RETIRED)
        return -1;
    if (!with_compute)
        return 0;
    if (recover_submit_dispatch(c) != 0)
        return -1;
    fw_ack_compute_install(e);
    if (agxw_g17_job_service(&e->job, &c->tag) != AGXW_G17_JOB_SERVICE_PENDING)
        return -1;
    fw_complete_compute_gen(e, 1u, 1, 2000u, 2100u);
    return agxw_g17_job_service(&e->job, &c->tag) == AGXW_G17_JOB_SERVICE_RETIRED ? 0 : -1;
}

static void recover_end(struct recover_case *c)
{
    if (c->e != NULL)
    {
        env_free_all(c->e);
        free(c->e);
    }
    g_active_env = NULL;
}

/* Which queue configuration the draw's two kicks name. The shared record never asks
 * for a registration; the one of the first draw after a reset does, and names the
 * draw before it as the point the queue stands at. */
static int recover_config(const struct recover_case *c, uint32_t generation, int rearmed)
{
    static const uint32_t config_at[2] = {0xa800u, 0x12800u};
    static const uint32_t items_at[2] = {0x8000u, 0x10000u};
    const uint8_t *q = c->e->job.queues.cpu;
    for (uint32_t s = 0; s < 2u; s++)
    {
        const uint32_t absolute = 1u + (generation - 1u) * 3u + 1u;
        const size_t item = items_at[s] + (size_t)(absolute % AGXW_G17_GRAPHICS_POINTER_COUNT) * 8u;
        const size_t steady = config_at[s] + 0x100u, rearm = config_at[s] + 0x600u;
        if (rd32(q, steady + 0x52u) != 0u || rd32(q, steady + 0x62u) != 1u)
            return 0;
        if (rd64(q, item) != UINT64_C(0xfffffc20c0000000) + (rearmed ? rearm : steady))
            return 0;
        if (rearmed && (rd32(q, rearm + 0x26u) != 1u || rd32(q, rearm + 0x52u) != 1u ||
                        rd32(q, rearm + 0x62u) != 1u ||
                        rd64(q, rearm + 0x2au) != ((UINT64_C(1) << 40) | (generation - 1u))))
            return 0;
    }
    return 1;
}

/* The next draw (and dispatch) after a reset runs and retires like any other. */
static int recover_usable(struct recover_case *c, int with_compute)
{
    struct test_env *e = c->e;
    if (recover_submit_draw(c) != 0)
        return 0;
    fw_complete_gen(e, c->draw, 1, 5000u, 5100u, 5200u, 5300u);
    if (agxw_g17_job_service(&e->job, &c->tag) != AGXW_G17_JOB_SERVICE_RETIRED ||
        c->tag != 0x1000u + c->draw || !agxw_g17_job_retirement_proven(&e->job))
        return 0;
    if (!with_compute)
        return 1;
    if (recover_submit_dispatch(c) != 0)
        return 0;
    fw_complete_compute_gen(e, c->dispatch, 1, 6000u, 6100u);
    return agxw_g17_job_service(&e->job, &c->tag) == AGXW_G17_JOB_SERVICE_RETIRED &&
           c->tag == 0x2000u + c->dispatch && agxw_g17_job_retirement_proven(&e->job);
}

/* Draws in flight: the finished head retires as usual, the rest ends with the reset. */
static void test_recover_draws(uint32_t depth, uint32_t finished, int keep_list)
{
    struct recover_case c;
    struct test_env *e;
    check(recover_begin(&c, 0) == 0, "recover draws: job object running");
    e = c.e;
    if (e == NULL)
        return;
    for (uint32_t i = 0; i < depth; i++)
        check(recover_submit_draw(&c) == 0, "recover draws: draw submitted");
    check(agxw_g17_job_recover(&e->job) == AGXW_G17_JOB_ERR_BUSY && e->recoveries == 0u &&
              e->job.inflight_count == depth && !e->job.faulted &&
              e->job.recovery.attempts == 0u && e->boot.recovery_log.count == 1u &&
              e->boot.recovery_log.events[0].kind == AGXW_G17_RECOVERY_EVENT_NO_HALT &&
              e->boot.recovery_log.events[0].draws == depth &&
              e->boot.recovery_log.events[0].newest[0] == c.draw,
          "recover draws: a GPU that was not halted is left alone, and the wait logged");
    for (uint32_t i = 0; i < finished; i++)
        fw_complete_gen(e, 2u + i, 0, 1000u, 1100u, 1200u, 1300u);
    if (finished < depth)
        e->boot.signalled[0] = 0u;
    e->halted = 1;
    e->recover_keep_list = keep_list;
    for (uint32_t i = 0; i < finished; i++)
    {
        e->boot.signalled[0] |= (UINT64_C(1) << 10) | (UINT64_C(1) << 11);
        check(agxw_g17_job_service(&e->job, &c.tag) == AGXW_G17_JOB_SERVICE_RETIRED &&
                  c.tag == 0x1002u + i,
              "recover draws: a draw that finished before the halt retires");
    }
    check(agxw_g17_job_service(&e->job, &c.tag) == AGXW_G17_JOB_ERR_HALTED && !e->job.faulted &&
              !e->boot.faulted && e->job.inflight_count == depth - finished,
          "recover draws: service reports the halt and keeps the queue");
    check(agxw_g17_job_recover(&e->job) == 0 && e->recoveries == 1u &&
              e->job.inflight_count == 0u && !e->job.faulted && !e->boot.faulted,
          "recover draws: reset, nothing in flight");
    check(e->job.recovery.completed == 1u && e->job.recovery.ended_draws == depth - finished &&
              e->job.recovery.ended_computes == 0u &&
              (e->job.recovery.list[0] != 0u) == (keep_list != 0) &&
              rd64(e->job.job_list.cpu, 0u) == 0u && rd64(e->job.job_list.cpu, 8u) == TEST_JOB_LIST,
          "recover draws: what ended is recorded and the scheduler list is empty");
    check(e->boot.recovery_log.count == 2u &&
              e->boot.recovery_log.events[1].kind == AGXW_G17_RECOVERY_EVENT_HALT &&
              e->boot.recovery_log.events[1].draws == depth - finished &&
              e->boot.recovery_log.events[1].computes == 0u &&
              e->boot.recovery_log.events[1].newest[0] == c.draw,
          "recover draws: the halt is logged with what it met");
    check(e->job.recovery.pool_submitted == 2u * (1u + depth) &&
              e->job.recovery.pool_completed[0] == TEST_POOL_DONE &&
              e->job.recovery.pool_completed[1] == TEST_POOL_DONE + 1u,
          "recover draws: the shader pool's counts are recorded");
    for (uint32_t g = 2u + finished; g <= 1u + depth; g++)
        check(agxw_g17_job_generation_retired_proven(&e->job, g),
              "recover draws: every ended draw is retired");
    check(agxw_g17_job_retirement_proven(&e->job) && recover_usable(&c, 0),
          "recover draws: the next draw runs");
    check(recover_config(&c, c.draw, 1), "recover draws: and registers its queues again");
    check(recover_usable(&c, 0) && recover_config(&c, c.draw, 0),
          "recover draws: only that one does");
    recover_end(&c);
}

/* Two draws behind a reset, and a second reset before the first of them is done. */
static void test_recover_rearm(void)
{
    struct recover_case c;
    struct test_env *e;
    check(recover_begin(&c, 0) == 0, "recover rearm: job object running");
    e = c.e;
    if (e == NULL)
        return;
    for (uint32_t round = 1u; round <= 3u; round++)
    {
        check(recover_submit_draw(&c) == 0 && recover_submit_draw(&c) == 0 &&
                  recover_config(&c, c.draw - 1u, round != 1u) && recover_config(&c, c.draw, 0),
              "recover rearm: the first of two draws registers the queues");
        e->boot.signalled[0] = 0u;
        e->halted = 1;
        check(agxw_g17_job_service(&e->job, &c.tag) == AGXW_G17_JOB_ERR_HALTED &&
                  agxw_g17_job_recover(&e->job) == 0 && e->job.recovery.completed == round &&
                  e->job.inflight_count == 0u,
              "recover rearm: both ended by a reset");
    }
    check(recover_usable(&c, 0) && recover_config(&c, c.draw, 1) && recover_usable(&c, 0) &&
              recover_config(&c, c.draw, 0),
          "recover rearm: the next draws run");
    recover_end(&c);
}

/* Draws and dispatches in flight together, and the same again. */
static void test_recover_mixed(void)
{
    struct recover_case c;
    struct test_env *e;
    check(recover_begin(&c, 1) == 0, "recover mixed: job object running");
    e = c.e;
    if (e == NULL)
        return;
    for (uint32_t round = 1u; round <= 3u; round++)
    {
        const uint32_t draws = e->job.recovery.ended_draws;
        const uint32_t computes = e->job.recovery.ended_computes;
        check(recover_submit_dispatch(&c) == 0 && recover_submit_dispatch(&c) == 0,
              "recover mixed: dispatches submitted");
        /* Round 2: dispatches alone, behind a draw that retired as usual. */
        if (round != 2u)
            check(recover_submit_draw(&c) == 0, "recover mixed: draw behind them submitted");
        e->halted = 1;
        e->recover_keep_list = round == 3u;
        check(agxw_g17_job_service(&e->job, &c.tag) == AGXW_G17_JOB_ERR_HALTED,
              "recover mixed: service reports the halt");
        check(agxw_g17_job_recover(&e->job) == 0 && e->job.recovery.completed == round &&
                  e->job.recovery.ended_computes == computes + 2u &&
                  e->job.recovery.ended_draws == draws + (round != 2u) &&
                  e->job.inflight_count == 0u,
              "recover mixed: reset, all of them ended");
        check(rd32(e->job.compute_graph.cpu, AGXW_G17_COMPUTE_CONFIG + 0x100u + 0x52u) == 1u &&
                  rd64(e->job.compute_list.cpu, 0u) == 0u,
              "recover mixed: the compute queue is ready for its next kick");
        check(agxw_g17_job_retirement_proven(&e->job) &&
                  agxw_g17_job_compute_generation_retired_proven(&e->job, c.dispatch) &&
                  recover_usable(&c, 1),
              "recover mixed: the next draw and dispatch run");
    }
    recover_end(&c);
}

/* A halt found with nothing in flight is answered before the next command. */
static void test_recover_idle(void)
{
    struct recover_case c;
    struct test_env *e;
    check(recover_begin(&c, 1) == 0, "recover idle: job object running");
    e = c.e;
    if (e == NULL)
        return;
    e->halted = 1;
    check(recover_usable(&c, 1) && e->recoveries == 1u && e->job.recovery.completed == 1u,
          "recover idle: the next draw resets the GPU first");
    e->halted = 1;
    check(recover_submit_dispatch(&c) == 0 && e->recoveries == 2u,
          "recover idle: the next dispatch resets the GPU first");
    fw_complete_compute_gen(e, c.dispatch, 1, 1u, 2u);
    check(agxw_g17_job_service(&e->job, &c.tag) == AGXW_G17_JOB_SERVICE_RETIRED,
          "recover idle: and runs");
    recover_end(&c);
}

static int recover_filled(const struct agxw_g17_job_object *o, uint8_t value)
{
    const uint8_t *p = (const uint8_t *)o->memory.cpu;
    for (uint64_t i = 0; i < o->bytes; i++)
        if (p[i] != value)
            return 0;
    return o->bytes != 0u;
}

/* The target of a draw the reset ended starts over; one whose draws all finished,
 * and everything when only dispatches ended, keeps its tile lists. */
static void test_recover_targets(void)
{
    struct recover_case c;
    struct test_env *e;
    struct agxw_g17_job *j;
    check(recover_begin(&c, 1) == 0, "recover targets: job object running");
    e = c.e;
    if (e == NULL)
        return;
    j = &e->job;
    build_render_cmd(c.render, 512u, 256u, 1u, 1u, UINT64_C(0x1000100000));
    check(recover_usable(&c, 0) && j->target_cache_count == 2u && j->active_target_slot == 1u,
          "recover targets: a second target");
    for (uint32_t round = 0u; round < 2u; round++)
    {
        const struct agxw_g17_job_object *lists[2] = {&j->target, &j->target_cache_extra[0].target};
        const struct agxw_g17_job_object *tpc[2] = {&j->tpc, &j->target_cache_extra[0].tpc};
        const uint8_t left = round == 0u ? 0xa5u : 0u;
        uint8_t deflake[64];
        check((round == 0u ? recover_submit_dispatch(&c) : recover_submit_draw(&c)) == 0,
              "recover targets: work submitted");
        for (uint32_t s = 0; s < 2u; s++)
        {
            memset(lists[s]->memory.cpu, 0xa5, (size_t)lists[s]->bytes);
            memset(tpc[s]->memory.cpu, 0xa5, (size_t)tpc[s]->bytes);
        }
        memcpy(deflake, j->target_cache_extra[0].deflake.memory.cpu, sizeof(deflake));
        if (round != 0u)
            memset(j->target_cache_extra[0].deflake.memory.cpu, 0xa5, sizeof(deflake));
        memset(j->ta_status.memory.cpu, 0xa5, (size_t)j->ta_status.bytes);
        memset(j->fragment_status.memory.cpu, 0xa5, (size_t)j->fragment_status.bytes);
        memset(j->auxiliary.memory.cpu, 0xa5, (size_t)j->auxiliary.bytes);
        if (round != 0u) /* the draw's; before it, the last finished one's */
            e->boot.signalled[0] = 0u;
        e->halted = 1;
        check(agxw_g17_job_recover(j) == 0 && j->recovery.completed == round + 1u &&
                  j->recovery.targets_cleared == (round == 0u ? 0u : 2u),
              "recover targets: reset");
        check(recover_filled(lists[0], 0xa5u) && recover_filled(tpc[0], 0xa5u),
              "recover targets: a finished target is left alone");
        check(recover_filled(lists[1], left) && recover_filled(tpc[1], left) &&
                  recover_filled(&j->ta_status, left) && recover_filled(&j->fragment_status, left) &&
                  recover_filled(&j->auxiliary, left) &&
                  memcmp(deflake, j->target_cache_extra[0].deflake.memory.cpu, sizeof(deflake)) == 0,
              "recover targets: an interrupted one starts over");
    }
    check(recover_usable(&c, 1), "recover targets: the next draw runs");
    recover_end(&c);
}

/* What the reset cannot fix ends the job object, once, like any other fault. */
static void test_recover_failures(void)
{
    for (uint32_t kind = 0u; kind < 4u; kind++)
    {
        struct recover_case c;
        struct test_env *e;
        int r;
        check(recover_begin(&c, kind == 3u) == 0, "recover failures: job object running");
        e = c.e;
        if (e == NULL)
            return;
        check(recover_submit_draw(&c) == 0, "recover failures: draw submitted");
        e->boot.signalled[0] = 0u;
        e->halted = 1;
        if (kind == 0u)
            e->recover_status = AGXW_G17_BOOT_ERR_TIMEOUT;
        else if (kind == 1u)
            e->recover_stuck = 1;
        else if (kind == 2u)
            e->recoverable = 0;
        else
            e->job.inflight[e->job.inflight_head].phase = AGXW_G17_JOB_PHASE_TA;
        r = agxw_g17_job_recover(&e->job);
        if (kind == 0u)
            check(r == AGXW_G17_JOB_ERR_FIRMWARE, "recover failures: the handshake timed out");
        else if (kind == 1u)
            check(r == AGXW_G17_JOB_ERR_FIRMWARE && e->recoveries == 1u,
                  "recover failures: a queue is not at its target");
        else if (kind == 2u)
            check(r == AGXW_G17_JOB_ERR_BUSY && e->recoveries == 0u,
                  "recover failures: no recovery on this firmware");
        else
            check(r == AGXW_G17_JOB_ERR_STATE && e->recoveries == 0u,
                  "recover failures: a half kicked draw is not recoverable");
        check(e->job.inflight_count == 1u && e->job.recovery.completed == 0u,
              "recover failures: the queue is kept for the caller");
        agxw_g17_job_fail_stop(&e->job, r);
        check(e->job.faulted && e->boot.faulted, "recover failures: fail-stop faults the job object");
        check(recover_submit_draw(&c) != 0, "recover failures: nothing is accepted afterwards");
        recover_end(&c);
    }
}

/* Halted again before the queues stood at their targets: answered once more, not forever. */
static void test_recover_again(void)
{
    for (uint32_t again = 1u; again <= 2u; again++)
    {
        struct recover_case c;
        struct test_env *e;
        int r;
        check(recover_begin(&c, 0) == 0, "recover again: job object running");
        e = c.e;
        if (e == NULL)
            return;
        check(recover_submit_draw(&c) == 0, "recover again: draw submitted");
        e->boot.signalled[0] = 0u;
        e->halted = 1;
        e->recover_again = again;
        r = agxw_g17_job_recover(&e->job);
        check(e->recoveries == 2u && e->job.recovery.repeats == 1u,
              "recover again: the second halt is answered, a third is not");
        if (again == 1u)
            check(r == 0 && e->job.inflight_count == 0u && recover_usable(&c, 0),
                  "recover again: the next draw runs");
        else
            check(r == AGXW_G17_JOB_ERR_FIRMWARE && e->job.recovery.failed == 1u,
                  "recover again: a GPU that keeps halting is given up");
        recover_end(&c);
    }
}

/* The first dispatch installs queue 12: a halt there has no target to go on from. */
static void test_recover_compute_install(void)
{
    struct recover_case c;
    struct test_env *e;
    check(recover_begin(&c, 0) == 0, "recover install: job object running");
    e = c.e;
    if (e == NULL)
        return;
    check(recover_submit_dispatch(&c) == 0, "recover install: first dispatch submitted");
    e->halted = 1;
    check(agxw_g17_job_service(&e->job, &c.tag) == AGXW_G17_JOB_ERR_FIRMWARE && e->job.faulted &&
              e->recoveries == 0u,
          "recover install: a halt during the install stays fatal");
    recover_end(&c);
}

int main(void)
{
    test_memory_plan();
    test_pipeline_depth2_depth4_depth8();
    test_target_geometry_cache();
    test_uat_table_recycle_churn();
    test_compute_resource_planning();
    test_compute_matrix_descriptor_and_sksm();
    test_compute_pipeline_depth8_and_wrap();
    test_compute_first_submission_counts();
    for (uint32_t depth = 1u; depth <= 8u; depth++)
        for (uint32_t finished = 0u; finished < depth; finished += 3u)
            test_recover_draws(depth, finished, (depth & 1u) != 0u);
    test_recover_rearm();
    test_recover_mixed();
    test_recover_idle();
    test_recover_targets();
    test_recover_failures();
    test_recover_again();
    test_recover_compute_install();
    test_layered_render_and_zls();
    if (g_failures != 0)
    {
        fprintf(stderr, "agxw-g17-pipeline: FAILED (%d/%d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    printf("agxw-g17-pipeline: OK (%d checks)\n", g_checks);
    return 0;
}
