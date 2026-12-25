/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_T8110_HANDOFF_MMIO_CORE_H
#define NTASI_APPLE_DART_T8110_HANDOFF_MMIO_CORE_H

#include <stdint.h>

#define NTASI_DART_T8110_HANDOFF_PARAMS1_OFFSET 0x0000u
#define NTASI_DART_T8110_HANDOFF_PARAMS3_OFFSET 0x0008u
#define NTASI_DART_T8110_HANDOFF_PARAMS4_OFFSET 0x000cu
#define NTASI_DART_T8110_HANDOFF_PROTECT_OFFSET 0x0200u
#define NTASI_DART_T8110_HANDOFF_TLB_COMMAND_OFFSET 0x0080u
#define NTASI_DART_T8110_HANDOFF_TCR_BASE_OFFSET 0x1000u
#define NTASI_DART_T8110_HANDOFF_TTBR_BASE_OFFSET 0x1400u
#define NTASI_DART_T8110_HANDOFF_REGISTER_STRIDE 4u

#define NTASI_DART_T8110_HANDOFF_PARAMS1_PAGE_SHIFT_MASK 0x0f000000u
#define NTASI_DART_T8110_HANDOFF_PARAMS1_PAGE_SHIFT_SHIFT 24u
#define NTASI_DART_T8110_HANDOFF_PARAMS3_PA_WIDTH_MASK 0x3f000000u
#define NTASI_DART_T8110_HANDOFF_PARAMS3_PA_WIDTH_SHIFT 24u
#define NTASI_DART_T8110_HANDOFF_PARAMS4_SID_COUNT_MASK 0x000001ffu
#define NTASI_DART_T8110_HANDOFF_TCR_REMAP_MASK 0x00000f00u
#define NTASI_DART_T8110_HANDOFF_TCR_REMAP_ENABLE 0x00000080u
#define NTASI_DART_T8110_HANDOFF_TCR_FOUR_LEVELS 0x00000008u
#define NTASI_DART_T8110_HANDOFF_TCR_BYPASS_DAPF 0x00000004u
#define NTASI_DART_T8110_HANDOFF_TCR_BYPASS_DART 0x00000002u
#define NTASI_DART_T8110_HANDOFF_TCR_TRANSLATE_ENABLE 0x00000001u
#define NTASI_DART_T8110_HANDOFF_TCR_ADOPT_ALLOWED_MASK                 \
    (NTASI_DART_T8110_HANDOFF_TCR_REMAP_MASK |                         \
     NTASI_DART_T8110_HANDOFF_TCR_BYPASS_DAPF |                        \
     NTASI_DART_T8110_HANDOFF_TCR_TRANSLATE_ENABLE)
#define NTASI_DART_T8110_HANDOFF_TTBR_ADDRESS_MASK 0x3ffffffcu
#define NTASI_DART_T8110_HANDOFF_TTBR_VALID 0x00000001u
#define NTASI_DART_T8110_HANDOFF_TLB_BUSY 0x80000000u
#define NTASI_DART_T8110_HANDOFF_TLB_FLUSH_SID 0x00000100u
#define NTASI_DART_T8110_HANDOFF_PAGE_SHIFT 14u
#define NTASI_DART_T8110_HANDOFF_MAX_SID 255u
#define NTASI_DART_T8110_HANDOFF_MAX_POLLS 4096u

enum ntasi_dart_t8110_handoff_mmio_status {
    NTASI_DART_T8110_HANDOFF_MMIO_OK = 0,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_ARGUMENT = -80,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO = -81,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_PARAMS = -82,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_TCR = -83,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_TTBR = -84,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_RANGE = -85,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_BUSY = -86,
    NTASI_DART_T8110_HANDOFF_MMIO_ERR_TIMEOUT = -87,
};

struct ntasi_dart_t8110_handoff_mmio_io {
    void *context;
    int (*read32)(void *context, uint32_t offset, uint32_t *value);
    int (*write32)(void *context, uint32_t offset, uint32_t value);
    int (*barrier)(void *context);
};

struct ntasi_dart_t8110_handoff_snapshot {
    uint32_t params1;
    uint32_t params3;
    uint32_t params4;
    uint32_t protect;
    uint32_t tcr;
    uint32_t ttbr;
    uint32_t tlb_command;
    uint64_t root_physical;
    uint16_t sid_count;
    uint8_t sid;
    uint8_t pa_width;
    uint8_t valid;
};

/*
 * Read-only adoption gate for one inherited T8110 stream. It validates the
 * live hardware parameters, requires translation with DART bypass disabled,
 * and decodes its valid TTBR without writing TCR, TTBR, protect, or
 * stream-enable state. T8110 may retain an inert REMAP field while REMAP_EN
 * is clear, and DCP may bypass DAPF while still translating through DART;
 * both measured states are safe to adopt. Four-level and enabled-remap modes
 * remain rejected because this core intentionally walks the inherited
 * three-level address format only.
 */
int ntasi_dart_t8110_handoff_attach(
    struct ntasi_dart_t8110_handoff_snapshot *snapshot,
    const struct ntasi_dart_t8110_handoff_mmio_io *io, uint32_t sid);

/* Publish page-table writes, issue FLUSH_SID, and poll BUSY with a bound. */
int ntasi_dart_t8110_handoff_invalidate(
    const struct ntasi_dart_t8110_handoff_mmio_io *io, uint32_t sid,
    uint32_t poll_attempts, uint32_t *poll_reads);

/*
 * T8110 v2.2+ range form (Linux e50ba38 drivers/iommu/apple-dart.c,
 * apple_dart_t8110_hw_tlb_command_range :1336-1384): wait for BUSY clear,
 * TLB_START = (first >> 14) << 2, TLB_END = (last >> 14) << 2 (`last` is the
 * last byte, inclusive), barrier, TLB_CMD = FLUSH_SID | sid | V2 | RANGE |
 * STT, wait for BUSY clear. Only for a DART of version 2.2 or later.
 * `first` must start a 16-KiB page and `last + 1` end one; first <= last.
 */
#define NTASI_DART_T8110_HANDOFF_TLB_START_OFFSET 0x0098u
#define NTASI_DART_T8110_HANDOFF_TLB_END_OFFSET 0x00a0u
#define NTASI_DART_T8110_HANDOFF_TLB_V2 0x00008000u
#define NTASI_DART_T8110_HANDOFF_TLB_RANGE 0x00004000u
#define NTASI_DART_T8110_HANDOFF_TLB_STT 0x00002000u
int ntasi_dart_t8110_handoff_invalidate_range(
    const struct ntasi_dart_t8110_handoff_mmio_io *io, uint32_t sid,
    uint64_t first, uint64_t last, uint32_t poll_attempts,
    uint32_t *poll_reads);

/*
 * T8020 (apple,t8103-dart / dart,t8020) inherited-stream MMIO contract
 * (Linux drivers/iommu/apple-dart.c apple_dart_hw_t8103):
 *   - Fixed 36-bit OAS, 32-bit IAS (128 L1 entries of 32 MiB in TTBR[0]),
 *     16 streams (SIDs 0..15).
 *   - PARAMS1 (+0x00) PAGE_SHIFT in bits 27:24 (must be 14 = 16 KiB).
 *   - PARAMS2 (+0x04), STREAM_COMMAND (+0x20: BUSY=bit 2, INVALIDATE=bit 20),
 *     STREAM_SELECT (+0x34: 1u << sid), ERROR (+0x40: FLAG=bit 31,
 *     STREAM=bits 27:24, CODE=bits 11:0), ERROR_ADDR_LO/HI (+0x50/+0x54),
 *     CONFIG (+0x60: LOCK=bit 15), STREAMS_ENABLE (+0xfc).
 *   - TCR(sid) = 0x100 + 4*sid: TRANSLATE_ENABLE=bit 7, BYPASS_DART=bit 8,
 *     BYPASS_DAPF=bit 12, REMAP_ENABLE=bit 24.
 *   - TTBR(sid, 0) = 0x200 + 16*sid: VALID=bit 31, PA = (ttbr & 0x7fffffff) << 12.
 */
#define NTASI_DART_T8020_HANDOFF_PARAMS1_OFFSET 0x0000u
#define NTASI_DART_T8020_HANDOFF_PARAMS2_OFFSET 0x0004u
#define NTASI_DART_T8020_HANDOFF_STREAM_COMMAND_OFFSET 0x0020u
#define NTASI_DART_T8020_HANDOFF_STREAM_SELECT_OFFSET 0x0034u
#define NTASI_DART_T8020_HANDOFF_ERROR_OFFSET 0x0040u
#define NTASI_DART_T8020_HANDOFF_ERROR_ADDR_LO_OFFSET 0x0050u
#define NTASI_DART_T8020_HANDOFF_ERROR_ADDR_HI_OFFSET 0x0054u
#define NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET 0x0060u
#define NTASI_DART_T8020_HANDOFF_STREAMS_ENABLE_OFFSET 0x00fcu
#define NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET 0x0100u
#define NTASI_DART_T8020_HANDOFF_TCR_STRIDE 4u
#define NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET 0x0200u
#define NTASI_DART_T8020_HANDOFF_TTBR_STRIDE 16u

#define NTASI_DART_T8020_HANDOFF_TLB_BUSY 0x00000004u
#define NTASI_DART_T8020_HANDOFF_TLB_INVALIDATE 0x00100000u
#define NTASI_DART_T8020_HANDOFF_ERROR_FLAG 0x80000000u
#define NTASI_DART_T8020_HANDOFF_ERROR_STREAM_MASK 0x0f000000u
#define NTASI_DART_T8020_HANDOFF_ERROR_STREAM_SHIFT 24u
#define NTASI_DART_T8020_HANDOFF_CONFIG_LOCK 0x00008000u
#define NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE 0x00000080u
#define NTASI_DART_T8020_HANDOFF_TCR_BYPASS_DART 0x00000100u
#define NTASI_DART_T8020_HANDOFF_TCR_BYPASS_DAPF 0x00001000u
#define NTASI_DART_T8020_HANDOFF_TCR_REMAP_ENABLE 0x01000000u
#define NTASI_DART_T8020_HANDOFF_TCR_ADOPT_ALLOWED_MASK                 \
    (NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE |                    \
     NTASI_DART_T8020_HANDOFF_TCR_BYPASS_DAPF)
#define NTASI_DART_T8020_HANDOFF_TTBR_VALID 0x80000000u
#define NTASI_DART_T8020_HANDOFF_TTBR_ADDR_MASK 0x7fffffffu
#define NTASI_DART_T8020_HANDOFF_TTBR_SHIFT 12u
#define NTASI_DART_T8020_HANDOFF_PA_WIDTH 36u
#define NTASI_DART_T8020_HANDOFF_SID_COUNT 16u
#define NTASI_DART_T8020_HANDOFF_MAX_SID 15u
#define NTASI_DART_T8020_HANDOFF_ROOT_ENTRIES 128u

int ntasi_dart_t8020_handoff_attach(
    struct ntasi_dart_t8110_handoff_snapshot *snapshot,
    const struct ntasi_dart_t8110_handoff_mmio_io *io, uint32_t sid);

int ntasi_dart_t8020_handoff_invalidate(
    const struct ntasi_dart_t8110_handoff_mmio_io *io, uint32_t sid,
    uint32_t poll_attempts, uint32_t *poll_reads);

#endif
