/* SPDX-License-Identifier: MIT */
/*
 * Universal Apple M-Series PMP (Power Management Processor) KMDF 1.33 driver.
 *
 * Binds to ACPI\AURAPMP0 published by Mu AcpiPlatformDxe (AuraPmpPublisher.c).
 * Works dynamically across all Apple M-series SoCs (M1..M5/M6) via the
 * CRC32-authenticated 'PMPH' live-ADT handoff blob, polled RTKit + EP 7
 * CoreAnalytics + EP 0x20 RPCs, universal T8020/T6000/T8110 (3/4-level) DART,
 * dynamic PTD SRAM controller, universal AGX handshake, and CPU/GPU memory
 * floor governor.
 */

#include "ApplePmp.h"

#define PMP_POOL_TAG 'pmPA'

#define PMP_LOG(_level, _fmt, ...) \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level), "ApplePmp: " _fmt, __VA_ARGS__))

/*
 * Once PMP ASC has been released by this driver, it cannot be safely re-probed
 * without a hardware reboot (point of no return). Tracked globally so a stop +
 * start stays fail-closed and never corrupts live SRAM or DMA.
 */
static volatile LONG g_ApplePmpRetired = 0;

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0,
    { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 }
};

static NTSTATUS
ApplePmpDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PAPPLE_PMP_DEVICE_CONTEXT ctx = (PAPPLE_PMP_DEVICE_CONTEXT)Context;
    ULONG state;
    LONG off;
    LONG prev;

    if (ctx == NULL || SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    state = *(const ULONG *)Value;
    off = (state == 0u) ? 1 : 0;
    prev = InterlockedExchange(&ctx->DisplayOff, off);

    if (off != 0) {
        WdfTimerStop(ctx->PollTimer, FALSE);
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) == 0 &&
            ctx->Running && ctx->Ready && !ctx->Crashed && !ctx->Suspended) {
            apple_pmp_report_quiesce_floors(&ctx->Report);
        }
        WdfWaitLockRelease(ctx->Lock);
    } else if (prev != 0) {
        BOOLEAN restart = FALSE;
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) == 0 &&
            ctx->Running && !ctx->Crashed && !ctx->Suspended &&
            !ctx->RetiredAtProbe &&
            InterlockedCompareExchange(&g_ApplePmpRetired, 0, 0) == 0) {
            restart = TRUE;
        }
        WdfWaitLockRelease(ctx->Lock);
        if (restart)
            WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(30));
    }

    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* MMIO & DMA platform glue                                                   */
/* -------------------------------------------------------------------------- */

static NTSTATUS MapMmioWindow(UINT64 Phys, UINT64 Size, APPLE_PMP_MMIO *Out)
{
    PHYSICAL_ADDRESS pa;

    RtlZeroMemory(Out, sizeof(*Out));
    if (Phys == 0u || Size == 0u || Size > 0x10000000u)
        return STATUS_INVALID_PARAMETER;

    pa.QuadPart = (LONGLONG)Phys;
    Out->Base = MmMapIoSpaceEx(pa, (SIZE_T)Size, PAGE_READWRITE | PAGE_NOCACHE);
    if (Out->Base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Out->Physical = Phys;
    Out->Length = (ULONG)Size;
    return STATUS_SUCCESS;
}

static VOID UnmapMmioWindow(APPLE_PMP_MMIO *Win)
{
    if (Win->Base != NULL && Win->Length != 0u) {
        MmUnmapIoSpace(Win->Base, Win->Length);
    }
    RtlZeroMemory(Win, sizeof(*Win));
}

static uint32_t MmioRead32(const APPLE_PMP_MMIO *Win, uint32_t Offset)
{
    if (Win->Base == NULL || Offset + 4u > Win->Length)
        return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Win->Base + Offset));
}

static uint64_t MmioRead64(const APPLE_PMP_MMIO *Win, uint32_t Offset)
{
    if (Win->Base == NULL || Offset + 8u > Win->Length)
        return 0u;
    return READ_REGISTER_ULONG64((volatile ULONG64 *)((PUCHAR)Win->Base + Offset));
}

static void MmioWrite32(const APPLE_PMP_MMIO *Win, uint32_t Offset, uint32_t Val)
{
    if (Win->Base == NULL || Offset + 4u > Win->Length)
        return;
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Win->Base + Offset), Val);
}

static void MmioWrite64(const APPLE_PMP_MMIO *Win, uint32_t Offset, uint64_t Val)
{
    if (Win->Base == NULL || Offset + 8u > Win->Length)
        return;
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)((PUCHAR)Win->Base + Offset), Val);
}

/* SRAM I/O callbacks */
static uint32_t SramRead32Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Sram, Offset);
}

static void SramReadBytesCb(void *Ctx, uint32_t Offset, uint8_t *Dst, uint32_t Len)
{
    PAPPLE_PMP_DEVICE_CONTEXT c = (PAPPLE_PMP_DEVICE_CONTEXT)Ctx;
    uint32_t i;

    if (c->Sram.Base == NULL || Offset > c->Sram.Length || Len > c->Sram.Length - Offset)
        return;
    for (i = 0; i < Len; i++)
        Dst[i] = READ_REGISTER_UCHAR((volatile UCHAR *)((PUCHAR)c->Sram.Base + Offset + i));
}

static void SramWriteBytesCb(void *Ctx, uint32_t Offset, const uint8_t *Src, uint32_t Len)
{
    PAPPLE_PMP_DEVICE_CONTEXT c = (PAPPLE_PMP_DEVICE_CONTEXT)Ctx;
    uint32_t i;

    if (c->Sram.Base == NULL || Offset > c->Sram.Length || Len > c->Sram.Length - Offset)
        return;
    for (i = 0; i < Len; i++)
        WRITE_REGISTER_UCHAR((volatile UCHAR *)((PUCHAR)c->Sram.Base + Offset + i), Src[i]);
    KeMemoryBarrier();
}

/* DART I/O & 16 KiB-aligned NonCached contiguous DMA allocator */
static uint32_t DartRead32Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->DartMmio, Offset);
}

static void DartWrite32Cb(void *Ctx, uint32_t Offset, uint32_t Value)
{
    MmioWrite32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->DartMmio, Offset, Value);
}

static void BarrierCb(void *Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

static void *DartMapPhysCb(void *Ctx, uint64_t Pa, size_t Size)
{
    PHYSICAL_ADDRESS phys;

    UNREFERENCED_PARAMETER(Ctx);
    if (Pa == 0u || Size == 0u || Size > 0x1000000u)
        return NULL;
    phys.QuadPart = (LONGLONG)Pa;
    return MmMapIoSpaceEx(phys, Size, PAGE_READWRITE | PAGE_NOCACHE);
}

static void DartUnmapPhysCb(void *Ctx, void *Va, size_t Size)
{
    UNREFERENCED_PARAMETER(Ctx);
    if (Va != NULL && Size != 0u)
        MmUnmapIoSpace(Va, Size);
}

static void DelayUsCb(void *Ctx, uint32_t Us)
{
    UNREFERENCED_PARAMETER(Ctx);
    if (Us > 0u)
        KeStallExecutionProcessor(Us);
}

static int DartAllocDmaCb(void *Ctx, size_t Size, void **VaOut, uint64_t *PaOut)
{
    PHYSICAL_ADDRESS low = {0};
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary = {0};
    size_t alloc_bytes;
    PVOID raw;
    PHYSICAL_ADDRESS raw_pa;
    uint64_t aligned_pa;
    uint64_t delta;

    UNREFERENCED_PARAMETER(Ctx);
    if (Size == 0u || VaOut == NULL || PaOut == NULL)
        return -1;

    /* Over-allocate by 16 KiB so we always guarantee exact 16 KiB physical alignment. */
    alloc_bytes = Size + APPLE_PMP_DART_PAGE_SIZE;
    high.QuadPart = (LONGLONG)0x00000FFFFFFFFFFFULL;

    raw = MmAllocateContiguousMemorySpecifyCache(
        alloc_bytes, low, high, boundary, MmNonCached);
    if (raw == NULL)
        return -12;

    raw_pa = MmGetPhysicalAddress(raw);
    aligned_pa = ((uint64_t)raw_pa.QuadPart + APPLE_PMP_DART_PAGE_SIZE - 1u) &
                 ~(APPLE_PMP_DART_PAGE_SIZE - 1u);
    delta = aligned_pa - (uint64_t)raw_pa.QuadPart;

    *VaOut = (PUCHAR)raw + delta;
    *PaOut = aligned_pa;
    RtlZeroMemory(*VaOut, Size);
    KeMemoryBarrier();
    return 0;
}

static void DartFreeDmaCb(void *Ctx, void *Va, size_t Size)
{
    /* Deliberately retained until reboot when PMP is active (no DMA UAF). */
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(Va);
    UNREFERENCED_PARAMETER(Size);
}

/* ASC / Mailbox callbacks */
static uint32_t AscCpuRead32Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Asc, Offset);
}

static void AscCpuWrite32Cb(void *Ctx, uint32_t Offset, uint32_t Value)
{
    MmioWrite32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Asc, Offset, Value);
}

static uint32_t MboxRead32Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Mbox, Offset);
}

static uint64_t MboxRead64Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead64(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Mbox, Offset);
}

static void MboxWrite64Cb(void *Ctx, uint32_t Offset, uint64_t Value)
{
    MmioWrite64(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Mbox, Offset, Value);
}

static void MboxReadPairCb(void *Ctx, uint32_t Offset, uint64_t *Lo, uint64_t *Hi)
{
    PAPPLE_PMP_DEVICE_CONTEXT c = (PAPPLE_PMP_DEVICE_CONTEXT)Ctx;
    *Lo = MmioRead64(&c->Mbox, Offset);
    *Hi = MmioRead64(&c->Mbox, Offset + 8u);
}

static void MboxWritePairCb(void *Ctx, uint32_t Offset, uint64_t Lo, uint64_t Hi)
{
    PAPPLE_PMP_DEVICE_CONTEXT c = (PAPPLE_PMP_DEVICE_CONTEXT)Ctx;
    MmioWrite64(&c->Mbox, Offset, Lo);
    MmioWrite64(&c->Mbox, Offset + 8u, Hi);
}

/* RTKit shared buffer allocator (backed by PMP DART) */
static int RtkitAllocSharedCb(void *Ctx, uint8_t Endpoint, size_t Size,
                              struct ntasi_rtkit_shared_buffer *Buf)
{
    PAPPLE_PMP_DEVICE_CONTEXT c = (PAPPLE_PMP_DEVICE_CONTEXT)Ctx;
    void *va = NULL;
    uint64_t dva = 0;
    int rc;

    UNREFERENCED_PARAMETER(Endpoint);
    if (Size == 0u)
        Size = 0x4000u;
    rc = apple_pmp_dart_alloc_buffer(&c->Dart, Size, &va, &dva);
    if (rc != APPLE_PMP_DART_OK)
        return -1;
    Buf->cpu_address = va;
    Buf->device_address = dva;
    Buf->size = Size;
    return 0;
}

static void RtkitReleaseSharedCb(void *Ctx, uint8_t Endpoint,
                                 struct ntasi_rtkit_shared_buffer *Buf)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(Endpoint);
    UNREFERENCED_PARAMETER(Buf);
}

static void RtkitCrashedCb(void *Ctx, const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    PAPPLE_PMP_DEVICE_CONTEXT c = (PAPPLE_PMP_DEVICE_CONTEXT)Ctx;

    UNREFERENCED_PARAMETER(Crashlog);
    c->Crashed = TRUE;
    apple_pmp_report_mark_crashed(&c->Report);
    PMP_LOG(DPFLTR_ERROR_LEVEL, "PMP RTKit crashed!\n");
}

static void RtkitPollIdleCb(void *Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
    KeStallExecutionProcessor(1u);
}

/* PTD SRAM I/O callbacks */
static uint32_t PtdRead32Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Ptd, Offset);
}

static uint64_t PtdRead64Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead64(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Ptd, Offset);
}

static void PtdWrite64Cb(void *Ctx, uint32_t Offset, uint64_t Value)
{
    MmioWrite64(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Ptd, Offset, Value);
}

/* -------------------------------------------------------------------------- */
/* ACPI method evaluation (PMPB / PMPH / PMPL) & Registry Telemetry           */
/* -------------------------------------------------------------------------- */

static NTSTATUS EvalAcpiIntegerMethod(WDFDEVICE Device, const char Name[4], UINT32 *Out)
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

static VOID WriteRegDword(HANDLE Key, PCWSTR Name, ULONG Val)
{
    UNICODE_STRING uName;
    RtlInitUnicodeString(&uName, Name);
    (VOID)ZwSetValueKey(Key, &uName, 0, REG_DWORD, &Val, sizeof(Val));
}

static VOID WriteRegQword(HANDLE Key, PCWSTR Name, ULONGLONG Val)
{
    UNICODE_STRING uName;
    RtlInitUnicodeString(&uName, Name);
    (VOID)ZwSetValueKey(Key, &uName, 0, REG_QWORD, &Val, sizeof(Val));
}

static VOID WriteRegAnsiAsSz(HANDLE Key, PCWSTR Name, const char *Ansi)
{
    WCHAR wbuf[64];
    ULONG i = 0;
    UNICODE_STRING uName;

    while (i < 63u && Ansi[i] != '\0') {
        wbuf[i] = (WCHAR)(UCHAR)Ansi[i];
        i++;
    }
    wbuf[i] = L'\0';
    RtlInitUnicodeString(&uName, Name);
    (VOID)ZwSetValueKey(Key, &uName, 0, REG_SZ, wbuf, (i + 1u) * sizeof(WCHAR));
}

static VOID StartPmpLocked(PAPPLE_PMP_DEVICE_CONTEXT ctx);

static VOID PersistTelemetry(PAPPLE_PMP_DEVICE_CONTEXT Ctx)
{
    UNICODE_STRING keyPath;
    OBJECT_ATTRIBUTES oa;
    HANDLE key = NULL;
    ULONG disp = 0;
    uint32_t dartErr = 0;
    uint64_t dartAddr = 0;

    RtlInitUnicodeString(
        &keyPath,
        L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\ApplePmp\\Telemetry");
    InitializeObjectAttributes(&oa, &keyPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateKey(&key, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_VOLATILE, &disp)))
        return;

    (void)apple_pmp_dart_read_fault(&Ctx->Dart, &dartErr, &dartAddr);

    WriteRegDword(key, L"ChipId", Ctx->Handoff ? Ctx->Handoff->ChipId : 0u);
    WriteRegDword(key, L"BoardId", Ctx->Handoff ? Ctx->Handoff->BoardId : 0u);
    WriteRegDword(key, L"DramVendorId", Ctx->Handoff ? Ctx->Handoff->DramVendorId : 0u);
    WriteRegDword(key, L"Running", Ctx->Running ? 1u : 0u);
    WriteRegDword(key, L"Ready", Ctx->Ready ? 1u : 0u);
    WriteRegDword(key, L"Crashed", Ctx->Crashed ? 1u : 0u);
    WriteRegDword(key, L"RetiredAtProbe", Ctx->RetiredAtProbe ? 1u : 0u);
    WriteRegDword(key, L"RtkitBootStep", Ctx->Rtkit.boot_step);
    WriteRegDword(key, L"RtkitBootStatus", (ULONG)Ctx->RtkitBootStatus);
    WriteRegDword(key, L"LastError", (ULONG)Ctx->LastError);
    WriteRegDword(key, L"BootargsPatched", Ctx->BootargsRes.patched_count);
    WriteRegDword(key, L"BootargsTlvCount", Ctx->BootargsRes.tlv_count);
    WriteRegDword(key, L"HandoffFlags", Ctx->Handoff ? Ctx->Handoff->Flags : 0u);
    WriteRegDword(key, L"RpcCount", Ctx->Proto.rpc_count);
    WriteRegDword(key, L"IoregCount", Ctx->Proto.ioreg_count);
    WriteRegDword(key, L"IoregTotalSeen", Ctx->Proto.ioreg_total_seen);
    WriteRegDword(key, L"IoregMatchedProp", Ctx->Proto.ioreg_matched_prop);
    WriteRegDword(key, L"IoregMissCount", Ctx->Proto.ioreg_miss_count);
    WriteRegDword(key, L"IoregOversizedCount", Ctx->Proto.ioreg_oversized_count);
    WriteRegDword(key, L"IoregOverflow", Ctx->Proto.ioreg_overflow);
    WriteRegDword(key, L"UpdateIoregCount", Ctx->Proto.update_ioreg_count);
    WriteRegDword(key, L"UpdateIoregNonZero", Ctx->Proto.update_ioreg_nonzero);
    {
        char tlvBuf[80];
        ULONG pos = 0u;
        for (ULONG k = 0u; k < Ctx->BootargsRes.tlv_key_count && pos + 5u < sizeof(tlvBuf); k++) {
            uint32_t v = Ctx->BootargsRes.tlv_keys[k];
            if (k > 0u) tlvBuf[pos++] = ' ';
            tlvBuf[pos++] = (char)((v >> 24) & 0xFFu);
            tlvBuf[pos++] = (char)((v >> 16) & 0xFFu);
            tlvBuf[pos++] = (char)((v >> 8) & 0xFFu);
            tlvBuf[pos++] = (char)(v & 0xFFu);
        }
        tlvBuf[pos] = '\0';
        WriteRegAnsiAsSz(key, L"BootargsTlvKeys", tlvBuf);
    }
    for (ULONG m = 0u; m < Ctx->Proto.ioreg_miss_count && m < 8u; m++) {
        WCHAR mname[16];
        mname[0] = L'I'; mname[1] = L'o'; mname[2] = L'r'; mname[3] = L'e';
        mname[4] = L'g'; mname[5] = L'M'; mname[6] = L'i'; mname[7] = L's';
        mname[8] = L's'; mname[9] = (WCHAR)(L'0' + m); mname[10] = L'\0';
        WriteRegAnsiAsSz(key, mname, Ctx->Proto.ioreg_misses[m]);
    }
    WriteRegDword(key, L"McSupported", Ctx->Report.mc_supported ? 1u : 0u);
    WriteRegDword(key, L"McInitialized", Ctx->Report.mc_initialized ? 1u : 0u);
    WriteRegDword(key, L"McDynamicMask", Ctx->Report.mc_dynamic_group_mask);
    WriteRegQword(key, L"McCmdAck", Ctx->Report.last_mc_cmd_ack);
    if (Ctx->Report.mc_supported) {
        WriteRegQword(key, L"McGranted0", Ctx->Report.last_mc_granted[0]);
        WriteRegQword(key, L"McGranted1", Ctx->Report.last_mc_granted[1]);
        WriteRegQword(key, L"McGranted2", Ctx->Report.last_mc_granted[2]);
        WriteRegQword(key, L"McGranted3", Ctx->Report.last_mc_granted[3]);
        WriteRegQword(key, L"McGranted4", Ctx->Report.last_mc_granted[4]);
        WriteRegQword(key, L"McGranted5", Ctx->Report.last_mc_granted[5]);
        WriteRegQword(key, L"McGranted6", Ctx->Report.last_mc_granted[6]);
        WriteRegQword(key, L"McGranted7", Ctx->Report.last_mc_granted[7]);
    }
    WriteRegDword(key, L"MallocLive", Ctx->Proto.pmp_malloc_live);
    WriteRegDword(key, L"MallocBytes", (ULONG)Ctx->Proto.pmp_malloc_bytes);
    WriteRegDword(key, L"AgxFound", Ctx->Report.agx_found ? 1u : 0u);
    WriteRegDword(key, L"AgxBit", Ctx->Report.agx_bit);
    WriteRegDword(key, L"AgxId", Ctx->Report.agx_id);
    WriteRegDword(key, L"AgxEnabled", Ctx->Report.agx_enabled ? 1u : 0u);
    WriteRegDword(key, L"AgxHasDvfs", Ctx->Report.agx_has_dvfs ? 1u : 0u);
    WriteRegDword(key, L"AgxDvfsEntry", Ctx->Report.agx_dvfs_entry);
    WriteRegDword(key, L"AgxC21Domain", Ctx->Report.agx_c21_domain);
    WriteRegDword(key, L"AgxC22Domain", Ctx->Report.agx_c22_domain);
    WriteRegDword(key, L"AfrDomainId", Ctx->Report.afr_domain_id);
    WriteRegDword(key, L"AfrMaxState", Ctx->Report.afr_max_state);
    WriteRegQword(key, L"AgxDvfsWord", Ctx->Report.agx_dvfs_word);
    WriteRegDword(key, L"DispBit", Ctx->Report.disp_found ? Ctx->Report.disp_bit : 0xFFFFFFFFu);
    WriteRegDword(key, L"DispHasDvfs", Ctx->Report.disp_has_dvfs ? 1u : 0u);
    WriteRegDword(key, L"DispDvfsEntry", Ctx->Report.disp_dvfs_entry);
    WriteRegDword(key, L"DispDefDomain", Ctx->Report.disp_def_domain);
    WriteRegDword(key, L"DispDefMax", Ctx->Report.disp_def_max);
    WriteRegQword(key, L"DispDvfsWord", Ctx->Report.disp_dvfs_word);
    WriteRegDword(key, L"DispExtCount", Ctx->Report.dispext_count);
    if (Ctx->Report.dispext_count > 0u) {
        WriteRegDword(key, L"DispExtBit0", Ctx->Report.dispext[0].bit);
        WriteRegDword(key, L"DispExtDvfsEntry0", Ctx->Report.dispext[0].dvfs_entry);
        WriteRegDword(key, L"DispExtDefDomain0", Ctx->Report.dispext[0].def_domain);
        WriteRegDword(key, L"DispExtDefMax0", Ctx->Report.dispext[0].def_max);
        WriteRegQword(key, L"DispExtDvfsWord0", Ctx->Report.dispext[0].dvfs_word);
    }
    if (Ctx->Report.dispext_count > 1u) {
        WriteRegDword(key, L"DispExtBit1", Ctx->Report.dispext[1].bit);
        WriteRegDword(key, L"DispExtDvfsEntry1", Ctx->Report.dispext[1].dvfs_entry);
        WriteRegDword(key, L"DispExtDefDomain1", Ctx->Report.dispext[1].def_domain);
        WriteRegDword(key, L"DispExtDefMax1", Ctx->Report.dispext[1].def_max);
        WriteRegQword(key, L"DispExtDvfsWord1", Ctx->Report.dispext[1].dvfs_word);
    }
    WriteRegDword(key, L"AnsBit", Ctx->Report.ans_found ? Ctx->Report.ans_bit : 0xFFFFFFFFu);
    WriteRegDword(key, L"BootDevsPreseeded", Ctx->Report.boot_devs_preseeded ? 1u : 0u);
    WriteRegDword(key, L"BootDevsClaimed", Ctx->Report.boot_devs_claimed ? 1u : 0u);
    WriteRegDword(key, L"FloorSupported", Ctx->Report.floor_supported ? 1u : 0u);
    WriteRegDword(key, L"FloorAdmitted", Ctx->Report.floor_admitted ? 1u : 0u);
    WriteRegDword(key, L"FloorRaised", Ctx->Report.floor_raised ? 1u : 0u);
    WriteRegDword(key, L"FloorFaulted", Ctx->Report.floor_faulted ? 1u : 0u);
    WriteRegDword(key, L"FloorConfirmCount", Ctx->Report.floor_confirm_count);
    WriteRegDword(key, L"FloorClass21", Ctx->Report.floor_c21);
    WriteRegDword(key, L"FloorClass25", Ctx->Report.floor_c25);
    WriteRegDword(key, L"GpuBusy", Ctx->Report.gpu_busy ? 1u : 0u);
    WriteRegDword(key, L"DartLocked", Ctx->Dart.locked ? 1u : 0u);
    WriteRegDword(key, L"DartFourLevel", Ctx->Dart.four_level ? 1u : 0u);
    WriteRegDword(key, L"DartParams3", Ctx->Dart.hw_params3);
    WriteRegDword(key, L"DartProtect", Ctx->Dart.hw_protect);
    WriteRegDword(key, L"DartTcr", Ctx->Dart.hw_tcr);
    WriteRegDword(key, L"DartTtbr", Ctx->Dart.hw_ttbr);
    WriteRegQword(key, L"DartRootPa", Ctx->Dart.root_pa[0]);
    WriteRegQword(key, L"DartDvaBase", Ctx->Dart.dva_base);
    WriteRegDword(key, L"DartFaultReg", dartErr);
    WriteRegQword(key, L"DartFaultAddr", dartAddr);
    WriteRegQword(key, L"PmpStatusWord", Ctx->Report.last_status_word);
    WriteRegQword(key, L"DvfsState0", Ctx->Report.last_dvfs_state0);
    WriteRegQword(key, L"DvfsState1", Ctx->Report.last_dvfs_state[1]);
    WriteRegQword(key, L"DvfsState2", Ctx->Report.last_dvfs_state[2]);
    WriteRegQword(key, L"DvfsState3", Ctx->Report.last_dvfs_state[3]);
    WriteRegQword(key, L"PsReqWord", Ctx->Report.last_ps_req);
    WriteRegQword(key, L"PsAckWord", Ctx->Report.last_ps_ack);
    WriteRegQword(key, L"FloorDesiredWord", Ctx->Report.floor_desired_word);
    WriteRegQword(key, L"FastDieCe0", Ctx->Report.last_fast_die[0]);
    WriteRegQword(key, L"FastDieCe1", Ctx->Report.last_fast_die[1]);
    WriteRegQword(key, L"FastDieCe2", Ctx->Report.last_fast_die[2]);
    WriteRegQword(key, L"PtdPmpToGfx", Ctx->Report.last_pmp_to_gfx);
    WriteRegQword(key, L"PtdSocDevBwr0", Ctx->Report.last_soc_bwr[0]);
    WriteRegQword(key, L"PtdSocDevBwr1", Ctx->Report.last_soc_bwr[1]);
    WriteRegQword(key, L"PtdSocDevBwr2", Ctx->Report.last_soc_bwr[2]);
    WriteRegQword(key, L"PtdSocDevBwr3", Ctx->Report.last_soc_bwr[3]);
    ZwClose(key);
}

static VOID ServiceRtkitMessagesLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx, uint32_t MaxBurst)
{
    uint32_t i;

    if (!Ctx->Running || Ctx->Crashed)
        return;

    for (i = 0; i < MaxBurst; i++) {
        struct ntasi_asc_message app_msg;
        int svc = ntasi_rtkit_runtime_service(&Ctx->Rtkit, &app_msg);
        if (svc == NTASI_RTKIT_RUNTIME_NO_MESSAGE)
            break;
        if (svc == NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
            if (app_msg.endpoint == APPLE_PMP_APP_ENDPOINT) {
                int hrc = apple_pmp_protocol_handle_ep20(&Ctx->Proto, app_msg.payload);
                if (hrc != 0)
                    Ctx->LastError = hrc;
            }
            continue;
        }
        if (svc < 0) {
            Ctx->LastError = svc;
            if (svc == NTASI_RTKIT_RUNTIME_ERR_CRASHED) {
                Ctx->Crashed = TRUE;
                apple_pmp_report_mark_crashed(&Ctx->Report);
            }
            break;
        }
    }
}

static VOID FillStatusOutLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx, PAPPLE_PMP_STATUS_OUT Out)
{
    uint32_t dartErr = 0;
    uint64_t dartAddr = 0;

    RtlZeroMemory(Out, sizeof(*Out));
    apple_pmp_report_sample_telemetry(&Ctx->Report);
    (void)apple_pmp_dart_read_fault(&Ctx->Dart, &dartErr, &dartAddr);

    Out->Version = 1u;
    Out->ChipId = Ctx->Handoff ? Ctx->Handoff->ChipId : 0u;
    Out->BoardId = Ctx->Handoff ? Ctx->Handoff->BoardId : 0u;
    Out->DramVendorId = Ctx->Handoff ? Ctx->Handoff->DramVendorId : 0u;
    Out->Running = Ctx->Running ? 1u : 0u;
    Out->Ready = Ctx->Ready ? 1u : 0u;
    Out->Crashed = Ctx->Crashed ? 1u : 0u;
    Out->Retired = (Ctx->RetiredAtProbe || g_ApplePmpRetired != 0) ? 1u : 0u;
    Out->RtkitBootStep = Ctx->Rtkit.boot_step;
    Out->RtkitBootStatus = Ctx->RtkitBootStatus;
    Out->LastError = Ctx->LastError;
    Out->RpcCount = Ctx->Proto.rpc_count;
    Out->MallocLive = Ctx->Proto.pmp_malloc_live;
    Out->MallocBytes = (uint32_t)Ctx->Proto.pmp_malloc_bytes;
    Out->IoregCount = Ctx->Proto.ioreg_count;
    Out->AgxSupported = (Ctx->Report.agx_found &&
                         Ctx->Profile && Ctx->Profile->agx_mode != APPLE_PMP_AGX_NONE) ? 1u : 0u;
    Out->AgxEnabled = Ctx->Report.agx_enabled ? 1u : 0u;
    Out->AgxBit = Ctx->Report.agx_bit;
    Out->AgxId = Ctx->Report.agx_id;
    Out->FloorSupported = Ctx->Report.floor_supported ? 1u : 0u;
    Out->FloorRaised = Ctx->Report.floor_raised ? 1u : 0u;
    Out->FloorFaulted = Ctx->Report.floor_faulted ? 1u : 0u;
    Out->FloorOverride = Ctx->Report.floor_override;
    Out->FloorClass21 = Ctx->Report.floor_c21;
    Out->FloorClass25 = Ctx->Report.floor_c25;
    Out->FloorConfirmCount = Ctx->Report.floor_confirm_count;
    Out->GpuBusy = Ctx->Report.gpu_busy ? 1u : 0u;
    Out->DartFaultReg = dartErr;
    Out->DartFaultAddr = dartAddr;
    Out->PmpStatusWord = Ctx->Report.last_status_word;
    Out->DvfsState0 = Ctx->Report.last_dvfs_state0;
    Out->PsReqWord = Ctx->Report.last_ps_req;
    Out->PsAckWord = Ctx->Report.last_ps_ack;
    Out->FloorDesiredWord = Ctx->Report.floor_desired_word;
    Out->FastDieCe[0] = Ctx->Report.last_fast_die[0];
    Out->FastDieCe[1] = Ctx->Report.last_fast_die[1];
    Out->FastDieCe[2] = Ctx->Report.last_fast_die[2];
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

    WDF_DRIVER_CONFIG_INIT(&config, ApplePmpEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
ApplePmpEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_IO_QUEUE_CONFIG queueCfg;
    WDF_OBJECT_ATTRIBUTES queueAttr;
    WDF_TIMER_CONFIG timerCfg;
    WDF_OBJECT_ATTRIBUTES timerAttr;
    WDF_WORKITEM_CONFIG workCfg;
    WDF_OBJECT_ATTRIBUTES workAttr;
    PAPPLE_PMP_DEVICE_CONTEXT ctx;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = ApplePmpEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = ApplePmpEvtReleaseHardware;
    pnp.EvtDeviceD0Entry = ApplePmpEvtD0Entry;
    pnp.EvtDeviceD0Exit = ApplePmpEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, APPLE_PMP_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(status))
        return status;

    ctx = ApplePmpGetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;
    ctx->Stopping = 1; /* Reject requests until D0Entry owns the lock. */

    status = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &ctx->Lock);
    if (!NT_SUCCESS(status))
        return status;

    /* 30 ms periodic timer queues a PASSIVE_LEVEL WDFWORKITEM (KMDF disallows
     * WdfExecutionLevelPassive on periodic timers). */
    WDF_WORKITEM_CONFIG_INIT(&workCfg, ApplePmpEvtPollWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&workAttr);
    workAttr.ParentObject = device;
    status = WdfWorkItemCreate(&workCfg, &workAttr, &ctx->PollWorkItem);
    if (!NT_SUCCESS(status))
        return status;

    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerCfg, ApplePmpEvtPollTimer, 30u);
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttr);
    timerAttr.ParentObject = device;
    status = WdfTimerCreate(&timerCfg, &timerAttr, &ctx->PollTimer);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_APPLE_PMP, NULL);
    if (!NT_SUCCESS(status))
        return status;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueCfg, WdfIoQueueDispatchSequential);
    /* Non-power-managed so peer drivers tearing down in D3 never deadlock waiting
     * on a paused queue if ApplePmp enters D0Exit first during shutdown. */
    queueCfg.PowerManaged = WdfFalse;
    queueCfg.EvtIoDeviceControl = ApplePmpEvtIoDeviceControl;
    /* The IOCTL paths take an indefinite wait lock. Keep the periodic timer
     * at its existing execution level by setting this only on the queue. */
    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttr);
    queueAttr.ExecutionLevel = WdfExecutionLevelPassive;
    return WdfIoQueueCreate(device, &queueCfg, &queueAttr, WDF_NO_HANDLE);
}

NTSTATUS
ApplePmpEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(Device);
    UINT32 lo = 0, hi = 0, sz = 0;
    PHYSICAL_ADDRESS hpa;
    PVOID mapped;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    status = EvalAcpiIntegerMethod(Device, "PMPB", &lo);
    if (!NT_SUCCESS(status))
        return status;
    status = EvalAcpiIntegerMethod(Device, "PMPH", &hi);
    if (!NT_SUCCESS(status))
        return status;
    status = EvalAcpiIntegerMethod(Device, "PMPL", &sz);
    if (!NT_SUCCESS(status))
        return status;

    ctx->HandoffPhys = ((UINT64)hi << 32) | (UINT64)lo;
    ctx->HandoffSize = sz;
    if (ctx->HandoffPhys == 0u || sz < sizeof(AURA_PMP_HANDOFF_HEADER) ||
        sz > AURA_PMP_HANDOFF_ALLOC_BYTES)
        return STATUS_INVALID_DEVICE_STATE;

    hpa.QuadPart = (LONGLONG)ctx->HandoffPhys;
    mapped = MmMapIoSpaceEx(hpa, sz, PAGE_READWRITE);
    if (mapped == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    if (!AuraPmpValidateHandoff(mapped, sz)) {
        MmUnmapIoSpace(mapped, sz);
        PMP_LOG(DPFLTR_ERROR_LEVEL, "PMPH handoff CRC/validation failed at 0x%llx\n",
                ctx->HandoffPhys);
        return STATUS_DATA_ERROR;
    }

    ctx->HandoffCopy = ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        ((const AURA_PMP_HANDOFF_HEADER *)mapped)->TotalSize,
        PMP_POOL_TAG);
    if (ctx->HandoffCopy == NULL) {
        MmUnmapIoSpace(mapped, sz);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlCopyMemory(ctx->HandoffCopy, mapped,
                  ((const AURA_PMP_HANDOFF_HEADER *)mapped)->TotalSize);
    MmUnmapIoSpace(mapped, sz);
    ctx->Handoff = (AURA_PMP_HANDOFF_HEADER *)ctx->HandoffCopy;
    ctx->Profile = apple_pmp_lookup_profile(ctx->Handoff->ChipId);

    status = MapMmioWindow(ctx->Handoff->AscBase, ctx->Handoff->AscSize, &ctx->Asc);
    if (!NT_SUCCESS(status))
        goto Fail;
    status = MapMmioWindow(ctx->Handoff->MboxBase, ctx->Handoff->MboxSize, &ctx->Mbox);
    if (!NT_SUCCESS(status))
        goto Fail;
    status = MapMmioWindow(ctx->Handoff->SramBase, ctx->Handoff->SramSize, &ctx->Sram);
    if (!NT_SUCCESS(status))
        goto Fail;

    if ((ctx->Handoff->Flags & AURA_PMP_FLAG_HAS_PTD) != 0u &&
        ctx->Handoff->PtdBase != 0u && ctx->Handoff->PtdSize >= 0x20000u) {
        status = MapMmioWindow(ctx->Handoff->PtdBase, ctx->Handoff->PtdSize, &ctx->Ptd);
        if (!NT_SUCCESS(status))
            goto Fail;
    }

    if ((ctx->Handoff->Flags & AURA_PMP_FLAG_HAS_DART) != 0u &&
        ctx->Handoff->DartBase != 0u && ctx->Handoff->DartSize >= 0x4000u) {
        status = MapMmioWindow(ctx->Handoff->DartBase, ctx->Handoff->DartSize, &ctx->DartMmio);
        if (!NT_SUCCESS(status))
            goto Fail;
    }

    if (ctx->DisplayStateHandle == NULL) {
        NTSTATUS pwrSt = PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(Device),
            &kGuidConsoleDisplayState,
            ApplePmpDisplayStateCallback,
            ctx,
            &ctx->DisplayStateHandle);
        if (!NT_SUCCESS(pwrSt)) {
            PMP_LOG(DPFLTR_WARNING_LEVEL,
                    "PoRegisterPowerSettingCallback(DISPLAY_STATE) failed 0x%x\n", pwrSt);
            ctx->DisplayStateHandle = NULL;
        }
    }

    PMP_LOG(DPFLTR_INFO_LEVEL,
            "Prepared chip=0x%x (%s) bdid=%u dvid=%u props=%u asc=0x%llx sram=0x%llx ptd=0x%llx dart=0x%llx\n",
            ctx->Handoff->ChipId, ctx->Profile->name, ctx->Handoff->BoardId,
            ctx->Handoff->DramVendorId, ctx->Handoff->PropCount,
            ctx->Handoff->AscBase, ctx->Handoff->SramBase,
            ctx->Handoff->PtdBase, ctx->Handoff->DartBase);
    return STATUS_SUCCESS;

Fail:
    if (ctx->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(ctx->DisplayStateHandle);
        ctx->DisplayStateHandle = NULL;
    }
    UnmapMmioWindow(&ctx->DartMmio);
    UnmapMmioWindow(&ctx->Ptd);
    UnmapMmioWindow(&ctx->Sram);
    UnmapMmioWindow(&ctx->Mbox);
    UnmapMmioWindow(&ctx->Asc);
    if (ctx->HandoffCopy != NULL) {
        ExFreePoolWithTag(ctx->HandoffCopy, PMP_POOL_TAG);
        ctx->HandoffCopy = NULL;
        ctx->Handoff = NULL;
    }
    return status;
}

NTSTATUS
ApplePmpEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    InterlockedExchange(&ctx->Stopping, 1);
    if (ctx->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(ctx->DisplayStateHandle);
        ctx->DisplayStateHandle = NULL;
    }
    WdfTimerStop(ctx->PollTimer, TRUE);
    WdfWorkItemFlush(ctx->PollWorkItem);
    UnmapMmioWindow(&ctx->DartMmio);
    UnmapMmioWindow(&ctx->Ptd);
    UnmapMmioWindow(&ctx->Sram);
    UnmapMmioWindow(&ctx->Mbox);
    UnmapMmioWindow(&ctx->Asc);
    if (ctx->HandoffCopy != NULL) {
        ExFreePoolWithTag(ctx->HandoffCopy, PMP_POOL_TAG);
        ctx->HandoffCopy = NULL;
        ctx->Handoff = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
ApplePmpEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(Device);
    struct apple_pmp_ptd_ops ptdOps = { ctx, PtdRead32Cb, PtdRead64Cb, PtdWrite64Cb, DelayUsCb };
    struct apple_pmp_sram_io sramIo = { ctx, SramRead32Cb, SramReadBytesCb, SramWriteBytesCb };
    struct apple_pmp_dart_ops dartOps = {
        ctx, DartRead32Cb, DartWrite32Cb, BarrierCb, DelayUsCb,
        DartAllocDmaCb, DartFreeDmaCb, DartMapPhysCb, DartUnmapPhysCb
    };
    struct ntasi_asc_ops ascOps = {
        .cpu_read32 = AscCpuRead32Cb,
        .cpu_write32 = AscCpuWrite32Cb,
        .mailbox_read32 = MboxRead32Cb,
        .mailbox_read64 = MboxRead64Cb,
        .mailbox_write64 = MboxWrite64Cb,
        .mailbox_read_pair = MboxReadPairCb,
        .mailbox_write_pair = MboxWritePairCb,
        .dma_read_barrier = BarrierCb,
        .dma_write_barrier = BarrierCb,
    };
    struct ntasi_rtkit_runtime_ops rtkitOps = {
        .allocate_shared = RtkitAllocSharedCb,
        .release_shared = RtkitReleaseSharedCb,
        .crashed = RtkitCrashedCb,
        .poll_idle = RtkitPollIdleCb,
    };
    uint32_t ascCtl;
    int rc;

    WdfWaitLockAcquire(ctx->Lock, NULL);
    InterlockedExchange(&ctx->Stopping, 0);

    /*
     * Distinguish D3 sleep/hibernation resume from PnP stop/restart retirement:
     * - If PMP was suspended for WdfPowerDeviceD3 (not D3Final) and is NOT retired:
     *   * Warm S0ix (ASC START still set): keep existing DART/RTKit/Report live.
     *   * Cold S4 (ASC START clear): reset runtime flags and re-run cold PMP boot.
     */
    if (PreviousState == WdfPowerDeviceD3 && ctx->Suspended &&
        InterlockedCompareExchange(&g_ApplePmpRetired, 0, 0) == 0) {
        ctx->Suspended = FALSE;
        ascCtl = MmioRead32(&ctx->Asc, NTASI_ASC_CPU_CONTROL);
        if ((ascCtl & NTASI_ASC_CPU_CONTROL_START) != 0u &&
            ctx->Running && !ctx->Crashed) {
            ServiceRtkitMessagesLocked(ctx, 32u);
            apple_pmp_report_sample_telemetry(&ctx->Report);
            PersistTelemetry(ctx);
            PMP_LOG(DPFLTR_INFO_LEVEL,
                    "D0Entry warm resume from D3: ASC live (ctl=0x%x) ready=%u\n",
                    ascCtl, ctx->Ready ? 1u : 0u);
            WdfWaitLockRelease(ctx->Lock);
            if (ctx->Running && InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) == 0)
                WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(30));
            return STATUS_SUCCESS;
        }
        if ((ascCtl & NTASI_ASC_CPU_CONTROL_START) == 0u) {
            PMP_LOG(DPFLTR_INFO_LEVEL,
                    "D0Entry cold resume from D3 (S4): ASC reset (ctl=0x%x), re-booting PMP\n",
                    ascCtl);
            ctx->Started = FALSE;
            ctx->Running = FALSE;
            ctx->Ready = FALSE;
            ctx->Crashed = FALSE;
            ctx->RetiredAtProbe = FALSE;
            ctx->RtkitBootStatus = 0;
            ctx->LastError = 0;
            RtlZeroMemory(&ctx->Dart, sizeof(ctx->Dart));
            RtlZeroMemory(&ctx->AscTransport, sizeof(ctx->AscTransport));
            RtlZeroMemory(&ctx->Rtkit, sizeof(ctx->Rtkit));
            RtlZeroMemory(&ctx->Proto, sizeof(ctx->Proto));
        }
    }

    /* Always parse PTD report metadata first (read-only until PMP is ready). */
    apple_pmp_report_init(&ctx->Report, &ptdOps, ctx->Profile, ctx->Handoff, ctx->HandoffCopy);

    /* Fail-closed guard: never touch SRAM/DART/RTKit if ASC is already running or retired. */
    ascCtl = MmioRead32(&ctx->Asc, NTASI_ASC_CPU_CONTROL);
    if ((ascCtl & NTASI_ASC_CPU_CONTROL_START) != 0u ||
        InterlockedCompareExchange(&g_ApplePmpRetired, 0, 0) != 0) {
        ctx->RetiredAtProbe = TRUE;
        ctx->LastError = -16; /* -EBUSY / already running */
        apple_pmp_report_sample_telemetry(&ctx->Report);
        PMP_LOG(DPFLTR_WARNING_LEVEL,
                "ASC already running (ctl=0x%x) or retired; staying fail-closed\n", ascCtl);
        PersistTelemetry(ctx);
        WdfWaitLockRelease(ctx->Lock);
        return STATUS_SUCCESS;
    }

    /* 1. Two-pass atomic SRAM bootargs patching (PMPv2). */
    if (!ctx->Profile->pmp_v1) {
        struct apple_pmp_bootargs_scratch *scratch =
            ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*scratch), PMP_POOL_TAG);

        rc = apple_pmp_patch_bootargs(&sramIo,
                                      ctx->Sram.Length,
                                      ctx->Handoff,
                                      ctx->HandoffCopy,
                                      ctx->Profile->check_uuid,
                                      scratch,
                                      &ctx->BootargsRes);
        if (scratch != NULL)
            ExFreePoolWithTag(scratch, PMP_POOL_TAG);
        if (rc != APPLE_PMP_BOOTARGS_OK) {
            ctx->LastError = rc;
            PMP_LOG(DPFLTR_ERROR_LEVEL, "SRAM bootargs patch failed rc=%d\n", rc);
            PersistTelemetry(ctx);
            WdfWaitLockRelease(ctx->Lock);
            return STATUS_SUCCESS; /* Fail-closed without breaking boot */
        }
    }

    /* 2. Universal DART initialization (T8020 / T6000 / T8110 3/4-level). */
    if (ctx->DartMmio.Base != NULL && ctx->Handoff->DartType != AURA_PMP_DART_NONE) {
        rc = apple_pmp_dart_init(&ctx->Dart,
                                 &dartOps,
                                 ctx->Handoff->DartType,
                                 ctx->Handoff->DartSid,
                                 ctx->Profile->dma_bits,
                                 (ctx->Handoff->Flags & AURA_PMP_FLAG_HAS_DART_VM) ? ctx->Handoff->DartVmBase : 0u,
                                 ctx->Handoff->DartVmSize);
        if (rc != APPLE_PMP_DART_OK) {
            ctx->LastError = rc;
            PMP_LOG(DPFLTR_ERROR_LEVEL, "DART init failed type=%u sid=%u rc=%d\n",
                    ctx->Handoff->DartType, ctx->Handoff->DartSid, rc);
            PersistTelemetry(ctx);
            WdfWaitLockRelease(ctx->Lock);
            return STATUS_SUCCESS;
        }
    }

    /* 3. Initialize ASC transport & RTKit runtime. */
    rc = ntasi_asc_init_variant(
        &ctx->AscTransport,
        &ascOps,
        ((ctx->Handoff->Flags & AURA_PMP_FLAG_ASCWRAP_V8) != 0u) ? &ntasi_asc_hw_v8 : &ntasi_asc_hw_v4,
        ctx,
        100000u);
    if (rc != NTASI_ASC_OK) {
        ctx->LastError = rc;
        PersistTelemetry(ctx);
        WdfWaitLockRelease(ctx->Lock);
        return STATUS_SUCCESS;
    }

    rc = ntasi_rtkit_runtime_init(&ctx->Rtkit, &ctx->AscTransport, &rtkitOps, ctx, 500000u);
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        ctx->LastError = rc;
        PersistTelemetry(ctx);
        WdfWaitLockRelease(ctx->Lock);
        return STATUS_SUCCESS;
    }

    ctx->Rtkit.compat_flags =
        NTASI_RTKIT_COMPAT_LINUX_BUFFERS |
        NTASI_RTKIT_COMPAT_OSLOG_SILENT |
        NTASI_RTKIT_COMPAT_TOLERATE_SYSTEM |
        NTASI_RTKIT_COMPAT_ASCENDING_STARTEP |
        NTASI_RTKIT_COMPAT_SKIP_AP_POWER_WAIT;
    if (ctx->Profile->ep7_coreanalytics)
        ctx->Rtkit.compat_flags |= NTASI_RTKIT_COMPAT_COREANALYTICS;

    apple_pmp_protocol_init(&ctx->Proto, ctx->Profile, ctx->Handoff,
                            ctx->HandoffCopy, &ctx->Dart, &ctx->Rtkit);

    StartPmpLocked(ctx);
    WdfWaitLockRelease(ctx->Lock);

    if (ctx->Running && InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) == 0)
        WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(30));
    return STATUS_SUCCESS;
}

static VOID StartPmpLocked(PAPPLE_PMP_DEVICE_CONTEXT ctx)
{
    int rc;

    if (ctx->Started || ctx->RetiredAtProbe)
        return;

    /* Seed active boot devices (DISPINT/DISP + ANS) and display DVFS floor in
     * PTD BEFORE releasing PMP ASC CPU so PMP never drops DISP_INT to VMIN. */
    apple_pmp_report_pre_seed_boot_devices(&ctx->Report);

    /* Point of no return: release ASC CPU and complete RTKit bring-up. */
    ctx->Started = TRUE;
    if (ctx->Profile->self_ack_start) {
        /* Try COLD first (self-ACKing 27.2+ FW); fallback to WAKE if HELLO didn't arrive. */
        ctx->Rtkit.boot_mode = NTASI_RTKIT_BOOT_MODE_COLD;
        ctx->Rtkit.poll_limit = 50000u; /* ~50 ms */
        rc = ntasi_rtkit_runtime_boot(&ctx->Rtkit);
        if (rc == NTASI_RTKIT_RUNTIME_ERR_TIMEOUT &&
            ctx->Rtkit.boot_step == NTASI_RTKIT_BOOT_STEP_WAIT_HELLO) {
            ctx->Rtkit.boot_mode = NTASI_RTKIT_BOOT_MODE_WAKE;
            ctx->Rtkit.poll_limit = 2000000u; /* ~2 s */
            rc = ntasi_rtkit_runtime_boot(&ctx->Rtkit);
        } else if (rc == NTASI_RTKIT_RUNTIME_ERR_TIMEOUT &&
                   ctx->Rtkit.boot_step == NTASI_RTKIT_BOOT_STEP_WAIT_IOP_POWER) {
            uint32_t extra;
            for (extra = 0; extra < 1500000u && ctx->Rtkit.iop_power != NTASI_RTKIT_POWER_ON; extra++) {
                int s = ntasi_rtkit_runtime_service(&ctx->Rtkit, NULL);
                if (s < 0) { rc = s; break; }
            }
            if (ctx->Rtkit.iop_power == NTASI_RTKIT_POWER_ON) {
                struct ntasi_asc_message apMsg = {
                    .payload = ntasi_rtkit_with_mgmt_type(NTASI_RTKIT_POWER_ON, 0x0Bu),
                    .endpoint = NTASI_RTKIT_EP_MGMT,
                };
                if (ntasi_asc_send(&ctx->AscTransport, &apMsg) == NTASI_ASC_OK) {
                    ctx->Rtkit.ap_power = NTASI_RTKIT_POWER_ON;
                    ctx->Rtkit.booted = TRUE;
                    ctx->Rtkit.boot_step = NTASI_RTKIT_BOOT_STEP_DONE;
                    rc = NTASI_RTKIT_RUNTIME_OK;
                }
            }
        }
    } else {
        ctx->Rtkit.boot_mode = NTASI_RTKIT_BOOT_MODE_M1N1;
        ctx->Rtkit.poll_limit = 2000000u;
        rc = ntasi_rtkit_runtime_boot(&ctx->Rtkit);
    }

    ctx->RtkitBootStatus = rc;
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        ctx->LastError = rc;
        PMP_LOG(DPFLTR_ERROR_LEVEL, "RTKit boot failed rc=%d step=%u rx_ep=%u rx=0x%llx\n",
                rc, ctx->Rtkit.boot_step, ctx->Rtkit.last_rx_endpoint, ctx->Rtkit.last_rx_payload);
        PersistTelemetry(ctx);
        return;
    }

    ctx->Running = TRUE;

    /* 4. Start application endpoint 0x20 and service boot RPCs until READY. */
    rc = ntasi_rtkit_runtime_start_endpoint(&ctx->Rtkit, APPLE_PMP_APP_ENDPOINT);
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        ctx->LastError = rc;
        PMP_LOG(DPFLTR_ERROR_LEVEL, "Start EP 0x20 failed rc=%d\n", rc);
        PersistTelemetry(ctx);
        return;
    }

    {
        uint32_t tick;
        uint32_t quiet = 0u;
        for (tick = 0; tick < 30000u && !ctx->Crashed; tick++) {
            uint32_t before = ctx->Rtkit.messages_received;
            ServiceRtkitMessagesLocked(ctx, 64u);
            if (ctx->Profile->pmp_v1) {
                if (ctx->Proto.v1_ready)
                    ctx->Ready = TRUE;
            } else if (apple_pmp_report_is_ready(&ctx->Report)) {
                ctx->Ready = TRUE;
            }
            if (ctx->Rtkit.messages_received == before) {
                quiet++;
                if (ctx->Ready && quiet >= 500u) /* 50 ms quiet after READY */
                    break;
                KeStallExecutionProcessor(100u);
            } else {
                quiet = 0u;
            }
        }
    }

    if (ctx->Ready) {
        apple_pmp_report_claim_boot_devices(&ctx->Report);
        if (ctx->Report.mc_supported && !ctx->Report.mc_initialized)
            (void)apple_pmp_report_init_mcache(&ctx->Report);
    }

    apple_pmp_report_sample_telemetry(&ctx->Report);
    PMP_LOG(DPFLTR_INFO_LEVEL,
            "PMP boot complete: chip=0x%x ready=%u rpcs=%u ioregs=%u status=0x%llx dvfs0=0x%llx agx_bit=%u\n",
            ctx->Handoff->ChipId, ctx->Ready ? 1u : 0u,
            ctx->Proto.rpc_count, ctx->Proto.ioreg_count,
            ctx->Report.last_status_word, ctx->Report.last_dvfs_state0,
            ctx->Report.agx_bit);

    PersistTelemetry(ctx);
}

NTSTATUS
ApplePmpEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(Device);

    InterlockedExchange(&ctx->Stopping, 1);
    WdfTimerStop(ctx->PollTimer, TRUE);
    WdfWorkItemFlush(ctx->PollWorkItem);
    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (TargetState == WdfPowerDeviceD3Final) {
        if (ctx->Started) {
            if (ctx->Running && ctx->Ready && !ctx->Crashed) {
                apple_pmp_report_shutdown(&ctx->Report, &ctx->Proto);
            }
            /* D0Entry reopens status IOCTLs even on a retired device.
             * Keep Started latched, but never service this transport again. */
            ctx->Running = FALSE;
            ctx->Ready = FALSE;
            ctx->Suspended = FALSE;
            InterlockedExchange(&g_ApplePmpRetired, 1);
        }
    } else {
        /* WdfPowerDeviceD3 (Modern Standby / S4): quiesce floor votes without
         * permanently retiring PMP so D0Entry can resume warm or cold-reboot. */
        if (ctx->Started && ctx->Running && !ctx->Crashed) {
            if (ctx->Ready) {
                if (WdfDeviceGetSystemPowerAction(Device) == PowerActionHibernate ||
                    WdfDeviceGetSystemPowerAction(Device) == PowerActionShutdownOff) {
                    apple_pmp_report_shutdown(&ctx->Report, &ctx->Proto);
                } else {
                    apple_pmp_report_quiesce_floors(&ctx->Report);
                }
            }
            ctx->Suspended = TRUE;
        }
    }
    WdfWaitLockRelease(ctx->Lock);
    return STATUS_SUCCESS;
}

VOID
ApplePmpEvtPollTimer(
    WDFTIMER Timer
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(device);

    if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0 ||
        InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) != 0)
        return;
    WdfWorkItemEnqueue(ctx->PollWorkItem);
}

VOID
ApplePmpEvtPollWorkItem(
    WDFWORKITEM WorkItem
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(device);

    if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0 ||
        InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) != 0)
        return;
    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0 ||
        InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) != 0) {
        WdfWaitLockRelease(ctx->Lock);
        return;
    }
    if (ctx->Running && !ctx->Crashed) {
        ServiceRtkitMessagesLocked(ctx, 32u);
        if (!ctx->Ready) {
            if (ctx->Profile->pmp_v1 ? ctx->Proto.v1_ready
                                     : apple_pmp_report_is_ready(&ctx->Report))
                ctx->Ready = TRUE;
        }
        if (ctx->Ready) {
            if (!ctx->Report.boot_devs_claimed)
                apple_pmp_report_claim_boot_devices(&ctx->Report);
            if (ctx->Report.mc_supported && !ctx->Report.mc_initialized &&
                ctx->Report.mc_init_attempts < 10u)
                (void)apple_pmp_report_init_mcache(&ctx->Report);
            apple_pmp_report_tick_30ms(&ctx->Report);
        }
    }
    ctx->TelemetryTickCount++;
    if ((ctx->TelemetryTickCount % 33u) == 0u) /* ~1 Hz registry snapshot */
        PersistTelemetry(ctx);
    WdfWaitLockRelease(ctx->Lock);
}

VOID
ApplePmpEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(device);
    size_t bytes = 0;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_POWERED_OFF, 0);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_APPLE_PMP_QUERY_STATUS: {
        PAPPLE_PMP_STATUS_OUT out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_POWERED_OFF;
            break;
        }
        ServiceRtkitMessagesLocked(ctx, 32u);
        FillStatusOutLocked(ctx, out);
        PersistTelemetry(ctx);
        WdfWaitLockRelease(ctx->Lock);
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_PMP_AGX_HANDSHAKE: {
        PAPPLE_PMP_AGX_HANDSHAKE_IN in = NULL;
        PAPPLE_PMP_AGX_HANDSHAKE_OUT out = NULL;
        int rc;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;

        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_POWERED_OFF;
            break;
        }
        ServiceRtkitMessagesLocked(ctx, 32u);
        if (!ctx->Running || ctx->Crashed) {
            rc = -5;
        } else {
            rc = apple_pmp_report_agx_handshake(&ctx->Report, &ctx->Proto, in->Enable != 0u);
        }
        apple_pmp_report_sample_telemetry(&ctx->Report);
        RtlZeroMemory(out, sizeof(*out));
        out->Result = rc;
        out->AgxBit = ctx->Report.agx_bit;
        out->AgxId = ctx->Report.agx_id;
        out->PsReqWord = ctx->Report.last_ps_req;
        out->PsAckWord = ctx->Report.last_ps_ack;
        out->PmpStatusWord = ctx->Report.last_status_word;
        PersistTelemetry(ctx);
        WdfWaitLockRelease(ctx->Lock);
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_PMP_SET_GPU_BUSY: {
        PAPPLE_PMP_GPU_BUSY_IN in = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_POWERED_OFF;
            break;
        }
        apple_pmp_report_set_gpu_busy(&ctx->Report, in->Busy != 0u);
        WdfWaitLockRelease(ctx->Lock);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_PMP_SET_FLOOR_OVERRIDE: {
        PAPPLE_PMP_FLOOR_OVERRIDE_IN in = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_POWERED_OFF;
            break;
        }
        /* The immediate governor tick can write PTD without RTKit. */
        if (!ctx->Running || ctx->Crashed) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        apple_pmp_report_set_floor_override(&ctx->Report, in->Mode,
                                            (uint8_t)in->Class21,
                                            (uint8_t)in->Class25,
                                            in->Reserved);
        apple_pmp_report_tick_30ms(&ctx->Report);
        PersistTelemetry(ctx);
        WdfWaitLockRelease(ctx->Lock);
        status = STATUS_SUCCESS;
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytes);
}
