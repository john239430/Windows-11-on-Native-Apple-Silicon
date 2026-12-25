/* SPDX-License-Identifier: MIT */
#include "AppleDisplayInternal.h"

static VOID AppleDisplayCursorWorker(_In_ PVOID Context);
static VOID AppleDisplayRingWorker(_In_ PVOID Context);
static VOID AppleDisplayQueueRingWorker(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ ULONG WakeSource);

/* ---- boilerplate DDIs ---- */

NTSTATUS AppleDisplayDispatchIoRequest(
    _In_ const PVOID MiniportDeviceContext, _In_ ULONG VidPnSourceId,
    _In_ PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(VidPnSourceId);
    UNREFERENCED_PARAMETER(VideoRequestPacket);
    return STATUS_NOT_IMPLEMENTED;
}

/*
 * Inbound DCP mailbox ISR. Runs at DIRQL.
 *
 * The DCP `recv-not-empty` line (AIC 935) is LEVEL triggered and is silenced
 * only by emptying the I2A FIFO -- there is no write-one-to-clear status bit.
 * That makes the previous implementation, which returned FALSE
 * unconditionally, actively dangerous rather than merely inert: had the
 * interrupts ever been published, one inbound DCP message would have asserted
 * the line forever and the HAL would have re-entered this routine at DIRQL
 * until the machine was power-cycled.
 *
 * So the rule is absolute and is enforced by asi_disp_isr_classify: this
 * routine NEVER claims the interrupt without having taken at least one
 * message off the FIFO. Draining is bounded (ASI_DISP_ISR_DRAIN_BUDGET) so it
 * cannot sit at DIRQL indefinitely; if more remains the line stays asserted
 * and the HAL simply calls again, which is correct for a level-triggered
 * source.
 *
 * Unreachable in the shipping configuration: DISP.asl publishes no interrupts
 * unless built with NTASI_ENABLE_DISPLAY_INTERRUPTS, so InterruptsReady is
 * FALSE and this returns FALSE immediately. See
 * docs/j414s-display-driver.md SS7.
 */
/* File scope rather than an APPLE_DISPLAY_DEVICE field: that struct is
 * embedded in AGXW_ADAPTER ahead of every crash-decoder anchor, and one more
 * ULONG moves all of them. One DCP complex, one counter. */
volatile LONG AppleDisplayIsrRingBackpressure;
volatile LONG AppleDisplayIsrGatedEntries;
volatile LONG AppleDisplayIsrGateDiscards;
volatile LONG AppleDisplayIsrGateReason;
volatile LONG64 AppleDisplayIsrGateSinceTime;

/* File-scope 512-slot ISR ring: keeps APPLE_DISPLAY_DEVICE (embedded ahead of
 * AGXW_ADAPTER crash-decoder anchors) byte-identical while preventing 32-slot
 * login/ProMotion bursts from dropping A407/A408 ACKs. */
static struct asi_disp_isr_large_ring AppleDisplayLargeIsrRing;
static volatile LONG AppleDisplayRuntimeFailCount;
static volatile LONG AppleDisplayRuntimeRecoveryAttempts;
#define APPLE_DISPLAY_MAX_RUNTIME_RECOVERIES 4L
#define APPLE_DISPLAY_WATCHDOG_BACKSTOP_US 25000u
#define APPLE_DISPLAY_RUNTIME_FAIL_DCPEP_ERROR 1u
#define APPLE_DISPLAY_RUNTIME_FAIL_PRESENTS_CLOSED 2u

#define APPLE_DISPLAY_ISR_ADMISSION_CLOSED ((LONG64)(1ull << 63))
static volatile LONG64 AppleDisplayIsrAdmissionGate =
    APPLE_DISPLAY_ISR_ADMISSION_CLOSED;
static PAPPLE_DISPLAY_DEVICE volatile AppleDisplayAsyncOwner;
static volatile LONG AppleDisplayDpcQueued;

/* EX_RUNDOWN_REF is limited to DISPATCH_LEVEL. The display ISR runs at DIRQL,
 * so its lifetime gate uses only interlocked operations. The high bit closes
 * admission and the remaining bits count ISR calls that may still touch MMIO. */
static BOOLEAN AppleDisplayIsrEnter(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    LONG64 Gate;

    if (Device == NULL ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device) {
        return FALSE;
    }
    for (;;) {
        Gate = InterlockedCompareExchange64(
            &AppleDisplayIsrAdmissionGate, 0, 0);
        if ((Gate & APPLE_DISPLAY_ISR_ADMISSION_CLOSED) != 0)
            return FALSE;
        if (InterlockedCompareExchange64(
                &AppleDisplayIsrAdmissionGate, Gate + 1, Gate) == Gate) {
            break;
        }
    }
    if (InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device ||
        (InterlockedCompareExchange64(
             &AppleDisplayIsrAdmissionGate, 0, 0) &
         APPLE_DISPLAY_ISR_ADMISSION_CLOSED) != 0) {
        (VOID)InterlockedDecrement64(&AppleDisplayIsrAdmissionGate);
        return FALSE;
    }
    return TRUE;
}

static VOID AppleDisplayIsrLeave(VOID)
{
    (VOID)InterlockedDecrement64(&AppleDisplayIsrAdmissionGate);
}

static BOOLEAN AppleDisplayInterruptRoutineOwned(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ ULONG MessageNumber)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Rtkit;
    uint32_t Drained = 0;
    uint32_t Gate = 0;
    BOOLEAN MorePending;
    enum asi_disp_isr_action Action;

    UNREFERENCED_PARAMETER(MessageNumber);
    Rtkit = &Device->DcpPlatform.Rtkit;

    /* Why a declined DCP interrupt cannot simply return FALSE.
     *
     * Vector 935 is dcp0's ASC recv-not-empty line and it is LEVEL triggered:
     * it stays asserted for exactly as long as the I2A FIFO is non-empty. This
     * routine is the only consumer of that FIFO -- the AGX half skips its own
     * drain entirely when MessageNumber is non-zero -- so a gate that declines
     * the interrupt leaves a line nothing on the machine will ever deassert.
     *
     * Measured on 0.1.772, dead adapter and frozen desktop: ISR entries went
     * 670369 -> 1560505 in 40 s (~22k/s) with claims, mailbox_messages and
     * display_claims all frozen, isr_ring_backpressure=0, and two CPUs parked
     * in HalExtAppleInterruptController.dll right after its AIC_EVENT read.
     * presents=1/1 completions=0: the very first present's A407 reply was
     * sitting in that FIFO the whole time.
     *
     * The gates themselves are legitimate. Until the DCPEP ring is armed the
     * PASSIVE reader owns the FIFO -- that is how the firmware boot handshake
     * runs -- and draining underneath it would eat its replies. What was
     * missing is that nothing BOUNDED them. A gate is only ever correct while
     * its owner is making progress; once the line has been declined tens of
     * thousands of times, the owner is not coming back and the machine is
     * being killed by the refusal. So the gate is honoured, then overridden. */
    if (!Device->DcpPlatform.InterruptsReady) {
        Gate = APPLE_DISPLAY_ISR_GATE_NOT_READY;
    } else if (Rtkit->MailboxRegisters == NULL) {
        Gate = APPLE_DISPLAY_ISR_GATE_NO_REGISTERS;
    } else if (!AppleDisplayDcpepRingIsArmed()) {
        Gate = APPLE_DISPLAY_ISR_GATE_RING_UNARMED;
    }
    if (Gate != 0u) {
        ULONG64 Now = KeQueryInterruptTime();
        ULONG64 Since;

        (VOID)InterlockedExchange(&AppleDisplayIsrGateReason, (LONG)Gate);
        (VOID)InterlockedIncrement(&AppleDisplayIsrGatedEntries);
        /* WALL CLOCK, not a count. 0.1.773 bounded this at 4096 consecutive
         * declines and that broke boot: while the PASSIVE reader legitimately
         * owns the FIFO the line is asserted the whole time, so the ISR is
         * re-entered at tens of thousands per second and blows any count
         * bound in well under a second -- then eats the handshake's own
         * replies and bring-up never finishes.
         *
         * A handshake completes in milliseconds. Only a gate still up seconds
         * later is a livelock. Time is the property that actually separates
         * them; entry count does not. KeQueryInterruptTime is safe at DIRQL
         * and does not depend on the very interrupt that is storming. */
        Since = InterlockedCompareExchange64(
            (volatile LONG64 *)&AppleDisplayIsrGateSinceTime, 0, 0);
        if (Since == 0u) {
            (VOID)InterlockedCompareExchange64(
                (volatile LONG64 *)&AppleDisplayIsrGateSinceTime,
                (LONG64)Now, 0);
            return FALSE;
        }
        if (Rtkit->MailboxRegisters == NULL ||
            Now - Since < APPLE_DISPLAY_ISR_GATE_DRAIN_DELAY_100NS) {
            return FALSE;
        }
        /* Past the threshold the gate has stopped being a handshake and
         * started being a livelock. Drain and discard so the line drops. A
         * discarded reply costs one swap, which the tracker abandons on its
         * deadline; a line nobody deasserts costs the machine. */
        while (Drained < ASI_DISP_ISR_DRAIN_BUDGET &&
               AppleDisplayRtkitPlatformIsrPeek(Rtkit)) {
            uint64_t Payload;
            uint32_t Endpoint;

            AppleDisplayRtkitPlatformIsrReceive(Rtkit, &Payload, &Endpoint);
            (VOID)InterlockedIncrement(&AppleDisplayIsrGateDiscards);
            Drained++;
        }
        return Drained != 0u ? TRUE : FALSE;
    }
    (VOID)InterlockedExchange(&AppleDisplayIsrGatedEntries, 0);
    (VOID)InterlockedExchange64(
        (volatile LONG64 *)&AppleDisplayIsrGateSinceTime, 0);
    Device->IsrEntries++;

    while (Drained < ASI_DISP_ISR_DRAIN_BUDGET) {
        uint64_t Payload;
        uint32_t Endpoint;

        if (!AppleDisplayRtkitPlatformIsrPeek(Rtkit)) {
            break;
        }
        AppleDisplayRtkitPlatformIsrReceive(Rtkit, &Payload, &Endpoint);
        /* Pop FIRST, then find room. The reverse -- check for room and leave a
         * message in the FIFO when the ring is full -- deadlocks the machine.
         *
         * The old comment reasoned that the level line would keep re-entering
         * "after the consumer catches up". The consumer is
         * AppleDisplayRingWorker, a PASSIVE work item. An asserted level line
         * re-enters this routine at DIRQL, and DIRQL starves PASSIVE work, so
         * the consumer never runs, the ring never drains, and the line stays
         * asserted. Once the ring fills, it cannot recover by construction.
         *
         * Measured on 0.1.771: ISR entries=1091373 against claims=777 and
         * display_claims frozen at 31, with mailbox_messages=1115 draining
         * normally on the doorbell path. The DCP line screamed 1.09 million
         * times, the adapter died and the desktop froze. A non-zero
         * MessageNumber also skips the AGX FIFO drain entirely, so this
         * routine is the ONLY thing that can deassert that line.
         *
         * Dropping a message costs at most one lost completion, and the swap
         * tracker already abandons an overdue swap on its deadline
         * (ASI_DISP_SWAP_ABANDON_DEADLINE). A livelocked machine costs
         * everything, and it cannot be measured from inside itself. */
        if (asi_disp_isr_large_ring_full(&AppleDisplayLargeIsrRing)) {
            (VOID)InterlockedIncrement(&AppleDisplayIsrRingBackpressure);
            Drained++;
            continue;
        }
        (VOID)asi_disp_isr_large_ring_push(&AppleDisplayLargeIsrRing, Payload,
                                           Endpoint);
        Drained++;
    }
    MorePending = AppleDisplayRtkitPlatformIsrPeek(Rtkit);
    Action = asi_disp_isr_classify(Drained, MorePending != FALSE);
    if (Action == ASI_DISP_ISR_NOT_OURS) {
        Device->IsrEntriesNotOurs++;
        return FALSE;
    }
    if (InterlockedCompareExchange(&AppleDisplayDpcQueued, 1, 0) == 0) {
        /* The unified miniport publishes this request through its scheduler
         * generation after this routine returns. Standalone AppleDisplay has
         * no outer producer, so it queues dxgkrnl directly. */
        if (!Device->EmbeddedSuppressNotifyDpc) {
            Device->DxgkInterface.DxgkCbQueueDpc(
                Device->DxgkInterface.DeviceHandle);
        }
    }
    return TRUE;
}

BOOLEAN AppleDisplayInterruptRoutine(
    _In_ const PVOID MiniportDeviceContext, _In_ ULONG MessageNumber)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    BOOLEAN Claimed;

    if (!AppleDisplayIsrEnter(Device))
        return FALSE;
    Claimed = AppleDisplayInterruptRoutineOwned(Device, MessageNumber);
    AppleDisplayIsrLeave();
    return Claimed;
}

/*
 * Runs at DISPATCH_LEVEL, so it may not touch the dcpep runtime: that path
 * takes a fast mutex and issues bounded waits at PASSIVE_LEVEL.
 *
 * It therefore does NOT drain the ISR ring. It used to, and that is what broke
 * presents the moment interrupts engaged: the ISR takes messages off the
 * mailbox FIFO, the DPC popped them, counted them and threw them away, so the
 * D589 swap-complete that is a present's only retirement signal was consumed
 * and discarded. Measured on 0.1.729: completion_source=DCPEP_D589,
 * presents=2, completions=0, DISPLAY_FLIP status=STATUS_IO_TIMEOUT.
 *
 * The ring's consumer is the PASSIVE-level dcpep pump, which reads it through
 * the mailbox read ops and feeds it into exactly the decode path the polled
 * source already proved. There must be only ONE consumer: this is a
 * single-producer single-reader ring, and two poppers would steal messages
 * from each other. So the DPC's job here is to wake that consumer, nothing
 * more. This is the same split Asahi uses, where the IRQ hands off to a worker
 * rather than decoding in interrupt context.
 */
/* Ring consumer: the PASSIVE half of Asahi's IRQ-to-worker split.
 *
 * The ISR drains the mailbox into the ring at DIRQL. Something at PASSIVE has
 * to feed those messages into the dcpep runtime so DCP-initiated callbacks --
 * D589 swap-complete above all -- are dispatched. While a present is running
 * its own dcpep traffic does that. This covers every other moment, which is
 * what makes it safe to stop blocking a present on D589.
 *
 * QUEUED FROM THE DPC, ONLY WHEN THE ISR ACTUALLY PUSHED. That distinction is
 * the whole reason this is safe where earlier attempts were not: 0.1.747
 * queued from the vsync tick unconditionally at 60 Hz and starved the critical
 * work queue into hanging the machine, and 0.1.764 kept the 60 Hz cadence but
 * made the work heavy, which starved the AGX completion drain until its ring
 * overflowed (mailbox_overflow=1, FIRMWARE_DOWN at AgxwApplicationRingPush).
 * Work that only exists when a message really arrived cannot do either: no
 * traffic, no worker.
 *
 * At most one instance is queued. A dequeued worker can admit one successor,
 * and DcpRuntimeLock serializes their mailbox reads. File scope is required
 * because APPLE_DISPLAY_DEVICE is embedded in AGXW_ADAPTER ahead of every
 * crash-decoder anchor. */
static WORK_QUEUE_ITEM AppleDisplayRingWorkItem;
static volatile LONG AppleDisplayRingWorkQueued;
static EX_RUNDOWN_REF AppleDisplayRingWorkRundown;
static volatile LONG AppleDisplayRingWorkRundownCompleted;
static PEX_TIMER AppleDisplayDcpepWatchdogTimer;
static volatile LONG AppleDisplayDcpepWatchdogState;

/* Cursor pacing has an independent lifetime and never wakes the mailbox-ring
 * consumer.  One timer represents the next refresh deadline and one reusable
 * work item owns each PASSIVE attempt. */
static WORK_QUEUE_ITEM AppleDisplayCursorWorkItem;
static volatile LONG AppleDisplayCursorWorkQueued;
static EX_RUNDOWN_REF AppleDisplayCursorWorkRundown;
static volatile LONG AppleDisplayCursorWorkRundownCompleted;
static PEX_TIMER AppleDisplayCursorTimer;
/* 0 = absent, 1 = initializing, 2 = open, 3 = closing. */
static volatile LONG AppleDisplayCursorAsyncState;

static BOOLEAN AppleDisplayCursorWorkerEnter(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device == NULL ||
        InterlockedCompareExchange(
            &AppleDisplayCursorAsyncState, 0, 0) != 2 ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device ||
        !ExAcquireRundownProtection(&AppleDisplayCursorWorkRundown)) {
        return FALSE;
    }
    if (InterlockedCompareExchange(
            &AppleDisplayCursorAsyncState, 0, 0) != 2 ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device) {
        ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
        return FALSE;
    }
    return TRUE;
}

static VOID AppleDisplayCursorClearImmediateWake(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;

    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL)
        Cursor->ImmediateWorkQueued = FALSE;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
}

static BOOLEAN AppleDisplayQueueCursorWorker(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (!AppleDisplayCursorWorkerEnter(Device))
        return FALSE;
    if (!Device->Started || Device->ScanoutQuiescing ||
        InterlockedCompareExchange(
            &AppleDisplayCursorWorkQueued, 1, 0) != 0) {
        ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
        return Device->Started && !Device->ScanoutQuiescing;
    }
    ExQueueWorkItem(&AppleDisplayCursorWorkItem, DelayedWorkQueue);
    return TRUE;
}

static VOID AppleDisplayCursorTimerCallback(
    PEX_TIMER Timer, PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = (PAPPLE_DISPLAY_DEVICE)Context;
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;

    UNREFERENCED_PARAMETER(Timer);
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL)
        Cursor->TimerArmed = FALSE;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    AppleDisplayScheduleCursor(Device, KeQueryInterruptTime());
}

static NTSTATUS AppleDisplayCursorWorkerInitialize(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    LONG State;

    if (Device == NULL)
        return STATUS_INVALID_PARAMETER;
    State = InterlockedCompareExchange(&AppleDisplayCursorAsyncState, 1, 0);
    if (State == 2)
        return STATUS_SUCCESS;
    if (State != 0)
        return STATUS_DEVICE_BUSY;
    if (InterlockedCompareExchange(
            &AppleDisplayCursorWorkRundownCompleted, 0, 0) != 0) {
        ExReInitializeRundownProtection(&AppleDisplayCursorWorkRundown);
        (VOID)InterlockedExchange(
            &AppleDisplayCursorWorkRundownCompleted, 0);
    } else {
        ExInitializeRundownProtection(&AppleDisplayCursorWorkRundown);
    }
    ExInitializeWorkItem(&AppleDisplayCursorWorkItem,
                         AppleDisplayCursorWorker, Device);
    (VOID)InterlockedExchange(&AppleDisplayCursorWorkQueued, 0);
    AppleDisplayCursorTimer = ExAllocateTimer(
        AppleDisplayCursorTimerCallback, Device, EX_TIMER_HIGH_RESOLUTION);
    if (AppleDisplayCursorTimer == NULL) {
        ExWaitForRundownProtectionRelease(&AppleDisplayCursorWorkRundown);
        (VOID)InterlockedExchange(
            &AppleDisplayCursorWorkRundownCompleted, 1);
        (VOID)InterlockedExchange(&AppleDisplayCursorAsyncState, 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    (VOID)InterlockedExchange(&AppleDisplayCursorAsyncState, 2);
    return STATUS_SUCCESS;
}

static VOID AppleDisplayCursorWorkerTeardown(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PEX_TIMER Timer;
    LONG State;

    if (Device == NULL ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device) {
        return;
    }
    State = InterlockedCompareExchange(&AppleDisplayCursorAsyncState, 3, 2);
    if (InterlockedCompareExchange(
            &AppleDisplayCursorWorkRundownCompleted, 1, 0) == 0) {
        ExWaitForRundownProtectionRelease(&AppleDisplayCursorWorkRundown);
    }
    if (State == 2 || State == 3) {
        Timer = (PEX_TIMER)InterlockedExchangePointer(
            (PVOID volatile *)&AppleDisplayCursorTimer, NULL);
        if (Timer != NULL)
            (VOID)ExDeleteTimer(Timer, TRUE, TRUE, NULL);
    }
    (VOID)InterlockedExchange(&AppleDisplayCursorWorkQueued, 0);
    (VOID)InterlockedExchange(&AppleDisplayCursorAsyncState, 0);
}

/* Track the last active primary flip timestamp so standalone cursor swaps
 * defer during active window drags/animations and ride atomically on
 * PresentScanoutV3 instead of competing for DCP swap bandwidth. File-scoped
 * to avoid shifting any embedded APPLE_DISPLAY_DEVICE crash-dump offsets. */
static volatile LONG64 AppleDisplayLastPrimaryPresent100ns;

/* Give the next primary one refresh to carry the cursor. A newer sample
 * can race the caller's clock read, so saturate rather than underflow. */
static uint64_t AppleDisplayCursorRemaining100ns(
    uint64_t Now, uint64_t Last, uint64_t Period)
{
    if (Last == 0u)
        return 0u;
    if (Now <= Last)
        return Period;
    return Now - Last < Period ? Period - (Now - Last) : 0u;
}

VOID AppleDisplayNotePrimaryPresent(_In_ uint64_t Now100ns)
{
    (VOID)InterlockedExchange64(
        &AppleDisplayLastPrimaryPresent100ns, (LONG64)Now100ns);
}

VOID AppleDisplayScheduleCursor(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ uint64_t Now100ns)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    PEX_TIMER Timer;
    LARGE_INTEGER Due;
    KIRQL OldIrql;
    uint64_t Period100ns;
    uint64_t Remaining100ns;
    BOOLEAN QueueNow;
    BOOLEAN ArmTimer;

    if (Device == NULL || !AppleDisplayCursorWorkerEnter(Device))
        return;
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.DcpepReady ||
        !Device->DcpPlatform.Rtkit.IomfbClientOpen) {
        ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
        return;
    }
    Period100ns = Device->ActiveVsyncPeriod100ns != 0u
                      ? Device->ActiveVsyncPeriod100ns
                      : 166667u;
    QueueNow = FALSE;
    ArmTimer = FALSE;
    Remaining100ns = 0u;
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL && Cursor->Allocated && Cursor->AdmissionOpen &&
        Cursor->CapabilityReady && !Cursor->Uncertain &&
        Cursor->DesiredGeneration != Cursor->PublishedGeneration &&
        Cursor->DesiredGeneration != Cursor->RejectedGeneration &&
        !Cursor->ImmediateWorkQueued && !Cursor->TimerArmed) {
        {
            uint64_t LastPrimary = (uint64_t)InterlockedCompareExchange64(
                &AppleDisplayLastPrimaryPresent100ns, 0, 0);
            uint64_t PrimaryDeferRemaining = AppleDisplayCursorRemaining100ns(
                Now100ns, LastPrimary, Period100ns);
            uint64_t AttemptRemaining = AppleDisplayCursorRemaining100ns(
                Now100ns, Cursor->LastAttemptTime100ns, Period100ns);

            Remaining100ns = PrimaryDeferRemaining > AttemptRemaining
                                 ? PrimaryDeferRemaining : AttemptRemaining;
            if (Remaining100ns != 0u) {
                Cursor->TimerArmed = TRUE;
                ArmTimer = TRUE;
            } else {
                Cursor->ImmediateWorkQueued = TRUE;
                QueueNow = TRUE;
            }
        }
    }
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);

    if (QueueNow && !AppleDisplayQueueCursorWorker(Device))
        AppleDisplayCursorClearImmediateWake(Device);
    if (!ArmTimer) {
        ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
        return;
    }
    Timer = AppleDisplayCursorTimer;
    if (Timer == NULL || InterlockedCompareExchange(
                             &AppleDisplayCursorAsyncState, 0, 0) != 2) {
        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        Cursor = AppleDisplayCursorForDevice(Device);
        if (Cursor != NULL)
            Cursor->TimerArmed = FALSE;
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
        return;
    }
    Due.QuadPart = -(LONGLONG)(Remaining100ns != 0u ? Remaining100ns : 1u);
    (VOID)ExSetTimer(Timer, Due.QuadPart, 0, NULL);
    ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
}

static VOID AppleDisplayDcpepWatchdogCallback(
    PEX_TIMER Timer, PVOID Context)
{
    UNREFERENCED_PARAMETER(Timer);
    AppleDisplayQueueRingWorker(
        (PAPPLE_DISPLAY_DEVICE)Context, APPLE_DISPLAY_RING_WAKE_WATCHDOG);
}

NTSTATUS AppleDisplayRingWorkerInitialize(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PVOID Owner;
    LONG State;
    NTSTATUS Status;

    if (Device == NULL)
        return STATUS_INVALID_PARAMETER;
    Owner = InterlockedCompareExchangePointer(
        (PVOID volatile *)&AppleDisplayAsyncOwner, Device, NULL);
    if (Owner != NULL && Owner != Device)
        return STATUS_DEVICE_BUSY;
    State = InterlockedCompareExchange(
        &AppleDisplayDcpepWatchdogState, 1, 0);
    if (State == 2)
        return STATUS_SUCCESS;
    if (State != 0) {
        return STATUS_DEVICE_BUSY;
    }
    if (InterlockedCompareExchange(
            &AppleDisplayRingWorkRundownCompleted, 0, 0) != 0) {
        ExReInitializeRundownProtection(&AppleDisplayRingWorkRundown);
        (VOID)InterlockedExchange(
            &AppleDisplayRingWorkRundownCompleted, 0);
    } else {
        ExInitializeRundownProtection(&AppleDisplayRingWorkRundown);
    }
    /* A WORK_QUEUE_ITEM is reusable once its callback has been dequeued.
     * Initialize it once per fully drained async epoch so concurrent DPC and
     * watchdog producers only queue it and never rewrite its storage. */
    ExInitializeWorkItem(&AppleDisplayRingWorkItem, AppleDisplayRingWorker,
                         Device);
    (VOID)InterlockedExchange64(
        &AppleDisplayIsrAdmissionGate, APPLE_DISPLAY_ISR_ADMISSION_CLOSED);
    (VOID)InterlockedExchange(&AppleDisplayRingWorkQueued, 0);
    (VOID)InterlockedExchange(&AppleDisplayDpcQueued, 0);
    (VOID)InterlockedExchange(&AppleDisplayRuntimeFailCount, 0);
    (VOID)InterlockedExchange(&AppleDisplayRuntimeRecoveryAttempts, 0);
    asi_disp_isr_ring_init(&Device->IsrRing);
    asi_disp_isr_large_ring_init(&AppleDisplayLargeIsrRing);
    AppleDisplayDcpepWatchdogTimer = ExAllocateTimer(
        AppleDisplayDcpepWatchdogCallback, Device,
        EX_TIMER_HIGH_RESOLUTION);
    if (AppleDisplayDcpepWatchdogTimer == NULL) {
        ExWaitForRundownProtectionRelease(&AppleDisplayRingWorkRundown);
        (VOID)InterlockedExchange(
            &AppleDisplayRingWorkRundownCompleted, 1);
        (VOID)InterlockedExchange(&AppleDisplayDcpepWatchdogState, 0);
        (VOID)InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, Device);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Status = AppleDisplayCursorWorkerInitialize(Device);
    if (!NT_SUCCESS(Status)) {
        PEX_TIMER Timer = (PEX_TIMER)InterlockedExchangePointer(
            (PVOID volatile *)&AppleDisplayDcpepWatchdogTimer, NULL);

        if (Timer != NULL)
            (VOID)ExDeleteTimer(Timer, TRUE, TRUE, NULL);
        if (InterlockedCompareExchange(
                &AppleDisplayRingWorkRundownCompleted, 1, 0) == 0) {
            ExWaitForRundownProtectionRelease(&AppleDisplayRingWorkRundown);
        }
        (VOID)InterlockedExchange(&AppleDisplayDcpepWatchdogState, 0);
        (VOID)InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, Device);
        return Status;
    }
    /* Publish admission only after the last fallible initialization. */
    (VOID)InterlockedExchange(&AppleDisplayDcpepWatchdogState, 2);
    return STATUS_SUCCESS;
}

static VOID AppleDisplayArmDcpepWatchdogLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN BudgetExhausted)
{
    LARGE_INTEGER Due;
    ULONG64 Qpc = 0;
    uint64_t DeadlineUs;
    uint64_t NowUs;
    uint64_t RemainingUs;

    if (Device == NULL ||
        InterlockedCompareExchange(
            &AppleDisplayDcpepWatchdogState, 0, 0) != 2 ||
        AppleDisplayDcpepWatchdogTimer == NULL) {
        return;
    }
    {
        BOOLEAN Polling = Device->DcpPlatform.PollingOnly ||
                          !Device->DcpPlatform.InterruptsReady;
        /* Lifetime totals include foreign and previous-epoch callbacks.
         * Only IOMFB clients await asynchronous D589 completions on dcpep;
         * iBoot swaps retire synchronously on the next SET_SURFACE call. */
        BOOLEAN SwapPending = Polling &&
            Device->DcpPlatform.Rtkit.IomfbClientOpen &&
            asi_disp_swap_has_pending(&Device->DcpPlatform.Rtkit.Swap);

        DeadlineUs = asi_dcp_dcpep_runtime_async_deadline_us(
            &Device->DcpPlatform.Rtkit.Dcpep);
        if (DeadlineUs == 0u) {
            /* In polling mode the software ISR ring stays empty. A full
             * batch can still leave a DCP callback in the hardware FIFO
             * even after the last swap completes. Yield between batches
             * and stop polling on the first empty read. */
            if (Polling && (BudgetExhausted || SwapPending)) {
                Due.QuadPart = -(LONGLONG)((BudgetExhausted ? 500u : 1000u) * 10u);
                (VOID)ExSetTimer(AppleDisplayDcpepWatchdogTimer, Due.QuadPart,
                                 0, NULL);
                return;
            }
            (VOID)ExCancelTimer(AppleDisplayDcpepWatchdogTimer, NULL);
            return;
        }
        NowUs = (uint64_t)KeQueryInterruptTimePrecise(&Qpc) / 10u;
        RemainingUs = DeadlineUs > NowUs ? DeadlineUs - NowUs : 1u;
        if (Polling && RemainingUs > 500u)
            RemainingUs = 500u;
        else if (!Polling && RemainingUs > APPLE_DISPLAY_WATCHDOG_BACKSTOP_US)
            RemainingUs = APPLE_DISPLAY_WATCHDOG_BACKSTOP_US;
        Due.QuadPart = -(LONGLONG)(RemainingUs * 10u);
        (VOID)ExSetTimer(AppleDisplayDcpepWatchdogTimer, Due.QuadPart, 0, NULL);
    }
}

static VOID AppleDisplayCancelDcpepWatchdog(VOID)
{
    if (InterlockedCompareExchange(
            &AppleDisplayDcpepWatchdogState, 0, 0) == 2 &&
        AppleDisplayDcpepWatchdogTimer != NULL) {
        (VOID)ExCancelTimer(AppleDisplayDcpepWatchdogTimer, NULL);
    }
}

static BOOLEAN AppleDisplayRingConsumerEnter(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device == NULL ||
        InterlockedCompareExchange(
            &AppleDisplayDcpepWatchdogState, 0, 0) != 2 ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device ||
        !ExAcquireRundownProtection(&AppleDisplayRingWorkRundown)) {
        return FALSE;
    }
    if (InterlockedCompareExchange(
            &AppleDisplayDcpepWatchdogState, 0, 0) != 2 ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device) {
        ExReleaseRundownProtection(&AppleDisplayRingWorkRundown);
        return FALSE;
    }
    return TRUE;
}

static VOID AppleDisplayRingConsumerLeave(VOID)
{
    ExReleaseRundownProtection(&AppleDisplayRingWorkRundown);
}

static VOID AppleDisplayRingWorkerTeardown(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PEX_TIMER Timer;
    LONG State;

    if (Device == NULL ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device) {
        return;
    }
    State = InterlockedCompareExchange(
        &AppleDisplayDcpepWatchdogState, 3, 2);
    if (InterlockedCompareExchange(
            &AppleDisplayRingWorkRundownCompleted, 1, 0) == 0) {
        ExWaitForRundownProtectionRelease(&AppleDisplayRingWorkRundown);
    }
    /* Ring workers have drained. Present callers can also arm the timer
     * under DcpRuntimeLock without holding a ring reference. Serialize the
     * detach with them, then wait for the callback outside the mutex. */
    if (State == 2 || State == 3) {
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Timer = (PEX_TIMER)InterlockedExchangePointer(
            (PVOID volatile *)&AppleDisplayDcpepWatchdogTimer, NULL);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        if (Timer != NULL)
            (VOID)ExDeleteTimer(Timer, TRUE, TRUE, NULL);
    }
    (VOID)InterlockedExchange(&AppleDisplayDcpepWatchdogState, 0);
}

VOID AppleDisplayArmIsrRingInternal(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN Arm)
{
    LONG64 Gate;
    LONG64 ClosedGate;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device) {
        return;
    }
    if (Arm) {
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        if (InterlockedCompareExchange(
                &AppleDisplayDcpepWatchdogState, 0, 0) != 2 ||
            !Device->DcpPlatform.InterruptsReady ||
            Device->DcpPlatform.PollingOnly) {
            AppleDisplayDcpepRingAttach(NULL);
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return;
        }
        Gate = InterlockedCompareExchange64(
            &AppleDisplayIsrAdmissionGate, 0, 0);
        if ((Gate & APPLE_DISPLAY_ISR_ADMISSION_CLOSED) == 0) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return;
        }
        if (Gate != APPLE_DISPLAY_ISR_ADMISSION_CLOSED) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return;
        }
        AppleDisplayDcpepRingAttach(&AppleDisplayLargeIsrRing);
        if (InterlockedCompareExchange64(
                &AppleDisplayIsrAdmissionGate, 0,
                APPLE_DISPLAY_ISR_ADMISSION_CLOSED) !=
            APPLE_DISPLAY_ISR_ADMISSION_CLOSED) {
            AppleDisplayDcpepRingAttach(NULL);
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return;
    }

    for (;;) {
        Gate = InterlockedCompareExchange64(
            &AppleDisplayIsrAdmissionGate, 0, 0);
        ClosedGate = Gate | APPLE_DISPLAY_ISR_ADMISSION_CLOSED;
        if (InterlockedCompareExchange64(
                &AppleDisplayIsrAdmissionGate, ClosedGate, Gate) == Gate) {
            break;
        }
    }
    while ((InterlockedCompareExchange64(
                &AppleDisplayIsrAdmissionGate, 0, 0) &
            ~APPLE_DISPLAY_ISR_ADMISSION_CLOSED) != 0) {
        LARGE_INTEGER Delay;

        Delay.QuadPart = -1000;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }
}

NTSTATUS AppleDisplayStopAsyncConsumers(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    ULONG Attempt;
    PVOID Owner;

    if (Device == NULL)
        return STATUS_INVALID_PARAMETER;
    Owner = InterlockedCompareExchangePointer(
        (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL);
    if (Owner == NULL)
        return STATUS_SUCCESS;
    if (Owner != Device)
        return STATUS_DEVICE_BUSY;
    /* Reject new timer, DPC, and work-item references before closing the ISR.
     * The ring remains attached until every PASSIVE reader has left, so a
     * read32/read64 pair can never switch to the physical FIFO halfway. */
    (VOID)InterlockedCompareExchange(
        &AppleDisplayDcpepWatchdogState, 3, 2);
    AppleDisplayArmIsrRingInternal(Device, FALSE);
    /* DxgkCbQueueDpc coalesces requests, so the ISR publishes at most one
     * queued callback at a time. Wait for that callback to enter and either
     * acquire rundown or reject the closed epoch before the device can be
     * reused at the same address. */
    for (Attempt = 0; Attempt < 10000u; Attempt++) {
        LARGE_INTEGER Delay;

        if (InterlockedCompareExchange(
                &AppleDisplayDpcQueued, 0, 0) == 0) {
            break;
        }
        Delay.QuadPart = -1000;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }
    if (Attempt == 10000u)
        return STATUS_DEVICE_BUSY;
    AppleDisplayCursorWorkerTeardown(Device);
    AppleDisplayRingWorkerTeardown(Device);
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayDcpepRingAttach(NULL);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    /* ISR, timer, DPC, and PASSIVE worker ownership is closed. No producer can
     * repopulate the software ring before a later Start reinitializes it. */
    asi_disp_isr_ring_init(&Device->IsrRing);
    asi_disp_isr_large_ring_init(&AppleDisplayLargeIsrRing);
    return STATUS_SUCCESS;
}

BOOLEAN AppleDisplayReleaseAsyncOwner(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PVOID Owner;

    if (Device == NULL)
        return FALSE;
    Owner = InterlockedCompareExchangePointer(
        (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL);
    if (Owner == NULL)
        return TRUE;
    if (Owner != Device ||
        InterlockedCompareExchange(
            &AppleDisplayDcpepWatchdogState, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &AppleDisplayCursorAsyncState, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &AppleDisplayRingWorkRundownCompleted, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &AppleDisplayCursorWorkRundownCompleted, 0, 0) == 0) {
        return FALSE;
    }
    return InterlockedCompareExchangePointer(
               (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, Device) ==
           Device;
}

/* Fold the newest WDDM cursor intent into at most one DCP transaction per
 * active refresh interval. DcpRuntimeLock is held by the caller; the short
 * cursor spin lock protects only retained CPU state against pointer DDIs. */
static VOID AppleDisplayPumpCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    APPLE_DISPLAY_ACCEPTED_CURSOR Accepted;
    struct asi_disp_cursor_shape Shape;
    struct asi_disp_cursor_rects Rects;
    ULONG CurrentBuffer;
    ULONG BufferIndex;
    ULONG ShadowIndex;
    uint64_t DesiredGeneration;
    uint64_t SubmittedGeneration;
    uint64_t RejectedGeneration;
    uint64_t ShapeGeneration;
    uint64_t PublishedShapeGeneration;
    uint64_t Now100ns;
    uint64_t Period100ns;
    KIRQL OldIrql;
    INT X;
    INT Y;
    BOOLEAN RequestedVisible;
    BOOLEAN HardwareVisible;
    BOOLEAN HardwareWasVisible;
    BOOLEAN ActiveBufferValid;
    BOOLEAN ShapeValid;
    BOOLEAN NeedShapeCopy;
    BOOLEAN Admitted;
    BOOLEAN Pending;
    NTSTATUS Status;

    if (Device == NULL)
        return;
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.DcpepReady ||
        !Device->DcpPlatform.Rtkit.IomfbClientOpen) {
        return;
    }
    if (asi_disp_swap_presents_closed(&Device->DcpPlatform.Rtkit.Swap)) {
        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        Cursor = AppleDisplayCursorForDevice(Device);
        if (Cursor != NULL)
            Cursor->Uncertain = TRUE;
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        return;
    }

    Now100ns = KeQueryInterruptTime();
    Period100ns = Device->ActiveVsyncPeriod100ns != 0u
                      ? Device->ActiveVsyncPeriod100ns
                      : 166667u;
    if (AppleDisplayCursorRemaining100ns(
            Now100ns, (uint64_t)InterlockedCompareExchange64(
                &AppleDisplayLastPrimaryPresent100ns, 0, 0), Period100ns) != 0u)
        return;
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    SubmittedGeneration = Cursor != NULL ? Cursor->SubmittedGeneration : 0u;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    AppleDisplayRtkitPlatformQueryCursorPublication(
        &Device->DcpPlatform.Rtkit, SubmittedGeneration, &Accepted, &Pending,
        &RejectedGeneration);

    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL)
        Cursor->RejectedGeneration = RejectedGeneration;
    if (Cursor != NULL && Accepted.Valid && Accepted.Generation != 0u &&
        Accepted.Generation != Cursor->ObservedAcceptedGeneration) {
        Cursor->ObservedAcceptedGeneration = Accepted.Generation;
        Cursor->PublishedGeneration = Accepted.Generation;
        Cursor->LastPublishTime100ns = Now100ns;
        Cursor->Rects.src_x = Accepted.SrcX;
        Cursor->Rects.src_y = Accepted.SrcY;
        Cursor->Rects.dst_x = Accepted.DstX;
        Cursor->Rects.dst_y = Accepted.DstY;
        Cursor->Rects.width = Accepted.RectWidth;
        Cursor->Rects.height = Accepted.RectHeight;
        asi_disp_cursor_visibility_commit(
            &Cursor->Visibility, Accepted.Visible != FALSE);
        if (Accepted.Visible) {
            BOOLEAN BufferFound = FALSE;

            for (BufferIndex = 0;
                 BufferIndex < APPLE_DISPLAY_CURSOR_BUFFER_COUNT;
                 BufferIndex++) {
                if (Cursor->Buffers[BufferIndex].Mapping.iova !=
                    Accepted.DeviceAddress) {
                    continue;
                }
                Cursor->ActiveBuffer = BufferIndex;
                Cursor->ActiveBufferValid = TRUE;
                Cursor->PublishedShapeGeneration =
                    Cursor->Buffers[BufferIndex].ShapeGeneration;
                BufferFound = TRUE;
                break;
            }
            if (!BufferFound)
                Cursor->Uncertain = TRUE;
        }
    }
    if (Cursor != NULL && Cursor->SubmittedGeneration != 0u &&
        (Cursor->SubmittedGeneration == Accepted.Generation || !Pending)) {
        Cursor->SubmittedGeneration = 0u;
    }
    if (Cursor == NULL || !Cursor->Allocated || !Cursor->AdmissionOpen ||
        !Cursor->CapabilityReady || Cursor->Uncertain ||
        Cursor->DesiredGeneration == Cursor->RejectedGeneration ||
        Cursor->DesiredGeneration == Cursor->PublishedGeneration ||
        AppleDisplayCursorRemaining100ns(
            Now100ns, Cursor->LastAttemptTime100ns, Period100ns) != 0u) {
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        return;
    }
    /* Account the attempt before clipping, buffer selection, or transport
     * admission. Busy/failure paths therefore cannot turn high-rate input into
     * high-rate global-lock workers. */
    Cursor->LastAttemptTime100ns = Now100ns;
    DesiredGeneration = Cursor->DesiredGeneration;
    SubmittedGeneration = Cursor->SubmittedGeneration;
    if (SubmittedGeneration == DesiredGeneration && Pending) {
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        return;
    }
    ShapeGeneration = Cursor->ShapeGeneration;
    PublishedShapeGeneration = Cursor->PublishedShapeGeneration;
    Shape = Cursor->Shape;
    ShapeValid = Cursor->ShapeValid;
    X = Cursor->X;
    Y = Cursor->Y;
    RequestedVisible = Cursor->Visibility.requested_visible != 0u;
    HardwareWasVisible = Cursor->Visibility.hardware_visible != 0u;
    ActiveBufferValid = Cursor->ActiveBufferValid;
    CurrentBuffer = ActiveBufferValid
                        ? Cursor->ActiveBuffer
                        : APPLE_DISPLAY_CURSOR_BUFFER_COUNT;
    ShadowIndex = Cursor->DesiredShadow;
    NeedShapeCopy = ShapeValid &&
                    (!ActiveBufferValid ||
                     ShapeGeneration != PublishedShapeGeneration);
    Cursor->WorkerShadow = NeedShapeCopy
                               ? ShadowIndex
                               : APPLE_DISPLAY_CURSOR_NO_INDEX;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);

    RtlZeroMemory(&Rects, sizeof(Rects));
    HardwareVisible = FALSE;
    if (RequestedVisible && ShapeValid && Device->SourceVisible &&
        Device->DcpPlatform.Rtkit.PanelPowered) {
        if (asi_disp_cursor_clip(
                &Shape, X, Y, Device->FrameBuffer.width,
                Device->FrameBuffer.height, &Rects) !=
            ASI_DISP_CURSOR_OK) {
            goto CursorPumpReleaseShadow;
        }
        HardwareVisible = Rects.visible ? TRUE : FALSE;
    }

    /* If firmware is already hidden, invisible intent is purely local. A
     * later show/source replay bumps the generation and copies the newest
     * shape before making the plane visible. */
    if (!HardwareVisible && !HardwareWasVisible &&
        SubmittedGeneration == 0u) {
        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        Cursor = AppleDisplayCursorForDevice(Device);
        if (Cursor != NULL) {
            Cursor->PublishedGeneration = DesiredGeneration;
            Cursor->WorkerShadow = APPLE_DISPLAY_CURSOR_NO_INDEX;
        }
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        return;
    }

    BufferIndex = CurrentBuffer;
    if (HardwareVisible && NeedShapeCopy) {
        if (ShadowIndex >= APPLE_DISPLAY_CURSOR_SHADOW_COUNT ||
            AppleDisplaySelectCursorBufferLocked(
                Device, &AppleDisplayCursor, CurrentBuffer,
                &BufferIndex) != STATUS_SUCCESS) {
            goto CursorPumpReleaseShadow;
        }
        RtlCopyMemory(
            AppleDisplayCursor.Buffers[BufferIndex].CpuAddress,
            AppleDisplayCursor.Shadows[ShadowIndex].CpuAddress,
            ASI_DISP_CURSOR_BUFFER_SIZE);
        AppleDisplayCursor.Buffers[BufferIndex].ShapeGeneration =
            ShapeGeneration;
        KeMemoryBarrier();
    }
    if (HardwareVisible &&
        BufferIndex >= APPLE_DISPLAY_CURSOR_BUFFER_COUNT) {
        goto CursorPumpReleaseShadow;
    }

    Admitted = FALSE;
    Status = AppleDisplayRtkitPlatformPublishCursor(
        &Device->DcpPlatform.Rtkit, DesiredGeneration, HardwareVisible,
        HardwareVisible
            ? AppleDisplayCursor.Buffers[BufferIndex].Mapping.iova
            : 0u,
        HardwareVisible ? Shape.surface_width : 0u,
        HardwareVisible ? Shape.surface_height : 0u,
        HardwareVisible ? Shape.stride : 0u,
        Rects.src_x, Rects.src_y, Rects.dst_x, Rects.dst_y,
        Rects.width, Rects.height, &Admitted);
    if (NT_SUCCESS(Status) && Admitted)
        AppleDisplayArmDcpepWatchdogLocked(Device, FALSE);

    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL) {
        Cursor->WorkerShadow = APPLE_DISPLAY_CURSOR_NO_INDEX;
        if (NT_SUCCESS(Status) && Admitted) {
            Cursor->SubmittedGeneration = DesiredGeneration;
        } else if (Status == STATUS_IO_TIMEOUT ||
                   Status == STATUS_DEVICE_PROTOCOL_ERROR) {
            Cursor->Uncertain = TRUE;
        }
    }
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    return;

CursorPumpReleaseShadow:
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL)
        Cursor->WorkerShadow = APPLE_DISPLAY_CURSOR_NO_INDEX;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
#else
    UNREFERENCED_PARAMETER(Device);
#endif
}

/* Piggyback the newest WDDM cursor state directly onto an active primary flip
 * so dragged windows and the hardware cursor move in atomic lockstep with zero
 * competing standalone cursor DCP swaps. Caller holds DcpRuntimeLock. */
VOID AppleDisplayFoldCursorForPrimarySwapLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _Out_opt_ uint64_t *StagedGenerationOut)
{
    if (StagedGenerationOut != NULL)
        *StagedGenerationOut = 0u;
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    {
        PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
        APPLE_DISPLAY_ACCEPTED_CURSOR Accepted;
        struct asi_disp_cursor_shape Shape;
        struct asi_disp_cursor_rects Rects;
        ULONG CurrentBuffer;
        ULONG BufferIndex;
        ULONG ShadowIndex;
        uint64_t DesiredGeneration;
        uint64_t SubmittedGeneration;
        uint64_t RejectedGeneration;
        uint64_t ShapeGeneration;
        uint64_t PublishedShapeGeneration;
        uint64_t Now100ns;
        KIRQL OldIrql;
        INT X;
        INT Y;
        BOOLEAN RequestedVisible;
        BOOLEAN HardwareVisible;
        BOOLEAN ActiveBufferValid;
        BOOLEAN ShapeValid;
        BOOLEAN NeedShapeCopy;
        BOOLEAN Pending;
        NTSTATUS Status;

        if (Device == NULL || !Device->Started || Device->ScanoutQuiescing ||
            !Device->DcpTakeoverActive ||
            !Device->DcpPlatform.Rtkit.DcpepReady ||
            !Device->DcpPlatform.Rtkit.IomfbClientOpen ||
            asi_disp_swap_presents_closed(&Device->DcpPlatform.Rtkit.Swap)) {
            return;
        }
        Now100ns = KeQueryInterruptTime();
        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        Cursor = AppleDisplayCursorForDevice(Device);
        SubmittedGeneration = Cursor != NULL ? Cursor->SubmittedGeneration : 0u;
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        AppleDisplayRtkitPlatformQueryCursorPublication(
            &Device->DcpPlatform.Rtkit, SubmittedGeneration, &Accepted,
            &Pending, &RejectedGeneration);

        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        Cursor = AppleDisplayCursorForDevice(Device);
        if (Cursor != NULL)
            Cursor->RejectedGeneration = RejectedGeneration;
        if (Cursor != NULL && Accepted.Valid && Accepted.Generation != 0u &&
            Accepted.Generation != Cursor->ObservedAcceptedGeneration) {
            Cursor->ObservedAcceptedGeneration = Accepted.Generation;
            Cursor->PublishedGeneration = Accepted.Generation;
            Cursor->LastPublishTime100ns = Now100ns;
            Cursor->Rects.src_x = Accepted.SrcX;
            Cursor->Rects.src_y = Accepted.SrcY;
            Cursor->Rects.dst_x = Accepted.DstX;
            Cursor->Rects.dst_y = Accepted.DstY;
            Cursor->Rects.width = Accepted.RectWidth;
            Cursor->Rects.height = Accepted.RectHeight;
            asi_disp_cursor_visibility_commit(
                &Cursor->Visibility, Accepted.Visible != FALSE);
            if (Accepted.Visible) {
                for (BufferIndex = 0;
                     BufferIndex < APPLE_DISPLAY_CURSOR_BUFFER_COUNT;
                     BufferIndex++) {
                    if (Cursor->Buffers[BufferIndex].Mapping.iova ==
                        Accepted.DeviceAddress) {
                        Cursor->ActiveBuffer = BufferIndex;
                        Cursor->ActiveBufferValid = TRUE;
                        Cursor->PublishedShapeGeneration =
                            Cursor->Buffers[BufferIndex].ShapeGeneration;
                        break;
                    }
                }
            }
        }
        if (Cursor != NULL && Cursor->SubmittedGeneration != 0u &&
            (Cursor->SubmittedGeneration == Accepted.Generation || !Pending)) {
            Cursor->SubmittedGeneration = 0u;
        }
        if (Cursor == NULL || !Cursor->Allocated || !Cursor->AdmissionOpen ||
            !Cursor->CapabilityReady || Cursor->Uncertain ||
            Cursor->DesiredGeneration == Cursor->RejectedGeneration ||
            Cursor->DesiredGeneration == Cursor->PublishedGeneration ||
            (Cursor->SubmittedGeneration == Cursor->DesiredGeneration && Pending)) {
            KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
            return;
        }
        DesiredGeneration = Cursor->DesiredGeneration;
        ShapeGeneration = Cursor->ShapeGeneration;
        PublishedShapeGeneration = Cursor->PublishedShapeGeneration;
        Shape = Cursor->Shape;
        ShapeValid = Cursor->ShapeValid;
        X = Cursor->X;
        Y = Cursor->Y;
        RequestedVisible = Cursor->Visibility.requested_visible != 0u;
        ActiveBufferValid = Cursor->ActiveBufferValid;
        CurrentBuffer = ActiveBufferValid
                            ? Cursor->ActiveBuffer
                            : APPLE_DISPLAY_CURSOR_BUFFER_COUNT;
        ShadowIndex = Cursor->DesiredShadow;
        NeedShapeCopy = ShapeValid &&
                        (!ActiveBufferValid ||
                         ShapeGeneration != PublishedShapeGeneration);
        Cursor->WorkerShadow = NeedShapeCopy
                                   ? ShadowIndex
                                   : APPLE_DISPLAY_CURSOR_NO_INDEX;
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);

        RtlZeroMemory(&Rects, sizeof(Rects));
        HardwareVisible = FALSE;
        if (RequestedVisible && ShapeValid && Device->SourceVisible &&
            Device->DcpPlatform.Rtkit.PanelPowered) {
            if (asi_disp_cursor_clip(
                    &Shape, X, Y, Device->FrameBuffer.width,
                    Device->FrameBuffer.height, &Rects) !=
                ASI_DISP_CURSOR_OK) {
                goto FoldReleaseShadow;
            }
            HardwareVisible = Rects.visible ? TRUE : FALSE;
        }
        BufferIndex = CurrentBuffer;
        if (HardwareVisible && NeedShapeCopy) {
            if (ShadowIndex >= APPLE_DISPLAY_CURSOR_SHADOW_COUNT ||
                AppleDisplaySelectCursorBufferLocked(
                    Device, &AppleDisplayCursor, CurrentBuffer,
                    &BufferIndex) != STATUS_SUCCESS) {
                goto FoldReleaseShadow;
            }
            RtlCopyMemory(
                AppleDisplayCursor.Buffers[BufferIndex].CpuAddress,
                AppleDisplayCursor.Shadows[ShadowIndex].CpuAddress,
                ASI_DISP_CURSOR_BUFFER_SIZE);
            AppleDisplayCursor.Buffers[BufferIndex].ShapeGeneration =
                ShapeGeneration;
            KeMemoryBarrier();
        }
        if (HardwareVisible &&
            BufferIndex >= APPLE_DISPLAY_CURSOR_BUFFER_COUNT) {
            goto FoldReleaseShadow;
        }
        Status = AppleDisplayRtkitPlatformStageCursorLocked(
            &Device->DcpPlatform.Rtkit, DesiredGeneration, HardwareVisible,
            HardwareVisible
                ? AppleDisplayCursor.Buffers[BufferIndex].Mapping.iova
                : 0u,
            HardwareVisible ? Shape.surface_width : 0u,
            HardwareVisible ? Shape.surface_height : 0u,
            HardwareVisible ? Shape.stride : 0u,
            Rects.src_x, Rects.src_y, Rects.dst_x, Rects.dst_y,
            Rects.width, Rects.height);
        if (NT_SUCCESS(Status) && StagedGenerationOut != NULL)
            *StagedGenerationOut = DesiredGeneration;

    FoldReleaseShadow:
        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        Cursor = AppleDisplayCursorForDevice(Device);
        if (Cursor != NULL)
            Cursor->WorkerShadow = APPLE_DISPLAY_CURSOR_NO_INDEX;
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    }
#else
    UNREFERENCED_PARAMETER(Device);
#endif
}

VOID AppleDisplayCommitFoldedCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ uint64_t StagedGeneration,
    _In_ BOOLEAN SwapAccepted)
{
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;

    if (Device == NULL || StagedGeneration == 0u || !SwapAccepted)
        return;
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL) {
        Cursor->SubmittedGeneration = StagedGeneration;
        Cursor->LastAttemptTime100ns = KeQueryInterruptTime();
    }
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
#else
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(StagedGeneration);
    UNREFERENCED_PARAMETER(SwapAccepted);
#endif
}

static VOID AppleDisplayCursorWorker(_In_ PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = (PAPPLE_DISPLAY_DEVICE)Context;
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    uint64_t Now100ns;
    KIRQL OldIrql;

    (VOID)InterlockedExchange(&AppleDisplayCursorWorkQueued, 0);
    AppleDisplayCursorClearImmediateWake(Device);
    Now100ns = KeQueryInterruptTime();
    if (Device->Started && !Device->ScanoutQuiescing &&
        ExTryToAcquireFastMutex(&Device->DcpRuntimeLock)) {
        AppleDisplayPumpCursorLocked(Device);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
    } else {
        /* Lock contention is one paced attempt, never a reason to wait behind
         * a present or mailbox drain.  The one-shot timer owns the retry. */
        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        Cursor = AppleDisplayCursorForDevice(Device);
        if (Cursor != NULL && Cursor->AdmissionOpen)
            Cursor->LastAttemptTime100ns = Now100ns;
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    }
    AppleDisplayScheduleCursor(Device, KeQueryInterruptTime());
    ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
}

static VOID AppleDisplayWriteRuntimeFailureDiag(
    _In_ PAPPLE_DISPLAY_DEVICE Device, _In_ int CoreStatus,
    _In_ ULONG FailReason, _In_ LONG RecoveryAttempts,
    _In_ NTSTATUS RecoveryStatus)
{
    struct apple_display_direct_v3_diagnostics_v1 Dv3;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    RtlZeroMemory(&Dv3, sizeof(Dv3));
    AppleDisplayDirectV3Snapshot(&Dv3);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagRuntimeFailCount",
        (ULONG)InterlockedCompareExchange(&AppleDisplayRuntimeFailCount, 0, 0),
        FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagRuntimeFailCoreStatus", (ULONG)CoreStatus, FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagRuntimeFailReason", FailReason, FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagCloseAdmissionsSite",
        (ULONG)InterlockedCompareExchange(&AppleDisplayCloseAdmissionsSite, 0,
                                          0),
        FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagCloseAdmissionsCount",
        (ULONG)InterlockedCompareExchange(&AppleDisplayCloseAdmissionsCount, 0,
                                          0),
        FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagIsrRingBackpressure",
        (ULONG)InterlockedCompareExchange(&AppleDisplayIsrRingBackpressure, 0,
                                          0),
        FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagIsrGateDiscards",
        (ULONG)InterlockedCompareExchange(&AppleDisplayIsrGateDiscards, 0, 0),
        FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagD589TrackerMiss", (ULONG)Dv3.tracker_miss_count,
        FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagA408RejectCount",
        (ULONG)Dv3.a408_reply_rejected_count, FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagSwapStartFailures",
        (ULONG)InterlockedCompareExchange64(&AppleDisplaySwapStartFailures, 0,
                                            0),
        FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagRuntimeRecoveryAttempts", (ULONG)RecoveryAttempts,
        FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagRuntimeRecoveryStatus", (ULONG)RecoveryStatus, TRUE);
}

static VOID AppleDisplayRecoverRuntimeEpoch(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ int CoreStatus,
    _In_ ULONG FailReason)
{
    LONG Attempt;
    NTSTATUS QuiesceStatus;
    NTSTATUS BootStatus = STATUS_RETRY;
    struct asi_disp_isr_message Discard;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    (VOID)InterlockedIncrement(&AppleDisplayRuntimeFailCount);
    Attempt = InterlockedIncrement(&AppleDisplayRuntimeRecoveryAttempts);
    AppleDisplayDrainPresentCallbacks(Device);
    AppleDisplayWriteRuntimeFailureDiag(
        Device, CoreStatus, FailReason, Attempt, STATUS_PENDING);

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || !Device->DcpTakeoverActive ||
        !AppleDisplayInterfaceAdmissionOpen(Device)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return;
    }
    Device->ScanoutQuiescing = TRUE;
    QuiesceStatus = AppleDisplayEnsureRetirementBarrierLocked(Device, FALSE);
    if (NT_SUCCESS(QuiesceStatus)) {
        /* DCP ASC is now stopped; flush any stale pre-quiesce mailbox words
         * from the software ring before rebooting into a clean epoch. */
        while (asi_disp_isr_large_ring_pop(&AppleDisplayLargeIsrRing,
                                           &Discard)) {
        }
        AppleDisplayCursorFirmwareStateLostLocked(Device, TRUE);
        if (Device->BrightnessInterfaceEnabled)
            AppleDisplayBrightnessMarkPendingLocked(Device);
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayDrainPresentCallbacks(Device);

    if (!NT_SUCCESS(QuiesceStatus)) {
        AppleDisplayWriteRuntimeFailureDiag(
            Device, CoreStatus, FailReason, Attempt, QuiesceStatus);
        return;
    }

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || !Device->DcpTakeoverActive ||
        !AppleDisplayInterfaceAdmissionOpen(Device) ||
        Device->AdapterPowerState != PowerDeviceD0) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return;
    }

    if (Attempt <= APPLE_DISPLAY_MAX_RUNTIME_RECOVERIES) {
        Device->DcpPlatform.Rtkit.DcpClientMode = Device->D589CompletionProven
            ? APPLE_DISPLAY_DCP_CLIENT_IOMFB
            : APPLE_DISPLAY_DCP_CLIENT_IBOOT;
        BootStatus = AppleDisplayRtkitPlatformBoot(
            &Device->DcpPlatform.Rtkit, Device->ActiveFixed120Enabled);
        if (NT_SUCCESS(BootStatus)) {
            uint32_t ResolvedRefreshHz = 0;
            uint32_t SelectedFps =
                Device->DcpPlatform.Rtkit.SelectedTimingFps16_16;
            BOOLEAN IomfbOpen = Device->DcpPlatform.Rtkit.IomfbClientOpen;

            /* Boot can fall back to synchronous iBoot even at the same Hz.
             * WDDM still expects the completion source and timing from Start. */
            if (Device->D589CompletionProven && !IomfbOpen) {
                BootStatus = STATUS_DEVICE_NOT_READY;
            } else if (asi_disp_j414s_select_fixed_refresh(
                           TRUE, IomfbOpen != FALSE,
                           Device->ActiveFixed120Enabled != FALSE,
                           SelectedFps, &ResolvedRefreshHz) != ASI_DISP_OK ||
                       ResolvedRefreshHz != Device->ActiveRefreshHz ||
                       SelectedFps != Device->ActiveDcpTimingFps16_16) {
                BootStatus = STATUS_GRAPHICS_INVALID_FREQUENCY;
            }
        }
        if (NT_SUCCESS(BootStatus) &&
            Device->DcpPlatform.Rtkit.IomfbClientOpen) {
            /* Clear ScanoutQuiescing under DcpRuntimeLock only for the probe
             * itself so ProbeSwapCompletionLocked accepts the inherited surface;
             * restore TRUE immediately if the probe fails. */
            Device->ScanoutQuiescing = FALSE;
            BootStatus = AppleDisplayProbeSwapCompletionLocked(Device);
            if (!NT_SUCCESS(BootStatus))
                Device->ScanoutQuiescing = TRUE;
        }
        if (NT_SUCCESS(BootStatus)) {
            Device->ScanoutQuiesced = FALSE;
            Device->ScanoutQuiescing = FALSE;
            asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
            if (Device->BrightnessInterfaceEnabled &&
                Device->DcpPlatform.Rtkit.DcpepReady) {
                (VOID)AppleDisplayBrightnessApplyDesiredLocked(Device);
            }
            (VOID)AppleDisplayReplayCursorLocked(Device);
            AppleDisplayQueueRingWorkerLocked(Device);
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                       "AppleDisplay: runtime DCP recovery #%ld succeeded "
                       "(core=%d reason=%lu site=%ld)\n",
                       Attempt, CoreStatus, FailReason,
                       InterlockedCompareExchange(
                           &AppleDisplayCloseAdmissionsSite, 0, 0));
            AppleDisplayWriteRuntimeFailureDiag(
                Device, CoreStatus, FailReason, Attempt, STATUS_SUCCESS);
            return;
        }
    }

    /* Recovery failed or exhausted: never leave the physical panel turned off
     * in a silent black screen; relight the inherited surface via iBoot while
     * keeping WDDM scanout quiesced. */
    (VOID)AppleDisplayRestoreInheritedForHandoffLocked(Device);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
               "AppleDisplay: runtime DCP recovery #%ld failed status=%08x "
               "(core=%d reason=%lu site=%ld)\n",
               Attempt, (ULONG)BootStatus, CoreStatus, FailReason,
               InterlockedCompareExchange(&AppleDisplayCloseAdmissionsSite, 0,
                                          0));
    AppleDisplayWriteRuntimeFailureDiag(
        Device, CoreStatus, FailReason, Attempt, BootStatus);
}

static VOID AppleDisplayRingWorker(_In_ PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = (PAPPLE_DISPLAY_DEVICE)Context;
    BOOLEAN NeedRecovery = FALSE;
    int FailedCoreStatus = ASI_DCP_DCPEP_RUNTIME_OK;
    ULONG FailReason = 0u;
    uint32_t budget;

    /* Published -> actually running.  Taken before the mutex so a wake that
     * was prompt but then queued behind a present is not misattributed. */
    AppleDisplayAccountSwapWait(
        &AppleDisplayRingWorkerWakeTicks, &AppleDisplayRingWorkerWakeCount,
        &AppleDisplayRingWorkerWakeMax, &AppleDisplayRingWorkQueuedQpc);
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    /* This work item has been dequeued. Permit one successor to cover a DPC,
     * watchdog expiry, or command publication that arrives during this run. */
    (VOID)InterlockedExchange(&AppleDisplayRingWorkQueued, 0);
    {
        uint32_t pushed = asi_dcp_dcpep_runtime_outstanding(
            &Device->DcpPlatform.Rtkit.Dcpep);
        /* Refuse only under a BLOCKING call. A blocking call consumes its own
         * ACK inside its wait, so draining underneath it would steal that ACK.
         * A PUSHED call does the opposite: it consumes nothing, and service()
         * here is the only thing that will ever complete it.
         *
         * Testing call_pending == 0 conflated the two and deadlocked the
         * transport. A pushed A408 leaves call_pending at 1 forever, this
         * worker then refused to run, nothing drained the mailbox, and the
         * level-triggered line stayed asserted: measured 948,927 ISR entries
         * against 990 messages, with presents=54/0 and not one frame. */
        BOOLEAN blocking_call_active =
            Device->DcpPlatform.Rtkit.Dcpep.call_pending > pushed;

        if (Device->Started && !Device->ScanoutQuiescing &&
            Device->DcpPlatform.Rtkit.DcpepReady &&
            Device->DcpPlatform.Rtkit.IomfbClientOpen &&
            !blocking_call_active) {
            /* Bounded only against a peer that never stops talking; the normal
             * exit is the first empty poll. service() both dispatches
             * DCP-initiated callbacks and completes pushed calls, which
             * runtime_poll does not do -- poll only handles the callback
             * direction, so a pushed ACK would sit forever. */
            for (budget = 0u; budget < 64u; budget++) {
                int CoreStatus = asi_dcp_dcpep_runtime_service(
                    &Device->DcpPlatform.Rtkit.Dcpep);

                if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE)
                    break;
                if (CoreStatus != ASI_DCP_DCPEP_RUNTIME_OK) {
                    AppleDisplayRtkitPlatformFailDcpepCommand(
                        &Device->DcpPlatform.Rtkit, CoreStatus);
                    Device->ScanoutQuiescing = TRUE;
                    FailedCoreStatus = CoreStatus;
                    FailReason = APPLE_DISPLAY_RUNTIME_FAIL_DCPEP_ERROR;
                    NeedRecovery = TRUE;
                    break;
                }
            }
            if (!NeedRecovery &&
                asi_disp_swap_presents_closed(&Device->DcpPlatform.Rtkit.Swap)) {
                Device->ScanoutQuiescing = TRUE;
                FailReason = APPLE_DISPLAY_RUNTIME_FAIL_PRESENTS_CLOSED;
                NeedRecovery = TRUE;
            }
            if (!NeedRecovery) {
                AppleDisplayArmDcpepWatchdogLocked(Device, budget == 64u);
                if (budget == 64u &&
                    !asi_disp_isr_large_ring_empty(&AppleDisplayLargeIsrRing)) {
                    AppleDisplayQueueRingWorker(
                        Device, APPLE_DISPLAY_RING_WAKE_DPC);
                }
            } else {
                AppleDisplayCancelDcpepWatchdog();
            }
        } else {
            AppleDisplayCancelDcpepWatchdog();
        }
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    if (NeedRecovery)
        AppleDisplayRecoverRuntimeEpoch(Device, FailedCoreStatus, FailReason);
    AppleDisplayDrainPresentCallbacks(Device);
    AppleDisplayRingConsumerLeave();
}

static VOID AppleDisplayQueueRingWorker(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ ULONG WakeSource)
{
    if (!AppleDisplayRingConsumerEnter(Device))
        return;
    if (!Device->Started || Device->ScanoutQuiescing ||
        InterlockedCompareExchange(&AppleDisplayRingWorkQueued, 1, 0) != 0) {
        AppleDisplayRingConsumerLeave();
        return;
    }
    /* A407, A408 and D589 all wait for this bounded reply drain. Keep
     * it off the delayed queue shared with registry and cursor work. */
    if (WakeSource < APPLE_DISPLAY_RING_WAKE_SOURCE_COUNT) {
        (VOID)InterlockedIncrement64(
            &AppleDisplayRingWorkerWakeSource[WakeSource]);
    }
    AppleDisplayArmSwapWait(&AppleDisplayRingWorkQueuedQpc);
    /* The queued worker owns the rundown reference acquired above. */
    ExQueueWorkItem(&AppleDisplayRingWorkItem, CriticalWorkQueue);
}

VOID AppleDisplayQueueRingWorkerLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    AppleDisplayArmDcpepWatchdogLocked(Device, FALSE);
    AppleDisplayQueueRingWorker(Device, APPLE_DISPLAY_RING_WAKE_PRESENT);
}

VOID AppleDisplayDpcRoutine(_In_ const PVOID MiniportDeviceContext)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    BOOLEAN Entered;

    Entered = AppleDisplayRingConsumerEnter(Device);
    (VOID)InterlockedExchange(&AppleDisplayDpcQueued, 0);
    if (!Entered) {
        return;
    }
    AppleDisplayDcpepPumpWake();
    /* Hand what the ISR captured to a PASSIVE consumer in IOMFB mode.
     * In pure iBoot mode, AppleDisplayIbootSetSurface() is the sole IsrRing
     * consumer under DcpRuntimeLock, so waking the dcpep worker only races it. */
    if (Device->DcpPlatform.Rtkit.IomfbClientOpen &&
        !asi_disp_isr_large_ring_empty(&AppleDisplayLargeIsrRing))
        AppleDisplayQueueRingWorker(Device, APPLE_DISPLAY_RING_WAKE_DPC);
    AppleDisplayDrainPresentCallbacks(Device);
    if (!Device->EmbeddedSuppressNotifyDpc) {
        Device->DxgkInterface.DxgkCbNotifyDpc(
            Device->DxgkInterface.DeviceHandle);
    }
    AppleDisplayRingConsumerLeave();
}

NTSTATUS AppleDisplaySetPowerState(_In_ const PVOID MiniportDeviceContext,
                                          _In_ ULONG DeviceUid,
                                          _In_ DEVICE_POWER_STATE DevicePowerState,
                                          _In_ POWER_ACTION ActionType)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    NTSTATUS Status = STATUS_SUCCESS;
    NTSTATUS PowerStatus;
    NTSTATUS QuiesceStatus;
    NTSTATUS BrightnessStatus;
    struct apple_display_runtime_telemetry_v1 BrightnessSnapshot;
    BOOLEAN Crashed;
    BOOLEAN IsResume = FALSE;
    BOOLEAN PublishResumeRate = FALSE;
    BOOLEAN PublishBrightness = FALSE;
    ULONG ResumeSelectedFps = 0;

    UNREFERENCED_PARAMETER(ActionType);

    if (Device == NULL || DevicePowerState < PowerDeviceD0 ||
        DevicePowerState > PowerDeviceD3) {
        return STATUS_INVALID_PARAMETER;
    }
    if (DeviceUid != APPLE_DISPLAY_CHILD_UID &&
        DeviceUid != DISPLAY_ADAPTER_HW_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
#if APPLE_DISPLAY_DIRECT_SESSION
    /* Adapter D3 holds the direct session's service; adapter D0 checks
     * whether the DCP is still the one we left (S0ix, S3) or iBoot booted
     * it again (S4) and restarts it then. PASSIVE and before the fast
     * mutex: the restart waits on the DCP and writes the registry. */
    if (DeviceUid == DISPLAY_ADAPTER_HW_ID && AppleDisplayDirectOwnerActive()) {
        if (DevicePowerState == PowerDeviceD0)
            (VOID)AppleDisplayDirectOwnerResume();
        else
            AppleDisplayDirectOwnerSuspend();
    }
#endif
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    /* Dxgkrnl may issue power notifications after StopDevice while another
     * display driver is starting.  An inactive miniport owns no hardware and
     * must not let stale D3 bookkeeping turn that notification into a
     * DEVICE_NOT_READY failure. */
    if (!Device->Started || Device->ScanoutQuiescing) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_SUCCESS;
    }
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerActive()) {
        /* J813 gate 6: the internal panel's monitor power blanks and
         * restores it through the DCP; adapter power leaves the DCP alone
         * (DIRECT-GATE-FAILURE-MODEL.md items 30-32). */
        if (DeviceUid == APPLE_DISPLAY_CHILD_UID) {
            BOOLEAN PowerOn = DevicePowerState == PowerDeviceD0 ? TRUE : FALSE;
            if (PowerOn && Device->BlankedForTopologyRelease) {
                /* Internal panel was released by topology (e.g. Second screen
                 * only); keep it dark until CommitVidPn restores the path. */
                goto Exit;
            }
            (VOID)AppleDisplayDirectOwnerSetPanelPower(PowerOn);
            if (PowerOn && Device->BrightnessInterfaceEnabled &&
                Device->BrightnessUpdatePending) {
                BrightnessStatus =
                    AppleDisplayBrightnessApplyDesiredLocked(Device);
                Device->RuntimeTelemetry.last_brightness_status =
                    (int32_t)BrightnessStatus;
                Device->RuntimeTelemetry.sampled |=
                    APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
                PublishBrightness = TRUE;
            }
        }
        goto Exit;
    }
#endif
    if (!Device->DcpTakeoverActive) {
        /* POST-only scanout is self-sustaining and has no power channel. */
        goto Exit;
    }
    if (DeviceUid == APPLE_DISPLAY_CHILD_UID) {
        BOOLEAN WasPowered;

        if (AppleDisplayRtkitPlatformHasCrashed(
                &Device->DcpPlatform.Rtkit)) {
            Status = STATUS_DEVICE_HARDWARE_ERROR;
            goto Exit;
        }
        if (!Device->DcpPlatform.Rtkit.IbootReady) {
            /* Adapter power transitions may quiesce before/after the child
             * notification. Boot restores the panel on the matching D0. */
            goto Exit;
        }
        WasPowered = Device->DcpPlatform.Rtkit.PanelPowered;
        Status = AppleDisplayRtkitPlatformSetPanelPower(
            &Device->DcpPlatform.Rtkit,
            DevicePowerState == PowerDeviceD0 ? TRUE : FALSE);
        if (NT_SUCCESS(Status) &&
            (DevicePowerState != PowerDeviceD0 || !WasPowered)) {
            AppleDisplayCursorFirmwareStateLostLocked(Device, TRUE);
        }
        if (Device->BrightnessInterfaceEnabled && NT_SUCCESS(Status) &&
            WasPowered != Device->DcpPlatform.Rtkit.PanelPowered) {
            AppleDisplayBrightnessMarkPendingLocked(Device);
            Device->RuntimeTelemetry.last_brightness_status =
                (int32_t)STATUS_PENDING;
            Device->RuntimeTelemetry.sampled |=
                APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
            PublishBrightness = TRUE;
        }
        if (NT_SUCCESS(Status) && DevicePowerState == PowerDeviceD0 &&
            !WasPowered) {
            /* A real off->on transition republishes the boot/inherited
             * surface. A redundant D0 does not, so it must preserve the
             * current external-active ownership. */
            asi_disp_scanout_state_restore_inherited(
                &Device->ScanoutState);
            Status = AppleDisplayReplayCursorLocked(Device);
            if (!NT_SUCCESS(Status))
                goto Exit;
        }
        if (Device->BrightnessInterfaceEnabled && NT_SUCCESS(Status) &&
            DevicePowerState == PowerDeviceD0 &&
            Device->DcpPlatform.Rtkit.DcpepReady &&
            (Device->BrightnessUpdatePending ||
             Device->DcpPlatform.Rtkit.BrightnessUpdatePending)) {
            BrightnessStatus =
                AppleDisplayBrightnessApplyDesiredLocked(Device);
            Device->RuntimeTelemetry.last_brightness_status =
                (int32_t)BrightnessStatus;
            Device->RuntimeTelemetry.sampled |=
                APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
            PublishBrightness = TRUE;
        }
        goto Exit;
    }
    if (DevicePowerState == PowerDeviceD0) {
        uint32_t ResolvedRefreshHz = 0;

        IsResume = Device->AdapterPowerState != PowerDeviceD0;
        Crashed = AppleDisplayRtkitPlatformHasCrashed(
            &Device->DcpPlatform.Rtkit);
        if (Device->DcpPlatform.Rtkit.IbootReady && !Crashed) {
            ResumeSelectedFps =
                Device->DcpPlatform.Rtkit.SelectedTimingFps16_16;
            if (asi_disp_j414s_select_fixed_refresh(
                    TRUE,
                    Device->DcpPlatform.Rtkit.IomfbClientOpen != FALSE,
                    Device->ActiveFixed120Enabled != FALSE,
                    ResumeSelectedFps, &ResolvedRefreshHz) != ASI_DISP_OK ||
                ResolvedRefreshHz != Device->ActiveRefreshHz ||
                ResumeSelectedFps != Device->ActiveDcpTimingFps16_16) {
                Status = STATUS_GRAPHICS_INVALID_FREQUENCY;
                PowerStatus = AppleDisplayRtkitPlatformSetPanelPower(
                    &Device->DcpPlatform.Rtkit, FALSE);
                if (!NT_SUCCESS(PowerStatus)) {
                    Status = PowerStatus;
                } else {
                    QuiesceStatus = AppleDisplayRtkitPlatformQuiesce(
                        &Device->DcpPlatform.Rtkit);
                    if (!NT_SUCCESS(QuiesceStatus)) {
                        Status = QuiesceStatus;
                    } else {
                        AppleDisplayCursorFirmwareStateLostLocked(
                            Device, TRUE);
                    }
                }
                if (IsResume) {
                    (VOID)InterlockedIncrement(
                        &Device->RefreshResumeRateMismatchCount);
                    PublishResumeRate = TRUE;
                }
                goto Exit;
            }
            if (IsResume) {
                (VOID)InterlockedIncrement(
                    &Device->RefreshResumeSuccessCount);
                PublishResumeRate = TRUE;
            }
            if (Device->BrightnessInterfaceEnabled &&
                Device->DcpPlatform.Rtkit.DcpepReady &&
                (Device->BrightnessUpdatePending ||
                 Device->DcpPlatform.Rtkit.BrightnessUpdatePending)) {
                BrightnessStatus =
                    AppleDisplayBrightnessApplyDesiredLocked(Device);
                Device->RuntimeTelemetry.last_brightness_status =
                    (int32_t)BrightnessStatus;
                Device->RuntimeTelemetry.sampled |=
                    APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
                PublishBrightness = TRUE;
            }
            if (IsResume &&
                Device->AdapterPowerState != PowerDeviceD3) {
                Status = AppleDisplayReplayCursorLocked(Device);
            }
            goto Exit;
        }
        if (Device->DcpPlatform.Rtkit.Booted ||
            Device->DcpPlatform.Rtkit.Transport.rtkit.booted) {
            Status = AppleDisplayRtkitPlatformQuiesce(
                &Device->DcpPlatform.Rtkit);
            if (!NT_SUCCESS(Status)) {
                DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                           "AppleDisplay: DCP resume quiesce failed "
                           "crashed=%u status=%x\n",
                           Crashed ? 1u : 0u, Status);
                goto Exit;
            }
            AppleDisplayCursorFirmwareStateLostLocked(Device, TRUE);
        }
        if (Device->BrightnessInterfaceEnabled) {
            AppleDisplayBrightnessMarkPendingLocked(Device);
            Device->RuntimeTelemetry.last_brightness_status =
                (int32_t)STATUS_PENDING;
            Device->RuntimeTelemetry.sampled |=
                APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
            PublishBrightness = TRUE;
        }
        /* Resume the backend admitted at Start. Retrying a failed IOMFB
         * takeover here would invalidate the negotiated 60 Hz contract.
         * Registry queries also require PASSIVE_LEVEL. */
        Device->DcpPlatform.Rtkit.DcpClientMode = Device->D589CompletionProven
            ? APPLE_DISPLAY_DCP_CLIENT_IOMFB
            : APPLE_DISPLAY_DCP_CLIENT_IBOOT;
        Status = AppleDisplayRtkitPlatformBoot(
            &Device->DcpPlatform.Rtkit,
            Device->ActiveFixed120Enabled);
        if (!NT_SUCCESS(Status)) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: DCP resume failed stage=%lu status=%x\n",
                       Device->DcpPlatform.Rtkit.BootStage, Status);
        } else {
            ResumeSelectedFps =
                Device->DcpPlatform.Rtkit.SelectedTimingFps16_16;
            if (asi_disp_j414s_select_fixed_refresh(
                    TRUE,
                    Device->DcpPlatform.Rtkit.IomfbClientOpen != FALSE,
                    Device->ActiveFixed120Enabled != FALSE,
                    ResumeSelectedFps, &ResolvedRefreshHz) != ASI_DISP_OK ||
                ResolvedRefreshHz != Device->ActiveRefreshHz ||
                ResumeSelectedFps != Device->ActiveDcpTimingFps16_16) {
                NTSTATUS MismatchStatus =
                    STATUS_GRAPHICS_INVALID_FREQUENCY;

                PowerStatus = AppleDisplayRtkitPlatformSetPanelPower(
                    &Device->DcpPlatform.Rtkit, FALSE);
                if (!NT_SUCCESS(PowerStatus)) {
                    Status = PowerStatus;
                } else {
                    QuiesceStatus = AppleDisplayRtkitPlatformQuiesce(
                        &Device->DcpPlatform.Rtkit);
                    if (NT_SUCCESS(QuiesceStatus)) {
                        AppleDisplayCursorFirmwareStateLostLocked(
                            Device, TRUE);
                        Status = MismatchStatus;
                    } else {
                        Status = QuiesceStatus;
                    }
                }
                if (IsResume) {
                    (VOID)InterlockedIncrement(
                        &Device->RefreshResumeRateMismatchCount);
                }
            } else {
                /* Boot always republishes the boot/inherited surface. */
                asi_disp_scanout_state_restore_inherited(
                    &Device->ScanoutState);
                if (Device->BrightnessInterfaceEnabled &&
                    Device->DcpPlatform.Rtkit.DcpepReady) {
                    BrightnessStatus =
                        AppleDisplayBrightnessApplyDesiredLocked(Device);
                    Device->RuntimeTelemetry.last_brightness_status =
                        (int32_t)BrightnessStatus;
                }
                if (Device->AdapterPowerState != PowerDeviceD3)
                    Status = AppleDisplayReplayCursorLocked(Device);
                if (IsResume) {
                    (VOID)InterlockedIncrement(
                        &Device->RefreshResumeSuccessCount);
                }
            }
            if (IsResume)
                PublishResumeRate = TRUE;
        }
        if (IsResume && !NT_SUCCESS(Status))
            PublishResumeRate = TRUE;
        goto Exit;
    }

    if (!Device->DcpPlatform.Rtkit.Booted &&
        !Device->DcpPlatform.Rtkit.Transport.rtkit.booted) {
        if (Device->BrightnessInterfaceEnabled) {
            AppleDisplayBrightnessMarkPendingLocked(Device);
            Device->RuntimeTelemetry.last_brightness_status =
                (int32_t)STATUS_PENDING;
            Device->RuntimeTelemetry.sampled |=
                APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
            PublishBrightness = TRUE;
        }
        goto Exit;
    }

    PowerStatus = STATUS_SUCCESS;
    if (Device->DcpPlatform.Rtkit.IbootReady) {
        PowerStatus = AppleDisplayRtkitPlatformSetPanelPower(
            &Device->DcpPlatform.Rtkit, FALSE);
    }
    if (!NT_SUCCESS(PowerStatus)) {
        Status = PowerStatus;
        goto Exit;
    }
    QuiesceStatus =
        AppleDisplayRtkitPlatformQuiesce(&Device->DcpPlatform.Rtkit);
    if (!NT_SUCCESS(QuiesceStatus)) {
        Status = QuiesceStatus;
        goto Exit;
    }
    AppleDisplayCursorFirmwareStateLostLocked(Device, TRUE);
    /* Only a successful panel power-off followed by transport quiesce is
     * a conservative retirement barrier without flip-complete IRQs. */
    asi_disp_scanout_state_retire_all(&Device->ScanoutState);
    if (Device->BrightnessInterfaceEnabled) {
        AppleDisplayBrightnessMarkPendingLocked(Device);
        Device->RuntimeTelemetry.last_brightness_status =
            (int32_t)STATUS_PENDING;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
        PublishBrightness = TRUE;
    }
    Status = STATUS_SUCCESS;

Exit:
    if (NT_SUCCESS(Status) && DeviceUid == DISPLAY_ADAPTER_HW_ID) {
        if (DevicePowerState == PowerDeviceD0 &&
            Device->AdapterPowerState == PowerDeviceD3) {
            /* WDDM defines every target invisible after D3 resume until the
             * VidPN manager explicitly enables it again. Make the physical
             * scanout match that state, including the POST-only path. */
            Status = AppleDisplaySetSourceVisibilityLocked(Device, FALSE);
        }
        if (NT_SUCCESS(Status)) {
            Device->AdapterPowerState = DevicePowerState;
        }
    }
    if (PublishBrightness)
        AppleDisplayRuntimeTelemetrySnapshotLocked(
            Device, &BrightnessSnapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    if (PublishBrightness)
        AppleDisplayPublishRuntimeTelemetry(
            Device, &BrightnessSnapshot, FALSE);
    if (PublishResumeRate) {
        (VOID)InterlockedExchange(
            &Device->RefreshResumeLastStatus, (LONG)Status);
        (VOID)InterlockedExchange(
            &Device->RefreshResumeSelectedFps16_16,
            (LONG)ResumeSelectedFps);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagRefreshResumeSuccess",
            (ULONG)InterlockedCompareExchange(
                &Device->RefreshResumeSuccessCount, 0, 0), FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagRefreshResumeMismatch",
            (ULONG)InterlockedCompareExchange(
                &Device->RefreshResumeRateMismatchCount, 0, 0), FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagRefreshResumeSelectedFps",
            ResumeSelectedFps, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagRefreshResumeStatus", (ULONG)Status, TRUE);
    }
    AppleDisplayDrainPresentCallbacks(Device);
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerActive())
        AppleDisplayDirectOwnerDeliverPending();
#endif
    return Status;
}

/* Phase one of display teardown.  It closes new Map/Present calls, obtains
 * the physical panel-off + RTKit barrier, and leaves the paired DART runtime
 * and scanout handles alive so the owner can call UnmapScanout.  The ordinary
 * StopDevice is phase two and continues to require an empty ScanoutList. */
NTSTATUS AppleDisplayBeginScanoutQuiesce(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    NTSTATUS QuiesceStatus = STATUS_SUCCESS;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    Device->ScanoutQuiescing = TRUE;
    AppleDisplayCursorCloseAdmissionLocked(Device);
    (VOID)AppleDisplayInterfaceCloseAdmission(Device);
    if (Device->ScanoutQuiesced &&
        Device->DcpPlatform.Rtkit.QuiesceComplete) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayDrainPresentCallbacks(Device);
        return STATUS_SUCCESS;
    }
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectScanoutSelected()) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        QuiesceStatus = AppleDisplayDirectOwnerQuiesce();
        AppleDisplayDrainPresentCallbacks(Device);
        return QuiesceStatus;
    }
#endif
    QuiesceStatus = AppleDisplayEnsureRetirementBarrierLocked(
        Device, FALSE);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayDrainPresentCallbacks(Device);
    return QuiesceStatus;
}

NTSTATUS AppleDisplayNotifyAcpiEvent(_In_ const PVOID MiniportDeviceContext,
                                            _In_ DXGK_EVENT_TYPE EventType,
                                            _In_ ULONG Event, _In_ PVOID Argument,
                                            _Out_ PULONG AcpiFlags)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(EventType);
    UNREFERENCED_PARAMETER(Event);
    UNREFERENCED_PARAMETER(Argument);
    if (AcpiFlags != NULL) {
        *AcpiFlags = 0;
    }
    return STATUS_SUCCESS;
}

VOID AppleDisplayResetDevice(_In_ const PVOID MiniportDeviceContext)
{
    /* Scanout is self-sustaining. Polling DCP is illegal here; an external
     * v2 consumer must restore inherited scanout before a deliberate reset.
     * A GPU TDR halts AGX, not the independent DCP ASC, so DCP retains any
     * live cursor mapping until PnP stop or adapter D3 obtains its barrier. */
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);

    if (Device != NULL) {
        (VOID)InterlockedExchange(
            &Device->ChildConnectState,
            APPLE_DISPLAY_CHILD_CONNECT_OFFLINE);
        (VOID)InterlockedExchange(&Device->ChildConnected, 0);
        (VOID)KeCancelTimer(&Device->ChildConnectTimer);
        (VOID)KeRemoveQueueDpc(&Device->ChildConnectTimerDpc);
    }
}

VOID AppleDisplayUnload(VOID)
{
#if APPLE_DISPLAY_DIRECT_SESSION
    AppleDisplayDirectOwnerStop(); /* item 27: never leave the thread behind */
#endif
}
