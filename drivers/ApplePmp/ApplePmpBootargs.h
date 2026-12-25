/* SPDX-License-Identifier: MIT */
#ifndef APPLE_PMP_BOOTARGS_H_
#define APPLE_PMP_BOOTARGS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ApplePmpHandoff.h"

#define APPLE_PMP_SRAM_UUID_MAGIC_OFF 0x204u
#define APPLE_PMP_SRAM_VERSION_OFF    0x208u
#define APPLE_PMP_SRAM_UUID_OFF       0x214u
#define APPLE_PMP_SRAM_BOOTARGS_OFF   0x22Cu
#define APPLE_PMP_SRAM_BOOTARGS_SIZE  0x230u
#define APPLE_PMP_SRAM_DATA_START_OFF 0x234u

#define APPLE_PMP_BOOTARGS_OK              0
#define APPLE_PMP_BOOTARGS_ERR_ARGUMENT   -1
#define APPLE_PMP_BOOTARGS_ERR_MISSING_ID -2
#define APPLE_PMP_BOOTARGS_ERR_UUID       -3
#define APPLE_PMP_BOOTARGS_ERR_BOUNDS     -4
#define APPLE_PMP_BOOTARGS_ERR_TLV        -5
#define APPLE_PMP_BOOTARGS_ERR_NOMEM      -6

/* Caller-owned, nonpaged workspace for one patch operation. */
struct apple_pmp_bootargs_scratch {
    uint8_t bytes[16384];
};

struct apple_pmp_sram_io {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void (*read_bytes)(void *ctx, uint32_t offset, uint8_t *dst, uint32_t len);
    void (*write_bytes)(void *ctx, uint32_t offset, const uint8_t *src, uint32_t len);
};

struct apple_pmp_bootargs_result {
    uint32_t bootargs_offset;
    uint32_t bootargs_size;
    uint32_t tlv_count;
    uint32_t patched_count;
    uint32_t sram_version;
    uint32_t sram_data_start;
    uint32_t tlv_keys[16];
    uint32_t tlv_key_count;
    bool uuid_checked;
    bool uuid_matched;
};

/*
 * Two-pass atomic validation & patching of PMPv2 SRAM bootargs TLV table
 * (BDID, DVID, optional DCAP/DCHD/PMC_/PMCX/CVAR/PMCV/PMCB).
 *
 * Requires BDID and DVID in handoff. Never writes a single byte to SRAM unless
 * Pass 1 validates every TLV header/size and exact end boundary.
 */
int apple_pmp_patch_bootargs(const struct apple_pmp_sram_io *io,
                             uint32_t sram_size,
                             const AURA_PMP_HANDOFF_HEADER *handoff,
                             const void *handoff_blob,
                             bool require_uuid_match,
                             struct apple_pmp_bootargs_scratch *scratch,
                             struct apple_pmp_bootargs_result *out);

#endif /* APPLE_PMP_BOOTARGS_H_ */
