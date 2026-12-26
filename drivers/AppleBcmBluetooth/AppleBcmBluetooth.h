/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_BLUETOOTH_H
#define APPLE_BCM_BLUETOOTH_H

#include <ntddk.h>
#include <wdf.h>
#include <bthxddi.h>

#include "AppleBcmBluetoothCore.h"
#include "AppleBcmBtHfpCore.h"
#include "../AppleBcmCommon/AppleBcmRing.h"
#include "../AppleBcmCommon/AppleBcmInterruptDiag.h"

/*
 * Register offsets, every one cited from the authoritative Linux driver
 * the Asahi/Fedora kernel source mirror
 *   linux-yuka-t6050-mtp-7e241ee3/drivers/bluetooth/hci_bcm4377.c
 * (referred to below as hci_bcm4377.c:<line>). Nothing here is inferred from
 * a related chip.
 */
#define APPLE_BCM_BT_BAR0_FW_DOORBELL         0x140u  /* :61  */
#define APPLE_BCM_BT_BAR0_RTI_CONTROL         0x144u  /* :62  */
#define APPLE_BCM_BT_BAR0_SLEEP_CONTROL       0x150u  /* :64  */
/* Its three VALUES are pure protocol facts and live in
 * AppleBcmBluetoothCore.h (APPLE_BCM_BT_BAR0_SLEEP_CONTROL_*) so a host test
 * can assert they are not interchangeable. */
#define APPLE_BCM_BT_BAR0_DOORBELL            0x174u  /* :69  */

/* Host DMA window the device is permitted to reach, programmed on BAR0
 * before the firmware doorbell (hci_bcm4377.c:74-76, written at :1864-1868). */
#define APPLE_BCM_BT_BAR0_HOST_WINDOW_LO      0x590u  /* :74  */
#define APPLE_BCM_BT_BAR0_HOST_WINDOW_HI      0x594u  /* :75  */
#define APPLE_BCM_BT_BAR0_HOST_WINDOW_SIZE    0x598u  /* :76  */

/*
 * BCM4388 BAR2 addressing is a two-part sum and is EASY TO GET WRONG.
 *
 * The BCM4377_BAR2_* constants below already embed a 0x200000 base (that is
 * literally how they are written in hci_bcm4377.c:78-90), and BCM4388's
 * variant entry then adds a FURTHER `.bar2_offset = 0x200000`
 * (hci_bcm4377.c:2515). Every access is
 *     bar2 + hw->bar2_offset + BCM4377_BAR2_<reg>
 * (hci_bcm4377.c:843-844, :1871-1875, :1932-1941), so on BCM4388 BOOTSTAGE is
 * at BAR2 + 0x400454, not BAR2 + 0x200454. BCM4377/4378/4387 leave
 * bar2_offset at 0 and therefore land at 0x200454.
 *
 * This driver keeps the same two-part shape (Context->Bar2Offset holds the
 * per-variant part) precisely so the sum stays visible at each call site
 * instead of being pre-folded into a single constant nobody can check.
 */
#define APPLE_BCM_BT_4388_BAR2_OFFSET         0x200000u /* :2515 */
#define APPLE_BCM_BT_BAR2_BOOTSTAGE           0x200454u /* :78   */
#define APPLE_BCM_BT_BAR2_RTI_STATUS          0x20045cu /* :87   */
#define APPLE_BCM_BT_BAR2_FW_LO               0x200478u /* :80   */
#define APPLE_BCM_BT_BAR2_FW_HI               0x20047cu /* :81   */
#define APPLE_BCM_BT_BAR2_FW_SIZE             0x200480u /* :82   */
#define APPLE_BCM_BT_BAR2_CONTEXT_LO          0x20048cu /* :84   */
#define APPLE_BCM_BT_BAR2_CONTEXT_HI          0x200450u /* :85   */
/* RTI IOVA window, reopened to the full DMA mask between RTI state 1 and 2
 * (hci_bcm4377.c:88-90, written at :1932-1935). */
#define APPLE_BCM_BT_BAR2_RTI_WINDOW_LO       0x200494u /* :88   */
#define APPLE_BCM_BT_BAR2_RTI_WINDOW_HI       0x200498u /* :89   */
#define APPLE_BCM_BT_BAR2_RTI_WINDOW_SIZE     0x20049cu /* :90   */

/*
 * BCM4377_DMA_MASK. Written into both the BAR0 host window and the BAR2 RTI
 * window as the *size* of the region the controller may address
 * (hci_bcm4377.c:48, used at :1867 and :1934). It is not a DART constraint:
 * the DART's own limit is separate and stricter, and the provider only ever
 * hands out IOVAs inside this driver's 8 MiB partition, which sits far below
 * this ceiling.
 */
#define APPLE_BCM_BT_DEVICE_DMA_MASK          0xfffffe00u /* :48 */

/* Boot/RTI state machine targets (hci_bcm4377.c:1889 bootstage==2,
 * :1924 rti_status==1, :1954 rti_status==2). */
#define APPLE_BCM_BT_BOOTSTAGE_BOOTED         2u
#define APPLE_BCM_BT_RTI_STATE_ONE            1u
#define APPLE_BCM_BT_RTI_STATE_TWO            2u

/* hci_bcm4377.c:37-38: BCM4377_TIMEOUT 1000 ms, BCM4377_BOOT_TIMEOUT 5000 ms. */
#define APPLE_BCM_BT_TIMEOUT_MS               1000u
#define APPLE_BCM_BT_BOOT_TIMEOUT_MS          5000u
/* BCM4388 Bluetooth OTP window, BAR0 + APPLE_BCM_BT_4388_OTP_OFFSET, size
 * APPLE_BCM_BT_OTP_SIZE (both in AppleBcmBluetoothOtp.h). */

#include "AppleBcmBluetoothOtp.h"
#include "AppleBcmBluetoothManifest.h"
#include "AppleBcmBluetoothTelemetry.h"
#include "AppleBcmBluetoothDart.h"

/* Bounded pending-read queues for asynchronously delivered Event/ACL data,
 * built on top of the shared AppleBcmRing primitive
 * (drivers/AppleBcmCommon/AppleBcmRing.h) rather than a single-slot ad hoc
 * buffer, so a burst of unsolicited events/ACL frames does not silently
 * drop everything after the first one. */
/*
 * 32 usable slots per direction, raised from 8 in 0.13.0.0.
 *
 * 8 was chosen when nothing had ever pended a read on this driver. It is not
 * enough once the stack is live: HCI Inquiry delivers a burst of Inquiry
 * Result events, and IOCTL_BTHX_WRITE_HCI blocks the parent's SEQUENTIAL queue
 * for the whole duration of a command -- so BthMini's reads cannot be
 * dispatched while a command is in flight, and every event that arrives in
 * that window has to be held here. Overflow is now the only remaining way this
 * driver can lose an inbound frame, it is counted, and 32 makes it require a
 * burst four times deeper than the one that was already dropping frames.
 */
#define APPLE_BCM_BT_INBOUND_QUEUE_DEPTH 33u /* AppleBcmRing usable = 32 */
#define APPLE_BCM_BT_SCO_RX_RING_DEPTH   32u /* power of two */

typedef struct _APPLE_BCM_BT_SCO_RX_FRAME {
    uint16_t Length;
    uint8_t Data[APPLE_BCM_BT_SCO_FOOTER_SIZE];
} APPLE_BCM_BT_SCO_RX_FRAME;

typedef struct _APPLE_BCM_BT_INBOUND_FRAME {
    uint16_t Length;
    /*
     * When the frame was taken off the controller's completion ring. The gap
     * between this and the moment it is handed to a reader is the only half of
     * the delivery latency this driver owns, and it is the field that tells a
     * slow session apart: a large value means the READ PUMP is the bottleneck,
     * a small one means the frame sat in the CONTROLLER's ring before anything
     * drained it -- two different repairs.
     */
    uint64_t EnqueuedQpc;
    uint8_t Data[APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE];
} APPLE_BCM_BT_INBOUND_FRAME;

/*
 * One outstanding host command. InUse is kept explicit rather than inferred
 * from a zero opcode, because opcode 0x0000 is a real thing on this interface
 * -- it is how the controller re-grants command credit, and 0.16.0.0 already
 * had to stop a 0x0000 Command Complete satisfying a real command's wait.
 */
#define APPLE_BCM_BT_HOST_COMMAND_SLOTS 16u

typedef struct _APPLE_BCM_BT_HOST_COMMAND_SLOT {
    uint64_t SentQpc;
    uint16_t Opcode;
    uint16_t InUse;
} APPLE_BCM_BT_HOST_COMMAND_SLOT;

typedef struct _APPLE_BCM_BT_DEVICE_CONTEXT {
    WDFDEVICE Device;
    PUCHAR Bar0;
    ULONG Bar0Length;
    PUCHAR Bar2;
    ULONG Bar2Length;
    ULONG Bar2Offset;
    WDFDMAENABLER DmaEnabler;
    WDFCOMMONBUFFER FirmwareBuffer;
    WDFCOMMONBUFFER ContextBuffer;
    WDFCOMMONBUFFER AclH2dPayloadBuffer;
    WDFCOMMONBUFFER AclD2hPayloadBuffer;

    WDFQUEUE BthxQueue;
    WDFQUEUE PendingEventReads;
    WDFQUEUE PendingAclReads;
    BOOLEAN BthxQueueStopped;
    BOOLEAN PendingReadsPurged;
    WDFSPINLOCK EventLock;
    WDFSPINLOCK RingLock;

    /* Bounded inbound-frame queues, protected by EventLock. */
    APPLE_BCM_RING EventQueue;
    APPLE_BCM_BT_INBOUND_FRAME EventQueueStorage[APPLE_BCM_BT_INBOUND_QUEUE_DEPTH];
    APPLE_BCM_RING AclRxQueue;
    APPLE_BCM_BT_INBOUND_FRAME AclRxQueueStorage[APPLE_BCM_BT_INBOUND_QUEUE_DEPTH];

    /* Legacy single-slot path kept for the synthetic bootstrap's synchronous
     * command/response helper; superseded by EventQueue for everything else. */
    UCHAR PendingEvent[APPLE_BCM_BT_MAX_EVENT_SIZE];
    ULONG PendingEventLength;

    BOOLEAN SyntheticDevice;
    BOOLEAN PhysicalDevice;
    BOOLEAN TransportReady;
    BOOLEAN ExtendedRingsReady;
    BOOLEAN ChildCreated;
    UCHAR ControlGeneration;
    UCHAR HciGeneration;
    UCHAR AclGeneration;
    UCHAR ScoGeneration;

    /* Physical-path-only state. */
    BUS_INTERFACE_STANDARD BusInterface;
    BOOLEAN BusInterfaceAcquired;

    /*
     * The variant this function was IDENTIFIED as, from configuration dword
     * 0x00 -- not assumed from the fact that the INF bound us.
     *
     * Every per-part constant hangs off this: the OTP window inside BAR0, the
     * BAR2 variant offset, and the chip id the BD_ADDR placeholder test needs.
     * They used to be BCM4388's, applied unconditionally, while the INF also
     * binds PCI\VEN_14E4&DEV_5F71 (BCM4387) to the same install section -- so a
     * 4387 would have taken BCM4388's 0x200000 BAR2 offset and addressed
     * registers 4 MiB above where they live. NULL means "no measured constants
     * for this device id"; bring-up stops rather than guessing.
     */
    const APPLE_BCM_BT_VARIANT *Variant;

    WDFINTERRUPT Interrupt;
    WDFSPINLOCK InterruptLock;
    KEVENT BootEvent;
    ULONG LastBootstage;
    ULONG LastRtiStatus;
    APPLE_BCM_BT_OTP_INFO Otp;
    BOOLEAN OtpValid;
    APPLE_BCM_BT_MANIFEST Manifest;
    BOOLEAN ManifestResolved;
    BOOLEAN FirmwareVerified;
    CHAR BoardType[APPLE_BCM_BT_MANIFEST_BOARD_MAX];
    UCHAR BdAddr[6];
    BOOLEAN BdAddrIsPlaceholder;

    /*
     * DART client + the single mapped arena. On the physical path these
     * replace every WDFCOMMONBUFFER above: Windows has no knowledge of the
     * Apple DART, so a WDF "logical address" is just a physical address and
     * would fault in m1n1's deny-all SID-1 domain. The common buffers stay in
     * use for the synthetic (QEMU) transport, where no DART is in the path.
     */
    APPLE_BCM_DART_CLIENT DartClient;
    APPLE_BCM_DART_ARENA Arena;
    BOOLEAN DartClientAcquired;
    BOOLEAN ArenaReady;
    BOOLEAN DartReleaseSafe;
    BOOLEAN WarmTransportRetained;
    BOOLEAN WarmFirmwareRebind;

    /* Arena sub-allocations (physical path only). */
    PUCHAR ContextVirtual;
    ULONGLONG ContextIova;
    PUCHAR AclH2dVirtual;
    ULONGLONG AclH2dIova;
    PUCHAR AclD2hVirtual;
    ULONGLONG AclD2hIova;
    PUCHAR FirmwareVirtual;
    ULONGLONG FirmwareIova;
    ULONG FirmwareLength;

    /*
     * Interrupt accounting and the MSI-delivery diagnosis this platform needs.
     * MSI is not yet known to be delivering on J414s, so bring-up must not
     * depend on it silently: InterruptCount proves whether any message ever
     * arrived, and PolledFallbackUsed records that a bounded, explicitly
     * logged register poll had to stand in for it.
     */
    volatile LONG InterruptCount;
    volatile LONG SpuriousInterruptCount;
    BOOLEAN MessageSignaledInterrupt;
    BOOLEAN PolledFallbackUsed;

    /*
     * The five-gate MSI diagnosis (AppleBcmCommon/AppleBcmInterruptDiag.h).
     * MessageSignaledInterrupt above records what the RESOURCE said; this
     * records what every stage of the request path actually did, including
     * whether IoConnectInterruptEx silently degraded the connect to a line
     * interrupt behind KMDF's FallBackServiceRoutine.
     */
    APPLE_BCM_INTERRUPT_FACTS InterruptFacts;

    /*
     * Phase 2 -- firmware boot, RTI and HCI -- runs exactly once per
     * PrepareHardware, from EvtDeviceD0EntryPostInterruptsEnabled, because
     * KMDF has not connected this device's interrupt until then.
     */
    BOOLEAN InterruptPhaseEligible;
    BOOLEAN InterruptPhaseComplete;

    /*
     * Completion routing. hci_bcm4377.c gives the interrupt handler exclusive
     * ownership of every completion ring and routes each entry to whichever
     * waiter is outstanding. This driver does the same through one drain
     * function shared by the DPC and by the senders' bounded poll loop, all
     * under InterruptLock -- which is what closes the control/HCI-versus-DPC
     * completion-ring race that was previously documented as a known gap and
     * only safe because the physical path was dead code.
     */
    BOOLEAN ControlAckPending;
    BOOLEAN ControlAckFailed;
    KEVENT ControlAckEvent;
    BOOLEAN CommandPending;
    KEVENT CommandEvent;
    UCHAR CommandResponse[APPLE_BCM_BT_MAX_EVENT_SIZE];
    ULONG CommandResponseLength;
    /*
     * WHICH command is outstanding, and whether its reply belongs to the host.
     *
     * CommandPendingOpcode exists because the drain used to consume the first
     * Command Complete/Status it saw while a command was pending WITHOUT
     * CHECKING THE OPCODE -- see AppleBcmBtHciReplyMatchesPending for why a
     * credit-grant NOP makes that unsafe rather than merely untidy.
     *
     * CommandSuppressPublish separates this driver's OWN commands (firmware
     * chunk uploads, HCI Reset, Read Local Version, Read BD_ADDR) from
     * BthMini's. The controller's reply to an internal command must be
     * absorbed: BthPort receiving a Command Complete for a command it never
     * issued is an unsolicited event, and the stack is entitled to treat it as
     * a protocol failure. BthMini's replies must NOT be absorbed -- they are
     * enqueued IN STREAM ORDER by the drain, which is the whole 0.16.0.0
     * ordering fix.
     *
     * All three are written and read under InterruptLock alongside
     * CommandPending itself.
     */
    USHORT CommandPendingOpcode;      /* unbiased; 0 = nothing outstanding */
    BOOLEAN CommandSuppressPublish;
    ULONGLONG CommandSentQpc;

    /*
     * HCI child devnode lifecycle, counted OUTSIDE the telemetry record.
     *
     * The record is a plain struct with no lock, written from the parent's
     * PASSIVE_LEVEL BTHX queue; these callbacks belong to a different device
     * and can run concurrently with it. Interlocked LONGs are the cheapest
     * correct answer, and AppleBcmBtPersistTelemetry folds them into the record
     * on the one thread that is about to write it.
     */
    volatile LONG ChildPrepareHardwareCount;
    volatile LONG ChildReleaseHardwareCount;
    volatile LONG ChildD0EntryCount;
    volatile LONG ChildD0ExitCount;
    volatile LONG ChildLifecycleMask;

    /*
     * Unrecognised BTHX control codes. Counted here rather than written
     * straight into the record for the same reason: the child PDO's queue is
     * the one place this can be observed, and that queue -- matching the
     * reference transport -- is allowed to dispatch at DISPATCH_LEVEL.
     */
    volatile LONG UnknownDdiCount;
    volatile LONG UnknownDdiCodeFirst;
    volatile LONG UnknownDdiCodeLast;

    /*
     * Set when AppleBcmBtRecordRefusedAccess refused an out-of-aperture MMIO
     * access. Latched here rather than written into the record because that
     * function runs from the DPC -- and from inside
     * AppleBcmBtDrainCompletionRings with InterruptLock held.
     */
    volatile LONG BarAccessRefused;

    /*
     * WHAT was refused, not merely THAT something was.
     *
     * MEASURED 2026-08-01: a cold boot took ESR 0x92000010 / DFSC 0x10 (a
     * synchronous external abort) at FAR 0x5c20f0408 with this driver in
     * StartPending, and the only thing this record could have said about it
     * was a single boolean. That is not enough to attribute an abort, and an
     * unattributed abort on this platform costs a boot per guess.
     *
     * These are interlocked for the same reason BarAccessRefused is: the
     * refusal site runs from the DPC, and from inside
     * AppleBcmBtDrainCompletionRings with InterruptLock held. FIRST-write
     * semantics, not last: the first refusal is the one that describes the
     * state the device was actually in, and every later one is downstream of
     * it.
     */
    volatile LONG BarRefusedCount;
    volatile LONG BarRefusedBar;    /* APPLE_BCM_BT_BAR_* + 1; 0 = none yet */
    volatile LONG BarRefusedOffset; /* the EFFECTIVE offset, windows included */
    volatile LONG BarRefusedLength;
    volatile LONG BarRefusedMappedLength;
    volatile LONG BarRefusedReason; /* APPLE_BCM_BT_BAR_REFUSAL_* */

    /*
     * THE VENDOR CONFIG WINDOWS ARE A PRECONDITION FOR TOUCHING BAR0 AT ALL.
     *
     * BAR0 on this part is a WINDOW, not a fixed aperture: configuration
     * dwords 0x70/0x74/0x78/0x80/0x84 decide which backplane addresses the
     * aperture decodes, and BAR0+0x415c (the OTP) aborts until they are
     * programmed -- measured, and recorded in the source-level contract as
     * "BCM4388 OTP needs the vendor windows". Being inside the granted
     * aperture is therefore NECESSARY BUT NOT SUFFICIENT, which is exactly
     * the property the aperture-length planner cannot see.
     */
    BOOLEAN VendorWindowsProgrammed;

    /*
     * WHICH HCI COMMAND WENT UNANSWERED.
     *
     * MEASURED 2026-08-01, with the radio live and enumerating: BthMini logged
     * Event ID 3 -- "A command sent to the adapter has timed out. The adapter
     * did not respond." -- three times in twenty minutes, and tore the stack
     * down mid-pair. The adapter HAD responded; this driver was destroying
     * inbound frames that arrived while no read was pended. The record could
     * say how many requests had been served and nothing at all about which
     * command was outstanding when the stack gave up.
     *
     * Opcodes are stored BIASED BY ONE so that 0 means "none seen": opcode
     * 0x0000 is not a legal HCI command, but relying on that to distinguish
     * "no command" from "command 0" is the kind of assumption that is wrong
     * once per project.
     *
     * All interlocked: written from the BTHX queue at PASSIVE_LEVEL, completed
     * from the DPC, and folded into the record at persist time like every
     * other cross-IRQL counter here.
     */
    volatile LONG HciCommandsWritten;
    volatile LONG HciCommandsCompleted;
    volatile LONG HciCommandTimeouts;
    volatile LONG HciLastCommandOpcode;   /* biased +1 */
    volatile LONG HciLastCompletedOpcode; /* biased +1 */
    /*
     * Inbound frames this driver could not deliver. EventQueueDrops is now the
     * ONLY way an event can be lost (the no-reader path leaves frames queued),
     * so a nonzero value here is a direct, actionable "make the queue deeper
     * or drain it sooner" and nothing else.
     */
    volatile LONG HciEventDropCount;
    volatile LONG HciAclDropCount;
    /*
     * How often the drain found frames waiting and no pended read. Benign
     * now -- the frames stay queued -- but it measures how hard the sequential
     * queue is stalling BthMini's read pump, which is the pressure that made
     * the old drop path fire.
     */
    volatile LONG HciNoReaderCount;

    /* ------------------------------------------------------------------ *
     * THE RUNTIME BLOCK (0.16.0.0). Everything above describes a start;
     * everything here describes a SESSION.
     *
     * These exist because the 2026-08-02 pairing attempt -- which stalled on
     * "Connecting" for seconds and then succeeded -- left no evidence at all:
     * the record is persisted only when the transport DDI sees something new,
     * and after BthMini's first write nothing is ever new again. The poll
     * timer now re-persists on a throttled cadence, and these are what it
     * carries.
     * ------------------------------------------------------------------ */
    /* Which site pulled frames out of the completion rings. If DrainFromDpc
     * stays 0 while the others climb, MSI is not delivering on this platform
     * and every event in the session was found by a poll. */
    volatile LONG DrainFromDpc;
    volatile LONG DrainFromCommandPoll;
    volatile LONG DrainFromReadIoctl;
    volatile LONG DrainFromTimer;
    /* Frames actually handed to a reader, as opposed to merely queued. */
    volatile LONG InboundEventsDelivered;
    volatile LONG InboundAclDelivered;
    /* IOCTL-originated commands only. HciCommandsWritten counts EVERY command
     * placed on the ring, so that it and HciCommandsCompleted count the same
     * population -- the mismatch that made a 0.14.0.0 record read
     * "1 written, 99 completed". */
    volatile LONG HciHostCommandsWritten;
    /* A Command Complete/Status whose opcode was not the pending one. */
    volatile LONG HciReplyMismatchCount;
    volatile LONG HciLastMismatchOpcode; /* biased +1 */
    /* High-water marks, in microseconds. */
    volatile LONG MaxEventDeliveryLatencyUs;
    volatile LONG MaxCommandLatencyUs;
    /* Deepest occupancy either inbound ring ever reached, so a zero drop count
     * can be read as "never close" rather than only "never overflowed". */
    volatile LONG EventQueueHighWater;
    volatile LONG AclQueueHighWater;
    /* Raised by anything worth re-persisting; cleared by the persisting
     * thread. Without it the timer would write the registry every tick. */
    volatile LONG RuntimeDirty;

    /*
     * THE ACL RECEIVE BLOCK. See the drain's AppleBcmBtAclD2H branch for what
     * these measure and why the path they measure was wrong until 0.16.0.0.
     *
     * AclFromMappedPoolCount rising is the direct proof the corrected read is
     * in effect; MalformedCompletionCount was structurally unrecordable before
     * this version, because a completion matching neither accepted shape fell
     * out of an if/else with nothing counting it.
     */
    volatile LONG AclFromMappedPoolCount;
    volatile LONG MalformedCompletionCount;
    volatile LONG MalformedCompletionRing;
    volatile LONG MalformedCompletionLength;
    volatile LONG TruncatedFrameCount;
    volatile LONG MaxAclFrameLength;
    /*
     * WHERE THE LAST DELIVERED INBOUND ACL PAYLOAD ACTUALLY WAS -- the
     * record's AclPayloadSource (0 none yet, 1 mapped pool, 2 completion
     * footer). Until 0.20.0.0 the persist path hard-coded 1 as a build
     * marker, which silently asserted the mapped pool was the ONLY inbound
     * ACL location. MEASURED 2026-08-03: the BCM4388 delivers small inbound
     * ACL frames IN THE COMPLETION FOOTER with the PAYLOAD_MAPPED flag
     * clear, exactly as hci_bcm4377.c:670-683 handles and :928-935
     * documents, and the flags-blind drain destroyed all eight frames of a
     * DualSense session as "malformed".
     */
    volatile LONG AclPayloadSourceLast;

    /*
     * THE v14 INBOUND-SOURCE BLOCK. Every one of these exists because on
     * 2026-08-05 a record could report a completely healthy transport --
     * 143 commands written and 143 completed, zero timeouts, zero drops, zero
     * malformed completions, zero truncations -- while the Add-a-device modal
     * was the one surface that did not work. A clean record that cannot rule
     * anything out is the gap, not the health.
     *
     * ScoInboundFrames / ScoInboundDropped: ring 4 was the last place in
     * this driver that published bytes to BthPort without validating them.
     * EventPayloadMappedCount: the event branch never looked at the flags byte
     * the ACL branch was taught to honour in 0.20.0.0.
     * ExtendedInquiryResults / LeMetaEvents: the two event codes that exist
     * ONLY while the Add-a-device modal is scanning, so a session in which it
     * was opened and both stayed 0 moves the fault out of this driver.
     * EventLastCompletionFlags / EventLastCompletionRingBiased: the shape of
     * the last event published, read off the record rather than reconstructed.
     */
    volatile LONG ScoInboundFrames;
    volatile LONG ScoInboundDropped;
    volatile LONG EventPayloadMappedCount;
    volatile LONG ExtendedInquiryResults;
    volatile LONG LeMetaEvents;
    volatile LONG EventLastCompletionFlags;
    volatile LONG EventLastCompletionRingBiased;

    /*
     * HOST-COMMAND LATENCY, WHICH NOTHING IN THIS DRIVER HAS EVER MEASURED.
     *
     * MaxCommandLatencyUs times only the driver's own bring-up commands: it is
     * raised under CommandPending, and both CommandPending and CommandSentQpc
     * are written only inside AppleBcmBtSendHciCommand's `if (SuppressPublish)`
     * block, which host commands never enter. So the one number anybody would
     * reach for to answer "is the Bluetooth stack waiting on us?" describes
     * firmware download instead, and on 2026-08-05 it was read as if it did
     * not.
     *
     * Host commands are fire-and-forget by the 0.18.0.0 write contract, so
     * pairing a reply with its command needs a table rather than a single
     * pending slot: the stack may have several outstanding at once, and the
     * Add-a-device modal issues the deepest burst in the system. Sixteen slots
     * are searched linearly under InterruptLock -- the lock the drain already
     * holds -- and a burst deeper than that is COUNTED rather than silently
     * mismeasured.
     */
    APPLE_BCM_BT_HOST_COMMAND_SLOT
        HostCommands[APPLE_BCM_BT_HOST_COMMAND_SLOTS];
    volatile LONG HostCommandLatencySamples;
    volatile LONG HostCommandLatencyMaxUs;
    volatile LONG64 HostCommandLatencySumUs;
    volatile LONG HostCommandLatencyBuckets[APPLE_BCM_BT_LATENCY_BUCKETS];
    volatile LONG HostCommandsUnmatched;
    volatile LONG HostCommandSlotExhausted;

    /*
     * THE BCM4388's RESERVED-PHY-BIT ERRATUM, COUNTED SO IT STOPS BEING A
     * HYPOTHESIS. LeExtAdvReports is every LE Extended Advertising Report this
     * driver walked; LeExtAdvPhyFixups is how many of them actually carried
     * reserved bits in Primary/Secondary_PHY. Reports > 0 with Fixups == 0
     * would mean the erratum upstream declares for this exact part
     * (hci_bcm4377.c:2521) does not fire here; Fixups tracking Reports means it
     * fires on every report, which is what the upstream quirk implies.
     */
    volatile LONG LeExtAdvReports;
    volatile LONG LeExtAdvPhyFixups;

    /*
     * THE OTHER TWO BCM4388 QUIRKS THE REFERENCE DECLARES AND 0.21.0.0 DID NOT
     * PORT (hci_bcm4377.c:2520-2522 sets THREE host quirks; only the
     * ext-adv-PHY one above was carried). Same companion-pair discipline as
     * the pair above: Replies counts every matching Command Complete this
     * driver walked, Stripped counts the ones that actually carried the false
     * claim -- so "the reply never passed this shim" and "the chip does not
     * claim it here" stay distinguishable in the record.
     *
     * LeFeaturesReplies/LeCodedPhyStripped: LE_Read_Local_Supported_Features
     * (0x2003) replies, and how many claimed LE Coded PHY (LE_Features[1] bit
     * 0x08) before this driver cleared it. Upstream marks the claim broken for
     * this silicon (HCI_QUIRK_BROKEN_LE_CODED, hci_bcm4377.c:2395-2396).
     *
     * LocalCommandsReplies/MwsSupportStripped: Read_Local_Supported_Commands
     * (0x1002) replies, and how many claimed Get_MWS_Transport_Layer_
     * Configuration support (octet 30 bit 0x08) before this driver cleared it
     * (HCI_QUIRK_BROKEN_MWS_TRANSPORT_CONFIG, hci_bcm4377.c:2391-2392).
     */
    volatile LONG LeFeaturesReplies;
    volatile LONG LeCodedPhyStripped;
    volatile LONG LocalCommandsReplies;
    volatile LONG MwsSupportStripped;
    /*
     * OVERFLOW POLICY EVIDENCE. Every event-queue overflow still loses exactly
     * one frame and still raises HciEventDropCount; this counts the overflows
     * resolved by evicting the STALEST refreshable frame so the ARRIVING one
     * -- under the modal's scan flood, preferentially the Command Complete the
     * stack is timing -- got in. HciEventDropCount minus this (minus oversize
     * and failed-delivery drops) is the count of arriving frames refused
     * because the queue was full of protected command replies.
     */
    volatile LONG EventOldestEvicted;

    /*
     * THE v17 CLICK-VISIBILITY BLOCK (0.24.0.0).
     *
     * HostOpcodeRing/-Counter: the last 24 HCI command opcodes received from
     * BthPort over IOCTL_BTHX_WRITE_HCI, raw and in order, with a monotonic
     * counter -- written in AppleBcmBtNoteHostCommandSent under InterruptLock
     * (which that function already takes) and copied into the record under
     * the same lock at persist time, exactly like TraceEntries. This is the
     * field that decides the standing Add-a-device question: a click that
     * leaves the counter unchanged issued NOTHING to this driver.
     *
     * The four scan-command counters and the last-seen scan shape are
     * interlocked like every other cross-IRQL counter: the counters and the
     * request-side shape (last 0x2041 Scanning_PHYs, last enable byte) are
     * written from the BTHX queue at command receipt; the completion-side
     * shape (last completed scan opcode + status, biased +1) from the drain.
     */
    USHORT HostOpcodeRing[APPLE_BCM_BT_TELEMETRY_OPCODE_RING_DEPTH];
    ULONG HostOpcodeRingCounter;
    volatile LONG LeExtScanParamCmds;
    volatile LONG LeExtScanEnableCmds;
    volatile LONG LeLegacyScanParamCmds;
    volatile LONG LeLegacyScanEnableCmds;
    volatile LONG LeScanLastCompletedOpcode;   /* unbiased; 0 = none seen */
    volatile LONG LeScanLastCompletionStatus;  /* biased +1; 0 = none seen */
    volatile LONG LeExtScanLastPhys;           /* 0 = no 0x2041 seen */
    volatile LONG LeScanLastEnable;            /* biased +1; 0 = none seen */

    /*
     * The rolling event trace, written under InterruptLock in the drain and
     * copied into the record at persist time. It lives here rather than in the
     * record for the same reason every other cross-IRQL counter does: the
     * record has no lock and is written from a PASSIVE_LEVEL queue, while the
     * drain runs from the DPC.
     */
    APPLE_BCM_BT_TELEMETRY_EVENT_TRACE TraceEntries[APPLE_BCM_BT_TRACE_DEPTH];
    ULONG TraceCount;
    ULONGLONG TraceLastQpc;

    /*
     * THE PERIODIC COMPLETION-RING POLL.
     *
     * Before this existed the rings had two drain sites, and BOTH of them
     * required the host to be mid-command: the MSI DPC (if MSI delivers at
     * all, which no record has ever confirmed on this platform) and the poll
     * slice inside AppleBcmBtWaitRouted. An unsolicited event therefore sat in
     * the ring until the host happened to write the next command -- which for
     * a Connection Complete during pairing is "until the Bluetooth stack's own
     * retry timer fires", i.e. seconds.
     */
    WDFTIMER PollTimer;
    WDFWORKITEM PersistWorkItem;
    ULONG PollIntervalMs;             /* fallback rate; 0 = disabled */
    ULONG PollIdleIntervalMs;         /* rate after MSI proves itself */
    BOOLEAN PollTimerBackedOff;       /* the demotion has happened */
    volatile LONG PollStopping;
    volatile LONG DisplayOff;
    PVOID DisplayStateHandle;
    volatile LONG PollTicks;
    /* Drains that returned on the lock-free pre-check without taking a single
     * lock or touching the arena. The evidence that an idle poll is free. */
    volatile LONG DrainSkippedIdle;
    ULONG TelemetryPersistIntervalMs; /* 0 = never re-persist */
    /*
     * TRUE when TelemetryPersistIntervalMs was EXPLICITLY present in the
     * registry. An explicit interval is an operator asking for a cadence, so
     * the poll timer then re-persists every elapsed interval EVEN WHEN
     * NOTHING IS DIRTY -- the 0.22.0.0 modal investigation died on exactly
     * this: PollTicks was frozen across captures, so "the record did not
     * change after the click" could not be told apart from "the record was
     * never rewritten after the click". Default (value absent) keeps the
     * dirty gate, so an idle radio still costs zero registry writes.
     */
    BOOLEAN TelemetryPersistExplicit;
    ULONGLONG LastPersistQpc;
    ULONGLONG PerformanceFrequency;

    /*
     * COLD OR WARM, decided before anything destructive runs. See
     * AppleBcmBtProbeStartPath. Plain (not interlocked) because the whole
     * block is written once, from PrepareHardware, before the interrupt is
     * connected and before any queue can dispatch.
     */
    UCHAR StartPath;             /* APPLE_BCM_BT_START_PATH */
    UCHAR StartPathPrecondition; /* APPLE_BCM_BT_PRECONDITION */
    ULONG StartPathWindowMask;
    ULONG StartPathBootstage;
    ULONG StartPathRtiStatus;

    /*
     * The child PDO's forwarder failing to hand a request to the parent. The
     * child's queue is DISPATCH-capable, so this cannot touch the record
     * either; it is folded in at persist time like everything else here.
     */
    volatile LONG ChildForwardFailureCount;
    volatile LONG ChildForwardFailureStatus;

    /*
     * What IOCTL_BTHX_QUERY_CAPABILITIES last published. Re-read from the
     * device hardware key on every query, so an operator can change a
     * capability and restart the child devnode alone -- no rebuild, no reboot,
     * and no parent restart. See AppleBcmBtQueryDeclaredCapabilities.
     */
    ULONG DeclaredMaxAclTransferInSize;
    UCHAR DeclaredScoSupport;
    UCHAR DeclaredMaxScoChannels;
    UCHAR DeclaredFlags;

    volatile LONG BarGateClosed;
    BOOLEAN SuspendedByD0Exit;
    BOOLEAN ColdS4ResumePending;

    /* Native Bluetooth HFP / SCO-bypass audio state. */
    PVOID HfpState;
    APPLE_BCM_BT_SCO_LINK_STATE ScoLink;
    APPLE_BCM_BT_SCO_HOST_CONFIG ScoHostConfig;
    volatile LONG ScoRoutingConfigured;
    volatile LONG ScoOutboundFrames;
    volatile LONG ScoOutboundErrors;
    volatile LONG Sco043dCount;
    UCHAR ScoLast043d[64];
    ULONG ScoLast043dLen;
    volatile LONG Sco2cCount;
    UCHAR ScoLast2c[24];
    ULONG ScoLast2cLen;
    volatile LONG ScoDiscCount;
    volatile LONG ScoLastDiscHandle;
    volatile LONG ScoLastDiscReason;
    volatile LONG AnyDiscCount;
    volatile LONG AnyLastDiscHandle;
    volatile LONG AnyLastDiscReason;
    volatile LONG HostDiscCount;
    volatile LONG HostLastDiscHandle;
    volatile LONG HostLastDiscReason;
    volatile LONG VendorEvtCount;
    UCHAR LastVendorEvt[32];
    ULONG LastVendorEvtLen;
    volatile LONG NocpCount;
    UCHAR LastNocp[16];
    ULONG LastNocpLen;
    volatile LONG ScoLastRxLen;
    UCHAR ScoLastRxSample[20];
    ULONG ScoLastRxSampleLen;
    APPLE_BCM_BT_SCO_RX_FRAME ScoRxRing[APPLE_BCM_BT_SCO_RX_RING_DEPTH];
    ULONG ScoRxHead;
    ULONG ScoRxTail;

    APPLE_BCM_BT_TELEMETRY_RECORD Telemetry;
} APPLE_BCM_BT_DEVICE_CONTEXT, *PAPPLE_BCM_BT_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BCM_BT_DEVICE_CONTEXT,
                                   AppleBcmBtGetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleBcmBtEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleBcmBtEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleBcmBtEvtReleaseHardware;
EVT_WDF_OBJECT_CONTEXT_CLEANUP AppleBcmBtEvtDeviceCleanup;
EVT_WDF_DEVICE_D0_ENTRY AppleBcmBtEvtD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED
    AppleBcmBtEvtD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT AppleBcmBtEvtD0Exit;
/*
 * BOTH major functions are routed, on BOTH devices.
 *
 * bthxddi.h describes IOCTL_BTHX_* as "kernel-level (internal) IOCTLs", and
 * this driver used to register only the internal handler. Microsoft's
 * reference transport (Windows-driver-samples/bluetooth/serialhcibus) registers
 * only EvtIoDeviceControl, on both its PDO and its FDO -- and a request type
 * with no dispatch target is completed by the framework with
 * STATUS_INVALID_DEVICE_REQUEST before the driver is ever consulted, which is
 * the 0xC0000010 that made BthMini's AddDevice fail on the live J414s. Routing
 * both costs nothing and cannot be wrong; the telemetry record now says which
 * one the stack actually used.
 */
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleBcmBtEvtIoctl;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL AppleBcmBtEvtInternalIoctl;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleBcmBtEvtChildIoctl;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL AppleBcmBtEvtChildInternalIoctl;

/*
 * The HCI child devnode's own PnP/power callbacks, registered for the same
 * reason the reference transport registers them (serialhcibus/pdo.c:612-619)
 * plus one this project needs more: they are the only evidence we can produce
 * about whether the child's START reached D0. With the child at
 * CM_PROB_FAILED_START and every BTHX request answered successfully, "did our
 * PDO start?" is the question that decides whether the failure is ours at all.
 */
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleBcmBtEvtChildPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleBcmBtEvtChildReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleBcmBtEvtChildD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleBcmBtEvtChildD0Exit;
EVT_WDF_INTERRUPT_ISR AppleBcmBtEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC AppleBcmBtEvtInterruptDpc;

/*
 * Structured start-telemetry: persisted to the driver's own software key
 * (PLUGPLAY_REGKEY_DRIVER), never the device hardware key -- see
 * AppleBcmBluetoothTelemetry.h. Every call site logs on write failure
 * instead of silently discarding it.
 */
VOID AppleBcmBtPersistTelemetry(PAPPLE_BCM_BT_DEVICE_CONTEXT Context);

#endif
