/* SPDX-License-Identifier: MIT */
/*
 * m6in_regs.h: the carrier-emulated m6input MMIO page, contract v1.1
 * (docs/DEVICE.md). IPA 0xF50000000, 16 KiB, every access
 * trapped by the carrier. 32- and 64-bit aligned single-register accesses
 * only (ESR.ISV = 1): no LDP/STP, no writeback addressing.
 * Shared with the carrier as a contract.
 */
#ifndef M6IN_REGS_H
#define M6IN_REGS_H

#define M6IN_PAGE_IPA 0xF50000000ULL
#define M6IN_PAGE_SIZE 0x4000u
#define M6IN_GSIV 991u

#define M6IN_REG_ID 0x000u /* RO "M6IN" */
#define M6IN_REG_VERSION 0x004u /* RO major << 16 | minor */
#define M6IN_REG_FEATURES 0x008u /* RO */
#define M6IN_REG_CTRL 0x00Cu /* RW */
#define M6IN_REG_STATUS 0x010u /* RO */
#define M6IN_REG_IRQ_STATUS 0x014u /* RO bit 0 = line level */
#define M6IN_REG_SEQ 0x018u /* RO */
#define M6IN_REG_DROPPED 0x01Cu /* RO */
#define M6IN_REG_POP 0x020u /* WO write 1 */
#define M6IN_REG_REPORT_LEN 0x024u /* RO len[7:0] id[15:8] */
#define M6IN_REG_OUT_LEN 0x040u /* WO len[7:0] id[15:8] FEATURE[31] */
#define M6IN_REG_OUT_DATA 0x080u /* WO 64 bytes */
#define M6IN_REG_REPORT 0x100u /* RO 64 bytes */
#define M6IN_REG_STATS 0x180u /* RO 64 bytes */

/* Extended v1.1 PTP geometry, Force Touch haptics config, and telemetry (0x200..0x25F) */
#define M6IN_REG_TP_WIDTH_001MM 0x200u /* RO trackpad width in 0.01 mm */
#define M6IN_REG_TP_HEIGHT_001MM 0x204u /* RO trackpad height in 0.01 mm */
#define M6IN_REG_TP_RAW_MIN_X 0x208u /* RO raw sensor min X (int32) */
#define M6IN_REG_TP_RAW_MAX_X 0x20Cu /* RO raw sensor max X (int32) */
#define M6IN_REG_TP_RAW_MIN_Y 0x210u /* RO raw sensor min Y (int32) */
#define M6IN_REG_TP_RAW_MAX_Y 0x214u /* RO raw sensor max Y (int32) */
#define M6IN_REG_TP_CAPS_FLAGS 0x218u /* RO bit0=geom_dev bit1=act_ready bit2=host_haptic [15:8]=press [23:16]=rel */
#define M6IN_REG_CFG_FLAGS 0x220u /* RW bit0..6: Haptic, Silent, ForceClick, Tap, Palm, Surface, Button */
#define M6IN_REG_CFG_HAPTIC 0x224u /* RW [7:0]=Intensity [15:8]=ClickLevel [23:16]=FnMode [31:24]=PalmEdgePct */
#define M6IN_REG_CFG_DWT_MS 0x228u /* RW PalmTypingDelayMs */
#define M6IN_REG_CFG_COMMIT 0x22Cu /* WO bit0=apply bit1=preview_click */
#define M6IN_REG_HAPTIC_TEST 0x230u /* WO [7:0]=kind(1..3) [15:8]=intensity(0..100 or 0xFF) */
#define M6IN_REG_STAT_PALM_REJECTS 0x240u /* RO */
#define M6IN_REG_STAT_HAPTIC_CLICKS 0x244u /* RO */
#define M6IN_REG_STAT_DEEP_CLICKS 0x248u /* RO */
#define M6IN_REG_STAT_MANUAL_TRIGGERS 0x24Cu /* RO */

#define M6IN_ID_VALUE 0x4E49364Du /* "M6IN" little-endian */
#define M6IN_VERSION_MAJOR 1u

#define M6IN_FEAT_KBD (1u << 0)
#define M6IN_FEAT_ABS (1u << 1)
#define M6IN_FEAT_REL (1u << 2)
#define M6IN_FEAT_CONSUMER (1u << 3)
#define M6IN_FEAT_PTP (1u << 4)
#define M6IN_FEAT_HAPTICS (1u << 5)
#define M6IN_FEAT_SRC_HOST (1u << 16)
#define M6IN_FEAT_SRC_KBD (1u << 17)
#define M6IN_FEAT_SRC_TP (1u << 18)

#define M6IN_TPCAPS_GEOM_DEV (1u << 0)
#define M6IN_TPCAPS_ACT_READY (1u << 1)
#define M6IN_TPCAPS_HOST_HAPTIC (1u << 2)

#define M6IN_CFG_HAPTIC_ENABLED (1u << 0)
#define M6IN_CFG_SILENT_CLICK (1u << 1)
#define M6IN_CFG_FORCE_CLICK_ENABLED (1u << 2)
#define M6IN_CFG_TAP_TO_CLICK (1u << 3)
#define M6IN_CFG_PALM_REJECTION (1u << 4)
#define M6IN_CFG_SURFACE_SWITCH (1u << 5)
#define M6IN_CFG_BUTTON_SWITCH (1u << 6)

#define M6IN_CFG_COMMIT_APPLY (1u << 0)
#define M6IN_CFG_COMMIT_PREVIEW (1u << 1)

#define M6IN_CTRL_ENABLE (1u << 0)
#define M6IN_CTRL_IRQ_EN (1u << 1)
#define M6IN_CTRL_PTP_MODE (1u << 2)
#define M6IN_CTRL_RESET (1u << 31)

#define M6IN_STATUS_PENDING (1u << 0)
#define M6IN_STATUS_OVERFLOW (1u << 1)

#define M6IN_OUT_FEATURE (1u << 31)

#endif
