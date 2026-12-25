/* SPDX-License-Identifier: MIT */
/* WDK-free C11 port of public Linux drivers/gpu/drm/asahi/g18/fw/
 * (render.rs, render_command.rs, render_assembly.rs, parameter_buffer.rs,
 * scheduler.rs, compute_memory.rs) and g18/uapi/{application,application_runtime}.rs
 * (GPL-2.0-only OR MIT, MIT option). Pure encoders: no allocation, no I/O. */
#ifndef AGXW_G18_RENDER_H
#define AGXW_G18_RENDER_H

#include <stddef.h>
#include <stdint.h>

#include "agxw_agx3_render.h"
#include "agxw_agx3_sksm.h"
#include "agxw_agx3_translate.h"
#include "agxw_g18_uma.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_G18_TA_PROGRAM_COUNT 91u
#define AGXW_G18_3D_MAIN_COUNT 92u
#define AGXW_G18_3D_STORE_COUNT 17u
#define AGXW_G18_3D_RESUME_COUNT 24u
#define AGXW_G18_3D_LOAD_COUNT 12u

#define AGXW_G18_TA_COMMAND_BYTES 0x980u
#define AGXW_G18_3D_COMMAND_BYTES 0x2240u
#define AGXW_G18_TA_PROGRAM_OFFSET 0x60u
#define AGXW_G18_3D_MAIN_OFFSET 0xa0u
#define AGXW_G18_3D_STORE_OFFSET 0x7c0u
#define AGXW_G18_3D_RESUME_OFFSET 0xee0u
#define AGXW_G18_3D_LOAD_OFFSET 0x1600u
#define AGXW_G18_PROGRAM_AREA 0x700u
#define AGXW_G18_PROGRAM_CAPACITY (AGXW_G18_PROGRAM_AREA / 12u)

#define AGXW_G18_TA_SELECTOR 0u
#define AGXW_G18_3D_SELECTOR 1u
#define AGXW_G18_TA_QOS_CLASS 12u
#define AGXW_G18_3D_QOS_CLASS 24u
#define AGXW_G18_TA_DEP_TYPE 2u
#define AGXW_G18_3D_DEP_TYPE 3u

#define AGXW_G18_DEFLAKE_BYTES 0xc000u
#define AGXW_G18_AUX_BYTES 0x10000u

#define AGXW_G18_AUX_FB_FLAGS UINT64_C(0x30c000)
#define AGXW_G18_MAIN_TILE_FLAGS UINT64_C(0xc00000)
#define AGXW_G18_MSAA4_UTILE_CONFIG UINT64_C(0x6002)
#define AGXW_G18_MSAA2_UTILE_CONFIG UINT64_C(0xa001)
#define AGXW_G18_MSAA4_LOAD_TILE_FLAG UINT64_C(0x10000)
#define AGXW_G18_MSAA4_FRAGMENT_WORD UINT64_C(0xd0009)

#define AGXW_G18_PB_STATE_BYTES 0xc0u
#define AGXW_G18_PB_STATE_FIRMWARE_BYTES 0x90u
#define AGXW_G18_PB_ROW_BYTES 16u
#define AGXW_G18_PB_TABLE_ROWS 0x400u
#define AGXW_G18_PB_BLOCK_BYTES UINT64_C(0x80000)
#define AGXW_G18_PB_PAGE_BYTES UINT64_C(0x8000)
#define AGXW_G18_PB_PAGES_PER_BLOCK 16u
#define AGXW_G18_PB_CAPACITY 1650u
#define AGXW_G18_PB_MAX_BLOCKS (AGXW_G18_PB_CAPACITY - 1u)
#define AGXW_G18_PB_INITIAL_BLOCKS 8u
#define AGXW_G18_PB_GROW_BLOCKS 16u

#define AGXW_G18_SCHED_RECORD_COUNT 36u
#define AGXW_G18_SCHED_RECORD_STRIDE 0x100u
#define AGXW_G18_SCHED_RECORD_EXTENT 0xc8u
#define AGXW_G18_SCHED_RECORD_BYTES (AGXW_G18_SCHED_RECORD_COUNT * AGXW_G18_SCHED_RECORD_STRIDE)
#define AGXW_G18_SCHED_COUNTER_BYTES (AGXW_G18_SCHED_RECORD_COUNT * 4u)
#define AGXW_G18_SCHED_DEFAULT_THRESHOLD 80u

enum agxw_g18_render_status {
    AGXW_G18_RENDER_OK = 0,
    AGXW_G18_RENDER_ERR_M5 = -1,
    AGXW_G18_RENDER_ERR_LAYOUT = -2,
    AGXW_G18_RENDER_ERR_GEOMETRY = -3,
    AGXW_G18_RENDER_ERR_COMPACT = -4,
    AGXW_G18_RENDER_ERR_FEATURE = -5,
    AGXW_G18_RENDER_ERR_COMMAND = -6,
    AGXW_G18_RENDER_ERR_SKSM = -7,
    AGXW_G18_RENDER_ERR_PB = -8
};

struct agxw_g18_render_stage_controls {
    uint64_t resource_word;
    uint64_t address_windows[3];
    uint64_t work_key;
    uint64_t usc_statistics;
};

struct agxw_g18_render_controls {
    struct agxw_g18_render_stage_controls ta;
    struct agxw_g18_render_stage_controls fragment;
    uint64_t ta_tile_control;
    uint64_t ta_dispatch_control;
    uint64_t fragment_raster_control;
    uint64_t fragment_tile_flags;
    uint64_t fragment_tile_control;
    uint64_t fragment_control;
    uint64_t fragment_sample_control;
    uint64_t fragment_dispatch_control;
    uint64_t store_pipeline_2_bind;
    uint64_t store_pipeline_2;
    uint64_t partial_tile_flags;
    uint64_t ta_cluster_tilemap;
    uint64_t ta_cluster_layermeta;
    uint64_t ta_cluster_meta[4];
    uint64_t ta_cluster_control[3];
};

struct agxw_g18_program_ref {
    const struct agxw_g17_register_write *registers;
    size_t count;
    uint16_t rce_count;
    uint32_t command_offset;
};

struct agxw_g18_render_workspace {
    struct agxw_g17_register_write common_ta[AGXW_G17_TA_REGISTER_COUNT];
    struct agxw_g17_register_write common_frag[AGXW_G17_FRAGMENT_REGISTER_COUNT];
    struct agxw_g17_register_write common_store[AGXW_G17_PARTIAL_STORE_REGISTER_COUNT];
    struct agxw_g17_register_write common_resume[AGXW_G17_PARTIAL_RESUME_REGISTER_COUNT];
    struct agxw_g17_register_write common_load[AGXW_G17_PARTIAL_LOAD_REGISTER_COUNT];

    struct agxw_g17_register_write ta[AGXW_G18_TA_PROGRAM_COUNT];
    uint16_t ta_rce_count;
    uint32_t ta_offset;

    struct agxw_g17_register_write frag_main[AGXW_G18_3D_MAIN_COUNT];
    uint16_t frag_main_rce_count;
    uint32_t frag_main_offset;

    struct agxw_g17_register_write frag_store[AGXW_G18_3D_STORE_COUNT];
    uint16_t frag_store_rce_count;
    uint32_t frag_store_offset;

    struct agxw_g17_register_write frag_resume[AGXW_G18_3D_RESUME_COUNT];
    uint16_t frag_resume_rce_count;
    uint32_t frag_resume_offset;

    struct agxw_g17_register_write frag_load[AGXW_G18_3D_LOAD_COUNT];
    uint16_t frag_load_rce_count;
    uint32_t frag_load_offset;
};

struct agxw_g18_native_target_layout {
    uint64_t tilemap_bytes;
    uint64_t heapmeta_offset;
    uint64_t heapmeta_bytes;
    uint64_t target_bytes;
    uint64_t tpc_bytes;
    uint64_t deflake_bytes;
    uint64_t aux_bytes;
    uint64_t slice_sizes[8];
    uint64_t slice_offsets[8];
    uint64_t cluster_control[3];
};

struct agxw_g18_stage_completion {
    uint64_t stamp_addresses[2];
    uint32_t stamp;
    uint32_t queue_index;
    uint32_t ordinal;
    uint8_t has_wait;
    uint64_t completion;
    uint64_t key;
};

struct agxw_g18_ta_linked_3d {
    uint32_t queue_index;
    uint32_t stamp;
    uint8_t flag;
    uint64_t completion;
};

struct agxw_g18_ta_policy {
    uint32_t a6c0;
    uint8_t d1658;
    uint32_t d1198;
};

struct agxw_g18_extra_addresses {
    uint32_t count;
    uint64_t addresses[4];
    uint8_t policy;
};

struct agxw_g18_ta_command_fields {
    uint64_t sequence;
    struct agxw_g18_stage_completion completion;
    uint32_t pb_slot;
    uint32_t pm_1d4;
    uint64_t pb_state;
    uint64_t pm_scene;
    uint64_t pm_b8;
    uint32_t d12d0;
    uint32_t d12c0;
    uint64_t d12c8;
    uint64_t d11b8;
    uint64_t d11d8;
    struct agxw_g18_ta_linked_3d linked_3d;
    uint64_t d1068;
    uint64_t d1070;
    uint64_t d10f8;
    uint8_t d08a0;
    uint32_t d08a4;
    uint32_t d08a8;
    uint32_t d08ac;
    uint64_t d08b0;
    uint64_t ta_timestamp_end;
    uint64_t d1418[2];
    uint64_t d1428;
    uint64_t d1430;
    uint64_t uma_state;
    uint8_t d1474;
    uint8_t d11a4;
    uint8_t d11a7;
    struct agxw_g18_ta_policy policy;
    struct agxw_g18_extra_addresses extra;
};

struct agxw_g18_3d_command_fields {
    uint64_t sequence;
    struct agxw_g18_stage_completion completion;
    uint8_t pass;
    uint64_t d158;
    uint32_t d150;
    uint8_t d980_is_2;
    uint8_t d08cf;
    uint8_t dbbc;
    uint64_t pm_state;
    uint64_t pm_scene;
    uint64_t pm_b8;
    uint64_t d08d8;
    uint64_t d08f0;
    uint32_t d08f8;
    uint32_t d0900;
    uint32_t d0908;
    uint64_t d0910[2];
    uint64_t d0920;
    uint32_t d0930;
    uint64_t d04e0;
    uint64_t d04e8;
    uint64_t d04f0;
    uint64_t d0510;
    uint64_t d0518[23][2];
    uint64_t d0690;
    uint64_t d0698;
    uint64_t d06a0[2];
    uint64_t d06b0;
    uint64_t d06b8[2];
    uint64_t d06d8;
    uint64_t d06f0;
    uint64_t d06f8;
    uint64_t d0708;
    uint64_t d0728;
    uint64_t d0730;
    uint64_t d0750;
    uint64_t d0758;
    uint64_t d0770[2];
    uint64_t d0780[2];
    uint64_t d0790[2];
    uint64_t d07b0[2];
    uint64_t d07c0;
    uint32_t d07c8;
    uint64_t d07cc;
    uint32_t d07d4;
    uint64_t d07d8;
    uint64_t d07e8;
    uint32_t d07f8;
    uint32_t d04d0;
    uint8_t d08c4;
    uint32_t dc98;
    uint8_t dc9c;
    uint8_t d08a0;
    uint32_t d08a4;
    uint32_t d08a8;
    uint32_t d08ac;
    uint64_t dad0[2];
    uint64_t dae0;
    uint64_t dae8;
    uint64_t uma_state;
    uint64_t d08b0[2];
    uint8_t d08c5_flags[4];
    uint8_t d08cd;
    struct agxw_g18_extra_addresses extra;
};

struct agxw_g18_render_command_inputs {
    uint32_t context_id;
    uint64_t scheduler_record;
    struct agxw_g18_ta_command_fields ta;
    struct agxw_g18_3d_command_fields fragment;
};

struct agxw_g18_pm_config {
    uint32_t pm_148;
    uint64_t pm_138;
    uint32_t pm_1d8;
    uint64_t pm_70;
    uint64_t pm_c0;
    uint64_t pm_c8;
    uint32_t pm_154;
    uint32_t pm_15c;
    uint32_t pm_1d4;
};

struct agxw_g18_pb_state_inputs {
    struct agxw_g18_pm_config config;
    uint64_t page_list_firmware;
    uint64_t page_list_gpu;
    uint32_t page_list_bytes;
    uint64_t counter_gpu;
    uint64_t discard_gpu;
    uint32_t slot;
    uint32_t start_block;
    uint32_t end_block;
};

struct agxw_g18_compute_channel_layout {
    uint32_t clusters;
    uint32_t width;
    uint64_t operand_bytes;
    uint64_t control_bytes;
    uint64_t tail_bytes;
    uint64_t allocation_bytes;
};

struct agxw_g18_compute_channel_pointers {
    uint64_t operands[2];
    uint64_t control;
    uint64_t tail;
};

struct agxw_g18_application_render {
    struct agxw_g17_render_parameters parameters;
    struct agxw_g18_render_controls controls;
    uint64_t vdm_base;
    uint32_t flags;
    uint8_t samples;
    uint8_t stencil_stripped;
    uint8_t has_scratch;
    struct agxw_g18_render_scratch_selection scratch;
};

/* ---- Render geometry & register lowering ---- */

int agxw_g18_msaa2(const struct agxw_g17_render_parameters *p);
int agxw_g18_msaa4(const struct agxw_g17_render_parameters *p);
int agxw_g18_multisample(const struct agxw_g17_render_parameters *p);
uint32_t agxw_g18_sample_count(const struct agxw_g17_render_parameters *p);
uint32_t agxw_g18_macro_size(const struct agxw_g17_render_parameters *p);
int agxw_g18_merge_coefficient(uint32_t dimension, uint32_t *out_bits);

void agxw_g18_default_controls(const struct agxw_g17_render_parameters *p,
                               struct agxw_g18_render_controls *out);

int agxw_g18_build_ta_program(struct agxw_g18_render_workspace *ws,
                              const struct agxw_g17_render_parameters *p,
                              const struct agxw_g18_render_controls *c);

int agxw_g18_build_fragment_programs(struct agxw_g18_render_workspace *ws,
                                     const struct agxw_g17_render_parameters *p,
                                     const struct agxw_g18_render_controls *c);

int agxw_g18_native_target_layout_layers(uint32_t width, uint32_t height, uint16_t layers,
                                         uint32_t kind, uint8_t utile_w, uint8_t utile_h,
                                         struct agxw_g18_native_target_layout *out);

int agxw_g18_initialize_deflake(uint8_t *page, size_t page_len, uint32_t width, uint32_t height);

/* ---- Render command serialization ---- */

int agxw_g18_hardware_stamp(uint32_t stamp, uint32_t entries, uint64_t generation, uint64_t base,
                            uint64_t *out);

int agxw_g18_encode_ta_command(uint8_t out[AGXW_G18_TA_COMMAND_BYTES], uint64_t low_alias,
                               const struct agxw_g18_render_command_inputs *inputs,
                               const struct agxw_g18_render_workspace *ws,
                               struct agxw_g17_sksm_rce out_rce[4]);

int agxw_g18_encode_3d_command(uint8_t out[AGXW_G18_3D_COMMAND_BYTES], uint64_t low_alias,
                               const struct agxw_g18_render_command_inputs *inputs,
                               const struct agxw_g18_render_workspace *ws,
                               struct agxw_g17_sksm_rce out_rce[4]);

/* ---- Parameter buffer, scheduler & compute channel layout ---- */

uint32_t agxw_g18_pb_page_count(const struct agxw_g18_pm_config *c);
void agxw_g18_encode_pb_state(uint8_t out[AGXW_G18_PB_STATE_BYTES],
                              const struct agxw_g18_pb_state_inputs *p, int load);
int agxw_g18_pb_page_list(uint8_t *out, size_t out_len, const struct agxw_g18_pm_config *c,
                          const uint32_t *page_bases, size_t bases_len,
                          uint32_t start, uint32_t end, size_t *out_entries);
void agxw_g18_pb_row(uint64_t page_list_gpu, uint32_t page_count, const uint32_t ring_words[4],
                     const uint8_t old_row[AGXW_G18_PB_ROW_BYTES],
                     uint8_t out_row[AGXW_G18_PB_ROW_BYTES]);
int agxw_g18_pb_row_address_valid(uint64_t page_list_gpu);
int agxw_g18_pb_row_decoded_address(const uint8_t row[AGXW_G18_PB_ROW_BYTES], uint64_t *out_va);

int agxw_g18_scheduler_init_records(uint8_t *out, size_t out_len, uint64_t counter_base);
int agxw_g18_scheduler_prepare_record(uint8_t out[AGXW_G18_SCHED_RECORD_STRIDE],
                                      uint64_t submitted_counter, uint32_t sequence,
                                      uint32_t fallback_threshold, uint32_t override_threshold,
                                      uint32_t cap);

int agxw_g18_compute_channel_layout_new(uint32_t clusters, uint32_t width,
                                        struct agxw_g18_compute_channel_layout *out);
int agxw_g18_compute_channel_bind(const struct agxw_g18_compute_channel_layout *layout,
                                  uint64_t base, struct agxw_g18_compute_channel_pointers *out);

/* ---- Application render translation (UAPI -> G18 parameters/controls/inputs) ---- */

int agxw_g18_translate_render(const uint8_t *payload, size_t bytes,
                              const struct agxw_g17_attachment_list *vertex_attachments,
                              const struct agxw_g17_attachment_list *fragment_attachments,
                              const struct agxw_g17_translate_space *space,
                              uint64_t scratch_capacity_bytes, uint32_t scratch_capacity_chunks,
                              struct agxw_g18_application_render *out);

void agxw_g18_application_build_inputs(struct agxw_g17_render_parameters *p,
                                       struct agxw_g18_render_controls *c,
                                       const struct agxw_g18_native_target_layout *native_plan,
                                       uint32_t context_id, uint32_t generation,
                                       uint64_t signals_base, uint64_t scheduler_record,
                                       uint64_t pb_state, uint64_t pm_scene, uint64_t pm_b8,
                                       uint32_t pb_slot, uint64_t uma_state,
                                       struct agxw_g18_render_command_inputs *out);

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G18_RENDER_H */
