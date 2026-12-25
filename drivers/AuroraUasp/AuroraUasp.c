/* SPDX-License-Identifier: MIT */
/*
 * AuroraUasp.c - Clean-room 64-bit-DMA-safe USB Attached SCSI (UAS)
 * StorPort virtual miniport for Windows ARM64 on Apple Silicon.
 */

#include "AuroraUasp.h"

#include <string.h>

/*
 * GUID_USB_CAPABILITY_STATIC_STREAMS from usbdlib.h, defined locally so we
 * do not need <initguid.h> side effects across WDK headers.
 */
static const GUID kAuroraGuidUsbStaticStreams = {
    0x09051e1f, 0x0dc9, 0x4e6b,
    { 0x8b, 0x12, 0x96, 0x0c, 0xbd, 0x81, 0xaa, 0x8f }
};

static WCHAR gAuroraServiceKeyPath[256];
static USHORT gAuroraServiceKeyLen = 0;

static VOID
AuroraUaspDiagFlushSync(_In_ PAURORA_UASP_ADAPTER Adapter)
{
    UNICODE_STRING keyName;
    UNICODE_STRING valName;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    WCHAR paramsPath[300];
    PCHAR snapshot;
    ULONG len = 0;
    KIRQL oldIrql;
    NTSTATUS st;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || gAuroraServiceKeyLen == 0)
        return;

    snapshot = (PCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                      AURORA_UASP_DIAG_BUF_SIZE,
                                      AURORA_UASP_POOL_TAG);
    if (snapshot == NULL)
        return;

    KeAcquireSpinLock(&Adapter->DiagLock, &oldIrql);
    len = Adapter->DiagLen;
    if (len >= AURORA_UASP_DIAG_BUF_SIZE)
        len = AURORA_UASP_DIAG_BUF_SIZE - 1u;
    if (len > 0)
        RtlCopyMemory(snapshot, Adapter->DiagBuf, len);
    snapshot[len] = '\0';
    KeReleaseSpinLock(&Adapter->DiagLock, oldIrql);

    st = RtlStringCbPrintfW(paramsPath, sizeof(paramsPath),
                            L"%ws\\Parameters", gAuroraServiceKeyPath);
    if (!NT_SUCCESS(st)) {
        ExFreePoolWithTag(snapshot, AURORA_UASP_POOL_TAG);
        return;
    }

    RtlInitUnicodeString(&keyName, paramsPath);
    InitializeObjectAttributes(&oa, &keyName,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL, NULL);
    st = ZwCreateKey(&hKey, KEY_SET_VALUE, &oa, 0, NULL,
                     REG_OPTION_NON_VOLATILE, NULL);
    if (NT_SUCCESS(st)) {
        RtlInitUnicodeString(&valName, L"DiagLog");
        (VOID)ZwSetValueKey(hKey, &valName, 0, REG_BINARY, snapshot, len);
        ZwClose(hKey);
    }
    ExFreePoolWithTag(snapshot, AURORA_UASP_POOL_TAG);
}

static VOID
AuroraUaspDiagAppend(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PCSTR Format,
    ...)
{
    CHAR line[256];
    va_list ap;
    NTSTATUS st;
    SIZE_T lineLen = 0;
    KIRQL oldIrql;

    va_start(ap, Format);
    st = RtlStringCbVPrintfA(line, sizeof(line), Format, ap);
    va_end(ap);
    if (!NT_SUCCESS(st) && st != STATUS_BUFFER_OVERFLOW)
        return;
    line[sizeof(line) - 1u] = '\0';
    (VOID)RtlStringCbLengthA(line, sizeof(line), &lineLen);

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "AuroraUasp: %s", line);

    if (Adapter == NULL || lineLen == 0)
        return;

    KeAcquireSpinLock(&Adapter->DiagLock, &oldIrql);
    if (Adapter->DiagLen + (ULONG)lineLen < AURORA_UASP_DIAG_BUF_SIZE - 1u) {
        RtlCopyMemory(&Adapter->DiagBuf[Adapter->DiagLen], line, lineLen);
        Adapter->DiagLen += (ULONG)lineLen;
        Adapter->DiagBuf[Adapter->DiagLen] = '\0';
    }
    KeReleaseSpinLock(&Adapter->DiagLock, oldIrql);
}

/* Forward declarations */
static VOID AuroraUaspSlotReleaseRef(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PAURORA_UASP_CMD_SLOT Slot);

static VOID AuroraUaspCancelAllSlots(_In_ PAURORA_UASP_ADAPTER Adapter);

static VOID AuroraUaspScheduleRecovery(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ LONG Flags);

static IO_WORKITEM_ROUTINE AuroraUaspRecoveryWorker;

static NTSTATUS AuroraUaspSubmitDataIrp(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PAURORA_UASP_CMD_SLOT Slot);

static NTSTATUS AuroraUaspSubmitStatusIrp(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PAURORA_UASP_CMD_SLOT Slot);

/* =========================================================================
 * Helper utilities
 * ========================================================================= */

static aurora_uasp_urb_outcome
AuroraUaspClassifyUrbStatus(
    _In_ NTSTATUS NtStatus,
    _In_ USBD_STATUS UsbdStatus)
{
    if (NT_SUCCESS(NtStatus) && USBD_SUCCESS(UsbdStatus))
        return AURORA_URB_OK;

    if (NtStatus == STATUS_CANCELLED || UsbdStatus == USBD_STATUS_CANCELED)
        return AURORA_URB_CANCELLED;

    if (NtStatus == STATUS_NO_SUCH_DEVICE ||
        NtStatus == STATUS_DEVICE_NOT_CONNECTED ||
        NtStatus == STATUS_DEVICE_DOES_NOT_EXIST ||
        NtStatus == STATUS_DEVICE_REMOVED ||
        UsbdStatus == USBD_STATUS_DEVICE_GONE)
        return AURORA_URB_DEVICE_GONE;

    if (UsbdStatus == USBD_STATUS_STALL_PID ||
        UsbdStatus == USBD_STATUS_ENDPOINT_HALTED)
        return AURORA_URB_STALL;

    if (UsbdStatus == USBD_STATUS_BABBLE_DETECTED ||
        UsbdStatus == USBD_STATUS_BUFFER_OVERRUN)
        return AURORA_URB_BABBLE;

    return AURORA_URB_ERROR;
}

static USBD_PIPE_HANDLE
AuroraUaspGetPipeHandleForTag(
    _In_ const AURORA_UASP_PIPE *Pipe,
    _In_ USHORT Tag)
{
    if (Pipe->Streams != NULL && Pipe->StreamCount > 0 &&
        Tag >= 1 && (ULONG)Tag <= Pipe->StreamCount) {
        return Pipe->Streams[Tag - 1].PipeHandle;
    }
    return Pipe->DefaultPipeHandle;
}

static NTSTATUS
AuroraUaspSyncCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context)
{
    PKEVENT event = (PKEVENT)Context;

    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    if (event != NULL)
        KeSetEvent(event, IO_NO_INCREMENT, FALSE);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

/*
 * Send a synchronous internal USB IOCTL (with optional URB) at PASSIVE_LEVEL,
 * with a bounded timeout so a wedged device never hangs PnP or recovery.
 */
static NTSTATUS
AuroraUaspSendSyncUsbIoctl(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ ULONG IoControlCode,
    _In_opt_ PURB Urb,
    _In_ ULONG TimeoutMs)
{
    PIRP irp;
    PIO_STACK_LOCATION nextSp;
    KEVENT event;
    LARGE_INTEGER timeout;
    NTSTATUS status;

    if (Adapter->LowerDeviceObject == NULL)
        return STATUS_NO_SUCH_DEVICE;

    irp = IoAllocateIrp(Adapter->LowerDeviceObject->StackSize, FALSE);
    if (irp == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    KeInitializeEvent(&event, NotificationEvent, FALSE);

    nextSp = IoGetNextIrpStackLocation(irp);
    nextSp->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    nextSp->Parameters.DeviceIoControl.IoControlCode = IoControlCode;

    if (Urb != NULL) {
        if (Adapter->UsbdHandle != NULL) {
            USBD_AssignUrbToIoStackLocation(Adapter->UsbdHandle, nextSp, Urb);
        } else {
            nextSp->Parameters.Others.Argument1 = Urb;
        }
    }

    IoSetCompletionRoutine(irp, AuroraUaspSyncCompletion, &event,
                           TRUE, TRUE, TRUE);

    status = IoCallDriver(Adapter->LowerDeviceObject, irp);
    if (status == STATUS_PENDING) {
        timeout.QuadPart = -((LONGLONG)TimeoutMs * 10000LL);
        status = KeWaitForSingleObject(&event, Executive, KernelMode,
                                       FALSE, &timeout);
        if (status == STATUS_TIMEOUT) {
            IoCancelIrp(irp);
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
            status = STATUS_IO_TIMEOUT;
        } else {
            status = irp->IoStatus.Status;
        }
    } else {
        /* Completion routine ran synchronously; still respect IoStatus. */
        status = irp->IoStatus.Status;
    }

    IoFreeIrp(irp);
    return status;
}

static NTSTATUS
AuroraUaspSendSyncUrb(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PURB Urb,
    _In_ ULONG TimeoutMs)
{
    return AuroraUaspSendSyncUsbIoctl(Adapter, IOCTL_INTERNAL_USB_SUBMIT_URB,
                                      Urb, TimeoutMs);
}

static NTSTATUS
AuroraUaspGetDescriptorSync(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ UCHAR DescriptorType,
    _In_ UCHAR Index,
    _Out_writes_bytes_(BufferLength) PVOID Buffer,
    _In_ ULONG BufferLength,
    _Out_opt_ PULONG BytesReturned)
{
    PURB urb = NULL;
    NTSTATUS status;

    if (BytesReturned != NULL)
        *BytesReturned = 0;

    status = USBD_UrbAllocate(Adapter->UsbdHandle, &urb);
    if (!NT_SUCCESS(status))
        return status;

    UsbBuildGetDescriptorRequest(
        urb,
        (USHORT)sizeof(struct _URB_CONTROL_DESCRIPTOR_REQUEST),
        DescriptorType,
        Index,
        0,
        Buffer,
        NULL,
        BufferLength,
        NULL);

    status = AuroraUaspSendSyncUrb(Adapter, urb, AURORA_UASP_SYNC_TIMEOUT_MS);
    if (NT_SUCCESS(status) && !USBD_SUCCESS(urb->UrbHeader.Status))
        status = STATUS_UNSUCCESSFUL;

    if (NT_SUCCESS(status) && BytesReturned != NULL)
        *BytesReturned = urb->UrbControlDescriptorRequest.TransferBufferLength;

    USBD_UrbFree(Adapter->UsbdHandle, urb);
    return status;
}

/* =========================================================================
 * USB configuration, pipe discovery, and static stream lifecycle
 * ========================================================================= */

static VOID
AuroraUaspCloseSinglePipeStreams(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _Inout_ PAURORA_UASP_PIPE Pipe,
    _In_ BOOLEAN IssueUrb)
{
    if (Pipe->Streams == NULL)
        return;

    if (IssueUrb && Pipe->DefaultPipeHandle != NULL &&
        Adapter->UsbdHandle != NULL) {
        PURB urb = NULL;
        if (NT_SUCCESS(USBD_UrbAllocate(Adapter->UsbdHandle, &urb))) {
            urb->UrbPipeRequest.Hdr.Length = sizeof(struct _URB_PIPE_REQUEST);
            urb->UrbPipeRequest.Hdr.Function = URB_FUNCTION_CLOSE_STATIC_STREAMS;
            urb->UrbPipeRequest.PipeHandle = Pipe->DefaultPipeHandle;
            (VOID)AuroraUaspSendSyncUrb(Adapter, urb, 2000u);
            USBD_UrbFree(Adapter->UsbdHandle, urb);
        }
    }

    ExFreePoolWithTag(Pipe->Streams, AURORA_UASP_POOL_TAG);
    Pipe->Streams = NULL;
    Pipe->StreamCount = 0;
}

static VOID
AuroraUaspCloseAllStreams(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ BOOLEAN IssueUrb)
{
    AuroraUaspCloseSinglePipeStreams(Adapter, &Adapter->StatusPipe, IssueUrb);
    AuroraUaspCloseSinglePipeStreams(Adapter, &Adapter->DataInPipe, IssueUrb);
    AuroraUaspCloseSinglePipeStreams(Adapter, &Adapter->DataOutPipe, IssueUrb);
    Adapter->StreamsOpen = FALSE;
}

static NTSTATUS
AuroraUaspOpenSinglePipeStreams(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _Inout_ PAURORA_UASP_PIPE Pipe,
    _In_ ULONG StreamCount)
{
    PUSBD_STREAM_INFORMATION streams;
    PURB urb = NULL;
    NTSTATUS status;
    ULONG i;

    streams = (PUSBD_STREAM_INFORMATION)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)StreamCount * sizeof(USBD_STREAM_INFORMATION),
        AURORA_UASP_POOL_TAG);
    if (streams == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    status = USBD_UrbAllocate(Adapter->UsbdHandle, &urb);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(streams, AURORA_UASP_POOL_TAG);
        return status;
    }

    urb->UrbOpenStaticStreams.Hdr.Length =
        sizeof(struct _URB_OPEN_STATIC_STREAMS);
    urb->UrbOpenStaticStreams.Hdr.Function = URB_FUNCTION_OPEN_STATIC_STREAMS;
    urb->UrbOpenStaticStreams.PipeHandle = Pipe->DefaultPipeHandle;
    urb->UrbOpenStaticStreams.NumberOfStreams = StreamCount;
    urb->UrbOpenStaticStreams.StreamInfoVersion =
        URB_OPEN_STATIC_STREAMS_VERSION_100;
    urb->UrbOpenStaticStreams.StreamInfoSize = sizeof(USBD_STREAM_INFORMATION);
    urb->UrbOpenStaticStreams.Streams = streams;

    status = AuroraUaspSendSyncUrb(Adapter, urb, AURORA_UASP_SYNC_TIMEOUT_MS);
    if (NT_SUCCESS(status) && !USBD_SUCCESS(urb->UrbHeader.Status))
        status = STATUS_UNSUCCESSFUL;

    USBD_UrbFree(Adapter->UsbdHandle, urb);

    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(streams, AURORA_UASP_POOL_TAG);
        return status;
    }

    for (i = 0; i < StreamCount; i++) {
        if (streams[i].PipeHandle == NULL) {
            UASP_LOG("EP 0x%02X stream %lu returned NULL PipeHandle\n",
                     Pipe->EndpointAddress, i + 1);
            Pipe->Streams = streams;
            Pipe->StreamCount = StreamCount;
            AuroraUaspCloseSinglePipeStreams(Adapter, Pipe, TRUE);
            return STATUS_UNSUCCESSFUL;
        }
    }

    Pipe->Streams = streams;
    Pipe->StreamCount = StreamCount;
    return STATUS_SUCCESS;
}

static NTSTATUS
AuroraUaspOpenAllStreams(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ ULONG StreamCount)
{
    NTSTATUS status;

    if (StreamCount < 2u) {
        Adapter->StreamsOpen = FALSE;
        return STATUS_SUCCESS;
    }

    status = AuroraUaspOpenSinglePipeStreams(Adapter, &Adapter->StatusPipe,
                                             StreamCount);
    if (!NT_SUCCESS(status))
        goto fail;

    status = AuroraUaspOpenSinglePipeStreams(Adapter, &Adapter->DataInPipe,
                                             StreamCount);
    if (!NT_SUCCESS(status))
        goto fail;

    status = AuroraUaspOpenSinglePipeStreams(Adapter, &Adapter->DataOutPipe,
                                             StreamCount);
    if (!NT_SUCCESS(status))
        goto fail;

    Adapter->StreamsOpen = TRUE;
    return STATUS_SUCCESS;

fail:
    AuroraUaspCloseAllStreams(Adapter, TRUE);
    return status;
}

static NTSTATUS
AuroraUaspSelectUasInterface(
    _In_ PAURORA_UASP_ADAPTER Adapter)
{
    PUSB_INTERFACE_DESCRIPTOR uasIfDesc;
    USBD_INTERFACE_LIST_ENTRY ifList[2];
    PURB selectUrb = NULL;
    PUSBD_INTERFACE_INFORMATION ifInfo;
    NTSTATUS status;
    ULONG i;
    UCHAR matchedMask = 0;

    if (Adapter->ConfigDescriptor == NULL ||
        Adapter->InterfaceInfo.interface_desc_offset +
            sizeof(USB_INTERFACE_DESCRIPTOR) >
            Adapter->ConfigDescriptorLength)
        return STATUS_INVALID_PARAMETER;

    uasIfDesc = (PUSB_INTERFACE_DESCRIPTOR)(
        (PUCHAR)Adapter->ConfigDescriptor +
        Adapter->InterfaceInfo.interface_desc_offset);

    RtlZeroMemory(ifList, sizeof(ifList));
    ifList[0].InterfaceDescriptor = uasIfDesc;
    ifList[1].InterfaceDescriptor = NULL;

    status = USBD_SelectConfigUrbAllocateAndBuild(
        Adapter->UsbdHandle,
        Adapter->ConfigDescriptor,
        ifList,
        &selectUrb);
    if (!NT_SUCCESS(status)) {
        UASP_LOG("USBD_SelectConfigUrbAllocateAndBuild failed: 0x%08X\n", status);
        return status;
    }

    status = AuroraUaspSendSyncUrb(Adapter, selectUrb,
                                   AURORA_UASP_SYNC_TIMEOUT_MS);
    if (NT_SUCCESS(status) && !USBD_SUCCESS(selectUrb->UrbHeader.Status)) {
        UASP_LOG("SELECT_CONFIGURATION URB status 0x%08X\n",
                 selectUrb->UrbHeader.Status);
        status = STATUS_UNSUCCESSFUL;
    }

    if (!NT_SUCCESS(status)) {
        USBD_UrbFree(Adapter->UsbdHandle, selectUrb);
        return status;
    }

    Adapter->ConfigurationHandle =
        selectUrb->UrbSelectConfiguration.ConfigurationHandle;
    ifInfo = ifList[0].Interface;
    if (ifInfo == NULL || ifInfo->NumberOfPipes < 4u) {
        UASP_LOG("SELECT_CONFIGURATION returned %lu pipes (need 4)\n",
                 ifInfo != NULL ? ifInfo->NumberOfPipes : 0u);
        USBD_UrbFree(Adapter->UsbdHandle, selectUrb);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    for (i = 0; i < ifInfo->NumberOfPipes; i++) {
        PUSBD_PIPE_INFORMATION p = &ifInfo->Pipes[i];

        if (p->EndpointAddress == Adapter->InterfaceInfo.cmd_ep.address) {
            Adapter->CmdPipe.EndpointAddress = p->EndpointAddress;
            Adapter->CmdPipe.PipeId = AURORA_UAS_PIPE_ID_COMMAND;
            Adapter->CmdPipe.MaxPacketSize = p->MaximumPacketSize;
            Adapter->CmdPipe.DefaultPipeHandle = p->PipeHandle;
            matchedMask |= 0x01u;
        } else if (p->EndpointAddress ==
                   Adapter->InterfaceInfo.status_ep.address) {
            Adapter->StatusPipe.EndpointAddress = p->EndpointAddress;
            Adapter->StatusPipe.PipeId = AURORA_UAS_PIPE_ID_STATUS;
            Adapter->StatusPipe.MaxPacketSize = p->MaximumPacketSize;
            Adapter->StatusPipe.DefaultPipeHandle = p->PipeHandle;
            matchedMask |= 0x02u;
        } else if (p->EndpointAddress ==
                   Adapter->InterfaceInfo.data_in_ep.address) {
            Adapter->DataInPipe.EndpointAddress = p->EndpointAddress;
            Adapter->DataInPipe.PipeId = AURORA_UAS_PIPE_ID_DATA_IN;
            Adapter->DataInPipe.MaxPacketSize = p->MaximumPacketSize;
            Adapter->DataInPipe.DefaultPipeHandle = p->PipeHandle;
            matchedMask |= 0x04u;
        } else if (p->EndpointAddress ==
                   Adapter->InterfaceInfo.data_out_ep.address) {
            Adapter->DataOutPipe.EndpointAddress = p->EndpointAddress;
            Adapter->DataOutPipe.PipeId = AURORA_UAS_PIPE_ID_DATA_OUT;
            Adapter->DataOutPipe.MaxPacketSize = p->MaximumPacketSize;
            Adapter->DataOutPipe.DefaultPipeHandle = p->PipeHandle;
            matchedMask |= 0x08u;
        }
    }

    USBD_UrbFree(Adapter->UsbdHandle, selectUrb);

    if (matchedMask != 0x0Fu) {
        UASP_LOG("Failed to match all 4 UAS pipes (mask=0x%02X)\n", matchedMask);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS
AuroraUaspResetPipeSync(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ USBD_PIPE_HANDLE PipeHandle)
{
    PURB urb = NULL;
    NTSTATUS status;

    if (PipeHandle == NULL || Adapter->UsbdHandle == NULL)
        return STATUS_INVALID_PARAMETER;

    status = USBD_UrbAllocate(Adapter->UsbdHandle, &urb);
    if (!NT_SUCCESS(status))
        return status;

    urb->UrbPipeRequest.Hdr.Length = sizeof(struct _URB_PIPE_REQUEST);
    urb->UrbPipeRequest.Hdr.Function =
        URB_FUNCTION_SYNC_RESET_PIPE_AND_CLEAR_STALL;
    urb->UrbPipeRequest.PipeHandle = PipeHandle;

    status = AuroraUaspSendSyncUrb(Adapter, urb, AURORA_UASP_SYNC_TIMEOUT_MS);
    if (NT_SUCCESS(status) && !USBD_SUCCESS(urb->UrbHeader.Status))
        status = STATUS_UNSUCCESSFUL;

    USBD_UrbFree(Adapter->UsbdHandle, urb);
    return status;
}

/* =========================================================================
 * Pre-allocated Command Slot & Task Management Slot Lifecycle
 * ========================================================================= */

static VOID
AuroraUaspFreeSlots(_In_ PAURORA_UASP_ADAPTER Adapter)
{
    ULONG i;

    if (Adapter->Slots != NULL) {
        for (i = 0; i < Adapter->CmdSlotCount; i++) {
            PAURORA_UASP_CMD_SLOT s = &Adapter->Slots[i];
            if (s->PartialMdl != NULL) {
                IoFreeMdl(s->PartialMdl);
                s->PartialMdl = NULL;
            }
            if (s->CmdIrp != NULL) {
                IoFreeIrp(s->CmdIrp);
                s->CmdIrp = NULL;
            }
            if (s->StatusIrp != NULL) {
                IoFreeIrp(s->StatusIrp);
                s->StatusIrp = NULL;
            }
            if (s->DataIrp != NULL) {
                IoFreeIrp(s->DataIrp);
                s->DataIrp = NULL;
            }
            if (s->CmdUrb != NULL && Adapter->UsbdHandle != NULL) {
                USBD_UrbFree(Adapter->UsbdHandle, s->CmdUrb);
                s->CmdUrb = NULL;
            }
            if (s->StatusUrb != NULL && Adapter->UsbdHandle != NULL) {
                USBD_UrbFree(Adapter->UsbdHandle, s->StatusUrb);
                s->StatusUrb = NULL;
            }
            if (s->DataUrb != NULL && Adapter->UsbdHandle != NULL) {
                USBD_UrbFree(Adapter->UsbdHandle, s->DataUrb);
                s->DataUrb = NULL;
            }
        }
        ExFreePoolWithTag(Adapter->Slots, AURORA_UASP_POOL_TAG);
        Adapter->Slots = NULL;
    }

    if (Adapter->TmCmdIrp != NULL) {
        IoFreeIrp(Adapter->TmCmdIrp);
        Adapter->TmCmdIrp = NULL;
    }
    if (Adapter->TmStatusIrp != NULL) {
        IoFreeIrp(Adapter->TmStatusIrp);
        Adapter->TmStatusIrp = NULL;
    }
    if (Adapter->TmCmdUrb != NULL && Adapter->UsbdHandle != NULL) {
        USBD_UrbFree(Adapter->UsbdHandle, Adapter->TmCmdUrb);
        Adapter->TmCmdUrb = NULL;
    }
    if (Adapter->TmStatusUrb != NULL && Adapter->UsbdHandle != NULL) {
        USBD_UrbFree(Adapter->UsbdHandle, Adapter->TmStatusUrb);
        Adapter->TmStatusUrb = NULL;
    }
}

static NTSTATUS
AuroraUaspAllocateSlots(_In_ PAURORA_UASP_ADAPTER Adapter)
{
    CCHAR stackSize = Adapter->LowerDeviceObject->StackSize;
    ULONG i;
    NTSTATUS status;

    Adapter->Slots = (PAURORA_UASP_CMD_SLOT)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)Adapter->CmdSlotCount * sizeof(AURORA_UASP_CMD_SLOT),
        AURORA_UASP_POOL_TAG);
    if (Adapter->Slots == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    for (i = 0; i < Adapter->CmdSlotCount; i++) {
        PAURORA_UASP_CMD_SLOT s = &Adapter->Slots[i];
        s->Adapter = Adapter;
        s->SlotIndex = i;
        s->Tag = (USHORT)(AURORA_UASP_FIRST_CMD_TAG + i);
        KeInitializeSpinLock(&s->Lock);

        s->CmdIrp = IoAllocateIrp(stackSize, FALSE);
        s->StatusIrp = IoAllocateIrp(stackSize, FALSE);
        s->DataIrp = IoAllocateIrp(stackSize, FALSE);
        if (s->CmdIrp == NULL || s->StatusIrp == NULL || s->DataIrp == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }

        status = USBD_UrbAllocate(Adapter->UsbdHandle, &s->CmdUrb);
        if (!NT_SUCCESS(status))
            goto fail;
        status = USBD_UrbAllocate(Adapter->UsbdHandle, &s->StatusUrb);
        if (!NT_SUCCESS(status))
            goto fail;
        status = USBD_UrbAllocate(Adapter->UsbdHandle, &s->DataUrb);
        if (!NT_SUCCESS(status))
            goto fail;
    }

    Adapter->TmCmdIrp = IoAllocateIrp(stackSize, FALSE);
    Adapter->TmStatusIrp = IoAllocateIrp(stackSize, FALSE);
    if (Adapter->TmCmdIrp == NULL || Adapter->TmStatusIrp == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    status = USBD_UrbAllocate(Adapter->UsbdHandle, &Adapter->TmCmdUrb);
    if (!NT_SUCCESS(status))
        goto fail;
    status = USBD_UrbAllocate(Adapter->UsbdHandle, &Adapter->TmStatusUrb);
    if (!NT_SUCCESS(status))
        goto fail;

    return STATUS_SUCCESS;

fail:
    AuroraUaspFreeSlots(Adapter);
    return status;
}

/* =========================================================================
 * Asynchronous Command Slot Execution & Completion State Machine
 * ========================================================================= */

static VOID
AuroraUaspReleaseActiveIo(_In_ PAURORA_UASP_ADAPTER Adapter)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Adapter->IoGateLock, &oldIrql);
    if (InterlockedDecrement(&Adapter->ActiveIoCount) == 0)
        KeSetEvent(&Adapter->DrainEvent, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&Adapter->IoGateLock, oldIrql);
}

static VOID
AuroraUaspFinalizeSlot(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PAURORA_UASP_CMD_SLOT Slot)
{
    PSTORAGE_REQUEST_BLOCK srb;
    aurora_uasp_completion_input in;
    aurora_uasp_completion_result res;
    PVOID senseBuf;
    UCHAR senseBufLen;
    ULONG srbFlags;
    KIRQL oldIrql;
    LONG recoverFlags = 0;

    srb = Slot->Srb;
    Slot->Srb = NULL;
    Slot->Active = FALSE;

    if (Slot->PartialMdl != NULL) {
        IoFreeMdl(Slot->PartialMdl);
        Slot->PartialMdl = NULL;
    }

    if (srb != NULL) {
        srbFlags = SrbGetSrbFlags(srb);
        senseBuf = SrbGetSenseInfoBuffer(srb);
        senseBufLen = SrbGetSenseInfoBufferLength(srb);

        RtlZeroMemory(&in, sizeof(in));
        in.expected_tag = Slot->Tag;
        in.has_data_phase = (Slot->HasData != FALSE);
        in.data_requested = Slot->DataRequested;
        in.data_transferred = Slot->DataSub.BytesTransferred;
        in.cmd_outcome = Slot->CmdSub.Outcome;
        in.status_outcome = Slot->StatusSub.Outcome;
        in.data_outcome = Slot->DataSub.Outcome;
        in.status_iu_valid = (Slot->StatusIuValid != FALSE);
        in.status_iu = Slot->StatusIu;
        in.srb_sense_buffer_len = (ULONG)senseBufLen;
        in.autosense_disabled = ((srbFlags & SRB_FLAGS_DISABLE_AUTOSENSE) != 0);

        aurora_uasp_evaluate_completion(&in, &res);

        SrbSetDataTransferLength(srb, res.final_transfer_length);
        SrbSetScsiStatus(srb, res.scsi_status);

        if (res.sense_copy_length > 0 && senseBuf != NULL &&
            Slot->StatusIu.sense_data != NULL) {
            RtlCopyMemory(senseBuf, Slot->StatusIu.sense_data,
                          res.sense_copy_length);
            SrbSetSenseInfoBufferLength(srb, (UCHAR)res.sense_copy_length);
        }

        SrbSetSrbStatus(srb, res.srb_status);

        {
            LONG n = InterlockedIncrement(&Adapter->DiagCmdCount);
            if (n <= 16 || res.srb_status != SRB_STATUS_SUCCESS) {
                PCDB cdb = SrbGetCdb(srb);
                UCHAR op = (cdb != NULL) ? cdb->AsByte[0] : 0xFFu;
                ULONGLONG ms = KeQueryInterruptTime() / 10000ULL;
                AuroraUaspDiagAppend(
                    Adapter,
                    "t=%llu cmd#%ld op=%02X tag=%u len=%lu->%lu | "
                    "cmd=%d/%08X sts=%d/%08X/%lu(iu=%02X,sc=%02X) "
                    "dat=%d/%08X/%lu => srb=%02X\n",
                    ms, n, (ULONG)op, (ULONG)Slot->Tag,
                    Slot->DataRequested, res.final_transfer_length,
                    (int)Slot->CmdSub.Outcome, (ULONG)Slot->CmdSub.UsbdStatus,
                    (int)Slot->StatusSub.Outcome, (ULONG)Slot->StatusSub.UsbdStatus,
                    Slot->StatusSub.BytesTransferred,
                    (ULONG)Slot->StatusIu.iu_id, (ULONG)Slot->StatusIu.scsi_status,
                    (int)Slot->DataSub.Outcome, (ULONG)Slot->DataSub.UsbdStatus,
                    Slot->DataSub.BytesTransferred, (ULONG)res.srb_status);
            }
        }

        if (res.needs_cmd_pipe_reset)
            recoverFlags |= AURORA_RECOVER_CMD_PIPE;
        if (res.needs_status_pipe_reset)
            recoverFlags |= AURORA_RECOVER_STATUS_PIPE;
        if (res.needs_data_pipe_reset) {
            recoverFlags |= Slot->DataIsIn ? AURORA_RECOVER_DATA_IN_PIPE
                                           : AURORA_RECOVER_DATA_OUT_PIPE;
        }
        if (res.needs_port_reset)
            recoverFlags |= AURORA_RECOVER_PORT_RESET;
    }

    /* Release the tag/slot before notifying StorPort so immediate dispatch succeeds. */
    KeAcquireSpinLock(&Adapter->PoolLock, &oldIrql);
    (VOID)aurora_uasp_tag_pool_free(&Adapter->TagPool, Slot->SlotIndex);
    KeReleaseSpinLock(&Adapter->PoolLock, oldIrql);

    if (recoverFlags != 0 &&
        InterlockedCompareExchange(&Adapter->Removing, 0, 0) == 0) {
        AuroraUaspScheduleRecovery(Adapter, recoverFlags);
    }

    AuroraUaspReleaseActiveIo(Adapter);

    if (srb != NULL)
        StorPortNotification(RequestComplete, Adapter, srb);
}

static VOID
AuroraUaspSlotReleaseRef(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PAURORA_UASP_CMD_SLOT Slot)
{
    if (InterlockedDecrement(&Slot->PendingRefs) == 0)
        AuroraUaspFinalizeSlot(Adapter, Slot);
}

static NTSTATUS
AuroraUaspDataCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context)
{
    PAURORA_UASP_CMD_SLOT slot = (PAURORA_UASP_CMD_SLOT)Context;
    PAURORA_UASP_ADAPTER adapter;
    KIRQL oldIrql;

    UNREFERENCED_PARAMETER(DeviceObject);

    if (slot == NULL)
        return STATUS_MORE_PROCESSING_REQUIRED;
    adapter = slot->Adapter;

    KeAcquireSpinLock(&slot->Lock, &oldIrql);
    slot->DataSub.NtStatus = Irp->IoStatus.Status;
    slot->DataSub.UsbdStatus = slot->DataUrb->UrbHeader.Status;
    slot->DataSub.BytesTransferred =
        slot->DataUrb->UrbBulkOrInterruptTransfer.TransferBufferLength;
    slot->DataSub.Outcome = AuroraUaspClassifyUrbStatus(
        slot->DataSub.NtStatus, slot->DataSub.UsbdStatus);
    slot->DataSub.Completed = TRUE;
    KeReleaseSpinLock(&slot->Lock, oldIrql);

    AuroraUaspSlotReleaseRef(adapter, slot);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS
AuroraUaspStatusCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context)
{
    PAURORA_UASP_CMD_SLOT slot = (PAURORA_UASP_CMD_SLOT)Context;
    PAURORA_UASP_ADAPTER adapter;
    KIRQL oldIrql;
    NTSTATUS ntStatus;
    USBD_STATUS usbdStatus;
    ULONG bytes;
    aurora_uasp_urb_outcome outcome;
    aurora_uasp_status_iu decoded;
    BOOLEAN decodedOk = FALSE;
    BOOLEAN startNonStreamData = FALSE;
    BOOLEAN cancelData = FALSE;

    UNREFERENCED_PARAMETER(DeviceObject);

    if (slot == NULL)
        return STATUS_MORE_PROCESSING_REQUIRED;
    adapter = slot->Adapter;

    ntStatus = Irp->IoStatus.Status;
    usbdStatus = slot->StatusUrb->UrbHeader.Status;
    bytes = slot->StatusUrb->UrbBulkOrInterruptTransfer.TransferBufferLength;
    outcome = AuroraUaspClassifyUrbStatus(ntStatus, usbdStatus);

    if (outcome == AURORA_URB_OK && bytes >= AURORA_UAS_READY_IU_SIZE) {
        if (aurora_uasp_decode_status_iu(slot->StatusBuffer, bytes, &decoded) == 0)
            decodedOk = TRUE;
    }

    KeAcquireSpinLock(&slot->Lock, &oldIrql);

    /*
     * Non-stream (USB 2.0 High-Speed) UAS uses Read Ready (0x06) or Write
     * Ready (0x07) IUs on the Status pipe to trigger the Data phase, followed
     * by a second Status pipe transfer carrying the Sense IU.
     */
    if (!slot->UseStreams && decodedOk &&
        ((decoded.iu_id == AURORA_UAS_IU_READ_READY && slot->DataIsIn) ||
         (decoded.iu_id == AURORA_UAS_IU_WRITE_READY && !slot->DataIsIn)) &&
        decoded.tag == slot->Tag &&
        slot->HasData && !slot->DataSub.Submitted && !slot->DataSub.Submitting &&
        !slot->NonStreamReadySeen && !slot->AbortRequested) {
        slot->NonStreamReadySeen = TRUE;
        slot->StatusSub.Submitted = FALSE;
        slot->StatusSub.Completed = FALSE;
        /* +1 for DataIrp, +1 for re-armed StatusIrp */
        InterlockedAdd(&slot->PendingRefs, 2);
        startNonStreamData = TRUE;
    } else {
        slot->StatusSub.NtStatus = ntStatus;
        slot->StatusSub.UsbdStatus = usbdStatus;
        slot->StatusSub.BytesTransferred = bytes;
        slot->StatusSub.Outcome = outcome;
        slot->StatusSub.Completed = TRUE;
        slot->StatusIuValid = decodedOk;
        if (decodedOk)
            slot->StatusIu = decoded;

        /*
         * If a Data IRP was pre-armed (SuperSpeed Streams) or is still active
         * and the command ended in error / CHECK CONDITION / non-GOOD SCSI
         * status, cancel the Data IRP so it cannot hang waiting for bytes
         * the device will never transfer.
         */
        if (slot->HasData && slot->DataSub.Submitted && !slot->DataSub.Completed) {
            if (outcome != AURORA_URB_OK || !decodedOk ||
                decoded.iu_id != AURORA_UAS_IU_SENSE ||
                decoded.scsi_status != AURORA_SCSI_STAT_GOOD) {
                InterlockedIncrement(&slot->PendingRefs);
                cancelData = TRUE;
            }
        }
    }

    KeReleaseSpinLock(&slot->Lock, oldIrql);

    if (startNonStreamData) {
        (VOID)AuroraUaspSubmitDataIrp(adapter, slot);
        (VOID)AuroraUaspSubmitStatusIrp(adapter, slot);
        AuroraUaspSlotReleaseRef(adapter, slot);
        return STATUS_MORE_PROCESSING_REQUIRED;
    }

    if (cancelData) {
        IoCancelIrp(slot->DataIrp);
        AuroraUaspSlotReleaseRef(adapter, slot);
    }

    AuroraUaspSlotReleaseRef(adapter, slot);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS
AuroraUaspCmdCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context)
{
    PAURORA_UASP_CMD_SLOT slot = (PAURORA_UASP_CMD_SLOT)Context;
    PAURORA_UASP_ADAPTER adapter;
    KIRQL oldIrql;
    aurora_uasp_urb_outcome outcome;
    BOOLEAN cancelStatus = FALSE;
    BOOLEAN cancelData = FALSE;

    UNREFERENCED_PARAMETER(DeviceObject);

    if (slot == NULL)
        return STATUS_MORE_PROCESSING_REQUIRED;
    adapter = slot->Adapter;

    outcome = AuroraUaspClassifyUrbStatus(
        Irp->IoStatus.Status, slot->CmdUrb->UrbHeader.Status);

    KeAcquireSpinLock(&slot->Lock, &oldIrql);
    slot->CmdSub.NtStatus = Irp->IoStatus.Status;
    slot->CmdSub.UsbdStatus = slot->CmdUrb->UrbHeader.Status;
    slot->CmdSub.BytesTransferred =
        slot->CmdUrb->UrbBulkOrInterruptTransfer.TransferBufferLength;
    slot->CmdSub.Outcome = outcome;
    slot->CmdSub.Completed = TRUE;

    /* If Command IU failed to reach the device, cancel Status and Data IRPs. */
    if (outcome != AURORA_URB_OK) {
        if (slot->StatusSub.Submitted && !slot->StatusSub.Completed) {
            InterlockedIncrement(&slot->PendingRefs);
            cancelStatus = TRUE;
        }
        if (slot->HasData && slot->DataSub.Submitted && !slot->DataSub.Completed) {
            InterlockedIncrement(&slot->PendingRefs);
            cancelData = TRUE;
        }
    }
    KeReleaseSpinLock(&slot->Lock, oldIrql);

    if (cancelStatus) {
        IoCancelIrp(slot->StatusIrp);
        AuroraUaspSlotReleaseRef(adapter, slot);
    }
    if (cancelData) {
        IoCancelIrp(slot->DataIrp);
        AuroraUaspSlotReleaseRef(adapter, slot);
    }

    AuroraUaspSlotReleaseRef(adapter, slot);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS
AuroraUaspPrepareDataBuffer(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PAURORA_UASP_CMD_SLOT Slot,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG TransferLength,
    _Outptr_result_maybenull_ PVOID *OutBuffer,
    _Outptr_result_maybenull_ PMDL *OutMdl)
{
    PVOID origMdlPtr = NULL;
    PMDL origMdl = NULL;
    PVOID dataBuf;
    PVOID sysVa = NULL;
    ULONG storStatus;

    *OutBuffer = NULL;
    *OutMdl = NULL;

    dataBuf = SrbGetDataBuffer(Srb);
    storStatus = StorPortGetOriginalMdl(Adapter, (PSCSI_REQUEST_BLOCK)Srb,
                                        &origMdlPtr);
    if (storStatus == STOR_STATUS_SUCCESS && origMdlPtr != NULL) {
        origMdl = (PMDL)origMdlPtr;
        if (origMdl->Next != NULL)
            return STATUS_INVALID_PARAMETER;

        {
            PVOID mdlVa = MmGetMdlVirtualAddress(origMdl);
            ULONG mdlLen = MmGetMdlByteCount(origMdl);

            if (dataBuf == NULL || dataBuf == mdlVa) {
                if (mdlLen == TransferLength) {
                    *OutMdl = origMdl;
                    return STATUS_SUCCESS;
                }
                if (mdlLen > TransferLength) {
                    PMDL partial = IoAllocateMdl(mdlVa, TransferLength,
                                                 FALSE, FALSE, NULL);
                    if (partial == NULL)
                        return STATUS_INSUFFICIENT_RESOURCES;
                    IoBuildPartialMdl(origMdl, partial, mdlVa, TransferLength);
                    Slot->PartialMdl = partial;
                    *OutMdl = partial;
                    return STATUS_SUCCESS;
                }
            } else if ((ULONG_PTR)dataBuf >= (ULONG_PTR)mdlVa) {
                ULONG_PTR offset = (ULONG_PTR)dataBuf - (ULONG_PTR)mdlVa;
                if (offset <= mdlLen && TransferLength <= (mdlLen - (ULONG)offset)) {
                    PMDL partial = IoAllocateMdl(dataBuf, TransferLength,
                                                 FALSE, FALSE, NULL);
                    if (partial == NULL)
                        return STATUS_INSUFFICIENT_RESOURCES;
                    IoBuildPartialMdl(origMdl, partial, dataBuf, TransferLength);
                    Slot->PartialMdl = partial;
                    *OutMdl = partial;
                    return STATUS_SUCCESS;
                }
            }
        }
    }

    storStatus = StorPortGetSystemAddress(Adapter, (PSCSI_REQUEST_BLOCK)Srb,
                                          &sysVa);
    if (storStatus == STOR_STATUS_SUCCESS && sysVa != NULL) {
        *OutBuffer = sysVa;
        return STATUS_SUCCESS;
    }

    /*
     * Only fall back to raw SrbGetDataBuffer() when StorPort did not supply
     * an MDL (e.g. non-read/write SRBs mapped by STOR_MAP_NON_READ_WRITE_BUFFERS).
     * When an MDL was present, raw DataBuffer may not be a valid system VA.
     */
    if (origMdl == NULL && dataBuf != NULL) {
        *OutBuffer = dataBuf;
        return STATUS_SUCCESS;
    }

    return STATUS_INVALID_PARAMETER;
}

static VOID
AuroraUaspSubmitSubIrpSafe(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PAURORA_UASP_CMD_SLOT Slot,
    _Inout_ PAURORA_UASP_SUB_IRP Sub,
    _In_ PIRP Irp,
    _In_ PURB Urb,
    _In_ PIO_COMPLETION_ROUTINE CompletionRoutine)
{
    KIRQL oldIrql;
    BOOLEAN abortBeforeSubmit = FALSE;
    BOOLEAN cancelAfterSubmit = FALSE;
    PIO_STACK_LOCATION nextSp;

    KeAcquireSpinLock(&Slot->Lock, &oldIrql);
    if (Slot->AbortRequested) {
        Sub->Outcome = AURORA_URB_CANCELLED;
        Sub->Completed = TRUE;
        abortBeforeSubmit = TRUE;
    } else {
        Sub->Submitting = TRUE;
    }
    KeReleaseSpinLock(&Slot->Lock, oldIrql);

    if (abortBeforeSubmit) {
        AuroraUaspSlotReleaseRef(Adapter, Slot);
        return;
    }

    IoReuseIrp(Irp, STATUS_SUCCESS);
    nextSp = IoGetNextIrpStackLocation(Irp);
    nextSp->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    nextSp->Parameters.DeviceIoControl.IoControlCode =
        IOCTL_INTERNAL_USB_SUBMIT_URB;
    USBD_AssignUrbToIoStackLocation(Adapter->UsbdHandle, nextSp, Urb);
    IoSetCompletionRoutine(Irp, CompletionRoutine, Slot, TRUE, TRUE, TRUE);
    (VOID)IoCallDriver(Adapter->LowerDeviceObject, Irp);

    KeAcquireSpinLock(&Slot->Lock, &oldIrql);
    Sub->Submitting = FALSE;
    Sub->Submitted = TRUE;
    if (Slot->AbortRequested && !Sub->Completed) {
        InterlockedIncrement(&Slot->PendingRefs);
        cancelAfterSubmit = TRUE;
    }
    KeReleaseSpinLock(&Slot->Lock, oldIrql);

    if (cancelAfterSubmit) {
        IoCancelIrp(Irp);
        AuroraUaspSlotReleaseRef(Adapter, Slot);
    }
}

static NTSTATUS
AuroraUaspSubmitDataIrp(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PAURORA_UASP_CMD_SLOT Slot)
{
    AuroraUaspSubmitSubIrpSafe(Adapter, Slot, &Slot->DataSub,
                               Slot->DataIrp, Slot->DataUrb,
                               AuroraUaspDataCompletion);
    return STATUS_PENDING;
}

static NTSTATUS
AuroraUaspSubmitStatusIrp(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PAURORA_UASP_CMD_SLOT Slot)
{
    UsbBuildInterruptOrBulkTransferRequest(
        Slot->StatusUrb,
        (USHORT)sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER),
        Slot->StatusPipeHandle,
        Slot->StatusBuffer,
        NULL,
        AURORA_UAS_STATUS_BUF_SIZE,
        USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK,
        NULL);
    Slot->StatusUrb->UrbHeader.Status = 0;

    AuroraUaspSubmitSubIrpSafe(Adapter, Slot, &Slot->StatusSub,
                               Slot->StatusIrp, Slot->StatusUrb,
                               AuroraUaspStatusCompletion);
    return STATUS_PENDING;
}

static NTSTATUS
AuroraUaspSubmitCmdIrp(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PAURORA_UASP_CMD_SLOT Slot,
    _In_ ULONG CmdIuLength)
{
    UsbBuildInterruptOrBulkTransferRequest(
        Slot->CmdUrb,
        (USHORT)sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER),
        Adapter->CmdPipe.DefaultPipeHandle,
        Slot->CmdBuffer,
        NULL,
        CmdIuLength,
        USBD_TRANSFER_DIRECTION_OUT,
        NULL);
    Slot->CmdUrb->UrbHeader.Status = 0;

    AuroraUaspSubmitSubIrpSafe(Adapter, Slot, &Slot->CmdSub,
                               Slot->CmdIrp, Slot->CmdUrb,
                               AuroraUaspCmdCompletion);
    return STATUS_PENDING;
}

static UCHAR
AuroraUaspMapTaskAttr(_In_ PSTORAGE_REQUEST_BLOCK Srb)
{
    UCHAR attr = SrbGetRequestAttribute(Srb);

    switch (attr) {
    case SRB_HEAD_OF_QUEUE_TAG_REQUEST:
        return AURORA_UAS_TASK_ATTR_HEAD_OF_QUEUE;
    case SRB_ORDERED_QUEUE_TAG_REQUEST:
        return AURORA_UAS_TASK_ATTR_ORDERED;
    default:
        return AURORA_UAS_TASK_ATTR_SIMPLE;
    }
}

static VOID
AuroraUaspStartScsiCommand(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PSTORAGE_REQUEST_BLOCK Srb)
{
    UCHAR pathId = 0, targetId = 0, lun = 0;
    PCDB cdb;
    UCHAR cdbLen;
    ULONG srbFlags;
    ULONG dataLen;
    BOOLEAN dataIn, dataOut, hasData;
    uint32_t slotIndex = 0;
    uint16_t tag = 0;
    PAURORA_UASP_CMD_SLOT slot;
    PAURORA_UASP_SRB_EXT srbExt;
    KIRQL oldIrql;
    size_t cmdIuLen = 0;
    PVOID xferBuf = NULL;
    PMDL xferMdl = NULL;
    NTSTATUS status;
    BOOLEAN useStreams = FALSE;
    USBD_PIPE_HANDLE statusHandle = NULL;

    SrbGetPathTargetLun(Srb, &pathId, &targetId, &lun);

    /*
     * Gate I/O entry under IoGateLock: check removal/recovery state, acquire
     * ActiveIoCount (clearing DrainEvent on 0 -> 1), and snapshot StreamsOpen
     * atomically so recovery cannot close/free Pipe->Streams or toggle
     * StreamsOpen while this command is resolving handles or arming IRPs.
     */
    KeAcquireSpinLock(&Adapter->IoGateLock, &oldIrql);
    if (InterlockedCompareExchange(&Adapter->Removing, 0, 0) != 0 ||
        InterlockedCompareExchange(&Adapter->Stopping, 0, 0) != 0 ||
        InterlockedCompareExchange(&Adapter->DeviceFailed, 0, 0) != 0) {
        KeReleaseSpinLock(&Adapter->IoGateLock, oldIrql);
        SrbSetSrbStatus(Srb, SRB_STATUS_NO_DEVICE);
        StorPortNotification(RequestComplete, Adapter, Srb);
        return;
    }

    if (pathId != 0 || targetId != 0 || lun >= AURORA_UASP_MAX_LUNS) {
        KeReleaseSpinLock(&Adapter->IoGateLock, oldIrql);
        SrbSetSrbStatus(Srb, SRB_STATUS_SELECTION_TIMEOUT);
        StorPortNotification(RequestComplete, Adapter, Srb);
        return;
    }

    if (InterlockedCompareExchange(&Adapter->Recovering, 0, 0) != 0) {
        KeReleaseSpinLock(&Adapter->IoGateLock, oldIrql);
        SrbSetSrbStatus(Srb, SRB_STATUS_BUSY);
        StorPortNotification(RequestComplete, Adapter, Srb);
        return;
    }

    if (InterlockedIncrement(&Adapter->ActiveIoCount) == 1)
        KeClearEvent(&Adapter->DrainEvent);
    useStreams = Adapter->StreamsOpen;
    KeReleaseSpinLock(&Adapter->IoGateLock, oldIrql);

    cdb = SrbGetCdb(Srb);
    cdbLen = SrbGetCdbLength(Srb);
    if (cdb == NULL || cdbLen == 0 || cdbLen > AURORA_UAS_MAX_CDB_LEN) {
        AuroraUaspReleaseActiveIo(Adapter);
        SrbSetSrbStatus(Srb, SRB_STATUS_INVALID_REQUEST);
        StorPortNotification(RequestComplete, Adapter, Srb);
        return;
    }

    srbFlags = SrbGetSrbFlags(Srb);
    dataLen = SrbGetDataTransferLength(Srb);
    dataIn = ((srbFlags & SRB_FLAGS_DATA_IN) != 0);
    dataOut = ((srbFlags & SRB_FLAGS_DATA_OUT) != 0);
    if (dataLen > 0 && dataIn && dataOut) {
        AuroraUaspReleaseActiveIo(Adapter);
        SrbSetSrbStatus(Srb, SRB_STATUS_INVALID_REQUEST);
        StorPortNotification(RequestComplete, Adapter, Srb);
        return;
    }
    hasData = (dataLen > 0 && (dataIn || dataOut));

    KeAcquireSpinLock(&Adapter->PoolLock, &oldIrql);
    if (!aurora_uasp_tag_pool_alloc(&Adapter->TagPool, &slotIndex, &tag)) {
        KeReleaseSpinLock(&Adapter->PoolLock, oldIrql);
        AuroraUaspReleaseActiveIo(Adapter);
        SrbSetSrbStatus(Srb, SRB_STATUS_BUSY);
        StorPortNotification(RequestComplete, Adapter, Srb);
        return;
    }
    KeReleaseSpinLock(&Adapter->PoolLock, oldIrql);

    slot = &Adapter->Slots[slotIndex];

    if (aurora_uasp_encode_command_iu(
            tag,
            AuroraUaspMapTaskAttr(Srb),
            lun,
            (const uint8_t *)cdb,
            (size_t)cdbLen,
            slot->CmdBuffer,
            sizeof(slot->CmdBuffer),
            &cmdIuLen) != 0) {
        KeAcquireSpinLock(&Adapter->PoolLock, &oldIrql);
        (VOID)aurora_uasp_tag_pool_free(&Adapter->TagPool, slotIndex);
        KeReleaseSpinLock(&Adapter->PoolLock, oldIrql);
        AuroraUaspReleaseActiveIo(Adapter);
        SrbSetSrbStatus(Srb, SRB_STATUS_INVALID_REQUEST);
        StorPortNotification(RequestComplete, Adapter, Srb);
        return;
    }

    statusHandle = useStreams
        ? AuroraUaspGetPipeHandleForTag(&Adapter->StatusPipe, tag)
        : Adapter->StatusPipe.DefaultPipeHandle;

    if (hasData) {
        USBD_PIPE_HANDLE dataHandle;
        ULONG xferFlags;

        status = AuroraUaspPrepareDataBuffer(Adapter, slot, Srb, dataLen,
                                             &xferBuf, &xferMdl);
        if (!NT_SUCCESS(status)) {
            KeAcquireSpinLock(&Adapter->PoolLock, &oldIrql);
            (VOID)aurora_uasp_tag_pool_free(&Adapter->TagPool, slotIndex);
            KeReleaseSpinLock(&Adapter->PoolLock, oldIrql);
            AuroraUaspReleaseActiveIo(Adapter);
            SrbSetSrbStatus(Srb,
                (status == STATUS_INSUFFICIENT_RESOURCES)
                    ? SRB_STATUS_BUSY : SRB_STATUS_INVALID_REQUEST);
            StorPortNotification(RequestComplete, Adapter, Srb);
            return;
        }

        if (useStreams) {
            dataHandle = dataIn
                ? AuroraUaspGetPipeHandleForTag(&Adapter->DataInPipe, tag)
                : AuroraUaspGetPipeHandleForTag(&Adapter->DataOutPipe, tag);
        } else {
            dataHandle = dataIn
                ? Adapter->DataInPipe.DefaultPipeHandle
                : Adapter->DataOutPipe.DefaultPipeHandle;
        }
        xferFlags = dataIn
            ? (USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK)
            : USBD_TRANSFER_DIRECTION_OUT;

        UsbBuildInterruptOrBulkTransferRequest(
            slot->DataUrb,
            (USHORT)sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER),
            dataHandle,
            xferBuf,
            xferMdl,
            dataLen,
            xferFlags,
            NULL);
        slot->DataUrb->UrbHeader.Status = 0;
    }

    srbExt = (PAURORA_UASP_SRB_EXT)SrbGetMiniportContext(Srb);
    if (srbExt != NULL) {
        srbExt->SlotIndex = slotIndex;
        srbExt->Tag = tag;
    }

    /* Reset slot state under slot lock before submitting IRPs. */
    KeAcquireSpinLock(&slot->Lock, &oldIrql);
    slot->Srb = Srb;
    slot->Active = TRUE;
    /*
     * If recovery or removal started after we entered IoGateLock and already
     * swept CancelAllSlots before Active became TRUE, abort immediately so
     * sub-IRPs do not submit into a draining/resetting pipe.
     */
    slot->AbortRequested =
        (InterlockedCompareExchange(&Adapter->Recovering, 0, 0) != 0 ||
         InterlockedCompareExchange(&Adapter->Removing, 0, 0) != 0 ||
         InterlockedCompareExchange(&Adapter->Stopping, 0, 0) != 0 ||
         InterlockedCompareExchange(&Adapter->DeviceFailed, 0, 0) != 0);
    slot->HasData = hasData;
    slot->DataIsIn = dataIn;
    slot->UseStreams = useStreams;
    slot->StatusPipeHandle = statusHandle;
    slot->NonStreamReadySeen = FALSE;
    slot->DataRequested = hasData ? dataLen : 0;
    RtlZeroMemory(&slot->CmdSub, sizeof(slot->CmdSub));
    RtlZeroMemory(&slot->StatusSub, sizeof(slot->StatusSub));
    RtlZeroMemory(&slot->DataSub, sizeof(slot->DataSub));
    slot->StatusIuValid = FALSE;
    RtlZeroMemory(&slot->StatusIu, sizeof(slot->StatusIu));

    /*
     * PendingRefs = 1 (submitter guard)
     *             + 1 (Command IU IRP)
     *             + 1 (Status IU IRP)
     *             + (useStreams && hasData ? 1 : 0) (pre-armed Data IRP)
     */
    slot->PendingRefs = 3 + ((useStreams && hasData) ? 1 : 0);
    KeReleaseSpinLock(&slot->Lock, oldIrql);

    /*
     * Arm Data (SuperSpeed streams) -> Status -> Command IU.
     * Submitting Data and Status before Command IU ensures zero NRDY/ERDY
     * round-trips and guarantees DataSub is already submitted if Status
     * immediately completes with CHECK CONDITION.
     */
    if (useStreams && hasData)
        (VOID)AuroraUaspSubmitDataIrp(Adapter, slot);

    (VOID)AuroraUaspSubmitStatusIrp(Adapter, slot);
    (VOID)AuroraUaspSubmitCmdIrp(Adapter, slot, (ULONG)cmdIuLen);

    /* Drop submitter guard reference; finalizes slot if all IRPs already finished. */
    AuroraUaspSlotReleaseRef(Adapter, slot);
}

static VOID
AuroraUaspCancelSlot(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PAURORA_UASP_CMD_SLOT Slot)
{
    KIRQL oldIrql;
    BOOLEAN cancelCmd = FALSE;
    BOOLEAN cancelStatus = FALSE;
    BOOLEAN cancelData = FALSE;

    KeAcquireSpinLock(&Slot->Lock, &oldIrql);
    if (Slot->Active) {
        Slot->AbortRequested = TRUE;
        if (Slot->CmdSub.Submitted && !Slot->CmdSub.Completed) {
            InterlockedIncrement(&Slot->PendingRefs);
            cancelCmd = TRUE;
        }
        if (Slot->StatusSub.Submitted && !Slot->StatusSub.Completed) {
            InterlockedIncrement(&Slot->PendingRefs);
            cancelStatus = TRUE;
        }
        if (Slot->HasData && Slot->DataSub.Submitted && !Slot->DataSub.Completed) {
            InterlockedIncrement(&Slot->PendingRefs);
            cancelData = TRUE;
        }
    }
    KeReleaseSpinLock(&Slot->Lock, oldIrql);

    if (cancelCmd) {
        IoCancelIrp(Slot->CmdIrp);
        AuroraUaspSlotReleaseRef(Adapter, Slot);
    }
    if (cancelStatus) {
        IoCancelIrp(Slot->StatusIrp);
        AuroraUaspSlotReleaseRef(Adapter, Slot);
    }
    if (cancelData) {
        IoCancelIrp(Slot->DataIrp);
        AuroraUaspSlotReleaseRef(Adapter, Slot);
    }
}

static VOID
AuroraUaspCancelAllSlots(_In_ PAURORA_UASP_ADAPTER Adapter)
{
    ULONG i;

    if (Adapter->Slots == NULL)
        return;

    for (i = 0; i < Adapter->CmdSlotCount; i++)
        AuroraUaspCancelSlot(Adapter, &Adapter->Slots[i]);
}

static BOOLEAN
AuroraUaspWaitForDrain(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ ULONG TimeoutMs)
{
    LARGE_INTEGER timeout;
    KIRQL oldIrql;
    BOOLEAN drained;
    NTSTATUS waitSt;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return (InterlockedCompareExchange(&Adapter->ActiveIoCount, 0, 0) == 0);

    KeAcquireSpinLock(&Adapter->IoGateLock, &oldIrql);
    drained = (Adapter->ActiveIoCount == 0);
    KeReleaseSpinLock(&Adapter->IoGateLock, oldIrql);
    if (drained)
        return TRUE;

    timeout.QuadPart = -((LONGLONG)TimeoutMs * 10000LL);
    waitSt = KeWaitForSingleObject(&Adapter->DrainEvent, Executive, KernelMode,
                                   FALSE, &timeout);
    if (waitSt != STATUS_SUCCESS)
        return FALSE;

    KeAcquireSpinLock(&Adapter->IoGateLock, &oldIrql);
    drained = (Adapter->ActiveIoCount == 0);
    KeReleaseSpinLock(&Adapter->IoGateLock, oldIrql);
    return drained;
}

/* =========================================================================
 * Synchronous Task Management & PASSIVE_LEVEL Error Recovery Worker
 * ========================================================================= */

static NTSTATUS
AuroraUaspSendTaskManagementSync(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ UCHAR TmFunction,
    _In_ USHORT ManagedTag,
    _In_ UCHAR Lun)
{
    KEVENT cmdDone, statusDone;
    PIO_STACK_LOCATION sp;
    USBD_PIPE_HANDLE statusHandle;
    LARGE_INTEGER timeout;
    NTSTATUS st1, st2;
    aurora_uasp_status_iu resp;
    ULONG respBytes;

    if (Adapter->TmCmdIrp == NULL || Adapter->TmStatusIrp == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    if (aurora_uasp_encode_tm_iu(AURORA_UASP_TM_TAG, TmFunction, ManagedTag,
                                 Lun, Adapter->TmCmdBuffer) != 0)
        return STATUS_INVALID_PARAMETER;

    KeInitializeEvent(&statusDone, NotificationEvent, FALSE);
    KeInitializeEvent(&cmdDone, NotificationEvent, FALSE);

    statusHandle = AuroraUaspGetPipeHandleForTag(&Adapter->StatusPipe,
                                                 AURORA_UASP_TM_TAG);
    UsbBuildInterruptOrBulkTransferRequest(
        Adapter->TmStatusUrb,
        (USHORT)sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER),
        statusHandle,
        Adapter->TmStatusBuffer,
        NULL,
        AURORA_UAS_STATUS_BUF_SIZE,
        USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK,
        NULL);
    Adapter->TmStatusUrb->UrbHeader.Status = 0;

    IoReuseIrp(Adapter->TmStatusIrp, STATUS_SUCCESS);
    sp = IoGetNextIrpStackLocation(Adapter->TmStatusIrp);
    sp->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    sp->Parameters.DeviceIoControl.IoControlCode = IOCTL_INTERNAL_USB_SUBMIT_URB;
    USBD_AssignUrbToIoStackLocation(Adapter->UsbdHandle, sp,
                                    Adapter->TmStatusUrb);
    IoSetCompletionRoutine(Adapter->TmStatusIrp, AuroraUaspSyncCompletion,
                           &statusDone, TRUE, TRUE, TRUE);
    st1 = IoCallDriver(Adapter->LowerDeviceObject, Adapter->TmStatusIrp);

    UsbBuildInterruptOrBulkTransferRequest(
        Adapter->TmCmdUrb,
        (USHORT)sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER),
        Adapter->CmdPipe.DefaultPipeHandle,
        Adapter->TmCmdBuffer,
        NULL,
        AURORA_UAS_TM_IU_SIZE,
        USBD_TRANSFER_DIRECTION_OUT,
        NULL);
    Adapter->TmCmdUrb->UrbHeader.Status = 0;

    IoReuseIrp(Adapter->TmCmdIrp, STATUS_SUCCESS);
    sp = IoGetNextIrpStackLocation(Adapter->TmCmdIrp);
    sp->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    sp->Parameters.DeviceIoControl.IoControlCode = IOCTL_INTERNAL_USB_SUBMIT_URB;
    USBD_AssignUrbToIoStackLocation(Adapter->UsbdHandle, sp, Adapter->TmCmdUrb);
    IoSetCompletionRoutine(Adapter->TmCmdIrp, AuroraUaspSyncCompletion,
                           &cmdDone, TRUE, TRUE, TRUE);
    st2 = IoCallDriver(Adapter->LowerDeviceObject, Adapter->TmCmdIrp);

    timeout.QuadPart = -2000LL * 10000LL; /* 2 seconds */

    if (st2 == STATUS_PENDING) {
        if (KeWaitForSingleObject(&cmdDone, Executive, KernelMode,
                                  FALSE, &timeout) == STATUS_TIMEOUT) {
            IoCancelIrp(Adapter->TmCmdIrp);
            KeWaitForSingleObject(&cmdDone, Executive, KernelMode, FALSE, NULL);
        }
    }

    if (st1 == STATUS_PENDING) {
        if (KeWaitForSingleObject(&statusDone, Executive, KernelMode,
                                  FALSE, &timeout) == STATUS_TIMEOUT) {
            IoCancelIrp(Adapter->TmStatusIrp);
            KeWaitForSingleObject(&statusDone, Executive, KernelMode,
                                  FALSE, NULL);
        }
    }

    if (!NT_SUCCESS(Adapter->TmCmdIrp->IoStatus.Status) ||
        !NT_SUCCESS(Adapter->TmStatusIrp->IoStatus.Status))
        return STATUS_UNSUCCESSFUL;

    respBytes = Adapter->TmStatusUrb->UrbBulkOrInterruptTransfer
                    .TransferBufferLength;
    if (aurora_uasp_decode_status_iu(Adapter->TmStatusBuffer, respBytes,
                                     &resp) != 0)
        return STATUS_UNSUCCESSFUL;

    if (resp.iu_id != AURORA_UAS_IU_RESPONSE ||
        resp.tag != AURORA_UASP_TM_TAG ||
        (resp.response_code != AURORA_UAS_RESP_TMF_COMPLETE &&
         resp.response_code != AURORA_UAS_RESP_TMF_SUCCEEDED))
        return STATUS_UNSUCCESSFUL;

    return STATUS_SUCCESS;
}

static VOID
AuroraUaspScheduleRecovery(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ LONG Flags)
{
    KIRQL oldIrql;
    BOOLEAN shouldQueue = FALSE;

    KeAcquireSpinLock(&Adapter->ResetLock, &oldIrql);
    if (InterlockedCompareExchange(&Adapter->Removing, 0, 0) == 0) {
        if (Flags != 0)
            InterlockedOr(&Adapter->RecoveryMask, Flags);
        if (Adapter->RecoveryWorkItem != NULL &&
            Adapter->RecoveryQueued == 0) {
            Adapter->RecoveryQueued = 1;
            KeClearEvent(&Adapter->RecoveryIdleEvent);
            shouldQueue = TRUE;
        }
    }
    KeReleaseSpinLock(&Adapter->ResetLock, oldIrql);

    if (shouldQueue) {
        IoQueueWorkItem(Adapter->RecoveryWorkItem, AuroraUaspRecoveryWorker,
                        DelayedWorkQueue, Adapter);
    }
}

static VOID
AuroraUaspRecoveryWorker(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_opt_ PVOID Context)
{
    PAURORA_UASP_ADAPTER adapter = (PAURORA_UASP_ADAPTER)Context;
    LONG flags;
    NTSTATUS status;
    PSTORAGE_REQUEST_BLOCK resetSrb = NULL;
    KIRQL oldIrql;

    UNREFERENCED_PARAMETER(DeviceObject);

    if (adapter == NULL)
        return;

    for (;;) {
        BOOLEAN removingNow;
        BOOLEAN drained;
        BOOLEAN recoveryOk = TRUE;

        KeAcquireSpinLock(&adapter->ResetLock, &oldIrql);
        removingNow =
            (InterlockedCompareExchange(&adapter->Removing, 0, 0) != 0);
        flags = InterlockedExchange(&adapter->RecoveryMask, 0);
        resetSrb = adapter->PendingResetSrb;
        adapter->PendingResetSrb = NULL;

        if (removingNow || (flags == 0 && resetSrb == NULL)) {
            if (resetSrb == NULL) {
                adapter->RecoveryQueued = 0;
                KeSetEvent(&adapter->RecoveryIdleEvent, IO_NO_INCREMENT, FALSE);
                KeReleaseSpinLock(&adapter->ResetLock, oldIrql);
                return;
            }
            KeReleaseSpinLock(&adapter->ResetLock, oldIrql);

            SrbSetSrbStatus(resetSrb, SRB_STATUS_NO_DEVICE);
            StorPortNotification(RequestComplete, adapter, resetSrb);
            continue;
        }
        KeReleaseSpinLock(&adapter->ResetLock, oldIrql);

        KeAcquireSpinLock(&adapter->IoGateLock, &oldIrql);
        InterlockedExchange(&adapter->Recovering, 1);
        KeReleaseSpinLock(&adapter->IoGateLock, oldIrql);

        UASP_LOG("Recovery starting (flags=0x%08X, active=%ld)\n",
                 (ULONG)flags,
                 InterlockedCompareExchange(&adapter->ActiveIoCount, 0, 0));
        AuroraUaspDiagAppend(adapter, "Recovery flags=0x%08X active=%ld\n",
                             (ULONG)flags,
                             InterlockedCompareExchange(&adapter->ActiveIoCount, 0, 0));

        /* Quiesce all in-flight I/O before touching pipes or port. */
        AuroraUaspCancelAllSlots(adapter);
        drained = AuroraUaspWaitForDrain(adapter, 3000u);

        if (InterlockedCompareExchange(&adapter->Removing, 0, 0) != 0) {
            KeAcquireSpinLock(&adapter->IoGateLock, &oldIrql);
            InterlockedExchange(&adapter->Recovering, 0);
            KeReleaseSpinLock(&adapter->IoGateLock, oldIrql);
            if (resetSrb != NULL) {
                SrbSetSrbStatus(resetSrb, SRB_STATUS_NO_DEVICE);
                StorPortNotification(RequestComplete, adapter, resetSrb);
            }
            continue;
        }

        if (!drained) {
            /*
             * Active I/O did not drain within the timeout; do not close or
             * free Pipe->Streams while slots remain active. Mark the adapter
             * failed so new commands reject cleanly until removal/reset.
             */
            UASP_LOG("Recovery drain timed out (active=%ld); marking adapter failed\n",
                     InterlockedCompareExchange(&adapter->ActiveIoCount, 0, 0));
            KeAcquireSpinLock(&adapter->IoGateLock, &oldIrql);
            InterlockedExchange(&adapter->DeviceFailed, 1);
            InterlockedExchange(&adapter->Recovering, 0);
            KeReleaseSpinLock(&adapter->IoGateLock, oldIrql);
            if (resetSrb != NULL) {
                SrbSetSrbStatus(resetSrb, SRB_STATUS_ERROR);
                StorPortNotification(RequestComplete, adapter, resetSrb);
            }
            continue;
        }

        if (InterlockedCompareExchange(&adapter->DeviceFailed, 0, 0) != 0)
            flags |= AURORA_RECOVER_PORT_RESET;

        if ((flags & AURORA_RECOVER_LUN_RESET) != 0 &&
            (flags & AURORA_RECOVER_PORT_RESET) == 0) {
            UCHAR lun = (UCHAR)InterlockedCompareExchange(
                &adapter->ResetTargetLun, 0, 0);
            status = AuroraUaspSendTaskManagementSync(
                adapter, AURORA_UAS_TMF_LOGICAL_UNIT_RESET, 0, lun);
            if (!NT_SUCCESS(status)) {
                UASP_LOG("LUN reset TM failed (0x%08X), escalating to port reset\n",
                         status);
                flags |= AURORA_RECOVER_PORT_RESET;
            }
        } else if ((flags & AURORA_RECOVER_PORT_RESET) == 0) {
            /* Individual pipe stall recovery */
            BOOLEAN needFullReset = FALSE;

            if ((flags & AURORA_RECOVER_CMD_PIPE) != 0) {
                if (!NT_SUCCESS(AuroraUaspResetPipeSync(
                        adapter, adapter->CmdPipe.DefaultPipeHandle)))
                    needFullReset = TRUE;
            }
            if ((flags & AURORA_RECOVER_STATUS_PIPE) != 0) {
                if (!NT_SUCCESS(AuroraUaspResetPipeSync(
                        adapter, adapter->StatusPipe.DefaultPipeHandle)))
                    needFullReset = TRUE;
            }
            if ((flags & AURORA_RECOVER_DATA_IN_PIPE) != 0) {
                if (!NT_SUCCESS(AuroraUaspResetPipeSync(
                        adapter, adapter->DataInPipe.DefaultPipeHandle)))
                    needFullReset = TRUE;
            }
            if ((flags & AURORA_RECOVER_DATA_OUT_PIPE) != 0) {
                if (!NT_SUCCESS(AuroraUaspResetPipeSync(
                        adapter, adapter->DataOutPipe.DefaultPipeHandle)))
                    needFullReset = TRUE;
            }
            if (needFullReset)
                flags |= AURORA_RECOVER_PORT_RESET;
        }

        if ((flags & AURORA_RECOVER_PORT_RESET) != 0) {
            ULONG targetStreams = adapter->NegotiatedStreamCount;

            if (adapter->StreamsOpen)
                AuroraUaspCloseAllStreams(adapter, TRUE);

            status = AuroraUaspSendSyncUsbIoctl(
                adapter, IOCTL_INTERNAL_USB_RESET_PORT, NULL,
                AURORA_UASP_SYNC_TIMEOUT_MS);
            UASP_LOG("USB port reset status=0x%08X\n", status);

            if (NT_SUCCESS(status)) {
                status = AuroraUaspSelectUasInterface(adapter);
                if (NT_SUCCESS(status) && targetStreams >= 2u) {
                    status = AuroraUaspOpenAllStreams(adapter, targetStreams);
                    if (!NT_SUCCESS(status)) {
                        UASP_LOG("Re-open %lu streams failed (0x%08X)\n",
                                 targetStreams, status);
                    }
                }
            }

            if (NT_SUCCESS(status)) {
                adapter->StreamCount = targetStreams;
                KeAcquireSpinLock(&adapter->PoolLock, &oldIrql);
                aurora_uasp_tag_pool_init(&adapter->TagPool, targetStreams);
                KeReleaseSpinLock(&adapter->PoolLock, oldIrql);
                KeAcquireSpinLock(&adapter->IoGateLock, &oldIrql);
                InterlockedExchange(&adapter->DeviceFailed, 0);
                KeReleaseSpinLock(&adapter->IoGateLock, oldIrql);
            } else {
                /*
                 * Do not resume issuing concurrent non-stream I/O over stale
                 * handles or on a SuperSpeed device that requires streams.
                 */
                UASP_LOG("Port reset recovery failed (0x%08X); marking adapter failed\n",
                         status);
                if (adapter->StreamsOpen)
                    AuroraUaspCloseAllStreams(adapter, FALSE);
                adapter->StreamCount = 0;
                KeAcquireSpinLock(&adapter->PoolLock, &oldIrql);
                aurora_uasp_tag_pool_init(&adapter->TagPool, 0);
                KeReleaseSpinLock(&adapter->PoolLock, oldIrql);
                KeAcquireSpinLock(&adapter->IoGateLock, &oldIrql);
                InterlockedExchange(&adapter->DeviceFailed, 1);
                KeReleaseSpinLock(&adapter->IoGateLock, oldIrql);
                recoveryOk = FALSE;
            }
        }

        KeAcquireSpinLock(&adapter->IoGateLock, &oldIrql);
        InterlockedExchange(&adapter->Recovering, 0);
        KeReleaseSpinLock(&adapter->IoGateLock, oldIrql);

        if (resetSrb != NULL) {
            UCHAR srbStatus;
            if (InterlockedCompareExchange(&adapter->Removing, 0, 0) != 0)
                srbStatus = SRB_STATUS_NO_DEVICE;
            else if (recoveryOk)
                srbStatus = SRB_STATUS_SUCCESS;
            else
                srbStatus = SRB_STATUS_ERROR;
            SrbSetSrbStatus(resetSrb, srbStatus);
            StorPortNotification(RequestComplete, adapter, resetSrb);
        }
    }
}

/* =========================================================================
 * PnP, Power, and Non-SCSI SRB Handlers
 * ========================================================================= */

static VOID
AuroraUaspHandlePnp(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PSTORAGE_REQUEST_BLOCK Srb)
{
    PSRBEX_DATA_PNP pnpData = (PSRBEX_DATA_PNP)SrbGetSrbExDataByType(
        Srb, SrbExDataTypePnP);
    UCHAR status = SRB_STATUS_SUCCESS;

    if (pnpData == NULL) {
        SrbSetSrbStatus(Srb, SRB_STATUS_INVALID_REQUEST);
        StorPortNotification(RequestComplete, Adapter, Srb);
        return;
    }

    AuroraUaspDiagAppend(Adapter, "t=%llu PnP action=0x%X flags=0x%08X lun=%u\n",
                         KeQueryInterruptTime() / 10000ULL,
                         (ULONG)pnpData->PnPAction, pnpData->SrbPnPFlags,
                         (ULONG)SrbGetLun(Srb));

    switch (pnpData->PnPAction) {
    case StorQueryCapabilities: {
        PVOID buf = SrbGetDataBuffer(Srb);
        ULONG len = SrbGetDataTransferLength(Srb);
        if (buf != NULL && len >= sizeof(STOR_DEVICE_CAPABILITIES_EX) &&
            (pnpData->SrbPnPFlags & SRB_PNP_FLAGS_ADAPTER_REQUEST) == 0) {
            PSTOR_DEVICE_CAPABILITIES_EX caps =
                (PSTOR_DEVICE_CAPABILITIES_EX)buf;
            /* Preserve StorPort-populated fields; mark LUN safe for surprise removal. */
            caps->Removable = 0;
            caps->SurpriseRemovalOK = 1;
            caps->DefaultWriteCacheEnabled = 1;
        }
        break;
    }

    case StorSurpriseRemoval:
        if ((pnpData->SrbPnPFlags & SRB_PNP_FLAGS_ADAPTER_REQUEST) != 0) {
            KIRQL oldIrql;
            KeAcquireSpinLock(&Adapter->ResetLock, &oldIrql);
            InterlockedExchange(&Adapter->SurpriseRemoved, 1);
            InterlockedExchange(&Adapter->Removing, 1);
            KeReleaseSpinLock(&Adapter->ResetLock, oldIrql);
            KeAcquireSpinLock(&Adapter->IoGateLock, &oldIrql);
            KeReleaseSpinLock(&Adapter->IoGateLock, oldIrql);
            AuroraUaspCancelAllSlots(Adapter);
        }
        break;

    case StorRemoveDevice:
        if ((pnpData->SrbPnPFlags & SRB_PNP_FLAGS_ADAPTER_REQUEST) != 0) {
            KIRQL oldIrql;
            KeAcquireSpinLock(&Adapter->ResetLock, &oldIrql);
            InterlockedExchange(&Adapter->Removing, 1);
            KeReleaseSpinLock(&Adapter->ResetLock, oldIrql);
            KeAcquireSpinLock(&Adapter->IoGateLock, &oldIrql);
            KeReleaseSpinLock(&Adapter->IoGateLock, oldIrql);
            AuroraUaspCancelAllSlots(Adapter);
        }
        break;

    case StorStartDevice:
    case StorStopDevice:
    default:
        break;
    }

    SrbSetSrbStatus(Srb, status);
    StorPortNotification(RequestComplete, Adapter, Srb);
}

static VOID
AuroraUaspHandlePower(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PSTORAGE_REQUEST_BLOCK Srb)
{
    PSRBEX_DATA_POWER pwrData = (PSRBEX_DATA_POWER)SrbGetSrbExDataByType(
        Srb, SrbExDataTypePower);

    if (pwrData != NULL) {
        AuroraUaspDiagAppend(Adapter, "t=%llu Power state=%d action=%d flags=0x%02X lun=%u\n",
                             KeQueryInterruptTime() / 10000ULL,
                             (int)pwrData->DevicePowerState,
                             (int)pwrData->PowerAction,
                             (ULONG)pwrData->SrbPowerFlags,
                             (ULONG)SrbGetLun(Srb));
    }

    SrbSetSrbStatus(Srb, SRB_STATUS_SUCCESS);
    StorPortNotification(RequestComplete, Adapter, Srb);
}

static VOID
AuroraUaspHandleResetSrb(
    _In_ PAURORA_UASP_ADAPTER Adapter,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ LONG RecoveryFlags)
{
    KIRQL oldIrql;
    BOOLEAN shouldQueue = FALSE;
    UCHAR failStatus = 0;

    /*
     * Check Removing, claim PendingResetSrb, and arm recovery atomically
     * under ResetLock so device removal cannot strand PendingResetSrb.
     */
    KeAcquireSpinLock(&Adapter->ResetLock, &oldIrql);
    if (InterlockedCompareExchange(&Adapter->Removing, 0, 0) != 0 ||
        Adapter->RecoveryWorkItem == NULL) {
        failStatus = SRB_STATUS_NO_DEVICE;
    } else if (Adapter->PendingResetSrb != NULL) {
        failStatus = SRB_STATUS_BUSY;
    } else {
        InterlockedExchange(&Adapter->ResetTargetLun, (LONG)SrbGetLun(Srb));
        Adapter->PendingResetSrb = Srb;
        if (RecoveryFlags != 0)
            InterlockedOr(&Adapter->RecoveryMask, RecoveryFlags);
        if (Adapter->RecoveryQueued == 0) {
            Adapter->RecoveryQueued = 1;
            KeClearEvent(&Adapter->RecoveryIdleEvent);
            shouldQueue = TRUE;
        }
    }
    KeReleaseSpinLock(&Adapter->ResetLock, oldIrql);

    if (failStatus != 0) {
        SrbSetSrbStatus(Srb, failStatus);
        StorPortNotification(RequestComplete, Adapter, Srb);
        return;
    }

    if (shouldQueue) {
        IoQueueWorkItem(Adapter->RecoveryWorkItem, AuroraUaspRecoveryWorker,
                        DelayedWorkQueue, Adapter);
    }
}

/* =========================================================================
 * StorPort Miniport Entry Points
 * ========================================================================= */

static ULONG
AuroraUaspFindAdapter(
    _In_ PVOID DeviceExtension,
    _In_ PVOID HwContext,
    _In_ PVOID BusInformation,
    _In_ PVOID LowerDevice,
    _In_ PCHAR ArgumentString,
    _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _In_ PBOOLEAN Again)
{
    PAURORA_UASP_ADAPTER adapter = (PAURORA_UASP_ADAPTER)DeviceExtension;
    PVOID adapterDo = NULL, pdo = NULL, lowerDo = NULL;
    USB_DEVICE_DESCRIPTOR devDesc;
    USB_CONFIGURATION_DESCRIPTOR cfgHdr;
    ULONG cfgTotalLen = 0;
    ULONG bytesRead = 0;
    USHORT hostMaxStreamsU16 = 0;
    ULONG hostMaxStreams = 0;
    NTSTATUS hostCapStatus = STATUS_NOT_SUPPORTED;
    NTSTATUS openStrStatus = STATUS_NOT_SUPPORTED;
    ULONG negotiatedStreams = 0;
    NTSTATUS status;
    ULONG storStatus;

    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(LowerDevice);
    UNREFERENCED_PARAMETER(ArgumentString);

    if (Again != NULL)
        *Again = FALSE;

    RtlZeroMemory(adapter, sizeof(*adapter));
    KeInitializeSpinLock(&adapter->IoGateLock);
    KeInitializeSpinLock(&adapter->PoolLock);
    KeInitializeSpinLock(&adapter->ResetLock);
    KeInitializeSpinLock(&adapter->DiagLock);
    KeInitializeEvent(&adapter->DrainEvent, NotificationEvent, TRUE);
    KeInitializeEvent(&adapter->RecoveryIdleEvent, NotificationEvent, TRUE);

    storStatus = StorPortGetDeviceObjects(adapter, &adapterDo, &pdo, &lowerDo);
    if (storStatus != STOR_STATUS_SUCCESS || adapterDo == NULL ||
        lowerDo == NULL) {
        UASP_LOG("StorPortGetDeviceObjects failed (0x%08X)\n", storStatus);
        return SP_RETURN_ERROR;
    }

    adapter->AdapterDeviceObject = (PDEVICE_OBJECT)adapterDo;
    adapter->PhysicalDeviceObject = (PDEVICE_OBJECT)pdo;
    adapter->LowerDeviceObject = (PDEVICE_OBJECT)lowerDo;

    /* Create USBD client handle (USB 3.0 contract 602 required for static streams). */
    status = USBD_CreateHandle(
        adapter->AdapterDeviceObject,
        adapter->LowerDeviceObject,
        USBD_CLIENT_CONTRACT_VERSION_602,
        AURORA_UASP_POOL_TAG,
        &adapter->UsbdHandle);
    if (!NT_SUCCESS(status)) {
        UASP_LOG("USBD_CreateHandle(602) failed: 0x%08X\n", status);
        return SP_RETURN_ERROR;
    }

    /* Fetch Device Descriptor for logging. */
    RtlZeroMemory(&devDesc, sizeof(devDesc));
    status = AuroraUaspGetDescriptorSync(
        adapter, USB_DEVICE_DESCRIPTOR_TYPE, 0,
        &devDesc, sizeof(devDesc), &bytesRead);
    if (NT_SUCCESS(status)) {
        UASP_LOG("FindAdapter: VID=%04X PID=%04X bcdUSB=%04X\n",
                 devDesc.idVendor, devDesc.idProduct, devDesc.bcdUSB);
    }

    /* Fetch Configuration Descriptor header, then full configuration tree. */
    RtlZeroMemory(&cfgHdr, sizeof(cfgHdr));
    status = AuroraUaspGetDescriptorSync(
        adapter, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0,
        &cfgHdr, sizeof(cfgHdr), &bytesRead);
    if (!NT_SUCCESS(status) || cfgHdr.wTotalLength < sizeof(cfgHdr)) {
        UASP_LOG("GET_DESCRIPTOR(Config hdr) failed: 0x%08X len=%u\n",
                 status, cfgHdr.wTotalLength);
        goto fail;
    }

    cfgTotalLen = cfgHdr.wTotalLength;
    adapter->ConfigDescriptor = (PUSB_CONFIGURATION_DESCRIPTOR)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, cfgTotalLen, AURORA_UASP_POOL_TAG);
    if (adapter->ConfigDescriptor == NULL)
        goto fail;

    status = AuroraUaspGetDescriptorSync(
        adapter, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0,
        adapter->ConfigDescriptor, cfgTotalLen, &bytesRead);
    if (!NT_SUCCESS(status) || bytesRead < sizeof(USB_CONFIGURATION_DESCRIPTOR)) {
        UASP_LOG("GET_DESCRIPTOR(Config full %lu) failed: 0x%08X\n",
                 cfgTotalLen, status);
        goto fail;
    }
    adapter->ConfigDescriptorLength = bytesRead;

    if (aurora_uasp_parse_config_descriptor(
            (const uint8_t *)adapter->ConfigDescriptor,
            adapter->ConfigDescriptorLength,
            &adapter->InterfaceInfo) != 0) {
        UASP_LOG("No valid 4-pipe UAS (08/06/62) interface in config descriptor\n");
        goto fail;
    }

    UASP_LOG("UAS interface %u alt %u: CMD=0x%02X STS=0x%02X IN=0x%02X OUT=0x%02X devMaxStreams=%u\n",
             adapter->InterfaceInfo.interface_number,
             adapter->InterfaceInfo.alternate_setting,
             adapter->InterfaceInfo.cmd_ep.address,
             adapter->InterfaceInfo.status_ep.address,
             adapter->InterfaceInfo.data_in_ep.address,
             adapter->InterfaceInfo.data_out_ep.address,
             adapter->InterfaceInfo.device_max_streams);

    status = AuroraUaspSelectUasInterface(adapter);
    if (!NT_SUCCESS(status))
        goto fail;

    /*
     * Negotiate SuperSpeed Static Streams if both host and device support them.
     * Note: GUID_USB_CAPABILITY_STATIC_STREAMS takes a USHORT (2-byte) output buffer!
     */
    if (adapter->InterfaceInfo.device_max_streams >= 2u) {
        hostCapStatus = USBD_QueryUsbCapability(
            adapter->UsbdHandle,
            &kAuroraGuidUsbStaticStreams,
            sizeof(hostMaxStreamsU16),
            (PUCHAR)&hostMaxStreamsU16,
            NULL);
        if (NT_SUCCESS(hostCapStatus)) {
            hostMaxStreams = (ULONG)hostMaxStreamsU16;
        } else {
            UASP_LOG("Host static streams query failed (0x%08X); using non-stream mode\n",
                     hostCapStatus);
            hostMaxStreams = 0;
        }
    }

    negotiatedStreams = aurora_uasp_negotiate_streams(
        adapter->InterfaceInfo.device_max_streams,
        hostMaxStreams,
        AURORA_UASP_MAX_STREAMS);

    if (negotiatedStreams >= 2u) {
        openStrStatus = AuroraUaspOpenAllStreams(adapter, negotiatedStreams);
        if (!NT_SUCCESS(openStrStatus)) {
            UASP_LOG("OpenStaticStreams(%lu) failed (0x%08X)\n",
                     negotiatedStreams, openStrStatus);
            goto fail;
        }
    } else if (adapter->InterfaceInfo.device_max_streams >= 2u) {
        UASP_LOG("SuperSpeed UAS device requires static streams (dev=%u host=%lu cap=0x%08X)\n",
                 adapter->InterfaceInfo.device_max_streams, hostMaxStreams,
                 (ULONG)hostCapStatus);
        goto fail;
    }

    adapter->NegotiatedStreamCount = negotiatedStreams;
    adapter->StreamCount = negotiatedStreams;
    aurora_uasp_tag_pool_init(&adapter->TagPool, negotiatedStreams);
    adapter->CmdSlotCount = adapter->TagPool.slot_count;

    UASP_LOG("Streams=%lu (open=%u) -> concurrent SCSI slots=%lu\n",
             adapter->StreamCount, (ULONG)adapter->StreamsOpen,
             adapter->CmdSlotCount);

    status = AuroraUaspAllocateSlots(adapter);
    if (!NT_SUCCESS(status)) {
        UASP_LOG("AuroraUaspAllocateSlots failed: 0x%08X\n", status);
        goto fail;
    }

    AuroraUaspDiagAppend(adapter,
        "FindAdapter: VID=%04X PID=%04X bcdUSB=%04X if=%u alt=%u "
        "ep(c=%02X,s=%02X,i=%02X,o=%02X) devStr=%u hostCap=%08X hostStr=%lu "
        "openSt=%08X openStr=%lu(%u) slots=%lu\n",
        devDesc.idVendor, devDesc.idProduct, devDesc.bcdUSB,
        adapter->InterfaceInfo.interface_number,
        adapter->InterfaceInfo.alternate_setting,
        adapter->InterfaceInfo.cmd_ep.address,
        adapter->InterfaceInfo.status_ep.address,
        adapter->InterfaceInfo.data_in_ep.address,
        adapter->InterfaceInfo.data_out_ep.address,
        adapter->InterfaceInfo.device_max_streams,
        (ULONG)hostCapStatus, hostMaxStreams,
        (ULONG)openStrStatus, adapter->StreamCount, (ULONG)adapter->StreamsOpen,
        adapter->CmdSlotCount);

    /*
     * Use a WDM IO_WORKITEM (matching inbox uaspstor.sys) instead of
     * StorPortInitializeWorker: storport.sys polls Adapter->AllocatedWorkerCount
     * for 600 x 100ms (~64-67s) during SurpriseRemoval/RemoveDevice before
     * invoking HwFreeAdapterResources, whereas an IO_WORKITEM is drained and
     * freed cleanly in HwFreeAdapterResources without delaying PnP teardown.
     */
    adapter->RecoveryWorkItem = IoAllocateWorkItem(adapter->AdapterDeviceObject);
    if (adapter->RecoveryWorkItem == NULL) {
        UASP_LOG("IoAllocateWorkItem failed\n");
        goto fail;
    }
    AuroraUaspDiagFlushSync(adapter);

    /*
     * Configure StorPort adapter parameters.
     *
     * CRITICAL FOR APPLE SILICON:
     * Setting Dma64BitAddresses = SCSI_DMA64_MINIPORT_FULL64BIT_NO_BOUNDARY_REQ_SUPPORTED
     * causes storport.sys to raise Adapter->HighestAcceptableAddress from
     * 0xFFFFFFFF (4 GiB - 1) to 0xFFFFFFFFFFFFFFFF, avoiding STATUS_NO_MEMORY
     * (0xC0000017 / Event 591) on platforms where all RAM lies above 1 TiB.
     */
    ConfigInfo->VirtualDevice = TRUE;
    ConfigInfo->Dma64BitAddresses =
        SCSI_DMA64_MINIPORT_FULL64BIT_NO_BOUNDARY_REQ_SUPPORTED;
    ConfigInfo->SynchronizationModel = StorSynchronizeFullDuplex;
    ConfigInfo->SrbType = SRB_TYPE_STORAGE_REQUEST_BLOCK;
    ConfigInfo->AddressType = STORAGE_ADDRESS_TYPE_BTL8;
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MaximumNumberOfTargets = 1;
    ConfigInfo->MaximumNumberOfLogicalUnits = AURORA_UASP_MAX_LUNS;
    ConfigInfo->MaximumTransferLength = AURORA_UASP_MAX_TRANSFER_LENGTH;
    ConfigInfo->NumberOfPhysicalBreaks = AURORA_UASP_MAX_PHYSICAL_BREAKS;
    ConfigInfo->AlignmentMask = FILE_BYTE_ALIGNMENT;
    ConfigInfo->ScatterGather = TRUE;
    ConfigInfo->Master = TRUE;
    ConfigInfo->CachesData = TRUE;
    ConfigInfo->ResetTargetSupported = TRUE;
    ConfigInfo->WmiDataProvider = FALSE;
    ConfigInfo->MaxNumberOfIO = adapter->CmdSlotCount;
    ConfigInfo->MaxIOsPerLun = adapter->CmdSlotCount;

    return SP_RETURN_FOUND;

fail:
    AuroraUaspCloseAllStreams(adapter, TRUE);
    AuroraUaspFreeSlots(adapter);
    AuroraUaspDiagAppend(adapter, "t=%llu FindAdapter failed\n",
                         KeQueryInterruptTime() / 10000ULL);
    AuroraUaspDiagFlushSync(adapter);

    if (adapter->RecoveryWorkItem != NULL) {
        IoFreeWorkItem(adapter->RecoveryWorkItem);
        adapter->RecoveryWorkItem = NULL;
    }
    if (adapter->ConfigDescriptor != NULL) {
        ExFreePoolWithTag(adapter->ConfigDescriptor, AURORA_UASP_POOL_TAG);
        adapter->ConfigDescriptor = NULL;
    }
    if (adapter->UsbdHandle != NULL) {
        USBD_CloseHandle(adapter->UsbdHandle);
        adapter->UsbdHandle = NULL;
    }
    return SP_RETURN_ERROR;
}

static BOOLEAN
AuroraUaspInitialize(_In_ PVOID DeviceExtension)
{
    PAURORA_UASP_ADAPTER adapter = (PAURORA_UASP_ADAPTER)DeviceExtension;

    UASP_LOG("HwInitialize: ready (slots=%lu streams=%lu)\n",
             adapter->CmdSlotCount, adapter->StreamCount);
    return TRUE;
}

static BOOLEAN
AuroraUaspStartIo(
    _In_ PVOID DeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK LegacySrb)
{
    PAURORA_UASP_ADAPTER adapter = (PAURORA_UASP_ADAPTER)DeviceExtension;
    PSTORAGE_REQUEST_BLOCK srb = (PSTORAGE_REQUEST_BLOCK)LegacySrb;
    ULONG func;

    if (srb == NULL)
        return TRUE;

    func = SrbGetSrbFunction(srb);

    switch (func) {
    case SRB_FUNCTION_EXECUTE_SCSI:
        AuroraUaspStartScsiCommand(adapter, srb);
        return TRUE;

    case SRB_FUNCTION_PNP:
        AuroraUaspHandlePnp(adapter, srb);
        return TRUE;

    case SRB_FUNCTION_POWER:
        AuroraUaspHandlePower(adapter, srb);
        return TRUE;

    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
        AuroraUaspHandleResetSrb(adapter, srb, AURORA_RECOVER_LUN_RESET);
        return TRUE;

    case SRB_FUNCTION_RESET_DEVICE:
    case SRB_FUNCTION_RESET_BUS:
        AuroraUaspHandleResetSrb(adapter, srb, AURORA_RECOVER_PORT_RESET);
        return TRUE;

    case SRB_FUNCTION_ABORT_COMMAND:
    case SRB_FUNCTION_TERMINATE_IO:
        AuroraUaspCancelAllSlots(adapter);
        SrbSetSrbStatus(srb, SRB_STATUS_SUCCESS);
        StorPortNotification(RequestComplete, adapter, srb);
        return TRUE;

    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_SHUTDOWN:
    case SRB_FUNCTION_CLAIM_DEVICE:
    case SRB_FUNCTION_RELEASE_DEVICE:
    case SRB_FUNCTION_FLUSH_QUEUE:
    case SRB_FUNCTION_RELEASE_QUEUE:
        SrbSetSrbStatus(srb, SRB_STATUS_SUCCESS);
        StorPortNotification(RequestComplete, adapter, srb);
        return TRUE;

    case SRB_FUNCTION_IO_CONTROL:
    case SRB_FUNCTION_WMI:
    default:
        SrbSetSrbStatus(srb, SRB_STATUS_INVALID_REQUEST);
        StorPortNotification(RequestComplete, adapter, srb);
        return TRUE;
    }
}

static BOOLEAN
AuroraUaspResetBus(
    _In_ PVOID DeviceExtension,
    _In_ ULONG PathId)
{
    PAURORA_UASP_ADAPTER adapter = (PAURORA_UASP_ADAPTER)DeviceExtension;

    UNREFERENCED_PARAMETER(PathId);

    UASP_LOG("HwResetBus called\n");
    AuroraUaspCancelAllSlots(adapter);
    if (InterlockedCompareExchange(&adapter->Removing, 0, 0) == 0)
        AuroraUaspScheduleRecovery(adapter, AURORA_RECOVER_PORT_RESET);
    return TRUE;
}

static SCSI_ADAPTER_CONTROL_STATUS
AuroraUaspAdapterControl(
    _In_ PVOID DeviceExtension,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters)
{
    PAURORA_UASP_ADAPTER adapter = (PAURORA_UASP_ADAPTER)DeviceExtension;

    switch (ControlType) {
    case ScsiQuerySupportedControlTypes: {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list =
            (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        if (list == NULL)
            return ScsiAdapterControlUnsuccessful;
        if (list->MaxControlType > ScsiQuerySupportedControlTypes)
            list->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        if (list->MaxControlType > ScsiStopAdapter)
            list->SupportedTypeList[ScsiStopAdapter] = TRUE;
        if (list->MaxControlType > ScsiRestartAdapter)
            list->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        return ScsiAdapterControlSuccess;
    }

    case ScsiStopAdapter: {
        KIRQL oldIrql;
        AuroraUaspDiagAppend(adapter, "t=%llu ScsiStopAdapter irql=%u\n",
                             KeQueryInterruptTime() / 10000ULL,
                             (ULONG)KeGetCurrentIrql());
        KeAcquireSpinLock(&adapter->IoGateLock, &oldIrql);
        InterlockedExchange(&adapter->Stopping, 1);
        KeReleaseSpinLock(&adapter->IoGateLock, oldIrql);
        AuroraUaspCancelAllSlots(adapter);
        if (KeGetCurrentIrql() == PASSIVE_LEVEL)
            (VOID)AuroraUaspWaitForDrain(adapter, 3000u);
        return ScsiAdapterControlSuccess;
    }

    case ScsiRestartAdapter: {
        KIRQL oldIrql;
        AuroraUaspDiagAppend(adapter, "t=%llu ScsiRestartAdapter irql=%u\n",
                             KeQueryInterruptTime() / 10000ULL,
                             (ULONG)KeGetCurrentIrql());
        KeAcquireSpinLock(&adapter->IoGateLock, &oldIrql);
        InterlockedExchange(&adapter->Stopping, 0);
        KeReleaseSpinLock(&adapter->IoGateLock, oldIrql);
        return ScsiAdapterControlSuccess;
    }

    default:
        return ScsiAdapterControlUnsuccessful;
    }
}

static VOID
AuroraUaspFreeAdapterResources(_In_ PVOID DeviceExtension)
{
    PAURORA_UASP_ADAPTER adapter = (PAURORA_UASP_ADAPTER)DeviceExtension;
    LARGE_INTEGER timeout;
    KIRQL oldIrql;
    NTSTATUS waitSt = STATUS_SUCCESS;

    UASP_LOG("HwFreeAdapterResources: tearing down (surprise=%ld)\n",
             InterlockedCompareExchange(&adapter->SurpriseRemoved, 0, 0));

    KeAcquireSpinLock(&adapter->ResetLock, &oldIrql);
    InterlockedExchange(&adapter->Removing, 1);
    KeReleaseSpinLock(&adapter->ResetLock, oldIrql);
    KeAcquireSpinLock(&adapter->IoGateLock, &oldIrql);
    KeReleaseSpinLock(&adapter->IoGateLock, oldIrql);

    AuroraUaspCancelAllSlots(adapter);
    (VOID)AuroraUaspWaitForDrain(adapter, AURORA_UASP_DRAIN_TIMEOUT_MS);

    /* Wait for any running PASSIVE_LEVEL recovery work item to finish. */
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        timeout.QuadPart = -((LONGLONG)AURORA_UASP_DRAIN_TIMEOUT_MS * 20000LL);
        waitSt = KeWaitForSingleObject(&adapter->RecoveryIdleEvent, Executive,
                                       KernelMode, FALSE, &timeout);
    }

    /* Defensively complete any lingering reset SRB before releasing resources. */
    {
        PSTORAGE_REQUEST_BLOCK pendingReset = NULL;
        KeAcquireSpinLock(&adapter->ResetLock, &oldIrql);
        pendingReset = adapter->PendingResetSrb;
        adapter->PendingResetSrb = NULL;
        KeReleaseSpinLock(&adapter->ResetLock, oldIrql);
        if (pendingReset != NULL) {
            SrbSetSrbStatus(pendingReset, SRB_STATUS_NO_DEVICE);
            StorPortNotification(RequestComplete, adapter, pendingReset);
        }
    }

    /*
     * Do NOT issue synchronous USB URBs (such as CLOSE_STATIC_STREAMS) during
     * HwFreeAdapterResources: USBHUB3 automatically tears down any remaining
     * static streams on device remove/reconfiguration; simply release our
     * local stream descriptors.
     */
    AuroraUaspCloseAllStreams(adapter, FALSE);
    AuroraUaspFreeSlots(adapter);

    AuroraUaspDiagAppend(adapter, "t=%llu FreeAdapterResources surprise=%ld\n",
                         KeQueryInterruptTime() / 10000ULL,
                         InterlockedCompareExchange(&adapter->SurpriseRemoved, 0, 0));
    AuroraUaspDiagFlushSync(adapter);

    if (adapter->RecoveryWorkItem != NULL && waitSt == STATUS_SUCCESS) {
        IoFreeWorkItem(adapter->RecoveryWorkItem);
        adapter->RecoveryWorkItem = NULL;
    }

    if (adapter->ConfigDescriptor != NULL) {
        ExFreePoolWithTag(adapter->ConfigDescriptor, AURORA_UASP_POOL_TAG);
        adapter->ConfigDescriptor = NULL;
    }

    if (adapter->UsbdHandle != NULL) {
        USBD_CloseHandle(adapter->UsbdHandle);
        adapter->UsbdHandle = NULL;
    }
}

DRIVER_INITIALIZE DriverEntry;

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    HW_INITIALIZATION_DATA init;
    ULONG status;

    UASP_LOG("DriverEntry: AuroraUasp 0.1.6.0\n");
    if (RegistryPath != NULL && RegistryPath->Buffer != NULL &&
        RegistryPath->Length < sizeof(gAuroraServiceKeyPath)) {
        RtlCopyMemory(gAuroraServiceKeyPath, RegistryPath->Buffer,
                      RegistryPath->Length);
        gAuroraServiceKeyPath[RegistryPath->Length / sizeof(WCHAR)] = L'\0';
        gAuroraServiceKeyLen = RegistryPath->Length;
    }

    RtlZeroMemory(&init, sizeof(init));
    init.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);
    init.AdapterInterfaceType = Internal;

    init.HwInitialize = AuroraUaspInitialize;
    init.HwStartIo = AuroraUaspStartIo;
    init.HwFindAdapter = (PVOID)AuroraUaspFindAdapter;
    init.HwResetBus = AuroraUaspResetBus;
    init.HwAdapterControl = AuroraUaspAdapterControl;
    init.HwFreeAdapterResources = AuroraUaspFreeAdapterResources;

    init.DeviceExtensionSize = sizeof(AURORA_UASP_ADAPTER);
    init.SpecificLuExtensionSize = 0;
    init.SrbExtensionSize = sizeof(AURORA_UASP_SRB_EXT);
    init.NumberOfAccessRanges = 0;

    init.MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;
    init.NeedPhysicalAddresses = FALSE;
    init.TaggedQueuing = TRUE;
    init.AutoRequestSense = TRUE;
    init.MultipleRequestPerLu = TRUE;

    init.FeatureSupport = STOR_FEATURE_VIRTUAL_MINIPORT |
                          STOR_FEATURE_FULL_PNP_DEVICE_CAPABILITIES;
    init.SrbTypeFlags = SRB_TYPE_FLAG_STORAGE_REQUEST_BLOCK;
    init.AddressTypeFlags = ADDRESS_TYPE_FLAG_BTL8;

    status = StorPortInitialize(DriverObject, RegistryPath, &init, NULL);
    if (status != STATUS_SUCCESS) {
        UASP_LOG("StorPortInitialize failed: 0x%08X\n", status);
    }
    return (NTSTATUS)status;
}
