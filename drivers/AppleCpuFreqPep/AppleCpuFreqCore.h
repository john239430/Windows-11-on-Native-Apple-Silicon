/* SPDX-License-Identifier: MIT */
/*
 * Portable multi-SoC Apple Silicon CPU DVFS & thermal throttling core.
 * Pure C11, host-testable under ASan/UBSan; SoC geometry and OPP tables
 * live declaratively in APPLE_CPUFREQ_SOC_PROFILE descriptors.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define APPLE_CPUFREQ_CORE_MAX_DOMAINS   8u
#define APPLE_CPUFREQ_CORE_MAX_CPUS      32u
#define APPLE_CPUFREQ_PAGE_SIZE          0x1000u
#define APPLE_CPUFREQ_PSTATE_OFFSET      0x20u
#define APPLE_CPUFREQ_STATUS_OFFSET      0x50u
#define APPLE_CPUFREQ_PLL_FACTOR_OFFSET  0xC8u

#define APPLE_CPUFREQ_PSTATE_STATE_MASK  UINT64_C(0x1F)
#define APPLE_CPUFREQ_PSTATE_SET_BIT     (UINT64_C(1) << 25)
#define APPLE_CPUFREQ_PSTATE_BUSY_BIT    (UINT64_C(1) << 31)
#define APPLE_CPUFREQ_PSTATE_TIMEOUT_US  400u
#define APPLE_CPUFREQ_STATUS_CUR_SHIFT   5u
#define APPLE_CPUFREQ_STATUS_CUR_MASK    UINT64_C(0x1F)

typedef enum _APPLE_CPUFREQ_THERMAL_LEVEL {
    AppleCpuFreqThermalNormal   = 0,
    AppleCpuFreqThermalWarm     = 1,
    AppleCpuFreqThermalHot      = 2,
    AppleCpuFreqThermalCritical = 3,
} APPLE_CPUFREQ_THERMAL_LEVEL;

typedef enum _APPLE_CPUFREQ_ACPI_PATH_KIND {
    /* \_SB.[SOC.]CLU<d>.CPU<u> (e.g. T8142) */
    AppleCpuFreqAcpiPathCluCpu = 0,
    /* \_SB.DIE0.CL0<d>.C0<uu> (e.g. T6031) */
    AppleCpuFreqAcpiPathDieCl0C0 = 1,
    /* \_SB.[SOC.]CLU<0|1|2>.(CPU<u>|CP<uu>) where CLU1+CLU2 share PCPU0 (T8152) */
    AppleCpuFreqAcpiPathT8152 = 2,
} APPLE_CPUFREQ_ACPI_PATH_KIND;

typedef struct _APPLE_CPUFREQ_DOMAIN_DESC {
    const char *Name;
    uint64_t BasePa;
    uint32_t FirstCpuUid;
    uint32_t Members;
    uint32_t MinState;
    uint32_t LowestNonlinearState;
    uint32_t MaxState;
    uint32_t SkipStateMask;         /* Bitmask of dominated OPP states to skip */
    uint32_t StateTableLen;         /* Valid indices: 1..MaxState (< StateTableLen) */
    const uint32_t *StateMhz;
    uint32_t ThermalMaxState[4];    /* Indexed by APPLE_CPUFREQ_THERMAL_LEVEL */
} APPLE_CPUFREQ_DOMAIN_DESC;

typedef struct _APPLE_CPUFREQ_THERMAL_CFG {
    int32_t DieWarmUpDc;
    int32_t DieWarmDnDc;
    int32_t DieHotUpDc;
    int32_t DieHotDnDc;
    int32_t DieCritUpDc;
    int32_t DieCritDnDc;

    bool UseSkinTemp;
    int32_t SkinWarmUpDc;
    int32_t SkinWarmDnDc;
    int32_t SkinHotUpDc;
    int32_t SkinHotDnDc;
    int32_t SkinCritUpDc;
    int32_t SkinCritDnDc;

    uint32_t DieSmcKeyCount;
    const char (*DieSmcKeys)[4];
    uint32_t SkinSmcKeyCount;
    const char (*SkinSmcKeys)[4];
} APPLE_CPUFREQ_THERMAL_CFG;

typedef struct _APPLE_CPUFREQ_SOC_PROFILE {
    uint32_t ChipId;
    const char *Name;
    uint32_t DomainCount;
    uint32_t MaxCpus;
    bool HasStatusCurPs;
    APPLE_CPUFREQ_ACPI_PATH_KIND AcpiPathKind;
    APPLE_CPUFREQ_DOMAIN_DESC Domains[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    APPLE_CPUFREQ_THERMAL_CFG Thermal;
} APPLE_CPUFREQ_SOC_PROFILE;

typedef struct _APPLE_CPUFREQ_THERMAL_STATE {
    const APPLE_CPUFREQ_SOC_PROFILE *Profile;
    APPLE_CPUFREQ_THERMAL_LEVEL Level;
    int32_t LastDieDeciC;
    int32_t LastSkinDeciC;
    uint32_t MaxState[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
} APPLE_CPUFREQ_THERMAL_STATE;

const APPLE_CPUFREQ_SOC_PROFILE *AppleCpuFreqProfileForChipId(uint32_t ChipId);

uint32_t AppleCpuFreqStateMhz(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t State);

uint32_t AppleCpuFreqMhzToNearestState(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t Mhz);

bool AppleCpuFreqDecodePState(uint64_t RegValue, uint32_t *OutState);
bool AppleCpuFreqDecodeStatusCurPs(uint64_t StatusReg, uint32_t *OutState);
bool AppleCpuFreqEncodePState(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint64_t CurrentReg,
    uint32_t DesiredState,
    uint64_t *OutReg);

bool AppleCpuFreqIdentifyAcpiProcessor(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    const uint16_t *Name,
    size_t CharCount,
    uint32_t *OutUid,
    uint32_t *OutDomain);

void AppleCpuFreqThermalInit(
    APPLE_CPUFREQ_THERMAL_STATE *State,
    const APPLE_CPUFREQ_SOC_PROFILE *Profile);

bool AppleCpuFreqThermalUpdate(
    APPLE_CPUFREQ_THERMAL_STATE *State,
    int32_t DieDeciC,
    int32_t SkinDeciC);

/* Pure-integer IEEE-754 binary32 -> deci-Celsius conversion (no kernel FPU). */
bool AppleCpuFreqSmcFloatBitsToDeciC(uint32_t Bits, int32_t *OutDeciC);
