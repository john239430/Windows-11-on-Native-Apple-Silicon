/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ISP_CMD_CORE_H
#define NTASI_APPLE_ISP_CMD_CORE_H

/*
 * CISP command encode/decode for the Apple ISP.
 *
 * Reimplemented from the GPL-2.0 Linux driver drivers/media/platform/apple/isp/
 * at Asahi linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd (isp-cmd.h and
 * isp-cmd.c).  Command ids, argument-block layouts and the opcode encoding are
 * hardware/firmware facts; the encoders below are this project's own.  See
 * LICENSES.md.
 *
 * ==========================================================================
 * HOW A COMMAND TRAVELS
 * ==========================================================================
 * There is no per-command message.  Every command is a byte block written into
 * a single shared "command" area inside the IPC surface, and then announced on
 * the IO channel with three arguments:
 *
 *   arg0 = cmd_iova      (the fixed address of the command area)
 *   arg1 = insize        (bytes the host wrote)
 *   arg2 = outsize       (bytes the host will read back; 0 for write-only)
 *
 * The firmware overwrites the same block in place for a read, so a GET command
 * sends its own zeroed structure and reads it back.  That is why the encoders
 * here take a caller buffer and return a length rather than allocating: the
 * caller owns one command area for the lifetime of the boot.
 *
 * The opcode itself lives in the first 8 bytes, shifted left by 32
 * (isp-cmd.c:9-11).  The low 32 bits of that u64 are always zero; they are not
 * a second field.
 *
 * ==========================================================================
 * THE CONFIG-INDEX PIN LIVES HERE TOO
 * ==========================================================================
 * ntasi_isp_cmd_ch_camera_config_select() REFUSES to encode any preset other
 * than 0.  That is deliberate duplication of AppleIspCore's
 * ntasi_isp_config_index_is_permitted(): the rule is that the firmware crashes
 * mid-stream with no host diagnostic if a config needing the Neural Engine is
 * selected, and a rule with that failure mode gets checked at every layer that
 * could violate it, not just the one that is supposed to.
 *
 * No MMIO, no WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleIspCore.h"
#include "AppleIspIpcCore.h"

/* -- opcode encoding (isp-cmd.c:9-11) ----------------------------------- */

#define NTASI_ISP_CISP_OPCODE_SHIFT 32u

uint64_t ntasi_isp_cisp_opcode(uint32_t command);
uint32_t ntasi_isp_cisp_opcode_get(uint64_t encoded);

/* -- command ids beyond the handful already in AppleIspCore.h ------------ */

#define NTASI_ISP_CMD_STOP                         0x0001u
#define NTASI_ISP_CMD_CONFIG_GET                   0x0003u
#define NTASI_ISP_CMD_PRINT_ENABLE                 0x0004u
#define NTASI_ISP_CMD_POWER_DOWN                   0x0010u
#define NTASI_ISP_CMD_SET_ISP_PMU_BASE             0x0011u
#define NTASI_ISP_CMD_PMP_CTRL_SET                 0x001cu
#define NTASI_ISP_CMD_TRACE_ENABLE                 0x001du
#define NTASI_ISP_CMD_SUSPEND                      0x0021u
#define NTASI_ISP_CMD_CH_STOP                      0x0101u
#define NTASI_ISP_CMD_CH_CAMERA_CONFIG_GET         0x0106u
#define NTASI_ISP_CMD_CH_BUFFER_RECYCLE_MODE_SET   0x010eu
#define NTASI_ISP_CMD_CH_BUFFER_RECYCLE_START      0x010fu
#define NTASI_ISP_CMD_CH_SIF_PIXEL_FORMAT_SET      0x0115u
#define NTASI_ISP_CMD_CH_BUFFER_POOL_CONFIG_SET    0x0117u
#define NTASI_ISP_CMD_CH_SBS_ENABLE                0x013bu
#define NTASI_ISP_CMD_CH_AE_STABILITY_SET          0x021au
#define NTASI_ISP_CMD_CH_AE_FRAME_RATE_MAX_SET     0x0208u
#define NTASI_ISP_CMD_CH_AE_FRAME_RATE_MIN_SET     0x020au
#define NTASI_ISP_CMD_CH_AE_STABILITY_TO_STABLE_SET 0x0229u
#define NTASI_ISP_CMD_CH_LPDP_HS_RECEIVER_TUNING_SET 0x051bu
#define NTASI_ISP_CMD_CH_CROP_SET                  0x0801u
#define NTASI_ISP_CMD_CH_CROP_SCL1_SET             0x080cu
#define NTASI_ISP_CMD_CH_CNR_START                 0x0a2fu
#define NTASI_ISP_CMD_CH_MBNR_ENABLE               0x0a3au
#define NTASI_ISP_CMD_CH_OUTPUT_CONFIG_SET         0x0b01u
#define NTASI_ISP_CMD_CH_OUTPUT_CONFIG_SCL1_SET    0x0b09u
#define NTASI_ISP_CMD_CH_PREVIEW_STREAM_SET        0x0b0du
#define NTASI_ISP_CMD_IPC_ENDPOINT_SET2            0x300cu
#define NTASI_ISP_CMD_IPC_ENDPOINT_UNSET2          0x300du
#define NTASI_ISP_CMD_SET_DSID_CLR_REG_BASE        0x3205u
#define NTASI_ISP_CMD_APPLE_CH_AE_METERING_MODE_SET 0x8206u
#define NTASI_ISP_CMD_APPLE_CH_AE_FD_SCENE_METERING_CONFIG_SET 0x820eu
#define NTASI_ISP_CMD_APPLE_CH_TEMPORAL_FILTER_START  0xc100u
#define NTASI_ISP_CMD_APPLE_CH_MOTION_HISTORY_START   0xc102u
#define NTASI_ISP_CMD_APPLE_CH_TEMPORAL_FILTER_ENABLE 0xc113u

/* -- argument-block sizes (isp-cmd.h static_asserts) --------------------- */

#define NTASI_ISP_CMD_SIZE_START                   0x0cu
#define NTASI_ISP_CMD_SIZE_STOP                    0x0cu
#define NTASI_ISP_CMD_SIZE_SUSPEND                 0x08u
#define NTASI_ISP_CMD_SIZE_POWER_DOWN              0x08u
#define NTASI_ISP_CMD_SIZE_PRINT_ENABLE            0x0cu
#define NTASI_ISP_CMD_SIZE_CONFIG_GET              0x1cu
#define NTASI_ISP_CMD_SIZE_SET_ISP_PMU_BASE        0x10u
#define NTASI_ISP_CMD_SIZE_SET_DSID_CLR_REG_BASE   0x14u
#define NTASI_ISP_CMD_SIZE_PMP_CTRL_SET            0x30u
#define NTASI_ISP_CMD_SIZE_FLICKER_SENSOR_SET      0x0cu
#define NTASI_ISP_CMD_SIZE_CH_START                0x0cu
#define NTASI_ISP_CMD_SIZE_CH_STOP                 0x0cu
#define NTASI_ISP_CMD_SIZE_CH_INFO                 0x118u
#define NTASI_ISP_CMD_SIZE_CH_CAMERA_CONFIG        0xdcu
#define NTASI_ISP_CMD_SIZE_CH_CAMERA_CONFIG_SELECT 0x10u
#define NTASI_ISP_CMD_SIZE_CH_SET_FILE_LOAD        0x14u
#define NTASI_ISP_CMD_SIZE_CH_SET_FILE_LOAD64      0x18u
#define NTASI_ISP_CMD_SIZE_CH_BUFFER_RETURN        0x0cu
#define NTASI_ISP_CMD_SIZE_CH_SBS_ENABLE           0x10u
#define NTASI_ISP_CMD_SIZE_CH_CROP_SET             0x1cu
#define NTASI_ISP_CMD_SIZE_CH_OUTPUT_CONFIG_SET    0x38u
#define NTASI_ISP_CMD_SIZE_CH_PREVIEW_STREAM_SET   0x10u
#define NTASI_ISP_CMD_SIZE_CH_CNR_START            0x0cu
#define NTASI_ISP_CMD_SIZE_CH_MBNR_ENABLE          0x18u
#define NTASI_ISP_CMD_SIZE_CH_SIF_PIXEL_FORMAT_SET 0x14u
#define NTASI_ISP_CMD_SIZE_CH_LPDP_TUNING_SET      0x14u
#define NTASI_ISP_CMD_SIZE_CH_BUFFER_RECYCLE_MODE_SET 0x10u
#define NTASI_ISP_CMD_SIZE_CH_BUFFER_RECYCLE_START 0x0cu
#define NTASI_ISP_CMD_SIZE_CH_BUFFER_POOL_CONFIG_SET 0x9cu
#define NTASI_ISP_CMD_SIZE_CH_AE_STABILITY_SET     0x10u
#define NTASI_ISP_CMD_SIZE_CH_AE_FRAME_RATE_SET    0x10u
#define NTASI_ISP_CMD_SIZE_AE_METERING_MODE_SET    0x10u
#define NTASI_ISP_CMD_SIZE_AE_FD_SCENE_METERING    0x24u
#define NTASI_ISP_CMD_SIZE_TEMPORAL_FILTER_START   0x14u
#define NTASI_ISP_CMD_SIZE_MOTION_HISTORY_START    0x0cu
#define NTASI_ISP_CMD_SIZE_TEMPORAL_FILTER_ENABLE  0x0cu

/* The largest block any encoder here produces; sizes a caller's command area. */
#define NTASI_ISP_CMD_MAX_SIZE NTASI_ISP_CMD_SIZE_CH_INFO

/* -- constants used inside argument blocks ------------------------------- */

#define NTASI_ISP_COLORSPACE_REC709            0x1u
#define NTASI_ISP_OUTPUT_FORMAT_YUV_2PLANE     0x0u
#define NTASI_ISP_OUTPUT_FORMAT_YUV_1PLANE     0x1u
#define NTASI_ISP_OUTPUT_FORMAT_RGB            0x2u
#define NTASI_ISP_BUFFER_RECYCLE_MODE_EMPTY_ONLY 0x1u
#define NTASI_ISP_MBNR_MODE_DISABLE 0u
#define NTASI_ISP_MBNR_MODE_ENABLE  1u
#define NTASI_ISP_MBNR_MODE_BYPASS  2u
/* isp_cmd_ch_sif_pixel_format_set() hard-codes format 3, type 1. */
#define NTASI_ISP_SIF_PIXEL_FORMAT 3u
#define NTASI_ISP_SIF_PIXEL_TYPE   1u
/* isp_ch_configure_capture() constants. */
#define NTASI_ISP_AE_METERING_MODE   3u
#define NTASI_ISP_AE_STABILITY       32u
#define NTASI_ISP_AE_STABILITY_TO_STABLE 20u
#define NTASI_ISP_OUTPUT_STRIDE_SLOTS 3u

/* -- write-only encoders ------------------------------------------------- *
 *
 * Every encoder zeroes the whole block first, writes the opcode and its
 * arguments, and returns the block length.  A return of 0 means the caller's
 * buffer was too small or an argument was rejected; nothing is written in that
 * case, so a caller that ignores the return value sends a zero block rather
 * than a partially-formed command.
 */

size_t ntasi_isp_cmd_start(uint8_t *buf, size_t len, uint32_t mode);
size_t ntasi_isp_cmd_stop(uint8_t *buf, size_t len, uint32_t mode);
size_t ntasi_isp_cmd_suspend(uint8_t *buf, size_t len);
size_t ntasi_isp_cmd_power_down(uint8_t *buf, size_t len);
size_t ntasi_isp_cmd_print_enable(uint8_t *buf, size_t len, uint32_t enable);
size_t ntasi_isp_cmd_trace_enable(uint8_t *buf, size_t len, uint32_t enable);
size_t ntasi_isp_cmd_set_isp_pmu_base(uint8_t *buf, size_t len, uint64_t pmu_base);
size_t ntasi_isp_cmd_set_dsid_clr_req_base(uint8_t *buf, size_t len, uint64_t base,
                                           uint32_t range);
size_t ntasi_isp_cmd_pmp_ctrl_set(uint8_t *buf, size_t len, uint64_t clock_scratch,
                                  uint64_t clock_base, uint8_t clock_bit,
                                  uint8_t clock_size, uint64_t bandwidth_scratch,
                                  uint64_t bandwidth_base, uint8_t bandwidth_bit,
                                  uint8_t bandwidth_size);
size_t ntasi_isp_cmd_flicker_sensor_set(uint8_t *buf, size_t len, uint32_t mode);

size_t ntasi_isp_cmd_ch_start(uint8_t *buf, size_t len, uint32_t chan);
size_t ntasi_isp_cmd_ch_stop(uint8_t *buf, size_t len, uint32_t chan);
size_t ntasi_isp_cmd_ch_buffer_return(uint8_t *buf, size_t len, uint32_t chan);

/*
 * REJECTS preset != 0 and returns 0.  See the header comment.  There is no
 * override parameter on purpose.
 */
size_t ntasi_isp_cmd_ch_camera_config_select(uint8_t *buf, size_t len,
                                             uint32_t chan, uint32_t preset);

/*
 * The 13.5 firmware widened `addr` from u32 to u64 and the block from 0x14 to
 * 0x18 bytes (isp-cmd.c:262-282).  A shipping M2 Pro pairs as 13.5, so the
 * 64-bit form is the live one -- but sending the wrong width silently makes the
 * firmware read a garbage address, so the version is a required argument
 * rather than a compile-time assumption.  UNKNOWN is refused.
 */
size_t ntasi_isp_cmd_ch_set_file_load(uint8_t *buf, size_t len,
                                      enum ntasi_isp_firmware_version version,
                                      uint32_t chan, uint64_t addr, uint32_t size);

size_t ntasi_isp_cmd_ch_sbs_enable(uint8_t *buf, size_t len, uint32_t chan,
                                   uint32_t enable);
/* scl1 selects CISP_CMD_CH_CROP_SCL1_SET; true on T6020. */
size_t ntasi_isp_cmd_ch_crop_set(uint8_t *buf, size_t len, bool scl1, uint32_t chan,
                                 uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2);
size_t ntasi_isp_cmd_ch_output_config_set(uint8_t *buf, size_t len, bool scl1,
                                          uint32_t chan, uint32_t width,
                                          uint32_t height,
                                          const uint32_t strides[3],
                                          uint32_t colorspace, uint32_t format);
size_t ntasi_isp_cmd_ch_preview_stream_set(uint8_t *buf, size_t len, uint32_t chan,
                                           uint32_t stream);
size_t ntasi_isp_cmd_ch_cnr_start(uint8_t *buf, size_t len, uint32_t chan);
size_t ntasi_isp_cmd_ch_mbnr_enable(uint8_t *buf, size_t len, uint32_t chan,
                                    uint32_t use_case, uint32_t mode,
                                    uint32_t enable_chroma);
size_t ntasi_isp_cmd_ch_sif_pixel_format_set(uint8_t *buf, size_t len, uint32_t chan);
size_t ntasi_isp_cmd_ch_lpdp_hs_receiver_tuning_set(uint8_t *buf, size_t len,
                                                    uint32_t chan, uint32_t unk1,
                                                    uint32_t unk2);
size_t ntasi_isp_cmd_ch_buffer_recycle_mode_set(uint8_t *buf, size_t len,
                                                uint32_t chan, uint32_t mode);
size_t ntasi_isp_cmd_ch_buffer_recycle_start(uint8_t *buf, size_t len, uint32_t chan);
size_t ntasi_isp_cmd_ch_buffer_pool_config_set(uint8_t *buf, size_t len,
                                               uint32_t chan, uint16_t type,
                                               uint16_t count, uint32_t meta_size);
size_t ntasi_isp_cmd_ch_ae_stability_set(uint8_t *buf, size_t len, uint32_t chan,
                                         uint32_t stability);
size_t ntasi_isp_cmd_ch_ae_stability_to_stable_set(uint8_t *buf, size_t len,
                                                   uint32_t chan, uint32_t stability);
size_t ntasi_isp_cmd_ch_ae_frame_rate_max_set(uint8_t *buf, size_t len, uint32_t chan,
                                              uint32_t framerate);
size_t ntasi_isp_cmd_ch_ae_frame_rate_min_set(uint8_t *buf, size_t len, uint32_t chan,
                                              uint32_t framerate);
size_t ntasi_isp_cmd_apple_ch_ae_metering_mode_set(uint8_t *buf, size_t len,
                                                   uint32_t chan, uint32_t mode);
size_t ntasi_isp_cmd_apple_ch_ae_fd_scene_metering_config_set(uint8_t *buf,
                                                              size_t len,
                                                              uint32_t chan);
size_t ntasi_isp_cmd_apple_ch_temporal_filter_start(uint8_t *buf, size_t len,
                                                    uint32_t chan, uint32_t arg);
size_t ntasi_isp_cmd_apple_ch_motion_history_start(uint8_t *buf, size_t len,
                                                   uint32_t chan);
size_t ntasi_isp_cmd_apple_ch_temporal_filter_enable(uint8_t *buf, size_t len,
                                                     uint32_t chan);
#define NTASI_ISP_CMD_CH_SHARPNESS_SET             0x0a09u
#define NTASI_ISP_CMD_APPLE_CH_MLVNR_MODE_CONFIG_SET 0xc11fu

#define NTASI_ISP_CMD_SIZE_IPC_ENDPOINT_SET2       0x30u
#define NTASI_ISP_CMD_SIZE_MLVNR_MODE_CONFIG_SET   0x24u
#define NTASI_ISP_CMD_SIZE_SHARPNESS_SET           0x14u
#define NTASI_ISP_CMD_SIZE_CAMERA_CONFIG_H17       0x120u

#define NTASI_ISP_MLVNR_SHARPNESS                  0xc0u
#define NTASI_ISP_DEFAULT_SHARPNESS                0x80u

size_t ntasi_isp_cmd_ipc_endpoint_set2(uint8_t *buf, size_t len, bool set,
                                       uint64_t read_ring, uint64_t write_ring,
                                       uint32_t ring_size, uint64_t doorbell,
                                       uint32_t doorbell_value);

size_t ntasi_isp_cmd_ch_camera_config_get_h17(uint8_t *buf, size_t len,
                                              uint32_t chan, uint32_t preset);

struct ntasi_isp_camera_config_result;

bool ntasi_isp_cmd_ch_camera_config_decode_h17(
    const uint8_t *buf, size_t len, uint32_t expected_chan,
    uint32_t expected_preset, struct ntasi_isp_camera_config_result *out);

bool ntasi_isp_mlvnr_scale_crop(uint32_t base_w, uint32_t base_h,
                                uint32_t mlvnr_w, uint32_t mlvnr_h,
                                uint32_t crop_x, uint32_t crop_y,
                                uint32_t crop_w, uint32_t crop_h,
                                uint32_t *out_x, uint32_t *out_y,
                                uint32_t *out_w, uint32_t *out_h);

bool ntasi_isp_crop_fit_circle(uint32_t in_w, uint32_t in_h, uint32_t circle_permille,
                               uint32_t *crop_x, uint32_t *crop_y,
                               uint32_t *crop_w, uint32_t *crop_h);

size_t ntasi_isp_cmd_apple_ch_mlvnr_mode_config_set(uint8_t *buf, size_t len,
                                                    uint32_t chan, uint32_t mode,
                                                    uint32_t enter_gain,
                                                    uint32_t exit_gain,
                                                    uint32_t fps,
                                                    uint32_t ramp_frames);
size_t ntasi_isp_cmd_ch_sharpness_set(uint8_t *buf, size_t len, uint32_t chan,
                                      uint32_t strength);

/* -- read-back encoders and their decoders ------------------------------- */

size_t ntasi_isp_cmd_config_get(uint8_t *buf, size_t len);
size_t ntasi_isp_cmd_ch_info_get(uint8_t *buf, size_t len, uint32_t chan);
size_t ntasi_isp_cmd_ch_camera_config_get(uint8_t *buf, size_t len, uint32_t chan,
                                          uint32_t preset);

struct ntasi_isp_config_get_result {
    uint32_t timestamp_freq;
    uint32_t num_channels;
};
bool ntasi_isp_cmd_config_get_decode(const uint8_t *buf, size_t len,
                                     struct ntasi_isp_config_get_result *out);

/*
 * VERIFIED offsets inside cmd_ch_info (0x118 bytes).  Note that the reference
 * struct's own field NAMES disagree with its offsets from `pad_9c` onward --
 * `module_sn` is declared after a u16 `pad_9c`, so it starts at 0x9e, and the
 * next field is called `pad_b0` while actually sitting at 0xb2.  Offsets were
 * recomputed from the packed layout; the names were not trusted.
 */
#define NTASI_ISP_CH_INFO_CHAN_OFFSET           0x08u
#define NTASI_ISP_CH_INFO_VERSION_OFFSET        0x20u
#define NTASI_ISP_CH_INFO_NUM_PRESETS_OFFSET    0x60u
#define NTASI_ISP_CH_INFO_TIMESTAMP_FREQ_OFFSET 0x98u
#define NTASI_ISP_CH_INFO_MODULE_SN_OFFSET      0x9eu
#define NTASI_ISP_CH_INFO_MODULE_SN_SIZE        20u

/* isp-drv.h:150 -- the sensor version this machine must report. */
#define NTASI_ISP_SENSOR_VERSION_IMX558 0x558u

struct ntasi_isp_ch_info_result {
    uint32_t chan;
    uint32_t version;
    uint32_t num_presets;
    uint32_t timestamp_freq;
    char     module_sn[NTASI_ISP_CH_INFO_MODULE_SN_SIZE + 1u];
};
bool ntasi_isp_cmd_ch_info_decode(const uint8_t *buf, size_t len,
                                  struct ntasi_isp_ch_info_result *out);

/*
 * True only for the three sensors the reference driver accepts (isp-cam.c:220-227:
 * IMX248, IMX558, IMX364).  J414s is IMX558; anything else on this machine
 * means the ADT or the firmware is not what we think it is, and streaming into
 * that is not a good idea.
 */
bool ntasi_isp_sensor_version_is_supported(uint32_t version);

/* VERIFIED offsets inside cmd_ch_camera_config (0xdc bytes).  The reference's
 * `unk_28`/`unk_2c` names are 0x10 off from where those fields actually sit. */
#define NTASI_ISP_CAMERA_CONFIG_CHAN_OFFSET       0x08u
#define NTASI_ISP_CAMERA_CONFIG_PRESET_OFFSET     0x0cu
#define NTASI_ISP_CAMERA_CONFIG_IN_WIDTH_OFFSET   0x10u
#define NTASI_ISP_CAMERA_CONFIG_IN_HEIGHT_OFFSET  0x12u
#define NTASI_ISP_CAMERA_CONFIG_OUT_WIDTH_OFFSET  0x14u
#define NTASI_ISP_CAMERA_CONFIG_OUT_HEIGHT_OFFSET 0x16u
#define NTASI_ISP_CAMERA_CONFIG_SENSOR_CLK_OFFSET 0x60u
#define NTASI_ISP_CAMERA_CONFIG_TIMESTAMP_OFFSET  0x74u
#define NTASI_ISP_CAMERA_CONFIG_IN_WIDTH2_OFFSET  0xc0u
#define NTASI_ISP_CAMERA_CONFIG_IN_HEIGHT2_OFFSET 0xc4u
#define NTASI_ISP_CAMERA_CONFIG_OUT_WIDTH2_OFFSET 0xd4u
#define NTASI_ISP_CAMERA_CONFIG_OUT_HEIGHT2_OFFSET 0xd8u

struct ntasi_isp_camera_config_result {
    uint32_t chan;
    uint32_t preset;
    uint16_t in_width;
    uint16_t in_height;
    uint16_t out_width;
    uint16_t out_height;
    uint32_t sensor_clk;
    uint32_t timestamp_freq;
    uint32_t in_width2;
    uint32_t in_height2;
    uint32_t out_width2;
    uint32_t out_height2;
};
bool ntasi_isp_cmd_camera_config_decode(const uint8_t *buf, size_t len,
                                        struct ntasi_isp_camera_config_result *out);

/* -- IO-channel framing --------------------------------------------------- */

/*
 * Fill the three arguments of an IO-channel request.  Split out so the
 * insize/outsize convention is stated once and tested, rather than being
 * re-derived at each call site.
 */
void ntasi_isp_cisp_request(struct ntasi_isp_message *req, uint64_t cmd_iova,
                            uint32_t insize, uint32_t outsize);

/* Timeout the reference uses for a command round trip. */
#define NTASI_ISP_CISP_TIMEOUT_MS 3000u
/* And for a buffer submission (isp-v4l2.c:22). */
#define NTASI_ISP_BUFFER_TIMEOUT_MS 1500u

#endif /* NTASI_APPLE_ISP_CMD_CORE_H */
