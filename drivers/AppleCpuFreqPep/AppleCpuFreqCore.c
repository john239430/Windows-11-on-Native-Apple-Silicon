/* SPDX-License-Identifier: MIT */
/* Portable multi-SoC Apple Silicon CPU DVFS & thermal throttling core. */

#include "AppleCpuFreqCore.h"
#include "AppleAdtCore.h"

/* ---- SoC OPP & SMC Sensor Tables ----------------------------------------- */

/* T8103 (Apple M1 / J313, J293, J274, J456) cluster OPP ladders.
 * Matches Linux t8103.dtsi (ecluster_opp 1..5, pcluster_opp 1..12 non-turbo;
 * opp13..15 3096..3204 MHz require CPU deep-sleep core-count gating). */
static const uint32_t kT8103EcpuMhz[6] = {
    0u, 600u, 972u, 1332u, 1704u, 2064u
};
static const uint32_t kT8103PcpuMhz[13] = {
    0u,    600u,  828u,  1056u, 1284u, 1500u, 1728u,
    1956u, 2184u, 2388u, 2592u, 2772u, 2988u
};
static const char kT8103DieKeys[5][4] = {
    { 'T', 'p', '0', '1' },
    { 'T', 'p', '0', '5' },
    { 'T', 'p', '0', '9' },
    { 'T', 'g', '0', '5' },
    { 'T', 'g', '0', 'f' },
};
static const char kT8103SkinKeys[2][4] = {
    { 'T', 's', '0', 'P' },
    { 'T', 's', '0', 'S' },
};

/* T8152 (Apple M6 / J804) cluster OPP ladders. Index 0 unused; state 1 = 300 MHz;
 * states 2..8 (ECPU0) and 2..21 (PCPU0) match ADT voltage-states1/5-sram. */
static const uint32_t kT8152EcpuMhz[9] = {
    0u, 300u, 972u, 1152u, 1584u, 1980u, 2304u, 2640u, 2940u
};
static const uint32_t kT8152PcpuMhz[22] = {
    0u,    300u,  1440u, 1728u, 2040u, 2340u, 2640u, 2940u,
    3216u, 3468u, 3696u, 3924u, 4092u, 4272u, 4416u, 4476u,
    4512u, 4536u, 4584u, 4644u, 4692u, 4788u
};
static const char kT8152DieKeys[4][4] = {
    { 'T', 'V', 'D', '0' },
    { 'T', 'p', '0', '0' },
    { 'T', 'g', '0', '4' },
    { 'T', 'a', '0', '0' },
};
static const char kT8152SkinKeys[2][4] = {
    { 'T', 's', '0', 'P' },
    { 'T', 's', '1', 'P' },
};

/* T8142 (Apple M5) cluster OPP ladders. Index 0 unused; state 1 = 300 MHz.
 * E8 (2964 MHz) and E9 (3048 MHz) match ADT pmgr J813_CPU_OPP_KHZ[0]. */
static const uint32_t kT8142EcpuMhz[10] = {
    0u, 300u, 972u, 1152u, 1584u, 1992u, 2352u, 2700u, 2964u, 3048u
};
static const uint32_t kT8142PcpuMhz[21] = {
    0u, 300u, 1308u, 1608u, 1932u, 2220u, 2508u, 2820u, 3072u, 3300u, 3516u,
    3720u, 3876u, 4020u, 4176u, 4248u, 4272u, 4332u, 4428u, 4416u, 4464u
};
static const char kT8142DieKeys[4][4] = {
    { 'T', 'V', 'D', '0' },
    { 'T', 'p', '0', '0' },
    { 'T', 'g', '0', '4' },
    { 'T', 'a', '0', '0' },
};
static const char kT8142SkinKeys[2][4] = {
    { 'T', 's', '0', 'P' },
    { 'T', 's', '1', 'P' },
};

/* T6030 (Apple M3 Pro / J514s) cluster OPP ladders from live pmgr ADT
 * voltage-states1-sram (8 ECPU states) and voltage-states5-sram (20 PCPU states). */
static const uint32_t kT6030EcpuMhz[9] = {
    0u, 744u, 1044u, 1476u, 2004u, 2268u, 2448u, 2640u, 2748u
};
static const uint32_t kT6030PcpuMhz[21] = {
    0u,    696u,  1092u, 1356u, 1596u, 1884u, 2172u, 2424u,
    2616u, 2808u, 2988u, 3144u, 3288u, 3420u, 3576u, 3624u,
    3708u, 3780u, 3864u, 3960u, 4056u
};

/* T6031 (Apple M3 Max) cluster OPP ladders. */
static const uint32_t kT6031EcpuMhz[7] = {
    0u, 1020u, 1320u, 1704u, 2088u, 2484u, 2568u
};
static const uint32_t kT6031PcpuMhz[22] = {
    0u,    1092u, 1092u, 1356u, 1596u, 1884u, 2172u, 2424u,
    2616u, 2808u, 2988u, 3144u, 3288u, 3420u, 3516u, 3576u,
    3624u, 3708u, 3780u, 3864u, 3960u, 4056u
};
static const char kT6031DieKeys[10][4] = {
    { 'T', 'V', 'D', '0' }, { 'T', 'p', '0', 'b' },
    { 'T', 'p', '2', 'A' }, { 'T', 'f', '0', '4' },
    { 'T', 'f', '4', '4' }, { 'T', 'g', '0', '4' },
    { 'T', 'g', '0', 'C' }, { 'T', 'g', '1', '6' },
    { 'T', 'g', '2', '1' }, { 'T', 'g', '3', '3' },
};

/* ---- Declarative SoC Profiles -------------------------------------------- */

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8142 = {
    .ChipId = 0x8142u,
    .Name = "Apple M5 (T8142)",
    .DomainCount = 2u,
    .MaxCpus = 10u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = false,
    .StepUpOnly = true,
    .AcpiPathKind = AppleCpuFreqAcpiPathCluCpu,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 6u,
            /* State 1 is the 300 MHz floor; never request below state 2 on T8142. */
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 9u,
            .SkipStateMask = 0u,
            .StateTableLen = 10u,
            .StateMhz = kT8142EcpuMhz,
            .ThermalMaxState = { 9u, 7u, 6u, 5u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 6u,
            .Members = 4u,
            /* State 1 is the 300 MHz floor; never request below state 2 on T8142. */
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            /* P19 (4416 MHz @ 1125 mV) is dominated by P18 (4428 MHz @ 1090 mV). */
            .SkipStateMask = (1u << 19),
            .StateTableLen = 21u,
            .StateMhz = kT8142PcpuMhz,
            .ThermalMaxState = { 20u, 12u, 10u, 9u },
        },
    },
    .Thermal = {
        /* T8142 (M5) hardware emergency clock-stretching engages at 100.4 C and
         * cuts P-core effective rate by ~35% while still burning P18 voltage.
         * Step voltage/OPP down early at 85/91/95.5 C to stay below the HW
         * clamp and sustain unstretched 3.30-3.88 GHz on sustained all-core
         * loads while preserving full 4.46 GHz P20 turbo for single-core and
         * short bursts. */
        .DieWarmUpDc = 850,  .DieWarmDnDc = 810,
        .DieHotUpDc  = 910,  .DieHotDnDc  = 870,
        .DieCritUpDc = 955,  .DieCritDnDc = 920,
        .UseSkinTemp = true,
        .SkinWarmUpDc = 480, .SkinWarmDnDc = 450,
        .SkinHotUpDc  = 520, .SkinHotDnDc  = 490,
        .SkinCritUpDc = 560, .SkinCritDnDc = 530,
        .DieSmcKeyCount = 4u,
        .DieSmcKeys = kT8142DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8142SkinKeys,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6031 = {
    .ChipId = 0x6031u,
    .Name = "Apple M3 Max (T6031)",
    .DomainCount = 3u,
    .MaxCpus = 16u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathDieCl0C0,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 1u,
            .MaxState = 6u,
            .SkipStateMask = 0u,
            .StateTableLen = 7u,
            .StateMhz = kT6031EcpuMhz,
            .ThermalMaxState = { 6u, 5u, 4u, 2u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 21u,
            .SkipStateMask = 0u,
            .StateTableLen = 22u,
            .StateMhz = kT6031PcpuMhz,
            .ThermalMaxState = { 21u, 18u, 13u, 8u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 10u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 21u,
            .SkipStateMask = 0u,
            .StateTableLen = 22u,
            .StateMhz = kT6031PcpuMhz,
            .ThermalMaxState = { 21u, 18u, 13u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 10u,
        .DieSmcKeys = kT6031DieKeys,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8152 = {
    .ChipId = 0x8152u,
    .Name = "Apple M6 (T8152)",
    .DomainCount = 2u,
    .MaxCpus = 12u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = false,
    .StepUpOnly = true,
    .AcpiPathKind = AppleCpuFreqAcpiPathT8152,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 8u,
            .SkipStateMask = 0u,
            .StateTableLen = 9u,
            .StateMhz = kT8152EcpuMhz,
            .ThermalMaxState = { 8u, 7u, 6u, 5u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 6u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 21u,
            .SkipStateMask = 0u,
            .StateTableLen = 22u,
            .StateMhz = kT8152PcpuMhz,
            .ThermalMaxState = { 21u, 14u, 11u, 9u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 850,  .DieWarmDnDc = 810,
        .DieHotUpDc  = 910,  .DieHotDnDc  = 870,
        .DieCritUpDc = 955,  .DieCritDnDc = 920,
        .UseSkinTemp = true,
        .SkinWarmUpDc = 480, .SkinWarmDnDc = 450,
        .SkinHotUpDc  = 520, .SkinHotDnDc  = 490,
        .SkinCritUpDc = 560, .SkinCritDnDc = 530,
        .DieSmcKeyCount = 4u,
        .DieSmcKeys = kT8152DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8152SkinKeys,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6030 = {
    .ChipId = 0x6030u,
    .Name = "Apple M3 Pro (T6030)",
    .DomainCount = 2u,
    .MaxCpus = 12u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathDieCl0C0,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 8u,
            .SkipStateMask = 0u,
            .StateTableLen = 9u,
            .StateMhz = kT6030EcpuMhz,
            .ThermalMaxState = { 8u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 6u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            .SkipStateMask = 0u,
            .StateTableLen = 21u,
            .StateMhz = kT6030PcpuMhz,
            .ThermalMaxState = { 20u, 17u, 13u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 10u,
        .DieSmcKeys = kT6031DieKeys,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8103 = {
    .ChipId = 0x8103u,
    .Name = "Apple M1 (T8103)",
    .DomainCount = 2u,
    .MaxCpus = 8u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = false,
    .HasDesired2 = true,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathCluCpu,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 5u,
            .SkipStateMask = 0u,
            .StateTableLen = 6u,
            .StateMhz = kT8103EcpuMhz,
            .ThermalMaxState = { 5u, 4u, 3u, 2u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 12u,
            .SkipStateMask = 0u,
            .StateTableLen = 13u,
            .StateMhz = kT8103PcpuMhz,
            .ThermalMaxState = { 12u, 10u, 8u, 6u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 880,  .DieWarmDnDc = 840,
        .DieHotUpDc  = 930,  .DieHotDnDc  = 890,
        .DieCritUpDc = 970,  .DieCritDnDc = 930,
        .UseSkinTemp = true,
        .SkinWarmUpDc = 480, .SkinWarmDnDc = 450,
        .SkinHotUpDc  = 520, .SkinHotDnDc  = 490,
        .SkinCritUpDc = 560, .SkinCritDnDc = 530,
        .DieSmcKeyCount = 5u,
        .DieSmcKeys = kT8103DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8103SkinKeys,
    },
};

static const uint32_t kT6000EcpuMhz[6] = {
    0u, 600u, 972u, 1332u, 1704u, 2064u
};
static const uint32_t kT6000PcpuMhz[16] = {
    0u, 600u, 828u, 1056u, 1296u, 1524u, 1752u, 1980u,
    2208u, 2448u, 2676u, 2904u, 3036u, 3132u, 3168u, 3228u
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6000 = {
    .ChipId = 0x6000u,
    .Name = "Apple M1 Pro (T6000)",
    .DomainCount = 3u,
    .MaxCpus = 10u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = false,
    .HasDesired2 = true,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathDieCl0C0,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 2u,
            .MinState = 1u,
            .LowestNonlinearState = 1u,
            .MaxState = 5u,
            .SkipStateMask = 0u,
            .StateTableLen = 6u,
            .StateMhz = kT6000EcpuMhz,
            .ThermalMaxState = { 5u, 4u, 3u, 2u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 2u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .StateTableLen = 16u,
            .StateMhz = kT6000PcpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 6u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .StateTableLen = 16u,
            .StateMhz = kT6000PcpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 0u,
        .DieSmcKeys = NULL,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6001 = {
    .ChipId = 0x6001u,
    .Name = "Apple M1 Max (T6001)",
    .DomainCount = 3u,
    .MaxCpus = 10u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = false,
    .HasDesired2 = true,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 2u,
            .MinState = 1u,
            .LowestNonlinearState = 1u,
            .MaxState = 5u,
            .SkipStateMask = 0u,
            .StateTableLen = 6u,
            .StateMhz = kT6000EcpuMhz,
            .ThermalMaxState = { 5u, 4u, 3u, 2u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 2u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .StateTableLen = 16u,
            .StateMhz = kT6000PcpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 6u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .StateTableLen = 16u,
            .StateMhz = kT6000PcpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 0u,
        .DieSmcKeys = NULL,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

/* T8112 (Apple M2 / J413, J415, J473, J493) cluster OPP ladders from Linux t8112.dtsi. */
static const uint32_t kT8112EcpuMhz[8] = {
    0u, 600u, 912u, 1284u, 1752u, 2004u, 2256u, 2424u
};
static const uint32_t kT8112PcpuMhz[18] = {
    0u,    660u,  924u,  1188u, 1452u, 1704u, 1968u, 2208u, 2400u,
    2568u, 2724u, 2868u, 2988u, 3096u, 3204u, 3324u, 3408u, 3504u
};
static const char kT8112DieKeys[6][4] = {
    { 'T', 'e', '0', '5' },
    { 'T', 'p', '0', '1' },
    { 'T', 'p', '0', '5' },
    { 'T', 'p', '0', '9' },
    { 'T', 'p', '0', 'D' },
    { 'T', 'g', '0', 'f' },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8112 = {
    .ChipId = 0x8112u,
    .Name = "Apple M2 (T8112)",
    .DomainCount = 2u,
    .MaxCpus = 8u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .StateTableLen = 8u,
            .StateMhz = kT8112EcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .StateTableLen = 18u,
            .StateMhz = kT8112PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 880,  .DieWarmDnDc = 840,
        .DieHotUpDc  = 930,  .DieHotDnDc  = 890,
        .DieCritUpDc = 970,  .DieCritDnDc = 930,
        .UseSkinTemp = true,
        .SkinWarmUpDc = 480, .SkinWarmDnDc = 450,
        .SkinHotUpDc  = 520, .SkinHotDnDc  = 490,
        .SkinCritUpDc = 560, .SkinCritDnDc = 530,
        .DieSmcKeyCount = 6u,
        .DieSmcKeys = kT8112DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8103SkinKeys,
    },
};

/* T6020 / T6021 (Apple M2 Pro / M2 Max) OPP ladders from Linux t602x-common.dtsi. */
static const uint32_t kT6020EcpuMhz[8] = {
    0u, 600u, 912u, 1284u, 1752u, 2004u, 2256u, 2424u
};
static const uint32_t kT6020PcpuMhz[18] = {
    0u,    702u,  948u,  1188u, 1452u, 1704u, 1968u, 2208u, 2400u,
    2568u, 2724u, 2868u, 3000u, 3132u, 3264u, 3360u, 3408u, 3504u
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6020 = {
    .ChipId = 0x6020u,
    .Name = "Apple M2 Pro (T6020)",
    .DomainCount = 3u,
    .MaxCpus = 12u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .StateTableLen = 8u,
            .StateMhz = kT6020EcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .StateTableLen = 18u,
            .StateMhz = kT6020PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 8u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .StateTableLen = 18u,
            .StateMhz = kT6020PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 0u,
        .DieSmcKeys = NULL,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6021 = {
    .ChipId = 0x6021u,
    .Name = "Apple M2 Max (T6021)",
    .DomainCount = 3u,
    .MaxCpus = 12u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .StateTableLen = 8u,
            .StateMhz = kT6020EcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .StateTableLen = 18u,
            .StateMhz = kT6020PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 8u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .StateTableLen = 18u,
            .StateMhz = kT6020PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 0u,
        .DieSmcKeys = NULL,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

/* T8122 (Apple M3 / J504, J613, J615) OPP ladders from Linux t8122.dtsi. */
static const uint32_t kT8122EcpuMhz[8] = {
    0u, 744u, 1044u, 1476u, 2004u, 2268u, 2556u, 2748u
};
static const uint32_t kT8122PcpuMhz[21] = {
    0u,    696u,  1092u, 1356u, 1596u, 1884u, 2172u, 2424u,
    2616u, 2808u, 2988u, 3144u, 3288u, 3420u, 3540u, 3636u,
    3720u, 3780u, 3864u, 3960u, 4056u
};
static const char kT8122DieKeys[6][4] = {
    { 'T', 'e', '0', '5' },
    { 'T', 'e', '0', 'P' },
    { 'T', 'p', '0', '5' },
    { 'T', 'p', '0', 'L' },
    { 'T', 'p', '0', 'b' },
    { 'T', 'p', '0', 'r' },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8122 = {
    .ChipId = 0x8122u,
    .Name = "Apple M3 (T8122)",
    .DomainCount = 2u,
    .MaxCpus = 8u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .StateTableLen = 8u,
            .StateMhz = kT8122EcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            .SkipStateMask = 0u,
            .StateTableLen = 21u,
            .StateMhz = kT8122PcpuMhz,
            .ThermalMaxState = { 20u, 16u, 12u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 880,  .DieWarmDnDc = 840,
        .DieHotUpDc  = 930,  .DieHotDnDc  = 890,
        .DieCritUpDc = 970,  .DieCritDnDc = 930,
        .UseSkinTemp = true,
        .SkinWarmUpDc = 480, .SkinWarmDnDc = 450,
        .SkinHotUpDc  = 520, .SkinHotDnDc  = 490,
        .SkinCritUpDc = 560, .SkinCritDnDc = 530,
        .DieSmcKeyCount = 6u,
        .DieSmcKeys = kT8122DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8103SkinKeys,
    },
};

/* T8132 (Apple M4 / J604, J713, J715, J773g) OPP ladders from Linux t8132.dtsi. */
static const uint32_t kT8132EcpuMhz[9] = {
    0u, 900u, 1080u, 1476u, 1860u, 2172u, 2496u, 2808u, 2892u
};
static const uint32_t kT8132PcpuMhz[21] = {
    0u,    912u,  1260u, 1512u, 1800u, 2088u, 2352u, 2616u,
    2868u, 3096u, 3300u, 3468u, 3624u, 3756u, 3876u, 3936u,
    3984u, 4044u, 4104u, 4416u, 4464u
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8132 = {
    .ChipId = 0x8132u,
    .Name = "Apple M4 (T8132)",
    .DomainCount = 2u,
    .MaxCpus = 10u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = false,
    .HasDesired2 = false,
    .StepUpOnly = true,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 8u,
            .SkipStateMask = 0u,
            .StateTableLen = 9u,
            .StateMhz = kT8132EcpuMhz,
            .ThermalMaxState = { 8u, 6u, 5u, 4u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 6u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            .SkipStateMask = 0u,
            .StateTableLen = 21u,
            .StateMhz = kT8132PcpuMhz,
            .ThermalMaxState = { 20u, 14u, 11u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 880,  .DieWarmDnDc = 840,
        .DieHotUpDc  = 930,  .DieHotDnDc  = 890,
        .DieCritUpDc = 970,  .DieCritDnDc = 930,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 0u,
        .DieSmcKeys = NULL,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

/* T6040 / T6041 (Apple M4 Pro / M4 Max) OPP ladders from Linux t604x/t6040/t6041.dtsi. */
static const uint32_t kT604xEcpuMhz[8] = {
    0u, 1020u, 1404u, 1788u, 2112u, 2352u, 2532u, 2592u
};
static const uint32_t kT6040PcpuMhz[20] = {
    0u,    1260u, 1512u, 1800u, 2088u, 2352u, 2616u, 2868u,
    3096u, 3300u, 3468u, 3624u, 3756u, 3852u, 3924u, 3996u,
    4044u, 4104u, 4416u, 4512u
};
static const uint32_t kT6041PcpuMhz[21] = {
    0u,    1260u, 1512u, 1800u, 2088u, 2352u, 2616u, 2868u,
    3096u, 3300u, 3468u, 3624u, 3756u, 3828u, 3888u, 3948u,
    3996u, 4044u, 4104u, 4416u, 4512u
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6040 = {
    .ChipId = 0x6040u,
    .Name = "Apple M4 Pro (T6040)",
    .DomainCount = 3u,
    .MaxCpus = 16u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .StateTableLen = 8u,
            .StateMhz = kT604xEcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 19u,
            .SkipStateMask = 0u,
            .StateTableLen = 20u,
            .StateMhz = kT6040PcpuMhz,
            .ThermalMaxState = { 19u, 15u, 11u, 8u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 10u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 19u,
            .SkipStateMask = 0u,
            .StateTableLen = 20u,
            .StateMhz = kT6040PcpuMhz,
            .ThermalMaxState = { 19u, 15u, 11u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 0u,
        .DieSmcKeys = NULL,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6041 = {
    .ChipId = 0x6041u,
    .Name = "Apple M4 Max (T6041)",
    .DomainCount = 3u,
    .MaxCpus = 16u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .StateTableLen = 8u,
            .StateMhz = kT604xEcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            .SkipStateMask = 0u,
            .StateTableLen = 21u,
            .StateMhz = kT6041PcpuMhz,
            .ThermalMaxState = { 20u, 16u, 12u, 8u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 10u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            .SkipStateMask = 0u,
            .StateTableLen = 21u,
            .StateMhz = kT6041PcpuMhz,
            .ThermalMaxState = { 20u, 16u, 12u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 0u,
        .DieSmcKeys = NULL,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

/* T6050 (Apple M5 Pro / J714s) OPP ladders from live ADT voltage-states22/23/5-sram. */
static const uint32_t kT6050McpuMhz[16] = {
    0u,    1344u, 1644u, 1992u, 2304u, 2652u, 2964u, 3240u,
    3504u, 3696u, 3876u, 4044u, 4176u, 4284u, 4308u, 4380u
};
static const uint32_t kT6050PcpuMhz[21] = {
    0u,    1308u, 1620u, 1980u, 2292u, 2580u, 2880u, 3180u,
    3432u, 3648u, 3828u, 3984u, 4104u, 4188u, 4236u, 4284u,
    4308u, 4332u, 4428u, 4512u, 4608u
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6050 = {
    .ChipId = 0x6050u,
    .Name = "Apple M5 Pro (T6050)",
    .DomainCount = 3u,
    .MaxCpus = 18u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "MCPU0",
            .AdtOppPropName = "voltage-states22-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .StateTableLen = 16u,
            .StateMhz = kT6050McpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
        {
            .Name = "MCPU1",
            .AdtOppPropName = "voltage-states23-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 6u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .StateTableLen = 16u,
            .StateMhz = kT6050McpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 12u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            .SkipStateMask = 0u,
            .StateTableLen = 21u,
            .StateMhz = kT6050PcpuMhz,
            .ThermalMaxState = { 20u, 16u, 12u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 0u,
        .DieSmcKeys = NULL,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

const APPLE_CPUFREQ_SOC_PROFILE *
AppleCpuFreqProfileForChipId(uint32_t ChipId)
{
    switch (ChipId) {
    case 0x6000u:
        return &kProfileT6000;
    case 0x6001u:
        return &kProfileT6001;
    case 0x8103u:
        return &kProfileT8103;
    case 0x8112u:
        return &kProfileT8112;
    case 0x6020u:
        return &kProfileT6020;
    case 0x6021u:
        return &kProfileT6021;
    case 0x8122u:
        return &kProfileT8122;
    case 0x6030u:
        return &kProfileT6030;
    case 0x6031u:
    case 0x6034u:
        return &kProfileT6031;
    case 0x8132u:
        return &kProfileT8132;
    case 0x6040u:
        return &kProfileT6040;
    case 0x6041u:
        return &kProfileT6041;
    case 0x6050u:
        return &kProfileT6050;
    case 0x8142u:
        return &kProfileT8142;
    case 0x8152u:
        return &kProfileT8152;
    default:
        return NULL;
    }
}

typedef struct _APPLE_CPUFREQ_CPPC_SCAN {
    bool Owned;
} APPLE_CPUFREQ_CPPC_SCAN;

static int
CpuFreqAuraCppcCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_CPUFREQ_CPPC_SCAN *scan = (APPLE_CPUFREQ_CPPC_SCAN *)userCtx;
    (void)propRawSize;

    if (depth == 1u && AppleAdtStrEq(path[1], pathLen[1], "chosen") &&
        AppleAdtStrEq(propName, 32u, "aura,windows-cppc-v1") &&
        propSize >= 4u) {
        if (AppleAdtRd32(propVal) != 0u)
            scan->Owned = true;
        return 0;
    }
    return 1;
}

bool
AppleCpuFreqAdtHasAuraCppcV1(const uint8_t *AdtBuf, uint32_t AdtSize)
{
    APPLE_CPUFREQ_CPPC_SCAN scan;

    if (AdtBuf == NULL || AdtSize < 64u)
        return false;
    scan.Owned = false;
    (void)AppleAdtWalkProps(AdtBuf, AdtSize, CpuFreqAuraCppcCallback, &scan);
    return scan.Owned;
}

typedef struct _APPLE_CPUFREQ_PMGR_SLOT {
    bool HasState0;
    bool State0Invalid;
    uint32_t State0;
    const uint8_t *OppVal[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    uint32_t OppSize[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
} APPLE_CPUFREQ_PMGR_SLOT;

typedef struct _APPLE_CPUFREQ_PMGR_SCAN {
    const APPLE_CPUFREQ_SOC_PROFILE *Profile;
    APPLE_CPUFREQ_PMGR_SLOT Slots[2]; /* 0: /arm-io/pmgr, 1: /arm-io/pmgr-child */
    uint32_t LiveCpuMask[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
} APPLE_CPUFREQ_PMGR_SCAN;

static int
CpuFreqPmgrScanCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_CPUFREQ_PMGR_SCAN *scan = (APPLE_CPUFREQ_PMGR_SCAN *)userCtx;
    uint32_t slotIdx;
    APPLE_CPUFREQ_PMGR_SLOT *slot;
    uint32_t i;
    (void)propRawSize;

    if (depth == 2u && AppleAdtStrEq(path[1], pathLen[1], "cpus")) {
        if (AppleAdtStrEq(propName, 32u, "cpu-id") && propSize == 4u) {
            uint32_t uid = AppleAdtRd32(propVal);
            for (i = 0u; i < scan->Profile->DomainCount && i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
                const APPLE_CPUFREQ_DOMAIN_DESC *d = &scan->Profile->Domains[i];
                if (uid >= d->FirstCpuUid && uid < d->FirstCpuUid + d->Members) {
                    uint32_t bit = uid - d->FirstCpuUid;
                    if (bit < 32u)
                        scan->LiveCpuMask[i] |= (1u << bit);
                    break;
                }
            }
        }
        return 1;
    }

    if (depth != 2u || !AppleAdtStrEq(path[1], pathLen[1], "arm-io"))
        return 1;
    if (AppleAdtStrEq(path[2], pathLen[2], "pmgr")) {
        slotIdx = 0u;
    } else if (AppleAdtStrEq(path[2], pathLen[2], "pmgr-child")) {
        slotIdx = 1u;
    } else {
        return 1;
    }

    slot = &scan->Slots[slotIdx];
    if (AppleAdtStrEq(propName, 32u, "cpu-perf-state0-index")) {
        if (propSize != 4u) {
            slot->State0Invalid = true;
        } else {
            uint32_t v = AppleAdtRd32(propVal);
            if (v == 0u || v >= 16u) {
                slot->State0Invalid = true;
            } else {
                slot->HasState0 = true;
                slot->State0 = v;
            }
        }
        return 1;
    }

    for (i = 0u; i < scan->Profile->DomainCount && i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
        const char *want = scan->Profile->Domains[i].AdtOppPropName;
        if (want != NULL && AppleAdtStrEq(propName, 32u, want)) {
            slot->OppVal[i] = propVal;
            slot->OppSize[i] = propSize;
        }
    }
    return 1;
}

static bool
ApplyAdtOppToDomain(
    APPLE_CPUFREQ_DOMAIN_DESC *Desc,
    uint32_t StateMhzOut[APPLE_CPUFREQ_CORE_MAX_STATES],
    const APPLE_CPUFREQ_PMGR_SLOT *Slot,
    uint32_t DomainIdx)
{
    const uint8_t *val = Slot->OppVal[DomainIdx];
    uint32_t size = Slot->OppSize[DomainIdx];
    uint32_t count;
    uint32_t state0;
    uint32_t firstRaw;
    bool isHz;
    uint32_t decoded[APPLE_CPUFREQ_CORE_MAX_STATES];
    uint32_t peakMhz = 0u;
    uint32_t adtMaxState;
    uint32_t effMin;
    uint32_t effMax;
    uint32_t skipMask = 0u;
    uint32_t i;

    if (val == NULL || size < 16u || (size % 8u) != 0u)
        return false;
    if (Slot->State0Invalid)
        return false;

    count = size / 8u;
    if (count < 2u || count >= APPLE_CPUFREQ_CORE_MAX_STATES)
        return false;

    state0 = Slot->HasState0 ? Slot->State0 : Desc->AdtState0Default;
    if (state0 == 0u || state0 >= APPLE_CPUFREQ_CORE_MAX_STATES)
        return false;

    firstRaw = AppleAdtRd32(val);
    if (firstRaw == 0u)
        return false;
    /* A CPU runs between 100 MHz and 10 GHz: kHz values are <= 10^7, Hz values > 10^7. */
    isHz = (firstRaw > 10000000u);

    for (i = 0u; i < count; i++) {
        uint32_t raw = AppleAdtRd32(val + i * 8u);
        uint32_t mhz;

        if (isHz) {
            if (raw < 100000000u)
                return false;
            mhz = (raw + 500000u) / 1000000u;
        } else {
            if (raw < 100000u || raw > 10000000u)
                return false;
            mhz = (raw + 500u) / 1000u;
        }
        if (mhz < 100u || mhz > 10000u)
            return false;
        /* Allow small real dominated dips (e.g. T8142 P19 4416 <= P18 4428),
         * but reject wildly corrupt drops. */
        if (i > 0u && mhz < (peakMhz / 2u))
            return false;
        if (mhz > peakMhz)
            peakMhz = mhz;
        decoded[i] = mhz;
    }

    adtMaxState = state0 + count - 1u;
    if (adtMaxState >= APPLE_CPUFREQ_CORE_MAX_STATES)
        adtMaxState = APPLE_CPUFREQ_CORE_MAX_STATES - 1u;

    effMin = Desc->MinState;
    if (effMin < state0)
        effMin = state0;
    effMax = (adtMaxState < Desc->MaxState) ? adtMaxState : Desc->MaxState;
    if (effMax < effMin)
        return false;

    for (i = 0u; i < count && (state0 + i) <= effMax; i++)
        StateMhzOut[state0 + i] = decoded[i];

    peakMhz = 0u;
    for (i = effMin; i <= effMax; i++) {
        uint32_t mhz = StateMhzOut[i];
        if (mhz <= peakMhz) {
            skipMask |= (1u << i);
        } else {
            peakMhz = mhz;
        }
    }
    while (effMax > effMin && (skipMask & (1u << effMax)) != 0u) {
        skipMask &= ~(1u << effMax);
        effMax--;
    }

    Desc->MinState = effMin;
    Desc->MaxState = effMax;
    Desc->StateTableLen = effMax + 1u;
    Desc->SkipStateMask = skipMask;

    if (Desc->LowestNonlinearState < effMin)
        Desc->LowestNonlinearState = effMin;
    if (Desc->LowestNonlinearState > effMax)
        Desc->LowestNonlinearState = effMax;
    while (Desc->LowestNonlinearState < effMax &&
           (skipMask & (1u << Desc->LowestNonlinearState)) != 0u) {
        Desc->LowestNonlinearState++;
    }

    for (i = 0u; i < 4u; i++) {
        uint32_t t = Desc->ThermalMaxState[i];
        if (t > effMax)
            t = effMax;
        if (t < effMin)
            t = effMin;
        while (t > effMin && (skipMask & (1u << t)) != 0u)
            t--;
        Desc->ThermalMaxState[i] = t;
    }
    return true;
}

bool
AppleCpuFreqResolveProfileFromAdt(
    uint32_t ChipId,
    const uint8_t *AdtBuf,
    uint32_t AdtSize,
    APPLE_CPUFREQ_RESOLVED_PROFILE *Out)
{
    const APPLE_CPUFREQ_SOC_PROFILE *base;
    uint8_t *rawOut;
    size_t k;
    uint32_t i;

    if (Out == NULL)
        return false;

    rawOut = (uint8_t *)Out;
    for (k = 0u; k < sizeof(*Out); k++)
        rawOut[k] = 0u;

    if (AdtBuf != NULL && AdtSize >= 64u &&
        AppleCpuFreqAdtHasAuraCppcV1(AdtBuf, AdtSize)) {
        Out->AuraCppcOwned = true;
        return false;
    }

    base = AppleCpuFreqProfileForChipId(ChipId);
    if (base == NULL || base->DomainCount == 0u ||
        base->DomainCount > APPLE_CPUFREQ_CORE_MAX_DOMAINS) {
        return false;
    }

    Out->Profile = *base;
    for (i = 0u; i < Out->Profile.DomainCount; i++) {
        APPLE_CPUFREQ_DOMAIN_DESC *d = &Out->Profile.Domains[i];
        uint32_t copyLen = d->StateTableLen;
        uint32_t s;

        if (copyLen > APPLE_CPUFREQ_CORE_MAX_STATES)
            copyLen = APPLE_CPUFREQ_CORE_MAX_STATES;
        for (s = 0u; s < copyLen; s++)
            Out->StateMhzStorage[i][s] = (d->StateMhz != NULL) ? d->StateMhz[s] : 0u;
        d->StateMhz = Out->StateMhzStorage[i];
        d->StateTableLen = copyLen;
        Out->LiveDomainMembers[i] = d->Members;
    }

    if (AdtBuf != NULL && AdtSize >= 64u) {
        APPLE_CPUFREQ_PMGR_SCAN scan;
        uint8_t *rawScan = (uint8_t *)&scan;
        for (k = 0u; k < sizeof(scan); k++)
            rawScan[k] = 0u;
        scan.Profile = &Out->Profile;

        if (AppleAdtWalkProps(AdtBuf, AdtSize, CpuFreqPmgrScanCallback, &scan)) {
            for (i = 0u; i < Out->Profile.DomainCount; i++) {
                const APPLE_CPUFREQ_PMGR_SLOT *chosen = NULL;
                uint32_t liveMask = scan.LiveCpuMask[i];
                uint32_t liveCount = 0u;
                while (liveMask != 0u) {
                    liveCount += (liveMask & 1u);
                    liveMask >>= 1u;
                }
                if (liveCount > 0u && liveCount <= Out->Profile.Domains[i].Members)
                    Out->LiveDomainMembers[i] = liveCount;
                if (scan.Slots[0].OppVal[i] != NULL) {
                    chosen = &scan.Slots[0];
                } else if (scan.Slots[1].OppVal[i] != NULL) {
                    chosen = &scan.Slots[1];
                }
                if (chosen != NULL &&
                    ApplyAdtOppToDomain(&Out->Profile.Domains[i],
                                        Out->StateMhzStorage[i], chosen, i)) {
                    Out->AdtOppDomainMask |= (1u << i);
                }
            }
        }
    }

    return true;
}

uint32_t
AppleCpuFreqTransitionTimeoutUs(const APPLE_CPUFREQ_SOC_PROFILE *Profile)
{
    if (Profile != NULL && Profile->TransitionTimeoutUs != 0u)
        return Profile->TransitionTimeoutUs;
    return APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US;
}

bool
AppleCpuFreqPlanNextStep(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t CurrentState,
    uint32_t TargetState,
    uint32_t *OutNextState)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;

    if (Profile == NULL || OutNextState == NULL || Domain >= Profile->DomainCount)
        return false;
    d = &Profile->Domains[Domain];
    if (d->MinState == 0u || TargetState < d->MinState || TargetState > d->MaxState)
        return false;
    if (CurrentState == 0u || CurrentState >= APPLE_CPUFREQ_CORE_MAX_STATES)
        return false;

    if (CurrentState == TargetState) {
        *OutNextState = TargetState;
        return true;
    }
    if (Profile->StepUpOnly && TargetState > CurrentState) {
        uint32_t next = CurrentState + 1u;
        if (next < d->MinState)
            next = d->MinState;
        while (next < TargetState && next < d->MaxState && next < 32u &&
               (d->SkipStateMask & (1u << next)) != 0u) {
            next++;
        }
        *OutNextState = next;
        return true;
    }
    *OutNextState = TargetState;
    return true;
}

bool
AppleCpuFreqVerifyPStateReadback(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint64_t BeforeReg,
    uint64_t AfterReg,
    uint32_t ExpectedState)
{
    uint32_t actual = 0u;
    uint64_t allowed;

    if (Profile == NULL)
        return false;
    if ((AfterReg & APPLE_CPUFREQ_PSTATE_BUSY_BIT) != 0ULL)
        return false;
    if (!AppleCpuFreqDecodePState(AfterReg, &actual) || actual != ExpectedState)
        return false;

    allowed = APPLE_CPUFREQ_PSTATE_STATE_MASK |
              APPLE_CPUFREQ_PSTATE_SET_BIT |
              APPLE_CPUFREQ_PSTATE_BUSY_BIT |
              APPLE_CPUFREQ_PSTATE_APSC_BUSY_BIT;
    if (Profile->HasDesired2)
        allowed |= APPLE_CPUFREQ_PSTATE_DESIRED2_MASK;

    if (((AfterReg ^ BeforeReg) & ~allowed) != 0ULL)
        return false;
    return true;
}

uint32_t
AppleCpuFreqStateMhz(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t State)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;

    if (Profile == NULL || Domain >= Profile->DomainCount)
        return 0u;
    d = &Profile->Domains[Domain];
    if (d->StateMhz == NULL || State < 1u || State > d->MaxState ||
        State >= d->StateTableLen) {
        return 0u;
    }
    return d->StateMhz[State];
}

uint32_t
AppleCpuFreqMhzToNearestState(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t Mhz)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;
    uint32_t lo, hi, bestState, bestDist, bestMhz, s;

    if (Profile == NULL || Domain >= Profile->DomainCount)
        return 0u;
    d = &Profile->Domains[Domain];
    lo = d->MinState;
    hi = d->MaxState;
    if (lo == 0u || hi < lo)
        return 0u;
    if (Mhz <= AppleCpuFreqStateMhz(Profile, Domain, lo))
        return lo;
    if (Mhz >= AppleCpuFreqStateMhz(Profile, Domain, hi))
        return hi;

    bestState = lo;
    bestDist = UINT32_MAX;
    bestMhz = 0u;
    for (s = lo; s <= hi; s++) {
        uint32_t curMhz;
        uint32_t dist;

        if (s < 32u && (d->SkipStateMask & (1u << s)) != 0u)
            continue;
        curMhz = AppleCpuFreqStateMhz(Profile, Domain, s);
        dist = (curMhz >= Mhz) ? (curMhz - Mhz) : (Mhz - curMhz);
        if (dist < bestDist || (dist == bestDist && curMhz > bestMhz)) {
            bestDist = dist;
            bestMhz = curMhz;
            bestState = s;
        }
    }
    return bestState;
}

bool
AppleCpuFreqDecodePState(uint64_t RegValue, uint32_t *OutState)
{
    if (OutState == NULL)
        return false;
    *OutState = (uint32_t)(RegValue & APPLE_CPUFREQ_PSTATE_STATE_MASK);
    return true;
}

bool
AppleCpuFreqDecodeStatusCurPs(uint64_t StatusReg, uint32_t *OutState)
{
    if (OutState == NULL)
        return false;
    *OutState = (uint32_t)((StatusReg >> APPLE_CPUFREQ_STATUS_CUR_SHIFT) &
                           APPLE_CPUFREQ_STATUS_CUR_MASK);
    return true;
}

bool
AppleCpuFreqEncodePState(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint64_t CurrentReg,
    uint32_t DesiredState,
    uint64_t *OutReg)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;

    if (Profile == NULL || OutReg == NULL || Domain >= Profile->DomainCount)
        return false;
    d = &Profile->Domains[Domain];
    if (d->MinState == 0u || DesiredState < d->MinState || DesiredState > d->MaxState)
        return false;
    if ((CurrentReg & APPLE_CPUFREQ_PSTATE_BUSY_BIT) != 0u)
        return false;

    uint64_t next = (CurrentReg & ~APPLE_CPUFREQ_PSTATE_STATE_MASK) |
                    APPLE_CPUFREQ_PSTATE_SET_BIT | (uint64_t)DesiredState;
    if (Profile->HasDesired2) {
        next = (next & ~APPLE_CPUFREQ_PSTATE_DESIRED2_MASK) |
               (((uint64_t)DesiredState & UINT64_C(0xF)) << APPLE_CPUFREQ_PSTATE_DESIRED2_SHIFT);
    }
    *OutReg = next;
    return true;
}

static uint16_t
AsciiUpper16(uint16_t Ch)
{
    if (Ch >= (uint16_t)'a' && Ch <= (uint16_t)'z')
        return (uint16_t)(Ch - (uint16_t)('a' - 'A'));
    return Ch;
}

static bool
MatchAscii(const uint16_t *Buf, size_t Len, const char *Lit)
{
    size_t i = 0u;

    while (Lit[i] != '\0') {
        if (i >= Len || AsciiUpper16(Buf[i]) != (uint16_t)(uint8_t)Lit[i])
            return false;
        i++;
    }
    return i == Len;
}

bool
AppleCpuFreqIdentifyAcpiProcessor(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    const uint16_t *Name,
    size_t CharCount,
    uint32_t *OutUid,
    uint32_t *OutDomain)
{
    size_t pos;
    uint32_t domain = 0u;
    uint32_t uid = 0u;
    const APPLE_CPUFREQ_DOMAIN_DESC *d;

    if (Profile == NULL || Name == NULL || OutUid == NULL || OutDomain == NULL)
        return false;

    while (CharCount > 0u && Name[CharCount - 1u] == 0u)
        CharCount--;
    if (CharCount < 13u)
        return false;

    /* Common prefix: \_SB. or \_SB_. */
    if (Name[0] != (uint16_t)'\\' || Name[1] != (uint16_t)'_' ||
        AsciiUpper16(Name[2]) != (uint16_t)'S' ||
        AsciiUpper16(Name[3]) != (uint16_t)'B') {
        return false;
    }
    pos = 4u;
    if (pos < CharCount && Name[pos] == (uint16_t)'_')
        pos++;
    if (pos >= CharCount || Name[pos] != (uint16_t)'.')
        return false;
    pos++;

    if (Profile->AcpiPathKind == AppleCpuFreqAcpiPathCluCpu) {
        /* Optional SOC. / SOC_. container */
        if (pos + 4u <= CharCount && MatchAscii(Name + pos, 3u, "SOC")) {
            pos += 3u;
            if (pos < CharCount && Name[pos] == (uint16_t)'_')
                pos++;
            if (pos >= CharCount || Name[pos] != (uint16_t)'.')
                return false;
            pos++;
        }
        /* CLU<d>. */
        if (pos + 5u > CharCount || !MatchAscii(Name + pos, 3u, "CLU") ||
            Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9' ||
            Name[pos + 4u] != (uint16_t)'.') {
            return false;
        }
        domain = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
        pos += 5u;

        /* CPU<u> */
        if (pos + 4u != CharCount || !MatchAscii(Name + pos, 3u, "CPU") ||
            Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9') {
            return false;
        }
        uid = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
    } else if (Profile->AcpiPathKind == AppleCpuFreqAcpiPathDieCl0C0) {
        /* DIE0. */
        if (pos + 5u > CharCount || !MatchAscii(Name + pos, 4u, "DIE0") ||
            Name[pos + 4u] != (uint16_t)'.') {
            return false;
        }
        pos += 5u;

        /* CL0<d>. */
        if (pos + 5u > CharCount || !MatchAscii(Name + pos, 3u, "CL0") ||
            Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9' ||
            Name[pos + 4u] != (uint16_t)'.') {
            return false;
        }
        domain = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
        pos += 5u;

        /* C0<uu> */
        if (pos + 4u != CharCount || AsciiUpper16(Name[pos]) != (uint16_t)'C' ||
            Name[pos + 1u] != (uint16_t)'0' ||
            Name[pos + 2u] < (uint16_t)'0' || Name[pos + 2u] > (uint16_t)'9' ||
            Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9') {
            return false;
        }
        uid = (uint32_t)(Name[pos + 2u] - (uint16_t)'0') * 10u +
              (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
    } else if (Profile->AcpiPathKind == AppleCpuFreqAcpiPathT8152) {
        /* Optional SOC. / SOC_. container */
        if (pos + 4u <= CharCount && MatchAscii(Name + pos, 3u, "SOC")) {
            pos += 3u;
            if (pos < CharCount && Name[pos] == (uint16_t)'_')
                pos++;
            if (pos >= CharCount || Name[pos] != (uint16_t)'.')
                return false;
            pos++;
        }
        /* CLU<0|1|2>. where CLU1 (P) and CLU2 (M) share DVFS domain 1 (PCPU0) */
        if (pos + 5u > CharCount || !MatchAscii(Name + pos, 3u, "CLU") ||
            Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'2' ||
            Name[pos + 4u] != (uint16_t)'.') {
            return false;
        }
        domain = (Name[pos + 3u] == (uint16_t)'0') ? 0u : 1u;
        pos += 5u;

        /* CPU<u> (0..9) or CP<uu> (10..11) */
        if (pos + 4u != CharCount)
            return false;
        if (MatchAscii(Name + pos, 3u, "CPU") &&
            Name[pos + 3u] >= (uint16_t)'0' && Name[pos + 3u] <= (uint16_t)'9') {
            uid = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
        } else if (MatchAscii(Name + pos, 2u, "CP") &&
                   Name[pos + 2u] >= (uint16_t)'0' && Name[pos + 2u] <= (uint16_t)'9' &&
                   Name[pos + 3u] >= (uint16_t)'0' && Name[pos + 3u] <= (uint16_t)'9') {
            uid = (uint32_t)(Name[pos + 2u] - (uint16_t)'0') * 10u +
                  (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
        } else {
            return false;
        }
    } else if (Profile->AcpiPathKind == AppleCpuFreqAcpiPathFlexible) {
        /* Accept optional SOC. / SOC_. / DIE0. container */
        if (pos + 4u <= CharCount && MatchAscii(Name + pos, 3u, "SOC")) {
            pos += 3u;
            if (pos < CharCount && Name[pos] == (uint16_t)'_')
                pos++;
            if (pos >= CharCount || Name[pos] != (uint16_t)'.')
                return false;
            pos++;
        } else if (pos + 5u <= CharCount && MatchAscii(Name + pos, 4u, "DIE0") &&
                   Name[pos + 4u] == (uint16_t)'.') {
            pos += 5u;
        }

        if (pos + 5u <= CharCount && MatchAscii(Name + pos, 3u, "CLU") &&
            Name[pos + 3u] >= (uint16_t)'0' && Name[pos + 3u] <= (uint16_t)'9' &&
            Name[pos + 4u] == (uint16_t)'.') {
            domain = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
            pos += 5u;
            if (pos + 4u != CharCount)
                return false;
            if (MatchAscii(Name + pos, 3u, "CPU")) {
                uint16_t ch = AsciiUpper16(Name[pos + 3u]);
                if (ch >= (uint16_t)'0' && ch <= (uint16_t)'9') {
                    uid = (uint32_t)(ch - (uint16_t)'0');
                } else if (ch >= (uint16_t)'A' && ch <= (uint16_t)'F') {
                    uid = 10u + (uint32_t)(ch - (uint16_t)'A');
                } else {
                    return false;
                }
            } else if (MatchAscii(Name + pos, 2u, "CP") &&
                       Name[pos + 2u] >= (uint16_t)'0' && Name[pos + 2u] <= (uint16_t)'9' &&
                       Name[pos + 3u] >= (uint16_t)'0' && Name[pos + 3u] <= (uint16_t)'9') {
                uid = (uint32_t)(Name[pos + 2u] - (uint16_t)'0') * 10u +
                      (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
            } else if (AsciiUpper16(Name[pos]) == (uint16_t)'C' &&
                       Name[pos + 1u] == (uint16_t)'0' &&
                       Name[pos + 2u] >= (uint16_t)'0' && Name[pos + 2u] <= (uint16_t)'9' &&
                       Name[pos + 3u] >= (uint16_t)'0' && Name[pos + 3u] <= (uint16_t)'9') {
                uid = (uint32_t)(Name[pos + 2u] - (uint16_t)'0') * 10u +
                      (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
            } else {
                return false;
            }
        } else if (pos + 5u <= CharCount && MatchAscii(Name + pos, 3u, "CL0") &&
                   Name[pos + 3u] >= (uint16_t)'0' && Name[pos + 3u] <= (uint16_t)'9' &&
                   Name[pos + 4u] == (uint16_t)'.') {
            domain = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
            pos += 5u;
            if (pos + 4u != CharCount || AsciiUpper16(Name[pos]) != (uint16_t)'C' ||
                Name[pos + 1u] != (uint16_t)'0' ||
                Name[pos + 2u] < (uint16_t)'0' || Name[pos + 2u] > (uint16_t)'9' ||
                Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9') {
                return false;
            }
            uid = (uint32_t)(Name[pos + 2u] - (uint16_t)'0') * 10u +
                  (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
        } else {
            return false;
        }
        if (domain >= Profile->DomainCount || uid >= Profile->MaxCpus)
            return false;
        *OutUid = uid;
        *OutDomain = domain;
        return true;
    } else {
        return false;
    }

    if (domain >= Profile->DomainCount || uid >= Profile->MaxCpus)
        return false;
    d = &Profile->Domains[domain];
    if (uid < d->FirstCpuUid || uid >= d->FirstCpuUid + d->Members)
        return false;

    *OutUid = uid;
    *OutDomain = domain;
    return true;
}

void
AppleCpuFreqThermalInit(
    APPLE_CPUFREQ_THERMAL_STATE *State,
    const APPLE_CPUFREQ_SOC_PROFILE *Profile)
{
    uint32_t i;

    if (State == NULL || Profile == NULL)
        return;
    State->Profile = Profile;
    State->Level = AppleCpuFreqThermalNormal;
    State->LastDieDeciC = 0;
    State->LastSkinDeciC = 0;
    for (i = 0; i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
        State->MaxState[i] = (i < Profile->DomainCount)
            ? Profile->Domains[i].ThermalMaxState[AppleCpuFreqThermalNormal]
            : 0u;
    }
}

bool
AppleCpuFreqThermalUpdate(
    APPLE_CPUFREQ_THERMAL_STATE *State,
    int32_t DieDeciC,
    int32_t SkinDeciC)
{
    const APPLE_CPUFREQ_THERMAL_CFG *cfg;
    APPLE_CPUFREQ_THERMAL_LEVEL prev;
    APPLE_CPUFREQ_THERMAL_LEVEL next;
    uint32_t i;

    if (State == NULL || State->Profile == NULL)
        return false;

    cfg = &State->Profile->Thermal;
    prev = State->Level;
    next = prev;
    State->LastDieDeciC = DieDeciC;
    State->LastSkinDeciC = cfg->UseSkinTemp ? SkinDeciC : 0;

    if (DieDeciC >= cfg->DieCritUpDc ||
        (cfg->UseSkinTemp && SkinDeciC >= cfg->SkinCritUpDc)) {
        next = AppleCpuFreqThermalCritical;
    } else if (DieDeciC >= cfg->DieHotUpDc ||
               (cfg->UseSkinTemp && SkinDeciC >= cfg->SkinHotUpDc)) {
        if (next < AppleCpuFreqThermalHot)
            next = AppleCpuFreqThermalHot;
    } else if (DieDeciC >= cfg->DieWarmUpDc ||
               (cfg->UseSkinTemp && SkinDeciC >= cfg->SkinWarmUpDc)) {
        if (next < AppleCpuFreqThermalWarm)
            next = AppleCpuFreqThermalWarm;
    }

    if (next == AppleCpuFreqThermalCritical &&
        DieDeciC <= cfg->DieCritDnDc &&
        (!cfg->UseSkinTemp || SkinDeciC <= cfg->SkinCritDnDc)) {
        next = AppleCpuFreqThermalHot;
    }
    if (next == AppleCpuFreqThermalHot &&
        DieDeciC <= cfg->DieHotDnDc &&
        (!cfg->UseSkinTemp || SkinDeciC <= cfg->SkinHotDnDc)) {
        next = AppleCpuFreqThermalWarm;
    }
    if (next == AppleCpuFreqThermalWarm &&
        DieDeciC <= cfg->DieWarmDnDc &&
        (!cfg->UseSkinTemp || SkinDeciC <= cfg->SkinWarmDnDc)) {
        next = AppleCpuFreqThermalNormal;
    }

    State->Level = next;
    for (i = 0; i < State->Profile->DomainCount; i++)
        State->MaxState[i] = State->Profile->Domains[i].ThermalMaxState[next];
    return next != prev;
}

static bool
LpmStateSkipped(const APPLE_CPUFREQ_DOMAIN_DESC *Desc, uint32_t State)
{
    return State < 32u && (Desc->SkipStateMask & (1u << State)) != 0u;
}

bool
AppleCpuFreqLpmBudgetStep(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    const uint32_t *Caps,
    const uint32_t *LpmMaxState,
    uint32_t PkgMw,
    uint32_t TargetMw,
    uint32_t *OutDomain,
    uint32_t *OutCap)
{
    uint32_t count;
    uint32_t i;

    if (Profile == NULL || Caps == NULL || LpmMaxState == NULL ||
        OutDomain == NULL || OutCap == NULL || TargetMw == 0u || PkgMw == 0u)
        return false;
    count = Profile->DomainCount;
    if (count == 0u || count > APPLE_CPUFREQ_CORE_MAX_DOMAINS)
        return false;

    if (PkgMw > TargetMw) {
        for (i = count; i-- > 0u;) {
            const APPLE_CPUFREQ_DOMAIN_DESC *d = &Profile->Domains[i];
            uint32_t next;

            if (Caps[i] <= d->MinState)
                continue;
            next = (Caps[i] > d->MaxState) ? d->MaxState : Caps[i] - 1u;
            while (next > d->MinState && LpmStateSkipped(d, next))
                next--;
            *OutDomain = i;
            *OutCap = next;
            return true;
        }
        return false;
    }

    if (PkgMw < (uint32_t)(((uint64_t)TargetMw * 90u) / 100u)) {
        for (i = 0; i < count; i++) {
            const APPLE_CPUFREQ_DOMAIN_DESC *d = &Profile->Domains[i];
            uint32_t ceiling = LpmMaxState[i];
            uint32_t next;

            if (ceiling > d->MaxState)
                ceiling = d->MaxState;
            if (Caps[i] >= ceiling)
                continue;
            next = (Caps[i] < d->MinState) ? d->MinState : Caps[i] + 1u;
            while (next < ceiling && LpmStateSkipped(d, next))
                next++;
            *OutDomain = i;
            *OutCap = next;
            return true;
        }
    }
    return false;
}

bool
AppleCpuFreqSmcFloatBitsToDeciC(uint32_t Bits, int32_t *OutDeciC)
{
    uint32_t sign = (Bits >> 31) & 1u;
    int32_t expRaw = (int32_t)((Bits >> 23) & 0xFFu);
    uint32_t frac = Bits & 0x7FFFFFu;
    int32_t exp;
    uint64_t sig;
    uint64_t deci;

    if (OutDeciC == NULL || sign != 0u || expRaw == 0 || expRaw == 0xFF)
        return false;

    exp = expRaw - 127;
    if (exp < 2 || exp > 8) /* < 4.0 C or >= 512.0 C */
        return false;

    sig = (UINT64_C(1) << 23) | (uint64_t)frac;
    deci = (((sig * UINT64_C(10)) << (unsigned int)exp) + (UINT64_C(1) << 22)) >> 23;
    if (deci < 50u || deci > 1350u)
        return false;

    *OutDeciC = (int32_t)deci;
    return true;
}

uint64_t
AppleCpuFreqTicksTo100ns(uint64_t Ticks, uint64_t FrequencyHz)
{
    uint64_t whole;
    uint64_t rest;

    if (FrequencyHz == 0u)
        return 0u;
    whole = Ticks / FrequencyHz; /* seconds */
    rest = Ticks % FrequencyHz;  /* < FrequencyHz, so rest * 10^7 fits for any real timer rate */
    if (whole > UINT64_MAX / UINT64_C(10000000))
        return UINT64_MAX;
    whole *= UINT64_C(10000000);
    if (FrequencyHz > UINT64_MAX / UINT64_C(10000000)) {
        /* Faster than 1.8 EHz: not a generic timer. Drop the fraction rather than overflow. */
        return whole;
    }
    rest = rest * UINT64_C(10000000) / FrequencyHz;
    return whole > UINT64_MAX - rest ? UINT64_MAX : whole + rest;
}

void
AppleCpuFreqSleepInit(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    uint64_t AuraCaps,
    bool StandbyWakeDisable)
{
    bool valid;

    if (State == NULL)
        return;
    *State = (APPLE_CPUFREQ_SLEEP_STATE){ 0 };
    valid = (AuraCaps & APPLE_CPUFREQ_AURA_CAP_VALID) != 0u;
    if (!valid)
        return;
    State->HasDeepWfi = (AuraCaps & APPLE_CPUFREQ_AURA_CAP_DEEP_WFI) != 0u;
    if (!StandbyWakeDisable) {
        State->HasStandbyWake = (AuraCaps & APPLE_CPUFREQ_AURA_CAP_STANDBY_WAKE) != 0u;
        State->HasSocSleep = (AuraCaps & APPLE_CPUFREQ_AURA_CAP_SOC_SLEEP) != 0u;
    }
}

uint32_t
AppleCpuFreqSleepPlatformStateCount(const APPLE_CPUFREQ_SLEEP_STATE *State)
{
    return (State != NULL && State->HasSocSleep) ? 2u : 1u;
}

APPLE_CPUFREQ_SLEEP_ACTION
AppleCpuFreqSleepUpdateEpoch(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    bool DisplayOff,
    bool LowPowerEpoch)
{
    bool wantStandby;

    if (State == NULL)
        return APPLE_CPUFREQ_SLEEP_ACT_NONE;

    State->DisplayOff = DisplayOff;
    State->LowPowerEpoch = LowPowerEpoch;
    wantStandby = DisplayOff || LowPowerEpoch;

    if (wantStandby == State->StandbyActive)
        return APPLE_CPUFREQ_SLEEP_ACT_NONE;

    State->StandbyActive = wantStandby;
    if (wantStandby) {
        if (State->HasSocSleep)
            return APPLE_CPUFREQ_SLEEP_ACT_SOC_PREPARE;
        if (State->HasStandbyWake)
            return APPLE_CPUFREQ_SLEEP_ACT_STBY_ENTER;
        return APPLE_CPUFREQ_SLEEP_ACT_NONE;
    }

    State->Prepared = false;
    if (State->HasSocSleep)
        return APPLE_CPUFREQ_SLEEP_ACT_SOC_RESUME;
    if (State->HasStandbyWake)
        return APPLE_CPUFREQ_SLEEP_ACT_STBY_EXIT;
    return APPLE_CPUFREQ_SLEEP_ACT_NONE;
}

void
AppleCpuFreqSleepSetPrepared(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    bool Prepared)
{
    if (State == NULL)
        return;
    State->Prepared = Prepared && State->StandbyActive && State->HasSocSleep;
}

bool
AppleCpuFreqSleepShouldPausePoll(const APPLE_CPUFREQ_SLEEP_STATE *State)
{
    return State != NULL && (State->DisplayOff || State->LowPowerEpoch);
}

bool
AppleCpuFreqSleepShouldClampMinOpp(const APPLE_CPUFREQ_SLEEP_STATE *State)
{
    return State != NULL && (State->DisplayOff || State->LowPowerEpoch);
}

bool
AppleCpuFreqSleepTestIdle(
    const APPLE_CPUFREQ_SLEEP_STATE *State,
    uint32_t ProcessorState,
    uint32_t PlatformState,
    uint32_t *OutVetoReason)
{
    uint32_t maxProc;
    uint32_t platCount;

    if (State == NULL || OutVetoReason == NULL)
        return false;

    maxProc = State->HasDeepWfi ? 1u : 0u;
    platCount = AppleCpuFreqSleepPlatformStateCount(State);

    if (ProcessorState > maxProc)
        return false;
    if (PlatformState != UINT32_MAX && PlatformState >= platCount)
        return false;

    if (PlatformState == 1u) {
        if (!State->Prepared || (!State->LowPowerEpoch && !State->DisplayOff)) {
            *OutVetoReason = 1u;
            return true;
        }
    }
    *OutVetoReason = 0u;
    return true;
}

void
AppleCpuFreqSleepRecordDeepEntry(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    uint64_t StartTick,
    uint64_t EndTick)
{
    if (State == NULL)
        return;
    State->DeepSleepEntries++;
    if (EndTick > StartTick)
        State->DeepSleepTicks += (EndTick - StartTick);
}
