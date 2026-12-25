/* SPDX-License-Identifier: MIT */
/*
 * J813 G17 first render job (native triangle). Original C written from the
 * public Linux M5 backend (e50ba38b24140fc0751b811ea093c8f843bcec76), MIT
 * option of its dual licence. References below are to that revision under
 * drivers/gpu/drm/asahi/:
 *   m5/resources/graphics_job.rs     from_memory, encode_descriptors, triangle_parameters
 *   m5/resources/graphics_queues.rs  new, prepare_entry, installed, publish_draw
 *   m5/resources/graphics_usc.rs     new_in_range, descriptor, encode_initial_owner
 *   m5/resources/graphics_memory.rs  from_vm, allocate_compact
 *   m5/resources/parameter_buffer.rs new_reference, firmware_aliases, validate
 *   m5/resources/target_memory.rs    new, apply, validate
 *   m5/resources/firmware_view.rs    queue_registration
 *   m5/resources.rs                  attach_graphics, graphics_status/completion,
 *                                    publish_graphics_install/_job/_records
 *   mmu/m5_context.rs                new_m5_execution_context, roots, publish
 *   m5/live_boot.rs                  submit_application, install_graphics_queues
 *   m5/command.rs                    translate_render_command (triangle subset)
 *   m5/drm.rs                        admit_reference_render, submit (331-362)
 *   m5/vm_layout.rs                  compact/auxiliary ranges
 * The SHA-256 below is an original implementation of FIPS 180-4.
 */
#include "agxw_agx3_job.h"
#include "agxw_g15_job.h"
#include "agxw_g16_job.h"
#include "agxw_g14_v27_2_job.h"
#include "agxw_g18_job.h"
#include "agxw_g16x_job.h"
#include "agxw_agx3_sksm.h"
#include "agxw_agx3_uapi.h"
#include "agxw_agx3_translate.h"
#include "agxw_contract.h"
#include <string.h>

#define PAGE UINT64_C(0x4000)
#define PHYS42 (UINT64_C(1) << 42)

/* vm_layout.rs, mmu.rs user range, drm.rs, m5-drm-render.c VM_CREATE */
#define DRIVER_BASE UINT64_C(0x1000000000)
#define COMPACT_END UINT64_C(0x1100000000)
#define USER_START UINT64_C(0x4000)
#define USER_END (PHYS42 - UINT64_C(0x8000))
#define KERNEL_START UINT64_C(0x1000400000)
#define KERNEL_END UINT64_C(0x1800000000)
#define USC_EXEC_BASE UINT64_C(0x10000000000)
#define USC_WINDOW_SIZE (UINT64_C(1) << 32)
/* The same facts as the agreement between the three pieces (core/agxw_agreement.h,
 * section 3), so the kernel's job translation and the user-mode drivers cannot drift. */
_Static_assert(USC_EXEC_BASE == AGXW_J813_USC_EXEC_BASE, "agreement: J813 shader window base");
_Static_assert(USC_WINDOW_SIZE == AGXW_J813_USC_WINDOW_SIZE, "agreement: J813 shader window size");
_Static_assert(USER_START == AGXW_J813_USER_START && USER_END == AGXW_J813_USER_END,
               "agreement: J813 user VA");
_Static_assert(KERNEL_START == AGXW_J813_DRIVER_START && KERNEL_END == AGXW_J813_DRIVER_END,
               "agreement: J813 driver range");
#define OBJECT_ALIGN UINT64_C(0x8000)
#define MAX_DIMENSION 16384u
#define TILE_CAPACITY 65536u

/* graphics_job.rs */
#define JOB_HIGH UINT64_C(0xfffffc20c1000000)
#define JOB_LOW UINT64_C(0x7000300000)
#define JOB_BYTES UINT64_C(0x40000)
#define TA 0x0u
#define FRAGMENT 0x4000u
#define SCHEDULER 0x8000u
#define PM 0xc000u
#define PM_SHARED 0x10000u
#define PM_COUNTER 0x14000u
#define PM_BLOCKS 0x18000u
#define USC 0x1c000u
#define USC_INNER 0x20000u
#define USC_COMPLETED 0x54u /* in the owner at USC: the firmware's count of finished stages */
#define USC_STATISTICS 0x24000u
#define SCENES 0x30000u
#define SCENE_ZERO (SCENES + 80u * 0x80u)
#define TIMESTAMPS 0x38000u
#define SIGNALS_HIGH (JOB_HIGH + UINT64_C(0x80000))
#define SIGNALS_BYTES UINT64_C(0xc000)
#define DESC_SLOT_BYTES UINT64_C(0x8000)
#define DESC_RING_SLOTS (AGXW_G17_JOB_MAX_INFLIGHT - 1u)
#define DESC_RING_BYTES (DESC_RING_SLOTS * DESC_SLOT_BYTES)
#define DESC_RING_HIGH (JOB_HIGH + UINT64_C(0x90000))
#define DESC_RING_LOW (JOB_LOW + JOB_BYTES)
#define SCHEDULER_STRIDE 0x400u
#define SCENE_STRIDE 0x80u
#define TIMESTAMP_STRIDE 0x20u
#define KICK_STRIDE 0x40u
/* Behind the kick slots: the configuration of the first kick after a reset. */
#define CONFIG_REARM (0x200u + AGXW_G17_JOB_MAX_INFLIGHT * KICK_STRIDE)
#define SUBMITTED 0u
#define STAMPS_A 0x4000u
#define STAMPS_B 0x8000u
#define STAMP_SLOT_STRIDE 0x100u
#define PAGE_LIST_HIGH (JOB_HIGH + UINT64_C(0x40000))
#define METRICS_HIGH (JOB_HIGH + UINT64_C(0x60000))
#define PB_HARDWARE_ID 0u
#define COMPUTE_STORAGE_BYTES UINT64_C(0x28000)

/* graphics_queues.rs */
#define QUEUE_HIGH UINT64_C(0xfffffc20c0000000)
#define QUEUE_BYTES UINT64_C(0x20000)
#define ENTRY_HIGH UINT64_C(0xfffffc2000390000)
#define ENTRY_LOW UINT64_C(0x70005f0000)
#define ENTRY_BYTES UINT64_C(0x20000)
#define CONTROL 0x18000u
#define JOB_LIST (QUEUE_HIGH + UINT64_C(0x20000))
#define JOB_LIST_BYTES UINT64_C(0x4000)
static const uint32_t pointers_at[2] = {0x4000u, 0xc000u};
static const uint32_t items_at[2] = {0x8000u, 0x10000u};
static const uint32_t config_at[2] = {0xa800u, 0x12800u};
static const uint8_t queue_ids[2] = {10u, 11u};

_Static_assert((AGXW_G17_JOB_MAX_INFLIGHT & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)) == 0u,
               "pipeline depth must be a power of two");
_Static_assert(SIGNALS_HIGH + SIGNALS_BYTES <= DESC_RING_HIGH,
               "desc_ring high VA must not overlap signals");
_Static_assert(DESC_RING_LOW + DESC_RING_BYTES <= AGXW_G17_COMPUTE_DESC_LOW,
               "desc_ring low VA must fit below compute descriptor low VA");
_Static_assert(SCHEDULER + AGXW_G17_JOB_MAX_INFLIGHT * SCHEDULER_STRIDE <= PM,
               "scheduler slots must fit before PM");
_Static_assert(SCENES + (AGXW_G17_JOB_MAX_INFLIGHT + 1u) * SCENE_STRIDE <= SCENE_ZERO,
               "scene slots 1..K must fit before SCENE_ZERO");
_Static_assert((AGXW_G17_JOB_MAX_INFLIGHT + 1u) * 0x40u <= 0x4000u,
               "metrics and scene user offsets must fit in one 16 KiB page");
_Static_assert(TIMESTAMPS + AGXW_G17_JOB_MAX_INFLIGHT * TIMESTAMP_STRIDE <= JOB_BYTES,
               "timestamp slots must fit in TIMESTAMPS page");
_Static_assert(AGXW_G17_JOB_TARGET_CACHE_SLOTS <= 64u,
               "target cache slots are tracked in 64-bit masks");
_Static_assert(0xa800u + CONFIG_REARM + AGXW_G17_CHANNEL_CONFIG_BYTES <= 0xc000u,
               "TA kick slots and re-arm record must fit before Frag pointers");
_Static_assert(0x12800u + CONFIG_REARM + AGXW_G17_CHANNEL_CONFIG_BYTES <= CONTROL,
               "Frag kick slots and re-arm record must fit before CONTROL");
_Static_assert(AGXW_G17_JOB_MAX_INFLIGHT * STAMP_SLOT_STRIDE <= (STAMPS_B - STAMPS_A),
               "per-slot STAMPS_A entries must fit before STAMPS_B");
_Static_assert(STAMPS_B + AGXW_G17_JOB_MAX_INFLIGHT * STAMP_SLOT_STRIDE <= SIGNALS_BYTES,
               "per-slot STAMPS_B entries must fit in signals object");

static uint32_t job_max_inflight(const struct agxw_g17_job *j)
{
    uint32_t d;
    if (j == NULL || j->ops.max_inflight == 0u)
        return AGXW_G17_JOB_MAX_INFLIGHT;
    d = j->ops.max_inflight;
    return d > AGXW_G17_JOB_MAX_INFLIGHT ? AGXW_G17_JOB_MAX_INFLIGHT : d;
}
static uint32_t pipeline_slot(const struct agxw_g17_job *j, uint32_t generation)
{
    if (job_max_inflight(j) <= 1u || generation == 0u)
        return 0u;
    return (generation - 1u) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u);
}
static uint32_t compute_max_inflight(const struct agxw_g17_job *j)
{
    uint32_t d = job_max_inflight(j);
    return d > AGXW_G17_COMPUTE_MAX_INFLIGHT ? AGXW_G17_COMPUTE_MAX_INFLIGHT : d;
}
static uint32_t compute_pipeline_slot(const struct agxw_g17_job *j, uint32_t generation)
{
    if (compute_max_inflight(j) <= 1u || generation == 0u)
        return 0u;
    return (generation - 1u) & (AGXW_G17_COMPUTE_MAX_INFLIGHT - 1u);
}
static uint64_t slot_desc_high(uint32_t slot, uint32_t stage)
{
    const uint64_t base =
        slot == 0u ? JOB_HIGH : DESC_RING_HIGH + (uint64_t)(slot - 1u) * DESC_SLOT_BYTES;
    return base + (stage ? FRAGMENT : TA);
}
static uint64_t slot_desc_low(uint32_t slot, uint32_t stage)
{
    const uint64_t base =
        slot == 0u ? JOB_LOW : DESC_RING_LOW + (uint64_t)(slot - 1u) * DESC_SLOT_BYTES;
    return base + (stage ? FRAGMENT : TA);
}
static uint8_t *slot_desc_cpu(const struct agxw_g17_job *j, uint32_t slot)
{
    if (slot == 0u)
        return j->graph.cpu;
    if (j->desc_ring.cpu == NULL || slot >= AGXW_G17_JOB_MAX_INFLIGHT)
        return NULL;
    return j->desc_ring.cpu + (size_t)(slot - 1u) * DESC_SLOT_BYTES;
}
static size_t slot_scheduler_off(uint32_t slot)
{
    return SCHEDULER + (size_t)slot * SCHEDULER_STRIDE;
}
static size_t slot_scene_off(uint32_t slot)
{
    return SCENES + (size_t)(slot + 1u) * SCENE_STRIDE;
}
static size_t slot_timestamps_off(uint32_t slot)
{
    return TIMESTAMPS + (size_t)slot * TIMESTAMP_STRIDE;
}
static size_t slot_kick_off(uint32_t stage, uint32_t slot)
{
    return config_at[stage] + 0x200u + (size_t)slot * KICK_STRIDE;
}
static size_t slot_stamp_a_off(uint32_t slot, uint32_t stage)
{
    return STAMPS_A + (size_t)slot * STAMP_SLOT_STRIDE + (size_t)queue_ids[stage] * 4u;
}
static size_t slot_stamp_b_off(uint32_t slot, uint32_t stage)
{
    return STAMPS_B + (size_t)slot * STAMP_SLOT_STRIDE + (size_t)queue_ids[stage] * 4u;
}

/* graphics_usc.rs */
#define USC_HARDWARE_ID 1u
#define DIRECTORY_ENTRIES 0x80000u
#define USC_BLOCK_BYTES UINT64_C(0x200000)
#define USC_BLOCKS 19u
#define UNIT_BYTES 0x1000u
#define UNITS_PER_BLOCK ((uint32_t)(USC_BLOCK_BYTES / UNIT_BYTES))
#define UNIT_COUNT (USC_BLOCKS * UNITS_PER_BLOCK)
#define USC_CAPACITY ((uint64_t)USC_BLOCKS * USC_BLOCK_BYTES)

/* parameter_buffer.rs */
#define PB_BLOCK_BYTES UINT64_C(0x80000)
#define PB_PAGE_LIST_BYTES UINT64_C(0x1c000)
#define PB_PAGES_PER_BLOCK 16u
_Static_assert((uint64_t)AGXW_G17_JOB_PB_BLOCKS_MAX * 8u <= (USC - PM_BLOCKS),
               "PM_BLOCKS page must hold AGXW_G17_JOB_PB_BLOCKS_MAX entries");
_Static_assert((uint64_t)AGXW_G17_JOB_PB_BLOCKS_MAX * PB_PAGES_PER_BLOCK * 4u <= PB_PAGE_LIST_BYTES,
               "page_list must hold AGXW_G17_JOB_PB_BLOCKS_MAX x 16 pages");

static uint32_t job_pb_blocks(const struct agxw_g17_job *j)
{
    if (j == NULL || j->ops.pb_block_count == 0u)
        return AGXW_G17_JOB_PB_BLOCKS_DEFAULT;
    return j->ops.pb_block_count;
}

static uint32_t job_pb_pages(const struct agxw_g17_job *j)
{
    return job_pb_blocks(j) * PB_PAGES_PER_BLOCK;
}

static int pb_blocks_valid(uint32_t count)
{
    return count == 0u ||
           (count >= AGXW_G17_JOB_PB_BLOCKS_DEFAULT && count <= AGXW_G17_JOB_PB_BLOCKS_MAX);
}

/* resources.rs, initdata.rs (WORK_RING_BUNDLE_OFFSETS[8], WORK_STATE_GRID_OFFSETS[8]) */
#define OUTER_RING 0x19dc0u
#define OUTER_RECORD 24u
#define OUTER_RECORDS 256u
#define OUTER_STATE 0x240u
#define OUTER_SPACING 0x10u
#define DOORBELL UINT64_C(0x008300000000000a)

/* firmware_view.rs */
#define GFX_DATA_BYTES UINT64_C(0x134000)
#define REGISTRATION (0x127430u - 0x4c000u)
#define SCHEDULER_POINTERS (0x1257e0u - 0x4c000u)

/* 26B123 (macOS 27.2, AGXW_G17_PROFILE_26B123). The firmware is handed the same
 * M5 install and dispatch records. Its shared cluster packs the 27.2 policy
 * (0x7860 instead of 0x6a30), which moves work channel 8 (priority 2,
 * compute) to bundle +0x1ad40: work_ring_offsets(COMMON26B123_SHARED_LAYOUT)[8]
 * in g17/fw/m5/initdata.rs, printed by the generator harness of 064fab2c. The
 * channel states keep their private-cluster offsets (state grid 0, +0x240). Its
 * DATA view is 0xc0000 bytes and keeps no registration table at the 25G76
 * offsets: the queue's own control words, which the firmware writes when it
 * installs the queue, are the install witness there (struct agxw_g17_job_c26). */
#define OUTER_RING_26B123 0x1ad40u
#define OUTER_RING_M5_GRAPH 0x25c00u
#define GFX_DATA_BYTES_26B123 UINT64_C(0xc0000)
#define DOORBELL_LOW_M5 0x0au

/* live_boot.rs: install 1000 x 1 ms; generation 1 draw 10000 x 20 x 1 ms.
 * Stage B (waits design 2a-2c, rulings of 2026-11-17): measured on the counter
 * (at the boot's admitted rate) instead of counted: the install 1.5 s from its doorbell; generation
 * 1 the 200 s and later generations the 10 s the counts stood for, from the
 * generation's publication, so the TDR stays the practical bound. */
#define INSTALL_WAIT_US 1500000u
#define FIRST_WAIT_US 200000000u
#define NEXT_WAIT_US 10000000u
#define POLL_US 1000u
/* After a GPU reset the firmware moves the queues to their targets at once; the
 * bound only keeps a caller inside a GPU timeout from waiting on a dead one. */
#define RECOVERY_SETTLE_US 200000u
/* Item 65: a generation that times out before its TA retired (split). */
#define SPLIT_TAG UINT64_C(0x5354)
/* completion.rs MAX_GRAPHICS_GENERATION. */
#define GENERATION_MAX UINT32_C(0x00ffffff)

/* command.rs */
#define RENDER_PROCESS_EMPTY_TILES AGXW_G17_RENDER_PROCESS_EMPTY_TILES
#define RENDER_RSRC_SPEC_HI AGXW_G17_RENDER_RSRC_SPEC_HI

#define TTB_VALID UINT64_C(1)

_Static_assert(offsetof(struct agxw_g17_job_trace, ttbat) == 424, "trace layout");
_Static_assert(sizeof(struct agxw_g17_job_trace) % 8 == 0, "trace size");
_Static_assert(offsetof(struct agxw_g17_job_trace, waits) == AGXW_G17_JOB_TRACE_V2_SIZE, "trace v2 layout");
_Static_assert(sizeof(struct agxw_g17_job_trace) ==
                   AGXW_G17_JOB_TRACE_V2_SIZE + sizeof(struct agxw_g17_job_wait_record),
               "trace v3 size");
_Static_assert(UNIT_COUNT == 0x2600u, "USC unit count");

const uint8_t agxw_g17_triangle_bundle_sha256[32] = {
    0x91, 0x5c, 0x3c, 0x1e, 0x1b, 0xf7, 0xc6, 0x79, 0xbd, 0x95, 0xf5, 0x52, 0xa1, 0xa6, 0xa4, 0x1d,
    0x4e, 0xba, 0x86, 0x04, 0x8a, 0x3a, 0x74, 0x6a, 0x2d, 0x3a, 0x2e, 0xcb, 0xb1, 0xaa, 0x70, 0x8c};
const uint8_t agxw_g17_triangle_rgba_sha256[32] = {
    0xce, 0x4e, 0x52, 0x7e, 0x10, 0x2b, 0x5e, 0x2f, 0x3f, 0x05, 0x85, 0xa6, 0xc0, 0x45, 0xbc, 0x3e,
    0xca, 0x14, 0xe5, 0xd2, 0x25, 0xda, 0x0a, 0x8f, 0x3d, 0xc2, 0x4b, 0x53, 0xf8, 0xc6, 0x0a, 0x13};

/* Protections (pgtable.rs). User leaves and lower aliases are non-global
 * (owned roots); upper kernel-window leaves are global.
 * All Host/GPU-shared upper kernel-window mappings use prot_fw_shared_rw
 * (MAIR_EL1 AttrIndex 2 = 0xf4: Inner Non-Cacheable, Outer Write-Back =
 * SLC-coherent) rather than AttrIndex 0 (0xff: Inner WB private to ASC L1/L2),
 * because Host rewrites descriptors/queues/entries in-place via WC and M5
 * firmware partial-render paths (0x18718/0x18a54) patch ENTRY_HIGH/SCENE/PM
 * with dsb sy only while GPU KSM reads ENTRY_LOW/JOB_LOW directly from SLC. */
static const struct ntasi_agx_uat_prot prot_user_rw = {1, 2, 1, 0, 2, 0, 1};      /* ...0C8B, 0x00C */
static const struct ntasi_agx_uat_prot prot_user_ro = {1, 2, 0, 0, 2, 0, 1};      /* ...0C8B, 0x008 */
static const struct ntasi_agx_uat_prot prot_lower_rw = {1, 2, 1, 0, 2, 0, 1};     /* GPU_SHARED_RW */
static const struct ntasi_agx_uat_prot prot_fw_shared_rw = {1, 1, 1, 0, 2, 0, 0}; /* ...044B */

/* ---- SHA-256 ---------------------------------------------------------------------- */

static const uint32_t sha_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u};

static uint32_t ror(uint32_t v, unsigned n)
{
    return (v >> n) | (v << (32u - n));
}

static void sha_block(uint32_t h[8], const uint8_t *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, k;
    for (unsigned t = 0; t < 16u; t++)
        w[t] = (uint32_t)p[4 * t] << 24 | (uint32_t)p[4 * t + 1] << 16 |
               (uint32_t)p[4 * t + 2] << 8 | p[4 * t + 3];
    for (unsigned t = 16; t < 64u; t++)
        w[t] = w[t - 16] + (ror(w[t - 15], 7) ^ ror(w[t - 15], 18) ^ (w[t - 15] >> 3)) +
               w[t - 7] + (ror(w[t - 2], 17) ^ ror(w[t - 2], 19) ^ (w[t - 2] >> 10));
    a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (unsigned t = 0; t < 64u; t++)
    {
        uint32_t t1 = k + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + sha_k[t] +
                      w[t];
        uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += k;
}

void agxw_g17_sha256(const uint8_t *data, size_t size, uint8_t out[32])
{
    uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    uint8_t tail[128];
    size_t full = size & ~(size_t)63, rest = size - full, n;
    uint64_t bits = (uint64_t)size * 8u;

    for (size_t i = 0; i < full; i += 64)
        sha_block(h, data + i);
    memset(tail, 0, sizeof(tail));
    if (rest)
        memcpy(tail, data + full, rest);
    tail[rest] = 0x80u;
    n = rest + 1u + 8u <= 64u ? 64u : 128u;
    for (unsigned i = 0; i < 8u; i++)
        tail[n - 1u - i] = (uint8_t)(bits >> (8u * i));
    for (size_t i = 0; i < n; i += 64)
        sha_block(h, tail + i);
    for (unsigned i = 0; i < 8u; i++)
        for (unsigned j = 0; j < 4u; j++)
            out[4 * i + j] = (uint8_t)(h[i] >> (24u - 8u * j));
}

/* ---- Write-combined memory access --------------------------------------------------- */

static void put8(uint8_t *p, size_t o, uint8_t v)
{
    *(volatile uint8_t *)(p + o) = v;
}
static void put16(uint8_t *p, size_t o, uint16_t v)
{
    put8(p, o, (uint8_t)v);
    put8(p, o + 1u, (uint8_t)(v >> 8));
}
static void put32(uint8_t *p, size_t o, uint32_t v)
{
    if (((uintptr_t)(p + o) & 3u) == 0u)
        *(volatile uint32_t *)(void *)(p + o) = v;
    else
        for (unsigned i = 0; i < 4u; i++)
            put8(p, o + i, (uint8_t)(v >> (8u * i)));
}
static void put64(uint8_t *p, size_t o, uint64_t v)
{
    if (((uintptr_t)(p + o) & 7u) == 0u)
        *(volatile uint64_t *)(void *)(p + o) = v;
    else
    {
        put32(p, o, (uint32_t)v);
        put32(p, o + 4u, (uint32_t)(v >> 32));
    }
}
static uint8_t get8(const uint8_t *p, size_t o)
{
    return *(const volatile uint8_t *)(p + o);
}
static uint32_t get32(const uint8_t *p, size_t o)
{
    uint32_t v = 0;
    if (((uintptr_t)(p + o) & 3u) == 0u)
        return *(const volatile uint32_t *)(const void *)(p + o);
    for (unsigned i = 0; i < 4u; i++)
        v |= (uint32_t)get8(p, o + i) << (8u * i);
    return v;
}
static uint64_t get64(const uint8_t *p, size_t o)
{
    if (((uintptr_t)(p + o) & 7u) == 0u)
        return *(const volatile uint64_t *)(const void *)(p + o);
    return (uint64_t)get32(p, o) | (uint64_t)get32(p, o + 4u) << 32;
}
static int all_zero(const uint8_t *p, size_t n)
{
    size_t i = 0u;
    while (i < n && (((uintptr_t)(p + i)) & 7u) != 0u)
    {
        if (get8(p, i) != 0u)
            return 0;
        i++;
    }
    while (i + 8u <= n)
    {
        if (get64(p, i) != 0u)
            return 0;
        i += 8u;
    }
    while (i < n)
    {
        if (get8(p, i) != 0u)
            return 0;
        i++;
    }
    return 1;
}

static void sync_inflight_head(struct agxw_g17_job *j)
{
    if (j->inflight_count == 0u)
    {
        j->inflight_generation = 0u;
        j->inflight_phase = AGXW_G17_JOB_PHASE_NONE;
        j->inflight_polls = 0u;
        j->inflight_checked = 0u;
        j->inflight_tag = 0u;
        j->inflight_since = 0u;
        memset(&j->inflight_expect, 0, sizeof(j->inflight_expect));
        return;
    }
    {
        const struct agxw_g17_job_inflight_entry *e = &j->inflight[j->inflight_head];
        j->inflight_generation = e->generation;
        j->inflight_phase = e->phase;
        j->inflight_polls = e->polls;
        j->inflight_checked = e->checked;
        j->inflight_tag = e->tag;
        j->inflight_since = e->since;
        j->inflight_expect = e->expect;
    }
}

static void inflight_push(struct agxw_g17_job *j, uint32_t generation, uint32_t phase,
                          uint64_t tag, uint64_t since, const struct agxw_g17_job_expect *expect)
{
    struct agxw_g17_job_inflight_entry *e = &j->inflight[j->inflight_tail];
    memset(e, 0, sizeof(*e));
    e->generation = generation;
    e->phase = phase;
    e->polls = 0u;
    e->checked = expect != NULL ? 1u : 0u;
    e->target_slot = j->active_target_slot;
    e->tag = tag;
    e->since = since;
    if (expect != NULL)
        e->expect = *expect;
    j->inflight_tail = (j->inflight_tail + 1u) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u);
    j->inflight_count++;
    sync_inflight_head(j);
}

static void clear_prepared_command(struct agxw_g17_job *j);

static void inflight_pop(struct agxw_g17_job *j)
{
    if (j->inflight_count == 0u)
        return;
    memset(&j->inflight[j->inflight_head], 0, sizeof(j->inflight[j->inflight_head]));
    j->inflight_head = (j->inflight_head + 1u) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u);
    j->inflight_count--;
    sync_inflight_head(j);
    clear_prepared_command(j);
}

static void inflight_clear(struct agxw_g17_job *j)
{
    memset(j->inflight, 0, sizeof(j->inflight));
    j->inflight_head = 0u;
    j->inflight_tail = 0u;
    j->inflight_count = 0u;
    sync_inflight_head(j);
    clear_prepared_command(j);
}

static uint32_t inflight_count_phase(const struct agxw_g17_job *j, uint32_t phase)
{
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < j->inflight_count; i++)
    {
        const struct agxw_g17_job_inflight_entry *ie =
            &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
        if (ie->phase == phase)
            n++;
    }
    return n;
}

static uint32_t inflight_latest_gen(const struct agxw_g17_job *j, uint32_t phase)
{
    uint32_t latest = 0u;
    for (uint32_t i = 0u; i < j->inflight_count; i++)
    {
        const struct agxw_g17_job_inflight_entry *ie =
            &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
        if (ie->phase == phase && ie->generation > latest)
            latest = ie->generation;
    }
    return latest;
}

static int inflight_has_blocking_phase(const struct agxw_g17_job *j)
{
    for (uint32_t i = 0u; i < j->inflight_count; i++)
    {
        const struct agxw_g17_job_inflight_entry *ie =
            &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
        if (ie->phase != AGXW_G17_JOB_PHASE_DRAW && ie->phase != AGXW_G17_JOB_PHASE_COMPUTE)
            return 1;
    }
    return 0;
}

/* ---- Trace and failure ---------------------------------------------------------------- */

static void enter(struct agxw_g17_job *j, enum agxw_g17_job_stage stage)
{
    j->trace.stage = (uint32_t)stage;
}
static int fail(struct agxw_g17_job *j, int status, uint64_t detail)
{
    if (j->trace.failed_stage == 0u)
    {
        j->trace.failed_stage = j->trace.stage;
        j->trace.status = status;
        j->trace.detail = detail;
    }
    return status;
}
static void barrier(struct agxw_g17_job *j)
{
    j->boot->ops.barrier(j->boot->ops.context);
}
static uint8_t *cluster(struct agxw_g17_job *j, uint32_t object)
{
    return (uint8_t *)j->boot->graph.buffers[object].cpu;
}

/* ---- Firmware 26B123 & Multi-SoC helpers ------------------------------------------------- */

static int m5_graph(const struct agxw_g17_job *j)
{
    return j != NULL && j->boot != NULL && agxw_g17_profile_is_m5_graph(j->boot->profile);
}
static int common26(const struct agxw_g17_job *j)
{
    return j != NULL && j->boot != NULL &&
           (agxw_g17_profile_is_common26(j->boot->profile) ||
            agxw_g17_profile_is_m5_graph(j->boot->profile));
}
static size_t outer_ring(const struct agxw_g17_job *j)
{
    if (m5_graph(j))
        return OUTER_RING_M5_GRAPH;
    return common26(j) ? OUTER_RING_26B123 : OUTER_RING;
}
static uint64_t gfx_data_bytes(const struct agxw_g17_job *j)
{
    return common26(j) ? GFX_DATA_BYTES_26B123 : GFX_DATA_BYTES;
}
static int job_is_g17p(const struct agxw_g17_job *j)
{
    return j != NULL && j->boot != NULL && j->boot->config.g17p_regs != 0u;
}
static uint32_t job_num_clusters(const struct agxw_g17_job *j)
{
    if (j != NULL && j->boot != NULL && j->boot->trace.id_counts_1 != 0u)
    {
        uint32_t dies = (j->boot->trace.id_counts_1 >> 16) & 0xfu;
        uint32_t cpd = (j->boot->trace.id_counts_1 >> 8) & 0xffu;
        if (dies != 0u && cpd != 0u)
            return dies * cpd;
    }
    return 1u;
}
static uint32_t job_cores_per_cluster(const struct agxw_g17_job *j)
{
    if (j != NULL && j->boot != NULL && j->boot->trace.id_counts_1 != 0u)
    {
        uint32_t cores = j->boot->trace.id_counts_1 & 0xffu;
        if (cores != 0u)
            return cores;
    }
    return 10u;
}
static uint64_t job_compute_storage_bytes(const struct agxw_g17_job *j)
{
    uint64_t op = agxw_g17_compute_operand_bytes(job_num_clusters(j), job_cores_per_cluster(j));
    uint64_t total = op + UINT64_C(0x8000);
    return total < COMPUTE_STORAGE_BYTES ? COMPUTE_STORAGE_BYTES : total;
}
static uint64_t job_deflake_bytes(const struct agxw_g17_job *j)
{
    const uint32_t clusters = job_num_clusters(j);
    uint32_t extent = 0u;
    if (clusters <= 1u)
        return AGXW_G17_TARGET_PAGE_BYTES;
    agxw_g17_context_store_offsets(clusters, NULL, NULL, &extent);
    return ((uint64_t)extent + AGXW_G17_TARGET_PAGE_BYTES - 1u) &
           ~(uint64_t)(AGXW_G17_TARGET_PAGE_BYTES - 1u);
}
static uint64_t job_compact_start(const struct agxw_g17_job *j)
{
    return job_is_g17p(j) ? AGXW_J516C_DRIVER_START : KERNEL_START;
}
static uint64_t job_compact_end(const struct agxw_g17_job *j)
{
    return job_is_g17p(j) ? AGXW_J516C_DRIVER_END : COMPACT_END;
}
static uint64_t job_aux_start(const struct agxw_g17_job *j)
{
    return job_is_g17p(j) ? AGXW_J516C_DRIVER2_START : COMPACT_END;
}
static uint64_t job_aux_end(const struct agxw_g17_job *j)
{
    return job_is_g17p(j) ? AGXW_J516C_DRIVER2_END : KERNEL_END;
}
static int job_range_in_driver(const struct agxw_g17_job *j, uint64_t va, uint64_t size)
{
    const uint64_t end = va + size;
    if (va < job_compact_end(j) && end > job_compact_start(j))
        return 1;
    if (va < job_aux_end(j) && end > job_aux_start(j))
        return 1;
    return 0;
}
static int job_object_in_driver_bounds(const struct agxw_g17_job *j, uint64_t va, uint64_t span)
{
    const uint64_t end = va + span;
    if (va >= job_compact_start(j) && end <= job_compact_end(j))
        return 1;
    if (va >= job_aux_start(j) && end <= job_aux_end(j))
        return 1;
    return 0;
}
static uint64_t doorbell_value(const struct agxw_g17_job *j)
{
    const uint32_t low = j->ops.doorbell_low != 0u ? j->ops.doorbell_low : DOORBELL_LOW_M5;
    return (DOORBELL & ~UINT64_C(0xff)) | low;
}

static void c26_init(struct agxw_g17_job *j)
{
    struct agxw_g17_job_c26 *c = &j->c26;
    memset(c, 0, sizeof(*c));
    if (!common26(j))
        return;
    c->magic = AGXW_G17_JOB_C26_MAGIC;
    c->flags = AGXW_G17_JOB_C26_ACTIVE;
    c->data_bytes = (uint32_t)GFX_DATA_BYTES_26B123;
    c->outer_ring = (uint32_t)outer_ring(j);
    c->reg_base = c->reg_qid = AGXW_G17_JOB_C26_UNKNOWN;
    c->sched_base = c->sched_qid = AGXW_G17_JOB_C26_UNKNOWN;
    c->doorbell_low = (uint32_t)doorbell_value(j);
}

/* Evidence only, at most AGXW_G17_JOB_C26_SCANS_MAX passes per job and only
 * after the queue's install witness: where the 26B123 DATA keeps queue `qid`'s
 * registration slot (+8 ring high, +0x10 ring low, as 25G76) and its
 * scheduler pointer, if it keeps them at all. */
static void c26_scan(struct agxw_g17_job *j, uint32_t qid, uint64_t ring_high, uint64_t ring_low,
                     uint64_t scheduler)
{
    struct agxw_g17_job_c26 *c = &j->c26;
    const uint32_t both = AGXW_G17_JOB_C26_REG_FOUND | AGXW_G17_JOB_C26_SCHED_FOUND;
    const size_t n = (size_t)GFX_DATA_BYTES_26B123;
    if (!common26(j) || j->gfx_data == NULL || (c->flags & both) == both)
        return;
    if (c->scans >= AGXW_G17_JOB_C26_SCANS_MAX)
    {
        c->flags |= AGXW_G17_JOB_C26_SCAN_EXHAUSTED;
        return;
    }
    c->scans++;
    for (size_t at = 0; at + 16u <= n; at += 8u)
    {
        const uint64_t v = get64(j->gfx_data, at);
        if ((c->flags & AGXW_G17_JOB_C26_REG_FOUND) == 0u && v == ring_high &&
            at >= 8u + (size_t)qid * 0x28u && get64(j->gfx_data, at + 8u) == ring_low)
        {
            const size_t slot = at - 8u;
            c->reg_base = (uint32_t)(slot - (size_t)qid * 0x28u);
            c->reg_qid = qid;
            for (unsigned i = 0; i < 5u; i++)
                c->slot[i] = slot + (i + 1u) * 8u <= n ? get64(j->gfx_data, slot + i * 8u) : 0u;
            c->flags |= AGXW_G17_JOB_C26_REG_FOUND;
        }
        if ((c->flags & AGXW_G17_JOB_C26_SCHED_FOUND) == 0u && v == scheduler &&
            at >= (size_t)qid * 8u)
        {
            c->sched_base = (uint32_t)(at - (size_t)qid * 8u);
            c->sched_qid = qid;
            c->scheduler = v;
            c->flags |= AGXW_G17_JOB_C26_SCHED_FOUND;
        }
    }
    barrier(j);
}

/* ---- Allocation and mapping ------------------------------------------------------------- */

static int allocate(struct agxw_g17_job *j, uint32_t purpose, uint64_t bytes,
                    struct agxw_g17_job_memory *out)
{
    memset(out, 0, sizeof(*out));
    if (bytes == 0u || (bytes & (PAGE - 1u)) != 0u)
        return fail(j, AGXW_G17_JOB_ERR_ARGUMENT, bytes);
    if (j->ops.allocate(j->ops.context, purpose, bytes, out) != 0)
        return fail(j, AGXW_G17_JOB_ERR_ALLOCATION, ((uint64_t)purpose << 56) | bytes);
    j->trace.allocations++;
    j->trace.allocated_bytes += out->bytes;
    if (out->cpu == NULL || out->bytes != bytes || out->physical == 0u ||
        (out->physical & (PAGE - 1u)) != 0u || out->physical >= PHYS42 ||
        bytes > PHYS42 - out->physical)
        return fail(j, AGXW_G17_JOB_ERR_ALLOCATION, ((uint64_t)purpose << 56) | 0xBADu);
    /* mapped.rs zero-fills every object; item 87: unless the platform
     * guarantees it already did and nothing wrote it since. */
    if ((j->ops.flags & AGXW_G17_JOB_ZEROED) == 0u)
        memset(out->cpu, 0, (size_t)bytes);
    return 0;
}

static const uint64_t *page_list(struct agxw_g17_job *j, uint64_t physical, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
        j->pages[i] = physical + (uint64_t)i * PAGE;
    return j->pages;
}

static uint64_t map_detail(int status, uint64_t va)
{
    return ((uint64_t)(uint8_t)(-status) << 56) | (va & UINT64_C(0x00ffffffffffffff));
}

/* Every page translates to its own backing with exactly the expected leaf.
 * Returns the first page that does not, or UINT32_MAX. */
static uint32_t first_bad_leaf(struct agxw_kernel_uat_mapper *mapper, uint64_t va,
                               uint64_t physical, uint32_t pages,
                               const struct ntasi_agx_uat_prot *prot)
{
    struct ntasi_agx_uat_params geometry = {42, 42};
    for (uint32_t n = 0; n < pages; n++)
    {
        uint64_t pa = 0, pte = 0, expected = 0, page = physical + (uint64_t)n * PAGE;
        if (agxw_kernel_uat_translate(mapper, va + (uint64_t)n * PAGE, &pa, &pte) != 0 ||
            ntasi_agx_uat_pte_encode(&geometry, page, prot, &expected) != 0 || pa != page ||
            pte != expected)
            return n;
    }
    return UINT32_MAX;
}

static int verify_leaves(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper,
                         uint64_t va, uint64_t physical, uint32_t pages,
                         const struct ntasi_agx_uat_prot *prot)
{
    uint32_t n = first_bad_leaf(mapper, va, physical, pages, prot);
    if (n != UINT32_MAX)
        return fail(j, AGXW_G17_JOB_ERR_MAPPING, va + (uint64_t)n * PAGE);
    return 0;
}

static int map_user(struct agxw_g17_job *j, uint64_t va, const struct agxw_g17_job_memory *m,
                    uint32_t pages, const struct ntasi_agx_uat_prot *prot)
{
    int status;
    if (pages == 0u || pages > AGXW_G17_JOB_JOURNAL)
        return fail(j, AGXW_G17_JOB_ERR_ARGUMENT, pages);
    status = agxw_kernel_uat_map_pages(j->vm, va, page_list(j, m->physical, pages), pages,
                                       prot, j->journal, AGXW_G17_JOB_JOURNAL);
    if (status != 0)
        return fail(j, AGXW_G17_JOB_ERR_MAPPING, map_detail(status, va));
    j->trace.user_mappings++;
    return verify_leaves(j, j->vm, va, m->physical, pages, prot);
}

/* Kernel objects create only absent leaves (agxw_g17_graph_bind's rule). */
static int map_kernel(struct agxw_g17_job *j, uint64_t va, const struct agxw_g17_job_memory *m,
                      const struct ntasi_agx_uat_prot *prot)
{
    struct agxw_kernel_uat_mapper *mapper = &j->boot->mapper;
    uint32_t pages = (uint32_t)(m->bytes / PAGE);
    int status;
    if (pages == 0u || pages > AGXW_G17_JOB_JOURNAL)
        return fail(j, AGXW_G17_JOB_ERR_ARGUMENT, pages);
    for (uint32_t n = 0; n < pages; n++)
    {
        uint64_t pa = 0, pte = 0;
        if (agxw_kernel_uat_translate(mapper, va + (uint64_t)n * PAGE, &pa, &pte) !=
            NTASI_AGX_UAT_ERR_UNMAPPED)
            return fail(j, AGXW_G17_JOB_ERR_MAPPING, va + (uint64_t)n * PAGE);
    }
    status = agxw_kernel_uat_map_pages(mapper, va, page_list(j, m->physical, pages), pages, prot,
                                       j->journal, AGXW_G17_JOB_JOURNAL);
    if (status != 0)
        return fail(j, AGXW_G17_JOB_ERR_MAPPING, map_detail(status, va));
    j->trace.kernel_mappings++;
    return verify_leaves(j, mapper, va, m->physical, pages, prot);
}

/* map_alias_at + the per-page translate comparison of every Linux alias. */
static int same_backing(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *a, uint64_t va_a,
                        struct agxw_kernel_uat_mapper *b, uint64_t va_b, uint64_t bytes)
{
    for (uint64_t off = 0; off < bytes; off += PAGE)
    {
        uint64_t pa_a = 0, pa_b = 0, pte = 0;
        if (agxw_kernel_uat_translate(a, va_a + off, &pa_a, &pte) != 0 ||
            agxw_kernel_uat_translate(b, va_b + off, &pa_b, &pte) != 0 || pa_a != pa_b)
            return fail(j, AGXW_G17_JOB_ERR_MAPPING, va_b + off);
    }
    return 0;
}

static int overlaps_runs(const struct agxw_g17_job *j, uint64_t va, uint64_t bytes)
{
    for (uint32_t i = 0; i < j->run_count; i++)
        if (va < j->runs[i].va + j->runs[i].bytes && j->runs[i].va < va + bytes)
            return 1;
    return 0;
}

/* MappedObject::new_wc_in_range_with_guards: 0x8000-aligned, zero-filled,
 * PROT_GPU_SHARED_RW, followed by `guards` unmapped 16 KiB pages. */
static int user_object(struct agxw_g17_job *j, uint64_t *cursor, uint64_t end, uint64_t bytes,
                       uint32_t guards, uint32_t purpose, struct agxw_g17_job_object *o)
{
    uint64_t va = (*cursor + OBJECT_ALIGN - 1u) & ~(OBJECT_ALIGN - 1u);
    uint64_t reserve = bytes + (uint64_t)guards * PAGE;
    int status;

    memset(o, 0, sizeof(*o));
    if (va < *cursor || va > end || reserve > end - va || overlaps_runs(j, va, reserve))
        return fail(j, AGXW_G17_JOB_ERR_ALLOCATION, va);
    if ((status = allocate(j, purpose, bytes, &o->memory)) != 0)
        return status;
    o->va = va;
    o->bytes = bytes;
    o->guards = guards;
    o->flags = AGXW_G17_BUNDLE_RW;
    *cursor = va + reserve;
    if ((status = map_user(j, va, &o->memory, (uint32_t)(bytes / PAGE), &prot_user_rw)) != 0)
        return status;
    o->mapped = 1;
    return 0;
}

/* parameter_buffer.rs / target_memory.rs / graphics_usc.rs validate. */
static int validate_object(struct agxw_g17_job *j, const struct agxw_g17_job_object *o,
                           uint64_t low, uint64_t high)
{
    uint64_t end = o->va + o->bytes;
    if (o->va < low || end < o->va || end + (uint64_t)o->guards * PAGE > high ||
        (o->va & (OBJECT_ALIGN - 1u)) != 0u)
        return fail(j, AGXW_G17_JOB_ERR_MAPPING, o->va);
    for (uint32_t g = 0; g < o->guards; g++)
    {
        uint64_t pa = 0, pte = 0;
        if (agxw_kernel_uat_translate(j->vm, end + (uint64_t)g * PAGE, &pa, &pte) !=
            NTASI_AGX_UAT_ERR_UNMAPPED)
            return fail(j, AGXW_G17_JOB_ERR_MAPPING, end + (uint64_t)g * PAGE);
    }
    return verify_leaves(j, j->vm, o->va, o->memory.physical,
                         (uint32_t)(o->bytes / PAGE), &prot_user_rw);
}

/* GpuAddressSpace::covers for command.rs require_range. */
static int covers(struct agxw_g17_job *j, uint64_t va, uint64_t size, int write)
{
    if (size == 0u || va + size <= va)
        return 0;
    if (j->vm_covers != NULL) /* 0.19.18.0: the refusal replay's client VM */
        return j->vm_covers(j->vm_covers_context, va, size, write);
    for (uint64_t page = va & ~(PAGE - 1u); page < va + size; page += PAGE)
    {
        uint64_t pa = 0, pte = 0;
        if (agxw_kernel_uat_translate(j->vm, page, &pa, &pte) != 0 ||
            ((pte >> 6) & 3u) != 2u || ((pte >> 55) & 1u) == 0u || ((pte >> 11) & 1u) == 0u)
            return 0;
        if (write && ((pte >> 54) & 1u) == 0u && ((pte >> 53) & 1u) == 0u)
            return 0;
    }
    return 1;
}

static uint8_t *run_cpu(struct agxw_g17_job *j, uint64_t va)
{
    for (uint32_t i = 0; i < j->run_count; i++)
        if (va >= j->runs[i].va && va - j->runs[i].va < j->runs[i].bytes)
            return j->runs[i].memory.cpu + (va - j->runs[i].va);
    return NULL;
}

/* ---- Bundle pages -------------------------------------------------------------------------- */

static int load_bundle(struct agxw_g17_job *j, const struct agxw_g17_bundle *b)
{
    uint32_t i = 0;
    while (i < b->page_count)
    {
        uint64_t va, next;
        uint32_t flags, next_flags, n = 1;
        const uint8_t *data;
        struct agxw_g17_job_object *run;
        int status;

        if (agxw_g17_bundle_page(b, i, &va, &flags, &data) != 0)
            return fail(j, AGXW_G17_JOB_ERR_BUNDLE, i);
        while (i + n < b->page_count && n < 64u &&
               agxw_g17_bundle_page(b, i + n, &next, &next_flags, NULL) == 0 &&
               next == va + (uint64_t)n * PAGE && next_flags == flags)
            n++;
        if (j->run_count >= AGXW_G17_JOB_MAX_RUNS)
            return fail(j, AGXW_G17_JOB_ERR_BUNDLE, va);
        /* The driver reservation is never user memory. */
        if (job_range_in_driver(j, va, (uint64_t)n * PAGE))
            return fail(j, AGXW_G17_JOB_ERR_MAPPING, va);
        run = &j->runs[j->run_count];
        memset(run, 0, sizeof(*run));
        if ((status = allocate(j, AGXW_G17_JOB_MEM_BUNDLE, (uint64_t)n * PAGE, &run->memory)) != 0)
            return status;
        for (uint32_t k = 0; k < n; k++)
        {
            if (agxw_g17_bundle_page(b, i + k, NULL, NULL, &data) != 0)
                return fail(j, AGXW_G17_JOB_ERR_BUNDLE, i + k);
            memcpy(run->memory.cpu + (size_t)k * PAGE, data, (size_t)PAGE);
        }
        run->va = va;
        run->bytes = (uint64_t)n * PAGE;
        run->flags = flags;
        j->run_count++;
        /* VM_BIND READ -> PROT_GPU_SHARED_RO, READ|WRITE -> RW (file.rs). */
        if ((status = map_user(j, va, &run->memory, n,
                               flags == AGXW_G17_BUNDLE_RO ? &prot_user_ro : &prot_user_rw)) != 0)
            return status;
        run->mapped = 1;
        i += n;
    }
    j->trace.bundle_pages = b->page_count;
    j->trace.bundle_runs = j->run_count;
    /* Before submission every GPU-visible output page still holds 0xa5. */
    for (uint64_t off = 0; off < AGXW_G17_TRIANGLE_BYTES; off += PAGE)
    {
        uint8_t *cpu = run_cpu(j, AGXW_G17_TRIANGLE_PIXELS + off);
        if (cpu == NULL)
            return fail(j, AGXW_G17_JOB_ERR_BUNDLE, AGXW_G17_TRIANGLE_PIXELS + off);
        for (uint32_t k = 0; k < PAGE; k++)
            if (get8(cpu, k) != 0xa5u)
                return fail(j, AGXW_G17_JOB_ERR_BUNDLE, AGXW_G17_TRIANGLE_PIXELS + off + k);
    }
    return 0;
}

/* ---- Translation (command.rs / drm.rs) ----------------------------------------------------- */

struct program
{
    uint32_t usc;
    uint64_t resource_spec; /* rsrc_spec | rsrc_spec_hi << 32 */
};

/* The UAPI render command the J813 Linux first job submitted
 * (tools/aurora/j813/m5-drm-render.c:280-311), as the M5 drm_asahi payload
 * (agxw_agx3_uapi.h). */
static const struct agxw_g17_uapi_cmd_render triangle_command = {
    .base = {
        .flags = AGXW_G17_RENDER_PROCESS_EMPTY_TILES | AGXW_G17_RENDER_RSRC_SPEC_HI,
        .vdm_ctrl_stream_base = UINT64_C(0x1000018000),
        .isp_scissor_base = UINT64_C(0x10000180000),
        .isp_dbias_base = UINT64_C(0x100002d8000),
        .ppp_multisamplectl = 0x88u,
        .ppp_ctrl = 0x202u,
        .width_px = 256u,
        .height_px = 256u,
        .layers = 1u,
        .utile_width_px = 32u,
        .utile_height_px = 32u,
        .samples = 1u,
        .isp_merge_upper_x = 0x3bddb3d9u,
        .isp_merge_upper_y = 0x3bddb3d9u,
        .bg = {0x170200u, 0x40u},
        .eot = {0x170400u, 0u},
        .partial_bg = {0x170000u, 0x40u},
        .partial_eot = {0x170400u, 0u},
        .isp_bgobjdepth = 0x3f800000u,
    },
    .bg_rsrc_spec_hi = 0xffff8000u,
    .bg_partial_rsrc_spec_hi = 0xffff8000u,
};


/* graphics_job.rs triangle_parameters() */
static void triangle_parameters(struct agxw_g17_render_parameters *p,
                                struct agxw_g17_render_controls *c)
{
    agxw_g17_source_rsrc8(p);
    p->aux_fb = UINT64_C(0x10000288000);
    p->aux_fb_flags = 0x10c001u;
    p->aux_fb_page_count = 0x100000u;
    p->context_base = DRIVER_BASE;
    p->cycle = 0x220040u;
    p->deflake_1 = UINT64_C(0x1000068340);
    p->deflake_2 = UINT64_C(0x1000068040);
    p->deflake_3 = UINT64_C(0x1000068000);
    p->depth_aux_buffer = 0;
    p->depth_aux_stride = 0;
    p->depth_buffer = 0;
    p->depth_clear_value_bits = 0x3f800000u;
    p->depth_dimensions = 0;
    p->depth_flags = 0;
    p->depth_stride = 0;
    p->encoder = UINT64_C(0x1000018000);
    p->fragment_lifecycle = UINT64_C(0x4089f4c0508e74c);
    p->fragment_status = UINT64_C(0x1000258000);
    p->layermeta = UINT64_C(0x1000261000);
    p->heapmeta = UINT64_C(0x1000261000);
    p->width = 256;
    p->height = 256;
    p->layers = 1;
    p->lifecycle = UINT64_C(0x4089f4c0508e74d);
    p->load_pipeline = UINT64_C(0x10000170200);
    p->load_pipeline_bind = UINT64_C(0xffff800000000040);
    p->merge_upper_x_bits = 0x3bddb3d9u;
    p->merge_upper_y_bits = 0x3bddb3d9u;
    p->multisample_control = 0x88u;
    p->occlusion_query_base = 0;
    p->ppp_control = 0x202u;
    p->record_index = 0x80041u;
    p->stencil_aux_buffer = 0;
    p->stencil_aux_stride = 0;
    p->stencil_buffer = 0;
    p->stencil_clear_value = 0;
    p->stencil_stride = 0;
    p->store_pipeline = UINT64_C(0x10000170400);
    p->store_pipeline_bind = 0;
    p->ta_hardware_buffer_id = PB_HARDWARE_ID;
    p->ta_status = UINT64_C(0x1000078000);
    p->tib_blocks = 0;
    p->tile_config = 0x10280u;
    p->tilemap = UINT64_C(0x1000260000);
    p->tpc = UINT64_C(0x1000288000);
    p->usc_flist_hardware_buffer_id = USC_HARDWARE_ID;
    p->utile_config = 0xa000u;
    p->utile_height = 32;
    p->utile_width = 32;
    p->absolute_pointers = 0;
    p->partial_store_pipeline_bind = 0;
    p->partial_store_pipeline = UINT64_C(0x10000170400);
    p->partial_load_pipeline_bind = UINT64_C(0xffff800000000040);
    p->partial_load_pipeline = UINT64_C(0x10000170000);
    p->depth_bias_array = UINT64_C(0x100002d8000);
    p->scissor_array = UINT64_C(0x10000180000);
    p->ta_timestamp_start = JOB_HIGH + TIMESTAMPS;
    p->ta_timestamp_end = p->ta_timestamp_start + 8u;
    p->fragment_timestamp_start = p->ta_timestamp_start + 16u;
    p->fragment_timestamp_end = p->ta_timestamp_start + 24u;
    memset(c, 0, sizeof(*c));
    c->ta.resource_flags = 0x4054bu;
    c->ta.resource_control = UINT64_C(0x200000001);
    c->ta.ptc_max = 0xc6u;
    c->ta.work_key = 0x300u;
    c->fragment.resource_flags = 0x104054bu;
    c->fragment.resource_control = UINT64_C(0x200000001);
    c->fragment.ptc_max = 0xceu;
    c->fragment.work_key = 0x300u;
    c->ta_tile_control = 0x10c08860u;
    c->ta_dispatch_control = 0x700u;
    c->fragment_raster_control = UINT64_C(0x200000ff0200);
    c->fragment_tile_flags = UINT64_C(0x200003717f);
    c->store_pipeline_2_bind = 0;
    c->store_pipeline_2 = UINT64_C(0x10000170400);
    c->partial_store_pipeline_2_bind = 0;
    c->partial_store_pipeline_2 = UINT64_C(0x10000170400);
    c->partial_tile_flags = 0x200000u;
}

/* command.rs translate_render_command for the admitted subset, from an M5
 * drm_asahi render payload (agxw_agx3_uapi.h). */
/* The translator's view of the job's VM (command.rs GpuAddressSpace): only
 * client memory. Item 85: the driver's own objects share the VM, so a
 * command may not name any byte of [KERNEL_START, KERNEL_END), whatever the
 * access (a ZLS store or query aimed there would let the GPU write driver
 * state; a read would leak it). */
/* drm.rs UserAddressSpace::covers: vm_layout::user_range_contains (from
 * DRIVER_BASE to USER_END, never the driver reservation), then the VM. */
static int translate_covers(void *context, uint64_t address, uint64_t size,
                            enum agxw_g17_gpu_access access)
{
    struct agxw_g17_job *j = (struct agxw_g17_job *)context;
    if (size == 0u || address + size <= address || address < DRIVER_BASE ||
        address + size > USER_END || job_range_in_driver(j, address, size))
        return 0;
    return covers(j, address, size, access != AGXW_G17_GPU_READ);
}

/* drm.rs M5Queue::submit's render path (core/agxw_agx3_translate.c, checked
 * against the Rust): the raw M5 payload against the VM, from the reference
 * profile (graphics_job.rs triangle_parameters). Writes nothing on refusal.
 * `refusal` (optional, 0.19.18.0) gets the translator's status and detail
 * and the USC check. */
static int translate_to(struct agxw_g17_job *j, const void *payload, size_t bytes,
                        struct agxw_g17_render_parameters *p, struct agxw_g17_render_controls *ctl,
                        uint64_t usc_required[2], struct agxw_g17_job_refusal *refusal)
{
    const struct agxw_g17_translate_space space = {j, translate_covers, USC_EXEC_BASE, DRIVER_BASE,
                                                   USER_END};
    int status;
    triangle_parameters(&j->next_profile, &j->next_profile_controls);
    status = agxw_g17_translate_render_detail((const uint8_t *)payload, bytes, NULL, NULL, &space,
                                              &j->next_profile, &j->next_profile_controls, p, ctl,
                                              usc_required, refusal != NULL ? &refusal->detail : NULL);
    if (refusal != NULL)
        refusal->translate_status = status;
    if (status != 0)
        return fail(j, AGXW_G17_JOB_ERR_TRANSLATE, (uint64_t)(uint32_t)status);
    if (usc_required[0] == 0u || usc_required[0] > USC_CAPACITY || usc_required[1] == 0u ||
        usc_required[1] > USC_CAPACITY)
    {
        if (refusal != NULL)
            refusal->job_check = AGXW_G17_JOB_CHECK_USC;
        return fail(j, AGXW_G17_JOB_ERR_TRANSLATE, 5);
    }
    /* 0.19.19.0: tib_blocks above the forced +0x1fb0 (FAILURE-MODES-stage1-tib.md).
     * 0.47.12.0: 2x/4x MSAA (admitted at sample_size_B == 8 matching +0x1fb0 = 8)
     * encodes tib_blocks = samples << 16 (25G76 Linux m5/drm.rs:344). */
    const uint32_t msaa_samples = 1u << (uint32_t)(p->utile_config & 3u);
    const int msaa_tib_ok = (msaa_samples == 2u || msaa_samples == 4u) &&
                            p->tib_blocks == ((uint64_t)msaa_samples << 16);
    if (!msaa_tib_ok && p->tib_blocks > AGXW_G17_JOB_TIB_BLOCKS_MAX)
    {
        if (refusal != NULL)
        {
            refusal->mismatch = AGXW_G17_JOB_MISMATCH_TIB_BLOCKS;
            refusal->mismatch_mask = 1u << (AGXW_G17_JOB_MISMATCH_TIB_BLOCKS - 1u);
            refusal->command[AGXW_G17_JOB_MISMATCH_TIB_BLOCKS - 1u] = p->tib_blocks;
        }
        return fail(j, AGXW_G17_JOB_ERR_TRANSLATE, 6);
    }
    return 0;
}

static int apply_render_resource_plan(struct agxw_g17_job *j,
                                      struct agxw_g17_render_controls *controls,
                                      uint64_t usc_required[2],
                                      const struct agxw_g17_render_resource_plan *plan,
                                      struct agxw_g17_job_refusal *refusal)
{
    if (controls == NULL || usc_required == NULL || plan == NULL || !plan->valid)
        return 0;
    controls->ta.resource_flags = plan->ta_resource_flags;
    controls->ta.ptc_max = plan->ta_ptc_max;
    controls->fragment.resource_flags = plan->fragment_resource_flags;
    controls->fragment.ptc_max = plan->fragment_ptc_max;
    if (plan->ta_minimum_bytes > usc_required[0])
        usc_required[0] = plan->ta_minimum_bytes;
    if (plan->fragment_minimum_bytes > usc_required[1])
        usc_required[1] = plan->fragment_minimum_bytes;
    if (usc_required[0] == 0u || usc_required[0] > USC_CAPACITY ||
        usc_required[1] == 0u || usc_required[1] > USC_CAPACITY)
    {
        if (refusal != NULL)
            refusal->job_check = AGXW_G17_JOB_CHECK_USC;
        return fail(j, AGXW_G17_JOB_ERR_TRANSLATE, 5);
    }
    return 0;
}

/* Item 81 (open): the first command, with the evidence (0.19.18.0). */
static int translate(struct agxw_g17_job *j, const void *payload, size_t bytes)
{
    memset(&j->refusal, 0, sizeof(j->refusal));
    j->refusal.status = translate_to(j, payload, bytes, &j->parameters, &j->controls,
                                     j->usc_required, &j->refusal);
    if (j->refusal.status == 0 && payload != NULL && bytes >= 0xa0u)
    {
        j->sample_size = ((const uint8_t *)payload)[0x9fu];
        j->render_flags = get32((const uint8_t *)payload, 0u);
    }
    return j->refusal.status;
}

/* Item 75's check: translate into next_*, then the parameters the objects
 * were sized for (width, height, layers, utile_config) must be the retained
 * ones. tib_blocks is recorded, not compared (0.19.19.0): translate_to caps it. */
static int check_command(struct agxw_g17_job *j, const void *command, size_t command_bytes,
                         int compare, struct agxw_g17_job_refusal *r)
{
    const struct agxw_g17_render_parameters *was = &j->parameters, *now_p = &j->next_parameters;
    int status;

    memset(r, 0, sizeof(*r));
    r->retained[0] = was->width, r->retained[1] = was->height, r->retained[2] = was->layers;
    r->retained[3] = was->utile_config, r->retained[4] = was->tib_blocks;
    status = translate_to(j, command, command_bytes, &j->next_parameters, &j->next_controls,
                          j->next_usc_required, r);
    if (status == 0 && command != NULL && command_bytes >= 0xa0u)
    {
        j->next_sample_size = ((const uint8_t *)command)[0x9fu];
        j->next_render_flags = get32((const uint8_t *)command, 0u);
    }
    if (status == 0 && compare)
    {
        r->compared = 1;
        r->command[0] = now_p->width, r->command[1] = now_p->height, r->command[2] = now_p->layers;
        r->command[3] = now_p->utile_config, r->command[4] = now_p->tib_blocks;
        for (uint32_t i = 0; i < AGXW_G17_JOB_MISMATCH_UTILE_CONFIG; i++)
            if (r->command[i] != r->retained[i])
            {
                r->mismatch_mask |= 1u << i;
                if (r->mismatch == AGXW_G17_JOB_MISMATCH_NONE)
                    r->mismatch = i + 1u;
            }
        if (r->mismatch_mask != 0u)
            status = AGXW_G17_JOB_ERR_TRANSLATE;
    }
    r->status = status;
    return status;
}

static void clear_prepared_command(struct agxw_g17_job *j)
{
    if (j == NULL)
        return;
    j->prepared_valid = 0;
    j->prepared_pipelined = 0;
    j->prepared_generation = 0u;
    j->prepared_command = NULL;
    j->prepared_command_bytes = 0u;
    j->prepared_vm = NULL;
    j->checked_valid = 0;
    j->checked_command = NULL;
    j->checked_bytes = 0u;
    j->checked_vm = NULL;
    j->compute_prepared_valid = 0;
    j->compute_prepared_payload = NULL;
    j->compute_prepared_bytes = 0u;
    j->compute_prepared_vm = NULL;
}

int agxw_g17_job_check_command(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                               int compare,
                               int (*vm_covers)(void *context, uint64_t va, uint64_t size, int write),
                               void *vm_context, struct agxw_g17_job_refusal *refusal)
{
    int status;
    if (job != NULL && job->boot != NULL && job->boot->config.g16 != NULL)
        return agxw_g16_job_check_command(job, command, command_bytes, compare, vm_covers,
                                          vm_context, refusal);
    if (job != NULL && job->boot != NULL && job->boot->config.is_g15c != 0u)
        return agxw_g15_job_check_command(job, command, command_bytes, compare, vm_covers,
                                          vm_context, refusal);
    if (job != NULL && job->boot != NULL && job->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_check_command(job, command, command_bytes, compare, vm_covers,
                                                vm_context, refusal);
    if (job != NULL && job->boot != NULL && job->boot->config.is_g18g != 0u)
        return agxw_g18_job_check_command(job, command, command_bytes, compare, vm_covers,
                                          vm_context, refusal);
    if (job != NULL && job->boot != NULL && job->boot->config.is_g16x != 0u)
        return agxw_g16x_job_check_command(job, command, command_bytes, compare, vm_covers,
                                           vm_context, refusal);
    if (job == NULL || refusal == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    clear_prepared_command(job);
    job->vm_covers = vm_covers;
    job->vm_covers_context = vm_context;
    status = check_command(job, command, command_bytes, compare, refusal);
    job->vm_covers = NULL;
    job->vm_covers_context = NULL;
    return status;
}

/* ---- Driver objects in the user VM ------------------------------------------------------- */

#define USC_DIRECTORY_BYTES ((uint64_t)DIRECTORY_ENTRIES * 8u)
/* Parameter-buffer metadata objects after pb_blocks[0..nb-1]: page list, metrics, scene, discard. */
static const uint64_t pb_meta_bytes[4] = {PB_PAGE_LIST_BYTES, 0x4000u, 0x4000u, 0x8000u};

/* Target, TPC, deflake, TA status, fragment status, auxiliary. */
static int target_object_bytes_for(uint32_t width, uint32_t height, uint16_t layers,
                                   uint8_t utile_width, uint8_t utile_height, uint32_t clusters,
                                   uint64_t deflake_bytes, uint64_t sizes[6],
                                   struct agxw_g17_target_layout *layout)
{
    if (agxw_g17_render_target_layout(width, height, layers, utile_width, utile_height,
                                      clusters != 0u ? clusters : 1u, layout) != 0)
        return -1;
    const uint64_t requested[2] = {layout->target_bytes, layout->tpc_bytes};
    for (unsigned i = 0; i < 2u; i++)
    {
        uint64_t capacity = PAGE;
        if (requested[i] == 0u || requested[i] > PAGE * AGXW_G17_JOB_JOURNAL)
            return -1;
        while (capacity < requested[i])
            capacity *= 2u;
        sizes[i] = capacity;
    }
    sizes[2] = deflake_bytes >= AGXW_G17_TARGET_PAGE_BYTES ? deflake_bytes
                                                           : AGXW_G17_TARGET_PAGE_BYTES;
    sizes[3] = sizes[4] = AGXW_G17_TARGET_PAGE_BYTES;
    sizes[5] = AGXW_G17_TARGET_AUX_BYTES;
    return 0;
}

static int target_object_bytes(const struct agxw_g17_job *j, uint32_t width, uint32_t height,
                               uint16_t layers, uint8_t utile_width, uint8_t utile_height,
                               uint64_t sizes[6], struct agxw_g17_target_layout *layout)
{
    return target_object_bytes_for(width, height, layers, utile_width, utile_height,
                                   job_num_clusters(j), job_deflake_bytes(j), sizes, layout);
}

/* graphics_usc.rs new_in_range: the directory's units in block order and an
 * all-free free list. The open and the hand-off scrub (item 91) both run it
 * on zeroed objects. */
static void encode_usc_pool(struct agxw_g17_job *j)
{
    uint8_t *dir = j->usc_directory.memory.cpu, *fl = j->usc_freelist.memory.cpu;
    for (uint32_t unit = 0; unit < UNIT_COUNT; unit++)
        put64(dir, (size_t)unit * 8u,
              j->usc_blocks[unit / UNITS_PER_BLOCK].va + (uint64_t)(unit % UNITS_PER_BLOCK) * UNIT_BYTES);
    for (uint32_t b = 0; b < USC_BLOCKS; b++)
        put64(fl, (size_t)b * 0x40u, j->usc_blocks[b].va | (UINT64_C(1) << 61));
}

static int build_usc(struct agxw_g17_job *j)
{
    const uint64_t aux_end = job_aux_end(j);
    int status;
    j->auxiliary_next = job_aux_start(j); /* vm_layout::auxiliary_range */
    if ((status = user_object(j, &j->auxiliary_next, aux_end, USC_DIRECTORY_BYTES,
                              2, AGXW_G17_JOB_MEM_USC, &j->usc_directory)) != 0 ||
        (status = user_object(j, &j->auxiliary_next, aux_end, PAGE, 1, AGXW_G17_JOB_MEM_USC,
                              &j->usc_freelist)) != 0)
        return status;
    for (uint32_t b = 0; b < USC_BLOCKS; b++)
        if ((status = user_object(j, &j->auxiliary_next, aux_end, USC_BLOCK_BYTES, 2,
                                  AGXW_G17_JOB_MEM_USC, &j->usc_blocks[b])) != 0)
            return status;
    encode_usc_pool(j);
    return 0;
}

static int block_base(struct agxw_g17_job *j, uint64_t va, uint32_t *base)
{
    uint64_t offset = va - DRIVER_BASE;
    if (va < DRIVER_BASE || (offset & 0x7fffu) != 0u || (offset >> 15) > UINT32_MAX)
        return fail(j, AGXW_G17_JOB_ERR_MAPPING, va);
    *base = (uint32_t)(offset >> 15);
    return 0;
}

/* parameter_buffer.rs new_reference: 16 pages per block, in block order (the
 * open and the hand-off scrub, on a zeroed page list). */
static int encode_page_list(struct agxw_g17_job *j)
{
    const uint32_t nb = job_pb_blocks(j);
    int status;
    for (uint32_t b = 0; b < nb; b++)
    {
        uint32_t first;
        if ((status = block_base(j, j->pb_blocks[b].va, &first)) != 0)
            return status;
        for (uint32_t page = 0; page < PB_PAGES_PER_BLOCK; page++)
            put32(j->page_list.memory.cpu, (size_t)(b * PB_PAGES_PER_BLOCK + page) * 4u,
                  first + page);
    }
    return 0;
}

static int build_parameter_buffer(struct agxw_g17_job *j)
{
    const uint32_t nb = job_pb_blocks(j);
    const uint64_t c_end = job_compact_end(j);
    struct agxw_g17_job_object *meta[4] = {&j->page_list, &j->metrics, &j->scene, &j->discard};
    int status;
    if (j->compact_next == 0u)
        j->compact_next = job_compact_start(j); /* append after cold compute storage */
    for (uint32_t b = 0; b < nb; b++)
        if ((status = user_object(j, &j->compact_next, c_end, PB_BLOCK_BYTES, 2,
                                  AGXW_G17_JOB_MEM_PARAMETER, &j->pb_blocks[b])) != 0)
            return status;
    for (unsigned i = 0; i < 4u; i++)
        if ((status = user_object(j, &j->compact_next, c_end, pb_meta_bytes[i], 2,
                                  AGXW_G17_JOB_MEM_PARAMETER, meta[i])) != 0)
            return status;
    return encode_page_list(j);
}

static struct agxw_g17_job_object *target_slot_obj(struct agxw_g17_job *j, uint32_t slot,
                                                   unsigned idx)
{
    if (slot == 0u)
        return idx == 0u ? &j->target : (idx == 1u ? &j->tpc : &j->deflake);
    return idx == 0u ? &j->target_cache_extra[slot - 1u].target
                     : (idx == 1u ? &j->target_cache_extra[slot - 1u].tpc
                                  : &j->target_cache_extra[slot - 1u].deflake);
}

static const struct agxw_g17_job_object *target_slot_obj_c(const struct agxw_g17_job *j,
                                                           uint32_t slot, unsigned idx)
{
    if (slot == 0u)
        return idx == 0u ? &j->target : (idx == 1u ? &j->tpc : &j->deflake);
    return idx == 0u ? &j->target_cache_extra[slot - 1u].target
                     : (idx == 1u ? &j->target_cache_extra[slot - 1u].tpc
                                  : &j->target_cache_extra[slot - 1u].deflake);
}

#define AGXW_G17_JOB_TARGET_COMPANION_MAX_SLOTS 42u
#define AGXW_G17_JOB_TARGET_COMPANION_PER_GEOM 10u
#define AGXW_G17_JOB_TARGET_COMPANION_HOT_AGE 256u

static uint32_t target_cache_count_matches(const struct agxw_g17_job *j, uint32_t width,
                                           uint32_t height, uint16_t layers,
                                           uint64_t utile_config, int *first_hit,
                                           uint64_t *match_mask)
{
    const uint32_t count = j->target_cache_count <= AGXW_G17_JOB_TARGET_CACHE_SLOTS
                               ? j->target_cache_count
                               : AGXW_G17_JOB_TARGET_CACHE_SLOTS;
    uint32_t matches = 0u;
    int first = -1;
    uint64_t mask = 0u;

    for (uint32_t s = 0; s < count; s++)
    {
        const struct agxw_g17_target_cache_meta *m = &j->target_cache[s];
        if (m->valid && m->width == width && m->height == height && m->layers == layers &&
            m->utile_config == utile_config)
        {
            if (first < 0)
                first = (int)s;
            if (s < 64u)
                mask |= (UINT64_C(1) << s);
            matches++;
        }
    }
    if (first_hit != NULL)
        *first_hit = first;
    if (match_mask != NULL)
        *match_mask = mask;
    return matches;
}

/* Count slots that are duplicate ping-pong companions (same geometry as an earlier slot). */
static uint32_t target_cache_companion_pair_count(const struct agxw_g17_job *j)
{
    const uint32_t count = j->target_cache_count <= AGXW_G17_JOB_TARGET_CACHE_SLOTS
                               ? j->target_cache_count
                               : AGXW_G17_JOB_TARGET_CACHE_SLOTS;
    uint32_t pairs = 0u;
    for (uint32_t s = 1u; s < count; s++)
    {
        const struct agxw_g17_target_cache_meta *m = &j->target_cache[s];
        if (!m->valid)
            continue;
        for (uint32_t prev = 0u; prev < s; prev++)
        {
            const struct agxw_g17_target_cache_meta *p = &j->target_cache[prev];
            if (p->valid && p->width == m->width && p->height == m->height &&
                p->layers == m->layers && p->utile_config == m->utile_config)
            {
                pairs++;
                break;
            }
        }
    }
    return pairs;
}

static int target_cache_slot_is_paired(const struct agxw_g17_job *j, uint32_t slot)
{
    const uint32_t count = j->target_cache_count <= AGXW_G17_JOB_TARGET_CACHE_SLOTS
                               ? j->target_cache_count
                               : AGXW_G17_JOB_TARGET_CACHE_SLOTS;
    const struct agxw_g17_target_cache_meta *m;
    if (slot >= count || !j->target_cache[slot].valid)
        return 0;
    m = &j->target_cache[slot];
    for (uint32_t s = 0u; s < count; s++)
    {
        const struct agxw_g17_target_cache_meta *o;
        if (s == slot)
            continue;
        o = &j->target_cache[s];
        if (o->valid && o->width == m->width && o->height == m->height &&
            o->layers == m->layers && o->utile_config == m->utile_config)
            return 1;
    }
    return 0;
}

static int target_cache_slot_is_hot_paired(const struct agxw_g17_job *j, uint32_t slot)
{
    if (!target_cache_slot_is_paired(j, slot))
        return 0;
    return (j->target_cache_use_seq - j->target_cache[slot].last_use) <=
           AGXW_G17_JOB_TARGET_COMPANION_HOT_AGE;
}

static int target_cache_needs_companion(const struct agxw_g17_job *j, uint32_t match_count,
                                        uint64_t match_mask)
{
    return match_count >= 1u && match_count < AGXW_G17_JOB_TARGET_COMPANION_PER_GEOM &&
           (j->target_cache_collision_mask & match_mask) != 0u &&
           (j->target_cache_no_companion_mask & match_mask) == 0u &&
           target_cache_companion_pair_count(j) < AGXW_G17_JOB_TARGET_COMPANION_MAX_SLOTS;
}

static int target_cache_find(const struct agxw_g17_job *j, uint32_t width, uint32_t height,
                             uint16_t layers, uint64_t utile_config)
{
    const uint32_t count = j->target_cache_count <= AGXW_G17_JOB_TARGET_CACHE_SLOTS
                               ? j->target_cache_count
                               : AGXW_G17_JOB_TARGET_CACHE_SLOTS;
    int best_slot = -1;
    uint32_t best_busy_gen = UINT32_MAX;

    for (uint32_t s = 0; s < count; s++)
    {
        const struct agxw_g17_target_cache_meta *m = &j->target_cache[s];
        uint32_t newest_gen = 0u;
        if (!(m->valid && m->width == width && m->height == height && m->layers == layers &&
              m->utile_config == utile_config))
            continue;
        if (j->inflight_count == 0u)
            return (int)s;
        for (uint32_t i = 0u; i < j->inflight_count; i++)
        {
            const struct agxw_g17_job_inflight_entry *ie =
                &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
            if (ie->phase == AGXW_G17_JOB_PHASE_DRAW && ie->target_slot == s &&
                ie->generation > newest_gen)
                newest_gen = ie->generation;
        }
        if (newest_gen == 0u)
            return (int)s;
        if (newest_gen < best_busy_gen)
        {
            best_busy_gen = newest_gen;
            best_slot = (int)s;
        }
    }
    return best_slot;
}

static int target_cache_slot_inflight(const struct agxw_g17_job *j, uint32_t slot)
{
    for (uint32_t i = 0u; i < j->inflight_count; i++)
    {
        const struct agxw_g17_job_inflight_entry *ie =
            &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
        if (ie->phase == AGXW_G17_JOB_PHASE_DRAW && ie->target_slot == slot)
            return 1;
    }
    return 0;
}

/* Find an idle (not referenced by any in-flight draw) best-fit LRU target-cache
 * slot whose existing target/TPC/deflake buffers already fit without allocation
 * or UAT modification, preferring unpaired slots and smallest fitting buffer
 * capacity (breaking ties by LRU) so small passes never evict full-screen slots. */
static int target_cache_find_pipelined_victim(const struct agxw_g17_job *j,
                                              uint64_t need_target_bytes,
                                              uint64_t need_tpc_bytes,
                                              uint64_t exclude_mask,
                                              int allow_hot_paired)
{
    const unsigned max_pass = allow_hot_paired ? 2u : 1u;
    int victim = -1;
    if (j->target_cache_count != AGXW_G17_JOB_TARGET_CACHE_SLOTS)
        return -1;
    for (unsigned pass = 0u; pass < max_pass && victim < 0; pass++)
    {
        const int require_unpaired = (pass == 0u);
        uint64_t best_cap = UINT64_MAX;
        uint64_t best_use = UINT64_MAX;
        for (uint32_t s = 0u; s < AGXW_G17_JOB_TARGET_CACHE_SLOTS; s++)
        {
            const struct agxw_g17_job_object *tgt = target_slot_obj_c(j, s, 0u);
            const struct agxw_g17_job_object *tpc = target_slot_obj_c(j, s, 1u);
            const struct agxw_g17_job_object *dfl = target_slot_obj_c(j, s, 2u);
            uint64_t cap;
            if (s < 64u && (exclude_mask & (UINT64_C(1) << s)) != 0u)
                continue;
            if (target_cache_slot_inflight(j, s))
                continue;
            if (tgt->memory.cpu == NULL || tpc->memory.cpu == NULL || dfl->memory.cpu == NULL ||
                tgt->bytes < need_target_bytes || tpc->bytes < need_tpc_bytes ||
                dfl->bytes < job_deflake_bytes(j))
                continue;
            if (require_unpaired && target_cache_slot_is_hot_paired(j, s))
                continue;
            cap = tgt->bytes + tpc->bytes;
            if (cap < best_cap || (cap == best_cap && j->target_cache[s].last_use < best_use))
            {
                best_cap = cap;
                best_use = j->target_cache[s].last_use;
                victim = (int)s;
            }
        }
    }
    return victim;
}

/* target_memory.rs new: the deflake page for one target cache slot's render size. */
static int encode_deflake_slot(struct agxw_g17_job *j, uint32_t target_slot, uint32_t width,
                               uint32_t height)
{
    struct agxw_g17_job_object *dfl = target_slot_obj(j, target_slot, 2u);
    if (agxw_g17_initialize_deflake(dfl->memory.cpu, (size_t)dfl->bytes, width, height) != 0)
        return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0xdf);
    return 0;
}

static int encode_deflake(struct agxw_g17_job *j)
{
    return encode_deflake_slot(j, j->active_target_slot, j->parameters.width, j->parameters.height);
}

static int build_target(struct agxw_g17_job *j)
{
    struct agxw_g17_target_layout layout;
    const struct agxw_g17_render_parameters *p = &j->parameters;
    struct agxw_g17_job_object *objects[6] = {&j->target, &j->tpc, &j->deflake,
                                              &j->ta_status, &j->fragment_status, &j->auxiliary};
    uint64_t sizes[6];
    int status;

    if (target_object_bytes(j, p->width, p->height, p->layers, p->utile_width, p->utile_height,
                            sizes, &layout) != 0)
        return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0x7a);
    for (unsigned i = 0; i < 6u; i++)
    {
        if (sizes[i] == 0u || (sizes[i] & (PAGE - 1u)) != 0u)
            return fail(j, AGXW_G17_JOB_ERR_ENCODE, sizes[i]);
        if ((status = user_object(j, &j->compact_next, job_compact_end(j), sizes[i], 2,
                                  AGXW_G17_JOB_MEM_TARGET, objects[i])) != 0)
            return status;
    }
    j->layermeta_offset = layout.layermeta_offset;
    j->heapmeta_offset = layout.heapmeta_offset;
    j->target_cache_count = 1u;
    j->active_target_slot = 0u;
    j->target_cache_use_seq = 1u;
    j->target_cache_collision_mask = 0u;
    j->target_cache_no_companion_mask = 0u;
    memset(j->target_cache, 0, sizeof(j->target_cache));
    j->target_cache[0].valid = 1u;
    j->target_cache[0].width = p->width;
    j->target_cache[0].height = p->height;
    j->target_cache[0].layers = p->layers;
    j->target_cache[0].utile_config = p->utile_config;
    j->target_cache[0].layermeta_offset = layout.layermeta_offset;
    j->target_cache[0].heapmeta_offset = layout.heapmeta_offset;
    j->target_cache[0].last_use = 1u;
    return encode_deflake_slot(j, 0u, p->width, p->height);
}

/* target_memory.rs apply + graphics_job.rs from_memory overrides. */
static int apply_owned_state_slot(struct agxw_g17_job *j, uint32_t slot)
{
    struct agxw_g17_render_parameters *p = &j->parameters;
    const uint32_t tslot =
        j->active_target_slot < j->target_cache_count ? j->active_target_slot : 0u;
    const struct agxw_g17_job_object *tgt = target_slot_obj_c(j, tslot, 0u);
    const struct agxw_g17_job_object *tpc = target_slot_obj_c(j, tslot, 1u);
    const struct agxw_g17_job_object *dfl = target_slot_obj_c(j, tslot, 2u);
    const uint64_t scene_off = (uint64_t)(slot + 1u) * 0x40u;
    const uint64_t ts_base = JOB_HIGH + slot_timestamps_off(slot);
    p->context_base = DRIVER_BASE;
    p->tilemap = tgt->va;
    p->layermeta = tgt->va + j->layermeta_offset;
    p->heapmeta = tgt->va + j->heapmeta_offset;
    p->tpc = tpc->va;
    p->deflake_3 = dfl->va;
    if (job_num_clusters(j) > 1u)
    {
        uint32_t aux_off = 0x40u, stream_off = 0x340u;
        agxw_g17_context_store_offsets(job_num_clusters(j), &aux_off, &stream_off, NULL);
        p->deflake_2 = dfl->va + aux_off;
        p->deflake_1 = dfl->va + stream_off;
    }
    else
    {
        p->deflake_2 = dfl->va + 0x40u;
        p->deflake_1 = dfl->va + 0x340u;
    }
    p->ta_status = j->ta_status.va;
    p->fragment_status = j->fragment_status.va;
    p->aux_fb = j->auxiliary.va;
    p->cycle = j->scene.va - DRIVER_BASE + scene_off;
    if (agxw_g17_parameter_buffer_metrics_record(j->metrics.va + scene_off, &p->record_index) != 0)
        return fail(j, AGXW_G17_JOB_ERR_ENCODE, j->metrics.va + scene_off);
    p->ta_hardware_buffer_id = PB_HARDWARE_ID;
    p->usc_flist_hardware_buffer_id = USC_HARDWARE_ID;
    p->ta_timestamp_start = ts_base;
    p->ta_timestamp_end = ts_base + 8u;
    p->fragment_timestamp_start = ts_base + 16u;
    p->fragment_timestamp_end = ts_base + 24u;
    return 0;
}

static int apply_owned_state(struct agxw_g17_job *j)
{
    return apply_owned_state_slot(j, 0u);
}

static void record_placements(struct agxw_g17_job *j)
{
    const uint32_t tslot =
        j->active_target_slot < j->target_cache_count ? j->active_target_slot : 0u;
    const struct agxw_g17_job_object *tgt = target_slot_obj_c(j, tslot, 0u);
    const struct agxw_g17_job_object *tpc = target_slot_obj_c(j, tslot, 1u);
    const struct agxw_g17_job_object *dfl = target_slot_obj_c(j, tslot, 2u);
    uint64_t *at = j->trace.placements;
    at[AGXW_G17_JOB_AT_USC_DIRECTORY] = j->usc_directory.va;
    at[AGXW_G17_JOB_AT_USC_FREELIST] = j->usc_freelist.va;
    at[AGXW_G17_JOB_AT_USC_BLOCK_FIRST] = j->usc_blocks[0].va;
    at[AGXW_G17_JOB_AT_USC_BLOCK_LAST] = j->usc_blocks[USC_BLOCKS - 1u].va;
    at[AGXW_G17_JOB_AT_PB_BLOCK0] = j->pb_blocks[0].va;
    at[AGXW_G17_JOB_AT_PB_BLOCK1] = j->pb_blocks[1].va;
    at[AGXW_G17_JOB_AT_PB_BLOCK2] = j->pb_blocks[2].va;
    at[AGXW_G17_JOB_AT_PAGE_LIST] = j->page_list.va;
    at[AGXW_G17_JOB_AT_METRICS] = j->metrics.va;
    at[AGXW_G17_JOB_AT_SCENE] = j->scene.va;
    at[AGXW_G17_JOB_AT_DISCARD] = j->discard.va;
    at[AGXW_G17_JOB_AT_TARGET] = tgt->va;
    at[AGXW_G17_JOB_AT_HEAPMETA] = tgt->va + j->heapmeta_offset;
    at[AGXW_G17_JOB_AT_TPC] = tpc->va;
    at[AGXW_G17_JOB_AT_DEFLAKE] = dfl->va;
    at[AGXW_G17_JOB_AT_TA_STATUS] = j->ta_status.va;
    at[AGXW_G17_JOB_AT_FRAGMENT_STATUS] = j->fragment_status.va;
    at[AGXW_G17_JOB_AT_AUXILIARY] = j->auxiliary.va;
    at[AGXW_G17_JOB_AT_COMPUTE] = j->compute.va;
}

static int validate_user_objects(struct agxw_g17_job *j)
{
    const uint32_t nb = job_pb_blocks(j);
    const uint64_t c_start = job_compact_start(j), c_end = job_compact_end(j);
    const uint64_t a_start = job_aux_start(j), a_end = job_aux_end(j);
    const struct agxw_g17_job_object *compact[11] = {
        &j->page_list, &j->metrics, &j->scene, &j->discard, &j->target, &j->tpc, &j->deflake,
        &j->ta_status, &j->fragment_status, &j->auxiliary, &j->compute};
    int status;
    if ((status = validate_object(j, &j->usc_directory, a_start, a_end)) != 0 ||
        (status = validate_object(j, &j->usc_freelist, a_start, a_end)) != 0)
        return status;
    for (uint32_t b = 0; b < USC_BLOCKS; b++)
        if ((status = validate_object(j, &j->usc_blocks[b], a_start, a_end)) != 0)
            return status;
    for (uint32_t b = 0; b < nb; b++)
        if ((status = validate_object(j, &j->pb_blocks[b], c_start, c_end)) != 0)
            return status;
    for (unsigned i = 0; i < 11u; i++)
        if ((status = validate_object(j, compact[i], c_start, c_end)) != 0)
            return status;
    if (j->retired_target_count > AGXW_G17_JOB_RETIRED_TARGETS)
        return fail(j, AGXW_G17_JOB_ERR_MAPPING, j->retired_target_count);
    for (uint32_t i = 0; i < j->retired_target_count; i++)
        if ((status = validate_object(j, &j->retired_targets[i], c_start, c_end)) != 0)
            return status;
    if (j->target_cache_count > AGXW_G17_JOB_TARGET_CACHE_SLOTS)
        return fail(j, AGXW_G17_JOB_ERR_MAPPING, j->target_cache_count);
    for (uint32_t s = 1u; s < j->target_cache_count; s++)
    {
        if ((status = validate_object(j, &j->target_cache_extra[s - 1u].target, c_start,
                                      c_end)) != 0 ||
            (status = validate_object(j, &j->target_cache_extra[s - 1u].tpc, c_start,
                                      c_end)) != 0 ||
            (status = validate_object(j, &j->target_cache_extra[s - 1u].deflake, c_start,
                                      c_end)) != 0)
            return status;
    }
    return 0;
}

/* ---- Kernel-side job graph (graphics_job.rs) ----------------------------------------------- */

static int encode_descriptors_slot(struct agxw_g17_job *j, uint32_t slot, uint8_t *out)
{
    struct agxw_g17_descriptor_objects objects = {JOB_HIGH + slot_scheduler_off(slot),
                                                  JOB_HIGH + PM,
                                                  JOB_HIGH + slot_scene_off(slot),
                                                  JOB_HIGH + SCENE_ZERO};
    struct agxw_g17_descriptor_metadata metadata = {j->context, 0, 0, PB_HARDWARE_ID, 1};
    struct agxw_g17_usc_state ta_usc = {JOB_HIGH + USC, j->usc_required[0], USC_CAPACITY,
                                        JOB_HIGH + USC_STATISTICS};
    struct agxw_g17_usc_state fragment_usc = ta_usc;
    struct agxw_g17_render_controls ctl = j->controls;
    uint8_t *ta = out + TA, *fragment = out + FRAGMENT;
    int status;

    ctl.g17p_regs = job_is_g17p(j) ? 1u : 0u;
    ctl.num_clusters = job_num_clusters(j);
    if ((status = agxw_g17_build_ta_descriptor_base(&j->parameters, &ctl, &objects,
                                                    &metadata, slot_desc_low(slot, 0u), ta,
                                                    AGXW_G17_TA_DESCRIPTOR_SIZE)) != 0)
        return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0x7a000000u | (uint32_t)status);
    metadata.submit_sequence = 0;
    if ((status = agxw_g17_build_fragment_descriptor_base(
             &j->parameters, &ctl, &objects, &metadata, slot_desc_low(slot, 1u), fragment,
             AGXW_G17_FRAGMENT_DESCRIPTOR_SIZE)) != 0)
        return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0xf0000000u | (uint32_t)status);
    fragment_usc.required_bytes = j->usc_required[1];
    fragment_usc.statistics = ta_usc.statistics + 0x40u;
    if ((status = agxw_g17_apply_usc_submission_state(ta, FRAGMENT, fragment,
                                                      (size_t)(SCHEDULER - FRAGMENT), &ta_usc,
                                                      &fragment_usc)) != 0)
        return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0x05c00000u | (uint32_t)status);
    /* This first submission owns stamp 1 in each queue and event timestamp 0x100. */
    put32(ta, 0x79c, queue_ids[1]);
    put64(ta, 0x7a0, 0x100u);
    put64(ta, 0x7a8, 1u);
    put8(ta, 0x7b0, 1u);
    put8(ta, 0x7b1, 1u);
    put64(ta, 0x8a6, SIGNALS_HIGH + slot_stamp_a_off(slot, 0u));
    put64(ta, 0x8ae, SIGNALS_HIGH + slot_stamp_b_off(slot, 0u));
    put32(ta, 0x8b6, 0x100u);
    put32(ta, 0x8ba, queue_ids[0]);
    put64(ta, 0x8c6, (UINT64_C(1) << 40) | 1u);
    put64(fragment, 0x2140, SIGNALS_HIGH + slot_stamp_a_off(slot, 1u));
    put64(fragment, 0x2148, SIGNALS_HIGH + slot_stamp_b_off(slot, 1u));
    put32(fragment, 0x2150, 0x100u);
    put32(fragment, 0x2154, queue_ids[1]);
    put32(fragment, 0x215c, 0);
    put64(fragment, 0x2160, (UINT64_C(1) << 40) | 1u);
    /* Fixed 256x256 reference controls observed in the successful 25G76 draw. */
    put8(ta, 0x789, 8u);
    put8(ta, 0x85f, 7u);
    put32(ta, 0x892, 0);
    put8(ta, 0x932, 0);
    /* +0x1fb0 encodes tile-buffer bytes-per-sample: 8 for small passes
     * (preserving the reference 256x256 descriptor bytes), and sample_size_B
     * whenever sample_size_B > 8 (covering 32x32, 32x16, and 16x16 utiles for
     * both single-sample MRT/HDR up to 64 KiB/tile and 2x/4x MSAA). Fall back
     * to tib_blocks * 2 if sample_size was not recorded. */
    {
        uint32_t tib_bps = 8u;
        if (j->sample_size > 8u) {
            tib_bps = j->sample_size;
        } else if ((j->parameters.utile_config & 3u) == 0u &&
                   j->parameters.tib_blocks > 4u &&
                   j->parameters.tib_blocks <= AGXW_G17_JOB_TIB_BLOCKS_MAX) {
            tib_bps = (uint32_t)(j->parameters.tib_blocks << 1);
        }
        put32(fragment, 0x1fb0, tib_bps);
    }
    put8(fragment, 0x21cc, 0);
    put8(fragment, 0x222d, 0);
    return 0;
}

static int encode_descriptors(struct agxw_g17_job *j, uint8_t *out)
{
    return encode_descriptors_slot(j, 0u, out);
}

/* Item 89: before a generation's TA record goes out, the descriptors make
 * the firmware stamp generation x 0x100 into this job's STAMPS_A/B slots for
 * queues 10 and 11 (what completion reads, item 73) and time TA (+0x00/+0x08)
 * and Fragment (+0x10/+0x18) into this generation's TIMESTAMPS slot, whatever
 * the client's command held. */
static int owned_stamps(struct agxw_g17_job *j, uint32_t generation)
{
    const uint32_t slot = pipeline_slot(j, generation);
    const uint8_t *d = slot_desc_cpu(j, slot);
    const uint32_t stamp = generation * 0x100u;
    const uint64_t ts_base = JOB_HIGH + slot_timestamps_off(slot);
    if (d == NULL)
        return fail(j, AGXW_G17_JOB_ERR_STATE, slot);
    for (unsigned s = 0; s < 2u; s++)
    {
        const size_t at = s ? FRAGMENT + 0x2140u : TA + 0x8a6u;
        const size_t times = s ? FRAGMENT + 0x2198u : TA + 0x8feu;
        const uint64_t want_ts = ts_base + (uint64_t)s * 16u;
        if (get64(d, at) != SIGNALS_HIGH + slot_stamp_a_off(slot, s) ||
            get64(d, at + 8u) != SIGNALS_HIGH + slot_stamp_b_off(slot, s) ||
            get32(d, at + 0x10u) != stamp || get32(d, at + 0x14u) != queue_ids[s] ||
            get64(d, times) != want_ts || get64(d, times + 8u) != want_ts + 8u)
            return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0x89000000u | (s << 16) | (generation & 0xffffu));
    }
    return 0;
}

/* Count a submission on the job's allocators, before any record names it: a
 * render uses the shader pool once per stage (TA, fragment) and the parameter
 * buffer once, a compute dispatch the shader pool once. The firmware counts
 * finished stages at USC owner +0x54, so a stage still to come must already be
 * counted: a pool whose two counts are equal has nothing outstanding. */
static void count_submission(struct agxw_g17_job *j, int render)
{
    uint8_t *g = j->graph.cpu;
    put64(g, USC_INNER, get64(g, USC_INNER) + (render ? 2u : 1u));
    if (render)
        put32(g, PM_COUNTER, get32(g, PM_COUNTER) + 1u);
    barrier(j);
}

/* graphics_usc.rs encode_initial_owner(HIGH + USC_INNER, ..): the owner of an
 * all-free pool with nothing submitted (the open and the hand-off scrub). */
#define USC_OWNER_BYTES 0x70u
static void encode_usc_owner(struct agxw_g17_job *j, uint8_t *g)
{
    uint8_t *o = g + USC;
    /* +0x5c is the compute-only UMA pool flag (G18 +0x98 = !render; G17P
     * graphics leaves +0x5c = 0). Leaving +0x5c = 1 on the graphics/shared
     * pool sets firmware UMA_POOL_TABLE[1]+0xe0 = 1, causing TA TVB-OOM pause
     * (0x0bc2c -> 0x1ea80) to reason-4 pause every queue on the pool including
     * 3D queue 11, deadlocking partial render forever after 0x58 release. */
    static const uint32_t words[10][2] = {{0, 1},        {8, USC_HARDWARE_ID},
                                          {0x10, 2},     {0x1c, DIRECTORY_ENTRIES},
                                          {0x24, UNIT_COUNT}, {0x2c, UNIT_COUNT},
                                          {0x40, 4},     {0x48, USC_BLOCKS * 8u},
                                          {0x5c, 0},     {0x60, 2}};
    put64(g, USC_INNER, 0u);
    memset(o, 0, USC_OWNER_BYTES);
    for (unsigned i = 0; i < 10u; i++)
        put32(o, words[i][0], words[i][1]);
    put64(o, 0x14, j->usc_directory.va);
    put64(o, 0x30, j->usc_freelist.va);
    put64(o, 0x4c, JOB_HIGH + USC_INNER);
}

static void encode_scene_record(const struct agxw_g17_job *j, uint32_t slot, uint8_t *dst)
{
    const uint64_t off = (uint64_t)(slot + 1u) * 0x40u;
    memset(dst, 0, SCENE_STRIDE);
    put64(dst, 0x00u, j->metrics.va + off);
    put64(dst, 0x08u, METRICS_HIGH + off);
    put64(dst, 0x28u, j->scene.va - DRIVER_BASE + off);
    put64(dst, 0x40u, JOB_HIGH + PM_SHARED + 0x40u);
    put64(dst, 0x4cu, 1u);
}

/* Every record the open writes into a zeroed graph for the two allocators:
 * the PB manager (state, control with its host reset request at +0x60,
 * counter, block table; g17/fw/buffer.rs State/Control) with scenes 1..K, and
 * the USC owner (pool state). The open and the hand-off scrub (item 92). */
static int encode_allocator_records(struct agxw_g17_job *j, uint8_t *g)
{
    const uint32_t nb = job_pb_blocks(j);
    const uint32_t pages = job_pb_pages(j);
    int status;
    for (uint32_t b = 0; b < nb; b++)
    {
        uint32_t base;
        if ((status = block_base(j, j->pb_blocks[b].va, &base)) != 0)
            return status;
    }
    for (uint32_t b = 0; b < nb; b++)
    {
        uint32_t base;
        (void)block_base(j, j->pb_blocks[b].va, &base);
        put32(g, PM_BLOCKS + b * 8u, base);
    }
    put32(g, PM_SHARED, nb);
    put32(g, PM_SHARED + 4u, nb);
    put32(g, PM_SHARED + 0x60u, 1u);
    put32(g, PM_COUNTER, 0u);
    put32(g, PM + 0xcu, PB_HARDWARE_ID);
    put32(g, PM + 0x30u, (uint32_t)PB_PAGE_LIST_BYTES);
    put32(g, PM + 0x34u, pages);
    put32(g, PM + 0x38u, 1650u);
    put32(g, PM + 0x3cu, nb);
    put32(g, PM + 0x54u, pages - 1u);
    put32(g, PM + 0x58u, (uint32_t)PB_BLOCK_BYTES);
    put32(g, PM + 0x7cu, 1650u * 16u);
    put32(g, PM + 0x80u, 550u * 16u);
    put64(g, PM + 0x20u, PAGE_LIST_HIGH);
    put64(g, PM + 0x28u, j->page_list.va);
    put64(g, PM + 0x44u, JOB_HIGH + PM_BLOCKS);
    put64(g, PM + 0x4cu, JOB_HIGH + PM_SHARED);
    put64(g, PM + 0x64u, JOB_HIGH + PM_COUNTER);
    put64(g, PM + 0x84u, j->discard.va - DRIVER_BASE);
    /* This job owns scenes 1..K (64-byte M5 metrics/scene spacing). */
    for (uint32_t slot = 0; slot < AGXW_G17_JOB_MAX_INFLIGHT; slot++)
        encode_scene_record(j, slot, g + slot_scene_off(slot));
    if (!j->common_ready)
        encode_usc_owner(j, g);
    return 0;
}

static int build_job_graph(struct agxw_g17_job *j)
{
    struct agxw_kernel_uat_mapper *kernel = &j->boot->mapper;
    uint8_t *g;
    int status;

    if ((!j->common_ready &&
         (status = allocate(j, AGXW_G17_JOB_MEM_KERNEL, JOB_BYTES, &j->graph)) != 0) ||
        (status = allocate(j, AGXW_G17_JOB_MEM_KERNEL, SIGNALS_BYTES, &j->signals)) != 0 ||
        (status = allocate(j, AGXW_G17_JOB_MEM_KERNEL, DESC_RING_BYTES, &j->desc_ring)) != 0)
        return status;
    j->trace.kernel_physical[AGXW_G17_JOB_K_GRAPH] = j->graph.physical;
    j->trace.kernel_physical[AGXW_G17_JOB_K_SIGNALS] = j->signals.physical;
    if ((!j->common_ready &&
         (status = map_kernel(j, JOB_HIGH, &j->graph, &prot_fw_shared_rw)) != 0) ||
        (status = map_kernel(j, SIGNALS_HIGH, &j->signals, &prot_fw_shared_rw)) != 0 ||
        (status = map_kernel(j, DESC_RING_HIGH, &j->desc_ring, &prot_fw_shared_rw)) != 0)
        return status;
    /* Host-owned submitted total; firmware never decrements it. */
    put32(j->signals.cpu, SUBMITTED, 2u);
    if ((!j->common_ready &&
         (status = map_kernel(j, JOB_LOW, &j->graph, &prot_lower_rw)) != 0) ||
        (status = same_backing(j, kernel, JOB_HIGH, kernel, JOB_LOW, JOB_BYTES)) != 0 ||
        (status = map_kernel(j, DESC_RING_LOW, &j->desc_ring, &prot_lower_rw)) != 0 ||
        (status = same_backing(j, kernel, DESC_RING_HIGH, kernel, DESC_RING_LOW, DESC_RING_BYTES)) != 0)
        return status;
    /* PB firmware aliases share the user backing. */
    if ((status = map_kernel(j, PAGE_LIST_HIGH, &j->page_list.memory, &prot_fw_shared_rw)) != 0 ||
        (status = same_backing(j, kernel, PAGE_LIST_HIGH, j->vm, j->page_list.va,
                               PB_PAGE_LIST_BYTES)) != 0 ||
        (status = map_kernel(j, METRICS_HIGH, &j->metrics.memory, &prot_fw_shared_rw)) != 0 ||
        (status = same_backing(j, kernel, METRICS_HIGH, j->vm, j->metrics.va,
                               0x4000u)) != 0)
        return status;

    g = j->graph.cpu;
    put64(g, SCHEDULER, SIGNALS_HIGH + SUBMITTED);
    put32(g, SCHEDULER + 0x10u, 0x50u);
    if ((status = encode_allocator_records(j, g)) != 0 || (status = encode_descriptors(j, g)) != 0)
        return status;
    /* Item 52: generation N restores exactly these bytes. */
    memcpy(j->descriptor_template, g, SCHEDULER);
    j->template_slot = 0u;
    memcpy(j->scene_template, g + SCENES + 0x80u, sizeof(j->scene_template));
    return 0;
}

/* ---- Queues (graphics_queues.rs) -------------------------------------------------------------- */

static uint64_t queue_address(uint32_t stage)
{
    return QUEUE_HIGH + (uint64_t)queue_ids[stage] * 0xc0u;
}

static int prepare_entry(struct agxw_g17_job *j, uint32_t stage, uint32_t generation,
                         int pipelined, int early_tiling, struct agxw_g17_sksm_prepared *prepared)
{
    struct agxw_g17_sksm_queue queue = {queue_ids[stage], 2, generation, 0,
                                        generation != 1u, generation - 1u};
    struct agxw_g17_sksm_dependency barriers[2];
    uint32_t barrier_count = 0u;
    struct agxw_g17_sksm_operands o;
    const uint32_t slot = pipeline_slot(j, generation);
    uint64_t low = slot_desc_low(slot, stage);
    int status;

    memset(&o, 0, sizeof(o));
    memset(barriers, 0, sizeof(barriers));
    if (generation == 0u || generation > GENERATION_MAX)
        return fail(j, AGXW_G17_JOB_ERR_ARGUMENT, generation);
    if (stage != 0u)
    {
        barriers[0].queue_id = queue_ids[0];
        barriers[0].stamp = generation;
        barriers[0].kind = 1u;
        barrier_count = 1u;
    }
    else if (pipelined && generation > 1u)
    {
        uint32_t frag_dep_gen = inflight_latest_gen(j, AGXW_G17_JOB_PHASE_DRAW);
        const uint32_t comp_dep_gen = inflight_latest_gen(j, AGXW_G17_JOB_PHASE_COMPUTE);
        if (early_tiling && frag_dep_gen != 0u)
        {
            /* Early Tiling on G17G: vertex stage has no dependency on prior
             * renders (either FRAGMENT_BARRIERS or vdm_barrier == NONE),
             * ta_status (Q10) / fragment_status+aux_fb (Q11) / per-slot
             * scene+metrics+descriptors+stamps are isolated, and Q10/Q11
             * implicit predecessors keep TA(N) after TA(N-1) and Frag(N) after
             * Frag(N-1). Only serialize TA(N) behind the newest in-flight Frag
             * using the same target_cache slot (tilemap/TPC/deflake); disjoint
             * target slots overlap TA(N) with Frag(N-1). */
            frag_dep_gen = 0u;
            for (uint32_t i = 0u; i < j->inflight_count; i++)
            {
                const struct agxw_g17_job_inflight_entry *ie =
                    &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
                if (ie->phase == AGXW_G17_JOB_PHASE_DRAW &&
                    ie->target_slot == j->active_target_slot &&
                    ie->generation > frag_dep_gen)
                    frag_dep_gen = ie->generation;
            }
            if (frag_dep_gen == 0u)
                j->early_tiling_no_barrier++;
            else
            {
                j->early_tiling_slot_barrier++;
                if (j->active_target_slot < 64u)
                    j->target_cache_collision_mask |= (UINT64_C(1) << j->active_target_slot);
            }
        }
        if (frag_dep_gen != 0u)
        {
            barriers[barrier_count].queue_id = queue_ids[1];
            barriers[barrier_count].stamp = frag_dep_gen;
            barriers[barrier_count].kind = 1u;
            barrier_count++;
        }
        if (comp_dep_gen != 0u)
        {
            barriers[barrier_count].queue_id = (uint8_t)AGXW_G17_COMPUTE_QUEUE_ID;
            barriers[barrier_count].stamp = comp_dep_gen;
            barriers[barrier_count].kind = 1u;
            barrier_count++;
        }
    }
    o.barriers = barrier_count != 0u ? barriers : NULL;
    o.barrier_count = barrier_count;
    o.first_predecessor = 0;
    o.implicit_dependency_type = 1;
    o.payload[0] = slot_desc_high(slot, stage);
    o.payload[1] = queue_address(stage);
    o.qos_byte_32 = 3;
    o.qos_class_40 = stage ? 24u : 12u;
    o.qos_word_48 = 0xffffu;
    o.rce_kind = 0;
    if (stage == 0u)
    {
        o.rce[0].address = low + 0x60u;
        o.rce[0].tag = job_is_g17p(j) ? 73u : 79u;
    }
    else
    {
        static const uint32_t rce_m5[4][2] = {{0xa0, 87}, {0x7c0, 18}, {0xee0, 25}, {0x1600, 12}};
        static const uint32_t rce_g17p[4][2] = {{0xa0, 87}, {0x7c0, 16}, {0xee0, 23}, {0x1600, 10}};
        const uint32_t (*rce)[2] = job_is_g17p(j) ? rce_g17p : rce_m5;
        for (unsigned i = 0; i < 4u; i++)
        {
            o.rce[i].address = low + rce[i][0];
            o.rce[i].tag = (uint8_t)rce[i][1];
        }
    }
    o.auxiliary = UINT64_C(0x3fffffffffffff);
    if ((status = agxw_g17_prepare_sksm_entry(&queue, &o, prepared)) != 0)
        return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0x5c500000u | (stage << 8) | (uint32_t)status);
    return 0;
}

static int build_queues(struct agxw_g17_job *j)
{
    struct agxw_kernel_uat_mapper *kernel = &j->boot->mapper;
    uint8_t *q;
    int status;

    if ((status = allocate(j, AGXW_G17_JOB_MEM_KERNEL, QUEUE_BYTES, &j->queues)) != 0 ||
        (status = allocate(j, AGXW_G17_JOB_MEM_KERNEL, JOB_LIST_BYTES, &j->job_list)) != 0)
        return status;
    j->trace.kernel_physical[AGXW_G17_JOB_K_QUEUES] = j->queues.physical;
    j->trace.kernel_physical[AGXW_G17_JOB_K_JOB_LIST] = j->job_list.physical;
    if ((status = map_kernel(j, QUEUE_HIGH, &j->queues, &prot_fw_shared_rw)) != 0 ||
        (status = map_kernel(j, JOB_LIST, &j->job_list, &prot_fw_shared_rw)) != 0)
        return status;
    put64(j->job_list.cpu, 8, JOB_LIST);
    q = j->queues.cpu;
    for (uint32_t s = 0; s < 2u; s++)
    {
        uint64_t high = ENTRY_HIGH + (uint64_t)s * ENTRY_BYTES, low = ENTRY_LOW + (uint64_t)s * ENTRY_BYTES;
        uint64_t descriptor = JOB_HIGH + (s ? FRAGMENT : TA), zero = 0;
        struct agxw_g17_sksm_prepared prepared;
        struct agxw_g17_channel_config c;
        /* +0x82 (manager_id) registers the linked 3D partner queue (queue 11)
         * in firmware's PB slot table (PB_TABLE[slot]+0x28). */
        struct agxw_g17_parameter_buffer_event pb = {JOB_HIGH + PM, 1, PB_HARDWARE_ID, queue_ids[1]};
        struct agxw_g17_channel_state_reset_values reset = {
            QUEUE_HIGH + pointers_at[s], QUEUE_HIGH + items_at[s], JOB_LIST, 0, QUEUE_HIGH + CONTROL};
        uint8_t install[AGXW_G17_CHANNEL_CONFIG_BYTES], config[AGXW_G17_CHANNEL_CONFIG_BYTES];
        uint8_t kick[AGXW_G17_SKSM_ADD_KICKS_BYTES], state[AGXW_G17_CHANNEL_STATE_RESET_SIZE];
        uint32_t queue = queue_ids[s] * 0xc0u;
        uint64_t items[4];

        if ((status = allocate(j, AGXW_G17_JOB_MEM_KERNEL, ENTRY_BYTES, &j->entries[s])) != 0)
            return status;
        j->trace.kernel_physical[AGXW_G17_JOB_K_ENTRIES_TA + s] = j->entries[s].physical;
        if ((status = map_kernel(j, high, &j->entries[s], &prot_fw_shared_rw)) != 0 ||
            (status = map_kernel(j, low, &j->entries[s], &prot_lower_rw)) != 0 ||
            (status = same_backing(j, kernel, high, kernel, low, ENTRY_BYTES)) != 0)
            return status;
        if ((status = prepare_entry(j, s, 1, 0, 0, &prepared)) != 0)
            return status;
        if (prepared.offset > ENTRY_BYTES - AGXW_G17_SKSM_ENTRY_BYTES ||
            !all_zero(j->entries[s].cpu + prepared.offset, AGXW_G17_SKSM_ENTRY_BYTES))
            return fail(j, AGXW_G17_JOB_ERR_BUSY, prepared.offset);
        memcpy(j->entries[s].cpu + prepared.offset, prepared.bytes, AGXW_G17_SKSM_ENTRY_BYTES);

        memset(&c, 0, sizeof(c));
        c.ring_low = low;
        c.ring_high = high;
        c.queue_id = queue_ids[s];
        c.priority = 2;
        c.install_queue = 1;
        c.gpu_context = (uint8_t)j->context;
        c.has_event = 0;
        c.channel_control = QUEUE_HIGH + CONTROL;
        c.update_scheduler = 1;
        c.scheduler_index = 0;
        c.channel_stamp_index = s;
        c.update_context = 0;
        c.owner_context = 0;
        c.extended_command = 0;
        if ((status = agxw_g17_encode_channel_config_for(&c, s, 2, NULL, NULL, install)) != 0)
            return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0xc0f00000u | (s << 8) | (uint32_t)status);
        c.install_queue = 0;
        c.has_event = 1;
        c.event.address = JOB_HIGH + USC;
        c.event.timestamp = 1;
        c.event.index = USC_HARDWARE_ID;
        c.update_scheduler = 0;
        c.update_context = 1;
        c.owner_context = 1;
        if ((status = agxw_g17_encode_channel_config_for(&c, s, 2, &zero, s == 0u ? &pb : NULL,
                                                         config)) != 0)
            return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0xc0f10000u | (s << 8) | (uint32_t)status);
        if ((status = agxw_g17_encode_sksm_add_kicks_for(
                 s ? AGXW_G17_DATA_MASTER_FRAGMENT : AGXW_G17_DATA_MASTER_TILING, queue_ids[s], 2, 1,
                 1, kick)) != 0)
            return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0x1c000000u | (s << 8) | (uint32_t)status);
        agxw_g17_encode_channel_state_reset(&reset, state);

        memcpy(q + queue, state, sizeof(state));
        put32(q, queue + 0x28u, 2u);
        put32(q, queue + 0x2cu, 2u);
        put32(q, queue + 0x40u, 2u);
        put8(q, queue + 0x36u, 0xffu);
        put8(q, queue + 0x37u, 0xffu);
        put32(q, pointers_at[s] + 0x50u, UINT32_MAX);
        put32(q, pointers_at[s] + 0x60u, AGXW_G17_GRAPHICS_POINTER_COUNT);
        memcpy(q + config_at[s], install, sizeof(install));
        memcpy(q + config_at[s] + 0x100u, config, sizeof(config));
        memcpy(q + config_at[s] + 0x200u, kick, sizeof(kick));
        items[0] = QUEUE_HIGH + config_at[s];
        items[1] = descriptor;
        items[2] = QUEUE_HIGH + config_at[s] + 0x100u;
        items[3] = QUEUE_HIGH + config_at[s] + 0x200u;
        for (unsigned i = 0; i < 4u; i++)
            put64(q, items_at[s] + i * 8u, items[i]);
        /* Publish only installation: the draw stays beyond the producer. */
        put32(q, pointers_at[s] + 0x40u, 1u);
    }
    put8(q, CONTROL, 0xffu);
    put8(q, CONTROL + 1u, 0xffu);
    put8(q, CONTROL + 5u, 1u);
    put8(q, CONTROL + 0x26u, 2u);
    put8(q, CONTROL + 0x33u, 0xffu);
    return 0;
}

/* resources.rs attach_graphics / graphics_usc.rs descriptor: the PB and UMA
 * descriptors as a first open makes them, with both pools' ring state at its
 * start (the PB counters in words 2/3 zero, g17/fw/buffer.rs
 * reload_descriptor; the UMA ring empty-to-full over the directory's units).
 * Item 92: the firmware advances these counters in the slots; a rebuilt list
 * needs them rewritten with it. */
static int encode_slots(struct agxw_g17_job *j, uint32_t pb[4], uint64_t umad[4])
{
    if (agxw_g17_initial_parameter_buffer_descriptor(j->page_list.va, job_pb_pages(j), pb) != 0)
        return fail(j, AGXW_G17_JOB_ERR_ENCODE, j->page_list.va);
    umad[0] = j->usc_directory.va >> 7;
    umad[1] = (uint64_t)UNIT_COUNT << 32;
    umad[2] = ((uint64_t)DIRECTORY_ENTRIES << 32) | UNIT_COUNT;
    umad[3] = 0;
    return 0;
}

/* PB slot 0 and/or UMA slot 1 (NULL leaves that slot as it is). */
static void write_slots(struct agxw_g17_job *j, const uint32_t *pb, const uint64_t *umad)
{
    uint8_t *pbt = cluster(j, AGXW_G17_PB_DESCRIPTOR), *uma = cluster(j, AGXW_G17_UMA_DESCRIPTOR);
    for (unsigned i = 0; pb != NULL && i < 4u; i++)
    {
        put32(pbt, PB_HARDWARE_ID * 16u + i * 4u, pb[i]);
        j->trace.pb_descriptor[i] = pb[i];
    }
    for (unsigned i = 0; umad != NULL && i < 4u; i++)
    {
        put64(uma, USC_HARDWARE_ID * 32u + i * 8u, umad[i]);
        j->trace.uma_descriptor[i] = umad[i];
    }
}

/* resources.rs attach_graphics: PB slot 0, UMA slot 1. */
static int attach(struct agxw_g17_job *j)
{
    uint8_t *pbt = cluster(j, AGXW_G17_PB_DESCRIPTOR), *uma = cluster(j, AGXW_G17_UMA_DESCRIPTOR);
    uint32_t pb[4];
    uint64_t umad[4];
    int status;
    if ((status = encode_slots(j, pb, umad)) != 0)
        return status;
    if (!all_zero(pbt + PB_HARDWARE_ID * 16u, 16) ||
        (!j->common_ready && !all_zero(uma + USC_HARDWARE_ID * 32u, 32)))
        return fail(j, AGXW_G17_JOB_ERR_BUSY, 0xde5c);
    write_slots(j, pb, j->common_ready ? NULL : umad);
    /* Lower aliases changed: invalidate every context naming the lower root
     * (0 and 1). The platform TLBI is vmalle1os, which covers both. */
    agxw_g17_boot_invalidate(j->boot);
    barrier(j);
    return 0;
}

/* ---- Shared-memory protocol (resources.rs, graphics_queues.rs) -------------------------------- */

static void read_outer(struct agxw_g17_job *j, uint32_t outer[3])
{
    const uint8_t *p = cluster(j, AGXW_G17_PRIVATE_CLUSTER);
    for (unsigned i = 0; i < 3u; i++)
        outer[i] = get32(p, OUTER_STATE + i * OUTER_SPACING);
}
static void read_inner(struct agxw_g17_job *j, uint32_t inner[6])
{
    static const uint32_t at[3] = {0, 0x30, 0x40};
    if (j->queues.cpu == NULL) { memset(inner, 0, 6u * sizeof(*inner)); return; }
    for (unsigned s = 0; s < 2u; s++)
        for (unsigned i = 0; i < 3u; i++)
            inner[s * 3u + i] = get32(j->queues.cpu, pointers_at[s] + at[i]);
}
static void read_progress_slot(struct agxw_g17_job *j, uint32_t slot, uint32_t progress[5])
{
    if (j->signals.cpu == NULL) { memset(progress, 0, 5u * sizeof(*progress)); return; }
    progress[0] = get32(j->signals.cpu, SUBMITTED);
    progress[1] = get32(j->signals.cpu, slot_stamp_a_off(slot, 0u));
    progress[2] = get32(j->signals.cpu, slot_stamp_b_off(slot, 0u));
    progress[3] = get32(j->signals.cpu, slot_stamp_a_off(slot, 1u));
    progress[4] = get32(j->signals.cpu, slot_stamp_b_off(slot, 1u));
}
/* FirmwareDataView::queue_registration through the read-only view. */
static void read_registration(struct agxw_g17_job *j, uint64_t slots[2][5], uint64_t pointers[2],
                              uint64_t control[2])
{
    if (common26(j))
    {
        /* 26B123: the registration installed() expects, once the firmware wrote
         * queues 10/11's control words; nothing before (struct agxw_g17_job_c26). */
        memset(slots, 0, 2u * 5u * sizeof(slots[0][0]));
        pointers[0] = pointers[1] = 0u;
        if (j->queues.cpu == NULL) { control[0] = control[1] = 0; return; }
        control[0] = get32(j->queues.cpu, CONTROL);
        control[1] = get64(j->queues.cpu, CONTROL + 0x12u);
        if ((control[0] & 0xffu) != 0xffu && ((control[0] >> 8) & 0xffu) != 0xffu &&
            ((control[0] >> 16) & 0xffu) == 4u &&
            control[1] == ((UINT64_C(1) << queue_ids[0]) | (UINT64_C(1) << queue_ids[1])))
        {
            j->c26.flags |= AGXW_G17_JOB_C26_RENDER_WITNESS | AGXW_G17_JOB_C26_SYNTH_RENDER;
            c26_scan(j, queue_ids[0], ENTRY_HIGH, ENTRY_LOW, QUEUE_HIGH + CONTROL);
            for (unsigned s = 0; s < 2u; s++)
            {
                slots[s][0] = 1u;
                slots[s][1] = ENTRY_HIGH + s * ENTRY_BYTES;
                slots[s][2] = ENTRY_LOW + s * ENTRY_BYTES;
                slots[s][3] = UINT64_C(4) << 32;
                slots[s][4] = s;
                pointers[s] = QUEUE_HIGH + CONTROL;
            }
        }
        return;
    }
    for (unsigned s = 0; s < 2u; s++)
    {
        for (unsigned i = 0; i < 5u; i++)
            slots[s][i] = get64(j->gfx_data, REGISTRATION + queue_ids[s] * 0x28u + i * 8u);
        pointers[s] = get64(j->gfx_data, SCHEDULER_POINTERS + queue_ids[s] * 8u);
    }
    if (j->queues.cpu == NULL) { control[0] = control[1] = 0; return; }
    control[0] = get32(j->queues.cpu, CONTROL);
    control[1] = get64(j->queues.cpu, CONTROL + 0x12u);
}

static void snapshot(struct agxw_g17_job *j, unsigned index)
{
    struct agxw_g17_job_trace *t = &j->trace;
    const uint32_t snap_gen =
        j->inflight_generation != 0u ? j->inflight_generation : j->generation;
    read_outer(j, t->outer[index]);
    read_inner(j, t->inner[index]);
    read_progress_slot(j, pipeline_slot(j, snap_gen), t->progress[index]);
    read_registration(j, t->registration[index], t->scheduler_pointer[index], t->control[index]);
    barrier(j);
}

static int control_installed(const struct agxw_g17_job *j)
{
    uint64_t control[2];
    if (j->queues.cpu == NULL)
        return 0;
    control[0] = get32(j->queues.cpu, CONTROL);
    control[1] = get64(j->queues.cpu, CONTROL + 0x12u);
    return (control[0] & 0xffu) != 0xffu && ((control[0] >> 8) & 0xffu) != 0xffu &&
           ((control[0] >> 16) & 0xffu) == 4u &&
           control[1] == ((UINT64_C(1) << queue_ids[0]) | (UINT64_C(1) << queue_ids[1]));
}

static int installed(struct agxw_g17_job *j)
{
    uint64_t slots[2][5], pointers[2], control[2];
    read_registration(j, slots, pointers, control);
    barrier(j);
    for (unsigned s = 0; s < 2u; s++)
    {
        /* GFX copies tag-15 +0x22 to slot +0x20: the stage, not the channel. */
        if ((slots[s][0] & 1u) == 0u || slots[s][1] != ENTRY_HIGH + s * ENTRY_BYTES ||
            slots[s][2] != ENTRY_LOW + s * ENTRY_BYTES || slots[s][3] != (UINT64_C(4) << 32) ||
            (uint32_t)slots[s][4] != s || pointers[s] != QUEUE_HIGH + CONTROL)
            return 0;
    }
    return (control[0] & 0xffu) != 0xffu && ((control[0] >> 8) & 0xffu) != 0xffu &&
           ((control[0] >> 16) & 0xffu) == 4u &&
           control[1] == ((UINT64_C(1) << queue_ids[0]) | (UINT64_C(1) << queue_ids[1]));
}

/* Steady-state retirement check: once install(j) confirmed queues 10/11 are
 * registered in GFX firmware DATA (immutable for the life of the boot), skip
 * the 12 uncached PAGE_NOCACHE gfx_data reads + barrier and validate only the
 * WC queue control words. Full installed(j) stays in install/publish/fault. */
static int installed_fast(struct agxw_g17_job *j)
{
    if (j->queues_installed && !j->faulted)
        return control_installed(j);
    return installed(j);
}

static int same3(const uint32_t a[3], uint32_t v)
{
    return a[0] == v && a[1] == v && a[2] == v;
}
static int inner_are(const uint32_t inner[6], const uint32_t stage[3])
{
    for (unsigned i = 0; i < 6u; i++)
        if (inner[i] != stage[i % 3u])
            return 0;
    return 1;
}
static uint64_t pack(const uint32_t outer[3], const uint32_t inner[6])
{
    return ((uint64_t)(outer[0] & 0xffu) << 56) | ((uint64_t)(outer[1] & 0xffu) << 48) |
           ((uint64_t)(outer[2] & 0xffu) << 40) | ((uint64_t)(inner[0] & 0xfu) << 36) |
           ((uint64_t)(inner[1] & 0xfu) << 32) | ((uint64_t)(inner[2] & 0xfu) << 28) |
           ((uint64_t)(inner[3] & 0xfu) << 24) | ((uint64_t)(inner[4] & 0xfu) << 20) |
           ((uint64_t)(inner[5] & 0xfu) << 16);
}

/* publish_graphics_records: CL_2 records for queues first..first+count-1 at
 * outer_index.., fence, producer, fence. Paired = (0, 2); split = (0, 1), (1, 1). */
static int publish_record_range(struct agxw_g17_job *j, uint32_t outer_index, uint16_t inner_head,
                                uint32_t first, uint32_t count)
{
    uint8_t *shared = cluster(j, AGXW_G17_SHARED_CLUSTER), *p = cluster(j, AGXW_G17_PRIVATE_CLUSTER);
    uint32_t outer[3];
    read_outer(j, outer);
    if (outer_index >= OUTER_RECORDS || count == 0u || first + count > 2u)
        return fail(j, AGXW_G17_JOB_ERR_BUSY, ((uint64_t)outer_index << 32) | outer[0]);
    if (j->inflight_count == 0u)
    {
        if (!same3(outer, outer_index))
            return fail(j, AGXW_G17_JOB_ERR_BUSY, ((uint64_t)outer_index << 32) | outer[0]);
    }
    else
    {
        const uint32_t used0 = (outer_index - outer[0]) & (OUTER_RECORDS - 1u);
        const uint32_t used1 = (outer_index - outer[1]) & (OUTER_RECORDS - 1u);
        if (outer[0] >= OUTER_RECORDS || outer[1] >= OUTER_RECORDS ||
            outer[2] != outer_index ||
            used0 + count >= OUTER_RECORDS || used1 + count >= OUTER_RECORDS)
            return fail(j, AGXW_G17_JOB_ERR_BUSY, ((uint64_t)outer_index << 32) | outer[0]);
    }
    for (uint32_t s = first; s < first + count; s++)
    {
        size_t at = outer_ring(j) + ((outer_index + s - first) % OUTER_RECORDS) * OUTER_RECORD;
        for (unsigned i = 0; i < OUTER_RECORD; i++)
            put8(shared, at + i, 0);
        put64(shared, at + 8u, queue_address(s));
        put32(shared, at + 16u, 2u);
        put16(shared, at + 20u, inner_head);
        put8(shared, at + 22u, queue_ids[s]);
        put8(shared, at + 23u, 1u);
    }
    barrier(j);
    put32(p, OUTER_STATE + 2u * OUTER_SPACING, (outer_index + count) % OUTER_RECORDS);
    j->outer_head = (outer_index + count) % OUTER_RECORDS;
    j->trace.outer_head = j->outer_head;
    barrier(j);
    return 0;
}

static int publish_records(struct agxw_g17_job *j, uint32_t outer_index, uint16_t inner_head)
{
    return publish_record_range(j, outer_index, inner_head, 0, 2);
}

/* Item 69: 0 = paired; otherwise the settle after the TA retired, capped. */
static uint32_t split_delay(const struct agxw_g17_job *j)
{
    uint32_t us = j->ops.split_delay_us;
    return us > AGXW_G17_JOB_SPLIT_MAX_US ? AGXW_G17_JOB_SPLIT_MAX_US : us;
}


static int doorbell(struct agxw_g17_job *j)
{
    int status = agxw_g17_boot_send_control(j->boot, AGXW_G17_ROLE_GFX, doorbell_value(j));
    j->trace.doorbells++;
    if (status != 0)
        return fail(j, AGXW_G17_JOB_ERR_FIRMWARE, (uint64_t)(int64_t)status);
    return 0;
}

/* ---- Measured waits (stage B, waits design 2a-2c) ------------------------------------------ */

static uint64_t now(const struct agxw_g17_job *j);

/* Checked only after the call's poll and condition test. 0: keep waiting,
 * 1: the budget passed on the counter, 2: the iteration backstop (100 x the
 * budget's calls at 1 ms; a counter that does not advance). Without a
 * counter (offline models only: agxw_g17_boot_run requires one), one
 * millisecond per call, as compute_expired. */
static int job_wait_expired(const struct agxw_g17_job *j, uint64_t since, uint32_t budget_us,
                            uint64_t calls)
{
    uint64_t t;
    if (j->boot->ops.counter == NULL)
        return calls > budget_us / POLL_US ? 1 : 0;
    t = now(j);
    /* The boot's admitted rate (COUNTER-RATE-FAILURES.md); 0 expires at once. */
    if (t > since && t - since >= (uint64_t)budget_us * j->boot->ticks_per_us)
        return 1;
    return calls > UINT64_C(100) * (budget_us / POLL_US) ? 2 : 0;
}

static uint32_t job_wait_elapsed_us_at(const struct agxw_g17_job *j, uint64_t since, uint64_t t)
{
    uint64_t us;
    if (t <= since || j->boot->ticks_per_us == 0u)
        return 0;
    us = (t - since) / j->boot->ticks_per_us;
    return us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
}

static uint32_t job_wait_elapsed_us(const struct agxw_g17_job *j, uint64_t since)
{
    return job_wait_elapsed_us_at(j, since, now(j));
}

static void job_wait_done_at(struct agxw_g17_job *j, uint32_t w, uint64_t since, uint64_t t)
{
    struct agxw_g17_job_wait_record *r = &j->trace.waits;
    uint32_t us = job_wait_elapsed_us_at(j, since, t);
    if (us > r->max_us[w])
        r->max_us[w] = us;
    if (r->waits[w] != UINT32_MAX)
        r->waits[w]++;
}

static void job_wait_done(struct agxw_g17_job *j, uint32_t w, uint64_t since)
{
    job_wait_done_at(j, w, since, now(j));
}

/* Records the expiry; returns the detail the counted wait gave, or its
 * backstop form when the counter did not advance. */
static uint64_t job_wait_timeout(struct agxw_g17_job *j, uint32_t w, uint64_t since, int why,
                                 uint64_t detail)
{
    struct agxw_g17_job_wait_record *r = &j->trace.waits;
    r->timeout_us[w] = job_wait_elapsed_us(j, since);
    if (r->timeouts[w] != UINT32_MAX)
        r->timeouts[w]++;
    if (why != 2)
        return detail;
    if (r->backstops[w] != UINT32_MAX)
        r->backstops[w]++;
    return AGXW_G17_WAIT_BACKSTOP(AGXW_G17_JOB_WAIT_BACKSTOP_CLASS + w, detail);
}

static int install(struct agxw_g17_job *j)
{
    static const uint32_t before[3] = {0, 0, 1}, after[3] = {1, 1, 1};
    struct agxw_g17_job_trace *t = &j->trace;
    uint32_t outer[3], inner[6];
    const uint32_t start = j->outer_head;
    uint64_t since;
    int status, why;

    enter(j, AGXW_G17_JOB_STAGE_INSTALL);
    snapshot(j, AGXW_G17_JOB_SNAP_BEFORE_INSTALL);
    {
        const uint32_t *pr = t->progress[AGXW_G17_JOB_SNAP_BEFORE_INSTALL];
        const uint64_t(*slot)[5] =
            (const uint64_t(*)[5])t->registration[AGXW_G17_JOB_SNAP_BEFORE_INSTALL];
        const uint64_t *ptr = t->scheduler_pointer[AGXW_G17_JOB_SNAP_BEFORE_INSTALL];
        const uint64_t *ctl = t->control[AGXW_G17_JOB_SNAP_BEFORE_INSTALL];
        if (!same3(t->outer[AGXW_G17_JOB_SNAP_BEFORE_INSTALL], start) ||
            !inner_are(t->inner[AGXW_G17_JOB_SNAP_BEFORE_INSTALL], before) || pr[0] != 2u ||
            pr[1] || pr[2] || pr[3] || pr[4])
            return fail(j, AGXW_G17_JOB_ERR_BUSY,
                        pack(t->outer[AGXW_G17_JOB_SNAP_BEFORE_INSTALL],
                             t->inner[AGXW_G17_JOB_SNAP_BEFORE_INSTALL]) | 1u);
        for (unsigned s = 0; s < 2u; s++)
            for (unsigned i = 0; i < 5u; i++)
                if (slot[s][i] != 0u)
                    return fail(j, AGXW_G17_JOB_ERR_BUSY, ((uint64_t)s << 8) | i | 0x5e00u);
        if (ptr[0] || ptr[1] || ctl[0] != 0xffffu || ctl[1] != 0u)
            return fail(j, AGXW_G17_JOB_ERR_BUSY, ctl[0]);
    }
    count_submission(j, 1); /* generation 1, which publish() puts on these queues */
    if ((status = publish_records(j, start, 1)) != 0 || (status = doorbell(j)) != 0)
        return status;
    enter(j, AGXW_G17_JOB_STAGE_INSTALL_POLL);
    /* 2a: 1.5 s on the counter from the doorbell, 1 ms steps. */
    since = now(j);
    for (uint64_t poll = 0;; poll++)
    {
        t->install_polls = poll < UINT32_MAX ? (uint32_t)poll + 1u : UINT32_MAX;
        if ((status = agxw_g17_boot_poll(j->boot)) != 0)
            return fail(j, AGXW_G17_JOB_ERR_FIRMWARE, (uint64_t)(int64_t)status);
        read_outer(j, outer);
        read_inner(j, inner);
        barrier(j);
        if (poll == 0u)
            snapshot(j, AGXW_G17_JOB_SNAP_FIRST_INSTALL_POLL);
        if (same3(outer, j->outer_head) && inner_are(inner, after) && installed(j))
        {
            snapshot(j, AGXW_G17_JOB_SNAP_INSTALLED);
            j->graphics_ready = 1;
            j->queues_installed = 1;
            job_wait_done(j, AGXW_G17_JOB_WAIT_INSTALL, since);
            return 0;
        }
        if ((why = job_wait_expired(j, since, INSTALL_WAIT_US, poll + 1u)) != 0)
            return fail(j, AGXW_G17_JOB_ERR_TIMEOUT,
                        job_wait_timeout(j, AGXW_G17_JOB_WAIT_INSTALL, since, why, pack(outer, inner)));
        agxw_g17_boot_sleep(j->boot, POLL_US);
    }
}

static void apply_gpc_perf(struct agxw_g17_job *j, struct agxw_g17_job_generation *g,
                           uint32_t generation);
static uint64_t now(const struct agxw_g17_job *j);

static int publish(struct agxw_g17_job *j)
{
    static const uint32_t one[3] = {1, 1, 1};
    struct agxw_g17_job_trace *t = &j->trace;
    const uint32_t *pr = t->progress[AGXW_G17_JOB_SNAP_BEFORE_DRAW];
    uint32_t inner[6];
    int status;

    enter(j, AGXW_G17_JOB_STAGE_PUBLISH);
    /* publish_graphics_job preconditions */
    snapshot(j, AGXW_G17_JOB_SNAP_BEFORE_DRAW);
    if (!same3(t->outer[AGXW_G17_JOB_SNAP_BEFORE_DRAW], j->outer_head) ||
        !inner_are(t->inner[AGXW_G17_JOB_SNAP_BEFORE_DRAW], one) || pr[0] != 2u || pr[1] ||
        pr[2] || pr[3] || pr[4])
        return fail(j, AGXW_G17_JOB_ERR_BUSY,
                    pack(t->outer[AGXW_G17_JOB_SNAP_BEFORE_DRAW],
                         t->inner[AGXW_G17_JOB_SNAP_BEFORE_DRAW]) | 2u);
    if (!installed(j))
        return fail(j, AGXW_G17_JOB_ERR_BUSY, 0x1257u);
    if ((status = owned_stamps(j, 1)) != 0)
        return status;
    j->boot->signalled[0] &= ~((UINT64_C(1) << 10) | (UINT64_C(1) << 11));
    /* M5ExecutionContext::publish: TTBAT[5] under the handoff lock, then TLBI. */
    status = j->external_vm ? 0 /* item 80: the owner published it */
                            : agxw_g17_boot_publish_context(j->boot, j->context, t->ttbat[0],
                                                            t->ttbat[1]);
    if (status != 0)
        return fail(j, status == AGXW_G17_BOOT_ERR_BUSY ? AGXW_G17_JOB_ERR_BUSY
                                                         : AGXW_G17_JOB_ERR_FIRMWARE,
                    (uint64_t)(int64_t)status);
    /* publish_draw: items 1..3 (descriptor, runtime config, kick). */
    read_inner(j, inner);
    if (!inner_are(inner, one) || !installed(j))
        return fail(j, AGXW_G17_JOB_ERR_BUSY, pack(t->outer[AGXW_G17_JOB_SNAP_BEFORE_DRAW], inner));
    if (j->generation_count != 0u)
    {
        apply_gpc_perf(j, &j->generations[0], 1u);
        barrier(j);
    }
    if (split_delay(j) == 0u)
    {
        for (unsigned s = 0; s < 2u; s++)
            put32(j->queues.cpu, pointers_at[s] + 0x40u, agxw_g17_graphics_pointer_head(1));
        if ((status = publish_records(j, j->outer_head, (uint16_t)agxw_g17_graphics_pointer_head(1))) != 0)
            return status;
        if (m5_graph(j))
            (void)agxw_g17_boot_m5_host_port_render(j->boot, queue_ids[1], ENTRY_LOW + ENTRY_BYTES,
                                                    queue_ids[0], ENTRY_LOW, 2u, 0);
        if (j->boot->ops.counter)
            j->postmortem.draw_counter = j->boot->ops.counter(j->boot->ops.context);
        return doorbell(j);
    }
    /* Items 64-68: TA record alone, then the fragment record. */
    t->split_delay_us = split_delay(j);
    put32(j->queues.cpu, pointers_at[0] + 0x40u, agxw_g17_graphics_pointer_head(1));
    if ((status = publish_record_range(j, j->outer_head, (uint16_t)agxw_g17_graphics_pointer_head(1), 0, 1)) != 0)
        return status;
    if (m5_graph(j))
        (void)agxw_g17_boot_m5_host_port_render(j->boot, queue_ids[1], ENTRY_LOW + ENTRY_BYTES,
                                                queue_ids[0], ENTRY_LOW, 2u, 0);
    j->postmortem.draw_counter = t->split_counters[0] = now(j);
    return doorbell(j); /* service publishes the fragment record (item 72) */
}

static void completion_at(struct agxw_g17_job *j, uint32_t generation,
                          struct agxw_g17_graphics_completion *c)
{
    const uint32_t slot = pipeline_slot(j, generation);
    const size_t sched = slot_scheduler_off(slot);
    memset(c, 0, sizeof(*c));
    if (j->signals.cpu == NULL || j->job_list.cpu == NULL || j->graph.cpu == NULL)
        return;
    uint32_t progress[5];
    read_progress_slot(j, slot, progress);
    c->submitted = progress[0];
    c->completed = get32(j->graph.cpu, sched + 0xcu);
    c->linked = get32(j->graph.cpu, sched + 0x94u);
    c->list[0] = get64(j->job_list.cpu, 0);
    c->list[1] = get64(j->job_list.cpu, 8);
    c->stamps[0] = progress[1];
    c->stamps[1] = progress[3];
    c->signalled[0] = j->boot->signalled[0];
    c->signalled[1] = j->boot->signalled[1];
    barrier(j);
}

static void record_completion(struct agxw_g17_job *j)
{
    const uint32_t gen = j->inflight_generation != 0u ? j->inflight_generation : j->generation;
    struct agxw_g17_graphics_completion c;
    completion_at(j, gen, &c);
    j->trace.scheduler[0] = c.completed;
    j->trace.scheduler[1] = c.linked;
    j->trace.job_list[0] = c.list[0];
    j->trace.job_list[1] = c.list[1];
    j->trace.signalled[0] = c.signalled[0];
    j->trace.signalled[1] = c.signalled[1];
}


static int readback(struct agxw_g17_job *j, const struct agxw_g17_job_expect *expect)
{
    struct agxw_g17_triangle_check check;
    enter(j, AGXW_G17_JOB_STAGE_READBACK);
    barrier(j);
    for (uint64_t off = 0; off < AGXW_G17_TRIANGLE_BYTES; off += PAGE)
    {
        uint8_t *cpu = run_cpu(j, AGXW_G17_TRIANGLE_PIXELS + off);
        if (cpu == NULL)
            return fail(j, AGXW_G17_JOB_ERR_STATE, AGXW_G17_TRIANGLE_PIXELS + off);
        for (uint32_t k = 0; k < PAGE; k += 4u)
            memcpy(j->rgba + off + k, &(uint32_t){get32(cpu, k)}, 4);
    }
    enter(j, AGXW_G17_JOB_STAGE_ORACLE);
    agxw_g17_triangle_check(j->rgba, &check);
    j->trace.oracle[0] = check.foreground;
    j->trace.oracle[1] = check.background;
    j->trace.oracle[2] = check.unexpected;
    j->trace.oracle[3] = check.wrong;
    j->trace.oracle_passed = check.passed;
    agxw_g17_sha256(j->rgba, AGXW_G17_TRIANGLE_BYTES, j->trace.output_sha256);
    j->trace.output_matches = memcmp(j->trace.output_sha256, expect->output_sha256, 32) == 0;
    if (!check.passed)
        return fail(j, AGXW_G17_JOB_ERR_ORACLE,
                    ((uint64_t)check.foreground << 32) | check.background);
    if (!j->trace.output_matches)
        return fail(j, AGXW_G17_JOB_ERR_OUTPUT_HASH, 0);
    return 0;
}

static int boot_status_for(const struct agxw_g17_job *j)
{
    switch (j->trace.status)
    {
    case AGXW_G17_JOB_ERR_TIMEOUT:
        return AGXW_G17_BOOT_ERR_TIMEOUT;
    case AGXW_G17_JOB_ERR_BUSY:
        return AGXW_G17_BOOT_ERR_BUSY;
    case AGXW_G17_JOB_ERR_FIRMWARE:
        return (int)(int64_t)j->trace.detail;
    default:
        return AGXW_G17_BOOT_ERR_STATE;
    }
}

/* Bounded copy from a retained object (item 42); zero when absent or short. */
static void copy_object(uint8_t *out, size_t bytes, const struct agxw_g17_job_memory *m,
                        uint64_t offset)
{
    size_t n = 0;
    memset(out, 0, bytes);
    if (m->cpu != NULL && offset < m->bytes)
        n = (size_t)(m->bytes - offset) < bytes ? (size_t)(m->bytes - offset) : bytes;
    for (size_t i = 0; i + 4u <= n; i += 4u)
    {
        uint32_t v = get32(m->cpu + offset, i);
        memcpy(out + i, &v, 4);
    }
}

/* Item 46: a kernel VA read through the kernel mapper, page by page, into the
 * boot-graph buffer that owns the translated page. Returns 0, or the failing
 * page index + 1 (nothing guessed; the rest stays zero). Reads only. */
static int32_t copy_kernel_view(struct agxw_g17_job *j, uint64_t va, uint8_t *out, size_t bytes)
{
    const struct agxw_g17_graph *g = &j->boot->graph;
    memset(out, 0, bytes);
    for (size_t done = 0; done < bytes;)
    {
        uint64_t page_va = (va + done) & ~(uint64_t)(PAGE - 1u), pa = 0, pte = 0;
        size_t in_page = (size_t)((va + done) - page_va);
        size_t n = PAGE - in_page < bytes - done ? PAGE - in_page : bytes - done;
        const uint8_t *cpu = NULL;
        if (agxw_kernel_uat_translate(&j->boot->mapper, page_va, &pa, &pte) != 0)
            return (int32_t)(done / PAGE) + 1;
        for (uint32_t o = 0; o < g->object_count && cpu == NULL; o++)
            for (uint32_t k = 0; g->buffers[o].cpu && g->buffers[o].pages && k < g->buffers[o].page_count; k++)
                if (g->buffers[o].pages[k] == (pa & ~(uint64_t)(PAGE - 1u)))
                {
                    cpu = (const uint8_t *)g->buffers[o].cpu + (size_t)k * PAGE;
                    break;
                }
        if (cpu == NULL)
            return (int32_t)(done / PAGE) + 1;
        for (size_t i = 0; i + 4u <= n; i += 4u)
        {
            uint32_t v = get32(cpu + in_page, i);
            memcpy(out + done + i, &v, 4);
        }
        done += n;
    }
    return 0;
}

static void copy_data_view(const struct agxw_g17_job *j, uint32_t data_offset, uint8_t *out,
                           size_t bytes)
{
    size_t view = (size_t)data_offset - 0x4c000u;
    memset(out, 0, bytes);
    /* The views are 25G76 DATA offsets; 26B123 keeps other data there. */
    if (j->gfx_data == NULL || common26(j) || view + bytes > GFX_DATA_BYTES)
        return;
    for (size_t i = 0; i + 4u <= bytes; i += 4u)
    {
        uint32_t v = get32(j->gfx_data + view, i);
        memcpy(out + i, &v, 4);
    }
}

/* Items 39-42: only after publication, only after the stop request, once,
 * reads only. The retained image goes to j->rgba for the caller to keep. */
static void postmortem(struct agxw_g17_job *j)
{
    struct agxw_g17_job_postmortem *pm = &j->postmortem;
    struct agxw_g17_triangle_check check;
    if (!j->published || pm->taken)
        return;
    pm->magic = AGXW_G17_JOB_POSTMORTEM_MAGIC;
    pm->version = AGXW_G17_JOB_POSTMORTEM_VERSION;
    pm->size = (uint32_t)sizeof(*pm);
    pm->taken = 1;
    barrier(j);
    for (uint64_t off = 0; off < AGXW_G17_TRIANGLE_BYTES; off += PAGE)
    {
        uint8_t *cpu = run_cpu(j, AGXW_G17_TRIANGLE_PIXELS + off);
        for (uint32_t k = 0; k < PAGE; k += 4u)
            memcpy(j->rgba + off + k, &(uint32_t){cpu != NULL ? get32(cpu, k) : 0u}, 4);
    }
    agxw_g17_triangle_check(j->rgba, &check);
    pm->oracle[0] = check.foreground;
    pm->oracle[1] = check.background;
    pm->oracle[2] = check.unexpected;
    pm->oracle[3] = check.wrong;
    agxw_g17_sha256(j->rgba, AGXW_G17_TRIANGLE_BYTES, pm->image_sha256);
    {
        const uint32_t pm_gen = j->inflight_generation != 0u ? j->inflight_generation : j->generation;
        const uint32_t pm_slot = pipeline_slot(j, pm_gen);
        const struct agxw_g17_job_memory *desc_mem = pm_slot == 0u ? &j->graph : &j->desc_ring;
        const uint64_t desc_base = pm_slot == 0u ? 0u : (uint64_t)(pm_slot - 1u) * DESC_SLOT_BYTES;
        copy_object(pm->scheduler, sizeof(pm->scheduler), &j->graph, slot_scheduler_off(pm_slot));
        copy_object(pm->ta_descriptor, sizeof(pm->ta_descriptor), desc_mem, desc_base + TA);
        copy_object(pm->fragment_descriptor, sizeof(pm->fragment_descriptor), desc_mem,
                    desc_base + FRAGMENT);
        copy_object(pm->timestamps, sizeof(pm->timestamps), &j->graph,
                    slot_timestamps_off(pm_slot));
        copy_object(pm->signals[0], sizeof(pm->signals[0]), &j->signals, SUBMITTED);
        copy_object(pm->signals[1], sizeof(pm->signals[1]), &j->signals,
                    STAMPS_A + (uint64_t)pm_slot * STAMP_SLOT_STRIDE);
        copy_object(pm->signals[2], sizeof(pm->signals[2]), &j->signals,
                    STAMPS_B + (uint64_t)pm_slot * STAMP_SLOT_STRIDE);
    }
    copy_object(pm->job_list, sizeof(pm->job_list), &j->job_list, 0);
    copy_object(pm->control, sizeof(pm->control), &j->queues, CONTROL);
    for (unsigned s = 0; s < 2u; s++)
    {
        copy_object(pm->queue_pointers[s], sizeof(pm->queue_pointers[s]), &j->queues,
                    pointers_at[s]);
        copy_object(pm->queue_items[s], sizeof(pm->queue_items[s]), &j->queues, items_at[s]);
        copy_object(pm->entries[s], sizeof(pm->entries[s]), &j->entries[s], 0);
    }
    copy_object(pm->ta_status, sizeof(pm->ta_status), &j->ta_status.memory, 0);
    copy_object(pm->fragment_status, sizeof(pm->fragment_status), &j->fragment_status.memory, 0);
    pm->view_status[AGXW_G17_JOB_VIEW_EVENT_STATE] =
        copy_kernel_view(j, UINT64_C(0xfffffc20c0788000) + 0x2614u, pm->event_state,
                         sizeof(pm->event_state));
    for (unsigned r = 0; r < 4u; r++)
        pm->view_status[AGXW_G17_JOB_VIEW_EVENT_RING0 + r] =
            copy_kernel_view(j, UINT64_C(0xfffffc20c07e8000) + (uint64_t)r * 0x28000u,
                             pm->event_ring[r], sizeof(pm->event_ring[r]));
    pm->view_status[AGXW_G17_JOB_VIEW_RECOVERY] = copy_kernel_view(
        j, UINT64_C(0xfffffc20001c0000), pm->recovery, sizeof(pm->recovery));
    pm->view_status[AGXW_G17_JOB_VIEW_CLASSIFIER] = copy_kernel_view(
        j, UINT64_C(0xfffffc20c0793c80), pm->classifier, sizeof(pm->classifier));
    pm->view_status[AGXW_G17_JOB_VIEW_STATUS_B] = copy_kernel_view(
        j, UINT64_C(0xfffffc2000020340), pm->status_b, sizeof(pm->status_b));
    copy_object(pm->pm_state, sizeof(pm->pm_state), &j->graph, PM);
    copy_object(pm->usc_state, sizeof(pm->usc_state), &j->graph, USC);
    copy_data_view(j, 0x124000u, pm->data_124000, sizeof(pm->data_124000));
    copy_data_view(j, 0x177000u, pm->data_177000, sizeof(pm->data_177000));
}

/* live_boot.rs submit_application failure path: drain 4 times, record,
 * quarantine, stop both CPUs, retain everything. */
static void fault(struct agxw_g17_job *j)
{
    /* Items 62-63: first, while both CPUs still run; once; reads only. */
    if (j->published && j->postmortem.live.magic == 0u &&
        (j->ops.flags & AGXW_G17_JOB_NO_LIVE_SGX_READ) == 0u)
        agxw_g17_boot_read_live(j->boot, &j->postmortem.live);
    for (unsigned i = 0; i < 4u; i++)
        (void)agxw_g17_boot_poll(j->boot);
    snapshot(j, AGXW_G17_JOB_SNAP_FINAL);
    record_completion(j);
    j->trace.quarantined = 1;
    agxw_g17_boot_fault(j->boot, boot_status_for(j),
                        ((uint64_t)j->trace.failed_stage << 32) | (uint32_t)j->trace.status);
    j->faulted = 1;
    j->queues_installed = 0;
    clear_prepared_command(j);
    j->trace.faulted = 1;
    if (j->boot->ops.counter)
        j->postmortem.failure_counter = j->boot->ops.counter(j->boot->ops.context);
    postmortem(j);
}

/* ---- Generation N (items 51-58) --------------------------------------------------------- */

static uint64_t now(const struct agxw_g17_job *j)
{
    return j->boot->ops.counter ? j->boot->ops.counter(j->boot->ops.context) : 0u;
}

/* 0.19.21.0 (FAILURE-MODES-g17-compute.md O): generation g's record is slot
 * (g - 1) % 64, a pure function of g. Generations are begun in order (1 at
 * open, then each one after the previous retired), so the slot's previous
 * occupant, g - 64, retired long before (F113); the slot is zeroed first so
 * nothing of it survives (F117). */
static uint32_t generation_slot(uint32_t generation)
{
    return (generation - 1u) % AGXW_G17_JOB_GENERATIONS;
}

const struct agxw_g17_job_generation *agxw_g17_job_generation_record(const struct agxw_g17_job *j,
                                                                     uint32_t generation)
{
    const struct agxw_g17_job_generation *g;
    if (j == NULL || generation == 0u)
        return NULL;
    g = &j->generations[generation_slot(generation)];
    return g->generation == generation ? g : NULL;
}

static struct agxw_g17_job_generation *begin_generation(struct agxw_g17_job *j, uint32_t generation)
{
    struct agxw_g17_job_generation *g = &j->generations[generation_slot(generation)];
    if (j->generation_count < AGXW_G17_JOB_GENERATIONS)
        j->generation_count++;
    memset(g, 0, sizeof(*g));
    g->generation = generation;
    g->tib_blocks = (uint32_t)j->parameters.tib_blocks; /* a command's is set once applied */
    g->perf_state = UINT32_MAX;
    g->perf_updates = j->boot->perf.updates;     /* turned into deltas at the end */
    g->perf_events_21d = j->boot->perf.events_21d;
    return g;
}

static void end_generation_at(struct agxw_g17_job *j, struct agxw_g17_job_generation *g, int status,
                              uint64_t done_counter)
{
    g->status = status;
    g->perf_updates = j->boot->perf.updates - g->perf_updates;
    g->perf_events_21d = j->boot->perf.events_21d - g->perf_events_21d;
    if (g->perf_updates)
        g->perf_state = j->boot->perf.last_state;
    g->oracle_passed = j->trace.oracle_passed;
    g->output_matches = j->trace.output_matches;
    g->done_counter = done_counter;
}

static void end_generation(struct agxw_g17_job *j, struct agxw_g17_job_generation *g, int status)
{
    end_generation_at(j, g, status, now(j));
}

/* Items 59-61: native 3D submit copies bit 0 of SGX 0xe0141c to fragment
 * +0x2104 and the low nibble of SGX 0xe01480 to +0x210c. Sampled right
 * before the draw is published; both raw words are kept. Zero leaves the
 * Linux bytes unchanged. */
static void apply_gpc_perf(struct agxw_g17_job *j, struct agxw_g17_job_generation *g,
                           uint32_t generation)
{
    const struct agxw_g17_boot_ops *o = &j->boot->ops;
    uint8_t *d = slot_desc_cpu(j, pipeline_slot(j, generation));
    if ((j->ops.flags & AGXW_G17_JOB_GPC_PERF) == 0u || o->read32 == NULL || d == NULL)
        return;
    g->gpc_control = o->read32(o->context, AGXW_G17_WINDOW_SGX, 0xe0141cu);
    g->gpc_map = o->read32(o->context, AGXW_G17_WINDOW_SGX, 0xe01480u);
    put32(d, FRAGMENT + 0x2104u, g->gpc_control & 1u);
    put32(d, FRAGMENT + 0x210cu, g->gpc_map & 0xfu);
}

/* Item 51: every retirement condition of generation `previous`, reads only. */
static int owner_retired(struct agxw_g17_job *j);

static int generation_retired_pipelined_c(const struct agxw_g17_graphics_completion *c,
                                          uint32_t generation)
{
    const uint32_t want = generation * 0x100u;
    return generation != 0u && want != 0u && c->submitted == 2u &&
           c->completed == c->submitted && c->linked == 0u &&
           c->stamps[0] == want && c->stamps[1] == want &&
           (c->signalled[0] & 0xc00u) == 0xc00u;
}

/* Ended by a GPU reset (agxw_g17_job_recover): retired once its queues stand
 * behind it. The firmware never writes the scheduler words of a finished job. */
static int reset_ended(uint32_t first, uint32_t last, uint32_t generation)
{
    return generation != 0u && first != 0u && generation >= first && generation <= last;
}

static int retired(struct agxw_g17_job *j, uint32_t previous)
{
    const uint32_t head = agxw_g17_graphics_pointer_head(previous);
    const uint32_t heads[3] = {head, head, head};
    struct agxw_g17_graphics_completion c;
    uint32_t outer[3], inner[6];
    read_outer(j, outer);
    if (!j->graphics_ready)
        return previous == 0u && j->common_ready && same3(outer, j->outer_head);
    read_inner(j, inner);
    if (reset_ended(j->recovery.graphics_first, j->recovery.graphics_last, previous))
        return same3(outer, j->outer_head) && inner_are(inner, heads) && installed_fast(j);
    completion_at(j, previous, &c);
    return same3(outer, j->outer_head) && inner_are(inner, heads) &&
           agxw_g17_graphics_pair_complete_at(&c, JOB_LIST, previous * 0x100u) && installed_fast(j);
}

/* What a queue's completion word holds once the generation's kick is done. */
static uint64_t completion_value(uint32_t generation)
{
    return generation == 0u ? 0u : (UINT64_C(1) << 40) | generation;
}

/* Item 52: graphics_job.rs rebuild_retired_frame, generalized to pipeline slot k. */
static void rebuild_frame(struct agxw_g17_job *j, uint32_t generation)
{
    const uint32_t slot = pipeline_slot(j, generation);
    uint8_t *g = j->graph.cpu;
    uint8_t *d = slot_desc_cpu(j, slot);
    const size_t sched = slot_scheduler_off(slot);
    const uint32_t stamp = generation * 0x100u;
    /* Copy only the live TA (0x9c0) and Fragment (0x2240) descriptors to WC
     * memory; inter-descriptor padding in [0..SCHEDULER) is zero-initialized
     * at job allocation and never modified. */
    memcpy(d + TA, j->descriptor_template + TA, AGXW_G17_TA_DESCRIPTOR_SIZE);
    memcpy(d + FRAGMENT, j->descriptor_template + FRAGMENT, AGXW_G17_FRAGMENT_DESCRIPTOR_SIZE);
    memset(g + sched, 0, 0xc8u);
    put64(g, sched, SIGNALS_HIGH + SUBMITTED);
    put32(g, sched + 0x10u, 0x50u);
    encode_scene_record(j, slot, g + slot_scene_off(slot));
    memset(g + slot_timestamps_off(slot), 0, TIMESTAMP_STRIDE);
    put64(d, TA + 0x7a0u, stamp);
    put64(d, TA + 0x7a8u, generation);
    put32(d, TA + 0x8b6u, stamp);
    put64(d, TA + 0x8c6u, completion_value(generation));
    put32(d, FRAGMENT + 0x2150u, stamp);
    put64(d, FRAGMENT + 0x2160u, completion_value(generation));
    /* Item 53: the previous stamps stay until firmware supersedes them. */
}

/* The first kick after a reset registers its queue with the scheduler again and
 * states where the queue stands: it waits for the kick before it, which the reset
 * ended. Every other kick uses the steady record (drm_aurora needs_reconfig). */
static void encode_rearm(struct agxw_g17_job *j, uint32_t stage, uint32_t generation)
{
    uint8_t *steady = j->queues.cpu + config_at[stage] + 0x100u;
    uint8_t *rearm = j->queues.cpu + config_at[stage] + CONFIG_REARM;
    memcpy(rearm, steady, AGXW_G17_CHANNEL_CONFIG_BYTES);
    put32(rearm, AGXW_G17_CHANNEL_UPDATE_SCHEDULER, 1u);
    put32(rearm, AGXW_G17_CHANNEL_HAS_COMPLETION, 1u);
    put64(rearm, AGXW_G17_CHANNEL_COMPLETION, completion_value(generation - 1u));
}

/* Item 54: graphics_queues.rs publish_next_draw, generalized to pipeline slot k. */
static int publish_next_draw(struct agxw_g17_job *j, uint32_t generation, int pipelined,
                             int early_tiling)
{
    const uint32_t slot = pipeline_slot(j, generation);
    uint8_t *q = j->queues.cpu;
    for (uint32_t s = 0; s < 2u; s++)
    {
        struct agxw_g17_sksm_prepared prepared;
        uint8_t kick[AGXW_G17_SKSM_ADD_KICKS_BYTES];
        uint64_t addresses[3];
        const size_t kick_off = slot_kick_off(s, slot);
        int status;
        if ((status = prepare_entry(j, s, generation, pipelined, early_tiling, &prepared)) != 0)
            return status;
        if (prepared.offset > ENTRY_BYTES - AGXW_G17_SKSM_ENTRY_BYTES ||
            (generation < 256u &&
             !all_zero(j->entries[s].cpu + prepared.offset, AGXW_G17_SKSM_ENTRY_BYTES)))
            return fail(j, AGXW_G17_JOB_ERR_BUSY, ((uint64_t)s << 32) | prepared.offset);
        memcpy(j->entries[s].cpu + prepared.offset, prepared.bytes, AGXW_G17_SKSM_ENTRY_BYTES);
        if ((status = agxw_g17_encode_sksm_add_kicks_for(
                 s ? AGXW_G17_DATA_MASTER_FRAGMENT : AGXW_G17_DATA_MASTER_TILING, queue_ids[s], 2,
                 generation, 1, kick)) != 0)
            return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0x1c100000u | (s << 8) | (uint32_t)status);
        memcpy(q + kick_off, kick, sizeof(kick));
        addresses[0] = slot_desc_high(slot, s);
        addresses[1] = QUEUE_HIGH + config_at[s] + (j->graphics_rearm ? CONFIG_REARM : 0x100u);
        addresses[2] = QUEUE_HIGH + kick_off;
        if (j->graphics_rearm)
            encode_rearm(j, s, generation);
        for (uint32_t i = 0; i < 3u; i++)
        {
            uint32_t absolute = 1u + (generation - 1u) * 3u + i;
            size_t at = items_at[s] + (size_t)(absolute % AGXW_G17_GRAPHICS_POINTER_COUNT) * 8u;
            if (absolute < AGXW_G17_GRAPHICS_POINTER_COUNT && !all_zero(q + at, 8))
                return fail(j, AGXW_G17_JOB_ERR_BUSY, ((uint64_t)s << 32) | absolute);
            put64(q, at, addresses[i]);
        }
    }
    j->graphics_rearm = 0u;
    /* Item 70: a split draw moves queue 11's head only with its record. */
    for (uint32_t s = 0; s < (split_delay(j) ? 1u : 2u); s++)
        put32(q, pointers_at[s] + 0x40u, agxw_g17_graphics_pointer_head(generation));
    barrier(j);
    return 0;
}


/* Item 64 as one non-blocking check: TA record consumed and TA end timestamp
 * landed, the rule boot 72 ran 32/32. Item 89: never the TA's stamp. The
 * firmware writes STAMPS_A[10] only with the pair's completion (boots 71/72:
 * [2,0x100,0,0x100,0] at the end; boots 66/69, and 97 for 1.5 s, kept it 0
 * with the TA retired and the scheduler at 1/1), so waiting for it before
 * the fragment record deadlocks. Completion checks it (item 73). */
static int split_ready(struct agxw_g17_job *j, uint64_t *ta_end)
{
    uint32_t outer[3];
    uint64_t end;
    const size_t ts_off = slot_timestamps_off(pipeline_slot(j, j->inflight_generation));
    read_outer(j, outer);
    barrier(j);
    end = get64(j->graph.cpu, ts_off + 8u);
    if (!same3(outer, j->outer_head) || end == 0u)
        return 0;
    *ta_end = end;
    return 1;
}

/* Items 72-74: fail closed with the full evidence; the session is terminal. */
static int inflight_failed(struct agxw_g17_job *j, int status)
{
    fault(j);
    for (uint32_t i = 0; i < j->inflight_count; i++)
    {
        const struct agxw_g17_job_inflight_entry *e =
            &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
        if (e->generation != 0u &&
            (e->phase == AGXW_G17_JOB_PHASE_TA || e->phase == AGXW_G17_JOB_PHASE_DRAW))
            end_generation(j, &j->generations[generation_slot(e->generation)], status);
    }
    inflight_clear(j);
    return status;
}

/* Item 79: TTBAT[context] holds the VM the job is bound to (its owner published it). */
static int ttbat_names_vm(const struct agxw_g17_job *j)
{
    const uint8_t *ttbs = j->boot->config.regions[AGXW_G17_REGION_TTBS].cpu;
    return get64(ttbs, (size_t)j->context * 16u) == j->vm_ttb[0] &&
           get64(ttbs, (size_t)j->context * 16u + 8u) == j->vm_ttb[1];
}

/* Wave 5C: 8-slot LRU target-geometry cache for retired owners.
 * Recurring DWM/app surface geometries (width, height, layers, utile_config)
 * switch in O(1) with zero WC memset, zero encode_deflake, and zero UAT
 * allocations. Cache misses lazily populate slots 1..7 before LRU-evicting
 * an existing slot (preferring one whose target/TPC capacity already fits). */
static uint64_t target_alloc_bucket(uint64_t bytes, uint64_t step)
{
    if (bytes == 0u)
        return 0u;
    if (bytes <= step)
        return step;
    if (bytes > UINT64_MAX - (step - 1u))
        return bytes;
    return (bytes + step - 1u) & ~(step - 1u);
}

/* Cache miss: all refusal-only arithmetic precedes any allocation or write. */
static int prepare_target(struct agxw_g17_job *j)
{
    const struct agxw_g17_render_parameters *p = &j->next_parameters;
    struct agxw_g17_target_layout layout;
    struct agxw_g17_job_object *shared_status[3] = {&j->ta_status, &j->fragment_status,
                                                    &j->auxiliary};
    uint64_t sizes[6], alloc_sizes[3], cursor = j->compact_next;
    uint64_t match_mask = 0u;
    uint32_t match_count;
    int hit = -1;
    int need_companion = 0;
    int status;

    match_count = target_cache_count_matches(j, p->width, p->height, p->layers, p->utile_config,
                                             &hit, &match_mask);
    /* If a hot single-slot geometry hit a pipelined Early Tiling slot collision,
     * lazily allocate (or LRU-repurpose a non-paired slot for) one ping-pong
     * companion slot (capped at AGXW_G17_JOB_TARGET_COMPANION_MAX_PAIRS pairs
     * out of 48) so back-to-back same-size passes overlap TA(N) with Frag(N-1)
     * without a barrier even after transient resize geometries fill the cache. */
    if (target_cache_needs_companion(j, match_count, match_mask))
        need_companion = 1;

    if (!need_companion && p->width == j->parameters.width && p->height == j->parameters.height &&
        p->layers == j->parameters.layers && p->utile_config == j->parameters.utile_config)
    {
        if (j->active_target_slot < j->target_cache_count)
            j->target_cache[j->active_target_slot].last_use = ++j->target_cache_use_seq;
        return 0;
    }
    if (!j->graphics_ready || !j->succeeded || j->faulted || j->inflight_count != 0u ||
        j->inflight_generation != 0u || j->generation == 0u || j->generation >= GENERATION_MAX ||
        j->target_cache_count == 0u || j->target_cache_count > AGXW_G17_JOB_TARGET_CACHE_SLOTS ||
        j->boot == NULL || !j->boot->running || j->boot->faulted ||
        j->boot->roles[0].crashed || j->boot->roles[1].crashed ||
        (j->external_vm && !ttbat_names_vm(j)))
        return AGXW_G17_JOB_ERR_STATE;
    if (!owner_retired(j))
        return AGXW_G17_JOB_ERR_BUSY;
    if (hit >= 0 && !need_companion)
    {
        j->active_target_slot = (uint32_t)hit;
        j->target_cache[hit].last_use = ++j->target_cache_use_seq;
        j->target_cache_hits++;
        j->parameters = j->next_parameters;
        j->layermeta_offset = j->target_cache[hit].layermeta_offset;
        j->heapmeta_offset = j->target_cache[hit].heapmeta_offset;
        if ((status = apply_owned_state(j)) != 0)
            goto failed;
        record_placements(j);
        return 0;
    }
    if (need_companion)
        j->target_cache_collision_mask &= ~match_mask;
    /* Cache miss: all refusal-only arithmetic precedes any allocation or write.
     * Quantize target (256 KiB steps) and TPC (64 KiB steps) capacities so
     * incremental window resize reuses cached slots without contiguous WC
     * reallocation, retired_targets exhaustion, or global ObjectsVerified resets. */
    if (target_object_bytes(j, p->width, p->height, p->layers, p->utile_width, p->utile_height,
                            sizes, &layout) != 0)
    {
        if (need_companion && hit >= 0)
        {
            j->target_cache_no_companion_mask |= match_mask;
            goto fallback_hit;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    alloc_sizes[0] = target_alloc_bucket(sizes[0], UINT64_C(0x40000));
    alloc_sizes[1] = target_alloc_bucket(sizes[1], UINT64_C(0x10000));
    alloc_sizes[2] = sizes[2];
    if (j->target_cache_count < AGXW_G17_JOB_TARGET_CACHE_SLOTS)
    {
        const uint32_t new_slot = j->target_cache_count;
        const uint64_t c_end = job_compact_end(j);
        struct agxw_g17_job_object *slot_objs[3] = {
            target_slot_obj(j, new_slot, 0u),
            target_slot_obj(j, new_slot, 1u),
            target_slot_obj(j, new_slot, 2u),
        };
        for (unsigned i = 0; i < 3u; i++)
        {
            const uint64_t va = (cursor + OBJECT_ALIGN - 1u) & ~(OBJECT_ALIGN - 1u);
            const uint64_t reserve = alloc_sizes[i] + 2u * PAGE;
            if (alloc_sizes[i] == 0u || (alloc_sizes[i] & (PAGE - 1u)) != 0u ||
                va < cursor || va > c_end || reserve > c_end - va ||
                overlaps_runs(j, va, reserve))
            {
                if (need_companion && hit >= 0)
                {
                    j->target_cache_no_companion_mask |= match_mask;
                    goto fallback_hit;
                }
                return AGXW_G17_JOB_ERR_TRANSLATE;
            }
            cursor = va + reserve;
        }
        if ((status = validate_user_objects(j)) != 0)
            goto failed;
        for (unsigned i = 0; i < 3u; i++)
        {
            if ((status = user_object(j, &j->compact_next, c_end, alloc_sizes[i], 2u,
                                      AGXW_G17_JOB_MEM_TARGET, slot_objs[i])) != 0)
                goto failed;
        }
        for (unsigned i = 0; i < 3u; i++)
            memset(shared_status[i]->memory.cpu, 0,
                   (size_t)(sizes[i + 3u] < shared_status[i]->bytes ? sizes[i + 3u]
                                                                    : shared_status[i]->bytes));
        j->target_cache_count = new_slot + 1u;
        j->active_target_slot = new_slot;
        if (!need_companion)
            j->target_cache_misses++;
        j->parameters = j->next_parameters;
        j->layermeta_offset = layout.layermeta_offset;
        j->heapmeta_offset = layout.heapmeta_offset;
        j->target_cache[new_slot].valid = 1u;
        j->target_cache[new_slot].width = p->width;
        j->target_cache[new_slot].height = p->height;
        j->target_cache[new_slot].layers = p->layers;
        j->target_cache[new_slot].utile_config = p->utile_config;
        j->target_cache[new_slot].layermeta_offset = layout.layermeta_offset;
        j->target_cache[new_slot].heapmeta_offset = layout.heapmeta_offset;
        j->target_cache[new_slot].last_use = ++j->target_cache_use_seq;
        if ((status = encode_deflake_slot(j, new_slot, p->width, p->height)) != 0 ||
            (status = validate_user_objects(j)) != 0 ||
            (status = apply_owned_state(j)) != 0)
            goto failed;
        record_placements(j);
        return 0;
    }
    /* Cache full: evict LRU slot (skipping hit when pairing a companion),
     * preferring an unpaired slot that already fits without growth so transient
     * animated resize geometries do not break hot ping-pong pairs. */
    {
        uint32_t victim = UINT32_MAX;
        uint64_t best_use = UINT64_MAX;
        struct agxw_g17_job_object *slot_objs[3];
        uint32_t growth = 0u;

        const int can_grow = j->retired_target_count + 2u <= AGXW_G17_JOB_RETIRED_TARGETS;
        for (unsigned pass = 0u; pass < 4u && victim == UINT32_MAX; pass++)
        {
            const int require_fit =
                can_grow ? (pass == 0u || pass == 2u) : (pass == 0u || pass == 1u);
            const int require_unpaired =
                can_grow ? (pass == 0u || pass == 1u) : (pass == 0u || pass == 2u);
            best_use = UINT64_MAX;
            for (uint32_t s = 0; s < AGXW_G17_JOB_TARGET_CACHE_SLOTS; s++)
            {
                const struct agxw_g17_job_object *tgt = target_slot_obj_c(j, s, 0u);
                const struct agxw_g17_job_object *tpc = target_slot_obj_c(j, s, 1u);
                if (need_companion && s < 64u && (match_mask & (UINT64_C(1) << s)) != 0u)
                    continue;
                if (require_fit && (tgt->bytes < sizes[0] || tpc->bytes < sizes[1]))
                    continue;
                if (require_unpaired && target_cache_slot_is_hot_paired(j, s))
                    continue;
                if (j->target_cache[s].last_use < best_use)
                {
                    best_use = j->target_cache[s].last_use;
                    victim = s;
                }
            }
        }
        if (victim == UINT32_MAX)
        {
            if (need_companion && hit >= 0)
            {
                j->target_cache_no_companion_mask |= match_mask;
                goto fallback_hit;
            }
            return AGXW_G17_JOB_ERR_TRANSLATE;
        }
        slot_objs[0] = target_slot_obj(j, victim, 0u);
        slot_objs[1] = target_slot_obj(j, victim, 1u);
        slot_objs[2] = target_slot_obj(j, victim, 2u);
        for (unsigned i = 0; i < 2u; i++)
            if (sizes[i] > slot_objs[i]->bytes)
            {
                const uint64_t c_end = job_compact_end(j);
                const uint64_t va = (cursor + OBJECT_ALIGN - 1u) & ~(OBJECT_ALIGN - 1u);
                const uint64_t reserve = alloc_sizes[i] + 2u * PAGE;
                if (va < cursor || va > c_end || reserve > c_end - va ||
                    overlaps_runs(j, va, reserve))
                {
                    if (need_companion && hit >= 0)
                    {
                        j->target_cache_no_companion_mask |= match_mask;
                        goto fallback_hit;
                    }
                    return AGXW_G17_JOB_ERR_TRANSLATE;
                }
                cursor = va + reserve;
                growth++;
            }
        if (j->retired_target_count > AGXW_G17_JOB_RETIRED_TARGETS ||
            growth > AGXW_G17_JOB_RETIRED_TARGETS - j->retired_target_count)
        {
            if (need_companion && hit >= 0)
            {
                j->target_cache_no_companion_mask |= match_mask;
                goto fallback_hit;
            }
            return AGXW_G17_JOB_ERR_TRANSLATE;
        }
        if (growth != 0u)
        {
            const uint64_t c_end = job_compact_end(j);
            if ((status = validate_user_objects(j)) != 0)
                goto failed;
            for (unsigned i = 0; i < 2u; i++)
                if (sizes[i] > slot_objs[i]->bytes)
                {
                    j->retired_targets[j->retired_target_count++] = *slot_objs[i];
                    if ((status = user_object(j, &j->compact_next, c_end, alloc_sizes[i], 2u,
                                              AGXW_G17_JOB_MEM_TARGET, slot_objs[i])) != 0)
                        goto failed;
                }
        }
        /* Zero target and TPC only; encode_deflake_slot() immediately rewrites
         * the entire deflake page below, avoiding a redundant 16 KiB WC memset. */
        for (unsigned i = 0; i < 2u; i++)
            memset(slot_objs[i]->memory.cpu, 0,
                   (size_t)(sizes[i] < slot_objs[i]->bytes ? sizes[i] : slot_objs[i]->bytes));
        for (unsigned i = 0; i < 3u; i++)
            memset(shared_status[i]->memory.cpu, 0,
                   (size_t)(sizes[i + 3u] < shared_status[i]->bytes ? sizes[i + 3u]
                                                                    : shared_status[i]->bytes));
        j->active_target_slot = victim;
        if (victim < 64u)
        {
            j->target_cache_collision_mask &= ~(UINT64_C(1) << victim);
            j->target_cache_no_companion_mask &= ~(UINT64_C(1) << victim);
        }
        if (!need_companion)
            j->target_cache_misses++;
        j->parameters = j->next_parameters;
        j->layermeta_offset = layout.layermeta_offset;
        j->heapmeta_offset = layout.heapmeta_offset;
        j->target_cache[victim].valid = 1u;
        j->target_cache[victim].width = p->width;
        j->target_cache[victim].height = p->height;
        j->target_cache[victim].layers = p->layers;
        j->target_cache[victim].utile_config = p->utile_config;
        j->target_cache[victim].layermeta_offset = layout.layermeta_offset;
        j->target_cache[victim].heapmeta_offset = layout.heapmeta_offset;
        j->target_cache[victim].last_use = ++j->target_cache_use_seq;
        if ((status = encode_deflake_slot(j, victim, p->width, p->height)) != 0 ||
            (growth != 0u && (status = validate_user_objects(j)) != 0) ||
            (status = apply_owned_state(j)) != 0)
            goto failed;
        record_placements(j);
        return 0;
    }
fallback_hit:
    if (need_companion && hit >= 0)
    {
        if (p->width == j->parameters.width && p->height == j->parameters.height &&
            p->layers == j->parameters.layers && p->utile_config == j->parameters.utile_config)
        {
            if (j->active_target_slot < j->target_cache_count)
                j->target_cache[j->active_target_slot].last_use = ++j->target_cache_use_seq;
            return 0;
        }
        j->active_target_slot = (uint32_t)hit;
        j->target_cache[hit].last_use = ++j->target_cache_use_seq;
        j->target_cache_hits++;
        j->parameters = j->next_parameters;
        j->layermeta_offset = j->target_cache[hit].layermeta_offset;
        j->heapmeta_offset = j->target_cache[hit].heapmeta_offset;
        if ((status = apply_owned_state(j)) != 0)
            goto failed;
        record_placements(j);
        return 0;
    }
    return AGXW_G17_JOB_ERR_TRANSLATE;
failed:
    fault(j);
    return status;
}

int agxw_g17_job_can_pipeline(const struct agxw_g17_job *j, const void *command, size_t bytes)
{
    struct agxw_g17_render_command parsed;
    uint64_t samples_log2;
    uint64_t utile_config;

    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_can_pipeline(j, command, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_can_pipeline(j, command, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_can_pipeline(j, command, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_can_pipeline(j, command, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_can_pipeline(j, command, bytes);
    if (j == NULL || j->boot == NULL || !j->published || !j->common_ready || !j->graphics_ready ||
        j->faulted || !j->boot->running || j->boot->faulted || j->boot->roles[0].crashed ||
        j->boot->roles[1].crashed || j->desc_ring.cpu == NULL ||
        j->desc_ring.bytes != DESC_RING_BYTES || j->generation == 0u ||
        j->inflight_count == 0u || j->inflight_count >= job_max_inflight(j) ||
        job_max_inflight(j) <= 1u || inflight_has_blocking_phase(j) ||
        split_delay(j) != 0u ||
        j->submitted_generation < j->generation || j->submitted_generation >= GENERATION_MAX ||
        (j->external_vm && !ttbat_names_vm(j)))
        return 0;
    if (command == NULL)
        return j->needs_command ? 0 : 1;
    if (agxw_g17_parse_render_command((const uint8_t *)command, bytes, &parsed) != 0)
        return 0;
    if (!((parsed.utile_width == 32u && parsed.utile_height == 32u) ||
          (parsed.utile_width == 32u && parsed.utile_height == 16u) ||
          (parsed.utile_width == 16u && parsed.utile_height == 16u)))
        return 0;
    switch (parsed.samples)
    {
    case 1u:
        samples_log2 = 0u;
        break;
    case 2u:
        samples_log2 = 1u;
        break;
    case 4u:
        samples_log2 = 2u;
        break;
    default:
        return 0;
    }
    utile_config = ((uint64_t)(parsed.utile_width / 16u) << 12) |
                   ((uint64_t)(parsed.utile_height / 16u) << 14) | samples_log2;
    {
        uint64_t match_mask = 0u;
        uint32_t match_count = target_cache_count_matches(
            j, parsed.width, parsed.height, parsed.layers, utile_config, NULL, &match_mask);
        int need_companion = target_cache_needs_companion(j, match_count, match_mask);
        if (match_count > 0u && !need_companion)
            return 1;
        /* Once the 48-slot target cache is full, allow zero-growth pipelined
         * LRU reuse of an idle (not-in-flight) slot that already fits this
         * geometry, avoiding full depth-16 pipeline drains across animated
         * Win+Tab/XAML thumbnail resizes or hot ping-pong companion pairing.
         * Cold-cache fills (< 48 slots) and oversized geometries drain safely. */
        if (j->target_cache_count == AGXW_G17_JOB_TARGET_CACHE_SLOTS)
        {
            uint64_t sizes[6];
            struct agxw_g17_target_layout layout;
            if (target_object_bytes(j, parsed.width, parsed.height, parsed.layers,
                                    parsed.utile_width, parsed.utile_height, sizes, &layout) == 0 &&
                target_cache_find_pipelined_victim(j, sizes[0], sizes[1],
                                                   need_companion ? match_mask : 0u,
                                                   need_companion ? 0 : 1) >= 0)
                return 1;
        }
        if (match_count > 0u && need_companion &&
            j->target_cache_count == AGXW_G17_JOB_TARGET_CACHE_SLOTS &&
            j->retired_target_count + 2u > AGXW_G17_JOB_RETIRED_TARGETS)
            return 1;
        return 0;
    }
}

int agxw_g17_job_can_pipeline_compute_cmd(const struct agxw_g17_job *j, const void *payload,
                                          size_t bytes)
{
    /* J715 (G16G): one job in flight at a time, whatever the command. */
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_can_pipeline_compute(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_can_pipeline_compute_cmd(j, payload, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_can_pipeline_compute_cmd(j, payload, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_can_pipeline_compute_cmd(j, payload, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_can_pipeline_compute_cmd(j, payload, bytes);
    (void)payload;
    (void)bytes;
    return agxw_g17_job_can_pipeline_compute(j);
}

int agxw_g17_job_can_pipeline_compute(const struct agxw_g17_job *j)
{
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_can_pipeline_compute(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_can_pipeline_compute(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_can_pipeline_compute(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_can_pipeline_compute(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_can_pipeline_compute(j);
    if (j == NULL || j->boot == NULL || !j->published || !j->common_ready || j->faulted ||
        !j->boot->running || j->boot->faulted || j->boot->roles[0].crashed ||
        j->boot->roles[1].crashed || !j->compute_owner || !j->compute_installed ||
        j->compute_descriptor.cpu == NULL || j->compute_desc_ring.cpu == NULL ||
        j->compute_signals.cpu == NULL || j->compute_graph.cpu == NULL ||
        j->compute_entry.cpu == NULL || j->compute_list.cpu == NULL ||
        j->compute_generation == 0u || j->inflight_count == 0u ||
        j->inflight_count >= job_max_inflight(j) ||
        inflight_count_phase(j, AGXW_G17_JOB_PHASE_COMPUTE) >= compute_max_inflight(j) ||
        compute_max_inflight(j) <= 1u || inflight_has_blocking_phase(j) ||
        split_delay(j) != 0u ||
        j->compute_submitted_generation < j->compute_generation ||
        j->compute_submitted_generation >= AGXW_G17_MAX_GRAPHICS_GENERATION ||
        (j->external_vm && !ttbat_names_vm(j)))
        return 0;
    return 1;
}

int agxw_g17_job_needs_settle(const struct agxw_g17_job *j)
{
    uint32_t gen, slot, want;
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_needs_settle(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_needs_settle(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_needs_settle(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_needs_settle(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_needs_settle(j);
    if (j == NULL || j->boot == NULL || j->faulted || j->inflight_count == 0u)
        return 0;
    gen = j->inflight_generation;
    if (gen == 0u)
        return 0;
    want = gen * 0x100u;
    if (j->inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE)
    {
        size_t sig_off, sched_off;
        if (j->compute_descriptor.cpu == NULL || j->compute_signals.cpu == NULL)
            return 0;
        slot = compute_pipeline_slot(j, gen);
        sig_off = agxw_g17_compute_slot_signals_offset(slot);
        sched_off = agxw_g17_compute_slot_sched_offset(slot);
        return get32(j->compute_signals.cpu, sig_off + 0x40u) == want ||
               get32(j->compute_descriptor.cpu, sched_off + 0xcu) == 1u;
    }
    if (j->graph.cpu == NULL || j->signals.cpu == NULL ||
        j->inflight_phase != AGXW_G17_JOB_PHASE_DRAW)
        return 0;
    slot = pipeline_slot(j, gen);
    /* Only spin-settle / arm the 250 us fast timer once the oldest in-flight
     * generation's own hardware fragment completion (STAMPS_A/B or scheduler
     * completed == 2) has actually landed, so late mailbox reports from
     * earlier bursts or early-retired pipelined generations never cause
     * spurious 50 us DeviceLock spins or 250 us timer storms. */
    return get32(j->graph.cpu, slot_scheduler_off(slot) + 0xcu) == 2u ||
           get32(j->signals.cpu, slot_stamp_a_off(slot, 1u)) == want ||
           get32(j->signals.cpu, slot_stamp_b_off(slot, 1u)) == want;
}

int agxw_g17_job_tail_needs_settle(const struct agxw_g17_job *j)
{
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_needs_settle(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_tail_needs_settle(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_tail_needs_settle(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_tail_needs_settle(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_tail_needs_settle(j);
    return agxw_g17_job_needs_settle(j);
}

int agxw_g17_job_read_timestamps(const struct agxw_g17_job *j, uint32_t generation,
                                 uint64_t *ta_start, uint64_t *ta_end,
                                 uint64_t *frag_start, uint64_t *frag_end)
{
    size_t off;
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_read_timestamps(j, generation, ta_start, ta_end, frag_start, frag_end);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_read_timestamps(j, generation, ta_start, ta_end, frag_start, frag_end);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_read_timestamps(j, generation, ta_start, ta_end, frag_start,
                                                  frag_end);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_read_timestamps(j, generation, ta_start, ta_end, frag_start, frag_end);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_read_timestamps(j, generation, ta_start, ta_end, frag_start, frag_end);
    if (j == NULL || j->graph.cpu == NULL || generation == 0u)
        return 0;
    off = slot_timestamps_off(pipeline_slot(j, generation));
    if (off + TIMESTAMP_STRIDE > j->graph.bytes)
        return 0;
    if (ta_start != NULL)
        *ta_start = get64(j->graph.cpu, off);
    if (ta_end != NULL)
        *ta_end = get64(j->graph.cpu, off + 8u);
    if (frag_start != NULL)
        *frag_start = get64(j->graph.cpu, off + 16u);
    if (frag_end != NULL)
        *frag_end = get64(j->graph.cpu, off + 24u);
    return 1;
}

int agxw_g17_job_read_compute_timestamps(const struct agxw_g17_job *j, uint32_t generation,
                                         uint64_t *start_out, uint64_t *end_out)
{
    struct agxw_g17_compute_objects o;
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_read_compute_timestamps(j, generation, start_out, end_out);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_read_compute_timestamps(j, generation, start_out, end_out);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_read_compute_timestamps(j, generation, start_out, end_out);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_read_compute_timestamps(j, generation, start_out, end_out);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_read_compute_timestamps(j, generation, start_out, end_out);
    if (j == NULL || j->compute_signals.cpu == NULL || generation == 0u)
        return 0;
    memset(&o, 0, sizeof(o));
    o.signals = j->compute_signals.cpu;
    return agxw_g17_compute_read_timestamps_slot(&o, compute_pipeline_slot(j, generation), start_out,
                                                 end_out);
}

/* A halt found with nothing in flight: reset the GPU before the next command. */
static int recover_idle(struct agxw_g17_job *j)
{
    int status;
    if (j->faulted || j->inflight_count != 0u || !agxw_g17_boot_recovery_pending(j->boot))
        return 0;
    status = agxw_g17_job_recover(j);
    if (status != 0)
        agxw_g17_job_fail_stop(j, status);
    return status;
}

int agxw_g17_job_submit_ex(struct agxw_g17_job *j, const void *command, size_t command_bytes,
                           const struct agxw_g17_render_resource_plan *render_plan, uint64_t tag,
                           const struct agxw_g17_job_expect *expect)
{
    struct agxw_g17_job_generation *g;
    uint32_t generation, slot;
    uint16_t head;
    int status;
    int pipelined;
    int reused_prepared;
    int pipe_target_slot = -1;
    int pipe_repurpose = 0;
    int pipe_need_companion = 0;
    uint32_t pipe_match_count = 0u;
    uint64_t pipe_match_mask = 0u;
    uint64_t pipe_sizes[6] = {0};
    struct agxw_g17_target_layout pipe_layout = {0};
    uint8_t barriers_valid = 0u;
    uint16_t vdm_barrier = 0u;

    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_submit(j, command, command_bytes, tag, expect);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_submit(j, command, command_bytes, tag, expect);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_submit(j, command, command_bytes, tag, expect);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_submit(j, command, command_bytes, tag, expect);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_submit(j, command, command_bytes, tag, expect);
    if (j == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if ((status = recover_idle(j)) != 0)
        return status;
    barriers_valid = j->barriers_valid;
    vdm_barrier = j->vdm_barrier;
    j->barriers_valid = 0u;
    if (render_plan != NULL && render_plan->valid &&
        (render_plan->ta_minimum_bytes > USC_CAPACITY ||
         render_plan->fragment_minimum_bytes > USC_CAPACITY))
    {
        memset(&j->refusal, 0, sizeof(j->refusal));
        j->refusal.job_check = AGXW_G17_JOB_CHECK_USC;
        return fail(j, AGXW_G17_JOB_ERR_TRANSLATE, 5);
    }
    pipelined = j->inflight_count > 0u;
    {
        const uint32_t expected_prep_gen = pipelined ? j->submitted_generation : j->generation;
        const uint8_t expected_prep_pipe = pipelined ? 1u : 0u;
        reused_prepared = command != NULL && j->prepared_valid &&
                          j->prepared_pipelined == expected_prep_pipe &&
                          j->prepared_command == command &&
                          j->prepared_command_bytes == command_bytes && j->prepared_vm == j->vm &&
                          j->prepared_generation == expected_prep_gen;
    }
    clear_prepared_command(j);
    /* 0.19.18.0: only this submit's command check may leave evidence. */
    memset(&j->refusal, 0, sizeof(j->refusal));
    if (!j->graphics_ready)
    {
        if (pipelined)
            return AGXW_G17_JOB_ERR_STATE;
        status = agxw_g17_job_prepare_graphics_ex(j, command, command_bytes, render_plan);
        if (status != 0)
            return status;
    }
    /* Items 51, 71: generation 1 runs solo after open/install. */
    if (j->generation == 0u)
    {
        /* Generation 1: the first draw on the queues installed at open (its
         * descriptors and entries were built there; the command is ignored). */
        if (!j->published || j->faulted || j->boot == NULL || !j->boot->running ||
            j->boot->faulted || j->inflight_count != 0u || j->inflight_generation != 0u ||
            !installed(j))
            return AGXW_G17_JOB_ERR_STATE;
        if (j->external_vm && !ttbat_names_vm(j))
            return AGXW_G17_JOB_ERR_STATE; /* item 79: not yet published by the owner */
        g = j->generation_count == 1u && j->generations[0].generation == 1u ? &j->generations[0]
                                                                             : begin_generation(j, 1);
        j->succeeded = 0;
        j->trace.oracle_passed = j->trace.output_matches = 0;
        if ((status = publish(j)) != 0)
            goto failed;
        g->draw_counter = j->postmortem.draw_counter;
        j->submitted_generation = 1u;
        inflight_push(j, 1u, split_delay(j) ? AGXW_G17_JOB_PHASE_TA : AGXW_G17_JOB_PHASE_DRAW, tag,
                      now(j), expect);
        enter(j, AGXW_G17_JOB_STAGE_DRAW_POLL);
        return 0;
    }
    if (pipelined)
    {
        /* Wave 5 (Option 2A + 5C): back-to-back same-VM paired render pipelining
         * across any already-cached target geometry slot. */
        if (expect != NULL || !agxw_g17_job_can_pipeline(j, command, command_bytes))
            return AGXW_G17_JOB_ERR_STATE;
        generation = j->submitted_generation + 1u;
        if (command != NULL)
        {
            if (!reused_prepared)
            {
                const uint32_t saved_stage = j->trace.failed_stage;
                const int32_t saved_status = j->trace.status;
                const uint64_t saved_detail = j->trace.detail;
                status = check_command(j, command, command_bytes, 0, &j->refusal);
                j->trace.failed_stage = saved_stage;
                j->trace.status = saved_status;
                j->trace.detail = saved_detail;
                if (status != 0)
                    return status;
            }
            pipe_match_count = target_cache_count_matches(
                j, j->next_parameters.width, j->next_parameters.height, j->next_parameters.layers,
                j->next_parameters.utile_config, NULL, &pipe_match_mask);
            pipe_need_companion = target_cache_needs_companion(j, pipe_match_count, pipe_match_mask);
            if (pipe_match_count > 0u && !pipe_need_companion)
            {
                pipe_target_slot = target_cache_find(j, j->next_parameters.width,
                                                     j->next_parameters.height,
                                                     j->next_parameters.layers,
                                                     j->next_parameters.utile_config);
                if (pipe_target_slot < 0)
                    return AGXW_G17_JOB_ERR_STATE;
                if (target_cache_slot_inflight(j, (uint32_t)pipe_target_slot) &&
                    j->target_cache_count == AGXW_G17_JOB_TARGET_CACHE_SLOTS &&
                    pipe_match_count < AGXW_G17_JOB_TARGET_COMPANION_PER_GEOM &&
                    target_cache_companion_pair_count(j) < AGXW_G17_JOB_TARGET_COMPANION_MAX_SLOTS &&
                    target_object_bytes(j, j->next_parameters.width, j->next_parameters.height,
                                        j->next_parameters.layers, j->next_parameters.utile_width,
                                        j->next_parameters.utile_height, pipe_sizes,
                                        &pipe_layout) == 0)
                {
                    int idle_victim = target_cache_find_pipelined_victim(
                        j, pipe_sizes[0], pipe_sizes[1], pipe_match_mask, 0);
                    if (idle_victim >= 0)
                    {
                        const struct agxw_g17_job_object *vtgt =
                            target_slot_obj_c(j, (uint32_t)idle_victim, 0u);
                        const struct agxw_g17_job_object *vtpc =
                            target_slot_obj_c(j, (uint32_t)idle_victim, 1u);
                        const uint64_t need_cap =
                            target_alloc_bucket(pipe_sizes[0], UINT64_C(0x40000)) +
                            target_alloc_bucket(pipe_sizes[1], UINT64_C(0x10000));
                        if (vtgt->bytes + vtpc->bytes <= need_cap * 2u)
                        {
                            pipe_target_slot = idle_victim;
                            pipe_repurpose = 1;
                        }
                    }
                }
            }
            else
            {
                if (target_object_bytes(j, j->next_parameters.width, j->next_parameters.height,
                                        j->next_parameters.layers, j->next_parameters.utile_width,
                                        j->next_parameters.utile_height, pipe_sizes,
                                        &pipe_layout) != 0)
                    return AGXW_G17_JOB_ERR_STATE;
                pipe_target_slot = target_cache_find_pipelined_victim(
                    j, pipe_sizes[0], pipe_sizes[1], pipe_need_companion ? pipe_match_mask : 0u,
                    pipe_need_companion ? 0 : 1);
                if (pipe_target_slot < 0)
                {
                    if (pipe_match_count > 0u && pipe_need_companion &&
                        j->retired_target_count + 2u > AGXW_G17_JOB_RETIRED_TARGETS)
                    {
                        j->target_cache_collision_mask &= ~pipe_match_mask;
                        pipe_target_slot = target_cache_find(
                            j, j->next_parameters.width, j->next_parameters.height,
                            j->next_parameters.layers, j->next_parameters.utile_config);
                        if (pipe_target_slot < 0)
                            return AGXW_G17_JOB_ERR_STATE;
                    }
                    else
                    {
                        return AGXW_G17_JOB_ERR_STATE;
                    }
                }
                else
                {
                    pipe_repurpose = 1;
                }
            }
        }
    }
    else
    {
        /* 0.19.21.0: no record cap (the ring, F113); the 24-bit cap stays (F123). */
        if (!j->published || !j->succeeded || j->faulted || j->boot == NULL || !j->boot->running ||
            j->boot->faulted || j->generation >= GENERATION_MAX || j->inflight_count != 0u ||
            j->inflight_generation != 0u)
            return AGXW_G17_JOB_ERR_STATE;
        /* Item 90: every generation runs in the VM TTBAT[context] names (after a
         * hand-off, the new owner's); and the first one after a hand-off needs
         * its own command: the previous one names the old VM's client memory. */
        if ((j->external_vm && !ttbat_names_vm(j)) || (command == NULL && j->needs_command))
            return AGXW_G17_JOB_ERR_STATE;
        generation = j->generation + 1u;
        if (!owner_retired(j))
            return AGXW_G17_JOB_ERR_BUSY; /* all installed queues, not just graphics */
        if (command != NULL && !reused_prepared)
        {
            /* Translate before any target write; a refusal leaves no
             * trace. Its evidence is a separate copy, j->refusal (0.19.18.0). */
            const uint32_t saved_stage = j->trace.failed_stage;
            const int32_t saved_status = j->trace.status;
            const uint64_t saved_detail = j->trace.detail;
            status = check_command(j, command, command_bytes, 0, &j->refusal);
            j->trace.failed_stage = saved_stage;
            j->trace.status = saved_status;
            j->trace.detail = saved_detail;
            if (status != 0)
                return status;
            if ((status = prepare_target(j)) != 0)
            {
                j->refusal.status = status;
                return status;
            }
        }
    }

    /* From the first write on, failures fault (items 52-56, 71). */
    slot = pipeline_slot(j, generation);
    g = begin_generation(j, generation);
    j->succeeded = 0;
    enter(j, AGXW_G17_JOB_STAGE_PUBLISH);
    if (command != NULL)
    {
        if (pipelined && pipe_target_slot >= 0)
        {
            if (pipe_repurpose)
            {
                const uint32_t victim = (uint32_t)pipe_target_slot;
                struct agxw_g17_job_object *tgt = target_slot_obj(j, victim, 0u);
                struct agxw_g17_job_object *tpc = target_slot_obj(j, victim, 1u);
                /* Zero ONLY victim's idle target & TPC (never shared_status
                 * while earlier pipelined draws are in flight); encode_deflake_slot()
                 * rewrites victim's entire idle deflake page, and barrier(j)
                 * before publish_next_draw() publishes all WC writes to the GPU. */
                memset(tgt->memory.cpu, 0,
                       (size_t)(pipe_sizes[0] < tgt->bytes ? pipe_sizes[0] : tgt->bytes));
                memset(tpc->memory.cpu, 0,
                       (size_t)(pipe_sizes[1] < tpc->bytes ? pipe_sizes[1] : tpc->bytes));
                j->active_target_slot = victim;
                if (pipe_need_companion || pipe_match_count > 0u)
                    j->target_cache_collision_mask &= ~pipe_match_mask;
                if (victim < 64u)
                {
                    j->target_cache_collision_mask &= ~(UINT64_C(1) << victim);
                    j->target_cache_no_companion_mask &= ~(UINT64_C(1) << victim);
                }
                if (!pipe_need_companion && pipe_match_count == 0u)
                    j->target_cache_misses++;
                j->layermeta_offset = pipe_layout.layermeta_offset;
                j->heapmeta_offset = pipe_layout.heapmeta_offset;
                j->target_cache[victim].valid = 1u;
                j->target_cache[victim].width = j->next_parameters.width;
                j->target_cache[victim].height = j->next_parameters.height;
                j->target_cache[victim].layers = j->next_parameters.layers;
                j->target_cache[victim].utile_config = j->next_parameters.utile_config;
                j->target_cache[victim].layermeta_offset = pipe_layout.layermeta_offset;
                j->target_cache[victim].heapmeta_offset = pipe_layout.heapmeta_offset;
                j->target_cache[victim].last_use = ++j->target_cache_use_seq;
                if ((status = encode_deflake_slot(j, victim, j->next_parameters.width,
                                                  j->next_parameters.height)) != 0)
                    goto failed;
            }
            else
            {
                if ((uint32_t)pipe_target_slot != j->active_target_slot)
                {
                    j->active_target_slot = (uint32_t)pipe_target_slot;
                    j->layermeta_offset = j->target_cache[pipe_target_slot].layermeta_offset;
                    j->heapmeta_offset = j->target_cache[pipe_target_slot].heapmeta_offset;
                    j->target_cache_hits++;
                }
                j->target_cache[pipe_target_slot].last_use = ++j->target_cache_use_seq;
            }
        }
        j->parameters = j->next_parameters;
        j->controls = j->next_controls;
        j->sample_size = j->next_sample_size;
        j->render_flags = j->next_render_flags;
        j->usc_required[0] = j->next_usc_required[0];
        j->usc_required[1] = j->next_usc_required[1];
        if ((status = apply_render_resource_plan(j, &j->controls, j->usc_required, render_plan,
                                                 &j->refusal)) != 0)
            goto failed;
        j->needs_command = 0;
        /* The driver objects' addresses, as build() applied them to generation 1. */
        if ((status = apply_owned_state_slot(j, slot)) != 0)
            goto failed;
        /* Encode directly into cached L1 descriptor_template so rebuild_frame()
         * streams only the live TA/Fragment ranges to WC memory. */
        if ((status = encode_descriptors_slot(j, slot, j->descriptor_template)) != 0)
            goto failed;
        j->template_slot = slot;
    }
    else
    {
        j->render_flags = 0u;
        if (j->template_slot != slot)
        {
            if ((status = apply_owned_state_slot(j, slot)) != 0)
                goto failed;
            if ((status = encode_descriptors_slot(j, slot, j->descriptor_template)) != 0)
                goto failed;
            j->template_slot = slot;
        }
    }
    g->tib_blocks = (uint32_t)j->parameters.tib_blocks;
    rebuild_frame(j, generation);
    if ((status = owned_stamps(j, generation)) != 0)
        goto failed;
    apply_gpc_perf(j, g, generation);
    j->trace.oracle_passed = j->trace.output_matches = 0;
    if (expect != NULL)
    {
        memset(j->rgba, 0, sizeof(j->rgba));
        /* Items 57, 77: only the test path refills the output with the sentinel. */
        for (uint64_t off = 0; off < AGXW_G17_TRIANGLE_BYTES; off += PAGE)
        {
            uint8_t *cpu = run_cpu(j, AGXW_G17_TRIANGLE_PIXELS + off);
            if (cpu == NULL)
            {
                status = fail(j, AGXW_G17_JOB_ERR_STATE, AGXW_G17_TRIANGLE_PIXELS + off);
                goto failed;
            }
            memset(cpu, 0xa5, PAGE);
        }
    }
    barrier(j);
    {
        const int early_tiling =
            command != NULL &&
            ((j->render_flags & AGXW_G17_RENDER_FRAGMENT_BARRIERS) != 0u ||
             (barriers_valid != 0u && vdm_barrier == AGXW_G17_UAPI_BARRIER_NONE));
        count_submission(j, 1);
        if ((status = publish_next_draw(j, generation, pipelined, early_tiling)) != 0)
            goto failed;
    }
    /* Item 55: fresh flags when no draw is in flight (including cross-queue
     * pipelining behind compute); preserve bits 10|11 while earlier draws are
     * still in flight. Never touch queue-12 bit. */
    if (inflight_count_phase(j, AGXW_G17_JOB_PHASE_DRAW) == 0u)
        j->boot->signalled[0] &= ~((UINT64_C(1) << 10) | (UINT64_C(1) << 11));
    head = (uint16_t)agxw_g17_graphics_pointer_head(generation);
    if ((status = publish_record_range(j, j->outer_head, head, 0, split_delay(j) ? 1u : 2u)) != 0)
        goto failed;
    if (m5_graph(j))
    {
        if (!split_delay(j))
            (void)agxw_g17_boot_m5_host_port_advance(j->boot, queue_ids[1]);
        (void)agxw_g17_boot_m5_host_port_advance(j->boot, queue_ids[0]);
    }
    {
        const uint64_t t = now(j);
        g->draw_counter = t;
        if (j->defer_doorbell && !split_delay(j))
        {
            j->doorbell_pending = 1u;
        }
        else if ((status = doorbell(j)) != 0)
        {
            goto failed;
        }
        j->submitted_generation = generation;
        inflight_push(j, generation,
                      split_delay(j) ? AGXW_G17_JOB_PHASE_TA : AGXW_G17_JOB_PHASE_DRAW, tag, t,
                      expect);
    }
    enter(j, AGXW_G17_JOB_STAGE_DRAW_POLL);
    return 0;

failed:
    j->defer_doorbell = 0u;
    j->doorbell_pending = 0u;
    fault(j);
    end_generation(j, g, status);
    for (uint32_t i = 0; i < j->inflight_count; i++)
    {
        const struct agxw_g17_job_inflight_entry *e =
            &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
        if (e->generation != 0u && e->generation != g->generation &&
            (e->phase == AGXW_G17_JOB_PHASE_TA || e->phase == AGXW_G17_JOB_PHASE_DRAW))
            end_generation(j, &j->generations[generation_slot(e->generation)], status);
    }
    inflight_clear(j);
    return status;
}

int agxw_g17_job_flush_doorbell(struct agxw_g17_job *j)
{
    int status;
    if (j == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    /* J715 (G16G): agx16 rings each job's doorbell when it posts it
     * (agxw_g16_job_submit*), so nothing is ever deferred; the J813 doorbell
     * below is not this GPU's. */
    if (j->boot != NULL && j->boot->config.g16 != NULL)
    {
        j->defer_doorbell = 0u;
        j->doorbell_pending = 0u;
        return 0;
    }
    if (j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_flush_doorbell(j);
    j->defer_doorbell = 0u;
    if (!j->doorbell_pending)
        return 0;
    j->doorbell_pending = 0u;
    if (j->faulted || j->boot == NULL || !j->boot->running || j->boot->faulted)
        return AGXW_G17_JOB_ERR_STATE;
    if ((status = doorbell(j)) != 0)
    {
        fault(j);
        for (uint32_t i = 0; i < j->inflight_count; i++)
        {
            const struct agxw_g17_job_inflight_entry *e =
                &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
            if (e->generation != 0u &&
                (e->phase == AGXW_G17_JOB_PHASE_TA || e->phase == AGXW_G17_JOB_PHASE_DRAW))
                end_generation(j, &j->generations[generation_slot(e->generation)], status);
        }
        inflight_clear(j);
        return status;
    }
    return 0;
}

void agxw_g17_job_set_barriers(struct agxw_g17_job *j, uint16_t vdm_barrier, uint16_t cdm_barrier)
{
    if (j == NULL)
        return;
    j->vdm_barrier = vdm_barrier;
    j->cdm_barrier = cdm_barrier;
    j->barriers_valid = 1u;
}

int agxw_g17_job_submit(struct agxw_g17_job *j, const void *command, size_t command_bytes,
                        uint64_t tag, const struct agxw_g17_job_expect *expect)
{
    return agxw_g17_job_submit_ex(j, command, command_bytes, NULL, tag, expect);
}

/* ---- Queue 12: compute (0.19.20.0, FAILURE-MODES-g17-compute.md N) ------------------------ */
/* m5/drm.rs compute admission, m5/live_boot.rs:447-513 (install, then
 * dispatch), m5/resources.rs:496-588 (outer record, retired-graphics gate),
 * through the WDK-free port core/agxw_agx3_compute.c. One compute generation
 * at a time, in the render's slot (inflight_generation): render and compute
 * never overlap and share the outer ring. */

#define CDM_TERMINATE UINT32_C(0x40000000)
#define CDM_SSTT_FLUSH UINT32_C(0x60024102)

static const uint64_t compute_object_bytes[6] = {
    AGXW_G17_COMPUTE_DESCRIPTOR_OBJECT_BYTES, AGXW_G17_COMPUTE_ENTRY_OBJECT_BYTES,
    AGXW_G17_COMPUTE_SIGNALS_OBJECT_BYTES, AGXW_G17_COMPUTE_GRAPH_OBJECT_BYTES,
    AGXW_G17_COMPUTE_LIST_OBJECT_BYTES, AGXW_G17_COMPUTE_DESC_RING_BYTES};
_Static_assert(AGXW_G17_COMPUTE_STORAGE_BYTES == COMPUTE_STORAGE_BYTES, "compute storage (F60)");
_Static_assert(AGXW_G17_COMPUTE_DOORBELL == DOORBELL, "compute rings the graphics doorbell");
_Static_assert(AGXW_G17_COMPUTE_OUTER_RECORD_BYTES == OUTER_RECORD, "outer record");
_Static_assert(AGXW_G17_COMPUTE_ENTRY == ENTRY_HIGH + 2u * ENTRY_BYTES &&
                   AGXW_G17_COMPUTE_ENTRY_LOW == ENTRY_LOW + 2u * ENTRY_BYTES,
               "queue 12's ring follows queues 10/11's (F50)");
_Static_assert(AGXW_G17_COMPUTE_GRAPH >= JOB_LIST + JOB_LIST_BYTES &&
                   AGXW_G17_COMPUTE_SIGNALS + AGXW_G17_COMPUTE_SIGNALS_OBJECT_BYTES <= JOB_HIGH &&
                   AGXW_G17_COMPUTE_DESC_RING + AGXW_G17_COMPUTE_DESC_RING_BYTES <= JOB_HIGH &&
                   AGXW_G17_COMPUTE_DESC_LOW >= JOB_LOW + JOB_BYTES &&
                   AGXW_G17_COMPUTE_DESC_RING_LOW + AGXW_G17_COMPUTE_DESC_RING_BYTES <= ENTRY_LOW,
               "queue-12 objects clear of the render job's (F50)");

static struct agxw_g17_job_memory *compute_memory(struct agxw_g17_job *j, unsigned i)
{
    struct agxw_g17_job_memory *m[6] = {&j->compute_descriptor, &j->compute_entry,
                                        &j->compute_signals,    &j->compute_graph,
                                        &j->compute_list,       &j->compute_desc_ring};
    return m[i];
}

static void compute_objects(struct agxw_g17_job *j, struct agxw_g17_compute_objects *o)
{
    o->descriptor = j->compute_descriptor.cpu;
    o->entry = j->compute_entry.cpu;
    o->signals = j->compute_signals.cpu;
    o->graph = j->compute_graph.cpu;
    o->list = j->compute_list.cpu;
    o->desc_ring = j->compute_desc_ring.cpu;
}

/* What M5GraphicsJob lends the compute owner (F93). */
static void compute_owner(const struct agxw_g17_job *j, struct agxw_g17_compute_owner *o)
{
    memset(o, 0, sizeof(*o));
    o->storage = j->compute.va;
    o->context_id = (uint8_t)j->context;
    o->usc_control = JOB_HIGH + USC;
    o->g17p_regs = job_is_g17p(j) ? 1u : 0u;
    o->m5_graph = m5_graph(j) ? 1u : 0u;
    o->num_clusters = job_num_clusters(j);
    o->cores_per_cluster = job_cores_per_cluster(j);
}

/* FirmwareDataView::queue_registration(12), as read_registration for 10/11 (F92).
 * Once queue 12 is installed, its immutable registration is cached so runtime
 * submits and service polls skip 6 uncached NC reads + DSB per call. */
static void compute_registration(struct agxw_g17_job *j, struct agxw_g17_compute_registration *r)
{
    if (j->compute_reg_valid)
    {
        *r = j->compute_reg_cached;
        return;
    }
    if (common26(j))
    {
        /* 26B123: as read_registration, on queue 12's control words. */
        const uint8_t *g = j->compute_graph.cpu;
        memset(r, 0, sizeof(*r));
        if (g != NULL)
        {
            const uint32_t header = get32(g, AGXW_G17_COMPUTE_CONTROL);
            const uint64_t bitmap = get64(g, AGXW_G17_COMPUTE_CONTROL + 0x12u);
            if ((header & 0xffu) != 0xffu && ((header >> 8) & 0xffu) != 0xffu &&
                ((header >> 16) & 0xffu) == 4u &&
                bitmap == (UINT64_C(1) << AGXW_G17_COMPUTE_QUEUE_ID))
            {
                j->c26.flags |= AGXW_G17_JOB_C26_COMPUTE_WITNESS | AGXW_G17_JOB_C26_SYNTH_COMPUTE;
                c26_scan(j, AGXW_G17_COMPUTE_QUEUE_ID, AGXW_G17_COMPUTE_ENTRY,
                         AGXW_G17_COMPUTE_ENTRY_LOW, AGXW_G17_COMPUTE_GRAPH + AGXW_G17_COMPUTE_CONTROL);
                r->slot[0] = 1u;
                r->slot[1] = AGXW_G17_COMPUTE_ENTRY;
                r->slot[2] = AGXW_G17_COMPUTE_ENTRY_LOW;
                r->slot[3] = UINT64_C(4) << 32;
                r->slot[4] = 2u;
                r->scheduler = AGXW_G17_COMPUTE_GRAPH + AGXW_G17_COMPUTE_CONTROL;
            }
        }
        barrier(j);
        return;
    }
    for (unsigned i = 0; i < 5u; i++)
        r->slot[i] = get64(j->gfx_data, REGISTRATION + AGXW_G17_COMPUTE_QUEUE_ID * 0x28u + i * 8u);
    r->scheduler = get64(j->gfx_data, SCHEDULER_POINTERS + AGXW_G17_COMPUTE_QUEUE_ID * 8u);
    barrier(j);
}

static uint64_t payload_le(const void *payload, size_t bytes, size_t at, unsigned width)
{
    const uint8_t *p = (const uint8_t *)payload;
    uint64_t v = 0;
    for (unsigned i = 0; p != NULL && i < width; i++)
        if (at + i < bytes)
            v |= (uint64_t)p[at + i] << (8u * i);
    return v;
}

void agxw_g17_job_compute_evidence(const struct agxw_g17_job *job, const void *payload,
                                   size_t bytes, uint32_t step, int32_t result, int32_t status,
                                   struct agxw_g17_job_refusal *out)
{
    if (out == NULL)
        return;
    out->status = result;
    out->translate_status = status;
    out->job_check = AGXW_G17_JOB_CHECK_COMPUTE;
    out->detail.step = step;
    out->mismatch = AGXW_G17_JOB_MISMATCH_NONE;
    out->mismatch_mask = 0;
    out->compared = 0;
    out->command[0] = payload_le(payload, bytes, 0x08u, 8u);
    out->command[1] = payload_le(payload, bytes, 0x10u, 8u);
    out->command[2] = payload_le(payload, bytes, 0x00u, 4u) | (payload_le(payload, bytes, 0x04u, 4u) << 32);
    out->retained[0] = job != NULL ? job->generation : 0u;
    out->retained[1] = job != NULL ? job->compute_generation : 0u;
    out->retained[2] = job != NULL ? job->outer_head : 0u;
    out->retained[3] = job != NULL ? job->compute_owner : 0u;
    out->retained[4] = 0;
}

/* The translator's view (translate_covers: client memory only, F86), with
 * the refused range kept in the evidence as the render translator keeps it. */
struct compute_space
{
    struct agxw_g17_job *job;
    struct agxw_g17_job_refusal *refusal;
};
static int compute_covers(void *context, uint64_t address, uint64_t size,
                          enum agxw_g17_gpu_access access)
{
    struct compute_space *s = (struct compute_space *)context;
    struct agxw_g17_translate_detail *d = &s->refusal->detail;
    const int ok = translate_covers(s->job, address, size, access);
    d->covers_calls++;
    if (!ok)
    {
        d->range_refused = 1;
        d->range_access = (uint32_t)access;
        d->range_address = address;
        d->range_size = size;
    }
    return ok;
}

/* Read up to `bytes` (4-aligned, <= 256) of client memory at `va`,
 * translated page by page through the job's VM and read by the platform. */
struct client_word_reader {
    struct agxw_g17_job *job;
    uint64_t base;
    uint64_t total_bytes;
    uint64_t buf_off;
    uint32_t buf_len;
    uint8_t *buf;
    size_t buf_cap;
};

static int client_reader_fill(struct client_word_reader *r, uint64_t off)
{
    uint64_t remain = r->total_bytes - off;
    uint32_t want = remain < r->buf_cap ? (uint32_t)remain : (uint32_t)r->buf_cap;
    uint32_t done = 0;

    if (r->job->ops.read_physical == NULL || r->job->vm == NULL || (want & 3u) != 0u)
        return -1;
    while (done < want)
    {
        const uint64_t at = r->base + off + done;
        const uint64_t page = at & ~(PAGE - 1u);
        const uint32_t page_off = (uint32_t)(at - page);
        const uint32_t n =
            (uint32_t)PAGE - page_off < want - done ? (uint32_t)PAGE - page_off : want - done;
        uint64_t pa = 0, pte = 0;
        if (agxw_kernel_uat_translate(r->job->vm, page, &pa, &pte) != 0 ||
            r->job->ops.read_physical(r->job->ops.context, (pa & ~(PAGE - 1u)) + page_off,
                                      r->buf + done, n) != 0)
            return -1;
        done += n;
    }
    r->buf_off = off;
    r->buf_len = want;
    return 0;
}

static int client_reader_get_u32(struct client_word_reader *r, uint64_t off, uint32_t *out)
{
    if (off + 4u > r->total_bytes)
        return -1;
    if (off < r->buf_off || off + 4u > r->buf_off + r->buf_len)
    {
        if (client_reader_fill(r, off) != 0)
            return -1;
    }
    *out = get32(r->buf, (size_t)(off - r->buf_off));
    return 0;
}

/* N2: a G17G CDM barrier (agx3_cdm_barrier_word: 0x60000160 with flag bits
 * 12, 11, 10, 1 and the optional memory flush, bits 4:2). */
static int cdm_barrier(uint32_t w)
{
    return (w & ~UINT32_C(0x00001c1e)) == UINT32_C(0x60000160);
}

/* N2: Mesa's M5 direct launch (40 bytes). Word 0: block type Launch and mode
 * Direct (bits 31:27 zero; the indirect forms set bit 27 or 28). Word 3: the
 * program pointer's control word, 0x40000000 | VA[47:40]. Words 7-9: local
 * sizes 1..0x7ff. The index of the first word that is not, else -1. */
static int cdm_direct_launch_bad(const uint32_t w[10])
{
    if ((w[0] >> 27) != 0u)
        return 0;
    if ((w[3] & UINT32_C(0xbfffff00)) != 0u || (w[3] & UINT32_C(0x40000000)) == 0u)
        return 3;
    for (int i = 7; i < 10; i++)
        if (w[i] == 0u || w[i] > 0x7ffu)
            return i;
    return -1;
}

/* M5 indirect launches (agx3_compute_program_core.c):
 *   Indirect local  (24 B = 6 dwords): word0 bits 31:27 == 2 (0x10000000)
 *   Indirect groups (36 B = 9 dwords): word0 bits 31:27 == 1 (0x08000000),
 *                                      words 6..8 = local sizes 1..0x7ff.
 * Words 4..5 carry the 4-aligned nonzero grid VA (hi32, lo32). */
static int cdm_indirect_launch_bad(const uint32_t *w, int has_local_sizes)
{
    uint64_t grid_va;
    if ((w[3] & UINT32_C(0xbfffff00)) != 0u || (w[3] & UINT32_C(0x40000000)) == 0u)
        return 3;
    grid_va = ((uint64_t)w[4] << 32) | (uint64_t)w[5];
    if (grid_va == 0u || grid_va >= (UINT64_C(1) << 48) || (grid_va & 3u) != 0u)
        return 4;
    if (has_local_sizes)
    {
        for (int i = 6; i < 9; i++)
            if (w[i] == 0u || w[i] > 0x7ffu)
                return i;
    }
    return -1;
}

/* Linear multi-dispatch M5 CDM stream validation (up to 64 KiB):
 * one or more valid packets (direct launch 40 B, indirect local 24 B,
 * indirect groups 36 B, CDM barrier 4 B, or SSTT flush 4 B), ending with
 * CDM_TERMINATE (4 B) at end - 4. Stream links and unknown opcodes remain
 * refused before anything is published. */
static int stream_words(struct agxw_g17_job *j, uint64_t base, uint64_t end, uint32_t *index,
                        uint32_t *word)
{
    struct client_word_reader reader;
    const uint64_t bytes = end - base;
    uint64_t off = 0;
    uint32_t term = 0;

    *index = 0;
    *word = 0;
    if (bytes < AGXW_G17_JOB_COMPUTE_STREAM_FLUSH || bytes > AGXW_G17_M5_COMPUTE_STREAM_BYTES ||
        (bytes & 3u) != 0u)
        return AGXW_G17_JOB_COMPUTE_WORDS_SHAPE;

    memset(&reader, 0, sizeof(reader));
    reader.job = j;
    reader.base = base;
    reader.total_bytes = bytes;
    reader.buf = j->word_scan_buf;
    reader.buf_cap = sizeof(j->word_scan_buf);

    while (off < bytes - 4u)
    {
        uint32_t w[10];
        uint32_t w0 = 0;
        if (client_reader_get_u32(&reader, off, &w0) != 0)
            return AGXW_G17_JOB_COMPUTE_WORDS_UNREADABLE;
        if (cdm_barrier(w0) || w0 == CDM_SSTT_FLUSH)
        {
            off += 4u;
            continue;
        }
        if ((w0 >> 27) == 0u)
        {
            int bad;
            if (off + 40u > bytes - 4u)
                return AGXW_G17_JOB_COMPUTE_WORDS_SHAPE;
            w[0] = w0;
            for (uint32_t i = 1u; i < 10u; i++)
                if (client_reader_get_u32(&reader, off + (uint64_t)i * 4u, &w[i]) != 0)
                    return AGXW_G17_JOB_COMPUTE_WORDS_UNREADABLE;
            bad = cdm_direct_launch_bad(w);
            if (bad >= 0)
            {
                *index = (uint32_t)(off / 4u) + (uint32_t)bad;
                *word = w[bad];
                return AGXW_G17_JOB_COMPUTE_WORDS_BAD | (*index & 0xffu);
            }
            off += 40u;
            continue;
        }
        if ((w0 & UINT32_C(0xf8000000)) == UINT32_C(0x10000000))
        {
            int bad;
            if (off + 24u > bytes - 4u)
                return AGXW_G17_JOB_COMPUTE_WORDS_SHAPE;
            w[0] = w0;
            for (uint32_t i = 1u; i < 6u; i++)
                if (client_reader_get_u32(&reader, off + (uint64_t)i * 4u, &w[i]) != 0)
                    return AGXW_G17_JOB_COMPUTE_WORDS_UNREADABLE;
            bad = cdm_indirect_launch_bad(w, 0);
            if (bad >= 0)
            {
                *index = (uint32_t)(off / 4u) + (uint32_t)bad;
                *word = w[bad];
                return AGXW_G17_JOB_COMPUTE_WORDS_BAD | (*index & 0xffu);
            }
            off += 24u;
            continue;
        }
        if ((w0 & UINT32_C(0xf8000000)) == UINT32_C(0x08000000))
        {
            int bad;
            if (off + 36u > bytes - 4u)
                return AGXW_G17_JOB_COMPUTE_WORDS_SHAPE;
            w[0] = w0;
            for (uint32_t i = 1u; i < 9u; i++)
                if (client_reader_get_u32(&reader, off + (uint64_t)i * 4u, &w[i]) != 0)
                    return AGXW_G17_JOB_COMPUTE_WORDS_UNREADABLE;
            bad = cdm_indirect_launch_bad(w, 1);
            if (bad >= 0)
            {
                *index = (uint32_t)(off / 4u) + (uint32_t)bad;
                *word = w[bad];
                return AGXW_G17_JOB_COMPUTE_WORDS_BAD | (*index & 0xffu);
            }
            off += 36u;
            continue;
        }
        *index = (uint32_t)(off / 4u);
        *word = w0;
        return AGXW_G17_JOB_COMPUTE_WORDS_BAD | (*index & 0xffu);
    }

    if (client_reader_get_u32(&reader, bytes - 4u, &term) != 0)
        return AGXW_G17_JOB_COMPUTE_WORDS_UNREADABLE;
    if (term != CDM_TERMINATE)
    {
        *index = (uint32_t)((bytes - 4u) / 4u);
        *word = term;
        return AGXW_G17_JOB_COMPUTE_WORDS_BAD | (*index & 0xffu);
    }
    return 0;
}

/* drm.rs's compute path (agxw_g17_translate_compute: parse, prior,
 * admission, translate) then the stream words. Reads only; `r` is the
 * evidence (cleared first), `out` written only on success. */
static int check_compute(struct agxw_g17_job *j, const void *payload, size_t bytes,
                         struct agxw_g17_job_refusal *r, struct agxw_g17_translated_compute *out)
{
    struct compute_space s = {j, r};
    const struct agxw_g17_translate_space space = {&s, compute_covers, USC_EXEC_BASE, DRIVER_BASE,
                                                   USER_END};
    struct agxw_g17_translated_compute t;
    uint32_t step, index = 0, word = 0;
    int status, result;

    memset(r, 0, sizeof(*r));
    status = agxw_g17_translate_compute((const uint8_t *)payload, bytes, NULL, &space, &t);
    if (status == AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED || status == AGXW_G17_TRANSLATE_PAYLOAD_TAIL)
        step = AGXW_G17_JOB_COMPUTE_STEP_PARSE, result = AGXW_G17_JOB_ERR_TRANSLATE;
    else if (status == AGXW_G17_TRANSLATE_PRIOR_REFUSED)
        step = AGXW_G17_JOB_COMPUTE_STEP_PRIOR, result = AGXW_G17_JOB_ERR_UNSUPPORTED;
    else if (status == AGXW_G17_COMPUTE_PROFILE_REFUSED || status == AGXW_G17_COMPUTE_STREAM_REFUSED)
        step = AGXW_G17_JOB_COMPUTE_STEP_ADMIT, result = AGXW_G17_JOB_ERR_UNSUPPORTED;
    else if (status != 0)
        step = AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE, result = AGXW_G17_JOB_ERR_TRANSLATE;
    else if ((status = stream_words(j, t.control_stream_base, t.control_stream_end, &index,
                                    &word)) != 0)
    {
        step = AGXW_G17_JOB_COMPUTE_STEP_WORDS;
        result = status == AGXW_G17_JOB_COMPUTE_WORDS_UNREADABLE ? AGXW_G17_JOB_ERR_TRANSLATE
                                                                 : AGXW_G17_JOB_ERR_UNSUPPORTED;
    }
    else
    {
        *out = t;
        return 0;
    }
    agxw_g17_job_compute_evidence(j, payload, bytes, step, result, status, r);
    if (step == AGXW_G17_JOB_COMPUTE_STEP_WORDS)
    {
        r->command[3] = (uint64_t)index * 4u;
        r->command[4] = word;
    }
    return result;
}

int agxw_g17_job_check_compute(struct agxw_g17_job *j, const void *payload, size_t bytes)
{
    return agxw_g17_job_check_compute_vm(j, j != NULL ? j->vm : NULL, payload, bytes);
}

int agxw_g17_job_check_compute_vm(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper,
                                  const void *payload, size_t bytes)
{
    struct agxw_g17_translated_compute t;
    struct agxw_kernel_uat_mapper *saved;
    int status;
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_check_compute_vm(j, mapper, payload, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_check_compute_vm(j, mapper, payload, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_check_compute_vm(j, mapper, payload, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_check_compute_vm(j, mapper, payload, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_check_compute_vm(j, mapper, payload, bytes);
    if (j == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    clear_prepared_command(j);
    memset(&j->refusal, 0, sizeof(j->refusal));
    if (!j->published || j->faulted || mapper == NULL || !mapper->configured ||
        mapper->geometry_id != 1u)
        return AGXW_G17_JOB_ERR_STATE;
    saved = j->vm;
    j->vm = mapper;
    status = check_compute(j, payload, bytes, &j->refusal, &t);
    j->vm = saved;
    if (status == 0 && mapper == saved)
    {
        j->compute_command = t;
        j->compute_prepared_valid = 1;
        j->compute_prepared_payload = payload;
        j->compute_prepared_bytes = bytes;
        j->compute_prepared_vm = mapper;
        j->compute_prepared = t;
    }
    return status;
}

int agxw_g17_job_check_render_vm(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper,
                                 const void *payload, size_t bytes)
{
    struct agxw_kernel_uat_mapper *saved;
    uint32_t saved_stage;
    int32_t saved_status;
    uint64_t saved_detail;
    int status;
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_check_render_vm(j, mapper, payload, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_check_render_vm(j, mapper, payload, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_check_render_vm(j, mapper, payload, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_check_render_vm(j, mapper, payload, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_check_render_vm(j, mapper, payload, bytes);
    if (j == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    clear_prepared_command(j);
    memset(&j->refusal, 0, sizeof(j->refusal));
    if (!j->published || j->faulted || mapper == NULL || !mapper->configured ||
        mapper->geometry_id != 1u)
        return AGXW_G17_JOB_ERR_STATE;
    saved = j->vm;
    saved_stage = j->trace.failed_stage;
    saved_status = j->trace.status;
    saved_detail = j->trace.detail;
    j->vm = mapper;
    status = check_command(j, payload, bytes, 0, &j->refusal);
    j->vm = saved;
    j->trace.failed_stage = saved_stage;
    j->trace.status = saved_status;
    j->trace.detail = saved_detail;
    if (status == 0 && mapper == j->vm && j->graphics_ready && j->inflight_count > 0u)
    {
        j->checked_command = payload;
        j->checked_bytes = bytes;
        j->checked_vm = mapper;
        j->checked_valid = 1;
    }
    return status;
}

/* Outer consumers and producer [63:40], queue-12 counters [39:16] (low
 * bytes), completion: submitted [15:12], completed [11:8], linked [7], stamp
 * of the generation in flight [6], stamp bit 12 [5], installed [4], phase
 * [3:0]. The failure detail of every compute fault (F106). */
static uint64_t compute_progress(struct agxw_g17_job *j)
{
    struct agxw_g17_compute_registration reg;
    struct agxw_g17_compute_completion c;
    struct agxw_g17_compute_objects o;
    uint32_t outer[3], counters[3];
    uint64_t d = 0;
    read_outer(j, outer);
    for (unsigned i = 0; i < 3u; i++)
        d |= (uint64_t)(outer[i] & 0xffu) << (56u - 8u * i);
    compute_objects(j, &o);
    if (o.descriptor == NULL || o.entry == NULL || o.signals == NULL || o.graph == NULL ||
        o.list == NULL)
        return d | (j->inflight_phase & 0xfu);
    compute_registration(j, &reg);
    agxw_g17_compute_counters(o.graph, counters);
    agxw_g17_compute_read_completion(&o, j->boot->signalled, &c);
    for (unsigned i = 0; i < 3u; i++)
        d |= (uint64_t)(counters[i] & 0xffu) << (32u - 8u * i);
    d |= (uint64_t)(c.submitted & 0xfu) << 12;
    d |= (uint64_t)(c.completed & 0xfu) << 8;
    d |= (uint64_t)(c.linked != 0u) << 7;
    d |= (uint64_t)(c.stamp != 0u && c.stamp == j->inflight_generation * 0x100u) << 6;
    d |= (uint64_t)((c.signalled[0] >> AGXW_G17_COMPUTE_QUEUE_ID) & 1u) << 5;
    d |= (uint64_t)(agxw_g17_compute_installed(o.graph, &reg) != 0) << 4;
    return d | (j->inflight_phase & 0xfu);
}

/* A refusal before any queue-12 write, with its evidence. */
static int compute_refused(struct agxw_g17_job *j, const void *payload, size_t bytes, uint32_t step,
                           int32_t status, int result)
{
    agxw_g17_job_compute_evidence(j, payload, bytes, step, result, status, &j->refusal);
    return result;
}

/* Items 72-74 for a compute: fault (both CPUs stopped, everything kept), terminal. */
static int compute_failed(struct agxw_g17_job *j, int status)
{
    j->compute_reg_valid = 0;
    fault(j);
    for (uint32_t i = 0; i < j->inflight_count; i++)
    {
        const struct agxw_g17_job_inflight_entry *e =
            &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
        if (e->generation != 0u &&
            (e->phase == AGXW_G17_JOB_PHASE_TA || e->phase == AGXW_G17_JOB_PHASE_DRAW))
            end_generation(j, &j->generations[generation_slot(e->generation)], status);
    }
    inflight_clear(j);
    return status;
}

/* F90: the five objects, before anything is mapped. A refusal keeps what was
 * allocated (never freed) and the next attempt allocates only the rest; it
 * leaves no failure in the trace (the session continues). */
static int compute_allocate(struct agxw_g17_job *j)
{
    const uint32_t saved_stage = j->trace.failed_stage;
    const int32_t saved_status = j->trace.status;
    const uint64_t saved_detail = j->trace.detail;
    int status = 0;
    for (unsigned i = 0; i < 6u && status == 0; i++)
    {
        struct agxw_g17_job_memory *m = compute_memory(j, i);
        if (m->cpu != NULL)
            continue;
        if ((status = allocate(j, AGXW_G17_JOB_MEM_KERNEL, compute_object_bytes[i], m)) != 0)
            memset(m, 0, sizeof(*m)); /* whatever came back is kept by the platform, unused */
    }
    j->trace.failed_stage = saved_stage;
    j->trace.status = saved_status;
    j->trace.detail = saved_detail;
    return status;
}

/* F91: MappedObject::new_wc_at / map_alias_at for the six objects, every
 * leaf verified, all aliases on the same pages, then the lower-root TLBI. */
static int compute_map(struct agxw_g17_job *j)
{
    struct agxw_kernel_uat_mapper *kernel = &j->boot->mapper;
    int status;
    j->compute_owner = 1; /* from the first leaf on: one owner per boot */
    if ((status = map_kernel(j, AGXW_G17_COMPUTE_DESC, &j->compute_descriptor, &prot_fw_shared_rw)) != 0 ||
        (status = map_kernel(j, AGXW_G17_COMPUTE_DESC_LOW, &j->compute_descriptor, &prot_lower_rw)) != 0 ||
        (status = same_backing(j, kernel, AGXW_G17_COMPUTE_DESC, kernel, AGXW_G17_COMPUTE_DESC_LOW,
                               AGXW_G17_COMPUTE_DESCRIPTOR_OBJECT_BYTES)) != 0 ||
        (status = map_kernel(j, AGXW_G17_COMPUTE_DESC_RING, &j->compute_desc_ring, &prot_fw_shared_rw)) != 0 ||
        (status = map_kernel(j, AGXW_G17_COMPUTE_DESC_RING_LOW, &j->compute_desc_ring, &prot_lower_rw)) != 0 ||
        (status = same_backing(j, kernel, AGXW_G17_COMPUTE_DESC_RING, kernel,
                               AGXW_G17_COMPUTE_DESC_RING_LOW,
                               AGXW_G17_COMPUTE_DESC_RING_BYTES)) != 0 ||
        (status = map_kernel(j, AGXW_G17_COMPUTE_ENTRY, &j->compute_entry, &prot_fw_shared_rw)) != 0 ||
        (status = map_kernel(j, AGXW_G17_COMPUTE_ENTRY_LOW, &j->compute_entry, &prot_lower_rw)) != 0 ||
        (status = same_backing(j, kernel, AGXW_G17_COMPUTE_ENTRY, kernel, AGXW_G17_COMPUTE_ENTRY_LOW,
                               AGXW_G17_COMPUTE_ENTRY_OBJECT_BYTES)) != 0 ||
        (status = map_kernel(j, AGXW_G17_COMPUTE_SIGNALS, &j->compute_signals, &prot_fw_shared_rw)) != 0 ||
        (status = map_kernel(j, AGXW_G17_COMPUTE_GRAPH, &j->compute_graph, &prot_fw_shared_rw)) != 0 ||
        (status = map_kernel(j, AGXW_G17_COMPUTE_LIST, &j->compute_list, &prot_fw_shared_rw)) != 0)
        return status;
    agxw_g17_boot_invalidate(j->boot);
    barrier(j);
    return 0;
}

/* publish_record_range for queue 12 (F95, F96): one record at the shared
 * outer head (every consumer there first when solo, or outer ring free room
 * verified when pipelined), then the producer. It advances j->outer_head,
 * which render's completion compares the consumers with. */
static int publish_compute_record(struct agxw_g17_job *j, uint8_t dispatch, uint32_t generation,
                                  int pipelined)
{
    uint8_t *shared = cluster(j, AGXW_G17_SHARED_CLUSTER), *p = cluster(j, AGXW_G17_PRIVATE_CLUSTER);
    uint8_t record[AGXW_G17_COMPUTE_OUTER_RECORD_BYTES];
    const uint32_t index = j->outer_head;
    uint32_t outer[3];
    read_outer(j, outer);
    if (index >= OUTER_RECORDS)
        return fail(j, AGXW_G17_JOB_ERR_BUSY, ((uint64_t)index << 32) | outer[0]);
    if (!pipelined)
    {
        if (!same3(outer, index))
            return fail(j, AGXW_G17_JOB_ERR_BUSY, ((uint64_t)index << 32) | outer[0]);
    }
    else
    {
        const uint32_t used0 = (index - outer[0]) & (OUTER_RECORDS - 1u);
        const uint32_t used1 = (index - outer[1]) & (OUTER_RECORDS - 1u);
        if (outer[0] >= OUTER_RECORDS || outer[1] >= OUTER_RECORDS || outer[2] != index ||
            used0 + 1u >= OUTER_RECORDS || used1 + 1u >= OUTER_RECORDS)
            return fail(j, AGXW_G17_JOB_ERR_BUSY, ((uint64_t)index << 32) | outer[0]);
    }
    if (agxw_g17_compute_outer_record(dispatch, generation, record) != 0)
        return fail(j, AGXW_G17_JOB_ERR_ENCODE, 0xc0e00000u | (generation & 0xffffu));
    for (unsigned i = 0; i < OUTER_RECORD; i++)
        put8(shared, outer_ring(j) + (size_t)index * OUTER_RECORD + i, record[i]);
    barrier(j);
    put32(p, OUTER_STATE + 2u * OUTER_SPACING, (index + 1u) % OUTER_RECORDS);
    j->outer_head = (index + 1u) % OUTER_RECORDS;
    j->trace.outer_head = j->outer_head;
    barrier(j);
    return 0;
}

/* publish_dispatch (F97): when solo, clear the stale queue-12 notification
 * (render's bits 10/11 kept); when pipelined, keep bit 12 intact so an
 * earlier in-flight generation's completion notification is never lost. */
static int compute_dispatch_ex(struct agxw_g17_job *j, uint32_t generation, int pipelined,
                               uint64_t *since_out)
{
    struct agxw_g17_compute_registration reg;
    uint64_t t_since;
    int status;
    enter(j, AGXW_G17_JOB_STAGE_COMPUTE_DISPATCH);
    compute_registration(j, &reg);
    if (inflight_count_phase(j, AGXW_G17_JOB_PHASE_COMPUTE) == 0u)
    {
        j->boot->signalled[AGXW_G17_COMPUTE_QUEUE_ID / 64u] &=
            ~(UINT64_C(1) << (AGXW_G17_COMPUTE_QUEUE_ID % 64u));
    }
    if (agxw_g17_compute_publish_dispatch_ex(j->compute_graph.cpu, generation, pipelined, &reg) !=
        0)
        return fail(j, AGXW_G17_JOB_ERR_BUSY, compute_progress(j));
    barrier(j);
    if ((status = publish_compute_record(j, 1, generation, pipelined)) != 0)
        return status;
    if (m5_graph(j))
        (void)agxw_g17_boot_m5_host_port_compute(j->boot, AGXW_G17_COMPUTE_QUEUE_ID,
                                                 AGXW_G17_COMPUTE_ENTRY_LOW, 2u,
                                                 generation == 1u ? 1 : 0);
    if (j->defer_doorbell)
    {
        j->doorbell_pending = 1u;
    }
    else if ((status = doorbell(j)) != 0)
        return status;
    t_since = now(j);
    if (since_out != NULL)
        *since_out = t_since;
    if (!pipelined)
    {
        if (j->inflight_count != 0u)
        {
            j->inflight[j->inflight_head].phase = AGXW_G17_JOB_PHASE_COMPUTE;
            j->inflight[j->inflight_head].since = t_since;
        }
        j->inflight_phase = AGXW_G17_JOB_PHASE_COMPUTE;
        j->compute_polls = 0;
        j->compute_since = t_since;
    }
    enter(j, AGXW_G17_JOB_STAGE_COMPUTE_POLL);
    return 0;
}

int agxw_g17_job_submit_compute_ex(struct agxw_g17_job *j, const void *payload, size_t bytes,
                                   const struct agxw_g17_compute_resource_plan *resource_plan,
                                   uint64_t tag)
{
    struct agxw_g17_translated_compute t;
    struct agxw_g17_compute_registration reg;
    struct agxw_g17_compute_owner owner;
    struct agxw_g17_compute_objects objects;
    uint32_t generation = 0, slot = 0, counters[3], phase = AGXW_G17_JOB_PHASE_NONE;
    uint64_t dispatch_since = 0u;
    int status, e, pipelined;

    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_submit_compute(j, payload, bytes, tag);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_submit_compute(j, payload, bytes, tag);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_submit_compute(j, payload, bytes, tag);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_submit_compute(j, payload, bytes, tag);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_submit_compute(j, payload, bytes, tag);
    if (j == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if ((status = recover_idle(j)) != 0)
        return status;
    pipelined = j->inflight_count > 0u;
    {
        const int reuse = j->compute_prepared_valid && j->compute_prepared_payload == payload &&
                          j->compute_prepared_bytes == bytes && j->compute_prepared_vm == j->vm;
        struct agxw_g17_translated_compute cached = j->compute_prepared;
        clear_prepared_command(j);
        memset(&j->refusal, 0, sizeof(j->refusal));
        if (pipelined)
        {
            if (!agxw_g17_job_can_pipeline_compute(j))
                return AGXW_G17_JOB_ERR_STATE;
        }
        else
        {
            /* A live, published job with nothing in flight, in the VM TTBAT names (items 71, 79). */
            if (!j->published || j->faulted || j->boot == NULL || !j->boot->running ||
                j->boot->faulted || j->inflight_count != 0u || j->inflight_generation != 0u ||
                (j->external_vm && !ttbat_names_vm(j)))
                return AGXW_G17_JOB_ERR_STATE;
        }
        /* drm.rs, then the stream words: nothing written on refusal. */
        if (reuse)
            t = cached;
        else if ((status = check_compute(j, payload, bytes, &j->refusal, &t)) != 0)
            return status;
    }
    if (resource_plan != NULL && resource_plan->valid)
        t.resource_plan = *resource_plan;
    j->compute_command = t;

    if (pipelined)
    {
        generation = j->compute_submitted_generation + 1u;
        slot = compute_pipeline_slot(j, generation);
        compute_registration(j, &reg);
        if (!agxw_g17_compute_installed(j->compute_graph.cpu, &reg))
            return AGXW_G17_JOB_ERR_BUSY;
    }
    else
    {
        /* live_boot.rs:449-455, resources.rs:501-503 (F87). */
        e = agxw_g17_compute_session_admit(
            1u, (uint8_t)(j->boot->roles[0].crashed || j->boot->roles[1].crashed),
            j->common_ready, j->compute_generation, (uint8_t)j->compute_owner,
            j->outer_head, &generation);
        if (e != 0)
            return compute_refused(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_SESSION,
                                   AGXW_G17_JOB_COMPUTE_SESSION | e,
                                   e == AGXW_G17_COMPUTE_EBUSY ? AGXW_G17_JOB_ERR_BUSY
                                                               : AGXW_G17_JOB_ERR_UNSUPPORTED);
        /* Every installed queue must have genuinely retired. */
        if (!owner_retired(j))
            return AGXW_G17_JOB_ERR_BUSY;
        compute_registration(j, &reg);
        if (generation == 1u)
        {
            /* M5ApplicationCompute::new before its allocations (F89). */
            if ((e = agxw_g17_compute_install_check(&t, &reg)) != 0)
                return compute_refused(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_SESSION,
                                       AGXW_G17_JOB_COMPUTE_INSTALL | e,
                                       e == AGXW_G17_COMPUTE_EBUSY ? AGXW_G17_JOB_ERR_BUSY
                                                                   : AGXW_G17_JOB_ERR_UNSUPPORTED);
            if ((status = compute_allocate(j)) != 0)
                return status;
            slot = 0u;
        }
        else
        {
            /* prepare_next_dispatch's own gate, read-only (F101). */
            agxw_g17_compute_counters(j->compute_graph.cpu, counters);
            if (!same3(counters, agxw_g17_compute_pointer_head(generation - 1u)) ||
                !agxw_g17_compute_installed(j->compute_graph.cpu, &reg))
                return AGXW_G17_JOB_ERR_BUSY;
            slot = compute_pipeline_slot(j, generation);
        }
    }

    /* From the first queue-12 write on, failures fault (device lost). */
    compute_owner(j, &owner);
    j->compute_submits++;
    count_submission(j, 0);
    if (generation == 1u)
    {
        enter(j, AGXW_G17_JOB_STAGE_COMPUTE_INSTALL);
        if ((status = compute_map(j)) != 0)
            return compute_failed(j, status);
        compute_objects(j, &objects);
        if ((e = agxw_g17_compute_install_encode(&objects, &owner, &t)) != 0)
            return compute_failed(j, fail(j, AGXW_G17_JOB_ERR_ENCODE, 0xc12e0000u | (uint32_t)e));
        barrier(j);
        /* publish_application_compute's owner gate (F94), then the install record. */
        if (agxw_g17_compute_install_record_ready(objects.graph) != 0)
            return compute_failed(j, fail(j, AGXW_G17_JOB_ERR_BUSY, compute_progress(j)));
        if ((status = publish_compute_record(j, 0, 0, 0)) != 0 || (status = doorbell(j)) != 0)
            return compute_failed(j, status);
        phase = AGXW_G17_JOB_PHASE_COMPUTE_INSTALL;
        j->compute_polls = 0;
        dispatch_since = now(j);
        j->compute_since = dispatch_since;
        j->compute_submitted_generation = 1u;
        enter(j, AGXW_G17_JOB_STAGE_COMPUTE_INSTALL_POLL);
    }
    else
    {
        const uint32_t wait_frag_gen =
            pipelined ? inflight_latest_gen(j, AGXW_G17_JOB_PHASE_DRAW) : 0u;
        enter(j, AGXW_G17_JOB_STAGE_COMPUTE_DISPATCH);
        compute_objects(j, &objects);
        if ((e = agxw_g17_compute_stage_slot_wait(&objects, &owner, &t, generation, slot, pipelined,
                                                  wait_frag_gen, &reg,
                                                  j->compute_desc_staging)) != 0)
            return compute_failed(
                j, fail(j, e == AGXW_G17_COMPUTE_EBUSY ? AGXW_G17_JOB_ERR_BUSY : AGXW_G17_JOB_ERR_ENCODE,
                        ((uint64_t)generation << 32) | 0xc5700000u | (uint32_t)e));
        barrier(j);
        if ((status = compute_dispatch_ex(j, generation, pipelined, &dispatch_since)) != 0)
            return compute_failed(j, status);
        j->compute_submitted_generation = generation;
        phase = AGXW_G17_JOB_PHASE_COMPUTE;
    }
    inflight_push(j, generation, phase, tag, dispatch_since, NULL);
    return 0;
}

int agxw_g17_job_submit_compute(struct agxw_g17_job *j, const void *payload, size_t bytes,
                                uint64_t tag)
{
    return agxw_g17_job_submit_compute_ex(j, payload, bytes, NULL, tag);
}

/* A zero graphics generation means absent graphics, never synthetic completion. */
static int owner_retired(struct agxw_g17_job *j)
{
    struct agxw_g17_compute_objects o;
    struct agxw_g17_compute_registration reg;
    uint32_t slot;
    int done = 0;
    if (!retired(j, j->generation))
        return 0;
    if (!j->compute_owner)
        return j->compute_generation == 0u;
    if (!j->compute_installed || j->compute_generation == 0u)
        return 0;
    compute_objects(j, &o);
    compute_registration(j, &reg);
    if (reset_ended(j->recovery.compute_first, j->recovery.compute_last, j->compute_generation))
    {
        uint32_t counters[3];
        agxw_g17_compute_counters(o.graph, counters);
        return same3(counters, agxw_g17_compute_pointer_head(j->compute_generation)) &&
               agxw_g17_compute_installed(o.graph, &reg);
    }
    slot = compute_pipeline_slot(j, j->compute_generation);
    return agxw_g17_compute_installed(o.graph, &reg) &&
           agxw_g17_compute_complete_slot(&o, j->boot->signalled, j->compute_generation, slot, 0,
                                          &done) == 0 &&
           done;
}

/* The phase's budget from its doorbell: the counter at the boot's admitted
 * rate (COUNTER-RATE-FAILURES.md), else 1 ms per call. */
static int compute_expired_at(const struct agxw_g17_job *j, uint64_t since, uint32_t polls,
                              uint32_t budget_ms)
{
    if (j->boot->ops.counter != NULL)
        return now(j) - since >
               (uint64_t)budget_ms * 1000u * j->boot->ticks_per_us;
    return polls > budget_ms;
}

/* live_boot.rs: the install retires on the outer consumers, counters [1, 1, 1]
 * and installed() (F98), then the dispatch is published; the dispatch
 * retires on the outer consumers and complete(g) (F99), or per-slot when
 * pipelined behind newer in-flight compute generations. */
/* A service call's poll. A halt the firmware can recover from is no failure:
 * `*halted`, and the caller first retires what finished before it. */
static int service_poll(struct agxw_g17_job *j, int *halted)
{
    const int status = agxw_g17_boot_poll(j->boot);
    *halted = status == AGXW_G17_BOOT_ERR_REPORT && !j->boot->faulted &&
              agxw_g17_boot_recovery_pending(j->boot);
    return *halted ? 0 : status;
}

static int service_compute(struct agxw_g17_job *j, uint64_t *tag)
{
    struct agxw_g17_job_inflight_entry *e = &j->inflight[j->inflight_head];
    const uint32_t generation = e->generation;
    const uint32_t slot = compute_pipeline_slot(j, generation);
    const int install = e->phase == AGXW_G17_JOB_PHASE_COMPUTE_INSTALL;
    const int pipelined = j->inflight_count > 1u;
    struct agxw_g17_compute_registration reg;
    struct agxw_g17_compute_objects objects;
    uint32_t outer[3], counters[3];
    int status, halted, done = 0;

    if (e->polls != UINT32_MAX)
        e->polls++;
    j->inflight_polls++;
    j->compute_polls++;
    if ((status = service_poll(j, &halted)) != 0)
        return compute_failed(j, fail(j, AGXW_G17_JOB_ERR_FIRMWARE, (uint64_t)(int64_t)status));
    if (halted && install) /* queue 12 is not registered yet: no target to restart it at */
        return compute_failed(j, fail(j, AGXW_G17_JOB_ERR_FIRMWARE,
                                      (uint64_t)(int64_t)AGXW_G17_BOOT_ERR_REPORT));
    read_outer(j, outer);
    compute_registration(j, &reg);
    compute_objects(j, &objects);
    if (install)
    {
        agxw_g17_compute_counters(objects.graph, counters);
        if (same3(outer, j->outer_head) && same3(counters, 1u) &&
            agxw_g17_compute_installed(objects.graph, &reg))
        {
            j->compute_installed = 1;
            j->compute_reg_cached = reg;
            j->compute_reg_valid = 1;
            if ((status = compute_dispatch_ex(j, generation, 0, NULL)) != 0)
                return compute_failed(j, status);
            return AGXW_G17_JOB_SERVICE_PENDING;
        }
    }
    else
    {
        if (agxw_g17_compute_complete_slot(&objects, j->boot->signalled, generation, slot,
                                           pipelined, &done) != 0)
            return compute_failed(j, fail(j, AGXW_G17_JOB_ERR_STATE, generation));
        if ((pipelined || same3(outer, j->outer_head)) && done)
        {
            j->compute_generation = generation;
            j->compute_retired++;
            *tag = e->tag;
            inflight_pop(j);
            if (j->inflight_count == 0u)
                enter(j, AGXW_G17_JOB_STAGE_COMPUTE_DONE);
            return AGXW_G17_JOB_SERVICE_RETIRED;
        }
    }
    if (halted)
        return AGXW_G17_JOB_ERR_HALTED;
    if (compute_expired_at(j, e->since, e->polls,
                           install ? AGXW_G17_JOB_COMPUTE_INSTALL_MS
                                   : AGXW_G17_JOB_COMPUTE_DISPATCH_MS))
        return compute_failed(j, fail(j, AGXW_G17_JOB_ERR_TIMEOUT, compute_progress(j)));
    return AGXW_G17_JOB_SERVICE_PENDING;
}

/* Stage B 2b/2c: a generation still in flight after this call's poll and
 * completion test is pending until its budget from publication passes
 * (generation 1 200 s, later 10 s); then the timeout, with the details the
 * counted wait gave (a TA-phase hang keeps the 'ST' tag, item 65). */
static int inflight_pending(struct agxw_g17_job *j, uint32_t generation)
{
    const uint32_t w = generation == 1u ? AGXW_G17_JOB_WAIT_FIRST : AGXW_G17_JOB_WAIT_NEXT;
    uint32_t outer[3], inner[6];
    int why = job_wait_expired(j, j->inflight_since, generation == 1u ? FIRST_WAIT_US : NEXT_WAIT_US,
                               j->inflight_polls);
    if (why == 0)
        return AGXW_G17_JOB_SERVICE_PENDING;
    read_outer(j, outer);
    read_inner(j, inner);
    if (j->inflight_phase == AGXW_G17_JOB_PHASE_TA)
        return inflight_failed(
            j, fail(j, AGXW_G17_JOB_ERR_TIMEOUT,
                    job_wait_timeout(j, w, j->inflight_since, why,
                                     (SPLIT_TAG << 48) | ((uint64_t)(outer[0] & 0xffu) << 8) |
                                         (outer[2] & 0xffu))));
    return inflight_failed(j, fail(j, AGXW_G17_JOB_ERR_TIMEOUT,
                                   job_wait_timeout(j, w, j->inflight_since, why, pack(outer, inner))));
}

int agxw_g17_job_set_attachments(struct agxw_g17_job *j, const void *vertex, uint32_t vertex_count,
                                 const void *fragment, uint32_t fragment_count,
                                 const void *compute, uint32_t compute_count)
{
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_set_attachments(j, vertex, vertex_count, fragment, fragment_count,
                                            compute, compute_count);
    return 0;
}

int agxw_g17_job_service(struct agxw_g17_job *j, uint64_t *tag)
{
    struct agxw_g17_job_inflight_entry *e;
    struct agxw_g17_job_generation *g;
    uint32_t generation;
    int status, halted;

    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_service(j, tag);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_service(j, tag);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_service(j, tag);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_service(j, tag);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_service(j, tag);
    if (j == NULL || tag == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (j->faulted)
        return AGXW_G17_JOB_ERR_STATE;
    if (j->inflight_count == 0u || j->inflight_generation == 0u)
        return AGXW_G17_JOB_SERVICE_IDLE;
    if (j->inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE_INSTALL ||
        j->inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE)
        return service_compute(j, tag);
    e = &j->inflight[j->inflight_head];
    generation = e->generation;
    g = &j->generations[generation_slot(generation)];
    /* Item 74: bounded, servicing the firmware every call. Stage B 2b/2c: in
     * time from the generation's publication (inflight_pending), checked
     * after this call's poll and completion test, never before. */
    if (e->polls != UINT32_MAX)
        e->polls++;
    j->inflight_polls = e->polls;
    g->polls = e->polls;
    if (generation == 1u)
        j->trace.draw_polls = e->polls;
    if ((status = service_poll(j, &halted)) != 0)
        return inflight_failed(j, fail(j, AGXW_G17_JOB_ERR_FIRMWARE, (uint64_t)(int64_t)status));
    if (e->phase == AGXW_G17_JOB_PHASE_TA)
    {
        if (halted) /* no fragment record for a GPU that stands still */
            return AGXW_G17_JOB_ERR_HALTED;
        /* Item 72: the fragment record once the TA retired, then the settle.
         * When split_promote_us is configured and TA is still running past the
         * threshold (with outer consumers caught up), publish queue 11 early
         * without the fast-draw settle stall so M5 firmware can run partial
         * renders on TVB OOM instead of deadlocking waiting for fragment. */
        const uint16_t head = (uint16_t)agxw_g17_graphics_pointer_head(generation);
        int promote = 0;
        if (!split_ready(j, &g->split_ta_end))
        {
            if (j->ops.split_promote_us != 0u &&
                job_wait_elapsed_us(j, e->since) >= j->ops.split_promote_us)
            {
                uint32_t outer[3];
                read_outer(j, outer);
                if (same3(outer, j->outer_head))
                    promote = 1;
            }
            if (!promote)
            {
                g->split_polls = e->polls;
                if (generation == 1u)
                    j->trace.split_polls = e->polls;
                return inflight_pending(j, generation);
            }
        }
        g->split_polls = e->polls;
        if (generation == 1u)
        {
            j->trace.split_polls = e->polls;
            j->trace.split_ta_end = g->split_ta_end;
        }
        if (!promote && j->boot->ops.stall_us)
            j->boot->ops.stall_us(j->boot->ops.context, split_delay(j));
        if ((status = service_poll(j, &halted)) != 0)
            return inflight_failed(j, fail(j, AGXW_G17_JOB_ERR_FIRMWARE, (uint64_t)(int64_t)status));
        if (halted)
            return AGXW_G17_JOB_ERR_HALTED;
        put32(j->queues.cpu, pointers_at[1] + 0x40u, head);
        if ((status = publish_record_range(j, j->outer_head, head, 1, 1)) != 0)
            return inflight_failed(j, status);
        if (m5_graph(j))
            (void)agxw_g17_boot_m5_host_port_advance(j->boot, queue_ids[1]);
        g->fragment_counter = now(j);
        if (generation == 1u)
            j->trace.split_counters[1] = g->fragment_counter;
        if ((status = doorbell(j)) != 0)
            return inflight_failed(j, status);
        e->phase = AGXW_G17_JOB_PHASE_DRAW;
        j->inflight_phase = e->phase;
        return AGXW_G17_JOB_SERVICE_PENDING;
    }
    {
        struct agxw_g17_graphics_completion c;
        completion_at(j, generation, &c);
        if (j->inflight_count == 1u)
        {
            const uint32_t h = agxw_g17_graphics_pointer_head(generation);
            const uint32_t heads[3] = {h, h, h};
            uint32_t outer[3], inner[6];
            read_outer(j, outer);
            read_inner(j, inner);
            /* Item 73: only a complete pair retires its tag. */
            if (!same3(outer, j->outer_head) || !inner_are(inner, heads) ||
                !agxw_g17_graphics_pair_complete_at(&c, JOB_LIST, generation * 0x100u))
                return halted ? AGXW_G17_JOB_ERR_HALTED : inflight_pending(j, generation);
        }
        else
        {
            /* Wave 5 (Option 2A): retire the oldest pipelined slot once its
             * scheduler unlinks and both hardware stamps reach generation * 0x100. */
            if (!generation_retired_pipelined_c(&c, generation))
                return halted ? AGXW_G17_JOB_ERR_HALTED : inflight_pending(j, generation);
        }
    }
    {
        const uint64_t done_t = now(j);
        const uint64_t retired_tag = e->tag;
        const int checked = e->checked != 0u;
        job_wait_done_at(j, generation == 1u ? AGXW_G17_JOB_WAIT_FIRST : AGXW_G17_JOB_WAIT_NEXT,
                         e->since, done_t);
        if (generation == 1u)
            snapshot(j, AGXW_G17_JOB_SNAP_FINAL);
        record_completion(j);
        if (checked && (status = readback(j, &e->expect)) != 0)
            return inflight_failed(j, status);
        j->generation = generation;
        end_generation_at(j, g, 0, (generation == 1u || checked) ? now(j) : done_t);
        *tag = retired_tag;
        inflight_pop(j);
        if (inflight_count_phase(j, AGXW_G17_JOB_PHASE_DRAW) == 0u)
            j->succeeded = 1;
        if (j->inflight_count == 0u)
            enter(j, AGXW_G17_JOB_STAGE_DONE);
    }
    return AGXW_G17_JOB_SERVICE_RETIRED;
}

/* ---- A GPU reset by the firmware (drm_aurora fw.rs) ---------------------------------------- */

/* The job's part of the recovery log's newest event. */
static void recovery_describe(struct agxw_g17_job *j)
{
    struct agxw_g17_recovery_event *e = agxw_g17_boot_recovery_event(j->boot);
    if (e == NULL)
        return;
    for (uint32_t i = 0; i < j->inflight_count; i++)
    {
        const struct agxw_g17_job_inflight_entry *ie =
            &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
        const uint32_t compute = ie->phase == AGXW_G17_JOB_PHASE_COMPUTE;
        *(compute ? &e->computes : &e->draws) += 1u;
        e->newest[compute] = ie->generation;
    }
    if (j->graphics_ready && j->job_list.cpu != NULL)
    {
        e->list[0][0] = get64(j->job_list.cpu, 0);
        e->list[0][1] = get64(j->job_list.cpu, 8);
    }
    if (j->compute_installed && j->compute_list.cpu != NULL)
    {
        e->list[1][0] = get64(j->compute_list.cpu, 0);
        e->list[1][1] = get64(j->compute_list.cpu, 8);
    }
}

/* While the GPU is halted: every queue restarts behind what the host published. */
static void recovery_targets(void *ctx)
{
    struct agxw_g17_job *j = ctx;
    struct agxw_g17_job_recovery *r = &j->recovery;
    r->pool_submitted = get64(j->graph.cpu, USC_INNER);
    r->pool_completed[0] = get64(j->graph.cpu, USC + USC_COMPLETED);
    if (j->graphics_ready && j->queues.cpu != NULL)
    {
        for (uint32_t s = 0; s < 2u; s++)
        {
            r->targets[s] = get32(j->queues.cpu, pointers_at[s] + 0x40u);
            put32(j->queues.cpu, pointers_at[s] + AGXW_G17_POINTER_RECOVERY_TARGET, r->targets[s]);
        }
    }
    if (j->compute_installed && j->compute_graph.cpu != NULL)
    {
        agxw_g17_compute_counters(j->compute_graph.cpu, r->compute);
        r->targets[2] = r->compute[2];
        agxw_g17_compute_recovery_target(j->compute_graph.cpu);
    }
    recovery_describe(j);
}

/* Every queue stands at its target and the kicks published before are consumed. */
static int recovery_settled(struct agxw_g17_job *j)
{
    struct agxw_g17_job_recovery *r = &j->recovery;
    int settled;
    read_outer(j, r->outer);
    settled = same3(r->outer, j->outer_head);
    if (j->graphics_ready)
    {
        read_inner(j, &r->inner[0][0]);
        for (uint32_t s = 0; s < 2u; s++)
            settled = settled && same3(r->inner[s], r->targets[s]);
    }
    if (j->compute_installed)
    {
        agxw_g17_compute_counters(j->compute_graph.cpu, r->compute);
        settled = settled && same3(r->compute, r->targets[2]);
    }
    barrier(j);
    return settled;
}

static int recovery_settle(struct agxw_g17_job *j)
{
    const uint64_t since = now(j);
    int status = 0;
    for (uint64_t calls = 1;; calls++)
    {
        if ((status = agxw_g17_boot_poll(j->boot)) != 0)
            break;
        if (recovery_settled(j))
            break;
        if (job_wait_expired(j, since, RECOVERY_SETTLE_US, calls) != 0)
        {
            status = AGXW_G17_BOOT_ERR_TIMEOUT;
            break;
        }
        j->boot->ops.sleep_us(j->boot->ops.context, POLL_US);
    }
    j->recovery.settle_us = (uint32_t)job_wait_elapsed_us(j, since);
    return status;
}

/* The scheduler's list, empty: its head is 0 and its tail names the head. */
static void recovery_empty_list(uint8_t *list, uint64_t address, uint64_t *found)
{
    *found = get64(list, 0);
    if (*found != 0u)
    {
        put64(list, 0, 0u);
        put64(list, 8, address);
    }
}

/* A render the reset ended leaves the tile lists it was writing half written,
 * and the next one into the same target starts from them. A finished render
 * leaves them as it found them, so a cached target is otherwise reused as it is
 * (drm_aurora clears them for every render). What a new target starts with: */
static int recovery_clear_targets(struct agxw_g17_job *j)
{
    struct agxw_g17_job_object *status_objects[3] = {&j->ta_status, &j->fragment_status,
                                                     &j->auxiliary};
    uint64_t cleared = 0u;
    int draws = 0, status;

    for (uint32_t i = 0; i < j->inflight_count; i++)
    {
        const struct agxw_g17_job_inflight_entry *e =
            &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
        const uint32_t slot = e->target_slot;
        if (e->phase != AGXW_G17_JOB_PHASE_DRAW)
            continue;
        draws = 1;
        if (slot >= j->target_cache_count || (cleared & (UINT64_C(1) << slot)) != 0u)
            continue;
        cleared |= UINT64_C(1) << slot;
        for (uint32_t n = 0; n < 2u; n++) /* the tile lists and the TPC; then the deflake page */
        {
            struct agxw_g17_job_object *o = target_slot_obj(j, slot, n);
            memset(o->memory.cpu, 0, (size_t)o->bytes);
        }
        if ((status = encode_deflake_slot(j, slot, j->target_cache[slot].width,
                                          j->target_cache[slot].height)) != 0)
            return status;
    }
    for (uint32_t n = 0; draws && n < 3u; n++)
        memset(status_objects[n]->memory.cpu, 0, (size_t)status_objects[n]->bytes);
    j->recovery.targets_cleared |= cleared;
    barrier(j);
    return 0;
}

int agxw_g17_job_recover(struct agxw_g17_job *j)
{
    struct agxw_g17_job_recovery *r;
    struct agxw_g17_compute_objects objects;
    struct agxw_g17_compute_registration reg;
    uint32_t draws = 0u, computes = 0u;
    int status;

    if (j == NULL || j->boot == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    /* J715 (G16G): the agx16 firmware session has no halt handshake (its boot
     * is never agxw_g17_boot_recoverable): nothing touched. */
    if (j->boot->config.g16 != NULL)
        return AGXW_G17_JOB_ERR_BUSY;
    if (!agxw_g17_boot_recoverable(j->boot) || !j->published || j->faulted)
        return AGXW_G17_JOB_ERR_BUSY;
    r = &j->recovery;
    if (inflight_has_blocking_phase(j))
    {
        /* A queue that is half published (install) or half kicked (split). */
        if (!agxw_g17_boot_recovery_pending(j->boot))
            return AGXW_G17_JOB_ERR_BUSY;
        r->refused++;
        return r->last_status = AGXW_G17_JOB_ERR_STATE;
    }
    if (j->doorbell_pending)
    {
        /* The deferred kicks: consumed after the reset, behind the targets. */
        j->defer_doorbell = 0u;
        j->doorbell_pending = 0u;
        if ((status = doorbell(j)) != 0)
        {
            r->failed++;
            return r->last_status = status;
        }
    }
    status = agxw_g17_boot_recover(j->boot, recovery_targets, j);
    if (status == AGXW_G17_BOOT_ERR_BUSY)
    {
        if (j->inflight_count != 0u)
        {
            /* Work that never ends and no halt: leave what the registers say. */
            agxw_g17_boot_recovery_no_halt(j->boot);
            recovery_describe(j);
        }
        return AGXW_G17_JOB_ERR_BUSY;
    }
    r->attempts++;
    if (status == 0)
        status = recovery_settle(j);
    if (status == AGXW_G17_BOOT_ERR_REPORT && agxw_g17_boot_recovery_pending(j->boot))
    {
        /* Halted again on the way to the targets: once more, then give up. */
        r->repeats++;
        if ((status = agxw_g17_boot_recover(j->boot, recovery_targets, j)) == 0)
            status = recovery_settle(j);
    }
    if (status != 0)
    {
        r->failed++;
        return r->last_status = fail(j, AGXW_G17_JOB_ERR_FIRMWARE, (uint64_t)(int64_t)status);
    }

    r->pool_completed[1] = get64(j->graph.cpu, USC + USC_COMPLETED);
    if ((status = recovery_clear_targets(j)) != 0)
    {
        r->failed++;
        return r->last_status = status;
    }
    r->list[0] = r->list[1] = 0u;
    if (j->graphics_ready)
    {
        recovery_empty_list(j->job_list.cpu, JOB_LIST, &r->list[0]);
        j->graphics_rearm = 1u;
    }
    if (j->compute_installed)
    {
        recovery_empty_list(j->compute_list.cpu, AGXW_G17_COMPUTE_LIST, &r->list[1]);
        agxw_g17_compute_recovery_rearm(j->compute_graph.cpu);
    }

    /* Everything in flight ends here. Its stamps get the value a finished job
     * leaves: a later command may wait for them. */
    for (uint32_t i = 0; i < j->inflight_count; i++)
    {
        const struct agxw_g17_job_inflight_entry *e =
            &j->inflight[(j->inflight_head + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u)];
        const uint32_t stamp = e->generation * 0x100u;
        if (e->phase == AGXW_G17_JOB_PHASE_COMPUTE)
        {
            const uint32_t slot = compute_pipeline_slot(j, e->generation);
            put32(j->compute_signals.cpu, agxw_g17_compute_slot_signals_offset(slot) + 0x40u, stamp);
            if (computes++ == 0u)
                r->compute_first = e->generation;
            r->compute_last = j->compute_generation = e->generation;
        }
        else
        {
            const uint32_t slot = pipeline_slot(j, e->generation);
            for (uint32_t s = 0; s < 2u; s++)
                put32(j->signals.cpu, slot_stamp_a_off(slot, s), stamp);
            end_generation(j, &j->generations[generation_slot(e->generation)],
                           AGXW_G17_JOB_ERR_HALTED);
            if (draws++ == 0u)
                r->graphics_first = e->generation;
            r->graphics_last = j->generation = e->generation;
        }
    }
    barrier(j);
    r->ended_draws += draws;
    r->ended_computes += computes;
    if (draws != 0u)
        j->succeeded = 1;
    inflight_clear(j);

    j->compute_reg_valid = 0;
    if (j->compute_installed)
    {
        compute_objects(j, &objects);
        compute_registration(j, &reg);
        if (agxw_g17_compute_installed(objects.graph, &reg))
        {
            j->compute_reg_cached = reg;
            j->compute_reg_valid = 1;
        }
    }
    if ((j->graphics_ready && !installed(j)) || !owner_retired(j))
    {
        r->failed++;
        return r->last_status = fail(j, AGXW_G17_JOB_ERR_STATE, pack(r->outer, &r->inner[0][0]));
    }
    r->completed++;
    return r->last_status = 0;
}

void agxw_g17_job_fail_stop(struct agxw_g17_job *j, int status)
{
    if (j == NULL || j->boot == NULL || j->faulted)
        return;
    /* J715 (G16G): what is in flight is agx16's, not the J813 rings fault()
     * reads back. Fault the job and its boot as agxw_g16_job.c does; its
     * service then ends the job in flight (AGXW_G17_JOB_ERR_FIRMWARE). */
    if (j->boot->config.g16 != NULL)
    {
        (void)fail(j, status, 0u);
        j->faulted = 1;
        j->trace.faulted = 1;
        j->trace.retained = 1;
        agxw_g17_boot_fault(j->boot, AGXW_G17_BOOT_ERR_REPORT, (uint64_t)(int64_t)status);
        return;
    }
    j->compute_reg_valid = 0;
    (void)inflight_failed(j, fail(j, status, (uint64_t)(int64_t)j->boot->recovery.last_error));
}

int agxw_g17_job_ta_split_ready_at(const struct agxw_g17_job *j, uint32_t expected_outer_head)
{
    uint32_t outer[3];
    uint64_t end;
    size_t ts_off;

    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_ta_split_ready_at(j, expected_outer_head);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_ta_split_ready_at(j, expected_outer_head);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_ta_split_ready_at(j, expected_outer_head);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_ta_split_ready_at(j, expected_outer_head);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_ta_split_ready_at(j, expected_outer_head);
    if (j == NULL || j->boot == NULL || j->graph.cpu == NULL || !j->published)
        return 0;
    read_outer((struct agxw_g17_job *)j, outer);
    barrier((struct agxw_g17_job *)j);
    if (!same3(outer, expected_outer_head))
        return 0;
    ts_off = slot_timestamps_off(pipeline_slot(j, j->inflight_generation));
    end = get64(j->graph.cpu, ts_off + 8u);
    if (end != 0u)
        return 1;
    /* Wake the completion thread when split_promote_us has elapsed so long TA
     * passes (which may hit TVB OOM before finishing) promote to paired mode
     * without waiting indefinitely on ta_timestamp_end. */
    return j->ops.split_promote_us != 0u &&
           job_wait_elapsed_us(j, j->inflight_since) >= j->ops.split_promote_us;
}

void agxw_g17_job_stall_progress(struct agxw_g17_job *j, int snapshot_trace,
                                 struct agxw_g17_stall_progress *out)
{
    uint32_t progress[5];
    uint32_t generation, slot;

    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
    {
        agxw_g16_job_stall_progress(j, snapshot_trace, out);
        return;
    }
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
    {
        agxw_g15_job_stall_progress(j, snapshot_trace, out);
        return;
    }
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
    {
        agxw_g14_v27_2_job_stall_progress(j, snapshot_trace, out);
        return;
    }
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
    {
        agxw_g18_job_stall_progress(j, snapshot_trace, out);
        return;
    }
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
    {
        agxw_g16x_job_stall_progress(j, snapshot_trace, out);
        return;
    }
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (j == NULL || j->boot == NULL || !j->published || j->graph.cpu == NULL)
        return;
    generation = j->inflight_generation != 0u ? j->inflight_generation : j->generation;
    slot = pipeline_slot(j, generation);
    out->stage = j->trace.stage;
    out->phase = j->inflight_phase;
    out->generation = generation;
    out->faulted = j->faulted || j->boot->faulted;
    out->polls = j->inflight_polls;
    read_outer(j, out->outer);
    out->outer_head = j->outer_head;
    if (j->graphics_ready)
        read_inner(j, out->inner);
    out->inner_head = agxw_g17_graphics_pointer_head(generation);
    memset(progress, 0, sizeof(progress));
    if (j->graphics_ready)
        read_progress_slot(j, slot, progress);
    out->submitted = progress[0];
    out->ta_stamp = progress[1];
    out->fragment_stamp = progress[3];
    out->expected_stamp = generation * 0x100u;
    out->completed = get32(j->graph.cpu, slot_scheduler_off(slot) + 0xcu);
    out->linked = get32(j->graph.cpu, slot_scheduler_off(slot) + 0x94u);
    out->ta_end = get64(j->graph.cpu, slot_timestamps_off(slot) + 8u);
    out->signalled = j->boot->signalled[0];
    if ((j->inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE_INSTALL ||
         j->inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE) &&
        j->compute_descriptor.cpu != NULL && j->compute_signals.cpu != NULL &&
        j->compute_list.cpu != NULL && j->compute_graph.cpu != NULL && j->compute_entry.cpu != NULL)
    {
        /* F105: a compute in flight (phase 3 in the 2-bit stall field): the
         * render heads stay those of its last retired generation; the stamp
         * and scheduler words are queue 12's. */
        struct agxw_g17_compute_objects o;
        struct agxw_g17_compute_completion c;
        compute_objects(j, &o);
        agxw_g17_compute_read_completion_slot(&o, j->boot->signalled,
                                              compute_pipeline_slot(j, generation), &c);
        out->inner_head = agxw_g17_graphics_pointer_head(j->generation);
        out->submitted = c.submitted;
        out->ta_stamp = c.stamp;
        out->fragment_stamp = 0;
        out->completed = c.completed;
        out->linked = c.linked;
        out->ta_end = 0;
    }
    barrier(j);
    if (snapshot_trace && j->graphics_ready)
    {
        snapshot(j, AGXW_G17_JOB_SNAP_FINAL);
        record_completion(j);
    }
}

/* Items 51-58 on top of 71-77: submit, then service at 1 ms until retired. */
int agxw_g17_job_run_next(struct agxw_g17_job *j, const struct agxw_g17_job_expect *expect)
{
    uint64_t tag = 0;
    int status;
    if (j == NULL || expect == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if ((status = agxw_g17_job_submit(j, NULL, 0, j->generation + 1u, expect)) != 0)
        return status;
    for (;;)
    {
        status = agxw_g17_job_service(j, &tag);
        if (status < 0)
            return status;
        if (status == AGXW_G17_JOB_SERVICE_RETIRED)
            return 0;
        agxw_g17_boot_sleep(j->boot, POLL_US);
    }
}

/* ---- Top level ------------------------------------------------------------------------------ */

/* The running session and the firmware views the job needs. */
static int admit_session(struct agxw_g17_job *j)
{
    struct agxw_g17_boot *b = j->boot;
    enter(j, AGXW_G17_JOB_STAGE_ADMIT);
    if (!b->running || b->faulted || b->roles[0].crashed || b->roles[1].crashed ||
        b->trace.stage != AGXW_G17_STAGE_RUNNING || b->trace.failed_stage != 0u)
        return fail(j, AGXW_G17_JOB_ERR_STATE, b->trace.stage);
    c26_init(j);
    if (j->ops.doorbell_low != 0u && (j->ops.doorbell_low & ~3u) != 0x8u)
        return fail(j, AGXW_G17_JOB_ERR_ARGUMENT, 0xb0d0u | (j->ops.doorbell_low & 0xfu));
    if (b->config.regions[AGXW_G17_REGION_DATA_GFX].size != gfx_data_bytes(j) ||
        b->config.regions[AGXW_G17_REGION_TTBS].cpu == NULL ||
        cluster(j, AGXW_G17_PRIVATE_CLUSTER) == NULL || cluster(j, AGXW_G17_SHARED_CLUSTER) == NULL ||
        cluster(j, AGXW_G17_PB_DESCRIPTOR) == NULL || cluster(j, AGXW_G17_UMA_DESCRIPTOR) == NULL ||
        !b->mapper.configured || b->mapper.geometry_id != 1u)
        return fail(j, AGXW_G17_JOB_ERR_ARGUMENT, 0xb007u);
    return 0;
}

static int admit(struct agxw_g17_job *j, const struct agxw_g17_bundle *bundle,
                 const struct agxw_g17_job_expect *expect)
{
    struct agxw_g17_bundle check;
    int status;
    if ((status = admit_session(j)) != 0)
        return status;
    enter(j, AGXW_G17_JOB_STAGE_BUNDLE);
    /* Re-validate (header, FNV, every page, 0xa5 output) and check the armed digest
     * before anything is allocated. */
    if (bundle->data == NULL || agxw_g17_bundle_parse(bundle->data, bundle->size, &check) != 0 ||
        check.page_count != bundle->page_count || check.output_pages != 16u)
        return fail(j, AGXW_G17_JOB_ERR_BUNDLE, bundle->page_count);
    agxw_g17_sha256(bundle->data, bundle->size, j->trace.bundle_sha256);
    if (memcmp(j->trace.bundle_sha256, expect->bundle_sha256, 32) != 0)
        return fail(j, AGXW_G17_JOB_ERR_BUNDLE, check.fnv);
    return 0;
}

static int build_user_vm(struct agxw_g17_job *j)
{
    struct ntasi_agx_uat_params geometry = {42, 42};
    struct agxw_kernel_uat_page root, empty;
    int status;
    enter(j, AGXW_G17_JOB_STAGE_USER_VM);
    if ((status = allocate(j, AGXW_G17_JOB_MEM_ROOT, PAGE, &j->user_root)) != 0 ||
        (status = allocate(j, AGXW_G17_JOB_MEM_ROOT, PAGE, &j->empty_root)) != 0)
        return status;
    j->trace.user_root = j->user_root.physical;
    j->trace.empty_root = j->empty_root.physical;
    root.physical_address = j->user_root.physical;
    root.cpu_cookie = (uint64_t)(uintptr_t)j->user_root.cpu;
    root.platform_cookie = j->user_root.physical;
    empty.physical_address = j->empty_root.physical;
    empty.cpu_cookie = (uint64_t)(uintptr_t)j->empty_root.cpu;
    empty.platform_cookie = j->empty_root.physical;
    agxw_kernel_uat_init(&j->user_mapper, &j->boot->config.uat_ops);
    status = agxw_kernel_uat_configure_geometry(&j->user_mapper, &root, &empty, USER_START,
                                                USER_END, &geometry);
    j->vm = &j->user_mapper;
    if (status != 0)
        return fail(j, AGXW_G17_JOB_ERR_MAPPING, map_detail(status, 0));
    return 0;
}

static int claim_context(struct agxw_g17_job *j)
{
    const uint8_t *ttbs = j->boot->config.regions[AGXW_G17_REGION_TTBS].cpu;
    enter(j, AGXW_G17_JOB_STAGE_CONTEXT);
    if (j->external_vm)
    {
        /* Items 79, 80: the owner's slot, published by the owner. Item 84:
         * one session per slot per boot. */
        if (j->boot->job_contexts & (UINT64_C(1) << j->context))
            return fail(j, AGXW_G17_JOB_ERR_BUSY, 0x5107u | ((uint64_t)j->context << 16));
        j->boot->job_contexts |= UINT64_C(1) << j->context;
        j->trace.context_id = j->context;
        j->trace.ttbat[0] = j->vm_ttb[0];
        j->trace.ttbat[1] = j->vm_ttb[1];
        return 0;
    }
    /* new_m5_execution_context: lowest free of bits 5..62 is 5 on a fresh session. */
    j->context = AGXW_G17_JOB_CONTEXT;
    j->trace.context_id = j->context;
    if (get64(ttbs, (size_t)j->context * 16u) != 0u || get64(ttbs, (size_t)j->context * 16u + 8u) != 0u)
        return fail(j, AGXW_G17_JOB_ERR_BUSY, get64(ttbs, (size_t)j->context * 16u));
    if (j->boot->job_contexts & (UINT64_C(1) << j->context))
        return fail(j, AGXW_G17_JOB_ERR_BUSY, 0x5107u | ((uint64_t)j->context << 16));
    j->boot->job_contexts |= UINT64_C(1) << j->context;
    j->trace.ttbat[0] = j->user_root.physical | TTB_VALID | ((uint64_t)j->context << 48);
    j->trace.ttbat[1] = j->empty_root.physical | TTB_VALID | ((uint64_t)j->context << 48);
    return 0;
}

static int build_rest(struct agxw_g17_job *j, const void *first, size_t first_bytes,
                      const struct agxw_g17_render_resource_plan *render_plan);

static int build(struct agxw_g17_job *j, const struct agxw_g17_bundle *bundle)
{
    int status;
    if ((status = build_user_vm(j)) != 0)
        return status;
    enter(j, AGXW_G17_JOB_STAGE_USER_PAGES);
    if ((status = load_bundle(j, bundle)) != 0)
        return status;
    return build_rest(j, &triangle_command, sizeof(triangle_command), NULL);
}

/* Everything after the client pages: translate the first command, then the
 * driver objects, job graph and queues. */
static int build_rest(struct agxw_g17_job *j, const void *first, size_t first_bytes,
                      const struct agxw_g17_render_resource_plan *render_plan)
{
    int status;
    enter(j, AGXW_G17_JOB_STAGE_TRANSLATE);
    if ((status = translate(j, first, first_bytes)) != 0)
        return status;
    if ((status = apply_render_resource_plan(j, &j->controls, j->usc_required, render_plan,
                                             &j->refusal)) != 0)
        return status;
    if ((status = claim_context(j)) != 0)
        return status;
    enter(j, AGXW_G17_JOB_STAGE_USC);
    if ((status = build_usc(j)) != 0)
        return status;
    enter(j, AGXW_G17_JOB_STAGE_PARAMETER_BUFFER);
    if ((status = build_parameter_buffer(j)) != 0)
        return status;
    enter(j, AGXW_G17_JOB_STAGE_TARGET);
    if ((status = build_target(j)) != 0)
        return status;
    /* e50ba38 reserves compute storage between the parameter buffer and the
     * target; the J813-logged kernel had none. Place it last so every logged
     * placement is reproduced. */
    enter(j, AGXW_G17_JOB_STAGE_COMPUTE_STORAGE);
    if ((status = user_object(j, &j->compact_next, job_compact_end(j),
                              job_compute_storage_bytes(j), 2, AGXW_G17_JOB_MEM_COMPUTE,
                              &j->compute)) != 0)
        return status;
    enter(j, AGXW_G17_JOB_STAGE_VALIDATE);
    if ((status = validate_user_objects(j)) != 0 || (status = apply_owned_state(j)) != 0)
        return status;
    record_placements(j);
    enter(j, AGXW_G17_JOB_STAGE_JOB_GRAPH);
    if ((status = build_job_graph(j)) != 0)
        return status;
    enter(j, AGXW_G17_JOB_STAGE_QUEUES);
    if ((status = build_queues(j)) != 0)
        return status;
    enter(j, AGXW_G17_JOB_STAGE_ATTACH);
    status = attach(j);
    if (status == 0)
        j->common_ready = j->graphics_prepared = 1;
    return status;
}

/* ---- Memory plan and pool (items 86, 87) ---------------------------------------------------- */

static void plan_add(struct agxw_g17_job_request *out, uint32_t *n, uint32_t purpose, uint64_t bytes)
{
    out[*n].purpose = purpose;
    out[*n].reserved = 0;
    out[*n].bytes = bytes;
    (*n)++;
}

/* build_rest's order on a device VM: build_usc, build_parameter_buffer,
 * build_target, compute storage, build_job_graph, build_queues. */
uint32_t agxw_g17_job_memory_plan_ex(uint32_t width, uint32_t height, uint16_t layers,
                                     uint8_t utile_width, uint8_t utile_height,
                                     uint32_t pb_blocks,
                                     struct agxw_g17_job_request *out, uint32_t capacity)
{
    struct agxw_g17_target_layout layout;
    uint64_t target[6];
    uint32_t n = 0;
    const uint32_t nb = pb_blocks == 0u ? AGXW_G17_JOB_PB_BLOCKS_DEFAULT : pb_blocks;

    if (!pb_blocks_valid(pb_blocks) || out == NULL ||
        capacity < 2u + USC_BLOCKS + nb + 4u + 6u + 1u + 3u + 4u ||
        target_object_bytes_for(width, height, layers, utile_width, utile_height, 1u,
                                AGXW_G17_TARGET_PAGE_BYTES, target, &layout) != 0)
        return 0;
    for (unsigned i = 0; i < 6u; i++)
        if (target[i] == 0u || (target[i] & (PAGE - 1u)) != 0u)
            return 0; /* build_target refuses (ENCODE) before allocating it */
    plan_add(out, &n, AGXW_G17_JOB_MEM_USC, USC_DIRECTORY_BYTES);
    plan_add(out, &n, AGXW_G17_JOB_MEM_USC, PAGE);
    for (uint32_t b = 0; b < USC_BLOCKS; b++)
        plan_add(out, &n, AGXW_G17_JOB_MEM_USC, USC_BLOCK_BYTES);
    for (uint32_t b = 0; b < nb; b++)
        plan_add(out, &n, AGXW_G17_JOB_MEM_PARAMETER, PB_BLOCK_BYTES);
    for (unsigned i = 0; i < 4u; i++)
        plan_add(out, &n, AGXW_G17_JOB_MEM_PARAMETER, pb_meta_bytes[i]);
    for (unsigned i = 0; i < 6u; i++)
        plan_add(out, &n, AGXW_G17_JOB_MEM_TARGET, target[i]);
    plan_add(out, &n, AGXW_G17_JOB_MEM_COMPUTE, COMPUTE_STORAGE_BYTES);
    plan_add(out, &n, AGXW_G17_JOB_MEM_KERNEL, JOB_BYTES);
    plan_add(out, &n, AGXW_G17_JOB_MEM_KERNEL, SIGNALS_BYTES);
    plan_add(out, &n, AGXW_G17_JOB_MEM_KERNEL, DESC_RING_BYTES);
    plan_add(out, &n, AGXW_G17_JOB_MEM_KERNEL, QUEUE_BYTES);
    plan_add(out, &n, AGXW_G17_JOB_MEM_KERNEL, JOB_LIST_BYTES);
    plan_add(out, &n, AGXW_G17_JOB_MEM_KERNEL, ENTRY_BYTES);
    plan_add(out, &n, AGXW_G17_JOB_MEM_KERNEL, ENTRY_BYTES);
    return n;
}

uint32_t agxw_g17_job_memory_plan(uint32_t width, uint32_t height, uint16_t layers,
                                  uint8_t utile_width, uint8_t utile_height,
                                  struct agxw_g17_job_request *out, uint32_t capacity)
{
    return agxw_g17_job_memory_plan_ex(width, height, layers, utile_width, utile_height,
                                       AGXW_G17_JOB_PB_BLOCKS_DEFAULT, out, capacity);
}

uint32_t agxw_g17_job_pool_init_ex(struct agxw_g17_job_pool *pool, uint32_t width, uint32_t height,
                                   uint16_t layers, uint8_t utile_width, uint8_t utile_height,
                                   uint32_t pb_blocks)
{
    if (pool == NULL)
        return 0;
    memset(pool, 0, sizeof(*pool));
    pool->count = agxw_g17_job_memory_plan_ex(width, height, layers, utile_width, utile_height,
                                              pb_blocks, pool->plan, AGXW_G17_JOB_PLAN_MAX);
    return pool->count;
}

uint32_t agxw_g17_job_pool_init(struct agxw_g17_job_pool *pool, uint32_t width, uint32_t height,
                                uint16_t layers, uint8_t utile_width, uint8_t utile_height)
{
    return agxw_g17_job_pool_init_ex(pool, width, height, layers, utile_width, utile_height,
                                     AGXW_G17_JOB_PB_BLOCKS_DEFAULT);
}

int agxw_g17_job_pool_claim(struct agxw_g17_job_pool *pool, uint32_t index,
                            struct agxw_g17_job_request *request)
{
    if (pool == NULL || index >= pool->count ||
        (pool->state[index] != AGXW_G17_POOL_EMPTY && pool->state[index] != AGXW_G17_POOL_TAKEN))
        return 0;
    pool->state[index] = AGXW_G17_POOL_FILLING;
    memset(&pool->memory[index], 0, sizeof(pool->memory[index]));
    if (request != NULL)
        *request = pool->plan[index];
    return 1;
}

void agxw_g17_job_pool_publish(struct agxw_g17_job_pool *pool, uint32_t index,
                               const struct agxw_g17_job_memory *memory)
{
    if (pool == NULL || index >= pool->count || pool->state[index] != AGXW_G17_POOL_FILLING)
        return;
    if (memory == NULL || memory->cpu == NULL || memory->physical == 0u ||
        (memory->physical & (PAGE - 1u)) != 0u || memory->bytes != pool->plan[index].bytes)
    {
        pool->state[index] = AGXW_G17_POOL_EMPTY;
        return;
    }
    pool->memory[index] = *memory;
    pool->state[index] = AGXW_G17_POOL_READY;
    pool->ready++;
}

int agxw_g17_job_pool_take(struct agxw_g17_job_pool *pool, uint32_t purpose, uint64_t bytes,
                           struct agxw_g17_job_memory *out)
{
    if (pool == NULL)
        return -1;
    if (out != NULL)
        for (uint32_t i = 0; i < pool->count; i++)
            if (pool->state[i] == AGXW_G17_POOL_READY && pool->plan[i].purpose == purpose &&
                pool->plan[i].bytes == bytes)
            {
                *out = pool->memory[i];
                memset(&pool->memory[i], 0, sizeof(pool->memory[i]));
                pool->state[i] = AGXW_G17_POOL_TAKEN;
                pool->ready--;
                pool->hits++;
                return 0;
            }
    pool->misses++;
    return -1;
}

/* ---- One job graph per boot; hand-off to the next device VM (item 90) ---------------------- */

/* Item 90: the fixed kernel VAs build_job_graph and build_queues map first. A
 * leaf at any of them means a session already holds the graph and queues 10/11
 * (and with them the PB/UMA slots and the outer ring's position). */
static int graph_owned(struct agxw_g17_job *j)
{
    static const uint64_t fixed[3] = {JOB_HIGH, QUEUE_HIGH, ENTRY_HIGH};
    for (unsigned i = 0; i < 3u; i++)
    {
        uint64_t pa = 0, pte = 0;
        if (agxw_kernel_uat_translate(&j->boot->mapper, fixed[i], &pa, &pte) !=
            NTASI_AGX_UAT_ERR_UNMAPPED)
            return 1;
    }
    return 0;
}

#define USER_OBJECTS AGXW_G17_JOB_MAX_USER_OBJECTS
_Static_assert(USER_OBJECTS >=
                   2u + USC_BLOCKS + AGXW_G17_JOB_PB_BLOCKS_MAX + 4u + 6u + 1u +
                       AGXW_G17_JOB_RETIRED_TARGETS + AGXW_G17_JOB_TARGET_CACHE_EXTRA_OBJECTS,
               "complete job-owned mapping census");
_Static_assert(AGXW_KERNEL_UAT_MAX_MAPPINGS >= USER_OBJECTS + 16u,
               "device VM mapper must hold all job objects plus headroom");
_Static_assert(AGXW_G17_JOB_JOURNAL == (1u << 8) && AGXW_G17_JOB_RETIRED_TARGETS >= 2u * 8u,
               "bounded doubling from one page through the mapping limit");
/* Every driver object the job placed in its VM (user_object), in build order. */
static uint32_t user_objects(struct agxw_g17_job *j, struct agxw_g17_job_object *out[USER_OBJECTS])
{
    const uint32_t nb = job_pb_blocks(j);
    struct agxw_g17_job_object *rest[] = {&j->page_list,    &j->metrics,      &j->scene,
                                          &j->discard,      &j->target,       &j->tpc,
                                          &j->deflake,      &j->ta_status,    &j->fragment_status,
                                          &j->auxiliary,    &j->compute};
    uint32_t n = 0;
    out[n++] = &j->usc_directory;
    out[n++] = &j->usc_freelist;
    for (uint32_t b = 0; b < USC_BLOCKS; b++)
        out[n++] = &j->usc_blocks[b];
    if (j->graphics_prepared)
    {
        for (uint32_t b = 0; b < nb; b++)
            out[n++] = &j->pb_blocks[b];
        for (uint32_t i = 0; i + 1u < sizeof(rest) / sizeof(rest[0]); i++)
            out[n++] = rest[i];
    }
    else
    {
        for (uint32_t b = 0; b < AGXW_G17_JOB_PB_BLOCKS_MAX; b++)
            if (j->pb_blocks[b].mapped || j->pb_blocks[b].memory.cpu != NULL ||
                j->pb_blocks[b].bytes || j->pb_blocks[b].va)
                return 0;
        for (uint32_t i = 0; i + 1u < sizeof(rest) / sizeof(rest[0]); i++)
            if (rest[i]->mapped || rest[i]->memory.cpu != NULL || rest[i]->bytes || rest[i]->va)
                return 0; /* an undeclared/partial graphics mapping is not absent */
        for (uint32_t s = 1u; s < AGXW_G17_JOB_TARGET_CACHE_SLOTS; s++)
            for (unsigned i = 0; i < 3u; i++)
            {
                const struct agxw_g17_job_object *o = target_slot_obj_c(j, s, i);
                if (o->mapped || o->memory.cpu != NULL || o->bytes || o->va)
                    return 0;
            }
    }
    out[n++] = &j->compute;
    if (j->retired_target_count > AGXW_G17_JOB_RETIRED_TARGETS ||
        (!j->graphics_prepared && j->retired_target_count != 0u))
        return 0;
    for (uint32_t i = 0; i < j->retired_target_count; i++)
        out[n++] = &j->retired_targets[i];
    if (j->target_cache_count > AGXW_G17_JOB_TARGET_CACHE_SLOTS ||
        (!j->graphics_prepared && j->target_cache_count != 0u))
        return 0;
    for (uint32_t s = 1u; s < j->target_cache_count; s++)
    {
        out[n++] = &j->target_cache_extra[s - 1u].target;
        out[n++] = &j->target_cache_extra[s - 1u].tpc;
        out[n++] = &j->target_cache_extra[s - 1u].deflake;
    }
    return n;
}

int agxw_g17_job_retirement_proven(struct agxw_g17_job *j)
{
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_retirement_proven(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_retirement_proven(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_retirement_proven(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_retirement_proven(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_retirement_proven(j);
    return j != NULL && j->boot != NULL && j->published && j->common_ready &&
           !j->faulted && !j->boot->faulted && j->boot->running &&
           !j->boot->roles[0].crashed && !j->boot->roles[1].crashed &&
           j->inflight_count == 0u && j->inflight_generation == 0u && owner_retired(j);
}

int agxw_g17_job_generation_retired_proven(struct agxw_g17_job *j, uint32_t generation)
{
    struct agxw_g17_graphics_completion c;
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_generation_retired_proven(j, generation);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_generation_retired_proven(j, generation);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_generation_retired_proven(j, generation);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_generation_retired_proven(j, generation);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_generation_retired_proven(j, generation);
    if (j == NULL || j->boot == NULL || !j->published || !j->common_ready || !j->graphics_ready ||
        j->faulted || j->boot->faulted || !j->boot->running ||
        j->boot->roles[0].crashed || j->boot->roles[1].crashed ||
        generation == 0u || generation > j->generation)
        return 0;
    if (j->inflight_count == 0u)
        return owner_retired(j);
    if (reset_ended(j->recovery.graphics_first, j->recovery.graphics_last, generation))
        return installed_fast(j);
    completion_at(j, generation, &c);
    return generation_retired_pipelined_c(&c, generation) && installed_fast(j);
}

int agxw_g17_job_compute_generation_retired_proven(struct agxw_g17_job *j, uint32_t generation)
{
    struct agxw_g17_compute_objects o;
    struct agxw_g17_compute_registration reg;
    uint32_t slot;
    int done = 0;

    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_compute_generation_retired_proven(j, generation);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_compute_generation_retired_proven(j, generation);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_compute_generation_retired_proven(j, generation);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_compute_generation_retired_proven(j, generation);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_compute_generation_retired_proven(j, generation);
    if (j == NULL || j->boot == NULL || !j->published || !j->common_ready || !j->compute_owner ||
        !j->compute_installed || j->faulted || j->boot->faulted || !j->boot->running ||
        j->boot->roles[0].crashed || j->boot->roles[1].crashed || generation == 0u ||
        generation > j->compute_generation)
        return 0;
    if (j->inflight_count == 0u)
        return owner_retired(j);
    compute_objects(j, &o);
    compute_registration(j, &reg);
    if (reset_ended(j->recovery.compute_first, j->recovery.compute_last, generation))
        return agxw_g17_compute_installed(o.graph, &reg);
    slot = compute_pipeline_slot(j, generation);
    return agxw_g17_compute_installed(o.graph, &reg) &&
           agxw_g17_compute_complete_slot(&o, j->boot->signalled, generation, slot, 1, &done) ==
               0 &&
           done;
}

int agxw_g17_job_handoff_ready(struct agxw_g17_job *j)
{
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_handoff_ready(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_handoff_ready(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_handoff_ready(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_handoff_ready(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_handoff_ready(j);
    if (j == NULL || j->boot == NULL || !j->published || !j->external_vm || !j->common_ready ||
        (j->graphics_ready && !j->succeeded) || (!j->graphics_ready && j->compute_generation == 0u) ||
        j->faulted || j->inflight_count != 0u || j->inflight_generation != 0u ||
        j->generation >= GENERATION_MAX || /* 0.19.21.0: no record cap (F127) */
        !j->boot->running || j->boot->faulted || j->boot->roles[0].crashed ||
        j->boot->roles[1].crashed)
        return 0;
    /* graphics_job.rs rebind_vm: scheduler [2, 0], submitted 2, both stamps
     * at generation x 0x100 (with the queues and outer ring at their heads). */
    return owner_retired(j);
}

/* An object the job placed in its VM, with its backing as allocated. */
static int user_object_intact(const struct agxw_g17_job *j, const struct agxw_g17_job_object *o)
{
    const uint64_t span = o->bytes + (uint64_t)o->guards * PAGE;
    return o->mapped && o->bytes != 0u && (o->bytes & (PAGE - 1u)) == 0u &&
           o->bytes / PAGE <= AGXW_G17_JOB_JOURNAL &&
           job_object_in_driver_bounds(j, o->va, span) &&
           o->memory.cpu != NULL && o->memory.bytes == o->bytes;
}

uint32_t agxw_g17_job_collect_objects(struct agxw_g17_job *j,
                                     const struct agxw_g17_job_object **out, uint32_t capacity)
{
    struct agxw_g17_job_object **list;
    uint32_t n;
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_collect_objects(j, out, capacity);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_collect_objects(j, out, capacity);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_collect_objects(j, out, capacity);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_collect_objects(j, out, capacity);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_collect_objects(j, out, capacity);
    if (j == NULL || out == NULL || !j->common_ready || j->faulted)
        return 0;
    list = j->scratch_objects;
    n = user_objects(j, list);
    if (n == 0u || capacity < n)
        return 0;
    for (uint32_t i = 0; i < n; i++)
        if (!user_object_intact(j, list[i]))
            return 0;
    for (uint32_t i = 0; i < n; i++)
        out[i] = list[i];
    return n;
}

/*
 * Items 91, 92 (render-start A12, A13): the hand-off scrub. Every object the
 * job maps into a client VM is mapped RW there, as Linux maps them (graphics_usc.rs
 * new_in_range, parameter_buffer.rs new_reference: PROT_GPU_SHARED_RW in the
 * application VM; the hardware reads the directory and page list through the
 * client VAs in the UMA and PB descriptors). So the previous client could have
 * read and written all of it, and the next client's shaders can read all of it
 * once the rebind aliases it. Before any of it is aliased into another VM, the
 * job goes back to exactly what agxw_g17_job_open builds, by the open's own
 * encoders, including the firmware-held ring state of both allocators.
 *
 * Item 92 (boot 101): 0.19.13.0 rebuilt the USC directory, free list and owner
 * and the PB page list but kept PB slot 0 and UMA slot 1, where the firmware
 * keeps the rings' counters (the native handshake loads them there before every
 * submit and stores them back on completion: Linux g18/fw/submission.rs
 * halLoadPBDesc/halStorePBDesc, halLoadUMADesc/halStoreUMADesc; g17/fw/buffer.rs
 * reload_descriptor resets both PB counters with a rebuilt page list). The
 * second device's sixth render then took entries past the rebuilt prefix and
 * stored 27 8x4 groups of clear colour as zero. The slots are now rewritten
 * with the lists, and so are the PB manager records (control +0x60 = 1 is the
 * host's reset request, g17/fw/buffer.rs Control).
 *
 * Object (256x256 bytes)            Mapped in   Scrub        Why
 * usc_directory (4 MiB)             client VM   zero + open  encode_usc_pool: units in block order
 * usc_freelist (16 KiB)             client VM   zero + open  encode_usc_pool: 19 free blocks
 * usc_blocks[19] (38 MiB)           client VM   zero         shader private/scratch memory
 * pb_blocks[3] (1.5 MiB)            client VM   zero         TA output (tiled vertex data)
 * page_list (112 KiB, +fw alias)    client VM   zero + open  encode_page_list: 48 block pages
 * metrics (16 KiB, +fw alias)       client VM   zero         scene metrics of the last render
 * scene, discard (16+32 KiB)        client VM   zero         per-scene scratch / discard
 * target (tilemap + heapmeta), tpc  client VM   zero         tile lists of the last render
 * deflake (16 KiB)                  client VM   zero + open  encode_deflake: size words
 * ta/fragment status (16 KiB each)  client VM   zero         per-render status
 * auxiliary (32 KiB)                client VM   zero         aux framebuffer
 * compute (160 KiB)                 client VM   zero         compute operand/preemption storage
 * graph descriptors [0, 0x8000)     kernel      zero         the previous command's values; the
 *   and descriptor_template                                  next generation must bring its own
 *                                                            command (needs_command)
 * graph [0xc000, 0x38010): PM,      kernel      zero + open  encode_allocator_records: PB manager
 *   PM shared/counter/blocks, USC                            and its reset request, scene 1, USC
 *   owner and inner, statistics,                             owner; statistics and other scenes
 *   scenes, timestamps                                       zero, as the open leaves them
 * PB slot 0, UMA slot 1             kernel      open         encode_slots: both rings at their
 *                                                            start, in step with the lists
 * host rgba copy                    kernel      zero         the previous output, if read back
 * graph scheduler                   kernel      kept         completion counters: the retirement
 *                                                            proof; restored every generation
 * signals (submitted, stamps)       kernel      kept         generation stamps the next one is
 *                                                            checked against
 * queues, job list, SKSM rings,     kernel      kept         the installed queues 10/11: addresses,
 *   outer ring records                                       cursors and generation numbers
 *
 * Runs only on a handoff-ready job whose VM is no longer published
 * (TTBAT[context] names another root), writes nothing on a refusal, and
 * ends with the platform barrier (the DSB used for every write-combined
 * object) so it is complete before the next VM's TTBAT and leaves exist.
 * The rebind refuses a job that is not scrubbed and consumes the scrub.
 */
#define TIMESTAMPS_BYTES (AGXW_G17_JOB_MAX_INFLIGHT * TIMESTAMP_STRIDE)
int agxw_g17_job_scrub(struct agxw_g17_job *j)
{
    struct agxw_g17_job_object **objects;
    uint64_t bytes = 0, umad[4];
    uint32_t count, pb[4];
    uint8_t *g;
    int status;

    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_scrub(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_scrub(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_scrub(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_scrub(j);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_scrub(j);
    if (j == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    clear_prepared_command(j);
    objects = j->scratch_objects;
    j->scrub_detail = 0;
    if (!agxw_g17_job_handoff_ready(j))
    {
        j->scrub_detail = ((uint64_t)j->inflight_generation << 32) | j->generation;
        return AGXW_G17_JOB_ERR_STATE;
    }
    /* The bound VM's owner must have unpublished it first. */
    if (ttbat_names_vm(j))
    {
        j->scrub_detail = AGXW_G17_JOB_SCRUB_PUBLISHED | j->context;
        return AGXW_G17_JOB_ERR_STATE;
    }
    count = user_objects(j, objects);
    if (count == 0u)
        return AGXW_G17_JOB_ERR_STATE;
    for (uint32_t i = 0; i < count; i++)
    {
        const uint64_t lo = objects[i]->va >= job_aux_start(j) ? job_aux_start(j) : job_compact_start(j);
        const uint64_t hi = objects[i]->va >= job_aux_start(j) ? job_aux_end(j) : job_compact_end(j);
        if (!user_object_intact(j, objects[i]) ||
            validate_object(j, objects[i], lo, hi) != 0)
        {
            j->scrub_detail = objects[i]->va;
            return AGXW_G17_JOB_ERR_STATE;
        }
    }
    if (j->graph.cpu == NULL || j->graph.bytes != JOB_BYTES)
    {
        j->scrub_detail = JOB_HIGH;
        return AGXW_G17_JOB_ERR_STATE;
    }
    j->scrubbed = 0;
    for (uint32_t i = 0; i < count; i++)
    {
        memset(objects[i]->memory.cpu, 0, (size_t)objects[i]->bytes);
        bytes += objects[i]->bytes;
    }
    g = j->graph.cpu;
    memset(g, 0, SCHEDULER);
    if (j->desc_ring.cpu != NULL && j->desc_ring.bytes == DESC_RING_BYTES)
        memset(j->desc_ring.cpu, 0, DESC_RING_BYTES);
    memset(j->descriptor_template, 0, sizeof(j->descriptor_template));
    j->template_slot = UINT32_MAX;
    memset(g + PM, 0, (size_t)(TIMESTAMPS + TIMESTAMPS_BYTES - PM));
    memset(j->rgba, 0, sizeof(j->rgba));
    /* What agxw_g17_job_open encodes into them, by its own encoders. */
    encode_usc_pool(j);
    encode_usc_owner(j, g);
    if (j->graphics_prepared)
    {
        status = encode_page_list(j);
        if (status == 0)
            status = encode_deflake(j);
        for (uint32_t s = 0; status == 0 && s < j->target_cache_count; s++)
            if (j->target_cache[s].valid && s != j->active_target_slot)
                status = encode_deflake_slot(j, s, j->target_cache[s].width,
                                             j->target_cache[s].height);
        if (status == 0)
            status = encode_allocator_records(j, g);
        if (status != 0)
        {
            j->scrub_detail = j->trace.detail;
            barrier(j);
            return status; /* not scrubbed: the rebind stays refused */
        }
    }
    /* Item 92: the firmware's ring counters, in step with the lists. */
    umad[0] = j->usc_directory.va >> 7;
    umad[1] = (uint64_t)UNIT_COUNT << 32;
    umad[2] = ((uint64_t)DIRECTORY_ENTRIES << 32) | UNIT_COUNT;
    umad[3] = 0;
    if (j->graphics_prepared && encode_slots(j, pb, umad) != 0)
        return AGXW_G17_JOB_ERR_ENCODE;
    write_slots(j, j->graphics_prepared ? pb : NULL, umad);
    memset(&j->compute_command, 0, sizeof(j->compute_command));
    barrier(j);
    j->needs_command = 1;
    j->scrub_bytes = bytes;
    j->scrubs++;
    j->scrubbed = 1;
    return 0;
}

/* Item 91: fail-closed. Only a bring-up build honours the opt-out. */
int agxw_g17_job_scrub_enforced(const struct agxw_g17_job *j)
{
#ifdef AGXW_G17_BRINGUP_UNSAFE_HANDOFF
    return j == NULL || (j->ops.flags & AGXW_G17_JOB_UNSAFE_NO_SCRUB) == 0u;
#else
    (void)j;
    return 1;
#endif
}

/* graphics_job.rs rebind_vm + m5_context.rs rebind (keep the context number)
 * + parameter_buffer.rs / graphics_usc.rs alias_into (same IOVA, backing,
 * PROT_GPU_SHARED_RW, guards). With flags == 0 (agxw_g17_job_rebind), requires
 * agxw_g17_job_scrub and unmapped target pages. Item 50 per-submit hand-off
 * (agxw_g17_job_handoff) passes NO_SCRUB | ALLOW_ALIASED: firmware-advanced
 * USC/PB ring counters stay intact (H6), already-aliased identical pool pages
 * are accepted and adopted (H4/H5), and guard pages must still be unmapped.
 * No firmware-visible byte is written here. */
int agxw_g17_job_rebind_ex(struct agxw_g17_job *j, const struct agxw_g17_job_vm *vm, uint32_t flags)
{
    static const struct ntasi_agx_uat_params geometry = {42, 42};
    struct agxw_g17_job_object **objects;
    uint8_t *obj_state; /* 0 = all unmapped, 1 = all aliased, 2 = partial */
    const int allow_aliased = (flags & AGXW_G17_JOB_REBIND_ALLOW_ALIASED) != 0u;
    const int no_scrub = (flags & AGXW_G17_JOB_REBIND_NO_SCRUB) != 0u;
    uint32_t count;

    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_rebind_ex(j, vm, flags);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_rebind_ex(j, vm, flags);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_rebind_ex(j, vm, flags);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_rebind_ex(j, vm, flags);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_rebind_ex(j, vm, flags);
    if (j == NULL || vm == NULL ||
        (flags & ~(AGXW_G17_JOB_REBIND_NO_SCRUB | AGXW_G17_JOB_REBIND_ALLOW_ALIASED)) != 0u)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    clear_prepared_command(j);
    objects = j->scratch_objects;
    obj_state = j->scratch_obj_state;
    j->handoff_detail = 0;
    if (!agxw_g17_job_handoff_ready(j))
    {
        j->handoff_detail = ((uint64_t)j->inflight_generation << 32) | j->generation;
        return AGXW_G17_JOB_ERR_STATE;
    }
    /* The installed channel configs, the descriptors and the SKSM entries name
     * j->context: the new VM takes that slot over, never another one. */
    if (vm->mapper == NULL || (!allow_aliased && vm->mapper == j->vm) || !vm->mapper->configured ||
        vm->mapper->geometry_id != 1u || vm->context != j->context ||
        (vm->ttb0 & TTB_VALID) == 0u || (vm->ttb1 & TTB_VALID) == 0u ||
        (vm->ttb0 >> 48) != vm->context || (vm->ttb1 >> 48) != vm->context)
    {
        j->handoff_detail = ((uint64_t)vm->context << 32) | 0x5e00u;
        return AGXW_G17_JOB_ERR_ARGUMENT;
    }
    /* Item 91: enforced for legacy device hand-off; skipped for Item 50
     * per-submit VM hand-off (H6). */
    if (!no_scrub && agxw_g17_job_scrub_enforced(j) && !j->scrubbed)
    {
        j->handoff_detail = AGXW_G17_JOB_NOT_SCRUBBED | j->scrubs;
        return AGXW_G17_JOB_ERR_STATE;
    }
    count = user_objects(j, objects);
    if (count == 0u)
        return AGXW_G17_JOB_ERR_STATE;
    /* Item 78 / Item 50 in the incoming VM: every guard page must be unmapped,
     * and every data page must be unmapped (or, with ALLOW_ALIASED, already
     * mapped to the exact same physical page and PTE). Checked for all objects
     * before mutating anything. */
    for (uint32_t i = 0; i < count; i++)
    {
        const struct agxw_g17_job_object *o = objects[i];
        const uint64_t span = o->bytes + (uint64_t)o->guards * PAGE;
        int has_unmapped = 0, has_mapped = 0;

        if (!o->mapped || o->bytes == 0u || (o->bytes & (PAGE - 1u)) != 0u ||
            o->bytes / PAGE > AGXW_G17_JOB_JOURNAL || !job_object_in_driver_bounds(j, o->va, span))
        {
            j->handoff_detail = o->va;
            return AGXW_G17_JOB_ERR_STATE;
        }
        for (uint64_t off = 0; off < o->bytes; off += PAGE)
        {
            uint64_t pa = 0, pte = 0, expected = 0;
            int tr = agxw_kernel_uat_translate(vm->mapper, o->va + off, &pa, &pte);
            if (tr == NTASI_AGX_UAT_ERR_UNMAPPED)
            {
                has_unmapped = 1;
                continue;
            }
            if (allow_aliased && tr == AGXW_KERNEL_UAT_OK &&
                ntasi_agx_uat_pte_encode(&geometry, o->memory.physical + off, &prot_user_rw,
                                         &expected) == 0 &&
                pa == o->memory.physical + off && pte == expected)
            {
                has_mapped = 1;
                continue;
            }
            j->handoff_detail = o->va + off;
            return AGXW_G17_JOB_ERR_MAPPING;
        }
        for (uint64_t off = o->bytes; off < span; off += PAGE)
        {
            uint64_t pa = 0, pte = 0;
            if (agxw_kernel_uat_translate(vm->mapper, o->va + off, &pa, &pte) !=
                NTASI_AGX_UAT_ERR_UNMAPPED)
            {
                j->handoff_detail = o->va + off;
                return AGXW_G17_JOB_ERR_MAPPING;
            }
        }
        obj_state[i] = !has_unmapped ? 1u : (!has_mapped ? 0u : 2u);
    }
    /* Item 91: a scrub serves one VM. From the first alias on, another
     * legacy hand-off needs a new one (a failed rebind leaves aliases behind). */
    j->scrubbed = 0;
    /* The same pages at the same addresses: nothing the firmware reads moves. */
    for (uint32_t i = 0; i < count; i++)
    {
        const struct agxw_g17_job_object *o = objects[i];
        const uint32_t pages = (uint32_t)(o->bytes / PAGE);
        int status = 0;
        uint32_t bad = UINT32_MAX;

        if (obj_state[i] == 1u)
        {
            status = agxw_kernel_uat_adopt_mapping(vm->mapper, o->va, pages);
            if (status != 0)
            {
                j->handoff_detail = map_detail(status, o->va);
                return AGXW_G17_JOB_ERR_MAPPING;
            }
            continue;
        }
        if (obj_state[i] == 0u)
        {
            status = agxw_kernel_uat_map_pages(vm->mapper, o->va,
                                               page_list(j, o->memory.physical, pages), pages,
                                               &prot_user_rw, j->journal, AGXW_G17_JOB_JOURNAL);
            if (status == AGXW_KERNEL_UAT_ERR_CONFLICT && allow_aliased)
                status = agxw_kernel_uat_reconcile_pages(
                    vm->mapper, o->va, page_list(j, o->memory.physical, pages), pages,
                    &prot_user_rw, j->journal, AGXW_G17_JOB_JOURNAL);
        }
        else
        {
            status = agxw_kernel_uat_adopt_mapping(vm->mapper, o->va, pages);
            if (status == 0)
                status = agxw_kernel_uat_reconcile_pages(
                    vm->mapper, o->va, page_list(j, o->memory.physical, pages), pages,
                    &prot_user_rw, j->journal, AGXW_G17_JOB_JOURNAL);
        }
        if (status == 0)
            bad = first_bad_leaf(vm->mapper, o->va, o->memory.physical, pages, &prot_user_rw);
        if (status != 0 || bad != UINT32_MAX)
        {
            j->handoff_detail = map_detail(status, o->va + (uint64_t)(bad == UINT32_MAX ? 0u : bad) * PAGE);
            return AGXW_G17_JOB_ERR_MAPPING;
        }
    }
    j->vm = vm->mapper;
    j->vm_ttb[0] = vm->ttb0;
    j->vm_ttb[1] = vm->ttb1;
    j->trace.user_root = vm->ttb0 & ~(TTB_VALID | (UINT64_C(0xffff) << 48));
    j->trace.empty_root = vm->ttb1 & ~(TTB_VALID | (UINT64_C(0xffff) << 48));
    j->trace.ttbat[0] = vm->ttb0;
    j->trace.ttbat[1] = vm->ttb1;
    j->needs_command = 1;
    j->handoffs++;
    return 0;
}

int agxw_g17_job_rebind(struct agxw_g17_job *j, const struct agxw_g17_job_vm *vm)
{
    return agxw_g17_job_rebind_ex(j, vm, 0u);
}

int agxw_g17_job_handoff(struct agxw_g17_job *j, const struct agxw_g17_job_vm *vm)
{
    return agxw_g17_job_rebind_ex(
        j, vm, AGXW_G17_JOB_REBIND_NO_SCRUB | AGXW_G17_JOB_REBIND_ALLOW_ALIASED);
}

int agxw_g17_job_handoff_fast(struct agxw_g17_job *j, const struct agxw_g17_job_vm *vm)
{
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_handoff_fast(j, vm);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_handoff_fast(j, vm);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_handoff_fast(j, vm);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_handoff_fast(j, vm);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_handoff_fast(j, vm);
    if (j == NULL || vm == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    clear_prepared_command(j);
    j->handoff_detail = 0;
    if (!agxw_g17_job_handoff_ready(j))
    {
        j->handoff_detail = ((uint64_t)j->inflight_generation << 32) | j->generation;
        return AGXW_G17_JOB_ERR_STATE;
    }
    if (vm->mapper == NULL || !vm->mapper->configured || vm->mapper->geometry_id != 1u ||
        vm->context != j->context || (vm->ttb0 & TTB_VALID) == 0u || (vm->ttb1 & TTB_VALID) == 0u ||
        (vm->ttb0 >> 48) != vm->context || (vm->ttb1 >> 48) != vm->context)
    {
        j->handoff_detail = ((uint64_t)vm->context << 32) | 0x5e00u;
        return AGXW_G17_JOB_ERR_ARGUMENT;
    }
    j->scrubbed = 0;
    j->vm = vm->mapper;
    j->vm_ttb[0] = vm->ttb0;
    j->vm_ttb[1] = vm->ttb1;
    j->trace.user_root = vm->ttb0 & ~(TTB_VALID | (UINT64_C(0xffff) << 48));
    j->trace.empty_root = vm->ttb1 & ~(TTB_VALID | (UINT64_C(0xffff) << 48));
    j->trace.ttbat[0] = vm->ttb0;
    j->trace.ttbat[1] = vm->ttb1;
    j->needs_command = 1;
    j->handoffs++;
    return 0;
}

/* Cold ownership uses real compute input, no graphics descriptor or generation. */
static int build_cold(struct agxw_g17_job *j, const void *payload, size_t bytes)
{
    struct agxw_g17_translated_compute t;
    struct agxw_g17_compute_registration reg;
    uint64_t umad[4];
    uint32_t outer[3];
    int status;
    if (!ttbat_names_vm(j))
        return AGXW_G17_JOB_ERR_STATE;
    if ((status = check_compute(j, payload, bytes, &j->refusal, &t)) != 0)
        return status;
    compute_registration(j, &reg);
    if (agxw_g17_compute_install_check(&t, &reg) != 0)
        return AGXW_G17_JOB_ERR_BUSY;
    read_outer(j, outer);
    if (!same3(outer, 0u) ||
        !all_zero(cluster(j, AGXW_G17_UMA_DESCRIPTOR) + USC_HARDWARE_ID * 32u, 32))
        return AGXW_G17_JOB_ERR_BUSY;
    if ((status = claim_context(j)) != 0)
        return status;
    enter(j, AGXW_G17_JOB_STAGE_USC);
    if ((status = build_usc(j)) != 0)
        return status;
    j->compact_next = job_compact_start(j);
    enter(j, AGXW_G17_JOB_STAGE_COMPUTE_STORAGE);
    if ((status = user_object(j, &j->compact_next, job_compact_end(j),
                             job_compute_storage_bytes(j), 2,
                             AGXW_G17_JOB_MEM_COMPUTE, &j->compute)) != 0 ||
        (status = allocate(j, AGXW_G17_JOB_MEM_KERNEL, JOB_BYTES, &j->graph)) != 0 ||
        (status = map_kernel(j, JOB_HIGH, &j->graph, &prot_fw_shared_rw)) != 0 ||
        (status = map_kernel(j, JOB_LOW, &j->graph, &prot_lower_rw)) != 0 ||
        (status = same_backing(j, &j->boot->mapper, JOB_HIGH, &j->boot->mapper, JOB_LOW, JOB_BYTES)) != 0)
        return status;
    j->trace.kernel_physical[AGXW_G17_JOB_K_GRAPH] = j->graph.physical;
    if ((status = validate_object(j, &j->usc_directory, job_aux_start(j), job_aux_end(j))) != 0 ||
        (status = validate_object(j, &j->usc_freelist, job_aux_start(j), job_aux_end(j))) != 0 ||
        (status = validate_object(j, &j->compute, job_compact_start(j), job_compact_end(j))) != 0)
        return status;
    for (uint32_t i = 0; i < USC_BLOCKS; i++)
        if ((status = validate_object(j, &j->usc_blocks[i], job_aux_start(j), job_aux_end(j))) != 0)
            return status;
    encode_usc_owner(j, j->graph.cpu);
    umad[0] = j->usc_directory.va >> 7;
    umad[1] = (uint64_t)UNIT_COUNT << 32;
    umad[2] = ((uint64_t)DIRECTORY_ENTRIES << 32) | UNIT_COUNT;
    umad[3] = 0;
    j->trace.retained = 1u;
    j->trace.published = 1u;
    j->published = 1u;
    write_slots(j, NULL, umad);
    agxw_g17_boot_invalidate(j->boot);
    barrier(j);
    j->compute_command = t;
    j->common_ready = 1;
    record_placements(j);
    return 0;
}

int agxw_g17_job_prepare_graphics_ex(struct agxw_g17_job *j, const void *command, size_t bytes,
                                     const struct agxw_g17_render_resource_plan *render_plan)
{
    int status;
    int pipelined;
    int reused_checked;
    if (j != NULL && j->boot != NULL && j->boot->config.g16 != NULL)
        return agxw_g16_job_prepare_graphics(j, command, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g15c != 0u)
        return agxw_g15_job_prepare_graphics(j, command, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_prepare_graphics(j, command, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g18g != 0u)
        return agxw_g18_job_prepare_graphics(j, command, bytes);
    if (j != NULL && j->boot != NULL && j->boot->config.is_g16x != 0u)
        return agxw_g16x_job_prepare_graphics(j, command, bytes);
    if (j == NULL || !j->common_ready || !j->published || j->faulted ||
        j->boot == NULL || !j->boot->running || j->boot->faulted ||
        !ttbat_names_vm(j))
        return AGXW_G17_JOB_ERR_STATE;
    pipelined = j->inflight_count > 0u;
    if (pipelined && !agxw_g17_job_can_pipeline(j, command, bytes))
        return AGXW_G17_JOB_ERR_STATE;
    reused_checked = pipelined && j->graphics_ready && j->checked_valid &&
                     command != NULL && j->checked_command == command &&
                     j->checked_bytes == bytes && j->checked_vm == j->vm;
    clear_prepared_command(j);
    if (j->graphics_ready)
    {
        const uint32_t saved_stage = j->trace.failed_stage;
        const int32_t saved_status = j->trace.status;
        const uint64_t saved_detail = j->trace.detail;
        /* The initial prepared command is still consumed by generation 1. */
        if (!pipelined && j->generation == 0u)
            return 0;
        if (command == NULL)
            return j->needs_command ? AGXW_G17_JOB_ERR_STATE : 0;
        status = reused_checked ? 0 : check_command(j, command, bytes, 0, &j->refusal);
        if (status == 0)
            status = apply_render_resource_plan(j, &j->next_controls, j->next_usc_required,
                                                render_plan, &j->refusal);
        j->trace.failed_stage = saved_stage;
        j->trace.status = saved_status;
        j->trace.detail = saved_detail;
        if (status != 0)
            return status;
        if (pipelined)
        {
            uint64_t match_mask = 0u;
            uint32_t match_count = target_cache_count_matches(
                j, j->next_parameters.width, j->next_parameters.height, j->next_parameters.layers,
                j->next_parameters.utile_config, NULL, &match_mask);
            int need_companion = target_cache_needs_companion(j, match_count, match_mask);
            if (!(match_count > 0u && !need_companion))
            {
                uint64_t sizes[6];
                struct agxw_g17_target_layout layout;
                if (target_object_bytes(j, j->next_parameters.width, j->next_parameters.height,
                                        j->next_parameters.layers, j->next_parameters.utile_width,
                                        j->next_parameters.utile_height, sizes, &layout) != 0 ||
                    (target_cache_find_pipelined_victim(j, sizes[0], sizes[1],
                                                        need_companion ? match_mask : 0u,
                                                        need_companion ? 0 : 1) < 0 &&
                     !(match_count > 0u && need_companion &&
                       j->target_cache_count == AGXW_G17_JOB_TARGET_CACHE_SLOTS &&
                       j->retired_target_count + 2u > AGXW_G17_JOB_RETIRED_TARGETS)))
                    return AGXW_G17_JOB_ERR_STATE;
            }
        }
        else
        {
            status = prepare_target(j);
            if (status != 0)
            {
                j->refusal.status = status;
                return status;
            }
        }
        j->prepared_command = command;
        j->prepared_command_bytes = bytes;
        j->prepared_vm = j->vm;
        j->prepared_generation = pipelined ? j->submitted_generation : j->generation;
        j->prepared_pipelined = pipelined ? 1u : 0u;
        j->prepared_valid = 1;
        return 0;
    }
    if (pipelined || !owner_retired(j))
        return AGXW_G17_JOB_ERR_BUSY;
    /* Translate before touching the retained owner. No shape exists yet. */
    if ((status = check_command(j, command, bytes, 0, &j->refusal)) != 0)
        return status;
    j->parameters = j->next_parameters;
    j->controls = j->next_controls;
    j->sample_size = j->next_sample_size;
    memcpy(j->usc_required, j->next_usc_required, sizeof(j->usc_required));
    if ((status = apply_render_resource_plan(j, &j->controls, j->usc_required, render_plan,
                                             &j->refusal)) != 0)
        return status;
    /* No job backing-release API: a failed extension is terminal and retained. */
    if ((status = build_parameter_buffer(j)) != 0 || (status = build_target(j)) != 0 ||
        (status = validate_user_objects(j)) != 0 || (status = apply_owned_state(j)) != 0 ||
        (status = build_job_graph(j)) != 0 || (status = build_queues(j)) != 0 ||
        (status = attach(j)) != 0)
    {
        fault(j);
        return status;
    }
    j->graphics_prepared = 1;
    record_placements(j);
    begin_generation(j, 1);
    if ((status = install(j)) != 0)
    {
        fault(j);
        return status;
    }
    j->needs_command = 0;
    return 0;
}

int agxw_g17_job_prepare_graphics(struct agxw_g17_job *j, const void *command, size_t bytes)
{
    return agxw_g17_job_prepare_graphics_ex(j, command, bytes, NULL);
}

static int job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                      const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                      const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes,
                      const struct agxw_g17_render_resource_plan *render_plan, int cold)
{
    struct agxw_g17_job_generation *g;
    int status;

    if (job == NULL || boot == NULL || ops == NULL || ops->allocate == NULL ||
        !pb_blocks_valid(ops->pb_block_count) || gfx_data_view == NULL ||
        vm == NULL || first == NULL || first_bytes == 0u)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (job->attempted)
        return AGXW_G17_JOB_ERR_STATE; /* one session per job */
    memset(job, 0, sizeof(*job));
    job->attempted = 1;
    job->ops = *ops;
    job->boot = boot;
    job->gfx_data = gfx_data_view;
    job->trace.magic = AGXW_G17_JOB_TRACE_MAGIC;
    job->trace.version = AGXW_G17_JOB_TRACE_VERSION;
    job->trace.size = (uint32_t)sizeof(job->trace);
    if ((status = admit_session(job)) != 0)
        return status;
    /* Item 82: a configured 42/42 mapper and a slot the firmware accepts. */
    enter(job, AGXW_G17_JOB_STAGE_USER_VM);
    if (vm->mapper == NULL || !vm->mapper->configured || vm->mapper->geometry_id != 1u ||
        vm->context < 5u || vm->context > 62u || (vm->ttb0 & TTB_VALID) == 0u ||
        (vm->ttb1 & TTB_VALID) == 0u || (vm->ttb0 >> 48) != vm->context || (vm->ttb1 >> 48) != vm->context)
        return fail(job, AGXW_G17_JOB_ERR_ARGUMENT, ((uint64_t)vm->context << 32) | 0x5e00u);
    job->vm = vm->mapper;
    job->external_vm = 1;
    job->context = vm->context;
    job->vm_ttb[0] = vm->ttb0;
    job->vm_ttb[1] = vm->ttb1;
    job->trace.user_root = vm->ttb0 & ~(TTB_VALID | (UINT64_C(0xffff) << 48));
    job->trace.empty_root = vm->ttb1 & ~(TTB_VALID | (UINT64_C(0xffff) << 48));
    /* Item 90 (boot 98): a second graph would collide with the first one's
     * fixed kernel VAs (map_kernel at JOB_HIGH, MAPPING after every user
     * object was allocated and mapped), and past them with its PB/UMA slots
     * and queues 10/11. Refused before anything is allocated. */
    enter(job, AGXW_G17_JOB_STAGE_JOB_GRAPH);
    if (graph_owned(job))
        return fail(job, AGXW_G17_JOB_ERR_BUSY,
                    AGXW_G17_JOB_GRAPH_OWNED | ((boot->job_contexts >> 5) & 0xffffu));
    if (cold)
    {
        status = build_cold(job, first, first_bytes);
        job->trace.retained = job->trace.allocations != 0u;
        return status;
    }
    /* Item 81: the first command translates against the client's mappings
     * before anything is allocated. */
    if ((status = build_rest(job, first, first_bytes, render_plan)) != 0)
    {
        job->trace.retained = job->trace.allocations != 0u;
        return status;
    }
    job->published = 1;
    job->trace.published = 1;
    job->trace.retained = 1;
    g = begin_generation(job, 1);
    if ((status = install(job)) != 0)
    {
        fault(job);
        end_generation(job, g, status);
        return status;
    }
    return 0;
}

int agxw_g17_job_open_ex(struct agxw_g17_job *j, struct agxw_g17_boot *boot,
                         const struct agxw_g17_job_ops *ops, const uint8_t *gfx,
                         const struct agxw_g17_job_vm *vm, const void *first, size_t bytes,
                         const struct agxw_g17_render_resource_plan *render_plan)
{
    if (boot != NULL && boot->config.g16 != NULL)
        return agxw_g16_job_open(j, boot, ops, gfx, vm, first, bytes); /* J715 G16G */
    if (boot != NULL && boot->config.is_g15c != 0u)
        return agxw_g15_job_open(j, boot, ops, gfx, vm, first, bytes);
    if (boot != NULL && boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_open(j, boot, ops, gfx, vm, first, bytes);
    if (boot != NULL && boot->config.is_g18g != 0u)
        return agxw_g18_job_open(j, boot, ops, gfx, vm, first, bytes);
    if (boot != NULL && boot->config.is_g16x != 0u)
        return agxw_g16x_job_open(j, boot, ops, gfx, vm, first, bytes);
    return job_open(j, boot, ops, gfx, vm, first, bytes, render_plan, 0);
}

int agxw_g17_job_open(struct agxw_g17_job *j, struct agxw_g17_boot *boot,
                       const struct agxw_g17_job_ops *ops, const uint8_t *gfx,
                       const struct agxw_g17_job_vm *vm, const void *first, size_t bytes)
{
    if (boot != NULL && boot->config.g16 != NULL)
        return agxw_g16_job_open(j, boot, ops, gfx, vm, first, bytes);
    if (boot != NULL && boot->config.is_g15c != 0u)
        return agxw_g15_job_open(j, boot, ops, gfx, vm, first, bytes);
    if (boot != NULL && boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_open(j, boot, ops, gfx, vm, first, bytes);
    if (boot != NULL && boot->config.is_g18g != 0u)
        return agxw_g18_job_open(j, boot, ops, gfx, vm, first, bytes);
    if (boot != NULL && boot->config.is_g16x != 0u)
        return agxw_g16x_job_open(j, boot, ops, gfx, vm, first, bytes);
    return job_open(j, boot, ops, gfx, vm, first, bytes, NULL, 0);
}

int agxw_g17_job_open_compute(struct agxw_g17_job *j, struct agxw_g17_boot *boot,
                               const struct agxw_g17_job_ops *ops, const uint8_t *gfx,
                               const struct agxw_g17_job_vm *vm, const void *first, size_t bytes)
{
    if (boot != NULL && boot->config.g16 != NULL)
        return agxw_g16_job_open_compute(j, boot, ops, gfx, vm, first, bytes);
    if (boot != NULL && boot->config.is_g15c != 0u)
        return agxw_g15_job_open_compute(j, boot, ops, gfx, vm, first, bytes);
    if (boot != NULL && boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_job_open_compute(j, boot, ops, gfx, vm, first, bytes);
    if (boot != NULL && boot->config.is_g18g != 0u)
        return agxw_g18_job_open_compute(j, boot, ops, gfx, vm, first, bytes);
    if (boot != NULL && boot->config.is_g16x != 0u)
        return agxw_g16x_job_open_compute(j, boot, ops, gfx, vm, first, bytes);
    return job_open(j, boot, ops, gfx, vm, first, bytes, NULL, 1);
}

int agxw_g17_job_run_triangle(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                              const struct agxw_g17_bundle *bundle,
                              const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                              const struct agxw_g17_job_expect *expect)
{
    struct agxw_g17_job_generation *first;
    uint32_t apps_before;
    int status;

    if (job == NULL || boot == NULL || bundle == NULL || ops == NULL || ops->allocate == NULL ||
        !pb_blocks_valid(ops->pb_block_count) || gfx_data_view == NULL || expect == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (boot->config.g16 != NULL)
        return AGXW_G17_JOB_ERR_UNSUPPORTED;
    if (job->attempted)
        return AGXW_G17_JOB_ERR_STATE; /* single-shot: a second job needs a reboot */
    memset(job, 0, sizeof(*job));
    job->attempted = 1;
    job->ops = *ops;
    job->boot = boot;
    job->gfx_data = gfx_data_view;
    job->trace.magic = AGXW_G17_JOB_TRACE_MAGIC;
    job->trace.version = AGXW_G17_JOB_TRACE_VERSION;
    job->trace.size = (uint32_t)sizeof(job->trace);
    apps_before = boot->trace.role[AGXW_G17_ROLE_GFX].app_count;

    if ((status = admit(job, bundle, expect)) != 0 || (status = build(job, bundle)) != 0)
    {
        /* Before publication: the session continues; nothing is freed. */
        job->trace.retained = job->trace.allocations != 0u;
        return status;
    }
    /* From installation on, memory may be visible to firmware: never unwind. */
    job->published = 1;
    job->trace.published = 1;
    job->trace.retained = 1;
    first = begin_generation(job, 1);
    status = install(job);
    if (status == 0 && (status = agxw_g17_job_submit(job, NULL, 0, 1u, expect)) == 0)
    {
        uint64_t tag = 0;
        while ((status = agxw_g17_job_service(job, &tag)) == AGXW_G17_JOB_SERVICE_PENDING)
            agxw_g17_boot_sleep(job->boot, POLL_US);
        if (status == AGXW_G17_JOB_SERVICE_RETIRED)
            status = 0;
    }
    {
        const struct agxw_g17_role_trace *r = &boot->trace.role[AGXW_G17_ROLE_GFX];
        job->trace.unsolicited = r->app_count - apps_before;
        if (r->app_count > apps_before && r->app_count <= AGXW_G17_TRACE_APP_MESSAGES)
            job->trace.unsolicited_message = r->app[r->app_count - 1u];
    }
    first->polls = job->trace.draw_polls;
    first->draw_counter = job->postmortem.draw_counter;
    first->split_polls = job->trace.split_polls; /* item 68, also on a failed wait */
    first->split_ta_end = job->trace.split_ta_end;
    first->fragment_counter = job->trace.split_counters[1];
    if (status != 0 && !job->faulted)
    {
        /* install() failed: submit and service fault on their own. */
        fault(job);
        end_generation(job, first, status);
    }
    return status;
}
