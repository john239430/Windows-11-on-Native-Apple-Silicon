/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_H
#define ASI_APPLE_DISPLAY_H

/*
 * AppleDisplay: WDDM 1.2 kernel-mode display-only driver (KMDOD) for the
 * J414s (MacBook Pro 14" M2 Pro, T6020) inherited framebuffer --
 * rung (a) of docs/j414s-display-driver.md.
 *
 * STATUS: hardware reached a 0.3.7 problem-43 StartDevice failure; the exact
 * v3 postmortem is pending, with separate-adapter POST ownership the leading
 * source-audit hypothesis. The 0.3.9 retained-DART fallback and durable start
 * telemetry compile and are host-tested but still await hardware proof.
 *
 * The driver binds ACPI\NTAS0070 (proposed ACPI display device, see
 * integration/hardware/m2-pro/display/) and takes over the boot
 * framebuffer via the documented POST-display path when available. If the
 * OS has no POST record for this separate adapter, a resource-backed instance
 * accepts exactly one read-only-discovered physical run shared by retained
 * DCP SID5 and DISP0 SID0 roots. The packaged default sends no DCP traffic;
 * a device software-key gate can activate polling RTKit/AFK/iboot later.
 */

/*
 * The embedded AppleDisplay object is part of AppleAgxWddm's public in-memory
 * ABI: the outer miniport embeds APPLE_DISPLAY_DEVICE while AppleDisplay.c is
 * compiled as a separate translation unit and dereferences that storage.
 * WDK 26100 defaults an otherwise undefined DXGKDDI_INTERFACE_VERSION to
 * WDDM 3.2, and DXGKRNL_INTERFACE grows at nearly every revision boundary --
 * WDDM 2.1 alone appends DxgkCbMultiPlaneOverlayDisabled and
 * DxgkCbMitigatedRangeUpdate.  Letting only the library translation unit take
 * a different revision shifts every field after DxgkInterface (including
 * Started) relative to the outer miniport.  That is not theoretical: a live
 * mismatch shifted Started and made three impossible NULL/state predicates
 * return STATUS_INVALID_PARAMETER during unified StartDevice.
 *
 * Pin before the first WDK include in embedded mode.  The standalone KMDOD
 * keeps its independently selected interface; only the shared-object ABI is
 * constrained, and it is constrained to whatever AGXW_DDI_INTERFACE_VERSION
 * in drivers/AppleAgxWddm/km/AppleAgxWddm.h says -- currently 0x6003, WDDM
 * 2.1.  THESE TWO NUMBERS MUST MOVE TOGETHER.  Layering forbids including the
 * miniport header from here, so the value is defined unconditionally below and
 * AppleAgxWddm.h static-asserts it against its own pin; that assertion is the
 * mechanism that makes them move together, not this comment.
 */
#define APPLE_DISPLAY_EMBEDDED_DDI_INTERFACE_VERSION 0x9006
#if defined(APPLE_DISPLAY_EMBEDDED_LIBRARY) || defined(APPLE_AGX_WDDM_H)
#if defined(DXGKDDI_INTERFACE_VERSION)
#if DXGKDDI_INTERFACE_VERSION != APPLE_DISPLAY_EMBEDDED_DDI_INTERFACE_VERSION
#error Embedded AppleDisplay must use the enclosing WDDM 2.4 DDI layout
#endif
#else
#define DXGKDDI_INTERFACE_VERSION \
    APPLE_DISPLAY_EMBEDDED_DDI_INTERFACE_VERSION
#endif
#endif

#include <ntddk.h>
#include <dispmprt.h>

#include "AppleDisplayModeCore.h"
#include "AppleDisplayBrightnessCore.h"
#include "AppleDisplayEdidCore.h"
#include "AppleDisplayPresentCore.h"
#include "AppleDisplayScanoutMapCore.h"
#include "AppleDisplayScanoutStateCore.h"
#include "AppleDisplayIsrCore.h"
#include "AppleDisplayGpuInterface.h"
#include "AppleDisplayDiagnostics.h"
#include "AppleDisplayStartTelemetry.h"
#include "AppleDisplayRuntimeTelemetry.h"
#include "AppleDisplayModeSetCensus.h"
#include "AppleDisplayDcpPlatform.h"

#define APPLE_DISPLAY_POOL_TAG 'psiD' /* 'Disp' */
#define APPLE_DISPLAY_SCANOUT_POOL_TAG 'ocSD' /* 'DSco' */

/* Single source, single target, single child: the internal panel. */
#define APPLE_DISPLAY_VIDPN_SOURCE_COUNT 1u
#define APPLE_DISPLAY_CHILD_COUNT        1u
#define APPLE_DISPLAY_CHILD_UID          0u
#define APPLE_DISPLAY_VIDPN_SOURCE_ID     0u
#define APPLE_DISPLAY_VIDPN_TARGET_ID     0u

/* Pointer DDIs retain only cursor-local intent. A single paced PASSIVE worker
 * folds the latest state into DCP's atomic overlay transaction, so pointer
 * input never waits for or mutates the primary display transaction lane. */
#define APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED 1

typedef struct _APPLE_DISPLAY_SCANOUT {
    LIST_ENTRY ListEntry;
    struct asi_disp_scanout_mapping Mapping;
    uint32_t Width;
    uint32_t Height;
    uint32_t Stride;
    uint32_t Format;
    uint64_t LastPresentedEpoch;
    BOOLEAN V3Tracked;
    BOOLEAN CleanupOnly;
} APPLE_DISPLAY_SCANOUT, *PAPPLE_DISPLAY_SCANOUT;


typedef struct apple_display_debug_snapshot APPLE_DISPLAY_DEBUG_SNAPSHOT,
    *PAPPLE_DISPLAY_DEBUG_SNAPSHOT;

typedef struct _APPLE_DISPLAY_DEVICE {
    PDEVICE_OBJECT PhysicalDeviceObject;
    DXGKRNL_INTERFACE DxgkInterface;
    DXGK_DEVICE_INFO DeviceInfo;

    /* Optional exact J414s DCP/DART platform resources. */
    APPLE_DISPLAY_DCP_PLATFORM DcpPlatform;
    struct asi_disp_dcp_resource_inventory EmbeddedResourceInventory;
    BOOLEAN EmbeddedResourceInventoryReady;
    /* A full WDDM host combines AGX and DCP work in one DPC and owns the
     * single DxgkCbNotifyDpc call after both halves drain. */
    BOOLEAN EmbeddedSuppressNotifyDpc;

    /* Inherited framebuffer, from DxgkCbAcquirePostDisplayOwnership. */
    DXGK_DISPLAY_INFORMATION PostDisplayInfo;
    BOOLEAN PostDisplayOwned;
    BOOLEAN InheritedFallbackActive;
    struct apple_display_start_telemetry_v1 StartTelemetry;
    /* Present/visibility-path counters, mutated only under DcpRuntimeLock and
     * published (outside the lock, PASSIVE only) as the durable
     * AppleDisplayRuntimeTelemetryV1 record. publish_failures is the one
     * field also touched interlocked from the publish path itself. */
    struct apple_display_runtime_telemetry_v1 RuntimeTelemetry;

    /* CPU mapping of the scanout (write-combined). */
    VOID *FrameBufferVa;
    SIZE_T FrameBufferLength;
    struct asi_disp_surface FrameBuffer;

    /* Synthesized EDID (byte-identical to Mu SimpleFbDxe's, host-tested). */
    UINT8 Edid[ASI_DISP_EDID_SIZE];
    struct asi_disp_timing NativeTiming;
    /* One fixed WDDM/DCP refresh contract for the current StartDevice epoch.
     * The EDID remains the byte-exact 60 Hz firmware compatibility block; the
     * driver-origin target/monitor mode and AGX vblank timer use these values. */
    uint32_t ActiveRefreshHz;
    uint32_t ActiveRefreshMilliHz;
    uint32_t ActiveVsyncPeriod100ns;
    uint32_t ActiveDcpTimingFps16_16;
    BOOLEAN ActiveFixed120Enabled;
    volatile LONG RefreshResumeSuccessCount;
    volatile LONG RefreshResumeRateMismatchCount;
    volatile LONG RefreshResumeLastStatus;
    volatile LONG RefreshResumeSelectedFps16_16;

    /* Current VidPN state. */
    BOOLEAN SourceVisible;
    D3DDDI_VIDEO_PRESENT_SOURCE_ID CommittedSourceId;
    BOOLEAN Committed;
    BOOLEAN BlankedForTopologyRelease;
    /* Monotonic: set at the FIRST successful CommitVidPn and NEVER cleared --
     * NOT even by a NumPaths==0 display release (which does clear Committed).
     * dxgkrnl re-runs EnumVidPnCofuncModality on the still-live committed path
     * after such a release, and any pfnUpdatePathSupportInfo call against the
     * live committed path bugchecks 0x113/Arg1=0x1c.  Gating the cofunc support
     * update on this flag (instead of Committed, which toggles back to FALSE
     * during re-negotiation) closes that hole. */
    BOOLEAN HasEverCommitted;
    /* Monotonic "dxgkrnl now treats source0/target0 as a LIVE path" flag, the
     * gate that finally fixes the 0x113.  0.1.183's crash dump + surviving
     * flushed telemetry proved: pfnUpdatePathSupportInfo is REQUIRED pre-commit
     * (it clears the unrealizable RotationSupport.Offset0 the inherited path
     * carries, without which DMM re-enumerates forever -- measured as 30 enums
     * / 0 commits) but FATAL once the path is live (dxgkrnl rotation setter
     * +0x24888 bugchecks 0x113/0x1c on any call to a live path).  HasEverCommitted
     * was the right gate but was set ONLY inside CommitVidPn's
     * Started && FrameBuffer.base!=NULL block, so a commit that validated the
     * path yet had no library framebuffer (the embedded AppleAgxWddm case) left
     * it FALSE and the post-commit re-enum still fired the fatal call.
     * PathEverLive is instead set the instant ANY liveness signal validates,
     * BEFORE every framebuffer check, from CommitVidPn (path/mode validated),
     * SetVidPnSourceVisibility(TRUE), PresentDisplayOnly and
     * UpdateActiveVidPnPresentPath -- so the gate engages even when the
     * library framebuffer is absent.  Never cleared. */
    BOOLEAN PathEverLive;
    /* Fixed-panel connection state.  The production path publishes connected
     * synchronously with successful StartDevice; the timer/DPC storage remains
     * only for teardown-safe experimentation and is never armed at boot. */
    volatile LONG ChildConnected;
    volatile LONG ChildConnectState;
    volatile LONG ChildConnectLastStatus;
    KTIMER ChildConnectTimer;
    KDPC ChildConnectTimerDpc;
    EX_RUNDOWN_REF ChildConnectRundown;
    volatile LONG ChildConnectRundownCompleted;
    /* Diagnostic: counts pfnUpdatePathSupportInfo calls this StartDevice epoch. */
    volatile LONG DbgSupportSeq;
    BOOLEAN FullscreenPresentPending;
    /* D3DKMDT_VIDPN_PRESENT_PATH_ROTATION, atomically published because the
     * bugcheck callbacks cannot take DcpRuntimeLock. */
    volatile LONG CurrentRotation;
    DEVICE_POWER_STATE AdapterPowerState;


    /* Outstanding users of GUID_APPLE_DISPLAY_GPU_INTERFACE. */
    volatile LONG InterfaceReferenceCount;

    /* Brightness v1 state is protected by DcpRuntimeLock.  Desired survives
     * adapter/child D3 and is replayed through the next accepted A408 after
     * D0. Applied is diagnostic truth, never optimistic bookkeeping. */
    uint32_t BrightnessMaximumNits;
    uint32_t DesiredBrightnessPercent;
    uint32_t DesiredBrightnessNits;
    uint32_t DesiredBrightnessDac;
    uint32_t AppliedBrightnessPercent;
    uint32_t AppliedBrightnessNits;
    uint32_t AppliedBrightnessDac;
    BOOLEAN BrightnessV1Configured;
    BOOLEAN BrightnessInterfaceEnabled;
    BOOLEAN BrightnessUpdatePending;
    /* v2/v3 brightness policy, packed into the byte of padding that already
     * followed the three BOOLEANs above.  Growing this structure is not free:
     * AGXW_ADAPTER embeds it, and that adapter has pinned crash-forensics
     * offset asserts, so a wider field here breaks the held-TDR decoder.
     *   bit 0    : SmoothBrightness requested (v2 SetBrightnessState)
     *   bits 1-3 : DXGK_BACKLIGHT_OPTIMIZATION_LEVEL (0..4)
     * Protected by DcpRuntimeLock. */
    UCHAR BrightnessPolicy;

    /* Serializes all polling DCP traffic and both dynamic DART allocators.
     * ScanoutList contains only validated opaque v2 handles. */
    FAST_MUTEX DcpRuntimeLock;
    LIST_ENTRY ScanoutList;
    struct asi_disp_scanout_state ScanoutState;
    BOOLEAN ScanoutQuiescing;
    BOOLEAN ScanoutQuiesced;

    /* v3 completion publication.  RTKit event capture is protected by the
     * spin lock and external callbacks are always invoked after releasing it
     * and DcpRuntimeLock.  The callback gate's high bit is CLOSED and its low
     * bits count callbacks already in flight, making unregister synchronous. */
    KSPIN_LOCK PresentEventLock;
    struct apple_display_present_completion
        PresentEvents[ASI_DISP_SWAP_MAX_TRACKED];
    ULONG PresentEventHead;
    ULONG PresentEventTail;
    ULONG PresentEventCount;
    volatile LONG PresentCallbackGate;
    APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK PresentCallback;
    PVOID PresentCallbackContext;

    /* Inbound DCP mailbox traffic captured at DIRQL and drained by the DPC.
     * Single-producer (ISR) / single-consumer (DPC); no lock, by construction.
     * Only ever populated on a firmware build that publishes the interrupts,
     * which is not the default -- see docs/j414s-display-driver.md SS7. */
    struct asi_disp_isr_ring IsrRing;
    /* Every ISR entry, including those that turn out not to be ours. Non-zero
     * is the single fact that answers "are these AIC lines deliverable to a
     * display-only miniport at all", which no amount of offline work can. */
    volatile ULONG IsrEntries;
    /* Entries where the I2A FIFO was empty: one of the four non-inbound lines
     * (932/933/934) fired, or the polling path had already drained it. */
    volatile ULONG IsrEntriesNotOurs;
    volatile ULONG IsrMessagesObserved;
    volatile ULONG IsrLastEndpoint;

    /* True only after an opt-in, fully successful RTKit/iboot takeover. */
    BOOLEAN DcpTakeoverActive;
    BOOLEAN Started;
    /* Set only by AppleDisplayProbeSwapCompletion, and only after a real D589
     * was observed for a swap this driver submitted.  Gates the polled
     * completion capability so it is reported as evidence, not as hope. */
    BOOLEAN D589CompletionProven;

} APPLE_DISPLAY_DEVICE, *PAPPLE_DISPLAY_DEVICE;

#if !defined(APPLE_DISPLAY_EMBEDDED_LIBRARY)
DRIVER_INITIALIZE DriverEntry;
#endif

/* DxgkDdi* prototypes live in AppleDisplay.c only; nothing else links
 * against this module. */

/* Arm or disarm the ISR-owned mailbox handoff. Call with TRUE only once the
 * owning miniport's interrupt routine will actually forward to
 * AppleDisplayLibraryInterruptRoutine, and with FALSE before it stops. */
VOID AppleDisplayLibraryArmIsrRing(const PVOID Context, BOOLEAN Arm);

/* Call from the owning miniport's ISR when an interrupt arrives on a message
 * other than the GPU doorbell, i.e. when the DCP line really fired. */
VOID AppleDisplayLibraryObserveIsrDelivery(VOID);

#endif
