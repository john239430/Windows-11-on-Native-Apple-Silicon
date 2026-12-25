/* SPDX-License-Identifier: MIT */
/*
 * J313 (T8103, Apple M1 G13G, macOS 27.2.1 / 26B131 / RTKit v12)
 * render & compute job engine, WDK-free and polled.
 *
 * Byte-verified against public Linux origin/main (e5ba1cbb1dd9, GPL-2.0-only OR
 * MIT, MIT option used):
 *   - drivers/gpu/drm/asahi/g14_v27_2.rs
 *   - drivers/gpu/drm/asahi/g14_v27_2_abi.rs
 *   - drivers/gpu/drm/asahi/g14_v27_2_render.rs
 *   - drivers/gpu/drm/asahi/gpu/v27_2.rs
 *   - drivers/gpu/drm/asahi/queue/render.rs
 *   - drivers/gpu/drm/asahi/buffer.rs
 *   - drivers/gpu/drm/asahi/hw/t8103.rs
 */
#include "agxw_g14_v27_2_job.h"
#include "agxw_g14_v27_2_abi.h"
#include "agxw_g14_v27_2_boot.h"
#include "agxw_profile.h"

#include <string.h>

/* ---- Constants --------------------------------------------------------------------- */

#define PAGE_SIZE UINT64_C(0x4000)
#define CHUNK_2M UINT64_C(0x200000)
#define CHUNK_4M UINT64_C(0x400000)

#define G14V27_DRIVER_START UINT64_C(0x7f80000000)
#define G14V27_DRIVER_END UINT64_C(0x7fe0000000)
#define G14V27_DEFAULT_USC_BASE UINT64_C(0x1100000000)
#define G14V27_T8103_TILING_CONTROL UINT32_C(0xa041)

/* Parameter Buffer (TVB): 128 KiB blocks (4 x 32 KiB pages), lean 8 MiB initial
 * allocation growing lazily in 4 MiB (32-block) chunks up to 96 MiB on 8 GiB J313. */
#define G14V27_PB_PAGE_SHIFT 15u
#define G14V27_PB_PAGES_PER_BLOCK 4u
#define G14V27_PB_BLOCK_BYTES UINT32_C(0x20000)
#define G14V27_PB_BLOCKS_PER_CHUNK 32u /* 4 MiB / 128 KiB */
#define G14V27_PB_INIT_CHUNKS 2u       /* 8 MiB = 64 blocks */
#define G14V27_PB_MAX_CHUNKS 24u       /* 96 MiB = 768 blocks */
#define G14V27_PB_MAX_BLOCKS 2048u
#define G14V27_PB_MAX_PAGES (G14V27_PB_MAX_BLOCKS * G14V27_PB_PAGES_PER_BLOCK)
#define G14V27_PB_MAX_LINEAR_PAGES (G14V27_PB_MAX_PAGES / 3u)
#define G14V27_PB_PAGE_LIST_BYTES (G14V27_PB_MAX_PAGES * 4u)   /* 0x8000 */
#define G14V27_PB_BLOCK_LIST_BYTES (G14V27_PB_MAX_BLOCKS * 8u) /* 0x4000 */

/* Render & compute unit budgets (lean footprint ~33 MiB total initial on 8 GiB J313). */
#define G14V27_RENDER_UNITS 4u
#define G14V27_RENDER_MAX_INFLIGHT 2u /* Linux RENDER_DATA_MASTERS = 2 */
#define G14V27_TPC_MAX_CHUNKS 4u      /* up to 16 MiB (4 x 4 MiB) per unit (multi-cluster G13X/G14X) */
#define G14V27_TPC_MAX_BYTES (G14V27_TPC_MAX_CHUNKS * CHUNK_4M)
#define G14V27_TILEMAP_MAX_CHUNKS 4u  /* up to 8 MiB (4 x 2 MiB) per unit */
#define G14V27_TILEMAP_MAX_BYTES (G14V27_TILEMAP_MAX_CHUNKS * CHUNK_2M)
#define G14V27_RSCRATCH_BYTES UINT64_C(0x10000) /* 64 KiB per render unit */
#define G14V27_COMPUTE_UNITS 8u
#define G14V27_CPREEMPT_BYTES UINT64_C(0x10000) /* 64 KiB >= 0x7f80 + 0x20 */
#define G14V27_ORDER_RING 64u

/* Offsets inside each render unit's 64 KiB scratch buffer. */
#define RSCRATCH_USER_BUF_OFF UINT64_C(0x0000)  /* 0x80 B (single-cluster) */
#define RSCRATCH_HEAPMETA_OFF UINT64_C(0x1000)  /* 0x200 B */
#define RSCRATCH_LAYERMETA_OFF UINT64_C(0x1200) /* 0x100 B */
#define RSCRATCH_PREEMPT1_OFF UINT64_C(0x2000)  /* 0x540 B */
#define RSCRATCH_PREEMPT2_OFF UINT64_C(0x3000)  /* 0x280 B */
#define RSCRATCH_PREEMPT3_OFF UINT64_C(0x3800)  /* 0x20 B */
#define RSCRATCH_AUX_FB_OFF UINT64_C(0x4000)    /* 0x8000 B (32 KiB) */

/* Client-VM VA placements strictly inside [G14V27_DRIVER_START, G14V27_DRIVER_END). */
#define VA_PB_HEAP(i) (G14V27_DRIVER_START + (uint64_t)(i) * CHUNK_4M)
#define VA_TPC(k, c) \
    (UINT64_C(0x7f90000000) + (uint64_t)(k) * UINT64_C(0x01000000) + (uint64_t)(c) * CHUNK_4M)
#define VA_TILEMAP(k, c) \
    (UINT64_C(0x7fa0000000) + (uint64_t)(k) * UINT64_C(0x01000000) + (uint64_t)(c) * CHUNK_2M)
#define VA_RSCRATCH(k) (UINT64_C(0x7fb0000000) + (uint64_t)(k) * UINT64_C(0x20000))
#define VA_CPREEMPT(k) (UINT64_C(0x7fb8000000) + (uint64_t)(k) * UINT64_C(0x80000))

_Static_assert(VA_PB_HEAP(G14V27_PB_MAX_CHUNKS) <= VA_TPC(0, 0),
               "J313 PB heap must not overlap TPC");
_Static_assert(VA_TPC(G14V27_RENDER_UNITS - 1u, G14V27_TPC_MAX_CHUNKS) <= VA_TILEMAP(0, 0),
               "J313 TPC must not overlap tilemap");
_Static_assert(VA_TILEMAP(G14V27_RENDER_UNITS - 1u, G14V27_TILEMAP_MAX_CHUNKS) <= VA_RSCRATCH(0),
               "J313 tilemap must not overlap render scratch");
_Static_assert(VA_RSCRATCH(G14V27_RENDER_UNITS) <= VA_CPREEMPT(0),
               "J313 render scratch must not overlap compute preempt");
_Static_assert(VA_CPREEMPT(G14V27_COMPUTE_UNITS) <= G14V27_DRIVER_END,
               "J313 driver VAs must stay inside AGXW_J313_DRIVER_END");
_Static_assert(G14V27_PB_MAX_CHUNKS +
                       G14V27_RENDER_UNITS *
                           (G14V27_TPC_MAX_CHUNKS + G14V27_TILEMAP_MAX_CHUNKS + 1u) +
                       G14V27_COMPUTE_UNITS <=
                   AGXW_G17_JOB_MAX_USER_OBJECTS,
               "J313 user objects fit AGXW_G17_JOB_MAX_USER_OBJECTS");

/* Admitted UAPI flags for G13G 27.2. */
#define G14V27_RENDER_FRAGMENT_BARRIERS (1u << 20)
#define G14V27_RENDER_ADMITTED_FLAGS                                                              \
    (AGXW_G17_RENDER_VERTEX_SCRATCH | AGXW_G17_RENDER_PROCESS_EMPTY_TILES |                       \
     AGXW_G17_RENDER_NO_VERTEX_CLUSTERING | AGXW_G17_RENDER_RSRC_SPEC_HI |                        \
     AGXW_G17_RENDER_FRAGMENT_DEPENDENCY | AGXW_G17_RENDER_FRAGMENT_DEPENDENCY_COMPUTE |          \
     AGXW_G17_RENDER_DBIAS_IS_INT | AGXW_G17_RENDER_FEW_PRIMITIVES |                              \
     G14V27_RENDER_FRAGMENT_BARRIERS)
#define G14V27_COMPUTE_AS_BUILD (1u << 2)
#define G14V27_COMPUTE_ADMITTED_FLAGS                                                             \
    (AGXW_G17_COMPUTE_ADMITTED_FLAGS | G14V27_COMPUTE_AS_BUILD)

/* Timeouts in microseconds (matching J813/J516c/Linux). */
#define FIRST_RENDER_TIMEOUT_US UINT64_C(200000000)
#define NEXT_RENDER_TIMEOUT_US UINT64_C(30000000)
#define COMPUTE_TIMEOUT_US UINT64_C(30000000)
#define RECOVER_TOTAL_US UINT64_C(15000000)
#define RECOVER_IDLE_SETTLE_US UINT64_C(20000)
#define RECOVER_MIN_HALTS 8u
#define RECOVER_MAX_HALTS 32u

#define G14V27_BUFOP_NONE 0u
#define G14V27_BUFOP_REBUILD 1u
#define G14V27_BUFOP_GROW 2u

/* Must match AgxwG17rObjectProt in km/AppleAgxWddmUnifiedRender.c (LEAF_NC). */
static const struct ntasi_agx_uat_prot g14v27_user_prot = {1u, 2u, 1u, 0u, 2u, 0u, 1u};

/* ---- State structures -------------------------------------------------------------- */

struct g14v27_tile_info {
    uint32_t tiles_x;
    uint32_t tiles_y;
    uint32_t tiles;
    uint32_t utile_width;
    uint32_t utile_height;
    uint32_t tiles_per_mtile_x;
    uint32_t tiles_per_mtile_y;
    uint32_t utiles_per_mtile_x;
    uint32_t utiles_per_mtile_y;
    uint32_t tilemap_size;
    uint32_t tpc_size;
    uint32_t layermeta_size;
    uint32_t min_tvb_blocks;
    uint32_t tib_blocks;
    uint32_t samples_log2;
    struct agxw_g14v27_tiling_params params;
};

struct g14v27_render_unit {
    struct agxw_g17_job_object tpc[G14V27_TPC_MAX_CHUNKS];
    struct agxw_g17_job_object tilemap[G14V27_TILEMAP_MAX_CHUNKS];
    struct agxw_g17_job_object scratch;
    struct agxw_g14v27_fw_obj scene27;
    struct agxw_g14v27_fw_obj control_word; /* G14X GPU/FW shared TA control word (0x40 B) */
    uint32_t tpc_chunks;
    uint32_t tilemap_chunks;
    uint64_t tpc_dirty;
    uint64_t tilemap_dirty;
    uint64_t last_ttb0;
    uint8_t clean;
    uint8_t pad[7];
};

struct g14v27_compute_unit {
    struct agxw_g17_job_object preempt;
    uint64_t last_ttb0;
    uint8_t scrubbed;
    uint8_t pad[7];
};

struct g14v27_inflight_render {
    uint32_t generation;
    uint32_t unit;
    uint32_t order_idx;
    uint32_t ta_slot;
    uint32_t fs_slot;
    uint32_t ta_stamp;
    uint32_t fs_stamp;
    uint32_t ta_target;
    uint32_t fs_target;
    uint32_t polls;
    uint8_t fs_published;
    uint8_t pad[3];
    uint64_t fs_work[2]; /* pending [own_barrier_va, fs_cmd_va] when pipelined */
    uint64_t tag;
    uint64_t since;
};

struct g14v27_inflight_compute {
    uint32_t generation;
    uint32_t unit;
    uint32_t order_idx;
    uint32_t cp_slot;
    uint32_t cp_stamp;
    uint32_t cp_target;
    uint32_t polls;
    uint32_t pad;
    uint64_t cs_base;
    uint64_t cs_end;
    uint64_t tag;
    uint64_t since;
};

struct g14v27_r_ts_entry {
    uint32_t gen;
    uint32_t pad;
    uint64_t ts[4];
};

struct g14v27_cp_ts_entry {
    uint32_t gen;
    uint32_t pad;
    uint64_t ts[2];
};

struct agxw_g14v27_job_state {
    struct agxw_g17_job_memory self_mem;

    /* Firmware-half parameter buffer metadata (G14V27_ARENA_GPU / SHARED). */
    struct agxw_g14v27_fw_obj pb_page_list;
    struct agxw_g14v27_fw_obj pb_block_list;
    struct agxw_g14v27_fw_obj pb_block_ctl;
    struct agxw_g14v27_fw_obj pb_counter;
    struct agxw_g14v27_fw_obj pb_stats;
    struct agxw_g14v27_fw_obj pb_kbuf;
    struct agxw_g14v27_fw_obj pb_render_info;

    /* Client-VM objects. */
    struct agxw_g17_job_object pb_heap[G14V27_PB_MAX_CHUNKS];
    uint32_t pb_chunks;
    uint32_t pb_blocks;
    uint32_t pb_published_blocks;
    uint32_t pb_counter_val;
    uint8_t pb_initialized;
    uint8_t has_cached_render;
    uint8_t inflight_is_compute;
    uint8_t last_submitted_is_compute;

    struct g14v27_render_unit render[G14V27_RENDER_UNITS];
    struct g14v27_compute_unit compute[G14V27_COMPUTE_UNITS];

    const struct agxw_g17_job_object *all_objects[AGXW_G17_JOB_MAX_USER_OBJECTS];
    uint32_t all_object_count;
    uint32_t next_render_unit;
    uint32_t next_compute_unit;

    /* Current context USC execution base (set per submit by UnifiedRender). */
    uint64_t usc_base;

    /* Command sequence & submission counters. */
    uint64_t sequence;
    uint32_t draw_ordinal;
    uint32_t compute_ordinal;
    uint32_t last_ta_stamp;
    uint32_t last_fs_stamp;
    uint32_t last_cp_stamp;
    uint32_t abandoned_drain_ok;

    /* Active in-flight render & compute FIFOs + unified order ring. */
    struct g14v27_inflight_render inflight[G14V27_RENDER_MAX_INFLIGHT];
    uint32_t inflight_head;
    uint32_t inflight_count;

    struct g14v27_inflight_compute cp_inflight[G14V27_COMPUTE_UNITS];
    uint32_t cp_inflight_head;
    uint32_t cp_inflight_count;

    uint32_t order_head;
    uint32_t order_count;
    uint8_t order_is_compute[G14V27_ORDER_RING];
    uint8_t order_done[G14V27_ORDER_RING];
    uint32_t order_gen[G14V27_ORDER_RING];
    uint64_t order_tag[G14V27_ORDER_RING];

    struct g14v27_r_ts_entry r_ts_cache[64];
    struct g14v27_cp_ts_entry cp_ts_cache[64];

    /* Cached render command (for command == NULL replay path). */
    struct agxw_g17_render_command cached_render;
};

/* ---- Low-level helpers ------------------------------------------------------------- */

static void st16(uint8_t *p, size_t off, uint16_t v)
{
    p[off + 0u] = (uint8_t)v;
    p[off + 1u] = (uint8_t)(v >> 8);
}

static void st32(uint8_t *p, size_t off, uint32_t v)
{
    p[off + 0u] = (uint8_t)v;
    p[off + 1u] = (uint8_t)(v >> 8);
    p[off + 2u] = (uint8_t)(v >> 16);
    p[off + 3u] = (uint8_t)(v >> 24);
}

static void st64(uint8_t *p, size_t off, uint64_t v)
{
    st32(p, off, (uint32_t)v);
    st32(p, off + 4u, (uint32_t)(v >> 32));
}

static uint32_t align_up32(uint32_t v, uint32_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

static uint32_t div_ceil32(uint32_t a, uint32_t b)
{
    return (a + b - 1u) / b;
}

static uint64_t align_page(uint64_t n)
{
    return (n + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
}

static int bytes_all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
    {
        if (p[i] != 0u)
            return 0;
    }
    return 1;
}

static void mem_barrier(struct agxw_g17_boot *b)
{
    if (b != NULL && b->ops.barrier != NULL)
        b->ops.barrier(b->ops.context);
}

static void clean_poc(struct agxw_g17_boot *b, const void *ptr, size_t bytes)
{
    if (b != NULL && b->ops.clean_poc != NULL && ptr != NULL && bytes != 0u)
        b->ops.clean_poc(b->ops.context, ptr, bytes);
}

static uint64_t now_counter(struct agxw_g17_boot *b)
{
    if (b != NULL && b->ops.counter != NULL)
        return b->ops.counter(b->ops.context);
    return 0u;
}

static int deadline_expired(struct agxw_g17_boot *b, uint64_t since, uint64_t budget_us,
                            uint32_t polls, uint32_t fallback_polls)
{
    if (b != NULL && b->ops.counter != NULL && b->ticks_per_us != 0u)
    {
        uint64_t elapsed = b->ops.counter(b->ops.context) - since;
        uint64_t limit = budget_us * (uint64_t)b->ticks_per_us;
        if (limit == 0u)
            limit = 1u;
        return elapsed >= limit;
    }
    return polls >= fallback_polls;
}

static int stamp_reached(uint32_t current, uint32_t want)
{
    return (int32_t)(current - want) >= 0;
}

static void job_fault(struct agxw_g17_job *job, enum agxw_g17_job_stage stage, int status,
                      uint64_t detail)
{
    if (job == NULL)
        return;
    job->trace.stage = (uint32_t)stage;
    if (job->trace.failed_stage == 0u)
    {
        job->trace.failed_stage = (uint32_t)stage;
        job->trace.status = status;
        job->trace.detail = detail;
    }
    job->faulted = 1u;
    job->trace.faulted = 1u;
    if (job->boot != NULL && !job->boot->faulted)
        agxw_g14_v27_2_boot_fault(job->boot, status, detail);
}

/* ---- Allocation & client-VM mapping helpers ---------------------------------------- */

static int alloc_job_mem(struct agxw_g17_job *job, uint32_t purpose, uint64_t bytes,
                         struct agxw_g17_job_memory *out)
{
    uint64_t aligned = align_page(bytes);
    int st;
    memset(out, 0, sizeof(*out));
    if (job->ops.allocate == NULL)
        return AGXW_G17_JOB_ERR_ALLOCATION;
    st = job->ops.allocate(job->ops.context, purpose, aligned, out);
    if (st != 0 || out->cpu == NULL || out->physical == 0u || out->bytes < aligned)
        return AGXW_G17_JOB_ERR_ALLOCATION;
    if ((job->ops.flags & AGXW_G17_JOB_ZEROED) == 0u)
        memset(out->cpu, 0, (size_t)aligned);
    clean_poc(job->boot, out->cpu, (size_t)aligned);
    job->trace.allocations++;
    job->trace.allocated_bytes += aligned;
    return 0;
}

static int map_user_obj_into(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                             const struct agxw_g17_job_object *obj, int allow_aliased)
{
    const struct agxw_g14v27_boot_state *bs =
        (job != NULL && job->boot != NULL)
            ? (const struct agxw_g14v27_boot_state *)job->boot->g14
            : NULL;
    const struct ntasi_agx_uat_params geometry = {
        39u, (uint8_t)((bs != NULL && bs->chip != NULL) ? bs->chip->uat_oas : 40u),
    };
    uint32_t pages = (uint32_t)(obj->bytes / PAGE_SIZE);
    int st;

    if (job == NULL || mapper == NULL || obj->va == 0u || pages == 0u ||
        pages > AGXW_G17_JOB_JOURNAL || obj->memory.physical == 0u)
        return AGXW_G17_JOB_ERR_MAPPING;

    for (uint32_t p = 0u; p < pages; p++)
        job->pages[p] = obj->memory.physical + (uint64_t)p * PAGE_SIZE;

    if (allow_aliased)
    {
        int all_match = 1;
        for (uint32_t p = 0u; p < pages; p++)
        {
            uint64_t va = obj->va + (uint64_t)p * PAGE_SIZE;
            uint64_t pa = 0u, pte = 0u, expected_pte = 0u;
            if (ntasi_agx_uat_pte_encode(&geometry, job->pages[p], &g14v27_user_prot,
                                         &expected_pte) != 0)
                return AGXW_G17_JOB_ERR_MAPPING;
            if (agxw_kernel_uat_translate(mapper, va, &pa, &pte) != AGXW_KERNEL_UAT_OK ||
                pa != job->pages[p] || pte != expected_pte)
            {
                all_match = 0;
                break;
            }
        }
        if (all_match)
        {
            if (agxw_kernel_uat_adopt_mapping(mapper, obj->va, pages) != 0)
                return AGXW_G17_JOB_ERR_MAPPING;
            return 0;
        }
    }

    st = agxw_kernel_uat_map_pages(mapper, obj->va, job->pages, pages, &g14v27_user_prot,
                                   job->journal, pages);
    if (st == AGXW_KERNEL_UAT_ERR_CONFLICT && allow_aliased)
    {
        st = agxw_kernel_uat_adopt_mapping(mapper, obj->va, pages);
        if (st == 0)
            st = agxw_kernel_uat_reconcile_pages(mapper, obj->va, job->pages, pages,
                                                 &g14v27_user_prot, job->journal, pages);
    }
    if (st != 0)
        return AGXW_G17_JOB_ERR_MAPPING;
    return 0;
}

static int register_user_obj(struct agxw_g17_job *job, struct agxw_g14v27_job_state *gs,
                             struct agxw_g17_job_object *obj, uint32_t purpose, uint64_t va,
                             uint64_t bytes)
{
    int st;
    if (gs->all_object_count >= AGXW_G17_JOB_MAX_USER_OBJECTS)
        return AGXW_G17_JOB_ERR_ALLOCATION;
    memset(obj, 0, sizeof(*obj));
    st = alloc_job_mem(job, purpose, bytes, &obj->memory);
    if (st != 0)
        return st;
    obj->va = va;
    obj->bytes = align_page(bytes);
    obj->guards = 0u;
    obj->flags = 0u;
    st = map_user_obj_into(job, job->vm, obj, 0);
    if (st != 0)
        return st;
    obj->mapped = 1u;
    gs->all_objects[gs->all_object_count++] = obj;
    return 0;
}

static int check_range(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper, uint64_t va,
                       uint64_t size, int write)
{
    const uint64_t vm_end = (UINT64_C(1) << 39) - UINT64_C(0x8000);
    uint64_t cur, end;
    if (size == 0u || va > UINT64_MAX - size)
        return 0;
    if (j != NULL && j->vm_covers != NULL)
        return j->vm_covers(j->vm_covers_context, va, size, write) != 0;
    if (mapper == NULL || va < PAGE_SIZE || va >= vm_end || size > vm_end - va)
        return 0;
    cur = va & ~(PAGE_SIZE - 1u);
    end = align_page(va + size);
    if (end < cur || end > vm_end + PAGE_SIZE)
        return 0;
    while (cur < end)
    {
        uint64_t pa = 0u, pte = 0u;
        if (agxw_kernel_uat_translate(mapper, cur, &pa, &pte) != AGXW_KERNEL_UAT_OK ||
            ((pte >> 6) & 3u) != 2u || ((pte >> 55) & 1u) == 0u || ((pte >> 11) & 1u) == 0u)
            return 0;
        if (write && ((pte >> 54) & 1u) == 0u && ((pte >> 53) & 1u) == 0u)
            return 0;
        cur += PAGE_SIZE;
    }
    return 1;
}

/* ---- Parameter Buffer (TVB) management --------------------------------------------- */

static inline int g14j_is_x(const struct agxw_g14v27_boot_state *bs)
{
    return (bs != NULL && bs->chip != NULL && bs->chip->is_g14x != 0u) ? 1 : 0;
}

static void write_render_info(struct agxw_g17_boot *b, struct agxw_g14v27_job_state *gs)
{
    const struct agxw_g14v27_boot_state *bs =
        (b != NULL) ? (const struct agxw_g14v27_boot_state *)b->g14 : NULL;
    size_t sh = g14j_is_x(bs) ? 4u : 0u;
    uint8_t *info = gs->pb_render_info.buf.cpu;
    memset(info, 0, G14V27_RENDER_INFO_BYTES);
    /* G14G vs G14X render_info layout (g14_v27_2_abi.rs:1451, shift +4 from 0x0c onward). */
    st32(info, 0x08u, 0u); /* slot 0 */
    st64(info, 0x18u + sh, gs->pb_page_list.va);
    st64(info, 0x20u + sh, gs->pb_page_list.va);
    st32(info, 0x28u + sh, G14V27_PB_PAGE_LIST_BYTES);
    st32(info, 0x30u + sh, G14V27_PB_MAX_BLOCKS);
    st64(info, 0x3cu + sh, gs->pb_block_list.va);
    st64(info, 0x44u + sh, gs->pb_block_ctl.va);
    st32(info, 0x4cu + sh, UINT32_MAX);
    st32(info, 0x50u + sh, G14V27_PB_BLOCK_BYTES);
    st64(info, 0x5cu + sh, gs->pb_counter.va);
    st32(info, 0x74u + sh, G14V27_PB_MAX_PAGES);
    st32(info, 0x78u + sh, G14V27_PB_MAX_LINEAR_PAGES);
    clean_poc(b, info, G14V27_RENDER_INFO_BYTES);
    mem_barrier(b);
}

static int pb_grow_chunks(struct agxw_g17_job *job, struct agxw_g14v27_job_state *gs,
                          uint32_t target_chunks)
{
    uint8_t *blist = gs->pb_block_list.buf.cpu;
    uint8_t *bctl = gs->pb_block_ctl.buf.cpu;
    uint32_t old_blocks = gs->pb_blocks;

    if (target_chunks > G14V27_PB_MAX_CHUNKS)
        target_chunks = G14V27_PB_MAX_CHUNKS;
    if (target_chunks <= gs->pb_chunks)
        return 0;

    agxw_kernel_uat_batch_begin(job->vm);
    while (gs->pb_chunks < target_chunks)
    {
        uint32_t ci = gs->pb_chunks;
        uint64_t va = VA_PB_HEAP(ci);
        int st = register_user_obj(job, gs, &gs->pb_heap[ci], AGXW_G17_JOB_MEM_PARAMETER, va,
                                   CHUNK_4M);
        if (st != 0)
        {
            agxw_kernel_uat_batch_end(job->vm);
            return st;
        }
        for (uint32_t b = 0u; b < G14V27_PB_BLOCKS_PER_CHUNK; b++)
        {
            uint32_t bi = gs->pb_blocks + b;
            uint64_t blk_va = va + (uint64_t)b * (uint64_t)G14V27_PB_BLOCK_BYTES;
            uint32_t page_num = (uint32_t)(blk_va >> G14V27_PB_PAGE_SHIFT);
            st32(blist, (size_t)(2u * bi) * 4u, page_num);
            st32(blist, (size_t)(2u * bi + 1u) * 4u, 0u);
        }
        gs->pb_chunks++;
        gs->pb_blocks += G14V27_PB_BLOCKS_PER_CHUNK;
    }
    agxw_kernel_uat_batch_end(job->vm);

    clean_poc(job->boot, blist + (size_t)(2u * old_blocks) * 4u,
              (size_t)(2u * (gs->pb_blocks - old_blocks)) * 4u);
    mem_barrier(job->boot);

    st32(bctl, 0x00u, gs->pb_blocks);
    st32(bctl, 0x04u, gs->pb_blocks);
    clean_poc(job->boot, bctl, 0x40u);
    mem_barrier(job->boot);
    agxw_g17_boot_invalidate_asid(job->boot, job->context);
    return 0;
}

static int pb_ensure_blocks(struct agxw_g17_job *job, struct agxw_g14v27_job_state *gs,
                            uint32_t need_blocks)
{
    uint32_t need_chunks;
    if (need_blocks <= gs->pb_blocks)
        return 0;
    need_chunks = div_ceil32(need_blocks, G14V27_PB_BLOCKS_PER_CHUNK);
    if (need_chunks > G14V27_PB_MAX_CHUNKS)
        need_chunks = G14V27_PB_MAX_CHUNKS;
    return pb_grow_chunks(job, gs, need_chunks);
}

/* Synchronous GrowTVB callback invoked by agxw_g14_v27_2_boot_poll on event kind 6.
 * Returns 1 if backing grew (status=0 reply), 0 if at capacity (status=1 -> partial render). */
static int g14v27_grow_tvb_cb(void *ctx, uint32_t vm_slot, uint32_t buffer_slot)
{
    struct agxw_g17_job *job = (struct agxw_g17_job *)ctx;
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    (void)vm_slot;
    (void)buffer_slot;
    if (job == NULL || gs == NULL || gs->pb_chunks >= G14V27_PB_MAX_CHUNKS)
        return 0;
    if (pb_grow_chunks(job, gs, gs->pb_chunks + 1u) != 0)
        return 0;
    gs->pb_published_blocks = gs->pb_blocks;
    return 1;
}

/* ---- Tiling parameters & UAPI validation ------------------------------------------- */

static int g14v27_compute_tiling(const struct agxw_g17_render_command *r,
                                 uint32_t clusters,
                                 struct g14v27_tile_info *out)
{
    uint32_t w, h, layers, uw, uh, samples_log2;
    uint32_t upt_x, upt_y, upt, tiles_x, tiles_y, tiles;
    uint32_t tpm_x, tpm_y, tpm, rgn_size, tpc_stride;
    uint64_t tm_bytes, tpc_bytes;
    uint32_t pixels_per_utile, tib_blocks, min_tvb;

    if (clusters == 0u)
        clusters = 1u;

    if (r->width == 0u || r->height == 0u || r->width > 16384u || r->height > 16384u)
        return AGXW_G17_TRANSLATE_DIMENSIONS;
    if (r->layers == 0u || r->layers > 2048u)
        return AGXW_G17_TRANSLATE_LAYERS;

    uw = r->utile_width;
    uh = r->utile_height;
    if (!((uw == 32u && uh == 32u) || (uw == 32u && uh == 16u) || (uw == 16u && uh == 16u)))
        return AGXW_G17_TRANSLATE_UTILE_DIMENSIONS;

    if (r->samples == 1u)
        samples_log2 = 0u;
    else if (r->samples == 2u)
        samples_log2 = 1u;
    else if (r->samples == 4u)
        samples_log2 = 2u;
    else
        return AGXW_G17_TRANSLATE_SAMPLES;

    pixels_per_utile = uw * uh;
    if (r->sample_size > 128u)
        return AGXW_G17_TRANSLATE_TILEBUFFER_SIZE;
    tib_blocks = div_ceil32((uint32_t)r->sample_size * (pixels_per_utile << samples_log2), 2048u);
    if (tib_blocks > AGXW_G17_JOB_TIB_BLOCKS_MAX)
        return AGXW_G17_TRANSLATE_TILEBUFFER_SIZE;

    w = r->width;
    h = r->height;
    layers = r->layers;
    upt_x = 32u / uw;
    upt_y = 32u / uh;
    upt = upt_x * upt_y;

    tiles_x = div_ceil32(w, 32u);
    tiles_y = div_ceil32(h, 32u);
    tiles = tiles_x * tiles_y;

    tpm_x = align_up32(div_ceil32(tiles_x, 4u), 4u);
    tpm_y = align_up32(div_ceil32(tiles_y, 4u), 4u);
    tpm = tpm_x * tpm_y;

    rgn_size = align_up32(5u * tpm * upt, 4u) / 4u;
    tm_bytes = (uint64_t)4u * (uint64_t)rgn_size * 16u * (uint64_t)layers;

    tpc_stride = (8u * upt * tpm) / 4u;
    tpc_bytes = (uint64_t)4u * (uint64_t)tpc_stride * 16u * (uint64_t)layers * (uint64_t)clusters;

    if (tm_bytes > G14V27_TILEMAP_MAX_BYTES || tpc_bytes > G14V27_TPC_MAX_BYTES)
        return AGXW_G17_TRANSLATE_DIMENSIONS;

    min_tvb = align_up32(div_ceil32(tiles, 128u), 8u);
    if (clusters > 1u && min_tvb < 7u + 2u * layers)
        min_tvb = 7u + 2u * layers;
    if (min_tvb == 0u)
        min_tvb = 8u;

    memset(out, 0, sizeof(*out));
    out->tiles_x = tiles_x;
    out->tiles_y = tiles_y;
    out->tiles = tiles;
    out->utile_width = uw;
    out->utile_height = uh;
    out->tiles_per_mtile_x = tpm_x;
    out->tiles_per_mtile_y = tpm_y;
    out->utiles_per_mtile_x = tpm_x * upt_x;
    out->utiles_per_mtile_y = tpm_y * upt_y;
    out->tilemap_size = (uint32_t)tm_bytes;
    out->tpc_size = (uint32_t)tpc_bytes;
    out->layermeta_size = (layers > 1u) ? 0x100u : 0u;
    out->min_tvb_blocks = min_tvb;
    out->tib_blocks = tib_blocks;
    out->samples_log2 = samples_log2;

    out->params.rgn_size = rgn_size;
    out->params.unk_4 = 0x88u;
    out->params.ppp_ctrl = r->ppp_control;
    out->params.x_max = (uint16_t)(w - 1u);
    out->params.y_max = (uint16_t)(h - 1u);
    out->params.te_screen = ((tiles_y - 1u) << 12) | (tiles_x - 1u);
    out->params.te_mtile1 = (3u * tpm_x) | ((2u * tpm_x) << 9) | (tpm_x << 18);
    out->params.te_mtile2 = (3u * tpm_y) | ((2u * tpm_y) << 9) | (tpm_y << 18);
    out->params.tiles_per_mtile = tpm;
    out->params.tpc_stride = tpc_stride;
    out->params.unk_24 = 0x100u;
    out->params.unk_28 = (layers > 1u) ? (0xe000u | (layers - 1u)) : 0x8000u;
    out->params.helper_cfg = r->vertex_helper.config;
    return 0;
}

static int validate_render_cmd(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper,
                               const void *payload, size_t bytes,
                               struct agxw_g17_render_command *out,
                               struct g14v27_tile_info *out_tile,
                               struct agxw_g17_job_refusal *refusal)
{
    const uint8_t *raw = (const uint8_t *)payload;
    struct agxw_g17_render_command cmd;
    struct g14v27_tile_info tile;
    size_t base_bytes;
    int st;

    if (refusal != NULL)
        memset(refusal, 0, sizeof(*refusal));
    if (payload == NULL && bytes != 0u)
    {
        if (refusal != NULL)
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (bytes > AGXW_G17_UAPI_RENDER_SIZE &&
        !bytes_all_zero(raw + AGXW_G17_UAPI_RENDER_SIZE, bytes - AGXW_G17_UAPI_RENDER_SIZE))
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = AGXW_G17_TRANSLATE_PAYLOAD_TAIL;
            refusal->detail.step = AGXW_G17_TRANSLATE_STEP_PARSE;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    base_bytes = bytes > AGXW_G17_UAPI_RENDER_RAY_QUERY ? AGXW_G17_UAPI_RENDER_RAY_QUERY : bytes;
    st = agxw_g17_parse_render_command(raw, base_bytes, &cmd);
    if (st != 0)
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = st;
            refusal->detail.step = AGXW_G17_TRANSLATE_STEP_PARSE;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    /* G13 has no HW ray-query stages; require zero tail past prior_cdm. */
    if (bytes > AGXW_G17_UAPI_RENDER_RAY_QUERY &&
        !bytes_all_zero(raw + AGXW_G17_UAPI_RENDER_RAY_QUERY,
                        (bytes < AGXW_G17_UAPI_RENDER_SIZE ? bytes : AGXW_G17_UAPI_RENDER_SIZE) -
                            AGXW_G17_UAPI_RENDER_RAY_QUERY))
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = AGXW_G17_TRANSLATE_PAYLOAD_TAIL;
            refusal->detail.step = AGXW_G17_TRANSLATE_STEP_PARSE;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if ((cmd.flags & ~G14V27_RENDER_ADMITTED_FLAGS) != 0u)
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = AGXW_G17_TRANSLATE_FLAGS_UNKNOWN_BITS;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (cmd.sampler_count > 1024u ||
        ((cmd.sampler_count != 0u) != (cmd.sampler_heap != 0u)))
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = AGXW_G17_TRANSLATE_SAMPLER_COUNT;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    {
        const struct agxw_g14v27_boot_state *bs_tile =
            (j != NULL && j->boot != NULL)
                ? (const struct agxw_g14v27_boot_state *)j->boot->g14
                : NULL;
        uint32_t clusters = (bs_tile != NULL && bs_tile->num_clusters > 0u)
                                ? bs_tile->num_clusters : 1u;
        st = g14v27_compute_tiling(&cmd, clusters, &tile);
    }
    if (st != 0)
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = st;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (cmd.vdm_base == 0u || !check_range(j, mapper, cmd.vdm_base, 4u, 0))
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = AGXW_G17_TRANSLATE_ADDRESS_RANGE;
            refusal->detail.range_refused = 1u;
            refusal->detail.range_address = cmd.vdm_base;
            refusal->detail.range_size = 4u;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (cmd.scissor_base != 0u && !check_range(j, mapper, cmd.scissor_base, 4u, 0))
        return AGXW_G17_JOB_ERR_TRANSLATE;
    if (cmd.depth_bias_base != 0u && !check_range(j, mapper, cmd.depth_bias_base, 4u, 0))
        return AGXW_G17_JOB_ERR_TRANSLATE;
    if (cmd.occlusion_query_base != 0u &&
        !check_range(j, mapper, cmd.occlusion_query_base, 8u, 1))
        return AGXW_G17_JOB_ERR_TRANSLATE;
    if (cmd.sampler_heap != 0u &&
        !check_range(j, mapper, cmd.sampler_heap, (uint64_t)cmd.sampler_count * 16u, 0))
        return AGXW_G17_JOB_ERR_TRANSLATE;
    if (cmd.depth.base != 0u && !check_range(j, mapper, cmd.depth.base, 4u, 0))
        return AGXW_G17_JOB_ERR_TRANSLATE;
    if (cmd.stencil.base != 0u && !check_range(j, mapper, cmd.stencil.base, 4u, 0))
        return AGXW_G17_JOB_ERR_TRANSLATE;

    if (out != NULL)
        *out = cmd;
    if (out_tile != NULL)
        *out_tile = tile;
    return 0;
}

static int validate_compute_cmd(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper,
                                const void *payload, size_t bytes,
                                struct agxw_g17_compute_command *out,
                                struct agxw_g17_job_refusal *refusal)
{
    const uint8_t *raw = (const uint8_t *)payload;
    struct agxw_g17_compute_command cmd;
    size_t base_bytes;
    int st;

    if (refusal != NULL)
        memset(refusal, 0, sizeof(*refusal));
    if (payload == NULL && bytes != 0u)
        return AGXW_G17_JOB_ERR_TRANSLATE;
    if (bytes > AGXW_G17_UAPI_COMPUTE_SIZE &&
        !bytes_all_zero(raw + AGXW_G17_UAPI_COMPUTE_SIZE, bytes - AGXW_G17_UAPI_COMPUTE_SIZE))
    {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_PARSE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_PAYLOAD_TAIL, refusal);
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    base_bytes = bytes > AGXW_G17_UAPI_COMPUTE_UNSUPPORTED ? AGXW_G17_UAPI_COMPUTE_UNSUPPORTED
                                                           : bytes;
    st = agxw_g17_parse_compute_command(raw, base_bytes, &cmd);
    if (st != 0)
    {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_PARSE,
                                          AGXW_G17_JOB_ERR_TRANSLATE, st, refusal);
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if ((cmd.flags & ~G14V27_COMPUTE_ADMITTED_FLAGS) != 0u)
    {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_FLAGS_UNKNOWN_BITS, refusal);
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (cmd.scs_layout != 0u ||
        (bytes > AGXW_G17_UAPI_COMPUTE_UNSUPPORTED &&
         !bytes_all_zero(raw + AGXW_G17_UAPI_COMPUTE_UNSUPPORTED,
                         (bytes < AGXW_G17_UAPI_COMPUTE_SIZE ? bytes
                                                             : AGXW_G17_UAPI_COMPUTE_SIZE) -
                             AGXW_G17_UAPI_COMPUTE_UNSUPPORTED)))
    {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_PARSE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_PAYLOAD_TAIL, refusal);
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if ((cmd.control_stream_base & 3u) != 0u || (cmd.control_stream_end & 3u) != 0u ||
        cmd.control_stream_end <= cmd.control_stream_base ||
        cmd.control_stream_end - cmd.control_stream_base < 4u ||
        cmd.control_stream_end - cmd.control_stream_base > (UINT64_C(1) << 31))
    {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_ADDRESS_RANGE, refusal);
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (!check_range(j, mapper, cmd.control_stream_base,
                     cmd.control_stream_end - cmd.control_stream_base, 0))
    {
        if (refusal != NULL)
        {
            agxw_g17_job_compute_evidence(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_ADDRESS_RANGE, refusal);
            refusal->detail.range_refused = 1u;
            refusal->detail.range_address = cmd.control_stream_base;
            refusal->detail.range_size = cmd.control_stream_end - cmd.control_stream_base;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (cmd.sampler_count > 1024u ||
        ((cmd.sampler_count != 0u) != (cmd.sampler_heap != 0u)))
    {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_SAMPLER_COUNT, refusal);
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (cmd.sampler_heap != 0u &&
        !check_range(j, mapper, cmd.sampler_heap, (uint64_t)cmd.sampler_count * 16u, 0))
        return AGXW_G17_JOB_ERR_TRANSLATE;

    if (out != NULL)
        *out = cmd;
    return 0;
}

/* ---- Render unit backing & scrubbing ----------------------------------------------- */

static int ensure_render_unit_backing(struct agxw_g17_job *job, struct agxw_g14v27_job_state *gs,
                                      uint32_t unit, const struct g14v27_tile_info *tile)
{
    struct g14v27_render_unit *ru = &gs->render[unit];
    uint32_t need_tpc = div_ceil32(tile->tpc_size, (uint32_t)CHUNK_4M);
    uint32_t need_tm = div_ceil32(tile->tilemap_size, (uint32_t)CHUNK_2M);
    int mapped_any = 0;

    if (need_tpc == 0u)
        need_tpc = 1u;
    if (need_tm == 0u)
        need_tm = 1u;
    if (need_tpc > G14V27_TPC_MAX_CHUNKS || need_tm > G14V27_TILEMAP_MAX_CHUNKS)
        return AGXW_G17_JOB_ERR_ALLOCATION;

    if (need_tpc <= ru->tpc_chunks && need_tm <= ru->tilemap_chunks)
        return 0;

    agxw_kernel_uat_batch_begin(job->vm);
    while (ru->tpc_chunks < need_tpc)
    {
        uint32_t c = ru->tpc_chunks;
        int st = register_user_obj(job, gs, &ru->tpc[c], AGXW_G17_JOB_MEM_TARGET, VA_TPC(unit, c),
                                   CHUNK_4M);
        if (st != 0)
        {
            agxw_kernel_uat_batch_end(job->vm);
            return st;
        }
        ru->tpc_chunks++;
        mapped_any = 1;
    }
    while (ru->tilemap_chunks < need_tm)
    {
        uint32_t c = ru->tilemap_chunks;
        int st = register_user_obj(job, gs, &ru->tilemap[c], AGXW_G17_JOB_MEM_TARGET,
                                   VA_TILEMAP(unit, c), CHUNK_2M);
        if (st != 0)
        {
            agxw_kernel_uat_batch_end(job->vm);
            return st;
        }
        ru->tilemap_chunks++;
        mapped_any = 1;
    }
    agxw_kernel_uat_batch_end(job->vm);
    if (mapped_any)
        agxw_g17_boot_invalidate_asid(job->boot, job->context);
    return 0;
}

static void zero_chunked_prefix(struct agxw_g17_boot *b, struct agxw_g17_job_object *objs,
                                uint32_t nchunks, uint64_t chunk_sz, uint64_t bytes)
{
    uint64_t rem = bytes;
    for (uint32_t c = 0u; c < nchunks && rem > 0u; c++)
    {
        uint64_t n = rem < chunk_sz ? rem : chunk_sz;
        if (objs[c].memory.cpu != NULL)
        {
            memset(objs[c].memory.cpu, 0, (size_t)n);
            clean_poc(b, objs[c].memory.cpu, (size_t)n);
        }
        rem -= n;
    }
}

static void scrub_render_unit(struct agxw_g17_boot *b, struct g14v27_render_unit *ru)
{
    if (ru->tpc_dirty > 0u)
    {
        zero_chunked_prefix(b, ru->tpc, ru->tpc_chunks, CHUNK_4M, ru->tpc_dirty);
        ru->tpc_dirty = 0u;
    }
    if (ru->tilemap_dirty > 0u)
    {
        zero_chunked_prefix(b, ru->tilemap, ru->tilemap_chunks, CHUNK_2M, ru->tilemap_dirty);
        ru->tilemap_dirty = 0u;
    }
    if (ru->scratch.memory.cpu != NULL)
    {
        memset(ru->scratch.memory.cpu, 0, (size_t)G14V27_RSCRATCH_BYTES);
        clean_poc(b, ru->scratch.memory.cpu, (size_t)G14V27_RSCRATCH_BYTES);
    }
    if (ru->scene27.buf.cpu != NULL && ru->scene27.size != 0u)
    {
        memset(ru->scene27.buf.cpu, 0, ru->scene27.size);
        clean_poc(b, ru->scene27.buf.cpu, ru->scene27.size);
    }
    if (ru->control_word.buf.cpu != NULL)
    {
        memset(ru->control_word.buf.cpu, 0, G14V27_CONTROL_WORD_BYTES);
        clean_poc(b, ru->control_word.buf.cpu, G14V27_CONTROL_WORD_BYTES);
    }
    ru->clean = 1u;
}

static void scrub_compute_unit(struct agxw_g17_boot *b, struct g14v27_compute_unit *cu)
{
    if (cu->preempt.memory.cpu != NULL && cu->preempt.bytes != 0u)
    {
        memset(cu->preempt.memory.cpu, 0, (size_t)cu->preempt.bytes);
        clean_poc(b, cu->preempt.memory.cpu, (size_t)cu->preempt.bytes);
    }
    cu->scrubbed = 1u;
}

/* ---- G13G 27.2 Vertex & Fragment Command Encoders ---------------------------------- */

static void encode_timestamp_op(uint8_t *s, size_t at, int start, uint64_t queue_va,
                                uint64_t command_time, uint64_t ts_pointers, uint64_t internal0,
                                uint64_t internal1)
{
    st32(s, at + 0x00u,
         start ? (G14V27_OP_TIMESTAMP | G14V27_OP_TIMESTAMP_START) : G14V27_OP_TIMESTAMP);
    st64(s, at + 0x04u, command_time);
    st64(s, at + 0x0cu, ts_pointers);
    st64(s, at + 0x14u, start ? ts_pointers : (ts_pointers + 8u));
    st64(s, at + 0x1cu, queue_va);
    st64(s, at + 0x24u, 0u); /* user timestamp pair VA: 0 (host publishes via read_timestamps) */
    st64(s, at + 0x2cu, internal0);
    st64(s, at + 0x34u, internal1);
}

static void encode_buffer_op(uint8_t *rec, uint32_t context, uint32_t buf_slot, uint64_t info_va,
                             uint32_t stamp_value, uint32_t op)
{
    size_t info_off = (op == G14V27_BUFOP_REBUILD) ? 0x14u : 0x0cu;
    memset(rec, 0, G14V27_INITBUF_SIZE);
    st32(rec, 0x00u, (op == G14V27_BUFOP_REBUILD) ? G14V27_CMD_INIT_BUFFER
                                                  : G14V27_CMD_GROW_BUFFER);
    st32(rec, 0x04u, context);
    st32(rec, 0x08u, buf_slot);
    st64(rec, info_off, info_va);
    st32(rec, info_off + 8u, stamp_value);
}

static void encode_own_barrier(uint8_t *rec, uint64_t ta_fw_stamp_va, uint32_t ta_slot,
                               uint32_t ta_target, uint32_t fs_target)
{
    memset(rec, 0, G14V27_OWN_BARRIER_SIZE);
    st32(rec, 0x00u, G14V27_CMD_BARRIER);
    st64(rec, 0x04u, ta_fw_stamp_va);
    st64(rec, 0x0cu, ta_fw_stamp_va);
    st32(rec, 0x14u, ta_target);
    st32(rec, 0x20u, ta_slot);
    st32(rec, 0x24u, fs_target);
}

static const uint32_t g14x_vtx_sel[63] = {
    0x10141u, 0x1c039u, 0x1c9c8u, 0x1c041u, 0x1c9d0u, 0x1c0a1u, 0x1c031u, 0x1c9c0u, 0x1c051u,
    0x1c061u, 0x10149u, 0x10139u, 0x10111u, 0x1c9b0u, 0x10119u, 0x1c9b8u, 0x1c958u, 0x1c950u,
    0x1c930u, 0x1c880u, 0x1c898u, 0x1c948u, 0x1c888u, 0x1c890u, 0x1c918u, 0x1c079u, 0x1c9d8u,
    0x1c089u, 0x1c9e0u, 0x16c41u, 0x1ca40u, 0x1c9a8u, 0x1c920u, 0x10151u, 0x1c199u, 0x1c1a1u,
    0x1c1a9u, 0x1c1b1u, 0x1c1b9u, 0x10061u, 0x11801u, 0x11809u, 0x11f71u, 0x1c830u, 0x1ca30u,
    0x16c39u, 0x1c910u, 0x1c0b1u, 0x1c850u, 0x10131u, 0x10121u, 0x10129u, 0x101b9u, 0x1c069u,
    0x1c071u, 0x1c081u, 0x1c0a9u, 0x10171u, 0x10169u, 0x12099u, 0x1c9e8u, 0x1ca10u, 0x014a1u,
};

static const uint32_t g14x_frag_sel[71] = {
    0x01739u, 0x10009u, 0x15379u, 0x15381u, 0x15369u, 0x15371u, 0x15131u, 0x15139u, 0x100a1u,
    0x15069u, 0x15071u, 0x16058u, 0x10019u, 0x100b1u, 0x16030u, 0x100d9u, 0x16098u, 0x15109u,
    0x15101u, 0x15021u, 0x15211u, 0x15049u, 0x10051u, 0x15321u, 0x15301u, 0x15309u, 0x15311u,
    0x15319u, 0x15349u, 0x15351u, 0x15329u, 0x15331u, 0x15339u, 0x15341u, 0x15231u, 0x15221u,
    0x15239u, 0x15229u, 0x15401u, 0x15421u, 0x15409u, 0x15429u, 0x153c1u, 0x15411u, 0x153c9u,
    0x15431u, 0x153d1u, 0x15419u, 0x153d9u, 0x15439u, 0x16429u, 0x16060u, 0x16431u, 0x10039u,
    0x16451u, 0x11821u, 0x11829u, 0x11f79u, 0x15359u, 0x10069u, 0x16020u, 0x16461u, 0x16090u,
    0x120a1u, 0x160a8u, 0x16068u, 0x160b8u, 0x1c838u, 0x1ca28u, 0x160e0u, 0x01499u,
};

static void encode_g14x_reg_list(uint8_t *dst, uint64_t list_va, const uint32_t *sel,
                                 const uint64_t *val, uint32_t count)
{
    uint32_t i;
    for (i = 0u; i < count; i++)
    {
        st32(dst, (size_t)i * 12u, sel[i]);
        st64(dst, (size_t)i * 12u + 4u, val[i]);
    }
    st64(dst, G14V27_REG_LIST_SELF_OFF, list_va);
    st16(dst, G14V27_REG_LIST_COUNT_OFF, (uint16_t)count);
}

static void encode_g13_vertex(uint8_t *cmd, uint8_t *stream, uint64_t cmd_va, uint64_t stream_va,
                              uint64_t tracking_va, uint64_t ts_va, uint32_t context,
                              uint64_t sequence, uint32_t stamp_value, uint32_t frag_slot,
                              uint32_t frag_stamp, const struct agxw_g14v27_boot_state *bs,
                              const struct agxw_g14v27_job_state *gs,
                              const struct g14v27_render_unit *ru,
                              const struct agxw_g17_render_command *r,
                              const struct g14v27_tile_info *tile, uint32_t buf_op)
{
    const struct agxw_g14v27_dm_queue *q = &bs->queues[G14V27_DM_TILER];
    int is_x = g14j_is_x(bs);
    size_t tsh = is_x ? G14V27_VTX_TAIL_SHIFT_G14X : 0u;
    size_t ssh = is_x ? 8u : 0u;
    uint64_t q_stamp_va = agxw_g14_v27_2_boot_stamp_va(bs, q->event_slot);
    uint64_t q_fw_stamp_va = agxw_g14_v27_2_boot_fw_stamp_va(bs, q->event_slot);
    uint64_t vtx_state = q->engine_state_va + G14V27_VTX_STATS_SHIFT;
    uint64_t info_va = gs->pb_render_info.va;
    uint64_t scene_va = ru->scene27.va;
    uint64_t scratch_va = ru->scratch.va;
    uint64_t tilemap_va = ru->tilemap[0].va;
    uint64_t tpc_va = ru->tpc[0].va;
    uint64_t heapmeta_va = scratch_va + RSCRATCH_HEAPMETA_OFF;
    uint64_t layermeta_va = scratch_va + RSCRATCH_LAYERMETA_OFF;
    uint64_t preempt1_va = scratch_va + RSCRATCH_PREEMPT1_OFF;
    uint64_t preempt2_va = scratch_va + RSCRATCH_PREEMPT2_OFF;
    uint64_t preempt3_va = scratch_va + RSCRATCH_PREEMPT3_OFF;
    uint32_t utile_cfg =
        ((tile->utile_width / 16u) << 12) | ((tile->utile_height / 16u) << 14) | tile->samples_log2;
    uint64_t usc_base = (gs->usc_base != 0u) ? gs->usc_base : G14V27_DEFAULT_USC_BASE;

    /* RunVertex header (identical across G13 / G14G / G14X) */
    st32(cmd, 0x00u, G14V27_CMD_RUN_VERTEX);
    st64(cmd, 0x04u, sequence);
    st32(cmd, 0x0cu, context);
    st64(cmd, 0x10u, tracking_va);
    st32(cmd, 0x18u, 0u); /* buffer slot 0 */
    st64(cmd, 0x20u, info_va);
    st64(cmd, 0x28u, scene_va);
    st64(cmd, 0x30u, gs->pb_kbuf.va);

    if (is_x)
    {
        /* G14X (T6020/T6021/T6022): 63-register TA list at +0x40 (g14_v27_2_render.rs:679) */
        uint32_t tile_ctl = bs->chip->tiling_control | 1u;
        uint64_t user_buf = (scratch_va + RSCRATCH_USER_BUF_OFF) & UINT64_C(0xfffffffff0);
        uint64_t ctl_word = (ru->control_word.va & UINT64_C(0xfffffffffe)) | 1u;
        const struct agxw_g14v27_tiling_params *t = &tile->params;
        uint64_t val[63];
        uint32_t i = 0u;
        val[i++] = 0x200u;
        val[i++] = tilemap_va;
        val[i++] = tilemap_va;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = tpc_va;
        val[i++] = heapmeta_va | UINT64_C(0x8000000000000000);
        val[i++] = heapmeta_va | UINT64_C(0x8000000000000000);
        val[i++] = UINT64_C(0x003a0012006b0003);
        val[i++] = 1u;
        val[i++] = (uint64_t)utile_cfg;
        val[i++] = r->multisample_control;
        val[i++] = preempt1_va;
        val[i++] = preempt1_va;
        val[i++] = preempt2_va;
        val[i++] = preempt2_va;
        val[i++] = 1u;
        val[i++] = preempt3_va | UINT64_C(0x0004000000000000);
        val[i++] = 0u;
        val[i++] = r->vdm_base;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = (uint64_t)tile_ctl;
        val[i++] = 4u;
        val[i++] = layermeta_va;
        val[i++] = layermeta_va;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0x1cu;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = usc_base;
        val[i++] = (uint64_t)r->vertex_helper.binary;
        val[i++] = r->vertex_helper.data;
        val[i++] = (uint64_t)r->vertex_helper.config;
        val[i++] = 0u; /* scene slot 0 */
        val[i++] = user_buf;
        val[i++] = user_buf;
        val[i++] = ctl_word;
        val[i++] = (uint64_t)t->rgn_size;
        val[i++] = (uint64_t)t->rgn_size;
        val[i++] = (uint64_t)t->unk_4;
        val[i++] = (uint64_t)t->ppp_ctrl;
        val[i++] = (uint64_t)t->x_max | ((uint64_t)t->y_max << 16);
        val[i++] = (uint64_t)t->te_screen;
        val[i++] = (uint64_t)t->te_mtile1;
        val[i++] = (uint64_t)t->te_mtile2;
        val[i++] = (uint64_t)t->tiles_per_mtile;
        val[i++] = (uint64_t)t->tpc_stride;
        val[i++] = (uint64_t)t->unk_24;
        val[i++] = (uint64_t)t->unk_28;
        val[i++] = 0x1cu;
        val[i++] = (uint64_t)(t->unk_28 & 0x4fffu);
        val[i++] = 0u;
        val[i++] = 0u;
        encode_g14x_reg_list(cmd + G14V27_VTX_REGS_OFF_G14X,
                             cmd_va + G14V27_VTX_REGS_OFF_G14X, g14x_vtx_sel, val, i);
    }
    else if (bs->chip == NULL || bs->chip->hw_family == 4u)
    {
        uint32_t tile_ctl =
            ((bs->chip != NULL) ? bs->chip->tiling_control : G14V27_T8103_TILING_CONTROL) | 1u;
        st64(cmd, G14V27_VTX_G13_UNK_0, 0x200u);
        st32(cmd, G14V27_VTX_G13_UNK_8, UINT32_C(0x1e3ce508));
        st32(cmd, G14V27_VTX_G13_UNK_C, UINT32_C(0x1e3ce508));
        st64(cmd, G14V27_VTX_G13_TVB_TILEMAP, tilemap_va);
        st64(cmd, G14V27_VTX_G13_TPC, tpc_va);
        st64(cmd, G14V27_VTX_G13_TVB_HEAPMETA, heapmeta_va | UINT64_C(0x8000000000000000));
        st64(cmd, G14V27_VTX_G13_IOGPU_UNK_54, UINT64_C(0x003a0012006b0003));
        st64(cmd, G14V27_VTX_G13_IOGPU_UNK_56, 1u);
        st32(cmd, G14V27_VTX_G13_UTILE_CONFIG, utile_cfg);
        st64(cmd, G14V27_VTX_G13_PPP_MSCTL, r->multisample_control);
        st64(cmd, G14V27_VTX_G13_TVB_LAYERMETA, layermeta_va);
        st32(cmd, G14V27_VTX_G13_CORE_MASK, bs->core_mask_0);
        st32(cmd, G14V27_VTX_G13_CORE_MASK + 4u, bs->core_mask_1);
        st64(cmd, G14V27_VTX_G13_PREEMPT_BUF1, preempt1_va);
        st64(cmd, G14V27_VTX_G13_PREEMPT_BUF2, preempt2_va);
        st64(cmd, G14V27_VTX_G13_UNK_80, 1u);
        st64(cmd, G14V27_VTX_G13_PREEMPT_BUF3, preempt3_va | UINT64_C(0x0004000000000000));
        st64(cmd, G14V27_VTX_G13_VDM_BASE, r->vdm_base);
        st32(cmd, G14V27_VTX_G13_TILING_CONTROL, tile_ctl);
        st64(cmd, G14V27_VTX_G13_USC_EXEC_BASE_TA, usc_base);
        st64(cmd, G14V27_VTX_G13_UNK_F0, 0x1cu);
        st64(cmd, G14V27_VTX_G13_UNK_F8, 0x8c60u);
        st32(cmd, G14V27_VTX_G13_HELPER_PROGRAM, r->vertex_helper.binary);
        st64(cmd, G14V27_VTX_G13_HELPER_ARG, r->vertex_helper.data);
        st32(cmd, G14V27_VTX_G13_UNK_118, 0x1cu);
    }
    else
    {
        /* RunVertexG14V13_5 (T8112 G14G) */
        st64(cmd, 0x038u, 0x200u);
        st32(cmd, 0x040u, UINT32_C(0x1e3ce508));
        st32(cmd, 0x044u, UINT32_C(0x1e3ce508));
        st64(cmd, 0x048u, tilemap_va);
        st64(cmd, 0x050u, tpc_va);
        st64(cmd, 0x058u, heapmeta_va | UINT64_C(0x8000000000000000));
        st64(cmd, 0x060u, UINT64_C(0x003a0012006b0003));
        st64(cmd, 0x068u, 1u);
        st32(cmd, 0x070u, utile_cfg);
        st64(cmd, 0x078u, r->multisample_control);
        st64(cmd, 0x080u, layermeta_va);
        st64(cmd, 0x088u, preempt1_va);
        st64(cmd, 0x090u, preempt2_va);
        st64(cmd, 0x098u, 1u);
        st64(cmd, 0x0a0u, preempt3_va | UINT64_C(0x0004000000000000));
        st64(cmd, 0x0a8u, r->vdm_base);
        st64(cmd, 0x0e0u, usc_base);
        st64(cmd, 0x0e8u, 0x8c60u);
        st32(cmd, 0x0f0u, r->vertex_helper.binary);
        st64(cmd, 0x0f8u, r->vertex_helper.data);
        st32(cmd, 0x108u, 0x1cu);
    }

    if (!is_x)
    {
        /* TilingParameters at +0x3bc (0xa0 B) + buffer slot at +0x30 */
        memcpy(cmd + G14V27_VTX_TILING_OFF, &tile->params, sizeof(tile->params));
        st32(cmd, G14V27_VTX_TILING_OFF + 0x30u, 0u);
    }

    /* Tail & JobMeta (shifted by +0x304 on G14X) */
    st64(cmd, 0x45cu + tsh, tpc_va);
    st64(cmd, 0x464u + tsh, (uint64_t)tile->tpc_size);
    st64(cmd, 0x46cu + tsh, stream_va);
    st32(cmd, 0x474u + tsh, G14V27_VTX_STREAM_BYTES);
    st32(cmd, 0x478u + tsh, frag_slot);
    st32(cmd, 0x47cu + tsh, frag_stamp);
    st64(cmd, G14V27_VTX_JP2_PREEMPT_BUF1 + tsh, preempt1_va);
    st32(cmd, 0x544u + tsh, UINT32_MAX);
    st64(cmd, 0x558u + tsh, r->sampler_heap);
    st32(cmd, 0x560u + tsh, (uint32_t)r->sampler_count);
    st32(cmd, 0x564u + tsh, (r->sampler_count != 0u) ? ((uint32_t)r->sampler_count + 1u) : 0u);
    st32(cmd, 0x570u + tsh, 1u); /* sync_grow = 1 */
    st32(cmd, 0x578u + tsh, (r->flags & AGXW_G17_RENDER_VERTEX_SCRATCH) != 0u ? 1u : 0u);
    st64(cmd, 0x584u + tsh, q_stamp_va);
    st64(cmd, 0x58cu + tsh, q_fw_stamp_va);
    st32(cmd, 0x594u + tsh, stamp_value);
    st32(cmd, 0x598u + tsh, q->event_slot);
    st32(cmd, 0x5a0u + tsh, 1u); /* flush_stamps = 1 */
    st64(cmd, 0x5a4u + tsh, 0u); /* uuid */
    st64(cmd, 0x5d4u + tsh, ts_va);
    st64(cmd, 0x5dcu + tsh, ts_va + 8u);
    st64(cmd, 0x5e4u + tsh, 0u);
    st64(cmd, 0x5ecu + tsh, 0u);

    /* Microsequence: StartVertex (0x19c / 0x1a4) + TS + Wait + TS + Fin (0x9c) + End */
    {
        const size_t first = is_x ? G14V27_VTX_START_BYTES_G14X : G14V27_VTX_START_BYTES;
        const size_t wait = first + G14V27_CP_TS_BYTES;
        const size_t second = wait + 4u;
        const size_t fin = second + G14V27_CP_TS_BYTES;
        const size_t end = fin + G14V27_VTX_FIN_BYTES;
        uint64_t cmd_time = cmd_va + 0x5ccu + tsh;
        uint64_t ts_ptrs = cmd_va + 0x5d4u + tsh;
        uint64_t int0 = cmd_va + 0x61cu + tsh;
        uint64_t int1 = cmd_va + 0x538u + tsh;
        uint64_t flag_va = cmd_va + 0x568u + tsh;
        uint64_t pointee_va = cmd_va + 0x480u + tsh;
        uint64_t unk0_va = cmd_va + 0x5b4u + tsh;

        st32(stream, 0x000u, G14V27_OP_START_VERTEX);
        if (is_x)
        {
            st64(stream, 0x014u, cmd_va + G14V27_VTX_REGS_OFF_G14X);
        }
        else
        {
            st64(stream, 0x004u, cmd_va + G14V27_VTX_TILING_OFF);
            st64(stream, 0x00cu, cmd_va + G14V27_VTX_JP1_OFF);
        }
        st64(stream, 0x014u + ssh, info_va);
        st64(stream, 0x01cu + ssh, scene_va);
        st64(stream, 0x024u + ssh, vtx_state);
        st64(stream, 0x02cu + ssh, q->queue.va);
        st64(stream, 0x034u + ssh, flag_va);
        st32(stream, 0x03cu + ssh, context);
        st32(stream, 0x040u + ssh, 1u);
        st32(stream, 0x048u + ssh, 0u); /* buffer slot 0 */
        st64(stream, 0x05cu + ssh, pointee_va);
        st64(stream, 0x064u + ssh, unk0_va);
        st32(stream, 0x180u + ssh, 0u); /* attachment count */
        st64(stream, 0x188u + ssh, sequence);
        st32(stream, 0x190u + ssh, q->event_slot);
        st32(stream, 0x194u + ssh, 1u); /* single-cluster layout */

        encode_timestamp_op(stream, first, 1, q->queue.va, cmd_time, ts_ptrs, int0, int1);
        st32(stream, wait, is_x ? 1u : G14V27_WAIT_VERTEX);
        encode_timestamp_op(stream, second, 0, q->queue.va, cmd_time, ts_ptrs, int0, int1);

        st32(stream, fin + 0x00u, G14V27_OP_FINALIZE_VERTEX);
        st64(stream, fin + 0x04u, scene_va);
        st64(stream, fin + 0x0cu, info_va);
        st64(stream, fin + 0x14u, vtx_state);
        st64(stream, fin + 0x1cu, q->queue.va);
        st64(stream, fin + 0x24u, flag_va);
        st32(stream, fin + 0x2cu, context);
        st64(stream, fin + 0x34u, pointee_va);
        st64(stream, fin + 0x48u, q_fw_stamp_va);
        st32(stream, fin + 0x50u, stamp_value);
        st32(stream, fin + 0x78u, (uint32_t)(-(int32_t)fin));
        st64(stream, fin + 0x8du, cmd_va + 0x60cu + tsh);
        st32(stream, end, G14V27_OP_STREAM_END);
    }

    if (buf_op != G14V27_BUFOP_NONE)
        encode_buffer_op(cmd + G14V27_INITBUF_AT, context, 0u, info_va, stamp_value, buf_op);
}

static void encode_g13_fragment(uint8_t *cmd, uint8_t *stream, uint64_t cmd_va, uint64_t stream_va,
                                uint64_t tracking_va, uint64_t ts_va, uint32_t context,
                                uint64_t sequence, uint32_t stamp_value, uint32_t ta_stamp,
                                const struct agxw_g14v27_boot_state *bs,
                                const struct agxw_g14v27_job_state *gs,
                                const struct g14v27_render_unit *ru,
                                const struct agxw_g17_render_command *r,
                                const struct g14v27_tile_info *tile)
{
    const struct agxw_g14v27_dm_queue *q = &bs->queues[G14V27_DM_FRAGMENT];
    const struct agxw_g14v27_dm_queue *taq = &bs->queues[G14V27_DM_TILER];
    int is_x = g14j_is_x(bs);
    size_t tsh = is_x ? G14V27_FRAG_TAIL_SHIFT_G14X : 0u;
    size_t ssh = is_x ? 8u : 0u;
    uint64_t q_stamp_va = agxw_g14_v27_2_boot_stamp_va(bs, q->event_slot);
    uint64_t q_fw_stamp_va = agxw_g14_v27_2_boot_fw_stamp_va(bs, q->event_slot);
    uint64_t ta_fw_stamp_va = agxw_g14_v27_2_boot_fw_stamp_va(bs, taq->event_slot);
    uint64_t frag_state =
        q->engine_state_va + (is_x ? G14V27_FRAG_STATS_SHIFT_G14X : G14V27_FRAG_STATS_SHIFT);
    uint64_t info_va = gs->pb_render_info.va;
    uint64_t scene_va = ru->scene27.va;
    uint64_t scratch_va = ru->scratch.va;
    uint64_t tilemap_va = ru->tilemap[0].va;
    uint64_t heapmeta_va = scratch_va + RSCRATCH_HEAPMETA_OFF;
    uint64_t layermeta_va = scratch_va + RSCRATCH_LAYERMETA_OFF;
    uint64_t aux_fb_va = scratch_va + RSCRATCH_AUX_FB_OFF;
    uint32_t utile_cfg =
        ((tile->utile_width / 16u) << 12) | ((tile->utile_height / 16u) << 14) | tile->samples_log2;
    uint64_t tile_config = 0x280u;
    uint32_t isp_ctl = 0xc000u | (r->flags & AGXW_G17_RENDER_DBIAS_IS_INT);
    uint64_t rgn_size = (uint64_t)tile->params.rgn_size;
    uint64_t usc_base = (gs->usc_base != 0u) ? gs->usc_base : G14V27_DEFAULT_USC_BASE;
    uint32_t tile_counts = ((tile->tiles_y - 1u) << 12) | (tile->tiles_x - 1u);
    int is_g13 = (bs->chip == NULL || bs->chip->hw_family == 4u);

    if (r->layers > 1u)
        tile_config |= 1u;
    if ((r->flags & AGXW_G17_RENDER_PROCESS_EMPTY_TILES) != 0u)
        tile_config |= 0x10000u;

    /* RunFragment header (0x00..0x80 identical across G13 / G14G / G14X) */
    st32(cmd, 0x00u, G14V27_CMD_RUN_FRAGMENT);
    st64(cmd, 0x04u, sequence);
    st32(cmd, 0x0cu, context);
    st64(cmd, 0x14u, stream_va);
    st32(cmd, 0x1cu, G14V27_FRAG_STREAM_BYTES);
    st64(cmd, 0x20u, tracking_va);
    st64(cmd, 0x28u, info_va);
    st64(cmd, 0x30u, scene_va);
    st64(cmd, 0x38u, gs->pb_kbuf.va);
    st64(cmd, 0x40u, tilemap_va);
    st64(cmd, 0x48u, r->multisample_control);
    st32(cmd, 0x50u, (uint32_t)r->samples);
    st16(cmd, 0x54u, (uint16_t)tile->tiles_per_mtile_y);
    st16(cmd, 0x56u, (uint16_t)tile->tiles_per_mtile_x);
    st32(cmd, 0x68u, r->merge_upper_x);
    st32(cmd, 0x6cu, r->merge_upper_y);
    st64(cmd, 0x78u, (uint64_t)tile->tiles);

    if (is_x)
    {
        /* G14X (T6020/T6021/T6022): 71-register 3D list at +0x80 (g14_v27_2_render.rs:1374) */
        uint64_t isp_mtile_sz =
            (uint64_t)tile->utiles_per_mtile_y | ((uint64_t)tile->utiles_per_mtile_x << 16);
        uint64_t user_buf = (scratch_va + RSCRATCH_USER_BUF_OFF) & UINT64_C(0xfffffffff0);
        uint64_t frg_tilecfg = UINT64_C(0x36011) |
                               ((r->layers > 1u) ? UINT64_C(0x100000000) : 0u) |
                               UINT64_C(0x2000000000) |
                               (((uint64_t)utile_cfg & UINT64_C(0xf000)) << 28) |
                               ((uint64_t)(tile->tiles_x - 1u) << 44) |
                               ((uint64_t)(tile->tiles_y - 1u) << 53);
        uint64_t val[71];
        uint32_t i = 0u;
        val[i++] = 1u;
        val[i++] = (uint64_t)utile_cfg;
        val[i++] = (uint64_t)(uint32_t)r->end_of_tile.resource_spec;
        val[i++] = (uint64_t)r->end_of_tile.usc;
        val[i++] = r->background.resource_spec;
        val[i++] = (uint64_t)r->background.usc;
        val[i++] = (uint64_t)r->merge_upper_x;
        val[i++] = (uint64_t)r->merge_upper_y;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = r->multisample_control;
        val[i++] = isp_mtile_sz;
        val[i++] = isp_mtile_sz;
        val[i++] = (uint64_t)tile_counts;
        val[i++] = heapmeta_va;
        val[i++] = r->scissor_base;
        val[i++] = r->depth_bias_base;
        val[i++] = (uint64_t)isp_ctl;
        val[i++] = ((uint64_t)r->height << 32) | (uint64_t)r->width;
        val[i++] = UINT64_C(0x100000);
        val[i++] = (uint64_t)tile->tib_blocks;
        val[i++] = (uint64_t)r->depth_dimensions;
        val[i++] = (uint64_t)r->depth_clear;
        val[i++] = (uint64_t)r->stencil_clear;
        val[i++] = r->occlusion_query_base;
        val[i++] = r->zls_control;
        val[i++] = UINT64_C(0x4040404);
        val[i++] = 0u;
        val[i++] = r->depth.base;
        val[i++] = r->depth.base;
        val[i++] = r->stencil.base;
        val[i++] = r->stencil.base;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = (uint64_t)r->depth.stride;
        val[i++] = (uint64_t)r->depth.stride;
        val[i++] = (uint64_t)r->stencil.stride;
        val[i++] = (uint64_t)r->stencil.stride;
        val[i++] = r->depth.compression_base;
        val[i++] = (uint64_t)r->depth.compression_stride;
        val[i++] = r->depth.compression_base;
        val[i++] = (uint64_t)r->depth.compression_stride;
        val[i++] = r->stencil.compression_base;
        val[i++] = (uint64_t)r->stencil.compression_stride;
        val[i++] = r->stencil.compression_base;
        val[i++] = (uint64_t)r->stencil.compression_stride;
        val[i++] = tilemap_va;
        val[i++] = layermeta_va;
        val[i++] = (4u * rgn_size) << 24;
        val[i++] = tile_config;
        val[i++] = 0u;
        val[i++] = (uint64_t)r->fragment_helper.binary;
        val[i++] = r->fragment_helper.data;
        val[i++] = (uint64_t)r->fragment_helper.config;
        val[i++] = 0u;
        val[i++] = usc_base;
        val[i++] = 0u;
        val[i++] = aux_fb_va;
        val[i++] = aux_fb_va;
        val[i++] = 0x1cu;
        val[i++] = 0u;
        val[i++] = frg_tilecfg;
        val[i++] = 0u;
        val[i++] = 0u; /* scene slot 0 */
        val[i++] = user_buf;
        val[i++] = 0u;
        val[i++] = 0u;
        encode_g14x_reg_list(cmd + G14V27_FRAG_REGS_OFF_G14X,
                             cmd_va + G14V27_FRAG_REGS_OFF_G14X, g14x_frag_sel, val, i);
    }
    else
    {
        /* JobParameters1 & JobParameters2 (G13 vs G14G) */
        size_t z_shift = is_g13 ? 0u : 0x10u;
        size_t s_shift = is_g13 ? 0u : 0x30u;

        st32(cmd, 0x080u, utile_cfg);
        st64(cmd, 0x088u, r->background.resource_spec);
        st64(cmd, 0x090u, (uint64_t)r->background.usc);
        st64(cmd, 0x098u, r->multisample_control);
        st64(cmd, 0x0a0u, r->scissor_base);
        st64(cmd, 0x0a8u, r->depth_bias_base);
        st32(cmd, 0x0b0u, isp_ctl);
        st32(cmd, 0x0b8u, (uint32_t)r->width);
        st32(cmd, 0x0bcu, (uint32_t)r->height);
        st64(cmd, 0x0c0u, UINT64_C(0x100000));
        st64(cmd, 0x0c8u, (uint64_t)r->depth_dimensions);
        st64(cmd, 0x0d0u, r->occlusion_query_base);
        st64(cmd, 0x0d8u, r->zls_control);
        if (!is_g13)
            st64(cmd, 0x0e0u, UINT64_C(0x4040404));
        st64(cmd, 0x0e0u + z_shift, r->depth.base);
        st64(cmd, 0x0e8u + z_shift, r->depth.base);
        st64(cmd, 0x0f0u + z_shift, r->stencil.base);
        st64(cmd, 0x0f8u + z_shift, r->stencil.base);
        st64(cmd, 0x100u + s_shift, (uint64_t)r->depth.stride);
        st64(cmd, 0x108u + s_shift, (uint64_t)r->depth.stride);
        st64(cmd, 0x110u + s_shift, (uint64_t)r->stencil.stride);
        st64(cmd, 0x118u + s_shift, (uint64_t)r->stencil.stride);
        st64(cmd, 0x120u + s_shift, r->depth.compression_base);
        st64(cmd, 0x128u + s_shift, (uint64_t)r->depth.compression_stride);
        st64(cmd, 0x130u + s_shift, r->depth.compression_base);
        st64(cmd, 0x138u + s_shift, (uint64_t)r->depth.compression_stride);
        st64(cmd, 0x140u + s_shift, r->stencil.compression_base);
        st64(cmd, 0x148u + s_shift, (uint64_t)r->stencil.compression_stride);
        st64(cmd, 0x150u + s_shift, r->stencil.compression_base);
        st64(cmd, 0x158u + s_shift, (uint64_t)r->stencil.compression_stride);
        st64(cmd, 0x160u + s_shift, tilemap_va);
        st64(cmd, 0x168u + s_shift, layermeta_va);
        st64(cmd, 0x170u + s_shift, (4u * rgn_size) << 24);
        st64(cmd, 0x178u + s_shift, heapmeta_va);
        st64(cmd, 0x180u + s_shift, tile_config);
        st64(cmd, 0x188u + s_shift, aux_fb_va);
        st64(cmd, 0x1c0u + s_shift, usc_base);
        st64(cmd, 0x1c8u + s_shift, 0x8c60u);
        st32(cmd, 0x1d0u + s_shift, r->fragment_helper.binary);
        st64(cmd, 0x1d8u + s_shift, r->fragment_helper.data);
        st64(cmd, 0x1e0u + s_shift, 0x1cu);

        st32(cmd, 0x3c8u, (uint32_t)r->end_of_tile.resource_spec);
        st32(cmd, 0x3ccu, r->end_of_tile.usc);
        st32(cmd, 0x3d8u, r->merge_upper_x);
        st32(cmd, 0x3dcu, r->merge_upper_y);
        st16(cmd, 0x3e8u, (uint16_t)tile->utiles_per_mtile_y);
        st16(cmd, 0x3eau, (uint16_t)tile->utiles_per_mtile_x);
        st32(cmd, 0x3f0u, tile_counts);
        st32(cmd, 0x3f4u, tile->tib_blocks);
        st32(cmd, 0x3f8u, r->depth_clear);
        st32(cmd, 0x3fcu, is_g13 ? (r->stencil_clear | 0x400u) : r->stencil_clear);
        st32(cmd, 0x404u, 1u);
        st32(cmd, 0x408u, r->fragment_helper.config);
        st32(cmd, 0x40cu, 0u);
    }

    /* JobParameters3 (0x4b8..0x770 on G14G; shifted by +0x2e8 on G14X) */
    st64(cmd, 0x4b8u + tsh, r->depth_bias_base);
    st64(cmd, 0x4c8u + tsh, r->scissor_base);
    st64(cmd, 0x4d8u + tsh, r->occlusion_query_base);
    st64(cmd, 0x610u + tsh, r->partial_background.resource_spec);
    st64(cmd, 0x618u + tsh, (uint64_t)r->partial_background.usc);
    st64(cmd, 0x640u + tsh, r->partial_background.resource_spec);
    st64(cmd, 0x648u + tsh, (uint64_t)r->partial_background.usc);
    st64(cmd, 0x650u + tsh, r->zls_control);
    st64(cmd, 0x658u + tsh, is_g13 ? 0u : UINT64_C(0x4040404));
    st64(cmd, 0x660u + tsh, r->depth.base);
    st64(cmd, 0x668u + tsh, (uint64_t)r->depth.stride);
    st64(cmd, 0x670u + tsh, (uint64_t)r->depth.compression_stride);
    st64(cmd, 0x678u + tsh, r->depth.base);
    st64(cmd, 0x680u + tsh, r->depth.base);
    st64(cmd, 0x688u + tsh, r->depth.compression_base);
    st64(cmd, 0x690u + tsh, r->stencil.base);
    st64(cmd, 0x698u + tsh, (uint64_t)r->stencil.stride);
    st64(cmd, 0x6a0u + tsh, (uint64_t)r->stencil.compression_stride);
    st64(cmd, 0x6a8u + tsh, r->stencil.base);
    st64(cmd, 0x6b0u + tsh, r->stencil.base);
    st64(cmd, 0x6b8u + tsh, r->stencil.compression_base);
    st32(cmd, 0x6d0u + tsh, tile->tib_blocks);
    st32(cmd, 0x6d8u + tsh, isp_ctl);
    st32(cmd, 0x6e0u + tsh, (uint32_t)r->width);
    st32(cmd, 0x6e4u + tsh, (uint32_t)r->height);
    st64(cmd, 0x6e8u + tsh, UINT64_C(0x100000));
    st64(cmd, 0x6f0u + tsh, tile_config);
    st32(cmd, 0x70cu + tsh, (uint32_t)r->partial_end_of_tile.resource_spec);
    st32(cmd, 0x714u + tsh, r->partial_end_of_tile.usc);
    st32(cmd, 0x72cu + tsh, (uint32_t)r->partial_end_of_tile.resource_spec);
    st32(cmd, 0x734u + tsh, r->partial_end_of_tile.usc);
    st32(cmd, 0x740u + tsh, r->depth_clear);
    st32(cmd, 0x744u + tsh, r->stencil_clear);
    st32(cmd, 0x748u + tsh, (uint32_t)r->sample_size);
    st64(cmd, 0x768u + tsh, (uint64_t)r->depth_dimensions);

    /* Tail & JobMeta (0x770..0x9b0 on G14G; shifted by +0x2e8 on G14X) */
    st32(cmd, 0x8a8u + tsh, UINT32_MAX); /* encoder_params.unk_mask */
    st64(cmd, 0x8bcu + tsh, r->sampler_heap);
    st32(cmd, 0x8c4u + tsh, (uint32_t)r->sampler_count);
    st32(cmd, 0x8c8u + tsh, (r->sampler_count != 0u) ? ((uint32_t)r->sampler_count + 1u) : 0u);
    st32(cmd, 0x8ccu + tsh, (r->flags & AGXW_G17_RENDER_PROCESS_EMPTY_TILES) != 0u ? 1u : 0u);
    st32(cmd, 0x8d0u + tsh, 1u); /* no_clear_pipeline_textures */
    st64(cmd, 0x8e8u + tsh, q_stamp_va);
    st64(cmd, 0x8f0u + tsh, q_fw_stamp_va);
    st32(cmd, 0x8f8u + tsh, stamp_value);
    st32(cmd, 0x8fcu + tsh, q->event_slot);
    st32(cmd, 0x904u + tsh, 1u); /* flush_stamps = 1 */
    st64(cmd, 0x928u + tsh, 1u); /* unk_buf_10 */
    st64(cmd, 0x938u + tsh, ts_va);
    st64(cmd, 0x940u + tsh, ts_va + 8u);
    st64(cmd, 0x948u + tsh, 0u);
    st64(cmd, 0x950u + tsh, 0u);

    /* Microsequence: StartFragment (0x1b4 / 0x1bc) + TS + Wait + TS + Fin (0xbc) + End */
    {
        const size_t first = is_x ? G14V27_FRAG_START_BYTES_G14X : G14V27_FRAG_START_BYTES;
        const size_t wait = first + G14V27_CP_TS_BYTES;
        const size_t second = wait + 4u;
        const size_t fin = second + G14V27_CP_TS_BYTES;
        const size_t end = fin + G14V27_FRAG_FIN_BYTES;
        uint64_t cmd_time = cmd_va + 0x930u + tsh;
        uint64_t ts_ptrs = cmd_va + 0x938u + tsh;
        uint64_t int0 = cmd_va + 0x980u + tsh;
        uint64_t int1 = cmd_va + 0x89cu + tsh;
        uint64_t busy_va = cmd_va + 0x888u + tsh;
        uint64_t pointee_va = cmd_va + 0x8d8u + tsh;
        uint64_t flag_va = cmd_va + 0x8dcu + tsh;
        uint64_t flag758_va = cmd_va + 0x770u + tsh;
        uint64_t unk0_va = cmd_va + 0x918u + tsh;
        uint64_t scene_frag_off = G14V27_SCENE_FRAG_WORD_OFF + (is_x ? 0x10u : 0u);

        st32(stream, 0x000u, G14V27_OP_START_FRAGMENT);
        if (is_x)
        {
            st64(stream, 0x014u, cmd_va + G14V27_FRAG_REGS_OFF_G14X);
        }
        else
        {
            st64(stream, 0x004u, cmd_va + G14V27_FRAG_JP2_OFF);
            st64(stream, 0x00cu, cmd_va + G14V27_FRAG_JP1_OFF);
        }
        st64(stream, 0x014u + ssh, scene_va);
        st64(stream, 0x01cu + ssh, frag_state);
        st64(stream, 0x024u + ssh, busy_va);
        st64(stream, 0x02cu + ssh, scene_va + scene_frag_off);
        st64(stream, 0x034u + ssh, pointee_va);
        st64(stream, 0x03cu + ssh, flag_va);
        st64(stream, 0x044u + ssh, q->queue.va);
        st64(stream, 0x04cu + ssh, cmd_va);
        st32(stream, 0x054u + ssh, context);
        st32(stream, 0x058u + ssh, 1u);
        st32(stream, 0x060u + ssh, 0u); /* buffer slot 0 */
        st32(stream, 0x064u + ssh, 0u); /* sync_grow */
        st32(stream, 0x068u + ssh, 0u); /* event_seq */
        st32(stream, 0x06cu + ssh, 0u); /* evctl_index */
        st64(stream, 0x074u + ssh, flag758_va);
        st64(stream, 0x07cu + ssh, unk0_va);
        st64(stream, 0x098u + ssh, 0u); /* uuid */
        st32(stream, 0x1a0u + ssh, 0u); /* attachment count */
        st64(stream, 0x1a8u + ssh, sequence);
        st32(stream, 0x1b0u + ssh, q->event_slot);

        encode_timestamp_op(stream, first, 1, q->queue.va, cmd_time, ts_ptrs, int0, int1);
        st32(stream, wait, is_x ? 1u : G14V27_WAIT_FRAGMENT);
        encode_timestamp_op(stream, second, 0, q->queue.va, cmd_time, ts_ptrs, int0, int1);

        st32(stream, fin + 0x00u, G14V27_OP_FINALIZE_FRAGMENT);
        st64(stream, fin + 0x04u, 0u);
        st64(stream, fin + 0x0cu, q_fw_stamp_va);
        st32(stream, fin + 0x14u, stamp_value);
        st64(stream, fin + 0x1cu, scene_va);
        st64(stream, fin + 0x24u, info_va);
        st32(stream, fin + 0x2cu, 1u);
        st64(stream, fin + 0x30u, frag_state);
        st64(stream, fin + 0x38u, pointee_va);
        st64(stream, fin + 0x40u, flag_va);
        st64(stream, fin + 0x48u, busy_va);
        st64(stream, fin + 0x50u, q->queue.va);
        st64(stream, fin + 0x58u, cmd_va);
        st32(stream, fin + 0x60u, context);
        st64(stream, fin + 0x64u, flag758_va);
        st32(stream, fin + 0x98u, (uint32_t)(-(int32_t)fin));
        stream[fin + 0x9cu] = 0u;
        st64(stream, fin + 0xadu, cmd_va + 0x970u + tsh);
        st32(stream, fin + 0xb5u, q->event_slot);
        st32(stream, end, G14V27_OP_STREAM_END);
    }

    /* OwnBarrier at cmd + 0xf40: FS waits for TA's stamp before running RunFragment. */
    encode_own_barrier(cmd + G14V27_OWN_BARRIER_AT, ta_fw_stamp_va, taq->event_slot, ta_stamp,
                       stamp_value);
}

/* ---- Open & unit picking ----------------------------------------------------------- */

static int open_common(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                       const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                       const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes,
                       int is_compute)
{
    struct agxw_g14v27_job_state *gs;
    struct agxw_g17_job_memory smem;
    struct agxw_g17_render_command first_r;
    struct agxw_g17_compute_command first_c;
    struct g14v27_tile_info first_tile;
    uint32_t k;
    int st;

    if (job == NULL || boot == NULL || ops == NULL || vm == NULL || vm->mapper == NULL ||
        boot->g14 == NULL || !boot->running || boot->faulted)
        return AGXW_G17_JOB_ERR_STATE;

    memset(job, 0, sizeof(*job));
    job->ops = *ops;
    job->boot = boot;
    job->gfx_data = gfx_data_view;
    job->vm = vm->mapper;
    job->external_vm = 1u;
    job->context = vm->context;
    job->vm_ttb[0] = vm->ttb0;
    job->vm_ttb[1] = vm->ttb1;
    job->trace.magic = AGXW_G17_JOB_TRACE_MAGIC;
    job->trace.version = AGXW_G17_JOB_TRACE_VERSION;
    job->trace.size = (uint32_t)sizeof(job->trace);
    job->trace.context_id = vm->context;
    job->trace.ttbat[0] = vm->ttb0;
    job->trace.ttbat[1] = vm->ttb1;

    if (first != NULL && first_bytes != 0u)
    {
        if (is_compute)
            st = validate_compute_cmd(job, vm->mapper, first, first_bytes, &first_c, &job->refusal);
        else
            st = validate_render_cmd(job, vm->mapper, first, first_bytes, &first_r, &first_tile,
                                     &job->refusal);
        if (st != 0)
            return st;
    }

    st = alloc_job_mem(job, AGXW_G17_JOB_MEM_HOST, sizeof(*gs), &smem);
    if (st != 0)
        return st;
    gs = (struct agxw_g14v27_job_state *)smem.cpu;
    memset(gs, 0, sizeof(*gs));
    gs->self_mem = smem;
    gs->usc_base = G14V27_DEFAULT_USC_BASE;
    gs->sequence = 2u; /* boot compute used sequence 1 */
    job->g14 = gs;

    /* 1. Allocate firmware-half PB metadata objects. */
    if ((st = agxw_g14_v27_2_boot_alloc_fw(boot, G14V27_ARENA_GPU, G14V27_PB_PAGE_LIST_BYTES,
                                           G14V27_PROT_GPU_FW_SHARED_RW, &gs->pb_page_list)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(boot, G14V27_ARENA_GPU, G14V27_PB_BLOCK_LIST_BYTES,
                                           G14V27_PROT_GPU_FW_SHARED_RW, &gs->pb_block_list)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(boot, G14V27_ARENA_SHARED, 0x40u,
                                           G14V27_PROT_FW_SHARED_RW, &gs->pb_block_ctl)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(boot, G14V27_ARENA_SHARED, 0x40u,
                                           G14V27_PROT_FW_SHARED_RW, &gs->pb_counter)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(boot, G14V27_ARENA_SHARED, 0x40u,
                                           G14V27_PROT_FW_SHARED_RW, &gs->pb_stats)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(boot, G14V27_ARENA_SHARED, 0x40u,
                                           G14V27_PROT_FW_SHARED_RW, &gs->pb_kbuf)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(boot, G14V27_ARENA_SHARED, G14V27_RENDER_INFO_BYTES,
                                           G14V27_PROT_FW_SHARED_RW, &gs->pb_render_info)) != 0)
        return AGXW_G17_JOB_ERR_ALLOCATION;

    st32(gs->pb_stats.buf.cpu, 0x20u, 1u); /* stats.reset = 1 */
    clean_poc(boot, gs->pb_stats.buf.cpu, 0x40u);
    write_render_info(boot, gs);

    {
        const struct agxw_g14v27_boot_state *bs =
            (const struct agxw_g14v27_boot_state *)boot->g14;
        int is_x = g14j_is_x(bs);
        uint32_t scene_bytes = is_x ? G14V27_SCENE_BYTES_G14X : G14V27_SCENE_BYTES;
        for (k = 0u; k < G14V27_RENDER_UNITS; k++)
        {
            st = agxw_g14_v27_2_boot_alloc_fw(boot, G14V27_ARENA_SHARED, scene_bytes,
                                              G14V27_PROT_FW_SHARED_RW, &gs->render[k].scene27);
            if (st != 0)
                return AGXW_G17_JOB_ERR_ALLOCATION;
            if (is_x)
            {
                st = agxw_g14_v27_2_boot_alloc_fw(boot, G14V27_ARENA_GPU,
                                                  G14V27_CONTROL_WORD_BYTES,
                                                  G14V27_PROT_GPU_FW_SHARED_RW,
                                                  &gs->render[k].control_word);
                if (st != 0)
                    return AGXW_G17_JOB_ERR_ALLOCATION;
            }
        }
    }

    if (agxw_g14_v27_2_boot_mirror_l2(boot) != 0)
        return AGXW_G17_JOB_ERR_MAPPING;

    /* 2. Allocate & map initial lean client-VM objects (PB 8 MiB + 4 render + 8 compute). */
    st = pb_grow_chunks(job, gs, G14V27_PB_INIT_CHUNKS);
    if (st != 0)
        return st;

    agxw_kernel_uat_batch_begin(vm->mapper);
    for (k = 0u; k < G14V27_RENDER_UNITS; k++)
    {
        struct g14v27_render_unit *ru = &gs->render[k];
        if ((st = register_user_obj(job, gs, &ru->tpc[0], AGXW_G17_JOB_MEM_TARGET, VA_TPC(k, 0u),
                                    CHUNK_4M)) != 0 ||
            (st = register_user_obj(job, gs, &ru->tilemap[0], AGXW_G17_JOB_MEM_TARGET,
                                    VA_TILEMAP(k, 0u), CHUNK_2M)) != 0 ||
            (st = register_user_obj(job, gs, &ru->scratch, AGXW_G17_JOB_MEM_TARGET, VA_RSCRATCH(k),
                                    G14V27_RSCRATCH_BYTES)) != 0)
        {
            agxw_kernel_uat_batch_end(vm->mapper);
            return st;
        }
        ru->tpc_chunks = 1u;
        ru->tilemap_chunks = 1u;
        ru->clean = 1u;
    }
    {
        const struct agxw_g14v27_boot_state *bs =
            (const struct agxw_g14v27_boot_state *)boot->g14;
        uint64_t cp_preempt_bytes =
            (bs->chip != NULL) ? align_page((uint64_t)bs->chip->compute_preempt1_size + 0x4000u)
                               : G14V27_CPREEMPT_BYTES;
        if (cp_preempt_bytes < G14V27_CPREEMPT_BYTES)
            cp_preempt_bytes = G14V27_CPREEMPT_BYTES;
        for (k = 0u; k < G14V27_COMPUTE_UNITS; k++)
        {
            struct g14v27_compute_unit *cu = &gs->compute[k];
            st = register_user_obj(job, gs, &cu->preempt, AGXW_G17_JOB_MEM_COMPUTE, VA_CPREEMPT(k),
                                   cp_preempt_bytes);
            if (st != 0)
            {
                agxw_kernel_uat_batch_end(vm->mapper);
                return st;
            }
            cu->scrubbed = 1u;
        }
    }
    agxw_kernel_uat_batch_end(vm->mapper);

    if (!is_compute && first != NULL && first_bytes != 0u)
    {
        gs->cached_render = first_r;
        gs->has_cached_render = 1u;
    }

    agxw_g14_v27_2_boot_set_grow_cb(boot, g14v27_grow_tvb_cb, job);
    mem_barrier(boot);
    agxw_g17_boot_invalidate_asid(boot, vm->context);

    job->common_ready = 1u;
    job->graphics_prepared = 1u;
    job->graphics_ready = 1u;
    job->queues_installed = 1u;
    job->compute_owner = 1u;
    job->compute_installed = 1u;
    job->published = 1u;
    job->trace.published = 1u;
    job->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_DONE;
    return 0;
}

static int render_unit_in_flight(const struct agxw_g14v27_job_state *gs, uint32_t unit)
{
    for (uint32_t i = 0u; i < gs->inflight_count; i++)
    {
        uint32_t idx = (gs->inflight_head + i) % G14V27_RENDER_MAX_INFLIGHT;
        if (gs->inflight[idx].unit == unit)
            return 1;
    }
    return 0;
}

static int compute_unit_in_flight(const struct agxw_g14v27_job_state *gs, uint32_t unit)
{
    for (uint32_t i = 0u; i < gs->cp_inflight_count; i++)
    {
        uint32_t idx = (gs->cp_inflight_head + i) % G14V27_COMPUTE_UNITS;
        if (gs->cp_inflight[idx].unit == unit)
            return 1;
    }
    return 0;
}

static int pick_render_unit(const struct agxw_g14v27_job_state *gs, uint64_t vm_ttb0,
                            uint32_t *out_unit)
{
    uint32_t start = gs->next_render_unit % G14V27_RENDER_UNITS;
    uint32_t clean_pick = G14V27_RENDER_UNITS;
    uint32_t any_pick = G14V27_RENDER_UNITS;

    for (uint32_t off = 0u; off < G14V27_RENDER_UNITS; off++)
    {
        uint32_t u = (start + off) % G14V27_RENDER_UNITS;
        const struct g14v27_render_unit *ru = &gs->render[u];
        if (render_unit_in_flight(gs, u))
            continue;
        if (vm_ttb0 != 0u && ru->last_ttb0 == vm_ttb0)
        {
            *out_unit = u;
            return 1;
        }
        if (clean_pick == G14V27_RENDER_UNITS && ru->clean != 0u)
            clean_pick = u;
        if (any_pick == G14V27_RENDER_UNITS)
            any_pick = u;
    }
    if (clean_pick < G14V27_RENDER_UNITS)
    {
        *out_unit = clean_pick;
        return 1;
    }
    if (any_pick < G14V27_RENDER_UNITS)
    {
        *out_unit = any_pick;
        return 1;
    }
    return 0;
}

static int pick_compute_unit(const struct agxw_g14v27_job_state *gs, uint64_t vm_ttb0,
                             uint32_t *out_unit)
{
    uint32_t start = gs->next_compute_unit % G14V27_COMPUTE_UNITS;
    uint32_t clean_pick = G14V27_COMPUTE_UNITS;
    uint32_t any_pick = G14V27_COMPUTE_UNITS;

    for (uint32_t off = 0u; off < G14V27_COMPUTE_UNITS; off++)
    {
        uint32_t u = (start + off) % G14V27_COMPUTE_UNITS;
        const struct g14v27_compute_unit *cu = &gs->compute[u];
        if (compute_unit_in_flight(gs, u))
            continue;
        if (vm_ttb0 != 0u && cu->scrubbed != 0u && cu->last_ttb0 == vm_ttb0)
        {
            *out_unit = u;
            return 1;
        }
        if (clean_pick == G14V27_COMPUTE_UNITS && cu->last_ttb0 == 0u)
            clean_pick = u;
        if (any_pick == G14V27_COMPUTE_UNITS)
            any_pick = u;
    }
    if (clean_pick < G14V27_COMPUTE_UNITS)
    {
        *out_unit = clean_pick;
        return 1;
    }
    if (any_pick < G14V27_COMPUTE_UNITS)
    {
        *out_unit = any_pick;
        return 1;
    }
    return 0;
}

static void sync_job_head(struct agxw_g17_job *job, struct agxw_g14v27_job_state *gs,
                          uint32_t idle_stage)
{
    job->inflight_count = gs->order_count;
    if (gs->order_count == 0u)
    {
        gs->inflight_is_compute = 0u;
        job->inflight_generation = 0u;
        job->inflight_phase = (uint32_t)AGXW_G17_JOB_PHASE_NONE;
        job->trace.stage = idle_stage;
        return;
    }
    if (gs->order_done[gs->order_head] != 0u)
    {
        gs->inflight_is_compute = gs->order_is_compute[gs->order_head];
        job->inflight_generation = gs->order_gen[gs->order_head];
        job->inflight_tag = gs->order_tag[gs->order_head];
        job->inflight_polls = 0u;
        job->inflight_phase = gs->inflight_is_compute != 0u
                                  ? (uint32_t)AGXW_G17_JOB_PHASE_COMPUTE
                                  : (uint32_t)AGXW_G17_JOB_PHASE_DRAW;
        job->trace.stage = gs->inflight_is_compute != 0u
                               ? (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_DONE
                               : (uint32_t)AGXW_G17_JOB_STAGE_DONE;
        return;
    }
    if (gs->order_is_compute[gs->order_head] != 0u)
    {
        const struct g14v27_inflight_compute *c = &gs->cp_inflight[gs->cp_inflight_head];
        gs->inflight_is_compute = 1u;
        job->inflight_generation = c->generation;
        job->inflight_tag = c->tag;
        job->compute_since = c->since;
        job->inflight_polls = c->polls;
        job->inflight_phase = (uint32_t)AGXW_G17_JOB_PHASE_COMPUTE;
        job->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_POLL;
    }
    else
    {
        const struct g14v27_inflight_render *r = &gs->inflight[gs->inflight_head];
        gs->inflight_is_compute = 0u;
        job->inflight_generation = r->generation;
        job->inflight_tag = r->tag;
        job->inflight_since = r->since;
        job->inflight_polls = r->polls;
        job->inflight_phase = (uint32_t)AGXW_G17_JOB_PHASE_DRAW;
        job->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_DRAW_POLL;
    }
}

/* ---- Exported G14 v27.2 job API ---------------------------------------------------- */

int agxw_g14_v27_2_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                            const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                            const struct agxw_g17_job_vm *vm, const void *first,
                            size_t first_bytes)
{
    return open_common(job, boot, ops, gfx_data_view, vm, first, first_bytes, 0);
}

int agxw_g14_v27_2_job_open_compute(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                                    const struct agxw_g17_job_ops *ops,
                                    const uint8_t *gfx_data_view,
                                    const struct agxw_g17_job_vm *vm, const void *first,
                                    size_t first_bytes)
{
    return open_common(job, boot, ops, gfx_data_view, vm, first, first_bytes, 1);
}

void agxw_g14_v27_2_job_set_usc_base(struct agxw_g17_job *job, uint64_t usc_base)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    if (gs != NULL)
        gs->usc_base = (usc_base >= UINT64_C(0x100000000)) ? usc_base : G14V27_DEFAULT_USC_BASE;
}

void agxw_g14_v27_2_job_set_barriers(struct agxw_g17_job *job, uint32_t submit_fence,
                                     uint16_t vdm_barrier, uint16_t cdm_barrier)
{
    (void)job;
    (void)submit_fence;
    (void)vdm_barrier;
    (void)cdm_barrier;
}

void agxw_g14_v27_2_job_set_barriers_ctx(struct agxw_g17_job *job, uint32_t submit_fence,
                                         uint32_t context_id, uint16_t vdm_barrier,
                                         uint16_t cdm_barrier)
{
    (void)job;
    (void)submit_fence;
    (void)context_id;
    (void)vdm_barrier;
    (void)cdm_barrier;
}

void agxw_g14_v27_2_job_set_cluster_ta_mode(struct agxw_g17_job *job, uint32_t mode)
{
    (void)job;
    (void)mode; /* T8103 is single-cluster */
}

int agxw_g14_v27_2_job_prepare_graphics(struct agxw_g17_job *job, const void *command,
                                        size_t bytes)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted)
        return AGXW_G17_JOB_ERR_STATE;
    if (gs->order_count > 0u)
    {
        if (!agxw_g14_v27_2_job_can_pipeline(job, command, bytes))
            return AGXW_G17_JOB_ERR_BUSY;
    }
    else if (job->inflight_generation != 0u)
    {
        return AGXW_G17_JOB_ERR_BUSY;
    }
    if (command == NULL)
        return gs->has_cached_render ? 0 : AGXW_G17_JOB_ERR_STATE;
    return validate_render_cmd(job, job->vm, command, bytes, NULL, NULL, &job->refusal);
}

int agxw_g14_v27_2_job_check_command(
    struct agxw_g17_job *job, const void *command, size_t command_bytes, int compare,
    int (*vm_covers)(void *context, uint64_t va, uint64_t size, int write), void *vm_context,
    struct agxw_g17_job_refusal *refusal)
{
    int (*prev_fn)(void *, uint64_t, uint64_t, int);
    void *prev_ctx;
    int st;
    (void)compare;
    if (job == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    prev_fn = job->vm_covers;
    prev_ctx = job->vm_covers_context;
    job->vm_covers = vm_covers;
    job->vm_covers_context = vm_context;
    st = validate_render_cmd(job, job->vm, command, command_bytes, NULL, NULL, refusal);
    job->vm_covers = prev_fn;
    job->vm_covers_context = prev_ctx;
    return st;
}

int agxw_g14_v27_2_job_check_render_vm(struct agxw_g17_job *job,
                                       struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                       size_t bytes)
{
    if (job == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted || mapper == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    return validate_render_cmd(job, mapper, payload, bytes, NULL, NULL, &job->refusal);
}

int agxw_g14_v27_2_job_check_compute_vm(struct agxw_g17_job *job,
                                        struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                        size_t bytes)
{
    if (job == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted || mapper == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    return validate_compute_cmd(job, mapper, payload, bytes, NULL, &job->refusal);
}

int agxw_g14_v27_2_job_check_compute(struct agxw_g17_job *job, const void *payload, size_t bytes)
{
    if (job == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    return agxw_g14_v27_2_job_check_compute_vm(job, job->vm, payload, bytes);
}

int agxw_g14_v27_2_job_submit(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                              uint64_t tag, const struct agxw_g17_job_expect *expect)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    struct agxw_g14v27_boot_state *bs;
    struct agxw_g17_render_command cmd;
    struct g14v27_tile_info tile;
    uint32_t unit, slots[2], buf_op, ta_stamp, fs_stamp, ta_target = 0u, fs_target = 0u;
    uint8_t *ta_cmd_cpu, *ta_stream_cpu, *fs_cmd_cpu, *fs_stream_cpu;
    uint64_t ta_cmd_va, ta_stream_va, ta_track_va, ta_ts_va;
    uint64_t fs_cmd_va, fs_stream_va, fs_track_va, fs_ts_va;
    uint64_t ta_work[2], fs_work[2];
    struct g14v27_render_unit *ru;
    int pipelined, st;

    (void)expect;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        job->boot->g14 == NULL || !job->boot->running || job->boot->faulted)
        return AGXW_G17_JOB_ERR_STATE;
    bs = (struct agxw_g14v27_boot_state *)job->boot->g14;

    if (command != NULL)
    {
        st = validate_render_cmd(job, job->vm, command, command_bytes, &cmd, &tile, &job->refusal);
        if (st != 0)
            return st;
    }
    else
    {
        if (!gs->has_cached_render)
            return AGXW_G17_JOB_ERR_STATE;
        cmd = gs->cached_render;
        if (g14v27_compute_tiling(&cmd, bs->num_clusters > 0u ? bs->num_clusters : 1u, &tile) != 0)
            return AGXW_G17_JOB_ERR_TRANSLATE;
    }

    pipelined = (gs->order_count > 0u);
    if (pipelined)
    {
        if (!agxw_g14_v27_2_job_can_pipeline(job, command, command_bytes))
            return AGXW_G17_JOB_ERR_BUSY;
        if (tile.min_tvb_blocks > gs->pb_published_blocks)
            return AGXW_G17_JOB_ERR_BUSY;
    }
    else if (job->inflight_generation != 0u)
    {
        return AGXW_G17_JOB_ERR_BUSY;
    }

    /* Grow PB if needed (only when idle). */
    if (tile.min_tvb_blocks > gs->pb_blocks)
    {
        st = pb_ensure_blocks(job, gs, tile.min_tvb_blocks);
        if (st != 0)
            return st;
    }

    if (!gs->pb_initialized)
        buf_op = G14V27_BUFOP_REBUILD;
    else if (gs->pb_blocks > gs->pb_published_blocks)
        buf_op = G14V27_BUFOP_GROW;
    else
        buf_op = G14V27_BUFOP_NONE;

    if (buf_op != G14V27_BUFOP_NONE && gs->inflight_count > 0u)
        return AGXW_G17_JOB_ERR_BUSY;

    if (!pick_render_unit(gs, job->vm_ttb[0], &unit))
        return AGXW_G17_JOB_ERR_BUSY;
    ru = &gs->render[unit];

    st = ensure_render_unit_backing(job, gs, unit, &tile);
    if (st != 0)
        return st;

    st = agxw_g14_v27_2_pool_alloc_slots(job->boot, 2u, slots);
    if (st != 0)
        return AGXW_G17_JOB_ERR_BUSY;

    /* Scrub render unit on cross-VM switch or if previously dirtied. */
    if (!ru->clean || (ru->last_ttb0 != 0u && ru->last_ttb0 != job->vm_ttb[0]))
        scrub_render_unit(job->boot, ru);

    /* Populate 27.2 scene record (G14X shifts +0x10 and puts control_word VA at +0x0/+0x8). */
    {
        int is_x = g14j_is_x(bs);
        size_t s_sh = is_x ? 0x10u : 0u;
        uint32_t s_sz = is_x ? G14V27_SCENE_BYTES_G14X : G14V27_SCENE_BYTES;
        memset(ru->scene27.buf.cpu, 0, s_sz);
        if (is_x)
        {
            st64(ru->scene27.buf.cpu, 0x00u, ru->control_word.va);
            st64(ru->scene27.buf.cpu, 0x08u, ru->control_word.va);
        }
        st64(ru->scene27.buf.cpu, G14V27_SCENE_USER_BUF_OFF + s_sh,
             ru->scratch.va + RSCRATCH_USER_BUF_OFF);
        st64(ru->scene27.buf.cpu, G14V27_SCENE_STATS_OFF + s_sh, gs->pb_stats.va);
        clean_poc(job->boot, ru->scene27.buf.cpu, s_sz);
    }

    /* Allocate next stamps (step 0x100, matching Linux EventValue::next). */
    bs->queues[G14V27_DM_TILER].stamp_cur += G14V27_STAMP_STEP;
    bs->queues[G14V27_DM_FRAGMENT].stamp_cur += G14V27_STAMP_STEP;
    ta_stamp = bs->queues[G14V27_DM_TILER].stamp_cur;
    fs_stamp = bs->queues[G14V27_DM_FRAGMENT].stamp_cur;

    agxw_g14_v27_2_pool_slot_views(job->boot, slots[0], &ta_cmd_cpu, &ta_cmd_va, &ta_stream_cpu,
                                   &ta_stream_va, &ta_track_va, &ta_ts_va);
    agxw_g14_v27_2_pool_slot_views(job->boot, slots[1], &fs_cmd_cpu, &fs_cmd_va, &fs_stream_cpu,
                                   &fs_stream_va, &fs_track_va, &fs_ts_va);

    encode_g13_vertex(ta_cmd_cpu, ta_stream_cpu, ta_cmd_va, ta_stream_va, ta_track_va, ta_ts_va,
                      job->context, gs->sequence, ta_stamp, bs->queues[G14V27_DM_FRAGMENT].event_slot,
                      fs_stamp, bs, gs, ru, &cmd, &tile, buf_op);
    encode_g13_fragment(fs_cmd_cpu, fs_stream_cpu, fs_cmd_va, fs_stream_va, fs_track_va, fs_ts_va,
                        job->context, gs->sequence + 1u, fs_stamp, ta_stamp, bs, gs, ru, &cmd,
                        &tile);

    agxw_g14_v27_2_pool_flush_slot(job->boot, slots[0]);
    agxw_g14_v27_2_pool_flush_slot(job->boot, slots[1]);

    ta_work[0] = ta_cmd_va + G14V27_INITBUF_AT;
    ta_work[1] = ta_cmd_va;
    fs_work[0] = fs_cmd_va + G14V27_OWN_BARRIER_AT;
    fs_work[1] = fs_cmd_va;

    /* Always publish FRAGMENT (with its OwnBarrier waiting on ta_stamp) before TILER
     * so firmware always has the paired fragment command queued for frag_stamp even
     * when pipelining behind an in-flight render (matching g14_v27_2.rs:1688). */
    st = agxw_g14_v27_2_boot_stage_and_publish(job->boot, G14V27_DM_FRAGMENT, fs_work, 2u,
                                               &fs_target);
    if (st != 0)
    {
        bs->queues[G14V27_DM_TILER].stamp_cur -= G14V27_STAMP_STEP;
        bs->queues[G14V27_DM_FRAGMENT].stamp_cur -= G14V27_STAMP_STEP;
        return AGXW_G17_JOB_ERR_BUSY;
    }
    st = agxw_g14_v27_2_boot_stage_and_publish(
        job->boot, G14V27_DM_TILER, (buf_op != G14V27_BUFOP_NONE) ? ta_work : &ta_work[1],
        (buf_op != G14V27_BUFOP_NONE) ? 2u : 1u, &ta_target);
    if (st != 0)
    {
        job_fault(job, AGXW_G17_JOB_STAGE_PUBLISH, AGXW_G17_JOB_ERR_FIRMWARE, (uint64_t)(uint32_t)st);
        return AGXW_G17_JOB_ERR_FIRMWARE;
    }

    agxw_g14_v27_2_pool_mark_published(job->boot, slots[0]);
    agxw_g14_v27_2_pool_mark_published(job->boot, slots[1]);

    /* Record active render parameters before kicking hardware so fault VDM capture works. */
    job->parameters.encoder = cmd.vdm_base;
    job->parameters.width = cmd.width;
    job->parameters.height = cmd.height;
    job->parameters.layers = cmd.layers;
    job->parameters.tib_blocks = tile.tib_blocks;

    /* Update parameter buffer binding state & increment PB counter (g14_v27_2_render.rs:254). */
    gs->pb_initialized = 1u;
    gs->pb_published_blocks = gs->pb_blocks;
    gs->pb_counter_val++;
    st32(gs->pb_counter.buf.cpu, 0x00u, gs->pb_counter_val);
    clean_poc(job->boot, gs->pb_counter.buf.cpu, 0x40u);
    mem_barrier(job->boot);

    /* Kick doorbells: FRAGMENT then TILER. */
    st = agxw_g14_v27_2_boot_kick_dm(job->boot, G14V27_DM_FRAGMENT);
    if (st != 0)
    {
        job_fault(job, AGXW_G17_JOB_STAGE_PUBLISH, AGXW_G17_JOB_ERR_FIRMWARE,
                  (uint64_t)(uint32_t)st);
        return AGXW_G17_JOB_ERR_FIRMWARE;
    }
    job->trace.doorbells++;
    st = agxw_g14_v27_2_boot_kick_dm(job->boot, G14V27_DM_TILER);
    if (st != 0)
    {
        job_fault(job, AGXW_G17_JOB_STAGE_PUBLISH, AGXW_G17_JOB_ERR_FIRMWARE,
                  (uint64_t)(uint32_t)st);
        return AGXW_G17_JOB_ERR_FIRMWARE;
    }
    job->trace.doorbells++;
    gs->abandoned_drain_ok = 0u;

    /* Track in-flight render & order ring. */
    {
        uint32_t gen = ++gs->draw_ordinal;
        uint32_t ridx = (gs->inflight_head + gs->inflight_count) % G14V27_RENDER_MAX_INFLIGHT;
        uint32_t oidx = (gs->order_head + gs->order_count) % G14V27_ORDER_RING;
        struct g14v27_inflight_render *ir = &gs->inflight[ridx];
        uint64_t now = now_counter(job->boot);

        ir->generation = gen;
        ir->unit = unit;
        ir->order_idx = oidx;
        ir->ta_slot = slots[0];
        ir->fs_slot = slots[1];
        ir->ta_stamp = ta_stamp;
        ir->fs_stamp = fs_stamp;
        ir->ta_target = ta_target;
        ir->fs_target = fs_target;
        ir->fs_published = 1u;
        ir->fs_work[0] = fs_work[0];
        ir->fs_work[1] = fs_work[1];
        ir->polls = 0u;
        ir->tag = tag;
        ir->since = now;

        gs->order_is_compute[oidx] = 0u;
        gs->order_done[oidx] = 0u;
        gs->order_gen[oidx] = gen;
        gs->order_tag[oidx] = tag;
        gs->order_count++;
        gs->inflight_count++;
        gs->last_submitted_is_compute = 0u;
        gs->sequence += 2u;
        gs->last_ta_stamp = ta_stamp;
        gs->last_fs_stamp = fs_stamp;
        gs->next_render_unit = (unit + 1u) % G14V27_RENDER_UNITS;

        ru->clean = 0u;
        ru->last_ttb0 = job->vm_ttb[0];
        if (tile.tpc_size > ru->tpc_dirty)
            ru->tpc_dirty = tile.tpc_size;
        if (tile.tilemap_size > ru->tilemap_dirty)
            ru->tilemap_dirty = tile.tilemap_size;

        gs->cached_render = cmd;
        gs->has_cached_render = 1u;
        job->submitted_generation = gen;
        job->needs_command = 0u;

        {
            struct agxw_g17_job_generation *gr = &job->generations[(gen - 1u) % AGXW_G17_JOB_GENERATIONS];
            memset(gr, 0, sizeof(*gr));
            gr->generation = gen;
            gr->draw_counter = now;
            gr->tib_blocks = tile.tib_blocks;
            if (job->generation_count < AGXW_G17_JOB_GENERATIONS)
                job->generation_count++;
        }

        sync_job_head(job, gs, (uint32_t)AGXW_G17_JOB_STAGE_DRAW_POLL);
    }
    return 0;
}

int agxw_g14_v27_2_job_submit_compute(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                      uint64_t tag)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    struct agxw_g14v27_boot_state *bs;
    struct agxw_g17_compute_command cmd;
    struct agxw_g14v27_compute_desc desc;
    struct g14v27_compute_unit *cu;
    uint32_t unit, slots[2], cp_stamp, cp_target = 0u;
    uint8_t *cmd_cpu, *stream_cpu;
    uint64_t cmd_va, stream_va, track_va, ts_va;
    int st;

    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        job->boot->g14 == NULL || !job->boot->running || job->boot->faulted)
        return AGXW_G17_JOB_ERR_STATE;
    bs = (struct agxw_g14v27_boot_state *)job->boot->g14;

    st = validate_compute_cmd(job, job->vm, payload, bytes, &cmd, &job->refusal);
    if (st != 0)
        return st;

    if (gs->order_count > 0u)
    {
        if (!agxw_g14_v27_2_job_can_pipeline_compute_cmd(job, payload, bytes))
            return AGXW_G17_JOB_ERR_BUSY;
    }
    else if (job->inflight_generation != 0u)
    {
        return AGXW_G17_JOB_ERR_BUSY;
    }

    if (!pick_compute_unit(gs, job->vm_ttb[0], &unit))
        return AGXW_G17_JOB_ERR_BUSY;
    cu = &gs->compute[unit];

    st = agxw_g14_v27_2_pool_alloc_slots(job->boot, 1u, slots);
    if (st != 0)
        return AGXW_G17_JOB_ERR_BUSY;

    if (!cu->scrubbed || (cu->last_ttb0 != 0u && cu->last_ttb0 != job->vm_ttb[0]))
        scrub_compute_unit(job->boot, cu);

    bs->queues[G14V27_DM_COMPUTE].stamp_cur += G14V27_STAMP_STEP;
    cp_stamp = bs->queues[G14V27_DM_COMPUTE].stamp_cur;

    agxw_g14_v27_2_pool_slot_views(job->boot, slots[0], &cmd_cpu, &cmd_va, &stream_cpu, &stream_va,
                                   &track_va, &ts_va);

    memset(&desc, 0, sizeof(desc));
    desc.cmd_va = cmd_va;
    desc.stream_va = stream_va;
    desc.tracking_va = track_va;
    desc.timestamps_va = ts_va;
    desc.queue_va = bs->queues[G14V27_DM_COMPUTE].queue.va;
    desc.slot = bs->queues[G14V27_DM_COMPUTE].event_slot;
    desc.stamp_va = agxw_g14_v27_2_boot_stamp_va(bs, desc.slot);
    desc.fw_stamp_va = agxw_g14_v27_2_boot_fw_stamp_va(bs, desc.slot);
    desc.compute_state_va = bs->queues[G14V27_DM_COMPUTE].engine_state_va;
    desc.stamp_value = cp_stamp;
    desc.context = job->context;
    desc.sequence = gs->sequence;
    desc.cdm_base = cmd.control_stream_base;
    desc.cdm_end = cmd.control_stream_end;
    desc.usc_base = (gs->usc_base != 0u) ? gs->usc_base : G14V27_DEFAULT_USC_BASE;
    desc.preempt_va = cu->preempt.va;
    desc.preempt1_size = (bs->chip != NULL) ? bs->chip->compute_preempt1_size
                                            : G14V27_COMPUTE_PREEMPT1_SIZE;
    desc.is_g14x = (bs->chip != NULL) ? bs->chip->is_g14x : 0u;
    desc.helper_binary = cmd.helper.binary;
    desc.helper_data = cmd.helper.data;
    desc.helper_config = cmd.helper.config;
    desc.sampler_heap = cmd.sampler_heap;
    desc.sampler_count = cmd.sampler_count;

    if (agxw_g14_v27_2_encode_compute(cmd_cpu, G14V27_CMD_STRIDE, stream_cpu, G14V27_STREAM_STRIDE,
                                      &desc) != 0)
    {
        bs->queues[G14V27_DM_COMPUTE].stamp_cur -= G14V27_STAMP_STEP;
        return AGXW_G17_JOB_ERR_ENCODE;
    }

    agxw_g14_v27_2_pool_flush_slot(job->boot, slots[0]);

    st = agxw_g14_v27_2_boot_stage_and_publish(job->boot, G14V27_DM_COMPUTE, &cmd_va, 1u,
                                               &cp_target);
    if (st != 0)
    {
        bs->queues[G14V27_DM_COMPUTE].stamp_cur -= G14V27_STAMP_STEP;
        return AGXW_G17_JOB_ERR_BUSY;
    }

    agxw_g14_v27_2_pool_mark_published(job->boot, slots[0]);

    st = agxw_g14_v27_2_boot_kick_dm(job->boot, G14V27_DM_COMPUTE);
    if (st != 0)
    {
        job_fault(job, AGXW_G17_JOB_STAGE_COMPUTE_DISPATCH, AGXW_G17_JOB_ERR_FIRMWARE,
                  (uint64_t)(uint32_t)st);
        return AGXW_G17_JOB_ERR_FIRMWARE;
    }
    job->trace.doorbells++;
    gs->abandoned_drain_ok = 0u;

    {
        uint32_t gen = ++gs->compute_ordinal;
        uint32_t cidx = (gs->cp_inflight_head + gs->cp_inflight_count) % G14V27_COMPUTE_UNITS;
        uint32_t oidx = (gs->order_head + gs->order_count) % G14V27_ORDER_RING;
        struct g14v27_inflight_compute *ic = &gs->cp_inflight[cidx];
        uint64_t now = now_counter(job->boot);

        ic->generation = gen;
        ic->unit = unit;
        ic->order_idx = oidx;
        ic->cp_slot = slots[0];
        ic->cp_stamp = cp_stamp;
        ic->cp_target = cp_target;
        ic->polls = 0u;
        ic->cs_base = cmd.control_stream_base;
        ic->cs_end = cmd.control_stream_end;
        ic->tag = tag;
        ic->since = now;

        gs->order_is_compute[oidx] = 1u;
        gs->order_done[oidx] = 0u;
        gs->order_gen[oidx] = gen;
        gs->order_tag[oidx] = tag;
        gs->order_count++;
        gs->cp_inflight_count++;
        gs->last_submitted_is_compute = 1u;
        gs->sequence++;
        gs->last_cp_stamp = cp_stamp;
        gs->next_compute_unit = (unit + 1u) % G14V27_COMPUTE_UNITS;

        cu->scrubbed = 0u;
        cu->last_ttb0 = job->vm_ttb[0];

        job->compute_submitted_generation = gen;
        job->compute_submits++;
        sync_job_head(job, gs, (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_POLL);
    }
    return 0;
}

/* ---- Service & retirement ---------------------------------------------------------- */

static void retire_ready_engines(struct agxw_g17_job *job, struct agxw_g14v27_job_state *gs)
{
    struct agxw_g14v27_boot_state *bs = (struct agxw_g14v27_boot_state *)job->boot->g14;
    uint32_t ta_slot = bs->queues[G14V27_DM_TILER].event_slot;
    uint32_t fs_slot = bs->queues[G14V27_DM_FRAGMENT].event_slot;
    uint32_t cp_slot = bs->queues[G14V27_DM_COMPUTE].event_slot;

    /* 1. Retire completed renders; if the new head has a pending pipelined FS, publish & kick it! */
    while (gs->inflight_count > 0u)
    {
        struct g14v27_inflight_render *ir = &gs->inflight[gs->inflight_head];
        uint32_t ta_cur, fs_cur;

        if (!ir->fs_published)
        {
            uint32_t fs_tgt = 0u;
            if (agxw_g14_v27_2_boot_stage_and_publish(job->boot, G14V27_DM_FRAGMENT, ir->fs_work,
                                                      2u, &fs_tgt) == 0)
            {
                ir->fs_target = fs_tgt;
                ir->fs_published = 1u;
                agxw_g14_v27_2_pool_mark_published(job->boot, ir->fs_slot);
                (void)agxw_g14_v27_2_boot_kick_dm(job->boot, G14V27_DM_FRAGMENT);
                job->trace.doorbells++;
            }
            else
            {
                break;
            }
        }

        ta_cur = agxw_g14_v27_2_boot_read_stamp(job->boot, ta_slot);
        fs_cur = agxw_g14_v27_2_boot_read_stamp(job->boot, fs_slot);
        if (!agxw_g14_v27_2_boot_dm_retired(job->boot, G14V27_DM_TILER, ir->ta_target) ||
            !agxw_g14_v27_2_boot_dm_retired(job->boot, G14V27_DM_FRAGMENT, ir->fs_target) ||
            !stamp_reached(ta_cur, ir->ta_stamp) || !stamp_reached(fs_cur, ir->fs_stamp))
            break;

        /* Cache hardware timestamps before freeing pool slots. */
        {
            struct g14v27_r_ts_entry *te = &gs->r_ts_cache[ir->generation & 63u];
            te->gen = ir->generation;
            agxw_g14_v27_2_pool_read_ts(job->boot, ir->ta_slot, &te->ts[0], &te->ts[1]);
            agxw_g14_v27_2_pool_read_ts(job->boot, ir->fs_slot, &te->ts[2], &te->ts[3]);
        }

        agxw_g14_v27_2_pool_retire_slot(job->boot, ir->ta_slot);
        agxw_g14_v27_2_pool_retire_slot(job->boot, ir->fs_slot);

        {
            struct agxw_g17_job_generation *gr =
                &job->generations[(ir->generation - 1u) % AGXW_G17_JOB_GENERATIONS];
            if (gr->generation == ir->generation)
            {
                gr->status = 0;
                gr->polls = ir->polls;
                gr->done_counter = now_counter(job->boot);
            }
        }

        job->generation = ir->generation;
        job->succeeded = 1u;
        gs->order_done[ir->order_idx] = 1u;
        gs->inflight_head = (gs->inflight_head + 1u) % G14V27_RENDER_MAX_INFLIGHT;
        gs->inflight_count--;
    }

    /* 2. Retire completed computes. */
    while (gs->cp_inflight_count > 0u)
    {
        struct g14v27_inflight_compute *ic = &gs->cp_inflight[gs->cp_inflight_head];
        uint32_t cp_cur = agxw_g14_v27_2_boot_read_stamp(job->boot, cp_slot);
        if (!agxw_g14_v27_2_boot_dm_retired(job->boot, G14V27_DM_COMPUTE, ic->cp_target) ||
            !stamp_reached(cp_cur, ic->cp_stamp))
            break;

        {
            struct g14v27_cp_ts_entry *te = &gs->cp_ts_cache[ic->generation & 63u];
            te->gen = ic->generation;
            agxw_g14_v27_2_pool_read_ts(job->boot, ic->cp_slot, &te->ts[0], &te->ts[1]);
        }

        agxw_g14_v27_2_pool_retire_slot(job->boot, ic->cp_slot);
        job->compute_generation = ic->generation;
        job->compute_retired++;
        gs->order_done[ic->order_idx] = 1u;
        gs->cp_inflight_head = (gs->cp_inflight_head + 1u) % G14V27_COMPUTE_UNITS;
        gs->cp_inflight_count--;
    }
}

int agxw_g14_v27_2_job_service(struct agxw_g17_job *job, uint64_t *tag)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    int st;

    if (job == NULL || gs == NULL || !job->published)
        return AGXW_G17_JOB_SERVICE_IDLE;
    if (job->faulted || job->boot == NULL || job->boot->faulted)
        return AGXW_G17_JOB_ERR_FIRMWARE;

    st = agxw_g14_v27_2_boot_poll(job->boot);
    agxw_g14_v27_2_pool_acknowledge(job->boot);
    if (st != 0 || agxw_g14_v27_2_boot_halted(job->boot))
    {
        /* Leave boot->faulted clear so caller can run same-boot 4-phase recovery. */
        agxw_g14_v27_2_boot_clear_fault_capture(job->boot);
        agxw_g14_v27_2_boot_capture_fault_snapshot(job->boot);
        return AGXW_G17_JOB_ERR_FIRMWARE;
    }

    if (gs->order_count == 0u || job->inflight_generation == 0u)
        return AGXW_G17_JOB_SERVICE_IDLE;

    retire_ready_engines(job, gs);
    if (gs->order_done[gs->order_head] != 0u)
    {
        uint32_t oi = gs->order_head;
        uint8_t was_cp = gs->order_is_compute[oi];
        uint64_t done_tag = gs->order_tag[oi];
        gs->order_done[oi] = 0u;
        gs->order_head = (oi + 1u) % G14V27_ORDER_RING;
        gs->order_count--;
        sync_job_head(job, gs,
                      was_cp != 0u ? (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_DONE
                                   : (uint32_t)AGXW_G17_JOB_STAGE_DONE);
        if (tag != NULL)
            *tag = done_tag;
        return AGXW_G17_JOB_SERVICE_RETIRED;
    }

    if (gs->order_is_compute[gs->order_head] != 0u)
    {
        struct g14v27_inflight_compute *ic;
        if (gs->cp_inflight_count == 0u)
            return AGXW_G17_JOB_SERVICE_IDLE;
        ic = &gs->cp_inflight[gs->cp_inflight_head];
        ic->polls++;
        job->compute_polls++;
        job->inflight_polls = ic->polls;
        if (deadline_expired(job->boot, ic->since, COMPUTE_TIMEOUT_US, ic->polls, 200000u))
        {
            const struct agxw_g14v27_boot_state *bs =
                (const struct agxw_g14v27_boot_state *)job->boot->g14;
            uint32_t cur = agxw_g14_v27_2_boot_read_stamp(
                job->boot, bs->queues[G14V27_DM_COMPUTE].event_slot);
            uint64_t detail = ((uint64_t)cur << 32) | ic->cp_stamp;
            job->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_POLL;
            if (job->trace.status == 0)
            {
                job->trace.failed_stage = (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_POLL;
                job->trace.status = AGXW_G17_JOB_ERR_TIMEOUT;
                job->trace.detail = detail;
            }
            agxw_g14_v27_2_boot_clear_fault_capture(job->boot);
            agxw_g14_v27_2_boot_capture_fault_snapshot(job->boot);
            return AGXW_G17_JOB_ERR_TIMEOUT;
        }
        return AGXW_G17_JOB_SERVICE_PENDING;
    }

    {
        struct g14v27_inflight_render *ir;
        uint64_t budget;
        if (gs->inflight_count == 0u)
            return AGXW_G17_JOB_SERVICE_IDLE;
        ir = &gs->inflight[gs->inflight_head];
        ir->polls++;
        job->trace.draw_polls++;
        job->inflight_polls = ir->polls;
        budget = (ir->generation == 1u) ? FIRST_RENDER_TIMEOUT_US : NEXT_RENDER_TIMEOUT_US;
        if (deadline_expired(job->boot, ir->since, budget, ir->polls, 200000u))
        {
            const struct agxw_g14v27_boot_state *bs =
                (const struct agxw_g14v27_boot_state *)job->boot->g14;
            uint32_t cur = agxw_g14_v27_2_boot_read_stamp(
                job->boot, bs->queues[G14V27_DM_FRAGMENT].event_slot);
            uint64_t detail = ((uint64_t)cur << 32) | ir->fs_stamp;
            job->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_DRAW_POLL;
            if (job->trace.status == 0)
            {
                job->trace.failed_stage = (uint32_t)AGXW_G17_JOB_STAGE_DRAW_POLL;
                job->trace.status = AGXW_G17_JOB_ERR_TIMEOUT;
                job->trace.detail = detail;
            }
            agxw_g14_v27_2_boot_clear_fault_capture(job->boot);
            agxw_g14_v27_2_boot_capture_fault_snapshot(job->boot);
            return AGXW_G17_JOB_ERR_TIMEOUT;
        }
    }
    return AGXW_G17_JOB_SERVICE_PENDING;
}

/* ---- 4-Phase Same-Boot Recovery ---------------------------------------------------- */

static void g14v27_job_on_phase1(void *ctx, int stopped_tiler)
{
    struct agxw_g17_job *job = (struct agxw_g17_job *)ctx;
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    if (job == NULL || gs == NULL || !stopped_tiler)
        return;

    /* Firmware is at phase 1 with every queue stopped: clear active render TPCs so any
     * fragment pass run after a stopped tiler finds no tiles (g14_v27_2.rs:2125). */
    for (uint32_t i = 0u; i < gs->inflight_count; i++)
    {
        uint32_t idx = (gs->inflight_head + i) % G14V27_RENDER_MAX_INFLIGHT;
        uint32_t u = gs->inflight[idx].unit;
        if (u < G14V27_RENDER_UNITS && gs->render[u].tpc_dirty > 0u)
        {
            zero_chunked_prefix(job->boot, gs->render[u].tpc, gs->render[u].tpc_chunks, CHUNK_4M,
                                gs->render[u].tpc_dirty);
        }
    }
    mem_barrier(job->boot);
}

static int g14v27_queues_drained(struct agxw_g17_boot *b)
{
    for (uint32_t dm = 0u; dm < 3u; dm++)
    {
        uint32_t ret = 0u, fet = 0u, head = 0u;
        agxw_g14_v27_2_boot_dm_cursors(b, dm, &ret, &fet, &head);
        if (ret != head || fet != head)
            return 0;
    }
    return 1;
}

static int recover_end(struct agxw_g17_job *job, struct agxw_g15_recover_diag *d,
                       uint64_t attempt_start, uint32_t step, int step_status, int ret)
{
    if (d != NULL)
    {
        uint64_t elapsed = now_counter(job->boot) - attempt_start;
        uint32_t us = (job->boot != NULL && job->boot->ticks_per_us != 0u)
                          ? (uint32_t)(elapsed / (uint64_t)job->boot->ticks_per_us)
                          : 0u;
        d->elapsed_us = us;
        d->fail_step = step;
        d->fail_status = step_status;
        if (ret == 0)
            d->succeeded++;
        else
            d->failed++;
    }
    return ret;
}

int agxw_g14_v27_2_job_recover(struct agxw_g17_job *job)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    struct agxw_g15_recover_diag *d =
        (job != NULL && job->boot != NULL) ? agxw_g14_v27_2_boot_recover_diag(job->boot) : NULL;
    struct agxw_g14v27_boot_state *bs;
    uint64_t attempt_start, window_start, idle_since = 0u;
    uint32_t halt_budget, polls = 0u, total_polls = 0u, further_halts = 0u, idle_polls = 0u;
    int st;

    if (job == NULL || gs == NULL || !job->published || job->boot == NULL ||
        job->boot->g14 == NULL || !job->boot->running || job->boot->faulted ||
        job->boot->powered_off)
    {
        if (d != NULL)
        {
            d->attempts++;
            d->fail_step = AGXW_G15_RECOVER_PRECHECK;
            d->fail_status = AGXW_G17_JOB_ERR_STATE;
            d->failed++;
        }
        return AGXW_G17_JOB_ERR_STATE;
    }
    bs = (struct agxw_g14v27_boot_state *)job->boot->g14;
    attempt_start = now_counter(job->boot);
    halt_budget = gs->order_count + RECOVER_MIN_HALTS;
    if (halt_budget > RECOVER_MAX_HALTS)
        halt_budget = RECOVER_MAX_HALTS;
    if (d != NULL)
    {
        d->attempts++;
        d->further_halts = 0u;
        d->halt_budget = halt_budget;
        d->drain_polls = 0u;
        d->entry_order_count = gs->order_count;
        d->entry_render_inflight = gs->inflight_count;
        d->entry_compute_inflight = gs->cp_inflight_count;
    }

    /* 1. Phase 1 -> 2 -> 3 -> 0 firmware recovery handshake. */
    st = agxw_g14_v27_2_boot_recover(job->boot, gs->order_count != 0u ? 1 : 0,
                                     g14v27_job_on_phase1, job);
    if (st != 0)
        return recover_end(job, d, attempt_start, AGXW_G15_RECOVER_HANDSHAKE, st,
                           AGXW_G17_JOB_ERR_FIRMWARE);

    /* 2. Drain stopped commands from TA/FS/CP queues, answering any further halts. */
    window_start = now_counter(job->boot);
    while (!g14v27_queues_drained(job->boot))
    {
        st = agxw_g14_v27_2_boot_drain_recovery_rings(job->boot);
        if (st != 0)
            return recover_end(job, d, attempt_start, AGXW_G15_RECOVER_RINGS, st,
                               AGXW_G17_JOB_ERR_FIRMWARE);
        if (agxw_g14_v27_2_boot_phase(job->boot) == 1u)
        {
            if (further_halts >= halt_budget)
                return recover_end(job, d, attempt_start, AGXW_G15_RECOVER_HALT_BUDGET,
                                   (int)further_halts, AGXW_G17_JOB_ERR_FIRMWARE);
            further_halts++;
            if (d != NULL)
                d->further_halts = further_halts;
            st = agxw_g14_v27_2_boot_recover(job->boot, 1, g14v27_job_on_phase1, job);
            if (st != 0)
                return recover_end(job, d, attempt_start, AGXW_G15_RECOVER_REHANDSHAKE, st,
                                   AGXW_G17_JOB_ERR_FIRMWARE);
            window_start = now_counter(job->boot);
            polls = 0u;
            idle_polls = 0u;
            continue;
        }
        /* Check if queues are idle/consumed for settle window. */
        {
            uint32_t dm, all_fetched = 1u;
            for (dm = 0u; dm < 3u; dm++)
            {
                uint32_t ret = 0u, fet = 0u, head = 0u;
                agxw_g14_v27_2_boot_dm_cursors(job->boot, dm, &ret, &fet, &head);
                if (fet != head)
                    all_fetched = 0u;
            }
            if (all_fetched)
            {
                if (idle_polls == 0u)
                    idle_since = now_counter(job->boot);
                idle_polls++;
                if (deadline_expired(job->boot, idle_since, RECOVER_IDLE_SETTLE_US, idle_polls,
                                     200u))
                {
                    if (d != NULL)
                        d->abandoned_stamp_drains++;
                    gs->abandoned_drain_ok = 1u;
                    break;
                }
            }
            else
            {
                idle_polls = 0u;
            }
        }
        polls++;
        total_polls++;
        if (d != NULL)
            d->drain_polls = total_polls;
        if (deadline_expired(job->boot, attempt_start, RECOVER_TOTAL_US, total_polls, 15000u))
            return recover_end(job, d, attempt_start, AGXW_G15_RECOVER_TOTAL_BUDGET,
                               AGXW_G17_JOB_ERR_TIMEOUT, AGXW_G17_JOB_ERR_TIMEOUT);
        if (deadline_expired(job->boot, window_start, UINT64_C(500000), polls, 5000u))
            return recover_end(job, d, attempt_start, AGXW_G15_RECOVER_DRAIN_WINDOW,
                               AGXW_G17_JOB_ERR_TIMEOUT, AGXW_G17_JOB_ERR_TIMEOUT);
        agxw_g17_boot_sleep(job->boot, 100u);
    }
    (void)recover_end(job, d, attempt_start, AGXW_G15_RECOVER_OK, 0, 0);

    /* 3. Retire all in-flight pool slots, reset PB render_info for Rebuild, scrub units. */
    for (uint32_t i = 0u; i < gs->inflight_count; i++)
    {
        uint32_t idx = (gs->inflight_head + i) % G14V27_RENDER_MAX_INFLIGHT;
        agxw_g14_v27_2_pool_retire_slot(job->boot, gs->inflight[idx].ta_slot);
        agxw_g14_v27_2_pool_retire_slot(job->boot, gs->inflight[idx].fs_slot);
    }
    for (uint32_t i = 0u; i < gs->cp_inflight_count; i++)
    {
        uint32_t idx = (gs->cp_inflight_head + i) % G14V27_COMPUTE_UNITS;
        agxw_g14_v27_2_pool_retire_slot(job->boot, gs->cp_inflight[idx].cp_slot);
    }
    agxw_g14_v27_2_pool_acknowledge(job->boot);

    /* Re-initialize render_info cleanly so next render emits InitBuffer Rebuild (type 6). */
    write_render_info(job->boot, gs);
    gs->pb_initialized = 0u;
    gs->pb_published_blocks = 0u;

    for (uint32_t k = 0u; k < G14V27_RENDER_UNITS; k++)
    {
        gs->render[k].clean = 0u;
        scrub_render_unit(job->boot, &gs->render[k]);
        gs->render[k].last_ttb0 = 0u;
    }
    for (uint32_t k = 0u; k < G14V27_COMPUTE_UNITS; k++)
    {
        scrub_compute_unit(job->boot, &gs->compute[k]);
        gs->compute[k].last_ttb0 = 0u;
    }

    /* Sync stamps forward to last allocated target so future stamp_reached checks stay clean.
     * Note: event stamps use G14V27_EVENT_STAMP_STRIDE (0x40), NOT pool timestamp stride (0x80). */
    for (uint32_t dm = 0u; dm < 3u; dm++)
    {
        uint32_t slot = bs->queues[dm].event_slot & 127u;
        uint32_t cur = bs->queues[dm].stamp_cur;
        size_t off = (size_t)slot * G14V27_EVENT_STAMP_STRIDE;
        st32(bs->stamps.buf.cpu, off, cur);
        st32(bs->fw_stamps.buf.cpu, off, cur);
        clean_poc(job->boot, (const uint8_t *)bs->stamps.buf.cpu + off,
                  G14V27_EVENT_STAMP_STRIDE);
        clean_poc(job->boot, (const uint8_t *)bs->fw_stamps.buf.cpu + off,
                  G14V27_EVENT_STAMP_STRIDE);
    }

    gs->inflight_head = 0u;
    gs->inflight_count = 0u;
    gs->cp_inflight_head = 0u;
    gs->cp_inflight_count = 0u;
    gs->order_head = 0u;
    gs->order_count = 0u;
    memset(gs->order_done, 0, sizeof(gs->order_done));
    memset(gs->r_ts_cache, 0, sizeof(gs->r_ts_cache));
    memset(gs->cp_ts_cache, 0, sizeof(gs->cp_ts_cache));
    gs->inflight_is_compute = 0u;

    job->generation = gs->draw_ordinal;
    job->compute_generation = gs->compute_ordinal;
    job->inflight_generation = 0u;
    job->inflight_count = 0u;
    job->inflight_polls = 0u;
    job->inflight_phase = (uint32_t)AGXW_G17_JOB_PHASE_NONE;
    job->faulted = 0u;
    job->trace.faulted = 0u;
    job->needs_command = 1u;
    job->scrubbed = 1u;

    mem_barrier(job->boot);
    agxw_g17_boot_invalidate_asid(job->boot, job->context);
    return 0;
}

void agxw_g14_v27_2_job_fail_stop(struct agxw_g17_job *job, int status, uint64_t detail)
{
    struct agxw_g14v27_job_state *gs;
    enum agxw_g17_job_stage stage;
    if (job == NULL)
        return;
    gs = (struct agxw_g14v27_job_state *)job->g14;
    stage = (gs != NULL && gs->inflight_is_compute) ? AGXW_G17_JOB_STAGE_COMPUTE_POLL
                                                    : AGXW_G17_JOB_STAGE_DRAW_POLL;
    job_fault(job, stage, status, detail);
}

/* ---- Retirement, pipelining, timestamps & VM handoff ------------------------------- */

int agxw_g14_v27_2_job_retirement_proven(struct agxw_g17_job *job)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    struct agxw_g14v27_boot_state *bs;

    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        job->boot->g14 == NULL || !job->boot->running || job->boot->faulted ||
        job->inflight_generation != 0u || gs->order_count != 0u || gs->inflight_count != 0u ||
        gs->cp_inflight_count != 0u)
        return 0;

    bs = (struct agxw_g14v27_boot_state *)job->boot->g14;
    if (!g14v27_queues_drained(job->boot))
    {
        if (!gs->abandoned_drain_ok)
            return 0;
        for (uint32_t dm = 0u; dm < 3u; dm++)
        {
            uint32_t ret = 0u, fet = 0u, head = 0u;
            agxw_g14_v27_2_boot_dm_cursors(job->boot, dm, &ret, &fet, &head);
            if (fet != head)
                return 0;
        }
    }
    if (gs->draw_ordinal != 0u)
    {
        uint32_t ta = agxw_g14_v27_2_boot_read_stamp(job->boot, bs->queues[G14V27_DM_TILER].event_slot);
        uint32_t fs =
            agxw_g14_v27_2_boot_read_stamp(job->boot, bs->queues[G14V27_DM_FRAGMENT].event_slot);
        if (!stamp_reached(ta, gs->last_ta_stamp) || !stamp_reached(fs, gs->last_fs_stamp))
            return 0;
    }
    if (gs->compute_ordinal != 0u)
    {
        uint32_t cp =
            agxw_g14_v27_2_boot_read_stamp(job->boot, bs->queues[G14V27_DM_COMPUTE].event_slot);
        if (!stamp_reached(cp, gs->last_cp_stamp))
            return 0;
    }
    return 1;
}

int agxw_g14_v27_2_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted || generation == 0u ||
        generation > job->generation)
        return 0;
    if (gs->order_count == 0u)
        return agxw_g14_v27_2_job_retirement_proven(job);
    for (uint32_t i = 0u; i < gs->inflight_count; i++)
    {
        uint32_t idx = (gs->inflight_head + i) % G14V27_RENDER_MAX_INFLIGHT;
        if (gs->inflight[idx].generation == generation)
            return 0;
    }
    return 1;
}

int agxw_g14_v27_2_job_compute_generation_retired_proven(struct agxw_g17_job *job,
                                                         uint32_t generation)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted || generation == 0u ||
        generation > job->compute_generation)
        return 0;
    if (gs->order_count == 0u)
        return agxw_g14_v27_2_job_retirement_proven(job);
    for (uint32_t i = 0u; i < gs->cp_inflight_count; i++)
    {
        uint32_t idx = (gs->cp_inflight_head + i) % G14V27_COMPUTE_UNITS;
        if (gs->cp_inflight[idx].generation == generation)
            return 0;
    }
    return 1;
}

int agxw_g14_v27_2_job_can_pipeline(const struct agxw_g17_job *job, const void *command,
                                    size_t bytes)
{
    const struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (const struct agxw_g14v27_job_state *)job->g14 : NULL;
    uint32_t limit;
    (void)command;
    (void)bytes;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted)
        return 0;
    limit = (job->ops.max_inflight != 0u && job->ops.max_inflight < G14V27_RENDER_MAX_INFLIGHT)
                ? job->ops.max_inflight
                : G14V27_RENDER_MAX_INFLIGHT;
    /* Pipeline up to 2 renders when no compute is in flight and PB is initialized & stable. */
    return gs->pb_initialized != 0u && gs->pb_blocks == gs->pb_published_blocks &&
           gs->cp_inflight_count == 0u && gs->order_count > 0u &&
           gs->order_count < G14V27_ORDER_RING && gs->inflight_count < limit &&
           gs->draw_ordinal < 0x00fffeffu;
}

int agxw_g14_v27_2_job_can_pipeline_compute_cmd(const struct agxw_g17_job *job, const void *payload,
                                                size_t bytes)
{
    const struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (const struct agxw_g14v27_job_state *)job->g14 : NULL;
    (void)payload;
    (void)bytes;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted)
        return 0;
    /* Serialize compute against active renders; pipeline compute-to-compute on CP queue. */
    return gs->inflight_count == 0u && gs->order_count > 0u &&
           gs->order_count < G14V27_ORDER_RING && gs->cp_inflight_count < G14V27_COMPUTE_UNITS &&
           gs->compute_ordinal < 0x00fffeffu;
}

int agxw_g14_v27_2_job_can_pipeline_compute(const struct agxw_g17_job *job)
{
    return agxw_g14_v27_2_job_can_pipeline_compute_cmd(job, NULL, 0u);
}

int agxw_g14_v27_2_job_needs_settle(const struct agxw_g17_job *job)
{
    const struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (const struct agxw_g14v27_job_state *)job->g14 : NULL;
    const struct agxw_g14v27_boot_state *bs;
    if (job == NULL || gs == NULL || job->boot == NULL || job->boot->g14 == NULL || job->faulted ||
        gs->order_count == 0u || job->inflight_generation == 0u)
        return 0;
    if (gs->order_done[gs->order_head] != 0u)
        return 1;
    bs = (const struct agxw_g14v27_boot_state *)job->boot->g14;
    if (gs->order_is_compute[gs->order_head] != 0u)
    {
        if (gs->cp_inflight_count > 0u)
        {
            const struct g14v27_inflight_compute *ic = &gs->cp_inflight[gs->cp_inflight_head];
            uint32_t cur = agxw_g14_v27_2_boot_read_stamp(
                job->boot, bs->queues[G14V27_DM_COMPUTE].event_slot);
            if (stamp_reached(cur, ic->cp_stamp))
                return 1;
        }
    }
    else if (gs->inflight_count > 0u)
    {
        const struct g14v27_inflight_render *ir = &gs->inflight[gs->inflight_head];
        uint32_t cur = agxw_g14_v27_2_boot_read_stamp(
            job->boot, bs->queues[G14V27_DM_FRAGMENT].event_slot);
        if (stamp_reached(cur, ir->fs_stamp))
            return 1;
    }
    return 0;
}

int agxw_g14_v27_2_job_tail_needs_settle(const struct agxw_g17_job *job)
{
    const struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (const struct agxw_g14v27_job_state *)job->g14 : NULL;
    const struct agxw_g14v27_boot_state *bs;
    if (job == NULL || gs == NULL || job->boot == NULL || job->boot->g14 == NULL || job->faulted ||
        gs->order_count == 0u || job->inflight_generation == 0u)
        return 0;
    if (gs->order_done[gs->order_head] != 0u)
        return 1;
    bs = (const struct agxw_g14v27_boot_state *)job->boot->g14;
    if (gs->last_submitted_is_compute != 0u && gs->cp_inflight_count > 0u)
    {
        uint32_t tail = (gs->cp_inflight_head + gs->cp_inflight_count - 1u) % G14V27_COMPUTE_UNITS;
        uint32_t cur =
            agxw_g14_v27_2_boot_read_stamp(job->boot, bs->queues[G14V27_DM_COMPUTE].event_slot);
        if (stamp_reached(cur, gs->cp_inflight[tail].cp_stamp))
            return 1;
    }
    else if (gs->last_submitted_is_compute == 0u && gs->inflight_count > 0u)
    {
        uint32_t tail =
            (gs->inflight_head + gs->inflight_count - 1u) % G14V27_RENDER_MAX_INFLIGHT;
        uint32_t cur =
            agxw_g14_v27_2_boot_read_stamp(job->boot, bs->queues[G14V27_DM_FRAGMENT].event_slot);
        if (stamp_reached(cur, gs->inflight[tail].fs_stamp))
            return 1;
    }
    return 0;
}

int agxw_g14_v27_2_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                       uint64_t *ta_start, uint64_t *ta_end,
                                       uint64_t *frag_start, uint64_t *frag_end)
{
    const struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (const struct agxw_g14v27_job_state *)job->g14 : NULL;
    uint32_t ri;
    if (job == NULL || gs == NULL || generation == 0u)
        return 0;
    ri = generation & 63u;
    if (gs->r_ts_cache[ri].gen == generation)
    {
        if (ta_start != NULL)
            *ta_start = gs->r_ts_cache[ri].ts[0];
        if (ta_end != NULL)
            *ta_end = gs->r_ts_cache[ri].ts[1];
        if (frag_start != NULL)
            *frag_start = gs->r_ts_cache[ri].ts[2];
        if (frag_end != NULL)
            *frag_end = gs->r_ts_cache[ri].ts[3];
        return 1;
    }
    return 0;
}

int agxw_g14_v27_2_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                               uint64_t *start_out, uint64_t *end_out)
{
    const struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (const struct agxw_g14v27_job_state *)job->g14 : NULL;
    uint32_t ci;
    if (job == NULL || gs == NULL || generation == 0u)
        return 0;
    ci = generation & 63u;
    if (gs->cp_ts_cache[ci].gen == generation)
    {
        if (start_out != NULL)
            *start_out = gs->cp_ts_cache[ci].ts[0];
        if (end_out != NULL)
            *end_out = gs->cp_ts_cache[ci].ts[1];
        return 1;
    }
    return 0;
}

int agxw_g14_v27_2_job_handoff_ready(struct agxw_g17_job *job)
{
    return agxw_g14_v27_2_job_retirement_proven(job);
}

uint32_t agxw_g14_v27_2_job_collect_objects(struct agxw_g17_job *job,
                                            const struct agxw_g17_job_object **out,
                                            uint32_t capacity)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    if (job == NULL || gs == NULL || out == NULL || gs->all_object_count == 0u ||
        gs->all_object_count > capacity)
        return 0u;
    for (uint32_t i = 0u; i < gs->all_object_count; i++)
        out[i] = gs->all_objects[i];
    return gs->all_object_count;
}

int agxw_g14_v27_2_job_scrub(struct agxw_g17_job *job)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    uint64_t scrubbed = 0u;
    if (job == NULL || gs == NULL || !agxw_g14_v27_2_job_handoff_ready(job))
        return AGXW_G17_JOB_ERR_STATE;

    for (uint32_t k = 0u; k < G14V27_RENDER_UNITS; k++)
    {
        if (gs->render[k].clean && gs->render[k].last_ttb0 == 0u)
            continue;
        scrubbed += gs->render[k].tpc_dirty + gs->render[k].tilemap_dirty + G14V27_RSCRATCH_BYTES;
        scrub_render_unit(job->boot, &gs->render[k]);
        gs->render[k].last_ttb0 = 0u;
    }
    for (uint32_t k = 0u; k < G14V27_COMPUTE_UNITS; k++)
    {
        scrub_compute_unit(job->boot, &gs->compute[k]);
        gs->compute[k].last_ttb0 = 0u;
        scrubbed += G14V27_CPREEMPT_BYTES;
    }
    mem_barrier(job->boot);
    job->scrubbed = 1u;
    job->scrubs++;
    job->scrub_bytes = scrubbed;
    job->scrub_detail = 0u;
    return 0;
}

int agxw_g14_v27_2_job_rebind_ex(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                                 uint32_t flags)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    int allow_aliased = (flags & AGXW_G17_JOB_REBIND_ALLOW_ALIASED) != 0u;
    int st;

    if (job == NULL || gs == NULL || vm == NULL || vm->mapper == NULL || vm->context != job->context)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (!agxw_g14_v27_2_job_handoff_ready(job))
        return AGXW_G17_JOB_ERR_STATE;

    agxw_kernel_uat_batch_begin(vm->mapper);
    for (uint32_t i = 0u; i < gs->all_object_count; i++)
    {
        st = map_user_obj_into(job, vm->mapper, gs->all_objects[i], allow_aliased);
        if (st != 0)
        {
            agxw_kernel_uat_batch_end(vm->mapper);
            job->handoff_detail = gs->all_objects[i]->va;
            return st;
        }
    }
    agxw_kernel_uat_batch_end(vm->mapper);

    job->vm = vm->mapper;
    job->vm_ttb[0] = vm->ttb0;
    job->vm_ttb[1] = vm->ttb1;
    job->trace.ttbat[0] = vm->ttb0;
    job->trace.ttbat[1] = vm->ttb1;
    job->handoffs++;
    job->needs_command = 1u;
    job->scrubbed = 0u;
    job->handoff_detail = 0u;
    mem_barrier(job->boot);
    agxw_g17_boot_invalidate_asid(job->boot, job->context);
    return 0;
}

int agxw_g14_v27_2_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    int mapped_extra = 0;

    if (job == NULL || gs == NULL || vm == NULL || vm->mapper == NULL || vm->context != job->context)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (!agxw_g14_v27_2_job_handoff_ready(job))
        return AGXW_G17_JOB_ERR_STATE;

    /* If PB/TPC/tilemap grew while another VM was active, map any missing tail chunks into vm. */
    if (gs->all_object_count > 0u)
    {
        const struct agxw_g17_job_object *last = gs->all_objects[gs->all_object_count - 1u];
        uint64_t pa = 0u, pte = 0u;
        if (agxw_kernel_uat_translate(vm->mapper, last->va, &pa, &pte) != AGXW_KERNEL_UAT_OK ||
            pa != last->memory.physical)
        {
            agxw_kernel_uat_batch_begin(vm->mapper);
            for (uint32_t i = 0u; i < gs->all_object_count; i++)
            {
                int st = map_user_obj_into(job, vm->mapper, gs->all_objects[i], 1);
                if (st != 0)
                {
                    agxw_kernel_uat_batch_end(vm->mapper);
                    job->handoff_detail = gs->all_objects[i]->va;
                    return st;
                }
            }
            agxw_kernel_uat_batch_end(vm->mapper);
            mapped_extra = 1;
        }
    }

    job->vm = vm->mapper;
    job->vm_ttb[0] = vm->ttb0;
    job->vm_ttb[1] = vm->ttb1;
    job->trace.ttbat[0] = vm->ttb0;
    job->trace.ttbat[1] = vm->ttb1;
    job->handoffs++;
    job->needs_command = 1u;
    job->scrubbed = 0u;
    job->handoff_detail = 0u;
    if (mapped_extra)
    {
        mem_barrier(job->boot);
        agxw_g17_boot_invalidate_asid(job->boot, job->context);
    }
    return 0;
}

int agxw_g14_v27_2_job_ta_split_ready_at(const struct agxw_g17_job *job,
                                         uint32_t expected_outer_head)
{
    (void)job;
    (void)expected_outer_head;
    return 0; /* G14 v27.2 publishes paired FS+TA directly. */
}

void agxw_g14_v27_2_job_stall_progress(struct agxw_g17_job *job, int snapshot_trace,
                                       struct agxw_g17_stall_progress *out)
{
    struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (struct agxw_g14v27_job_state *)job->g14 : NULL;
    const struct agxw_g14v27_boot_state *bs;
    uint32_t ta_ret = 0u, ta_fet = 0u, ta_head = 0u;
    uint32_t fs_ret = 0u, fs_fet = 0u, fs_head = 0u;
    uint32_t cp_ret = 0u, cp_fet = 0u, cp_head = 0u;

    (void)snapshot_trace;
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (job == NULL || gs == NULL || !job->published || job->boot == NULL || job->boot->g14 == NULL)
        return;
    bs = (const struct agxw_g14v27_boot_state *)job->boot->g14;

    agxw_g14_v27_2_boot_dm_cursors(job->boot, G14V27_DM_TILER, &ta_ret, &ta_fet, &ta_head);
    agxw_g14_v27_2_boot_dm_cursors(job->boot, G14V27_DM_FRAGMENT, &fs_ret, &fs_fet, &fs_head);
    agxw_g14_v27_2_boot_dm_cursors(job->boot, G14V27_DM_COMPUTE, &cp_ret, &cp_fet, &cp_head);

    out->stage = job->trace.stage;
    out->phase = job->inflight_phase;
    out->generation = job->inflight_generation != 0u ? job->inflight_generation : job->generation;
    out->faulted = (job->faulted || job->boot->faulted) ? 1u : 0u;
    out->polls = job->inflight_polls;
    out->inner[0] = ta_ret;
    out->inner[1] = ta_fet;
    out->inner[2] = ta_head;
    out->inner[3] = fs_ret;
    out->inner[4] = fs_fet;
    out->inner[5] = fs_head;
    out->inner_head = gs->inflight_is_compute ? cp_head : fs_head;
    out->ta_stamp =
        agxw_g14_v27_2_boot_read_stamp(job->boot, bs->queues[G14V27_DM_TILER].event_slot);
    out->fragment_stamp =
        agxw_g14_v27_2_boot_read_stamp(job->boot, bs->queues[G14V27_DM_FRAGMENT].event_slot);
    out->expected_stamp = gs->inflight_is_compute
                              ? (gs->cp_inflight_count > 0u
                                     ? gs->cp_inflight[gs->cp_inflight_head].cp_stamp
                                     : gs->last_cp_stamp)
                              : (gs->inflight_count > 0u
                                     ? gs->inflight[gs->inflight_head].fs_stamp
                                     : gs->last_fs_stamp);
    out->signalled = job->boot->signalled[0];
}

uint32_t agxw_g14_v27_2_job_copy_fault_work_regs(const struct agxw_g17_job *job, uint8_t *dst,
                                                 size_t dst_cap, uint32_t *out_cdm_len)
{
    const struct agxw_g14v27_job_state *gs =
        (job != NULL) ? (const struct agxw_g14v27_job_state *)job->g14 : NULL;
    (void)dst;
    (void)dst_cap;
    if (out_cdm_len != NULL)
        *out_cdm_len = 0u;
    if (gs == NULL || !gs->inflight_is_compute || gs->cp_inflight_count == 0u)
        return 0u;
    {
        const struct g14v27_inflight_compute *ic = &gs->cp_inflight[gs->cp_inflight_head];
        if (out_cdm_len != NULL && ic->cs_end > ic->cs_base)
        {
            uint64_t len = ic->cs_end - ic->cs_base;
            *out_cdm_len = (len > UINT32_MAX) ? UINT32_MAX : (uint32_t)len;
        }
    }
    return 0u;
}
