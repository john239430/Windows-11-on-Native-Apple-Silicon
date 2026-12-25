/* SPDX-License-Identifier: MIT */
/*
 * Staged Windows bring-up probe for the j316s Apple SPI-HID path.
 *
 * Controller, GPIO, reset, timing, and packet semantics follow documented
 * Apple Silicon SPI-HID hardware behavior. This stage maps the three firmware resources,
 * resets the input device, initializes SPI3 at 8 MHz, discovers both HID
 * interfaces, publishes them through VHF, and services nub GPIO 6 through its
 * source-backed level-low interrupt path.
 */

#include "AppleSpi3Diag.h"
#include "../AppleKbdBacklight/AppleKbdBacklightIoctl.h"

/* Byte-identical to GUID_DEVINTERFACE_APPLE_KBD_BACKLIGHT and
 * GUID_DEVINTERFACE_APPLE_SPI3_KBD; kept local to avoid uuid.lib/INITGUID. */
static const GUID kAppleSpi3KblInterfaceGuid = {
    0x60950781U, 0x5aa4U, 0x40c0U,
    { 0xa3U, 0xfeU, 0xe0U, 0x2dU, 0xeeU, 0xe1U, 0x0dU, 0x6eU }
};

static const GUID kAppleSpi3KbdInterfaceGuid = {
    0xa6d37e40U, 0x8b21U, 0x4d7cU,
    { 0x9eU, 0x14U, 0x2cU, 0x5bU, 0x8fU, 0x3aU, 0x10U, 0x92U }
};

#define APPLE_MMIO_LENGTH   0x4000U
#define APPLE_SPI3_DIMENSIONS_MAX_ATTEMPTS 8U
#define APPLE_SPI3_DIMENSIONS_SETTLE_US    10000ULL
#define APPLE_SPI3_DIMENSIONS_RETRY_US     20000ULL

#define APPLE_SPI_BUS_HZ    8000000U
#define APPLE_SPI_INPUT_TIMEOUT_US 20000ULL

static const APPLE_SPI3_BOARD_PROFILE AppleSpi3BoardProfiles[] = {
    {
        /* J316s / T6000: SPI3 ref clock is 24 MHz (CLKDIV=3 -> 8 MHz) and
         * ipd@0 ready GPIO 6 routes to AIC interrupt group 6 per J316s DT. */
        0x000000039b10c000ULL,
        0x000000039b028000ULL,
        0x00000002921f0000ULL,
        APPLE_MMIO_LENGTH,
        24000000U,
        194U,
        6U,
        6U,
    },
    {
        /* J313 / T8103 (MacBook Air M1) */
        0x000000023510c000ULL,
        0x000000023c100000ULL,
        0x000000023d1f0000ULL,
        0x1000U,
        120000000U,
        195U,
        13U,
        6U,
    },
};
/*
 * Drain up to 8 queued HID reports per interrupt pass (matches 0.23.0.0) so
 * multi-packet keyboard/trackpad bursts clear without re-arming storms, and
 * tolerate up to 8 consecutive transient read errors before disabling input.
 */
#define APPLE_SPI_MAX_REPORTS_PER_INTERRUPT 8U
#define APPLE_SPI_MAX_CONSECUTIVE_READ_ERRORS 8U
#define APPLE_SPI3_DRIVER_VERSION_DWORD 0x00190100U /* 0.25.1.0 */
#define APPLE_SPI3_TRACKPAD_RESET_REPORT_ID 0x60U

typedef enum _APPLE_SPI3_VHF_OPERATION_TYPE {
    AppleSpi3VhfGetFeature,
    AppleSpi3VhfSetFeature,
    AppleSpi3VhfWriteReport
} APPLE_SPI3_VHF_OPERATION_TYPE;

typedef struct _APPLE_SPI3_VHF_OPERATION {
    LIST_ENTRY Link;
    PAPPLE_SPI3_DIAG_CONTEXT Device;
    VHFOPERATIONHANDLE Handle;
    PHID_XFER_PACKET Packet;
    APPLE_SPI3_VHF_OPERATION_TYPE Type;
    UCHAR Interface;
    UCHAR ReportId;
    ULONG ReportLength;
    UCHAR Report[ANYSIZE_ARRAY];
} APPLE_SPI3_VHF_OPERATION, *PAPPLE_SPI3_VHF_OPERATION;

#ifndef APPLE_SPI3_ENABLE_DIAGNOSTICS
#define APPLE_SPI3_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SPI3_ENABLE_DIAGNOSTICS
#define SPI3_LOG(_level, _format, ...)                                           \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                                    \
               "AppleSpi3Diag: " _format, __VA_ARGS__))
#else
#define SPI3_LOG(_level, _format, ...) do { } while (0)
#endif

static uint32_t
AppleSpi3Read32(
    void *Context,
    uint32_t Offset
    )
{
    PAPPLE_SPI3_MMIO_CONTEXT mmio = Context;

    return READ_REGISTER_ULONG((volatile ULONG *)(mmio->Base + Offset));
}

static VOID
AppleSpi3Write32(
    void *Context,
    uint32_t Offset,
    uint32_t Value
    )
{
    PAPPLE_SPI3_MMIO_CONTEXT mmio = Context;

    WRITE_REGISTER_ULONG((volatile ULONG *)(mmio->Base + Offset), Value);
}

static uint64_t
AppleSpi3GetTimeUs(
    void *Context
    )
{
    PAPPLE_SPI3_MMIO_CONTEXT mmio = Context;
    LARGE_INTEGER counter = KeQueryPerformanceCounter(NULL);
    ULONGLONG frequency = (ULONGLONG)mmio->PerformanceFrequency.QuadPart;
    ULONGLONG ticks = (ULONGLONG)counter.QuadPart;

    if (frequency == 0)
        return 0;
    return (ticks / frequency) * 1000000ULL +
           ((ticks % frequency) * 1000000ULL) / frequency;
}

static VOID
AppleSpi3DelayUs(
    void *Context,
    uint32_t Microseconds
    )
{
    UNREFERENCED_PARAMETER(Context);

    if (Microseconds < 1000U) {
        KeStallExecutionProcessor(Microseconds);
    } else {
        LARGE_INTEGER interval;

        interval.QuadPart = -((LONGLONG)Microseconds * 10LL);
        (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }
}

static VOID
AppleSpi3ResetSpiCompletion(
    void *Context
    )
{
    PAPPLE_SPI3_MMIO_CONTEXT mmio = Context;
    PAPPLE_SPI3_DIAG_CONTEXT device = CONTAINING_RECORD(
        mmio, APPLE_SPI3_DIAG_CONTEXT, Spi);

    KeClearEvent(&device->SpiCompletion);
}

static int
AppleSpi3WaitForSpiCompletion(
    void *Context,
    uint64_t TimeoutUs
    )
{
    PAPPLE_SPI3_MMIO_CONTEXT mmio = Context;
    PAPPLE_SPI3_DIAG_CONTEXT device = CONTAINING_RECORD(
        mmio, APPLE_SPI3_DIAG_CONTEXT, Spi);
    LARGE_INTEGER timeout;
    NTSTATUS status;

    timeout.QuadPart = -((LONGLONG)TimeoutUs * 10LL);
    device->SpiInterruptWaits++;
    status = KeWaitForSingleObject(&device->SpiCompletion, Executive,
                                   KernelMode, FALSE, &timeout);
    if (status == STATUS_SUCCESS)
        return 0;

    device->SpiInterruptTimeouts++;
    return -1;
}

static int
AppleSpi3IsReady(
    void *Context
    )
{
    PAPPLE_SPI3_DIAG_CONTEXT device = Context;

    return !AppleGpioGetValue(&device->NubGpioIo, device->Board->ReadyPin);
}

#if APPLE_SPI3_ENABLE_DIAGNOSTICS
static const char *
AppleSpi3DiscoveryStageName(
    APPLE_SPI_HID_DISCOVERY_STAGE Stage
    )
{
    switch (Stage) {
    case AppleSpiHidDiscoveryBootReady:
        return "boot-ready";
    case AppleSpiHidDiscoveryBootRead:
        return "boot-read";
    case AppleSpiHidDiscoveryDeviceInfoRequest:
        return "device-info-request";
    case AppleSpiHidDiscoveryDeviceInfoParse:
        return "device-info-parse";
    case AppleSpiHidDiscoveryInterfaceInfoRequest:
        return "interface-info-request";
    case AppleSpiHidDiscoveryInterfaceInfoParse:
        return "interface-info-parse";
    case AppleSpiHidDiscoveryDescriptorRequest:
        return "descriptor-request";
    case AppleSpiHidDiscoveryDescriptorCopy:
        return "descriptor-copy";
    case AppleSpiHidDiscoveryComplete:
        return "complete";
    default:
        return "not-started";
    }
}
#endif

static int
AppleSpi3TransportTransfer(
    void *Context,
    const uint8_t *Transmit,
    uint8_t *Receive,
    size_t Length
    )
{
    PAPPLE_SPI3_DIAG_CONTEXT device = Context;

    return (int)AppleSpiControllerTransfer(&device->SpiIo, Transmit, Receive,
                                            Length);
}

static VOID
AppleSpi3TransportSetChipSelect(
    void *Context,
    int Active
    )
{
    PAPPLE_SPI3_DIAG_CONTEXT device = Context;

    AppleSpiControllerSetChipSelect(&device->SpiIo, Active);
}

static uint64_t
AppleSpi3TransportGetTimeUs(
    void *Context
    )
{
    PAPPLE_SPI3_DIAG_CONTEXT device = Context;

    return AppleSpi3GetTimeUs(&device->Spi);
}

static NTSTATUS
AppleSpi3MapResource(
    PAPPLE_SPI3_MMIO_CONTEXT Mmio,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor,
    ULONG MinimumLength
    )
{
    if (Descriptor->u.Memory.Length < MinimumLength)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    Mmio->Length = Descriptor->u.Memory.Length;
    Mmio->Base = MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                Descriptor->u.Memory.Length,
                                PAGE_READWRITE | PAGE_NOCACHE);
    return Mmio->Base != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static VOID
AppleSpi3DeleteVhfDevices(
    PAPPLE_SPI3_DIAG_CONTEXT Context
    )
{
    if (Context->TrackpadVhf != NULL) {
        VhfDelete(Context->TrackpadVhf, TRUE);
        Context->TrackpadVhf = NULL;
    }
    if (Context->KeyboardVhf != NULL) {
        VhfDelete(Context->KeyboardVhf, TRUE);
        Context->KeyboardVhf = NULL;
    }
}

static NTSTATUS
AppleSpi3HidStatusToNtStatus(
    APPLE_SPI_HID_STATUS Status
    )
{
    switch (Status) {
    case AppleSpiHidSuccess:
        return STATUS_SUCCESS;
    case AppleSpiHidInvalidArgument:
        return STATUS_INVALID_PARAMETER;
    case AppleSpiHidTimeout:
        return STATUS_IO_TIMEOUT;
    case AppleSpiHidDeviceUnsupported:
        return STATUS_NOT_SUPPORTED;
    case AppleSpiHidBufferTooSmall:
        return STATUS_BUFFER_TOO_SMALL;
    default:
        return STATUS_IO_DEVICE_ERROR;
    }
}

static NTSTATUS
AppleSpi3PrecisionStatusToNtStatus(
    APPLE_TRACKPAD_PRECISION_STATUS Status
    )
{
    switch (Status) {
    case AppleTrackpadPrecisionSuccess:
        return STATUS_SUCCESS;
    case AppleTrackpadPrecisionInvalidArgument:
    case AppleTrackpadPrecisionInvalidReport:
        return STATUS_INVALID_PARAMETER;
    case AppleTrackpadPrecisionBufferTooSmall:
        return STATUS_BUFFER_TOO_SMALL;
    case AppleTrackpadPrecisionUnsupportedReport:
        return STATUS_NOT_SUPPORTED;
    default:
        return STATUS_IO_DEVICE_ERROR;
    }
}

static BOOLEAN
AppleSpi3IsPrecisionFeature(
    UCHAR ReportId
    )
{
    return ReportId >= APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID &&
        ReportId <= APPLE_TRACKPAD_PRECISION_SELECT_REPORT_ID;
}

static VOID
AppleSpi3SetVhfOperationsAccepted(
    PAPPLE_SPI3_DIAG_CONTEXT Context,
    BOOLEAN Accepted
    )
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Context->VhfOperationLock, &oldIrql);
    Context->VhfOperationsAccepted = Accepted;
    KeReleaseSpinLock(&Context->VhfOperationLock, oldIrql);
}

static VOID
AppleSpi3QueueVhfOperation(
    PAPPLE_SPI3_VHF_CONTEXT VhfContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PHID_XFER_PACKET HidTransferPacket,
    APPLE_SPI3_VHF_OPERATION_TYPE Type
    )
{
    PAPPLE_SPI3_DIAG_CONTEXT context;
    PAPPLE_SPI3_VHF_OPERATION operation;
    SIZE_T allocationSize;
    BOOLEAN enqueueWorkItem = FALSE;
    KIRQL oldIrql;
    NTSTATUS status;

    if (VhfContext == NULL || VhfContext->Device == NULL ||
        VhfOperationHandle == NULL || HidTransferPacket == NULL) {
        if (VhfOperationHandle != NULL)
            (void)VhfAsyncOperationComplete(VhfOperationHandle,
                                             STATUS_INVALID_PARAMETER);
        return;
    }

    context = VhfContext->Device;
    if (HidTransferPacket->reportBufferLen > UINT16_MAX ||
        (HidTransferPacket->reportBuffer == NULL &&
         HidTransferPacket->reportBufferLen != 0)) {
        (void)VhfAsyncOperationComplete(VhfOperationHandle,
                                         STATUS_INVALID_BUFFER_SIZE);
        return;
    }

    allocationSize = FIELD_OFFSET(APPLE_SPI3_VHF_OPERATION, Report);
    if (Type != AppleSpi3VhfGetFeature)
        allocationSize += HidTransferPacket->reportBufferLen;
    operation = ExAllocatePool2(POOL_FLAG_NON_PAGED, allocationSize,
                                APPLE_SPI3_DIAG_TAG);
    if (operation == NULL) {
        (void)VhfAsyncOperationComplete(VhfOperationHandle,
                                         STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    RtlZeroMemory(operation, allocationSize);
    operation->Device = context;
    operation->Handle = VhfOperationHandle;
    operation->Packet = HidTransferPacket;
    operation->Type = Type;
    operation->Interface = VhfContext->Interface;
    operation->ReportId = HidTransferPacket->reportId;
    operation->ReportLength = HidTransferPacket->reportBufferLen;
    if (Type != AppleSpi3VhfGetFeature && operation->ReportLength != 0) {
        RtlCopyMemory(operation->Report, HidTransferPacket->reportBuffer,
                      operation->ReportLength);
    }

    KeAcquireSpinLock(&context->VhfOperationLock, &oldIrql);
    if (!context->VhfOperationsAccepted) {
        status = STATUS_DELETE_PENDING;
    } else {
        InsertTailList(&context->VhfOperationQueue, &operation->Link);
        status = STATUS_SUCCESS;
        if (!context->VhfWorkItemScheduled) {
            context->VhfWorkItemScheduled = TRUE;
            enqueueWorkItem = TRUE;
        }
    }
    KeReleaseSpinLock(&context->VhfOperationLock, oldIrql);

    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(operation, APPLE_SPI3_DIAG_TAG);
        (void)VhfAsyncOperationComplete(VhfOperationHandle, status);
        return;
    }

    SPI3_LOG(DPFLTR_INFO_LEVEL,
             "stage=vhf-op queued type=%u interface=%u id=%u length=%lu "
             "irql=%lu\n",
             (unsigned int)Type, VhfContext->Interface,
             HidTransferPacket->reportId,
             HidTransferPacket->reportBufferLen, (ULONG)KeGetCurrentIrql());
    if (enqueueWorkItem)
        WdfWorkItemEnqueue(context->VhfWorkItem);
}

VOID
AppleSpi3EvtVhfGetFeature(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
    )
{
    UNREFERENCED_PARAMETER(VhfOperationContext);
    AppleSpi3QueueVhfOperation(VhfClientContext, VhfOperationHandle,
                               HidTransferPacket, AppleSpi3VhfGetFeature);
}

VOID
AppleSpi3EvtVhfSetFeature(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
    )
{
    UNREFERENCED_PARAMETER(VhfOperationContext);
    AppleSpi3QueueVhfOperation(VhfClientContext, VhfOperationHandle,
                               HidTransferPacket, AppleSpi3VhfSetFeature);
}

VOID
AppleSpi3EvtVhfWriteReport(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
    )
{
    UNREFERENCED_PARAMETER(VhfOperationContext);
    AppleSpi3QueueVhfOperation(VhfClientContext, VhfOperationHandle,
                               HidTransferPacket, AppleSpi3VhfWriteReport);
}

VOID
AppleSpi3EvtVhfWorkItem(
    WDFWORKITEM WorkItem
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(device);

    for (;;) {
        PAPPLE_SPI3_VHF_OPERATION operation;
        APPLE_SPI_HID_STATUS hidStatus;
        APPLE_TRACKPAD_PRECISION_STATUS precisionStatus;
        PLIST_ENTRY entry;
        KIRQL oldIrql;
        NTSTATUS completionStatus = STATUS_SUCCESS;
        NTSTATUS vhfStatus;
        uint16_t actualLength = 0;
        size_t precisionLength = 0;

        KeAcquireSpinLock(&context->VhfOperationLock, &oldIrql);
        if (IsListEmpty(&context->VhfOperationQueue)) {
            context->VhfWorkItemScheduled = FALSE;
            KeReleaseSpinLock(&context->VhfOperationLock, oldIrql);
            return;
        }
        entry = RemoveHeadList(&context->VhfOperationQueue);
        KeReleaseSpinLock(&context->VhfOperationLock, oldIrql);
        operation = CONTAINING_RECORD(entry, APPLE_SPI3_VHF_OPERATION, Link);

        WdfWaitLockAcquire(context->TransportLock, NULL);
        if (operation->Interface == APPLE_SPI_DEVICE_TRACKPAD &&
            AppleSpi3IsPrecisionFeature(operation->ReportId) &&
            operation->Type == AppleSpi3VhfGetFeature) {
            precisionStatus = AppleTrackpadPrecisionGetFeature(
                &context->TrackpadPrecision, operation->ReportId,
                operation->Packet->reportBuffer,
                operation->Packet->reportBufferLen, &precisionLength);
            completionStatus = AppleSpi3PrecisionStatusToNtStatus(
                precisionStatus);
            if (NT_SUCCESS(completionStatus)) {
                operation->Packet->reportBufferLen = (ULONG)precisionLength;
                actualLength = (uint16_t)precisionLength;
            }
            hidStatus = AppleSpiHidSuccess;
        } else if (operation->Interface == APPLE_SPI_DEVICE_TRACKPAD &&
                   AppleSpi3IsPrecisionFeature(operation->ReportId) &&
                   operation->Type == AppleSpi3VhfSetFeature) {
            UCHAR previousInputMode = context->TrackpadPrecision.InputMode;

            precisionStatus = AppleTrackpadPrecisionSetFeature(
                &context->TrackpadPrecision, operation->ReportId,
                operation->Report, operation->ReportLength);
            completionStatus = AppleSpi3PrecisionStatusToNtStatus(
                precisionStatus);
            if (NT_SUCCESS(completionStatus) &&
                context->TrackpadPrecision.InputMode != previousInputMode)
                AppleTrackpadMouseReset(&context->TrackpadMouse);
            hidStatus = AppleSpiHidSuccess;
        } else if (operation->Type == AppleSpi3VhfGetFeature) {
            hidStatus = AppleSpiHidGetFeature(
                &context->Hid, operation->Interface, operation->ReportId,
                operation->Packet->reportBuffer,
                (uint16_t)operation->Packet->reportBufferLen, &actualLength);
            if (hidStatus == AppleSpiHidSuccess)
                operation->Packet->reportBufferLen = actualLength;
        } else if (operation->Type == AppleSpi3VhfSetFeature) {
            hidStatus = AppleSpiHidSetFeature(
                &context->Hid, operation->Interface, operation->ReportId,
                operation->Report, (uint16_t)operation->ReportLength);
        } else {
            hidStatus = AppleSpiHidSendOutputReport(
                &context->Hid, operation->Interface, operation->Report,
                (uint16_t)operation->ReportLength);
        }
        WdfWaitLockRelease(context->TransportLock);

        if (!(operation->Interface == APPLE_SPI_DEVICE_TRACKPAD &&
              AppleSpi3IsPrecisionFeature(operation->ReportId) &&
              (operation->Type == AppleSpi3VhfGetFeature ||
               operation->Type == AppleSpi3VhfSetFeature))) {
            completionStatus = AppleSpi3HidStatusToNtStatus(hidStatus);
        }
        SPI3_LOG(NT_SUCCESS(completionStatus) ? DPFLTR_INFO_LEVEL
                                               : DPFLTR_ERROR_LEVEL,
                 "stage=vhf-op complete type=%u interface=%u id=%u "
                 "request-length=%lu response-length=%u hid-status=%u "
                 "status=%08lx\n",
                 (unsigned int)operation->Type, operation->Interface,
                 operation->ReportId, operation->ReportLength, actualLength,
                 (unsigned int)hidStatus, completionStatus);
        vhfStatus = VhfAsyncOperationComplete(operation->Handle,
                                               completionStatus);
        if (!NT_SUCCESS(vhfStatus)) {
            SPI3_LOG(DPFLTR_ERROR_LEVEL,
                     "stage=vhf-op completion-failed status=%08lx\n",
                     vhfStatus);
        }
        ExFreePoolWithTag(operation, APPLE_SPI3_DIAG_TAG);
    }
}

/* K1: translate only when the keyboard declares the Apple layout the core
 * expects: Report ID 1 and the vendor Fn item (0x00FF:0x0003, 7 bits)
 * right after the Consumer Eject bit (the J316c internal keyboard's
 * descriptor). */
static BOOLEAN
AppleSpi3KeyboardHasAppleFn(
    const UCHAR *Descriptor,
    USHORT Length
    )
{
    static const UCHAR reportId1[] = { 0x85, 0x01 };
    static const UCHAR fnItem[] = {
        0x05, 0xFF, 0x09, 0x03, 0x75, 0x07, 0x95, 0x01, 0x81, 0x02
    };
    BOOLEAN haveId = FALSE, haveFn = FALSE;
    USHORT i;

    for (i = 0; i + sizeof(reportId1) <= Length; i++) {
        if (RtlCompareMemory(Descriptor + i, reportId1, sizeof(reportId1)) ==
            sizeof(reportId1))
            haveId = TRUE;
        if (i + sizeof(fnItem) <= Length &&
            RtlCompareMemory(Descriptor + i, fnItem, sizeof(fnItem)) ==
                sizeof(fnItem))
            haveFn = TRUE;
    }
    return haveId && haveFn;
}

static ULONG
AppleSpi3ReadRegistryDword(
    WDFKEY Key,
    PCWSTR Name,
    ULONG DefaultValue
    )
{
    UNICODE_STRING valueName;
    ULONG value = DefaultValue;

    if (Key == NULL)
        return DefaultValue;
    RtlInitUnicodeString(&valueName, Name);
    if (!NT_SUCCESS(WdfRegistryQueryULong(Key, &valueName, &value)))
        return DefaultValue;
    return value;
}

static VOID
AppleSpi3LoadKeyboardParameters(
    PAPPLE_SPI3_DIAG_CONTEXT Context
    )
{
    WDFKEY key = NULL;

    /* Default: F1..F12 media/brightness first, Command=Alt, Option=Win,
     * Control=Control, Fn=Fn. Users can override live via AppleSpi3Kbd IOCTL
     * or persistently via Services\AppleSpi3Diag\Parameters. */
    Context->FnMode = APPLE_KBD_FN_MODE_MEDIA_FIRST;
    Context->SwapOptCmd = 1U;
    Context->SwapFnCtrl = 0U;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        ULONG fnMode = AppleSpi3ReadRegistryDword(
            key, L"FnMode", Context->FnMode);
        if (fnMode <= APPLE_KBD_FN_MODE_FKEYS_FIRST)
            Context->FnMode = fnMode;
        Context->SwapOptCmd = AppleSpi3ReadRegistryDword(
            key, L"SwapOptCmd", Context->SwapOptCmd) ? 1U : 0U;
        Context->SwapFnCtrl = AppleSpi3ReadRegistryDword(
            key, L"SwapFnCtrl", Context->SwapFnCtrl) ? 1U : 0U;
        WdfRegistryClose(key);
        key = NULL;
    }

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Context->Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        ULONG fnMode = AppleSpi3ReadRegistryDword(
            key, L"FnMode", Context->FnMode);
        if (fnMode <= APPLE_KBD_FN_MODE_FKEYS_FIRST)
            Context->FnMode = fnMode;
        Context->SwapOptCmd = AppleSpi3ReadRegistryDword(
            key, L"SwapOptCmd", Context->SwapOptCmd) ? 1U : 0U;
        Context->SwapFnCtrl = AppleSpi3ReadRegistryDword(
            key, L"SwapFnCtrl", Context->SwapFnCtrl) ? 1U : 0U;
        WdfRegistryClose(key);
    }
    Context->KeyboardParamsLoaded = TRUE;
}

/* Caller holds Context->KblLock. */
static VOID
AppleSpi3CloseKblTargetLocked(
    PAPPLE_SPI3_DIAG_CONTEXT Context
    )
{
    if (Context->KblTarget != NULL) {
        WdfIoTargetClose(Context->KblTarget);
        WdfObjectDelete(Context->KblTarget);
        Context->KblTarget = NULL;
    }
}

static VOID
AppleSpi3CloseKblTarget(
    PAPPLE_SPI3_DIAG_CONTEXT Context
    )
{
    WdfWaitLockAcquire(Context->KblLock, NULL);
    AppleSpi3CloseKblTargetLocked(Context);
    WdfWaitLockRelease(Context->KblLock);
}

/* Caller holds Context->KblLock. */
static NTSTATUS
AppleSpi3EnsureKblTargetLocked(
    PAPPLE_SPI3_DIAG_CONTEXT Context
    )
{
    PZZWSTR symbolicLinks = NULL;
    UNICODE_STRING linkName;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_TARGET_OPEN_PARAMS openParams;
    WDFIOTARGET target = NULL;
    NTSTATUS status;

    if (Context->KblTarget != NULL)
        return STATUS_SUCCESS;

    status = IoGetDeviceInterfaces(
        &kAppleSpi3KblInterfaceGuid, NULL, 0U, &symbolicLinks);
    if (!NT_SUCCESS(status))
        return status;
    if (symbolicLinks == NULL || symbolicLinks[0] == L'\0') {
        if (symbolicLinks != NULL)
            ExFreePool(symbolicLinks);
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    RtlInitUnicodeString(&linkName, symbolicLinks);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Context->Device;
    status = WdfIoTargetCreate(Context->Device, &attributes, &target);
    if (NT_SUCCESS(status)) {
        WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(
            &openParams, &linkName, GENERIC_READ | GENERIC_WRITE);
        openParams.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
        status = WdfIoTargetOpen(target, &openParams);
        if (NT_SUCCESS(status)) {
            Context->KblTarget = target;
        } else {
            WdfObjectDelete(target);
        }
    }
    ExFreePool(symbolicLinks);
    return status;
}

VOID
AppleSpi3EvtKblWorkItem(
    WDFWORKITEM WorkItem
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(device);
    WDF_REQUEST_SEND_OPTIONS options;

    WDF_REQUEST_SEND_OPTIONS_INIT(
        &options, WDF_REQUEST_SEND_OPTION_SYNCHRONOUS);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
        &options, WDF_REL_TIMEOUT_IN_SEC(1));

    WdfWaitLockAcquire(context->KblLock, NULL);
    while (context->InputEnabled) {
        LONG delta = InterlockedExchange(&context->KblPendingDelta, 0);
        APPLE_KBL_BRIGHTNESS kbl;
        WDF_MEMORY_DESCRIPTOR descriptor;
        INT64 nextBrightness;
        UINT32 maxBrightness;
        NTSTATUS status;
        ULONG attempt;

        if (delta == 0)
            break;

        status = STATUS_DEVICE_NOT_READY;
        for (attempt = 0U; attempt < 2U; attempt++) {
            status = AppleSpi3EnsureKblTargetLocked(context);
            if (!NT_SUCCESS(status))
                break;
            RtlZeroMemory(&kbl, sizeof(kbl));
            WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&descriptor, &kbl, sizeof(kbl));
            status = WdfIoTargetSendIoctlSynchronously(
                context->KblTarget, NULL, IOCTL_APPLE_KBL_GET_BRIGHTNESS,
                NULL, &descriptor, &options, NULL);
            if (NT_SUCCESS(status))
                break;
            AppleSpi3CloseKblTargetLocked(context);
        }
        if (!NT_SUCCESS(status))
            break;

        maxBrightness = kbl.MaxBrightness != 0U ? kbl.MaxBrightness : 255U;
        nextBrightness = (INT64)kbl.Brightness +
            (INT64)delta * (INT64)APPLE_SPI3_KBL_STEP_SIZE;
        if (nextBrightness < 0)
            nextBrightness = 0;
        else if (nextBrightness > (INT64)maxBrightness)
            nextBrightness = (INT64)maxBrightness;
        if ((UINT32)nextBrightness == kbl.Brightness)
            continue;

        kbl.Brightness = (UINT32)nextBrightness;
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&descriptor, &kbl, sizeof(kbl));
        status = WdfIoTargetSendIoctlSynchronously(
            context->KblTarget, NULL, IOCTL_APPLE_KBL_SET_BRIGHTNESS,
            &descriptor, NULL, &options, NULL);
        if (!NT_SUCCESS(status)) {
            AppleSpi3CloseKblTargetLocked(context);
            break;
        }
    }
    WdfWaitLockRelease(context->KblLock);
}

VOID
AppleSpi3EvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(device);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytesReturned = 0;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (IoControlCode == IOCTL_APPLE_SPI3_GET_KBD_CONFIG) {
        PAPPLE_SPI3_KBD_CONFIG outCfg = NULL;

        status = WdfRequestRetrieveOutputBuffer(
            Request, sizeof(*outCfg), (PVOID *)&outCfg, NULL);
        if (NT_SUCCESS(status)) {
            WdfWaitLockAcquire(context->TransportLock, NULL);
            outCfg->Version = APPLE_SPI3_KBD_CONFIG_VERSION;
            outCfg->FnMode = context->FnMode;
            outCfg->SwapOptCmd = context->SwapOptCmd;
            outCfg->SwapFnCtrl = context->SwapFnCtrl;
            WdfWaitLockRelease(context->TransportLock);
            bytesReturned = sizeof(*outCfg);
        }
    } else if (IoControlCode == IOCTL_APPLE_SPI3_SET_KBD_CONFIG) {
        PAPPLE_SPI3_KBD_CONFIG inCfg = NULL;

        status = WdfRequestRetrieveInputBuffer(
            Request, sizeof(*inCfg), (PVOID *)&inCfg, NULL);
        if (NT_SUCCESS(status)) {
            if (inCfg->Version != APPLE_SPI3_KBD_CONFIG_VERSION ||
                inCfg->FnMode > APPLE_KBD_FN_MODE_FKEYS_FIRST) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                WdfWaitLockAcquire(context->TransportLock, NULL);
                context->FnMode = inCfg->FnMode;
                context->SwapOptCmd = inCfg->SwapOptCmd ? 1U : 0U;
                context->SwapFnCtrl = inCfg->SwapFnCtrl ? 1U : 0U;
                context->KeyboardParamsLoaded = TRUE;
                AppleKeyboardFnSetMode(&context->KeyboardFn,
                                       (uint8_t)context->FnMode);
                AppleKeyboardFnSetModifierPolicy(
                    &context->KeyboardFn,
                    (uint8_t)context->SwapOptCmd,
                    (uint8_t)context->SwapFnCtrl);
                WdfWaitLockRelease(context->TransportLock);
                status = STATUS_SUCCESS;
            }
        }
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

static VOID
AppleSpi3WriteStatusDword(
    HANDLE Key,
    PCWSTR Name,
    ULONG Value
    )
{
    UNICODE_STRING valueName;

    RtlInitUnicodeString(&valueName, Name);
    (void)ZwSetValueKey(Key, &valueName, 0, REG_DWORD, &Value, sizeof(Value));
}

static VOID
AppleSpi3WriteStatus(
    PAPPLE_SPI3_DIAG_CONTEXT Context,
    NTSTATUS ProbeStatus
    )
{
    UNICODE_STRING keyPath;
    OBJECT_ATTRIBUTES attributes;
    HANDLE key = NULL;
    NTSTATUS status;

    if (Context == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;

    RtlInitUnicodeString(
        &keyPath,
        L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\AppleSpi3Diag\\Status");
    InitializeObjectAttributes(&attributes, &keyPath,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL, NULL);
    status = ZwCreateKey(&key, KEY_SET_VALUE, &attributes, 0, NULL,
                         REG_OPTION_NON_VOLATILE, NULL);
    if (!NT_SUCCESS(status))
        return;

    AppleSpi3WriteStatusDword(key, L"DriverVersion",
                              APPLE_SPI3_DRIVER_VERSION_DWORD);
    AppleSpi3WriteStatusDword(key, L"ProbeStatus", (ULONG)ProbeStatus);
    if (Context->Board != NULL) {
        AppleSpi3WriteStatusDword(key, L"ClkRefHz", Context->Board->ClkRefHz);
        AppleSpi3WriteStatusDword(key, L"ReadyPin", Context->Board->ReadyPin);
        AppleSpi3WriteStatusDword(key, L"ReadyInterruptGroup",
                                  Context->Board->ReadyInterruptGroup);
    }
    AppleSpi3WriteStatusDword(key, L"ProductId", Context->Hid.ProductId);
    AppleSpi3WriteStatusDword(key, L"FnEnabled",
                              Context->KeyboardFnEnabled ? 1U : 0U);
    AppleSpi3WriteStatusDword(key, L"FnMode", Context->FnMode);
    AppleSpi3WriteStatusDword(key, L"SwapOptCmd", Context->SwapOptCmd);
    AppleSpi3WriteStatusDword(key, L"SwapFnCtrl", Context->SwapFnCtrl);
    AppleSpi3WriteStatusDword(key, L"TpWidthMm100",
                              Context->TrackpadPrecision.WidthHundredthsMm);
    AppleSpi3WriteStatusDword(key, L"TpHeightMm100",
                              Context->TrackpadPrecision.HeightHundredthsMm);
    AppleSpi3WriteStatusDword(key, L"TpRawMaxX",
                              (ULONG)(LONG)Context->TrackpadPrecision.RawMaxX);
    AppleSpi3WriteStatusDword(key, L"TpRawMaxY",
                              (ULONG)(LONG)Context->TrackpadPrecision.RawMaxY);
    AppleSpi3WriteStatusDword(key, L"InputEnabled",
                              Context->InputEnabled ? 1U : 0U);
    AppleSpi3WriteStatusDword(key, L"InterruptsHandled",
                              Context->InterruptsHandled);
    AppleSpi3WriteStatusDword(key, L"ReportsSubmitted",
                              Context->ReportsSubmitted);
    AppleSpi3WriteStatusDword(key, L"ReportErrors", Context->ReportErrors);
    AppleSpi3WriteStatusDword(key, L"TrackpadResets", Context->TrackpadResets);
    ZwClose(key);
}

static NTSTATUS
AppleSpi3CreateVhfDevice(
    PAPPLE_SPI3_DIAG_CONTEXT Context,
    ULONG Interface,
    PAPPLE_SPI3_VHF_CONTEXT VhfContext,
    VHFHANDLE *Handle
    )
{
    static const WCHAR kKeyboardInstanceId[] = L"SPI3-KBD";
    static const WCHAR kTrackpadInstanceId[] = L"SPI3-TP";
    APPLE_SPI_HID_INTERFACE *hidInterface = &Context->Hid.Interfaces[Interface];
    PUCHAR descriptor = hidInterface->ReportDescriptor;
    USHORT descriptorLength = hidInterface->ReportDescriptorLength;
    VHF_CONFIG config;
    NTSTATUS status;

    if (Interface == APPLE_SPI_DEVICE_TRACKPAD) {
        descriptor = Context->TrackpadDescriptor;
        descriptorLength = Context->TrackpadDescriptorLength;
    } else if (Interface == APPLE_SPI_DEVICE_KEYBOARD &&
               Context->KeyboardDescriptorLength != 0) {
        descriptor = Context->KeyboardDescriptor;
        descriptorLength = Context->KeyboardDescriptorLength;
    }
    VHF_CONFIG_INIT(&config, WdfDeviceWdmGetDeviceObject(Context->Device),
                    descriptorLength, descriptor);
    config.VendorID = Context->Hid.VendorId;
    config.ProductID = Context->Hid.ProductId;
    config.VersionNumber = Context->Hid.VersionNumber;
    if (Interface == APPLE_SPI_DEVICE_KEYBOARD) {
        config.InstanceID = (PWSTR)kKeyboardInstanceId;
        config.InstanceIDLength = (USHORT)sizeof(kKeyboardInstanceId);
    } else if (Interface == APPLE_SPI_DEVICE_TRACKPAD) {
        config.InstanceID = (PWSTR)kTrackpadInstanceId;
        config.InstanceIDLength = (USHORT)sizeof(kTrackpadInstanceId);
    }
    VhfContext->Device = Context;
    VhfContext->Interface = (UCHAR)Interface;
    config.VhfClientContext = VhfContext;
    config.EvtVhfAsyncOperationGetFeature = AppleSpi3EvtVhfGetFeature;
    config.EvtVhfAsyncOperationSetFeature = AppleSpi3EvtVhfSetFeature;
    config.EvtVhfAsyncOperationWriteReport = AppleSpi3EvtVhfWriteReport;

    status = VhfCreate(&config, Handle);
    if (!NT_SUCCESS(status))
        return status;
    status = VhfStart(*Handle);
    if (!NT_SUCCESS(status)) {
        VhfDelete(*Handle, TRUE);
        *Handle = NULL;
    }
    return status;
}

static NTSTATUS
AppleSpi3StartVhf(
    PAPPLE_SPI3_DIAG_CONTEXT Context
    )
{
    static const uint8_t enableMultitouchReport[] = { 0x02, 0x01 };
    uint8_t dimensionsReport[32] = {
        APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID
    };
    APPLE_SPI_HID_STATUS hidStatus;
    APPLE_SPI_HID_STATUS dimensionsHidStatus;
    APPLE_TRACKPAD_PRECISION_STATUS precisionStatus;
    uint16_t dimensionsLength = 0;
    size_t descriptorLength = 0;
    NTSTATUS status;

    AppleTrackpadMouseReset(&Context->TrackpadMouse);
    AppleTrackpadPrecisionReset(&Context->TrackpadPrecision);
    AppleTrackpadPrecisionApplyProductDefaults(
        &Context->TrackpadPrecision, Context->Hid.ProductId);
    WdfWaitLockAcquire(Context->TransportLock, NULL);
    if (!Context->KeyboardParamsLoaded)
        AppleSpi3LoadKeyboardParameters(Context);
    AppleKeyboardFnReset(&Context->KeyboardFn, (uint8_t)Context->FnMode);
    AppleKeyboardFnSetModifierPolicy(
        &Context->KeyboardFn, (uint8_t)Context->SwapOptCmd,
        (uint8_t)Context->SwapFnCtrl);
    WdfWaitLockRelease(Context->TransportLock);
    Context->KeyboardDescriptorLength = 0;
    Context->KeyboardFnEnabled = FALSE;
    {
        APPLE_SPI_HID_INTERFACE *keyboard =
            &Context->Hid.Interfaces[APPLE_SPI_DEVICE_KEYBOARD];
        APPLE_HID_REPORT_STATUS layoutStatus = AppleHidBuildInputLayout(
            keyboard->ReportDescriptor, keyboard->ReportDescriptorLength,
            &Context->KeyboardInputLayout);

        if (layoutStatus != AppleHidReportSuccess) {
            SPI3_LOG(DPFLTR_ERROR_LEVEL,
                     "stage=keyboard-layout failed status=%u\n",
                     (unsigned int)layoutStatus);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (keyboard->ReportDescriptorLength > 0 &&
            keyboard->ReportDescriptorLength <=
                sizeof(Context->KeyboardDescriptor)) {
            size_t augmentedLength = 0;

            RtlCopyMemory(Context->KeyboardDescriptor,
                          keyboard->ReportDescriptor,
                          keyboard->ReportDescriptorLength);
            Context->KeyboardDescriptorLength =
                keyboard->ReportDescriptorLength;
            if (Context->KeyboardInputLayout.UsesReportIds &&
                AppleSpi3KeyboardHasAppleFn(keyboard->ReportDescriptor,
                                            keyboard->ReportDescriptorLength) &&
                AppleKeyboardFnAugmentDescriptor(
                    Context->KeyboardDescriptor,
                    keyboard->ReportDescriptorLength,
                    sizeof(Context->KeyboardDescriptor),
                    &augmentedLength) &&
                augmentedLength <= UINT16_MAX) {
                Context->KeyboardDescriptorLength = (USHORT)augmentedLength;
                Context->KeyboardFnEnabled = TRUE;
            }
        }
        SPI3_LOG(DPFLTR_INFO_LEVEL,
                 "stage=keyboard-layout success report-ids=%u fn-enabled=%u "
                 "fn-mode=%lu swap-opt-cmd=%lu swap-fn-ctrl=%lu desc=%u\n",
                 Context->KeyboardInputLayout.UsesReportIds,
                 Context->KeyboardFnEnabled ? 1U : 0U,
                 Context->FnMode, Context->SwapOptCmd, Context->SwapFnCtrl,
                 Context->KeyboardDescriptorLength);
    }
    AppleSpi3SetVhfOperationsAccepted(Context, TRUE);
    status = AppleSpi3CreateVhfDevice(Context, APPLE_SPI_DEVICE_KEYBOARD,
                                      &Context->KeyboardVhfContext,
                                      &Context->KeyboardVhf);
    SPI3_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
             "stage=vhf keyboard status=%08lx\n", status);
    if (!NT_SUCCESS(status)) {
        AppleSpi3SetVhfOperationsAccepted(Context, FALSE);
        WdfWorkItemFlush(Context->VhfWorkItem);
        return status;
    }

    dimensionsHidStatus = AppleSpiHidTimeout;
    precisionStatus = AppleTrackpadPrecisionInvalidReport;
    WdfWaitLockAcquire(Context->TransportLock, NULL);
    hidStatus = AppleSpiHidSetFeature(
        &Context->Hid, APPLE_SPI_DEVICE_TRACKPAD,
        enableMultitouchReport[0], enableMultitouchReport,
        (uint16_t)sizeof(enableMultitouchReport));
    if (hidStatus != AppleSpiHidSuccess) {
        AppleSpi3DelayUs(Context, APPLE_SPI3_DIMENSIONS_SETTLE_US);
        hidStatus = AppleSpiHidSetFeature(
            &Context->Hid, APPLE_SPI_DEVICE_TRACKPAD,
            enableMultitouchReport[0], enableMultitouchReport,
            (uint16_t)sizeof(enableMultitouchReport));
    }
    /* Give the trackpad MCU a short settle window after enabling multitouch,
     * then retry Sensor Dimensions (0xD9) up to 8 times so a transient busy
     * packet on warm reboot never silently falls back to smaller bounds. */
    AppleSpi3DelayUs(Context, APPLE_SPI3_DIMENSIONS_SETTLE_US);
    for (ULONG dimAttempt = 0; dimAttempt < APPLE_SPI3_DIMENSIONS_MAX_ATTEMPTS;
         dimAttempt++) {
        dimensionsLength = 0;
        RtlZeroMemory(dimensionsReport, sizeof(dimensionsReport));
        dimensionsReport[0] = APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID;
        dimensionsHidStatus = AppleSpiHidGetFeature(
            &Context->Hid, APPLE_SPI_DEVICE_TRACKPAD,
            APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID, dimensionsReport,
            (uint16_t)sizeof(dimensionsReport), &dimensionsLength);
        if (dimensionsHidStatus == AppleSpiHidSuccess) {
            precisionStatus = AppleTrackpadPrecisionSetDimensions(
                &Context->TrackpadPrecision, dimensionsReport,
                dimensionsLength);
            if (precisionStatus == AppleTrackpadPrecisionSuccess)
                break;
        }
        AppleSpi3DelayUs(Context, APPLE_SPI3_DIMENSIONS_RETRY_US);
    }
    WdfWaitLockRelease(Context->TransportLock);
    status = AppleSpi3HidStatusToNtStatus(hidStatus);
    SPI3_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
             "stage=trackpad-enable id=%u value=%u hid-status=%u "
             "status=%08lx\n",
             enableMultitouchReport[0], enableMultitouchReport[1],
             (unsigned int)hidStatus, status);

    SPI3_LOG(precisionStatus == AppleTrackpadPrecisionSuccess ?
                 DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
             "stage=trackpad-dimensions hid-status=%u parse-status=%u "
             "length=%u width=%lu height=%lu min-x=%d min-y=%d "
             "max-x=%d max-y=%d\n",
             (unsigned int)dimensionsHidStatus,
             (unsigned int)precisionStatus, dimensionsLength,
             Context->TrackpadPrecision.WidthHundredthsMm,
             Context->TrackpadPrecision.HeightHundredthsMm,
             Context->TrackpadPrecision.RawMinX,
             Context->TrackpadPrecision.RawMinY,
             Context->TrackpadPrecision.RawMaxX,
             Context->TrackpadPrecision.RawMaxY);
    precisionStatus = AppleTrackpadPrecisionBuildDescriptor(
        &Context->TrackpadPrecision, Context->TrackpadDescriptor,
        sizeof(Context->TrackpadDescriptor), &descriptorLength);
    if (precisionStatus != AppleTrackpadPrecisionSuccess ||
        descriptorLength + AppleTrackpadMouseDescriptorLength >
            sizeof(Context->TrackpadDescriptor) ||
        descriptorLength + AppleTrackpadMouseDescriptorLength > UINT16_MAX) {
        SPI3_LOG(DPFLTR_ERROR_LEVEL,
                 "stage=trackpad-descriptor failed status=%u length=%Iu\n",
                 (unsigned int)precisionStatus, descriptorLength);
        AppleSpi3SetVhfOperationsAccepted(Context, FALSE);
        WdfWorkItemFlush(Context->VhfWorkItem);
        AppleSpi3DeleteVhfDevices(Context);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RtlCopyMemory(Context->TrackpadDescriptor + descriptorLength,
                  AppleTrackpadMouseDescriptor,
                  AppleTrackpadMouseDescriptorLength);
    descriptorLength += AppleTrackpadMouseDescriptorLength;
    Context->TrackpadDescriptorLength = (USHORT)descriptorLength;

    status = AppleSpi3CreateVhfDevice(Context, APPLE_SPI_DEVICE_TRACKPAD,
                                      &Context->TrackpadVhfContext,
                                      &Context->TrackpadVhf);
    SPI3_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
             "stage=vhf trackpad status=%08lx descriptor=%u\n", status,
             Context->TrackpadDescriptorLength);
    if (!NT_SUCCESS(status)) {
        AppleSpi3SetVhfOperationsAccepted(Context, FALSE);
        WdfWorkItemFlush(Context->VhfWorkItem);
        AppleSpi3DeleteVhfDevices(Context);
        return status;
    }

    SPI3_LOG(DPFLTR_INFO_LEVEL, "%s", "stage=vhf success\n");
    return STATUS_SUCCESS;
}

static VOID
AppleSpi3DrainInput(
    PAPPLE_SPI3_DIAG_CONTEXT Context
    )
{
    ULONG index;

    for (index = 0; index < APPLE_SPI_MAX_REPORTS_PER_INTERRUPT; index++) {
        APPLE_SPI_HID_INPUT_REPORT report;
        APPLE_SPI_HID_STATUS hidStatus;
        APPLE_HID_REPORT_STATUS reportStatus;
        size_t expectedReportLength = 0;
        HID_XFER_PACKET packet;
        VHFHANDLE handle;
        NTSTATUS status;
        UCHAR translatedReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
        APPLE_KBD_FN_OUTPUT fnOut;
        BOOLEAN submitConsumer = FALSE;
        HID_XFER_PACKET consumerPacket;

        if (!Context->InputEnabled || !AppleSpi3IsReady(Context))
            break;

        hidStatus = AppleSpiHidReadInputReport(
            &Context->Hid, APPLE_SPI_INPUT_TIMEOUT_US, &report);
        if (hidStatus == AppleSpiHidTimeout)
            break;
        if (hidStatus != AppleSpiHidSuccess) {
            Context->ReportErrors++;
            Context->ConsecutiveReadErrors++;
            if (Context->ConsecutiveReadErrors >=
                APPLE_SPI_MAX_CONSECUTIVE_READ_ERRORS)
                Context->InputEnabled = FALSE;
            SPI3_LOG(DPFLTR_ERROR_LEVEL,
                     "stage=interrupt read-failed status=%u errors=%lu "
                     "consecutive=%lu stopped=%u\n",
                     (unsigned int)hidStatus, Context->ReportErrors,
                     Context->ConsecutiveReadErrors,
                     !Context->InputEnabled);
            break;
        }
        Context->ConsecutiveReadErrors = 0;

        if (report.Device == APPLE_SPI_DEVICE_KEYBOARD)
            handle = Context->KeyboardVhf;
        else if (report.Device == APPLE_SPI_DEVICE_TRACKPAD)
            handle = Context->TrackpadVhf;
        else
            continue;

        if (report.Device == APPLE_SPI_DEVICE_TRACKPAD) {
            unsigned int translationStatus;

            if (report.Length >= 1U &&
                report.Data[0] == APPLE_SPI3_TRACKPAD_RESET_REPORT_ID) {
                static const uint8_t enableMultitouchReport[] = { 0x02, 0x01 };

                Context->TrackpadResets++;
                AppleTrackpadMouseReset(&Context->TrackpadMouse);
                AppleTrackpadPrecisionResetContacts(
                    &Context->TrackpadPrecision);
                (void)AppleSpiHidSetFeature(
                    &Context->Hid, APPLE_SPI_DEVICE_TRACKPAD,
                    enableMultitouchReport[0], enableMultitouchReport,
                    (uint16_t)sizeof(enableMultitouchReport));
                SPI3_LOG(DPFLTR_WARNING_LEVEL,
                         "stage=interrupt trackpad-reset count=%lu "
                         "re-enabled-mt=1\n",
                         Context->TrackpadResets);
                continue;
            }
            if (Context->TrackpadPrecision.InputMode == 3U) {
                translationStatus = (unsigned int)AppleTrackpadPrecisionTranslate(
                    &Context->TrackpadPrecision, report.Data, report.Length,
                    (uint16_t)(AppleSpi3GetTimeUs(&Context->Spi) / 100U),
                    translatedReport);
                packet.reportId = APPLE_TRACKPAD_PRECISION_REPORT_ID;
                packet.reportBufferLen = APPLE_TRACKPAD_PRECISION_REPORT_LENGTH;
            } else {
                translationStatus = (unsigned int)AppleTrackpadMouseTranslate(
                    &Context->TrackpadMouse, report.Data, report.Length,
                    translatedReport);
                packet.reportId = APPLE_TRACKPAD_MOUSE_REPORT_ID;
                packet.reportBufferLen = APPLE_TRACKPAD_MOUSE_REPORT_LENGTH;
            }
            if (translationStatus != 0U) {
                Context->ReportErrors++;
                Context->TrackpadReportErrors++;
                SPI3_LOG(DPFLTR_ERROR_LEVEL,
                         "stage=interrupt trackpad-invalid status=%u "
                         "length=%u errors=%lu dropped=1\n",
                         translationStatus, report.Length,
                         Context->TrackpadReportErrors);
                continue;
            }
            packet.reportBuffer = translatedReport;
        } else {
            reportStatus = AppleHidValidateInputReportWithLayout(
                &Context->KeyboardInputLayout, report.Data, report.Length,
                &packet.reportId, &expectedReportLength);
            if (reportStatus != AppleHidReportSuccess) {
                Context->ReportErrors++;
                Context->KeyboardReportErrors++;
                SPI3_LOG(DPFLTR_ERROR_LEVEL,
                         "stage=interrupt report-invalid device=%u status=%u "
                         "length=%u expected=%Iu errors=%lu dropped=1\n",
                         report.Device, (unsigned int)reportStatus,
                         report.Length, expectedReportLength,
                         Context->KeyboardReportErrors);
                continue;
            }
            if (Context->KeyboardFnEnabled &&
                AppleKeyboardFnTranslateReport(
                    &Context->KeyboardFn, report.Data, report.Length,
                    &fnOut) != 0) {
                packet.reportId = APPLE_KBD_FN_REPORT_ID_KEYBOARD;
                packet.reportBuffer = fnOut.KeyboardReport;
                packet.reportBufferLen = (ULONG)fnOut.KeyboardReportLength;
                if (fnOut.EmitConsumer) {
                    consumerPacket.reportId = APPLE_KBD_FN_REPORT_ID_CONSUMER;
                    consumerPacket.reportBuffer = fnOut.ConsumerReport;
                    consumerPacket.reportBufferLen =
                        (ULONG)sizeof(fnOut.ConsumerReport);
                    submitConsumer = TRUE;
                }
                if (fnOut.KblStepDelta != 0 && Context->KblWorkItem != NULL) {
                    (void)InterlockedAdd(&Context->KblPendingDelta,
                                         (LONG)fnOut.KblStepDelta);
                    WdfWorkItemEnqueue(Context->KblWorkItem);
                }
            } else {
                packet.reportBuffer = (PUCHAR)report.Data;
                packet.reportBufferLen = report.Length;
            }
        }
        status = VhfReadReportSubmit(handle, &packet);
        if (NT_SUCCESS(status) && submitConsumer) {
            if (NT_SUCCESS(VhfReadReportSubmit(handle, &consumerPacket)))
                Context->KeyboardConsumerReports++;
            else
                Context->SubmitErrors++;
        }
        if (!NT_SUCCESS(status)) {
            Context->ReportErrors++;
            Context->SubmitErrors++;
            SPI3_LOG(DPFLTR_ERROR_LEVEL,
                     "stage=interrupt submit-failed device=%u status=%08lx "
                     "length=%u id=%u errors=%lu dropped=1\n",
                     report.Device, status, report.Length, packet.reportId,
                     Context->SubmitErrors);
            continue;
        }

        Context->ReportsSubmitted++;
        if (Context->ReportsSubmitted <= 8) {
            SPI3_LOG(DPFLTR_INFO_LEVEL,
                     "stage=interrupt submitted count=%lu device=%u length=%u "
                     "id=%u\n",
                     Context->ReportsSubmitted, report.Device, report.Length,
                     packet.reportId);
        }
    }
}

BOOLEAN
AppleSpi3EvtInterruptIsr(
    WDFINTERRUPT Interrupt,
    ULONG MessageId
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(device);

    UNREFERENCED_PARAMETER(MessageId);
    if (!AppleGpioInterruptIsPending(&context->NubGpioIo,
                                     context->Board->ReadyPin)) {
        context->SpuriousInterrupts++;
        return FALSE;
    }

    (void)AppleGpioMaskInterrupt(&context->NubGpioIo,
                                 context->Board->ReadyPin);
    (void)AppleGpioAcknowledgeInterrupt(&context->NubGpioIo,
                                        context->Board->ReadyPin);
    context->InterruptsHandled++;

    if (context->InputEnabled) {
        if (WdfInterruptQueueWorkItemForIsr(Interrupt))
            context->InterruptWorkItemsQueued++;
        else
            context->InterruptWorkItemsCoalesced++;
    }
    return TRUE;
}

BOOLEAN
AppleSpi3EvtSpiInterruptIsr(
    WDFINTERRUPT Interrupt,
    ULONG MessageId
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(device);

    UNREFERENCED_PARAMETER(MessageId);
    if (!AppleSpiControllerServiceInterrupt(&context->SpiIo))
        return FALSE;

    context->SpiInterruptsHandled++;
    (void)WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID
AppleSpi3EvtSpiInterruptDpc(
    WDFINTERRUPT Interrupt,
    WDFOBJECT AssociatedObject
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(device);

    UNREFERENCED_PARAMETER(AssociatedObject);
    KeSetEvent(&context->SpiCompletion, IO_NO_INCREMENT, FALSE);
}

VOID
AppleSpi3EvtInterruptWorkItem(
    WDFINTERRUPT Interrupt,
    WDFOBJECT AssociatedObject
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(device);

    UNREFERENCED_PARAMETER(AssociatedObject);
    context->InterruptWorkItemsRun++;

    if (context->InputEnabled) {
        ULONG prevReports = context->ReportsSubmitted;
        ULONG prevResets = context->TrackpadResets;
        BOOLEAN wasEnabled = context->InputEnabled;

        WdfWaitLockAcquire(context->TransportLock, NULL);
        AppleSpi3DrainInput(context);
        WdfWaitLockRelease(context->TransportLock);

        if ((!context->StatusFirstReportLogged &&
             context->ReportsSubmitted > prevReports) ||
            context->TrackpadResets != prevResets ||
            (wasEnabled && !context->InputEnabled)) {
            if (context->ReportsSubmitted > 0U)
                context->StatusFirstReportLogged = TRUE;
            AppleSpi3WriteStatus(context, STATUS_SUCCESS);
        }
    }

    WdfInterruptAcquireLock(Interrupt);
    if (context->InputEnabled) {
        (void)AppleGpioAcknowledgeInterrupt(&context->NubGpioIo,
                                            context->Board->ReadyPin);
        (void)AppleGpioConfigureInterruptLevelLow(
            &context->NubGpioIo, context->Board->ReadyPin,
            context->Board->ReadyInterruptGroup);
    }
    WdfInterruptReleaseLock(Interrupt);
}

NTSTATUS
AppleSpi3EvtInterruptEnable(
    WDFINTERRUPT Interrupt,
    WDFDEVICE AssociatedDevice
    )
{
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(AssociatedDevice);
    APPLE_GPIO_STATUS gpioStatus;

    UNREFERENCED_PARAMETER(Interrupt);
    (void)AppleGpioAcknowledgeInterrupt(&context->NubGpioIo,
                                        context->Board->ReadyPin);
    gpioStatus = AppleGpioConfigureInterruptLevelLow(
        &context->NubGpioIo, context->Board->ReadyPin,
        context->Board->ReadyInterruptGroup);
    if (gpioStatus == AppleGpioSuccess) {
        (void)AppleGpioAcknowledgeInterrupt(&context->NubGpioIo,
                                            context->Board->ReadyPin);
    }
    SPI3_LOG(gpioStatus == AppleGpioSuccess ? DPFLTR_INFO_LEVEL :
             DPFLTR_ERROR_LEVEL,
             "stage=interrupt enabled gpio-status=%u\n",
             (unsigned int)gpioStatus);
    return gpioStatus == AppleGpioSuccess ? STATUS_SUCCESS :
        STATUS_DEVICE_CONFIGURATION_ERROR;
}

NTSTATUS
AppleSpi3EvtInterruptDisable(
    WDFINTERRUPT Interrupt,
    WDFDEVICE AssociatedDevice
    )
{
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(AssociatedDevice);

    UNREFERENCED_PARAMETER(Interrupt);
    context->InputEnabled = FALSE;
    (void)AppleGpioMaskInterrupt(&context->NubGpioIo,
                                 context->Board->ReadyPin);
    (void)AppleGpioAcknowledgeInterrupt(&context->NubGpioIo,
                                        context->Board->ReadyPin);
    return STATUS_SUCCESS;
}

static VOID
AppleSpi3UnmapResource(
    PAPPLE_SPI3_MMIO_CONTEXT Mmio
    )
{
    if (Mmio->Base != NULL) {
        MmUnmapIoSpace(Mmio->Base, Mmio->Length);
        Mmio->Base = NULL;
        Mmio->Length = 0;
    }
}

static NTSTATUS
AppleSpi3RunProbe(
    PAPPLE_SPI3_DIAG_CONTEXT Context
    )
{
    APPLE_SPI_CONTROLLER_STATUS controllerStatus;
    APPLE_GPIO_STATUS gpioStatus;
    APPLE_SPI_HID_STATUS hidStatus;
    APPLE_SPI_HID_TRANSPORT_IO transportIo;
    LARGE_INTEGER frequency;
#if APPLE_SPI3_ENABLE_DIAGNOSTICS
    ULONG index;
#endif

    (void)KeQueryPerformanceCounter(&frequency);
    Context->Spi.PerformanceFrequency = frequency;
    Context->ApGpio.PerformanceFrequency = Context->Spi.PerformanceFrequency;
    Context->NubGpio.PerformanceFrequency = Context->Spi.PerformanceFrequency;

    Context->SpiIo.Context = &Context->Spi;
    Context->SpiIo.Read32 = AppleSpi3Read32;
    Context->SpiIo.Write32 = AppleSpi3Write32;
    Context->SpiIo.GetTimeUs = AppleSpi3GetTimeUs;
    Context->SpiIo.StallUs = AppleSpi3DelayUs;
    /*
     * KMDF enables the interrupt objects only after EvtDeviceD0Entry
     * returns. Keep the finite reset/discovery/VHF bootstrap on the polling
     * fallback; EvtDeviceD0EntryPostInterruptsEnabled switches subsequent
     * transfers to controller-interrupt completion.
     *
     * Clear these explicitly on every D0 entry because PrepareHardware is
     * not guaranteed to run between ordinary D-state transitions.
     */
    Context->SpiIo.ResetCompletion = NULL;
    Context->SpiIo.WaitForCompletion = NULL;

    Context->ApGpioIo.Context = &Context->ApGpio;
    Context->ApGpioIo.Read32 = AppleSpi3Read32;
    Context->ApGpioIo.Write32 = AppleSpi3Write32;
    Context->ApGpioIo.StallUs = AppleSpi3DelayUs;

    Context->NubGpioIo.Context = &Context->NubGpio;
    Context->NubGpioIo.Read32 = AppleSpi3Read32;
    Context->NubGpioIo.Write32 = AppleSpi3Write32;
    Context->NubGpioIo.StallUs = AppleSpi3DelayUs;

    SPI3_LOG(DPFLTR_INFO_LEVEL, "%s", "stage=nub-input begin\n");
    gpioStatus = AppleGpioConfigureInput(&Context->NubGpioIo,
                                         Context->Board->ReadyPin);
    if (gpioStatus != AppleGpioSuccess) {
        SPI3_LOG(DPFLTR_ERROR_LEVEL, "stage=nub-input failed status=%u\n",
                 (unsigned int)gpioStatus);
        return STATUS_IO_DEVICE_ERROR;
    }

    SPI3_LOG(DPFLTR_INFO_LEVEL, "%s", "stage=reset begin\n");
    gpioStatus = AppleSpiHidReset(&Context->ApGpioIo,
                                  Context->Board->EnablePin);
    if (gpioStatus != AppleGpioSuccess) {
        SPI3_LOG(DPFLTR_ERROR_LEVEL, "stage=reset failed status=%u\n",
                 (unsigned int)gpioStatus);
        return STATUS_IO_DEVICE_ERROR;
    }
    SPI3_LOG(DPFLTR_INFO_LEVEL, "%s", "stage=reset success\n");

    SPI3_LOG(DPFLTR_INFO_LEVEL, "%s", "stage=spi-init begin\n");
    controllerStatus = AppleSpiControllerInitialize(&Context->SpiIo,
                                                     Context->Board->ClkRefHz,
                                                     APPLE_SPI_BUS_HZ);
    if (controllerStatus != AppleSpiControllerSuccess) {
        SPI3_LOG(DPFLTR_ERROR_LEVEL, "stage=spi-init failed status=%u\n",
                 (unsigned int)controllerStatus);
        return STATUS_IO_DEVICE_ERROR;
    }
    SPI3_LOG(DPFLTR_INFO_LEVEL, "stage=spi-init success divider=%lu\n",
             (ULONG)((Context->Board->ClkRefHz + APPLE_SPI_BUS_HZ - 1U) /
                     APPLE_SPI_BUS_HZ));

    RtlZeroMemory(&transportIo, sizeof(transportIo));
    transportIo.Context = Context;
    transportIo.Transfer = AppleSpi3TransportTransfer;
    transportIo.SetChipSelect = AppleSpi3TransportSetChipSelect;
    transportIo.StallUs = AppleSpi3DelayUs;
    transportIo.GetTimeUs = AppleSpi3TransportGetTimeUs;
    transportIo.IsReady = AppleSpi3IsReady;
    AppleSpiHidDeviceInitialize(&Context->Hid, &transportIo);

    SPI3_LOG(DPFLTR_INFO_LEVEL, "%s", "stage=discovery begin\n");
    hidStatus = AppleSpiHidDiscover(&Context->Hid);
    if (hidStatus != AppleSpiHidSuccess) {
        SPI3_LOG(DPFLTR_ERROR_LEVEL,
                 "stage=discovery failed status=%u substage=%s index=%u "
                 "ready=%u requests=%lu packets=%lu last-flags=%02x "
                 "last-device=%02x last-length=%u write-status-mismatches=%lu\n",
                 (unsigned int)hidStatus,
                 AppleSpi3DiscoveryStageName(Context->Hid.DiscoveryStage),
                 Context->Hid.DiscoveryIndex, AppleSpi3IsReady(Context),
                 Context->Hid.RequestsSent, Context->Hid.PacketsRead,
                 Context->Hid.LastPacketFlags, Context->Hid.LastPacketDevice,
                 Context->Hid.LastPacketLength,
                 Context->Hid.WriteStatusMismatches);
        SPI3_LOG(DPFLTR_ERROR_LEVEL,
                 "stage=discovery management-interface-status=%u\n",
                 (unsigned int)Context->Hid.ManagementInterfaceStatus);
        SPI3_LOG(DPFLTR_ERROR_LEVEL,
                 "stage=discovery last-message count=%lu flags=%02x "
                 "packet-device=%02x type=%02x subtype=%02x device=%02x "
                 "id=%u payload-length=%u\n",
                 Context->Hid.CompleteMessages,
                 Context->Hid.LastMessageFlags,
                 Context->Hid.LastMessagePacketDevice,
                 Context->Hid.LastMessageType,
                 Context->Hid.LastMessageSubtype,
                 Context->Hid.LastMessageDevice,
                 Context->Hid.LastMessageId,
                 Context->Hid.LastMessagePayloadLength);
        SPI3_LOG(DPFLTR_ERROR_LEVEL, "%s",
                 "stage=probe complete result=failed\n");
        return STATUS_IO_DEVICE_ERROR;
    }

    SPI3_LOG(DPFLTR_INFO_LEVEL,
             "stage=discovery device-success count=%u vid=%04x pid=%04x "
             "version=%04x write-status-mismatches=%lu\n",
             Context->Hid.NumberOfDevices, Context->Hid.VendorId,
             Context->Hid.ProductId, Context->Hid.VersionNumber,
             Context->Hid.WriteStatusMismatches);
    SPI3_LOG(DPFLTR_INFO_LEVEL,
             "stage=discovery management-interface-status=%u\n",
             (unsigned int)Context->Hid.ManagementInterfaceStatus);
#if APPLE_SPI3_ENABLE_DIAGNOSTICS
    for (index = APPLE_SPI_DEVICE_KEYBOARD;
         index <= APPLE_SPI_DEVICE_TRACKPAD; index++) {
        APPLE_SPI_HID_INTERFACE *interface = &Context->Hid.Interfaces[index];

        SPI3_LOG(DPFLTR_INFO_LEVEL,
                 "stage=discovery interface=%lu number=%u country=%u "
                 "max-in=%u max-out=%u max-control=%u descriptor=%u\n",
                 index, interface->InterfaceNumber, interface->CountryCode,
                 interface->MaximumInputReportLength,
                 interface->MaximumOutputReportLength,
                 interface->MaximumControlReportLength,
                 interface->ReportDescriptorLength);
    }
#endif
    SPI3_LOG(DPFLTR_INFO_LEVEL, "%s", "stage=discovery success\n");
    {
        NTSTATUS status = AppleSpi3StartVhf(Context);

        if (!NT_SUCCESS(status)) {
            SPI3_LOG(DPFLTR_ERROR_LEVEL,
                     "stage=probe complete result=vhf-failed status=%08lx\n",
                     status);
            return status;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleSpi3EvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleSpi3EvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_INTERRUPT_CONFIG interruptConfig;
    WDF_OBJECT_ATTRIBUTES workItemAttributes;
    WDF_WORKITEM_CONFIG workItemConfig;
    PAPPLE_SPI3_DIAG_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleSpi3EvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleSpi3EvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleSpi3EvtD0Entry;
    callbacks.EvtDeviceD0EntryPostInterruptsEnabled =
        AppleSpi3EvtD0EntryPostInterruptsEnabled;
    callbacks.EvtDeviceD0Exit = AppleSpi3EvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                             APPLE_SPI3_DIAG_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleSpi3GetContext(device);
    context->Device = device;
    KeInitializeEvent(&context->SpiCompletion, NotificationEvent, FALSE);
    KeInitializeSpinLock(&context->VhfOperationLock);
    InitializeListHead(&context->VhfOperationQueue);
    WDF_OBJECT_ATTRIBUTES_INIT(&workItemAttributes);
    workItemAttributes.ParentObject = device;
    WDF_WORKITEM_CONFIG_INIT(&workItemConfig, AppleSpi3EvtVhfWorkItem);
    status = WdfWorkItemCreate(&workItemConfig, &workItemAttributes,
                               &context->VhfWorkItem);
    if (!NT_SUCCESS(status))
        return status;
    WDF_OBJECT_ATTRIBUTES_INIT(&workItemAttributes);
    workItemAttributes.ParentObject = device;
    WDF_WORKITEM_CONFIG_INIT(&workItemConfig, AppleSpi3EvtKblWorkItem);
    status = WdfWorkItemCreate(&workItemConfig, &workItemAttributes,
                               &context->KblWorkItem);
    if (!NT_SUCCESS(status))
        return status;
    WDF_OBJECT_ATTRIBUTES_INIT(&workItemAttributes);
    workItemAttributes.ParentObject = device;
    status = WdfWaitLockCreate(&workItemAttributes, &context->KblLock);
    if (!NT_SUCCESS(status))
        return status;
    WDF_OBJECT_ATTRIBUTES_INIT(&workItemAttributes);
    workItemAttributes.ParentObject = device;
    status = WdfWaitLockCreate(&workItemAttributes, &context->TransportLock);
    if (!NT_SUCCESS(status))
        return status;
    {
        WDF_IO_QUEUE_CONFIG queueConfig;
        WDF_OBJECT_ATTRIBUTES queueAttributes;
        UNICODE_STRING symlinkName;

        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(
            &queueConfig, WdfIoQueueDispatchParallel);
        queueConfig.EvtIoDeviceControl = AppleSpi3EvtIoDeviceControl;
        WDF_OBJECT_ATTRIBUTES_INIT(&queueAttributes);
        queueAttributes.ExecutionLevel = WdfExecutionLevelPassive;
        status = WdfIoQueueCreate(device, &queueConfig,
                                  &queueAttributes, WDF_NO_HANDLE);
        if (!NT_SUCCESS(status))
            return status;
        RtlInitUnicodeString(&symlinkName, APPLE_SPI3_KBD_SYMLINK_NAME);
        (void)WdfDeviceCreateSymbolicLink(device, &symlinkName);
        (void)WdfDeviceCreateDeviceInterface(
            device, &kAppleSpi3KbdInterfaceGuid, NULL);
    }
    WDF_INTERRUPT_CONFIG_INIT(&interruptConfig, AppleSpi3EvtInterruptIsr,
                              NULL);
    interruptConfig.EvtInterruptEnable = AppleSpi3EvtInterruptEnable;
    interruptConfig.EvtInterruptDisable = AppleSpi3EvtInterruptDisable;
    interruptConfig.EvtInterruptWorkItem = AppleSpi3EvtInterruptWorkItem;
    interruptConfig.PassiveHandling = WdfTrue;
    interruptConfig.AutomaticSerialization = WdfFalse;
    status = WdfInterruptCreate(device, &interruptConfig,
                                WDF_NO_OBJECT_ATTRIBUTES,
                                &context->InputInterrupt);
    if (!NT_SUCCESS(status))
        return status;

    WDF_INTERRUPT_CONFIG_INIT(&interruptConfig,
                              AppleSpi3EvtSpiInterruptIsr,
                              AppleSpi3EvtSpiInterruptDpc);
    interruptConfig.AutomaticSerialization = WdfFalse;
    return WdfInterruptCreate(device, &interruptConfig,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              &context->SpiInterrupt);
}

NTSTATUS
AppleSpi3EvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    ULONG interruptResources = 0;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    context->InputEnabled = FALSE;
    context->VhfOperationsAccepted = FALSE;
    context->VhfWorkItemScheduled = FALSE;
    context->KeyboardVhf = NULL;
    context->TrackpadVhf = NULL;
    context->ReportsSubmitted = 0;
    context->ReportErrors = 0;
    context->ConsecutiveReadErrors = 0;
    context->KeyboardReportErrors = 0;
    context->TrackpadReportErrors = 0;
    context->SubmitErrors = 0;
    context->SpiInterruptsHandled = 0;
    context->SpiInterruptWaits = 0;
    context->SpiInterruptTimeouts = 0;
    context->InterruptsHandled = 0;
    context->SpuriousInterrupts = 0;
    context->InterruptWorkItemsQueued = 0;
    context->InterruptWorkItemsCoalesced = 0;
    context->InterruptWorkItemsRun = 0;
    context->Board = NULL;
    RtlZeroMemory(&context->Spi, sizeof(context->Spi));
    RtlZeroMemory(&context->ApGpio, sizeof(context->ApGpio));
    RtlZeroMemory(&context->NubGpio, sizeof(context->NubGpio));
    RtlZeroMemory(&context->SpiIo, sizeof(context->SpiIo));
    RtlZeroMemory(&context->ApGpioIo, sizeof(context->ApGpioIo));
    RtlZeroMemory(&context->NubGpioIo, sizeof(context->NubGpioIo));
    RtlZeroMemory(&context->Hid, sizeof(context->Hid));

    for (index = 0; index < count && context->Board == NULL; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor;
        ULONGLONG address;
        ULONG profileIndex;

        descriptor = WdfCmResourceListGetDescriptor(ResourcesTranslated, index);
        if (descriptor == NULL || descriptor->Type != CmResourceTypeMemory)
            continue;

        address = (ULONGLONG)descriptor->u.Memory.Start.QuadPart;
        for (profileIndex = 0;
             profileIndex < RTL_NUMBER_OF(AppleSpi3BoardProfiles);
             profileIndex++) {
            if (address == AppleSpi3BoardProfiles[profileIndex].SpiPa) {
                context->Board = &AppleSpi3BoardProfiles[profileIndex];
                break;
            }
        }
    }

    if (context->Board == NULL) {
        SPI3_LOG(DPFLTR_ERROR_LEVEL, "%s", "unsupported SPI3 board resources\n");
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor;
        ULONGLONG address;
        PAPPLE_SPI3_MMIO_CONTEXT target = NULL;
        ULONG minimumLength = APPLE_MMIO_LENGTH;

        descriptor = WdfCmResourceListGetDescriptor(ResourcesTranslated, index);
        if (descriptor == NULL)
            continue;
        if (descriptor->Type == CmResourceTypeInterrupt) {
            interruptResources++;
            continue;
        }
        if (descriptor->Type != CmResourceTypeMemory)
            continue;

        address = (ULONGLONG)descriptor->u.Memory.Start.QuadPart;
        if (address == context->Board->SpiPa) {
            target = &context->Spi;
        } else if (address == context->Board->ApGpioPa) {
            target = &context->ApGpio;
            minimumLength = context->Board->ApGpioMinLength;
        } else if (address == context->Board->NubGpioPa) {
            target = &context->NubGpio;
        } else {
            continue;
        }

        status = AppleSpi3MapResource(target, descriptor, minimumLength);
        SPI3_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                 "resource PA=%08lx:%08lx length=0x%lx status=%08lx\n",
                 descriptor->u.Memory.Start.HighPart,
                 descriptor->u.Memory.Start.LowPart,
                 descriptor->u.Memory.Length, status);
        if (!NT_SUCCESS(status))
            goto Exit;
    }

    SPI3_LOG(DPFLTR_INFO_LEVEL, "resource interrupt-count=%lu\n",
             interruptResources);
    if (context->Spi.Base == NULL || context->ApGpio.Base == NULL ||
        context->NubGpio.Base == NULL || interruptResources != 2) {
        SPI3_LOG(DPFLTR_ERROR_LEVEL,
                 "missing resources spi=%u apgpio=%u nubgpio=%u "
                 "interrupt-count=%lu\n",
                 context->Spi.Base != NULL, context->ApGpio.Base != NULL,
                 context->NubGpio.Base != NULL, interruptResources);
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

Exit:
    if (!NT_SUCCESS(status)) {
        AppleSpi3UnmapResource(&context->NubGpio);
        AppleSpi3UnmapResource(&context->ApGpio);
        AppleSpi3UnmapResource(&context->Spi);
    }
    return status;
}

NTSTATUS
AppleSpi3EvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);
    status = AppleSpi3RunProbe(context);
    if (!NT_SUCCESS(status)) {
        AppleSpi3WriteStatus(context, status);
        AppleSpi3SetVhfOperationsAccepted(context, FALSE);
        WdfWorkItemFlush(context->VhfWorkItem);
        AppleSpi3DeleteVhfDevices(context);
        return status;
    }

    context->ReportsSubmitted = 0;
    context->ReportErrors = 0;
    context->ConsecutiveReadErrors = 0;
    context->KeyboardReportErrors = 0;
    context->TrackpadReportErrors = 0;
    context->TrackpadResets = 0;
    context->SubmitErrors = 0;
    context->StatusFirstReportLogged = FALSE;
    context->InputEnabled = TRUE;
    AppleSpi3SetVhfOperationsAccepted(context, TRUE);
    AppleSpi3WriteStatus(context, STATUS_SUCCESS);
    SPI3_LOG(DPFLTR_INFO_LEVEL, "%s", "stage=interrupt ready\n");
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSpi3EvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);
    context->InputEnabled = FALSE;
    (void)InterlockedExchange(&context->KblPendingDelta, 0);
    if (context->Board != NULL) {
        (void)AppleGpioMaskInterrupt(&context->NubGpioIo,
                                     context->Board->ReadyPin);
    }
    WdfWaitLockAcquire(context->TransportLock, NULL);
    context->InputEnabled = FALSE;
    context->SpiIo.ResetCompletion = NULL;
    context->SpiIo.WaitForCompletion = NULL;
    WdfWaitLockRelease(context->TransportLock);
    AppleSpi3SetVhfOperationsAccepted(context, FALSE);
    WdfWorkItemFlush(context->VhfWorkItem);
    WdfWorkItemFlush(context->KblWorkItem);
    AppleSpi3CloseKblTarget(context);
    AppleSpi3DeleteVhfDevices(context);
    SPI3_LOG(DPFLTR_INFO_LEVEL,
             "stage=interrupt stopped irqs=%lu spurious=%lu queued=%lu "
             "coalesced=%lu work=%lu spi-irqs=%lu spi-waits=%lu "
             "spi-timeouts=%lu submitted=%lu errors=%lu keyboard=%lu "
             "trackpad=%lu resets=%lu submit=%lu\n",
             context->InterruptsHandled, context->SpuriousInterrupts,
             context->InterruptWorkItemsQueued,
             context->InterruptWorkItemsCoalesced,
             context->InterruptWorkItemsRun,
             context->SpiInterruptsHandled,
             context->SpiInterruptWaits,
             context->SpiInterruptTimeouts,
             context->ReportsSubmitted, context->ReportErrors,
             context->KeyboardReportErrors, context->TrackpadReportErrors,
             context->TrackpadResets, context->SubmitErrors);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSpi3EvtD0EntryPostInterruptsEnabled(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(Device);

    UNREFERENCED_PARAMETER(PreviousState);
    WdfWaitLockAcquire(context->TransportLock, NULL);
    AppleSpiControllerDisableInterrupts(&context->SpiIo);
    KeClearEvent(&context->SpiCompletion);
    context->SpiIo.ResetCompletion = AppleSpi3ResetSpiCompletion;
    context->SpiIo.WaitForCompletion = AppleSpi3WaitForSpiCompletion;
    WdfWaitLockRelease(context->TransportLock);
    SPI3_LOG(DPFLTR_INFO_LEVEL, "%s",
             "stage=spi-completion bootstrap=polling runtime=interrupt\n");
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSpi3EvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SPI3_DIAG_CONTEXT context = AppleSpi3GetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    context->InputEnabled = FALSE;
    (void)InterlockedExchange(&context->KblPendingDelta, 0);
    if (context->Board != NULL) {
        (void)AppleGpioMaskInterrupt(&context->NubGpioIo,
                                     context->Board->ReadyPin);
    }
    WdfWaitLockAcquire(context->TransportLock, NULL);
    context->InputEnabled = FALSE;
    context->SpiIo.ResetCompletion = NULL;
    context->SpiIo.WaitForCompletion = NULL;
    WdfWaitLockRelease(context->TransportLock);
    AppleSpi3SetVhfOperationsAccepted(context, FALSE);
    WdfWorkItemFlush(context->VhfWorkItem);
    WdfWorkItemFlush(context->KblWorkItem);
    AppleSpi3CloseKblTarget(context);
    AppleSpi3DeleteVhfDevices(context);
    AppleSpi3UnmapResource(&context->NubGpio);
    AppleSpi3UnmapResource(&context->ApGpio);
    AppleSpi3UnmapResource(&context->Spi);
    return STATUS_SUCCESS;
}
