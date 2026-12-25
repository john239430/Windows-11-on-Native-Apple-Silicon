/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_RENDER_WORK_H
#define NTASI_AGX_RENDER_WORK_H

/*
 * Byte-exact T6020/G14X firmware-13.5 render materialization helpers.
 * Layouts and values mirror Linux Asahi commit
 * 030248d39b401c94695c9f7df2fed630d35120cd fw/{vertex,fragment,job,
 * microseq}.rs, buffer.rs, and queue/render.rs. Allocation, cache
 * maintenance, ring publication, and doorbells remain KMD transactions.
 */

#include "agx_submit_plan.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NTASI_AGX_G14X_VERTEX_WORK_SIZE 0x8f4u
#define NTASI_AGX_G14X_VERTEX_MICROSEQ_SIZE 0x220u
#define NTASI_AGX_G14X_VERTEX_MICROSEQ_TS_SIZE 0x298u
#define NTASI_AGX_G14X_VERTEX_REGISTER_COUNT 57u
#define NTASI_AGX_G14X_FRAGMENT_WORK_SIZE 0xc44u
#define NTASI_AGX_G14X_FRAGMENT_MICROSEQ_SIZE 0x270u
#define NTASI_AGX_G14X_FRAGMENT_MICROSEQ_TS_SIZE 0x2e8u
#define NTASI_AGX_G14X_FRAGMENT_REGISTER_COUNT 67u
#define NTASI_AGX_G14X_INIT_BUFFER_SIZE 0x20u

/* G13 fw 13.5, fw/{vertex,fragment}.rs G < G14X. Sizes from the repr(C)
 * probe over the version-selected field lists. */
#define NTASI_AGX_G13_VERTEX_WORK_SIZE 0x608u
#define NTASI_AGX_G13_VERTEX_MICROSEQ_SIZE 0x218u
#define NTASI_AGX_G13_VERTEX_MICROSEQ_TS_SIZE 0x290u
#define NTASI_AGX_G13_FRAGMENT_WORK_SIZE 0x96cu
#define NTASI_AGX_G13_FRAGMENT_MICROSEQ_SIZE 0x268u
#define NTASI_AGX_G13_FRAGMENT_MICROSEQ_TS_SIZE 0x2e0u
#define NTASI_AGX_G13_SCENE_SIZE 0x48u
#define NTASI_AGX_T6000_RENDER_PREEMPT3_UNIT_SIZE 0x20u
#define NTASI_AGX_T6000_RENDER_PREEMPT_UNIT_SIZE \
    (NTASI_AGX_T6020_RENDER_PREEMPT1_UNIT_SIZE + \
     NTASI_AGX_T6020_RENDER_PREEMPT2_UNIT_SIZE + \
     NTASI_AGX_T6000_RENDER_PREEMPT3_UNIT_SIZE)

#define NTASI_AGX_T6020_RENDER_PREEMPT1_UNIT_SIZE 0x540u
#define NTASI_AGX_T6020_RENDER_PREEMPT2_UNIT_SIZE 0x280u
#define NTASI_AGX_T6020_RENDER_PREEMPT3_UNIT_SIZE 0x040u
#define NTASI_AGX_T6020_RENDER_CLUSTER_ALLOCATION_COUNT 3u
#define NTASI_AGX_T6020_RENDER_PREEMPT1_SIZE \
    (NTASI_AGX_T6020_RENDER_PREEMPT1_UNIT_SIZE * \
     NTASI_AGX_T6020_RENDER_CLUSTER_ALLOCATION_COUNT)
#define NTASI_AGX_T6020_RENDER_PREEMPT2_SIZE \
    (NTASI_AGX_T6020_RENDER_PREEMPT2_UNIT_SIZE * \
     NTASI_AGX_T6020_RENDER_CLUSTER_ALLOCATION_COUNT)
#define NTASI_AGX_T6020_RENDER_PREEMPT3_SIZE \
    (NTASI_AGX_T6020_RENDER_PREEMPT3_UNIT_SIZE * \
     NTASI_AGX_T6020_RENDER_CLUSTER_ALLOCATION_COUNT)
#define NTASI_AGX_T6020_RENDER_PREEMPT_SIZE \
    (NTASI_AGX_T6020_RENDER_PREEMPT1_SIZE + \
     NTASI_AGX_T6020_RENDER_PREEMPT2_SIZE + \
     NTASI_AGX_T6020_RENDER_PREEMPT3_SIZE)

/* RunVertex V13_5/G14X offsets, independently checked with a repr(C)
 * Rust layout probe using packed(1) firmware pointer/U64 wrappers. */
#define NTASI_AGX_G14X_VTX_NOTIFIER 0x014u
#define NTASI_AGX_G14X_VTX_REGISTERS 0x040u
#define NTASI_AGX_G14X_VTX_TPC 0x750u
#define NTASI_AGX_G14X_VTX_MICROSEQUENCE 0x760u
#define NTASI_AGX_G14X_VTX_JOB_PARAMS2 0x77cu
#define NTASI_AGX_G14X_VTX_ENCODER_PARAMS 0x81cu
#define NTASI_AGX_G14X_VTX_USES_SCRATCH 0x854u
#define NTASI_AGX_G14X_VTX_JOB_META 0x858u
#define NTASI_AGX_G14X_VTX_COMMAND_TIME 0x8a0u
#define NTASI_AGX_G14X_VTX_TIMESTAMP_POINTERS 0x8a8u
#define NTASI_AGX_G14X_VTX_USER_TIMESTAMP_POINTERS 0x8b8u
#define NTASI_AGX_G14X_VTX_CLIENT_SEQUENCE 0x8c8u
#define NTASI_AGX_G14X_VTX_UNK_TS 0x8d1u

/* RunFragment V13_5/G14X offsets from the same independent layout probe. */
#define NTASI_AGX_G14X_FRG_MICROSEQUENCE 0x014u
#define NTASI_AGX_G14X_FRG_NOTIFIER 0x020u
#define NTASI_AGX_G14X_FRG_REGISTERS 0x080u
#define NTASI_AGX_G14X_FRG_JOB_PARAMS3 0x790u
#define NTASI_AGX_G14X_FRG_UNK_758_FLAG 0xa48u
#define NTASI_AGX_G14X_FRG_BUSY_FLAG 0xb60u
#define NTASI_AGX_G14X_FRG_OVERFLOW_COUNT 0xb64u
#define NTASI_AGX_G14X_FRG_ENCODER_PARAMS 0xb6cu
#define NTASI_AGX_G14X_FRG_JOB_META 0xba8u
#define NTASI_AGX_G14X_FRG_UNK_POINTEE 0xba0u
#define NTASI_AGX_G14X_FRG_COMMAND_TIME 0xbf0u
#define NTASI_AGX_G14X_FRG_TIMESTAMP_POINTERS 0xbf8u
#define NTASI_AGX_G14X_FRG_USER_TIMESTAMP_POINTERS 0xc08u
#define NTASI_AGX_G14X_FRG_CLIENT_SEQUENCE 0xc18u
#define NTASI_AGX_G14X_FRG_UNK_TS 0xc21u

/* RunVertex V13_5/G13. */
#define NTASI_AGX_G13_VTX_NOTIFIER 0x014u
#define NTASI_AGX_G13_VTX_JOB_PARAMS1 0x040u
#define NTASI_AGX_G13_VTX_TILING_PARAMS 0x3c4u
#define NTASI_AGX_G13_VTX_TPC 0x464u
#define NTASI_AGX_G13_VTX_MICROSEQUENCE 0x474u
#define NTASI_AGX_G13_VTX_FRAGMENT_STAMP_SLOT 0x480u
#define NTASI_AGX_G13_VTX_FRAGMENT_STAMP_VALUE 0x484u
#define NTASI_AGX_G13_VTX_UNK_POINTEE 0x488u
#define NTASI_AGX_G13_VTX_JOB_PARAMS2 0x490u
#define NTASI_AGX_G13_VTX_ENCODER_PARAMS 0x530u
#define NTASI_AGX_G13_VTX_USES_SCRATCH 0x568u
#define NTASI_AGX_G13_VTX_JOB_META 0x56cu
#define NTASI_AGX_G13_VTX_COMMAND_TIME 0x5b4u
#define NTASI_AGX_G13_VTX_TIMESTAMP_POINTERS 0x5bcu
#define NTASI_AGX_G13_VTX_USER_TIMESTAMP_POINTERS 0x5ccu
#define NTASI_AGX_G13_VTX_CLIENT_SEQUENCE 0x5dcu
#define NTASI_AGX_G13_VTX_UNK_BUF_0 0x59cu
#define NTASI_AGX_G13_VTX_UNK_TS 0x5e5u

/* RunFragment V13_5/G13. */
#define NTASI_AGX_G13_FRG_MICROSEQUENCE 0x014u
#define NTASI_AGX_G13_FRG_NOTIFIER 0x020u
#define NTASI_AGX_G13_FRG_JOB_PARAMS1 0x080u
#define NTASI_AGX_G13_FRG_JOB_PARAMS2 0x3c8u
#define NTASI_AGX_G13_FRG_JOB_PARAMS3 0x4b8u
#define NTASI_AGX_G13_FRG_UNK_758_FLAG 0x770u
#define NTASI_AGX_G13_FRG_BUSY_FLAG 0x888u
#define NTASI_AGX_G13_FRG_OVERFLOW_COUNT 0x88cu
#define NTASI_AGX_G13_FRG_UNK_878 0x890u
#define NTASI_AGX_G13_FRG_UNK_POINTEE 0x8c8u
#define NTASI_AGX_G13_FRG_ENCODER_PARAMS 0x894u
#define NTASI_AGX_G13_FRG_PROCESS_EMPTY_TILES 0x8bcu
#define NTASI_AGX_G13_FRG_NO_CLEAR_PIPELINE_TEXTURES 0x8c0u
#define NTASI_AGX_G13_FRG_JOB_META 0x8d0u
#define NTASI_AGX_G13_FRG_COMMAND_TIME 0x918u
#define NTASI_AGX_G13_FRG_TIMESTAMP_POINTERS 0x920u
#define NTASI_AGX_G13_FRG_USER_TIMESTAMP_POINTERS 0x930u
#define NTASI_AGX_G13_FRG_CLIENT_SEQUENCE 0x940u
#define NTASI_AGX_G13_FRG_UNK_BUF_0 0x900u
#define NTASI_AGX_G13_FRG_UNK_TS 0x949u

enum ntasi_agx_render_work_status {
    NTASI_AGX_RENDER_WORK_OK = 0,
    NTASI_AGX_RENDER_WORK_ERR_ARGUMENT = -1,
    NTASI_AGX_RENDER_WORK_ERR_RANGE = -2,
    NTASI_AGX_RENDER_WORK_ERR_OVERLAP = -3,
    NTASI_AGX_RENDER_WORK_ERR_STREAM = -4,
    NTASI_AGX_RENDER_WORK_ERR_OVERFLOW = -5,
};

struct ntasi_agx_g14x_render_tile_info {
    uint32_t measured_clusters;
    uint32_t effective_clusters;
    bool clustering;
    uint32_t tiles_x;
    uint32_t tiles_y;
    uint32_t tiles;
    uint32_t tiles_per_mtile_x;
    uint32_t tiles_per_mtile_y;
    uint32_t utiles_per_mtile_x;
    uint32_t utiles_per_mtile_y;
    uint64_t tilemap_size;
    uint64_t tpc_size;
    uint64_t tpc_allocation_size;
    uint64_t heapmeta_size;
    uint64_t cluster_tilemaps_size;
    uint64_t cluster_meta_size;
    uint32_t cluster_meta1_offset;
    uint32_t cluster_meta2_offset;
    uint32_t cluster_meta3_offset;
    uint32_t cluster_meta4_offset;
    uint32_t meta1_layer_stride;
    uint32_t meta1_blocks;
    uint32_t layermeta_size;
    uint32_t min_tvb_blocks;
    uint32_t rgn_size;
    uint32_t ppp_ctrl;
    uint16_t x_max;
    uint16_t y_max;
    uint32_t te_screen;
    uint32_t te_mtile1;
    uint32_t te_mtile2;
    uint32_t tiles_per_mtile;
    uint32_t tpc_stride;
    uint32_t target_max;
    uint32_t utile_config;
    uint32_t blocks_per_utile;
    uint32_t tiling_control;
    uint64_t tile_config;
    uint64_t fragment_tile_config;
};

struct ntasi_agx_g14x_render_scene {
    uint32_t buffer_slot;
    uint64_t buffer_info_dva;
    uint64_t scene_dva;
    uint64_t kernel_buffer_dva;
    uint64_t tilemap_dva;
    uint64_t cluster_tilemaps_dva;
    uint64_t tpc_dva;
    uint64_t heapmeta_dva;
    uint64_t layermeta_dva;
    uint64_t cluster_layermeta_dva;
    uint64_t cluster_meta1_dva;
    uint64_t cluster_meta2_dva;
    uint64_t cluster_meta3_dva;
    uint64_t cluster_meta4_dva;
    uint64_t preempt_dva;
    uint64_t preempt_size;
};

struct ntasi_agx_g14x_vertex_config {
    /* NTASI_AGX_GPU_GENERATION_DEFAULT keeps the G14X layout. */
    uint32_t gpu_generation;
    uint32_t core_mask[2]; /* packed SGX CORE_MASKS words, G13 only */
    const struct ntasi_kmd_uapi_cmd_render *render;
    const struct ntasi_agx_g14x_render_tile_info *tile_info;
    const struct ntasi_agx_g14x_render_scene *scene;
    const struct ntasi_agx_submit_attachment_set *attachments;

    uint64_t work_command_dva;
    uint64_t microsequence_dva;
    uint64_t notifier_dva;
    uint64_t queue_info_dva;
    uint64_t stats_dva;
    uint64_t timestamps_dva; /* 32-byte RenderTimestamps object */
    uint64_t stamp_dva;
    uint64_t fw_stamp_dva;

    uint32_t queue_id;
    uint32_t vm_slot;
    uint64_t counter;
    uint64_t event_seq;
    uint32_t stamp_value;
    uint32_t event_slot;
    uint32_t fragment_stamp_value;
    uint32_t fragment_event_slot;
    bool flush_stamps;

    uint64_t usc_exec_base;
    uint64_t user_timestamp_start_dva;
    uint64_t user_timestamp_end_dva;
};

struct ntasi_agx_g14x_render_blob {
    uint8_t *data;
    size_t size;
};

struct ntasi_agx_g14x_vertex_buffers {
    struct ntasi_agx_g14x_render_blob work_command;
    struct ntasi_agx_g14x_render_blob microsequence;
};

struct ntasi_agx_g14x_fragment_config {
    uint32_t gpu_generation;
    const struct ntasi_kmd_uapi_cmd_render *render;
    const struct ntasi_agx_g14x_render_tile_info *tile_info;
    const struct ntasi_agx_g14x_render_scene *scene;
    const struct ntasi_agx_submit_attachment_set *attachments;

    uint64_t work_command_dva;
    uint64_t microsequence_dva;
    uint64_t aux_fb_dva; /* 0x8000-byte firmware auxiliary framebuffer */
    uint64_t notifier_dva;
    uint64_t queue_info_dva;
    uint64_t stats_dva;
    uint64_t timestamps_dva; /* shared 32-byte RenderTimestamps object */
    uint64_t stamp_dva;
    uint64_t fw_stamp_dva;

    uint32_t queue_id;
    uint32_t vm_slot;
    uint64_t counter;
    uint64_t event_seq;
    uint32_t stamp_value;
    uint32_t event_slot;
    bool flush_stamps;

    uint64_t usc_exec_base;
    uint64_t user_timestamp_start_dva;
    uint64_t user_timestamp_end_dva;
};

struct ntasi_agx_g14x_fragment_buffers {
    struct ntasi_agx_g14x_render_blob work_command;
    struct ntasi_agx_g14x_render_blob microsequence;
};

struct ntasi_agx_g14x_init_buffer_config {
    uint32_t vm_slot;
    uint32_t buffer_slot;
    uint32_t block_count;
    uint64_t buffer_info_dva;
    uint32_t vertex_stamp_value;
};

/* debug_disable_clustering models the Linux debug flag separately from the
 * UAPI NO_VERTEX_CLUSTERING bit. On T6020, measured_clusters must be 1 or 2. */
int ntasi_agx_g14x_render_tile_info_build(
    const struct ntasi_kmd_uapi_cmd_render *render,
    uint32_t measured_clusters,
    bool debug_disable_clustering,
    struct ntasi_agx_g14x_render_tile_info *out);

int ntasi_agx_render_tile_info_build(
    uint32_t gpu_generation,
    const struct ntasi_kmd_uapi_cmd_render *render,
    uint32_t measured_clusters,
    bool debug_disable_clustering,
    struct ntasi_agx_g14x_render_tile_info *out);

size_t ntasi_agx_vertex_work_size(uint32_t gpu_generation);
size_t ntasi_agx_fragment_work_size(uint32_t gpu_generation);
size_t ntasi_agx_vertex_microsequence_size(uint32_t gpu_generation,
                                           bool has_user_timestamps);
size_t ntasi_agx_fragment_microsequence_size(uint32_t gpu_generation,
                                             bool has_user_timestamps);
size_t ntasi_agx_render_preempt_size(uint32_t gpu_generation,
                                     uint32_t measured_clusters);

size_t ntasi_agx_g14x_vertex_microsequence_size(bool has_user_timestamps);

int ntasi_agx_g14x_vertex_work_validate(
    const struct ntasi_agx_g14x_vertex_config *config,
    const struct ntasi_agx_g14x_vertex_buffers *buffers);

/* Validates all required object pointers and both CPU/DVA output extents
 * before mutating either caller-owned buffer. */
int ntasi_agx_g14x_vertex_work_init(
    const struct ntasi_agx_g14x_vertex_config *config,
    const struct ntasi_agx_g14x_vertex_buffers *buffers);

size_t ntasi_agx_g14x_fragment_microsequence_size(bool has_user_timestamps);

int ntasi_agx_g14x_fragment_work_validate(
    const struct ntasi_agx_g14x_fragment_config *config,
    const struct ntasi_agx_g14x_fragment_buffers *buffers);

int ntasi_agx_g14x_fragment_work_init(
    const struct ntasi_agx_g14x_fragment_config *config,
    const struct ntasi_agx_g14x_fragment_buffers *buffers);

/* Optional vertex-ring command emitted only for a scene rebind or TVB grow.
 * The caller decides that state transition before materialization. */
int ntasi_agx_g14x_init_buffer_init(
    const struct ntasi_agx_g14x_init_buffer_config *config,
    struct ntasi_agx_g14x_render_blob output);

#endif /* NTASI_AGX_RENDER_WORK_H */
