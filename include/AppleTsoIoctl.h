/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

#define APPLE_TSO_DEVICE_NAME   L"\\Device\\AppleTso"
#define APPLE_TSO_SYMLINK_NAME  L"\\DosDevices\\AppleTso"
#define APPLE_TSO_USER_PATH     "\\\\.\\AppleTso"
#define APPLE_TSO_USER_PATH_W   L"\\\\.\\AppleTso"

#define APPLE_TSO_MAX_CPUS      64
#define APPLE_TSO_MAX_AUTO_PIDS 512

/* Default Prism BarriersOverride mask: preserves StackDerivedRegisters (bit 31),
 * LoadThenStoreWithOneBarrier (bit 28), StackDerivedFunctionEpilogs (bit 16),
 * and explicit x86 MFENCE/SFENCE/LFENCE barriers (bit 0), while eliding all
 * software load/store memory-ordering barriers safely under hardware TSO. */
#define APPLE_TSO_PRISM_BARRIERS_OVERRIDE_DEFAULT 0x90010001u

/* Telemetry flags reported in APPLE_TSO_STATE_OUT.Reserved */
#define APPLE_TSO_STATE_FLAG_PRISM_MANAGED  (1u << 0)
#define APPLE_TSO_STATE_FLAG_IMAGE_WATCHER  (1u << 1)
#define APPLE_TSO_STATE_FLAG_POWER_CALLBACK (1u << 2)
#define APPLE_TSO_STATE_FLAG_HW_VERIFIED    (1u << 3)

/* Apple Silicon AIDR_EL1 / ACTLR_EL1 hardware TSO feature & control bits */
#define APPLE_AIDR_EL1_TSO_BIT  (1ULL << 9)
#define APPLE_ACTLR_EL1_TSO_BIT (1ULL << 1)

/* Official Windows 11 Prism barrier-free single-core compatibility layer token */
#define APPLE_TSO_PRISM_LAYER_W L"ARM64SINGLECORESPECIFIC"

#define FILE_DEVICE_APPLE_TSO   0x00008350u

#define IOCTL_APPLE_TSO_QUERY \
    CTL_CODE(FILE_DEVICE_APPLE_TSO, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_APPLE_TSO_SET_TSO \
    CTL_CODE(FILE_DEVICE_APPLE_TSO, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* Refcounted per-handle session API (usable with GENERIC_READ by unelevated tso-run.exe) */
#define IOCTL_APPLE_TSO_SESSION_ACQUIRE \
    CTL_CODE(FILE_DEVICE_APPLE_TSO, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_TSO_SESSION_RELEASE \
    CTL_CODE(FILE_DEVICE_APPLE_TSO, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_TSO_GET_STATE \
    CTL_CODE(FILE_DEVICE_APPLE_TSO, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS)

/* Admin-only runtime configuration (toggle automatic AppCompatFlags process watcher) */
#define IOCTL_APPLE_TSO_SET_CONFIG \
    CTL_CODE(FILE_DEVICE_APPLE_TSO, 0x805, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef struct _APPLE_TSO_CPU_INFO {
    uint32_t CpuIndex;
    uint32_t TsoSupported;
    uint64_t MidrEl1;
    uint64_t MpidrEl1;
    uint64_t AidrEl1;
    uint64_t ActlrEl1;
    uint64_t SctlrEl1;
    uint64_t IdAa64Pfr0;
    uint64_t IdAa64Pfr1;
    uint64_t IdAa64Isar0;
    uint64_t IdAa64Isar1;
    uint64_t IdAa64Isar2;
    uint64_t IdAa64Mmfr0;
    uint64_t IdAa64Mmfr1;
    uint64_t IdAa64Mmfr2;
    uint64_t IdAa64Mmfr3;
} APPLE_TSO_CPU_INFO;

typedef struct _APPLE_TSO_QUERY_OUT {
    uint32_t CpuCount;
    uint32_t TsoEnabledCount;
    APPLE_TSO_CPU_INFO Cpu[APPLE_TSO_MAX_CPUS];
} APPLE_TSO_QUERY_OUT;

typedef struct _APPLE_TSO_SET_IN {
    uint32_t Enable;
    uint32_t Flags;
    uint64_t CpuMask; /* 0 = all active CPUs */
} APPLE_TSO_SET_IN;

typedef struct _APPLE_TSO_SET_OUT {
    uint32_t CpuCount;
    uint32_t TsoEnabledCount;
    uint64_t BeforeActlr[APPLE_TSO_MAX_CPUS];
    uint64_t AfterActlr[APPLE_TSO_MAX_CPUS];
} APPLE_TSO_SET_OUT;

typedef struct _APPLE_TSO_STATE_OUT {
    uint32_t ManualPin;
    uint32_t HandleSessions;
    uint32_t AutoSessions;
    uint32_t EffectiveTso;
    uint32_t AutoWatchEnabled;
    uint32_t AutoWatcherRegistered;
    uint32_t TotalAcquires;
    uint32_t TotalReleases;
    uint32_t TotalTransitionsOn;
    uint32_t TotalTransitionsOff;
    uint32_t AutoTableOverflow;
    uint32_t Reserved;
} APPLE_TSO_STATE_OUT;

typedef struct _APPLE_TSO_CONFIG_IN {
    uint32_t AutoWatchEnabled;
    uint32_t Reserved;
} APPLE_TSO_CONFIG_IN;
