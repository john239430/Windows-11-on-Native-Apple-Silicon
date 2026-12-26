/* SPDX-License-Identifier: MIT */
/*
 * AppleDisplay WDDM 1.2 display-only miniport (KMDOD).
 *
 * STATUS: hardware reached a 0.3.7 problem-43 StartDevice failure. The exact
 * v3 postmortem remains pending; separate-adapter POST ownership is the
 * leading source-audit hypothesis. The 0.3.9 retained-DART fallback and
 * durable telemetry compile and are host-tested; hardware proof is pending.
 *
 * Behavioral contract, in one paragraph: at StartDevice we acquire the POST
 * display or uniquely rediscover the linear BGRA32 framebuffer from the
 * paired retained DCP/DISP DART roots, fail closed if its geometry is not
 * internally consistent (asi_disp_fb_validate), map it write-combined,
 * and synthesize the same APP1414 EDID the firmware publishes
 * (host-tested byte-identical, AppleDisplayEdidCore).  We then expose one
 * always-connected internal-panel child, one VidPN source and target with exactly
 * one mode (the inherited geometry), copy dirty rectangles
 * into the scanout on PresentDisplayOnly, and hand the framebuffer back in
 * StopDeviceAndReleasePostDisplayOwnership. A resource-backed instance can
 * additionally opt into the polling DCP b1 path with the device software-key
 * DWORD Parameters\\EnableDcpTakeover=1. That hardware-validation path wakes
 * RTKit, selects a firmware-reported mode, re-publishes the inherited surface,
 * and handles power transitions; the packaged default remains POST-only.
 */

#include "AppleDisplayInternal.h"
#if APPLE_DISPLAY_DIRECT_SESSION
/* J813 gate 7: brightness goes through the panel owner, not the J414s DAC. */
static VOID AppleDisplayDirectAttach(_In_ PAPPLE_DISPLAY_DEVICE Device);
/* A normalized inventory is reversible until the first platform entry. Once
 * the probe/session can have touched firmware, this owner is retained for the
 * boot; a stopped service thread is not a DMA-retirement proof. Separate from
 * the frozen device/crash ABI and the shared embedded structure layout. */
static PAPPLE_DISPLAY_DEVICE AppleDisplayDirectEmbeddedDevice;
static volatile LONG AppleDisplayDirectEmbeddedClaimed;
static struct asi_direct_range AppleDisplayDirectEmbeddedMemory[ASI_DIRECT_RESOURCE_COUNT];
enum {
    AppleDisplayDirectClaimFree = 0,
    AppleDisplayDirectClaimInventory = 1,
    AppleDisplayDirectClaimPlatformEntered = 2,
    AppleDisplayDirectClaimRemoving = 3
};

static NTSTATUS AppleDisplayDirectEmbeddedEnter(PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device != AppleDisplayDirectEmbeddedDevice ||
        InterlockedCompareExchange(&AppleDisplayDirectEmbeddedClaimed,
            AppleDisplayDirectClaimPlatformEntered,
            AppleDisplayDirectClaimInventory) != AppleDisplayDirectClaimInventory)
        return STATUS_DEVICE_BUSY;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayDirectEmbeddedRemoveBegin(PAPPLE_DISPLAY_DEVICE Device)
{
    LONG Previous;
    if (Device != AppleDisplayDirectEmbeddedDevice)
        return STATUS_SUCCESS;
    Previous = InterlockedCompareExchange(&AppleDisplayDirectEmbeddedClaimed,
        AppleDisplayDirectClaimRemoving, AppleDisplayDirectClaimInventory);
    /* Cleanup failures retry while admission remains closed. The miniport
     * serializes Remove callbacks; this CAS also excludes a racing Start. */
    if (Previous != AppleDisplayDirectClaimInventory &&
        Previous != AppleDisplayDirectClaimRemoving)
        return STATUS_DEVICE_BUSY;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayDirectEmbeddedRemoveComplete(PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device != AppleDisplayDirectEmbeddedDevice)
        return STATUS_SUCCESS;
    if (InterlockedCompareExchange(&AppleDisplayDirectEmbeddedClaimed,
            AppleDisplayDirectClaimRemoving, AppleDisplayDirectClaimRemoving) !=
        AppleDisplayDirectClaimRemoving)
        return STATUS_DEVICE_BUSY;
    /* Only called after every ordinary cleanup boundary succeeded. Clear the
     * pointer/ranges before publishing free, and before caller storage dies. */
    AppleDisplayDirectEmbeddedDevice = NULL;
    RtlZeroMemory(AppleDisplayDirectEmbeddedMemory,
                  sizeof(AppleDisplayDirectEmbeddedMemory));
    Device->EmbeddedResourceInventoryReady = FALSE;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&AppleDisplayDirectEmbeddedClaimed,
                             AppleDisplayDirectClaimFree);
    return STATUS_SUCCESS;
}

#endif
#if defined(APPLE_DISPLAY_EMBEDDED_LIBRARY)
#endif

/* J516c 256-byte HDR/Display-P3 EDID storage (kept outside APPLE_DISPLAY_DEVICE
 * so AGXW_ADAPTER's crash-snapshot layout stays byte-identical). */
static UINT8 g_AppleDisplayHdrEdid[ASI_DISP_EDID_HDR_SIZE];
static BOOLEAN g_AppleDisplayHdrEdidValid = FALSE;

/* ---- forward declarations (DXGK DDI set for a KMDOD) ---- */

static DXGKDDI_ADD_DEVICE AppleDisplayAddDevice;
static DXGKDDI_START_DEVICE AppleDisplayStartDevice;
static DXGKDDI_STOP_DEVICE AppleDisplayStopDevice;
static DXGKDDI_REMOVE_DEVICE AppleDisplayRemoveDevice;
static DXGKDDI_QUERY_CHILD_RELATIONS AppleDisplayQueryChildRelations;
static DXGKDDI_QUERY_CHILD_STATUS AppleDisplayQueryChildStatus;
static DXGKDDI_QUERY_DEVICE_DESCRIPTOR AppleDisplayQueryDeviceDescriptor;
static DXGKDDI_QUERYADAPTERINFO AppleDisplayQueryAdapterInfo;
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
#endif
static DXGKDDI_ISSUPPORTEDVIDPN AppleDisplayIsSupportedVidPn;
static DXGKDDI_RECOMMENDFUNCTIONALVIDPN AppleDisplayRecommendFunctionalVidPn;
static DXGKDDI_ENUMVIDPNCOFUNCMODALITY AppleDisplayEnumVidPnCofuncModality;
static DXGKDDI_SETVIDPNSOURCEVISIBILITY AppleDisplaySetVidPnSourceVisibility;
static DXGKDDI_COMMITVIDPN AppleDisplayCommitVidPn;
static DXGKDDI_UPDATEACTIVEVIDPNPRESENTPATH AppleDisplayUpdateActiveVidPnPresentPath;
static DXGKDDI_RECOMMENDMONITORMODES AppleDisplayRecommendMonitorModes;
static DXGKDDI_QUERYVIDPNHWCAPABILITY AppleDisplayQueryVidPnHWCapability;
static DXGKDDI_PRESENTDISPLAYONLY AppleDisplayPresentDisplayOnly;
static DXGKDDI_STOP_DEVICE_AND_RELEASE_POST_DISPLAY_OWNERSHIP
    AppleDisplayStopDeviceAndReleasePostDisplayOwnership;
static DXGKDDI_SYSTEM_DISPLAY_ENABLE AppleDisplaySystemDisplayEnable;
static DXGKDDI_SYSTEM_DISPLAY_WRITE AppleDisplaySystemDisplayWrite;

static VOID AppleDisplayChildConnectTimerDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2);






































































/* AppleDisplay's hardware contract is exactly one integrated DCP/panel and
 * one VidPN source. Keep the cursor state out of APPLE_DISPLAY_DEVICE because
 * that structure is embedded in AGXW_ADAPTER's crash-dump ABI. Each binary
 * (standalone KMDOD or embedded full miniport) has one independently owned
 * context; Owner prevents a second device from aliasing it. */
APPLE_DISPLAY_CURSOR_CONTEXT AppleDisplayCursor;
KSPIN_LOCK AppleDisplayCursorLock;
/* Shape DDIs are normally serialized by dxgkrnl, but keep staging correct even
 * if a caller violates that assumption. Position never waits on this lock. */
EX_PUSH_LOCK AppleDisplayCursorShapeLock;
EX_RUNDOWN_REF AppleDisplayCursorDdiRundown;
/* 0 = never initialized, 1 = open, 2 = rundown completed. */
volatile LONG AppleDisplayCursorDdiRundownState;

#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
#endif

PAPPLE_DISPLAY_CURSOR_CONTEXT AppleDisplayCursorForDevice(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    return AppleDisplayCursor.Owner == Device ? &AppleDisplayCursor : NULL;
}

uint64_t AppleDisplayCursorNextGenerationLocked(
    _Inout_ PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor)
{
    Cursor->DesiredGeneration++;
    if (Cursor->DesiredGeneration == 0u)
        Cursor->DesiredGeneration++;
    return Cursor->DesiredGeneration;
}

BOOLEAN AppleDisplayCursorDdiAcquire(
    _In_ PAPPLE_DISPLAY_DEVICE Device,
    _Outptr_ PAPPLE_DISPLAY_CURSOR_CONTEXT *CursorOut)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;
    BOOLEAN Ready;

    if (Device == NULL || CursorOut == NULL ||
        InterlockedCompareExchange(
            &AppleDisplayCursorDdiRundownState, 0, 0) != 1 ||
        !ExAcquireRundownProtection(&AppleDisplayCursorDdiRundown)) {
        return FALSE;
    }
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    Ready = Cursor != NULL && Cursor->Allocated &&
            Cursor->CapabilityReady && Cursor->AdmissionOpen;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    if (!Ready) {
        ExReleaseRundownProtection(&AppleDisplayCursorDdiRundown);
        return FALSE;
    }
    *CursorOut = Cursor;
    return TRUE;
}

VOID AppleDisplayCursorDdiRelease(VOID)
{
    ExReleaseRundownProtection(&AppleDisplayCursorDdiRundown);
}

VOID AppleDisplayCursorCloseAdmissionLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;

    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL) {
        Cursor->AdmissionOpen = FALSE;
        Cursor->CapabilityReady = FALSE;
        Cursor->ImmediateWorkQueued = FALSE;
        Cursor->TimerArmed = FALSE;
    }
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    if (InterlockedCompareExchange(
            &AppleDisplayCursorDdiRundownState, 2, 1) == 1) {
        ExWaitForRundownProtectionRelease(&AppleDisplayCursorDdiRundown);
    }
}

VOID AppleDisplayCursorFirmwareStateLostLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN ProvenQuiesced)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;

    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL) {
        asi_disp_cursor_visibility_lose_firmware_state(&Cursor->Visibility);
        if (Cursor->ShapeValid)
            (VOID)AppleDisplayCursorNextGenerationLocked(Cursor);
        if (ProvenQuiesced)
            Cursor->Uncertain = FALSE;
    }
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
}

/* Mark retained WDDM intent dirty for the paced PASSIVE worker. Lifecycle
 * paths never publish a cursor transaction recursively while holding their
 * primary display operation. */
NTSTATUS AppleDisplayReplayCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;

    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL && Cursor->Allocated && Cursor->ShapeValid &&
        Cursor->AdmissionOpen) {
        (VOID)AppleDisplayCursorNextGenerationLocked(Cursor);
    }
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    AppleDisplayScheduleCursor(Device, KeQueryInterruptTime());
    return STATUS_SUCCESS;
}





























static VOID AppleDisplayRtkitSwapEvent(
    _In_opt_ PVOID Context,
    _In_ const struct asi_disp_swap_event *Event);

/* DXGK_BRIGHTNESS_INTERFACE_2 / _3.  Windows drives the brightness slider
 * through these; a miniport that answers only version 1 is queried once,
 * refused, and left with no OS brightness control. */

/* ---- helpers ---- */

PAPPLE_DISPLAY_DEVICE AppleDisplayFromContext(VOID *MiniportDeviceContext)
{
    return (PAPPLE_DISPLAY_DEVICE)MiniportDeviceContext;
}

static BOOLEAN AppleDisplayPresentCallbackAcquire(
    PAPPLE_DISPLAY_DEVICE Device)
{
    LONG Gate;

    for (;;) {
        Gate = InterlockedCompareExchange(&Device->PresentCallbackGate, 0, 0);
        if ((Gate & APPLE_DISPLAY_CALLBACK_CLOSED) != 0 ||
            (Gate & APPLE_DISPLAY_CALLBACK_INFLIGHT_MASK) ==
                APPLE_DISPLAY_CALLBACK_INFLIGHT_MASK) {
            return FALSE;
        }
        if (InterlockedCompareExchange(&Device->PresentCallbackGate,
                                       Gate + 1, Gate) == Gate) {
            return TRUE;
        }
    }
}

static VOID AppleDisplayPresentCallbackRelease(
    PAPPLE_DISPLAY_DEVICE Device)
{
    (VOID)InterlockedDecrement(&Device->PresentCallbackGate);
}

VOID AppleDisplayClosePresentCallback(
    PAPPLE_DISPLAY_DEVICE Device)
{
    LONG Gate;
    LARGE_INTEGER Delay;

    for (;;) {
        Gate = InterlockedCompareExchange(&Device->PresentCallbackGate, 0, 0);
        if ((Gate & APPLE_DISPLAY_CALLBACK_CLOSED) != 0)
            break;
        if (InterlockedCompareExchange(
                &Device->PresentCallbackGate,
                Gate | APPLE_DISPLAY_CALLBACK_CLOSED, Gate) == Gate) {
            break;
        }
    }
    (VOID)InterlockedExchangePointer(
        (PVOID volatile *)&Device->PresentCallback, NULL);
    (VOID)InterlockedExchangePointer(
        (PVOID volatile *)&Device->PresentCallbackContext, NULL);
    Delay.QuadPart = -10000; /* one millisecond; unregister is PASSIVE-only */
    while ((InterlockedCompareExchange(&Device->PresentCallbackGate, 0, 0) &
            APPLE_DISPLAY_CALLBACK_INFLIGHT_MASK) != 0) {
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }
}

static VOID AppleDisplayRtkitSwapEvent(
    _In_opt_ PVOID Context,
    _In_ const struct asi_disp_swap_event *Event)
{
    PAPPLE_DISPLAY_DEVICE Device = Context;
    struct apple_display_present_completion Completion;
    KIRQL OldIrql;

    if (Device == NULL || Event == NULL) {
        return;
    }
    if (InterlockedCompareExchangePointer(
            (PVOID volatile *)&Device->PresentCallback, NULL, NULL) == NULL) {
        AppleDisplayDirectV3RecordPresentEventDrop(
            APPLE_DISPLAY_PRESENT_EVENT_DROP_NO_CALLBACK);
        return;
    }
    RtlZeroMemory(&Completion, sizeof(Completion));
    /* The RTKit layer resolves DCP's internal id before this callback and
     * suppresses every non-V3 transaction. */
    Completion.swap_id = Event->swap_id;
    Completion.status = Event->outcome == ASI_DISP_SWAP_OUTCOME_COMPLETED
                            ? APPLE_DISPLAY_PRESENT_COMPLETED
                            : APPLE_DISPLAY_PRESENT_ABANDONED;
    Completion.reason = Event->reason;
    /* SwapCore's estimate is on the interrupt-time nanosecond timebase, not
     * QPC.  Zero is the ABI's honest "unavailable" value until the display
     * side publishes a characterized conversion. */
    Completion.flip_timestamp_qpc = 0;
    Completion.completion_generation = Event->completion_generation;

    KeAcquireSpinLock(&Device->PresentEventLock, &OldIrql);
    if (Device->PresentEventCount < ASI_DISP_SWAP_MAX_TRACKED) {
        Device->PresentEvents[Device->PresentEventTail] = Completion;
        Device->PresentEventTail =
            (Device->PresentEventTail + 1u) % ASI_DISP_SWAP_MAX_TRACKED;
        Device->PresentEventCount++;
        KeReleaseSpinLock(&Device->PresentEventLock, OldIrql);
        AppleDisplayDirectV3RecordPresentEventEnqueue();
        return;
    }
    KeReleaseSpinLock(&Device->PresentEventLock, OldIrql);
    AppleDisplayDirectV3RecordPresentEventDrop(
        APPLE_DISPLAY_PRESENT_EVENT_DROP_QUEUE_FULL);
}

VOID AppleDisplayDrainPresentCallbacks(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    struct apple_display_present_completion Completion;
    APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK Callback;
    PVOID CallbackContext;
    KIRQL OldIrql;
    BOOLEAN HaveEvent;

    if (Device == NULL)
        return;
    do {
        HaveEvent = FALSE;
        KeAcquireSpinLock(&Device->PresentEventLock, &OldIrql);
        if (Device->PresentEventCount != 0) {
            Completion = Device->PresentEvents[Device->PresentEventHead];
            Device->PresentEventHead =
                (Device->PresentEventHead + 1u) % ASI_DISP_SWAP_MAX_TRACKED;
            Device->PresentEventCount--;
            HaveEvent = TRUE;
        }
        KeReleaseSpinLock(&Device->PresentEventLock, OldIrql);
        if (!HaveEvent)
            break;
        if (!AppleDisplayPresentCallbackAcquire(Device))
            continue;
        Callback = (APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK)
            InterlockedCompareExchangePointer(
                (PVOID volatile *)&Device->PresentCallback, NULL, NULL);
        CallbackContext = InterlockedCompareExchangePointer(
            (PVOID volatile *)&Device->PresentCallbackContext, NULL, NULL);
        if (Callback != NULL)
            Callback(CallbackContext, &Completion);
        AppleDisplayPresentCallbackRelease(Device);
    } while (TRUE);
}

/*
 * Map the inherited framebuffer.  The POST path reports the physical
 * address m1n1 wrote into boot-args video.base (iBoot's /vram carveout);
 * the DXGK_DISPLAY_INFORMATION Pitch/Width/Height come from the Mu GOP.
 * Fail closed on any inconsistency -- a wrong mapping here would scribble
 * on live scanout or on foreign memory.
 */
static NTSTATUS AppleDisplayMapFrameBuffer(PAPPLE_DISPLAY_DEVICE Device)
{
    const DXGK_DISPLAY_INFORMATION *Info = &Device->PostDisplayInfo;
    uint64_t Length64;
    SIZE_T Length;

    if (asi_disp_fb_validate(Info->Width, Info->Height, Info->Pitch, 0) !=
        ASI_DISP_OK) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    if (!asi_disp_fb_is_j414s_native(Info->Width, Info->Height,
                                       Info->Pitch) &&
        !asi_disp_fb_is_j516c_native(Info->Width, Info->Height,
                                     Info->Pitch)
#if APPLE_DISPLAY_DIRECT_SESSION
        /* Direct DCP owner: board native framebuffer. */
        && !(AppleDisplayDirectOwnerActive() &&
             (asi_disp_fb_is_j813_native(Info->Width, Info->Height,
                                         Info->Pitch) ||
              asi_disp_fb_is_j815_native(Info->Width, Info->Height,
                                         Info->Pitch) ||
              asi_disp_fb_is_j516c_native(Info->Width, Info->Height,
                                          Info->Pitch) ||
              asi_disp_fb_is_j313_native(Info->Width, Info->Height,
                                         Info->Pitch) ||
              (AppleDisplayDirectOwnerBoard() != NULL &&
               Info->Width == AppleDisplayDirectOwnerBoard()->panel_width &&
               Info->Height == AppleDisplayDirectOwnerBoard()->panel_height &&
               Info->Pitch == AppleDisplayDirectOwnerBoard()->panel_stride)))
#endif
    ) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    if (Info->PhysicAddress.QuadPart <= 0) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    /* BGRA32 only in rung (a).  m1n1 always converts the panel to a BGRA
     * surface before handoff (m1n1 src/display.c:663-670), so any other
     * format here means the preboot contract was broken -- fail closed
     * rather than guess. */
    if (Info->ColorFormat != D3DDDIFMT_A8R8G8B8 &&
        Info->ColorFormat != D3DDDIFMT_X8R8G8B8) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }

    Length64 = (uint64_t)Info->Pitch * Info->Height;
    if (Length64 > (uint64_t)MAXULONG_PTR ||
        (uint64_t)Info->PhysicAddress.QuadPart > UINT64_MAX - Length64) {
        return STATUS_INTEGER_OVERFLOW;
    }
    Length = (SIZE_T)Length64;
    Device->FrameBufferVa = MmMapIoSpaceEx(Info->PhysicAddress, Length,
                                           PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (Device->FrameBufferVa == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Device->FrameBufferLength = Length;
    Device->FrameBuffer.base = (uint8_t *)Device->FrameBufferVa;
    Device->FrameBuffer.width = Info->Width;
    Device->FrameBuffer.height = Info->Height;
    Device->FrameBuffer.stride = Info->Pitch;
    return STATUS_SUCCESS;
}

static VOID AppleDisplayUnmapFrameBuffer(PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device->FrameBufferVa != NULL) {
        MmUnmapIoSpace(Device->FrameBufferVa, Device->FrameBufferLength);
        Device->FrameBufferVa = NULL;
        Device->FrameBufferLength = 0;
        Device->FrameBuffer.base = NULL;
    }
}

/* WDDM 1.2 PnP start/stop requires the active scanout to contain black
 * pixels while source visibility is false and before POST ownership is
 * released.  This driver has no hardware blanking plane in the inherited
 * path, so clearing the complete linear framebuffer is the only truthful
 * implementation.  Callers must hold DcpRuntimeLock once Started is true. */
NTSTATUS AppleDisplayBlackInheritedFrameBuffer(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    struct asi_disp_prect All;

    if (Device == NULL || Device->FrameBuffer.base == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    All.left = 0;
    All.top = 0;
    All.right = (int32_t)Device->FrameBuffer.width;
    All.bottom = (int32_t)Device->FrameBuffer.height;
    if (asi_disp_present_fill(
            &Device->FrameBuffer, &All, 0xFF000000u) != ASI_DISP_OK) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static BOOLEAN AppleDisplayParameterEnabled(
    _In_ PAPPLE_DISPLAY_DEVICE Device, _In_z_ PCWSTR Name)
{
    UCHAR Buffer[FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) +
                 sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION Value =
        (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    ULONG ResultLength = 0;
    ULONG Enabled = 0;
    NTSTATUS Status;

    /*
     * Release gates live in the Parameters SUBKEY of the driver software key,
     * matching the INF's `HKR, Parameters, ...` declarations.
     *
     * This previously queried the value at the ROOT of the software key,
     * which no INF or document ever writes. The default therefore came out
     * right for the wrong reason -- the value was simply never found, so the
     * takeover stayed off -- while the documented way to TURN IT ON could
     * never have worked. That is the expensive kind of wrong: setting the
     * documented key, booting, and seeing no DCP activity looks exactly like
     * "the DCP path is broken" rather than "the knob was never read".
     */
    if (Device == NULL || Device->PhysicalDeviceObject == NULL ||
        Name == NULL) {
        return FALSE;
    }
    RtlInitUnicodeString(&ValueName, Name);
    Status = IoOpenDeviceRegistryKey(
        Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER, KEY_READ, &Key);
    if (!NT_SUCCESS(Status)) {
        return FALSE;
    }
    {
        UNICODE_STRING SubKeyName;
        OBJECT_ATTRIBUTES Attributes;
        HANDLE ParametersKey = NULL;

        RtlInitUnicodeString(&SubKeyName, L"Parameters");
        InitializeObjectAttributes(&Attributes, &SubKeyName,
                                   OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                                   Key, NULL);
        Status = ZwOpenKey(&ParametersKey, KEY_QUERY_VALUE, &Attributes);
        ZwClose(Key);
        if (!NT_SUCCESS(Status)) {
            return FALSE;
        }
        Status = ZwQueryValueKey(ParametersKey, &ValueName,
                                 KeyValuePartialInformation, Buffer,
                                 sizeof(Buffer), &ResultLength);
        ZwClose(ParametersKey);
    }
    if (!NT_SUCCESS(Status) || Value->Type != REG_DWORD ||
        Value->DataLength != sizeof(Enabled) ||
        ResultLength > sizeof(Buffer)) {
        return FALSE;
    }
    RtlCopyMemory(&Enabled, Value->Data, sizeof(Enabled));
    return Enabled == 1u;
}

static BOOLEAN AppleDisplayDcpTakeoverEnabled(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    return AppleDisplayParameterEnabled(Device, L"EnableDcpTakeover");
}

/* Independent fail-closed release gate.  DCP takeover can therefore be
 * validated at 60/120 Hz without Monitor.sys learning that brightness exists
 * or issuing any A408 brightness-only transactions. */
/* TRUE only when the value exists AND is zero.  A missing value, an
 * unreadable key or a wrong type all mean "not disabled". */
static BOOLEAN AppleDisplayParameterDisabled(
    _In_ PAPPLE_DISPLAY_DEVICE Device, _In_z_ PCWSTR Name)
{
    UCHAR Buffer[FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) +
                 sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION Value =
        (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    UNICODE_STRING ValueName;
    UNICODE_STRING SubKeyName;
    OBJECT_ATTRIBUTES Attributes;
    HANDLE Key = NULL;
    HANDLE ParametersKey = NULL;
    ULONG ResultLength = 0;
    BOOLEAN Disabled = FALSE;
    NTSTATUS Status;

    if (Device == NULL || Device->PhysicalDeviceObject == NULL ||
        Name == NULL) {
        return FALSE;
    }
    Status = IoOpenDeviceRegistryKey(
        Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER, KEY_READ, &Key);
    if (!NT_SUCCESS(Status))
        return FALSE;
    RtlInitUnicodeString(&SubKeyName, L"Parameters");
    InitializeObjectAttributes(&Attributes, &SubKeyName,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               Key, NULL);
    Status = ZwOpenKey(&ParametersKey, KEY_QUERY_VALUE, &Attributes);
    if (NT_SUCCESS(Status)) {
        RtlInitUnicodeString(&ValueName, Name);
        Status = ZwQueryValueKey(ParametersKey, &ValueName,
                                 KeyValuePartialInformation, Value,
                                 sizeof(Buffer), &ResultLength);
        if (NT_SUCCESS(Status) && Value->Type == REG_DWORD &&
            Value->DataLength == sizeof(ULONG)) {
            ULONG Raw = 0;

            RtlCopyMemory(&Raw, Value->Data, sizeof(Raw));
            Disabled = (Raw == 0u);
        }
        ZwClose(ParametersKey);
    }
    ZwClose(Key);
    return Disabled;
}

static BOOLEAN AppleDisplayFixed120Enabled(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    /* 120 Hz is the production IOMFB rate.  An explicit zero keeps the 60 Hz
     * fallback available for a hardware bisect.  Missing or malformed values
     * must not turn an upgraded package back into 60 Hz merely because SetupAPI
     * retained an older device software key. */
    return !AppleDisplayParameterDisabled(Device, L"EnableFixed120Hz");
}

static BOOLEAN AppleDisplayBrightnessV1Enabled(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    /* Brightness is ON unless the value is explicitly zero.
     *
     * It used to be fail-closed behind `EnableBrightnessV1`, which cannot be
     * relied on: SetupAPI does NOT re-apply an INF AddReg to a device software
     * key that already exists, so shipping the value in the INF left the key
     * missing on every upgraded machine (measured on 0.1.397: the older
     * EnableDcpTakeover=1 was present in Parameters while the newly added
     * EnableBrightnessV1 simply was not). The gate then failed closed and every
     * SetBrightness returned STATUS_DEVICE_NOT_READY, while Windows cheerfully
     * echoed new percentages back through WMI -- brightness looked implemented
     * and did nothing.
     *
     * The milestone this gate protected has been reached, so the default is now
     * enabled; setting the value to 0 still disables it for a bisect. */
    return !AppleDisplayParameterDisabled(Device, L"EnableBrightnessV1");
}

/*
 * DCP client-mode selector: 0 = IBOOT (default, the proven endpoint-0x23
 * path), 1 = IOMFB (the full first_client_open bring-up so dcpep D589 can be
 * delivered).  Read fresh from the device driver key at StartDevice, never
 * cached across boots, so the two modes are selectable per boot without
 * reinstalling the driver.
 *
 * This reads the ROOT of the driver software key via PLUGPLAY_REGKEY_DRIVER,
 * exactly where the INF's `HKR,, AppleDisplayDcpClientMode` AddReg writes it
 * and exactly the idiom AgxwReadStartMode uses (km/AppleAgxWddmProbe.c:25),
 * NOT the Parameters subkey the release gates above use.  Any read failure,
 * wrong type, wrong length, or any value other than 1 resolves to IBOOT: a
 * driver that cannot read its own configuration must not guess into a bring-up
 * that could brick the only working display.
 */
enum apple_display_dcp_client_mode AppleDisplayDcpClientMode(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    UCHAR Buffer[FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) +
                 sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION Value =
        (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    ULONG ResultLength = 0;
    ULONG Raw = 0;
    NTSTATUS Status;

    if (Device == NULL || Device->PhysicalDeviceObject == NULL) {
        return APPLE_DISPLAY_DCP_CLIENT_IBOOT;
    }
    Status = IoOpenDeviceRegistryKey(Device->PhysicalDeviceObject,
                                     PLUGPLAY_REGKEY_DRIVER, KEY_READ, &Key);
    if (!NT_SUCCESS(Status)) {
        return APPLE_DISPLAY_DCP_CLIENT_IBOOT;
    }
    RtlInitUnicodeString(&ValueName, L"AppleDisplayDcpClientMode");
    RtlZeroMemory(Buffer, sizeof(Buffer));
    Status = ZwQueryValueKey(Key, &ValueName, KeyValuePartialInformation,
                             Buffer, sizeof(Buffer), &ResultLength);
    ZwClose(Key);
    if (!NT_SUCCESS(Status) || Value->Type != REG_DWORD ||
        Value->DataLength != sizeof(Raw) || ResultLength > sizeof(Buffer)) {
        /* A REG_SZ "1" is not a mode selection; reading it as a DWORD would
         * be reading whatever followed it. */
        return APPLE_DISPLAY_DCP_CLIENT_IBOOT;
    }
    RtlCopyMemory(&Raw, Value->Data, sizeof(Raw));
    return Raw == 1u ? APPLE_DISPLAY_DCP_CLIENT_IOMFB
                     : APPLE_DISPLAY_DCP_CLIENT_IBOOT;
}

VOID AppleDisplayPublishStartTelemetry(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ enum apple_display_start_stage Stage, _In_ NTSTATUS TerminalStatus,
    _In_ BOOLEAN Flush)
{
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    NTSTATUS Status;

    if (Device == NULL || Device->PhysicalDeviceObject == NULL) {
        return;
    }
    Device->StartTelemetry.stage = (uint32_t)Stage;
    Device->StartTelemetry.terminal_status = (int32_t)TerminalStatus;
    Device->StartTelemetry.flags &=
        APPLE_DISPLAY_START_FLAG_START_WROTE_PIXELS;
    if (Device->PostDisplayOwned) {
        Device->StartTelemetry.flags |=
            APPLE_DISPLAY_START_FLAG_POST_OWNED;
    }
    if (Device->InheritedFallbackActive) {
        Device->StartTelemetry.flags |=
            APPLE_DISPLAY_START_FLAG_FALLBACK_ACTIVE;
    }
    Device->StartTelemetry.physical_address =
        (uint64_t)Device->PostDisplayInfo.PhysicAddress.QuadPart;
    Device->StartTelemetry.width = Device->PostDisplayInfo.Width;
    Device->StartTelemetry.height = Device->PostDisplayInfo.Height;
    Device->StartTelemetry.pitch = Device->PostDisplayInfo.Pitch;
    Device->StartTelemetry.color_format =
        (uint32_t)Device->PostDisplayInfo.ColorFormat;
    Device->StartTelemetry.target_id = Device->PostDisplayInfo.TargetId;
    Device->StartTelemetry.acpi_id = Device->PostDisplayInfo.AcpiId;
    /* v2: DCP takeover evidence, refreshed on every publish. */
    Device->StartTelemetry.dcp_boot_stage =
        Device->DcpPlatform.Rtkit.BootStage;
    Device->StartTelemetry.dcp_takeover_active =
        Device->DcpTakeoverActive ? 1u : 0u;
    Device->StartTelemetry.dcp_rtkit_crashed =
        AppleDisplayRtkitPlatformHasCrashed(&Device->DcpPlatform.Rtkit)
            ? 1u : 0u;
    Device->StartTelemetry.dcp_panel_powered =
        Device->DcpPlatform.Rtkit.PanelPowered ? 1u : 0u;
    Device->StartTelemetry.dcp_timing_count =
        Device->DcpPlatform.Rtkit.TimingCount;
    Device->StartTelemetry.dcpep_callbacks_seen =
        Device->DcpPlatform.Rtkit.Dcpep.callbacks_seen;
    Device->StartTelemetry.dcpep_callbacks_declined =
        Device->DcpPlatform.Rtkit.Dcpep.callbacks_declined;
    RtlCopyMemory(&Device->StartTelemetry.dcpep_last_declined_tag,
                  Device->DcpPlatform.Rtkit.Dcpep.last_declined_tag,
                  sizeof(Device->StartTelemetry.dcpep_last_declined_tag));
    Device->StartTelemetry.swaps_submitted =
        Device->DcpPlatform.Rtkit.Swap.submitted_count;
    Device->StartTelemetry.swaps_completed =
        Device->DcpPlatform.Rtkit.Swap.completed_count;
    Device->StartTelemetry.swap_complete_input_size =
        Device->DcpPlatform.Rtkit.SwapCompleteInputSize;
    Device->StartTelemetry.swap_complete_layout =
        Device->DcpPlatform.Rtkit.SwapCompleteLayout;
    Device->StartTelemetry.dcpep_ready =
        Device->DcpPlatform.Rtkit.DcpepReady ? 1u : 0u;
    /* v6: IOMFB client-mode evidence, refreshed on every publish. */
    Device->StartTelemetry.dcp_client_mode =
        (uint32_t)Device->DcpPlatform.Rtkit.DcpClientMode;
    Device->StartTelemetry.iomfb_client_open =
        Device->DcpPlatform.Rtkit.IomfbClientOpen ? 1u : 0u;
    Device->StartTelemetry.iomfb_open_status =
        Device->DcpPlatform.Rtkit.Iomfb.open_attempted
            ? Device->DcpPlatform.Rtkit.Iomfb.open_status
            : APPLE_DISPLAY_IOMFB_OPEN_NOT_ATTEMPTED;
    Device->StartTelemetry.iomfb_open_step =
        Device->DcpPlatform.Rtkit.Iomfb.open_step;
    Device->StartTelemetry.iomfb_boot1_status =
        Device->DcpPlatform.Rtkit.Iomfb.boot1_seen
            ? Device->DcpPlatform.Rtkit.Iomfb.boot1_status
            : APPLE_DISPLAY_IOMFB_OPEN_NOT_ATTEMPTED;
    Device->StartTelemetry.iomfb_storm_handled =
        Device->DcpPlatform.Rtkit.Iomfb.callbacks_handled;
    Device->StartTelemetry.iomfb_storm_unknown =
        Device->DcpPlatform.Rtkit.Iomfb.callbacks_unknown;
    Device->StartTelemetry.iomfb_last_unknown_id =
        Device->DcpPlatform.Rtkit.Iomfb.last_unknown_id;
    if (Device->DcpPlatform.Present) {
        Device->StartTelemetry.dcpep_init_status =
            (int32_t)Device->DcpPlatform.Rtkit.DcpepInitStatus;
        if (Device->DcpPlatform.Rtkit.Dcpep.init_set_shmem_payload != 0) {
            Device->StartTelemetry.dcpep_core_status =
                Device->DcpPlatform.Rtkit.Dcpep.init_core_status;
            Device->StartTelemetry.dcpep_init_poll_count =
                Device->DcpPlatform.Rtkit.Dcpep.init_poll_count;
            Device->StartTelemetry.dcpep_init_elapsed_us =
                Device->DcpPlatform.Rtkit.Dcpep.init_elapsed_us;
            Device->StartTelemetry.dcpep_shmem_dva =
                Device->DcpPlatform.Rtkit.Dcpep.init_shmem_dva;
            Device->StartTelemetry.dcpep_set_shmem_payload =
                Device->DcpPlatform.Rtkit.Dcpep.init_set_shmem_payload;
            Device->StartTelemetry.dcpep_first_payload =
                Device->DcpPlatform.Rtkit.Dcpep.init_first_payload;
            Device->StartTelemetry.dcpep_last_payload =
                Device->DcpPlatform.Rtkit.Dcpep.init_last_payload;
            Device->StartTelemetry.dcpep_init_message_count =
                Device->DcpPlatform.Rtkit.Dcpep.init_message_count;
            Device->StartTelemetry.dcpep_init_ignored_count =
                Device->DcpPlatform.Rtkit.Dcpep.init_ignored_messages;
        }
    }

    Status = IoOpenDeviceRegistryKey(
        Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Status)) {
        return;
    }
    RtlInitUnicodeString(&ValueName,
                         APPLE_DISPLAY_START_TELEMETRY_VALUE);
    Status = ZwSetValueKey(Key, &ValueName, 0, REG_BINARY,
                           &Device->StartTelemetry,
                           (ULONG)sizeof(Device->StartTelemetry));
    if (Flush && NT_SUCCESS(Status)) {
        (void)ZwFlushKey(Key);
    }
    ZwClose(Key);
}

/* ---- runtime (present/visibility) telemetry ---- */

static VOID AppleDisplayInitializeRuntimeTelemetry(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    RtlZeroMemory(&Device->RuntimeTelemetry,
                  sizeof(Device->RuntimeTelemetry));
    Device->RuntimeTelemetry.signature =
        APPLE_DISPLAY_RUNTIME_TELEMETRY_SIGNATURE;
    Device->RuntimeTelemetry.version =
        APPLE_DISPLAY_RUNTIME_TELEMETRY_VERSION;
    Device->RuntimeTelemetry.size =
        (uint32_t)sizeof(Device->RuntimeTelemetry);
    Device->RuntimeTelemetry.last_brightness_status =
        (int32_t)STATUS_NOT_SUPPORTED;
}

/* Mirror the VidPN state the drop gate actually tests, so every snapshot
 * carries it.  Caller holds DcpRuntimeLock. */
static VOID AppleDisplayRuntimeTelemetrySyncLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    Device->RuntimeTelemetry.committed = Device->Committed ? 1u : 0u;
    Device->RuntimeTelemetry.committed_source_id =
        (uint32_t)Device->CommittedSourceId;
    Device->RuntimeTelemetry.source_visible =
        Device->SourceVisible ? 1u : 0u;
    Device->RuntimeTelemetry.desired_brightness_percent =
        Device->DesiredBrightnessPercent;
    Device->RuntimeTelemetry.desired_brightness_nits =
        Device->DesiredBrightnessNits;
    Device->RuntimeTelemetry.desired_brightness_dac =
        Device->DesiredBrightnessDac;
    Device->RuntimeTelemetry.applied_brightness_percent =
        Device->AppliedBrightnessPercent;
    Device->RuntimeTelemetry.applied_brightness_nits =
        Device->AppliedBrightnessNits;
    Device->RuntimeTelemetry.applied_brightness_dac =
        Device->AppliedBrightnessDac;
    Device->RuntimeTelemetry.brightness_update_pending =
        Device->BrightnessUpdatePending ? 1u : 0u;
}

/* Brightness rides every A408 surface transaction.  Keep the device and
 * transport copies dirty together; only the exact accepted/completed A408
 * path in RtkitPlatform is allowed to clear the transport copy. */
VOID AppleDisplayBrightnessMarkPendingLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    Device->DcpPlatform.Rtkit.BrightnessDac =
        Device->DesiredBrightnessDac;
    Device->DcpPlatform.Rtkit.BrightnessUpdatePending = TRUE;
    Device->BrightnessUpdatePending = TRUE;
}

/* Caller holds DcpRuntimeLock after a successful surface transaction. */
VOID AppleDisplayBrightnessRecordAcceptedLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (!Device->BrightnessUpdatePending ||
        Device->DcpPlatform.Rtkit.BrightnessUpdatePending) {
        return;
    }
    Device->AppliedBrightnessPercent = Device->DesiredBrightnessPercent;
    Device->AppliedBrightnessNits = Device->DesiredBrightnessNits;
    Device->AppliedBrightnessDac = Device->DesiredBrightnessDac;
    Device->BrightnessUpdatePending = FALSE;
    Device->RuntimeTelemetry.brightness_apply_count++;
}

/* Best-effort replay used by SetBrightness and D0.  A busy A408 leaves both
 * dirty bits set, and the next ordinary present carries the same desired DAC
 * and advances applied state only after that transaction is accepted. */
NTSTATUS AppleDisplayBrightnessApplyDesiredLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    NTSTATUS Status;

    if (!Device->Started || Device->ScanoutQuiescing ||
        (!Device->DcpTakeoverActive && !APPLE_DISPLAY_DIRECT_BRIGHTNESS()) ||
        !Device->BrightnessInterfaceEnabled) {
        return STATUS_DEVICE_NOT_READY;
    }
    AppleDisplayBrightnessMarkPendingLocked(Device);
#if APPLE_DISPLAY_DIRECT_SESSION
    if (APPLE_DISPLAY_DIRECT_BRIGHTNESS()) {
        /* Gate 7 items 38-40: a brightness swap, or remembered while the
         * panel is off. Clear the J414s Rtkit pending mirror so
         * RecordAccepted advances AppliedBrightnessNits/Percent truthfully. */
        Status = AppleDisplayDirectOwnerSetBrightness(
            (ULONG)Device->DesiredBrightnessNits);
        if (NT_SUCCESS(Status)) {
            Device->DcpPlatform.Rtkit.BrightnessUpdatePending = FALSE;
            AppleDisplayBrightnessRecordAcceptedLocked(Device);
        }
        return Status;
    }
#endif
    Status = AppleDisplayRtkitPlatformApplyBrightness(
        &Device->DcpPlatform.Rtkit, Device->DesiredBrightnessDac);
    AppleDisplayQueueRingWorkerLocked(Device);
    if (NT_SUCCESS(Status))
        AppleDisplayBrightnessRecordAcceptedLocked(Device);
    return Status;
}

/* Take the publishable snapshot.  Caller holds DcpRuntimeLock; the registry
 * write itself must happen OUTSIDE the lock (a fast mutex raises to
 * APC_LEVEL and Zw registry calls require PASSIVE_LEVEL). */
VOID AppleDisplayRuntimeTelemetrySnapshotLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _Out_ struct apple_display_runtime_telemetry_v1 *Snapshot)
{
    AppleDisplayRuntimeTelemetrySyncLocked(Device);
    Device->RuntimeTelemetry.publish_count++;
    *Snapshot = Device->RuntimeTelemetry;
}

VOID AppleDisplayPublishRuntimeTelemetry(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ const struct apple_display_runtime_telemetry_v1 *Snapshot,
    _In_ BOOLEAN Flush)
{
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    NTSTATUS Status;

    if (Device == NULL || Device->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    Status = IoOpenDeviceRegistryKey(
        Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Status)) {
        InterlockedIncrement(
            (volatile LONG *)&Device->RuntimeTelemetry.publish_failures);
        return;
    }
    RtlInitUnicodeString(&ValueName,
                         APPLE_DISPLAY_RUNTIME_TELEMETRY_VALUE);
    Status = ZwSetValueKey(Key, &ValueName, 0, REG_BINARY,
                           (PVOID)Snapshot, (ULONG)sizeof(*Snapshot));
    if (!NT_SUCCESS(Status)) {
        InterlockedIncrement(
            (volatile LONG *)&Device->RuntimeTelemetry.publish_failures);
    } else if (Flush) {
        (void)ZwFlushKey(Key);
    }
    ZwClose(Key);
}

static NTSTATUS AppleDisplayWriteDiagBinary(
    _In_ PAPPLE_DISPLAY_DEVICE Device, _In_z_ PCWSTR Name,
    _In_reads_bytes_(Size) const VOID *Data, _In_ ULONG Size,
    _In_ BOOLEAN Flush)
{
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    NTSTATUS Status;

    if (Device == NULL || Device->PhysicalDeviceObject == NULL ||
        Data == NULL || Size == 0 || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    Status = IoOpenDeviceRegistryKey(
        Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    RtlInitUnicodeString(&ValueName, Name);
    Status = ZwSetValueKey(Key, &ValueName, 0, REG_BINARY, (PVOID)Data, Size);
    if (Flush && NT_SUCCESS(Status)) {
        (void)ZwFlushKey(Key);
    }
    ZwClose(Key);
    return Status;
}

/* This miniport supports one fixed internal-panel adapter.  Keep the
 * diagnostic-only once-per-start gates out of APPLE_DISPLAY_DEVICE: that
 * object is embedded inside AGXW_ADAPTER and its size is a crash-dump ABI. */
static volatile LONG AppleDisplaySourceModeCensusPublished = 0;
static volatile LONG AppleDisplayTargetModeCensusPublished = 0;

static VOID AppleDisplayInitializeModeSetCensusEpoch(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    struct apple_display_source_mode_census_v1 Source;
    struct apple_display_target_mode_census_v1 Target;

    RtlZeroMemory(&Source, sizeof(Source));
    Source.signature = APPLE_DISPLAY_SOURCE_MODE_CENSUS_SIGNATURE;
    Source.version = APPLE_DISPLAY_MODE_SET_CENSUS_VERSION;
    Source.size = (uint32_t)sizeof(Source);
    RtlZeroMemory(&Target, sizeof(Target));
    Target.signature = APPLE_DISPLAY_TARGET_MODE_CENSUS_SIGNATURE;
    Target.version = APPLE_DISPLAY_MODE_SET_CENSUS_VERSION;
    Target.size = (uint32_t)sizeof(Target);
    (VOID)InterlockedExchange(&AppleDisplaySourceModeCensusPublished, 0);
    (VOID)InterlockedExchange(&AppleDisplayTargetModeCensusPublished, 0);

    /* Replace any previous StartDevice epoch's evidence before DMM begins.
     * A later first rejected set overwrites and flushes these empty records. */
    (VOID)AppleDisplayWriteDiagBinary(
        Device, APPLE_DISPLAY_SOURCE_MODE_CENSUS_VALUE, &Source,
        (ULONG)sizeof(Source), FALSE);
    (VOID)AppleDisplayWriteDiagBinary(
        Device, APPLE_DISPLAY_TARGET_MODE_CENSUS_VALUE, &Target,
        (ULONG)sizeof(Target), FALSE);
}

/* Record one DMM/monitor-probe event and publish the snapshot.  Counter and
 * LastStatus point INTO Device->RuntimeTelemetry (stable addresses); they are
 * only dereferenced under the lock.  Unflushed: these matter while the
 * machine is up and reachable, and the flushed visibility/commit events
 * bound the loss window if it is not. */
static VOID AppleDisplayRuntimeRecordDmm(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _Inout_ uint32_t *Counter,
    _Out_opt_ int32_t *LastStatus, _In_ NTSTATUS Status)
{
    struct apple_display_runtime_telemetry_v1 Snapshot;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    (*Counter)++;
    if (LastStatus != NULL) {
        *LastStatus = (int32_t)Status;
    }
    Device->RuntimeTelemetry.sampled |= APPLE_DISPLAY_RUNTIME_SAMPLED_DMM;
    AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, FALSE);
}

/* ---- cofunctionality diagnostics ----
 *
 * Raw, unmasked DMM evidence as individual REG_DWORD values under the
 * device's Device Parameters key.  These supplement the versioned ADRT ABI.
 * These exist because the 0.1.158 boot proved the DMM pivot loop is
 * invariant to every signal this driver publishes: the next round of
 * evidence must therefore come from what dxgkrnl HOLDS (the pinned modes
 * it desires, the monitor set monitor.sys actually built), not from what
 * we publish. */
VOID AppleDisplayWriteDiagValue(
    _In_ PAPPLE_DISPLAY_DEVICE Device, _In_z_ PCWSTR Name, _In_ ULONG Value,
    _In_ BOOLEAN Flush)
{
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    NTSTATUS Status;

    if (Device == NULL || Device->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    Status = IoOpenDeviceRegistryKey(
        Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Status)) {
        return;
    }
    RtlInitUnicodeString(&ValueName, Name);
    Status = ZwSetValueKey(Key, &ValueName, 0, REG_DWORD, &Value,
                           (ULONG)sizeof(Value));
    if (Flush && NT_SUCCESS(Status)) {
        (void)ZwFlushKey(Key);
    }
    ZwClose(Key);
}

/*
 * IOMFB bring-up breadcrumb sink.  Written and FLUSHED immediately BEFORE
 * each chain step is issued, so a bring-up that never returns still names
 * the dying call on the next boot:
 *
 *   AgxDiagIomfbOpenStep : 1 A401 start_signal (the boot-callback storm),
 *                          2 A426, 3 A449, 4 A456 first_client_open,
 *                          5 A411, 6 chain completed.
 *   AgxDiagIomfbBoot1Step: nested D120 chain inside step 1 -- 1 A373,
 *                          2 A445, 3 A029, 4 A466, 5 A000, 6 A463,
 *                          7 nested chain completed.
 *
 * Both are reset to 0 at every StartDevice before the knob decides, so a
 * stale record from an earlier boot can never masquerade as this boot's
 * (the dump-telemetry stale-record trap).  IRQL guard: the writer skips
 * silently above PASSIVE_LEVEL, which sacrifices breadcrumbs only on the
 * rare APC-level handoff-restore reboot, never correctness.
 */
#if AGXW_ENABLE_IOMFB_CLIENT
static VOID AppleDisplayIomfbBreadcrumbSink(_In_opt_ PVOID Context,
                                            _In_ uint32_t Chain,
                                            _In_ uint32_t Step)
{
    PAPPLE_DISPLAY_DEVICE Device = Context;

    if (Device == NULL) {
        return;
    }
    AppleDisplayWriteDiagValue(
        Device,
        Chain == ASI_DCP_IOMFB_NOTE_BOOT1 ? L"AgxDiagIomfbBoot1Step"
                                          : L"AgxDiagIomfbOpenStep",
        Step, TRUE);
}
#endif /* AGXW_ENABLE_IOMFB_CLIENT */

static VOID AppleDisplayInitializeStartTelemetry(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    RtlZeroMemory(&Device->StartTelemetry,
                  sizeof(Device->StartTelemetry));
    Device->StartTelemetry.signature =
        APPLE_DISPLAY_START_TELEMETRY_SIGNATURE;
    Device->StartTelemetry.version =
        APPLE_DISPLAY_START_TELEMETRY_VERSION;
    Device->StartTelemetry.size =
        (uint32_t)sizeof(Device->StartTelemetry);
    Device->StartTelemetry.terminal_status = (int32_t)STATUS_PENDING;
    Device->StartTelemetry.device_info_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.dcp_prepare_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.acquire_post_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.retained_discovery_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.framebuffer_map_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.initial_black_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.dart_adopt_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.dcp_takeover_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.dcp_cleanup_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.dcpep_init_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.dcpep_core_status =
        APPLE_DISPLAY_DCPEP_CORE_NOT_ATTEMPTED;
}

/* Caller holds DcpRuntimeLock and has already rejected live v2 mappings.
 * BasicDisplay/next-owner handoff must never inherit a powered-off panel or
 * a half-booted firmware epoch. Boot and SetPanelPower both republish the
 * configured inherited surface before RTKit is quiesced for release. */
NTSTATUS AppleDisplayRestoreInheritedForHandoffLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    NTSTATUS Status;
    BOOLEAN Crashed;

    if (!Device->DcpTakeoverActive) {
        return STATUS_SUCCESS;
    }
    Crashed = AppleDisplayRtkitPlatformHasCrashed(
        &Device->DcpPlatform.Rtkit);
    if (!Device->DcpPlatform.Rtkit.QuiesceComplete) {
        Status = AppleDisplayRtkitPlatformQuiesce(
            &Device->DcpPlatform.Rtkit);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }
    if (!Device->DcpPlatform.Rtkit.IbootReady || Crashed) {
        /* BasicDisplay/next-owner handoff only needs the inherited framebuffer
         * republished before RTKit quiesces. Always use the proven iBoot path
         * at 60 Hz rather than re-entering IOMFB/A412 on recovery or teardown. */
        Device->DcpPlatform.Rtkit.DcpClientMode =
            APPLE_DISPLAY_DCP_CLIENT_IBOOT;
        Status = AppleDisplayRtkitPlatformBoot(
            &Device->DcpPlatform.Rtkit, FALSE);
    } else if (!Device->DcpPlatform.Rtkit.PanelPowered ||
               !Device->DcpPlatform.Rtkit.SurfacePublished) {
        Status = AppleDisplayRtkitPlatformSetPanelPower(
            &Device->DcpPlatform.Rtkit, TRUE);
    } else {
        Status = STATUS_SUCCESS;
    }
    if (NT_SUCCESS(Status)) {
        asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    }
    return Status;
}

/* Caller holds DcpRuntimeLock and has already closed new scanout admission.
 * Powering the panel off before RTKit quiesce is the physical retirement proof
 * for accepted cursor pages and every transaction whose D589/D592 was lost.
 * The later handoff boot republishes only the driver-owned inherited surface. */
NTSTATUS AppleDisplayEnsureRetirementBarrierLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ BOOLEAN AllowFailedStartStop)
{
    NTSTATUS Status;

    if (Device == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Device->DcpTakeoverActive)
        return STATUS_SUCCESS;
    if (Device->ScanoutQuiesced &&
        Device->DcpPlatform.Rtkit.QuiesceComplete)
        return STATUS_SUCCESS;
    if (!Device->DcpPlatform.Rtkit.Initialized)
        return STATUS_DEVICE_BUSY;
    /* Quiesce owns the full partial-Boot decision. Before POWER it can release
     * an unbooted transport directly. After a possibly accepted POWER=TRUE it
     * uses the AFK service gate to obtain an acknowledged OFF barrier. Keeping
     * those cases in one state machine avoids rejecting a retry merely because
     * Boot never reached IbootReady or even the RTKit booted boundary. */
    if (!Device->DcpPlatform.Rtkit.QuiesceComplete) {
        Status = AllowFailedStartStop
                     ? AppleDisplayRtkitPlatformQuiesceFailedStart(
                           &Device->DcpPlatform.Rtkit)
                     : AppleDisplayRtkitPlatformQuiesce(
                           &Device->DcpPlatform.Rtkit);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    if (!Device->DcpPlatform.Rtkit.QuiesceComplete ||
        Device->DcpPlatform.Rtkit.Swap.quiesced == 0u)
        return STATUS_DEVICE_BUSY;
    asi_disp_scanout_state_retire_all(&Device->ScanoutState);
    Device->ScanoutQuiesced = TRUE;
    return STATUS_SUCCESS;
}

/* Caller holds DcpRuntimeLock with ScanoutQuiescing already sticky. The first
 * quiesce retires every external page. The handoff boot then publishes the
 * inherited surface, and the final quiesce stops all firmware and MMIO users
 * while the display engine continues scanning that surface. */
static NTSTATUS AppleDisplayPrepareFinalHandoffLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ BOOLEAN BlackInherited,
    _In_ BOOLEAN AllowFailedStartStop)
{
    BOOLEAN HandoffCommitted;
    BOOLEAN HadTakeover;
    BOOLEAN HadIomfbClient;
    BOOLEAN HadSurfacePublished;
    NTSTATUS Status;

    HadTakeover = Device->DcpTakeoverActive;
    /* A failed A401 can already have changed firmware state before open. */
    HadIomfbClient = Device->DcpPlatform.Rtkit.IomfbClientActive ||
                     Device->DcpPlatform.Rtkit.IomfbClientOpen;
    HadSurfacePublished = Device->DcpPlatform.Rtkit.SurfacePublished;
    /* ScanoutQuiesced is set by the first panel-off barrier and is not reset
     * until a new Start epoch. Combined with takeover ownership being cleared,
     * it records that a prior attempt already published the inherited surface
     * and entered the final handoff quiesce. */
    HandoffCommitted = !HadTakeover && Device->ScanoutQuiesced &&
                       Device->DcpPlatform.Rtkit.Initialized &&
                       !Device->DcpPlatform.Rtkit.QuiesceComplete;
    Status = AppleDisplayEnsureRetirementBarrierLocked(
        Device, AllowFailedStartStop);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = AppleDisplayReleaseCursorLocked(Device);
    if (!NT_SUCCESS(Status))
        return Status;
    if (BlackInherited && Device->FrameBuffer.base != NULL) {
        Device->SourceVisible = FALSE;
        Status = AppleDisplayBlackInheritedFrameBuffer(Device);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    if (AllowFailedStartStop && !BlackInherited &&
        !HadIomfbClient && !HadSurfacePublished &&
        Device->DcpPlatform.Rtkit.InheritedScanoutRetained &&
        Device->DcpPlatform.Rtkit.QuiesceComplete) {
        /* Failed-Start quiesce already stopped firmware with the inherited
         * scanout retained on the lit panel before IOMFB/A412 touched the
         * display pipe. Skip the redundant recovery re-boot. */
        asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    } else {
        Status = AppleDisplayRestoreInheritedForHandoffLocked(Device);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    /* The inherited surface is now the physical owner. Commit that handoff
     * before the final quiesce, because the transport may stop successfully
     * and still retain DART cleanup after an invalidate failure. A retry must
     * resume cleanup through PlatformRelease, not try to boot the stopped DCP
     * merely to recreate a retirement barrier that already completed. */
    Device->DcpTakeoverActive = FALSE;
    if ((HadTakeover || HandoffCommitted) &&
        !Device->DcpPlatform.Rtkit.QuiesceComplete) {
        Status = AppleDisplayRtkitPlatformQuiesceForHandoff(
            &Device->DcpPlatform.Rtkit);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    if (BlackInherited && Device->FrameBuffer.base != NULL)
        Device->SourceVisible = TRUE;
    return STATUS_SUCCESS;
}

/* StartDevice has already closed external admission. A failed or incomplete
 * takeover must restore the inherited surface before releasing DCP, DART, or
 * the async reader. The ownership latch and handoff phase remain intact on
 * every failure so the next Start/Stop/Remove call resumes the same cleanup. */
static NTSTATUS AppleDisplayCleanupStartTakeover(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    NTSTATUS Status;

    if (Device == NULL)
        return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->ScanoutQuiescing = TRUE;
    AppleDisplayCursorCloseAdmissionLocked(Device);
    (VOID)AppleDisplayInterfaceCloseAdmission(Device);
    if (!IsListEmpty(&Device->ScanoutList) ||
        Device->ScanoutState.active_handle != NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_BUSY;
    }
    Status = AppleDisplayPrepareFinalHandoffLocked(
        Device, FALSE, TRUE);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = AppleDisplayStopAsyncConsumers(Device);
    if (!NT_SUCCESS(Status))
        return Status;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Status = AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
    if (NT_SUCCESS(Status))
        asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return Status;
}

/* Caller holds DcpRuntimeLock. Visibility is a hardware truth, not just a
 * WDDM bookkeeping bit: an external v2 surface must stop scanning before a
 * source can become invisible. The inherited surface is always the safe
 * restoration target, and black pixels are the only POST-only blanking
 * mechanism. */
NTSTATUS AppleDisplaySetSourceVisibilityLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN Visible)
{
    NTSTATUS Status;

    Visible = Visible != FALSE ? TRUE : FALSE;
    if (Visible) {
        if (!Device->Committed ||
            Device->AdapterPowerState != PowerDeviceD0) {
            return STATUS_DEVICE_NOT_READY;
        }
        if (Device->DcpTakeoverActive) {
            if (AppleDisplayRtkitPlatformHasCrashed(
                    &Device->DcpPlatform.Rtkit)) {
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
            /* Source scanning state is distinct from target power. A
             * PathPoweredOff commit can legitimately be followed by
             * visibility/presents while the panel stays off; child D0 will
             * republish the configured surface. */
            if (!Device->DcpPlatform.Rtkit.IbootReady) {
                return STATUS_DEVICE_NOT_READY;
            }
        }
        if (!Device->SourceVisible) {
            /* Hidden-source presents are intentionally dropped after the
             * physical surface is blacked. The first present after a show
             * must therefore rebuild the entire image; its dirty/move list
             * is only a delta against pixels we no longer retain. */
            Device->FullscreenPresentPending = TRUE;
        }
        Device->SourceVisible = TRUE;
#if APPLE_DISPLAY_DIRECT_SESSION
        if (AppleDisplayDirectOwnerActive())
            AppleDisplayDirectCursorSetSourceVisible(TRUE);
#endif
        return AppleDisplayReplayCursorLocked(Device);
    }
    /* Visibility FALSE is an ownership handoff. Publish the driver-owned
     * inherited surface before allowing dxgkrnl to retire the withdrawn user
     * primary, then record the source hidden. Returning success while leaving
     * the old primary active violates the DDI and strands its scanout refs.
     *
     * Do NOT black it on the way. Blacking here is what makes a taskbar flyout
     * darken the whole panel: Windows hides the source while Search or Start is
     * up, we hand the panel a zeroed framebuffer, and presents are refused
     * further down (STATUS_DEVICE_NOT_READY while !SourceVisible), so the
     * screen stays dark for exactly as long as the flyout is open. Search holds
     * the source hidden throughout, which is why it never rendered once; Start
     * is intermittent because whether it hides the source depends on how it
     * opens.
     *
     * The handoff itself is still required and still happens -- the inherited
     * surface is published below, so the withdrawn primary's scanout refs are
     * released exactly as the DDI demands. Only the erase is dropped, so the
     * panel keeps the last image it was given instead of going black. This is
     * the same correction as StopDevice in 0.1.755: on this platform nothing
     * else is bound to the head, so erasing the framebuffer does not hand the
     * screen over, it destroys it. */
    if (Device->ScanoutState.active_handle != NULL) {
        if (!Device->DcpTakeoverActive ||
            !Device->DcpPlatform.InheritedFramebufferReady) {
            return STATUS_DEVICE_NOT_READY;
        }
        Status = AppleDisplayRtkitPlatformPublishVisibilitySurface(
            &Device->DcpPlatform.Rtkit,
            Device->DcpPlatform.InheritedFramebufferDva,
            Device->FrameBuffer.stride, Device->FrameBuffer.width,
            Device->FrameBuffer.height);
        AppleDisplayQueueRingWorkerLocked(Device);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        AppleDisplayBrightnessRecordAcceptedLocked(Device);
        asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    }
    Device->SourceVisible = FALSE;
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerActive())
        AppleDisplayDirectCursorSetSourceVisible(FALSE);
#endif
    return AppleDisplayReplayCursorLocked(Device);
}

/* ---- device lifecycle ---- */

static VOID AppleDisplayChildConnectTimerDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    PAPPLE_DISPLAY_DEVICE Device =
        (PAPPLE_DISPLAY_DEVICE)DeferredContext;
    DXGK_CHILD_STATUS ChildStatus;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    if (Device == NULL ||
        !ExAcquireRundownProtection(&Device->ChildConnectRundown)) {
        return;
    }
    if (InterlockedCompareExchange(
            &Device->ChildConnectState,
            APPLE_DISPLAY_CHILD_CONNECT_ANNOUNCING,
            APPLE_DISPLAY_CHILD_CONNECT_TIMER_ARMED) !=
        APPLE_DISPLAY_CHILD_CONNECT_TIMER_ARMED) {
        ExReleaseRundownProtection(&Device->ChildConnectRundown);
        return;
    }
    if (!Device->Started ||
        Device->DxgkInterface.Size < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbIndicateChildStatus) ||
        Device->DxgkInterface.DeviceHandle == NULL ||
        Device->DxgkInterface.DxgkCbIndicateChildStatus == NULL) {
        (VOID)InterlockedExchange(
            &Device->ChildConnectLastStatus,
            (LONG)STATUS_DEVICE_NOT_READY);
        (VOID)InterlockedExchange(
            &Device->ChildConnectState,
            APPLE_DISPLAY_CHILD_CONNECT_FAILED);
        ExReleaseRundownProtection(&Device->ChildConnectRundown);
        return;
    }

    RtlZeroMemory(&ChildStatus, sizeof(ChildStatus));
    ChildStatus.Type = StatusConnection;
    ChildStatus.ChildUid = APPLE_DISPLAY_CHILD_UID;
    ChildStatus.HotPlug.Connected = TRUE;
    /* Publish the new truth before calling dxgkrnl.  The callback may
     * synchronously query the child and must receive the same answer. */
    (VOID)InterlockedExchange(&Device->ChildConnected, 1);
    Status = Device->DxgkInterface.DxgkCbIndicateChildStatus(
        Device->DxgkInterface.DeviceHandle, &ChildStatus);
    (VOID)InterlockedExchange(
        &Device->ChildConnectLastStatus, (LONG)Status);
    if (NT_SUCCESS(Status)) {
        (VOID)InterlockedExchange(
            &Device->ChildConnectState,
            APPLE_DISPLAY_CHILD_CONNECT_CONNECTED);
    } else {
        (VOID)InterlockedExchange(&Device->ChildConnected, 0);
        (VOID)InterlockedExchange(
            &Device->ChildConnectState,
            APPLE_DISPLAY_CHILD_CONNECT_FAILED);
    }
    ExReleaseRundownProtection(&Device->ChildConnectRundown);
}

static VOID AppleDisplayQuiesceChildConnect(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device == NULL) {
        return;
    }
    (VOID)InterlockedExchange(
        &Device->ChildConnectState,
        APPLE_DISPLAY_CHILD_CONNECT_OFFLINE);
    (VOID)InterlockedExchange(&Device->ChildConnected, 0);
    (VOID)KeCancelTimer(&Device->ChildConnectTimer);
    (VOID)KeRemoveQueueDpc(&Device->ChildConnectTimerDpc);
    if (InterlockedCompareExchange(
            &Device->ChildConnectRundownCompleted, 1, 0) == 0) {
        ExWaitForRundownProtectionRelease(&Device->ChildConnectRundown);
    }
    /* A DPC that had already transitioned to ANNOUNCING can publish its
     * callback result after the first OFFLINE writes.  Rundown completion is
     * the point after which the teardown postcondition can be made final. */
    (VOID)InterlockedExchange(
        &Device->ChildConnectState,
        APPLE_DISPLAY_CHILD_CONNECT_OFFLINE);
    (VOID)InterlockedExchange(&Device->ChildConnected, 0);
    (VOID)InterlockedExchange(
        &Device->ChildConnectLastStatus,
        (LONG)STATUS_DEVICE_NOT_READY);
}

static NTSTATUS AppleDisplayInitializeDeviceStorage(
    _Out_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ PDEVICE_OBJECT PhysicalDeviceObject)
{
    if (Device == NULL || PhysicalDeviceObject == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(Device, sizeof(*Device));
    (VOID)InterlockedExchange(
        &Device->InterfaceReferenceCount,
        APPLE_DISPLAY_INTERFACE_CLOSED);
    Device->PhysicalDeviceObject = PhysicalDeviceObject;
    ExInitializeFastMutex(&Device->DcpRuntimeLock);
    if (InterlockedCompareExchange(
            &AppleDisplayCursorDdiRundownState, 0, 0) == 0 &&
        AppleDisplayCursor.Owner == NULL) {
        KeInitializeSpinLock(&AppleDisplayCursorLock);
    }
    InitializeListHead(&Device->ScanoutList);
    asi_disp_scanout_state_init(&Device->ScanoutState);
    KeInitializeSpinLock(&Device->PresentEventLock);
    (VOID)InterlockedExchange(&Device->PresentCallbackGate,
                              APPLE_DISPLAY_CALLBACK_CLOSED);
    KeInitializeTimerEx(&Device->ChildConnectTimer, NotificationTimer);
    KeInitializeDpc(&Device->ChildConnectTimerDpc,
                    AppleDisplayChildConnectTimerDpc, Device);
    ExInitializeRundownProtection(&Device->ChildConnectRundown);
    (VOID)InterlockedExchange(
        &Device->ChildConnectRundownCompleted, 0);
    (VOID)InterlockedExchange(
        &Device->ChildConnectState,
        APPLE_DISPLAY_CHILD_CONNECT_OFFLINE);
    (VOID)InterlockedExchange(&Device->ChildConnected, 0);
    (VOID)InterlockedExchange(
        &Device->ChildConnectLastStatus,
        (LONG)STATUS_DEVICE_NOT_READY);
    Device->AdapterPowerState = PowerDeviceD0;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayAddDevice(_In_ const PDEVICE_OBJECT PhysicalDeviceObject,
                                      _Outptr_ PVOID *MiniportDeviceContext)
{
    PAPPLE_DISPLAY_DEVICE Device;
    NTSTATUS Status;

    if (PhysicalDeviceObject == NULL || MiniportDeviceContext == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Device = (PAPPLE_DISPLAY_DEVICE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*Device), APPLE_DISPLAY_POOL_TAG);
    if (Device == NULL) {
        return STATUS_NO_MEMORY;
    }
    /* ExAllocatePool2 deliberately returns uninitialized storage.  Every
     * lifecycle and fail-closed decision below depends on NULL/FALSE being
     * the initial state, especially FrameBufferVa and PostDisplayOwned. */
    Status = AppleDisplayInitializeDeviceStorage(Device,
                                                 PhysicalDeviceObject);
    if (!NT_SUCCESS(Status)) {
        ExFreePoolWithTag(Device, APPLE_DISPLAY_POOL_TAG);
        return Status;
    }
    *MiniportDeviceContext = Device;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayStartDevice(_In_ const PVOID MiniportDeviceContext,
                                        _In_ PDXGK_START_INFO DxgkStartInfo,
                                        _In_ PDXGKRNL_INTERFACE DxgkInterface,
                                        _Out_ PULONG NumberOfVideoPresentSources,
                                        _Out_ PULONG NumberOfChildren)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    NTSTATUS Status;
    NTSTATUS AcquireStatus;
    PHYSICAL_ADDRESS RetainedPhysical;
    uint64_t RetainedDva = 0;
    uint64_t RetainedLength = 0;
    uint32_t RefreshHz;
    BOOLEAN TakeoverActive = FALSE;
    BOOLEAN AllowFailedStartStop;
    BOOLEAN Fixed120Enabled;
    BOOLEAN BrightnessV1Enabled;

    UNREFERENCED_PARAMETER(DxgkStartInfo);

    if (Device == NULL || DxgkInterface == NULL ||
        NumberOfVideoPresentSources == NULL || NumberOfChildren == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (Device->Started && !Device->ScanoutQuiescing) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_INVALID_DEVICE_STATE;
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayInitializeStartTelemetry(Device);

    /* Complete any retained Stop or failed-Start teardown before resetting
     * per-start state. This is the same ordered phase machine as StopDevice:
     * close publication, restore inherited scanout, drain all async readers,
     * then retry the idempotent platform release. */
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->ScanoutQuiescing = TRUE;
    AppleDisplayCursorCloseAdmissionLocked(Device);
    (VOID)AppleDisplayInterfaceCloseAdmission(Device);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayClosePresentCallback(Device);

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    /* Only an incomplete Start owns the narrow failed-Start physical-stop
     * escape. A live prior epoch that is retrying normal Stop cleanup must
     * preserve its stronger panel-off retirement requirement. */
    AllowFailedStartStop = Device->Started ? FALSE : TRUE;
    if (!IsListEmpty(&Device->ScanoutList) ||
        Device->ScanoutState.active_handle != NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_ENTERED,
            STATUS_DEVICE_BUSY, TRUE);
        return STATUS_DEVICE_BUSY;
    }
    Status = AppleDisplayPrepareFinalHandoffLocked(
        Device, FALSE, AllowFailedStartStop);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    if (!NT_SUCCESS(Status)) {
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_ENTERED, Status, TRUE);
        return Status;
    }
    Status = AppleDisplayStopAsyncConsumers(Device);
    if (!NT_SUCCESS(Status)) {
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_ENTERED, Status, TRUE);
        return Status;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Status = AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
    if (NT_SUCCESS(Status)) {
        Device->Started = FALSE;
        Device->DcpTakeoverActive = FALSE;
        asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    if (!NT_SUCCESS(Status)) {
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_ENTERED, Status, TRUE);
        return Status;
    }
    AppleDisplayUnmapFrameBuffer(Device);
    Status = AppleDisplayRingWorkerInitialize(Device);
    if (!NT_SUCCESS(Status)) {
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_ENTERED, Status, TRUE);
        return Status;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->ScanoutQuiescing = FALSE;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);

    Fixed120Enabled = AppleDisplayFixed120Enabled(Device);
    /* Runtime counters are per-start: a StopDevice -> StartDevice cycle
     * must not carry stale present/visibility history into the new epoch. */
    AppleDisplayInitializeRuntimeTelemetry(Device);
    AppleDisplayInitializeModeSetCensusEpoch(Device);
    BrightnessV1Enabled = AppleDisplayBrightnessV1Enabled(Device);
    Device->BrightnessMaximumNits = ASI_DISP_J414S_MAX_SDR_NITS;
    Device->DesiredBrightnessNits = ASI_DISP_BRIGHTNESS_DEFAULT_NITS;
    Device->DesiredBrightnessDac = ASI_DISP_BRIGHTNESS_DEFAULT_DAC;
    if (asi_disp_brightness_nits_to_percent(
            Device->DesiredBrightnessNits, Device->BrightnessMaximumNits,
            &Device->DesiredBrightnessPercent) !=
        ASI_DISP_BRIGHTNESS_OK) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Device->AppliedBrightnessPercent = Device->DesiredBrightnessPercent;
    Device->AppliedBrightnessNits = Device->DesiredBrightnessNits;
    Device->AppliedBrightnessDac = Device->DesiredBrightnessDac;
    Device->BrightnessV1Configured = BrightnessV1Enabled;
    Device->BrightnessInterfaceEnabled = FALSE;
    Device->BrightnessUpdatePending = FALSE;
    Device->PostDisplayOwned = FALSE;
    Device->InheritedFallbackActive = FALSE;
    Device->ActiveRefreshHz = 0;
    Device->ActiveRefreshMilliHz = 0;
    Device->ActiveVsyncPeriod100ns = 0;
    Device->ActiveDcpTimingFps16_16 = 0;
    Device->ActiveFixed120Enabled = FALSE;
    Device->D589CompletionProven = FALSE;
    (VOID)InterlockedExchange(&Device->RefreshResumeSuccessCount, 0);
    (VOID)InterlockedExchange(&Device->RefreshResumeRateMismatchCount, 0);
    (VOID)InterlockedExchange(&Device->RefreshResumeLastStatus,
                              (LONG)STATUS_NOT_SUPPORTED);
    (VOID)InterlockedExchange(&Device->RefreshResumeSelectedFps16_16, 0);
    RtlZeroMemory(&Device->PostDisplayInfo,
                  sizeof(Device->PostDisplayInfo));
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_ENTERED, STATUS_PENDING, TRUE);

    Device->DxgkInterface = *DxgkInterface;
    /* Disarmed until the boot handshake is done. That handshake is a sequence
     * of synchronous request/reply exchanges driven from PASSIVE, and it owns
     * the FIFO for its duration. */
    AppleDisplayDcpepRingAttach(NULL);
    if (Device->EmbeddedResourceInventoryReady) {
        /* The unified AppleAgxWddm owner has already called
         * DxgkCbGetDeviceInformation and validated/copied the complete
         * translated-resource inventory before touching AGX hardware.
         * Reissuing that callback from the embedded display consumer is not
         * only redundant: target dxgkrnl 26200 rejects the second invocation
         * during the same StartDevice transaction with
         * STATUS_INVALID_PARAMETER. The embedded path consumes only the
         * normalized inventory below, so the outer owner remains the sole
         * callback consumer. */
        RtlZeroMemory(&Device->DeviceInfo, sizeof(Device->DeviceInfo));
        Status = STATUS_SUCCESS;
    } else {
        Status = DxgkInterface->DxgkCbGetDeviceInformation(
            DxgkInterface->DeviceHandle, &Device->DeviceInfo);
    }
    Device->StartTelemetry.device_info_status = (int32_t)Status;
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_DEVICE_INFO,
        NT_SUCCESS(Status) ? STATUS_PENDING : Status, !NT_SUCCESS(Status));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

#if APPLE_DISPLAY_DIRECT_SESSION
    if (Device == AppleDisplayDirectEmbeddedDevice) {
        BOOLEAN J813Handled = TRUE;
        /* Mark before entering any probe/session code, including failure
         * paths. OwnerActive()==FALSE does not prove that no MMIO occurred. */
        Status = AppleDisplayDirectEmbeddedEnter(Device);
        if (!NT_SUCCESS(Status)) return Status;
        Status = AppleDisplayDirectPlatformProbeInventoryStart(
            Device->PhysicalDeviceObject, AppleDisplayDirectEmbeddedMemory,
            ASI_DIRECT_RESOURCE_COUNT, &J813Handled);
        if (J813Handled || !NT_SUCCESS(Status)) return Status;
    } else
#endif
    if (!Device->EmbeddedResourceInventoryReady) {
        BOOLEAN J813Handled = FALSE;

        /* J813 (ACPI\AURA8180) stage 1: the read-only DCP probe. It always
         * fails StartDevice before AcquirePostDisplayOwnership, so the J813
         * keeps BasicDisplay. See DIRECT-DISPLAY-PLAN.md. */
        Status = AppleDisplayDirectPlatformProbeStart(
            Device->PhysicalDeviceObject,
            Device->DeviceInfo.TranslatedResourceList, &J813Handled);
        if (J813Handled) {
            Device->StartTelemetry.dcp_prepare_status = (int32_t)Status;
            AppleDisplayPublishStartTelemetry(
                Device, APPLE_DISPLAY_START_STAGE_DCP_PREPARE, Status, TRUE);
            return Status;
        }
    }
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerActive()) {
        /* J813 gate 6 owns the DCP: no J414s resource parsing and no second
         * RTKit boot; continue on the resourceless inherited-framebuffer
         * rung (DIRECT-GATE-FAILURE-MODEL.md item 35). */
        Status = STATUS_NOT_FOUND;
    } else
#endif
    if (Device->EmbeddedResourceInventoryReady) {
        Status = AppleDisplayDcpPlatformPrepareInventory(
            &Device->EmbeddedResourceInventory, &Device->DcpPlatform);
    } else {
        Status = AppleDisplayDcpPlatformPrepare(
            Device->DeviceInfo.TranslatedResourceList,
            &Device->DcpPlatform);
    }
    Device->StartTelemetry.dcp_prepare_status = (int32_t)Status;
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_DCP_PREPARE,
        (NT_SUCCESS(Status) || Status == STATUS_NOT_FOUND) ? STATUS_PENDING
                                                           : Status,
        (!NT_SUCCESS(Status) && Status != STATUS_NOT_FOUND));
    if (Status == STATUS_NOT_FOUND) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplay: resourceless inherited-framebuffer rung\n");
    } else if (!NT_SUCCESS(Status)) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleDisplay: invalid J414s DCP resource inventory "
                   "status=%x\n",
                   Status);
        return Status;
    } else {
        AppleDisplayRtkitPlatformSetSwapEventCallback(
            &Device->DcpPlatform.Rtkit, AppleDisplayRtkitSwapEvent, Device);
        Device->ScanoutQuiescing = FALSE;
        Device->ScanoutQuiesced = FALSE;
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplay: mapped J414s DCP resources "
                   "(transport=polling, irq-resources=%s), "
                   "DART5 root=%llx DART0 root=%llx pa-width=%u/%u\n",
                   Device->DcpPlatform.InterruptsReady ? "validated-unused" :
                                                         "absent",
                   Device->DcpPlatform.DcpDart.Snapshot.root_physical,
                   Device->DcpPlatform.ScanoutDart.Snapshot.root_physical,
                   (ULONG)Device->DcpPlatform.DcpDart.Snapshot.pa_width,
                   (ULONG)Device->DcpPlatform.ScanoutDart.Snapshot.pa_width);
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplay: ASC CPU inherited %s; RTKit callbacks "
                   "initialized without wake traffic\n",
                   Device->DcpPlatform.Rtkit.CpuWasRunning ? "running" :
                                                              "stopped");
    }

    /*
     * Take over the boot display.  On this platform the boot display is the
     * Mu GOP framebuffer (SimpleFbDxe one-mode GOP over m1n1's boot-args
     * video rewrite).  If the callback fails -- FIRST-HARDWARE-RUN RISK:
     * whether dxgkrnl grants POST ownership to an ACPI-enumerated adapter
     * that is not ROOT\BasicDisplay is exactly what the first boot must
     * prove -- we fail StartDevice cleanly, BasicDisplay keeps the panel,
     * and the system keeps its working display (do-not-regress rule).
     */
    /*
     * Acquire the boot (POST) display for the seamless handoff.  0.1.186 proved
     * on hardware that POST ownership is IRRELEVANT to the 0x113: skipping it
     * (source=RETAINED_DART, framebuffer mapped, geometry correct) STILL
     * bugchecked, because the "live path" dxgkrnl checks is the source0->target0
     * binding it builds for any connected monitor, not a POST/commit flag.  So we
     * keep the normal POST handoff; the real fix is SupportSmoothRotation=FALSE
     * (see DRIVERCAPS), which stops dxgkrnl seeding Offset0 so the fatal rotation
     * setter is never called at all.
     */
    AcquireStatus = DxgkInterface->DxgkCbAcquirePostDisplayOwnership(
        DxgkInterface->DeviceHandle, &Device->PostDisplayInfo);
    Device->StartTelemetry.acquire_post_status = (int32_t)AcquireStatus;
    if (NT_SUCCESS(AcquireStatus) && Device->PostDisplayInfo.Width != 0) {
        if (Device->DcpPlatform.Inventory.boot_framebuffer_present &&
            !asi_disp_boot_framebuffer_matches(
                &Device->DcpPlatform.Inventory,
                (uint64_t)Device->PostDisplayInfo.PhysicAddress.QuadPart,
                Device->PostDisplayInfo.Pitch,
                Device->PostDisplayInfo.Height)) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: POST framebuffer does not match "
                       "firmware ownership resource pa=%llx pitch=%lu "
                       "height=%lu resource=%llx/+%llx\n",
                       Device->PostDisplayInfo.PhysicAddress.QuadPart,
                       Device->PostDisplayInfo.Pitch,
                       Device->PostDisplayInfo.Height,
                       Device->DcpPlatform.Inventory.boot_framebuffer.start,
                       Device->DcpPlatform.Inventory.boot_framebuffer.length);
            (void)AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
            AppleDisplayPublishStartTelemetry(
                Device, APPLE_DISPLAY_START_STAGE_POST_ACQUIRE,
                STATUS_DEVICE_CONFIGURATION_ERROR, TRUE);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Device->PostDisplayOwned = TRUE;
        Device->StartTelemetry.source = APPLE_DISPLAY_START_SOURCE_POST;
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_POST_ACQUIRE,
            STATUS_PENDING, TRUE);
    } else if (Device->DcpPlatform.Present) {
        /* WDDM says a driver must initialize its display when POST acquire
         * fails. On J414s the one current scanout is recoverable without a
         * guessed address: m1n1 retained the same physically contiguous
         * framebuffer at the same DVA in DCP SID5 and DISP0 SID0. Accept
         * exactly one common run large enough for the pinned mode. */
        {
            BOOLEAN IsT6000 = Device->DcpPlatform.DcpDart.IsT6000;
            uint64_t MinFbSize = IsT6000
                                     ? ((uint64_t)ASI_DISP_J516C_STRIDE *
                                        ASI_DISP_J516C_HEIGHT)
                                     : ASI_DISP_J414S_FB_SIZE;
            Status = AppleDisplayDcpPlatformDiscoverInheritedFramebuffer(
                &Device->DcpPlatform, MinFbSize,
                &RetainedPhysical, &RetainedDva, &RetainedLength);
            Device->StartTelemetry.retained_discovery_status = (int32_t)Status;
            Device->StartTelemetry.retained_device_address = RetainedDva;
            Device->StartTelemetry.retained_mapped_length = RetainedLength;
            if (NT_SUCCESS(Status)) {
                RtlZeroMemory(&Device->PostDisplayInfo,
                              sizeof(Device->PostDisplayInfo));
                Device->PostDisplayInfo.Width =
                    IsT6000 ? ASI_DISP_J516C_WIDTH : ASI_DISP_J414S_WIDTH;
                Device->PostDisplayInfo.Height =
                    IsT6000 ? ASI_DISP_J516C_HEIGHT : ASI_DISP_J414S_HEIGHT;
                Device->PostDisplayInfo.Pitch =
                    IsT6000 ? ASI_DISP_J516C_STRIDE : ASI_DISP_J414S_STRIDE;
            }
        }
        if (NT_SUCCESS(Status)) {
            Device->PostDisplayInfo.ColorFormat = D3DDDIFMT_A8R8G8B8;
            Device->PostDisplayInfo.PhysicAddress = RetainedPhysical;
            Device->PostDisplayInfo.TargetId = D3DDDI_ID_UNINITIALIZED;
            Device->PostDisplayInfo.AcpiId = 0;
            Device->InheritedFallbackActive = TRUE;
            Device->StartTelemetry.source =
                APPLE_DISPLAY_START_SOURCE_RETAINED_DART;
            AppleDisplayPublishStartTelemetry(
                Device, APPLE_DISPLAY_START_STAGE_RETAINED_DISCOVERY,
                STATUS_PENDING, TRUE);
        }
    } else {
        Status = STATUS_NOT_FOUND;
        Device->StartTelemetry.retained_discovery_status = (int32_t)Status;
    }
    if (!Device->PostDisplayOwned && !Device->InheritedFallbackActive) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleDisplay: AcquirePostDisplayOwnership FAILED "
                   "status=%x width=%lu; retained fallback status=%x; "
                   "leaving BasicDisplay\n",
                   AcquireStatus, Device->PostDisplayInfo.Width, Status);
        (void)AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_RETAINED_DISCOVERY,
            STATUS_UNSUCCESSFUL, TRUE);
        return STATUS_UNSUCCESSFUL;
    }

    Status = AppleDisplayMapFrameBuffer(Device);
    Device->StartTelemetry.framebuffer_map_status = (int32_t)Status;
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_FRAMEBUFFER_MAP,
        NT_SUCCESS(Status) ? STATUS_PENDING : Status, !NT_SUCCESS(Status));
    if (!NT_SUCCESS(Status)) {
        /* Ownership was acquired even though start cannot continue.  Keep
         * that fact until dxgkrnl calls the release DDI so it receives the
         * exact POST geometry instead of a false headless record. */
        (void)AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
        return Status;
    }
    /* A successful WDDM 1.2 PnP start must keep sync running while exposing
     * black pixels until dxgkrnl makes the first source visible.  Set the
     * software truth before clearing so no callback can infer visibility
     * from stale state on a StopDevice -> StartDevice restart. */
    Device->SourceVisible = FALSE;
    if (Device->PostDisplayOwned) {
        Status = AppleDisplayBlackInheritedFrameBuffer(Device);
        Device->StartTelemetry.initial_black_status = (int32_t)Status;
        if (NT_SUCCESS(Status)) {
            Device->StartTelemetry.flags |=
                APPLE_DISPLAY_START_FLAG_START_WROTE_PIXELS;
        }
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_INITIAL_BLACK,
            NT_SUCCESS(Status) ? STATUS_PENDING : Status,
            !NT_SUCCESS(Status));
        if (!NT_SUCCESS(Status)) {
            AppleDisplayUnmapFrameBuffer(Device);
            (void)AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
            return Status;
        }
    } else {
        /* BasicDisplay can still be presenting while dxgkrnl completes the
         * separate-adapter transition. Merely map and validate at start;
         * the first OS visibility/commit path is the ownership boundary for
         * pixel writes on this fallback. */
        Device->StartTelemetry.initial_black_status =
            (int32_t)STATUS_NOT_SUPPORTED;
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_INITIAL_BLACK,
            STATUS_PENDING, TRUE);
    }
    if (Device->DcpPlatform.Present) {
        PHYSICAL_ADDRESS AdoptedPhysical;

        AdoptedPhysical.QuadPart = 0;
        Status = AppleDisplayDcpPlatformAdoptInheritedFramebuffer(
            &Device->DcpPlatform, Device->PostDisplayInfo.PhysicAddress,
            Device->FrameBufferLength, Device->PostDisplayInfo.Pitch,
            Device->PostDisplayInfo.Width, Device->PostDisplayInfo.Height,
            &AdoptedPhysical);
        Device->StartTelemetry.dart_adopt_status = (int32_t)Status;
        if (NT_SUCCESS(Status)) {
            Device->StartTelemetry.retained_device_address =
                Device->DcpPlatform.InheritedFramebufferDva;
            Device->StartTelemetry.retained_mapped_length =
                Device->DcpPlatform.InheritedFramebufferLength;
            /* If T6000 DART discovery resolved a different physical scanout
             * address than PostDisplayInfo.PhysicAddress, remap the CPU view
             * to match the actual buffer DCP scans while keeping PostDisplayInfo
             * intact for WDDM ownership release. */
            if (AdoptedPhysical.QuadPart > 0 &&
                AdoptedPhysical.QuadPart !=
                    Device->PostDisplayInfo.PhysicAddress.QuadPart &&
                Device->FrameBufferLength != 0u) {
                VOID *RemappedVa = MmMapIoSpaceEx(
                    AdoptedPhysical, Device->FrameBufferLength,
                    PAGE_READWRITE | PAGE_WRITECOMBINE);
                if (RemappedVa != NULL) {
                    if (Device->FrameBufferVa != NULL) {
                        MmUnmapIoSpace(Device->FrameBufferVa,
                                       Device->FrameBufferLength);
                    }
                    Device->FrameBufferVa = RemappedVa;
                    Device->FrameBuffer.base = (uint8_t *)RemappedVa;
                }
            }
        }
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_DART_ADOPT,
            STATUS_PENDING, FALSE);
        if (NT_SUCCESS(Status)) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                       "AppleDisplay: retained framebuffer DVA=%llx "
                       "agrees on DART5/DART0\n",
                       Device->DcpPlatform.InheritedFramebufferDva);
        } else {
            /* Rung (a) does not need DCP access. Keep the inherited CPU-copy
             * display alive and leave live RTKit activation disabled. */
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                       "AppleDisplay: retained framebuffer DVA unavailable "
                       "status=%x; keeping POST-only path\n",
                       Status);
        }
    }
    if (Device->DcpPlatform.InheritedFramebufferReady &&
        AppleDisplayDcpTakeoverEnabled(Device)) {
        NTSTATUS ProbeStatus = STATUS_NOT_SUPPORTED;
        NTSTATUS FallbackStatus = STATUS_NOT_SUPPORTED;

        /* Read the client-mode knob fresh every StartDevice so IBOOT/IOMFB is
         * selectable per boot without reinstalling.  Default IBOOT keeps the
         * proven completion path; the boot below never touches IOMFB code
         * unless this resolves to IOMFB. */
        Device->DcpPlatform.Rtkit.DcpClientMode =
            AppleDisplayDcpClientMode(Device);
#if AGXW_ENABLE_IOMFB_CLIENT
        Device->DcpPlatform.Rtkit.IomfbBreadcrumb =
            AppleDisplayIomfbBreadcrumbSink;
        Device->DcpPlatform.Rtkit.IomfbBreadcrumbContext = Device;
        /* Reset the per-boot breadcrumbs BEFORE the boot so a step read
         * later is provably from THIS boot, then flush the pair. */
        AppleDisplayWriteDiagValue(Device, L"AgxDiagIomfbOpenStep", 0,
                                   FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagIomfbBoot1Step", 0,
                                   TRUE);
#endif
        /* Boot can change panel power or mode before it returns an error.
         * Publish rollback ownership first, under the same runtime lock as
         * the firmware transaction. Only the inherited-handoff state machine
         * may clear this latch. */
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Device->DcpTakeoverActive = TRUE;
        Status = AppleDisplayRtkitPlatformBoot(
            &Device->DcpPlatform.Rtkit, Fixed120Enabled);
        if (NT_SUCCESS(Status) && Device->DcpPlatform.Rtkit.IomfbClientOpen) {
            ProbeStatus = AppleDisplayProbeSwapCompletionLocked(Device);
            Status = ProbeStatus;
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagD589ProbeStatus", (ULONG)ProbeStatus, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagFirstTakeoverStatus", (ULONG)Status, TRUE);
        /* Bring-up outcome, durable even when a later start stage fails:
         * with the breadcrumbs above, one boot distinguishes "died at step
         * N" (BringUpFailed absent/0 and OpenStep short of 6) from "failed
         * at step N and fell back" (BringUpFailed 1) from "completed"
         * (OpenStep 6, ClientOpen 1). */
#if AGXW_ENABLE_IOMFB_CLIENT
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbBringUpFailed",
            Device->DcpPlatform.Rtkit.IomfbBringUpFailed ? 1u : 0u, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbOpenStatus",
            (ULONG)Device->DcpPlatform.Rtkit.Iomfb.open_status, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbOpenElapsedMs",
            Device->DcpPlatform.Rtkit.IomfbOpenElapsedMs, FALSE);
        /* Boot1Status is the FIRST failing nested-call status inside the
         * D120 chain (or OK).  Together with DeadlineHits it separates the
         * failure classes one boot apart: Boot1Status=-222 with
         * DeadlineHits=1 was the never-sent A373 (rejected argument, only
         * the outer A401 ever waited); a genuine wire hang at step N reads
         * DeadlineHits=2 (the nested call AND A401 both abandoned). */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbBoot1Status",
            (ULONG)Device->DcpPlatform.Rtkit.Iomfb.boot1_status, FALSE);
        /* How much of the boot storm arrived and whether any callback was
         * declined: CallbacksSeen=1 means DCP went silent right after D120;
         * Declined>0 names an unmodelled/failed callback as the stall. */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbCallbacksSeen",
            Device->DcpPlatform.Rtkit.Dcpep.callbacks_seen, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbCallbacksDeclined",
            Device->DcpPlatform.Rtkit.Dcpep.callbacks_declined, FALSE);
        /* The FIRST declined callback's tag, packed little-endian so the
         * DWORD's bytes read in order: "D201" stores as 0x31303244 ('D'=44h
         * at byte 0).  Zero = nothing was declined. */
        {
            const char *DeclinedTag =
                Device->DcpPlatform.Rtkit.Dcpep.last_declined_tag;

            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbLastDeclinedTag",
                (ULONG)(UCHAR)DeclinedTag[0] |
                    ((ULONG)(UCHAR)DeclinedTag[1] << 8) |
                    ((ULONG)(UCHAR)DeclinedTag[2] << 16) |
                    ((ULONG)(UCHAR)DeclinedTag[3] << 24),
                FALSE);
        }
        /* 1 = disp0 stream 4 was adopted and D201 map_piodma is live;
         * 0 = the stream was not adoptable and D201 still rejects. */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbPiodmaReady",
            Device->DcpPlatform.Rtkit.PiodmaMapDart != NULL ? 1u : 0u,
            FALSE);
        /* D201 traffic: Requests>0 with Rejects=0 proves the piodma path
         * served the storm; Rejects>0 means the DART-level map failed (or
         * the stream was never adopted).  NOTE a rejected D201 replies
         * EINVAL and counts as HANDLED, never as a declined callback. */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbPiodmaRequests",
            Device->DcpPlatform.Rtkit.Iomfb.piodma_requests, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbPiodmaRejects",
            Device->DcpPlatform.Rtkit.Iomfb.piodma_rejects, FALSE);
        /* Decline taxonomy.  UnknownCbs counts UNHANDLED outcomes: a
         * D-tag the client does not model OR a modelled callback whose
         * payload/region was undersized (LastUnknownCbId, NUMERIC id, names
         * the first).  HandlerFailures counts a modelled handler returning
         * an ERROR -- in practice a nested call from inside the handler
         * failing, so D120 (numeric 120) appearing in LastFailedCbId is
         * the boot_1 chain reporting a DOWNSTREAM failure, not a defect in
         * D120 handling itself (0.1.332 misread this as a payload-size
         * mismatch on boot_1; both fields are numeric ids, never packed
         * ASCII). */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbUnknownCbs",
            Device->DcpPlatform.Rtkit.Iomfb.callbacks_unknown, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbLastUnknownCbId",
            Device->DcpPlatform.Rtkit.Iomfb.last_unknown_id, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbHandlerFailures",
            Device->DcpPlatform.Rtkit.Iomfb.size_mismatches, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbLastFailedCbId",
            Device->DcpPlatform.Rtkit.Iomfb.last_mismatch_id, FALSE);
        /* The optional system-endpoint (0x20) bring-up: 0 = up and
         * draining; 0xC00000BB (NOT_SUPPORTED) = never attempted;
         * RxDrained counts EPIC messages the firmware actually sent on it
         * (its "system"/"powerlog-service" announcements above all). */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbSystemEp",
            (ULONG)Device->DcpPlatform.Rtkit.SystemEpStatus, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbSystemRxDrained",
            Device->DcpPlatform.Rtkit.SystemRxDrained, FALSE);
        /* Application words from endpoints the dcpep wait dropped, and the
         * first such endpoint: nonzero here names coprocessor traffic this
         * driver is not answering during the bring-up. */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbForeignMsgs",
            Device->DcpPlatform.Rtkit.Dcpep.foreign_messages, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbFirstForeignEp",
            Device->DcpPlatform.Rtkit.Dcpep.first_foreign_endpoint, FALSE);
        /* The last eight inbound callback tags, packed little-endian like
         * LastDeclinedTag.  Slot index = (arrival number) % 8, so with
         * CallbacksSeen the storm's TAIL is reconstructable: the newest
         * entry is slot (CallbacksSeen - 1) % 8 and older entries precede
         * it cyclically.  This is what names the last thing DCP said
         * before a firmware-side stall. */
        {
            ULONG RingIndex;
            static const PCWSTR RingNames[ASI_DCP_DCPEP_CB_RING] = {
                L"AgxDiagIomfbCbRing0", L"AgxDiagIomfbCbRing1",
                L"AgxDiagIomfbCbRing2", L"AgxDiagIomfbCbRing3",
                L"AgxDiagIomfbCbRing4", L"AgxDiagIomfbCbRing5",
                L"AgxDiagIomfbCbRing6", L"AgxDiagIomfbCbRing7",
            };

            for (RingIndex = 0; RingIndex < ASI_DCP_DCPEP_CB_RING;
                 RingIndex++) {
                const char *RingTag =
                    Device->DcpPlatform.Rtkit.Dcpep.cb_tag_ring[RingIndex];

                AppleDisplayWriteDiagValue(
                    Device, RingNames[RingIndex],
                    (ULONG)(UCHAR)RingTag[0] |
                        ((ULONG)(UCHAR)RingTag[1] << 8) |
                        ((ULONG)(UCHAR)RingTag[2] << 16) |
                        ((ULONG)(UCHAR)RingTag[3] << 24),
                    FALSE);
            }
        }
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbDeadlineHits",
            Device->DcpPlatform.Rtkit.Dcpep.deadline_abandoned_calls, FALSE);
        {
            struct apple_display_iomfb_mode_diagnostics Mode;

            AppleDisplayRtkitIomfbModeDiagnosticsRead(
                &Device->DcpPlatform.Rtkit, &Mode);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbTimingCatalogStatus",
                (ULONG)Mode.catalog_status, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbTimingCatalogCallbacks",
                Mode.catalog_callbacks, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbTimingCatalogReceived",
                Mode.catalog_received, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbTimingCatalogComplete",
                Mode.catalog_complete, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbTimingModesSeen",
                Mode.modes_seen, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbTimingModesRejected",
                Mode.modes_rejected, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb60TimingId",
                Mode.hz60_timing_id, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb60ColorId",
                Mode.hz60_color_id, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb60Fps16_16",
                Mode.hz60_fps_16_16, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb60UseTimestamps",
                Mode.hz60_use_timestamps, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb120TimingId",
                Mode.hz120_timing_id, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb120ColorId",
                Mode.hz120_color_id, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb120Fps16_16",
                Mode.hz120_fps_16_16, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb120UseTimestamps",
                Mode.hz120_use_timestamps, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbSelectedTimingId",
                Mode.selected_timing_id, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbSelectedColorId",
                Mode.selected_color_id, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbSelectedFps16_16",
                Mode.selected_fps_16_16, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbSelectedUseTimestamps",
                Mode.selected_use_timestamps, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbA412Attempted",
                Mode.a412_attempted, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbA412CoreStatus",
                (ULONG)Mode.a412_core_status, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbA412NtStatus",
                (ULONG)Mode.a412_status, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbA412FirmwareResult",
                Mode.a412_firmware_result, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbA412ElapsedMs",
                Mode.a412_elapsed_ms, TRUE);
        }
#endif
        Device->StartTelemetry.dcp_takeover_status = (int32_t)Status;
        AppleDisplayWriteDiagValue(Device, L"AgxDiagTakeoverStep",
                                   AppleDisplayRtkitTakeoverStepRead(), TRUE);
        /* The DCP client may have changed the panel even on failure.
         * Retry once before selecting the VidPN timing. Retain both DARTs
         * and require a physical firmware stop before reusing the FIFO. */
        if (!NT_SUCCESS(Status) && Device->DcpPlatform.Rtkit.DcpClientMode ==
                                       APPLE_DISPLAY_DCP_CLIENT_IOMFB) {
            ExAcquireFastMutex(&Device->DcpRuntimeLock);
            FallbackStatus = AppleDisplayRtkitPlatformQuiesceFailedStart(
                &Device->DcpPlatform.Rtkit);
            if (NT_SUCCESS(FallbackStatus)) {
                Device->DcpPlatform.Rtkit.DcpClientMode =
                    APPLE_DISPLAY_DCP_CLIENT_IBOOT;
                Fixed120Enabled = FALSE;
                FallbackStatus = AppleDisplayRtkitPlatformBoot(
                    &Device->DcpPlatform.Rtkit, FALSE);
            }
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            Status = FallbackStatus;
            Device->StartTelemetry.dcp_takeover_status = (int32_t)Status;
        }
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIbootFallbackStatus", (ULONG)FallbackStatus, TRUE);
        if (NT_SUCCESS(Status)) {
            TakeoverActive = TRUE;
            /* Boot can advance through several firmware stages after the
             * pre-call DART_ADOPT snapshot.  Flush the post-call state so a
             * later start failure does not erase the successful takeover
             * boundary either. */
            AppleDisplayPublishStartTelemetry(
                Device, APPLE_DISPLAY_START_STAGE_DART_ADOPT,
                STATUS_PENDING, TRUE);
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                       "AppleDisplay: DCP takeover active hpd=%u "
                       "timings=%lu colors=%lu\n",
                       Device->DcpPlatform.Rtkit.Hpd,
                       Device->DcpPlatform.Rtkit.TimingCount,
                       Device->DcpPlatform.Rtkit.ColorCount);
        } else {
            NTSTATUS ReleaseStatus;

            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: opt-in DCP takeover failed stage=%lu "
                       "status=%x; "
                       "recovering inherited scanout\n",
                       Device->DcpPlatform.Rtkit.BootStage, Status);
            ReleaseStatus = AppleDisplayCleanupStartTakeover(Device);
            Device->StartTelemetry.dcp_cleanup_status =
                (int32_t)ReleaseStatus;
            /* v2 returned a failed cleanup here while the durable record
             * still said DART_ADOPT/STATUS_PENDING.  Publish both raw
             * results before deciding whether the safe POST-only fallback
             * can continue. */
            AppleDisplayPublishStartTelemetry(
                Device, APPLE_DISPLAY_START_STAGE_DART_ADOPT,
                NT_SUCCESS(ReleaseStatus) ? STATUS_PENDING : ReleaseStatus,
                TRUE);
            if (!NT_SUCCESS(ReleaseStatus)) {
                DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                           "AppleDisplay: DCP takeover cleanup failed "
                           "status=%x\n",
                           ReleaseStatus);
                return ReleaseStatus;
            }
            /* Cleanup closed the async epoch before releasing its platform.
             * A successful POST-only fallback is a new, independent epoch. */
            ReleaseStatus = AppleDisplayRingWorkerInitialize(Device);
            if (!NT_SUCCESS(ReleaseStatus)) {
                Device->StartTelemetry.dcp_cleanup_status =
                    (int32_t)ReleaseStatus;
                return ReleaseStatus;
            }
            ExAcquireFastMutex(&Device->DcpRuntimeLock);
            if (Device->DcpTakeoverActive ||
                Device->ScanoutState.active_handle != NULL) {
                ExReleaseFastMutex(&Device->DcpRuntimeLock);
                return STATUS_DEVICE_BUSY;
            }
            Device->ScanoutQuiesced = FALSE;
            Device->ScanoutQuiescing = FALSE;
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
        }
    } else if (Device->DcpPlatform.Present) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplay: DCP takeover disabled or retained surface "
                   "unavailable; POST-only scanout remains active\n");
    }

    /* The firmware EDID remains byte-exact at 60 Hz.  WDDM publishes the
     * driver-origin 120 Hz mode only after IOMFB first_client_open succeeds
     * (J414s Rtkit) or after a ProMotion-capable direct DCP owner switched the
     * panel to 120 Hz via A500/A463. */
    {
        BOOLEAN DirectProMotionOwner = FALSE;
#if APPLE_DISPLAY_DIRECT_SESSION
        const struct asi_dcp_board_config *OwnerBoardPre =
            AppleDisplayDirectOwnerBoard();
        if (OwnerBoardPre != NULL &&
            OwnerBoardPre->preferred_refresh_hz >= 120u) {
            DirectProMotionOwner = TRUE;
        }
#endif
        if (DirectProMotionOwner) {
#if APPLE_DISPLAY_DIRECT_SESSION
            RefreshHz = Fixed120Enabled ? AppleDisplayDirectOwnerRefreshHz() : 60u;
#else
            RefreshHz = 60u;
#endif
        } else if (asi_disp_j414s_select_fixed_refresh(
                       TakeoverActive != FALSE,
                       TakeoverActive && Device->DcpPlatform.Rtkit.IomfbClientOpen,
                       Fixed120Enabled != FALSE,
                       Device->DcpPlatform.Rtkit.SelectedTimingFps16_16,
                       &RefreshHz) != ASI_DISP_OK) {
            NTSTATUS ReleaseStatus;

            AppleDisplayPublishStartTelemetry(
                Device, APPLE_DISPLAY_START_STAGE_TIMING,
                STATUS_GRAPHICS_INVALID_FREQUENCY, TRUE);
            ReleaseStatus = AppleDisplayCleanupStartTakeover(Device);
            if (NT_SUCCESS(ReleaseStatus))
                AppleDisplayUnmapFrameBuffer(Device);
            return NT_SUCCESS(ReleaseStatus)
                       ? STATUS_GRAPHICS_INVALID_FREQUENCY
                       : ReleaseStatus;
        }
    }

    /*
     * Advertise the same EDID the firmware publishes so the monitor keeps
     * the DISPLAY\APP1414 identity (AppleDisplayEdidCore is host-tested
     * byte-identical to Mu SimpleFbBuildEdid).  On J516c XDR mini-LED panels,
     * attach the CTA-861 Display P3 + BT.2020 + ST 2084 HDR extension block.
     */
    {
        BOOLEAN Panel16 = asi_disp_fb_is_j516c_native(
            Device->PostDisplayInfo.Width, Device->PostDisplayInfo.Height,
            Device->PostDisplayInfo.Pitch);
        uint32_t PanelWidthMm =
            Panel16 ? ASI_DISP_J516C_WIDTH_MM : ASI_DISP_J414S_WIDTH_MM;
        uint32_t PanelHeightMm =
            Panel16 ? ASI_DISP_J516C_HEIGHT_MM : ASI_DISP_J414S_HEIGHT_MM;
        int EdidRc;
#if APPLE_DISPLAY_DIRECT_SESSION
        const struct asi_dcp_board_config *OwnerBoard =
            AppleDisplayDirectOwnerBoard();
        if (OwnerBoard != NULL &&
            OwnerBoard->panel_width_mm != 0u &&
            OwnerBoard->panel_height_mm != 0u) {
            PanelWidthMm = OwnerBoard->panel_width_mm;
            PanelHeightMm = OwnerBoard->panel_height_mm;
        } else if (asi_disp_fb_is_j815_native(Device->PostDisplayInfo.Width,
                                              Device->PostDisplayInfo.Height,
                                              Device->PostDisplayInfo.Pitch)) {
            PanelWidthMm = ASI_DISP_J815_WIDTH_MM;
            PanelHeightMm = ASI_DISP_J815_HEIGHT_MM;
        } else if (asi_disp_fb_is_j313_native(Device->PostDisplayInfo.Width,
                                              Device->PostDisplayInfo.Height,
                                              Device->PostDisplayInfo.Pitch)) {
            PanelWidthMm = ASI_DISP_J313_WIDTH_MM;
            PanelHeightMm = ASI_DISP_J313_HEIGHT_MM;
        }
        /* Preserve APPLE_DISPLAY_DEVICE / AGXW_ADAPTER crash-snapshot layout by
         * keeping the 256-byte HDR/P3 EDID alongside the 128-byte base on all
         * XDR mini-LED panels (panel_peak_nits > panel_max_nits). */
        if (OwnerBoard != NULL &&
            OwnerBoard->panel_peak_nits > OwnerBoard->panel_max_nits) {
            EdidRc = asi_disp_edid_build_hdr_p3(
                Device->PostDisplayInfo.Width, Device->PostDisplayInfo.Height,
                PanelWidthMm, PanelHeightMm, OwnerBoard->panel_peak_nits,
                OwnerBoard->panel_max_nits, g_AppleDisplayHdrEdid);
            if (EdidRc == ASI_DISP_OK) {
                RtlCopyMemory(Device->Edid, g_AppleDisplayHdrEdid,
                              ASI_DISP_EDID_SIZE);
                g_AppleDisplayHdrEdidValid = TRUE;
            }
        } else {
            g_AppleDisplayHdrEdidValid = FALSE;
            EdidRc = asi_disp_edid_build(
                Device->PostDisplayInfo.Width, Device->PostDisplayInfo.Height,
                PanelWidthMm, PanelHeightMm, Device->Edid);
        }
#else
        g_AppleDisplayHdrEdidValid = FALSE;
        EdidRc = asi_disp_edid_build(
            Device->PostDisplayInfo.Width, Device->PostDisplayInfo.Height,
            PanelWidthMm, PanelHeightMm, Device->Edid);
#endif
        if (EdidRc != ASI_DISP_OK) {
            AppleDisplayPublishStartTelemetry(
                Device, APPLE_DISPLAY_START_STAGE_EDID,
                STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE, TRUE);
            Status = AppleDisplayCleanupStartTakeover(Device);
            if (NT_SUCCESS(Status))
                AppleDisplayUnmapFrameBuffer(Device);
            return NT_SUCCESS(Status)
                       ? STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE
                       : Status;
        }
        {
            int TimingRc;
#if APPLE_DISPLAY_DIRECT_SESSION
            /* Select native raster timing from the active board's geometry
             * (or framebuffer geometry if no OwnerBoard is registered), so all
             * 13"/14"/15"/16" siblings receive their exact native timing. */
            if (OwnerBoard != NULL) {
                if (OwnerBoard->panel_width == 3456u &&
                    OwnerBoard->panel_height == 2234u) {
                    TimingRc = asi_disp_timing_j516c_fixed(
                        RefreshHz, &Device->NativeTiming);
                } else if (OwnerBoard->panel_width == 3024u &&
                           OwnerBoard->panel_height == 1964u) {
                    TimingRc = asi_disp_timing_j414s_fixed(
                        RefreshHz, &Device->NativeTiming);
                } else if (OwnerBoard->panel_width == 2880u &&
                           OwnerBoard->panel_height == 1864u) {
                    TimingRc = asi_disp_timing_j815_fixed(
                        RefreshHz, &Device->NativeTiming);
                } else if (OwnerBoard->panel_width == 2560u &&
                           OwnerBoard->panel_height == 1600u) {
                    TimingRc = asi_disp_timing_j313_fixed(
                        RefreshHz, &Device->NativeTiming);
                } else if (OwnerBoard->panel_width == 2560u &&
                           OwnerBoard->panel_height == 1664u) {
                    TimingRc = asi_disp_timing_j813_fixed(
                        RefreshHz, &Device->NativeTiming);
                } else {
                    TimingRc = asi_disp_timing_mu_rb(
                        OwnerBoard->panel_width, OwnerBoard->panel_height,
                        RefreshHz, &Device->NativeTiming);
                }
            } else if (AppleDisplayDirectOwnerActive() &&
                       asi_disp_fb_is_j516c_native(
                           Device->PostDisplayInfo.Width,
                           Device->PostDisplayInfo.Height,
                           Device->PostDisplayInfo.Pitch)) {
                TimingRc = asi_disp_timing_j516c_fixed(
                    RefreshHz, &Device->NativeTiming);
            } else if (AppleDisplayDirectOwnerActive() &&
                       asi_disp_fb_is_j414s_native(
                           Device->PostDisplayInfo.Width,
                           Device->PostDisplayInfo.Height,
                           Device->PostDisplayInfo.Pitch)) {
                TimingRc = asi_disp_timing_j414s_fixed(
                    RefreshHz, &Device->NativeTiming);
            } else if (AppleDisplayDirectOwnerActive() &&
                       asi_disp_fb_is_j313_native(
                           Device->PostDisplayInfo.Width,
                           Device->PostDisplayInfo.Height,
                           Device->PostDisplayInfo.Pitch)) {
                TimingRc = asi_disp_timing_j313_fixed(
                    RefreshHz, &Device->NativeTiming);
            } else if (AppleDisplayDirectOwnerActive() &&
                       asi_disp_fb_is_j815_native(
                           Device->PostDisplayInfo.Width,
                           Device->PostDisplayInfo.Height,
                           Device->PostDisplayInfo.Pitch)) {
                TimingRc = asi_disp_timing_j815_fixed(
                    RefreshHz, &Device->NativeTiming);
            } else if (AppleDisplayDirectOwnerActive()) {
                TimingRc = asi_disp_timing_j813_fixed(
                    RefreshHz, &Device->NativeTiming);
            } else {
                TimingRc = Panel16
                               ? asi_disp_timing_j516c_fixed(
                                     RefreshHz, &Device->NativeTiming)
                               : asi_disp_timing_j414s_fixed(
                                     RefreshHz, &Device->NativeTiming);
            }
#else
            TimingRc = Panel16
                           ? asi_disp_timing_j516c_fixed(
                                 RefreshHz, &Device->NativeTiming)
                           : asi_disp_timing_j414s_fixed(
                                 RefreshHz, &Device->NativeTiming);
#endif
            if (TimingRc != ASI_DISP_OK ||
                asi_disp_fixed_refresh_period_100ns(
                    RefreshHz, &Device->ActiveVsyncPeriod100ns) != ASI_DISP_OK) {
                AppleDisplayPublishStartTelemetry(
                    Device, APPLE_DISPLAY_START_STAGE_TIMING,
                    STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE, TRUE);
                Status = AppleDisplayCleanupStartTakeover(Device);
                if (NT_SUCCESS(Status))
                    AppleDisplayUnmapFrameBuffer(Device);
                return NT_SUCCESS(Status)
                           ? STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE
                           : Status;
            }
        }
    }
    Device->ActiveRefreshMilliHz = RefreshHz * 1000u;
    Device->ActiveRefreshHz = RefreshHz;
#if APPLE_DISPLAY_DIRECT_SESSION
    Device->ActiveDcpTimingFps16_16 =
        TakeoverActive
            ? Device->DcpPlatform.Rtkit.SelectedTimingFps16_16
            : AppleDisplayDirectOwnerTimingFps16_16();
#else
    Device->ActiveDcpTimingFps16_16 =
        TakeoverActive
            ? Device->DcpPlatform.Rtkit.SelectedTimingFps16_16
            : 0u;
#endif
    Device->ActiveFixed120Enabled =
        RefreshHz == ASI_DISP_J414S_REFRESH_HZ;
    AppleDisplayWriteDiagValue(Device, L"AgxDiagDcpClientMode",
                               (ULONG)Device->DcpPlatform.Rtkit.DcpClientMode,
                               FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagIomfbClientOpen",
        Device->DcpPlatform.Rtkit.IomfbClientOpen ? 1u : 0u, FALSE);
    AppleDisplayWriteDiagValue(Device, L"AgxDiagFixed120Enabled",
                               Device->ActiveFixed120Enabled ? 1u : 0u,
                               FALSE);
    AppleDisplayWriteDiagValue(Device, L"AgxDiagRefreshHz",
                               Device->ActiveRefreshHz, FALSE);
    AppleDisplayWriteDiagValue(Device, L"AgxDiagRefreshMilliHz",
                               Device->ActiveRefreshMilliHz, FALSE);
    AppleDisplayWriteDiagValue(Device, L"AgxDiagDcpTimingFps",
                               Device->ActiveDcpTimingFps16_16, FALSE);
    {
        uint32_t ProbeHighestFps = 0u;
        uint32_t ProbeHighestW = 0u;
        uint32_t ProbeHighestH = 0u;
        uint32_t ProbeNativeFps = 0u;

        AppleDisplayRtkitTimingProbeRead(&ProbeHighestFps, &ProbeHighestW,
                                         &ProbeHighestH, &ProbeNativeFps);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDcpProbeHighestFps",
                                   ProbeHighestFps, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDcpProbeHighestW",
                                   ProbeHighestW, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDcpProbeHighestH",
                                   ProbeHighestH, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDcpProbeNativeFps",
                                   ProbeNativeFps, FALSE);
    }
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagDcpTimingCount",
        Device->DcpPlatform.Rtkit.TimingCount, FALSE);
    AppleDisplayWriteDiagValue(Device, L"AgxDiagVsyncPeriod100ns",
                               Device->ActiveVsyncPeriod100ns, TRUE);

    Device->SourceVisible = FALSE;
    Device->Committed = FALSE;
    Device->FullscreenPresentPending = FALSE;
    InterlockedExchange(&Device->CurrentRotation,
                        (LONG)D3DKMDT_VPPR_IDENTITY);
    Device->AdapterPowerState = PowerDeviceD0;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->DcpTakeoverActive = TakeoverActive;
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    if (TakeoverActive && Device->DcpPlatform.Rtkit.IomfbClientOpen) {
        Status = AppleDisplayAllocateCursorLocked(Device);
        /* A clean allocation rollback needs only a software cursor. Keep
         * uncertain DART ownership on the existing hard-failure path. */
        if (Status == STATUS_NO_MEMORY)
            Status = STATUS_SUCCESS;
        if (!NT_SUCCESS(Status)) {
            NTSTATUS CleanupStatus;

            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            CleanupStatus = AppleDisplayCleanupStartTakeover(Device);
            if (NT_SUCCESS(CleanupStatus))
                AppleDisplayUnmapFrameBuffer(Device);
            return NT_SUCCESS(CleanupStatus) ? Status : CleanupStatus;
        }
    }
#endif
    /* Latched once, so it must not depend on a transient readiness bit:
     * DcpepReady can still be false at StartDevice and become true moments
     * later, and the stale FALSE then refused brightness for the whole boot.
     * Ownership (takeover) and policy are the durable facts; every apply path
     * re-checks DcpepReady/IbootReady/PanelPowered itself and caches when the
     * firmware epoch is down. */
    Device->BrightnessInterfaceEnabled =
        (TakeoverActive || APPLE_DISPLAY_DIRECT_BRIGHTNESS()) &&
        BrightnessV1Enabled;
    if (Device->BrightnessInterfaceEnabled)
        AppleDisplayBrightnessMarkPendingLocked(Device);
    Device->Started = TRUE;
    AppleDisplayInterfaceOpenAdmission(Device);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
#if APPLE_DISPLAY_DIRECT_SESSION
    /* J813 gate 7 (item 37): show the buffer Windows draws into through the
     * DCP, in place of iBoot's scanout that Aura copies it to. PASSIVE, no
     * AppleDisplay lock held; a failure keeps iBoot's scanout. */
    AppleDisplayDirectAttach(Device);
    if (APPLE_DISPLAY_DIRECT_BRIGHTNESS()) {
        ULONG LiveNits = AppleDisplayDirectOwnerGetBrightness();
        if (LiveNits >= ASI_DISP_BRIGHTNESS_MIN_NITS &&
            LiveNits <= Device->BrightnessMaximumNits) {
            uint32_t LivePercent = 0u;
            uint32_t LiveDac = 0u;
            if (asi_disp_brightness_nits_to_percent(
                    LiveNits, Device->BrightnessMaximumNits,
                    &LivePercent) == ASI_DISP_BRIGHTNESS_OK &&
                asi_disp_brightness_nits_to_dac(
                    LiveNits, &LiveDac) == ASI_DISP_BRIGHTNESS_OK) {
                ExAcquireFastMutex(&Device->DcpRuntimeLock);
                Device->DesiredBrightnessNits = LiveNits;
                Device->DesiredBrightnessPercent = LivePercent;
                Device->DesiredBrightnessDac = LiveDac;
                Device->AppliedBrightnessNits = LiveNits;
                Device->AppliedBrightnessPercent = LivePercent;
                Device->AppliedBrightnessDac = LiveDac;
                Device->BrightnessUpdatePending = FALSE;
                Device->DcpPlatform.Rtkit.BrightnessUpdatePending = FALSE;
                ExReleaseFastMutex(&Device->DcpRuntimeLock);
            }
        }
    }
#endif
    if (Device->D589CompletionProven) {
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayQueueRingWorkerLocked(Device);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
    }
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    {
        PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor =
            AppleDisplayCursorForDevice(Device);
        KIRQL OldIrql;

        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        if (Cursor != NULL && Cursor->Allocated &&
            Device->D589CompletionProven) {
            Cursor->CapabilityReady = TRUE;
            Cursor->AdmissionOpen = TRUE;
        }
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
#endif
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: started POST framebuffer pa=%llx "
               "%lux%lu pitch=%lu format=%u\n",
               Device->PostDisplayInfo.PhysicAddress.QuadPart,
               Device->PostDisplayInfo.Width, Device->PostDisplayInfo.Height,
               Device->PostDisplayInfo.Pitch, Device->PostDisplayInfo.ColorFormat);
    *NumberOfVideoPresentSources = APPLE_DISPLAY_VIDPN_SOURCE_COUNT;
    *NumberOfChildren = APPLE_DISPLAY_CHILD_COUNT;
    if (InterlockedCompareExchange(
            &Device->ChildConnectRundownCompleted, 0, 0) != 0) {
        ExReInitializeRundownProtection(&Device->ChildConnectRundown);
        (VOID)InterlockedExchange(
            &Device->ChildConnectRundownCompleted, 0);
    }
    /* Start CONNECTED, because QueryChildRelations reports
     * HpdAwarenessAlwaysConnected.
     *
     * These two have to agree and for a long time they did not. The deferred
     * announce (WAIT_INITIAL_QUERY -> TIMER_ARMED on the first
     * StatusConnection query -> ChildConnectTimerDpc ->
     * DxgkCbIndicateChildStatus) was written for HpdAwarenessInterruptible,
     * where dxgkrnl polls the child and that first query is guaranteed. Under
     * AlwaysConnected dxgkrnl is told the panel can never be absent, so it
     * need never ask -- and measured 2026-08-18 on 0.1.529 it never did:
     * AgxDiagChildConnectState stayed 1 (WAIT_INITIAL_QUERY) for the life of
     * the boot, AgxDiagChildConnected stayed 0 and AgxDiagMonitorAddSkipped
     * was 1. With no connected child there is no monitor and no desktop, so
     * LogonUI never handed off and the interactive session never started at
     * all -- disabling the GPU devnode made explorer.exe appear instantly.
     * That is a standoff, not a livelock: we waited for dxgkrnl, dxgkrnl had
     * been told it had nothing to wait for.
     *
     * The panel is soldered to the board, which is the whole justification for
     * AlwaysConnected, so CONNECTED is simply the truth at StartDevice. The
     * timer/DPC path is left intact: QueryChildStatus still arms it if a query
     * does arrive, and it is idempotent, so this does not resurrect the
     * 0.1.354 DMM livelock (that came from Interruptible + an unarmed timer,
     * not from being connected early). */
    (VOID)InterlockedExchange(&Device->ChildConnected, 1);
    (VOID)InterlockedExchange(
        &Device->ChildConnectLastStatus, (LONG)STATUS_SUCCESS);
    (VOID)InterlockedExchange(
        &Device->ChildConnectState,
        APPLE_DISPLAY_CHILD_CONNECT_CONNECTED);
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_COMPLETE, STATUS_SUCCESS, TRUE);
    if (!Device->EmbeddedSuppressNotifyDpc)
        AppleDisplayArmIsrRingInternal(Device, TRUE);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayStopDevice(_In_ const PVOID MiniportDeviceContext)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    NTSTATUS Status;

    if (Device == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    /* Close every path that can publish new device-backed ownership before
     * waiting for callbacks or inspecting the scanout list. The gate remains
     * closed after a retryable failure, so the set cannot refill underneath
     * the next StopDevice attempt. */
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->ScanoutQuiescing = TRUE;
    AppleDisplayCursorCloseAdmissionLocked(Device);
    (VOID)AppleDisplayInterfaceCloseAdmission(Device);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayClosePresentCallback(Device);
#if APPLE_DISPLAY_DIRECT_SESSION
    Status = AppleDisplayDirectOwnerTryStop();
    if (!NT_SUCCESS(Status))
        return Status;
#endif

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!IsListEmpty(&Device->ScanoutList)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleDisplay: refusing StopDevice with mapped v2 "
                   "scanout surfaces\n");
        return STATUS_DEVICE_BUSY;
    }
    Status = AppleDisplayPrepareFinalHandoffLocked(
        Device, FALSE, FALSE);
    if (!NT_SUCCESS(Status)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return Status;
    }
    /* Do NOT black the panel on StopDevice.
     *
     * On a normal PC a stopping display miniport hands the head to Basic
     * Display, which keeps drawing. Nothing does that here: this is a unified
     * GPU-and-display miniport on ACPI\NTAS0024, and when it stops there is no
     * other driver bound to that node. So blanking the inherited framebuffer
     * does not hand the screen over, it destroys it -- the panel stays black
     * until something re-starts the devnode, which is exactly what a user sees
     * as "the display never came back".
     *
     * The inherited surface has already been restored for handoff just above,
     * so leaving it alone means the firmware keeps scanning the last frame the
     * desktop composed. A stale frame is strictly better than no frame: it is
     * the user's own desktop on their own machine, and the alternative is an
     * unusable screen.
     *
     * SourceVisible still goes false, because dxgkrnl must be told the source
     * is gone whether or not the pixels remain lit. */
    if (Device->FrameBuffer.base != NULL) {
        Device->SourceVisible = FALSE;
    }
    /* Handoff is complete. From this point a retry owns only idempotent
     * platform/DART release and must not reboot DCP or admit another DDI. */
    Device->BrightnessInterfaceEnabled = FALSE;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);

    /* The final firmware quiesce above makes the FIFO finite. Close the ISR,
     * timer, DPC, and PASSIVE reader before releasing any MMIO or DART state. */
    Status = AppleDisplayStopAsyncConsumers(Device);
    if (!NT_SUCCESS(Status))
        return Status;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Status = AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
    if (NT_SUCCESS(Status)) {
        asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
        /* Publish offline state before dropping the mutex. Present and GPU
         * interface clients take the same lock, so none can race the MMIO
         * unmap below after observing Started=TRUE. */
        Device->Started = FALSE;
        Device->PostDisplayOwned = FALSE;
        Device->InheritedFallbackActive = FALSE;
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    AppleDisplayQuiesceChildConnect(Device);
    AppleDisplayUnmapFrameBuffer(Device);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayStopDeviceAndReleasePostDisplayOwnership(
    _In_ PVOID MiniportDeviceContext, _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    _Out_ PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    NTSTATUS Status;

    if (Device == NULL || DisplayInfo == NULL ||
        TargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->ScanoutQuiescing = TRUE;
    AppleDisplayCursorCloseAdmissionLocked(Device);
    (VOID)AppleDisplayInterfaceCloseAdmission(Device);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayClosePresentCallback(Device);
#if APPLE_DISPLAY_DIRECT_SESSION
    Status = AppleDisplayDirectOwnerTryStop();
    if (!NT_SUCCESS(Status))
        return Status;
#endif

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!IsListEmpty(&Device->ScanoutList)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_BUSY;
    }
    Status = AppleDisplayPrepareFinalHandoffLocked(
        Device, TRUE, FALSE);
    if (!NT_SUCCESS(Status)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return Status;
    }
    Device->BrightnessInterfaceEnabled = FALSE;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);

    Status = AppleDisplayStopAsyncConsumers(Device);
    if (!NT_SUCCESS(Status))
        return Status;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Status = AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
    if (!NT_SUCCESS(Status)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return Status;
    }
    asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    /* Hand back the inherited physical address, geometry, and format.  The
     * TargetId returned by AcquirePostDisplayOwnership is explicitly allowed
     * to be uninitialized at boot; WDDM requires this callback to publish the
     * active target passed by dxgkrnl instead. */
    /* A failed StartDevice can have already released its CPU mapping.  POST
     * ownership and the acquired display record remain valid independently
     * until this callback hands them back to dxgkrnl. */
    if (Device->PostDisplayOwned || Device->InheritedFallbackActive) {
        *DisplayInfo = Device->PostDisplayInfo;
        DisplayInfo->TargetId = TargetId;
        DisplayInfo->AcpiId = APPLE_DISPLAY_CHILD_UID;
    } else {
        /* The OS may call this DDI even when the driver never acquired POST
         * ownership.  Return a defined headless record, not stale storage. */
        RtlZeroMemory(DisplayInfo, sizeof(*DisplayInfo));
    }
    Device->PostDisplayOwned = FALSE;
    Device->InheritedFallbackActive = FALSE;
    Device->Started = FALSE;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayQuiesceChildConnect(Device);
    AppleDisplayUnmapFrameBuffer(Device);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayRemoveDeviceCommon(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ BOOLEAN FreeStorage)
{
    if (Device != NULL) {
        NTSTATUS Status;
        LONG InterfaceReferences;

        if (KeGetCurrentIrql() != PASSIVE_LEVEL)
            return STATUS_INVALID_DEVICE_STATE;
        /* The brightness ramp thread holds this device: stop it first. */
        AppleDisplayBrightnessRampShutdown();
#if APPLE_DISPLAY_DIRECT_SESSION
        Status = AppleDisplayDirectEmbeddedRemoveBegin(Device);
        if (!NT_SUCCESS(Status))
            return Status;
        Status = AppleDisplayDirectOwnerTryStop();
        if (!NT_SUCCESS(Status))
            return Status;
#endif

        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Device->ScanoutQuiescing = TRUE;
        AppleDisplayCursorCloseAdmissionLocked(Device);
        (VOID)AppleDisplayInterfaceCloseAdmission(Device);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayClosePresentCallback(Device);

        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        InterfaceReferences = AppleDisplayInterfaceReferenceCount(Device);
        if (InterfaceReferences != 0) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: refusing RemoveDevice with %ld active "
                       "GPU interface references\n",
                       InterfaceReferences);
            return STATUS_DEVICE_BUSY;
        }
        if (!IsListEmpty(&Device->ScanoutList)) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: refusing RemoveDevice with mapped v2 "
                       "scanout surfaces\n");
            return STATUS_DEVICE_BUSY;
        }
        Status = AppleDisplayPrepareFinalHandoffLocked(
            Device, FALSE, FALSE);
        if (!NT_SUCCESS(Status)) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return Status;
        }
        Device->BrightnessInterfaceEnabled = FALSE;
        ExReleaseFastMutex(&Device->DcpRuntimeLock);

        Status = AppleDisplayStopAsyncConsumers(Device);
        if (!NT_SUCCESS(Status))
            return Status;

        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Status = AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
        if (!NT_SUCCESS(Status)) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return Status;
        }
        Device->Started = FALSE;
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayQuiesceChildConnect(Device);
        AppleDisplayUnmapFrameBuffer(Device);
        if (!AppleDisplayReleaseAsyncOwner(Device))
            return STATUS_DEVICE_BUSY;
#if APPLE_DISPLAY_DIRECT_SESSION
        Status = AppleDisplayDirectEmbeddedRemoveComplete(Device);
        if (!NT_SUCCESS(Status))
            return Status;
#endif
        if (FreeStorage) {
            ExFreePoolWithTag(Device, APPLE_DISPLAY_POOL_TAG);
        } else {
            RtlZeroMemory(Device, sizeof(*Device));
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayRemoveDevice(_In_ const PVOID MiniportDeviceContext)
{
    return AppleDisplayRemoveDeviceCommon(
        AppleDisplayFromContext(MiniportDeviceContext), TRUE);
}

/* ---- children / monitor ---- */

static NTSTATUS AppleDisplayQueryChildRelationsInner(
    _In_ const PVOID MiniportDeviceContext,
    _Inout_updates_bytes_(ChildRelationsSize) PDXGK_CHILD_DESCRIPTOR ChildRelations,
    _In_ ULONG ChildRelationsSize)
{
    /* dxgkrnl passes an array sized NumberOfChildren + 1 (zero-terminated). */
    if (AppleDisplayFromContext((PVOID)MiniportDeviceContext) == NULL ||
        ChildRelations == NULL ||
        ChildRelationsSize <
            (APPLE_DISPLAY_CHILD_COUNT + 1) * sizeof(DXGK_CHILD_DESCRIPTOR)) {
        return STATUS_INVALID_PARAMETER;
    }

    /* The final descriptor is the required zero terminator.  Do not rely on
     * dxgkrnl having cleared caller-owned storage. */
    RtlZeroMemory(ChildRelations, ChildRelationsSize);
    ChildRelations[0].ChildDeviceType = TypeVideoOutput;
    /* The panel is physically fixed, but reporting AlwaysConnected forces
     * dxgkrnl to treat the child as live before the display mode manager has
     * settled, and DMM then livelocks re-running cofunc modality instead of
     * making the source visible.  Measured 0.1.354: IsSupportedVidPn x31,
     * EnumVidPnCofuncModality x28, CommitVidPn x1 SUCCEEDED, but
     * SetVidPnSourceVisibility x47 (on x2, off x45) with source_visible=0 and
     * "no present has entered the DDI at all since StartDevice" -- DWM rebuilt
     * its swapchain ~0.75x/s forever because the source was never visible.
     * Interruptible lets us withhold the connect until the initial child query
     * has been answered and then announce it once via DxgkCbIndicateChildStatus
     * (see the ChildConnect state machine), which is the sequence that settles
     * DMM. */
    /* RE-TESTING AlwaysConnected (0.1.404).
     *
     * The deferred-connect sequence above settles DMM, but on the AGX profile
     * it still ends with a desktop that never appears: dxgkrnl commits a
     * one-path VidPn, then calls SetVidPnSourceVisibility off x6 / on x0,
     * issues no flip, and no primary is ever created -- while the SAME display
     * code in the display-only profile reaches visibility on x4, 18 presents
     * and a lock screen on the panel.  The desktop is attached from the
     * children that are CONNECTED at enumeration time, and a child that
     * announces itself only afterwards may never trigger that attachment. */
    ChildRelations[0].ChildCapabilities.HpdAwareness =
        HpdAwarenessAlwaysConnected;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology =
        D3DKMDT_VOT_INTERNAL;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness =
        D3DKMDT_MOA_NONE;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    ChildRelations[0].AcpiUid = 0;
    ChildRelations[0].ChildUid = APPLE_DISPLAY_CHILD_UID;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayQueryChildStatusInner(_In_ const PVOID MiniportDeviceContext,
                                             _Inout_ PDXGK_CHILD_STATUS ChildStatus,
                                             _In_ BOOLEAN NonDestructiveOnly)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);

    UNREFERENCED_PARAMETER(NonDestructiveOnly);

    if (Device == NULL || ChildStatus == NULL ||
        ChildStatus->ChildUid != APPLE_DISPLAY_CHILD_UID) {
        return STATUS_INVALID_PARAMETER;
    }
    switch (ChildStatus->Type) {
    case StatusConnection: {
        LONG Connected;

        /* Arm the deferred announce exactly once, on the first connection
         * query after StartDevice.  This KeSetTimer call was missing entirely,
         * so ChildConnectTimerDpc -- which owns the only
         * DxgkCbIndicateChildStatus call in this driver -- could never run. */
        if (InterlockedCompareExchange(
                &Device->ChildConnectState,
                APPLE_DISPLAY_CHILD_CONNECT_TIMER_ARMED,
                APPLE_DISPLAY_CHILD_CONNECT_WAIT_INITIAL_QUERY) ==
            APPLE_DISPLAY_CHILD_CONNECT_WAIT_INITIAL_QUERY) {
            LARGE_INTEGER Due;

            Due.QuadPart = -(LONGLONG)APPLE_DISPLAY_CHILD_CONNECT_DELAY_100NS;
            (VOID)KeSetTimer(&Device->ChildConnectTimer, Due,
                             &Device->ChildConnectTimerDpc);
        }
        Connected = InterlockedCompareExchange(
            &Device->ChildConnected, 0, 0);

        /* Answer CONNECTED from the very first query: the panel is soldered to
         * the board and is never absent, so reporting it as disconnected is
         * false in the one direction that matters.  The deferred announce above
         * is left armed so the state machine and its telemetry still run. */
        (VOID)Connected;
        ChildStatus->HotPlug.Connected = TRUE;
        return STATUS_SUCCESS;
    }
    case StatusRotation:
        return STATUS_INVALID_PARAMETER; /* D3DKMDT_MOA_NONE */
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

static NTSTATUS AppleDisplayQueryDeviceDescriptorInner(
    _In_ const PVOID MiniportDeviceContext, _In_ ULONG ChildUid,
    _Inout_ PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    ULONG Remaining;

    if (Device == NULL || DeviceDescriptor == NULL ||
        ChildUid != APPLE_DISPLAY_CHILD_UID ||
        DeviceDescriptor->DescriptorBuffer == NULL ||
        DeviceDescriptor->DescriptorLength == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    {
        const UINT8 *EdidSrc = g_AppleDisplayHdrEdidValid
                                   ? g_AppleDisplayHdrEdid
                                   : Device->Edid;
        ULONG EdidLen = g_AppleDisplayHdrEdidValid
                            ? ASI_DISP_EDID_HDR_SIZE
                            : ASI_DISP_EDID_SIZE;
        if (DeviceDescriptor->DescriptorOffset >= EdidLen) {
            return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
        }
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        if (!Device->Started) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return STATUS_DEVICE_NOT_READY;
        }
        Remaining = EdidLen - DeviceDescriptor->DescriptorOffset;
        if (Remaining > DeviceDescriptor->DescriptorLength) {
            Remaining = DeviceDescriptor->DescriptorLength;
        }
        RtlCopyMemory(DeviceDescriptor->DescriptorBuffer,
                      EdidSrc + DeviceDescriptor->DescriptorOffset, Remaining);
        DeviceDescriptor->DescriptorLength = Remaining;
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_SUCCESS;
    }
}

/* ---- adapter info ---- */

static NTSTATUS AppleDisplayQueryAdapterInfo(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_QUERYADAPTERINFO *pQueryAdapterInfo)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);

    if (Device == NULL || pQueryAdapterInfo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    switch (pQueryAdapterInfo->Type) {
    case DXGKQAITYPE_DRIVERCAPS: {
        DXGK_DRIVERCAPS *Caps = (DXGK_DRIVERCAPS *)pQueryAdapterInfo->pOutputData;

        if (Caps == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_DRIVERCAPS)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        RtlZeroMemory(Caps, sizeof(*Caps));
        Caps->WDDMVersion = DXGKDDI_WDDMv1_2;
        Caps->HighestAcceptableAddress.QuadPart = -1;
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
        KIRQL OldIrql;

        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        {
            PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor =
                AppleDisplayCursorForDevice(Device);

            if (Cursor != NULL && Cursor->Allocated &&
                Cursor->CapabilityReady && Cursor->AdmissionOpen) {
                Caps->MaxPointerWidth = ASI_DISP_CURSOR_MAX_WIDTH;
                Caps->MaxPointerHeight = ASI_DISP_CURSOR_MAX_HEIGHT;
                Caps->PointerCaps.Monochrome = 1;
        Caps->PointerCaps.Color = 1;
        Caps->PointerCaps.MaskedColor = 1;
            }
        }
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
#endif
        Caps->SupportNonVGA = TRUE; /* no VGA on this platform, ever */
        /* SupportSmoothRotation=TRUE restored in 0.1.190 (matches viogpu and the
         * converging 0.1.178/179).  0.1.188 set it FALSE on the theory it seeded
         * the path's Offset0; hardware refuted that -- the NO_PIVOT enum default
         * stayed 0x11, and FALSE instead created a driver-says-no-rotation vs
         * path-has-rotation contradiction that made DMM re-enumerate 25x harder.
         * dxgkrnl seeds Offset0 from its own WDDM-2.0 default regardless; we clear
         * it with the Identity pfnUpdatePathSupportInfo call, which is now safe
         * because the child-connection deferral keeps the path non-live during
         * that call. */
        Caps->SupportSmoothRotation = TRUE;
        return STATUS_SUCCESS;
    }
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/* ---- VidPN: one source, one target, one mode ---- */

static ULONG AppleDisplayGcdUlong(ULONG A, ULONG B)
{
    while (B != 0u) {
        ULONG Remainder = A % B;

        A = B;
        B = Remainder;
    }
    return A;
}

static VOID AppleDisplayFillSignalInfo(const PAPPLE_DISPLAY_DEVICE Device,
                                       D3DKMDT_VIDEO_SIGNAL_INFO *Signal)
{
    const struct asi_disp_timing *T = &Device->NativeTiming;
    ULONGLONG pixelRate;
    ULONG htotal;
    ULONG vtotal;
    ULONG hsyncNumerator;
    ULONG hsyncDenominator;
    ULONG vsyncNumerator;
    ULONG vsyncDenominator;
    ULONG divisor;

    /* Publish the fixed DCP raster as the sole driver-origin target signal.
     * DMM pairs
     * target modes with monitor modes during BML functionalization.  A former
     * synthetic zero-blanking target had the right active geometry but did not
     * match monitor.sys's authoritative preferred EDID mode, leaving the only
     * target associated with a nonpreferred monitor mode and repeatedly
     * exhausting BML's candidate search. NativeTiming retains Mu's proven
     * reduced-blanking geometry while the driver-origin pixel rate is the exact
     * fixed 60/120 product. The EDID remains its byte-exact 60 Hz compatibility
     * block and RecommendMonitorModes supplies this identical driver signal.
     * Reduce both frequency ratios to canonical form. No hardware is programmed
     * from this description; DCP already owns this raster. */
    RtlZeroMemory(Signal, sizeof(*Signal));
    htotal = (ULONG)T->hactive + (ULONG)T->hblank;
    vtotal = (ULONG)T->vactive + (ULONG)T->vblank;
    /* Preserve the proven 60 Hz fallback byte-for-byte with monitor.sys's EDID
     * mode on J414s/J813. The 120 Hz ProMotion mode (and J516c XDR) publishes
     * an exact integer raster whose ratio reduces cleanly to 120/1 (or 60/1). */
    pixelRate = (Device->ActiveRefreshHz == ASI_DISP_J414S_REFRESH_HZ ||
                 g_AppleDisplayHdrEdidValid)
                    ? (ULONGLONG)htotal * vtotal * Device->ActiveRefreshHz
                    : (ULONGLONG)T->pclk_10khz * 10000ull;
    hsyncNumerator = (ULONG)pixelRate;
    hsyncDenominator = htotal;
    divisor = AppleDisplayGcdUlong(hsyncNumerator, hsyncDenominator);
    hsyncNumerator /= divisor;
    hsyncDenominator /= divisor;
    vsyncNumerator = (ULONG)pixelRate;
    vsyncDenominator = htotal * vtotal;
    divisor = AppleDisplayGcdUlong(vsyncNumerator, vsyncDenominator);
    vsyncNumerator /= divisor;
    vsyncDenominator /= divisor;

    Signal->VideoStandard = D3DKMDT_VSS_OTHER;
    Signal->TotalSize.cx = (LONG)htotal;
    Signal->TotalSize.cy = (LONG)vtotal;
    Signal->ActiveSize.cx = (LONG)T->hactive;
    Signal->ActiveSize.cy = (LONG)T->vactive;
    Signal->VSyncFreq.Numerator = vsyncNumerator;
    Signal->VSyncFreq.Denominator = vsyncDenominator;
    Signal->HSyncFreq.Numerator = hsyncNumerator;
    Signal->HSyncFreq.Denominator = hsyncDenominator;
    Signal->PixelRate = pixelRate;
    Signal->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

#if APPLE_DISPLAY_DIRECT_SESSION
#include "AppleDisplayDirectDmmCore.h"
C_ASSERT(ASI_DISP_SIGNAL_NOTSPECIFIED == D3DKMDT_FREQUENCY_NOTSPECIFIED);
C_ASSERT(ASI_DISP_SIGNAL_NOTSPECIFIED == D3DKMDT_DIMENSION_NOTSPECIFIED);
C_ASSERT(ASI_DISP_DIRECT_DMM_PUBLISHES_EDID == 1); /* QueryDeviceDescriptor */

/* J813 (failure model items 48-54): while the J813 owner is active the
 * standalone display-only driver publishes Microsoft's KMDOD sample signal,
 * the one BasicDisplay commits with on the J813 with this same EDID. Boot 73:
 * the explicit DTD raster below got STATUS_GRAPHICS_INVALID_FREQUENCY at the
 * target pfnAddMode of that display-only driver, so DMM never committed. The
 * J414s standalone path keeps the explicit signal (no J813 owner).
 *
 * The full-WDDM2 AppleAgxWddm build compiles this file too (as the embedded
 * library, with APPLE_DISPLAY_DIRECT_SESSION defined since 53bee1e). Full
 * WDDM2 rejects the NOTSPECIFIED target (AppleAgxWddm 0.1.155) and accepts
 * and commits the explicit one (0.1.221+), so there this predicate is FALSE
 * and every site that reads it publishes or expects the explicit signal: the
 * target add, the cofunc and rebuild matches, the pinned-shape diagnostic
 * and the monitor census (all through AppleDisplayFillDmmSignalInfo), the
 * target telemetry slot, and RecommendMonitorModes, which takes the 60 Hz
 * path that adds no driver monitor mode and leaves monitor.sys's EDID mode,
 * equal to the explicit signal field for field, as the single pair.
 * AppleDisplayLibraryGetVSyncFrequency (DescribeAllocation) reports the same
 * explicit raster. */
static BOOLEAN AppleDisplayDirectDmmDisplayOnly(VOID)
{
#if defined(APPLE_DISPLAY_EMBEDDED_LIBRARY)
    return FALSE;
#else
    return AppleDisplayDirectOwnerActive();
#endif
}

static VOID AppleDisplayDirectFillDmmSignalInfo(
    const PAPPLE_DISPLAY_DEVICE Device, D3DKMDT_VIDEO_SIGNAL_INFO *Signal)
{
    struct asi_disp_signal S;

    /* The sample's POST DispInfo size; StartDevice checked it is the J813's
     * 2560x1664, the source mode's size too (item 54). */
    if (!AppleDisplayDirectDmmDisplayOnly() ||
        asi_disp_signal_display_only(Device->FrameBuffer.width,
                                     Device->FrameBuffer.height,
                                     &S) != ASI_DISP_DMM_OK) {
        AppleDisplayFillSignalInfo(Device, Signal);
        return;
    }
    RtlZeroMemory(Signal, sizeof(*Signal));
    Signal->VideoStandard = D3DKMDT_VSS_OTHER;
    Signal->TotalSize.cx = (LONG)S.total_cx;
    Signal->TotalSize.cy = (LONG)S.total_cy;
    Signal->ActiveSize.cx = (LONG)S.active_cx;
    Signal->ActiveSize.cy = (LONG)S.active_cy;
    Signal->VSyncFreq.Numerator = S.vsync_numerator;
    Signal->VSyncFreq.Denominator = S.vsync_denominator;
    Signal->HSyncFreq.Numerator = S.hsync_numerator;
    Signal->HSyncFreq.Denominator = S.hsync_denominator;
    Signal->PixelRate = (SIZE_T)S.pixel_rate;
    Signal->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}
#define AppleDisplayFillDmmSignalInfo AppleDisplayDirectFillDmmSignalInfo

/* Gate 8 ('D13I', failure model items 55-67): the second scanout buffer,
 * write-combined, 16-KiB aligned for the DART, below the DCP's 42-bit DMA
 * limit, kept for the boot (item 65). NULL: gate 7's single buffer. */
#define APPLE_DISPLAY_DIRECT_DART_PAGE 0x4000u
static PUCHAR AppleDisplayDirectBackVa;

/* Gate 7 and 8 attach (items 37, 61, 69, 70). Gate 8 first allocates the
 * back buffer, so both buffers are mapped before the DCP scans either. */
static VOID AppleDisplayDirectAttach(_In_ PAPPLE_DISPLAY_DEVICE Device)
{
    PHYSICAL_ADDRESS Lowest, Highest, Boundary, Physical, Aligned;
    SIZE_T Length, Skip;
    PUCHAR Raw = NULL;
    BOOLEAN Flips = FALSE, Mapped = FALSE;

    if (!AppleDisplayDirectOwnerActive())
        return;
    if (AppleDisplayDirectOwnerFlipArmed() && Device->FrameBuffer.base != NULL &&
        AppleDisplayDirectBackVa == NULL) {
        Length = ((SIZE_T)Device->FrameBuffer.stride * Device->FrameBuffer.height +
                  APPLE_DISPLAY_DIRECT_DART_PAGE - 1u) &
                 ~(SIZE_T)(APPLE_DISPLAY_DIRECT_DART_PAGE - 1u);
        Lowest.QuadPart = 0;
        Highest.QuadPart = (LONGLONG)((UINT64_C(1) << 42) - 1u);
        Boundary.QuadPart = 0;
        Raw = MmAllocateContiguousMemorySpecifyCache(
            Length + APPLE_DISPLAY_DIRECT_DART_PAGE - 1u, Lowest, Highest,
            Boundary, MmWriteCombined);
        if (Raw != NULL) {
            Physical = MmGetPhysicalAddress(Raw);
            Skip = (SIZE_T)((APPLE_DISPLAY_DIRECT_DART_PAGE -
                             ((ULONG64)Physical.QuadPart &
                              (APPLE_DISPLAY_DIRECT_DART_PAGE - 1u))) &
                            (APPLE_DISPLAY_DIRECT_DART_PAGE - 1u));
            Aligned.QuadPart = Physical.QuadPart + (LONGLONG)Skip;
            (VOID)AppleDisplayDirectOwnerAttachSurfaces(
                Device->PostDisplayInfo.PhysicAddress, Aligned,
                (ULONG64)Length, Device->PostDisplayInfo.Width,
                Device->PostDisplayInfo.Height, Device->PostDisplayInfo.Pitch,
                &Flips, &Mapped);
            if (Flips)
                AppleDisplayDirectBackVa = Raw + Skip; /* item 65: for the boot */
            else if (!Mapped)
                MmFreeContiguousMemory(Raw); /* the DART never saw it */
            return;
        }
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplay: J813 flips: no back buffer (item 61)\n");
    }
    (VOID)AppleDisplayDirectOwnerAttachSurface(
        Device->PostDisplayInfo.PhysicAddress, Device->PostDisplayInfo.Width,
        Device->PostDisplayInfo.Height, Device->PostDisplayInfo.Pitch);
}

static VOID AppleDisplayDirectAddDamage(_Inout_ LONG Damage[4],
                                      _Inout_ BOOLEAN *Any, _In_ const RECT *R)
{
    if (R->right <= R->left || R->bottom <= R->top)
        return;
    if (!*Any) {
        Damage[0] = R->left;
        Damage[1] = R->top;
        Damage[2] = R->right;
        Damage[3] = R->bottom;
        *Any = TRUE;
        return;
    }
    if (R->left < Damage[0])
        Damage[0] = R->left;
    if (R->top < Damage[1])
        Damage[1] = R->top;
    if (R->right > Damage[2])
        Damage[2] = R->right;
    if (R->bottom > Damage[3])
        Damage[3] = R->bottom;
}

/* Gate 8 present, PASSIVE, AppleDisplay's fast mutex NOT held (item 64):
 * the frame's damage goes to the owner, which picks the buffer the DCP is
 * not showing (item 55); the region that buffer lacks is copied from DWM's
 * full source surface (items 57, 58), then flipped in. */
static NTSTATUS AppleDisplayDirectPresentFlip(
    _In_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ const DXGKARG_PRESENT_DISPLAYONLY *P, _In_ BOOLEAN Fullscreen)
{
    struct asi_disp_surface Source, Target;
    LONG Damage[4] = {0, 0, 0, 0}, Copy[4] = {0, 0, 0, 0};
    BOOLEAN Any = FALSE, CopyValid = FALSE, Drawn = TRUE, Flipped = FALSE;
    ULONG Index = 0;
    NTSTATUS Status = STATUS_SUCCESS, Begin;
    uint64_t Bytes = 0;
    UINT i;

    Source.base = (uint8_t *)P->pSource;
    Source.width = Device->FrameBuffer.width;
    Source.height = Device->FrameBuffer.height;
    Source.stride = P->Pitch;
    __try {
        if (!Fullscreen) {
            for (i = 0; i < P->NumMoves; i++)
                AppleDisplayDirectAddDamage(Damage, &Any, &P->pMoves[i].DestRect);
            for (i = 0; i < P->NumDirtyRects; i++)
                AppleDisplayDirectAddDamage(Damage, &Any, &P->pDirtyRect[i]);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_ACCESS_VIOLATION;
    }
    if (!Fullscreen && !Any)
        return STATUS_SUCCESS; /* nothing changed: no flip */
    Begin = AppleDisplayDirectOwnerFlipBegin(Fullscreen ? NULL : Damage, &Index,
                                           Copy, &CopyValid);
    if (NT_SUCCESS(Begin)) {
        Target = Device->FrameBuffer;
        if (Index == 1u)
            Target.base = AppleDisplayDirectBackVa;
        if (CopyValid) {
            struct asi_disp_prect R;

            R.left = Copy[0];
            R.top = Copy[1];
            R.right = Copy[2];
            R.bottom = Copy[3];
            __try {
                if (asi_disp_present_copy_rects(&Target, &Source, &R, 1) !=
                    ASI_DISP_OK)
                    Drawn = FALSE;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                Drawn = FALSE;
            }
            /* Write-combined stores drained before the swap rings the
             * mailbox, so the DCP reads the finished frame (item 55). */
            __dsb(_ARM64_BARRIER_SY);
            Bytes = (uint64_t)(Copy[2] - Copy[0]) *
                    (uint64_t)(Copy[3] - Copy[1]) * 4u;
        }
        AppleDisplayDirectOwnerFlipCommit(Drawn); /* releases the owner lock */
        Flipped = TRUE;
        Status = Drawn ? STATUS_SUCCESS : STATUS_ACCESS_VIOLATION;
    }
    /* STATUS_DEVICE_BUSY: skipped, the owner keeps the damage (item 56);
     * either way dxgkrnl gets success unless the source faulted. */
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (Flipped) {
        Device->RuntimeTelemetry.present_blits++;
        if (!Drawn)
            Device->RuntimeTelemetry.present_failures++;
        Device->RuntimeTelemetry.last_present_status = (int32_t)Status;
        Device->RuntimeTelemetry.last_present_fullscreen = Fullscreen ? 1u : 0u;
        Device->RuntimeTelemetry.last_present_dirty_rects =
            (uint32_t)P->NumDirtyRects;
        Device->RuntimeTelemetry.last_present_moves = (uint32_t)P->NumMoves;
        Device->RuntimeTelemetry.last_present_rect_left = Copy[0];
        Device->RuntimeTelemetry.last_present_rect_top = Copy[1];
        Device->RuntimeTelemetry.last_present_rect_right = Copy[2];
        Device->RuntimeTelemetry.last_present_rect_bottom = Copy[3];
        Device->RuntimeTelemetry.last_present_bytes = Bytes;
        Device->RuntimeTelemetry.bytes_blitted_total += Bytes;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_PRESENT_BLIT;
        if (Fullscreen && Drawn)
            Device->FullscreenPresentPending = FALSE;
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return Status;
}
#else
#define AppleDisplayFillDmmSignalInfo AppleDisplayFillSignalInfo
#endif

static volatile LONG g_AppleDisplayActiveSourceWidth = 0;
static volatile LONG g_AppleDisplayActiveSourceHeight = 0;
static volatile LONG g_AppleDisplayActiveScaling =
    (LONG)ASI_DISP_SCALING_IDENTITY;

static BOOLEAN AppleDisplayScaledModesEnabled(
    const PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device == NULL || Device->FrameBuffer.width < 640u ||
        Device->FrameBuffer.height < 480u) {
        return FALSE;
    }
#if APPLE_DISPLAY_DIRECT_SESSION
    return AppleDisplayDirectOwnerActive();
#else
    return FALSE;
#endif
}

static enum asi_disp_scaling AppleDisplayNormalizeScaling(
    D3DKMDT_VIDPN_PRESENT_PATH_SCALING Scaling, BOOLEAN IsNative)
{
    if (IsNative) {
        return ASI_DISP_SCALING_IDENTITY;
    }
    switch (Scaling) {
    case D3DKMDT_VPPS_CENTERED:
        return ASI_DISP_SCALING_CENTERED;
    case D3DKMDT_VPPS_STRETCHED:
        return ASI_DISP_SCALING_STRETCHED;
    case D3DKMDT_VPPS_ASPECTRATIOCENTEREDMAX:
    case D3DKMDT_VPPS_NOTSPECIFIED:
    case D3DKMDT_VPPS_UNINITIALIZED:
    default:
        return ASI_DISP_SCALING_ASPECT_RATIO_CENTERED_MAX;
    }
}

static BOOLEAN AppleDisplaySourceModeMatchesForScaling(
    const PAPPLE_DISPLAY_DEVICE Device,
    const D3DKMDT_VIDPN_SOURCE_MODE *Mode,
    D3DKMDT_VIDPN_PRESENT_PATH_SCALING PathScaling)
{
    const D3DKMDT_GRAPHICS_RENDERING_FORMAT *Format;
    BOOLEAN SizeOk;

    if (Device == NULL || Mode == NULL || Mode->Type != D3DKMDT_RMT_GRAPHICS) {
        return FALSE;
    }
    Format = &Mode->Format.Graphics;
    if (Format->PrimSurfSize.cx == Device->FrameBuffer.width &&
        Format->PrimSurfSize.cy == Device->FrameBuffer.height) {
        SizeOk = TRUE;
    } else if (AppleDisplayScaledModesEnabled(Device) &&
               PathScaling != D3DKMDT_VPPS_IDENTITY &&
               asi_disp_mode_is_supported_for_panel(
                   Device->FrameBuffer.width, Device->FrameBuffer.height,
                   Format->PrimSurfSize.cx, Format->PrimSurfSize.cy)) {
        SizeOk = TRUE;
    } else {
        SizeOk = FALSE;
    }
    /* DMM owns the constraining mode set and can canonicalize the pixel format
     * and color basis independently.  In particular, the live WDDM 2.0 CCD
     * solver supplies A8R8G8B8/sRGB and X8R8G8B8/scRGB representations even
     * though the driver's seed set uses A8/scRGB and X8/sRGB.  Both channel
     * layouts and both RGB bases are realizable by this byte-preserving
     * scanout path, so rejecting those DMM-owned cross-products makes every
     * five-pivot round replace both mode sets and prevents BML convergence.
     *
     * UNINITIALIZED is the legal undetermined color-basis representation.
     * Likewise, DMM may leave Stride zero or choose a larger CPU-copy pitch;
     * neither changes the color/rendering modality. */
    return SizeOk &&
           Format->VisibleRegionSize.cx == Format->PrimSurfSize.cx &&
           Format->VisibleRegionSize.cy == Format->PrimSurfSize.cy &&
           (Format->Stride == 0 ||
            Format->Stride >= Format->PrimSurfSize.cx * 4) &&
           (Format->PixelFormat == D3DDDIFMT_A8R8G8B8 ||
            Format->PixelFormat == D3DDDIFMT_X8R8G8B8 ||
#if defined(APPLE_DISPLAY_EMBEDDED_LIBRARY)
            Format->PixelFormat == D3DDDIFMT_A8B8G8R8 ||
#endif
            (g_AppleDisplayHdrEdidValid &&
             Format->PixelFormat == D3DDDIFMT_A2R10G10B10)) &&
           (Format->ColorBasis == D3DKMDT_CB_SCRGB ||
            Format->ColorBasis == D3DKMDT_CB_SRGB ||
            Format->ColorBasis == D3DKMDT_CB_UNINITIALIZED) &&
           Format->PixelValueAccessMode == D3DKMDT_PVAM_DIRECT;
}

static BOOLEAN AppleDisplaySourceModeMatches(
    const PAPPLE_DISPLAY_DEVICE Device,
    const D3DKMDT_VIDPN_SOURCE_MODE *Mode)
{
    return AppleDisplaySourceModeMatchesForScaling(
        Device, Mode, D3DKMDT_VPPS_UNPINNED);
}

static BOOLEAN AppleDisplaySignalInfosEqual(
    const D3DKMDT_VIDEO_SIGNAL_INFO *Signal,
    const D3DKMDT_VIDEO_SIGNAL_INFO *Expected)
{
    return Signal->VideoStandard == Expected->VideoStandard &&
           Signal->TotalSize.cx == Expected->TotalSize.cx &&
           Signal->TotalSize.cy == Expected->TotalSize.cy &&
           Signal->ActiveSize.cx == Expected->ActiveSize.cx &&
           Signal->ActiveSize.cy == Expected->ActiveSize.cy &&
           Signal->VSyncFreq.Numerator == Expected->VSyncFreq.Numerator &&
           Signal->VSyncFreq.Denominator == Expected->VSyncFreq.Denominator &&
           Signal->HSyncFreq.Numerator == Expected->HSyncFreq.Numerator &&
           Signal->HSyncFreq.Denominator == Expected->HSyncFreq.Denominator &&
           Signal->PixelRate == Expected->PixelRate &&
           Signal->ScanLineOrdering == Expected->ScanLineOrdering;
}

/* Census of the monitor source mode set as monitor.sys actually built it,
 * taken at the only moment the driver holds its handle.  Captures the set
 * size, how many member signals equal our published target signal, and the
 * preferred mode's canonical field encoding -- the representation dxgkrnl
 * pairs against, which no amount of publishing on our side can reveal. */
static VOID AppleDisplayDiagCensusMonitorModes(
    _In_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ const DXGK_MONITORSOURCEMODESET_INTERFACE *Interface,
    _In_ D3DKMDT_HMONITORSOURCEMODESET hModeSet)
{
    D3DKMDT_VIDEO_SIGNAL_INFO Ours;
    const D3DKMDT_MONITOR_SOURCE_MODE *Mode = NULL;
    const D3DKMDT_MONITOR_SOURCE_MODE *Preferred = NULL;
    SIZE_T NumModes = 0;
    ULONG MatchCount = 0;
    NTSTATUS Status;

    AppleDisplayFillDmmSignalInfo(Device, &Ours);
    if (NT_SUCCESS(Interface->pfnGetNumModes(hModeSet, &NumModes))) {
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorModeCount",
                                   (ULONG)NumModes, FALSE);
    }
    for (Status = Interface->pfnAcquireFirstModeInfo(hModeSet, &Mode);
         Status == STATUS_SUCCESS && Mode != NULL;) {
        const D3DKMDT_MONITOR_SOURCE_MODE *Next = NULL;

        if (AppleDisplaySignalInfosEqual(&Mode->VideoSignalInfo, &Ours)) {
            MatchCount++;
        }
        Status = Interface->pfnAcquireNextModeInfo(hModeSet, Mode, &Next);
        (VOID)Interface->pfnReleaseModeInfo(hModeSet, Mode);
        Mode = Next;
    }
    AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorMatchCount",
                               MatchCount, FALSE);
    Status = Interface->pfnAcquirePreferredModeInfo(hModeSet, &Preferred);
    AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefAcquireStatus",
                               (ULONG)Status, !NT_SUCCESS(Status));
    if (NT_SUCCESS(Status) && Preferred != NULL) {
        const D3DKMDT_VIDEO_SIGNAL_INFO *S = &Preferred->VideoSignalInfo;

        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefVideoStandard",
                                   (ULONG)S->VideoStandard, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefTotalCx",
                                   (ULONG)S->TotalSize.cx, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefTotalCy",
                                   (ULONG)S->TotalSize.cy, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefActiveCx",
                                   (ULONG)S->ActiveSize.cx, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefActiveCy",
                                   (ULONG)S->ActiveSize.cy, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefVSyncNum",
                                   S->VSyncFreq.Numerator, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefVSyncDen",
                                   S->VSyncFreq.Denominator, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefHSyncNum",
                                   S->HSyncFreq.Numerator, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefHSyncDen",
                                   S->HSyncFreq.Denominator, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefPixelRate",
                                   (ULONG)S->PixelRate, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefScanLine",
                                   (ULONG)S->ScanLineOrdering, TRUE);
        (VOID)Interface->pfnReleaseModeInfo(hModeSet, Preferred);
    }
}

/* Diagnostic-only reconstruction of the legacy BasicDisplay target shape.
 * Full WDDM2 rejects this shape at pfnAddMode, so it must never participate in
 * target-mode validation or cofunctional publication. */
static VOID AppleDisplayFillNotSpecifiedSignalInfo(
    const PAPPLE_DISPLAY_DEVICE Device, D3DKMDT_VIDEO_SIGNAL_INFO *Signal)
{
    const struct asi_disp_timing *T = &Device->NativeTiming;

    RtlZeroMemory(Signal, sizeof(*Signal));
    Signal->VideoStandard = D3DKMDT_VSS_OTHER;
    Signal->TotalSize.cx = (LONG)D3DKMDT_DIMENSION_NOTSPECIFIED;
    Signal->TotalSize.cy = (LONG)D3DKMDT_DIMENSION_NOTSPECIFIED;
    Signal->ActiveSize.cx = (LONG)T->hactive;
    Signal->ActiveSize.cy = (LONG)T->vactive;
    Signal->VSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Signal->VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Signal->HSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Signal->HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Signal->PixelRate = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Signal->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

static BOOLEAN AppleDisplayTargetModeMatches(
    const PAPPLE_DISPLAY_DEVICE Device,
    const D3DKMDT_VIDPN_TARGET_MODE *Mode)
{
    D3DKMDT_VIDEO_SIGNAL_INFO Expected;

    if (Mode == NULL) {
        return FALSE;
    }
    /* The driver cannot add the legacy NOTSPECIFIED signal through pfnAddMode
     * on this WDDM2 path, but DMM can and does supply that representation in a
     * constraining mode set.  It describes the same fixed panel active area
     * and leaves timing selection to the already-running DCP raster.  Treat it
     * as a valid DMM-owned constraint so a nonempty compatible set is kept;
     * AppleDisplayAddSingleTargetMode still publishes only the fully specified
     * driver-origin signal when the set is genuinely empty. */
    AppleDisplayFillDmmSignalInfo(Device, &Expected);
    if (AppleDisplaySignalInfosEqual(&Mode->VideoSignalInfo, &Expected)) {
        return TRUE;
    }
    AppleDisplayFillNotSpecifiedSignalInfo(Device, &Expected);
    return AppleDisplaySignalInfosEqual(&Mode->VideoSignalInfo, &Expected);
}

static VOID AppleDisplayPackSourceModeFields(
    _In_ const D3DKMDT_VIDPN_SOURCE_MODE *Mode,
    _Out_ struct apple_display_source_mode_fields_v1 *Fields)
{
    const D3DKMDT_GRAPHICS_RENDERING_FORMAT *Format;

    RtlZeroMemory(Fields, sizeof(*Fields));
    Fields->id = (uint32_t)Mode->Id;
    Fields->type = (uint32_t)Mode->Type;
    if (Mode->Type != D3DKMDT_RMT_GRAPHICS) {
        return;
    }
    Format = &Mode->Format.Graphics;
    Fields->primary_cx = (uint32_t)Format->PrimSurfSize.cx;
    Fields->primary_cy = (uint32_t)Format->PrimSurfSize.cy;
    Fields->visible_cx = (uint32_t)Format->VisibleRegionSize.cx;
    Fields->visible_cy = (uint32_t)Format->VisibleRegionSize.cy;
    Fields->stride = (uint32_t)Format->Stride;
    Fields->pixel_format = (uint32_t)Format->PixelFormat;
    Fields->color_basis = (uint32_t)Format->ColorBasis;
    Fields->access_mode = (uint32_t)Format->PixelValueAccessMode;
}

static VOID AppleDisplayPackTargetModeFields(
    _In_ const D3DKMDT_VIDPN_TARGET_MODE *Mode,
    _Out_ struct apple_display_target_mode_fields_v1 *Fields)
{
    const D3DKMDT_VIDEO_SIGNAL_INFO *Signal = &Mode->VideoSignalInfo;
    uint64_t PixelRate = (uint64_t)Signal->PixelRate;

    Fields->id = (uint32_t)Mode->Id;
    Fields->video_standard = (uint32_t)Signal->VideoStandard;
    Fields->total_cx = (uint32_t)Signal->TotalSize.cx;
    Fields->total_cy = (uint32_t)Signal->TotalSize.cy;
    Fields->active_cx = (uint32_t)Signal->ActiveSize.cx;
    Fields->active_cy = (uint32_t)Signal->ActiveSize.cy;
    Fields->vsync_numerator = (uint32_t)Signal->VSyncFreq.Numerator;
    Fields->vsync_denominator = (uint32_t)Signal->VSyncFreq.Denominator;
    Fields->hsync_numerator = (uint32_t)Signal->HSyncFreq.Numerator;
    Fields->hsync_denominator = (uint32_t)Signal->HSyncFreq.Denominator;
    Fields->pixel_rate_low = (uint32_t)PixelRate;
    Fields->pixel_rate_high = (uint32_t)(PixelRate >> 32);
    Fields->scanline_ordering =
        (uint32_t)Signal->AdditionalSignalInfo.ScanLineOrdering;
    Fields->vsync_divider =
        (uint32_t)Signal->AdditionalSignalInfo.VSyncFreqDivider;
    Fields->signal_reserved =
        (uint32_t)Signal->AdditionalSignalInfo.Reserved;
    Fields->additional_signal_info_value =
        Fields->scanline_ordering |
        (Fields->vsync_divider << 3) |
        (Fields->signal_reserved << 9);
    Fields->preference = (uint32_t)Mode->Preference;
}

static VOID AppleDisplayPackSignalFields(
    _In_ const D3DKMDT_VIDEO_SIGNAL_INFO *Signal,
    _Out_ struct apple_display_target_mode_fields_v1 *Fields)
{
    D3DKMDT_VIDPN_TARGET_MODE Mode;

    RtlZeroMemory(&Mode, sizeof(Mode));
    Mode.VideoSignalInfo = *Signal;
    AppleDisplayPackTargetModeFields(&Mode, Fields);
}

static VOID AppleDisplayInitializeSourceModeCensus(
    _Out_ struct apple_display_source_mode_census_v1 *Census)
{
    RtlZeroMemory(Census, sizeof(*Census));
    Census->signature = APPLE_DISPLAY_SOURCE_MODE_CENSUS_SIGNATURE;
    Census->version = APPLE_DISPLAY_MODE_SET_CENSUS_VERSION;
    Census->size = (uint32_t)sizeof(*Census);
}

static VOID AppleDisplayInitializeTargetModeCensus(
    _Out_ struct apple_display_target_mode_census_v1 *Census)
{
    RtlZeroMemory(Census, sizeof(*Census));
    Census->signature = APPLE_DISPLAY_TARGET_MODE_CENSUS_SIGNATURE;
    Census->version = APPLE_DISPLAY_MODE_SET_CENSUS_VERSION;
    Census->size = (uint32_t)sizeof(*Census);
}

static VOID AppleDisplayRecordSourceModeCensus(
    _Inout_ struct apple_display_source_mode_census_v1 *Census,
    _In_ const struct apple_display_source_mode_fields_v1 *Fields,
    _In_ const struct apple_display_source_mode_expectation_v1 *Expected,
    _In_ BOOLEAN Matches)
{
    uint32_t Mismatch =
        apple_display_source_mode_mismatch_v1(Fields, Expected);

    Census->total_modes++;
    if (Matches) {
        Census->matched_modes++;
        return;
    }
    Census->rejected_modes++;
    Census->rejected_mismatch_mask_or |= Mismatch;
    if (Census->rejected_modes != 1) {
        return;
    }
    Census->first_rejected_mismatch_mask = Mismatch;
    Census->first_rejected_id = Fields->id;
    Census->first_rejected_type = Fields->type;
    Census->first_rejected_primary_cx = Fields->primary_cx;
    Census->first_rejected_primary_cy = Fields->primary_cy;
    Census->first_rejected_visible_cx = Fields->visible_cx;
    Census->first_rejected_visible_cy = Fields->visible_cy;
    Census->first_rejected_stride = Fields->stride;
    Census->first_rejected_pixel_format = Fields->pixel_format;
    Census->first_rejected_color_basis = Fields->color_basis;
    Census->first_rejected_access_mode = Fields->access_mode;
}

static VOID AppleDisplayRecordTargetModeCensus(
    _Inout_ struct apple_display_target_mode_census_v1 *Census,
    _In_ const struct apple_display_target_mode_fields_v1 *Fields,
    _In_ const struct apple_display_target_mode_fields_v1 *Exact,
    _In_ const struct apple_display_target_mode_fields_v1 *Legacy,
    _In_ BOOLEAN Matches)
{
    uint32_t ExactMismatch =
        apple_display_target_mode_mismatch_v1(Fields, Exact);
    uint32_t LegacyMismatch =
        apple_display_target_mode_mismatch_v1(Fields, Legacy);

    Census->total_modes++;
    if (Matches) {
        Census->matched_modes++;
        return;
    }
    Census->rejected_modes++;
    Census->rejected_exact_mismatch_mask_or |= ExactMismatch;
    Census->rejected_legacy_mismatch_mask_or |= LegacyMismatch;
    if (Census->rejected_modes != 1) {
        return;
    }
    Census->first_rejected_exact_mismatch_mask = ExactMismatch;
    Census->first_rejected_legacy_mismatch_mask = LegacyMismatch;
    Census->first_rejected_id = Fields->id;
    Census->first_rejected_video_standard = Fields->video_standard;
    Census->first_rejected_total_cx = Fields->total_cx;
    Census->first_rejected_total_cy = Fields->total_cy;
    Census->first_rejected_active_cx = Fields->active_cx;
    Census->first_rejected_active_cy = Fields->active_cy;
    Census->first_rejected_vsync_numerator = Fields->vsync_numerator;
    Census->first_rejected_vsync_denominator = Fields->vsync_denominator;
    Census->first_rejected_hsync_numerator = Fields->hsync_numerator;
    Census->first_rejected_hsync_denominator = Fields->hsync_denominator;
    Census->first_rejected_pixel_rate_low = Fields->pixel_rate_low;
    Census->first_rejected_pixel_rate_high = Fields->pixel_rate_high;
    Census->first_rejected_additional_signal_info_value =
        Fields->additional_signal_info_value;
    Census->first_rejected_scanline_ordering = Fields->scanline_ordering;
    Census->first_rejected_vsync_divider = Fields->vsync_divider;
    Census->first_rejected_signal_reserved = Fields->signal_reserved;
    Census->first_rejected_preference = Fields->preference;
}

static VOID AppleDisplayPublishSourceModeCensus(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ const struct apple_display_source_mode_census_v1 *Census)
{
    NTSTATUS Status;

    if (Census->rejected_modes == 0 ||
        InterlockedCompareExchange(
            &AppleDisplaySourceModeCensusPublished, 1, 0) != 0) {
        return;
    }
    Status = AppleDisplayWriteDiagBinary(
        Device, APPLE_DISPLAY_SOURCE_MODE_CENSUS_VALUE, Census,
        (ULONG)sizeof(*Census), TRUE);
    if (!NT_SUCCESS(Status)) {
        (VOID)InterlockedExchange(&AppleDisplaySourceModeCensusPublished, 0);
    }
}

static VOID AppleDisplayPublishTargetModeCensus(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ const struct apple_display_target_mode_census_v1 *Census)
{
    NTSTATUS Status;

    if (Census->rejected_modes == 0 ||
        InterlockedCompareExchange(
            &AppleDisplayTargetModeCensusPublished, 1, 0) != 0) {
        return;
    }
    Status = AppleDisplayWriteDiagBinary(
        Device, APPLE_DISPLAY_TARGET_MODE_CENSUS_VALUE, Census,
        (ULONG)sizeof(*Census), TRUE);
    if (!NT_SUCCESS(Status)) {
        (VOID)InterlockedExchange(&AppleDisplayTargetModeCensusPublished, 0);
    }
}

static NTSTATUS AppleDisplayValidatePathForSource(
    const PAPPLE_DISPLAY_DEVICE Device,
    const D3DKMDT_VIDPN_PRESENT_PATH *Path, BOOLEAN AllowUnpinned,
    BOOLEAN HasSourcePin, UINT SourceWidth, UINT SourceHeight)
{
    BOOLEAN ScalingOk;
    BOOLEAN RotationOk;
    BOOLEAN ScaledEnabled;
    BOOLEAN IsScaledPin;

    if (Path == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Path->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }
    if (Path->VidPnTargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }
    /* KMDOD has no programmable LUT.  UpdateActiveVidPnPresentPath is still
     * mandatory, but it must reject rather than silently ignore a nondefault
     * gamma ramp. */
    if (Path->GammaRamp.Type != D3DDDI_GAMMARAMP_DEFAULT) {
        return STATUS_GRAPHICS_GAMMA_RAMP_NOT_SUPPORTED;
    }
    if (Path->VidPnTargetColorBasis != D3DKMDT_CB_SCRGB &&
        Path->VidPnTargetColorBasis != D3DKMDT_CB_UNINITIALIZED) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    ScaledEnabled = AppleDisplayScaledModesEnabled(Device);
    IsScaledPin = (BOOLEAN)(ScaledEnabled && HasSourcePin && Device != NULL &&
                            (SourceWidth != Device->FrameBuffer.width ||
                             SourceHeight != Device->FrameBuffer.height));
    ScalingOk = (!IsScaledPin &&
                 Path->ContentTransformation.Scaling == D3DKMDT_VPPS_IDENTITY) ||
                Path->ContentTransformation.Scaling == D3DKMDT_VPPS_CENTERED ||
                (ScaledEnabled &&
                 (Path->ContentTransformation.Scaling ==
                      D3DKMDT_VPPS_STRETCHED ||
                  Path->ContentTransformation.Scaling ==
                      D3DKMDT_VPPS_ASPECTRATIOCENTEREDMAX)) ||
                Path->ContentTransformation.Scaling == D3DKMDT_VPPS_NOTSPECIFIED ||
                Path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNINITIALIZED ||
                (AllowUnpinned && Path->ContentTransformation.Scaling ==
                                      D3DKMDT_VPPS_UNPINNED);
    /* Identity only, matching the RotationSupport the cofunctional
     * enumeration advertises.  Accepting Rotate90/270 here while never
     * publishing a transposed source mode told DMM rotated VidPNs were
     * supported when no mode set could ever realize them. */
    RotationOk = Path->ContentTransformation.Rotation == D3DKMDT_VPPR_IDENTITY ||
                 Path->ContentTransformation.Rotation == D3DKMDT_VPPR_NOTSPECIFIED ||
                 Path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNINITIALIZED ||
                 (AllowUnpinned && Path->ContentTransformation.Rotation ==
                                       D3DKMDT_VPPR_UNPINNED);
    return ScalingOk && RotationOk
               ? STATUS_SUCCESS
               : STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
}

static NTSTATUS AppleDisplayValidatePath(
    const PAPPLE_DISPLAY_DEVICE Device,
    const D3DKMDT_VIDPN_PRESENT_PATH *Path, BOOLEAN AllowUnpinned)
{
    return AppleDisplayValidatePathForSource(
        Device, Path, AllowUnpinned, FALSE, 0u, 0u);
}

static BOOLEAN AppleDisplayPathMatches(
    const PAPPLE_DISPLAY_DEVICE Device,
    const D3DKMDT_VIDPN_PRESENT_PATH *Path, BOOLEAN AllowUnpinned)
{
    return NT_SUCCESS(AppleDisplayValidatePath(Device, Path, AllowUnpinned));
}

static enum asi_disp_rotation AppleDisplayCoreRotation(
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation)
{
    switch (Rotation) {
    case D3DKMDT_VPPR_ROTATE90:
        return ASI_DISP_ROTATE_90;
    case D3DKMDT_VPPR_ROTATE180:
        return ASI_DISP_ROTATE_180;
    case D3DKMDT_VPPR_ROTATE270:
        return ASI_DISP_ROTATE_270;
    default:
        return ASI_DISP_ROTATE_IDENTITY;
    }
}

static NTSTATUS AppleDisplayPinnedModesMatch(
    const PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPN_INTERFACE *VidPnInterface, D3DKMDT_HVIDPN VidPn,
    D3DKMDT_VIDPN_PRESENT_PATH_SCALING PathScaling,
    BOOLEAN *Matches, BOOLEAN *BothPinned)
{
    D3DKMDT_HVIDPNSOURCEMODESET hSourceModeSet = 0;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceInterface = NULL;
    const D3DKMDT_VIDPN_SOURCE_MODE *SourceMode = NULL;
    D3DKMDT_HVIDPNTARGETMODESET hTargetModeSet = 0;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetInterface = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *TargetMode = NULL;
    BOOLEAN HadSourcePin = FALSE;
    BOOLEAN HadTargetPin = FALSE;
    NTSTATUS Status;
    NTSTATUS ReleaseStatus;

    if (Matches == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *Matches = FALSE;
    if (BothPinned != NULL) {
        *BothPinned = FALSE;
    }

    Status = VidPnInterface->pfnAcquireSourceModeSet(
        VidPn, APPLE_DISPLAY_VIDPN_SOURCE_ID, &hSourceModeSet,
        &SourceInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = SourceInterface->pfnAcquirePinnedModeInfo(hSourceModeSet,
                                                       &SourceMode);
    HadSourcePin = (BOOLEAN)(NT_SUCCESS(Status) && SourceMode != NULL);
    if (NT_SUCCESS(Status) && SourceMode != NULL) {
        /* dxgkrnl's DESIRED pinned source mode: 1 = ours, 2 = foreign.
         * Written only when a pinned mode exists, so a later unpinned
         * probe never erases the evidence. */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagDesiredSrcPinned",
            AppleDisplaySourceModeMatchesForScaling(
                Device, SourceMode, PathScaling) ? 1u : 2u,
            FALSE);
    }
    if (NT_SUCCESS(Status) && SourceMode != NULL &&
        !AppleDisplaySourceModeMatchesForScaling(
            Device, SourceMode, PathScaling)) {
        Status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    if (SourceMode != NULL) {
        ReleaseStatus = SourceInterface->pfnReleaseModeInfo(hSourceModeSet,
                                                            SourceMode);
        if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
            Status = ReleaseStatus;
        }
    }
    ReleaseStatus = VidPnInterface->pfnReleaseSourceModeSet(VidPn,
                                                            hSourceModeSet);
    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
        Status = ReleaseStatus;
    }
    if (Status == STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Status = VidPnInterface->pfnAcquireTargetModeSet(
        VidPn, APPLE_DISPLAY_VIDPN_TARGET_ID, &hTargetModeSet,
        &TargetInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = TargetInterface->pfnAcquirePinnedModeInfo(hTargetModeSet,
                                                       &TargetMode);
    HadTargetPin = (BOOLEAN)(NT_SUCCESS(Status) && TargetMode != NULL);
    if (NT_SUCCESS(Status) && TargetMode != NULL) {
        /* dxgkrnl's DESIRED pinned target mode -- the strongest available
         * probe of a stale CCD-database restore.  Shape: 1 = our explicit
         * signal, 2 = the legacy NOTSPECIFIED shape (a mode this driver
         * can no longer publish through pfnAddMode), 3 = foreign.  The raw
         * fields identify exactly what dxgkrnl wants pinned. */
        const D3DKMDT_VIDEO_SIGNAL_INFO *S = &TargetMode->VideoSignalInfo;
        D3DKMDT_VIDEO_SIGNAL_INFO Expected;
        ULONG Shape;

        AppleDisplayFillDmmSignalInfo(Device, &Expected);
        if (AppleDisplaySignalInfosEqual(S, &Expected)) {
            Shape = 1u;
        } else {
            AppleDisplayFillNotSpecifiedSignalInfo(Device, &Expected);
            Shape = AppleDisplaySignalInfosEqual(S, &Expected) ? 2u : 3u;
        }
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtPinned",
                                   Shape, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtTotalCx",
                                   (ULONG)S->TotalSize.cx, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtTotalCy",
                                   (ULONG)S->TotalSize.cy, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtActiveCx",
                                   (ULONG)S->ActiveSize.cx, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtActiveCy",
                                   (ULONG)S->ActiveSize.cy, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtVSyncNum",
                                   S->VSyncFreq.Numerator, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtVSyncDen",
                                   S->VSyncFreq.Denominator, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtPixelRate",
                                   (ULONG)S->PixelRate, TRUE);
    }
    if (NT_SUCCESS(Status) && TargetMode != NULL &&
        !AppleDisplayTargetModeMatches(Device, TargetMode)) {
        Status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE;
    }
    if (TargetMode != NULL) {
        ReleaseStatus = TargetInterface->pfnReleaseModeInfo(hTargetModeSet,
                                                            TargetMode);
        if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
            Status = ReleaseStatus;
        }
    }
    ReleaseStatus = VidPnInterface->pfnReleaseTargetModeSet(VidPn,
                                                            hTargetModeSet);
    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
        Status = ReleaseStatus;
    }
    if (Status == STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    *Matches = TRUE;
    /* Fully pinned iff BOTH a source and a target pinned mode were present (and,
     * since we reached here, both matched ours).  A topology-only or half-pinned
     * probe VidPn is NOT fully pinned even though *Matches is vacuously TRUE --
     * the IsSupportedVidPn seamless-commit gate must only fire on the fully
     * pinned boot VidPn. */
    if (BothPinned != NULL) {
        *BothPinned = (BOOLEAN)(HadSourcePin && HadTargetPin);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayIsSupportedVidPnInner(
    _In_ const HANDLE hAdapter, _Inout_ DXGKARG_ISSUPPORTEDVIDPN *pIsSupportedVidPn)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    const DXGK_VIDPN_INTERFACE *VidPnInterface;
    D3DKMDT_HVIDPNTOPOLOGY hTopology;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface;
    SIZE_T NumPaths;
    NTSTATUS Status;

    if (Device == NULL || pIsSupportedVidPn == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    pIsSupportedVidPn->IsVidPnSupported = FALSE;
    if (pIsSupportedVidPn->hDesiredVidPn == 0) {
        /* The null VidPN (display off) is always supported. */
        pIsSupportedVidPn->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }

    Status = Device->DxgkInterface.DxgkCbQueryVidPnInterface(
        pIsSupportedVidPn->hDesiredVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1,
        &VidPnInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = VidPnInterface->pfnGetTopology(pIsSupportedVidPn->hDesiredVidPn,
                                            &hTopology, &TopologyInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = TopologyInterface->pfnGetNumPaths(hTopology, &NumPaths);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NumPaths == 0) {
        pIsSupportedVidPn->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    if (NumPaths == 1) {
        const D3DKMDT_VIDPN_PRESENT_PATH *Path = NULL;
        D3DKMDT_VIDPN_PRESENT_PATH_SCALING PathScaling = D3DKMDT_VPPS_UNPINNED;
        BOOLEAN ModesMatch = FALSE;
        BOOLEAN BothPinned = FALSE;

        Status = TopologyInterface->pfnAcquireFirstPathInfo(hTopology, &Path);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        PathScaling = Path->ContentTransformation.Scaling;
        pIsSupportedVidPn->IsVidPnSupported =
            AppleDisplayPathMatches(Device, Path, TRUE);
        Status = TopologyInterface->pfnReleasePathInfo(hTopology, Path);
        if (!NT_SUCCESS(Status)) {
            pIsSupportedVidPn->IsVidPnSupported = FALSE;
            return Status;
        }
        if (pIsSupportedVidPn->IsVidPnSupported) {
            Status = AppleDisplayPinnedModesMatch(
                Device, VidPnInterface, pIsSupportedVidPn->hDesiredVidPn,
                PathScaling, &ModesMatch, &BothPinned);
            if (!NT_SUCCESS(Status)) {
                pIsSupportedVidPn->IsVidPnSupported = FALSE;
                return Status;
            }
            pIsSupportedVidPn->IsVidPnSupported = ModesMatch;
        }

        (void)BothPinned;

        /* 0.1.207: the 0.1.201-0.1.206 IsSupportedVidPn "refuse the boot VidPn"
         * gate is REMOVED.  Its whole purpose was to force cofunc-first so our
         * rotation NARROWING (which CLEARED Offset0) would land non-live.  We no
         * longer clear Offset0 -- we report the correct realizable mask 0x11
         * (Identity|Offset0) which is BENIGN on a live path AND committable -- so
         * seamless-commit is fine and the refusal is obsolete (it was, in fact,
         * what blocked the commit -> the 0.1.204 black).  Answer IsSupportedVidPn
         * naturally now. */
    }
    return STATUS_SUCCESS;
}

/* Defined below; RecommendFunctionalVidPn builds and pins the native VidPN from
 * the same source and target modes the cofunctional enumeration publishes. */
static NTSTATUS AppleDisplayAddSourceModesForScaling(
    const PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNSOURCEMODESET hModeSet,
    D3DKMDT_VIDPN_PRESENT_PATH_SCALING PathScaling);
static NTSTATUS AppleDisplayAddSingleTargetMode(
    PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNTARGETMODESET hModeSet);
static NTSTATUS AppleDisplaySourceModeSetNeedsRebuild(
    PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNSOURCEMODESET hModeSet,
    D3DKMDT_VIDPN_PRESENT_PATH_SCALING PathScaling,
    BOOLEAN *NeedsRebuild);
static NTSTATUS AppleDisplayTargetModeSetNeedsRebuild(
    PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNTARGETMODESET hModeSet,
    BOOLEAN *NeedsRebuild);
static BOOLEAN AppleDisplaySourceModeSetWasConsumed(NTSTATUS Status);
static BOOLEAN AppleDisplayTargetModeSetWasConsumed(NTSTATUS Status);

/* 0.1.193 experiment gate: NO_RECOMMENDED was REFUTED on hardware (0.1.193 still
 * bugchecked 0x113 -- denying the recommendation did NOT stop the boot-commit,
     * confirming the live-path binding comes from DMM pinning a native mode, not
 * RecommendFunctionalVidPn).  Back to 0 = build+pin (the stable path). */
static volatile LONG AppleDisplayRecommendNoFunctionalVidPn = 0;

static NTSTATUS AppleDisplayRecommendFunctionalVidPn(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_RECOMMENDFUNCTIONALVIDPN *const pRecommendFunctionalVidPn)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    D3DKMDT_HVIDPN hVidPn;
    const DXGK_VIDPN_INTERFACE *VidPnInterface = NULL;
    D3DKMDT_HVIDPNTOPOLOGY hTopology = 0;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface = NULL;
    D3DKMDT_VIDPN_PRESENT_PATH *Path = NULL;
    D3DKMDT_HVIDPNSOURCEMODESET hSourceModeSet = 0;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetInterface = NULL;
    D3DKMDT_HVIDPNTARGETMODESET hTargetModeSet = 0;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetInterface = NULL;
    const D3DKMDT_VIDPN_SOURCE_MODE *AddedSource = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *AddedTarget = NULL;
    D3DKMDT_VIDEO_PRESENT_SOURCE_MODE_ID SourceModeId;
    D3DKMDT_VIDEO_PRESENT_TARGET_MODE_ID TargetModeId;
    BOOLEAN sourceSetOwned = FALSE;
    BOOLEAN targetSetOwned = FALSE;
    NTSTATUS Status;

    if (Device == NULL || pRecommendFunctionalVidPn == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    hVidPn = pRecommendFunctionalVidPn->hRecommendedFunctionalVidPn;

    /* 0.1.193 EXPERIMENT (RE step 5): return NO_RECOMMENDED so we hand dxgkrnl
     * NO committable functional VidPn.  Hypothesis: the boot-commit that makes
     * source0 "live" at the first cofunc enum (and makes the Identity update
     * fatal) is dxgkrnl building an active VidPn at start; denying it a
     * recommendation may keep the active VidPn empty during the initial DMM
     * negotiation, so the restored Identity pfnUpdatePathSupportInfo call clears
     * Offset0 non-live -> DMM converges -> OUR CommitVidPn.  If instead this just
     * makes dxgkrnl abandon the target (headless/black) or the path is still
     * live (0x113), the hypothesis is refuted and RecommendFunctionalVidPn must
     * build+pin (the code below, kept reachable via the volatile gate). */
    if (AppleDisplayRecommendNoFunctionalVidPn != 0) {
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }

    /* DMM's own cofunctional search could not pair our native modes into a
     * committable VidPN, so when dxgkrnl falls back to asking the driver to
     * build one we must actually build it -- returning NO_RECOMMENDED here is
     * the terminal "this target can display nothing", after which dxgkrnl
     * abandons the target and simulates the headless WinDisc source.  Construct
     * the one path source0 -> target0 and PIN the first native source mode and
     * the single target mode (from the same helpers cofunc uses, so the pair
     * matches IsSupportedVidPn/CommitVidPn exactly). */
    Status = Device->DxgkInterface.DxgkCbQueryVidPnInterface(
        hVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &VidPnInterface);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = VidPnInterface->pfnGetTopology(hVidPn, &hTopology,
                                            &TopologyInterface);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }

    /* ---- present path source0 -> target0 ---- */
    Status = TopologyInterface->pfnCreateNewPathInfo(hTopology, &Path);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Path->VidPnSourceId = APPLE_DISPLAY_VIDPN_SOURCE_ID;
    Path->VidPnTargetId = APPLE_DISPLAY_VIDPN_TARGET_ID;
    Path->ImportanceOrdinal = D3DKMDT_VPPI_PRIMARY;
    Path->ContentTransformation.Scaling = D3DKMDT_VPPS_IDENTITY;
    Path->ContentTransformation.ScalingSupport.Identity = 1;
    if (AppleDisplayScaledModesEnabled(Device)) {
        Path->ContentTransformation.ScalingSupport.Centered = 1;
        Path->ContentTransformation.ScalingSupport.Stretched = 1;
        Path->ContentTransformation.ScalingSupport.AspectRatioCenteredMax = 1;
    }
    Path->ContentTransformation.Rotation = D3DKMDT_VPPR_IDENTITY;
    /* Identity uses the paired content/offset support bits in dxgkrnl's BML
     * contract.  This initializes a newly created non-live path; it is not the
     * forbidden live-path pfnUpdatePathSupportInfo mutation. */
    Path->ContentTransformation.RotationSupport.Identity = 1;
    Path->ContentTransformation.RotationSupport.Offset0 = 1;
    Path->VidPnTargetColorBasis = D3DKMDT_CB_SCRGB;
    Path->VidPnTargetColorCoeffDynamicRanges.FirstChannel = 8;
    Path->VidPnTargetColorCoeffDynamicRanges.SecondChannel = 8;
    Path->VidPnTargetColorCoeffDynamicRanges.ThirdChannel = 8;
    Path->VidPnTargetColorCoeffDynamicRanges.FourthChannel = 0;
    Path->Content = D3DKMDT_VPPC_GRAPHICS;
    Path->CopyProtection.CopyProtectionType = D3DKMDT_VPPMT_NOPROTECTION;
    Path->CopyProtection.CopyProtectionSupport.NoProtection = 1;
    Path->GammaRamp.Type = D3DDDI_GAMMARAMP_DEFAULT;
    Path->GammaRamp.DataSize = 0;
    Status = TopologyInterface->pfnAddPath(hTopology, Path);
    if (!NT_SUCCESS(Status)) {
        (VOID)TopologyInterface->pfnReleasePathInfo(hTopology, Path);
        goto Done;
    }
    Path = NULL; /* the topology owns it now */

    /* ---- source mode set: add our native mode + pin ---- */
    Status = VidPnInterface->pfnCreateNewSourceModeSet(
        hVidPn, APPLE_DISPLAY_VIDPN_SOURCE_ID, &hSourceModeSet,
        &SourceModeSetInterface);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    sourceSetOwned = TRUE;
    Status = AppleDisplayAddSourceModesForScaling(
        Device, SourceModeSetInterface, hSourceModeSet, D3DKMDT_VPPS_UNPINNED);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = SourceModeSetInterface->pfnAcquireFirstModeInfo(hSourceModeSet,
                                                             &AddedSource);
    if (!NT_SUCCESS(Status) || AddedSource == NULL) {
        if (NT_SUCCESS(Status)) {
            Status = STATUS_UNSUCCESSFUL;
        }
        goto Done;
    }
    SourceModeId = AddedSource->Id;
    (VOID)SourceModeSetInterface->pfnReleaseModeInfo(hSourceModeSet, AddedSource);
    AddedSource = NULL;
    Status = SourceModeSetInterface->pfnPinMode(hSourceModeSet, SourceModeId);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = VidPnInterface->pfnAssignSourceModeSet(
        hVidPn, APPLE_DISPLAY_VIDPN_SOURCE_ID, hSourceModeSet);
    if (AppleDisplaySourceModeSetWasConsumed(Status)) {
        sourceSetOwned = FALSE;
    }
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }

    /* ---- target mode set: add our native mode + pin ---- */
    Status = VidPnInterface->pfnCreateNewTargetModeSet(
        hVidPn, APPLE_DISPLAY_VIDPN_TARGET_ID, &hTargetModeSet,
        &TargetModeSetInterface);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    targetSetOwned = TRUE;
    Status = AppleDisplayAddSingleTargetMode(Device, TargetModeSetInterface,
                                             hTargetModeSet);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = TargetModeSetInterface->pfnAcquireFirstModeInfo(hTargetModeSet,
                                                             &AddedTarget);
    if (!NT_SUCCESS(Status) || AddedTarget == NULL) {
        if (NT_SUCCESS(Status)) {
            Status = STATUS_UNSUCCESSFUL;
        }
        goto Done;
    }
    TargetModeId = AddedTarget->Id;
    (VOID)TargetModeSetInterface->pfnReleaseModeInfo(hTargetModeSet, AddedTarget);
    AddedTarget = NULL;
    Status = TargetModeSetInterface->pfnPinMode(hTargetModeSet, TargetModeId);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = VidPnInterface->pfnAssignTargetModeSet(
        hVidPn, APPLE_DISPLAY_VIDPN_TARGET_ID, hTargetModeSet);
    if (AppleDisplayTargetModeSetWasConsumed(Status)) {
        targetSetOwned = FALSE;
    }
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }

    Status = STATUS_SUCCESS;

Done:
    if (sourceSetOwned && VidPnInterface != NULL) {
        (VOID)VidPnInterface->pfnReleaseSourceModeSet(hVidPn, hSourceModeSet);
    }
    if (targetSetOwned && VidPnInterface != NULL) {
        (VOID)VidPnInterface->pfnReleaseTargetModeSet(hVidPn, hTargetModeSet);
    }
    if (Device != NULL) {
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.recommend_functional_calls,
            &Device->RuntimeTelemetry.last_recommend_functional_status,
            Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayAddSourceModePair(
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNSOURCEMODESET hModeSet,
    UINT Width, UINT Height, UINT Stride)
{
    D3DKMDT_VIDPN_SOURCE_MODE *Mode;
    NTSTATUS Status;

    Status = ModeSetInterface->pfnCreateNewModeInfo(hModeSet, &Mode);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Mode->Type = D3DKMDT_RMT_GRAPHICS;
    Mode->Format.Graphics.PrimSurfSize.cx = (LONG)Width;
    Mode->Format.Graphics.PrimSurfSize.cy = (LONG)Height;
    Mode->Format.Graphics.VisibleRegionSize = Mode->Format.Graphics.PrimSurfSize;
    Mode->Format.Graphics.Stride = Stride;
    Mode->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
    Mode->Format.Graphics.ColorBasis = D3DKMDT_CB_SCRGB;
    Mode->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;

    Status = ModeSetInterface->pfnAddMode(hModeSet, Mode);
    if (!NT_SUCCESS(Status)) {
        (VOID)ModeSetInterface->pfnReleaseModeInfo(hModeSet, Mode);
        return Status;
    }

    /* DMM canonicalizes the desktop primary to X8R8G8B8/sRGB on this OS.
     * SourceModeMatches accepts that valid pin, so every non-source pivot must
     * publish the same concrete counterpart or the source mode set cannot
     * converge.  Keep the A8/scRGB display-only mode above as the first mode
     * used by RecommendFunctionalVidPn. */
    Status = ModeSetInterface->pfnCreateNewModeInfo(hModeSet, &Mode);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Mode->Type = D3DKMDT_RMT_GRAPHICS;
    Mode->Format.Graphics.PrimSurfSize.cx = (LONG)Width;
    Mode->Format.Graphics.PrimSurfSize.cy = (LONG)Height;
    Mode->Format.Graphics.VisibleRegionSize = Mode->Format.Graphics.PrimSurfSize;
    Mode->Format.Graphics.Stride = Stride;
    Mode->Format.Graphics.PixelFormat = D3DDDIFMT_X8R8G8B8;
    Mode->Format.Graphics.ColorBasis = D3DKMDT_CB_SRGB;
    Mode->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;

    Status = ModeSetInterface->pfnAddMode(hModeSet, Mode);
    if (!NT_SUCCESS(Status)) {
        (VOID)ModeSetInterface->pfnReleaseModeInfo(hModeSet, Mode);
        return Status;
    }

#if defined(APPLE_DISPLAY_EMBEDDED_LIBRARY)
    /* Expose D3DDDIFMT_A8B8G8R8 (DXGI_FORMAT_R8G8B8A8_UNORM / _SRGB) for full
     * WDDM2 callers that query RGBA8 display modes via DXGI GetDisplayModeList.
     * Added after A8R8G8B8/X8R8G8B8 so RecommendFunctionalVidPn continues to
     * pin native BGRA32 as the default desktop mode; non-fatal if DMM declines
     * the additional pixel format. */
    Status = ModeSetInterface->pfnCreateNewModeInfo(hModeSet, &Mode);
    if (NT_SUCCESS(Status)) {
        Mode->Type = D3DKMDT_RMT_GRAPHICS;
        Mode->Format.Graphics.PrimSurfSize.cx = (LONG)Width;
        Mode->Format.Graphics.PrimSurfSize.cy = (LONG)Height;
        Mode->Format.Graphics.VisibleRegionSize = Mode->Format.Graphics.PrimSurfSize;
        Mode->Format.Graphics.Stride = Stride;
        Mode->Format.Graphics.PixelFormat = D3DDDIFMT_A8B8G8R8;
        Mode->Format.Graphics.ColorBasis = D3DKMDT_CB_SCRGB;
        Mode->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
        Status = ModeSetInterface->pfnAddMode(hModeSet, Mode);
        if (!NT_SUCCESS(Status)) {
            (VOID)ModeSetInterface->pfnReleaseModeInfo(hModeSet, Mode);
        }
    }
    return STATUS_SUCCESS;
#else
    return Status;
#endif
}

static NTSTATUS AppleDisplayAddSourceModesForScaling(
    const PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNSOURCEMODESET hModeSet,
    D3DKMDT_VIDPN_PRESENT_PATH_SCALING PathScaling)
{
    NTSTATUS Status;

    /* Native resolution is always added first so RecommendFunctionalVidPn
     * pins native panel resolution as the default boot mode. */
    Status = AppleDisplayAddSourceModePair(
        ModeSetInterface, hModeSet,
        Device->FrameBuffer.width, Device->FrameBuffer.height,
        Device->FrameBuffer.stride);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (AppleDisplayScaledModesEnabled(Device) &&
        PathScaling != D3DKMDT_VPPS_IDENTITY) {
        struct asi_disp_mode_size Modes[ASI_DISP_MAX_SCALED_MODES];
        uint32_t Count = asi_disp_scaled_modes_for_panel(
            Device->FrameBuffer.width, Device->FrameBuffer.height,
            Modes, ASI_DISP_MAX_SCALED_MODES);
        uint32_t Index;

        for (Index = 1u; Index < Count; Index++) {
            Status = AppleDisplayAddSourceModePair(
                ModeSetInterface, hModeSet,
                Modes[Index].width, Modes[Index].height,
                Modes[Index].width * 4u);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayAddSingleTargetMode(
    PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNTARGETMODESET hModeSet)
{
    D3DKMDT_VIDPN_TARGET_MODE *Mode;
    NTSTATUS Status;

    /* Full WDDM2 rejects the BasicDisplay/KMDOD NOTSPECIFIED target shape
     * with STATUS_GRAPHICS_INVALID_FREQUENCY even when it is the only mode in
     * the set.  Publish exactly one explicit mode carrying the proven
     * UTM/Vc4 synthetic signal (see AppleDisplayFillSignalInfo);
     * RecommendMonitorModes adds the identical signal, so the
     * (target, monitor) pair DMM pins always exists.  The EDID keeps the
     * monitor identity and is deliberately not the source of this
     * signal. */
    Status = ModeSetInterface->pfnCreateNewModeInfo(hModeSet, &Mode);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    AppleDisplayFillDmmSignalInfo(Device, &Mode->VideoSignalInfo);
    Mode->Preference = D3DKMDT_MP_PREFERRED;
    Status = ModeSetInterface->pfnAddMode(hModeSet, Mode);
    if (!NT_SUCCESS(Status)) {
        (VOID)ModeSetInterface->pfnReleaseModeInfo(hModeSet, Mode);
    }
    /* Raw pfnAddMode status, before the ALREADY_IN_MODESET normalization
     * on return. */
    AppleDisplayWriteDiagValue(Device, L"AgxDiagTargetAddStatus",
                               (ULONG)Status, FALSE);

    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
#if APPLE_DISPLAY_DIRECT_SESSION
        /* J813: the sample-shaped mode is the "NOTSPECIFIED" slot; the
         * explicit one was not attempted. */
        if (AppleDisplayDirectDmmDisplayOnly()) {
            Device->RuntimeTelemetry.target_native_add_status =
                (int32_t)STATUS_NOT_SUPPORTED;
            Device->RuntimeTelemetry.target_fallback_add_status =
                (int32_t)Status;
        } else
#endif
        {
        Device->RuntimeTelemetry.target_native_add_status =
            (int32_t)Status;
        Device->RuntimeTelemetry.target_fallback_add_status =
            (int32_t)STATUS_NOT_SUPPORTED;
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
    }
    return Status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET
               ? STATUS_SUCCESS
               : Status;
}

/* An unpinned set is a constraint supplied by DMM, not an empty request.  DMM
 * may deliberately narrow our source alternatives while solving another
 * pivot.  Replacing an already-compatible set creates fresh mode identities
 * and widens that constraint again, which restarts basic-mode-list
 * functionalization indefinitely.  Preserve every nonempty set whose members
 * are already usable; rebuild only an empty set or one containing a foreign
 * mode. */
static NTSTATUS AppleDisplaySourceModeSetNeedsRebuild(
    PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNSOURCEMODESET hModeSet,
    D3DKMDT_VIDPN_PRESENT_PATH_SCALING PathScaling,
    BOOLEAN *NeedsRebuild)
{
    const D3DKMDT_VIDPN_SOURCE_MODE *Mode = NULL;
    struct apple_display_source_mode_census_v1 Census;
    struct apple_display_source_mode_expectation_v1 Expected;
    BOOLEAN WantScaled;
    BOOLEAN HasScaled = FALSE;
    NTSTATUS Status;

    if (Device == NULL || ModeSetInterface == NULL || NeedsRebuild == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    WantScaled = (BOOLEAN)(AppleDisplayScaledModesEnabled(Device) &&
                           PathScaling != D3DKMDT_VPPS_IDENTITY);
    AppleDisplayInitializeSourceModeCensus(&Census);
    RtlZeroMemory(&Expected, sizeof(Expected));
    Expected.graphics_type = (uint32_t)D3DKMDT_RMT_GRAPHICS;
    Expected.width = Device->FrameBuffer.width;
    Expected.height = Device->FrameBuffer.height;
    Expected.minimum_stride = Device->FrameBuffer.width * 4;
    Expected.pixel_format_a8 = (uint32_t)D3DDDIFMT_A8R8G8B8;
    Expected.pixel_format_x8 = (uint32_t)D3DDDIFMT_X8R8G8B8;
    Expected.color_basis_scrgb = (uint32_t)D3DKMDT_CB_SCRGB;
    Expected.color_basis_srgb = (uint32_t)D3DKMDT_CB_SRGB;
    Expected.color_basis_uninitialized =
        (uint32_t)D3DKMDT_CB_UNINITIALIZED;
    Expected.direct_access_mode = (uint32_t)D3DKMDT_PVAM_DIRECT;
    *NeedsRebuild = TRUE;
    Status = ModeSetInterface->pfnAcquireFirstModeInfo(hModeSet, &Mode);
    if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET ||
        (NT_SUCCESS(Status) && Mode == NULL)) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    *NeedsRebuild = FALSE;
    for (;;) {
        const D3DKMDT_VIDPN_SOURCE_MODE *Next = NULL;
        struct apple_display_source_mode_fields_v1 Fields;
        BOOLEAN Matches;
        NTSTATUS ReleaseStatus;

        Matches = AppleDisplaySourceModeMatchesForScaling(
            Device, Mode, PathScaling);
        if (Matches && Mode->Type == D3DKMDT_RMT_GRAPHICS &&
            (Mode->Format.Graphics.PrimSurfSize.cx != Device->FrameBuffer.width ||
             Mode->Format.Graphics.PrimSurfSize.cy != Device->FrameBuffer.height)) {
            HasScaled = TRUE;
        }
        AppleDisplayPackSourceModeFields(Mode, &Fields);
        AppleDisplayRecordSourceModeCensus(
            &Census, &Fields, &Expected, Matches);
        if (!Matches) {
            *NeedsRebuild = TRUE;
        }
        Status = ModeSetInterface->pfnAcquireNextModeInfo(hModeSet, Mode, &Next);
        ReleaseStatus = ModeSetInterface->pfnReleaseModeInfo(hModeSet, Mode);
        Mode = NULL;
        if (!NT_SUCCESS(ReleaseStatus)) {
            if (Next != NULL) {
                (VOID)ModeSetInterface->pfnReleaseModeInfo(hModeSet, Next);
            }
            AppleDisplayPublishSourceModeCensus(Device, &Census);
            return ReleaseStatus;
        }
        if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
            if (WantScaled && !HasScaled) {
                *NeedsRebuild = TRUE;
            }
            AppleDisplayPublishSourceModeCensus(Device, &Census);
            return STATUS_SUCCESS;
        }
        if (!NT_SUCCESS(Status)) {
            AppleDisplayPublishSourceModeCensus(Device, &Census);
            return Status;
        }
        if (Next == NULL) {
            AppleDisplayPublishSourceModeCensus(Device, &Census);
            return STATUS_GRAPHICS_INVALID_VIDPN_SOURCEMODESET;
        }
        Mode = Next;
    }
}

static NTSTATUS AppleDisplayTargetModeSetNeedsRebuild(
    PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNTARGETMODESET hModeSet,
    BOOLEAN *NeedsRebuild)
{
    const D3DKMDT_VIDPN_TARGET_MODE *Mode = NULL;
    struct apple_display_target_mode_census_v1 Census;
    struct apple_display_target_mode_fields_v1 Exact;
    struct apple_display_target_mode_fields_v1 Legacy;
    D3DKMDT_VIDEO_SIGNAL_INFO Signal;
    NTSTATUS Status;

    if (Device == NULL || ModeSetInterface == NULL || NeedsRebuild == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    AppleDisplayInitializeTargetModeCensus(&Census);
    AppleDisplayFillDmmSignalInfo(Device, &Signal);
    AppleDisplayPackSignalFields(&Signal, &Exact);
    AppleDisplayFillNotSpecifiedSignalInfo(Device, &Signal);
    AppleDisplayPackSignalFields(&Signal, &Legacy);
    *NeedsRebuild = TRUE;
    Status = ModeSetInterface->pfnAcquireFirstModeInfo(hModeSet, &Mode);
    if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET ||
        (NT_SUCCESS(Status) && Mode == NULL)) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    *NeedsRebuild = FALSE;
    for (;;) {
        const D3DKMDT_VIDPN_TARGET_MODE *Next = NULL;
        struct apple_display_target_mode_fields_v1 Fields;
        BOOLEAN Matches;
        NTSTATUS ReleaseStatus;

        Matches = AppleDisplayTargetModeMatches(Device, Mode);
        AppleDisplayPackTargetModeFields(Mode, &Fields);
        AppleDisplayRecordTargetModeCensus(
            &Census, &Fields, &Exact, &Legacy, Matches);
        if (!Matches) {
            *NeedsRebuild = TRUE;
        }
        Status = ModeSetInterface->pfnAcquireNextModeInfo(hModeSet, Mode, &Next);
        ReleaseStatus = ModeSetInterface->pfnReleaseModeInfo(hModeSet, Mode);
        Mode = NULL;
        if (!NT_SUCCESS(ReleaseStatus)) {
            if (Next != NULL) {
                (VOID)ModeSetInterface->pfnReleaseModeInfo(hModeSet, Next);
            }
            AppleDisplayPublishTargetModeCensus(Device, &Census);
            return ReleaseStatus;
        }
        if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
            AppleDisplayPublishTargetModeCensus(Device, &Census);
            return STATUS_SUCCESS;
        }
        if (!NT_SUCCESS(Status)) {
            AppleDisplayPublishTargetModeCensus(Device, &Census);
            return Status;
        }
        if (Next == NULL) {
            AppleDisplayPublishTargetModeCensus(Device, &Census);
            return STATUS_GRAPHICS_INVALID_VIDPN_TARGETMODESET;
        }
        Mode = Next;
    }
}

/* pfnAssign{Source,Target}ModeSet consumes the new mode-set handle after it
 * has validated the three identity arguments, even when assignment then
 * fails (for example because a pinned mode would be removed). It leaves the
 * handle owned by the caller only for the documented invalid-identity
 * failures. Keeping this distinction explicit prevents a DMM-owned handle
 * from being released twice on an error path. */
static BOOLEAN AppleDisplaySourceModeSetWasConsumed(NTSTATUS Status)
{
    return Status != STATUS_GRAPHICS_INVALID_VIDPN &&
           Status != STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE &&
           Status != STATUS_GRAPHICS_INVALID_VIDPN_SOURCEMODESET;
}

static BOOLEAN AppleDisplayTargetModeSetWasConsumed(NTSTATUS Status)
{
    return Status != STATUS_GRAPHICS_INVALID_VIDPN &&
           Status != STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET &&
           Status != STATUS_GRAPHICS_INVALID_VIDPN_TARGETMODESET;
}

typedef struct _APPLE_DISPLAY_ENUM_DIAGNOSTICS {
    uint32_t PivotType;
    uint32_t PivotSourceId;
    uint32_t PivotTargetId;
    uint32_t PathsSeen;
    uint32_t LastPathSourceId;
    uint32_t LastPathTargetId;
    uint32_t SourcePinnedSeen;
    uint32_t SourceUnpinnedSeen;
    uint32_t SourceRebuilds;
    uint32_t TargetPinnedSeen;
    uint32_t TargetUnpinnedSeen;
    uint32_t TargetRebuilds;
    uint32_t PathUpdates;
    uint32_t LastScaling;
    uint32_t LastScalingSupportBefore;
    uint32_t LastScalingSupportAfter;
    uint32_t LastRotation;
    uint32_t LastRotationSupportBefore;
    uint32_t LastRotationSupportAfter;
    uint32_t LastTargetColorBasis;
} APPLE_DISPLAY_ENUM_DIAGNOSTICS;

static uint32_t AppleDisplayScalingSupportMask(
    _In_ const D3DKMDT_VIDPN_PRESENT_PATH_SCALING_SUPPORT *Support)
{
    return ((uint32_t)Support->Identity << 0) |
           ((uint32_t)Support->Centered << 1) |
           ((uint32_t)Support->Stretched << 2) |
           ((uint32_t)Support->AspectRatioCenteredMax << 3) |
           ((uint32_t)Support->Custom << 4);
}

static uint32_t AppleDisplayRotationSupportMask(
    _In_ const D3DKMDT_VIDPN_PRESENT_PATH_ROTATION_SUPPORT *Support)
{
    return ((uint32_t)Support->Identity << 0) |
           ((uint32_t)Support->Rotate90 << 1) |
           ((uint32_t)Support->Rotate180 << 2) |
           ((uint32_t)Support->Rotate270 << 3) |
           ((uint32_t)Support->Offset0 << 4) |
           ((uint32_t)Support->Offset90 << 5) |
           ((uint32_t)Support->Offset180 << 6) |
           ((uint32_t)Support->Offset270 << 7);
}

static NTSTATUS AppleDisplayEnumVidPnCofuncModalityInner(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_ENUMVIDPNCOFUNCMODALITY *const pEnumCofuncModality,
    _Out_ uint32_t *FailStep,
    _Out_ APPLE_DISPLAY_ENUM_DIAGNOSTICS *Diagnostics)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    const DXGK_VIDPN_INTERFACE *VidPnInterface;
    D3DKMDT_HVIDPNTOPOLOGY hTopology;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface;
    const D3DKMDT_VIDPN_PRESENT_PATH *Path;
    NTSTATUS Status;

    /* FailStep names the call that is ABOUT to run; on a failure return it
     * therefore names the call that produced the status.  Costs nothing on
     * success and converts one status into a located status. */
    *FailStep = APPLE_DISPLAY_ENUM_STEP_NONE;
    if (Device == NULL || pEnumCofuncModality == NULL ||
        Diagnostics == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(Diagnostics, sizeof(*Diagnostics));
    Diagnostics->PivotType = (uint32_t)pEnumCofuncModality->EnumPivotType;
    Diagnostics->PivotSourceId = UINT32_MAX;
    Diagnostics->PivotTargetId = UINT32_MAX;
    switch (pEnumCofuncModality->EnumPivotType) {
    case D3DKMDT_EPT_VIDPNSOURCE:
        Diagnostics->PivotSourceId =
            (uint32_t)pEnumCofuncModality->EnumPivot.VidPnSourceId;
        break;
    case D3DKMDT_EPT_VIDPNTARGET:
        Diagnostics->PivotTargetId =
            (uint32_t)pEnumCofuncModality->EnumPivot.VidPnTargetId;
        break;
    case D3DKMDT_EPT_SCALING:
    case D3DKMDT_EPT_ROTATION:
        Diagnostics->PivotSourceId =
            (uint32_t)pEnumCofuncModality->EnumPivot.VidPnSourceId;
        Diagnostics->PivotTargetId =
            (uint32_t)pEnumCofuncModality->EnumPivot.VidPnTargetId;
        break;
    default:
        break;
    }
    *FailStep = APPLE_DISPLAY_ENUM_STEP_QUERY_VIDPN_INTERFACE;
    Status = Device->DxgkInterface.DxgkCbQueryVidPnInterface(
        pEnumCofuncModality->hConstrainingVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1,
        &VidPnInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    *FailStep = APPLE_DISPLAY_ENUM_STEP_GET_TOPOLOGY;
    Status = VidPnInterface->pfnGetTopology(pEnumCofuncModality->hConstrainingVidPn,
                                            &hTopology, &TopologyInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    for (Status = TopologyInterface->pfnAcquireFirstPathInfo(hTopology, &Path);
         Status == STATUS_SUCCESS;) {
        const D3DKMDT_VIDPN_PRESENT_PATH *NextPath = NULL;
        Diagnostics->PathsSeen++;
        Diagnostics->LastPathSourceId = (uint32_t)Path->VidPnSourceId;
        Diagnostics->LastPathTargetId = (uint32_t)Path->VidPnTargetId;
        Diagnostics->LastScaling =
            (uint32_t)Path->ContentTransformation.Scaling;
        Diagnostics->LastScalingSupportBefore =
            AppleDisplayScalingSupportMask(
                &Path->ContentTransformation.ScalingSupport);
        Diagnostics->LastScalingSupportAfter =
            Diagnostics->LastScalingSupportBefore;
        Diagnostics->LastRotation =
            (uint32_t)Path->ContentTransformation.Rotation;
        Diagnostics->LastRotationSupportBefore =
            AppleDisplayRotationSupportMask(
                &Path->ContentTransformation.RotationSupport);
        Diagnostics->LastRotationSupportAfter =
            Diagnostics->LastRotationSupportBefore;
        Diagnostics->LastTargetColorBasis =
            (uint32_t)Path->VidPnTargetColorBasis;

        /* 0.1.189 DIAGNOSTIC: record the rotation/scaling support DMM presents
         * on this path, keyed by pivot type, so the NO_PIVOT key reflects the
         * TRUE seeded default rather than a rotation-pivot's test value.  Packed:
         * [0:7] rot_supp_before, [8:15] scal_supp_before, [16:23] pivot type,
         * [24:31] path Rotation.  The livelock keeps Windows up, so these are
         * read live over SSH -- no flush.  Settles whether SupportSmoothRotation=
         * FALSE actually removed Offset0 (bit4) from the default. */
        {
            ULONG DbgPacked =
                (Diagnostics->LastRotationSupportBefore & 0xffu) |
                ((Diagnostics->LastScalingSupportBefore & 0xffu) << 8) |
                (((uint32_t)pEnumCofuncModality->EnumPivotType & 0xffu) << 16) |
                ((Diagnostics->LastRotation & 0xffu) << 24);
            PCWSTR DbgKey;
            switch (pEnumCofuncModality->EnumPivotType) {
            case D3DKMDT_EPT_VIDPNSOURCE: DbgKey = L"AgxDbgCofuncSrc"; break;
            case D3DKMDT_EPT_VIDPNTARGET: DbgKey = L"AgxDbgCofuncTgt"; break;
            case D3DKMDT_EPT_SCALING:     DbgKey = L"AgxDbgCofuncScal"; break;
            case D3DKMDT_EPT_ROTATION:    DbgKey = L"AgxDbgCofuncRot"; break;
            default:                      DbgKey = L"AgxDbgCofuncNoPiv"; break;
            }
            AppleDisplayWriteDiagValue(Device, DbgKey, DbgPacked, FALSE);
        }

        *FailStep = APPLE_DISPLAY_ENUM_STEP_VALIDATE_PATH;
        Status = AppleDisplayValidatePath(Device, Path, TRUE);
        if (!NT_SUCCESS(Status)) {
            goto ReleasePath;
        }

        BOOLEAN SourcePinned = FALSE;
        UINT PinnedSourceW = 0u;
        UINT PinnedSourceH = 0u;

        /* Source: publish the cofunctional modes if this path's source
         * is not the enumeration pivot and has no pinned mode yet. */
        {
            D3DKMDT_HVIDPNSOURCEMODESET hSourceModeSet;
            const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetInterface;
            const D3DKMDT_VIDPN_SOURCE_MODE *PinnedMode = NULL;

            *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_ACQUIRE;
            Status = VidPnInterface->pfnAcquireSourceModeSet(
                pEnumCofuncModality->hConstrainingVidPn, Path->VidPnSourceId,
                &hSourceModeSet, &SourceModeSetInterface);
            if (!NT_SUCCESS(Status)) {
                goto ReleasePath;
            }
            *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_PINNED_QUERY;
            Status = SourceModeSetInterface->pfnAcquirePinnedModeInfo(hSourceModeSet,
                                                                      &PinnedMode);
            if (NT_SUCCESS(Status)) {
                if (PinnedMode != NULL) {
                    Diagnostics->SourcePinnedSeen++;
                    SourcePinned = TRUE;
                    PinnedSourceW = (UINT)PinnedMode->Format.Graphics.PrimSurfSize.cx;
                    PinnedSourceH = (UINT)PinnedMode->Format.Graphics.PrimSurfSize.cy;
                } else {
                    Diagnostics->SourceUnpinnedSeen++;
                }
            }
            if (NT_SUCCESS(Status) && PinnedMode == NULL &&
                !(pEnumCofuncModality->EnumPivotType ==
                      D3DKMDT_EPT_VIDPNSOURCE &&
                  pEnumCofuncModality->EnumPivot.VidPnSourceId ==
                      Path->VidPnSourceId)) {
                BOOLEAN NeedsRebuild;

                *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_PINNED_QUERY;
                Status = AppleDisplaySourceModeSetNeedsRebuild(
                    Device, SourceModeSetInterface, hSourceModeSet,
                    Path->ContentTransformation.Scaling, &NeedsRebuild);
                if (!NT_SUCCESS(Status)) {
                    (VOID)VidPnInterface->pfnReleaseSourceModeSet(
                        pEnumCofuncModality->hConstrainingVidPn,
                        hSourceModeSet);
                    goto ReleasePath;
                }
                if (!NeedsRebuild) {
                    Status = VidPnInterface->pfnReleaseSourceModeSet(
                        pEnumCofuncModality->hConstrainingVidPn,
                        hSourceModeSet);
                    if (!NT_SUCCESS(Status)) {
                        goto ReleasePath;
                    }
                    Status = STATUS_SUCCESS;
                    goto SourceModeSetDone;
                }
            }
            if (NT_SUCCESS(Status) && PinnedMode == NULL &&
                !(pEnumCofuncModality->EnumPivotType ==
                      D3DKMDT_EPT_VIDPNSOURCE &&
                  pEnumCofuncModality->EnumPivot.VidPnSourceId ==
                      Path->VidPnSourceId)) {
                D3DKMDT_HVIDPNSOURCEMODESET hNewModeSet;
                const DXGK_VIDPNSOURCEMODESET_INTERFACE *NewModeSetInterface;
                NTSTATUS ReleaseStatus;
                BOOLEAN NewModeSetOwned = TRUE;

                Diagnostics->SourceRebuilds++;

                *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_RELEASE_OLD;
                Status = VidPnInterface->pfnReleaseSourceModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, hSourceModeSet);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_CREATE;
                Status = VidPnInterface->pfnCreateNewSourceModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, Path->VidPnSourceId,
                    &hNewModeSet, &NewModeSetInterface);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_ADD_MODE;
                Status = AppleDisplayAddSourceModesForScaling(
                    Device, NewModeSetInterface, hNewModeSet,
                    Path->ContentTransformation.Scaling);
                if (NT_SUCCESS(Status)) {
                    *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_ASSIGN;
                    Status = VidPnInterface->pfnAssignSourceModeSet(
                        pEnumCofuncModality->hConstrainingVidPn,
                        Path->VidPnSourceId, hNewModeSet);
                    if (AppleDisplaySourceModeSetWasConsumed(Status)) {
                        NewModeSetOwned = FALSE;
                    }
                }
                if (NewModeSetOwned) {
                    ReleaseStatus = VidPnInterface->pfnReleaseSourceModeSet(
                        pEnumCofuncModality->hConstrainingVidPn, hNewModeSet);
                    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
                        Status = ReleaseStatus;
                    }
                }
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
            } else {
                if (PinnedMode != NULL) {
                    NTSTATUS ReleaseStatus =
                        SourceModeSetInterface->pfnReleaseModeInfo(
                            hSourceModeSet, PinnedMode);

                    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
                        Status = ReleaseStatus;
                    }
                }
                {
                    NTSTATUS ReleaseStatus;

                    *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_RELEASE;
                    ReleaseStatus =
                        VidPnInterface->pfnReleaseSourceModeSet(
                            pEnumCofuncModality->hConstrainingVidPn,
                            hSourceModeSet);

                    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
                        Status = ReleaseStatus;
                    }
                }
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                Status = STATUS_SUCCESS;
            }
SourceModeSetDone:
            ;
        }

        /* Target: same, for the target mode set. */
        {
            D3DKMDT_HVIDPNTARGETMODESET hTargetModeSet;
            const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetInterface;
            const D3DKMDT_VIDPN_TARGET_MODE *PinnedMode = NULL;

            *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_ACQUIRE;
            Status = VidPnInterface->pfnAcquireTargetModeSet(
                pEnumCofuncModality->hConstrainingVidPn, Path->VidPnTargetId,
                &hTargetModeSet, &TargetModeSetInterface);
            if (!NT_SUCCESS(Status)) {
                goto ReleasePath;
            }
            *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_PINNED_QUERY;
            Status = TargetModeSetInterface->pfnAcquirePinnedModeInfo(hTargetModeSet,
                                                                      &PinnedMode);
            if (NT_SUCCESS(Status)) {
                if (PinnedMode != NULL) {
                    Diagnostics->TargetPinnedSeen++;
                } else {
                    Diagnostics->TargetUnpinnedSeen++;
                }
            }
            if (NT_SUCCESS(Status) && PinnedMode == NULL &&
                !(pEnumCofuncModality->EnumPivotType ==
                      D3DKMDT_EPT_VIDPNTARGET &&
                  pEnumCofuncModality->EnumPivot.VidPnTargetId ==
                      Path->VidPnTargetId)) {
                BOOLEAN NeedsRebuild;

                *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_PINNED_QUERY;
                Status = AppleDisplayTargetModeSetNeedsRebuild(
                    Device, TargetModeSetInterface, hTargetModeSet,
                    &NeedsRebuild);
                if (!NT_SUCCESS(Status)) {
                    (VOID)VidPnInterface->pfnReleaseTargetModeSet(
                        pEnumCofuncModality->hConstrainingVidPn,
                        hTargetModeSet);
                    goto ReleasePath;
                }
                if (!NeedsRebuild) {
                    Status = VidPnInterface->pfnReleaseTargetModeSet(
                        pEnumCofuncModality->hConstrainingVidPn,
                        hTargetModeSet);
                    if (!NT_SUCCESS(Status)) {
                        goto ReleasePath;
                    }
                    Status = STATUS_SUCCESS;
                    goto TargetModeSetDone;
                }
            }
            if (NT_SUCCESS(Status) && PinnedMode == NULL &&
                !(pEnumCofuncModality->EnumPivotType ==
                      D3DKMDT_EPT_VIDPNTARGET &&
                  pEnumCofuncModality->EnumPivot.VidPnTargetId ==
                      Path->VidPnTargetId)) {
                D3DKMDT_HVIDPNTARGETMODESET hNewModeSet;
                const DXGK_VIDPNTARGETMODESET_INTERFACE *NewModeSetInterface;
                NTSTATUS ReleaseStatus;
                BOOLEAN NewModeSetOwned = TRUE;

                Diagnostics->TargetRebuilds++;

                *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_RELEASE_OLD;
                Status = VidPnInterface->pfnReleaseTargetModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, hTargetModeSet);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_CREATE;
                Status = VidPnInterface->pfnCreateNewTargetModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, Path->VidPnTargetId,
                    &hNewModeSet, &NewModeSetInterface);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_ADD_MODE;
                Status = AppleDisplayAddSingleTargetMode(Device, NewModeSetInterface,
                                                         hNewModeSet);
                if (NT_SUCCESS(Status)) {
                    *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_ASSIGN;
                    Status = VidPnInterface->pfnAssignTargetModeSet(
                        pEnumCofuncModality->hConstrainingVidPn,
                        Path->VidPnTargetId, hNewModeSet);
                    if (AppleDisplayTargetModeSetWasConsumed(Status)) {
                        NewModeSetOwned = FALSE;
                    }
                }
                if (NewModeSetOwned) {
                    ReleaseStatus = VidPnInterface->pfnReleaseTargetModeSet(
                        pEnumCofuncModality->hConstrainingVidPn, hNewModeSet);
                    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
                        Status = ReleaseStatus;
                    }
                }
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
            } else {
                if (PinnedMode != NULL) {
                    NTSTATUS ReleaseStatus =
                        TargetModeSetInterface->pfnReleaseModeInfo(
                            hTargetModeSet, PinnedMode);

                    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
                        Status = ReleaseStatus;
                    }
                }
                {
                    NTSTATUS ReleaseStatus;

                    *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_RELEASE;
                    ReleaseStatus =
                        VidPnInterface->pfnReleaseTargetModeSet(
                            pEnumCofuncModality->hConstrainingVidPn,
                            hTargetModeSet);

                    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
                        Status = ReleaseStatus;
                    }
                }
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                Status = STATUS_SUCCESS;
            }
TargetModeSetDone:
            ;
        }

        /* Determine the path's transform SUPPORT for the non-pivot dimensions.
         * During the first five-pivot pre-commit round, reproduce the measured
         * 0.1.201 converging contract: Identity-only scaling and rotation, with
         * a support update on every pivot.  After that round, retain DMM's
         * Identity-only scaling and safe Identity|Offset0 rotation fixed point.
         *
         * In 0.1.208 the no-pivot path repeatedly arrived with scaling support
         * 0x1 while the other pivots arrived with 0x3.  Advertising Centered on
         * the no-pivot pass therefore changed 0x1 -> 0x3 once per five-pivot
         * round, and BML restarted functionalization indefinitely.  Preserve
         * DMM's Identity-only fixed point instead.  The Identity|Offset0
         * rotation mask is the realizable WDDM 2.0 pair for the unrotated panel:
         * each content-rotation bit must have its matching offset-rotation bit.
         *
         * Update only the non-pivot dimension, only when modified.  Do NOT
         * write color basis / copy protection: the reference never does and
         * CommitVidPn accepts an UNINITIALIZED path color basis (0.1.175 proved
         * that write non-persisting and unnecessary). */
        {
            D3DKMDT_VIDPN_PRESENT_PATH ModifiedPath = *Path;
            BOOLEAN ScalingSupportChanged = FALSE;
            BOOLEAN RotationSupportChanged = FALSE;
            BOOLEAN ScaledEnabled = AppleDisplayScaledModesEnabled(Device);

            if (ModifiedPath.ContentTransformation.Scaling ==
                    D3DKMDT_VPPS_UNPINNED &&
                !(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_SCALING &&
                  pEnumCofuncModality->EnumPivot.VidPnSourceId ==
                      Path->VidPnSourceId &&
                  pEnumCofuncModality->EnumPivot.VidPnTargetId ==
                      Path->VidPnTargetId)) {
                RtlZeroMemory(
                    &ModifiedPath.ContentTransformation.ScalingSupport,
                    sizeof(ModifiedPath.ContentTransformation.ScalingSupport));
                if (!ScaledEnabled) {
                    ModifiedPath.ContentTransformation.ScalingSupport.Identity = 1;
                } else if (SourcePinned &&
                           PinnedSourceW == Device->FrameBuffer.width &&
                           PinnedSourceH == Device->FrameBuffer.height) {
                    ModifiedPath.ContentTransformation.ScalingSupport.Identity = 1;
                } else if (SourcePinned) {
                    ModifiedPath.ContentTransformation.ScalingSupport.Centered = 1;
                    ModifiedPath.ContentTransformation.ScalingSupport.Stretched = 1;
                    ModifiedPath.ContentTransformation.ScalingSupport
                        .AspectRatioCenteredMax = 1;
                } else {
                    ModifiedPath.ContentTransformation.ScalingSupport.Identity = 1;
                    ModifiedPath.ContentTransformation.ScalingSupport.Centered = 1;
                    ModifiedPath.ContentTransformation.ScalingSupport.Stretched = 1;
                    ModifiedPath.ContentTransformation.ScalingSupport
                        .AspectRatioCenteredMax = 1;
                }
                Diagnostics->LastScalingSupportAfter =
                    AppleDisplayScalingSupportMask(
                        &ModifiedPath.ContentTransformation.ScalingSupport);
                if (Diagnostics->LastScalingSupportAfter !=
                    Diagnostics->LastScalingSupportBefore) {
                    ScalingSupportChanged = TRUE;
                }
            }
            if (ModifiedPath.ContentTransformation.Rotation ==
                    D3DKMDT_VPPR_UNPINNED &&
                !(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_ROTATION &&
                  pEnumCofuncModality->EnumPivot.VidPnSourceId ==
                      Path->VidPnSourceId &&
                  pEnumCofuncModality->EnumPivot.VidPnTargetId ==
                      Path->VidPnTargetId)) {
                RtlZeroMemory(
                    &ModifiedPath.ContentTransformation.RotationSupport,
                    sizeof(ModifiedPath.ContentTransformation.RotationSupport));
                ModifiedPath.ContentTransformation.RotationSupport.Identity = 1;
                ModifiedPath.ContentTransformation.RotationSupport.Offset0 = 1;
                Diagnostics->LastRotationSupportAfter =
                    AppleDisplayRotationSupportMask(
                        &ModifiedPath.ContentTransformation.RotationSupport);
                if (Diagnostics->LastRotationSupportAfter !=
                    Diagnostics->LastRotationSupportBefore) {
                    RotationSupportChanged = TRUE;
                }
            }
            /* Publish only an actual support change. When PathEverLive is TRUE,
             * never mutate RotationSupport (guarding DMM's live Offset0 rule),
             * while still updating realizable ScalingSupport on unpinned
             * candidate VidPNs so Display Settings and fullscreen apps can
             * select scaled modes. */
            if ((!Device->PathEverLive &&
                 (ScalingSupportChanged || RotationSupportChanged)) ||
                (ScaledEnabled && ScalingSupportChanged &&
                 !RotationSupportChanged &&
                 ModifiedPath.ContentTransformation.RotationSupport.Offset0 != 0)) {
                *FailStep = APPLE_DISPLAY_ENUM_STEP_PATH_UPDATE;
                Diagnostics->PathUpdates++;
                Status = TopologyInterface->pfnUpdatePathSupportInfo(
                    hTopology, &ModifiedPath);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
            }
        }

        *FailStep = APPLE_DISPLAY_ENUM_STEP_PATH_NEXT;
        Status = TopologyInterface->pfnAcquireNextPathInfo(
            hTopology, Path, &NextPath);
        {
            NTSTATUS ReleaseStatus =
                TopologyInterface->pfnReleasePathInfo(hTopology, Path);

            if (!NT_SUCCESS(ReleaseStatus)) {
                if (NextPath != NULL) {
                    (VOID)TopologyInterface->pfnReleasePathInfo(
                        hTopology, NextPath);
                }
                return ReleaseStatus;
            }
        }
        Path = NextPath;
        if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
            Status = STATUS_SUCCESS;
            break;
        }
    }
    if (Status == STATUS_GRAPHICS_DATASET_IS_EMPTY ||
        Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
        Status = STATUS_SUCCESS;
    }
    return Status;

ReleasePath:
    (VOID)TopologyInterface->pfnReleasePathInfo(hTopology, Path);
    return Status;
}

static NTSTATUS AppleDisplayCommitVidPnInner(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_COMMITVIDPN *const pCommitVidPn)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    const DXGK_VIDPN_INTERFACE *VidPnInterface;
    D3DKMDT_HVIDPNTOPOLOGY hTopology;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface;
    D3DKMDT_HVIDPNSOURCEMODESET hSourceModeSet = 0;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetInterface = NULL;
    const D3DKMDT_VIDPN_SOURCE_MODE *PinnedSourceMode = NULL;
    D3DKMDT_HVIDPNTARGETMODESET hTargetModeSet = 0;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetInterface = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *PinnedTargetMode = NULL;
    const D3DKMDT_VIDPN_PRESENT_PATH *Path = NULL;
    SIZE_T NumPaths;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation = D3DKMDT_VPPR_IDENTITY;
    NTSTATUS Status;
    NTSTATUS ReleaseStatus;

    if (Device == NULL || pCommitVidPn == NULL ||
        (pCommitVidPn->AffectedVidPnSourceId !=
             APPLE_DISPLAY_VIDPN_SOURCE_ID &&
         pCommitVidPn->AffectedVidPnSourceId != D3DDDI_ID_ALL)) {
        return STATUS_INVALID_PARAMETER;
    }
    Status = Device->DxgkInterface.DxgkCbQueryVidPnInterface(
        pCommitVidPn->hFunctionalVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1,
        &VidPnInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = VidPnInterface->pfnGetTopology(pCommitVidPn->hFunctionalVidPn,
                                            &hTopology, &TopologyInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = TopologyInterface->pfnGetNumPaths(hTopology, &NumPaths);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NumPaths == 0) {
        /* Display released: stop any v2 scanout before publishing the
         * uncommitted state. */
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        if (!Device->Started || Device->FrameBuffer.base == NULL) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            Status = AppleDisplaySetSourceVisibilityLocked(Device, FALSE);
        }
        if (NT_SUCCESS(Status)) {
            Device->Committed = FALSE;
            Device->FullscreenPresentPending = FALSE;
            InterlockedExchange(&Device->CurrentRotation,
                                (LONG)D3DKMDT_VPPR_IDENTITY);
            (VOID)InterlockedExchange(&g_AppleDisplayActiveSourceWidth, 0);
            (VOID)InterlockedExchange(&g_AppleDisplayActiveSourceHeight, 0);
            (VOID)InterlockedExchange(&g_AppleDisplayActiveScaling,
                                      (LONG)ASI_DISP_SCALING_IDENTITY);
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
#if APPLE_DISPLAY_DIRECT_SESSION
        if (NT_SUCCESS(Status) && AppleDisplayDirectOwnerActive()) {
            AppleDisplayDirectOwnerSetActiveSourceMode(
                0u, 0u, (uint8_t)ASI_DISP_SCALING_IDENTITY);
        }
#endif
        return Status;
    }
    if (NumPaths != 1) {
        return STATUS_GRAPHICS_INVALID_VIDPN_TOPOLOGY;
    }

    Status = VidPnInterface->pfnAcquireSourceModeSet(
        pCommitVidPn->hFunctionalVidPn,
        APPLE_DISPLAY_VIDPN_SOURCE_ID, &hSourceModeSet,
        &SourceModeSetInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = SourceModeSetInterface->pfnAcquirePinnedModeInfo(
        hSourceModeSet, &PinnedSourceMode);
    if (!NT_SUCCESS(Status)) {
        goto ReleaseSourceModeSet;
    }
    UINT CommittedSrcW = Device->FrameBuffer.width;
    UINT CommittedSrcH = Device->FrameBuffer.height;
    enum asi_disp_scaling CommittedScaling = ASI_DISP_SCALING_IDENTITY;

    if (PinnedSourceMode == NULL ||
        !AppleDisplaySourceModeMatches(Device, PinnedSourceMode)) {
        Status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
        goto ReleasePinnedSourceMode;
    }
    CommittedSrcW = (UINT)PinnedSourceMode->Format.Graphics.PrimSurfSize.cx;
    CommittedSrcH = (UINT)PinnedSourceMode->Format.Graphics.PrimSurfSize.cy;

    Status = VidPnInterface->pfnAcquireTargetModeSet(
        pCommitVidPn->hFunctionalVidPn,
        APPLE_DISPLAY_VIDPN_TARGET_ID, &hTargetModeSet,
        &TargetModeSetInterface);
    if (!NT_SUCCESS(Status)) {
        goto ReleasePinnedSourceMode;
    }
    Status = TargetModeSetInterface->pfnAcquirePinnedModeInfo(
        hTargetModeSet, &PinnedTargetMode);
    if (!NT_SUCCESS(Status)) {
        goto ReleaseTargetModeSet;
    }
    if (PinnedTargetMode == NULL ||
        !AppleDisplayTargetModeMatches(Device, PinnedTargetMode)) {
        Status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE;
        goto ReleasePinnedTargetMode;
    }

    Status = TopologyInterface->pfnAcquirePathInfo(
        hTopology, APPLE_DISPLAY_VIDPN_SOURCE_ID,
        APPLE_DISPLAY_VIDPN_TARGET_ID, &Path);
    if (!NT_SUCCESS(Status)) {
        goto ReleasePinnedTargetMode;
    }
    Status = AppleDisplayValidatePathForSource(
        Device, Path, FALSE, TRUE, CommittedSrcW, CommittedSrcH);
    if (!NT_SUCCESS(Status)) {
        goto ReleasePath;
    }
    if (!AppleDisplaySourceModeMatchesForScaling(
            Device, PinnedSourceMode, Path->ContentTransformation.Scaling)) {
        Status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
        goto ReleasePath;
    }
    CommittedScaling = AppleDisplayNormalizeScaling(
        Path->ContentTransformation.Scaling,
        (BOOLEAN)(CommittedSrcW == Device->FrameBuffer.width &&
                  CommittedSrcH == Device->FrameBuffer.height));
    Rotation = Path->ContentTransformation.Rotation;
    if (Rotation == D3DKMDT_VPPR_NOTSPECIFIED ||
        Rotation == D3DKMDT_VPPR_UNINITIALIZED) {
        Rotation = D3DKMDT_VPPR_IDENTITY;
    }

    /*
     * There is exactly one mode we can ever display.  No hardware is
     * programmed here: the DCP scanout is immutable in rung (a).  Commit
     * is accepted iff both pinned modes and the path match the inherited
     * geometry/timing; dxgkrnl normally offers only modes we enumerated, so
     * these are consistency assertions rather than hardware decisions.
     */
    Status = STATUS_SUCCESS;

ReleasePath:
    ReleaseStatus = TopologyInterface->pfnReleasePathInfo(hTopology, Path);
    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
        Status = ReleaseStatus;
    }
ReleasePinnedTargetMode:
    if (PinnedTargetMode != NULL) {
        ReleaseStatus = TargetModeSetInterface->pfnReleaseModeInfo(
            hTargetModeSet, PinnedTargetMode);
        if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
            Status = ReleaseStatus;
        }
    }
ReleaseTargetModeSet:
    ReleaseStatus = VidPnInterface->pfnReleaseTargetModeSet(
        pCommitVidPn->hFunctionalVidPn, hTargetModeSet);
    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
        Status = ReleaseStatus;
    }
ReleasePinnedSourceMode:
    if (PinnedSourceMode != NULL) {
        ReleaseStatus = SourceModeSetInterface->pfnReleaseModeInfo(
            hSourceModeSet, PinnedSourceMode);
        if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
            Status = ReleaseStatus;
        }
    }
ReleaseSourceModeSet:
    ReleaseStatus = VidPnInterface->pfnReleaseSourceModeSet(
        pCommitVidPn->hFunctionalVidPn, hSourceModeSet);
    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
        Status = ReleaseStatus;
    }
    if (NT_SUCCESS(Status)) {
        BOOLEAN DidWakePanel = FALSE;
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        /* The pinned modes and path validated above: dxgkrnl will now treat
         * source0/target0 as a LIVE committed path, so the cofunc rotation
         * setter becomes fatal on any subsequent pfnUpdatePathSupportInfo.
         * Arm the gate HERE, before the framebuffer check -- an embedded
         * AppleAgxWddm commit can validate the path with a NULL library
         * framebuffer, and that exact gap left 0.1.181's HasEverCommitted
         * FALSE and let the post-commit re-enum bugcheck. */
        Device->PathEverLive = TRUE;
        /* 0.1.196 FLUSHED: proves whether OUR CommitVidPn ran (and thus set
         * PathEverLive) before the crash -- distinguishes "we committed+rendered
         * then re-enum crashed" from "dxgkrnl boot-committed+rendered, our commit
         * never ran". */
        AppleDisplayWriteDiagValue(Device, L"AgxDbgOurCommit", 1u, TRUE);
        if (!Device->Started || Device->FrameBuffer.base == NULL) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            Device->CommittedSourceId = APPLE_DISPLAY_VIDPN_SOURCE_ID;
            InterlockedExchange(&Device->CurrentRotation, (LONG)Rotation);
            (VOID)InterlockedExchange(&g_AppleDisplayActiveSourceWidth,
                                      (LONG)CommittedSrcW);
            (VOID)InterlockedExchange(&g_AppleDisplayActiveSourceHeight,
                                      (LONG)CommittedSrcH);
            (VOID)InterlockedExchange(&g_AppleDisplayActiveScaling,
                                      (LONG)CommittedScaling);
            Device->Committed = TRUE;
            Device->HasEverCommitted = TRUE;
            /* The first frame (and every new orientation below) must rebuild
             * the complete physical image; move/dirty deltas describe the
             * old orientation and are not sufficient by themselves. */
            Device->FullscreenPresentPending = TRUE;
#if APPLE_DISPLAY_DIRECT_SESSION
            if (Device->BlankedForTopologyRelease &&
                AppleDisplayDirectOwnerActive()) {
                Device->BlankedForTopologyRelease = FALSE;
                (VOID)AppleDisplayDirectOwnerSetPanelPower(TRUE);
                DidWakePanel = TRUE;
            }
#endif
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
#if APPLE_DISPLAY_DIRECT_SESSION
        if (NT_SUCCESS(Status) && AppleDisplayDirectOwnerActive()) {
            AppleDisplayDirectOwnerSetActiveSourceMode(
                CommittedSrcW, CommittedSrcH, (uint8_t)CommittedScaling);
        }
        if (DidWakePanel && AppleDisplayDirectOwnerActive()) {
            AppleDisplayDirectOwnerDeliverPending();
        }
#endif
    }
    return Status;
}

static NTSTATUS AppleDisplayUpdateActiveVidPnPresentPathInner(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *const pUpdateActiveVidPnPresentPath)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    const D3DKMDT_VIDPN_PRESENT_PATH *Path;

    if (Device == NULL ||
        pUpdateActiveVidPnPresentPath == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Path = &pUpdateActiveVidPnPresentPath->VidPnPresentPathInfo;
    UINT ActiveSrcW = (UINT)InterlockedCompareExchange(
        &g_AppleDisplayActiveSourceWidth, 0, 0);
    UINT ActiveSrcH = (UINT)InterlockedCompareExchange(
        &g_AppleDisplayActiveSourceHeight, 0, 0);
    if (ActiveSrcW == 0u || ActiveSrcH == 0u) {
        ActiveSrcW = Device->FrameBuffer.width;
        ActiveSrcH = Device->FrameBuffer.height;
    }
    {
        NTSTATUS Status = AppleDisplayValidatePathForSource(
            Device, Path, FALSE, TRUE, ActiveSrcW, ActiveSrcH);

        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }
    /* dxgkrnl only updates an ACTIVE path -- another unambiguous liveness
     * signal for the cofunc gate. */
    Device->PathEverLive = TRUE;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    enum asi_disp_scaling UpdatedScaling = AppleDisplayNormalizeScaling(
        Path->ContentTransformation.Scaling,
        (BOOLEAN)(ActiveSrcW == Device->FrameBuffer.width &&
                  ActiveSrcH == Device->FrameBuffer.height));
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || !Device->Committed) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    if (Path->ContentTransformation.Rotation == D3DKMDT_VPPR_NOTSPECIFIED ||
        Path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNINITIALIZED) {
        InterlockedExchange(&Device->CurrentRotation,
                            (LONG)D3DKMDT_VPPR_IDENTITY);
    } else {
        InterlockedExchange(&Device->CurrentRotation,
                            (LONG)Path->ContentTransformation.Rotation);
    }
    (VOID)InterlockedExchange(&g_AppleDisplayActiveScaling,
                              (LONG)UpdatedScaling);
    Device->FullscreenPresentPending = TRUE;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerActive()) {
        AppleDisplayDirectOwnerSetActiveSourceMode(
            ActiveSrcW, ActiveSrcH, (uint8_t)UpdatedScaling);
    }
#endif
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayRecommendMonitorModesInner(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_RECOMMENDMONITORMODES *const pRecommendMonitorModes)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    const DXGK_MONITORSOURCEMODESET_INTERFACE *Interface;
    D3DKMDT_MONITOR_SOURCE_MODE *Mode;
    NTSTATUS Status;

    if (Device == NULL || pRecommendMonitorModes == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pRecommendMonitorModes->VideoPresentTargetId !=
            APPLE_DISPLAY_VIDPN_TARGET_ID ||
        pRecommendMonitorModes->pMonitorSourceModeSetInterface == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Interface = pRecommendMonitorModes->pMonitorSourceModeSetInterface;

#if APPLE_DISPLAY_DIRECT_SESSION
    /* J813 (item 49): the EDID's DTD is explicit and can never equal the
     * display-only target, so recommend the KMDOD sample's monitor mode
     * (AddSingleMonitorMode: driver origin, preferred, sRGB, 8 bits per
     * channel), byte-identical to the target, as BasicDisplay does. */
    if (AppleDisplayDirectDmmDisplayOnly()) {
        Status = Interface->pfnCreateNewModeInfo(
            pRecommendMonitorModes->hMonitorSourceModeSet, &Mode);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        AppleDisplayFillDmmSignalInfo(Device, &Mode->VideoSignalInfo);
        Mode->Origin = D3DKMDT_MCO_DRIVER;
        Mode->Preference = D3DKMDT_MP_PREFERRED;
        Mode->ColorBasis = D3DKMDT_CB_SRGB;
        Mode->ColorCoeffDynamicRanges.FirstChannel = 8;
        Mode->ColorCoeffDynamicRanges.SecondChannel = 8;
        Mode->ColorCoeffDynamicRanges.ThirdChannel = 8;
        Mode->ColorCoeffDynamicRanges.FourthChannel = 8;
        Status = Interface->pfnAddMode(
            pRecommendMonitorModes->hMonitorSourceModeSet, Mode);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorAddSkipped", 0u,
                                   FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorAddStatus",
                                   (ULONG)Status, FALSE);
        if (!NT_SUCCESS(Status)) {
            (VOID)Interface->pfnReleaseModeInfo(
                pRecommendMonitorModes->hMonitorSourceModeSet, Mode);
            if (Status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
                Status = STATUS_SUCCESS;
            }
        }
        AppleDisplayDiagCensusMonitorModes(
            Device, Interface, pRecommendMonitorModes->hMonitorSourceModeSet);
        return Status;
    }
#endif

    /* At the production 60-Hz rate monitor.sys already owns the exact EDID
     * mode.  Adding a second byte-identical DRIVER/PREFERRED entry does not
     * deduplicate on this OS: .268/.269 telemetry measured two monitor modes
     * and two exact matches, followed by endless source/target mode-set
     * reconstruction even after path-support updates were eliminated.  Leave
     * the canonical EDID candidate as the single 60-Hz mode.  The opt-in
     * 120-Hz timing is not present in the EDID and still requires the driver
     * mode below. */
    if (!Device->ActiveFixed120Enabled) {
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorAddSkipped", 1u,
                                   FALSE);
        AppleDisplayDiagCensusMonitorModes(
            Device, Interface,
            pRecommendMonitorModes->hMonitorSourceModeSet);
        return STATUS_SUCCESS;
    }
    AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorAddSkipped", 0u, FALSE);
    Status = Interface->pfnCreateNewModeInfo(
        pRecommendMonitorModes->hMonitorSourceModeSet, &Mode);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    AppleDisplayFillSignalInfo(Device, &Mode->VideoSignalInfo);
    Mode->Origin = D3DKMDT_MCO_DRIVER;
    /* This is the fixed DCP/WDDM raster. At 60 Hz monitor.sys may already own
     * the byte-identical EDID mode; at 120 Hz this driver-origin entry is the
     * authoritative preferred mode. */
    Mode->Preference = D3DKMDT_MP_PREFERRED;
    Mode->ColorBasis = D3DKMDT_CB_SRGB;
    {
        UINT bpc = g_AppleDisplayHdrEdidValid ? 10u : 8u;
        Mode->ColorCoeffDynamicRanges.FirstChannel = bpc;
        Mode->ColorCoeffDynamicRanges.SecondChannel = bpc;
        Mode->ColorCoeffDynamicRanges.ThirdChannel = bpc;
        Mode->ColorCoeffDynamicRanges.FourthChannel = 0;
    }

    Status = Interface->pfnAddMode(pRecommendMonitorModes->hMonitorSourceModeSet,
                                   Mode);
    /* Raw pfnAddMode status.  The ALREADY_IN_MODESET normalization below
     * has hidden on every boot so far whether monitor.sys absorbed this
     * mode into an EDID-derived one. */
    AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorAddStatus",
                               (ULONG)Status, FALSE);
    if (!NT_SUCCESS(Status)) {
        (VOID)Interface->pfnReleaseModeInfo(
            pRecommendMonitorModes->hMonitorSourceModeSet, Mode);
        if (Status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
            Status = STATUS_SUCCESS; /* the EDID already described it */
        }
    }
    AppleDisplayDiagCensusMonitorModes(
        Device, Interface, pRecommendMonitorModes->hMonitorSourceModeSet);
    return Status;
}

/* ---- runtime-telemetry DDI wrappers ----
 *
 * Thin wrappers so every DMM/monitor-probe call and its result is durably
 * countable.  The 2026-08-06 dark panel (start COMPLETE, DWM and LogonUI
 * compositing, framebuffer all-zero) is undiagnosable without exactly this:
 * whether dxgkrnl ever probed the child, built a VidPN, committed it, and
 * turned visibility on -- each is a separate link and each gets its own
 * counter, so one registry read names the first broken one. */

static NTSTATUS AppleDisplayQueryChildRelations(
    _In_ const PVOID MiniportDeviceContext,
    _Inout_updates_bytes_(ChildRelationsSize) PDXGK_CHILD_DESCRIPTOR ChildRelations,
    _In_ ULONG ChildRelationsSize)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    NTSTATUS Status = AppleDisplayQueryChildRelationsInner(
        MiniportDeviceContext, ChildRelations, ChildRelationsSize);

    if (Device != NULL) {
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.query_child_relations_calls,
            NULL, Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayQueryChildStatus(_In_ const PVOID MiniportDeviceContext,
                                             _Inout_ PDXGK_CHILD_STATUS ChildStatus,
                                             _In_ BOOLEAN NonDestructiveOnly)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    NTSTATUS Status = AppleDisplayQueryChildStatusInner(
        MiniportDeviceContext, ChildStatus, NonDestructiveOnly);

    if (Device != NULL) {
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.query_child_status_calls,
            NULL, Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayQueryDeviceDescriptor(
    _In_ const PVOID MiniportDeviceContext, _In_ ULONG ChildUid,
    _Inout_ PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    NTSTATUS Status = AppleDisplayQueryDeviceDescriptorInner(
        MiniportDeviceContext, ChildUid, DeviceDescriptor);

    if (Device != NULL) {
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.query_device_descriptor_calls,
            &Device->RuntimeTelemetry.last_query_device_descriptor_status,
            Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayIsSupportedVidPn(
    _In_ const HANDLE hAdapter, _Inout_ DXGKARG_ISSUPPORTEDVIDPN *pIsSupportedVidPn)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    NTSTATUS Status =
        AppleDisplayIsSupportedVidPnInner(hAdapter, pIsSupportedVidPn);

    if (Device != NULL) {
        if (NT_SUCCESS(Status) && pIsSupportedVidPn != NULL &&
            !pIsSupportedVidPn->IsVidPnSupported &&
            KeGetCurrentIrql() == PASSIVE_LEVEL) {
            ExAcquireFastMutex(&Device->DcpRuntimeLock);
            Device->RuntimeTelemetry.is_supported_vidpn_no++;
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
        }
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.is_supported_vidpn_calls,
            &Device->RuntimeTelemetry.last_is_supported_vidpn_status, Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayEnumVidPnCofuncModality(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_ENUMVIDPNCOFUNCMODALITY *const pEnumCofuncModality)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    uint32_t FailStep = APPLE_DISPLAY_ENUM_STEP_NONE;
    APPLE_DISPLAY_ENUM_DIAGNOSTICS Diagnostics;
    NTSTATUS Status;

    RtlZeroMemory(&Diagnostics, sizeof(Diagnostics));
    Diagnostics.PivotSourceId = UINT32_MAX;
    Diagnostics.PivotTargetId = UINT32_MAX;
    Status = AppleDisplayEnumVidPnCofuncModalityInner(
        hAdapter, pEnumCofuncModality, &FailStep, &Diagnostics);

    if (Device != NULL) {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            ExAcquireFastMutex(&Device->DcpRuntimeLock);
            if (!NT_SUCCESS(Status)) {
                Device->RuntimeTelemetry.enum_cofunc_fail_step = FailStep;
                Device->RuntimeTelemetry.enum_cofunc_fail_substatus =
                    (int32_t)Status;
            }
            switch (Diagnostics.PivotType) {
            case D3DKMDT_EPT_UNINITIALIZED:
                Device->RuntimeTelemetry.enum_pivot_uninitialized_calls++;
                break;
            case D3DKMDT_EPT_VIDPNSOURCE:
                Device->RuntimeTelemetry.enum_pivot_source_calls++;
                break;
            case D3DKMDT_EPT_VIDPNTARGET:
                Device->RuntimeTelemetry.enum_pivot_target_calls++;
                break;
            case D3DKMDT_EPT_SCALING:
                Device->RuntimeTelemetry.enum_pivot_scaling_calls++;
                break;
            case D3DKMDT_EPT_ROTATION:
                Device->RuntimeTelemetry.enum_pivot_rotation_calls++;
                break;
            case D3DKMDT_EPT_NOPIVOT:
                Device->RuntimeTelemetry.enum_pivot_no_pivot_calls++;
                break;
            default:
                break;
            }
            Device->RuntimeTelemetry.enum_last_pivot_type =
                Diagnostics.PivotType;
            Device->RuntimeTelemetry.enum_last_pivot_source_id =
                Diagnostics.PivotSourceId;
            Device->RuntimeTelemetry.enum_last_pivot_target_id =
                Diagnostics.PivotTargetId;
            Device->RuntimeTelemetry.enum_paths_seen += Diagnostics.PathsSeen;
            Device->RuntimeTelemetry.enum_last_path_source_id =
                Diagnostics.LastPathSourceId;
            Device->RuntimeTelemetry.enum_last_path_target_id =
                Diagnostics.LastPathTargetId;
            Device->RuntimeTelemetry.enum_source_pinned_seen +=
                Diagnostics.SourcePinnedSeen;
            Device->RuntimeTelemetry.enum_source_unpinned_seen +=
                Diagnostics.SourceUnpinnedSeen;
            Device->RuntimeTelemetry.enum_source_rebuilds +=
                Diagnostics.SourceRebuilds;
            Device->RuntimeTelemetry.enum_target_pinned_seen +=
                Diagnostics.TargetPinnedSeen;
            Device->RuntimeTelemetry.enum_target_unpinned_seen +=
                Diagnostics.TargetUnpinnedSeen;
            Device->RuntimeTelemetry.enum_target_rebuilds +=
                Diagnostics.TargetRebuilds;
            Device->RuntimeTelemetry.enum_path_updates +=
                Diagnostics.PathUpdates;
            Device->RuntimeTelemetry.enum_last_scaling =
                Diagnostics.LastScaling;
            Device->RuntimeTelemetry.enum_last_scaling_support_before =
                Diagnostics.LastScalingSupportBefore;
            Device->RuntimeTelemetry.enum_last_scaling_support_after =
                Diagnostics.LastScalingSupportAfter;
            Device->RuntimeTelemetry.enum_last_rotation =
                Diagnostics.LastRotation;
            Device->RuntimeTelemetry.enum_last_rotation_support_before =
                Diagnostics.LastRotationSupportBefore;
            Device->RuntimeTelemetry.enum_last_rotation_support_after =
                Diagnostics.LastRotationSupportAfter;
            Device->RuntimeTelemetry.enum_last_target_color_basis =
                Diagnostics.LastTargetColorBasis;
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
        }
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.enum_cofunc_calls,
            &Device->RuntimeTelemetry.last_enum_cofunc_status, Status);
        /* Do not synchronously flush the registry from this callback.  A DMM
         * retry loop can call it thousands of times; forcing a hive flush on
         * every pivot materially stalls display bring-up and was never a valid
         * commit/liveness oracle.  RuntimeRecordDmm's unflushed snapshot is
         * sufficient for live diagnostics, while commit/visibility snapshots
         * retain their own durable publication. */
    }
    return Status;
}

static NTSTATUS AppleDisplayUpdateActiveVidPnPresentPath(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *const pUpdateActiveVidPnPresentPath)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    NTSTATUS Status = AppleDisplayUpdateActiveVidPnPresentPathInner(
        hAdapter, pUpdateActiveVidPnPresentPath);

    if (Device != NULL) {
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.update_active_path_calls,
            &Device->RuntimeTelemetry.last_update_active_path_status, Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayRecommendMonitorModes(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_RECOMMENDMONITORMODES *const pRecommendMonitorModes)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    NTSTATUS Status = AppleDisplayRecommendMonitorModesInner(
        hAdapter, pRecommendMonitorModes);

    if (Device != NULL) {
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.recommend_monitor_modes_calls,
            &Device->RuntimeTelemetry.last_recommend_monitor_modes_status,
            Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayCommitVidPn(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_COMMITVIDPN *const pCommitVidPn)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    NTSTATUS Status = AppleDisplayCommitVidPnInner(hAdapter, pCommitVidPn);

    if (Device != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        struct apple_display_runtime_telemetry_v1 Snapshot;

        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Device->RuntimeTelemetry.commit_calls++;
        if (!NT_SUCCESS(Status)) {
            Device->RuntimeTelemetry.commit_failures++;
        }
        Device->RuntimeTelemetry.last_commit_status = (int32_t)Status;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_COMMIT;
        AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        /* Commits are the gate presents die on; each one is worth a flush. */
        AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, TRUE);
    }
    return Status;
}

static NTSTATUS AppleDisplaySetVidPnSourceVisibility(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_SETVIDPNSOURCEVISIBILITY *pSetVidPnSourceVisibility)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);

    if (Device == NULL || pSetVidPnSourceVisibility == NULL ||
        (pSetVidPnSourceVisibility->VidPnSourceId !=
             APPLE_DISPLAY_VIDPN_SOURCE_ID &&
         pSetVidPnSourceVisibility->VidPnSourceId != D3DDDI_ID_ALL)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* Publish the deferred child-connect outcome from here.
     *
     * The announcement runs in a timer DPC at DISPATCH_LEVEL, which cannot
     * touch the registry, so its result was invisible.  This DDI is called at
     * PASSIVE_LEVEL and repeatedly AFTER the DPC would have fired, which makes
     * it the cheapest place to surface whether dxgkrnl was ever told the panel
     * is connected.  It matters: dxgkrnl has only ever asked to HIDE this
     * source (visibility on=0 / off=6), which is what it does when no target is
     * connected -- and a source that is never shown never scans out. */
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagChildConnectState",
        (ULONG)InterlockedCompareExchange(
            &Device->ChildConnectState, 0, 0), FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagChildConnectStatus",
        (ULONG)InterlockedCompareExchange(
            &Device->ChildConnectLastStatus, 0, 0), FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagChildConnected",
        (ULONG)InterlockedCompareExchange(
            &Device->ChildConnected, 0, 0), FALSE);
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    {
        struct apple_display_runtime_telemetry_v1 Snapshot;
        NTSTATUS Status;

        /* Visible=TRUE is an unambiguous "path is live" signal; arm the gate
         * before the framebuffer check for the same reason as CommitVidPn. */
        if (pSetVidPnSourceVisibility->Visible) {
            Device->PathEverLive = TRUE;
        }
        if (!Device->Started || Device->FrameBuffer.base == NULL) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            Status = AppleDisplaySetSourceVisibilityLocked(
                Device, pSetVidPnSourceVisibility->Visible);
        }
        Device->RuntimeTelemetry.visibility_calls++;
        if (pSetVidPnSourceVisibility->Visible) {
            Device->RuntimeTelemetry.visibility_on_calls++;
        } else {
            Device->RuntimeTelemetry.visibility_off_calls++;
        }
        Device->RuntimeTelemetry.last_visibility_value =
            pSetVidPnSourceVisibility->Visible ? 1u : 0u;
        Device->RuntimeTelemetry.last_visibility_status = (int32_t)Status;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_VISIBILITY;
        AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        /* Visibility transitions are the single most decisive runtime event
         * for a dark panel; publish each one durably. */
        AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, TRUE);
        return Status;
    }
}

static NTSTATUS AppleDisplayQueryVidPnHWCapability(
    _In_ const HANDLE hAdapter, _Inout_ DXGKARG_QUERYVIDPNHWCAPABILITY *pVidPnHWCaps)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    struct apple_display_runtime_telemetry_v1 Snapshot;
    NTSTATUS Status = STATUS_SUCCESS;

    if (Device == NULL || pVidPnHWCaps == NULL ||
        pVidPnHWCaps->SourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID ||
        pVidPnHWCaps->TargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        Status = STATUS_INVALID_PARAMETER;
    } else {
        RtlZeroMemory(&pVidPnHWCaps->VidPnHWCaps,
                      sizeof(pVidPnHWCaps->VidPnHWCaps));
        /* DriverRotation = 0 (0.1.188): consistent with SupportSmoothRotation=
         * FALSE -- this fixed panel does no driver-managed rotation.  This DDI is
         * not the seed source (dxgkrnl never queried it during the cofunc loop,
         * measured query_hwcap=0; the DRIVERCAPS SupportSmoothRotation bit is what
         * seeds Offset0), but advertising 0 here removes the last rotation signal
         * so no code path can reintroduce it. */
        pVidPnHWCaps->VidPnHWCaps.DriverRotation = 0;
        pVidPnHWCaps->VidPnHWCaps.DriverScaling =
            AppleDisplayScaledModesEnabled(Device) ? 1 : 0;
        /* KMDOD presents BGRA scanout while the monitor mode is sRGB and the
         * VidPN source/target path is scRGB.  Both Microsoft's display-only
         * samples and the proven UTM/Neptune implementation advertise this
         * conversion capability.  Without it DMM cannot functionalize that
         * otherwise valid color-basis transition and SetDisplayConfig stops
         * before CommitVidPn. */
        pVidPnHWCaps->VidPnHWCaps.DriverColorConvert = 1;
    }

    if (Device != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Device->RuntimeTelemetry.query_vidpn_hwcap_calls++;
        Device->RuntimeTelemetry.last_query_vidpn_hwcap_status =
            (int32_t)Status;
        if (pVidPnHWCaps != NULL) {
            Device->RuntimeTelemetry.last_query_vidpn_hwcap_source_id =
                (uint32_t)pVidPnHWCaps->SourceId;
            Device->RuntimeTelemetry.last_query_vidpn_hwcap_target_id =
                (uint32_t)pVidPnHWCaps->TargetId;
            if (NT_SUCCESS(Status)) {
                Device->RuntimeTelemetry.last_query_vidpn_hwcap_rotation =
                    pVidPnHWCaps->VidPnHWCaps.DriverRotation;
                Device->RuntimeTelemetry
                    .last_query_vidpn_hwcap_color_convert =
                    pVidPnHWCaps->VidPnHWCaps.DriverColorConvert;
            }
        }
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_DMM;
        AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, FALSE);
    }
    return Status;
}

/* ---- present ---- */

static NTSTATUS AppleDisplayPresentDisplayOnly(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_PRESENT_DISPLAYONLY *pPresentDisplayOnly)
{
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectScanoutExclusive())
        return STATUS_DEVICE_BUSY;
#endif

    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    struct asi_disp_surface Source;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation;
    enum asi_disp_rotation CoreRotation;
    BOOLEAN FullscreenPresent;
    NTSTATUS Status = STATUS_SUCCESS;
    uint64_t RequestedBytes = 0;
    int32_t LastRectLeft = 0;
    int32_t LastRectTop = 0;
    int32_t LastRectRight = 0;
    int32_t LastRectBottom = 0;

    if (Device == NULL || pPresentDisplayOnly == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.present_calls++;
    if (!Device->Started || !Device->Committed || !Device->SourceVisible ||
        Device->FrameBuffer.base == NULL ||
        pPresentDisplayOnly->VidPnSourceId != Device->CommittedSourceId) {
        struct apple_display_runtime_telemetry_v1 Snapshot;
        uint32_t *Reason;
        BOOLEAN FirstOfReason;
        BOOLEAN Due;

        /* This gate returns STATUS_SUCCESS by WDDM contract, so these
         * counters are the ONLY place a swallowed present is visible.
         * Attribute the first failing condition, in gate order. */
        if (!Device->Started) {
            Reason = &Device->RuntimeTelemetry.present_dropped_not_started;
        } else if (!Device->Committed) {
            Reason = &Device->RuntimeTelemetry.present_dropped_not_committed;
        } else if (!Device->SourceVisible) {
            Reason = &Device->RuntimeTelemetry.present_dropped_not_visible;
        } else if (Device->FrameBuffer.base == NULL) {
            Reason = &Device->RuntimeTelemetry.present_dropped_no_framebuffer;
        } else {
            Reason = &Device->RuntimeTelemetry.present_dropped_wrong_source;
        }
        (*Reason)++;
        Device->RuntimeTelemetry.present_dropped_total++;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_PRESENT_DROP;
        /* First drop of each reason publishes flushed; after that every
         * 128th, unflushed, so a 60-120 Hz drop storm costs about one
         * registry write every one to two seconds. */
        FirstOfReason = (*Reason == 1u);
        Due = FirstOfReason ||
              ((Device->RuntimeTelemetry.present_dropped_total & 127u) == 1u);
        if (Due) {
            AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        if (Due) {
            AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot,
                                                FirstOfReason);
        }
        return STATUS_SUCCESS; /* nothing displayable; do not fail presents */
    }
    if (pPresentDisplayOnly->BytesPerPixel != 4) {
        struct apple_display_runtime_telemetry_v1 Snapshot;
        BOOLEAN Due;

        Device->RuntimeTelemetry.present_rejected_bpp++;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_PRESENT_REJECT;
        Due = (Device->RuntimeTelemetry.present_rejected_bpp == 1u);
        if (Due) {
            AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        if (Due) {
            AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, TRUE);
        }
        return STATUS_INVALID_PARAMETER;
    }

    Rotation = pPresentDisplayOnly->Flags.Rotate
                   ? (D3DKMDT_VIDPN_PRESENT_PATH_ROTATION)
                         InterlockedCompareExchange(&Device->CurrentRotation, 0, 0)
                   : D3DKMDT_VPPR_IDENTITY;
    CoreRotation = AppleDisplayCoreRotation(Rotation);
    FullscreenPresent = Device->FullscreenPresentPending;
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectBackVa != NULL &&
        CoreRotation == ASI_DISP_ROTATE_IDENTITY) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return AppleDisplayDirectPresentFlip(Device, pPresentDisplayOnly,
                                           FullscreenPresent);
    }
#endif
    Source.base = (uint8_t *)pPresentDisplayOnly->pSource;
    if (CoreRotation == ASI_DISP_ROTATE_90 ||
        CoreRotation == ASI_DISP_ROTATE_270) {
        Source.width = Device->FrameBuffer.height;
        Source.height = Device->FrameBuffer.width;
    } else {
        Source.width = Device->FrameBuffer.width;
        Source.height = Device->FrameBuffer.height;
    }
    Source.stride = pPresentDisplayOnly->Pitch;

    /*
     * pSource is user-mode memory of the owning process; presents arrive at
     * PASSIVE_LEVEL in that context.  Guard the copy: a fault must fail the
     * present, not the machine.  (Same pattern the BasicDisplay-class
     * sample uses.)
     */
    __try {
        if (FullscreenPresent) {
            struct asi_disp_prect FullRect;

            FullRect.left = 0;
            FullRect.top = 0;
            FullRect.right = (int32_t)Source.width;
            FullRect.bottom = (int32_t)Source.height;
            RequestedBytes =
                (uint64_t)Source.width * (uint64_t)Source.height * 4u;
            LastRectLeft = FullRect.left;
            LastRectTop = FullRect.top;
            LastRectRight = FullRect.right;
            LastRectBottom = FullRect.bottom;
            if (asi_disp_present_copy_rects_rotated(
                    &Device->FrameBuffer, &Source, &FullRect, 1,
                    CoreRotation) != ASI_DISP_OK) {
                Status = STATUS_INVALID_PARAMETER;
            }
        } else if (pPresentDisplayOnly->NumMoves > 0) {
            /* D3DKMT_MOVE_RECT: SourcePoint + DestRect, same layout our
             * move struct models. */
            UINT i;

            for (i = 0; i < pPresentDisplayOnly->NumMoves && NT_SUCCESS(Status);
                 i++) {
                const D3DKMT_MOVE_RECT *Move = &pPresentDisplayOnly->pMoves[i];
                struct asi_disp_move CoreMove;

                CoreMove.src_x = Move->SourcePoint.x;
                CoreMove.src_y = Move->SourcePoint.y;
                CoreMove.dst.left = Move->DestRect.left;
                CoreMove.dst.top = Move->DestRect.top;
                CoreMove.dst.right = Move->DestRect.right;
                CoreMove.dst.bottom = Move->DestRect.bottom;
                {
                    int64_t W = (int64_t)Move->DestRect.right -
                                (int64_t)Move->DestRect.left;
                    int64_t H = (int64_t)Move->DestRect.bottom -
                                (int64_t)Move->DestRect.top;

                    if (W > 0 && H > 0) {
                        RequestedBytes += (uint64_t)W * (uint64_t)H * 4u;
                    }
                }
                LastRectLeft = Move->DestRect.left;
                LastRectTop = Move->DestRect.top;
                LastRectRight = Move->DestRect.right;
                LastRectBottom = Move->DestRect.bottom;
                if (asi_disp_present_move_rects_rotated(
                        &Device->FrameBuffer, &CoreMove, 1,
                        CoreRotation) != ASI_DISP_OK) {
                    Status = STATUS_INVALID_PARAMETER;
                }
            }
        }
        if (!FullscreenPresent && NT_SUCCESS(Status) &&
            pPresentDisplayOnly->NumDirtyRects > 0) {
            UINT i;

            for (i = 0; i < pPresentDisplayOnly->NumDirtyRects && NT_SUCCESS(Status);
                 i++) {
                const RECT *R = &pPresentDisplayOnly->pDirtyRect[i];
                struct asi_disp_prect CoreRect;

                CoreRect.left = R->left;
                CoreRect.top = R->top;
                CoreRect.right = R->right;
                CoreRect.bottom = R->bottom;
                {
                    int64_t W = (int64_t)R->right - (int64_t)R->left;
                    int64_t H = (int64_t)R->bottom - (int64_t)R->top;

                    if (W > 0 && H > 0) {
                        RequestedBytes += (uint64_t)W * (uint64_t)H * 4u;
                    }
                }
                LastRectLeft = R->left;
                LastRectTop = R->top;
                LastRectRight = R->right;
                LastRectBottom = R->bottom;
                if (asi_disp_present_copy_rects_rotated(
                        &Device->FrameBuffer, &Source, &CoreRect, 1,
                        CoreRotation) != ASI_DISP_OK) {
                    Status = STATUS_INVALID_PARAMETER;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Status = STATUS_ACCESS_VIOLATION;
    }
    if (NT_SUCCESS(Status)) {
        if (FullscreenPresent) {
            Device->FullscreenPresentPending = FALSE;
        }
        KeMemoryBarrier();
    }
    {
        struct apple_display_runtime_telemetry_v1 Snapshot;
        BOOLEAN FlushDue;
        BOOLEAN Due;

        Device->RuntimeTelemetry.present_blits++;
        if (!NT_SUCCESS(Status)) {
            Device->RuntimeTelemetry.present_failures++;
        }
        Device->RuntimeTelemetry.last_present_status = (int32_t)Status;
        Device->RuntimeTelemetry.last_present_fullscreen =
            FullscreenPresent ? 1u : 0u;
        Device->RuntimeTelemetry.last_present_dirty_rects =
            (uint32_t)pPresentDisplayOnly->NumDirtyRects;
        Device->RuntimeTelemetry.last_present_moves =
            (uint32_t)pPresentDisplayOnly->NumMoves;
        Device->RuntimeTelemetry.last_present_rect_left = LastRectLeft;
        Device->RuntimeTelemetry.last_present_rect_top = LastRectTop;
        Device->RuntimeTelemetry.last_present_rect_right = LastRectRight;
        Device->RuntimeTelemetry.last_present_rect_bottom = LastRectBottom;
        Device->RuntimeTelemetry.last_present_bytes = RequestedBytes;
        Device->RuntimeTelemetry.bytes_blitted_total += RequestedBytes;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_PRESENT_BLIT;
        /* First executed present and every failure publish flushed; the
         * steady state publishes every 128th, unflushed. */
        FlushDue = (Device->RuntimeTelemetry.present_blits == 1u) ||
                   !NT_SUCCESS(Status);
        Due = FlushDue ||
              ((Device->RuntimeTelemetry.present_blits & 127u) == 1u);
        if (Due) {
            AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        if (Due) {
            AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, FlushDue);
        }
    }
    return Status;
}

/* ---- bugcheck-time display ---- */

static NTSTATUS AppleDisplaySystemDisplayEnable(
    _In_ PVOID MiniportDeviceContext, _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    _In_ PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags, _Out_ UINT *Width,
    _Out_ UINT *Height, _Out_ D3DDDIFORMAT *ColorFormat)
{
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectScanoutExclusive())
        return STATUS_UNSUCCESSFUL;
#endif

    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation;

    UNREFERENCED_PARAMETER(Flags);

    if (Device == NULL ||
        (TargetId != APPLE_DISPLAY_VIDPN_TARGET_ID &&
         TargetId != D3DDDI_ID_UNINITIALIZED) ||
        Device->FrameBuffer.base == NULL || Width == NULL || Height == NULL ||
        ColorFormat == NULL) {
        return STATUS_UNSUCCESSFUL;
    }
    /* The bugcheck path cannot issue a polling DCP SET_SURFACE at bugcheck
     * IRQL. Do not falsely advertise that writes to the inherited mapping
     * are visible while a private v2 surface is physically scanning. */
    if (InterlockedCompareExchangePointer(
            (PVOID volatile *)&Device->ScanoutState.active_handle,
            NULL, NULL) != NULL) {
        return STATUS_UNSUCCESSFUL;
    }
    Rotation = (D3DKMDT_VIDPN_PRESENT_PATH_ROTATION)
        InterlockedCompareExchange(&Device->CurrentRotation, 0, 0);
    if (Rotation == D3DKMDT_VPPR_ROTATE90 ||
        Rotation == D3DKMDT_VPPR_ROTATE270) {
        *Width = Device->FrameBuffer.height;
        *Height = Device->FrameBuffer.width;
    } else {
        *Width = Device->FrameBuffer.width;
        *Height = Device->FrameBuffer.height;
    }
    *ColorFormat = Device->PostDisplayInfo.ColorFormat;
    return STATUS_SUCCESS;
}

static VOID AppleDisplaySystemDisplayWrite(_In_ PVOID MiniportDeviceContext,
                                           _In_ PVOID Source, _In_ UINT SourceWidth,
                                           _In_ UINT SourceHeight,
                                           _In_ UINT SourceStride,
                                           _In_ UINT PositionX, _In_ UINT PositionY)
{
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectScanoutExclusive())
        return ;
#endif

    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    struct asi_disp_surface Src;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation;

    if (Device == NULL || Device->FrameBuffer.base == NULL || Source == NULL) {
        return;
    }
    /* Bugcheck path: no clipping guarantees from the caller; place the
     * source block at (PositionX, PositionY), clipped by the core. */
    Src.base = (uint8_t *)Source;
    Src.width = SourceWidth;
    Src.height = SourceHeight;
    Src.stride = SourceStride;
    if (asi_disp_surface_validate(&Src) != ASI_DISP_OK) {
        return;
    }
    Rotation = (D3DKMDT_VIDPN_PRESENT_PATH_ROTATION)
        InterlockedCompareExchange(&Device->CurrentRotation, 0, 0);
    if (asi_disp_present_copy_block_rotated(
            &Device->FrameBuffer, &Src, PositionX, PositionY,
            AppleDisplayCoreRotation(Rotation)) == ASI_DISP_OK) {
        KeMemoryBarrier();
    }
}


/* ---- embedded full-miniport library surface ---- */

#if defined(APPLE_DISPLAY_EMBEDDED_LIBRARY)

NTSTATUS AppleDisplayLibraryInitializeEmbedded(
    _Out_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ SIZE_T DeviceSize,
    _In_ SIZE_T StartedOffset,
    _In_ SIZE_T InventoryReadyOffset,
    _In_ PDEVICE_OBJECT PhysicalDeviceObject)
{
    /* Fail before touching caller-owned storage if any translation unit was
     * built against a different WDK interface layout.  The size catches tail
     * growth; the two offsets catch a same-sized but differently arranged
     * structure before SetResourceInventory can read a foreign Started bit. */
    if (DeviceSize != sizeof(*Device) ||
        StartedOffset != FIELD_OFFSET(APPLE_DISPLAY_DEVICE, Started) ||
        InventoryReadyOffset != FIELD_OFFSET(
                                    APPLE_DISPLAY_DEVICE,
                                    EmbeddedResourceInventoryReady)) {
        return STATUS_REVISION_MISMATCH;
    }
    NTSTATUS Status = AppleDisplayInitializeDeviceStorage(
        Device, PhysicalDeviceObject);

    if (NT_SUCCESS(Status)) {
        Device->EmbeddedSuppressNotifyDpc = TRUE;
    }
    return Status;
}

NTSTATUS AppleDisplayLibraryRemoveEmbedded(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    return AppleDisplayRemoveDeviceCommon(Device, FALSE);
}

NTSTATUS AppleDisplayLibraryBeginScanoutQuiesce(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    return AppleDisplayBeginScanoutQuiesce(Device);
}

NTSTATUS AppleDisplayLibrarySetDirectResourceInventory(
    PAPPLE_DISPLAY_DEVICE Device, const struct asi_direct_range *Memory, SIZE_T Count)
{
#if APPLE_DISPLAY_DIRECT_SESSION
    struct asi_direct_range Normalized[ASI_DIRECT_RESOURCE_COUNT];
    const struct asi_dcp_board_config *Board;
    if (Device == NULL || Device->Started || Device->EmbeddedResourceInventoryReady ||
        KeGetCurrentIrql() != PASSIVE_LEVEL || AppleDisplayDirectEmbeddedDevice != NULL ||
        AppleDisplayDirectOwnerActive()) return STATUS_INVALID_DEVICE_STATE;
    Board = asi_dcp_board_detect_from_windows(Memory, Count);
    if (Board == NULL ||
        asi_direct_resources_validate_ex(Board, Memory, Count, 0, Normalized) !=
            ASI_DIRECT_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (InterlockedCompareExchange(&AppleDisplayDirectEmbeddedClaimed,
            AppleDisplayDirectClaimInventory, AppleDisplayDirectClaimFree) !=
        AppleDisplayDirectClaimFree)
        return STATUS_DEVICE_BUSY;
    RtlCopyMemory(AppleDisplayDirectEmbeddedMemory, Normalized, sizeof(Normalized));
    AppleDisplayDirectEmbeddedDevice = Device;
    /* Set only after validating the complete snapshot: StartDevice skips
     * GetDeviceInformation and dispatches to the J813 path above. */
    KeMemoryBarrier();
    Device->EmbeddedResourceInventoryReady = TRUE;
    return STATUS_SUCCESS;
#else
    UNREFERENCED_PARAMETER(Device); UNREFERENCED_PARAMETER(Memory);
    UNREFERENCED_PARAMETER(Count);
    return STATUS_NOT_SUPPORTED;
#endif
}

NTSTATUS AppleDisplayLibrarySetResourceInventory(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ const struct asi_disp_dcp_resource_inventory *Inventory)
{
    struct asi_disp_dcp_memory_resource
        memory[ASI_DISP_DCP_MEMORY_RESOURCE_COUNT];
    struct asi_disp_dcp_resource_inventory validated;
    uint32_t interrupts[ASI_DISP_DCP_INTERRUPT_COUNT];
    size_t memory_count = ASI_DISP_DCP_RESOURCE_COUNT;
    size_t interrupt_count;
    size_t index;

#if APPLE_DISPLAY_DIRECT_SESSION
    if (Device == AppleDisplayDirectEmbeddedDevice) return STATUS_INVALID_DEVICE_STATE;
#endif
    if (Device == NULL || Inventory == NULL || Device->Started) {
        return STATUS_INVALID_PARAMETER;
    }
    for (index = 0u; index < ASI_DISP_DCP_RESOURCE_COUNT; index++) {
        memory[index] = Inventory->memory[index];
    }
    if (Inventory->boot_framebuffer_present) {
        memory[memory_count++] = Inventory->boot_framebuffer;
    }
    /* Rebuild the granted vectors densely. Inventory->interrupts[] is indexed
     * by ROLE, so a 935-only grant leaves slots 0..3 zero; copying five slots
     * verbatim fed {0,0,0,0,935} back in and the by-value match rejected the
     * zeros. */
    interrupt_count = asi_disp_dcp_resources_granted_interrupts(
        Inventory, interrupts, ARRAYSIZE(interrupts));
    if (asi_disp_dcp_resources_validate(
            memory, memory_count, interrupts, interrupt_count,
            &validated) != ASI_DISP_DCP_RESOURCE_OK ||
        !validated.boot_framebuffer_present) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Device->EmbeddedResourceInventory = validated;
    Device->EmbeddedResourceInventoryReady = TRUE;
    return STATUS_SUCCESS;
}

/*
 * Hand the hardware I2A FIFO to the ISR, or take it back.
 *
 * This is deliberately NOT called from AppleDisplayStartDevice. The owning
 * miniport's interrupt routine only begins forwarding to ours once IT marks
 * the display started, and that happens after our start returns. Arming any
 * earlier leaves a window where this side is ring-only and nothing is pushing:
 * measured on 0.1.732, AppleDisplayProbeSwapCompletionLocked runs in exactly that
 * window, starved, and the whole devnode failed with STATUS_DEVICE_NOT_READY
 * and CM_PROB_FAILED_POST_START.
 *
 * Disarming is equally load bearing on teardown, so the reader takes the FIFO
 * back the moment the ISR stops being called.
 */
VOID AppleDisplayLibraryObserveIsrDelivery(VOID)
{
    AppleDisplayDcpepRingObserveDelivery();
}

VOID AppleDisplayLibraryArmIsrRing(const PVOID Context, BOOLEAN Arm)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device == NULL)
        return;
    AppleDisplayArmIsrRingInternal(Device, Arm);
}

#define APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(Name, Target, Params, Args) \
    NTSTATUS Name Params { return Target Args; }

APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryStartDevice, AppleDisplayStartDevice,
    (const PVOID Context, PDXGK_START_INFO StartInfo,
     PDXGKRNL_INTERFACE Interface, PULONG Sources, PULONG Children),
    (Context, StartInfo, Interface, Sources, Children))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryStopDevice, AppleDisplayStopDevice,
    (const PVOID Context), (Context))

BOOLEAN AppleDisplayLibraryInterruptRoutine(
    const PVOID Context, ULONG MessageNumber)
{
    return AppleDisplayInterruptRoutine(Context, MessageNumber);
}

VOID AppleDisplayLibraryDpcRoutine(const PVOID Context)
{
    AppleDisplayDpcRoutine(Context);
}

APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryQueryChildRelations, AppleDisplayQueryChildRelations,
    (const PVOID Context, PDXGK_CHILD_DESCRIPTOR Relations, ULONG Size),
    (Context, Relations, Size))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryQueryChildStatus, AppleDisplayQueryChildStatus,
    (const PVOID Context, PDXGK_CHILD_STATUS Status,
     BOOLEAN NonDestructiveOnly),
    (Context, Status, NonDestructiveOnly))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryQueryDeviceDescriptor,
    AppleDisplayQueryDeviceDescriptor,
    (const PVOID Context, ULONG ChildUid,
     PDXGK_DEVICE_DESCRIPTOR Descriptor),
    (Context, ChildUid, Descriptor))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibrarySetPowerState, AppleDisplaySetPowerState,
    (const PVOID Context, ULONG DeviceUid,
     DEVICE_POWER_STATE DevicePowerState, POWER_ACTION ActionType),
    (Context, DeviceUid, DevicePowerState, ActionType))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryNotifyAcpiEvent, AppleDisplayNotifyAcpiEvent,
    (const PVOID Context, DXGK_EVENT_TYPE EventType, ULONG Event,
     PVOID Argument, PULONG AcpiFlags),
    (Context, EventType, Event, Argument, AcpiFlags))

VOID AppleDisplayLibraryGetVSyncFrequency(
    const PVOID Context, UINT *Numerator, UINT *Denominator)
{
    const PAPPLE_DISPLAY_DEVICE Device = (const PAPPLE_DISPLAY_DEVICE)Context;
    D3DKMDT_VIDEO_SIGNAL_INFO signal;

    if (Numerator == NULL || Denominator == NULL)
        return;
    /* Legal, if imprecise, answer if we are asked before the device exists. */
    *Numerator = ASI_DISP_J414S_FALLBACK_REFRESH_HZ;
    *Denominator = 1u;
    if (Device == NULL)
        return;
    RtlZeroMemory(&signal, sizeof(signal));
    AppleDisplayFillSignalInfo(Device, &signal);
    if (signal.VSyncFreq.Numerator == 0u || signal.VSyncFreq.Denominator == 0u)
        return;
    *Numerator = signal.VSyncFreq.Numerator;
    *Denominator = signal.VSyncFreq.Denominator;
}

BOOLEAN AppleDisplayLibraryHardwareCursorReady(_In_ const PVOID Context)
{
#if !APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    UNREFERENCED_PARAMETER(Context);
    return FALSE;
#else
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)Context);
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;
    BOOLEAN Ready;

    if (Device == NULL || KeGetCurrentIrql() > DISPATCH_LEVEL)
        return FALSE;
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerActive())
        return AppleDisplayDirectCursorReady();
#endif
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    Ready = Cursor != NULL && Cursor->Allocated &&
            Cursor->CapabilityReady && Cursor->AdmissionOpen;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    return Ready;
#endif
}

BOOLEAN AppleDisplayLibraryIsPanelPowered(_In_ const PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)Context);

    if (Device == NULL)
        return FALSE;
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerActive())
        return AppleDisplayDirectOwnerPanelOn();
#endif
    return Device->DcpPlatform.Rtkit.PanelPowered != FALSE;
}

BOOLEAN AppleDisplayLibraryIsCommitted(_In_ const PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)Context);
    return (Device != NULL && Device->Committed) ? TRUE : FALSE;
}

VOID AppleDisplayLibraryBlankForTopologyRelease(_In_ const PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)Context);
    BOOLEAN DidBlank = FALSE;
    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (Device->Started && !Device->Committed && !Device->BlankedForTopologyRelease) {
#if APPLE_DISPLAY_DIRECT_SESSION
        if (AppleDisplayDirectOwnerActive()) {
            (VOID)AppleDisplayDirectOwnerSetPanelPower(FALSE);
            Device->BlankedForTopologyRelease = TRUE;
            DidBlank = TRUE;
        }
#endif
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
#if APPLE_DISPLAY_DIRECT_SESSION
    if (DidBlank && AppleDisplayDirectOwnerActive()) {
        AppleDisplayDirectOwnerDeliverPending();
    }
#endif
}

VOID AppleDisplayLibraryResetDevice(const PVOID Context)
{
    AppleDisplayResetDevice(Context);
}

APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryQueryInterface, AppleDisplayQueryInterface,
    (const PVOID Context, PQUERY_INTERFACE QueryInterface),
    (Context, QueryInterface))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibrarySetPointerPosition, AppleDisplaySetPointerPosition,
    (const HANDLE Context, const DXGKARG_SETPOINTERPOSITION *Position),
    (Context, Position))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibrarySetPointerShape, AppleDisplaySetPointerShape,
    (const HANDLE Context, const DXGKARG_SETPOINTERSHAPE *Shape),
    (Context, Shape))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryIsSupportedVidPn, AppleDisplayIsSupportedVidPn,
    (const HANDLE Context, DXGKARG_ISSUPPORTEDVIDPN *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryRecommendFunctionalVidPn,
    AppleDisplayRecommendFunctionalVidPn,
    (const HANDLE Context,
     const DXGKARG_RECOMMENDFUNCTIONALVIDPN *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryEnumVidPnCofuncModality,
    AppleDisplayEnumVidPnCofuncModality,
    (const HANDLE Context,
     const DXGKARG_ENUMVIDPNCOFUNCMODALITY *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibrarySetVidPnSourceVisibility,
    AppleDisplaySetVidPnSourceVisibility,
    (const HANDLE Context,
     const DXGKARG_SETVIDPNSOURCEVISIBILITY *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryCommitVidPn, AppleDisplayCommitVidPn,
    (const HANDLE Context, const DXGKARG_COMMITVIDPN *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryUpdateActiveVidPnPresentPath,
    AppleDisplayUpdateActiveVidPnPresentPath,
    (const HANDLE Context,
     const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryRecommendMonitorModes,
    AppleDisplayRecommendMonitorModes,
    (const HANDLE Context, const DXGKARG_RECOMMENDMONITORMODES *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryQueryVidPnHWCapability,
    AppleDisplayQueryVidPnHWCapability,
    (const HANDLE Context, DXGKARG_QUERYVIDPNHWCAPABILITY *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryStopDeviceAndReleasePostDisplayOwnership,
    AppleDisplayStopDeviceAndReleasePostDisplayOwnership,
    (PVOID Context, D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
     PDXGK_DISPLAY_INFORMATION DisplayInfo),
    (Context, TargetId, DisplayInfo))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibrarySystemDisplayEnable, AppleDisplaySystemDisplayEnable,
    (PVOID Context, D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
     PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags, PUINT Width, PUINT Height,
     D3DDDIFORMAT *ColorFormat),
    (Context, TargetId, Flags, Width, Height, ColorFormat))

VOID AppleDisplayLibrarySystemDisplayWrite(
    PVOID Context, PVOID Source, UINT SourceWidth, UINT SourceHeight,
    UINT SourceStride, UINT PositionX, UINT PositionY)
{
    AppleDisplaySystemDisplayWrite(Context, Source, SourceWidth,
                                   SourceHeight, SourceStride,
                                   PositionX, PositionY);
}

#undef APPLE_DISPLAY_LIBRARY_FORWARD_STATUS

#else

/* ---- entry ---- */

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject,
                     _In_ PUNICODE_STRING RegistryPath)
{
    KMDDOD_INITIALIZATION_DATA InitialData;

    /*
     * FIRST STATEMENT, deliberately: this must run before any allocation the
     * driver can possibly make.
     *
     * POOL_NX_OPTIN is defined by the build, but the define alone does
     * nothing -- it only rewrites the legacy ExAllocatePoolWithTag family,
     * and even then only if this call has already set the runtime flag. This
     * driver allocates exclusively through ExAllocatePool2 with explicit
     * POOL_FLAG_NON_PAGED, so nothing in OUR source needs it.
     *
     * It is here for the allocations we do not write: WDK header inlines can
     * allocate on our behalf, and tests/check-kernel-safety.py cannot see
     * inside them because they are not in our source. The scan secures the
     * code we write; this call secures the code we compile against. Task #10
     * found this half after this driver's build-time guard found the other.
     */
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    if (DriverObject == NULL || RegistryPath == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&InitialData, sizeof(InitialData));
    /* KMDDOD_INITIALIZATION_DATA requires the functional-interface version
     * from the active WDK, independently of the WDDM 1.2 capability this
     * display-only driver reports through DXGK_DRIVERCAPS. */
    InitialData.Version = DXGKDDI_INTERFACE_VERSION;

    InitialData.DxgkDdiAddDevice = AppleDisplayAddDevice;
    InitialData.DxgkDdiStartDevice = AppleDisplayStartDevice;
    InitialData.DxgkDdiStopDevice = AppleDisplayStopDevice;
    InitialData.DxgkDdiRemoveDevice = AppleDisplayRemoveDevice;
    InitialData.DxgkDdiDispatchIoRequest = AppleDisplayDispatchIoRequest;
    InitialData.DxgkDdiInterruptRoutine = AppleDisplayInterruptRoutine;
    InitialData.DxgkDdiDpcRoutine = AppleDisplayDpcRoutine;
    InitialData.DxgkDdiQueryChildRelations = AppleDisplayQueryChildRelations;
    InitialData.DxgkDdiQueryChildStatus = AppleDisplayQueryChildStatus;
    InitialData.DxgkDdiQueryDeviceDescriptor = AppleDisplayQueryDeviceDescriptor;
    InitialData.DxgkDdiSetPowerState = AppleDisplaySetPowerState;
    InitialData.DxgkDdiNotifyAcpiEvent = AppleDisplayNotifyAcpiEvent;
    InitialData.DxgkDdiResetDevice = AppleDisplayResetDevice;
    InitialData.DxgkDdiUnload = AppleDisplayUnload;
    InitialData.DxgkDdiQueryInterface = AppleDisplayQueryInterface;
    InitialData.DxgkDdiControlEtwLogging = AppleDisplayControlEtwLogging;
    InitialData.DxgkDdiQueryAdapterInfo = AppleDisplayQueryAdapterInfo;
    /* No palette callback: the only advertised source mode is 32-bpp. */
    InitialData.DxgkDdiSetPointerPosition = AppleDisplaySetPointerPosition;
    InitialData.DxgkDdiSetPointerShape = AppleDisplaySetPointerShape;
    InitialData.DxgkDdiEscape = AppleDisplayEscape;
    InitialData.DxgkDdiCollectDbgInfo = AppleDisplayCollectDbgInfo;
    InitialData.DxgkDdiIsSupportedVidPn = AppleDisplayIsSupportedVidPn;
    InitialData.DxgkDdiRecommendFunctionalVidPn = AppleDisplayRecommendFunctionalVidPn;
    InitialData.DxgkDdiEnumVidPnCofuncModality = AppleDisplayEnumVidPnCofuncModality;
    InitialData.DxgkDdiSetVidPnSourceVisibility =
        AppleDisplaySetVidPnSourceVisibility;
    InitialData.DxgkDdiCommitVidPn = AppleDisplayCommitVidPn;
    InitialData.DxgkDdiUpdateActiveVidPnPresentPath =
        AppleDisplayUpdateActiveVidPnPresentPath;
    InitialData.DxgkDdiRecommendMonitorModes = AppleDisplayRecommendMonitorModes;
    /*
     * No VSync control, and the reason is the hardware, not the KMDDOD
     * contract. The earlier claim here -- that a display-only driver is
     * forbidden these DDIs -- was wrong, and checking the pinned WDK settles
     * it: KMDDOD_INITIALIZATION_DATA carries DxgkDdiControlInterrupt directly
     * under the comment "New DDI for HW VSync", alongside DxgkDdiGetScanLine
     * (Include/10.0.26100.0/km/dispmprt.h:3078-3105), and
     * DXGK_INTERRUPT_DISPLAYONLY_VSYNC = 5 exists for exactly this
     * (shared/d3dkmddi.h:695). A KMDOD may report hardware VSync.
     *
     * It stays NULL because there is nothing to report. This hardware raises
     * no periodic display interrupt for anyone: the T6020 DCP device-tree
     * node has no interrupts property at all, only a mailbox, and Asahi's
     * driver registers no enable_vblank and never calls drm_vblank_init. The
     * only completion signal is the one-shot dcpep D589 callback -- see
     * docs/j414s-display-driver.md SS4 and the commentary on
     * ASI_DCPEP_CB_SWAP_COMPLETE_ID in
     * drivers/AppleDcp/AppleDcpDcpepCore.h. Advertising ControlInterrupt
     * without a source would promise dxgkrnl a periodic edge that never
     * arrives.
     *
     * If a periodic report is ever manufactured from those one-shot
     * completions, DXGK_INTERRUPT_DISPLAYONLY_VSYNC is the right notification
     * (it carries only a VidPnTargetId, d3dkmddi.h:1036-1039) rather than the
     * CRTC variant, whose PhysicalAddress presupposes an OS-supplied scanout
     * address this inherited framebuffer does not have. The phase model such
     * a report would need, and its failure modes, are implemented and
     * host-tested in AppleDisplaySwapCore.c.
     */
    InitialData.DxgkDdiQueryVidPnHWCapability = AppleDisplayQueryVidPnHWCapability;
    InitialData.DxgkDdiPresentDisplayOnly = AppleDisplayPresentDisplayOnly;
    InitialData.DxgkDdiStopDeviceAndReleasePostDisplayOwnership =
        AppleDisplayStopDeviceAndReleasePostDisplayOwnership;
    InitialData.DxgkDdiSystemDisplayEnable = AppleDisplaySystemDisplayEnable;
    InitialData.DxgkDdiSystemDisplayWrite = AppleDisplaySystemDisplayWrite;

    return DxgkInitializeDisplayOnlyDriver(DriverObject, RegistryPath, &InitialData);
}

#endif /* APPLE_DISPLAY_EMBEDDED_LIBRARY */

#if defined(APPLE_DISPLAY_EMBEDDED_LIBRARY)
/* At the end of the file so the standalone build's preprocessed source,
 * line markers included, stays byte-identical. */
VOID AppleDisplayLibraryQuiesceChildConnect(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    AppleDisplayQuiesceChildConnect(Device);
}

VOID AppleDisplayLibraryGetActiveSourceMode(
    _In_ const VOID *Context, _Out_ UINT *Width, _Out_ UINT *Height)
{
    const APPLE_DISPLAY_DEVICE *Device =
        (const APPLE_DISPLAY_DEVICE *)AppleDisplayFromContext((PVOID)Context);
    UINT ActiveW = (UINT)InterlockedCompareExchange(
        &g_AppleDisplayActiveSourceWidth, 0, 0);
    UINT ActiveH = (UINT)InterlockedCompareExchange(
        &g_AppleDisplayActiveSourceHeight, 0, 0);

    if (Width != NULL) {
        *Width = (ActiveW != 0u)
                     ? ActiveW
                     : (Device != NULL ? Device->FrameBuffer.width : 0u);
    }
    if (Height != NULL) {
        *Height = (ActiveH != 0u)
                      ? ActiveH
                      : (Device != NULL ? Device->FrameBuffer.height : 0u);
    }
}
#endif
