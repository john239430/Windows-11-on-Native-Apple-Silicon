/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC2_PLATFORM_H
#define NTASI_AIC2_PLATFORM_H

#include <stddef.h>

#include "aic2_csrt.h"
#include "aic2_csrt_table.h"

/*
 * Windows-private interrupt-line ABI values pinned by the 26100/26200 HAL
 * reverse engineering used by HalExtAppleInterruptController.  Keeping the
 * numeric values in this portable description lets host tests prove that the
 * T6020 MSI bank is registered as MSI (7), not as another standard-pin range.
 */
#define NTASI_AIC2_HAL_LINE_STANDARD_PIN UINT32_C(2)
#define NTASI_AIC2_HAL_LINE_MSI          UINT32_C(7)
#define NTASI_AIC2_HAL_LINE_SUBTYPE_NONE UINT32_C(0)
#define NTASI_AIC2_HAL_LINE_SUBTYPE_V2M  UINT32_C(1)

#define NTASI_AIC2_T6020_MSI_FIRST UINT32_C(1672)
#define NTASI_AIC2_T6020_MSI_LAST  UINT32_C(1704)
#define NTASI_AIC2_T6020_MSI_COUNT                                      \
    (NTASI_AIC2_T6020_MSI_LAST - NTASI_AIC2_T6020_MSI_FIRST)
#define NTASI_AIC2_T6020_MSI_ADDRESS UINT64_C(0xfffff000)
#define NTASI_AIC2_T6020_MSI_DATA    UINT32_C(0)
#define NTASI_AIC2_T6020_NR_IRQ      UINT32_C(1961)
#define NTASI_AIC2_T6020_CARRIER_MIN UINT32_C(32)
#define NTASI_AIC2_T6020_CARRIER_MAX UINT32_C(1024)
#define NTASI_AIC2_T6020_LINE_RANGE_COUNT 3u

/*
 * T6000 / T6001 (M1 Pro / M1 Max) /arm-io/apcie0 MSI bank from t600x-die0.dtsi:
 *   msi-ranges = <&aic AIC_IRQ 0 1581 IRQ_TYPE_EDGE_RISING 32> -> [1581, 1613)
 *   AIC2 die0 total lines nr_irq = 1806.
 */
#define NTASI_AIC2_T6000_MSI_FIRST   UINT32_C(1581)
#define NTASI_AIC2_T6000_MSI_LAST    UINT32_C(1613)
#define NTASI_AIC2_T6000_NR_IRQ      UINT32_C(1806)

/*
 * T8112 (M2: J413, J415, J493) /arm-io/apcie0 MSI bank from t8112.dtsi:
 *   msi-ranges = <&aic AIC_IRQ 793 IRQ_TYPE_EDGE_RISING 32> -> [793, 825)
 *   Carrier StandardPin must stop below 793 (32-aligned: 768).
 */
#define NTASI_AIC2_T8112_MSI_FIRST   UINT32_C(793)
#define NTASI_AIC2_T8112_MSI_LAST    UINT32_C(825)
#define NTASI_AIC2_T8112_NR_IRQ      UINT32_C(1184)
#define NTASI_AIC2_T8112_CARRIER_MAX UINT32_C(768)

/*
 * Windows' architectural GIC arbiter accepts fixed GSIVs 32..1019, while
 * T6020's native AIC2 exposes device lines above that range.  Mu publishes
 * these low, platform-reserved numbers and the HAL translates them through
 * the CSRT ALI2 tail before touching AIC MMIO.
 */
#define NTASI_AIC2_T6020_XHCI_PUBLISHED_GSIV UINT32_C(37)
#define NTASI_AIC2_T6020_XHCI_PHYSICAL_IRQ   UINT32_C(1274)
#define NTASI_AIC2_T6020_ANS_PUBLISHED_GSIV  UINT32_C(38)
#define NTASI_AIC2_T6020_ANS_PHYSICAL_IRQ    UINT32_C(1832)
#define NTASI_AIC2_T6020_XHCI_RIGHT_PUBLISHED_GSIV UINT32_C(39)
#define NTASI_AIC2_T6020_XHCI_RIGHT_PHYSICAL_IRQ   UINT32_C(1292)
#define NTASI_AIC2_T6020_UART_PUBLISHED_GSIV       UINT32_C(47)
#define NTASI_AIC2_T6020_UART_PHYSICAL_IRQ         UINT32_C(1198)

/*
 * There is deliberately NO alias here for the APCIE ports, and this comment
 * exists so the idea is not re-derived from scratch a third time.
 *
 * The lines are real and were read from the pinned live J414s ADT capture
 * (j414s-adt.bin, sha256
 * 93d96b4a3ea736288278606b723f263361c6ae6c3d5c4f24f08f6f7a73f4b66e), node
 * /arm-io/apcie: interrupt-parent = 156 (/arm-io/aic, "aic,2"),
 * interrupts = [1340, 1344, 1348, 1352], #ports = 4 -- one line per port,
 * stride 4, port 0 (pci-bridge0, wlan + bluetooth-pcie) on 1340 and port 1
 * (pci-bridge1, pcie-sdreader) on 1344.  Corroborated by Asahi's
 * t602x-die0.dtsi.  The bridge child nodes carry no interrupts property at
 * all; the lines live on the parent and are indexed by port.
 *
 * Aliasing them to low published GSIVs for a PCI0 _PRT would be mechanically
 * easy -- AIC 40 and 41 are unclaimed by any ADT node -- and it is still the
 * wrong thing to do, for two independent reasons:
 *
 *  * m1n1 masks INTx.  src/pcie.c writes PORT_INTMSK (port_base + 0x104) =
 *    0x7fffffff, which leaves only bit 31 (TUNNEL_ERR) live; INTx are bits
 *    0..3.  An endpoint asserting INTA sets INTSTAT bit 0 and AIC 1340 stays
 *    quiet.  PORT_INTMSK is a bare MMIO register (0x594008104 / 0x595008104)
 *    that no ACPI object describes, so Windows cannot unmask it.
 *  * Even unmasked it would be a trap.  One level-sensitive GSIV per port is
 *    shared with PORT_ERR, AER, LINK_UP/DOWN, CPL_TIMEOUT and MSI_ERR, and
 *    nothing ACPI-describable can W1C INTSTAT -- a single latched error bit
 *    would hold the line asserted forever, i.e. an interrupt storm.
 *
 * MSI is therefore not the preferred path on this machine, it is the only
 * path, and PCIe interrupt work belongs in the [1672,1704) V2m bank below.
 */
#define NTASI_AIC2_T6020_FIXED_ALIAS_COUNT   4u

/*
 * Media-profile aliases: the MCA audio complex.
 *
 * These are ONLY emitted into the CSRT built for the "m2-pro-media" profile,
 * which the Mu media profile selects. The plain "m2-pro" CSRT that every other
 * profile uses keeps the fixed entries above. COM0's 47 -> 1198 translation is
 * fixed because every T6020 profile publishes the debug UART, while only the
 * media profiles add the MCA entries below.
 *
 * Every published GSIV below was validated against the pinned live ADT before
 * being written down: it must be inside the carrier window, must not duplicate
 * another alias on either side, and must not be a real AIC line that any ADT
 * node owns. tools/verify-j414s-gsiv-allocation.py enforces all of it and is
 * wired into this directory's host tests.
 *
 * Note 45 rather than 44 for dart-sio. AIC 44 is a real line owned by
 * /arm-io/i2c0/hpmBusManager; an earlier draft proposed it and the validator
 * rejected it. That is the whole reason the validator exists.
 *
 * The AOP microphone array and the ISP camera appear nowhere here on purpose:
 * their lines (613-616, 628, 631 and 569) are all BELOW the carrier's 1019
 * limit, so they are published directly, identity mapped, and need no
 * translation entry at all.
 */
#define NTASI_AIC2_T6020_MCA_ADMAC_PUBLISHED_GSIV UINT32_C(40)
#define NTASI_AIC2_T6020_MCA_ADMAC_PHYSICAL_IRQ   UINT32_C(1218)
#define NTASI_AIC2_T6020_MCA_CL0_PUBLISHED_GSIV   UINT32_C(41)
#define NTASI_AIC2_T6020_MCA_CL0_PHYSICAL_IRQ     UINT32_C(1211)
#define NTASI_AIC2_T6020_MCA_CL2_PUBLISHED_GSIV   UINT32_C(42)
#define NTASI_AIC2_T6020_MCA_CL2_PHYSICAL_IRQ     UINT32_C(1213)
#define NTASI_AIC2_T6020_MCA_I2C2_PUBLISHED_GSIV  UINT32_C(43)
#define NTASI_AIC2_T6020_MCA_I2C2_PHYSICAL_IRQ    UINT32_C(1221)
#define NTASI_AIC2_T6020_SIO_DART_PUBLISHED_GSIV  UINT32_C(45)
#define NTASI_AIC2_T6020_SIO_DART_PHYSICAL_IRQ    UINT32_C(1231)

#define NTASI_AIC2_T6020_MEDIA_ALIAS_COUNT   9u

/*
 * GPU-profile alias: the AGX ASC mailbox "recv not empty" doorbell.
 *
 * Physical AIC line 1146 is /arm-io/gfx-asc's interrupts[2] in the pinned live
 * ADT capture, and is what AppleAgxGpu's level-triggered, exclusive ISR drains
 * (I2A RECV0/RECV1; the ASC v4 mailbox has no ack register).  1146 is above the
 * carrier's 1019 limit, so it must be translated.
 *
 * PUBLISHED 46, NOT 40.  Until 2026-07-31 this was 40, which is also what the
 * media profile publishes for admac-sio (40 -> 1218).  One number cannot mean
 * two lines, so CSRT.aslc carried a compile-time #error making the two features
 * mutually exclusive.  The GPU alias moved rather than the audio one because
 * media's 40..45 block is a shipped, documented allocation with a driver-side
 * _DSD and pinned CSRT bytes, while the GPU alias had never been booted, is not
 * read by the driver (which takes its GSIV from the _CRS descriptor), and is
 * documentary in _DSD only.  46 is proven free: it is claimed by no node in the
 * live ADT (drivers/AppleAic/README.md section 2), it is in no .asl,
 * and no profile publishes it.  tools/verify-j414s-gsiv-allocation.py now
 * checks it alongside the other aliases.
 *
 * With 46 the media and GPU alias sets are disjoint on both sides, so they can
 * be selected together; the #error was replaced by a well-formedness assertion
 * over the combined set rather than deleted.
 */
#define NTASI_AIC2_T6020_AGX_MAILBOX_PUBLISHED_GSIV UINT32_C(46)
#define NTASI_AIC2_T6020_AGX_MAILBOX_PHYSICAL_IRQ   UINT32_C(1146)

#define NTASI_AIC2_T6020_GPU_ALIAS_COUNT       5u
#define NTASI_AIC2_T6020_MEDIA_GPU_ALIAS_COUNT 10u

struct ntasi_aic2_hal_line_range {
    uint32_t controller_id;
    uint32_t min_line;
    uint32_t max_line;
    uint32_t type;
    uint32_t subtype;
    uint32_t controller_id_for_output;
    uint32_t gsi_base;
    uint64_t msi_address;
    uint32_t msi_data;
    /* Zero means the generic HAL derives data as line - GsiBase. */
    uint32_t requires_generate_message;
};

static inline int ntasi_aic2_is_t6020_m2_pro_msi_profile(
    uint32_t generation, uint32_t chip_id, uint32_t nr_irq)
{
    return generation == 2 &&
           (chip_id == UINT32_C(0x6020) || chip_id == UINT32_C(0x6021)) &&
           nr_irq == NTASI_AIC2_T6020_NR_IRQ;
}

static inline int ntasi_aic2_is_t6000_msi_profile(
    uint32_t generation, uint32_t chip_id, uint32_t nr_irq)
{
    return generation == 2 &&
           (chip_id == UINT32_C(0x6000) || chip_id == UINT32_C(0x6001)) &&
           nr_irq >= NTASI_AIC2_T6000_MSI_LAST &&
           nr_irq <= UINT32_C(4096);
}

static inline int ntasi_aic2_is_t8112_msi_profile(
    uint32_t generation, uint32_t chip_id, uint32_t nr_irq)
{
    return generation == 2 && chip_id == UINT32_C(0x8112) &&
           nr_irq >= NTASI_AIC2_T8112_MSI_LAST &&
           nr_irq <= UINT32_C(4096);
}

static inline int ntasi_aic2_t6020_msi_contains(uint32_t line)
{
    return line >= NTASI_AIC2_T6020_MSI_FIRST &&
           line < NTASI_AIC2_T6020_MSI_LAST;
}

/*
 * ALI2 is only for fixed-pin GSIV aliases.  Either side overlapping the MSI
 * allocator's line bank would make one number represent two interrupt
 * domains, so T6020 registration must reject that CSRT before touching MMIO.
 */
static inline int ntasi_aic2_t6020_alias_is_disjoint_from_msi(
    uint32_t published_gsiv, uint32_t physical_irq)
{
    return !ntasi_aic2_t6020_msi_contains(published_gsiv) &&
           !ntasi_aic2_t6020_msi_contains(physical_irq);
}

/*
 * Reject a malformed alias SET, as opposed to a malformed alias entry.
 *
 * ==========================================================================
 * WHY THIS EXISTS
 * ==========================================================================
 * Until this was added there was no collision check anywhere in the CSRT
 * path: ntasi_aic2_csrt_build_with_aliases() serialised whatever list it was
 * handed, and the only per-entry validation was the MSI-bank disjointness
 * above.  Two entries claiming the same published GSIV would have been
 * emitted without complaint, and the failure would have surfaced on hardware
 * as a device whose interrupt silently belongs to something else -- on a
 * machine whose boot device is an xHCI controller reached through exactly
 * this mechanism (published GSIV 37 -> AIC line 1274).
 *
 * The cost of getting this wrong is a machine that will not boot and a
 * physical power cycle, so the check is cheap and total:
 *
 *   1. every published GSIV is inside the carrier's fixed-GSIV window
 *      [CARRIER_MIN, CARRIER_MAX), i.e. what Windows' GIC arbiter accepts;
 *   2. every physical line is a real AIC line, i.e. below NR_IRQ;
 *   3. no published GSIV repeats;
 *   4. no physical line repeats;
 *   5. no published GSIV equals any entry's physical line -- one number
 *      meaning both "alias" and "real line" is the ambiguity this whole
 *      table exists to remove;
 *   6. neither side overlaps the MSI bank.
 *
 * What this CANNOT check, because the ADT is not visible from here: whether a
 * published GSIV collides with a real AIC line that some ADT node owns and
 * that might therefore be published directly by some other device.  That rule
 * is enforced out-of-band by tools/verify-j414s-gsiv-allocation.py against the
 * pinned live ADT, and it is the rule that caught a proposed alias on GSIV 44
 * (owned by /arm-io/i2c0/hpmBusManager).  See
 * drivers/AppleAic/README.md.
 *
 * Returns 1 when the set is well formed, 0 otherwise.  An empty set is well
 * formed: it is what the j316s profile emits.
 */
static inline int ntasi_aic2_t6020_aliases_are_wellformed(
    const struct ntasi_aic2_csrt_alias_entry_v1 *aliases, size_t count)
{
    size_t i;
    size_t j;

    if (count == 0)
        return 1;
    if (aliases == NULL)
        return 0;

    for (i = 0; i < count; ++i) {
        uint32_t gsiv = aliases[i].published_gsiv;
        uint32_t phys = aliases[i].physical_irq;

        if (gsiv < NTASI_AIC2_T6020_CARRIER_MIN ||
            gsiv >= NTASI_AIC2_T6020_CARRIER_MAX)
            return 0;
        if (phys >= NTASI_AIC2_T6020_NR_IRQ)
            return 0;
        if (!ntasi_aic2_t6020_alias_is_disjoint_from_msi(gsiv, phys))
            return 0;

        for (j = 0; j < count; ++j) {
            if (i != j && gsiv == aliases[j].published_gsiv)
                return 0; /* duplicate published GSIV */
            if (i != j && phys == aliases[j].physical_irq)
                return 0; /* duplicate physical line */
            if (gsiv == aliases[j].physical_irq)
                return 0; /* a number that means two different things */
        }
    }
    return 1;
}

/*
 * Build the exact pre-graft T6020 hardware-line partition.  The output-pin
 * controller is intentionally the registration controller for every input
 * descriptor, matching the existing private-ABI convention; it is ignored
 * for StandardPin/MSI input records.  No partial output is produced.
 */
static inline int ntasi_aic2_t6020_build_initial_line_partition(
    uint32_t registration_controller_id,
    struct ntasi_aic2_hal_line_range *ranges, size_t capacity)
{
    if (ranges == NULL || capacity < NTASI_AIC2_T6020_LINE_RANGE_COUNT)
        return -1;

    ranges[0] = (struct ntasi_aic2_hal_line_range){
        registration_controller_id,
        UINT32_C(4),
        NTASI_AIC2_T6020_MSI_FIRST,
        NTASI_AIC2_HAL_LINE_STANDARD_PIN,
        NTASI_AIC2_HAL_LINE_SUBTYPE_NONE,
        registration_controller_id,
        UINT32_C(4),
        UINT64_C(0),
        UINT32_C(0),
        UINT32_C(0),
    };
    ranges[1] = (struct ntasi_aic2_hal_line_range){
        registration_controller_id,
        NTASI_AIC2_T6020_MSI_FIRST,
        NTASI_AIC2_T6020_MSI_LAST,
        NTASI_AIC2_HAL_LINE_MSI,
        NTASI_AIC2_HAL_LINE_SUBTYPE_V2M,
        registration_controller_id,
        NTASI_AIC2_T6020_MSI_FIRST,
        NTASI_AIC2_T6020_MSI_ADDRESS,
        NTASI_AIC2_T6020_MSI_DATA,
        UINT32_C(0),
    };
    ranges[2] = (struct ntasi_aic2_hal_line_range){
        registration_controller_id,
        NTASI_AIC2_T6020_MSI_LAST,
        NTASI_AIC2_T6020_NR_IRQ,
        NTASI_AIC2_HAL_LINE_STANDARD_PIN,
        NTASI_AIC2_HAL_LINE_SUBTYPE_NONE,
        registration_controller_id,
        NTASI_AIC2_T6020_MSI_LAST,
        UINT64_C(0),
        UINT32_C(0),
        UINT32_C(0),
    };
    return 0;
}

/*
 * Model the only supported T6020 carrier graft.  ControllerIdForOutput stays
 * unchanged because that private-ABI field is ignored for input records; all
 * three records themselves move from registration controller 1 to Unit 0.
 */
static inline int ntasi_aic2_t6020_graft_line_partition(
    struct ntasi_aic2_hal_line_range *ranges, size_t count,
    uint32_t carrier_standard_max, uint32_t mature_controller_id)
{
    struct ntasi_aic2_hal_line_range expected[NTASI_AIC2_T6020_LINE_RANGE_COUNT];
    size_t i;

    if (ranges == NULL || count != NTASI_AIC2_T6020_LINE_RANGE_COUNT ||
        carrier_standard_max != NTASI_AIC2_T6020_CARRIER_MAX ||
        ntasi_aic2_t6020_build_initial_line_partition(
            ranges[0].controller_id, expected,
            NTASI_AIC2_T6020_LINE_RANGE_COUNT) != 0)
        return -1;
    for (i = 0; i < NTASI_AIC2_T6020_LINE_RANGE_COUNT; ++i) {
        const struct ntasi_aic2_hal_line_range *a = &ranges[i];
        const struct ntasi_aic2_hal_line_range *b = &expected[i];

        if (a->controller_id != b->controller_id ||
            a->min_line != b->min_line || a->max_line != b->max_line ||
            a->type != b->type || a->subtype != b->subtype ||
            a->controller_id_for_output != b->controller_id_for_output ||
            a->gsi_base != b->gsi_base ||
            a->msi_address != b->msi_address ||
            a->msi_data != b->msi_data ||
            a->requires_generate_message != b->requires_generate_message)
            return -1;
    }

    ranges[0].min_line = carrier_standard_max;
    ranges[0].gsi_base = carrier_standard_max;
    for (i = 0; i < NTASI_AIC2_T6020_LINE_RANGE_COUNT; ++i)
        ranges[i].controller_id = mature_controller_id;
    return 0;
}

struct ntasi_aic2_csrt_v1 ntasi_aic2_t6000_j316s_fixture(void);
struct ntasi_aic2_csrt_v1 ntasi_aic2_t6020_m2_pro_fixture(void);

/*
 * The M2 Pro left-front xHCI, ANS, right-side xHCI, and COM0 devices use real
 * AIC lines 1274, 1832, 1292, and 1198. They sit in GIC's reserved 1024..4095 gap
 * and are refused by Windows' PnP interrupt arbiter.  Publish them as the
 * dedicated low GSIVs 37, 38, 39, and 47, respectively, and let the HAL translate
 * to the physical lines in both directions.  The platform ACPI profile owns
 * those low numbers; host tests audit the generated DSDT/SSDT and alias set.
 *
 * Fills out[0..return value) and returns the number of aliases written
 * (currently always NTASI_AIC2_T6020_FIXED_ALIAS_COUNT, or 0 if the caller
 * cannot accept the complete set).  No partial alias contract is emitted.
 */
size_t ntasi_aic2_t6020_m2_pro_aliases(
    struct ntasi_aic2_csrt_alias_entry_v1 *out, size_t max_count);

/*
 * The media-profile alias set: the four fixed entries above PLUS the five MCA
 * audio translations, in that order.  Returns NTASI_AIC2_T6020_MEDIA_ALIAS_COUNT
 * on success, or 0 if the caller cannot accept the complete set or the result
 * would not be well formed.  No partial contract is emitted.
 *
 * The first four entries are byte-identical to ntasi_aic2_t6020_m2_pro_aliases(),
 * so a media CSRT is a strict superset of the ordinary one and the boot USB
 * controller's translation (37 -> 1274) is unchanged and still first.
 */
size_t ntasi_aic2_t6020_m2_pro_media_aliases(
    struct ntasi_aic2_csrt_alias_entry_v1 *out, size_t max_count);

/*
 * The GPU-profile alias set: the four fixed entries PLUS the AGX mailbox
 * (46 -> 1146), in that order.  Returns NTASI_AIC2_T6020_GPU_ALIAS_COUNT on
 * success, or 0 if the caller cannot accept the complete set or the result
 * would not be well formed.  No partial contract is emitted.
 */
size_t ntasi_aic2_t6020_m2_pro_gpu_aliases(
    struct ntasi_aic2_csrt_alias_entry_v1 *out, size_t max_count);

/*
 * The combined media+GPU alias set: the nine media entries PLUS the AGX
 * mailbox, in that order.  This exists because the two features are no longer
 * mutually exclusive -- the AGX mailbox moved from published GSIV 40 to 46 so
 * the two sets are disjoint on both sides -- and because the eventual baseline
 * is expected to carry both.  Returns NTASI_AIC2_T6020_MEDIA_GPU_ALIAS_COUNT on
 * success, or 0 otherwise.
 *
 * ntasi_aic2_t6020_aliases_are_wellformed() over the combined set is what
 * replaced CSRT.aslc's #error: a future edit that reintroduces a collision
 * makes this return 0 rather than silently emitting a table in which one number
 * means two lines.
 */
size_t ntasi_aic2_t6020_m2_pro_media_gpu_aliases(
    struct ntasi_aic2_csrt_alias_entry_v1 *out, size_t max_count);

#endif
