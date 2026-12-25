/* SPDX-License-Identifier: MIT */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AppleTsoIoctl.h"

static uint32_t field_u4(uint64_t reg, unsigned shift) {
    return (uint32_t)((reg >> shift) & 0xFULL);
}

static void decode_isa(const APPLE_TSO_CPU_INFO *c) {
    printf("  ID_AA64PFR0 = 0x%016llx  FP=%u AdvSIMD=%u GIC=%u SVE=%u DIT=%u CSV2=%u\n",
           (unsigned long long)c->IdAa64Pfr0,
           field_u4(c->IdAa64Pfr0, 16), field_u4(c->IdAa64Pfr0, 20),
           field_u4(c->IdAa64Pfr0, 24), field_u4(c->IdAa64Pfr0, 32),
           field_u4(c->IdAa64Pfr0, 48), field_u4(c->IdAa64Pfr0, 56));
    printf("  ID_AA64PFR1 = 0x%016llx  BT=%u SSBS=%u MTE=%u SME=%u CSV2_frac=%u\n",
           (unsigned long long)c->IdAa64Pfr1,
           field_u4(c->IdAa64Pfr1, 0), field_u4(c->IdAa64Pfr1, 4),
           field_u4(c->IdAa64Pfr1, 8), field_u4(c->IdAa64Pfr1, 24),
           field_u4(c->IdAa64Pfr1, 32));
    printf("  ID_AA64ISAR0= 0x%016llx  AES=%u SHA1=%u SHA2=%u CRC32=%u Atomic(LSE)=%u RDM=%u SHA3=%u DP=%u FHM=%u TS(FlagM)=%u RNDR=%u\n",
           (unsigned long long)c->IdAa64Isar0,
           field_u4(c->IdAa64Isar0, 4), field_u4(c->IdAa64Isar0, 8),
           field_u4(c->IdAa64Isar0, 12), field_u4(c->IdAa64Isar0, 16),
           field_u4(c->IdAa64Isar0, 20), field_u4(c->IdAa64Isar0, 28),
           field_u4(c->IdAa64Isar0, 32), field_u4(c->IdAa64Isar0, 44),
           field_u4(c->IdAa64Isar0, 48), field_u4(c->IdAa64Isar0, 52),
           field_u4(c->IdAa64Isar0, 60));
    printf("  ID_AA64ISAR1= 0x%016llx  DPB=%u JSCVT=%u FCMA=%u LRCPC=%u FRINTTS=%u SB=%u SPECRES=%u BF16=%u I8MM=%u\n",
           (unsigned long long)c->IdAa64Isar1,
           field_u4(c->IdAa64Isar1, 0), field_u4(c->IdAa64Isar1, 12),
           field_u4(c->IdAa64Isar1, 16), field_u4(c->IdAa64Isar1, 20),
           field_u4(c->IdAa64Isar1, 32), field_u4(c->IdAa64Isar1, 36),
           field_u4(c->IdAa64Isar1, 40), field_u4(c->IdAa64Isar1, 44),
           field_u4(c->IdAa64Isar1, 52));
    printf("  ID_AA64ISAR2= 0x%016llx  WFxT=%u RPRES=%u MOPS=%u BC(HBC)=%u CSSC=%u\n",
           (unsigned long long)c->IdAa64Isar2,
           field_u4(c->IdAa64Isar2, 0), field_u4(c->IdAa64Isar2, 4),
           field_u4(c->IdAa64Isar2, 48), field_u4(c->IdAa64Isar2, 52),
           field_u4(c->IdAa64Isar2, 56));
    printf("  ID_AA64MMFR0= 0x%016llx  PARange=%u TGran4=%u TGran16=%u FGT=%u ECV=%u\n",
           (unsigned long long)c->IdAa64Mmfr0,
           field_u4(c->IdAa64Mmfr0, 0), field_u4(c->IdAa64Mmfr0, 28),
           field_u4(c->IdAa64Mmfr0, 20), field_u4(c->IdAa64Mmfr0, 56),
           field_u4(c->IdAa64Mmfr0, 60));
    printf("  ID_AA64MMFR1= 0x%016llx  HAFDBS=%u VMIDBits=%u VH=%u AFP=%u\n",
           (unsigned long long)c->IdAa64Mmfr1,
           field_u4(c->IdAa64Mmfr1, 0), field_u4(c->IdAa64Mmfr1, 4),
           field_u4(c->IdAa64Mmfr1, 8), field_u4(c->IdAa64Mmfr1, 44));
    printf("  ID_AA64MMFR2= 0x%016llx  AT(LSE2)=%u UAO=%u VARange=%u ST=%u\n",
           (unsigned long long)c->IdAa64Mmfr2,
           field_u4(c->IdAa64Mmfr2, 32), field_u4(c->IdAa64Mmfr2, 4),
           field_u4(c->IdAa64Mmfr2, 16), field_u4(c->IdAa64Mmfr2, 28));
    printf("  ID_AA64MMFR3= 0x%016llx  SCTLRX=%u Spec_FPACC=%u\n",
           (unsigned long long)c->IdAa64Mmfr3,
           field_u4(c->IdAa64Mmfr3, 4), field_u4(c->IdAa64Mmfr3, 60));
}

static void dump_pf_flags(void) {
    struct { DWORD id; const char *name; } feats[] = {
        { 18, "PF_ARM_VFP_32_REGISTERS_AVAILABLE" },
        { 19, "PF_ARM_NEON_INSTRUCTIONS_AVAILABLE" },
        { 24, "PF_ARM_DIVIDE_INSTRUCTION_AVAILABLE" },
        { 25, "PF_ARM_64BIT_LOADSTORE_ATOMIC" },
        { 26, "PF_ARM_EXTERNAL_CACHE_AVAILABLE" },
        { 27, "PF_ARM_FMAC_INSTRUCTIONS_AVAILABLE" },
        { 29, "PF_ARM_V8_INSTRUCTIONS_AVAILABLE" },
        { 30, "PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE" },
        { 31, "PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE" },
        { 34, "PF_ARM_V81_ATOMIC_INSTRUCTIONS_AVAILABLE" },
        { 43, "PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE" },
        { 44, "PF_ARM_V83_JSCVT_INSTRUCTIONS_AVAILABLE" },
        { 45, "PF_ARM_V83_LRCPC_INSTRUCTIONS_AVAILABLE" },
        { 46, "PF_ARM_SVE_INSTRUCTIONS_AVAILABLE" },
        { 47, "PF_ARM_SVE2_INSTRUCTIONS_AVAILABLE" },
        { 58, "PF_ARM_SHA3_INSTRUCTIONS_AVAILABLE" },
        { 59, "PF_ARM_SHA512_INSTRUCTIONS_AVAILABLE" },
        { 60, "PF_ARM_V82_I8MM_INSTRUCTIONS_AVAILABLE" },
        { 61, "PF_ARM_V82_FP16_INSTRUCTIONS_AVAILABLE" },
        { 62, "PF_ARM_V86_BF16_INSTRUCTIONS_AVAILABLE" },
        { 63, "PF_ARM_V86_EBF16_INSTRUCTIONS_AVAILABLE" },
        { 64, "PF_ARM_SME_INSTRUCTIONS_AVAILABLE" },
        { 65, "PF_ARM_SME2_INSTRUCTIONS_AVAILABLE" },
        { 66, "PF_ARM_V84_RCPC2_OR_66" },
        { 67, "PF_ARM_FEAT_67" },
        { 68, "PF_ARM_FEAT_68" },
    };
    printf("\nWindows IsProcessorFeaturePresent:\n");
    for (size_t i = 0; i < sizeof(feats)/sizeof(feats[0]); i++) {
        BOOL v = IsProcessorFeaturePresent(feats[i].id);
        printf("  PF[%2lu] %-44s = %d\n", (unsigned long)feats[i].id, feats[i].name, v ? 1 : 0);
    }
    printf("  All set PF IDs (0..127):");
    for (DWORD i = 0; i < 128; i++) {
        if (IsProcessorFeaturePresent(i)) printf(" %lu", (unsigned long)i);
    }
    printf("\n");
}

static HANDLE open_drv(void) {
    HANDLE h = CreateFileA(APPLE_TSO_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                           0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "Failed to open %s (err=%lu)\n", APPLE_TSO_USER_PATH, GetLastError());
    }
    return h;
}

static void dump_refcount_state(HANDLE h) {
    APPLE_TSO_STATE_OUT st = {};
    DWORD bytes = 0;
    if (!DeviceIoControl(h, IOCTL_APPLE_TSO_GET_STATE, NULL, 0, &st, sizeof(st), &bytes, NULL)) {
        return;
    }
    printf("Refcount: effective=%u manual=%u handle=%u auto=%u (watcher=%u enabled=%u) "
           "acq=%u rel=%u on=%u off=%u ovf=%u flags=0x%x(hw=%u img=%u pwr=%u prism=%u)\n",
           st.EffectiveTso, st.ManualPin, st.HandleSessions, st.AutoSessions,
           st.AutoWatcherRegistered, st.AutoWatchEnabled,
           st.TotalAcquires, st.TotalReleases,
           st.TotalTransitionsOn, st.TotalTransitionsOff, st.AutoTableOverflow,
           st.Reserved,
           (st.Reserved & APPLE_TSO_STATE_FLAG_HW_VERIFIED) ? 1u : 0u,
           (st.Reserved & APPLE_TSO_STATE_FLAG_IMAGE_WATCHER) ? 1u : 0u,
           (st.Reserved & APPLE_TSO_STATE_FLAG_POWER_CALLBACK) ? 1u : 0u,
           (st.Reserved & APPLE_TSO_STATE_FLAG_PRISM_MANAGED) ? 1u : 0u);
}

static int do_query(HANDLE h, int verbose_isa) {
    APPLE_TSO_QUERY_OUT out;
    DWORD bytes = 0;
    if (!DeviceIoControl(h, IOCTL_APPLE_TSO_QUERY, NULL, 0, &out, sizeof(out), &bytes, NULL)) {
        fprintf(stderr, "IOCTL_APPLE_TSO_QUERY failed (err=%lu)\n", GetLastError());
        return 1;
    }
    printf("CPUs=%u TSO_ENABLED=%u/%u\n", out.CpuCount, out.TsoEnabledCount, out.CpuCount);
    dump_refcount_state(h);
    for (uint32_t i = 0; i < out.CpuCount; i++) {
        const APPLE_TSO_CPU_INFO *c = &out.Cpu[i];
        uint32_t part = (uint32_t)((c->MidrEl1 >> 4) & 0xFFF);
        int tso_on = (c->ActlrEl1 & APPLE_ACTLR_EL1_TSO_BIT) ? 1 : 0;
        int naa = (c->SctlrEl1 & (1ULL << 6)) ? 1 : 0;
        printf("  CPU%02u: part=0x%03x mpidr=0x%06llx aidr=0x%06llx(TSO=%u) actlr=0x%016llx(TSO=%d) sctlr.nAA=%d\n",
               c->CpuIndex, part, (unsigned long long)c->MpidrEl1,
               (unsigned long long)c->AidrEl1, c->TsoSupported,
               (unsigned long long)c->ActlrEl1, tso_on, naa);
    }
    if (verbose_isa && out.CpuCount > 0) {
        uint32_t seenParts[8];
        uint32_t seenCount = 0;
        for (uint32_t i = 0; i < out.CpuCount; i++) {
            uint32_t part = (uint32_t)((out.Cpu[i].MidrEl1 >> 4) & 0xFFF);
            int dup = 0;
            for (uint32_t j = 0; j < seenCount; j++) {
                if (seenParts[j] == part) {
                    dup = 1;
                    break;
                }
            }
            if (!dup && seenCount < 8) {
                seenParts[seenCount++] = part;
                printf("\nISA Registers (CPU%u, part=0x%03x):\n", i, part);
                decode_isa(&out.Cpu[i]);
            }
        }
        dump_pf_flags();
    }
    return 0;
}

static int do_set(HANDLE h, uint32_t enable, uint64_t mask) {
    APPLE_TSO_SET_IN in = { enable, 0, mask };
    APPLE_TSO_SET_OUT out;
    DWORD bytes = 0;
    if (!DeviceIoControl(h, IOCTL_APPLE_TSO_SET_TSO, &in, sizeof(in), &out, sizeof(out), &bytes, NULL)) {
        fprintf(stderr, "IOCTL_APPLE_TSO_SET_TSO failed (err=%lu)\n", GetLastError());
        return 1;
    }
    printf("SET TSO=%u (mask=0x%llx) -> TSO_ENABLED=%u/%u\n",
           enable, (unsigned long long)mask, out.TsoEnabledCount, out.CpuCount);
    for (uint32_t i = 0; i < out.CpuCount; i++) {
        printf("  CPU%02u: ACTLR 0x%016llx -> 0x%016llx (TSO=%d)\n",
               i, (unsigned long long)out.BeforeActlr[i], (unsigned long long)out.AfterActlr[i],
               (out.AfterActlr[i] & APPLE_ACTLR_EL1_TSO_BIT) ? 1 : 0);
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *cmd = (argc > 1) ? argv[1] : "query";
    if (strcmp(cmd, "pf") == 0) {
        dump_pf_flags();
        return 0;
    }
    HANDLE h = open_drv();
    if (h == INVALID_HANDLE_VALUE) return 2;

    int rc = 0;
    if (strcmp(cmd, "query") == 0) {
        rc = do_query(h, 1);
    } else if (strcmp(cmd, "status") == 0) {
        rc = do_query(h, 0);
    } else if (strcmp(cmd, "on") == 0) {
        uint64_t mask = (argc > 2) ? strtoull(argv[2], NULL, 16) : 0ULL;
        rc = do_set(h, 1, mask);
    } else if (strcmp(cmd, "off") == 0) {
        uint64_t mask = (argc > 2) ? strtoull(argv[2], NULL, 16) : 0ULL;
        rc = do_set(h, 0, mask);
    } else if (strcmp(cmd, "wfi-check") == 0) {
        DWORD secs = (argc > 2) ? (DWORD)atoi(argv[2]) : 3;
        rc = do_set(h, 1, 0ULL);
        if (rc == 0) {
            printf("Sleeping %lu s to let cores enter WFI/idle...\n", (unsigned long)secs);
            Sleep(secs * 1000);
            printf("After idle:\n");
            rc = do_query(h, 0);
        }
    } else if (strcmp(cmd, "auto") == 0 && argc > 2) {
        APPLE_TSO_CONFIG_IN cfg = { (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "1") == 0) ? 1u : 0u, 0u };
        APPLE_TSO_STATE_OUT st = {};
        DWORD bytes = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_TSO_SET_CONFIG, &cfg, sizeof(cfg), &st, sizeof(st), &bytes, NULL)) {
            fprintf(stderr, "IOCTL_APPLE_TSO_SET_CONFIG failed (err=%lu)\n", GetLastError());
            rc = 1;
        } else {
            printf("Auto-watch set to %u (watcher=%u effective=%u auto=%u)\n",
                   st.AutoWatchEnabled, st.AutoWatcherRegistered, st.EffectiveTso, st.AutoSessions);
        }
    } else {
        fprintf(stderr, "Usage: %s [query|status|on [hexmask]|off [hexmask]|auto <on|off>|wfi-check [secs]|pf]\n", argv[0]);
        rc = 1;
    }
    CloseHandle(h);
    return rc;
}
