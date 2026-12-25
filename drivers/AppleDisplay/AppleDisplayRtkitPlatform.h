/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_RTKIT_PLATFORM_H
#define ASI_APPLE_DISPLAY_RTKIT_PLATFORM_H

#include <ntddk.h>

#include "AppleDisplayDirectV3Diagnostics.h"
#include "AppleDisplayDartPlatform.h"
#include "AppleDisplaySwapCore.h"
#include "../AppleDcp/AppleDcpDcpepRuntimeCore.h"
#include "../AppleDcp/AppleDcpIomfbCore.h"
#include "../AppleDcp/AppleDcpAfkTransportCore.h"
#include "../AppleDcp/AppleDcpIbootRuntimeCore.h"
#include "../AppleDcp/AppleDcpIbootPolicyCore.h"
#include "../AppleDcp/AppleDcpRtkitTransportCore.h"

/*
 * IOMFB AP-client mode selector, read from the device driver key at
 * StartDevice (never cached across boots). Default is IBOOT, which can retain
 * the inherited framebuffer but does not advertise direct multi-buffer
 * retirement. IOMFB runs the full first_client_open bring-up so dcpep D589
 * swap_complete can be delivered and proved before direct scanout is enabled.
 * Any read failure, wrong type/length, or unknown value resolves to IBOOT,
 * because a driver that cannot read its own configuration must not guess
 * (the AgxwReadStartMode principle, km/AppleAgxWddmProbe.c:25). */
enum apple_display_dcp_client_mode {
    APPLE_DISPLAY_DCP_CLIENT_IBOOT = 0,
    APPLE_DISPLAY_DCP_CLIENT_IOMFB = 1,
};

#define APPLE_DISPLAY_ASC_POLL_LIMIT 4096u
/* Bounded poll ceiling for iboot/RTKit command completion.
 *
 * Do NOT raise this to "fix" the 120 Hz takeover timeout. Measured on 0.1.401:
 * at 4096 a fixed-120 takeover times out and the driver falls back cleanly to
 * POST-only scanout (DISPLAY_SCANOUT mode=1, device still healthy); at 65536
 * the same boot instead ends with the devnode in Error. Waiting longer does
 * not make DCP answer the 120 Hz mode set -- it only converts a graceful
 * degrade into a failed device. The real work is in the mode-set sequence,
 * not the deadline. */
#define APPLE_DISPLAY_RTKIT_POLL_LIMIT 4096u
#define APPLE_DISPLAY_IBOOT_NO_MESSAGE_STALL_US 50u
#define APPLE_DISPLAY_IBOOT_POLL_LIMIT 40000u
#define APPLE_DISPLAY_SYSTEM_EP_POLL_LIMIT 2000u
#define APPLE_DISPLAY_HPD_RETRY_COUNT 20u

enum apple_display_dcp_boot_stage {
    APPLE_DISPLAY_DCP_BOOT_NOT_STARTED = 0,
    APPLE_DISPLAY_DCP_BOOT_RTKIT = 1,
    APPLE_DISPLAY_DCP_BOOT_ENDPOINT = 2,
    APPLE_DISPLAY_DCP_BOOT_AFK_START = 3,
    APPLE_DISPLAY_DCP_BOOT_AFK_HANDSHAKE = 4,
    APPLE_DISPLAY_DCP_BOOT_SERVICE = 5,
    APPLE_DISPLAY_DCP_BOOT_POWER = 6,
    APPLE_DISPLAY_DCP_BOOT_HPD = 7,
    APPLE_DISPLAY_DCP_BOOT_TIMING = 8,
    APPLE_DISPLAY_DCP_BOOT_COLOR = 9,
    APPLE_DISPLAY_DCP_BOOT_SET_MODE = 10,
    APPLE_DISPLAY_DCP_BOOT_SET_SURFACE = 11,
    APPLE_DISPLAY_DCP_BOOT_READY = 12,
};

typedef VOID (*PAPPLE_DISPLAY_RTKIT_SWAP_EVENT_CALLBACK)(
    _In_opt_ PVOID Context,
    _In_ const struct asi_disp_swap_event *Event);

/* IOMFB bring-up breadcrumb sink, installed by the device layer (which owns
 * the PDO and therefore the registry key).  Called immediately BEFORE each
 * chain step; the implementation must persist and flush durably so a step
 * that never returns is still readable on the next boot.  Chain/step values
 * are ASI_DCP_IOMFB_NOTE_* / enum asi_dcp_iomfb_open_step. */
typedef VOID (*PAPPLE_DISPLAY_IOMFB_BREADCRUMB)(
    _In_opt_ PVOID Context, _In_ uint32_t Chain, _In_ uint32_t Step);

/* Cursor state that has passed A408 acceptance.  The device layer uses this
 * acknowledgement, rather than command admission, to retire its WDDM intent
 * generation and to identify the mapped image that firmware now owns. */
typedef struct _APPLE_DISPLAY_ACCEPTED_CURSOR {
    uint64_t Generation;
    uint64_t DeviceAddress;
    uint32_t SrcX;
    uint32_t SrcY;
    uint32_t DstX;
    uint32_t DstY;
    uint32_t RectWidth;
    uint32_t RectHeight;
    BOOLEAN Valid;
    BOOLEAN Visible;
} APPLE_DISPLAY_ACCEPTED_CURSOR, *PAPPLE_DISPLAY_ACCEPTED_CURSOR;

/* RTKit application endpoint 0x20, the DCP "system" AFK endpoint
 * (Linux SYSTEM_ENDPOINT, systemep.c; m1n1 DCP_SYSTEM_ENDPOINT,
 * src/dcp/system_ep.c:16). */
#define ASI_DCP_SYSTEM_ENDPOINT 0x20u

typedef struct _APPLE_DISPLAY_RTKIT_PLATFORM {
    PUCHAR CpuRegisters;
    SIZE_T CpuRegisterLength;
    PUCHAR MailboxRegisters;
    SIZE_T MailboxRegisterLength;
    PAPPLE_DISPLAY_DART_PLATFORM Dart;
    struct ntasi_asc_transport Asc;
    struct asi_dcp_rtkit_transport Transport;
    struct asi_dcp_afk_transport IbootAfk;
    /*
     * The DCP SYSTEM endpoint (0x20), IOMFB mode only.  Every reference
     * client that runs the IOMFB AP chain brings this endpoint up BEFORE
     * start_signal: Linux dcp_start() calls systemep_init unconditionally
     * (dcp.c:519-522) and m1n1's experiments/dcp.py does start_ep(0x20) and
     * waits for the "system" service before the manager chain.  The DCP
     * firmware announces its "system" and "powerlog-service" EPIC
     * services here; a client that never starts the endpoint leaves those
     * announcements nowhere to go.  This AP side only completes the AFK
     * handshake and then consumes (drains) everything the endpoint sends;
     * no service command is ever issued.  Strictly optional: bring-up
     * failure is recorded in SystemEpStatus and the chain proceeds, and
     * the default IBOOT boot never starts it.
     */
    struct asi_dcp_afk_transport SystemAfk;
    struct asi_dcp_iboot_runtime Iboot;
    struct asi_dcp_dcpep_runtime Dcpep;
    struct ntasi_rtkit_shared_buffer DcpepShared;
    /*
     * The IOMFB AP client.  Populated only when DcpClientMode == IOMFB and
     * the dcpep transport initialized; otherwise entirely dormant, so a
     * default (IBOOT) boot never runs a line of it.  IomfbClientActive gates
     * whether an inbound non-swap dcpep callback is routed to the client
     * (during the A401 boot storm and afterwards).
     */
    enum apple_display_dcp_client_mode DcpClientMode;
    struct asi_dcp_iomfb_client Iomfb;
    /* On-demand DART allocations the storm's memory callbacks own.  Released
     * only after firmware quiesce; DCP may reference them until then. */
    struct _APPLE_DISPLAY_IOMFB_MAPPING *IomfbMappings;
    uint32_t IomfbMappingCount;
    uint32_t IomfbMappingCapacity;
    /*
     * D201 map_piodma support (IOMFB mode only; both NULL in IBOOT mode and
     * whenever disp0_dart stream 4 was not adoptable, in which case D201
     * keeps its safe reject path).
     *
     * PiodmaMapDart is the DART platform whose handoff runtime piodma
     * mappings are WRITTEN into.  PiodmaSidDart is the stream-4 attach and
     * is what TLB invalidations must name.  When stream 4 has its own root,
     * both point at the same (piodma) platform and its runtime's own
     * invalidate op suffices.  When iBoot pointed stream 4 at the SAME root
     * as stream 0, writing through a second runtime over that shared root
     * would double-claim L1 slots, so mappings are routed through the
     * scanout platform's runtime instead -- whose invalidate names SID 0
     * only, which is why the map/unmap ops issue one extra SID-4
     * invalidation through PiodmaSidDart afterwards.
     */
    PAPPLE_DISPLAY_DART_PLATFORM PiodmaMapDart;
    PAPPLE_DISPLAY_DART_PLATFORM PiodmaSidDart;
    BOOLEAN SystemAfkInitialized;
    BOOLEAN SystemAfkStarted;
    /* TRUE only while the IOMFB open chain runs: the dcpep pump busy-waits
     * (KeStallExecutionProcessor) instead of tick-sleeping, reclaiming the
     * 1-15.6 ms per-poll quantisation that dominated the measured 4600 ms
     * bring-up.  Never set on the present path or in IBOOT mode. */
    BOOLEAN DcpepPumpSpin;
    /* Outcome of the optional system-endpoint bring-up this boot:
     * STATUS_NOT_SUPPORTED = never attempted (IBOOT mode),
     * STATUS_NOT_FOUND = endpoint not advertised/startable,
     * STATUS_IO_TIMEOUT / STATUS_DEVICE_PROTOCOL_ERROR = AFK handshake
     * failed, STATUS_SUCCESS = endpoint up and draining. */
    NTSTATUS SystemEpStatus;
    /* EPIC messages consumed from the system endpoint (announcements,
     * reports).  Nonzero proves the firmware is actually using it. */
    uint32_t SystemRxDrained;
    BOOLEAN IomfbClientActive;
    /*
     * TRUE once an attempted IOMFB bring-up failed (deadline or protocol) in
     * this boot.  The dcpep transport stays alive so inbound callbacks keep
     * being answered (the runtime refuses new CALLS on its own via
     * channel_dirty when the failure was a deadline abandonment), but every
     * optional dcpep call the boot would otherwise make -- the boot-time
     * A407 above all -- is skipped, and the panel is carried entirely by the
     * proven iboot endpoint.  Never set in IBOOT mode.
     */
    BOOLEAN IomfbBringUpFailed;
    /* Wall-clock cost of the A401..A411 chain, for the driver-key diag. */
    uint32_t IomfbOpenElapsedMs;
    PAPPLE_DISPLAY_IOMFB_BREADCRUMB IomfbBreadcrumb;
    PVOID IomfbBreadcrumbContext;
    /*
     * Swap lifetime and retirement state, fed by the dcpep callbacks D589
     * (complete) and D592 (abort). While the mailbox is polled these are
     * updated from inside a dcpep call on the submitting thread; once the
     * mailbox interrupt is connected they move to the DPC. See
     * docs/j414s-display-driver.md SS4 and SS7.
     */
    struct asi_disp_swap_tracker Swap;
    PAPPLE_DISPLAY_RTKIT_SWAP_EVENT_CALLBACK SwapEventCallback;
    PVOID SwapEventContext;
    /*
     * The observed D589 input length and which candidate layout it matched.
     * This is the single most valuable datum a hardware run can produce: it
     * resolves the m1n1/Asahi payload conflict outright
     * (docs/j414s-display-driver.md SS9.2). Zero means no D589 has ever been
     * seen, which is itself the answer to "is the completion path live?".
     */
    uint32_t SwapCompleteInputSize;
    uint32_t SwapCompleteLayout;
    uint32_t SwapId;
    uint32_t TimingCount;
    uint32_t ColorCount;
    /* Exact 16.16 rate copied from the firmware timing entry accepted by
     * SET_MODE.  Zero means no timing is currently selected. */
    uint32_t SelectedTimingFps16_16;
    uint64_t SurfaceDva;
    uint32_t SurfaceStride;
    uint32_t SurfaceWidth;
    uint32_t SurfaceHeight;
    uint64_t CurrentSurfaceToken;
    uint64_t CurrentSurfaceDva;
    uint32_t CurrentSurfaceStride;
    uint32_t CurrentSurfaceWidth;
    uint32_t CurrentSurfaceHeight;
    /* Desired A408 backlight state.  Initialization preserves m1n1's
     * historical 99-nit value; setters only mark it dirty, and a successful
     * A408 is the sole operation that clears the dirty bit. */
    uint32_t BrightnessDac;
    BOOLEAN BrightnessUpdatePending;
    uint32_t BootStage;
    volatile LONG Crashed;
    BOOLEAN CpuWasRunning;
    BOOLEAN Initialized;
    BOOLEAN BootAttempted;
    BOOLEAN Booted;
    BOOLEAN IbootAfkInitialized;
    BOOLEAN IbootAfkStarted;
    BOOLEAN IbootInitialized;
    BOOLEAN IbootReady;
    BOOLEAN DcpepAllocated;
    BOOLEAN DcpepReady;
    /* The startup surface clear is a one-shot.  Asahi's dcp->surfaces_cleared:
     * the inherited boot framebuffer in surface 0 sticks around until one swap
     * carries IOMFB_SET_BACKGROUND|0x7, and repeating it on every present is
     * what makes DCP ack a swap it never completes. */
    BOOLEAN SurfacesCleared;
    /* The iBoot SET_SURFACE pipeline, one deep.
     *
     * SET_SURFACE is a synchronous EPIC command, so its return acknowledges
     * command processing. It does not prove the physical scanout lifetime
     * boundary and is never advertised as exact retirement. Asahi uses D589
     * for that boundary after a full IOMFB client bring-up.
     *
     * Retirement lags by exactly one swap on purpose. A reply proves DCP
     * processed the command; it does not prove the scanout hardware has
     * latched the new address, which can wait for the next vblank. Declaring
     * swap N-1 retired when SET_SURFACE(N) returns puts a whole command
     * round-trip between "stopped being the target" and "safe to reuse",
     * at a cost of one extra buffer in a rotation that already has 2-3. */
    /*
     * Set only once the IOMFB AP client session exists (A401 start_signal ->
     * boot callback storm -> A456 first_client_open).  Until then dcpep can
     * accept A407/A408 and will never emit D589, because swap_complete is
     * delivered to a client session that was never created -- so presenting
     * over dcpep strands every SetAddress generation.  Gate the dcpep present
     * path on this, not on DcpepReady, which only proves the transport works.
     */
    BOOLEAN IomfbClientOpen;
    BOOLEAN IbootSwapPipelined;
    uint32_t IbootPreviousSwapId;
    /* STATUS_SUCCESS only after endpoint 0x37 acknowledged SetShmem with
     * InitComplete.  Optional-path failures are retained even though iBoot
     * takeover continues at 60 Hz. */
    NTSTATUS DcpepInitStatus;
    /* Post-AFK timing-stage latch. The registry policy is passed to Boot and
     * copied here only after both endpoint handshakes and IOMFB client-open;
     * no refresh policy may perturb RTKit/DCPEP startup. */
    BOOLEAN Fixed120Enabled;
    BOOLEAN Hpd;
    BOOLEAN SurfaceConfigured;
    /* True only after firmware accepted CurrentSurface in the powered epoch.
     * A POWER=TRUE acknowledgement alone is not publication. */
    BOOLEAN SurfacePublished;
    BOOLEAN PanelPowered;
    BOOLEAN RetirementBarrierReady;
    /* A physical DCP stop completed while the exact inherited framebuffer
     * remained the only possible scanout. This survives cleanup-release
     * retries even when an iBoot or AFK DART invalidation fails afterward. */
    BOOLEAN InheritedScanoutRetained;
    /* All post-stop buffer and AFK releases completed. Swap.quiesced is only
     * the physical retirement proof and may become true earlier. */
    BOOLEAN QuiesceComplete;
} APPLE_DISPLAY_RTKIT_PLATFORM, *PAPPLE_DISPLAY_RTKIT_PLATFORM;

/* Initializes callbacks and reads CPU state; sends no mailbox traffic. */
NTSTATUS AppleDisplayRtkitPlatformPrepare(
    _Out_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_reads_bytes_(RegisterLength) PUCHAR RegisterBase,
    _In_ SIZE_T RegisterLength,
    _Inout_ PAPPLE_DISPLAY_DART_PLATFORM Dart);

/* PASSIVE_LEVEL normally, or APC_LEVEL while the caller owns its serialization
 * fast mutex. Performs bounded wake/HELLO/EPMAP, endpoint-0x23 AFK service
 * discovery, HPD polling, mode discovery/selection, SET_MODE, and SET_SURFACE.
 * The caller must quiesce after every failed boot attempt. */
NTSTATUS AppleDisplayRtkitPlatformBoot(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ BOOLEAN Fixed120Requested);

NTSTATUS AppleDisplayRtkitPlatformConfigureSurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height);

/* PASSIVE_LEVEL normally, or APC_LEVEL while the caller owns its serialization
 * fast mutex. Synchronously submits SET_SURFACE for an already paired-DART-
 * mapped linear BGRA surface. Success is command acceptance, not scanout
 * completion. The boot/inherited surface configuration is not changed, so
 * resume and explicit restore remain fail-safe. */
NTSTATUS AppleDisplayRtkitPlatformPublishSurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height);

/* Same v2 publication path, named separately only so diagnostics can identify
 * a SetVidPnSourceVisibility ownership handoff. */
NTSTATUS AppleDisplayRtkitPlatformPublishVisibilitySurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height);

/* v3 dcpep present. A nonzero host token is returned after durable admission.
 * One A407/A408 command owns the wire while later requests wait in a bounded
 * FIFO. The per-DCP-id ownership survives through D589/D592 or physical
 * quiesce, so command serialization does not add a frame of retirement delay. */
NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceV3(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint64_t SurfaceToken, _Out_ uint32_t *OutSwapId);

/* Behavior-identical v3 publication entry used only by the one-shot startup
 * completion probe so its transaction origin remains distinguishable. */
NTSTATUS AppleDisplayRtkitPlatformPublishProbeSurfaceV3(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint64_t SurfaceToken, _Out_ uint32_t *OutSwapId);

/* Atomically republish the current primary with an optional zpos-1 cursor.
 * This is available only through the IOMFB/DCPEP A408 path; it never pretends
 * the legacy one-surface SET_SURFACE command can blend. On failure the
 * previous cursor state remains the software truth. */
NTSTATUS AppleDisplayRtkitPlatformPublishCursor(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t Generation,
    _In_ BOOLEAN Visible, _In_ uint64_t DeviceAddress,
    _In_ uint32_t Width, _In_ uint32_t Height, _In_ uint32_t Stride,
    _In_ uint32_t SrcX, _In_ uint32_t SrcY,
    _In_ uint32_t DstX, _In_ uint32_t DstY,
    _In_ uint32_t RectWidth, _In_ uint32_t RectHeight,
    _Out_ PBOOLEAN Admitted);
/* Update the staged zpos-1 cursor state in-place so the immediately following
 * primary PublishSurfaceV3 carries the latest cursor position/shape atomically
 * with zero extra DCP swap RPCs. Caller holds DcpRuntimeLock. */
NTSTATUS AppleDisplayRtkitPlatformStageCursorLocked(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t Generation,
    _In_ BOOLEAN Visible, _In_ uint64_t DeviceAddress,
    _In_ uint32_t Width, _In_ uint32_t Height, _In_ uint32_t Stride,
    _In_ uint32_t SrcX, _In_ uint32_t SrcY,
    _In_ uint32_t DstX, _In_ uint32_t DstY,
    _In_ uint32_t RectWidth, _In_ uint32_t RectHeight);

/* Snapshot acceptance and whether DesiredGeneration is still owned by an
 * active/coalesced transaction.  The caller serializes this with the DCP
 * runtime lock, so no additional platform lock is required. */
VOID AppleDisplayRtkitPlatformQueryCursorPublication(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DesiredGeneration,
    _Out_ PAPPLE_DISPLAY_ACCEPTED_CURSOR Accepted,
    _Out_ PBOOLEAN Pending,
    _Out_ uint64_t *RejectedGeneration);

/* PASSIVE_LEVEL normally, or APC_LEVEL under the caller's serialization fast
 * mutex. Brightness is part of A408, so this republishes the currently
 * selected surface rather than inventing a second transport. */
NTSTATUS AppleDisplayRtkitPlatformApplyBrightness(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint32_t BrightnessDac);

/* DcpRuntimeLock held. Queued and command-stage ownership exists before
 * SwapCore has a firmware id, so retirement and cursor writes must consult
 * both layers. */
BOOLEAN AppleDisplayRtkitPlatformSurfaceClaimed(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t SurfaceToken);

BOOLEAN AppleDisplayRtkitPlatformCursorClaimed(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t CursorDeviceAddress);

VOID AppleDisplayRtkitPlatformSetSwapEventCallback(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_opt_ PAPPLE_DISPLAY_RTKIT_SWAP_EVENT_CALLBACK Callback,
    _In_opt_ PVOID Context);

/*
 * DIRQL-safe mailbox primitives for the ISR. These deliberately bypass the
 * ASC transport: that layer polls, takes callbacks, and assumes it can spin,
 * none of which is legal at DIRQL. They touch only two MMIO registers and no
 * driver state beyond the mapping pointer.
 *
 * Peek reports whether the I2A FIFO has a message. Receive takes exactly one
 * and is only valid immediately after Peek returned TRUE; reading an empty
 * FIFO returns undefined data on this mailbox.
 *
 * These are the ONLY functions in this driver callable above DISPATCH_LEVEL.
 */
BOOLEAN AppleDisplayRtkitPlatformIsrPeek(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

VOID AppleDisplayRtkitPlatformIsrReceive(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _Out_ uint64_t *Payload, _Out_ uint32_t *Endpoint);

/* Lock-free crash flag query for the serialized adapter policy layer. */
BOOLEAN AppleDisplayRtkitPlatformHasCrashed(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

/* PASSIVE_LEVEL normally, or APC_LEVEL under the caller's serialization fast
 * mutex; valid after a successful Boot. */
NTSTATUS AppleDisplayRtkitPlatformSetPanelPower(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ BOOLEAN Power);

/* Restores m1n1's QUIESCED state, releases buffers, leaves ASC running. */
NTSTATUS AppleDisplayRtkitPlatformQuiesce(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

/* Stop transport while the proven inherited surface remains on scanout. */
NTSTATUS AppleDisplayRtkitPlatformQuiesceForHandoff(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

/* Failed Start only: no Windows scanout has been admitted. If an unresolved
 * iBoot command prevents POWER=FALSE, verify the exact inherited-only state
 * and use bounded physical DCP stop as the retirement proof. */
NTSTATUS AppleDisplayRtkitPlatformQuiesceFailedStart(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

/* PASSIVE receive worker terminal for a pushed dcpep command. Marks the live
 * command channel unusable and closes transaction admission before returning. */
VOID AppleDisplayRtkitPlatformFailDcpepCommand(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ int CoreStatus);

NTSTATUS AppleDisplayRtkitPlatformRelease(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);


/* Read-only probe of what DCP ACTUALLY advertises in its timing-mode list,
 * captured on every start regardless of the fixed-120 gate.
 *
 * Deliberately NOT stored in APPLE_DISPLAY_RTKIT_PLATFORM: that structure is
 * embedded in AGXW_ADAPTER, whose size and field offsets are a pinned
 * crash-forensics ABI, so widening it breaks the held-TDR decoder.  This is
 * diagnostic-only, one adapter per machine, so file-scope storage is enough. */
/* Last takeover step started (1 timing-select, 3 swap-epoch, 4 color-select,
 * 5 SET_MODE/A412, 6 native primary A407/A408, 7 SET_SURFACE). Names the
 * command DCP stopped answering when takeover returns STATUS_IO_TIMEOUT. */
uint32_t AppleDisplayRtkitTakeoverStepRead(void);

struct apple_display_iomfb_mode_diagnostics {
    int32_t catalog_status;
    uint32_t catalog_callbacks;
    uint32_t catalog_received;
    uint32_t catalog_complete;
    uint32_t modes_seen;
    uint32_t modes_rejected;
    uint32_t hz60_timing_id;
    uint32_t hz60_color_id;
    uint32_t hz60_fps_16_16;
    uint32_t hz60_use_timestamps;
    uint32_t hz120_timing_id;
    uint32_t hz120_color_id;
    uint32_t hz120_fps_16_16;
    uint32_t hz120_use_timestamps;
    uint32_t selected_timing_id;
    uint32_t selected_color_id;
    uint32_t selected_fps_16_16;
    uint32_t selected_use_timestamps;
    uint32_t a412_attempted;
    int32_t a412_core_status;
    NTSTATUS a412_status;
    uint32_t a412_firmware_result;
    uint32_t a412_elapsed_ms;
};

void AppleDisplayRtkitIomfbModeDiagnosticsRead(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _Out_ struct apple_display_iomfb_mode_diagnostics *Diagnostics);

void AppleDisplayRtkitTimingProbeRead(uint32_t *HighestFps16_16,
                                      uint32_t *HighestWidth,
                                      uint32_t *HighestHeight,
                                      uint32_t *NativeMatchFps16_16);

#endif

/* Wake a pump parked on the sub-tick timer event. Called from the display DPC
 * once the ISR has pushed, so a granted interrupt actually shortens the wait
 * instead of the pump serving out a sleep it no longer needs. */
VOID AppleDisplayDcpepPumpWake(VOID);

/* Hand the hardware I2A FIFO over to the ISR.
 *
 * While armed there is exactly ONE consumer of that FIFO, the ISR, and the
 * PASSIVE reader below becomes a pure ring reader that never touches hardware.
 * Two consumers cannot be made safe by ordering: the reader sees not-empty,
 * the ISR takes the message, the reader pops an emptied FIFO. NULL disarms and
 * restores direct hardware reads, which is the no-interrupt-grant path and the
 * path the firmware boot handshake runs on. */
struct asi_disp_isr_large_ring;
VOID AppleDisplayDcpepRingAttach(struct asi_disp_isr_large_ring *Ring);
BOOLEAN AppleDisplayDcpepRingIsArmed(VOID);

/* Record that the DCP line delivered an interrupt of its own. Arming waits on
 * this, because a granted vector that never fires is not a working interrupt
 * and must not be given ownership of the mailbox. */
VOID AppleDisplayDcpepRingObserveDelivery(VOID);

/* Swap-phase timing, file scope in AppleDisplayRtkitPlatform.c so the embedded
 * platform struct does not grow and no crash-decoder anchor moves. Read by the
 * miniport when it fills the paging diagnostics. */
/* Why a pushed A407 gave up. Zero is "never failed"; every value below names a
 * path that used to return silently and strand the present it belonged to. */
#define APPLE_DISPLAY_SWAP_START_FAIL_REPLY    1u
#define APPLE_DISPLAY_SWAP_START_FAIL_VALIDATE 2u
#define APPLE_DISPLAY_SWAP_START_FAIL_RESERVE  3u

/* How many DCP messages the ISR had to drop because the software ring was
 * full. Non-zero means the PASSIVE ring consumer is not keeping up; it used to
 * mean the machine was about to livelock. */
/* Why the display ISR declined a DCP interrupt. Vector 935 is level
 * triggered and this routine is its only consumer, so a gate that never
 * clears is fatal; the gate is bounded and these name it. */
#define APPLE_DISPLAY_ISR_GATE_NOT_READY     1u
#define APPLE_DISPLAY_ISR_GATE_NO_REGISTERS  2u
#define APPLE_DISPLAY_ISR_GATE_RING_UNARMED  3u
/* How long a gate may stay continuously up before the FIFO is drained anyway,
 * in 100 ns units. Five seconds.
 *
 * This is deliberately wall clock and not an entry count. The boot handshake
 * holds the gate while the line is asserted, so the ISR is re-entered at tens
 * of thousands per second and any count bound is crossed almost immediately --
 * 0.1.773 used 4096 and ate the handshake's replies, so the machine never
 * finished booting. Duration is what distinguishes a handshake from a
 * livelock. */
#define APPLE_DISPLAY_ISR_GATE_DRAIN_DELAY_100NS (5ULL * 10ULL * 1000ULL * 1000ULL)

extern volatile LONG64 AppleDisplayIsrGateSinceTime;

extern volatile LONG AppleDisplayIsrGatedEntries;
extern volatile LONG AppleDisplayIsrGateDiscards;
extern volatile LONG AppleDisplayIsrGateReason;
extern volatile LONG AppleDisplayIsrRingBackpressure;
extern volatile LONG64 AppleDisplaySwapStartFailures;
extern volatile LONG AppleDisplaySwapStartFailReason;
extern volatile LONG AppleDisplayCloseAdmissionsSite;
extern volatile LONG AppleDisplayCloseAdmissionsCount;

#define APPLE_DISPLAY_CLOSE_SITE_D589_MISS         1u
#define APPLE_DISPLAY_CLOSE_SITE_D592_ABORT        2u
#define APPLE_DISPLAY_CLOSE_SITE_D592_ABORT_MISS   3u
#define APPLE_DISPLAY_CLOSE_SITE_FAIL_PENDING      4u
#define APPLE_DISPLAY_CLOSE_SITE_TX_FINISH         5u
#define APPLE_DISPLAY_CLOSE_SITE_A407_FAIL         6u
#define APPLE_DISPLAY_CLOSE_SITE_A408_PUSH_FAIL    7u
#define APPLE_DISPLAY_CLOSE_SITE_A408_MALFORMED    8u
#define APPLE_DISPLAY_CLOSE_SITE_A408_ACCEPT_FAIL  9u
#define APPLE_DISPLAY_CLOSE_SITE_TOKEN_MAP_MISS    10u
#define APPLE_DISPLAY_CLOSE_SITE_WAIT_CMD_TIMEOUT  11u
#define APPLE_DISPLAY_CLOSE_SITE_WAIT_PROBE_FAIL   12u
extern volatile LONG64 AppleDisplaySwapStartTicks;
extern volatile LONG64 AppleDisplaySwapStartCount;
extern volatile LONG64 AppleDisplaySwapStartMax;
extern volatile LONG64 AppleDisplaySwapSubmitTicks;
extern volatile LONG64 AppleDisplaySwapSubmitCount;
extern volatile LONG64 AppleDisplaySwapSubmitMax;
extern volatile LONG64 AppleDisplayPresentLockTicks;
extern volatile LONG64 AppleDisplayPresentLockCount;
extern volatile LONG64 AppleDisplayPresentLockMax;
extern volatile LONG64 AppleDisplayPresentDrainTicks;
extern volatile LONG64 AppleDisplayPresentDrainCount;
extern volatile LONG64 AppleDisplayPresentDrainMax;

/* Who published the ring work item that discovered a DCP reply.  PRESENT is
 * the locked helper (present, brightness, visibility, probe); DPC is the
 * mailbox ISR's DPC and the worker's own budget re-queue; WATCHDOG is the
 * 500 ms async deadline timer.  A steady stream of WATCHDOG wakes would mean
 * nothing else is looking, which is a different defect from a slow wake. */
#define APPLE_DISPLAY_RING_WAKE_PRESENT 0u
#define APPLE_DISPLAY_RING_WAKE_DPC 1u
#define APPLE_DISPLAY_RING_WAKE_WATCHDOG 2u
#define APPLE_DISPLAY_RING_WAKE_SOURCE_COUNT 3u

extern volatile LONG64 AppleDisplaySwapA407PushQpc;
extern volatile LONG64 AppleDisplaySwapA407AckTicks;
extern volatile LONG64 AppleDisplaySwapA407AckCount;
extern volatile LONG64 AppleDisplaySwapA407AckMax;
extern volatile LONG64 AppleDisplaySwapA408PushQpc;
extern volatile LONG64 AppleDisplaySwapA408AckTicks;
extern volatile LONG64 AppleDisplaySwapA408AckCount;
extern volatile LONG64 AppleDisplaySwapA408AckMax;
extern volatile LONG64 AppleDisplaySwapD589WaitQpc;
extern volatile LONG64 AppleDisplaySwapD589Ticks;
extern volatile LONG64 AppleDisplaySwapD589Count;
extern volatile LONG64 AppleDisplaySwapD589Max;
extern volatile LONG64 AppleDisplayRingWorkQueuedQpc;
extern volatile LONG64 AppleDisplayRingWorkerWakeTicks;
extern volatile LONG64 AppleDisplayRingWorkerWakeCount;
extern volatile LONG64 AppleDisplayRingWorkerWakeMax;
extern volatile LONG64 AppleDisplayRingWorkerWakeSource[
    APPLE_DISPLAY_RING_WAKE_SOURCE_COUNT];

VOID AppleDisplayAccountSwapPhase(
    volatile LONG64 *Ticks, volatile LONG64 *Count, volatile LONG64 *Max,
    LONG64 Start);
/* Stamp a publication boundary, and close it where the consumer actually
 * runs.  An unarmed slot records nothing. */
VOID AppleDisplayArmSwapWait(volatile LONG64 *Armed);
VOID AppleDisplayAccountSwapWait(
    volatile LONG64 *Ticks, volatile LONG64 *Count, volatile LONG64 *Max,
    volatile LONG64 *Armed);

/* Atomically samples each scalar in the private DV3D producer. First-event
 * validity is published into Snapshot only after its immutable payload has
 * been sampled. Independently changing current_* fields are approximate by
 * design and must not be interpreted as one transaction record. */
VOID AppleDisplayDirectV3Snapshot(
    _Out_ struct apple_display_direct_v3_diagnostics_v1 *Snapshot);

VOID AppleDisplayDirectV3RecordPresentEventEnqueue(VOID);
VOID AppleDisplayDirectV3RecordPresentEventDrop(
    enum apple_display_present_event_drop_reason Reason);
