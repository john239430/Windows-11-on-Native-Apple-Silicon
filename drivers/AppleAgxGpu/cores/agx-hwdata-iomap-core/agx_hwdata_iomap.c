/* SPDX-License-Identifier: MIT */
#include "agx_hwdata_iomap.h"

/* The blob offsets are field arithmetic over the builder's #[repr(C)]
 * struct (see the header); this pins the arithmetic so the three offsets
 * can never drift apart from each other or from the array geometry. */
_Static_assert(NTASI_AGX_HWDATA_B_G14X_V13_5_IO_MAPPINGS_OFF +
                       NTASI_AGX_IOMAP_MAX_ENTRIES *
                           NTASI_AGX_IOMAP_WIRE_SIZE ==
                   NTASI_AGX_HWDATA_B_G14X_V13_5_SGX_SRAM_PTR_OFF,
               "io_mappings must end exactly at sgx_sram_ptr");
_Static_assert(NTASI_AGX_HWDATA_B_G14X_V13_5_SGX_SRAM_PTR_OFF + 8u ==
                   NTASI_AGX_HWDATA_B_G14X_V13_5_CHIP_ID_OFF,
               "sgx_sram_ptr must end exactly at chip_id");
_Static_assert(NTASI_AGX_HWDATA_B_G14X_V13_5_POWER_PERIOD_OFF + 4u <=
                   NTASI_AGX_HWDATA_B_G14X_V13_5_SIZE,
               "anchors must sit inside the blob");

/*
 * The T602x table. Transcribed from m1n1
 * proxyclient/m1n1/agx/initdata.py:97-125, then corrected in two places
 * against the Asahi Linux driver, which is what actually boots this
 * firmware on J414s hardware (see the header's "WHERE THE TABLE
 * DELIBERATELY DEPARTS" section): slot 7 is chip-conditional
 * (t602x.rs:18-21) and slot 11 (MCache) is banked at a 16 MiB physical
 * stride (t602x.rs:24-31), not one contiguous run.
 *
 * Index order is load-bearing: firmware indexes this array positionally,
 * so an absent slot still occupies its index and is emitted as all zeroes.
 *
 * `mcc_banks` is the per-die-count multiplier (initdata.py:98):
 *     0x6020 -> 4, 0x6021 -> 8, 0x6022 -> 16
 * and multiplies the MCache entry's total size while range_size stays at one
 * bank (0xd8000).
 */

#define IOMAP_MCACHE_INDEX 11u
#define IOMAP_ATS_INDEX 7u
#define IOMAP_MCACHE_BANK_SIZE 0xd8000u
#define IOMAP_MCACHE_BANK_STRIDE 0x1000000ull
#define IOMAP_ATS_T6000_PHYS 0x28e488000ull
#define IOMAP_ATS_T6020_PHYS 0x28e460000ull

struct iomap_spec {
    uint64_t phys_addr;
    uint32_t size;
    uint32_t range_size;
    uint64_t readwrite;
    bool present;
    const char *name;
};

#define MAP(phys, size, range, rw, nm) \
    { (phys), (size), (range), (rw), true, (nm) }
#define GAP(nm) { 0, 0, 0, 0, false, (nm) }

static const struct iomap_spec kT602xTable[NTASI_AGX_IOMAP_MAX_ENTRIES] = {
    /*  0 */ MAP(0x404d00000ull, 0x144000u, 0x144000u, 1, "Fender"),
    /*  1 */ MAP(0x20e100000ull, 0x4000u, 0x4000u, 0, "AICTimer"),
    /*  2 */ MAP(0x28e106000ull, 0x4000u, 0x4000u, 1, "AICSWInt"),
    /*  3 */ MAP(0x404000000ull, 0x20000u, 0x20000u, 1, "RGX"),
    /*  4 */ GAP("UVD"),
    /*  5 */ GAP("unused"),
    /*  6 */ GAP("DisplayUnderrunWA"),
    /*  7 */ MAP(0x28e478000ull /* 0x6021/0x6022; 0x6020 rewritten below */,
                 0x4000u, 0x4000u, 0,
                 "AnalogTempSensorControllerRegs"),
    /*  8 */ GAP("PMPDoorbell"),
    /*  9 */ MAP(0x404e08000ull, 0x8000u, 0x8000u, 1, "MetrologySensorRegs"),
    /* 10 */ GAP("GMGIFAFRegs"),
    /* 11 */ MAP(0x200000000ull, 0u /* filled from mcc_banks */,
                 IOMAP_MCACHE_BANK_SIZE, 1, "MCache"),
    /* 12 */ MAP(0x28e118000ull, 0x4000u, 0x4000u, 0, "AICBankedRegisters"),
    /* 13 */ GAP("PMGRScratch"),
    /* 14 */ GAP("NIA idle register die 0"),
    /* 15 */ GAP("NIA idle register die 1"),
    /* 16 */ GAP("CRE registers"),
    /* 17 */ GAP("Streaming codec registers"),
    /* 18 */ MAP(0x28e3d0000ull, 0x4000u, 0x4000u, 1, "unnamed_18"),
    /* 19 */ MAP(0x28e3c0000ull, 0x4000u, 0x4000u, 0, "unnamed_19"),
    /* 20 */ MAP(0x28e3d8000ull, 0x4000u, 0x4000u, 1, "unnamed_20"),
    /* 21 */ MAP(0x404eac000ull, 0x4000u, 0x4000u, 1, "unnamed_21"),
    /* 22 */ GAP("reserved_22"),
    /* 23 */ GAP("reserved_23"),
    /* 24 */ GAP("reserved_24"),
};

#undef MAP
#undef GAP

/* T600x table, drm/asahi hw/t600x.rs iomaps(mcc_count, has_die1). Entries
 * 20..24 are the V13.5 array's unused tail and stay absent. */
#define MAP(phys, size, range, rw, nm) \
    { (phys), (size), (range), (rw), true, (nm) }
#define GAP(nm) { 0, 0, 0, 0, false, (nm) }
static const struct iomap_spec kT600xTable[NTASI_AGX_IOMAP_MAX_ENTRIES] = {
    /*  0 */ MAP(0x404d00000ull, 0x1c000u, 0x1c000u, 1, "Fender"),
    /*  1 */ MAP(0x20e100000ull, 0x4000u, 0x4000u, 0, "AICTimer"),
    /*  2 */ MAP(0x28e104000ull, 0x4000u, 0x4000u, 1, "AICSWInt"),
    /*  3 */ MAP(0x404000000ull, 0x20000u, 0x20000u, 1, "RGX"),
    /*  4 */ GAP("UVD"),
    /*  5 */ GAP("unused"),
    /*  6 */ GAP("DisplayUnderrunWA"),
    /*  7 */ MAP(0x28e494000ull, 0x4000u, 0x4000u, 0,
                 "AnalogTempSensorControllerRegs"),
    /*  8 */ GAP("PMPDoorbell"),
    /*  9 */ MAP(0x404d80000ull, 0x8000u, 0x8000u, 1, "MetrologySensorRegs"),
    /* 10 */ MAP(0x204d61000ull, 0x1000u, 0x1000u, 1, "GMGIFAFRegs"),
    /* 11 */ MAP(0x200000000ull, 0u, IOMAP_MCACHE_BANK_SIZE, 1, "MCache"),
    /* 12 */ GAP("AICBankedRegisters"),
    /* 13 */ GAP("PMGRScratch"),
    /* 14 */ MAP(0x2643c4000ull, 0x1000u, 0x1000u, 1,
                 "NIA idle register die 0"),
    /* 15 */ MAP(0x22643c4000ull, 0x1000u, 0x1000u, 1,
                 "NIA idle register die 1"),
    /* 16 */ GAP("CRE registers"),
    /* 17 */ GAP("Streaming codec registers"),
    /* 18 */ MAP(0x28e3d0000ull, 0x1000u, 0x1000u, 1, "unnamed_18"),
    /* 19 */ MAP(0x28e3c0000ull, 0x2000u, 0x2000u, 0, "unnamed_19"),
    /* 20 */ GAP("reserved_20"),
    /* 21 */ GAP("reserved_21"),
    /* 22 */ GAP("reserved_22"),
    /* 23 */ GAP("reserved_23"),
    /* 24 */ GAP("reserved_24"),
};
#undef MAP
#undef GAP

static bool chip_mcc_banks(uint32_t chip_id, uint32_t *out_banks)
{
    switch (chip_id) {
    case 0x6000u: *out_banks = 4u; return true;
    case 0x6001u: *out_banks = 8u; return true;
    case 0x6002u: *out_banks = 16u; return true;
    case 0x6020u: *out_banks = 4u; return true;
    case 0x6021u: *out_banks = 8u; return true;
    case 0x6022u: *out_banks = 16u; return true;
    default: return false;
    }
}

enum ntasi_agx_iomap_status ntasi_agx_iomap_entry_count(
    uint32_t fw_major, uint32_t fw_minor, uint32_t *out_count)
{
    if (out_count == NULL)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;

    *out_count = 0;

    /*
     * m1n1 fw/agx/initdata.py:1067-1070. The version ladder there is
     * symbolic (V12_1 ... V13_5); mapped onto (major, minor) here.
     *
     * Anything below 12.1 or above 13.5 is outside the verified matrix and
     * fails closed rather than guessing an array length -- getting this
     * wrong silently corrupts every field after io_mappings in HwDataB.
     */
    if (fw_major == 12u) {
        if (fw_minor > 4u)
            return NTASI_AGX_IOMAP_ERR_FIRMWARE;
        *out_count = 0x14u;          /* V < V13_0B4 */
        return NTASI_AGX_IOMAP_OK;
    }

    if (fw_major == 13u) {
        if (fw_minor < 3u) {
            *out_count = 0x17u;      /* V13_0B4 <= V < V13_3 */
            return NTASI_AGX_IOMAP_OK;
        }
        if (fw_minor < 5u) {
            *out_count = 0x18u;      /* V13_3 <= V < V13_5B4 */
            return NTASI_AGX_IOMAP_OK;
        }
        if (fw_minor == 5u) {
            *out_count = 0x19u;      /* V >= V13_5B4 -- the J414s pin */
            return NTASI_AGX_IOMAP_OK;
        }
        return NTASI_AGX_IOMAP_ERR_FIRMWARE;
    }

    return NTASI_AGX_IOMAP_ERR_FIRMWARE;
}

enum ntasi_agx_iomap_status ntasi_agx_iomap_build(
    uint32_t chip_id, uint32_t fw_major, uint32_t fw_minor,
    struct ntasi_agx_iomap_entry *out, size_t capacity, uint32_t *out_count)
{
    enum ntasi_agx_iomap_status status;
    const struct iomap_spec *table;
    uint32_t count = 0;
    uint32_t banks = 0;
    uint32_t i;

    if (out == NULL || out_count == NULL || capacity == 0)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;

    *out_count = 0;

    if (!chip_mcc_banks(chip_id, &banks))
        return NTASI_AGX_IOMAP_ERR_CHIP;

    table = chip_id >= 0x6000u && chip_id <= 0x6002u ? kT600xTable
                                                      : kT602xTable;

    status = ntasi_agx_iomap_entry_count(fw_major, fw_minor, &count);
    if (status != NTASI_AGX_IOMAP_OK)
        return status;

    if (count > NTASI_AGX_IOMAP_MAX_ENTRIES)
        return NTASI_AGX_IOMAP_ERR_FIRMWARE;
    if ((size_t)count > capacity)
        return NTASI_AGX_IOMAP_ERR_CAPACITY;

    for (i = 0; i < count; i++) {
        const struct iomap_spec *spec = &table[i];

        out[i].phys_addr = spec->phys_addr;
        out[i].virt_addr = 0;   /* driver-owned; see header */
        out[i].size = spec->size;
        out[i].range_size = spec->range_size;
        out[i].readwrite = spec->readwrite;
        out[i].bank_count = spec->present ? 1u : 0u;
        out[i].bank_stride = 0;
        out[i].present = spec->present;
        out[i].name = spec->name;

        if (i == IOMAP_MCACHE_INDEX && spec->present) {
            out[i].size = banks * IOMAP_MCACHE_BANK_SIZE;
            out[i].bank_count = banks;
            out[i].bank_stride = IOMAP_MCACHE_BANK_STRIDE;
        }
        /* Asahi hw/t600x.rs:10-12 and hw/t602x.rs:18-21: T6000 and T6020 place
         * the analog temp sensor block lower than their multi-die siblings. */
        if (i == IOMAP_ATS_INDEX && spec->present) {
            if (chip_id == 0x6000u)
                out[i].phys_addr = IOMAP_ATS_T6000_PHYS;
            else if (chip_id == 0x6020u)
                out[i].phys_addr = IOMAP_ATS_T6020_PHYS;
        }
        /* Only T6002 (M1 Max/Ultra) has the second die's NIA block. */
        if (i == 15u && chip_id != 0x6002u && table == kT600xTable) {
            out[i].phys_addr = 0;
            out[i].size = 0;
            out[i].range_size = 0;
            out[i].readwrite = 0;
            out[i].bank_count = 0u;
            out[i].present = false;
            out[i].name = "NIA idle register die 1";
        }
    }

    *out_count = count;
    return NTASI_AGX_IOMAP_OK;
}

enum ntasi_agx_iomap_status ntasi_agx_iomap_map_request(
    const struct ntasi_agx_iomap_entry *entry, uint64_t *out_map_phys,
    uint64_t *out_map_size, uint64_t *out_va_offset)
{
    uint64_t offset;
    uint64_t length;

    if (entry == NULL || out_map_phys == NULL || out_map_size == NULL ||
        out_va_offset == NULL)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;

    *out_map_phys = 0;
    *out_map_size = 0;
    *out_va_offset = 0;

    if (!entry->present || entry->size == 0)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;
    /* A banked entry has no single contiguous mapping; use
     * ntasi_agx_iomap_bank_request() per bank. */
    if (entry->bank_count > 1u)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;

    offset = entry->phys_addr & (NTASI_AGX_IOMAP_PAGE_SIZE - 1u);
    length = (uint64_t)entry->size + offset;

    /* Round the mapped length up to a whole 16 KiB page. */
    length = (length + (NTASI_AGX_IOMAP_PAGE_SIZE - 1u)) &
             ~(NTASI_AGX_IOMAP_PAGE_SIZE - 1u);

    *out_map_phys = entry->phys_addr - offset;
    *out_map_size = length;
    *out_va_offset = offset;
    return NTASI_AGX_IOMAP_OK;
}

enum ntasi_agx_iomap_status ntasi_agx_iomap_bank_request(
    const struct ntasi_agx_iomap_entry *entry, uint32_t bank,
    uint64_t *out_map_phys, uint64_t *out_map_size, uint64_t *out_va_offset)
{
    if (entry == NULL || out_map_phys == NULL || out_map_size == NULL ||
        out_va_offset == NULL)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;

    *out_map_phys = 0;
    *out_map_size = 0;
    *out_va_offset = 0;

    if (!entry->present || entry->size == 0 || entry->bank_count == 0 ||
        bank >= entry->bank_count)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;

    if (entry->bank_count == 1u)
        return ntasi_agx_iomap_map_request(entry, out_map_phys,
                                           out_map_size, out_va_offset);

    /* Banked entries must be page-aligned in base and bank size, and the
     * total must be exactly bank_count whole banks (Asahi gpu.rs:959). */
    if ((entry->phys_addr & (NTASI_AGX_IOMAP_PAGE_SIZE - 1u)) != 0 ||
        (entry->range_size & (NTASI_AGX_IOMAP_PAGE_SIZE - 1u)) != 0 ||
        entry->range_size == 0 ||
        (uint64_t)entry->size !=
            (uint64_t)entry->bank_count * entry->range_size ||
        entry->bank_stride < entry->range_size)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;

    *out_map_phys = entry->phys_addr + (uint64_t)bank * entry->bank_stride;
    *out_map_size = entry->range_size;
    *out_va_offset = (uint64_t)bank * entry->range_size;
    return NTASI_AGX_IOMAP_OK;
}

enum ntasi_agx_iomap_status ntasi_agx_iomap_va_span(
    const struct ntasi_agx_iomap_entry *entry, uint64_t *out_span)
{
    uint64_t span = 0;

    if (entry == NULL || out_span == NULL)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;
    *out_span = 0;
    if (!entry->present || entry->size == 0 || entry->bank_count == 0)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;

    for (uint32_t bank = 0; bank < entry->bank_count; bank++) {
        uint64_t phys = 0, size = 0, off = 0;
        enum ntasi_agx_iomap_status status =
            ntasi_agx_iomap_bank_request(entry, bank, &phys, &size, &off);

        if (status != NTASI_AGX_IOMAP_OK)
            return status;
        span += size;
    }
    *out_span = span;
    return NTASI_AGX_IOMAP_OK;
}

static uint32_t iomap_read_le32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static void iomap_write_le32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)(value & 0xffu);
    bytes[1] = (uint8_t)((value >> 8) & 0xffu);
    bytes[2] = (uint8_t)((value >> 16) & 0xffu);
    bytes[3] = (uint8_t)((value >> 24) & 0xffu);
}

static void iomap_write_le64(uint8_t *bytes, uint64_t value)
{
    iomap_write_le32(bytes, (uint32_t)(value & 0xffffffffu));
    iomap_write_le32(bytes + 4, (uint32_t)(value >> 32));
}

enum ntasi_agx_iomap_status ntasi_agx_iomap_blob_precheck(
    const void *blob, size_t blob_len, uint32_t expected_chip_id,
    uint32_t *out_observed_chip_id, uint32_t *out_nonzero_bytes)
{
    const uint8_t *bytes = (const uint8_t *)blob;
    uint32_t observed;
    uint32_t nonzero = 0;

    if (out_observed_chip_id != NULL)
        *out_observed_chip_id = 0;
    if (out_nonzero_bytes != NULL)
        *out_nonzero_bytes = 0;
    if (bytes == NULL)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;
    if (blob_len < NTASI_AGX_HWDATA_B_G14X_V13_5_SIZE)
        return NTASI_AGX_IOMAP_ERR_BLOB_LENGTH;

    observed =
        iomap_read_le32(bytes + NTASI_AGX_HWDATA_B_G14X_V13_5_CHIP_ID_OFF);
    if (out_observed_chip_id != NULL)
        *out_observed_chip_id = observed;

    for (size_t off = NTASI_AGX_HWDATA_B_G14X_V13_5_IO_MAPPINGS_OFF;
         off < NTASI_AGX_HWDATA_B_G14X_V13_5_CHIP_ID_OFF; off++) {
        if (bytes[off] != 0)
            nonzero++;
    }
    if (out_nonzero_bytes != NULL)
        *out_nonzero_bytes = nonzero;

    if (observed != expected_chip_id)
        return NTASI_AGX_IOMAP_ERR_BLOB_ANCHOR;
    if (nonzero != 0)
        return NTASI_AGX_IOMAP_ERR_BLOB_NOT_EMPTY;
    return NTASI_AGX_IOMAP_OK;
}

enum ntasi_agx_iomap_status ntasi_agx_iomap_blob_write(
    void *blob, size_t blob_len,
    const struct ntasi_agx_iomap_entry *entries, uint32_t count)
{
    uint8_t *bytes = (uint8_t *)blob;

    if (bytes == NULL || entries == NULL ||
        count != NTASI_AGX_IOMAP_MAX_ENTRIES)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;
    if (blob_len < NTASI_AGX_HWDATA_B_G14X_V13_5_SIZE)
        return NTASI_AGX_IOMAP_ERR_BLOB_LENGTH;

    /* Validate everything before writing anything. */
    for (uint32_t i = 0; i < count; i++) {
        if (entries[i].present && entries[i].virt_addr == 0)
            return NTASI_AGX_IOMAP_ERR_ARGUMENT;
        if (!entries[i].present &&
            (entries[i].phys_addr != 0 || entries[i].virt_addr != 0 ||
             entries[i].size != 0 || entries[i].range_size != 0 ||
             entries[i].readwrite != 0))
            return NTASI_AGX_IOMAP_ERR_ARGUMENT;
    }

    for (uint32_t i = 0; i < count; i++) {
        uint8_t *slot = bytes +
                        NTASI_AGX_HWDATA_B_G14X_V13_5_IO_MAPPINGS_OFF +
                        (size_t)i * NTASI_AGX_IOMAP_WIRE_SIZE;

        iomap_write_le64(slot + 0, entries[i].phys_addr);
        iomap_write_le64(slot + 8, entries[i].virt_addr);
        iomap_write_le32(slot + 16, entries[i].size);
        iomap_write_le32(slot + 20, entries[i].range_size);
        iomap_write_le64(slot + 24, entries[i].readwrite);
    }
    return NTASI_AGX_IOMAP_OK;
}

enum ntasi_agx_iomap_status ntasi_agx_iomap_blob_write_sram_ptr(
    void *blob, size_t blob_len, uint64_t va)
{
    uint8_t *bytes = (uint8_t *)blob;

    if (bytes == NULL)
        return NTASI_AGX_IOMAP_ERR_ARGUMENT;
    if (blob_len < NTASI_AGX_HWDATA_B_G14X_V13_5_SIZE)
        return NTASI_AGX_IOMAP_ERR_BLOB_LENGTH;
    iomap_write_le64(bytes + NTASI_AGX_HWDATA_B_G14X_V13_5_SGX_SRAM_PTR_OFF,
                     va);
    return NTASI_AGX_IOMAP_OK;
}

const char *ntasi_agx_iomap_status_name(enum ntasi_agx_iomap_status status)
{
    switch (status) {
    case NTASI_AGX_IOMAP_OK: return "ok";
    case NTASI_AGX_IOMAP_ERR_ARGUMENT: return "invalid-argument";
    case NTASI_AGX_IOMAP_ERR_CHIP: return "unsupported-chip";
    case NTASI_AGX_IOMAP_ERR_FIRMWARE: return "unsupported-firmware";
    case NTASI_AGX_IOMAP_ERR_CAPACITY: return "insufficient-capacity";
    case NTASI_AGX_IOMAP_ERR_BLOB_LENGTH: return "blob-too-short";
    case NTASI_AGX_IOMAP_ERR_BLOB_ANCHOR: return "blob-anchor-mismatch";
    case NTASI_AGX_IOMAP_ERR_BLOB_NOT_EMPTY: return "blob-not-empty";
    }
    return "unknown";
}
