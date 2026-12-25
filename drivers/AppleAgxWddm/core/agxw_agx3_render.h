/* SPDX-License-Identifier: MIT */
/* WDK-free C11 port of public Linux drivers/gpu/drm/asahi/m5/render_desc.rs,
 * render.rs and render_target.rs at e50ba38b24140fc0751b811ea093c8f843bcec76
 * (render_desc.rs and render_target.rs are GPL-2.0-only OR MIT; render.rs is
 * MIT). This port uses the MIT option. Pure encoders: no allocation, no I/O,
 * no hardware access. Byte equality with the unchanged Rust is proven by
 * integration/agx-wddm-g17-encoders/run.py. */
#ifndef AGXW_G17_RENDER_H
#define AGXW_G17_RENDER_H

#include <stddef.h>
#include <stdint.h>

/* render_desc.rs */
#define AGXW_G17_DESC_TA_REGISTER_COUNT 73u
#define AGXW_G17_DESC_FRAGMENT_REGISTER_COUNT 89u
#define AGXW_G17_DESC_PARTIAL_STORE_REGISTER_COUNT 16u
#define AGXW_G17_DESC_PARTIAL_RESUME_REGISTER_COUNT 23u
#define AGXW_G17_DESC_PARTIAL_LOAD_REGISTER_COUNT 10u
#define AGXW_G17_REGISTER_BYTES 12u
#define AGXW_G17_TA_DESCRIPTOR_SIZE 0x9c0u
#define AGXW_G17_FRAGMENT_DESCRIPTOR_SIZE 0x2240u
#define AGXW_G17_P_EOT_RESOURCE_SPEC UINT64_C(0x8)
#define AGXW_G17_P_LOAD_RESOURCE_SPEC UINT64_C(0x0007800000000040)
#define AGXW_G17_P_SOURCE_BG_PIPELINE UINT64_C(0x0000010001990240)
#define AGXW_G17_P_SOURCE_EOT_PIPELINE UINT64_C(0x0000010001990640)

/* render.rs (M5 & G17P) */
#define AGXW_G17_TA_REGISTER_COUNT 82u
#define AGXW_G17_G17P_TA_REGISTER_COUNT 76u
#define AGXW_G17_FRAGMENT_REGISTER_COUNT 90u
#define AGXW_G17_PARTIAL_STORE_REGISTER_COUNT 18u
#define AGXW_G17_G17P_PARTIAL_STORE_REGISTER_COUNT 16u
#define AGXW_G17_PARTIAL_RESUME_REGISTER_COUNT 25u
#define AGXW_G17_G17P_PARTIAL_RESUME_REGISTER_COUNT 23u
#define AGXW_G17_PARTIAL_LOAD_REGISTER_COUNT 12u
#define AGXW_G17_G17P_PARTIAL_LOAD_REGISTER_COUNT 10u

/* render_target.rs */
#define AGXW_G17_TARGET_PAGE_BYTES 0x4000u
#define AGXW_G17_TARGET_AUX_BYTES 0x8000u

/* Status codes. 0 is success. 1..8 are render_desc.rs RenderBuildError
 * (render.rs reports them as M5RenderBuildError::Common(..)); 16..22 are the
 * other M5RenderBuildError variants; 32 is render_target.rs's None. */
enum agxw_g17_render_status
{
    AGXW_G17_RENDER_OK = 0,
    AGXW_G17_RENDER_ZERO_DIMENSIONS = 1,
    AGXW_G17_RENDER_LAYER_COUNT_OUT_OF_RANGE = 2,
    AGXW_G17_RENDER_UTILE_DIMENSIONS = 3,
    AGXW_G17_RENDER_ADDRESS_BEFORE_CONTEXT = 4,
    AGXW_G17_RENDER_USER_ADDRESS_OUT_OF_RANGE = 5,
    AGXW_G17_RENDER_VDM_ADDRESS_OUT_OF_RANGE = 6,
    AGXW_G17_RENDER_BUFFER_TOO_SMALL = 7,
    AGXW_G17_RENDER_ARITHMETIC_OVERFLOW = 8,
    AGXW_G17_RENDER_SHARED_REGISTER_LAYOUT = 16,
    AGXW_G17_RENDER_TILE_COUNT_OUT_OF_RANGE = 17,
    AGXW_G17_RENDER_OVERLAPPING_TILE_FLAGS = 18,
    AGXW_G17_RENDER_DISPATCH_BIT_ALREADY_SET = 19,
    AGXW_G17_RENDER_INVALID_CONTEXT = 20,
    AGXW_G17_RENDER_OWNERSHIP_MISMATCH = 21,
    AGXW_G17_RENDER_INVALID_USC_STATE = 22,
    AGXW_G17_RENDER_TARGET_REFUSED = 32
};

struct agxw_g17_register_write
{
    uint32_t number;
    uint64_t value;
};

/* G17pRenderParameters, same 73 fields in the same order. Flags are 0/1
 * (any nonzero value is encoded as Rust `true`). */
struct agxw_g17_render_parameters
{
    uint32_t width;
    uint32_t height;
    uint64_t context_base;
    uint8_t context_generation;
    uint64_t tilemap;
    uint64_t layermeta;
    uint64_t heapmeta;
    uint64_t tpc;
    uint64_t tpc_size;
    uint64_t deflake_1;
    uint64_t deflake_2;
    uint64_t deflake_3;
    uint64_t encoder;
    uint64_t ta_status;
    uint64_t fragment_status;
    uint64_t store_pipeline_bind;
    uint64_t store_pipeline;
    uint64_t load_pipeline_bind;
    uint64_t load_pipeline;
    uint64_t partial_store_pipeline_bind;
    uint64_t partial_store_pipeline;
    uint64_t partial_load_pipeline_bind;
    uint64_t partial_load_pipeline;
    uint64_t scissor_array;
    uint64_t depth_bias_array;
    uint64_t aux_fb;
    uint64_t occlusion_query_base;
    uint64_t depth_buffer;
    uint64_t stencil_buffer;
    uint64_t depth_aux_buffer;
    uint64_t stencil_aux_buffer;
    uint64_t depth_stride;
    uint64_t stencil_stride;
    uint64_t depth_aux_stride;
    uint64_t stencil_aux_stride;
    uint32_t depth_clear_value_bits;
    uint32_t stencil_clear_value;
    uint64_t depth_flags;
    uint64_t partial_depth_flags;
    uint64_t depth_dimensions;
    uint32_t merge_upper_x_bits;
    uint32_t merge_upper_y_bits;
    uint16_t layers;
    uint8_t utile_width;
    uint8_t utile_height;
    uint64_t utile_config;
    uint64_t multisample_control;
    uint64_t ppp_control;
    uint64_t tib_blocks;
    uint64_t tile_config;
    uint64_t aux_fb_flags;
    uint64_t aux_fb_page_count;
    uint64_t cycle;
    uint64_t record_index;
    uint64_t lifecycle;
    uint64_t fragment_lifecycle;
    uint64_t sampler_array;
    uint32_t sampler_count;
    uint8_t process_empty_tiles;
    uint64_t ta_timestamp_start;
    uint64_t ta_timestamp_end;
    uint64_t fragment_timestamp_start;
    uint64_t fragment_timestamp_end;
    uint8_t absolute_pointers;
    uint64_t bg_resource_prefix;
    uint8_t native_pm_bytes;
    uint32_t ta_hardware_buffer_id;
    uint32_t usc_flist_hardware_buffer_id;
    uint32_t native_ta_registers;
    uint32_t gpc_perf_state_map;
    uint32_t gpc_perf_state_map_low;
    uint32_t gpc_perf_state_control;
    uint64_t parameter_buffer;
};

/* RenderDescriptorObjects */
struct agxw_g17_descriptor_objects
{
    uint64_t record_a;
    uint64_t shared;
    uint64_t record_b;
    uint64_t zero;
};

/* RenderDescriptorMetadata */
struct agxw_g17_descriptor_metadata
{
    uint32_t context_id;
    uint64_t submission_ordinal;
    uint32_t command_buffer_state_word;
    uint32_t ta_hardware_buffer_id;
    uint64_t submit_sequence;
};

/* G17pFragmentRegisters: four borrowed register programs. */
struct agxw_g17_fragment_programs
{
    const struct agxw_g17_register_write *main;
    size_t main_count;
    const struct agxw_g17_register_write *store;
    size_t store_count;
    const struct agxw_g17_register_write *resume;
    size_t resume_count;
    const struct agxw_g17_register_write *load;
    size_t load_count;
};

/* M5RenderStageControls */
struct agxw_g17_stage_controls
{
    uint64_t resource_flags;
    uint64_t resource_control;
    uint32_t ptc_max;
    uint64_t work_key;
};

/* M5RenderControls */
struct agxw_g17_render_controls
{
    struct agxw_g17_stage_controls ta;
    struct agxw_g17_stage_controls fragment;
    uint64_t ta_tile_control;
    uint64_t ta_dispatch_control;
    uint64_t fragment_raster_control;
    uint64_t fragment_tile_flags;
    uint64_t store_pipeline_2_bind;
    uint64_t store_pipeline_2;
    uint64_t partial_store_pipeline_2_bind;
    uint64_t partial_store_pipeline_2;
    uint64_t partial_tile_flags;
    /* Multi-SoC extensions (zero preserves J813 G17G 1-cluster M5 behavior):
     *   g17p_regs:    nonzero for T8140 A18 Pro G17P HAL200 register layout
     *   num_clusters: GPU cluster count (>4 adds 0x9c topology dispatch term) */
    uint32_t g17p_regs;
    uint32_t num_clusters;
};

/* M5RenderUscState */
struct agxw_g17_usc_state
{
    uint64_t control;
    uint64_t required_bytes;
    uint64_t allocated_bytes;
    uint64_t statistics;
};

/* M5RenderTargetLayout (usize fields; 64-bit like aarch64 Linux/Windows). */
struct agxw_g17_target_layout
{
    uint64_t tilemap_bytes;
    uint64_t layermeta_offset;
    uint64_t heapmeta_offset;
    uint64_t heapmeta_bytes;
    uint64_t target_bytes;
    uint64_t tpc_bytes;
};

/* ---- render_desc.rs (G17P common layer) ---- */

/* G17pRenderParameters::source_rsrc8(). */
void agxw_g17_source_rsrc8(struct agxw_g17_render_parameters *p);

/* build_ta_registers / build_fragment_registers (work keys 0x100 / 0x101).
 * On any refusal `out` is left unchanged. */
int agxw_g17_desc_build_ta_registers(
    const struct agxw_g17_render_parameters *p,
    struct agxw_g17_register_write out[AGXW_G17_DESC_TA_REGISTER_COUNT]);
int agxw_g17_desc_build_fragment_registers(
    const struct agxw_g17_render_parameters *p,
    struct agxw_g17_register_write out[AGXW_G17_DESC_FRAGMENT_REGISTER_COUNT]);
void agxw_g17_desc_partial_store_registers(
    const struct agxw_g17_render_parameters *p,
    struct agxw_g17_register_write out[AGXW_G17_DESC_PARTIAL_STORE_REGISTER_COUNT]);
void agxw_g17_desc_partial_resume_registers(
    const struct agxw_g17_render_parameters *p,
    struct agxw_g17_register_write out[AGXW_G17_DESC_PARTIAL_RESUME_REGISTER_COUNT]);
void agxw_g17_desc_partial_load_registers(
    const struct agxw_g17_render_parameters *p,
    struct agxw_g17_register_write out[AGXW_G17_DESC_PARTIAL_LOAD_REGISTER_COUNT]);

/* build_ta_descriptor_base / build_fragment_descriptor_base. raw_len is the
 * caller buffer length; only the first 0x9c0 / 0x2240 bytes are written.
 * Exactly like Rust, a refused deflake address (TA) or geometry (fragment)
 * is reported after the record was zero-filled; every other refusal leaves
 * raw unchanged. A TA sampler_count of UINT32_MAX and a fragment main
 * program of 1 or 2 registers wrap (kernel Rust with overflow checks
 * panics there). */
int agxw_g17_desc_build_ta_descriptor_base(
    const struct agxw_g17_render_parameters *p,
    const struct agxw_g17_descriptor_objects *objects,
    const struct agxw_g17_descriptor_metadata *metadata,
    const struct agxw_g17_register_write *registers, size_t register_count,
    uint8_t *raw, size_t raw_len);
int agxw_g17_desc_build_fragment_descriptor_base(
    const struct agxw_g17_render_parameters *p,
    const struct agxw_g17_descriptor_objects *objects,
    const struct agxw_g17_descriptor_metadata *metadata,
    const struct agxw_g17_fragment_programs *programs,
    uint8_t *raw, size_t raw_len);

/* ---- render.rs (M5 layer) ---- */

int agxw_g17_parameter_buffer_metrics_record(uint64_t scene_metrics, uint64_t *record);
int agxw_g17_initial_parameter_buffer_descriptor(uint64_t page_list, uint32_t page_count,
                                                 uint32_t descriptor[4]);
/* Validates both stages before writing either; writes USC control, required
 * bytes and statistics at TA +0x934/+0x93d/+0x945 and fragment
 * +0x21ce/+0x21d7/+0x21df. */
int agxw_g17_apply_usc_submission_state(uint8_t *ta, size_t ta_len, uint8_t *fragment,
                                        size_t fragment_len,
                                        const struct agxw_g17_usc_state *ta_state,
                                        const struct agxw_g17_usc_state *fragment_state);
int agxw_g17_build_ta_registers(const struct agxw_g17_render_parameters *p,
                                const struct agxw_g17_render_controls *controls,
                                struct agxw_g17_register_write out[AGXW_G17_TA_REGISTER_COUNT]);
int agxw_g17_build_fragment_registers(
    const struct agxw_g17_render_parameters *p, const struct agxw_g17_render_controls *controls,
    struct agxw_g17_register_write out[AGXW_G17_FRAGMENT_REGISTER_COUNT]);
int agxw_g17_build_partial_store_registers(
    const struct agxw_g17_render_parameters *p, const struct agxw_g17_render_controls *controls,
    struct agxw_g17_register_write out[AGXW_G17_PARTIAL_STORE_REGISTER_COUNT]);
int agxw_g17_build_partial_resume_registers(
    const struct agxw_g17_render_parameters *p, const struct agxw_g17_render_controls *controls,
    struct agxw_g17_register_write out[AGXW_G17_PARTIAL_RESUME_REGISTER_COUNT]);
int agxw_g17_build_partial_load_registers(
    const struct agxw_g17_render_parameters *p, const struct agxw_g17_render_controls *controls,
    struct agxw_g17_register_write out[AGXW_G17_PARTIAL_LOAD_REGISTER_COUNT]);
/* The complete M5 TA (0x9c0) and fragment (0x2240) records with all register
 * programs; low_alias is the record's lower-root GPU address. Every refusal
 * leaves raw unchanged. Stack use is a few KiB (register arrays). */
int agxw_g17_build_ta_descriptor_base(const struct agxw_g17_render_parameters *p,
                                      const struct agxw_g17_render_controls *controls,
                                      const struct agxw_g17_descriptor_objects *objects,
                                      const struct agxw_g17_descriptor_metadata *metadata,
                                      uint64_t low_alias, uint8_t *raw, size_t raw_len);
int agxw_g17_build_fragment_descriptor_base(const struct agxw_g17_render_parameters *p,
                                            const struct agxw_g17_render_controls *controls,
                                            const struct agxw_g17_descriptor_objects *objects,
                                            const struct agxw_g17_descriptor_metadata *metadata,
                                            uint64_t low_alias, uint8_t *raw, size_t raw_len);

/* ---- render_target.rs ---- */

/* M5RenderTargetLayout::new; AGXW_G17_RENDER_TARGET_REFUSED for None. */
int agxw_g17_render_target_layout(uint32_t width, uint32_t height, uint16_t layers,
                                  uint8_t utile_width, uint8_t utile_height, uint32_t clusters,
                                  struct agxw_g17_target_layout *layout);
/* initialize_deflake; page_len must be a positive multiple of 0x4000. Refusal leaves page unchanged. */
int agxw_g17_initialize_deflake(uint8_t *page, size_t page_len, uint32_t width, uint32_t height);
/* Tiler context store offsets (Linux g17/fw/m5/render_registers.rs ContextStore::of(N)). */
void agxw_g17_context_store_offsets(uint32_t clusters, uint32_t *aux_off,
                                    uint32_t *stream_off, uint32_t *extent);

#endif
