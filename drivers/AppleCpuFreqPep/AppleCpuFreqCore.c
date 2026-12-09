/* SPDX-License-Identifier: MIT */
/* Portable multi-SoC Apple Silicon CPU DVFS & thermal throttling core. */

#include "AppleCpuFreqCore.h"

/* ---- SoC OPP & SMC Sensor Tables ----------------------------------------- */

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
    { 'T', 'f', '0', '6' }, { 'T', 'f', '1', '6' },
    { 'T', 'f', '2', '6' }, { 'T', 'f', '3', '6' },
    { 'T', 'f', '4', '6' }, { 'T', 'g', '0', '4' },
    { 'T', 'g', '0', 'C' }, { 'T', 'g', '1', '6' },
    { 'T', 'g', '2', '1' }, { 'T', 'g', '3', '3' },
};

/* ---- Declarative SoC Profiles -------------------------------------------- */

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8142 = {
    .ChipId = 0x8142u,
    .Name = "Apple M5 (T8142)",
    .DomainCount = 2u,
    .MaxCpus = 10u,
    .HasStatusCurPs = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathCluCpu,
    .Domains = {
        {
            .Name = "ECPU0",
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 9u,
            .SkipStateMask = 0u,
            .StateTableLen = 10u,
            .StateMhz = kT8142EcpuMhz,
            .ThermalMaxState = { 9u, 7u, 6u, 5u },
        },
        {
            .Name = "PCPU0",
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 6u,
            .Members = 4u,
            .MinState = 1u,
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
    .HasStatusCurPs = true,
    .AcpiPathKind = AppleCpuFreqAcpiPathDieCl0C0,
    .Domains = {
        {
            .Name = "ECPU0",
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
    .HasStatusCurPs = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathT8152,
    .Domains = {
        {
            .Name = "ECPU0",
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

const APPLE_CPUFREQ_SOC_PROFILE *
AppleCpuFreqProfileForChipId(uint32_t ChipId)
{
    switch (ChipId) {
    case 0x8152u:
        return &kProfileT8152;
    case 0x8142u:
        return &kProfileT8142;
    case 0x6031u:
    case 0x6034u:
        return &kProfileT6031;
    default:
        return NULL;
    }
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

    *OutReg = (CurrentReg & ~APPLE_CPUFREQ_PSTATE_STATE_MASK) |
              APPLE_CPUFREQ_PSTATE_SET_BIT | (uint64_t)DesiredState;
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
