/* SPDX-License-Identifier: MIT */
/* G13 fw 13.5 command layouts, derived from the version-selected field lists
 * in drm/asahi fw/{compute,vertex,fragment,microseq}.rs and queue/{compute,
 * render}.rs with the packed pointer/U64 wrappers, not from this C. */
#include "agx_compute_work.h"
#include "agx_render_work.h"
#include "agx_submission_memory.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agxw-g13-command: FAIL: %s\n", what);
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

static int all_zero(const uint8_t *p, size_t size)
{
    size_t i;

    for (i = 0; i < size; i++) {
        if (p[i] != 0)
            return 0;
    }
    return 1;
}

static void test_sizes(void)
{
    _Static_assert(NTASI_AGX_G13_COMPUTE_WORK_SIZE == 0x31c,
                   "RunCompute G13 natural C size");
    _Static_assert(NTASI_AGX_G13_COMPUTE_MICROSEQ_SIZE == 0x1f0,
                   "G13 compute microsequence");
    _Static_assert(NTASI_AGX_G13_COMPUTE_MICROSEQ_TS_SIZE == 0x268,
                   "G13 compute timestamp microsequence");
    _Static_assert(NTASI_AGX_G13_VERTEX_WORK_SIZE == 0x608,
                   "RunVertex G13 size");
    _Static_assert(NTASI_AGX_G13_VERTEX_MICROSEQ_SIZE == 0x218,
                   "G13 vertex microsequence");
    _Static_assert(NTASI_AGX_G13_VERTEX_MICROSEQ_TS_SIZE == 0x290,
                   "G13 vertex timestamp microsequence");
    _Static_assert(NTASI_AGX_G13_FRAGMENT_WORK_SIZE == 0x96c,
                   "RunFragment G13 size");
    _Static_assert(NTASI_AGX_G13_FRAGMENT_MICROSEQ_SIZE == 0x268,
                   "G13 fragment microsequence");
    _Static_assert(NTASI_AGX_G13_FRAGMENT_MICROSEQ_TS_SIZE == 0x2e0,
                   "G13 fragment timestamp microsequence");
    _Static_assert(NTASI_AGX_G13_SCENE_SIZE == 0x48,
                   "buffer::Scene G13 size");
    _Static_assert(NTASI_AGX_T6000_COMPUTE_PREEMPT_SIZE == 0x3bd20u,
                   "G13 compute preempt buffer");
    _Static_assert(NTASI_AGX_T6000_RENDER_PREEMPT_UNIT_SIZE == 0x7e0u,
                   "G13 render preempt unit");

    check(ntasi_agx_compute_work_size(13) == 0x31c &&
              ntasi_agx_compute_work_size(0) == 0x87c &&
              ntasi_agx_compute_microsequence_size(13, false) == 0x1f0 &&
              ntasi_agx_compute_microsequence_size(13, true) == 0x268 &&
              ntasi_agx_vertex_work_size(13) == 0x608 &&
              ntasi_agx_vertex_microsequence_size(13, false) == 0x218 &&
              ntasi_agx_vertex_microsequence_size(13, true) == 0x290 &&
              ntasi_agx_fragment_work_size(13) == 0x96c &&
              ntasi_agx_fragment_microsequence_size(13, false) == 0x268 &&
              ntasi_agx_fragment_microsequence_size(13, true) == 0x2e0 &&
              ntasi_agx_render_preempt_size(13, 2) == 0x17a0 &&
              ntasi_agx_render_preempt_size(13, 1) == 0x7e0 &&
              ntasi_agx_render_preempt_size(0, 2) == 0x1800,
          "generation-selected command sizes");
}

static void compute_setup(struct ntasi_agx_g14x_compute_config *config,
                          struct ntasi_agx_g14x_compute_buffers *buffers,
                          struct ntasi_agx_submit_attachment_set *attachments,
                          uint8_t *work, uint8_t *micro)
{
    memset(config, 0, sizeof(*config));
    memset(buffers, 0, sizeof(*buffers));
    memset(attachments, 0, sizeof(*attachments));
    memset(work, 0xa5, NTASI_AGX_G13_COMPUTE_WORK_SIZE);
    memset(micro, 0xa5, NTASI_AGX_G13_COMPUTE_MICROSEQ_TS_SIZE);

    config->gpu_generation = NTASI_AGX_GPU_GENERATION_G13;
    config->work_command_dva = UINT64_C(0xffffffae10000000);
    config->microsequence_dva = UINT64_C(0xffffffae10001000);
    config->notifier_dva = UINT64_C(0xffffffae10002000);
    config->queue_info_dva = UINT64_C(0xffffffae10003000);
    config->stats_dva = UINT64_C(0xffffffae10004000);
    config->preempt_dva = UINT64_C(0xffffffae10008000);
    config->preempt_size = NTASI_AGX_T6000_COMPUTE_PREEMPT_SIZE;
    config->timestamps_dva = UINT64_C(0xffffffae10050000);
    config->stamp_dva = UINT64_C(0xffffffae10051000);
    config->fw_stamp_dva = UINT64_C(0xffffffae10051004);
    config->queue_id = 0x1234;
    config->vm_slot = 7;
    config->counter = UINT64_C(0x1122334455667788);
    config->event_seq = UINT64_C(0x0102030405060708);
    config->stamp_value = 0xa1b2c300;
    config->event_slot = 42;
    config->flush_stamps = true;
    config->cdm_ctrl_stream_base = UINT64_C(0x1500010000);
    config->cdm_ctrl_stream_end = UINT64_C(0x1500011000);
    config->usc_exec_base = UINT64_C(0x1100000000);
    config->helper_binary = 0x98001;
    config->helper_data = UINT64_C(0x1500020000);
    config->helper_cfg = 0x40;
    config->sampler_heap = UINT64_C(0x1500030000);
    config->sampler_count = 9;
    config->attachments = attachments;

    attachments->count = 1;
    attachments->items[0].address = UINT64_C(0x1500040000);
    attachments->items[0].cache_lines = 3;
    attachments->items[0].unk_c = 0x17;
    attachments->items[0].unk_e = 1;

    buffers->work_command.data = work;
    buffers->work_command.size = NTASI_AGX_G13_COMPUTE_WORK_SIZE;
    buffers->microsequence.data = micro;
    buffers->microsequence.size = NTASI_AGX_G13_COMPUTE_MICROSEQ_TS_SIZE;
}

static void test_compute_g13(void)
{
    struct ntasi_agx_g14x_compute_config config;
    struct ntasi_agx_g14x_compute_buffers buffers;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G13_COMPUTE_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G13_COMPUTE_MICROSEQ_TS_SIZE];
    uint64_t preempt2;
    uint64_t base;
    uint8_t *jp1;
    uint8_t *jp2;

    compute_setup(&config, &buffers, &attachments, work, micro);
    check(ntasi_agx_g14x_compute_work_init(&config, &buffers) ==
              NTASI_AGX_COMPUTE_WORK_OK,
          "materialize G13 RunCompute without user timestamps");
    base = config.work_command_dva;
    preempt2 = config.preempt_dva + NTASI_AGX_T6000_COMPUTE_PREEMPT1_SIZE;
    jp1 = work + NTASI_AGX_G13_CP_JOB_PARAMS1;
    jp2 = work + NTASI_AGX_G13_CP_JOB_PARAMS2;

    check(get_u32le(work) == 3 && get_u64le(work + 4) == config.counter &&
              get_u32le(work + 0x0c) == 0 &&
              get_u32le(work + 0x10) == config.vm_slot &&
              get_u64le(work + NTASI_AGX_G13_CP_NOTIFIER) ==
                  config.notifier_dva &&
              get_u32le(work + 0x1c) == 0 &&
              all_zero(work + 0x20, 0x50),
          "G13 RunCompute prefix and __pad0");
    check(get_u64le(jp1 + 0x00) == config.preempt_dva &&
              get_u64le(jp1 + 0x08) == config.cdm_ctrl_stream_base &&
              get_u64le(jp1 + 0x10) == preempt2 &&
              get_u64le(jp1 + 0x18) == preempt2 + 8 &&
              get_u64le(jp1 + 0x20) == preempt2 + 16 &&
              get_u64le(jp1 + 0x28) == preempt2 + 24 &&
              get_u64le(jp1 + 0x30) == config.usc_exec_base &&
              get_u64le(jp1 + 0x38) == UINT64_C(0x8c60) &&
              get_u32le(jp1 + 0x40) == config.helper_binary &&
              get_u32le(jp1 + 0x44) == 0 &&
              get_u64le(jp1 + 0x48) == config.helper_data &&
              get_u32le(jp1 + 0x50) == config.helper_cfg &&
              get_u32le(jp1 + 0x54) == 0 &&
              get_u32le(jp1 + 0x58) == 1 &&
              get_u32le(jp1 + 0x5c) == 0 &&
              get_u32le(jp1 + 0x60) == 0 &&
              all_zero(jp1 + 0x64, 0x160 - 0x64),
          "G13 JobParameters1 at 0x70");
    check(all_zero(work + 0x1d0, 0x20) &&
              get_u64le(work + NTASI_AGX_G13_CP_MICROSEQUENCE) ==
                  config.microsequence_dva &&
              get_u32le(work + NTASI_AGX_G13_CP_MICROSEQUENCE + 8) ==
                  NTASI_AGX_G13_COMPUTE_MICROSEQ_SIZE,
          "G13 __pad1 and microsequence pointer/size");
    check(get_u64le(jp2 + 0x28) == config.preempt_dva &&
              get_u64le(jp2 + 0x30) == config.cdm_ctrl_stream_end &&
              get_u32le(jp2 + 0x58) == 0 &&
              get_u32le(jp2 + 0x5c) == 0,
          "G13 JobParameters2 at 0x1fc");
    check(get_u32le(work + NTASI_AGX_G13_CP_ENCODER_PARAMS + 0x14) ==
                  UINT32_MAX &&
              get_u64le(work + NTASI_AGX_G13_CP_ENCODER_PARAMS + 0x18) ==
                  config.sampler_heap &&
              get_u32le(work + NTASI_AGX_G13_CP_ENCODER_PARAMS + 0x20) ==
                  config.sampler_count &&
              get_u32le(work + NTASI_AGX_G13_CP_ENCODER_PARAMS + 0x24) ==
                  config.sampler_count + 1u,
          "G13 EncoderParams at 0x25c");
    check(get_u64le(work + NTASI_AGX_G13_CP_JOB_META + 0x04) ==
                  config.stamp_dva &&
              get_u64le(work + NTASI_AGX_G13_CP_JOB_META + 0x0c) ==
                  config.fw_stamp_dva &&
              get_u32le(work + NTASI_AGX_G13_CP_JOB_META + 0x14) ==
                  config.stamp_value &&
              get_u32le(work + NTASI_AGX_G13_CP_JOB_META + 0x18) ==
                  config.event_slot &&
              get_u32le(work + NTASI_AGX_G13_CP_JOB_META + 0x20) == 1 &&
              get_u32le(work + NTASI_AGX_G13_CP_JOB_META + 0x28) ==
                  (uint32_t)config.event_seq,
          "G13 JobMeta at 0x284");
    check(get_u64le(work + NTASI_AGX_G13_CP_COMMAND_TIME) == 0 &&
              get_u64le(work + NTASI_AGX_G13_CP_TIMESTAMP_POINTERS) ==
                  config.timestamps_dva &&
              get_u64le(work + NTASI_AGX_G13_CP_TIMESTAMP_POINTERS + 8) ==
                  config.timestamps_dva + 8 &&
              get_u64le(work + NTASI_AGX_G13_CP_USER_TIMESTAMP_POINTERS) == 0 &&
              get_u64le(work + NTASI_AGX_G13_CP_USER_TIMESTAMP_POINTERS + 8) == 0 &&
              work[NTASI_AGX_G13_CP_CLIENT_SEQUENCE] == (uint8_t)config.queue_id &&
              all_zero(work + NTASI_AGX_G13_CP_CLIENT_SEQUENCE + 1, 8) &&
              all_zero(work + NTASI_AGX_G13_CP_CONTEXT_STORE_REQ, 0x24) &&
              all_zero(work + 0x309, 0x13),
          "G13 command-time/timestamp/client/context-store tail");

    check(get_u32le(micro) == 0x29 &&
              get_u64le(micro + 0x04) == base + 0x1c &&
              get_u64le(micro + 0x0c) == base + NTASI_AGX_G13_CP_JOB_PARAMS1 &&
              get_u64le(micro + 0x14) == config.stats_dva &&
              get_u64le(micro + 0x1c) == config.queue_info_dva &&
              get_u32le(micro + 0x24) == config.vm_slot &&
              get_u32le(micro + 0x28) == 1 &&
              get_u32le(micro + 0x2c) == config.queue_id &&
              get_u64le(micro + 0x30) == config.event_seq &&
              get_u32le(micro + 0x38) == 0 &&
              get_u64le(micro + 0x3c) ==
                  base + NTASI_AGX_G13_CP_JOB_PARAMS2 &&
              get_u32le(micro + 0x44) == 0 &&
              get_u32le(micro + 0x48) == 0 &&
              get_u32le(micro + 0x4c + 0x100) == 1 &&
              get_u64le(micro + 0x154) ==
                  base + NTASI_AGX_G13_CP_UNK_FLAG &&
              get_u64le(micro + 0x15c) == config.counter &&
              get_u64le(micro + 0x164) == config.notifier_dva + 0xa8 &&
              get_u32le(micro + 0x16c) == 0x800001 &&
              get_u32le(micro + 0x170) == 0x2a &&
              get_u64le(micro + 0x170 + 0x18) ==
                  base + NTASI_AGX_G13_CP_JOB_PARAMS2 &&
              get_u64le(micro + 0x170 + 0x28) == config.fw_stamp_dva &&
              get_u32le(micro + 0x170 + 0x30) == config.stamp_value &&
              get_u32le(micro + 0x170 + 0x58) ==
                  (uint32_t)(int32_t)-0x170 &&
              get_u32le(micro + 0x170 + 0x5c) == 1 &&
              get_u64le(micro + 0x170 + 0x6d) ==
                  base + NTASI_AGX_G13_CP_UNK_FLAG &&
              get_u32le(micro + 0x1ec) == 0x40000018,
          "G13 StartCompute/JobParameters1/WaitForIdle/Finalize microsequence");

    compute_setup(&config, &buffers, &attachments, work, micro);
    config.user_timestamp_start_dva = UINT64_C(0x1500050000);
    config.user_timestamp_end_dva = UINT64_C(0x1500050008);
    check(ntasi_agx_g14x_compute_work_init(&config, &buffers) ==
              NTASI_AGX_COMPUTE_WORK_OK,
          "materialize G13 RunCompute with user timestamps");
    check(get_u32le(work + NTASI_AGX_G13_CP_MICROSEQUENCE + 8) ==
                  NTASI_AGX_G13_COMPUTE_MICROSEQ_TS_SIZE &&
              get_u64le(work + NTASI_AGX_G13_CP_USER_TIMESTAMP_POINTERS) ==
                  config.user_timestamp_start_dva &&
              get_u64le(work + NTASI_AGX_G13_CP_USER_TIMESTAMP_POINTERS + 8) ==
                  config.user_timestamp_end_dva &&
              get_u32le(micro + 0x16c) == 0x80000019 &&
              get_u64le(micro + 0x16c + 0x04) ==
                  base + NTASI_AGX_G13_CP_COMMAND_TIME &&
              get_u64le(micro + 0x16c + 0x0c) ==
                  base + NTASI_AGX_G13_CP_TIMESTAMP_POINTERS &&
              get_u64le(micro + 0x16c + 0x24) ==
                  base + NTASI_AGX_G13_CP_USER_TIMESTAMP_POINTERS &&
              get_u64le(micro + 0x16c + 0x2c) ==
                  base + NTASI_AGX_G13_CP_CONTEXT_STORE_REQ &&
              get_u32le(micro + 0x1a8) == 0x800001 &&
              get_u32le(micro + 0x1ac) == 0x19 &&
              get_u32le(micro + 0x1e8) == 0x2a &&
              get_u32le(micro + 0x1e8 + 0x58) ==
                  (uint32_t)(int32_t)-0x1e8 &&
              get_u32le(micro + 0x264) == 0x40000018,
          "G13 timestamped compute microsequence at 0x268");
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

static void render_setup(struct ntasi_kmd_uapi_cmd_render *render,
                         struct ntasi_agx_g14x_render_tile_info *tile,
                         struct ntasi_agx_g14x_render_scene *scene,
                         struct ntasi_agx_submit_attachment_set *attachments)
{
    memset(scene, 0, sizeof(*scene));
    memset(attachments, 0, sizeof(*attachments));
    *render = valid_render();
    check(ntasi_agx_render_tile_info_build(13, render, 2, false, tile) ==
              NTASI_AGX_RENDER_WORK_OK,
          "G13 test tile geometry");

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
    scene->preempt_size = NTASI_AGX_T6000_RENDER_PREEMPT_UNIT_SIZE * 3u;

    attachments->count = 1;
    attachments->items[0].address = UINT64_C(0x1510300000);
    attachments->items[0].cache_lines = 3;
    attachments->items[0].unk_c = 0x17;
    attachments->items[0].unk_e = 1;
}

static void test_tile_info_g13(void)
{
    struct ntasi_kmd_uapi_cmd_render render = valid_render();
    struct ntasi_agx_g14x_render_tile_info tile;

    check(ntasi_agx_render_tile_info_build(13, &render, 2, false, &tile) ==
              NTASI_AGX_RENDER_WORK_OK,
          "build G13 clustered 1920x1080 tile geometry");
    check(tile.meta1_layer_stride == 1 && tile.meta1_blocks == 1 &&
              tile.cluster_tilemaps_size == 16u * tile.tilemap_size &&
              tile.cluster_meta1_offset == 0 &&
              tile.cluster_meta2_offset == 0x80 &&
              tile.cluster_meta3_offset == 0x680 &&
              tile.cluster_meta4_offset == 0x1a80 &&
              tile.cluster_meta_size == 0x1d80,
          "T600x max_splits/meta1/meta2/meta3/meta4 sizes");
    check(tile.tiling_control == 0xa540,
          "T600x render.tiling_control");

    render.layers = 2;
    check(ntasi_agx_render_tile_info_build(13, &render, 2, false, &tile) ==
              NTASI_AGX_RENDER_WORK_OK,
          "build G13 layered tile geometry");
    check(tile.meta1_layer_stride == 1 && tile.meta1_blocks == 2 &&
              tile.layermeta_size == 0x100 &&
              tile.cluster_meta1_offset == 0x1000 &&
              tile.cluster_meta2_offset == 0x1100,
          "G13 meta1_blocks is the per-layer stride times layers");
}

static void test_vertex_g13(void)
{
    struct ntasi_agx_g14x_vertex_config config;
    struct ntasi_agx_g14x_vertex_buffers buffers;
    struct ntasi_kmd_uapi_cmd_render render;
    struct ntasi_agx_g14x_render_tile_info tile;
    struct ntasi_agx_g14x_render_scene scene;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G13_VERTEX_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G13_VERTEX_MICROSEQ_TS_SIZE];
    uint8_t *jp1;
    uint8_t *tiling;
    uint64_t base;
    uint64_t preempt2;
    uint64_t preempt3;

    render_setup(&render, &tile, &scene, &attachments);
    memset(&config, 0, sizeof(config));
    memset(&buffers, 0, sizeof(buffers));
    memset(work, 0xa5, sizeof(work));
    memset(micro, 0xa5, sizeof(micro));

    config.gpu_generation = NTASI_AGX_GPU_GENERATION_G13;
    config.core_mask[0] = 0x1ff;
    config.core_mask[1] = 0x1ff;
    config.render = &render;
    config.tile_info = &tile;
    config.scene = &scene;
    config.attachments = &attachments;
    config.work_command_dva = UINT64_C(0x1500000000);
    config.microsequence_dva = UINT64_C(0x1500001000);
    config.notifier_dva = UINT64_C(0x1500002000);
    config.queue_info_dva = UINT64_C(0x1500003000);
    config.stats_dva = UINT64_C(0x1500004004);
    config.timestamps_dva = UINT64_C(0x1500009000);
    config.stamp_dva = UINT64_C(0x150000a000);
    config.fw_stamp_dva = UINT64_C(0x150000a004);
    config.queue_id = 0x1234;
    config.vm_slot = 7;
    config.counter = UINT64_C(0x1122334455667788);
    config.event_seq = UINT64_C(0x0102030405060708);
    config.stamp_value = 0xa1b2c300;
    config.event_slot = 42;
    config.fragment_stamp_value = 0xd1e2f300;
    config.fragment_event_slot = 43;
    config.flush_stamps = true;
    config.usc_exec_base = UINT64_C(0x1100000000);
    buffers.work_command.data = work;
    buffers.work_command.size = sizeof(work);
    buffers.microsequence.data = micro;
    buffers.microsequence.size = sizeof(micro);

    check(ntasi_agx_g14x_vertex_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_OK,
          "materialize G13 RunVertex without user timestamps");
    base = config.work_command_dva;
    preempt2 = scene.preempt_dva +
               NTASI_AGX_T6020_RENDER_PREEMPT1_UNIT_SIZE * 3u;
    preempt3 = preempt2 + NTASI_AGX_T6020_RENDER_PREEMPT2_UNIT_SIZE * 3u;
    jp1 = work + NTASI_AGX_G13_VTX_JOB_PARAMS1;
    tiling = work + NTASI_AGX_G13_VTX_TILING_PARAMS;

    check(get_u32le(work) == 0 && get_u64le(work + 0x04) == config.counter &&
              get_u32le(work + 0x0c) == config.vm_slot &&
              get_u32le(work + 0x10) == 0 &&
              get_u64le(work + NTASI_AGX_G13_VTX_NOTIFIER) ==
                  config.notifier_dva &&
              get_u32le(work + 0x1c) == scene.buffer_slot &&
              get_u32le(work + 0x20) == 0 &&
              get_u64le(work + 0x24) == scene.buffer_info_dva &&
              get_u64le(work + 0x2c) == scene.scene_dva &&
              get_u64le(work + 0x34) == scene.kernel_buffer_dva &&
              get_u32le(work + 0x3c) == 0,
          "G13 RunVertex prefix");
    check(get_u64le(jp1 + 0x00) == 0x200 &&
              get_u32le(jp1 + 0x08) == 0x1e3ce508 &&
              get_u32le(jp1 + 0x0c) == 0x1e3ce508 &&
              get_u64le(jp1 + 0x10) == scene.tilemap_dva &&
              get_u64le(jp1 + 0x18) == scene.cluster_tilemaps_dva &&
              get_u64le(jp1 + 0x20) == scene.tpc_dva &&
              get_u64le(jp1 + 0x28) ==
                  (scene.heapmeta_dva | UINT64_C(0x8000000000000000)) &&
              get_u64le(jp1 + 0x30) == UINT64_C(0x3a0012006b0003) &&
              get_u64le(jp1 + 0x38) == 1 &&
              get_u64le(jp1 + 0x40) ==
                  (scene.cluster_meta1_dva | ((uint64_t)tile.meta1_layer_stride << 50)) &&
              get_u32le(jp1 + 0x48) == tile.utile_config &&
              get_u32le(jp1 + 0x4c) == 0 &&
              get_u64le(jp1 + 0x50) == render.ppp_multisamplectl &&
              get_u64le(jp1 + 0x58) == scene.layermeta_dva &&
              get_u64le(jp1 + 0x60) == scene.cluster_layermeta_dva &&
              get_u32le(jp1 + 0x68) == 0x1ff &&
              get_u32le(jp1 + 0x6c) == 0x1ff &&
              get_u64le(jp1 + 0x70) == scene.preempt_dva &&
              get_u64le(jp1 + 0x78) == preempt2 &&
              get_u64le(jp1 + 0x80) == 1 &&
              get_u64le(jp1 + 0x88) ==
                  (preempt3 | UINT64_C(0x0004000000000000)) &&
              get_u64le(jp1 + 0x90) == render.vdm_ctrl_stream_base &&
              get_u64le(jp1 + 0x98) == scene.cluster_meta2_dva &&
              get_u64le(jp1 + 0xa0) == scene.cluster_meta3_dva &&
              get_u32le(jp1 + 0xa8) == 0xa540 &&
              get_u32le(jp1 + 0xac) == 0 &&
              all_zero(jp1 + 0xb0, 0x30) &&
              get_u64le(jp1 + 0xe0) == config.usc_exec_base &&
              get_u64le(jp1 + 0xe8) ==
                  (scene.cluster_meta4_dva | UINT64_C(0x3000000000000000)) &&
              get_u64le(jp1 + 0xf0) == 0x20 &&
              get_u64le(jp1 + 0xf8) == UINT64_C(0x8c60) &&
              get_u32le(jp1 + 0x100) == render.vertex_helper.binary &&
              get_u32le(jp1 + 0x104) == 0 &&
              get_u64le(jp1 + 0x108) == render.vertex_helper.data &&
              get_u64le(jp1 + 0x110) == 0 &&
              get_u32le(jp1 + 0x118) == 0x1c,
          "G13 vertex JobParameters1 at 0x40");
    check(get_u32le(tiling + 0x00) == tile.rgn_size &&
              get_u32le(tiling + 0x04) == 0x88 &&
              get_u32le(tiling + 0x08) == tile.ppp_ctrl &&
              get_u16le(tiling + 0x0c) == tile.x_max &&
              get_u16le(tiling + 0x0e) == tile.y_max &&
              get_u32le(tiling + 0x10) == tile.te_screen &&
              get_u32le(tiling + 0x14) == tile.te_mtile1 &&
              get_u32le(tiling + 0x18) == tile.te_mtile2 &&
              get_u32le(tiling + 0x1c) == tile.tiles_per_mtile &&
              get_u32le(tiling + 0x20) == tile.tpc_stride &&
              get_u32le(tiling + 0x24) == 0x100 &&
              get_u32le(tiling + 0x28) == tile.target_max &&
              get_u32le(tiling + 0x2c) == render.vertex_helper.cfg,
          "G13 TilingParameters at 0x3c4");
    check(get_u64le(work + NTASI_AGX_G13_VTX_TPC) == scene.tpc_dva &&
              get_u64le(work + NTASI_AGX_G13_VTX_TPC + 8) == tile.tpc_size &&
              get_u64le(work + NTASI_AGX_G13_VTX_MICROSEQUENCE) ==
                  config.microsequence_dva &&
              get_u32le(work + NTASI_AGX_G13_VTX_MICROSEQUENCE + 8) ==
                  NTASI_AGX_G13_VERTEX_MICROSEQ_SIZE &&
              get_u32le(work + NTASI_AGX_G13_VTX_FRAGMENT_STAMP_SLOT) ==
                  config.fragment_event_slot &&
              get_u32le(work + NTASI_AGX_G13_VTX_FRAGMENT_STAMP_VALUE) ==
                  config.fragment_stamp_value &&
              get_u32le(work + NTASI_AGX_G13_VTX_UNK_POINTEE) == 0 &&
              get_u32le(work + NTASI_AGX_G13_VTX_UNK_POINTEE + 4) == 0 &&
              get_u64le(work + NTASI_AGX_G13_VTX_JOB_PARAMS2 + 0x1c) ==
                  scene.preempt_dva &&
              get_u32le(work + NTASI_AGX_G13_VTX_ENCODER_PARAMS + 0x14) ==
                  UINT32_MAX &&
              get_u64le(work + NTASI_AGX_G13_VTX_ENCODER_PARAMS + 0x18) ==
                  render.sampler_heap &&
              get_u32le(work + NTASI_AGX_G13_VTX_USES_SCRATCH) == 0,
          "G13 vertex TPC/microsequence/JobParameters2/EncoderParams");
    check(get_u64le(work + NTASI_AGX_G13_VTX_JOB_META + 0x04) ==
                  config.stamp_dva &&
              get_u64le(work + NTASI_AGX_G13_VTX_JOB_META + 0x0c) ==
                  config.fw_stamp_dva &&
              get_u32le(work + NTASI_AGX_G13_VTX_JOB_META + 0x14) ==
                  config.stamp_value &&
              get_u32le(work + NTASI_AGX_G13_VTX_JOB_META + 0x20) == 1 &&
              get_u64le(work + NTASI_AGX_G13_VTX_TIMESTAMP_POINTERS) ==
                  config.timestamps_dva &&
              get_u64le(work + NTASI_AGX_G13_VTX_TIMESTAMP_POINTERS + 8) ==
                  config.timestamps_dva + 8 &&
              work[NTASI_AGX_G13_VTX_CLIENT_SEQUENCE] ==
                  (uint8_t)config.queue_id &&
              get_u64le(work + NTASI_AGX_G13_VTX_UNK_TS) == 0,
          "G13 vertex JobMeta/timestamps/client");

    check(get_u32le(micro) == 0x22 &&
              get_u64le(micro + 0x04) ==
                  base + NTASI_AGX_G13_VTX_TILING_PARAMS &&
              get_u64le(micro + 0x0c) ==
                  base + NTASI_AGX_G13_VTX_JOB_PARAMS1 &&
              get_u64le(micro + 0x14) == scene.buffer_info_dva &&
              get_u64le(micro + 0x1c) == scene.scene_dva &&
              get_u64le(micro + 0x24) == config.stats_dva &&
              get_u64le(micro + 0x2c) == config.queue_info_dva &&
              get_u32le(micro + 0x34) == config.vm_slot &&
              get_u32le(micro + 0x38) == 1 &&
              get_u32le(micro + 0x3c) == config.queue_id &&
              get_u32le(micro + 0x40) == scene.buffer_slot &&
              get_u64le(micro + 0x48) == config.event_seq &&
              get_u64le(micro + 0x54) ==
                  base + NTASI_AGX_G13_VTX_UNK_POINTEE &&
              get_u64le(micro + 0x5c) ==
                  base + NTASI_AGX_G13_VTX_UNK_BUF_0 &&
              get_u32le(micro + 0x70 + 0x100) == 1 &&
              get_u64le(micro + 0x178) == config.counter &&
              get_u64le(micro + 0x180) == config.notifier_dva + 0xa8 &&
              get_u32le(micro + 0x188) == 0 &&
              get_u32le(micro + 0x18c) == 0x101 &&
              get_u32le(micro + 0x190) == 0x23 &&
              get_u64le(micro + 0x190 + 0x2c) ==
                  base + NTASI_AGX_G13_VTX_UNK_POINTEE &&
              get_u64le(micro + 0x190 + 0x3c) == config.fw_stamp_dva &&
              get_u32le(micro + 0x190 + 0x44) == config.stamp_value &&
              get_u32le(micro + 0x190 + 0x6c) ==
                  (uint32_t)(int32_t)-0x190 &&
              get_u32le(micro + 0x190 + 0x70) == 1 &&
              get_u32le(micro + 0x214) == 0x40000018,
          "G13 StartVertex/Tiling/JobParameters1/WaitForIdle/Finalize sequence");
}

static void test_fragment_g13(void)
{
    struct ntasi_agx_g14x_fragment_config config;
    struct ntasi_agx_g14x_fragment_buffers buffers;
    struct ntasi_kmd_uapi_cmd_render render;
    struct ntasi_agx_g14x_render_tile_info tile;
    struct ntasi_agx_g14x_render_scene scene;
    struct ntasi_agx_submit_attachment_set attachments;
    uint8_t work[NTASI_AGX_G13_FRAGMENT_WORK_SIZE];
    uint8_t micro[NTASI_AGX_G13_FRAGMENT_MICROSEQ_TS_SIZE];
    uint8_t *jp1;
    uint8_t *jp2;
    uint8_t *jp3;
    uint64_t base;

    render_setup(&render, &tile, &scene, &attachments);
    memset(&config, 0, sizeof(config));
    memset(&buffers, 0, sizeof(buffers));
    memset(work, 0xa5, sizeof(work));
    memset(micro, 0xa5, sizeof(micro));

    config.gpu_generation = NTASI_AGX_GPU_GENERATION_G13;
    config.render = &render;
    config.tile_info = &tile;
    config.scene = &scene;
    config.attachments = &attachments;
    config.work_command_dva = UINT64_C(0x1500000000);
    config.microsequence_dva = UINT64_C(0x1500001000);
    config.aux_fb_dva = UINT64_C(0x150000c000);
    config.notifier_dva = UINT64_C(0x1500002000);
    config.queue_info_dva = UINT64_C(0x1500003000);
    config.stats_dva = UINT64_C(0x1500004008);
    config.timestamps_dva = UINT64_C(0x1500009000);
    config.stamp_dva = UINT64_C(0x150000a000);
    config.fw_stamp_dva = UINT64_C(0x150000a004);
    config.queue_id = 0x1234;
    config.vm_slot = 7;
    config.counter = UINT64_C(0x1122334455667788);
    config.event_seq = UINT64_C(0x0102030405060708);
    config.stamp_value = 0xd1e2f300;
    config.event_slot = 43;
    config.flush_stamps = true;
    config.usc_exec_base = UINT64_C(0x1100000000);
    buffers.work_command.data = work;
    buffers.work_command.size = sizeof(work);
    buffers.microsequence.data = micro;
    buffers.microsequence.size = sizeof(micro);

    check(ntasi_agx_g14x_fragment_work_init(&config, &buffers) ==
              NTASI_AGX_RENDER_WORK_OK,
          "materialize G13 RunFragment without user timestamps");
    base = config.work_command_dva;
    jp1 = work + NTASI_AGX_G13_FRG_JOB_PARAMS1;
    jp2 = work + NTASI_AGX_G13_FRG_JOB_PARAMS2;
    jp3 = work + NTASI_AGX_G13_FRG_JOB_PARAMS3;

    check(get_u32le(work) == 1 && get_u64le(work + 0x04) == config.counter &&
              get_u32le(work + 0x0c) == config.vm_slot &&
              get_u32le(work + 0x10) == 0 &&
              get_u64le(work + NTASI_AGX_G13_FRG_MICROSEQUENCE) ==
                  config.microsequence_dva &&
              get_u32le(work + NTASI_AGX_G13_FRG_MICROSEQUENCE + 8) ==
                  NTASI_AGX_G13_FRAGMENT_MICROSEQ_SIZE &&
              get_u64le(work + NTASI_AGX_G13_FRG_NOTIFIER) ==
                  config.notifier_dva &&
              get_u64le(work + 0x28) == scene.buffer_info_dva &&
              get_u64le(work + 0x30) == scene.scene_dva &&
              get_u64le(work + 0x38) == scene.kernel_buffer_dva &&
              get_u64le(work + 0x40) == scene.tilemap_dva &&
              get_u64le(work + 0x48) == render.ppp_multisamplectl &&
              get_u32le(work + 0x50) == render.samples &&
              get_u16le(work + 0x54) == tile.tiles_per_mtile_y &&
              get_u16le(work + 0x56) == tile.tiles_per_mtile_x &&
              get_u32le(work + 0x68) == render.isp_merge_upper_x &&
              get_u32le(work + 0x6c) == render.isp_merge_upper_y &&
              get_u64le(work + 0x78) == tile.tiles,
          "G13 RunFragment prefix");
    check(get_u32le(jp1 + 0x00) == tile.utile_config &&
              get_u32le(jp1 + 0x04) == 0 &&
              get_u64le(jp1 + 0x08) == render.bg.rsrc_spec &&
              get_u64le(jp1 + 0x10) == render.bg.usc &&
              get_u64le(jp1 + 0x18) == render.ppp_multisamplectl &&
              get_u64le(jp1 + 0x20) == render.isp_scissor_base &&
              get_u64le(jp1 + 0x28) == render.isp_dbias_base &&
              get_u32le(jp1 + 0x30) == 0xc000 &&
              get_u32le(jp1 + 0x34) == 0 &&
              get_u32le(jp1 + 0x38) == render.width_px &&
              get_u32le(jp1 + 0x3c) == render.height_px &&
              get_u64le(jp1 + 0x40) == 0x100000 &&
              get_u64le(jp1 + 0x48) == render.isp_zls_pixels &&
              get_u64le(jp1 + 0x50) == render.isp_oclqry_base &&
              get_u64le(jp1 + 0x58) == render.zls_ctrl &&
              get_u64le(jp1 + 0x60) == render.depth.base &&
              get_u64le(jp1 + 0x68) == render.depth.base &&
              get_u64le(jp1 + 0x70) == render.stencil.base &&
              get_u64le(jp1 + 0x78) == render.stencil.base &&
              get_u64le(jp1 + 0x80) == render.depth.stride &&
              get_u64le(jp1 + 0x88) == render.depth.stride &&
              get_u64le(jp1 + 0x90) == render.stencil.stride &&
              get_u64le(jp1 + 0x98) == render.stencil.stride &&
              get_u64le(jp1 + 0xa0) == render.depth.comp_base &&
              get_u64le(jp1 + 0xa8) == render.depth.comp_stride &&
              get_u64le(jp1 + 0xb0) == render.depth.comp_base &&
              get_u64le(jp1 + 0xb8) == render.depth.comp_stride &&
              get_u64le(jp1 + 0xc0) == render.stencil.comp_base &&
              get_u64le(jp1 + 0xc8) == render.stencil.comp_stride &&
              get_u64le(jp1 + 0xd0) == render.stencil.comp_base &&
              get_u64le(jp1 + 0xd8) == render.stencil.comp_stride &&
              get_u64le(jp1 + 0xe0) == scene.tilemap_dva &&
              get_u64le(jp1 + 0xe8) == scene.layermeta_dva &&
              get_u64le(jp1 + 0xf0) == ((4u * (uint64_t)tile.rgn_size) << 24) &&
              get_u64le(jp1 + 0xf8) == scene.heapmeta_dva &&
              get_u64le(jp1 + 0x100) == tile.tile_config &&
              get_u64le(jp1 + 0x108) == config.aux_fb_dva &&
              all_zero(jp1 + 0x110, 0x30) &&
              get_u64le(jp1 + 0x140) == config.usc_exec_base &&
              get_u64le(jp1 + 0x148) == UINT64_C(0x8c60) &&
              get_u32le(jp1 + 0x150) == render.fragment_helper.binary &&
              get_u32le(jp1 + 0x154) == 0 &&
              get_u64le(jp1 + 0x158) == render.fragment_helper.data &&
              get_u64le(jp1 + 0x160) == UINT64_C(0x1c) &&
              get_u64le(jp1 + 0x168) == 0,
          "G13 fragment JobParameters1 at 0x80");
    check(get_u32le(jp2 + 0x00) == render.eot.rsrc_spec &&
              get_u32le(jp2 + 0x04) == render.eot.usc &&
              get_u32le(jp2 + 0x10) == render.isp_merge_upper_x &&
              get_u32le(jp2 + 0x14) == render.isp_merge_upper_y &&
              get_u16le(jp2 + 0x20) == tile.utiles_per_mtile_y &&
              get_u16le(jp2 + 0x22) == tile.utiles_per_mtile_x &&
              get_u32le(jp2 + 0x28) ==
                  (((tile.tiles_y - 1u) << 12) | (tile.tiles_x - 1u)) &&
              get_u32le(jp2 + 0x2c) == tile.blocks_per_utile &&
              get_u32le(jp2 + 0x30) == render.isp_bgobjdepth &&
              get_u32le(jp2 + 0x34) == (render.isp_bgobjvals | 0x400u) &&
              get_u32le(jp2 + 0x3c) == 1 &&
              get_u32le(jp2 + 0x40) == render.fragment_helper.cfg,
          "G13 fragment JobParameters2 at 0x3c8");
    check(get_u64le(jp3 + 0x000) == render.isp_dbias_base &&
              get_u64le(jp3 + 0x010) == render.isp_scissor_base &&
              get_u64le(jp3 + 0x020) == render.isp_oclqry_base &&
              get_u64le(jp3 + 0x158) == render.partial_bg.rsrc_spec &&
              get_u64le(jp3 + 0x160) == render.partial_bg.usc &&
              get_u64le(jp3 + 0x188) == render.partial_bg.rsrc_spec &&
              get_u64le(jp3 + 0x190) == render.partial_bg.usc &&
              get_u64le(jp3 + 0x198) == render.zls_ctrl &&
              get_u64le(jp3 + 0x1a0) == 0 &&
              get_u64le(jp3 + 0x1a8) == render.depth.base &&
              get_u64le(jp3 + 0x1b0) == render.depth.stride &&
              get_u32le(jp3 + 0x218) == tile.blocks_per_utile &&
              get_u32le(jp3 + 0x220) == 0xc000 &&
              get_u32le(jp3 + 0x228) == render.width_px &&
              get_u32le(jp3 + 0x22c) == render.height_px &&
              get_u64le(jp3 + 0x230) == 0x100000 &&
              get_u64le(jp3 + 0x238) == tile.tile_config &&
              get_u32le(jp3 + 0x248 + 0x0c) == render.partial_eot.rsrc_spec &&
              get_u32le(jp3 + 0x248 + 0x14) == render.partial_eot.usc &&
              get_u32le(jp3 + 0x268 + 0x0c) == render.partial_eot.rsrc_spec &&
              get_u32le(jp3 + 0x268 + 0x14) == render.partial_eot.usc &&
              get_u32le(jp3 + 0x288) == render.isp_bgobjdepth &&
              get_u32le(jp3 + 0x28c) == render.isp_bgobjvals &&
              get_u32le(jp3 + 0x290) == render.sample_size_B &&
              get_u64le(jp3 + 0x2b0) == render.isp_zls_pixels,
          "G13 fragment JobParameters3 at 0x4b8");
    check(get_u32le(work + NTASI_AGX_G13_FRG_UNK_758_FLAG) == 0 &&
              get_u32le(work + NTASI_AGX_G13_FRG_UNK_758_FLAG + 4) == 0 &&
              all_zero(work + NTASI_AGX_G13_FRG_BUSY_FLAG, 8) &&
              get_u32le(work + NTASI_AGX_G13_FRG_UNK_878) == 0 &&
              get_u32le(work + NTASI_AGX_G13_FRG_ENCODER_PARAMS + 0x14) ==
                  UINT32_MAX &&
              get_u64le(work + NTASI_AGX_G13_FRG_ENCODER_PARAMS + 0x18) ==
                  render.sampler_heap &&
              get_u32le(work + NTASI_AGX_G13_FRG_ENCODER_PARAMS + 0x20) ==
                  render.sampler_count &&
              get_u32le(work + NTASI_AGX_G13_FRG_PROCESS_EMPTY_TILES) == 0 &&
              get_u32le(work + NTASI_AGX_G13_FRG_NO_CLEAR_PIPELINE_TEXTURES) == 1 &&
              get_u64le(work + NTASI_AGX_G13_FRG_JOB_META + 0x04) ==
                  config.stamp_dva &&
              get_u64le(work + NTASI_AGX_G13_FRG_JOB_META + 0x0c) ==
                  config.fw_stamp_dva &&
              get_u32le(work + NTASI_AGX_G13_FRG_JOB_META + 0x14) ==
                  config.stamp_value &&
              get_u64le(work + NTASI_AGX_G13_FRG_TIMESTAMP_POINTERS) ==
                  config.timestamps_dva + 0x10 &&
              get_u64le(work + NTASI_AGX_G13_FRG_TIMESTAMP_POINTERS + 8) ==
                  config.timestamps_dva + 0x18 &&
              work[NTASI_AGX_G13_FRG_CLIENT_SEQUENCE] ==
                  (uint8_t)config.queue_id,
          "G13 fragment flags/EncoderParams/JobMeta/timestamps");

    check(get_u32le(micro) == 0x24 &&
              get_u64le(micro + 0x04) ==
                  base + NTASI_AGX_G13_FRG_JOB_PARAMS2 &&
              get_u64le(micro + 0x0c) ==
                  base + NTASI_AGX_G13_FRG_JOB_PARAMS1 &&
              get_u64le(micro + 0x14) == scene.scene_dva &&
              get_u64le(micro + 0x1c) == config.stats_dva &&
              get_u64le(micro + 0x24) ==
                  base + NTASI_AGX_G13_FRG_BUSY_FLAG &&
              get_u64le(micro + 0x2c) ==
                  base + NTASI_AGX_G13_FRG_OVERFLOW_COUNT &&
              get_u64le(micro + 0x34) ==
                  base + NTASI_AGX_G13_FRG_UNK_POINTEE &&
              get_u64le(micro + 0x3c) == config.queue_info_dva &&
              get_u64le(micro + 0x44) == base &&
              get_u32le(micro + 0x4c) == config.vm_slot &&
              get_u32le(micro + 0x50) == 1 &&
              get_u32le(micro + 0x54) == config.queue_id &&
              get_u32le(micro + 0x58) == scene.buffer_slot &&
              get_u64le(micro + 0x60) == config.event_seq &&
              get_u64le(micro + 0x6c) ==
                  base + NTASI_AGX_G13_FRG_UNK_758_FLAG &&
              get_u64le(micro + 0x74) ==
                  base + NTASI_AGX_G13_FRG_UNK_BUF_0 &&
              get_u32le(micro + 0x94 + 0x100) == 1 &&
              get_u64le(micro + 0x19c) == config.counter &&
              get_u64le(micro + 0x1a4) == config.notifier_dva + 0xa8 &&
              get_u32le(micro + 0x1ac) == 0x10001 &&
              get_u32le(micro + 0x1b0) == 0x25 &&
              get_u64le(micro + 0x1b0 + 0x3c) ==
                  base + NTASI_AGX_G13_FRG_UNK_POINTEE &&
              get_u64le(micro + 0x1b0 + 0x44) ==
                  base + NTASI_AGX_G13_FRG_BUSY_FLAG &&
              get_u64le(micro + 0x1b0 + 0x54) == base &&
              get_u32le(micro + 0x1b0 + 0x9c) ==
                  (uint32_t)(int32_t)-0x1b0 &&
              get_u32le(micro + 0x1b0 + 0xa0) == 1 &&
              get_u32le(micro + 0x264) == 0x40000018,
          "G13 StartFragment/JobParameters/WaitForIdle/Finalize sequence");
}


static uint64_t role_size(const struct ntasi_agx_submission_memory_plan *plan,
                          uint16_t role, uint16_t command_index)
{
    uint32_t i;

    for (i = 0; i < plan->global_count; i++) {
        if (plan->global[i].role == role &&
            plan->global[i].command_index == command_index)
            return plan->global[i].size;
    }
    return 0;
}

static uint64_t vm_role_size(const struct ntasi_agx_submission_memory_plan *plan,
                             uint16_t role, uint16_t command_index)
{
    uint32_t i;

    for (i = 0; i < plan->vm_count; i++) {
        if (plan->vm[i].role == role &&
            plan->vm[i].command_index == command_index)
            return plan->vm[i].size;
    }
    return 0;
}

static void test_memory_plan_g13(void)
{
    struct ntasi_agx_submit_plan submit;
    struct ntasi_agx_submission_memory_options options;
    struct ntasi_agx_submission_memory_plan plan;

    memset(&submit, 0, sizeof(submit));
    memset(&options, 0, sizeof(options));
    submit.hardware_command_count = 2;
    submit.commands[0].cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    submit.commands[0].payload.render = valid_render();
    submit.commands[1].cmd_type = NTASI_KMD_UAPI_CMD_COMPUTE;
    submit.commands[1].payload.compute.cdm_ctrl_stream_base =
        UINT64_C(0x710000000);
    submit.commands[1].payload.compute.cdm_ctrl_stream_end =
        UINT64_C(0x710001000);
    submit.commands[1].payload.compute.helper.data = UINT64_C(0x710010000);
    options.gpu_generation = NTASI_AGX_GPU_GENERATION_G13;
    options.measured_clusters = 2;
    options.init_buffer_mask = 1;

    check(ntasi_agx_submission_memory_plan_build(&submit, &options, &plan) ==
              NTASI_AGX_SUBMISSION_MEMORY_OK,
          "build G13 mixed allocation plan");
    check(plan.gpu_generation == NTASI_AGX_GPU_GENERATION_G13 &&
              role_size(&plan, NTASI_AGX_MEMORY_VERTEX_WORK, 0) == 0x608 &&
              role_size(&plan, NTASI_AGX_MEMORY_VERTEX_MICROSEQ, 0) == 0x218 &&
              role_size(&plan, NTASI_AGX_MEMORY_FRAGMENT_WORK, 0) == 0x96c &&
              role_size(&plan, NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ, 0) == 0x268 &&
              role_size(&plan, NTASI_AGX_MEMORY_SCENE, 0) == 0x48 &&
              role_size(&plan, NTASI_AGX_MEMORY_COMPUTE_WORK, 1) == 0x31c &&
              role_size(&plan, NTASI_AGX_MEMORY_COMPUTE_MICROSEQ, 1) == 0x1f0,
          "G13 plan sizes match the serializers");
    check(role_size(&plan, NTASI_AGX_MEMORY_CONTROL_WORD, 0) == 0,
          "G13 plan allocates no Scene control word");
    check(vm_role_size(&plan, NTASI_AGX_MEMORY_RENDER_PREEMPT, 0) == 0x17a0 &&
              vm_role_size(&plan, NTASI_AGX_MEMORY_COMPUTE_PREEMPT, 1) ==
                  0x3bd20 &&
              vm_role_size(&plan, NTASI_AGX_MEMORY_CLUSTER_TILEMAPS, 0) ==
                  16u * plan.commands[0].tile_info.tilemap_size,
          "G13 plan sizes use the T600x preempt and max-splits geometry");
}

int main(void)
{
    test_sizes();
    test_compute_g13();
    test_tile_info_g13();
    test_vertex_g13();
    test_fragment_g13();
    test_memory_plan_g13();
    printf("agxw-g13-command: G13/V13_5 sizes and command offsets passed\n");
    return 0;
}
