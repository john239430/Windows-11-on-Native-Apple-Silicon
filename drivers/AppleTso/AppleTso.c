/* SPDX-License-Identifier: MIT */
/*
 * AppleTso.sys - Apple Silicon hardware TSO control, ISA audit, and
 * automatic refcounted hardware TSO + Prism barrier-free orchestration.
 *
 * Works uniformly across all Apple Silicon SoCs implementing AIDR_EL1[9]
 * and ACTLR_EL1[1] (M1 through M5).
 *
 * Exposes \\.\AppleTso with:
 *   IOCTL_APPLE_TSO_QUERY           - Snapshot per-CPU MIDR/MPIDR/AIDR/ACTLR/SCTLR/ID_AA64*.
 *   IOCTL_APPLE_TSO_SET_TSO         - Manual TSO override (tso-ctl on / off).
 *   IOCTL_APPLE_TSO_SESSION_ACQUIRE - Acquire a handle-bound TSO session (auto-released on close/crash).
 *   IOCTL_APPLE_TSO_SESSION_RELEASE - Explicitly release a handle-bound TSO session.
 *   IOCTL_APPLE_TSO_GET_STATE       - Query refcount & auto-watcher telemetry.
 *   IOCTL_APPLE_TSO_SET_CONFIG      - Enable/disable automatic emulated process watcher.
 */

#include <ntifs.h>
#include <wdmsec.h>
#include <intrin.h>

#include "AppleTsoIoctl.h"
#include "AppleTsoState.h"

#define APPLE_TSO_POOL_TAG                'osTA'

#define APPLE_TSO_SYSREG_MIDR_EL1         ARM64_SYSREG(3, 0, 0, 0, 0)
#define APPLE_TSO_SYSREG_MPIDR_EL1        ARM64_SYSREG(3, 0, 0, 0, 5)
#define APPLE_TSO_SYSREG_AIDR_EL1         ARM64_SYSREG(3, 1, 0, 0, 7)
#define APPLE_TSO_SYSREG_SCTLR_EL1        ARM64_SYSREG(3, 0, 1, 0, 0)
#define APPLE_TSO_SYSREG_ACTLR_EL1        ARM64_SYSREG(3, 0, 1, 0, 1)
#define APPLE_TSO_SYSREG_ID_AA64PFR0_EL1  ARM64_SYSREG(3, 0, 0, 4, 0)
#define APPLE_TSO_SYSREG_ID_AA64PFR1_EL1  ARM64_SYSREG(3, 0, 0, 4, 1)
#define APPLE_TSO_SYSREG_ID_AA64ISAR0_EL1 ARM64_SYSREG(3, 0, 0, 6, 0)
#define APPLE_TSO_SYSREG_ID_AA64ISAR1_EL1 ARM64_SYSREG(3, 0, 0, 6, 1)
#define APPLE_TSO_SYSREG_ID_AA64ISAR2_EL1 ARM64_SYSREG(3, 0, 0, 6, 2)
#define APPLE_TSO_SYSREG_ID_AA64MMFR0_EL1 ARM64_SYSREG(3, 0, 0, 7, 0)
#define APPLE_TSO_SYSREG_ID_AA64MMFR1_EL1 ARM64_SYSREG(3, 0, 0, 7, 1)
#define APPLE_TSO_SYSREG_ID_AA64MMFR2_EL1 ARM64_SYSREG(3, 0, 0, 7, 2)
#define APPLE_TSO_SYSREG_ID_AA64MMFR3_EL1 ARM64_SYSREG(3, 0, 0, 7, 3)

#define APPLE_TSO_HKLM_LAYERS_PATH \
    L"\\Registry\\Machine\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers"
#define APPLE_TSO_HKU_PREFIX \
    L"\\Registry\\User\\"
#define APPLE_TSO_HKCU_LAYERS_SUFFIX \
    L"\\Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers"

#define APPLE_TSO_WOW64_ROOT_PATH \
    L"\\Registry\\Machine\\SOFTWARE\\Microsoft\\Wow64"
#define APPLE_TSO_WOW64_AMD64_PATH \
    L"\\Registry\\Machine\\SOFTWARE\\Microsoft\\Wow64\\amd64"
#define APPLE_TSO_PRISM_X64_KEY_PATH \
    L"\\Registry\\Machine\\SOFTWARE\\Microsoft\\Wow64\\amd64\\xtajit64"
#define APPLE_TSO_WOW64_X86_PATH \
    L"\\Registry\\Machine\\SOFTWARE\\Microsoft\\Wow64\\x86"
#define APPLE_TSO_PRISM_X86_KEY_PATH \
    L"\\Registry\\Machine\\SOFTWARE\\Microsoft\\Wow64\\x86\\xtajit"

#define APPLE_TSO_SYS_PROCESS_INFO_CLASS  5u

/* Undocumented ntoskrnl exports present on Windows 11 ARM64 (verified in WDK 26100 ntoskrnl.lib). */
NTKERNELAPI
USHORT
NTAPI
PsGetProcessMachine(
    _In_ PEPROCESS Process);

NTKERNELAPI
PVOID
NTAPI
PsGetProcessWow64Process(
    _In_ PEPROCESS Process);

NTSYSAPI
NTSTATUS
NTAPI
ZwQuerySystemInformation(
    _In_ ULONG SystemInformationClass,
    _Out_writes_bytes_opt_(SystemInformationLength) PVOID SystemInformation,
    _In_ ULONG SystemInformationLength,
    _Out_opt_ PULONG ReturnLength);

/* Minimal prefix of SYSTEM_PROCESS_INFORMATION matching winternl.h on 64-bit Windows. */
typedef struct _APPLE_TSO_SYS_PROC_INFO {
    ULONG          NextEntryOffset;
    ULONG          NumberOfThreads;
    UCHAR          Reserved1[48];
    UNICODE_STRING ImageName;
    KPRIORITY      BasePriority;
    ULONG          ReservedPad;
    HANDLE         UniqueProcessId;
} APPLE_TSO_SYS_PROC_INFO;

C_ASSERT(FIELD_OFFSET(APPLE_TSO_SYS_PROC_INFO, UniqueProcessId) == 0x50);

static PDEVICE_OBJECT   g_DeviceObject = NULL;
static FAST_MUTEX       g_StateLock;
static KMUTEX           g_ConfigMutex; /* PASSIVE_LEVEL serialization for registry & process scans */
static APPLE_TSO_STATE  g_State;
static PCALLBACK_OBJECT g_PowerCallbackObj = NULL;
static PVOID            g_PowerCallbackReg = NULL;
static BOOLEAN          g_ShutdownRegistered = FALSE;
static BOOLEAN          g_ImageWatcherRegistered = FALSE;
static BOOLEAN          g_HwTsoVerified = FALSE;
static BOOLEAN          g_PrismDesired = FALSE;
static BOOLEAN          g_PrismBarriersActive = FALSE;
static BOOLEAN          g_BarrierFreeProcessesActive = FALSE;
static uint32_t         g_ManagePrismBarriers = 1u;
static uint32_t         g_PrismBarriersOverride = APPLE_TSO_PRISM_BARRIERS_OVERRIDE_DEFAULT;
static uint32_t         g_InitialAutoWatch = 1u;

/* Atomically broadcast ACTLR_EL1[EN_TSO] across all active CPUs at IPI_LEVEL. */
static ULONG_PTR
AppleTsoIpiSetAll(_In_ ULONG_PTR Context)
{
    BOOLEAN enable = (Context != 0);
    uint64_t before = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ACTLR_EL1);
    uint64_t target = enable
        ? (before | APPLE_ACTLR_EL1_TSO_BIT)
        : (before & ~APPLE_ACTLR_EL1_TSO_BIT);

    if (target != before) {
        __dsb(_ARM64_BARRIER_ISH);
        _WriteStatusReg(APPLE_TSO_SYSREG_ACTLR_EL1, (__int64)target);
        __isb(_ARM64_BARRIER_SY);
    }
    return 0;
}

static void
AppleTsoApplyTransition(_In_ APPLE_TSO_TRANSITION Transition)
{
    if (Transition == APPLE_TSO_TRANSITION_ENABLE) {
        KeIpiGenericCall(AppleTsoIpiSetAll, (ULONG_PTR)1);
    } else if (Transition == APPLE_TSO_TRANSITION_DISABLE) {
        KeIpiGenericCall(AppleTsoIpiSetAll, (ULONG_PTR)0);
    }
}

static void
AppleTsoSnapshotState(_Out_ APPLE_TSO_STATE_OUT *Out)
{
    uint32_t flags = 0;
    if (g_PrismBarriersActive) {
        flags |= APPLE_TSO_STATE_FLAG_PRISM_MANAGED;
    }
    if (g_ImageWatcherRegistered) {
        flags |= APPLE_TSO_STATE_FLAG_IMAGE_WATCHER;
    }
    if (g_PowerCallbackReg != NULL) {
        flags |= APPLE_TSO_STATE_FLAG_POWER_CALLBACK;
    }
    if (g_HwTsoVerified) {
        flags |= APPLE_TSO_STATE_FLAG_HW_VERIFIED;
    }

    Out->ManualPin             = g_State.ManualPin;
    Out->HandleSessions        = g_State.HandleSessions;
    Out->AutoSessions          = g_State.AutoSessions;
    Out->EffectiveTso          = g_State.EffectiveTso;
    Out->AutoWatchEnabled      = g_State.AutoWatchEnabled;
    Out->AutoWatcherRegistered = g_State.AutoWatcherRegistered;
    Out->TotalAcquires         = g_State.TotalAcquires;
    Out->TotalReleases         = g_State.TotalReleases;
    Out->TotalTransitionsOn    = g_State.TotalTransitionsOn;
    Out->TotalTransitionsOff   = g_State.TotalTransitionsOff;
    Out->AutoTableOverflow     = g_State.AutoTableOverflow;
    Out->Reserved              = flags;
}

/*
 * Verify hardware TSO capability (AIDR_EL1[9] on every active CPU + writable
 * ACTLR_EL1[1] on CPU 0) and report how many CPUs already have EnTSO enabled.
 * Never clears ACTLR_EL1[1] if it is already set (e.g. during a live driver reload).
 */
static BOOLEAN
AppleTsoProbeHardware(_Out_ ULONG *OutCpuCount, _Out_ ULONG *OutEnabledCount)
{
    ULONG count = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    ULONG enabledCount = 0;
    BOOLEAN allSupport = (count > 0);
    BOOLEAN writable = FALSE;

    for (ULONG i = 0; i < count; i++) {
        PROCESSOR_NUMBER procNum;
        GROUP_AFFINITY aff, prevAff;
        NTSTATUS st = KeGetProcessorNumberFromIndex(i, &procNum);
        if (!NT_SUCCESS(st)) {
            allSupport = FALSE;
            continue;
        }
        RtlZeroMemory(&aff, sizeof(aff));
        aff.Group = procNum.Group;
        aff.Mask = (KAFFINITY)1ULL << procNum.Number;
        KeSetSystemGroupAffinityThread(&aff, &prevAff);

        uint64_t aidr = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_AIDR_EL1);
        uint64_t actlr = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ACTLR_EL1);
        if ((aidr & APPLE_AIDR_EL1_TSO_BIT) == 0) {
            allSupport = FALSE;
        }
        if ((actlr & APPLE_ACTLR_EL1_TSO_BIT) != 0) {
            enabledCount++;
        }

        if (i == 0 && (aidr & APPLE_AIDR_EL1_TSO_BIT) != 0) {
            if ((actlr & APPLE_ACTLR_EL1_TSO_BIT) != 0) {
                writable = TRUE;
            } else {
                uint64_t setVal = actlr | APPLE_ACTLR_EL1_TSO_BIT;
                __dsb(_ARM64_BARRIER_ISH);
                _WriteStatusReg(APPLE_TSO_SYSREG_ACTLR_EL1, (__int64)setVal);
                __isb(_ARM64_BARRIER_SY);
                uint64_t after = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ACTLR_EL1);
                writable = ((after & APPLE_ACTLR_EL1_TSO_BIT) != 0) ? TRUE : FALSE;
                __dsb(_ARM64_BARRIER_ISH);
                _WriteStatusReg(APPLE_TSO_SYSREG_ACTLR_EL1, (__int64)actlr);
                __isb(_ARM64_BARRIER_SY);
            }
        }

        KeRevertToUserGroupAffinityThread(&prevAff);
    }

    *OutCpuCount = count;
    *OutEnabledCount = enabledCount;
    return (allSupport && writable) ? TRUE : FALSE;
}

static BOOLEAN
AppleTsoReadRegDword(_In_ HANDLE KeyHandle, _In_ PCWSTR ValueName, _Out_ uint32_t *OutValue)
{
    UNICODE_STRING valName;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
    ULONG resultLen = 0;

    RtlInitUnicodeString(&valName, ValueName);
    NTSTATUS st = ZwQueryValueKey(KeyHandle, &valName, KeyValuePartialInformation,
                                  info, sizeof(buf), &resultLen);
    if (NT_SUCCESS(st) && info->Type == REG_DWORD && info->DataLength == sizeof(ULONG)) {
        ULONG val = 0;
        RtlCopyMemory(&val, info->Data, sizeof(val));
        *OutValue = (uint32_t)val;
        return TRUE;
    }
    return FALSE;
}

/* Read optional service overrides from HKLM\...\Services\AppleTso\Parameters. */
static void
AppleTsoReadServiceParams(_In_opt_ PCUNICODE_STRING RegistryPath)
{
    DECLARE_CONST_UNICODE_STRING(paramsSuffix, L"\\Parameters");
    if (RegistryPath == NULL || RegistryPath->Buffer == NULL || RegistryPath->Length == 0) {
        return;
    }

    ULONG totalBytes32 = (ULONG)RegistryPath->Length + (ULONG)paramsSuffix.Length + sizeof(WCHAR);
    if (totalBytes32 > 4096) {
        return;
    }

    PWCHAR buf = (PWCHAR)ExAllocatePool2(POOL_FLAG_PAGED, totalBytes32, APPLE_TSO_POOL_TAG);
    if (buf == NULL) {
        return;
    }

    UNICODE_STRING paramsPath;
    paramsPath.Buffer = buf;
    paramsPath.Length = 0;
    paramsPath.MaximumLength = (USHORT)totalBytes32;

    if (NT_SUCCESS(RtlAppendUnicodeStringToString(&paramsPath, RegistryPath)) &&
        NT_SUCCESS(RtlAppendUnicodeStringToString(&paramsPath, &paramsSuffix))) {
        OBJECT_ATTRIBUTES oa;
        HANDLE hKey = NULL;
        InitializeObjectAttributes(&oa, &paramsPath,
                                   OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        if (NT_SUCCESS(ZwOpenKey(&hKey, KEY_QUERY_VALUE, &oa))) {
            uint32_t val = 0;
            if (AppleTsoReadRegDword(hKey, L"ManagePrismBarriers", &val)) {
                g_ManagePrismBarriers = val ? 1u : 0u;
            }
            if (AppleTsoReadRegDword(hKey, L"PrismBarriersOverride", &val)) {
                g_PrismBarriersOverride = val;
            }
            if (AppleTsoReadRegDword(hKey, L"AutoWatchEnabled", &val)) {
                g_InitialAutoWatch = val ? 1u : 0u;
            }
            ZwClose(hKey);
        }
    }

    ExFreePoolWithTag(buf, APPLE_TSO_POOL_TAG);
}

static NTSTATUS
AppleTsoEnsureKey(_In_ PCWSTR KeyPath, _In_ ACCESS_MASK Access, _Out_ PHANDLE OutHandle)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;

    *OutHandle = NULL;
    RtlInitUnicodeString(&path, KeyPath);
    InitializeObjectAttributes(&oa, &path,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    return ZwCreateKey(OutHandle, Access, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
}

static NTSTATUS
AppleTsoSetPrismKeyDword(_In_ PCWSTR ParentPath, _In_ PCWSTR TargetPath, _In_ uint32_t Value)
{
    HANDLE hParent = NULL;
    NTSTATUS st = AppleTsoEnsureKey(ParentPath, KEY_CREATE_SUB_KEY, &hParent);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    ZwClose(hParent);

    HANDLE hTarget = NULL;
    st = AppleTsoEnsureKey(TargetPath, KEY_SET_VALUE, &hTarget);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    UNICODE_STRING valName;
    ULONG dwordVal = (ULONG)Value;
    RtlInitUnicodeString(&valName, L"BarriersOverride");
    st = ZwSetValueKey(hTarget, &valName, 0, REG_DWORD, &dwordVal, sizeof(dwordVal));
    ZwClose(hTarget);
    return st;
}

static void
AppleTsoDeletePrismKeyDword(_In_ PCWSTR TargetPath)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;

    RtlInitUnicodeString(&path, TargetPath);
    InitializeObjectAttributes(&oa, &path,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwOpenKey(&hKey, KEY_SET_VALUE, &oa))) {
        UNICODE_STRING valName;
        RtlInitUnicodeString(&valName, L"BarriersOverride");
        (void)ZwDeleteValueKey(hKey, &valName);
        ZwClose(hKey);
    }
}

/*
 * Enable or fail-closed disable Prism's BarriersOverride registry value for both
 * x64 (xtajit64) and x86 (xtajit) engines. Must be called at PASSIVE_LEVEL with
 * g_ConfigMutex held (or during single-threaded DriverEntry/Unload).
 */
static BOOLEAN
AppleTsoUpdatePrismRegistry(_In_ BOOLEAN Enable)
{
    if (!Enable) {
        AppleTsoDeletePrismKeyDword(APPLE_TSO_PRISM_X64_KEY_PATH);
        AppleTsoDeletePrismKeyDword(APPLE_TSO_PRISM_X86_KEY_PATH);
        g_PrismBarriersActive = FALSE;
        return TRUE;
    }

    HANDLE hRoot = NULL;
    NTSTATUS st = AppleTsoEnsureKey(APPLE_TSO_WOW64_ROOT_PATH, KEY_CREATE_SUB_KEY, &hRoot);
    if (!NT_SUCCESS(st)) {
        g_PrismBarriersActive = FALSE;
        return FALSE;
    }
    ZwClose(hRoot);

    NTSTATUS st64 = AppleTsoSetPrismKeyDword(
        APPLE_TSO_WOW64_AMD64_PATH,
        APPLE_TSO_PRISM_X64_KEY_PATH,
        g_PrismBarriersOverride);
    NTSTATUS st32 = AppleTsoSetPrismKeyDword(
        APPLE_TSO_WOW64_X86_PATH,
        APPLE_TSO_PRISM_X86_KEY_PATH,
        g_PrismBarriersOverride);

    if (NT_SUCCESS(st64) && NT_SUCCESS(st32)) {
        g_PrismBarriersActive = TRUE;
        ExAcquireFastMutex(&g_StateLock);
        g_BarrierFreeProcessesActive = TRUE;
        ExReleaseFastMutex(&g_StateLock);
        return TRUE;
    }

    /* Fail closed if either engine could not be configured consistently. */
    AppleTsoDeletePrismKeyDword(APPLE_TSO_PRISM_X64_KEY_PATH);
    AppleTsoDeletePrismKeyDword(APPLE_TSO_PRISM_X86_KEY_PATH);
    g_PrismBarriersActive = FALSE;
    return FALSE;
}

/*
 * SERVICE_SYSTEM_START drivers run in Phase 1 before smss.exe mounts
 * HKLM\SOFTWARE. If Prism management was approved at DriverEntry but the
 * initial registry write failed before SOFTWARE mounted, retry once user-mode
 * process creation begins (e.g. csrss/wininit, before any x86/x64 app runs).
 */
static void
AppleTsoTrySyncPendingPrism(void)
{
    if (!g_PrismDesired || g_PrismBarriersActive || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    KeWaitForSingleObject(&g_ConfigMutex, Executive, KernelMode, FALSE, NULL);
    if (g_PrismDesired && !g_PrismBarriersActive) {
        (void)AppleTsoUpdatePrismRegistry(TRUE);
    }
    KeReleaseMutex(&g_ConfigMutex, FALSE);
}

/*
 * Enumerate currently running processes at PASSIVE_LEVEL and register every
 * live x86/x64 process with g_State. Must be called AFTER process/image
 * callbacks are registered. Uses a post-add exit check so a process exiting
 * concurrently with the scan cannot leak a stale slot in AutoPids[].
 */
static BOOLEAN
AppleTsoScanExistingProcesses(void)
{
    ULONG bufSize = 128u * 1024u;
    PVOID buf = NULL;
    NTSTATUS st = STATUS_INSUFFICIENT_RESOURCES;

    for (ULONG attempt = 0; attempt < 6; attempt++) {
        buf = ExAllocatePool2(POOL_FLAG_PAGED, bufSize, APPLE_TSO_POOL_TAG);
        if (buf == NULL) {
            return FALSE;
        }
        ULONG retLen = 0;
        st = ZwQuerySystemInformation(APPLE_TSO_SYS_PROCESS_INFO_CLASS, buf, bufSize, &retLen);
        if (NT_SUCCESS(st)) {
            break;
        }
        ExFreePoolWithTag(buf, APPLE_TSO_POOL_TAG);
        buf = NULL;
        if (st != STATUS_INFO_LENGTH_MISMATCH) {
            return FALSE;
        }
        ULONG nextSize = (retLen > bufSize) ? (retLen + 32768u) : (bufSize * 2u);
        if (nextSize <= bufSize || nextSize > (16u * 1024u * 1024u)) {
            return FALSE;
        }
        bufSize = nextSize;
    }

    if (!NT_SUCCESS(st) || buf == NULL) {
        return FALSE;
    }

    ULONG offset = 0;
    for (;;) {
        if (offset > bufSize || (bufSize - offset) < sizeof(APPLE_TSO_SYS_PROC_INFO)) {
            break;
        }
        const APPLE_TSO_SYS_PROC_INFO *entry =
            (const APPLE_TSO_SYS_PROC_INFO *)((const UCHAR *)buf + offset);
        HANDLE hPid = entry->UniqueProcessId;
        ULONG_PTR pid = (ULONG_PTR)hPid;

        if (pid > 4) {
            PEPROCESS proc = NULL;
            if (NT_SUCCESS(PsLookupProcessByProcessId(hPid, &proc)) && proc != NULL) {
                USHORT machine = PsGetProcessMachine(proc);
                BOOLEAN emulated = (apple_tso_is_emulated_machine(machine) != 0) ||
                                   (PsGetProcessWow64Process(proc) != NULL);
                if (emulated) {
                    ExAcquireFastMutex(&g_StateLock);
                    if (g_State.AutoWatchEnabled) {
                        APPLE_TSO_TRANSITION tr = apple_tso_state_auto_add(&g_State, (uint64_t)pid);
                        if (tr != APPLE_TSO_TRANSITION_NONE) {
                            AppleTsoApplyTransition(tr);
                        }
                    }
                    ExReleaseFastMutex(&g_StateLock);

                    /* Race-free check: if process exited before auto_add, drop slot now. */
                    NTSTATUS exitSt = PsGetProcessExitStatus(proc);
                    PEPROCESS probe = NULL;
                    NTSTATUS lookSt = PsLookupProcessByProcessId(hPid, &probe);
                    if (NT_SUCCESS(lookSt) && probe != NULL) {
                        ObDereferenceObject(probe);
                    }
                    if (!NT_SUCCESS(lookSt) || exitSt != STATUS_PENDING) {
                        ExAcquireFastMutex(&g_StateLock);
                        APPLE_TSO_TRANSITION tr = apple_tso_state_auto_remove(&g_State, (uint64_t)pid);
                        if (tr != APPLE_TSO_TRANSITION_NONE) {
                            AppleTsoApplyTransition(tr);
                        }
                        ExReleaseFastMutex(&g_StateLock);
                    }
                }
                ObDereferenceObject(proc);
            }
        }

        if (entry->NextEntryOffset == 0 || entry->NextEntryOffset > (bufSize - offset)) {
            break;
        }
        offset += entry->NextEntryOffset;
    }

    ExFreePoolWithTag(buf, APPLE_TSO_POOL_TAG);
    return TRUE;
}

/* Query a single AppCompatFlags\Layers key for an executable DOS path. */
static BOOLEAN
AppleTsoRegistryKeyHasLayer(_In_ PCUNICODE_STRING KeyPath, _In_ PCUNICODE_STRING ValueName)
{
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    NTSTATUS st;
    BOOLEAN found = FALSE;

    InitializeObjectAttributes(&oa, (PUNICODE_STRING)KeyPath,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwOpenKey(&hKey, KEY_QUERY_VALUE, &oa);
    if (!NT_SUCCESS(st)) {
        return FALSE;
    }

    UCHAR stackBuf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 512];
    ULONG resultLen = 0;
    PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)stackBuf;
    PVOID heapBuf = NULL;

    st = ZwQueryValueKey(hKey, (PUNICODE_STRING)ValueName, KeyValuePartialInformation,
                         info, sizeof(stackBuf), &resultLen);
    if (st == STATUS_BUFFER_OVERFLOW || st == STATUS_BUFFER_TOO_SMALL) {
        if (resultLen > 0 && resultLen <= 16384) {
            heapBuf = ExAllocatePool2(POOL_FLAG_PAGED, resultLen, APPLE_TSO_POOL_TAG);
            if (heapBuf != NULL) {
                info = (PKEY_VALUE_PARTIAL_INFORMATION)heapBuf;
                st = ZwQueryValueKey(hKey, (PUNICODE_STRING)ValueName, KeyValuePartialInformation,
                                     info, resultLen, &resultLen);
            }
        }
    }

    if (NT_SUCCESS(st) &&
        (info->Type == REG_SZ || info->Type == REG_EXPAND_SZ) &&
        info->DataLength >= sizeof(uint16_t)) {
        found = apple_tso_layers_has_token_u16(
            (const uint16_t *)info->Data,
            (size_t)(info->DataLength / sizeof(uint16_t)),
            "ARM64SINGLECORESPECIFIC") ? TRUE : FALSE;
    }

    if (heapBuf != NULL) {
        ExFreePoolWithTag(heapBuf, APPLE_TSO_POOL_TAG);
    }
    ZwClose(hKey);
    return found;
}

/* Check both HKLM and the creating user's HKU\<SID> AppCompatFlags\Layers for the DOS path. */
static BOOLEAN
AppleTsoImageHasBarrierFreeLayer(_In_ PCUNICODE_STRING DosPath)
{
    UNICODE_STRING hklmPath;
    RtlInitUnicodeString(&hklmPath, APPLE_TSO_HKLM_LAYERS_PATH);
    if (AppleTsoRegistryKeyHasLayer(&hklmPath, DosPath)) {
        return TRUE;
    }

    SECURITY_SUBJECT_CONTEXT subjCtx;
    SeCaptureSubjectContext(&subjCtx);
    PACCESS_TOKEN token = SeQuerySubjectContextToken(&subjCtx);
    if (token == NULL) {
        SeReleaseSubjectContext(&subjCtx);
        return FALSE;
    }

    PTOKEN_USER tokenUser = NULL;
    NTSTATUS st = SeQueryInformationToken(token, TokenUser, (PVOID *)&tokenUser);
    SeReleaseSubjectContext(&subjCtx);
    if (!NT_SUCCESS(st) || tokenUser == NULL) {
        return FALSE;
    }

    UNICODE_STRING sidStr = { 0 };
    st = RtlConvertSidToUnicodeString(&sidStr, tokenUser->User.Sid, TRUE);
    ExFreePool(tokenUser);
    if (!NT_SUCCESS(st) || sidStr.Length == 0) {
        return FALSE;
    }

    UNICODE_STRING prefix, suffix;
    RtlInitUnicodeString(&prefix, APPLE_TSO_HKU_PREFIX);
    RtlInitUnicodeString(&suffix, APPLE_TSO_HKCU_LAYERS_SUFFIX);

    BOOLEAN found = FALSE;
    ULONG totalBytes32 = (ULONG)prefix.Length + (ULONG)sidStr.Length +
                         (ULONG)suffix.Length + (ULONG)sizeof(WCHAR);
    if (totalBytes32 <= 4096) {
        USHORT totalBytes = (USHORT)totalBytes32;
        PWCHAR fullBuf = (PWCHAR)ExAllocatePool2(POOL_FLAG_PAGED, totalBytes, APPLE_TSO_POOL_TAG);
        if (fullBuf != NULL) {
            UNICODE_STRING hkuPath;
            hkuPath.Buffer = fullBuf;
            hkuPath.Length = 0;
            hkuPath.MaximumLength = totalBytes;
            if (NT_SUCCESS(RtlAppendUnicodeStringToString(&hkuPath, &prefix)) &&
                NT_SUCCESS(RtlAppendUnicodeStringToString(&hkuPath, &sidStr)) &&
                NT_SUCCESS(RtlAppendUnicodeStringToString(&hkuPath, &suffix))) {
                found = AppleTsoRegistryKeyHasLayer(&hkuPath, DosPath);
            }
            ExFreePoolWithTag(fullBuf, APPLE_TSO_POOL_TAG);
        }
    }

    RtlFreeUnicodeString(&sidStr);
    return found;
}

static VOID
AppleTsoProcessNotifyEx(
    _Inout_ PEPROCESS Process,
    _In_ HANDLE ProcessId,
    _Inout_opt_ PPS_CREATE_NOTIFY_INFO CreateInfo)
{
    uint64_t pid = (uint64_t)(ULONG_PTR)ProcessId;
    if (pid <= 4) {
        return;
    }

    if (CreateInfo == NULL) {
        BOOLEAN needOverflowRescan = FALSE;
        uint32_t prevOverflow = 0;

        ExAcquireFastMutex(&g_StateLock);
        APPLE_TSO_TRANSITION tr = apple_tso_state_auto_remove(&g_State, pid);
        if (tr != APPLE_TSO_TRANSITION_NONE) {
            AppleTsoApplyTransition(tr);
        }
        if (g_State.AutoSessions == 0 && g_State.AutoTableOverflow == 0 &&
            !g_PrismBarriersActive) {
            g_BarrierFreeProcessesActive = FALSE;
        }
        if (g_State.AutoWatchEnabled &&
            g_State.AutoSessions == 0 &&
            g_State.AutoTableOverflow > 0) {
            needOverflowRescan = TRUE;
            prevOverflow = g_State.AutoTableOverflow;
        }
        ExReleaseFastMutex(&g_StateLock);

        if (needOverflowRescan && KeGetCurrentIrql() == PASSIVE_LEVEL) {
            KeWaitForSingleObject(&g_ConfigMutex, Executive, KernelMode, FALSE, NULL);
            if (AppleTsoScanExistingProcesses()) {
                ExAcquireFastMutex(&g_StateLock);
                if (g_State.AutoTableOverflow == prevOverflow) {
                    g_State.AutoTableOverflow = 0;
                    APPLE_TSO_TRANSITION rtr = apple_tso_state_recompute(&g_State);
                    if (rtr != APPLE_TSO_TRANSITION_NONE) {
                        AppleTsoApplyTransition(rtr);
                    }
                }
                ExReleaseFastMutex(&g_StateLock);
            }
            KeReleaseMutex(&g_ConfigMutex, FALSE);
        }
        return;
    }

    if (!g_State.AutoWatchEnabled) {
        return;
    }

    /* Complete deferred Prism registry setup once HKLM\SOFTWARE is mounted. */
    AppleTsoTrySyncPendingPrism();

    BOOLEAN shouldTrack = FALSE;
    USHORT machine = PsGetProcessMachine(Process);
    if (apple_tso_is_emulated_machine(machine) || PsGetProcessWow64Process(Process) != NULL) {
        shouldTrack = TRUE;
    } else if (CreateInfo->FileObject != NULL) {
        POBJECT_NAME_INFORMATION dosName = NULL;
        NTSTATUS st = IoQueryFileDosDeviceName(CreateInfo->FileObject, &dosName);
        if (NT_SUCCESS(st) && dosName != NULL) {
            if (dosName->Name.Length > 0 && dosName->Name.Buffer != NULL) {
                shouldTrack = AppleTsoImageHasBarrierFreeLayer(&dosName->Name);
            }
            ExFreePool(dosName);
        }
    }

    if (!shouldTrack) {
        return;
    }

    ExAcquireFastMutex(&g_StateLock);
    if (g_State.AutoWatchEnabled) {
        APPLE_TSO_TRANSITION tr = apple_tso_state_auto_add(&g_State, pid);
        if (tr != APPLE_TSO_TRANSITION_NONE) {
            AppleTsoApplyTransition(tr);
        }
    }
    ExReleaseFastMutex(&g_StateLock);
}

/*
 * Catch ARM64EC / hybrid processes loading Windows Prism x86/x64 JIT engines
 * (xtajit64se.dll, xtajit64.dll, xtajit.dll, xtajitse.dll) before any translated
 * code runs.
 */
static VOID
AppleTsoLoadImageNotify(
    _In_opt_ PUNICODE_STRING FullImageName,
    _In_ HANDLE ProcessId,
    _In_ PIMAGE_INFO ImageInfo)
{
    if (ProcessId == NULL || ImageInfo == NULL || ImageInfo->SystemModeImage) {
        return;
    }
    if (!g_State.AutoWatchEnabled || FullImageName == NULL ||
        FullImageName->Buffer == NULL || FullImageName->Length == 0) {
        return;
    }
    if (!apple_tso_is_prism_image_u16(
            (const uint16_t *)FullImageName->Buffer,
            (size_t)(FullImageName->Length / sizeof(uint16_t)))) {
        return;
    }

    uint64_t pid = (uint64_t)(ULONG_PTR)ProcessId;
    if (pid <= 4) {
        return;
    }

    ExAcquireFastMutex(&g_StateLock);
    if (g_State.AutoWatchEnabled) {
        APPLE_TSO_TRANSITION tr = apple_tso_state_auto_add(&g_State, pid);
        if (tr != APPLE_TSO_TRANSITION_NONE) {
            AppleTsoApplyTransition(tr);
        }
    }
    ExReleaseFastMutex(&g_StateLock);
}

static void
AppleTsoReadCurrentCpuInfo(_Out_ APPLE_TSO_CPU_INFO *Info, _In_ ULONG CpuIndex)
{
    RtlZeroMemory(Info, sizeof(*Info));
    Info->CpuIndex    = CpuIndex;
    Info->MidrEl1     = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_MIDR_EL1);
    Info->MpidrEl1    = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_MPIDR_EL1);
    Info->AidrEl1     = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_AIDR_EL1);
    Info->ActlrEl1    = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ACTLR_EL1);
    Info->SctlrEl1    = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_SCTLR_EL1);
    Info->IdAa64Pfr0  = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ID_AA64PFR0_EL1);
    Info->IdAa64Pfr1  = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ID_AA64PFR1_EL1);
    Info->IdAa64Isar0 = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ID_AA64ISAR0_EL1);
    Info->IdAa64Isar1 = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ID_AA64ISAR1_EL1);
    Info->IdAa64Isar2 = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ID_AA64ISAR2_EL1);
    Info->IdAa64Mmfr0 = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ID_AA64MMFR0_EL1);
    Info->IdAa64Mmfr1 = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ID_AA64MMFR1_EL1);
    Info->IdAa64Mmfr2 = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ID_AA64MMFR2_EL1);
    Info->IdAa64Mmfr3 = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ID_AA64MMFR3_EL1);
    Info->TsoSupported = (Info->AidrEl1 & APPLE_AIDR_EL1_TSO_BIT) ? 1u : 0u;
}

static NTSTATUS
AppleTsoHandleQuery(_Out_ APPLE_TSO_QUERY_OUT *Out)
{
    ULONG count = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    if (count > APPLE_TSO_MAX_CPUS) {
        count = APPLE_TSO_MAX_CPUS;
    }

    RtlZeroMemory(Out, sizeof(*Out));
    Out->CpuCount = count;

    for (ULONG i = 0; i < count; i++) {
        PROCESSOR_NUMBER procNum;
        GROUP_AFFINITY aff, prevAff;
        NTSTATUS st = KeGetProcessorNumberFromIndex(i, &procNum);
        if (!NT_SUCCESS(st)) {
            continue;
        }
        RtlZeroMemory(&aff, sizeof(aff));
        aff.Group = procNum.Group;
        aff.Mask = (KAFFINITY)1ULL << procNum.Number;
        KeSetSystemGroupAffinityThread(&aff, &prevAff);

        AppleTsoReadCurrentCpuInfo(&Out->Cpu[i], i);
        if (Out->Cpu[i].ActlrEl1 & APPLE_ACTLR_EL1_TSO_BIT) {
            Out->TsoEnabledCount++;
        }

        KeRevertToUserGroupAffinityThread(&prevAff);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS
AppleTsoHandleSet(_In_ const APPLE_TSO_SET_IN *In, _Out_ APPLE_TSO_SET_OUT *Out)
{
    ULONG count = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    if (count > APPLE_TSO_MAX_CPUS) {
        count = APPLE_TSO_MAX_CPUS;
    }

    RtlZeroMemory(Out, sizeof(*Out));
    Out->CpuCount = count;

    ExAcquireFastMutex(&g_StateLock);
    if (In->CpuMask == 0ULL) {
        (void)apple_tso_state_set_manual(&g_State, In->Enable ? 1u : 0u);
    }

    for (ULONG i = 0; i < count; i++) {
        PROCESSOR_NUMBER procNum;
        GROUP_AFFINITY aff, prevAff;
        NTSTATUS st = KeGetProcessorNumberFromIndex(i, &procNum);
        if (!NT_SUCCESS(st)) {
            continue;
        }
        RtlZeroMemory(&aff, sizeof(aff));
        aff.Group = procNum.Group;
        aff.Mask = (KAFFINITY)1ULL << procNum.Number;
        KeSetSystemGroupAffinityThread(&aff, &prevAff);

        uint64_t before = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ACTLR_EL1);
        Out->BeforeActlr[i] = before;

        uint64_t bit = (i < 64) ? (1ULL << i) : 0ULL;
        BOOLEAN apply = (In->CpuMask == 0ULL) || ((In->CpuMask & bit) != 0ULL);
        uint64_t after = before;

        if (apply) {
            /* For all-CPU manual calls, honor the effective refcounted state if sessions remain. */
            BOOLEAN wantOn = (In->CpuMask == 0ULL)
                ? (g_State.EffectiveTso != 0)
                : (In->Enable != 0);
            uint64_t target = wantOn
                ? (before | APPLE_ACTLR_EL1_TSO_BIT)
                : (before & ~APPLE_ACTLR_EL1_TSO_BIT);
            if (target != before) {
                __dsb(_ARM64_BARRIER_ISH);
                _WriteStatusReg(APPLE_TSO_SYSREG_ACTLR_EL1, (__int64)target);
                __isb(_ARM64_BARRIER_SY);
            }
            after = (uint64_t)_ReadStatusReg(APPLE_TSO_SYSREG_ACTLR_EL1);
        }

        Out->AfterActlr[i] = after;
        if (after & APPLE_ACTLR_EL1_TSO_BIT) {
            Out->TsoEnabledCount++;
        }

        KeRevertToUserGroupAffinityThread(&prevAff);
    }
    ExReleaseFastMutex(&g_StateLock);

    return STATUS_SUCCESS;
}

static NTSTATUS
AppleTsoCreate(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    if (irpSp->FileObject != NULL) {
        irpSp->FileObject->FsContext = NULL;
    }
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

/* Guaranteed by Windows on handle close, process exit, crash, or Task Manager kill. */
static NTSTATUS
AppleTsoCleanupClose(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT fo = irpSp->FileObject;

    if (fo != NULL) {
        ExAcquireFastMutex(&g_StateLock);
        uint32_t held = (fo->FsContext != NULL) ? 1u : 0u;
        if (held) {
            APPLE_TSO_TRANSITION tr = apple_tso_state_handle_release(&g_State, &held);
            fo->FsContext = NULL;
            if (tr != APPLE_TSO_TRANSITION_NONE) {
                AppleTsoApplyTransition(tr);
            }
        }
        ExReleaseFastMutex(&g_StateLock);
    }

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

/*
 * Remove BarriersOverride on clean OS shutdown so a subsequent boot into Safe Mode
 * (or with AppleTso disabled) never runs Prism barrier-free without hardware TSO.
 * Intentionally leaves ACTLR_EL1[EN_TSO] untouched until poweroff for exiting apps.
 */
static NTSTATUS
AppleTsoShutdown(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    KeWaitForSingleObject(&g_ConfigMutex, Executive, KernelMode, FALSE, NULL);
    g_PrismDesired = FALSE;
    (void)AppleTsoUpdatePrismRegistry(FALSE);
    KeReleaseMutex(&g_ConfigMutex, FALSE);

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleTsoDeviceControl(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = irpSp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = irpSp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = irpSp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf = Irp->AssociatedIrp.SystemBuffer;
    PFILE_OBJECT fo = irpSp->FileObject;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    switch (code) {
    case IOCTL_APPLE_TSO_QUERY:
        if (outLen < sizeof(APPLE_TSO_QUERY_OUT) || buf == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = AppleTsoHandleQuery((APPLE_TSO_QUERY_OUT *)buf);
        if (NT_SUCCESS(status)) {
            info = sizeof(APPLE_TSO_QUERY_OUT);
        }
        break;

    case IOCTL_APPLE_TSO_SET_TSO:
        if (inLen < sizeof(APPLE_TSO_SET_IN) || outLen < sizeof(APPLE_TSO_SET_OUT) || buf == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        {
            APPLE_TSO_SET_IN req;
            RtlCopyMemory(&req, buf, sizeof(req));
            status = AppleTsoHandleSet(&req, (APPLE_TSO_SET_OUT *)buf);
            if (NT_SUCCESS(status)) {
                info = sizeof(APPLE_TSO_SET_OUT);
            }
        }
        break;

    case IOCTL_APPLE_TSO_SESSION_ACQUIRE:
        if (fo == NULL) {
            status = STATUS_INVALID_HANDLE;
            break;
        }
        if (outLen > 0 && (outLen < sizeof(APPLE_TSO_STATE_OUT) || buf == NULL)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        ExAcquireFastMutex(&g_StateLock);
        {
            uint32_t held = (fo->FsContext != NULL) ? 1u : 0u;
            APPLE_TSO_TRANSITION tr = apple_tso_state_handle_acquire(&g_State, &held);
            fo->FsContext = held ? (PVOID)(ULONG_PTR)1 : NULL;
            if (tr != APPLE_TSO_TRANSITION_NONE) {
                AppleTsoApplyTransition(tr);
            }
            if (outLen >= sizeof(APPLE_TSO_STATE_OUT) && buf != NULL) {
                AppleTsoSnapshotState((APPLE_TSO_STATE_OUT *)buf);
                info = sizeof(APPLE_TSO_STATE_OUT);
            }
        }
        ExReleaseFastMutex(&g_StateLock);
        status = STATUS_SUCCESS;
        break;

    case IOCTL_APPLE_TSO_SESSION_RELEASE:
        if (fo == NULL) {
            status = STATUS_INVALID_HANDLE;
            break;
        }
        if (outLen > 0 && (outLen < sizeof(APPLE_TSO_STATE_OUT) || buf == NULL)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        ExAcquireFastMutex(&g_StateLock);
        {
            uint32_t held = (fo->FsContext != NULL) ? 1u : 0u;
            APPLE_TSO_TRANSITION tr = apple_tso_state_handle_release(&g_State, &held);
            fo->FsContext = held ? (PVOID)(ULONG_PTR)1 : NULL;
            if (tr != APPLE_TSO_TRANSITION_NONE) {
                AppleTsoApplyTransition(tr);
            }
            if (outLen >= sizeof(APPLE_TSO_STATE_OUT) && buf != NULL) {
                AppleTsoSnapshotState((APPLE_TSO_STATE_OUT *)buf);
                info = sizeof(APPLE_TSO_STATE_OUT);
            }
        }
        ExReleaseFastMutex(&g_StateLock);
        status = STATUS_SUCCESS;
        break;

    case IOCTL_APPLE_TSO_GET_STATE:
        if (outLen < sizeof(APPLE_TSO_STATE_OUT) || buf == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        ExAcquireFastMutex(&g_StateLock);
        AppleTsoSnapshotState((APPLE_TSO_STATE_OUT *)buf);
        ExReleaseFastMutex(&g_StateLock);
        info = sizeof(APPLE_TSO_STATE_OUT);
        status = STATUS_SUCCESS;
        break;

    case IOCTL_APPLE_TSO_SET_CONFIG:
        if (inLen < sizeof(APPLE_TSO_CONFIG_IN) || buf == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        if (outLen > 0 && outLen < sizeof(APPLE_TSO_STATE_OUT)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        {
            APPLE_TSO_CONFIG_IN cfg;
            RtlCopyMemory(&cfg, buf, sizeof(cfg));

            KeWaitForSingleObject(&g_ConfigMutex, Executive, KernelMode, FALSE, NULL);
            if (!cfg.AutoWatchEnabled) {
                /* Fail closed: remove Prism BarriersOverride immediately so no
                 * future processes compile barrier-free, but keep already-tracked
                 * barrier-free processes protected until they exit. */
                g_PrismDesired = FALSE;
                (void)AppleTsoUpdatePrismRegistry(FALSE);
                ExAcquireFastMutex(&g_StateLock);
                g_State.AutoWatchEnabled = 0;
                if (!g_BarrierFreeProcessesActive ||
                    (g_State.AutoSessions == 0 && g_State.AutoTableOverflow == 0)) {
                    APPLE_TSO_TRANSITION tr = apple_tso_state_auto_clear_all(&g_State);
                    if (tr != APPLE_TSO_TRANSITION_NONE) {
                        AppleTsoApplyTransition(tr);
                    }
                    g_BarrierFreeProcessesActive = FALSE;
                }
                if (outLen >= sizeof(APPLE_TSO_STATE_OUT)) {
                    AppleTsoSnapshotState((APPLE_TSO_STATE_OUT *)buf);
                    info = sizeof(APPLE_TSO_STATE_OUT);
                }
                ExReleaseFastMutex(&g_StateLock);
            } else {
                ExAcquireFastMutex(&g_StateLock);
                g_State.AutoWatchEnabled = 1u;
                ExReleaseFastMutex(&g_StateLock);

                BOOLEAN scanOk = AppleTsoScanExistingProcesses();
                BOOLEAN allowPrism = g_HwTsoVerified &&
                                     g_State.AutoWatcherRegistered &&
                                     g_ImageWatcherRegistered &&
                                     g_ManagePrismBarriers &&
                                     scanOk;
                g_PrismDesired = allowPrism;
                (void)AppleTsoUpdatePrismRegistry(allowPrism);

                ExAcquireFastMutex(&g_StateLock);
                if (outLen >= sizeof(APPLE_TSO_STATE_OUT)) {
                    AppleTsoSnapshotState((APPLE_TSO_STATE_OUT *)buf);
                    info = sizeof(APPLE_TSO_STATE_OUT);
                }
                ExReleaseFastMutex(&g_StateLock);
            }
            KeReleaseMutex(&g_ConfigMutex, FALSE);
            status = STATUS_SUCCESS;
        }
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

static VOID
AppleTsoPowerStateCallback(
    _In_opt_ PVOID CallbackContext,
    _In_opt_ PVOID Argument1,
    _In_opt_ PVOID Argument2)
{
    UNREFERENCED_PARAMETER(CallbackContext);

    if ((ULONG_PTR)Argument1 != PO_CB_SYSTEM_STATE_LOCK ||
        (ULONG_PTR)Argument2 == 0) {
        return;
    }

    /* S0 resume (after S4 hibernate / cold CPU reset clears ACTLR_EL1[EN_TSO]):
     * re-broadcast EN_TSO=1 across all CPUs if any TSO pin/session is active. */
    if (KeGetCurrentIrql() <= APC_LEVEL) {
        ExAcquireFastMutex(&g_StateLock);
        if (g_State.EffectiveTso) {
            KeIpiGenericCall(AppleTsoIpiSetAll, (ULONG_PTR)1);
        }
        ExReleaseFastMutex(&g_StateLock);
    } else if (g_State.EffectiveTso) {
        KeIpiGenericCall(AppleTsoIpiSetAll, (ULONG_PTR)1);
    }
}

static VOID
AppleTsoUnload(_In_ PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);

    /* Always delete BarriersOverride first so no new processes compile barrier-free. */
    KeWaitForSingleObject(&g_ConfigMutex, Executive, KernelMode, FALSE, NULL);
    g_PrismDesired = FALSE;
    (void)AppleTsoUpdatePrismRegistry(FALSE);
    KeReleaseMutex(&g_ConfigMutex, FALSE);

    if (g_ShutdownRegistered && g_DeviceObject != NULL) {
        IoUnregisterShutdownNotification(g_DeviceObject);
        g_ShutdownRegistered = FALSE;
    }

    if (g_PowerCallbackReg != NULL) {
        ExUnregisterCallback(g_PowerCallbackReg);
        g_PowerCallbackReg = NULL;
    }
    if (g_PowerCallbackObj != NULL) {
        ObDereferenceObject(g_PowerCallbackObj);
        g_PowerCallbackObj = NULL;
    }

    if (g_ImageWatcherRegistered) {
        (void)PsRemoveLoadImageNotifyRoutine(AppleTsoLoadImageNotify);
        g_ImageWatcherRegistered = FALSE;
    }

    if (g_State.AutoWatcherRegistered) {
        (void)PsSetCreateProcessNotifyRoutineEx(AppleTsoProcessNotifyEx, TRUE);
        g_State.AutoWatcherRegistered = 0;
    }

    ExAcquireFastMutex(&g_StateLock);
    /* If barrier-free x86/x64 processes are still alive (e.g. during a live driver
     * upgrade or after tso-ctl auto off), keep hardware TSO enabled so running JIT
     * code remains memory-safe. */
    BOOLEAN keepHwTso = g_BarrierFreeProcessesActive &&
                        (g_State.AutoSessions > 0 || g_State.AutoTableOverflow > 0);
    (void)apple_tso_state_auto_clear_all(&g_State);
    g_BarrierFreeProcessesActive = FALSE;
    if (!keepHwTso && g_State.EffectiveTso) {
        g_State.ManualPin = 0;
        g_State.HandleSessions = 0;
        APPLE_TSO_TRANSITION tr = apple_tso_state_recompute(&g_State);
        if (tr != APPLE_TSO_TRANSITION_NONE) {
            AppleTsoApplyTransition(tr);
        }
    }
    ExReleaseFastMutex(&g_StateLock);

    UNICODE_STRING symLink;
    RtlInitUnicodeString(&symLink, APPLE_TSO_SYMLINK_NAME);
    IoDeleteSymbolicLink(&symLink);

    if (g_DeviceObject != NULL) {
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = NULL;
    }
}

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    ExInitializeFastMutex(&g_StateLock);
    KeInitializeMutex(&g_ConfigMutex, 0);

    AppleTsoReadServiceParams(RegistryPath);
    apple_tso_state_init(&g_State, g_InitialAutoWatch);

    ULONG cpuCount = 0;
    ULONG enabledCount = 0;
    g_HwTsoVerified = AppleTsoProbeHardware(&cpuCount, &enabledCount);
    apple_tso_state_sync_hw(&g_State, (cpuCount > 0 && enabledCount == cpuCount) ? 1u : 0u);

    UNICODE_STRING devName;
    UNICODE_STRING symLink;
    UNICODE_STRING sddl;
    RtlInitUnicodeString(&devName, APPLE_TSO_DEVICE_NAME);
    RtlInitUnicodeString(&symLink, APPLE_TSO_SYMLINK_NAME);
    /* SYSTEM + Administrators: full access; Authenticated Users: read-only (session acquire/release/state) */
    RtlInitUnicodeString(&sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;AU)");
    static const GUID devClassGuid = {
        0x7b4c2d91, 0x8f1a, 0x4c35, { 0x92, 0x41, 0x50, 0x73, 0x8a, 0xb1, 0x05, 0xe2 }
    };

    NTSTATUS status = IoCreateDeviceSecure(
        DriverObject,
        0,
        &devName,
        FILE_DEVICE_APPLE_TSO,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &sddl,
        &devClassGuid,
        &g_DeviceObject);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = IoCreateSymbolicLink(&symLink, &devName);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = NULL;
        return status;
    }

    DriverObject->MajorFunction[IRP_MJ_CREATE]         = AppleTsoCreate;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP]        = AppleTsoCleanupClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = AppleTsoCleanupClose;
    DriverObject->MajorFunction[IRP_MJ_SHUTDOWN]       = AppleTsoShutdown;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = AppleTsoDeviceControl;
    DriverObject->DriverUnload                         = AppleTsoUnload;

    if (NT_SUCCESS(IoRegisterShutdownNotification(g_DeviceObject))) {
        g_ShutdownRegistered = TRUE;
    }

    /* Register process & image watchers BEFORE scanning existing processes. */
    NTSTATUS notifyStatus = PsSetCreateProcessNotifyRoutineEx(AppleTsoProcessNotifyEx, FALSE);
    if (NT_SUCCESS(notifyStatus)) {
        g_State.AutoWatcherRegistered = 1u;
    }

    NTSTATUS imageStatus = PsSetLoadImageNotifyRoutine(AppleTsoLoadImageNotify);
    if (NT_SUCCESS(imageStatus)) {
        g_ImageWatcherRegistered = TRUE;
    }

    /* Restore ACTLR_EL1[EN_TSO] across S4 hibernate / cold resume. */
    {
        UNICODE_STRING cbName;
        OBJECT_ATTRIBUTES cbOa;
        RtlInitUnicodeString(&cbName, L"\\Callback\\PowerState");
        InitializeObjectAttributes(&cbOa, &cbName, OBJ_CASE_INSENSITIVE, NULL, NULL);
        if (NT_SUCCESS(ExCreateCallback(&g_PowerCallbackObj, &cbOa, FALSE, TRUE))) {
            g_PowerCallbackReg = ExRegisterCallback(g_PowerCallbackObj,
                                                    AppleTsoPowerStateCallback,
                                                    NULL);
            if (g_PowerCallbackReg == NULL) {
                ObDereferenceObject(g_PowerCallbackObj);
                g_PowerCallbackObj = NULL;
            }
        }
    }

    /* Scan already-running x86/x64 processes and synchronize hardware TSO state. */
    BOOLEAN scanOk = FALSE;
    if (g_State.AutoWatchEnabled && g_State.AutoWatcherRegistered) {
        scanOk = AppleTsoScanExistingProcesses();
    }

    ExAcquireFastMutex(&g_StateLock);
    APPLE_TSO_TRANSITION initTr = apple_tso_state_recompute(&g_State);
    if (initTr != APPLE_TSO_TRANSITION_NONE) {
        AppleTsoApplyTransition(initTr);
    } else if (g_HwTsoVerified) {
        /* Normalize any partial per-CPU mismatch from before driver load. */
        if (g_State.EffectiveTso && enabledCount != cpuCount) {
            KeIpiGenericCall(AppleTsoIpiSetAll, (ULONG_PTR)1);
        } else if (!g_State.EffectiveTso && enabledCount != 0) {
            KeIpiGenericCall(AppleTsoIpiSetAll, (ULONG_PTR)0);
        }
    }
    ExReleaseFastMutex(&g_StateLock);

    /* Fail closed: only enable Prism BarriersOverride when HW TSO, both watchers,
     * and the initial process scan are all verified active. */
    BOOLEAN allowPrism = g_HwTsoVerified &&
                         g_State.AutoWatchEnabled &&
                         g_State.AutoWatcherRegistered &&
                         g_ImageWatcherRegistered &&
                         g_ManagePrismBarriers &&
                         scanOk;
    KeWaitForSingleObject(&g_ConfigMutex, Executive, KernelMode, FALSE, NULL);
    g_PrismDesired = allowPrism;
    (void)AppleTsoUpdatePrismRegistry(allowPrism);
    KeReleaseMutex(&g_ConfigMutex, FALSE);

    g_DeviceObject->Flags |= DO_BUFFERED_IO;
    g_DeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

    return STATUS_SUCCESS;
}
