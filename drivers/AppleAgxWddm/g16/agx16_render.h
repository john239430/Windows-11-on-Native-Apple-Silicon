/* SPDX-License-Identifier: MIT
 *
 * agx16 render encoders for the G16 (T8132 / M4) 25G83 firmware: the tiler (TA) and fragment
 * (FS) work images and microsequences, the per-pass scene, InitBM, barrier records, render
 * geometry and attachment lists. Pure byte builders, like the rest of agx16.
 *
 * Port of aurora-silicon/linux drivers/gpu/drm/asahi/g16/encode.rs, encode/render.rs and
 * fw/work.rs (V25G83 layouts, G16G register profile, no ray queries, single cluster); those files
 * are dual-licensed "GPL-2.0-only OR MIT" and used here under MIT. Checked byte for byte against
 * aurora's own render fixtures (tests/fixtures/render-*.bin, from
 * tools/testing/selftests/drivers/gpu/asahi-m4/fixtures) by tests/agx16_render_check.c.
 */
#ifndef AGX16_RENDER_H
#define AGX16_RENDER_H

#include "agx16.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 25G83 work layouts (fw/work.rs ta/fs V25G83) ---------------------------------------- */
#define AGX16_TA_WORK_SIZE   0x940u
#define AGX16_TA_SEQ_SIZE    0x300u
#define AGX16_TA_REGS        0x40u
#define AGX16_TA_FINALIZE    0x268u
#define AGX16_TA_START_SCS   0x60u
#define AGX16_TA_TPC_BYTES   0x768u
#define AGX16_TA_GENERATION  0x917u
#define AGX16_TA_COMPLETION  0x918u
#define AGX16_TA_AUXILIARY   0x928u
#define AGX16_TA_HEAD_ACTIVE 0x3e0u
#define AGX16_TA_TAIL_ACTIVE 0x740u

#define AGX16_FS_WORK_SIZE   0xca0u
#define AGX16_FS_SEQ_SIZE    0x380u
#define AGX16_FS_REGS        0x80u
#define AGX16_FS_TS_START    0x1ecu
#define AGX16_FS_FINALIZE    0x288u
#define AGX16_FS_START_SCS   0x78u
#define AGX16_FS_GENERATION  0xc5fu
#define AGX16_FS_COMPLETION  0xc60u
#define AGX16_FS_AUXILIARY   0xc70u
#define AGX16_FS_FLAG        0xc84u
#define AGX16_FS_SCENE_FIELD 0x54u
#define AGX16_FS_HEAD_ACTIVE 0x470u
#define AGX16_FS_TAIL_ACTIVE 0x780u
#define AGX16_FS_PARTIAL_ZLS 0x938u /* the partial pass's ZLS control (G15C writes its store rule here; G6) */
#define AGX16_ZLS_S_STORE    (1ull << 18) /* Mesa genxml ZLS Control */
#define AGX16_ZLS_Z_STORE    (1ull << 19)
#define AGX16_TS_RECORD      0x4cu
#define AGX16_FS_SEQ_CAPACITY (AGX16_FS_SEQ_SIZE + 8u * AGX16_TS_RECORD)

#define AGX16_SCENE_SIZE     0x4000u
#define AGX16_SCENE_ACTIVE   0x800u
/* The firmware's internal timestamps (ITS) of a render, in its pass slot's scene: the TA work's internal pair
 * (+0x8c8, +0x8d0) points at +0x00/+0x08 from here and the FS work's (+0xc10, +0xc18) at +0x20/+0x28 (start, end;
 * aurora's encoders; Glass's G15C points the same work words at its ITS slab at the same offsets). +0x10/+0x18 and
 * +0x30/+0x38 hold the user timestamp pointers. Every render clears the 0x40 bytes before its post. */
#define AGX16_SCENE_ITS      0x600u
#define AGX16_INITBM_SIZE    0x20u
#define AGX16_RENDER_BARRIER_SIZE 0x40u
#define AGX16_RENDER_WAIT_UUID 0x3d420u
#define AGX16_TA_EVENT       0x70u /* render pair 0: TA completion event; FS is 0x71 */
#define AGX16_FS_EVENT       0x71u
#define AGX16_BARRIER_STAMP  0u    /* BarrierType::Stamp */
#define AGX16_BARRIER_HOLD   1u    /* BarrierType::Hold */

/* drm_asahi_render_flags bits the encoders read. */
#define AGX16_RENDER_PROCESS_EMPTY_TILES (1u << 1)
#define AGX16_RENDER_RSRC_SPEC_HI        (1u << 4)
#define AGX16_RENDER_DBIAS_IS_INT        (1u << 18)
#define AGX16_RENDER_FEW_PRIMITIVES      (1u << 19)

/* struct drm_asahi_cmd_render of the asahi/aurora UAPI (MIT), with the same layout: a captured
 * Borealis render command can be copied straight into it. */
struct agx16_helper_program { uint32_t binary, cfg; uint64_t data; };
struct agx16_zls_buffer { uint64_t base, comp_base; uint32_t stride, comp_stride; };
struct agx16_bg_eot { uint32_t usc, rsrc_spec; };
struct agx16_timestamp { uint32_t handle, offset; };
struct agx16_cmd_render {
   uint32_t flags, isp_zls_pixels;
   uint64_t vdm_ctrl_stream_base;
   struct agx16_helper_program vertex_helper, fragment_helper;
   uint64_t isp_scissor_base, isp_dbias_base, isp_oclqry_base;
   struct agx16_zls_buffer depth, stencil;
   uint64_t zls_ctrl, ppp_multisamplectl, sampler_heap;
   uint32_t ppp_ctrl;
   uint16_t width_px, height_px, layers, sampler_count;
   uint8_t utile_width_px, utile_height_px, samples, sample_size_B;
   uint32_t isp_merge_upper_x, isp_merge_upper_y;
   struct agx16_bg_eot bg, eot, partial_bg, partial_eot;
   uint32_t isp_bgobjdepth, isp_bgobjvals;
   struct agx16_timestamp ts_vtx[2], ts_frag[2];
   uint32_t bg_eot_rsrc_spec_hi, bg_eot_partial_rsrc_spec_hi, bg_rsrc_spec_hi, bg_partial_rsrc_spec_hi;
   struct agx16_timestamp ts_frag_end_copies[8];
};
_Static_assert(sizeof(struct agx16_cmd_render) == 320, "drm_asahi_cmd_render layout");

/* struct drm_asahi_attachment. */
struct agx16_attachment { uint64_t pointer, size; uint32_t pad, flags; };

/* Persistent operands of a paired TA/FS submission (aurora encode/render.rs RenderRefs). */
struct agx16_render_refs {
   uint64_t notifier, fs_notifier, legacy_empty;
   uint64_t qinfo[2], user_stamp[2], fw_stamp[2];
   uint64_t uma_mgr[2], uma_aux[2], uma_gpu, pb_mgr, scene_list, mgr_misc;
   uint32_t pb_init_blocks, parameter_id;
   uint8_t generation;
   uint64_t activity[2], counter[2], uma_submitted;
   uint32_t uuid;
   uint64_t usc_base;
   uint32_t event[2];
};

/* Addresses retained for one render pass (PassRefs). */
struct agx16_pass_refs {
   uint64_t ta_work, ta_work_gva, fs_work, fs_work_gva, ta_seq, fs_seq, scene;
   uint64_t tpc_gva, tpc_fw, tilemap_gva, heap_gva, scene_user_gva, scene_list, scratch_fw;
   uint64_t pre_gva[3], fs_scratch_gva, aux_gva, its, ta_scratch;
};

/* Tiling geometry and register words of a render (encode.rs Geometry). */
struct agx16_geometry {
   uint32_t tx, ty, bx, by, sx, sy, pixels, screen, blocks, tiles, region_stride, tpc_stride;
   uint32_t isp_blocks, utile_config, layer_mode, tilebuffer_control, tile_mode, isp_control;
   uint64_t e, x_blocks, y_blocks, tilemap_bytes, tpc_bytes, layer_metadata, native_tiles;
};

void agx16_render_geometry(struct agx16_geometry *g, const struct agx16_cmd_render *u,
                           uint64_t heap, uint32_t num_clusters, uint32_t gpu_generation);
/* The 66-record single-cluster TA work and its 0x300 sequence. ts_va: 4 timestamp cells or 0. */
void agx16_encode_ta(const struct agx16_render_refs *r, const struct agx16_pass_refs *p,
                     const struct agx16_cmd_render *u, const uint64_t ts_va[4], uint32_t ctx,
                     uint32_t target, const struct agx16_geometry *geo,
                     uint8_t w[AGX16_TA_WORK_SIZE], uint8_t q[AGX16_TA_SEQ_SIZE]);
/* The 82-record FS work and its 0x380 sequence; q holds q_len bytes (zeroed in full). */
void agx16_encode_fs(const struct agx16_render_refs *r, const struct agx16_pass_refs *p,
                     const struct agx16_cmd_render *u, const uint64_t ts_va[4], uint32_t ctx,
                     uint64_t usc, uint32_t target, const struct agx16_geometry *geo,
                     uint8_t w[AGX16_FS_WORK_SIZE], uint8_t *q, size_t q_len);
/* Attachment list of the TA (engine 0) or FS (engine 1) sequence. */
void agx16_render_attachments(uint8_t *q, unsigned engine, size_t finalize,
                              const struct agx16_attachment *att, unsigned n);
void agx16_fill_scene(const struct agx16_render_refs *r, const struct agx16_pass_refs *p,
                      uint8_t *out, size_t len);
void agx16_scene_render(const struct agx16_render_refs *r, const struct agx16_pass_refs *p,
                        const uint64_t ts[4], uint32_t ctx, uint32_t target, bool init,
                        uint8_t *out);
void agx16_initbm(uint8_t x[AGX16_INITBM_SIZE], uint32_t ctx, uint32_t parameter_id,
                  uint64_t pb_mgr, uint32_t target);
void agx16_render_barrier(uint8_t x[AGX16_RENDER_BARRIER_SIZE], uint64_t stamp_va, uint32_t wait,
                          uint32_t event, uint32_t own, uint32_t type);
/* ---- parameter buffer (aurora fw/buffer.rs, pools.rs, resources.rs PbRecordSet) ------------- */
#define AGX16_PB_PAGE_BYTES     0x8000ull
#define AGX16_PB_PAGES_PER_BLOCK 4u
#define AGX16_PB_BLOCK_BYTES    0x20000ull
#define AGX16_PB_MAX_BLOCKS     2048u
#define AGX16_PB_BLOCK_LIST_RECORDS 4096u
#define AGX16_PB_PAGE_LIST_SIZE 0x8000u
#define AGX16_PB_BLOCK_LIST_SIZE 0x8000u
#define AGX16_PB_MANAGER_SIZE   0xc0u
#define AGX16_PB_MANAGER_STRIDE 0x100u
#define AGX16_PB_SLOTS          20u
#define AGX16_PB_INITBM_OFF     (AGX16_PB_SLOTS * AGX16_PB_MANAGER_STRIDE) /* in the cached records */
#define AGX16_PB_CACHED_SIZE    (AGX16_PB_INITBM_OFF + 0x100u)
#define AGX16_PB_NC_SIZE        0x300u /* ring (block control) +0, counter +0x100, misc +0x200 */
#define AGX16_PB_HEAP_BLOCKS    512u   /* params.rs pb_heap_blocks(): 64 MiB */
#define AGX16_SCENE_LIST_SIZE   0x4000u
static inline uint32_t agx16_pb_page_record(uint64_t heap, uint32_t page)
{
   return (uint32_t)((heap + page * AGX16_PB_PAGE_BYTES - 0x1000000000ull) / AGX16_PB_PAGE_BYTES);
}
static inline uint32_t agx16_pb_block_record(uint64_t heap, uint32_t block)
{
   return (uint32_t)((heap + block * AGX16_PB_BLOCK_BYTES - 0x1000000000ull) / AGX16_PB_PAGE_BYTES);
}
/* PB blocks posted to a fresh epoch (params.rs pb_posted_blocks). */
static inline uint32_t agx16_pb_posted_blocks(uint32_t heap_blocks)
{
   return heap_blocks < 2048 ? heap_blocks : 2048;
}
/* A fresh M4 PB manager (V25G83 layout) sized to heap_blocks. */
void agx16_pb_manager_image(uint8_t m[AGX16_PB_MANAGER_SIZE], uint32_t id, uint64_t pages_fw,
                            uint64_t pages_gpu, uint64_t blocks_fw, uint64_t ring_fw,
                            uint64_t count_fw, uint32_t heap_blocks);

/* Extra fragment-end timestamp copies; returns the sequence length, or 0 if they don't fit. */
size_t agx16_append_fs_timestamp_copies(uint8_t w[AGX16_FS_WORK_SIZE], uint8_t *q, size_t q_len,
                                        const struct agx16_pass_refs *p, const uint64_t copies[8],
                                        uint8_t *scene, size_t scene_len);

#ifdef __cplusplus
}
#endif
#endif /* AGX16_RENDER_H */
