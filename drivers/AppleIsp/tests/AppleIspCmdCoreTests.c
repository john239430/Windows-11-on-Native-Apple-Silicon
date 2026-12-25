/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleIspCmdCore.
 *
 * Two things here earn their keep beyond ordinary coverage:
 *
 *   1. the config-index-0 refusal, which is the one rule on this device whose
 *      violation crashes the firmware with no host-side diagnostic;
 *   2. the decoder offsets, which were recomputed from packed layouts rather
 *      than read off the reference's field names -- several of those names are
 *      wrong by 0x10 or more.
 */

#include <stdio.h>
#include <string.h>

#include "../AppleIspCmdCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t get64(const uint8_t *p)
{
    return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static uint8_t buf[512];

static void clear(void)
{
    memset(buf, 0xa5, sizeof(buf));
}

static void test_opcode_encoding(void)
{
    uint32_t i;

    /* isp-cmd.c:9-11 -- the opcode occupies the HIGH half of the first u64. */
    check(ntasi_isp_cisp_opcode(0x0107u) == 0x0000010700000000ull);
    check(ntasi_isp_cisp_opcode_get(0x0000010700000000ull) == 0x0107u);
    for (i = 0; i < 0x10000u; i += 0x111u)
        check(ntasi_isp_cisp_opcode_get(ntasi_isp_cisp_opcode(i)) == i);

    /* The low 32 bits must be zero: they are not a second field. */
    check((ntasi_isp_cisp_opcode(0xffffu) & 0xffffffffull) == 0u);
}

static void test_config_select_refuses_every_nonzero_preset(void)
{
    uint32_t i;

    /*
     * THE rule.  Config 0 only: everything else needs the Neural Engine for
     * MLVNR and the ISP firmware crashes mid-stream without an ANE driver.
     * A refusal must write nothing at all.
     */
    clear();
    check(ntasi_isp_cmd_ch_camera_config_select(buf, sizeof(buf), 0, 0) ==
          NTASI_ISP_CMD_SIZE_CH_CAMERA_CONFIG_SELECT);
    check(ntasi_isp_cisp_opcode_get(get64(buf)) ==
          NTASI_ISP_CMD_CH_CAMERA_CONFIG_SELECT);
    check(get32(buf + 0x08) == 0);
    check(get32(buf + 0x0c) == 0);

    for (i = 1; i < 32u; i++) {
        clear();
        check(ntasi_isp_cmd_ch_camera_config_select(buf, sizeof(buf), 0, i) == 0u);
        /* Nothing written: the guard buffer must be intact. */
        check(buf[0] == 0xa5);
        check(buf[0x0c] == 0xa5);
    }
    clear();
    check(ntasi_isp_cmd_ch_camera_config_select(buf, sizeof(buf), 0, 0xffffffffu) ==
          0u);
    check(buf[0] == 0xa5);
}

static void test_short_buffer_writes_nothing(void)
{
    /*
     * A truncated encode must leave the caller's command area untouched, so a
     * caller that ignores the return value sends a zero block rather than a
     * half-formed command with a valid-looking opcode.
     */
    clear();
    check(ntasi_isp_cmd_ch_info_get(buf, NTASI_ISP_CMD_SIZE_CH_INFO - 1, 0) == 0u);
    check(buf[0] == 0xa5);
    check(ntasi_isp_cmd_pmp_ctrl_set(buf, 0x2f, 1, 2, 3, 4, 5, 6, 7, 8) == 0u);
    check(buf[0] == 0xa5);
    check(ntasi_isp_cmd_start(NULL, sizeof(buf), 0) == 0u);
}

static void test_block_sizes_match_the_static_asserts(void)
{
    clear();
    check(ntasi_isp_cmd_start(buf, sizeof(buf), 0) == 0x0c);
    check(ntasi_isp_cmd_stop(buf, sizeof(buf), 0) == 0x0c);
    check(ntasi_isp_cmd_suspend(buf, sizeof(buf)) == 0x08);
    check(ntasi_isp_cmd_power_down(buf, sizeof(buf)) == 0x08);
    check(ntasi_isp_cmd_print_enable(buf, sizeof(buf), 1) == 0x0c);
    check(ntasi_isp_cmd_config_get(buf, sizeof(buf)) == 0x1c);
    check(ntasi_isp_cmd_set_isp_pmu_base(buf, sizeof(buf), 0) == 0x10);
    check(ntasi_isp_cmd_set_dsid_clr_req_base(buf, sizeof(buf), 0, 0) == 0x14);
    check(ntasi_isp_cmd_pmp_ctrl_set(buf, sizeof(buf), 0, 0, 0, 0, 0, 0, 0, 0) ==
          0x30);
    check(ntasi_isp_cmd_flicker_sensor_set(buf, sizeof(buf), 0) == 0x0c);
    check(ntasi_isp_cmd_ch_start(buf, sizeof(buf), 0) == 0x0c);
    check(ntasi_isp_cmd_ch_stop(buf, sizeof(buf), 0) == 0x0c);
    check(ntasi_isp_cmd_ch_info_get(buf, sizeof(buf), 0) == 0x118);
    check(ntasi_isp_cmd_ch_camera_config_get(buf, sizeof(buf), 0, 0) == 0xdc);
    check(ntasi_isp_cmd_ch_camera_config_select(buf, sizeof(buf), 0, 0) == 0x10);
    check(ntasi_isp_cmd_ch_buffer_return(buf, sizeof(buf), 0) == 0x0c);
    check(ntasi_isp_cmd_ch_sbs_enable(buf, sizeof(buf), 0, 1) == 0x10);
    check(ntasi_isp_cmd_ch_crop_set(buf, sizeof(buf), true, 0, 0, 0, 0, 0) == 0x1c);
    check(ntasi_isp_cmd_ch_preview_stream_set(buf, sizeof(buf), 0, 1) == 0x10);
    check(ntasi_isp_cmd_ch_cnr_start(buf, sizeof(buf), 0) == 0x0c);
    check(ntasi_isp_cmd_ch_mbnr_enable(buf, sizeof(buf), 0, 0, 1, 1) == 0x18);
    check(ntasi_isp_cmd_ch_sif_pixel_format_set(buf, sizeof(buf), 0) == 0x14);
    check(ntasi_isp_cmd_ch_lpdp_hs_receiver_tuning_set(buf, sizeof(buf), 0, 1, 15) ==
          0x14);
    check(ntasi_isp_cmd_ch_buffer_recycle_mode_set(buf, sizeof(buf), 0, 1) == 0x10);
    check(ntasi_isp_cmd_ch_buffer_recycle_start(buf, sizeof(buf), 0) == 0x0c);
    check(ntasi_isp_cmd_ch_buffer_pool_config_set(buf, sizeof(buf), 0, 0, 16,
                                                  NTASI_ISP_META_SIZE) == 0x9c);
    check(ntasi_isp_cmd_ch_ae_stability_set(buf, sizeof(buf), 0, 32) == 0x10);
    check(ntasi_isp_cmd_ch_ae_frame_rate_max_set(buf, sizeof(buf), 0, 7680) == 0x10);
    check(ntasi_isp_cmd_apple_ch_ae_metering_mode_set(buf, sizeof(buf), 0, 3) == 0x10);
    check(ntasi_isp_cmd_apple_ch_ae_fd_scene_metering_config_set(buf, sizeof(buf),
                                                                 0) == 0x24);
    check(ntasi_isp_cmd_apple_ch_temporal_filter_start(buf, sizeof(buf), 0, 0) == 0x14);
    check(ntasi_isp_cmd_apple_ch_motion_history_start(buf, sizeof(buf), 0) == 0x0c);
    check(ntasi_isp_cmd_apple_ch_temporal_filter_enable(buf, sizeof(buf), 0) == 0x0c);

    check(NTASI_ISP_CMD_MAX_SIZE == 0x118);
}

static void test_pmp_ctrl_set_packed_layout(void)
{
    clear();
    check(ntasi_isp_cmd_pmp_ctrl_set(buf, sizeof(buf),
                                     NTASI_ISP_T6020_CLOCK_SCRATCH, 0x1122334455667788ull,
                                     0xaa, 0xbb, NTASI_ISP_T6020_BANDWIDTH_SCRATCH,
                                     0x99aabbccddeeff00ull, 0xcc, 0xdd) == 0x30);

    /*
     * The reference struct is __packed, so bandwidth_scratch begins at 0x1c --
     * an UNALIGNED u64.  A natural-alignment layout would put it at 0x20 and
     * every subsequent field would be wrong.
     */
    check(ntasi_isp_cisp_opcode_get(get64(buf)) == NTASI_ISP_CMD_PMP_CTRL_SET);
    check(get64(buf + 0x08) == NTASI_ISP_T6020_CLOCK_SCRATCH);
    check(get64(buf + 0x10) == 0x1122334455667788ull);
    check(buf[0x18] == 0xaa);
    check(buf[0x19] == 0xbb);
    check(buf[0x1a] == 0x00 && buf[0x1b] == 0x00);
    check(get64(buf + 0x1c) == NTASI_ISP_T6020_BANDWIDTH_SCRATCH);
    check(get64(buf + 0x24) == 0x99aabbccddeeff00ull);
    check(buf[0x2c] == 0xcc);
    check(buf[0x2d] == 0xdd);
    check(buf[0x2e] == 0x00 && buf[0x2f] == 0x00);
}

static void test_output_config_carries_the_real_strides(void)
{
    uint32_t strides[3];
    struct ntasi_isp_frame_geometry geom;

    /* 1920x1080: stride is already aligned, so this case hides stride bugs. */
    check(ntasi_isp_nv12_geometry(1920, 1080, &geom));
    strides[0] = geom.stride[0];
    strides[1] = geom.stride[1];
    strides[2] = 0;

    clear();
    check(ntasi_isp_cmd_ch_output_config_set(buf, sizeof(buf), true, 0, 1920, 1080,
                                             strides, NTASI_ISP_COLORSPACE_REC709,
                                             NTASI_ISP_OUTPUT_FORMAT_YUV_2PLANE) ==
          0x38);
    /* T6020 has scl1 = true, so the SCL1 opcode variant must be used. */
    check(ntasi_isp_cisp_opcode_get(get64(buf)) ==
          NTASI_ISP_CMD_CH_OUTPUT_CONFIG_SCL1_SET);
    check(get32(buf + 0x0c) == 1920);
    check(get32(buf + 0x10) == 1080);
    check(get32(buf + 0x14) == NTASI_ISP_COLORSPACE_REC709);
    check(get32(buf + 0x18) == NTASI_ISP_OUTPUT_FORMAT_YUV_2PLANE);
    check(get32(buf + 0x1c) == 1920);
    check(get32(buf + 0x20) == 1920);
    check(get32(buf + 0x24) == 0);
    check(get32(buf + 0x28) == 0);     /* padding_rows */
    check(get32(buf + 0x2c) == 1080);  /* unk_h0 repeats the height */
    check(get32(buf + 0x30) == 0);     /* compress */
    check(get32(buf + 0x34) == 1920);  /* unk_w2 repeats the width */

    /* 1280x720: the stride is 768, not 720.  This is the green-diagonals bug. */
    check(ntasi_isp_nv12_geometry(1280, 720, &geom));
    check(geom.stride[0] == 1280);
    check(ntasi_isp_nv12_geometry(720, 1280, &geom));
    check(geom.stride[0] == 768);

    /* 1920x1440 landscape: stride 1920.  480x480 would be 512. */
    check(ntasi_isp_stride(480, 1) == 512);

    /* Without scl1 the plain opcode is used. */
    clear();
    check(ntasi_isp_cmd_ch_output_config_set(buf, sizeof(buf), false, 0, 640, 480,
                                             strides, 1, 0) == 0x38);
    check(ntasi_isp_cisp_opcode_get(get64(buf)) == NTASI_ISP_CMD_CH_OUTPUT_CONFIG_SET);

    check(ntasi_isp_cmd_ch_output_config_set(buf, sizeof(buf), true, 0, 1, 1, NULL, 1,
                                             0) == 0u);
}

static void test_crop_set_uses_the_scl1_variant(void)
{
    clear();
    check(ntasi_isp_cmd_ch_crop_set(buf, sizeof(buf), true, 0, 0, 420, 1920, 1080) ==
          0x1c);
    check(ntasi_isp_cisp_opcode_get(get64(buf)) == NTASI_ISP_CMD_CH_CROP_SCL1_SET);
    check(get32(buf + 0x0c) == 0);
    check(get32(buf + 0x10) == 420);
    check(get32(buf + 0x14) == 1920);
    check(get32(buf + 0x18) == 1080);

    clear();
    check(ntasi_isp_cmd_ch_crop_set(buf, sizeof(buf), false, 0, 0, 0, 0, 0) == 0x1c);
    check(ntasi_isp_cisp_opcode_get(get64(buf)) == NTASI_ISP_CMD_CH_CROP_SET);
}

static void test_set_file_load_width_depends_on_firmware_version(void)
{
    /*
     * 13.5 widened `addr` to 64 bits and the block to 0x18.  A shipping M2 Pro
     * pairs as 13.5.  Sending the 12.x form makes the firmware read a
     * half-address; sending the 13.5 form to 12.x shifts `size` off the end.
     */
    clear();
    check(ntasi_isp_cmd_ch_set_file_load(buf, sizeof(buf), NTASI_ISP_FW_13_5, 0,
                                         0x123456789ull, 0xad40) == 0x18);
    check(get32(buf + 0x08) == 0);
    check(get64(buf + 0x0c) == 0x123456789ull);
    check(get32(buf + 0x14) == 0xad40);

    clear();
    check(ntasi_isp_cmd_ch_set_file_load(buf, sizeof(buf), NTASI_ISP_FW_12_4, 0,
                                         0x1234000, 0xad40) == 0x14);
    check(get32(buf + 0x0c) == 0x1234000);
    check(get32(buf + 0x10) == 0xad40);

    /* An address that does not fit the 12.x field must be refused, not cut. */
    clear();
    check(ntasi_isp_cmd_ch_set_file_load(buf, sizeof(buf), NTASI_ISP_FW_12_3, 0,
                                         0x100000000ull, 1) == 0u);
    check(buf[0] == 0xa5);

    /* And an unpaired firmware must fail closed rather than guess a width. */
    clear();
    check(ntasi_isp_cmd_ch_set_file_load(buf, sizeof(buf), NTASI_ISP_FW_UNKNOWN, 0,
                                         0x1000, 1) == 0u);
    check(buf[0] == 0xa5);
}

static void test_buffer_pool_config_layout(void)
{
    clear();
    check(ntasi_isp_cmd_ch_buffer_pool_config_set(buf, sizeof(buf), 0,
                                                  NTASI_ISP_POOL_TYPE_META, 16,
                                                  NTASI_ISP_META_SIZE) == 0x9c);
    check(get32(buf + 0x08) == 0);
    check(buf[0x0c] == NTASI_ISP_POOL_TYPE_META);
    check(get32(buf + 0x10) == NTASI_ISP_META_SIZE);
    check(get32(buf + 0x14) == NTASI_ISP_META_SIZE);
    /* data_blocks lands at 0x30 + 0x19 * 4 = 0x94. */
    check(get32(buf + 0x94) == 1);
    check(get32(buf + 0x98) == 0);
    check(NTASI_ISP_META_SIZE == 0x4840); /* ISP_META_SIZE_T8112 */

    /* The firmware times out if more buffers are submitted than declared. */
    check(ntasi_isp_cmd_ch_buffer_pool_config_set(buf, sizeof(buf), 0, 0,
                                                  NTASI_ISP_MAX_BUFFERS + 1,
                                                  NTASI_ISP_META_SIZE) == 0u);
    check(ntasi_isp_cmd_ch_buffer_pool_config_set(buf, sizeof(buf), 0, 0, 0,
                                                  NTASI_ISP_META_SIZE) == 0u);
}

static void test_ch_info_decoder_offsets(void)
{
    uint8_t info[NTASI_ISP_CMD_SIZE_CH_INFO];
    struct ntasi_isp_ch_info_result out;
    uint32_t i;

    /*
     * These offsets were recomputed from the packed layout.  The reference's
     * own field names lie here: module_sn is declared after a u16 `pad_9c` so
     * it starts at 0x9e, and the field NAMED pad_b0 actually sits at 0xb2.
     */
    check(NTASI_ISP_CH_INFO_VERSION_OFFSET == 0x20);
    check(NTASI_ISP_CH_INFO_NUM_PRESETS_OFFSET == 0x60);
    check(NTASI_ISP_CH_INFO_TIMESTAMP_FREQ_OFFSET == 0x98);
    check(NTASI_ISP_CH_INFO_MODULE_SN_OFFSET == 0x9e);
    check(NTASI_ISP_CH_INFO_MODULE_SN_OFFSET + NTASI_ISP_CH_INFO_MODULE_SN_SIZE ==
          0xb2);

    memset(info, 0, sizeof(info));
    put32(info + NTASI_ISP_CH_INFO_CHAN_OFFSET, 0);
    put32(info + NTASI_ISP_CH_INFO_VERSION_OFFSET, NTASI_ISP_SENSOR_VERSION_IMX558);
    put32(info + NTASI_ISP_CH_INFO_NUM_PRESETS_OFFSET, 6);
    put32(info + NTASI_ISP_CH_INFO_TIMESTAMP_FREQ_OFFSET, 24000000);
    memcpy(info + NTASI_ISP_CH_INFO_MODULE_SN_OFFSET, "DXC1234567890", 13);

    check(ntasi_isp_cmd_ch_info_decode(info, sizeof(info), &out));
    check(out.version == NTASI_ISP_SENSOR_VERSION_IMX558);
    check(out.num_presets == 6);
    check(out.timestamp_freq == 24000000);
    check(strcmp(out.module_sn, "DXC1234567890") == 0);

    /*
     * An unterminated 20-byte serial must still come back terminated.  The
     * reference prints it with %s straight from the struct.
     */
    memset(info + NTASI_ISP_CH_INFO_MODULE_SN_OFFSET, 'Z',
           NTASI_ISP_CH_INFO_MODULE_SN_SIZE);
    check(ntasi_isp_cmd_ch_info_decode(info, sizeof(info), &out));
    check(strlen(out.module_sn) == NTASI_ISP_CH_INFO_MODULE_SN_SIZE);

    check(!ntasi_isp_cmd_ch_info_decode(info, sizeof(info) - 1, &out));

    /*
     * The firmware WILL report more than one preset on this machine.  That is
     * exactly why num_presets must never be used to drive a config selection.
     */
    check(out.num_presets == 6);
    for (i = 1; i < out.num_presets; i++)
        check(!ntasi_isp_config_index_is_permitted(i));

    /* Sensor gate. */
    check(ntasi_isp_sensor_version_is_supported(NTASI_ISP_SENSOR_VERSION_IMX558));
    check(ntasi_isp_sensor_version_is_supported(0x248));
    check(ntasi_isp_sensor_version_is_supported(0x364));
    check(!ntasi_isp_sensor_version_is_supported(0x772));
    check(!ntasi_isp_sensor_version_is_supported(0));
}

static void test_camera_config_decoder_offsets(void)
{
    uint8_t cfg[NTASI_ISP_CMD_SIZE_CH_CAMERA_CONFIG];
    struct ntasi_isp_camera_config_result out;

    /*
     * The reference names these fields unk_28/unk_2c while they sit at
     * 0x18/0x1c, so the u16 quartet at 0x10..0x17 is easy to place wrong.
     */
    check(NTASI_ISP_CAMERA_CONFIG_IN_WIDTH_OFFSET == 0x10);
    check(NTASI_ISP_CAMERA_CONFIG_OUT_HEIGHT_OFFSET == 0x16);
    check(NTASI_ISP_CAMERA_CONFIG_SENSOR_CLK_OFFSET == 0x60);
    check(NTASI_ISP_CAMERA_CONFIG_OUT_HEIGHT2_OFFSET + 4 ==
          NTASI_ISP_CMD_SIZE_CH_CAMERA_CONFIG);

    memset(cfg, 0, sizeof(cfg));
    put32(cfg + NTASI_ISP_CAMERA_CONFIG_PRESET_OFFSET, 0);
    put16(cfg + NTASI_ISP_CAMERA_CONFIG_IN_WIDTH_OFFSET, 1920);
    put16(cfg + NTASI_ISP_CAMERA_CONFIG_IN_HEIGHT_OFFSET, 1920);
    put16(cfg + NTASI_ISP_CAMERA_CONFIG_OUT_WIDTH_OFFSET, 1920);
    put16(cfg + NTASI_ISP_CAMERA_CONFIG_OUT_HEIGHT_OFFSET, 1080);
    put32(cfg + NTASI_ISP_CAMERA_CONFIG_IN_WIDTH2_OFFSET, 1920);
    put32(cfg + NTASI_ISP_CAMERA_CONFIG_OUT_WIDTH2_OFFSET, 1920);

    check(ntasi_isp_cmd_camera_config_decode(cfg, sizeof(cfg), &out));
    check(out.in_width == 1920);
    check(out.in_height == 1920); /* the square sensor */
    check(out.out_width == 1920);
    check(out.out_height == 1080);
    check(out.in_width2 == 1920);
    check(out.out_width2 == 1920);
    check(!ntasi_isp_cmd_camera_config_decode(cfg, 0xdb, &out));
}

static void test_config_get_decoder(void)
{
    uint8_t cfg[NTASI_ISP_CMD_SIZE_CONFIG_GET];
    struct ntasi_isp_config_get_result out;

    memset(cfg, 0, sizeof(cfg));
    put32(cfg + 0x08, 24000000);
    put32(cfg + 0x0c, 1);
    check(ntasi_isp_cmd_config_get_decode(cfg, sizeof(cfg), &out));
    check(out.timestamp_freq == 24000000);
    check(out.num_channels == 1);
    check(!ntasi_isp_cmd_config_get_decode(cfg, 0x1b, &out));
}

static void test_io_request_framing(void)
{
    struct ntasi_isp_message req;

    ntasi_isp_cisp_request(&req, 0x00c49000ull, 0x0c, 0);
    check(req.arg[0] == 0x00c49000ull);
    check(req.arg[1] == 0x0c);
    check(req.arg[2] == 0);
    check(req.arg[3] == 0 && req.arg[7] == 0);

    /* A read-back command declares a non-zero outsize. */
    ntasi_isp_cisp_request(&req, 0x00c49000ull, 0x118, 0x118);
    check(req.arg[1] == 0x118 && req.arg[2] == 0x118);
}

static void test_start_sequence_constants(void)
{
    /*
     * isp_start_command_processor() sends these four in order before any
     * CISP_CMD_CH_* becomes legal.  None of the addresses is host MMIO; they
     * are all command payloads (isp-cmd.c:114-173), so none needs a _CRS entry.
     */
    clear();
    check(ntasi_isp_cmd_set_isp_pmu_base(buf, sizeof(buf), NTASI_ISP_PMU_BASE) == 0x10);
    check(get64(buf + 0x08) == 0x290284000ull);
    check(NTASI_ISP_PMU_BASE == NTASI_ISP_PMGR_EAST_BASE + NTASI_ISP_PS_ISP_CPU);

    clear();
    check(ntasi_isp_cmd_set_dsid_clr_req_base(buf, sizeof(buf),
                                              NTASI_ISP_T6020_DSID_CLR_BASE0,
                                              NTASI_ISP_T6020_DSID_CLR_RANGE0) == 0x14);
    check(get64(buf + 0x08) == 0x200f14000ull);
    check(get32(buf + 0x10) == 0x1000);
    check(NTASI_ISP_T6020_DSID_COUNT == 1);
}

static void test_mlvnr_endpoint_sharpness_and_crop(void)
{
    uint8_t cfg[NTASI_ISP_CMD_SIZE_CAMERA_CONFIG_H17];
    struct ntasi_isp_camera_config_result out;
    uint32_t sx = 0, sy = 0, sw = 0, sh = 0;

    /* IPC_ENDPOINT_SET2 / UNSET2 (0x30 bytes, Linux cmd_ipc_endpoint_set2) */
    clear();
    check(ntasi_isp_cmd_ipc_endpoint_set2(buf, sizeof(buf), true,
                                          0x1800000ull, 0x1804000ull, 0x4000u,
                                          0x421660000ull, 1u) == 0x30u);
    check(get64(buf + 0x00) == ntasi_isp_cisp_opcode(NTASI_ISP_CMD_IPC_ENDPOINT_SET2));
    check(get32(buf + 0x08) == 0u);
    check(get64(buf + 0x0c) == 0x1800000ull);
    check(get32(buf + 0x14) == 0x4000u);
    check(get64(buf + 0x18) == 0x1804000ull);
    check(get32(buf + 0x20) == 0x4000u);
    check(get64(buf + 0x24) == 0x421660000ull);
    check(get32(buf + 0x2c) == 1u);

    clear();
    check(ntasi_isp_cmd_ipc_endpoint_set2(buf, sizeof(buf), false,
                                          0x1800000ull, 0x1804000ull, 0x4000u,
                                          0x421660000ull, 1u) == 0x30u);
    check(get64(buf + 0x00) == ntasi_isp_cisp_opcode(NTASI_ISP_CMD_IPC_ENDPOINT_UNSET2));
    check(ntasi_isp_cmd_ipc_endpoint_set2(buf, 0x2fu, true, 0, 0, 0, 0, 0) == 0u);

    /* CH_SHARPNESS_SET (0x14 bytes: chan, unk_0c=0, strength at +0x10) */
    clear();
    check(ntasi_isp_cmd_ch_sharpness_set(buf, sizeof(buf), 0u, NTASI_ISP_MLVNR_SHARPNESS) == 0x14u);
    check(get64(buf + 0x00) == ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_SHARPNESS_SET));
    check(get32(buf + 0x08) == 0u);
    check(get32(buf + 0x0c) == 0u);
    check(get32(buf + 0x10) == 0xc0u);
    check(ntasi_isp_cmd_ch_sharpness_set(buf, 0x13u, 0u, 0x80u) == 0u);

    /* MLVNR_MODE_CONFIG_SET (0x24 bytes) */
    clear();
    check(ntasi_isp_cmd_apple_ch_mlvnr_mode_config_set(buf, sizeof(buf), 0u, 2u, 0u, 0u, 30u, 0u) == 0x24u);
    check(get64(buf + 0x00) == ntasi_isp_cisp_opcode(NTASI_ISP_CMD_APPLE_CH_MLVNR_MODE_CONFIG_SET));
    check(get32(buf + 0x0c) == 2u);
    check(get32(buf + 0x18) == 30u);
    check(get32(buf + 0x1c) == 30u);

    /* CH_CAMERA_CONFIG_GET H17 (0x120 bytes) + decode validation */
    memset(cfg, 0, sizeof(cfg));
    check(ntasi_isp_cmd_ch_camera_config_get_h17(cfg, sizeof(cfg), 0u, 7u) == 0x120u);
    put16(cfg + NTASI_ISP_CAMERA_CONFIG_IN_WIDTH_OFFSET, 3040u);
    put16(cfg + NTASI_ISP_CAMERA_CONFIG_IN_HEIGHT_OFFSET, 2880u);
    put16(cfg + NTASI_ISP_CAMERA_CONFIG_OUT_WIDTH_OFFSET, 3040u);
    put16(cfg + NTASI_ISP_CAMERA_CONFIG_OUT_HEIGHT_OFFSET, 2880u);
    check(ntasi_isp_cmd_ch_camera_config_decode_h17(cfg, sizeof(cfg), 0u, 7u, &out));
    check(out.out_width == 3040u && out.out_height == 2880u);

    /* Negative controls: wrong preset, odd dimension, >16384, short buffer */
    check(!ntasi_isp_cmd_ch_camera_config_decode_h17(cfg, sizeof(cfg), 0u, 8u, &out));
    put16(cfg + NTASI_ISP_CAMERA_CONFIG_OUT_WIDTH_OFFSET, 3041u);
    check(!ntasi_isp_cmd_ch_camera_config_decode_h17(cfg, sizeof(cfg), 0u, 7u, &out));
    put16(cfg + NTASI_ISP_CAMERA_CONFIG_OUT_WIDTH_OFFSET, 16386u);
    check(!ntasi_isp_cmd_ch_camera_config_decode_h17(cfg, sizeof(cfg), 0u, 7u, &out));
    put16(cfg + NTASI_ISP_CAMERA_CONFIG_OUT_WIDTH_OFFSET, 3040u);
    check(!ntasi_isp_cmd_ch_camera_config_decode_h17(cfg, 0x11fu, 0u, 7u, &out));

    /* Crop scaling: config 8 (1520x1440) -> config 7 (3040x2880) */
    check(ntasi_isp_mlvnr_scale_crop(1520u, 1440u, 3040u, 2880u,
                                     0u, 292u, 1520u, 856u,
                                     &sx, &sy, &sw, &sh));
    check(sx == 0u && sy == 584u && sw == 3040u && sh == 1712u);

    check(ntasi_isp_mlvnr_scale_crop(1520u, 1440u, 3040u, 2880u,
                                     40u, 180u, 1440u, 1080u,
                                     &sx, &sy, &sw, &sh));
    check(sx == 80u && sy == 360u && sw == 2880u && sh == 2160u);

    check(!ntasi_isp_mlvnr_scale_crop(1520u, 1440u, 0u, 2880u,
                                      0u, 0u, 1520u, 1440u,
                                      &sx, &sy, &sw, &sh));
}

int main(void)
{
    test_opcode_encoding();
    test_config_select_refuses_every_nonzero_preset();
    test_short_buffer_writes_nothing();
    test_block_sizes_match_the_static_asserts();
    test_pmp_ctrl_set_packed_layout();
    test_output_config_carries_the_real_strides();
    test_crop_set_uses_the_scl1_variant();
    test_set_file_load_width_depends_on_firmware_version();
    test_buffer_pool_config_layout();
    test_ch_info_decoder_offsets();
    test_camera_config_decoder_offsets();
    test_config_get_decoder();
    test_io_request_framing();
    test_start_sequence_constants();
    test_mlvnr_endpoint_sharpness_and_crop();

    if (failures != 0) {
        printf("apple-isp-cmd: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("apple-isp-cmd: command encoding, decoding and the config-0 pin passed\n");
    return 0;
}
