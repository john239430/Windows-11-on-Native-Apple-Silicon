/* SPDX-License-Identifier: MIT */
#include "agx_render_work.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-render-work: FAIL: %s\n", what);
        exit(1);
    }
}

static uint16_t get_u16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64le(const uint8_t *p)
{
    return (uint64_t)get_u32le(p) | ((uint64_t)get_u32le(p + 4) << 32);
}

static struct ntasi_kmd_uapi_cmd_render valid_render(void)
{
    struct ntasi_kmd_uapi_cmd_render render;

    memset(&render, 0, sizeof(render));
    render.vdm_ctrl_stream_base = UINT64_C(0x1501000000);
    render.vertex_helper.binary = 0x98001;
    render.vertex_helper.cfg = 0x40;
    render.vertex_helper.data = UINT64_C(0x1501100000);
    render.fragment_helper.binary = 0xa8001;
    render.fragment_helper.cfg = 0x80;
    render.fragment_helper.data = UINT64_C(0x1501200000);
    render.isp_scissor_base = UINT64_C(0x1521000000);
    render.isp_dbias_base = UINT64_C(0x1521100000);
    render.isp_oclqry_base = UINT64_C(0x1521200000);
    render.depth.base = UINT64_C(0x1522000000);
    render.depth.comp_base = UINT64_C(0x1522100000);
    render.depth.stride = 0x800;
    render.depth.comp_stride = 0x400;
    render.stencil.base = UINT64_C(0x1523000000);
    render.stencil.comp_base = UINT64_C(0x1523100000);
    render.stencil.stride = 0x400;
    render.stencil.comp_stride = 0x200;
    render.zls_ctrl = UINT64_C(0x123456789);
    render.ppp_multisamplectl = UINT64_C(0x1122334455667788);
    render.sampler_heap = UINT64_C(0x1501300000);
    render.ppp_ctrl = 0x10203;
    render.width_px = 1920;
    render.height_px = 1080;
    render.layers = 1;
    render.sampler_count = 9;
    render.utile_width_px = 32;
    render.utile_height_px = 32;
    render.samples = 1;
    render.sample_size_B = 4;
    render.isp_merge_upper_x = 0x44f00000;
    render.isp_merge_upper_y = 0x44870000;
    render.bg.usc = 0x10000;
    render.bg.rsrc_spec = 0x20000;
    render.eot.usc = 0x30000;
    render.eot.rsrc_spec = 0x40000;
    render.partial_bg.usc = 0x50000;
    render.partial_bg.rsrc_spec = 0x60000;
    render.partial_eot.usc = 0x70000;
    render.partial_eot.rsrc_spec = 0x80000;
    render.isp_zls_pixels = 0x90000;
    render.isp_bgobjdepth = 0xa0000;
    render.isp_bgobjvals = 0xb0000;
    return render;
}

static void test_tile_info(void)
{
    struct ntasi_kmd_uapi_cmd_render render = valid_render();
    struct ntasi_agx_g14x_render_tile_info tile;

    memset(&tile, 0xa5, sizeof(tile));
    check(ntasi_agx_g14x_render_tile_info_build(&render, 2, false, &tile) ==
              NTASI_AGX_RENDER_WORK_OK,
          "build clustered 1920x1080 tile geometry");
    check(tile.clustering && tile.measured_clusters == 2 &&
              tile.effective_clusters == 2,
          "two measured clusters remain enabled");
    check(tile.tiles_x == 60 && tile.tiles_y == 34 && tile.tiles == 2040 &&
              tile.tiles_per_mtile_x == 16 && tile.tiles_per_mtile_y == 12 &&
              tile.tiles_per_mtile == 192,
          "tile and macrotile geometry");
    check(tile.rgn_size == 240 && tile.tilemap_size == 15360 &&
              tile.tpc_stride == 384 && tile.tpc_size == 49152 &&
              tile.tpc_allocation_size == 0xc000 && tile.heapmeta_size == 0x200,
          "region and tail-pointer-cache allocation sizes");
    check(tile.meta1_layer_stride == 1 && tile.meta1_blocks == 1 &&
              tile.layermeta_size == 0 && tile.min_tvb_blocks == 16,
          "cluster metadata and minimum TVB blocks");
    check(tile.cluster_tilemaps_size == 983040 &&
              tile.cluster_meta1_offset == 0 &&
              tile.cluster_meta2_offset == 0x80 &&
              tile.cluster_meta3_offset == 0xc80 &&
              tile.cluster_meta4_offset == 0x3480 &&
              tile.cluster_meta_size == 0x3c80,
          "T6020 clustering allocation and subrange layout");
    check(tile.x_max == 1919 && tile.y_max == 1079 &&
              tile.te_screen == ((34u - 1u) << 12 | (60u - 1u)) &&
              tile.utile_config == 0xa000 && tile.blocks_per_utile == 2,
          "screen, utile, and sample geometry");
    check(tile.tiling_control == 0x180340 && tile.tile_config == 0x280 &&
              tile.target_max == 0x8000,
          "single-layer clustered control words");

    render.flags = NTASI_KMD_UAPI_RENDER_NO_VERTEX_CLUSTERING |
                   NTASI_KMD_UAPI_RENDER_PROCESS_EMPTY_TILES;
    render.layers = 2;
    render.width_px = 1;
    render.height_px = 1;
    render.utile_height_px = 16;
    render.samples = 2;
    render.sample_size_B = 8;
    check(ntasi_agx_g14x_render_tile_info_build(&render, 2, false, &tile) ==
              NTASI_AGX_RENDER_WORK_OK,
          "build explicitly nonclustered layered tile geometry");
    check(!tile.clustering && tile.effective_clusters == 1 &&
              tile.tiles_x == 1 && tile.tiles_y == 1 && tile.rgn_size == 40 &&
              tile.tilemap_size == 5120 && tile.tpc_size == 8192 &&
              tile.layermeta_size == 0x100 && tile.min_tvb_blocks == 8,
          "nonclustered geometry uses one effective cluster");
    check(tile.utile_config == 0x6001 && tile.blocks_per_utile == 4 &&
              tile.tiling_control == 0x180341 && tile.tile_config == 0x10281 &&
              tile.target_max == 0xe001,
          "layered/process-empty/sample controls");

    render = valid_render();
    render.width_px = 16384;
    render.height_px = 16384;
    render.layers = 2048;
    render.utile_width_px = 16;
    render.utile_height_px = 16;
    render.samples = 4;
    render.sample_size_B = 16;
    check(ntasi_agx_g14x_render_tile_info_build(&render, 2, false, &tile) ==
              NTASI_AGX_RENDER_WORK_OK,
          "maximum UAPI geometry stays overflow-safe");
    check(tile.tilemap_size == UINT64_C(10737418240) &&
              tile.tpc_size == UINT64_C(34359738368) &&
              tile.meta1_layer_stride == 161 && tile.min_tvb_blocks == 4103,
          "maximum allocation sizes use 64-bit arithmetic");

    memset(&tile, 0xa5, sizeof(tile));
    render.width_px = 0;
    check(ntasi_agx_g14x_render_tile_info_build(&render, 2, false, &tile) ==
              NTASI_AGX_RENDER_WORK_ERR_ARGUMENT,
          "zero width rejected");
    check(((const uint8_t *)&tile)[0] == 0xa5 &&
              ((const uint8_t *)&tile)[sizeof(tile) - 1] == 0xa5,
          "failed tile validation leaves output untouched");
}

static void setup(struct ntasi_agx_g14x_vertex_config *config,
                  struct ntasi_agx_g14x_vertex_buffers *buffers,
                  struct ntasi_kmd_uapi_cmd_render *render,
                  struct ntasi_agx_g14x_render_tile_info *tile,
                  struct ntasi_agx_g14x_render_scene *scene,
                  struct ntasi_agx_submit_attachment_set *attachments,
                  uint8_t *work, uint8_t *micro)
{
    memset(config, 0, sizeof(*config));
    memset(buffers, 0, sizeof(*buffers));
    memset(scene, 0, sizeof(*scene));
    memset(attachments, 0, sizeof(*attachments));
    memset(work, 0xa5, NTASI_AGX_G14X_VERTEX_WORK_SIZE);
    memset(micro, 0xa5, NTASI_AGX_G14X_VERTEX_MICROSEQ_TS_SIZE);
    *render = valid_render();
    check(ntasi_agx_g14x_render_tile_info_build(render, 2, false, tile) ==
              NTASI_AGX_RENDER_WORK_OK,
          "test fixture tile geometry");

    scene->buffer_slot = 5;
    scene->buffer_info_dva = UINT64_C(0x1500005000);
    scene->scene_dva = UINT64_C(0x1500006000);
    scene->kernel_buffer_dva = UINT64_C(0x150000b000);
    scene->tilemap_dva = UINT64_C(0x1510000000);
    scene->cluster_tilemaps_dva = UINT64_C(0x1510100000);
    scene->tpc_dva = UINT64_C(0x1510200000);
    scene->heapmeta_dva = UINT64_C(0x1510210000);
    scene->layermeta_dva = scene->heapmeta_dva + 0x200;
    scene->cluster_layermeta_dva = UINT64_C(0x1510220000);
    scene->cluster_meta1_dva = scene->cluster_layermeta_dva +
                               tile->cluster_meta1_offset;
    scene->cluster_meta2_dva = scene->cluster_layermeta_dva +
                               tile->cluster_meta2_offset;
    scene->cluster_meta3_dva = scene->cluster_layermeta_dva +
                               tile->cluster_meta3_offset;
    scene->cluster_meta4_dva = scene->cluster_layermeta_dva +
                               tile->cluster_meta4_offset;
    scene->preempt_dva = UINT64_C(0x1500007000);
    scene->preempt_size = NTASI_AGX_T6020_RENDER_PREEMPT_SIZE;

    attachments->count = 1;
    attachments->items[0].address = UINT64_C(0x1510300000);
    attachments->items[0].cache_lines = 3;
    attachments->items[0].unk_c = 0x17;
    attachments->items[0].unk_e = 1;

    config->render = render;
    config->tile_info = tile;
    config->scene = scene;
    config->attachments = attachments;
    config->work_command_dva = UINT64_C(0x1500000000);
    config->microsequence_dva = UINT64_C(0x1500001000);
    config->notifier_dva = UINT64_C(0x1500002000);
    config->queue_info_dva = UINT64_C(0x1500003000);
    config->stats_dva = UINT64_C(0x1500004004);
    config->timestamps_dva = UINT64_C(0x1500009000);
    config->stamp_dva = UINT64_C(0x150000a000);
    config->fw_stamp_dva = UINT64_C(0x150000a004);
    config->queue_id = 0x1234;
    config->vm_slot = 7;
    config->counter = UINT64_C(0x1122334455667788);
    config->event_seq = UINT64_C(0x0102030405060708);
    config->stamp_value = 0xa1b2c300;
    config->event_slot = 42;
    config->fragment_stamp_value = 0xd1e2f300;
    config->fragment_event_slot = 43;
    config->flush_stamps = true;
    config->usc_exec_base = UINT64_C(0x1100000000);

    buffers->work_command.data = work;
    buffers->work_command.size = NTASI_AGX_G14X_VERTEX_WORK_SIZE;
    buffers->microsequence.data = micro;
    buffers->microsequence.size = NTASI_AGX_G14X_VERTEX_MICROSEQ_TS_SIZE;
}

static void test_vertex_without_timestamps(void)
{
    struct ntasi_agx_g14x_vertex_config config;
    struct ntasi_agx_g14x_vertex_buffers buffers;
    struct ntasi_kmd_uapi_cmd_render render;
    struct ntasi_agx_g14x_render_tile_info tile;
    struct ntasi_agx_g14x_render_scene scene;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G14X_VERTEX_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G14X_VERTEX_MICROSEQ_TS_SIZE];
    uint32_t i;
    const uint32_t numbers[NTASI_AGX_G14X_VERTEX_REGISTER_COUNT] = {
        0x10141, 0x1c039, 0x1c9c8, 0x1c041, 0x1c9d0, 0x1c0a1,
        0x1c031, 0x1c9c0, 0x1c051, 0x1c061, 0x10149, 0x10139,
        0x10111, 0x1c9b0, 0x10119, 0x1c9b8, 0x1c958, 0x1c950,
        0x1c930, 0x1c880, 0x1c898, 0x1c948, 0x1c888, 0x1c890,
        0x1c918, 0x1c079, 0x1c9d8, 0x1c089, 0x1c9e0, 0x16c41,
        0x1ca40, 0x1c9a8, 0x1c920, 0x10151, 0x1c199, 0x1c1a1,
        0x1c1a9, 0x1c1b1, 0x1c1b9, 0x10061, 0x11801, 0x11809,
        0x11f71, 0x1c0b1, 0x1c850, 0x10131, 0x10121, 0x10129,
        0x101b9, 0x1c069, 0x1c071, 0x1c081, 0x1c0a9, 0x10171,
        0x10169, 0x12099, 0x1c9e8,
    };

    setup(&config, &buffers, &render, &tile, &scene, &attachments,
          work, micro);
    check(ntasi_agx_g14x_vertex_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_OK,
          "materialize G14X vertex work without user timestamps");
    check(get_u32le(work) == 0 && get_u64le(work + 4) == config.counter &&
              get_u32le(work + 0x0c) == config.vm_slot &&
              get_u64le(work + NTASI_AGX_G14X_VTX_NOTIFIER) ==
                  config.notifier_dva &&
              get_u32le(work + 0x1c) == scene.buffer_slot &&
              get_u64le(work + 0x24) == scene.buffer_info_dva &&
              get_u64le(work + 0x2c) == scene.scene_dva,
          "RunVertex prefix and retained scene pointers");
    for (i = 0; i < NTASI_AGX_G14X_VERTEX_REGISTER_COUNT; i++) {
        check(get_u32le(work + NTASI_AGX_G14X_VTX_REGISTERS + i * 12u) ==
                  numbers[i],
              "source-pinned G14X vertex register order");
    }
    check(get_u64le(work + NTASI_AGX_G14X_VTX_REGISTERS + 0x700) ==
                  config.work_command_dva + NTASI_AGX_G14X_VTX_REGISTERS &&
              get_u16le(work + NTASI_AGX_G14X_VTX_REGISTERS + 0x708) == 57 &&
              get_u16le(work + NTASI_AGX_G14X_VTX_REGISTERS + 0x70a) == 684,
          "RegisterArray self pointer/count/length");
    check(get_u64le(work + NTASI_AGX_G14X_VTX_REGISTERS + 5u * 12u + 4u) ==
                  scene.tpc_dva &&
              get_u64le(work + NTASI_AGX_G14X_VTX_REGISTERS + 17u * 12u + 4u) ==
                  ((scene.preempt_dva + NTASI_AGX_T6020_RENDER_PREEMPT1_SIZE +
                    NTASI_AGX_T6020_RENDER_PREEMPT2_SIZE) |
                   UINT64_C(0x0004000000000000)) &&
              get_u64le(work + NTASI_AGX_G14X_VTX_REGISTERS + 47u * 12u + 4u) ==
                  ((uint64_t)tile.x_max | ((uint64_t)tile.y_max << 16)),
          "source-pinned TPC/preempt/screen register values");
    check(get_u64le(work + NTASI_AGX_G14X_VTX_TPC) == scene.tpc_dva &&
              get_u64le(work + NTASI_AGX_G14X_VTX_TPC + 8) == tile.tpc_size &&
              get_u64le(work + NTASI_AGX_G14X_VTX_MICROSEQUENCE) ==
                  config.microsequence_dva &&
              get_u32le(work + NTASI_AGX_G14X_VTX_MICROSEQUENCE + 8) ==
                  NTASI_AGX_G14X_VERTEX_MICROSEQ_SIZE,
          "TPC and microsequence descriptors");
    check(get_u64le(work + NTASI_AGX_G14X_VTX_JOB_PARAMS2 + 0x1c) ==
                  scene.preempt_dva &&
              get_u32le(work + NTASI_AGX_G14X_VTX_ENCODER_PARAMS + 0x14) ==
                  UINT32_MAX &&
              get_u64le(work + NTASI_AGX_G14X_VTX_ENCODER_PARAMS + 0x18) ==
                  render.sampler_heap,
          "JobParameters2 and EncoderParams");
    check(get_u64le(work + NTASI_AGX_G14X_VTX_JOB_META + 4) ==
                  config.stamp_dva &&
              get_u64le(work + NTASI_AGX_G14X_VTX_JOB_META + 0xc) ==
                  config.fw_stamp_dva &&
              get_u32le(work + NTASI_AGX_G14X_VTX_JOB_META + 0x20) == 1 &&
              work[NTASI_AGX_G14X_VTX_CLIENT_SEQUENCE] == 0x34,
          "JobMeta and client sequence");
    check(get_u32le(micro) == 0x22 &&
              get_u64le(micro + 0x14) ==
                  config.work_command_dva + NTASI_AGX_G14X_VTX_REGISTERS &&
              get_u64le(micro + 0x2c) == config.stats_dva &&
              get_u64le(micro + 0x188) == config.notifier_dva + 0xa8 &&
              get_u32le(micro + 0x194) == 0x02 &&
              get_u32le(micro + 0x198) == 0x23 &&
              get_u64le(micro + 0x198 + 0x14) == config.stats_dva &&
              get_u32le(micro + 0x198 + 0x6c) ==
                  (uint32_t)(int32_t)-0x198 &&
              get_u32le(micro + 0x21c) == 0x40000018,
          "minimal Start/Wait2/Finalize/Retire vertex microsequence");
    check(get_u64le(micro + 0x78) == attachments.items[0].address &&
              get_u32le(micro + 0x178) == 1 &&
              get_u32le(micro + 0x198 + 0x70) == 1,
          "vertex attachment table and finalize marker");
}

static void test_vertex_with_timestamps(void)
{
    struct ntasi_agx_g14x_vertex_config config;
    struct ntasi_agx_g14x_vertex_buffers buffers;
    struct ntasi_kmd_uapi_cmd_render render;
    struct ntasi_agx_g14x_render_tile_info tile;
    struct ntasi_agx_g14x_render_scene scene;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G14X_VERTEX_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G14X_VERTEX_MICROSEQ_TS_SIZE];

    setup(&config, &buffers, &render, &tile, &scene, &attachments,
          work, micro);
    config.user_timestamp_start_dva = UINT64_C(0x1510060000);
    config.user_timestamp_end_dva = UINT64_C(0x1510060008);
    check(ntasi_agx_g14x_vertex_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_OK,
          "materialize timestamped G14X vertex work");
    check(get_u32le(work + NTASI_AGX_G14X_VTX_MICROSEQUENCE + 8) ==
                  NTASI_AGX_G14X_VERTEX_MICROSEQ_TS_SIZE &&
              get_u64le(work + NTASI_AGX_G14X_VTX_USER_TIMESTAMP_POINTERS) ==
                  config.user_timestamp_start_dva,
          "timestamp-enabled vertex WorkCommand pointers");
    check(get_u32le(micro + 0x194) == 0x80000019 &&
              get_u64le(micro + 0x194 + 0x14) ==
                  config.work_command_dva + NTASI_AGX_G14X_VTX_TIMESTAMP_POINTERS &&
              get_u32le(micro + 0x1d0) == 0x02 &&
              get_u32le(micro + 0x1d4) == 0x19 &&
              get_u32le(micro + 0x210) == 0x23 &&
              get_u32le(micro + 0x210 + 0x6c) ==
                  (uint32_t)(int32_t)-0x210 &&
              get_u32le(micro + 0x294) == 0x40000018,
          "timestamped vertex microsequence shape");
}

static void test_vertex_single_cluster_partition(void)
{
    struct ntasi_agx_g14x_vertex_config config;
    struct ntasi_agx_g14x_vertex_buffers buffers;
    struct ntasi_kmd_uapi_cmd_render render;
    struct ntasi_agx_g14x_render_tile_info tile;
    struct ntasi_agx_g14x_render_scene scene;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G14X_VERTEX_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G14X_VERTEX_MICROSEQ_TS_SIZE];

    setup(&config, &buffers, &render, &tile, &scene, &attachments,
          work, micro);
    check(ntasi_agx_g14x_render_tile_info_build(&render, 1, false, &tile) ==
              NTASI_AGX_RENDER_WORK_OK,
          "build single-cluster render geometry");
    scene.cluster_tilemaps_dva = 0;
    scene.cluster_layermeta_dva = 0;
    scene.cluster_meta1_dva = 0;
    scene.cluster_meta2_dva = 0;
    scene.cluster_meta3_dva = 0;
    scene.cluster_meta4_dva = 0;
    scene.preempt_size = 0x800;
    check(ntasi_agx_g14x_vertex_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_OK,
          "materialize the T6020 single-cluster preemption partition");
    check(get_u64le(work + NTASI_AGX_G14X_VTX_REGISTERS + 14u * 12u + 4u) ==
                  scene.preempt_dva + 0x540 &&
              get_u64le(work + NTASI_AGX_G14X_VTX_REGISTERS + 17u * 12u + 4u) ==
                  ((scene.preempt_dva + 0x540 + 0x280) |
                   UINT64_C(0x0004000000000000)),
          "single-cluster preempt2/preempt3 offsets use one allocation slice");
}

static void test_fail_closed_atomicity(void)
{
    struct ntasi_agx_g14x_vertex_config config;
    struct ntasi_agx_g14x_vertex_buffers buffers;
    struct ntasi_kmd_uapi_cmd_render render;
    struct ntasi_agx_g14x_render_tile_info tile;
    struct ntasi_agx_g14x_render_scene scene;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G14X_VERTEX_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G14X_VERTEX_MICROSEQ_TS_SIZE];

    setup(&config, &buffers, &render, &tile, &scene, &attachments,
          work, micro);
    render.vdm_ctrl_stream_base = 0;
    check(ntasi_agx_g14x_vertex_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_ERR_STREAM,
          "empty VDM control stream rejected");
    check(work[0] == 0xa5 && work[sizeof(work) - 1] == 0xa5 &&
              micro[0] == 0xa5 && micro[sizeof(micro) - 1] == 0xa5,
          "stream rejection mutates no output");

    setup(&config, &buffers, &render, &tile, &scene, &attachments,
          work, micro);
    config.microsequence_dva = config.work_command_dva + 0x100;
    check(ntasi_agx_g14x_vertex_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_ERR_OVERLAP,
          "overlapping vertex output DVAs rejected");
    check(work[0] == 0xa5 && micro[0] == 0xa5,
          "DVA overlap rejection is atomic");

    setup(&config, &buffers, &render, &tile, &scene, &attachments,
          work, micro);
    buffers.microsequence.data = work + 8;
    check(ntasi_agx_g14x_vertex_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_ERR_OVERLAP,
          "overlapping vertex CPU outputs rejected");

    setup(&config, &buffers, &render, &tile, &scene, &attachments,
          work, micro);
    tile.rgn_size++;
    check(ntasi_agx_g14x_vertex_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_ERR_ARGUMENT,
          "tile information not produced by the source-pinned builder rejected");
    check(work[0] == 0xa5 && micro[0] == 0xa5,
          "tile-contract rejection is atomic");
}

static void setup_fragment(
    struct ntasi_agx_g14x_fragment_config *config,
    struct ntasi_agx_g14x_fragment_buffers *buffers,
    struct ntasi_kmd_uapi_cmd_render *render,
    struct ntasi_agx_g14x_render_tile_info *tile,
    struct ntasi_agx_g14x_render_scene *scene,
    struct ntasi_agx_submit_attachment_set *attachments,
    uint8_t *work, uint8_t *micro)
{
    memset(config, 0, sizeof(*config));
    memset(buffers, 0, sizeof(*buffers));
    memset(scene, 0, sizeof(*scene));
    memset(attachments, 0, sizeof(*attachments));
    memset(work, 0xa5, NTASI_AGX_G14X_FRAGMENT_WORK_SIZE);
    memset(micro, 0xa5, NTASI_AGX_G14X_FRAGMENT_MICROSEQ_TS_SIZE);
    *render = valid_render();
    check(ntasi_agx_g14x_render_tile_info_build(render, 2, false, tile) ==
              NTASI_AGX_RENDER_WORK_OK,
          "fragment fixture tile geometry");

    scene->buffer_slot = 5;
    scene->buffer_info_dva = UINT64_C(0x1530005000);
    scene->scene_dva = UINT64_C(0x1530006000);
    scene->kernel_buffer_dva = UINT64_C(0x153000b000);
    scene->tilemap_dva = UINT64_C(0x1540000000);
    scene->cluster_tilemaps_dva = UINT64_C(0x1540100000);
    scene->tpc_dva = UINT64_C(0x1540200000);
    scene->heapmeta_dva = UINT64_C(0x1540210000);
    scene->layermeta_dva = scene->heapmeta_dva + 0x200;
    scene->cluster_layermeta_dva = UINT64_C(0x1540220000);
    scene->cluster_meta1_dva = scene->cluster_layermeta_dva +
                               tile->cluster_meta1_offset;
    scene->cluster_meta2_dva = scene->cluster_layermeta_dva +
                               tile->cluster_meta2_offset;
    scene->cluster_meta3_dva = scene->cluster_layermeta_dva +
                               tile->cluster_meta3_offset;
    scene->cluster_meta4_dva = scene->cluster_layermeta_dva +
                               tile->cluster_meta4_offset;
    scene->preempt_dva = UINT64_C(0x1530007000);
    scene->preempt_size = NTASI_AGX_T6020_RENDER_PREEMPT_SIZE;

    attachments->count = 1;
    attachments->items[0].address = UINT64_C(0x1540300000);
    attachments->items[0].cache_lines = 4;
    attachments->items[0].unk_c = 0x17;
    attachments->items[0].unk_e = 1;

    config->render = render;
    config->tile_info = tile;
    config->scene = scene;
    config->attachments = attachments;
    config->work_command_dva = UINT64_C(0x1530000000);
    config->microsequence_dva = UINT64_C(0x1530001000);
    config->notifier_dva = UINT64_C(0x1530002000);
    config->queue_info_dva = UINT64_C(0x1530003000);
    config->stats_dva = UINT64_C(0x1530004008);
    config->timestamps_dva = UINT64_C(0x1530009000);
    config->stamp_dva = UINT64_C(0x153000a000);
    config->fw_stamp_dva = UINT64_C(0x153000a004);
    config->aux_fb_dva = UINT64_C(0x1550000000);
    config->queue_id = 0x5678;
    config->vm_slot = 8;
    config->counter = UINT64_C(0x8877665544332211);
    config->event_seq = UINT64_C(0x0807060504030201);
    config->stamp_value = 0xc1d2e300;
    config->event_slot = 43;
    config->flush_stamps = true;
    config->usc_exec_base = UINT64_C(0x1100000000);

    buffers->work_command.data = work;
    buffers->work_command.size = NTASI_AGX_G14X_FRAGMENT_WORK_SIZE;
    buffers->microsequence.data = micro;
    buffers->microsequence.size = NTASI_AGX_G14X_FRAGMENT_MICROSEQ_TS_SIZE;
}

static void test_fragment_without_timestamps(void)
{
    struct ntasi_agx_g14x_fragment_config config;
    struct ntasi_agx_g14x_fragment_buffers buffers;
    struct ntasi_kmd_uapi_cmd_render render;
    struct ntasi_agx_g14x_render_tile_info tile;
    struct ntasi_agx_g14x_render_scene scene;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G14X_FRAGMENT_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G14X_FRAGMENT_MICROSEQ_TS_SIZE];
    uint32_t i;
    const uint32_t numbers[NTASI_AGX_G14X_FRAGMENT_REGISTER_COUNT] = {
        0x1739, 0x10009, 0x15379, 0x15381, 0x15369, 0x15371,
        0x15131, 0x15139, 0x100a1, 0x15069, 0x15071, 0x16058,
        0x10019, 0x100b1, 0x16030, 0x100d9, 0x16098, 0x15109,
        0x15101, 0x15021, 0x15211, 0x15049, 0x10051, 0x15321,
        0x15301, 0x15309, 0x15311, 0x15319, 0x15349, 0x15351,
        0x15329, 0x15331, 0x15339, 0x15341, 0x15231, 0x15221,
        0x15239, 0x15229, 0x15401, 0x15421, 0x15409, 0x15429,
        0x153c1, 0x15411, 0x153c9, 0x15431, 0x153d1, 0x15419,
        0x153d9, 0x15439, 0x16429, 0x16060, 0x16431, 0x10039,
        0x16451, 0x11821, 0x11829, 0x11f79, 0x15359, 0x10069,
        0x16020, 0x16461, 0x16090, 0x120a1, 0x160a8, 0x16068,
        0x160b8,
    };

    setup_fragment(&config, &buffers, &render, &tile, &scene,
                   &attachments, work, micro);
    check(ntasi_agx_g14x_fragment_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_OK,
          "materialize G14X fragment work without user timestamps");
    check(get_u32le(work) == 1 && get_u64le(work + 4) == config.counter &&
              get_u32le(work + 0x0c) == config.vm_slot &&
              get_u64le(work + NTASI_AGX_G14X_FRG_MICROSEQUENCE) ==
                  config.microsequence_dva &&
              get_u32le(work + NTASI_AGX_G14X_FRG_MICROSEQUENCE + 8) ==
                  NTASI_AGX_G14X_FRAGMENT_MICROSEQ_SIZE &&
              get_u64le(work + 0x40) == scene.tilemap_dva &&
              get_u64le(work + 0x78) == tile.tiles,
          "RunFragment prefix and tile geometry");
    for (i = 0; i < NTASI_AGX_G14X_FRAGMENT_REGISTER_COUNT; i++) {
        check(get_u32le(work + NTASI_AGX_G14X_FRG_REGISTERS + i * 12u) ==
                  numbers[i],
              "source-pinned G14X fragment register order");
    }
    check(get_u64le(work + NTASI_AGX_G14X_FRG_REGISTERS + 0x700) ==
                  config.work_command_dva + NTASI_AGX_G14X_FRG_REGISTERS &&
              get_u16le(work + NTASI_AGX_G14X_FRG_REGISTERS + 0x708) == 67 &&
              get_u16le(work + NTASI_AGX_G14X_FRG_REGISTERS + 0x70a) == 804,
          "fragment RegisterArray self pointer/count/length");
    check(get_u64le(work + NTASI_AGX_G14X_FRG_REGISTERS + 19u * 12u + 4u) ==
                  0xc000 &&
              get_u64le(work + NTASI_AGX_G14X_FRG_REGISTERS + 61u * 12u + 4u) ==
                  config.aux_fb_dva &&
              get_u64le(work + NTASI_AGX_G14X_FRG_REGISTERS + 65u * 12u + 4u) ==
                  tile.fragment_tile_config,
          "ISP control, auxiliary framebuffer, and G14X tile registers");
    check(get_u64le(work + NTASI_AGX_G14X_FRG_JOB_PARAMS3 + 0x000) ==
                  render.isp_dbias_base &&
              get_u64le(work + NTASI_AGX_G14X_FRG_JOB_PARAMS3 + 0x010) ==
                  render.isp_scissor_base &&
              get_u64le(work + NTASI_AGX_G14X_FRG_JOB_PARAMS3 + 0x198) ==
                  render.zls_ctrl &&
              get_u32le(work + NTASI_AGX_G14X_FRG_JOB_PARAMS3 + 0x254) ==
                  render.partial_eot.rsrc_spec &&
              get_u32le(work + NTASI_AGX_G14X_FRG_JOB_PARAMS3 + 0x25c) ==
                  render.partial_eot.usc &&
              get_u64le(work + NTASI_AGX_G14X_FRG_JOB_PARAMS3 + 0x2b0) ==
                  render.isp_zls_pixels,
          "JobParameters3 reload and partial-EOT fields");
    check(get_u64le(work + NTASI_AGX_G14X_FRG_JOB_META + 4) ==
                  config.stamp_dva &&
              get_u32le(work + NTASI_AGX_G14X_FRG_JOB_META + 0x20) == 1 &&
              get_u64le(work + NTASI_AGX_G14X_FRG_TIMESTAMP_POINTERS) ==
                  config.timestamps_dva + 0x10 &&
              work[NTASI_AGX_G14X_FRG_CLIENT_SEQUENCE] == 0x78,
          "fragment JobMeta, shared timestamps, and client sequence");
    check(get_u32le(micro) == 0x24 &&
              get_u64le(micro + 0x14) ==
                  config.work_command_dva + NTASI_AGX_G14X_FRG_REGISTERS &&
              get_u64le(micro + 0x24) == config.stats_dva &&
              get_u64le(micro + 0x4c) == config.work_command_dva &&
              get_u64le(micro + 0x1ac) == config.notifier_dva + 0xa8 &&
              get_u32le(micro + 0x1b4) == 0x02 &&
              get_u32le(micro + 0x1b8) == 0x25 &&
              get_u64le(micro + 0x1b8 + 0x34) == config.stats_dva &&
              get_u32le(micro + 0x1b8 + 0x9c) ==
                  (uint32_t)(int32_t)-0x1b8 &&
              get_u32le(micro + 0x26c) == 0x40000018,
          "minimal fragment Start/Wait2/Finalize/Retire microsequence");
    check(get_u64le(micro + 0x9c) == attachments.items[0].address &&
              get_u32le(micro + 0x19c) == 1 &&
              get_u32le(micro + 0x1b8 + 0xa0) == 1,
          "fragment attachment table and finalize marker");
}

static void test_fragment_with_timestamps(void)
{
    struct ntasi_agx_g14x_fragment_config config;
    struct ntasi_agx_g14x_fragment_buffers buffers;
    struct ntasi_kmd_uapi_cmd_render render;
    struct ntasi_agx_g14x_render_tile_info tile;
    struct ntasi_agx_g14x_render_scene scene;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G14X_FRAGMENT_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G14X_FRAGMENT_MICROSEQ_TS_SIZE];

    setup_fragment(&config, &buffers, &render, &tile, &scene,
                   &attachments, work, micro);
    config.user_timestamp_start_dva = UINT64_C(0x1560000000);
    config.user_timestamp_end_dva = UINT64_C(0x1560000008);
    check(ntasi_agx_g14x_fragment_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_OK,
          "materialize timestamped G14X fragment work");
    check(get_u32le(work + NTASI_AGX_G14X_FRG_MICROSEQUENCE + 8) ==
                  NTASI_AGX_G14X_FRAGMENT_MICROSEQ_TS_SIZE &&
              get_u64le(work + NTASI_AGX_G14X_FRG_USER_TIMESTAMP_POINTERS) ==
                  config.user_timestamp_start_dva,
          "timestamp-enabled fragment WorkCommand pointers");
    check(get_u32le(micro + 0x1b4) == 0x80000019 &&
              get_u64le(micro + 0x1b4 + 0x14) ==
                  config.work_command_dva + NTASI_AGX_G14X_FRG_TIMESTAMP_POINTERS &&
              get_u32le(micro + 0x1f0) == 0x02 &&
              get_u32le(micro + 0x1f4) == 0x19 &&
              get_u32le(micro + 0x230) == 0x25 &&
              get_u32le(micro + 0x230 + 0x9c) ==
                  (uint32_t)(int32_t)-0x230 &&
              get_u32le(micro + 0x2e4) == 0x40000018,
          "timestamped fragment microsequence shape");
}

static void test_fragment_fail_closed(void)
{
    struct ntasi_agx_g14x_fragment_config config;
    struct ntasi_agx_g14x_fragment_buffers buffers;
    struct ntasi_kmd_uapi_cmd_render render;
    struct ntasi_agx_g14x_render_tile_info tile;
    struct ntasi_agx_g14x_render_scene scene;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G14X_FRAGMENT_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G14X_FRAGMENT_MICROSEQ_TS_SIZE];

    setup_fragment(&config, &buffers, &render, &tile, &scene,
                   &attachments, work, micro);
    config.aux_fb_dva = config.work_command_dva;
    check(ntasi_agx_g14x_fragment_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_ERR_OVERLAP,
          "overlapping fragment auxiliary framebuffer rejected");
    check(work[0] == 0xa5 && work[sizeof(work) - 1] == 0xa5 &&
              micro[0] == 0xa5 && micro[sizeof(micro) - 1] == 0xa5,
          "fragment DVA rejection mutates no output");

    setup_fragment(&config, &buffers, &render, &tile, &scene,
                   &attachments, work, micro);
    buffers.microsequence.data = work + 8;
    check(ntasi_agx_g14x_fragment_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_ERR_OVERLAP,
          "overlapping fragment CPU outputs rejected");
}

static void test_init_buffer(void)
{
    struct ntasi_agx_g14x_init_buffer_config config;
    struct ntasi_agx_g14x_render_blob output;
    uint8_t bytes[NTASI_AGX_G14X_INIT_BUFFER_SIZE];

    memset(&config, 0, sizeof(config));
    memset(bytes, 0xa5, sizeof(bytes));
    config.vm_slot = 7;
    config.buffer_slot = 5;
    config.block_count = 16;
    config.buffer_info_dva = UINT64_C(0x1500005000);
    config.vertex_stamp_value = 0xa1b2c300;
    output.data = bytes;
    output.size = sizeof(bytes);
    check(ntasi_agx_g14x_init_buffer_init(&config, output) ==
              NTASI_AGX_RENDER_WORK_OK,
          "materialize optional InitBuffer command");
    check(get_u32le(bytes) == 6 && get_u32le(bytes + 4) == 7 &&
              get_u32le(bytes + 8) == 5 && get_u32le(bytes + 0xc) == 0 &&
              get_u32le(bytes + 0x10) == 16 &&
              get_u64le(bytes + 0x14) == config.buffer_info_dva &&
              get_u32le(bytes + 0x1c) == config.vertex_stamp_value,
          "exact G14X InitBuffer fields");

    memset(bytes, 0xa5, sizeof(bytes));
    config.block_count = 0;
    check(ntasi_agx_g14x_init_buffer_init(&config, output) ==
              NTASI_AGX_RENDER_WORK_ERR_ARGUMENT && bytes[0] == 0xa5 &&
              bytes[sizeof(bytes) - 1] == 0xa5,
          "invalid InitBuffer fails without mutation");
}

int main(void)
{
    check(NTASI_AGX_T6020_RENDER_PREEMPT_SIZE == 0x1800 &&
              ntasi_agx_g14x_vertex_microsequence_size(false) == 0x220 &&
              ntasi_agx_g14x_vertex_microsequence_size(true) == 0x298 &&
              ntasi_agx_g14x_fragment_microsequence_size(false) == 0x270 &&
              ntasi_agx_g14x_fragment_microsequence_size(true) == 0x2e8,
          "T6020 preemption and G14X render microsequence sizes");
    test_tile_info();
    test_vertex_without_timestamps();
    test_vertex_with_timestamps();
    test_vertex_single_cluster_partition();
    test_fail_closed_atomicity();
    test_fragment_without_timestamps();
    test_fragment_with_timestamps();
    test_fragment_fail_closed();
    test_init_buffer();
    printf("agx-render-work: exact G14X/V13_5 tile+vertex+fragment layouts passed\n");
    return 0;
}
