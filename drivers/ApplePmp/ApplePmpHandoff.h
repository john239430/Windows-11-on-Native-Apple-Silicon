/* SPDX-License-Identifier: MIT */
/*
 * Universal Apple M-Series PMP (Power Management Processor) UEFI -> Windows
 * handoff binary contract ('PMPH' v1).
 *
 * Byte-identical to Mu Silicon/Apple/AppleSiliconPkg/Include/IndustryStandard/AuraPmpHandoff.h.
 */
#ifndef APPLE_PMP_HANDOFF_H_
#define APPLE_PMP_HANDOFF_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef uint8_t   AURA_PMP_U8;
typedef uint16_t  AURA_PMP_U16;
typedef uint32_t  AURA_PMP_U32;
typedef uint64_t  AURA_PMP_U64;

#define AURA_PMP_HANDOFF_MAGIC          0x48504D50u /* 'PMPH' LE */
#define AURA_PMP_HANDOFF_VERSION        1u
#define AURA_PMP_HANDOFF_ALLOC_BYTES    (256u * 1024u)

#define AURA_PMP_MAX_PIO_RANGES         40u
#define AURA_PMP_MAX_CLOCK_GATES        8u
#define AURA_PMP_MAX_PROPS              256u
#define AURA_PMP_PROP_NAME_BYTES        48u

#define AURA_PMP_FLAG_HAS_BOARD_ID       (1u << 0)
#define AURA_PMP_FLAG_HAS_DRAM_VENDOR_ID (1u << 1)
#define AURA_PMP_FLAG_HAS_DRAM_CAPACITY  (1u << 2)
#define AURA_PMP_FLAG_HAS_DRAM_CH_DIS    (1u << 3)
#define AURA_PMP_FLAG_HAS_PMC            (1u << 4)
#define AURA_PMP_FLAG_HAS_PMC_MSG_DIS    (1u << 5)
#define AURA_PMP_FLAG_HAS_CHIP_VARIANT   (1u << 6)
#define AURA_PMP_FLAG_HAS_PMC_PMGR       (1u << 7)
#define AURA_PMP_FLAG_HAS_PTD            (1u << 8)
#define AURA_PMP_FLAG_HAS_DART           (1u << 9)
#define AURA_PMP_FLAG_HAS_SRAM_KEEP      (1u << 10)
#define AURA_PMP_FLAG_ASCWRAP_V8         (1u << 11)
#define AURA_PMP_FLAG_PMP_V1             (1u << 12)
#define AURA_PMP_FLAG_HAS_PMGR           (1u << 13)
#define AURA_PMP_FLAG_HAS_DART_VM        (1u << 14)

#define AURA_PMP_DART_NONE               0u
#define AURA_PMP_DART_T8020              1u
#define AURA_PMP_DART_T6000              2u
#define AURA_PMP_DART_T8110              3u
#define AURA_PMP_DART_GEN3               4u

#pragma pack(push, 1)

typedef struct {
    AURA_PMP_U64  PhysBase;
    AURA_PMP_U64  Size;
} AURA_PMP_PIO_RANGE;

typedef struct {
    char          Name[AURA_PMP_PROP_NAME_BYTES];
    AURA_PMP_U32  DataOffset;
    AURA_PMP_U32  DataSize;
    AURA_PMP_U32  Flags;
    AURA_PMP_U32  Reserved;
} AURA_PMP_PROP_ENTRY;

typedef struct {
    AURA_PMP_U32        Magic;
    AURA_PMP_U32        Version;
    AURA_PMP_U32        TotalSize;
    AURA_PMP_U32        Crc32;

    AURA_PMP_U32        Flags;
    AURA_PMP_U32        ChipId;
    AURA_PMP_U32        ChipRevision;
    AURA_PMP_U32        BoardId;
    AURA_PMP_U32        DramVendorId;
    AURA_PMP_U32        DramCapacity;
    AURA_PMP_U32        DramChannelDisable;
    AURA_PMP_U32        Pmc;
    AURA_PMP_U32        PmcMsgDisabled;
    AURA_PMP_U32        SocChipVariant;
    AURA_PMP_U32        PmcPmgr;
    AURA_PMP_U32        Reserved0;

    AURA_PMP_U64        AscBase;
    AURA_PMP_U64        AscSize;
    AURA_PMP_U64        MboxBase;
    AURA_PMP_U64        MboxSize;
    AURA_PMP_U64        SramBase;
    AURA_PMP_U64        SramSize;
    AURA_PMP_U64        PtdBase;
    AURA_PMP_U64        PtdSize;
    AURA_PMP_U32        PtdUpdateOffset;
    AURA_PMP_U32        SramKeepOffset;
    AURA_PMP_U32        SramKeepSize;
    AURA_PMP_U32        Reserved1;

    AURA_PMP_U64        DartBase;
    AURA_PMP_U64        DartSize;
    AURA_PMP_U64        DartVmBase;
    AURA_PMP_U64        DartVmSize;
    AURA_PMP_U32        DartType;
    AURA_PMP_U32        DartSid;
    AURA_PMP_U32        DartPageSize;
    AURA_PMP_U32        Reserved2;

    AURA_PMP_U64        PmgrBase;
    AURA_PMP_U64        PmgrSize;
    AURA_PMP_U32        ClockGateCount;
    AURA_PMP_U32        ClockGates[AURA_PMP_MAX_CLOCK_GATES];
    AURA_PMP_U32        Reserved3;

    AURA_PMP_U32        PioRangeCount;
    AURA_PMP_U32        Reserved4;
    AURA_PMP_PIO_RANGE  PioRanges[AURA_PMP_MAX_PIO_RANGES];

    AURA_PMP_U32        PropCount;
    AURA_PMP_U32        PropTableOffset;
    AURA_PMP_U32        PayloadOffset;
    AURA_PMP_U32        PayloadSize;

    char                PmpNodeName[32];
    char                PmpCompat[64];
    char                DartCompat[64];
} AURA_PMP_HANDOFF_HEADER;

#pragma pack(pop)

static inline AURA_PMP_U32
AuraPmpCrc32(const AURA_PMP_U8 *Data, AURA_PMP_U32 Length)
{
    AURA_PMP_U32 Crc = 0xFFFFFFFFu;
    AURA_PMP_U32 i;
    AURA_PMP_U32 Bit;

    for (i = 0; i < Length; i++) {
        Crc ^= (AURA_PMP_U32)Data[i];
        for (Bit = 0; Bit < 8u; Bit++) {
            if ((Crc & 1u) != 0u)
                Crc = (Crc >> 1) ^ 0xEDB88320u;
            else
                Crc >>= 1;
        }
    }
    return ~Crc;
}

static inline bool
AuraPmpValidateHandoff(const void *Blob, size_t MappedBytes)
{
    const AURA_PMP_HANDOFF_HEADER *Hdr;
    const AURA_PMP_PROP_ENTRY *Props;
    uint32_t i;

    if (Blob == NULL || MappedBytes < sizeof(AURA_PMP_HANDOFF_HEADER))
        return false;
    Hdr = (const AURA_PMP_HANDOFF_HEADER *)Blob;
    if (Hdr->Magic != AURA_PMP_HANDOFF_MAGIC ||
        Hdr->Version != AURA_PMP_HANDOFF_VERSION)
        return false;
    if (Hdr->TotalSize < sizeof(AURA_PMP_HANDOFF_HEADER) ||
        Hdr->TotalSize > MappedBytes ||
        Hdr->TotalSize > AURA_PMP_HANDOFF_ALLOC_BYTES)
        return false;
    if (AuraPmpCrc32((const uint8_t *)Blob + 16u, Hdr->TotalSize - 16u) !=
        Hdr->Crc32)
        return false;
    if (Hdr->PioRangeCount > AURA_PMP_MAX_PIO_RANGES ||
        Hdr->ClockGateCount > AURA_PMP_MAX_CLOCK_GATES ||
        Hdr->PropCount > AURA_PMP_MAX_PROPS)
        return false;
    if (Hdr->PropCount > 0u) {
        uint64_t table_end = (uint64_t)Hdr->PropTableOffset +
                             (uint64_t)Hdr->PropCount * sizeof(AURA_PMP_PROP_ENTRY);
        if (Hdr->PropTableOffset < sizeof(AURA_PMP_HANDOFF_HEADER) ||
            table_end > Hdr->TotalSize)
            return false;
        Props = (const AURA_PMP_PROP_ENTRY *)((const uint8_t *)Blob + Hdr->PropTableOffset);
        for (i = 0; i < Hdr->PropCount; i++) {
            uint64_t end = (uint64_t)Props[i].DataOffset + (uint64_t)Props[i].DataSize;
            if (Props[i].DataSize > 0u && end > Hdr->TotalSize)
                return false;
        }
    }
    return true;
}

static inline const uint8_t *
AuraPmpFindProp(const void *Blob, const char *Name, uint32_t *SizeOut)
{
    const AURA_PMP_HANDOFF_HEADER *Hdr = (const AURA_PMP_HANDOFF_HEADER *)Blob;
    const AURA_PMP_PROP_ENTRY *Props;
    uint32_t i;

    if (Blob == NULL || Name == NULL || Hdr->PropCount == 0u)
        return NULL;
    Props = (const AURA_PMP_PROP_ENTRY *)((const uint8_t *)Blob + Hdr->PropTableOffset);
    for (i = 0; i < Hdr->PropCount; i++) {
        if (strncmp(Props[i].Name, Name, AURA_PMP_PROP_NAME_BYTES) == 0) {
            if (SizeOut != NULL)
                *SizeOut = Props[i].DataSize;
            return (const uint8_t *)Blob + Props[i].DataOffset;
        }
    }
    return NULL;
}

#endif /* APPLE_PMP_HANDOFF_H_ */
