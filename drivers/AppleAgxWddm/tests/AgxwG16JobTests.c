/* SPDX-License-Identifier: MIT */
/*
 * The J715 (G16G) job backend end to end on the host: core/agxw_g16_job.c through the real agx3
 * dispatcher, the real agx16 session (g16/, on a fake platform whose firmware retires by script),
 * the real kernel UAT mapper and the KMD's census verifier (agxw_g17_vm_objects_check with the
 * driver-range rule). Open and census, command checks, submit/busy/service/retire with the tag,
 * the proofs and timestamps, hand-off to a second VM (a new binding generation) and back, the
 * attachment lists, a TTBAT mismatch, a timeout that faults the boot and stops the ASC.
 *
 * G2 (FAILURE-MODES-g16g-25g83.md; the case names are the document's):
 *   - flush (C3): J715 never skips the direct WriteBack flush; other profiles keep upstream's rule;
 *   - losses (R6, R7): every path that ends the session (a boot fault, the GPU-off, a failed run
 *     after RUN, a retained stop, a job timeout) publishes S1 through the backend's lost hook
 *     before the ASC stops.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_agx3_job.h"
#include "agxw_agx3_boot.h"
#include "agxw_g16_boot.h"
#include "agxw_kernel_uat.h"
#include "agxw_profile.h"
#include "agx16_session.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } else { printf("ok   "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- fake RAM: host memory behind fake 16 KiB-aligned PAs ---- */
#define RAM_PA UINT64_C(0x800000000)
#define RAM_BYTES (UINT64_C(512) << 20)
static uint8_t *ram;
static uint64_t ram_used;
static uint64_t now_us_v = 1000;

static uint8_t *pa_cpu(uint64_t pa) { return (pa >= RAM_PA && pa < RAM_PA + RAM_BYTES) ? ram + (pa - RAM_PA) : NULL; }

static int p_alloc(void *c, uint64_t bytes, uint64_t *pa, uint8_t **cpu)
{
    (void)c;
    uint64_t b = (bytes + 0x3fff) & ~UINT64_C(0x3fff);
    if (ram_used + b > RAM_BYTES)
        return -1;
    *pa = RAM_PA + ram_used;
    *cpu = ram + ram_used;
    memset(*cpu, 0, b);
    ram_used += b;
    return 0;
}
static uint8_t *p_ram(void *c, uint64_t pa, uint64_t bytes) { (void)c; (void)bytes; return pa_cpu(pa); }
static uint32_t p_rd32(void *c, uint64_t pa) { (void)c; return (pa & 0xffff) == 0x8114 ? (1u << 17) : 0u; } /* I2A empty, A2I not full */
static void p_wr32(void *c, uint64_t pa, uint32_t v) { (void)c; (void)pa; (void)v; }
static uint64_t p_rd64(void *c, uint64_t pa) { (void)c; (void)pa; return 0; }
static uint64_t doorbells;
static void p_wr64(void *c, uint64_t pa, uint64_t v) { (void)c; (void)v; if ((pa & 0xffff) == 0x8808) doorbells++; }
static void p_nop(void *c, void *p, uint64_t n) { (void)c; (void)p; (void)n; }
static void p_udelay(void *c, uint32_t us) { (void)c; now_us_v += us; }
static uint64_t p_now(void *c) { (void)c; return now_us_v; }
static void p_log(void *c, const char *m) { (void)c; printf("     agx16: %s\n", m); }
static const struct agx16_platform_ops pops = {
    .rd32 = p_rd32, .wr32 = p_wr32, .rd64 = p_rd64, .wr64 = p_wr64, .alloc = p_alloc, .ram = p_ram,
    .clean = p_nop, .invalidate = p_nop, .udelay = p_udelay, .now_us = p_now, .log = p_log,
};
static struct agx16_session sess;

/* ---- fake boot ---- */
static uint8_t handoff_buf[0x4000], ttbat_buf[0x4000];
static int b_run(struct agxw_g17_boot *b) { (void)b; return 0; }
static int b_poll(struct agxw_g17_boot *b) { (void)b; return 0; }
static int stops, losts;
/* the order of the backend's lost hook (L) and ASC stops (S) */
static char events[64];
static size_t n_events;
static void event(char c) { if (n_events + 1 < sizeof(events)) { events[n_events++] = c; events[n_events] = 0; } }
static void events_reset(void) { n_events = 0; events[0] = 0; }
static void b_stop(struct agxw_g17_boot *b) { (void)b; stops++; event('S'); }
static void b_asc(struct agxw_g17_boot *b, uint32_t *x, uint32_t *y, uint32_t *z) { (void)b; *x = *y = *z = 0; }
static struct agx16_session *b_sess(struct agxw_g17_boot *b) { (void)b; return &sess; }
/* what km/AppleAgxWddmJ715Gpu.c J715Lost does */
static void b_lost(struct agxw_g17_boot *b) { (void)b; losts++; event('L'); sess.ready = false; (void)agx16_session_set_pstate(&sess, AGX16_PSTATE_BOOT); }
static const struct agxw_g16_backend backend = {b_run, b_poll, b_stop, b_asc, b_sess, b_lost};
/* a run that fails after it started the ASC */
static int b_run_fails(struct agxw_g17_boot *b) { b->trace.cpu_started_mask = 1u; return AGXW_G17_BOOT_ERR_PROTOCOL; }
static const struct agxw_g16_backend backend_fails = {b_run_fails, b_poll, b_stop, b_asc, b_sess, b_lost};
static uint32_t o_r32(void *c, uint32_t w, uint32_t o) { (void)c; (void)w; (void)o; return 0; }
static void o_w32(void *c, uint32_t w, uint32_t o, uint32_t v) { (void)c; (void)w; (void)o; (void)v; }
static uint64_t o_r64(void *c, uint32_t w, uint32_t o) { (void)c; (void)w; (void)o; return 0; }
static void o_w64(void *c, uint32_t w, uint32_t o, uint64_t v) { (void)c; (void)w; (void)o; (void)v; }
static void o_us(void *c, uint32_t us) { (void)c; now_us_v += us; }
static uint64_t o_ctr(void *c) { (void)c; return now_us_v * 24u; }
static void o_bar(void *c) { (void)c; }
static int tlbis;
static void o_tlbi(void *c) { (void)c; tlbis++; }
static void o_tlbi_asid(void *c, uint32_t a) { (void)c; (void)a; tlbis++; }
static struct agxw_g17_boot boot;

/* ---- fake VidMm/KMD page tables for the mapper (any RAM page) ---- */
static int32_t m_alloc(void *c, uint32_t level, struct agxw_kernel_uat_page *out)
{
    (void)c; (void)level;
    uint64_t pa; uint8_t *cpu;
    if (p_alloc(NULL, 0x4000, &pa, &cpu)) return -1;
    out->physical_address = pa; out->cpu_cookie = (uint64_t)(uintptr_t)cpu; out->platform_cookie = pa;
    return 0;
}
static void m_free(void *c, const struct agxw_kernel_uat_page *p) { (void)c; (void)p; }
static int32_t m_rd(void *c, const struct agxw_kernel_uat_page *p, uint32_t off, uint64_t *v)
{ (void)c; memcpy(v, (uint8_t *)(uintptr_t)p->cpu_cookie + off, 8); return 0; }
static int32_t m_wr(void *c, const struct agxw_kernel_uat_page *p, uint32_t off, uint64_t v)
{ (void)c; memcpy((uint8_t *)(uintptr_t)p->cpu_cookie + off, &v, 8); return 0; }
static void m_sync(void *c) { (void)c; }
static int32_t m_resolve(void *c, uint64_t pa, struct agxw_kernel_uat_page *out)
{ (void)c; uint8_t *cpu = pa_cpu(pa); if (!cpu) return -1; out->physical_address = pa; out->cpu_cookie = (uint64_t)(uintptr_t)cpu; out->platform_cookie = 0; return 0; }

struct vmx { struct agxw_kernel_uat_mapper m; uint64_t root, empty; };
static void vm_make(struct vmx *v)
{
    static const struct ntasi_agx_uat_params geo = {42, 42};
    static int ctx_token; struct agxw_kernel_uat_ops ops = {&ctx_token, m_alloc, m_free, m_rd, m_wr, m_sync, m_resolve};
    struct agxw_kernel_uat_page r0, r1;
    uint8_t *cpu;
    p_alloc(NULL, 0x4000, &v->root, &cpu); r0.physical_address = v->root; r0.cpu_cookie = (uint64_t)(uintptr_t)cpu; r0.platform_cookie = v->root;
    p_alloc(NULL, 0x4000, &v->empty, &cpu); r1.physical_address = v->empty; r1.cpu_cookie = (uint64_t)(uintptr_t)cpu; r1.platform_cookie = v->empty;
    agxw_kernel_uat_init(&v->m, &ops);
    int rc = agxw_kernel_uat_configure_geometry(&v->m, &r0, &r1, 0x4000, (UINT64_C(1) << 42) - 0x8000, &geo);
    CHECK(rc == 0, "mapper configure %d", rc);
}

/* a client page with the user class (VidMm-like) */
static uint64_t client_page(struct vmx *v, uint64_t va, uint8_t **cpu_out)
{
    struct ntasi_agx_uat_prot prot;
    struct ntasi_agx_uat_path_snapshot j[1];
    uint64_t pa; uint8_t *cpu;
    ntasi_agx_uat_user_protection(true, true, &prot);
    p_alloc(NULL, 0x4000, &pa, &cpu);
    int rc = agxw_kernel_uat_map_pages(&v->m, va, &pa, 1, &prot, j, 1);
    CHECK(rc == 0, "client page map at 0x%llx rc %d", (unsigned long long)va, rc);
    if (cpu_out) *cpu_out = cpu;
    return pa;
}

static void wr32(uint8_t *b, size_t o, uint32_t v) { memcpy(b + o, &v, 4); }

/* simulate the firmware retiring compute job n */
static void fw_retire(uint32_t n)
{
    struct agx16_obj *g = sess.g;
    wr32(g[G_C_USER_STAMP].cpu, 0, agx16_stamp(n));
    wr32(g[G_C_FW_STAMP].cpu, 0, agx16_stamp(n));
    wr32(g[G_C_QSTATE].cpu, AGX16_QSTATE_READ, n % AGX16_QUEUE_CAP);
    wr32(sess.chan_state[AGX16_CH_COMPUTE].cpu, AGX16_STATE_COMPLETION, sess.producer[AGX16_CH_COMPUTE]);
    wr32(sess.chan_state[AGX16_CH_COMPUTE].cpu, AGX16_STATE_READ, sess.producer[AGX16_CH_COMPUTE]);
}

static const struct ntasi_agx_uat_prot kmd_prot = {1, 2, 1, 0, 2, 0, 1}; /* AgxwG17rObjectProt */

static int kmd_census_ok(struct agxw_g17_job *job, struct vmx *v, uint32_t *count_out)
{
    const struct agxw_g17_job_object *list[AGXW_G17_JOB_MAX_USER_OBJECTS];
    static struct agxw_g17_vm_object objs[AGXW_G17_JOB_MAX_USER_OBJECTS];
    static uint64_t pages[256];
    static struct ntasi_agx_uat_path_snapshot jr[256];
    struct agxw_g17_vm_check chk;
    const struct agxw_hardware_profile *prof = agxw_profile_lookup(AGXW_PROFILE_J715);
    uint32_t n = agxw_g17_job_collect_objects(job, list, AGXW_G17_JOB_MAX_USER_OBJECTS);
    if (count_out) *count_out = n;
    if (n == 0) return 0;
    for (uint32_t i = 0; i < n; i++) {
        if (list[i]->bytes / 0x4000 > 256 || !agxw_profile_in_driver_range(prof, list[i]->va, list[i]->bytes)) {
            printf("     census %u va 0x%llx bytes 0x%llx refused by the KMD's collect check\n", i,
                   (unsigned long long)list[i]->va, (unsigned long long)list[i]->bytes);
            return 0;
        }
        objs[i].va = list[i]->va; objs[i].physical = list[i]->memory.physical;
        objs[i].pages = (uint32_t)(list[i]->bytes / 0x4000); objs[i].reserved = 0;
    }
    int rc = agxw_g17_vm_objects_check(&v->m, objs, n, &kmd_prot, pages, jr, 256, 0, &chk);
    if (rc != 0) printf("     vm_objects_check rc %d mismatched %u first_bad 0x%llx\n", rc, chk.mismatched, (unsigned long long)chk.first_bad_va);
    return rc == 0;
}

static void compute_payload(uint8_t *p, uint64_t base, uint64_t end)
{
    memset(p, 0, AGXW_G17_UAPI_COMPUTE_SIZE);
    memcpy(p + 8, &base, 8);
    memcpy(p + 16, &end, 8);
}

/* the GLOBALS p-state selectors as the firmware reads them */
static int selectors_are(uint32_t v)
{
    static const uint32_t at[3] = {AGX16_GLOBALS_PSTATE0, AGX16_GLOBALS_PSTATE1, AGX16_GLOBALS_PSTATE2};
    for (int k = 0; k < 3; k++) {
        uint32_t x;
        memcpy(&x, sess.obj[AGX16_GLOBALS].cpu + at[k], 4);
        if (x != v)
            return 0;
    }
    return 1;
}

/* C3: the per-submit direct WriteBack flush (AgxwSkipDirectFlush) */
static void flush_policy_tests(void)
{
    const struct agxw_hardware_profile *j715 = agxw_profile_lookup(AGXW_PROFILE_J715);
    for (int32_t policy = -1; policy <= 1; policy++)
        for (uint32_t gen = 13; gen <= 17; gen += 3)
            CHECK(agxw_profile_skip_direct_flush(j715, gen, policy) == 0,
                  "flush: J715 never skips (policy %d, generation %u)", policy, gen);
    CHECK(agxw_profile_gpu_generation(j715) == 16, "flush: J715 is generation 16");
    CHECK(agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_T6000_G13), 13, -1) == 0,
          "flush: other profiles unchanged: auto cleans on G13");
    CHECK(agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_G14), 14, -1) == 1 &&
              agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_J516C), 15, -1) == 1 &&
              agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_J813), 17, -1) == 1,
          "flush: other profiles unchanged: auto skips on G14, G15C, G17G");
    CHECK(agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_T8132), 16, -1) == 1,
          "flush: other profiles unchanged: upstream's T8132 profile (26B123) keeps upstream's rule");
    CHECK(agxw_profile_skip_direct_flush(NULL, 16, -1) == 1 && agxw_profile_skip_direct_flush(NULL, 13, -1) == 0,
          "flush: other profiles unchanged: no profile yet, the generation decides");
    CHECK(agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_G14), 14, 0) == 0 &&
              agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_T6000_G13), 13, 1) == 1,
          "flush: other profiles unchanged: the registry decides (0 cleans, 1 skips)");
}

int main(void)
{
    ram = aligned_alloc(0x4000, RAM_BYTES);
    if (!ram) return 2;
    memset(ram, 0, RAM_BYTES);

    /* agx16 session as J715Run prepares it */
    sess.ops = &pops;
    sess.r.asc = 0x302600000ull; sess.r.sgx = 0x300000000ull;
    sess.render = true; sess.pb_heap_blocks = 64;
    {
        static const uint32_t core_mhz[16] = {0, 338, 618, 796, 836, 928, 952, 1056, 1053, 1170, 1152, 1278, 1204, 1338, 1326, 1470};
        static const uint32_t core_mv[16] = {125, 635, 645, 680, 725, 725, 785, 785, 845, 845, 885, 885, 930, 930, 1005, 1005};
        static const uint32_t sram_mv[16] = {780, 780, 780, 780, 780, 780, 785, 785, 845, 845, 885, 885, 930, 930, 1005, 1005};
        CHECK(agx16_perf_from_states(core_mhz, core_mv, core_mhz, sram_mv, &sess.perf) == 0, "perf tables");
        sess.power_sample_clks = 200000;
    }
    int rc = agx16_session_prepare(&sess, NULL);
    CHECK(rc == 0, "agx16_session_prepare (render) rc %d", rc);
    /* the boot-time no-launch job (n = 1) retired */
    sess.c_jobs = 1; sess.producer[AGX16_CH_COMPUTE] = 1;
    wr32(sess.g[G_C_QSTATE].cpu, AGX16_QSTATE_READ, 1); wr32(sess.g[G_C_QSTATE].cpu, AGX16_QSTATE_WRITE, 1);
    wr32(sess.chan_state[AGX16_CH_COMPUTE].cpu, AGX16_STATE_READ, 1);
    sess.settle_us = 100; sess.poll_us = 20;

    /* boot */
    struct agxw_g17_boot_config cfg;
    struct agxw_g17_boot_ops bops;
    memset(&cfg, 0, sizeof cfg); memset(&bops, 0, sizeof bops);
    cfg.regions[AGXW_G17_REGION_HANDOFF].cpu = handoff_buf; cfg.regions[AGXW_G17_REGION_HANDOFF].size = 0x4000;
    cfg.regions[AGXW_G17_REGION_TTBS].cpu = ttbat_buf; cfg.regions[AGXW_G17_REGION_TTBS].size = 0x4000;
    cfg.counter_hz = 24000000; cfg.g16 = &backend;
    bops.read32 = o_r32; bops.write32 = o_w32; bops.read64 = o_r64; bops.write64 = o_w64;
    bops.sleep_us = o_us; bops.stall_us = o_us; bops.counter = o_ctr; bops.barrier = o_bar;
    bops.tlbi_all = o_tlbi; bops.tlbi_asid = o_tlbi_asid;
    rc = agxw_g17_boot_run(&boot, &bops, &cfg);
    CHECK(rc == 0 && boot.running, "boot run rc %d running %u", rc, boot.running);

    /* VM A, published at TTBAT[5] as the KMD's shared context does */
    static struct vmx A, B;
    vm_make(&A); vm_make(&B);
    uint64_t ttbA = A.root | 1 | (UINT64_C(5) << 48), ttbB = B.root | 1 | (UINT64_C(5) << 48);
    rc = agxw_g17_boot_publish_context(&boot, 5, ttbA, 0);
    CHECK(rc == 0, "publish TTBAT[5] = A rc %d", rc);
    uint8_t *streamA; client_page(&A, UINT64_C(0x200000000), &streamA);
    uint8_t *streamB; client_page(&B, UINT64_C(0x300000000), &streamB);

    static struct agxw_g17_job job; /* ExAllocatePool2: zeroed */
    struct agxw_g17_job_ops jops;
    memset(&jops, 0, sizeof jops);
    jops.allocate = NULL;
    /* the KMD's allocate: exactly bytes, contiguous */
    extern int harness_alloc(void *, uint32_t, uint64_t, struct agxw_g17_job_memory *);
    jops.allocate = harness_alloc;
    struct agxw_g17_job_vm jvm = {&A.m, 5, ttbA, 0};
    uint8_t pay[AGXW_G17_UAPI_COMPUTE_SIZE];
    compute_payload(pay, UINT64_C(0x200000000), UINT64_C(0x200000000) + 0x30);

    rc = agxw_g17_job_open_compute(&job, &boot, &jops, NULL, &jvm, pay, sizeof pay);
    CHECK(rc == 0 && job.published && job.g16 != NULL, "open_compute rc %d published %u", rc, job.published);
    CHECK((boot.job_contexts & (UINT64_C(1) << 5)) != 0, "job_contexts has 5");
    uint32_t cnt = 0;
    CHECK(kmd_census_ok(&job, &A, &cnt), "KMD collect + vm_objects_check accept the census in A (%u records)", cnt);
    CHECK(agxw_g17_job_retirement_proven(&job) == 1 && agxw_g17_job_handoff_ready(&job) == 1, "idle job: retirement proven");

    rc = agxw_g17_job_check_compute_vm(&job, &A.m, pay, sizeof pay);
    CHECK(rc == 0, "check_compute_vm(A) rc %d", rc);
    /* a stream in the driver range is refused */
    uint8_t bad[AGXW_G17_UAPI_COMPUTE_SIZE];
    compute_payload(bad, UINT64_C(0x7040000000), UINT64_C(0x7040000000) + 0x30);
    rc = agxw_g17_job_check_compute_vm(&job, &A.m, bad, sizeof bad);
    CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE, "stream in the driver range refused (%d)", rc);
    /* VM B's stream is not mapped in A */
    uint8_t pb[AGXW_G17_UAPI_COMPUTE_SIZE];
    compute_payload(pb, UINT64_C(0x300000000), UINT64_C(0x300000000) + 0x30);
    rc = agxw_g17_job_check_compute_vm(&job, &A.m, pb, sizeof pb);
    CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE, "B's stream refused against A (%d)", rc);

    /* submit + service */
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x1234);
    CHECK(rc == 0, "submit_compute rc %d", rc);
    CHECK(job.compute_submitted_generation == 1 && job.inflight_count == 1 && job.inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE,
          "after submit: gen %u count %u phase %u", job.compute_submitted_generation, job.inflight_count, job.inflight_phase);
    CHECK(agxw_g17_job_retirement_proven(&job) == 0, "in flight: retirement not proven");
    CHECK(agxw_g17_job_can_pipeline_compute(&job) == 0, "no pipelining");
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x1235);
    CHECK(rc == AGXW_G17_JOB_ERR_BUSY, "second submit while in flight: BUSY (%d)", rc);
    uint64_t tag = 0;
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_PENDING, "service pending (%d)", rc);
    fw_retire(2);
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_PENDING, "service settling (%d)", rc);
    now_us_v += 200;
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1234, "service retired (%d) tag 0x%llx", rc, (unsigned long long)tag);
    CHECK(agxw_g17_job_retirement_proven(&job) == 1, "retirement proven after the last retirement");
    CHECK(agxw_g17_job_compute_generation_retired_proven(&job, 1) == 1, "generation 1 retired proven");
    uint64_t cs = 0, ce = 0;
    CHECK(agxw_g17_job_read_compute_timestamps(&job, 1, &cs, &ce) == 1, "timestamps %llu..%llu", (unsigned long long)cs, (unsigned long long)ce);
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_IDLE, "idle after (%d)", rc);

    /* hand-off to B (slow path): retract, rebind NO_SCRUB|ALLOW_ALIASED, publish */
    rc = agxw_g17_boot_redirect_context(&boot, 5, A.empty | 1 | (UINT64_C(5) << 48), 0);
    CHECK(rc == 0, "retract A rc %d", rc);
    struct agxw_g17_job_vm jvmB = {&B.m, 5, ttbB, 0};
    const uint8_t gen_before = sess.binding_generation ? sess.binding_generation : 1u;
    rc = agxw_g17_job_handoff(&job, &jvmB);
    CHECK(rc == 0, "handoff to B rc %d detail 0x%llx", rc, (unsigned long long)job.handoff_detail);
    CHECK(sess.binding_generation == (uint8_t)(gen_before + 1u),
          "new roots: binding generation %u -> %u", gen_before, sess.binding_generation);
    {
        /* attachments: client memory is taken, the driver range and a zero size are refused */
        struct { uint64_t pointer, size; uint32_t pad, flags; } a[2] = {{UINT64_C(0x300000000), 0x4000, 0, 0},
                                                                         {UINT64_C(0x7041000000), 0x4000, 0, 0}};
        rc = agxw_g17_job_set_attachments(&job, NULL, 0, NULL, 0, &a[0], 1);
        CHECK(rc == 0, "a compute attachment in client memory taken (%d)", rc);
        rc = agxw_g17_job_set_attachments(&job, NULL, 0, NULL, 0, &a[1], 1);
        CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE, "an attachment in the driver range refused (%d)", rc);
        a[0].size = 0;
        rc = agxw_g17_job_set_attachments(&job, &a[0], 1, NULL, 0, NULL, 0);
        CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE, "a zero-size attachment refused (%d)", rc);
        rc = agxw_g17_job_set_attachments(&job, NULL, 0, NULL, 0, NULL, 0);
        CHECK(rc == 0, "the lists cleared (%d)", rc);
    }
    CHECK(kmd_census_ok(&job, &B, &cnt), "KMD verifier accepts the census in B (%u)", cnt);
    rc = agxw_g17_boot_replace_context(&boot, 5, ttbB, 0);
    CHECK(rc == 0, "publish B rc %d", rc);
    compute_payload(pb, UINT64_C(0x300000000), UINT64_C(0x300000000) + 0x30);
    rc = agxw_g17_job_submit_compute_ex(&job, pb, sizeof pb, NULL, 0x2000);
    CHECK(rc == 0, "submit in B rc %d", rc);
    fw_retire(3); now_us_v += 200;
    (void)agxw_g17_job_service(&job, &tag);
    now_us_v += 200;
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x2000, "B retired (%d)", rc);

    /* back to A: census already aliased there (ALLOW_ALIASED adopts) */
    rc = agxw_g17_boot_redirect_context(&boot, 5, B.empty | 1 | (UINT64_C(5) << 48), 0);
    rc = agxw_g17_job_handoff(&job, &jvm);
    CHECK(rc == 0, "handoff back to A (aliased census) rc %d", rc);
    rc = agxw_g17_boot_replace_context(&boot, 5, ttbA, 0);
    CHECK(kmd_census_ok(&job, &A, &cnt), "A census still intact (%u)", cnt);

    /* submit while TTBAT names another root: refused, nothing posted */
    rc = agxw_g17_boot_replace_context(&boot, 5, ttbB, 0);
    uint32_t before = sess.c_jobs;
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x3000);
    CHECK(rc == AGXW_G17_JOB_ERR_STATE && sess.job.kind == 0 && sess.c_jobs == before, "TTBAT mismatch: STATE (%d)", rc);
    rc = agxw_g17_boot_replace_context(&boot, 5, ttbA, 0);

    /* G2 (FAILURE-MODES-g16g-25g83.md C3) */
    flush_policy_tests();

    /* a job that never retires: agx16's host timeout (AGX16_JOB_TIMEOUT_US, 5 s) faults the job and the boot,
     * run at a raised state: S1 again before the ASC stops (R2, R6) */
    CHECK(agx16_session_set_pstate(&sess, 9) == 0 && selectors_are(900), "raised to S9 before the timeout");
    events_reset();
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x4000);
    CHECK(rc == 0, "submit (to time out) rc %d", rc);
    now_us_v += AGX16_JOB_TIMEOUT_US + 100000u;
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_ERR_TIMEOUT && job.faulted && boot.faulted && stops == 1,
          "timeout -> %d faulted %u boot faulted %u stops %d", rc, job.faulted, boot.faulted, stops);
    CHECK(strcmp(events, "LS") == 0 && selectors_are(100), "loss: S1 before the ASC stop after the timeout (%s)", events);
    CHECK(agxw_g17_job_retirement_proven(&job) == 0, "faulted: retirement not proven");
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc < 0, "service after fault (%d)", rc);

    /* ======== the KMD's own losses, each on a boot of its own (R6, R7) ======== */
    static struct agxw_g17_boot boot4, boot5, boot6, boot7;
    /* the KMD's own losses: a boot fault (AgxwG17rHaltLocked, a TDR), the GPU-off, a run that fails after RUN, a
     * retained stop */
    rc = agxw_g17_boot_run(&boot4, &bops, &cfg);
    CHECK(rc == 0 && agx16_session_set_pstate(&sess, 9) == 0, "boot 4 running, S9");
    sess.ready = true;
    events_reset();
    agxw_g17_boot_fault(&boot4, AGXW_G17_BOOT_ERR_REPORT, UINT64_C(0x544452));
    CHECK(boot4.faulted && !sess.ready && strcmp(events, "LS") == 0 && selectors_are(100),
          "loss: a boot fault publishes S1 before the ASC stop (%s)", events);
    rc = agxw_g17_boot_run(&boot5, &bops, &cfg);
    CHECK(rc == 0 && agx16_session_set_pstate(&sess, 9) == 0, "boot 5 running, S9");
    events_reset();
    {
        struct agxw_g17_gpu_off_result off;
        rc = agxw_g17_boot_gpu_off(&boot5, &off);
    }
    CHECK(rc == 0 && boot5.powered_off && strcmp(events, "LS") == 0 && selectors_are(100),
          "loss: S1 before the ASC stop (GPU-off; the stop accepted with RUN clear) (%d, %s)", rc, events);
    CHECK(agx16_session_set_pstate(&sess, 9) == 0, "S9 again");
    events_reset();
    agxw_g17_boot_fault(&boot5, AGXW_G17_BOOT_ERR_REPORT, 0u);
    CHECK(strcmp(events, "L") == 0 && selectors_are(100),
          "loss: a fault after the GPU-off publishes S1 and stops nothing again (%s)", events);
    {
        struct agxw_g17_boot_config cfg_fails = cfg;
        cfg_fails.g16 = &backend_fails;
        CHECK(agx16_session_set_pstate(&sess, 9) == 0, "S9 before a failing run");
        events_reset();
        rc = agxw_g17_boot_run(&boot6, &bops, &cfg_fails);
        CHECK(rc == AGXW_G17_BOOT_ERR_PROTOCOL && boot6.faulted && strcmp(events, "LS") == 0 && selectors_are(100),
              "loss: a run that fails after RUN publishes S1 before the ASC stop (%d, %s)", rc, events);
    }
    rc = agxw_g17_boot_run(&boot7, &bops, &cfg);
    CHECK(rc == 0 && agx16_session_set_pstate(&sess, 9) == 0, "boot 7 running, S9");
    events_reset();
    rc = agxw_g17_boot_stop_retained(&boot7);
    CHECK(rc == 0 && strcmp(events, "LS") == 0 && selectors_are(100),
          "loss: a retained stop publishes S1 before the ASC stop (%d, %s)", rc, events);

    printf("%s (%d failures)\n", fails ? "FAILED" : "PASSED", fails);
    return fails != 0;
}

int harness_alloc(void *c, uint32_t purpose, uint64_t bytes, struct agxw_g17_job_memory *out)
{
    (void)c; (void)purpose;
    uint64_t pa; uint8_t *cpu;
    if (p_alloc(NULL, bytes, &pa, &cpu)) return -1;
    out->cpu = cpu; out->physical = pa; out->bytes = bytes;
    return 0;
}
