/* SPDX-License-Identifier: MIT */
/*
 * T6040 (M4 Pro, G16S) and T6041 (M4 Max, G16C) 26B123 single-ASC HAL200 DUAL
 * kick render & compute job engine.
 *
 * Clean-room C11 port of public aurora-silicon/linux
 * drivers/gpu/drm/asahi/g17/fw/{queue.rs,kick.rs,render.rs,compute.rs,
 * buffer.rs,context.rs,channels.rs,variant.rs,mod.rs}
 * (GPL-2.0-only OR MIT, MIT option used).
 */
#include "agxw_g16x_job.h"
#include "agxw_g16x_boot.h"

#include <string.h>

#define PAGE_BYTES UINT64_C(0x4000)
#define USER_BASE UINT64_C(0x1000000000)

/* Native-AGX3 driver VA split matching AGXW_PROFILE_T6040 / T6041:
 *   Compact window: [0x10_0200_0000, 0x10_8000_0000)
 *   Aux window:     [0x70_0000_0000, 0x71_0000_0000) */
#define VA_PB_SCENE_SCRATCH UINT64_C(0x1002000000)
#define VA_PB_DISCARD UINT64_C(0x1002010000)
#define VA_PB_PAGE_LIST_LOW UINT64_C(0x1002020000)
#define VA_TA_STATUS_LOW UINT64_C(0x1002040000)
#define VA_FRAG_STATUS_LOW UINT64_C(0x1002048000)
#define VA_PB_BLOCKS_BASE UINT64_C(0x1002100000)
#define PB_BLOCK_BYTES UINT64_C(0x20000)
#define PB_BLOCK_STRIDE UINT64_C(0x28000)
#define PB_INITIAL_BLOCKS 32u

#define VA_TARGET_TILEMAP UINT64_C(0x1050000000)
#define VA_TARGET_TILEMAP_BYTES UINT64_C(0x80000)
#define VA_TARGET_TPC UINT64_C(0x1050400000)
#define VA_TARGET_TPC_BYTES UINT64_C(0x40000)
#define VA_TARGET_DEFLAKE UINT64_C(0x1050800000)
#define VA_TARGET_DEFLAKE_BYTES UINT64_C(0x4000)
#define VA_TARGET_AUX_FB UINT64_C(0x1050900000)
#define VA_TARGET_AUX_FB_BYTES UINT64_C(0x10000)

#define VA_KICK_RING_LOW_0 UINT64_C(0x7004000000)
#define VA_KICK_RING_STRIDE UINT64_C(0x28000)
#define KICK_RING_BYTES UINT64_C(0x20000)
#define VA_TA_DESC_LOW UINT64_C(0x7004100000)
#define VA_FRAG_DESC_LOW UINT64_C(0x7004110000)
#define VA_CMP_DESC_LOW UINT64_C(0x7004120000)
#define VA_CMP_PREEMPT_LOW UINT64_C(0x7004130000)
#define VA_CMP_PREEMPT_BYTES UINT64_C(0x10000)
#define VA_CMP_OPERAND_LOW UINT64_C(0x7004150000)
#define VA_CMP_USAGE_LOW UINT64_C(0x7004200000)
#define VA_TIMESTAMPS_LOW UINT64_C(0x7004210000)

#define VA_USC_PAGE_LIST_LOW UINT64_C(0x7004300000)
#define VA_USC_RUN_LIST_LOW UINT64_C(0x7004508000)
#define VA_USC_BLOCKS_BASE UINT64_C(0x7004520000)
#define USC_BLOCK_BYTES UINT64_C(0x100000)
#define USC_BLOCK_STRIDE UINT64_C(0x108000)
#define USC_RENDER_BLOCKS 4u

/* HAL200 DUAL queue parameters (V26B123: qid_floor = 0, producer at PointerBlock + 0x50). */
#define G16X_QID_TA 0u
#define G16X_QID_3D 1u
#define G16X_QID_CMP 2u
#define G16X_PRIORITY 2u
#define G16X_POLICY 2u
#define G16X_ITEM_RING_ENTRIES 0x500u
#define G16X_PTR_DONE_OFF 0x00u
#define G16X_PTR_UNK30_OFF 0x30u
#define G16X_PTR_PRODUCER_OFF 0x50u
#define G16X_PTR_ENTRIES_OFF 0x60u

/* Command tags (g17/fw/queue.rs::CommandTag). */
#define CMD_TAG_TILING 0u
#define CMD_TAG_FRAGMENT 1u
#define CMD_TAG_COMPUTE 3u
#define CMD_TAG_INIT_BM 5u
#define CMD_TAG_KICK_ANNOUNCE 0x0eu
#define CMD_TAG_QUEUE_CONFIG 0x0fu
#define CMD_TAG_KICK_PREDECESSOR 0x10u

/* Shared hardware constants (g17/fw/mod.rs, render.rs, compute.rs). */
#define UNK_0A599 UINT64_C(0x0000006000400020)
#define UNK_0A599_25F84 UINT64_C(0x0000013200400020)
#define UNK_0D411 UINT64_C(0x0000000200000001)
#define UNK_101D9 UINT64_C(0x1c)
#define UNK_1A0E9 UINT64_C(8)
#define UNK_10791 UINT64_C(0xff0000)
#define UNK_1C8F8 UINT64_C(0x8860)
#define UNK_1A440 UINT64_C(0x0000000154024201)
#define UNK_1A440_FINAL UINT64_C(0x0000000154024209)
#define UNK_1A458 (UINT64_C(0x10c00000) | UNK_1C8F8)
#define TILE_STATE_BASE_25G83 (UINT64_C(0x36011) | (UINT64_C(1) << 37))

#define G16X_REG_ARRAY_SIZE 0x720u
#define G16X_KICK_STRIDE 0x200u
#define G16X_MAX_TRACKED_OBJS 96u

/* Per-queue kernel control block layout inside a 0x8000-byte allocation:
 *   +0x0000: QueueRecord (0xc0)
 *   +0x0100: PointerBlock (0x80)
 *   +0x0200: JobListHead (0x10)
 *   +0x0300: QueueConfig (0xc0)
 *   +0x0400: InitBufferManager (0x18)
 *   +0x0500: KickAnnounce (0x18)
 *   +0x0600: KickPredecessor (0x12)
 *   +0x1000: ItemRing (0x500 * 8 = 0x2800 bytes) */
#define QBLK_SIZE 0x4000u
#define QBLK_RECORD 0x0000u
#define QBLK_POINTERS 0x0100u
#define QBLK_JOBLIST 0x0200u
#define QBLK_CONFIG 0x0300u
#define QBLK_INIT_BM 0x0400u
#define QBLK_ANNOUNCE 0x0500u
#define QBLK_PREDECESSOR 0x0600u
#define QBLK_ITEMS 0x1000u

struct g16x_reg_write {
    uint32_t reg;
    uint64_t val;
};

struct g16x_queue_hw {
    struct agxw_g17_job_memory blk;
    struct agxw_g17_job_memory kick_ring;
    uint64_t blk_fw_va;
    uint64_t kick_ring_fw_va;
    uint64_t kick_ring_low_va;
    uint8_t qid;
    uint8_t registered;
    uint8_t installed;
    uint8_t reserved;
    uint32_t item_producer;
    uint64_t kick_ts;
    uint32_t kick_count;
};

struct agxw_g16x_job_state {
    struct agxw_g17_job_memory self_mem;

    /* Hardware queues: 0=TA, 1=3D, 2=Compute. */
    struct g16x_queue_hw q[3];
    struct agxw_g17_job_memory scheduler; /* 0x4000 Scheduler page */
    uint64_t scheduler_fw_va;

    /* Work descriptors (dual-mapped FW high + client low). */
    struct agxw_g17_job_memory ta_desc;
    struct agxw_g17_job_memory frag_desc;
    struct agxw_g17_job_memory cmp_desc;
    uint64_t ta_desc_fw_va;
    uint64_t frag_desc_fw_va;
    uint64_t cmp_desc_fw_va;

    /* Status, timestamps, and parameter buffer. */
    struct agxw_g17_job_memory ta_status;
    struct agxw_g17_job_memory frag_status;
    struct agxw_g17_job_memory timestamps;
    struct agxw_g17_job_memory pb_graph; /* 0x48000 (buffer.rs::Graph) */
    struct agxw_g17_job_memory pb_scene_scratch;
    struct agxw_g17_job_memory pb_discard;
    struct agxw_g17_job_memory pb_blocks[PB_INITIAL_BLOCKS];
    uint64_t ta_status_fw_va;
    uint64_t frag_status_fw_va;
    uint64_t timestamps_fw_va;
    uint64_t pb_graph_fw_va;

    /* USC free list & blocks. */
    struct agxw_g17_job_memory usc_ctrl;
    struct agxw_g17_job_memory usc_state;
    struct agxw_g17_job_memory usc_page_list;
    struct agxw_g17_job_memory usc_run_list;
    struct agxw_g17_job_memory usc_blocks[USC_RENDER_BLOCKS];
    uint64_t usc_ctrl_fw_va;
    uint64_t usc_state_fw_va;

    /* Render target buffers. */
    struct agxw_g17_job_memory target_tilemap;
    struct agxw_g17_job_memory target_tpc;
    struct agxw_g17_job_memory target_deflake;
    struct agxw_g17_job_memory target_aux_fb;

    /* Compute buffers. */
    uint8_t compute_ready;
    struct agxw_g17_job_memory cmp_preempt;
    struct agxw_g17_job_memory cmp_operand;
    struct agxw_g17_job_memory cmp_usage;
    uint64_t cmp_usage_fw_va;
    uint64_t cmp_operand_bytes;

    /* Runtime state. */
    uint32_t context_id;
    uint8_t context_gen;
    uint32_t gfx_generation;
    uint32_t cmp_generation;
    uint32_t next_obj_id;
    uint32_t last_ta_obj_id;
    uint32_t last_frag_obj_id;
    uint8_t inflight_is_compute;
    uint32_t inflight_generation;
    uint64_t inflight_tag;
    uint32_t inflight_polls;
    uint64_t gfx_timestamps[4];
    uint64_t cmp_timestamps[2];

    /* Active user VM & tracked objects. */
    struct agxw_kernel_uat_mapper *mapped_vm;
    struct agxw_g17_job_object user_objs[G16X_MAX_TRACKED_OBJS];
    uint32_t user_obj_count;

    /* Heap-resident scratch so kernel stack frames stay < 1.5 KiB. */
    struct agxw_g17_render_command parsed_render;
    struct agxw_g17_compute_command parsed_compute;
    struct g16x_reg_write reg_scratch[96];
    struct g16x_reg_write partial_scratch[24];
};

/* ---------------- Strict-Alignment Safe Helpers ---------------- */

static void put16_le(uint8_t *p, size_t off, uint16_t v)
{
    p[off + 0] = (uint8_t)(v & 0xffu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put32_le(uint8_t *p, size_t off, uint32_t v)
{
    p[off + 0] = (uint8_t)(v & 0xffu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xffu);
    p[off + 2] = (uint8_t)((v >> 16) & 0xffu);
    p[off + 3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put64_le(uint8_t *p, size_t off, uint64_t v)
{
    put32_le(p, off, (uint32_t)(v & UINT32_MAX));
    put32_le(p, off + 4u, (uint32_t)(v >> 32));
}

static uint32_t ld32_a(const uint8_t *p, size_t off)
{
    return *(const volatile uint32_t *)(p + off);
}

static uint64_t ld64_a(const uint8_t *p, size_t off)
{
    return *(const volatile uint64_t *)(p + off);
}

static void st32_a(uint8_t *p, size_t off, uint32_t v)
{
    *(volatile uint32_t *)(p + off) = v;
}

static struct agxw_g16x_job_state *g16x_js(struct agxw_g17_job *job)
{
    return (job != NULL && job->boot != NULL && job->boot->config.is_g16x != 0u)
               ? (struct agxw_g16x_job_state *)job->g16x
               : NULL;
}

static const struct agxw_g16x_job_state *g16x_js_const(const struct agxw_g17_job *job)
{
    return (job != NULL && job->boot != NULL && job->boot->config.is_g16x != 0u)
               ? (const struct agxw_g16x_job_state *)job->g16x
               : NULL;
}

static void barrier(struct agxw_g17_job *job)
{
    if (job->boot->ops.barrier)
        job->boot->ops.barrier(job->boot->ops.context);
}

static void clean_poc(struct agxw_g17_job *job, const void *ptr, size_t len)
{
    if (job->boot->ops.clean_poc && ptr != NULL && len != 0u)
        job->boot->ops.clean_poc(job->boot->ops.context, ptr, len);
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
    return (struct ntasi_agx_uat_prot){1, 1, 1, 0, 2, 0, 0};
}

static struct ntasi_agx_uat_prot prot_user_rw(void)
{
    return (struct ntasi_agx_uat_prot){1, 2, 1, 0, 2, 0, 1};
}

static int map_range(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper, uint64_t va,
                     uint64_t phys, uint64_t bytes, const struct ntasi_agx_uat_prot *prot)
{
    uint64_t pages = (bytes + PAGE_BYTES - 1u) / PAGE_BYTES;
    uint64_t done = 0u;
    uint64_t chunk_phys[64];
    while (done < pages) {
        uint32_t n = (pages - done > 64u) ? 64u : (uint32_t)(pages - done);
        if (n > AGXW_G17_JOB_JOURNAL)
            n = AGXW_G17_JOB_JOURNAL;
        for (uint32_t i = 0u; i < n; i++)
            chunk_phys[i] = phys + (done + (uint64_t)i) * PAGE_BYTES;
        if (agxw_kernel_uat_map_pages(mapper, va + done * PAGE_BYTES, chunk_phys, n, prot,
                                      job->journal, AGXW_G17_JOB_JOURNAL) != 0)
            return AGXW_G17_JOB_ERR_MAPPING;
        done += n;
    }
    return 0;
}

static int map_user_obj(struct agxw_g17_job *job, struct agxw_g16x_job_state *js, uint64_t va,
                        const struct agxw_g17_job_memory *mem)
{
    struct ntasi_agx_uat_prot prot = prot_user_rw();
    if (js->user_obj_count >= G16X_MAX_TRACKED_OBJS)
        return AGXW_G17_JOB_ERR_MAPPING;
    if (js->mapped_vm != NULL) {
        int rc = map_range(job, js->mapped_vm, va, mem->physical, mem->bytes, &prot);
        if (rc != 0)
            return rc;
    }
    struct agxw_g17_job_object *o = &js->user_objs[js->user_obj_count++];
    memset(o, 0, sizeof(*o));
    o->va = va;
    o->bytes = mem->bytes;
    o->mapped = (js->mapped_vm != NULL) ? 1u : 0u;
    o->memory = *mem;
    return 0;
}

static int map_fw_obj(struct agxw_g17_job *job, const struct agxw_g17_job_memory *mem,
                      uint64_t *fw_va_out)
{
    struct ntasi_agx_uat_prot prot = prot_fw_rw();
    uint64_t va = 0u;
    int rc = agxw_g16x_boot_alloc_high(job->boot, mem->bytes, &va);
    if (rc != 0)
        return AGXW_G17_JOB_ERR_MAPPING;
    rc = map_range(job, &job->boot->mapper, va, mem->physical, mem->bytes, &prot);
    if (rc != 0)
        return rc;
    *fw_va_out = va;
    return 0;
}

/* ---------------- RegisterArray & KickEntry Builders ---------------- */

static void write_reg_array(uint8_t *dst, uint64_t self_va, const struct g16x_reg_write *writes,
                            uint32_t count)
{
    memset(dst, 0, G16X_REG_ARRAY_SIZE);
    for (uint32_t i = 0u; i < count; i++) {
        put32_le(dst, (size_t)i * 12u + 0u, writes[i].reg);
        put64_le(dst, (size_t)i * 12u + 4u, writes[i].val);
    }
    put64_le(dst, 0x700u, self_va);
    put32_le(dst, 0x708u, ((count * 12u) << 16) | count);
}

static uint64_t reg_binding_word(uint64_t array_va, uint8_t checkpoint)
{
    return (array_va >> 5) | ((uint64_t)checkpoint << 43);
}

static void write_kick_entry(uint8_t *slot, uint8_t qid, uint64_t ts, uint64_t parent_ts,
                             uint8_t barrier_qid, uint64_t barrier_ts, int has_barrier,
                             uint64_t desc_fw_va, uint64_t queue_fw_va, uint8_t qos_class,
                             const uint64_t event_mask[4], const uint64_t reg_bindings[4])
{
    memset(slot, 0, G16X_KICK_STRIDE);
    uint64_t header = (ts << 2) | ((uint64_t)qid << 42) | ((uint64_t)G16X_PRIORITY << 59);
    put64_le(slot, 0x00u, header);
    put64_le(slot, 0x10u, desc_fw_va);
    put64_le(slot, 0x18u, queue_fw_va);

    uint32_t dep_count = has_barrier ? 2u : 1u;
    uint32_t dep_mask = (1u << dep_count) - 1u;
    uint64_t dep_ctrl = (uint64_t)dep_mask | ((uint64_t)qos_class << 40) |
                        (UINT64_C(0xffff) << 48);
    put64_le(slot, 0x20u, dep_ctrl);

    uint32_t idx = 0u;
    if (has_barrier) {
        put64_le(slot, 0x28u + (size_t)idx * 8u, barrier_ts | ((uint64_t)barrier_qid << 40));
        idx++;
    }
    put64_le(slot, 0x28u + (size_t)idx * 8u, parent_ts | ((uint64_t)qid << 40));

    for (size_t i = 0u; i < 4u; i++) {
        put64_le(slot, 0x128u + i * 8u, event_mask[i]);
        put64_le(slot, 0x150u + i * 8u, reg_bindings[i]);
    }
    put64_le(slot, 0x178u, UINT64_C(0x003fffffffffffff));
}

static void write_queue_config(uint8_t *dst, const struct g16x_queue_hw *qh, uint32_t dm,
                               uint16_t ctx_id, int install, uint64_t fl_va, uint64_t sched_va,
                               int is_tiling, uint64_t pb_va, uint8_t frag_qid)
{
    memset(dst, 0, 0xc0u);
    put32_le(dst, 0x00u, CMD_TAG_QUEUE_CONFIG);
    put64_le(dst, 0x08u, qh->kick_ring_low_va);
    put64_le(dst, 0x10u, qh->kick_ring_fw_va);
    put16_le(dst, 0x18u, qh->qid);
    put16_le(dst, 0x1au, install ? 1u : 0u);
    put16_le(dst, 0x1eu, G16X_PRIORITY);
    put16_le(dst, 0x22u, (uint16_t)dm);
    put16_le(dst, 0x32u, ctx_id);
    put64_le(dst, 0x36u, fl_va);
    put64_le(dst, 0x3eu, 1u); /* free_list_generation */
    put32_le(dst, 0x46u, 0u); /* free_list_slot */
    put64_le(dst, 0x4au, sched_va);
    put32_le(dst, 0x52u, install ? 1u : 0u); /* qos_update */
    put16_le(dst, 0x56u, 0u);                /* qos_slot */
    put32_le(dst, 0x5au, 1u);                /* owner_pid */
    put16_le(dst, 0x5eu, G16X_POLICY);
    put16_le(dst, 0x62u, install ? 1u : 0u); /* context_update */
    put16_le(dst, 0x66u, 1u);                /* UNK_66 */
    if (is_tiling) {
        put64_le(dst, 0x6eu, pb_va);
        put64_le(dst, 0x76u, 1u); /* pb_token */
        put32_le(dst, 0x7eu, 0u); /* pb_slot */
        put32_le(dst, 0x82u, frag_qid);
    } else {
        put64_le(dst, 0x6eu, 0u);
        put64_le(dst, 0x76u, UINT64_MAX);
        put32_le(dst, 0x7eu, UINT32_MAX);
        put32_le(dst, 0x82u, UINT32_MAX);
    }
}

static void write_init_bm(uint8_t *dst, uint32_t ctx_id, uint32_t pb_slot, uint64_t pb_va,
                          uint32_t stamp_val)
{
    memset(dst, 0, 0x18u);
    put32_le(dst, 0x00u, CMD_TAG_INIT_BM);
    put32_le(dst, 0x04u, ctx_id);
    put32_le(dst, 0x08u, pb_slot);
    put64_le(dst, 0x0cu, pb_va);
    put32_le(dst, 0x14u, stamp_val);
}

static void write_kick_announce(uint8_t *dst, uint8_t qid, uint32_t dm, uint64_t ts)
{
    memset(dst, 0, 0x18u);
    put32_le(dst, 0x00u, CMD_TAG_KICK_ANNOUNCE);
    put16_le(dst, 0x04u, qid);
    put16_le(dst, 0x06u, 1u);
    dst[0x08u] = G16X_PRIORITY;
    put64_le(dst, 0x09u, ts);
    put32_le(dst, 0x11u, dm);
}

static void write_kick_predecessor(uint8_t *dst, uint8_t qid, uint64_t prev_ts)
{
    memset(dst, 0, 0x12u);
    put32_le(dst, 0x00u, CMD_TAG_KICK_PREDECESSOR);
    put16_le(dst, 0x04u, qid);
    put64_le(dst, 0x06u, prev_ts);
    put32_le(dst, 0x0eu, 0xfeu);
}

static void append_item_ptr(struct g16x_queue_hw *qh, uint64_t cmd_fw_va)
{
    uint32_t slot = qh->item_producer % G16X_ITEM_RING_ENTRIES;
    put64_le(qh->blk.cpu, QBLK_ITEMS + (size_t)slot * 8u, cmd_fw_va);
    qh->item_producer = (qh->item_producer + 1u) % G16X_ITEM_RING_ENTRIES;
}

static void commit_queue_producer(struct agxw_g17_job *job, struct g16x_queue_hw *qh)
{
    clean_poc(job, qh->blk.cpu, QBLK_SIZE);
    barrier(job);
    /* V26B123 PointerLayout: producer lives at +0x50! */
    st32_a(qh->blk.cpu, QBLK_POINTERS + G16X_PTR_PRODUCER_OFF, qh->item_producer);
    clean_poc(job, qh->blk.cpu + QBLK_POINTERS, 0x80u);
    barrier(job);
}

/* ---------------- Render & Compute Descriptor Builders (MIT) ---------------- */

static uint32_t push_reg(struct g16x_reg_write *arr, uint32_t n, uint32_t reg, uint64_t val)
{
    arr[n].reg = reg;
    arr[n].val = val;
    return n + 1u;
}

static void build_render_descriptors(struct agxw_g17_job *job, struct agxw_g16x_job_state *js,
                                     const struct agxw_g17_render_command *cmd, uint64_t ta_ts,
                                     uint64_t frag_ts, uint32_t ordinal)
{
    const struct agxw_g16x_boot_state *st = agxw_g16x_state_const(job->boot);
    uint32_t width = cmd->width != 0u ? cmd->width : 64u;
    uint32_t height = cmd->height != 0u ? cmd->height : 64u;
    uint32_t layers = cmd->layers != 0u ? cmd->layers : 1u;
    uint32_t uw = cmd->utile_width != 0u ? cmd->utile_width : 32u;
    uint32_t uh = cmd->utile_height != 0u ? cmd->utile_height : 32u;
    uint32_t samples = cmd->samples != 0u ? cmd->samples : 1u;
    uint32_t samples_log2 = (samples >= 4u) ? 2u : ((samples >= 2u) ? 1u : 0u);
    uint32_t sample_size = cmd->sample_size != 0u ? cmd->sample_size : 4u;

    uint64_t tiles_x = ((uint64_t)width + 31u) / 32u;
    uint64_t tiles_y = ((uint64_t)height + 31u) / 32u;
    uint64_t utiles_x = 32u / uw;
    uint64_t utiles_y = 32u / uh;
    uint64_t utiles = utiles_x * utiles_y;
    uint64_t mtile_x = (((tiles_x + 3u) / 4u) + 3u) & ~UINT64_C(3);
    uint64_t mtile_y = (((tiles_y + 3u) / 4u) + 3u) & ~UINT64_C(3);
    uint64_t macro_tiles = mtile_x * mtile_y;
    uint64_t region_size = (5u * macro_tiles * utiles + 3u) / 4u;
    uint64_t utile_slots = 2u * macro_tiles * utiles;
    uint64_t x_blocks = (3u * mtile_x) | ((2u * mtile_x) << 9) | (mtile_x << 18);
    uint64_t y_blocks = (3u * mtile_y) | ((2u * mtile_y) << 9) | (mtile_y << 18);
    uint64_t screen = ((tiles_y - 1u) << 12) | (tiles_x - 1u);
    uint64_t pixels = ((uint64_t)(width - 1u)) | ((uint64_t)(height - 1u) << 16);
    uint64_t macro_size = (mtile_y * utiles_y) | ((mtile_x * utiles_x) << 16);

    uint64_t utile_cfg = ((uint64_t)(uw / 16u) << 12) | ((uint64_t)(uh / 16u) << 14) | samples_log2;
    uint64_t tile_cfg = 0x280u | (layers > 1u ? 1u : 0u) |
                        ((cmd->flags & 0x2u) ? (UINT64_C(1) << 16) : 0u);
    uint64_t layer_mode = (UINT64_C(1) << 15) | (layers - 1u);
    if (layers > 1u)
        layer_mode |= (UINT64_C(1) << 14) | ((cmd->flags & 0x2u) ? (1u << 13) : (1u << 12));
    uint64_t tib_blocks = ((uint64_t)sample_size * uw * uh * (UINT64_C(1) << samples_log2) + 2047u) /
                          2048u;
    uint64_t aux_flags = 0xc000u | ((cmd->flags & 0x40000u) ? (UINT64_C(1) << 18) : 0u);

    uint64_t tilemap_off = VA_TARGET_TILEMAP - USER_BASE;
    uint64_t layermeta_off = (VA_TARGET_TILEMAP + 0x40000u) - USER_BASE;
    uint64_t heapmeta_off = ((VA_TARGET_TILEMAP + 0x60000u) - USER_BASE) | (UINT64_C(1) << 63);
    uint64_t tpc_off = VA_TARGET_TPC - USER_BASE;
    uint64_t gtp1_off = (VA_TARGET_TPC + 0x10000u) - USER_BASE;
    uint64_t gtp2_off = (VA_TARGET_TPC + 0x18000u) - USER_BASE;
    uint64_t gtp4_off = (VA_TARGET_TPC + 0x20000u) - USER_BASE;
    uint64_t gtp5_off = (VA_TARGET_TPC + 0x24000u) - USER_BASE;
    uint64_t gtp6_off = ((VA_TARGET_TPC + 0x28000u) - USER_BASE) & ~UINT64_C(127);
    uint64_t gtp7_off = (VA_TARGET_TPC + 0x2c000u) - USER_BASE;

    /* Deflake offsets: TWO_CLUSTERS {0xa0, 0x820} on T6040; FOUR_CLUSTERS {0x120, 0xda0} on T6041. */
    uint64_t df_sub0 = (st->num_clusters >= 4u) ? 0x120u : 0xa0u;
    uint64_t df_sub1 = (st->num_clusters >= 4u) ? 0xda0u : 0x820u;
    uint64_t deflake_0 = VA_TARGET_DEFLAKE - USER_BASE;
    uint64_t deflake_1 = (VA_TARGET_DEFLAKE + df_sub0) - USER_BASE;
    uint64_t deflake_2 = (VA_TARGET_DEFLAKE + df_sub1) - USER_BASE;
    uint64_t vdm_off = (cmd->vdm_base >= USER_BASE) ? (cmd->vdm_base - USER_BASE) : 0u;
    uint64_t pm_scratch = VA_PB_SCENE_SCRATCH - USER_BASE;
    uint64_t pm_metric = ((AGXW_G16X_PM_METRICS_LOW_VA + UINT64_C(0x7000000000)) &
                          UINT64_C(0x7ffffffffe)) |
                         1u;

    uint32_t stamp_val = (ordinal + 1u) << 8;
    uint8_t pass_seq = (uint8_t)((ordinal + 1u) & 0xffu);
    uint32_t ta_cur = ++js->next_obj_id;
    uint32_t frag_cur = ++js->next_obj_id;
    uint64_t ta_ids = ((uint64_t)js->last_ta_obj_id << 32) | ta_cur;
    uint64_t frag_ids = ((uint64_t)js->last_frag_obj_id << 32) | frag_cur;
    uint64_t work_key = ((uint64_t)js->context_id << 8) | 1u;

    /* V25G83 tiler segment control (render.rs:754-768). */
    uint64_t seg_ctrl = UINT64_C(0x200440);
    uint64_t seg_idx = 4u;
    uint64_t free_pages = 0x1cu + 0x10u * st->num_clusters;
    if (st->ta_mode_1 != 0u) {
        seg_ctrl = 1u;
        seg_idx = 0u;
        free_pages = 0x3cu;
    } else if (st->num_clusters >= 4u) {
        seg_ctrl = UINT64_C(0x280540);
        seg_idx = 4u;
    }

    /* ---- Build V25G83 TA Register Array (83 entries, render.rs::ta_registers_25g83) ---- */
    struct g16x_reg_write *w = js->reg_scratch;
    uint32_t n = 0u;
    n = push_reg(w, n, 0x10141u, 0x200u);
    n = push_reg(w, n, 0x1c039u, tilemap_off);
    n = push_reg(w, n, 0x1c9c8u, tilemap_off);
    n = push_reg(w, n, 0x1c041u, gtp1_off);
    n = push_reg(w, n, 0x1c9d0u, gtp1_off);
    n = push_reg(w, n, 0x1c0a1u, tpc_off);
    n = push_reg(w, n, 0x1c031u, heapmeta_off);
    n = push_reg(w, n, 0x1c9c0u, heapmeta_off);
    n = push_reg(w, n, 0x1c051u, UINT64_C(0x003a0012006b0003));
    n = push_reg(w, n, 0x1c061u, 1u);
    n = push_reg(w, n, 0x10149u, utile_cfg);
    n = push_reg(w, n, 0x10139u, cmd->multisample_control);
    n = push_reg(w, n, 0x10111u, deflake_2);
    n = push_reg(w, n, 0x1c9b0u, deflake_2);
    n = push_reg(w, n, 0x10119u, deflake_1);
    n = push_reg(w, n, 0x1c9b8u, deflake_1);
    n = push_reg(w, n, 0x1c958u, 1u);
    n = push_reg(w, n, 0x1c950u, deflake_0 | (UINT64_C(1) << 50));
    n = push_reg(w, n, 0x1c930u, 0u);
    n = push_reg(w, n, 0x1c880u, vdm_off);
    n = push_reg(w, n, 0x1c948u, gtp4_off);
    n = push_reg(w, n, 0x1c888u, gtp5_off);
    n = push_reg(w, n, 0x1c890u, seg_ctrl);
    n = push_reg(w, n, 0x1c918u, seg_idx);
    n = push_reg(w, n, 0x1c079u, layermeta_off);
    n = push_reg(w, n, 0x1c9d8u, layermeta_off);
    n = push_reg(w, n, 0x1c089u, gtp2_off);
    n = push_reg(w, n, 0x1c9e0u, gtp2_off);
    n = push_reg(w, n, 0x16c41u, gtp6_off);
    n = push_reg(w, n, 0x1ca40u, gtp6_off);
    n = push_reg(w, n, 0x1c9a8u, free_pages);
    n = push_reg(w, n, 0x1c920u, gtp7_off);
    n = push_reg(w, n, 0x10151u, 0u);
    n = push_reg(w, n, 0x1c199u, 0u);
    n = push_reg(w, n, 0x1c1a1u, 0u);
    n = push_reg(w, n, 0x1c1a9u, 0u);
    n = push_reg(w, n, 0x1c1b1u, 0u);
    n = push_reg(w, n, 0x1c1b9u, 0u);
    n = push_reg(w, n, 0x1c8f8u, UNK_1C8F8);
    n = push_reg(w, n, 0x1c0b1u, region_size);
    n = push_reg(w, n, 0x1c850u, region_size);
    n = push_reg(w, n, 0x10131u, 0x88u);
    n = push_reg(w, n, 0x10121u, cmd->ppp_control);
    n = push_reg(w, n, 0x10129u, pixels);
    n = push_reg(w, n, 0x101b9u, screen);
    n = push_reg(w, n, 0x1c069u, x_blocks);
    n = push_reg(w, n, 0x1c071u, y_blocks);
    n = push_reg(w, n, 0x1c081u, macro_tiles);
    n = push_reg(w, n, 0x1c0a9u, utile_slots);
    n = push_reg(w, n, 0x10171u, 0x100u);
    n = push_reg(w, n, 0x10169u, layer_mode);
    n = push_reg(w, n, 0x0a309u, 0u);
    n = push_reg(w, n, 0x1c8e0u, UINT64_MAX);
    n = push_reg(w, n, 0x1c8e8u, UINT64_MAX);
    n = push_reg(w, n, 0x1c898u, 0u);
    n = push_reg(w, n, 0x101e1u, UNK_101D9);
    n = push_reg(w, n, 0x1c9e8u, layer_mode & 0x47ffu);
    n = push_reg(w, n, 0x1a099u, 0u);
    n = push_reg(w, n, 0x1a0a1u, 0u);
    n = push_reg(w, n, 0x1a069u, 0u);
    n = push_reg(w, n, 0x1a071u, 0u);
    n = push_reg(w, n, 0x1a0c9u, 0u);
    n = push_reg(w, n, 0x1a0d1u, 0u);
    n = push_reg(w, n, 0x101c9u, 0u);
    n = push_reg(w, n, 0x0d471u, 0u);
    n = push_reg(w, n, 0x1a0f1u, UNK_1A0E9);
    n = push_reg(w, n, 0x10799u, UNK_10791);
    n = push_reg(w, n, 0x1c830u, 0u); /* pb_slot */
    n = push_reg(w, n, 0x1ca30u, pm_scratch);
    n = push_reg(w, n, 0x16c39u, pm_scratch);
    n = push_reg(w, n, 0x1c910u, pm_metric);
    n = push_reg(w, n, 0x0a5a1u, UNK_0A599);
    n = push_reg(w, n, 0x0d419u, UNK_0D411);
    n = push_reg(w, n, 0x1ca10u, ta_ids);
    n = push_reg(w, n, 0x014a1u, ta_ids);
    n = push_reg(w, n, 0x0a349u, ta_ids);
    n = push_reg(w, n, 0x10209u, work_key);
    n = push_reg(w, n, 0x1c9f0u, work_key);
    n = push_reg(w, n, 0x14320u, work_key);
    n = push_reg(w, n, 0x14308u, 0u); /* index 79: free_list_slot */
    n = push_reg(w, n, 0x14318u, VA_TA_STATUS_LOW | 1u);
    n = push_reg(w, n, 0x1c880u, deflake_2);
    n = push_reg(w, n, 0x1c898u, 1u);

    /* Write TaDescriptor (0x9c0 bytes, render.rs:1132). */
    uint8_t *ta = js->ta_desc.cpu;
    memset(ta, 0, 0x9c0u);
    put32_le(ta, 0x00u, CMD_TAG_TILING);
    put64_le(ta, 0x04u, (uint64_t)ordinal * 2u + 1u);
    put32_le(ta, 0x0cu, js->context_id);
    put64_le(ta, 0x10u, js->pb_graph_fw_va + 0x28000u);
    put32_le(ta, 0x18u, 0u); /* pb_slot */
    put64_le(ta, 0x20u, js->pb_graph_fw_va);
    put64_le(ta, 0x28u, js->pb_graph_fw_va + 0x38080u);
    put64_le(ta, 0x30u, js->pb_graph_fw_va + 0x3a800u);
    put16_le(ta, 0x38u, 81u);
    put16_le(ta, 0x3au, 83u);
    put16_le(ta, 0x3cu, 83u);
    put32_le(ta, 0x48u, ordinal + ordinal / 2u);
    write_reg_array(ta + 0x60u, VA_TA_DESC_LOW + 0x60u, w, n);
    put64_le(ta, 0x780u, VA_TARGET_TPC);
    put64_le(ta, 0x788u, VA_TARGET_TPC_BYTES);
    put32_le(ta, 0x79cu, G16X_QID_3D);
    put32_le(ta, 0x7a0u, stamp_val);
    put32_le(ta, 0x7a4u, 0u); /* fragment_busy = 0 on V25G83/V26B123 */
    put64_le(ta, 0x7a8u, frag_ts);
    ta[0x7b0u] = pass_seq;
    ta[0x7b1u] = pass_seq;
    put32_le(ta, 0x7d6u, (uint32_t)deflake_2);
    put32_le(ta, 0x86eu, js->last_ta_obj_id);
    put32_le(ta, 0x876u, UINT32_MAX);
    put64_le(ta, 0x87au, cmd->sampler_heap);
    put32_le(ta, 0x882u, cmd->sampler_count);
    put32_le(ta, 0x886u, cmd->sampler_count != 0u ? cmd->sampler_count + 1u : 0u);
    put64_le(ta, 0x8a6u, st->stamps_va[0] + G16X_QID_TA * 4u);
    put64_le(ta, 0x8aeu, st->stamps_va[1] + G16X_QID_TA * 4u);
    put32_le(ta, 0x8b6u, stamp_val);
    put32_le(ta, 0x8bau, G16X_QID_TA);
    put32_le(ta, 0x8c2u, 1u); /* ta_notify */
    put64_le(ta, 0x8c6u, ta_ts | ((uint64_t)pass_seq << 40));
    put64_le(ta, 0x8ceu, ta_cur);
    put32_le(ta, 0x8d6u, ordinal);
    put64_le(ta, 0x8feu, js->timestamps_fw_va);
    ta[0x932u] = 79u; /* TA_SLOT_INDEX_25G83 */
    put64_le(ta, 0x934u, js->usc_ctrl_fw_va);
    ta[0x93cu] = 1u;
    if (ordinal == 0u) {
        ta[0x93eu] = 0xd0u;
        ta[0x93fu] = 0x91u;
    }
    put64_le(ta, 0x945u, js->ta_status_fw_va);
    ta[0x94du] = js->context_gen;

    /* ---- Build V25G83 Fragment Register Array (91 entries, render.rs::fragment_registers_25g83) ---- */
    uint64_t tile_state = TILE_STATE_BASE_25G83 | ((utile_cfg & 0xf000u) << 28) |
                          ((tiles_x - 1u) << 44) | ((tiles_y - 1u) << 53) |
                          (layers > 1u ? (UINT64_C(1) << 32) : 0u);
    uint64_t usc_base = UINT64_C(0x10000000000);
    uint64_t bg_va = usc_base + (cmd->background.usc & ~7u);
    uint64_t eot_va = usc_base + (cmd->end_of_tile.usc & ~7u);
    uint64_t pbg_va = usc_base + (cmd->partial_background.usc & ~7u);
    uint64_t peot_va = usc_base + (cmd->partial_end_of_tile.usc & ~7u);

    n = 0u;
    n = push_reg(w, n, 0x01739u, 1u);
    n = push_reg(w, n, 0x10009u, utile_cfg);
    n = push_reg(w, n, 0x15379u, cmd->end_of_tile.resource_spec);
    n = push_reg(w, n, 0x15381u, eot_va);
    n = push_reg(w, n, 0x15369u, cmd->background.resource_spec);
    n = push_reg(w, n, 0x15371u, bg_va);
    n = push_reg(w, n, 0x15131u, cmd->merge_upper_x);
    n = push_reg(w, n, 0x15139u, cmd->merge_upper_y);
    n = push_reg(w, n, 0x100a1u, 0u);
    n = push_reg(w, n, 0x15069u, 0u);
    n = push_reg(w, n, 0x15071u, 0u);
    n = push_reg(w, n, 0x16058u, 0u);
    n = push_reg(w, n, 0x10019u, cmd->multisample_control);
    n = push_reg(w, n, 0x100b1u, macro_size);
    n = push_reg(w, n, 0x16030u, macro_size);
    n = push_reg(w, n, 0x100d9u, screen);
    n = push_reg(w, n, 0x0a301u, 0u);
    n = push_reg(w, n, 0x10791u, UNK_10791 | (UINT64_C(1) << 9));
    n = push_reg(w, n, 0x16098u, VA_TARGET_TILEMAP + 0x60000u);
    n = push_reg(w, n, 0x15109u, cmd->scissor_base);
    n = push_reg(w, n, 0x15101u, cmd->depth_bias_base);
    n = push_reg(w, n, 0x15021u, aux_flags);
    n = push_reg(w, n, 0x15211u, ((uint64_t)height << 32) | width);
    n = push_reg(w, n, 0x15049u, UINT64_C(0x100000));
    n = push_reg(w, n, 0x10051u, tib_blocks);
    n = push_reg(w, n, 0x15321u, cmd->depth_dimensions);
    n = push_reg(w, n, 0x15301u, cmd->depth_clear);
    n = push_reg(w, n, 0x15309u, cmd->stencil_clear | 0x300u);
    n = push_reg(w, n, 0x15311u, cmd->occlusion_query_base);
    n = push_reg(w, n, 0x15319u, cmd->zls_control);
    n = push_reg(w, n, 0x15349u, 0x04040404u);
    n = push_reg(w, n, 0x15351u, 0u);
    n = push_reg(w, n, 0x15329u, cmd->depth.base);
    n = push_reg(w, n, 0x15331u, cmd->depth.base);
    n = push_reg(w, n, 0x15339u, cmd->stencil.base);
    n = push_reg(w, n, 0x15341u, cmd->stencil.base);
    n = push_reg(w, n, 0x15231u, 0u);
    n = push_reg(w, n, 0x15221u, 0u);
    n = push_reg(w, n, 0x15239u, 0u);
    n = push_reg(w, n, 0x15229u, 0u);
    n = push_reg(w, n, 0x15401u, cmd->depth.stride);
    n = push_reg(w, n, 0x15421u, cmd->depth.stride);
    n = push_reg(w, n, 0x15409u, cmd->stencil.stride);
    n = push_reg(w, n, 0x15429u, cmd->stencil.stride);
    n = push_reg(w, n, 0x153c1u, cmd->depth.compression_base);
    n = push_reg(w, n, 0x15411u, cmd->depth.compression_stride);
    n = push_reg(w, n, 0x153c9u, cmd->depth.compression_base);
    n = push_reg(w, n, 0x15431u, cmd->depth.compression_stride);
    n = push_reg(w, n, 0x153d1u, cmd->stencil.compression_base);
    n = push_reg(w, n, 0x15419u, cmd->stencil.compression_stride);
    n = push_reg(w, n, 0x153d9u, cmd->stencil.compression_base);
    n = push_reg(w, n, 0x15439u, cmd->stencil.compression_stride);
    n = push_reg(w, n, 0x16429u, VA_TARGET_TILEMAP);
    n = push_reg(w, n, 0x16060u, VA_TARGET_TILEMAP + 0x40000u);
    n = push_reg(w, n, 0x16431u, (4u * region_size) << 24);
    n = push_reg(w, n, 0x10039u, tile_cfg);
    n = push_reg(w, n, 0x16020u, 0u);
    n = push_reg(w, n, 0x16451u, 0u);
    n = push_reg(w, n, 0x15359u, 0u);
    n = push_reg(w, n, 0x100b8u, UNK_1C8F8);
    n = push_reg(w, n, 0x16461u, VA_TARGET_AUX_FB);
    n = push_reg(w, n, 0x16090u, VA_TARGET_AUX_FB);
    n = push_reg(w, n, 0x101e9u, UNK_101D9);
    n = push_reg(w, n, 0x160a8u, 0u);
    n = push_reg(w, n, 0x16068u, tile_state);
    n = push_reg(w, n, 0x160b8u, 0u); /* V25G83 insertion */
    n = push_reg(w, n, 0x1a0a9u, 0u);
    n = push_reg(w, n, 0x1a0b1u, 0u);
    n = push_reg(w, n, 0x1a079u, 0u);
    n = push_reg(w, n, 0x1a081u, 0u);
    n = push_reg(w, n, 0x1a0d9u, 0u);
    n = push_reg(w, n, 0x1a0e1u, 0u);
    n = push_reg(w, n, 0x101c1u, 0u);
    n = push_reg(w, n, 0x0d469u, 0u);
    n = push_reg(w, n, 0x1a0f9u, UNK_1A0E9);
    n = push_reg(w, n, 0x0a5a9u, UNK_0A599);
    n = push_reg(w, n, 0x0d429u, UNK_0D411);
    n = push_reg(w, n, 0x160e0u, frag_ids);
    n = push_reg(w, n, 0x01499u, frag_ids);
    n = push_reg(w, n, 0x0a341u, frag_ids);
    n = push_reg(w, n, 0x1c838u, 0u);
    n = push_reg(w, n, 0x1ca28u, pm_scratch);
    n = push_reg(w, n, 0x10211u, work_key);
    n = push_reg(w, n, 0x10420u, work_key);
    n = push_reg(w, n, 0x14048u, 0u); /* index 84: free_list_slot */
    n = push_reg(w, n, 0x14080u, VA_FRAG_STATUS_LOW | 1u);
    n = push_reg(w, n, 0x01731u, 1u);
    n = push_reg(w, n, 0x16020u, 1u);
    n = push_reg(w, n, 0x16020u, 0u);
    n = push_reg(w, n, 0x160a8u, 0x20u); /* V25G83 insertion before closing 0x16068 */
    n = push_reg(w, n, 0x16068u, 0x40000u);

    /* Write FragmentSlot (0x2380 bytes, render.rs:1387). */
    uint8_t *fd = js->frag_desc.cpu;
    memset(fd, 0, 0x2380u);
    put32_le(fd, 0x00u, CMD_TAG_FRAGMENT);
    put64_le(fd, 0x04u, (uint64_t)ordinal * 2u);
    put32_le(fd, 0x0cu, js->context_id);
    put64_le(fd, 0x20u, js->pb_graph_fw_va + 0x28000u);
    put64_le(fd, 0x28u, js->pb_graph_fw_va);
    put64_le(fd, 0x30u, js->pb_graph_fw_va + 0x38080u);
    put64_le(fd, 0x38u, js->pb_graph_fw_va + 0x3a800u);
    put64_le(fd, 0x40u, VA_TARGET_TILEMAP);
    put64_le(fd, 0x48u, cmd->multisample_control);
    put32_le(fd, 0x50u, 1u << samples_log2);
    put32_le(fd, 0x54u, (uint32_t)macro_size);
    put32_le(fd, 0x68u, cmd->merge_upper_x);
    put32_le(fd, 0x6cu, cmd->merge_upper_y);
    put64_le(fd, 0x78u, tiles_x * tiles_y);
    put16_le(fd, 0x80u, 87u);
    put16_le(fd, 0x82u, 88u);
    put16_le(fd, 0x84u, 88u);
    put16_le(fd, 0x88u, 91u);
    fd[0x90u] = pass_seq;

    write_reg_array(fd + 0xa0u, VA_FRAG_DESC_LOW + 0xa0u, w, n);

    /* Partial store (16 regs), resume (23 regs), load (10 regs). */
    uint64_t pz_store = cmd->zls_control & ~((UINT64_C(1) << 6) | (UINT64_C(1) << 8) | (UINT64_C(0xf) << 56));
    if (cmd->depth.base != 0u)
        pz_store |= (UINT64_C(1) << 19);
    if (cmd->depth.compression_base != 0u)
        pz_store |= (UINT64_C(1) << 6);
    if (cmd->stencil.base != 0u)
        pz_store |= (UINT64_C(1) << 18);
    if (cmd->stencil.compression_base != 0u)
        pz_store |= (UINT64_C(1) << 8);
    uint64_t pz_reload = pz_store | (cmd->depth.base ? (UINT64_C(1) << 15) : 0u) |
                         (cmd->stencil.base ? (UINT64_C(1) << 14) : 0u);

    struct g16x_reg_write *p = js->partial_scratch;
    uint32_t pn = 0u;
    pn = push_reg(p, pn, 0x15379u, cmd->partial_end_of_tile.resource_spec);
    pn = push_reg(p, pn, 0x15381u, peot_va);
    pn = push_reg(p, pn, 0x10039u, tile_cfg);
    pn = push_reg(p, pn, 0x15359u, 0x20u);
    pn = push_reg(p, pn, 0x15331u, cmd->depth.base);
    pn = push_reg(p, pn, 0x153c9u, cmd->depth.compression_base);
    pn = push_reg(p, pn, 0x15341u, cmd->stencil.base);
    pn = push_reg(p, pn, 0x153d9u, cmd->stencil.compression_base);
    pn = push_reg(p, pn, 0x15421u, cmd->depth.stride);
    pn = push_reg(p, pn, 0x15431u, cmd->depth.compression_stride);
    pn = push_reg(p, pn, 0x15429u, cmd->stencil.stride);
    pn = push_reg(p, pn, 0x15439u, cmd->stencil.compression_stride);
    pn = push_reg(p, pn, 0x15221u, 0u);
    pn = push_reg(p, pn, 0x15229u, 0u);
    pn = push_reg(p, pn, 0x15319u, pz_store);
    pn = push_reg(p, pn, 0x15349u, 0x04040404u);
    write_reg_array(fd + 0xa0u + G16X_REG_ARRAY_SIZE,
                    VA_FRAG_DESC_LOW + 0xa0u + G16X_REG_ARRAY_SIZE, p, pn);

    pn = 0u;
    pn = push_reg(p, pn, 0x15379u, cmd->partial_end_of_tile.resource_spec);
    pn = push_reg(p, pn, 0x15381u, peot_va);
    pn = push_reg(p, pn, 0x15369u, cmd->partial_background.resource_spec);
    pn = push_reg(p, pn, 0x15371u, pbg_va);
    pn = push_reg(p, pn, 0x10039u, tile_cfg & ~(UINT64_C(1) << 16));
    pn = push_reg(p, pn, 0x15359u, 0x20u);
    pn = push_reg(p, pn, 0x15331u, cmd->depth.base);
    pn = push_reg(p, pn, 0x153c9u, cmd->depth.compression_base);
    pn = push_reg(p, pn, 0x15341u, cmd->stencil.base);
    pn = push_reg(p, pn, 0x153d9u, cmd->stencil.compression_base);
    pn = push_reg(p, pn, 0x15421u, cmd->depth.stride);
    pn = push_reg(p, pn, 0x15431u, cmd->depth.compression_stride);
    pn = push_reg(p, pn, 0x15429u, cmd->stencil.stride);
    pn = push_reg(p, pn, 0x15439u, cmd->stencil.compression_stride);
    pn = push_reg(p, pn, 0x15221u, 0u);
    pn = push_reg(p, pn, 0x15229u, 0u);
    pn = push_reg(p, pn, 0x15309u, cmd->stencil_clear | 0x300u);
    pn = push_reg(p, pn, 0x15329u, cmd->depth.base);
    pn = push_reg(p, pn, 0x153c1u, cmd->depth.compression_base);
    pn = push_reg(p, pn, 0x15339u, cmd->stencil.base);
    pn = push_reg(p, pn, 0x153d1u, cmd->stencil.compression_base);
    pn = push_reg(p, pn, 0x15319u, pz_reload);
    pn = push_reg(p, pn, 0x15349u, 0x04040404u);
    write_reg_array(fd + 0xa0u + 2u * G16X_REG_ARRAY_SIZE,
                    VA_FRAG_DESC_LOW + 0xa0u + 2u * G16X_REG_ARRAY_SIZE, p, pn);

    pn = 0u;
    pn = push_reg(p, pn, 0x15369u, cmd->partial_background.resource_spec);
    pn = push_reg(p, pn, 0x15371u, pbg_va);
    pn = push_reg(p, pn, 0x10039u, tile_cfg | (UINT64_C(1) << 16));
    pn = push_reg(p, pn, 0x15309u, cmd->stencil_clear | 0x300u);
    pn = push_reg(p, pn, 0x15329u, cmd->depth.base);
    pn = push_reg(p, pn, 0x153c1u, cmd->depth.compression_base);
    pn = push_reg(p, pn, 0x15339u, cmd->stencil.base);
    pn = push_reg(p, pn, 0x153d1u, cmd->stencil.compression_base);
    pn = push_reg(p, pn, 0x15319u, pz_reload);
    pn = push_reg(p, pn, 0x15349u, 0x04040404u);
    write_reg_array(fd + 0xa0u + 3u * G16X_REG_ARRAY_SIZE,
                    VA_FRAG_DESC_LOW + 0xa0u + 3u * G16X_REG_ARRAY_SIZE, p, pn);

    put64_le(fd, 0x1d20u, cmd->depth_bias_base);
    put64_le(fd, 0x1d30u, cmd->scissor_base);
    put64_le(fd, 0x1d40u, cmd->occlusion_query_base);
    put64_le(fd, 0x1e78u, cmd->background.resource_spec);
    put64_le(fd, 0x1e80u, bg_va);
    put64_le(fd, 0x1ea8u, cmd->partial_background.resource_spec);
    put64_le(fd, 0x1eb0u, pbg_va);
    put32_le(fd, 0x1ec0u, 0x04040404u);
    put64_le(fd, 0x1f38u, tib_blocks);
    put64_le(fd, 0x1f40u, aux_flags);
    put32_le(fd, 0x1f48u, width);
    put32_le(fd, 0x1f4cu, height);
    put64_le(fd, 0x1f50u, UINT64_C(0x100000));
    put64_le(fd, 0x1f58u, tile_cfg);
    put32_le(fd, 0x1f78u, (uint32_t)cmd->end_of_tile.resource_spec);
    put64_le(fd, 0x1f7cu, eot_va);
    put32_le(fd, 0x1f98u, (uint32_t)cmd->partial_end_of_tile.resource_spec);
    put64_le(fd, 0x1f9cu, peot_va);
    put32_le(fd, 0x1fa8u, cmd->depth_clear);
    put64_le(fd, 0x1facu, (tib_blocks << 33) | 0x300u);
    put32_le(fd, 0x2108u, js->last_frag_obj_id);
    put32_le(fd, 0x2110u, UINT32_MAX);
    put32_le(fd, 0x2124u, 1u);
    put32_le(fd, 0x2128u, 1u);
    put64_le(fd, 0x2140u, st->stamps_va[0] + G16X_QID_3D * 4u);
    put64_le(fd, 0x2148u, st->stamps_va[1] + G16X_QID_3D * 4u);
    put32_le(fd, 0x2150u, stamp_val);
    put32_le(fd, 0x2154u, G16X_QID_3D);
    put32_le(fd, 0x215cu, ordinal == 0u ? 1u : 0u);
    put64_le(fd, 0x2160u, frag_ts | ((uint64_t)pass_seq << 40));
    put64_le(fd, 0x2168u, frag_cur);
    put32_le(fd, 0x2170u, ordinal);
    put64_le(fd, 0x2198u, js->timestamps_fw_va);
    put64_le(fd, 0x21a0u, js->timestamps_fw_va + 8u);
    fd[0x21ccu] = 84u; /* FRAGMENT_SLOT_INDEX_25G83 */
    put64_le(fd, 0x21ceu, js->usc_ctrl_fw_va);
    fd[0x21d6u] = 1u;
    put64_le(fd, 0x21d7u, VA_FRAG_STATUS_LOW);
    put64_le(fd, 0x21dfu, js->frag_status_fw_va);
    fd[0x21e7u] = js->context_gen;
    fd[0x2208u] = 1u;
    fd[0x220cu] = 1u;
    fd[0x222du] = 1u;

    js->last_ta_obj_id = ta_cur;
    js->last_frag_obj_id = frag_cur;
    clean_poc(job, ta, 0x9c0u);
    clean_poc(job, fd, 0x2380u);
}

static void build_compute_descriptor(struct agxw_g17_job *job, struct agxw_g16x_job_state *js,
                                     const struct agxw_g17_compute_command *cmd, uint64_t ts,
                                     uint32_t kick_count)
{
    const struct agxw_g16x_boot_state *st = agxw_g16x_state_const(job->boot);
    /* OperandState: TWO_BY_TEN (T6040) vs FOUR_BY_TEN (T6041) (compute.rs:223-240). */
    uint64_t r10229 = (st->num_clusters >= 4u) ? 0x78800u : 0x3c800u;
    uint64_t r140a8 = (st->num_clusters >= 4u) ? 0x7a800u : 0x3d800u;
    uint64_t r10099 = (st->num_clusters >= 4u) ? 0x3c405u : 0x1e405u;
    uint64_t r10091 = (st->num_clusters >= 4u) ? 0x78400u : 0x3c400u;
    uint64_t r0a5c1 = 0x0005u;
    uint64_t r0a5c9 = (st->num_clusters >= 4u) ? 0x3c000u : 0x1e000u;

    uint64_t ids = (UINT64_C(0x010001d7) << 32) | UINT64_C(0x020001dc);
    uint64_t key = ((uint64_t)js->context_id << 8) | 1u;

    /* V25F84 36-register compute program (g17/fw/compute.rs:472-525). */
    struct g16x_reg_write *w = js->reg_scratch;
    uint32_t n = 0u;
    n = push_reg(w, n, 0x1a510u, VA_CMP_PREEMPT_LOW);
    n = push_reg(w, n, 0x1a420u, cmd->control_stream_base);
    n = push_reg(w, n, 0x1a4d0u, VA_CMP_PREEMPT_LOW + 0x1480u);
    n = push_reg(w, n, 0x1a4d8u, VA_CMP_PREEMPT_LOW + 0x1488u);
    n = push_reg(w, n, 0x1a4e0u, VA_CMP_PREEMPT_LOW + 0x1490u);
    n = push_reg(w, n, 0x1a4e8u, VA_CMP_PREEMPT_LOW + 0x1498u);
    n = push_reg(w, n, 0x1a440u, UNK_1A440);
    n = push_reg(w, n, 0x1a458u, UNK_1A458);
    n = push_reg(w, n, 0x101d9u, UNK_101D9);
    n = push_reg(w, n, 0x1a089u, 0u);
    n = push_reg(w, n, 0x1a091u, 0u);
    n = push_reg(w, n, 0x1a059u, 0u);
    n = push_reg(w, n, 0x1a061u, 0u);
    n = push_reg(w, n, 0x1a0b9u, 0u);
    n = push_reg(w, n, 0x1a0c1u, 0u);
    n = push_reg(w, n, 0x101d1u, 0u);
    n = push_reg(w, n, 0x0d479u, 0u);
    n = push_reg(w, n, 0x1a0e9u, UNK_1A0E9);
    n = push_reg(w, n, 0x107a1u, UNK_10791);
    n = push_reg(w, n, 0x0a599u, UNK_0A599_25F84);
    n = push_reg(w, n, 0x0d411u, UNK_0D411);
    n = push_reg(w, n, 0x1a540u, ids);
    n = push_reg(w, n, 0x014a9u, ids);
    n = push_reg(w, n, 0x0a351u, ids);
    n = push_reg(w, n, 0x10201u, key);
    n = push_reg(w, n, 0x10428u, key);
    n = push_reg(w, n, 0x14028u, 0u);
    n = push_reg(w, n, 0x14070u, VA_CMP_USAGE_LOW | 1u);
    n = push_reg(w, n, 0x10229u, VA_CMP_OPERAND_LOW + r10229);
    n = push_reg(w, n, 0x140a8u, VA_CMP_OPERAND_LOW + r140a8);
    n = push_reg(w, n, 0x10099u, VA_CMP_OPERAND_LOW + r10099);
    n = push_reg(w, n, 0x10091u, VA_CMP_OPERAND_LOW + r10091);
    n = push_reg(w, n, 0x0a5c1u, VA_CMP_OPERAND_LOW + r0a5c1);
    n = push_reg(w, n, 0x0a5c9u, VA_CMP_OPERAND_LOW + r0a5c9);
    n = push_reg(w, n, 0x1a440u, UNK_1A440_FINAL);
    n = push_reg(w, n, 0x0a599u, UNK_0A599);

    struct g16x_reg_write *alt = js->partial_scratch;
    alt[0].reg = 0x10099u;
    alt[0].val = VA_CMP_OPERAND_LOW + r0a5c1;
    alt[1].reg = 0x10091u;
    alt[1].val = VA_CMP_OPERAND_LOW + r0a5c9;
    alt[2].reg = 0x0a5c1u;
    alt[2].val = VA_CMP_OPERAND_LOW + r10099;
    alt[3].reg = 0x0a5c9u;
    alt[3].val = VA_CMP_OPERAND_LOW + r10091;

    uint8_t *cd = js->cmp_desc.cpu;
    memset(cd, 0, 0x4000u);
    put32_le(cd, 0x00u, CMD_TAG_COMPUTE);
    put32_le(cd, 0x0cu, js->context_id);
    put64_le(cd, 0x10u, js->scheduler_fw_va);
    put16_le(cd, 0x18u, 34u); /* V25F84_CHECKPOINTS */
    put16_le(cd, 0x1au, 35u);
    put16_le(cd, 0x1cu, 35u);
    put16_le(cd, 0x1eu, 36u);
    write_reg_array(cd + 0x40u, VA_CMP_DESC_LOW + 0x40u, w, n);
    write_reg_array(cd + 0x760u, VA_CMP_DESC_LOW + 0x760u, alt, 4u);

    put64_le(cd, 0xed8u, VA_CMP_PREEMPT_LOW);
    put64_le(cd, 0xee0u, cmd->control_stream_end);
    put64_le(cd, 0xf08u, UNK_1A440);
    put32_le(cd, 0xf20u, 0x010001d7u);
    put32_le(cd, 0xf28u, UINT32_MAX);
    put64_le(cd, 0xf2cu, cmd->sampler_heap);
    put32_le(cd, 0xf34u, cmd->sampler_count);
    put32_le(cd, 0xf38u, cmd->sampler_count != 0u ? cmd->sampler_count + 1u : 0u);
    put64_le(cd, 0xf40u, st->stamps_va[0] + G16X_QID_CMP * 4u);
    put64_le(cd, 0xf48u, st->stamps_va[1] + G16X_QID_CMP * 4u);
    put32_le(cd, 0xf50u, ((uint32_t)ts) << 8);
    put32_le(cd, 0xf54u, G16X_QID_CMP);
    put64_le(cd, 0xf60u, ts);
    put64_le(cd, 0xf68u, UINT64_C(0x020001dc));
    put32_le(cd, 0xf70u, kick_count);
    put64_le(cd, 0xf7cu, js->timestamps_fw_va + 0x40u);
    put64_le(cd, 0xf84u, js->timestamps_fw_va + 0x48u);
    put64_le(cd, 0xf8cu, js->timestamps_fw_va + 0x10u);
    put64_le(cd, 0xf94u, js->timestamps_fw_va + 0x18u);
    put16_le(cd, 0xfb0u, 0x1au);
    put64_le(cd, 0xfb2u, js->usc_ctrl_fw_va);
    /* V25F84 compute descriptor tail bytes (compute.rs:701-706). */
    put32_le(cd, 0xfbau, 0x6c000001u);
    cd[0xfbeu] = 0x06u;
    cd[0xfc5u] = 0x5fu;
    cd[0xfc6u] = 0x04u;
    put64_le(cd, 0xfcbu, js->cmp_usage_fw_va);
    cd[0xfd3u] = js->context_gen;
    clean_poc(job, cd, 0x1000u);
}

/* ---------------- Initialization ---------------- */

static int init_queue_hw(struct agxw_g17_job *job, struct agxw_g16x_job_state *js, uint32_t idx,
                         uint8_t qid, uint64_t kick_low_va)
{
    struct g16x_queue_hw *qh = &js->q[idx];
    qh->qid = qid;
    qh->kick_ring_low_va = kick_low_va;
    int rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, QBLK_SIZE, &qh->blk);
    if (rc != 0)
        return rc;
    rc = map_fw_obj(job, &qh->blk, &qh->blk_fw_va);
    if (rc != 0)
        return rc;
    rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, KICK_RING_BYTES, &qh->kick_ring);
    if (rc != 0)
        return rc;
    rc = map_fw_obj(job, &qh->kick_ring, &qh->kick_ring_fw_va);
    if (rc != 0)
        return rc;
    rc = map_user_obj(job, js, kick_low_va, &qh->kick_ring);
    if (rc != 0)
        return rc;

    /* PointerBlock (0x80 bytes, entries = 0x500 at +0x60). */
    put32_le(qh->blk.cpu, QBLK_POINTERS + G16X_PTR_ENTRIES_OFF, G16X_ITEM_RING_ENTRIES);
    /* JobListHead: empty list points last_va to itself. */
    put64_le(qh->blk.cpu, QBLK_JOBLIST + 0x00u, 0u);
    put64_le(qh->blk.cpu, QBLK_JOBLIST + 0x08u, qh->blk_fw_va + QBLK_JOBLIST);
    /* QueueRecord (0xc0 bytes, g17/fw/queue.rs:276). */
    put64_le(qh->blk.cpu, QBLK_RECORD + 0x00u, qh->blk_fw_va + QBLK_POINTERS);
    put64_le(qh->blk.cpu, QBLK_RECORD + 0x08u, qh->blk_fw_va + QBLK_ITEMS);
    put64_le(qh->blk.cpu, QBLK_RECORD + 0x10u, qh->blk_fw_va + QBLK_JOBLIST);
    put32_le(qh->blk.cpu, QBLK_RECORD + 0x24u, UINT32_MAX);
    put32_le(qh->blk.cpu, QBLK_RECORD + 0x28u, G16X_PRIORITY);
    put32_le(qh->blk.cpu, QBLK_RECORD + 0x2cu, G16X_PRIORITY);
    put16_le(qh->blk.cpu, QBLK_RECORD + 0x36u, UINT16_MAX);
    put32_le(qh->blk.cpu, QBLK_RECORD + 0x40u, G16X_POLICY);
    put32_le(qh->blk.cpu, QBLK_RECORD + 0x44u, UINT32_MAX);
    put32_le(qh->blk.cpu, QBLK_RECORD + 0x48u, 1u); /* owner_pid */
    put64_le(qh->blk.cpu, QBLK_RECORD + 0x9cu, js->scheduler_fw_va);
    clean_poc(job, qh->blk.cpu, QBLK_SIZE);
    return 0;
}

static int init_common_job(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                           const struct agxw_g17_job_ops *ops, const struct agxw_g17_job_vm *vm)
{
    if (job == NULL || boot == NULL || ops == NULL || vm == NULL || !ops->allocate ||
        !boot->running || boot->faulted || agxw_g16x_state(boot) == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;

    const struct agxw_g16x_boot_state *st = agxw_g16x_state_const(boot);
    job->boot = boot;
    job->ops = *ops;
    job->vm = vm->mapper;
    job->external_vm = (vm->mapper != NULL) ? 1u : 0u;
    job->vm_ttb[0] = vm->ttb0;
    job->vm_ttb[1] = vm->ttb1;
    job->trace.magic = AGXW_G17_JOB_TRACE_MAGIC;
    job->trace.version = AGXW_G17_JOB_TRACE_VERSION;
    job->trace.size = sizeof(job->trace);

    struct agxw_g17_job_memory self_mem;
    memset(&self_mem, 0, sizeof(self_mem));
    int rc = alloc_mem(job, AGXW_G17_JOB_MEM_HOST, sizeof(struct agxw_g16x_job_state), &self_mem);
    if (rc != 0)
        return rc;
    struct agxw_g16x_job_state *js = (struct agxw_g16x_job_state *)self_mem.cpu;
    js->self_mem = self_mem;
    js->context_id = vm->context != 0u ? vm->context : AGXW_G17_JOB_CONTEXT;
    job->context = js->context_id;
    js->context_gen = 1u;
    js->mapped_vm = vm->mapper;
    js->next_obj_id = 0x100u;
    js->cmp_operand_bytes = (st->num_clusters >= 4u) ? 0x80000u : 0x44000u;
    job->g16x = js;

    /* Scheduler page (g17/fw/context.rs::Scheduler::init). */
    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, PAGE_BYTES, &js->scheduler)) != 0 ||
        (rc = map_fw_obj(job, &js->scheduler, &js->scheduler_fw_va)) != 0)
        return rc;
    put64_le(js->scheduler.cpu, 0x00u, UINT64_C(0x000001000000ffff));
    put64_le(js->scheduler.cpu, 0x20u, UINT64_C(0x0002000000000000));
    put64_le(js->scheduler.cpu, 0x30u, UINT64_C(0x00000000ff000000));
    clean_poc(job, js->scheduler.cpu, PAGE_BYTES);

    /* Allocate queues 0 (TA) and 1 (3D). */
    if ((rc = init_queue_hw(job, js, 0u, G16X_QID_TA, VA_KICK_RING_LOW_0)) != 0 ||
        (rc = init_queue_hw(job, js, 1u, G16X_QID_3D, VA_KICK_RING_LOW_0 + VA_KICK_RING_STRIDE)) !=
            0)
        return rc;

    /* Descriptors, status, timestamps. */
    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, PAGE_BYTES, &js->ta_desc)) != 0 ||
        (rc = map_fw_obj(job, &js->ta_desc, &js->ta_desc_fw_va)) != 0 ||
        (rc = map_user_obj(job, js, VA_TA_DESC_LOW, &js->ta_desc)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, PAGE_BYTES, &js->frag_desc)) != 0 ||
        (rc = map_fw_obj(job, &js->frag_desc, &js->frag_desc_fw_va)) != 0 ||
        (rc = map_user_obj(job, js, VA_FRAG_DESC_LOW, &js->frag_desc)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, PAGE_BYTES, &js->ta_status)) != 0 ||
        (rc = map_fw_obj(job, &js->ta_status, &js->ta_status_fw_va)) != 0 ||
        (rc = map_user_obj(job, js, VA_TA_STATUS_LOW, &js->ta_status)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, PAGE_BYTES, &js->frag_status)) != 0 ||
        (rc = map_fw_obj(job, &js->frag_status, &js->frag_status_fw_va)) != 0 ||
        (rc = map_user_obj(job, js, VA_FRAG_STATUS_LOW, &js->frag_status)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_KERNEL, PAGE_BYTES, &js->timestamps)) != 0 ||
        (rc = map_fw_obj(job, &js->timestamps, &js->timestamps_fw_va)) != 0 ||
        (rc = map_user_obj(job, js, VA_TIMESTAMPS_LOW, &js->timestamps)) != 0)
        return rc;

    /* Parameter buffer (buffer.rs::Graph, 0x48000 bytes + 32 x 128 KiB blocks). */
    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_PARAMETER, 0x48000u, &js->pb_graph)) != 0 ||
        (rc = map_fw_obj(job, &js->pb_graph, &js->pb_graph_fw_va)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_PARAMETER, 0x8000u, &js->pb_scene_scratch)) != 0 ||
        (rc = map_user_obj(job, js, VA_PB_SCENE_SCRATCH, &js->pb_scene_scratch)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_PARAMETER, 0x8000u, &js->pb_discard)) != 0 ||
        (rc = map_user_obj(job, js, VA_PB_DISCARD, &js->pb_discard)) != 0)
        return rc;
    /* Map PB page-list subrange (+0x8000, 0x10000 bytes) into client VM. */
    if (js->mapped_vm != NULL) {
        struct ntasi_agx_uat_prot uprot = prot_user_rw();
        if (map_range(job, js->mapped_vm, VA_PB_PAGE_LIST_LOW, js->pb_graph.physical + 0x8000u,
                      0x10000u, &uprot) != 0)
            return AGXW_G17_JOB_ERR_MAPPING;
    }
    for (uint32_t i = 0u; i < PB_INITIAL_BLOCKS; i++) {
        uint64_t bva = VA_PB_BLOCKS_BASE + (uint64_t)i * PB_BLOCK_STRIDE;
        if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_PARAMETER, PB_BLOCK_BYTES, &js->pb_blocks[i])) !=
                0 ||
            (rc = map_user_obj(job, js, bva, &js->pb_blocks[i])) != 0)
            return rc;
        uint32_t first_page = (uint32_t)((bva - USER_BASE) / 0x8000u);
        put32_le(js->pb_graph.cpu, 0x40000u + (size_t)i * 8u, first_page);
        for (uint32_t p = 0u; p < 4u; p++)
            put32_le(js->pb_graph.cpu, 0x8000u + ((size_t)i * 4u + p) * 4u, first_page + p);
    }
    /* Populate PB State (+0) and Control (+0x20000). */
    put32_le(js->pb_graph.cpu, 0x0cu, 0u); /* buffer_id */
    put64_le(js->pb_graph.cpu, 0x20u, js->pb_graph_fw_va + 0x8000u);
    put64_le(js->pb_graph.cpu, 0x28u, VA_PB_PAGE_LIST_LOW);
    put32_le(js->pb_graph.cpu, 0x30u, 0x10000u);
    put32_le(js->pb_graph.cpu, 0x34u, PB_INITIAL_BLOCKS * 4u);
    put32_le(js->pb_graph.cpu, 0x38u, 0xd1au);
    put32_le(js->pb_graph.cpu, 0x3cu, PB_INITIAL_BLOCKS);
    put64_le(js->pb_graph.cpu, 0x44u, js->pb_graph_fw_va + 0x40000u);
    put64_le(js->pb_graph.cpu, 0x4cu, js->pb_graph_fw_va + 0x20000u);
    put32_le(js->pb_graph.cpu, 0x54u, PB_INITIAL_BLOCKS * 4u - 1u);
    put32_le(js->pb_graph.cpu, 0x58u, (uint32_t)PB_BLOCK_BYTES);
    put64_le(js->pb_graph.cpu, 0x64u, js->pb_graph_fw_va + 0x28000u);
    put32_le(js->pb_graph.cpu, 0x7cu, 0xd1au * 4u);
    put32_le(js->pb_graph.cpu, 0x80u, (st->num_clusters >= 4u) ? (0xd19u * 4u) : (0x45eu * 4u));
    put64_le(js->pb_graph.cpu, 0x84u, VA_PB_DISCARD - USER_BASE);
    put32_le(js->pb_graph.cpu, 0x20000u, PB_INITIAL_BLOCKS);
    put32_le(js->pb_graph.cpu, 0x20004u, PB_INITIAL_BLOCKS);
    put32_le(js->pb_graph.cpu, 0x20060u, 1u); /* reset = 1 */
    clean_poc(job, js->pb_graph.cpu, 0x48000u);

    /* USC free list & render blocks. */
    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, PAGE_BYTES, &js->usc_ctrl)) != 0 ||
        (rc = map_fw_obj(job, &js->usc_ctrl, &js->usc_ctrl_fw_va)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, PAGE_BYTES, &js->usc_state)) != 0 ||
        (rc = map_fw_obj(job, &js->usc_state, &js->usc_state_fw_va)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, 0x10000u, &js->usc_page_list)) != 0 ||
        (rc = map_user_obj(job, js, VA_USC_PAGE_LIST_LOW, &js->usc_page_list)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, 0x10000u, &js->usc_run_list)) != 0 ||
        (rc = map_user_obj(job, js, VA_USC_RUN_LIST_LOW, &js->usc_run_list)) != 0)
        return rc;
    for (uint32_t i = 0u; i < USC_RENDER_BLOCKS; i++) {
        uint64_t bva = VA_USC_BLOCKS_BASE + (uint64_t)i * USC_BLOCK_STRIDE;
        if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_USC, USC_BLOCK_BYTES, &js->usc_blocks[i])) != 0 ||
            (rc = map_user_obj(job, js, bva, &js->usc_blocks[i])) != 0)
            return rc;
        put64_le(js->usc_run_list.cpu, (size_t)i * 0x40u,
                 (bva & UINT64_C(0x0000fffffffff000)) | (UINT64_C(0x100) << 52));
        for (uint32_t p = 0u; p < 0x100u; p++)
            put64_le(js->usc_page_list.cpu, ((size_t)i * 0x100u + p) * 8u,
                     bva + (uint64_t)p * 0x1000u);
    }
    /* FreeListControl::render (g17/fw/initdata.rs:2119). */
    put64_le(js->usc_ctrl.cpu, 0x00u, js->usc_state_fw_va);
    put32_le(js->usc_ctrl.cpu, 0x08u, 0u);
    put32_le(js->usc_ctrl.cpu, 0x10u, 2u);
    put64_le(js->usc_ctrl.cpu, 0x14u, VA_USC_PAGE_LIST_LOW);
    put32_le(js->usc_ctrl.cpu, 0x1cu, 0x40000u);
    put32_le(js->usc_ctrl.cpu, 0x24u, USC_RENDER_BLOCKS * 0x100u);
    put32_le(js->usc_ctrl.cpu, 0x2cu, USC_RENDER_BLOCKS * 0x100u);
    put64_le(js->usc_ctrl.cpu, 0x30u, VA_USC_RUN_LIST_LOW);
    put32_le(js->usc_ctrl.cpu, 0x40u, 4u);
    put32_le(js->usc_ctrl.cpu, 0x48u, USC_RENDER_BLOCKS * 8u);
    put64_le(js->usc_ctrl.cpu, 0x4cu, js->usc_state_fw_va);
    put32_le(js->usc_ctrl.cpu, 0x60u, 3u);
    put64_le(js->usc_state.cpu, 0x00u, 2u);
    clean_poc(job, js->usc_ctrl.cpu, PAGE_BYTES);
    clean_poc(job, js->usc_state.cpu, PAGE_BYTES);
    clean_poc(job, js->usc_page_list.cpu, 0x10000u);
    clean_poc(job, js->usc_run_list.cpu, 0x10000u);

    /* Render target objects. */
    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_TARGET, VA_TARGET_TILEMAP_BYTES,
                        &js->target_tilemap)) != 0 ||
        (rc = map_user_obj(job, js, VA_TARGET_TILEMAP, &js->target_tilemap)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_TARGET, VA_TARGET_TPC_BYTES, &js->target_tpc)) != 0 ||
        (rc = map_user_obj(job, js, VA_TARGET_TPC, &js->target_tpc)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_TARGET, VA_TARGET_DEFLAKE_BYTES,
                        &js->target_deflake)) != 0 ||
        (rc = map_user_obj(job, js, VA_TARGET_DEFLAKE, &js->target_deflake)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_TARGET, VA_TARGET_AUX_FB_BYTES,
                        &js->target_aux_fb)) != 0 ||
        (rc = map_user_obj(job, js, VA_TARGET_AUX_FB, &js->target_aux_fb)) != 0)
        return rc;

    /* Register TA (QID 0) and 3D (QID 1) via SGX KSM mailbox (QueueRegistration::Mailbox). */
    if (agxw_g16x_boot_register_ksm_queue(boot, G16X_QID_TA, js->q[0].kick_ring_fw_va,
                                          AGXW_G16X_DM_TILING, G16X_PRIORITY) != 0 ||
        agxw_g16x_boot_register_ksm_queue(boot, G16X_QID_3D, js->q[1].kick_ring_fw_va,
                                          AGXW_G16X_DM_FRAGMENT, G16X_PRIORITY) != 0)
        return AGXW_G17_JOB_ERR_FIRMWARE;
    js->q[0].registered = 1u;
    js->q[1].registered = 1u;

    job->published = 1u;
    job->trace.stage = AGXW_G17_JOB_STAGE_DONE;
    return AGXW_G17_JOB_OK;
}

static int ensure_compute_ready(struct agxw_g17_job *job, struct agxw_g16x_job_state *js)
{
    if (js->compute_ready != 0u)
        return 0;
    int rc = init_queue_hw(job, js, 2u, G16X_QID_CMP,
                           VA_KICK_RING_LOW_0 + 2u * VA_KICK_RING_STRIDE);
    if (rc != 0)
        return rc;
    if ((rc = alloc_mem(job, AGXW_G17_JOB_MEM_COMPUTE, PAGE_BYTES, &js->cmp_desc)) != 0 ||
        (rc = map_fw_obj(job, &js->cmp_desc, &js->cmp_desc_fw_va)) != 0 ||
        (rc = map_user_obj(job, js, VA_CMP_DESC_LOW, &js->cmp_desc)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_COMPUTE, VA_CMP_PREEMPT_BYTES, &js->cmp_preempt)) !=
            0 ||
        (rc = map_user_obj(job, js, VA_CMP_PREEMPT_LOW, &js->cmp_preempt)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_COMPUTE, js->cmp_operand_bytes, &js->cmp_operand)) !=
            0 ||
        (rc = map_user_obj(job, js, VA_CMP_OPERAND_LOW, &js->cmp_operand)) != 0 ||
        (rc = alloc_mem(job, AGXW_G17_JOB_MEM_COMPUTE, PAGE_BYTES, &js->cmp_usage)) != 0 ||
        (rc = map_fw_obj(job, &js->cmp_usage, &js->cmp_usage_fw_va)) != 0 ||
        (rc = map_user_obj(job, js, VA_CMP_USAGE_LOW, &js->cmp_usage)) != 0)
        return rc;

    if (agxw_g16x_boot_register_ksm_queue(job->boot, G16X_QID_CMP, js->q[2].kick_ring_fw_va,
                                          AGXW_G16X_DM_COMPUTE, G16X_PRIORITY) != 0)
        return AGXW_G17_JOB_ERR_FIRMWARE;
    js->q[2].registered = 1u;
    js->compute_ready = 1u;
    return 0;
}

/* ---------------- Public Job API ---------------- */

int agxw_g16x_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                       const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                       const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes)
{
    (void)gfx_data_view;
    (void)first;
    (void)first_bytes;
    return init_common_job(job, boot, ops, vm);
}

int agxw_g16x_job_open_compute(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                               const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                               const struct agxw_g17_job_vm *vm, const void *first,
                               size_t first_bytes)
{
    (void)gfx_data_view;
    (void)first;
    (void)first_bytes;
    int rc = init_common_job(job, boot, ops, vm);
    if (rc != 0)
        return rc;
    return ensure_compute_ready(job, g16x_js(job));
}

int agxw_g16x_job_prepare_graphics(struct agxw_g17_job *job, const void *command, size_t bytes)
{
    struct agxw_g16x_job_state *js = g16x_js(job);
    if (js == NULL || command == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (agxw_g17_parse_render_command((const uint8_t *)command, bytes, &js->parsed_render) != 0)
        return AGXW_G17_JOB_ERR_TRANSLATE;
    return 0;
}

int agxw_g16x_job_check_command(struct agxw_g17_job *job, const void *command,
                                size_t command_bytes, int compare,
                                int (*vm_covers)(void *context, uint64_t va, uint64_t size,
                                                 int write),
                                void *vm_context, struct agxw_g17_job_refusal *refusal)
{
    (void)compare;
    (void)vm_covers;
    (void)vm_context;
    struct agxw_g16x_job_state *js = g16x_js(job);
    if (js == NULL || command == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    int rc = agxw_g17_parse_render_command((const uint8_t *)command, command_bytes,
                                           &js->parsed_render);
    if (rc != 0) {
        if (refusal != NULL) {
            memset(refusal, 0, sizeof(*refusal));
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = rc;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    return 0;
}

int agxw_g16x_job_check_compute_vm(struct agxw_g17_job *job,
                                   struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                   size_t bytes)
{
    (void)mapper;
    struct agxw_g16x_job_state *js = g16x_js(job);
    if (js == NULL || payload == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (agxw_g17_parse_compute_command((const uint8_t *)payload, bytes, &js->parsed_compute) != 0)
        return AGXW_G17_JOB_ERR_TRANSLATE;
    return 0;
}

int agxw_g16x_job_check_render_vm(struct agxw_g17_job *job,
                                  struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                  size_t bytes)
{
    (void)mapper;
    return agxw_g16x_job_prepare_graphics(job, payload, bytes);
}

int agxw_g16x_job_submit(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                         uint64_t tag, const struct agxw_g17_job_expect *expect)
{
    (void)expect;
    struct agxw_g16x_job_state *js = g16x_js(job);
    if (js == NULL || !job->published || job->faulted || command == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    if (js->inflight_generation != 0u)
        return AGXW_G17_JOB_ERR_BUSY;

    if (agxw_g17_parse_render_command((const uint8_t *)command, command_bytes,
                                      &js->parsed_render) != 0)
        return AGXW_G17_JOB_ERR_TRANSLATE;

    uint32_t ordinal = js->gfx_generation;
    uint32_t gen = ordinal + 1u;
    struct g16x_queue_hw *q_ta = &js->q[0];
    struct g16x_queue_hw *q_3d = &js->q[1];

    uint64_t ta_parent = q_ta->kick_ts;
    uint64_t frag_parent = q_3d->kick_ts;
    uint64_t ta_ts = ta_parent + 1u;
    uint64_t frag_ts = frag_parent + 1u;

    build_render_descriptors(job, js, &js->parsed_render, ta_ts, frag_ts, ordinal);

    /* Write KickEntry into TA & 3D kick rings. */
    static const uint64_t render_ev[4] = {0u, 0u, 0u, 0u};
    uint64_t ta_binds[4] = {reg_binding_word(VA_TA_DESC_LOW + 0x60u, 81u), 0u, 0u, 0u};
    uint64_t frag_binds[4] = {
        reg_binding_word(VA_FRAG_DESC_LOW + 0xa0u, 87u),
        reg_binding_word(VA_FRAG_DESC_LOW + 0xa0u + G16X_REG_ARRAY_SIZE, 16u),
        reg_binding_word(VA_FRAG_DESC_LOW + 0xa0u + 2u * G16X_REG_ARRAY_SIZE, 23u),
        reg_binding_word(VA_FRAG_DESC_LOW + 0xa0u + 3u * G16X_REG_ARRAY_SIZE, 10u),
    };
    uint8_t *ta_slot = q_ta->kick_ring.cpu + (size_t)(ta_ts & 0xffu) * G16X_KICK_STRIDE;
    uint8_t *frag_slot = q_3d->kick_ring.cpu + (size_t)(frag_ts & 0xffu) * G16X_KICK_STRIDE;

    write_kick_entry(ta_slot, G16X_QID_TA, ta_ts, ta_parent, 0u, 0u, 0, js->ta_desc_fw_va,
                     q_ta->blk_fw_va + QBLK_RECORD, 0x0cu, render_ev, ta_binds);
    write_kick_entry(frag_slot, G16X_QID_3D, frag_ts, frag_parent, G16X_QID_TA, ta_ts, 1,
                     js->frag_desc_fw_va, q_3d->blk_fw_va + QBLK_RECORD, 0x18u, render_ev,
                     frag_binds);
    clean_poc(job, ta_slot, G16X_KICK_STRIDE);
    clean_poc(job, frag_slot, G16X_KICK_STRIDE);

    int first_ta = (q_ta->installed == 0u);
    int first_3d = (q_3d->installed == 0u);

    /* Lead command InitBufferManager (tag 5) before first TA pass on V25G83/V26B123. */
    if (first_ta) {
        write_init_bm(q_ta->blk.cpu + QBLK_INIT_BM, js->context_id, 0u, js->pb_graph_fw_va,
                      gen << 8);
        append_item_ptr(q_ta, q_ta->blk_fw_va + QBLK_INIT_BM);
    }
    append_item_ptr(q_ta, js->ta_desc_fw_va);
    if (first_ta) {
        write_queue_config(q_ta->blk.cpu + QBLK_CONFIG, q_ta, AGXW_G16X_DM_TILING,
                           (uint16_t)js->context_id, 1, js->usc_ctrl_fw_va, js->scheduler_fw_va, 1,
                           js->pb_graph_fw_va, G16X_QID_3D);
        append_item_ptr(q_ta, q_ta->blk_fw_va + QBLK_CONFIG);
    }
    write_kick_announce(q_ta->blk.cpu + QBLK_ANNOUNCE, G16X_QID_TA, AGXW_G16X_DM_TILING, ta_ts);
    append_item_ptr(q_ta, q_ta->blk_fw_va + QBLK_ANNOUNCE);

    append_item_ptr(q_3d, js->frag_desc_fw_va);
    if (first_3d) {
        write_queue_config(q_3d->blk.cpu + QBLK_CONFIG, q_3d, AGXW_G16X_DM_FRAGMENT,
                           (uint16_t)js->context_id, 1, js->usc_ctrl_fw_va, js->scheduler_fw_va, 0,
                           0u, 0u);
        append_item_ptr(q_3d, q_3d->blk_fw_va + QBLK_CONFIG);
    }
    write_kick_announce(q_3d->blk.cpu + QBLK_ANNOUNCE, G16X_QID_3D, AGXW_G16X_DM_FRAGMENT, frag_ts);
    append_item_ptr(q_3d, q_3d->blk_fw_va + QBLK_ANNOUNCE);

    commit_queue_producer(job, q_3d);
    commit_queue_producer(job, q_ta);

    /* Publish fragment then tiling work slots and ring doorbells. */
    if (agxw_g16x_boot_publish_work(job->boot, AGXW_G16X_DM_FRAGMENT, G16X_PRIORITY,
                                    q_3d->blk_fw_va + QBLK_RECORD, G16X_QID_3D,
                                    (uint16_t)q_3d->item_producer, first_3d, NULL) != 0 ||
        agxw_g16x_boot_publish_work(job->boot, AGXW_G16X_DM_TILING, G16X_PRIORITY,
                                    q_ta->blk_fw_va + QBLK_RECORD, G16X_QID_TA,
                                    (uint16_t)q_ta->item_producer, first_ta, NULL) != 0)
        return AGXW_G17_JOB_ERR_FIRMWARE;

    q_ta->installed = 1u;
    q_3d->installed = 1u;
    q_ta->kick_ts = ta_ts;
    q_3d->kick_ts = frag_ts;
    q_ta->kick_count++;
    q_3d->kick_count++;

    js->gfx_generation = gen;
    js->inflight_is_compute = 0u;
    js->inflight_generation = gen;
    js->inflight_tag = tag;
    js->inflight_polls = 0u;
    job->trace.stage = AGXW_G17_JOB_STAGE_DRAW_POLL;
    return AGXW_G17_JOB_OK;
}

int agxw_g16x_job_submit_compute(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                 uint64_t tag)
{
    struct agxw_g16x_job_state *js = g16x_js(job);
    if (js == NULL || !job->published || job->faulted || payload == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    if (js->inflight_generation != 0u)
        return AGXW_G17_JOB_ERR_BUSY;

    int rc = ensure_compute_ready(job, js);
    if (rc != 0)
        return rc;
    if (agxw_g17_parse_compute_command((const uint8_t *)payload, bytes, &js->parsed_compute) != 0)
        return AGXW_G17_JOB_ERR_TRANSLATE;

    struct g16x_queue_hw *qc = &js->q[2];
    uint64_t prev_ts = qc->kick_ts;
    uint64_t ts = prev_ts + 1u;
    uint32_t gen = js->cmp_generation + 1u;

    build_compute_descriptor(job, js, &js->parsed_compute, ts, qc->kick_count);

    static const uint64_t cmp_ev[4] = {0u, 0u, 4u, 0u};
    uint64_t cmp_binds[4] = {
        reg_binding_word(VA_CMP_DESC_LOW + 0x40u, 34u),
        reg_binding_word(VA_CMP_DESC_LOW + 0x760u, 4u),
        0u,
        0u,
    };
    uint8_t *slot = qc->kick_ring.cpu + (size_t)(ts & 0xffu) * G16X_KICK_STRIDE;
    write_kick_entry(slot, G16X_QID_CMP, ts, prev_ts, 0u, 0u, 0, js->cmp_desc_fw_va,
                     qc->blk_fw_va + QBLK_RECORD, 0x08u, cmp_ev, cmp_binds);
    clean_poc(job, slot, G16X_KICK_STRIDE);

    int first = (qc->installed == 0u);
    append_item_ptr(qc, js->cmp_desc_fw_va);
    write_queue_config(qc->blk.cpu + QBLK_CONFIG, qc, AGXW_G16X_DM_COMPUTE,
                       (uint16_t)js->context_id, first, js->usc_ctrl_fw_va, js->scheduler_fw_va, 0,
                       0u, 0u);
    append_item_ptr(qc, qc->blk_fw_va + QBLK_CONFIG);
    write_kick_announce(qc->blk.cpu + QBLK_ANNOUNCE, G16X_QID_CMP, AGXW_G16X_DM_COMPUTE, ts);
    append_item_ptr(qc, qc->blk_fw_va + QBLK_ANNOUNCE);
    write_kick_predecessor(qc->blk.cpu + QBLK_PREDECESSOR, G16X_QID_CMP, prev_ts);
    append_item_ptr(qc, qc->blk_fw_va + QBLK_PREDECESSOR);

    commit_queue_producer(job, qc);
    if (agxw_g16x_boot_publish_work(job->boot, AGXW_G16X_DM_COMPUTE, G16X_PRIORITY,
                                    qc->blk_fw_va + QBLK_RECORD, G16X_QID_CMP,
                                    (uint16_t)qc->item_producer, first, NULL) != 0)
        return AGXW_G17_JOB_ERR_FIRMWARE;

    qc->installed = 1u;
    qc->kick_ts = ts;
    qc->kick_count++;
    js->cmp_generation = gen;
    js->inflight_is_compute = 1u;
    js->inflight_generation = gen;
    js->inflight_tag = tag;
    js->inflight_polls = 0u;
    job->trace.stage = AGXW_G17_JOB_STAGE_COMPUTE_POLL;
    return AGXW_G17_JOB_OK;
}

int agxw_g16x_job_service(struct agxw_g17_job *job, uint64_t *tag)
{
    struct agxw_g16x_job_state *js = g16x_js(job);
    const struct agxw_g16x_boot_state *st = agxw_g16x_state_const(job->boot);
    if (js == NULL || st == NULL)
        return AGXW_G17_JOB_ERR_STATE;

    int rc = agxw_g16x_boot_poll(job->boot);
    if (rc != 0)
        return AGXW_G17_JOB_ERR_FIRMWARE;

    /* Answer any queued TVB grow request promptly (reusing current heap). */
    struct agxw_g16x_tvb_grow_request req;
    while (agxw_g16x_boot_take_tvb_grow(job->boot, &req) != 0)
        (void)agxw_g16x_boot_reply_tvb_grow(job->boot, &req, 0);

    if (js->inflight_generation == 0u)
        return 0; /* idle */

    js->inflight_polls++;
    uint32_t expected_stamp = js->inflight_generation << 8;
    if (js->inflight_is_compute == 0u) {
        uint32_t ta_st = ld32_a(st->stamps[0].cpu, G16X_QID_TA * 4u);
        uint32_t f_st = ld32_a(st->stamps[0].cpu, G16X_QID_3D * 4u);
        uint32_t ta_done = ld32_a(js->q[0].blk.cpu, QBLK_POINTERS + G16X_PTR_DONE_OFF);
        uint32_t f_done = ld32_a(js->q[1].blk.cpu, QBLK_POINTERS + G16X_PTR_DONE_OFF);
        if (ta_st >= expected_stamp && f_st >= expected_stamp &&
            ta_done == js->q[0].item_producer && f_done == js->q[1].item_producer) {
            js->gfx_timestamps[0] = ld64_a(js->timestamps.cpu, 0x00u);
            js->gfx_timestamps[1] = ld64_a(js->timestamps.cpu, 0x08u);
            js->gfx_timestamps[2] = ld64_a(js->timestamps.cpu, 0x00u);
            js->gfx_timestamps[3] = ld64_a(js->timestamps.cpu, 0x08u);
            if (tag != NULL)
                *tag = js->inflight_tag;
            js->inflight_generation = 0u;
            job->trace.stage = AGXW_G17_JOB_STAGE_DONE;
            return 2; /* retired */
        }
    } else {
        uint32_t c_st = ld32_a(st->stamps[0].cpu, G16X_QID_CMP * 4u);
        uint32_t c_done = ld32_a(js->q[2].blk.cpu, QBLK_POINTERS + G16X_PTR_DONE_OFF);
        if (c_st >= expected_stamp && c_done == js->q[2].item_producer) {
            js->cmp_timestamps[0] = ld64_a(js->timestamps.cpu, 0x10u);
            js->cmp_timestamps[1] = ld64_a(js->timestamps.cpu, 0x18u);
            if (tag != NULL)
                *tag = js->inflight_tag;
            js->inflight_generation = 0u;
            job->trace.stage = AGXW_G17_JOB_STAGE_COMPUTE_DONE;
            return 2; /* retired */
        }
    }
    return 1; /* pending */
}

int agxw_g16x_job_recover(struct agxw_g17_job *job)
{
    struct agxw_g16x_job_state *js = g16x_js(job);
    if (js == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    int rc = agxw_g16x_boot_recover(job->boot, 1, NULL, NULL);
    if (rc != 0)
        return AGXW_G17_JOB_ERR_FIRMWARE;
    js->inflight_generation = 0u;
    return 0;
}

int agxw_g16x_job_retirement_proven(struct agxw_g17_job *job)
{
    struct agxw_g16x_job_state *js = g16x_js(job);
    return (js != NULL && js->inflight_generation == 0u) ? 1 : 0;
}

int agxw_g16x_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{
    struct agxw_g16x_job_state *js = g16x_js(job);
    if (js == NULL || generation == 0u)
        return 0;
    if (js->inflight_is_compute == 0u && js->inflight_generation == generation)
        return 0;
    return (js->gfx_generation >= generation) ? 1 : 0;
}

int agxw_g16x_job_compute_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{
    struct agxw_g16x_job_state *js = g16x_js(job);
    if (js == NULL || generation == 0u)
        return 0;
    if (js->inflight_is_compute != 0u && js->inflight_generation == generation)
        return 0;
    return (js->cmp_generation >= generation) ? 1 : 0;
}

int agxw_g16x_job_can_pipeline(const struct agxw_g17_job *job, const void *command, size_t bytes)
{
    (void)command;
    (void)bytes;
    const struct agxw_g16x_job_state *js = g16x_js_const(job);
    return (js != NULL && js->inflight_generation == 0u) ? 1 : 0;
}

int agxw_g16x_job_can_pipeline_compute(const struct agxw_g17_job *job)
{
    const struct agxw_g16x_job_state *js = g16x_js_const(job);
    return (js != NULL && js->inflight_generation == 0u) ? 1 : 0;
}

int agxw_g16x_job_can_pipeline_compute_cmd(const struct agxw_g17_job *job, const void *payload,
                                           size_t bytes)
{
    (void)payload;
    (void)bytes;
    return agxw_g16x_job_can_pipeline_compute(job);
}

int agxw_g16x_job_needs_settle(const struct agxw_g17_job *job)
{
    const struct agxw_g16x_job_state *js = g16x_js_const(job);
    return (js != NULL && js->inflight_generation != 0u) ? 1 : 0;
}

int agxw_g16x_job_tail_needs_settle(const struct agxw_g17_job *job)
{
    return agxw_g16x_job_needs_settle(job);
}

int agxw_g16x_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                  uint64_t *ta_start, uint64_t *ta_end, uint64_t *frag_start,
                                  uint64_t *frag_end)
{
    (void)generation;
    const struct agxw_g16x_job_state *js = g16x_js_const(job);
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

int agxw_g16x_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                          uint64_t *start_out, uint64_t *end_out)
{
    (void)generation;
    const struct agxw_g16x_job_state *js = g16x_js_const(job);
    if (js == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    if (start_out)
        *start_out = js->cmp_timestamps[0];
    if (end_out)
        *end_out = js->cmp_timestamps[1];
    return 0;
}

int agxw_g16x_job_handoff_ready(struct agxw_g17_job *job)
{
    return agxw_g16x_job_retirement_proven(job);
}

uint32_t agxw_g16x_job_collect_objects(struct agxw_g17_job *job,
                                       const struct agxw_g17_job_object **out, uint32_t capacity)
{
    struct agxw_g16x_job_state *js = g16x_js(job);
    if (js == NULL || out == NULL)
        return 0u;
    uint32_t n = js->user_obj_count < capacity ? js->user_obj_count : capacity;
    for (uint32_t i = 0u; i < n; i++)
        out[i] = &js->user_objs[i];
    return n;
}

int agxw_g16x_job_scrub(struct agxw_g17_job *job)
{
    struct agxw_g16x_job_state *js = g16x_js(job);
    if (js == NULL || js->inflight_generation != 0u)
        return AGXW_G17_JOB_ERR_BUSY;
    memset(js->target_deflake.cpu, 0, (size_t)js->target_deflake.bytes);
    clean_poc(job, js->target_deflake.cpu, (size_t)js->target_deflake.bytes);
    return 0;
}

int agxw_g16x_job_rebind_ex(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                            uint32_t flags)
{
    (void)flags;
    struct agxw_g16x_job_state *js = g16x_js(job);
    if (js == NULL || vm == NULL || js->inflight_generation != 0u)
        return AGXW_G17_JOB_ERR_BUSY;
    js->mapped_vm = vm->mapper;
    js->context_id = vm->context != 0u ? vm->context : AGXW_G17_JOB_CONTEXT;
    js->context_gen++;
    job->vm = vm->mapper;
    job->context = js->context_id;
    job->vm_ttb[0] = vm->ttb0;
    job->vm_ttb[1] = vm->ttb1;
    job->external_vm = (vm->mapper != NULL) ? 1u : 0u;
    if (js->mapped_vm != NULL) {
        struct ntasi_agx_uat_prot uprot = prot_user_rw();
        for (uint32_t i = 0u; i < js->user_obj_count; i++) {
            const struct agxw_g17_job_object *o = &js->user_objs[i];
            if (map_range(job, js->mapped_vm, o->va, o->memory.physical, o->bytes, &uprot) != 0)
                return AGXW_G17_JOB_ERR_MAPPING;
        }
        if (map_range(job, js->mapped_vm, VA_PB_PAGE_LIST_LOW, js->pb_graph.physical + 0x8000u,
                      0x10000u, &uprot) != 0)
            return AGXW_G17_JOB_ERR_MAPPING;
    }
    return 0;
}

int agxw_g16x_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm)
{
    return agxw_g16x_job_rebind_ex(job, vm, 0u);
}

int agxw_g16x_job_ta_split_ready_at(const struct agxw_g17_job *job, uint32_t expected_outer_head)
{
    (void)job;
    (void)expected_outer_head;
    return 0;
}

void agxw_g16x_job_stall_progress(struct agxw_g17_job *job, int snapshot_trace,
                                  struct agxw_g17_stall_progress *out)
{
    (void)snapshot_trace;
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    struct agxw_g16x_job_state *js = g16x_js(job);
    if (js == NULL)
        return;
    out->stage = job->trace.stage;
    out->generation = js->inflight_generation != 0u ? js->inflight_generation : js->gfx_generation;
    out->faulted = job->faulted || job->boot->faulted;
    out->polls = js->inflight_polls;
    out->inner[0] = ld32_a(js->q[0].blk.cpu, QBLK_POINTERS + G16X_PTR_DONE_OFF);
    out->inner[1] = ld32_a(js->q[0].blk.cpu, QBLK_POINTERS + G16X_PTR_UNK30_OFF);
    out->inner[2] = ld32_a(js->q[0].blk.cpu, QBLK_POINTERS + G16X_PTR_PRODUCER_OFF);
    out->inner[3] = ld32_a(js->q[1].blk.cpu, QBLK_POINTERS + G16X_PTR_DONE_OFF);
    out->inner[4] = ld32_a(js->q[1].blk.cpu, QBLK_POINTERS + G16X_PTR_UNK30_OFF);
    out->inner[5] = ld32_a(js->q[1].blk.cpu, QBLK_POINTERS + G16X_PTR_PRODUCER_OFF);
    out->inner_head = js->q[1].item_producer;
    out->signalled = job->boot->signalled[0];
}
