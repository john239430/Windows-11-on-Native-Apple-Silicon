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
#define APPLE_CPUFREQ_CORE_MAX_STATES    32u
#define APPLE_CPUFREQ_PAGE_SIZE          0x1000u
#define APPLE_CPUFREQ_PSTATE_OFFSET      0x20u
#define APPLE_CPUFREQ_STATUS_OFFSET      0x50u
#define APPLE_CPUFREQ_PLL_FACTOR_OFFSET  0xC8u

#define APPLE_CPUFREQ_PSTATE_STATE_MASK         UINT64_C(0x1F)
#define APPLE_CPUFREQ_PSTATE_APSC_BUSY_BIT      (UINT64_C(1) << 7)
#define APPLE_CPUFREQ_PSTATE_DESIRED2_SHIFT     12u
#define APPLE_CPUFREQ_PSTATE_DESIRED2_MASK      (UINT64_C(0xF) << 12)
#define APPLE_CPUFREQ_PSTATE_SET_BIT            (UINT64_C(1) << 25)
#define APPLE_CPUFREQ_PSTATE_BUSY_BIT           (UINT64_C(1) << 31)
#define APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US 400u
#define APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US   2000u
#define APPLE_CPUFREQ_PSTATE_TIMEOUT_US         APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US
#define APPLE_CPUFREQ_STATUS_CUR_SHIFT          5u
#define APPLE_CPUFREQ_STATUS_CUR_MASK           UINT64_C(0x1F)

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
    /* Accepts \_SB.[SOC.|DIE0.]CLU<d>.(CPU<hex>|CP<dd>) or \_SB.DIE0.CL0<d>.C0<dd> */
    AppleCpuFreqAcpiPathFlexible = 3,
} APPLE_CPUFREQ_ACPI_PATH_KIND;

typedef struct _APPLE_CPUFREQ_DOMAIN_DESC {
    const char *Name;
    const char *AdtOppPropName;     /* /arm-io/pmgr voltage-states*-sram property */
    uint32_t AdtState0Default;      /* Default first P-state index if PMGR omits cpu-perf-state0-index */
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
    uint32_t TransitionTimeoutUs;   /* Per-step BUSY poll bound in microseconds */
    bool HasStatusCurPs;
    bool HasDesired2;               /* M1-gen dual DESIRED1[4:0] + DESIRED2[15:12] */
    bool StepUpOnly;                /* Ramp upward one state at a time (cur + 1); jump directly down */
    APPLE_CPUFREQ_ACPI_PATH_KIND AcpiPathKind;
    APPLE_CPUFREQ_DOMAIN_DESC Domains[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    APPLE_CPUFREQ_THERMAL_CFG Thermal;
} APPLE_CPUFREQ_SOC_PROFILE;

typedef struct _APPLE_CPUFREQ_RESOLVED_PROFILE {
    APPLE_CPUFREQ_SOC_PROFILE Profile;
    uint32_t StateMhzStorage[APPLE_CPUFREQ_CORE_MAX_DOMAINS][APPLE_CPUFREQ_CORE_MAX_STATES];
    uint32_t AdtOppDomainMask;      /* Bit i set when domain i OPP ladder came from live ADT */
    uint32_t LiveDomainMembers[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    bool AuraCppcOwned;             /* True when /chosen/aura,windows-cppc-v1 != 0 */
} APPLE_CPUFREQ_RESOLVED_PROFILE;

typedef struct _APPLE_CPUFREQ_THERMAL_STATE {
    const APPLE_CPUFREQ_SOC_PROFILE *Profile;
    APPLE_CPUFREQ_THERMAL_LEVEL Level;
    int32_t LastDieDeciC;
    int32_t LastSkinDeciC;
    uint32_t MaxState[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
} APPLE_CPUFREQ_THERMAL_STATE;

const APPLE_CPUFREQ_SOC_PROFILE *AppleCpuFreqProfileForChipId(uint32_t ChipId);

/* Returns true if the live ADT advertises /chosen/aura,windows-cppc-v1 != 0,
 * meaning Aura EL2 owns CPU DVFS through ACPI CPPC and the PEP must back off. */
bool AppleCpuFreqAdtHasAuraCppcV1(const uint8_t *AdtBuf, uint32_t AdtSize);

/* Resolve a runtime profile for ChipId, applying live ADT /arm-io/pmgr
 * voltage-states*-sram OPP tables (capping MaxState to the ADT length,
 * adopting silicon frequencies, marking dominated states in SkipStateMask,
 * and clamping thermal/nonlinear limits). Returns false if ChipId is unknown
 * or if Aura owns CPPC (Out->AuraCppcOwned == true). */
bool AppleCpuFreqResolveProfileFromAdt(
    uint32_t ChipId,
    const uint8_t *AdtBuf,
    uint32_t AdtSize,
    APPLE_CPUFREQ_RESOLVED_PROFILE *Out);

uint32_t AppleCpuFreqTransitionTimeoutUs(const APPLE_CPUFREQ_SOC_PROFILE *Profile);

bool AppleCpuFreqPlanNextStep(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t CurrentState,
    uint32_t TargetState,
    uint32_t *OutNextState);

/* Verify CLUSTER_PSTATE readback after a transition completed: BUSY must be
 * clear, decoded state must equal ExpectedState, and no unrelated control
 * bits outside DESIRED1/SET/BUSY/APSC_BUSY (plus DESIRED2 when HasDesired2)
 * may have changed relative to BeforeReg. */
bool AppleCpuFreqVerifyPStateReadback(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint64_t BeforeReg,
    uint64_t AfterReg,
    uint32_t ExpectedState);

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

/*
 * One step of the Low Power Mode package power limiter. Caps[d] is domain d's
 * current power-budget cap and LpmMaxState[d] its Energy Saver ceiling.
 * Above TargetMw the last (fastest) domain gives up one usable state; an
 * earlier domain steps down only once every later one is at MinState. Below
 * 90% of TargetMw the first domain recovers first, each up to its ceiling.
 * Dominated states in SkipStateMask are stepped over. Returns false when no
 * cap should move.
 */
bool AppleCpuFreqLpmBudgetStep(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    const uint32_t *Caps,
    const uint32_t *LpmMaxState,
    uint32_t PkgMw,
    uint32_t TargetMw,
    uint32_t *OutDomain,
    uint32_t *OutCap);

/* Pure-integer IEEE-754 binary32 -> deci-Celsius conversion (no kernel FPU). */
bool AppleCpuFreqSmcFloatBitsToDeciC(uint32_t Bits, int32_t *OutDeciC);

/* Generic-timer ticks at FrequencyHz -> 100 ns units, without overflow for any tick count
 * (saturates at UINT64_MAX). A zero frequency yields 0. */
uint64_t AppleCpuFreqTicksTo100ns(uint64_t Ticks, uint64_t FrequencyHz);

/* Unified M1-M6 Deep Sleep / Modern Standby coordination state machine. */
#define APPLE_CPUFREQ_AURA_CAP_VALID        (UINT64_C(1) << 63)
#define APPLE_CPUFREQ_AURA_CAP_DEEP_WFI     (UINT64_C(1) << 0)
#define APPLE_CPUFREQ_AURA_CAP_STANDBY_WAKE (UINT64_C(1) << 1)
#define APPLE_CPUFREQ_AURA_CAP_SOC_SLEEP    (UINT64_C(1) << 2)

typedef enum _APPLE_CPUFREQ_SLEEP_ACTION {
    APPLE_CPUFREQ_SLEEP_ACT_NONE = 0,
    APPLE_CPUFREQ_SLEEP_ACT_STBY_ENTER = 1,
    APPLE_CPUFREQ_SLEEP_ACT_STBY_EXIT = 2,
    APPLE_CPUFREQ_SLEEP_ACT_SOC_PREPARE = 3,
    APPLE_CPUFREQ_SLEEP_ACT_SOC_RESUME = 4
} APPLE_CPUFREQ_SLEEP_ACTION;

typedef struct _APPLE_CPUFREQ_SLEEP_STATE {
    bool HasDeepWfi;
    bool HasStandbyWake;
    bool HasSocSleep;
    bool DisplayOff;
    bool LowPowerEpoch;
    bool StandbyActive;
    bool Prepared;
    uint64_t DeepSleepEntries;
    uint64_t DeepSleepTicks;
} APPLE_CPUFREQ_SLEEP_STATE;

void AppleCpuFreqSleepInit(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    uint64_t AuraCaps,
    bool StandbyWakeDisable);

uint32_t AppleCpuFreqSleepPlatformStateCount(
    const APPLE_CPUFREQ_SLEEP_STATE *State);

APPLE_CPUFREQ_SLEEP_ACTION AppleCpuFreqSleepUpdateEpoch(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    bool DisplayOff,
    bool LowPowerEpoch);

void AppleCpuFreqSleepSetPrepared(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    bool Prepared);

bool AppleCpuFreqSleepShouldPausePoll(
    const APPLE_CPUFREQ_SLEEP_STATE *State);

bool AppleCpuFreqSleepShouldClampMinOpp(
    const APPLE_CPUFREQ_SLEEP_STATE *State);

bool AppleCpuFreqSleepTestIdle(
    const APPLE_CPUFREQ_SLEEP_STATE *State,
    uint32_t ProcessorState,
    uint32_t PlatformState,
    uint32_t *OutVetoReason);

void AppleCpuFreqSleepRecordDeepEntry(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    uint64_t StartTick,
    uint64_t EndTick);
