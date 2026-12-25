/* SPDX-License-Identifier: MIT */
/*
 * J516c (T6031, M3 Max, G15C, macOS 27.2 / 26B123 / RTKit-3514.41.1)
 * render & compute job engine, WDK-free and polled.
 *
 * Byte-verified against live J516c 26B123 hardware/firmware ABI and public Linux
 * asahi g15/g16/m3 backends (GPL-2.0-only OR MIT, MIT option used):
 *   - QueueInfo 26B123: +0x18=qinfo+0x80, +0x44=2, +0x48=0xffffffff, +0x4c=uuid, +0x78=sched_ctx
 *   - PB manager 26B123: +0x00=0, +0x08=slot, +0x0c=id, +0x10=0, +0x14=0,
 *     +0x1c=pages_fw, +0x24=pages_gpu, +0x2c=0x8000, +0x30=pages, +0x34=4096,
 *     +0x40=blocks_fw, +0x48=block_ctl_fw, +0x50=8191, +0x54=0x20000,
 *     +0x60=counter_fw, +0x78=+0x7c=8192
 *   - UMA manager 26B123: 0xa0 bytes, +0x00=self, +0x08=slot (1/33), +0x10=2,
 *     +0x14=state_gva, +0x1c=16384, +0x24=8192, +0x2c=8192, +0x30=list_gva,
 *     +0x40=4, +0x48=128, +0x4c=submitted_fw, +0x54=completed, +0x5c=excl (1/0),
 *     +0x84=1, +0x94=2
 *   - TA/FS/Compute V26B123 work containers (8-byte generation at 0x917/0xc5f/0x88b;
 *     completion at 0x91f/0xc67/0x893; auxiliary at 0x92f/0xc77/0x8a3; FS flag 0xc8b;
 *     Compute target 0x8b3, cached 0x8e0)
 *   - T6031 G15C 4-cluster compute regs (fresh=true, ptc=0x6000400020, dupm=0x3c000000140,
 *     0x1a0e9=0, 0x10071=usc_base) and native AGX3 TA/FS regs (0x10061/0x10069=usc_base)
 *   - USC window base = 0x100_0000_0000 (1 TiB, matching Mesa AGX_CHIP_G15C)
 */
#include "agxw_g15_job.h"
#include "agxw_g15_boot.h"
#include "agxw_profile.h"

#include <string.h>

/* ---- Constants --------------------------------------------------------------------- */

#define PAGE_SIZE UINT64_C(0x4000)
#define CHUNK_4M UINT64_C(0x400000)
#define CHUNK_4M_PAGES 256u

#define G15_USC_BASE UINT64_C(0x10000000000) /* 1 TiB: Mesa AGX_G17P_USC_WINDOW_BASE */
#define G15_COMPACT_BASE UINT64_C(0x1000000000)
#define G15_COMPACT_END UINT64_C(0x9000000000)
#define G15_VM_START UINT64_C(0x4000)
#define G15_VM_END ((UINT64_C(1) << 42) - UINT64_C(0x8000))

#define G15_QUEUE_CAP 256u
#define G15_UNITS 16u    /* Depth-16 hardware render pipelining (matches Mesa defer-kick cap) */
#define G15_CP_UNITS 24u /* Depth-24 hardware compute pipelining */
#define G15_ORDER_RING 64u /* Decoupled FIFO retirement ring (eliminates B3 HoL blocking) */
#define G15_TOTAL_INFLIGHT G15_ORDER_RING
#define G15_RENDER_WAIT_UUID 0x3d420u
#define G15_ACTIVE_CORES 40u
#define G15_UMA_BASE_SEEDS 8192u
#define G15_COMPUTE_AS_BUILD (1u << 2)
#define G15_COMPUTE_NO_QUERY_ACCESS (1u << 17)
#define G15_RENDER_NO_VERTEX_CLUSTERING (1u << 2)
#define G15_RENDER_FEW_PRIMITIVES (1u << 19)
#define G15_RENDER_FRAGMENT_BARRIERS (1u << 20)
#define G15_RENDER_STAGE_PREFIXES (1u << 23)
#define G15_RENDER_MESH_OUTPUT (1u << 26)
#define G15_UAPI_RENDER_STAGED_SIZE 480u
#define G15_CLUSTER_PB_PAGES 0x60u /* 4-cluster min_parameter_buffer_pages(4): 32 + 16 * 4 = 96 */
#define G15_CLUSTER_PB_PAGES_LINUX 0x5cu /* Linux g16/encode.rs 4-cluster: 28 + 16 * 4 = 92 */
#define G15_CLUSTER_CONTROL_G15 UINT64_C(0x200440) /* G15 native clustered TA (g15/encode.rs:654) */
#define G15_CLUSTER_CONTROL_M5 UINT64_C(0x280540)  /* 4-cluster M5 control word (m5/target.rs:18) */
#define G15_CLUSTER_INDEX UINT64_C(4)              /* cluster_control(4)[1] */
#define G15_CLUSTER_LAYERMETA_BYTES UINT64_C(0x4000) /* 0x100 * 64 segments (m5/target.rs:50) */
#define G15_CLUSTER_META2_BYTES UINT64_C(0x1280)    /* 4 * 0x300 + 0x680 (m5/target.rs:51) */
#define G15_CLUSTER_META3_BYTES UINT64_C(0x2800)    /* >= 4 * 0x5c0 = 0x1700 */
#define G15_CLUSTER_META4_BYTES UINT64_C(0x2000)    /* >= max(0x800, 0x1c00, (q+1)*512) */
#define G15_CLUSTER_META1_MIN_BYTES UINT64_C(0x4000)
#define G15_CLUSTER_META1_BLOCK_BYTES UINT64_C(0x44)
/* Max pipelined Gen1 RT compute kicks: each 40-core SCS allocation consumes
 * 40,040 UMA pages out of the 110,592-page compute UMA pool (108 x 4 MiB), so
 * at most 2 concurrent RT kicks (80,080 pages) fit without exhausting the pool. */
#define G15_RT_COMPUTE_MAX_PIPELINE 2u
_Static_assert(G15_ORDER_RING == 64u, "G15 order ring matches AGXW_G17R_MAX_INFLIGHT");

/* Shared PB configuration: 96 MiB heap = 768 blocks of 128 KiB (4 x 32 KiB pages),
 * managed by one single parameter_id=0 PB manager across all pipelined render slots
 * (matching macOS/Linux AGX; TA allocates blocks into per-slot scene/scene_list and
 * FS_FINALIZE returns them cleanly to the shared freelist). Sized for 4-cluster
 * vertex tiling + Early Tiling (FRAGMENT_BARRIERS). */
#define G15_PB_PAGE_BYTES UINT64_C(0x8000)
#define G15_PB_PAGES_PER_BLOCK 4u
#define G15_PB_BLOCK_BYTES UINT64_C(0x20000)
#define G15_PB_BLOCKS 768u
#define G15_PB_HEAP_CHUNKS 24u /* 24 x 4 MiB = 96 MiB */
#define G15_PB_MAX_BLOCKS 2048u
#define G15_PB_MAX_PAGES 8192u
#define G15_PB_K 4096u
#define G15_PB_PAGE_LIST_SIZE 0x8000u
#define G15_PB_BLOCK_LIST_SIZE 0x8000u

/* Render pass geometry capacities: 16 MiB TPC (4 x 4 MiB) on 4-cluster G15C,
 * 8 MiB TPC (2 x 4 MiB) on 2-cluster G15S; 8 MiB Tilemap (2 x 4 MiB);
 * 8 MiB CT (2 x 4 MiB) so 4096x4096 render targets (5.0 MiB CT + metadata)
 * stay on 4-cluster vertex tiling instead of falling back to single-cluster. */
#define G15_TPC_CHUNKS 4u
#define G15S_TPC_CHUNKS 2u
#define G15_TPC_BYTES (G15_TPC_CHUNKS * CHUNK_4M)
#define G15_TILEMAP_CHUNKS 2u
#define G15_TILEMAP_BYTES (G15_TILEMAP_CHUNKS * CHUNK_4M)
#define G15_CT_CHUNKS 2u
#define G15_CT_BYTES (G15_CT_CHUNKS * CHUNK_4M)
/* Shared render UMA allocator (slot 33):
 *  - 40-core G15C: 96 x 4 MiB = 384 MiB (98304 seeded 4 KiB pages, fits dual 40-core RT = 88272)
 *  - <=18-core G15S: 48 x 4 MiB = 192 MiB (49152 seeded 4 KiB pages, fits dual 18-core RT = 44228) */
#define G15_R_UMA_POOL_CHUNKS 96u
#define G15S_R_UMA_POOL_CHUNKS 48u
#define G15_R_UMA_STATE_BYTES 0x400000u
/* Shared compute UMA allocator (slot 1, 2.6x SCS provisioning rule):
 *  - 40-core G15C: 108 x 4 MiB = 432 MiB (110592 seeded 4 KiB pages)
 *  - <=18-core G15S: 56 x 4 MiB = 224 MiB (57344 seeded 4 KiB pages, fits 2.6x 18-core RT = 55039) */
#define G15_CP_UMA_POOL_CHUNKS 108u /* Compute: 108 x 4 MiB = 432 MiB (110592 pages) */
#define G15S_CP_UMA_POOL_CHUNKS 56u /* G15S compute: 56 x 4 MiB = 224 MiB (57344 pages) */
#define G15_CP_UMA_STATE_BYTES 0x400000u
_Static_assert(G15S_TPC_CHUNKS <= G15_TPC_CHUNKS &&
                   G15S_R_UMA_POOL_CHUNKS <= G15_R_UMA_POOL_CHUNKS &&
                   G15S_CP_UMA_POOL_CHUNKS <= G15_CP_UMA_POOL_CHUNKS,
               "G15S runtime pool sizing must fit static G15C storage arrays");

/* Client-VM VA placements (every one inside J516c driver range 0 or range 1). */
#define VA_CPOOL_BASE UINT64_C(0x7050000000)
#define VA_CPOOL(i) (VA_CPOOL_BASE + (uint64_t)(i) * CHUNK_4M)
#define VA_CSTATE (VA_CPOOL_BASE + (uint64_t)G15_CP_UMA_POOL_CHUNKS * CHUNK_4M)
#define VA_CLIST (VA_CSTATE + G15_CP_UMA_STATE_BYTES)
#define VA_CSLOT_BASE(k) (UINT64_C(0x7070000000) + (uint64_t)(k) * UINT64_C(0x00100000))
#define VA_CPREEMPT(k) (VA_CSLOT_BASE(k) + UINT64_C(0x000000))
#define VA_CAUX(k) (VA_CSLOT_BASE(k) + UINT64_C(0x010000))
#define VA_CCTX(k) (VA_CSLOT_BASE(k) + UINT64_C(0x020000))

#define VA_RPOOL_BASE UINT64_C(0x7010000000)
#define VA_RPOOL(i) (VA_RPOOL_BASE + (uint64_t)(i) * CHUNK_4M)
#define VA_RSTATE (VA_RPOOL_BASE + (uint64_t)G15_R_UMA_POOL_CHUNKS * CHUNK_4M)
#define VA_RLIST (VA_RSTATE + G15_R_UMA_STATE_BYTES)
#define VA_RAUX_BASE (VA_RLIST + UINT64_C(0x100000))
#define VA_RAUX(k) (VA_RAUX_BASE + (uint64_t)(k) * PAGE_SIZE)

#define VA_PB_HEAP(i) (UINT64_C(0x70c0000000) + (uint64_t)(i) * CHUNK_4M)
#define VA_TA_WORK_BASE UINT64_C(0x70e0000000)
#define VA_TA_WORK(k) (VA_TA_WORK_BASE + (uint64_t)(k) * PAGE_SIZE)
#define VA_FS_WORK_BASE UINT64_C(0x70e0100000)
#define VA_FS_WORK(k) (VA_FS_WORK_BASE + (uint64_t)(k) * PAGE_SIZE)
#define VA_CP_WORK(k) (UINT64_C(0x70e0200000) + (uint64_t)(k) * UINT64_C(0x10000))
#define VA_PB_PAGES UINT64_C(0x1074000000)
#define VA_SCENE_LIST_BASE UINT64_C(0x1074040000)
#define VA_SCENE_LIST(k) (VA_SCENE_LIST_BASE + (uint64_t)(k) * PAGE_SIZE)

#define VA_PASS_AUX_BASE UINT64_C(0x7030000000)
#define VA_PASS_AUX(k) (VA_PASS_AUX_BASE + (uint64_t)(k) * UINT64_C(0x20000))
#define VA_CT(k, i) \
    (UINT64_C(0x7080000000) + (uint64_t)(k) * UINT64_C(0x01000000) + (uint64_t)(i) * CHUNK_4M)
#define VA_TPC(k, i) \
    (UINT64_C(0x7090000000) + (uint64_t)(k) * UINT64_C(0x02000000) + (uint64_t)(i) * CHUNK_4M)
#define VA_TILEMAP(k, i) \
    (UINT64_C(0x7091000000) + (uint64_t)(k) * UINT64_C(0x02000000) + (uint64_t)(i) * CHUNK_4M)
#define VA_PRE_META_BASE UINT64_C(0x1006080000)
#define VA_PRE_META_STRIDE UINT64_C(0x10000) /* 4 x 16 KiB: pre[0..2] + heap_meta */
#define VA_HEAP_META(k) (VA_PRE_META_BASE + (uint64_t)(k) * VA_PRE_META_STRIDE + UINT64_C(0xc000))
#define VA_SCENE_USER_BASE UINT64_C(0x1006200000)
#define VA_SCENE_USER(k) (VA_SCENE_USER_BASE + (uint64_t)(k) * UINT64_C(0x10000))
_Static_assert(VA_RAUX(G15_UNITS) <= VA_PASS_AUX(0), "render UMA must not overlap pass_aux");
_Static_assert(VA_PASS_AUX(G15_UNITS) <= VA_CPOOL_BASE, "pass_aux must not overlap compute UMA");
_Static_assert(VA_CLIST + 0x4000u <= VA_CSLOT_BASE(0), "compute UMA must not overlap cslots");
_Static_assert(VA_CSLOT_BASE(G15_CP_UNITS) <= VA_CT(0, 0), "cslots must not overlap CT");
_Static_assert(VA_CT(0, G15_CT_CHUNKS) <= VA_CT(1, 0), "CT must not overlap next unit CT");
_Static_assert(VA_CT(G15_UNITS - 1u, G15_CT_CHUNKS) <= VA_TPC(0, 0), "CT must not overlap TPC");
_Static_assert(VA_TPC(0, G15_TPC_CHUNKS) <= VA_TILEMAP(0, 0), "TPC must not overlap tilemap");
_Static_assert(VA_TILEMAP(0, G15_TILEMAP_CHUNKS) <= VA_TPC(1, 0),
               "tilemap must not overlap next unit TPC");
_Static_assert(VA_TILEMAP(G15_UNITS - 1u, G15_TILEMAP_CHUNKS) <= VA_PB_HEAP(0),
               "TPC/tilemap must not overlap PB heap");
_Static_assert(VA_PB_HEAP(G15_PB_HEAP_CHUNKS) <= VA_TA_WORK(0), "PB heap must not overlap TA work");
_Static_assert(VA_TA_WORK(G15_UNITS) <= VA_FS_WORK(0), "TA work must not overlap FS work");
_Static_assert(VA_FS_WORK(G15_UNITS) <= VA_CP_WORK(0), "FS work must not overlap CP work");
_Static_assert(VA_CP_WORK(G15_CP_UNITS) <= UINT64_C(0x70f1000000),
               "CP work must not overlap ctx0 lower work allocator");
_Static_assert(VA_PB_PAGES + G15_PB_PAGE_LIST_SIZE <= VA_SCENE_LIST(0),
               "PB pages must not overlap scene_list");
_Static_assert(VA_SCENE_LIST(G15_UNITS) <= UINT64_C(0x1080000000),
               "scene_list must stay inside J516c driver range 1");
_Static_assert(VA_PRE_META_BASE + (uint64_t)G15_UNITS * VA_PRE_META_STRIDE <= VA_SCENE_USER_BASE,
               "pre/meta slab must not overlap scene_user slab");
_Static_assert(VA_SCENE_USER(G15_UNITS) <= VA_PB_PAGES,
               "scene_user slab must not overlap PB pages");
_Static_assert((uint64_t)G15_UNITS * UINT64_C(0x100) <= PAGE_SIZE,
               "render ITS slab fits one 16 KiB shared page");
_Static_assert((uint64_t)G15_UNITS * UINT64_C(0x400) <= PAGE_SIZE,
               "render barrier slab fits one 16 KiB FW page");
_Static_assert((uint64_t)G15_UNITS * UINT64_C(0x20000) <= CHUNK_4M &&
                   (uint64_t)G15_UNITS * VA_PRE_META_STRIDE <= CHUNK_4M &&
                   (uint64_t)G15_UNITS * UINT64_C(0x10000) <= UINT64_C(94) * PAGE_SIZE,
               "coalesced render slabs fit contiguous mapping caps");
_Static_assert(G15_R_UMA_POOL_CHUNKS * 2u <= 256u && G15_CP_UMA_POOL_CHUNKS * 2u <= 256u,
               "UMA pool table rows fit 16 KiB list");
_Static_assert(G15_PB_HEAP_CHUNKS + 1u + G15_CP_UMA_POOL_CHUNKS + 2u + G15_CP_UNITS * 4u +
                       G15_R_UMA_POOL_CHUNKS + 2u + 7u +
                       G15_UNITS * (G15_TPC_CHUNKS + G15_TILEMAP_CHUNKS + G15_CT_CHUNKS) <=
                   AGXW_G17_JOB_MAX_USER_OBJECTS,
               "G15C user objects fit AGXW_G17_JOB_MAX_USER_OBJECTS");

/* Work & sequence sizes (26B123). */
#define TA_WORK_SIZE 0x940u
#define TA_SEQ_SIZE 0x300u
#define TA_REGS_OFF 0x40u
#define TA_GENERATION_OFF 0x917u
#define TA_COMPLETION_OFF 0x91fu
#define TA_AUXILIARY_OFF 0x92fu
#define TA_FINALIZE_OFF 0x268u

#define FS_WORK_SIZE 0xca0u
#define FS_SEQ_SIZE 0x380u
#define FS_SEQ_SIZE_T6031 0x370u
#define FS_SEQ_SIZE_G15S 0x340u
#define FS_SEQ_SIZE_G16G 0x380u
#define FS_REGS_OFF 0x80u
#define FS_GENERATION_OFF 0xc5fu
#define FS_COMPLETION_OFF 0xc67u
#define FS_AUXILIARY_OFF 0xc77u
#define FS_FLAG_OFF 0xc8bu
#define FS_FINALIZE_OFF 0x280u
#define FS_FINALIZE_OFF_G16G 0x288u

#define CP_WORK_SIZE 0x2000u
#define CP_WORK_COPY_BYTES 0xc00u /* Active work header + embedded microsequence (0..0xc00) */
#define CP_SEQ_SIZE 0x300u
#define CP_REGS_OFF 0x20u
#define CP_SEQ_EMBED_OFF 0x900u
#define CP_NOTIFIER_OFF 0xc00u
#define CP_DESCRIPTOR_SIZE 0xa0u
#define CP_GENERATION_OFF 0x88bu
#define CP_COMPLETION_OFF 0x893u
#define CP_AUXILIARY_OFF 0x8a3u
#define CP_TARGET_OFF 0x8b3u
#define CP_FINALIZE_OFF 0x258u

#define SCENE_SIZE 0x4000u
#define SCENE_COPY_BYTES 0x700u /* Active scene header + initbm/barrier + timestamps (0..0x640) */
#define BARRIER_SIZE 0x40u
#define INITBM_SIZE 0x20u
#define QINFO_SIZE 0x24c0u
#define QSTATE_DONE 0x00u
#define QSTATE_READ 0x30u
#define QSTATE_WRITE 0x40u
#define QSTATE_CAP 0x50u
#define NOTIFIER_TA_REC 0x000u
#define NOTIFIER_FS_REC 0x200u
#define NOTIFIER_CP_REC 0x400u
#define UMA_COMPLETED_OFF 0x54u

/* Timeouts in microseconds (matching J813/Linux). */
#define REGISTER_TIMEOUT_US UINT64_C(2000000)
#define FIRST_RENDER_TIMEOUT_US UINT64_C(200000000)
#define NEXT_RENDER_TIMEOUT_US UINT64_C(30000000)
#define COMPUTE_TIMEOUT_US UINT64_C(30000000)
#define AS_BUILD_COMPUTE_TIMEOUT_US UINT64_C(60000000)

/* Must match AgxwG17rObjectProt in km/AppleAgxWddmUnifiedRender.c (LEAF_NC). */
static const struct ntasi_agx_uat_prot g15_user_prot = {1u, 2u, 1u, 0u, 2u, 0u, 1u};

/* ---- Register selector tables (T6031 G15C 4-cluster + 26B123 native AGX3) ---------- */

static const uint32_t g15_ta_sel[79] = {
    0x1748u,  0x10141u, 0x1c039u, 0x1c9c8u, 0x1c041u, 0x1c9d0u, 0x1c0a1u, 0x1c031u, 0x1c9c0u,
    0x1c051u, 0x1c061u, 0x10149u, 0x10139u, 0x10111u, 0x1c9b0u, 0x10119u, 0x1c9b8u, 0x1c958u,
    0x1c950u, 0x1c930u, 0x1c880u, 0x1c948u, 0x1c888u, 0x1c890u, 0x1c918u, 0x1c079u, 0x1c9d8u,
    0x1c089u, 0x1c9e0u, 0x16c41u, 0x1ca40u, 0x1c9a8u, 0x1c920u, 0x10151u, 0x1c199u, 0x1c1a1u,
    0x1c1a9u, 0x1c1b1u, 0x1c1b9u, 0x1c8f8u, 0x1c0b1u, 0x1c850u, 0x10131u, 0x10121u, 0x10129u,
    0x101b9u, 0x1c069u, 0x1c071u, 0x1c081u, 0x1c0a9u, 0x10171u, 0x10169u, 0xa309u,  0x1c8e0u,
    0x1c8e8u, 0x1c898u, 0x101e1u, 0x1c9e8u, 0x1a099u, 0x1a0a1u, 0x1a069u, 0x1a071u, 0x1a0c9u,
    0x1a0d1u, 0x101c9u, 0xd471u,  0x1a0f1u, 0x10799u, 0x1c830u, 0x1ca30u, 0x16c39u, 0x1c910u,
    0xa5a1u,  0xd419u,  0x1ca10u, 0x14a1u,  0xa349u,  0x10061u, 0x14308u,
};

static const uint32_t g15_fs_sel[84] = {
    0x1739u,  0x10009u, 0x15379u, 0x15381u, 0x15369u, 0x15371u, 0x15131u, 0x15139u, 0x100a1u,
    0x15069u, 0x15071u, 0x16058u, 0x10019u, 0x100b1u, 0x16030u, 0x100d9u, 0xa301u,  0x10791u,
    0x16098u, 0x15109u, 0x15101u, 0x15021u, 0x15211u, 0x15049u, 0x10051u, 0x15321u, 0x15301u,
    0x15309u, 0x15311u, 0x15319u, 0x15349u, 0x15351u, 0x15329u, 0x15331u, 0x15339u, 0x15341u,
    0x15231u, 0x15221u, 0x15239u, 0x15229u, 0x15401u, 0x15421u, 0x15409u, 0x15429u, 0x153c1u,
    0x15411u, 0x153c9u, 0x15431u, 0x153d1u, 0x15419u, 0x153d9u, 0x15439u, 0x16429u, 0x16060u,
    0x16431u, 0x10039u, 0x16020u, 0x16451u, 0x15359u, 0x100b8u, 0x16461u, 0x16090u, 0x101e9u,
    0x160a8u, 0x16068u, 0x160b8u, 0x1a0a9u, 0x1a0b1u, 0x1a079u, 0x1a081u, 0x1a0d9u, 0x1a0e1u,
    0x101c1u, 0xd469u,  0x1a0f9u, 0xa5a9u,  0xd429u,  0x160e0u, 0x1499u,  0xa341u,  0x1c838u,
    0x1ca28u, 0x10069u, 0x14048u,
};

static const uint32_t g15_cp_sel[25] = {
    0x1a510u, 0x1a420u, 0x1a4d0u, 0x1a4d8u, 0x1a4e0u, 0x1a4e8u, 0x1a440u, 0x1a458u,
    0x12091u, 0x101d9u,
    0x1a089u, 0x1a091u, 0x1a059u, 0x1a061u, 0x1a0b9u, 0x1a0c1u,
    0x101d1u, 0xd479u,  0x1a0e9u, 0x107a1u,
    0xa599u,  0xd411u,  0x1a540u, 0x14a9u,  0xa351u,
};

/* T8122 (G15G) / T6030 (G15S) 26B123 TA/FS selector tables (g16/fw/work.rs SEL_G15S). */
static const uint32_t g15s_ta_sel[74] = {
    0x10141u, 0x1c039u, 0x1c9c8u, 0x1c041u, 0x1c9d0u, 0x1c0a1u, 0x1c031u, 0x1c9c0u, 0x1c051u,
    0x1c061u, 0x10149u, 0x10139u, 0x10111u, 0x1c9b0u, 0x10119u, 0x1c9b8u, 0x1c958u, 0x1c950u,
    0x1c930u, 0x1c880u, 0x1c898u, 0x1c948u, 0x1c888u, 0x1c890u, 0x1c918u, 0x1c079u, 0x1c9d8u,
    0x1c089u, 0x1c9e0u, 0x16c41u, 0x1ca40u, 0x1c9a8u, 0x1c920u, 0x10151u, 0x1c199u, 0x1c1a1u,
    0x1c1a9u, 0x1c1b1u, 0x1c1b9u, 0x1c8f8u, 0x1c0b1u, 0x1c850u, 0x10131u, 0x10121u, 0x10129u,
    0x101b9u, 0x1c069u, 0x1c071u, 0x1c081u, 0x1c0a9u, 0x10171u, 0x10169u, 0x12099u, 0x101e1u,
    0x1c9e8u, 0x1a099u, 0x1a0a1u, 0x1a069u, 0x1a071u, 0x1a0c9u, 0x1a0d1u, 0x101c9u, 0xd471u,
    0x1a0f1u, 0x10799u, 0xa5a1u,  0xd419u,  0x1ca10u, 0x14a1u,  0xa349u,  0x1c830u, 0x1ca30u,
    0x16c39u, 0x1c910u,
};

static const uint32_t g15s_fs_sel[82] = {
    0x1739u,  0x10009u, 0x15379u, 0x15381u, 0x15369u, 0x15371u, 0x15131u, 0x15139u, 0x100a1u,
    0x15069u, 0x15071u, 0x16058u, 0x10019u, 0x100b1u, 0x16030u, 0x100d9u, 0x10791u, 0x16098u,
    0x15109u, 0x15101u, 0x15021u, 0x15211u, 0x15049u, 0x10051u, 0x15321u, 0x15301u, 0x15309u,
    0x15311u, 0x15319u, 0x15349u, 0x15351u, 0x15329u, 0x15331u, 0x15339u, 0x15341u, 0x15231u,
    0x15221u, 0x15239u, 0x15229u, 0x15401u, 0x15421u, 0x15409u, 0x15429u, 0x153c1u, 0x15411u,
    0x153c9u, 0x15431u, 0x153d1u, 0x15419u, 0x153d9u, 0x15439u, 0x16429u, 0x16060u, 0x16431u,
    0x10039u, 0x16020u, 0x16451u, 0x15359u, 0x100b8u, 0x16461u, 0x16090u, 0x120a1u, 0x101e9u,
    0x160a8u, 0x16068u, 0x160b8u, 0x1a0a9u, 0x1a0b1u, 0x1a079u, 0x1a081u, 0x1a0d9u, 0x1a0e1u,
    0x101c1u, 0xd469u,  0x1a0f9u, 0x1c838u, 0x1ca28u, 0xa5a9u,  0xd429u,  0x160e0u, 0x1499u,
    0xa341u,
};

/* T8132 (G16G, M4 HAL200) 26B123 TA/FS/Compute selector tables (g16/fw/work.rs SEL). */
static const uint32_t g16g_ta_sel[66] = {
    0x1748u,  0x10141u, 0x1c039u, 0x1c9c8u, 0x1c0a1u, 0x1c031u, 0x1c9c0u, 0x1c051u, 0x1c061u,
    0x10149u, 0x10139u, 0x10111u, 0x1c9b0u, 0x10119u, 0x1c9b8u, 0x1c958u, 0x1c950u, 0x1c930u,
    0x1c880u, 0x1c079u, 0x1c9d8u, 0x10151u, 0x1c199u, 0x1c1a1u, 0x1c1a9u, 0x1c1b1u, 0x1c1b9u,
    0x1c8f8u, 0x1c0b1u, 0x1c850u, 0x10131u, 0x10121u, 0x10129u, 0x101b9u, 0x1c069u, 0x1c071u,
    0x1c081u, 0x1c0a9u, 0x10171u, 0x10169u, 0xa309u,  0x1c8e0u, 0x1c8e8u, 0x1c898u, 0x101e1u,
    0x1c9e8u, 0x1a099u, 0x1a0a1u, 0x1a069u, 0x1a071u, 0x1a0c9u, 0x1a0d1u, 0x101c9u, 0xd471u,
    0x1a0f1u, 0x10799u, 0x1c830u, 0x1ca30u, 0x16c39u, 0x1c910u, 0xa5a1u,  0xd419u,  0x1ca10u,
    0x14a1u,  0xa349u,  0x10061u,
};

static const uint32_t g16g_fs_sel[82] = {
    0x1739u,  0x10009u, 0x15379u, 0x15381u, 0x15369u, 0x15371u, 0x15131u, 0x15139u, 0x100a1u,
    0x15069u, 0x15071u, 0x16058u, 0x10019u, 0x100b1u, 0x16030u, 0x100d9u, 0xa301u,  0x10791u,
    0x16098u, 0x15109u, 0x15101u, 0x15021u, 0x15211u, 0x15049u, 0x10051u, 0x15321u, 0x15301u,
    0x15309u, 0x15311u, 0x15319u, 0x15349u, 0x15351u, 0x15329u, 0x15331u, 0x15339u, 0x15341u,
    0x15231u, 0x15221u, 0x15239u, 0x15229u, 0x15401u, 0x15421u, 0x15409u, 0x15429u, 0x153c1u,
    0x15411u, 0x153c9u, 0x15431u, 0x153d1u, 0x15419u, 0x153d9u, 0x15439u, 0x16429u, 0x16060u,
    0x16431u, 0x10039u, 0x16020u, 0x16451u, 0x15359u, 0x100b8u, 0x16461u, 0x16090u, 0x101e9u,
    0x160a8u, 0x16068u, 0x1a0a9u, 0x1a0b1u, 0x1a079u, 0x1a081u, 0x1a0d9u, 0x1a0e1u, 0x101c1u,
    0xd469u,  0x1a0f9u, 0xa5a9u,  0xd429u,  0x160e0u, 0x1499u,  0xa341u,  0x1c838u, 0x1ca28u,
    0x10069u,
};

static const uint32_t g16g_cp_sel[25] = {
    0x1a510u, 0x1a420u, 0x1a4d0u, 0x1a4d8u, 0x1a4e0u, 0x1a4e8u, 0x1a440u, 0x1a458u,
    0x101d9u,
    0x1a089u, 0x1a091u, 0x1a059u, 0x1a061u, 0x1a0b9u, 0x1a0c1u,
    0x101d1u, 0xd479u,  0x1a0e9u, 0x107a1u,
    0xa599u,  0xd411u,  0x1a540u, 0x14a9u,  0xa351u,  0x10071u,
};

/* ---- State structures -------------------------------------------------------------- */

struct g15_kobj {
    struct agxw_g17_job_memory mem;
    uint64_t va;
    uint64_t lower_va;
};

struct g15_queue {
    struct g15_kobj qinfo;
    struct g15_kobj qstate;
    struct g15_kobj ring;
    struct g15_kobj job_list;
    struct g15_kobj user_stamp;
    struct g15_kobj fw_stamp;
    uint32_t head;
    uint32_t target_stamp;
};

struct g15_scratch_req {
    uint16_t pages;
    uint8_t enabled;
    uint8_t pad[5];
    uint64_t size_word;
    uint64_t window;
    uint64_t stack;
    uint64_t tail;
};

struct g15_ift {
    uint64_t pool;
    uint64_t pool_bytes;
    uint64_t default_program;
    uint64_t default_control;
    uint32_t first;
    uint32_t count;
    uint8_t enabled;
    uint8_t pad[7];
};

struct g15_stage_rt {
    struct g15_ift ift;
    struct g15_scratch_req scs;
};

struct g15_compute_unit {
    struct agxw_g17_job_object preempt;
    struct agxw_g17_job_object aux;
    struct agxw_g17_job_object ctx_store;
    struct agxw_g17_job_object work_user;
    uint64_t aux_fw;
    struct g15_kobj work;
    struct g15_kobj its;
    struct g15_kobj prev_barrier;
    uint32_t last_gen;
    uint64_t last_ttb0;
    uint8_t scrubbed;
    uint8_t was_rt;
    uint8_t preempt_dirty;
    uint8_t pad_cu;
};

struct g15_inflight_compute {
    uint32_t generation;
    uint32_t unit;
    uint32_t cp_stamp;
    uint32_t cp_start;
    uint32_t cp_head;
    uint32_t cp_ch_start;
    uint32_t cp_ch_prod;
    uint32_t polls;
    uint64_t uma_target;
    uint64_t tag;
    uint64_t since;
    uint64_t cs_base;
    uint64_t cs_end;
    uint32_t flags;
    uint8_t is_rt;
    uint8_t scs_enabled;
    uint8_t ift_enabled;
    uint8_t pad_ic;
    uint32_t scs_pages;
};

struct g15_render_unit {
    /* Per-pass inline UMA aux & PB scene list */
    struct agxw_g17_job_object aux;
    struct agxw_g17_job_object scene_list;
    uint64_t aux_fw;

    /* Pass slot */
    struct agxw_g17_job_object tpc[G15_TPC_CHUNKS];
    struct agxw_g17_job_object tilemap[G15_TILEMAP_CHUNKS];
    struct agxw_g17_job_object ct[G15_CT_CHUNKS]; /* 8 MiB (2 x 4 MiB) 4-cluster vertex clustering + metadata buffer */
    struct agxw_g17_job_object pass_aux;
    struct agxw_g17_job_object pre[3];
    struct agxw_g17_job_object heap_meta;
    struct agxw_g17_job_object scene_user;
    struct agxw_g17_job_object ta_work_user;
    struct agxw_g17_job_object fs_work_user;
    uint64_t tpc_fw;
    uint64_t scratch_fw;
    struct g15_kobj ta_work;
    struct g15_kobj fs_work;
    struct g15_kobj ta_seq;
    struct g15_kobj fs_seq;
    struct g15_kobj scene;
    struct g15_kobj its; /* AGXW_G15_PROT_SHARED: CPU-coherent TA/FS timestamps */
    struct g15_kobj own_barrier;
    struct g15_kobj prev_barrier;
    struct g15_kobj fs_prev_barrier;
    struct g15_kobj fs_cp_barrier;
    uint64_t tpc_dirty;
    uint64_t tilemap_dirty;
    uint64_t ct_dirty;
    uint64_t ct_meta_off;
    uint64_t ct_last_bytes;
    uint64_t last_ttb0;
    uint32_t last_gen;
    uint8_t clean;
    uint8_t was_clustered;
    uint8_t pad_ru[2];
};

struct g15_stage_prefixes {
    uint16_t ta_cdm_barrier;
    uint16_t ta_vdm_barrier;
    uint8_t valid;
    uint8_t pad[3];
    uint64_t ta_prior_cdm;
    uint64_t ta_prior_vdm;
};

struct g15_cluster_layout {
    uint64_t ct;
    uint64_t layermeta;
    uint64_t m1;
    uint64_t m2;
    uint64_t m3;
    uint64_t m4;
    uint64_t control;
    uint64_t pb_pages;
    uint64_t bytes;
    uint64_t meta_off;
    int enabled;
};

struct g15_geometry {
    uint32_t tx, ty, bx, by, sx, sy;
    uint32_t pixels, screen, blocks, tiles;
    uint32_t region_stride, tpc_stride, isp_blocks, utile_config;
    uint32_t layer_mode, tilebuffer_control, tile_mode, isp_control;
    uint64_t e, x_blocks, y_blocks, tilemap_bytes, tpc_bytes, layer_metadata, native_tiles;
};

struct g15_inflight_render {
    uint32_t generation;
    uint32_t unit;
    uint32_t ta_stamp;
    uint32_t fs_stamp;
    uint32_t ta_start;
    uint32_t ta_head;
    uint32_t fs_start;
    uint32_t fs_head;
    uint32_t ta_ch_start;
    uint32_t ta_ch_prod;
    uint32_t fs_ch_start;
    uint32_t fs_ch_prod;
    uint64_t uma_target;
    uint64_t tag;
    uint64_t vdm_base;
    uint64_t since;
    uint32_t polls;
    uint32_t flags;
    uint16_t width;
    uint16_t height;
    uint8_t utile_width;
    uint8_t utile_height;
    uint8_t is_rt;
    uint8_t pad;
};

struct agxw_g15_job_state {
    struct agxw_g17_job_memory self_mem;

    /* Shared queue graph (context-0 only) */
    struct g15_kobj sched_ctx;
    struct g15_kobj render_notifier;
    struct g15_kobj render_threshold;
    struct g15_kobj compute_notifier;
    struct g15_kobj compute_threshold;
    struct g15_kobj legacy_empty;
    struct g15_kobj reg_barrier;
    struct g15_queue q_ta;
    struct g15_queue q_fs;
    struct g15_queue q_cp;

    /* Shared 64 MiB PB heap & single PB manager (parameter_id = 0, initbm once) */
    struct agxw_g17_job_object pb_heap[G15_PB_HEAP_CHUNKS];
    struct agxw_g17_job_object pb_pages;
    uint64_t pb_pages_fw;
    struct g15_kobj pb_records; /* +0x000 mgr, +0x100 ctl, +0x200 cnt, +0x300 misc, +0x400 initbm */
    struct g15_kobj pb_blocks;
    uint8_t pb_exposed;
    uint8_t pad_pb[7];

    /* Shared 64 MiB render UMA allocator (slot 33, 16384 seeded pages) */
    struct agxw_g17_job_object r_pool[G15_R_UMA_POOL_CHUNKS];
    struct agxw_g17_job_object r_state;
    struct agxw_g17_job_object r_list;
    struct g15_kobj r_descriptor;
    struct g15_kobj r_submitted_obj;
    uint64_t r_uma_submitted;
    uint8_t r_uma_exposed;
    uint8_t pad_r_uma[7];

    /* Shared 128 MiB compute UMA allocator (slot 1, 32768 seeded pages) */
    struct agxw_g17_job_object cp_pool[G15_CP_UMA_POOL_CHUNKS];
    struct agxw_g17_job_object cp_state;
    struct agxw_g17_job_object cp_list;
    struct g15_kobj cp_descriptor;
    struct g15_kobj cp_counter;
    uint64_t cp_submitted;
    uint8_t cp_exposed;
    uint8_t pad_cp_uma[7];

    /* Shared render-unit slabs coalesced across all G15_UNITS */
    struct agxw_g17_job_object r_aux_slab;
    struct agxw_g17_job_object r_scene_list_slab;
    struct agxw_g17_job_object r_pass_aux_slab;
    struct agxw_g17_job_object r_pre_meta_slab;
    struct agxw_g17_job_object r_scene_user_slab;
    struct agxw_g17_job_object r_ta_work_slab;
    struct agxw_g17_job_object r_fs_work_slab;
    struct g15_kobj r_seqs;
    struct g15_kobj r_scenes;
    struct g15_kobj r_its;
    struct g15_kobj r_barriers;

    /* Pipelined compute work slots (depth 12) and pipelined render pass slots (depth 16) */
    struct g15_compute_unit compute[G15_CP_UNITS];
    struct g15_render_unit render[G15_UNITS];

    /* Runtime sequencing */
    uint8_t binding_generation; /* 1..255, incremented per VM switch */
    uint8_t next_render_unit;
    uint8_t next_compute_unit;
    uint8_t inflight_is_compute;
    uint8_t inflight_unit;
    uint8_t has_cached_render;
    uint8_t last_submitted_is_compute;
    uint8_t prev_render_was_initbm;
    uint8_t post_recovery_resync;
    uint32_t draw_ordinal;
    uint32_t compute_ordinal;
    uint32_t inflight_head;
    uint32_t inflight_count;
    struct g15_inflight_render inflight[G15_UNITS];
    uint32_t cp_inflight_head;
    uint32_t cp_inflight_count;
    struct g15_inflight_compute cp_inflight[G15_CP_UNITS];
    uint8_t order_is_compute[G15_TOTAL_INFLIGHT];
    uint8_t order_done[G15_TOTAL_INFLIGHT];
    uint32_t order_gen[G15_TOTAL_INFLIGHT];
    uint64_t order_tag[G15_TOTAL_INFLIGHT];
    uint32_t order_head;
    uint32_t order_count;
    struct {
        uint32_t gen;
        uint32_t pad;
        uint64_t ts[4];
    } r_ts_cache[64];
    struct {
        uint32_t gen;
        uint32_t pad;
        uint64_t ts[2];
    } cp_ts_cache[64];
    uint32_t inflight_rt_compute;
    uint32_t inflight_rt_render;
    uint32_t inflight_cp_stamp;
    uint32_t aux_poll_ctr;
    uint64_t inflight_uma_target;
    uint32_t inflight_cp_head;

    /* Per-context exact prior_vdm/prior_cdm ordinal lookup (maps context command
     * ordinals to exact VM draw_ordinal / compute_ordinal so prior != 0 avoids
     * false cross-engine BarrierType::Hold stalls on unrelated previous submits).
     * Keyed on (vm_ttb0, ctx_key) where ctx_key packs (ContextGen << 32 | ContextId)
     * so recycled ContextIds + VidMm root pages never inherit a destroyed context's
     * ordinals and silently drop cross-submit barriers. */
#define G15_CTX_ORDS_CAP 32u
    struct {
        uint64_t vm_ttb0;
        uint64_t ctx_key;
        uint64_t vdm_submitted;
        uint64_t cdm_submitted;
        uint32_t vdm_ring[256];
        uint32_t cdm_ring[256];
    } ctx_ords[G15_CTX_ORDS_CAP];
    uint64_t cur_ctx_key;
    uint32_t ctx_ord_evict;
    uint32_t cluster_ta_mode; /* 0=off, 1=0x200440 (G15), 2=0x280540 (M5) */
    uint32_t barrier_mode;    /* 0=user+user/hold, 1=fw+fw/hold, 2=fw+user/hold, 3=fw+fw/stamp0, 4=user+fw/hold */
    uint32_t scrub_mode;      /* 0=full fast scrub, 1=skip ct body, 2=skip ct body+tpc, 3=skip ct+tpc, 4=skip ct+tpc+cluster aux */
    uint32_t r_uma_pool_chunks;
    uint32_t cp_uma_pool_chunks;
    uint32_t tpc_chunks;
    uint32_t has_ct;
    uint32_t pad_cluster_ta;

    /* Per-submit barrier tracking for exact Compute <-> Render & Render <-> Render overlap */
    uint32_t cur_submit_fence;
    uint32_t submit_base_fs_ord;
    uint32_t submit_base_cp_ord;
    uint32_t submit_vdm_count;
    uint32_t submit_cdm_count;
    uint32_t submit_vdm_ords[128];
    uint32_t submit_cdm_ords[128];
    uint32_t cp_waited_fs_ord;
    uint32_t ta_waited_cp_ord;
    uint32_t ta_waited_fs_ord;
    uint32_t fs_waited_cp_ord;
    uint16_t pending_vdm_barrier;
    uint16_t pending_cdm_barrier;
    uint8_t have_explicit_barriers;
    uint8_t force_cross_slot_barrier;
    uint8_t pad_bar[2];

    /* Cached parsed commands */
    struct agxw_g17_render_command last_render;
    struct g15_stage_rt last_render_rt[2];
    struct g15_stage_prefixes last_render_stage;
    struct agxw_g17_compute_command last_compute;
    struct g15_stage_rt last_compute_rt;

    /* Flat census of all user-VM objects (<= 165, within AGXW_G17_JOB_MAX_USER_OBJECTS) */
    struct agxw_g17_job_object *all_objects[AGXW_G17_JOB_MAX_USER_OBJECTS];
    uint32_t all_object_count;

    /* Cached host-RAM scratch buffers (never on kernel stack, never uncached WC) */
    uint8_t scratch_ta_work[TA_WORK_SIZE];
    uint8_t scratch_ta_seq[TA_SEQ_SIZE];
    uint8_t scratch_fs_work[FS_WORK_SIZE];
    uint8_t scratch_fs_seq[FS_SEQ_SIZE];
    uint8_t scratch_cp_work[CP_WORK_SIZE];
    uint8_t scratch_cp_seq[CP_SEQ_SIZE];
    uint8_t scratch_scene[SCENE_COPY_BYTES];
    uint8_t scratch_old_desc[CP_DESCRIPTOR_SIZE];
};

/* ---- Little-endian & volatile shared-memory helpers -------------------------------- */

static inline void put8(uint8_t *b, size_t o, uint8_t v) { b[o] = v; }
static inline void put16(uint8_t *b, size_t o, uint16_t v)
{
    b[o + 0] = (uint8_t)(v & 0xffu);
    b[o + 1] = (uint8_t)(v >> 8);
}
static inline void put32(uint8_t *b, size_t o, uint32_t v)
{
    b[o + 0] = (uint8_t)(v & 0xffu);
    b[o + 1] = (uint8_t)((v >> 8) & 0xffu);
    b[o + 2] = (uint8_t)((v >> 16) & 0xffu);
    b[o + 3] = (uint8_t)((v >> 24) & 0xffu);
}
static inline void put64(uint8_t *b, size_t o, uint64_t v)
{
    put32(b, o, (uint32_t)(v & 0xffffffffu));
    put32(b, o + 4u, (uint32_t)(v >> 32));
}
static inline uint32_t get32_v(const uint8_t *b, size_t o)
{
    const volatile uint32_t *p = (const volatile uint32_t *)(const void *)(b + o);
    return *p;
}
static inline void put32_v(uint8_t *b, size_t o, uint32_t v)
{
    volatile uint32_t *p = (volatile uint32_t *)(void *)(b + o);
    *p = v;
}
static inline uint64_t get64_unaligned_v(const uint8_t *b, size_t o)
{
    /* Stable hi/lo/hi read of an unaligned firmware-owned u64 (e.g. +0x54). */
    for (unsigned i = 0; i < 4u; i++)
    {
        uint32_t hi1 = get32_v(b, o + 4u);
        uint32_t lo = get32_v(b, o);
        uint32_t hi2 = get32_v(b, o + 4u);
        if (hi1 == hi2)
            return ((uint64_t)hi1 << 32) | (uint64_t)lo;
    }
    return ((uint64_t)get32_v(b, o + 4u) << 32) | (uint64_t)get32_v(b, o);
}
static inline void put64_v(uint8_t *b, size_t o, uint64_t v)
{
    volatile uint64_t *p = (volatile uint64_t *)(void *)(b + o);
    *p = v;
}

static inline uint64_t div_round_up64(uint64_t n, uint64_t d) { return (n + d - 1u) / d; }
static inline uint64_t align64(uint64_t n, uint64_t a) { return (n + a - 1u) & ~(a - 1u); }
static inline uint64_t compact_va(uint64_t gva) { return gva - G15_COMPACT_BASE; }
static inline uint32_t stamp_of(uint32_t ordinal) { return ordinal * 0x100u; }

static inline int stamp_reached(uint32_t obs, uint32_t own, uint32_t tail)
{
    return (uint32_t)(obs - own) <= (uint32_t)(tail - own);
}

static inline int ring_passed(uint32_t cur, uint32_t start, uint32_t head, uint32_t tail,
                              uint32_t cap)
{
    uint32_t dc = (cur + cap - start) % cap;
    uint32_t dh = (head + cap - start) % cap;
    uint32_t dt = (tail + cap - start) % cap;
    return dh <= dc && dc <= dt;
}

static uint32_t u32_log2(uint32_t v)
{
    uint32_t r = 0u;
    while (v > 1u)
    {
        v >>= 1u;
        r++;
    }
    return r;
}

static uint64_t now_counter(const struct agxw_g17_boot *b)
{
    return (b != NULL && b->ops.counter != NULL) ? b->ops.counter(b->ops.context) : 0u;
}

static void mem_barrier(struct agxw_g17_boot *b)
{
    if (b != NULL && b->ops.barrier != NULL)
        b->ops.barrier(b->ops.context);
}

static int deadline_expired(const struct agxw_g17_boot *b, uint64_t since, uint64_t budget_us,
                            uint32_t polls, uint32_t max_polls)
{
    if (b != NULL && b->ops.counter != NULL && b->ticks_per_us != 0u)
    {
        uint64_t now = b->ops.counter(b->ops.context);
        uint64_t budget_ticks = budget_us * (uint64_t)b->ticks_per_us;
        if (now > since)
            return (now - since >= budget_ticks) ? 1 : 0;
    }
    return polls >= max_polls;
}

static void capture_job_fault_diag(struct agxw_g17_job *j)
{
    if (j == NULL || !j->published)
        return;
    struct agxw_g15_job_state *gs = (struct agxw_g15_job_state *)j->g15;
    struct agxw_g15_boot_state *bs =
        (j->boot != NULL) ? (struct agxw_g15_boot_state *)j->boot->g15 : NULL;
    if (gs != NULL && bs != NULL && gs->inflight_is_compute)
    {
        const struct g15_inflight_compute *head_cp =
            (gs->cp_inflight_count > 0u) ? &gs->cp_inflight[gs->cp_inflight_head] : NULL;
        if (head_cp != NULL)
        {
            uint64_t now_t = now_counter(j->boot);
            j->parameters.encoder = head_cp->cs_base;
            if (bs->diag_words[0] == 0u)
                bs->diag_words[0] = (now_t >= head_cp->since) ? (now_t - head_cp->since) : 0u;
            if (bs->diag_words[1] == 0u && head_cp->unit < G15_CP_UNITS)
            {
                uint64_t ts0 = get64_unaligned_v(gs->compute[head_cp->unit].work.mem.cpu, 0x7ecu);
                if (ts0 == 0u)
                    ts0 = get64_unaligned_v(gs->compute[head_cp->unit].its.mem.cpu, 0u);
                bs->diag_words[1] = ts0;
            }
        }
        if (bs->diag_words[2] == 0u)
        {
            if (head_cp != NULL)
                bs->diag_words[2] =
                    ((uint64_t)head_cp->scs_enabled) |
                    ((uint64_t)head_cp->ift_enabled << 1) |
                    ((uint64_t)(head_cp->scs_pages & 0xffffu) << 16) |
                    ((uint64_t)head_cp->flags << 32);
            else
                bs->diag_words[2] =
                    ((uint64_t)(gs->last_compute_rt.scs.enabled != 0u ? 1u : 0u)) |
                    ((uint64_t)(gs->last_compute_rt.ift.enabled != 0u ? 1u : 0u) << 1) |
                    ((uint64_t)gs->last_compute_rt.scs.pages << 16) |
                    ((uint64_t)gs->last_compute.flags << 32);
        }
        if (bs->diag_words[3] == 0u)
            bs->diag_words[3] =
                ((uint64_t)(get32_v(gs->q_cp.qstate.mem.cpu, QSTATE_DONE) & 0xffu) << 48) |
                ((uint64_t)(gs->order_count & 0xffu) << 40) |
                ((uint64_t)(gs->cp_inflight_count & 0xffu) << 32) |
                (uint64_t)get32_v(gs->q_cp.user_stamp.mem.cpu, 0u);
        bs->diag_words[4] = head_cp != NULL ? head_cp->cs_base : gs->last_compute.control_stream_base;
        bs->diag_words[5] = head_cp != NULL ? head_cp->cs_end : gs->last_compute.control_stream_end;
        bs->diag_words[6] = ((uint64_t)get32_v(gs->q_cp.fw_stamp.mem.cpu, 0u) << 32) |
                            (uint64_t)gs->inflight_cp_stamp;
        bs->diag_words[7] =
            ((uint64_t)get32_v(gs->q_cp.qstate.mem.cpu, QSTATE_READ) << 48) |
            ((uint64_t)get32_v(gs->q_cp.qstate.mem.cpu, QSTATE_WRITE) << 32) |
            (get64_unaligned_v(gs->cp_descriptor.mem.cpu, UMA_COMPLETED_OFF) & 0xffffffffu);
        if (gs->cp_descriptor.mem.cpu != NULL)
        {
            const uint8_t *cd = (const uint8_t *)gs->cp_descriptor.mem.cpu;
            bs->scs_regs[6] = (uint64_t)get32_v(cd, 0x20u) |
                              ((uint64_t)get32_v(cd, 0x24u) << 32);
            bs->scs_regs[7] = (uint64_t)get32_v(cd, 0x2cu) |
                              ((uint64_t)get32_v(cd, 0x48u) << 32);
        }
    }
    else if (gs != NULL && bs != NULL && !gs->inflight_is_compute)
    {
        const struct g15_inflight_render *head_slot =
            (gs->inflight_count > 0u) ? &gs->inflight[gs->inflight_head] : NULL;
        if (head_slot != NULL && head_slot->unit < G15_UNITS)
        {
            const struct g15_render_unit *ru = &gs->render[head_slot->unit];
            uint64_t now_t = now_counter(j->boot);
            j->parameters.encoder = head_slot->vdm_base;
            uint64_t ta_rd = get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_READ) & 0xffu;
            uint64_t ta_wr = get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_WRITE) & 0xffu;
            uint64_t ta_hd = head_slot->ta_head & 0xffu;
            uint64_t fs_rd = get32_v(gs->q_fs.qstate.mem.cpu, QSTATE_READ) & 0xffu;
            uint64_t fs_wr = get32_v(gs->q_fs.qstate.mem.cpu, QSTATE_WRITE) & 0xffu;
            uint64_t fs_hd = head_slot->fs_head & 0xffu;
            uint64_t flags_hi =
                ((uint64_t)(agxw_g15_boot_channel_idle(j->boot, AGXW_G15_CHANNEL_TA) ? 1u : 0u) << 48) |
                ((uint64_t)(agxw_g15_boot_channel_idle(j->boot, AGXW_G15_CHANNEL_FS) ? 1u : 0u) << 49) |
                ((uint64_t)(bs->halted ? 1u : 0u) << 50) |
                ((uint64_t)(head_slot->unit & 3u) << 51) |
                ((uint64_t)(stamp_reached(get32_v(gs->q_ta.user_stamp.mem.cpu, 0u), head_slot->ta_stamp, gs->q_ta.target_stamp) ? 1u : 0u) << 53) |
                ((uint64_t)(stamp_reached(get32_v(gs->q_fs.user_stamp.mem.cpu, 0u), head_slot->fs_stamp, gs->q_fs.target_stamp) ? 1u : 0u) << 54);
            if (bs->diag_words[1] == 0u)
                bs->diag_words[1] = ta_rd | (ta_wr << 8) | (ta_hd << 16) | (fs_rd << 24) |
                                    (fs_wr << 32) | (fs_hd << 40) | flags_hi;
            const uint8_t *its = (const uint8_t *)ru->its.mem.cpu;
            if (bs->diag_words[2] == 0u)
                bs->diag_words[2] = its != NULL ? get64_unaligned_v(its, 0x00u) : 0u;
            if (bs->diag_words[3] == 0u)
                bs->diag_words[3] = its != NULL ? get64_unaligned_v(its, 0x08u) : 0u;
            if (bs->diag_words[4] == 0u)
                bs->diag_words[4] = its != NULL ? get64_unaligned_v(its, 0x20u) : 0u;
            if (bs->diag_words[5] == 0u)
                bs->diag_words[5] = its != NULL ? get64_unaligned_v(its, 0x28u) : 0u;
            if (bs->diag_words[6] == 0u)
                bs->diag_words[6] = get64_unaligned_v(gs->r_descriptor.mem.cpu, UMA_COMPLETED_OFF);
            if (bs->diag_words[7] == 0u)
                bs->diag_words[7] = (now_t >= head_slot->since) ? (now_t - head_slot->since) : 0u;
        }
    }
}

static void job_fault(struct agxw_g17_job *j, enum agxw_g17_job_stage stage, int status,
                      uint64_t detail)
{
    j->trace.stage = (uint32_t)stage;
    if (j->trace.status == 0)
    {
        j->trace.failed_stage = (uint32_t)stage;
        j->trace.status = status;
        j->trace.detail = detail;
    }
    if (j->published)
    {
        capture_job_fault_diag(j);
        j->faulted = 1u;
        j->trace.faulted = 1u;
        j->trace.retained = 1u;
        if (j->boot != NULL)
            agxw_g15_boot_fault(j->boot, AGXW_G17_BOOT_ERR_REPORT, detail);
    }
}

/* ---- Allocation & UAT mapping helpers ---------------------------------------------- */

static int alloc_mem(struct agxw_g17_job *j, uint32_t purpose, uint64_t bytes,
                     struct agxw_g17_job_memory *out)
{
    memset(out, 0, sizeof(*out));
    if (j->ops.allocate == NULL || bytes == 0u || (bytes & (PAGE_SIZE - 1u)) != 0u)
        return AGXW_G17_JOB_ERR_ALLOCATION;
    if (j->ops.allocate(j->ops.context, purpose, bytes, out) != 0)
        return AGXW_G17_JOB_ERR_ALLOCATION;
    if (out->cpu == NULL || out->bytes != bytes || (out->physical & (PAGE_SIZE - 1u)) != 0u)
        return AGXW_G17_JOB_ERR_ALLOCATION;
    if ((j->ops.flags & AGXW_G17_JOB_ZEROED) == 0u)
        memset(out->cpu, 0, (size_t)bytes);
    j->trace.allocations++;
    j->trace.allocated_bytes += bytes;
    return 0;
}

static int alloc_kobj(struct agxw_g17_job *j, uint64_t bytes, uint32_t prot_class, int need_lower,
                      struct g15_kobj *out)
{
    struct agxw_g15_boot_state *bs = (struct agxw_g15_boot_state *)j->boot->g15;
    uint32_t pages = (uint32_t)(bytes / PAGE_SIZE);
    int st;

    memset(out, 0, sizeof(*out));
    st = alloc_mem(j, AGXW_G17_JOB_MEM_KERNEL, bytes, &out->mem);
    if (st != 0)
        return st;
    out->va = agxw_g15_boot_reserve_fw_va(bs, bytes);
    if (out->va == 0u)
        return AGXW_G17_JOB_ERR_MAPPING;
    if (agxw_g15_boot_map_fw(j->boot, out->va, out->mem.physical, pages, prot_class) != 0)
        return AGXW_G17_JOB_ERR_MAPPING;
    j->trace.kernel_mappings++;
    if (need_lower)
    {
        out->lower_va = agxw_g15_boot_reserve_lower_va(bs, bytes);
        if (out->lower_va == 0u)
            return AGXW_G17_JOB_ERR_MAPPING;
        if (agxw_g15_boot_map_lower(j->boot, out->lower_va, out->mem.physical, pages) != 0)
            return AGXW_G17_JOB_ERR_MAPPING;
        j->trace.kernel_mappings++;
    }
    return 0;
}

static int map_user_obj_into(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper,
                             const struct agxw_g17_job_object *o, int allow_aliased)
{
    static const struct ntasi_agx_uat_params geometry = {42u, 42u};
    uint32_t pages = (uint32_t)(o->bytes / PAGE_SIZE);
    if (pages == 0u || pages > AGXW_G17_JOB_JOURNAL)
        return AGXW_G17_JOB_ERR_MAPPING;

    for (uint32_t p = 0; p < pages; p++)
        j->pages[p] = o->memory.physical + (uint64_t)p * PAGE_SIZE;

    if (allow_aliased)
    {
        int all_match = 1;
        for (uint32_t p = 0; p < pages; p++)
        {
            uint64_t va = o->va + (uint64_t)p * PAGE_SIZE;
            uint64_t pa = 0u, pte = 0u, expected_pte = 0u;
            if (ntasi_agx_uat_pte_encode(&geometry, j->pages[p], &g15_user_prot, &expected_pte) != 0)
                return AGXW_G17_JOB_ERR_MAPPING;
            if (agxw_kernel_uat_translate(mapper, va, &pa, &pte) != AGXW_KERNEL_UAT_OK ||
                pa != j->pages[p] || pte != expected_pte)
            {
                all_match = 0;
                break;
            }
        }
        if (all_match)
        {
            if (agxw_kernel_uat_adopt_mapping(mapper, o->va, pages) != 0)
                return AGXW_G17_JOB_ERR_MAPPING;
            return 0;
        }
    }

    int st = agxw_kernel_uat_map_pages(mapper, o->va, j->pages, pages, &g15_user_prot, j->journal,
                                       pages);
    if (st == AGXW_KERNEL_UAT_ERR_CONFLICT && allow_aliased)
    {
        st = agxw_kernel_uat_adopt_mapping(mapper, o->va, pages);
        if (st == 0)
            st = agxw_kernel_uat_reconcile_pages(mapper, o->va, j->pages, pages, &g15_user_prot,
                                                 j->journal, pages);
    }
    if (st != 0)
        return AGXW_G17_JOB_ERR_MAPPING;
    return 0;
}

static int alloc_user_obj(struct agxw_g17_job *j, struct agxw_g15_job_state *gs, uint32_t purpose,
                          uint64_t va, uint64_t bytes, uint32_t guards,
                          struct agxw_g17_job_object *out)
{
    int st;
    memset(out, 0, sizeof(*out));
    if (gs->all_object_count >= AGXW_G17_JOB_MAX_USER_OBJECTS)
        return AGXW_G17_JOB_ERR_MAPPING;
    st = alloc_mem(j, purpose, bytes, &out->memory);
    if (st != 0)
        return st;
    out->va = va;
    out->bytes = bytes;
    out->guards = guards;
    out->flags = AGXW_G17_BUNDLE_RW;
    st = map_user_obj_into(j, j->vm, out, 0);
    if (st != 0)
        return st;
    out->mapped = 1u;
    j->trace.user_mappings++;
    gs->all_objects[gs->all_object_count++] = out;
    return 0;
}

static int map_obj_fw_alias(struct agxw_g17_job *j, const struct agxw_g17_job_object *objs,
                            uint32_t count, uint32_t prot_class, uint64_t *out_fw_va)
{
    struct agxw_g15_boot_state *bs = (struct agxw_g15_boot_state *)j->boot->g15;
    uint64_t total = 0u;
    for (uint32_t i = 0; i < count; i++)
        total += objs[i].bytes;
    uint64_t base = agxw_g15_boot_reserve_fw_va(bs, total);
    if (base == 0u)
        return AGXW_G17_JOB_ERR_MAPPING;
    uint64_t cur = base;
    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t pages = (uint32_t)(objs[i].bytes / PAGE_SIZE);
        if (agxw_g15_boot_map_fw(j->boot, cur, objs[i].memory.physical, pages, prot_class) != 0)
            return AGXW_G17_JOB_ERR_MAPPING;
        cur += objs[i].bytes;
        j->trace.kernel_mappings++;
    }
    *out_fw_va = base;
    return 0;
}

static int alloc_work_obj(struct agxw_g17_job *j, struct agxw_g15_job_state *gs, uint64_t va,
                          struct agxw_g17_job_object *uobj, struct g15_kobj *kobj)
{
    uint64_t fw_va = 0u;
    int st;

    memset(kobj, 0, sizeof(*kobj));
    st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_KERNEL, va, PAGE_SIZE, 1u, uobj);
    if (st != 0)
        return st;
    st = map_obj_fw_alias(j, uobj, 1u, AGXW_G15_PROT_SHARED_CACHED, &fw_va);
    if (st != 0)
        return st;
    /* Also alias into ctx0 lower VA at the identical GVA so either client or ctx0 DMA resolves it. */
    if (agxw_g15_boot_map_lower(j->boot, uobj->va, uobj->memory.physical, 1u) != 0)
        return AGXW_G17_JOB_ERR_MAPPING;
    j->trace.kernel_mappings++;
    kobj->mem = uobj->memory;
    kobj->va = fw_va;
    kobj->lower_va = uobj->va;
    return 0;
}

static void slice_user_obj(const struct agxw_g17_job_object *slab, uint64_t off, uint64_t bytes,
                           struct agxw_g17_job_object *out)
{
    memset(out, 0, sizeof(*out));
    out->memory.cpu = slab->memory.cpu + (size_t)off;
    out->memory.physical = slab->memory.physical + off;
    out->memory.bytes = bytes;
    out->va = slab->va + off;
    out->bytes = bytes;
    out->flags = slab->flags;
    out->mapped = slab->mapped;
}

static void slice_kobj(const struct g15_kobj *slab, uint64_t off, uint64_t bytes,
                       struct g15_kobj *out)
{
    memset(out, 0, sizeof(*out));
    out->mem.cpu = slab->mem.cpu + (size_t)off;
    out->mem.physical = slab->mem.physical + off;
    out->mem.bytes = bytes;
    out->va = slab->va + off;
    out->lower_va = (slab->lower_va != 0u) ? (slab->lower_va + off) : 0u;
}

/* ---- VM coverage validation -------------------------------------------------------- */

static int mapper_covers(struct agxw_kernel_uat_mapper *mapper, uint64_t va, uint64_t size,
                         int write)
{
    if (mapper == NULL || size == 0u || va < G15_VM_START || va >= G15_VM_END ||
        size > G15_VM_END - va)
        return 0;
    uint64_t cur = va & ~(PAGE_SIZE - 1u);
    uint64_t end = align64(va + size, PAGE_SIZE);
    if (end < cur || end > G15_VM_END + PAGE_SIZE)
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

static int check_range(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper, uint64_t va,
                       uint64_t size, int write)
{
    if (j != NULL && j->vm_covers != NULL)
        return j->vm_covers(j->vm_covers_context, va, size, write) != 0;
    return mapper_covers(mapper, va, size, write);
}

static const struct agxw_g15_chip_spec *g15_boot_chip(const struct agxw_g17_boot *boot)
{
    const struct agxw_g15_boot_state *bs =
        (boot != NULL) ? (const struct agxw_g15_boot_state *)boot->g15 : NULL;
    if (bs != NULL && bs->chip != NULL)
        return bs->chip;
    if (boot != NULL)
    {
        uint32_t cid = boot->config.chip_id;
        if (cid == 0u && boot->config.is_g15c == 2u)
            cid = 0x6030u;
        const struct agxw_g15_chip_spec *spec = agxw_g15_chip_lookup(cid);
        if (spec != NULL)
            return spec;
    }
    return agxw_g15_chip_lookup(0x6031u);
}

static const struct agxw_g15_chip_spec *g15_job_chip(const struct agxw_g17_job *j)
{
    return g15_boot_chip(j != NULL ? j->boot : NULL);
}

static enum agxw_g15_work_abi g15_bs_work_abi(const struct agxw_g15_boot_state *bs)
{
    if (bs != NULL && bs->chip != NULL)
        return bs->chip->work_abi;
    return AGXW_G15_WORK_ABI_T6031;
}

static uint32_t g15_fs_seq_size(enum agxw_g15_work_abi abi)
{
    if (abi == AGXW_G15_WORK_ABI_G15S)
        return FS_SEQ_SIZE_G15S;
    if (abi == AGXW_G15_WORK_ABI_G16G)
        return FS_SEQ_SIZE_G16G;
    return FS_SEQ_SIZE_T6031;
}

/* ---- Geometry, PB/UMA initialization, and work encoders ---------------------------- */

static uint32_t g15_r_uma_pool_chunks(const struct agxw_g17_boot *boot)
{
    const struct agxw_g15_chip_spec *chip = g15_boot_chip(boot);
    return (chip != NULL && chip->num_clusters <= 2u) ? G15S_R_UMA_POOL_CHUNKS
                                                      : G15_R_UMA_POOL_CHUNKS;
}

static uint32_t g15_cp_uma_pool_chunks(const struct agxw_g17_boot *boot)
{
    const struct agxw_g15_chip_spec *chip = g15_boot_chip(boot);
    return (chip != NULL && chip->num_clusters <= 2u) ? G15S_CP_UMA_POOL_CHUNKS
                                                      : G15_CP_UMA_POOL_CHUNKS;
}

static uint32_t g15_tpc_chunks(const struct agxw_g17_boot *boot)
{
    const struct agxw_g15_chip_spec *chip = g15_boot_chip(boot);
    return (chip != NULL && chip->num_clusters <= 2u) ? G15S_TPC_CHUNKS : G15_TPC_CHUNKS;
}

static uint32_t g15_has_ct(const struct agxw_g17_boot *boot)
{
    const struct agxw_g15_chip_spec *chip = g15_boot_chip(boot);
    return (chip != NULL && chip->num_clusters == 4u) ? 1u : 0u;
}

static void compute_geometry(const struct agxw_g15_chip_spec *chip,
                             const struct agxw_g17_render_command *u, uint64_t heap_gva,
                             struct g15_geometry *g)
{
    uint32_t w = u->width;
    uint32_t h = u->height;
    uint32_t l = u->layers;
    uint32_t empty = (u->flags & AGXW_G17_RENDER_PROCESS_EMPTY_TILES) != 0u ? 1u : 0u;
    uint32_t log2s = u32_log2(u->samples > 0u ? u->samples : 1u);
    uint64_t clusters = (chip != NULL && chip->num_clusters != 0u) ? (uint64_t)chip->num_clusters
                                                                   : UINT64_C(4);
    uint64_t tile_base =
        (chip != NULL && chip->gpu_generation >= 16u) ? UINT64_C(0x3717f) : UINT64_C(0x36011);

    memset(g, 0, sizeof(*g));
    g->tx = (uint32_t)div_round_up64(w, 32u);
    g->ty = (uint32_t)div_round_up64(h, 32u);
    g->bx = (uint32_t)align64(div_round_up64(g->tx, 4u), 4u);
    g->by = (uint32_t)align64(div_round_up64(g->ty, 4u), 4u);
    g->sx = g->bx * (u->utile_width == 16u ? 2u : 1u);
    g->sy = g->by * (u->utile_height == 16u ? 2u : 1u);
    g->e = (4u * (uint64_t)g->sx) * (4u * (uint64_t)g->sy);
    g->pixels = (w - 1u) | ((h - 1u) << 16);
    g->screen = (g->tx - 1u) | ((g->ty - 1u) << 12);
    g->x_blocks = ((uint64_t)g->bx << 10) | ((uint64_t)g->bx << 18) | (3u * (uint64_t)g->bx);
    g->y_blocks = ((uint64_t)g->by << 18) | ((uint64_t)g->by << 10) | (3u * (uint64_t)g->by);
    g->blocks = g->bx * g->by;
    g->tiles = g->tx * g->ty;
    g->region_stride = (uint32_t)((5u * g->e) / 64u);
    g->tpc_stride = (uint32_t)(g->e / 8u);
    g->isp_blocks = ((g->sx & 0x3fdu) << 16) | (g->sy & 0x3fdu);
    g->utile_config =
        (u->utile_width == 32u ? 0x2000u : 0x1000u) | (u->utile_height == 32u ? 0x8000u : 0x4000u) |
        log2s;
    g->tilemap_bytes = align64(5u * g->e * (uint64_t)l, 0x1000u);
    /* T6031 G15C has 4 clusters; T6030 G15S has 2 clusters; T8122/T8132 have 1 cluster. */
    g->tpc_bytes = clusters * g->e * 8u * (uint64_t)l;
    g->layer_metadata = heap_gva + (l > 1u ? 0x200u : 0u);
    g->layer_mode = (l == 1u) ? 0x8000u : (0xc000u | (empty ? 0x2000u : 0x1000u) | (l - 1u));
    g->tilebuffer_control =
        (uint32_t)div_round_up64((uint64_t)u->sample_size * u->utile_width * u->utile_height *
                                     u->samples,
                                 2048u) |
        (log2s << 17);
    g->tile_mode = 0x280u | (l > 1u ? 1u : 0u) | (empty ? (1u << 16) : 0u);
    g->isp_control = 0xc000u | (u->flags & (1u << 18)) |
                     ((u->flags & G15_RENDER_FEW_PRIMITIVES) != 0u ? 1u : 0u);
    /* G15 (T8122/T6030/T6031) uses 0x36011; G16G (T8132 HAL200) uses 0x3717f. */
    g->native_tiles = tile_base | ((uint64_t)(l > 1u ? 1u : 0u) << 32) |
                      ((uint64_t)(g->tx - 1u) << 44) | ((uint64_t)(g->ty - 1u) << 53) |
                      UINT64_C(137438953472) | ((uint64_t)(g->utile_config & 0xf000u) << 28);
}

static uint64_t prog_addr(uint64_t usc_base, const struct agxw_g17_uapi_program *p)
{
    return usc_base + (uint64_t)(p->usc & ~63u);
}

static uint64_t prog_rsrc(const struct agxw_g17_render_command *u,
                          const struct agxw_g17_uapi_program *p)
{
    if ((u->flags & AGXW_G17_RENDER_RSRC_SPEC_HI) != 0u)
        return p->resource_spec;
    return p->resource_spec & UINT64_C(0xffffffff);
}

static void init_uma_pool(uint8_t *state_cpu, uint32_t state_bytes, uint8_t *list_cpu,
                          uint64_t pool_gva, uint32_t pool_chunks)
{
    uint32_t seed_pages = pool_chunks * 1024u; /* 4 MiB / 4 KiB = 1024 pages per chunk */
    uint32_t rows = pool_chunks * 2u;          /* 4 MiB / 2 MiB = 2 rows per chunk */
    memset(state_cpu, 0, state_bytes);
    memset(list_cpu, 0, 0x4000u);
    for (uint32_t i = 0; i < seed_pages; i++)
        put64(state_cpu, (size_t)i * 8u, pool_gva + (uint64_t)i * 0x1000u);
    for (uint32_t i = 0; i < rows; i++)
        put64(list_cpu, (size_t)i * 64u, (UINT64_C(1) << 61) | (pool_gva + (uint64_t)i * 0x200000u));
}

static void encode_uma_manager(uint8_t *out, uint64_t self_va, uint32_t slot, uint64_t state_gva,
                               uint32_t state_bytes, uint32_t pool_chunks, uint64_t list_gva,
                               uint64_t submitted_fw, uint32_t compute_excl)
{
    uint32_t state_entries = state_bytes / 8u;
    uint32_t seed_pages = pool_chunks * 1024u;
    uint32_t rows = pool_chunks * 2u;
    memset(out, 0, CP_DESCRIPTOR_SIZE);
    put64(out, 0x00u, self_va);
    put32(out, 0x08u, slot);
    put32(out, 0x10u, 2u);
    put64(out, 0x14u, state_gva);
    put32(out, 0x1cu, state_entries);
    put32(out, 0x24u, seed_pages);
    put32(out, 0x2cu, seed_pages);
    put64(out, 0x30u, list_gva);
    put32(out, 0x40u, 4u);
    put32(out, 0x48u, rows * 8u);
    put64(out, 0x4cu, submitted_fw);
    put32(out, 0x5cu, compute_excl);
    put32(out, 0x84u, 1u);
    put32(out, 0x94u, 2u);
}

static void init_pb_shared(struct agxw_g15_job_state *gs, uint64_t heap_gva,
                           enum agxw_g15_work_abi work_abi)
{
    uint8_t *pages_cpu = gs->pb_pages.memory.cpu;
    uint8_t *blocks_cpu = gs->pb_blocks.mem.cpu;
    uint8_t *rec = gs->pb_records.mem.cpu;
    uint64_t rec_va = gs->pb_records.va;
    uint32_t num_pages = G15_PB_BLOCKS * G15_PB_PAGES_PER_BLOCK;
    /* G16G (T8132) pb_manager is shifted +4 bytes from ID_A onward (g16/fw/buffer.rs). */
    size_t sh = (work_abi == AGXW_G15_WORK_ABI_G16G) ? 4u : 0u;

    memset(pages_cpu, 0, G15_PB_PAGE_LIST_SIZE);
    for (uint32_t i = 0; i < num_pages; i++)
    {
        uint32_t v = (uint32_t)(compact_va(heap_gva + (uint64_t)i * G15_PB_PAGE_BYTES) /
                                G15_PB_PAGE_BYTES);
        put32(pages_cpu, (size_t)i * 4u, v);
    }
    memset(blocks_cpu, 0, G15_PB_BLOCK_LIST_SIZE);
    for (uint32_t b = 0; b < G15_PB_BLOCKS; b++)
    {
        uint32_t v = (uint32_t)(compact_va(heap_gva + (uint64_t)b * G15_PB_BLOCK_BYTES) /
                                G15_PB_PAGE_BYTES);
        put64(blocks_cpu, (size_t)b * 8u, (uint64_t)v);
    }

    memset(rec, 0, 0x500u);
    /* block_ctl at +0x100: [0]=blocks, [4]=producer=blocks */
    put32(rec, 0x100u, G15_PB_BLOCKS);
    put32(rec, 0x104u, G15_PB_BLOCKS);
    /* counter at +0x200: 1 */
    put64(rec, 0x200u, 1u);

    /* 26B123 pb_manager layout (G15/G15S/G15C sh=0; G16G sh=4). */
    put32(rec, 0x00u, 0u);
    put32(rec, 0x08u + sh, 0u); /* slot = 0 (single shared PB manager) */
    put32(rec, 0x0cu + sh, 0u); /* parameter_id = 0 */
    put32(rec, 0x10u + sh, 0u);
    put32(rec, 0x14u + sh, 0u);
    put64(rec, 0x1cu + sh, gs->pb_pages_fw);
    put64(rec, 0x24u + sh, gs->pb_pages.va);
    put32(rec, 0x2cu + sh, G15_PB_PAGE_LIST_SIZE);
    put32(rec, 0x30u + sh, num_pages);
    put32(rec, 0x34u + sh, G15_PB_K);
    put32(rec, 0x38u + sh, 0u);
    put32(rec, 0x3cu + sh, 0u);
    put64(rec, 0x40u + sh, gs->pb_blocks.va);
    put64(rec, 0x48u + sh, rec_va + 0x100u);
    put32(rec, 0x50u + sh, G15_PB_MAX_PAGES - 1u);
    put32(rec, 0x54u + sh, (uint32_t)G15_PB_BLOCK_BYTES);
    put64(rec, 0x60u + sh, rec_va + 0x200u);
    put32(rec, 0x78u + sh, G15_PB_MAX_PAGES);
    put32(rec, 0x7cu + sh, G15_PB_MAX_PAGES);
}

static void encode_initbm(uint8_t *out, uint32_t ctx, uint32_t param_id, uint64_t pb_mgr_va,
                          uint32_t target_stamp)
{
    memset(out, 0, INITBM_SIZE);
    put32(out, 0x00u, 6u); /* INIT_BM */
    put32(out, 0x04u, ctx);
    put32(out, 0x08u, param_id);
    put32(out, 0x0cu, 0u); /* start_block = 0 */
    put32(out, 0x10u, 0u); /* mode = 0 (full rebuild) */
    put64(out, 0x14u, pb_mgr_va);
    put32(out, 0x1cu, target_stamp);
}

static void encode_barrier_pair(uint8_t *out, uint64_t stamp_va0, uint64_t stamp_va1,
                                uint32_t wait, uint32_t event, uint32_t own, uint32_t uuid,
                                uint32_t type)
{
    /* Match Linux g16/encode.rs:303-321 (26B123 leaves +0x28 zero). */
    (void)uuid;
    memset(out, 0, BARRIER_SIZE);
    put32(out, 0x00u, 4u); /* BARRIER */
    put64(out, 0x04u, stamp_va0);
    put64(out, 0x0cu, stamp_va1);
    put32(out, 0x14u, wait);
    put32(out, 0x20u, event);
    put32(out, 0x24u, own);
    put32(out, 0x3cu, type);
}

static void encode_barrier(uint8_t *out, uint64_t stamp_va, uint32_t wait, uint32_t event,
                           uint32_t own, uint32_t uuid, uint32_t type)
{
    encode_barrier_pair(out, stamp_va, stamp_va, wait, event, own, uuid, type);
}

static void encode_cross_barrier(const struct agxw_g15_job_state *gs, uint8_t *out,
                                 const struct g15_queue *src_q, uint32_t wait, uint32_t event,
                                 uint32_t own, uint32_t uuid, int allow_stamp_only)
{
    uint64_t va0 = src_q->user_stamp.va;
    uint64_t va1 = src_q->user_stamp.va;
    uint32_t btype = 1u;
    switch (gs->barrier_mode)
    {
    case 1u: /* fw_stamp + fw_stamp, BarrierType::Hold (1) */
        va0 = src_q->fw_stamp.va;
        va1 = src_q->fw_stamp.va;
        btype = 1u;
        break;
    case 2u: /* fw_stamp at +0x04, user_stamp at +0x0c, BarrierType::Hold (1) */
        va0 = src_q->fw_stamp.va;
        va1 = src_q->user_stamp.va;
        btype = 1u;
        break;
    case 3u: /* fw_stamp + fw_stamp, BarrierType::StampOnly (0) — diagnostic */
        va0 = src_q->fw_stamp.va;
        va1 = src_q->fw_stamp.va;
        btype = 0u;
        break;
    case 4u: /* user_stamp at +0x04, fw_stamp at +0x0c, BarrierType::Hold (1) */
        va0 = src_q->user_stamp.va;
        va1 = src_q->fw_stamp.va;
        btype = 1u;
        break;
    case 5u: /* Linux-matched safe policy: fw_stamp everywhere; FS->C StampOnly (0)
              * when in-flight render is non-InitBM & post-recovery resync is clear;
              * C->TA and C->FS strictly Hold (1) for class-2 compute killability. */
        va0 = src_q->fw_stamp.va;
        va1 = src_q->fw_stamp.va;
        btype = (allow_stamp_only && gs->inflight_count > 0u &&
                 gs->prev_render_was_initbm == 0u && gs->post_recovery_resync == 0u)
                    ? 0u
                    : 1u;
        break;
    default: /* 0: baseline user_stamp + user_stamp, BarrierType::Hold (1) */
        break;
    }
    encode_barrier_pair(out, va0, va1, wait, event, own, uuid, btype);
}

static void init_queue_26b123(struct g15_queue *q, uint64_t sched_ctx_va, uint32_t uuid,
                              enum agxw_g15_work_abi work_abi)
{
    uint8_t *qi = q->qinfo.mem.cpu;
    uint8_t *qs = q->qstate.mem.cpu;
    uint8_t *jl = q->job_list.mem.cpu;
    int is_g16g = (work_abi == AGXW_G15_WORK_ABI_G16G);

    memset(qi, 0, QINFO_SIZE);
    /* 26B123 QueueInfo header layout (g16/fw/graph.rs):
     *   - G16G (T8132): +0x18 = qinfo+0x80 (0x80-byte header, no +0x80 word)
     *   - G15/G15S/G15C (T8122/T6030/T6031): +0x18 = qinfo+0x88 and +0x80 = 4. */
    put64(qi, 0x00u, q->qstate.va);
    put64(qi, 0x08u, q->ring.va);
    put64(qi, 0x10u, q->job_list.va);
    put64(qi, 0x18u, q->qinfo.va + (is_g16g ? 0x80u : 0x88u));
    put32(qi, 0x2cu, 0xffffffffu);
    put32(qi, 0x30u, 2u);
    put32(qi, 0x34u, 2u);
    put64(qi, 0x38u, UINT64_C(0xffff000000000000));
    put32(qi, 0x44u, 2u);
    put32(qi, 0x48u, 0xffffffffu);
    put32(qi, 0x4cu, uuid);
    put64(qi, 0x78u, sched_ctx_va);
    if (!is_g16g)
        put64(qi, 0x80u, 4u);

    memset(qs, 0, 0x60u);
    put32(qs, QSTATE_CAP, G15_QUEUE_CAP);

    memset(jl, 0, 0x18u);
    put64(jl, 0x08u, q->job_list.va);
}

static void init_notifier_page(uint8_t *page, uint64_t threshold_va, uint32_t ctx, int is_compute)
{
    memset(page, 0, 0x1000u);
    for (uint32_t e = 0; e < 3u; e++)
    {
        size_t off = (size_t)e * 0x200u;
        uint64_t th = is_compute && e == 2u ? threshold_va : (threshold_va + (uint64_t)e * 8u);
        put64(page, off + 0x00u, th);
        put32(page, off + 0x10u, 0x50u);
        put32(page, off + 0x24u, ctx);
        memset(page + off + 0xa8u, 0xff, 8u);
        put32(page, off + 0x114u, 1u);
    }
}

static inline uint32_t get32_le(const uint8_t *b, size_t o)
{
    return (uint32_t)b[o + 0] | ((uint32_t)b[o + 1] << 8) |
           ((uint32_t)b[o + 2] << 16) | ((uint32_t)b[o + 3] << 24);
}
static inline uint64_t get64_le(const uint8_t *b, size_t o)
{
    return (uint64_t)get32_le(b, o) | ((uint64_t)get32_le(b, o + 4u) << 32);
}

static struct g15_stage_rt g15_stage_rt_none(void)
{
    struct g15_stage_rt rt;
    memset(&rt, 0, sizeof(rt));
    rt.scs.window = UINT64_C(0xff0000);
    rt.scs.stack = 8u;
    return rt;
}

static uint64_t g15_scs_extra_pages(uint16_t scs_pages, uint32_t active_cores)
{
    if (scs_pages == 0u)
        return 0u;
    uint64_t cores = (active_cores != 0u) ? (uint64_t)active_cores : (uint64_t)G15_ACTIVE_CORES;
    uint64_t small = (uint64_t)scs_pages;
    uint64_t per_core = small + ((small + 255u) / 256u) + 8u;
    return per_core * cores;
}

static int g15_parse_scratch(uint64_t layout, struct g15_scratch_req *out)
{
    uint64_t depth = layout & UINT64_C(0xffff);
    uint64_t cliques = (layout >> 24) & UINT64_C(0xff);
    uint64_t user = (layout >> 32) & UINT64_C(0xffff);
    uint64_t driver = (layout >> 48) & UINT64_C(0xffff);

    memset(out, 0, sizeof(*out));
    out->window = UINT64_C(0xff0000);
    out->stack = 8u;
    if (user == 0u && driver == 0u)
        return 0;

    uint64_t threads = cliques * UINT64_C(32);
    uint64_t stack_bytes = threads * depth * UINT64_C(8);
    uint64_t driver_bytes = threads * driver;
    uint64_t user_bytes = threads * user;
    uint64_t end = UINT64_C(0x58000);
    if (stack_bytes > UINT64_MAX - end)
        return -1;
    end += stack_bytes;
    if (driver_bytes > UINT64_MAX - end)
        return -1;
    end += driver_bytes;
    if (user_bytes > UINT64_MAX - end)
        return -1;
    end += user_bytes;
    if (UINT64_C(0x1fff) > UINT64_MAX - end)
        return -1;
    end += UINT64_C(0x1fff);
    uint64_t pages = end >> 12;
    if (pages == 0u || pages > UINT64_C(0xffff))
        return -1;

    out->pages = (uint16_t)pages;
    out->enabled = 1u;
    out->size_word = pages | (((pages + 255u) / 256u) << 16);
    out->window = (UINT64_C(1) << 24) | (cliques << 16);
    out->stack = depth & ~UINT64_C(7);
    out->tail = UINT64_C(0x2c);
    return 0;
}

static int g15_parse_ift(uint64_t pool, uint64_t pool_bytes, uint32_t first, uint32_t count,
                         uint64_t def_prog, uint64_t def_ctrl, struct g15_ift *out)
{
    memset(out, 0, sizeof(*out));
    if (pool == 0u)
    {
        if (pool_bytes != 0u || first != 0u || count != 0u || def_prog != 0u || def_ctrl != 0u)
            return -1;
        return 0;
    }
    if (pool_bytes == 0u || (pool & UINT64_C(0x3fff)) != 0u ||
        (pool_bytes & UINT64_C(0x3fff)) != 0u || pool_bytes > UINT64_MAX - pool)
        return -1;
    uint64_t end = pool + pool_bytes;
    uint64_t blocks_end = (uint64_t)first + (uint64_t)count;
    uint64_t code = def_prog & UINT64_C(0x0000ffffffffffff);
    if (end > (UINT64_C(1) << 48) || (pool_bytes >> 14) >= (UINT64_C(1) << 25) ||
        count == 0u || count >= (1u << 18) || blocks_end * UINT64_C(128) > pool_bytes ||
        (code & UINT64_C(63)) != 0u ||
        (def_ctrl & ~UINT64_C(0x00007fff00003fff)) != 0u ||
        (code == 0u && (def_prog != 0u || def_ctrl != 0u)) ||
        (code != 0u && (def_ctrl & (UINT64_C(1) << 40)) == 0u))
        return -1;
    out->pool = pool;
    out->pool_bytes = pool_bytes;
    out->first = first;
    out->count = count;
    out->default_program = def_prog;
    out->default_control = def_ctrl;
    out->enabled = 1u;
    return 0;
}

static void g15_ift_words(const struct g15_ift *ift, uint64_t words[6])
{
    if (!ift->enabled)
    {
        memset(words, 0, 6u * sizeof(uint64_t));
        return;
    }
    words[0] = ift->pool + (uint64_t)ift->first * UINT64_C(128);
    words[1] = UINT64_C(0xc0000000) | ((uint64_t)ift->count << 7);
    words[2] = UINT64_C(0x6f00000000);
    words[3] = UINT64_C(0x3feff);
    words[4] = ift->default_program;
    words[5] = ift->default_control;
}

static int compute_payload_is_rt(const void *payload, size_t bytes)
{
    const uint8_t *raw = (const uint8_t *)payload;
    if (raw == NULL || bytes == 0u)
        return 0;
    /* AS_BUILD (flag bit 2) runs ordinary compute shaders without SCS/IFT/RayCore;
     * do NOT treat it as RT/SCS or drain the pipeline around it. */
    if (bytes >= AGXW_G17_UAPI_COMPUTE_SCS_LAYOUT + 8u)
    {
        uint64_t layout = get64_le(raw, AGXW_G17_UAPI_COMPUTE_SCS_LAYOUT);
        if (((layout >> 32) & UINT64_C(0xffffffff)) != 0u)
            return 1;
    }
    if (bytes >= AGXW_G17_UAPI_COMPUTE_UNSUPPORTED + 16u &&
        get64_le(raw, AGXW_G17_UAPI_COMPUTE_UNSUPPORTED + 8u) != 0u)
        return 1;
    return 0;
}

static int g15_find_ctx_ord_idx(struct agxw_g15_job_state *gs, uint64_t vm_ttb0,
                                uint64_t ctx_key, int create)
{
    if (gs == NULL || vm_ttb0 == 0u || ctx_key == 0u)
        return -1;
    for (uint32_t i = 0; i < G15_CTX_ORDS_CAP; i++)
    {
        if (gs->ctx_ords[i].ctx_key == ctx_key && gs->ctx_ords[i].vm_ttb0 == vm_ttb0)
            return (int)i;
    }
    if (!create)
        return -1;
    for (uint32_t i = 0; i < G15_CTX_ORDS_CAP; i++)
    {
        if (gs->ctx_ords[i].ctx_key == 0u)
        {
            memset(&gs->ctx_ords[i], 0, sizeof(gs->ctx_ords[i]));
            gs->ctx_ords[i].vm_ttb0 = vm_ttb0;
            gs->ctx_ords[i].ctx_key = ctx_key;
            return (int)i;
        }
    }
    int slot = (int)(gs->ctx_ord_evict++ & (G15_CTX_ORDS_CAP - 1u));
    memset(&gs->ctx_ords[slot], 0, sizeof(gs->ctx_ords[slot]));
    gs->ctx_ords[slot].vm_ttb0 = vm_ttb0;
    gs->ctx_ords[slot].ctx_key = ctx_key;
    return slot;
}

static uint32_t g15_resolve_barrier_ord(struct agxw_g15_job_state *gs, uint64_t vm_ttb0,
                                        int is_cdm, uint16_t bar, uint64_t prior,
                                        uint32_t base_ord, const uint32_t *sub_ords,
                                        uint32_t sub_count, uint32_t latest_ord)
{
    if (bar == 0xffffu)
    {
        if (prior == 0u)
            return 0u;
        int idx = g15_find_ctx_ord_idx(gs, vm_ttb0, gs->cur_ctx_key, 0);
        if (idx >= 0)
        {
            uint64_t sub = is_cdm ? gs->ctx_ords[idx].cdm_submitted
                                  : gs->ctx_ords[idx].vdm_submitted;
            const uint32_t *ring = is_cdm ? gs->ctx_ords[idx].cdm_ring
                                          : gs->ctx_ords[idx].vdm_ring;
            if (sub != 0u && prior <= sub)
            {
                if (sub - prior < 256u)
                    return ring[(uint32_t)(prior & 255u)];
                return ring[(uint32_t)((sub - 255u) & 255u)];
            }
        }
        return base_ord;
    }
    if (bar == 0u)
        return base_ord;
    if ((uint32_t)bar <= sub_count && (uint32_t)bar <= 128u)
        return sub_ords[(uint32_t)bar - 1u];
    return latest_ord;
}

static void g15_reset_barrier_tracking(struct agxw_g15_job_state *gs)
{
    gs->cur_submit_fence = 0u;
    gs->cur_ctx_key = 0u;
    gs->submit_base_fs_ord = gs->draw_ordinal;
    gs->submit_base_cp_ord = gs->compute_ordinal;
    gs->submit_vdm_count = 0u;
    gs->submit_cdm_count = 0u;
    gs->cp_waited_fs_ord = gs->draw_ordinal;
    gs->ta_waited_cp_ord = gs->compute_ordinal;
    gs->ta_waited_fs_ord = gs->draw_ordinal;
    gs->fs_waited_cp_ord = gs->compute_ordinal;
    gs->pending_vdm_barrier = 0xffffu;
    gs->pending_cdm_barrier = 0xffffu;
    gs->have_explicit_barriers = 0u;
    gs->force_cross_slot_barrier = 0u;
}

void agxw_g15_job_forget_vm(struct agxw_g17_job *job, uint64_t vm_ttb0)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (gs == NULL || vm_ttb0 == 0u)
        return;
    for (uint32_t i = 0; i < G15_CTX_ORDS_CAP; i++)
    {
        if (gs->ctx_ords[i].vm_ttb0 == vm_ttb0)
            memset(&gs->ctx_ords[i], 0, sizeof(gs->ctx_ords[i]));
    }
}

void agxw_g15_job_set_cluster_ta_mode(struct agxw_g17_job *job, uint32_t mode)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (gs != NULL)
        gs->cluster_ta_mode = mode;
}

void agxw_g15_job_set_barrier_mode(struct agxw_g17_job *job, uint32_t mode)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (gs != NULL)
        gs->barrier_mode = mode;
}

void agxw_g15_job_set_scrub_mode(struct agxw_g17_job *job, uint32_t mode)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (gs != NULL)
        gs->scrub_mode = mode;
}

void agxw_g15_job_set_barriers_ctx(struct agxw_g17_job *job, uint32_t submit_fence,
                                   uint64_t context_key,
                                   uint16_t vdm_barrier, uint16_t cdm_barrier)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (gs == NULL)
        return;
    if (submit_fence == 0u || submit_fence != gs->cur_submit_fence)
    {
        gs->cur_submit_fence = submit_fence;
        gs->submit_base_fs_ord = gs->draw_ordinal;
        gs->submit_base_cp_ord = gs->compute_ordinal;
        gs->submit_vdm_count = 0u;
        gs->submit_cdm_count = 0u;
    }
    gs->cur_ctx_key = context_key;
    gs->pending_vdm_barrier = vdm_barrier;
    gs->pending_cdm_barrier = cdm_barrier;
    gs->have_explicit_barriers = 1u;
    gs->force_cross_slot_barrier = 0u;
}

void agxw_g15_job_set_cross_slot_barrier(struct agxw_g17_job *job)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (gs != NULL)
        gs->force_cross_slot_barrier = 1u;
}

void agxw_g15_job_set_barriers(struct agxw_g17_job *job, uint32_t submit_fence,
                               uint16_t vdm_barrier, uint16_t cdm_barrier)
{
    agxw_g15_job_set_barriers_ctx(job, submit_fence, 0u, vdm_barrier, cdm_barrier);
}

static int render_payload_is_rt(const void *payload, size_t bytes)
{
    const uint8_t *raw = (const uint8_t *)payload;
    if (raw == NULL || bytes <= AGXW_G17_UAPI_RENDER_RAY_QUERY)
        return 0;
    for (uint32_t s = 0u; s < 2u; s++)
    {
        size_t off = AGXW_G17_UAPI_RENDER_RAY_QUERY + (size_t)s * 56u;
        if (bytes >= off + 8u)
        {
            uint64_t layout = get64_le(raw, off);
            if (((layout >> 32) & UINT64_C(0xffffffff)) != 0u)
                return 1;
        }
        if (bytes >= off + 24u && get64_le(raw, off + 16u) != 0u)
            return 1;
    }
    return 0;
}

static void encode_regs(uint8_t *dst, const uint32_t *sel, const uint64_t *val, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
    {
        put32(dst, (size_t)i * 12u, sel[i]);
        put64(dst, (size_t)i * 12u + 4u, val[i]);
    }
}

static uint16_t encode_regs_bracketed(uint8_t *dst, const uint32_t *sel, const uint64_t *val,
                                      uint32_t count, int scs, uint32_t insert_at)
{
    if (!scs)
    {
        encode_regs(dst, sel, val, count);
        return (uint16_t)count;
    }
    uint32_t out = 0u;
    for (uint32_t i = 0; i < insert_at; i++, out++)
    {
        put32(dst, (size_t)out * 12u, sel[i]);
        put64(dst, (size_t)out * 12u + 4u, val[i]);
    }
    put32(dst, (size_t)out * 12u, 0x017e1u);
    put64(dst, (size_t)out * 12u + 4u, 1u);
    out++;
    for (uint32_t i = insert_at; i < count; i++, out++)
    {
        put32(dst, (size_t)out * 12u, sel[i]);
        put64(dst, (size_t)out * 12u + 4u, val[i]);
    }
    put32(dst, (size_t)out * 12u, 0x017d9u);
    put64(dst, (size_t)out * 12u + 4u, 1u);
    out++;
    return (uint16_t)out;
}

static void encode_render_metadata(uint8_t *w, size_t off, uint64_t user_stamp, uint64_t fw_stamp,
                                   uint32_t target, uint32_t engine, uint32_t uuid)
{
    put64(w, off + 0x00u, user_stamp);
    put64(w, off + 0x08u, fw_stamp);
    put32(w, off + 0x10u, target);
    put32(w, off + 0x14u, 0x70u + engine);
    put32(w, off + 0x1cu, 1u);
    put32(w, off + 0x20u, uuid);
}

static void encode_inline_uma(uint8_t *q, size_t off, uint64_t uma_mgr, uint64_t uma_gpu,
                              uint64_t counter, uint32_t engine, int write_engine_byte)
{
    put64(q, off + 0x00u, uma_mgr);
    put64(q, off + 0x18u, uma_gpu + (engine == 0u ? 0x100u : 0x200u));
    put64(q, off + 0x28u, counter);
    put32(q, off + 0x30u, 0x70u + engine);
    if (write_engine_byte)
        put8(q, off + 0x34u, (uint8_t)engine);
}

static void encode_render_timestamps(uint8_t *q, size_t off, uint64_t work, uint64_t queue,
                                     uint32_t uuid, uint32_t engine, uint32_t aux_off)
{
    uint64_t control = (engine == 0u) ? 0x8c0u : 0xc08u;
    uint64_t pair = (engine == 0u) ? 0x8c8u : 0xc10u;
    uint64_t context = (engine == 0u) ? 0x83cu : 0xb84u;

    for (uint32_t end = 0; end < 2u; end++)
    {
        size_t base = off + (end ? 0x50u : 0u);
        put32(q, base + 0x00u, end ? 3u : 0x80000003u);
        put64(q, base + 0x04u, work + control);
        put64(q, base + 0x0cu, work + pair);
        put64(q, base + 0x14u, work + pair + (end ? 8u : 0u));
        put64(q, base + 0x1cu, queue);
        put64(q, base + 0x24u, 0u);
        put64(q, base + 0x2cu, work + aux_off);
        put64(q, base + 0x34u, work + context);
        put64(q, base + 0x44u, (uint64_t)uuid);
    }
    put32(q, off + 0x4cu, 1u);
}

static void compute_cluster_layout(const struct agxw_g17_render_command *u,
                                   const struct g15_geometry *geo, uint64_t ct_base,
                                   uint32_t clusters, uint32_t mode,
                                   struct g15_cluster_layout *cl)
{
    memset(cl, 0, sizeof(*cl));
    if (mode == 0u || clusters != 4u || u == NULL || geo == NULL)
        return;
    /* Clustered TA eligibility (Linux g16/encode.rs:288-334):
     *   mode 1: 32x32 1x (0xa000), control=0x200440 (G15), pb_pages=0x60
     *   mode 2: 32x32 1x (0xa000), control=0x280540 (4C Linux 198b3710c1), pb_pages=0x5c
     *   mode 3: all 1x utiles (samples==1), control=0x280540, pb_pages=0x5c
     *   mode 4: all 1x utiles (samples==1), control=0x200440, pb_pages=0x60 */
    if (u->layers != 1u ||
        (u->flags & (G15_RENDER_NO_VERTEX_CLUSTERING | G15_RENDER_FEW_PRIMITIVES |
                     G15_RENDER_MESH_OUTPUT)) != 0u)
        return;
    if (mode == 1u || mode == 2u)
    {
        if (geo->utile_config != 0xa000u)
            return;
    }
    else if (u->samples != 1u)
    {
        return;
    }
    uint64_t ct_bytes = align64(64u * 5u * geo->e, 0x100u);
    uint64_t layermeta_bytes = (u->layers > 1u) ? G15_CLUSTER_LAYERMETA_BYTES : 0u;
    uint64_t m1_bytes = align64(geo->blocks * G15_CLUSTER_META1_BLOCK_BYTES, 0x80u);
    if (m1_bytes < G15_CLUSTER_META1_MIN_BYTES)
        m1_bytes = G15_CLUSTER_META1_MIN_BYTES;
    uint64_t off = ct_bytes;
    uint64_t layermeta_va = (layermeta_bytes != 0u) ? (ct_base + off) : 0u;
    off = align64(off + layermeta_bytes, 0x80u);
    uint64_t m1_va = ct_base + off;
    off = align64(off + m1_bytes, 0x40u);
    uint64_t m2_va = ct_base + off;
    off = align64(off + G15_CLUSTER_META2_BYTES, 0x40u);
    uint64_t m3_va = ct_base + off;
    off = align64(off + G15_CLUSTER_META3_BYTES, 0x80u);
    uint64_t m4_va = ct_base + off;
    off = align64(off + G15_CLUSTER_META4_BYTES, 0x1000u);
    if (off > G15_CT_BYTES)
        return;
    cl->ct = ct_base;
    cl->layermeta = layermeta_va;
    cl->m1 = m1_va;
    cl->m2 = m2_va;
    cl->m3 = m3_va;
    cl->m4 = m4_va;
    const int use_4c_ctrl = (mode == 2u || mode == 3u);
    cl->control = use_4c_ctrl ? G15_CLUSTER_CONTROL_M5 : G15_CLUSTER_CONTROL_G15;
    cl->pb_pages = use_4c_ctrl ? (uint64_t)G15_CLUSTER_PB_PAGES_LINUX
                               : (uint64_t)G15_CLUSTER_PB_PAGES;
    cl->bytes = off;
    cl->meta_off = ct_bytes;
    cl->enabled = 1;
}

static void encode_ta_work(struct agxw_g15_boot_state *bs, struct agxw_g15_job_state *gs,
                           struct g15_render_unit *ru,
                           const struct agxw_g17_render_command *u, const struct g15_stage_rt *rt,
                           const struct g15_geometry *geo, const struct g15_cluster_layout *cl,
                           uint32_t ctx, uint32_t target, uint64_t ta_counter, uint32_t uuid)
{
    uint8_t *w = gs->scratch_ta_work;
    uint8_t *q = gs->scratch_ta_seq;
    enum agxw_g15_work_abi work_abi = g15_bs_work_abi(bs);
    uint64_t ift_w[6];
    g15_ift_words(&rt->ift, ift_w);
    uint64_t scratch = ru->scene_user.va;
    uint64_t scratch_word =
        1u | ((scratch + (((scratch & (UINT64_C(1) << 42)) != 0u) ? 0u : UINT64_C(0x7000000000))) &
              UINT64_C(0x7ffffffffe)) |
        ((scratch & (UINT64_C(1) << 42)) >> 3);
    /* Single shared value table keeps ARM64 kernel stack frame <= 1 KiB. */
    uint64_t val[79];
    uint16_t reg_count;
    uint64_t act_ta = bs->init[AGXW_G15_ID_ACTIVITY_TILER].va + 4u;
    uint64_t work = ru->ta_work.va;

    memset(w, 0, TA_WORK_SIZE);
    memset(q, 0, TA_SEQ_SIZE);

    if (work_abi == AGXW_G15_WORK_ABI_G16G)
    {
        uint32_t i = 0u;
        val[i++] = 1u;
        val[i++] = 0x200u;
        val[i++] = compact_va(ru->tilemap[0].va);
        val[i++] = compact_va(ru->tilemap[0].va);
        val[i++] = compact_va(ru->tpc[0].va);
        val[i++] = compact_va(ru->heap_meta.va) | (UINT64_C(1) << 63);
        val[i++] = compact_va(ru->heap_meta.va) | (UINT64_C(1) << 63);
        val[i++] = UINT64_C(0x003a0012006b0003);
        val[i++] = 1u;
        val[i++] = (uint64_t)geo->utile_config;
        val[i++] = u->multisample_control;
        val[i++] = compact_va(ru->pre[0].va);
        val[i++] = compact_va(ru->pre[0].va);
        val[i++] = compact_va(ru->pre[1].va);
        val[i++] = compact_va(ru->pre[1].va);
        val[i++] = 1u;
        val[i++] = compact_va(ru->pre[2].va) | (UINT64_C(1) << 50);
        val[i++] = 0u;
        val[i++] = compact_va(u->vdm_base) & ~UINT64_C(3);
        val[i++] = compact_va(geo->layer_metadata);
        val[i++] = compact_va(geo->layer_metadata);
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0x8860u;
        val[i++] = (uint64_t)geo->region_stride;
        val[i++] = (uint64_t)geo->region_stride;
        val[i++] = 0x88u;
        val[i++] = (uint64_t)(2u | (u->ppp_control & 0x201u));
        val[i++] = (uint64_t)geo->pixels;
        val[i++] = (uint64_t)geo->screen;
        val[i++] = geo->x_blocks;
        val[i++] = geo->y_blocks;
        val[i++] = (uint64_t)geo->blocks;
        val[i++] = (uint64_t)geo->tpc_stride;
        val[i++] = 0x100u;
        val[i++] = (uint64_t)geo->layer_mode;
        val[i++] = 0u;
        val[i++] = UINT64_MAX;
        val[i++] = UINT64_MAX;
        val[i++] = 0u;
        val[i++] = 0x1cu;
        val[i++] = 0u;
        val[i++] = ift_w[0];
        val[i++] = ift_w[1];
        val[i++] = ift_w[2];
        val[i++] = ift_w[3];
        val[i++] = ift_w[4];
        val[i++] = ift_w[5];
        val[i++] = rt->scs.size_word;
        val[i++] = rt->scs.tail;
        val[i++] = rt->scs.stack;
        val[i++] = rt->scs.window;
        val[i++] = 0u;
        val[i++] = compact_va(ru->scene_list.va);
        val[i++] = compact_va(ru->scene_list.va);
        val[i++] = scratch_word;
        val[i++] = UINT64_C(0x6000400020);
        val[i++] = UINT64_C(0x200000001);
        val[i++] = (uint64_t)uuid;
        val[i++] = (uint64_t)uuid;
        val[i++] = (uint64_t)uuid;
        val[i++] = G15_USC_BASE;
        reg_count = encode_regs_bracketed(w + TA_REGS_OFF, g16g_ta_sel, val, i,
                                          rt->scs.enabled != 0u, 0u);
    }
    else if (work_abi == AGXW_G15_WORK_ABI_G15S)
    {
        uint32_t i = 0u;
        val[i++] = 0x200u;
        val[i++] = compact_va(ru->tilemap[0].va);
        val[i++] = compact_va(ru->tilemap[0].va);
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = compact_va(ru->tpc[0].va);
        val[i++] = compact_va(ru->heap_meta.va) | (UINT64_C(1) << 63);
        val[i++] = compact_va(ru->heap_meta.va) | (UINT64_C(1) << 63);
        val[i++] = UINT64_C(0x003a0012006b0003);
        val[i++] = 1u;
        val[i++] = (uint64_t)geo->utile_config;
        val[i++] = u->multisample_control;
        val[i++] = compact_va(ru->pre[0].va);
        val[i++] = compact_va(ru->pre[0].va);
        val[i++] = compact_va(ru->pre[1].va);
        val[i++] = compact_va(ru->pre[1].va);
        val[i++] = 1u;
        val[i++] = compact_va(ru->pre[2].va) | (UINT64_C(1) << 50);
        val[i++] = 0u;
        val[i++] = compact_va(u->vdm_base) & ~UINT64_C(3);
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 1u;
        val[i++] = 0u;
        val[i++] = compact_va(geo->layer_metadata);
        val[i++] = compact_va(geo->layer_metadata);
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = (uint64_t)(G15_PB_BLOCKS * G15_PB_PAGES_PER_BLOCK);
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0x8860u;
        val[i++] = (uint64_t)geo->region_stride;
        val[i++] = (uint64_t)geo->region_stride;
        val[i++] = 0x88u;
        val[i++] = (uint64_t)(2u | (u->ppp_control & 0x201u));
        val[i++] = (uint64_t)geo->pixels;
        val[i++] = (uint64_t)geo->screen;
        val[i++] = geo->x_blocks;
        val[i++] = geo->y_blocks;
        val[i++] = (uint64_t)geo->blocks;
        val[i++] = (uint64_t)geo->tpc_stride;
        val[i++] = 0x100u;
        val[i++] = (uint64_t)geo->layer_mode;
        val[i++] = 0x1cu; /* 0x12099 */
        val[i++] = 0x1cu; /* 0x101e1 */
        val[i++] = 0u;    /* 0x1c9e8 */
        val[i++] = ift_w[0];
        val[i++] = ift_w[1];
        val[i++] = ift_w[2];
        val[i++] = ift_w[3];
        val[i++] = ift_w[4];
        val[i++] = ift_w[5];
        val[i++] = rt->scs.size_word;
        val[i++] = rt->scs.tail;
        val[i++] = rt->scs.stack;
        val[i++] = rt->scs.window;
        val[i++] = UINT64_C(0x7f00400020); /* G15S_TA_UMA_PTC */
        val[i++] = UINT64_C(0x200000001);
        val[i++] = (uint64_t)uuid;
        val[i++] = (uint64_t)uuid;
        val[i++] = (uint64_t)uuid;
        val[i++] = 0u;
        val[i++] = compact_va(ru->scene_list.va);
        val[i++] = compact_va(ru->scene_list.va);
        val[i++] = scratch_word;
        reg_count = encode_regs_bracketed(w + TA_REGS_OFF, g15s_ta_sel, val, i,
                                          rt->scs.enabled != 0u, 0u);
    }
    else
    {
        uint32_t i = 0u;
        val[i++] = 1u;
        val[i++] = 0x200u;
        val[i++] = compact_va(ru->tilemap[0].va);
        val[i++] = compact_va(ru->tilemap[0].va);
        val[i++] = 0u; /* 0x1c041 (G15C multi-cluster) */
        val[i++] = 0u; /* 0x1c9d0 */
        val[i++] = compact_va(ru->tpc[0].va);
        val[i++] = compact_va(ru->heap_meta.va) | (UINT64_C(1) << 63);
        val[i++] = compact_va(ru->heap_meta.va) | (UINT64_C(1) << 63);
        val[i++] = UINT64_C(0x003a0012006b0003);
        val[i++] = 1u;
        val[i++] = (uint64_t)geo->utile_config;
        val[i++] = u->multisample_control;
        val[i++] = compact_va(ru->pre[0].va);
        val[i++] = compact_va(ru->pre[0].va);
        val[i++] = compact_va(ru->pre[1].va);
        val[i++] = compact_va(ru->pre[1].va);
        val[i++] = 1u;
        val[i++] = compact_va(ru->pre[2].va) | (UINT64_C(1) << 50);
        val[i++] = 0u;
        val[i++] = compact_va(u->vdm_base) & ~UINT64_C(3);
        val[i++] = 0u; /* 0x1c948 */
        val[i++] = 0u; /* 0x1c888 */
        val[i++] = 1u; /* 0x1c890: G15C non-clustered mode */
        val[i++] = 0u; /* 0x1c918 */
        val[i++] = compact_va(geo->layer_metadata);
        val[i++] = compact_va(geo->layer_metadata);
        val[i++] = 0u; /* 0x1c089 */
        val[i++] = 0u; /* 0x1c9e0 */
        val[i++] = 0u; /* 0x16c41 */
        val[i++] = 0u; /* 0x1ca40 */
        val[i++] = (uint64_t)(G15_PB_BLOCKS * G15_PB_PAGES_PER_BLOCK);
        val[i++] = 0u; /* 0x1c920 */
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0x8860u;
        val[i++] = (uint64_t)geo->region_stride;
        val[i++] = (uint64_t)geo->region_stride;
        val[i++] = 0x88u;
        val[i++] = (uint64_t)(2u | (u->ppp_control & 0x201u));
        val[i++] = (uint64_t)geo->pixels;
        val[i++] = (uint64_t)geo->screen;
        val[i++] = geo->x_blocks;
        val[i++] = geo->y_blocks;
        val[i++] = (uint64_t)geo->blocks;
        val[i++] = (uint64_t)geo->tpc_stride;
        val[i++] = 0x100u;
        val[i++] = (uint64_t)geo->layer_mode;
        val[i++] = 0u;
        val[i++] = UINT64_MAX;
        val[i++] = UINT64_MAX;
        val[i++] = 0u;
        val[i++] = 0x1cu;
        val[i++] = (uint64_t)(geo->layer_mode & 0x47ffu);
        val[i++] = ift_w[0];
        val[i++] = ift_w[1];
        val[i++] = ift_w[2];
        val[i++] = ift_w[3];
        val[i++] = ift_w[4];
        val[i++] = ift_w[5];
        val[i++] = rt->scs.size_word;
        val[i++] = rt->scs.tail;
        val[i++] = rt->scs.stack;
        val[i++] = rt->scs.window;
        val[i++] = 0u; /* shared PB manager parameter_id = 0 */
        val[i++] = compact_va(ru->scene_list.va);
        val[i++] = compact_va(ru->scene_list.va);
        val[i++] = scratch_word;
        val[i++] = UINT64_C(0x6000400020);
        val[i++] = UINT64_C(0x200000001);
        val[i++] = (uint64_t)uuid;
        val[i++] = (uint64_t)uuid;
        val[i++] = (uint64_t)uuid;
        val[i++] = G15_USC_BASE;
        val[i++] = 33u; /* 0x14308: 26B123 shared render UMA free-list slot */
        if (cl != NULL && cl->enabled)
        {
            /* 4-cluster T6031 G15C vertex tiling (g15/encode.rs:648-660). */
            val[4] = compact_va(cl->ct);
            val[5] = compact_va(cl->ct);
            val[21] = compact_va(cl->m2);
            val[22] = compact_va(cl->m3);
            val[23] = cl->control;
            val[24] = G15_CLUSTER_INDEX;
            val[27] = (cl->layermeta != 0u) ? compact_va(cl->layermeta) : 0u;
            val[28] = (cl->layermeta != 0u) ? compact_va(cl->layermeta) : 0u;
            val[29] = compact_va(cl->m4) & ~UINT64_C(127);
            val[30] = compact_va(cl->m4) & ~UINT64_C(127);
            val[31] = cl->pb_pages;
            val[32] = compact_va(cl->m1);
        }
        reg_count = encode_regs_bracketed(w + TA_REGS_OFF, g15_ta_sel, val, i,
                                          rt->scs.enabled != 0u, 0u);
    }

    put32(w, 0x00u, 0u); /* work_type::TA */
    put64(w, 0x04u, ta_counter);
    put32(w, 0x0cu, ctx);
    put64(w, 0x10u, gs->render_notifier.va + NOTIFIER_TA_REC);
    put32(w, 0x18u, 0u); /* parameter_id = 0 */
    put64(w, 0x20u, gs->pb_records.va);
    put64(w, 0x28u, ru->scene.va);
    put64(w, 0x30u, ru->scene.va + 0x100u);
    put64(w, 0x740u, ru->ta_work.lower_va + TA_REGS_OFF);
    put16(w, 0x748u, reg_count);
    put16(w, 0x74au, (uint16_t)(reg_count * 12u));
    put64(w, 0x760u, (work_abi == AGXW_G15_WORK_ABI_G15S) ? ru->tpc[0].va : ru->tpc_fw);
    put64(w, 0x768u, geo->tpc_bytes);
    put64(w, 0x770u, ru->ta_seq.va);
    put32(w, 0x778u, TA_SEQ_SIZE);
    put32(w, 0x77cu, 0x71u);
    put32(w, 0x780u, target);
    put64(w, 0x7a8u, compact_va(ru->pre[0].va));
    encode_render_metadata(w, 0x878u, gs->q_ta.user_stamp.va,
                           gs->q_ta.fw_stamp.va, target, 0u, uuid);
    put64(w, 0x8c8u, ru->its.va + 0x00u);
    put64(w, 0x8d0u, ru->its.va + 0x08u);
    put64(w, 0x8feu, gs->r_descriptor.va);
    put8(w, 0x906u, 1u);
    put64(w, 0x90fu, ru->aux_fw + 0x100u);
    /* V26B123: 8-byte binding generation at 0x917 */
    put64(w, TA_GENERATION_OFF, (uint64_t)gs->binding_generation);

    /* TA microsequence */
    put32(q, 0x00u, 5u); /* TA_START */
    put64(q, 0x14u, work + 0x40u);
    put64(q, 0x1cu, gs->pb_records.va);
    put64(q, 0x24u, ru->scene.va);
    put64(q, 0x2cu, act_ta);
    put64(q, 0x34u, gs->q_ta.qinfo.va);
    put64(q, 0x3cu, work + 0x85cu);
    put32(q, 0x44u, ctx);
    put32(q, 0x48u, 1u);
    put32(q, 0x50u, 0u); /* parameter_id = 0 */
    put32(q, 0x60u, rt->scs.enabled != 0u ? 1u : 0u); /* TA START_SCS */
    put64(q, 0x64u, work + 0x784u);
    put64(q, 0x6cu, work + 0x8a8u);
    put32(q, 0x7cu, uuid);
    encode_inline_uma(q, 0x190u, gs->r_descriptor.va, ru->aux.va, ta_counter, 0u,
                      work_abi != AGXW_G15_WORK_ABI_G15S);
    encode_render_timestamps(q, 0x1ccu, work, gs->q_ta.qinfo.va, uuid, 0u, TA_AUXILIARY_OFF);
    {
        size_t f = TA_FINALIZE_OFF;
        put32(q, f + 0x00u, 6u); /* TA_FINALIZE */
        put64(q, f + 0x04u, ru->scene.va);
        put64(q, f + 0x0cu, gs->pb_records.va);
        put64(q, f + 0x14u, act_ta);
        put64(q, f + 0x1cu, gs->q_ta.qinfo.va);
        put64(q, f + 0x24u, work + 0x85cu);
        put32(q, f + 0x2cu, ctx);
        put64(q, f + 0x34u, work + 0x784u);
        put32(q, f + 0x40u, uuid);
        put64(q, f + 0x48u, gs->q_ta.fw_stamp.va);
        put32(q, f + 0x50u, target);
        put64(q, f + 0x78u, ru->ta_seq.va + 0x190u);
        put32(q, f + 0x80u, (uint32_t)(0u - (uint32_t)f));
        put64(q, f + 0x85u, work + TA_COMPLETION_OFF);
        put8(q, f + 0x8du,
             (uint8_t)((work_abi == AGXW_G15_WORK_ABI_G15S) ? 0u : 1u));
        put32(q, f + 0x94u, 0x40000002u); /* END */
    }
}

static void encode_fs_work(struct agxw_g15_boot_state *bs, struct agxw_g15_job_state *gs,
                           struct g15_render_unit *ru,
                           const struct agxw_g17_render_command *u, const struct g15_stage_rt *rt,
                           const struct g15_geometry *geo,
                           uint32_t ctx, uint32_t target, uint64_t fs_counter, uint32_t uuid)
{
    uint8_t *w = gs->scratch_fs_work;
    uint8_t *q = gs->scratch_fs_seq;
    enum agxw_g15_work_abi work_abi = g15_bs_work_abi(bs);
    uint32_t seq_size = g15_fs_seq_size(work_abi);
    uint64_t ift_w[6];
    g15_ift_words(&rt->ift, ift_w);
    uint64_t eot_r = prog_rsrc(u, &u->end_of_tile);
    /* ZLS_CONTROL bit 0 (depth-only ZLS) is only admitted on G16G (and M5 G17S);
     * Linux drm/asahi 4e93bc4b96 rejects bit 0 on all G15 (G15G/G15S/G15C) GPUs. */
    uint64_t zls_ctrl = (work_abi == AGXW_G15_WORK_ABI_G16G)
                            ? u->zls_control
                            : (u->zls_control & ~UINT64_C(1));
    uint64_t eot_a = prog_addr(G15_USC_BASE, &u->end_of_tile);
    uint64_t bg_r = prog_rsrc(u, &u->background);
    uint64_t bg_a = prog_addr(G15_USC_BASE, &u->background);
    uint64_t pbg_r = prog_rsrc(u, &u->partial_background);
    uint64_t pbg_a = prog_addr(G15_USC_BASE, &u->partial_background);
    uint64_t peot_r = prog_rsrc(u, &u->partial_end_of_tile);
    uint64_t peot_a = prog_addr(G15_USC_BASE, &u->partial_end_of_tile);
    /* Single shared value table keeps ARM64 kernel stack frame <= 1 KiB. */
    uint64_t val[84];
    uint16_t reg_count;
    uint64_t act_fs = bs->init[AGXW_G15_ID_ACTIVITY_FRAGMENT].va + 8u;
    uint64_t work = ru->fs_work.va;

    memset(w, 0, FS_WORK_SIZE);
    memset(q, 0, FS_SEQ_SIZE);

    if (work_abi == AGXW_G15_WORK_ABI_G15S)
    {
        uint32_t i = 0u;
        val[i++] = 1u;
        val[i++] = (uint64_t)geo->utile_config;
        val[i++] = eot_r;
        val[i++] = eot_a;
        val[i++] = bg_r;
        val[i++] = bg_a;
        val[i++] = (uint64_t)u->merge_upper_x;
        val[i++] = (uint64_t)u->merge_upper_y;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = u->multisample_control;
        val[i++] = (uint64_t)geo->isp_blocks;
        val[i++] = (uint64_t)geo->isp_blocks;
        val[i++] = (uint64_t)geo->screen;
        val[i++] = rt->scs.window | (UINT64_C(1) << 9);
        val[i++] = ru->heap_meta.va & ~UINT64_C(63);
        val[i++] = u->scissor_base & ~UINT64_C(3);
        val[i++] = u->depth_bias_base & ~UINT64_C(3);
        val[i++] = (uint64_t)geo->isp_control;
        val[i++] = ((uint64_t)u->height << 32) | (uint64_t)u->width;
        val[i++] = 0x100000u;
        val[i++] = (uint64_t)geo->tilebuffer_control;
        val[i++] = (uint64_t)u->depth_dimensions;
        val[i++] = (uint64_t)u->depth_clear;
        val[i++] = (uint64_t)u->stencil_clear;
        val[i++] = u->occlusion_query_base & ~UINT64_C(15);
        val[i++] = zls_ctrl;
        val[i++] = 0x04040404u;
        val[i++] = 0u;
        val[i++] = u->depth.base;
        val[i++] = u->depth.base;
        val[i++] = u->stencil.base;
        val[i++] = u->stencil.base;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = (uint64_t)u->depth.stride;
        val[i++] = (uint64_t)u->depth.stride;
        val[i++] = (uint64_t)u->stencil.stride;
        val[i++] = (uint64_t)u->stencil.stride;
        val[i++] = u->depth.compression_base;
        val[i++] = (uint64_t)u->depth.compression_stride;
        val[i++] = u->depth.compression_base;
        val[i++] = (uint64_t)u->depth.compression_stride;
        val[i++] = u->stencil.compression_base;
        val[i++] = (uint64_t)u->stencil.compression_stride;
        val[i++] = u->stencil.compression_base;
        val[i++] = (uint64_t)u->stencil.compression_stride;
        val[i++] = ru->tilemap[0].va;
        val[i++] = geo->layer_metadata;
        val[i++] = (uint64_t)geo->region_stride << 26;
        val[i++] = (uint64_t)geo->tile_mode;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0x8860u;
        val[i++] = ru->pass_aux.va;
        val[i++] = ru->pass_aux.va;
        val[i++] = 0x1cu; /* 0x120a1 */
        val[i++] = 0x1cu; /* 0x101e9 */
        val[i++] = 0u;    /* 0x160a8 */
        val[i++] = geo->native_tiles;
        val[i++] = 0u;    /* 0x160b8 */
        val[i++] = ift_w[0];
        val[i++] = ift_w[1];
        val[i++] = ift_w[2];
        val[i++] = ift_w[3];
        val[i++] = ift_w[4];
        val[i++] = ift_w[5];
        val[i++] = rt->scs.size_word;
        val[i++] = rt->scs.tail;
        val[i++] = rt->scs.stack;
        val[i++] = 0u;
        val[i++] = compact_va(ru->scene_list.va);
        val[i++] = UINT64_C(0x9f00400020); /* G15S_FS_UMA_PTC */
        val[i++] = UINT64_C(0x200000001);
        val[i++] = (uint64_t)uuid;
        val[i++] = (uint64_t)uuid;
        val[i++] = (uint64_t)uuid;
        reg_count = encode_regs_bracketed(w + FS_REGS_OFF, g15s_fs_sel, val, i,
                                          rt->scs.enabled != 0u, 1u);
    }
    else
    {
        uint32_t i = 0u;
        val[i++] = 1u;
        val[i++] = (uint64_t)geo->utile_config;
        val[i++] = eot_r;
        val[i++] = eot_a;
        val[i++] = bg_r;
        val[i++] = bg_a;
        val[i++] = (uint64_t)u->merge_upper_x;
        val[i++] = (uint64_t)u->merge_upper_y;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = u->multisample_control;
        val[i++] = (uint64_t)geo->isp_blocks;
        val[i++] = (uint64_t)geo->isp_blocks;
        val[i++] = (uint64_t)geo->screen;
        val[i++] = 0u;
        val[i++] = rt->scs.window | (UINT64_C(1) << 9);
        val[i++] = ru->heap_meta.va & ~UINT64_C(63);
        val[i++] = u->scissor_base & ~UINT64_C(3);
        val[i++] = u->depth_bias_base & ~UINT64_C(3);
        val[i++] = (uint64_t)geo->isp_control;
        val[i++] = ((uint64_t)u->height << 32) | (uint64_t)u->width;
        val[i++] = 0x100000u;
        val[i++] = (uint64_t)geo->tilebuffer_control;
        val[i++] = (uint64_t)u->depth_dimensions;
        val[i++] = (uint64_t)u->depth_clear;
        val[i++] = (uint64_t)u->stencil_clear;
        val[i++] = u->occlusion_query_base & ~UINT64_C(15);
        val[i++] = zls_ctrl;
        val[i++] = 0x04040404u;
        val[i++] = 0u;
        val[i++] = u->depth.base;
        val[i++] = u->depth.base;
        val[i++] = u->stencil.base;
        val[i++] = u->stencil.base;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = (uint64_t)u->depth.stride;
        val[i++] = (uint64_t)u->depth.stride;
        val[i++] = (uint64_t)u->stencil.stride;
        val[i++] = (uint64_t)u->stencil.stride;
        val[i++] = u->depth.compression_base;
        val[i++] = (uint64_t)u->depth.compression_stride;
        val[i++] = u->depth.compression_base;
        val[i++] = (uint64_t)u->depth.compression_stride;
        val[i++] = u->stencil.compression_base;
        val[i++] = (uint64_t)u->stencil.compression_stride;
        val[i++] = u->stencil.compression_base;
        val[i++] = (uint64_t)u->stencil.compression_stride;
        val[i++] = ru->tilemap[0].va;
        val[i++] = geo->layer_metadata;
        val[i++] = (uint64_t)geo->region_stride << 26;
        val[i++] = (uint64_t)geo->tile_mode;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0u;
        val[i++] = 0x8860u;
        val[i++] = ru->pass_aux.va;
        val[i++] = ru->pass_aux.va;
        val[i++] = 0x1cu;
        val[i++] = 0u;
        val[i++] = geo->native_tiles;
        if (work_abi == AGXW_G15_WORK_ABI_T6031)
            val[i++] = 0u; /* 0x160b8 (G15C multi-cluster) */
        val[i++] = ift_w[0];
        val[i++] = ift_w[1];
        val[i++] = ift_w[2];
        val[i++] = ift_w[3];
        val[i++] = ift_w[4];
        val[i++] = ift_w[5];
        val[i++] = rt->scs.size_word;
        val[i++] = rt->scs.tail;
        val[i++] = rt->scs.stack;
        val[i++] = UINT64_C(0x6000400020);
        val[i++] = UINT64_C(0x200000001);
        val[i++] = (uint64_t)uuid;
        val[i++] = (uint64_t)uuid;
        val[i++] = (uint64_t)uuid;
        val[i++] = 0u; /* shared PB manager parameter_id = 0 */
        val[i++] = compact_va(ru->scene_list.va);
        val[i++] = G15_USC_BASE;
        if (work_abi == AGXW_G15_WORK_ABI_T6031)
            val[i++] = 33u; /* 0x14048: 26B123 shared render UMA free-list slot */
        reg_count = encode_regs_bracketed(
            w + FS_REGS_OFF,
            (work_abi == AGXW_G15_WORK_ABI_G16G) ? g16g_fs_sel : g15_fs_sel, val, i,
            rt->scs.enabled != 0u, 1u);
    }

    put32(w, 0x00u, 1u); /* work_type::FS */
    put64(w, 0x04u, fs_counter);
    put32(w, 0x0cu, ctx);
    put64(w, 0x14u, ru->fs_seq.va);
    put32(w, 0x1cu, seq_size);
    put64(w, 0x20u, gs->render_notifier.va + NOTIFIER_FS_REC);
    put64(w, 0x28u, gs->pb_records.va);
    put64(w, 0x30u, ru->scene.va);
    put64(w, 0x38u, ru->scene.va + 0x100u);
    put64(w, 0x40u, ru->tilemap[0].va);
    if (work_abi == AGXW_G15_WORK_ABI_G15S)
    {
        put32(w, 0x48u, 0x88u);
        put32(w, 0x50u, 1u);
        put32(w, 0x54u, geo->isp_blocks);
        put32(w, 0x68u, u->merge_upper_x);
        put32(w, 0x6cu, u->merge_upper_y);
    }
    else
    {
        put32(w, 0x50u, 1u);
        put32(w, 0x54u, geo->isp_blocks);
        put32(w, 0x60u, (uint32_t)geo->x_blocks);
        put32(w, 0x64u, (uint32_t)geo->y_blocks);
        put32(w, 0x68u, geo->blocks);
    }
    put32(w, 0x78u, geo->tiles);
    put64(w, 0x780u, ru->fs_work.lower_va + FS_REGS_OFF);
    put16(w, 0x788u, reg_count);
    put16(w, 0x78au, (uint16_t)(reg_count * 12u));
    /* Firmware parameter mirrors */
    put64(w, 0x7a0u, u->depth_bias_base);
    put64(w, 0x7b0u, u->scissor_base);
    put64(w, 0x7c0u, u->occlusion_query_base);
    put64(w, 0x8f8u, bg_r);
    put64(w, 0x900u, bg_a);
    put64(w, 0x928u, pbg_r);
    put64(w, 0x930u, pbg_a);
    {
        /* Force Z/S store on TVB-overflow partial renders whenever a backing
         * depth/stencil plane is bound (matching G17/M5 PARTIAL_STORE). Never
         * force z_load/s_load here: JobParameters3 is shared with the initial
         * partial pass where loadOp=CLEAR must clear rather than load
         * uninitialized RAM. */
        uint64_t partial_zls =
            zls_ctrl |
            (u->depth.base != 0u ? (UINT64_C(1) << 19) : 0u) |
            (u->stencil.base != 0u ? (UINT64_C(1) << 18) : 0u);
        put64(w, 0x938u, partial_zls);
    }
    put64(w, 0x940u, 0x04040404u);
    put64(w, 0x948u, u->depth.base);
    put64(w, 0x950u, (uint64_t)u->depth.stride);
    put64(w, 0x958u, (uint64_t)u->depth.compression_stride);
    put64(w, 0x960u, u->depth.base);
    put64(w, 0x968u, u->depth.base);
    put64(w, 0x970u, u->depth.compression_base);
    put64(w, 0x978u, u->stencil.base);
    put64(w, 0x980u, (uint64_t)u->stencil.stride);
    put64(w, 0x988u, (uint64_t)u->stencil.compression_stride);
    put64(w, 0x990u, u->stencil.base);
    put64(w, 0x998u, u->stencil.base);
    put64(w, 0x9a0u, u->stencil.compression_base);
    put64(w, 0x9b8u, (uint64_t)geo->tilebuffer_control);
    put64(w, 0x9c0u, (uint64_t)geo->isp_control);
    put64(w, 0x9c8u, ((uint64_t)u->height << 32) | (uint64_t)u->width);
    put64(w, 0x9d0u, 0x100000u);
    put64(w, 0x9d8u, (uint64_t)geo->tile_mode);
    put64(w, 0x9f4u, eot_r);
    put64(w, 0x9fcu, eot_a);
    put64(w, 0xa14u, peot_r);
    put64(w, 0xa1cu, peot_a);
    put64(w, 0xa28u, ((uint64_t)u->stencil_clear << 32) | (uint64_t)u->depth_clear);
    put64(w, 0xa50u, (uint64_t)u->depth_dimensions);
    encode_render_metadata(w, 0xbc0u, gs->q_fs.user_stamp.va,
                           gs->q_fs.fw_stamp.va, target, 1u, uuid);
    put64(w, 0xc10u, ru->its.va + 0x20u);
    put64(w, 0xc18u, ru->its.va + 0x28u);
    put64(w, 0xc46u, gs->r_descriptor.va);
    put8(w, 0xc4eu, 1u);
    put64(w, 0xc57u, ru->aux_fw + 0x200u);
    /* V26B123: 8-byte binding generation at 0xc5f, flag=1 at 0xc8b */
    put64(w, FS_GENERATION_OFF, (uint64_t)gs->binding_generation);
    put8(w, FS_FLAG_OFF, 1u);

    /* FS microsequence */
    put32(q, 0x00u, 7u); /* FS_START */
    put64(q, 0x14u, work + 0x80u);
    put64(q, 0x1cu, ru->scene.va);
    put64(q, 0x24u, act_fs);
    put64(q, 0x2cu, work + 0xb70u);
    put64(q, 0x34u, ru->scene.va + ((work_abi == AGXW_G15_WORK_ABI_G15S) ? 0x4cu : 0x54u));
    put64(q, 0x3cu, work + 0xbb0u);
    put64(q, 0x44u, work + 0xbb4u);
    put64(q, 0x4cu, gs->q_fs.qinfo.va);
    put64(q, 0x54u, work);
    put32(q, 0x5cu, ctx);
    put32(q, 0x60u, 1u);
    put32(q, 0x68u, 0u); /* parameter_id = 0 */
    put32(q, 0x78u, rt->scs.enabled != 0u ? 1u : 0u); /* FS START_SCS */
    put64(q, 0x7cu, work + 0xa58u);
    put64(q, 0x84u, work + 0xbf0u);
    put32(q, 0xa0u, uuid);
    encode_inline_uma(q, 0x1b0u, gs->r_descriptor.va, ru->aux.va, fs_counter, 1u,
                      work_abi != AGXW_G15_WORK_ABI_G15S);
    {
        size_t ts_off = (work_abi == AGXW_G15_WORK_ABI_G16G) ? 0x1ecu : 0x1e4u;
        size_t f = (work_abi == AGXW_G15_WORK_ABI_G16G) ? FS_FINALIZE_OFF_G16G : FS_FINALIZE_OFF;
        encode_render_timestamps(q, ts_off, work, gs->q_fs.qinfo.va, uuid, 1u, FS_AUXILIARY_OFF);
        put32(q, f + 0x00u, 8u); /* FS_FINALIZE */
        put32(q, f + 0x04u, uuid);
        put64(q, f + 0x0cu, gs->q_fs.fw_stamp.va);
        put32(q, f + 0x14u, target);
        put64(q, f + 0x1cu, ru->scene.va);
        put64(q, f + 0x24u, gs->pb_records.va);
        put32(q, f + 0x2cu, 1u);
        put64(q, f + 0x30u, act_fs);
        put64(q, f + 0x38u, work + 0xbb0u);
        put64(q, f + 0x40u, work + 0xbb4u);
        put64(q, f + 0x48u, work + 0xb70u);
        put64(q, f + 0x50u, gs->q_fs.qinfo.va);
        put64(q, f + 0x58u, work);
        put32(q, f + 0x60u, ctx);
        put64(q, f + 0x64u, work + 0xa58u);
        put64(q, f + 0x98u, ru->fs_seq.va + 0x1b0u);
        put32(q, f + 0xa0u, (uint32_t)(0u - (uint32_t)f));
        put64(q, f + 0xa5u, work + FS_COMPLETION_OFF);
        if (work_abi == AGXW_G15_WORK_ABI_G15S)
        {
            put32(q, f + 0xadu, AGXW_G15_EVENT_FS);
            put32(q, f + 0xb4u, 0x40000002u); /* END */
        }
        else if (work_abi == AGXW_G15_WORK_ABI_G16G)
        {
            put32(q, f + 0xadu, 1u);
            put8(q, f + 0xb1u, 1u);
            put32(q, f + 0xb2u, AGXW_G15_EVENT_FS);
            put32(q, f + 0xbcu, 0x40000002u); /* END */
        }
        else
        {
            put32(q, f + 0xadu, 1u);
            put8(q, f + 0xb1u, 1u);
            put16(q, f + 0xb2u, (uint16_t)AGXW_G15_EVENT_FS);
            put32(q, f + 0xb4u, 0x40000002u); /* END */
        }
    }
}

static void encode_scene(struct agxw_g15_job_state *gs, struct g15_render_unit *ru,
                         uint32_t ctx, uint32_t target, uint64_t uma_submitted, int do_initbm)
{
    uint8_t *sc = gs->scratch_scene;
    memset(sc, 0, SCENE_COPY_BYTES);
    put64(sc, 0x00u, ru->scene_user.va);
    put64(sc, 0x08u, ru->scratch_fw);
    put64(sc, 0x28u, compact_va(ru->scene_list.va));
    put64(sc, 0x40u, ru->scene.va + 0x200u);
    put64(sc, 0x500u, uma_submitted);
    if (do_initbm)
        encode_initbm(sc + 0x300u, ctx, 0u, gs->pb_records.va, target);
    encode_barrier(sc + 0x340u, gs->q_ta.fw_stamp.va, target, AGXW_G15_EVENT_TA, target, 0u, 0u);
}

static void encode_compute_work(struct agxw_g15_boot_state *bs, struct agxw_g15_job_state *gs,
                                struct g15_compute_unit *cu,
                                const struct agxw_g17_compute_command *c,
                                const struct g15_stage_rt *rt, uint32_t ctx,
                                uint32_t ordinal, uint32_t target, int is_g15s)
{
    uint8_t *w = gs->scratch_cp_work;
    uint8_t *q = gs->scratch_cp_seq;
    enum agxw_g15_work_abi work_abi = g15_bs_work_abi(bs);
    uint64_t ift_w[6];
    g15_ift_words(&rt->ift, ift_w);
    uint64_t work = cu->work.va;
    uint64_t seq_va = work + CP_SEQ_EMBED_OFF;
    uint64_t stats_fw = bs->init[AGXW_G15_ID_ACTIVITY_COMPUTE].va;
    uint64_t pre = cu->preempt.va;
    /* Preempt tail: 0xd80 + clusters*0x700 (1c=0x1480, 2c T6030=0x1b80, 4c T6031=0x2980). */
    uint64_t clusters = (bs != NULL && bs->chip != NULL && bs->chip->num_clusters != 0u)
                            ? (uint64_t)bs->chip->num_clusters
                            : (is_g15s ? UINT64_C(2) : UINT64_C(4));
    uint64_t pre_tail_off = UINT64_C(0xd80) + clusters * UINT64_C(0x700);
    uint64_t pre_tail = pre + pre_tail_off;
    uint64_t cp_ptc = (work_abi == AGXW_G15_WORK_ABI_T6031 && !is_g15s)
                          ? UINT64_C(0x6000400020)
                          : UINT64_C(0x13200400020);
    uint64_t pool_w0 = (work_abi == AGXW_G15_WORK_ABI_G16G) ? UINT64_C(0x1588000)
                                                            : UINT64_C(0x31cc000);
    uint64_t pool_w1 = (work_abi == AGXW_G15_WORK_ABI_G16G) ? UINT64_C(0xef8000)
                                                            : UINT64_C(0x2308000);
    uint64_t ctx_o1 = (work_abi == AGXW_G15_WORK_ABI_G16G)
                          ? UINT64_C(0xf400)
                          : ((work_abi == AGXW_G15_WORK_ABI_G15S || is_g15s) ? UINT64_C(0x1e400)
                                                                             : UINT64_C(0x3c400));
    uint64_t ctx_o2 = (work_abi == AGXW_G15_WORK_ABI_G16G)
                          ? UINT64_C(0x1e800)
                          : ((work_abi == AGXW_G15_WORK_ABI_G15S || is_g15s) ? UINT64_C(0x3c800)
                                                                             : UINT64_C(0x78800));
    uint64_t ctx_o3 = (work_abi == AGXW_G15_WORK_ABI_G16G)
                          ? UINT64_C(0x1f000)
                          : ((work_abi == AGXW_G15_WORK_ABI_G15S || is_g15s) ? UINT64_C(0x3d800)
                                                                             : UINT64_C(0x7a800));
    uint64_t val[25];
    uint32_t i = 0u;
    val[i++] = pre;
    val[i++] = c->control_stream_base;
    val[i++] = pre_tail;
    val[i++] = pre_tail + 8u;
    val[i++] = pre_tail + 0x10u;
    val[i++] = pre_tail + 0x18u;
    val[i++] = UINT64_C(0x154024201);
    val[i++] = UINT64_C(0x10c08860);
    if (work_abi != AGXW_G15_WORK_ABI_G16G)
        val[i++] = UINT64_C(0x1c); /* 0x12091: REG_G15_STAGE_CTRL */
    val[i++] = UINT64_C(0x1c);     /* 0x101d9: REG_STAGE_CTRL */
    val[i++] = ift_w[0];
    val[i++] = ift_w[1];
    val[i++] = ift_w[2];
    val[i++] = ift_w[3];
    val[i++] = ift_w[4];
    val[i++] = ift_w[5];
    val[i++] = rt->scs.size_word;
    val[i++] = rt->scs.tail;
    val[i++] = rt->scs.stack;
    val[i++] = rt->scs.window;
    val[i++] = cp_ptc;
    val[i++] = UINT64_C(0x200000001);
    val[i++] = 1u;
    val[i++] = 1u;
    val[i++] = 1u;
    if (work_abi == AGXW_G15_WORK_ABI_G16G)
        val[i++] = G15_USC_BASE; /* 0x10071: REG_HAL200_USC_BASE */

    memset(w, 0, CP_WORK_COPY_BYTES);
    memset(q, 0, CP_SEQ_SIZE);

    uint16_t reg_count = encode_regs_bracketed(
        w + CP_REGS_OFF,
        (work_abi == AGXW_G15_WORK_ABI_G16G) ? g16g_cp_sel : g15_cp_sel, val, i,
        rt->scs.enabled != 0u, 0u);
    put32(w, 0x00u, 3u); /* work_type::COMPUTE */
    put32(w, 0x0cu, ctx);
    put64(w, 0x10u, gs->compute_notifier.va + NOTIFIER_CP_REC);
    put64(w, 0x720u, cu->work.lower_va + CP_REGS_OFF);
    put16(w, 0x728u, reg_count);
    put16(w, 0x72au, (uint16_t)(reg_count * 12u));
    put64(w, 0x760u, seq_va);
    put32(w, 0x768u, CP_SEQ_SIZE);
    put64(w, 0x798u, pre);
    put64(w, 0x7a0u, c->control_stream_end - 4u);
    put64(w, 0x7c8u, UINT64_C(0x154024201));
    put32(w, 0x7e8u, 0xffffffffu);
    put64(w, 0x800u, gs->q_cp.user_stamp.va);
    put64(w, 0x808u, gs->q_cp.fw_stamp.va);
    put32(w, 0x810u, target);
    put32(w, 0x814u, AGXW_G15_EVENT_COMPUTE);
    put32(w, 0x818u, 0u);
    put32(w, 0x81cu, 1u);
    put64(w, 0x820u, ((uint64_t)(ordinal - 1u) << 32) | 1u);
    put64(w, 0x834u, cu->its.va);
    put64(w, 0x83cu, cu->its.va + 8u);
    put64(w, 0x86au, gs->cp_descriptor.va);
    put8(w, 0x872u, 1u);
    put64(w, 0x873u, pool_w0);
    put64(w, 0x87bu, pool_w1);
    put64(w, 0x883u, cu->aux_fw);
    /* V26B123: 8-byte binding generation at 0x88b */
    put64(w, CP_GENERATION_OFF, (uint64_t)gs->binding_generation);

    /* Compute microsequence (embedded at work + 0x900) */
    put32(q, 0x00u, 0x0bu); /* COMPUTE_START */
    put64(q, 0x14u, work + 0x20u);
    put64(q, 0x1cu, stats_fw);
    put64(q, 0x24u, gs->q_cp.qinfo.va);
    put32(q, 0x2cu, ctx);
    put32(q, 0x30u, 1u); /* fault_mask */
    put32(q, 0x38u, ordinal - 1u);
    put32(q, 0x3cu, 0u);
    put32(q, 0x40u, rt->scs.enabled != 0u ? 1u : 0u); /* COMPUTE START_SCS */
    put64(q, 0x44u, work + 0x76cu);
    put32(q, 0x50u, 1u);
    put32(q, 0x158u, 0u); /* attachment count */
    put64(q, 0x160u, gs->cp_descriptor.va);
    put64(q, 0x178u, cu->aux.va);
    put64(q, 0x188u, cu->ctx_store.va);
    put64(q, 0x190u, cu->ctx_store.va + ctx_o1);
    put64(q, 0x198u, cu->ctx_store.va + ctx_o2);
    put64(q, 0x1a0u, cu->ctx_store.va + ctx_o3);
    put64(q, 0x1a8u, work + CP_TARGET_OFF);
    put32(q, 0x1b8u, AGXW_G15_EVENT_COMPUTE);
    /* Start & end timestamp records at 0x1bc & 0x20c */
    for (uint32_t end = 0; end < 2u; end++)
    {
        size_t off = end ? 0x20cu : 0x1bcu;
        put32(q, off + 0x00u, end ? 3u : 0x80000003u);
        put64(q, off + 0x04u, work + 0x82cu);
        put64(q, off + 0x0cu, work + 0x834u);
        put64(q, off + 0x14u, work + (end ? 0x83cu : 0x834u));
        put64(q, off + 0x1cu, gs->q_cp.qinfo.va);
        put64(q, off + 0x24u, 0u);
        put64(q, off + 0x2cu, work + CP_AUXILIARY_OFF);
        put64(q, off + 0x34u, work + 0x7dcu);
        put64(q, off + 0x44u, 1u);
    }
    put32(q, 0x208u, 1u);
    {
        size_t f = CP_FINALIZE_OFF;
        put32(q, f + 0x00u, 0x0cu); /* COMPUTE_FINALIZE */
        put64(q, f + 0x04u, stats_fw);
        put64(q, f + 0x0cu, gs->q_cp.qinfo.va);
        put32(q, f + 0x14u, ctx);
        put64(q, f + 0x18u, work + 0x76cu);
        put32(q, f + 0x24u, 1u);
        put64(q, f + 0x2cu, gs->q_cp.fw_stamp.va);
        put32(q, f + 0x34u, target);
        /* Must point to StartCompute's inline UMA record (seq_va + 0x160), NOT work + 0x86a:
         * 26B123 finalize (0x2bd6c) reads [ptr+0x10] and adds it into cp_descriptor+0x48. */
        put64(q, f + 0x5cu, seq_va + 0x160u);
        put32(q, f + 0x64u, (uint32_t)(0u - (uint32_t)f));
        put8(q, f + 0x68u, 0u);
        put64(q, f + 0x69u, work + CP_TARGET_OFF);
        put64(q, f + 0x71u, work + CP_COMPLETION_OFF);
        put32(q, 0x2d4u, 0x40000002u); /* END */
    }
    memcpy(w + CP_SEQ_EMBED_OFF, q, CP_SEQ_SIZE);
}

/* ---- Pass/Compute per-use scratch scrubs (NEVER reset allocator/list/PB state) ----- */

static void zero_chunked_range(const struct agxw_g17_job_object *chunks, uint32_t chunk_count,
                               uint64_t start, uint64_t end)
{
    if (end <= start)
        return;
    for (uint32_t i = 0u; i < chunk_count; i++)
    {
        uint64_t c0 = (uint64_t)i * CHUNK_4M;
        uint64_t c1 = c0 + CHUNK_4M;
        if (end <= c0)
            break;
        if (start >= c1)
            continue;
        uint64_t s = start > c0 ? start : c0;
        uint64_t e = end < c1 ? end : c1;
        if (chunks[i].memory.cpu != NULL && e > s)
            memset((uint8_t *)chunks[i].memory.cpu + (size_t)(s - c0), 0, (size_t)(e - s));
    }
}

static void scrub_render_pass(struct g15_render_unit *ru, uint32_t tpc_chunks)
{
    if (ru->tpc_dirty != 0u)
    {
        zero_chunked_range(ru->tpc, tpc_chunks, 0u, ru->tpc_dirty);
        ru->tpc_dirty = 0u;
    }
    if (ru->tilemap_dirty != 0u)
    {
        zero_chunked_range(ru->tilemap, G15_TILEMAP_CHUNKS, 0u, ru->tilemap_dirty);
        ru->tilemap_dirty = 0u;
    }
    if (ru->ct_dirty != 0u)
    {
        zero_chunked_range(ru->ct, G15_CT_CHUNKS, 0u, ru->ct_dirty);
        ru->ct_dirty = 0u;
        ru->ct_meta_off = 0u;
        ru->ct_last_bytes = 0u;
    }
    ru->was_clustered = 0u;
    memset(ru->aux.memory.cpu, 0, 0x4000u);
    memset(ru->scene_list.memory.cpu, 0, 0x4000u);
    memset(ru->pass_aux.memory.cpu, 0, 0x20000u);
    memset(ru->heap_meta.memory.cpu, 0, 0x4000u);
    memset(ru->scene_user.memory.cpu, 0, 0x10000u);
    memset(ru->scene.mem.cpu, 0, SCENE_SIZE);
    memset(ru->its.mem.cpu, 0, 0x40u);
    for (uint32_t i = 0; i < 3u; i++)
        memset(ru->pre[i].memory.cpu, 0, 0x4000u);
    ru->last_ttb0 = 0u;
    ru->clean = 1u;
}

/* Same-VM clean reuse fast scrub (matching Linux g16/slots.rs:673-702):
 * zero only tilemap_dirty + heap_meta + aux/scene_list, preserving tpc_dirty
 * (and ct_dirty when partial-scrubbed) high-water mark for cross-VM full scrub. */
static void scrub_render_pass_fast(struct g15_render_unit *ru, uint32_t tpc_chunks,
                                   uint32_t scrub_mode)
{
    if (ru->tilemap_dirty != 0u)
    {
        zero_chunked_range(ru->tilemap, G15_TILEMAP_CHUNKS, 0u, ru->tilemap_dirty);
        ru->tilemap_dirty = 0u;
    }
    if (ru->ct_dirty != 0u)
    {
        if (scrub_mode == 0u)
        {
            zero_chunked_range(ru->ct, G15_CT_CHUNKS, 0u, ru->ct_dirty);
            ru->ct_dirty = 0u;
            ru->ct_meta_off = 0u;
            ru->ct_last_bytes = 0u;
        }
        else if (scrub_mode == 1u || scrub_mode == 2u)
        {
            /* Skip zeroing the large 1.2-5.0 MiB WC cluster tilemap body;
             * scrub only the trailing m1..m4 metadata (~80-96 KiB). Keep
             * ct_dirty high-water mark for cross-VM full scrub_render_pass. */
            if (ru->ct_last_bytes > ru->ct_meta_off)
                zero_chunked_range(ru->ct, G15_CT_CHUNKS, ru->ct_meta_off, ru->ct_last_bytes);
        }
        /* scrub_mode >= 3: skip CT scrub on same-VM reuse (ct_dirty preserved). */
    }
    if (ru->was_clustered != 0u)
    {
        /* Clustered TA uses pre[0..2], pass_aux, scene_user, and TPC tail pointers across
         * 4 clusters; scrub them before reuse to avoid stale preemption/TPC fragment drops. */
        if (scrub_mode < 2u && ru->tpc_dirty != 0u)
        {
            zero_chunked_range(ru->tpc, tpc_chunks, 0u, ru->tpc_dirty);
            ru->tpc_dirty = 0u;
        }
        if (scrub_mode < 4u)
        {
            for (uint32_t i = 0; i < 3u; i++)
                memset(ru->pre[i].memory.cpu, 0, 0x4000u);
            memset(ru->pass_aux.memory.cpu, 0, 0x20000u);
            memset(ru->scene_user.memory.cpu, 0, 0x10000u);
        }
        ru->was_clustered = 0u;
    }
    memset(ru->aux.memory.cpu, 0, 0x4000u);
    memset(ru->scene_list.memory.cpu, 0, 0x4000u);
    memset(ru->heap_meta.memory.cpu, 0, 0x4000u);
    memset(ru->its.mem.cpu, 0, 0x40u);
    ru->clean = 1u;
}

static void scrub_compute_unit(struct g15_compute_unit *cu)
{
    memset(cu->its.mem.cpu, 0, 16u);
    memset(cu->aux.memory.cpu, 0, 0x4000u);
    memset(cu->ctx_store.memory.cpu, 0, 0x80000u);
    /* Linux g15/slots.rs:80,134: T6031 4-cluster preemption buffer is 0x10000 (64 KiB) filled with 0xcc. */
    memset(cu->preempt.memory.cpu, 0xcc, 0x10000u);
    cu->preempt_dirty = 0u;
    cu->scrubbed = 1u;
}

/* ---- Context registration (zero-stamp barrier on TA queue, matching g16/engine.rs) - */

static int register_sched_ctx(struct agxw_g17_job *j, struct agxw_g15_job_state *gs)
{
    struct agxw_g17_boot *b = j->boot;
    uint64_t zero_va = gs->legacy_empty.va;
    uint64_t start = now_counter(b);
    uint32_t polls = 0u;

    encode_barrier(gs->reg_barrier.mem.cpu, zero_va, 0u, 0x80u, 0u, 0u, 0u);
    put64_v(gs->q_ta.ring.mem.cpu, 0u, gs->reg_barrier.va);
    mem_barrier(b);
    put32_v(gs->q_ta.qstate.mem.cpu, QSTATE_WRITE, 1u);
    mem_barrier(b);

    if (agxw_g15_boot_submit_channel(b, AGXW_G15_CHANNEL_TA, gs->q_ta.qinfo.va, 0u, 1u, 0u) != 0)
        return AGXW_G17_JOB_ERR_FIRMWARE;
    j->trace.doorbells++;

    for (;;)
    {
        if (agxw_g15_boot_poll(b) != 0 || agxw_g15_boot_halted(b))
            return AGXW_G17_JOB_ERR_FIRMWARE;
        uint32_t sc0 = get32_v(gs->sched_ctx.mem.cpu, 0u);
        int registered = ((sc0 & 0xffu) != 0xffu) && (((sc0 >> 8) & 0xffu) != 0xffu) &&
                         (((sc0 >> 16) & 0xffu) == 4u);
        uint32_t rd = get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_READ);
        uint32_t wr = get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_WRITE);
        if (registered && rd == 1u && wr == 1u &&
            agxw_g15_boot_channel_idle(b, AGXW_G15_CHANNEL_TA))
        {
            gs->q_ta.head = 1u;
            return 0;
        }
        polls++;
        if (deadline_expired(b, start, REGISTER_TIMEOUT_US, polls, 4000u))
            return AGXW_G17_JOB_ERR_TIMEOUT;
        agxw_g17_boot_sleep(b, 500u);
    }
}

/* ---- Command validation ------------------------------------------------------------ */

static int bytes_all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0u)
            return 0;
    return 1;
}

static int parse_render_ray_stage(const uint8_t *payload, size_t bytes, size_t off,
                                  struct g15_stage_rt *out)
{
    uint8_t wire[56];
    memset(wire, 0, sizeof(wire));
    if (payload != NULL && bytes > off)
    {
        size_t avail = bytes - off;
        if (avail > sizeof(wire))
            avail = sizeof(wire);
        memcpy(wire, payload + off, avail);
    }
    uint64_t layout = get64_le(wire, 0u);
    uint32_t aux = get32_le(wire, 8u);
    uint32_t pad = get32_le(wire, 12u);
    if (pad != 0u || (aux != 0u && (aux < 8u || aux > 32u)))
        return -1;
    if (g15_parse_ift(get64_le(wire, 16u), get64_le(wire, 24u), get32_le(wire, 32u),
                      get32_le(wire, 36u), get64_le(wire, 40u), get64_le(wire, 48u),
                      &out->ift) != 0)
        return -1;
    if (aux != 0u && !out->ift.enabled)
        return -1;
    if (g15_parse_scratch(layout, &out->scs) != 0)
        return -1;
    if (out->scs.enabled != out->ift.enabled)
        return -1;
    return 0;
}

static int validate_render_cmd(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper,
                               const void *payload, size_t bytes,
                               struct agxw_g17_render_command *out,
                               struct g15_stage_rt out_rt[2],
                               struct g15_stage_prefixes *out_stage,
                               struct agxw_g17_job_refusal *refusal)
{
    const uint8_t *raw = (const uint8_t *)payload;
    struct agxw_g17_render_command cmd;
    struct g15_stage_rt rt[2];
    struct g15_stage_prefixes stage;
    struct g15_geometry geo;
    size_t base_bytes, max_bytes;
    int has_stage;
    int st;

    rt[0] = g15_stage_rt_none();
    rt[1] = g15_stage_rt_none();
    memset(&stage, 0, sizeof(stage));
    if (refusal != NULL)
        memset(refusal, 0, sizeof(*refusal));
    if (payload == NULL && bytes != 0u)
    {
        if (refusal != NULL)
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    has_stage = (bytes >= 4u && (get32_le(raw, 0u) & G15_RENDER_STAGE_PREFIXES) != 0u);
    if (has_stage && bytes < G15_UAPI_RENDER_STAGED_SIZE)
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED;
            refusal->detail.step = AGXW_G17_TRANSLATE_STEP_PARSE;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    max_bytes = has_stage ? G15_UAPI_RENDER_STAGED_SIZE : AGXW_G17_UAPI_RENDER_SIZE;
    if (bytes > max_bytes && !bytes_all_zero(raw + max_bytes, bytes - max_bytes))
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
    if (parse_render_ray_stage(raw, bytes, AGXW_G17_UAPI_RENDER_RAY_QUERY, &rt[0]) != 0 ||
        parse_render_ray_stage(raw, bytes, AGXW_G17_UAPI_RENDER_RAY_QUERY + 56u, &rt[1]) != 0)
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = AGXW_G17_TRANSLATE_PAYLOAD_TAIL;
            refusal->detail.step = AGXW_G17_TRANSLATE_STEP_PARSE;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (has_stage)
    {
        size_t off = AGXW_G17_UAPI_RENDER_SIZE;
        uint32_t w0 = get32_le(raw, off + 0u);
        uint32_t res1 = get32_le(raw, off + 4u);
        uint64_t prior_cdm = get64_le(raw, off + 8u);
        uint32_t w4 = get32_le(raw, off + 16u);
        uint32_t res3 = get32_le(raw, off + 20u);
        uint64_t prior_vdm = get64_le(raw, off + 24u);
        if ((w0 >> 16) != 0u || res1 != 0u || (w4 >> 16) != 0u || res3 != 0u)
        {
            if (refusal != NULL)
            {
                refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
                refusal->translate_status = AGXW_G17_TRANSLATE_PAYLOAD_TAIL;
                refusal->detail.step = AGXW_G17_TRANSLATE_STEP_PARSE;
            }
            return AGXW_G17_JOB_ERR_TRANSLATE;
        }
        stage.ta_cdm_barrier = (uint16_t)(w0 & 0xffffu);
        stage.ta_prior_cdm = prior_cdm;
        stage.ta_vdm_barrier = (uint16_t)(w4 & 0xffffu);
        stage.ta_prior_vdm = prior_vdm;
        stage.valid = 1u;
    }
    /* G15C orders all render/compute submissions in strict submission order via
     * firmware barriers, so any valid prior_vdm / prior_cdm ordinal is satisfied. */
    const struct agxw_g15_chip_spec *chip = g15_job_chip(j);
    uint32_t active_cores = (j->boot != NULL && j->boot->trace.total_cores != 0u)
                                ? j->boot->trace.total_cores
                                : ((chip != NULL && chip->num_clusters != 0u &&
                                    chip->cores_per_cluster != 0u)
                                       ? (chip->num_clusters * chip->cores_per_cluster)
                                       : G15_ACTIVE_CORES);
    if (G15_UMA_BASE_SEEDS + g15_scs_extra_pages(rt[0].scs.pages, active_cores) +
            g15_scs_extra_pages(rt[1].scs.pages, active_cores) >
        (uint64_t)g15_r_uma_pool_chunks(j->boot) * UINT64_C(1024))
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = AGXW_G17_TRANSLATE_PAYLOAD_TAIL;
            refusal->detail.step = AGXW_G17_TRANSLATE_STEP_COMMAND;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (cmd.width == 0u || cmd.height == 0u || cmd.width > 16384u || cmd.height > 16384u ||
        cmd.layers == 0u || (cmd.utile_width != 16u && cmd.utile_width != 32u) ||
        (cmd.utile_height != 16u && cmd.utile_height != 32u) ||
        (cmd.samples != 1u && cmd.samples != 2u && cmd.samples != 4u) ||
        (uint64_t)cmd.sample_size * (uint64_t)cmd.utile_width * (uint64_t)cmd.utile_height *
                (uint64_t)cmd.samples >
            UINT64_C(65536))
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = AGXW_G17_TRANSLATE_DIMENSIONS;
            refusal->detail.step = AGXW_G17_TRANSLATE_STEP_COMMAND;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    compute_geometry(chip, &cmd, VA_HEAP_META(0), &geo);
    if (geo.tpc_bytes > (uint64_t)g15_tpc_chunks(j->boot) * CHUNK_4M ||
        geo.tilemap_bytes > G15_TILEMAP_BYTES)
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = AGXW_G17_TRANSLATE_DIMENSIONS;
            refusal->detail.step = AGXW_G17_TRANSLATE_STEP_COMMAND;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if ((cmd.vdm_base & 3u) != 0u || cmd.vdm_base < G15_COMPACT_BASE ||
        cmd.vdm_base >= G15_COMPACT_END || !check_range(j, mapper, cmd.vdm_base, 4u, 0))
    {
        if (refusal != NULL)
        {
            refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
            refusal->translate_status = AGXW_G17_TRANSLATE_ADDRESS_RANGE;
            refusal->detail.step = AGXW_G17_TRANSLATE_STEP_COMMAND;
            refusal->detail.range_refused = 1u;
            refusal->detail.range_address = cmd.vdm_base;
            refusal->detail.range_size = 4u;
        }
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    {
        const struct {
            uint64_t va;
            uint64_t size;
            int write;
        } checks[11] = {
            { cmd.scissor_base != 0u ? (cmd.scissor_base & ~UINT64_C(3)) : 0u, 4u, 0 },
            { cmd.depth_bias_base != 0u ? (cmd.depth_bias_base & ~UINT64_C(3)) : 0u, 4u, 0 },
            { cmd.occlusion_query_base != 0u ? (cmd.occlusion_query_base & ~UINT64_C(15)) : 0u,
              16u, 1 },
            { cmd.background.usc != 0u ? prog_addr(G15_USC_BASE, &cmd.background) : 0u, 4u, 0 },
            { cmd.end_of_tile.usc != 0u ? prog_addr(G15_USC_BASE, &cmd.end_of_tile) : 0u, 4u, 0 },
            { cmd.partial_background.usc != 0u ? prog_addr(G15_USC_BASE, &cmd.partial_background)
                                               : 0u,
              4u, 0 },
            { cmd.partial_end_of_tile.usc != 0u ? prog_addr(G15_USC_BASE, &cmd.partial_end_of_tile)
                                                : 0u,
              4u, 0 },
            { rt[0].ift.enabled ? rt[0].ift.pool : 0u, rt[0].ift.pool_bytes, 0 },
            { rt[0].ift.enabled ? (rt[0].ift.default_program & UINT64_C(0x0000ffffffffffff)) : 0u,
              4u, 0 },
            { rt[1].ift.enabled ? rt[1].ift.pool : 0u, rt[1].ift.pool_bytes, 0 },
            { rt[1].ift.enabled ? (rt[1].ift.default_program & UINT64_C(0x0000ffffffffffff)) : 0u,
              4u, 0 },
        };
        for (size_t ci = 0u; ci < 11u; ci++)
        {
            if (checks[ci].va != 0u &&
                !check_range(j, mapper, checks[ci].va, checks[ci].size, checks[ci].write))
            {
                if (refusal != NULL)
                {
                    refusal->status = AGXW_G17_JOB_ERR_TRANSLATE;
                    refusal->translate_status = AGXW_G17_TRANSLATE_ADDRESS_RANGE;
                    refusal->detail.step = AGXW_G17_TRANSLATE_STEP_COMMAND;
                    refusal->detail.range_refused = 1u;
                    refusal->detail.range_address = checks[ci].va;
                    refusal->detail.range_size = checks[ci].size;
                }
                return AGXW_G17_JOB_ERR_TRANSLATE;
            }
        }
    }

    if (out != NULL)
        *out = cmd;
    if (out_rt != NULL)
    {
        out_rt[0] = rt[0];
        out_rt[1] = rt[1];
    }
    if (out_stage != NULL)
        *out_stage = stage;
    return 0;
}

static int validate_compute_cmd(struct agxw_g17_job *j, struct agxw_kernel_uat_mapper *mapper,
                                const void *payload, size_t bytes,
                                struct agxw_g17_compute_command *out,
                                struct g15_stage_rt *out_rt,
                                struct agxw_g17_job_refusal *refusal)
{
    const uint8_t *raw = (const uint8_t *)payload;
    struct agxw_g17_compute_command cmd;
    struct g15_stage_rt rt = g15_stage_rt_none();
    uint8_t tail[48];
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
    if ((cmd.flags & ~(G15_COMPUTE_AS_BUILD | G15_COMPUTE_NO_QUERY_ACCESS |
                       AGXW_G17_COMPUTE_ADMITTED_FLAGS)) != 0u)
    {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_FLAGS_UNKNOWN_BITS, refusal);
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    memset(tail, 0, sizeof(tail));
    if (raw != NULL && bytes > AGXW_G17_UAPI_COMPUTE_UNSUPPORTED)
    {
        size_t avail = bytes - AGXW_G17_UAPI_COMPUTE_UNSUPPORTED;
        if (avail > sizeof(tail))
            avail = sizeof(tail);
        memcpy(tail, raw + AGXW_G17_UAPI_COMPUTE_UNSUPPORTED, avail);
    }
    const struct agxw_g15_chip_spec *chip = g15_job_chip(j);
    uint32_t active_cores = (j->boot != NULL && j->boot->trace.total_cores != 0u)
                                ? j->boot->trace.total_cores
                                : ((chip != NULL && chip->num_clusters != 0u &&
                                    chip->cores_per_cluster != 0u)
                                       ? (chip->num_clusters * chip->cores_per_cluster)
                                       : G15_ACTIVE_CORES);
    if (get32_le(tail, 0u) != 0u || get32_le(tail, 4u) != 0u ||
        g15_parse_ift(get64_le(tail, 8u), get64_le(tail, 16u), get32_le(tail, 24u),
                      get32_le(tail, 28u), get64_le(tail, 32u), get64_le(tail, 40u),
                      &rt.ift) != 0 ||
        g15_parse_scratch(cmd.scs_layout, &rt.scs) != 0 ||
        G15_UMA_BASE_SEEDS + g15_scs_extra_pages(rt.scs.pages, active_cores) >
            (uint64_t)g15_cp_uma_pool_chunks(j->boot) * UINT64_C(1024))
    {
        if (refusal != NULL)
            agxw_g17_job_compute_evidence(j, payload, bytes, AGXW_G17_JOB_COMPUTE_STEP_PARSE,
                                          AGXW_G17_JOB_ERR_TRANSLATE,
                                          AGXW_G17_TRANSLATE_PAYLOAD_TAIL, refusal);
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    /* G15C orders all render/compute submissions in strict submission order via
     * firmware barriers, so any valid prior_vdm / prior_cdm ordinal is satisfied. */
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
    /* G15C 26B123 executes full arbitrary-length CDM compute streams (no 48-byte ADD3 cap). */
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
    if (rt.ift.enabled)
    {
        uint64_t def_code = rt.ift.default_program & UINT64_C(0x0000ffffffffffff);
        if (!check_range(j, mapper, rt.ift.pool, rt.ift.pool_bytes, 0) ||
            (def_code != 0u && !check_range(j, mapper, def_code, 4u, 0)))
        {
            if (refusal != NULL)
            {
                agxw_g17_job_compute_evidence(j, payload, bytes,
                                              AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE,
                                              AGXW_G17_JOB_ERR_TRANSLATE,
                                              AGXW_G17_TRANSLATE_ADDRESS_RANGE, refusal);
                refusal->detail.range_refused = 1u;
                refusal->detail.range_address = rt.ift.pool;
                refusal->detail.range_size = rt.ift.pool_bytes;
            }
            return AGXW_G17_JOB_ERR_TRANSLATE;
        }
    }

    if (out != NULL)
        *out = cmd;
    if (out_rt != NULL)
        *out_rt = rt;
    return 0;
}

/* ---- Session open (shared by open and open_compute) -------------------------------- */

static int open_common(struct agxw_g17_job *j, struct agxw_g17_boot *boot,
                       const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                       const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes,
                       int is_compute)
{
    struct agxw_g17_job_memory state_mem;
    struct agxw_g15_job_state *gs;
    uint64_t ttbat_cur[2] = {0, 0};
    int st;

    if (j == NULL || boot == NULL || ops == NULL || vm == NULL || vm->mapper == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (j->attempted)
        return AGXW_G17_JOB_ERR_STATE;
    if (!boot->running || boot->faulted || boot->g15 == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    if (vm->context < 5u || vm->context > 62u)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (boot->job_contexts != 0u)
    {
        j->trace.failed_stage = (uint32_t)AGXW_G17_JOB_STAGE_JOB_GRAPH;
        j->trace.status = AGXW_G17_JOB_ERR_BUSY;
        j->trace.detail = AGXW_G17_JOB_GRAPH_OWNED | (boot->job_contexts >> 5);
        return AGXW_G17_JOB_ERR_BUSY;
    }

    memset(j, 0, sizeof(*j));
    j->attempted = 1u;
    j->boot = boot;
    j->ops = *ops;
    j->gfx_data = gfx_data_view;
    j->vm = vm->mapper;
    j->external_vm = 1u;
    j->context = vm->context;
    j->vm_ttb[0] = vm->ttb0;
    j->vm_ttb[1] = vm->ttb1;
    j->trace.magic = AGXW_G17_JOB_TRACE_MAGIC;
    j->trace.version = AGXW_G17_JOB_TRACE_VERSION;
    j->trace.size = (uint32_t)sizeof(j->trace);
    j->trace.context_id = vm->context;
    j->trace.ttbat[0] = vm->ttb0;
    j->trace.ttbat[1] = vm->ttb1;
    j->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_ADMIT;

    /* Validate first command BEFORE allocating anything so refusals leave zero trace. */
    struct agxw_g17_render_command first_render;
    struct g15_stage_rt first_render_rt[2];
    struct g15_stage_prefixes first_render_stage;
    struct agxw_g17_compute_command first_compute;
    struct g15_stage_rt first_compute_rt;
    memset(&first_render, 0, sizeof(first_render));
    memset(&first_render_stage, 0, sizeof(first_render_stage));
    memset(&first_compute, 0, sizeof(first_compute));
    first_render_rt[0] = g15_stage_rt_none();
    first_render_rt[1] = g15_stage_rt_none();
    first_compute_rt = g15_stage_rt_none();
    if (is_compute)
    {
        st = validate_compute_cmd(j, j->vm, first, first_bytes, &first_compute,
                                  &first_compute_rt, &j->refusal);
        if (st != 0)
            return st;
    }
    else
    {
        st = validate_render_cmd(j, j->vm, first, first_bytes, &first_render,
                                 first_render_rt, &first_render_stage, &j->refusal);
        if (st != 0)
            return st;
    }

    /* Check TTBAT[context] names vm->ttb0/ttb1. */
    if (agxw_g17_boot_read_context(boot, vm->context, ttbat_cur) != 0 ||
        ttbat_cur[0] != vm->ttb0 || ttbat_cur[1] != vm->ttb1)
        return AGXW_G17_JOB_ERR_STATE;

    /* Allocate G15C CPU-only job state struct from cached host RAM (aligned up to 16 KiB). */
    uint64_t state_bytes = align64(sizeof(*gs), PAGE_SIZE);
    st = alloc_mem(j, AGXW_G17_JOB_MEM_HOST, state_bytes, &state_mem);
    if (st != 0)
        return st;
    gs = (struct agxw_g15_job_state *)(void *)state_mem.cpu;
    memset(gs, 0, sizeof(*gs));
    gs->self_mem = state_mem;
    gs->binding_generation = 1u;
    gs->r_uma_pool_chunks = g15_r_uma_pool_chunks(boot);
    gs->cp_uma_pool_chunks = g15_cp_uma_pool_chunks(boot);
    gs->tpc_chunks = g15_tpc_chunks(boot);
    gs->has_ct = g15_has_ct(boot);
    gs->last_render_rt[0] = g15_stage_rt_none();
    gs->last_render_rt[1] = g15_stage_rt_none();
    gs->last_compute_rt = g15_stage_rt_none();
    if (is_compute)
    {
        gs->last_compute = first_compute;
        gs->last_compute_rt = first_compute_rt;
    }
    else
    {
        gs->last_render = first_render;
        gs->last_render_rt[0] = first_render_rt[0];
        gs->last_render_rt[1] = first_render_rt[1];
        gs->last_render_stage = first_render_stage;
        gs->has_cached_render = 1u;
    }
    j->g15 = gs;

    /* 1. Allocate context-0 queue graph objects. */
    j->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_JOB_GRAPH;
    if ((st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW_CACHED, 0, &gs->sched_ctx)) != 0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW_CACHED, 0, &gs->render_notifier)) != 0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW, 0, &gs->render_threshold)) != 0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW, 0, &gs->compute_notifier)) != 0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW, 0, &gs->compute_threshold)) != 0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_SHARED, 0, &gs->legacy_empty)) != 0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW_CACHED, 0, &gs->reg_barrier)) != 0)
        return st;

    struct g15_queue *queues[3] = {&gs->q_ta, &gs->q_fs, &gs->q_cp};
    for (uint32_t q = 0; q < 3u; q++)
    {
        if ((st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW_CACHED, 0, &queues[q]->qinfo)) != 0 ||
            (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW, 0, &queues[q]->qstate)) != 0 ||
            (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW, 0, &queues[q]->ring)) != 0 ||
            (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW_CACHED, 0, &queues[q]->job_list)) !=
                0 ||
            (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_SHARED, 0, &queues[q]->user_stamp)) !=
                0 ||
            (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_SHARED, 0, &queues[q]->fw_stamp)) != 0)
            return st;
    }

    /* Initialize sched_ctx, notifiers, thresholds, QueueInfos. */
    {
        uint8_t *sc = gs->sched_ctx.mem.cpu;
        sc[0x00u] = 0xffu;
        sc[0x01u] = 0xffu;
        sc[0x05u] = 1u;
        sc[0x26u] = 2u;
        sc[0x33u] = 0xffu;
    }
    init_notifier_page(gs->render_notifier.mem.cpu, gs->render_threshold.va, vm->context, 0);
    init_notifier_page(gs->compute_notifier.mem.cpu, gs->compute_threshold.va, vm->context, 1);
    put64(gs->render_threshold.mem.cpu, 0u, 2u);
    put64(gs->render_threshold.mem.cpu, 8u, 2u);
    put64(gs->compute_threshold.mem.cpu, 0u, 1u);
    enum agxw_g15_work_abi open_abi = g15_bs_work_abi((const struct agxw_g15_boot_state *)boot->g15);
    init_queue_26b123(&gs->q_ta, gs->sched_ctx.va, 0u, open_abi);
    init_queue_26b123(&gs->q_fs, gs->sched_ctx.va, 0u, open_abi);
    init_queue_26b123(&gs->q_cp, gs->sched_ctx.va, 0u, open_abi);

    /* 2. Allocate & map shared 64 MiB PB heap (16 x 4 MiB) + single PB manager (id=0). */
    j->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_PARAMETER_BUFFER;
    for (uint32_t i = 0; i < G15_PB_HEAP_CHUNKS; i++)
    {
        st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_PARAMETER, VA_PB_HEAP(i), CHUNK_4M,
                            (i + 1u == G15_PB_HEAP_CHUNKS) ? 1u : 0u, &gs->pb_heap[i]);
        if (st != 0)
            return st;
    }
    if ((st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_PARAMETER, VA_PB_PAGES,
                             G15_PB_PAGE_LIST_SIZE, 1u, &gs->pb_pages)) != 0 ||
        (st = map_obj_fw_alias(j, &gs->pb_pages, 1u, AGXW_G15_PROT_FW, &gs->pb_pages_fw)) != 0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW, 0, &gs->pb_records)) != 0 ||
        (st = alloc_kobj(j, G15_PB_BLOCK_LIST_SIZE, AGXW_G15_PROT_FW, 0, &gs->pb_blocks)) != 0)
        return st;
    init_pb_shared(gs, gs->pb_heap[0].va, open_abi);

    /* 3. Allocate & map shared compute UMA pool + depth-12 compute work slots. */
    j->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_STORAGE;
    for (uint32_t i = 0; i < gs->cp_uma_pool_chunks; i++)
    {
        st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_COMPUTE, VA_CPOOL(i), CHUNK_4M,
                            (i + 1u == gs->cp_uma_pool_chunks) ? 1u : 0u, &gs->cp_pool[i]);
        if (st != 0)
            return st;
    }
    if ((st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_COMPUTE, VA_CSTATE,
                             G15_CP_UMA_STATE_BYTES, 1u, &gs->cp_state)) != 0 ||
        (st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_COMPUTE, VA_CLIST, 0x4000u, 1u,
                             &gs->cp_list)) != 0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW, 0, &gs->cp_descriptor)) != 0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_SHARED, 0, &gs->cp_counter)) != 0)
        return st;
    init_uma_pool(gs->cp_state.memory.cpu, G15_CP_UMA_STATE_BYTES, gs->cp_list.memory.cpu,
                  gs->cp_pool[0].va, gs->cp_uma_pool_chunks);
    encode_uma_manager(gs->cp_descriptor.mem.cpu, gs->cp_descriptor.va, 1u, gs->cp_state.va,
                       G15_CP_UMA_STATE_BYTES, gs->cp_uma_pool_chunks, gs->cp_list.va,
                       gs->cp_counter.va, 1u);

    for (uint32_t k = 0; k < G15_CP_UNITS; k++)
    {
        struct g15_compute_unit *cu = &gs->compute[k];
        if ((st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_COMPUTE, VA_CPREEMPT(k), 0x10000u, 1u,
                                 &cu->preempt)) != 0 ||
            (st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_COMPUTE, VA_CAUX(k), 0x4000u, 1u,
                                 &cu->aux)) != 0 ||
            (st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_COMPUTE, VA_CCTX(k), 0x80000u, 1u,
                                 &cu->ctx_store)) != 0)
            return st;
        if ((st = map_obj_fw_alias(j, &cu->aux, 1u, AGXW_G15_PROT_SHARED, &cu->aux_fw)) != 0)
            return st;
        if ((st = alloc_work_obj(j, gs, VA_CP_WORK(k), &cu->work_user, &cu->work)) != 0 ||
            (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_SHARED, 0, &cu->its)) != 0 ||
            (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW_CACHED, 0, &cu->prev_barrier)) != 0)
            return st;
        memset(cu->preempt.memory.cpu, 0xcc, 0x10000u);
        cu->scrubbed = 1u;
    }

    /* 4. Allocate & map shared render UMA pool (slot 33) + depth-16 render pass slots. */
    j->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_TARGET;
    for (uint32_t i = 0; i < gs->r_uma_pool_chunks; i++)
    {
        st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_USC, VA_RPOOL(i), CHUNK_4M,
                            (i + 1u == gs->r_uma_pool_chunks) ? 1u : 0u, &gs->r_pool[i]);
        if (st != 0)
            return st;
    }
    if ((st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_USC, VA_RSTATE, G15_R_UMA_STATE_BYTES, 1u,
                             &gs->r_state)) != 0 ||
        (st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_USC, VA_RLIST, 0x4000u, 1u, &gs->r_list)) !=
            0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW, 0, &gs->r_descriptor)) != 0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW, 0, &gs->r_submitted_obj)) != 0)
        return st;
    init_uma_pool(gs->r_state.memory.cpu, G15_R_UMA_STATE_BYTES, gs->r_list.memory.cpu,
                  gs->r_pool[0].va, gs->r_uma_pool_chunks);
    encode_uma_manager(gs->r_descriptor.mem.cpu, gs->r_descriptor.va, 33u, gs->r_state.va,
                       G15_R_UMA_STATE_BYTES, gs->r_uma_pool_chunks, gs->r_list.va,
                       gs->r_submitted_obj.va, 0u);

    uint64_t r_aux_fw = 0u, r_scratch_fw = 0u, r_ta_work_fw = 0u, r_fs_work_fw = 0u;
    if ((st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_USC, VA_RAUX_BASE,
                             (uint64_t)G15_UNITS * PAGE_SIZE, 1u, &gs->r_aux_slab)) != 0 ||
        (st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_PARAMETER, VA_SCENE_LIST_BASE,
                             (uint64_t)G15_UNITS * PAGE_SIZE, 1u, &gs->r_scene_list_slab)) != 0 ||
        (st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_TARGET, VA_PASS_AUX_BASE,
                             (uint64_t)G15_UNITS * UINT64_C(0x20000), 1u, &gs->r_pass_aux_slab)) !=
            0 ||
        (st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_TARGET, VA_PRE_META_BASE,
                             (uint64_t)G15_UNITS * VA_PRE_META_STRIDE, 1u,
                             &gs->r_pre_meta_slab)) != 0 ||
        (st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_TARGET, VA_SCENE_USER_BASE,
                             (uint64_t)G15_UNITS * UINT64_C(0x10000), 1u,
                             &gs->r_scene_user_slab)) != 0 ||
        (st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_KERNEL, VA_TA_WORK_BASE,
                             (uint64_t)G15_UNITS * PAGE_SIZE, 1u, &gs->r_ta_work_slab)) != 0 ||
        (st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_KERNEL, VA_FS_WORK_BASE,
                             (uint64_t)G15_UNITS * PAGE_SIZE, 1u, &gs->r_fs_work_slab)) != 0)
        return st;
    if ((st = map_obj_fw_alias(j, &gs->r_aux_slab, 1u, AGXW_G15_PROT_SHARED, &r_aux_fw)) != 0 ||
        (st = map_obj_fw_alias(j, &gs->r_scene_user_slab, 1u, AGXW_G15_PROT_SHARED,
                               &r_scratch_fw)) != 0 ||
        (st = map_obj_fw_alias(j, &gs->r_ta_work_slab, 1u, AGXW_G15_PROT_SHARED_CACHED,
                               &r_ta_work_fw)) != 0 ||
        (st = map_obj_fw_alias(j, &gs->r_fs_work_slab, 1u, AGXW_G15_PROT_SHARED_CACHED,
                               &r_fs_work_fw)) != 0)
        return st;
    if (agxw_g15_boot_map_lower(j->boot, gs->r_ta_work_slab.va, gs->r_ta_work_slab.memory.physical,
                                G15_UNITS) != 0 ||
        agxw_g15_boot_map_lower(j->boot, gs->r_fs_work_slab.va, gs->r_fs_work_slab.memory.physical,
                                G15_UNITS) != 0)
        return AGXW_G17_JOB_ERR_MAPPING;
    j->trace.kernel_mappings += 2u;
    if ((st = alloc_kobj(j, (uint64_t)G15_UNITS * UINT64_C(0x1000), AGXW_G15_PROT_FW_CACHED, 0,
                         &gs->r_seqs)) != 0 ||
        (st = alloc_kobj(j, (uint64_t)G15_UNITS * SCENE_SIZE, AGXW_G15_PROT_FW_CACHED, 0,
                         &gs->r_scenes)) != 0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_SHARED, 0, &gs->r_its)) != 0 ||
        (st = alloc_kobj(j, PAGE_SIZE, AGXW_G15_PROT_FW_CACHED, 0, &gs->r_barriers)) != 0)
        return st;

    for (uint32_t k = 0; k < G15_UNITS; k++)
    {
        struct g15_render_unit *ru = &gs->render[k];
        uint64_t pre_off = (uint64_t)k * VA_PRE_META_STRIDE;

        slice_user_obj(&gs->r_aux_slab, (uint64_t)k * PAGE_SIZE, PAGE_SIZE, &ru->aux);
        slice_user_obj(&gs->r_scene_list_slab, (uint64_t)k * PAGE_SIZE, PAGE_SIZE, &ru->scene_list);
        ru->aux_fw = r_aux_fw + (uint64_t)k * PAGE_SIZE;

        /* Pass slot */
        for (uint32_t i = 0; i < gs->tpc_chunks; i++)
        {
            st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_TARGET, VA_TPC(k, i), CHUNK_4M,
                                (i + 1u == gs->tpc_chunks) ? 1u : 0u, &ru->tpc[i]);
            if (st != 0)
                return st;
        }
        for (uint32_t i = 0; i < G15_TILEMAP_CHUNKS; i++)
        {
            st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_TARGET, VA_TILEMAP(k, i), CHUNK_4M,
                                (i + 1u == G15_TILEMAP_CHUNKS) ? 1u : 0u, &ru->tilemap[i]);
            if (st != 0)
                return st;
        }
        if (gs->has_ct != 0u)
        {
            for (uint32_t i = 0; i < G15_CT_CHUNKS; i++)
            {
                st = alloc_user_obj(j, gs, AGXW_G17_JOB_MEM_TARGET, VA_CT(k, i), CHUNK_4M,
                                    (i + 1u == G15_CT_CHUNKS) ? 1u : 0u, &ru->ct[i]);
                if (st != 0)
                    return st;
            }
        }

        slice_user_obj(&gs->r_pass_aux_slab, (uint64_t)k * UINT64_C(0x20000), UINT64_C(0x20000),
                       &ru->pass_aux);
        slice_user_obj(&gs->r_pre_meta_slab, pre_off + UINT64_C(0x0000), PAGE_SIZE, &ru->pre[0]);
        slice_user_obj(&gs->r_pre_meta_slab, pre_off + UINT64_C(0x4000), PAGE_SIZE, &ru->pre[1]);
        slice_user_obj(&gs->r_pre_meta_slab, pre_off + UINT64_C(0x8000), PAGE_SIZE, &ru->pre[2]);
        slice_user_obj(&gs->r_pre_meta_slab, pre_off + UINT64_C(0xc000), PAGE_SIZE, &ru->heap_meta);
        slice_user_obj(&gs->r_scene_user_slab, (uint64_t)k * UINT64_C(0x10000), UINT64_C(0x10000),
                       &ru->scene_user);

        if ((st = map_obj_fw_alias(j, ru->tpc, gs->tpc_chunks, AGXW_G15_PROT_SHARED,
                                   &ru->tpc_fw)) != 0)
            return st;
        ru->scratch_fw = r_scratch_fw + (uint64_t)k * UINT64_C(0x10000);

        slice_user_obj(&gs->r_ta_work_slab, (uint64_t)k * PAGE_SIZE, PAGE_SIZE, &ru->ta_work_user);
        ru->ta_work.mem = ru->ta_work_user.memory;
        ru->ta_work.va = r_ta_work_fw + (uint64_t)k * PAGE_SIZE;
        ru->ta_work.lower_va = ru->ta_work_user.va;

        slice_user_obj(&gs->r_fs_work_slab, (uint64_t)k * PAGE_SIZE, PAGE_SIZE, &ru->fs_work_user);
        ru->fs_work.mem = ru->fs_work_user.memory;
        ru->fs_work.va = r_fs_work_fw + (uint64_t)k * PAGE_SIZE;
        ru->fs_work.lower_va = ru->fs_work_user.va;

        slice_kobj(&gs->r_seqs, (uint64_t)k * UINT64_C(0x1000), UINT64_C(0x800), &ru->ta_seq);
        slice_kobj(&gs->r_seqs, (uint64_t)k * UINT64_C(0x1000) + UINT64_C(0x800), UINT64_C(0x800),
                   &ru->fs_seq);
        slice_kobj(&gs->r_scenes, (uint64_t)k * SCENE_SIZE, SCENE_SIZE, &ru->scene);
        slice_kobj(&gs->r_its, (uint64_t)k * UINT64_C(0x100), UINT64_C(0x100), &ru->its);
        slice_kobj(&gs->r_barriers, (uint64_t)k * UINT64_C(0x400) + UINT64_C(0x000),
                   UINT64_C(0x100), &ru->own_barrier);
        slice_kobj(&gs->r_barriers, (uint64_t)k * UINT64_C(0x400) + UINT64_C(0x100),
                   UINT64_C(0x100), &ru->prev_barrier);
        slice_kobj(&gs->r_barriers, (uint64_t)k * UINT64_C(0x400) + UINT64_C(0x200),
                   UINT64_C(0x100), &ru->fs_prev_barrier);
        slice_kobj(&gs->r_barriers, (uint64_t)k * UINT64_C(0x400) + UINT64_C(0x300),
                   UINT64_C(0x100), &ru->fs_cp_barrier);
        ru->clean = 1u;
    }

    /* 5. Flush UAT TLB and publish job ownership before registering sched_ctx. */
    mem_barrier(boot);
    agxw_g17_boot_invalidate(boot);

    j->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_INSTALL;
    j->published = 1u;
    j->trace.published = 1u;
    boot->job_contexts |= (UINT64_C(1) << vm->context);

    st = register_sched_ctx(j, gs);
    if (st != 0)
    {
        job_fault(j, AGXW_G17_JOB_STAGE_INSTALL_POLL, st, 0x52454743u /* 'REGC' */);
        return st;
    }

    j->common_ready = 1u;
    j->graphics_prepared = 1u;
    j->graphics_ready = 1u;
    j->queues_installed = 1u;
    j->compute_owner = 1u;
    j->compute_installed = 1u;
    j->succeeded = 1u;
    j->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_DONE;
    return 0;
}

/* ---- Exported G15C job API --------------------------------------------------------- */

int agxw_g15_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                      const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                      const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes)
{
    return open_common(job, boot, ops, gfx_data_view, vm, first, first_bytes, 0);
}

int agxw_g15_job_open_compute(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                              const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                              const struct agxw_g17_job_vm *vm, const void *first,
                              size_t first_bytes)
{
    return open_common(job, boot, ops, gfx_data_view, vm, first, first_bytes, 1);
}

static void g15_sync_job_head(struct agxw_g17_job *job, struct agxw_g15_job_state *gs,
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
        const struct g15_inflight_compute *next = &gs->cp_inflight[gs->cp_inflight_head];
        gs->inflight_is_compute = 1u;
        gs->inflight_unit = (uint8_t)next->unit;
        gs->inflight_cp_stamp = next->cp_stamp;
        gs->inflight_uma_target = next->uma_target;
        gs->inflight_cp_head = next->cp_head;
        job->inflight_generation = next->generation;
        job->inflight_tag = next->tag;
        job->compute_since = next->since;
        job->inflight_polls = next->polls;
        job->inflight_phase = (uint32_t)AGXW_G17_JOB_PHASE_COMPUTE;
        job->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_POLL;
    }
    else
    {
        const struct g15_inflight_render *next = &gs->inflight[gs->inflight_head];
        gs->inflight_is_compute = 0u;
        gs->inflight_unit = (uint8_t)next->unit;
        job->inflight_generation = next->generation;
        job->inflight_tag = next->tag;
        job->inflight_since = next->since;
        job->inflight_polls = next->polls;
        job->inflight_phase = (uint32_t)AGXW_G17_JOB_PHASE_DRAW;
        job->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_DRAW_POLL;
    }
}

int agxw_g15_job_prepare_graphics(struct agxw_g17_job *job, const void *command, size_t bytes)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted)
        return AGXW_G17_JOB_ERR_STATE;
    if (gs->order_count > 0u)
    {
        if (!agxw_g15_job_can_pipeline(job, command, bytes))
            return AGXW_G17_JOB_ERR_BUSY;
    }
    else if (job->inflight_generation != 0u)
    {
        return AGXW_G17_JOB_ERR_BUSY;
    }
    if (command == NULL)
        return gs->has_cached_render ? 0 : AGXW_G17_JOB_ERR_STATE;
    return validate_render_cmd(job, job->vm, command, bytes, NULL, NULL, NULL, &job->refusal);
}

int agxw_g15_job_check_command(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                               int compare,
                               int (*vm_covers)(void *context, uint64_t va, uint64_t size,
                                                int write),
                               void *vm_context, struct agxw_g17_job_refusal *refusal)
{
    (void)compare;
    if (job == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    int (*prev_fn)(void *, uint64_t, uint64_t, int) = job->vm_covers;
    void *prev_ctx = job->vm_covers_context;
    job->vm_covers = vm_covers;
    job->vm_covers_context = vm_context;
    int st = validate_render_cmd(job, job->vm, command, command_bytes, NULL, NULL, NULL, refusal);
    job->vm_covers = prev_fn;
    job->vm_covers_context = prev_ctx;
    return st;
}

int agxw_g15_job_check_compute_vm(struct agxw_g17_job *job,
                                  struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                  size_t bytes)
{
    if (job == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted || mapper == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    return validate_compute_cmd(job, mapper, payload, bytes, NULL, NULL, &job->refusal);
}

int agxw_g15_job_check_render_vm(struct agxw_g17_job *job,
                                 struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                 size_t bytes)
{
    if (job == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted || mapper == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    return validate_render_cmd(job, mapper, payload, bytes, NULL, NULL, NULL, &job->refusal);
}

int agxw_g15_job_check_compute(struct agxw_g17_job *job, const void *payload, size_t bytes)
{
    if (job == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    return agxw_g15_job_check_compute_vm(job, job->vm, payload, bytes);
}

static uint32_t g15_render_pipeline_limit(const struct agxw_g17_job *job)
{
    uint32_t d = (job != NULL) ? job->ops.max_inflight : 0u;
    if (d == 0u || d > G15_UNITS)
        return G15_UNITS;
    return d;
}

static int render_unit_in_flight(const struct agxw_g15_job_state *gs, uint32_t unit)
{
    for (uint32_t i = 0; i < gs->inflight_count; i++)
    {
        uint32_t idx = (gs->inflight_head + i) % G15_UNITS;
        if (gs->inflight[idx].unit == unit)
            return 1;
    }
    return 0;
}

static int compute_unit_in_flight(const struct agxw_g15_job_state *gs, uint32_t unit)
{
    for (uint32_t i = 0; i < gs->cp_inflight_count; i++)
    {
        uint32_t idx = (gs->cp_inflight_head + i) % G15_CP_UNITS;
        if (gs->cp_inflight[idx].unit == unit)
            return 1;
    }
    return 0;
}

/* Prefer an idle unit already owned by vm_ttb0 (same-VM fast scrub), then an
 * already-clean unit, falling back to any idle unit (which gets full cross-VM
 * security scrubbing before use). Avoids constant 28 MiB WC zeroes during
 * DWM <-> App alternation without relaxing cross-VM isolation. */
static int g15_pick_render_unit(const struct agxw_g15_job_state *gs, uint64_t vm_ttb0,
                                uint32_t *out_unit)
{
    uint32_t start = gs->next_render_unit % G15_UNITS;
    uint32_t clean_pick = G15_UNITS;
    uint32_t any_pick = G15_UNITS;

    for (uint32_t off = 0u; off < G15_UNITS; off++)
    {
        uint32_t u = (start + off) % G15_UNITS;
        const struct g15_render_unit *ru = &gs->render[u];
        if (render_unit_in_flight(gs, u))
            continue;
        if (vm_ttb0 != 0u && ru->last_ttb0 == vm_ttb0)
        {
            *out_unit = u;
            return 1;
        }
        if (clean_pick == G15_UNITS && ru->clean != 0u)
            clean_pick = u;
        if (any_pick == G15_UNITS)
            any_pick = u;
    }
    if (clean_pick < G15_UNITS)
    {
        *out_unit = clean_pick;
        return 1;
    }
    if (any_pick < G15_UNITS)
    {
        *out_unit = any_pick;
        return 1;
    }
    return 0;
}

static int g15_pick_compute_unit(const struct agxw_g15_job_state *gs, uint64_t vm_ttb0,
                                 uint32_t *out_unit)
{
    uint32_t start = gs->next_compute_unit % G15_CP_UNITS;
    uint32_t unused_pick = G15_CP_UNITS;
    uint32_t any_pick = G15_CP_UNITS;

    for (uint32_t off = 0u; off < G15_CP_UNITS; off++)
    {
        uint32_t u = (start + off) % G15_CP_UNITS;
        const struct g15_compute_unit *cu = &gs->compute[u];
        if (compute_unit_in_flight(gs, u))
            continue;
        if (vm_ttb0 != 0u && cu->scrubbed != 0u && cu->last_ttb0 == vm_ttb0)
        {
            *out_unit = u;
            return 1;
        }
        if (unused_pick == G15_CP_UNITS && cu->last_ttb0 == 0u)
            unused_pick = u;
        if (any_pick == G15_CP_UNITS)
            any_pick = u;
    }
    if (unused_pick < G15_CP_UNITS)
    {
        *out_unit = unused_pick;
        return 1;
    }
    if (any_pick < G15_CP_UNITS)
    {
        *out_unit = any_pick;
        return 1;
    }
    return 0;
}

int agxw_g15_job_submit(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                        uint64_t tag, const struct agxw_g17_job_expect *expect)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    struct agxw_g17_render_command cmd;
    struct g15_stage_rt rt[2];
    struct g15_stage_prefixes stage_pref;
    struct g15_geometry geo;
    uint64_t ttbat_cur[2] = {0, 0};
    int pipelined;
    int st;

    memset(&stage_pref, 0, sizeof(stage_pref));

    (void)expect;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted)
    {
        if (gs != NULL)
        {
            gs->have_explicit_barriers = 0u;
            gs->force_cross_slot_barrier = 0u;
        }
        return AGXW_G17_JOB_ERR_STATE;
    }
    int explicit_bar = (int)gs->have_explicit_barriers;
    int force_cross_slot = (int)gs->force_cross_slot_barrier;
    uint16_t vdm_bar = gs->pending_vdm_barrier;
    uint16_t cdm_bar = gs->pending_cdm_barrier;
    gs->have_explicit_barriers = 0u;
    gs->force_cross_slot_barrier = 0u;
    pipelined = (gs->order_count > 0u);
    if (pipelined)
    {
        if (job->generation == 0u || gs->pb_exposed == 0u ||
            gs->prev_render_was_initbm != 0u ||
            gs->order_count >= G15_TOTAL_INFLIGHT ||
            gs->inflight_count >= g15_render_pipeline_limit(job) ||
            gs->inflight_rt_render != 0u ||
            render_payload_is_rt(command, command_bytes))
            return AGXW_G17_JOB_ERR_BUSY;
    }
    else
    {
        if (job->inflight_generation != 0u)
            return AGXW_G17_JOB_ERR_BUSY;
        if (!agxw_g15_job_retirement_proven(job))
            return AGXW_G17_JOB_ERR_BUSY;
    }
    if (agxw_g17_boot_read_context(job->boot, job->context, ttbat_cur) != 0 ||
        ttbat_cur[0] != job->vm_ttb[0] || ttbat_cur[1] != job->vm_ttb[1])
        return AGXW_G17_JOB_ERR_STATE;

    if (command == NULL)
    {
        if (job->needs_command || !gs->has_cached_render)
            return AGXW_G17_JOB_ERR_STATE;
        cmd = gs->last_render;
        rt[0] = gs->last_render_rt[0];
        rt[1] = gs->last_render_rt[1];
        stage_pref = gs->last_render_stage;
    }
    else
    {
        st = validate_render_cmd(job, job->vm, command, command_bytes, &cmd, rt, &stage_pref,
                                 &job->refusal);
        if (st != 0)
            return st;
        gs->last_render = cmd;
        gs->last_render_rt[0] = rt[0];
        gs->last_render_rt[1] = rt[1];
        gs->last_render_stage = stage_pref;
        gs->has_cached_render = 1u;
    }

    uint32_t k = 0u;
    if (!g15_pick_render_unit(gs, job->vm_ttb[0], &k))
        return AGXW_G17_JOB_ERR_BUSY;
    struct g15_render_unit *ru = &gs->render[k];
    struct agxw_g15_boot_state *bs = (struct agxw_g15_boot_state *)job->boot->g15;

    /* When no render is currently in flight, verify the shared render UMA retired every prior pass. */
    if (gs->inflight_count == 0u && gs->r_uma_exposed)
    {
        uint64_t comp = get64_unaligned_v(gs->r_descriptor.mem.cpu, UMA_COMPLETED_OFF);
        if (comp != gs->r_uma_submitted)
            return AGXW_G17_JOB_ERR_BUSY;
    }

    uint32_t next_draw = gs->draw_ordinal + 1u;
    if (next_draw >= 0x00ffff00u)
        return AGXW_G17_JOB_ERR_BUSY;
    uint32_t target = stamp_of(next_draw);
    uint64_t next_uma = gs->r_uma_submitted + 2u;
    uint64_t stage = next_uma;
    uint32_t uuid = next_draw + 1u;
    int do_initbm = (gs->pb_exposed == 0u);

    if (!ru->clean)
    {
        if (ru->last_ttb0 != job->vm_ttb[0])
            scrub_render_pass(ru, gs->tpc_chunks);
        else
            scrub_render_pass_fast(ru, gs->tpc_chunks, gs->scrub_mode);
    }
    ru->last_ttb0 = job->vm_ttb[0];
    const struct agxw_g15_chip_spec *chip = g15_job_chip(job);
    enum agxw_g15_work_abi sub_abi = g15_bs_work_abi(bs);
    uint32_t clusters = (chip != NULL && chip->num_clusters != 0u) ? chip->num_clusters : 4u;
    compute_geometry(chip, &cmd, ru->heap_meta.va, &geo);
    struct g15_cluster_layout cl;
    compute_cluster_layout(&cmd, &geo, ru->ct[0].va, clusters,
                           (sub_abi == AGXW_G15_WORK_ABI_T6031 && gs->has_ct != 0u)
                               ? gs->cluster_ta_mode
                               : 0u,
                           &cl);
    if (geo.tpc_bytes > ru->tpc_dirty)
        ru->tpc_dirty = geo.tpc_bytes;
    ru->tilemap_dirty = geo.tilemap_bytes;
    if (cl.enabled)
    {
        if (cl.bytes > ru->ct_dirty)
            ru->ct_dirty = cl.bytes;
        ru->ct_meta_off = cl.meta_off;
        ru->ct_last_bytes = cl.bytes;
    }
    else if (gs->scrub_mode == 0u)
    {
        ru->ct_dirty = 0u;
        ru->ct_meta_off = 0u;
        ru->ct_last_bytes = 0u;
    }
    else
    {
        ru->ct_meta_off = 0u;
        ru->ct_last_bytes = 0u;
    }
    ru->was_clustered = cl.enabled ? 1u : 0u;
    ru->clean = 0u;
    memset(ru->its.mem.cpu, 0, 0x40u);

    encode_ta_work(bs, gs, ru, &cmd, &rt[0], &geo, &cl, job->context, target, stage, uuid);
    encode_fs_work(bs, gs, ru, &cmd, &rt[1], &geo, job->context, target, stage - 1u, uuid);
    encode_scene(gs, ru, job->context, target, next_uma, do_initbm);

    memcpy(ru->ta_work.mem.cpu, gs->scratch_ta_work, TA_WORK_SIZE);
    memcpy(ru->ta_seq.mem.cpu, gs->scratch_ta_seq, TA_SEQ_SIZE);
    memcpy(ru->fs_work.mem.cpu, gs->scratch_fs_work, FS_WORK_SIZE);
    memcpy(ru->fs_seq.mem.cpu, gs->scratch_fs_seq, g15_fs_seq_size(sub_abi));
    memcpy(ru->scene.mem.cpu, gs->scratch_scene, SCENE_COPY_BYTES);

    uint32_t ta_start = gs->q_ta.head;
    uint32_t fs_start = gs->q_fs.head;
    uint32_t ta_head = ta_start;
    uint32_t fs_head = fs_start;
    uint32_t ta_ch_start = agxw_g15_boot_channel_producer(job->boot, AGXW_G15_CHANNEL_TA);
    uint32_t fs_ch_start = agxw_g15_boot_channel_producer(job->boot, AGXW_G15_CHANNEL_FS);
    uint32_t fs_want_cp = 0u;
    if (gs->cp_inflight_count == 0u)
    {
        gs->ta_waited_cp_ord = gs->compute_ordinal;
        gs->fs_waited_cp_ord = gs->compute_ordinal;
    }
    if (gs->inflight_count == 0u)
        gs->ta_waited_fs_ord = gs->draw_ordinal;
    int early_tiling = (pipelined && !do_initbm && !gs->prev_render_was_initbm &&
                        !force_cross_slot &&
                        (cmd.flags & G15_RENDER_FRAGMENT_BARRIERS) != 0u &&
                        (explicit_bar || gs->last_submitted_is_compute == 0u));
    if (do_initbm)
    {
        encode_initbm(gs->pb_records.mem.cpu + 0x400u, job->context, 0u, gs->pb_records.va, target);
        put64_v(gs->q_ta.ring.mem.cpu, (size_t)ta_head * 8u, gs->pb_records.va + 0x400u);
        ta_head = (ta_head + 1u) % G15_QUEUE_CAP;
        gs->pb_exposed = 1u;
    }
    if (pipelined && (explicit_bar || force_cross_slot))
    {
        uint32_t whole_cp = force_cross_slot
                                ? gs->compute_ordinal
                                : g15_resolve_barrier_ord(gs, job->vm_ttb[0], 1, cdm_bar,
                                                          cmd.prior_cdm, gs->submit_base_cp_ord,
                                                          gs->submit_cdm_ords, gs->submit_cdm_count,
                                                          gs->compute_ordinal);
        uint32_t whole_fs = force_cross_slot
                                ? gs->draw_ordinal
                                : g15_resolve_barrier_ord(gs, job->vm_ttb[0], 0, vdm_bar,
                                                          cmd.prior_vdm, gs->submit_base_fs_ord,
                                                          gs->submit_vdm_ords, gs->submit_vdm_count,
                                                          gs->draw_ordinal);
        uint32_t want_cp = force_cross_slot
                               ? whole_cp
                               : (stage_pref.valid
                                      ? g15_resolve_barrier_ord(gs, job->vm_ttb[0], 1,
                                                                stage_pref.ta_cdm_barrier,
                                                                stage_pref.ta_prior_cdm,
                                                                gs->submit_base_cp_ord,
                                                                gs->submit_cdm_ords,
                                                                gs->submit_cdm_count,
                                                                gs->compute_ordinal)
                                      : whole_cp);
        uint32_t want_fs = force_cross_slot
                               ? whole_fs
                               : (stage_pref.valid
                                      ? g15_resolve_barrier_ord(gs, job->vm_ttb[0], 0,
                                                                stage_pref.ta_vdm_barrier,
                                                                stage_pref.ta_prior_vdm,
                                                                gs->submit_base_fs_ord,
                                                                gs->submit_vdm_ords,
                                                                gs->submit_vdm_count,
                                                                gs->draw_ordinal)
                                      : (early_tiling ? 0u : whole_fs));
        fs_want_cp = whole_cp;
        if (want_cp > gs->ta_waited_cp_ord && gs->cp_inflight_count > 0u)
        {
            uint32_t cp_wait_stamp = stamp_of(want_cp);
            if (!stamp_reached(get32_v(gs->q_cp.user_stamp.mem.cpu, 0u), cp_wait_stamp,
                               gs->q_cp.target_stamp) ||
                !stamp_reached(get32_v(gs->q_cp.fw_stamp.mem.cpu, 0u), cp_wait_stamp,
                               gs->q_cp.target_stamp))
            {
                /* c2r (g15/engine.rs:1525; q_cp is class 2 -> q_ta class 0):
                 * cross-engine c2ta uses BarrierType::Hold (type=1) via encode_cross_barrier
                 * (AgxwG15BarrierMode selects user_stamp vs fw_stamp). */
                encode_cross_barrier(gs, ru->prev_barrier.mem.cpu, &gs->q_cp, cp_wait_stamp,
                                     AGXW_G15_EVENT_COMPUTE, target, G15_RENDER_WAIT_UUID, 0);
                put64_v(gs->q_ta.ring.mem.cpu, (size_t)ta_head * 8u, ru->prev_barrier.va);
                ta_head = (ta_head + 1u) % G15_QUEUE_CAP;
            }
            gs->ta_waited_cp_ord = want_cp;
            if (want_cp > gs->fs_waited_cp_ord)
                gs->fs_waited_cp_ord = want_cp;
        }
        if (want_fs > gs->ta_waited_fs_ord && gs->inflight_count > 0u)
        {
            uint32_t fs_wait_stamp = stamp_of(want_fs);
            if (!stamp_reached(get32_v(gs->q_fs.fw_stamp.mem.cpu, 0u), fs_wait_stamp,
                               gs->q_fs.target_stamp))
            {
                encode_barrier(ru->fs_prev_barrier.mem.cpu, gs->q_fs.fw_stamp.va, fs_wait_stamp,
                               AGXW_G15_EVENT_FS, target, G15_RENDER_WAIT_UUID, 0u);
                put64_v(gs->q_ta.ring.mem.cpu, (size_t)ta_head * 8u, ru->fs_prev_barrier.va);
                ta_head = (ta_head + 1u) % G15_QUEUE_CAP;
            }
            gs->ta_waited_fs_ord = want_fs;
        }
    }
    else if (pipelined)
    {
        if (gs->last_submitted_is_compute != 0u)
        {
            /* c2r (g15/engine.rs:1525; q_cp is class 2): hold TA(N) behind Compute(N-1). */
            encode_cross_barrier(gs, ru->prev_barrier.mem.cpu, &gs->q_cp,
                                 gs->q_cp.target_stamp, AGXW_G15_EVENT_COMPUTE, target,
                                 G15_RENDER_WAIT_UUID, 0);
            put64_v(gs->q_ta.ring.mem.cpu, (size_t)ta_head * 8u, ru->prev_barrier.va);
            ta_head = (ta_head + 1u) % G15_QUEUE_CAP;
            gs->ta_waited_cp_ord = gs->compute_ordinal;
            gs->fs_waited_cp_ord = gs->compute_ordinal;
        }
        else if (!early_tiling)
        {
            /* Serialize TA(N+1) behind FS(N) in firmware when TA(N+1) may read
             * FS(N)'s RTV/UAV outputs. When early_tiling is active on this single
             * TA/FS pair without InitBM, TA/FS ring FIFO order already orders
             * TA(N) behind TA(N-1) and FS(N) behind FS(N-1) without self-event
             * barriers (matching g16/engine.rs:302-316 ta/fs_ring_orders_prev). */
            encode_barrier(ru->prev_barrier.mem.cpu, gs->q_fs.fw_stamp.va, gs->q_fs.target_stamp,
                           AGXW_G15_EVENT_FS, target, G15_RENDER_WAIT_UUID, 0u);
            put64_v(gs->q_ta.ring.mem.cpu, (size_t)ta_head * 8u, ru->prev_barrier.va);
            ta_head = (ta_head + 1u) % G15_QUEUE_CAP;
            gs->ta_waited_fs_ord = gs->draw_ordinal;
        }
    }
    put64_v(gs->q_ta.ring.mem.cpu, (size_t)ta_head * 8u, ru->ta_work.va);
    ta_head = (ta_head + 1u) % G15_QUEUE_CAP;

    encode_barrier(ru->own_barrier.mem.cpu, gs->q_ta.fw_stamp.va, target, AGXW_G15_EVENT_TA,
                   target, uuid, 0u);
    put64_v(gs->q_fs.ring.mem.cpu, (size_t)fs_head * 8u, ru->own_barrier.va);
    fs_head = (fs_head + 1u) % G15_QUEUE_CAP;
    if (fs_want_cp > gs->fs_waited_cp_ord && gs->cp_inflight_count > 0u)
    {
        uint32_t cp_wait_stamp = stamp_of(fs_want_cp);
        if (!stamp_reached(get32_v(gs->q_cp.user_stamp.mem.cpu, 0u), cp_wait_stamp,
                           gs->q_cp.target_stamp) ||
            !stamp_reached(get32_v(gs->q_cp.fw_stamp.mem.cpu, 0u), cp_wait_stamp,
                           gs->q_cp.target_stamp))
        {
            /* Stage-prefix c2fs: TA overlapped earlier compute; hold FS behind Compute. */
            encode_cross_barrier(gs, ru->fs_cp_barrier.mem.cpu, &gs->q_cp, cp_wait_stamp,
                                 AGXW_G15_EVENT_COMPUTE, target, uuid, 0);
            put64_v(gs->q_fs.ring.mem.cpu, (size_t)fs_head * 8u, ru->fs_cp_barrier.va);
            fs_head = (fs_head + 1u) % G15_QUEUE_CAP;
        }
        gs->fs_waited_cp_ord = fs_want_cp;
    }
    put64_v(gs->q_fs.ring.mem.cpu, (size_t)fs_head * 8u, ru->fs_work.va);
    fs_head = (fs_head + 1u) % G15_QUEUE_CAP;

    /* Publish shared UMA counter, notifier thresholds, and queue WRITE cursors before doorbells. */
    put64_v(gs->r_submitted_obj.mem.cpu, 0u, next_uma);
    gs->r_uma_submitted = next_uma;
    gs->r_uma_exposed = 1u;
    put64_v(gs->render_threshold.mem.cpu, 0u, (uint64_t)next_draw);
    put64_v(gs->render_threshold.mem.cpu, 8u, (uint64_t)next_draw);
    mem_barrier(job->boot);

    put32_v(gs->q_ta.qstate.mem.cpu, QSTATE_WRITE, ta_head);
    put32_v(gs->q_fs.qstate.mem.cpu, QSTATE_WRITE, fs_head);
    mem_barrier(job->boot);

    /* Match g16/engine.rs: post & ring FS before TA (coalescing doorbells when deferred). */
    if (job->defer_doorbell)
    {
        st = agxw_g15_boot_enqueue_channel(job->boot, AGXW_G15_CHANNEL_FS, gs->q_fs.qinfo.va, 1u,
                                           (uint16_t)fs_head, AGXW_G15_EVENT_FS);
        if (st != 0)
        {
            job_fault(job, AGXW_G17_JOB_STAGE_PUBLISH, AGXW_G17_JOB_ERR_FIRMWARE,
                      (uint64_t)(uint32_t)st);
            return AGXW_G17_JOB_ERR_FIRMWARE;
        }
        job->doorbell_pending |= (uint8_t)(1u << AGXW_G15_CHANNEL_FS);
        st = agxw_g15_boot_enqueue_channel(job->boot, AGXW_G15_CHANNEL_TA, gs->q_ta.qinfo.va, 0u,
                                           (uint16_t)ta_head, AGXW_G15_EVENT_TA);
        if (st != 0)
        {
            job_fault(job, AGXW_G17_JOB_STAGE_PUBLISH, AGXW_G17_JOB_ERR_FIRMWARE,
                      (uint64_t)(uint32_t)st);
            return AGXW_G17_JOB_ERR_FIRMWARE;
        }
        job->doorbell_pending |= (uint8_t)(1u << AGXW_G15_CHANNEL_TA);
    }
    else
    {
        st = agxw_g15_boot_submit_channel(job->boot, AGXW_G15_CHANNEL_FS, gs->q_fs.qinfo.va, 1u,
                                          (uint16_t)fs_head, AGXW_G15_EVENT_FS);
        if (st != 0)
        {
            job_fault(job, AGXW_G17_JOB_STAGE_PUBLISH, AGXW_G17_JOB_ERR_FIRMWARE,
                      (uint64_t)(uint32_t)st);
            return AGXW_G17_JOB_ERR_FIRMWARE;
        }
        job->trace.doorbells++;
        st = agxw_g15_boot_submit_channel(job->boot, AGXW_G15_CHANNEL_TA, gs->q_ta.qinfo.va, 0u,
                                          (uint16_t)ta_head, AGXW_G15_EVENT_TA);
        if (st != 0)
        {
            job_fault(job, AGXW_G17_JOB_STAGE_PUBLISH, AGXW_G17_JOB_ERR_FIRMWARE,
                      (uint64_t)(uint32_t)st);
            return AGXW_G17_JOB_ERR_FIRMWARE;
        }
        job->trace.doorbells++;
    }

    uint64_t now = now_counter(job->boot);
    uint32_t slot_idx = (gs->inflight_head + gs->inflight_count) % G15_UNITS;
    struct g15_inflight_render *slot = &gs->inflight[slot_idx];
    slot->generation = next_draw;
    slot->unit = k;
    slot->ta_stamp = target;
    slot->fs_stamp = target;
    slot->ta_start = ta_start;
    slot->ta_head = ta_head;
    slot->fs_start = fs_start;
    slot->fs_head = fs_head;
    slot->ta_ch_start = ta_ch_start;
    slot->ta_ch_prod = agxw_g15_boot_channel_producer(job->boot, AGXW_G15_CHANNEL_TA);
    slot->fs_ch_start = fs_ch_start;
    slot->fs_ch_prod = agxw_g15_boot_channel_producer(job->boot, AGXW_G15_CHANNEL_FS);
    slot->uma_target = next_uma;
    slot->tag = tag;
    slot->vdm_base = cmd.vdm_base;
    slot->since = now;
    slot->polls = 0u;
    slot->flags = cmd.flags;
    slot->width = cmd.width;
    slot->height = cmd.height;
    slot->utile_width = cmd.utile_width;
    slot->utile_height = cmd.utile_height;
    slot->is_rt = (rt[0].scs.enabled != 0u || rt[1].scs.enabled != 0u ||
                   rt[0].ift.enabled != 0u || rt[1].ift.enabled != 0u)
                      ? 1u
                      : 0u;
    slot->pad = 0u;

    gs->draw_ordinal = next_draw;
    if (gs->submit_vdm_count < 128u)
        gs->submit_vdm_ords[gs->submit_vdm_count++] = next_draw;
    if (gs->cur_ctx_key != 0u)
    {
        int cidx = g15_find_ctx_ord_idx(gs, job->vm_ttb[0], gs->cur_ctx_key, 1);
        if (cidx >= 0)
        {
            gs->ctx_ords[cidx].vdm_submitted++;
            gs->ctx_ords[cidx].vdm_ring[(uint32_t)(gs->ctx_ords[cidx].vdm_submitted & 255u)] =
                next_draw;
        }
    }
    ru->last_gen = next_draw;
    gs->q_ta.head = ta_head;
    gs->q_fs.head = fs_head;
    gs->q_ta.target_stamp = target;
    gs->q_fs.target_stamp = target;
    gs->inflight_count++;
    if (slot->is_rt != 0u)
        gs->inflight_rt_render++;
    gs->next_render_unit = (uint8_t)((k + 1u) % G15_UNITS);
    {
        uint32_t oi = (gs->order_head + gs->order_count) % G15_TOTAL_INFLIGHT;
        gs->order_is_compute[oi] = 0u;
        gs->order_done[oi] = 0u;
        gs->order_gen[oi] = next_draw;
        gs->order_tag[oi] = tag;
        gs->order_count++;
    }
    gs->last_submitted_is_compute = 0u;
    gs->prev_render_was_initbm = (uint8_t)do_initbm;

    job->needs_command = 0u;
    job->submitted_generation = next_draw;
    if (!pipelined)
        g15_sync_job_head(job, gs, (uint32_t)AGXW_G17_JOB_STAGE_DONE);
    else
        job->inflight_count = gs->order_count;
    {
        struct agxw_g17_job_generation *g =
            &job->generations[(next_draw - 1u) % AGXW_G17_JOB_GENERATIONS];
        memset(g, 0, sizeof(*g));
        g->generation = next_draw;
        g->draw_counter = now;
        if (next_draw > job->generation_count)
            job->generation_count =
                next_draw < AGXW_G17_JOB_GENERATIONS ? next_draw : AGXW_G17_JOB_GENERATIONS;
    }
    return 0;
}

int agxw_g15_job_submit_compute(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                uint64_t tag)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    struct agxw_g17_compute_command cmd;
    struct g15_stage_rt rt;
    uint64_t ttbat_cur[2] = {0, 0};
    int st;

    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted)
    {
        if (gs != NULL)
        {
            gs->have_explicit_barriers = 0u;
            gs->force_cross_slot_barrier = 0u;
        }
        return AGXW_G17_JOB_ERR_STATE;
    }
    int explicit_bar = (int)gs->have_explicit_barriers;
    int force_cross_slot = (int)gs->force_cross_slot_barrier;
    uint16_t vdm_bar = gs->pending_vdm_barrier;
    gs->have_explicit_barriers = 0u;
    gs->force_cross_slot_barrier = 0u;
    int pipelined = (gs->order_count > 0u);
    if (pipelined)
    {
        int is_rt = compute_payload_is_rt(payload, bytes);
        /* Match Linux g16/engine.rs:178 scs_compute_conflict: RT/SCS compute only
         * conflicts with non-RT compute on the compute engine (never with same-VM
         * non-RT renders, which use the independent TA/FS + r_pool slot 33 engine). */
        int render_ok = (gs->inflight_rt_render == 0u &&
                         (gs->inflight_count == 0u ||
                          (gs->pb_exposed != 0u && gs->prev_render_was_initbm == 0u &&
                           job->generation > 0u)));
        int rt_ok = is_rt
                        ? (render_ok &&
                           gs->cp_inflight_count < G15_RT_COMPUTE_MAX_PIPELINE &&
                           gs->inflight_rt_compute == gs->cp_inflight_count)
                        : (render_ok && gs->inflight_rt_compute == 0u);
        if (gs->cp_inflight_count >= G15_CP_UNITS || gs->order_count >= G15_TOTAL_INFLIGHT || !rt_ok)
            return AGXW_G17_JOB_ERR_BUSY;
    }
    else
    {
        if (job->inflight_generation != 0u)
            return AGXW_G17_JOB_ERR_BUSY;
        if (!agxw_g15_job_retirement_proven(job))
            return AGXW_G17_JOB_ERR_BUSY;
    }
    if (agxw_g17_boot_read_context(job->boot, job->context, ttbat_cur) != 0 ||
        ttbat_cur[0] != job->vm_ttb[0] || ttbat_cur[1] != job->vm_ttb[1])
        return AGXW_G17_JOB_ERR_STATE;

    st = validate_compute_cmd(job, job->vm, payload, bytes, &cmd, &rt, &job->refusal);
    if (st != 0)
        return st;

    uint32_t k = 0u;
    if (!g15_pick_compute_unit(gs, job->vm_ttb[0], &k))
        return AGXW_G17_JOB_ERR_BUSY;
    struct g15_compute_unit *cu = &gs->compute[k];
    struct agxw_g15_boot_state *bs = (struct agxw_g15_boot_state *)job->boot->g15;

    if (gs->cp_inflight_count == 0u && gs->cp_exposed)
    {
        uint64_t comp = get64_unaligned_v(gs->cp_descriptor.mem.cpu, UMA_COMPLETED_OFF);
        if (comp != gs->cp_submitted)
            return AGXW_G17_JOB_ERR_BUSY;
    }

    uint32_t next_ord = gs->compute_ordinal + 1u;
    if (next_ord >= 0x00ffff00u)
        return AGXW_G17_JOB_ERR_BUSY;
    uint32_t target = stamp_of(next_ord);
    uint64_t next_uma = gs->cp_submitted + 1u;

    /* Full compute unit scrub (including 512 KiB ctx_store) on first use, cross-VM
     * switch, or post-recovery (cu->scrubbed == 0). On G15S, always poison the
     * 64 KiB preempt buffer on reuse and scrub ctx_store when preempt_dirty is set;
     * on G15C/other chips, keep preempt poison gated on preempt_dirty. */
    int is_rt_cmd = (rt.scs.enabled != 0u || rt.ift.enabled != 0u) ? 1 : 0;
    int is_g15s_compute =
        ((bs != NULL && bs->chip != NULL && bs->chip->chip_id == 0x6030u) ||
         (job->boot != NULL && job->boot->config.is_g15c == 2u))
            ? 1
            : 0;
    if (!cu->scrubbed || cu->last_ttb0 != job->vm_ttb[0])
    {
        scrub_compute_unit(cu);
        cu->last_ttb0 = job->vm_ttb[0];
    }
    else
    {
        memset(cu->its.mem.cpu, 0, 16u);
        memset(cu->aux.memory.cpu, 0, 0x4000u);
        if (is_g15s_compute)
        {
            memset(cu->preempt.memory.cpu, 0xcc, 0x10000u);
            if (cu->preempt_dirty != 0u)
            {
                memset(cu->ctx_store.memory.cpu, 0, 0x80000u);
                cu->preempt_dirty = 0u;
            }
        }
        else if (cu->preempt_dirty != 0u)
        {
            memset(cu->preempt.memory.cpu, 0xcc, 0x10000u);
            cu->preempt_dirty = 0u;
        }
    }
    cu->was_rt = (uint8_t)is_rt_cmd;
    if (is_rt_cmd)
        cu->preempt_dirty = 1u;
    encode_compute_work(bs, gs, cu, &cmd, &rt, job->context, next_ord, target,
                        is_g15s_compute);
    memcpy(cu->work.mem.cpu, gs->scratch_cp_work, CP_WORK_COPY_BYTES);

    uint32_t cp_start = gs->q_cp.head;
    uint32_t cp_head = cp_start;
    uint32_t cp_ch_start = agxw_g15_boot_channel_producer(job->boot, AGXW_G15_CHANNEL_COMPUTE);
    if (gs->inflight_count == 0u)
        gs->cp_waited_fs_ord = gs->draw_ordinal;
    if (pipelined && (explicit_bar || force_cross_slot))
    {
        uint32_t want_fs = force_cross_slot
                               ? gs->draw_ordinal
                               : g15_resolve_barrier_ord(gs, job->vm_ttb[0], 0, vdm_bar,
                                                         cmd.prior_vdm, gs->submit_base_fs_ord,
                                                         gs->submit_vdm_ords, gs->submit_vdm_count,
                                                         gs->draw_ordinal);
        if (want_fs > gs->cp_waited_fs_ord && gs->inflight_count > 0u)
        {
            uint32_t fs_wait_stamp = stamp_of(want_fs);
            if (!stamp_reached(get32_v(gs->q_fs.user_stamp.mem.cpu, 0u), fs_wait_stamp,
                               gs->q_fs.target_stamp) ||
                !stamp_reached(get32_v(gs->q_fs.fw_stamp.mem.cpu, 0u), fs_wait_stamp,
                               gs->q_fs.target_stamp))
            {
                encode_cross_barrier(gs, cu->prev_barrier.mem.cpu, &gs->q_fs, fs_wait_stamp,
                                     AGXW_G15_EVENT_FS, target, 0u, force_cross_slot ? 0 : 1);
                put64_v(gs->q_cp.ring.mem.cpu, (size_t)cp_head * 8u, cu->prev_barrier.va);
                cp_head = (cp_head + 1u) % G15_QUEUE_CAP;
            }
            gs->cp_waited_fs_ord = want_fs;
        }
    }
    else if (pipelined && gs->last_submitted_is_compute == 0u)
    {
        /* fs2c (g16/engine.rs:3974): hold Compute(N) behind Render(N-1). */
        encode_cross_barrier(gs, cu->prev_barrier.mem.cpu, &gs->q_fs,
                             gs->q_fs.target_stamp, AGXW_G15_EVENT_FS, target, 0u, 1);
        put64_v(gs->q_cp.ring.mem.cpu, (size_t)cp_head * 8u, cu->prev_barrier.va);
        cp_head = (cp_head + 1u) % G15_QUEUE_CAP;
        gs->cp_waited_fs_ord = gs->draw_ordinal;
    }
    put64_v(gs->q_cp.ring.mem.cpu, (size_t)cp_head * 8u, cu->work.va);
    cp_head = (cp_head + 1u) % G15_QUEUE_CAP;

    put64_v(gs->cp_counter.mem.cpu, 0u, next_uma);
    gs->cp_submitted = next_uma;
    gs->cp_exposed = 1u;
    put64_v(gs->compute_threshold.mem.cpu, 0u, (uint64_t)next_ord);
    mem_barrier(job->boot);

    put32_v(gs->q_cp.qstate.mem.cpu, QSTATE_WRITE, cp_head);
    mem_barrier(job->boot);

    if (job->defer_doorbell)
    {
        st = agxw_g15_boot_enqueue_channel(job->boot, AGXW_G15_CHANNEL_COMPUTE, gs->q_cp.qinfo.va,
                                           2u, (uint16_t)cp_head, AGXW_G15_EVENT_COMPUTE);
        if (st != 0)
        {
            job_fault(job, AGXW_G17_JOB_STAGE_COMPUTE_DISPATCH, AGXW_G17_JOB_ERR_FIRMWARE,
                      (uint64_t)(uint32_t)st);
            return AGXW_G17_JOB_ERR_FIRMWARE;
        }
        job->doorbell_pending |= (uint8_t)(1u << AGXW_G15_CHANNEL_COMPUTE);
    }
    else
    {
        st = agxw_g15_boot_submit_channel(job->boot, AGXW_G15_CHANNEL_COMPUTE, gs->q_cp.qinfo.va,
                                          2u, (uint16_t)cp_head, AGXW_G15_EVENT_COMPUTE);
        if (st != 0)
        {
            job_fault(job, AGXW_G17_JOB_STAGE_COMPUTE_DISPATCH, AGXW_G17_JOB_ERR_FIRMWARE,
                      (uint64_t)(uint32_t)st);
            return AGXW_G17_JOB_ERR_FIRMWARE;
        }
        job->trace.doorbells++;
    }

    uint64_t now = now_counter(job->boot);
    uint32_t slot_idx = (gs->cp_inflight_head + gs->cp_inflight_count) % G15_CP_UNITS;
    struct g15_inflight_compute *slot = &gs->cp_inflight[slot_idx];
    slot->generation = next_ord;
    slot->unit = k;
    slot->cp_stamp = target;
    slot->cp_start = cp_start;
    slot->cp_head = cp_head;
    slot->cp_ch_start = cp_ch_start;
    slot->cp_ch_prod = agxw_g15_boot_channel_producer(job->boot, AGXW_G15_CHANNEL_COMPUTE);
    slot->polls = 0u;
    slot->uma_target = next_uma;
    slot->tag = tag;
    slot->since = now;
    slot->cs_base = cmd.control_stream_base;
    slot->cs_end = cmd.control_stream_end;
    slot->flags = cmd.flags;
    slot->is_rt = (uint8_t)is_rt_cmd;
    slot->scs_enabled = rt.scs.enabled != 0u ? 1u : 0u;
    slot->ift_enabled = rt.ift.enabled != 0u ? 1u : 0u;
    slot->scs_pages = rt.scs.pages;

    cu->last_gen = next_ord;
    gs->last_compute = cmd;
    gs->last_compute_rt = rt;
    gs->compute_ordinal = next_ord;
    if (gs->submit_cdm_count < 128u)
        gs->submit_cdm_ords[gs->submit_cdm_count++] = next_ord;
    if (gs->cur_ctx_key != 0u)
    {
        int cidx = g15_find_ctx_ord_idx(gs, job->vm_ttb[0], gs->cur_ctx_key, 1);
        if (cidx >= 0)
        {
            gs->ctx_ords[cidx].cdm_submitted++;
            gs->ctx_ords[cidx].cdm_ring[(uint32_t)(gs->ctx_ords[cidx].cdm_submitted & 255u)] =
                next_ord;
        }
    }
    gs->q_cp.head = cp_head;
    gs->q_cp.target_stamp = target;
    gs->cp_inflight_count++;
    if (slot->is_rt != 0u)
        gs->inflight_rt_compute++;
    gs->next_compute_unit = (uint8_t)((k + 1u) % G15_CP_UNITS);
    {
        uint32_t oi = (gs->order_head + gs->order_count) % G15_TOTAL_INFLIGHT;
        gs->order_is_compute[oi] = 1u;
        gs->order_done[oi] = 0u;
        gs->order_gen[oi] = next_ord;
        gs->order_tag[oi] = tag;
        gs->order_count++;
    }
    gs->last_submitted_is_compute = 1u;

    job->compute_submitted_generation = next_ord;
    job->compute_submits++;
    if (!pipelined)
        g15_sync_job_head(job, gs, (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_DONE);
    else
        job->inflight_count = gs->order_count;
    return 0;
}

static int render_receipt_complete(struct agxw_g17_job *job, struct agxw_g15_job_state *gs)
{
    if (gs->inflight_count == 0u)
        return 0;
    const struct g15_inflight_render *slot = &gs->inflight[gs->inflight_head];
    uint32_t ta_fw = get32_v(gs->q_ta.fw_stamp.mem.cpu, 0u);
    uint32_t ta_us = get32_v(gs->q_ta.user_stamp.mem.cpu, 0u);
    uint32_t fs_fw = get32_v(gs->q_fs.fw_stamp.mem.cpu, 0u);
    uint32_t fs_us = get32_v(gs->q_fs.user_stamp.mem.cpu, 0u);
    uint32_t ta_rd = get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_READ);
    uint32_t fs_rd = get32_v(gs->q_fs.qstate.mem.cpu, QSTATE_READ);
    uint64_t uma_comp = get64_unaligned_v(gs->r_descriptor.mem.cpu, UMA_COMPLETED_OFF);

    if (!stamp_reached(ta_fw, slot->ta_stamp, gs->q_ta.target_stamp) ||
        !stamp_reached(ta_us, slot->ta_stamp, gs->q_ta.target_stamp) ||
        !stamp_reached(fs_fw, slot->fs_stamp, gs->q_fs.target_stamp) ||
        !stamp_reached(fs_us, slot->fs_stamp, gs->q_fs.target_stamp))
        return 0;

    if (gs->inflight_count > 1u)
    {
        if ((int64_t)(uma_comp - slot->uma_target) < 0)
            return 0;
        return ring_passed(ta_rd, slot->ta_start, slot->ta_head, gs->q_ta.head, G15_QUEUE_CAP) &&
               ring_passed(fs_rd, slot->fs_start, slot->fs_head, gs->q_fs.head, G15_QUEUE_CAP) &&
               agxw_g15_boot_channel_passed(job->boot, AGXW_G15_CHANNEL_TA, slot->ta_ch_start,
                                            slot->ta_ch_prod) &&
               agxw_g15_boot_channel_passed(job->boot, AGXW_G15_CHANNEL_FS, slot->fs_ch_start,
                                            slot->fs_ch_prod);
    }

    uint32_t ta_wr = get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_WRITE);
    uint32_t fs_wr = get32_v(gs->q_fs.qstate.mem.cpu, QSTATE_WRITE);
    return uma_comp == slot->uma_target &&
           ta_rd == slot->ta_head && ta_wr == slot->ta_head &&
           fs_rd == slot->fs_head && fs_wr == slot->fs_head &&
           agxw_g15_boot_channel_idle(job->boot, AGXW_G15_CHANNEL_TA) &&
           agxw_g15_boot_channel_idle(job->boot, AGXW_G15_CHANNEL_FS);
}

static int compute_receipt_complete(struct agxw_g17_job *job, struct agxw_g15_job_state *gs)
{
    if (gs->cp_inflight_count == 0u)
        return 0;
    const struct g15_inflight_compute *slot = &gs->cp_inflight[gs->cp_inflight_head];
    uint32_t cp_fw = get32_v(gs->q_cp.fw_stamp.mem.cpu, 0u);
    uint32_t cp_us = get32_v(gs->q_cp.user_stamp.mem.cpu, 0u);
    uint32_t cp_rd = get32_v(gs->q_cp.qstate.mem.cpu, QSTATE_READ);
    uint64_t uma_comp = get64_unaligned_v(gs->cp_descriptor.mem.cpu, UMA_COMPLETED_OFF);

    if (!stamp_reached(cp_fw, slot->cp_stamp, gs->q_cp.target_stamp) ||
        !stamp_reached(cp_us, slot->cp_stamp, gs->q_cp.target_stamp))
        return 0;

    if (gs->cp_inflight_count > 1u)
    {
        if ((int64_t)(uma_comp - slot->uma_target) < 0)
            return 0;
        return ring_passed(cp_rd, slot->cp_start, slot->cp_head, gs->q_cp.head, G15_QUEUE_CAP) &&
               agxw_g15_boot_channel_passed(job->boot, AGXW_G15_CHANNEL_COMPUTE,
                                            slot->cp_ch_start, slot->cp_ch_prod);
    }

    uint32_t cp_wr = get32_v(gs->q_cp.qstate.mem.cpu, QSTATE_WRITE);
    return uma_comp == slot->uma_target && cp_rd == slot->cp_head && cp_wr == slot->cp_head &&
           agxw_g15_boot_channel_idle(job->boot, AGXW_G15_CHANNEL_COMPUTE);
}

static void g15_retire_ready_engines(struct agxw_g17_job *job, struct agxw_g15_job_state *gs)
{
    while (gs->cp_inflight_count > 0u && compute_receipt_complete(job, gs))
    {
        struct g15_inflight_compute done = gs->cp_inflight[gs->cp_inflight_head];
        struct g15_compute_unit *cu = &gs->compute[done.unit];
        uint32_t ci = done.generation & 63u;
        gs->cp_ts_cache[ci].gen = done.generation;
        if (cu->its.mem.cpu != NULL)
        {
            const uint8_t *its = (const uint8_t *)cu->its.mem.cpu;
            uint64_t t0 = get64_unaligned_v(its, 0u);
            uint64_t t1 = get64_unaligned_v(its, 8u);
            gs->cp_ts_cache[ci].ts[0] = t0;
            gs->cp_ts_cache[ci].ts[1] = t1;
            /* Short non-RT compute kicks without concurrent render preemption
             * (<4 ms @ 24 MHz = 96000 ticks, or <1 ms when render is in-flight)
             * are not time-sliced by AGX firmware; leave preempt_dirty clear so
             * G15C skips the 64 KiB preempt poison and G15S skips the 512 KiB
             * ctx_store scrub on the next reuse. */
            uint64_t preempt_thresh = (gs->inflight_count == 0u) ? 96000u : 24000u;
            if (done.is_rt != 0u || t0 == 0u || t1 <= t0 || (t1 - t0) >= preempt_thresh)
                cu->preempt_dirty = 1u;
        }
        else
        {
            gs->cp_ts_cache[ci].ts[0] = 0u;
            gs->cp_ts_cache[ci].ts[1] = 0u;
            cu->preempt_dirty = 1u;
        }
        job->compute_generation = done.generation;
        job->compute_retired++;
        gs->cp_inflight_head = (gs->cp_inflight_head + 1u) % G15_CP_UNITS;
        gs->cp_inflight_count--;
        if (done.is_rt != 0u && gs->inflight_rt_compute > 0u)
            gs->inflight_rt_compute--;
        for (uint32_t i = 0u; i < gs->order_count; i++)
        {
            uint32_t oi = (gs->order_head + i) % G15_TOTAL_INFLIGHT;
            if (gs->order_is_compute[oi] != 0u && gs->order_done[oi] == 0u)
            {
                gs->order_done[oi] = 1u;
                break;
            }
        }
    }

    while (gs->inflight_count > 0u && render_receipt_complete(job, gs))
    {
        struct g15_inflight_render done = gs->inflight[gs->inflight_head];
        const struct g15_render_unit *ru = &gs->render[done.unit];
        uint32_t ri = done.generation & 63u;
        gs->r_ts_cache[ri].gen = done.generation;
        if (ru->its.mem.cpu != NULL)
        {
            const uint8_t *its = (const uint8_t *)ru->its.mem.cpu;
            gs->r_ts_cache[ri].ts[0] = get64_unaligned_v(its, 0x00u);
            gs->r_ts_cache[ri].ts[1] = get64_unaligned_v(its, 0x08u);
            gs->r_ts_cache[ri].ts[2] = get64_unaligned_v(its, 0x20u);
            gs->r_ts_cache[ri].ts[3] = get64_unaligned_v(its, 0x28u);
        }
        else
        {
            gs->r_ts_cache[ri].ts[0] = 0u;
            gs->r_ts_cache[ri].ts[1] = 0u;
            gs->r_ts_cache[ri].ts[2] = 0u;
            gs->r_ts_cache[ri].ts[3] = 0u;
        }
        struct agxw_g17_job_generation *g =
            &job->generations[(done.generation - 1u) % AGXW_G17_JOB_GENERATIONS];
        g->status = AGXW_G17_JOB_OK;
        g->polls = done.polls;
        g->done_counter = now_counter(job->boot);
        job->generation = done.generation;

        gs->inflight_head = (gs->inflight_head + 1u) % G15_UNITS;
        gs->inflight_count--;
        if (gs->inflight_count == 0u)
        {
            gs->prev_render_was_initbm = 0u;
            gs->post_recovery_resync = 0u;
        }
        if (done.is_rt != 0u && gs->inflight_rt_render > 0u)
            gs->inflight_rt_render--;
        for (uint32_t i = 0u; i < gs->order_count; i++)
        {
            uint32_t oi = (gs->order_head + i) % G15_TOTAL_INFLIGHT;
            if (gs->order_is_compute[oi] == 0u && gs->order_done[oi] == 0u)
            {
                gs->order_done[oi] = 1u;
                break;
            }
        }
    }
}

int agxw_g15_job_flush_doorbell(struct agxw_g17_job *job)
{
    uint8_t pending;
    if (job == NULL)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    job->defer_doorbell = 0u;
    pending = job->doorbell_pending;
    if (pending == 0u)
        return 0;
    job->doorbell_pending = 0u;
    if (job->faulted || job->boot == NULL || !job->boot->running || job->boot->faulted)
        return AGXW_G17_JOB_ERR_STATE;
    /* Ring pending channels in exact G15 order: FS -> TA -> CP. */
    static const uint32_t kOrder[3] = {
        AGXW_G15_CHANNEL_FS, AGXW_G15_CHANNEL_TA, AGXW_G15_CHANNEL_COMPUTE
    };
    for (uint32_t i = 0u; i < 3u; i++)
    {
        uint32_t ch = kOrder[i];
        if ((pending & (uint8_t)(1u << ch)) == 0u)
            continue;
        int st = agxw_g15_boot_ring_doorbell(job->boot, ch);
        if (st != 0)
        {
            job_fault(job,
                      ch == AGXW_G15_CHANNEL_COMPUTE ? AGXW_G17_JOB_STAGE_COMPUTE_DISPATCH
                                                     : AGXW_G17_JOB_STAGE_PUBLISH,
                      AGXW_G17_JOB_ERR_FIRMWARE, (uint64_t)(uint32_t)st);
            return AGXW_G17_JOB_ERR_FIRMWARE;
        }
        job->trace.doorbells++;
    }
    return 0;
}

int agxw_g15_job_service(struct agxw_g17_job *job, uint64_t *tag)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    int st;

    if (job == NULL || gs == NULL || !job->published)
        return AGXW_G17_JOB_SERVICE_IDLE;
    if (job->faulted || job->boot == NULL || job->boot->faulted)
        return AGXW_G17_JOB_ERR_FIRMWARE;
    if (job->doorbell_pending != 0u)
    {
        st = agxw_g15_job_flush_doorbell(job);
        if (st != 0)
            return st;
    }

    /* Hot-path service polls only mailbox + EVENT ring while work is in flight
     * (avoiding 11 uncached WC aux-ring pointer reads x 25 settle iterations),
     * draining STATISTICS/LOG/KTRACE rings when idle or every 16 service calls. */
    if (gs->order_count == 0u || ((gs->aux_poll_ctr++ & 15u) == 0u))
        st = agxw_g15_boot_poll(job->boot);
    else
        st = agxw_g15_boot_poll_events(job->boot);
    if (st != 0 || agxw_g15_boot_halted(job->boot))
    {
        /* Capture fresh job-layer fault diagnostics without wedging the GPU;
         * caller invokes agxw_g15_job_recover() for 26B123 same-boot recovery
         * and falls back to agxw_g15_job_fail_stop() only if recovery fails. */
        agxw_g15_boot_clear_fault_capture(job->boot);
        capture_job_fault_diag(job);
        return AGXW_G17_JOB_ERR_FIRMWARE;
    }

    if (gs->order_count == 0u || job->inflight_generation == 0u)
        return AGXW_G17_JOB_SERVICE_IDLE;

    /* Out-of-order engine retirement: free completed render/compute hardware
     * slots immediately even while an older job on the other engine is still
     * running, while popping order_head in strict FIFO order for WDDM. */
    g15_retire_ready_engines(job, gs);
    if (gs->order_done[gs->order_head] != 0u)
    {
        uint32_t oi = gs->order_head;
        uint8_t was_cp = gs->order_is_compute[oi];
        uint64_t done_tag = gs->order_tag[oi];
        gs->order_done[oi] = 0u;
        gs->order_head = (oi + 1u) % G15_TOTAL_INFLIGHT;
        gs->order_count--;
        g15_sync_job_head(job, gs,
                          was_cp != 0u ? (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_DONE
                                       : (uint32_t)AGXW_G17_JOB_STAGE_DONE);
        if (tag != NULL)
            *tag = done_tag;
        return AGXW_G17_JOB_SERVICE_RETIRED;
    }

    if (gs->order_is_compute[gs->order_head] != 0u)
    {
        if (gs->cp_inflight_count == 0u)
            return AGXW_G17_JOB_SERVICE_IDLE;
        struct g15_inflight_compute *head_cp = &gs->cp_inflight[gs->cp_inflight_head];
        head_cp->polls++;
        job->compute_polls++;
        job->inflight_polls = head_cp->polls;
        uint64_t cp_budget =
            ((head_cp->flags & G15_COMPUTE_AS_BUILD) != 0u || head_cp->is_rt != 0u)
                ? AS_BUILD_COMPUTE_TIMEOUT_US
                : COMPUTE_TIMEOUT_US;
        uint32_t cp_max_polls =
            ((head_cp->flags & G15_COMPUTE_AS_BUILD) != 0u || head_cp->is_rt != 0u)
                ? 2000000u
                : 200000u;
        if (deadline_expired(job->boot, head_cp->since, cp_budget, head_cp->polls,
                             cp_max_polls))
        {
            uint64_t detail = ((uint64_t)get32_v(gs->q_cp.fw_stamp.mem.cpu, 0u) << 32) |
                              head_cp->cp_stamp;
            job->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_POLL;
            if (job->trace.status == 0)
            {
                job->trace.failed_stage = (uint32_t)AGXW_G17_JOB_STAGE_COMPUTE_POLL;
                job->trace.status = AGXW_G17_JOB_ERR_TIMEOUT;
                job->trace.detail = detail;
            }
            /* Leave boot->faulted clear so AgxwG17rRecoverG15FaultLocked can
             * run 26B123 same-boot recovery instead of permanently halting. */
            agxw_g15_boot_clear_fault_capture(job->boot);
            agxw_g15_boot_capture_fault_snapshot(job->boot);
            capture_job_fault_diag(job);
            return AGXW_G17_JOB_ERR_TIMEOUT;
        }
        return AGXW_G17_JOB_SERVICE_PENDING;
    }

    if (gs->inflight_count == 0u)
        return AGXW_G17_JOB_SERVICE_IDLE;
    struct g15_inflight_render *head_slot = &gs->inflight[gs->inflight_head];
    head_slot->polls++;
    job->inflight_polls = head_slot->polls;
    job->trace.draw_polls++;

    uint64_t budget =
        (head_slot->generation == 1u) ? FIRST_RENDER_TIMEOUT_US : NEXT_RENDER_TIMEOUT_US;
    if (deadline_expired(job->boot, head_slot->since, budget, head_slot->polls, 2000000u))
    {
        struct agxw_g15_boot_state *bs = (struct agxw_g15_boot_state *)job->boot->g15;
        struct g15_render_unit *ru = &gs->render[head_slot->unit];
        if (bs != NULL)
        {
            uint64_t ta_rd = get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_READ) & 0xffu;
            uint64_t ta_wr = get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_WRITE) & 0xffu;
            uint64_t ta_hd = head_slot->ta_head & 0xffu;
            uint64_t fs_rd = get32_v(gs->q_fs.qstate.mem.cpu, QSTATE_READ) & 0xffu;
            uint64_t fs_wr = get32_v(gs->q_fs.qstate.mem.cpu, QSTATE_WRITE) & 0xffu;
            uint64_t fs_hd = head_slot->fs_head & 0xffu;
            uint64_t flags_hi =
                ((uint64_t)(agxw_g15_boot_channel_idle(job->boot, AGXW_G15_CHANNEL_TA) ? 1u : 0u) << 48) |
                ((uint64_t)(agxw_g15_boot_channel_idle(job->boot, AGXW_G15_CHANNEL_FS) ? 1u : 0u) << 49) |
                ((uint64_t)(bs->halted ? 1u : 0u) << 50) |
                ((uint64_t)(head_slot->unit & 1u) << 51) |
                ((uint64_t)(stamp_reached(get32_v(gs->q_ta.user_stamp.mem.cpu, 0u), head_slot->ta_stamp, gs->q_ta.target_stamp) ? 1u : 0u) << 52) |
                ((uint64_t)(stamp_reached(get32_v(gs->q_fs.user_stamp.mem.cpu, 0u), head_slot->fs_stamp, gs->q_fs.target_stamp) ? 1u : 0u) << 53);
            bs->diag_words[0] = ta_rd | (ta_wr << 8) | (ta_hd << 16) | (fs_rd << 24) |
                                (fs_wr << 32) | (fs_hd << 40) | flags_hi;
            bs->diag_words[1] = ((uint64_t)(head_slot->width & 0xffffu)) |
                                ((uint64_t)(head_slot->height & 0xffffu) << 16) |
                                ((uint64_t)(head_slot->utile_width & 0xffu) << 32) |
                                ((uint64_t)(head_slot->utile_height & 0xffu) << 40) |
                                ((uint64_t)(head_slot->flags & 0xffffu) << 48);
            const uint8_t *its = (const uint8_t *)ru->its.mem.cpu;
            bs->diag_words[2] = its != NULL ? get64_unaligned_v(its, 0x00u) : 0u; /* ta_start */
            bs->diag_words[3] = its != NULL ? get64_unaligned_v(its, 0x08u) : 0u; /* ta_end */
            bs->diag_words[4] = its != NULL ? get64_unaligned_v(its, 0x20u) : 0u; /* frag_start */
            bs->diag_words[5] = its != NULL ? get64_unaligned_v(its, 0x28u) : 0u; /* frag_end */
            bs->diag_words[6] = get64_unaligned_v(gs->r_descriptor.mem.cpu, UMA_COMPLETED_OFF);
            bs->diag_words[7] = (head_slot->uma_target & 0xffffffffu) |
                                ((uint64_t)get32_v(gs->q_fs.user_stamp.mem.cpu, 0u) << 32);
        }
        uint64_t detail = ((uint64_t)get32_v(gs->q_ta.fw_stamp.mem.cpu, 0u) << 32) |
                          (uint64_t)get32_v(gs->q_fs.fw_stamp.mem.cpu, 0u);
        job->trace.stage = (uint32_t)AGXW_G17_JOB_STAGE_DRAW_POLL;
        if (job->trace.status == 0)
        {
            job->trace.failed_stage = (uint32_t)AGXW_G17_JOB_STAGE_DRAW_POLL;
            job->trace.status = AGXW_G17_JOB_ERR_TIMEOUT;
            job->trace.detail = detail;
        }
        /* Leave boot->faulted clear so AgxwG17rRecoverG15FaultLocked can
         * run 26B123 same-boot recovery instead of permanently halting. */
        agxw_g15_boot_clear_fault_capture(job->boot);
        agxw_g15_boot_capture_fault_snapshot(job->boot);
        capture_job_fault_diag(job);
        return AGXW_G17_JOB_ERR_TIMEOUT;
    }
    return AGXW_G17_JOB_SERVICE_PENDING;
}

static void g15_job_on_phase1(void *ctx)
{
    struct agxw_g17_job *job = (struct agxw_g17_job *)ctx;
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL)
        return;
    /* Match g16/engine.rs:1043-1064: clear unfinished TA TPC storage while the
     * firmware is halted in Phase 1, before acknowledging Phase 2. */
    uint32_t ta_fw = get32_v(gs->q_ta.fw_stamp.mem.cpu, 0u);
    int cleaned = 0;
    for (uint32_t i = 0u; i < gs->inflight_count; i++)
    {
        uint32_t idx = (gs->inflight_head + i) % G15_UNITS;
        const struct g15_inflight_render *slot = &gs->inflight[idx];
        if (slot->unit >= G15_UNITS)
            continue;
        if (stamp_reached(ta_fw, slot->ta_stamp, gs->q_ta.target_stamp))
            continue;
        struct g15_render_unit *ru = &gs->render[slot->unit];
        uint64_t rem = ru->tpc_dirty;
        for (uint32_t c = 0u; c < gs->tpc_chunks && rem > 0u; c++)
        {
            uint64_t n = rem < CHUNK_4M ? rem : CHUNK_4M;
            if (ru->tpc[c].memory.cpu != NULL)
                memset(ru->tpc[c].memory.cpu, 0, (size_t)n);
            rem -= n;
        }
        cleaned = 1;
    }
    if (cleaned)
        mem_barrier(job->boot);
}

/* Every channel idle and every queue's read pointer at its head: the firmware
 * has consumed all submitted work and is doing nothing. */
static int g15_job_queues_idle_consumed(struct agxw_g17_job *job, struct agxw_g15_job_state *gs)
{
    if (!agxw_g15_boot_channel_idle(job->boot, AGXW_G15_CHANNEL_TA) ||
        !agxw_g15_boot_channel_idle(job->boot, AGXW_G15_CHANNEL_FS) ||
        !agxw_g15_boot_channel_idle(job->boot, AGXW_G15_CHANNEL_COMPUTE))
        return 0;
    if (get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_READ) != gs->q_ta.head ||
        get32_v(gs->q_fs.qstate.mem.cpu, QSTATE_READ) != gs->q_fs.head ||
        get32_v(gs->q_cp.qstate.mem.cpu, QSTATE_READ) != gs->q_cp.head)
        return 0;
    return 1;
}

static int g15_job_queues_drained(struct agxw_g17_job *job, struct agxw_g15_job_state *gs)
{
    if (!g15_job_queues_idle_consumed(job, gs))
        return 0;
    if (gs->draw_ordinal != 0u)
    {
        uint32_t ta_t = gs->q_ta.target_stamp;
        uint32_t fs_t = gs->q_fs.target_stamp;
        int ta_ok = (get32_v(gs->q_ta.fw_stamp.mem.cpu, 0u) == ta_t) ||
                    (get32_v(gs->q_ta.user_stamp.mem.cpu, 0u) == ta_t);
        int fs_ok = (get32_v(gs->q_fs.fw_stamp.mem.cpu, 0u) == fs_t) ||
                    (get32_v(gs->q_fs.user_stamp.mem.cpu, 0u) == fs_t);
        if (!ta_ok || !fs_ok)
            return 0;
    }
    if (gs->compute_ordinal != 0u)
    {
        uint32_t cp_t = gs->q_cp.target_stamp;
        int cp_ok = (get32_v(gs->q_cp.fw_stamp.mem.cpu, 0u) == cp_t) ||
                    (get32_v(gs->q_cp.user_stamp.mem.cpu, 0u) == cp_t);
        if (!cp_ok)
            return 0;
    }
    return 1;
}

/* Sample the drain predicate's inputs into the recovery record (diagnostic only). */
static void g15_recover_diag_sample(struct agxw_g17_job *job, struct agxw_g15_job_state *gs,
                                    struct agxw_g15_recover_diag *d)
{
    const struct g15_queue *q[3] = {&gs->q_ta, &gs->q_fs, &gs->q_cp};
    static const uint32_t ch[3] = {AGXW_G15_CHANNEL_TA, AGXW_G15_CHANNEL_FS,
                                   AGXW_G15_CHANNEL_COMPUTE};
    uint32_t bits = 0u;

    if (d == NULL)
        return;
    for (uint32_t i = 0u; i < 3u; i++)
    {
        d->qread[i] = get32_v(q[i]->qstate.mem.cpu, QSTATE_READ);
        d->qhead[i] = q[i]->head;
        d->fw_stamp[i] = get32_v(q[i]->fw_stamp.mem.cpu, 0u);
        d->user_stamp[i] = get32_v(q[i]->user_stamp.mem.cpu, 0u);
        d->target_stamp[i] = q[i]->target_stamp;
        if (agxw_g15_boot_channel_idle(job->boot, ch[i]))
            bits |= 1u << i;
        if (d->qread[i] == d->qhead[i])
            bits |= 1u << (3u + i);
        if (d->fw_stamp[i] == d->target_stamp[i] || d->user_stamp[i] == d->target_stamp[i])
            bits |= 1u << (6u + i);
    }
    d->phase_at_end = agxw_g15_boot_phase(job->boot);
    if (d->phase_at_end != 0u)
        bits |= 1u << 9;
    d->drained_bits = bits;
}

static int g15_recover_end(struct agxw_g17_job *job, struct agxw_g15_job_state *gs,
                           struct agxw_g15_recover_diag *d, uint64_t start, uint32_t step,
                           int status, int result)
{
    if (d == NULL)
        return result;
    d->fail_step = step;
    d->fail_status = status;
    if (step == AGXW_G15_RECOVER_OK)
        d->succeeded++;
    else
        d->failed++;
    if (gs != NULL && job->boot != NULL && !job->boot->powered_off)
        g15_recover_diag_sample(job, gs, d);
    {
        uint64_t now = now_counter(job->boot);
        uint64_t tpu = job->boot->ticks_per_us != 0u ? job->boot->ticks_per_us : 1u;
        uint64_t us = now > start ? (now - start) / tpu : 0u;
        d->elapsed_us = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
    }
    (void)agxw_g15_boot_recover_diag(job->boot); /* refresh the boot-side counters */
    return result;
}

/* Further phase-1 halts answered while the queues drain. The firmware aborts
 * one command per halt; with up to G15_TOTAL_INFLIGHT commands pipelined (all
 * possibly from the faulting context, all touching the same bad VA), each may
 * fault in turn after resume. Linux g16 runs one serialized flight and admits
 * 32 recoveries per 10 s; budget the in-flight count plus slack, capped at 32. */
#define G15_RECOVER_MIN_HALTS 4u
#define G15_RECOVER_MAX_HALTS 32u
/* Whole attempt, DeviceLock held: stays under dxgkrnl's 2 s TdrDelay. */
#define G15_RECOVER_TOTAL_US UINT64_C(1500000)
/* Commands the firmware aborts never write their completion stamps (Boot 18a,
 * G15RecoverDiag: all channels idle, every queue read == head, TA/FS one stamp
 * and CP two stamps short of target until the 500 ms window expired). Once the
 * queues have stayed idle and fully consumed this long, nothing else will
 * arrive: accept the drain; step 3 below re-syncs every stamp to its target. */
#define G15_RECOVER_IDLE_SETTLE_US UINT64_C(20000)

int agxw_g15_job_recover(struct agxw_g17_job *job)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    struct agxw_g15_recover_diag *d =
        (job != NULL && job->boot != NULL) ? agxw_g15_boot_recover_diag(job->boot) : NULL;
    uint64_t attempt_start;
    uint32_t halt_budget;
    int st;

    if (job == NULL || gs == NULL || !job->published || job->boot == NULL ||
        !job->boot->running || job->boot->faulted || job->boot->powered_off)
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

    attempt_start = now_counter(job->boot);
    halt_budget = gs->order_count + G15_RECOVER_MIN_HALTS;
    if (halt_budget > G15_RECOVER_MAX_HALTS)
        halt_budget = G15_RECOVER_MAX_HALTS;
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

    /* 1. Execute 26B123 Phase 1 -> 2 -> 3 -> 0 firmware recovery handshake. */
    st = agxw_g15_boot_recover(job->boot, gs->order_count != 0u ? 1 : 0,
                               g15_job_on_phase1, job);
    if (st != 0)
        return g15_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_HANDSHAKE, st,
                               AGXW_G17_JOB_ERR_FIRMWARE);

    /* 2. Wait up to 500 ms per window for firmware queues/channels to finish
     * aborting and drain, answering further halts (each opens a new window)
     * up to the budget above, all within G15_RECOVER_TOTAL_US. */
    uint64_t start = now_counter(job->boot);
    uint32_t polls = 0u;
    uint32_t further_halts = 0u;
    uint32_t total_polls = 0u;
    uint64_t idle_since = 0u;
    uint32_t idle_polls = 0u;
    while (!g15_job_queues_drained(job, gs))
    {
        st = agxw_g15_boot_drain_recovery_rings(job->boot);
        if (st != 0)
            return g15_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_RINGS, st,
                                   AGXW_G17_JOB_ERR_FIRMWARE);
        if (agxw_g15_boot_phase(job->boot) == 1u)
        {
            if (further_halts >= halt_budget)
                return g15_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_HALT_BUDGET,
                                       (int)further_halts, AGXW_G17_JOB_ERR_FIRMWARE);
            further_halts++;
            if (d != NULL)
                d->further_halts = further_halts;
            st = agxw_g15_boot_recover(job->boot, 1, g15_job_on_phase1, job);
            if (st != 0)
                return g15_recover_end(job, gs, d, attempt_start,
                                       AGXW_G15_RECOVER_REHANDSHAKE, st,
                                       AGXW_G17_JOB_ERR_FIRMWARE);
            start = now_counter(job->boot);
            polls = 0u;
            idle_polls = 0u;
            continue;
        }
        if (g15_job_queues_idle_consumed(job, gs))
        {
            if (idle_polls == 0u)
                idle_since = now_counter(job->boot);
            idle_polls++;
            if (deadline_expired(job->boot, idle_since, G15_RECOVER_IDLE_SETTLE_US, idle_polls,
                                 200u))
            {
                if (d != NULL)
                    d->abandoned_stamp_drains++;
                break;
            }
        }
        else
        {
            idle_polls = 0u;
        }
        polls++;
        total_polls++;
        if (d != NULL)
            d->drain_polls = total_polls;
        if (deadline_expired(job->boot, attempt_start, G15_RECOVER_TOTAL_US, total_polls,
                             15000u))
            return g15_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_TOTAL_BUDGET,
                                   AGXW_G17_JOB_ERR_TIMEOUT, AGXW_G17_JOB_ERR_TIMEOUT);
        if (deadline_expired(job->boot, start, UINT64_C(500000), polls, 5000u))
            return g15_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_DRAIN_WINDOW,
                                   AGXW_G17_JOB_ERR_TIMEOUT, AGXW_G17_JOB_ERR_TIMEOUT);
        agxw_g17_boot_sleep(job->boot, 100u);
    }
    (void)g15_recover_end(job, gs, d, attempt_start, AGXW_G15_RECOVER_OK, 0, 0);

    /* 3. Firmware is drained and idle: re-sync service stamps, UMA pools, PB, and units. */
    if (gs->draw_ordinal != 0u)
    {
        put32_v(gs->q_ta.fw_stamp.mem.cpu, 0u, gs->q_ta.target_stamp);
        put32_v(gs->q_ta.user_stamp.mem.cpu, 0u, gs->q_ta.target_stamp);
        put32_v(gs->q_fs.fw_stamp.mem.cpu, 0u, gs->q_fs.target_stamp);
        put32_v(gs->q_fs.user_stamp.mem.cpu, 0u, gs->q_fs.target_stamp);
    }
    if (gs->compute_ordinal != 0u)
    {
        put32_v(gs->q_cp.fw_stamp.mem.cpu, 0u, gs->q_cp.target_stamp);
        put32_v(gs->q_cp.user_stamp.mem.cpu, 0u, gs->q_cp.target_stamp);
    }

    if (gs->r_uma_exposed)
    {
        uint64_t r_target = (uint64_t)gs->draw_ordinal * 2u;
        init_uma_pool(gs->r_state.memory.cpu, G15_R_UMA_STATE_BYTES, gs->r_list.memory.cpu,
                      gs->r_pool[0].va, gs->r_uma_pool_chunks);
        encode_uma_manager(gs->r_descriptor.mem.cpu, gs->r_descriptor.va, 33u, gs->r_state.va,
                           G15_R_UMA_STATE_BYTES, gs->r_uma_pool_chunks, gs->r_list.va,
                           gs->r_submitted_obj.va, 0u);
        put64(gs->r_descriptor.mem.cpu, UMA_COMPLETED_OFF, r_target);
        put64_v(gs->r_submitted_obj.mem.cpu, 0u, r_target);
        gs->r_uma_submitted = r_target;
        init_pb_shared(gs, gs->pb_heap[0].va,
                       g15_bs_work_abi((const struct agxw_g15_boot_state *)job->boot->g15));
        gs->pb_exposed = 0u;
        gs->prev_render_was_initbm = 0u;
        gs->post_recovery_resync = 1u;
    }
    if (gs->cp_exposed)
    {
        uint64_t cp_target = (uint64_t)gs->compute_ordinal;
        init_uma_pool(gs->cp_state.memory.cpu, G15_CP_UMA_STATE_BYTES, gs->cp_list.memory.cpu,
                      gs->cp_pool[0].va, gs->cp_uma_pool_chunks);
        encode_uma_manager(gs->cp_descriptor.mem.cpu, gs->cp_descriptor.va, 1u, gs->cp_state.va,
                           G15_CP_UMA_STATE_BYTES, gs->cp_uma_pool_chunks, gs->cp_list.va,
                           gs->cp_counter.va, 1u);
        put64(gs->cp_descriptor.mem.cpu, UMA_COMPLETED_OFF, cp_target);
        put64_v(gs->cp_counter.mem.cpu, 0u, cp_target);
        gs->cp_submitted = cp_target;
    }

    for (uint32_t k = 0u; k < G15_UNITS; k++)
    {
        gs->render[k].clean = 0u;
        scrub_render_pass(&gs->render[k], gs->tpc_chunks);
    }
    for (uint32_t k = 0u; k < G15_CP_UNITS; k++)
    {
        scrub_compute_unit(&gs->compute[k]);
        gs->compute[k].last_ttb0 = 0u;
    }

    gs->binding_generation++;
    if (gs->binding_generation == 0u)
        gs->binding_generation = 1u;
    gs->inflight_head = 0u;
    gs->inflight_count = 0u;
    gs->inflight_rt_render = 0u;
    gs->cp_inflight_head = 0u;
    gs->cp_inflight_count = 0u;
    gs->inflight_rt_compute = 0u;
    gs->order_head = 0u;
    gs->order_count = 0u;
    memset(gs->order_done, 0, sizeof(gs->order_done));
    memset(gs->r_ts_cache, 0, sizeof(gs->r_ts_cache));
    memset(gs->cp_ts_cache, 0, sizeof(gs->cp_ts_cache));
    gs->inflight_is_compute = 0u;
    g15_reset_barrier_tracking(gs);

    job->generation = gs->draw_ordinal;
    job->compute_generation = gs->compute_ordinal;
    job->inflight_generation = 0u;
    job->inflight_count = 0u;
    job->inflight_polls = 0u;
    job->faulted = 0u;
    job->trace.faulted = 0u;
    job->needs_command = 1u;
    job->scrubbed = 1u;

    mem_barrier(job->boot);
    agxw_g17_boot_invalidate_asid(job->boot, job->context);
    return 0;
}

void agxw_g15_job_fail_stop(struct agxw_g17_job *job, int status, uint64_t detail)
{
    if (job == NULL)
        return;
    struct agxw_g15_job_state *gs = (struct agxw_g15_job_state *)job->g15;
    enum agxw_g17_job_stage stage = (gs != NULL && gs->inflight_is_compute)
                                        ? AGXW_G17_JOB_STAGE_COMPUTE_POLL
                                        : AGXW_G17_JOB_STAGE_DRAW_POLL;
    job_fault(job, stage, status, detail);
}

int agxw_g15_job_retirement_proven(struct agxw_g17_job *job)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted || job->inflight_generation != 0u ||
        gs->order_count != 0u || gs->inflight_count != 0u || gs->cp_inflight_count != 0u)
        return 0;

    if (get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_READ) != gs->q_ta.head ||
        get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_WRITE) != gs->q_ta.head ||
        get32_v(gs->q_fs.qstate.mem.cpu, QSTATE_READ) != gs->q_fs.head ||
        get32_v(gs->q_fs.qstate.mem.cpu, QSTATE_WRITE) != gs->q_fs.head ||
        get32_v(gs->q_cp.qstate.mem.cpu, QSTATE_READ) != gs->q_cp.head ||
        get32_v(gs->q_cp.qstate.mem.cpu, QSTATE_WRITE) != gs->q_cp.head)
        return 0;

    if (gs->draw_ordinal != 0u)
    {
        if (get32_v(gs->q_ta.fw_stamp.mem.cpu, 0u) != gs->q_ta.target_stamp ||
            get32_v(gs->q_ta.user_stamp.mem.cpu, 0u) != gs->q_ta.target_stamp ||
            get32_v(gs->q_fs.fw_stamp.mem.cpu, 0u) != gs->q_fs.target_stamp ||
            get32_v(gs->q_fs.user_stamp.mem.cpu, 0u) != gs->q_fs.target_stamp)
            return 0;
    }
    if (gs->compute_ordinal != 0u)
    {
        if (get32_v(gs->q_cp.fw_stamp.mem.cpu, 0u) != gs->q_cp.target_stamp ||
            get32_v(gs->q_cp.user_stamp.mem.cpu, 0u) != gs->q_cp.target_stamp)
            return 0;
    }
    if (gs->r_uma_exposed &&
        get64_unaligned_v(gs->r_descriptor.mem.cpu, UMA_COMPLETED_OFF) != gs->r_uma_submitted)
        return 0;
    if (gs->cp_inflight_count != 0u)
        return 0;
    if (gs->cp_exposed &&
        get64_unaligned_v(gs->cp_descriptor.mem.cpu, UMA_COMPLETED_OFF) != gs->cp_submitted)
        return 0;
    return agxw_g15_boot_channel_idle(job->boot, AGXW_G15_CHANNEL_TA) &&
           agxw_g15_boot_channel_idle(job->boot, AGXW_G15_CHANNEL_FS) &&
           agxw_g15_boot_channel_idle(job->boot, AGXW_G15_CHANNEL_COMPUTE);
}

int agxw_g15_job_compute_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted || generation == 0u ||
        generation > job->compute_generation)
        return 0;
    if (gs->order_count == 0u)
        return agxw_g15_job_retirement_proven(job);
    for (uint32_t i = 0; i < gs->cp_inflight_count; i++)
    {
        uint32_t idx = (gs->cp_inflight_head + i) % G15_CP_UNITS;
        if (gs->cp_inflight[idx].generation == generation)
            return 0;
    }
    uint32_t want = stamp_of(generation);
    uint32_t cp_fw = get32_v(gs->q_cp.fw_stamp.mem.cpu, 0u);
    uint32_t cp_us = get32_v(gs->q_cp.user_stamp.mem.cpu, 0u);
    if (!stamp_reached(cp_fw, want, gs->q_cp.target_stamp) ||
        !stamp_reached(cp_us, want, gs->q_cp.target_stamp))
        return 0;
    return 1;
}

int agxw_g15_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted || generation == 0u ||
        generation > job->generation)
        return 0;
    if (gs->order_count == 0u)
        return agxw_g15_job_retirement_proven(job);
    for (uint32_t i = 0; i < gs->inflight_count; i++)
    {
        uint32_t idx = (gs->inflight_head + i) % G15_UNITS;
        if (gs->inflight[idx].generation == generation)
            return 0;
    }
    uint32_t want = stamp_of(generation);
    uint32_t fs_fw = get32_v(gs->q_fs.fw_stamp.mem.cpu, 0u);
    uint32_t fs_us = get32_v(gs->q_fs.user_stamp.mem.cpu, 0u);
    if (!stamp_reached(fs_fw, want, gs->q_fs.target_stamp) ||
        !stamp_reached(fs_us, want, gs->q_fs.target_stamp))
        return 0;
    if (gs->r_uma_exposed &&
        (int64_t)(get64_unaligned_v(gs->r_descriptor.mem.cpu, UMA_COMPLETED_OFF) -
                  (uint64_t)generation * 2u) < 0)
        return 0;
    return 1;
}

int agxw_g15_job_can_pipeline(const struct agxw_g17_job *job, const void *command, size_t bytes)
{
    const struct agxw_g15_job_state *gs =
        (job != NULL) ? (const struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted)
        return 0;
    /* Pipeline non-RT render passes behind earlier non-RT renders and computes
     * (including RT computes on the independent CDM/cp_pool engine) once any
     * in-flight InitBM render (boot gen 1 or post-recovery) has completed;
     * drain before/after any RT/SCS render. */
    return job->generation > 0u && gs->pb_exposed != 0u &&
           gs->prev_render_was_initbm == 0u &&
           gs->order_count > 0u && gs->order_count < G15_TOTAL_INFLIGHT &&
           gs->inflight_count < g15_render_pipeline_limit(job) &&
           gs->inflight_rt_render == 0u &&
           !render_payload_is_rt(command, bytes) &&
           gs->draw_ordinal < 0x00fffeffu;
}

int agxw_g15_job_can_pipeline_compute_cmd(const struct agxw_g17_job *job, const void *payload,
                                          size_t bytes)
{
    const struct agxw_g15_job_state *gs =
        (job != NULL) ? (const struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || !job->published || job->faulted || job->boot == NULL ||
        !job->boot->running || job->boot->faulted)
        return 0;
    /* Match Linux g16/engine.rs:178 scs_compute_conflict: RT/SCS compute only
     * conflicts with non-RT compute on the compute engine (never with same-VM
     * non-RT renders); drain across RT <-> non-RT compute and RT render. */
    int is_rt = compute_payload_is_rt(payload, bytes);
    int render_ok = (gs->inflight_rt_render == 0u &&
                     (gs->inflight_count == 0u ||
                      (gs->pb_exposed != 0u && gs->prev_render_was_initbm == 0u &&
                       job->generation > 0u)));
    int rt_ok = is_rt
                    ? (render_ok &&
                       gs->cp_inflight_count < G15_RT_COMPUTE_MAX_PIPELINE &&
                       gs->inflight_rt_compute == gs->cp_inflight_count)
                    : (render_ok && gs->inflight_rt_compute == 0u);
    return gs->order_count > 0u && gs->order_count < G15_TOTAL_INFLIGHT &&
           gs->cp_inflight_count < G15_CP_UNITS && rt_ok &&
           gs->compute_ordinal < 0x00fffeffu;
}

int agxw_g15_job_can_pipeline_compute(const struct agxw_g17_job *job)
{
    return agxw_g15_job_can_pipeline_compute_cmd(job, NULL, 0u);
}

int agxw_g15_job_needs_settle(const struct agxw_g17_job *job)
{
    const struct agxw_g15_job_state *gs =
        (job != NULL) ? (const struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || job->boot == NULL || job->faulted ||
        gs->order_count == 0u || job->inflight_generation == 0u)
        return 0;
    if (gs->order_done[gs->order_head] != 0u)
        return 1;
    if (gs->order_is_compute[gs->order_head] != 0u)
    {
        if (gs->cp_inflight_count > 0u)
        {
            const struct g15_inflight_compute *slot = &gs->cp_inflight[gs->cp_inflight_head];
            if (stamp_reached(get32_v(gs->q_cp.fw_stamp.mem.cpu, 0u), slot->cp_stamp,
                              gs->q_cp.target_stamp) ||
                stamp_reached(get32_v(gs->q_cp.user_stamp.mem.cpu, 0u),
                              slot->cp_stamp, gs->q_cp.target_stamp))
                return 1;
        }
    }
    else if (gs->inflight_count > 0u)
    {
        const struct g15_inflight_render *slot = &gs->inflight[gs->inflight_head];
        if (stamp_reached(get32_v(gs->q_fs.fw_stamp.mem.cpu, 0u), slot->fs_stamp,
                          gs->q_fs.target_stamp) ||
            stamp_reached(get32_v(gs->q_fs.user_stamp.mem.cpu, 0u), slot->fs_stamp,
                          gs->q_fs.target_stamp))
            return 1;
    }
    return 0;
}

int agxw_g15_job_tail_needs_settle(const struct agxw_g17_job *job)
{
    const struct agxw_g15_job_state *gs =
        (job != NULL) ? (const struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || job->boot == NULL || job->faulted ||
        gs->order_count == 0u || job->inflight_generation == 0u)
        return 0;
    if (gs->order_done[gs->order_head] != 0u)
        return 1;
    if (gs->last_submitted_is_compute != 0u)
    {
        if (gs->cp_inflight_count > 0u)
        {
            uint32_t tail = (gs->cp_inflight_head + gs->cp_inflight_count - 1u) % G15_CP_UNITS;
            const struct g15_inflight_compute *slot = &gs->cp_inflight[tail];
            if (stamp_reached(get32_v(gs->q_cp.fw_stamp.mem.cpu, 0u), slot->cp_stamp,
                              gs->q_cp.target_stamp) ||
                stamp_reached(get32_v(gs->q_cp.user_stamp.mem.cpu, 0u),
                              slot->cp_stamp, gs->q_cp.target_stamp))
                return 1;
        }
    }
    else if (gs->inflight_count > 0u)
    {
        uint32_t tail = (gs->inflight_head + gs->inflight_count - 1u) % G15_UNITS;
        const struct g15_inflight_render *slot = &gs->inflight[tail];
        if (stamp_reached(get32_v(gs->q_fs.fw_stamp.mem.cpu, 0u), slot->fs_stamp,
                          gs->q_fs.target_stamp) ||
            stamp_reached(get32_v(gs->q_fs.user_stamp.mem.cpu, 0u), slot->fs_stamp,
                          gs->q_fs.target_stamp))
            return 1;
    }
    return 0;
}

int agxw_g15_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                 uint64_t *ta_start, uint64_t *ta_end,
                                 uint64_t *frag_start, uint64_t *frag_end)
{
    const struct agxw_g15_job_state *gs =
        (job != NULL) ? (const struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || generation == 0u)
        return 0;
    uint32_t ri = generation & 63u;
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
    for (uint32_t k = 0u; k < G15_UNITS; k++)
    {
        const struct g15_render_unit *ru = &gs->render[k];
        if (ru->last_gen == generation && ru->its.mem.cpu != NULL)
        {
            const uint8_t *its = (const uint8_t *)ru->its.mem.cpu;
            if (ta_start != NULL)
                *ta_start = get64_unaligned_v(its, 0x00u);
            if (ta_end != NULL)
                *ta_end = get64_unaligned_v(its, 0x08u);
            if (frag_start != NULL)
                *frag_start = get64_unaligned_v(its, 0x20u);
            if (frag_end != NULL)
                *frag_end = get64_unaligned_v(its, 0x28u);
            return 1;
        }
    }
    return 0;
}

int agxw_g15_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                         uint64_t *start_out, uint64_t *end_out)
{
    const struct agxw_g15_job_state *gs =
        (job != NULL) ? (const struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || generation == 0u)
        return 0;
    uint32_t ci = generation & 63u;
    if (gs->cp_ts_cache[ci].gen == generation)
    {
        if (start_out != NULL)
            *start_out = gs->cp_ts_cache[ci].ts[0];
        if (end_out != NULL)
            *end_out = gs->cp_ts_cache[ci].ts[1];
        return 1;
    }
    for (uint32_t k = 0u; k < G15_CP_UNITS; k++)
    {
        const struct g15_compute_unit *cu = &gs->compute[k];
        if (cu->last_gen == generation && cu->its.mem.cpu != NULL)
        {
            const uint8_t *its = (const uint8_t *)cu->its.mem.cpu;
            if (start_out != NULL)
                *start_out = get64_unaligned_v(its, 0u);
            if (end_out != NULL)
                *end_out = get64_unaligned_v(its, 8u);
            return 1;
        }
    }
    return 0;
}

int agxw_g15_job_handoff_ready(struct agxw_g17_job *job)
{
    return agxw_g15_job_retirement_proven(job);
}

uint32_t agxw_g15_job_collect_objects(struct agxw_g17_job *job,
                                      const struct agxw_g17_job_object **out, uint32_t capacity)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || out == NULL || gs->all_object_count == 0u ||
        gs->all_object_count > capacity)
        return 0u;
    for (uint32_t i = 0; i < gs->all_object_count; i++)
        out[i] = gs->all_objects[i];
    return gs->all_object_count;
}

uint32_t agxw_g15_job_copy_fault_work_regs(const struct agxw_g17_job *job, uint8_t *dst,
                                           size_t dst_cap, uint32_t *out_cdm_len)
{
    if (out_cdm_len != NULL)
        *out_cdm_len = 0u;
    const struct agxw_g15_job_state *gs =
        (job != NULL) ? (const struct agxw_g15_job_state *)job->g15 : NULL;
    if (gs == NULL || !gs->inflight_is_compute || gs->cp_inflight_count == 0u)
        return 0u;
    const struct g15_inflight_compute *head_cp = &gs->cp_inflight[gs->cp_inflight_head];
    if (out_cdm_len != NULL && head_cp->cs_end > head_cp->cs_base)
    {
        uint64_t len = head_cp->cs_end - head_cp->cs_base;
        *out_cdm_len = (len > UINT32_MAX) ? UINT32_MAX : (uint32_t)len;
    }
    if (head_cp->unit >= G15_CP_UNITS)
        return 0u;
    const uint8_t *w = (const uint8_t *)gs->compute[head_cp->unit].work.mem.cpu;
    if (w == NULL || dst == NULL || dst_cap < 12u)
        return 0u;
    size_t copy_n = dst_cap < 576u ? dst_cap : 576u;
    memcpy(dst, w + CP_REGS_OFF, copy_n);
    return (uint32_t)w[0x728u] | ((uint32_t)w[0x729u] << 8);
}

int agxw_g15_job_scrub(struct agxw_g17_job *job)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || !agxw_g15_job_handoff_ready(job))
        return AGXW_G17_JOB_ERR_STATE;

    /* On G15C 26B123, firmware-owned UMA/PB descriptors & lists MUST NOT be reset
     * after exposure; scrub only per-pass and per-compute client scratch memory. */
    uint64_t scrubbed_bytes = 0u;
    for (uint32_t k = 0; k < G15_UNITS; k++)
    {
        if (gs->render[k].clean && gs->render[k].last_ttb0 == 0u)
            continue;
        uint64_t tpc_bytes = gs->render[k].tpc_dirty;
        uint64_t tm_bytes = gs->render[k].tilemap_dirty;
        uint64_t ct_bytes = gs->render[k].ct_dirty;
        scrub_render_pass(&gs->render[k], gs->tpc_chunks);
        scrubbed_bytes += tpc_bytes + tm_bytes + ct_bytes + 0x4000u + 0x4000u + 0x20000u +
                          0x4000u + 0x10000u + SCENE_SIZE + 3u * 0x4000u;
    }
    for (uint32_t k = 0; k < G15_CP_UNITS; k++)
    {
        scrub_compute_unit(&gs->compute[k]);
        gs->compute[k].last_ttb0 = 0u;
        scrubbed_bytes += 0x4000u + 0x80000u + 0x4000u;
    }
    mem_barrier(job->boot);
    job->scrubbed = 1u;
    job->scrubs++;
    job->scrub_bytes = scrubbed_bytes;
    job->scrub_detail = 0u;
    return 0;
}

int agxw_g15_job_rebind_ex(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                           uint32_t flags)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    int allow_aliased = (flags & AGXW_G17_JOB_REBIND_ALLOW_ALIASED) != 0u;
    int st;

    if (job == NULL || gs == NULL || vm == NULL || vm->mapper == NULL || vm->context != job->context)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (!agxw_g15_job_handoff_ready(job))
        return AGXW_G17_JOB_ERR_STATE;

    agxw_kernel_uat_batch_begin(vm->mapper);
    for (uint32_t i = 0; i < gs->all_object_count; i++)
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

    if (vm->ttb0 != job->vm_ttb[0] || vm->ttb1 != job->vm_ttb[1])
    {
        gs->binding_generation++;
        if (gs->binding_generation == 0u)
            gs->binding_generation = 1u;
        /* Each compute unit tracks cu->last_ttb0 and performs a full 512 KiB
         * ctx_store scrub before any different VM uses it, avoiding redundant
         * 4 MiB memsets when DWM runs render-only passes between game submits. */
    }
    g15_reset_barrier_tracking(gs);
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

int agxw_g15_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    if (job == NULL || gs == NULL || vm == NULL || vm->mapper == NULL || vm->context != job->context)
        return AGXW_G17_JOB_ERR_ARGUMENT;
    if (!agxw_g15_job_handoff_ready(job))
        return AGXW_G17_JOB_ERR_STATE;

    if (vm->ttb0 != job->vm_ttb[0] || vm->ttb1 != job->vm_ttb[1])
    {
        gs->binding_generation++;
        if (gs->binding_generation == 0u)
            gs->binding_generation = 1u;
        /* Each compute unit tracks cu->last_ttb0 and performs a full 512 KiB
         * ctx_store scrub before any different VM uses it, avoiding redundant
         * 4 MiB memsets when DWM runs render-only passes between game submits. */
    }
    g15_reset_barrier_tracking(gs);
    job->vm = vm->mapper;
    job->vm_ttb[0] = vm->ttb0;
    job->vm_ttb[1] = vm->ttb1;
    job->trace.ttbat[0] = vm->ttb0;
    job->trace.ttbat[1] = vm->ttb1;
    job->handoffs++;
    job->needs_command = 1u;
    job->scrubbed = 0u;
    job->handoff_detail = 0u;
    return 0;
}

int agxw_g15_job_ta_split_ready_at(const struct agxw_g17_job *job, uint32_t expected_outer_head)
{
    (void)job;
    (void)expected_outer_head;
    return 0; /* G15C publishes paired FS+TA directly (no M5 split-TA path). */
}

void agxw_g15_job_stall_progress(struct agxw_g17_job *job, int snapshot_trace,
                                 struct agxw_g17_stall_progress *out)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    (void)snapshot_trace;
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (job == NULL || gs == NULL || !job->published)
        return;
    out->stage = job->trace.stage;
    out->phase = job->inflight_phase;
    out->generation = job->inflight_generation != 0u ? job->inflight_generation : job->generation;
    out->faulted = (job->faulted || (job->boot != NULL && job->boot->faulted)) ? 1u : 0u;
    out->polls = job->inflight_polls;
    out->inner[0] = get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_READ);
    out->inner[1] = get32_v(gs->q_ta.qstate.mem.cpu, QSTATE_WRITE);
    out->inner[2] = gs->q_ta.head;
    out->inner[3] = get32_v(gs->q_fs.qstate.mem.cpu, QSTATE_READ);
    out->inner[4] = get32_v(gs->q_fs.qstate.mem.cpu, QSTATE_WRITE);
    out->inner[5] = gs->q_fs.head;
    out->inner_head = gs->inflight_is_compute ? gs->q_cp.head : gs->q_fs.head;
    out->ta_stamp = get32_v(gs->q_ta.fw_stamp.mem.cpu, 0u);
    out->fragment_stamp = get32_v(gs->q_fs.fw_stamp.mem.cpu, 0u);
    out->expected_stamp = gs->inflight_is_compute
                              ? gs->inflight_cp_stamp
                              : (gs->inflight_count > 0u
                                     ? gs->inflight[gs->inflight_head].fs_stamp
                                     : gs->q_fs.target_stamp);
    out->signalled = job->boot != NULL ? job->boot->signalled[0] : 0u;
}

void agxw_g15_job_record_fault_log(struct agxw_g17_job *job, uint32_t pid, int32_t result)
{
    struct agxw_g15_job_state *gs =
        (job != NULL) ? (struct agxw_g15_job_state *)job->g15 : NULL;
    struct agxw_g15_boot_state *bs =
        (job != NULL && job->boot != NULL && job->boot->config.is_g15c)
            ? (struct agxw_g15_boot_state *)job->boot->g15
            : NULL;
    struct agxw_g15_fault_log *fl;
    struct agxw_g15_fault_log_entry *e;
    uint32_t idx;
    uint64_t tpu;

    if (gs == NULL || bs == NULL)
        return;
    fl = agxw_g15_boot_fault_log(job->boot);
    if (fl == NULL)
        return;
    fl->total_faults++;
    idx = (fl->total_faults <= 4u) ? (fl->total_faults - 1u)
                                   : (4u + ((fl->total_faults - 5u) & 3u));
    e = &fl->entries[idx];
    memset(e, 0, sizeof(*e));
    e->seq = fl->total_faults;
    e->pid = pid;
    e->result = result;
    e->words[0] = bs->last_error_words[0];
    e->words[1] = bs->last_error_words[1];
    e->words[2] = bs->last_error_words[2];
    e->words[3] = bs->last_error_words[3];
    e->gmmu_info = bs->first_fault_status;
    e->gmmu_addr = bs->first_fault_addr;
    if (e->gmmu_info == 0u)
    {
        for (uint32_t b = 0u; b < 4u; b++)
        {
            if (bs->fault_status[b] != 0u)
            {
                e->gmmu_info = bs->fault_status[b];
                e->gmmu_addr = bs->fault_addr[b];
                break;
            }
        }
    }
    tpu = (job->boot->ticks_per_us != 0u) ? (uint64_t)job->boot->ticks_per_us : 1u;
    if (gs->inflight_is_compute)
    {
        const struct g15_inflight_compute *hc =
            (gs->cp_inflight_count > 0u) ? &gs->cp_inflight[gs->cp_inflight_head] : NULL;
        uint64_t now_t = now_counter(job->boot);
        e->gen = (hc != NULL) ? hc->generation : gs->compute_ordinal;
        if (hc != NULL && now_t >= hc->since)
        {
            uint64_t us = (now_t - hc->since) / tpu;
            e->elapsed_us = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
        }
        e->extra_flags = 1u | (((hc != NULL ? hc->unit : 0u) & 0xfu) << 4) |
                         ((gs->cp_inflight_count & 0xffu) << 8) |
                         ((gs->inflight_count & 0xffu) << 16);
    }
    else
    {
        const struct g15_inflight_render *hr =
            (gs->inflight_count > 0u) ? &gs->inflight[gs->inflight_head] : NULL;
        uint64_t now_t = now_counter(job->boot);
        e->gen = (hr != NULL) ? hr->generation : gs->draw_ordinal;
        if (hr != NULL && now_t >= hr->since)
        {
            uint64_t us = (now_t - hr->since) / tpu;
            e->elapsed_us = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
        }
        if (hr != NULL)
        {
            e->width_height = ((uint32_t)hr->width & 0xffffu) |
                              (((uint32_t)hr->height & 0xffffu) << 16);
            e->render_flags = hr->flags;
        }
        else
        {
            e->width_height = (gs->last_render.width & 0xffffu) |
                              ((gs->last_render.height & 0xffffu) << 16);
            e->render_flags = gs->last_render.flags;
        }
        if (hr != NULL && hr->unit < G15_UNITS)
        {
            const struct g15_render_unit *ru = &gs->render[hr->unit];
            const uint8_t *its = (const uint8_t *)ru->its.mem.cpu;
            uint32_t ta_done = stamp_reached(get32_v(gs->q_ta.user_stamp.mem.cpu, 0u),
                                             hr->ta_stamp, gs->q_ta.target_stamp)
                                   ? 1u
                                   : 0u;
            uint32_t fs_done = stamp_reached(get32_v(gs->q_fs.user_stamp.mem.cpu, 0u),
                                             hr->fs_stamp, gs->q_fs.target_stamp)
                                   ? 1u
                                   : 0u;
            e->extra_flags = (ta_done << 1) | (fs_done << 2) |
                             ((gs->prev_render_was_initbm & 1u) << 3) |
                             ((hr->unit & 0xfu) << 4) |
                             ((gs->inflight_count & 0xffu) << 8) |
                             ((gs->cp_inflight_count & 0xffu) << 16);
            if (its != NULL)
            {
                e->ta_start = get64_unaligned_v(its, 0x00u);
                e->ta_end = get64_unaligned_v(its, 0x08u);
                e->frag_start = get64_unaligned_v(its, 0x20u);
                e->frag_end = get64_unaligned_v(its, 0x28u);
            }
        }
    }
}
