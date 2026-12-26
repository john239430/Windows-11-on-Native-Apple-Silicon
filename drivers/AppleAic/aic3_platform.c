/* SPDX-License-Identifier: MIT */
#include "aic3_platform.h"

struct ntasi_aic3_csrt_v1 ntasi_aic3_t6050_fixture(void)
{
    return (struct ntasi_aic3_csrt_v1){
        .signature = NTASI_AIC3_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic3_csrt_v1),
        .abi_major = NTASI_AIC3_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC3_CSRT_ABI_MINOR,
        .aic_version = 3,
        .flags = NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED |
                 NTASI_AIC3_CSRT_FLAG_FAST_IPI |
                 NTASI_AIC3_CSRT_FLAG_LOCAL_FAST_IPI,
        .chip_id = UINT32_C(0x6050),
        .board_id = UINT32_C(0x8),
        .controller_base = UINT64_C(0x280400000),
        .controller_size = UINT64_C(0x1cc000),
        .event_base = UINT64_C(0x280440000),
        .event_size = UINT64_C(0x4000),
        .event_offset = 0,
        .cap0_offset = 4,
        .maxnumirq_offset = 12,
        .config_offset = UINT32_C(0x10000),
        .nr_irq = 3104,
        .max_irq = 4096,
        .nr_die = 1,
        .max_die = 4,
        .extintrcfg_stride = UINT32_C(0x4a00),
        .intmaskset_stride = UINT32_C(0x4a00),
        .intmaskclear_stride = UINT32_C(0x4a00),
        .hwstate_stride = UINT32_C(0x4a00),
        .aic_die_offset_stride = UINT64_C(0x2100000000),
        .aic_soc_offset_stride = UINT64_C(0x4000000000),
        /* Full T6050/M5 Pro topology used by the current-generation fixture. */
        .reserved = {18, 0, 0, 0},
    };
}

struct ntasi_aic3_csrt_v1 ntasi_aic3_t6050_j714s_fixture(void)
{
    struct ntasi_aic3_csrt_v1 payload = ntasi_aic3_t6050_fixture();
    payload.flags = NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED;
    return payload;
}

static const struct ntasi_csrt_alias_entry_v1 t6050_j714s_aliases[] = {
    {996, 2338}, /* ans: internal NVMe storage (interrupts[4]) */
    {997, 1419}, /* usb-drd0: xHCI host (interrupts[0]) */
    {998, 1451}, /* usb-drd1: xHCI host (interrupts[0]) */
    {999, 1483}, /* usb-drd2: xHCI host (interrupts[0]) */
};

_Static_assert(sizeof(t6050_j714s_aliases) / sizeof(t6050_j714s_aliases[0]) ==
                   NTASI_AIC3_T6050_ALIAS_COUNT,
               "T6050 J714s alias count must match the declared constant");

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t6050_aliases(size_t *count)
{
    *count = sizeof(t6050_j714s_aliases) / sizeof(t6050_j714s_aliases[0]);
    return t6050_j714s_aliases;
}

/*
 * T8142 / J813.  Provenance, field by field, from m1n1's src/aic.c on the live
 * machine (it prints the summary line
 *   "AIC3 with 1/2 dies, 2400/4096 IRQs, reg_size:40004, config:10000,
 *    extintrcfg_stride:04a00, intmaskset_stride:04a00, intmaskclear_stride:04a00"):
 *
 *   controller_base   ADT /arm-io/aic reg[0]
 *   event_base        controller_base + ADT `aic-iack-offset` (0x40000)
 *   nr_irq, nr_die    CAP0 read at controller_base + ADT `cap0-offset`
 *   max_irq, max_die  MAXNUMIRQ read at + ADT `maxnumirq-offset`
 *   config_offset     ADT `extint-baseaddress`
 *   strides           ADT `extintrcfg-stride` / `intmaskset-stride` /
 *                     `intmaskclear-stride`
 *
 * THE STRIDES MUST COME FROM THE ADT, NOT BE DERIVED.  aic23_init() computes a
 * fallback of 0x4800 from the register layout and the ADT then overrides it
 * with 0x4a00; a CSRT that recomputes instead of copying is 0x200 wrong per
 * die.  It happens not to matter while nr_die == 1, which is exactly what
 * would make the mistake survive review and bite on a two-die part.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t8142_fixture(void)
{
    return (struct ntasi_aic3_csrt_v1){
        .signature = NTASI_AIC3_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic3_csrt_v1),
        .abi_major = NTASI_AIC3_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC3_CSRT_ABI_MINOR,
        .aic_version = 3,
        /*
         * VALUES_RESOLVED only.  T6050 also claims FAST_IPI/LOCAL_FAST_IPI,
         * but fast IPI is unverified on T8142 and there is no aic3 sibling to
         * aic2_ipi.c -- and since nothing in the tree currently reads either
         * flag, claiming them would be an unfalsifiable assertion rather than
         * a capability.  Set them when an IPI path is actually proven.
         */
        .flags = NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED,
        .chip_id = UINT32_C(0x8142),
        .board_id = UINT32_C(0x24), /* J813, from m1n1's "Board-ID: 0x24" */
        .controller_base = UINT64_C(0x381000000),
        .controller_size = UINT64_C(0x1cc000),
        .event_base = UINT64_C(0x381040000),
        .event_size = UINT64_C(0x4000),
        .event_offset = 0,
        .cap0_offset = 4,
        .maxnumirq_offset = 12,
        .config_offset = UINT32_C(0x10000),
        .nr_irq = 2400,
        .max_irq = 4096,
        .nr_die = 1,
        .max_die = 2,
        .extintrcfg_stride = UINT32_C(0x4a00),
        .intmaskset_stride = UINT32_C(0x4a00),
        .intmaskclear_stride = UINT32_C(0x4a00),
        .hwstate_stride = UINT32_C(0x4a00),
        /*
         * Unmeasured on T8142, and deliberately not copied from T6050.  No
         * consumer reads either field today, and with nr_die == 1 there is no
         * die-to-die arithmetic to get wrong; a wrong non-zero value would be
         * strictly worse than an honest zero.
         */
        .aic_die_offset_stride = 0,
        .aic_soc_offset_stride = 0,
        /*
         * reserved[0] IS THE CPU COUNT.  AIC3 has no main_cpu_count field, so
         * from_aic3() (aic_native.c:133) reads it from here and rejects 0 --
         * a fixture that leaves reserved zeroed fails registration with no
         * hint as to why.  J813 is 10 cores: 6 E + 4 P.
         */
        .reserved = {10, 0, 0, 0},
    };
}

/*
 * Windows' ARM64 PnP interrupt arbiter accepts GSIVs only in [32, 1024).
 * Both lines below sit in GIC's reserved 1024..4095 gap and are refused
 * outright -- observed as problem=12, CM_PROB_NO_VALID_LOG_CONFIG -- so
 * firmware publishes a low legal number and records the true line here.
 *
 * The published numbers were not free choices. A walk of every ADT node
 * carrying an `interrupts` property on this machine found 443 distinct lines,
 * 249 of them inside [32, 1024), and neither 995 nor 996 among them. That has
 * to be checked rather than assumed: translation is otherwise the identity, so
 * publishing a number that is ALSO a live physical line would silently deliver
 * some other device's interrupts under this device's INTID. 997 was added for
 * usb-drd0 on 2026-08-15 by re-running the same walk: of 980..999 only 984 is
 * claimed, so 997 is free.
 *
 * usb-drd0's ADT `interrupts` is <1511 1512 1513 1514 1489> and 1511, index 0,
 * is the DWC3/xHCI controller line -- the same index T8103 published as its
 * lone 777. Only the left port is aliased: usb-drd1 carries the debug proxy's
 * own cable and m1n1 removes it from the guest device tree entirely.
 *
 * J414s publishes 37..46 for its own aliases. Those are not portable here --
 * 37 is a real line on T8142.
 */
static const struct ntasi_csrt_alias_entry_v1 t8142_aliases[] = {
    {995, 1277}, /* dockchannel-mtp: built-in keyboard + trackpad */
    {996, 1155}, /* ans: internal NVMe storage */
    {997, 1511}, /* usb-drd0: left Type-C port, xHCI host */
};

_Static_assert(sizeof(t8142_aliases) / sizeof(t8142_aliases[0]) ==
                   NTASI_AIC3_T8142_ALIAS_COUNT,
               "T8142 alias count must match the declared constant");

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t8142_aliases(size_t *count)
{
    *count = sizeof(t8142_aliases) / sizeof(t8142_aliases[0]);
    return t8142_aliases;
}

/*
 * T6031 / J516c (MacBook Pro 16-inch, M3 Max, 16 CPU cores).
 * Live Aura boot summary:
 *   "AIC3 with 1/2 dies, 2528/4096 IRQs, reg_size:40004, config:10000,
 *    extintrcfg_stride:04a00, intmaskset_stride:04a00, intmaskclear_stride:04a00"
 * ADT /arm-io/aic reg[0] (parent offset 0x200000000): 0x292400000 size 0x1cc000.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t6031_fixture(void)
{
    return (struct ntasi_aic3_csrt_v1){
        .signature = NTASI_AIC3_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic3_csrt_v1),
        .abi_major = NTASI_AIC3_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC3_CSRT_ABI_MINOR,
        .aic_version = 3,
        .flags = NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED,
        .chip_id = UINT32_C(0x6031),
        .board_id = UINT32_C(0x46), /* J516c */
        .controller_base = UINT64_C(0x292400000),
        .controller_size = UINT64_C(0x1cc000),
        .event_base = UINT64_C(0x292440000),
        .event_size = UINT64_C(0x4000),
        .event_offset = 0,
        .cap0_offset = 4,
        .maxnumirq_offset = 12,
        .config_offset = UINT32_C(0x10000),
        .nr_irq = 2528,
        .max_irq = 4096,
        .nr_die = 1,
        .max_die = 2,
        .extintrcfg_stride = UINT32_C(0x4a00),
        .intmaskset_stride = UINT32_C(0x4a00),
        .intmaskclear_stride = UINT32_C(0x4a00),
        .hwstate_stride = UINT32_C(0x4a00),
        .aic_die_offset_stride = 0,
        .aic_soc_offset_stride = 0,
        .reserved = {16, 0, 0, 0},
    };
}

/*
 * T6031 / J516c published-GSIV <-> physical-AIC-line aliases, bit-identical to
 * hv_aic_aliases_t6031[] in aura src/hv/windows/hv_aic_alias.c for every line
 * >= 1024. (dockchannel-mtp uses physical line 676 < 1024: identity mapped.)
 */
static const struct ntasi_csrt_alias_entry_v1 t6031_aliases[] = {
    {996, 2366}, /* ans: internal NVMe storage (below m1n1 SWIRQ base 2400) */
    {997, 1362}, /* usb-drd0: Type-C port 0 xHCI host */
    {995, 1390}, /* usb-drd1: Type-C port 1 xHCI host */
    {994, 1418}, /* usb-drd2: Type-C port 2 xHCI host */
    {993, 1032}, /* dcp: display coprocessor ASC recv-not-empty */
    {992, 1246}, /* gfx-asc: G15C GPU ASC recv-not-empty */
    {991, 1303}, /* uart0: serial console (COM0) */
    {990, 1366}, /* dart-usb0: USB0 DART fault */
    {989, 1394}, /* dart-usb1: USB1 DART fault */
    {988, 1422}, /* dart-usb2: USB2 DART fault */
    {987, 1540}, /* acio0: USB4/TBT NHI TX ring 0 */
    {986, 1552}, /* acio0: USB4/TBT NHI RX ring 0 */
    {985, 1567}, /* dart-acio0: ACIO0 DART fault */
    {982, 1347}, /* apciec0: TBT PCIe0 port 0 link/controller */
    {981, 1348}, /* dart-apciec0: TBT PCIe0 DART fault */
    {980, 1588}, /* acio1: USB4/TBT NHI TX ring 0 */
    {979, 1600}, /* acio1: USB4/TBT NHI RX ring 0 */
    {977, 1615}, /* dart-acio1: ACIO1 DART fault */
    {976, 1375}, /* apciec1: TBT PCIe1 port 0 link/controller */
    {975, 1376}, /* dart-apciec1: TBT PCIe1 DART fault */
    {974, 1636}, /* acio2: USB4/TBT NHI TX ring 0 */
    {973, 1648}, /* acio2: USB4/TBT NHI RX ring 0 */
    {972, 1663}, /* dart-acio2: ACIO2 DART fault */
    {971, 1403}, /* apciec2: TBT PCIe2 port 0 link/controller */
    {970, 1404}, /* dart-apciec2: TBT PCIe2 DART fault */
};

_Static_assert(sizeof(t6031_aliases) / sizeof(t6031_aliases[0]) ==
                   NTASI_AIC3_T6031_ALIAS_COUNT,
               "T6031 alias count must match the declared constant");

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t6031_aliases(size_t *count)
{
    *count = sizeof(t6031_aliases) / sizeof(t6031_aliases[0]);
    return t6031_aliases;
}

/*
 * T6030 / J514s (MacBook Pro 14-inch, M3 Pro, Mac15,6, Board-ID 0x04).
 * Live Aura boot summary:
 *   "AIC: Version 3 @ 0x351000000"
 *   "AIC3 with 1/8 dies, 1920/4096 IRQs, reg_size:40004, config:10000,
 *    extintrcfg_stride:00000, intmaskset_stride:00000, intmaskclear_stride:00000"
 * Live macOS 27.3 ADT /arm-io/aic reg[0]: 0x351000000 size 0x184000.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t6030_fixture(void)
{
    return (struct ntasi_aic3_csrt_v1){
        .signature = NTASI_AIC3_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic3_csrt_v1),
        .abi_major = NTASI_AIC3_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC3_CSRT_ABI_MINOR,
        .aic_version = 3,
        .flags = NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED,
        .chip_id = UINT32_C(0x6030),
        .board_id = UINT32_C(0x04), /* J514s */
        .controller_base = UINT64_C(0x351000000),
        .controller_size = UINT64_C(0x184000),
        .event_base = UINT64_C(0x351040000),
        .event_size = UINT64_C(0x4000),
        .event_offset = 0,
        .cap0_offset = 4,
        .maxnumirq_offset = 12,
        .config_offset = UINT32_C(0x10000),
        .nr_irq = 1920,
        .max_irq = 4096,
        .nr_die = 1,
        .max_die = 8,
        .extintrcfg_stride = 0,
        .intmaskset_stride = 0,
        .intmaskclear_stride = 0,
        .hwstate_stride = 0,
        .aic_die_offset_stride = 0,
        .aic_soc_offset_stride = 0,
        .reserved = {12, 0, 0, 0},
    };
}

/*
 * T6030 / J514s published-GSIV <-> physical-AIC-line aliases for lines >= 1024.
 * Bit-identical to hv_aic_aliases_t6030[] in aura src/hv/windows/hv_aic_alias.c.
 * Note: ANS (851), UART0 (866), SMC (554..557), dockchannel-mtp (939),
 * dart-mtp (937), DCP (589..592), SGX (815..838) are all < 1020 and
 * identity-mapped. All published GSIVs below were verified free in the live
 * J514s macOS 27.3 ADT.
 */
static const struct ntasi_csrt_alias_entry_v1 t6030_aliases[] = {
    {997, 1087}, /* usb-drd0: Type-C port 0 xHCI host */
    {995, 1145}, /* usb-drd1: Type-C port 1 xHCI host */
    {994, 1203}, /* usb-drd2: Type-C port 2 xHCI host */
    {990, 1091}, /* dart-usb0: USB0 DART fault */
    {989, 1149}, /* dart-usb1: USB1 DART fault */
    {988, 1207}, /* dart-usb2: USB2 DART fault */
    /* USB4 / ACIO / TBT PCIe (all 21 physical lines >= 1024; 971/972 skipped for apr) */
    {987, 1131}, /* acio-cpu0: ACIO0 RTKit mailbox recv-not-empty */
    {986, 1130}, /* acio-cpu0: ACIO0 RTKit mailbox recv-empty */
    {985, 1111}, /* acio0: USB4/TBT NHI RX ring 0 */
    {984, 1099}, /* acio0: USB4/TBT NHI TX ring 0 */
    {983, 1126}, /* dart-acio0: ACIO0 DART fault */
    {982, 1076}, /* apciec0: TBT PCIe0 port 0 link/controller */
    {981, 1077}, /* dart-apciec0: TBT PCIe0 DART fault */
    {980, 1189}, /* acio-cpu1: ACIO1 RTKit mailbox recv-not-empty */
    {979, 1188}, /* acio-cpu1: ACIO1 RTKit mailbox recv-empty */
    {978, 1169}, /* acio1: USB4/TBT NHI RX ring 0 */
    {977, 1157}, /* acio1: USB4/TBT NHI TX ring 0 */
    {976, 1184}, /* dart-acio1: ACIO1 DART fault */
    {975, 1134}, /* apciec1: TBT PCIe1 port 0 link/controller */
    {974, 1135}, /* dart-apciec1: TBT PCIe1 DART fault */
    {973, 1247}, /* acio-cpu2: ACIO2 RTKit mailbox recv-not-empty */
    {970, 1246}, /* acio-cpu2: ACIO2 RTKit mailbox recv-empty */
    {969, 1227}, /* acio2: USB4/TBT NHI RX ring 0 */
    {968, 1215}, /* acio2: USB4/TBT NHI TX ring 0 */
    {967, 1242}, /* dart-acio2: ACIO2 DART fault */
    {966, 1192}, /* apciec2: TBT PCIe2 port 0 link/controller */
    {965, 1193}, /* dart-apciec2: TBT PCIe2 DART fault */
};

_Static_assert(sizeof(t6030_aliases) / sizeof(t6030_aliases[0]) ==
                   NTASI_AIC3_T6030_ALIAS_COUNT,
               "T6030 alias count must match the declared constant");

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t6030_aliases(size_t *count)
{
    *count = sizeof(t6030_aliases) / sizeof(t6030_aliases[0]);
    return t6030_aliases;
}

/*
 * T8122 / J613 (MacBook Air 13-inch, M3, Mac15,12, Board-ID 0x30).
 * Public m1n1 boot log of the same board:
 *   "AIC3 with 1/8 dies, 1600/4096 IRQs, reg_size:40004, config:10000",
 *   all strides zero.
 * Public macOS 27.3 J613 ADT (adt-collection) /arm-io/aic reg[0]:
 *   0x2d1000000 size 0x184000, aic-iack-offset 0x40000.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t8122_fixture(void)
{
    return (struct ntasi_aic3_csrt_v1){
        .signature = NTASI_AIC3_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic3_csrt_v1),
        .abi_major = NTASI_AIC3_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC3_CSRT_ABI_MINOR,
        .aic_version = 3,
        .flags = NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED,
        .chip_id = UINT32_C(0x8122),
        .board_id = UINT32_C(0x30), /* J613 */
        .controller_base = UINT64_C(0x2d1000000),
        .controller_size = UINT64_C(0x184000),
        .event_base = UINT64_C(0x2d1040000),
        .event_size = UINT64_C(0x4000),
        .event_offset = 0,
        .cap0_offset = 4,
        .maxnumirq_offset = 12,
        .config_offset = UINT32_C(0x10000),
        .nr_irq = 1600,
        .max_irq = 4096,
        .nr_die = 1,
        .max_die = 8,
        .extintrcfg_stride = 0,
        .intmaskset_stride = 0,
        .intmaskclear_stride = 0,
        .hwstate_stride = 0,
        .aic_die_offset_stride = 0,
        .aic_soc_offset_stride = 0,
        .reserved = {8, 0, 0, 0},
    };
}

/*
 * T8122 / J613 published-GSIV <-> physical-AIC-line aliases.
 * Bit-identical to hv_aic_aliases_t8122[] in aura src/hv/windows/hv_aic_alias.c.
 * usb-drd0 (972) and dart-usb0 (976) are < 1020 and identity-mapped; port 1's
 * lines are not. J514s's published numbers must not be reused here: J613's
 * ADT assigns several of them to real devices. 982 and 983 are unused in it.
 * USB4/ACIO lines >= 1020 get aliases when those devices are published.
 */
static const struct ntasi_csrt_alias_entry_v1 t8122_aliases[] = {
    {983, 1030}, /* usb-drd1: Type-C port 1 xHCI host */
    {982, 1034}, /* dart-usb1: USB1 DART fault */
};

_Static_assert(sizeof(t8122_aliases) / sizeof(t8122_aliases[0]) ==
                   NTASI_AIC3_T8122_ALIAS_COUNT,
               "T8122 alias count must match the declared constant");

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t8122_aliases(size_t *count)
{
    *count = sizeof(t8122_aliases) / sizeof(t8122_aliases[0]);
    return t8122_aliases;
}

/*
 * T8152 / J804 (MacBook Pro 14-inch, M6, Mac18,1, Board-ID 0x22, 12 cores).
 * Live T8152 AIC3 readback & 27.2 J804 ADT:
 *   controller_base   0x301000000, size 0x1cc000
 *   event_base        0x301040000 (aic-iack-offset 0x40000), size 0x4000
 *   cap0              nr_irq = 2400, nr_die = 1
 *   maxnumirq         max_irq = 4096, max_die = 4
 *   config_offset     0x10000
 *   strides           0x4a00 (extintrcfg, intmaskset, intmaskclear, hwstate)
 *   reserved[0]       12 CPUs (6 E + 2 P + 4 M)
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t8152_fixture(void)
{
    return (struct ntasi_aic3_csrt_v1){
        .signature = NTASI_AIC3_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic3_csrt_v1),
        .abi_major = NTASI_AIC3_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC3_CSRT_ABI_MINOR,
        .aic_version = 3,
        .flags = NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED,
        .chip_id = UINT32_C(0x8152),
        .board_id = UINT32_C(0x22), /* J804 */
        .controller_base = UINT64_C(0x301000000),
        .controller_size = UINT64_C(0x1cc000),
        .event_base = UINT64_C(0x301040000),
        .event_size = UINT64_C(0x4000),
        .event_offset = 0,
        .cap0_offset = 4,
        .maxnumirq_offset = 12,
        .config_offset = UINT32_C(0x10000),
        .nr_irq = 2400,
        .max_irq = 4096,
        .nr_die = 1,
        .max_die = 4,
        .extintrcfg_stride = UINT32_C(0x4a00),
        .intmaskset_stride = UINT32_C(0x4a00),
        .intmaskclear_stride = UINT32_C(0x4a00),
        .hwstate_stride = UINT32_C(0x4a00),
        .aic_die_offset_stride = 0,
        .aic_soc_offset_stride = 0,
        .reserved = {12, 0, 0, 0},
    };
}

/*
 * T8152 / J804 published-GSIV <-> physical-AIC-line aliases for lines >= 1024.
 * All published GSIVs lie in [980, 998] (verified unused in live 27.2 J804 ADT)
 * and skip 990/991/992 so they never collide with carrier AHCI/Input/Scanout.
 * Must stay bit-identical to aura src/hv/windows/hv_aic_alias.c and Mu's
 * T8152FamilyPkg/AcpiTables/CSRT.aslc.
 */
static const struct ntasi_csrt_alias_entry_v1 t8152_aliases[] = {
    {995, 1692}, /* usb-drd1: left-rear USB-C, dwc3 xHCI */
    {996, 1349}, /* ans: internal NVMe storage */
    {997, 1834}, /* usb-drd3: right USB-C, dwc3 xHCI */
    {994, 1500}, /* mtp: ASCWrap-v8 recv-not-empty */
    {998, 1501}, /* mtp: ASCWrap-v8 send-empty */
    {993, 1397}, /* uart0: serial console */
    {989, 1679}, /* dart-usb1: USB1 DART fault */
    {988, 1821}, /* dart-usb3: USB3 DART fault */
    {987, 1712}, /* acio1: USB4/TBT NHI TX ring 0 */
    {986, 1700}, /* acio1: USB4/TBT NHI RX ring 0 */
    {985, 1727}, /* dart-acio1: ACIO1 DART fault */
    {984, 1681}, /* dart-apciec1: TBT PCIe1 DART fault */
    {983, 1854}, /* acio3: USB4/TBT NHI TX ring 0 */
    {982, 1842}, /* acio3: USB4/TBT NHI RX ring 0 */
    {981, 1869}, /* dart-acio3: ACIO3 DART fault */
    {980, 1823}, /* dart-apciec3: TBT PCIe3 DART fault */
};

_Static_assert(sizeof(t8152_aliases) / sizeof(t8152_aliases[0]) ==
                   NTASI_AIC3_T8152_ALIAS_COUNT,
               "T8152 alias count must match the declared constant");

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t8152_aliases(size_t *count)
{
    *count = sizeof(t8152_aliases) / sizeof(t8152_aliases[0]);
    return t8152_aliases;
}

/*
 * T8132 / J713 (MacBook Air 13-inch, M4, Mac16,12, Board-ID 0x2c, 10 cores:
 * 6 E + 4 P). Live 27.2 J713 & J773g ADTs (/arm-io/aic reg[0] 0x381000000
 * size 0x1cc000, aic-iack-offset 0x40000, config 0x10000, strides 0x4a00).
 * nr_irq = 1792 is provisional pending first live CAP0 readout.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t8132_fixture(void)
{
    return (struct ntasi_aic3_csrt_v1){
        .signature = NTASI_AIC3_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic3_csrt_v1),
        .abi_major = NTASI_AIC3_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC3_CSRT_ABI_MINOR,
        .aic_version = 3,
        .flags = NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED,
        .chip_id = UINT32_C(0x8132),
        .board_id = UINT32_C(0x2c), /* J713 */
        .controller_base = UINT64_C(0x381000000),
        .controller_size = UINT64_C(0x1cc000),
        .event_base = UINT64_C(0x381040000),
        .event_size = UINT64_C(0x4000),
        .event_offset = 0,
        .cap0_offset = 4,
        .maxnumirq_offset = 12,
        .config_offset = UINT32_C(0x10000),
        .nr_irq = NTASI_AIC3_T8132_NR_IRQ,
        .max_irq = 4096,
        .nr_die = 1,
        .max_die = 2,
        .extintrcfg_stride = UINT32_C(0x4a00),
        .intmaskset_stride = UINT32_C(0x4a00),
        .intmaskclear_stride = UINT32_C(0x4a00),
        .hwstate_stride = UINT32_C(0x4a00),
        .aic_die_offset_stride = 0,
        .aic_soc_offset_stride = 0,
        .reserved = {10, 0, 0, 0},
    };
}

/*
 * T8132 published-GSIV <-> physical-AIC-line aliases for lines >= 1024.
 * All 32 published GSIVs are union-free across live 27.2 J713 and J773g ADTs
 * and must stay bit-identical to hv_aic_aliases_t8132[] in Aura and
 * T8132FamilyPkg/AcpiTables/CSRT.aslc in Project Mu.
 */
static const struct ntasi_csrt_alias_entry_v1 t8132_aliases[] = {
    {980, 1046}, /* uart0: serial console */
    {981, 1093}, /* dockchannel-mtp: keyboard + trackpad */
    {982, 1091}, /* dart-mtp: MTP DART fault */
    {983, 1279}, /* usb-drd0: Type-C port 0 xHCI host */
    {984, 1341}, /* usb-drd1: Type-C port 1 xHCI host */
    {985, 1403}, /* usb-drd2: Type-C port 2 xHCI host (J773g/J604/J624) */
    {986, 1465}, /* usb-drd3: Type-C port 3 xHCI host (J773g/J624) */
    {987, 1283}, /* dart-usb0: USB0 DART fault */
    {988, 1345}, /* dart-usb1: USB1 DART fault */
    {989, 1407}, /* dart-usb2: USB2 DART fault */
    {991, 1469}, /* dart-usb3: USB3 DART fault */
    {971, 1317}, /* acio-cpu0: ACIO0 RTKit recv-not-empty */
    {972, 1316}, /* acio-cpu0: ACIO0 RTKit recv-empty */
    {973, 1287}, /* acio0: USB4/TBT NHI TX ring 0 */
    {974, 1299}, /* acio0: USB4/TBT NHI RX ring 0 */
    {968, 1314}, /* dart-acio0: ACIO0 DART fault */
    {969, 1267}, /* apciec0: TBT PCIe0 port 0 link/controller */
    {960, 1268}, /* dart-apciec0: TBT PCIe0 DART fault */
    {961, 1379}, /* acio-cpu1: ACIO1 RTKit recv-not-empty */
    {962, 1378}, /* acio-cpu1: ACIO1 RTKit recv-empty */
    {956, 1349}, /* acio1: USB4/TBT NHI TX ring 0 */
    {957, 1361}, /* acio1: USB4/TBT NHI RX ring 0 */
    {958, 1376}, /* dart-acio1: ACIO1 DART fault */
    {959, 1329}, /* apciec1: TBT PCIe1 port 0 link/controller */
    {950, 1330}, /* dart-apciec1: TBT PCIe1 DART fault */
    {951, 1503}, /* acio-cpu3: ACIO3 RTKit recv-not-empty (J773g) */
    {952, 1502}, /* acio-cpu3: ACIO3 RTKit recv-empty (J773g) */
    {953, 1473}, /* acio3: USB4/TBT NHI TX ring 0 (J773g) */
    {954, 1485}, /* acio3: USB4/TBT NHI RX ring 0 (J773g) */
    {946, 1500}, /* dart-acio3: ACIO3 DART fault (J773g) */
    {947, 1453}, /* apciec3: TBT PCIe3 port 0 link/controller (J773g) */
    {944, 1454}, /* dart-apciec3: TBT PCIe3 DART fault (J773g) */
};

_Static_assert(sizeof(t8132_aliases) / sizeof(t8132_aliases[0]) ==
                   NTASI_AIC3_T8132_ALIAS_COUNT,
               "T8132 alias count must match the declared constant");

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t8132_aliases(size_t *count)
{
    *count = sizeof(t8132_aliases) / sizeof(t8132_aliases[0]);
    return t8132_aliases;
}

/*
 * T6040 / J616s (MacBook Pro 16-inch, M4 Pro, Mac16,7, Board-ID 0x06, 14 cores:
 * 4 E + 5 P + 5 P). Live 26.6.2 J616s & J616c ADTs (/arm-io/aic reg[0]
 * 0x502400000 size 0x184000, aic-iack-offset 0x40000, config 0x10000,
 * strides 0x4a00). nr_irq = 2688 is provisional pending first live CAP0 readout.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t6040_fixture(void)
{
    return (struct ntasi_aic3_csrt_v1){
        .signature = NTASI_AIC3_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic3_csrt_v1),
        .abi_major = NTASI_AIC3_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC3_CSRT_ABI_MINOR,
        .aic_version = 3,
        .flags = NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED,
        .chip_id = UINT32_C(0x6040),
        .board_id = UINT32_C(0x06), /* J616s */
        .controller_base = UINT64_C(0x502400000),
        .controller_size = UINT64_C(0x184000),
        .event_base = UINT64_C(0x502440000),
        .event_size = UINT64_C(0x4000),
        .event_offset = 0,
        .cap0_offset = 4,
        .maxnumirq_offset = 12,
        .config_offset = UINT32_C(0x10000),
        .nr_irq = NTASI_AIC3_T6040_NR_IRQ,
        .max_irq = 4096,
        .nr_die = 1,
        .max_die = 2,
        .extintrcfg_stride = UINT32_C(0x4a00),
        .intmaskset_stride = UINT32_C(0x4a00),
        .intmaskclear_stride = UINT32_C(0x4a00),
        .hwstate_stride = UINT32_C(0x4a00),
        .aic_die_offset_stride = 0,
        .aic_soc_offset_stride = 0,
        .reserved = {14, 0, 0, 0},
    };
}

/*
 * T6041 / J616c (MacBook Pro 16-inch, M4 Max, Mac16,5, Board-ID 0x06, 16 cores:
 * 4 E + 6 P + 6 P). Identical AIC3 MMIO geometry to T6040 with 16 CPUs.
 */
struct ntasi_aic3_csrt_v1 ntasi_aic3_t6041_fixture(void)
{
    struct ntasi_aic3_csrt_v1 payload = ntasi_aic3_t6040_fixture();
    payload.chip_id = UINT32_C(0x6041);
    payload.reserved[0] = 16;
    return payload;
}

/*
 * T6040 / T6041 published-GSIV <-> physical-AIC-line aliases for lines >= 1024.
 * All 27 published GSIVs are union-free across live 26.6.2 J616s and J616c ADTs
 * (996..999 are occupied by /arm-io/smc and never reused) and must stay
 * bit-identical to hv_aic_aliases_t6040[] in Aura and
 * T6040FamilyPkg/AcpiTables/CSRT.aslc in Project Mu.
 */
static const struct ntasi_csrt_alias_entry_v1 t6040_aliases[] = {
    {995, 2583}, /* ans: internal NVMe storage (interrupts[4]) */
    {994, 1619}, /* usb-drd0: Type-C port 0 xHCI host */
    {993, 1651}, /* usb-drd1: Type-C port 1 xHCI host */
    {992, 1683}, /* usb-drd2: Type-C port 2 xHCI host */
    {984, 1144}, /* dcp: display coprocessor ASC recv-not-empty */
    {983, 1502}, /* gfx-asc: G16S/G16C GPU ASC recv-not-empty */
    {982, 1559}, /* uart0: serial console */
    {981, 1623}, /* dart-usb0: USB0 DART fault */
    {980, 1655}, /* dart-usb1: USB1 DART fault */
    {979, 1687}, /* dart-usb2: USB2 DART fault */
    {978, 1054}, /* ane0: ANE primary IRQ */
    {977, 1055}, /* dart-ane0: ANE DART fault */
    {976, 1762}, /* acio0: USB4/TBT5 NHI TX ring 0 */
    {975, 1774}, /* acio0: USB4/TBT5 NHI RX ring 0 */
    {974, 1789}, /* dart-acio0: ACIO0 DART fault */
    {973, 1605}, /* apciec0: TBT PCIe0 port 0 link/controller */
    {972, 1606}, /* dart-apciec0: TBT PCIe0 DART fault */
    {967, 1810}, /* acio1: USB4/TBT5 NHI TX ring 0 */
    {966, 1822}, /* acio1: USB4/TBT5 NHI RX ring 0 */
    {965, 1837}, /* dart-acio1: ACIO1 DART fault */
    {964, 1637}, /* apciec1: TBT PCIe1 port 0 link/controller */
    {963, 1638}, /* dart-apciec1: TBT PCIe1 DART fault */
    {962, 1858}, /* acio2: USB4/TBT5 NHI TX ring 0 */
    {933, 1870}, /* acio2: USB4/TBT5 NHI RX ring 0 */
    {932, 1885}, /* dart-acio2: ACIO2 DART fault */
    {931, 1669}, /* apciec2: TBT PCIe2 port 0 link/controller */
    {930, 1670}, /* dart-apciec2: TBT PCIe2 DART fault */
};

_Static_assert(sizeof(t6040_aliases) / sizeof(t6040_aliases[0]) ==
                   NTASI_AIC3_T6040_ALIAS_COUNT,
               "T6040 alias count must match the declared constant");

const struct ntasi_csrt_alias_entry_v1 *ntasi_aic3_t6040_aliases(size_t *count)
{
    *count = sizeof(t6040_aliases) / sizeof(t6040_aliases[0]);
    return t6040_aliases;
}
