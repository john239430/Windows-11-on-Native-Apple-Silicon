/* SPDX-License-Identifier: MIT */
/*
 * AppleAvdTunable.h - Cleanroom binary format for per-SoC AVD direct-mode
 * bring-up and register tunable tables (e.g. \SystemRoot\System32\drivers\apple-avd-t8152.bin).
 *
 * No Apple-derived register tables are stored in this repository; users
 * generate the binary from their own device/OS using tools/pack-tunables.py.
 */
#pragma once

#include <stdint.h>

#define APPLE_AVD_TUNABLE_NT_PATH_T8152 L"\\SystemRoot\\System32\\drivers\\apple-avd-t8152.bin"

#define APPLE_AVD_TUNABLE_MAGIC         0x54445641u /* "AVDT" */
#define APPLE_AVD_TUNABLE_VERSION       1u
#define APPLE_AVD_TUNABLE_MAX_INIT      64u
#define APPLE_AVD_TUNABLE_MAX_RMW       2048u
#define APPLE_AVD_TUNABLE_MAX_BYTES     65536u

/* Target MMIO sub-aperture for each tunable entry (strictly disjoint from DART). */
#define APPLE_AVD_REGION_CTRL           0u /* ctrl aperture     (offset within CtrlSize) */
#define APPLE_AVD_REGION_WRAPCTRL       1u /* AVDWRAPCTRL page  (offset within WrapCtrlSize) */
#define APPLE_AVD_REGION_PIODMA         2u /* PIODMA page       (offset within PioDmaSize) */

#pragma pack(push, 1)

typedef struct _APPLE_AVD_TUNABLE_HDR {
    uint32_t Magic;        /* APPLE_AVD_TUNABLE_MAGIC ("AVDT") */
    uint32_t Version;      /* APPLE_AVD_TUNABLE_VERSION (1) */
    uint32_t SocId;        /* e.g. 0x8152 */
    uint32_t InitCount;    /* count of APPLE_AVD_INIT_ENTRY following header */
    uint32_t RmwCount;     /* count of APPLE_AVD_RMW_ENTRY following init entries */
    uint32_t PayloadCrc32; /* IEEE CRC-32 over init + rmw arrays */
} APPLE_AVD_TUNABLE_HDR;

typedef struct _APPLE_AVD_INIT_ENTRY {
    uint32_t Region;       /* APPLE_AVD_REGION_* */
    uint32_t Offset;       /* 4-byte aligned offset inside Region */
    uint32_t Value;        /* 32-bit value to write */
} APPLE_AVD_INIT_ENTRY;

typedef struct _APPLE_AVD_RMW_ENTRY {
    uint32_t Region;       /* APPLE_AVD_REGION_* */
    uint32_t Offset;       /* 4-byte aligned offset inside Region */
    uint32_t Mask;         /* bitmask cleared then merged: (old & ~Mask) | (Value & Mask) */
    uint32_t Value;        /* 32-bit value bits to set within Mask */
} APPLE_AVD_RMW_ENTRY;

#pragma pack(pop)

static __inline uint32_t
AppleAvdCrc32(const uint8_t *Data, uint32_t Len)
{
    uint32_t crc = 0xffffffffu;
    for (uint32_t i = 0; i < Len; ++i) {
        crc ^= (uint32_t)Data[i];
        for (uint32_t b = 0; b < 8u; ++b) {
            uint32_t lsb = crc & 1u;
            crc >>= 1;
            if (lsb)
                crc ^= 0xedb88320u;
        }
    }
    return ~crc;
}
