/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ISP_H
#define NTASI_APPLE_ISP_H

/*
 * AppleIsp -- J414s (M2 Pro / T6020) FaceTime camera image signal processor.
 *
 * An AVStream (KS) capture minidriver for the ISP coprocessor.  Every hardware
 * fact it acts on lives in the five host-tested cores next to this file; this
 * layer is MMIO, DMA, PnP and the KS object model, and nothing else.
 *
 * ==========================================================================
 * WHY THIS IS AVSTREAM AND NOT KMDF, DESPITE THE REST OF THE REPO
 * ==========================================================================
 * Every other driver in this tree is KMDF.  This one is not, and the reason is
 * structural rather than stylistic: KsInitializeDriver() takes ownership of
 * DriverObject->MajorFunction[] and of DriverExtension->AddDevice, and so does
 * KMDF's FxDriverEntry/WdfDriverCreate.  Two frameworks cannot both own the
 * dispatch table of one driver object.
 *
 * Nothing is lost by choosing AVStream.  KSDEVICE_DISPATCH's Start callback is
 * handed the translated CM_RESOURCE_LIST directly -- exactly what
 * EvtDevicePrepareHardware provides -- and Stop/Remove give the teardown edges.
 * The KMDF-shaped work in this driver is therefore the same work, reached
 * through a different set of callbacks.
 *
 * ==========================================================================
 * WHAT THIS DRIVER HONESTLY IS
 * ==========================================================================
 * VERIFIED, on the host: it cross-compiles to a loadable ARM64 kernel image,
 * its five cores are host-tested, and every register offset, magic number and
 * command layout it uses is asserted against the pinned live-ADT capture or the
 * Asahi source it was reimplemented from.
 *
 * UNVERIFIED, and it must not be described otherwise: no part of the runtime
 * below has executed on the target machine.  In particular no frame has ever
 * been produced by this code.  The driver is built so that the FIRST boot with
 * it installed converts that unknown into a measurement -- see
 * NTASI_ISP_PHASE, which records exactly how far the bring-up got and is
 * readable through the private KS property set below without a debugger.
 *
 * The single most valuable measurement is NtasiIspPhaseFirmwareMappingVerified:
 * it is reached before the coprocessor is reset, and it proves the firmware
 * image iBoot placed in DRAM survived the Windows boot chain.  If it is not
 * reached, nothing else in this driver can possibly work and the fix is in Mu's
 * memory map, not here.
 */

#include <ntddk.h>

#include "AppleIspKsCompat.h"

#include <ks.h>
#include <ksmedia.h>

#include "AppleIspBootCore.h"
#include "AppleIspCmdCore.h"
#include "AppleIspCore.h"
#include "AppleIspIovaCore.h"
#include "AppleIspIpcCore.h"
#include "AppleIspStreamCore.h"
#include "AppleIspDirect.h"
#include "AppleIspT8152.h"
#include "../AppleDart/AppleDartCore.h"

#define NTASI_ISP_POOL_TAG 'psIA' /* "AIsp" */

/* --------------------------------------------------------------- resources */

/*
 * _CRS memory windows, in the order integration/hardware/m2-pro/isp/ISP.asl
 * publishes them.  This ordering is a contract with the SSDT; a short or
 * reordered list is a configuration error and the driver fails closed on it.
 *
 * Note what is NOT here.  The live ADT's dart-isp0 node has six `reg` windows;
 * only the three translation instances are published, because the two SMMU
 * shadows and the DAPF are never programmed -- by Linux, and so not by us
 * either.  See AppleIspIovaCore.h for the full decode.
 */
#define NTASI_ISP_RES_COPROC    0u /* 0x384000000 + 0x2000000 */
#define NTASI_ISP_RES_MBOX      1u /* 0x386104000 + 0x100     */
#define NTASI_ISP_RES_GPIO      2u /* 0x386104170 + 0x100     */
#define NTASI_ISP_RES_MBOX2     3u /* 0x3861043f0 + 0x100     */
#define NTASI_ISP_RES_PMGR      4u /* 0x290280000 + 0x4034    */
#define NTASI_ISP_RES_DART_LLT  5u /* 0x3860e8000 + 0x4000    */
#define NTASI_ISP_RES_DART_BULK 6u /* 0x3860f4000 + 0x4000    */
#define NTASI_ISP_RES_DART_RT   7u /* 0x3860fc000 + 0x4000    */
#define NTASI_ISP_RES_REQUIRED  8u
#define NTASI_ISP_RES_MAX       8u

/* Index of the first DART translation instance in Mapped[]. */
#define NTASI_ISP_RES_DART_FIRST NTASI_ISP_RES_DART_LLT

/* --------------------------------------------------------------- telemetry */

/*
 * How far the bring-up got.  Strictly ordered: the driver only ever advances
 * Phase, so the recorded value is the last thing that WORKED, and FailureStatus
 * is why the next thing did not.
 */
typedef enum _NTASI_ISP_PHASE {
    NtasiIspPhaseUnstarted = 0,
    NtasiIspPhaseResourcesMapped,
    NtasiIspPhaseDartAdopted,
    /* The measurement that closes blocker #1.  Taken before any reset. */
    NtasiIspPhaseFirmwareMappingVerified,
    NtasiIspPhasePowerDomainsUp,
    NtasiIspPhaseCoprocReset,
    /* gpio[7] read back 0x8042006: the firmware image is intact and running. */
    NtasiIspPhaseFirmwareAlive,
    NtasiIspPhaseSurfacesMapped,
    NtasiIspPhaseStage2Complete,
    NtasiIspPhaseChannelsResolved,
    NtasiIspPhaseCommandChannelLive,
    NtasiIspPhaseSensorIdentified,
    NtasiIspPhaseConfigSelected,
    NtasiIspPhaseCaptureConfigured,
    /* Frame buffers allocated, DART-mapped and handed to the firmware.  This
     * is a distinct phase from Streaming because it happens BEFORE CH_START --
     * the reference submits the first batch and only then starts the channel
     * (isp-v4l2.c:344-360), and "we could not allocate 4 MiB of contiguous
     * memory" must not be reported as "the firmware refused to start". */
    NtasiIspPhaseBuffersSubmitted,
    NtasiIspPhaseStreaming,
    /* The firmware handed a buffer back on BUF_T2H.  THE measurement that says
     * the frame loop closed; everything before it is the host talking to
     * itself. */
    NtasiIspPhaseFirstBufferReturned,
    /* ...and that buffer came back flagged RENDER, i.e. with valid contents. */
    NtasiIspPhaseFirstFrameRendered,
    NtasiIspPhaseCount
} NTASI_ISP_PHASE;

/*
 * Version 2 adds the frame-loop counters and the luma instrument.  Bumped, not
 * extended in place: a decoder that reads a v1 record and a v2 record with the
 * same version number would silently mis-report the new fields as zero on the
 * one boot they were added to answer.
 */
#define NTASI_ISP_TELEMETRY_VERSION 2u

typedef struct _NTASI_ISP_TELEMETRY {
    ULONG Version;
    ULONG Size;

    ULONG Phase;          /* NTASI_ISP_PHASE */
    LONG  FailureStatus;  /* NTSTATUS of the step that did not complete */
    ULONG FailedBootStep; /* enum ntasi_isp_boot_step, when Phase < FirmwareAlive */

    /* The blocker-#1 measurement, recorded whether or not it passed. */
    ULONG FirmwareMappingChecked;
    ULONG FirmwareMappingIntact;
    ULONGLONG InheritedIova0Physical;
    ULONGLONG ExpectedIova0Physical;

    /* What the firmware told us, once it was alive. */
    ULONG Stage1Magic;
    ULONG ChannelCount;
    ULONG ChannelCountExpected;
    ULONG ExtraHeapSize;
    ULONG SensorVersion;
    ULONG FirmwareVersion; /* enum ntasi_isp_firmware_version */
    ULONG PresetCount;
    ULONG TimestampFrequency;

    /* Streaming, once it is attempted. */
    ULONG FramesDelivered;
    ULONG FramesDropped;
    ULONG CommandTimeouts;

    /*
     * The frame loop, counted at each stage it can fail at.  These four are
     * deliberately separate rather than one "frames" number, because each gap
     * between them names a different bug:
     *
     *   Submitted   > 0, Returned  == 0 -- the firmware never finished a frame:
     *                                      wrong pool type, or the sensor never
     *                                      lit up, or CH_START did nothing.
     *   Returned    > 0, Rendered  == 0 -- buffers come back but always flagged
     *                                      something other than RENDER: the
     *                                      contents are not valid.
     *   Rendered    > 0, Delivered == 0 -- frames are arriving and nothing is
     *                                      reading them: no KS client, or the
     *                                      Process handler is not being called.
     *   Unmatched   > 0                 -- a returned IOVA matched no slot,
     *                                      which is the low-32-bit rule going
     *                                      wrong.  Should always be 0.
     */
    ULONG BuffersSubmitted;
    ULONG BuffersReturned;
    ULONG FramesRendered;
    ULONG ReturnsUnmatched;
    ULONG SubmitFailures;
    ULONG ShortKsBuffers;   /* a KS buffer smaller than the frame */
    /* Process calls that ended with frames ready and no client buffer to put
     * them in.  Distinguishes "the camera is not producing" from "the
     * application is not collecting", which FramesDelivered alone cannot. */
    ULONG ClientStarved;

    /*
     * The luma instrument, from the most recent delivered frame.  On a machine
     * with no working display driver this is the only way to tell "a frame
     * arrived" from "a frame arrived with an image in it": an all-zero frame
     * means the firmware returned a buffer it never wrote.
     * LumaMean/Min/Max are 0/255/0 until the first frame.
     */
    ULONG LumaValid;
    ULONG LumaMean;
    ULONG LumaMin;
    ULONG LumaMax;

    /* What the firmware said it rendered, from isp_bufexc_stat.  Compare with
     * the mode's output size: a mismatch means the crop/output config did not
     * take, which is otherwise invisible. */
    ULONG BesWidth;
    ULONG BesHeight;

    /* Static posture, so a reader does not have to trust the build. */
    ULONG ConfigIndexPinned;    /* always 1: CAMERA_CONFIG_SELECT is 0-only */
    ULONG PublishedModeCount;   /* always 5: landscape only */
    ULONG InterruptConnected;
    ULONG Gsiv;
    /* 0 always, in this revision: the IMX558 setfile is Apple-proprietary and
     * is not shipped.  The reference treats its absence as non-fatal (isp-cam.c
     * :348-355) -- frames still arrive, without lens-shading or colour
     * calibration.  Recorded so a washed-out picture is not mistaken for a bug
     * in the frame loop. */
    ULONG CalibrationLoaded;
    /* 1 when the poll timer is what drains BUF_T2H, which is the expected
     * state on this machine -- the AIC line has never been observed to fire. */
    ULONG PollTimerActive;
    ULONG ServiceTicks;
} NTASI_ISP_TELEMETRY, *PNTASI_ISP_TELEMETRY;

/*
 * Private KS property set carrying the block above.  A read-only single-item
 * set, so a user-mode tool can answer "how far did it get" over a
 * KsSynchronousDeviceControl without a kernel debugger attached.
 *
 * {0d5b2f21-9e31-4f7a-9c2e-4b1f1c9a5d80}
 *
 * Declared, not DEFINE_GUIDSTRUCT'd.  ks.h's DEFINE_GUIDSTRUCT only emits a
 * declaration unless INITGUID is set, and setting INITGUID here would emit
 * every GUID in ks.h and ksmedia.h into this driver's image to obtain one.
 * The definition lives in AppleIsp.c.
 */
EXTERN_C const GUID NTASI_ISP_PROPSETID_Telemetry;

#define NTASI_ISP_STATIC_PROPSETID_Telemetry                                       \
    0x0D5B2F21L, 0x9E31, 0x4F7A, 0x9C, 0x2E, 0x4B, 0x1F, 0x1C, 0x9A, 0x5D, 0x80

#define NTASI_ISP_PROPERTY_TELEMETRY 0u

/* ----------------------------------------------------------------- surfaces */

/*
 * A DMA surface: physically contiguous host memory with a DART IOVA mapping.
 *
 * Contiguous rather than scatter-gather because the DART page is 16 KiB and the
 * Windows page on ARM64 is 4 KiB.  A 16 KiB DART PTE needs four physically
 * adjacent host pages, which ordinary non-paged pool does not promise; asking
 * for contiguous memory and aligning the base is the only way to keep that
 * promise without building a bounce path.
 */
typedef struct _NTASI_ISP_SURFACE {
    PVOID Virtual;         /* aligned system VA handed to the caller */
    PVOID Allocation;      /* what MmFreeContiguousMemory* must be given */
    SIZE_T AllocationSize;
    PHYSICAL_ADDRESS Physical; /* of Virtual, 16 KiB aligned */
    ULONGLONG Iova;
    ULONGLONG Size;        /* rounded up to a DART page */
    BOOLEAN Mapped;
} NTASI_ISP_SURFACE, *PNTASI_ISP_SURFACE;

/* Frame buffers submitted to the firmware.  Four rather than sixteen: each
 * 1920x1088 NV12 frame is ~3 MiB of contiguous memory and the firmware only
 * needs enough to keep a pipeline full.  NTASI_ISP_MIN_BUFFERS is 2. */
#define NTASI_ISP_FRAME_BUFFERS 4u

/*
 * Meta buffers, and why there are four times as many of them as frames.
 *
 * The firmware fills these with its own 3A statistics and the host never reads
 * them; the only requirement is that it never runs out.  The reference keeps
 * ISP_MAX_BUFFERS of them (isp-v4l2.c isp->meta_surfs[]) while capping frames
 * at whatever userspace asked for, so meta and render pool depths are two
 * numbers, not one.  Each is ISP_META_SIZE (0x4840) rounded up to a DART page
 * so every slot stays 16 KiB aligned inside one allocation -- 16 * 0x8000 is
 * 512 KiB, which is cheap enough not to be worth sub-page packing.
 */
#define NTASI_ISP_META_BUFFERS NTASI_ISP_MAX_BUFFERS
#define NTASI_ISP_META_STRIDE                                                      \
    (((NTASI_ISP_META_SIZE + NTASI_ISP_DART_PAGE_SIZE - 1u) /                      \
      NTASI_ISP_DART_PAGE_SIZE) *                                                  \
     NTASI_ISP_DART_PAGE_SIZE)

/*
 * Surfaces the firmware asks for at run time over SHAREDMALLOC.  Retained
 * rather than leaked, for two reasons that are really one: the buffer-return
 * list arrives as an IOVA into one of them, so the host needs its virtual
 * address to read the list at all, and a surface whose address is remembered
 * can also be freed at teardown instead of lost until reboot.
 *
 * The firmware asks for a handful (a log ring, the 0xc000 return surface, and
 * some MISC scratch).  Sixteen is generous; exhausting it refuses the
 * allocation rather than growing an array at DISPATCH_LEVEL.
 */
#define NTASI_ISP_SHARED_SURFACES_MAX NTASI_ISP_DIRECT_SHARED_MAX

/*
 * How often the service thread wakes when nothing else has poked it.  The AIC
 * line is connected but has never been seen to fire on this machine, so this
 * poll is what actually drains BUF_T2H.  4 ms is ~8 wakeups per frame at 30
 * fps: fast enough that the poll adds under half a frame of latency, slow
 * enough that an idle camera costs 250 short PASSIVE_LEVEL passes a second.
 */
#define NTASI_ISP_SERVICE_POLL_MS 4u

/* How long the stop path waits for the firmware to give every buffer back
 * after CISP_CMD_CH_BUFFER_RETURN.  A 15-30 fps frame in flight can take
 * 33-67 ms to complete, so give the firmware 250 ms before marking a leak. */
#define NTASI_ISP_STREAM_DRAIN_MS 250u

/* How long a BUF_H2T submission waits for its acknowledgement.  Shorter than
 * the 3 s CISP timeout: a submission that has not been taken in a tenth of a
 * second means the firmware has stopped consuming buffers, and blocking a
 * capture pin for three seconds to discover that helps nobody. */
#define NTASI_ISP_SUBMIT_TIMEOUT_MS 100u

/*
 * Ceiling on L2 tables.  apple,dart-vm-size is 0xa0000000 and one L2 covers
 * 32 MiB, so a complete aperture would want 80 of them.  This driver maps far
 * less than that -- the IPC and data surfaces, a meta pool and four frames,
 * ~30 MiB total -- so a small fixed array is right and its exhaustion is a
 * clean failure rather than an allocation at raised IRQL.
 */
#define NTASI_ISP_DART_L2_TABLES_MAX 8u

/*
 * The pool depths are stated in four places -- here, the two
 * CISP_CMD_CH_BUFFER_POOL_CONFIG_SET calls, the slot tables, and the
 * submission builder's own ceilings -- and the firmware's response to a
 * mismatch is to time out rather than to complain.  These are the build-time
 * checks that keep the four in agreement.
 */
C_ASSERT(NTASI_ISP_FRAME_BUFFERS <= NTASI_ISP_STREAM_MAX_FRAMES);
C_ASSERT(NTASI_ISP_FRAME_BUFFERS >= NTASI_ISP_MIN_BUFFERS);
C_ASSERT(NTASI_ISP_META_BUFFERS <= NTASI_ISP_STREAM_META_BUFFERS);
C_ASSERT(NTASI_ISP_META_STRIDE >= NTASI_ISP_META_SIZE);
C_ASSERT((NTASI_ISP_META_STRIDE % NTASI_ISP_DART_PAGE_SIZE) == 0u);

/* ------------------------------------------------------------- device state */

typedef struct _NTASI_ISP_DEVICE {
    PKSDEVICE KsDevice;

    PVOID Mapped[NTASI_ISP_RES_MAX];
    SIZE_T MappedLength[NTASI_ISP_RES_MAX];
    ULONG ResourceCount;

    PKINTERRUPT Interrupt;
    KDPC Dpc;
    ULONG Gsiv;
    /* From the TRANSLATED descriptor.  On ARM64 the translated Level is the
     * synchronisation IRQL and bears no arithmetic relation to the GSIV. */
    KIRQL InterruptLevel;
    KAFFINITY InterruptAffinity;
    BOOLEAN InterruptLatched;
    BOOLEAN InterruptConnected;

    /*
     * The inherited SID-0 page table.  ADOPTED, never replaced: iBoot already
     * mapped the firmware image through it and installing a fresh TTBR would
     * unmap a coprocessor's text out from under it mid-reset.
     */
    volatile ULONGLONG *DartL1;
    ULONGLONG DartL1Physical;
    BOOLEAN DartAdopted;

    /* L2 tables this driver created, so they can be freed on teardown. */
    PVOID L2Allocation[NTASI_ISP_DART_L2_TABLES_MAX];
    volatile ULONGLONG *L2Virtual[NTASI_ISP_DART_L2_TABLES_MAX];
    ULONG L2Index[NTASI_ISP_DART_L2_TABLES_MAX];
    ULONG L2Count;

    struct ntasi_isp_iova_allocator Iova;

    NTASI_ISP_SURFACE IpcSurface;
    NTASI_ISP_SURFACE DataSurface;
    NTASI_ISP_SURFACE ExtraSurface;
    NTASI_ISP_SURFACE CommandSurface; /* not separate: a view into IpcSurface */
    NTASI_ISP_SURFACE Frame[NTASI_ISP_FRAME_BUFFERS];
    NTASI_ISP_SURFACE MetaSurface;
    NTASI_ISP_SURFACE CapMetaSurface;
    NTASI_ISP_SURFACE AneRings[2];

    const NTASI_ISP_DIRECT_BACKEND *Backend;
    APPLE_ISP_DIRECT_STATE Direct;

    BOOLEAN IsT8152;
    /* Set before a bring-up starts; one teardown clears it. */
    BOOLEAN RuntimeUp;
    APPLE_ISP_T8152_STATE T8152;

    /* SHAREDMALLOC surfaces, kept so the buffer-return list can be read out of
     * one of them and so all of them can be freed at teardown. */
    NTASI_ISP_SURFACE SharedSurface[NTASI_ISP_SHARED_SURFACES_MAX];
    ULONG SharedSurfaceCount;

    struct ntasi_isp_stage2_layout Layout;
    struct ntasi_isp_channel_table Channels;
    enum ntasi_isp_firmware_version FirmwareVersion;

    /* The CISP command block, inside the IPC surface at Layout.cmd_iova. */
    PUCHAR CommandBlock;
    ULONGLONG CommandIova;

    KMUTEX RestartLock;   /* serialises background/sync cold-restarts vs pin state */
    KMUTEX CommandLock;   /* one CISP round trip at a time */
    KSPIN_LOCK StateLock;

    NTASI_ISP_TELEMETRY Telemetry;

    /* The pin, when one is open.  NULL means nothing is streaming. */
    PKSPIN CapturePin;
    ULONG ActiveModeIndex;
    BOOLEAN Streaming;
    BOOLEAN OutputRgb32;

    /* ------------------------------------------------------- the frame loop */

    /* Geometry of the mode the surfaces below were sized for.  Recomputed at
     * every allocation rather than cached from the pin's format, because the
     * plane offsets are what the submission encodes and they must come from
     * the same place the allocation size did. */
    struct ntasi_isp_frame_geometry Geometry;
    BOOLEAN SurfacesAllocated;

    struct ntasi_isp_stream_slot MetaSlot[NTASI_ISP_META_BUFFERS];
    struct ntasi_isp_stream_slot CapMetaSlot[NTASI_ISP_DIRECT_CAPMETA_MAX];
    struct ntasi_isp_stream_slot FrameSlot[NTASI_ISP_FRAME_BUFFERS];

    /*
     * Frames the firmware has handed back with valid contents, oldest first,
     * waiting for the Process handler to copy them out.  A ring rather than a
     * "newest wins" single slot: dropping an already-rendered frame to hold a
     * newer one costs the same memory and loses motion.
     */
    ULONG ReadyQueue[NTASI_ISP_FRAME_BUFFERS];
    ULONG ReadyHead;
    ULONG ReadyCount;

    /* Set by the return path, cleared by the service thread, meaning "some
     * slot is free and the firmware does not have it". */
    LONG ResubmitPending;

    /*
     * Everything that touches the firmware rings runs on this one thread at
     * PASSIVE_LEVEL.  The ISR/DPC and the poll timer only signal it, and the
     * Process handler only frees slots and signals it -- so the rings have
     * exactly one writer outside of AppleIspCommandSend, which serialises
     * against it on CommandLock.
     */
    PVOID ServiceThread;
    KEVENT ServiceWake;
    KEVENT ServiceExit;
    BOOLEAN ServiceRunning;
    KTIMER PollTimer;
    KDPC PollDpc;
    BOOLEAN PollActive;

    /* KeQueryInterruptTime() at the moment the pin entered RUN, so the
     * presentation times handed to KS start near zero instead of at machine
     * uptime. */
    ULONGLONG StreamStartTime;
} NTASI_ISP_DEVICE, *PNTASI_ISP_DEVICE;

/* ------------------------------------------------------------------ helpers */

FORCEINLINE ULONG AppleIspRead32(_In_ PVOID Base, _In_ ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Base + Offset));
}

FORCEINLINE VOID AppleIspWrite32(_In_ PVOID Base, _In_ ULONG Offset,
                                 _In_ ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Base + Offset), Value);
}

#define NTASI_ISP_LOG(level, fmt, ...)                                             \
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, (level), "AppleIsp: " fmt "\n", ##__VA_ARGS__)

#define NTASI_ISP_ERR(fmt, ...)  NTASI_ISP_LOG(DPFLTR_ERROR_LEVEL, fmt, ##__VA_ARGS__)
#define NTASI_ISP_INFO(fmt, ...) NTASI_ISP_LOG(DPFLTR_INFO_LEVEL, fmt, ##__VA_ARGS__)

/* --------------------------------------------------------- AppleIspHw.c ---- */

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspAdvancePhase(_Inout_ PNTASI_ISP_DEVICE Device,
                          _In_ NTASI_ISP_PHASE Phase);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspRecordFailure(_Inout_ PNTASI_ISP_DEVICE Device, _In_ NTSTATUS Status);

/* Raise ps_isp_sys and then the seven domains, in the device tree's order. */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspPowerUp(_Inout_ PNTASI_ISP_DEVICE Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspPowerDown(_Inout_ PNTASI_ISP_DEVICE Device);

/* isp_reset_coproc(): EDPRCR, the four FABRIC words, six IRQ masks, then the
 * 0x818 / 0x81c spins and the WFI wait. */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspResetCoproc(_Inout_ PNTASI_ISP_DEVICE Device);

/* Stage 1: start the core and wait for gpio[7] == 0x8042006. */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspStage1(_Inout_ PNTASI_ISP_DEVICE Device);

/* Stage 2: read the firmware's requests, place the bootargs, ring gpio[7]. */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspStage2(_Inout_ PNTASI_ISP_DEVICE Device);

/* Stage 3: parse the channel table, pre-ACK the command rings, ring gpio[3]. */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspStage3(_Inout_ PNTASI_ISP_DEVICE Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspShutdownFirmware(_Inout_ PNTASI_ISP_DEVICE Device);

/* One CISP round trip: write the block, ring the IO channel, poll for the ACK. */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspCommandSend(_Inout_ PNTASI_ISP_DEVICE Device, _In_ ULONG InSize,
                             _In_ ULONG OutSize);

/*
 * Drain every firmware-to-host channel once, including the buffer returns on
 * BUF_T2H.  PASSIVE_LEVEL only: a SHAREDMALLOC request is answered with
 * MmAllocateContiguousMemory, and the frame return path reads a whole luma
 * plane.  Serialises on CommandLock, which AppleIspCommandSend also holds, so
 * the two never interleave on a ring.
 */
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspServiceChannels(_Inout_ PNTASI_ISP_DEVICE Device);

/* Milliseconds, at PASSIVE_LEVEL.  Shared with the stream layer. */
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspDelayMs(_In_ ULONG Milliseconds);

/* Raw ring access, shared with AppleIspStream.c.  The caller owns
 * CommandLock; none of these takes it. */
VOID AppleIspRingDoorbell(_In_ PNTASI_ISP_DEVICE Device,
                          _In_ const struct ntasi_isp_channel *Channel);
VOID AppleIspReadMessage(_In_ PNTASI_ISP_DEVICE Device,
                         _In_ const struct ntasi_isp_channel *Channel,
                         _In_ ULONG Index,
                         _Out_ struct ntasi_isp_message *Message);
VOID AppleIspWriteMessage(_In_ PNTASI_ISP_DEVICE Device,
                          _In_ const struct ntasi_isp_channel *Channel,
                          _In_ ULONG Index,
                          _In_ const struct ntasi_isp_message *Message);
PUCHAR AppleIspRing(_In_ PNTASI_ISP_DEVICE Device,
                    _In_ const struct ntasi_isp_channel *Channel);

/* ------------------------------------------------------- AppleIspDart.c ---- */

/*
 * Read the inherited TTBR from DART instance 0, map its L1 table, and check
 * that IOVA 0 still resolves to NTASI_ISP_FW_TEXT_PHYS.  Records the result in
 * telemetry either way.  Returns STATUS_SUCCESS only when the mapping is
 * intact: continuing past a destroyed carveout resets the coprocessor into
 * rubble.
 */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDartAdopt(_Inout_ PNTASI_ISP_DEVICE Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDartMap(_Inout_ PNTASI_ISP_DEVICE Device, _In_ ULONGLONG Iova,
                         _In_ PHYSICAL_ADDRESS Physical, _In_ ULONGLONG Size);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDartUnmap(_Inout_ PNTASI_ISP_DEVICE Device, _In_ ULONGLONG Iova,
                           _In_ ULONGLONG Size);

/* Broadcast a stream-0 TLB flush to all three translation instances. */
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspDartFlush(_Inout_ PNTASI_ISP_DEVICE Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspDartRelease(_Inout_ PNTASI_ISP_DEVICE Device);

/* Allocate contiguous host memory and map it at a freshly allocated IOVA. */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspSurfaceCreate(_Inout_ PNTASI_ISP_DEVICE Device,
                               _In_ ULONGLONG Size,
                               _Out_ PNTASI_ISP_SURFACE Surface);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspSurfaceDestroy(_Inout_ PNTASI_ISP_DEVICE Device,
                            _Inout_ PNTASI_ISP_SURFACE Surface);

/* ---------------------------------------------------- AppleIspStream.c ---- */

/*
 * Allocate the meta pool and NTASI_ISP_FRAME_BUFFERS frame surfaces for
 * `Geometry`, DART-map them, and reset the slot tables.  Idempotent only in
 * the sense that it refuses when surfaces are already allocated.
 */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspStreamAllocate(_Inout_ PNTASI_ISP_DEVICE Device,
                                _In_ const struct ntasi_isp_frame_geometry *Geometry);

/* Unmap and free everything AppleIspStreamAllocate made.  The caller must have
 * stopped the channel first: these pages are DMA targets. */
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspStreamRelease(_Inout_ PNTASI_ISP_DEVICE Device);

/*
 * Hand the firmware every slot it does not already own.  Sends nothing when
 * there is nothing to give, which is the common case once the pipeline is
 * full.  Takes CommandLock.
 */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspStreamSubmit(_Inout_ PNTASI_ISP_DEVICE Device);

/*
 * Handle one BUF_T2H request and build its reply.  Called from
 * AppleIspServiceChannels with CommandLock held.
 */
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspStreamHandleReturn(_Inout_ PNTASI_ISP_DEVICE Device,
                                _In_ const struct ntasi_isp_message *Request,
                                _Out_ struct ntasi_isp_message *Reply);

/* Start/stop the PASSIVE_LEVEL service thread that owns the rings. */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspServiceStart(_Inout_ PNTASI_ISP_DEVICE Device);
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspServiceStop(_Inout_ PNTASI_ISP_DEVICE Device);

/* Wake the service thread.  Safe at any IRQL. */
VOID AppleIspServiceSignal(_Inout_ PNTASI_ISP_DEVICE Device);

/* Arm/disarm the periodic wake that stands in for the untested AIC line. */
_IRQL_requires_max_(DISPATCH_LEVEL)
VOID AppleIspPollStart(_Inout_ PNTASI_ISP_DEVICE Device);
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspPollStop(_Inout_ PNTASI_ISP_DEVICE Device);

/* Translate a firmware IOVA into a host pointer, or NULL when `Iova`..+`Size`
 * is not entirely inside a surface this driver mapped. */
PVOID AppleIspIovaToVirtual(_In_ PNTASI_ISP_DEVICE Device, _In_ ULONGLONG Iova,
                            _In_ ULONGLONG Size);

/* The KS Process handler.  Copies ready frames into client buffers.  Matches
 * PFNKSPIN; ks.h names the pointer type but not the function type. */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspPinProcess(_In_ PKSPIN Pin);

/* ---------------------------------------------------------- AppleIsp.c ---- */

extern const KSDEVICE_DESCRIPTOR g_AppleIspDeviceDescriptor;

#endif /* NTASI_APPLE_ISP_H */
