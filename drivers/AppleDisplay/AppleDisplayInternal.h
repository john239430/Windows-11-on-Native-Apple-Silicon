/* SPDX-License-Identifier: MIT */
#ifndef APPLE_DISPLAY_INTERNAL_H
#define APPLE_DISPLAY_INTERNAL_H

#include "AppleDisplay.h"
#include "AppleDisplayCursorCore.h"
#include "AppleDisplayDirectPlatform.h"
#if APPLE_DISPLAY_DIRECT_SESSION
#include "AppleDisplayDirectSessionPlatform.h"
#include "AppleDisplayDirectSessionCore.h" /* ASI_DIRECT_BURST_* */
#define APPLE_DISPLAY_DIRECT_BRIGHTNESS() AppleDisplayDirectOwnerBrightnessEnabled()
#else
#define APPLE_DISPLAY_DIRECT_BRIGHTNESS() FALSE
#endif
#include "AppleDisplayTransactionCore.h"
#if defined(APPLE_DISPLAY_EMBEDDED_LIBRARY)
#include "AppleDisplayLibrary.h"
#endif

/* Motion reuses the active image. Shape changes rotate across three mapped
 * images and wait rather than overwrite one still named by DCP. */
#define APPLE_DISPLAY_CURSOR_BUFFER_COUNT 3u
#define APPLE_DISPLAY_CURSOR_SHADOW_COUNT 2u
#define APPLE_DISPLAY_CURSOR_NO_INDEX ((ULONG)~0u)
#define APPLE_DISPLAY_CURSOR_PAGES_PER_BUFFER                         \
    (ASI_DISP_CURSOR_BUFFER_SIZE / NTASI_DART_PAGE_SIZE)
_Static_assert(ASI_DISP_CURSOR_BUFFER_SIZE % NTASI_DART_PAGE_SIZE == 0u,
               "cursor surface must cover whole DART pages");
_Static_assert(APPLE_DISPLAY_CURSOR_BUFFER_COUNT <= 64u,
               "cursor ownership bitmap cannot represent every buffer");
typedef struct _APPLE_DISPLAY_CURSOR_BUFFER {
    VOID *CpuAddress;
    uint64_t PhysicalAddress;
    uint64_t ShapeGeneration;
    struct asi_disp_scanout_mapping Mapping;
} APPLE_DISPLAY_CURSOR_BUFFER;

typedef struct _APPLE_DISPLAY_CURSOR_SHADOW {
    VOID *CpuAddress;
    struct asi_disp_cursor_shape Shape;
} APPLE_DISPLAY_CURSOR_SHADOW;

typedef struct _APPLE_DISPLAY_CURSOR_CONTEXT {
    PAPPLE_DISPLAY_DEVICE Owner;
    VOID *RawAllocation;
    SIZE_T RawAllocationSize;
    VOID *ShadowAllocation;
    APPLE_DISPLAY_CURSOR_BUFFER Buffers[APPLE_DISPLAY_CURSOR_BUFFER_COUNT];
    APPLE_DISPLAY_CURSOR_SHADOW Shadows[APPLE_DISPLAY_CURSOR_SHADOW_COUNT];
    struct asi_disp_cursor_shape Shape;
    struct asi_disp_cursor_rects Rects;
    ULONG ActiveBuffer;
    ULONG DesiredShadow;
    ULONG WorkerShadow;
    INT X;
    INT Y;
    uint64_t DesiredGeneration;
    uint64_t PublishedGeneration;
    uint64_t SubmittedGeneration;
    uint64_t ObservedAcceptedGeneration;
    uint64_t RejectedGeneration;
    uint64_t ShapeGeneration;
    uint64_t PublishedShapeGeneration;
    uint64_t LastAttemptTime100ns;
    uint64_t LastPublishTime100ns;
    BOOLEAN Allocated;
    BOOLEAN CapabilityReady;
    BOOLEAN AdmissionOpen;
    BOOLEAN ImmediateWorkQueued;
    BOOLEAN TimerArmed;
    BOOLEAN ActiveBufferValid;
    BOOLEAN ShapeValid;
    struct asi_disp_cursor_visibility Visibility;
    BOOLEAN Uncertain;
} APPLE_DISPLAY_CURSOR_CONTEXT, *PAPPLE_DISPLAY_CURSOR_CONTEXT;

extern APPLE_DISPLAY_CURSOR_CONTEXT AppleDisplayCursor;
extern KSPIN_LOCK AppleDisplayCursorLock;
extern EX_PUSH_LOCK AppleDisplayCursorShapeLock;
extern EX_RUNDOWN_REF AppleDisplayCursorDdiRundown;
extern volatile LONG AppleDisplayCursorDdiRundownState;

#define APPLE_DISPLAY_CALLBACK_CLOSED ((LONG)0x80000000u)
#define APPLE_DISPLAY_CALLBACK_INFLIGHT_MASK ((LONG)0x7fffffffu)
#define APPLE_DISPLAY_INTERFACE_CLOSED ((LONG)0x80000000u)
#define APPLE_DISPLAY_INTERFACE_REFERENCE_MASK ((LONG)0x7fffffffu)

#define APPLE_DISPLAY_CHILD_CONNECT_OFFLINE 0
#define APPLE_DISPLAY_CHILD_CONNECT_WAIT_INITIAL_QUERY 1
#define APPLE_DISPLAY_CHILD_CONNECT_TIMER_ARMED 2
#define APPLE_DISPLAY_CHILD_CONNECT_ANNOUNCING 3
#define APPLE_DISPLAY_CHILD_CONNECT_CONNECTED 4
#define APPLE_DISPLAY_CHILD_CONNECT_FAILED 5
#define APPLE_DISPLAY_CHILD_CONNECT_DELAY_100NS (1000ll * 10000ll)

/* Internal cross-TU display prototypes */
PAPPLE_DISPLAY_CURSOR_CONTEXT AppleDisplayCursorForDevice(
    _In_ PAPPLE_DISPLAY_DEVICE Device);
uint64_t AppleDisplayCursorNextGenerationLocked(
    _Inout_ PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor);
BOOLEAN AppleDisplayCursorDdiAcquire(
    _In_ PAPPLE_DISPLAY_DEVICE Device,
    _Outptr_ PAPPLE_DISPLAY_CURSOR_CONTEXT *CursorOut);
VOID AppleDisplayCursorDdiRelease(VOID);
VOID AppleDisplayCursorCloseAdmissionLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
VOID AppleDisplayCursorFirmwareStateLostLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN ProvenQuiesced);
NTSTATUS AppleDisplayReplayCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
PAPPLE_DISPLAY_DEVICE AppleDisplayFromContext(VOID *MiniportDeviceContext);
VOID AppleDisplayClosePresentCallback(
    PAPPLE_DISPLAY_DEVICE Device);
VOID AppleDisplayDrainPresentCallbacks(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
NTSTATUS AppleDisplayBlackInheritedFrameBuffer(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
enum apple_display_dcp_client_mode AppleDisplayDcpClientMode(
    _In_ PAPPLE_DISPLAY_DEVICE Device);
VOID AppleDisplayPublishStartTelemetry(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ enum apple_display_start_stage Stage, _In_ NTSTATUS TerminalStatus,
    _In_ BOOLEAN Flush);
VOID AppleDisplayBrightnessMarkPendingLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
VOID AppleDisplayBrightnessRecordAcceptedLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
VOID AppleDisplayBrightnessRampShutdown(VOID);
NTSTATUS AppleDisplayBrightnessApplyDesiredLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
VOID AppleDisplayRuntimeTelemetrySnapshotLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _Out_ struct apple_display_runtime_telemetry_v1 *Snapshot);
VOID AppleDisplayPublishRuntimeTelemetry(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ const struct apple_display_runtime_telemetry_v1 *Snapshot,
    _In_ BOOLEAN Flush);
VOID AppleDisplayWriteDiagValue(
    _In_ PAPPLE_DISPLAY_DEVICE Device, _In_z_ PCWSTR Name, _In_ ULONG Value,
    _In_ BOOLEAN Flush);
NTSTATUS AppleDisplayRestoreInheritedForHandoffLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
NTSTATUS AppleDisplayEnsureRetirementBarrierLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ BOOLEAN AllowFailedStartStop);
NTSTATUS AppleDisplaySetSourceVisibilityLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN Visible);
NTSTATUS AppleDisplayDispatchIoRequest(
    _In_ const PVOID MiniportDeviceContext, _In_ ULONG VidPnSourceId,
    _In_ PVIDEO_REQUEST_PACKET VideoRequestPacket);
BOOLEAN AppleDisplayInterruptRoutine(
    _In_ const PVOID MiniportDeviceContext, _In_ ULONG MessageNumber);
VOID AppleDisplayScheduleCursor(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ uint64_t Now100ns);
VOID AppleDisplayFoldCursorForPrimarySwapLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _Out_opt_ uint64_t *StagedGenerationOut);
VOID AppleDisplayCommitFoldedCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ uint64_t StagedGeneration,
    _In_ BOOLEAN SwapAccepted);
VOID AppleDisplayNotePrimaryPresent(_In_ uint64_t Now100ns);
NTSTATUS AppleDisplayRingWorkerInitialize(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
VOID AppleDisplayArmIsrRingInternal(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN Arm);
NTSTATUS AppleDisplayStopAsyncConsumers(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
BOOLEAN AppleDisplayReleaseAsyncOwner(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
VOID AppleDisplayQueueRingWorkerLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
VOID AppleDisplayDpcRoutine(_In_ const PVOID MiniportDeviceContext);
NTSTATUS AppleDisplaySetPowerState(_In_ const PVOID MiniportDeviceContext,
                                          _In_ ULONG DeviceUid,
                                          _In_ DEVICE_POWER_STATE DevicePowerState,
                                          _In_ POWER_ACTION ActionType);
NTSTATUS AppleDisplayNotifyAcpiEvent(_In_ const PVOID MiniportDeviceContext,
                                            _In_ DXGK_EVENT_TYPE EventType,
                                            _In_ ULONG Event, _In_ PVOID Argument,
                                            _Out_ PULONG AcpiFlags);
VOID AppleDisplayResetDevice(_In_ const PVOID MiniportDeviceContext);
VOID AppleDisplayUnload(VOID);
VOID AppleDisplayInterfaceOpenAdmission(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
LONG AppleDisplayInterfaceCloseAdmission(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
BOOLEAN AppleDisplayInterfaceAdmissionOpen(
    _In_ PAPPLE_DISPLAY_DEVICE Device);
LONG AppleDisplayInterfaceReferenceCount(
    _In_ PAPPLE_DISPLAY_DEVICE Device);
NTSTATUS AppleDisplayGetPossibleBrightness(
    _In_ PVOID Context, _In_ ULONG BufferSize, _Out_ PUCHAR LevelCount,
    _Out_writes_bytes_to_(BufferSize, *LevelCount) PUCHAR BrightnessLevels);
NTSTATUS AppleDisplaySetBrightness(_In_ PVOID Context,
                                           _In_ UCHAR Brightness);
NTSTATUS AppleDisplayGetBrightness(_In_ PVOID Context,
                                           _Out_ PUCHAR Brightness);
NTSTATUS AppleDisplayGetBrightnessCaps(
    _In_ PVOID Context, _Out_ DXGK_BRIGHTNESS_CAPS *BrightnessCaps);
NTSTATUS AppleDisplayGetBrightnessCaps3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _Out_ DXGK_BRIGHTNESS_CAPS *pBrightnessCaps);
NTSTATUS AppleDisplaySetBrightnessState(
    _In_ PVOID Context, _In_ DXGK_BRIGHTNESS_STATE *BrightnessState);
NTSTATUS AppleDisplaySetBacklightOptimization(
    _In_ PVOID Context, _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level);
NTSTATUS AppleDisplaySetBacklightOptimization3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level);
NTSTATUS AppleDisplayGetBacklightReduction(
    _In_ PVOID Context, _Out_ DXGK_BACKLIGHT_INFO *BacklightInfo);
NTSTATUS AppleDisplaySetBrightness3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _In_ PDXGK_BRIGHTNESS_SET_IN pIn);
NTSTATUS AppleDisplayGetBrightness3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _Out_ PDXGK_BRIGHTNESS_GET_OUT pOut);
NTSTATUS AppleDisplayGetNitRanges(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _Out_ PDXGK_BRIGHTNESS_GET_NIT_RANGES_OUT pOut);
NTSTATUS AppleDisplayProbeSwapCompletionLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
NTSTATUS AppleDisplayQueryInterface(_In_ const PVOID MiniportDeviceContext,
                                           _In_ PQUERY_INTERFACE QueryInterface);
VOID AppleDisplayControlEtwLogging(_In_ BOOLEAN Enable, _In_ ULONG Flags,
                                          _In_ UCHAR Level);
NTSTATUS AppleDisplaySetPointerPosition(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_SETPOINTERPOSITION *pSetPointerPosition);
NTSTATUS AppleDisplayReleaseCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
NTSTATUS AppleDisplaySetPointerShape(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_SETPOINTERSHAPE *pSetPointerShape);
NTSTATUS AppleDisplayEscape(_In_ const HANDLE hAdapter,
                                   _In_ const DXGKARG_ESCAPE *pEscape);
NTSTATUS AppleDisplayCollectDbgInfo(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_COLLECTDBGINFO *pCollectDbgInfo);

#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
NTSTATUS AppleDisplayAllocateCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
NTSTATUS AppleDisplaySelectCursorBufferLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor,
    _In_ ULONG CurrentBuffer,
    _Out_ ULONG *BufferIndex);
#endif

NTSTATUS AppleDisplayBeginScanoutQuiesce(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);

#endif /* APPLE_DISPLAY_INTERNAL_H */
