/* SPDX-License-Identifier: MIT */
/*
 * CISP command encode/decode.  See AppleIspCmdCore.h for the transport model
 * and for why the config-index pin is enforced here as well as in
 * AppleIspCore.
 */

#include "AppleIspCmdCore.h"

/* -- little-endian primitives -------------------------------------------- */

static void isp_put8(uint8_t *p, uint8_t v)
{
    p[0] = v;
}

static void isp_put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void isp_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void isp_put64(uint8_t *p, uint64_t v)
{
    isp_put32(p, (uint32_t)(v & 0xffffffffu));
    isp_put32(p + 4, (uint32_t)((v >> 32) & 0xffffffffu));
}

static uint16_t isp_get16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t isp_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/*
 * Zero the block and stamp the opcode.  Returns false when the caller's buffer
 * is too small -- and in that case nothing at all has been written, so a caller
 * that drops the result sends a zero block rather than a half-formed command.
 */
static bool isp_cmd_begin(uint8_t *buf, size_t len, size_t need, uint32_t command)
{
    size_t i;

    if (buf == NULL || len < need)
        return false;

    for (i = 0; i < need; i++)
        buf[i] = 0u;

    isp_put64(buf, ntasi_isp_cisp_opcode(command));
    return true;
}

uint64_t ntasi_isp_cisp_opcode(uint32_t command)
{
    return (uint64_t)command << NTASI_ISP_CISP_OPCODE_SHIFT;
}

uint32_t ntasi_isp_cisp_opcode_get(uint64_t encoded)
{
    return (uint32_t)(encoded >> NTASI_ISP_CISP_OPCODE_SHIFT);
}

/* -- opcode-only and single-argument commands ---------------------------- */

static size_t isp_cmd_u32(uint8_t *buf, size_t len, size_t need, uint32_t command,
                          uint32_t value)
{
    if (!isp_cmd_begin(buf, len, need, command))
        return 0u;
    isp_put32(buf + 0x08u, value);
    return need;
}

static size_t isp_cmd_chan_u32(uint8_t *buf, size_t len, size_t need,
                               uint32_t command, uint32_t chan, uint32_t value)
{
    if (!isp_cmd_begin(buf, len, need, command))
        return 0u;
    isp_put32(buf + 0x08u, chan);
    isp_put32(buf + 0x0cu, value);
    return need;
}

static size_t isp_cmd_chan_only(uint8_t *buf, size_t len, size_t need,
                                uint32_t command, uint32_t chan)
{
    if (!isp_cmd_begin(buf, len, need, command))
        return 0u;
    isp_put32(buf + 0x08u, chan);
    return need;
}

size_t ntasi_isp_cmd_start(uint8_t *buf, size_t len, uint32_t mode)
{
    return isp_cmd_u32(buf, len, NTASI_ISP_CMD_SIZE_START, NTASI_ISP_CMD_START, mode);
}

size_t ntasi_isp_cmd_stop(uint8_t *buf, size_t len, uint32_t mode)
{
    return isp_cmd_u32(buf, len, NTASI_ISP_CMD_SIZE_STOP, NTASI_ISP_CMD_STOP, mode);
}

size_t ntasi_isp_cmd_suspend(uint8_t *buf, size_t len)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_SUSPEND, NTASI_ISP_CMD_SUSPEND))
        return 0u;
    return NTASI_ISP_CMD_SIZE_SUSPEND;
}

size_t ntasi_isp_cmd_power_down(uint8_t *buf, size_t len)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_POWER_DOWN,
                       NTASI_ISP_CMD_POWER_DOWN))
        return 0u;
    return NTASI_ISP_CMD_SIZE_POWER_DOWN;
}

size_t ntasi_isp_cmd_print_enable(uint8_t *buf, size_t len, uint32_t enable)
{
    return isp_cmd_u32(buf, len, NTASI_ISP_CMD_SIZE_PRINT_ENABLE,
                       NTASI_ISP_CMD_PRINT_ENABLE, enable);
}

size_t ntasi_isp_cmd_trace_enable(uint8_t *buf, size_t len, uint32_t enable)
{
    return isp_cmd_u32(buf, len, NTASI_ISP_CMD_SIZE_PRINT_ENABLE,
                       NTASI_ISP_CMD_TRACE_ENABLE, enable);
}

size_t ntasi_isp_cmd_flicker_sensor_set(uint8_t *buf, size_t len, uint32_t mode)
{
    return isp_cmd_u32(buf, len, NTASI_ISP_CMD_SIZE_FLICKER_SENSOR_SET,
                       NTASI_ISP_CMD_FLICKER_SENSOR_SET, mode);
}

size_t ntasi_isp_cmd_set_isp_pmu_base(uint8_t *buf, size_t len, uint64_t pmu_base)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_SET_ISP_PMU_BASE,
                       NTASI_ISP_CMD_SET_ISP_PMU_BASE))
        return 0u;
    isp_put64(buf + 0x08u, pmu_base);
    return NTASI_ISP_CMD_SIZE_SET_ISP_PMU_BASE;
}

size_t ntasi_isp_cmd_set_dsid_clr_req_base(uint8_t *buf, size_t len, uint64_t base,
                                           uint32_t range)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_SET_DSID_CLR_REG_BASE,
                       NTASI_ISP_CMD_SET_DSID_CLR_REG_BASE))
        return 0u;
    isp_put64(buf + 0x08u, base);
    isp_put32(buf + 0x10u, range);
    return NTASI_ISP_CMD_SIZE_SET_DSID_CLR_REG_BASE;
}

size_t ntasi_isp_cmd_pmp_ctrl_set(uint8_t *buf, size_t len, uint64_t clock_scratch,
                                  uint64_t clock_base, uint8_t clock_bit,
                                  uint8_t clock_size, uint64_t bandwidth_scratch,
                                  uint64_t bandwidth_base, uint8_t bandwidth_bit,
                                  uint8_t bandwidth_size)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_PMP_CTRL_SET,
                       NTASI_ISP_CMD_PMP_CTRL_SET))
        return 0u;

    /*
     * Packed layout: u64 opcode, u64 clock_scratch, u64 clock_base, u8 bit,
     * u8 size, u16 pad, u64 bandwidth_scratch, u64 bandwidth_base, u8 bit,
     * u8 size, u16 pad -- 0x30 bytes with no compiler padding anywhere.
     */
    isp_put64(buf + 0x08u, clock_scratch);
    isp_put64(buf + 0x10u, clock_base);
    isp_put8(buf + 0x18u, clock_bit);
    isp_put8(buf + 0x19u, clock_size);
    isp_put16(buf + 0x1au, 0u);
    isp_put64(buf + 0x1cu, bandwidth_scratch);
    isp_put64(buf + 0x24u, bandwidth_base);
    isp_put8(buf + 0x2cu, bandwidth_bit);
    isp_put8(buf + 0x2du, bandwidth_size);
    isp_put16(buf + 0x2eu, 0u);
    return NTASI_ISP_CMD_SIZE_PMP_CTRL_SET;
}

/* -- per-channel commands ------------------------------------------------- */

size_t ntasi_isp_cmd_ch_start(uint8_t *buf, size_t len, uint32_t chan)
{
    return isp_cmd_chan_only(buf, len, NTASI_ISP_CMD_SIZE_CH_START,
                             NTASI_ISP_CMD_CH_START, chan);
}

size_t ntasi_isp_cmd_ch_stop(uint8_t *buf, size_t len, uint32_t chan)
{
    return isp_cmd_chan_only(buf, len, NTASI_ISP_CMD_SIZE_CH_STOP,
                             NTASI_ISP_CMD_CH_STOP, chan);
}

size_t ntasi_isp_cmd_ch_buffer_return(uint8_t *buf, size_t len, uint32_t chan)
{
    return isp_cmd_chan_only(buf, len, NTASI_ISP_CMD_SIZE_CH_BUFFER_RETURN,
                             NTASI_ISP_CMD_CH_BUFFER_RETURN, chan);
}

size_t ntasi_isp_cmd_ch_camera_config_select(uint8_t *buf, size_t len,
                                             uint32_t chan, uint32_t preset)
{
    /*
     * THE rule.  Every preset in isp-imx558-cfg0.dtsi carries
     * apple,config-index = <0> because every other configuration on this
     * machine enables MLVNR, which runs on the Apple Neural Engine, and the ISP
     * firmware crashes mid-stream without an ANE driver -- with no host-side
     * diagnostic at all.  CISP_CMD_CH_INFO_GET will cheerfully report several
     * presets and the firmware will cheerfully accept a higher index.
     *
     * Refusing here, rather than trusting the caller, means the only way to
     * ship a crash is to edit this function.
     */
    if (!ntasi_isp_config_index_is_permitted(preset))
        return 0u;

    return isp_cmd_chan_u32(buf, len, NTASI_ISP_CMD_SIZE_CH_CAMERA_CONFIG_SELECT,
                            NTASI_ISP_CMD_CH_CAMERA_CONFIG_SELECT, chan, preset);
}

size_t ntasi_isp_cmd_ch_set_file_load(uint8_t *buf, size_t len,
                                      enum ntasi_isp_firmware_version version,
                                      uint32_t chan, uint64_t addr, uint32_t size)
{
    if (version == NTASI_ISP_FW_UNKNOWN) {
        /*
         * Fail closed.  The 12.x block puts a u32 address at 0x0c and the 13.5
         * block a u64; guessing writes a truncated or misaligned pointer into
         * the firmware's calibration loader.
         */
        return 0u;
    }

    if (version >= NTASI_ISP_FW_13_5) {
        if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_CH_SET_FILE_LOAD64,
                           NTASI_ISP_CMD_CH_SET_FILE_LOAD))
            return 0u;
        isp_put32(buf + 0x08u, chan);
        isp_put64(buf + 0x0cu, addr);
        isp_put32(buf + 0x14u, size);
        return NTASI_ISP_CMD_SIZE_CH_SET_FILE_LOAD64;
    }

    if (addr > 0xffffffffu)
        return 0u; /* would silently truncate */

    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_CH_SET_FILE_LOAD,
                       NTASI_ISP_CMD_CH_SET_FILE_LOAD))
        return 0u;
    isp_put32(buf + 0x08u, chan);
    isp_put32(buf + 0x0cu, (uint32_t)addr);
    isp_put32(buf + 0x10u, size);
    return NTASI_ISP_CMD_SIZE_CH_SET_FILE_LOAD;
}

size_t ntasi_isp_cmd_ch_sbs_enable(uint8_t *buf, size_t len, uint32_t chan,
                                   uint32_t enable)
{
    return isp_cmd_chan_u32(buf, len, NTASI_ISP_CMD_SIZE_CH_SBS_ENABLE,
                            NTASI_ISP_CMD_CH_SBS_ENABLE, chan, enable);
}

size_t ntasi_isp_cmd_ch_crop_set(uint8_t *buf, size_t len, bool scl1, uint32_t chan,
                                 uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2)
{
    uint32_t command = scl1 ? NTASI_ISP_CMD_CH_CROP_SCL1_SET
                            : NTASI_ISP_CMD_CH_CROP_SET;

    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_CH_CROP_SET, command))
        return 0u;

    isp_put32(buf + 0x08u, chan);
    isp_put32(buf + 0x0cu, x1);
    isp_put32(buf + 0x10u, y1);
    isp_put32(buf + 0x14u, x2);
    isp_put32(buf + 0x18u, y2);
    return NTASI_ISP_CMD_SIZE_CH_CROP_SET;
}

size_t ntasi_isp_cmd_ch_output_config_set(uint8_t *buf, size_t len, bool scl1,
                                          uint32_t chan, uint32_t width,
                                          uint32_t height,
                                          const uint32_t strides[3],
                                          uint32_t colorspace, uint32_t format)
{
    uint32_t command = scl1 ? NTASI_ISP_CMD_CH_OUTPUT_CONFIG_SCL1_SET
                            : NTASI_ISP_CMD_CH_OUTPUT_CONFIG_SET;
    uint32_t i;

    if (strides == NULL)
        return 0u;
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_CH_OUTPUT_CONFIG_SET, command))
        return 0u;

    isp_put32(buf + 0x08u, chan);
    isp_put32(buf + 0x0cu, width);
    isp_put32(buf + 0x10u, height);
    isp_put32(buf + 0x14u, colorspace);
    isp_put32(buf + 0x18u, format);
    for (i = 0; i < NTASI_ISP_OUTPUT_STRIDE_SLOTS; i++)
        isp_put32(buf + 0x1cu + (size_t)i * 4u, strides[i]);
    isp_put32(buf + 0x28u, 0u);      /* padding_rows */
    isp_put32(buf + 0x2cu, height);  /* unk_h0: the reference repeats height */
    isp_put32(buf + 0x30u, 0u);      /* compress */
    isp_put32(buf + 0x34u, width);   /* unk_w2: and repeats width */
    return NTASI_ISP_CMD_SIZE_CH_OUTPUT_CONFIG_SET;
}

size_t ntasi_isp_cmd_ch_preview_stream_set(uint8_t *buf, size_t len, uint32_t chan,
                                           uint32_t stream)
{
    return isp_cmd_chan_u32(buf, len, NTASI_ISP_CMD_SIZE_CH_PREVIEW_STREAM_SET,
                            NTASI_ISP_CMD_CH_PREVIEW_STREAM_SET, chan, stream);
}

size_t ntasi_isp_cmd_ch_cnr_start(uint8_t *buf, size_t len, uint32_t chan)
{
    return isp_cmd_chan_only(buf, len, NTASI_ISP_CMD_SIZE_CH_CNR_START,
                             NTASI_ISP_CMD_CH_CNR_START, chan);
}

size_t ntasi_isp_cmd_ch_mbnr_enable(uint8_t *buf, size_t len, uint32_t chan,
                                    uint32_t use_case, uint32_t mode,
                                    uint32_t enable_chroma)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_CH_MBNR_ENABLE,
                       NTASI_ISP_CMD_CH_MBNR_ENABLE))
        return 0u;

    isp_put32(buf + 0x08u, chan);
    isp_put32(buf + 0x0cu, use_case);
    isp_put32(buf + 0x10u, mode);
    isp_put32(buf + 0x14u, enable_chroma);
    return NTASI_ISP_CMD_SIZE_CH_MBNR_ENABLE;
}

size_t ntasi_isp_cmd_ch_sif_pixel_format_set(uint8_t *buf, size_t len, uint32_t chan)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_CH_SIF_PIXEL_FORMAT_SET,
                       NTASI_ISP_CMD_CH_SIF_PIXEL_FORMAT_SET))
        return 0u;

    /* u64 opcode, u32 chan, u8 format, u8 type, u16 compress, u32 unk_10. */
    isp_put32(buf + 0x08u, chan);
    isp_put8(buf + 0x0cu, NTASI_ISP_SIF_PIXEL_FORMAT);
    isp_put8(buf + 0x0du, NTASI_ISP_SIF_PIXEL_TYPE);
    isp_put16(buf + 0x0eu, 0u);
    isp_put32(buf + 0x10u, 0u);
    return NTASI_ISP_CMD_SIZE_CH_SIF_PIXEL_FORMAT_SET;
}

size_t ntasi_isp_cmd_ch_lpdp_hs_receiver_tuning_set(uint8_t *buf, size_t len,
                                                    uint32_t chan, uint32_t unk1,
                                                    uint32_t unk2)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_CH_LPDP_TUNING_SET,
                       NTASI_ISP_CMD_CH_LPDP_HS_RECEIVER_TUNING_SET))
        return 0u;

    isp_put32(buf + 0x08u, chan);
    isp_put32(buf + 0x0cu, unk1);
    isp_put32(buf + 0x10u, unk2);
    return NTASI_ISP_CMD_SIZE_CH_LPDP_TUNING_SET;
}

size_t ntasi_isp_cmd_ch_buffer_recycle_mode_set(uint8_t *buf, size_t len,
                                                uint32_t chan, uint32_t mode)
{
    return isp_cmd_chan_u32(buf, len, NTASI_ISP_CMD_SIZE_CH_BUFFER_RECYCLE_MODE_SET,
                            NTASI_ISP_CMD_CH_BUFFER_RECYCLE_MODE_SET, chan, mode);
}

size_t ntasi_isp_cmd_ch_buffer_recycle_start(uint8_t *buf, size_t len, uint32_t chan)
{
    return isp_cmd_chan_only(buf, len, NTASI_ISP_CMD_SIZE_CH_BUFFER_RECYCLE_START,
                             NTASI_ISP_CMD_CH_BUFFER_RECYCLE_START, chan);
}

size_t ntasi_isp_cmd_ch_buffer_pool_config_set(uint8_t *buf, size_t len,
                                               uint32_t chan, uint16_t type,
                                               uint16_t count, uint32_t meta_size)
{
    if (count == 0u || count > NTASI_ISP_MAX_BUFFERS)
        return 0u;
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_CH_BUFFER_POOL_CONFIG_SET,
                       NTASI_ISP_CMD_CH_BUFFER_POOL_CONFIG_SET))
        return 0u;

    /*
     * u64 opcode, u32 chan, u16 type, u16 count, u32 meta_size0, u32 meta_size1,
     * u64 unk0..2, u32 zero[0x19], u32 data_blocks, u32 compress = 0x9c bytes.
     * data_blocks lands at 0x08 + 4 + 2 + 2 + 4 + 4 + 24 + 100 = 0x94.
     */
    isp_put32(buf + 0x08u, chan);
    isp_put16(buf + 0x0cu, type);
    isp_put16(buf + 0x0eu, count);
    isp_put32(buf + 0x10u, meta_size);
    isp_put32(buf + 0x14u, meta_size);
    isp_put32(buf + 0x94u, 1u); /* data_blocks */
    isp_put32(buf + 0x98u, 0u); /* compress */
    return NTASI_ISP_CMD_SIZE_CH_BUFFER_POOL_CONFIG_SET;
}

size_t ntasi_isp_cmd_ch_ae_stability_set(uint8_t *buf, size_t len, uint32_t chan,
                                         uint32_t stability)
{
    return isp_cmd_chan_u32(buf, len, NTASI_ISP_CMD_SIZE_CH_AE_STABILITY_SET,
                            NTASI_ISP_CMD_CH_AE_STABILITY_SET, chan, stability);
}

size_t ntasi_isp_cmd_ch_ae_stability_to_stable_set(uint8_t *buf, size_t len,
                                                   uint32_t chan, uint32_t stability)
{
    return isp_cmd_chan_u32(buf, len, NTASI_ISP_CMD_SIZE_CH_AE_STABILITY_SET,
                            NTASI_ISP_CMD_CH_AE_STABILITY_TO_STABLE_SET, chan,
                            stability);
}

size_t ntasi_isp_cmd_ch_ae_frame_rate_max_set(uint8_t *buf, size_t len, uint32_t chan,
                                              uint32_t framerate)
{
    return isp_cmd_chan_u32(buf, len, NTASI_ISP_CMD_SIZE_CH_AE_FRAME_RATE_SET,
                            NTASI_ISP_CMD_CH_AE_FRAME_RATE_MAX_SET, chan, framerate);
}

size_t ntasi_isp_cmd_ch_ae_frame_rate_min_set(uint8_t *buf, size_t len, uint32_t chan,
                                              uint32_t framerate)
{
    return isp_cmd_chan_u32(buf, len, NTASI_ISP_CMD_SIZE_CH_AE_FRAME_RATE_SET,
                            NTASI_ISP_CMD_CH_AE_FRAME_RATE_MIN_SET, chan, framerate);
}

size_t ntasi_isp_cmd_apple_ch_ae_metering_mode_set(uint8_t *buf, size_t len,
                                                   uint32_t chan, uint32_t mode)
{
    return isp_cmd_chan_u32(buf, len, NTASI_ISP_CMD_SIZE_AE_METERING_MODE_SET,
                            NTASI_ISP_CMD_APPLE_CH_AE_METERING_MODE_SET, chan, mode);
}

size_t ntasi_isp_cmd_apple_ch_ae_fd_scene_metering_config_set(uint8_t *buf,
                                                              size_t len,
                                                              uint32_t chan)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_AE_FD_SCENE_METERING,
                       NTASI_ISP_CMD_APPLE_CH_AE_FD_SCENE_METERING_CONFIG_SET))
        return 0u;

    /*
     * Six opaque constants, copied verbatim from isp-cmd.c:541-551.  Their
     * meaning is unknown; they are reproduced exactly because the reference is
     * known to work on this exact machine and there is nothing to derive them
     * from.  Flagged ASSUMED in the driver README.
     */
    isp_put32(buf + 0x08u, chan);
    isp_put32(buf + 0x0cu, 0xb8u);
    isp_put32(buf + 0x10u, 0x2000200u);
    isp_put32(buf + 0x14u, 0x280800u);
    isp_put32(buf + 0x18u, 0xe10028u);
    isp_put32(buf + 0x1cu, 0xa0399u);
    isp_put32(buf + 0x20u, 0x3cc02ccu);
    return NTASI_ISP_CMD_SIZE_AE_FD_SCENE_METERING;
}

size_t ntasi_isp_cmd_ipc_endpoint_set2(uint8_t *buf, size_t len, bool set,
                                       uint64_t read_ring, uint64_t write_ring,
                                       uint32_t ring_size, uint64_t doorbell,
                                       uint32_t doorbell_value)
{
    uint32_t op = set ? NTASI_ISP_CMD_IPC_ENDPOINT_SET2
                      : NTASI_ISP_CMD_IPC_ENDPOINT_UNSET2;

    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_IPC_ENDPOINT_SET2, op))
        return 0u;
    isp_put32(buf + 0x08u, 0u);
    isp_put64(buf + 0x0cu, read_ring);
    isp_put32(buf + 0x14u, ring_size);
    isp_put64(buf + 0x18u, write_ring);
    isp_put32(buf + 0x20u, ring_size);
    isp_put64(buf + 0x24u, doorbell);
    isp_put32(buf + 0x2cu, doorbell_value);
    return NTASI_ISP_CMD_SIZE_IPC_ENDPOINT_SET2;
}

size_t ntasi_isp_cmd_ch_camera_config_get_h17(uint8_t *buf, size_t len,
                                              uint32_t chan, uint32_t preset)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_CAMERA_CONFIG_H17,
                       NTASI_ISP_CMD_CH_CAMERA_CONFIG_GET))
        return 0u;
    isp_put32(buf + 0x08u, chan);
    isp_put32(buf + 0x0cu, preset);
    return NTASI_ISP_CMD_SIZE_CAMERA_CONFIG_H17;
}

bool ntasi_isp_cmd_ch_camera_config_decode_h17(
    const uint8_t *buf, size_t len, uint32_t expected_chan,
    uint32_t expected_preset, struct ntasi_isp_camera_config_result *out)
{
    uint64_t opcode;
    uint32_t chan;

    if (buf == NULL || out == NULL || len < NTASI_ISP_CMD_SIZE_CAMERA_CONFIG_H17)
        return false;

    opcode = (uint64_t)isp_get32(buf + 0x00u) |
             ((uint64_t)isp_get32(buf + 0x04u) << 32);
    chan   = isp_get32(buf + 0x08u);

    if (opcode != ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_CAMERA_CONFIG_GET) ||
        chan != expected_chan)
        return false;

    if (!ntasi_isp_cmd_camera_config_decode(buf, NTASI_ISP_CMD_SIZE_CH_CAMERA_CONFIG, out))
        return false;
    if (out->preset != expected_preset)
        return false;
    if (out->out_width == 0u || out->out_height == 0u ||
        out->out_width > 16384u || out->out_height > 16384u ||
        (out->out_width & 1u) != 0u || (out->out_height & 1u) != 0u)
        return false;
    return true;
}

bool ntasi_isp_mlvnr_scale_crop(uint32_t base_w, uint32_t base_h,
                                uint32_t mlvnr_w, uint32_t mlvnr_h,
                                uint32_t crop_x, uint32_t crop_y,
                                uint32_t crop_w, uint32_t crop_h,
                                uint32_t *out_x, uint32_t *out_y,
                                uint32_t *out_w, uint32_t *out_h)
{
    uint32_t sx, sy, sw, sh;

    if (base_w == 0u || base_h == 0u || mlvnr_w == 0u || mlvnr_h == 0u ||
        !out_x || !out_y || !out_w || !out_h)
        return false;

    sx = (uint32_t)(((uint64_t)crop_x * mlvnr_w) / base_w) & ~1u;
    sy = (uint32_t)(((uint64_t)crop_y * mlvnr_h) / base_h) & ~1u;
    sw = (uint32_t)(((uint64_t)crop_w * mlvnr_w) / base_w) & ~1u;
    sh = (uint32_t)(((uint64_t)crop_h * mlvnr_h) / base_h) & ~1u;

    if (sw == 0u || sh == 0u || sx + sw > mlvnr_w || sy + sh > mlvnr_h)
        return false;

    *out_x = sx;
    *out_y = sy;
    *out_w = sw;
    *out_h = sh;
    return true;
}

/*
 * The J813/J815 ultra-wide lens draws an image circle smaller than the sensor,
 * dark outside it. Scale each crop about its centre, keeping aspect ratio,
 * until its corners fit inside a circle of radius circle_permille/1000 of the
 * input width about the input centre (matching Linux apple,lens-circle).
 */
static bool isp_crop_in_circle(int64_t ox, int64_t oy, uint64_t w, uint64_t h, int64_t r)
{
    int64_t dx = (ox < 0 ? -ox : ox) + (int64_t)(w / 2u);
    int64_t dy = (oy < 0 ? -oy : oy) + (int64_t)(h / 2u);

    return dx * dx + dy * dy <= r * r;
}

bool ntasi_isp_crop_fit_circle(uint32_t in_w, uint32_t in_h, uint32_t circle_permille,
                               uint32_t *crop_x, uint32_t *crop_y,
                               uint32_t *crop_w, uint32_t *crop_h)
{
    uint32_t w, h, lo = 0u, hi = 1024u, nw, nh;
    int64_t r, ox, oy;

    if (!crop_x || !crop_y || !crop_w || !crop_h || circle_permille == 0u ||
        in_w == 0u || in_h == 0u || in_w > 16384u || in_h > 16384u)
        return false;
    w = *crop_w;
    h = *crop_h;
    if (w == 0u || h == 0u || *crop_x > in_w || *crop_y > in_h ||
        w > in_w - *crop_x || h > in_h - *crop_y)
        return false;

    r = (int64_t)circle_permille * (int64_t)in_w / 1000;
    ox = 2 * (int64_t)*crop_x + (int64_t)w - (int64_t)in_w;
    oy = 2 * (int64_t)*crop_y + (int64_t)h - (int64_t)in_h;
    if (isp_crop_in_circle(ox, oy, 2ull * w, 2ull * h, 2 * r))
        return false;
    while (hi - lo > 1u) {
        uint32_t s = (lo + hi) / 2u;
        if (isp_crop_in_circle(ox, oy, 2ull * w * s / 1024u, 2ull * h * s / 1024u, 2 * r))
            lo = s;
        else
            hi = s;
    }
    nw = (uint32_t)((uint64_t)w * lo / 1024u) & ~1u;
    nh = (uint32_t)((uint64_t)h * lo / 1024u) & ~1u;
    if (nw < 64u || nh < 64u)
        return false;
    *crop_x = (*crop_x + (w - nw) / 2u) & ~1u;
    *crop_y = (*crop_y + (h - nh) / 2u) & ~1u;
    *crop_w = nw;
    *crop_h = nh;
    return true;
}

size_t ntasi_isp_cmd_apple_ch_mlvnr_mode_config_set(uint8_t *buf, size_t len,
                                                    uint32_t chan, uint32_t mode,
                                                    uint32_t enter_gain,
                                                    uint32_t exit_gain,
                                                    uint32_t fps,
                                                    uint32_t ramp_frames)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_MLVNR_MODE_CONFIG_SET,
                       NTASI_ISP_CMD_APPLE_CH_MLVNR_MODE_CONFIG_SET))
        return 0u;
    isp_put32(buf + 0x08u, chan);
    isp_put32(buf + 0x0cu, mode);
    isp_put32(buf + 0x10u, enter_gain);
    isp_put32(buf + 0x14u, exit_gain);
    isp_put32(buf + 0x18u, fps);
    isp_put32(buf + 0x1cu, fps);
    isp_put32(buf + 0x20u, ramp_frames);
    return NTASI_ISP_CMD_SIZE_MLVNR_MODE_CONFIG_SET;
}

size_t ntasi_isp_cmd_ch_sharpness_set(uint8_t *buf, size_t len, uint32_t chan,
                                      uint32_t strength)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_SHARPNESS_SET,
                       NTASI_ISP_CMD_CH_SHARPNESS_SET))
        return 0u;
    isp_put32(buf + 0x08u, chan);
    isp_put32(buf + 0x0cu, 0u);
    isp_put32(buf + 0x10u, strength);
    return NTASI_ISP_CMD_SIZE_SHARPNESS_SET;
}

size_t ntasi_isp_cmd_apple_ch_temporal_filter_start(uint8_t *buf, size_t len,
                                                    uint32_t chan, uint32_t arg)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_TEMPORAL_FILTER_START,
                       NTASI_ISP_CMD_APPLE_CH_TEMPORAL_FILTER_START))
        return 0u;

    isp_put32(buf + 0x08u, chan);
    isp_put32(buf + 0x0cu, 1u);
    /*
     * `arg` is apple,temporal-filter from the DT, which is 0 on J414s.  Starting
     * the filter with 0 is what the reference does; the noise it would have
     * removed is the documented cost of config 0.
     */
    isp_put32(buf + 0x10u, arg);
    return NTASI_ISP_CMD_SIZE_TEMPORAL_FILTER_START;
}

size_t ntasi_isp_cmd_apple_ch_motion_history_start(uint8_t *buf, size_t len,
                                                   uint32_t chan)
{
    return isp_cmd_chan_only(buf, len, NTASI_ISP_CMD_SIZE_MOTION_HISTORY_START,
                             NTASI_ISP_CMD_APPLE_CH_MOTION_HISTORY_START, chan);
}

size_t ntasi_isp_cmd_apple_ch_temporal_filter_enable(uint8_t *buf, size_t len,
                                                     uint32_t chan)
{
    return isp_cmd_chan_only(buf, len, NTASI_ISP_CMD_SIZE_TEMPORAL_FILTER_ENABLE,
                             NTASI_ISP_CMD_APPLE_CH_TEMPORAL_FILTER_ENABLE, chan);
}

/* -- read-back commands --------------------------------------------------- */

size_t ntasi_isp_cmd_config_get(uint8_t *buf, size_t len)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_CONFIG_GET,
                       NTASI_ISP_CMD_CONFIG_GET))
        return 0u;
    return NTASI_ISP_CMD_SIZE_CONFIG_GET;
}

size_t ntasi_isp_cmd_ch_info_get(uint8_t *buf, size_t len, uint32_t chan)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_CH_INFO,
                       NTASI_ISP_CMD_CH_INFO_GET))
        return 0u;
    isp_put32(buf + NTASI_ISP_CH_INFO_CHAN_OFFSET, chan);
    return NTASI_ISP_CMD_SIZE_CH_INFO;
}

size_t ntasi_isp_cmd_ch_camera_config_get(uint8_t *buf, size_t len, uint32_t chan,
                                          uint32_t preset)
{
    if (!isp_cmd_begin(buf, len, NTASI_ISP_CMD_SIZE_CH_CAMERA_CONFIG,
                       NTASI_ISP_CMD_CH_CAMERA_CONFIG_GET))
        return 0u;
    isp_put32(buf + NTASI_ISP_CAMERA_CONFIG_CHAN_OFFSET, chan);
    isp_put32(buf + NTASI_ISP_CAMERA_CONFIG_PRESET_OFFSET, preset);
    return NTASI_ISP_CMD_SIZE_CH_CAMERA_CONFIG;
}

bool ntasi_isp_cmd_config_get_decode(const uint8_t *buf, size_t len,
                                     struct ntasi_isp_config_get_result *out)
{
    if (buf == NULL || out == NULL || len < NTASI_ISP_CMD_SIZE_CONFIG_GET)
        return false;

    out->timestamp_freq = isp_get32(buf + 0x08u);
    out->num_channels = isp_get32(buf + 0x0cu);
    return true;
}

bool ntasi_isp_cmd_ch_info_decode(const uint8_t *buf, size_t len,
                                  struct ntasi_isp_ch_info_result *out)
{
    uint32_t i;

    if (buf == NULL || out == NULL || len < NTASI_ISP_CMD_SIZE_CH_INFO)
        return false;

    out->chan = isp_get32(buf + NTASI_ISP_CH_INFO_CHAN_OFFSET);
    out->version = isp_get32(buf + NTASI_ISP_CH_INFO_VERSION_OFFSET);
    out->num_presets = isp_get32(buf + NTASI_ISP_CH_INFO_NUM_PRESETS_OFFSET);
    out->timestamp_freq = isp_get32(buf + NTASI_ISP_CH_INFO_TIMESTAMP_FREQ_OFFSET);

    /*
     * module_sn is a fixed 20-byte field with no termination guarantee.  Copy
     * and terminate; do not hand the raw field to anything that expects a
     * C string.
     */
    for (i = 0; i < NTASI_ISP_CH_INFO_MODULE_SN_SIZE; i++) {
        char c = (char)buf[NTASI_ISP_CH_INFO_MODULE_SN_OFFSET + i];

        if (c == '\0')
            break;
        out->module_sn[i] = c;
    }
    for (; i < NTASI_ISP_CH_INFO_MODULE_SN_SIZE + 1u; i++)
        out->module_sn[i] = '\0';

    return true;
}

bool ntasi_isp_sensor_version_is_supported(uint32_t version)
{
    /* isp-cam.c:220-227 accepts only these three. */
    return version == 0x248u || version == NTASI_ISP_SENSOR_VERSION_IMX558 ||
           version == 0x364u;
}

bool ntasi_isp_cmd_camera_config_decode(const uint8_t *buf, size_t len,
                                        struct ntasi_isp_camera_config_result *out)
{
    if (buf == NULL || out == NULL || len < NTASI_ISP_CMD_SIZE_CH_CAMERA_CONFIG)
        return false;

    out->chan = isp_get32(buf + NTASI_ISP_CAMERA_CONFIG_CHAN_OFFSET);
    out->preset = isp_get32(buf + NTASI_ISP_CAMERA_CONFIG_PRESET_OFFSET);
    out->in_width = isp_get16(buf + NTASI_ISP_CAMERA_CONFIG_IN_WIDTH_OFFSET);
    out->in_height = isp_get16(buf + NTASI_ISP_CAMERA_CONFIG_IN_HEIGHT_OFFSET);
    out->out_width = isp_get16(buf + NTASI_ISP_CAMERA_CONFIG_OUT_WIDTH_OFFSET);
    out->out_height = isp_get16(buf + NTASI_ISP_CAMERA_CONFIG_OUT_HEIGHT_OFFSET);
    out->sensor_clk = isp_get32(buf + NTASI_ISP_CAMERA_CONFIG_SENSOR_CLK_OFFSET);
    out->timestamp_freq = isp_get32(buf + NTASI_ISP_CAMERA_CONFIG_TIMESTAMP_OFFSET);
    out->in_width2 = isp_get32(buf + NTASI_ISP_CAMERA_CONFIG_IN_WIDTH2_OFFSET);
    out->in_height2 = isp_get32(buf + NTASI_ISP_CAMERA_CONFIG_IN_HEIGHT2_OFFSET);
    out->out_width2 = isp_get32(buf + NTASI_ISP_CAMERA_CONFIG_OUT_WIDTH2_OFFSET);
    out->out_height2 = isp_get32(buf + NTASI_ISP_CAMERA_CONFIG_OUT_HEIGHT2_OFFSET);
    return true;
}

void ntasi_isp_cisp_request(struct ntasi_isp_message *req, uint64_t cmd_iova,
                            uint32_t insize, uint32_t outsize)
{
    uint32_t i;

    if (req == NULL)
        return;

    for (i = 0; i < NTASI_ISP_IPC_MESSAGE_ARGS; i++)
        req->arg[i] = 0u;

    req->arg[0] = cmd_iova;
    req->arg[1] = insize;
    req->arg[2] = outsize;
}
