/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * AppleSmcButtons KMDF plumbing: DriverEntry, PnP/power, and the empty-_CRS
 * contract check.  The VHF child, the poll thread and the SMC link live in
 * AppleSmcButtonsHw.c; the decode and the HID collection are the host-tested
 * cores next door.
 *
 * The device STARTS EVEN WHEN THE SMC TRANSPORT IS ABSENT.  The owning SMC
 * driver may not have published its interface yet (normal early in boot), so
 * the poll thread opens the link lazily and retries; a start failure here would
 * only cost a yellow bang and the diagnostic context that explains it.  The one
 * thing that DOES fail the start is a non-empty _CRS, which would mean the ACPI
 * table and this driver disagree about what this devnode is.
 */

#include "AppleSmcButtons.h"

#ifndef APPLE_SMC_BUTTONS_ENABLE_DIAGNOSTICS
#define APPLE_SMC_BUTTONS_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SMC_BUTTONS_ENABLE_DIAGNOSTICS
#define BTN_LOG(_level, _format, ...)                                       \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "AppleSmcButtons: " _format, __VA_ARGS__))
#else
#define BTN_LOG(_level, _format, ...) do { } while (0)
#endif

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleSmcButtonsEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

C_ASSERT(NTASI_SMCBTN_SYS_BUTTON_LID == SYS_BUTTON_LID);
C_ASSERT(NTASI_SMCBTN_SYS_BUTTON_LID_OPEN == SYS_BUTTON_LID_OPEN);
C_ASSERT(NTASI_SMCBTN_SYS_BUTTON_LID_CLOSED == SYS_BUTTON_LID_CLOSED);
C_ASSERT(NTASI_SMCBTN_SYS_BUTTON_LID_INITIAL == SYS_BUTTON_LID_INITIAL);
C_ASSERT(NTASI_SMCBTN_SYS_BUTTON_LID_CHANGED == SYS_BUTTON_LID_CHANGED);

/* LidSwitch from the devnode's Device parameters, read before the device exists. */
static BOOLEAN
AppleSmcButtonsLidSwitchRequested(
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDFKEY key;
    UNICODE_STRING name;
    ULONG value = 0;

    PAGED_CODE();

    if (!NT_SUCCESS(WdfFdoInitOpenRegistryKey(DeviceInit, PLUGPLAY_REGKEY_DEVICE,
                                              KEY_READ, WDF_NO_OBJECT_ATTRIBUTES,
                                              &key)))
        return FALSE;
    RtlInitUnicodeString(&name, L"LidSwitch");
    if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value)))
        value = 0;
    WdfRegistryClose(key);
    return value != 0 ? TRUE : FALSE;
}

/*
 * The lid switch: a default queue for the three poclass IOCTLs, a manual queue
 * that parks IOCTL_GET_SYS_BUTTON_EVENT until the lid changes, and the
 * GUID_DEVICE_LID interface Windows' power manager opens.  Neither queue is
 * power-managed: an event request must stay parked across a D-state change.
 * Any failure leaves the lid off and the power button working.
 */
static NTSTATUS
AppleSmcButtonsLidCreate(
    PAPPLE_SMC_BUTTONS_CONTEXT Context
    )
{
    WDF_IO_QUEUE_CONFIG queueConfig;
    NTSTATUS status;

    PAGED_CODE();

    ntasi_smcbtn_lid_init(&Context->Lid);
    status = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &Context->LidLock);
    if (!NT_SUCCESS(status))
        return status;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.PowerManaged = WdfFalse;
    queueConfig.EvtIoDeviceControl = AppleSmcButtonsEvtIoDeviceControl;
    status = WdfIoQueueCreate(Context->Device, &queueConfig,
                              WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status))
        return status;

    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchManual);
    queueConfig.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(Context->Device, &queueConfig,
                              WDF_NO_OBJECT_ATTRIBUTES, &Context->LidEventQueue);
    if (!NT_SUCCESS(status))
        return status;

    return WdfDeviceCreateDeviceInterface(Context->Device, &GUID_DEVICE_LID, NULL);
}

/* Complete one parked event request with the pending event.  LidLock held. */
static VOID
AppleSmcButtonsLidDeliverLocked(
    PAPPLE_SMC_BUTTONS_CONTEXT Context
    )
{
    WDFREQUEST request;
    PULONG out = NULL;

    while (Context->LidPendingEvent != 0 &&
           NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Context->LidEventQueue,
                                                    &request))) {
        if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(request, sizeof(ULONG),
                                                       (PVOID *)&out, NULL))) {
            WdfRequestComplete(request, STATUS_BUFFER_TOO_SMALL);
            continue;
        }
        *out = Context->LidPendingEvent;
        Context->LidPendingEvent = 0;
        Context->LidEventsDelivered++;
        Context->TelemetryDirty = TRUE;
        WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, sizeof(ULONG));
    }
}

VOID
AppleSmcButtonsLidReport(
    PAPPLE_SMC_BUTTONS_CONTEXT Context,
    BOOLEAN Closed
    )
{
    ULONG event;

    if (!Context->LidSwitchEnabled)
        return;

    WdfWaitLockAcquire(Context->LidLock, NULL);
    event = ntasi_smcbtn_lid_update(&Context->Lid, Closed ? true : false);
    if (event != 0) {
        Context->LidPendingEvent = event;
        Context->LidLastEvent = event;
        Context->LidEventsReported++;
        Context->TelemetryDirty = TRUE;
        BTN_LOG(DPFLTR_INFO_LEVEL, "lid event 0x%08lX\n", event);
    }
    AppleSmcButtonsLidDeliverLocked(Context);
    WdfWaitLockRelease(Context->LidLock);
}

VOID
AppleSmcButtonsEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    PAPPLE_SMC_BUTTONS_CONTEXT context =
        AppleSmcButtonsGetContext(WdfIoQueueGetDevice(Queue));
    PULONG word = NULL;
    PBOOLEAN open = NULL;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_GET_SYS_BUTTON_CAPS:
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG),
                                                (PVOID *)&word, NULL);
        if (!NT_SUCCESS(status))
            break;
        *word = SYS_BUTTON_LID;
        InterlockedIncrement((volatile LONG *)&context->LidCapsQueries);
        context->TelemetryDirty = TRUE;
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(ULONG));
        return;

    case IOCTL_GET_SYS_BUTTON_EVENT:
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG),
                                                (PVOID *)&word, NULL);
        if (!NT_SUCCESS(status))
            break;
        WdfWaitLockAcquire(context->LidLock, NULL);
        context->LidEventRequests++;
        context->TelemetryDirty = TRUE;
        if (context->LidPendingEvent != 0) {
            *word = context->LidPendingEvent;
            context->LidPendingEvent = 0;
            context->LidEventsDelivered++;
            WdfWaitLockRelease(context->LidLock);
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS,
                                              sizeof(ULONG));
            return;
        }
        status = WdfRequestForwardToIoQueue(Request, context->LidEventQueue);
        WdfWaitLockRelease(context->LidLock);
        if (NT_SUCCESS(status))
            return;
        break;

    case IOCTL_QUERY_LID:
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(BOOLEAN),
                                                (PVOID *)&open, NULL);
        if (!NT_SUCCESS(status))
            break;
        WdfWaitLockAcquire(context->LidLock, NULL);
        *open = ntasi_smcbtn_lid_reported_open(&context->Lid) ? TRUE : FALSE;
        context->LidQueries++;
        WdfWaitLockRelease(context->LidLock);
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(BOOLEAN));
        return;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    WdfRequestComplete(Request, status);
}

NTSTATUS
AppleSmcButtonsEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_SMC_BUTTONS_CONTEXT context;
    WDFDEVICE device;
    BOOLEAN lidSwitch;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    PAGED_CODE();

    lidSwitch = AppleSmcButtonsLidSwitchRequested(DeviceInit);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleSmcButtonsEvtPrepareHardware;
    callbacks.EvtDeviceD0Entry = AppleSmcButtonsEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleSmcButtonsEvtD0Exit;
    callbacks.EvtDeviceSelfManagedIoCleanup =
        AppleSmcButtonsEvtSelfManagedIoCleanup;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                            APPLE_SMC_BUTTONS_CONTEXT);
    /* Every callback path may join the poll thread, which blocks on a bounded
     * SMC mailbox poll in another driver, so none may run above PASSIVE_LEVEL. */
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleSmcButtonsGetContext(device);
    RtlZeroMemory(context, sizeof(*context));
    context->Device = device;
    KeInitializeEvent(&context->PollStop, NotificationEvent, FALSE);
    KeInitializeEvent(&context->PollWake, SynchronizationEvent, FALSE);
    AppleSmcButtonsLinkInit(&context->Link);

    if (lidSwitch) {
        status = AppleSmcButtonsLidCreate(context);
        context->LidSwitchEnabled = NT_SUCCESS(status) ? TRUE : FALSE;
        if (!NT_SUCCESS(status))
            BTN_LOG(DPFLTR_ERROR_LEVEL, "lid switch not created (%08lX)\n",
                    (ULONG)status);
    }

    BTN_LOG(DPFLTR_INFO_LEVEL, "device added (lid switch %s)\n",
            context->LidSwitchEnabled ? "on" : "off");
    return STATUS_SUCCESS;
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kSmcBtnGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static NTSTATUS
AppleSmcButtonsDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PAPPLE_SMC_BUTTONS_CONTEXT context = (PAPPLE_SMC_BUTTONS_CONTEXT)Context;
    LONG off;
    LONG prev;

    if (context == NULL || SettingGuid == NULL || Value == NULL ||
        ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kSmcBtnGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    prev = InterlockedExchange(&context->DisplayOff, off);
    if (off == 0 && prev != 0 && context->PollRunning)
        KeSetEvent(&context->PollWake, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcButtonsEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SMC_BUTTONS_CONTEXT context = AppleSmcButtonsGetContext(Device);
    ULONG count;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    PAGED_CODE();

    /*
     * NTAS0054's _CRS is an empty resource template and this driver depends on
     * that: the ASC and SRAM windows belong exclusively to the SMC transport
     * owner.  Anything at all in the translated list means the ACPI table and
     * this driver disagree about what this devnode is.  Fail closed.
     */
    count = WdfCmResourceListGetCount(ResourcesTranslated);
    if (count != 0) {
        BTN_LOG(DPFLTR_ERROR_LEVEL,
                "unexpected _CRS: %u resource(s); NTAS0054 must be empty\n",
                (unsigned)count);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (context->DisplayStateHandle == NULL) {
        if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
                WdfDeviceWdmGetDeviceObject(Device),
                &kSmcBtnGuidConsoleDisplayState,
                AppleSmcButtonsDisplayStateCallback,
                context,
                &context->DisplayStateHandle))) {
            context->DisplayStateHandle = NULL;
        }
    }
    return STATUS_SUCCESS;
}

/*
 * Read a DWORD from the devnode's Device parameters key, returning Default when
 * the value is absent or unreadable.  Used only for the optional long-press
 * action, which is off unless explicitly enabled.
 */
static ULONG
AppleSmcButtonsReadParameter(
    WDFDEVICE Device,
    PCWSTR Name,
    ULONG Default
    )
{
    WDFKEY key;
    UNICODE_STRING name;
    ULONG value = Default;
    NTSTATUS status;

    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status))
        return Default;

    RtlInitUnicodeString(&name, Name);
    if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value)))
        value = Default;

    WdfRegistryClose(key);
    return value;
}

NTSTATUS
AppleSmcButtonsEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_SMC_BUTTONS_CONTEXT context = AppleSmcButtonsGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    /*
     * The hold -> Ctrl+Alt+Del action is OFF by default: the Secure Attention
     * Sequence switches desktops between the chord's key-down and key-up, which
     * can strand the modifiers "held" in the user's session and freeze input.
     * The safe short-tap -> Win+L lock always runs; a caller opts the long
     * press in with EnableLongPress=1 under the device's Device parameters key.
     */
    context->LongPressEnabled =
        AppleSmcButtonsReadParameter(Device, L"EnableLongPress", 0) != 0;
    context->LockOnLidClose =
        AppleSmcButtonsReadParameter(Device, L"LockOnLidClose", 0) != 0;
    context->PowerButtonMode = AppleSmcButtonsReadParameter(Device, L"PowerButtonMode", 0);
    context->TelemetryDirty = TRUE;

    /*
     * Create the HID child once, then start the poll thread.  VHF creation
     * failing is not fatal to D0: the device stays up so its diagnostics remain
     * readable, it simply never publishes a button.  The poll thread starting
     * IS required -- without it nothing is ever read -- but its inability to
     * find the SMC interface yet is expected and handled inside the thread.
     */
    status = AppleSmcButtonsCreateVhf(context);
    if (!NT_SUCCESS(status)) {
        BTN_LOG(DPFLTR_ERROR_LEVEL, "VHF child not created (%08lX)\n",
                (ULONG)status);
        /* fall through: still start polling so state is observable */
    }

    status = AppleSmcButtonsStartPolling(context);
    if (!NT_SUCCESS(status)) {
        BTN_LOG(DPFLTR_ERROR_LEVEL, "poll thread not started (%08lX)\n",
                (ULONG)status);
        return status;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcButtonsEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_SMC_BUTTONS_CONTEXT context = AppleSmcButtonsGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);

    /* Join the poll thread before returning: it owns the only SMC link. */
    AppleSmcButtonsStopPolling(context);
    return STATUS_SUCCESS;
}

VOID
AppleSmcButtonsEvtSelfManagedIoCleanup(
    WDFDEVICE Device
    )
{
    PAPPLE_SMC_BUTTONS_CONTEXT context = AppleSmcButtonsGetContext(Device);

    PAGED_CODE();

    if (context->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(context->DisplayStateHandle);
        context->DisplayStateHandle = NULL;
    }
    AppleSmcButtonsStopPolling(context);
    AppleSmcButtonsDeleteVhf(context);
    AppleSmcButtonsLinkClose(&context->Link);
}
