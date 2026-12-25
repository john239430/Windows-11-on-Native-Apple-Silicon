/* SPDX-License-Identifier: MIT */
/*
 * Universal Apple Silicon Read-Only SEP Attestation KMDF 1.33 driver.
 *
 * Binds to ACPI\AURASEC0 (\_SB.SEC0 published by Mu AuraSecBootPublisher).
 * Validates the CRC32-authenticated 'SEC1' handoff blob, exposes strictly
 * read-only, SYSTEM/Administrator-only IOCTLs on \\.\AuroraSepAttest and
 * GUID_DEVINTERFACE_APPLE_SEP_ATTEST, and brokers read-only attestation calls
 * to Aura EL2 via AURA_WIN_SECBOOT_HVC_CALL ("AURSEC\0\0").
 *
 * Strictly read-only: mutating hypercalls (OP_EXTEND, OP_LOCK) are never
 * exposed or invoked by this driver.
 */

#include "AppleSepAttest.h"

#define SEP_ATTEST_LOG(_level, _fmt, ...) \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level), "AppleSepAttest: " _fmt, __VA_ARGS__))

#define SEP_ATTEST_MAX_HANDOFF_BYTES 0x10000u
#define SEP_ATTEST_REQ_BUF_BYTES     4096u
#define SEP_ATTEST_PAYLOAD_BUF_BYTES APPLE_SEP_ATTEST_MAX_PNON_BYTES /* 80 KiB */
#define SEP_ATTEST_ALIGN_BYTES       4096u

/* System device class GUID {4D36E97D-E325-11CE-BFC1-08002BE10318} */
static const GUID g_AppleSepAttestSystemClassGuid = {
    0x4D36E97Du, 0xE325u, 0x11CEu,
    { 0xBFu, 0xC1u, 0x08u, 0x00u, 0x2Bu, 0xE1u, 0x03u, 0x18u }
};

/* -------------------------------------------------------------------------- */
/* ARM64 Cache Maintenance & EL2 HVC Transport                                */
/* -------------------------------------------------------------------------- */

static SIZE_T
GetDCacheLineSize(VOID)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    UINT64 ctr = 0;
    __asm__ __volatile__("mrs %0, ctr_el0" : "=r"(ctr));
    ULONG dminline = (ULONG)((ctr >> 16) & 0xFu);
    SIZE_T stride = (SIZE_T)4u << dminline;
    return (stride >= 16u && stride <= 256u) ? stride : 64u;
#else
    return 64u;
#endif
}

static VOID
CacheCleanRange(const VOID *Addr, SIZE_T Len)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    if (Addr == NULL || Len == 0u)
        return;
    SIZE_T line = GetDCacheLineSize();
    UINT_PTR start = ((UINT_PTR)Addr) & ~(line - 1u);
    UINT_PTR end = ((UINT_PTR)Addr) + Len;
    for (UINT_PTR p = start; p < end; p += line) {
        __asm__ __volatile__("dc cvac, %0" :: "r"(p) : "memory");
    }
    __asm__ __volatile__("dsb sy" ::: "memory");
#else
    UNREFERENCED_PARAMETER(Addr);
    UNREFERENCED_PARAMETER(Len);
    KeMemoryBarrier();
#endif
}

static VOID
CacheCleanInvalidateRange(const VOID *Addr, SIZE_T Len)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    if (Addr == NULL || Len == 0u)
        return;
    SIZE_T line = GetDCacheLineSize();
    UINT_PTR start = ((UINT_PTR)Addr) & ~(line - 1u);
    UINT_PTR end = ((UINT_PTR)Addr) + Len;
    for (UINT_PTR p = start; p < end; p += line) {
        __asm__ __volatile__("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ __volatile__("dsb sy" ::: "memory");
#else
    UNREFERENCED_PARAMETER(Addr);
    UNREFERENCED_PARAMETER(Len);
    KeMemoryBarrier();
#endif
}

/*
 * Issue an Aura EL2 secboot HVC (hvc #0, ESR_ISS == 0).
 *
 * Inputs:  x0 = AURA_WIN_SECBOOT_HVC_CALL, x1 = Op, x2..x4 = Arg2..Arg4
 * Outputs: x0 = AURA_WIN_SECBOOT_HVC_ACK, x1 = 0 or negative POSIX errno,
 *          x2..x3 = Out2..Out3
 *
 * Returns TRUE iff x0 == AURA_WIN_SECBOOT_HVC_ACK (caller inspects *StatusOut).
 */
static BOOLEAN
AppleSepAttestHvcCall(
    _In_      UINT64  Op,
    _In_      UINT64  Arg2,
    _In_      UINT64  Arg3,
    _In_      UINT64  Arg4,
    _Out_opt_ INT64  *StatusOut,
    _Out_opt_ UINT64 *Out2,
    _Out_opt_ UINT64 *Out3
    )
{
#if defined(_M_ARM64) || defined(__aarch64__)
    register UINT64 x0 __asm__("x0") = AURA_WIN_SECBOOT_HVC_CALL;
    register UINT64 x1 __asm__("x1") = Op;
    register UINT64 x2 __asm__("x2") = Arg2;
    register UINT64 x3 __asm__("x3") = Arg3;
    register UINT64 x4 __asm__("x4") = Arg4;

    __asm__ __volatile__(
        "dsb sy\n\t"
        "hvc #0\n\t"
        "dsb sy"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4)
        :
        : "memory");

    if (StatusOut != NULL)
        *StatusOut = (INT64)x1;
    if (Out2 != NULL)
        *Out2 = x2;
    if (Out3 != NULL)
        *Out3 = x3;

    return (x0 == AURA_WIN_SECBOOT_HVC_ACK) ? TRUE : FALSE;
#else
    UNREFERENCED_PARAMETER(Op);
    UNREFERENCED_PARAMETER(Arg2);
    UNREFERENCED_PARAMETER(Arg3);
    UNREFERENCED_PARAMETER(Arg4);
    if (StatusOut != NULL)
        *StatusOut = -95LL;
    if (Out2 != NULL)
        *Out2 = 0ULL;
    if (Out3 != NULL)
        *Out3 = 0ULL;
    return FALSE;
#endif
}

static NTSTATUS
MapHvcErrnoToNtStatus(INT64 HvcErr)
{
    switch (HvcErr) {
    case 0:    return STATUS_SUCCESS;
    case -1:   return STATUS_ACCESS_DENIED;      /* -EPERM */
    case -5:   return STATUS_IO_DEVICE_ERROR;    /* -EIO */
    case -13:  return STATUS_ACCESS_DENIED;      /* -EACCES */
    case -16:  return STATUS_DEVICE_BUSY;        /* -EBUSY */
    case -19:  return STATUS_NO_SUCH_DEVICE;     /* -ENODEV */
    case -22:  return STATUS_INVALID_PARAMETER;  /* -EINVAL */
    case -28:  return STATUS_BUFFER_TOO_SMALL;   /* -ENOSPC */
    case -95:  return STATUS_NOT_SUPPORTED;      /* -EOPNOTSUPP */
    default:   return STATUS_UNSUCCESSFUL;
    }
}

/* -------------------------------------------------------------------------- */
/* Contiguous 4 KiB-aligned MmCached bounce buffers                           */
/* -------------------------------------------------------------------------- */

static NTSTATUS
AllocBounceBuffer(ULONG Size, APPLE_SEP_ATTEST_BOUNCE *Out)
{
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS rawPa;
    SIZE_T allocSize;
    PVOID raw;
    UINT64 alignedPa;
    UINT64 delta;

    RtlZeroMemory(Out, sizeof(*Out));
    if (Size == 0u)
        return STATUS_INVALID_PARAMETER;

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)0x00000FFFFFFFFFFFULL;
    boundary.QuadPart = 0;
    allocSize = (SIZE_T)Size + SEP_ATTEST_ALIGN_BYTES;

    /* MmCached (Normal WB Inner-Shareable) matches Aura EL2 linear RAM mapping
     * and avoids stage-1/stage-2 attribute divergence; explicit dc cvac/civac
     * keeps EL1 and EL2 views coherent across hvc #0. */
    raw = MmAllocateContiguousMemorySpecifyCacheNode(
        allocSize, low, high, boundary, MmCached, MM_ANY_NODE_OK);
    if (raw == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    rawPa = MmGetPhysicalAddress(raw);
    alignedPa = ((UINT64)rawPa.QuadPart + (SEP_ATTEST_ALIGN_BYTES - 1u)) &
                ~((UINT64)SEP_ATTEST_ALIGN_BYTES - 1u);
    delta = alignedPa - (UINT64)rawPa.QuadPart;

    Out->AllocBase = raw;
    Out->AllocSize = allocSize;
    Out->Va = (PUCHAR)raw + delta;
    Out->Pa = alignedPa;
    Out->Size = Size;
    RtlZeroMemory(Out->Va, Size);
    CacheCleanInvalidateRange(Out->Va, Size);
    return STATUS_SUCCESS;
}

static VOID
FreeBounceBuffer(APPLE_SEP_ATTEST_BOUNCE *Buf)
{
    if (Buf->AllocBase != NULL) {
        if (Buf->Va != NULL && Buf->Size != 0u)
            RtlSecureZeroMemory(Buf->Va, Buf->Size);
        MmFreeContiguousMemorySpecifyCache(Buf->AllocBase, Buf->AllocSize, MmCached);
    }
    RtlZeroMemory(Buf, sizeof(*Buf));
}

/* -------------------------------------------------------------------------- */
/* ACPI method evaluation (SECB / SECH / SECL) & Parameters\Status telemetry  */
/* -------------------------------------------------------------------------- */

static NTSTATUS
EvalAcpiIntegerMethod(WDFDEVICE Device, const char Name[4], UINT32 *Out)
{
    ACPI_EVAL_INPUT_BUFFER input;
    UCHAR outBuf[sizeof(ACPI_EVAL_OUTPUT_BUFFER) + 64];
    PACPI_EVAL_OUTPUT_BUFFER output = (PACPI_EVAL_OUTPUT_BUFFER)outBuf;
    WDF_MEMORY_DESCRIPTOR inDesc;
    WDF_MEMORY_DESCRIPTOR outDesc;
    ULONG_PTR bytesReturned = 0;
    NTSTATUS status;

    RtlZeroMemory(&input, sizeof(input));
    RtlZeroMemory(outBuf, sizeof(outBuf));
    input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(input.MethodName, Name, 4);

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, &input, sizeof(input));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, outBuf, sizeof(outBuf));

    status = WdfIoTargetSendInternalIoctlSynchronously(
        WdfDeviceGetIoTarget(Device),
        NULL,
        IOCTL_ACPI_EVAL_METHOD,
        &inDesc,
        &outDesc,
        NULL,
        &bytesReturned);
    if (!NT_SUCCESS(status))
        return status;

    if (output->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ||
        output->Count < 1u ||
        output->Argument[0].Type != ACPI_METHOD_ARGUMENT_INTEGER)
        return STATUS_INVALID_DEVICE_STATE;

    *Out = output->Argument[0].Argument;
    return STATUS_SUCCESS;
}

static VOID
WriteStatusUlong(WDFKEY Key, PCWSTR Name, ULONG Val)
{
    UNICODE_STRING uName;
    RtlInitUnicodeString(&uName, Name);
    (VOID)WdfRegistryAssignULong(Key, &uName, Val);
}

static VOID
RefreshLiveInfoLocked(PAPPLE_SEP_ATTEST_DEVICE_CONTEXT Ctx)
{
    INT64 hvcErr = -95LL;
    UINT64 out2 = 0ULL;
    UINT64 out3 = 0ULL;

    if (AppleSepAttestHvcCall(AURA_SECBOOT_HVC_OP_INFO, 0ULL, 0ULL, 0ULL,
                              &hvcErr, &out2, &out3) && hvcErr == 0) {
        Ctx->HvcAvailable = TRUE;
        Ctx->LastInfoOut2 = out2;
        Ctx->LastInfoOut3 = out3;
        Ctx->LiveFlags = out2;
        Ctx->LiveMblSize = (UINT32)(out3 & 0xFFFFFFFFULL);
        Ctx->LiveMblEvents = (UINT32)(out3 >> 32);
    } else {
        Ctx->HvcAvailable = FALSE;
        Ctx->LastInfoOut2 = out2;
        Ctx->LastInfoOut3 = out3;
        if (Ctx->Handoff != NULL) {
            Ctx->LiveFlags = Ctx->Handoff->flags;
            Ctx->LiveMblSize = Ctx->Handoff->mbl_size;
            Ctx->LiveMblEvents = Ctx->Handoff->mbl_event_count;
        }
    }
}

static VOID
PersistStatusLocked(PAPPLE_SEP_ATTEST_DEVICE_CONTEXT Ctx)
{
    WDFKEY paramsKey = NULL;
    WDFKEY statusKey = NULL;
    UNICODE_STRING subkeyName;
    UINT64 effectiveFlags = 0ULL;
    UINT32 mblSize = 0u;
    UINT32 mblEvents = 0u;

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfGetDriver(), KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &paramsKey)))
        return;

    RtlInitUnicodeString(&subkeyName, L"Status");
    if (!NT_SUCCESS(WdfRegistryCreateKey(
            paramsKey,
            &subkeyName,
            KEY_WRITE,
            REG_OPTION_VOLATILE,
            NULL,
            WDF_NO_OBJECT_ATTRIBUTES,
            &statusKey))) {
        WdfRegistryClose(paramsKey);
        return;
    }

    if (Ctx->HvcAvailable) {
        effectiveFlags = Ctx->LiveFlags;
        mblSize = Ctx->LiveMblSize;
        mblEvents = Ctx->LiveMblEvents;
    } else if (Ctx->Handoff != NULL) {
        effectiveFlags = Ctx->Handoff->flags;
        mblSize = Ctx->Handoff->mbl_size;
        mblEvents = Ctx->Handoff->mbl_event_count;
    }

    WriteStatusUlong(statusKey, L"HandoffValid", Ctx->HandoffValid ? 1u : 0u);
    WriteStatusUlong(statusKey, L"HvcAvailable", Ctx->HvcAvailable ? 1u : 0u);
    WriteStatusUlong(statusKey, L"AuraPolicy",
                     Ctx->Handoff != NULL ? (ULONG)Ctx->Handoff->aura_policy : 0u);
    WriteStatusUlong(statusKey, L"AuraState",
                     Ctx->Handoff != NULL ? (ULONG)Ctx->Handoff->aura_state : 0u);
    WriteStatusUlong(statusKey, L"UefiSecBootMode",
                     Ctx->Handoff != NULL ? (ULONG)Ctx->Handoff->uefi_secboot_mode : 0u);
    WriteStatusUlong(statusKey, L"UefiSetupMode",
                     Ctx->Handoff != NULL ? (ULONG)Ctx->Handoff->uefi_setup_mode : 0u);
    WriteStatusUlong(statusKey, L"UefiKeyProfile",
                     Ctx->Handoff != NULL ? (ULONG)Ctx->Handoff->uefi_key_profile : 0u);
    WriteStatusUlong(statusKey, L"HandoffFlags",
                     Ctx->Handoff != NULL ? (ULONG)Ctx->Handoff->flags : 0u);
    WriteStatusUlong(statusKey, L"LiveFlags", (ULONG)(effectiveFlags & 0xFFFFFFFFULL));
    WriteStatusUlong(statusKey, L"SepShmemLive",
                     (effectiveFlags & AURA_SECBOOT_FLAG_SEP_SHMEM_LIVE) != 0ULL ? 1u : 0u);
    WriteStatusUlong(statusKey, L"SepSksLive",
                     (effectiveFlags & AURA_SECBOOT_FLAG_SEP_SKS_LIVE) != 0ULL ? 1u : 0u);
    WriteStatusUlong(statusKey, L"SepPnonLive",
                     (effectiveFlags & AURA_SECBOOT_FLAG_SEP_PNON_LIVE) != 0ULL ? 1u : 0u);
    WriteStatusUlong(statusKey, L"CsrLocked",
                     (effectiveFlags & AURA_SECBOOT_FLAG_CSR_LOCKED) != 0ULL ? 1u : 0u);
    WriteStatusUlong(statusKey, L"MblSize", (ULONG)mblSize);
    WriteStatusUlong(statusKey, L"MblEvents", (ULONG)mblEvents);

    WdfRegistryClose(statusKey);
    WdfRegistryClose(paramsKey);
}

/* -------------------------------------------------------------------------- */
/* KMDF Driver Entrypoints                                                    */
/* -------------------------------------------------------------------------- */

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    /* Opt all WDK inline allocations into NX pool (HVCI/kernel-safety gate). */
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    WDF_DRIVER_CONFIG_INIT(&config, AppleSepAttestEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleSepAttestEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES deviceAttr;
    WDF_OBJECT_ATTRIBUTES lockAttr;
    WDF_OBJECT_ATTRIBUTES queueAttr;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_IO_QUEUE_CONFIG queueCfg;
    PAPPLE_SEP_ATTEST_DEVICE_CONTEXT ctx;
    WDFDEVICE device;
    NTSTATUS status;
    DECLARE_CONST_UNICODE_STRING(devName, APPLE_SEP_ATTEST_NT_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(dosName, APPLE_SEP_ATTEST_DOS_DEVICE_NAME);

    UNREFERENCED_PARAMETER(Driver);

    /*
     * SYSTEM and Built-in Administrators only (matches Linux /dev/sep-attest
     * 0600 CAP_SYS_ADMIN). Device name + System class + FILE_DEVICE_SECURE_OPEN
     * must be set before WdfDeviceInitAssignSDDLString.
     */
    status = WdfDeviceInitAssignName(DeviceInit, &devName);
    if (!NT_SUCCESS(status))
        return status;
    WdfDeviceInitSetDeviceClass(DeviceInit, &g_AppleSepAttestSystemClassGuid);
    WdfDeviceInitSetCharacteristics(DeviceInit, FILE_DEVICE_SECURE_OPEN, TRUE);
    status = WdfDeviceInitAssignSDDLString(DeviceInit, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (!NT_SUCCESS(status))
        return status;

    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AppleSepAttestEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = AppleSepAttestEvtReleaseHardware;
    pnp.EvtDeviceD0Entry = AppleSepAttestEvtD0Entry;
    pnp.EvtDeviceD0Exit = AppleSepAttestEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&deviceAttr, APPLE_SEP_ATTEST_DEVICE_CONTEXT);
    deviceAttr.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfDeviceCreate(&DeviceInit, &deviceAttr, &device);
    if (!NT_SUCCESS(status))
        return status;

    ctx = AppleSepAttestGetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;
    ctx->Stopping = 1; /* Armed until EvtD0Entry completes */

    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttr);
    lockAttr.ParentObject = device;
    status = WdfWaitLockCreate(&lockAttr, &ctx->Lock);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateSymbolicLink(device, &dosName);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateDeviceInterface(
        device, &GUID_DEVINTERFACE_APPLE_SEP_ATTEST, NULL);
    if (!NT_SUCCESS(status))
        return status;

    /*
     * Non-power-managed sequential queue running at PASSIVE_LEVEL:
     *   - PowerManaged = WdfFalse prevents D3/PSCI shutdown deadlocks if a
     *     caller still has a handle or request open while entering D0Exit;
     *     the atomic Stopping guard completes requests immediately with
     *     STATUS_DEVICE_POWERED_OFF.
     *   - Sequential + Passive guarantees single-flight HVC execution against
     *     reusable bounce buffers without raised-IRQL stalls.
     */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueCfg, WdfIoQueueDispatchSequential);
    queueCfg.PowerManaged = WdfFalse;
    queueCfg.EvtIoDeviceControl = AppleSepAttestEvtIoDeviceControl;

    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttr);
    queueAttr.ExecutionLevel = WdfExecutionLevelPassive;
    return WdfIoQueueCreate(device, &queueCfg, &queueAttr, WDF_NO_HANDLE);
}

NTSTATUS
AppleSepAttestEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SEP_ATTEST_DEVICE_CONTEXT ctx = AppleSepAttestGetContext(Device);
    UINT32 lo = 0u, hi = 0u, sz = 0u;
    PHYSICAL_ADDRESS hpa;
    PVOID mapped;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    status = EvalAcpiIntegerMethod(Device, "SECB", &lo);
    if (!NT_SUCCESS(status)) {
        SEP_ATTEST_LOG(DPFLTR_ERROR_LEVEL, "ACPI SECB evaluation failed: 0x%08x\n", status);
        return status;
    }
    status = EvalAcpiIntegerMethod(Device, "SECH", &hi);
    if (!NT_SUCCESS(status)) {
        SEP_ATTEST_LOG(DPFLTR_ERROR_LEVEL, "ACPI SECH evaluation failed: 0x%08x\n", status);
        return status;
    }
    status = EvalAcpiIntegerMethod(Device, "SECL", &sz);
    if (!NT_SUCCESS(status)) {
        SEP_ATTEST_LOG(DPFLTR_ERROR_LEVEL, "ACPI SECL evaluation failed: 0x%08x\n", status);
        return status;
    }

    ctx->HandoffPhys = ((UINT64)hi << 32) | (UINT64)lo;
    ctx->HandoffSize = sz;
    if (ctx->HandoffPhys == 0ULL ||
        sz < sizeof(struct aura_windows_secboot_handoff) ||
        sz > SEP_ATTEST_MAX_HANDOFF_BYTES) {
        SEP_ATTEST_LOG(DPFLTR_ERROR_LEVEL,
                       "Invalid ACPI SEC handoff range phys=0x%llx size=%u\n",
                       ctx->HandoffPhys, sz);
        return STATUS_INVALID_DEVICE_STATE;
    }

    /* Map handoff read-only, non-cached, validate magic/version/size/CRC32,
     * copy into NonPagedPoolNx, and unmap immediately. */
    hpa.QuadPart = (LONGLONG)ctx->HandoffPhys;
    {
        SIZE_T mapSize = (SIZE_T)sz;
        mapped = MmMapIoSpaceEx(hpa, mapSize, PAGE_READONLY | PAGE_NOCACHE);
    }
    if (mapped == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    if (!AppleSepAttestValidateHandoff(mapped, (SIZE_T)sz)) {
        MmUnmapIoSpace(mapped, (SIZE_T)sz);
        SEP_ATTEST_LOG(DPFLTR_ERROR_LEVEL,
                       "SEC1 handoff validation/CRC32 failed at 0x%llx (size=%u)\n",
                       ctx->HandoffPhys, sz);
        return STATUS_DATA_ERROR;
    }

    ctx->Handoff = (struct aura_windows_secboot_handoff *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        sizeof(struct aura_windows_secboot_handoff),
        SEP_ATTEST_POOL_TAG);
    if (ctx->Handoff == NULL) {
        MmUnmapIoSpace(mapped, (SIZE_T)sz);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(ctx->Handoff, mapped, sizeof(struct aura_windows_secboot_handoff));
    MmUnmapIoSpace(mapped, (SIZE_T)sz);
    ctx->HandoffValid = TRUE;

    status = AllocBounceBuffer(SEP_ATTEST_REQ_BUF_BYTES, &ctx->ReqBuf);
    if (!NT_SUCCESS(status))
        goto Fail;

    status = AllocBounceBuffer(SEP_ATTEST_PAYLOAD_BUF_BYTES, &ctx->PayloadBuf);
    if (!NT_SUCCESS(status))
        goto Fail;

    WdfWaitLockAcquire(ctx->Lock, NULL);
    RefreshLiveInfoLocked(ctx);
    PersistStatusLocked(ctx);
    WdfWaitLockRelease(ctx->Lock);

    SEP_ATTEST_LOG(
        DPFLTR_INFO_LEVEL,
        "Prepared SEC1 handoff policy=%u state=%u uefi_sb=%u flags=0x%x hvc=%u live_flags=0x%llx mbl=%u/%u\n",
        (ULONG)ctx->Handoff->aura_policy,
        (ULONG)ctx->Handoff->aura_state,
        (ULONG)ctx->Handoff->uefi_secboot_mode,
        (ULONG)ctx->Handoff->flags,
        ctx->HvcAvailable ? 1u : 0u,
        ctx->LiveFlags,
        (ULONG)ctx->LiveMblSize,
        (ULONG)ctx->LiveMblEvents);
    return STATUS_SUCCESS;

Fail:
    FreeBounceBuffer(&ctx->PayloadBuf);
    FreeBounceBuffer(&ctx->ReqBuf);
    if (ctx->Handoff != NULL) {
        ExFreePoolWithTag(ctx->Handoff, SEP_ATTEST_POOL_TAG);
        ctx->Handoff = NULL;
    }
    ctx->HandoffValid = FALSE;
    return status;
}

NTSTATUS
AppleSepAttestEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SEP_ATTEST_DEVICE_CONTEXT ctx = AppleSepAttestGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    InterlockedExchange(&ctx->Stopping, 1);

    /* Drain any IOCTL that already passed the unlocked Stopping check. */
    WdfWaitLockAcquire(ctx->Lock, NULL);
    FreeBounceBuffer(&ctx->PayloadBuf);
    FreeBounceBuffer(&ctx->ReqBuf);
    if (ctx->Handoff != NULL) {
        RtlSecureZeroMemory(ctx->Handoff, sizeof(*ctx->Handoff));
        ExFreePoolWithTag(ctx->Handoff, SEP_ATTEST_POOL_TAG);
        ctx->Handoff = NULL;
    }
    ctx->HandoffValid = FALSE;
    ctx->HvcAvailable = FALSE;
    WdfWaitLockRelease(ctx->Lock);

    return STATUS_SUCCESS;
}

NTSTATUS
AppleSepAttestEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_SEP_ATTEST_DEVICE_CONTEXT ctx = AppleSepAttestGetContext(Device);

    UNREFERENCED_PARAMETER(PreviousState);

    WdfWaitLockAcquire(ctx->Lock, NULL);
    RefreshLiveInfoLocked(ctx);
    PersistStatusLocked(ctx);
    InterlockedExchange(&ctx->Stopping, 0);
    WdfWaitLockRelease(ctx->Lock);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSepAttestEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_SEP_ATTEST_DEVICE_CONTEXT ctx = AppleSepAttestGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);

    InterlockedExchange(&ctx->Stopping, 1);
    WdfWaitLockAcquire(ctx->Lock, NULL);
    WdfWaitLockRelease(ctx->Lock);
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* Read-Only IOCTL Dispatch                                                   */
/* -------------------------------------------------------------------------- */

static NTSTATUS
HandlePayloadReadLocked(
    PAPPLE_SEP_ATTEST_DEVICE_CONTEXT Ctx,
    UINT64 HvcOp,
    UINT64 Arg2,
    UINT64 Arg3,
    UINT64 Arg4,
    PVOID UserOut,
    ULONG Cap,
    size_t *BytesOut
    )
{
    INT64 hvcErr = -95LL;
    UINT64 out2 = 0ULL;
    UINT64 out3 = 0ULL;
    BOOLEAN acked;
    NTSTATUS status;

    *BytesOut = 0u;
    if (Ctx->PayloadBuf.Va == NULL || Cap == 0u || Cap > Ctx->PayloadBuf.Size)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(Ctx->PayloadBuf.Va, Cap);
    CacheCleanInvalidateRange(Ctx->PayloadBuf.Va, Cap);

    acked = AppleSepAttestHvcCall(HvcOp, Arg2, Arg3, Arg4, &hvcErr, &out2, &out3);
    CacheCleanInvalidateRange(Ctx->PayloadBuf.Va, Cap);

    if (!acked) {
        RtlSecureZeroMemory(Ctx->PayloadBuf.Va, Cap);
        return STATUS_NOT_SUPPORTED;
    }

    status = MapHvcErrnoToNtStatus(hvcErr);
    if (!NT_SUCCESS(status)) {
        RtlSecureZeroMemory(Ctx->PayloadBuf.Va, Cap);
        return status;
    }

    if (out2 > (UINT64)Cap) {
        RtlSecureZeroMemory(Ctx->PayloadBuf.Va, Cap);
        return STATUS_DATA_ERROR;
    }

    if (out2 > 0ULL)
        RtlCopyMemory(UserOut, Ctx->PayloadBuf.Va, (SIZE_T)out2);

    RtlSecureZeroMemory(Ctx->PayloadBuf.Va, Cap);
    *BytesOut = (size_t)out2;
    return STATUS_SUCCESS;
}

VOID
AppleSepAttestEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_SEP_ATTEST_DEVICE_CONTEXT ctx = AppleSepAttestGetContext(device);
    size_t bytes = 0u;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

    UNREFERENCED_PARAMETER(InputBufferLength);

    if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_POWERED_OFF, 0);
        return;
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
        WdfWaitLockRelease(ctx->Lock);
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_POWERED_OFF, 0);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_AURORA_ATTEST_GET_HANDOFF: {
        PAPPLE_SEP_ATTEST_HANDOFF_OUT out = NULL;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;

        RefreshLiveInfoLocked(ctx);
        PersistStatusLocked(ctx);

        RtlZeroMemory(out, sizeof(*out));
        if (ctx->Handoff != NULL)
            RtlCopyMemory(&out->Handoff, ctx->Handoff, sizeof(out->Handoff));
        out->HandoffValid = ctx->HandoffValid ? 1u : 0u;
        out->HvcAvailable = ctx->HvcAvailable ? 1u : 0u;
        out->HvcLiveFlags = ctx->LiveFlags;
        out->HvcLiveMblSize = ctx->LiveMblSize;
        out->HvcLiveMblEvents = ctx->LiveMblEvents;
        out->HvcRawOut2 = ctx->LastInfoOut2;
        out->HvcRawOut3 = ctx->LastInfoOut3;
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_AURORA_ATTEST_GET_INFO: {
        struct aura_sep_attest_info *out = NULL;
        size_t got = 0u;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;

        status = HandlePayloadReadLocked(
            ctx,
            AURA_SECBOOT_HVC_OP_GET_INFO_STRUCT,
            ctx->PayloadBuf.Pa,
            (UINT64)sizeof(*out),
            0ULL,
            out,
            (ULONG)sizeof(*out),
            &got);
        if (NT_SUCCESS(status)) {
            if (got != sizeof(*out)) {
                RtlZeroMemory(out, sizeof(*out));
                status = STATUS_DATA_ERROR;
            } else {
                bytes = sizeof(*out);
            }
        }
        break;
    }

    case IOCTL_AURORA_ATTEST_READ_MBL: {
        PVOID out = NULL;
        size_t outLen = 0u;
        ULONG cap;

        if (OutputBufferLength == 0u) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, 1u, &out, &outLen);
        if (!NT_SUCCESS(status))
            break;
        cap = (outLen > APPLE_SEP_ATTEST_MAX_MBL_BYTES)
                  ? APPLE_SEP_ATTEST_MAX_MBL_BYTES
                  : (ULONG)outLen;
        status = HandlePayloadReadLocked(
            ctx,
            AURA_SECBOOT_HVC_OP_READ_MBL,
            ctx->PayloadBuf.Pa,
            (UINT64)cap,
            0ULL,
            out,
            cap,
            &bytes);
        break;
    }

    case IOCTL_AURORA_ATTEST_READ_LPOL: {
        PVOID out = NULL;
        size_t outLen = 0u;
        ULONG cap;

        if (OutputBufferLength == 0u) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, 1u, &out, &outLen);
        if (!NT_SUCCESS(status))
            break;
        cap = (outLen > APPLE_SEP_ATTEST_MAX_LPOL_BYTES)
                  ? APPLE_SEP_ATTEST_MAX_LPOL_BYTES
                  : (ULONG)outLen;
        status = HandlePayloadReadLocked(
            ctx,
            AURA_SECBOOT_HVC_OP_READ_LPOL,
            ctx->PayloadBuf.Pa,
            (UINT64)cap,
            0ULL,
            out,
            cap,
            &bytes);
        break;
    }

    case IOCTL_AURORA_ATTEST_READ_PNON: {
        PAPPLE_SEP_ATTEST_PNON_IN in = NULL;
        PVOID out = NULL;
        size_t outLen = 0u;
        ULONG cap;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        if (in->Reserved != 0u || !AppleSepAttestPnonOpAllowed(in->PnonOp)) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        if (OutputBufferLength == 0u) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, 1u, &out, &outLen);
        if (!NT_SUCCESS(status))
            break;
        cap = (outLen > APPLE_SEP_ATTEST_MAX_PNON_BYTES)
                  ? APPLE_SEP_ATTEST_MAX_PNON_BYTES
                  : (ULONG)outLen;
        status = HandlePayloadReadLocked(
            ctx,
            AURA_SECBOOT_HVC_OP_READ_PNON,
            (UINT64)in->PnonOp,
            ctx->PayloadBuf.Pa,
            (UINT64)cap,
            out,
            cap,
            &bytes);
        break;
    }

    case IOCTL_AURORA_ATTEST_OSKA_DAK: {
        PAPPLE_SEP_ATTEST_OSKA_DAK_IN in = NULL;
        struct aura_secboot_dak_req *req;
        PVOID out = NULL;
        size_t outLen = 0u;
        ULONG cap;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        if (in->Reserved != 0u ||
            in->SaltLen < AURA_DAK_SALT_MIN_LEN ||
            in->SaltLen > AURA_DAK_SALT_MAX_LEN) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        if (OutputBufferLength == 0u) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, 1u, &out, &outLen);
        if (!NT_SUCCESS(status))
            break;
        if (ctx->ReqBuf.Va == NULL) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }

        cap = (outLen > APPLE_SEP_ATTEST_MAX_SKS_BYTES)
                  ? APPLE_SEP_ATTEST_MAX_SKS_BYTES
                  : (ULONG)outLen;
        req = (struct aura_secboot_dak_req *)ctx->ReqBuf.Va;
        RtlZeroMemory(req, sizeof(*req));
        req->out_pa = ctx->PayloadBuf.Pa;
        req->out_cap = cap;
        req->salt_len = in->SaltLen;
        RtlCopyMemory(req->salt, in->Salt, in->SaltLen);
        CacheCleanRange(req, sizeof(*req));

        status = HandlePayloadReadLocked(
            ctx,
            AURA_SECBOOT_HVC_OP_SKS_ATTEST_DAK,
            ctx->ReqBuf.Pa,
            (UINT64)sizeof(*req),
            0ULL,
            out,
            cap,
            &bytes);
        RtlSecureZeroMemory(req, sizeof(*req));
        break;
    }

    case IOCTL_AURORA_ATTEST_SYSKEY_PUB:
    case IOCTL_AURORA_ATTEST_SYSKEY_CERT: {
        PAPPLE_SEP_ATTEST_SYSKEY_IN in = NULL;
        struct aura_secboot_syskey_req *req;
        PVOID out = NULL;
        size_t outLen = 0u;
        ULONG cap;
        BOOLEAN isCert = (IoControlCode == IOCTL_AURORA_ATTEST_SYSKEY_CERT);

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        if (in->Reserved != 0u ||
            !AppleSepAttestSyskeyReadonlyAllowed(in->Skt, in->Skg)) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        if (!isCert && in->SaltLen != 0u) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        if (isCert && in->SaltLen > AURA_SYSKEY_SALT_MAX_LEN) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        if (OutputBufferLength == 0u) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, 1u, &out, &outLen);
        if (!NT_SUCCESS(status))
            break;
        if (ctx->ReqBuf.Va == NULL) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }

        cap = (outLen > APPLE_SEP_ATTEST_MAX_SKS_BYTES)
                  ? APPLE_SEP_ATTEST_MAX_SKS_BYTES
                  : (ULONG)outLen;
        req = (struct aura_secboot_syskey_req *)ctx->ReqBuf.Va;
        RtlZeroMemory(req, sizeof(*req));
        req->out_pa = ctx->PayloadBuf.Pa;
        req->out_cap = cap;
        req->skt = in->Skt;
        req->skg = in->Skg;
        req->salt_len = in->SaltLen;
        if (in->SaltLen > 0u)
            RtlCopyMemory(req->salt, in->Salt, in->SaltLen);
        req->reserved = 0ULL;
        CacheCleanRange(req, sizeof(*req));

        status = HandlePayloadReadLocked(
            ctx,
            isCert ? AURA_SECBOOT_HVC_OP_SKS_SYSKEY_CERT
                   : AURA_SECBOOT_HVC_OP_SKS_SYSKEY_PUB,
            ctx->ReqBuf.Pa,
            (UINT64)sizeof(*req),
            0ULL,
            out,
            cap,
            &bytes);
        RtlSecureZeroMemory(req, sizeof(*req));
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfWaitLockRelease(ctx->Lock);
    WdfRequestCompleteWithInformation(Request, status, bytes);
}
