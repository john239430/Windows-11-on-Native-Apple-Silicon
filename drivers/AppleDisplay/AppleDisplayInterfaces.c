/* SPDX-License-Identifier: MIT */
#include "AppleDisplayInternal.h"

/* {B5E8A7C4-3D41-4A08-9C56-7E014414D15F}.  Keep byte-identical to the
 * public declaration in AppleDisplayGpuInterface.h. */
static const GUID GUID_APPLE_DISPLAY_GPU_INTERFACE =
    APPLE_DISPLAY_GPU_INTERFACE_V1_GUID_INITIALIZER;

/* {72F0F898-E20D-495D-8A4F-6A5C9F5B1651}. Version 2 is intentionally a
 * distinct interface identity; the v1 structure is never extended in place. */
static const GUID GUID_APPLE_DISPLAY_GPU_INTERFACE_V2 =
    APPLE_DISPLAY_GPU_INTERFACE_V2_GUID_INITIALIZER;
static const GUID GUID_APPLE_DISPLAY_GPU_INTERFACE_V3 =
    APPLE_DISPLAY_GPU_INTERFACE_V3_GUID_INITIALIZER;


/* dispmprt declares the standard GUID through DEFINE_GUID, which requires
 * uuid.lib or one translation unit with INITGUID.  The freestanding miniport
 * intentionally links neither, so keep a private byte-identical constant. */
static const GUID GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE = {
    0xFDE5BBA4u, 0xB3F9u, 0x46FBu,
    {0xBDu, 0xAAu, 0x07u, 0x28u, 0xCEu, 0x31u, 0x00u, 0xB4u}
};

/* GUID_DEVINTERFACE_BRIGHTNESS_2 / _3.  The brightness DDI is versioned by
 * INTERFACE GUID, not only by QUERY_INTERFACE.Version: Windows asks for _3,
 * then _2, then the v1 GUID above.  Matching only the v1 GUID means the modern
 * queries never reach the handler at all -- they fall through to the trailing
 * STATUS_NOT_SUPPORTED -- and the OS ends up with no brightness control even
 * though every v2/v3 entry point is implemented. */
static const GUID GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE_2 = {
    0x148A3C98u, 0x0ECDu, 0x465Au,
    {0xB6u, 0x34u, 0xB0u, 0x5Fu, 0x19u, 0x5Fu, 0x77u, 0x39u}
};

static const GUID GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE_3 = {
    0x197A4A6Eu, 0x0391u, 0x4322u,
    {0x96u, 0xEAu, 0xC2u, 0x76u, 0x0Fu, 0x88u, 0x1Du, 0x3Au}
};


/* InterfaceReferenceCount is also the admission gate. The high bit closes
 * new QueryInterface publications; the low bits count every returned or
 * subsequently duplicated interface. Existing holders may add a reference
 * after closure, but Remove cannot free the context until the low bits reach
 * zero. */
static BOOLEAN AppleDisplayInterfaceReferenceInternal(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN AllowClosed)
{
    LONG Desired;
    LONG Observed;
    LONG References;

    if (Device == NULL)
        return FALSE;
    for (;;) {
        Observed = InterlockedCompareExchange(
            &Device->InterfaceReferenceCount, 0, 0);
        References = Observed & APPLE_DISPLAY_INTERFACE_REFERENCE_MASK;
        if ((!AllowClosed &&
             (Observed & APPLE_DISPLAY_INTERFACE_CLOSED) != 0) ||
            (AllowClosed && References == 0 &&
             (Observed & APPLE_DISPLAY_INTERFACE_CLOSED) != 0) ||
            References == APPLE_DISPLAY_INTERFACE_REFERENCE_MASK) {
            return FALSE;
        }
        Desired = (Observed & APPLE_DISPLAY_INTERFACE_CLOSED) |
                  (References + 1);
        if (InterlockedCompareExchange(
                &Device->InterfaceReferenceCount, Desired, Observed) ==
            Observed) {
            return TRUE;
        }
    }
}

static BOOLEAN AppleDisplayInterfaceTryReference(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    return AppleDisplayInterfaceReferenceInternal(Device, FALSE);
}

VOID AppleDisplayInterfaceOpenAdmission(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    LONG Desired;
    LONG Observed;

    if (Device == NULL)
        return;
    do {
        Observed = InterlockedCompareExchange(
            &Device->InterfaceReferenceCount, 0, 0);
        Desired = Observed & APPLE_DISPLAY_INTERFACE_REFERENCE_MASK;
    } while (InterlockedCompareExchange(
                 &Device->InterfaceReferenceCount, Desired, Observed) !=
             Observed);
}

LONG AppleDisplayInterfaceCloseAdmission(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    LONG Desired;
    LONG Observed;

    if (Device == NULL)
        return 0;
    do {
        Observed = InterlockedCompareExchange(
            &Device->InterfaceReferenceCount, 0, 0);
        Desired = Observed | APPLE_DISPLAY_INTERFACE_CLOSED;
    } while (InterlockedCompareExchange(
                 &Device->InterfaceReferenceCount, Desired, Observed) !=
             Observed);
    return Desired & APPLE_DISPLAY_INTERFACE_REFERENCE_MASK;
}

BOOLEAN AppleDisplayInterfaceAdmissionOpen(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device == NULL)
        return FALSE;
    return (InterlockedCompareExchange(
                &Device->InterfaceReferenceCount, 0, 0) &
            APPLE_DISPLAY_INTERFACE_CLOSED) == 0
               ? TRUE
               : FALSE;
}

LONG AppleDisplayInterfaceReferenceCount(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device == NULL)
        return 0;
    return InterlockedCompareExchange(
               &Device->InterfaceReferenceCount, 0, 0) &
           APPLE_DISPLAY_INTERFACE_REFERENCE_MASK;
}

static VOID AppleDisplayInterfaceReference(_In_ PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (!AppleDisplayInterfaceReferenceInternal(Device, TRUE)) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleDisplay: GPU interface reference overflow\n");
    }
}

static VOID AppleDisplayInterfaceDereference(_In_ PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    LONG Desired;
    LONG Observed;
    LONG References;

    if (Device == NULL) {
        return;
    }
    for (;;) {
        Observed = InterlockedCompareExchange(
            &Device->InterfaceReferenceCount, 0, 0);
        References = Observed & APPLE_DISPLAY_INTERFACE_REFERENCE_MASK;
        if (References == 0) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: GPU interface reference underflow\n");
            return;
        }
        Desired = (Observed & APPLE_DISPLAY_INTERFACE_CLOSED) |
                  (References - 1);
        if (InterlockedCompareExchange(
                &Device->InterfaceReferenceCount, Desired, Observed) ==
            Observed) {
            return;
        }
    }
}

NTSTATUS AppleDisplayGetPossibleBrightness(
    _In_ PVOID Context, _In_ ULONG BufferSize, _Out_ PUCHAR LevelCount,
    _Out_writes_bytes_to_(BufferSize, *LevelCount) PUCHAR BrightnessLevels)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    struct apple_display_runtime_telemetry_v1 Snapshot;
    int CoreStatus;
    NTSTATUS Status;

    if (Device == NULL || LevelCount == NULL || BrightnessLevels == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    CoreStatus = asi_disp_brightness_fill_levels(
        BufferSize, LevelCount, BrightnessLevels);
    Status = CoreStatus == ASI_DISP_BRIGHTNESS_OK
                 ? STATUS_SUCCESS
                 : (CoreStatus == ASI_DISP_BRIGHTNESS_ERR_RANGE
                        ? STATUS_BUFFER_TOO_SMALL
                        : STATUS_INVALID_PARAMETER);
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.brightness_get_possible_calls++;
    Device->RuntimeTelemetry.last_brightness_status = (int32_t)Status;
    Device->RuntimeTelemetry.sampled |=
        APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
    AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot,
                                        !NT_SUCCESS(Status));
    return Status;
}

static BOOLEAN AdbRampRequest(_Inout_ PAPPLE_DISPLAY_DEVICE Device,
                              _In_ uint32_t Target, _In_ uint32_t TransitionMs,
                              _In_ uint32_t ReportPercent);
static VOID AdbRampCancel(VOID);
static BOOLEAN AdbRampReportPercent(_Out_ uint32_t *Percent);

NTSTATUS AppleDisplaySetBrightness(_In_ PVOID Context,
                                           _In_ UCHAR Brightness)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    struct apple_display_runtime_telemetry_v1 Snapshot;
    uint32_t Nits;
    uint32_t Dac;
    int CoreStatus;
    NTSTATUS Status;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    CoreStatus = asi_disp_brightness_percent_to_dac(
        Brightness, ASI_DISP_J414S_MAX_SDR_NITS, &Nits, &Dac);
    if (CoreStatus != ASI_DISP_BRIGHTNESS_OK)
        return STATUS_INVALID_PARAMETER;

    /* v1/v2 ramp too (Windows 11 drives the J815 panel through v2 percent
     * levels: boot 39 measured one DCP write per call and Windows' own
     * 5-6 coarse steps per change).  The ramp keeps the readiness rules; when
     * it cannot start, the direct path below caches or applies as before. */
    if (AdbRampRequest(Device, Nits, 0u, Brightness)) {
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Device->RuntimeTelemetry.brightness_set_calls++;
        Device->RuntimeTelemetry.last_brightness_status = (int32_t)STATUS_SUCCESS;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
        AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, TRUE);
        return STATUS_SUCCESS;
    }
    AdbRampCancel();

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.brightness_set_calls++;
    if (!Device->Started || Device->ScanoutQuiescing ||
        (!Device->DcpTakeoverActive && !APPLE_DISPLAY_DIRECT_BRIGHTNESS()) ||
        !Device->BrightnessInterfaceEnabled) {
        Status = STATUS_DEVICE_NOT_READY;
    } else {
        Device->DesiredBrightnessPercent = Brightness;
        Device->DesiredBrightnessNits = Nits;
        Device->DesiredBrightnessDac = Dac;
        AppleDisplayBrightnessMarkPendingLocked(Device);
        if (APPLE_DISPLAY_DIRECT_BRIGHTNESS() ||
            (Device->DcpPlatform.Rtkit.DcpepReady &&
             Device->DcpPlatform.Rtkit.IbootReady &&
             Device->DcpPlatform.Rtkit.PanelPowered &&
             !AppleDisplayRtkitPlatformHasCrashed(
                 &Device->DcpPlatform.Rtkit))) {
            Status = AppleDisplayBrightnessApplyDesiredLocked(Device);
        } else {
            /* The v1 interface can outlive a D3 firmware epoch.  Accept and
             * cache policy changes while off; D0 replays the exact DAC. */
            Status = STATUS_SUCCESS;
        }
    }
    if (!NT_SUCCESS(Status))
        Device->RuntimeTelemetry.brightness_set_failures++;
    Device->RuntimeTelemetry.last_brightness_status = (int32_t)Status;
    Device->RuntimeTelemetry.sampled |=
        APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
    AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerActive())
        AppleDisplayDirectOwnerDeliverPending();
#endif
    AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, TRUE);
    return Status;
}

NTSTATUS AppleDisplayGetBrightness(_In_ PVOID Context,
                                           _Out_ PUCHAR Brightness)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    struct apple_display_runtime_telemetry_v1 Snapshot;
    NTSTATUS Status;

    if (Device == NULL || Brightness == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.brightness_get_calls++;
    /* Never fail a read.  dxgkrnl calls GetBrightness once, immediately after
     * acquiring the interface, to seed its state -- and a single failure there
     * makes it drop brightness for the whole boot (measured: query accepted,
     * GetPossibleBrightness ok, GetBrightness STATUS_DEVICE_NOT_READY, and
     * WmiMonitorBrightness still "Not supported").  A cached level always
     * exists: it is seeded at start and re-applied on every D0, so reporting it
     * is accurate even while the firmware epoch is briefly down. */
    {
        /* Mid-ramp the panel is between levels; v1/v2 callers get the level
         * they asked for, as with an instant set. */
        uint32_t Target;

        *Brightness = AdbRampReportPercent(&Target)
                          ? (UCHAR)Target
                          : (UCHAR)Device->DesiredBrightnessPercent;
    }
    Status = STATUS_SUCCESS;
    Device->RuntimeTelemetry.last_brightness_status = (int32_t)Status;
    Device->RuntimeTelemetry.sampled |=
        APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
    AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, FALSE);
    return Status;
}

/* This adapter enumerates exactly one display child, so a brightness call can
 * only ever be about that panel.  Refusing an unexpected ChildUid would only
 * reintroduce the false negative that kept Windows from exposing brightness. */
#define AGXW_DISPLAY_UNUSED_CHILD(x) ((void)(x))

#define APPLE_DISPLAY_BRIGHTNESS_POLICY_SMOOTH 0x01u
#define APPLE_DISPLAY_BRIGHTNESS_POLICY_OPT_SHIFT 1u
#define APPLE_DISPLAY_BRIGHTNESS_POLICY_OPT_MASK 0x0eu

/* Why the interface query is NOT gated on panel readiness
 * -------------------------------------------------------
 * dxgkrnl asks for the brightness interface ONCE, early in adapter start, and
 * never retries.  Gating the query on DcpTakeoverActive/DcpepReady/IbootReady
 * therefore loses the race permanently: the query was answered
 * STATUS_DEVICE_NOT_READY and Windows exposed no brightness control for the
 * rest of the boot (WmiMonitorBrightness "Not supported"), even though the
 * panel came up seconds later and the DAC was in fact programmed.
 *
 * Handing out the interface is cheap and reversible; readiness belongs on the
 * individual entry points, which already deal with it -- the setter caches the
 * requested level while the firmware epoch is down and D0 replays the exact
 * DAC word.  Only a crashed RTKit endpoint is refused here, because nothing
 * later can recover from it.
 * ------------------------------------------------------------------------- */

/* ---------------------------------------------------------------------------
 * DXGK_BRIGHTNESS_INTERFACE_2 / _3
 *
 * Version 1 is a percent-indexed legacy interface.  Windows asks for the
 * highest version it knows FIRST and only falls back on STATUS_NOT_SUPPORTED,
 * so a v1-only miniport is refused up front and the OS ends up with no
 * brightness control at all (measured: brightness_interface_queries=1,
 * rejections=1, last_brightness_status=0xC00000BB).
 *
 * v3 is millinit-based, which is what this panel natively wants -- the DCP DAC
 * word is derived from nits, so v3 avoids the percent round-trip entirely and
 * is also the interface HDR brightness is expressed through.
 * ------------------------------------------------------------------------- */

/* Apply an absolute nits level, mirroring the v1 setter's readiness rules. */
static NTSTATUS AppleDisplayBrightnessApplyNitsLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ uint32_t Nits)
{
    uint32_t Percent = 0u;
    uint32_t Dac = 0u;

    if (asi_disp_brightness_nits_to_dac(Nits, &Dac) !=
        ASI_DISP_BRIGHTNESS_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    if (asi_disp_brightness_nits_to_percent(
            Nits, ASI_DISP_J414S_MAX_SDR_NITS, &Percent) !=
        ASI_DISP_BRIGHTNESS_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Device->Started || Device->ScanoutQuiescing ||
        (!Device->DcpTakeoverActive && !APPLE_DISPLAY_DIRECT_BRIGHTNESS()) ||
        !Device->BrightnessInterfaceEnabled) {
        return STATUS_DEVICE_NOT_READY;
    }
    Device->DesiredBrightnessPercent = Percent;
    Device->DesiredBrightnessNits = Nits;
    Device->DesiredBrightnessDac = Dac;
    AppleDisplayBrightnessMarkPendingLocked(Device);
    if (APPLE_DISPLAY_DIRECT_BRIGHTNESS() ||
        (Device->DcpPlatform.Rtkit.DcpepReady &&
         Device->DcpPlatform.Rtkit.IbootReady &&
         Device->DcpPlatform.Rtkit.PanelPowered &&
         !AppleDisplayRtkitPlatformHasCrashed(&Device->DcpPlatform.Rtkit))) {
        return AppleDisplayBrightnessApplyDesiredLocked(Device);
    }
    /* Accept and cache while the firmware epoch is down; D0 replays the DAC. */
    return STATUS_SUCCESS;
}

static VOID AppleDisplayBrightnessFillCaps(
    _In_ BOOLEAN Nits, _Out_ DXGK_BRIGHTNESS_CAPS *Caps)
{
    RtlZeroMemory(Caps, sizeof(*Caps));
    /* Every level ramps in the driver (AdbRamp*, v1/v2 and v3), so smooth
     * transitions are claimed on both and Windows sends one target per change
     * instead of its own coarse steps.  No ambient light sensor is wired to
     * this path, so adaptive brightness stays off.  Only v3 speaks millinits. */
    Caps->SmoothBrightness = 1u;
    Caps->AdaptiveBrightness = 0u;
    Caps->NitsBrightness = Nits ? 1u : 0u;
}

static NTSTATUS AppleDisplayBrightnessRecord(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ NTSTATUS Status,
    _In_ BOOLEAN Force)
{
    struct apple_display_runtime_telemetry_v1 Snapshot;

    Device->RuntimeTelemetry.last_brightness_status = (int32_t)Status;
    Device->RuntimeTelemetry.sampled |=
        APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
    AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerActive())
        AppleDisplayDirectOwnerDeliverPending();
#endif
    AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot,
                                        Force || !NT_SUCCESS(Status));
    return Status;
}

NTSTATUS AppleDisplayGetBrightnessCaps(
    _In_ PVOID Context, _Out_ DXGK_BRIGHTNESS_CAPS *BrightnessCaps)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device == NULL || BrightnessCaps == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    AppleDisplayBrightnessFillCaps(FALSE, BrightnessCaps);
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayGetBrightnessCaps3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _Out_ DXGK_BRIGHTNESS_CAPS *pBrightnessCaps)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    AGXW_DISPLAY_UNUSED_CHILD(ChildUid);
    if (Device == NULL || pBrightnessCaps == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    AppleDisplayBrightnessFillCaps(TRUE, pBrightnessCaps);
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplaySetBrightnessState(
    _In_ PVOID Context, _In_ DXGK_BRIGHTNESS_STATE *BrightnessState)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device == NULL || BrightnessState == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->BrightnessInterfaceEnabled) {
        return AppleDisplayBrightnessRecord(
            Device, STATUS_DEVICE_NOT_READY, TRUE);
    }
    if (BrightnessState->SmoothBrightness)
        Device->BrightnessPolicy |= APPLE_DISPLAY_BRIGHTNESS_POLICY_SMOOTH;
    else
        Device->BrightnessPolicy &=
            (UCHAR)~APPLE_DISPLAY_BRIGHTNESS_POLICY_SMOOTH;
    return AppleDisplayBrightnessRecord(Device, STATUS_SUCCESS, FALSE);
}

static NTSTATUS AppleDisplayBrightnessSetOptimizationCommon(
    _In_ PVOID Context, _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    /* Compare numerically: DxgkBacklightOptimizationEDR only exists when the
     * headers are compiled at DXGKDDI_INTERFACE_VERSION >= WDDM2_2, and an
     * enum-to-enum compare against a lower ceiling is a -Werror diagnostic. */
    if ((ULONG)Level > 4u)
        return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->BrightnessInterfaceEnabled) {
        return AppleDisplayBrightnessRecord(
            Device, STATUS_DEVICE_NOT_READY, TRUE);
    }
    /* Recorded, not acted on: this panel has no driver-side content-adaptive
     * dimming, so every level is honoured as "no reduction" and
     * GetBacklightReduction reports the user setting unchanged.  Accepting the
     * call is required -- refusing it makes Windows treat the whole interface
     * as broken. */
    Device->BrightnessPolicy =
        (UCHAR)((Device->BrightnessPolicy &
                 ~APPLE_DISPLAY_BRIGHTNESS_POLICY_OPT_MASK) |
                (((UCHAR)Level << APPLE_DISPLAY_BRIGHTNESS_POLICY_OPT_SHIFT) &
                 APPLE_DISPLAY_BRIGHTNESS_POLICY_OPT_MASK));
    return AppleDisplayBrightnessRecord(Device, STATUS_SUCCESS, FALSE);
}

NTSTATUS AppleDisplaySetBacklightOptimization(
    _In_ PVOID Context, _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level)
{
    return AppleDisplayBrightnessSetOptimizationCommon(Context, Level);
}

NTSTATUS AppleDisplaySetBacklightOptimization3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level)
{
    AGXW_DISPLAY_UNUSED_CHILD(ChildUid);
    return AppleDisplayBrightnessSetOptimizationCommon(Context, Level);
}

NTSTATUS AppleDisplayGetBacklightReduction(
    _In_ PVOID Context, _Out_ DXGK_BACKLIGHT_INFO *BacklightInfo)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    ULONG Index;

    if (Device == NULL || BacklightInfo == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(BacklightInfo, sizeof(*BacklightInfo));
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    /* No reduction is ever applied, so effective == user setting.  Both are
     * expressed in hundredths of a percent. */
    BacklightInfo->BacklightUsersetting =
        (USHORT)(Device->DesiredBrightnessPercent * 100u);
    BacklightInfo->BacklightEffective = BacklightInfo->BacklightUsersetting;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    /* Identity gamma: the ramp is what the OS would have to undo, and this
     * driver reduces nothing. */
    for (Index = 0; Index < 256u; Index++) {
        USHORT Value = (USHORT)((Index << 8) | Index);

        BacklightInfo->GammaRamp.Red[Index] = Value;
        BacklightInfo->GammaRamp.Green[Index] = Value;
        BacklightInfo->GammaRamp.Blue[Index] = Value;
    }
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * Smooth brightness for v3.
 *
 * Windows hands every v3 level a transition time; the DCP takes one level per
 * call and jumps to it.  A ramp thread walks from the level now on the panel
 * to the target in 16 ms steps, evenly in sqrt(nits) (close to perceived
 * lightness), as the desktop's own brightness animation does on Linux.  A
 * transition time of 0 still gets a short ramp, so the slider and the
 * brightness keys never jump.  A step that cannot be applied (stopping,
 * quiescing, firmware epoch down) ends the ramp; the cached level is replayed
 * at D0 like any other.  The thread is created on the first ramp and stopped
 * in AppleDisplayRemoveDeviceCommon before the device storage goes away.
 * ------------------------------------------------------------------------- */
#define ADB_RAMP_STEP_MS     16u
#define ADB_RAMP_DEFAULT_MS 200u
#define ADB_RAMP_MAX_MS    2000u

typedef struct _ADB_RAMP {
    KSPIN_LOCK Lock;
    KEVENT Wake;
    FAST_MUTEX Control;
    PKTHREAD Thread;
    volatile LONG Stop;
    PAPPLE_DISPLAY_DEVICE Device;
    BOOLEAN Active;
    uint32_t FromNits;
    uint32_t ToNits;
    uint64_t StartMs;
    uint32_t DurationMs;
    uint32_t Generation;
    uint32_t ReportPercent; /* v1/v2 target percent, ADB_NO_PERCENT for v3 */
} ADB_RAMP;

#define ADB_NO_PERCENT 0xFFFFFFFFu

static ADB_RAMP g_AdbRamp;
static volatile LONG g_AdbRampInit;

static BOOLEAN AdbRampEnsureInit(VOID)
{
    LONG State = InterlockedCompareExchange(&g_AdbRampInit, 1, 0);

    if (State == 0) {
        KeInitializeSpinLock(&g_AdbRamp.Lock);
        KeInitializeEvent(&g_AdbRamp.Wake, SynchronizationEvent, FALSE);
        ExInitializeFastMutex(&g_AdbRamp.Control);
        InterlockedExchange(&g_AdbRampInit, 2);
        return TRUE;
    }
    while (State == 1) {
        YieldProcessor();
        State = InterlockedCompareExchange(&g_AdbRampInit, 1, 1);
    }
    return State == 2;
}

static uint64_t AdbNowMs(VOID)
{
    return KeQueryInterruptTime() / 10000ULL;
}

static uint64_t AdbIsqrt(uint64_t V)
{
    uint64_t Root = 0, Bit = 1ULL << 62;

    while (Bit > V)
        Bit >>= 2;
    while (Bit != 0) {
        if (V >= Root + Bit) {
            V -= Root + Bit;
            Root = (Root >> 1) + Bit;
        } else {
            Root >>= 1;
        }
        Bit >>= 2;
    }
    return Root;
}

/* Level at Elapsed ms of Duration, evenly in sqrt(nits); fixed point << 10. */
static uint32_t AdbRampLevel(uint32_t From, uint32_t To, uint64_t Elapsed,
                             uint32_t Duration)
{
    int64_t S0 = (int64_t)AdbIsqrt((uint64_t)From << 20);
    int64_t S1 = (int64_t)AdbIsqrt((uint64_t)To << 20);
    int64_t S = S0 + ((S1 - S0) * (int64_t)Elapsed) / (int64_t)Duration;
    uint64_t N = ((uint64_t)(S * S) + (1ULL << 19)) >> 20;

    if (N < ASI_DISP_BRIGHTNESS_MIN_NITS)
        N = ASI_DISP_BRIGHTNESS_MIN_NITS;
    if (N > ASI_DISP_J414S_MAX_SDR_NITS)
        N = ASI_DISP_J414S_MAX_SDR_NITS;
    return (uint32_t)N;
}

/* A step computed before a newer request or a direct set took the runtime
 * lock is dropped, so a stale level never lands after the newer one. */
static NTSTATUS AdbRampApply(_Inout_ PAPPLE_DISPLAY_DEVICE Device,
                             _In_ uint32_t Nits, _In_ uint32_t Generation,
                             _In_ uint32_t FinalPercent)
{
    NTSTATUS Status;
    BOOLEAN Current;
    KIRQL Irql;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    KeAcquireSpinLock(&g_AdbRamp.Lock, &Irql);
    Current = g_AdbRamp.Generation == Generation;
    KeReleaseSpinLock(&g_AdbRamp.Lock, Irql);
    if (!Current) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_SUCCESS;
    }
    Status = AppleDisplayBrightnessApplyNitsLocked(Device, Nits);
    if (!NT_SUCCESS(Status))
        Device->RuntimeTelemetry.brightness_set_failures++;
    /* The last step of a v1/v2 ramp reports exactly the percent Windows set
     * (nits -> percent can round one off). */
    else if (FinalPercent != ADB_NO_PERCENT)
        Device->DesiredBrightnessPercent = FinalPercent;
    return AppleDisplayBrightnessRecord(Device, Status, FALSE);
}

static BOOLEAN AdbRampReportPercent(_Out_ uint32_t *Percent)
{
    BOOLEAN Have = FALSE;
    KIRQL Irql;

    *Percent = 0u;
    if (InterlockedCompareExchange(&g_AdbRampInit, 2, 2) != 2)
        return FALSE;
    KeAcquireSpinLock(&g_AdbRamp.Lock, &Irql);
    if (g_AdbRamp.Active && g_AdbRamp.ReportPercent != ADB_NO_PERCENT) {
        *Percent = g_AdbRamp.ReportPercent;
        Have = TRUE;
    }
    KeReleaseSpinLock(&g_AdbRamp.Lock, Irql);
    return Have;
}

static VOID AdbRampThread(_In_ PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);

    for (;;) {
        LARGE_INTEGER Timeout;
        PAPPLE_DISPLAY_DEVICE Device;
        uint32_t Nits, Generation, FinalPercent = ADB_NO_PERCENT;
        uint64_t Elapsed;
        BOOLEAN Active;
        KIRQL Irql;

        KeAcquireSpinLock(&g_AdbRamp.Lock, &Irql);
        Active = g_AdbRamp.Active;
        KeReleaseSpinLock(&g_AdbRamp.Lock, Irql);
        Timeout.QuadPart = -(LONGLONG)ADB_RAMP_STEP_MS * 10000LL;
        (VOID)KeWaitForSingleObject(&g_AdbRamp.Wake, Executive, KernelMode,
                                    FALSE, Active ? &Timeout : NULL);
        if (InterlockedCompareExchange(&g_AdbRamp.Stop, 0, 0) != 0)
            break;

        KeAcquireSpinLock(&g_AdbRamp.Lock, &Irql);
        if (!g_AdbRamp.Active || g_AdbRamp.Device == NULL) {
            KeReleaseSpinLock(&g_AdbRamp.Lock, Irql);
            continue;
        }
        Device = g_AdbRamp.Device;
        Elapsed = AdbNowMs() - g_AdbRamp.StartMs;
        if (Elapsed >= g_AdbRamp.DurationMs) {
            Nits = g_AdbRamp.ToNits;
            FinalPercent = g_AdbRamp.ReportPercent;
            g_AdbRamp.Active = FALSE;
        } else {
            Nits = AdbRampLevel(g_AdbRamp.FromNits, g_AdbRamp.ToNits,
                                Elapsed, g_AdbRamp.DurationMs);
        }
        Generation = g_AdbRamp.Generation;
        KeReleaseSpinLock(&g_AdbRamp.Lock, Irql);

        if (!NT_SUCCESS(AdbRampApply(Device, Nits, Generation, FinalPercent))) {
            KeAcquireSpinLock(&g_AdbRamp.Lock, &Irql);
            if (g_AdbRamp.Generation == Generation)
                g_AdbRamp.Active = FALSE;
            KeReleaseSpinLock(&g_AdbRamp.Lock, Irql);
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID AdbRampCancel(VOID)
{
    KIRQL Irql;

    if (InterlockedCompareExchange(&g_AdbRampInit, 2, 2) != 2)
        return;
    KeAcquireSpinLock(&g_AdbRamp.Lock, &Irql);
    g_AdbRamp.Active = FALSE;
    g_AdbRamp.Generation++;
    KeReleaseSpinLock(&g_AdbRamp.Lock, Irql);
}

/* TRUE when the level was handed to the ramp; FALSE = apply it directly. */
static BOOLEAN AdbRampRequest(_Inout_ PAPPLE_DISPLAY_DEVICE Device,
                              _In_ uint32_t Target, _In_ uint32_t TransitionMs,
                              _In_ uint32_t ReportPercent)
{
    uint32_t Current = Device->DesiredBrightnessNits;
    uint32_t Diff;
    KIRQL Irql;

    if (!AdbRampEnsureInit())
        return FALSE;
    /* Same readiness as AppleDisplayBrightnessApplyNitsLocked, so a ramp is
     * only started where its steps can land; otherwise the direct call reports
     * the failure to Windows as before. */
    if (!Device->Started || Device->ScanoutQuiescing ||
        (!Device->DcpTakeoverActive && !APPLE_DISPLAY_DIRECT_BRIGHTNESS()) ||
        !Device->BrightnessInterfaceEnabled ||
        Current < ASI_DISP_BRIGHTNESS_MIN_NITS)
        return FALSE;
    Diff = Current > Target ? Current - Target : Target - Current;
    if (Diff < 2u)
        return FALSE;

    ExAcquireFastMutex(&g_AdbRamp.Control);
    if (g_AdbRamp.Thread == NULL) {
        HANDLE Handle;
        OBJECT_ATTRIBUTES Attributes;
        NTSTATUS Status;

        InitializeObjectAttributes(&Attributes, NULL, OBJ_KERNEL_HANDLE, NULL,
                                   NULL);
        InterlockedExchange(&g_AdbRamp.Stop, 0);
        Status = PsCreateSystemThread(&Handle, THREAD_ALL_ACCESS, &Attributes,
                                      NULL, NULL, AdbRampThread, NULL);
        if (NT_SUCCESS(Status)) {
            Status = ObReferenceObjectByHandle(Handle, THREAD_ALL_ACCESS,
                                               *PsThreadType, KernelMode,
                                               (PVOID *)&g_AdbRamp.Thread,
                                               NULL);
            ZwClose(Handle);
            if (!NT_SUCCESS(Status)) {
                /* Cannot wait for it later: stop it now and fall back. */
                g_AdbRamp.Thread = NULL;
                InterlockedExchange(&g_AdbRamp.Stop, 1);
                KeSetEvent(&g_AdbRamp.Wake, IO_NO_INCREMENT, FALSE);
            }
        }
        if (g_AdbRamp.Thread == NULL) {
            ExReleaseFastMutex(&g_AdbRamp.Control);
            return FALSE;
        }
    }
    KeAcquireSpinLock(&g_AdbRamp.Lock, &Irql);
    g_AdbRamp.Device = Device;
    g_AdbRamp.FromNits = Current;
    g_AdbRamp.ToNits = Target;
    g_AdbRamp.StartMs = AdbNowMs();
    g_AdbRamp.DurationMs = TransitionMs == 0u ? ADB_RAMP_DEFAULT_MS
                         : TransitionMs > ADB_RAMP_MAX_MS ? ADB_RAMP_MAX_MS
                         : TransitionMs;
    g_AdbRamp.ReportPercent = ReportPercent;
    g_AdbRamp.Generation++;
    g_AdbRamp.Active = TRUE;
    KeReleaseSpinLock(&g_AdbRamp.Lock, Irql);
    KeSetEvent(&g_AdbRamp.Wake, IO_NO_INCREMENT, FALSE);
    ExReleaseFastMutex(&g_AdbRamp.Control);
    return TRUE;
}

/* PASSIVE_LEVEL, no AppleDisplay lock held. */
VOID AppleDisplayBrightnessRampShutdown(VOID)
{
    if (InterlockedCompareExchange(&g_AdbRampInit, 2, 2) != 2)
        return;
    ExAcquireFastMutex(&g_AdbRamp.Control);
    AdbRampCancel();
    if (g_AdbRamp.Thread != NULL) {
        InterlockedExchange(&g_AdbRamp.Stop, 1);
        KeSetEvent(&g_AdbRamp.Wake, IO_NO_INCREMENT, FALSE);
        (VOID)KeWaitForSingleObject(g_AdbRamp.Thread, Executive, KernelMode,
                                    FALSE, NULL);
        ObDereferenceObject(g_AdbRamp.Thread);
        g_AdbRamp.Thread = NULL;
    }
    g_AdbRamp.Device = NULL;
    ExReleaseFastMutex(&g_AdbRamp.Control);
}

NTSTATUS AppleDisplaySetBrightness3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _In_ PDXGK_BRIGHTNESS_SET_IN pIn)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    uint32_t Nits;
    NTSTATUS Status;

    AGXW_DISPLAY_UNUSED_CHILD(ChildUid);
    if (Device == NULL || pIn == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Round to the nearest nit; the DAC has no finer resolution and truncating
     * would make the slider drift down one nit per adjustment. */
    Nits = (uint32_t)((pIn->BrightnessMillinits + 500u) / 1000u);
    if (Nits < ASI_DISP_BRIGHTNESS_MIN_NITS)
        Nits = ASI_DISP_BRIGHTNESS_MIN_NITS;
    if (Nits > ASI_DISP_J414S_MAX_SDR_NITS)
        Nits = ASI_DISP_J414S_MAX_SDR_NITS;

    if (AdbRampRequest(Device, Nits, pIn->TransitionTimeMs, ADB_NO_PERCENT)) {
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Device->RuntimeTelemetry.brightness_set_calls++;
        return AppleDisplayBrightnessRecord(Device, STATUS_SUCCESS, TRUE);
    }
    AdbRampCancel();
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.brightness_set_calls++;
    Status = AppleDisplayBrightnessApplyNitsLocked(Device, Nits);
    if (!NT_SUCCESS(Status))
        Device->RuntimeTelemetry.brightness_set_failures++;
    return AppleDisplayBrightnessRecord(Device, Status, TRUE);
}

NTSTATUS AppleDisplayGetBrightness3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _Out_ PDXGK_BRIGHTNESS_GET_OUT pOut)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    NTSTATUS Status;

    AGXW_DISPLAY_UNUSED_CHILD(ChildUid);
    if (Device == NULL || pOut == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(pOut, sizeof(*pOut));
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.brightness_get_calls++;
    /* Same rule as the v1/v2 getter: a read never fails.  No ramp engine, so
     * the applied level is always the target. */
    pOut->CurrentBrightnessMillinits = Device->AppliedBrightnessNits * 1000u;
    pOut->TargetBrightnessMillinits = Device->DesiredBrightnessNits * 1000u;
    Status = STATUS_SUCCESS;
    return AppleDisplayBrightnessRecord(Device, Status, FALSE);
}

NTSTATUS AppleDisplayGetNitRanges(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _Out_ PDXGK_BRIGHTNESS_GET_NIT_RANGES_OUT pOut)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    AGXW_DISPLAY_UNUSED_CHILD(ChildUid);
    if (Device == NULL || pOut == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(pOut, sizeof(*pOut));
    /* One continuous SDR range in 1-nit steps.  A second, brighter range would
     * be how HDR headroom is declared once the panel is driven above SDR. */
    pOut->NormalRangeCount = 1u;
    pOut->RangeCount = 1u;
    pOut->PreferredMaximumBrightness =
        ASI_DISP_J414S_MAX_SDR_NITS * 1000u;
    pOut->SupportedRanges[0].MinimumLevelMillinit =
        ASI_DISP_BRIGHTNESS_MIN_NITS * 1000u;
    pOut->SupportedRanges[0].MaximumLevelMillinit =
        ASI_DISP_J414S_MAX_SDR_NITS * 1000u;
    pOut->SupportedRanges[0].StepSizeMillinit = 1000u;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayQueryScanoutCaps(
    _In_ PVOID Context, _Out_ struct apple_display_scanout_caps *OutCaps)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device == NULL || OutCaps == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        Device->FrameBuffer.base == NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(OutCaps, sizeof(*OutCaps));
    OutCaps->version = APPLE_DISPLAY_GPU_INTERFACE_VERSION_1;
    OutCaps->width = Device->FrameBuffer.width;
    OutCaps->height = Device->FrameBuffer.height;
    OutCaps->stride = Device->FrameBuffer.stride;
    OutCaps->format = APPLE_DISPLAY_FMT_BGRA8888;
    OutCaps->scanout_physical =
        (uint64_t)Device->PostDisplayInfo.PhysicAddress.QuadPart;
    OutCaps->scanout_size = (uint64_t)Device->FrameBufferLength;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return STATUS_SUCCESS;
}

static PAPPLE_DISPLAY_SCANOUT AppleDisplayFindScanoutLocked(
    _In_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ APPLE_DISPLAY_SCANOUT_HANDLE Handle)
{
    PLIST_ENTRY Entry;

    for (Entry = Device->ScanoutList.Flink;
         Entry != &Device->ScanoutList; Entry = Entry->Flink) {
        PAPPLE_DISPLAY_SCANOUT Scanout = CONTAINING_RECORD(
            Entry, APPLE_DISPLAY_SCANOUT, ListEntry);

        if ((PVOID)Scanout == Handle) {
            return Scanout;
        }
    }
    return NULL;
}

static NTSTATUS AppleDisplayQueryScanoutCapsV2(
    _In_ PVOID Context, _Out_ struct apple_display_scanout_caps_v2 *OutCaps)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device == NULL || OutCaps == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        Device->FrameBuffer.base == NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(OutCaps, sizeof(*OutCaps));
    OutCaps->version = APPLE_DISPLAY_GPU_INTERFACE_VERSION_2;
    OutCaps->width = Device->FrameBuffer.width;
    OutCaps->height = Device->FrameBuffer.height;
    OutCaps->stride = Device->FrameBuffer.stride;
    OutCaps->format = APPLE_DISPLAY_FMT_BGRA8888;
    OutCaps->dart_page_size = NTASI_DART_PAGE_SIZE;
    OutCaps->supports_surface_switch =
        Device->DcpTakeoverActive &&
        Device->Committed && Device->SourceVisible &&
        Device->DcpPlatform.Rtkit.IbootReady &&
        Device->DcpPlatform.Rtkit.PanelPowered &&
        !AppleDisplayRtkitPlatformHasCrashed(
            &Device->DcpPlatform.Rtkit) ? 1u : 0u;
    /* Polling SET_SURFACE acceptance is not a display-complete event. */
    OutCaps->supports_present_completion = 0;
    OutCaps->supports_vsync = 0;
    OutCaps->requires_quiesce_for_retirement = 1;
    OutCaps->dva_window_base =
        Device->DcpPlatform.DcpDart.Runtime.iova_base != 0u
            ? Device->DcpPlatform.DcpDart.Runtime.iova_base
            : APPLE_DISPLAY_DART_IOVA_BASE;
    OutCaps->dva_window_size = APPLE_DISPLAY_DART_IOVA_LENGTH;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayMapScanoutCommon(
    _In_ PVOID Context,
    _In_reads_(PageCount) const uint64_t *PhysicalPageAddresses,
    _In_ uint32_t PageCount, _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint32_t Stride, _In_ uint32_t Format,
    _Out_ APPLE_DISPLAY_SCANOUT_HANDLE *OutHandle,
    _Out_ uint64_t *OutDva, _In_ BOOLEAN TrackV3)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    PAPPLE_DISPLAY_SCANOUT Scanout;
    uint64_t *Pages;
    uint64_t SurfaceLength;
    uint64_t RequiredPages;
    SIZE_T PagesBytes;
    uint32_t Index;
    int CoreStatus;
    NTSTATUS Status;

    if (Device == NULL || PhysicalPageAddresses == NULL || PageCount == 0 ||
        OutHandle == NULL || OutDva == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutHandle = NULL;
    *OutDva = 0;
    if ((SIZE_T)PageCount > MAXULONG_PTR / sizeof(*Pages)) {
        return STATUS_INTEGER_OVERFLOW;
    }
    PagesBytes = (SIZE_T)PageCount * sizeof(*Pages);
    Pages = ExAllocatePool2(POOL_FLAG_NON_PAGED, PagesBytes,
                            APPLE_DISPLAY_SCANOUT_POOL_TAG);
    Scanout = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Scanout),
                              APPLE_DISPLAY_SCANOUT_POOL_TAG);
    if (Pages == NULL || Scanout == NULL) {
        if (Pages != NULL) {
            ExFreePoolWithTag(Pages, APPLE_DISPLAY_SCANOUT_POOL_TAG);
        }
        if (Scanout != NULL) {
            ExFreePoolWithTag(Scanout, APPLE_DISPLAY_SCANOUT_POOL_TAG);
        }
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Scanout, sizeof(*Scanout));
    __try {
        RtlCopyMemory(Pages, PhysicalPageAddresses, PagesBytes);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ExFreePoolWithTag(Pages, APPLE_DISPLAY_SCANOUT_POOL_TAG);
        ExFreePoolWithTag(Scanout, APPLE_DISPLAY_SCANOUT_POOL_TAG);
        return GetExceptionCode();
    }
    for (Index = 0; Index < PageCount; Index++) {
        if (Pages[Index] == 0 ||
            (Pages[Index] & (NTASI_DART_PAGE_SIZE - 1u)) != 0) {
            ExFreePoolWithTag(Pages, APPLE_DISPLAY_SCANOUT_POOL_TAG);
            ExFreePoolWithTag(Scanout, APPLE_DISPLAY_SCANOUT_POOL_TAG);
            return STATUS_DATATYPE_MISALIGNMENT;
        }
    }

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.IbootReady) {
        Status = STATUS_DEVICE_NOT_READY;
        goto MapExit;
    }
    if (AppleDisplayRtkitPlatformHasCrashed(
            &Device->DcpPlatform.Rtkit)) {
        Status = STATUS_DEVICE_HARDWARE_ERROR;
        goto MapExit;
    }
    if (Format != APPLE_DISPLAY_FMT_BGRA8888 ||
        Width != Device->FrameBuffer.width ||
        Height != Device->FrameBuffer.height ||
        Stride != Device->FrameBuffer.stride ||
        (uint64_t)Width * 4u != Stride) {
        Status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
        goto MapExit;
    }
    SurfaceLength = (uint64_t)Stride * Height;
    RequiredPages =
        (SurfaceLength + NTASI_DART_PAGE_SIZE - 1u) /
        NTASI_DART_PAGE_SIZE;
    if (RequiredPages != PageCount) {
        Status = STATUS_INVALID_BUFFER_SIZE;
        goto MapExit;
    }
    CoreStatus = asi_disp_scanout_map(
        &Device->DcpPlatform.DcpDart.Runtime,
        &Device->DcpPlatform.ScanoutDart.Runtime, Pages, PageCount,
        &Scanout->Mapping);
    if (CoreStatus == ASI_DISP_SCANOUT_MAP_OK) {
        if (TrackV3 && asi_disp_swap_surface_track(
                           &Device->DcpPlatform.Rtkit.Swap,
                           (uint64_t)(ULONG_PTR)Scanout) !=
                           ASI_DISP_SWAP_OK) {
            CoreStatus = asi_disp_scanout_unmap(
                &Device->DcpPlatform.DcpDart.Runtime,
                &Device->DcpPlatform.ScanoutDart.Runtime,
                &Scanout->Mapping);
            if (CoreStatus != ASI_DISP_SCANOUT_MAP_OK &&
                (Scanout->Mapping.dcp_owned != 0 ||
                 Scanout->Mapping.disp_owned != 0)) {
                /* The swap table was full, but a failed DART invalidate still
                 * owns this mapping. Return a cleanup-only handle so the GPU
                 * owner cannot recycle its pages before Unmap retries. */
                InsertTailList(&Device->ScanoutList, &Scanout->ListEntry);
                Scanout->CleanupOnly = TRUE;
                *OutHandle = Scanout;
                *OutDva = Scanout->Mapping.iova;
                Scanout = NULL;
                Status = STATUS_DEVICE_BUSY;
                goto MapExit;
            }
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto MapExit;
        }
        Scanout->Width = Width;
        Scanout->Height = Height;
        Scanout->Stride = Stride;
        Scanout->Format = Format;
        Scanout->V3Tracked = TrackV3;
        InsertTailList(&Device->ScanoutList, &Scanout->ListEntry);
        *OutHandle = Scanout;
        *OutDva = Scanout->Mapping.iova;
        Scanout = NULL;
        Status = STATUS_SUCCESS;
    } else if (Scanout->Mapping.dcp_owned != 0 ||
               Scanout->Mapping.disp_owned != 0) {
        /* A TLB invalidation failure means ownership remains real even though
         * the surface is not presentable. Return a cleanup-only handle. */
        InsertTailList(&Device->ScanoutList, &Scanout->ListEntry);
        Scanout->CleanupOnly = TRUE;
        *OutHandle = Scanout;
        *OutDva = Scanout->Mapping.iova;
        Scanout = NULL;
        Status = STATUS_DEVICE_BUSY;
    } else if (CoreStatus == ASI_DISP_SCANOUT_MAP_ERR_CAPACITY) {
        Status = STATUS_INSUFFICIENT_RESOURCES;
    } else if (CoreStatus == ASI_DISP_SCANOUT_MAP_ERR_ARGUMENT) {
        Status = STATUS_INVALID_PARAMETER;
    } else {
        Status = STATUS_DEVICE_HARDWARE_ERROR;
    }

MapExit:
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    ExFreePoolWithTag(Pages, APPLE_DISPLAY_SCANOUT_POOL_TAG);
    if (Scanout != NULL) {
        ExFreePoolWithTag(Scanout, APPLE_DISPLAY_SCANOUT_POOL_TAG);
    }
    return Status;
}

static NTSTATUS AppleDisplayMapScanout(
    _In_ PVOID Context,
    _In_reads_(PageCount) const uint64_t *PhysicalPageAddresses,
    _In_ uint32_t PageCount, _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint32_t Stride, _In_ uint32_t Format,
    _Out_ APPLE_DISPLAY_SCANOUT_HANDLE *OutHandle,
    _Out_ uint64_t *OutDva)
{
    return AppleDisplayMapScanoutCommon(
        Context, PhysicalPageAddresses, PageCount, Width, Height, Stride,
        Format, OutHandle, OutDva, FALSE);
}

static NTSTATUS AppleDisplayMapScanoutV3(
    _In_ PVOID Context,
    _In_reads_(PageCount) const uint64_t *PhysicalPageAddresses,
    _In_ uint32_t PageCount, _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint32_t Stride, _In_ uint32_t Format,
    _Out_ APPLE_DISPLAY_SCANOUT_HANDLE *OutHandle,
    _Out_ uint64_t *OutDva)
{
#if APPLE_DISPLAY_DIRECT_SESSION
    if (Context != NULL && AppleDisplayDirectScanoutSelected())
        return AppleDisplayDirectScanoutMap(PhysicalPageAddresses, PageCount, Width, Height, Stride, Format, OutHandle, OutDva);
#endif

    return AppleDisplayMapScanoutCommon(
        Context, PhysicalPageAddresses, PageCount, Width, Height, Stride,
        Format, OutHandle, OutDva, TRUE);
}

static NTSTATUS AppleDisplayPresentScanout(
    _In_ PVOID Context, _In_opt_ APPLE_DISPLAY_SCANOUT_HANDLE Handle)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    PAPPLE_DISPLAY_SCANOUT Scanout = NULL;
    uint64_t Dva;
    uint32_t Stride;
    uint32_t Width;
    uint32_t Height;
    NTSTATUS Status;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.IbootReady) {
        Status = STATUS_DEVICE_NOT_READY;
        goto PresentExit;
    }
    if (AppleDisplayRtkitPlatformHasCrashed(
            &Device->DcpPlatform.Rtkit)) {
        Status = STATUS_DEVICE_HARDWARE_ERROR;
        goto PresentExit;
    }
    /* A hidden source reports OCCLUDED, not NOT_READY.
     *
     * Both refuse the present, but they mean different things to the caller
     * and only one of them is true here. NOT_READY says the device cannot
     * present; OCCLUDED says the present had nowhere visible to land, which is
     * exactly the case when Windows has hidden the source for a taskbar
     * flyout. The miniport retires an occluded flip immediately, so dxgkrnl
     * gets its completion and moves on instead of stalling -- that stall is
     * the frozen desktop, and it is why Search never rendered: it holds the
     * source hidden for as long as it is open.
     *
     * 0.1.757 tried to fix the same stall by returning SUCCESS, which strands
     * the caller on a swap id that never completes and TDRs the adapter. This
     * invents no swap: it names the real outcome and lets the miniport retire
     * the flip without one. */
    if (Handle != NULL && !Device->Committed) {
        Status = STATUS_DEVICE_NOT_READY;
        goto PresentExit;
    }
    if (Handle != NULL && !Device->SourceVisible) {
        Device->FullscreenPresentPending = TRUE;
        Status = STATUS_GRAPHICS_PRESENT_OCCLUDED;
        goto PresentExit;
    }
    if (Handle == NULL) {
        if (!Device->DcpPlatform.InheritedFramebufferReady) {
            Status = STATUS_DEVICE_NOT_READY;
            goto PresentExit;
        }
        /* A NULL scanout is a physical plane-off request from the unified
         * miniport.  DCP has no independent blanking plane, so publishing the
         * inherited DVA without clearing it would expose stale boot/desktop
         * pixels while dxgkrnl is told the plane is disabled. */
        Status = AppleDisplayBlackInheritedFrameBuffer(Device);
        if (!NT_SUCCESS(Status)) {
            goto PresentExit;
        }
        Dva = Device->DcpPlatform.InheritedFramebufferDva;
        Stride = Device->FrameBuffer.stride;
        Width = Device->FrameBuffer.width;
        Height = Device->FrameBuffer.height;
    } else {
        Scanout = AppleDisplayFindScanoutLocked(Device, Handle);
        if (Scanout == NULL) {
            Status = STATUS_INVALID_HANDLE;
            goto PresentExit;
        }
        if (!Scanout->Mapping.ready || Scanout->Mapping.release_pending ||
            Scanout->Format != APPLE_DISPLAY_FMT_BGRA8888) {
            Status = STATUS_INVALID_DEVICE_STATE;
            goto PresentExit;
        }
        Dva = Scanout->Mapping.iova;
        Stride = Scanout->Stride;
        Width = Scanout->Width;
        Height = Scanout->Height;
    }
    /* Claim this epoch before the command reaches DCP. A lost SET_SURFACE or
     * A408 reply is ambiguous: firmware may already scan the attempted pages,
     * so Unmap must retain them until the panel-off retirement barrier. */
    if (Scanout != NULL &&
        asi_disp_scanout_state_claim(
            &Device->ScanoutState, &Scanout->LastPresentedEpoch) !=
            ASI_DISP_SCANOUT_STATE_OK) {
        Status = STATUS_INVALID_DEVICE_STATE;
        goto PresentExit;
    }
    Status = AppleDisplayRtkitPlatformPublishSurface(
        &Device->DcpPlatform.Rtkit, Dva, Stride, Width, Height);
    if (Device->DcpPlatform.Rtkit.IomfbClientOpen)
        AppleDisplayQueueRingWorkerLocked(Device);
    if (NT_SUCCESS(Status)) {
        AppleDisplayBrightnessRecordAcceptedLocked(Device);
        if (Scanout == NULL) {
            asi_disp_scanout_state_restore_inherited(
                &Device->ScanoutState);
        } else {
            (void)asi_disp_scanout_state_activate(
                &Device->ScanoutState, Scanout,
                &Scanout->LastPresentedEpoch);
        }
    }

PresentExit:
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayDrainPresentCallbacks(Device);
    return Status;
}

/* Start holds DcpRuntimeLock. Prove completion on the inherited buffer
 * before selecting the Windows timing or admitting external surfaces.
 * The polling pump owns the mailbox until the miniport arms the ISR. */
NTSTATUS AppleDisplayProbeSwapCompletionLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    uint32_t SwapId = 0;
    NTSTATUS Status;

    if (!Device->DcpTakeoverActive || Device->ScanoutQuiescing ||
        !Device->DcpPlatform.InheritedFramebufferReady ||
        !Device->DcpPlatform.Rtkit.IomfbClientOpen ||
        !Device->DcpPlatform.Rtkit.DcpepReady)
        return STATUS_DEVICE_NOT_READY;
    Status = AppleDisplayRtkitPlatformPublishProbeSurfaceV3(
        &Device->DcpPlatform.Rtkit,
        Device->DcpPlatform.InheritedFramebufferDva,
        Device->FrameBuffer.stride, Device->FrameBuffer.width,
        Device->FrameBuffer.height, 0u, &SwapId);
    if (!NT_SUCCESS(Status))
        return Status;
    if (asi_disp_swap_presents_closed(&Device->DcpPlatform.Rtkit.Swap) ||
        AppleDisplayRtkitPlatformHasCrashed(&Device->DcpPlatform.Rtkit))
        return STATUS_DEVICE_PROTOCOL_ERROR;
    asi_disp_swap_set_completion_source(&Device->DcpPlatform.Rtkit.Swap, true);
    Device->D589CompletionProven = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayQueryScanoutCapsV3(
    _In_ PVOID Context, _Out_ struct apple_display_scanout_caps_v3 *OutCaps)
{
#if APPLE_DISPLAY_DIRECT_SESSION
    if (Context != NULL && AppleDisplayDirectScanoutSelected())
        return AppleDisplayDirectScanoutCaps(OutCaps);
#endif

    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    bool HasCompletion;
    enum asi_disp_swap_retirement Retirement;
    uint32_t CompletionSource;

    if (Device == NULL || OutCaps == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        Device->FrameBuffer.base == NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(OutCaps, sizeof(*OutCaps));
    asi_disp_swap_caps(&Device->DcpPlatform.Rtkit.Swap, &HasCompletion,
                       &Retirement);
    /*
     * DCPEP readiness proves that synchronous A407/A408 calls work; it does
     * not prove that D589 is deliverable. The swap tracker remains disabled
     * until the exact current-epoch probe completes, and this publication
     * independently rechecks the route and proof so those facts cannot drift.
     *
     * What changed: this gate used to require an interrupt-backed source,
     * because .296/.297 measured A408 switching the physical surface while no
     * D589 was ever observed -- and promising exact retirement without a
     * delivered completion strands a SetAddress generation until
     * VIDEO_TDR_FAILURE.  That reasoning is still exactly right.  But it
     * conflated the promise with its delivery mechanism, and made the flip
     * path unreachable in a way that could not be falsified: the driver would
     * not submit a swap without proven completion, and could not prove
     * completion without submitting one.  0.1.316 broke that circle by
     * probing once at start, and measured submitted=1 completed=0 -- which
     * turned out to be a malformed A408 (the startup-clear surface mask on
     * every swap, primary in the documented-unusable slot 0), not an
     * undeliverable D589.
     *
     * So gate on the measurement instead of the mechanism.  An interrupt is
     * the better carrier and stays preferred; a polled D589 proves precisely
     * the same retirement, with a bounded deadline so a firmware that stops
     * completing degrades to a timeout rather than a hang.  With neither, the
     * coherent NONE+QUIESCE_BARRIER contract is unchanged: GPU rendering stays
     * native and only the final display transfer is a CPU copy.
     */
    if (Device->DcpPlatform.Rtkit.DcpepReady &&
        Device->DcpPlatform.Rtkit.IomfbClientOpen) {
        /* This is the route PublishSurfaceTransaction will use. A live DCPEP
         * client without proof of its exact D589 completion cannot fall back
         * to iBoot, because the probe may have closed the shared swap epoch.
         * Report no direct path and let the GPU use its CPU-copy fallback. */
        if (Device->D589CompletionProven &&
            Device->DcpPlatform.InterruptsReady &&
            !Device->DcpPlatform.PollingOnly) {
            CompletionSource = APPLE_DISPLAY_COMPLETION_DCPEP_D589;
        } else if (Device->D589CompletionProven) {
            CompletionSource = APPLE_DISPLAY_COMPLETION_DCPEP_POLLED;
        } else {
            CompletionSource = APPLE_DISPLAY_COMPLETION_NONE;
            HasCompletion = false;
            Retirement = ASI_DISP_SWAP_RETIREMENT_QUIESCE;
        }
    } else if (Device->DcpTakeoverActive &&
               !Device->ScanoutQuiescing &&
               Device->DcpPlatform.Rtkit.IbootReady &&
               Device->DcpPlatform.Rtkit.PanelPowered &&
               HasCompletion) {
        /* Pure iBoot endpoint 0x23 takeover retires surfaces via pipelined
         * synchronous SET_SURFACE acknowledgements. */
        CompletionSource = APPLE_DISPLAY_COMPLETION_IBOOT_SYNC;
    } else {
        CompletionSource = APPLE_DISPLAY_COMPLETION_NONE;
        HasCompletion = false;
        Retirement = ASI_DISP_SWAP_RETIREMENT_QUIESCE;
    }
    if (!HasCompletion) {
        /* The pair is derived together and may never drift apart. */
        CompletionSource = APPLE_DISPLAY_COMPLETION_NONE;
        Retirement = ASI_DISP_SWAP_RETIREMENT_QUIESCE;
    }
    OutCaps->version = APPLE_DISPLAY_GPU_INTERFACE_VERSION_3;
    OutCaps->width = Device->FrameBuffer.width;
    OutCaps->height = Device->FrameBuffer.height;
    OutCaps->stride = Device->FrameBuffer.stride;
    OutCaps->format = APPLE_DISPLAY_FMT_BGRA8888;
    OutCaps->dart_page_size = NTASI_DART_PAGE_SIZE;
    OutCaps->supports_surface_switch =
        HasCompletion && !asi_disp_swap_presents_closed(
                             &Device->DcpPlatform.Rtkit.Swap) &&
        Device->DcpTakeoverActive && !Device->ScanoutQuiescing &&
        Device->Committed && Device->SourceVisible &&
        Device->DcpPlatform.Rtkit.IbootReady &&
        Device->DcpPlatform.Rtkit.PanelPowered &&
        !AppleDisplayRtkitPlatformHasCrashed(&Device->DcpPlatform.Rtkit)
            ? 1u
            : 0u;
    OutCaps->completion_source = CompletionSource;
    OutCaps->retirement_model =
        Retirement == ASI_DISP_SWAP_RETIREMENT_EXACT
            ? APPLE_DISPLAY_RETIREMENT_EXACT_SWAP
            : APPLE_DISPLAY_RETIREMENT_QUIESCE_BARRIER;
    OutCaps->supports_vsync = 0;
    OutCaps->completion_max_irql = DISPATCH_LEVEL;
    /* The first consumer must keep one returned-but-uncompleted present in
     * flight. SwapCore tolerates the transient current A408 reservation so it
     * can safely drain the prior D589 reentrantly. */
    OutCaps->max_outstanding_presents = 1;
    OutCaps->frame_period_ns =
        Device->DcpPlatform.Rtkit.Swap.frame_period_ns;
    OutCaps->dva_window_base =
        Device->DcpPlatform.DcpDart.Runtime.iova_base != 0u
            ? Device->DcpPlatform.DcpDart.Runtime.iova_base
            : APPLE_DISPLAY_DART_IOVA_BASE;
    OutCaps->dva_window_size = APPLE_DISPLAY_DART_IOVA_LENGTH;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayPresentScanoutV3(
    _In_ PVOID Context, _In_opt_ APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    _Out_ uint32_t *OutSwapId)
{
#if APPLE_DISPLAY_DIRECT_SESSION
    if (Context != NULL && AppleDisplayDirectScanoutSelected())
        return AppleDisplayDirectScanoutPresent(Handle, OutSwapId);
#endif

    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    PAPPLE_DISPLAY_SCANOUT Scanout = NULL;
    uint64_t Dva;
    uint64_t SurfaceToken;
    uint32_t Stride;
    uint32_t Width;
    uint32_t Height;
    NTSTATUS Status;

    if (Device == NULL || OutSwapId == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutSwapId = 0;
    /* Bracket the two segments that are NOT the DCPEP round trips.
     *
     * PresentScanout is 40.74 ms mean; swap_start and the A408 swap_submit
     * account for 24.51 ms of it, leaving 16.22 ms unexplained -- almost
     * exactly one 16.7 ms frame, so it is not noise. The only two candidates
     * either side of the RPCs are the runtime mutex, if something else holds
     * it, and the callback drain after the release. Measuring both is the only
     * way to know which, and guessing at this present has already cost boots. */
    {
        LONG64 lock_start = KeQueryPerformanceCounter(NULL).QuadPart;

        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayAccountSwapPhase(
            &AppleDisplayPresentLockTicks, &AppleDisplayPresentLockCount,
            &AppleDisplayPresentLockMax, lock_start);
    }
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.IbootReady) {
        Status = STATUS_DEVICE_NOT_READY;
        goto PresentV3Exit;
    }
    if (AppleDisplayRtkitPlatformHasCrashed(&Device->DcpPlatform.Rtkit)) {
        Status = STATUS_DEVICE_HARDWARE_ERROR;
        goto PresentV3Exit;
    }
    /* Child D3 deliberately leaves takeover, iBoot, the committed VidPN and
     * the mapped v3 surface intact.  Distinguish that lawful ordering window
     * from a corrupt surface: the GPU owner must retain this exact present
     * until the child D0 notification restores inherited scanout, then retry
     * it.  The powered path still runs the complete platform validator below;
     * this gate never wakes the panel against Windows' power policy. */
    if (!Device->DcpPlatform.Rtkit.PanelPowered) {
        Status = STATUS_GRAPHICS_PRESENT_OCCLUDED;
        goto PresentV3Exit;
    }
    /* A hidden source reports OCCLUDED, not NOT_READY.
     *
     * Both refuse the present, but they mean different things to the caller
     * and only one of them is true here. NOT_READY says the device cannot
     * present; OCCLUDED says the present had nowhere visible to land, which is
     * exactly the case when Windows has hidden the source for a taskbar
     * flyout. The miniport retires an occluded flip immediately, so dxgkrnl
     * gets its completion and moves on instead of stalling -- that stall is
     * the frozen desktop, and it is why Search never rendered: it holds the
     * source hidden for as long as it is open.
     *
     * 0.1.757 tried to fix the same stall by returning SUCCESS, which strands
     * the caller on a swap id that never completes and TDRs the adapter. This
     * invents no swap: it names the real outcome and lets the miniport retire
     * the flip without one. */
    if (Handle != NULL && !Device->Committed) {
        Status = STATUS_DEVICE_NOT_READY;
        goto PresentV3Exit;
    }
    if (Handle != NULL && !Device->SourceVisible) {
        Device->FullscreenPresentPending = TRUE;
        Status = STATUS_GRAPHICS_PRESENT_OCCLUDED;
        goto PresentV3Exit;
    }
    if (Handle == NULL) {
        if (!Device->DcpPlatform.InheritedFramebufferReady) {
            Status = STATUS_DEVICE_NOT_READY;
            goto PresentV3Exit;
        }
        /* NULL is the unified driver's plane-off token.  Clear the retained
         * framebuffer before token 0 is submitted so the physical latch and
         * the later MPO disabled completion describe the same black output. */
        Status = AppleDisplayBlackInheritedFrameBuffer(Device);
        if (!NT_SUCCESS(Status)) {
            goto PresentV3Exit;
        }
        Dva = Device->DcpPlatform.InheritedFramebufferDva;
        Stride = Device->FrameBuffer.stride;
        Width = Device->FrameBuffer.width;
        Height = Device->FrameBuffer.height;
        SurfaceToken = 0;
    } else {
        Scanout = AppleDisplayFindScanoutLocked(Device, Handle);
        if (Scanout == NULL) {
            Status = STATUS_INVALID_HANDLE;
            goto PresentV3Exit;
        }
        if (!Scanout->V3Tracked || !Scanout->Mapping.ready ||
            Scanout->Mapping.release_pending ||
            Scanout->Format != APPLE_DISPLAY_FMT_BGRA8888) {
            Status = STATUS_INVALID_DEVICE_STATE;
            goto PresentV3Exit;
        }
        Dva = Scanout->Mapping.iova;
        Stride = Scanout->Stride;
        Width = Scanout->Width;
        Height = Scanout->Height;
        SurfaceToken = (uint64_t)(ULONG_PTR)Scanout;
    }
    {
        uint64_t StagedCursorGen = 0u;

        AppleDisplayFoldCursorForPrimarySwapLocked(Device, &StagedCursorGen);
        Status = AppleDisplayRtkitPlatformPublishSurfaceV3(
            &Device->DcpPlatform.Rtkit, Dva, Stride, Width, Height,
            SurfaceToken, OutSwapId);
        if (NT_SUCCESS(Status))
            AppleDisplayNotePrimaryPresent(KeQueryInterruptTime());
        AppleDisplayCommitFoldedCursorLocked(
            Device, StagedCursorGen, NT_SUCCESS(Status) ? TRUE : FALSE);
    }
    if (Device->DcpPlatform.Rtkit.IomfbClientOpen)
        AppleDisplayQueueRingWorkerLocked(Device);
    if (NT_SUCCESS(Status))
        AppleDisplayBrightnessRecordAcceptedLocked(Device);

PresentV3Exit:
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    {
        LONG64 drain_start = KeQueryPerformanceCounter(NULL).QuadPart;

        AppleDisplayDrainPresentCallbacks(Device);
        AppleDisplayAccountSwapPhase(
            &AppleDisplayPresentDrainTicks, &AppleDisplayPresentDrainCount,
            &AppleDisplayPresentDrainMax, drain_start);
    }
    return Status;
}

static NTSTATUS AppleDisplayRegisterPresentCompletion(
    _In_ PVOID Context,
    _In_opt_ APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK Callback,
    _In_opt_ PVOID CallbackContext)
{
#if APPLE_DISPLAY_DIRECT_SESSION
    if (Context != NULL && AppleDisplayDirectScanoutSelected())
        return AppleDisplayDirectScanoutRegister(Callback, CallbackContext);
#endif

    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    KIRQL OldIrql;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    AppleDisplayClosePresentCallback(Device);
    KeAcquireSpinLock(&Device->PresentEventLock, &OldIrql);
    Device->PresentEventHead = 0;
    Device->PresentEventTail = 0;
    Device->PresentEventCount = 0;
    KeReleaseSpinLock(&Device->PresentEventLock, OldIrql);
    if (Callback == NULL)
        return STATUS_SUCCESS;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    (VOID)InterlockedExchangePointer(
        (PVOID volatile *)&Device->PresentCallbackContext, CallbackContext);
    (VOID)InterlockedExchangePointer(
        (PVOID volatile *)&Device->PresentCallback, (PVOID)Callback);
    (VOID)InterlockedExchange(&Device->PresentCallbackGate, 0);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayQuerySurfaceRetired(
    _In_ PVOID Context, _In_ APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    _Out_ uint32_t *OutRetired)
{
#if APPLE_DISPLAY_DIRECT_SESSION
    if (Context != NULL && AppleDisplayDirectScanoutSelected())
        return AppleDisplayDirectScanoutRetired(Handle, OutRetired);
#endif

    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    PAPPLE_DISPLAY_SCANOUT Scanout;

    if (Device == NULL || Handle == NULL || OutRetired == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutRetired = 0;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Scanout = AppleDisplayFindScanoutLocked(Device, Handle);
    if (Scanout == NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_INVALID_HANDLE;
    }
    if (Scanout->CleanupOnly) {
        *OutRetired = 1u;
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_SUCCESS;
    }
    if (!Scanout->V3Tracked) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_INVALID_DEVICE_STATE;
    }
    *OutRetired =
        asi_disp_swap_surface_retired(
            &Device->DcpPlatform.Rtkit.Swap,
            (uint64_t)(ULONG_PTR)Scanout) &&
                !AppleDisplayRtkitPlatformSurfaceClaimed(
                    &Device->DcpPlatform.Rtkit,
                    (uint64_t)(ULONG_PTR)Scanout)
                      ? 1u
                      : 0u;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayUnmapScanout(
    _In_ PVOID Context, _In_ APPLE_DISPLAY_SCANOUT_HANDLE Handle)
{
#if APPLE_DISPLAY_DIRECT_SESSION
    if (Context != NULL && AppleDisplayDirectScanoutSelected())
        return AppleDisplayDirectScanoutUnmap(Handle);
#endif

    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    PAPPLE_DISPLAY_SCANOUT Scanout;
    int CoreStatus;
    NTSTATUS Status;

    if (Device == NULL || Handle == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Scanout = AppleDisplayFindScanoutLocked(Device, Handle);
    if (Scanout == NULL) {
        Status = STATUS_INVALID_HANDLE;
        goto UnmapExit;
    }
    if (!Scanout->CleanupOnly &&
        ((Scanout->V3Tracked &&
          (!asi_disp_swap_surface_retired(
               &Device->DcpPlatform.Rtkit.Swap,
               (uint64_t)(ULONG_PTR)Scanout) ||
           AppleDisplayRtkitPlatformSurfaceClaimed(
               &Device->DcpPlatform.Rtkit,
               (uint64_t)(ULONG_PTR)Scanout))) ||
         (!Scanout->V3Tracked &&
          asi_disp_scanout_state_can_unmap(
              &Device->ScanoutState, Scanout,
              Scanout->LastPresentedEpoch) !=
              ASI_DISP_SCANOUT_STATE_OK))) {
        Status = STATUS_DEVICE_BUSY;
        goto UnmapExit;
    }
    /* Forget exact-retirement bookkeeping before destroying the physical
     * mapping. If the later DART invalidate fails, CleanupOnly preserves the
     * handle for an idempotent unmap retry without resurrecting the tracker. */
    if (Scanout->V3Tracked) {
        CoreStatus = asi_disp_swap_surface_forget(
            &Device->DcpPlatform.Rtkit.Swap,
            (uint64_t)(ULONG_PTR)Scanout);
        if (CoreStatus != ASI_DISP_SWAP_OK) {
            Status = STATUS_DEVICE_BUSY;
            goto UnmapExit;
        }
        Scanout->V3Tracked = FALSE;
        Scanout->CleanupOnly = TRUE;
    }
    CoreStatus = asi_disp_scanout_unmap(
        &Device->DcpPlatform.DcpDart.Runtime,
        &Device->DcpPlatform.ScanoutDart.Runtime, &Scanout->Mapping);
    if (CoreStatus != ASI_DISP_SCANOUT_MAP_OK) {
        Status = CoreStatus == ASI_DISP_SCANOUT_MAP_ERR_RELEASE
                     ? STATUS_DEVICE_BUSY
                     : STATUS_DEVICE_HARDWARE_ERROR;
        goto UnmapExit;
    }
    RemoveEntryList(&Scanout->ListEntry);
    ExFreePoolWithTag(Scanout, APPLE_DISPLAY_SCANOUT_POOL_TAG);
    Status = STATUS_SUCCESS;

UnmapExit:
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return Status;
}

static NTSTATUS AppleDisplayQueryBrightnessInterface(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _Inout_ PQUERY_INTERFACE QueryInterface,
    _In_ USHORT GuidVersion)
{
    PDXGK_BRIGHTNESS_INTERFACE Interface;
    PDXGK_BRIGHTNESS_INTERFACE_2 Interface2;
    PDXGK_BRIGHTNESS_INTERFACE_3 Interface3;
    struct apple_display_runtime_telemetry_v1 Snapshot;
    SIZE_T Required;
    NTSTATUS Status;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.brightness_interface_queries++;
    /* The GUID selects the family.  Some callers leave Version at 0 or at the
     * family version; trust the GUID and only let Version override when it
     * names a family we implement. */
    if (QueryInterface->Version < DXGK_BRIGHTNESS_INTERFACE_VERSION_1 ||
        QueryInterface->Version > DXGK_BRIGHTNESS_INTERFACE_VERSION_3)
        QueryInterface->Version = GuidVersion;
    switch (QueryInterface->Version) {
    case DXGK_BRIGHTNESS_INTERFACE_VERSION_1:
        Required = sizeof(*Interface);
        break;
    case DXGK_BRIGHTNESS_INTERFACE_VERSION_2:
        Required = sizeof(*Interface2);
        break;
    case DXGK_BRIGHTNESS_INTERFACE_VERSION_3:
        Required = sizeof(*Interface3);
        break;
    default:
        Required = 0u;
        break;
    }
    /* Deliberately NOT gated on DeviceUid.  This adapter enumerates exactly one
     * display child, so there is no second panel a brightness query could be
     * meant for, and refusing an unexpected UID can only produce a false
     * negative -- which is what it did: every v2/v3 query was answered
     * STATUS_NOT_SUPPORTED and Windows exposed no brightness control at all
     * (WmiMonitorBrightness "Not supported"). */
    if (Required == 0u) {
        /* An unknown FUTURE version.  Windows walks versions downward, so this
         * refusal is how it learns to ask for one we do implement. */
        Status = STATUS_NOT_SUPPORTED;
    } else if (QueryInterface->Size < Required) {
        Status = STATUS_BUFFER_TOO_SMALL;
    } else if (AppleDisplayRtkitPlatformHasCrashed(
                   &Device->DcpPlatform.Rtkit)) {
        Status = STATUS_DEVICE_NOT_READY;
    } else if (QueryInterface->Version ==
               DXGK_BRIGHTNESS_INTERFACE_VERSION_3) {
        Interface3 = (PDXGK_BRIGHTNESS_INTERFACE_3)QueryInterface->Interface;
        RtlZeroMemory(Interface3, sizeof(*Interface3));
        Interface3->Size = (USHORT)sizeof(*Interface3);
        Interface3->Version = DXGK_BRIGHTNESS_INTERFACE_VERSION_3;
        Interface3->Context = Device;
        Interface3->InterfaceReference = AppleDisplayInterfaceReference;
        Interface3->InterfaceDereference = AppleDisplayInterfaceDereference;
        Interface3->SetBrightness = AppleDisplaySetBrightness3;
        Interface3->GetBrightness = AppleDisplayGetBrightness3;
        Interface3->GetBrightnessCaps = AppleDisplayGetBrightnessCaps3;
        Interface3->GetNitRanges = AppleDisplayGetNitRanges;
        Interface3->SetBacklightOptimization =
            AppleDisplaySetBacklightOptimization3;
        Status = STATUS_SUCCESS;
    } else if (QueryInterface->Version ==
               DXGK_BRIGHTNESS_INTERFACE_VERSION_2) {
        Interface2 = (PDXGK_BRIGHTNESS_INTERFACE_2)QueryInterface->Interface;
        RtlZeroMemory(Interface2, sizeof(*Interface2));
        Interface2->Size = (USHORT)sizeof(*Interface2);
        Interface2->Version = DXGK_BRIGHTNESS_INTERFACE_VERSION_2;
        Interface2->Context = Device;
        Interface2->InterfaceReference = AppleDisplayInterfaceReference;
        Interface2->InterfaceDereference = AppleDisplayInterfaceDereference;
        Interface2->GetPossibleBrightness =
            AppleDisplayGetPossibleBrightness;
        Interface2->SetBrightness = AppleDisplaySetBrightness;
        Interface2->GetBrightness = AppleDisplayGetBrightness;
        Interface2->GetBrightnessCaps = AppleDisplayGetBrightnessCaps;
        Interface2->SetBrightnessState = AppleDisplaySetBrightnessState;
        Interface2->SetBacklightOptimization =
            AppleDisplaySetBacklightOptimization;
        Interface2->GetBacklightReduction =
            AppleDisplayGetBacklightReduction;
        Status = STATUS_SUCCESS;
    } else {
        Interface = (PDXGK_BRIGHTNESS_INTERFACE)QueryInterface->Interface;
        RtlZeroMemory(Interface, sizeof(*Interface));
        Interface->Size = (USHORT)sizeof(*Interface);
        Interface->Version = DXGK_BRIGHTNESS_INTERFACE_VERSION_1;
        Interface->Context = Device;
        Interface->InterfaceReference = AppleDisplayInterfaceReference;
        Interface->InterfaceDereference = AppleDisplayInterfaceDereference;
        Interface->GetPossibleBrightness =
            AppleDisplayGetPossibleBrightness;
        Interface->SetBrightness = AppleDisplaySetBrightness;
        Interface->GetBrightness = AppleDisplayGetBrightness;
        Status = STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status))
        Device->RuntimeTelemetry.brightness_interface_rejections++;
    Device->RuntimeTelemetry.last_brightness_status = (int32_t)Status;
    Device->RuntimeTelemetry.sampled |=
        APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
    AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot,
                                        !NT_SUCCESS(Status));
    return Status;
}

NTSTATUS AppleDisplayQueryInterface(_In_ const PVOID MiniportDeviceContext,
                                           _In_ PQUERY_INTERFACE QueryInterface)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V1 InterfaceV1;
    PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V2 InterfaceV2;
    PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3 InterfaceV3;
    NTSTATUS Status;

    if (Device == NULL || QueryInterface == NULL ||
        QueryInterface->InterfaceType == NULL ||
        QueryInterface->Interface == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    /* This temporary reference linearizes QueryInterface against Stop/Remove.
     * A successful query transfers it to the returned interface; every other
     * exit releases it. */
    if (!AppleDisplayInterfaceTryReference(Device))
        return STATUS_DEVICE_NOT_READY;

    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE,
                         sizeof(GUID)) == sizeof(GUID)) {
        Status = AppleDisplayQueryBrightnessInterface(
            Device, QueryInterface, DXGK_BRIGHTNESS_INTERFACE_VERSION_1);
        goto QueryInterfaceExit;
    }
    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE_2,
                         sizeof(GUID)) == sizeof(GUID)) {
        Status = AppleDisplayQueryBrightnessInterface(
            Device, QueryInterface, DXGK_BRIGHTNESS_INTERFACE_VERSION_2);
        goto QueryInterfaceExit;
    }
    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE_3,
                         sizeof(GUID)) == sizeof(GUID)) {
        Status = AppleDisplayQueryBrightnessInterface(
            Device, QueryInterface, DXGK_BRIGHTNESS_INTERFACE_VERSION_3);
        goto QueryInterfaceExit;
    }
    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_GPU_INTERFACE_V3,
                         sizeof(GUID)) == sizeof(GUID)) {
        if (QueryInterface->Version < APPLE_DISPLAY_GPU_INTERFACE_VERSION_3) {
            Status = STATUS_NOT_SUPPORTED;
            goto QueryInterfaceExit;
        }
        if (QueryInterface->Size < sizeof(*InterfaceV3)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            goto QueryInterfaceExit;
        }
        InterfaceV3 = (PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3)
            QueryInterface->Interface;
        RtlZeroMemory(InterfaceV3, sizeof(*InterfaceV3));
        InterfaceV3->InterfaceHeader.Size = sizeof(*InterfaceV3);
        InterfaceV3->InterfaceHeader.Version =
            APPLE_DISPLAY_GPU_INTERFACE_VERSION_3;
        InterfaceV3->InterfaceHeader.Context = Device;
        InterfaceV3->InterfaceHeader.InterfaceReference =
            AppleDisplayInterfaceReference;
        InterfaceV3->InterfaceHeader.InterfaceDereference =
            AppleDisplayInterfaceDereference;
        InterfaceV3->QueryScanoutCaps = AppleDisplayQueryScanoutCapsV3;
        InterfaceV3->MapScanout = AppleDisplayMapScanoutV3;
        InterfaceV3->PresentScanout = AppleDisplayPresentScanoutV3;
        InterfaceV3->UnmapScanout = AppleDisplayUnmapScanout;
        InterfaceV3->RegisterPresentCompletion =
            AppleDisplayRegisterPresentCompletion;
        InterfaceV3->QuerySurfaceRetired = AppleDisplayQuerySurfaceRetired;
        Status = STATUS_SUCCESS;
        goto QueryInterfaceExit;
    }
    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_GPU_INTERFACE_V2,
                         sizeof(GUID)) == sizeof(GUID)) {
        if (QueryInterface->Version < APPLE_DISPLAY_GPU_INTERFACE_VERSION_2) {
            Status = STATUS_NOT_SUPPORTED;
            goto QueryInterfaceExit;
        }
        if (QueryInterface->Size < sizeof(*InterfaceV2)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            goto QueryInterfaceExit;
        }
        InterfaceV2 = (PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V2)
            QueryInterface->Interface;
        RtlZeroMemory(InterfaceV2, sizeof(*InterfaceV2));
        InterfaceV2->InterfaceHeader.Size = sizeof(*InterfaceV2);
        InterfaceV2->InterfaceHeader.Version =
            APPLE_DISPLAY_GPU_INTERFACE_VERSION_2;
        InterfaceV2->InterfaceHeader.Context = Device;
        InterfaceV2->InterfaceHeader.InterfaceReference =
            AppleDisplayInterfaceReference;
        InterfaceV2->InterfaceHeader.InterfaceDereference =
            AppleDisplayInterfaceDereference;
        InterfaceV2->QueryScanoutCaps = AppleDisplayQueryScanoutCapsV2;
        InterfaceV2->MapScanout = AppleDisplayMapScanout;
        InterfaceV2->PresentScanout = AppleDisplayPresentScanout;
        InterfaceV2->UnmapScanout = AppleDisplayUnmapScanout;
        Status = STATUS_SUCCESS;
        goto QueryInterfaceExit;
    }
    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_GPU_INTERFACE,
                         sizeof(GUID)) == sizeof(GUID)) {
        if (QueryInterface->Version < APPLE_DISPLAY_GPU_INTERFACE_VERSION_1) {
            Status = STATUS_NOT_SUPPORTED;
            goto QueryInterfaceExit;
        }
        if (QueryInterface->Size < sizeof(*InterfaceV1)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            goto QueryInterfaceExit;
        }
        InterfaceV1 = (PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V1)
            QueryInterface->Interface;
        RtlZeroMemory(InterfaceV1, sizeof(*InterfaceV1));
        InterfaceV1->InterfaceHeader.Size = sizeof(*InterfaceV1);
        InterfaceV1->InterfaceHeader.Version =
            APPLE_DISPLAY_GPU_INTERFACE_VERSION_1;
        InterfaceV1->InterfaceHeader.Context = Device;
        InterfaceV1->InterfaceHeader.InterfaceReference =
            AppleDisplayInterfaceReference;
        InterfaceV1->InterfaceHeader.InterfaceDereference =
            AppleDisplayInterfaceDereference;
        InterfaceV1->QueryScanoutCaps = AppleDisplayQueryScanoutCaps;
        Status = STATUS_SUCCESS;
        goto QueryInterfaceExit;
    }
    Status = STATUS_NOT_SUPPORTED;

QueryInterfaceExit:
    if (!NT_SUCCESS(Status))
        AppleDisplayInterfaceDereference(Device);
    return Status;
}

VOID AppleDisplayControlEtwLogging(_In_ BOOLEAN Enable, _In_ ULONG Flags,
                                          _In_ UCHAR Level)
{
    UNREFERENCED_PARAMETER(Enable);
    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(Level);
}

NTSTATUS AppleDisplaySetPointerPosition(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_SETPOINTERPOSITION *pSetPointerPosition)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    struct asi_disp_cursor_position_policy Policy;
    KIRQL OldIrql;
    BOOLEAN Changed;
    NTSTATUS Status;
    int CoreStatus;
#endif

    if (Device == NULL || pSetPointerPosition == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pSetPointerPosition->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID) {
        return STATUS_INVALID_PARAMETER;
    }
#if !APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    return pSetPointerPosition->Flags.Visible ? STATUS_UNSUCCESSFUL
                                              : STATUS_SUCCESS;
#else
    /* WDDM permits this DDI to run concurrently with every miniport DDI.
     * Validate and retain only the latest intent here; DCP publication belongs
     * exclusively to the coalesced PASSIVE worker. */
    CoreStatus = asi_disp_cursor_position_policy(
        Device->Committed != FALSE,
        pSetPointerPosition->Flags.Visible != 0u,
        pSetPointerPosition->Flags.Procedural != 0u,
        pSetPointerPosition->Flags.Reserved, &Policy);
    if (CoreStatus != ASI_DISP_CURSOR_OK) {
        return CoreStatus == ASI_DISP_CURSOR_ERR_FORMAT
                   ? STATUS_NOT_SUPPORTED
                   : STATUS_INVALID_PARAMETER;
    }
    if (!Policy.apply)
        return STATUS_SUCCESS;
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerActive()) {
        return AppleDisplayDirectCursorSetPosition(
            pSetPointerPosition->X, pSetPointerPosition->Y,
            pSetPointerPosition->Flags.Visible != 0u ? TRUE : FALSE,
            Policy.update_position != 0u ? TRUE : FALSE);
    }
#endif
    if (!AppleDisplayCursorDdiAcquire(Device, &Cursor))
        return pSetPointerPosition->Flags.Visible
                   ? STATUS_DEVICE_NOT_READY
                   : STATUS_SUCCESS;

    Changed = FALSE;
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    if (Cursor->Visibility.requested_visible !=
        (pSetPointerPosition->Flags.Visible != 0u)) {
        asi_disp_cursor_visibility_request(
            &Cursor->Visibility,
            pSetPointerPosition->Flags.Visible != 0u);
        Changed = TRUE;
    }
    /* X/Y are unspecified on a hide notification and must remain intact. */
    if (Policy.update_position &&
        (Cursor->X != pSetPointerPosition->X ||
         Cursor->Y != pSetPointerPosition->Y)) {
        Cursor->X = pSetPointerPosition->X;
        Cursor->Y = pSetPointerPosition->Y;
        Changed = TRUE;
    }
    if (Changed)
        (VOID)AppleDisplayCursorNextGenerationLocked(Cursor);
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    if (Changed)
        AppleDisplayScheduleCursor(Device, KeQueryInterruptTime());
    Status = STATUS_SUCCESS;
    AppleDisplayCursorDdiRelease();
    return Status;
#endif
}

#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
NTSTATUS AppleDisplayAllocateCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    PHYSICAL_ADDRESS Lowest;
    PHYSICAL_ADDRESS Highest;
    PHYSICAL_ADDRESS Boundary;
    PHYSICAL_ADDRESS RawPhysical;
    uint64_t AlignedPhysical;
    SIZE_T Offset;
    SIZE_T RawSize;
    VOID *Raw;
    VOID *Shadow;
    ULONG Index;
    int CoreStatus;

    if (!Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.DcpepReady ||
        !Device->DcpPlatform.Rtkit.IomfbClientOpen) {
        return STATUS_NOT_SUPPORTED;
    }
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor == NULL) {
        if (AppleDisplayCursor.Owner != NULL)
            return STATUS_DEVICE_BUSY;
        RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
        AppleDisplayCursor.Owner = Device;
        Cursor = &AppleDisplayCursor;
    }
    if (Cursor->Allocated)
        return STATUS_SUCCESS;
    /* A failed rollback can leave one or both DART mappings and their backing
     * allocation owned even though the cursor never became publishable. Only
     * the retirement-barrier release path may consume that retained state. */
    if (Cursor->RawAllocation != NULL || Cursor->ShadowAllocation != NULL ||
        Cursor->Uncertain)
        return STATUS_DEVICE_BUSY;
    RawSize = APPLE_DISPLAY_CURSOR_BUFFER_COUNT *
                  ASI_DISP_CURSOR_BUFFER_SIZE +
              (NTASI_DART_PAGE_SIZE - 1u);
    Lowest.QuadPart = 0;
    Highest.QuadPart = MAXLONGLONG;
    Boundary.QuadPart = 0;
    Raw = MmAllocateContiguousMemorySpecifyCache(
        RawSize, Lowest, Highest, Boundary, MmNonCached);
    if (Raw == NULL) {
        RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
        return STATUS_NO_MEMORY;
    }
    RawPhysical = MmGetPhysicalAddress(Raw);
    if (RawPhysical.QuadPart < 0) {
        MmFreeContiguousMemory(Raw);
        RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Shadow = ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        APPLE_DISPLAY_CURSOR_SHADOW_COUNT * ASI_DISP_CURSOR_BUFFER_SIZE,
        APPLE_DISPLAY_POOL_TAG);
    if (Shadow == NULL) {
        MmFreeContiguousMemory(Raw);
        RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(
        Shadow,
        APPLE_DISPLAY_CURSOR_SHADOW_COUNT * ASI_DISP_CURSOR_BUFFER_SIZE);
    Offset = (SIZE_T)((NTASI_DART_PAGE_SIZE -
                       ((uint64_t)RawPhysical.QuadPart &
                        (NTASI_DART_PAGE_SIZE - 1u))) &
                      (NTASI_DART_PAGE_SIZE - 1u));
    AlignedPhysical = (uint64_t)RawPhysical.QuadPart + Offset;
    Cursor->RawAllocation = Raw;
    Cursor->RawAllocationSize = RawSize;
    Cursor->ShadowAllocation = Shadow;
    for (Index = 0; Index < APPLE_DISPLAY_CURSOR_SHADOW_COUNT; Index++) {
        Cursor->Shadows[Index].CpuAddress =
            (uint8_t *)Shadow +
            (SIZE_T)Index * ASI_DISP_CURSOR_BUFFER_SIZE;
    }
    for (Index = 0; Index < APPLE_DISPLAY_CURSOR_BUFFER_COUNT; Index++) {
        uint64_t Pages[APPLE_DISPLAY_CURSOR_PAGES_PER_BUFFER];
        uint64_t BufferPhysical =
            AlignedPhysical +
            (uint64_t)Index * ASI_DISP_CURSOR_BUFFER_SIZE;
        ULONG PageIndex;

        Cursor->Buffers[Index].CpuAddress =
            (uint8_t *)Raw + Offset +
            (SIZE_T)Index * ASI_DISP_CURSOR_BUFFER_SIZE;
        Cursor->Buffers[Index].PhysicalAddress = BufferPhysical;
        for (PageIndex = 0;
             PageIndex < APPLE_DISPLAY_CURSOR_PAGES_PER_BUFFER;
             PageIndex++) {
            Pages[PageIndex] =
                BufferPhysical +
                (uint64_t)PageIndex * NTASI_DART_PAGE_SIZE;
        }
        CoreStatus = asi_disp_scanout_map(
            &Device->DcpPlatform.DcpDart.Runtime,
            &Device->DcpPlatform.ScanoutDart.Runtime, Pages,
            APPLE_DISPLAY_CURSOR_PAGES_PER_BUFFER,
            &Cursor->Buffers[Index].Mapping);
        if (CoreStatus != ASI_DISP_SCANOUT_MAP_OK) {
            ULONG CleanupIndex;

            for (CleanupIndex = 0; CleanupIndex <= Index; CleanupIndex++) {
                if (Cursor->Buffers[CleanupIndex].Mapping.dcp_owned == 0u &&
                    Cursor->Buffers[CleanupIndex].Mapping.disp_owned == 0u)
                    continue;
                if (asi_disp_scanout_unmap(
                        &Device->DcpPlatform.DcpDart.Runtime,
                        &Device->DcpPlatform.ScanoutDart.Runtime,
                        &Cursor->Buffers[CleanupIndex].Mapping) !=
                    ASI_DISP_SCANOUT_MAP_OK) {
                    Cursor->Uncertain = TRUE;
                    return STATUS_DEVICE_BUSY;
                }
            }
            MmFreeContiguousMemory(Cursor->RawAllocation);
            ExFreePoolWithTag(Cursor->ShadowAllocation,
                              APPLE_DISPLAY_POOL_TAG);
            RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
            return STATUS_NO_MEMORY;
        }
        RtlZeroMemory(Cursor->Buffers[Index].CpuAddress,
                      ASI_DISP_CURSOR_BUFFER_SIZE);
    }
    if (InterlockedCompareExchange(
            &AppleDisplayCursorDdiRundownState, 0, 0) == 2) {
        ExReInitializeRundownProtection(&AppleDisplayCursorDdiRundown);
    } else if (InterlockedCompareExchange(
                   &AppleDisplayCursorDdiRundownState, 0, 0) == 0) {
        ExInitializeRundownProtection(&AppleDisplayCursorDdiRundown);
    } else {
        return STATUS_DEVICE_BUSY;
    }
    Cursor->Allocated = TRUE;
    Cursor->ActiveBuffer = 0u;
    Cursor->ActiveBufferValid = FALSE;
    Cursor->DesiredShadow = APPLE_DISPLAY_CURSOR_NO_INDEX;
    Cursor->WorkerShadow = APPLE_DISPLAY_CURSOR_NO_INDEX;
    (VOID)InterlockedExchange(&AppleDisplayCursorDdiRundownState, 1);
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplaySelectCursorBufferLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor,
    _In_ ULONG CurrentBuffer,
    _Out_ ULONG *BufferIndex)
{
    uint64_t ClaimedMask = 0u;
    uint32_t CoreBuffer;
    ULONG Offset;
    int CoreStatus;

    if (Device == NULL || Cursor == NULL || BufferIndex == NULL ||
        !Cursor->Allocated || CurrentBuffer > APPLE_DISPLAY_CURSOR_BUFFER_COUNT) {
        return STATUS_INVALID_PARAMETER;
    }
    for (Offset = 0; Offset < APPLE_DISPLAY_CURSOR_BUFFER_COUNT; Offset++) {
        if (AppleDisplayRtkitPlatformCursorClaimed(
                &Device->DcpPlatform.Rtkit,
                Cursor->Buffers[Offset].Mapping.iova)) {
            ClaimedMask |= UINT64_C(1) << Offset;
        }
    }
    CoreStatus = asi_disp_cursor_select_buffer(
        APPLE_DISPLAY_CURSOR_BUFFER_COUNT, (uint32_t)CurrentBuffer, ClaimedMask,
        &CoreBuffer);
    if (CoreStatus != ASI_DISP_CURSOR_OK) {
        return CoreStatus == ASI_DISP_CURSOR_ERR_BUSY
                   ? STATUS_DEVICE_BUSY
                   : STATUS_INVALID_PARAMETER;
    }
    *BufferIndex = (ULONG)CoreBuffer;
    return STATUS_SUCCESS;
}
#endif

NTSTATUS AppleDisplayReleaseCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    VOID *RawAllocation;
    VOID *ShadowAllocation;
    KIRQL OldIrql;
    ULONG Index;
    int CoreStatus;

    if (Device == NULL)
        return STATUS_INVALID_PARAMETER;
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor == NULL)
        return STATUS_SUCCESS;
    /* Pointer DDIs never acquire DcpRuntimeLock, so closing their independent
     * rundown while holding it cannot invert a lock order. No CPU shadow or
     * DART image is freed until every DDI that could name it has returned. */
    AppleDisplayCursorCloseAdmissionLocked(Device);
    if (Cursor->RawAllocation == NULL) {
        if (Cursor->ShadowAllocation != NULL)
            ExFreePoolWithTag(Cursor->ShadowAllocation,
                              APPLE_DISPLAY_POOL_TAG);
        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        return STATUS_SUCCESS;
    }
    /* The generic stop phase must establish this proof even when no cursor was
     * ever allocated. Never make cursor release the operation that powers off
     * or stops DCP; it only consumes the already-established barrier. */
    if (Device->DcpTakeoverActive &&
        Device->DcpPlatform.Rtkit.Swap.quiesced == 0u)
        return STATUS_DEVICE_BUSY;
    asi_disp_cursor_visibility_commit(&Cursor->Visibility, false);
    for (Index = 0; Index < APPLE_DISPLAY_CURSOR_BUFFER_COUNT; Index++) {
        if (Cursor->Buffers[Index].Mapping.dcp_owned == 0u &&
            Cursor->Buffers[Index].Mapping.disp_owned == 0u) {
            continue;
        }
        CoreStatus = asi_disp_scanout_unmap(
            &Device->DcpPlatform.DcpDart.Runtime,
            &Device->DcpPlatform.ScanoutDart.Runtime,
            &Cursor->Buffers[Index].Mapping);
        if (CoreStatus != ASI_DISP_SCANOUT_MAP_OK)
            return STATUS_DEVICE_BUSY;
    }
    RawAllocation = Cursor->RawAllocation;
    ShadowAllocation = Cursor->ShadowAllocation;
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    MmFreeContiguousMemory(RawAllocation);
    if (ShadowAllocation != NULL)
        ExFreePoolWithTag(ShadowAllocation, APPLE_DISPLAY_POOL_TAG);
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplaySetPointerShape(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_SETPOINTERSHAPE *pSetPointerShape)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    struct asi_disp_cursor_shape NewShape;
    VOID *ShadowAddress;
    ULONG ShadowIndex;
    KIRQL OldIrql;
    NTSTATUS Status;
    int CoreStatus;
#endif

    if (Device == NULL || pSetPointerShape == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pSetPointerShape->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID)
        return STATUS_INVALID_PARAMETER;
#if !APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    return STATUS_NOT_IMPLEMENTED;
#else
    if (pSetPointerShape->Flags.Value != ASI_DISP_CURSOR_FLAG_MONOCHROME &&
        pSetPointerShape->Flags.Value != ASI_DISP_CURSOR_FLAG_COLOR &&
        pSetPointerShape->Flags.Value != ASI_DISP_CURSOR_FLAG_MASKED_COLOR)
        return STATUS_NOT_SUPPORTED;
    if (!Device->Committed)
        return STATUS_SUCCESS;
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerActive()) {
        return AppleDisplayDirectCursorSetShape(
            pSetPointerShape->Flags.Value,
            pSetPointerShape->pPixels, pSetPointerShape->Width,
            pSetPointerShape->Height, pSetPointerShape->Pitch,
            pSetPointerShape->XHot, pSetPointerShape->YHot);
    }
#endif
    if (!AppleDisplayCursorDdiAcquire(Device, &Cursor))
        return STATUS_DEVICE_NOT_READY;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&AppleDisplayCursorShapeLock);

    /* The caller owns pPixels only for this call. Copy it into a CPU-only
     * shadow that no DCP transaction can name; the worker later rotates that
     * snapshot into an unclaimed mapped image. */
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    if (Cursor->WorkerShadow < APPLE_DISPLAY_CURSOR_SHADOW_COUNT) {
        ShadowIndex = Cursor->WorkerShadow == 0u ? 1u : 0u;
    } else {
        ShadowIndex = Cursor->DesiredShadow == 0u ? 1u : 0u;
    }
    ShadowAddress = Cursor->Shadows[ShadowIndex].CpuAddress;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    __try {
        CoreStatus = asi_disp_cursor_copy_shape(
            pSetPointerShape->Flags.Value,
            pSetPointerShape->pPixels, pSetPointerShape->Width,
            pSetPointerShape->Height, pSetPointerShape->Pitch,
            pSetPointerShape->XHot, pSetPointerShape->YHot,
            ShadowAddress, ASI_DISP_CURSOR_BUFFER_SIZE, &NewShape);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Status = GetExceptionCode();
        ExReleasePushLockExclusive(&AppleDisplayCursorShapeLock);
        KeLeaveCriticalRegion();
        AppleDisplayCursorDdiRelease();
        return Status;
    }
    if (CoreStatus != ASI_DISP_CURSOR_OK) {
        Status = CoreStatus == ASI_DISP_CURSOR_ERR_FORMAT
                     ? STATUS_NOT_SUPPORTED
                     : STATUS_INVALID_PARAMETER;
        ExReleasePushLockExclusive(&AppleDisplayCursorShapeLock);
        KeLeaveCriticalRegion();
        AppleDisplayCursorDdiRelease();
        return Status;
    }
    KeMemoryBarrier();
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    if (!Cursor->AdmissionOpen || !Cursor->Allocated) {
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        ExReleasePushLockExclusive(&AppleDisplayCursorShapeLock);
        KeLeaveCriticalRegion();
        AppleDisplayCursorDdiRelease();
        return STATUS_DEVICE_NOT_READY;
    }
    Cursor->Shadows[ShadowIndex].Shape = NewShape;
    Cursor->Shape = NewShape;
    Cursor->DesiredShadow = ShadowIndex;
    Cursor->ShapeValid = TRUE;
    Cursor->ShapeGeneration++;
    if (Cursor->ShapeGeneration == 0u)
        Cursor->ShapeGeneration++;
    (VOID)AppleDisplayCursorNextGenerationLocked(Cursor);
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    ExReleasePushLockExclusive(&AppleDisplayCursorShapeLock);
    KeLeaveCriticalRegion();
    AppleDisplayScheduleCursor(Device, KeQueryInterruptTime());
    Status = STATUS_SUCCESS;
    AppleDisplayCursorDdiRelease();
    return Status;
#endif
}

static VOID AppleDisplayCaptureDebugSnapshot(
    _In_ PAPPLE_DISPLAY_DEVICE Device, _In_ ULONG Reason,
    _Out_ PAPPLE_DISPLAY_DEBUG_SNAPSHOT Snapshot)
{
    PLIST_ENTRY Entry;

    RtlZeroMemory(Snapshot, sizeof(*Snapshot));
    Snapshot->signature = APPLE_DISPLAY_DEBUG_SIGNATURE;
    Snapshot->version = APPLE_DISPLAY_DEBUG_VERSION;
    Snapshot->size = (uint32_t)sizeof(*Snapshot);
    Snapshot->reason = Reason;
    /* Diagnostics must not wait behind a stuck polling firmware call. A
     * valid header with runtime_lock_acquired=0 is itself a hang signature. */
    if (!ExTryToAcquireFastMutex(&Device->DcpRuntimeLock)) {
        return;
    }
    Snapshot->runtime_lock_acquired = 1;
    Snapshot->started = Device->Started ? 1u : 0u;
    /* v2 reports effective inherited-display ownership. The appended
     * retained_fallback_active field distinguishes callback acquisition
     * from a validated DART-based initialization. */
    Snapshot->post_display_owned =
        (Device->PostDisplayOwned || Device->InheritedFallbackActive) ? 1u : 0u;
    Snapshot->dcp_present = Device->DcpPlatform.Present ? 1u : 0u;
    Snapshot->dcp_takeover_active = Device->DcpTakeoverActive ? 1u : 0u;
    Snapshot->inherited_framebuffer_ready =
        Device->DcpPlatform.InheritedFramebufferReady ? 1u : 0u;
    Snapshot->iboot_ready =
        Device->DcpPlatform.Rtkit.IbootReady ? 1u : 0u;
    Snapshot->panel_powered =
        Device->DcpPlatform.Rtkit.PanelPowered ? 1u : 0u;
    Snapshot->rtkit_crashed =
        AppleDisplayRtkitPlatformHasCrashed(
            &Device->DcpPlatform.Rtkit) ? 1u : 0u;
    Snapshot->boot_stage = Device->DcpPlatform.Rtkit.BootStage;
    Snapshot->timing_count = Device->DcpPlatform.Rtkit.TimingCount;
    Snapshot->color_count = Device->DcpPlatform.Rtkit.ColorCount;
    for (Entry = Device->ScanoutList.Flink;
         Entry != &Device->ScanoutList; Entry = Entry->Flink) {
        Snapshot->mapped_scanout_count++;
    }
    Snapshot->external_scanout_active =
        Device->ScanoutState.active_handle != NULL ? 1u : 0u;
    Snapshot->scanout_ownership_epoch =
        Device->ScanoutState.ownership_epoch;
    Snapshot->post_framebuffer_physical =
        (uint64_t)Device->PostDisplayInfo.PhysicAddress.QuadPart;
    Snapshot->inherited_framebuffer_dva =
        Device->DcpPlatform.InheritedFramebufferDva;
    Snapshot->dcp_dart_root_physical =
        Device->DcpPlatform.DcpDart.Snapshot.root_physical;
    Snapshot->scanout_dart_root_physical =
        Device->DcpPlatform.ScanoutDart.Snapshot.root_physical;
    Snapshot->retained_fallback_active =
        Device->InheritedFallbackActive ? 1u : 0u;
    Snapshot->start_source = Device->StartTelemetry.source;
    Snapshot->swap_complete_input_size =
        Device->DcpPlatform.Rtkit.SwapCompleteInputSize;
    Snapshot->swap_complete_layout =
        Device->DcpPlatform.Rtkit.SwapCompleteLayout;
    Snapshot->swaps_submitted = Device->DcpPlatform.Rtkit.Swap.submitted_count;
    Snapshot->swaps_completed = Device->DcpPlatform.Rtkit.Swap.completed_count;
    Snapshot->swaps_abandoned = Device->DcpPlatform.Rtkit.Swap.abandoned_count;
    Snapshot->swap_phase_resyncs = Device->DcpPlatform.Rtkit.Swap.resync_count;
    Snapshot->dcpep_callbacks_seen =
        Device->DcpPlatform.Rtkit.Dcpep.callbacks_seen;
    Snapshot->dcpep_callbacks_declined =
        Device->DcpPlatform.Rtkit.Dcpep.callbacks_declined;
    Snapshot->isr_entries = Device->IsrEntries;
    Snapshot->isr_entries_not_ours = Device->IsrEntriesNotOurs;
    Snapshot->isr_messages = Device->IsrMessagesObserved;
    Snapshot->isr_dropped = Device->IsrRing.dropped;
    Snapshot->brightness_v1_configured =
        Device->BrightnessV1Configured ? 1u : 0u;
    Snapshot->brightness_interface_enabled =
        Device->BrightnessInterfaceEnabled ? 1u : 0u;
    Snapshot->brightness_maximum_nits = Device->BrightnessMaximumNits;
    Snapshot->desired_brightness_percent =
        Device->DesiredBrightnessPercent;
    Snapshot->desired_brightness_nits = Device->DesiredBrightnessNits;
    Snapshot->desired_brightness_dac = Device->DesiredBrightnessDac;
    Snapshot->applied_brightness_percent =
        Device->AppliedBrightnessPercent;
    Snapshot->applied_brightness_nits = Device->AppliedBrightnessNits;
    Snapshot->applied_brightness_dac = Device->AppliedBrightnessDac;
    Snapshot->brightness_update_pending =
        Device->BrightnessUpdatePending ? 1u : 0u;
    Snapshot->brightness_interface_queries =
        Device->RuntimeTelemetry.brightness_interface_queries;
    Snapshot->brightness_interface_rejections =
        Device->RuntimeTelemetry.brightness_interface_rejections;
    Snapshot->brightness_get_possible_calls =
        Device->RuntimeTelemetry.brightness_get_possible_calls;
    Snapshot->brightness_get_calls =
        Device->RuntimeTelemetry.brightness_get_calls;
    Snapshot->brightness_set_calls =
        Device->RuntimeTelemetry.brightness_set_calls;
    Snapshot->brightness_set_failures =
        Device->RuntimeTelemetry.brightness_set_failures;
    Snapshot->last_brightness_status =
        Device->RuntimeTelemetry.last_brightness_status;
    Snapshot->brightness_apply_count =
        Device->RuntimeTelemetry.brightness_apply_count;
    RtlCopyMemory(&Snapshot->dcpep_last_declined_tag,
                  Device->DcpPlatform.Rtkit.Dcpep.last_declined_tag,
                  sizeof(Snapshot->dcpep_last_declined_tag));
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
}

NTSTATUS AppleDisplayEscape(_In_ const HANDLE hAdapter,
                                   _In_ const DXGKARG_ESCAPE *pEscape)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    struct apple_display_escape_v1 Request;
    struct apple_display_escape_v1 Response;

    if (Device == NULL || pEscape == NULL ||
        pEscape->pPrivateDriverData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
#if APPLE_DISPLAY_DIRECT_SESSION
    /* Range build, item 6: exactly one fixed-size input, "J8BU" first.
     * Every other input falls through to the code below unchanged. */
    if (pEscape->PrivateDriverDataSize == ASI_DIRECT_BURST_IO_SIZE) {
        UCHAR Io[ASI_DIRECT_BURST_IO_SIZE];

        __try {
            RtlCopyMemory(Io, pEscape->pPrivateDriverData, sizeof(Io));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return GetExceptionCode();
        }
        if (*(UNALIGNED ULONG *)Io == ASI_DIRECT_BURST_MAGIC) {
#if APPLE_DISPLAY_DIRECT_BURST
            AppleDisplayDirectOwnerBurst(Io, sizeof(Io));
#else
            AppleDisplayDirectOwnerCollect(Io, sizeof(Io));
#endif
            __try {
                RtlCopyMemory(pEscape->pPrivateDriverData, Io, sizeof(Io));
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return GetExceptionCode();
            }
            return STATUS_SUCCESS;
        }
    }
#endif
    if (pEscape->PrivateDriverDataSize < sizeof(Request)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    __try {
        RtlCopyMemory(&Request, pEscape->pPrivateDriverData, sizeof(Request));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
    if (Request.signature != APPLE_DISPLAY_ESCAPE_SIGNATURE ||
        Request.version != APPLE_DISPLAY_ESCAPE_VERSION ||
        Request.size != (uint32_t)sizeof(Request) ||
        Request.operation != APPLE_DISPLAY_ESCAPE_QUERY_SNAPSHOT) {
        return STATUS_NOT_SUPPORTED;
    }
    RtlZeroMemory(&Response, sizeof(Response));
    Response.signature = APPLE_DISPLAY_ESCAPE_SIGNATURE;
    Response.version = APPLE_DISPLAY_ESCAPE_VERSION;
    Response.size = (uint32_t)sizeof(Response);
    Response.operation = APPLE_DISPLAY_ESCAPE_QUERY_SNAPSHOT;
    AppleDisplayCaptureDebugSnapshot(Device, 0, &Response.snapshot);
    __try {
        RtlCopyMemory(pEscape->pPrivateDriverData, &Response,
                      sizeof(Response));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayCollectDbgInfo(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_COLLECTDBGINFO *pCollectDbgInfo)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    PAPPLE_DISPLAY_DEBUG_SNAPSHOT Snapshot;

    if (Device == NULL || pCollectDbgInfo == NULL ||
        pCollectDbgInfo->pBuffer == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pCollectDbgInfo->BufferSize < sizeof(*Snapshot)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    Snapshot = (PAPPLE_DISPLAY_DEBUG_SNAPSHOT)pCollectDbgInfo->pBuffer;
    if (pCollectDbgInfo->pExtension != NULL) {
        RtlZeroMemory(pCollectDbgInfo->pExtension,
                      sizeof(*pCollectDbgInfo->pExtension));
    }
    AppleDisplayCaptureDebugSnapshot(Device, pCollectDbgInfo->Reason,
                                     Snapshot);
    return STATUS_SUCCESS;
}
