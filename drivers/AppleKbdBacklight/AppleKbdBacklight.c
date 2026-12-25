/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Apple keyboard backlight over a firmware-published FPWM/PMGR pair. */

#include "AppleKbdBacklight.h"

#include "../ApplePmgr/ApplePmgrCore.h"

#ifndef APPLE_KBL_ENABLE_DIAGNOSTICS
#define APPLE_KBL_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_KBL_ENABLE_DIAGNOSTICS
#define KBL_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                              \
               "AppleKbdBacklight: " _format, __VA_ARGS__))
#else
#define KBL_LOG(_level, _format, ...) do { } while (0)
#endif

static
NTSTATUS
AppleKblMapResource(
    _Inout_ PAPPLE_KBL_MMIO Target,
    _In_ PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    if (Descriptor->u.Memory.Length == 0u)
        return STATUS_INVALID_PARAMETER;

    Target->Base = (PUCHAR)MmMapIoSpaceEx(
        Descriptor->u.Memory.Start, Descriptor->u.Memory.Length,
        PAGE_READWRITE | PAGE_NOCACHE);
    if (Target->Base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Target->Length = Descriptor->u.Memory.Length;
    Target->PhysicalBase = Descriptor->u.Memory.Start.QuadPart;
    return STATUS_SUCCESS;
}

static
VOID
AppleKblUnmapResource(
    _Inout_ PAPPLE_KBL_MMIO Target
    )
{
    if (Target->Base != NULL) {
        MmUnmapIoSpace(Target->Base, Target->Length);
    }
    Target->Base = NULL;
    Target->Length = 0u;
    Target->PhysicalBase = 0u;
}

static
ULONG
AppleKblReadPs(
    _In_ PAPPLE_KBL_MMIO Resource,
    _In_ ULONG Offset
    )
{
    return READ_REGISTER_ULONG((PULONG)(Resource->Base + Offset));
}

static
VOID
AppleKblWritePwm(
    _In_ PAPPLE_KBL_DEVICE_CONTEXT Context,
    _In_ ULONG Offset,
    _In_ ULONG Value
    )
{
    WRITE_REGISTER_ULONG((PULONG)(Context->Pwm.Base + Offset), Value);
}

static
VOID
AppleKblWritePs(
    _In_ PAPPLE_KBL_MMIO Resource,
    _In_ ULONG Offset,
    _In_ ULONG Value
    )
{
    WRITE_REGISTER_ULONG((PULONG)(Resource->Base + Offset), Value);
}

/*
 * m1n1 pmgr_set_mode(): read, clear AUTO_ENABLE/WAS_*, set PS_TARGET, then
 * poll PS_ACTUAL with a bounded budget.  Returns the pre-write register
 * value through InitialValue so D0 exit can restore leaf domains.
 */
static
NTSTATUS
AppleKblPowerDomainToMode(
    _In_ PAPPLE_KBL_MMIO Resource,
    _In_ ULONG Offset,
    _In_ UINT8 TargetMode,
    _Out_opt_ PULONG InitialValue
    )
{
    ULONG value = AppleKblReadPs(Resource, Offset);
    ULONG iteration;

    if (InitialValue != NULL)
        *InitialValue = value;
    if (apple_pmgr_dev_disabled(value)) {
        KBL_LOG(DPFLTR_ERROR_LEVEL,
                "PS +0x%03lx reads %08lx: device fused off\n", Offset, value);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (apple_pmgr_mode_reached(value, TargetMode) &&
        apple_pmgr_ps_target(value) == (TargetMode & 0xfu))
        return STATUS_SUCCESS;

    AppleKblWritePs(Resource, Offset,
                    apple_pmgr_set_mode_value(value, TargetMode));
    for (iteration = 0u; iteration < APPLE_KBL_PMGR_POLL_ITERATIONS;
         iteration++) {
        value = AppleKblReadPs(Resource, Offset);
        if (apple_pmgr_mode_reached(value, TargetMode))
            return STATUS_SUCCESS;
        if (apple_pmgr_parent_off(value))
            break;
        KeStallExecutionProcessor(APPLE_KBL_PMGR_POLL_STALL_US);
    }
    KBL_LOG(DPFLTR_ERROR_LEVEL,
            "PS +0x%03lx did not settle to %u (last %08lx)\n",
            Offset, TargetMode, value);
    return STATUS_DEVICE_POWER_FAILURE;
}

/* Caller holds StateLock. */
static
NTSTATUS
AppleKblApplyBrightness(
    _In_ PAPPLE_KBL_DEVICE_CONTEXT Context,
    _In_ ULONG Brightness
    )
{
    APPLE_KBL_CYCLES cycles;

    if (!Context->PoweredOn || Context->Pwm.Base == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (Brightness > APPLE_KBL_MAX_BRIGHTNESS)
        return STATUS_INVALID_PARAMETER;

    if (Brightness == 0u) {
        AppleKblWritePwm(Context, APPLE_KBL_FPWM_CTRL,
                         APPLE_KBL_FPWM_CTRL_STOP);
    } else {
        if (!apple_kbl_cycles_for_brightness(
                APPLE_KBL_CLOCK_HZ, APPLE_KBL_PERIOD_NS, Brightness,
                APPLE_KBL_MAX_BRIGHTNESS, &cycles))
            return STATUS_INVALID_PARAMETER;
        /* Cycle registers are shadowed until the CTRL write; keep the
         * pwm-apple order ON, OFF, CTRL. */
        AppleKblWritePwm(Context, APPLE_KBL_FPWM_ON_CYCLES,
                         cycles.OnCycles);
        AppleKblWritePwm(Context, APPLE_KBL_FPWM_OFF_CYCLES,
                         cycles.OffCycles);
        AppleKblWritePwm(Context, APPLE_KBL_FPWM_CTRL,
                         APPLE_KBL_FPWM_CTRL_RUN);
    }

    Context->Brightness = Brightness;
    KBL_LOG(DPFLTR_INFO_LEVEL, "brightness=%lu applied\n", Brightness);
    return STATUS_SUCCESS;
}

/* The level to show: dark while the display is off or the keyboard is idle.
 * Caller holds StateLock. */
static
ULONG
AppleKblEffectiveTarget(
    _In_ PAPPLE_KBL_DEVICE_CONTEXT Context
    )
{
    if (Context->DisplayOff || Context->Idle)
        return 0u;
    return apple_kbl_la_target_brightness(
        &Context->LampArray, Context->AutonomousBrightness);
}

/*
 * Recompute the level from the LampArray state and the driver-owned level,
 * and program it when powered; otherwise D0 entry programs it.  Caller
 * holds StateLock.
 */
static
NTSTATUS
AppleKblRefreshLocked(
    _In_ PAPPLE_KBL_DEVICE_CONTEXT Context
    )
{
    ULONG target = AppleKblEffectiveTarget(Context);

    if (!Context->PoweredOn) {
        Context->Brightness = target;
        return STATUS_SUCCESS;
    }
    return AppleKblApplyBrightness(Context, target);
}

/* (Re)start the idle countdown; a running timer is restarted. */
static
VOID
AppleKblRestartIdleTimer(
    _In_ PAPPLE_KBL_DEVICE_CONTEXT Context
    )
{
    if (Context->IdleTimer != NULL && Context->IdleOffSeconds != 0u)
        (VOID)WdfTimerStart(Context->IdleTimer,
                            WDF_REL_TIMEOUT_IN_SEC(Context->IdleOffSeconds));
}

/* Input seen, or the display came back: light up again if idle. */
static
VOID
AppleKblUserActive(
    _In_ PAPPLE_KBL_DEVICE_CONTEXT Context
    )
{
    KIRQL irql;

    KeAcquireSpinLock(&Context->StateLock, &irql);
    if (Context->Idle) {
        Context->Idle = FALSE;
        (VOID)AppleKblRefreshLocked(Context);
    }
    KeReleaseSpinLock(&Context->StateLock, irql);
    AppleKblRestartIdleTimer(Context);
}

VOID
AppleKblEvtIdleTimer(
    WDFTIMER Timer
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context =
        AppleKblGetDeviceContext(WdfTimerGetParentObject(Timer));
    KIRQL irql;

    KeAcquireSpinLock(&context->StateLock, &irql);
    if (!context->Idle) {
        context->Idle = TRUE;
        (VOID)AppleKblRefreshLocked(context);
        KBL_LOG(DPFLTR_INFO_LEVEL, "idle %lus: off\n", context->IdleOffSeconds);
    }
    KeReleaseSpinLock(&context->StateLock, irql);
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kConsoleDisplayStateGuid = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static
NTSTATUS
AppleKblDisplayPowerCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context = (PAPPLE_KBL_DEVICE_CONTEXT)Context;
    ULONG displayState;
    BOOLEAN displayOff;
    KIRQL irql;

    if (context == NULL || SettingGuid == NULL || Value == NULL ||
        ValueLength < sizeof(ULONG) ||
        !IsEqualGUID(SettingGuid, &kConsoleDisplayStateGuid))
        return STATUS_SUCCESS;

    displayState = *(const ULONG *)Value;
    displayOff = (displayState == 0u) ? TRUE : FALSE;

    KeAcquireSpinLock(&context->StateLock, &irql);
    if (context->DisplayOff != displayOff) {
        context->DisplayOff = displayOff;
        (VOID)AppleKblRefreshLocked(context);
    }
    KeReleaseSpinLock(&context->StateLock, irql);
    KBL_LOG(DPFLTR_INFO_LEVEL, "display-state=%lu backlight=%s\n",
            displayState, displayOff ? "off" : "restored");
    if (displayOff) {
        if (context->IdleTimer != NULL)
            (VOID)WdfTimerStop(context->IdleTimer, FALSE);
    } else {
        AppleKblUserActive(context);
    }
    return STATUS_SUCCESS;
}

static
NTSTATUS
AppleKblLampArrayStatus(
    _In_ APPLE_KBL_LA_RESULT Result
    )
{
    switch (Result) {
    case APPLE_KBL_LA_OK:
    case APPLE_KBL_LA_IGNORED:
        /* HUT 26.11: a device ignores a semantically bad update; the
         * transfer itself succeeded. */
        return STATUS_SUCCESS;
    case APPLE_KBL_LA_BUFFER_TOO_SMALL:
        return STATUS_BUFFER_TOO_SMALL;
    case APPLE_KBL_LA_UNSUPPORTED_REPORT:
        return STATUS_NOT_SUPPORTED;
    default:
        return STATUS_INVALID_PARAMETER;
    }
}

VOID
AppleKblEvtVhfGetFeature(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context =
        (PAPPLE_KBL_DEVICE_CONTEXT)VhfClientContext;
    APPLE_KBL_LA_RESULT result;
    size_t length = 0u;
    KIRQL irql;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket == NULL || HidTransferPacket->reportBuffer == NULL) {
        (VOID)VhfAsyncOperationComplete(VhfOperationHandle,
                                        STATUS_INVALID_PARAMETER);
        return;
    }
    KeAcquireSpinLock(&context->StateLock, &irql);
    result = apple_kbl_la_get_feature(
        &context->LampArray, HidTransferPacket->reportId,
        HidTransferPacket->reportBuffer, HidTransferPacket->reportBufferLen,
        &length);
    KeReleaseSpinLock(&context->StateLock, irql);
    if (result == APPLE_KBL_LA_OK)
        HidTransferPacket->reportBufferLen = (ULONG)length;
    (VOID)VhfAsyncOperationComplete(VhfOperationHandle,
                                    AppleKblLampArrayStatus(result));
}

VOID
AppleKblEvtVhfSetFeature(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context =
        (PAPPLE_KBL_DEVICE_CONTEXT)VhfClientContext;
    APPLE_KBL_LA_RESULT result;
    BOOLEAN reportIdMatches;
    bool changed = false;
    KIRQL irql;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket == NULL || HidTransferPacket->reportBuffer == NULL ||
        HidTransferPacket->reportBufferLen == 0u) {
        (VOID)VhfAsyncOperationComplete(VhfOperationHandle,
                                        STATUS_INVALID_PARAMETER);
        return;
    }
    reportIdMatches =
        HidTransferPacket->reportBuffer[0] == HidTransferPacket->reportId;
    if (!reportIdMatches) {
        (VOID)VhfAsyncOperationComplete(VhfOperationHandle,
                                        STATUS_INVALID_PARAMETER);
        return;
    }
    KeAcquireSpinLock(&context->StateLock, &irql);
    result = apple_kbl_la_set_feature(
        &context->LampArray, HidTransferPacket->reportBuffer,
        HidTransferPacket->reportBufferLen, &changed);
    if (changed)
        (VOID)AppleKblRefreshLocked(context);
    KeReleaseSpinLock(&context->StateLock, irql);
    (VOID)VhfAsyncOperationComplete(VhfOperationHandle,
                                    AppleKblLampArrayStatus(result));
}

/*
 * Publish the LampArray through VHF (vhf.sys is the INF's lower filter).
 * Best effort: without it the backlight still runs at the driver level and
 * stays controllable through the IOCTL interface.
 */
static
VOID
AppleKblCreateLampArray(
    _In_ WDFDEVICE Device,
    _In_ PAPPLE_KBL_DEVICE_CONTEXT Context
    )
{
    VHF_CONFIG config;
    NTSTATUS status;

    VHF_CONFIG_INIT(&config, WdfDeviceWdmGetDeviceObject(Device),
                    apple_kbl_la_report_descriptor_length,
                    (PUCHAR)apple_kbl_la_report_descriptor);
    config.VhfClientContext = Context;
    config.EvtVhfAsyncOperationGetFeature = AppleKblEvtVhfGetFeature;
    config.EvtVhfAsyncOperationSetFeature = AppleKblEvtVhfSetFeature;
    status = VhfCreate(&config, &Context->Vhf);
    if (NT_SUCCESS(status)) {
        status = VhfStart(Context->Vhf);
        if (!NT_SUCCESS(status)) {
            VhfDelete(Context->Vhf, TRUE);
            Context->Vhf = NULL;
        }
    } else {
        Context->Vhf = NULL;
    }
    KBL_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
            "LampArray VHF start status=%08lx\n", status);
}

VOID
AppleKblEvtDeviceCleanup(
    WDFOBJECT Object
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context = AppleKblGetDeviceContext(Object);

    if (context->IdleTimer != NULL)
        (VOID)WdfTimerStop(context->IdleTimer, TRUE);

    /* Synchronous delete at PASSIVE from device cleanup, as documented for
     * VHF source drivers; the VHF child is already removed by PnP here. */
    if (context->Vhf != NULL) {
        VhfDelete(context->Vhf, TRUE);
        context->Vhf = NULL;
    }
}

static
ULONG
AppleKblReadIdleOffSeconds(
    VOID
    )
{
    DECLARE_CONST_UNICODE_STRING(name, APPLE_KBL_IDLE_PARAMETER_NAME);
    ULONG value = APPLE_KBL_DEFAULT_IDLE_OFF_SECONDS;
    ULONG stored = 0u;
    WDFKEY key = NULL;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &name, &stored)) &&
            stored <= APPLE_KBL_MAX_IDLE_OFF_SECONDS)
            value = stored;
        WdfRegistryClose(key);
    }
    return value;
}

static
ULONG
AppleKblReadDefaultBrightness(
    VOID
    )
{
    DECLARE_CONST_UNICODE_STRING(name, APPLE_KBL_PARAMETER_NAME);
    ULONG value = APPLE_KBL_DEFAULT_BRIGHTNESS;
    ULONG stored = 0u;
    WDFKEY key = NULL;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &name, &stored)) &&
            stored <= APPLE_KBL_MAX_BRIGHTNESS)
            value = stored;
        WdfRegistryClose(key);
    }
    return value;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleKblEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath,
                           WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleKblEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_IO_QUEUE_CONFIG queueConfig;
    PAPPLE_KBL_DEVICE_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleKblEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleKblEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleKblEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleKblEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                            APPLE_KBL_DEVICE_CONTEXT);
    attributes.EvtCleanupCallback = AppleKblEvtDeviceCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleKblGetDeviceContext(device);
    KeInitializeSpinLock(&context->StateLock);
    context->AutonomousBrightness = AppleKblReadDefaultBrightness();
    context->Brightness = context->AutonomousBrightness;
    apple_kbl_la_init(&context->LampArray);
    context->IdleOffSeconds = AppleKblReadIdleOffSeconds();
    {
        WDF_TIMER_CONFIG timerConfig;
        WDF_OBJECT_ATTRIBUTES timerAttributes;

        WDF_TIMER_CONFIG_INIT(&timerConfig, AppleKblEvtIdleTimer);
        WDF_OBJECT_ATTRIBUTES_INIT(&timerAttributes);
        timerAttributes.ParentObject = device;
        status = WdfTimerCreate(&timerConfig, &timerAttributes,
                                &context->IdleTimer);
        if (!NT_SUCCESS(status))
            return status;
    }

    status = WdfDeviceCreateDeviceInterface(
        device, &GUID_DEVINTERFACE_APPLE_KBD_BACKLIGHT, NULL);
    if (!NT_SUCCESS(status))
        return status;

    /* Power-managed default queue: IOCTLs are only delivered in D0, after
     * D0 entry has powered and programmed the PWM. */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig,
                                           WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = AppleKblEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES,
                              WDF_NO_HANDLE);
    if (!NT_SUCCESS(status))
        return status;

    /* VHF documents EvtDriverDeviceAdd, after WdfDeviceCreate, as the
     * place for VhfCreate/VhfStart.  Feature requests that arrive before
     * D0 only update cached state; D0 entry programs the result. */
    AppleKblCreateLampArray(device, context);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleKblEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context = AppleKblGetDeviceContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG memoryIndex = 0u;
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    for (index = 0u; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);
        PAPPLE_KBL_MMIO target;

        if (descriptor == NULL)
            continue;
        if (descriptor->Type == CmResourceTypeInterrupt ||
            descriptor->Type == CmResourceTypeConnection) {
            /* This device's contract has no interrupt and no connection
             * resources; an unexpected one means the tables and the driver
             * disagree, so refuse to start. */
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Exit;
        }
        if (descriptor->Type != CmResourceTypeMemory)
            continue;
        if (memoryIndex == 0u)
            target = &context->Pwm;
        else if (memoryIndex == 1u)
            target = &context->Pmgr;
        else if (memoryIndex == 2u)
            target = &context->PmgrParent;
        else {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Exit;
        }
        status = AppleKblMapResource(target, descriptor);
        if (!NT_SUCCESS(status))
            goto Exit;
        memoryIndex++;
    }

    if (memoryIndex < APPLE_KBL_MIN_MEMORY_RESOURCE_COUNT ||
        memoryIndex > APPLE_KBL_MAX_MEMORY_RESOURCE_COUNT ||
        !apple_kbl_resource_layout(
            context->Pwm.PhysicalBase, context->Pwm.Length,
            context->Pmgr.PhysicalBase, context->Pmgr.Length,
            context->PmgrParent.PhysicalBase, context->PmgrParent.Length,
            &context->Platform)) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }
    if (context->DisplayPowerCallback == NULL) {
        NTSTATUS cbStatus = PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(Device),
            &kConsoleDisplayStateGuid,
            AppleKblDisplayPowerCallback,
            context,
            &context->DisplayPowerCallback);
        if (!NT_SUCCESS(cbStatus)) {
            context->DisplayPowerCallback = NULL;
            KBL_LOG(DPFLTR_WARNING_LEVEL,
                    "PoRegisterPowerSettingCallback(DISPLAY_STATE) failed: %08lx\n",
                    cbStatus);
        }
    }
    return STATUS_SUCCESS;

Exit:
    AppleKblUnmapResource(&context->PmgrParent);
    AppleKblUnmapResource(&context->Pmgr);
    AppleKblUnmapResource(&context->Pwm);
    return status;
}

NTSTATUS
AppleKblEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context = AppleKblGetDeviceContext(Device);
    KIRQL irql;

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    if (context->DisplayPowerCallback != NULL) {
        (VOID)PoUnregisterPowerSettingCallback(context->DisplayPowerCallback);
        context->DisplayPowerCallback = NULL;
    }
    /* VHF callbacks can still run; fence them off the mappings first. */
    KeAcquireSpinLock(&context->StateLock, &irql);
    context->PoweredOn = FALSE;
    KeReleaseSpinLock(&context->StateLock, irql);
    context->InitialLeafPsValid = FALSE;
    AppleKblUnmapResource(&context->PmgrParent);
    AppleKblUnmapResource(&context->Pmgr);
    AppleKblUnmapResource(&context->Pwm);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleKblEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context = AppleKblGetDeviceContext(Device);
    PAPPLE_KBL_MMIO parentResource;
    ULONG initialLeaf;
    NTSTATUS status;
    KIRQL irql;

    UNREFERENCED_PARAMETER(PreviousState);

    if (context->Pwm.Base == NULL || context->Pmgr.Base == NULL ||
        (context->Platform.ParentIsSeparateResource &&
         context->PmgrParent.Base == NULL))
        return STATUS_DEVICE_NOT_READY;

    /* Raise a software-controlled parent first when the platform describes
     * one.  Fabric parents marked always-on by firmware are not touched. */
    if (context->Platform.HasParent) {
        parentResource = context->Platform.ParentIsSeparateResource ?
            &context->PmgrParent : &context->Pmgr;
        status = AppleKblPowerDomainToMode(
            parentResource, context->Platform.ParentPsOffset,
            APPLE_PMGR_PS_ACTIVE, NULL);
        if (!NT_SUCCESS(status))
            return status;
    }
    status = AppleKblPowerDomainToMode(
        &context->Pmgr, context->Platform.LeafPsOffset, APPLE_PMGR_PS_ACTIVE,
        &initialLeaf);
    if (!NT_SUCCESS(status))
        return status;

    context->InitialLeafPs = initialLeaf;
    context->InitialLeafPsValid = TRUE;

    /* Best effort: a brightness failure must not fail D0 entry, the device
     * is otherwise healthy and controllable through the IOCTL path. */
    KeAcquireSpinLock(&context->StateLock, &irql);
    context->PoweredOn = TRUE;
    (VOID)AppleKblRefreshLocked(context);
    KeReleaseSpinLock(&context->StateLock, irql);
    if (!context->DisplayOff)
        AppleKblRestartIdleTimer(context);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleKblEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context = AppleKblGetDeviceContext(Device);
    BOOLEAN wasPoweredOn;
    KIRQL irql;

    UNREFERENCED_PARAMETER(TargetState);

    if (context->IdleTimer != NULL)
        (VOID)WdfTimerStop(context->IdleTimer, TRUE);

    KeAcquireSpinLock(&context->StateLock, &irql);
    wasPoweredOn = context->PoweredOn;
    if (wasPoweredOn) {
        AppleKblWritePwm(context, APPLE_KBL_FPWM_CTRL,
                         APPLE_KBL_FPWM_CTRL_STOP);
        context->PoweredOn = FALSE;
    }
    KeReleaseSpinLock(&context->StateLock, irql);

    if (wasPoweredOn) {
        /* Put ps_fpwm0 back the way firmware left it (usually power-gated)
         * so sleep does not leak the domain.  Best effort; ps_sio is shared
         * with the UART and is never lowered. */
        if (context->InitialLeafPsValid &&
            apple_pmgr_ps_target(context->InitialLeafPs) !=
                APPLE_PMGR_PS_ACTIVE) {
            (VOID)AppleKblPowerDomainToMode(
                &context->Pmgr, context->Platform.LeafPsOffset,
                apple_pmgr_ps_target(context->InitialLeafPs), NULL);
        }
    }
    return STATUS_SUCCESS;
}

VOID
AppleKblEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_KBL_DEVICE_CONTEXT context = AppleKblGetDeviceContext(device);
    PAPPLE_KBL_BRIGHTNESS payload;
    size_t bytes = 0u;
    NTSTATUS status;
    KIRQL irql;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_APPLE_KBL_GET_BRIGHTNESS:
        status = WdfRequestRetrieveOutputBuffer(
            Request, sizeof(*payload), (PVOID *)&payload, NULL);
        if (!NT_SUCCESS(status))
            break;
        KeAcquireSpinLock(&context->StateLock, &irql);
        payload->Brightness = context->AutonomousBrightness;
        KeReleaseSpinLock(&context->StateLock, irql);
        payload->MaxBrightness = APPLE_KBL_MAX_BRIGHTNESS;
        bytes = sizeof(*payload);
        status = STATUS_SUCCESS;
        break;

    case IOCTL_APPLE_KBL_SET_BRIGHTNESS:
        status = WdfRequestRetrieveInputBuffer(
            Request, sizeof(*payload), (PVOID *)&payload, NULL);
        if (!NT_SUCCESS(status))
            break;
        if (payload->Brightness > APPLE_KBL_MAX_BRIGHTNESS) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        KeAcquireSpinLock(&context->StateLock, &irql);
        context->AutonomousBrightness = payload->Brightness;
        /* Explicit manual control (F5/F6 or AuroraControl) reclaims autonomous
         * ownership so Dynamic Lighting cannot silently swallow manual steps. */
        context->LampArray.Autonomous = true;
        /* F5/F6 is input too: show the new level now. */
        context->Idle = FALSE;
        status = AppleKblRefreshLocked(context);
        KeReleaseSpinLock(&context->StateLock, irql);
        AppleKblRestartIdleTimer(context);
        break;

    case IOCTL_APPLE_KBL_ACTIVITY:
        AppleKblUserActive(context);
        status = STATUS_SUCCESS;
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytes);
}
