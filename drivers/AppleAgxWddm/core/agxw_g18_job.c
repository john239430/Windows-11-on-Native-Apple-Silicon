/* SPDX-License-Identifier: MIT */
/*
 * T8152 / G18G (J804 / J873) unified render & compute job engine.
 *
 * Clean-room C11 port of public aurora-silicon/linux
 * drivers/gpu/drm/asahi/g18/ (queue, runtime, buffer, initdata)
 * (GPL-2.0-only OR MIT, MIT option).
 */
#include "agxw_g18_job.h"
#include "agxw_g18_boot.h"
#include "agxw_g18_compute.h"
#include "agxw_g18_render.h"
#include "agxw_g18_uma.h"

#include <string.h>

#define PAGE_BYTES UINT64_C(0x4000)
#define KBASE AGXW_G18_KERNEL_BASE
#define COMPACT_BIAS AGXW_G18_COMPACT_BIAS

/* Fixed G18G address-map reservations (g18/address_map.rs). */
#define VA_GRAPHICS_QUEUE_HIGH (KBASE + UINT64_C(0xc2000000))
#define VA_GRAPHICS_QUEUE_BYTES 0x8000u
#define VA_GRAPHICS_ENTRY_HIGH (KBASE + UINT64_C(0x00500000))
#define VA_GRAPHICS_ENTRY_LOW UINT64_C(0x7011000000)
#define VA_ENTRY_RING_BYTES 0x20000u

#define VA_GRAPHICS_JOB_HIGH (KBASE + UINT64_C(0xc2100000))
#define VA_GRAPHICS_JOB_LOW UINT64_C(0x7012000000)
#define VA_GRAPHICS_JOB_BYTES 0x8000u
#define VA_GRAPHICS_SIGNALS (KBASE + UINT64_C(0xc2180000))
#define VA_GRAPHICS_SIGNALS_BYTES 0x10000u
#define VA_GRAPHICS_SCHED_START (KBASE + UINT64_C(0xc2200000))

#define VA_GRAPHICS_PB_HIGH (KBASE + UINT64_C(0xc2300000))
#define VA_PB_GRAPH (VA_GRAPHICS_PB_HIGH + UINT64_C(0x4000))
#define VA_PB_PAGE_LIST_HIGH (VA_GRAPHICS_PB_HIGH + UINT64_C(0x10000))
#define VA_PB_METRICS_HIGH (VA_GRAPHICS_PB_HIGH + UINT64_C(0x30000))
#define VA_PB_PAGE_LIST_BYTES 0x1c000u

#define VA_GRAPHICS_TARGET_OFFSET UINT64_C(0x01000000)
#define VA_GRAPHICS_PB_OFFSET UINT64_C(0x02000000)
#define VA_PB_PAGE_LIST_LOW VA_GRAPHICS_PB_OFFSET
#define VA_PB_METRICS_LOW (VA_GRAPHICS_PB_OFFSET + UINT64_C(0x20000))
#define VA_PB_SCENE_SCRATCH (VA_GRAPHICS_PB_OFFSET + UINT64_C(0x28000))
#define VA_PB_DISCARD (VA_GRAPHICS_PB_OFFSET + UINT64_C(0x30000))
#define VA_PB_BLOCKS (VA_GRAPHICS_PB_OFFSET + UINT64_C(0x100000))

/* Render UMA pool (slot 0, 24 x 1 MiB blocks). */
#define VA_GRAPHICS_UMA_HIGH (KBASE + UINT64_C(0xc3000000))
#define VA_GRAPHICS_UMA_LIST (VA_GRAPHICS_UMA_HIGH + UINT64_C(0x34000))
#define VA_GRAPHICS_UMA_STATE (VA_GRAPHICS_UMA_HIGH + UINT64_C(0x38000))
#define VA_GRAPHICS_UMA_COUNTER (VA_GRAPHICS_UMA_HIGH + UINT64_C(0x3c000))
#define VA_GRAPHICS_UMA_BACKING (VA_GRAPHICS_UMA_HIGH + UINT64_C(0x100000))
#define VA_POOL_DIRECTORY UINT64_C(0x7002000000)
#define VA_POOL_BLOCK_LIST UINT64_C(0x7004000000)
#define VA_POOL_BLOCKS UINT64_C(0x7005000000)
#define VA_POOL_BLOCK_STRIDE UINT64_C(0x200000)
#define RENDER_UMA_BLOCKS 24u
#define RENDER_UMA_BLOCK_BYTES UINT64_C(0x100000)
#define RENDER_UMA_CHUNKS 1422u /* ceil((0x7d4000+0x934000)/12288) */

/* Compute queue (QID 11) + Compute UMA pool (slot 1, 4 x 2 MiB default). */
#define VA_COMPUTE_QUEUE_HIGH (KBASE + UINT64_C(0xc0000000))
#define VA_COMPUTE_ENTRY_HIGH (KBASE + UINT64_C(0x00390000))
#define VA_COMPUTE_ENTRY_LOW UINT64_C(0x70005f0000)
#define VA_COMPUTE_CMD_LOW UINT64_C(0x7008000000)
#define VA_COMPUTE_CMD_HIGH (KBASE + UINT64_C(0x02000000))
#define VA_COMPUTE_CH_LOW UINT64_C(0x7008020000)
#define VA_COMPUTE_SUPPORT_HIGH (KBASE + UINT64_C(0x02020000))
#define VA_COMPUTE_SCHED_START (KBASE + UINT64_C(0x02040000))
#define VA_COMPUTE_UMA_HIGH (KBASE + UINT64_C(0x02100000))
#define VA_COMPUTE_PREEMPT_DRIVER UINT64_C(0x7050000000)
#define VA_COMPUTE_PREEMPT_BYTES UINT64_C(0xc000)
#define COMPUTE_UMA_LOW_BIAS UINT64_C(0x40000000)
#define COMPUTE_UMA_BLOCKS_DEFAULT 4u
#define COMPUTE_UMA_BLOCK_BYTES UINT64_C(0x200000)
#define COMPUTE_UMA_BLOCK_STRIDE UINT64_C(0x300000)

/* Graphics queue graph offsets (g18/queue/graphics.rs). */
#define QG_CHANNEL_0 0x0u
#define QG_CHANNEL_1 0x100u
#define QG_PTR_0 0x200u
#define QG_PTR_1 0x300u
#define QG_JOB_LIST 0x400u
#define QG_CONTROL 0x500u
#define QG_ITEMS_0 0x800u
#define QG_ITEMS_1 0x1000u
#define QG_CONFIGS_0 0x1800u
#define QG_CONFIGS_1 0x2000u
#define QG_KICKS_0 0x2800u
#define QG_KICKS_1 0x2c00u

/* PB graph offsets (g18/queue/graphics.rs). */
#define PB_BLOCK_TABLE 0x0u
#define PB_SHARED 0x3400u
#define PB_COUNTER 0x3500u
#define PB_SCENES 0x4000u
#define PB_SCENE_BYTES 0x80u
#define PB_SCENE_COUNT 80u
#define PB_ACTIVE_SCENE 1u

#define G18_QID_TA 9u
#define G18_QID_3D 10u
#define G18_QID_COMPUTE 11u

#define G18_JOB_MAX_PB_GROW_CHUNKS 128u
#define G18_JOB_MAX_TRACKED_OBJS 128u

static const uint64_t g18_target_offsets[6] = {
    0u, 0x400000u, 0xc00000u, 0xc10000u, 0xc20000u, 0xc30000u};

struct g18_pb_chunk {
    struct agxw_g17_job_memory mem;
    uint64_t low_va;
    uint32_t blocks;
};

struct agxw_g18_job_state {
    struct agxw_g17_job_memory self_mem;

    /* Shared graphics kernel objects. */
    struct agxw_g17_job_memory gfx_graph;      /* 0x8000: TA/3D channel state + items + configs + kicks */
    struct agxw_g17_job_memory gfx_entries[2]; /* 0x20000 each: SKSM rings (TA, 3D) */
    struct agxw_g17_job_memory gfx_cmds;       /* 0x8000: TA (+0) & 3D (+0x4000) commands */
    struct agxw_g17_job_memory gfx_signals;    /* 0x10000: stamps & timestamps */
    struct agxw_g17_job_memory gfx_sched_cnt;  /* 0x4000 */
    struct agxw_g17_job_memory gfx_sched_rec;  /* 0x4000 */

    /* Parameter buffer. */
    struct agxw_g17_job_memory pb_state;
    struct agxw_g17_job_memory pb_graph;
    struct agxw_g17_job_memory pb_page_list;
    struct agxw_g17_job_memory pb_metrics;
    struct agxw_g17_job_memory pb_scene_scratch;
    struct agxw_g17_job_memory pb_discard;
    struct g18_pb_chunk pb_chunks[G18_JOB_MAX_PB_GROW_CHUNKS];
    uint32_t pb_chunk_count;
    uint32_t pb_backed_blocks;
    uint8_t pb_scene_template[PB_SCENE_BYTES];

    /* Render UMA pool (slot 0). */
    struct agxw_g17_job_memory uma_dir[13];
    struct agxw_g17_job_memory uma_list;
    struct agxw_g17_job_memory uma_state;
    struct agxw_g17_job_memory uma_counter;
    struct agxw_g17_job_memory uma_blocks[RENDER_UMA_BLOCKS];

    /* Render target objects (tilemap+heapmeta, tpc, deflake, ta_status, 3d_status, aux). */
    struct agxw_g17_job_memory targets[6];
    uint64_t target_sizes[6];
    struct agxw_g18_native_target_layout target_plan;

    /* Compute engine (QID 11, lazily initialized on first compute submit). */
    uint8_t compute_ready;
    struct agxw_g17_job_memory cmp_graph;
    struct agxw_g17_job_memory cmp_entry;
    struct agxw_g17_job_memory cmp_cmd;
    struct agxw_g17_job_memory cmp_channel;
    struct agxw_g17_job_memory cmp_support;
    struct agxw_g17_job_memory cmp_sched_cnt;
    struct agxw_g17_job_memory cmp_sched_rec;
    struct agxw_g17_job_memory cmp_preempt;
    struct agxw_g17_job_memory cmp_uma_dir[13];
    struct agxw_g17_job_memory cmp_uma_list;
    struct agxw_g17_job_memory cmp_uma_state;
    struct agxw_g17_job_memory cmp_uma_counter;
    struct agxw_g17_job_memory cmp_uma_blocks[COMPUTE_UMA_BLOCKS_DEFAULT];
    struct agxw_g18_compute_channel_layout cmp_ch_layout;
    struct agxw_g18_compute_channel_pointers cmp_ch_ptrs;
    uint32_t cmp_inner_head;
    uint32_t cmp_generation;
    uint64_t cmp_last_hw_stamp;
    uint32_t cmp_last_event_stamp;
    uint64_t cmp_uma_gen;

    /* Graphics runtime state. */
    uint8_t gfx_installed;
    uint32_t gfx_generation;
    uint32_t gfx_inner_head;
    uint64_t gfx_last_hw_stamp[2];
    uint32_t gfx_last_event_stamp[2];
    uint64_t gfx_timestamps[4];
    uint64_t cmp_timestamps[2];

    /* In-flight tracking (single serialized job at a time). */
    uint8_t inflight_is_compute;
    uint32_t inflight_generation;
    uint64_t inflight_tag;
    uint64_t inflight_since;
    uint32_t inflight_polls;

    /* Active VM bindings tracked for rebind/collect/scrub. */
    struct agxw_kernel_uat_mapper *mapped_vm;
    struct agxw_g17_job_object user_objs[G18_JOB_MAX_TRACKED_OBJS];
    uint32_t user_obj_count;

    /* Heap-resident scratch buffers for pure render/compute encoding. */
    struct agxw_g18_render_workspace render_ws;
    struct agxw_g18_render_command_inputs render_inputs;
    struct agxw_g18_application_render staged_render;
    uint8_t ta_cmd_staging[AGXW_G18_TA_COMMAND_BYTES];
    uint8_t frag_cmd_staging[AGXW_G18_3D_COMMAND_BYTES];
    uint8_t cmp_cmd_staging[AGXW_G18_COMPUTE_COMMAND_BYTES];
    uint32_t pb_bases_scratch[AGXW_G18_PB_CAPACITY];
};

static uint32_t ld32(const uint8_t *p, size_t off)
{
    return *(const volatile uint32_t *)(p + off);
}

static uint64_t ld64(const uint8_t *p, size_t off)
{
    return *(const volatile uint64_t *)(p + off);
}

static void st32(uint8_t *p, size_t off, uint32_t v)
{
    *(volatile uint32_t *)(p + off) = v;
}

static void st64(uint8_t *p, size_t off, uint64_t v)
{
    *(volatile uint64_t *)(p + off) = v;
}

static struct agxw_g18_job_state *g18_js(struct agxw_g17_job *job)
{
    return (job != NULL && job->boot != NULL && job->boot->config.is_g18g != 0u)
               ? (struct agxw_g18_job_state *)job->g18
               : NULL;
}

static const struct agxw_g18_job_state *g18_js_const(const struct agxw_g17_job *job)
{
    return (job != NULL && job->boot != NULL && job->boot->config.is_g18g != 0u)
               ? (const struct agxw_g18_job_state *)job->g18
               : NULL;
}

static void barrier(struct agxw_g17_job *job)
{
    if (job->boot->ops.barrier)
        job->boot->ops.barrier(job->boot->ops.context);
}

static int alloc_mem(struct agxw_g17_job *job, uint32_t purpose, uint64_t bytes,
                     struct agxw_g17_job_memory *out)
{
    uint64_t aligned = (bytes + PAGE_BYTES - 1u) & ~(PAGE_BYTES - 1u);
    int rc = job->ops.allocate(job->ops.context, purpose, aligned, out);
    if (rc != 0 || out->cpu == NULL || out->bytes < aligned)
        return AGXW_G17_JOB_ERR_ALLOCATION;
    if ((job->ops.flags & AGXW_G17_JOB_ZEROED) == 0u)
        memset(out->cpu, 0, (size_t)aligned);
    job->trace.allocations++;
    return 0;
}

static struct ntasi_agx_uat_prot prot_fw_rw(void)
{
    /* PROT_GPU_FW_SHARED_RW: coherent uncached shared RW for FW + GPU. */
    return (struct ntasi_agx_uat_prot){1, 0, 1, 1, 2, 0, 0};
}

static struct ntasi_agx_uat_prot prot_gpu_rw(int read_only)
{
    /* PROT_GPU_SHARED_{RO,RW}: ASID-local (ng=1), AP_GPU=2, AttrIndex=2. */
    return (struct ntasi_agx_uat_prot){1, 2, read_only ? 0 : 1, 0, 2, 0, 1};
}

static int map_range(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper, uint64_t va,
                     uint64_t phys, uint64_t bytes, const struct ntasi_agx_uat_prot *prot)
{
    uint64_t pages = (bytes + PAGE_BYTES - 1u) / PAGE_BYTES;
    uint64_t done = 0;
    while (done < pages) {
        uint64_t n = pages - done;
        if (n > AGXW_G17_JOB_JOURNAL)
            n = AGXW_G17_JOB_JOURNAL;
        for (uint64_t i = 0; i < n; i++)
            job->pages[i] = phys + (done + i) * PAGE_BYTES;
        if (agxw_kernel_uat_map_pages(mapper, va + done * PAGE_BYTES, job->pages, (uint32_t)n, prot,
                                      job->journal, AGXW_G17_JOB_JOURNAL) != 0)
            return AGXW_G17_JOB_ERR_MAPPING;
        done += n;
    }
    return 0;
}

static void unmap_range(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                        uint64_t va, uint64_t bytes)
{
    uint64_t pages = (bytes + PAGE_BYTES - 1u) / PAGE_BYTES;
    uint64_t done = 0;
    while (done < pages) {
        uint64_t n = pages - done;
        if (n > AGXW_G17_JOB_JOURNAL)
            n = AGXW_G17_JOB_JOURNAL;
        (void)agxw_kernel_uat_unmap_pages(mapper, va + done * PAGE_BYTES, (uint32_t)n,
                                          job->journal, AGXW_G17_JOB_JOURNAL);
        done += n;
    }
}

static void track_user_obj(struct agxw_g18_job_state *js, uint64_t va,
                           const struct agxw_g17_job_memory *mem, uint32_t flags)
{
    if (js->user_obj_count >= G18_JOB_MAX_TRACKED_OBJS)
        return;
    struct agxw_g17_job_object *o = &js->user_objs[js->user_obj_count++];
    memset(o, 0, sizeof(*o));
    o->va = va;
    o->bytes = mem->bytes;
    o->flags = flags;
    o->mapped = 1u;
    o->memory = *mem;
}

static void encode_outer_record(uint8_t out[24], uint64_t queue_va, uint8_t qid,
                                uint16_t inner_head)
{
    memset(out, 0, 24u);
    st64(out, 8u, queue_va);
    st32(out, 16u, 2u);
    out[20] = (uint8_t)inner_head;
    out[21] = (uint8_t)(inner_head >> 8);
    out[22] = qid;
    out[23] = 1u;
}

/* ---- Build & load render UMA pool (slot 0) ---- */

static int init_render_uma_pool(struct agxw_g17_job *job, struct agxw_g18_job_state *js)
{
    struct ntasi_agx_uat_prot fw = prot_fw_rw();
    struct ntasi_agx_uat_prot gpu = prot_gpu_rw(0);
    struct agxw_g18_uma_geometry geom;
    struct agxw_g18_uma_sparse_directory dir;
    struct agxw_g18_uma_pool_state ustate;
    uint32_t chunks[2] = {0u, RENDER_UMA_CHUNKS};
    uint64_t sma_masks[4], sma_lo[2] = {0u, 0u}, sma_hi[2] = {0xfffu, 0u};
    uint64_t hw_desc[16];
    uint8_t *uma_table;
    int rc;

    if (agxw_g18_uma_geometry(UINT64_C(0x80000000), RENDER_UMA_BLOCK_BYTES, 12u, 0, 1, 14u,
                              &geom) != 0 ||
        agxw_g18_uma_sparse_directory(&geom, 12u, 14u, &dir) != 0 ||
        dir.initial_page_count != 13u)
        return AGXW_G17_JOB_ERR_ENCODE;

    for (uint32_t i = 0; i < 13u; i++) {
        uint64_t dir_off = (i < 12u) ? (uint64_t)i * geom.directory_bytes_per_usc
                                     : dir.reservation_bytes - PAGE_BYTES;
        if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, PAGE_BYTES, &js->uma_dir[i])) != 0 ||
            (rc = map_range(job, &job->boot->mapper, VA_GRAPHICS_UMA_HIGH + (uint64_t)i * PAGE_BYTES,
                            js->uma_dir[i].physical, PAGE_BYTES, &fw)) != 0 ||
            (rc = map_range(job, &job->boot->mapper, VA_POOL_DIRECTORY + dir_off,
                            js->uma_dir[i].physical, PAGE_BYTES, &gpu)) != 0)
            return rc;
    }

    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, PAGE_BYTES, &js->uma_list)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_GRAPHICS_UMA_LIST, js->uma_list.physical,
                        PAGE_BYTES, &fw)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_POOL_BLOCK_LIST, js->uma_list.physical,
                        PAGE_BYTES, &gpu)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, PAGE_BYTES, &js->uma_state)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_GRAPHICS_UMA_STATE, js->uma_state.physical,
                        PAGE_BYTES, &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, PAGE_BYTES, &js->uma_counter)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_GRAPHICS_UMA_COUNTER, js->uma_counter.physical,
                        PAGE_BYTES, &fw)) != 0)
        return rc;

    for (uint32_t i = 0; i < RENDER_UMA_BLOCKS; i++) {
        uint64_t low = VA_POOL_BLOCKS + (uint64_t)i * VA_POOL_BLOCK_STRIDE;
        uint64_t high = VA_GRAPHICS_UMA_BACKING + (uint64_t)i * RENDER_UMA_BLOCK_BYTES;
        if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, RENDER_UMA_BLOCK_BYTES,
                            &js->uma_blocks[i])) != 0 ||
            (rc = map_range(job, &job->boot->mapper, high, js->uma_blocks[i].physical,
                            RENDER_UMA_BLOCK_BYTES, &fw)) != 0 ||
            (rc = map_range(job, &job->boot->mapper, low, js->uma_blocks[i].physical,
                            RENDER_UMA_BLOCK_BYTES, &gpu)) != 0)
            return rc;
        st32(js->uma_list.cpu, (size_t)i * 4u, (uint32_t)(low >> 14));
    }

    memset(&ustate, 0, sizeof(ustate));
    ustate.statistics_id = 0u;
    ustate.grow_engine = 0u;
    ustate.priority = 2u;
    ustate.directory_gpu = VA_POOL_DIRECTORY + dir.gpu_base_offset;
    ustate.directory_stride = AGXW_G18_DIRECTORY_STRIDE;
    ustate.chunk_counters[0] = chunks[0];
    ustate.chunk_counters[1] = chunks[1];
    ustate.block_list_gpu = VA_POOL_BLOCK_LIST;
    ustate.populated_blocks = RENDER_UMA_BLOCKS;
    ustate.block_units_64k = (uint32_t)(RENDER_UMA_BLOCK_BYTES >> 16);
    ustate.sma_mode = 0u;
    ustate.preempt_counter_gpu = VA_GRAPHICS_UMA_COUNTER;
    ustate.preempt_counter = 0u;
    ustate.compute = 0u;
    ustate.policy_value = AGXW_G18_TGMEM_POLICY;
    if (agxw_g18_encode_pool_state(&ustate, js->uma_state.cpu) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;

    /* Load hardware descriptor row 0 into UMA_TABLE. */
    if (agxw_g18_pack_sma_masks(sma_lo, sma_hi, 6u, sma_masks) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;
    agxw_g18_pack_uma_descriptor(js->uma_state.cpu, sma_masks, hw_desc);
    uma_table = agxw_g18_uma_table_cpu(job->boot);
    if (uma_table == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    memcpy(uma_table, hw_desc, sizeof(hw_desc));
    barrier(job);
    return 0;
}

/* ---- Build & load Parameter Buffer (slot 0) ---- */

static int init_parameter_buffer(struct agxw_g17_job *job, struct agxw_g18_job_state *js)
{
    struct ntasi_agx_uat_prot fw = prot_fw_rw();
    struct agxw_g18_pm_config pm;
    struct agxw_g18_pb_state_inputs pb_in;
    uint8_t row[AGXW_G18_PB_ROW_BYTES];
    uint8_t *pb_table;
    int rc;

    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_PARAMETER, PAGE_BYTES, &js->pb_state)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_GRAPHICS_PB_HIGH, js->pb_state.physical,
                        PAGE_BYTES, &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_PARAMETER, 0x8000u, &js->pb_graph)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_PB_GRAPH, js->pb_graph.physical, 0x8000u,
                        &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_PARAMETER, VA_PB_PAGE_LIST_BYTES,
                        &js->pb_page_list)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_PB_PAGE_LIST_HIGH, js->pb_page_list.physical,
                        VA_PB_PAGE_LIST_BYTES, &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_PARAMETER, PAGE_BYTES, &js->pb_metrics)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_PB_METRICS_HIGH, js->pb_metrics.physical,
                        PAGE_BYTES, &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_PARAMETER, PAGE_BYTES, &js->pb_scene_scratch)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_PARAMETER, 0x8000u, &js->pb_discard)) != 0)
        return rc;

    /* Allocate initial 8 blocks (4 MiB) as chunk 0. */
    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_PARAMETER,
                        (uint64_t)AGXW_G18_PB_INITIAL_BLOCKS * AGXW_G18_PB_BLOCK_BYTES,
                        &js->pb_chunks[0].mem)) != 0)
        return rc;
    js->pb_chunks[0].low_va = VA_PB_BLOCKS;
    js->pb_chunks[0].blocks = AGXW_G18_PB_INITIAL_BLOCKS;
    js->pb_chunk_count = 1u;
    js->pb_backed_blocks = AGXW_G18_PB_INITIAL_BLOCKS;

    for (uint32_t slot = 0; slot < AGXW_G18_PB_CAPACITY; slot++) {
        uint64_t blk = (slot < AGXW_G18_PB_INITIAL_BLOCKS) ? slot : 0u;
        uint64_t va = VA_PB_BLOCKS + blk * AGXW_G18_PB_BLOCK_BYTES;
        js->pb_bases_scratch[slot] = (uint32_t)(va >> 15);
    }

    memset(&pm, 0, sizeof(pm));
    pm.pm_148 = AGXW_G18_PB_CAPACITY;
    pm.pm_138 = (uint64_t)AGXW_G18_PB_INITIAL_BLOCKS << 19;
    pm.pm_1d8 = AGXW_G18_PB_PAGES_PER_BLOCK;
    pm.pm_70 = AGXW_G18_PB_BLOCK_BYTES;
    pm.pm_c0 = VA_PB_GRAPH + PB_BLOCK_TABLE;
    pm.pm_c8 = VA_PB_GRAPH + PB_SHARED;
    pm.pm_154 = 550u;
    pm.pm_15c = 1650u;
    pm.pm_1d4 = 0u;

    memset(&pb_in, 0, sizeof(pb_in));
    pb_in.config = pm;
    pb_in.page_list_firmware = VA_PB_PAGE_LIST_HIGH;
    pb_in.page_list_gpu = COMPACT_BIAS + VA_PB_PAGE_LIST_LOW;
    pb_in.page_list_bytes = VA_PB_PAGE_LIST_BYTES;
    pb_in.counter_gpu = VA_PB_GRAPH + PB_COUNTER;
    pb_in.discard_gpu = VA_PB_DISCARD;
    pb_in.slot = 0u;
    pb_in.start_block = 0u;
    pb_in.end_block = AGXW_G18_PB_INITIAL_BLOCKS;

    if (agxw_g18_pb_page_list(js->pb_page_list.cpu, VA_PB_PAGE_LIST_BYTES, &pm,
                              js->pb_bases_scratch, AGXW_G18_PB_CAPACITY, 0u,
                              AGXW_G18_PB_INITIAL_BLOCKS, NULL) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;

    for (uint32_t i = 0; i < AGXW_G18_PB_INITIAL_BLOCKS; i++)
        st32(js->pb_graph.cpu, PB_BLOCK_TABLE + (size_t)i * 8u, js->pb_bases_scratch[i]);
    st32(js->pb_graph.cpu, PB_SHARED + 0u, AGXW_G18_PB_INITIAL_BLOCKS);
    st32(js->pb_graph.cpu, PB_SHARED + 4u, AGXW_G18_PB_INITIAL_BLOCKS);
    st32(js->pb_graph.cpu, PB_SHARED + 8u, 0u);
    st32(js->pb_graph.cpu, PB_SHARED + 0x60u, 1u);
    st32(js->pb_graph.cpu, PB_COUNTER, 0u);
    for (uint32_t sc = 0; sc < PB_SCENE_COUNT; sc++) {
        size_t off = PB_SCENES + (size_t)sc * PB_SCENE_BYTES;
        st64(js->pb_graph.cpu, off + 0x00u, VA_PB_METRICS_LOW + (uint64_t)sc * 0x40u);
        st64(js->pb_graph.cpu, off + 0x08u, VA_PB_METRICS_HIGH + (uint64_t)sc * 0x40u);
        st64(js->pb_graph.cpu, off + 0x28u, VA_PB_SCENE_SCRATCH + 0x40u + (uint64_t)sc * 0x40u);
        st64(js->pb_graph.cpu, off + 0x40u, VA_PB_GRAPH + PB_SHARED + 0x40u);
    }
    memcpy(js->pb_scene_template, js->pb_graph.cpu + PB_SCENES + PB_ACTIVE_SCENE * PB_SCENE_BYTES,
           PB_SCENE_BYTES);

    agxw_g18_encode_pb_state(js->pb_state.cpu, &pb_in, 1);
    agxw_g18_pb_row(pb_in.page_list_gpu, agxw_g18_pb_page_count(&pm), NULL, NULL, row);
    pb_table = agxw_g18_pb_table_cpu(job->boot);
    if (pb_table == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    memcpy(pb_table, row, AGXW_G18_PB_ROW_BYTES);
    barrier(job);
    return 0;
}

/* ---- Build graphics queue graph, entry rings, commands, signals, scheduler ---- */

static int init_graphics_queues(struct agxw_g17_job *job, struct agxw_g18_job_state *js)
{
    struct ntasi_agx_uat_prot fw = prot_fw_rw();
    struct ntasi_agx_uat_prot gpu = prot_gpu_rw(0);
    int rc;

    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, VA_GRAPHICS_QUEUE_BYTES, &js->gfx_graph)) !=
            0 ||
        (rc = map_range(job, &job->boot->mapper, VA_GRAPHICS_QUEUE_HIGH, js->gfx_graph.physical,
                        VA_GRAPHICS_QUEUE_BYTES, &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, VA_GRAPHICS_JOB_BYTES, &js->gfx_cmds)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_GRAPHICS_JOB_HIGH, js->gfx_cmds.physical,
                        VA_GRAPHICS_JOB_BYTES, &fw)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_GRAPHICS_JOB_LOW, js->gfx_cmds.physical,
                        VA_GRAPHICS_JOB_BYTES, &gpu)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, VA_GRAPHICS_SIGNALS_BYTES,
                        &js->gfx_signals)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_GRAPHICS_SIGNALS, js->gfx_signals.physical,
                        VA_GRAPHICS_SIGNALS_BYTES, &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, PAGE_BYTES, &js->gfx_sched_cnt)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_GRAPHICS_SCHED_START,
                        js->gfx_sched_cnt.physical, PAGE_BYTES, &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, PAGE_BYTES, &js->gfx_sched_rec)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_GRAPHICS_SCHED_START + 0x4000u,
                        js->gfx_sched_rec.physical, PAGE_BYTES, &fw)) != 0)
        return rc;

    for (uint32_t st = 0; st < 2u; st++) {
        uint64_t eh = VA_GRAPHICS_ENTRY_HIGH + (uint64_t)st * VA_ENTRY_RING_BYTES;
        uint64_t el = VA_GRAPHICS_ENTRY_LOW + (uint64_t)st * VA_ENTRY_RING_BYTES;
        if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, VA_ENTRY_RING_BYTES,
                            &js->gfx_entries[st])) != 0 ||
            (rc = map_range(job, &job->boot->mapper, eh, js->gfx_entries[st].physical,
                            VA_ENTRY_RING_BYTES, &fw)) != 0 ||
            (rc = map_range(job, &job->boot->mapper, el, js->gfx_entries[st].physical,
                            VA_ENTRY_RING_BYTES, &gpu)) != 0)
            return rc;
    }

    /* Initialize TA (0) and 3D (1) M6 0x80-byte channel states & shared job list/control. */
    for (uint32_t st = 0; st < 2u; st++) {
        size_t ch = (st == 0u) ? QG_CHANNEL_0 : QG_CHANNEL_1;
        size_t pt = (st == 0u) ? QG_PTR_0 : QG_PTR_1;
        size_t it = (st == 0u) ? QG_ITEMS_0 : QG_ITEMS_1;
        struct agxw_g18_channel_state_reset_values rst;
        memset(&rst, 0, sizeof(rst));
        rst.uncached_state = VA_GRAPHICS_QUEUE_HIGH + pt;
        rst.command_pointer_ring = VA_GRAPHICS_QUEUE_HIGH + it;
        rst.gpu_va_10 = VA_GRAPHICS_QUEUE_HIGH + QG_JOB_LIST;
        rst.word_44 = 0u;
        rst.channel_control = VA_GRAPHICS_QUEUE_HIGH + QG_CONTROL;
        agxw_g18_encode_channel_state_reset(&rst, js->gfx_graph.cpu + ch);
        st32(js->gfx_graph.cpu, pt + 0x50u, UINT32_MAX);
        st32(js->gfx_graph.cpu, pt + 0x60u, 0x100u);
    }
    st64(js->gfx_graph.cpu, QG_JOB_LIST + 8u, VA_GRAPHICS_QUEUE_HIGH + QG_JOB_LIST);
    js->gfx_graph.cpu[QG_CONTROL + 0u] = 0xffu;
    js->gfx_graph.cpu[QG_CONTROL + 1u] = 0xffu;
    js->gfx_graph.cpu[QG_CONTROL + 5u] = 1u;
    js->gfx_graph.cpu[QG_CONTROL + 0x26u] = 2u;
    js->gfx_graph.cpu[QG_CONTROL + 0x33u] = 0xffu;

    if (agxw_g18_scheduler_init_records(js->gfx_sched_rec.cpu, PAGE_BYTES,
                                        VA_GRAPHICS_SCHED_START) != 0 ||
        agxw_g18_scheduler_prepare_record(js->gfx_sched_rec.cpu, VA_GRAPHICS_SCHED_START, 0u,
                                          AGXW_G18_SCHED_DEFAULT_THRESHOLD, 0u, 0u) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;
    barrier(job);
    return 0;
}

/* ---- 3-step staged tag-15 install for graphics queues 9 & 10 ---- */

static int install_graphics_queues(struct agxw_g17_job *job, struct agxw_g18_job_state *js)
{
    uint32_t step;
    if (js->gfx_installed)
        return 0;

    for (step = 0u; step < 3u; step++) {
        uint8_t outer[2][24];
        uint32_t target = step + 1u;
        uint64_t start;

        for (uint32_t st = 0u; st < 2u; st++) {
            struct agxw_g18_channel_config cfg;
            size_t cfg_off = ((st == 0u) ? QG_CONFIGS_0 : QG_CONFIGS_1) + (size_t)step * 0x100u;
            size_t item_off = ((st == 0u) ? QG_ITEMS_0 : QG_ITEMS_1) + (size_t)step * 8u;
            uint64_t ch_va = VA_GRAPHICS_QUEUE_HIGH + ((st == 0u) ? QG_CHANNEL_0 : QG_CHANNEL_1);
            uint8_t qid = (st == 0u) ? G18_QID_TA : G18_QID_3D;

            memset(&cfg, 0, sizeof(cfg));
            cfg.ring_low = VA_GRAPHICS_ENTRY_LOW + (uint64_t)st * VA_ENTRY_RING_BYTES;
            cfg.ring_high = VA_GRAPHICS_ENTRY_HIGH + (uint64_t)st * VA_ENTRY_RING_BYTES;
            cfg.queue_id = qid;
            cfg.install = (step == 0u) ? 1u : 0u;
            cfg.priority = 2u;
            cfg.data_master = st;
            cfg.context_id = job->context;
            if (step >= 2u) {
                cfg.uma_state = VA_GRAPHICS_UMA_STATE;
                cfg.has_uma_generation = 1u;
                cfg.uma_generation = 0u;
                cfg.uma_slot = 0u;
            }
            cfg.channel_control = VA_GRAPHICS_QUEUE_HIGH + QG_CONTROL;
            cfg.update_scheduler = (step == 1u) ? 1u : 0u;
            cfg.sub_priority = 2u;
            if (step >= 2u && st == 0u) {
                cfg.has_parameter_buffer = 1u;
                cfg.parameter_buffer.address = VA_GRAPHICS_PB_HIGH;
                cfg.parameter_buffer.timestamp = 1u;
                cfg.parameter_buffer.hardware_buffer_id = 0u;
                cfg.parameter_buffer.manager_id = G18_QID_3D;
            }
            if (agxw_g18_encode_channel_config(&cfg, js->gfx_graph.cpu + cfg_off) != 0)
                return AGXW_G17_JOB_ERR_ENCODE;
            st64(js->gfx_graph.cpu, item_off, VA_GRAPHICS_QUEUE_HIGH + cfg_off);
            /* Publish 3D record first, TA record second (g18/queue/graphics.rs:527). */
            encode_outer_record(outer[1u - st], ch_va, qid, (uint16_t)target);
        }
        barrier(job);
        st32(js->gfx_graph.cpu, QG_PTR_0 + 0x40u, target);
        st32(js->gfx_graph.cpu, QG_PTR_1 + 0x40u, target);
        barrier(job);
        if (agxw_g18_boot_publish_cl2_records(
                job->boot, (const uint8_t(*)[24])outer, 2u, NULL) != 0)
            return AGXW_G17_JOB_ERR_FIRMWARE;

        start = job->boot->ops.counter ? job->boot->ops.counter(job->boot->ops.context) : 0u;
        for (uint32_t poll = 0u;; poll++) {
            int prc = agxw_g18_boot_poll(job->boot);
            if (prc != 0)
                return AGXW_G17_JOB_ERR_FIRMWARE;
            if (ld32(js->gfx_graph.cpu, QG_PTR_0) == target &&
                ld32(js->gfx_graph.cpu, QG_PTR_0 + 0x30u) == target &&
                ld32(js->gfx_graph.cpu, QG_PTR_1) == target &&
                ld32(js->gfx_graph.cpu, QG_PTR_1 + 0x30u) == target)
                break;
            if (poll >= 5000u)
                return AGXW_G17_JOB_ERR_TIMEOUT;
            (void)start;
            agxw_g17_boot_sleep(job->boot, 500u);
        }
    }
    js->gfx_inner_head = 3u;
    js->gfx_installed = 1u;
    job->graphics_ready = 1u;
    job->queues_installed = 1u;
    return 0;
}

/* ---- Map PB + UMA + Target + RO Command Buffer into active client VM ---- */

static int map_compute_into_client_vm(struct agxw_g17_job *job, struct agxw_g18_job_state *js,
                                      struct agxw_kernel_uat_mapper *vm)
{
    struct ntasi_agx_uat_prot rw = prot_gpu_rw(0);
    struct agxw_g18_uma_geometry geom;
    struct agxw_g18_uma_sparse_directory dir;
    int rc;

    if (!js->compute_ready)
        return 0;
    if ((rc = map_range(job, vm, VA_COMPUTE_CMD_LOW, js->cmp_cmd.physical, PAGE_BYTES, &rw)) != 0 ||
        (rc = map_range(job, vm, VA_COMPUTE_CH_LOW, js->cmp_channel.physical,
                        js->cmp_ch_layout.allocation_bytes, &rw)) != 0 ||
        (rc = map_range(job, vm, VA_COMPUTE_PREEMPT_DRIVER, js->cmp_preempt.physical,
                        VA_COMPUTE_PREEMPT_BYTES, &rw)) != 0)
        return rc;
    (void)agxw_g18_uma_geometry(UINT64_C(0x80000000), COMPUTE_UMA_BLOCK_BYTES, 12u, 0, 1, 14u,
                                &geom);
    (void)agxw_g18_uma_sparse_directory(&geom, 12u, 14u, &dir);
    for (uint32_t i = 0; i < 13u; i++) {
        uint64_t off = (i < 12u) ? (uint64_t)i * geom.directory_bytes_per_usc
                                 : dir.reservation_bytes - PAGE_BYTES;
        if ((rc = map_range(job, vm, VA_POOL_DIRECTORY + COMPUTE_UMA_LOW_BIAS + off,
                            js->cmp_uma_dir[i].physical, PAGE_BYTES, &rw)) != 0)
            return rc;
    }
    if ((rc = map_range(job, vm, VA_POOL_BLOCK_LIST + COMPUTE_UMA_LOW_BIAS,
                        js->cmp_uma_list.physical, PAGE_BYTES, &rw)) != 0)
        return rc;
    for (uint32_t i = 0; i < COMPUTE_UMA_BLOCKS_DEFAULT; i++) {
        uint64_t va =
            VA_POOL_BLOCKS + COMPUTE_UMA_LOW_BIAS + (uint64_t)i * COMPUTE_UMA_BLOCK_STRIDE;
        if ((rc = map_range(job, vm, va, js->cmp_uma_blocks[i].physical, COMPUTE_UMA_BLOCK_BYTES,
                            &rw)) != 0)
            return rc;
    }
    agxw_g17_boot_invalidate_asid(job->boot, job->context);
    return 0;
}

static int map_into_client_vm(struct agxw_g17_job *job, struct agxw_g18_job_state *js,
                              struct agxw_kernel_uat_mapper *vm)
{
    struct ntasi_agx_uat_prot rw = prot_gpu_rw(0);
    struct ntasi_agx_uat_prot ro = prot_gpu_rw(1);
    int rc;

    js->user_obj_count = 0u;

    /* 1. Graphics commands (read-only in client VM). */
    if ((rc = map_range(job, vm, VA_GRAPHICS_JOB_LOW, js->gfx_cmds.physical, VA_GRAPHICS_JOB_BYTES,
                        &ro)) != 0)
        return rc;
    track_user_obj(js, VA_GRAPHICS_JOB_LOW, &js->gfx_cmds, 1u);

    /* 2. Render UMA pool scratch blocks + directory + block list (slot 0). */
    {
        struct agxw_g18_uma_geometry geom;
        struct agxw_g18_uma_sparse_directory dir;
        (void)agxw_g18_uma_geometry(UINT64_C(0x80000000), RENDER_UMA_BLOCK_BYTES, 12u, 0, 1,
                                    14u, &geom);
        (void)agxw_g18_uma_sparse_directory(&geom, 12u, 14u, &dir);
        for (uint32_t i = 0; i < 13u; i++) {
            uint64_t off = (i < 12u) ? (uint64_t)i * geom.directory_bytes_per_usc
                                     : dir.reservation_bytes - PAGE_BYTES;
            if ((rc = map_range(job, vm, VA_POOL_DIRECTORY + off, js->uma_dir[i].physical,
                                PAGE_BYTES, &rw)) != 0)
                return rc;
        }
        if ((rc = map_range(job, vm, VA_POOL_BLOCK_LIST, js->uma_list.physical, PAGE_BYTES, &rw)) !=
            0)
            return rc;
        for (uint32_t i = 0; i < RENDER_UMA_BLOCKS; i++) {
            uint64_t va = VA_POOL_BLOCKS + (uint64_t)i * VA_POOL_BLOCK_STRIDE;
            if ((rc = map_range(job, vm, va, js->uma_blocks[i].physical, RENDER_UMA_BLOCK_BYTES,
                                &rw)) != 0)
                return rc;
            track_user_obj(js, va, &js->uma_blocks[i], 0u);
        }
    }

    /* 3. Parameter buffer dual-mapped at compact and +COMPACT_BIAS. */
    {
        struct {
            const struct agxw_g17_job_memory *mem;
            uint64_t va;
            uint64_t bytes;
        } pb_fixed[4] = {
            {&js->pb_page_list, VA_PB_PAGE_LIST_LOW, VA_PB_PAGE_LIST_BYTES},
            {&js->pb_metrics, VA_PB_METRICS_LOW, PAGE_BYTES},
            {&js->pb_scene_scratch, VA_PB_SCENE_SCRATCH, PAGE_BYTES},
            {&js->pb_discard, VA_PB_DISCARD, 0x8000u},
        };
        for (uint32_t i = 0; i < 4u; i++) {
            if ((rc = map_range(job, vm, pb_fixed[i].va, pb_fixed[i].mem->physical,
                                pb_fixed[i].bytes, &rw)) != 0 ||
                (rc = map_range(job, vm, COMPACT_BIAS + pb_fixed[i].va, pb_fixed[i].mem->physical,
                                pb_fixed[i].bytes, &rw)) != 0)
                return rc;
            track_user_obj(js, pb_fixed[i].va, pb_fixed[i].mem, 0u);
        }
        for (uint32_t c = 0; c < js->pb_chunk_count; c++) {
            uint64_t sz = (uint64_t)js->pb_chunks[c].blocks * AGXW_G18_PB_BLOCK_BYTES;
            if ((rc = map_range(job, vm, js->pb_chunks[c].low_va, js->pb_chunks[c].mem.physical, sz,
                                &rw)) != 0 ||
                (rc = map_range(job, vm, COMPACT_BIAS + js->pb_chunks[c].low_va,
                                js->pb_chunks[c].mem.physical, sz, &rw)) != 0)
                return rc;
            track_user_obj(js, js->pb_chunks[c].low_va, &js->pb_chunks[c].mem, 0u);
        }
    }

    /* 4. Target objects dual-mapped at compact and +COMPACT_BIAS. */
    for (uint32_t i = 0; i < 6u; i++) {
        if (js->targets[i].cpu == NULL)
            continue;
        uint64_t va = VA_GRAPHICS_TARGET_OFFSET + g18_target_offsets[i];
        if ((rc = map_range(job, vm, va, js->targets[i].physical, js->target_sizes[i], &rw)) != 0 ||
            (rc = map_range(job, vm, COMPACT_BIAS + va, js->targets[i].physical,
                            js->target_sizes[i], &rw)) != 0)
            return rc;
        track_user_obj(js, va, &js->targets[i], 0u);
    }

    /* 5. If compute engine is already ready, map its command/channel/preempt/pool too. */
    if (js->compute_ready) {
        if ((rc = map_compute_into_client_vm(job, js, vm)) != 0)
            return rc;
    }

    js->mapped_vm = vm;
    agxw_g17_boot_invalidate_asid(job->boot, job->context);
    return 0;
}

/* ---- Answer firmware TVB grow requests (Event 6) ---- */

static void service_tvb_grow_requests(struct agxw_g17_job *job, struct agxw_g18_job_state *js)
{
    struct agxw_g18_tvb_grow_request req;
    while (agxw_g18_boot_take_tvb_grow(job->boot, &req)) {
        struct agxw_g18_recovery_word rw;
        int grew = 0;

        (void)agxw_g18_boot_recovery_word(job->boot, &rw);
        if (req.halt_count != rw.epoch)
            continue; /* stale request from previous recovery epoch */

        if (req.buffer_slot == 0u && req.vm_slot == job->context &&
            js->pb_chunk_count < G18_JOB_MAX_PB_GROW_CHUNKS &&
            js->pb_backed_blocks < AGXW_G18_PB_MAX_BLOCKS) {
            uint32_t avail = AGXW_G18_PB_MAX_BLOCKS - js->pb_backed_blocks;
            uint32_t add = avail < AGXW_G18_PB_GROW_BLOCKS ? avail : AGXW_G18_PB_GROW_BLOCKS;
            uint32_t total = ld32(js->pb_graph.cpu, PB_SHARED + 0u);
            uint32_t committed = ld32(js->pb_graph.cpu, PB_SHARED + 4u);
            uint32_t rd = ld32(js->pb_graph.cpu, PB_SHARED + 8u);
            uint32_t retained = (total + AGXW_G18_PB_CAPACITY - rd) % AGXW_G18_PB_CAPACITY;

            if (total == committed && total < AGXW_G18_PB_CAPACITY &&
                retained + add < AGXW_G18_PB_CAPACITY) {
                struct g18_pb_chunk *ch = &js->pb_chunks[js->pb_chunk_count];
                uint64_t low = VA_PB_BLOCKS + (uint64_t)js->pb_backed_blocks * AGXW_G18_PB_BLOCK_BYTES;
                uint64_t sz = (uint64_t)add * AGXW_G18_PB_BLOCK_BYTES;
                struct ntasi_agx_uat_prot rw_prot = prot_gpu_rw(0);

                if (alloc_mem(job, AGXW_G17_JOB_MEM_PARAMETER, sz, &ch->mem) == 0 &&
                    map_range(job, job->vm, low, ch->mem.physical, sz, &rw_prot) == 0 &&
                    map_range(job, job->vm, COMPACT_BIAS + low, ch->mem.physical, sz, &rw_prot) ==
                        0) {
                    uint32_t first_base = (uint32_t)(low >> 15);
                    uint32_t target;
                    ch->low_va = low;
                    ch->blocks = add;
                    js->pb_chunk_count++;
                    js->pb_backed_blocks += add;
                    agxw_g17_boot_invalidate_asid(job->boot, job->context);
                    for (uint32_t i = 0; i < add; i++) {
                        uint32_t slot = (total + i) % AGXW_G18_PB_CAPACITY;
                        st32(js->pb_graph.cpu, PB_BLOCK_TABLE + (size_t)slot * 8u,
                             first_base + i * AGXW_G18_PB_PAGES_PER_BLOCK);
                        st32(js->pb_graph.cpu, PB_BLOCK_TABLE + (size_t)slot * 8u + 4u, 0u);
                    }
                    target = (total + add) % AGXW_G18_PB_CAPACITY;
                    barrier(job);
                    st32(js->pb_graph.cpu, PB_SHARED + 0u, target);
                    barrier(job);
                    st32(js->pb_graph.cpu, PB_SHARED + 4u, target);
                    barrier(job);
                    grew = 1;
                }
            }
        }
        (void)agxw_g18_boot_reply_tvb_grow(job->boot, &req, grew);
    }
}

/* ---- Lazy Compute Engine Setup (QID 11 + Compute UMA slot 1) ---- */

static int ensure_compute_ready(struct agxw_g17_job *job, struct agxw_g18_job_state *js)
{
    struct ntasi_agx_uat_prot fw = prot_fw_rw();
    struct ntasi_agx_uat_prot gpu = prot_gpu_rw(0);
    struct agxw_g18_uma_geometry geom;
    struct agxw_g18_uma_sparse_directory dir;
    struct agxw_g18_uma_pool_state ustate;
    uint64_t sma_masks[4], sma_lo[2] = {0u, 0u}, sma_hi[2] = {0xfffu, 0u};
    uint64_t hw_desc[16];
    uint8_t *uma_table;
    int rc;

    if (js->compute_ready)
        return 0;

    if (agxw_g18_compute_channel_layout_new(2u, 6u, &js->cmp_ch_layout) != 0 ||
        agxw_g18_compute_channel_bind(&js->cmp_ch_layout, VA_COMPUTE_CH_LOW, &js->cmp_ch_ptrs) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;

    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_COMPUTE, PAGE_BYTES, &js->cmp_graph)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_QUEUE_HIGH, js->cmp_graph.physical,
                        PAGE_BYTES, &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_COMPUTE, VA_ENTRY_RING_BYTES, &js->cmp_entry)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_ENTRY_HIGH, js->cmp_entry.physical,
                        VA_ENTRY_RING_BYTES, &fw)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_ENTRY_LOW, js->cmp_entry.physical,
                        VA_ENTRY_RING_BYTES, &gpu)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_COMPUTE, PAGE_BYTES, &js->cmp_cmd)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_CMD_HIGH, js->cmp_cmd.physical,
                        PAGE_BYTES, &fw)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_CMD_LOW, js->cmp_cmd.physical,
                        PAGE_BYTES, &gpu)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_COMPUTE, js->cmp_ch_layout.allocation_bytes,
                        &js->cmp_channel)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_CH_LOW, js->cmp_channel.physical,
                        js->cmp_ch_layout.allocation_bytes, &gpu)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_COMPUTE, PAGE_BYTES, &js->cmp_support)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_SUPPORT_HIGH, js->cmp_support.physical,
                        PAGE_BYTES, &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_COMPUTE, PAGE_BYTES, &js->cmp_sched_cnt)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_SCHED_START, js->cmp_sched_cnt.physical,
                        PAGE_BYTES, &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_COMPUTE, PAGE_BYTES, &js->cmp_sched_rec)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_SCHED_START + 0x4000u,
                        js->cmp_sched_rec.physical, PAGE_BYTES, &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_COMPUTE, VA_COMPUTE_PREEMPT_BYTES,
                        &js->cmp_preempt)) != 0)
        return rc;

    /* Compute UMA pool (slot 1, 4 x 2 MiB blocks). */
    if (agxw_g18_uma_geometry(UINT64_C(0x80000000), COMPUTE_UMA_BLOCK_BYTES, 12u, 0, 1, 14u,
                              &geom) != 0 ||
        agxw_g18_uma_sparse_directory(&geom, 12u, 14u, &dir) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;
    for (uint32_t i = 0; i < 13u; i++) {
        uint64_t off = (i < 12u) ? (uint64_t)i * geom.directory_bytes_per_usc
                                 : dir.reservation_bytes - PAGE_BYTES;
        if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, PAGE_BYTES, &js->cmp_uma_dir[i])) != 0 ||
            (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_UMA_HIGH + (uint64_t)i * PAGE_BYTES,
                            js->cmp_uma_dir[i].physical, PAGE_BYTES, &fw)) != 0 ||
            (rc = map_range(job, &job->boot->mapper,
                            VA_POOL_DIRECTORY + COMPUTE_UMA_LOW_BIAS + off,
                            js->cmp_uma_dir[i].physical, PAGE_BYTES, &gpu)) != 0)
            return rc;
    }
    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, PAGE_BYTES, &js->cmp_uma_list)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_UMA_HIGH + 0x34000u,
                        js->cmp_uma_list.physical, PAGE_BYTES, &fw)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_POOL_BLOCK_LIST + COMPUTE_UMA_LOW_BIAS,
                        js->cmp_uma_list.physical, PAGE_BYTES, &gpu)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, PAGE_BYTES, &js->cmp_uma_state)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_UMA_HIGH + 0x38000u,
                        js->cmp_uma_state.physical, PAGE_BYTES, &fw)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, PAGE_BYTES, &js->cmp_uma_counter)) != 0 ||
        (rc = map_range(job, &job->boot->mapper, VA_COMPUTE_UMA_HIGH + 0x3c000u,
                        js->cmp_uma_counter.physical, PAGE_BYTES, &fw)) != 0)
        return rc;
    for (uint32_t i = 0; i < COMPUTE_UMA_BLOCKS_DEFAULT; i++) {
        uint64_t low = VA_POOL_BLOCKS + COMPUTE_UMA_LOW_BIAS +
                       (uint64_t)i * COMPUTE_UMA_BLOCK_STRIDE;
        uint64_t high = VA_COMPUTE_UMA_HIGH + 0x100000u + (uint64_t)i * COMPUTE_UMA_BLOCK_BYTES;
        if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, COMPUTE_UMA_BLOCK_BYTES,
                            &js->cmp_uma_blocks[i])) != 0 ||
            (rc = map_range(job, &job->boot->mapper, high, js->cmp_uma_blocks[i].physical,
                            COMPUTE_UMA_BLOCK_BYTES, &fw)) != 0 ||
            (rc = map_range(job, &job->boot->mapper, low, js->cmp_uma_blocks[i].physical,
                            COMPUTE_UMA_BLOCK_BYTES, &gpu)) != 0)
            return rc;
        st32(js->cmp_uma_list.cpu, (size_t)i * 4u, (uint32_t)(low >> 14));
    }

    memset(&ustate, 0, sizeof(ustate));
    ustate.statistics_id = 0u;
    ustate.grow_engine = 1u;
    ustate.priority = 2u;
    ustate.directory_gpu = VA_POOL_DIRECTORY + COMPUTE_UMA_LOW_BIAS + dir.gpu_base_offset;
    ustate.directory_stride = AGXW_G18_DIRECTORY_STRIDE;
    ustate.chunk_counters[0] = 0u;
    ustate.chunk_counters[1] = 260u;
    ustate.block_list_gpu = VA_POOL_BLOCK_LIST + COMPUTE_UMA_LOW_BIAS;
    ustate.populated_blocks = COMPUTE_UMA_BLOCKS_DEFAULT;
    ustate.block_units_64k = (uint32_t)(COMPUTE_UMA_BLOCK_BYTES >> 16);
    ustate.sma_mode = 0u;
    ustate.preempt_counter_gpu = VA_COMPUTE_UMA_HIGH + 0x3c000u;
    ustate.preempt_counter = 0u;
    ustate.compute = 1u;
    ustate.policy_value = AGXW_G18_TGMEM_POLICY;
    if (agxw_g18_encode_pool_state(&ustate, js->cmp_uma_state.cpu) != 0 ||
        agxw_g18_pack_sma_masks(sma_lo, sma_hi, 6u, sma_masks) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;
    agxw_g18_pack_uma_descriptor(js->cmp_uma_state.cpu, sma_masks, hw_desc);
    uma_table = agxw_g18_uma_table_cpu(job->boot);
    memcpy(uma_table + 0x80u, hw_desc, sizeof(hw_desc));

    /* Compute channel state (offset 0), ptrs (+0x100), job list (+0x200),
     * control (+0x300), items (+0x400), configs (+0xc00), kicks (+0x1400). */
    {
        struct agxw_g18_channel_state_reset_values rst;
        memset(&rst, 0, sizeof(rst));
        rst.uncached_state = VA_COMPUTE_QUEUE_HIGH + 0x100u;
        rst.command_pointer_ring = VA_COMPUTE_QUEUE_HIGH + 0x400u;
        rst.gpu_va_10 = VA_COMPUTE_QUEUE_HIGH + 0x200u;
        rst.word_44 = 0u;
        rst.channel_control = VA_COMPUTE_QUEUE_HIGH + 0x300u;
        agxw_g18_encode_channel_state_reset(&rst, js->cmp_graph.cpu);
    }
    st32(js->cmp_graph.cpu, 0x150u, UINT32_MAX);
    st32(js->cmp_graph.cpu, 0x160u, 0x100u);
    st64(js->cmp_graph.cpu, 0x208u, VA_COMPUTE_QUEUE_HIGH + 0x200u);
    js->cmp_graph.cpu[0x300u] = 0xffu;
    js->cmp_graph.cpu[0x301u] = 0xffu;
    js->cmp_graph.cpu[0x305u] = 1u;
    js->cmp_graph.cpu[0x326u] = 2u;
    js->cmp_graph.cpu[0x333u] = 0xffu;

    if (agxw_g18_scheduler_init_records(js->cmp_sched_rec.cpu, PAGE_BYTES,
                                        VA_COMPUTE_SCHED_START) != 0 ||
        agxw_g18_scheduler_prepare_record(js->cmp_sched_rec.cpu, VA_COMPUTE_SCHED_START, 1u,
                                          AGXW_G18_SCHED_DEFAULT_THRESHOLD, 0u, 0u) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;
    barrier(job);

    /* 3-step tag-15 bring-up for QID 11. */
    for (uint32_t step = 0u; step < 3u; step++) {
        struct agxw_g18_channel_config cfg;
        uint8_t outer[1][24];
        uint32_t target = step + 1u;
        size_t cfg_off = 0xc00u + (size_t)step * 0x100u;

        memset(&cfg, 0, sizeof(cfg));
        cfg.ring_low = VA_COMPUTE_ENTRY_LOW;
        cfg.ring_high = VA_COMPUTE_ENTRY_HIGH;
        cfg.queue_id = G18_QID_COMPUTE;
        cfg.install = (step == 0u) ? 1u : 0u;
        cfg.priority = 2u;
        cfg.data_master = 2u;
        cfg.context_id = job->context;
        if (step >= 2u) {
            cfg.uma_state = VA_COMPUTE_UMA_HIGH + 0x38000u;
            cfg.has_uma_generation = 1u;
            cfg.uma_generation = 1u;
            cfg.uma_slot = 1u;
        }
        cfg.channel_control = VA_COMPUTE_QUEUE_HIGH + 0x300u;
        cfg.update_scheduler = (step == 1u) ? 1u : 0u;
        cfg.sub_priority = 2u;
        if (agxw_g18_encode_channel_config(&cfg, js->cmp_graph.cpu + cfg_off) != 0)
            return AGXW_G17_JOB_ERR_ENCODE;
        st64(js->cmp_graph.cpu, 0x400u + (size_t)step * 8u, VA_COMPUTE_QUEUE_HIGH + cfg_off);
        encode_outer_record(outer[0], VA_COMPUTE_QUEUE_HIGH, G18_QID_COMPUTE, (uint16_t)target);
        barrier(job);
        st32(js->cmp_graph.cpu, 0x140u, target);
        barrier(job);
        if (agxw_g18_boot_publish_cl2_records(
                job->boot, (const uint8_t(*)[24])outer, 1u, NULL) != 0)
            return AGXW_G17_JOB_ERR_FIRMWARE;

        for (uint32_t poll = 0u;; poll++) {
            if (agxw_g18_boot_poll(job->boot) != 0)
                return AGXW_G17_JOB_ERR_FIRMWARE;
            if (ld32(js->cmp_graph.cpu, 0x100u) == target &&
                ld32(js->cmp_graph.cpu, 0x130u) == target)
                break;
            if (poll >= 5000u)
                return AGXW_G17_JOB_ERR_TIMEOUT;
            agxw_g17_boot_sleep(job->boot, 500u);
        }
    }

    js->cmp_inner_head = 3u;
    js->cmp_uma_gen = 1u;
    js->compute_ready = 1u;
    job->compute_installed = 1u;
    if (js->mapped_vm == job->vm)
        return map_compute_into_client_vm(job, js, job->vm);
    return map_into_client_vm(job, js, job->vm);
}

/* ---- VM address-space coverage adapter ---- */

struct g18_vm_covers_ctx {
    struct agxw_kernel_uat_mapper *mapper;
    int (*cb)(void *context, uint64_t va, uint64_t size, int write);
    void *cb_ctx;
};

static int g18_vm_covers_adapter(void *context, uint64_t address, uint64_t size,
                                 enum agxw_g17_gpu_access access)
{
    struct g18_vm_covers_ctx *c = (struct g18_vm_covers_ctx *)context;
    int write = (access != AGXW_G17_GPU_READ) ? 1 : 0;
    if (c->cb != NULL)
        return c->cb(c->cb_ctx, address, size, write);
    if (c->mapper == NULL)
        return 0;
    {
        uint64_t cur = address & ~(PAGE_BYTES - 1u);
        uint64_t end = (address + size + PAGE_BYTES - 1u) & ~(PAGE_BYTES - 1u);
        while (cur < end) {
            uint64_t phys = 0, leaf = 0;
            if (agxw_kernel_uat_translate(c->mapper, cur, &phys, &leaf) != 0 || (leaf & 3u) != 3u)
                return 0;
            cur += PAGE_BYTES;
        }
        return 1;
    }
}

static int ensure_targets_for_render(struct agxw_g17_job *job, struct agxw_g18_job_state *js,
                                     const struct agxw_g17_render_parameters *p)
{
    struct agxw_g18_native_target_layout plan;
    struct ntasi_agx_uat_prot rw = prot_gpu_rw(0);
    uint64_t sizes[6];
    uint64_t old_sizes[6];
    uint8_t grown[6] = {0};
    int any_grown = 0;

    if (agxw_g18_native_target_layout_layers(p->width, p->height, p->layers, 1u, p->utile_width,
                                             p->utile_height, &plan) != 0)
        return AGXW_G17_JOB_ERR_TRANSLATE;

    sizes[0] = plan.target_bytes;
    sizes[1] = plan.tpc_bytes;
    sizes[2] = plan.deflake_bytes;
    sizes[3] = PAGE_BYTES;
    sizes[4] = PAGE_BYTES;
    sizes[5] = plan.aux_bytes;

    for (uint32_t i = 0; i < 6u; i++) {
        old_sizes[i] = js->target_sizes[i];
        if (js->targets[i].cpu == NULL || js->target_sizes[i] < sizes[i]) {
            int rc = alloc_mem(job, AGXW_G17_JOB_MEM_TARGET, sizes[i], &js->targets[i]);
            if (rc != 0)
                return rc;
            js->target_sizes[i] = sizes[i];
            grown[i] = 1u;
            any_grown = 1;
        } else {
            memset(js->targets[i].cpu, 0, (size_t)sizes[i]);
        }
    }
    if (agxw_g18_initialize_deflake(js->targets[2].cpu, AGXW_G18_DEFLAKE_BYTES, p->width,
                                    p->height) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;
    js->target_plan = plan;
    if (js->mapped_vm != job->vm)
        return map_into_client_vm(job, js, job->vm);
    if (any_grown) {
        for (uint32_t i = 0; i < 6u; i++) {
            uint64_t va;
            int rc;
            if (!grown[i])
                continue;
            va = VA_GRAPHICS_TARGET_OFFSET + g18_target_offsets[i];
            if (old_sizes[i] > 0u) {
                unmap_range(job, job->vm, va, old_sizes[i]);
                unmap_range(job, job->vm, COMPACT_BIAS + va, old_sizes[i]);
            }
            if ((rc = map_range(job, job->vm, va, js->targets[i].physical, js->target_sizes[i],
                                &rw)) != 0 ||
                (rc = map_range(job, job->vm, COMPACT_BIAS + va, js->targets[i].physical,
                                js->target_sizes[i], &rw)) != 0)
                return rc;
            track_user_obj(js, va, &js->targets[i], 0u);
        }
        agxw_g17_boot_invalidate_asid(job->boot, job->context);
    }
    return 0;
}

/* ---- Exported G18G job engine API ---- */

int agxw_g18_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                      const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                      const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes)
{
    struct agxw_g17_job_memory state_mem;
    struct agxw_g18_job_state *js;
    int rc;

    (void)first;
    (void)first_bytes;
    if (job == NULL || boot == NULL || ops == NULL || ops->allocate == NULL || vm == NULL ||
        vm->mapper == NULL || !boot->running || boot->faulted)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (job->attempted)
        return AGXW_G17_JOB_ERR_STATE;

    memset(job, 0, sizeof(*job));
    job->attempted = 1;
    job->ops = *ops;
    job->boot = boot;
    job->gfx_data = gfx_data_view;
    job->vm = vm->mapper;
    job->external_vm = 1;
    job->context = vm->context;
    job->vm_ttb[0] = vm->ttb0;
    job->vm_ttb[1] = vm->ttb1;
    job->trace.magic = AGXW_G17_JOB_TRACE_MAGIC;
    job->trace.version = AGXW_G17_JOB_TRACE_VERSION;
    job->trace.size = (uint32_t)sizeof(job->trace);

    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_HOST, sizeof(*js), &state_mem)) != 0)
        return rc;
    js = (struct agxw_g18_job_state *)state_mem.cpu;
    memset(js, 0, sizeof(*js));
    js->self_mem = state_mem;
    job->g18 = js;

    if ((rc = init_render_uma_pool(job, js)) != 0 ||
        (rc = init_parameter_buffer(job, js)) != 0 ||
        (rc = init_graphics_queues(job, js)) != 0)
        return rc;

    /* Initial 256x256 default targets so open always has valid backing. */
    {
        struct agxw_g17_render_parameters defp;
        memset(&defp, 0, sizeof(defp));
        defp.width = 256u;
        defp.height = 256u;
        defp.layers = 1u;
        defp.utile_width = 32u;
        defp.utile_height = 32u;
        if ((rc = ensure_targets_for_render(job, js, &defp)) != 0)
            return rc;
    }

    job->published = 1;
    job->trace.published = 1;
    job->trace.retained = 1;
    job->common_ready = 1;
    job->graphics_prepared = 1;
    boot->job_contexts |= UINT64_C(1) << vm->context;

    if ((rc = install_graphics_queues(job, js)) != 0) {
        agxw_g18_boot_fault(boot, AGXW_G17_BOOT_ERR_REPORT, (uint64_t)(uint32_t)rc);
        job->faulted = 1;
        return rc;
    }
    return 0;
}

int agxw_g18_job_open_compute(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                              const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                              const struct agxw_g17_job_vm *vm, const void *first,
                              size_t first_bytes)
{
    int rc = agxw_g18_job_open(job, boot, ops, gfx_data_view, vm, first, first_bytes);
    if (rc != 0)
        return rc;
    return ensure_compute_ready(job, g18_js(job));
}

int agxw_g18_job_prepare_graphics(struct agxw_g17_job *job, const void *command, size_t bytes)
{
    struct agxw_g18_job_state *js = g18_js(job);
    if (js == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    (void)command;
    (void)bytes;
    return install_graphics_queues(job, js);
}

int agxw_g18_job_check_command(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                               int compare,
                               int (*vm_covers)(void *context, uint64_t va, uint64_t size,
                                                int write),
                               void *vm_context, struct agxw_g17_job_refusal *refusal)
{
    struct agxw_g18_job_state *js = g18_js(job);
    struct g18_vm_covers_ctx vctx;
    struct agxw_g17_translate_space space;
    int rc;

    (void)compare;
    if (refusal)
        memset(refusal, 0, sizeof(*refusal));
    if (js == NULL || command == NULL || command_bytes == 0u)
        return AGXW_G17_JOB_ERR_ARGUMENT;

    vctx.mapper = job->vm;
    vctx.cb = vm_covers;
    vctx.cb_ctx = vm_context;
    space.context = &vctx;
    space.covers = g18_vm_covers_adapter;
    space.usc_base = UINT64_C(0x10000000000);
    space.user_start = COMPACT_BIAS;
    space.user_end = UINT64_C(0x40000000000);

    rc = agxw_g18_translate_render((const uint8_t *)command, command_bytes, NULL, NULL, &space,
                                   (uint64_t)RENDER_UMA_BLOCKS * RENDER_UMA_BLOCK_BYTES,
                                   RENDER_UMA_CHUNKS, &js->staged_render);
    if (rc != 0) {
        if (refusal) {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = rc;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    return 0;
}

int agxw_g18_job_check_compute_vm(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                                  const void *payload, size_t bytes)
{
    struct agxw_g17_compute_command cmd;
    struct agxw_g18_compute_plan plan;
    (void)job;
    (void)mapper;
    if (payload == NULL || bytes == 0u)
        return AGXW_G17_JOB_ERR_TRANSLATE;
    if (agxw_g17_parse_compute_command((const uint8_t *)payload, bytes, &cmd) != 0)
        return AGXW_G17_JOB_ERR_TRANSLATE;
    if (cmd.prior_vdm != 0u || cmd.prior_cdm != 0u ||
        cmd.control_stream_base == 0u || cmd.control_stream_end < cmd.control_stream_base + 4u)
        return AGXW_G17_JOB_ERR_TRANSLATE;
    if ((cmd.flags & AGXW_G17_COMPUTE_G18_RESOURCES) != 0u &&
        agxw_g18_compute_plan_from_uapi(cmd.g18_resources, &plan) != 0)
        return AGXW_G17_JOB_ERR_TRANSLATE;
    return 0;
}

int agxw_g18_job_check_render_vm(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                                 const void *payload, size_t bytes)
{
    struct agxw_kernel_uat_mapper *saved = job ? job->vm : NULL;
    int rc;
    if (job == NULL || mapper == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    job->vm = mapper;
    rc = agxw_g18_job_check_command(job, payload, bytes, 0, NULL, NULL, NULL);
    job->vm = saved;
    return rc;
}

int agxw_g18_job_submit(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                        uint64_t tag, const struct agxw_g17_job_expect *expect)
{
    struct agxw_g18_job_state *js = g18_js(job);
    struct agxw_g17_render_parameters *p;
    struct agxw_g18_render_controls *c;
    struct agxw_g17_sksm_rce ta_rce[4], fr_rce[4];
    uint32_t gen, before_inner, after_inner, sched_sub;
    uint8_t outer[2][24];
    int rc;

    (void)expect;
    if (js == NULL || job->faulted || !job->boot->running)
        return AGXW_G17_JOB_ERR_STATE;
    if (js->inflight_generation != 0u)
        return AGXW_G17_JOB_ERR_BUSY;
    if ((rc = agxw_g18_job_check_command(job, command, command_bytes, 0, NULL, NULL, NULL)) != 0)
        return rc;

    p = &js->staged_render.parameters;
    c = &js->staged_render.controls;
    if ((rc = ensure_targets_for_render(job, js, p)) != 0)
        return rc;

    /* Populate kernel-owned target & PB addresses. */
    p->context_base = COMPACT_BIAS;
    p->tilemap = COMPACT_BIAS + VA_GRAPHICS_TARGET_OFFSET + g18_target_offsets[0];
    p->layermeta = p->tilemap + js->target_plan.tilemap_bytes;
    p->heapmeta = p->tilemap + js->target_plan.heapmeta_offset;
    p->tpc = COMPACT_BIAS + VA_GRAPHICS_TARGET_OFFSET + g18_target_offsets[1];
    p->deflake_3 = VA_GRAPHICS_TARGET_OFFSET + g18_target_offsets[2];
    p->deflake_2 = p->deflake_3 + 0xc0u;
    p->deflake_1 = p->deflake_3 + 0x980u;
    p->ta_status = VA_GRAPHICS_TARGET_OFFSET + g18_target_offsets[3];
    p->fragment_status = VA_GRAPHICS_TARGET_OFFSET + g18_target_offsets[4];
    p->aux_fb = VA_GRAPHICS_TARGET_OFFSET + g18_target_offsets[5];
    p->cycle = VA_PB_SCENE_SCRATCH + 0x40u + (uint64_t)PB_ACTIVE_SCENE * 0x40u;
    p->record_index = (VA_PB_METRICS_LOW + (uint64_t)PB_ACTIVE_SCENE * 0x40u) | 1u;
    p->ta_hardware_buffer_id = 0u;
    p->usc_flist_hardware_buffer_id = 0u;

    /* Reset active scene record and clear hardware timestamps. */
    memcpy(js->pb_graph.cpu + PB_SCENES + PB_ACTIVE_SCENE * PB_SCENE_BYTES, js->pb_scene_template,
           PB_SCENE_BYTES);
    memset(js->gfx_signals.cpu + 0xc000u, 0, 0x20u);

    gen = js->gfx_generation + 1u;
    if (gen > 0xffffffu)
        return AGXW_G17_JOB_ERR_STATE;

    if (js->staged_render.has_scratch) {
        c->ta.resource_word = (uint64_t)js->staged_render.scratch.stages[0].register_pair[0] |
                              ((uint64_t)js->staged_render.scratch.stages[0].register_pair[1] << 16);
        c->fragment.resource_word =
            (uint64_t)js->staged_render.scratch.stages[1].register_pair[0] |
            ((uint64_t)js->staged_render.scratch.stages[1].register_pair[1] << 16);
    }

    agxw_g18_application_build_inputs(
        p, c, &js->target_plan, job->context, gen, VA_GRAPHICS_SIGNALS,
        VA_GRAPHICS_SCHED_START + 0x4000u, VA_GRAPHICS_PB_HIGH,
        VA_PB_GRAPH + PB_SCENES + (uint64_t)PB_ACTIVE_SCENE * PB_SCENE_BYTES,
        VA_PB_GRAPH + PB_SCENES + (uint64_t)PB_SCENE_COUNT * PB_SCENE_BYTES, 0u,
        VA_GRAPHICS_UMA_STATE, &js->render_inputs);

    memset(&js->render_ws, 0, sizeof(js->render_ws));
    memset(js->ta_cmd_staging, 0, sizeof(js->ta_cmd_staging));
    memset(js->frag_cmd_staging, 0, sizeof(js->frag_cmd_staging));
    if (agxw_g18_build_ta_program(&js->render_ws, p, c) != 0 ||
        agxw_g18_build_fragment_programs(&js->render_ws, p, c) != 0 ||
        agxw_g18_encode_3d_command(js->frag_cmd_staging, VA_GRAPHICS_JOB_LOW + 0x4000u,
                                   &js->render_inputs, &js->render_ws, fr_rce) != 0 ||
        agxw_g18_encode_ta_command(js->ta_cmd_staging, VA_GRAPHICS_JOB_LOW, &js->render_inputs,
                                   &js->render_ws, ta_rce) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;

    memcpy(js->gfx_cmds.cpu, js->ta_cmd_staging, AGXW_G18_TA_COMMAND_BYTES);
    memcpy(js->gfx_cmds.cpu + 0x4000u, js->frag_cmd_staging, AGXW_G18_3D_COMMAND_BYTES);

    before_inner = js->gfx_inner_head;
    after_inner = (before_inner + 3u) & 0xffu;

    /* Encode SKSM entries + tag-15 context config + tag-14 kicks for 3D (stage 1) & TA (stage 0). */
    for (int stage_i = 1; stage_i >= 0; stage_i--) {
        uint32_t st = (uint32_t)stage_i;
        uint8_t qid = (st == 0u) ? G18_QID_TA : G18_QID_3D;
        uint64_t ch_va = VA_GRAPHICS_QUEUE_HIGH + ((st == 0u) ? QG_CHANNEL_0 : QG_CHANNEL_1);
        uint64_t cmd_va = VA_GRAPHICS_JOB_HIGH + ((st == 0u) ? 0u : 0x4000u);
        size_t cfg_off = ((st == 0u) ? QG_CONFIGS_0 : QG_CONFIGS_1) + 0x300u;
        size_t kick_off = (st == 0u) ? QG_KICKS_0 : QG_KICKS_1;
        size_t items_base = (st == 0u) ? QG_ITEMS_0 : QG_ITEMS_1;

        struct agxw_g17_sksm_queue q;
        struct agxw_g17_sksm_operands op;
        struct agxw_g17_sksm_dependency dep;
        struct agxw_g17_sksm_prepared prep;
        struct agxw_g18_channel_config cfg;
        uint64_t hw_stamp = 0;

        (void)agxw_g18_hardware_stamp(gen << 8, 256u, 0u, 1u, &hw_stamp);
        memset(&q, 0, sizeof(q));
        q.id = qid;
        q.priority = 2u;
        q.current_stamp = gen;
        q.has_previous_stamp = (gen > 1u) ? 1u : 0u;
        q.previous_stamp = (gen > 1u) ? (uint64_t)(gen - 1u) : 0u;

        memset(&op, 0, sizeof(op));
        if (st == 1u) {
            dep.queue_id = G18_QID_TA;
            dep.stamp = hw_stamp;
            dep.kind = 1u;
            op.barriers = &dep;
            op.barrier_count = 1u;
        }
        op.first_predecessor = hw_stamp - 1u;
        op.implicit_dependency_type = 1u;
        op.payload[0] = cmd_va;
        op.payload[1] = ch_va;
        op.qos_byte_32 = 0u;
        op.qos_class_40 = (st == 0u) ? AGXW_G18_TA_QOS_CLASS : AGXW_G18_3D_QOS_CLASS;
        op.qos_word_48 = 0xffffu;
        memcpy(op.rce, (st == 0u) ? ta_rce : fr_rce, sizeof(op.rce));
        op.auxiliary = UINT64_C(0x3fffffffffffff);

        if (agxw_g17_prepare_sksm_entry(&q, &op, &prep) != 0)
            return AGXW_G17_JOB_ERR_ENCODE;
        memcpy(js->gfx_entries[st].cpu + prep.offset, prep.bytes, sizeof(prep.bytes));

        memset(&cfg, 0, sizeof(cfg));
        cfg.ring_low = VA_GRAPHICS_ENTRY_LOW + (uint64_t)st * VA_ENTRY_RING_BYTES;
        cfg.ring_high = VA_GRAPHICS_ENTRY_HIGH + (uint64_t)st * VA_ENTRY_RING_BYTES;
        cfg.queue_id = qid;
        cfg.priority = 2u;
        cfg.data_master = st;
        cfg.context_id = job->context;
        cfg.uma_state = VA_GRAPHICS_UMA_STATE;
        cfg.has_uma_generation = 1u;
        cfg.uma_generation = 0u;
        cfg.uma_slot = 0u;
        cfg.channel_control = VA_GRAPHICS_QUEUE_HIGH + QG_CONTROL;
        cfg.sub_priority = 2u;
        cfg.update_context = 1u;
        cfg.gart_flag = 1u;
        if (st == 0u) {
            cfg.has_parameter_buffer = 1u;
            cfg.parameter_buffer.address = VA_GRAPHICS_PB_HIGH;
            cfg.parameter_buffer.timestamp = 1u;
            cfg.parameter_buffer.hardware_buffer_id = 0u;
            cfg.parameter_buffer.manager_id = G18_QID_3D;
        }
        if (agxw_g18_encode_channel_config(&cfg, js->gfx_graph.cpu + cfg_off) != 0 ||
            agxw_g17_encode_sksm_add_kicks_for((enum agxw_g17_data_master)st, qid, 2u, gen, 1u,
                                               js->gfx_graph.cpu + kick_off) != 0)
            return AGXW_G17_JOB_ERR_ENCODE;

        {
            uint64_t ptrs[3] = {cmd_va, VA_GRAPHICS_QUEUE_HIGH + cfg_off,
                                VA_GRAPHICS_QUEUE_HIGH + kick_off};
            for (uint32_t k = 0; k < 3u; k++)
                st64(js->gfx_graph.cpu, items_base + (size_t)((before_inner + k) & 0xffu) * 8u,
                     ptrs[k]);
        }
        encode_outer_record(outer[1u - st], ch_va, qid, (uint16_t)after_inner);
        js->gfx_last_hw_stamp[st] = hw_stamp;
        js->gfx_last_event_stamp[st] = gen << 8;
    }

    /* Advance PB counter & scheduler submitted counter (2 stages), then publish. */
    st32(js->pb_graph.cpu, PB_COUNTER, gen);
    sched_sub = ld32(js->gfx_sched_cnt.cpu, 0u) + 2u;
    st32(js->gfx_sched_cnt.cpu, 0u, sched_sub);
    barrier(job);
    st32(js->gfx_graph.cpu, QG_PTR_1 + 0x40u, after_inner);
    st32(js->gfx_graph.cpu, QG_PTR_0 + 0x40u, after_inner);
    barrier(job);
    if (agxw_g18_boot_publish_cl2_records(
            job->boot, (const uint8_t(*)[24])outer, 2u, NULL) != 0)
        return AGXW_G17_JOB_ERR_FIRMWARE;

    js->gfx_generation = gen;
    js->gfx_inner_head = after_inner;
    js->inflight_is_compute = 0u;
    js->inflight_generation = gen;
    js->inflight_tag = tag;
    js->inflight_polls = 0u;
    js->inflight_since = job->boot->ops.counter ? job->boot->ops.counter(job->boot->ops.context) : 0u;
    job->inflight_generation = gen;
    job->inflight_phase = AGXW_G17_JOB_PHASE_DRAW;
    job->inflight_tag = tag;
    job->submitted_generation = gen;
    return 0;
}

int agxw_g18_job_submit_compute(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                uint64_t tag)
{
    struct agxw_g18_job_state *js = g18_js(job);
    struct agxw_g17_compute_command ucmd;
    struct agxw_g18_compute_plan plan;
    struct agxw_g18_compute_command_inputs cin;
    struct agxw_g18_compute_register_inputs rin;
    struct agxw_g18_compute_register_summary rsum;
    struct agxw_g17_sksm_queue q;
    struct agxw_g17_sksm_operands op;
    struct agxw_g17_sksm_prepared prep;
    struct agxw_g18_channel_config cfg;
    uint8_t outer[1][24];
    uint32_t gen, before_inner, after_inner;
    uint64_t hw_stamp = 0;
    int rc;

    if (js == NULL || job->faulted || !job->boot->running)
        return AGXW_G17_JOB_ERR_STATE;
    if (js->inflight_generation != 0u)
        return AGXW_G17_JOB_ERR_BUSY;
    if (agxw_g17_parse_compute_command((const uint8_t *)payload, bytes, &ucmd) != 0 ||
        ucmd.prior_vdm != 0u || ucmd.prior_cdm != 0u || ucmd.control_stream_base == 0u ||
        ucmd.control_stream_end < ucmd.control_stream_base + 4u)
        return AGXW_G17_JOB_ERR_TRANSLATE;
    if ((rc = ensure_compute_ready(job, js)) != 0)
        return rc;
    if (js->mapped_vm != job->vm && (rc = map_into_client_vm(job, js, job->vm)) != 0)
        return rc;

    gen = js->cmp_generation + 1u;
    if (gen > 0xffffffu)
        return AGXW_G17_JOB_ERR_STATE;
    memset(js->cmp_preempt.cpu, 0, VA_COMPUTE_PREEMPT_BYTES);
    memset(js->cmp_support.cpu, 0, 0x100u);

    memset(&cin, 0, sizeof(cin));
    cin.sequence = gen;
    cin.d100 = gen;
    cin.d198 = VA_COMPUTE_SCHED_START + 0x4000u;
    cin.d4e0 = ucmd.control_stream_end - 4u;
    cin.d7b8 = VA_COMPUTE_UMA_HIGH + 0x38000u;
    cin.stamp_addresses[0] = VA_COMPUTE_SUPPORT_HIGH + 0x00u;
    cin.stamp_addresses[1] = VA_COMPUTE_SUPPORT_HIGH + 0x40u;
    cin.d1b0 = VA_COMPUTE_SUPPORT_HIGH + 0x80u;
    cin.d1b8 = VA_COMPUTE_SUPPORT_HIGH + 0xc0u;
    cin.completion.stamp = gen << 8;
    cin.completion.index = G18_QID_COMPUTE;
    cin.completion.entries = 256u;
    cin.completion.generation = 0u;
    cin.completion.base = 1u;

    memset(&rin, 0, sizeof(rin));
    rin.command_gpu = VA_COMPUTE_CMD_LOW;
    rin.program[0] = VA_COMPUTE_PREEMPT_DRIVER;
    rin.program[1] = ucmd.control_stream_base;
    rin.program[2] = VA_COMPUTE_PREEMPT_DRIVER + 0x1b80u;
    rin.program[3] = VA_COMPUTE_PREEMPT_DRIVER + 0x1b88u;
    rin.program[4] = VA_COMPUTE_PREEMPT_DRIVER + 0x1b90u;
    rin.program[5] = VA_COMPUTE_PREEMPT_DRIVER + 0x1b98u;
    rin.operands[0] = js->cmp_ch_ptrs.operands[0];
    rin.operands[1] = js->cmp_ch_ptrs.operands[1];
    rin.support_control = js->cmp_ch_ptrs.control;
    rin.context_id = job->context;
    rin.clusters = 2u;
    rin.cluster_width = 6u;
    rin.pool_slot = 1u;
    rin.d550 = 16u;
    rin.d558 = 6u;
    rin.d774 = 0x1cu;
    rin.d5c4 = 8u;
    rin.d420 = 0u;
    rin.d418 = 2u;
    rin.d50c = 1u;
    rin.d514 = UINT32_MAX;
    rin.a10aac = 1u;
    rin.a6d0 = 1u;
    rin.sma_units = 0u;
    rin.d62a = ((ucmd.flags & (1u << 18)) != 0u) ? 1u : 0u;
    rin.d630 = 1u;
    if ((ucmd.flags & AGXW_G17_COMPUTE_G18_RESOURCES) != 0u &&
        agxw_g18_compute_plan_from_uapi(ucmd.g18_resources, &plan) == 0) {
        rin.d550 = plan.ideal.register_pair[0];
        rin.d558 = plan.ideal.register_pair[1];
        rin.sma_units = plan.sma_units;
    }

    memset(js->cmp_cmd_staging, 0, sizeof(js->cmp_cmd_staging));
    if (agxw_g18_encode_compute_command(js->cmp_cmd_staging, &cin, &rin, &rsum) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;
    memcpy(js->cmp_cmd.cpu, js->cmp_cmd_staging, AGXW_G18_COMPUTE_COMMAND_BYTES);

    (void)agxw_g18_hardware_stamp(gen << 8, 256u, 0u, 1u, &hw_stamp);
    memset(&q, 0, sizeof(q));
    q.id = G18_QID_COMPUTE;
    q.priority = 2u;
    q.current_stamp = gen;
    q.has_previous_stamp = (gen > 1u) ? 1u : 0u;
    q.previous_stamp = (gen > 1u) ? (uint64_t)(gen - 1u) : 0u;

    memset(&op, 0, sizeof(op));
    op.first_predecessor = 0u;
    op.implicit_dependency_type = 1u;
    op.payload[0] = VA_COMPUTE_CMD_HIGH;
    op.payload[1] = VA_COMPUTE_QUEUE_HIGH;
    op.qos_byte_32 = 3u;
    op.qos_class_40 = 8u;
    op.qos_word_48 = 0xffffu;
    op.event_mask[2] = UINT64_C(1) << job->context;
    op.rce[0].address = rsum.main_gpu;
    op.rce[0].tag = (uint8_t)rsum.main_count;
    if (rsum.secondary_count != 0u) {
        op.rce[1].address = rsum.secondary_gpu;
        op.rce[1].tag = (uint8_t)rsum.secondary_count;
    }
    op.auxiliary = UINT64_C(0x3fffffffffffff);

    if (agxw_g17_prepare_sksm_entry(&q, &op, &prep) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;
    memcpy(js->cmp_entry.cpu + prep.offset, prep.bytes, sizeof(prep.bytes));

    memset(&cfg, 0, sizeof(cfg));
    cfg.ring_low = VA_COMPUTE_ENTRY_LOW;
    cfg.ring_high = VA_COMPUTE_ENTRY_HIGH;
    cfg.queue_id = G18_QID_COMPUTE;
    cfg.priority = 2u;
    cfg.data_master = 2u;
    cfg.context_id = job->context;
    cfg.uma_state = VA_COMPUTE_UMA_HIGH + 0x38000u;
    cfg.has_uma_generation = 1u;
    cfg.uma_generation = js->cmp_uma_gen;
    cfg.uma_slot = 1u;
    cfg.channel_control = VA_COMPUTE_QUEUE_HIGH + 0x300u;
    cfg.sub_priority = 2u;
    cfg.update_context = 1u;
    cfg.gart_flag = 1u;

    if (agxw_g18_encode_channel_config(&cfg, js->cmp_graph.cpu + 0xf00u) != 0 ||
        agxw_g17_encode_sksm_add_kicks_for(AGXW_G17_DATA_MASTER_COMPUTE, G18_QID_COMPUTE, 2u, gen,
                                           1u, js->cmp_graph.cpu + 0x1400u) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;

    before_inner = js->cmp_inner_head;
    after_inner = (before_inner + 3u) & 0xffu;
    {
        uint64_t ptrs[3] = {VA_COMPUTE_CMD_HIGH, VA_COMPUTE_QUEUE_HIGH + 0xf00u,
                            VA_COMPUTE_QUEUE_HIGH + 0x1400u};
        for (uint32_t k = 0; k < 3u; k++)
            st64(js->cmp_graph.cpu, 0x400u + (size_t)((before_inner + k) & 0xffu) * 8u, ptrs[k]);
    }
    encode_outer_record(outer[0], VA_COMPUTE_QUEUE_HIGH, G18_QID_COMPUTE, (uint16_t)after_inner);
    st32(js->cmp_sched_cnt.cpu, 0u, gen);
    barrier(job);
    st32(js->cmp_graph.cpu, 0x140u, after_inner);
    barrier(job);
    if (agxw_g18_boot_publish_cl2_records(
            job->boot, (const uint8_t(*)[24])outer, 1u, NULL) != 0)
        return AGXW_G17_JOB_ERR_FIRMWARE;

    js->cmp_generation = gen;
    js->cmp_inner_head = after_inner;
    js->cmp_last_hw_stamp = hw_stamp;
    js->cmp_last_event_stamp = gen << 8;
    js->inflight_is_compute = 1u;
    js->inflight_generation = gen;
    js->inflight_tag = tag;
    js->inflight_polls = 0u;
    js->inflight_since = job->boot->ops.counter ? job->boot->ops.counter(job->boot->ops.context) : 0u;
    job->inflight_generation = gen;
    job->inflight_phase = AGXW_G17_JOB_PHASE_COMPUTE;
    job->inflight_tag = tag;
    job->compute_submitted_generation = gen;
    job->compute_submits++;
    return 0;
}

static void g18_on_recovery_halted(void *ctx)
{
    struct agxw_g17_job *job = (struct agxw_g17_job *)ctx;
    struct agxw_g18_job_state *js = g18_js(job);
    if (js == NULL)
        return;
    /* Publish last-kicked stamps into block_800 for QIDs 9, 10, 11 before 1->2. */
    (void)agxw_g18_boot_publish_queue_progress(
        job->boot, G18_QID_TA, js->gfx_last_hw_stamp[0] ? 1u : 0u, js->gfx_last_hw_stamp[0]);
    (void)agxw_g18_boot_publish_queue_progress(
        job->boot, G18_QID_3D, js->gfx_last_hw_stamp[1] ? 1u : 0u, js->gfx_last_hw_stamp[1]);
    (void)agxw_g18_boot_publish_queue_progress(
        job->boot, G18_QID_COMPUTE, js->cmp_last_hw_stamp ? 1u : 0u, js->cmp_last_hw_stamp);
}

int agxw_g18_job_recover(struct agxw_g17_job *job)
{
    struct agxw_g18_job_state *js = g18_js(job);
    int rc;

    if (js == NULL || job->boot == NULL || !job->boot->running || job->boot->faulted)
        return AGXW_G17_JOB_ERR_STATE;

    rc = agxw_g18_boot_recover(job->boot, 1, g18_on_recovery_halted, job);
    if (rc != 0)
        return AGXW_G17_JOB_ERR_FIRMWARE;

    /* Publish recovered stamps for any in-flight work so next frame starts clean. */
    if (js->inflight_generation != 0u) {
        if (js->inflight_is_compute) {
            st32(js->cmp_support.cpu, 0x00u, js->cmp_last_event_stamp);
            job->compute_generation = js->inflight_generation;
            job->compute_retired++;
        } else {
            st32(js->gfx_signals.cpu, 0x4000u + G18_QID_TA * 4u, js->gfx_last_event_stamp[0]);
            st32(js->gfx_signals.cpu, 0x4000u + G18_QID_3D * 4u, js->gfx_last_event_stamp[1]);
            job->generation = js->inflight_generation;
        }
        barrier(job);
        js->inflight_generation = 0u;
        job->inflight_generation = 0u;
        job->inflight_phase = AGXW_G17_JOB_PHASE_NONE;
    }
    return 0;
}

int agxw_g18_job_service(struct agxw_g17_job *job, uint64_t *tag)
{
    struct agxw_g18_job_state *js = g18_js(job);
    struct agxw_g18_recovery_word rw;
    int prc;

    if (js == NULL || job->faulted || !job->boot->running)
        return AGXW_G17_JOB_ERR_STATE;
    if (js->inflight_generation == 0u)
        return AGXW_G17_JOB_SERVICE_IDLE;

    js->inflight_polls++;
    prc = agxw_g18_boot_poll(job->boot);
    service_tvb_grow_requests(job, js);

    (void)agxw_g18_boot_recovery_word(job->boot, &rw);
    if (prc == AGXW_G17_BOOT_ERR_REPORT || rw.state != 0u) {
        /* Same-boot firmware recovery! */
        if (agxw_g18_boot_recover(job->boot, 0, g18_on_recovery_halted, job) == 0) {
            if (tag)
                *tag = js->inflight_tag;
            if (js->inflight_is_compute) {
                st32(js->cmp_support.cpu, 0x00u, js->cmp_last_event_stamp);
                job->compute_generation = js->inflight_generation;
                job->compute_retired++;
            } else {
                st32(js->gfx_signals.cpu, 0x4000u + G18_QID_TA * 4u, js->gfx_last_event_stamp[0]);
                st32(js->gfx_signals.cpu, 0x4000u + G18_QID_3D * 4u, js->gfx_last_event_stamp[1]);
                job->generation = js->inflight_generation;
            }
            js->inflight_generation = 0u;
            job->inflight_generation = 0u;
            job->inflight_phase = AGXW_G17_JOB_PHASE_NONE;
            return AGXW_G17_JOB_SERVICE_RETIRED;
        }
        job->faulted = 1;
        agxw_g18_boot_fault(job->boot, AGXW_G17_BOOT_ERR_REPORT, rw.epoch);
        return AGXW_G17_JOB_ERR_FIRMWARE;
    }
    if (prc != 0) {
        job->faulted = 1;
        agxw_g18_boot_fault(job->boot, prc, 0u);
        return AGXW_G17_JOB_ERR_FIRMWARE;
    }

    barrier(job);
    if (js->inflight_is_compute) {
        uint32_t expected = js->inflight_generation << 8;
        if (ld32(js->cmp_support.cpu, 0x00u) == expected &&
            ld32(js->cmp_graph.cpu, 0x100u) == js->cmp_inner_head &&
            ld32(js->cmp_graph.cpu, 0x130u) == js->cmp_inner_head) {
            js->cmp_timestamps[0] = ld64(js->cmp_support.cpu, 0x80u);
            js->cmp_timestamps[1] = ld64(js->cmp_support.cpu, 0xc0u);
            if (tag)
                *tag = js->inflight_tag;
            job->compute_generation = js->inflight_generation;
            job->compute_retired++;
            js->inflight_generation = 0u;
            job->inflight_generation = 0u;
            job->inflight_phase = AGXW_G17_JOB_PHASE_NONE;
            return AGXW_G17_JOB_SERVICE_RETIRED;
        }
    } else {
        uint32_t expected = js->inflight_generation << 8;
        uint32_t ta_st = ld32(js->gfx_signals.cpu, 0x4000u + G18_QID_TA * 4u);
        uint32_t fr_st = ld32(js->gfx_signals.cpu, 0x4000u + G18_QID_3D * 4u);
        if (ta_st == expected && fr_st == expected &&
            ld32(js->gfx_graph.cpu, QG_PTR_0) == js->gfx_inner_head &&
            ld32(js->gfx_graph.cpu, QG_PTR_1) == js->gfx_inner_head) {
            js->gfx_timestamps[0] = ld64(js->gfx_signals.cpu, 0xc000u);
            js->gfx_timestamps[1] = ld64(js->gfx_signals.cpu, 0xc008u);
            js->gfx_timestamps[2] = ld64(js->gfx_signals.cpu, 0xc010u);
            js->gfx_timestamps[3] = ld64(js->gfx_signals.cpu, 0xc018u);
            if (tag)
                *tag = js->inflight_tag;
            job->generation = js->inflight_generation;
            js->inflight_generation = 0u;
            job->inflight_generation = 0u;
            job->inflight_phase = AGXW_G17_JOB_PHASE_NONE;
            return AGXW_G17_JOB_SERVICE_RETIRED;
        }
    }
    return AGXW_G17_JOB_SERVICE_PENDING;
}

int agxw_g18_job_retirement_proven(struct agxw_g17_job *job)
{
    struct agxw_g18_job_state *js = g18_js(job);
    return js != NULL && js->inflight_generation == 0u;
}

int agxw_g18_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{
    struct agxw_g18_job_state *js = g18_js(job);
    return js != NULL && job->generation >= generation;
}

int agxw_g18_job_compute_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{
    struct agxw_g18_job_state *js = g18_js(job);
    return js != NULL && job->compute_generation >= generation;
}

int agxw_g18_job_can_pipeline(const struct agxw_g17_job *job, const void *command, size_t bytes)
{
    (void)job;
    (void)command;
    (void)bytes;
    return 0; /* G18G serializes one render/compute pass at a time like Linux g18/boot/session.rs */
}

int agxw_g18_job_can_pipeline_compute(const struct agxw_g17_job *job)
{
    (void)job;
    return 0;
}

int agxw_g18_job_can_pipeline_compute_cmd(const struct agxw_g17_job *job, const void *payload,
                                          size_t bytes)
{
    (void)job;
    (void)payload;
    (void)bytes;
    return 0;
}

int agxw_g18_job_needs_settle(const struct agxw_g17_job *job)
{
    const struct agxw_g18_job_state *js = g18_js_const(job);
    return js != NULL && js->inflight_generation != 0u;
}

int agxw_g18_job_tail_needs_settle(const struct agxw_g17_job *job)
{
    return agxw_g18_job_needs_settle(job);
}

int agxw_g18_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                 uint64_t *ta_start, uint64_t *ta_end,
                                 uint64_t *frag_start, uint64_t *frag_end)
{
    const struct agxw_g18_job_state *js = g18_js_const(job);
    (void)generation;
    if (js == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    if (ta_start)
        *ta_start = js->gfx_timestamps[0];
    if (ta_end)
        *ta_end = js->gfx_timestamps[1];
    if (frag_start)
        *frag_start = js->gfx_timestamps[2];
    if (frag_end)
        *frag_end = js->gfx_timestamps[3];
    return 0;
}

int agxw_g18_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                         uint64_t *start_out, uint64_t *end_out)
{
    const struct agxw_g18_job_state *js = g18_js_const(job);
    (void)generation;
    if (js == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    if (start_out)
        *start_out = js->cmp_timestamps[0];
    if (end_out)
        *end_out = js->cmp_timestamps[1];
    return 0;
}

int agxw_g18_job_handoff_ready(struct agxw_g17_job *job)
{
    struct agxw_g18_job_state *js = g18_js(job);
    return js != NULL && !job->faulted && js->inflight_generation == 0u;
}

uint32_t agxw_g18_job_collect_objects(struct agxw_g17_job *job,
                                      const struct agxw_g17_job_object **out, uint32_t capacity)
{
    struct agxw_g18_job_state *js = g18_js(job);
    uint32_t n;
    if (js == NULL || out == NULL)
        return 0u;
    n = js->user_obj_count < capacity ? js->user_obj_count : capacity;
    for (uint32_t i = 0; i < n; i++)
        out[i] = &js->user_objs[i];
    return n;
}

int agxw_g18_job_scrub(struct agxw_g17_job *job)
{
    struct agxw_g18_job_state *js = g18_js(job);
    uint64_t bytes = 0;
    if (js == NULL || js->inflight_generation != 0u)
        return AGXW_G17_JOB_ERR_BUSY;
    for (uint32_t i = 0; i < RENDER_UMA_BLOCKS; i++) {
        memset(js->uma_blocks[i].cpu, 0, RENDER_UMA_BLOCK_BYTES);
        bytes += RENDER_UMA_BLOCK_BYTES;
    }
    for (uint32_t c = 0; c < js->pb_chunk_count; c++) {
        uint64_t sz = (uint64_t)js->pb_chunks[c].blocks * AGXW_G18_PB_BLOCK_BYTES;
        memset(js->pb_chunks[c].mem.cpu, 0, (size_t)sz);
        bytes += sz;
    }
    memset(js->pb_scene_scratch.cpu, 0, PAGE_BYTES);
    memset(js->pb_discard.cpu, 0, 0x8000u);
    bytes += PAGE_BYTES + 0x8000u;
    if (js->compute_ready) {
        for (uint32_t i = 0; i < COMPUTE_UMA_BLOCKS_DEFAULT; i++) {
            memset(js->cmp_uma_blocks[i].cpu, 0, COMPUTE_UMA_BLOCK_BYTES);
            bytes += COMPUTE_UMA_BLOCK_BYTES;
        }
    }
    barrier(job);
    job->scrubbed = 1u;
    job->scrubs++;
    job->scrub_bytes = bytes;
    return 0;
}

int agxw_g18_job_rebind_ex(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                           uint32_t flags)
{
    struct agxw_g18_job_state *js = g18_js(job);
    int rc;
    (void)flags;
    if (js == NULL || vm == NULL || vm->mapper == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (js->inflight_generation != 0u)
        return AGXW_G17_JOB_ERR_BUSY;
    job->vm = vm->mapper;
    job->context = vm->context;
    job->vm_ttb[0] = vm->ttb0;
    job->vm_ttb[1] = vm->ttb1;
    job->boot->job_contexts |= UINT64_C(1) << vm->context;
    rc = map_into_client_vm(job, js, vm->mapper);
    if (rc == 0) {
        job->handoffs++;
        job->scrubbed = 0u;
    }
    return rc;
}

int agxw_g18_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm)
{
    return agxw_g18_job_rebind_ex(job, vm, 0u);
}

int agxw_g18_job_ta_split_ready_at(const struct agxw_g17_job *job, uint32_t expected_outer_head)
{
    (void)job;
    (void)expected_outer_head;
    return 1;
}

void agxw_g18_job_stall_progress(struct agxw_g17_job *job, int snapshot_trace,
                                 struct agxw_g17_stall_progress *out)
{
    struct agxw_g18_job_state *js = g18_js(job);
    uint32_t cl2[3] = {0u, 0u, 0u};
    (void)snapshot_trace;
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (js == NULL)
        return;
    (void)agxw_g18_boot_cl2_counters(job->boot, cl2);
    out->generation = js->inflight_generation ? js->inflight_generation : js->gfx_generation;
    out->faulted = job->faulted;
    out->polls = js->inflight_polls;
    out->outer[0] = cl2[0];
    out->outer[1] = cl2[1];
    out->outer[2] = cl2[2];
    out->inner[0] = ld32(js->gfx_graph.cpu, QG_PTR_0);
    out->inner[1] = ld32(js->gfx_graph.cpu, QG_PTR_0 + 0x30u);
    out->inner[2] = ld32(js->gfx_graph.cpu, QG_PTR_0 + 0x40u);
    out->inner[3] = ld32(js->gfx_graph.cpu, QG_PTR_1);
    out->inner[4] = ld32(js->gfx_graph.cpu, QG_PTR_1 + 0x30u);
    out->inner[5] = ld32(js->gfx_graph.cpu, QG_PTR_1 + 0x40u);
    out->inner_head = js->gfx_inner_head;
    out->ta_stamp = ld32(js->gfx_signals.cpu, 0x4000u + G18_QID_TA * 4u);
    out->fragment_stamp = ld32(js->gfx_signals.cpu, 0x4000u + G18_QID_3D * 4u);
    out->expected_stamp = out->generation << 8;
    out->signalled = job->boot->signalled[0];
}
