#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end verification for AppleCpuFreqPep ADT OPP resolution, safe
CLUSTER_PSTATE transitions, fail-stop readback checks, Aura CPPC mutual
exclusion, kernel safety, and ARM64 WDK cross-build.

Produces a verifiable JSON artifact at <out>/cpufreq-pep-safety-e2e.json.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time


REPO = Path(__file__).resolve().parents[2]


def align4(n: int) -> int:
    return (n + 3) & ~3


def build_adt_node(name: str, props: list[tuple[str, bytes]], children: list[bytes]) -> bytes:
    all_props = [("name", name.encode("ascii") + b"\x00")] + props
    out = bytearray()
    out += struct.pack("<II", len(all_props), len(children))
    for pname, pval in all_props:
        nb = pname.encode("ascii")
        assert len(nb) < 32, f"prop name too long: {pname}"
        out += nb.ljust(32, b"\x00")
        out += struct.pack("<I", len(pval))
        out += pval
        pad = align4(len(pval)) - len(pval)
        if pad:
            out += b"\x00" * pad
    for ch in children:
        out += ch
    return bytes(out)


def opp_pairs(freqs: list[int], base_mv: int = 650) -> bytes:
    out = bytearray()
    for i, f in enumerate(freqs):
        out += struct.pack("<II", f, base_mv + i * 25)
    return bytes(out)


HARNESS_C = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AppleAdtCore.h"
#include "AppleCpuFreqCore.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__); \
        g_failures++; \
    } \
} while (0)

static uint8_t *load_file(const char *path, uint32_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_len = (uint32_t)sz;
    return buf;
}

/* Simulated cluster hardware register with fail-stop state machine matching
 * AppleCpuFreqPep.c ApplyDomainPStateLocked. */
typedef struct {
    uint64_t reg;
    bool faulted;
    bool force_busy_timeout;
    uint64_t corrupt_xor_mask;
    uint32_t step_trace[32];
    uint32_t step_count;
} sim_cluster;

static int sim_apply(const APPLE_CPUFREQ_SOC_PROFILE *prof, uint32_t dom,
                     sim_cluster *hw, uint32_t desired) {
    const APPLE_CPUFREQ_DOMAIN_DESC *d = &prof->Domains[dom];
    if (hw->faulted) return -3;
    if (desired < d->MinState || desired > d->MaxState) return -1;
    if (hw->force_busy_timeout) {
        hw->faulted = true;
        return -2;
    }
    uint64_t before = hw->reg;
    uint32_t cur = 0;
    if (!AppleCpuFreqDecodePState(before, &cur) || cur < 1u || cur >= APPLE_CPUFREQ_CORE_MAX_STATES) {
        hw->faulted = true;
        return -4;
    }
    while (cur != desired) {
        uint32_t next = 0;
        uint64_t nextReg = 0;
        if (!AppleCpuFreqPlanNextStep(prof, dom, cur, desired, &next))
            return -1;
        if (!AppleCpuFreqEncodePState(prof, dom, hw->reg, next, &nextReg))
            return -1;
        /* Simulate hardware clearing BUSY, accepting next state, toggling APSC_BUSY. */
        hw->reg = (nextReg & ~APPLE_CPUFREQ_PSTATE_BUSY_BIT) ^ hw->corrupt_xor_mask;
        if (hw->step_count < 32u)
            hw->step_trace[hw->step_count++] = next;
        if (!AppleCpuFreqVerifyPStateReadback(prof, before, hw->reg, next)) {
            hw->faulted = true;
            return -4;
        }
        cur = next;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 8) {
        fprintf(stderr, "usage: harness <t8142_full> <t8142_binned> <t8142_traildom> "
                        "<t8103_hz> <t8152_child> <corrupt> <cppc_owned>\n");
        return 2;
    }

    uint32_t len = 0;
    uint8_t *buf = NULL;
    APPLE_CPUFREQ_RESOLVED_PROFILE rp;

    /* 1. T8142 full ADT with P19 dominated (4416 <= 4428) */
    buf = load_file(argv[1], &len);
    CHECK(buf != NULL, "load t8142_full");
    CHECK(AppleAdtDetectChipId(buf, len) == 0x8142u, "t8142 chip-id detected");
    CHECK(!AppleCpuFreqAdtHasAuraCppcV1(buf, len), "t8142 full has no cppc-v1");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp), "resolve t8142_full");
    CHECK(!rp.AuraCppcOwned, "t8142_full not cppc-owned");
    CHECK(rp.AdtOppDomainMask == 0x3u, "t8142_full loaded E and P from ADT");
    CHECK(rp.Profile.StepUpOnly == true, "t8142 StepUpOnly enabled");
    CHECK(AppleCpuFreqTransitionTimeoutUs(&rp.Profile) == 2000u, "t8142 timeout 2000us");
    CHECK(rp.Profile.Domains[0].MinState == 2u, "t8142 E MinState == 2");
    CHECK(rp.Profile.Domains[0].MaxState == 9u, "t8142 E MaxState == 9");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 0u, 9u) == 3048u, "t8142 E9 == 3048 MHz");
    CHECK(rp.Profile.Domains[1].MinState == 2u, "t8142 P MinState == 2");
    CHECK(rp.Profile.Domains[1].MaxState == 20u, "t8142 P MaxState == 20");
    CHECK((rp.Profile.Domains[1].SkipStateMask & (1u << 19)) != 0u, "t8142 P19 auto-marked dominated");
    CHECK(AppleCpuFreqMhzToNearestState(&rp.Profile, 1u, 4416u) != 19u, "MhzToNearest skips dominated P19");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 20u) == 4464u, "t8142 P20 == 4464 MHz");
    free(buf);

    /* 1a. Low Power Mode package power limiter on the T8142 ladders
     *     (E 2..9, P 2..20 with dominated P19), 5 W budget. */
    {
        uint32_t caps[2], lpm[2] = {9u, 16u}, dom = 99u, cap = 99u;
        caps[0] = 9u; caps[1] = 16u;
        CHECK(AppleCpuFreqLpmBudgetStep(&rp.Profile, caps, lpm, 6000u, 5000u, &dom, &cap) &&
              dom == 1u && cap == 15u, "LPM over budget steps P down first");
        caps[1] = 20u;
        CHECK(AppleCpuFreqLpmBudgetStep(&rp.Profile, caps, lpm, 6000u, 5000u, &dom, &cap) &&
              dom == 1u && cap == 18u, "LPM step down skips dominated P19");
        caps[1] = 2u;
        CHECK(AppleCpuFreqLpmBudgetStep(&rp.Profile, caps, lpm, 6000u, 5000u, &dom, &cap) &&
              dom == 0u && cap == 8u, "LPM steps E down once P is at MinState");
        caps[0] = 2u;
        CHECK(!AppleCpuFreqLpmBudgetStep(&rp.Profile, caps, lpm, 6000u, 5000u, &dom, &cap),
              "LPM holds when both clusters are at MinState");
        caps[0] = 5u;
        CHECK(!AppleCpuFreqLpmBudgetStep(&rp.Profile, caps, lpm, 4600u, 5000u, &dom, &cap),
              "LPM holds inside the 90-100% band");
        CHECK(AppleCpuFreqLpmBudgetStep(&rp.Profile, caps, lpm, 4000u, 5000u, &dom, &cap) &&
              dom == 0u && cap == 6u, "LPM under budget recovers E first");
        caps[0] = 9u;
        CHECK(AppleCpuFreqLpmBudgetStep(&rp.Profile, caps, lpm, 4000u, 5000u, &dom, &cap) &&
              dom == 1u && cap == 3u, "LPM recovers P once E is at its ceiling");
        caps[1] = 16u;
        CHECK(!AppleCpuFreqLpmBudgetStep(&rp.Profile, caps, lpm, 4000u, 5000u, &dom, &cap),
              "LPM recovery stops at the Energy Saver ceiling");
        lpm[1] = 20u; caps[1] = 18u;
        CHECK(AppleCpuFreqLpmBudgetStep(&rp.Profile, caps, lpm, 4000u, 5000u, &dom, &cap) &&
              dom == 1u && cap == 20u, "LPM step up skips dominated P19");
        lpm[1] = 30u; caps[1] = 20u;
        CHECK(!AppleCpuFreqLpmBudgetStep(&rp.Profile, caps, lpm, 4000u, 5000u, &dom, &cap),
              "LPM ceiling above MaxState is clamped");
        CHECK(!AppleCpuFreqLpmBudgetStep(&rp.Profile, caps, lpm, 6000u, 0u, &dom, &cap),
              "LPM without a budget does nothing");
        CHECK(!AppleCpuFreqLpmBudgetStep(&rp.Profile, caps, lpm, 0u, 5000u, &dom, &cap),
              "LPM without a power reading does nothing");
    }

    /* 1b. Simulated T8142 hardware transitions: ramp up step-by-step, jump down,
     *     boot handoff P1->P2, reject TargetState=1, APSC_BUSY allowed, corrupt-bit fail-stop */
    {
        sim_cluster hw;
        memset(&hw, 0, sizeof(hw));
        hw.reg = 0x40010au; /* J813 P handoff = state 10 */
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 1u) == -1, "T8142 rejects TargetState=1");
        CHECK(!hw.faulted, "invalid caller target does not latch fault");
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 14u) == 0, "T8142 ramp 10->14 succeeds");
        CHECK(hw.step_count == 4u && hw.step_trace[0] == 11u && hw.step_trace[1] == 12u &&
              hw.step_trace[2] == 13u && hw.step_trace[3] == 14u,
              "T8142 ramp up stepped 11,12,13,14");
        hw.step_count = 0;
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 2u) == 0, "T8142 ramp down 14->2 succeeds");
        CHECK(hw.step_count == 1u && hw.step_trace[0] == 2u, "T8142 ramp down jumped directly to 2");

        /* Boot at state 1 (300 MHz floor) -> stepping up to 2 works */
        hw.reg = 0x400101u;
        hw.step_count = 0;
        CHECK(sim_apply(&rp.Profile, 0u, &hw, 2u) == 0, "T8142 boot P1->P2 succeeds");
        CHECK(hw.step_count == 1u && hw.step_trace[0] == 2u, "T8142 P1->P2 took 1 step");

        /* APSC_BUSY bit toggling is permitted; DESIRED2 or unrelated control bit flip is rejected */
        CHECK(AppleCpuFreqVerifyPStateReadback(&rp.Profile, 0x40010au,
              (0x40010bu | APPLE_CPUFREQ_PSTATE_SET_BIT | APPLE_CPUFREQ_PSTATE_APSC_BUSY_BIT), 11u),
              "T8142 allows SET + APSC_BUSY");
        CHECK(!AppleCpuFreqVerifyPStateReadback(&rp.Profile, 0x40010au,
              (0x40010bu | APPLE_CPUFREQ_PSTATE_SET_BIT | (UINT64_C(1) << 12)), 11u),
              "T8142 rejects unexpected DESIRED2 mutation");
        CHECK(!AppleCpuFreqVerifyPStateReadback(&rp.Profile, 0x40010au,
              ((0x40010bu | APPLE_CPUFREQ_PSTATE_SET_BIT) ^ (UINT64_C(1) << 22)), 11u),
              "T8142 rejects unrelated control bit 22 mutation");
        CHECK(!AppleCpuFreqVerifyPStateReadback(&rp.Profile, 0x40010au,
              (0x40010bu | APPLE_CPUFREQ_PSTATE_SET_BIT | APPLE_CPUFREQ_PSTATE_BUSY_BIT), 11u),
              "T8142 rejects BUSY still set");

        /* Fail-stop latch on corrupt readback */
        hw.reg = 0x40010au;
        hw.corrupt_xor_mask = (UINT64_C(1) << 22);
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 12u) == -4, "corrupt readback fails transition");
        CHECK(hw.faulted, "corrupt readback latches per-cluster fault");
        hw.corrupt_xor_mask = 0;
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 10u) == -3, "faulted cluster refuses further writes");

        /* Fail-stop latch on BUSY timeout */
        memset(&hw, 0, sizeof(hw));
        hw.reg = 0x40010au;
        hw.force_busy_timeout = true;
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 11u) == -2, "BUSY timeout fails");
        CHECK(hw.faulted, "BUSY timeout latches fault");
        hw.force_busy_timeout = false;
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 11u) == -3, "timed-out cluster stays fail-stopped");
    }

    /* 2. T8142 binned / shorter ADT (E caps at 6, P caps at 14) */
    buf = load_file(argv[2], &len);
    CHECK(buf != NULL, "load t8142_binned");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp), "resolve t8142_binned");
    CHECK(rp.AdtOppDomainMask == 0x3u, "t8142_binned loaded both from ADT");
    CHECK(rp.Profile.Domains[0].MaxState == 6u, "binned E capped at state 6");
    CHECK(rp.Profile.Domains[1].MaxState == 14u, "binned P capped at state 14");
    CHECK(rp.Profile.Domains[0].ThermalMaxState[0] == 6u &&
          rp.Profile.Domains[0].ThermalMaxState[1] == 6u,
          "binned E thermal ceilings clamped <= 6");
    CHECK(rp.Profile.Domains[1].ThermalMaxState[0] == 14u &&
          rp.Profile.Domains[1].ThermalMaxState[1] == 12u,
          "binned P thermal ceilings clamped <= 14");
    {
        APPLE_CPUFREQ_THERMAL_STATE ts;
        AppleCpuFreqThermalInit(&ts, &rp.Profile);
        CHECK(ts.MaxState[0] == 6u && ts.MaxState[1] == 14u, "thermal init respects ADT cap");
    }
    free(buf);

    /* 3. T8142 trailing-dominated P19 (ends at P19=4416 <= P18=4428) */
    buf = load_file(argv[3], &len);
    CHECK(buf != NULL, "load t8142_traildom");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp), "resolve t8142_traildom");
    CHECK(rp.Profile.Domains[1].MaxState == 18u, "trailing dominated P19 trimmed to P18");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 18u) == 4428u, "P18 MHz == 4428");
    free(buf);

    /* 4. T8103 (M1 Air) Hz ADT with 15 P-states -> capped at qualified P12 (2988 MHz) */
    buf = load_file(argv[4], &len);
    CHECK(buf != NULL, "load t8103_hz");
    CHECK(AppleAdtDetectChipId(buf, len) == 0x8103u, "t8103 chip-id detected");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8103u, buf, len, &rp), "resolve t8103_hz");
    CHECK(rp.AdtOppDomainMask == 0x3u, "t8103 Hz tables loaded");
    CHECK(rp.Profile.Domains[0].MinState == 1u && rp.Profile.Domains[0].MaxState == 5u, "t8103 E 1..5");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 0u, 5u) == 2064u, "t8103 E5 == 2064 MHz from Hz");
    CHECK(rp.Profile.Domains[1].MinState == 1u && rp.Profile.Domains[1].MaxState == 12u,
          "t8103 P capped at qualified P12 despite 15 ADT entries");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 12u) == 2988u, "t8103 P12 == 2988 MHz from Hz");
    CHECK(AppleCpuFreqTransitionTimeoutUs(&rp.Profile) == 400u, "t8103 timeout 400us");
    CHECK(rp.Profile.StepUpOnly == false && rp.Profile.HasDesired2 == true, "t8103 direct jump + DESIRED2");
    {
        sim_cluster hw;
        memset(&hw, 0, sizeof(hw));
        hw.reg = 0x00001001u;
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 12u) == 0, "t8103 direct jump 1->12 succeeds");
        CHECK(hw.step_count == 1u && hw.step_trace[0] == 12u, "t8103 jumped in 1 step");
        CHECK(((hw.reg >> 12) & 0xFu) == 12u, "t8103 updated DESIRED2");
    }
    free(buf);

    /* 5. T8152 (M6) on /arm-io/pmgr-child with explicit cpu-perf-state0-index = 2 */
    buf = load_file(argv[5], &len);
    CHECK(buf != NULL, "load t8152_child");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8152u, buf, len, &rp), "resolve t8152_child");
    CHECK(rp.AdtOppDomainMask == 0x3u, "t8152 pmgr-child loaded");
    CHECK(rp.Profile.Domains[0].MinState == 2u && rp.Profile.Domains[0].MaxState == 8u, "t8152 E 2..8");
    CHECK(rp.Profile.Domains[1].MinState == 2u && rp.Profile.Domains[1].MaxState == 21u, "t8152 P 2..21");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 21u) == 4788u, "t8152 P21 == 4788 MHz");
    free(buf);

    /* 6. Corrupt / adversarial ADT -> safe fallback to static profile */
    buf = load_file(argv[6], &len);
    CHECK(buf != NULL, "load corrupt");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp), "corrupt ADT falls back cleanly");
    CHECK(rp.AdtOppDomainMask == 0u, "corrupt OPP tables rejected");
    CHECK(rp.Profile.Domains[0].MinState == 2u && rp.Profile.Domains[0].MaxState == 9u,
          "fallback E static ladder intact");
    CHECK(rp.Profile.Domains[1].MinState == 2u && rp.Profile.Domains[1].MaxState == 20u,
          "fallback P static ladder intact");
    /* Truncated / NULL ADT also safe */
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, 16u, &rp), "truncated ADT falls back");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, NULL, 0u, &rp), "NULL ADT falls back");
    free(buf);

    /* 7. Aura CPPC mutual exclusion (/chosen/aura,windows-cppc-v1 = 1) */
    buf = load_file(argv[7], &len);
    CHECK(buf != NULL, "load cppc_owned");
    CHECK(AppleCpuFreqAdtHasAuraCppcV1(buf, len), "detected aura,windows-cppc-v1 == 1");
    CHECK(!AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp),
          "PEP backs off when Aura owns CPPC");
    CHECK(rp.AuraCppcOwned == true, "AuraCppcOwned flag reported");
    free(buf);

    /* 8. Platform idle residency: generic-timer ticks -> 100 ns units */
    CHECK(AppleCpuFreqTicksTo100ns(24000000u, 24000000u) == 10000000u, "1 s at 24 MHz == 10^7");
    CHECK(AppleCpuFreqTicksTo100ns(24u, 24000000u) == 10u, "24 ticks at 24 MHz == 1 us");
    CHECK(AppleCpuFreqTicksTo100ns(1u, 24000000u) == 0u, "sub-100ns rounds down");
    CHECK(AppleCpuFreqTicksTo100ns(12345u, 0u) == 0u, "zero frequency reports 0");
    CHECK(AppleCpuFreqTicksTo100ns(UINT64_C(24000000) * 86400u * 365u, 24000000u) ==
              UINT64_C(10000000) * 86400u * 365u, "a year at 24 MHz is exact");
    CHECK(AppleCpuFreqTicksTo100ns(UINT64_MAX, 24000000u) ==
              (UINT64_MAX / 24000000u) * 10000000u +
              (UINT64_MAX % 24000000u) * 10000000u / 24000000u, "UINT64_MAX ticks do not overflow");
    CHECK(AppleCpuFreqTicksTo100ns(UINT64_MAX, 1u) == UINT64_MAX, "1 Hz saturates");

    /* 9. Unified M1-M6 Deep Sleep Coordinator failure-mode verification:
     *    FM-PEP-1: 36-bit (M1/M2) vs 42-bit (M3/M4/M5/M6) ADT PA from ID_AA64MMFR0_EL1.
     *    FM-PEP-2: SMC thermal/LPM polling paused whenever DisplayOff || LowPowerEpoch.
     *    FM-PEP-4: Platform State 1 (SoCDeepSleep) VETOED unless Prepared && (LowPowerEpoch || DisplayOff).
     *    FM-PEP-5: Idempotent PREPARE/RESUME across overlapping DisplayOff & LowPowerEpoch edges.
     *    FM-PEP-6: Legacy Aura EL2 (no HV_AURA_CAP_SOC_SLEEP) exposes only 1 platform state and falls back to AURASTBY.
     *    FM-PEP-7: Min-OPP clamp active across all 14 M1-M6 profiles (incl. T8142 and 3-cluster T6031).
     *    FM-PEP-8: Deep sleep entry count & monotonic tick accumulation.
     *    FM-PEP-9: Out-of-range PlatformState/ProcessorState rejected. */
    {
        /* FM-PEP-1: 36-bit PARange=1 -> 0xF30000000, 42-bit PARange=3 -> 0x5300000000 */
        CHECK(AppleAdtAuraEl2PaFromMmfr0(1ULL) == APPLE_ADT_AURA_EL2_PA_36BIT,
              "FM-PEP-1: 36-bit M1/M2 ADT PA selected via Mmfr0");
        CHECK(AppleAdtAuraEl2PaFromMmfr0(3ULL) == APPLE_ADT_AURA_EL2_PA_42BIT,
              "FM-PEP-1: 42-bit M3-M6 ADT PA selected via Mmfr0");

        /* FM-PEP-6: Caps without HV_AURA_CAP_VALID or without HV_AURA_CAP_SOC_SLEEP */
        APPLE_CPUFREQ_SLEEP_STATE slp;
        AppleCpuFreqSleepInit(&slp, 0ULL, false);
        CHECK(AppleCpuFreqSleepPlatformStateCount(&slp) == 1u, "FM-PEP-6: invalid caps -> 1 platform state");
        CHECK(!slp.HasDeepWfi && !slp.HasStandbyWake && !slp.HasSocSleep, "FM-PEP-6: invalid caps clear all flags");

        /* Legacy caps: DEEP_WFI + STANDBY_WAKE, no SOC_SLEEP */
        AppleCpuFreqSleepInit(&slp, (UINT64_C(1) << 63) | 0x3ULL, false);
        CHECK(AppleCpuFreqSleepPlatformStateCount(&slp) == 1u, "FM-PEP-6: legacy caps -> 1 platform state");
        CHECK(slp.HasDeepWfi && slp.HasStandbyWake && !slp.HasSocSleep, "FM-PEP-6: legacy flags set");
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, true, false) == APPLE_CPUFREQ_SLEEP_ACT_STBY_ENTER,
              "FM-PEP-6: legacy display off -> AURASTBY ENTER");
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, true, true) == APPLE_CPUFREQ_SLEEP_ACT_NONE,
              "FM-PEP-5: legacy overlapping LPE does not duplicate ENTER");
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, false, true) == APPLE_CPUFREQ_SLEEP_ACT_NONE,
              "FM-PEP-5: legacy display on while LPE active holds standby");
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, false, false) == APPLE_CPUFREQ_SLEEP_ACT_STBY_EXIT,
              "FM-PEP-6: legacy wake -> AURASTBY EXIT");

        /* StandbyWakeDisable=1 suppresses both AURASTBY and AURASLP */
        AppleCpuFreqSleepInit(&slp, (UINT64_C(1) << 63) | 0x7ULL, true);
        CHECK(AppleCpuFreqSleepPlatformStateCount(&slp) == 1u, "FM-PEP-6: StandbyWakeDisable suppresses State 1");
        CHECK(!slp.HasSocSleep && !slp.HasStandbyWake && slp.HasDeepWfi,
              "FM-PEP-6: StandbyWakeDisable keeps DeepWfi only");

        /* Full Aura EL2 Deep Sleep caps: VALID | DEEP_WFI | STANDBY_WAKE | SOC_SLEEP */
        AppleCpuFreqSleepInit(&slp, (UINT64_C(1) << 63) | 0x7ULL, false);
        CHECK(AppleCpuFreqSleepPlatformStateCount(&slp) == 2u, "FM-PEP-6: SOC_SLEEP advertises 2 platform states");
        CHECK(!AppleCpuFreqSleepShouldPausePoll(&slp), "FM-PEP-2: active state does not pause SMC poll");
        CHECK(!AppleCpuFreqSleepShouldClampMinOpp(&slp), "FM-PEP-7: active state does not clamp OPP");

        /* FM-PEP-4: Platform State 1 MUST veto while active / unprepared */
        uint32_t veto = 99u;
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 0u, 0u, &veto) && veto == 0u,
              "State 0 allowed when active");
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 1u, 0u, &veto) && veto == 0u,
              "State 0 allowed from C2 Deep WFI");
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 0u, 1u, &veto) && veto == 1u,
              "FM-PEP-4: State 1 VETOED while display on & LPE off");
        CHECK(!AppleCpuFreqSleepTestIdle(&slp, 2u, 0u, &veto),
              "FM-PEP-9: invalid ProcessorState rejected");
        CHECK(!AppleCpuFreqSleepTestIdle(&slp, 0u, 2u, &veto),
              "FM-PEP-9: invalid PlatformState >= 2 rejected");

        /* Display OFF -> AURASLP PREPARE (1), poll paused, min OPP clamped */
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, true, false) == APPLE_CPUFREQ_SLEEP_ACT_SOC_PREPARE,
              "FM-PEP-5: display off -> AURASLP PREPARE");
        CHECK(AppleCpuFreqSleepShouldPausePoll(&slp), "FM-PEP-2: display off pauses 200ms SMC poll");
        CHECK(AppleCpuFreqSleepShouldClampMinOpp(&slp), "FM-PEP-7: display off clamps min OPP");
        /* Before PREPARE succeeds, State 1 is still vetoed */
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 1u, 1u, &veto) && veto == 1u,
              "FM-PEP-4: State 1 vetoed until PREPARE acknowledged");
        AppleCpuFreqSleepSetPrepared(&slp, true);
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 0u, 1u, &veto) && veto == 0u,
              "FM-PEP-4: State 1 allowed when Prepared && DisplayOff");
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 1u, 1u, &veto) && veto == 0u,
              "FM-PEP-4: State 1 allowed from C2 when Prepared && DisplayOff");

        /* Overlapping LowPowerEpoch enter must not double-PREPARE */
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, true, true) == APPLE_CPUFREQ_SLEEP_ACT_NONE,
              "FM-PEP-5: LPE enter while DisplayOff does not double-PREPARE");
        /* Display turns on while LPE still active -> stay prepared, stay paused */
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, false, true) == APPLE_CPUFREQ_SLEEP_ACT_NONE,
              "FM-PEP-5: Display ON while LPE still active does not premature RESUME");
        CHECK(AppleCpuFreqSleepShouldPausePoll(&slp), "FM-PEP-2: LPE alone pauses SMC poll");
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 0u, 1u, &veto) && veto == 0u,
              "FM-PEP-4: State 1 allowed while Prepared && LowPowerEpoch");

        /* FM-PEP-8: Record deep sleep entries and monotonic tick accumulation */
        AppleCpuFreqSleepRecordDeepEntry(&slp, 1000u, 25000u);
        AppleCpuFreqSleepRecordDeepEntry(&slp, 50000u, 40000u); /* backwards guard */
        CHECK(slp.DeepSleepEntries == 2u, "FM-PEP-8: two deep sleep entries counted");
        CHECK(slp.DeepSleepTicks == 24000u, "FM-PEP-8: monotonic ticks accumulated safely");

        /* LPE exits while Display ON -> AURASLP RESUME (3), State 1 immediately vetoed again */
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, false, false) == APPLE_CPUFREQ_SLEEP_ACT_SOC_RESUME,
              "FM-PEP-5: wake -> AURASLP RESUME");
        CHECK(!slp.Prepared, "FM-PEP-4: RESUME clears Prepared");
        CHECK(!AppleCpuFreqSleepShouldPausePoll(&slp), "FM-PEP-2: wake resumes SMC poll");
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 0u, 1u, &veto) && veto == 1u,
              "FM-PEP-4: State 1 vetoed immediately on wake");

        /* FM-PEP-7: Verify all M1-M6 profiles including T6031 (3-cluster) resolve & have valid MinState */
        static const uint32_t kAllChips[] = {
            0x8103u, 0x6000u, 0x6001u,
            0x8112u, 0x6020u, 0x6021u,
            0x8122u, 0x6030u, 0x6031u, 0x6034u,
            0x8132u, 0x6040u, 0x6041u,
            0x8142u, 0x8152u
        };
        for (size_t ci = 0; ci < sizeof(kAllChips) / sizeof(kAllChips[0]); ci++) {
            const APPLE_CPUFREQ_SOC_PROFILE *p = AppleCpuFreqProfileForChipId(kAllChips[ci]);
            CHECK(p != NULL && p->DomainCount >= 2u && p->DomainCount <= APPLE_CPUFREQ_CORE_MAX_DOMAINS,
                  "FM-PEP-7: every M1-M6 profile exists with valid domain count");
            if (p != NULL) {
                for (uint32_t di = 0; di < p->DomainCount; di++) {
                    CHECK(p->Domains[di].MinState >= 1u &&
                          p->Domains[di].MinState <= p->Domains[di].MaxState,
                          "FM-PEP-7: domain MinState <= MaxState");
                }
            }
        }
    }

    printf("CHECKS=%d FAILURES=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
"""


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run_cmd(cmd: list[str], env: dict[str, str] | None = None, cwd: Path | None = None) -> tuple[int, str, float]:
    t0 = time.monotonic()
    r = subprocess.run(cmd, env=env, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    return r.returncode, r.stdout, round(time.monotonic() - t0, 3)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--out",
        type=Path,
        default=REPO / "build" / "e2e" / "cpufreq-pep-safety",
        help="Output directory for E2E artifacts",
    )
    args = ap.parse_args()

    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    report: dict[str, object] = {"repo": str(REPO), "stages": [], "pass": False}

    # Stage 1: kernel safety check
    rc, out, dur = run_cmd([sys.executable, str(REPO / "tests" / "check-kernel-safety.py")], cwd=REPO)
    report["stages"].append({"name": "kernel-safety", "rc": rc, "seconds": dur, "output": out.strip()})
    if rc != 0:
        print(out, file=sys.stderr)
        (out_dir / "cpufreq-pep-safety-e2e.json").write_text(json.dumps(report, indent=2) + "\n")
        return 1

    # Stage 1b: platform idle state rules in the driver source. Platform state 0 must depend on
    # every registered CPU (otherwise one CPU's WFI counts as platform idle), must not write the
    # OS-owned DependencyArrayCount, and must report measured residency, not a scaled count.
    pep_src = (REPO / "drivers" / "AppleCpuFreqPep" / "AppleCpuFreqPep.c").read_text()
    platform_rules = {
        "dependency per registered CPU": "DependencyArray[used].TargetProcessor = gCpus[i].KernelHandle" in pep_src,
        "DependencyArrayCount is read only": "DependencyArrayCount =" not in pep_src,
        "residency from generic timer": "AppleCpuFreqTicksTo100ns(" in pep_src,
        "every idle exit ends the interval": pep_src.count("PlatformIdleLeave();") >= 2,
        "interval starts only for platform state 0": "InterlockedExchange64(&gPlatformIdleStart, (LONG64)ReadGenericTimerCount())" in pep_src,
        "FM-PEP-1: ReadLowPowerParamsFromAdt uses AppleAdtAuraEl2PaFromMmfr0": (
            "AppleAdtAuraEl2PaFromMmfr0" in pep_src
            and (pep_src.count("AppleAdtAuraEl2PaFromMmfr0") >= 2 or pep_src.count("ReadAuraAdtPa()") >= 2)
            and "pa.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;" not in pep_src
        ),
        "FM-PEP-2: Thermal/LPM thread pauses on DisplayOff || LowPowerEpoch": "AppleCpuFreqSleepShouldPausePoll(" in pep_src,
        "FM-PEP-4/6: AURASLP HVC contract wired": (
            "0x41555241534C5000ULL" in pep_src
            and "HV_AURA_CAP_SOC_SLEEP" in pep_src
            and "AppleCpuFreqSleepTestIdle(" in pep_src
        ),
    }
    failed = [k for k, ok in platform_rules.items() if not ok]
    report["stages"].append({"name": "platform-idle-source", "rc": 1 if failed else 0, "failed": failed})
    if failed:
        print("platform idle rules failed: " + ", ".join(failed), file=sys.stderr)
        (out_dir / "cpufreq-pep-safety-e2e.json").write_text(json.dumps(report, indent=2) + "\n")
        return 1

    # Stage 2: Production C E2E harness under ASan + UBSan with real binary ADT fixtures
    with tempfile.TemporaryDirectory(prefix="cpufreq-pep-e2e-") as td:
        tdir = Path(td)
        t8142_e = [972000, 1152000, 1584000, 1992000, 2352000, 2700000, 2964000, 3048000]
        t8142_p = [
            1308000, 1608000, 1932000, 2220000, 2508000, 2820000, 3072000, 3300000,
            3516000, 3720000, 3876000, 4020000, 4176000, 4248000, 4272000, 4332000,
            4428000, 4416000, 4464000,
        ]
        t8103_e_hz = [600_000_000, 972_000_000, 1_332_000_000, 1_704_000_000, 2_064_000_000]
        t8103_p_hz = [
            600_000_000, 828_000_000, 1_056_000_000, 1_284_000_000, 1_500_000_000,
            1_728_000_000, 1_956_000_000, 2_184_000_000, 2_388_000_000, 2_592_000_000,
            2_772_000_000, 2_988_000_000, 3_096_000_000, 3_144_000_000, 3_204_000_000,
        ]
        t8152_e = [972000, 1152000, 1584000, 1980000, 2304000, 2640000, 2940000]
        t8152_p = [
            1440000, 1728000, 2040000, 2340000, 2640000, 2940000, 3216000, 3468000,
            3696000, 3924000, 4092000, 4272000, 4416000, 4476000, 4512000, 4536000,
            4584000, 4644000, 4692000, 4788000,
        ]

        def make_adt(chip_id: int, pmgr_name: str, pmgr_props: list[tuple[str, bytes]],
                     chosen_extra: list[tuple[str, bytes]] | None = None) -> bytes:
            chosen = build_adt_node(
                "chosen",
                [("chip-id", struct.pack("<I", chip_id))] + (chosen_extra or []),
                [],
            )
            pmgr = build_adt_node(pmgr_name, pmgr_props, [])
            arm_io = build_adt_node("arm-io", [], [pmgr])
            return build_adt_node("device-tree", [], [chosen, arm_io])

        fixtures = {
            "t8142_full.adt": make_adt(0x8142, "pmgr", [
                ("voltage-states1-sram", opp_pairs(t8142_e)),
                ("voltage-states5-sram", opp_pairs(t8142_p)),
            ]),
            "t8142_binned.adt": make_adt(0x8142, "pmgr", [
                ("voltage-states1-sram", opp_pairs(t8142_e[:5])),   # E2..E6
                ("voltage-states5-sram", opp_pairs(t8142_p[:13])),  # P2..P14
            ]),
            "t8142_traildom.adt": make_adt(0x8142, "pmgr", [
                ("voltage-states1-sram", opp_pairs(t8142_e)),
                ("voltage-states5-sram", opp_pairs(t8142_p[:18])),  # ends at P19=4416 <= P18=4428
            ]),
            "t8103_hz.adt": make_adt(0x8103, "pmgr", [
                ("voltage-states1-sram", opp_pairs(t8103_e_hz)),
                ("voltage-states5-sram", opp_pairs(t8103_p_hz)),
            ]),
            "t8152_child.adt": make_adt(0x8152, "pmgr-child", [
                ("cpu-perf-state0-index", struct.pack("<I", 2)),
                ("voltage-states1-sram", opp_pairs(t8152_e)),
                ("voltage-states5-sram", opp_pairs(t8152_p)),
            ]),
            "corrupt.adt": make_adt(0x8142, "pmgr", [
                ("voltage-states1-sram", b"\x01\x02\x03\x04\x05"),  # misaligned
                ("voltage-states5-sram", opp_pairs([3000000, 900000, 3500000])),  # >50% corrupt drop
            ]),
            "cppc_owned.adt": make_adt(0x8142, "pmgr", [
                ("voltage-states1-sram", opp_pairs(t8142_e)),
                ("voltage-states5-sram", opp_pairs(t8142_p)),
            ], chosen_extra=[("aura,windows-cppc-v1", struct.pack("<I", 1))]),
        }
        fixture_paths: list[str] = []
        for fname, blob in fixtures.items():
            p = tdir / fname
            p.write_bytes(blob)
            fixture_paths.append(str(p))

        harness_c = tdir / "harness.c"
        harness_c.write_text(HARNESS_C)
        harness_bin = tdir / "harness"
        compile_cmd = [
            "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            f"-I{REPO / 'drivers' / 'AppleCpuFreqPep'}",
            f"-I{REPO / 'common' / 'adt'}",
            str(REPO / "drivers" / "AppleCpuFreqPep" / "AppleCpuFreqCore.c"),
            str(harness_c),
            "-o", str(harness_bin),
        ]
        rc, out, dur = run_cmd(compile_cmd, cwd=REPO)
        report["stages"].append({"name": "asan-ubsan-compile", "rc": rc, "seconds": dur, "output": out.strip()})
        if rc != 0:
            print(out, file=sys.stderr)
            (out_dir / "cpufreq-pep-safety-e2e.json").write_text(json.dumps(report, indent=2) + "\n")
            return 1

        rc, out, dur = run_cmd([str(harness_bin), *fixture_paths], cwd=REPO)
        report["stages"].append({"name": "asan-ubsan-e2e", "rc": rc, "seconds": dur, "output": out.strip()})
        if rc != 0:
            print(out, file=sys.stderr)
            (out_dir / "cpufreq-pep-safety-e2e.json").write_text(json.dumps(report, indent=2) + "\n")
            return 1

    # Stage 3: ARM64 WDK cross-build + Authenticode signing + PE/COFF verification
    arm64_out = out_dir / "arm64-build"
    env = os.environ.copy()
    env["OUT_DIR"] = str(arm64_out)
    rc, out, dur = run_cmd(
        [str(REPO / "drivers" / "AppleCpuFreqPep" / "build-macos.sh")],
        env=env,
        cwd=REPO,
    )
    sys_path = arm64_out / "AppleCpuFreqPep.sys"
    stage3: dict[str, object] = {"name": "arm64-wdk-build", "rc": rc, "seconds": dur, "output": out.strip()}
    if rc == 0 and sys_path.is_file():
        stage3["sys_path"] = str(sys_path)
        stage3["sys_sha256"] = sha256_file(sys_path)
        stage3["sys_bytes"] = sys_path.stat().st_size
    report["stages"].append(stage3)
    if rc != 0:
        print(out, file=sys.stderr)
        (out_dir / "cpufreq-pep-safety-e2e.json").write_text(json.dumps(report, indent=2) + "\n")
        return 1

    report["pass"] = True
    artifact = out_dir / "cpufreq-pep-safety-e2e.json"
    artifact.write_text(json.dumps(report, indent=2) + "\n")
    print(f"PASS: AppleCpuFreqPep safety E2E verified ({len(report['stages'])} stages); artifact: {artifact}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
