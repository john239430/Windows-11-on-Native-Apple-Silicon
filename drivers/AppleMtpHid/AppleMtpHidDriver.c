/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * KMDF/VHF client for a prebooted Apple MTP helper connected through one
 * DockChannel FIFO. ACPI owns discovery and resource translation; this file
 * contains no J414s physical addresses and does not boot ASC/MTP firmware.
 */

#include "AppleMtpHidDriver.h"
#include "../AppleKbdBacklight/AppleKbdBacklightIoctl.h"

#include <gpio.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include "../AppleSmcGpio/AppleSmcGpioIoctl.h"

/* Byte-identical to GUID_DEVINTERFACE_APPLE_KBD_BACKLIGHT in
 * AppleKbdBacklightIoctl.h; kept local so no uuid.lib / INITGUID is required. */
static const GUID kAppleMtpKblInterfaceGuid = {
    0x60950781U, 0x5aa4U, 0x40c0U,
    { 0xa3U, 0xfeU, 0xe0U, 0x2dU, 0xeeU, 0xe1U, 0x0dU, 0x6eU }
};

/* Byte-identical to GUID_DEVINTERFACE_APPLE_SMC in ../AppleSmc/AppleSmcIoctl.h
 * (published by AppleSmcGpio, the SMC owner). */
static const GUID kAppleMtpSmcInterfaceGuid = {
    0x7f3ea6f2U, 0x96a4U, 0x4c0fU,
    { 0xb6U, 0xa8U, 0x2aU, 0x8aU, 0x55U, 0xe0U, 0xbeU, 0x26U }
};

/* Byte-identical to GUID_DEVINTERFACE_APPLE_MTP_HID in AppleMtpHidIoctl.h. */
static const GUID kAppleMtpControlInterfaceGuid = {
    0x9c51a7e4U, 0x3b8dU, 0x4f22U,
    { 0x91U, 0xa6U, 0x5eU, 0x2cU, 0x84U, 0xd0U, 0xb7U, 0x13U }
};

#define APPLE_MTP_KBL_STEP_SIZE         16U
#define APPLE_MTP_KBL_REPEAT_DELAY_100NS (400ULL * 10000ULL)
#define APPLE_MTP_KBL_ACTIVITY_PERIOD_100NS (1000ULL * 10000ULL)

#ifndef APPLE_MTP_HID_ENABLE_DIAGNOSTICS
#define APPLE_MTP_HID_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_MTP_HID_ENABLE_DIAGNOSTICS
#define MTP_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                              \
               "AppleMtpHid: " _format, __VA_ARGS__))
#else
#define MTP_LOG(_level, _format, ...) do { } while (0)
#endif

typedef enum _APPLE_MTP_VHF_OPERATION_KIND {
    AppleMtpVhfGetFeature = 1,
    AppleMtpVhfSetFeature,
    AppleMtpVhfWriteReport
} APPLE_MTP_VHF_OPERATION_KIND;

static ULONG
AppleMtpReadParameterUlong(
    WDFKEY Key,
    PCWSTR Name,
    ULONG DefaultValue
    )
{
    UNICODE_STRING valueName;
    ULONG value;

    RtlInitUnicodeString(&valueName, Name);
    if (!NT_SUCCESS(WdfRegistryQueryULong(Key, &valueName, &value)))
        return DefaultValue;
    return value;
}

static void
AppleMtpLoadSettings(
    WDFDRIVER Driver,
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    WDFKEY key = NULL;
    ULONG maxTimeMs;
    ULONG maxDistance;
    ULONG operationTimeoutMs;
    UNICODE_STRING defaultFirmwarePath;
    UNICODE_STRING configuredFirmwarePath;
    UNICODE_STRING firmwareValueName;
    WDFSTRING firmwareString = NULL;
    WDF_OBJECT_ATTRIBUTES stringAttributes;

    /* Windows Setup's WinPE turns no Precision Touchpad input into a pointer
     * (seen on J613).  MiniNT is the key that marks a running WinPE. */
    Context->TrackpadMouseMode = NT_SUCCESS(RtlCheckRegistryKey(
        RTL_REGISTRY_CONTROL, (PWSTR)L"MiniNT"));
    Context->TapToClickFallback = TRUE;
    Context->ButtonDisabled = FALSE;
    Context->TapMaxTime100us =
        (USHORT)(APPLE_MTP_HID_TAP_MAX_TIME_MS_DEFAULT * 10U);
    Context->TapMaxDistanceRaw =
        (USHORT)APPLE_MTP_HID_TAP_MAX_DISTANCE_DEFAULT;
    Context->PalmRejectionEnabled =
        APPLE_MTP_HID_PALM_REJECTION_ENABLED_DEFAULT != 0U;
    Context->PalmClassToolMajor =
        (USHORT)APPLE_TRACKPAD_PALM_CLASS_TOOL_MAJOR_DEFAULT;
    Context->PalmLargeToolMajor =
        (USHORT)APPLE_TRACKPAD_PALM_LARGE_TOOL_MAJOR_DEFAULT;
    Context->PalmTouchMajor =
        (USHORT)APPLE_TRACKPAD_PALM_TOUCH_MAJOR_DEFAULT;
    Context->PalmTypingDelayMs =
        (USHORT)APPLE_TRACKPAD_PALM_TYPING_DELAY_MS_DEFAULT;
    Context->PalmEdgeZonePercent =
        (UCHAR)APPLE_TRACKPAD_PALM_EDGE_ZONE_PERCENT_DEFAULT;
    Context->HapticFeedbackEnabled = TRUE;
    Context->HapticIntensity = (UCHAR)APPLE_HAPTIC_INTENSITY_DEFAULT;
    Context->ClickLevel = (UCHAR)APPLE_HAPTIC_CLICK_MEDIUM;
    Context->SilentClick = FALSE;
    Context->ForceClickEnabled = TRUE;
    AppleTrackpadHapticsReset(&Context->Haptics);
    Context->OperationTimeoutMs =
        APPLE_MTP_HID_OPERATION_TIMEOUT_MS_DEFAULT;
    Context->FnMode = APPLE_KBD_FN_MODE_MEDIA_FIRST;
    RtlInitUnicodeString(
        &defaultFirmwarePath, APPLE_MTP_HID_FIRMWARE_PATH_DEFAULT);
    NT_ASSERT(defaultFirmwarePath.Length < sizeof(Context->FirmwarePath));
    RtlCopyMemory(Context->FirmwarePath, defaultFirmwarePath.Buffer,
                  defaultFirmwarePath.Length);
    Context->FirmwarePath[
        defaultFirmwarePath.Length / sizeof(Context->FirmwarePath[0])] = L'\0';
    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;

    Context->TapToClickFallback = AppleMtpReadParameterUlong(
        key, L"TapToClickFallback", 1U) != 0U;
    Context->ButtonDisabled = AppleMtpReadParameterUlong(
        key, L"ButtonDisabled", 0U) != 0U;
    maxTimeMs = AppleMtpReadParameterUlong(
        key, L"TapMaxTimeMs", APPLE_MTP_HID_TAP_MAX_TIME_MS_DEFAULT);
    maxDistance = AppleMtpReadParameterUlong(
        key, L"TapMaxDistanceRaw", APPLE_MTP_HID_TAP_MAX_DISTANCE_DEFAULT);
    operationTimeoutMs = AppleMtpReadParameterUlong(
        key, L"OperationTimeoutMs",
        APPLE_MTP_HID_OPERATION_TIMEOUT_MS_DEFAULT);
    if (maxTimeMs >= 50U && maxTimeMs <= 1000U)
        Context->TapMaxTime100us = (USHORT)(maxTimeMs * 10U);
    if (maxDistance >= 1U && maxDistance <= 4096U)
        Context->TapMaxDistanceRaw = (USHORT)maxDistance;
    if (operationTimeoutMs >= APPLE_MTP_HID_OPERATION_TIMEOUT_MS_MIN &&
        operationTimeoutMs <= APPLE_MTP_HID_OPERATION_TIMEOUT_MS_MAX)
        Context->OperationTimeoutMs = operationTimeoutMs;
    {
        ULONG fnMode = AppleMtpReadParameterUlong(
            key, L"FnMode", APPLE_KBD_FN_MODE_MEDIA_FIRST);
        if (fnMode <= APPLE_KBD_FN_MODE_FKEYS_FIRST)
            Context->FnMode = fnMode;
    }
    {
        ULONG palmClassToolMajor;
        ULONG palmLargeToolMajor;
        ULONG palmTouchMajor;
        ULONG palmTypingDelayMs;
        ULONG palmEdgeZonePercent;

        Context->PalmRejectionEnabled = AppleMtpReadParameterUlong(
            key, L"PalmRejectionEnabled",
            APPLE_MTP_HID_PALM_REJECTION_ENABLED_DEFAULT) != 0U;
        palmClassToolMajor = AppleMtpReadParameterUlong(
            key, L"PalmClassToolMajor",
            APPLE_TRACKPAD_PALM_CLASS_TOOL_MAJOR_DEFAULT);
        palmLargeToolMajor = AppleMtpReadParameterUlong(
            key, L"PalmLargeToolMajor",
            APPLE_TRACKPAD_PALM_LARGE_TOOL_MAJOR_DEFAULT);
        palmTouchMajor = AppleMtpReadParameterUlong(
            key, L"PalmTouchMajor",
            APPLE_TRACKPAD_PALM_TOUCH_MAJOR_DEFAULT);
        palmTypingDelayMs = AppleMtpReadParameterUlong(
            key, L"PalmTypingDelayMs",
            APPLE_TRACKPAD_PALM_TYPING_DELAY_MS_DEFAULT);
        palmEdgeZonePercent = AppleMtpReadParameterUlong(
            key, L"PalmEdgeZonePercent",
            APPLE_TRACKPAD_PALM_EDGE_ZONE_PERCENT_DEFAULT);
        if (palmClassToolMajor <= APPLE_MTP_HID_PALM_AREA_MAX)
            Context->PalmClassToolMajor = (USHORT)palmClassToolMajor;
        if (palmLargeToolMajor <= APPLE_MTP_HID_PALM_AREA_MAX)
            Context->PalmLargeToolMajor = (USHORT)palmLargeToolMajor;
        if (palmTouchMajor <= APPLE_MTP_HID_PALM_AREA_MAX)
            Context->PalmTouchMajor = (USHORT)palmTouchMajor;
        if (palmTypingDelayMs <= APPLE_MTP_HID_PALM_TYPING_DELAY_MS_MAX)
            Context->PalmTypingDelayMs = (USHORT)palmTypingDelayMs;
        if (palmEdgeZonePercent <= APPLE_MTP_HID_PALM_EDGE_ZONE_PERCENT_MAX)
            Context->PalmEdgeZonePercent = (UCHAR)palmEdgeZonePercent;
    }
    {
        ULONG hapticIntensity;
        ULONG clickLevel;

        Context->HapticFeedbackEnabled = AppleMtpReadParameterUlong(
            key, L"HapticFeedbackEnabled", 1U) != 0U;
        hapticIntensity = AppleMtpReadParameterUlong(
            key, L"HapticIntensity", APPLE_HAPTIC_INTENSITY_DEFAULT);
        clickLevel = AppleMtpReadParameterUlong(
            key, L"ClickLevel", APPLE_HAPTIC_CLICK_MEDIUM);
        Context->SilentClick = AppleMtpReadParameterUlong(
            key, L"SilentClick", 0U) != 0U;
        Context->ForceClickEnabled = AppleMtpReadParameterUlong(
            key, L"ForceClickEnabled", 1U) != 0U;
        if (hapticIntensity <= APPLE_HAPTIC_INTENSITY_MAX)
            Context->HapticIntensity = (UCHAR)hapticIntensity;
        if (clickLevel >= APPLE_HAPTIC_CLICK_LIGHT &&
            clickLevel <= APPLE_HAPTIC_CLICK_FIRM)
            Context->ClickLevel = (UCHAR)clickLevel;
        AppleTrackpadHapticsConfigure(
            &Context->Haptics, Context->HapticFeedbackEnabled,
            Context->HapticIntensity, Context->ClickLevel,
            Context->SilentClick, Context->ForceClickEnabled);
    }

    /* Firmware is supplied by the installer/user and is board-specific.  A
     * fixed-size driver-owned copy keeps the path valid after the registry
     * objects are closed and refuses truncation or relative paths. */
    WDF_OBJECT_ATTRIBUTES_INIT(&stringAttributes);
    stringAttributes.ParentObject = Driver;
    if (NT_SUCCESS(WdfStringCreate(
            NULL, &stringAttributes, &firmwareString))) {
        RtlInitUnicodeString(&firmwareValueName, L"FirmwarePath");
        if (NT_SUCCESS(WdfRegistryQueryString(
                key, &firmwareValueName, firmwareString))) {
            WdfStringGetUnicodeString(
                firmwareString, &configuredFirmwarePath);
            if (configuredFirmwarePath.Buffer != NULL &&
                configuredFirmwarePath.Length >= sizeof(WCHAR) &&
                configuredFirmwarePath.Buffer[0] == L'\\' &&
                configuredFirmwarePath.Length <
                    sizeof(Context->FirmwarePath)) {
                RtlCopyMemory(Context->FirmwarePath,
                              configuredFirmwarePath.Buffer,
                              configuredFirmwarePath.Length);
                Context->FirmwarePath[
                    configuredFirmwarePath.Length / sizeof(WCHAR)] = L'\0';
            }
        }
        WdfObjectDelete(firmwareString);
    }
    WdfRegistryClose(key);
}

static ULONGLONG
AppleMtpQueryInterruptTimePrecise100ns(
    VOID
    )
{
    ULONG64 qpc = 0;

    return KeQueryInterruptTimePrecise(&qpc);
}

static ULONGLONG
AppleMtpOperationDeadline(
    const APPLE_MTP_DEVICE_CONTEXT *Context
    )
{
    return AppleMtpQueryInterruptTimePrecise100ns() +
        (ULONGLONG)Context->OperationTimeoutMs * 10000ULL;
}

static BOOLEAN
AppleMtpDeadlineExpired(
    ULONGLONG Now,
    ULONGLONG Deadline
    )
{
    return Deadline != 0U && (LONGLONG)(Now - Deadline) >= 0;
}

static WCHAR
AppleMtpVhfInstanceIdHexDigit(
    UCHAR Value
    )
{
    Value &= 0x0fU;
    return Value < 10U ?
        (WCHAR)(L'0' + Value) : (WCHAR)(L'A' + Value - 10U);
}

static void
AppleMtpInitializeVhfInstanceId(
    PAPPLE_MTP_ENDPOINT Endpoint
    )
{
    /*
     * VHF defaults every child of one source device to the same PnP
     * instance identity.  Include both firmware interface and endpoint kind
     * so concurrent keyboard, multitouch, and actuator children cannot
     * collide during PnP insertion.  The buffer lives as long as Endpoint;
     * VhfCreate is allowed to retain the pointer after returning.
     */
    Endpoint->VhfInstanceId[0] = L'M';
    Endpoint->VhfInstanceId[1] = L'T';
    Endpoint->VhfInstanceId[2] = L'P';
    Endpoint->VhfInstanceId[3] = L'-';
    Endpoint->VhfInstanceId[4] =
        AppleMtpVhfInstanceIdHexDigit((UCHAR)(Endpoint->Interface >> 4));
    Endpoint->VhfInstanceId[5] =
        AppleMtpVhfInstanceIdHexDigit(Endpoint->Interface);
    Endpoint->VhfInstanceId[6] = L'-';
    Endpoint->VhfInstanceId[7] =
        AppleMtpVhfInstanceIdHexDigit((UCHAR)Endpoint->Kind);
    Endpoint->VhfInstanceId[8] = L'\0';
}

static ULONG
AppleMtpReadRegister(
    const APPLE_MTP_MMIO *Mmio,
    ULONG Offset
    )
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Mmio->Base + Offset));
}

static void
AppleMtpWriteRegister(
    const APPLE_MTP_MMIO *Mmio,
    ULONG Offset,
    ULONG Value
    )
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Mmio->Base + Offset), Value);
}

static NTSTATUS
AppleMtpMapResource(
    APPLE_MTP_MMIO *Mmio,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR RawDescriptor
    )
{
    Mmio->Length = Descriptor->u.Memory.Length;
    Mmio->DeviceAddress = RawDescriptor != NULL ?
        RawDescriptor->u.Memory.Start : Descriptor->u.Memory.Start;
    Mmio->Base = (PUCHAR)MmMapIoSpaceEx(
        Descriptor->u.Memory.Start, Mmio->Length,
        PAGE_READWRITE | PAGE_NOCACHE);
    return Mmio->Base != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static void
AppleMtpUnmapResource(
    APPLE_MTP_MMIO *Mmio
    )
{
    if (Mmio->Base != NULL)
        MmUnmapIoSpace(Mmio->Base, Mmio->Length);
    Mmio->Base = NULL;
    Mmio->Length = 0;
    Mmio->DeviceAddress.QuadPart = 0;
}

static NTSTATUS
AppleMtpStatusToNtStatus(
    APPLE_MTP_STATUS Status
    )
{
    switch (Status) {
    case AppleMtpSuccess:
        return STATUS_SUCCESS;
    case AppleMtpBufferTooSmall:
        return STATUS_BUFFER_TOO_SMALL;
    case AppleMtpUnsupportedMessage:
        return STATUS_NOT_SUPPORTED;
    case AppleMtpInvalidInterface:
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    default:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
}

static PAPPLE_MTP_ENDPOINT
AppleMtpFindEndpointByInterface(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    UCHAR Interface
    )
{
    ULONG index;

    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (Context->Endpoints[index].Present &&
            Context->Endpoints[index].Interface == Interface)
            return &Context->Endpoints[index];
    }
    return NULL;
}

static PAPPLE_MTP_ENDPOINT
AppleMtpFindEndpointByKind(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    APPLE_MTP_HID_ENDPOINT_KIND Kind
    )
{
    ULONG index;

    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (Context->Endpoints[index].Present &&
            Context->Endpoints[index].Kind == Kind)
            return &Context->Endpoints[index];
    }
    return NULL;
}

static PAPPLE_MTP_GPIO_INTERFACE
AppleMtpFindOrCreateGpioInterface(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_MTP_INIT_EVENT_VIEW *Init
    )
{
    PAPPLE_MTP_GPIO_INTERFACE gpioInterface;

    if (Init == NULL || Init->Interface == APPLE_MTP_INTERFACE_COMM ||
        Init->Interface >= APPLE_MTP_MAX_INTERFACES ||
        Init->InterfaceKind == AppleMtpInterfaceUnknown)
        return NULL;
    gpioInterface = &Context->GpioInterfaces[Init->Interface];
    if (gpioInterface->Present) {
        return gpioInterface->InterfaceKind == Init->InterfaceKind ?
            gpioInterface : NULL;
    }
    gpioInterface->Present = TRUE;
    gpioInterface->Interface = Init->Interface;
    gpioInterface->InterfaceKind = Init->InterfaceKind;
    return gpioInterface;
}

static PAPPLE_MTP_ENDPOINT
AppleMtpFindOrCreateEndpoint(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_MTP_INIT_EVENT_VIEW *Init
    )
{
    APPLE_MTP_HID_ENDPOINT_KIND kind;
    ULONG index;

    if (Init->InterfaceKind == AppleMtpInterfaceKeyboard)
        kind = AppleMtpHidKeyboard;
    else if (Init->InterfaceKind == AppleMtpInterfaceMultiTouch)
        kind = AppleMtpHidMultiTouch;
    else if (Init->InterfaceKind == AppleMtpInterfaceStm)
        kind = AppleMtpHidControl;
    else if (Init->InterfaceKind == AppleMtpInterfaceActuator)
        kind = AppleMtpHidActuator;
    else
        return NULL;

    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &Context->Endpoints[index];

        if (endpoint->Present && endpoint->Interface == Init->Interface)
            return endpoint->Kind == kind ? endpoint : NULL;
    }
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &Context->Endpoints[index];

        if (endpoint->Present)
            continue;
        endpoint->Present = TRUE;
        endpoint->Kind = kind;
        endpoint->Interface = Init->Interface;
        AppleMtpInitializeVhfInstanceId(endpoint);
        if (kind == AppleMtpHidKeyboard) {
            AppleKeyboardFnReset(&endpoint->KeyboardFn,
                                 (uint8_t)Context->FnMode);
            RtlZeroMemory(endpoint->LastPressedKeys,
                          sizeof(endpoint->LastPressedKeys));
        }
        if (kind == AppleMtpHidMultiTouch) {
            AppleTrackpadPrecisionReset(&endpoint->Precision);
            AppleTrackpadMouseReset(&endpoint->Mouse);
            AppleTrackpadPrecisionConfigureTap(
                &endpoint->Precision, Context->TapToClickFallback,
                Context->TapMaxTime100us, Context->TapMaxDistanceRaw,
                Context->ButtonDisabled);
            AppleTrackpadPrecisionConfigurePalm(
                &endpoint->Precision, Context->PalmRejectionEnabled,
                Context->PalmClassToolMajor, Context->PalmLargeToolMajor,
                Context->PalmTouchMajor, Context->PalmTypingDelayMs,
                Context->PalmEdgeZonePercent);
            AppleTrackpadPrecisionConfigureHaptics(
                &endpoint->Precision, 1,
                Context->HapticFeedbackEnabled ? Context->HapticIntensity : 0U,
                Context->ClickLevel);
        }
        if (AppleMtpBootstrapInitialize(
                &endpoint->Bootstrap, Init->InterfaceKind,
                Init->Interface) != AppleMtpBootstrapSuccess) {
            RtlZeroMemory(endpoint, sizeof(*endpoint));
            endpoint->Device = Context;
            return NULL;
        }
        return endpoint;
    }
    return NULL;
}

static ULONG
AppleMtpScmMboxReadStatus(
    const APPLE_MTP_DEVICE_CONTEXT *Context
    )
{
    if (Context->ScmMailboxRegs == NULL)
        return 0U;
    return READ_REGISTER_ULONG((volatile ULONG *)(Context->ScmMailboxRegs + 0x20U));
}

static BOOLEAN
AppleMtpScmMboxPop(
    const APPLE_MTP_DEVICE_CONTEXT *Context,
    ULONGLONG *Msg0,
    ULONGLONG *Msg1
    )
{
    ULONGLONG lo = 0ULL;
    ULONGLONG hi = 0ULL;

    if (Context->ScmMailboxRegs == NULL)
        return FALSE;
    if ((AppleMtpScmMboxReadStatus(Context) & 0x0fU) == 0U)
        return FALSE;
#if defined(__aarch64__) || defined(_M_ARM64)
    __asm__ volatile("ldp %0, %1, [%2]"
                     : "=&r"(lo), "=&r"(hi)
                     : "r"(Context->ScmMailboxRegs + 0x00U)
                     : "memory");
#else
    lo = READ_REGISTER_ULONG64((volatile ULONG64 *)(Context->ScmMailboxRegs + 0x00U));
    hi = READ_REGISTER_ULONG64((volatile ULONG64 *)(Context->ScmMailboxRegs + 0x08U));
#endif
    if (Msg0 != NULL)
        *Msg0 = lo;
    if (Msg1 != NULL)
        *Msg1 = hi;
    return TRUE;
}

static BOOLEAN
AppleMtpScmMboxTxHasSpace(
    const APPLE_MTP_DEVICE_CONTEXT *Context
    )
{
    if (Context->ScmMailboxRegs == NULL)
        return FALSE;
    return (AppleMtpScmMboxReadStatus(Context) & 0x0f00U) != 0U;
}

static void
AppleMtpScmMboxWriteDoorbell(
    const APPLE_MTP_DEVICE_CONTEXT *Context,
    UCHAR DoorbellId
    )
{
    ULONGLONG lo;
    ULONGLONG hi;

    lo = AppleMtpScmEncodeMsg(DoorbellId, 0ULL);
    hi = (ULONGLONG)APPLE_MTP_SCM_EP;
#if defined(__aarch64__) || defined(_M_ARM64)
    __asm__ volatile("stp %0, %1, [%2]"
                     :
                     : "r"(lo), "r"(hi), "r"(Context->ScmMailboxRegs + 0x10U)
                     : "memory");
#else
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Context->ScmMailboxRegs + 0x10U), lo);
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Context->ScmMailboxRegs + 0x18U), hi);
#endif
}

/* TransportLock must be held. This routine never waits for FIFO space. */
static NTSTATUS
AppleMtpTransmitLocked(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const UCHAR *Packet,
    size_t PacketLength
    )
{
    size_t offset = 0;
    ULONG available;

    if (Context->TransportKind == AppleMtpTransportScmRtkit) {
        APPLE_MTP_SCM_STATUS scmStatus;

        if (PacketLength == 0U || PacketLength > APPLE_MTP_STREAM_MAX_PACKET_SIZE)
            return STATUS_INVALID_BUFFER_SIZE;
        /* Check TX mailbox FIFO non-blocking BEFORE advancing ScmTxRing so we
         * never busy-wait at DISPATCH_LEVEL inside TransportLock and never
         * advance Ring->Indices[0] if we must return STATUS_DEVICE_BUSY. */
        if (!AppleMtpScmMboxTxHasSpace(Context))
            return STATUS_DEVICE_BUSY;
        scmStatus = AppleMtpScmRingTx(
            &Context->ScmTxRing, Packet, (uint32_t)PacketLength);
        if (scmStatus == AppleMtpScmFull)
            return STATUS_DEVICE_BUSY;
        if (scmStatus != AppleMtpScmOk)
            return STATUS_IO_DEVICE_ERROR;
        KeMemoryBarrier();
        AppleMtpScmMboxWriteDoorbell(Context, APPLE_MTP_SCM_AP_DOORBELL);
        return STATUS_SUCCESS;
    }

    if (PacketLength == 0U || PacketLength > APPLE_MTP_HID_FIFO_SIZE)
        return STATUS_INVALID_BUFFER_SIZE;
    available = AppleMtpReadRegister(
        &Context->Data, APPLE_DOCKCHANNEL_DATA_TX_FREE);
    if ((size_t)available < PacketLength)
        return STATUS_DEVICE_BUSY;

    while (PacketLength - offset >= sizeof(ULONG)) {
        ULONG value = (ULONG)Packet[offset] |
                      ((ULONG)Packet[offset + 1U] << 8) |
                      ((ULONG)Packet[offset + 2U] << 16) |
                      ((ULONG)Packet[offset + 3U] << 24);
        AppleMtpWriteRegister(
            &Context->Data, APPLE_DOCKCHANNEL_DATA_TX32, value);
        offset += sizeof(ULONG);
    }
    while (offset < PacketLength) {
        AppleMtpWriteRegister(
            &Context->Data, APPLE_DOCKCHANNEL_DATA_TX8, Packet[offset]);
        offset++;
    }
    return STATUS_SUCCESS;
}

/* TransportLock must be held. Sends a fire-and-forget 0x53 output report to
 * the Apple MTP Taptic Engine actuator endpoint. */
static void
AppleMtpPlayHapticLocked(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const UCHAR *PlayReport,
    size_t PlayReportLength
    )
{
    PAPPLE_MTP_ENDPOINT actuator;
    size_t packetLength = 0;
    UCHAR sequence;

    if (PlayReport == NULL || PlayReportLength < 4U ||
        InterlockedCompareExchange(&Context->Active, 1, 1) == 0)
        return;
    actuator = AppleMtpFindEndpointByKind(Context, AppleMtpHidActuator);
    if (actuator == NULL || actuator->Vhf == NULL)
        return;

    sequence = Context->TxSequence[actuator->Interface]++;
    if (AppleMtpBuildSetReportPacket(
            sequence, actuator->Interface, AppleMtpOutputReport,
            PlayReport, PlayReportLength, Context->TxPacket,
            sizeof(Context->TxPacket), &packetLength) == AppleMtpSuccess) {
        (void)AppleMtpTransmitLocked(Context, Context->TxPacket, packetLength);
    }
}

/* TransportLock must be held. Returns the actuator to device-controlled mode
 * (report 0x21 = 0) before sleep / release. */
static void
AppleMtpSendActuatorSleepModeLocked(
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    static const UCHAR sleepReport[2] = { APPLE_TAPTIC_REPORT_MODE, 0U };
    PAPPLE_MTP_ENDPOINT actuator;
    size_t packetLength = 0;
    UCHAR sequence;

    if (!Context->Haptics.HostModeActive)
        return;
    actuator = AppleMtpFindEndpointByKind(Context, AppleMtpHidActuator);
    if (actuator == NULL || actuator->Vhf == NULL)
        return;

    sequence = Context->TxSequence[actuator->Interface]++;
    if (AppleMtpBuildSetReportPacket(
            sequence, actuator->Interface, AppleMtpFeatureReport,
            sleepReport, sizeof(sleepReport), Context->TxPacket,
            sizeof(Context->TxPacket), &packetLength) == AppleMtpSuccess) {
        (void)AppleMtpTransmitLocked(Context, Context->TxPacket, packetLength);
    }
}

static UCHAR
AppleMtpBootstrapReportId(
    APPLE_MTP_BOOTSTRAP_COMMAND Command
    )
{
    switch (Command) {
    case AppleMtpBootstrapCommandEnable:
        return APPLE_MTP_COMMAND_ENABLE_INTERFACE;
    case AppleMtpBootstrapCommandFirmware:
        return APPLE_MTP_COMMAND_SEND_FIRMWARE;
    case AppleMtpBootstrapCommandResetAssertWill:
    case AppleMtpBootstrapCommandResetAssertHas:
    case AppleMtpBootstrapCommandResetReleaseWill:
    case AppleMtpBootstrapCommandResetReleaseHas:
        return APPLE_MTP_COMMAND_RESET_INTERFACE;
    default:
        return 0U;
    }
}

static NTSTATUS
AppleMtpWriteGpio(
    WDFIOTARGET Target,
    UCHAR Value
    );

/*
 * Drive the multitouch reset line through the SMC owner's own interface
 * (AppleSmcGpio APPLE_SMCGPIO_DIAG_SET_MTP_RESET): 0 asserts, 1 releases.
 * The SMC driver decides which pin that is (the board's SMCG _DSD afe-reset pin);
 * nothing here names one.  Used when GpioClx refuses the AFE reset GpioIo
 * connection (J815: open STATUS_GPIO_INCOMPATIBLE_CONNECT_MODE or write
 * STATUS_ACCESS_DENIED, the controller's ConnectIoPins never called), because
 * the AFE must be held in reset through the firmware upload.  PASSIVE_LEVEL;
 * one open, one IOCTL, one close.
 */
static NTSTATUS
AppleMtpSmcSetMtpReset(
    UCHAR Level
    )
{
    PWSTR links = NULL;
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK iosb;
    HANDLE handle = NULL;
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    status = IoGetDeviceInterfaces(&kAppleMtpSmcInterfaceGuid, NULL, 0,
                                   &links);
    if (!NT_SUCCESS(status))
        return status;
    if (links == NULL || links[0] == UNICODE_NULL) {
        if (links != NULL)
            ExFreePool(links);
        return STATUS_DEVICE_DOES_NOT_EXIST;
    }
    RtlInitUnicodeString(&name, links);
    InitializeObjectAttributes(&attributes, &name,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    RtlZeroMemory(&iosb, sizeof(iosb));
    status = ZwCreateFile(&handle, FILE_READ_DATA | SYNCHRONIZE, &attributes,
                          &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    ExFreePool(links);
    if (!NT_SUCCESS(status))
        return status;

    RtlZeroMemory(&in, sizeof(in));
    RtlZeroMemory(&out, sizeof(out));
    in.Version = APPLE_SMCGPIO_DIAG_VERSION;
    in.Function = APPLE_SMCGPIO_DIAG_SET_MTP_RESET;
    in.Key[0] = Level != 0U ? 1U : 0U;
    RtlZeroMemory(&iosb, sizeof(iosb));
    status = ZwDeviceIoControlFile(handle, NULL, NULL, NULL, &iosb,
                                   IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION,
                                   &in, sizeof(in), &out, sizeof(out));
    if (status == STATUS_PENDING)
        status = STATUS_INVALID_DEVICE_STATE;
    (VOID)ZwClose(handle);
    return status;
}

static BOOLEAN
AppleMtpAnyBootstrapPendingLocked(
    const APPLE_MTP_DEVICE_CONTEXT *Context
    )
{
    ULONG index;

    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (Context->Endpoints[index].BootstrapPendingCommand !=
            AppleMtpBootstrapCommandNone)
            return TRUE;
    }
    return FALSE;
}

static BOOLEAN
AppleMtpAnyDeadlineArmedLocked(
    const APPLE_MTP_DEVICE_CONTEXT *Context
    )
{
    ULONG index;

    if (Context->ActuatorInitPending ||
        AppleMtpAnyBootstrapPendingLocked(Context))
        return TRUE;
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (Context->Endpoints[index].PendingHandle != NULL)
            return TRUE;
    }
    return FALSE;
}

/*
 * The watchdog rests while the display is off and nothing is outstanding.  A
 * request that is sent then, such as the bring-up after hibernation, still
 * needs its deadline enforced.
 */
static void
AppleMtpWatchdogArmLocked(
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    if (InterlockedCompareExchange(&Context->DisplayOff, 0, 0) != 0)
        (void)WdfTimerStart(
            Context->OperationTimer,
            WDF_REL_TIMEOUT_IN_MS(APPLE_MTP_HID_WATCHDOG_PERIOD_MS));
}

static NTSTATUS
AppleMtpSendBootstrapCommand(
    PAPPLE_MTP_ENDPOINT Endpoint,
    APPLE_MTP_BOOTSTRAP_COMMAND Command
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = Endpoint->Device;
    KIRQL oldIrql;
    APPLE_MTP_STATUS mtpStatus;
    APPLE_MTP_BOOTSTRAP_STATUS bootstrapStatus;
    NTSTATUS status;
    size_t length = 0;
    UCHAR sequence;
    int sent = 0;
    int shouldRequeue = 0;

    KeAcquireSpinLock(&context->TransportLock, &oldIrql);
    if (InterlockedCompareExchange(&context->Active, 1, 1) == 0) {
        KeReleaseSpinLock(&context->TransportLock, oldIrql);
        return STATUS_DEVICE_NOT_READY;
    }
    /*
     * The endpoint work item can run on two threads at once, and MTP's COMM
     * interface permits only one device-control transaction at a time.  Gate
     * entry under TransportLock BEFORE driving any AFE reset GPIO or sleeping
     * so a stale or concurrent pass cannot touch hardware side effects or
     * silently drop out without re-queueing.
     */
    if (!AppleMtpBootstrapSendGateTryBegin(
            &context->BootstrapSendGate, &Endpoint->Bootstrap, Command,
            AppleMtpAnyBootstrapPendingLocked(context) ? 1 : 0)) {
        KeReleaseSpinLock(&context->TransportLock, oldIrql);
        return STATUS_DEVICE_BUSY;
    }

    /*
     * On power-method-2 machines with an ACPI afe-reset GpioIo connection
     * (e.g. J815 macOS 27.x MTP firmware, SMC GPIO 28 / gP1c active-low),
     * match Linux dockchannel-hid: hold AFE reset asserted across firmware
     * upload and WillChange(OFF)->HasChanged(OFF), then release it and settle
     * 50 ms between WillChange(ON) and HasChanged(ON).
     */
    if (Endpoint->Kind == AppleMtpHidMultiTouch &&
        Endpoint->Bootstrap.PowerMethod ==
            APPLE_MTP_POWER_METHOD_TRANSACTIONAL) {
        BOOLEAN doGpio = FALSE;
        UCHAR gpioLevel = 1U;
        BOOLEAN doDelay = FALSE;

        /* The board declares an AFE reset line: drive it, through GpioClx
         * when that connection works and through the SMC owner otherwise. */
        BOOLEAN haveAfe = context->GpioConnections[
            APPLE_MTP_GPIO_CONNECTION_AFE_RESET].Present;

        if (Command == AppleMtpBootstrapCommandFirmware && haveAfe) {
            doGpio = TRUE;
            gpioLevel = 0U;
            doDelay = TRUE;
        } else if (Command == AppleMtpBootstrapCommandResetAssertHas &&
                   haveAfe) {
            doGpio = TRUE;
            gpioLevel = 0U;
            doDelay = TRUE;
        } else if (Command == AppleMtpBootstrapCommandResetReleaseHas) {
            if (haveAfe) {
                doGpio = TRUE;
                gpioLevel = 1U;
            }
            doDelay = TRUE;
        }
        if (doGpio || doDelay) {
            WDFIOTARGET afeTarget = context->Pm2AfeResetTarget;
            NTSTATUS gpioWriteStatus = STATUS_SUCCESS;

            KeReleaseSpinLock(&context->TransportLock, oldIrql);
            if (doGpio) {
                gpioWriteStatus = afeTarget != NULL ?
                    AppleMtpWriteGpio(afeTarget, gpioLevel) :
                    STATUS_DEVICE_NOT_READY;
                if (!NT_SUCCESS(gpioWriteStatus)) {
                    NTSTATUS smcStatus = AppleMtpSmcSetMtpReset(gpioLevel);

                    context->MtDiagGpioSmcStatus = smcStatus;
                    if (NT_SUCCESS(smcStatus)) {
                        context->MtDiagGpioSmcWrites++;
                        gpioWriteStatus = smcStatus;
                    }
                }
                context->MtDiagGpioStatus = gpioWriteStatus;
                if (NT_SUCCESS(gpioWriteStatus))
                    context->MtDiagGpioWrites++;
                MTP_LOG(NT_SUCCESS(gpioWriteStatus) ?
                            DPFLTR_INFO_LEVEL : DPFLTR_WARNING_LEVEL,
                        "interface=%u pm2 afe-reset=%u cmd=%u status=%08lx\n",
                        Endpoint->Interface, gpioLevel, Command,
                        (ULONG)gpioWriteStatus);
            }
            if (doDelay) {
                LARGE_INTEGER delay;

                delay.QuadPart = -(LONGLONG)APPLE_MTP_POWER_SETTLE_MS * 10000LL;
                (void)KeDelayExecutionThread(KernelMode, FALSE, &delay);
            }
            KeAcquireSpinLock(&context->TransportLock, &oldIrql);
            if (InterlockedCompareExchange(&context->Active, 1, 1) == 0) {
                AppleMtpBootstrapSendGateFinish(
                    &context->BootstrapSendGate, 0, &shouldRequeue);
                KeReleaseSpinLock(&context->TransportLock, oldIrql);
                return STATUS_DEVICE_NOT_READY;
            }
        }
    }
    /* Re-verify after any unlocked window that the state has not moved on. */
    if (!AppleMtpBootstrapSendGateCanCommit(
            &Endpoint->Bootstrap, Command,
            AppleMtpAnyBootstrapPendingLocked(context) ? 1 : 0)) {
        AppleMtpBootstrapSendGateFinish(
            &context->BootstrapSendGate, 0, &shouldRequeue);
        KeReleaseSpinLock(&context->TransportLock, oldIrql);
        if (shouldRequeue &&
            InterlockedCompareExchange(&context->Active, 1, 1) != 0)
            WdfWorkItemEnqueue(context->EndpointWorkItem);
        return STATUS_DEVICE_BUSY;
    }

    sequence = context->TxSequence[APPLE_MTP_INTERFACE_COMM]++;
    switch (Command) {
    case AppleMtpBootstrapCommandEnable:
        mtpStatus = AppleMtpBuildEnableInterfacePacket(
            sequence, Endpoint->Interface, context->TxPacket,
            sizeof(context->TxPacket), &length);
        break;
    case AppleMtpBootstrapCommandFirmware:
        mtpStatus = AppleMtpBuildSendFirmwarePacket(
            sequence, Endpoint->Interface,
            (uint64_t)context->FirmwareStaging.DeviceAddress.QuadPart,
            Endpoint->FirmwareLength, context->TxPacket,
            sizeof(context->TxPacket), &length);
        break;
    case AppleMtpBootstrapCommandResetAssertWill:
    case AppleMtpBootstrapCommandResetAssertHas:
    case AppleMtpBootstrapCommandResetReleaseWill:
    case AppleMtpBootstrapCommandResetReleaseHas: {
        UCHAR state =
            (Command == AppleMtpBootstrapCommandResetAssertWill ||
             Command == AppleMtpBootstrapCommandResetAssertHas) ? 0U : 2U;
        UCHAR phase =
            (Command == AppleMtpBootstrapCommandResetAssertWill ||
             Command == AppleMtpBootstrapCommandResetReleaseWill) ?
                APPLE_MTP_POWER_PHASE_WILL_CHANGE :
                APPLE_MTP_POWER_PHASE_HAS_CHANGED;

        mtpStatus = AppleMtpBuildResetInterfacePacket(
            sequence, Endpoint->Interface, state,
            Endpoint->Bootstrap.PowerMethod, phase, 0U,
            context->TxPacket, sizeof(context->TxPacket), &length);
        break;
    }
    default:
        mtpStatus = AppleMtpInvalidArgument;
        break;
    }
    status = AppleMtpStatusToNtStatus(mtpStatus);
    if (NT_SUCCESS(status))
        status = AppleMtpTransmitLocked(
            context, context->TxPacket, length);
    if (NT_SUCCESS(status)) {
        bootstrapStatus = AppleMtpBootstrapCommandSent(
            &Endpoint->Bootstrap, Command);
        if (bootstrapStatus != AppleMtpBootstrapSuccess) {
            status = STATUS_INVALID_DEVICE_STATE;
        } else {
            Endpoint->BootstrapPendingCommand = Command;
            Endpoint->BootstrapPendingSequence = sequence;
            Endpoint->BootstrapPendingReportId =
                AppleMtpBootstrapReportId(Command);
            Endpoint->BootstrapDeadline100ns =
                AppleMtpOperationDeadline(context);
            AppleMtpWatchdogArmLocked(context);
            sent = 1;
        }
    }
    AppleMtpBootstrapSendGateFinish(
        &context->BootstrapSendGate, sent, &shouldRequeue);
    KeReleaseSpinLock(&context->TransportLock, oldIrql);
    if (shouldRequeue &&
        InterlockedCompareExchange(&context->Active, 1, 1) != 0)
        WdfWorkItemEnqueue(context->EndpointWorkItem);
    return status;
}

/*
 * The coprocessor booted again behind a driver that stayed loaded: the machine
 * went through hibernation.  Enable state, trackpad firmware and actuator host
 * mode are gone, while the INIT descriptors, the GPIO requirements and the VHF
 * children are still right.  Send every interface back to resource acquisition
 * and let the endpoint work item bring them up in the usual STM-first order.
 */
static void
AppleMtpForgetFirmwareState(
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    KIRQL oldIrql;
    ULONG index;

    KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
    InterlockedExchange(&Context->StmReady, 0);
    for (index = 0U; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &Context->Endpoints[index];

        if (!endpoint->Present)
            continue;
        endpoint->BootstrapPendingCommand = AppleMtpBootstrapCommandNone;
        endpoint->BootstrapPendingSequence = 0U;
        endpoint->BootstrapPendingReportId = 0U;
        endpoint->BootstrapDeadline100ns = 0U;
        if (!endpoint->DescriptorComplete ||
            AppleMtpBootstrapPowerLost(&endpoint->Bootstrap) !=
                AppleMtpBootstrapSuccess)
            continue;
        endpoint->Ready = FALSE;
        endpoint->FirmwarePrepared = FALSE;
        endpoint->FirmwareLength = 0U;
        endpoint->CreatePending = endpoint->Vhf == NULL;
    }
    for (index = 1U; index < APPLE_MTP_MAX_INTERFACES; index++) {
        Context->GpioInterfaces[index].EventPending = FALSE;
        Context->GpioInterfaces[index].PendingWireLength = 0U;
    }
    RtlZeroMemory(Context->TxSequence, sizeof(Context->TxSequence));
    Context->Haptics.HostModeActive = 0U;
    Context->ActuatorInitStage = AppleMtpActuatorInitIdle;
    Context->ActuatorInitPending = FALSE;
    Context->ActuatorInitDeadline100ns = 0ULL;
    Context->PowerLossCount++;
    KeReleaseSpinLock(&Context->TransportLock, oldIrql);
    MTP_LOG(DPFLTR_INFO_LEVEL,
            "coprocessor lost power (count %lu), interfaces start over\n",
            Context->PowerLossCount);
}

static void
AppleMtpHandleInitEvent(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_MTP_INIT_EVENT_VIEW *Init
    )
{
    APPLE_MTP_INIT_BLOCK_ITERATOR iterator;
    APPLE_MTP_INIT_BLOCK_VIEW block;
    PAPPLE_MTP_ENDPOINT endpoint;
    PAPPLE_MTP_GPIO_INTERFACE gpioInterface;
    APPLE_MTP_STATUS status;
    size_t precisionDescriptorLength;
    int usesReportIds;

    gpioInterface = AppleMtpFindOrCreateGpioInterface(Context, Init);
    if (gpioInterface != NULL && gpioInterface->InitComplete &&
        InterlockedCompareExchange(&Context->PrebootReplaying, 0, 0) == 0 &&
        InterlockedExchange(&Context->PowerLossPossible, 0) != 0) {
        /*
         * An interface only introduces itself after its coprocessor boots.  The
         * first repeat after hibernation stands for the whole batch; no loader
         * left a handoff, so nothing is enabled yet.
         */
        AppleMtpForgetFirmwareState(Context);
        WdfWorkItemEnqueue(Context->EndpointWorkItem);
        return;
    }
    if (gpioInterface == NULL || gpioInterface->Invalid ||
        gpioInterface->InitComplete)
        return;
    endpoint = AppleMtpFindOrCreateEndpoint(Context, Init);
    if (endpoint != NULL &&
        (endpoint->Vhf != NULL || endpoint->DescriptorComplete))
        return;

    status = AppleMtpInitBlockIteratorInitialize(Init, &iterator);
    if (status != AppleMtpSuccess) {
        gpioInterface->Invalid = TRUE;
        if (endpoint != NULL)
            AppleMtpBootstrapFail(&endpoint->Bootstrap);
        return;
    }
    for (;;) {
        status = AppleMtpInitBlockIteratorNext(&iterator, &block);
        if (status == AppleMtpEndOfBlocks)
            break;
        if (status != AppleMtpSuccess) {
            gpioInterface->Invalid = TRUE;
            if (endpoint != NULL)
                AppleMtpBootstrapFail(&endpoint->Bootstrap);
            return;
        }
        if (block.Type == APPLE_MTP_INIT_HID_DESCRIPTOR) {
            if (endpoint == NULL)
                continue;
            if (endpoint->DescriptorLength != 0U || block.Length == 0U ||
                block.Length > sizeof(endpoint->Descriptor)) {
                AppleMtpBootstrapFail(&endpoint->Bootstrap);
                return;
            }
            RtlCopyMemory(endpoint->Descriptor, block.Data, block.Length);
            endpoint->DescriptorLength = (USHORT)block.Length;
        } else if (block.Type == APPLE_MTP_INIT_GPIO_REQUEST) {
            if (AppleMtpRecordGpioRequirement(
                    &gpioInterface->Requirement, &block) !=
                AppleMtpBootstrapSuccess) {
                gpioInterface->Invalid = TRUE;
                if (endpoint != NULL)
                    AppleMtpBootstrapFail(&endpoint->Bootstrap);
                return;
            }
        }
    }

    if (Init->MorePackets)
        return;
    gpioInterface->InitComplete = TRUE;
    if (endpoint == NULL) {
        if (gpioInterface->Requirement.Present)
            WdfWorkItemEnqueue(Context->EndpointWorkItem);
        return;
    }
    endpoint->Bootstrap.Gpio = gpioInterface->Requirement;
    if (endpoint->DescriptorLength == 0U ||
        endpoint->Bootstrap.State == AppleMtpBootstrapFailed) {
        MTP_LOG(DPFLTR_ERROR_LEVEL,
                "interface=%u rejected descriptor=%u bootstrap=%u\n",
                endpoint->Interface, endpoint->DescriptorLength,
                endpoint->Bootstrap.State);
        return;
    }
    status = AppleMtpHidDescriptorUsesReportIds(
        endpoint->Descriptor, endpoint->DescriptorLength, &usesReportIds);
    if (status != AppleMtpSuccess) {
        AppleMtpBootstrapFail(&endpoint->Bootstrap);
        return;
    }
    endpoint->UsesReportIds = usesReportIds != 0;
    if (endpoint->Kind == AppleMtpHidKeyboard && endpoint->UsesReportIds) {
        size_t augmentedLength = 0;

        if (AppleKeyboardFnAugmentDescriptor(
                endpoint->Descriptor, endpoint->DescriptorLength,
                sizeof(endpoint->Descriptor), &augmentedLength) &&
            augmentedLength <= UINT16_MAX) {
            endpoint->DescriptorLength = (USHORT)augmentedLength;
        }
    }
    if (endpoint->Kind == AppleMtpHidMultiTouch) {
        if (AppleTrackpadPrecisionBuildDescriptor(
                &endpoint->Precision, endpoint->Descriptor,
                sizeof(endpoint->Descriptor),
                &precisionDescriptorLength) !=
            AppleTrackpadPrecisionSuccess ||
            precisionDescriptorLength > UINT16_MAX) {
            AppleMtpBootstrapFail(&endpoint->Bootstrap);
            return;
        }
        endpoint->DescriptorLength = (USHORT)precisionDescriptorLength;
    }
    endpoint->DescriptorComplete = TRUE;
    endpoint->CreatePending = TRUE;
    WdfWorkItemEnqueue(Context->EndpointWorkItem);
}

static void
AppleMtpSendGpioAck(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_MTP_GPIO_EVENT_VIEW *Gpio,
    ULONG ReturnCode
    )
{
    KIRQL oldIrql;
    size_t length = 0;
    UCHAR sequence;

    KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
    sequence = Context->TxSequence[APPLE_MTP_INTERFACE_COMM]++;
    if (AppleMtpBuildGpioAckPacket(
            sequence, Gpio, ReturnCode, Context->TxPacket,
            sizeof(Context->TxPacket), &length) == AppleMtpSuccess) {
        (void)AppleMtpTransmitLocked(Context, Context->TxPacket, length);
    }
    KeReleaseSpinLock(&Context->TransportLock, oldIrql);
}

static void
AppleMtpHandleControlReport(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_MTP_MESSAGE_VIEW *Message
    )
{
    APPLE_MTP_CONTROL_EVENT_VIEW event;
    PAPPLE_MTP_ENDPOINT endpoint;
    PAPPLE_MTP_GPIO_INTERFACE gpioInterface;
    KIRQL oldIrql;
    BOOLEAN queueWork = FALSE;

    if (AppleMtpParseControlEvent(Message, &event) != AppleMtpSuccess)
        return;
    switch (event.Kind) {
    case AppleMtpControlEventInit:
        AppleMtpHandleInitEvent(Context, &event.Init);
        break;
    case AppleMtpControlEventReady:
        endpoint = AppleMtpFindEndpointByInterface(
            Context, event.Ready.Interface);
        if (endpoint != NULL) {
            endpoint->Ready = TRUE;
            if (AppleMtpBootstrapObserveReady(
                    &endpoint->Bootstrap, event.Ready.Interface) ==
                AppleMtpBootstrapSuccess)
                WdfWorkItemEnqueue(Context->EndpointWorkItem);
        }
        break;
    case AppleMtpControlEventGpio:
        gpioInterface = event.Gpio.Interface < APPLE_MTP_MAX_INTERFACES ?
            &Context->GpioInterfaces[event.Gpio.Interface] : NULL;
        if (gpioInterface != NULL && gpioInterface->Present &&
            !gpioInterface->Invalid &&
            event.Gpio.WireLength >= APPLE_MTP_MIN_GPIO_EVENT_SIZE &&
            event.Gpio.WireLength <= sizeof(gpioInterface->PendingWire)) {
            KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
            if (!gpioInterface->EventPending &&
                AppleMtpGpioRequirementMatches(
                    &gpioInterface->Requirement,
                    gpioInterface->Interface, &event.Gpio) ==
                AppleMtpBootstrapSuccess) {
                RtlCopyMemory(
                    gpioInterface->PendingWire, event.Gpio.WireData,
                    event.Gpio.WireLength);
                gpioInterface->PendingWireLength =
                    (USHORT)event.Gpio.WireLength;
                gpioInterface->EventPending = TRUE;
                queueWork = TRUE;
            }
            KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        }
        if (queueWork)
            WdfWorkItemEnqueue(Context->EndpointWorkItem);
        else
            AppleMtpSendGpioAck(
                Context, &event.Gpio, APPLE_MTP_HID_GPIO_FAILURE);
        break;
    default:
        break;
    }
}

static void
AppleMtpHandleCommandResponse(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_MTP_MESSAGE_VIEW *Message
    )
{
    PAPPLE_MTP_ENDPOINT endpoint;
    VHFOPERATIONHANDLE handle = NULL;
    PHID_XFER_PACKET transfer;
    APPLE_MTP_ACK_VIEW ack;
    APPLE_MTP_STATUS mtpStatus;
    NTSTATUS status;
    KIRQL oldIrql;
    ULONG index;
    BOOLEAN bootstrapMatched = FALSE;
    BOOLEAN dimensionsMatched = FALSE;
    UCHAR dimensionsReport[17];

    KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
    if (Message->Packet->Interface == APPLE_MTP_INTERFACE_COMM) {
        for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
            endpoint = &Context->Endpoints[index];
            if (!endpoint->Present ||
                endpoint->BootstrapPendingCommand ==
                    AppleMtpBootstrapCommandNone ||
                endpoint->BootstrapPendingSequence !=
                    Message->Packet->Sequence)
                continue;

            bootstrapMatched = TRUE;
            mtpStatus = AppleMtpValidateAck(
                Message, endpoint->BootstrapPendingSequence,
                APPLE_MTP_INTERFACE_COMM, AppleMtpFeatureReport,
                AppleMtpSetReport, endpoint->BootstrapPendingReportId,
                &ack);
            if (mtpStatus != AppleMtpSuccess ||
                AppleMtpBootstrapCommandComplete(
                    &endpoint->Bootstrap,
                    endpoint->BootstrapPendingCommand,
                    mtpStatus == AppleMtpSuccess ? ack.ReturnCode : 1U) !=
                AppleMtpBootstrapSuccess) {
                AppleMtpBootstrapFail(&endpoint->Bootstrap);
            }
            endpoint->BootstrapPendingCommand =
                AppleMtpBootstrapCommandNone;
            endpoint->BootstrapPendingSequence = 0U;
            endpoint->BootstrapPendingReportId = 0U;
            endpoint->BootstrapDeadline100ns = 0U;
            break;
        }
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        if (bootstrapMatched)
            WdfWorkItemEnqueue(Context->EndpointWorkItem);
        return;
    }

    endpoint = AppleMtpFindEndpointByInterface(
        Context, Message->Packet->Interface);
    if (endpoint != NULL && endpoint->Kind == AppleMtpHidMultiTouch &&
        endpoint->PrecisionDimensionsPending &&
        endpoint->PrecisionDimensionsSequence ==
            Message->Packet->Sequence) {
        dimensionsMatched = TRUE;
        mtpStatus = AppleMtpValidateAck(
            Message, endpoint->PrecisionDimensionsSequence,
            endpoint->Interface, AppleMtpFeatureReport,
            AppleMtpGetReport, APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID,
            &ack);
        endpoint->PrecisionDimensionsPending = FALSE;
        endpoint->PrecisionDimensionsComplete = TRUE;
        if (mtpStatus == AppleMtpSuccess && ack.ReturnCode == 0U &&
            ack.ResponseLength >= sizeof(dimensionsReport) - 1U) {
            dimensionsReport[0] =
                APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID;
            RtlCopyMemory(
                dimensionsReport + 1U, ack.Response,
                sizeof(dimensionsReport) - 1U);
            if (AppleTrackpadPrecisionSetDimensions(
                    &endpoint->Precision, dimensionsReport,
                    sizeof(dimensionsReport)) !=
                AppleTrackpadPrecisionSuccess) {
                MTP_LOG(DPFLTR_ERROR_LEVEL,
                        "interface=%u rejected sensor dimensions\n",
                        endpoint->Interface);
            }
        } else {
            MTP_LOG(DPFLTR_ERROR_LEVEL,
                    "interface=%u sensor dimensions unavailable status=%u ret=%lu length=%Iu\n",
                    endpoint->Interface, mtpStatus,
                    mtpStatus == AppleMtpSuccess ? ack.ReturnCode : 0U,
                    mtpStatus == AppleMtpSuccess ? ack.ResponseLength : 0U);
        }
    }
    if (dimensionsMatched) {
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        (void)WdfTimerStop(Context->PrecisionDimensionsTimer, FALSE);
        WdfWorkItemEnqueue(Context->EndpointWorkItem);
        return;
    }
    if (endpoint != NULL && endpoint->Kind == AppleMtpHidActuator &&
        Context->ActuatorInitPending &&
        Context->ActuatorInitSequence == Message->Packet->Sequence) {
        BOOLEAN queueWork = TRUE;

        mtpStatus = AppleMtpValidateAck(
            Message, Context->ActuatorInitSequence, endpoint->Interface,
            AppleMtpFeatureReport, Context->ActuatorInitRequestType,
            Context->ActuatorInitReportId, &ack);
        Context->ActuatorInitPending = FALSE;
        Context->ActuatorInitDeadline100ns = 0ULL;
        if (Context->ActuatorInitStage == AppleMtpActuatorInitGetPress) {
            if (mtpStatus == AppleMtpSuccess && ack.ReturnCode == 0U) {
                (void)AppleTrackpadHapticsStoreFactoryWaveform(
                    &Context->Haptics, APPLE_TAPTIC_PRESS_WAVEFORM,
                    ack.Response, ack.ResponseLength);
            }
            Context->ActuatorInitStage = AppleMtpActuatorInitGetRelease;
        } else if (Context->ActuatorInitStage == AppleMtpActuatorInitGetRelease) {
            if (mtpStatus == AppleMtpSuccess && ack.ReturnCode == 0U) {
                (void)AppleTrackpadHapticsStoreFactoryWaveform(
                    &Context->Haptics, APPLE_TAPTIC_RELEASE_WAVEFORM,
                    ack.Response, ack.ResponseLength);
            }
            Context->ActuatorInitStage = AppleMtpActuatorInitSetHostMode;
        } else if (Context->ActuatorInitStage == AppleMtpActuatorInitSetHostMode) {
            if (mtpStatus == AppleMtpSuccess && ack.ReturnCode == 0U) {
                PAPPLE_MTP_ENDPOINT mtEndpoint =
                    AppleMtpFindEndpointByKind(Context, AppleMtpHidMultiTouch);

                Context->Haptics.HostModeActive = 1U;
                AppleTrackpadHapticsResetForce(&Context->Haptics);
                if (mtEndpoint != NULL)
                    AppleTrackpadPrecisionSetHostButton(
                        &mtEndpoint->Precision, 1, 0);
            } else {
                Context->Haptics.HostModeActive = 0U;
            }
            Context->ActuatorInitStage = AppleMtpActuatorInitDone;
            Context->TelemetryForcePublish = TRUE;
        }
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        if (queueWork)
            WdfWorkItemEnqueue(Context->EndpointWorkItem);
        return;
    }
    if (endpoint == NULL || endpoint->PendingHandle == NULL) {
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        return;
    }
    /*
     * A timed-out command relinquishes its VHF handle before completion.
     * Ignore its late response instead of letting a stale sequence consume a
     * newer operation on the same interface.  Matching-sequence malformed
     * ACKs still complete the owning operation with a protocol error below.
     */
    if (Message->Packet->Sequence != endpoint->PendingSequence) {
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        return;
    }
    mtpStatus = AppleMtpValidateAck(
        Message, endpoint->PendingSequence, endpoint->Interface,
        endpoint->PendingReportType, endpoint->PendingRequestType,
        endpoint->PendingReportId, &ack);
    status = AppleMtpStatusToNtStatus(mtpStatus);
    if (NT_SUCCESS(status) && ack.ReturnCode != 0U)
        status = STATUS_DEVICE_PROTOCOL_ERROR;
    transfer = endpoint->PendingPacket;
    if (NT_SUCCESS(status) &&
        endpoint->PendingRequestType == AppleMtpGetReport) {
        if (ack.ResponseLength > transfer->reportBufferLen) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            RtlCopyMemory(
                transfer->reportBuffer, ack.Response, ack.ResponseLength);
            transfer->reportBufferLen = (ULONG)ack.ResponseLength;
        }
    }
    handle = endpoint->PendingHandle;
    endpoint->PendingHandle = NULL;
    endpoint->PendingPacket = NULL;
    endpoint->PendingDeadline100ns = 0U;
    KeReleaseSpinLock(&Context->TransportLock, oldIrql);
    (void)VhfAsyncOperationComplete(handle, status);
}

static NTSTATUS
AppleMtpSendPrecisionDimensionsQuery(
    PAPPLE_MTP_ENDPOINT Endpoint
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = Endpoint->Device;
    APPLE_MTP_STATUS mtpStatus;
    NTSTATUS status;
    KIRQL oldIrql;
    size_t length = 0;
    UCHAR sequence;

    KeAcquireSpinLock(&context->TransportLock, &oldIrql);
    if (InterlockedCompareExchange(&context->Active, 1, 1) == 0) {
        status = STATUS_DEVICE_NOT_READY;
        goto Exit;
    }
    if (Endpoint->PrecisionDimensionsPending) {
        status = STATUS_DEVICE_BUSY;
        goto Exit;
    }
    sequence = context->TxSequence[Endpoint->Interface]++;
    mtpStatus = AppleMtpBuildGetReportPacket(
        sequence, Endpoint->Interface, AppleMtpFeatureReport,
        APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID, context->TxPacket,
        sizeof(context->TxPacket), &length);
    status = AppleMtpStatusToNtStatus(mtpStatus);
    if (!NT_SUCCESS(status))
        goto Exit;
    Endpoint->PrecisionDimensionsPending = TRUE;
    Endpoint->PrecisionDimensionsSequence = sequence;
    status = AppleMtpTransmitLocked(context, context->TxPacket, length);
    if (!NT_SUCCESS(status))
        Endpoint->PrecisionDimensionsPending = FALSE;

Exit:
    KeReleaseSpinLock(&context->TransportLock, oldIrql);
    if (NT_SUCCESS(status)) {
        WdfTimerStart(
            context->PrecisionDimensionsTimer,
            WDF_REL_TIMEOUT_IN_MS(APPLE_MTP_HID_DIMENSIONS_TIMEOUT_MS));
    }
    return status;
}

VOID
AppleMtpEvtPrecisionDimensionsTimeout(
    WDFTIMER Timer
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(device);
    KIRQL oldIrql;
    ULONG index;
    BOOLEAN timedOut = FALSE;
    UCHAR timedOutInterface = 0U;

    KeAcquireSpinLock(&context->TransportLock, &oldIrql);
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &context->Endpoints[index];

        if (endpoint->Kind != AppleMtpHidMultiTouch ||
            !endpoint->PrecisionDimensionsPending)
            continue;
        endpoint->PrecisionDimensionsPending = FALSE;
        endpoint->PrecisionDimensionsComplete = TRUE;
        timedOut = TRUE;
        timedOutInterface = endpoint->Interface;
        break;
    }
    KeReleaseSpinLock(&context->TransportLock, oldIrql);
    if (timedOut) {
        MTP_LOG(DPFLTR_ERROR_LEVEL,
                "interface=%u sensor dimension query timed out; using fallback\n",
                timedOutInterface);
        WdfWorkItemEnqueue(context->EndpointWorkItem);
    }
}

static void
AppleMtpHandleInputReport(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_DOCKCHANNEL_PACKET_VIEW *Packet
    )
{
    PAPPLE_MTP_ENDPOINT endpoint = AppleMtpFindEndpointByInterface(
        Context, Packet->Interface);
    APPLE_MTP_HID_REPORT_VIEW report;
    HID_XFER_PACKET transfer;
    HID_XFER_PACKET consumerTransfer;
    APPLE_KBD_FN_OUTPUT fnOut;
    UCHAR precisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    UCHAR tapReleaseReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    UCHAR mouseReport[APPLE_TRACKPAD_MOUSE_REPORT_LENGTH];
    UCHAR mouseReleaseReport[APPLE_TRACKPAD_MOUSE_REPORT_LENGTH];
    BOOLEAN submitTapRelease = FALSE;
    BOOLEAN submitConsumer = FALSE;
    BOOLEAN submitGlobe = FALSE;
    BOOLEAN queueKbl = FALSE;
    APPLE_MTP_STATUS mtpStatus;
    NTSTATUS status;
    KIRQL oldIrql;

    if (endpoint == NULL || endpoint->Vhf == NULL) {
        Context->ReportsDropped++;
        return;
    }
    if (endpoint->Kind == AppleMtpHidKeyboard) {
        mtpStatus = AppleMtpExtractKeyboardReport(
            Packet, endpoint->Interface, endpoint->UsesReportIds,
            APPLE_MTP_HID_MAX_REPORT_SIZE, &report);
    } else if (endpoint->Kind == AppleMtpHidActuator) {
        mtpStatus = AppleMtpExtractActuatorReport(
            Packet, endpoint->Interface, endpoint->UsesReportIds,
            APPLE_MTP_HID_MAX_REPORT_SIZE, &report);
    } else {
        mtpStatus = AppleMtpExtractMultiTouchReport(
            Packet, endpoint->Interface, endpoint->UsesReportIds,
            APPLE_MTP_HID_MAX_REPORT_SIZE, &report);
    }
    if (mtpStatus != AppleMtpSuccess) {
        Context->ReportsDropped++;
        return;
    }
    if (endpoint->Kind == AppleMtpHidMultiTouch) {
        ULONGLONG now100ns = AppleMtpQueryInterruptTimePrecise100ns();

        KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
        if (Context->Haptics.HostModeActive) {
            AppleTrackpadPrecisionSetHostButton(
                &endpoint->Precision, 1, Context->Haptics.ButtonDown);
        }
        status = AppleTrackpadPrecisionTranslateMtpAtTime(
            &endpoint->Precision, report.WireReport,
            report.WireReportLength,
            (USHORT)(now100ns / 1000ULL),
            now100ns / 10000ULL,
            precisionReport) ==
            AppleTrackpadPrecisionSuccess ?
            STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
        if (NT_SUCCESS(status))
            endpoint->PrecisionReportsTranslated++;
        if (NT_SUCCESS(status) &&
            AppleTrackpadPrecisionTakeTapRelease(&endpoint->Precision)) {
            RtlCopyMemory(
                tapReleaseReport, precisionReport, sizeof(tapReleaseReport));
            tapReleaseReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH - 1U] = 0U;
            submitTapRelease = TRUE;
        }
        if (NT_SUCCESS(status) && Context->Haptics.HostModeActive) {
            APPLE_HAPTIC_CONTACT hContacts[APPLE_TRACKPAD_PRECISION_MAX_CONTACTS];
            uint32_t resX = 99U;
            uint32_t resY = 98U;
            APPLE_HAPTIC_EVENT hapticEvent;
            UCHAR playBuf[APPLE_TAPTIC_PLAY_REPORT_MAX];
            size_t playLen;
            uint8_t ci;

            if (endpoint->Precision.WidthHundredthsMm != 0U &&
                endpoint->Precision.RawMaxX > endpoint->Precision.RawMinX) {
                uint64_t spanX = (uint64_t)((int64_t)endpoint->Precision.RawMaxX -
                                            (int64_t)endpoint->Precision.RawMinX);
                uint64_t r = (spanX * 100ULL +
                              endpoint->Precision.WidthHundredthsMm / 2ULL) /
                             endpoint->Precision.WidthHundredthsMm;
                if (r > 0ULL && r <= UINT32_MAX)
                    resX = (uint32_t)r;
            }
            if (endpoint->Precision.HeightHundredthsMm != 0U &&
                endpoint->Precision.RawMaxY > endpoint->Precision.RawMinY) {
                uint64_t spanY = (uint64_t)((int64_t)endpoint->Precision.RawMaxY -
                                            (int64_t)endpoint->Precision.RawMinY);
                uint64_t r = (spanY * 100ULL +
                              endpoint->Precision.HeightHundredthsMm / 2ULL) /
                             endpoint->Precision.HeightHundredthsMm;
                if (r > 0ULL && r <= UINT32_MAX)
                    resY = (uint32_t)r;
            }
            for (ci = 0U; ci < endpoint->Precision.LastConfidentCount; ci++) {
                hContacts[ci].Slot = endpoint->Precision.LastConfidentSlots[ci];
                hContacts[ci].X = endpoint->Precision.LastConfidentX[ci];
                hContacts[ci].Y = endpoint->Precision.LastConfidentY[ci];
                hContacts[ci].Pressure =
                    endpoint->Precision.LastConfidentPressure[ci];
            }
            hapticEvent = AppleTrackpadHapticsStepForce(
                &Context->Haptics, hContacts,
                endpoint->Precision.LastConfidentCount,
                resX, resY, now100ns / 10000ULL);
            AppleTrackpadPrecisionSetHostButton(
                &endpoint->Precision, 1, Context->Haptics.ButtonDown);
            if (!submitTapRelease && endpoint->Precision.ButtonEnabled &&
                !endpoint->Precision.ButtonDisabled) {
                precisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH - 1U] =
                    Context->Haptics.ButtonDown ? 1U : 0U;
            }
            if (hapticEvent != AppleHapticEventNone) {
                playLen = AppleTrackpadHapticsBuildPlayReport(
                    &Context->Haptics, hapticEvent, 0U, 0, playBuf);
                if (playLen > 0U)
                    AppleMtpPlayHapticLocked(Context, playBuf, playLen);
                if (hapticEvent == AppleHapticEventPress)
                    Context->Haptics.ClicksPlayed++;
                else if (hapticEvent == AppleHapticEventDeepPress)
                    Context->Haptics.DeepClicksPlayed++;
            }
        }
        if (NT_SUCCESS(status) && Context->TrackpadMouseMode) {
            (void)AppleTrackpadMouseFromContacts(
                &endpoint->Mouse, endpoint->Precision.LastConfidentSlots,
                endpoint->Precision.LastConfidentX,
                endpoint->Precision.LastConfidentY,
                endpoint->Precision.LastConfidentCount,
                precisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH - 1U],
                mouseReport);
            /* The same report with no button and no motion. */
            RtlZeroMemory(mouseReleaseReport, sizeof(mouseReleaseReport));
            mouseReleaseReport[0] = APPLE_TRACKPAD_MOUSE_REPORT_ID;
        }
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        if (!NT_SUCCESS(status)) {
            Context->ReportsDropped++;
            return;
        }
        if (Context->TrackpadMouseMode) {
            transfer.reportId = APPLE_TRACKPAD_MOUSE_REPORT_ID;
            transfer.reportBuffer = mouseReport;
            transfer.reportBufferLen = sizeof(mouseReport);
        } else {
            transfer.reportId = APPLE_TRACKPAD_PRECISION_REPORT_ID;
            transfer.reportBuffer = precisionReport;
            transfer.reportBufferLen = sizeof(precisionReport);
        }
    } else if (endpoint->Kind == AppleMtpHidKeyboard &&
               endpoint->UsesReportIds) {
        BOOLEAN translated;

        KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
        translated = AppleKeyboardFnTranslateReport(
            &endpoint->KeyboardFn, report.WireReport,
            report.WireReportLength, &fnOut) != 0;
        if (translated) {
            if (fnOut.KblStepDelta != 0) {
                (void)InterlockedAdd(&Context->KblPendingDelta,
                                     (LONG)fnOut.KblStepDelta);
                queueKbl = TRUE;
            }
            if ((LONG)fnOut.KblRepeatDir != Context->KblRepeatDir) {
                Context->KblRepeatDir = (LONG)fnOut.KblRepeatDir;
                Context->KblRepeatStart100ns = fnOut.KblRepeatDir != 0 ?
                    AppleMtpQueryInterruptTimePrecise100ns() : 0ULL;
            }
        }
        if (AppleKeyboardDetectNewKeyPress(
                endpoint->LastPressedKeys,
                translated ? fnOut.KeyboardReport : report.WireReport,
                translated ? fnOut.KeyboardReportLength :
                             report.WireReportLength) != 0) {
            PAPPLE_MTP_ENDPOINT mtEndpoint =
                AppleMtpFindEndpointByKind(Context, AppleMtpHidMultiTouch);

            if (mtEndpoint != NULL) {
                AppleTrackpadPrecisionNotifyKeyActivity(
                    &mtEndpoint->Precision,
                    AppleMtpQueryInterruptTimePrecise100ns() / 10000ULL);
                Context->KeyboardDwtTriggers++;
            }
        }
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        if (translated) {
            transfer.reportId = APPLE_KBD_FN_REPORT_ID_KEYBOARD;
            transfer.reportBuffer = fnOut.KeyboardReport;
            transfer.reportBufferLen = (ULONG)fnOut.KeyboardReportLength;
            if (fnOut.EmitConsumer) {
                consumerTransfer.reportId = APPLE_KBD_FN_REPORT_ID_CONSUMER;
                consumerTransfer.reportBuffer = fnOut.ConsumerReport;
                consumerTransfer.reportBufferLen =
                    (ULONG)sizeof(fnOut.ConsumerReport);
                submitConsumer = TRUE;
            }
            if (fnOut.EmitGlobe) {
                submitGlobe = TRUE;
            }
        } else {
            transfer.reportId = report.ReportId;
            transfer.reportBuffer = (PUCHAR)report.WireReport;
            transfer.reportBufferLen = (ULONG)report.WireReportLength;
        }
    } else {
        transfer.reportId = report.ReportId;
        transfer.reportBuffer = (PUCHAR)report.WireReport;
        transfer.reportBufferLen = (ULONG)report.WireReportLength;
    }
    status = VhfReadReportSubmit(endpoint->Vhf, &transfer);
    if (NT_SUCCESS(status))
        Context->ReportsSubmitted++;
    else
        Context->ReportsDropped++;
    if (submitConsumer) {
        NTSTATUS consStatus =
            VhfReadReportSubmit(endpoint->Vhf, &consumerTransfer);
        if (NT_SUCCESS(consStatus))
            Context->ReportsSubmitted++;
        else
            Context->ReportsDropped++;
    }
    if (submitGlobe) {
        HID_XFER_PACKET globeTransfer;
        NTSTATUS globeStatus;

        RtlZeroMemory(&globeTransfer, sizeof(globeTransfer));
        globeTransfer.reportId = APPLE_KBD_FN_REPORT_ID_GLOBE;
        globeTransfer.reportBuffer = fnOut.GlobeReport;
        globeTransfer.reportBufferLen = (ULONG)sizeof(fnOut.GlobeReport);
        globeStatus = VhfReadReportSubmit(endpoint->Vhf, &globeTransfer);
        if (NT_SUCCESS(globeStatus))
            Context->ReportsSubmitted++;
        else
            Context->ReportsDropped++;
    }
    {
        /* Any key or trackpad report is user activity for the keyboard
         * backlight's idle-off timer; tell it at most once a second. */
        ULONGLONG now = KeQueryInterruptTime();

        if (now - Context->KblLastActivity100ns >= APPLE_MTP_KBL_ACTIVITY_PERIOD_100NS) {
            Context->KblLastActivity100ns = now;
            (void)InterlockedExchange(&Context->KblActivityPending, 1);
            queueKbl = TRUE;
        }
    }
    if (queueKbl && Context->KblWorkItem != NULL)
        WdfWorkItemEnqueue(Context->KblWorkItem);
    if (submitTapRelease && NT_SUCCESS(status)) {
        transfer.reportBuffer = Context->TrackpadMouseMode ?
            mouseReleaseReport : tapReleaseReport;
        status = VhfReadReportSubmit(endpoint->Vhf, &transfer);
        if (NT_SUCCESS(status))
            Context->ReportsSubmitted++;
        else
            Context->ReportsDropped++;
    }
}

static void
AppleMtpHandlePacket(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_DOCKCHANNEL_PACKET_VIEW *Packet
    )
{
    APPLE_MTP_MESSAGE_VIEW message;

    Context->PacketCount++;
    if (Packet->Channel == APPLE_DOCKCHANNEL_CHANNEL_NOTIFY)
        return;
    if (AppleMtpParseMessage(Packet, &message) != AppleMtpSuccess)
        return;
    if (Packet->Channel == APPLE_DOCKCHANNEL_CHANNEL_COMMAND) {
        AppleMtpHandleCommandResponse(Context, &message);
    } else if (Packet->Interface == APPLE_MTP_INTERFACE_COMM) {
        AppleMtpHandleControlReport(Context, &message);
    } else {
        AppleMtpHandleInputReport(Context, Packet);
    }
}

static void
AppleMtpPushRxByte(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    UCHAR Byte
    )
{
    APPLE_DOCKCHANNEL_PACKET_VIEW packet;
    APPLE_DOCKCHANNEL_STATUS status;
    int ready;

    status = AppleMtpStreamPushByte(
        &Context->Stream, Byte, &packet, &ready);
    if (status != AppleDockChannelSuccess) {
        Context->FramingErrors++;
        return;
    }
    if (ready) {
        AppleMtpHandlePacket(Context, &packet);
        AppleMtpStreamConsume(&Context->Stream);
    }
}

BOOLEAN
AppleMtpEvtInterruptIsr(
    WDFINTERRUPT Interrupt,
    ULONG MessageID
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(device);
    ULONG flags;
    uint32_t txBit;
    uint32_t rxBit;

    UNREFERENCED_PARAMETER(MessageID);
    if (InterlockedCompareExchange(&context->Active, 1, 1) == 0)
        return FALSE;
    if (context->TransportKind == AppleMtpTransportScmRtkit) {
        ULONGLONG msg0 = 0ULL;
        ULONGLONG msg1 = 0ULL;
        ULONG popped = 0U;

        while (popped < 32U && AppleMtpScmMboxPop(context, &msg0, &msg1))
            popped++;
        if (popped == 0U)
            return FALSE;
        context->InterruptCount++;
        (void)WdfInterruptQueueDpcForIsr(Interrupt);
        return TRUE;
    }
    flags = AppleMtpReadRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_FLAG_OFFSET);
    if (AppleDockChannelIrqBits(
            APPLE_MTP_HID_DOCKCHANNEL_INDEX, &txBit, &rxBit) !=
        AppleDockChannelSuccess || (flags & rxBit) == 0U)
        return FALSE;

    /*
     * DockChannel RX is level-triggered by the non-empty FIFO.  Acknowledge
     * alone therefore reasserts the line before this DPC can run and may
     * starve the only code that drains the FIFO.  Mask RX at the source while
     * preserving every other channel and the TX state; the DPC owns the mask
     * until it has consumed this batch.
     */
    flags = AppleMtpReadRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET);
    AppleMtpWriteRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, flags & ~rxBit);
    AppleMtpWriteRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_FLAG_OFFSET, rxBit);
    context->InterruptCount++;
    (void)WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static void
AppleMtpDrainRx(
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    ULONG pass;
    ULONG available;
    ULONG budget;

    if (Context->TransportKind == AppleMtpTransportScmRtkit) {
        /* Serialize concurrent DPC/PASSIVE callers on ScmRxRing/ScmRxFrame and
         * synchronize AppleMtpScmMboxPop() with AppleMtpEvtInterruptIsr via the
         * WDF interrupt lock so the ASCWrap-v8 RX FIFO is never popped concurrently. */
        InterlockedExchange(&Context->ScmRxDrainPending, 1);
        if (InterlockedCompareExchange(&Context->ScmRxDraining, 1, 0) != 0)
            return;

        for (;;) {
            ULONGLONG msg0 = 0ULL;
            ULONGLONG msg1 = 0ULL;
            ULONG mboxCount = 0U;

            InterlockedExchange(&Context->ScmRxDrainPending, 0);
            if (Context->Interrupt != NULL)
                WdfInterruptAcquireLock(Context->Interrupt);
            while (mboxCount < 64U && AppleMtpScmMboxPop(Context, &msg0, &msg1))
                mboxCount++;
            if (Context->Interrupt != NULL)
                WdfInterruptReleaseLock(Context->Interrupt);

            KeMemoryBarrier();
            for (pass = 0U; pass < 64U; pass++) {
                uint32_t frameLen = 0U;
                APPLE_MTP_SCM_STATUS scmStatus = AppleMtpScmRingRx(
                    &Context->ScmRxRing, Context->ScmRxFrame,
                    (uint32_t)sizeof(Context->ScmRxFrame), &frameLen);

                if (scmStatus == AppleMtpScmEmpty)
                    break;
                if (scmStatus == AppleMtpScmSkipped) {
                    Context->FramingErrors++;
                    continue;
                }
                if (scmStatus != AppleMtpScmOk) {
                    Context->FramingErrors++;
                    break;
                }
                {
                    APPLE_DOCKCHANNEL_PACKET_VIEW packet;
                    if (AppleDockChannelParsePacket(
                            Context->ScmRxFrame, frameLen, &packet) ==
                        AppleDockChannelSuccess) {
                        AppleMtpHandlePacket(Context, &packet);
                    } else {
                        Context->FramingErrors++;
                    }
                }
            }

            if (InterlockedCompareExchange(&Context->ScmRxDrainPending, 0, 0) != 0)
                continue;
            InterlockedExchange(&Context->ScmRxDraining, 0);
            if (InterlockedCompareExchange(&Context->ScmRxDrainPending, 0, 0) == 0 ||
                InterlockedCompareExchange(&Context->ScmRxDraining, 1, 0) != 0)
                break;
        }
        return;
    }

    for (pass = 0U; pass < 8U; pass++) {
        available = AppleMtpReadRegister(
            &Context->Data, APPLE_DOCKCHANNEL_DATA_RX_COUNT);
        if (available == 0U)
            break;
        budget = available < APPLE_MTP_HID_FIFO_SIZE ?
                 available : APPLE_MTP_HID_FIFO_SIZE;
        while (budget >= sizeof(ULONG)) {
            ULONG value = AppleMtpReadRegister(
                &Context->Data, APPLE_DOCKCHANNEL_DATA_RX32);
            AppleMtpPushRxByte(Context, (UCHAR)value);
            AppleMtpPushRxByte(Context, (UCHAR)(value >> 8));
            AppleMtpPushRxByte(Context, (UCHAR)(value >> 16));
            AppleMtpPushRxByte(Context, (UCHAR)(value >> 24));
            budget -= sizeof(ULONG);
        }
        while (budget != 0U) {
            ULONG value = AppleMtpReadRegister(
                &Context->Data, APPLE_DOCKCHANNEL_DATA_RX8);
            AppleMtpPushRxByte(Context, (UCHAR)(value >> 8));
            budget--;
        }
    }
    AppleMtpWriteRegister(
        &Context->Config, APPLE_DOCKCHANNEL_CONFIG_RX_THRESH, 1U);
}

VOID
AppleMtpEvtInterruptDpc(
    WDFINTERRUPT Interrupt,
    WDFOBJECT AssociatedObject
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(device);
    ULONG mask;
    uint32_t txBit;
    uint32_t rxBit;

    UNREFERENCED_PARAMETER(AssociatedObject);
    if (InterlockedCompareExchange(&context->Active, 1, 1) == 0)
        return;
    AppleMtpDrainRx(context);

    if (context->TransportKind == AppleMtpTransportScmRtkit)
        return;

    /*
     * The ISR masked and acknowledged this source before it deferred.  Only
     * unmask here: a flag that latched since then can belong to bytes that
     * arrived after the drain, and clearing it would leave them in the FIFO
     * until the next event.  A flag of bytes the drain did take costs one
     * empty interrupt.
     */
    if (AppleDockChannelIrqBits(
            APPLE_MTP_HID_DOCKCHANNEL_INDEX, &txBit, &rxBit) ==
            AppleDockChannelSuccess &&
        InterlockedCompareExchange(&context->Active, 1, 1) != 0) {
        mask = AppleMtpReadRegister(
            &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET);
        AppleMtpWriteRegister(
            &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, mask | rxBit);
    }
}

static void
AppleMtpCompletePrecisionFeature(
    PAPPLE_MTP_ENDPOINT Endpoint,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PHID_XFER_PACKET HidTransferPacket,
    APPLE_MTP_VHF_OPERATION_KIND Kind
    )
{
    APPLE_TRACKPAD_PRECISION_STATUS precisionStatus;
    size_t reportLength = 0;
    NTSTATUS status;
    KIRQL oldIrql;

    if (HidTransferPacket == NULL || HidTransferPacket->reportBuffer == NULL) {
        (void)VhfAsyncOperationComplete(
            VhfOperationHandle, STATUS_INVALID_BUFFER_SIZE);
        return;
    }

    KeAcquireSpinLock(&Endpoint->Device->TransportLock, &oldIrql);
    if (Kind == AppleMtpVhfGetFeature) {
        precisionStatus = AppleTrackpadPrecisionGetFeature(
            &Endpoint->Precision, HidTransferPacket->reportId,
            HidTransferPacket->reportBuffer,
            HidTransferPacket->reportBufferLen, &reportLength);
        if (precisionStatus == AppleTrackpadPrecisionSuccess)
            HidTransferPacket->reportBufferLen = (ULONG)reportLength;
    } else {
        precisionStatus = AppleTrackpadPrecisionSetFeature(
            &Endpoint->Precision, HidTransferPacket->reportId,
            HidTransferPacket->reportBuffer,
            HidTransferPacket->reportBufferLen);
        if (precisionStatus == AppleTrackpadPrecisionSuccess &&
            AppleTrackpadPrecisionTakeHapticsDirty(&Endpoint->Precision)) {
            PAPPLE_MTP_DEVICE_CONTEXT ctx = Endpoint->Device;

            ctx->HapticIntensity = Endpoint->Precision.HapticIntensity;
            ctx->HapticFeedbackEnabled = ctx->HapticIntensity > 0U;
            ctx->ClickLevel = Endpoint->Precision.HapticClickLevel;
            AppleTrackpadHapticsConfigure(
                &ctx->Haptics, ctx->HapticFeedbackEnabled,
                ctx->HapticIntensity, ctx->ClickLevel,
                ctx->SilentClick, ctx->ForceClickEnabled);
            ctx->SettingsPersistPending = TRUE;
            ctx->TelemetryForcePublish = TRUE;
        }
    }
    KeReleaseSpinLock(&Endpoint->Device->TransportLock, oldIrql);
    if (Endpoint->Device->SettingsPersistPending)
        WdfWorkItemEnqueue(Endpoint->Device->EndpointWorkItem);

    if (precisionStatus == AppleTrackpadPrecisionSuccess)
        status = STATUS_SUCCESS;
    else if (precisionStatus == AppleTrackpadPrecisionBufferTooSmall)
        status = STATUS_BUFFER_TOO_SMALL;
    else if (precisionStatus == AppleTrackpadPrecisionUnsupportedReport)
        status = STATUS_NOT_SUPPORTED;
    else
        status = STATUS_INVALID_PARAMETER;
    (void)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

static void
AppleMtpQueueVhfOperation(
    PAPPLE_MTP_ENDPOINT Endpoint,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PHID_XFER_PACKET HidTransferPacket,
    APPLE_MTP_VHF_OPERATION_KIND Kind
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = Endpoint->Device;
    APPLE_MTP_REPORT_TYPE reportType;
    APPLE_MTP_REQUEST_TYPE requestType;
    APPLE_MTP_STATUS mtpStatus;
    NTSTATUS status;
    KIRQL oldIrql;
    size_t length = 0;
    UCHAR sequence;

    if (Endpoint->Kind == AppleMtpHidMultiTouch) {
        if (Kind != AppleMtpVhfWriteReport) {
            AppleMtpCompletePrecisionFeature(
                Endpoint, VhfOperationHandle, HidTransferPacket, Kind);
            return;
        }
        /* Handle Windows 11 SimpleHapticsController Manual Trigger (0x43). */
        if (HidTransferPacket != NULL &&
            HidTransferPacket->reportBuffer != NULL &&
            HidTransferPacket->reportId ==
                APPLE_TRACKPAD_HAPTIC_TRIGGER_REPORT_ID) {
            UCHAR playBuf[APPLE_TAPTIC_PLAY_REPORT_MAX];
            size_t playLen;

            KeAcquireSpinLock(&context->TransportLock, &oldIrql);
            playLen = AppleTrackpadHapticsBuildManualTriggerReport(
                &context->Haptics, HidTransferPacket->reportBuffer,
                HidTransferPacket->reportBufferLen, playBuf);
            if (playLen > 0U) {
                AppleMtpPlayHapticLocked(context, playBuf, playLen);
                context->Haptics.ManualTriggersPlayed++;
            }
            KeReleaseSpinLock(&context->TransportLock, oldIrql);
            (void)VhfAsyncOperationComplete(VhfOperationHandle, STATUS_SUCCESS);
            return;
        }
        (void)VhfAsyncOperationComplete(
            VhfOperationHandle, STATUS_NOT_SUPPORTED);
        return;
    }

    if (HidTransferPacket == NULL ||
        (HidTransferPacket->reportBuffer == NULL &&
         HidTransferPacket->reportBufferLen != 0U) ||
        HidTransferPacket->reportBufferLen > APPLE_MTP_HID_MAX_REPORT_SIZE) {
        (void)VhfAsyncOperationComplete(
            VhfOperationHandle, STATUS_INVALID_BUFFER_SIZE);
        return;
    }
    reportType = Kind == AppleMtpVhfWriteReport ?
                 AppleMtpOutputReport : AppleMtpFeatureReport;
    requestType = Kind == AppleMtpVhfGetFeature ?
                  AppleMtpGetReport : AppleMtpSetReport;

    KeAcquireSpinLock(&context->TransportLock, &oldIrql);
    if (InterlockedCompareExchange(&context->Active, 1, 1) == 0) {
        status = STATUS_DEVICE_NOT_READY;
        goto ExitLocked;
    }
    if (Endpoint->PendingHandle != NULL) {
        status = STATUS_DEVICE_BUSY;
        goto ExitLocked;
    }
    sequence = context->TxSequence[Endpoint->Interface]++;
    if (requestType == AppleMtpGetReport) {
        mtpStatus = AppleMtpBuildGetReportPacket(
            sequence, Endpoint->Interface, reportType,
            HidTransferPacket->reportId, context->TxPacket,
            sizeof(context->TxPacket), &length);
    } else {
        mtpStatus = AppleMtpBuildSetReportPacket(
            sequence, Endpoint->Interface, reportType,
            HidTransferPacket->reportBuffer,
            HidTransferPacket->reportBufferLen, context->TxPacket,
            sizeof(context->TxPacket), &length);
    }
    status = AppleMtpStatusToNtStatus(mtpStatus);
    if (!NT_SUCCESS(status))
        goto ExitLocked;

    Endpoint->PendingHandle = VhfOperationHandle;
    Endpoint->PendingPacket = HidTransferPacket;
    Endpoint->PendingSequence = sequence;
    Endpoint->PendingReportId = HidTransferPacket->reportId;
    Endpoint->PendingReportType = reportType;
    Endpoint->PendingRequestType = requestType;
    Endpoint->PendingDeadline100ns = AppleMtpOperationDeadline(context);
    status = AppleMtpTransmitLocked(context, context->TxPacket, length);
    if (!NT_SUCCESS(status)) {
        Endpoint->PendingHandle = NULL;
        Endpoint->PendingPacket = NULL;
        Endpoint->PendingDeadline100ns = 0U;
    } else {
        AppleMtpWatchdogArmLocked(context);
    }

ExitLocked:
    KeReleaseSpinLock(&context->TransportLock, oldIrql);
    if (!NT_SUCCESS(status))
        (void)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

VOID
AppleMtpEvtVhfGetFeature(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
    )
{
    UNREFERENCED_PARAMETER(VhfOperationContext);
    AppleMtpQueueVhfOperation(
        (PAPPLE_MTP_ENDPOINT)VhfClientContext, VhfOperationHandle,
        HidTransferPacket, AppleMtpVhfGetFeature);
}

VOID
AppleMtpEvtVhfSetFeature(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
    )
{
    UNREFERENCED_PARAMETER(VhfOperationContext);
    AppleMtpQueueVhfOperation(
        (PAPPLE_MTP_ENDPOINT)VhfClientContext, VhfOperationHandle,
        HidTransferPacket, AppleMtpVhfSetFeature);
}

VOID
AppleMtpEvtVhfWriteReport(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
    )
{
    UNREFERENCED_PARAMETER(VhfOperationContext);
    AppleMtpQueueVhfOperation(
        (PAPPLE_MTP_ENDPOINT)VhfClientContext, VhfOperationHandle,
        HidTransferPacket, AppleMtpVhfWriteReport);
}

VOID
AppleMtpEvtOperationTimeout(
    WDFTIMER Timer
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(device);
    VHFOPERATIONHANDLE timedOut[APPLE_MTP_HID_ENDPOINT_COUNT] = { NULL };
    ULONGLONG now = AppleMtpQueryInterruptTimePrecise100ns();
    BOOLEAN queueWork = FALSE;
    LONG kblRepeatStep = 0;
    KIRQL oldIrql;
    ULONG index;

    if (InterlockedCompareExchange(&context->Active, 1, 1) == 0)
        return;

    /* VHF reports its child asynchronously.  Keep giving the passive-level
     * work item a chance to bind an unconfigured WinPE child once it exists. */
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (context->Endpoints[index].Vhf != NULL &&
            !context->Endpoints[index].VhfChildSeeded) {
            WdfWorkItemEnqueue(context->EndpointWorkItem);
            break;
        }
    }

    KeAcquireSpinLock(&context->TransportLock, &oldIrql);
    if (context->KblRepeatDir != 0 &&
        now >= context->KblRepeatStart100ns &&
        (now - context->KblRepeatStart100ns) >=
            APPLE_MTP_KBL_REPEAT_DELAY_100NS) {
        kblRepeatStep = context->KblRepeatDir;
    }
    {
        PAPPLE_MTP_ENDPOINT mtEndpoint =
            AppleMtpFindEndpointByKind(context, AppleMtpHidMultiTouch);

        if (mtEndpoint != NULL && mtEndpoint->Vhf != NULL) {
            ULONG telemetrySeq =
                mtEndpoint->PrecisionReportsTranslated +
                context->KeyboardDwtTriggers +
                mtEndpoint->Precision.PalmClassRejections +
                mtEndpoint->Precision.PalmAreaRejections +
                mtEndpoint->Precision.PalmTypingRejections +
                mtEndpoint->Precision.PalmClicksSuppressed +
                (ULONG)mtEndpoint->Precision.MtpTouchStatesDetected +
                context->Haptics.ClicksPlayed +
                context->Haptics.DeepClicksPlayed +
                context->Haptics.ManualTriggersPlayed +
                ((ULONG)context->Haptics.HostModeActive << 8) +
                ((ULONG)context->HapticIntensity << 16) +
                ((ULONG)context->ClickLevel << 24);

            if ((context->TelemetryForcePublish ||
                 context->SettingsPersistPending ||
                 telemetrySeq != context->LastTelemetrySeq) &&
                (context->LastTelemetryPublish100ns == 0ULL ||
                 now < context->LastTelemetryPublish100ns ||
                 (now - context->LastTelemetryPublish100ns) >=
                     APPLE_MTP_HID_TELEMETRY_INTERVAL_100NS)) {
                queueWork = TRUE;
            }
        }
    }
    if (context->ActuatorInitPending &&
        AppleMtpDeadlineExpired(now, context->ActuatorInitDeadline100ns)) {
        context->ActuatorInitPending = FALSE;
        context->ActuatorInitDeadline100ns = 0ULL;
        if (context->ActuatorInitStage == AppleMtpActuatorInitGetPress)
            context->ActuatorInitStage = AppleMtpActuatorInitGetRelease;
        else if (context->ActuatorInitStage == AppleMtpActuatorInitGetRelease)
            context->ActuatorInitStage = AppleMtpActuatorInitSetHostMode;
        else {
            context->Haptics.HostModeActive = 0U;
            context->ActuatorInitStage = AppleMtpActuatorInitDone;
            context->TelemetryForcePublish = TRUE;
        }
        queueWork = TRUE;
    }
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &context->Endpoints[index];

        if (endpoint->BootstrapPendingCommand !=
                AppleMtpBootstrapCommandNone &&
            AppleMtpDeadlineExpired(
                now, endpoint->BootstrapDeadline100ns)) {
            endpoint->BootstrapPendingCommand =
                AppleMtpBootstrapCommandNone;
            endpoint->BootstrapPendingSequence = 0U;
            endpoint->BootstrapPendingReportId = 0U;
            endpoint->BootstrapDeadline100ns = 0U;
            AppleMtpBootstrapFail(&endpoint->Bootstrap);
            queueWork = TRUE;
        }
        if (endpoint->PendingHandle != NULL &&
            AppleMtpDeadlineExpired(now, endpoint->PendingDeadline100ns)) {
            timedOut[index] = endpoint->PendingHandle;
            endpoint->PendingHandle = NULL;
            endpoint->PendingPacket = NULL;
            endpoint->PendingDeadline100ns = 0U;
        }
    }
    if (InterlockedCompareExchange(&context->DisplayOff, 0, 0) != 0 &&
        !AppleMtpAnyDeadlineArmedLocked(context))
        (void)WdfTimerStop(context->OperationTimer, FALSE);
    KeReleaseSpinLock(&context->TransportLock, oldIrql);

    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (timedOut[index] != NULL) {
            (void)VhfAsyncOperationComplete(
                timedOut[index], STATUS_IO_TIMEOUT);
        }
    }
    if (kblRepeatStep != 0 && context->KblWorkItem != NULL) {
        (void)InterlockedAdd(&context->KblPendingDelta, kblRepeatStep);
        WdfWorkItemEnqueue(context->KblWorkItem);
    }
    if (queueWork)
        WdfWorkItemEnqueue(context->EndpointWorkItem);
}

static void
AppleMtpCloseKblTarget(
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    if (Context->KblTarget != NULL) {
        WdfIoTargetClose(Context->KblTarget);
        WdfObjectDelete(Context->KblTarget);
        Context->KblTarget = NULL;
    }
}

static NTSTATUS
AppleMtpEnsureKblTarget(
    PAPPLE_MTP_DEVICE_CONTEXT Context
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
        &kAppleMtpKblInterfaceGuid, NULL, 0U, &symbolicLinks);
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
AppleMtpEvtKblWorkItem(
    WDFWORKITEM WorkItem
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(device);
    LONG delta = InterlockedExchange(&context->KblPendingDelta, 0);
    LONG activity = InterlockedExchange(&context->KblActivityPending, 0);
    APPLE_KBL_BRIGHTNESS kbl;
    WDF_MEMORY_DESCRIPTOR descriptor;
    WDF_REQUEST_SEND_OPTIONS options;
    INT64 nextBrightness;
    UINT32 maxBrightness;
    NTSTATUS status;
    ULONG attempt;

    if ((delta == 0 && activity == 0) ||
        InterlockedCompareExchange(&context->Active, 1, 1) == 0)
        return;

    WDF_REQUEST_SEND_OPTIONS_INIT(
        &options, WDF_REQUEST_SEND_OPTION_SYNCHRONOUS);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
        &options, WDF_REL_TIMEOUT_IN_SEC(1));

    if (activity != 0) {
        /* Best effort: an older backlight driver refuses the code. */
        if (NT_SUCCESS(AppleMtpEnsureKblTarget(context))) {
            status = WdfIoTargetSendIoctlSynchronously(
                context->KblTarget, NULL, IOCTL_APPLE_KBL_ACTIVITY,
                NULL, NULL, &options, NULL);
            if (status == STATUS_INVALID_HANDLE ||
                status == STATUS_DEVICE_REMOVED)
                AppleMtpCloseKblTarget(context);
        }
        if (delta == 0)
            return;
    }

    status = STATUS_DEVICE_NOT_READY;
    for (attempt = 0U; attempt < 2U; attempt++) {
        status = AppleMtpEnsureKblTarget(context);
        if (!NT_SUCCESS(status))
            return;

        RtlZeroMemory(&kbl, sizeof(kbl));
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&descriptor, &kbl, sizeof(kbl));
        status = WdfIoTargetSendIoctlSynchronously(
            context->KblTarget, NULL, IOCTL_APPLE_KBL_GET_BRIGHTNESS,
            NULL, &descriptor, &options, NULL);
        if (NT_SUCCESS(status))
            break;
        AppleMtpCloseKblTarget(context);
    }
    if (!NT_SUCCESS(status))
        return;

    maxBrightness = kbl.MaxBrightness != 0U ? kbl.MaxBrightness : 255U;
    nextBrightness = (INT64)kbl.Brightness +
        (INT64)delta * (INT64)APPLE_MTP_KBL_STEP_SIZE;
    if (nextBrightness < 0)
        nextBrightness = 0;
    else if (nextBrightness > (INT64)maxBrightness)
        nextBrightness = (INT64)maxBrightness;
    if ((UINT32)nextBrightness == kbl.Brightness)
        return;

    kbl.Brightness = (UINT32)nextBrightness;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&descriptor, &kbl, sizeof(kbl));
    status = WdfIoTargetSendIoctlSynchronously(
        context->KblTarget, NULL, IOCTL_APPLE_KBL_SET_BRIGHTNESS,
        &descriptor, NULL, &options, NULL);
    if (!NT_SUCCESS(status)) {
        MTP_LOG(DPFLTR_WARNING_LEVEL,
                "keyboard backlight IOCTL_SET(%u) failed status=0x%08lx\n",
                kbl.Brightness, (ULONG)status);
        AppleMtpCloseKblTarget(context);
    }
}

static NTSTATUS
AppleMtpOpenGpioTarget(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    PAPPLE_MTP_GPIO_INTERFACE GpioInterface
    )
{
    PAPPLE_MTP_GPIO_CONNECTION connection;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_TARGET_OPEN_PARAMS openParams;
    UNICODE_STRING path;
    WCHAR pathBuffer[RESOURCE_HUB_PATH_CHARS];
    uint32_t connectionIndex;
    NTSTATUS status;

    if (!GpioInterface->Requirement.Present)
        return STATUS_SUCCESS;
    if (GpioInterface->Target != NULL)
        return STATUS_SUCCESS;
    if (AppleMtpGpioConnectionIndex(
            &GpioInterface->Requirement, &connectionIndex) !=
            AppleMtpBootstrapSuccess ||
        connectionIndex >= APPLE_MTP_HID_GPIO_CONNECTION_COUNT)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    connection = &Context->GpioConnections[connectionIndex];
    if (!connection->Present)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlZeroMemory(pathBuffer, sizeof(pathBuffer));
    path.Buffer = pathBuffer;
    path.Length = 0;
    path.MaximumLength = sizeof(pathBuffer);
    status = RESOURCE_HUB_CREATE_PATH_FROM_ID(
        &path, connection->IdLowPart, connection->IdHighPart);
    if (!NT_SUCCESS(status))
        return status;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Context->Device;
    status = WdfIoTargetCreate(
        Context->Device, &attributes, &GpioInterface->Target);
    if (!NT_SUCCESS(status))
        return status;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(
        &openParams, &path, GENERIC_READ | GENERIC_WRITE);
    status = WdfIoTargetOpen(GpioInterface->Target, &openParams);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(GpioInterface->Target);
        GpioInterface->Target = NULL;
    }
    return status;
}

static NTSTATUS
AppleMtpWriteGpio(
    WDFIOTARGET Target,
    UCHAR Value
    )
{
    WDF_MEMORY_DESCRIPTOR input;
    WDF_MEMORY_DESCRIPTOR output;
    WDF_REQUEST_SEND_OPTIONS options;

    if (Target == NULL)
        return STATUS_DEVICE_NOT_READY;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&input, &Value, sizeof(Value));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&output, &Value, sizeof(Value));
    WDF_REQUEST_SEND_OPTIONS_INIT(
        &options, WDF_REQUEST_SEND_OPTION_SYNCHRONOUS);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
        &options, WDF_REL_TIMEOUT_IN_SEC(1));
    return WdfIoTargetSendIoctlSynchronously(
        Target, NULL, IOCTL_GPIO_WRITE_PINS, &input, &output, &options,
        NULL);
}

/*
 * One level on a GPIO request's line: through the GpioClx connection, and,
 * when that write fails on the AFE reset line, through AppleSmcGpio's
 * SET_MTP_RESET -- the same fallback the power-method-2 path uses, with the
 * pin chosen by the SMC driver from the board's SMCG _DSD, never here.
 */
static NTSTATUS
AppleMtpWriteRequestedGpio(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    PAPPLE_MTP_GPIO_INTERFACE GpioInterface,
    UCHAR Value
    )
{
    uint32_t connectionIndex;
    NTSTATUS status;
    NTSTATUS smcStatus;

    status = AppleMtpWriteGpio(GpioInterface->Target, Value);
    if (NT_SUCCESS(status))
        return status;
    if (AppleMtpGpioConnectionIndex(&GpioInterface->Requirement,
                                    &connectionIndex) !=
            AppleMtpBootstrapSuccess ||
        connectionIndex != APPLE_MTP_GPIO_CONNECTION_AFE_RESET)
        return status;
    smcStatus = AppleMtpSmcSetMtpReset(Value);
    Context->MtDiagGpioSmcStatus = smcStatus;
    if (!NT_SUCCESS(smcStatus))
        return status;
    Context->MtDiagGpioSmcWrites++;
    return smcStatus;
}

static NTSTATUS
AppleMtpPulseGpio(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    PAPPLE_MTP_GPIO_INTERFACE GpioInterface
    )
{
    LARGE_INTEGER interval;
    NTSTATUS status;
    NTSTATUS releaseStatus;

    /*
     * afe-reset and stm-reset are GPIO_ACTIVE_LOW.  GpioClx's raw
     * IOCTL_GPIO_WRITE_PINS payload carries the physical output level, so
     * assert with 0 and leave the line safely deasserted at 1.
     */
    status = AppleMtpWriteRequestedGpio(Context, GpioInterface, 0U);
    if (!NT_SUCCESS(status))
        return status;
    interval.QuadPart = APPLE_MTP_HID_GPIO_PULSE_100NS;
    (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
    releaseStatus = AppleMtpWriteRequestedGpio(Context, GpioInterface, 1U);
    if (!NT_SUCCESS(releaseStatus)) {
        /* One bounded best-effort deassert before reporting failure. */
        (void)AppleMtpWriteRequestedGpio(Context, GpioInterface, 1U);
        return releaseStatus;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleMtpLoadTrackpadFirmware(
    PAPPLE_MTP_ENDPOINT Endpoint
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = Endpoint->Device;
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK ioStatus;
    FILE_STANDARD_INFORMATION standard;
    LARGE_INTEGER offset;
    HANDLE file = NULL;
    PUCHAR container = NULL;
    size_t payloadLength = 0;
    ULONG containerLength;
    NTSTATUS status;

    if (Endpoint->FirmwarePrepared)
        return STATUS_SUCCESS;
    if (context->FirmwareStaging.Base == NULL ||
        context->FirmwareStaging.Length == 0U ||
        context->FirmwareStaging.DeviceAddress.QuadPart <= 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlInitUnicodeString(&path, context->FirmwarePath);
    InitializeObjectAttributes(
        &attributes, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
        NULL, NULL);
    status = ZwCreateFile(
        &file, GENERIC_READ | SYNCHRONIZE, &attributes, &ioStatus, NULL,
        FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0U);
    if (!NT_SUCCESS(status))
        goto Exit;
    status = ZwQueryInformationFile(
        file, &ioStatus, &standard, sizeof(standard),
        FileStandardInformation);
    if (!NT_SUCCESS(status))
        goto Exit;
    if (standard.EndOfFile.QuadPart <
            (LONGLONG)APPLE_MTP_FIRMWARE_HEADER_SIZE ||
        standard.EndOfFile.QuadPart >
            (LONGLONG)APPLE_MTP_FIRMWARE_MAX_CONTAINER_SIZE) {
        status = STATUS_INVALID_IMAGE_FORMAT;
        goto Exit;
    }
    containerLength = (ULONG)standard.EndOfFile.QuadPart;
    container = (PUCHAR)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, containerLength, APPLE_MTP_HID_POOL_TAG);
    if (container == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Exit;
    }
    offset.QuadPart = 0;
    status = ZwReadFile(
        file, NULL, NULL, NULL, &ioStatus, container, containerLength,
        &offset, NULL);
    if (!NT_SUCCESS(status) || ioStatus.Information != containerLength) {
        if (NT_SUCCESS(status))
            status = STATUS_END_OF_FILE;
        goto Exit;
    }
    if (AppleMtpPrepareFirmwarePayload(
            container, containerLength, Endpoint->Interface,
            context->FirmwareStaging.Base,
            context->FirmwareStaging.Length, &payloadLength) !=
        AppleMtpBootstrapSuccess) {
        status = STATUS_INVALID_IMAGE_FORMAT;
        goto Exit;
    }
    KeMemoryBarrier();
    Endpoint->FirmwareLength = (ULONG)payloadLength;
    Endpoint->FirmwarePrepared = TRUE;
    status = STATUS_SUCCESS;

Exit:
    if (container != NULL)
        ExFreePoolWithTag(container, APPLE_MTP_HID_POOL_TAG);
    if (file != NULL)
        ZwClose(file);
    return status;
}

static void
AppleMtpServicePendingGpio(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    PAPPLE_MTP_GPIO_INTERFACE GpioInterface
    )
{
    PAPPLE_MTP_ENDPOINT endpoint;
    APPLE_MTP_GPIO_EVENT_VIEW event;
    UCHAR wire[APPLE_MTP_HID_GPIO_EVENT_SIZE];
    USHORT wireLength = 0U;
    BOOLEAN pending;
    KIRQL oldIrql;
    NTSTATUS status;

    KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
    pending = GpioInterface->EventPending;
    if (pending) {
        wireLength = GpioInterface->PendingWireLength;
        if (wireLength > sizeof(wire))
            wireLength = sizeof(wire);
        RtlCopyMemory(wire, GpioInterface->PendingWire, wireLength);
        GpioInterface->EventPending = FALSE;
        GpioInterface->PendingWireLength = 0U;
    }
    KeReleaseSpinLock(&Context->TransportLock, oldIrql);
    if (!pending || wireLength < APPLE_MTP_MIN_GPIO_EVENT_SIZE)
        return;

    event.Interface = wire[1];
    event.Gpio = wire[2];
    event.Command = wire[4];
    event.WireData = wire;
    event.WireLength = wireLength;
    status = AppleMtpGpioRequirementMatches(
        &GpioInterface->Requirement, GpioInterface->Interface,
        &event) == AppleMtpBootstrapSuccess ?
        AppleMtpPulseGpio(Context, GpioInterface) :
        STATUS_DEVICE_PROTOCOL_ERROR;
    AppleMtpSendGpioAck(
        Context, &event,
        NT_SUCCESS(status) ? 0U : APPLE_MTP_HID_GPIO_FAILURE);
    if (!NT_SUCCESS(status)) {
        GpioInterface->Invalid = TRUE;
        endpoint = AppleMtpFindEndpointByInterface(
            Context, GpioInterface->Interface);
        if (endpoint != NULL)
            AppleMtpBootstrapFail(&endpoint->Bootstrap);
    }
}

static NTSTATUS
AppleMtpOpenPm2AfeResetTarget(
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    PAPPLE_MTP_GPIO_CONNECTION connection;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_TARGET_OPEN_PARAMS openParams;
    UNICODE_STRING path;
    WCHAR pathBuffer[RESOURCE_HUB_PATH_CHARS];
    NTSTATUS status;

    if (Context->Pm2AfeResetTarget != NULL)
        return STATUS_SUCCESS;
    connection =
        &Context->GpioConnections[APPLE_MTP_GPIO_CONNECTION_AFE_RESET];
    if (!connection->Present)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    RtlZeroMemory(pathBuffer, sizeof(pathBuffer));
    path.Buffer = pathBuffer;
    path.Length = 0;
    path.MaximumLength = sizeof(pathBuffer);
    status = RESOURCE_HUB_CREATE_PATH_FROM_ID(
        &path, connection->IdLowPart, connection->IdHighPart);
    if (!NT_SUCCESS(status))
        return status;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Context->Device;
    status = WdfIoTargetCreate(
        Context->Device, &attributes, &Context->Pm2AfeResetTarget);
    if (!NT_SUCCESS(status))
        return status;
    /*
     * Read+write, as in the documented GpioClx output-pin pattern.  J815
     * boot 27: a GENERIC_WRITE-only handle opened, but GpioClx failed every
     * IOCTL_GPIO_WRITE_PINS on it with STATUS_ACCESS_DENIED without ever
     * calling the controller's ConnectIoPins (SMC GPIO ConnectCalls 0).
     */
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(
        &openParams, &path, GENERIC_READ | GENERIC_WRITE);
    status = WdfIoTargetOpen(Context->Pm2AfeResetTarget, &openParams);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(Context->Pm2AfeResetTarget);
        Context->Pm2AfeResetTarget = NULL;
    }
    return status;
}

static NTSTATUS
AppleMtpPrepareEndpointResources(
    PAPPLE_MTP_ENDPOINT Endpoint
    )
{
    PAPPLE_MTP_GPIO_INTERFACE gpioInterface =
        &Endpoint->Device->GpioInterfaces[Endpoint->Interface];
    NTSTATUS gpioStatus = STATUS_SUCCESS;
    NTSTATUS firmwareStatus = STATUS_SUCCESS;
    APPLE_MTP_BOOTSTRAP_STATUS status;

    if (Endpoint->Bootstrap.Gpio.Present) {
        if (!gpioInterface->Present || gpioInterface->Invalid)
            gpioStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        else
            gpioStatus = AppleMtpOpenGpioTarget(
                Endpoint->Device, gpioInterface);
    } else if (Endpoint->Kind == AppleMtpHidMultiTouch &&
               Endpoint->Device->GpioConnections[
                   APPLE_MTP_GPIO_CONNECTION_AFE_RESET].Present) {
        /* Soft-fail: record status but never disable keyboard/MTP if SMC GPIO
         * is momentarily unavailable. */
        Endpoint->Device->MtDiagGpioStatus =
            AppleMtpOpenPm2AfeResetTarget(Endpoint->Device);
    }
    if (Endpoint->Bootstrap.RequiresFirmware) {
        firmwareStatus = AppleMtpLoadTrackpadFirmware(Endpoint);
        Endpoint->Device->MtDiagFwStatus = firmwareStatus;
    }
    status = AppleMtpBootstrapResourcesReady(
        &Endpoint->Bootstrap, NT_SUCCESS(gpioStatus),
        NT_SUCCESS(firmwareStatus));
    if (status == AppleMtpBootstrapSuccess)
        return STATUS_SUCCESS;
    return !NT_SUCCESS(gpioStatus) ? gpioStatus : firmwareStatus;
}

/*
 * Bind a VHF child in Windows Setup's WinPE, which matches hidvhf.inf but does
 * not actually install it.  The full child instance path cannot be known in
 * advance because PnP prefixes VhfInstanceId with a parent-derived hash, so
 * enumerate the VHF children and match the stable suffix supplied to VHF.
 *
 * A normal Windows install already gives the child a Service value.  That is
 * treated as authoritative and left untouched.
 */
_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN
AppleMtpSeedVhfChildDevnode(
    PAPPLE_MTP_ENDPOINT Endpoint
    )
{
    static const WCHAR childEnumPath[] =
        L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Enum\\VHF\\"
        L"HID_DEVICE_SYSTEM_VHF";
    static const WCHAR serviceValue[] = APPLE_MTP_HID_VHF_CHILD_SERVICE;
    static const WCHAR classGuidValue[] = APPLE_MTP_HID_HID_CLASS_GUID;
    DECLSPEC_ALIGN(8) UCHAR nameBuffer[512];
    DECLSPEC_ALIGN(8) UCHAR valueBuffer[128];
    UNICODE_STRING path;
    UNICODE_STRING suffix;
    OBJECT_ATTRIBUTES attributes;
    HANDLE parentKey = NULL;
    BOOLEAN seeded = FALSE;
    ULONG subkeyIndex;
    NTSTATUS status;

    RtlInitUnicodeString(&suffix, Endpoint->VhfInstanceId);
    if (suffix.Length == 0U)
        return FALSE;

    RtlInitUnicodeString(&path, childEnumPath);
    InitializeObjectAttributes(
        &attributes, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL,
        NULL);
    status = ZwOpenKey(&parentKey, KEY_READ, &attributes);
    if (!NT_SUCCESS(status))
        return FALSE;

    for (subkeyIndex = 0U; ; subkeyIndex++) {
        PKEY_BASIC_INFORMATION basic = (PKEY_BASIC_INFORMATION)nameBuffer;
        PKEY_VALUE_PARTIAL_INFORMATION partial =
            (PKEY_VALUE_PARTIAL_INFORMATION)valueBuffer;
        UNICODE_STRING childName;
        UNICODE_STRING childSuffix;
        UNICODE_STRING valueName;
        OBJECT_ATTRIBUTES childAttributes;
        HANDLE childKey = NULL;
        ULONG resultLength = 0U;
        ULONG configFlags = 0U;

        status = ZwEnumerateKey(
            parentKey, subkeyIndex, KeyBasicInformation, nameBuffer,
            sizeof(nameBuffer), &resultLength);
        if (!NT_SUCCESS(status))
            break;
        if (basic->NameLength < suffix.Length)
            continue;

        childSuffix.Buffer = &basic->Name[
            (basic->NameLength - suffix.Length) / sizeof(WCHAR)];
        childSuffix.Length = suffix.Length;
        childSuffix.MaximumLength = suffix.Length;
        if (RtlCompareUnicodeString(&childSuffix, &suffix, TRUE) != 0)
            continue;

        childName.Buffer = basic->Name;
        childName.Length = (USHORT)basic->NameLength;
        childName.MaximumLength = childName.Length;
        InitializeObjectAttributes(
            &childAttributes, &childName,
            OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, parentKey, NULL);
        status = ZwOpenKey(
            &childKey, KEY_QUERY_VALUE | KEY_SET_VALUE, &childAttributes);
        if (!NT_SUCCESS(status))
            continue;

        RtlInitUnicodeString(&valueName, L"Service");
        if (NT_SUCCESS(ZwQueryValueKey(
                childKey, &valueName, KeyValuePartialInformation,
                valueBuffer, sizeof(valueBuffer), &resultLength)) &&
            partial->Type == REG_SZ && partial->DataLength > sizeof(WCHAR)) {
            Endpoint->VhfChildSeeded = TRUE;
            ZwClose(childKey);
            break;
        }

        status = ZwSetValueKey(
            childKey, &valueName, 0U, REG_SZ, (PVOID)serviceValue,
            (ULONG)sizeof(serviceValue));
        if (NT_SUCCESS(status)) {
            RtlInitUnicodeString(&valueName, L"ClassGUID");
            status = ZwSetValueKey(
                childKey, &valueName, 0U, REG_SZ, (PVOID)classGuidValue,
                (ULONG)sizeof(classGuidValue));
        }
        if (NT_SUCCESS(status)) {
            RtlInitUnicodeString(&valueName, L"ConfigFlags");
            status = ZwSetValueKey(
                childKey, &valueName, 0U, REG_DWORD, &configFlags,
                (ULONG)sizeof(configFlags));
        }
        if (NT_SUCCESS(status)) {
            Endpoint->VhfChildSeeded = TRUE;
            seeded = TRUE;
        }
        ZwClose(childKey);
        break;
    }

    ZwClose(parentKey);
    return seeded;
}

static void
AppleMtpWriteStatusUlong(
    WDFKEY Key,
    PCWSTR Name,
    ULONG Value
    )
{
    UNICODE_STRING valueName;

    RtlInitUnicodeString(&valueName, Name);
    (void)WdfRegistryAssignULong(Key, &valueName, Value);
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
AppleMtpStepActuatorInit(
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    PAPPLE_MTP_ENDPOINT actuator;
    KIRQL oldIrql;
    APPLE_MTP_STATUS mtpStatus = AppleMtpInvalidArgument;
    NTSTATUS status = STATUS_SUCCESS;
    size_t packetLength = 0;
    UCHAR sequence;
    UCHAR reportId = 0U;
    APPLE_MTP_REQUEST_TYPE reqType = AppleMtpGetReport;
    UCHAR hostModeCmd[2] = { APPLE_TAPTIC_REPORT_MODE, 1U };

    KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
    if (InterlockedCompareExchange(&Context->Active, 1, 1) == 0 ||
        Context->ActuatorInitPending ||
        Context->ActuatorInitStage == AppleMtpActuatorInitDone) {
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        return;
    }
    actuator = AppleMtpFindEndpointByKind(Context, AppleMtpHidActuator);
    if (actuator == NULL || actuator->Vhf == NULL ||
        actuator->Bootstrap.State != AppleMtpBootstrapReady) {
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        return;
    }
    if (Context->ActuatorInitStage == AppleMtpActuatorInitIdle)
        Context->ActuatorInitStage = AppleMtpActuatorInitGetPress;

    sequence = Context->TxSequence[actuator->Interface]++;
    if (Context->ActuatorInitStage == AppleMtpActuatorInitGetPress) {
        reportId = APPLE_TAPTIC_PRESS_WAVEFORM;
        reqType = AppleMtpGetReport;
        mtpStatus = AppleMtpBuildGetReportPacket(
            sequence, actuator->Interface, AppleMtpFeatureReport,
            reportId, Context->TxPacket, sizeof(Context->TxPacket),
            &packetLength);
    } else if (Context->ActuatorInitStage == AppleMtpActuatorInitGetRelease) {
        reportId = APPLE_TAPTIC_RELEASE_WAVEFORM;
        reqType = AppleMtpGetReport;
        mtpStatus = AppleMtpBuildGetReportPacket(
            sequence, actuator->Interface, AppleMtpFeatureReport,
            reportId, Context->TxPacket, sizeof(Context->TxPacket),
            &packetLength);
    } else if (Context->ActuatorInitStage == AppleMtpActuatorInitSetHostMode) {
        reportId = APPLE_TAPTIC_REPORT_MODE;
        reqType = AppleMtpSetReport;
        mtpStatus = AppleMtpBuildSetReportPacket(
            sequence, actuator->Interface, AppleMtpFeatureReport,
            hostModeCmd, sizeof(hostModeCmd), Context->TxPacket,
            sizeof(Context->TxPacket), &packetLength);
    }
    status = AppleMtpStatusToNtStatus(mtpStatus);
    if (NT_SUCCESS(status)) {
        status = AppleMtpTransmitLocked(
            Context, Context->TxPacket, packetLength);
    }
    if (NT_SUCCESS(status)) {
        Context->ActuatorInitPending = TRUE;
        Context->ActuatorInitSequence = sequence;
        Context->ActuatorInitReportId = reportId;
        Context->ActuatorInitRequestType = reqType;
        Context->ActuatorInitDeadline100ns =
            AppleMtpQueryInterruptTimePrecise100ns() +
            APPLE_MTP_HID_ACTUATOR_INIT_TIMEOUT_100NS;
        AppleMtpWatchdogArmLocked(Context);
    }
    KeReleaseSpinLock(&Context->TransportLock, oldIrql);
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
AppleMtpPersistSettings(
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    WDFKEY paramsKey = NULL;
    KIRQL oldIrql;
    BOOLEAN persist = FALSE;
    ULONG hapticEnabled = 0U;
    ULONG hapticIntensity = 0U;
    ULONG clickLevel = 0U;
    ULONG silentClick = 0U;
    ULONG forceClick = 0U;
    ULONG tapToClick = 0U;
    ULONG palmEnabled = 0U;
    ULONG palmDelay = 0U;
    ULONG palmEdge = 0U;
    ULONG fnMode = 0U;

    KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
    if (Context->SettingsPersistPending) {
        persist = TRUE;
        Context->SettingsPersistPending = FALSE;
        hapticEnabled = Context->HapticFeedbackEnabled ? 1U : 0U;
        hapticIntensity = Context->HapticIntensity;
        clickLevel = Context->ClickLevel;
        silentClick = Context->SilentClick ? 1U : 0U;
        forceClick = Context->ForceClickEnabled ? 1U : 0U;
        tapToClick = Context->TapToClickFallback ? 1U : 0U;
        palmEnabled = Context->PalmRejectionEnabled ? 1U : 0U;
        palmDelay = Context->PalmTypingDelayMs;
        palmEdge = Context->PalmEdgeZonePercent;
        fnMode = Context->FnMode;
    }
    KeReleaseSpinLock(&Context->TransportLock, oldIrql);

    if (!persist)
        return;

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfDeviceGetDriver(Context->Device), KEY_READ | KEY_WRITE,
            WDF_NO_OBJECT_ATTRIBUTES, &paramsKey)))
        return;

    AppleMtpWriteStatusUlong(paramsKey, L"HapticFeedbackEnabled", hapticEnabled);
    AppleMtpWriteStatusUlong(paramsKey, L"HapticIntensity", hapticIntensity);
    AppleMtpWriteStatusUlong(paramsKey, L"ClickLevel", clickLevel);
    AppleMtpWriteStatusUlong(paramsKey, L"SilentClick", silentClick);
    AppleMtpWriteStatusUlong(paramsKey, L"ForceClickEnabled", forceClick);
    AppleMtpWriteStatusUlong(paramsKey, L"TapToClickFallback", tapToClick);
    AppleMtpWriteStatusUlong(paramsKey, L"PalmRejectionEnabled", palmEnabled);
    AppleMtpWriteStatusUlong(paramsKey, L"PalmTypingDelayMs", palmDelay);
    AppleMtpWriteStatusUlong(paramsKey, L"PalmEdgeZonePercent", palmEdge);
    AppleMtpWriteStatusUlong(paramsKey, L"FnMode", fnMode);
    WdfRegistryClose(paramsKey);
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
AppleMtpPublishTelemetry(
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    PAPPLE_MTP_ENDPOINT mtEndpoint;
    PAPPLE_MTP_ENDPOINT actEndpoint;
    WDFKEY paramsKey = NULL;
    WDFKEY statusKey = NULL;
    UNICODE_STRING subkeyName;
    KIRQL oldIrql;
    ULONGLONG now = AppleMtpQueryInterruptTimePrecise100ns();
    ULONG seq = 0U;
    ULONG widthMm = 0U;
    ULONG heightMm = 0U;
    ULONG rawMinX = 0U;
    ULONG rawMaxX = 0U;
    ULONG rawMinY = 0U;
    ULONG rawMaxY = 0U;
    ULONG reportsTranslated = 0U;
    ULONG dwtTriggers = 0U;
    ULONG classRejections = 0U;
    ULONG areaRejections = 0U;
    ULONG typingRejections = 0U;
    ULONG clicksSuppressed = 0U;
    ULONG touchStatesDetected = 0U;
    ULONG actuatorReady = 0U;
    ULONG hostHapticActive = 0U;
    ULONG factoryPressStrength = 0U;
    ULONG factoryReleaseStrength = 0U;
    ULONG factoryPressLen = 0U;
    ULONG factoryReleaseLen = 0U;
    ULONG hapticClicksPlayed = 0U;
    ULONG deepClicksPlayed = 0U;
    ULONG manualTriggersPlayed = 0U;
    ULONG hapticEnabled = 0U;
    ULONG hapticIntensity = 0U;
    ULONG clickLevel = 0U;
    ULONG silentClick = 0U;
    ULONG forceClick = 0U;
    BOOLEAN publish = FALSE;

    KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
    mtEndpoint = AppleMtpFindEndpointByKind(Context, AppleMtpHidMultiTouch);
    actEndpoint = AppleMtpFindEndpointByKind(Context, AppleMtpHidActuator);
    if (mtEndpoint != NULL && mtEndpoint->Vhf != NULL) {
        seq = mtEndpoint->PrecisionReportsTranslated +
              Context->KeyboardDwtTriggers +
              mtEndpoint->Precision.PalmClassRejections +
              mtEndpoint->Precision.PalmAreaRejections +
              mtEndpoint->Precision.PalmTypingRejections +
              mtEndpoint->Precision.PalmClicksSuppressed +
              (ULONG)mtEndpoint->Precision.MtpTouchStatesDetected +
              Context->Haptics.ClicksPlayed +
              Context->Haptics.DeepClicksPlayed +
              Context->Haptics.ManualTriggersPlayed +
              ((ULONG)Context->Haptics.HostModeActive << 8) +
              ((ULONG)Context->HapticIntensity << 16) +
              ((ULONG)Context->ClickLevel << 24);
        if (Context->TelemetryForcePublish || seq != Context->LastTelemetrySeq) {
            publish = TRUE;
            Context->TelemetryForcePublish = FALSE;
            Context->LastTelemetrySeq = seq;
            Context->LastTelemetryPublish100ns = now;
            widthMm = mtEndpoint->Precision.WidthHundredthsMm;
            heightMm = mtEndpoint->Precision.HeightHundredthsMm;
            rawMinX = (ULONG)(LONG)mtEndpoint->Precision.RawMinX;
            rawMaxX = (ULONG)(LONG)mtEndpoint->Precision.RawMaxX;
            rawMinY = (ULONG)(LONG)mtEndpoint->Precision.RawMinY;
            rawMaxY = (ULONG)(LONG)mtEndpoint->Precision.RawMaxY;
            reportsTranslated = mtEndpoint->PrecisionReportsTranslated;
            dwtTriggers = Context->KeyboardDwtTriggers;
            classRejections = mtEndpoint->Precision.PalmClassRejections;
            areaRejections = mtEndpoint->Precision.PalmAreaRejections;
            typingRejections = mtEndpoint->Precision.PalmTypingRejections;
            clicksSuppressed = mtEndpoint->Precision.PalmClicksSuppressed;
            touchStatesDetected =
                (ULONG)mtEndpoint->Precision.MtpTouchStatesDetected;
            actuatorReady = (actEndpoint != NULL && actEndpoint->Vhf != NULL) ?
                1U : 0U;
            hostHapticActive = Context->Haptics.HostModeActive ? 1U : 0U;
            factoryPressLen = (ULONG)Context->Haptics.PressBodyLength;
            factoryReleaseLen = (ULONG)Context->Haptics.ReleaseBodyLength;
            factoryPressStrength = factoryPressLen >= 3U ?
                Context->Haptics.PressBody[1] : 0U;
            factoryReleaseStrength = factoryReleaseLen >= 3U ?
                Context->Haptics.ReleaseBody[1] : 0U;
            hapticClicksPlayed = Context->Haptics.ClicksPlayed;
            deepClicksPlayed = Context->Haptics.DeepClicksPlayed;
            manualTriggersPlayed = Context->Haptics.ManualTriggersPlayed;
            hapticEnabled = Context->HapticFeedbackEnabled ? 1U : 0U;
            hapticIntensity = Context->HapticIntensity;
            clickLevel = Context->ClickLevel;
            silentClick = Context->SilentClick ? 1U : 0U;
            forceClick = Context->ForceClickEnabled ? 1U : 0U;
        }
    }
    KeReleaseSpinLock(&Context->TransportLock, oldIrql);

    if (!publish)
        return;

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfDeviceGetDriver(Context->Device), KEY_READ | KEY_WRITE,
            WDF_NO_OBJECT_ATTRIBUTES, &paramsKey)))
        return;

    RtlInitUnicodeString(&subkeyName, L"Status");
    if (NT_SUCCESS(WdfRegistryCreateKey(
            paramsKey, &subkeyName, KEY_WRITE, REG_OPTION_VOLATILE, NULL,
            WDF_NO_OBJECT_ATTRIBUTES, &statusKey))) {
        AppleMtpWriteStatusUlong(
            statusKey, L"DriverVersion", APPLE_MTP_HID_TELEMETRY_VERSION);
        AppleMtpWriteStatusUlong(
            statusKey, L"TrackpadMouseMode",
            Context->TrackpadMouseMode ? 1U : 0U);
        AppleMtpWriteStatusUlong(
            statusKey, L"PalmRejectionEnabled",
            Context->PalmRejectionEnabled ? 1U : 0U);
        AppleMtpWriteStatusUlong(
            statusKey, L"PalmClassToolMajor", Context->PalmClassToolMajor);
        AppleMtpWriteStatusUlong(
            statusKey, L"PalmLargeToolMajor", Context->PalmLargeToolMajor);
        AppleMtpWriteStatusUlong(
            statusKey, L"PalmTouchMajor", Context->PalmTouchMajor);
        AppleMtpWriteStatusUlong(
            statusKey, L"PalmTypingDelayMs", Context->PalmTypingDelayMs);
        AppleMtpWriteStatusUlong(
            statusKey, L"PalmEdgeZonePercent", Context->PalmEdgeZonePercent);
        AppleMtpWriteStatusUlong(
            statusKey, L"SensorWidthHundredthsMm", widthMm);
        AppleMtpWriteStatusUlong(
            statusKey, L"SensorHeightHundredthsMm", heightMm);
        AppleMtpWriteStatusUlong(statusKey, L"RawMinX", rawMinX);
        AppleMtpWriteStatusUlong(statusKey, L"RawMaxX", rawMaxX);
        AppleMtpWriteStatusUlong(statusKey, L"RawMinY", rawMinY);
        AppleMtpWriteStatusUlong(statusKey, L"RawMaxY", rawMaxY);
        AppleMtpWriteStatusUlong(
            statusKey, L"MtpTouchStatesDetected", touchStatesDetected);
        AppleMtpWriteStatusUlong(
            statusKey, L"PrecisionReportsTranslated", reportsTranslated);
        AppleMtpWriteStatusUlong(
            statusKey, L"KeyboardDwtTriggers", dwtTriggers);
        AppleMtpWriteStatusUlong(
            statusKey, L"PalmClassRejections", classRejections);
        AppleMtpWriteStatusUlong(
            statusKey, L"PalmAreaRejections", areaRejections);
        AppleMtpWriteStatusUlong(
            statusKey, L"PalmTypingRejections", typingRejections);
        AppleMtpWriteStatusUlong(
            statusKey, L"PalmClicksSuppressed", clicksSuppressed);
        AppleMtpWriteStatusUlong(statusKey, L"HapticEnabled", hapticEnabled);
        AppleMtpWriteStatusUlong(statusKey, L"HapticIntensity", hapticIntensity);
        AppleMtpWriteStatusUlong(statusKey, L"ClickLevel", clickLevel);
        AppleMtpWriteStatusUlong(statusKey, L"SilentClick", silentClick);
        AppleMtpWriteStatusUlong(statusKey, L"ForceClickEnabled", forceClick);
        AppleMtpWriteStatusUlong(statusKey, L"ActuatorReady", actuatorReady);
        AppleMtpWriteStatusUlong(
            statusKey, L"HostHapticActive", hostHapticActive);
        AppleMtpWriteStatusUlong(
            statusKey, L"FactoryPressStrength", factoryPressStrength);
        AppleMtpWriteStatusUlong(
            statusKey, L"FactoryReleaseStrength", factoryReleaseStrength);
        AppleMtpWriteStatusUlong(statusKey, L"FactoryPressLen", factoryPressLen);
        AppleMtpWriteStatusUlong(
            statusKey, L"FactoryReleaseLen", factoryReleaseLen);
        AppleMtpWriteStatusUlong(
            statusKey, L"HapticClicksPlayed", hapticClicksPlayed);
        AppleMtpWriteStatusUlong(
            statusKey, L"DeepClicksPlayed", deepClicksPlayed);
        AppleMtpWriteStatusUlong(
            statusKey, L"ManualTriggersPlayed", manualTriggersPlayed);
        WdfRegistryClose(statusKey);
    }
    WdfRegistryClose(paramsKey);
}

static void
AppleMtpPublishMtDiag(
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    PAPPLE_MTP_ENDPOINT mtEndpoint;
    WDFKEY paramsKey = NULL;
    WDFKEY diagKey = NULL;
    UNICODE_STRING subkeyName;
    KIRQL oldIrql;
    ULONG state = 0U;
    ULONG powerMethod = 0U;
    ULONG readyObserved = 0U;
    ULONG fwLen = 0U;
    ULONG vhfCreated = 0U;
    ULONG gpioPresent = 0U;
    ULONG gpioOpen = 0U;
    ULONG reportsTranslated = 0U;
    ULONG fingerprint;

    KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
    mtEndpoint = AppleMtpFindEndpointByKind(Context, AppleMtpHidMultiTouch);
    gpioPresent = Context->GpioConnections[
        APPLE_MTP_GPIO_CONNECTION_AFE_RESET].Present ? 1U : 0U;
    gpioOpen = Context->Pm2AfeResetTarget != NULL ? 1U : 0U;
    if (mtEndpoint != NULL) {
        state = (ULONG)mtEndpoint->Bootstrap.State;
        powerMethod = (ULONG)mtEndpoint->Bootstrap.PowerMethod;
        readyObserved = mtEndpoint->Bootstrap.ReadyObserved ? 1U : 0U;
        fwLen = mtEndpoint->FirmwareLength;
        vhfCreated = mtEndpoint->Vhf != NULL ? 1U : 0U;
        reportsTranslated = mtEndpoint->PrecisionReportsTranslated;
    }
    fingerprint = (state & 0xFFU) | ((powerMethod & 0xFU) << 8) |
                  ((readyObserved & 1U) << 12) | ((vhfCreated & 1U) << 13) |
                  ((gpioPresent & 1U) << 14) | ((gpioOpen & 1U) << 15) |
                  ((Context->MtDiagGpioWrites & 0xFFU) << 16) |
                  ((Context->MtDiagLastCmd & 0xFFU) << 24);
    if (fingerprint == Context->MtDiagLastState) {
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        return;
    }
    Context->MtDiagLastState = fingerprint;
    KeReleaseSpinLock(&Context->TransportLock, oldIrql);

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfDeviceGetDriver(Context->Device), KEY_READ | KEY_WRITE,
            WDF_NO_OBJECT_ATTRIBUTES, &paramsKey)))
        return;

    RtlInitUnicodeString(&subkeyName, L"MtDiag");
    if (NT_SUCCESS(WdfRegistryCreateKey(
            paramsKey, &subkeyName, KEY_WRITE, REG_OPTION_NON_VOLATILE, NULL,
            WDF_NO_OBJECT_ATTRIBUTES, &diagKey))) {
        AppleMtpWriteStatusUlong(diagKey, L"DriverVersion",
                                 APPLE_MTP_HID_TELEMETRY_VERSION);
        AppleMtpWriteStatusUlong(diagKey, L"State", state);
        AppleMtpWriteStatusUlong(diagKey, L"PowerMethod", powerMethod);
        AppleMtpWriteStatusUlong(diagKey, L"ReadyObserved", readyObserved);
        AppleMtpWriteStatusUlong(diagKey, L"GpioPresent", gpioPresent);
        AppleMtpWriteStatusUlong(diagKey, L"GpioOpen", gpioOpen);
        AppleMtpWriteStatusUlong(diagKey, L"GpioStatus",
                                 (ULONG)Context->MtDiagGpioStatus);
        AppleMtpWriteStatusUlong(diagKey, L"GpioWrites",
                                 Context->MtDiagGpioWrites);
        AppleMtpWriteStatusUlong(diagKey, L"GpioSmcWrites",
                                 Context->MtDiagGpioSmcWrites);
        AppleMtpWriteStatusUlong(diagKey, L"GpioSmcStatus",
                                 (ULONG)Context->MtDiagGpioSmcStatus);
        AppleMtpWriteStatusUlong(diagKey, L"FwStatus",
                                 (ULONG)Context->MtDiagFwStatus);
        AppleMtpWriteStatusUlong(diagKey, L"FwLen", fwLen);
        AppleMtpWriteStatusUlong(diagKey, L"LastCmd", Context->MtDiagLastCmd);
        AppleMtpWriteStatusUlong(diagKey, L"LastCmdStatus",
                                 (ULONG)Context->MtDiagLastCmdStatus);
        AppleMtpWriteStatusUlong(diagKey, L"VhfCreated", vhfCreated);
        AppleMtpWriteStatusUlong(diagKey, L"VhfStatus",
                                 (ULONG)Context->MtDiagVhfStatus);
        AppleMtpWriteStatusUlong(diagKey, L"ReportsTranslated",
                                 reportsTranslated);
        WdfRegistryClose(diagKey);
    }
    WdfRegistryClose(paramsKey);
}

VOID
AppleMtpEvtEndpointWorkItem(
    WDFWORKITEM WorkItem
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(device);
    ULONG index;

    if (InterlockedCompareExchange(&context->PrebootReplaying, 0, 0) != 0 ||
        InterlockedCompareExchange(&context->Active, 1, 1) == 0)
        return;

    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &context->Endpoints[index];

        if (endpoint->Vhf == NULL || endpoint->VhfChildSeeded)
            continue;
        if (AppleMtpSeedVhfChildDevnode(endpoint)) {
            /* PnP only selected a function driver when the child was first
             * reported.  Delete and recreate it once so the seeded binding is
             * applied to the same stable instance ID. */
            context->VhfChildrenSeeded++;
            VhfDelete(endpoint->Vhf, TRUE);
            endpoint->Vhf = NULL;
            InterlockedExchange(&endpoint->VhfCreateStarted, 0);
            MTP_LOG(DPFLTR_INFO_LEVEL,
                    "interface=%u kind=%u bound WinPE VHF child\n",
                    endpoint->Interface, endpoint->Kind);
        }
    }

    for (index = 1U; index < APPLE_MTP_MAX_INTERFACES; index++) {
        PAPPLE_MTP_GPIO_INTERFACE gpioInterface =
            &context->GpioInterfaces[index];

        if (!gpioInterface->Present || gpioInterface->Invalid ||
            !gpioInterface->Requirement.Present)
            continue;
        if (gpioInterface->Target == NULL)
            (void)AppleMtpOpenGpioTarget(context, gpioInterface);
        AppleMtpServicePendingGpio(context, gpioInterface);
    }

    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &context->Endpoints[index];
        APPLE_MTP_BOOTSTRAP_COMMAND command;
        VHF_CONFIG config;
        NTSTATUS status;

        if (!endpoint->Present || !endpoint->DescriptorComplete)
            continue;

        /*
         * Upstream enables STM first and defers every HID interface until
         * STM reports READY.  STM supplies global device identity and is the
         * firmware's ordering barrier even though Windows does not expose it
         * as a VHF child.
         */
        if (endpoint->Kind != AppleMtpHidControl &&
            InterlockedCompareExchange(&context->StmReady, 0, 0) == 0)
            continue;

        if (endpoint->Bootstrap.State ==
            AppleMtpBootstrapNeedResources) {
            status = AppleMtpPrepareEndpointResources(endpoint);
            if (!NT_SUCCESS(status)) {
                endpoint->CreatePending = FALSE;
                MTP_LOG(DPFLTR_ERROR_LEVEL,
                        "interface=%u resources status=%08lx; endpoint disabled\n",
                        endpoint->Interface, status);
                continue;
            }
        }

        if (endpoint->Bootstrap.State == AppleMtpBootstrapFailed) {
            endpoint->CreatePending = FALSE;
            continue;
        }

        command = AppleMtpBootstrapNextCommand(&endpoint->Bootstrap);
        if (command != AppleMtpBootstrapCommandNone) {
            status = AppleMtpSendBootstrapCommand(endpoint, command);
            if (status == STATUS_DEVICE_BUSY)
                continue;
            if (endpoint->Kind == AppleMtpHidMultiTouch) {
                context->MtDiagLastCmd = (ULONG)command;
                context->MtDiagLastCmdStatus = (ULONG)status;
            }
            if (!NT_SUCCESS(status)) {
                AppleMtpBootstrapFail(&endpoint->Bootstrap);
                endpoint->CreatePending = FALSE;
            }
            MTP_LOG(NT_SUCCESS(status) ?
                        DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                    "interface=%u bootstrap-command=%u status=%08lx\n",
                    endpoint->Interface, command, status);
            AppleMtpPublishMtDiag(context);
            /* One COMM transaction per pass. Its ACK queues the next pass. */
            return;
        }
        if (endpoint->Bootstrap.State != AppleMtpBootstrapReady ||
            endpoint->Vhf != NULL)
            continue;

        if (endpoint->Kind == AppleMtpHidControl) {
            if (endpoint->Ready && InterlockedCompareExchange(
                    &context->StmReady, 1, 0) == 0) {
                WdfWorkItemEnqueue(context->EndpointWorkItem);
            }
            continue;
        }

        if (endpoint->Kind == AppleMtpHidMultiTouch &&
            !endpoint->PrecisionDimensionsComplete) {
            if (endpoint->PrecisionDimensionsPending)
                continue;
            status = AppleMtpSendPrecisionDimensionsQuery(endpoint);
            if (status == STATUS_DEVICE_BUSY)
                continue;
            if (NT_SUCCESS(status)) {
                MTP_LOG(DPFLTR_INFO_LEVEL,
                        "interface=%u requested sensor dimensions\n",
                        endpoint->Interface);
                return;
            }
            endpoint->PrecisionDimensionsComplete = TRUE;
            MTP_LOG(DPFLTR_ERROR_LEVEL,
                    "interface=%u sensor dimension query status=%08lx; using fallback\n",
                    endpoint->Interface, status);
        }

        if (endpoint->Kind == AppleMtpHidMultiTouch &&
            context->TrackpadMouseMode) {
            NT_ASSERT(AppleTrackpadMouseDescriptorLength <=
                      sizeof(endpoint->Descriptor));
            RtlCopyMemory(endpoint->Descriptor, AppleTrackpadMouseDescriptor,
                          AppleTrackpadMouseDescriptorLength);
            endpoint->DescriptorLength =
                (USHORT)AppleTrackpadMouseDescriptorLength;
        } else if (endpoint->Kind == AppleMtpHidMultiTouch) {
            size_t precisionDescriptorLength;

            if (AppleTrackpadPrecisionBuildDescriptor(
                    &endpoint->Precision, endpoint->Descriptor,
                    sizeof(endpoint->Descriptor),
                    &precisionDescriptorLength) !=
                AppleTrackpadPrecisionSuccess ||
                precisionDescriptorLength > UINT16_MAX) {
                AppleMtpBootstrapFail(&endpoint->Bootstrap);
                endpoint->CreatePending = FALSE;
                continue;
            }
            endpoint->DescriptorLength =
                (USHORT)precisionDescriptorLength;
        }

        endpoint->CreatePending = FALSE;
        /*
         * VhfCreate reports its PDO asynchronously.  Never ask VHF to
         * create the same endpoint again during one prepare/release cycle,
         * even if another queued work-item pass runs before PnP settles or
         * a failed start leaves the handle unavailable.  Retrying a
         * half-created PDO with the same instance ID bugchecks PnP with
         * 0xCA/1 instead of producing a recoverable endpoint failure.
         */
        if (InterlockedCompareExchange(
                &endpoint->VhfCreateStarted, 1, 0) != 0) {
            MTP_LOG(DPFLTR_ERROR_LEVEL,
                    "interface=%u kind=%u duplicate VHF create suppressed\n",
                    endpoint->Interface, endpoint->Kind);
            continue;
        }
        VHF_CONFIG_INIT(
            &config, WdfDeviceWdmGetDeviceObject(context->Device),
            endpoint->DescriptorLength, endpoint->Descriptor);
        config.VhfClientContext = endpoint;
        /* VHF's byte count includes the terminating UTF-16 NUL. */
        config.InstanceIDLength = (USHORT)sizeof(endpoint->VhfInstanceId);
        config.InstanceID = endpoint->VhfInstanceId;
        config.EvtVhfAsyncOperationGetFeature = AppleMtpEvtVhfGetFeature;
        config.EvtVhfAsyncOperationSetFeature = AppleMtpEvtVhfSetFeature;
        config.EvtVhfAsyncOperationWriteReport = AppleMtpEvtVhfWriteReport;
        status = VhfCreate(&config, &endpoint->Vhf);
        if (NT_SUCCESS(status))
            status = VhfStart(endpoint->Vhf);
        if (!NT_SUCCESS(status) && endpoint->Vhf != NULL) {
            VhfDelete(endpoint->Vhf, TRUE);
            endpoint->Vhf = NULL;
        }
        MTP_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                "interface=%u kind=%u descriptor=%u vhf=%08lx\n",
                endpoint->Interface, endpoint->Kind,
                endpoint->DescriptorLength, status);
        if (endpoint->Kind == AppleMtpHidMultiTouch) {
            context->MtDiagVhfStatus = status;
        }
        if (NT_SUCCESS(status) &&
            (endpoint->Kind == AppleMtpHidMultiTouch ||
             endpoint->Kind == AppleMtpHidActuator)) {
            KIRQL oldIrql;

            KeAcquireSpinLock(&context->TransportLock, &oldIrql);
            context->TelemetryForcePublish = TRUE;
            KeReleaseSpinLock(&context->TransportLock, oldIrql);
        }
    }
    AppleMtpStepActuatorInit(context);
    AppleMtpPersistSettings(context);
    AppleMtpPublishMtDiag(context);
    AppleMtpPublishTelemetry(context);
}

static void
AppleMtpFillSettingsLocked(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    PAPPLE_MTP_SETTINGS OutBuf
    )
{
    PAPPLE_MTP_ENDPOINT mtEndpoint;
    PAPPLE_MTP_ENDPOINT actEndpoint;

    RtlZeroMemory(OutBuf, sizeof(*OutBuf));
    mtEndpoint = AppleMtpFindEndpointByKind(Context, AppleMtpHidMultiTouch);
    actEndpoint = AppleMtpFindEndpointByKind(Context, AppleMtpHidActuator);
    OutBuf->Version = APPLE_MTP_SETTINGS_VERSION;
    OutBuf->HapticEnabled = Context->HapticFeedbackEnabled ? 1U : 0U;
    OutBuf->HapticIntensity = Context->HapticIntensity;
    OutBuf->ClickLevel = Context->ClickLevel;
    OutBuf->SilentClick = Context->SilentClick ? 1U : 0U;
    OutBuf->ForceClickEnabled = Context->ForceClickEnabled ? 1U : 0U;
    OutBuf->TapToClick = Context->TapToClickFallback ? 1U : 0U;
    OutBuf->PalmRejectionEnabled = Context->PalmRejectionEnabled ? 1U : 0U;
    OutBuf->PalmTypingDelayMs = Context->PalmTypingDelayMs;
    OutBuf->PalmEdgeZonePercent = Context->PalmEdgeZonePercent;
    OutBuf->FnMode = Context->FnMode;
    OutBuf->ActuatorReady =
        (actEndpoint != NULL && actEndpoint->Vhf != NULL) ? 1U : 0U;
    OutBuf->HostHapticActive = Context->Haptics.HostModeActive ? 1U : 0U;
    OutBuf->FactoryPressStrength = Context->Haptics.PressBodyLength >= 3U ?
        Context->Haptics.PressBody[1] : 0U;
    OutBuf->FactoryReleaseStrength =
        Context->Haptics.ReleaseBodyLength >= 3U ?
            Context->Haptics.ReleaseBody[1] : 0U;
    if (mtEndpoint != NULL) {
        OutBuf->SensorWidthHundredthsMm =
            mtEndpoint->Precision.WidthHundredthsMm;
        OutBuf->SensorHeightHundredthsMm =
            mtEndpoint->Precision.HeightHundredthsMm;
        OutBuf->PalmRejectionsTotal =
            mtEndpoint->Precision.PalmClassRejections +
            mtEndpoint->Precision.PalmAreaRejections +
            mtEndpoint->Precision.PalmTypingRejections;
    }
    OutBuf->HapticClicksPlayed = Context->Haptics.ClicksPlayed;
    OutBuf->DeepClicksPlayed = Context->Haptics.DeepClicksPlayed;
}

VOID
AppleMtpEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(device);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t info = 0;

    if (IoControlCode == IOCTL_APPLE_MTP_GET_SETTINGS) {
        PAPPLE_MTP_SETTINGS outBuf = NULL;
        KIRQL oldIrql;

        if (OutputBufferLength < sizeof(APPLE_MTP_SETTINGS)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        status = WdfRequestRetrieveOutputBuffer(
            Request, sizeof(APPLE_MTP_SETTINGS), (PVOID *)&outBuf, NULL);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }
        KeAcquireSpinLock(&context->TransportLock, &oldIrql);
        AppleMtpFillSettingsLocked(context, outBuf);
        KeReleaseSpinLock(&context->TransportLock, oldIrql);
        info = sizeof(APPLE_MTP_SETTINGS);
        status = STATUS_SUCCESS;
    } else if (IoControlCode == IOCTL_APPLE_MTP_SET_SETTINGS) {
        PAPPLE_MTP_SETTINGS inBuf = NULL;
        PAPPLE_MTP_SETTINGS outBuf = NULL;
        APPLE_MTP_SETTINGS req;
        PAPPLE_MTP_ENDPOINT mtEndpoint;
        PAPPLE_MTP_ENDPOINT kbdEndpoint;
        KIRQL oldIrql;

        if (InputBufferLength < sizeof(APPLE_MTP_SETTINGS)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        status = WdfRequestRetrieveInputBuffer(
            Request, sizeof(APPLE_MTP_SETTINGS), (PVOID *)&inBuf, NULL);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }
        req = *inBuf;
        if (req.Version != APPLE_MTP_SETTINGS_VERSION ||
            req.HapticIntensity > APPLE_HAPTIC_INTENSITY_MAX ||
            req.ClickLevel < APPLE_HAPTIC_CLICK_LIGHT ||
            req.ClickLevel > APPLE_HAPTIC_CLICK_FIRM ||
            req.PalmTypingDelayMs > APPLE_MTP_HID_PALM_TYPING_DELAY_MS_MAX ||
            req.PalmEdgeZonePercent >
                APPLE_MTP_HID_PALM_EDGE_ZONE_PERCENT_MAX ||
            req.FnMode > APPLE_KBD_FN_MODE_FKEYS_FIRST) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        if (OutputBufferLength >= sizeof(APPLE_MTP_SETTINGS)) {
            if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(
                    Request, sizeof(APPLE_MTP_SETTINGS),
                    (PVOID *)&outBuf, NULL))) {
                outBuf = NULL;
            }
        }

        KeAcquireSpinLock(&context->TransportLock, &oldIrql);
        context->HapticFeedbackEnabled = req.HapticEnabled != 0U;
        context->HapticIntensity = (UCHAR)req.HapticIntensity;
        context->ClickLevel = (UCHAR)req.ClickLevel;
        context->SilentClick = req.SilentClick != 0U;
        context->ForceClickEnabled = req.ForceClickEnabled != 0U;
        context->TapToClickFallback = req.TapToClick != 0U;
        context->PalmRejectionEnabled = req.PalmRejectionEnabled != 0U;
        context->PalmTypingDelayMs = (USHORT)req.PalmTypingDelayMs;
        context->PalmEdgeZonePercent = (UCHAR)req.PalmEdgeZonePercent;
        context->FnMode = req.FnMode;

        AppleTrackpadHapticsConfigure(
            &context->Haptics, context->HapticFeedbackEnabled,
            context->HapticIntensity, context->ClickLevel,
            context->SilentClick, context->ForceClickEnabled);

        mtEndpoint = AppleMtpFindEndpointByKind(context, AppleMtpHidMultiTouch);
        if (mtEndpoint != NULL) {
            AppleTrackpadPrecisionConfigureTap(
                &mtEndpoint->Precision, context->TapToClickFallback,
                context->TapMaxTime100us, context->TapMaxDistanceRaw,
                context->ButtonDisabled);
            AppleTrackpadPrecisionConfigurePalm(
                &mtEndpoint->Precision, context->PalmRejectionEnabled,
                context->PalmClassToolMajor, context->PalmLargeToolMajor,
                context->PalmTouchMajor, context->PalmTypingDelayMs,
                context->PalmEdgeZonePercent);
            AppleTrackpadPrecisionConfigureHaptics(
                &mtEndpoint->Precision, 1,
                context->HapticFeedbackEnabled ? context->HapticIntensity : 0U,
                context->ClickLevel);
        }
        kbdEndpoint = AppleMtpFindEndpointByKind(context, AppleMtpHidKeyboard);
        if (kbdEndpoint != NULL)
            kbdEndpoint->KeyboardFn.FnMode = (uint8_t)context->FnMode;

        if ((req.Flags & APPLE_MTP_SET_FLAG_PREVIEW_CLICK) != 0U) {
            UCHAR playBuf[APPLE_TAPTIC_PLAY_REPORT_MAX];
            size_t playLen = AppleTrackpadHapticsBuildPlayReport(
                &context->Haptics, AppleHapticEventPress, 0U, 0, playBuf);
            if (playLen > 0U) {
                AppleMtpPlayHapticLocked(context, playBuf, playLen);
                context->Haptics.ManualTriggersPlayed++;
            }
        }

        if (outBuf != NULL) {
            AppleMtpFillSettingsLocked(context, outBuf);
            info = sizeof(APPLE_MTP_SETTINGS);
        }

        context->SettingsPersistPending = TRUE;
        context->TelemetryForcePublish = TRUE;
        KeReleaseSpinLock(&context->TransportLock, oldIrql);
        WdfWorkItemEnqueue(context->EndpointWorkItem);
        status = STATUS_SUCCESS;
    } else if (IoControlCode == IOCTL_APPLE_MTP_TEST_HAPTIC) {
        PAPPLE_MTP_TEST_HAPTIC_REQ req = NULL;
        APPLE_HAPTIC_EVENT ev = AppleHapticEventNone;
        UCHAR playBuf[APPLE_TAPTIC_PLAY_REPORT_MAX];
        size_t playLen;
        KIRQL oldIrql;

        if (InputBufferLength < sizeof(APPLE_MTP_TEST_HAPTIC_REQ)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        status = WdfRequestRetrieveInputBuffer(
            Request, sizeof(APPLE_MTP_TEST_HAPTIC_REQ), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }
        if (req->Version != APPLE_MTP_SETTINGS_VERSION ||
            (req->Intensity != 0xFFFFFFFFU &&
             req->Intensity > APPLE_HAPTIC_INTENSITY_MAX)) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        if (req->Kind == APPLE_MTP_TEST_HAPTIC_PRESS)
            ev = AppleHapticEventPress;
        else if (req->Kind == APPLE_MTP_TEST_HAPTIC_RELEASE)
            ev = AppleHapticEventRelease;
        else if (req->Kind == APPLE_MTP_TEST_HAPTIC_DEEP_CLICK)
            ev = AppleHapticEventDeepPress;
        else {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        KeAcquireSpinLock(&context->TransportLock, &oldIrql);
        playLen = AppleTrackpadHapticsBuildPlayReport(
            &context->Haptics, ev,
            req->Intensity == 0xFFFFFFFFU ? 0U : (uint8_t)req->Intensity,
            req->Intensity != 0xFFFFFFFFU, playBuf);
        if (playLen > 0U) {
            AppleMtpPlayHapticLocked(context, playBuf, playLen);
            context->Haptics.ManualTriggersPlayed++;
        }
        KeReleaseSpinLock(&context->TransportLock, oldIrql);
        status = STATUS_SUCCESS;
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kMtpGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static NTSTATUS
AppleMtpDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = (PAPPLE_MTP_DEVICE_CONTEXT)Context;
    LONG off;
    LONG prev;

    if (context == NULL || SettingGuid == NULL || Value == NULL ||
        ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kMtpGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    prev = InterlockedExchange(&context->DisplayOff, off);
    if (context->OperationTimer == NULL)
        return STATUS_SUCCESS;

    /* Pause the 100 ms periodic watchdog while display is off while keeping
     * HID keyboard/trackpad interrupts active so input wakes cleanly.  With a
     * request outstanding it pauses itself after the last answer. */
    if (off != 0) {
        KIRQL oldIrql;

        KeAcquireSpinLock(&context->TransportLock, &oldIrql);
        if (!AppleMtpAnyDeadlineArmedLocked(context))
            (void)WdfTimerStop(context->OperationTimer, FALSE);
        KeReleaseSpinLock(&context->TransportLock, oldIrql);
    } else if (prev != 0 &&
               InterlockedCompareExchange(&context->Active, 1, 1) != 0) {
        WdfTimerStart(
            context->OperationTimer,
            WDF_REL_TIMEOUT_IN_MS(APPLE_MTP_HID_WATCHDOG_PERIOD_MS));
    }
    return STATUS_SUCCESS;
}

static VOID
AppleMtpRegisterDisplayStateCallback(
    WDFDEVICE Device,
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    if (Context->DisplayStateHandle != NULL)
        return;
    if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(Device),
            &kMtpGuidConsoleDisplayState,
            AppleMtpDisplayStateCallback,
            Context,
            &Context->DisplayStateHandle))) {
        Context->DisplayStateHandle = NULL;
    }
}

NTSTATUS
AppleMtpEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(Device);
    APPLE_MTP_MMIO mapped[5];
    ULONG memoryIndex = 0;
    ULONG gpioCount = 0;
    ULONG interruptCount = 0;
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG rawCount = WdfCmResourceListGetCount(ResourcesRaw);
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    RtlZeroMemory(mapped, sizeof(mapped));
    context->TransportKind = AppleMtpTransportDockChannel;
    context->ScmMailboxRegs = NULL;

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR rawDescriptor = index < rawCount ?
            WdfCmResourceListGetDescriptor(ResourcesRaw, index) : NULL;

        if (descriptor == NULL)
            continue;
        if (descriptor->Type == CmResourceTypeInterrupt) {
            interruptCount++;
            continue;
        }
        if (descriptor->Type == CmResourceTypeConnection &&
            descriptor->u.Connection.Class ==
                CM_RESOURCE_CONNECTION_CLASS_GPIO &&
            descriptor->u.Connection.Type ==
                CM_RESOURCE_CONNECTION_TYPE_GPIO_IO) {
            if (gpioCount >= APPLE_MTP_HID_GPIO_CONNECTION_COUNT) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto Exit;
            }
            context->GpioConnections[gpioCount].Present = TRUE;
            context->GpioConnections[gpioCount].IdLowPart =
                descriptor->u.Connection.IdLowPart;
            context->GpioConnections[gpioCount].IdHighPart =
                descriptor->u.Connection.IdHighPart;
            gpioCount++;
            continue;
        }
        if (descriptor->Type != CmResourceTypeMemory)
            continue;
        if (memoryIndex >= 5U) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Exit;
        }
        if (rawDescriptor != NULL &&
            rawDescriptor->Type != CmResourceTypeMemory)
            rawDescriptor = NULL;
        status = AppleMtpMapResource(
            &mapped[memoryIndex], descriptor, rawDescriptor);
        if (!NT_SUCCESS(status))
            goto Exit;
        memoryIndex++;
    }
    if (memoryIndex == 5U && interruptCount >= 1U &&
        mapped[0].Length >= 0x80U &&
        mapped[1].Length >= 0x100000U &&
        mapped[2].Length >= 0x100000U &&
        mapped[3].Length > 0U &&
        mapped[3].DeviceAddress.QuadPart > 0 &&
        mapped[4].Length >= APPLE_MTP_SCM_WAKE_RING_BYTES) {
        ULONG mboxOff = 0U;

        context->TransportKind = AppleMtpTransportScmRtkit;
        context->ScmMailbox = mapped[0];
        context->ScmTxRingMmio = mapped[1];
        context->ScmRxRingMmio = mapped[2];
        context->FirmwareStaging = mapped[3];
        context->ScmWakeRingMmio = mapped[4];
        if ((context->ScmMailbox.DeviceAddress.QuadPart & 0x1ffffULL) == 0ULL &&
            context->ScmMailbox.Length >= 0x10100U) {
            mboxOff = 0x10080U;
        } else if ((context->ScmMailbox.DeviceAddress.QuadPart & 0xfffULL) == 0ULL &&
                   context->ScmMailbox.Length >= 0x100U) {
            mboxOff = 0x80U;
        }
        context->ScmMailboxRegs = context->ScmMailbox.Base + mboxOff;
        if (AppleMtpScmRingAttach(&context->ScmTxRing, context->ScmTxRingMmio.Base,
                                  context->ScmTxRingMmio.Length, 1) != AppleMtpScmOk ||
            AppleMtpScmRingAttach(&context->ScmRxRing, context->ScmRxRingMmio.Base,
                                  context->ScmRxRingMmio.Length, 0) != AppleMtpScmOk) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Exit;
        }
        MTP_LOG(DPFLTR_INFO_LEVEL,
                "prepared T8152 SCM-over-RTKit transport mboxOff=0x%lx tx=%lu rx=%lu\n",
                mboxOff, context->ScmTxRingMmio.Length, context->ScmRxRingMmio.Length);
        AppleMtpRegisterDisplayStateCallback(Device, context);
        return STATUS_SUCCESS;
    }
    if ((memoryIndex != 3U && memoryIndex != 4U) ||
        interruptCount != 1U ||
        mapped[0].Length < 8U || mapped[1].Length < 8U ||
        mapped[2].Length < 0x30U ||
        (memoryIndex == 4U &&
         (mapped[3].Length == 0U ||
          mapped[3].DeviceAddress.QuadPart <= 0))) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }
    context->Irq = mapped[0];
    context->Config = mapped[1];
    context->Data = mapped[2];
    if (memoryIndex == 4U)
        context->FirmwareStaging = mapped[3];
    AppleMtpRegisterDisplayStateCallback(Device, context);
    return STATUS_SUCCESS;

Exit:
    if (context->Pm2AfeResetTarget != NULL) {
        WdfIoTargetClose(context->Pm2AfeResetTarget);
        WdfObjectDelete(context->Pm2AfeResetTarget);
        context->Pm2AfeResetTarget = NULL;
    }
    RtlZeroMemory(
        context->GpioConnections, sizeof(context->GpioConnections));
    InterlockedExchange(&context->StmReady, 0);
    for (index = 0; index < memoryIndex; index++)
        AppleMtpUnmapResource(&mapped[index]);
    RtlZeroMemory(&context->Irq, sizeof(context->Irq));
    RtlZeroMemory(&context->Config, sizeof(context->Config));
    RtlZeroMemory(&context->Data, sizeof(context->Data));
    RtlZeroMemory(&context->FirmwareStaging, sizeof(context->FirmwareStaging));
    RtlZeroMemory(&context->ScmMailbox, sizeof(context->ScmMailbox));
    RtlZeroMemory(&context->ScmTxRingMmio, sizeof(context->ScmTxRingMmio));
    RtlZeroMemory(&context->ScmRxRingMmio, sizeof(context->ScmRxRingMmio));
    RtlZeroMemory(&context->ScmWakeRingMmio, sizeof(context->ScmWakeRingMmio));
    context->ScmMailboxRegs = NULL;
    return status;
}

NTSTATUS
AppleMtpEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(Device);
    ULONG index;

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    if (context->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(context->DisplayStateHandle);
        context->DisplayStateHandle = NULL;
    }
    (void)WdfTimerStop(context->OperationTimer, TRUE);
    (void)WdfTimerStop(context->PrecisionDimensionsTimer, TRUE);
    context->KblRepeatDir = 0;
    context->KblRepeatStart100ns = 0ULL;
    (void)InterlockedExchange(&context->KblPendingDelta, 0);
    WdfWorkItemFlush(context->EndpointWorkItem);
    if (context->KblWorkItem != NULL)
        WdfWorkItemFlush(context->KblWorkItem);
    AppleMtpCloseKblTarget(context);
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &context->Endpoints[index];

        if (endpoint->Vhf != NULL) {
            VhfDelete(endpoint->Vhf, TRUE);
            endpoint->Vhf = NULL;
        }
        InterlockedExchange(&endpoint->VhfCreateStarted, 0);
        endpoint->VhfChildSeeded = FALSE;
        endpoint->BootstrapPendingCommand =
            AppleMtpBootstrapCommandNone;
        endpoint->BootstrapPendingSequence = 0U;
        endpoint->BootstrapPendingReportId = 0U;
        endpoint->BootstrapDeadline100ns = 0U;
        endpoint->PrecisionDimensionsPending = FALSE;
        endpoint->PrecisionDimensionsSequence = 0U;
        endpoint->PendingHandle = NULL;
        endpoint->PendingPacket = NULL;
        endpoint->PendingSequence = 0U;
        endpoint->PendingReportId = 0U;
        endpoint->PendingReportType = AppleMtpInputReport;
        endpoint->PendingRequestType = AppleMtpSetReport;
        endpoint->PendingDeadline100ns = 0U;

        if (endpoint->Present && endpoint->DescriptorComplete &&
            AppleMtpBootstrapRestart(&endpoint->Bootstrap) ==
                AppleMtpBootstrapSuccess &&
            endpoint->Bootstrap.State ==
                AppleMtpBootstrapNeedResources) {
            endpoint->Ready = FALSE;
            endpoint->CreatePending = TRUE;
            endpoint->FirmwarePrepared = FALSE;
            endpoint->FirmwareLength = 0U;
        }
    }
    for (index = 1U; index < APPLE_MTP_MAX_INTERFACES; index++) {
        if (context->GpioInterfaces[index].Target != NULL) {
            WdfIoTargetClose(context->GpioInterfaces[index].Target);
            WdfObjectDelete(context->GpioInterfaces[index].Target);
            context->GpioInterfaces[index].Target = NULL;
        }
        context->GpioInterfaces[index].EventPending = FALSE;
        RtlZeroMemory(context->GpioInterfaces[index].PendingWire,
                      sizeof(context->GpioInterfaces[index].PendingWire));
    }
    if (context->Pm2AfeResetTarget != NULL) {
        WdfIoTargetClose(context->Pm2AfeResetTarget);
        WdfObjectDelete(context->Pm2AfeResetTarget);
        context->Pm2AfeResetTarget = NULL;
    }
    RtlZeroMemory(
        context->GpioConnections, sizeof(context->GpioConnections));
    RtlZeroMemory(context->TxSequence, sizeof(context->TxSequence));
    RtlZeroMemory(context->TxPacket, sizeof(context->TxPacket));
    AppleMtpStreamReset(&context->Stream);
    InterlockedExchange(&context->Active, 0);
    InterlockedExchange(&context->StmReady, 0);
    AppleMtpUnmapResource(&context->ScmWakeRingMmio);
    AppleMtpUnmapResource(&context->ScmRxRingMmio);
    AppleMtpUnmapResource(&context->ScmTxRingMmio);
    AppleMtpUnmapResource(&context->ScmMailbox);
    context->ScmMailboxRegs = NULL;
    AppleMtpUnmapResource(&context->FirmwareStaging);
    AppleMtpUnmapResource(&context->Data);
    AppleMtpUnmapResource(&context->Config);
    AppleMtpUnmapResource(&context->Irq);
    return STATUS_SUCCESS;
}

static void
AppleMtpApplyPrebootHandoff(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    APPLE_MTP_PREBOOT_HANDOFF *handoff;
    PUCHAR stagingHandoff;
    KIRQL oldIrql;
    ULONG index;

    if (Context->FirmwareStaging.Base == NULL ||
        Context->FirmwareStaging.Length <
            APPLE_MTP_PREBOOT_HANDOFF_OFFSET +
                sizeof(APPLE_MTP_PREBOOT_HANDOFF)) {
        return;
    }

    handoff = (APPLE_MTP_PREBOOT_HANDOFF *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*handoff), APPLE_MTP_HID_POOL_TAG);
    if (handoff == NULL)
        return;

    stagingHandoff = Context->FirmwareStaging.Base +
        APPLE_MTP_PREBOOT_HANDOFF_OFFSET;
    READ_REGISTER_BUFFER_UCHAR(
        (volatile UCHAR *)stagingHandoff, (PUCHAR)handoff,
        (ULONG)sizeof(*handoff));

    if (!AppleMtpPrebootHandoffValidate(handoff)) {
        ExFreePoolWithTag(handoff, APPLE_MTP_HID_POOL_TAG);
        return;
    }

    /* Consume once so a warm driver restart never replays stale preboot data. */
    WRITE_REGISTER_ULONG((volatile ULONG *)stagingHandoff, 0U);
    KeMemoryBarrier();

    InterlockedExchange(&Context->PrebootReplaying, 1);
    WdfWorkItemFlush(Context->EndpointWorkItem);

    /*
     * The loader leaves one handoff per boot and the first start consumes it.
     * A new one on the way out of D3 means this is a later boot: the interfaces
     * it does not list as ready have to be brought up again, whatever state the
     * hibernation image remembers for them.
     */
    if (PreviousState == WdfPowerDeviceD3)
        AppleMtpForgetFirmwareState(Context);
    InterlockedExchange(&Context->PowerLossPossible, 0);

    KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
    RtlCopyMemory(Context->TxSequence, handoff->TxSeq,
                  sizeof(Context->TxSequence));
    KeReleaseSpinLock(&Context->TransportLock, oldIrql);

    AppleMtpStreamReset(&Context->Stream);
    for (index = 0U; index < handoff->InitStreamLen; index++)
        AppleMtpPushRxByte(Context, handoff->InitStream[index]);
    AppleMtpStreamReset(&Context->Stream);

    for (index = 0U; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &Context->Endpoints[index];
        BOOLEAN ready = FALSE;

        if (!endpoint->Present || !endpoint->DescriptorComplete)
            continue;
        if (endpoint->Kind == AppleMtpHidControl &&
            (handoff->Flags & APPLE_MTP_PREBOOT_FLAG_STM_READY) != 0U) {
            ready = TRUE;
            InterlockedExchange(&Context->StmReady, 1);
        } else if (endpoint->Kind == AppleMtpHidKeyboard &&
                   (handoff->Flags & APPLE_MTP_PREBOOT_FLAG_KB_READY) != 0U) {
            ready = TRUE;
        } else if (endpoint->Kind == AppleMtpHidMultiTouch &&
                   (handoff->Flags & APPLE_MTP_PREBOOT_FLAG_MT_READY) != 0U) {
            ready = TRUE;
        }
        if (ready) {
            endpoint->Ready = TRUE;
            endpoint->Bootstrap.ReadyObserved = 1;
            endpoint->Bootstrap.State = AppleMtpBootstrapReady;
        }
    }

    InterlockedExchange(&Context->PrebootReplaying, 0);
    MTP_LOG(DPFLTR_INFO_LEVEL,
            "applied UEFI preboot handoff flags=0x%lx initBytes=%lu\n",
            handoff->Flags, handoff->InitStreamLen);
    ExFreePoolWithTag(handoff, APPLE_MTP_HID_POOL_TAG);
}

NTSTATUS
AppleMtpEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(Device);
    uint32_t txBit;
    uint32_t rxBit;
    uint32_t mask;

    AppleMtpStreamReset(&context->Stream);
    if (context->TransportKind == AppleMtpTransportScmRtkit) {
        AppleMtpApplyPrebootHandoff(context, PreviousState);
        return STATUS_SUCCESS;
    }
    if (AppleDockChannelIrqBits(
            APPLE_MTP_HID_DOCKCHANNEL_INDEX, &txBit, &rxBit) !=
        AppleDockChannelSuccess)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    mask = AppleMtpReadRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET);
    if (AppleDockChannelUpdateIrqMask(
            mask, APPLE_MTP_HID_DOCKCHANNEL_INDEX, 0, 0, &mask) !=
        AppleDockChannelSuccess)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    /*
     * KMDF connects the WDFINTERRUPT (IoConnectInterruptEx) AFTER
     * EvtDeviceD0Entry and BEFORE EvtDeviceD0EntryPostInterruptsEnabled.
     * Keep channel-1 TX/RX strictly masked here and clear any latched
     * interrupt flags so the shared AIC line cannot assert before every
     * CPU has installed the KINTERRUPT vector.
     */
    AppleMtpWriteRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, mask);
    AppleMtpWriteRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_FLAG_OFFSET, txBit | rxBit);
    AppleMtpWriteRegister(
        &context->Config, APPLE_DOCKCHANNEL_CONFIG_RX_THRESH, 1U);
    AppleMtpApplyPrebootHandoff(context, PreviousState);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleMtpEvtD0EntryPostInterruptsEnabled(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(Device);
    uint32_t txBit;
    uint32_t rxBit;
    uint32_t mask;

    UNREFERENCED_PARAMETER(PreviousState);
    if (context->TransportKind == AppleMtpTransportScmRtkit) {
        AppleMtpDrainRx(context);
        InterlockedExchange(&context->Active, 1);
        AppleMtpDrainRx(context);
        if (InterlockedCompareExchange(&context->DisplayOff, 0, 0) == 0) {
            WdfTimerStart(
                context->OperationTimer,
                WDF_REL_TIMEOUT_IN_MS(APPLE_MTP_HID_WATCHDOG_PERIOD_MS));
        }
        WdfWorkItemEnqueue(context->EndpointWorkItem);
        return STATUS_SUCCESS;
    }
    if (AppleDockChannelIrqBits(
            APPLE_MTP_HID_DOCKCHANNEL_INDEX, &txBit, &rxBit) !=
        AppleDockChannelSuccess)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    mask = AppleMtpReadRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET);
    if (AppleDockChannelUpdateIrqMask(
            mask, APPLE_MTP_HID_DOCKCHANNEL_INDEX, 0, 1, &mask) !=
        AppleDockChannelSuccess)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    /*
     * Interrupts are now connected across all processors.  Synchronously
     * consume either m1n1's cold-boot INIT batch or any preboot residual
     * reports while RX stays masked, then unmask RX and start endpoint work.
     * Latched flags are cleared before the drain: one that latches later can
     * belong to bytes the drain did not see.
     */
    InterlockedExchange(&context->Active, 1);
    AppleMtpWriteRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_FLAG_OFFSET, txBit | rxBit);
    AppleMtpDrainRx(context);
    AppleMtpWriteRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, mask);
    if (InterlockedCompareExchange(&context->DisplayOff, 0, 0) == 0) {
        WdfTimerStart(
            context->OperationTimer,
            WDF_REL_TIMEOUT_IN_MS(APPLE_MTP_HID_WATCHDOG_PERIOD_MS));
    }
    WdfWorkItemEnqueue(context->EndpointWorkItem);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleMtpEvtD0ExitPreInterruptsDisabled(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(Device);
    uint32_t txBit;
    uint32_t rxBit;
    uint32_t mask;

    UNREFERENCED_PARAMETER(TargetState);
    InterlockedExchange(&context->Active, 0);
    if (context->TransportKind == AppleMtpTransportScmRtkit)
        return STATUS_SUCCESS;
    if (AppleDockChannelIrqBits(
            APPLE_MTP_HID_DOCKCHANNEL_INDEX, &txBit, &rxBit) ==
        AppleDockChannelSuccess) {
        mask = AppleMtpReadRegister(
            &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET);
        if (AppleDockChannelUpdateIrqMask(
                mask, APPLE_MTP_HID_DOCKCHANNEL_INDEX, 0, 0, &mask) ==
            AppleDockChannelSuccess) {
            AppleMtpWriteRegister(
                &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, mask);
        }
        AppleMtpWriteRegister(
            &context->Irq, APPLE_DOCKCHANNEL_IRQ_FLAG_OFFSET, txBit | rxBit);
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AppleMtpEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(Device);
    VHFOPERATIONHANDLE cancelled[APPLE_MTP_HID_ENDPOINT_COUNT] = { NULL };
    uint32_t mask;
    KIRQL oldIrql;
    ULONG index;
    POWER_ACTION action = WdfDeviceGetSystemPowerAction(Device);

    InterlockedExchange(&context->Active, 0);
    /* A Fast Startup shutdown hibernates the kernel under the shutdown
     * action, and the coprocessor loses power just the same. */
    InterlockedExchange(
        &context->PowerLossPossible,
        TargetState == WdfPowerDeviceD3 &&
        (action == PowerActionHibernate || action == PowerActionShutdownOff));
    (void)WdfTimerStop(context->OperationTimer, TRUE);
    (void)WdfTimerStop(context->PrecisionDimensionsTimer, TRUE);
    if (context->TransportKind == AppleMtpTransportDockChannel) {
        mask = AppleMtpReadRegister(
            &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET);
        (void)AppleDockChannelUpdateIrqMask(
            mask, APPLE_MTP_HID_DOCKCHANNEL_INDEX, 0, 0, &mask);
        AppleMtpWriteRegister(
            &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, mask);
    }
    WdfWorkItemFlush(context->EndpointWorkItem);
    (void)InterlockedExchange(&context->KblPendingDelta, 0);
    if (context->KblWorkItem != NULL)
        WdfWorkItemFlush(context->KblWorkItem);

    KeAcquireSpinLock(&context->TransportLock, &oldIrql);
    AppleMtpSendActuatorSleepModeLocked(context);
    context->Haptics.HostModeActive = 0U;
    AppleTrackpadHapticsResetForce(&context->Haptics);
    context->ActuatorInitStage = AppleMtpActuatorInitIdle;
    context->ActuatorInitPending = FALSE;
    context->ActuatorInitDeadline100ns = 0ULL;
    context->KblRepeatDir = 0;
    context->KblRepeatStart100ns = 0ULL;
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        cancelled[index] = context->Endpoints[index].PendingHandle;
        context->Endpoints[index].PendingHandle = NULL;
        context->Endpoints[index].PendingPacket = NULL;
        context->Endpoints[index].PendingDeadline100ns = 0U;
        context->Endpoints[index].PrecisionDimensionsPending = FALSE;
        if (context->Endpoints[index].Kind == AppleMtpHidKeyboard) {
            AppleKeyboardFnReset(
                &context->Endpoints[index].KeyboardFn,
                (uint8_t)context->FnMode);
            RtlZeroMemory(context->Endpoints[index].LastPressedKeys,
                          sizeof(context->Endpoints[index].LastPressedKeys));
        } else if (context->Endpoints[index].Kind == AppleMtpHidMultiTouch) {
            AppleTrackpadPrecisionSetHostButton(
                &context->Endpoints[index].Precision, 0, 0);
            AppleTrackpadPrecisionResetPalmState(
                &context->Endpoints[index].Precision);
        }
        if (context->Endpoints[index].BootstrapPendingCommand !=
            AppleMtpBootstrapCommandNone) {
            context->Endpoints[index].BootstrapPendingCommand =
                AppleMtpBootstrapCommandNone;
            context->Endpoints[index].BootstrapPendingSequence = 0U;
            context->Endpoints[index].BootstrapPendingReportId = 0U;
            context->Endpoints[index].BootstrapDeadline100ns = 0U;
            AppleMtpBootstrapFail(&context->Endpoints[index].Bootstrap);
        }
    }
    KeReleaseSpinLock(&context->TransportLock, oldIrql);
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (cancelled[index] != NULL) {
            (void)VhfAsyncOperationComplete(
                cancelled[index], STATUS_DEVICE_NOT_READY);
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AppleMtpEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_INTERRUPT_CONFIG interruptConfig;
    WDF_WORKITEM_CONFIG workItemConfig;
    WDF_TIMER_CONFIG timerConfig;
    WDFDEVICE device;
    PAPPLE_MTP_DEVICE_CONTEXT context;
    ULONG index;
    NTSTATUS status;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleMtpEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleMtpEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleMtpEvtD0Entry;
    callbacks.EvtDeviceD0EntryPostInterruptsEnabled =
        AppleMtpEvtD0EntryPostInterruptsEnabled;
    callbacks.EvtDeviceD0ExitPreInterruptsDisabled =
        AppleMtpEvtD0ExitPreInterruptsDisabled;
    callbacks.EvtDeviceD0Exit = AppleMtpEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(
        &attributes, APPLE_MTP_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;
    context = AppleMtpGetDeviceContext(device);
    RtlZeroMemory(context, sizeof(*context));
    context->Device = device;
    AppleMtpLoadSettings(Driver, context);
    KeInitializeSpinLock(&context->TransportLock);
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++)
        context->Endpoints[index].Device = context;

    WDF_WORKITEM_CONFIG_INIT(
        &workItemConfig, AppleMtpEvtEndpointWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWorkItemCreate(
        &workItemConfig, &attributes, &context->EndpointWorkItem);
    if (!NT_SUCCESS(status))
        return status;

    WDF_WORKITEM_CONFIG_INIT(
        &workItemConfig, AppleMtpEvtKblWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWorkItemCreate(
        &workItemConfig, &attributes, &context->KblWorkItem);
    if (!NT_SUCCESS(status))
        return status;

    WDF_TIMER_CONFIG_INIT(
        &timerConfig, AppleMtpEvtPrecisionDimensionsTimeout);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfTimerCreate(
        &timerConfig, &attributes, &context->PrecisionDimensionsTimer);
    if (!NT_SUCCESS(status))
        return status;

    WDF_TIMER_CONFIG_INIT_PERIODIC(
        &timerConfig, AppleMtpEvtOperationTimeout,
        APPLE_MTP_HID_WATCHDOG_PERIOD_MS);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfTimerCreate(
        &timerConfig, &attributes, &context->OperationTimer);
    if (!NT_SUCCESS(status))
        return status;

    WDF_INTERRUPT_CONFIG_INIT(
        &interruptConfig, AppleMtpEvtInterruptIsr,
        AppleMtpEvtInterruptDpc);
    status = WdfInterruptCreate(
        device, &interruptConfig, WDF_NO_OBJECT_ATTRIBUTES,
        &context->Interrupt);
    if (!NT_SUCCESS(status))
        return status;

    {
        WDF_IO_QUEUE_CONFIG queueConfig;

        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(
            &queueConfig, WdfIoQueueDispatchSequential);
        queueConfig.EvtIoDeviceControl = AppleMtpEvtIoDeviceControl;
        status = WdfIoQueueCreate(
            device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, NULL);
        if (!NT_SUCCESS(status))
            return status;
    }

    status = WdfDeviceCreateDeviceInterface(
        device, &kAppleMtpControlInterfaceGuid, NULL);
    if (!NT_SUCCESS(status)) {
        MTP_LOG(DPFLTR_WARNING_LEVEL,
                "control device interface registration failed status=0x%08lx\n",
                (ULONG)status);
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

    WDF_DRIVER_CONFIG_INIT(&config, AppleMtpEvtDeviceAdd);
    return WdfDriverCreate(
        DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config,
        WDF_NO_HANDLE);
}
