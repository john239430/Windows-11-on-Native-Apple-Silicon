/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC3_PLATFORM_H
#define NTASI_AIC3_PLATFORM_H

#include "aic3_csrt.h"
#include "aic_csrt_common.h"

/*
 * Host-side fixture for the currently captured J714s/T6050 AIC3 layout.
 * Firmware must ultimately populate the same ABI from the live ADT rather than
 * trusting this fixture on an unknown board or SoC revision.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t6050_fixture(void);

struct ntasi_aic3_csrt_v1 ntasi_aic3_t6050_j714s_fixture(void);

#define NTASI_AIC3_T6050_ALIAS_COUNT 4u

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t6050_aliases(size_t *count);

/*
 * T6050 / J714s /arm-io/apcie MSI bank (32 edge interrupts at AIC 0x720):
 *   msi-vector-offset = 1824 (0x720), #msi-vectors = 32 -> AIC3 lines [1824, 1856)
 *   msi-address = 0xfffff000, msi-data base = 0
 *   AIC3 total lines nr_irq = 3104.
 */
#define NTASI_AIC3_T6050_MSI_FIRST   UINT32_C(1824)
#define NTASI_AIC3_T6050_MSI_LAST    UINT32_C(1856)
#define NTASI_AIC3_T6050_MSI_COUNT                                       \
    (NTASI_AIC3_T6050_MSI_LAST - NTASI_AIC3_T6050_MSI_FIRST)
#define NTASI_AIC3_T6050_MSI_ADDRESS UINT64_C(0xfffff000)
#define NTASI_AIC3_T6050_MSI_DATA    UINT32_C(0)
#define NTASI_AIC3_T6050_NR_IRQ      UINT32_C(3104)

static inline int ntasi_aic3_is_t6050_msi_profile(
    uint32_t generation, uint32_t chip_id, uint32_t nr_irq)
{
    return generation == 3 && chip_id == UINT32_C(0x6050) &&
           nr_irq == NTASI_AIC3_T6050_NR_IRQ;
}

/*
 * T8142 / J813 (M5 MacBook Air).  Every value below was read off the live
 * machine by m1n1's src/aic.c, which takes them from the ADT and from CAP0 /
 * MAXNUMIRQ on the controller itself -- see the per-field provenance in
 * aic3_platform.c.  Nothing here is inherited from T6050.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t8142_fixture(void);

/*
 * J813's published-GSIV <-> physical-AIC-line aliases, in the order they must
 * appear in the CSRT's ALI2 tail.
 *
 * These MUST stay bit-identical to hv_aic_aliases_t8142[] in m1n1's
 * src/hv_aic_alias.c for as long as both exist. The two were written to the
 * same shape precisely so ownership of the translation could hand over from
 * the hypervisor to firmware without any number moving; a divergence would
 * deliver one device's interrupts under another's INTID, which presents as a
 * wedged machine rather than as an error.
 */
#define NTASI_AIC3_T8142_ALIAS_COUNT 3u

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t8142_aliases(size_t *count);

/*
 * T6031 / J516c (MacBook Pro 16" M3 Max, 16 cores). Provenance from live Aura
 * boot ("AIC3 with 1/2 dies, 2528/4096 IRQs, reg_size:40004, config:10000,
 * extintrcfg_stride:04a00, intmaskset_stride:04a00, intmaskclear_stride:04a00")
 * and live 27.2 J516c ADT (adt-collection live/27.2/t6031-j516c.txt).
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t6031_fixture(void);

#define NTASI_AIC3_T6031_ALIAS_COUNT 25u

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t6031_aliases(size_t *count);

/*
 * T6031 / J516c /arm-io/apcie0 MSI bank from live 27.2 ADT:
 *   msi-vector-offset = 1854, #msi-vectors = 32 -> AIC3 lines [1854, 1886)
 *   msi-address = 0xfffff000, msi-data base = 0
 *   AIC3 total lines nr_irq = 2528.
 */
#define NTASI_AIC3_T6031_MSI_FIRST   UINT32_C(1854)
#define NTASI_AIC3_T6031_MSI_LAST    UINT32_C(1886)
#define NTASI_AIC3_T6031_MSI_COUNT                                       \
    (NTASI_AIC3_T6031_MSI_LAST - NTASI_AIC3_T6031_MSI_FIRST)
#define NTASI_AIC3_T6031_MSI_ADDRESS UINT64_C(0xfffff000)
#define NTASI_AIC3_T6031_MSI_DATA    UINT32_C(0)
#define NTASI_AIC3_T6031_NR_IRQ      UINT32_C(2528)

static inline int ntasi_aic3_is_t6031_msi_profile(
    uint32_t generation, uint32_t chip_id, uint32_t nr_irq)
{
    return generation == 3 &&
           (chip_id == UINT32_C(0x6031) || chip_id == UINT32_C(0x6034)) &&
           nr_irq == NTASI_AIC3_T6031_NR_IRQ;
}

/*
 * T6030 / J514s (MacBook Pro 14" M3 Pro, 12-core die / 11-core bin).
 * Provenance from live Aura boot on Mac15,6 / Board-ID 0x04
 * ("AIC3 with 1/8 dies, 1920/4096 IRQs, reg_size:40004, config:10000,
 *  extintrcfg_stride:00000, intmaskset_stride:00000, intmaskclear_stride:00000")
 * and live macOS 27.3 J514s ADT.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t6030_fixture(void);

#define NTASI_AIC3_T6030_ALIAS_COUNT 27u

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t6030_aliases(size_t *count);

/*
 * T6030 / J514s /arm-io/apcie MSI bank from live macOS 27.3 ADT:
 *   msi-vector-offset = 1342 (0x53e), port0 #msi-vectors = 32 -> AIC3 lines [1342, 1374)
 *   msi-address = 0xfffff000, msi-data base = 0
 *   AIC3 total lines nr_irq = 1920.
 */
#define NTASI_AIC3_T6030_MSI_FIRST   UINT32_C(1342)
#define NTASI_AIC3_T6030_MSI_LAST    UINT32_C(1374)
#define NTASI_AIC3_T6030_MSI_COUNT                                       \
    (NTASI_AIC3_T6030_MSI_LAST - NTASI_AIC3_T6030_MSI_FIRST)
#define NTASI_AIC3_T6030_MSI_ADDRESS UINT64_C(0xfffff000)
#define NTASI_AIC3_T6030_MSI_DATA    UINT32_C(0)
#define NTASI_AIC3_T6030_NR_IRQ      UINT32_C(1920)

static inline int ntasi_aic3_is_t6030_msi_profile(
    uint32_t generation, uint32_t chip_id, uint32_t nr_irq)
{
    return generation == 3 && chip_id == UINT32_C(0x6030) &&
           nr_irq == NTASI_AIC3_T6030_NR_IRQ;
}

/*
 * T8122 / J613 (MacBook Air 13-inch, M3, Mac15,12, Board-ID 0x30, 8 cores).
 * Geometry from the public ADT and a public m1n1 boot log of the same board
 * ("AIC3 with 1/8 dies, 1600/4096 IRQs, reg_size:40004, config:10000");
 * see aic3_platform.c.  Windows 11 runs on J613 with this profile.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t8122_fixture(void);

#define NTASI_AIC3_T8122_ALIAS_COUNT 2u

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t8122_aliases(size_t *count);

/*
 * T8122 /arm-io/apcie MSI bank, from the public t8122 device tree:
 *   msi-ranges 1075, 32 vectors -> AIC3 lines [1075, 1107)
 *   msi-address = 0xfffff000, msi-data base = 0
 *   AIC3 total lines nr_irq = 1600.
 */
#define NTASI_AIC3_T8122_MSI_FIRST   UINT32_C(1075)
#define NTASI_AIC3_T8122_MSI_LAST    UINT32_C(1107)
#define NTASI_AIC3_T8122_MSI_COUNT                                       \
    (NTASI_AIC3_T8122_MSI_LAST - NTASI_AIC3_T8122_MSI_FIRST)
#define NTASI_AIC3_T8122_MSI_ADDRESS UINT64_C(0xfffff000)
#define NTASI_AIC3_T8122_MSI_DATA    UINT32_C(0)
#define NTASI_AIC3_T8122_NR_IRQ      UINT32_C(1600)

static inline int ntasi_aic3_is_t8122_msi_profile(
    uint32_t generation, uint32_t chip_id, uint32_t nr_irq)
{
    return generation == 3 && chip_id == UINT32_C(0x8122) &&
           nr_irq == NTASI_AIC3_T8122_NR_IRQ;
}

/*
 * T8132 / J713 (MacBook Air 13-inch, M4, Mac16,12, Board-ID 0x2c, 10 cores:
 * 6E + 4P). Provenance from live 27.2 J713 & J773g ADTs (/arm-io/aic reg[0]
 * 0x381000000 size 0x1cc000, aic-iack-offset 0x40000, config 0x10000,
 * strides 0x4a00) and Linux t8132.dtsi. nr_irq = 1792 is provisional pending
 * first live CAP0 readout.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t8132_fixture(void);

#define NTASI_AIC3_T8132_ALIAS_COUNT 32u

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t8132_aliases(size_t *count);

/*
 * T8132 /arm-io/apcie MSI bank from Linux t8132.dtsi:
 *   msi-ranges = <&aic AIC_IRQ 1506 ... 32> -> AIC3 lines [1506, 1538)
 *   msi-address = 0xfffff000, msi-data base = 0
 *   AIC3 provisional nr_irq = 1792.
 */
#define NTASI_AIC3_T8132_MSI_FIRST   UINT32_C(1506)
#define NTASI_AIC3_T8132_MSI_LAST    UINT32_C(1538)
#define NTASI_AIC3_T8132_MSI_COUNT                                       \
    (NTASI_AIC3_T8132_MSI_LAST - NTASI_AIC3_T8132_MSI_FIRST)
#define NTASI_AIC3_T8132_MSI_ADDRESS UINT64_C(0xfffff000)
#define NTASI_AIC3_T8132_MSI_DATA    UINT32_C(0)
#define NTASI_AIC3_T8132_NR_IRQ      UINT32_C(1792)

static inline int ntasi_aic3_is_t8132_msi_profile(
    uint32_t generation, uint32_t chip_id, uint32_t nr_irq)
{
    return generation == 3 && chip_id == UINT32_C(0x8132) &&
           nr_irq >= NTASI_AIC3_T8132_MSI_LAST &&
           nr_irq <= UINT32_C(4096);
}

/*
 * T6040 / J616s (MacBook Pro 16-inch, M4 Pro, Mac16,7, Board-ID 0x06, 14 cores)
 * and T6041 / J616c (MacBook Pro 16-inch, M4 Max, Mac16,5, Board-ID 0x06,
 * 16 cores). Provenance from live 26.6.2 J616s & J616c ADTs (/arm-io/aic reg[0]
 * 0x502400000 size 0x184000, aic-iack-offset 0x40000, config 0x10000,
 * strides 0x4a00) and Linux t604x.dtsi. nr_irq = 2688 is provisional pending
 * first live CAP0 readout. Both dies share ntasi_aic3_t6040_aliases().
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t6040_fixture(void);

struct ntasi_aic3_csrt_v1 ntasi_aic3_t6041_fixture(void);

#define NTASI_AIC3_T6040_ALIAS_COUNT 27u

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t6040_aliases(size_t *count);

/*
 * T6040 / T6041 /arm-io/apcie0 MSI bank from Linux t604x-j614-j616.dtsi:
 *   msi-ranges = <&aic AIC_IRQ 2071 ... 32> -> AIC3 lines [2071, 2103)
 *   msi-address = 0xfffff000, msi-data base = 0
 *   AIC3 provisional nr_irq = 2688.
 */
#define NTASI_AIC3_T6040_MSI_FIRST   UINT32_C(2071)
#define NTASI_AIC3_T6040_MSI_LAST    UINT32_C(2103)
#define NTASI_AIC3_T6040_MSI_COUNT                                       \
    (NTASI_AIC3_T6040_MSI_LAST - NTASI_AIC3_T6040_MSI_FIRST)
#define NTASI_AIC3_T6040_MSI_ADDRESS UINT64_C(0xfffff000)
#define NTASI_AIC3_T6040_MSI_DATA    UINT32_C(0)
#define NTASI_AIC3_T6040_NR_IRQ      UINT32_C(2688)

static inline int ntasi_aic3_is_t6040_msi_profile(
    uint32_t generation, uint32_t chip_id, uint32_t nr_irq)
{
    return generation == 3 &&
           (chip_id == UINT32_C(0x6040) || chip_id == UINT32_C(0x6041)) &&
           nr_irq >= NTASI_AIC3_T6040_MSI_LAST &&
           nr_irq <= UINT32_C(4096);
}

/*
 * T8152 / J804 (MacBook Pro 14-inch, M6, Mac18,1, Board-ID 0x22, 12 cores).
 * Provenance from live T8152 hardware AIC3 readback (nr_irq=2400, max_irq=4096,
 * nr_die=1, max_die=4, config=0x10000, event=0x40000, strides=0x4a00) and live
 * 27.2 J804 ADT (/arm-io/aic reg[0] 0x301000000 size 0x1cc000).
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t8152_fixture(void);

#define NTASI_AIC3_T8152_ALIAS_COUNT 16u

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t8152_aliases(size_t *count);

/*
 * T8152 / J804 /arm-io/apcie MSI bank from live T8152 ADT:
 *   msi-vector-offset = 1879 (0x757), #msi-vectors = 96 (ports 0..2 -> [1879, 1975))
 *   msi-address = 0xfffff000, msi-data base = 0
 *   AIC3 total lines nr_irq = 2400.
 */
#define NTASI_AIC3_T8152_MSI_FIRST   UINT32_C(1879)
#define NTASI_AIC3_T8152_MSI_LAST    UINT32_C(1975)
#define NTASI_AIC3_T8152_MSI_COUNT                                       \
    (NTASI_AIC3_T8152_MSI_LAST - NTASI_AIC3_T8152_MSI_FIRST)
#define NTASI_AIC3_T8152_MSI_ADDRESS UINT64_C(0xfffff000)
#define NTASI_AIC3_T8152_MSI_DATA    UINT32_C(0)
#define NTASI_AIC3_T8152_NR_IRQ      UINT32_C(2400)

static inline int ntasi_aic3_is_t8152_msi_profile(
    uint32_t generation, uint32_t chip_id, uint32_t nr_irq)
{
    return generation == 3 && chip_id == UINT32_C(0x8152) &&
           nr_irq == NTASI_AIC3_T8152_NR_IRQ;
}

#endif
