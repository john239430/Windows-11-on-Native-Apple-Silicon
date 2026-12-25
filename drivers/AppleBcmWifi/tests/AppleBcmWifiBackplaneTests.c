/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifiCore.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

/* Address descriptor bit layout, cited from brcmfmac chip.c:56-72
 * (DMP_SLAVE_*): VALID|ADDRESS == 0x5 in the low nibble, SIZE_TYPE at
 * bits[5:4] (4K==0, 8K==1, 16K==2, explicit-size-descriptor==3), TYPE at
 * bits[7:6] (SLAVE==0, BRIDGE==1, SWRAP==2, MWRAP==3), PORT at bits[11:8],
 * ADDR_BASE at bits[31:12]. */
static uint32_t
SlaveAddressDescriptor(uint32_t address, uint32_t port)
{
    return (address & 0xfffff000u) | ((port & 0xfu) << 8) | 0x5u;
}

static uint32_t
AddressDescriptor(uint32_t address, uint32_t port, uint32_t type,
                  uint32_t size_type)
{
    return (address & 0xfffff000u) | ((port & 0xfu) << 8) |
           ((type & 0x3u) << 6) | ((size_type & 0x3u) << 4) | 0x5u;
}

/* DMP_DESC_MASTER_PORT == 0x3 (chip.c:31), port number at bits[7:4]. */
static uint32_t
MasterPortDescriptor(uint32_t port)
{
    return ((port & 0xfu) << 4) | 0x3u;
}

static uint32_t
ComponentIdentifierA(uint32_t manuf, uint32_t id)
{
    return ((manuf & 0xfffu) << 20) | ((id & 0xfffu) << 8) | 0x1u;
}

static uint32_t
ComponentIdentifierB(uint32_t nmp, uint32_t nsp, uint32_t nmw, uint32_t nsw,
                     uint32_t rev)
{
    return ((rev & 0xffu) << 24) | ((nsw & 0x1fu) << 19) |
           ((nmw & 0x1fu) << 14) | ((nsp & 0x1fu) << 9) |
           ((nmp & 0x1fu) << 4) | 0x1u;
}

static void
TestThreeCoreTable(void)
{
    uint32_t erom[16];
    size_t n = 0;
    struct apple_bcm_wifi_erom_result result;
    struct apple_bcm_wifi_core_info info;

    /*
     * Every core here carries a wrapper. brcmf_chip_dmp_erom_scan() drops a
     * component with `nmw + nsw == 0` unless it is BCMA_CORE_PMU or
     * BCMA_CORE_GCI (chip.c:940-943), and m1n1's observed BCM4388 map agrees:
     * cc, pcie2, arm_ca7 and all three 80211 cores have wrappers, and only
     * gci and pmu do not (trace_wlan.py:463-473).
     */
    /* ChipCommon: 1 slave port, 1 slave wrapper. */
    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM,
                                     APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON);
    erom[n++] = ComponentIdentifierB(0, 1, 0, 1, 0);
    erom[n++] = SlaveAddressDescriptor(0x18000000u, 0);
    erom[n++] = AddressDescriptor(0x18100000u, 0, 2, 0); /* SWRAP */

    /* PCIe2: 1 slave port, 1 slave wrapper. */
    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM,
                                     APPLE_BCM_WIFI_CORE_ID_PCIE2);
    erom[n++] = ComponentIdentifierB(0, 1, 0, 1, 3);
    erom[n++] = SlaveAddressDescriptor(0x18002000u, 0);
    erom[n++] = (0x18102000u & 0xfffff000u) | 0x80u | 0x5u; /* SWRAP type */

    /* D11: 1 slave port, 1 slave wrapper, revision 5. */
    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM,
                                     APPLE_BCM_WIFI_CORE_ID_D11);
    erom[n++] = ComponentIdentifierB(0, 1, 0, 1, 5);
    erom[n++] = SlaveAddressDescriptor(0x18001000u, 0);
    erom[n++] = AddressDescriptor(0x18101000u, 0, 2, 0); /* SWRAP */

    erom[n++] = 0x0000000eu | 0x1u; /* END */

    CHECK(AppleBcmWifiEromWalk(erom, n, &result) == 1, "erom walk succeeds");
    CHECK(result.core_count == 3, "erom finds three cores");
    CHECK(result.truncated == 0, "not truncated");

    CHECK(AppleBcmWifiEromFindCore(&result, APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON,
                                   &info) == 1 &&
              info.base_address == 0x18000000u,
          "ChipCommon found at expected base");
    CHECK(AppleBcmWifiEromFindCore(&result, APPLE_BCM_WIFI_CORE_ID_PCIE2,
                                   &info) == 1 &&
              info.base_address == 0x18002000u &&
              info.wrapper_address == 0x18102000u,
          "PCIe2 found with its slave wrapper address");
    CHECK(AppleBcmWifiEromFindCore(&result, APPLE_BCM_WIFI_CORE_ID_D11,
                                   &info) == 1 &&
              info.base_address == 0x18001000u && info.revision == 5,
          "D11 found with the correct revision");
    CHECK(AppleBcmWifiEromFindCore(&result, APPLE_BCM_WIFI_CORE_ID_ARM_CA7,
                                   &info) == 0,
          "a core absent from the table is not found");
}

static void
TestEmptyTable(void)
{
    uint32_t erom[1];
    struct apple_bcm_wifi_erom_result result;

    erom[0] = 0x0000000eu | 0x1u; /* END immediately */
    CHECK(AppleBcmWifiEromWalk(erom, 1, &result) == 1,
          "an immediate END tag is a valid (empty) table");
    CHECK(result.core_count == 0, "no cores in an empty table");
}

static void
TestMalformedTableFailsClosed(void)
{
    uint32_t erom[4];
    struct apple_bcm_wifi_erom_result result;

    /*
     * A word whose low nibble is 0xF is an end-of-table descriptor as far as
     * brcmf_chip_dmp_get_desc() is concerned (chip.c:32, DMP_DESC_EOT), so
     * garbage like this terminates the table with zero cores rather than
     * being rejected outright. The fail-closed decision belongs to the
     * caller, which is what brcmf_chip_cores_check() does (chip.c:556-559)
     * and what AppleBcmWifiHwIdentify() now does -- it refuses when the cores
     * it needs are absent, naming which one.
     */
    erom[0] = 0xdeadbeefu;
    CHECK(AppleBcmWifiEromWalk(erom, 1, &result) == 1,
          "a low-nibble-0xF word terminates the table");
    CHECK(result.core_count == 0, "...and yields no cores for the caller");

    /* Running off the end of the snapshot is reported, not hidden. */
    erom[0] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM,
                                   APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON);
    erom[1] = ComponentIdentifierB(0, 1, 0, 1, 75);
    erom[2] = SlaveAddressDescriptor(0x18000000u, 0);
    erom[3] = AddressDescriptor(0x18100000u, 0, 2, 0);
    CHECK(AppleBcmWifiEromWalk(erom, 4, &result) == 0,
          "a table with no end-of-table descriptor is not reported clean");
    CHECK(result.words_exhausted == 1, "...and says the snapshot ran out");

    CHECK(AppleBcmWifiEromWalk(NULL, 4, &result) == 0, "NULL erom rejected");
}

/*
 * REGRESSION: the exact defect that produced stage 5 / 0xC0000182 on J414s.
 *
 * A component with more than one slave port carries its slave-wrapper
 * descriptor on a port index other than 0. bcma copes with an explicit fudge
 * (`u8 hack = (ports[1] == 1) ? 0 : 1;`, linux/drivers/bcma/scan.c:404) which
 * the previous port of that algorithm omitted, so the SWRAP descriptor was
 * left unconsumed, the next iteration read it where a component identifier
 * was expected, and the whole walk returned "malformed" -- after ChipCommon
 * had already been read correctly at SI_ENUM_BASE, which is exactly the
 * measured signature.
 *
 * brcmf_chip_dmp_get_regaddr() (chip.c:833-897) never matches on port
 * indices at all, so the shape parses.
 */
static void
TestMultiSlavePortComponent(void)
{
    uint32_t erom[32];
    size_t n = 0;
    struct apple_bcm_wifi_erom_result result;
    struct apple_bcm_wifi_core_info info;

    /* ChipCommon with TWO slave ports; the slave wrapper is on port 1. */
    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM,
                                     APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON);
    erom[n++] = ComponentIdentifierB(0, 2, 0, 1, 75);
    erom[n++] = AddressDescriptor(0x18000000u, 0, 0, 0);
    erom[n++] = AddressDescriptor(0x18030000u, 1, 0, 0);
    erom[n++] = AddressDescriptor(0x18100000u, 1, 2, 0);

    /* PCIe2: one master port, one master wrapper (m1n1 rev 74). */
    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM,
                                     APPLE_BCM_WIFI_CORE_ID_PCIE2);
    erom[n++] = ComponentIdentifierB(1, 1, 1, 0, 74);
    erom[n++] = MasterPortDescriptor(0);
    erom[n++] = AddressDescriptor(0x18001000u, 0, 0, 0);
    erom[n++] = AddressDescriptor(0x18101000u, 0, 3, 0);

    /* ARM CA7 (m1n1 rev 11 at 0x18020000 / wrapper 0x18120000). */
    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM,
                                     APPLE_BCM_WIFI_CORE_ID_ARM_CA7);
    erom[n++] = ComponentIdentifierB(1, 1, 1, 0, 11);
    erom[n++] = MasterPortDescriptor(0);
    erom[n++] = AddressDescriptor(0x18020000u, 0, 0, 0);
    erom[n++] = AddressDescriptor(0x18120000u, 0, 3, 0);

    erom[n++] = 0x0000000fu; /* END */

    CHECK(AppleBcmWifiEromWalk(erom, n, &result) == 1,
          "a multi-slave-port component does not derail the walk");
    CHECK(result.malformed == 0, "...and is not reported malformed");
    CHECK(result.core_count == 3, "...and all three cores are found");
    CHECK(AppleBcmWifiEromFindCore(&result, APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON,
                                   &info) == 1 &&
              info.base_address == 0x18000000u &&
              info.wrapper_address == 0x18100000u,
          "ChipCommon keeps its port-0 base and its port-1 slave wrapper");
    CHECK(AppleBcmWifiEromFindCore(&result, APPLE_BCM_WIFI_CORE_ID_PCIE2,
                                   &info) == 1 &&
              info.base_address == 0x18001000u && info.revision == 74,
          "PCIe2 is found with the revision that selects the 64-bit layout");
    CHECK(AppleBcmWifiEromFindCore(&result, APPLE_BCM_WIFI_CORE_ID_ARM_CA7,
                                   &info) == 1 &&
              info.wrapper_address == 0x18120000u,
          "the ARM CA7 wrapper address survives");
}

/*
 * m1n1 observed eight BCM4388 components with base 0x00000000 and a wrapper
 * (trace_wlan.py:469,471,474-479), plus gci/pmu with a base and NO wrapper
 * (trace_wlan.py:472-473). Both shapes exist only because brcmfmac's scanner
 * keeps them: get_regaddr() may return with regbase still 0, and the
 * `nmw + nsw == 0` filter exempts exactly BCMA_CORE_PMU and BCMA_CORE_GCI
 * (chip.c:940-943). The old walk dropped the first shape entirely.
 */
static void
TestWrapperOnlyAndWrapperlessCores(void)
{
    uint32_t erom[32];
    size_t n = 0;
    struct apple_bcm_wifi_erom_result result;
    struct apple_bcm_wifi_core_info info;

    /* A master-only core: one master port, one master wrapper, no slave. */
    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM, 0x850u);
    erom[n++] = ComponentIdentifierB(1, 0, 1, 0, 1);
    erom[n++] = MasterPortDescriptor(0);
    erom[n++] = AddressDescriptor(0x1812c000u, 0, 3, 0);

    /* GCI: a base, no wrapper at all -- kept only by the explicit exemption. */
    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM,
                                     APPLE_BCM_WIFI_CORE_ID_GCI);
    erom[n++] = ComponentIdentifierB(0, 1, 0, 0, 27);
    erom[n++] = AddressDescriptor(0x18010000u, 0, 0, 0);

    /* An ordinary core with neither wrapper, which IS dropped. */
    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM, 0x367u);
    erom[n++] = ComponentIdentifierB(0, 1, 0, 0, 0);
    erom[n++] = AddressDescriptor(0x18050000u, 0, 0, 0);

    erom[n++] = 0x0000000fu; /* END */

    CHECK(AppleBcmWifiEromWalk(erom, n, &result) == 1, "walk succeeds");
    CHECK(result.core_count == 2, "the wrapper-less non-GCI core is dropped");
    CHECK(AppleBcmWifiEromFindCore(&result, 0x850u, &info) == 1 &&
              info.base_address == 0x00000000u &&
              info.wrapper_address == 0x1812c000u,
          "a master-only core is kept with base 0 and its wrapper");
    CHECK(AppleBcmWifiEromFindCore(&result, APPLE_BCM_WIFI_CORE_ID_GCI,
                                   &info) == 1 &&
              info.base_address == 0x18010000u &&
              info.wrapper_address == 0x00000000u,
          "GCI is kept despite having no wrapper");
    CHECK(AppleBcmWifiEromFindCore(&result, 0x367u, &info) == 0,
          "a wrapper-less core outside the PMU/GCI exemption is not kept");
}

/* An explicit size descriptor and a 16K region must be stepped over, not
 * mistaken for the next descriptor (chip.c:875-887). */
static void
TestSizeDescriptorsAreSkipped(void)
{
    uint32_t erom[24];
    size_t n = 0;
    struct apple_bcm_wifi_erom_result result;
    struct apple_bcm_wifi_core_info info;

    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM,
                                     APPLE_BCM_WIFI_CORE_ID_PCIE2);
    erom[n++] = ComponentIdentifierB(1, 2, 1, 0, 74);
    erom[n++] = MasterPortDescriptor(0);
    /* A 16K slave region: brcmfmac ignores it for regbase selection. */
    erom[n++] = AddressDescriptor(0x18060000u, 0, 0, 2);
    /* A slave region with an explicit size descriptor following it. */
    erom[n++] = AddressDescriptor(0x18070000u, 1, 0, 3);
    erom[n++] = 0x00001000u; /* the size word, SG32 clear */
    /* The real 4K register page. */
    erom[n++] = AddressDescriptor(0x18001000u, 1, 0, 0);
    erom[n++] = AddressDescriptor(0x18101000u, 0, 3, 0);
    erom[n++] = 0x0000000fu; /* END */

    CHECK(AppleBcmWifiEromWalk(erom, n, &result) == 1, "walk succeeds");
    CHECK(AppleBcmWifiEromFindCore(&result, APPLE_BCM_WIFI_CORE_ID_PCIE2,
                                   &info) == 1 &&
              info.base_address == 0x18001000u &&
              info.wrapper_address == 0x18101000u,
          "the 4K page wins over the 16K and explicit-size regions");

    /*
     * 0.28.0.0: the SAME table, the SAME walk result, plus the regions that
     * brcmf_chip_dmp_get_regaddr() discards. The two CHECKs above are the
     * regression guard -- if the capture ever perturbs the walk, they fail
     * before anything reaches the hardware.
     */
    CHECK(result.region_count == 4,
          "all four address descriptors are captured, not just the 4K page");
    CHECK(result.regions_truncated == 0, "four regions do not overflow");
    CHECK(result.regions[0].base == 0x18060000u &&
              result.regions[0].size == 0x4000u &&
              result.regions[0].size_type == 2u,
          "the 16K region is captured with a decoded 16 KiB size");
    CHECK(result.regions[1].base == 0x18070000u &&
              result.regions[1].size == 0x1000u &&
              result.regions[1].size_descriptor == 0x00001000u,
          "the explicit-size region keeps BOTH its decoded size and its raw "
          "size descriptor");
    CHECK(result.regions[2].base == 0x18001000u &&
              result.regions[2].size == 0x1000u,
          "the 4K register page is captured too");
    CHECK(result.regions[3].base == 0x18101000u &&
              result.regions[3].slave_type == 3u,
          "the wrapper region is captured and typed as a wrapper");
    CHECK(result.regions[0].core_id == APPLE_BCM_WIFI_CORE_ID_PCIE2,
          "every region is attributed to its owning core");
}

/*
 * THE QUESTION 0.28.0.0 EXISTS TO ANSWER, on a table shaped like the one the
 * BCM4388 is expected to publish: the sys_mem core with its 4 KiB register
 * block at 0x18024000 AND a 2.875 MiB SRAM slave region at backplane
 * 0x200000. brcmfmac keeps only the first and this driver now keeps both.
 */
static void
TestSysMemSramRegionIsFound(void)
{
    uint32_t erom[24];
    size_t n = 0;
    struct apple_bcm_wifi_erom_result result;
    struct apple_bcm_wifi_core_info info;
    struct apple_bcm_wifi_erom_region region;

    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM,
                                     APPLE_BCM_WIFI_CORE_ID_SYS_MEM);
    erom[n++] = ComponentIdentifierB(1, 2, 1, 0, 12);
    erom[n++] = MasterPortDescriptor(0);
    /* The RAM aperture: an explicit-size slave region, 0x2e0000 bytes. */
    erom[n++] = AddressDescriptor(0x00200000u, 0, 0, 3);
    erom[n++] = 0x002e0000u;
    /* The 4 KiB register block m1n1 records at trace_wlan.py:470. */
    erom[n++] = AddressDescriptor(0x18024000u, 1, 0, 0);
    erom[n++] = AddressDescriptor(0x18124000u, 0, 3, 0);
    erom[n++] = 0x0000000fu; /* END */

    CHECK(AppleBcmWifiEromWalk(erom, n, &result) == 1, "walk succeeds");
    /* THE UNCHANGED-BEHAVIOUR GUARD: the bring-up path must still see the
     * register block and nothing else, exactly as it did before. */
    CHECK(AppleBcmWifiEromFindCore(&result, APPLE_BCM_WIFI_CORE_ID_SYS_MEM,
                                   &info) == 1 &&
              info.base_address == 0x18024000u &&
              info.wrapper_address == 0x18124000u,
          "the sys_mem core still resolves to its 4 KiB register block");

    CHECK(AppleBcmWifiEromFindRegionContaining(&result, 0x200000u, 0x2e0000u,
                                               &region) == 1 &&
              region.base == 0x200000u && region.size == 0x2e0000u &&
              region.core_id == APPLE_BCM_WIFI_CORE_ID_SYS_MEM,
          "the whole RAM window is contained by an enumerated slave region");
    /* One byte past the end must NOT be contained: the containment test is
     * the thing the backplane route is gated on, so an off-by-one here is an
     * off-by-one in what the driver is willing to write to. */
    CHECK(AppleBcmWifiEromFindRegionContaining(&result, 0x200000u,
                                               0x2e0001u, &region) == 0,
          "a window one byte too long is not contained");
    CHECK(AppleBcmWifiEromFindRegionContaining(&result, 0x1ff000u, 0x2000u,
                                               &region) == 0,
          "a window starting below the region is not contained");
    CHECK(AppleBcmWifiEromFindRegionContaining(&result, 0x200000u, 0u,
                                               &region) == 0,
          "a zero-length query is refused rather than trivially satisfied");

    CHECK(AppleBcmWifiEromLargestSlaveRegion(&result, &region) == 1 &&
              region.base == 0x200000u && region.size == 0x2e0000u,
          "the largest non-register slave region is the SRAM aperture");

    /* The wrapper is a slave-typed descriptor only in the type field's other
     * encoding; it must never be offered as a RAM candidate. */
    CHECK(AppleBcmWifiEromFindRegionContaining(&result, 0x18124000u, 0x1000u,
                                               &region) == 0,
          "a wrapper region never satisfies a containment query");
}

/* A table with no RAM aperture at all must answer NO, not answer with the
 * register block. This is the shape that would fire if the EROM snapshot ends
 * early or the part does not enumerate its RAM. */
static void
TestNoSramRegionIsNotInvented(void)
{
    uint32_t erom[16];
    size_t n = 0;
    struct apple_bcm_wifi_erom_result result;
    struct apple_bcm_wifi_erom_region region;

    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_BCM,
                                     APPLE_BCM_WIFI_CORE_ID_SYS_MEM);
    erom[n++] = ComponentIdentifierB(1, 1, 1, 0, 12);
    erom[n++] = MasterPortDescriptor(0);
    erom[n++] = AddressDescriptor(0x18024000u, 0, 0, 0);
    erom[n++] = AddressDescriptor(0x18124000u, 0, 3, 0);
    erom[n++] = 0x0000000fu; /* END */

    CHECK(AppleBcmWifiEromWalk(erom, n, &result) == 1, "walk succeeds");
    CHECK(AppleBcmWifiEromFindRegionContaining(&result, 0x200000u, 0x2e0000u,
                                               &region) == 0,
          "no region contains the RAM window when the table has none");
    CHECK(AppleBcmWifiEromLargestSlaveRegion(&result, &region) == 0,
          "a 4 KiB register block is NOT offered as the largest slave "
          "region");
}

/* brcmf_chip_get_core() matches on the core ID alone; requiring a Broadcom
 * designer was an extra constraint that could only ever reject a core. */
static void
TestNonBroadcomDesignerStillMatches(void)
{
    uint32_t erom[12];
    size_t n = 0;
    struct apple_bcm_wifi_erom_result result;
    struct apple_bcm_wifi_core_info info;

    erom[n++] = ComponentIdentifierA(APPLE_BCM_WIFI_EROM_MANUF_ARM,
                                     APPLE_BCM_WIFI_CORE_ID_ARM_CA7);
    erom[n++] = ComponentIdentifierB(1, 1, 1, 0, 11);
    erom[n++] = MasterPortDescriptor(0);
    erom[n++] = AddressDescriptor(0x18020000u, 0, 0, 0);
    erom[n++] = AddressDescriptor(0x18120000u, 0, 3, 0);
    erom[n++] = 0x0000000fu; /* END */

    CHECK(AppleBcmWifiEromWalk(erom, n, &result) == 1, "walk succeeds");
    CHECK(AppleBcmWifiEromFindCore(&result, APPLE_BCM_WIFI_CORE_ID_ARM_CA7,
                                   &info) == 1 &&
              info.base_address == 0x18020000u,
          "a core with a non-Broadcom designer field is still found");
}

static void
TestRevisionLetter(void)
{
    char letter = 0;

    CHECK(AppleBcmWifiWifiRevisionLetter(0x00004388u, &letter) == 1 &&
              letter == 'B',
          "chip revision 0 maps to B0");
    CHECK(AppleBcmWifiWifiRevisionLetter(0x00034388u, &letter) == 1 &&
              letter == 'B',
          "chip revision 3 maps to B0");
    CHECK(AppleBcmWifiWifiRevisionLetter(0x00044388u, &letter) == 1 &&
              letter == 'C',
          "chip revision 4 maps to C0");
    CHECK(AppleBcmWifiWifiRevisionLetter(0x000f4388u, &letter) == 1 &&
              letter == 'C',
          "chip revision 15 maps to C0");
    CHECK(AppleBcmWifiWifiRevisionLetter(0x00004387u, &letter) == 1 &&
              letter == 'B',
          "BCM4387 revision 0 maps to B0");
    CHECK(AppleBcmWifiWifiRevisionLetter(0x00044387u, &letter) == 1 &&
              letter == 'C',
          "BCM4387 revision 4 maps to C0");
    CHECK(AppleBcmWifiWifiRevisionLetter(0x00004386u, &letter) == 0,
          "a different chip id (4386) is rejected");
}

/*
 * The sys_mem bring-up gate.
 *
 * The three cases the live driver can meet, plus the ones that decide whether
 * the gate is actually a gate. The whole safety property is "BRING_UP is
 * returned if and only if RESET_CTL.RESET is set", because a core in reset is
 * executing nothing -- so the exhaustive sweep at the end is the test that
 * matters most, not the three named ones.
 */
static void
TestSysMemGateCoreAlreadyUp(void)
{
    enum apple_bcm_wifi_sysmem_verdict verdict =
        APPLE_BCM_WIFI_SYSMEM_REFUSE_NOT_IN_RESET;

    /* brcmf_chip_ai_iscoreup()'s up pattern: CLK set, FGC clear, RESET clear
     * (chip.c:271-275). */
    CHECK(AppleBcmWifiPlanSysMemBringUp(APPLE_BCM_WIFI_AI_IOCTL_CLK, 0u,
                                        &verdict) == 1,
          "core already up: the caller may proceed");
    CHECK(verdict == APPLE_BCM_WIFI_SYSMEM_ALREADY_UP,
          "core already up: verdict is ALREADY_UP, so no reset is issued");

    /* Unrelated high IOCTL bits must not disturb the up-test: mainline masks
     * to (FGC|CLK) and so must this. */
    CHECK(AppleBcmWifiPlanSysMemBringUp(APPLE_BCM_WIFI_AI_IOCTL_CLK | 0xff00u,
                                        0u, &verdict) == 1 &&
              verdict == APPLE_BCM_WIFI_SYSMEM_ALREADY_UP,
          "core already up: bits outside (FGC|CLK) are ignored");

    /* Likewise for RESET_CTL: only bit 0 is the reset. */
    CHECK(AppleBcmWifiPlanSysMemBringUp(APPLE_BCM_WIFI_AI_IOCTL_CLK, 0xfffffffeu,
                                        &verdict) == 1 &&
              verdict == APPLE_BCM_WIFI_SYSMEM_ALREADY_UP,
          "core already up: RESET_CTL bits other than RESET are ignored");
}

static void
TestSysMemGateCoreInResetIsBroughtUp(void)
{
    enum apple_bcm_wifi_sysmem_verdict verdict =
        APPLE_BCM_WIFI_SYSMEM_REFUSE_NOT_IN_RESET;

    /* The 2026-08-01 state: iBoot left the memory core in reset. Nothing can
     * be executing out of it, so the bring-up is authorised. */
    CHECK(AppleBcmWifiPlanSysMemBringUp(0u, APPLE_BCM_WIFI_AI_RESET,
                                        &verdict) == 1,
          "core in reset: the caller may proceed");
    CHECK(verdict == APPLE_BCM_WIFI_SYSMEM_BRING_UP,
          "core in reset: verdict is BRING_UP");

    /* RESET dominates every IOCTL pattern. A core in reset is in reset. */
    CHECK(AppleBcmWifiPlanSysMemBringUp(APPLE_BCM_WIFI_AI_IOCTL_CLK,
                                        APPLE_BCM_WIFI_AI_RESET, &verdict) == 1 &&
              verdict == APPLE_BCM_WIFI_SYSMEM_BRING_UP,
          "core in reset with CLK set is still BRING_UP, never ALREADY_UP");
    CHECK(AppleBcmWifiPlanSysMemBringUp(APPLE_BCM_WIFI_AI_IOCTL_FGC |
                                            APPLE_BCM_WIFI_AI_IOCTL_CLK,
                                        APPLE_BCM_WIFI_AI_RESET, &verdict) == 1 &&
              verdict == APPLE_BCM_WIFI_SYSMEM_BRING_UP,
          "core in reset with FGC|CLK set is still BRING_UP");
}

static void
TestSysMemGateOutOfResetButNotUpIsRefused(void)
{
    enum apple_bcm_wifi_sysmem_verdict verdict = APPLE_BCM_WIFI_SYSMEM_BRING_UP;

    /* Out of reset, clock gated off. Not up, but not provably idle either:
     * the mainline path would assert reset on this core, and it is not in
     * reset, so it may be serving something. Refuse. */
    CHECK(AppleBcmWifiPlanSysMemBringUp(0u, 0u, &verdict) == 0,
          "out of reset with CLK gated: refused");
    CHECK(verdict == APPLE_BCM_WIFI_SYSMEM_REFUSE_NOT_IN_RESET,
          "out of reset with CLK gated: distinct REFUSE_NOT_IN_RESET verdict");

    verdict = APPLE_BCM_WIFI_SYSMEM_BRING_UP;
    CHECK(AppleBcmWifiPlanSysMemBringUp(APPLE_BCM_WIFI_AI_IOCTL_FGC |
                                            APPLE_BCM_WIFI_AI_IOCTL_CLK,
                                        0u, &verdict) == 0 &&
              verdict == APPLE_BCM_WIFI_SYSMEM_REFUSE_NOT_IN_RESET,
          "out of reset with FGC forced on: refused");

    verdict = APPLE_BCM_WIFI_SYSMEM_BRING_UP;
    CHECK(AppleBcmWifiPlanSysMemBringUp(APPLE_BCM_WIFI_AI_IOCTL_FGC, 0u,
                                        &verdict) == 0 &&
              verdict == APPLE_BCM_WIFI_SYSMEM_REFUSE_NOT_IN_RESET,
          "out of reset with FGC only: refused");

    /* A NULL verdict pointer must still produce the right return value. */
    CHECK(AppleBcmWifiPlanSysMemBringUp(0u, 0u, NULL) == 0,
          "refusal is reported even without a verdict out-parameter");
}

static void
TestSysMemGateNeverAuthorisesAnUnresetCore(void)
{
    uint32_t ioctl;
    uint32_t reset;
    int failures = 0;

    /*
     * The safety property, swept exhaustively over every combination of the
     * three bits the decision can see plus a foreign bit in each register:
     * BRING_UP is returned if and only if RESET_CTL.RESET is set.
     *
     * If this ever fails, the driver could issue brcmf_chip_ai_coredisable()'s
     * assert-reset half (chip.c:363-375) against a core that is running.
     */
    for (ioctl = 0; ioctl < 8u; ioctl++) {
        for (reset = 0; reset < 8u; reset++) {
            enum apple_bcm_wifi_sysmem_verdict verdict;
            int inReset = (reset & APPLE_BCM_WIFI_AI_RESET) != 0u;
            int ok = AppleBcmWifiPlanSysMemBringUp(ioctl, reset, &verdict);

            if ((verdict == APPLE_BCM_WIFI_SYSMEM_BRING_UP) != inReset)
                failures++;
            /* ALREADY_UP additionally requires the exact clock pattern. */
            if (verdict == APPLE_BCM_WIFI_SYSMEM_ALREADY_UP &&
                (inReset || (ioctl & (APPLE_BCM_WIFI_AI_IOCTL_FGC |
                                      APPLE_BCM_WIFI_AI_IOCTL_CLK)) !=
                                APPLE_BCM_WIFI_AI_IOCTL_CLK))
                failures++;
            /* The return value and the verdict must never disagree. */
            if (ok != (verdict != APPLE_BCM_WIFI_SYSMEM_REFUSE_NOT_IN_RESET))
                failures++;
        }
    }
    CHECK(failures == 0,
          "BRING_UP is returned if and only if RESET_CTL.RESET is set");
}

int
main(void)
{
    TestThreeCoreTable();
    TestEmptyTable();
    TestMalformedTableFailsClosed();
    TestMultiSlavePortComponent();
    TestWrapperOnlyAndWrapperlessCores();
    TestSizeDescriptorsAreSkipped();
    TestSysMemSramRegionIsFound();
    TestNoSramRegionIsNotInvented();
    TestNonBroadcomDesignerStillMatches();
    TestRevisionLetter();
    TestSysMemGateCoreAlreadyUp();
    TestSysMemGateCoreInResetIsBroughtUp();
    TestSysMemGateOutOfResetButNotUpIsRefused();
    TestSysMemGateNeverAuthorisesAnUnresetCore();

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmWifiBackplaneTests: all tests passed\n");
    return 0;
}
