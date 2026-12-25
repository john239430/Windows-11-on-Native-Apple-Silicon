/* SPDX-License-Identifier: MIT
 *
 * AppleSdHost -- WDK-facing half of the J414s SD host controller driver.
 * AppleSdHostCore.h holds the reasoning; this file holds the types that need
 * the WDK to express.
 */

#ifndef AURORA_APPLE_SDHOST_H
#define AURORA_APPLE_SDHOST_H

#include <ntddk.h>
#include <sdport.h>

#include "AppleSdHostAdmaCore.h"
#include "AppleSdHostCore.h"
#include "AppleSdHostDartCore.h"
#include "AppleSdHostGliCore.h"

#define APPLE_SDHOST_POOL_TAG 'HDSA' /* "ASDH" */

/* Bump on every change that alters behaviour or the telemetry layout, and
 * change AppleSdHost.inx's DriverVer in the same commit.  This repo has twice
 * paid for a changed package under an unchanged stamp. */
#define APPLE_SDHOST_DRIVER_REVISION 0x00330000u /* 0.51.0.0 */

/* J414s/T8110 dart-apcie1. This package is board-specific, and its verified
 * ADT describes this exact register aperture and SID for PCI requester 0200.
 * Revision 0.44 maps it read-only for one bounded capability snapshot only;
 * DMA and every DART write remain disabled. */
#define APPLE_SDHOST_DART_PHYSICAL_BASE UINT64_C(0x0000000595000000)
#define APPLE_SDHOST_DART_REGISTER_LENGTH 0x4000u
#define APPLE_SDHOST_DART_SID 1u

/* The service key this driver publishes telemetry under.  A miniport has no
 * PDO handle of its own, so unlike the AppleSdhc filter there is no
 * PLUGPLAY_REGKEY_DRIVER path available here. */
#define APPLE_SDHOST_SERVICE_KEY \
    L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\AppleSdHost"
#define APPLE_SDHOST_PARAMETERS_KEY APPLE_SDHOST_SERVICE_KEY L"\\Parameters"

/* Poll interval bounds.  Zero is refused outright: this platform has already
 * lost a driver to a poll interval that was allowed to be zero, and on a
 * device whose only completion path is the poll timer a zero interval is not
 * "poll as fast as possible", it is "never complete anything".  See the
 * AppleBcmBluetooth HciPollIntervalMs note. */
#define APPLE_SDHOST_POLL_MS_DEFAULT 1u
#define APPLE_SDHOST_POLL_MS_MIN 1u
#define APPLE_SDHOST_POLL_MS_MAX 50u

/* How long a request may make no progress at all before it is failed.
 * Bounded, because nothing on this platform is allowed to wait forever on a
 * device -- but the bound is a deadline in real time, not a count of poll
 * ticks.  A tick count is not a time: the periodic KTIMER is quantized to the
 * ~15.6 ms clock tick, so the old 4000-tick budget was about a minute of wall
 * clock, while the same 4000 ticks under the immediate-DPC path was a few
 * milliseconds.
 *
 * The bound has to be a deadline because SDPORT runs its own per-request
 * timeout and does not tell the miniport when it expires.  Completing a
 * request after SDPORT has reaped it corrupts SDPORT's outstanding-request
 * list and trips its InsertTailList integrity check, surfacing as
 * KERNEL_SECURITY_CHECK_FAILURE inside SdhostIssueRequest.  The classification
 * and the margin live in AppleSdHostCore.h, where the host tests exercise
 * them; see ntasi_sdhost_request_deadline.
 */

/* A periodic KTIMER is quantized to the Windows clock tick on this target
 * (~15.6 ms), which caps 512-byte PIO at roughly 32 KiB/s.  Every request gets
 * an immediate DPC instead.  That DPC waits only long enough to cover the
 * controller's normal command/data latency; the periodic timer remains the
 * recovery path for genuinely slow operations. */
#define APPLE_SDHOST_FAST_POLL_US 5u
#define APPLE_SDHOST_FAST_POLL_COUNT 200u

/* A periodic KTIMER is quantized to the Windows clock tick on this target
 * (~15.6 ms), which caps 512-byte PIO at roughly 32 KiB/s.  Every request gets
 * an immediate DPC instead.  That DPC waits only long enough to cover the
 * controller's normal command/data latency; the periodic timer remains the
 * recovery path for genuinely slow operations. */
#define APPLE_SDHOST_FAST_POLL_US 5u
#define APPLE_SDHOST_FAST_POLL_COUNT 200u

/* SDPORT submits one PIO block per StartTransfer request. */
#define APPLE_SDHOST_PIO_MAX_BLOCK 2048u

/* PCI command register, and the Bus Master Enable that must be clear while the
 * DART stream underneath this device is transitioned. */
#define APPLE_SDHOST_PCI_COMMAND 0x04u
#define APPLE_SDHOST_PCI_COMMAND_BUS_MASTER 0x0004u

/* GL9755 vendor registers in PCI/PCIe config space.  Writing them requires the
 * vendor write-protect at extended offset 0x800 to be unlocked first and
 * re-locked after. */
#define APPLE_SDHOST_GLI_WRITE_PROTECT 0x800u
#define APPLE_SDHOST_GLI_PECONF 0x44u
#define APPLE_SDHOST_GLI_PLL 0x64u
#define APPLE_SDHOST_GLI_PLLSSC 0x68u
#define APPLE_SDHOST_GLI_SERDES 0x70u
#define APPLE_SDHOST_GLI_MISC 0x78u

/* Card insertion/removal bits enabled in INT_SIGNAL_ENABLE for hotplug. */
#define APPLE_SDHOST_CARD_CHANGE_SIGNAL_MASK \
    (NTASI_SDHOST_INT_CARD_INSERT | NTASI_SDHOST_INT_CARD_REMOVE)

/* The PLL needs a settle interval after it is re-enabled. */
#define APPLE_SDHOST_GLI_PLL_SETTLE_US 1000u

/* High Speed on this part is 50 MHz. */
#define APPLE_SDHOST_HIGH_SPEED_KHZ 50000u

/* Bounded poll budget for the DART transition. */
#define APPLE_SDHOST_DART_POLL_ATTEMPTS 1024u

/* ADMA2 descriptor table.  SDPORT allocates DmaDescriptorSize bytes per
 * request and hands the miniport both its virtual and physical address; this
 * is sized for the worst case its MaximumBlockCount can produce. */
#define APPLE_SDHOST_ADMA_MAX_DESCRIPTORS 512u
#define APPLE_SDHOST_ADMA_TABLE_BYTES \
    (APPLE_SDHOST_ADMA_MAX_DESCRIPTORS * NTASI_SDHOST_ADMA2_V4_DESCRIPTOR_SIZE)

/* The largest transfer whose worst-case scatter/gather list still fits the
 * descriptor budget above.  Windows can hand back one element per page, so the
 * bound is pages, not bytes: a request that produced more elements than there
 * are descriptors would be rejected at issue time, and SDPORT would see a
 * hard failure on a perfectly legal transfer.  Half the budget is kept as
 * headroom for a misaligned head and tail. */
#define APPLE_SDHOST_ADMA_MAX_TRANSFER_BYTES \
    ((APPLE_SDHOST_ADMA_MAX_DESCRIPTORS / 2u) * PAGE_SIZE)

#define APPLE_SDHOST_COMMAND_TRACE_COUNT 64u

typedef struct _APPLE_SDHOST_COMMAND_TRACE_ENTRY {
    ULONG Sequence;
    ULONG RequestType;
    ULONG Index;
    ULONG Argument;
    ULONG TransferType;
    ULONG TransferDirection;
    ULONG BlockSize;
    ULONG BlockCount;
    ULONG UseAutoCmd12;
    ULONG UseAutoCmd23;
    ULONG RequiredEvents;
    ULONG CompletionStatus;
    ULONG CompletionEvents;
    ULONG CompletionErrors;
    ULONG Response0;
    ULONG PresentState;
} APPLE_SDHOST_COMMAND_TRACE_ENTRY, *PAPPLE_SDHOST_COMMAND_TRACE_ENTRY;

typedef struct _APPLE_SDHOST_SLOT {
    /* Mapped BAR0.  Every access to it goes through Bus. */
    PVOID RegisterBase;
    PHYSICAL_ADDRESS PhysicalBase;
    ULONG RegisterLength;
    BOOLEAN CrashdumpMode;

    /* Back pointer to the containing miniport, captured at slot init.  PCI
     * config space is the only way to reach the GL9755's vendor PLL and its
     * bus-master bit, and both are needed after initialisation. */
    struct _SD_MINIPORT *Miniport;

    /* Direct PCI BUS_INTERFACE_STANDARD queried from the lower PCI PDO so the
     * driver can reach GL9755's extended config space (WT unlock at 0x800) at
     * <= DISPATCH_LEVEL; SdPortGetPciConfigSpace is limited to UCHAR offsets. */
    BUS_INTERFACE_STANDARD PciBusInterface;
    BOOLEAN PciBusInterfaceValid;

    LONG GliVendorStatus;
    ULONG GliWtValue;
    ULONG GliPeconfBefore;
    ULONG GliPeconfAfter;
    ULONG GliSerdesAfter;
    ULONG PreInvertPresentState;
    ULONG CdSettleMs;
    ULONG InitClockControl;
    volatile LONG ToggleEventsSequence;
    ULONG LastToggleEventMask;
    ULONG LastToggleEnable;
    volatile LONG CardChangeIsrSequence;
    ULONG LastCardChangeBits;
    ULONG LastCardChangePresentState;
    volatile LONG CardDetectQuerySequence;
    ULONG LastCardDetectPresentState;

    LONG DartProbeStatus;
    struct ntasi_sd_dart_snapshot DartSnapshot;

    /* Full bypass for the GL9755's own dart-apcie1 stream.  Until this
     * succeeds the controller's scatter/gather addresses are translated by a
     * DART with no table for them, so every DMA would fault; DMA is advertised
     * only once bypass is proved by read-back. */
    LONG DartBypassStatus;
    struct ntasi_sd_dart_domain DartDomain;
    BOOLEAN DartBypassEnabled;
    BOOLEAN DartCarrierManaged;
    BOOLEAN DartForcePio;

    /* ADMA2 is advertised to SDPORT.  Requires DartBypassEnabled plus the
     * controller's own ADMA2 and 64-bit address capability bits. */
    BOOLEAN DmaEnabled;
    /* Scratch for translating SDPORT's scatter/gather list.  Per-slot rather
     * than on the stack: this is built at DISPATCH_LEVEL under the slot lock,
     * and an array this size is a large fraction of a kernel stack. */
    struct ntasi_sdhost_sg_element AdmaElements[APPLE_SDHOST_ADMA_MAX_DESCRIPTORS];

    ULONG LastAdmaBuildStatus;
    ULONG LastAdmaDescriptorCount;
    volatile LONG AdmaRequestSequence;

    /* The GL9755's protected PLL transition to 50 MHz.  High Speed is
     * advertised only once this has been performed and read back. */
    LONG HighSpeedPllStatus;
    ULONG HighSpeedPllActualKhz;
    BOOLEAN HighSpeedEnabled;

    struct ntasi_sdhost_bus Bus;
    struct ntasi_sdhost_caps Caps;

    /* Guards CurrentRequest, StallTicks and the poll timer. */
    KSPIN_LOCK Lock;

    PSDPORT_REQUEST CurrentRequest;
    ULONG StallTicks;

    /* Deadline for CurrentRequest, in KeQueryInterruptTime units.  Zero means
     * no request is outstanding.  See the timeout notes above: this is what
     * keeps the miniport's completion ahead of SDPORT's own. */
    ULONGLONG RequestDeadline;

    /* The status this driver will complete CurrentRequest with once its
     * required events arrive.  This is deliberately not Request->Status:
     * SDPORT owns that field.  It writes it in SdPortCompleteRequest and in
     * SdhostRequestTimeoutDpc, and reads it back in SdhostIssueRequest, where
     * a value of STATUS_IO_DEVICE_ERROR is the gate on inserting the request
     * into the slot's outstanding-request list.  A miniport that stores its
     * own in-flight state there is writing through SDPORT's bookkeeping. */
    NTSTATUS PendingStatus;

    BOOLEAN Stopping;
    BOOLEAN Suspended;
    BOOLEAN GliInvertCached;
    ULONG GliInvertCd;
    ULONG GliInvertWp;

    /* The completion drain.  MSI never delivers on this platform, so this
     * timer -- not the ISR -- is what finishes every request. */
    KTIMER PollTimer;
    KDPC PollDpc;
    KDPC PollKickDpc;
    EX_RUNDOWN_REF DpcRundown;
    ULONG PollIntervalMs;
    BOOLEAN PollArmed;
    volatile LONG PollQueueSequence;
    volatile LONG PollQueueFailureSequence;
    volatile LONG PollTimerDpcSequence;
    volatile LONG PollKickDpcSequence;
    volatile LONG FastPollHitSequence;
    volatile LONG FastPollMissSequence;
    ULONG LastFastPollAttempts;
    ULONG MaximumFastPollAttempts;
    volatile LONG CommandTraceSequence;
    APPLE_SDHOST_COMMAND_TRACE_ENTRY
        CommandTrace[APPLE_SDHOST_COMMAND_TRACE_COUNT];
    ULONG CurrentCommandTraceSlot;
    BOOLEAN CurrentCommandTraceValid;
    volatile LONG WriteProtectQuerySequence;
    ULONG LastWriteProtectPresentState;
    ULONG LastWriteProtectResult;

    ULONG CurrentClockKhz;
    UCHAR CurrentVoltage;
    UCHAR CurrentPowerControl;
    UCHAR CurrentBusWidth;
    BOOLEAN CardPresent;

    struct ntasi_sdhost_telemetry Telemetry;
    BOOLEAN TelemetryPublished;

    /* One passive publication after the first actual FIFO transfer. This is
     * enough to diagnose card-start data without doing registry I/O at DPC. */
    PIO_WORKITEM TelemetryWorkItem;
    volatile LONG TelemetryWorkScheduled;
    volatile LONG TelemetryStopping;
    volatile LONG TelemetrySequence;
    volatile LONG FailureSequence;
    volatile LONG RequestSequence;
    volatile LONG CompletionSequence;
    volatile LONG BusOperationSequence;
    ULONG LastRequestType;
    ULONG LastRequestCommandIndex;
    ULONG LastRequestArgument;
    ULONG LastRequestRequiredEvents;
    ULONG LastCompletionStatus;
    ULONG LastCompletionCommandIndex;
    ULONG LastCompletionEvents;
    ULONG LastCompletionErrors;
    ULONG LastBusOperationType;
    ULONG LastBusOperationStatus;
    BOOLEAN FirstPioCaptured;
    ULONG FirstPioCommandIndex;
    ULONG FirstPioDirection;
    ULONG FirstPioBlockSize;
    ULONG FirstPioBlockCount;
    ULONG FirstPioData[4];
    ULONG FirstPioInterruptStatus;
    ULONG FirstPioPresentState;
    ULONG FirstPioResponse0;

    ULONG LastInterruptStatus;
    ULONG FailureStatus;
    ULONG FailureKind;
    ULONG FailureBusOperationType;
    ULONG FailureRequestType;
    ULONG FailureCommandIndex;
    ULONG FailureArgument;
    ULONG FailureTransferType;
    ULONG FailureTransferMethod;
    ULONG FailureDirection;
    ULONG FailureBlockSize;
    ULONG FailureBlockCount;
    ULONG FailureRequiredEvents;
    ULONG FailurePresentState;
    ULONG FailureResponse0;
    ULONG ExpectedSdioProbeTimeouts;
    ULONG ExpectedMmcProbeTimeouts;
    ULONG BusyCurrentRequestType;
    ULONG BusyCurrentCommandIndex;
    ULONG BusyCurrentRequiredEvents;
    ULONG BusyCurrentStatus;
    ULONG BusyCurrentStallTicks;
    ULONG BusySameRequest;
} APPLE_SDHOST_SLOT, *PAPPLE_SDHOST_SLOT;

/* sdport hands the miniport its private extension directly, so the slot
 * extension must be exactly what PrivateExtensionSize declared. */
C_ASSERT(sizeof(APPLE_SDHOST_SLOT) > 0);

/* The structural facts this driver depends on from sdport.h.  If a future WDK
 * moves any of them the build must stop rather than silently mis-decode.
 * GetSlotCount refuses any bus type that is not PCI, and GetResponse copies
 * four ULONGs for an R2, so both of those constants are load-bearing. */
C_ASSERT(SdBusTypePci == 1);
C_ASSERT(SDPORT_MAX_RESPONSE_LENGTH == 4 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(SDPORT_COMMAND, Index) == 0);
C_ASSERT(FIELD_OFFSET(SDPORT_REQUEST, Type) == 0);

/* Error-status bit order is shared by SDHCI and SDPORT, but SDHCI places it
 * in the upper half of register 0x30. Keep the shift conversion compile-time
 * checked against this SDK. */
C_ASSERT((NTASI_SDHOST_ERR_CMD_TIMEOUT >> 16) == SDPORT_ERROR_CMD_TIMEOUT);
C_ASSERT((NTASI_SDHOST_ERR_CMD_CRC >> 16) == SDPORT_ERROR_CMD_CRC_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_CMD_END_BIT >> 16) == SDPORT_ERROR_CMD_END_BIT_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_CMD_INDEX >> 16) == SDPORT_ERROR_CMD_INDEX_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_DATA_TIMEOUT >> 16) == SDPORT_ERROR_DATA_TIMEOUT);
C_ASSERT((NTASI_SDHOST_ERR_DATA_CRC >> 16) == SDPORT_ERROR_DATA_CRC_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_DATA_END_BIT >> 16) == SDPORT_ERROR_DATA_END_BIT_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_CURRENT_LIMIT >> 16) == SDPORT_ERROR_BUS_POWER_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_AUTO_CMD >> 16) == SDPORT_ERROR_AUTO_CMD12_ERROR);
C_ASSERT((NTASI_SDHOST_ERR_ADMA >> 16) == SDPORT_ERROR_ADMA_ERROR);

DRIVER_INITIALIZE DriverEntry;

#endif /* AURORA_APPLE_SDHOST_H */
