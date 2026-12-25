/* SPDX-License-Identifier: MIT */
#include "agx_hwdata_iomap.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(bool condition, const char *what)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

/* The J414s pin: T6020, AGX firmware 13.5. */
#define J414S_CHIP 0x6020u
#define J414S_FW_MAJOR 13u
#define J414S_FW_MINOR 5u

static uint32_t build_j414s(struct ntasi_agx_iomap_entry *out, size_t capacity)
{
    uint32_t count = 0;
    enum ntasi_agx_iomap_status status = ntasi_agx_iomap_build(
        J414S_CHIP, J414S_FW_MAJOR, J414S_FW_MINOR, out, capacity, &count);

    check(status == NTASI_AGX_IOMAP_OK, "J414s table builds");
    return count;
}

/*
 * Every value below is transcribed from m1n1
 * proxyclient/m1n1/agx/initdata.py:97-125, EXCEPT slot 7 and the MCache
 * banking, which follow the Asahi Linux driver (hw/t602x.rs) -- the
 * implementation that actually runs this firmware on J414s -- where the
 * two sources disagree. If either reference is re-read and disagrees with
 * this table, THIS TEST IS THE BUG REPORT: the firmware indexes
 * io_mappings positionally, so a single wrong slot silently corrupts
 * HwDataB.
 */
static void test_t6020_table_matches_m1n1(void)
{
    struct ntasi_agx_iomap_entry e[NTASI_AGX_IOMAP_MAX_ENTRIES];
    uint32_t count;

    memset(e, 0, sizeof(e));
    count = build_j414s(e, NTASI_AGX_IOMAP_MAX_ENTRIES);

    check(count == 0x19u, "firmware 13.5 asks for 25 io_mappings entries");
    if (count != 0x19u)
        return;

    /* Present entries, in index order. */
    check(e[0].phys_addr == 0x404d00000ull && e[0].size == 0x144000u &&
              e[0].range_size == 0x144000u && e[0].readwrite == 1 &&
              e[0].present,
          "slot 0 Fender");
    check(e[1].phys_addr == 0x20e100000ull && e[1].size == 0x4000u &&
              e[1].readwrite == 0 && e[1].present,
          "slot 1 AICTimer is read-only");
    check(e[2].phys_addr == 0x28e106000ull && e[2].size == 0x4000u &&
              e[2].readwrite == 1 && e[2].present,
          "slot 2 AICSWInt");
    check(e[3].phys_addr == 0x404000000ull && e[3].size == 0x20000u &&
              e[3].readwrite == 1 && e[3].present,
          "slot 3 RGX");
    /* Asahi hw/t602x.rs:18-21: T6020's analog temp sensor block is at
     * 0x28e460000; 0x28e478000 (m1n1's python value) is T6021/T6022 only. */
    check(e[7].phys_addr == 0x28e460000ull && e[7].size == 0x4000u &&
              e[7].readwrite == 0 && e[7].present,
          "slot 7 AnalogTempSensorControllerRegs (T6020) is read-only");
    check(e[9].phys_addr == 0x404e08000ull && e[9].size == 0x8000u &&
              e[9].readwrite == 1 && e[9].present,
          "slot 9 MetrologySensorRegs");
    check(e[12].phys_addr == 0x28e118000ull && e[12].size == 0x4000u &&
              e[12].readwrite == 0 && e[12].present,
          "slot 12 AICBankedRegisters is read-only");
    check(e[18].phys_addr == 0x28e3d0000ull && e[18].readwrite == 1 &&
              e[18].present,
          "slot 18");
    check(e[19].phys_addr == 0x28e3c0000ull && e[19].readwrite == 0 &&
              e[19].present,
          "slot 19 is read-only");
    check(e[20].phys_addr == 0x28e3d8000ull && e[20].readwrite == 1 &&
              e[20].present,
          "slot 20");
    check(e[21].phys_addr == 0x404eac000ull && e[21].readwrite == 1 &&
              e[21].present,
          "slot 21");

    /*
     * Absent slots. These are the ones easiest to get wrong by "compacting"
     * the table, which would shift every later index by one.
     */
    check(!e[4].present, "slot 4 UVD absent");
    check(!e[5].present, "slot 5 unused absent");
    check(!e[6].present, "slot 6 DisplayUnderrunWA absent");
    check(!e[8].present, "slot 8 PMPDoorbell absent");
    check(!e[10].present, "slot 10 GMGIFAFRegs absent");
    check(!e[13].present, "slot 13 PMGRScratch absent");
    check(!e[14].present, "slot 14 NIA die 0 absent");
    check(!e[15].present, "slot 15 NIA die 1 absent");
    check(!e[16].present, "slot 16 CRE absent");
    check(!e[17].present, "slot 17 streaming codec absent");
    check(!e[22].present && !e[23].present && !e[24].present,
          "slots 22-24 absent");

    /* An absent slot must be all zeroes on the wire. */
    check(e[4].phys_addr == 0 && e[4].size == 0 && e[4].range_size == 0 &&
              e[4].readwrite == 0,
          "absent slot is zero-filled");

    /* virt_addr is never invented by this core. */
    for (uint32_t i = 0; i < count; i++)
        check(e[i].virt_addr == 0, "virt_addr left for the driver");
}

/* initdata.py:98 -- mcc_cnt is the only chip-dependent value. */
static void test_mcache_scales_with_die_count(void)
{
    struct ntasi_agx_iomap_entry e[NTASI_AGX_IOMAP_MAX_ENTRIES];
    uint32_t count;

    memset(e, 0, sizeof(e));
    count = build_j414s(e, NTASI_AGX_IOMAP_MAX_ENTRIES);
    check(count == 0x19u, "count for T6020");
    check(e[11].phys_addr == 0x200000000ull, "MCache base");
    check(e[11].size == 4u * 0xd8000u, "T6020 MCache spans 4 banks");
    check(e[11].range_size == 0xd8000u, "MCache range_size is one bank");
    check(e[11].readwrite == 1, "MCache is RW");
    check(e[11].bank_count == 4u && e[11].bank_stride == 0x1000000ull,
          "T6020 MCache is 4 physical banks 16 MiB apart (Asahi "
          "t602x.rs:24-31), not one contiguous run");

    memset(e, 0, sizeof(e));
    check(ntasi_agx_iomap_build(0x6021u, J414S_FW_MAJOR, J414S_FW_MINOR, e,
                                NTASI_AGX_IOMAP_MAX_ENTRIES,
                                &count) == NTASI_AGX_IOMAP_OK,
          "T6021 builds");
    check(e[11].size == 8u * 0xd8000u, "T6021 MCache spans 8 banks");
    check(e[11].range_size == 0xd8000u, "T6021 range_size unchanged");
    check(e[11].bank_count == 8u, "T6021 MCache has 8 physical banks");
    check(e[7].phys_addr == 0x28e478000ull,
          "T6021 keeps the 0x28e478000 temp sensor block");

    memset(e, 0, sizeof(e));
    check(ntasi_agx_iomap_build(0x6000u, J414S_FW_MAJOR, J414S_FW_MINOR, e,
                                NTASI_AGX_IOMAP_MAX_ENTRIES,
                                &count) == NTASI_AGX_IOMAP_OK,
          "T6000 builds");
    check(e[7].phys_addr == 0x28e488000ull && e[7].readwrite == 0 && e[7].present,
          "slot 7 AnalogTempSensorControllerRegs (T6000) uses 0x28e488000");
    check(e[11].size == 4u * 0xd8000u && e[11].bank_count == 4u,
          "T6000 MCache spans 4 physical banks");
    check(!e[15].present, "T6000 omits die-1 NIA idle block");

    memset(e, 0, sizeof(e));
    check(ntasi_agx_iomap_build(0x6001u, J414S_FW_MAJOR, J414S_FW_MINOR, e,
                                NTASI_AGX_IOMAP_MAX_ENTRIES,
                                &count) == NTASI_AGX_IOMAP_OK,
          "T6001 builds");
    check(e[7].phys_addr == 0x28e494000ull,
          "T6001 keeps 0x28e494000 temp sensor block");

    memset(e, 0, sizeof(e));
    check(ntasi_agx_iomap_build(0x6022u, J414S_FW_MAJOR, J414S_FW_MINOR, e,
                                NTASI_AGX_IOMAP_MAX_ENTRIES,
                                &count) == NTASI_AGX_IOMAP_OK,
          "T6022 builds");
    check(e[11].size == 16u * 0xd8000u, "T6022 MCache spans 16 banks");

    /* Nothing else may move when the die count changes. */
    check(e[0].phys_addr == 0x404d00000ull, "Fender unaffected by die count");
    check(e[21].phys_addr == 0x404eac000ull, "slot 21 unaffected");
}

/* fw/agx/initdata.py:1067-1070 */
static void test_entry_count_version_ladder(void)
{
    uint32_t count = 0;

    check(ntasi_agx_iomap_entry_count(12u, 3u, &count) ==
                  NTASI_AGX_IOMAP_OK && count == 0x14u,
          "12.3 -> 0x14 entries");
    check(ntasi_agx_iomap_entry_count(13u, 0u, &count) ==
                  NTASI_AGX_IOMAP_OK && count == 0x17u,
          "13.0 -> 0x17 entries");
    check(ntasi_agx_iomap_entry_count(13u, 3u, &count) ==
                  NTASI_AGX_IOMAP_OK && count == 0x18u,
          "13.3 -> 0x18 entries");
    check(ntasi_agx_iomap_entry_count(13u, 5u, &count) ==
                  NTASI_AGX_IOMAP_OK && count == 0x19u,
          "13.5 -> 0x19 entries");
}

static void test_fails_closed(void)
{
    struct ntasi_agx_iomap_entry e[NTASI_AGX_IOMAP_MAX_ENTRIES];
    uint32_t count = 0xdeadbeefu;

    /* Unknown chip: G13/M1 and G14 non-X are NOT this table. */
    check(ntasi_agx_iomap_build(0x8103u, 13u, 5u, e,
                                NTASI_AGX_IOMAP_MAX_ENTRIES, &count) ==
              NTASI_AGX_IOMAP_ERR_CHIP,
          "T8103 rejected -- different table");
    check(count == 0, "count zeroed on chip rejection");

    check(ntasi_agx_iomap_build(0x6000u, 13u, 5u, e,
                                NTASI_AGX_IOMAP_MAX_ENTRIES, &count) ==
              NTASI_AGX_IOMAP_OK &&
              count == 0x19u,
          "T6000 uses the T600x table at V13.5's 0x19 entries");
    check(e[7].present && e[7].phys_addr == 0x28e488000ull &&
              e[11].bank_count == 4u &&
              e[11].size == 4u * 0xd8000u &&
              !e[15].present,
          "T6000 ATS/MCache topology and single-die NIA slot");

    /* Firmware outside the verified matrix. */
    check(ntasi_agx_iomap_build(J414S_CHIP, 14u, 0u, e,
                                NTASI_AGX_IOMAP_MAX_ENTRIES, &count) ==
              NTASI_AGX_IOMAP_ERR_FIRMWARE,
          "firmware 14.0 rejected rather than guessed");
    check(ntasi_agx_iomap_build(J414S_CHIP, 13u, 9u, e,
                                NTASI_AGX_IOMAP_MAX_ENTRIES, &count) ==
              NTASI_AGX_IOMAP_ERR_FIRMWARE,
          "firmware 13.9 rejected");
    check(ntasi_agx_iomap_build(J414S_CHIP, 11u, 0u, e,
                                NTASI_AGX_IOMAP_MAX_ENTRIES, &count) ==
              NTASI_AGX_IOMAP_ERR_FIRMWARE,
          "firmware 11.0 rejected");

    /* Too small a buffer must not partially fill. */
    check(ntasi_agx_iomap_build(J414S_CHIP, 13u, 5u, e, 10, &count) ==
              NTASI_AGX_IOMAP_ERR_CAPACITY,
          "capacity shortfall rejected");
    check(count == 0, "count zeroed on capacity rejection");

    /* NULL handling. */
    check(ntasi_agx_iomap_build(J414S_CHIP, 13u, 5u, NULL,
                                NTASI_AGX_IOMAP_MAX_ENTRIES, &count) ==
              NTASI_AGX_IOMAP_ERR_ARGUMENT,
          "NULL output rejected");
    check(ntasi_agx_iomap_build(J414S_CHIP, 13u, 5u, e,
                                NTASI_AGX_IOMAP_MAX_ENTRIES, NULL) ==
              NTASI_AGX_IOMAP_ERR_ARGUMENT,
          "NULL count rejected");
    check(ntasi_agx_iomap_entry_count(13u, 5u, NULL) ==
              NTASI_AGX_IOMAP_ERR_ARGUMENT,
          "NULL count pointer rejected");
}

/* m1n1 agx/initdata.py:10-14 */
static void test_map_request_alignment(void)
{
    struct ntasi_agx_iomap_entry entry;
    uint64_t phys = 0, size = 0, off = 0;

    memset(&entry, 0, sizeof(entry));
    entry.present = true;

    /* Already 16 KiB aligned: identity, no offset. */
    entry.phys_addr = 0x404000000ull;
    entry.size = 0x20000u;
    check(ntasi_agx_iomap_map_request(&entry, &phys, &size, &off) ==
              NTASI_AGX_IOMAP_OK,
          "aligned entry accepted");
    check(phys == 0x404000000ull && size == 0x20000ull && off == 0,
          "aligned entry maps identically");

    /*
     * Unaligned base: m1n1 backs the mapping up to the page boundary and
     * extends the length by the same amount, then hands firmware
     * (allocated_va + off). 0x28e106000 is 0x2000 into its 16 KiB page.
     */
    entry.phys_addr = 0x28e106000ull;
    entry.size = 0x4000u;
    check(ntasi_agx_iomap_map_request(&entry, &phys, &size, &off) ==
              NTASI_AGX_IOMAP_OK,
          "unaligned entry accepted");
    check(off == 0x2000ull, "offset within the page recovered");
    check(phys == 0x28e104000ull, "mapping backed up to the page boundary");
    check(size == 0x8000ull,
          "mapped length covers offset+size rounded to whole pages");
    check(phys + size >= entry.phys_addr + entry.size,
          "mapping covers the whole requested range");
    check((phys & (NTASI_AGX_IOMAP_PAGE_SIZE - 1u)) == 0,
          "mapping base is page aligned");
    check((size & (NTASI_AGX_IOMAP_PAGE_SIZE - 1u)) == 0,
          "mapped length is a whole number of pages");

    /* A banked entry has no single contiguous mapping; the whole-entry
     * helper must refuse it rather than invent the m1n1-python contiguous
     * layout that points banks 1..n at the wrong registers. */
    entry.phys_addr = 0x200000000ull;
    entry.size = 4u * 0xd8000u;
    entry.range_size = 0xd8000u;
    entry.bank_count = 4u;
    entry.bank_stride = 0x1000000ull;
    check(ntasi_agx_iomap_map_request(&entry, &phys, &size, &off) ==
              NTASI_AGX_IOMAP_ERR_ARGUMENT,
          "banked entry refused by the whole-entry helper");

    /* Absent entries are never mapped. */
    memset(&entry, 0, sizeof(entry));
    check(ntasi_agx_iomap_map_request(&entry, &phys, &size, &off) ==
              NTASI_AGX_IOMAP_ERR_ARGUMENT,
          "absent entry refuses to produce a mapping");
    check(phys == 0 && size == 0 && off == 0,
          "outputs zeroed when refusing");
}

/* Asahi gpu.rs:965-983: bank i of the MCache maps phys base + i * stride
 * at VA base + i * bank size, so the banks are VA-consecutive while the
 * physical banks are 16 MiB apart. */
static void test_bank_requests(void)
{
    struct ntasi_agx_iomap_entry e[NTASI_AGX_IOMAP_MAX_ENTRIES];
    uint64_t phys = 0, size = 0, off = 0;
    uint64_t span = 0;
    uint32_t count;

    memset(e, 0, sizeof(e));
    count = build_j414s(e, NTASI_AGX_IOMAP_MAX_ENTRIES);
    check(count == 0x19u, "table for bank tests");

    for (uint32_t bank = 0; bank < 4u; bank++) {
        check(ntasi_agx_iomap_bank_request(&e[11], bank, &phys, &size,
                                           &off) == NTASI_AGX_IOMAP_OK,
              "MCache bank request accepted");
        check(phys == 0x200000000ull + (uint64_t)bank * 0x1000000ull,
              "MCache bank phys at 16 MiB stride");
        check(size == 0xd8000ull, "MCache bank maps one bank");
        check(off == (uint64_t)bank * 0xd8000ull,
              "MCache bank lands VA-consecutively");
    }
    check(ntasi_agx_iomap_bank_request(&e[11], 4u, &phys, &size, &off) ==
              NTASI_AGX_IOMAP_ERR_ARGUMENT,
          "bank index past bank_count refused");

    /* A single-bank entry's bank 0 is exactly the whole-entry request,
     * including the unaligned-base case. */
    check(ntasi_agx_iomap_bank_request(&e[2], 0, &phys, &size, &off) ==
              NTASI_AGX_IOMAP_OK,
          "AICSWInt bank 0 accepted");
    check(phys == 0x28e104000ull && size == 0x8000ull && off == 0x2000ull,
          "AICSWInt bank 0 equals the whole-entry request");

    check(ntasi_agx_iomap_va_span(&e[11], &span) == NTASI_AGX_IOMAP_OK &&
              span == 0x360000ull,
          "MCache VA span is 4 banks");
    check(ntasi_agx_iomap_va_span(&e[2], &span) == NTASI_AGX_IOMAP_OK &&
              span == 0x8000ull,
          "AICSWInt VA span includes the alignment page");
    check(ntasi_agx_iomap_va_span(&e[4], &span) ==
              NTASI_AGX_IOMAP_ERR_ARGUMENT,
          "absent entry has no VA span");
}

/*
 * The blob accessors. A synthetic 0x1884-byte HwDataB with the m1n1-built
 * anchor pattern: zeros everywhere the builder leaves zeros, chip_id at
 * +0x968. See the header's derivation comment.
 */
static void make_blob(uint8_t *blob, uint32_t chip_id)
{
    memset(blob, 0, NTASI_AGX_HWDATA_B_G14X_V13_5_SIZE);
    blob[NTASI_AGX_HWDATA_B_G14X_V13_5_CHIP_ID_OFF + 0] =
        (uint8_t)(chip_id & 0xffu);
    blob[NTASI_AGX_HWDATA_B_G14X_V13_5_CHIP_ID_OFF + 1] =
        (uint8_t)((chip_id >> 8) & 0xffu);
    /* base_clock_khz = 24000 = 0x5dc0 */
    blob[NTASI_AGX_HWDATA_B_G14X_V13_5_BASE_CLOCK_KHZ_OFF + 0] = 0xc0;
    blob[NTASI_AGX_HWDATA_B_G14X_V13_5_BASE_CLOCK_KHZ_OFF + 1] = 0x5d;
}

static void test_blob_precheck(void)
{
    uint8_t blob[NTASI_AGX_HWDATA_B_G14X_V13_5_SIZE];
    uint32_t observed = 0xffffffffu;
    uint32_t nonzero = 0xffffffffu;

    make_blob(blob, 0x6020u);
    check(ntasi_agx_iomap_blob_precheck(blob, sizeof(blob), 0x6020u,
                                        &observed, &nonzero) ==
              NTASI_AGX_IOMAP_OK,
          "clean blob passes precheck");
    check(observed == 0x6020u && nonzero == 0,
          "precheck reports the measured anchor and a zero window");

    /* Wrong anchor: the derived offsets do not describe this blob. */
    make_blob(blob, 0x6021u);
    check(ntasi_agx_iomap_blob_precheck(blob, sizeof(blob), 0x6020u,
                                        &observed, &nonzero) ==
              NTASI_AGX_IOMAP_ERR_BLOB_ANCHOR,
          "wrong chip anchor refused");
    check(observed == 0x6021u, "observed anchor still reported");

    /* A nonzero byte anywhere in [0x640,0x968) is a refusal: either the
     * layout is wrong or someone already wrote here. */
    make_blob(blob, 0x6020u);
    blob[NTASI_AGX_HWDATA_B_G14X_V13_5_SGX_SRAM_PTR_OFF + 3] = 1u;
    check(ntasi_agx_iomap_blob_precheck(blob, sizeof(blob), 0x6020u,
                                        &observed, &nonzero) ==
              NTASI_AGX_IOMAP_ERR_BLOB_NOT_EMPTY,
          "nonzero window refused");
    check(nonzero == 1u, "nonzero byte count reported");

    check(ntasi_agx_iomap_blob_precheck(blob, 0x100u, 0x6020u, &observed,
                                        &nonzero) ==
              NTASI_AGX_IOMAP_ERR_BLOB_LENGTH,
          "short blob refused");
    check(ntasi_agx_iomap_blob_precheck(NULL, sizeof(blob), 0x6020u,
                                        &observed, &nonzero) ==
              NTASI_AGX_IOMAP_ERR_ARGUMENT,
          "NULL blob refused");
}

static void test_blob_write(void)
{
    uint8_t blob[NTASI_AGX_HWDATA_B_G14X_V13_5_SIZE];
    struct ntasi_agx_iomap_entry e[NTASI_AGX_IOMAP_MAX_ENTRIES];
    uint32_t count;
    uint64_t va = NTASI_AGX_IOMAP_IOVA_MMIO_START;

    memset(e, 0, sizeof(e));
    count = build_j414s(e, NTASI_AGX_IOMAP_MAX_ENTRIES);
    check(count == NTASI_AGX_IOMAP_MAX_ENTRIES, "full table for write test");

    make_blob(blob, 0x6020u);

    /* Present entries without a VA must be refused BEFORE any byte lands. */
    check(ntasi_agx_iomap_blob_write(blob, sizeof(blob), e, count) ==
              NTASI_AGX_IOMAP_ERR_ARGUMENT,
          "write without virt_addr refused");
    check(ntasi_agx_iomap_blob_precheck(blob, sizeof(blob), 0x6020u, NULL,
                                        NULL) == NTASI_AGX_IOMAP_OK,
          "refused write left the blob untouched");

    for (uint32_t i = 0; i < count; i++) {
        if (e[i].present) {
            e[i].virt_addr = va;
            va += 0x100000u;
        }
    }
    check(ntasi_agx_iomap_blob_write(blob, sizeof(blob), e, count) ==
              NTASI_AGX_IOMAP_OK,
          "write with VAs accepted");

    /* Slot 0 (Fender), byte-exact little-endian wire check. */
    {
        const uint8_t *slot =
            blob + NTASI_AGX_HWDATA_B_G14X_V13_5_IO_MAPPINGS_OFF;

        check(slot[0] == 0x00 && slot[1] == 0x00 && slot[2] == 0xd0 &&
                  slot[3] == 0x04 && slot[4] == 0x04 && slot[5] == 0x00 &&
                  slot[6] == 0x00 && slot[7] == 0x00,
              "slot 0 phys 0x404d00000 LE");
        check(slot[16] == 0x00 && slot[17] == 0x40 && slot[18] == 0x14 &&
                  slot[19] == 0x00,
              "slot 0 total_size 0x144000 LE");
        check(slot[24] == 0x01, "slot 0 readwrite");
    }
    /* Slot 4 (absent) stays all-zero. */
    {
        const uint8_t *slot =
            blob + NTASI_AGX_HWDATA_B_G14X_V13_5_IO_MAPPINGS_OFF +
            4u * NTASI_AGX_IOMAP_WIRE_SIZE;
        bool zero = true;

        for (uint32_t i = 0; i < NTASI_AGX_IOMAP_WIRE_SIZE; i++)
            if (slot[i] != 0)
                zero = false;
        check(zero, "absent slot emitted as 32 zero bytes");
    }
    /* Nothing outside [0x640,0x960) moved: chip anchor intact. */
    check(blob[NTASI_AGX_HWDATA_B_G14X_V13_5_CHIP_ID_OFF] == 0x20 &&
              blob[NTASI_AGX_HWDATA_B_G14X_V13_5_CHIP_ID_OFF + 1] == 0x60,
          "chip anchor untouched by the write");

    check(ntasi_agx_iomap_blob_write_sram_ptr(
              blob, sizeof(blob), 0xffffffaf12340000ull) ==
              NTASI_AGX_IOMAP_OK,
          "sram ptr write accepted");
    {
        const uint8_t *p =
            blob + NTASI_AGX_HWDATA_B_G14X_V13_5_SGX_SRAM_PTR_OFF;

        check(p[0] == 0x00 && p[1] == 0x00 && p[2] == 0x34 && p[3] == 0x12 &&
                  p[4] == 0xaf && p[5] == 0xff && p[6] == 0xff &&
                  p[7] == 0xff,
              "sgx_sram_ptr LE bytes");
    }

    /* A wrong count is a different firmware layout, never a partial write. */
    check(ntasi_agx_iomap_blob_write(blob, sizeof(blob), e, 0x18u) ==
              NTASI_AGX_IOMAP_ERR_ARGUMENT,
          "count != 0x19 refused");
}

/*
 * Every present entry in the real table must survive the alignment helper and
 * stay inside MMIO space -- nothing here may ever name DRAM. This is the
 * property that distinguishes these mappings from the hw_data_a, hw_data_b
 * and globals regions that got NTAS0023 blocked in the first place.
 */
static void test_no_entry_names_dram(void)
{
    struct ntasi_agx_iomap_entry e[NTASI_AGX_IOMAP_MAX_ENTRIES];
    uint32_t count;

    memset(e, 0, sizeof(e));
    count = build_j414s(e, NTASI_AGX_IOMAP_MAX_ENTRIES);

    for (uint32_t i = 0; i < count; i++) {
        if (!e[i].present)
            continue;

        for (uint32_t bank = 0; bank < e[i].bank_count; bank++) {
            uint64_t phys = 0, size = 0, off = 0;

            check(ntasi_agx_iomap_bank_request(&e[i], bank, &phys, &size,
                                               &off) == NTASI_AGX_IOMAP_OK,
                  "present bank yields a mapping request");
            /* T6020 DRAM starts at 0x10_0000_0000; all MMIO is below it. */
            check(phys + size <= 0x1000000000ull,
                  "bank stays below the DRAM window");
        }
        check(e[i].size > 0, "present entry has a non-zero size");
        check(e[i].range_size > 0, "present entry has a non-zero range_size");
        check(e[i].readwrite <= 1, "readwrite is 0 or 1");
    }
}

static void test_status_names(void)
{
    check(strcmp(ntasi_agx_iomap_status_name(NTASI_AGX_IOMAP_OK), "ok") == 0,
          "ok name");
    check(strcmp(ntasi_agx_iomap_status_name(NTASI_AGX_IOMAP_ERR_CHIP),
                 "unsupported-chip") == 0,
          "chip error name");
    check(ntasi_agx_iomap_status_name((enum ntasi_agx_iomap_status)999) !=
              NULL,
          "unknown status still names something");
}

int main(void)
{
    test_t6020_table_matches_m1n1();
    test_mcache_scales_with_die_count();
    test_entry_count_version_ladder();
    test_fails_closed();
    test_map_request_alignment();
    test_bank_requests();
    test_no_entry_names_dram();
    test_blob_precheck();
    test_blob_write();
    test_status_names();

    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("agx-hwdata-iomap-core: all checks passed\n");
    return 0;
}
