/* SPDX-License-Identifier: MIT */
#include "agx_render_work.h"

#include <limits.h>
#include <string.h>

#define VTX_TAG_RUN_VERTEX 0u
#define VTX_START_VERTEX 0x22u
#define VTX_FINALIZE_VERTEX 0x23u
#define VTX_WAIT_FOR_IDLE2 0x02u
#define VTX_TIMESTAMP_START 0x80000019u
#define VTX_TIMESTAMP_END 0x00000019u
#define VTX_RETIRE_STAMP 0x40000018u

#define VTX_START_SIZE 0x194u
#define VTX_TIMESTAMP_SIZE 0x03cu
#define VTX_FINALIZE_SIZE 0x084u
#define VTX_NOTIFIER_UNK_BUF 0x0a8u
#define VTX_REGISTER_ARRAY_ADDR 0x700u
#define VTX_REGISTER_ARRAY_COUNT 0x708u
#define VTX_REGISTER_ARRAY_LENGTH 0x70au
#define VTX_RENDER_FLAGS_MASK \
    ((uint32_t)(NTASI_KMD_UAPI_RENDER_VERTEX_SCRATCH | \
                NTASI_KMD_UAPI_RENDER_PROCESS_EMPTY_TILES | \
                NTASI_KMD_UAPI_RENDER_NO_VERTEX_CLUSTERING | \
                NTASI_KMD_UAPI_RENDER_DBIAS_IS_INT))

struct byte_range {
    uint64_t start;
    uint64_t end;
};

static void put_u16le(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put_u32le(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put_u64le(uint8_t *p, uint64_t value)
{
    volatile uint8_t *bytes = p;

    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
    bytes[4] = (uint8_t)(value >> 32);
    bytes[5] = (uint8_t)(value >> 40);
    bytes[6] = (uint8_t)(value >> 48);
    bytes[7] = (uint8_t)(value >> 56);
}

static uint32_t div_round_up_u32(uint32_t value, uint32_t divisor)
{
    return value / divisor + (value % divisor != 0);
}

static uint32_t align_up_u32(uint32_t value, uint32_t alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

static bool range_init(struct byte_range *range, uint64_t start, uint64_t size,
                       uint64_t alignment)
{
    if (start == 0 || size == 0 || (start & (alignment - 1u)) != 0 ||
        start > UINT64_MAX - size)
        return false;
    range->start = start;
    range->end = start + size;
    return true;
}

static bool cpu_range_init(struct byte_range *range, const uint8_t *start,
                           size_t size)
{
    uintptr_t address = (uintptr_t)start;

    if (start == NULL || size == 0 || address > UINTPTR_MAX - size)
        return false;
    range->start = (uint64_t)address;
    range->end = (uint64_t)(address + size);
    return true;
}

static bool ranges_overlap(const struct byte_range *a, const struct byte_range *b)
{
    return a->start < b->end && b->start < a->end;
}

static bool is_g13(uint32_t gpu_generation)
{
    return gpu_generation == NTASI_AGX_GPU_GENERATION_G13;
}

static uint32_t render_cluster_allocation_count(uint32_t measured_clusters)
{
    return measured_clusters > 1 ? measured_clusters + 1u : 1u;
}

static uint64_t render_preempt1_size(uint32_t measured_clusters)
{
    return (uint64_t)NTASI_AGX_T6020_RENDER_PREEMPT1_UNIT_SIZE *
           render_cluster_allocation_count(measured_clusters);
}

static uint64_t render_preempt2_size(uint32_t measured_clusters)
{
    return (uint64_t)NTASI_AGX_T6020_RENDER_PREEMPT2_UNIT_SIZE *
           render_cluster_allocation_count(measured_clusters);
}

static uint64_t render_preempt_size(uint32_t gpu_generation,
                                   uint32_t measured_clusters)
{
    uint64_t allocation_count = render_cluster_allocation_count(measured_clusters);

    return allocation_count *
        (NTASI_AGX_T6020_RENDER_PREEMPT1_UNIT_SIZE +
         NTASI_AGX_T6020_RENDER_PREEMPT2_UNIT_SIZE +
         (is_g13(gpu_generation) ?
              NTASI_AGX_T6000_RENDER_PREEMPT3_UNIT_SIZE :
              NTASI_AGX_T6020_RENDER_PREEMPT3_UNIT_SIZE));
}

size_t ntasi_agx_render_preempt_size(uint32_t gpu_generation,
                                     uint32_t measured_clusters)
{
    return (size_t)render_preempt_size(gpu_generation, measured_clusters);
}

int ntasi_agx_render_tile_info_build(
    uint32_t gpu_generation,
    const struct ntasi_kmd_uapi_cmd_render *render,
    uint32_t measured_clusters,
    bool debug_disable_clustering,
    struct ntasi_agx_g14x_render_tile_info *out)
{
    struct ntasi_agx_g14x_render_tile_info result;
    uint32_t utiles_per_tile_x;
    uint32_t utiles_per_tile_y;
    uint32_t utiles_per_tile;
    uint32_t mtile_x1;
    uint32_t mtile_x2;
    uint32_t mtile_x3;
    uint32_t mtile_y1;
    uint32_t mtile_y2;
    uint32_t mtile_y3;
    uint32_t samples_log2;
    uint64_t utile_size;

    if (render == NULL || out == NULL || measured_clusters == 0 ||
        measured_clusters > 2 || (render->flags & ~VTX_RENDER_FLAGS_MASK) != 0 ||
        render->width_px == 0 || render->height_px == 0 ||
        render->width_px > 16384 || render->height_px > 16384 ||
        render->layers == 0 || render->layers > 2048 ||
        !((render->utile_width_px == 32 && render->utile_height_px == 32) ||
          (render->utile_width_px == 32 && render->utile_height_px == 16) ||
          (render->utile_width_px == 16 && render->utile_height_px == 16)) ||
        (render->samples != 1 && render->samples != 2 && render->samples != 4))
        return NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;

    memset(&result, 0, sizeof(result));
    result.measured_clusters = measured_clusters;
    result.clustering = measured_clusters > 1 && !debug_disable_clustering &&
        (render->flags & NTASI_KMD_UAPI_RENDER_NO_VERTEX_CLUSTERING) == 0;
    result.effective_clusters = result.clustering ? measured_clusters : 1u;

    utiles_per_tile_x = 32u / render->utile_width_px;
    utiles_per_tile_y = 32u / render->utile_height_px;
    utiles_per_tile = utiles_per_tile_x * utiles_per_tile_y;
    result.tiles_x = div_round_up_u32(render->width_px, 32u);
    result.tiles_y = div_round_up_u32(render->height_px, 32u);
    result.tiles = result.tiles_x * result.tiles_y;
    result.tiles_per_mtile_x =
        align_up_u32(div_round_up_u32(result.tiles_x, 4u), 4u);
    result.tiles_per_mtile_y =
        align_up_u32(div_round_up_u32(result.tiles_y, 4u), 4u);
    result.tiles_per_mtile =
        result.tiles_per_mtile_x * result.tiles_per_mtile_y;
    result.utiles_per_mtile_x = result.tiles_per_mtile_x * utiles_per_tile_x;
    result.utiles_per_mtile_y = result.tiles_per_mtile_y * utiles_per_tile_y;
    result.rgn_size = align_up_u32(
        5u * result.tiles_per_mtile * utiles_per_tile, 4u) / 4u;
    result.tilemap_size =
        4u * (uint64_t)result.rgn_size * 16u * render->layers;
    result.tpc_stride =
        8u * utiles_per_tile * result.tiles_per_mtile / 4u;
    result.tpc_size = 4u * (uint64_t)result.tpc_stride * 16u *
                      render->layers * result.effective_clusters;
    result.tpc_allocation_size =
        (result.tpc_size + UINT64_C(0x3fff)) & ~UINT64_C(0x3fff);
    if (result.clustering) {
        result.meta1_layer_stride = div_round_up_u32(
            align_up_u32(result.tiles_x, 2u) *
                align_up_u32(result.tiles_y, 4u) * utiles_per_tile,
            0x1980u);
    }
    result.meta1_blocks = is_g13(gpu_generation) ?
        result.meta1_layer_stride * render->layers :
        result.meta1_layer_stride;
    result.layermeta_size = render->layers > 1 ? 0x100u : 0u;
    result.heapmeta_size = 0x200u + result.layermeta_size;
    if (measured_clusters > 1) {
        uint32_t max_splits = is_g13(gpu_generation) ? 16u : 64u;
        uint32_t meta2_size = is_g13(gpu_generation) ? 0x600u : 0xc00u;
        uint32_t meta3_size = is_g13(gpu_generation) ? 0x1400u : 0x2800u;
        uint32_t meta4_size = is_g13(gpu_generation) ? 0x300u : 0x800u;
        uint32_t cluster_layermeta_size =
            result.layermeta_size * max_splits;
        uint32_t cluster_meta1_size = align_up_u32(
            result.meta1_blocks * 0x44u, 0x80u);

        result.cluster_tilemaps_size = max_splits * result.tilemap_size;
        result.cluster_meta1_offset = cluster_layermeta_size;
        result.cluster_meta2_offset =
            result.cluster_meta1_offset + cluster_meta1_size;
        result.cluster_meta3_offset = result.cluster_meta2_offset + meta2_size;
        result.cluster_meta4_offset = result.cluster_meta3_offset + meta3_size;
        result.cluster_meta_size = result.cluster_meta4_offset + meta4_size;
    }
    result.min_tvb_blocks = align_up_u32(
        div_round_up_u32(result.tiles_x * result.tiles_y, 128u), 8u);
    if (result.clustering) {
        uint32_t clustered_min = 7u + 2u * render->layers;
        if (result.min_tvb_blocks < clustered_min)
            result.min_tvb_blocks = clustered_min;
    }

    mtile_x1 = result.tiles_per_mtile_x;
    mtile_x2 = 2u * mtile_x1;
    mtile_x3 = 3u * mtile_x1;
    mtile_y1 = result.tiles_per_mtile_y;
    mtile_y2 = 2u * mtile_y1;
    mtile_y3 = 3u * mtile_y1;
    result.ppp_ctrl = render->ppp_ctrl;
    result.x_max = (uint16_t)(render->width_px - 1u);
    result.y_max = (uint16_t)(render->height_px - 1u);
    result.te_screen = ((result.tiles_y - 1u) << 12) | (result.tiles_x - 1u);
    result.te_mtile1 = mtile_x3 | (mtile_x2 << 9) | (mtile_x1 << 18);
    result.te_mtile2 = mtile_y3 | (mtile_y2 << 9) | (mtile_y1 << 18);
    result.target_max = render->layers > 1 ?
        0xe000u | (render->layers - 1u) : 0x8000u;

    samples_log2 = render->samples == 1 ? 0u : render->samples == 2 ? 1u : 2u;
    result.utile_config = ((uint32_t)render->utile_width_px / 16u) << 12;
    result.utile_config |= ((uint32_t)render->utile_height_px / 16u) << 14;
    result.utile_config |= samples_log2;
    utile_size = (uint64_t)render->sample_size_B * render->utile_width_px *
                 render->utile_height_px * render->samples;
    result.blocks_per_utile = (uint32_t)((utile_size + 2047u) / 2048u);
    result.tiling_control = (is_g13(gpu_generation) ? 0xa540u : 0x180340u) |
        (result.clustering ? 0u : 1u);
    result.tile_config = 0x280u;
    if (render->layers > 1)
        result.tile_config |= 1u;
    if ((render->flags & NTASI_KMD_UAPI_RENDER_PROCESS_EMPTY_TILES) != 0)
        result.tile_config |= 0x10000u;
    result.fragment_tile_config = UINT64_C(0x0000000000036011) |
        ((uint64_t)(result.tiles_x - 1u) << 44) |
        ((uint64_t)(result.tiles_y - 1u) << 53) |
        UINT64_C(0x2000000000) |
        (render->layers > 1 ? UINT64_C(0x100000000) : 0u) |
        (((uint64_t)result.utile_config & 0xf000u) << 28);

    *out = result;
    return NTASI_AGX_RENDER_WORK_OK;
}

int ntasi_agx_g14x_render_tile_info_build(
    const struct ntasi_kmd_uapi_cmd_render *render,
    uint32_t measured_clusters,
    bool debug_disable_clustering,
    struct ntasi_agx_g14x_render_tile_info *out)
{
    return ntasi_agx_render_tile_info_build(
        NTASI_AGX_GPU_GENERATION_DEFAULT, render, measured_clusters,
        debug_disable_clustering, out);
}

size_t ntasi_agx_vertex_work_size(uint32_t gpu_generation)
{
    return is_g13(gpu_generation) ? NTASI_AGX_G13_VERTEX_WORK_SIZE :
                                    NTASI_AGX_G14X_VERTEX_WORK_SIZE;
}

size_t ntasi_agx_fragment_work_size(uint32_t gpu_generation)
{
    return is_g13(gpu_generation) ? NTASI_AGX_G13_FRAGMENT_WORK_SIZE :
                                    NTASI_AGX_G14X_FRAGMENT_WORK_SIZE;
}

size_t ntasi_agx_vertex_microsequence_size(uint32_t gpu_generation,
                                           bool has_user_timestamps)
{
    if (is_g13(gpu_generation))
        return has_user_timestamps ? NTASI_AGX_G13_VERTEX_MICROSEQ_TS_SIZE :
                                     NTASI_AGX_G13_VERTEX_MICROSEQ_SIZE;
    return ntasi_agx_g14x_vertex_microsequence_size(has_user_timestamps);
}

size_t ntasi_agx_fragment_microsequence_size(uint32_t gpu_generation,
                                             bool has_user_timestamps)
{
    if (is_g13(gpu_generation))
        return has_user_timestamps ? NTASI_AGX_G13_FRAGMENT_MICROSEQ_TS_SIZE :
                                     NTASI_AGX_G13_FRAGMENT_MICROSEQ_SIZE;
    return ntasi_agx_g14x_fragment_microsequence_size(has_user_timestamps);
}

size_t ntasi_agx_g14x_vertex_microsequence_size(bool has_user_timestamps)
{
    return has_user_timestamps ? NTASI_AGX_G14X_VERTEX_MICROSEQ_TS_SIZE :
                                 NTASI_AGX_G14X_VERTEX_MICROSEQ_SIZE;
}

static int validate_vertex(
    const struct ntasi_agx_g14x_vertex_config *config,
    const struct ntasi_agx_g14x_vertex_buffers *buffers,
    size_t micro_size)
{
    struct ntasi_agx_g14x_render_tile_info expected;
    struct byte_range dvas[16];
    struct byte_range cpus[2];
    uint64_t preempt3;
    size_t work_size;
    size_t dva_count;
    size_t i;
    size_t j;
    int rc;

    if (config == NULL || buffers == NULL)
        return NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;
    work_size = ntasi_agx_vertex_work_size(config->gpu_generation);
    if (config->render == NULL ||
        config->tile_info == NULL || config->scene == NULL ||
        config->attachments == NULL || buffers->work_command.data == NULL ||
        buffers->microsequence.data == NULL ||
        buffers->work_command.size < work_size ||
        buffers->microsequence.size < micro_size || config->queue_id == 0 ||
        config->vm_slot == 0 || config->vm_slot >= 64 ||
        config->event_slot >= 128 || config->fragment_event_slot >= 128 ||
        config->attachments->count > NTASI_AGX_SUBMIT_MAX_ATTACHMENTS ||
        config->scene->preempt_size <
            render_preempt_size(config->gpu_generation,
                                config->tile_info->measured_clusters) ||
        config->scene->buffer_slot >= 128)
        return NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;

    rc = ntasi_agx_render_tile_info_build(
        config->gpu_generation, config->render,
        config->tile_info->measured_clusters,
        !config->tile_info->clustering, &expected);
    if (rc != NTASI_AGX_RENDER_WORK_OK ||
        memcmp(&expected, config->tile_info, sizeof(expected)) != 0)
        return NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;

    if (config->render->vdm_ctrl_stream_base == 0 ||
        config->usc_exec_base == 0 || config->scene->tpc_dva == 0 ||
        config->scene->tilemap_dva == 0 || config->scene->heapmeta_dva == 0 ||
        config->scene->layermeta_dva == 0 || config->scene->buffer_info_dva == 0 ||
        config->scene->scene_dva == 0 || config->scene->kernel_buffer_dva == 0)
        return NTASI_AGX_RENDER_WORK_ERR_STREAM;
    if (config->tile_info->measured_clusters > 1 &&
        (config->scene->cluster_tilemaps_dva == 0 ||
         config->scene->cluster_layermeta_dva == 0 ||
         config->scene->cluster_meta1_dva == 0 ||
         config->scene->cluster_meta2_dva == 0 ||
         config->scene->cluster_meta3_dva == 0 ||
         config->scene->cluster_meta4_dva == 0))
        return NTASI_AGX_RENDER_WORK_ERR_STREAM;
    if (config->tile_info->measured_clusters == 1 &&
        (config->scene->cluster_tilemaps_dva != 0 ||
         config->scene->cluster_layermeta_dva != 0 ||
         config->scene->cluster_meta1_dva != 0 ||
         config->scene->cluster_meta2_dva != 0 ||
         config->scene->cluster_meta3_dva != 0 ||
         config->scene->cluster_meta4_dva != 0))
        return NTASI_AGX_RENDER_WORK_ERR_STREAM;
    if (config->scene->layermeta_dva != config->scene->heapmeta_dva + 0x200u)
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;
    if (config->tile_info->measured_clusters > 1 &&
        (config->scene->cluster_meta1_dva !=
             config->scene->cluster_layermeta_dva +
                 config->tile_info->cluster_meta1_offset ||
         config->scene->cluster_meta2_dva !=
             config->scene->cluster_layermeta_dva +
                 config->tile_info->cluster_meta2_offset ||
         config->scene->cluster_meta3_dva !=
             config->scene->cluster_layermeta_dva +
                 config->tile_info->cluster_meta3_offset ||
         config->scene->cluster_meta4_dva !=
             config->scene->cluster_layermeta_dva +
                 config->tile_info->cluster_meta4_offset))
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;
    if ((config->render->sampler_count != 0 && config->render->sampler_heap == 0) ||
        (config->scene->heapmeta_dva & UINT64_C(0x8000000000000000)) != 0)
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;

    preempt3 = config->scene->preempt_dva +
               render_preempt1_size(config->tile_info->measured_clusters) +
               render_preempt2_size(config->tile_info->measured_clusters);
    if ((preempt3 & UINT64_C(0x0004000000000000)) != 0)
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;

    if (!range_init(&dvas[0], config->work_command_dva, work_size, 8) ||
        !range_init(&dvas[1], config->microsequence_dva, micro_size, 4) ||
        !range_init(&dvas[2], config->notifier_dva, 0xb0, 8) ||
        !range_init(&dvas[3], config->queue_info_dva,
                    is_g13(config->gpu_generation) ? 0xb8 : 0xb0, 8) ||
        !range_init(&dvas[4], config->stats_dva, 0x100, 4) ||
        !range_init(&dvas[5], config->scene->preempt_dva,
                    config->scene->preempt_size, 8) ||
        !range_init(&dvas[6], config->timestamps_dva, 32, 8) ||
        !range_init(&dvas[7], config->stamp_dva, 4, 4) ||
        !range_init(&dvas[8], config->fw_stamp_dva, 4, 4) ||
        !range_init(&dvas[9], config->scene->buffer_info_dva, 0xc0, 8) ||
        !range_init(&dvas[10], config->scene->scene_dva,
                    is_g13(config->gpu_generation) ? 0x48 : 0x40, 8) ||
        !cpu_range_init(&cpus[0], buffers->work_command.data, work_size) ||
        !cpu_range_init(&cpus[1], buffers->microsequence.data, micro_size))
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;

    dva_count = 11;
    if (!range_init(&dvas[dva_count++], config->scene->tilemap_dva,
                    config->tile_info->tilemap_size, 8) ||
        !range_init(&dvas[dva_count++], config->scene->tpc_dva,
                    config->tile_info->tpc_allocation_size, 8) ||
        !range_init(&dvas[dva_count++], config->scene->heapmeta_dva,
                    config->tile_info->heapmeta_size, 8))
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;
    if (config->tile_info->measured_clusters > 1 &&
        (!range_init(&dvas[dva_count++], config->scene->cluster_tilemaps_dva,
                     config->tile_info->cluster_tilemaps_size, 8) ||
         !range_init(&dvas[dva_count++], config->scene->cluster_layermeta_dva,
                     config->tile_info->cluster_meta_size, 8)))
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;

    for (i = 0; i < dva_count; i++) {
        for (j = i + 1; j < dva_count; j++) {
            if (ranges_overlap(&dvas[i], &dvas[j]))
                return NTASI_AGX_RENDER_WORK_ERR_OVERLAP;
        }
    }
    if (ranges_overlap(&cpus[0], &cpus[1]))
        return NTASI_AGX_RENDER_WORK_ERR_OVERLAP;
    if ((config->user_timestamp_start_dva != 0 &&
         (config->user_timestamp_start_dva & 7u) != 0) ||
        (config->user_timestamp_end_dva != 0 &&
         (config->user_timestamp_end_dva & 7u) != 0))
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;

    return NTASI_AGX_RENDER_WORK_OK;
}

int ntasi_agx_g14x_vertex_work_validate(
    const struct ntasi_agx_g14x_vertex_config *config,
    const struct ntasi_agx_g14x_vertex_buffers *buffers)
{
    bool has_user_timestamps;

    if (config == NULL)
        return NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;
    has_user_timestamps = config->user_timestamp_start_dva != 0 ||
                          config->user_timestamp_end_dva != 0;
    return validate_vertex(config, buffers,
                           ntasi_agx_vertex_microsequence_size(
                               config->gpu_generation, has_user_timestamps));
}

static void put_register(uint8_t *work, uint32_t index, uint32_t number,
                         uint64_t value)
{
    uint8_t *entry = work + NTASI_AGX_G14X_VTX_REGISTERS + index * 12u;

    put_u32le(entry, number);
    put_u64le(entry + 4, value);
}

static void put_attachments(uint8_t *p,
                            const struct ntasi_agx_submit_attachment_set *attachments)
{
    uint32_t i;

    for (i = 0; i < attachments->count; i++) {
        const struct ntasi_agx_submit_attachment *a = &attachments->items[i];
        uint8_t *entry = p + i * 16u;

        put_u64le(entry, a->address);
        put_u32le(entry + 8, a->cache_lines);
        put_u16le(entry + 12, a->unk_c);
        put_u16le(entry + 14, a->unk_e);
    }
    put_u32le(p + 0x100, attachments->count);
}

static void put_timestamp(uint8_t *op,
                          const struct ntasi_agx_g14x_vertex_config *config,
                          bool start)
{
    put_u32le(op, start ? VTX_TIMESTAMP_START : VTX_TIMESTAMP_END);
    put_u64le(op + 0x04,
              config->work_command_dva + NTASI_AGX_G14X_VTX_COMMAND_TIME);
    put_u64le(op + 0x0c,
              config->work_command_dva + NTASI_AGX_G14X_VTX_TIMESTAMP_POINTERS);
    put_u64le(op + 0x14,
              config->work_command_dva + NTASI_AGX_G14X_VTX_TIMESTAMP_POINTERS +
                  (start ? 0u : 8u));
    put_u64le(op + 0x1c, config->queue_info_dva);
    put_u64le(op + 0x24,
              config->work_command_dva + NTASI_AGX_G14X_VTX_USER_TIMESTAMP_POINTERS);
    put_u64le(op + 0x2c,
              config->work_command_dva + NTASI_AGX_G14X_VTX_UNK_TS);
}

static size_t put_microsequence(
    uint8_t *micro,
    const struct ntasi_agx_g14x_vertex_config *config,
    bool has_user_timestamps)
{
    uint8_t *start = micro;
    uint8_t *op = start;
    uint8_t *finalize;

    put_u32le(op, VTX_START_VERTEX);
    /* tiling_params and job_params1 at +0x04/+0x0c are NULL on G14X. */
    put_u64le(op + 0x14,
              config->work_command_dva + NTASI_AGX_G14X_VTX_REGISTERS);
    put_u64le(op + 0x1c, config->scene->buffer_info_dva);
    put_u64le(op + 0x24, config->scene->scene_dva);
    put_u64le(op + 0x2c, config->stats_dva);
    put_u64le(op + 0x34, config->queue_info_dva);
    put_u32le(op + 0x3c, config->vm_slot);
    put_u32le(op + 0x40, 1);
    put_u32le(op + 0x44, config->queue_id);
    put_u32le(op + 0x48, config->scene->buffer_slot);
    put_u64le(op + 0x50, config->event_seq);
    put_u64le(op + 0x5c,
              config->work_command_dva + 0x774u);
    put_u64le(op + 0x64,
              config->work_command_dva + 0x888u);
    put_attachments(op + 0x78, config->attachments);
    put_u64le(op + 0x180, config->counter);
    put_u64le(op + 0x188, config->notifier_dva + VTX_NOTIFIER_UNK_BUF);
    put_u32le(op + 0x190, config->tile_info->clustering ? 0u : 1u);
    op += VTX_START_SIZE;

    if (has_user_timestamps) {
        put_timestamp(op, config, true);
        op += VTX_TIMESTAMP_SIZE;
    }
    put_u32le(op, VTX_WAIT_FOR_IDLE2);
    op += 4;
    if (has_user_timestamps) {
        put_timestamp(op, config, false);
        op += VTX_TIMESTAMP_SIZE;
    }

    finalize = op;
    put_u32le(finalize, VTX_FINALIZE_VERTEX);
    put_u64le(finalize + 0x04, config->scene->scene_dva);
    put_u64le(finalize + 0x0c, config->scene->buffer_info_dva);
    put_u64le(finalize + 0x14, config->stats_dva);
    put_u64le(finalize + 0x1c, config->queue_info_dva);
    put_u32le(finalize + 0x24, config->vm_slot);
    put_u64le(finalize + 0x2c,
              config->work_command_dva + 0x774u);
    put_u64le(finalize + 0x3c, config->fw_stamp_dva);
    put_u32le(finalize + 0x44, config->stamp_value);
    put_u32le(finalize + 0x6c,
              (uint32_t)(-(int32_t)(finalize - start)));
    put_u32le(finalize + 0x70,
              config->attachments->count != 0 ? 1u : 0u);
    op += VTX_FINALIZE_SIZE;

    put_u32le(op, VTX_RETIRE_STAMP);
    op += 4;
    return (size_t)(op - start);
}


static void put_vertex_timestamp_g13(
    uint8_t *op, const struct ntasi_agx_g14x_vertex_config *config, bool start)
{
    put_u32le(op, start ? VTX_TIMESTAMP_START : VTX_TIMESTAMP_END);
    put_u64le(op + 0x04,
              config->work_command_dva + NTASI_AGX_G13_VTX_COMMAND_TIME);
    put_u64le(op + 0x0c,
              config->work_command_dva + NTASI_AGX_G13_VTX_TIMESTAMP_POINTERS);
    put_u64le(op + 0x14,
              config->work_command_dva + NTASI_AGX_G13_VTX_TIMESTAMP_POINTERS +
                  (start ? 0u : 8u));
    put_u64le(op + 0x1c, config->queue_info_dva);
    put_u64le(op + 0x24,
              config->work_command_dva +
                  NTASI_AGX_G13_VTX_USER_TIMESTAMP_POINTERS);
    put_u64le(op + 0x2c,
              config->work_command_dva + NTASI_AGX_G13_VTX_UNK_TS);
}

static size_t put_vertex_microsequence_g13(
    uint8_t *micro, const struct ntasi_agx_g14x_vertex_config *config,
    bool has_user_timestamps)
{
    uint8_t *start = micro;
    uint8_t *op = start;
    uint8_t *finalize;

    put_u32le(op, VTX_START_VERTEX);
    put_u64le(op + 0x04,
              config->work_command_dva + NTASI_AGX_G13_VTX_TILING_PARAMS);
    put_u64le(op + 0x0c,
              config->work_command_dva + NTASI_AGX_G13_VTX_JOB_PARAMS1);
    put_u64le(op + 0x14, config->scene->buffer_info_dva);
    put_u64le(op + 0x1c, config->scene->scene_dva);
    put_u64le(op + 0x24, config->stats_dva);
    put_u64le(op + 0x2c, config->queue_info_dva);
    put_u32le(op + 0x34, config->vm_slot);
    put_u32le(op + 0x38, 1);
    put_u32le(op + 0x3c, config->queue_id);
    put_u32le(op + 0x40, config->scene->buffer_slot);
    put_u32le(op + 0x44, 0);
    put_u64le(op + 0x48, config->event_seq);
    put_u32le(op + 0x50, 0);
    put_u64le(op + 0x54,
              config->work_command_dva + NTASI_AGX_G13_VTX_UNK_POINTEE);
    put_u64le(op + 0x5c,
              config->work_command_dva + NTASI_AGX_G13_VTX_UNK_BUF_0);
    put_u32le(op + 0x64, 0);
    put_u32le(op + 0x68, 0);
    put_u32le(op + 0x6c, 0);
    put_attachments(op + 0x70, config->attachments);
    put_u32le(op + 0x174, 0);
    put_u64le(op + 0x178, config->counter);
    put_u64le(op + 0x180, config->notifier_dva + VTX_NOTIFIER_UNK_BUF);
    put_u32le(op + 0x188, config->tile_info->clustering ? 0u : 1u);
    op += 0x18cu;

    if (has_user_timestamps) {
        put_vertex_timestamp_g13(op, config, true);
        op += VTX_TIMESTAMP_SIZE;
    }
    put_u32le(op, 0x101u);
    op += 4;
    if (has_user_timestamps) {
        put_vertex_timestamp_g13(op, config, false);
        op += VTX_TIMESTAMP_SIZE;
    }

    finalize = op;
    put_u32le(finalize, VTX_FINALIZE_VERTEX);
    put_u64le(finalize + 0x04, config->scene->scene_dva);
    put_u64le(finalize + 0x0c, config->scene->buffer_info_dva);
    put_u64le(finalize + 0x14, config->stats_dva);
    put_u64le(finalize + 0x1c, config->queue_info_dva);
    put_u32le(finalize + 0x24, config->vm_slot);
    put_u64le(finalize + 0x2c,
              config->work_command_dva + NTASI_AGX_G13_VTX_UNK_POINTEE);
    put_u64le(finalize + 0x3c, config->fw_stamp_dva);
    put_u32le(finalize + 0x44, config->stamp_value);
    put_u32le(finalize + 0x6c,
              (uint32_t)(-(int32_t)(finalize - start)));
    put_u32le(finalize + 0x70,
              config->attachments->count != 0 ? 1u : 0u);
    op += VTX_FINALIZE_SIZE;

    put_u32le(op, VTX_RETIRE_STAMP);
    op += 4;
    return (size_t)(op - start);
}

static int g13_vertex_work_init(
    const struct ntasi_agx_g14x_vertex_config *config,
    const struct ntasi_agx_g14x_vertex_buffers *buffers, size_t micro_size)
{
    const struct ntasi_kmd_uapi_cmd_render *render = config->render;
    const struct ntasi_agx_g14x_render_scene *scene = config->scene;
    const struct ntasi_agx_g14x_render_tile_info *tile = config->tile_info;
    uint8_t *work = buffers->work_command.data;
    uint8_t *jp1;
    uint8_t *tiling;
    uint8_t *jp2;
    uint8_t *encoder;
    uint8_t *meta;
    uint64_t preempt2;
    uint64_t preempt3;
    uint64_t heapmeta_flagged;
    uint64_t preempt3_flagged;
    uint64_t meta1_flagged;
    uint64_t meta4_flagged;
    uint32_t unk_f0;
    size_t written;

    memset(work, 0, NTASI_AGX_G13_VERTEX_WORK_SIZE);
    memset(buffers->microsequence.data, 0, micro_size);

    put_u32le(work, VTX_TAG_RUN_VERTEX);
    put_u64le(work + 0x04, config->counter);
    put_u32le(work + 0x0c, config->vm_slot);
    put_u32le(work + 0x10, 0);
    put_u64le(work + NTASI_AGX_G13_VTX_NOTIFIER, config->notifier_dva);
    put_u32le(work + 0x1c, scene->buffer_slot);
    put_u32le(work + 0x20, 0);
    put_u64le(work + 0x24, scene->buffer_info_dva);
    put_u64le(work + 0x2c, scene->scene_dva);
    put_u64le(work + 0x34, scene->kernel_buffer_dva);
    put_u32le(work + 0x3c, 0);

    preempt2 = scene->preempt_dva +
               render_preempt1_size(tile->measured_clusters);
    preempt3 = preempt2 + render_preempt2_size(tile->measured_clusters);
    heapmeta_flagged = scene->heapmeta_dva | UINT64_C(0x8000000000000000);
    preempt3_flagged = preempt3 | UINT64_C(0x0004000000000000);
    meta1_flagged = scene->cluster_meta1_dva != 0 ?
        scene->cluster_meta1_dva |
            ((uint64_t)tile->meta1_layer_stride << 50) : 0;
    meta4_flagged = scene->cluster_meta4_dva != 0 ?
        scene->cluster_meta4_dva | UINT64_C(0x3000000000000000) : 0;
    unk_f0 = 0x1cu + align_up_u32(tile->meta1_blocks, 4u);

    jp1 = work + NTASI_AGX_G13_VTX_JOB_PARAMS1;
    put_u64le(jp1 + 0x00, 0x200u);
    put_u32le(jp1 + 0x08, 0x1e3ce508u);
    put_u32le(jp1 + 0x0c, 0x1e3ce508u);
    put_u64le(jp1 + 0x10, scene->tilemap_dva);
    put_u64le(jp1 + 0x18, scene->cluster_tilemaps_dva);
    put_u64le(jp1 + 0x20, scene->tpc_dva);
    put_u64le(jp1 + 0x28, heapmeta_flagged);
    put_u64le(jp1 + 0x30, UINT64_C(0x3a0012006b0003));
    put_u64le(jp1 + 0x38, 1);
    put_u64le(jp1 + 0x40, meta1_flagged);
    put_u32le(jp1 + 0x48, tile->utile_config);
    put_u32le(jp1 + 0x4c, 0);
    put_u64le(jp1 + 0x50, render->ppp_multisamplectl);
    put_u64le(jp1 + 0x58, scene->layermeta_dva);
    put_u64le(jp1 + 0x60, scene->cluster_layermeta_dva);
    put_u32le(jp1 + 0x68, config->core_mask[0]);
    put_u32le(jp1 + 0x6c, config->core_mask[1]);
    put_u64le(jp1 + 0x70, scene->preempt_dva);
    put_u64le(jp1 + 0x78, preempt2);
    put_u64le(jp1 + 0x80, 1);
    put_u64le(jp1 + 0x88, preempt3_flagged);
    put_u64le(jp1 + 0x90, render->vdm_ctrl_stream_base);
    put_u64le(jp1 + 0x98, scene->cluster_meta2_dva);
    put_u64le(jp1 + 0xa0, scene->cluster_meta3_dva);
    put_u32le(jp1 + 0xa8, tile->tiling_control);
    put_u32le(jp1 + 0xac, 0);
    put_u64le(jp1 + 0xe0, config->usc_exec_base);
    put_u64le(jp1 + 0xe8, meta4_flagged);
    put_u64le(jp1 + 0xf0, unk_f0);
    put_u64le(jp1 + 0xf8, UINT64_C(0x8c60));
    put_u32le(jp1 + 0x100, render->vertex_helper.binary);
    put_u32le(jp1 + 0x104, 0);
    put_u64le(jp1 + 0x108, render->vertex_helper.data);
    put_u64le(jp1 + 0x110, 0);
    put_u32le(jp1 + 0x118, 0x1cu);

    tiling = work + NTASI_AGX_G13_VTX_TILING_PARAMS;
    put_u32le(tiling + 0x00, tile->rgn_size);
    put_u32le(tiling + 0x04, 0x88u);
    put_u32le(tiling + 0x08, tile->ppp_ctrl);
    put_u16le(tiling + 0x0c, tile->x_max);
    put_u16le(tiling + 0x0e, tile->y_max);
    put_u32le(tiling + 0x10, tile->te_screen);
    put_u32le(tiling + 0x14, tile->te_mtile1);
    put_u32le(tiling + 0x18, tile->te_mtile2);
    put_u32le(tiling + 0x1c, tile->tiles_per_mtile);
    put_u32le(tiling + 0x20, tile->tpc_stride);
    put_u32le(tiling + 0x24, 0x100u);
    put_u32le(tiling + 0x28, tile->target_max);
    put_u32le(tiling + 0x2c, render->vertex_helper.cfg);

    put_u64le(work + NTASI_AGX_G13_VTX_TPC, scene->tpc_dva);
    put_u64le(work + NTASI_AGX_G13_VTX_TPC + 8, tile->tpc_size);
    put_u64le(work + NTASI_AGX_G13_VTX_MICROSEQUENCE,
              config->microsequence_dva);
    put_u32le(work + NTASI_AGX_G13_VTX_MICROSEQUENCE + 8,
              (uint32_t)micro_size);
    put_u32le(work + NTASI_AGX_G13_VTX_FRAGMENT_STAMP_SLOT,
              config->fragment_event_slot);
    put_u32le(work + NTASI_AGX_G13_VTX_FRAGMENT_STAMP_VALUE,
              config->fragment_stamp_value);

    jp2 = work + NTASI_AGX_G13_VTX_JOB_PARAMS2;
    put_u64le(jp2 + 0x1c, scene->preempt_dva);

    encoder = work + NTASI_AGX_G13_VTX_ENCODER_PARAMS;
    put_u32le(encoder + 0x14, UINT32_MAX);
    put_u64le(encoder + 0x18, render->sampler_heap);
    put_u32le(encoder + 0x20, render->sampler_count);
    put_u32le(encoder + 0x24, (uint32_t)render->sampler_count + 1u);
    put_u32le(work + NTASI_AGX_G13_VTX_USES_SCRATCH,
              (render->flags & NTASI_KMD_UAPI_RENDER_VERTEX_SCRATCH) != 0);

    meta = work + NTASI_AGX_G13_VTX_JOB_META;
    put_u64le(meta + 0x04, config->stamp_dva);
    put_u64le(meta + 0x0c, config->fw_stamp_dva);
    put_u32le(meta + 0x14, config->stamp_value);
    put_u32le(meta + 0x18, config->event_slot);
    put_u32le(meta + 0x20, config->flush_stamps ? 1u : 0u);
    put_u32le(meta + 0x28, (uint32_t)config->event_seq);

    put_u64le(work + NTASI_AGX_G13_VTX_TIMESTAMP_POINTERS,
              config->timestamps_dva);
    put_u64le(work + NTASI_AGX_G13_VTX_TIMESTAMP_POINTERS + 8,
              config->timestamps_dva + 8);
    put_u64le(work + NTASI_AGX_G13_VTX_USER_TIMESTAMP_POINTERS,
              config->user_timestamp_start_dva);
    put_u64le(work + NTASI_AGX_G13_VTX_USER_TIMESTAMP_POINTERS + 8,
              config->user_timestamp_end_dva);
    work[NTASI_AGX_G13_VTX_CLIENT_SEQUENCE] = (uint8_t)config->queue_id;

    written = put_vertex_microsequence_g13(
        buffers->microsequence.data, config,
        config->user_timestamp_start_dva != 0 ||
            config->user_timestamp_end_dva != 0);
    return written == micro_size ? NTASI_AGX_RENDER_WORK_OK :
                                   NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;
}

int ntasi_agx_g14x_vertex_work_init(
    const struct ntasi_agx_g14x_vertex_config *config,
    const struct ntasi_agx_g14x_vertex_buffers *buffers)
{
    const struct ntasi_kmd_uapi_cmd_render *render;
    const struct ntasi_agx_g14x_render_scene *scene;
    const struct ntasi_agx_g14x_render_tile_info *tile;
    uint8_t *work;
    uint8_t *jp2;
    uint8_t *encoder;
    uint8_t *meta;
    uint64_t preempt2;
    uint64_t preempt3;
    uint64_t heapmeta_flagged;
    uint64_t preempt3_flagged;
    uint32_t i = 0;
    bool has_user_timestamps;
    size_t micro_size;
    size_t written;
    int rc;

    if (config == NULL)
        return NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;
    has_user_timestamps = config->user_timestamp_start_dva != 0 ||
                          config->user_timestamp_end_dva != 0;
    micro_size = ntasi_agx_vertex_microsequence_size(
        config->gpu_generation, has_user_timestamps);
    rc = validate_vertex(config, buffers, micro_size);
    if (rc != NTASI_AGX_RENDER_WORK_OK)
        return rc;
    if (is_g13(config->gpu_generation))
        return g13_vertex_work_init(config, buffers, micro_size);

    render = config->render;
    scene = config->scene;
    tile = config->tile_info;
    work = buffers->work_command.data;
    memset(work, 0, NTASI_AGX_G14X_VERTEX_WORK_SIZE);
    memset(buffers->microsequence.data, 0, micro_size);

    put_u32le(work, VTX_TAG_RUN_VERTEX);
    put_u64le(work + 0x04, config->counter);
    put_u32le(work + 0x0c, config->vm_slot);
    put_u64le(work + NTASI_AGX_G14X_VTX_NOTIFIER, config->notifier_dva);
    put_u32le(work + 0x1c, scene->buffer_slot);
    put_u64le(work + 0x24, scene->buffer_info_dva);
    put_u64le(work + 0x2c, scene->scene_dva);
    put_u64le(work + 0x34, scene->kernel_buffer_dva);

    preempt2 = scene->preempt_dva +
               render_preempt1_size(tile->measured_clusters);
    preempt3 = preempt2 + render_preempt2_size(tile->measured_clusters);
    heapmeta_flagged = scene->heapmeta_dva | UINT64_C(0x8000000000000000);
    preempt3_flagged = preempt3 | UINT64_C(0x0004000000000000);

#define VTX_REG(number, value) put_register(work, i++, (number), (uint64_t)(value))
    VTX_REG(0x10141, 0x200);
    VTX_REG(0x1c039, scene->tilemap_dva);
    VTX_REG(0x1c9c8, scene->tilemap_dva);
    VTX_REG(0x1c041, scene->cluster_tilemaps_dva);
    VTX_REG(0x1c9d0, scene->cluster_tilemaps_dva);
    VTX_REG(0x1c0a1, scene->tpc_dva);
    VTX_REG(0x1c031, heapmeta_flagged);
    VTX_REG(0x1c9c0, heapmeta_flagged);
    VTX_REG(0x1c051, UINT64_C(0x3a0012006b0003));
    VTX_REG(0x1c061, 1);
    VTX_REG(0x10149, tile->utile_config);
    VTX_REG(0x10139, render->ppp_multisamplectl);
    VTX_REG(0x10111, scene->preempt_dva);
    VTX_REG(0x1c9b0, scene->preempt_dva);
    VTX_REG(0x10119, preempt2);
    VTX_REG(0x1c9b8, preempt2);
    VTX_REG(0x1c958, 1);
    VTX_REG(0x1c950, preempt3_flagged);
    VTX_REG(0x1c930, 0);
    VTX_REG(0x1c880, render->vdm_ctrl_stream_base);
    VTX_REG(0x1c898, 0);
    VTX_REG(0x1c948, scene->cluster_meta2_dva);
    VTX_REG(0x1c888, scene->cluster_meta3_dva);
    VTX_REG(0x1c890, tile->tiling_control);
    VTX_REG(0x1c918, 4);
    VTX_REG(0x1c079, scene->layermeta_dva);
    VTX_REG(0x1c9d8, scene->layermeta_dva);
    VTX_REG(0x1c089, scene->cluster_layermeta_dva);
    VTX_REG(0x1c9e0, scene->cluster_layermeta_dva);
    VTX_REG(0x16c41, scene->cluster_meta4_dva);
    VTX_REG(0x1ca40, scene->cluster_meta4_dva);
    VTX_REG(0x1c9a8, 0x1c);
    VTX_REG(0x1c920, scene->cluster_meta1_dva);
    VTX_REG(0x10151, 0);
    VTX_REG(0x1c199, 0);
    VTX_REG(0x1c1a1, 0);
    VTX_REG(0x1c1a9, 0);
    VTX_REG(0x1c1b1, 0);
    VTX_REG(0x1c1b9, 0);
    VTX_REG(0x10061, config->usc_exec_base);
    VTX_REG(0x11801, render->vertex_helper.binary);
    VTX_REG(0x11809, render->vertex_helper.data);
    VTX_REG(0x11f71, render->vertex_helper.cfg);
    VTX_REG(0x1c0b1, tile->rgn_size);
    VTX_REG(0x1c850, tile->rgn_size);
    VTX_REG(0x10131, 0x88);
    VTX_REG(0x10121, tile->ppp_ctrl);
    VTX_REG(0x10129, (uint64_t)tile->x_max | ((uint64_t)tile->y_max << 16));
    VTX_REG(0x101b9, tile->te_screen);
    VTX_REG(0x1c069, tile->te_mtile1);
    VTX_REG(0x1c071, tile->te_mtile2);
    VTX_REG(0x1c081, tile->tiles_per_mtile);
    VTX_REG(0x1c0a9, tile->tpc_stride);
    VTX_REG(0x10171, 0x100);
    VTX_REG(0x10169, tile->target_max);
    VTX_REG(0x12099, 0x1c);
    VTX_REG(0x1c9e8, tile->target_max & 0x4fffu);
#undef VTX_REG

    put_u64le(work + NTASI_AGX_G14X_VTX_REGISTERS + VTX_REGISTER_ARRAY_ADDR,
              config->work_command_dva + NTASI_AGX_G14X_VTX_REGISTERS);
    put_u16le(work + NTASI_AGX_G14X_VTX_REGISTERS + VTX_REGISTER_ARRAY_COUNT,
              (uint16_t)i);
    put_u16le(work + NTASI_AGX_G14X_VTX_REGISTERS + VTX_REGISTER_ARRAY_LENGTH,
              (uint16_t)(i * 12u));

    put_u64le(work + NTASI_AGX_G14X_VTX_TPC, scene->tpc_dva);
    put_u64le(work + NTASI_AGX_G14X_VTX_TPC + 8, tile->tpc_size);
    put_u64le(work + NTASI_AGX_G14X_VTX_MICROSEQUENCE,
              config->microsequence_dva);
    put_u32le(work + NTASI_AGX_G14X_VTX_MICROSEQUENCE + 8,
              (uint32_t)micro_size);
    put_u32le(work + NTASI_AGX_G14X_VTX_MICROSEQUENCE + 0x0c,
              config->fragment_event_slot);
    put_u32le(work + NTASI_AGX_G14X_VTX_MICROSEQUENCE + 0x10,
              config->fragment_stamp_value);

    jp2 = work + NTASI_AGX_G14X_VTX_JOB_PARAMS2;
    put_u64le(jp2 + 0x1c, scene->preempt_dva);

    encoder = work + NTASI_AGX_G14X_VTX_ENCODER_PARAMS;
    put_u32le(encoder + 0x14, UINT32_MAX);
    put_u64le(encoder + 0x18, render->sampler_heap);
    put_u32le(encoder + 0x20, render->sampler_count);
    put_u32le(encoder + 0x24, (uint32_t)render->sampler_count + 1u);
    put_u32le(work + NTASI_AGX_G14X_VTX_USES_SCRATCH,
              (render->flags & NTASI_KMD_UAPI_RENDER_VERTEX_SCRATCH) != 0);

    meta = work + NTASI_AGX_G14X_VTX_JOB_META;
    put_u64le(meta + 0x04, config->stamp_dva);
    put_u64le(meta + 0x0c, config->fw_stamp_dva);
    put_u32le(meta + 0x14, config->stamp_value);
    put_u32le(meta + 0x18, config->event_slot);
    put_u32le(meta + 0x20, config->flush_stamps ? 1u : 0u);
    put_u32le(meta + 0x28, (uint32_t)config->event_seq);

    put_u64le(work + NTASI_AGX_G14X_VTX_TIMESTAMP_POINTERS,
              config->timestamps_dva);
    put_u64le(work + NTASI_AGX_G14X_VTX_TIMESTAMP_POINTERS + 8,
              config->timestamps_dva + 8);
    put_u64le(work + NTASI_AGX_G14X_VTX_USER_TIMESTAMP_POINTERS,
              config->user_timestamp_start_dva);
    put_u64le(work + NTASI_AGX_G14X_VTX_USER_TIMESTAMP_POINTERS + 8,
              config->user_timestamp_end_dva);
    work[NTASI_AGX_G14X_VTX_CLIENT_SEQUENCE] = (uint8_t)config->queue_id;

    written = put_microsequence(buffers->microsequence.data, config,
                                has_user_timestamps);
    return i == NTASI_AGX_G14X_VERTEX_REGISTER_COUNT && written == micro_size ?
        NTASI_AGX_RENDER_WORK_OK : NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;
}

#define FRG_TAG_RUN_FRAGMENT 1u
#define FRG_START_FRAGMENT 0x24u
#define FRG_FINALIZE_FRAGMENT 0x25u
#define FRG_START_SIZE 0x1b4u
#define FRG_FINALIZE_SIZE 0x0b4u

size_t ntasi_agx_g14x_fragment_microsequence_size(bool has_user_timestamps)
{
    return has_user_timestamps ? NTASI_AGX_G14X_FRAGMENT_MICROSEQ_TS_SIZE :
                                 NTASI_AGX_G14X_FRAGMENT_MICROSEQ_SIZE;
}

static int validate_fragment(
    const struct ntasi_agx_g14x_fragment_config *config,
    const struct ntasi_agx_g14x_fragment_buffers *buffers,
    size_t micro_size)
{
    struct ntasi_agx_g14x_render_tile_info expected;
    struct byte_range dvas[17];
    struct byte_range cpus[2];
    size_t work_size;
    size_t dva_count;
    size_t i;
    size_t j;
    int rc;

    if (config == NULL || buffers == NULL || config->render == NULL ||
        config->tile_info == NULL || config->scene == NULL ||
        config->attachments == NULL || buffers->work_command.data == NULL ||
        buffers->microsequence.data == NULL ||
        buffers->work_command.size <
            ntasi_agx_fragment_work_size(config->gpu_generation) ||
        buffers->microsequence.size < micro_size || config->queue_id == 0 ||
        config->vm_slot == 0 || config->vm_slot >= 64 ||
        config->event_slot >= 128 ||
        config->attachments->count > NTASI_AGX_SUBMIT_MAX_ATTACHMENTS ||
        config->scene->buffer_slot >= 128)
        return NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;
    work_size = ntasi_agx_fragment_work_size(config->gpu_generation);

    rc = ntasi_agx_render_tile_info_build(
        config->gpu_generation, config->render,
        config->tile_info->measured_clusters,
        !config->tile_info->clustering, &expected);
    if (rc != NTASI_AGX_RENDER_WORK_OK ||
        memcmp(&expected, config->tile_info, sizeof(expected)) != 0)
        return NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;
    if (config->render->sampler_count != 0 && config->render->sampler_heap == 0)
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;
    if (config->usc_exec_base == 0 || config->scene->buffer_info_dva == 0 ||
        config->scene->scene_dva == 0 || config->scene->kernel_buffer_dva == 0 ||
        config->scene->tilemap_dva == 0 || config->scene->heapmeta_dva == 0 ||
        config->scene->layermeta_dva == 0)
        return NTASI_AGX_RENDER_WORK_ERR_STREAM;
    if (config->scene->layermeta_dva != config->scene->heapmeta_dva + 0x200u)
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;
    if (config->tile_info->measured_clusters > 1 &&
        (config->scene->cluster_tilemaps_dva == 0 ||
         config->scene->cluster_layermeta_dva == 0 ||
         config->scene->cluster_meta1_dva !=
             config->scene->cluster_layermeta_dva +
                 config->tile_info->cluster_meta1_offset ||
         config->scene->cluster_meta2_dva !=
             config->scene->cluster_layermeta_dva +
                 config->tile_info->cluster_meta2_offset ||
         config->scene->cluster_meta3_dva !=
             config->scene->cluster_layermeta_dva +
                 config->tile_info->cluster_meta3_offset ||
         config->scene->cluster_meta4_dva !=
             config->scene->cluster_layermeta_dva +
                 config->tile_info->cluster_meta4_offset))
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;

    if (!range_init(&dvas[0], config->work_command_dva, work_size, 8) ||
        !range_init(&dvas[1], config->microsequence_dva, micro_size, 4) ||
        !range_init(&dvas[2], config->aux_fb_dva, 0x8000, 8) ||
        !range_init(&dvas[3], config->notifier_dva, 0xb0, 8) ||
        !range_init(&dvas[4], config->queue_info_dva,
                    is_g13(config->gpu_generation) ? 0xb8 : 0xb0, 8) ||
        !range_init(&dvas[5], config->stats_dva, 0x100, 8) ||
        !range_init(&dvas[6], config->timestamps_dva, 32, 8) ||
        !range_init(&dvas[7], config->stamp_dva, 4, 4) ||
        !range_init(&dvas[8], config->fw_stamp_dva, 4, 4) ||
        !range_init(&dvas[9], config->scene->buffer_info_dva, 0xc0, 8) ||
        !range_init(&dvas[10], config->scene->scene_dva,
                    is_g13(config->gpu_generation) ? 0x48 : 0x40, 8) ||
        !range_init(&dvas[11], config->scene->tilemap_dva,
                    config->tile_info->tilemap_size, 8) ||
        !cpu_range_init(&cpus[0], buffers->work_command.data, work_size) ||
        !cpu_range_init(&cpus[1], buffers->microsequence.data, micro_size))
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;

    dva_count = 12;
    if (!range_init(&dvas[dva_count++], config->scene->tpc_dva,
                    config->tile_info->tpc_allocation_size, 8) ||
        !range_init(&dvas[dva_count++], config->scene->heapmeta_dva,
                    config->tile_info->heapmeta_size, 8) ||
        !range_init(&dvas[dva_count++], config->scene->preempt_dva,
                    config->scene->preempt_size, 8))
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;
    if (config->tile_info->measured_clusters > 1 &&
        (!range_init(&dvas[dva_count++], config->scene->cluster_tilemaps_dva,
                     config->tile_info->cluster_tilemaps_size, 8) ||
         !range_init(&dvas[dva_count++], config->scene->cluster_layermeta_dva,
                     config->tile_info->cluster_meta_size, 8)))
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;

    for (i = 0; i < dva_count; i++) {
        for (j = i + 1; j < dva_count; j++) {
            if (ranges_overlap(&dvas[i], &dvas[j]))
                return NTASI_AGX_RENDER_WORK_ERR_OVERLAP;
        }
    }
    if (ranges_overlap(&cpus[0], &cpus[1]))
        return NTASI_AGX_RENDER_WORK_ERR_OVERLAP;
    if ((config->user_timestamp_start_dva != 0 &&
         (config->user_timestamp_start_dva & 7u) != 0) ||
        (config->user_timestamp_end_dva != 0 &&
         (config->user_timestamp_end_dva & 7u) != 0))
        return NTASI_AGX_RENDER_WORK_ERR_RANGE;

    return NTASI_AGX_RENDER_WORK_OK;
}

int ntasi_agx_g14x_fragment_work_validate(
    const struct ntasi_agx_g14x_fragment_config *config,
    const struct ntasi_agx_g14x_fragment_buffers *buffers)
{
    bool has_user_timestamps;

    if (config == NULL)
        return NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;
    has_user_timestamps = config->user_timestamp_start_dva != 0 ||
                          config->user_timestamp_end_dva != 0;
    return validate_fragment(config, buffers,
                             ntasi_agx_fragment_microsequence_size(
                                 config->gpu_generation, has_user_timestamps));
}

static void put_fragment_register(uint8_t *work, uint32_t index,
                                  uint32_t number, uint64_t value)
{
    uint8_t *entry = work + NTASI_AGX_G14X_FRG_REGISTERS + index * 12u;

    put_u32le(entry, number);
    put_u64le(entry + 4, value);
}

static void put_fragment_timestamp(
    uint8_t *op,
    const struct ntasi_agx_g14x_fragment_config *config,
    bool start)
{
    put_u32le(op, start ? VTX_TIMESTAMP_START : VTX_TIMESTAMP_END);
    put_u64le(op + 0x04,
              config->work_command_dva + NTASI_AGX_G14X_FRG_COMMAND_TIME);
    put_u64le(op + 0x0c,
              config->work_command_dva + NTASI_AGX_G14X_FRG_TIMESTAMP_POINTERS);
    put_u64le(op + 0x14,
              config->work_command_dva + NTASI_AGX_G14X_FRG_TIMESTAMP_POINTERS +
                  (start ? 0u : 8u));
    put_u64le(op + 0x1c, config->queue_info_dva);
    put_u64le(op + 0x24,
              config->work_command_dva + NTASI_AGX_G14X_FRG_USER_TIMESTAMP_POINTERS);
    put_u64le(op + 0x2c,
              config->work_command_dva + NTASI_AGX_G14X_FRG_UNK_TS);
}

static size_t put_fragment_microsequence(
    uint8_t *micro,
    const struct ntasi_agx_g14x_fragment_config *config,
    bool has_user_timestamps)
{
    uint8_t *start = micro;
    uint8_t *op = start;
    uint8_t *finalize;

    put_u32le(op, FRG_START_FRAGMENT);
    /* job_params2/job_params1 at +0x04/+0x0c are NULL on G14X. */
    put_u64le(op + 0x14,
              config->work_command_dva + NTASI_AGX_G14X_FRG_REGISTERS);
    put_u64le(op + 0x1c, config->scene->scene_dva);
    put_u64le(op + 0x24, config->stats_dva);
    put_u64le(op + 0x2c,
              config->work_command_dva + NTASI_AGX_G14X_FRG_BUSY_FLAG);
    put_u64le(op + 0x34,
              config->work_command_dva + NTASI_AGX_G14X_FRG_OVERFLOW_COUNT);
    put_u64le(op + 0x3c,
              config->work_command_dva + NTASI_AGX_G14X_FRG_UNK_POINTEE);
    put_u64le(op + 0x44, config->queue_info_dva);
    put_u64le(op + 0x4c, config->work_command_dva);
    put_u32le(op + 0x54, config->vm_slot);
    put_u32le(op + 0x58, 1);
    put_u32le(op + 0x5c, config->queue_id);
    put_u32le(op + 0x60, config->scene->buffer_slot);
    put_u64le(op + 0x68, config->event_seq);
    put_u64le(op + 0x74,
              config->work_command_dva + NTASI_AGX_G14X_FRG_UNK_758_FLAG);
    put_u64le(op + 0x7c, config->work_command_dva + 0xbd8u);
    put_attachments(op + 0x9c, config->attachments);
    put_u64le(op + 0x1a4, config->counter);
    put_u64le(op + 0x1ac, config->notifier_dva + VTX_NOTIFIER_UNK_BUF);
    op += FRG_START_SIZE;

    if (has_user_timestamps) {
        put_fragment_timestamp(op, config, true);
        op += VTX_TIMESTAMP_SIZE;
    }
    put_u32le(op, VTX_WAIT_FOR_IDLE2);
    op += 4;
    if (has_user_timestamps) {
        put_fragment_timestamp(op, config, false);
        op += VTX_TIMESTAMP_SIZE;
    }

    finalize = op;
    put_u32le(finalize, FRG_FINALIZE_FRAGMENT);
    put_u64le(finalize + 0x0c, config->fw_stamp_dva);
    put_u32le(finalize + 0x14, config->stamp_value);
    put_u64le(finalize + 0x1c, config->scene->scene_dva);
    put_u64le(finalize + 0x24, config->scene->buffer_info_dva);
    put_u64le(finalize + 0x2c, 1);
    put_u64le(finalize + 0x34, config->stats_dva);
    put_u64le(finalize + 0x3c,
              config->work_command_dva + NTASI_AGX_G14X_FRG_UNK_POINTEE);
    put_u64le(finalize + 0x44,
              config->work_command_dva + NTASI_AGX_G14X_FRG_BUSY_FLAG);
    put_u64le(finalize + 0x4c, config->queue_info_dva);
    put_u64le(finalize + 0x54, config->work_command_dva);
    put_u32le(finalize + 0x5c, config->vm_slot);
    put_u64le(finalize + 0x64,
              config->work_command_dva + NTASI_AGX_G14X_FRG_UNK_758_FLAG);
    put_u32le(finalize + 0x9c,
              (uint32_t)(-(int32_t)(finalize - start)));
    put_u32le(finalize + 0xa0,
              config->attachments->count != 0 ? 1u : 0u);
    op += FRG_FINALIZE_SIZE;

    put_u32le(op, VTX_RETIRE_STAMP);
    op += 4;
    return (size_t)(op - start);
}

static void put_eot_program(uint8_t *p, uint32_t rsrc_spec, uint32_t usc)
{
    put_u32le(p + 0x0c, rsrc_spec);
    put_u32le(p + 0x14, usc);
}


static void put_fragment_timestamp_g13(
    uint8_t *op, const struct ntasi_agx_g14x_fragment_config *config,
    bool start)
{
    put_u32le(op, start ? VTX_TIMESTAMP_START : VTX_TIMESTAMP_END);
    put_u64le(op + 0x04,
              config->work_command_dva + NTASI_AGX_G13_FRG_COMMAND_TIME);
    put_u64le(op + 0x0c,
              config->work_command_dva + NTASI_AGX_G13_FRG_TIMESTAMP_POINTERS);
    put_u64le(op + 0x14,
              config->work_command_dva +
                  NTASI_AGX_G13_FRG_TIMESTAMP_POINTERS +
                  (start ? 0u : 8u));
    put_u64le(op + 0x1c, config->queue_info_dva);
    put_u64le(op + 0x24,
              config->work_command_dva +
                  NTASI_AGX_G13_FRG_USER_TIMESTAMP_POINTERS);
    put_u64le(op + 0x2c,
              config->work_command_dva + NTASI_AGX_G13_FRG_UNK_TS);
}

static size_t put_fragment_microsequence_g13(
    uint8_t *micro, const struct ntasi_agx_g14x_fragment_config *config,
    bool has_user_timestamps)
{
    uint8_t *start = micro;
    uint8_t *op = start;
    uint8_t *finalize;

    put_u32le(op, FRG_START_FRAGMENT);
    put_u64le(op + 0x04,
              config->work_command_dva + NTASI_AGX_G13_FRG_JOB_PARAMS2);
    put_u64le(op + 0x0c,
              config->work_command_dva + NTASI_AGX_G13_FRG_JOB_PARAMS1);
    put_u64le(op + 0x14, config->scene->scene_dva);
    put_u64le(op + 0x1c, config->stats_dva);
    put_u64le(op + 0x24,
              config->work_command_dva + NTASI_AGX_G13_FRG_BUSY_FLAG);
    put_u64le(op + 0x2c,
              config->work_command_dva + NTASI_AGX_G13_FRG_OVERFLOW_COUNT);
    put_u64le(op + 0x34,
              config->work_command_dva + NTASI_AGX_G13_FRG_UNK_POINTEE);
    put_u64le(op + 0x3c, config->queue_info_dva);
    put_u64le(op + 0x44, config->work_command_dva);
    put_u32le(op + 0x4c, config->vm_slot);
    put_u32le(op + 0x50, 1);
    put_u32le(op + 0x54, config->queue_id);
    put_u32le(op + 0x58, config->scene->buffer_slot);
    put_u32le(op + 0x5c, 0);
    put_u64le(op + 0x60, config->event_seq);
    put_u32le(op + 0x68, 0);
    put_u64le(op + 0x6c,
              config->work_command_dva + NTASI_AGX_G13_FRG_UNK_758_FLAG);
    put_u64le(op + 0x74,
              config->work_command_dva + NTASI_AGX_G13_FRG_UNK_BUF_0);
    put_u64le(op + 0x7c, 0);
    put_u32le(op + 0x84, 0);
    put_u32le(op + 0x88, 0);
    put_u32le(op + 0x8c, 0);
    put_u32le(op + 0x90, 0);
    put_attachments(op + 0x94, config->attachments);
    put_u32le(op + 0x198, 0);
    put_u64le(op + 0x19c, config->counter);
    put_u64le(op + 0x1a4, config->notifier_dva + VTX_NOTIFIER_UNK_BUF);
    op += 0x1acu;

    if (has_user_timestamps) {
        put_fragment_timestamp_g13(op, config, true);
        op += VTX_TIMESTAMP_SIZE;
    }
    put_u32le(op, 0x10001u);
    op += 4;
    if (has_user_timestamps) {
        put_fragment_timestamp_g13(op, config, false);
        op += VTX_TIMESTAMP_SIZE;
    }

    finalize = op;
    put_u32le(finalize, FRG_FINALIZE_FRAGMENT);
    put_u64le(finalize + 0x0c, config->fw_stamp_dva);
    put_u32le(finalize + 0x14, config->stamp_value);
    put_u64le(finalize + 0x1c, config->scene->scene_dva);
    put_u64le(finalize + 0x24, config->scene->buffer_info_dva);
    put_u64le(finalize + 0x2c, 1);
    put_u64le(finalize + 0x34, config->stats_dva);
    put_u64le(finalize + 0x3c,
              config->work_command_dva + NTASI_AGX_G13_FRG_UNK_POINTEE);
    put_u64le(finalize + 0x44,
              config->work_command_dva + NTASI_AGX_G13_FRG_BUSY_FLAG);
    put_u64le(finalize + 0x4c, config->queue_info_dva);
    put_u64le(finalize + 0x54, config->work_command_dva);
    put_u32le(finalize + 0x5c, config->vm_slot);
    put_u64le(finalize + 0x64,
              config->work_command_dva + NTASI_AGX_G13_FRG_UNK_758_FLAG);
    put_u32le(finalize + 0x9c,
              (uint32_t)(-(int32_t)(finalize - start)));
    put_u32le(finalize + 0xa0,
              config->attachments->count != 0 ? 1u : 0u);
    op += FRG_FINALIZE_SIZE;

    put_u32le(op, VTX_RETIRE_STAMP);
    op += 4;
    return (size_t)(op - start);
}

static int g13_fragment_work_init(
    const struct ntasi_agx_g14x_fragment_config *config,
    const struct ntasi_agx_g14x_fragment_buffers *buffers, size_t micro_size)
{
    const struct ntasi_kmd_uapi_cmd_render *render = config->render;
    const struct ntasi_agx_g14x_render_scene *scene = config->scene;
    const struct ntasi_agx_g14x_render_tile_info *tile = config->tile_info;
    uint8_t *work = buffers->work_command.data;
    uint8_t *jp1;
    uint8_t *jp2;
    uint8_t *jp3;
    uint8_t *encoder;
    uint8_t *meta;
    uint32_t isp_ctl;
    uint32_t load_bgobjvals;
    size_t written;

    memset(work, 0, NTASI_AGX_G13_FRAGMENT_WORK_SIZE);
    memset(buffers->microsequence.data, 0, micro_size);

    put_u32le(work, FRG_TAG_RUN_FRAGMENT);
    put_u64le(work + 0x04, config->counter);
    put_u32le(work + 0x0c, config->vm_slot);
    put_u32le(work + 0x10, 0);
    put_u64le(work + NTASI_AGX_G13_FRG_MICROSEQUENCE,
              config->microsequence_dva);
    put_u32le(work + NTASI_AGX_G13_FRG_MICROSEQUENCE + 8,
              (uint32_t)micro_size);
    put_u64le(work + NTASI_AGX_G13_FRG_NOTIFIER, config->notifier_dva);
    put_u64le(work + 0x28, scene->buffer_info_dva);
    put_u64le(work + 0x30, scene->scene_dva);
    put_u64le(work + 0x38, scene->kernel_buffer_dva);
    put_u64le(work + 0x40, scene->tilemap_dva);
    put_u64le(work + 0x48, render->ppp_multisamplectl);
    put_u32le(work + 0x50, render->samples);
    put_u16le(work + 0x54, (uint16_t)tile->tiles_per_mtile_y);
    put_u16le(work + 0x56, (uint16_t)tile->tiles_per_mtile_x);
    put_u32le(work + 0x68, render->isp_merge_upper_x);
    put_u32le(work + 0x6c, render->isp_merge_upper_y);
    put_u64le(work + 0x78, tile->tiles);

    isp_ctl = 0xc000u |
        (render->flags & NTASI_KMD_UAPI_RENDER_DBIAS_IS_INT);
    load_bgobjvals = render->isp_bgobjvals | 0x400u;

    jp1 = work + NTASI_AGX_G13_FRG_JOB_PARAMS1;
    put_u32le(jp1 + 0x00, tile->utile_config);
    put_u32le(jp1 + 0x04, 0);
    put_u64le(jp1 + 0x08, render->bg.rsrc_spec);
    put_u64le(jp1 + 0x10, render->bg.usc);
    put_u64le(jp1 + 0x18, render->ppp_multisamplectl);
    put_u64le(jp1 + 0x20, render->isp_scissor_base);
    put_u64le(jp1 + 0x28, render->isp_dbias_base);
    put_u32le(jp1 + 0x30, isp_ctl);
    put_u32le(jp1 + 0x34, 0);
    put_u32le(jp1 + 0x38, render->width_px);
    put_u32le(jp1 + 0x3c, render->height_px);
    put_u64le(jp1 + 0x40, 0x100000u);
    put_u64le(jp1 + 0x48, render->isp_zls_pixels);
    put_u64le(jp1 + 0x50, render->isp_oclqry_base);
    put_u64le(jp1 + 0x58, render->zls_ctrl);
    put_u64le(jp1 + 0x60, render->depth.base);
    put_u64le(jp1 + 0x68, render->depth.base);
    put_u64le(jp1 + 0x70, render->stencil.base);
    put_u64le(jp1 + 0x78, render->stencil.base);
    put_u64le(jp1 + 0x80, render->depth.stride);
    put_u64le(jp1 + 0x88, render->depth.stride);
    put_u64le(jp1 + 0x90, render->stencil.stride);
    put_u64le(jp1 + 0x98, render->stencil.stride);
    put_u64le(jp1 + 0xa0, render->depth.comp_base);
    put_u64le(jp1 + 0xa8, render->depth.comp_stride);
    put_u64le(jp1 + 0xb0, render->depth.comp_base);
    put_u64le(jp1 + 0xb8, render->depth.comp_stride);
    put_u64le(jp1 + 0xc0, render->stencil.comp_base);
    put_u64le(jp1 + 0xc8, render->stencil.comp_stride);
    put_u64le(jp1 + 0xd0, render->stencil.comp_base);
    put_u64le(jp1 + 0xd8, render->stencil.comp_stride);
    put_u64le(jp1 + 0xe0, scene->tilemap_dva);
    put_u64le(jp1 + 0xe8, scene->layermeta_dva);
    put_u64le(jp1 + 0xf0, (4u * (uint64_t)tile->rgn_size) << 24);
    put_u64le(jp1 + 0xf8, scene->heapmeta_dva);
    put_u64le(jp1 + 0x100, tile->tile_config);
    put_u64le(jp1 + 0x108, config->aux_fb_dva);
    put_u64le(jp1 + 0x140, config->usc_exec_base);
    put_u64le(jp1 + 0x148, UINT64_C(0x8c60));
    put_u32le(jp1 + 0x150, render->fragment_helper.binary);
    put_u32le(jp1 + 0x154, 0);
    put_u64le(jp1 + 0x158, render->fragment_helper.data);
    put_u64le(jp1 + 0x160, UINT64_C(0x1c));
    put_u64le(jp1 + 0x168, 0);

    jp2 = work + NTASI_AGX_G13_FRG_JOB_PARAMS2;
    put_u32le(jp2 + 0x00, render->eot.rsrc_spec);
    put_u32le(jp2 + 0x04, render->eot.usc);
    put_u32le(jp2 + 0x08, 0);
    put_u32le(jp2 + 0x0c, 0);
    put_u32le(jp2 + 0x10, render->isp_merge_upper_x);
    put_u32le(jp2 + 0x14, render->isp_merge_upper_y);
    put_u64le(jp2 + 0x18, 0);
    put_u16le(jp2 + 0x20, (uint16_t)tile->utiles_per_mtile_y);
    put_u16le(jp2 + 0x22, (uint16_t)tile->utiles_per_mtile_x);
    put_u32le(jp2 + 0x24, 0);
    put_u32le(jp2 + 0x28,
              ((tile->tiles_y - 1u) << 12) | (tile->tiles_x - 1u));
    put_u32le(jp2 + 0x2c, tile->blocks_per_utile);
    put_u32le(jp2 + 0x30, render->isp_bgobjdepth);
    put_u32le(jp2 + 0x34, load_bgobjvals);
    put_u32le(jp2 + 0x38, 0);
    put_u32le(jp2 + 0x3c, 1);
    put_u32le(jp2 + 0x40, render->fragment_helper.cfg);

    jp3 = work + NTASI_AGX_G13_FRG_JOB_PARAMS3;
    put_u64le(jp3 + 0x000, render->isp_dbias_base);
    put_u64le(jp3 + 0x010, render->isp_scissor_base);
    put_u64le(jp3 + 0x020, render->isp_oclqry_base);
    put_u64le(jp3 + 0x158, render->partial_bg.rsrc_spec);
    put_u64le(jp3 + 0x160, render->partial_bg.usc);
    put_u64le(jp3 + 0x188, render->partial_bg.rsrc_spec);
    put_u64le(jp3 + 0x190, render->partial_bg.usc);
    put_u64le(jp3 + 0x198, render->zls_ctrl);
    /* G13 has no G14 register defaults: unk_290 stays zero. */
    put_u64le(jp3 + 0x1a0, 0);
    put_u64le(jp3 + 0x1a8, render->depth.base);
    put_u64le(jp3 + 0x1b0, render->depth.stride);
    put_u64le(jp3 + 0x1b8, render->depth.comp_stride);
    put_u64le(jp3 + 0x1c0, render->depth.base);
    put_u64le(jp3 + 0x1c8, render->depth.base);
    put_u64le(jp3 + 0x1d0, render->depth.comp_base);
    put_u64le(jp3 + 0x1d8, render->stencil.base);
    put_u64le(jp3 + 0x1e0, render->stencil.stride);
    put_u64le(jp3 + 0x1e8, render->stencil.comp_stride);
    put_u64le(jp3 + 0x1f0, render->stencil.base);
    put_u64le(jp3 + 0x1f8, render->stencil.base);
    put_u64le(jp3 + 0x200, render->stencil.comp_base);
    put_u32le(jp3 + 0x218, tile->blocks_per_utile);
    put_u32le(jp3 + 0x220, isp_ctl);
    put_u32le(jp3 + 0x228, render->width_px);
    put_u32le(jp3 + 0x22c, render->height_px);
    put_u64le(jp3 + 0x230, 0x100000u);
    put_u64le(jp3 + 0x238, tile->tile_config);
    put_eot_program(jp3 + 0x248, render->partial_eot.rsrc_spec,
                    render->partial_eot.usc);
    put_eot_program(jp3 + 0x268, render->partial_eot.rsrc_spec,
                    render->partial_eot.usc);
    put_u32le(jp3 + 0x288, render->isp_bgobjdepth);
    put_u32le(jp3 + 0x28c, render->isp_bgobjvals);
    put_u32le(jp3 + 0x290, render->sample_size_B);
    put_u64le(jp3 + 0x2b0, render->isp_zls_pixels);

    encoder = work + NTASI_AGX_G13_FRG_ENCODER_PARAMS;
    put_u32le(encoder + 0x14, UINT32_MAX);
    put_u64le(encoder + 0x18, render->sampler_heap);
    put_u32le(encoder + 0x20, render->sampler_count);
    put_u32le(encoder + 0x24, (uint32_t)render->sampler_count + 1u);
    put_u32le(work + NTASI_AGX_G13_FRG_PROCESS_EMPTY_TILES,
              (render->flags & NTASI_KMD_UAPI_RENDER_PROCESS_EMPTY_TILES) != 0);
    put_u32le(work + NTASI_AGX_G13_FRG_NO_CLEAR_PIPELINE_TEXTURES, 1);

    meta = work + NTASI_AGX_G13_FRG_JOB_META;
    put_u64le(meta + 0x04, config->stamp_dva);
    put_u64le(meta + 0x0c, config->fw_stamp_dva);
    put_u32le(meta + 0x14, config->stamp_value);
    put_u32le(meta + 0x18, config->event_slot);
    put_u32le(meta + 0x20, config->flush_stamps ? 1u : 0u);
    put_u32le(meta + 0x28, (uint32_t)config->event_seq);

    put_u64le(work + NTASI_AGX_G13_FRG_UNK_BUF_0 + 0x10u, 1u);
    put_u64le(work + NTASI_AGX_G13_FRG_TIMESTAMP_POINTERS,
              config->timestamps_dva + 0x10);
    put_u64le(work + NTASI_AGX_G13_FRG_TIMESTAMP_POINTERS + 8,
              config->timestamps_dva + 0x18);
    put_u64le(work + NTASI_AGX_G13_FRG_USER_TIMESTAMP_POINTERS,
              config->user_timestamp_start_dva);
    put_u64le(work + NTASI_AGX_G13_FRG_USER_TIMESTAMP_POINTERS + 8,
              config->user_timestamp_end_dva);
    work[NTASI_AGX_G13_FRG_CLIENT_SEQUENCE] = (uint8_t)config->queue_id;

    written = put_fragment_microsequence_g13(
        buffers->microsequence.data, config,
        config->user_timestamp_start_dva != 0 ||
            config->user_timestamp_end_dva != 0);
    return written == micro_size ? NTASI_AGX_RENDER_WORK_OK :
                                   NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;
}

int ntasi_agx_g14x_fragment_work_init(
    const struct ntasi_agx_g14x_fragment_config *config,
    const struct ntasi_agx_g14x_fragment_buffers *buffers)
{
    const struct ntasi_kmd_uapi_cmd_render *render;
    const struct ntasi_agx_g14x_render_scene *scene;
    const struct ntasi_agx_g14x_render_tile_info *tile;
    uint8_t *work;
    uint8_t *jp3;
    uint8_t *encoder;
    uint8_t *meta;
    uint64_t isp_mtile_size;
    uint32_t isp_ctl;
    uint32_t i = 0;
    bool has_user_timestamps;
    size_t micro_size;
    size_t written;
    int rc;

    if (config == NULL)
        return NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;
    has_user_timestamps = config->user_timestamp_start_dva != 0 ||
                          config->user_timestamp_end_dva != 0;
    micro_size = ntasi_agx_fragment_microsequence_size(
        config->gpu_generation, has_user_timestamps);
    rc = validate_fragment(config, buffers, micro_size);
    if (rc != NTASI_AGX_RENDER_WORK_OK)
        return rc;
    if (is_g13(config->gpu_generation))
        return g13_fragment_work_init(config, buffers, micro_size);

    render = config->render;
    scene = config->scene;
    tile = config->tile_info;
    work = buffers->work_command.data;
    memset(work, 0, NTASI_AGX_G14X_FRAGMENT_WORK_SIZE);
    memset(buffers->microsequence.data, 0, micro_size);

    put_u32le(work, FRG_TAG_RUN_FRAGMENT);
    put_u64le(work + 0x04, config->counter);
    put_u32le(work + 0x0c, config->vm_slot);
    put_u64le(work + NTASI_AGX_G14X_FRG_MICROSEQUENCE,
              config->microsequence_dva);
    put_u32le(work + NTASI_AGX_G14X_FRG_MICROSEQUENCE + 8,
              (uint32_t)micro_size);
    put_u64le(work + NTASI_AGX_G14X_FRG_NOTIFIER, config->notifier_dva);
    put_u64le(work + 0x28, scene->buffer_info_dva);
    put_u64le(work + 0x30, scene->scene_dva);
    put_u64le(work + 0x38, scene->kernel_buffer_dva);
    put_u64le(work + 0x40, scene->tilemap_dva);
    put_u64le(work + 0x48, render->ppp_multisamplectl);
    put_u32le(work + 0x50, render->samples);
    put_u16le(work + 0x54, (uint16_t)tile->tiles_per_mtile_y);
    put_u16le(work + 0x56, (uint16_t)tile->tiles_per_mtile_x);
    put_u32le(work + 0x68, render->isp_merge_upper_x);
    put_u32le(work + 0x6c, render->isp_merge_upper_y);
    put_u64le(work + 0x78, tile->tiles);

    isp_ctl = 0xc000u |
        (render->flags & NTASI_KMD_UAPI_RENDER_DBIAS_IS_INT);
    isp_mtile_size = tile->utiles_per_mtile_y |
                     ((uint64_t)tile->utiles_per_mtile_x << 16);
#define FRG_REG(number, value) \
    put_fragment_register(work, i++, (number), (uint64_t)(value))
    FRG_REG(0x1739, 1);
    FRG_REG(0x10009, tile->utile_config);
    FRG_REG(0x15379, render->eot.rsrc_spec);
    FRG_REG(0x15381, render->eot.usc);
    FRG_REG(0x15369, render->bg.rsrc_spec);
    FRG_REG(0x15371, render->bg.usc);
    FRG_REG(0x15131, render->isp_merge_upper_x);
    FRG_REG(0x15139, render->isp_merge_upper_y);
    FRG_REG(0x100a1, 0);
    FRG_REG(0x15069, 0);
    FRG_REG(0x15071, 0);
    FRG_REG(0x16058, 0);
    FRG_REG(0x10019, render->ppp_multisamplectl);
    FRG_REG(0x100b1, isp_mtile_size);
    FRG_REG(0x16030, isp_mtile_size);
    FRG_REG(0x100d9, ((tile->tiles_y - 1u) << 12) | (tile->tiles_x - 1u));
    FRG_REG(0x16098, scene->heapmeta_dva);
    FRG_REG(0x15109, render->isp_scissor_base);
    FRG_REG(0x15101, render->isp_dbias_base);
    FRG_REG(0x15021, isp_ctl);
    FRG_REG(0x15211, ((uint64_t)render->height_px << 32) | render->width_px);
    FRG_REG(0x15049, 0x100000);
    FRG_REG(0x10051, tile->blocks_per_utile);
    FRG_REG(0x15321, render->isp_zls_pixels);
    FRG_REG(0x15301, render->isp_bgobjdepth);
    FRG_REG(0x15309, render->isp_bgobjvals);
    FRG_REG(0x15311, render->isp_oclqry_base);
    FRG_REG(0x15319, render->zls_ctrl);
    FRG_REG(0x15349, 0x4040404);
    FRG_REG(0x15351, 0);
    FRG_REG(0x15329, render->depth.base);
    FRG_REG(0x15331, render->depth.base);
    FRG_REG(0x15339, render->stencil.base);
    FRG_REG(0x15341, render->stencil.base);
    FRG_REG(0x15231, 0);
    FRG_REG(0x15221, 0);
    FRG_REG(0x15239, 0);
    FRG_REG(0x15229, 0);
    FRG_REG(0x15401, render->depth.stride);
    FRG_REG(0x15421, render->depth.stride);
    FRG_REG(0x15409, render->stencil.stride);
    FRG_REG(0x15429, render->stencil.stride);
    FRG_REG(0x153c1, render->depth.comp_base);
    FRG_REG(0x15411, render->depth.comp_stride);
    FRG_REG(0x153c9, render->depth.comp_base);
    FRG_REG(0x15431, render->depth.comp_stride);
    FRG_REG(0x153d1, render->stencil.comp_base);
    FRG_REG(0x15419, render->stencil.comp_stride);
    FRG_REG(0x153d9, render->stencil.comp_base);
    FRG_REG(0x15439, render->stencil.comp_stride);
    FRG_REG(0x16429, scene->tilemap_dva);
    FRG_REG(0x16060, scene->layermeta_dva);
    FRG_REG(0x16431, (4u * (uint64_t)tile->rgn_size) << 24);
    FRG_REG(0x10039, tile->tile_config);
    FRG_REG(0x16451, 0);
    FRG_REG(0x11821, render->fragment_helper.binary);
    FRG_REG(0x11829, render->fragment_helper.data);
    FRG_REG(0x11f79, render->fragment_helper.cfg);
    FRG_REG(0x15359, 0);
    FRG_REG(0x10069, config->usc_exec_base);
    FRG_REG(0x16020, 0);
    FRG_REG(0x16461, config->aux_fb_dva);
    FRG_REG(0x16090, config->aux_fb_dva);
    FRG_REG(0x120a1, 0x1c);
    FRG_REG(0x160a8, 0);
    FRG_REG(0x16068, tile->fragment_tile_config);
    FRG_REG(0x160b8, 0);
#undef FRG_REG

    put_u64le(work + NTASI_AGX_G14X_FRG_REGISTERS + VTX_REGISTER_ARRAY_ADDR,
              config->work_command_dva + NTASI_AGX_G14X_FRG_REGISTERS);
    put_u16le(work + NTASI_AGX_G14X_FRG_REGISTERS + VTX_REGISTER_ARRAY_COUNT,
              (uint16_t)i);
    put_u16le(work + NTASI_AGX_G14X_FRG_REGISTERS + VTX_REGISTER_ARRAY_LENGTH,
              (uint16_t)(i * 12u));

    jp3 = work + NTASI_AGX_G14X_FRG_JOB_PARAMS3;
    put_u64le(jp3 + 0x000, render->isp_dbias_base);
    put_u64le(jp3 + 0x010, render->isp_scissor_base);
    put_u64le(jp3 + 0x020, render->isp_oclqry_base);
    put_u64le(jp3 + 0x158, render->partial_bg.rsrc_spec);
    put_u64le(jp3 + 0x160, render->partial_bg.usc);
    put_u64le(jp3 + 0x188, render->partial_bg.rsrc_spec);
    put_u64le(jp3 + 0x190, render->partial_bg.usc);
    put_u64le(jp3 + 0x198, render->zls_ctrl);
    put_u64le(jp3 + 0x1a0, 0x4040404);
    put_u64le(jp3 + 0x1a8, render->depth.base);
    put_u64le(jp3 + 0x1b0, render->depth.stride);
    put_u64le(jp3 + 0x1b8, render->depth.comp_stride);
    put_u64le(jp3 + 0x1c0, render->depth.base);
    put_u64le(jp3 + 0x1c8, render->depth.base);
    put_u64le(jp3 + 0x1d0, render->depth.comp_base);
    put_u64le(jp3 + 0x1d8, render->stencil.base);
    put_u64le(jp3 + 0x1e0, render->stencil.stride);
    put_u64le(jp3 + 0x1e8, render->stencil.comp_stride);
    put_u64le(jp3 + 0x1f0, render->stencil.base);
    put_u64le(jp3 + 0x1f8, render->stencil.base);
    put_u64le(jp3 + 0x200, render->stencil.comp_base);
    put_u32le(jp3 + 0x218, tile->blocks_per_utile);
    put_u32le(jp3 + 0x220, isp_ctl);
    put_u32le(jp3 + 0x228, render->width_px);
    put_u32le(jp3 + 0x22c, render->height_px);
    put_u64le(jp3 + 0x230, 0x100000);
    put_u64le(jp3 + 0x238, tile->tile_config);
    put_eot_program(jp3 + 0x248, render->partial_eot.rsrc_spec,
                    render->partial_eot.usc);
    put_eot_program(jp3 + 0x268, render->partial_eot.rsrc_spec,
                    render->partial_eot.usc);
    put_u32le(jp3 + 0x288, render->isp_bgobjdepth);
    put_u32le(jp3 + 0x28c, render->isp_bgobjvals);
    put_u32le(jp3 + 0x290, render->sample_size_B);
    put_u64le(jp3 + 0x2b0, render->isp_zls_pixels);

    encoder = work + NTASI_AGX_G14X_FRG_ENCODER_PARAMS;
    put_u32le(encoder + 0x14, UINT32_MAX);
    put_u64le(encoder + 0x18, render->sampler_heap);
    put_u32le(encoder + 0x20, render->sampler_count);
    put_u32le(encoder + 0x24, (uint32_t)render->sampler_count + 1u);
    put_u32le(work + 0xb94,
              (render->flags & NTASI_KMD_UAPI_RENDER_PROCESS_EMPTY_TILES) != 0);
    put_u32le(work + 0xb98, 1);

    meta = work + NTASI_AGX_G14X_FRG_JOB_META;
    put_u64le(meta + 0x04, config->stamp_dva);
    put_u64le(meta + 0x0c, config->fw_stamp_dva);
    put_u32le(meta + 0x14, config->stamp_value);
    put_u32le(meta + 0x18, config->event_slot);
    put_u32le(meta + 0x20, config->flush_stamps ? 1u : 0u);
    put_u32le(meta + 0x28, (uint32_t)config->event_seq);

    put_u64le(work + NTASI_AGX_G14X_FRG_TIMESTAMP_POINTERS,
              config->timestamps_dva + 0x10);
    put_u64le(work + NTASI_AGX_G14X_FRG_TIMESTAMP_POINTERS + 8,
              config->timestamps_dva + 0x18);
    put_u64le(work + NTASI_AGX_G14X_FRG_USER_TIMESTAMP_POINTERS,
              config->user_timestamp_start_dva);
    put_u64le(work + NTASI_AGX_G14X_FRG_USER_TIMESTAMP_POINTERS + 8,
              config->user_timestamp_end_dva);
    work[NTASI_AGX_G14X_FRG_CLIENT_SEQUENCE] = (uint8_t)config->queue_id;

    written = put_fragment_microsequence(buffers->microsequence.data, config,
                                         has_user_timestamps);
    return i == NTASI_AGX_G14X_FRAGMENT_REGISTER_COUNT && written == micro_size ?
        NTASI_AGX_RENDER_WORK_OK : NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;
}

int ntasi_agx_g14x_init_buffer_init(
    const struct ntasi_agx_g14x_init_buffer_config *config,
    struct ntasi_agx_g14x_render_blob output)
{
    volatile uint8_t *bytes;
    size_t i;

    if (config == NULL || output.data == NULL ||
        output.size < NTASI_AGX_G14X_INIT_BUFFER_SIZE ||
        config->vm_slot == 0 || config->vm_slot >= 64 ||
        config->buffer_slot >= 128 || config->block_count == 0 ||
        config->buffer_info_dva == 0 ||
        (config->buffer_info_dva & 7u) != 0)
        return NTASI_AGX_RENDER_WORK_ERR_ARGUMENT;

    /* This packed blob contains a u64 at 0x14.  Clang can lower a constant
     * memset to overlapping x-register stores at 0x04/0x0c/0x14; Windows'
     * kernel alignment checking faults those stores before the serializer can
     * overwrite them bytewise. */
    bytes = output.data;
    for (i = 0; i < NTASI_AGX_G14X_INIT_BUFFER_SIZE; i++)
        bytes[i] = 0;
    put_u32le(output.data, 6);
    put_u32le(output.data + 0x04, config->vm_slot);
    put_u32le(output.data + 0x08, config->buffer_slot);
    put_u32le(output.data + 0x10, config->block_count);
    put_u64le(output.data + 0x14, config->buffer_info_dva);
    put_u32le(output.data + 0x1c, config->vertex_stamp_value);
    return NTASI_AGX_RENDER_WORK_OK;
}
