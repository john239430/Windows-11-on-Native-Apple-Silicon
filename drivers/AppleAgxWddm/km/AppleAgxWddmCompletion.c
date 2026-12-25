/* SPDX-License-Identifier: MIT */
/*
 * WDDM scheduler completion boundary.
 *
 * DxgkCbNotifyInterrupt is a DIRQL callback.  Completion workers and the
 * legacy paging SubmitCommand DDI therefore never call it directly: the only
 * call site is the tiny routine passed to DxgkCbSynchronizeExecution.  Queue
 * outcome retirement remains outside that callback and under DeviceLock.
 */

#include "AppleAgxWddm.h"

#include "agx_publication_coordinator.h"
#include "agxw_agx3_boot.h"
#include "agxw_scheduler_notification.h"

/* KeSetTimer's relative DueTime unit is 100ns, so one millisecond is 10000.
 * Spell the conversion out: the previous (5000ll * 1000ll) was 500ms, not the
 * "short timer" its call site claims, and it is the sole retirement path for a
 * CDD present's DMA_COMPLETED -- a present submits no GPU work, so the hardware
 * poll below is never armed for it and no firmware interrupt fires.  Every
 * desktop frame was therefore held 250-500ms before its copy cost even
 * counted, inside a 2s TDR window. */
#define AGXW_100NS_PER_MS 10000ll
/* 500us: off the caller's stack without gating the frame. */
#define AGXW_SCHEDULER_COMPLETION_DELAY_100NS (AGXW_100NS_PER_MS / 2ll)
#define AGXW_PAGING_QUIET_WINDOW_100NS (AGXW_100NS_PER_MS / 4ll)
/* 100us: high-resolution retry when DxgkCbQueueDpc returns FALSE in the
 * callback-tail window. */
#define AGXW_SCHEDULER_DPC_RETRY_DELAY_100NS (1000ll)
/* 2ms.  Armed only while submissions are outstanding on legacy G14.  At 10ms
 * this pump added 5ms mean / 10ms worst-case to every GPU completion -- 30% of
 * a 60Hz frame, and more than a whole frame at 120Hz. */
#define AGXW_HARDWARE_COMPLETION_POLL_DELAY_100NS (2ll * AGXW_100NS_PER_MS)
/* G17 completion timer rates:
 * - When Pillar 1 hardware GPU completion IRQ (AIC 1126/1130) is active, the
 *   ISR->HighImportance DPC->LOW_REALTIME_PRIORITY completion thread wakes
 *   immediately; the timer uses 250 us during no-IRQ phases (TA split fallback
 *   after the bounded 300 us watch, compute install, or signalled memory
 *   settle), 50 ms as a lost-IRQ watchdog while fences are in flight, and
 *   250 ms when idle.
 * - On legacy no-IRQ firmware (0 interrupts), use 250 us busy / 16 ms idle. */
#define AGXW_G17_HARDWARE_POLL_BUSY_100NS (2500ll)
#define AGXW_G17_HARDWARE_POLL_IRQ_ACTIVE_100NS (50ll * AGXW_100NS_PER_MS)
#define AGXW_G17_HARDWARE_POLL_IDLE_100NS (16ll * AGXW_100NS_PER_MS)
#define AGXW_G17_HARDWARE_POLL_IRQ_WATCHDOG_100NS (250ll * AGXW_100NS_PER_MS)
#define AGXW_COMPLETION_THREAD_TAG 'T71G'

typedef struct _AGXW_COMPLETION_THREAD_STATE {
    PAGXW_ADAPTER Adapter;
    KEVENT WakeEvent;
    KDPC WakeDpc;
    PKTHREAD ThreadObject;
    volatile LONG Running;
    volatile LONG Stop;
    volatile LONG WakeSignals;
} AGXW_COMPLETION_THREAD_STATE, *PAGXW_COMPLETION_THREAD_STATE;
/* Stage B 3d: the bound is AGXW_KMD_COMPLETION_QUIESCE_MS (50 s), measured. */
#define AGXW_COMPLETION_WORK_QUIESCE_DELAY_100NS (-10000ll)
#define AGXW_COMPLETION_QUIESCE_FIXED_POINT_PASSES 8u
#define AGXW_LEGACY_DRAIN_ACTIVE 0x1L
#define AGXW_LEGACY_DRAIN_WAKE 0x2L
#define AGXW_PREEMPT_DRAIN_ACTIVE 0x1L
#define AGXW_PREEMPT_DRAIN_WAKE 0x2L

/* The pinned kernel WDK defines the documented DXGK unknown sentinels through
 * user-CRT limit names that /kernel intentionally does not expose. Supply the
 * identical all-ones values locally so the official DXGK macros remain the
 * source spelling at the notification boundary. */
#ifndef ULONGLONG_MAX
#define ULONGLONG_MAX ((ULONGLONG)~UINT64_C(0))
#endif
#ifndef UINT_MAX
#define UINT_MAX ((UINT)~0u)
#endif

typedef struct _AGXW_SCHEDULER_NOTIFY_CONTEXT {
    PAGXW_ADAPTER Adapter;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;
    UINT TerminalFenceId;
    BOOLEAN TerminalFence;
    BOOLEAN PreemptFence;
    BOOLEAN Notified;
    BOOLEAN Subsumed;
    /* 178-fence: refused fences the routine counted completed; the terminal
     * was for a refused fence and was silenced (F25). */
    ULONG RefusedCompleted;
    BOOLEAN RefusedSilenced;
} AGXW_SCHEDULER_NOTIFY_CONTEXT, *PAGXW_SCHEDULER_NOTIFY_CONTEXT;

/* 178-fence: AgxwCompletionSynchronizedRefused's context. */
typedef struct _AGXW_REFUSED_FENCE_DRAIN_CONTEXT {
    PAGXW_ADAPTER Adapter;
    ULONG Completed;
} AGXW_REFUSED_FENCE_DRAIN_CONTEXT, *PAGXW_REFUSED_FENCE_DRAIN_CONTEXT;

typedef struct _AGXW_PREEMPT_TAIL_CONTEXT {
    PAGXW_ADAPTER Adapter;
    ULONG PublishedCount;
    BOOLEAN PublishReturned;
} AGXW_PREEMPT_TAIL_CONTEXT, *PAGXW_PREEMPT_TAIL_CONTEXT;

typedef struct _AGXW_SCHEDULER_WORKER_CONTEXT {
    PAGXW_ADAPTER Adapter;
    NTSTATUS Status;
    ULONG LegacyPublishedCount;
    ULONG PreemptPublishedCount;
    BOOLEAN LegacyReturned;
    BOOLEAN PreemptReturned;
} AGXW_SCHEDULER_WORKER_CONTEXT, *PAGXW_SCHEDULER_WORKER_CONTEXT;

typedef enum _AGXW_POLL_WORK_CLAIM {
    AGXW_POLL_WORK_NONE = 0,
    AGXW_POLL_WORK_COALESCED = 1,
    AGXW_POLL_WORK_SIGNAL_THREAD = 2,
    AGXW_POLL_WORK_QUEUE_WORKITEM = 3,
} AGXW_POLL_WORK_CLAIM;

static BOOLEAN AgxwCompletionArmHardwarePoll(PAGXW_ADAPTER Adapter);
static AGXW_POLL_WORK_CLAIM AgxwCompletionClaimHardwarePollWorker(
    PAGXW_ADAPTER Adapter);
static VOID AgxwCompletionDispatchHardwarePollClaim(
    PAGXW_ADAPTER Adapter,
    AGXW_POLL_WORK_CLAIM Claim,
    KPRIORITY BoostIncrement);
static BOOLEAN AgxwCompletionQueueHardwarePollWorker(
    PAGXW_ADAPTER Adapter);
static BOOLEAN AgxwCompletionRetryPreemptNotificationInternal(
    PAGXW_ADAPTER Adapter,
    BOOLEAN QueueSchedulerDpc,
    PULONG PublishedCount);
static BOOLEAN AgxwCompletionRetryLegacyNotificationInternal(
    PAGXW_ADAPTER Adapter,
    BOOLEAN QueueSchedulerDpc,
    PULONG PublishedCount);

static BOOLEAN AgxwCompletionHasHardwareOrFenceWork(
    PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL &&
           (InterlockedCompareExchange(
                &Adapter->AcceptedSubmissionCount, 0, 0) > 0 ||
            InterlockedCompareExchange(
                &Adapter->FenceDependencyPendingCount, 0, 0) > 0 ||
            (Adapter->ApplicationRing != NULL &&
             InterlockedCompareExchange(
                 &Adapter->ApplicationRingHead, 0, 0) !=
             InterlockedCompareExchange(
                 &Adapter->ApplicationRingTail, 0, 0)) ||
            /* G17 render: no interrupt; this poll is the only pump. */
            (AgxwUsesAgx3Backend(Adapter) &&
             (AgxwG17RenderWorkOutstanding(Adapter) ||
              AgxwG17IrqRingHasPending(Adapter))));
}

static VOID AgxwCompletionUpdateActivePeak(
    volatile LONG *Peak, LONG Active)
{
    LONG observed;

    if (Peak == NULL || Active <= 0)
        return;
    observed = InterlockedCompareExchange(Peak, 0, 0);
    while (observed < Active) {
        LONG prior = InterlockedCompareExchange(Peak, Active, observed);

        if (prior == observed)
            break;
        observed = prior;
    }
}

static BOOLEAN AgxwFenceIdIsNewer(UINT Candidate, UINT Completed)
{
    /* WDDM fence IDs are wrapping UINTs.  The scheduler never has more than
     * half the sequence space outstanding, so signed modular comparison is
     * unambiguous and also handles UINT_MAX -> 0. */
    return (LONG)(Candidate - Completed) > 0;
}

/* 178-fence (integration/j813-paging-model/FAILURE-MODES-178-fence.md): a
 * refused DxgkDdiSubmitCommandVirtual's fence.
 *
 * Microsoft's page for that DDI: when it answers STATUS_INVALID_PARAMETER,
 * the OS itself counts the SubmissionFenceId completed once every earlier
 * packet on the hardware has finished, and the driver's own last completed
 * fence is to be updated to it at that point. So the fence is never
 * reported as DMA_COMPLETED: no DMA buffer of it ran, and reporting a fence
 * VidSch no longer expects is 0x119/1 (FAILURE-MODEL.md A8). Only the
 * driver's notion, LastCompletedFence, moves to it. That is what
 * QueryCurrentFence answers and what a DMA_PREEMPTED carries. It moves in
 * order, monotonically, inside the DxgkCbSynchronizeExecution routine that
 * writes every terminal.
 *
 * A slot holds fence << 32 | the distance back to its predecessor: the
 * newest fence that entered a submit DDI before it. The fence is due once
 * LastCompletedFence has reached that predecessor. Every older fence entered
 * before the predecessor did, so a due fence is never ahead of a fence the
 * driver still has to report. A distance is never 0, so 0 is a free slot. */
static BOOLEAN AgxwRefusedFenceSlotDecode(
    LONG64 Slot, PUINT Fence, PUINT Predecessor)
{
    UINT distance = (UINT)(ULONG64)Slot;

    *Fence = (UINT)((ULONG64)Slot >> 32);
    *Predecessor = *Fence - distance;
    return distance != 0u;
}

/* The newest fence reachable from Completed through due refused fences: one
 * becomes due when the notion reaches its predecessor, which may itself be
 * a refused fence. Reads the slots only; any IRQL. */
static UINT AgxwCompletionRefusedFenceReach(
    PAGXW_ADAPTER Adapter, UINT Completed)
{
    UINT newest = Completed;
    ULONG pass;
    ULONG i;

    for (pass = 0u; pass < AGXW_REFUSED_FENCE_SLOTS; pass++) {
        BOOLEAN moved = FALSE;

        for (i = 0u; i < AGXW_REFUSED_FENCE_SLOTS; i++) {
            UINT fence;
            UINT predecessor;

            if (!AgxwRefusedFenceSlotDecode(
                    InterlockedCompareExchange64(
                        &Adapter->RefusedFences[i], 0, 0),
                    &fence, &predecessor))
                continue;
            if (AgxwFenceIdIsNewer(fence, newest) &&
                !AgxwFenceIdIsNewer(predecessor, newest)) {
                newest = fence;
                moved = TRUE;
            }
        }
        if (!moved)
            break;
    }
    return newest;
}

/* DIRQL, inside a DxgkCbSynchronizeExecution routine only: interlocked
 * operations, no lock, no call out. Moves LastCompletedFence to the newest
 * due refused fence, then clears every slot at or below it. A slot counts
 * completed when its fence was newer than the notion on entry, and covered
 * when a terminal had already passed it. The notion is written before any
 * slot is cleared, so a reader that misses a cleared slot
 * (AgxwQueryCurrentFence) finds the moved notion. Returns the refused
 * fences counted completed. */
static ULONG AgxwCompletionApplyRefusedFencesSynchronized(
    PAGXW_ADAPTER Adapter)
{
    UINT completed = (UINT)InterlockedCompareExchange(
        &Adapter->LastCompletedFence, 0, 0);
    UINT newest = AgxwCompletionRefusedFenceReach(Adapter, completed);
    ULONG counted = 0u;
    ULONG i;

    if (newest != completed) {
        (void)InterlockedExchange(
            &Adapter->LastCompletedFence, (LONG)newest);
        (void)InterlockedExchange(
            &Adapter->RefusedFenceLast, (LONG)newest);
    }
    for (i = 0u; i < AGXW_REFUSED_FENCE_SLOTS; i++) {
        LONG64 slot = InterlockedCompareExchange64(
            &Adapter->RefusedFences[i], 0, 0);
        UINT fence;
        UINT predecessor;

        if (!AgxwRefusedFenceSlotDecode(slot, &fence, &predecessor) ||
            AgxwFenceIdIsNewer(fence, newest) ||
            InterlockedCompareExchange64(
                &Adapter->RefusedFences[i], 0, slot) != slot)
            continue;
        if (AgxwFenceIdIsNewer(fence, completed)) {
            (void)InterlockedIncrement(&Adapter->RefusedFenceCompleted);
            counted++;
        } else {
            (void)InterlockedIncrement(&Adapter->RefusedFenceCovered);
        }
    }
    return counted;
}

/* A slot holds Fence: the DDI refused it and it still waits for its
 * predecessor. Reads the slots only; any IRQL. */
static BOOLEAN AgxwCompletionRefusedFencePending(
    PAGXW_ADAPTER Adapter, UINT Fence)
{
    ULONG i;

    for (i = 0u; i < AGXW_REFUSED_FENCE_SLOTS; i++) {
        UINT fence;
        UINT predecessor;

        if (AgxwRefusedFenceSlotDecode(
                InterlockedCompareExchange64(
                    &Adapter->RefusedFences[i], 0, 0),
                &fence, &predecessor) &&
            fence == Fence)
            return TRUE;
    }
    return FALSE;
}

/* A refused fence is due, or already covered: the deferred worker has work. */
static BOOLEAN AgxwCompletionRefusedFencesDue(PAGXW_ADAPTER Adapter)
{
    UINT completed;
    ULONG i;

    if (Adapter == NULL)
        return FALSE;
    completed = (UINT)InterlockedCompareExchange(
        &Adapter->LastCompletedFence, 0, 0);
    for (i = 0u; i < AGXW_REFUSED_FENCE_SLOTS; i++) {
        UINT fence;
        UINT predecessor;

        if (AgxwRefusedFenceSlotDecode(
                InterlockedCompareExchange64(
                    &Adapter->RefusedFences[i], 0, 0),
                &fence, &predecessor) &&
            (!AgxwFenceIdIsNewer(fence, completed) ||
             !AgxwFenceIdIsNewer(predecessor, completed)))
            return TRUE;
    }
    return FALSE;
}

/* The DDI journal takes the first AGXW_REFUSED_FENCE_JOURNAL_FIRST of a
 * count, then powers of two, so refusals cannot flood its 64 entries. TRUE
 * when a count in (Before, After] is due. (After ^ Before) > Before holds
 * exactly when After's top bit is above Before's, which is when a power of
 * two lies in between. */
static BOOLEAN AgxwRefusedFenceJournalDue(ULONG Before, ULONG After)
{
    return After > Before &&
           (Before < AGXW_REFUSED_FENCE_JOURNAL_FIRST ||
            (After ^ Before) > Before);
}

/* PASSIVE, after a synchronized routine counted Counted refused fences
 * completed (the journal takes a spin lock and queues a work item). */
static VOID AgxwCompletionJournalRefusedCompleted(
    PAGXW_ADAPTER Adapter, ULONG Counted)
{
    ULONG total;

    if (Adapter == NULL || Counted == 0u)
        return;
    total = (ULONG)InterlockedCompareExchange(
        &Adapter->RefusedFenceCompleted, 0, 0);
    if (!AgxwRefusedFenceJournalDue(total - Counted, total))
        return;
    AgxwG17RenderJournal(
        Adapter, AGXW_G17_DDI_NOTIFY, AGXW_G17_REASON_FENCE_REFUSED,
        AGXW_REFUSED_FENCE_JOURNAL_COMPLETED,
        (ULONG)InterlockedCompareExchange(
            &Adapter->RefusedFenceCovered, 0, 0),
        ((ULONGLONG)total << 32) |
            (UINT)InterlockedCompareExchange(
                &Adapter->RefusedFenceLast, 0, 0));
}

/* PASSIVE, after a synchronized routine silenced a terminal for the refused
 * Fence (F25): detail = silenced so far << 32 | Fence. */
static VOID AgxwCompletionJournalRefusedSilenced(
    PAGXW_ADAPTER Adapter, UINT Fence)
{
    ULONG count;

    if (Adapter == NULL)
        return;
    count = (ULONG)InterlockedCompareExchange(
        &Adapter->RefusedFenceLateSilenced, 0, 0);
    if (!AgxwRefusedFenceJournalDue(count - 1u, count))
        return;
    AgxwG17RenderJournal(
        Adapter, AGXW_G17_DDI_NOTIFY, AGXW_G17_REASON_FENCE_REFUSED,
        AGXW_REFUSED_FENCE_JOURNAL_SILENCED, 0u,
        ((ULONGLONG)count << 32) | Fence);
}

static VOID AgxwCompletionBuildPageFault(
    DXGKARGCB_NOTIFY_INTERRUPT_DATA *Data, UINT FenceId,
    enum ntasi_agx_queue_fault Fault, BOOLEAN ContextOnly, UINT64 FaultVa)
{
    /* Legacy interrupt type 4 is reserved for dxgkrnl's own use on modern
     * WDDM. Target dxgmms2 bugchecks 0x119/0xD for every type-4
     * notification.  A GPU-MMU miniport reports a recoverable device fault as
     * type 9 and supplies the recovery policy in PageFaultFlags.  Our engine
     * has a known scheduler fence but no meaningful fault VA, and only the
     * whole-adapter reset path is implemented, so request exactly that path. */
    RtlZeroMemory(Data, sizeof(*Data));
    Data->InterruptType = DXGK_INTERRUPT_DMA_PAGE_FAULTED;
    Data->DmaPageFaulted.FaultedFenceId = FenceId;
    Data->DmaPageFaulted.FaultedPrimitiveAPISequenceNumber =
        DXGK_PRIMITIVE_API_SEQUENCE_NUMBER_UNKNOWN;
    Data->DmaPageFaulted.FaultedPipelineStage =
        DXGK_RENDER_PIPELINE_STAGE_UNKNOWN;
    Data->DmaPageFaulted.FaultedBindTableEntry =
        DXGK_BIND_TABLE_ENTRY_UNKNOWN;
    Data->DmaPageFaulted.PageFaultFlags =
        DXGK_PAGE_FAULT_ADAPTER_RESET_REQUIRED;
    Data->DmaPageFaulted.FaultedVirtualAddress = D3DGPU_NULL;
    Data->DmaPageFaulted.NodeOrdinal = 0u;
    Data->DmaPageFaulted.EngineOrdinal = 0u;
    Data->DmaPageFaulted.PageTableLevel = 0u;
    Data->DmaPageFaulted.FaultErrorCode.IsDeviceSpecificCodeReservedBit = 1u;
    Data->DmaPageFaulted.FaultErrorCode.DeviceSpecificCode = (UINT)Fault;
    Data->DmaPageFaulted.FaultedProcessHandle = NULL;
    if (ContextOnly) {
        /* G15C same-boot recovery already aborted the faulting work and the
         * firmware keeps running every other context. No reset flag: dxgkrnl
         * puts only the device that owns FaultedFenceId into the error state
         * (its process sees DEVICE_REMOVED) and keeps scheduling the node. */
        Data->DmaPageFaulted.PageFaultFlags = 0u;
        Data->DmaPageFaulted.FaultedVirtualAddress = (D3DGPU_VIRTUAL_ADDRESS)FaultVa;
    }
}

static NTSTATUS AgxwCompletionCoreStatus(int Result)
{
    switch (Result) {
    case AGXW_COMPLETION_OK:
        return STATUS_SUCCESS;
    case AGXW_COMPLETION_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_COMPLETION_ERR_OWNER:
    case AGXW_COMPLETION_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    case AGXW_COMPLETION_ERR_QUEUE:
    case AGXW_COMPLETION_ERR_EVENT:
    case AGXW_COMPLETION_ERR_POISONED:
    default:
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionOwnerRegisterLocked(
    PAGXW_ADAPTER Adapter,
    const struct ntasi_agx_queue_reservation *Reservation,
    UINT SubmissionFenceId, UINT *OwnerSlot)
{
    if (OwnerSlot != NULL)
        *OwnerSlot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    if (Adapter == NULL || Reservation == NULL || OwnerSlot == NULL ||
        InterlockedCompareExchange(&Adapter->CompletionPoisoned, 0, 0) != 0)
        return STATUS_INVALID_PARAMETER;
    return AgxwCompletionCoreStatus(agxw_completion_owner_register(
        &Adapter->CompletionStore, Reservation, SubmissionFenceId,
        OwnerSlot));
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionOwnerArmLocked(
    PAGXW_ADAPTER Adapter, UINT OwnerSlot,
    const struct ntasi_agx_queue_reservation *Reservation)
{
    if (Adapter == NULL || Reservation == NULL ||
        InterlockedCompareExchange(&Adapter->CompletionPoisoned, 0, 0) != 0)
        return STATUS_INVALID_PARAMETER;
    return AgxwCompletionCoreStatus(agxw_completion_owner_arm(
        &Adapter->CompletionStore, OwnerSlot, Reservation));
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionOwnerUnarmLocked(
    PAGXW_ADAPTER Adapter, UINT OwnerSlot, uint64_t Token)
{
    /* Unarm and abort are pre-publication cleanup operations.  They must
     * remain available after a different queue poisons the completion path,
     * otherwise submit rollback would strand an owner forever. */
    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    return AgxwCompletionCoreStatus(agxw_completion_owner_unarm(
        &Adapter->CompletionStore, OwnerSlot, Token));
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionOwnerAbortLocked(
    PAGXW_ADAPTER Adapter, UINT OwnerSlot, uint64_t Token)
{
    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    return AgxwCompletionCoreStatus(agxw_completion_owner_abort(
        &Adapter->CompletionStore, OwnerSlot, Token));
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionOwnerPublishLocked(
    PAGXW_ADAPTER Adapter, UINT OwnerSlot, uint64_t Token)
{
    if (Adapter == NULL ||
        InterlockedCompareExchange(&Adapter->CompletionPoisoned, 0, 0) != 0)
        return STATUS_INVALID_PARAMETER;
    {
        NTSTATUS status = AgxwCompletionCoreStatus(
            agxw_completion_owner_publish(
                &Adapter->CompletionStore, OwnerSlot, Token));

        if (NT_SUCCESS(status)) {
            (void)InterlockedIncrement(&Adapter->AcceptedSubmissionCount);
            /* RX doorbells are level/coalesced hints, not completion
             * ownership.  Once firmware can observe work, retain a bounded
             * PASSIVE poll independently of mailbox delivery so an advanced
             * Event stamp cannot strand the scheduler if that hint is lost. */
            (void)AgxwCompletionArmHardwarePoll(Adapter);
        }
        return status;
    }
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionOwnerLiveLocked(
    PAGXW_ADAPTER Adapter, UINT OwnerSlot,
    const struct ntasi_agx_queue_reservation *Reservation,
    struct ntasi_agx_publication_owner_live *Owner)
{
    const struct ntasi_agx_submission_owner_record *record;
    const struct agxw_completion_fence_owner *fence;

    if (Owner != NULL)
        RtlZeroMemory(Owner, sizeof(*Owner));
    if (Adapter == NULL || Reservation == NULL || Owner == NULL ||
        OwnerSlot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        InterlockedCompareExchange(&Adapter->CompletionPoisoned, 0, 0) != 0)
        return STATUS_INVALID_PARAMETER;
    record = &Adapter->CompletionStore.owners.records[OwnerSlot];
    fence = &Adapter->CompletionStore.fences[OwnerSlot];
    if (record->state != NTASI_AGX_SUBMISSION_OWNER_ARMED ||
        record->token != Reservation->token ||
        record->queue_id != Reservation->queue_id ||
        record->queue_generation != Reservation->queue_generation ||
        fence->token != Reservation->token ||
        fence->queue_id != Reservation->queue_id ||
        fence->queue_generation != Reservation->queue_generation ||
        fence->published || fence->notification_in_progress)
        return STATUS_INVALID_DEVICE_STATE;
    Owner->store = &Adapter->CompletionStore.owners;
    Owner->slot = OwnerSlot;
    Owner->completion_identity =
        (uintptr_t)&Adapter->CompletionStore.fences[OwnerSlot];
    return STATUS_SUCCESS;
}

static VOID AgxwCompletionNoteTerminalLatency(
    PAGXW_ADAPTER Adapter, UINT TerminalFenceId);

static BOOLEAN AgxwCompletionSynchronizedNotify(PVOID Context)
{
    PAGXW_SCHEDULER_NOTIFY_CONTEXT notify =
        (PAGXW_SCHEDULER_NOTIFY_CONTEXT)Context;
    PAGXW_ADAPTER adapter;

    if (notify == NULL || notify->Adapter == NULL)
        return FALSE;
    adapter = notify->Adapter;
    if (adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbNotifyInterrupt) ||
        adapter->DxgkInterface.DxgkCbNotifyInterrupt == NULL ||
        adapter->DxgkInterface.DeviceHandle == NULL)
        return FALSE;
    /* 178-fence: every refused fence already due moves the notion first, so
     * the preempt snapshot below carries it. It never changes the subsumed
     * test: an older terminal than a due refused fence entered before that
     * fence's predecessor, so the notion had already reached it. */
    notify->RefusedCompleted +=
        AgxwCompletionApplyRefusedFencesSynchronized(adapter);
    if (notify->TerminalFence) {
        UINT completed = (UINT)InterlockedCompareExchange(
            &adapter->LastCompletedFence, 0, 0);

        /* Firmware/Event completions and CPU-completed paging/present packets
         * arrive through independent queues. A newer terminal subsumes every
         * older fence. Reporting the older one afterwards is fatal:
         * dxgmms2 bugchecks 0x119/1 DRIVER_REPORTED_INVALID_FENCE_ID. This
         * callback is the single SynchronizeExecution-serialized boundary,
         * so suppress the stale terminal here, not in either producer. */
        if (!AgxwFenceIdIsNewer(notify->TerminalFenceId, completed)) {
            notify->Subsumed = TRUE;
            notify->Notified = TRUE;
            return TRUE;
        }
        /* 178-fence (F25): the DDI refused this fence, and the OS counts it
         * itself, so a terminal left behind by a failed exit is never sent.
         * A refused fence that already counted fails the test above; one
         * still waiting for its predecessor is in a slot. Answered as
         * subsumed, so its producer retires it; the fence counts in order. */
        if (AgxwCompletionRefusedFencePending(
                adapter, notify->TerminalFenceId)) {
            (void)InterlockedIncrement(&adapter->RefusedFenceLateSilenced);
            notify->RefusedSilenced = TRUE;
            notify->Subsumed = TRUE;
            notify->Notified = TRUE;
            return TRUE;
        }
    }
    if (notify->PreemptFence) {
        /* LastCompletedFenceId and PREEMPTED must be one scheduler-visible
         * snapshot.  Sampling before SynchronizeExecution lets a concurrent
         * completion advance LastCompletedFence while the preempt payload
         * still reports the older value. */
        notify->Data.DmaPreempted.LastCompletedFenceId =
            (UINT)InterlockedCompareExchange(
                &adapter->LastCompletedFence, 0, 0);
    }
    adapter->DxgkInterface.DxgkCbNotifyInterrupt(
        adapter->DxgkInterface.DeviceHandle, &notify->Data);
    if (notify->TerminalFence) {
        AgxwCompletionNoteTerminalLatency(adapter, notify->TerminalFenceId);
        (void)InterlockedExchange(
            &adapter->LastCompletedFence, (LONG)notify->TerminalFenceId);
        /* 178-fence: a refused fence whose predecessor this terminal was
         * counts now, in the same routine, in order after it. */
        notify->RefusedCompleted +=
            AgxwCompletionApplyRefusedFencesSynchronized(adapter);
    }
    notify->Notified = TRUE;
    return TRUE;
}

/* Close the submit -> terminal-completion interval opened on the submit DDI's
 * successful return. Called once per terminal fence, immediately after
 * dxgkrnl has been told, so the sample covers exactly what a producer blocked
 * on this fence had to wait for.
 *
 * The stamp ring is validated on the fence, not merely indexed by it: a slot
 * whose recorded fence does not match this one is a wrap or a reuse and is
 * counted as unmatched rather than differenced against the wrong start. The
 * slot is retired by clearing the fence first, so a concurrent stamp for a new
 * fence can only be missed, never mis-paired. */
static VOID AgxwCompletionNoteTerminalLatency(
    PAGXW_ADAPTER Adapter, UINT TerminalFenceId)
{
    ULONG slot;
    LONG64 started;
    LONG64 now;

    if (Adapter == NULL || !AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    slot = (ULONG)TerminalFenceId & (AGXW_SUBMIT_LATENCY_SLOTS - 1u);
    if (InterlockedCompareExchange(
            &Adapter->SubmitLatencyStampFence[slot],
            0, (LONG)TerminalFenceId) != (LONG)TerminalFenceId) {
        (void)InterlockedIncrement64(&Adapter->SubmitToCompletionUnmatched);
        return;
    }
    started = InterlockedExchange64(
        &Adapter->SubmitLatencyStampQpc[slot], 0);
    if (started == 0) {
        (void)InterlockedIncrement64(&Adapter->SubmitToCompletionUnmatched);
        return;
    }
    now = KeQueryPerformanceCounter(NULL).QuadPart;
    if (now < started) {
        (void)InterlockedIncrement64(&Adapter->SubmitToCompletionUnmatched);
        return;
    }
    (void)InterlockedExchangeAdd64(
        &Adapter->SubmitToCompletionTicks, now - started);
    (void)InterlockedIncrement64(&Adapter->SubmitToCompletionCount);
    for (;;) {
        LONG64 previous = InterlockedCompareExchange64(
            &Adapter->SubmitToCompletionMaxTicks, 0, 0);

        if (previous >= (now - started) ||
            InterlockedCompareExchange64(
                &Adapter->SubmitToCompletionMaxTicks,
                now - started, previous) == previous)
            break;
    }
}

/* *Subsumed (optional): the terminal was not newer than LastCompletedFence
 * inside the synchronized boundary, so DxgkCbNotifyInterrupt was not called. */
static NTSTATUS AgxwCompletionSynchronize(
    PAGXW_ADAPTER Adapter, DXGKARGCB_NOTIFY_INTERRUPT_DATA *Data,
    PBOOLEAN Subsumed)
{
    AGXW_SCHEDULER_NOTIFY_CONTEXT notify;
    BOOLEAN callback_result = FALSE;
    NTSTATUS status;

    if (Subsumed != NULL)
        *Subsumed = FALSE;
    if (Adapter == NULL || Data == NULL ||
        Adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbSynchronizeExecution) ||
        Adapter->DxgkInterface.DxgkCbSynchronizeExecution == NULL ||
        Adapter->DxgkInterface.DeviceHandle == NULL)
        return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(&notify, sizeof(notify));
    notify.Adapter = Adapter;
    notify.Data = *Data;
    if (Data->InterruptType == DXGK_INTERRUPT_DMA_COMPLETED) {
        notify.TerminalFence = TRUE;
        notify.TerminalFenceId = Data->DmaCompleted.SubmissionFenceId;
    } else if (Data->InterruptType == DXGK_INTERRUPT_DMA_PAGE_FAULTED) {
        notify.TerminalFence = TRUE;
        notify.TerminalFenceId = Data->DmaPageFaulted.FaultedFenceId;
    } else if (Data->InterruptType == DXGK_INTERRUPT_DMA_PREEMPTED) {
        notify.PreemptFence = TRUE;
    }
    status = AgxwSynchronizeDxgkInterrupt(
        Adapter, AgxwCompletionSynchronizedNotify, &notify, AGXW_SYNC_DEFAULT_MSG,
        &callback_result);
    AgxwCompletionJournalRefusedCompleted(Adapter, notify.RefusedCompleted);
    if (notify.RefusedSilenced)
        AgxwCompletionJournalRefusedSilenced(Adapter, notify.TerminalFenceId);
    if (!NT_SUCCESS(status))
        return status;
    if (!callback_result || !notify.Notified)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    if (Subsumed != NULL)
        *Subsumed = notify.Subsumed;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwSynchronizeDxgkInterrupt(
    PAGXW_ADAPTER Adapter,
    PKSYNCHRONIZE_ROUTINE SynchronizeRoutine,
    PVOID Context,
    ULONG MessageNumber,
    PBOOLEAN ReturnValue)
{
    NTSTATUS status;

    if (ReturnValue != NULL)
        *ReturnValue = FALSE;
    if (Adapter == NULL || SynchronizeRoutine == NULL ||
        ReturnValue == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbSynchronizeExecution) ||
        Adapter->DxgkInterface.DxgkCbSynchronizeExecution == NULL ||
        Adapter->DxgkInterface.DeviceHandle == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    /* Never wait outside dxgkrnl's interrupt-synchronization boundary.
     *
     * A blocking driver mutex here creates an AB/BA inversion: a dxgkrnl
     * worker can reach us while already owning a scheduler/interrupt lock and
     * wait for another system worker that owns our mutex and is itself trying
     * to enter DxgkCbSynchronizeExecution.  Live 0.1.632 ended exactly that
     * way: VidSchiWorkerThreadTimerCallback spun for twenty seconds and
     * bugchecked 0x133 while the completion worker was active.
     *
     * The three callers are retryable/coalesced PASSIVE producers.  Admit at
     * most one with the try form of the same fast mutex used by 0.1.631:
     * completion retains the uncommitted terminal and its 2-ms poll retries
     * it, VSync may coalesce one tick, and RTKit mailbox polling returns EMPTY
     * and polls again.
     *
     * Do not replace this with a bare interlocked owner.  A successful fast-
     * mutex acquisition raises the caller to APC_LEVEL and release restores
     * PASSIVE_LEVEL.  Removing that envelope in 0.1.633 immediately restored
     * ATTEMPTED_SWITCH_FROM_DPC (0xB8) after 32.98 seconds, while 0.1.631 had
     * live-proved the same synchronize/queue sequence with the envelope.  The
     * try operation preserves it without the AB/BA wait. */
    if (!ExTryToAcquireFastMutex(
            &Adapter->DxgkInterruptSynchronizeMutex))
        return STATUS_DEVICE_BUSY;
    if (InterlockedCompareExchange(
            &Adapter->DxgkInterruptSynchronizeOwner, 1, 0) != 0) {
        ExReleaseFastMutex(&Adapter->DxgkInterruptSynchronizeMutex);
        return STATUS_DEVICE_BUSY;
    }
    if (Adapter->Started && Adapter->J813InterruptCount >= 2u &&
        InterlockedCompareExchange(&Adapter->J813SyncProbed, 1, 0) == 0) {
        AgxwG17ProbeSyncMessageLocked(Adapter);
    }
    if (MessageNumber == AGXW_SYNC_DEFAULT_MSG) {
        MessageNumber = (Adapter->J813InterruptCount >= 2u)
                            ? Adapter->J813SyncMessageNumber
                            : 0u;
    }
    AgxwG17DiagNoteSync(1u);
    status = Adapter->DxgkInterface.DxgkCbSynchronizeExecution(
        Adapter->DxgkInterface.DeviceHandle, SynchronizeRoutine, Context,
        MessageNumber, ReturnValue);
    AgxwG17DiagNoteSync(0u);
    (void)InterlockedExchange(
        &Adapter->DxgkInterruptSynchronizeOwner, 0);
    ExReleaseFastMutex(&Adapter->DxgkInterruptSynchronizeMutex);
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionNotifyScheduler(
    PAGXW_ADAPTER Adapter,
    const struct agxw_completion_notification *Notification)
{
    return AgxwCompletionNotifySchedulerEx(Adapter, Notification, NULL);
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionNotifySchedulerEx(
    PAGXW_ADAPTER Adapter,
    const struct agxw_completion_notification *Notification,
    PBOOLEAN Subsumed)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA data;

    if (Subsumed != NULL)
        *Subsumed = FALSE;
    if (Adapter == NULL || Notification == NULL ||
        Notification->token == 0u ||
        (!Notification->succeeded &&
         Notification->fault == NTASI_AGX_QUEUE_FAULT_NONE))
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&data, sizeof(data));
    if (Notification->succeeded) {
        data.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        data.DmaCompleted.SubmissionFenceId =
            Notification->submission_fence_id;
        data.DmaCompleted.NodeOrdinal = 0u;
        data.DmaCompleted.EngineOrdinal = 0u;
    } else {
        AgxwCompletionBuildPageFault(
            &data, Notification->submission_fence_id,
            Notification->fault, Notification->context_fault ? TRUE : FALSE,
            (UINT64)Notification->fault_va);
    }
    {
        NTSTATUS status;

        (void)InterlockedIncrement(&Adapter->CompletionNotifyCount);
        /* Reporting DXGK_INTERRUPT_DMA_FAULTED obliges dxgkrnl to TDR the
         * adapter.  The succeeded/fault fields below are last-wins, so a fault
         * reported early is invisible by the time the blob is persisted --
         * count them, and freeze the first one's identity. */
        if (!Notification->succeeded) {
            if (InterlockedIncrement(&Adapter->CompletionFaultReports) == 1) {
                (void)InterlockedExchange(
                    &Adapter->CompletionFirstFaultFence,
                    (LONG)Notification->submission_fence_id);
                (void)InterlockedExchange(
                    &Adapter->CompletionFirstFaultReason,
                    (LONG)Notification->fault);
            }
        }
        (void)InterlockedExchange(
            &Adapter->CompletionNotifySucceeded,
            Notification->succeeded ? 1 : 0);
        (void)InterlockedExchange(
            &Adapter->CompletionNotifyFault, (LONG)Notification->fault);
        (void)InterlockedExchange(
            &Adapter->CompletionNotifyFence,
            (LONG)Notification->submission_fence_id);
        (void)InterlockedExchange(
            &Adapter->CompletionNotifyInterruptType,
            (LONG)data.InterruptType);
        (void)InterlockedExchange(
            &Adapter->CompletionNotifyPageFaultFlags,
            Notification->succeeded ? 0 :
                (LONG)data.DmaPageFaulted.PageFaultFlags);
        (void)InterlockedExchange(
            &Adapter->CompletionNotifyStatus, (LONG)STATUS_PENDING);
        status = AgxwCompletionSynchronize(Adapter, &data, Subsumed);
        (void)InterlockedExchange(
            &Adapter->CompletionNotifyStatus, (LONG)status);

        return status;
    }
}

static BOOLEAN AgxwCompletionArmDeferredWithDelay(
    PAGXW_ADAPTER Adapter, BOOLEAN AllowStopping, LONGLONG Delay100ns);
static BOOLEAN AgxwCompletionArmDeferredInternal(
    PAGXW_ADAPTER Adapter, BOOLEAN AllowStopping);
static BOOLEAN AgxwCompletionArmDeferred(PAGXW_ADAPTER Adapter);
static BOOLEAN AgxwLegacyDrainAcquireOrWake(PAGXW_ADAPTER Adapter);
static VOID AgxwLegacyDrainRelease(PAGXW_ADAPTER Adapter);
static BOOLEAN AgxwPreemptDrainAcquireOrWake(PAGXW_ADAPTER Adapter);
static VOID AgxwPreemptDrainRelease(PAGXW_ADAPTER Adapter);

/* 178-fence: the submit DDIs' side (FAILURE-MODES-178-fence.md). */
_Use_decl_annotations_
LONG64 AgxwCompletionNoteSubmitFence(
    PAGXW_ADAPTER Adapter, UINT SubmissionFenceId)
{
    LONG64 prior;

    if (Adapter == NULL)
        return 0;
    for (;;) {
        prior = InterlockedCompareExchange64(
            &Adapter->SubmitNewestFence, 0, 0);
        /* Never moves back. A resubmitted or out-of-order fence keeps the
         * newest as its predecessor: late, never early. */
        if ((prior & AGXW_SUBMIT_FENCE_VALID) != 0 &&
            !AgxwFenceIdIsNewer(SubmissionFenceId, (UINT)prior))
            return prior;
        if (InterlockedCompareExchange64(
                &Adapter->SubmitNewestFence,
                AGXW_SUBMIT_FENCE_VALID | (LONG64)SubmissionFenceId,
                prior) == prior)
            return prior;
    }
}

/* Boot 2, F1 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md
 * R1-R8): a fence older than the newest that entered either submit DDI before
 * it reached us out of fence order: two submit DDIs of one node at once, or a
 * first entry after a newer fence. A refused newer fence waits only for the
 * fences that entered before it (its predecessor), so accepting this one
 * would let that fence count, and QueryCurrentFence pass it, while it runs.
 * The compare-exchange in AgxwCompletionNoteSubmitFence orders every entry,
 * so refusing these keeps every accepted fence the newest at its entry, and
 * at or below the predecessor of every later refused fence. A flagged
 * resubmission (after DMA_PREEMPTED, with its old ID) entered before and is
 * not one. Counted and journalled here; the virtual DDI refuses it before
 * anything runs; the legacy DDI cannot refuse and only counts. */
_Use_decl_annotations_
BOOLEAN AgxwCompletionSubmitOutOfOrder(
    PAGXW_ADAPTER Adapter, UINT SubmissionFenceId, LONG64 Newest, BOOLEAN Resubmission)
{
    ULONG count;

    if (Adapter == NULL || Resubmission || (Newest & AGXW_SUBMIT_FENCE_VALID) == 0 ||
        !AgxwFenceIdIsNewer((UINT)Newest, SubmissionFenceId))
        return FALSE;
    count = (ULONG)InterlockedIncrement(&Adapter->SubmitOutOfOrder);
    if (AgxwRefusedFenceJournalDue(count - 1u, count))
        AgxwG17RenderJournal(
            Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_FENCE_REFUSED,
            AGXW_REFUSED_FENCE_JOURNAL_OUT_OF_ORDER, count,
            ((ULONGLONG)(UINT)Newest << 32) | SubmissionFenceId);
    return TRUE;
}

_Use_decl_annotations_
VOID AgxwCompletionRefuseFence(
    PAGXW_ADAPTER Adapter, UINT SubmissionFenceId, LONG64 Predecessor)
{
    LONG status = AGXW_REFUSED_FENCE_JOURNAL_REPEATED;
    LONG64 slot;
    UINT completed;
    UINT predecessor;
    ULONG count;
    ULONG seen;
    ULONG i;

    if (Adapter == NULL)
        return;
    seen = (ULONG)InterlockedIncrement(&Adapter->RefusedFenceSeen);
    completed = (UINT)InterlockedCompareExchange(
        &Adapter->LastCompletedFence, 0, 0);
    /* No fence entered before it: it waits for nothing but the notion. */
    predecessor = (Predecessor & AGXW_SUBMIT_FENCE_VALID) != 0
                      ? (UINT)Predecessor
                      : completed;
    slot = (LONG64)(((ULONG64)SubmissionFenceId << 32) |
                    (UINT)(SubmissionFenceId - predecessor));
    /* At or below the notion, or its own predecessor (a resubmission):
     * already counted, never twice. */
    if (AgxwFenceIdIsNewer(SubmissionFenceId, completed) &&
        SubmissionFenceId != predecessor) {
        status = AGXW_REFUSED_FENCE_JOURNAL_QUEUED;
        for (i = 0u; i < AGXW_REFUSED_FENCE_SLOTS; i++) {
            UINT fence;
            UINT waits;

            if (AgxwRefusedFenceSlotDecode(
                    InterlockedCompareExchange64(
                        &Adapter->RefusedFences[i], 0, 0),
                    &fence, &waits) &&
                fence == SubmissionFenceId)
                status = AGXW_REFUSED_FENCE_JOURNAL_REPEATED;
        }
        if (status == AGXW_REFUSED_FENCE_JOURNAL_QUEUED) {
            status = AGXW_REFUSED_FENCE_JOURNAL_OVERFLOW;
            for (i = 0u; i < AGXW_REFUSED_FENCE_SLOTS; i++) {
                if (InterlockedCompareExchange64(
                        &Adapter->RefusedFences[i], slot, 0) == 0) {
                    status = AGXW_REFUSED_FENCE_JOURNAL_QUEUED;
                    break;
                }
            }
        }
    }
    count = status == AGXW_REFUSED_FENCE_JOURNAL_REPEATED
                ? (ULONG)InterlockedIncrement(&Adapter->RefusedFenceRepeated)
            : status == AGXW_REFUSED_FENCE_JOURNAL_OVERFLOW
                ? (ULONG)InterlockedIncrement(&Adapter->RefusedFenceOverflow)
                : seen;
    if (AgxwRefusedFenceJournalDue(count - 1u, count))
        AgxwG17RenderJournal(
            Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_FENCE_REFUSED,
            status, seen,
            ((ULONGLONG)predecessor << 32) | SubmissionFenceId);
    /* Never from a submit DDI into dxgkrnl: the deferred worker moves the
     * notion inside the synchronized boundary, and every terminal routine
     * and QueryCurrentFence does it before then. */
    if (status == AGXW_REFUSED_FENCE_JOURNAL_QUEUED)
        (void)AgxwCompletionArmDeferred(Adapter);
}

static BOOLEAN AgxwCompletionSynchronizedRefused(PVOID Context)
{
    PAGXW_REFUSED_FENCE_DRAIN_CONTEXT drain =
        (PAGXW_REFUSED_FENCE_DRAIN_CONTEXT)Context;

    if (drain == NULL || drain->Adapter == NULL)
        return FALSE;
    drain->Completed =
        AgxwCompletionApplyRefusedFencesSynchronized(drain->Adapter);
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionDrainRefusedFences(PAGXW_ADAPTER Adapter)
{
    AGXW_REFUSED_FENCE_DRAIN_CONTEXT drain;
    BOOLEAN callback_result = FALSE;
    NTSTATUS status;

    if (Adapter == NULL || !AgxwCompletionRefusedFencesDue(Adapter))
        return FALSE;
    RtlZeroMemory(&drain, sizeof(drain));
    drain.Adapter = Adapter;
    status = AgxwSynchronizeDxgkInterrupt(
        Adapter, AgxwCompletionSynchronizedRefused, &drain, AGXW_SYNC_DEFAULT_MSG,
        &callback_result);
    AgxwCompletionJournalRefusedCompleted(Adapter, drain.Completed);
    if (NT_SUCCESS(status) && callback_result)
        return FALSE;
    /* Only a busy try-lock is retried: another producer is inside the
     * boundary now. A boundary that cannot be used (no interface, not
     * PASSIVE) is not re-armed; QueryCurrentFence still answers the fence. */
    if (status == STATUS_DEVICE_BUSY)
        (void)AgxwCompletionArmDeferred(Adapter);
    return TRUE;
}

static VOID AgxwCompletionSchedulerDpcRetry(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2);

static BOOLEAN AgxwCompletionQueueDpcInternal(
    PAGXW_ADAPTER Adapter, BOOLEAN PublishRequest, BOOLEAN PublishNotify,
    BOOLEAN BindPreempt)
{
    BOOLEAN queued;
    LONG request_generation = 0;

    if (Adapter == NULL ||
        Adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbQueueDpc) ||
        Adapter->DxgkInterface.DxgkCbQueueDpc == NULL ||
        Adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbNotifyDpc) ||
        Adapter->DxgkInterface.DxgkCbNotifyDpc == NULL ||
        Adapter->DxgkInterface.DeviceHandle == NULL)
        return FALSE;

    /* Publish the request before looking at the active owner.  A producer
     * that races the callback's final handoff therefore has exactly two safe
     * outcomes: the active callback observes a newer generation and reruns,
     * or the producer queues the next callback after Active becomes zero. */
    if (PublishRequest) {
        (void)InterlockedIncrement(&Adapter->SchedulerDpcRequestCount);
        /* Publish the dxgkrnl obligation before the callback generation.  A
         * DPC which observes the new callback request must also observe its
         * matching NotifyDpc demand; a DPC which misses it is forced to rerun
         * when the request generation advances below. */
        if (PublishNotify) {
            (void)InterlockedIncrement(
                &Adapter->SchedulerNotifyRequestGeneration);
            KeMemoryBarrier();
        }
        request_generation = InterlockedIncrement(
            &Adapter->SchedulerDpcRequestGeneration);
        /* Only the call made by the owner after PREEMPTED publication may
         * bind this generation.  A normal producer can enter before the
         * notification, stall after incrementing the generation, and resume
         * later; letting it bind would permit an older NotifyDpc to reopen
         * admission. */
        if (agxw_preempt_dpc_bind_allowed(
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->PreemptTransactionState, 0, 0),
                BindPreempt ? true : false)) {
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionDpcTarget,
                request_generation);
            KeMemoryBarrier();
            if (InterlockedCompareExchange(
                    &Adapter->PreemptTransactionState,
                    AGXW_PREEMPT_TRANSACTION_WAIT_DPC,
                    AGXW_PREEMPT_TRANSACTION_NEEDS_DPC) ==
                AGXW_PREEMPT_TRANSACTION_NEEDS_DPC) {
                (void)InterlockedIncrement(
                    &Adapter->PreemptTransactionDpcBindCount);
            } else {
                (void)InterlockedIncrement(
                    &Adapter->PreemptTransactionInvariantFailures);
                (void)InterlockedExchange(
                    &Adapter->CompletionPoisoned, 1);
            }
        } else if (BindPreempt) {
            (void)InterlockedIncrement(
                &Adapter->PreemptTransactionInvariantFailures);
            (void)InterlockedExchange(
                &Adapter->CompletionPoisoned, 1);
        }
        KeMemoryBarrier();
        if (BindPreempt)
            AgxwCompletionWakePreemptDpcAck(Adapter);
    }
    if (InterlockedCompareExchange(
            &Adapter->SchedulerDpcActive, 0, 0) != 0) {
        if (PublishRequest)
            (void)InterlockedIncrement(
                &Adapter->SchedulerDpcCoalescedCount);
        return TRUE;
    }

    (void)InterlockedIncrement(&Adapter->SchedulerDpcQueueAttemptCount);
    /* First requester of an idle DPC owns the stamp; AgxwDpcRoutine consumes
     * it.  Only the first matters: later requests coalesce onto the same
     * dispatch and would understate the wake this one is waiting out. */
    if (InterlockedCompareExchange64(
            &Adapter->DisplayDpcRequestQpc, 0, 0) == 0) {
        (void)InterlockedCompareExchange64(
            &Adapter->DisplayDpcRequestQpc, AgxwQpcAnyIrql(), 0);
    }
    queued = Adapter->DxgkInterface.DxgkCbQueueDpc(
        Adapter->DxgkInterface.DeviceHandle);
    if (queued) {
        (void)InterlockedIncrement(&Adapter->SchedulerDpcQueueSuccessCount);
    } else {
        (void)InterlockedIncrement(&Adapter->SchedulerDpcQueueFalseCount);
        /* FALSE normally means the per-adapter DPC was already queued.  The
         * generation loop consumes that case.  Also arm the scheduler timer
         * as a bounded fallback for the callback-tail window where dxgkrnl
         * still rejects a requeue after Active was released. */
        if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            /* Residual scheduler generations must remain retryable while a
             * pre-retained StopDevice is waiting for req==ack. Use a 100 us
             * high-resolution timer to exit the callback-tail window fast. */
            (void)AgxwCompletionArmDeferredWithDelay(
                Adapter, TRUE, AGXW_SCHEDULER_DPC_RETRY_DELAY_100NS);
        } else {
            (void)InterlockedIncrement(
                &Adapter->SchedulerDpcRetryAttemptCount);
            if (KeInsertQueueDpc(
                    &Adapter->SchedulerDpcRetryDpc, NULL, NULL)) {
                (void)InterlockedIncrement(
                    &Adapter->SchedulerDpcRetryQueuedCount);
            } else {
                (void)InterlockedIncrement(
                    &Adapter->SchedulerDpcRetryCoalescedCount);
            }
        }
    }
    return queued;
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionQueueDpc(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionQueueDpcInternal(Adapter, TRUE, TRUE, FALSE);
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionQueueServiceDpc(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionQueueDpcInternal(Adapter, TRUE, FALSE, FALSE);
}

static BOOLEAN AgxwCompletionQueuePreemptDpc(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionQueueDpcInternal(Adapter, TRUE, TRUE, TRUE);
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionRetryDpc(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionQueueDpcInternal(Adapter, FALSE, FALSE, FALSE);
}

static VOID AgxwCompletionSchedulerDpcRetry(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)DeferredContext;

    AGXW_UNUSED(Dpc);
    AGXW_UNUSED(SystemArgument1);
    AGXW_UNUSED(SystemArgument2);
    if (adapter == NULL)
        return;
    (void)InterlockedIncrement(&adapter->SchedulerDpcRetryFireCount);
    if (InterlockedCompareExchange(
            &adapter->SchedulerDpcRequestGeneration, 0, 0) ==
        InterlockedCompareExchange(
            &adapter->SchedulerDpcAckGeneration, 0, 0))
        return;
    /* The ISR already published the generation.  Retrying the raw queue must
     * not create another request which no NotifyInterrupt corresponds to. */
    (void)AgxwCompletionRetryDpc(adapter);
}

static VOID AgxwCompletionDeferredTimer(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2);

static VOID AgxwCompletionHardwarePollTimer(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2);

static BOOLEAN AgxwCompletionArmDeferredWithDelay(
    PAGXW_ADAPTER Adapter, BOOLEAN AllowStopping, LONGLONG Delay100ns)
{
    LARGE_INTEGER due;
    PEX_TIMER ex_timer;

    /* This timer also completes CPU-virtual paging packets.  Those packets
     * remain legal after a verified TDR stop, when firmware I/O is quiesced and
     * the ASC is physically stopped.  StopDevice, not mailbox state, is the
     * lifetime boundary for this scheduler-only timer. */
    if (Adapter == NULL || (Adapter->Stopping && !AllowStopping))
        return FALSE;
    /* StopDevice tears the GPU half down before the display half.  A DCP ISR
     * can therefore publish one final scheduler generation while the outer
     * adapter is already retained-stopped.  Keep only that display-owned DPC
     * retry alive until AppleDisplayStopAsyncConsumers drains its queued bit;
     * hardware polling remains forbidden by its separate lifetime gates. */
    if ((Adapter->PnpRetainedStop || !Adapter->Started) &&
        (!AllowStopping || !Adapter->DisplayStarted))
        return FALSE;
    if (InterlockedCompareExchange(
            &Adapter->SchedulerCompletionTimerArmed, 1, 0) != 0)
        return TRUE;
    ex_timer = Adapter->SchedulerCompletionExTimer;
    if (ex_timer != NULL) {
        (void)ExSetTimer(ex_timer, -Delay100ns, 0, NULL);
    } else {
        due.QuadPart = -Delay100ns;
        (void)KeSetTimer(
            &Adapter->SchedulerCompletionTimer, due,
            &Adapter->SchedulerCompletionTimerDpc);
    }
    return TRUE;
}

static BOOLEAN AgxwCompletionArmDeferredInternal(
    PAGXW_ADAPTER Adapter, BOOLEAN AllowStopping)
{
    return AgxwCompletionArmDeferredWithDelay(
        Adapter, AllowStopping, AGXW_SCHEDULER_COMPLETION_DELAY_100NS);
}

static BOOLEAN AgxwCompletionArmDeferred(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionArmDeferredInternal(Adapter, FALSE);
}

static VOID AgxwCompletionWakePreemptIfPending(PAGXW_ADAPTER Adapter)
{
    if (Adapter != NULL && InterlockedCompareExchange(
            &Adapter->PreemptNotificationWakePending, 0, 0) != 0 &&
        AgxwPreemptDrainAcquireOrWake(Adapter)) {
        (void)AgxwCompletionArmDeferred(Adapter);
        AgxwPreemptDrainRelease(Adapter);
    }
}

_Use_decl_annotations_
LONG AgxwCompletionPublicationRelease(PAGXW_ADAPTER Adapter)
{
    LONG remaining;

    if (Adapter == NULL)
        return -1;
    remaining = InterlockedDecrement(
        &Adapter->SubmissionPublicationInFlight);
    if (remaining == 0)
        AgxwCompletionWakePreemptIfPending(Adapter);
    return remaining;
}

static BOOLEAN AgxwCompletionThreadRunning(PAGXW_ADAPTER Adapter)
{
    PAGXW_COMPLETION_THREAD_STATE thread_state;

    if (Adapter == NULL)
        return FALSE;
    thread_state = (PAGXW_COMPLETION_THREAD_STATE)Adapter->CompletionThread;
    return thread_state != NULL &&
           InterlockedCompareExchange(&thread_state->Running, 0, 0) != 0;
}

static BOOLEAN AgxwCompletionArmHardwarePollInternal(
    PAGXW_ADAPTER Adapter, BOOLEAN AllowStopping, BOOLEAN ForceFast,
    BOOLEAN WatchdogOnly)
{
    LARGE_INTEGER due;
    PEX_TIMER ex_timer;
    LONGLONG delay100ns = AGXW_HARDWARE_COMPLETION_POLL_DELAY_100NS;
    LONG poll_tier = 1;

    if (Adapter == NULL || (Adapter->Stopping && !AllowStopping) ||
        Adapter->PnpRetainedStop ||
        !Adapter->Started ||
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) != 0 ||
        (InterlockedCompareExchange(
             &Adapter->MailboxWorkQueued, 0, 0) &
         AGXW_MAILBOX_WORK_CLOSED) != 0 ||
        !AgxwCompletionHasHardwareOrFenceWork(Adapter))
        return FALSE;
    if (AgxwUsesAgx3Backend(Adapter)) {
        if ((AgxwG17RenderIsPowerSuspended(Adapter) ||
             AgxwG17RenderIsDisplayOff(Adapter)) &&
            !AgxwG17RenderFencesOutstanding(Adapter))
            return FALSE;
        if (AgxwG17IrqActive(Adapter)) {
            BOOLEAN need_timer_fast =
                !WatchdogOnly &&
                (ForceFast || AgxwG17RenderNeedsTimerFastPoll(Adapter) ||
                 (AgxwG17RenderNeedsFastPoll(Adapter) &&
                  !(AgxwCompletionThreadRunning(Adapter) &&
                    AgxwG17RenderHasTaWatch(Adapter))));
            if (need_timer_fast) {
                delay100ns = AGXW_G17_HARDWARE_POLL_BUSY_100NS;
                poll_tier = 2;
            } else {
                /* When G17 IRQs are active and no no-IRQ phase/retry is pending,
                 * keep the 250 ms watchdog tier instead of promoting to 50 ms on
                 * every submit (eliminates ExSetTimer churn on idle/active desktop). */
                delay100ns = AGXW_G17_HARDWARE_POLL_IRQ_WATCHDOG_100NS;
                poll_tier = 0;
            }
        } else if (AgxwG17RenderFencesOutstanding(Adapter)) {
            delay100ns = AGXW_G17_HARDWARE_POLL_BUSY_100NS;
            poll_tier = 2;
        } else {
            delay100ns = AGXW_G17_HARDWARE_POLL_IDLE_100NS;
            poll_tier = 0;
        }
    }
    if (InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollTimerArmed, 1, 0) != 0) {
        /* If already armed at a slower tier (e.g. 25 ms idle or 1 ms active)
         * and higher-urgency work arrived (1 ms active or 100 us fast),
         * atomically raise the tier and shorten the pending timer now. */
        LONG current_tier = InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollFastArmed, 0, 0);
        for (;;) {
            LONG prior;
            if (poll_tier <= current_tier)
                return TRUE;
            prior = InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollFastArmed, poll_tier,
                current_tier);
            if (prior == current_tier)
                break;
            current_tier = prior;
        }
    } else {
        (void)InterlockedExchange(
            &Adapter->HardwareCompletionPollFastArmed, poll_tier);
    }
    (void)InterlockedIncrement(&Adapter->HardwareCompletionPollArmCount);
    ex_timer = Adapter->HardwareCompletionPollExTimer;
    if (ex_timer != NULL) {
        (void)ExSetTimer(ex_timer, -delay100ns, 0, NULL);
    } else {
        due.QuadPart = -delay100ns;
        (void)KeSetTimer(
            &Adapter->HardwareCompletionPollTimer, due,
            &Adapter->HardwareCompletionPollTimerDpc);
    }
    return TRUE;
}

static BOOLEAN AgxwCompletionArmHardwarePoll(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionArmHardwarePollInternal(Adapter, FALSE, FALSE, FALSE);
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionArmMailboxRetry(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionArmHardwarePoll(Adapter);
}

/* G17 render: arm the completion timer (watchdog or fast-poll) after a submit or timeout. */
_Use_decl_annotations_
BOOLEAN AgxwCompletionArmPoll(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionArmHardwarePoll(Adapter);
}

/* Wave 4: force-arm the 250 us high-res fast timer (e.g., when a retired head
 * fence still hits STATUS_DEVICE_BUSY after retries, so it never falls back
 * onto the 4 ms watchdog). */
_Use_decl_annotations_
BOOLEAN AgxwCompletionArmFastPoll(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionArmHardwarePollInternal(Adapter, FALSE, TRUE, FALSE);
}

/* Cancel the completion watchdog/fast-poll timer while the GPU is power-suspended
 * and idle so Modern Standby / S0ix does not wake a core every 250 ms. */
_Use_decl_annotations_
VOID AgxwCompletionPausePollForSuspend(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    if (Adapter->HardwareCompletionPollExTimer != NULL)
        (void)ExCancelTimer(Adapter->HardwareCompletionPollExTimer, NULL);
    (void)KeCancelTimer(&Adapter->HardwareCompletionPollTimer);
    (void)InterlockedExchange(&Adapter->HardwareCompletionPollFastArmed, 0);
    (void)InterlockedExchange(&Adapter->HardwareCompletionPollTimerArmed, 0);
}

/* 0.45.0.0 Pillar 1: wake the PASSIVE completion worker directly from G17 IRQ DPC. */
_Use_decl_annotations_
BOOLEAN AgxwCompletionWakeFromG17Irq(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionQueueHardwarePollWorker(Adapter);
}

static VOID AgxwCompletionG17WakeDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    PAGXW_COMPLETION_THREAD_STATE thread_state =
        (PAGXW_COMPLETION_THREAD_STATE)DeferredContext;
    PAGXW_ADAPTER adapter;

    AGXW_UNUSED(Dpc);
    AGXW_UNUSED(SystemArgument1);
    AGXW_UNUSED(SystemArgument2);
    if (thread_state == NULL)
        return;
    adapter = thread_state->Adapter;
    if (adapter == NULL || adapter->Stopping || adapter->PnpRetainedStop ||
        !adapter->Started)
        return;
    if (AgxwUsesAgx3Backend(adapter) && AgxwG17IrqRingHasPending(adapter)) {
        AgxwG17RenderNotifyIrqProgress(adapter);
        (void)AgxwCompletionWakeFromG17Irq(adapter);
    }
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionIsCurrentWorker(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return FALSE;
    return InterlockedCompareExchangePointer(
               &Adapter->HardwareCompletionPollOwnerThread, NULL, NULL) ==
           (PVOID)KeGetCurrentThread();
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionQueueG17IrqDpc(PAGXW_ADAPTER Adapter)
{
    PAGXW_COMPLETION_THREAD_STATE thread_state;

    if (Adapter == NULL)
        return FALSE;
    thread_state = (PAGXW_COMPLETION_THREAD_STATE)Adapter->CompletionThread;
    if (thread_state == NULL ||
        InterlockedCompareExchange(&thread_state->Running, 0, 0) == 0)
        return FALSE;
    (void)KeInsertQueueDpc(&thread_state->WakeDpc, NULL, NULL);
    return TRUE;
}

_Use_decl_annotations_
LONG AgxwCompletionThreadWakeCount(PAGXW_ADAPTER Adapter)
{
    PAGXW_COMPLETION_THREAD_STATE thread_state;

    if (Adapter == NULL)
        return 0;
    thread_state = (PAGXW_COMPLETION_THREAD_STATE)Adapter->CompletionThread;
    return thread_state != NULL
               ? InterlockedCompareExchange(&thread_state->WakeSignals, 0, 0)
               : 0;
}

static BOOLEAN AgxwCompletionPollWorkOutstanding(PAGXW_ADAPTER Adapter)
{
    LONG transaction_state;
    ULONG legacy_count;
    ULONG preempt_count;

    if (Adapter == NULL || Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->Started)
        return FALSE;

    transaction_state = InterlockedCompareExchange(
        &Adapter->PreemptTransactionState, 0, 0);
    legacy_count = ReadULongAcquire(&Adapter->LegacySchedulerCount);
    preempt_count = ReadULongAcquire(&Adapter->PreemptNotificationCount);
    if (legacy_count != 0u ||
        (preempt_count != 0u &&
         transaction_state == AGXW_PREEMPT_TRANSACTION_DRAINING))
        return TRUE;

    /* After the exact PREEMPTED DPC, an empty held FIFO still needs one
     * PASSIVE service pass to atomically reopen the rundown.  Treat that
     * state-machine edge as work in its own right or the queue admission gate
     * can remain closed forever when no post-boundary submit raced it. */
    if (agxw_preempt_transaction_requires_passive_service(
            (uint32_t)transaction_state,
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SchedulerDpcAckGeneration, 0, 0),
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PreemptTransactionDpcTarget, 0, 0),
            AgxwSubmitPreemptAdmissionIsClosed(Adapter) ? true : false,
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PreemptHeldSubmitCount, 0, 0)))
        return TRUE;

    /* 178-fence: a due refused fence is the worker's to count; on an idle
     * adapter nothing else would queue it. */
    if (AgxwCompletionRefusedFencesDue(Adapter))
        return TRUE;

    return InterlockedCompareExchange(
               &Adapter->MailboxQuiescing, 0, 0) == 0 &&
           (InterlockedCompareExchange(
                &Adapter->AcceptedSubmissionCount, 0, 0) > 0 ||
            Adapter->ApplicationRingHead != Adapter->ApplicationRingTail ||
            InterlockedCompareExchange(
                &Adapter->FenceDependencyPendingCount, 0, 0) > 0 ||
            (AgxwUsesAgx3Backend(Adapter) &&
             (AgxwG17RenderWorkOutstanding(Adapter) ||
              AgxwG17IrqRingHasPending(Adapter))));
}

static AGXW_POLL_WORK_CLAIM AgxwCompletionClaimHardwarePollWorker(
    PAGXW_ADAPTER Adapter)
{
    LONG state;

    if (Adapter == NULL)
        return AGXW_POLL_WORK_NONE;
    (void)InterlockedIncrement(
        &Adapter->HardwareCompletionPollWorkRequestCount);
    if (!AgxwCompletionPollWorkOutstanding(Adapter))
        return AGXW_POLL_WORK_NONE;

    /* HardwareCompletionPollWorkQueued is one atomic ownership state:
     *   0 = idle, 1 = queued/running, 2 = queued/running plus one rerun.
     * A separate queued bit and follow-up bit has a lost-wake window when a
     * producer publishes follow-up after the worker consumes it but before the
     * worker clears queued.  Publishing 1 -> 2 and releasing 1 -> 0 on the
     * same word makes those operations contend instead of pass each other. */
    for (;;) {
        state = InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollWorkQueued, 0, 0);
        if (state == 0) {
            if (InterlockedCompareExchange(
                    &Adapter->HardwareCompletionPollWorkQueued, 1, 0) != 0)
                continue;
            (void)InterlockedExchange(
                &Adapter->HardwareCompletionPollWorkFollowup, 0);
            break;
        }
        if (state == 1 && InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollWorkQueued, 2, 1) != 1)
            continue;
        /* This field is now a diagnostic mirror only.  State 2 is the
         * authoritative rerun request. */
        (void)InterlockedExchange(
            &Adapter->HardwareCompletionPollWorkFollowup, 1);
        (void)InterlockedIncrement(
            &Adapter->HardwareCompletionPollWorkCoalescedCount);
        return AGXW_POLL_WORK_COALESCED;
    }
    (void)InterlockedIncrement(
        &Adapter->HardwareCompletionPollWorkEnqueueCount);
    return AgxwCompletionThreadRunning(Adapter)
               ? AGXW_POLL_WORK_SIGNAL_THREAD
               : AGXW_POLL_WORK_QUEUE_WORKITEM;
}

static VOID AgxwCompletionDispatchHardwarePollClaim(
    PAGXW_ADAPTER Adapter,
    AGXW_POLL_WORK_CLAIM Claim,
    KPRIORITY BoostIncrement)
{
    if (Adapter == NULL)
        return;
    if (Claim == AGXW_POLL_WORK_SIGNAL_THREAD) {
        PAGXW_COMPLETION_THREAD_STATE thread_state =
            (PAGXW_COMPLETION_THREAD_STATE)Adapter->CompletionThread;
        if (thread_state != NULL &&
            InterlockedCompareExchange(&thread_state->Running, 0, 0) != 0) {
            (void)InterlockedIncrement(&thread_state->WakeSignals);
            (void)KeSetEvent(
                &thread_state->WakeEvent, BoostIncrement, FALSE);
            return;
        }
        ExQueueWorkItem(
            &Adapter->HardwareCompletionPollWorkItem, CriticalWorkQueue);
        return;
    }
    if (Claim == AGXW_POLL_WORK_QUEUE_WORKITEM) {
        ExQueueWorkItem(
            &Adapter->HardwareCompletionPollWorkItem, CriticalWorkQueue);
    }
}

static BOOLEAN AgxwCompletionQueueHardwarePollWorker(
    PAGXW_ADAPTER Adapter)
{
    AGXW_POLL_WORK_CLAIM claim = AgxwCompletionClaimHardwarePollWorker(Adapter);

    if (claim == AGXW_POLL_WORK_NONE)
        return FALSE;
    AgxwCompletionDispatchHardwarePollClaim(Adapter, claim, IO_VIDEO_INCREMENT);
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionKickSchedulerWorker(PAGXW_ADAPTER Adapter)
{
    BOOLEAN queued;
    BOOLEAN armed;

    if (Adapter == NULL)
        return FALSE;
    queued = AgxwCompletionQueueHardwarePollWorker(Adapter);
    armed = AgxwCompletionArmDeferred(Adapter);
    return queued || armed;
}

_Use_decl_annotations_
VOID AgxwCompletionWakePreemptDpcAck(PAGXW_ADAPTER Adapter)
{
    LONG fence_id;
    LONG boundary_epoch;
    LONG64 now;

    if (Adapter == NULL || !agxw_preempt_transaction_can_retire(
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PreemptTransactionState, 0, 0),
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SchedulerDpcAckGeneration, 0, 0),
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PreemptTransactionDpcTarget, 0, 0)))
        return;
    fence_id = InterlockedCompareExchange(
        &Adapter->PreemptTransactionFence, 0, 0);
    boundary_epoch = InterlockedCompareExchange(
        &Adapter->PreemptTransactionEpoch, 0, 0);
    if (AgxwDiagnosticsCountersEnabled(Adapter) &&
        InterlockedCompareExchange(
            &Adapter->PreemptTimingLastFence, 0, 0) == fence_id &&
        InterlockedCompareExchange(
            &Adapter->PreemptTimingLastEpoch, 0, 0) == boundary_epoch) {
        now = KeQueryPerformanceCounter(NULL).QuadPart;
        (void)InterlockedExchange64(
            &Adapter->PreemptTimingDpcAckQpc, now);
    }
    (void)AgxwCompletionKickSchedulerWorker(Adapter);
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionResumeDeferred(PAGXW_ADAPTER Adapter)
{
    BOOLEAN scheduler_pending;
    BOOLEAN hardware_pending;
    KIRQL old_irql;

    if (Adapter == NULL || Adapter->PnpRetainedStop ||
        !Adapter->Started || InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) != 0)
        return FALSE;

    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    scheduler_pending = Adapter->LegacySchedulerCount != 0u ||
                        Adapter->PreemptNotificationCount != 0u;
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    hardware_pending = AgxwCompletionHasHardwareOrFenceWork(Adapter);
    /* StopDevice may cancel both timers and then discover that a different
     * pre-physical-stop owner cannot quiesce.  Reopen every completion source
     * before that rollback makes the adapter callable again.  New submissions
     * racing after these snapshots arm their own poll in OwnerPublish. */
    if (scheduler_pending &&
        !AgxwCompletionArmDeferredInternal(Adapter, TRUE))
        return FALSE;
    if (hardware_pending &&
        !AgxwCompletionArmHardwarePollInternal(Adapter, TRUE, FALSE, FALSE) &&
        AgxwCompletionHasHardwareOrFenceWork(Adapter))
        return FALSE;
    return TRUE;
}

static bool AgxwSchedulerWorkerDrainLegacy(
    void *Context, uint32_t *PublishedCount)
{
    PAGXW_SCHEDULER_WORKER_CONTEXT context =
        (PAGXW_SCHEDULER_WORKER_CONTEXT)Context;
    ULONG published = 0u;
    BOOLEAN pending;

    if (context == NULL || context->Adapter == NULL ||
        PublishedCount == NULL)
        return false;
    /* 178-fence: a refused fence due with nothing else in flight is counted
     * here (the refusal armed this timer). */
    (void)AgxwCompletionDrainRefusedFences(context->Adapter);
    if (ReadULongAcquire(&context->Adapter->LegacySchedulerCount) == 0u) {
        context->LegacyPublishedCount = 0u;
        context->LegacyReturned = TRUE;
        (void)InterlockedExchange(
            &context->Adapter->SchedulerWorkerLegacyPending, 0);
        *PublishedCount = 0u;
        return false;
    }
    pending = AgxwCompletionRetryLegacyNotificationInternal(
        context->Adapter, FALSE, &published);
    context->LegacyPublishedCount = published;
    context->LegacyReturned = TRUE;
    if (published != 0u) {
        (void)InterlockedExchangeAdd(
            &context->Adapter->SchedulerWorkerLegacyPublished,
            (LONG)published);
    }
    (void)InterlockedExchange(
        &context->Adapter->SchedulerWorkerLegacyPending,
        pending ? 1 : 0);
    *PublishedCount = (uint32_t)published;
    return pending ? true : false;
}

static void AgxwSchedulerWorkerService(void *Context)
{
    PAGXW_SCHEDULER_WORKER_CONTEXT context =
        (PAGXW_SCHEDULER_WORKER_CONTEXT)Context;

    if (context == NULL || context->Adapter == NULL)
        return;
    /* On G17, service hardware completions FIRST to minimize IrqToSvc latency
     * before pumping optional preemption/fence-dependency queues. */
    if (AgxwUsesAgx3Backend(context->Adapter)) {
        AgxwG17RenderService(context->Adapter);
        (void)AgxwSubmitFenceDependencyPump(context->Adapter);
        (void)AgxwSubmitPreemptHeldPump(context->Adapter);
        return;
    }
    /* Drain GPU completions BEFORE pumping held/dependent submissions so any
     * finished work immediately retires its shadow-writeback gate and fence
     * dependencies. Pumping before drain on this same completion worker thread
     * risks stalling behind an already-completed submission that only this
     * thread can retire. */
    if (AgxwCompletionPollWorkOutstanding(context->Adapter) &&
        InterlockedCompareExchange(
            &context->Adapter->CompletionPoisoned, 0, 0) == 0) {
        context->Status =
            AgxwCompletionDrainApplicationRing(context->Adapter);
    }
    /* A GPU signal can satisfy another context's dependency or release the
     * shadow gate for preempt-held work. */
    (void)AgxwSubmitFenceDependencyPump(context->Adapter);
    (void)AgxwSubmitPreemptHeldPump(context->Adapter);
}

static bool AgxwSchedulerWorkerDrainPreempt(
    void *Context, uint32_t *PublishedCount)
{
    PAGXW_SCHEDULER_WORKER_CONTEXT context =
        (PAGXW_SCHEDULER_WORKER_CONTEXT)Context;
    ULONG published = 0u;
    BOOLEAN pending;

    if (context == NULL || context->Adapter == NULL ||
        PublishedCount == NULL)
        return false;
    if (InterlockedCompareExchange(
            &context->Adapter->PreemptNotificationWakePending, 0, 0) == 0) {
        context->PreemptReturned = TRUE;
        (void)InterlockedExchange(
            &context->Adapter->SchedulerWorkerPreemptPending, 0);
        *PublishedCount = 0u;
        return false;
    }
    pending = AgxwCompletionRetryPreemptNotificationInternal(
        context->Adapter, FALSE, &published);
    context->PreemptPublishedCount = published;
    context->PreemptReturned = TRUE;
    if (published != 0u) {
        (void)InterlockedExchangeAdd(
            &context->Adapter->SchedulerWorkerPreemptPublished,
            (LONG)published);
    }
    (void)InterlockedExchange(
        &context->Adapter->SchedulerWorkerPreemptPending,
        pending ? 1 : 0);
    *PublishedCount = (uint32_t)published;
    return pending ? true : false;
}

static bool AgxwSchedulerWorkerRequestDpc(void *Context)
{
    PAGXW_SCHEDULER_WORKER_CONTEXT context =
        (PAGXW_SCHEDULER_WORKER_CONTEXT)Context;

    if (context == NULL || context->Adapter == NULL)
        return false;
    (void)InterlockedIncrement(
        &context->Adapter->SchedulerWorkerDpcRequests);
    KeMemoryBarrier();
    if (!context->LegacyReturned || !context->PreemptReturned ||
        (context->LegacyPublishedCount == 0u &&
         context->PreemptPublishedCount == 0u)) {
        (void)InterlockedIncrement(
            &context->Adapter->SchedulerWorkerOrderFailures);
    } else {
        (void)InterlockedIncrement(
            &context->Adapter->SchedulerWorkerPublishedBeforeDpc);
    }
    if (context->PreemptPublishedCount != 0u)
        return AgxwCompletionQueuePreemptDpc(context->Adapter) ? true : false;
    return AgxwCompletionQueueDpc(context->Adapter) ? true : false;
}

static VOID AgxwCompletionHardwarePollExecutePass(PAGXW_ADAPTER adapter)
{
    AGXW_SCHEDULER_WORKER_CONTEXT worker_context;
    struct agxw_scheduler_worker_result worker_result;
    NTSTATUS status;
    LONG active;

    active = InterlockedIncrement(
        &adapter->HardwareCompletionPollWorkActive);
    AgxwCompletionUpdateActivePeak(
        &adapter->HardwareCompletionPollWorkActivePeak, active);
    (void)InterlockedIncrement(
        &adapter->HardwareCompletionPollWorkEntryCount);
    (void)InterlockedExchangePointer(
        &adapter->HardwareCompletionPollOwnerThread,
        (PVOID)KeGetCurrentThread());

    /* NotifyInterrupt may enter dxgkrnl's interrupt synchronization only from
     * PASSIVE_LEVEL.  CPU-completed paging/present fences and preemption
     * terminals therefore share this worker with firmware completions.  The
     * scheduler DPC does nothing heavier than NotifyDpc and display/mailbox
     * bookkeeping; it never tries to deliver a terminal itself. */
    RtlZeroMemory(&worker_context, sizeof(worker_context));
    RtlZeroMemory(&worker_result, sizeof(worker_result));
    worker_context.Adapter = adapter;
    worker_context.Status = STATUS_DEVICE_NOT_READY;
    (void)InterlockedIncrement(&adapter->SchedulerWorkerDispatches);
    if (!agxw_scheduler_worker_dispatch(
            &worker_context,
            AgxwSchedulerWorkerDrainLegacy,
            AgxwSchedulerWorkerService,
            AgxwSchedulerWorkerDrainPreempt,
            AgxwSchedulerWorkerRequestDpc,
            &worker_result)) {
        (void)InterlockedIncrement(
            &adapter->SchedulerWorkerOrderFailures);
        worker_context.Status = STATUS_DEVICE_HARDWARE_ERROR;
    } else if (worker_result.legacy_published_count !=
                   (uint32_t)worker_context.LegacyPublishedCount ||
               worker_result.preempt_published_count !=
                   (uint32_t)worker_context.PreemptPublishedCount) {
        (void)InterlockedIncrement(
            &adapter->SchedulerWorkerOrderFailures);
    }
    status = worker_context.Status;

    (void)InterlockedExchangePointer(
        &adapter->HardwareCompletionPollOwnerThread, NULL);
    (void)InterlockedExchange(
        &adapter->HardwareCompletionPollWorkLastStatus, (LONG)status);
    (void)InterlockedIncrement(
        &adapter->HardwareCompletionPollWorkExitCount);
    (void)InterlockedDecrement(
        &adapter->HardwareCompletionPollWorkActive);
}

static BOOLEAN AgxwCompletionSkipInitialPassForTaWatch(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || !AgxwUsesAgx3Backend(Adapter) ||
        Adapter->Stopping || Adapter->PnpRetainedStop || !Adapter->Started)
        return FALSE;
    if (!AgxwG17RenderHasTaWatch(Adapter) ||
        AgxwG17RenderPeekTaReady(Adapter) ||
        AgxwG17IrqRingHasPending(Adapter) ||
        AgxwG17RenderNeedsTimerFastPoll(Adapter) ||
        AgxwCompletionRefusedFencesDue(Adapter))
        return FALSE;
    if (InterlockedCompareExchange(
            &Adapter->PreemptNotificationWakePending, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->PreemptTransactionState, 0, 0) !=
            AGXW_PREEMPT_TRANSACTION_DRAINING)
        return FALSE;
    return ReadULongAcquire(&Adapter->LegacySchedulerCount) == 0u &&
           ReadULongAcquire(&Adapter->PreemptNotificationCount) == 0u;
}

static KAFFINITY AgxwQueryPerfCoreMask(VOID)
{
    KAFFINITY perfMask = 0u;
    ULONG length = 0u;
    NTSTATUS status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return 0u;

    status = KeQueryLogicalProcessorRelationship(
        NULL, RelationProcessorCore, NULL, &length);
    if (status == STATUS_INFO_LENGTH_MISMATCH &&
        length > 0u && length <= 65536u) {
        PUCHAR buffer = (PUCHAR)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, length, AGXW_COMPLETION_THREAD_TAG);
        if (buffer != NULL) {
            status = KeQueryLogicalProcessorRelationship(
                NULL, RelationProcessorCore,
                (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buffer, &length);
            if (NT_SUCCESS(status)) {
                UCHAR minEff = 0xffu;
                UCHAR maxEff = 0u;
                BOOLEAN seen = FALSE;
                ULONG offset = 0u;

                while (offset + RTL_SIZEOF_THROUGH_FIELD(
                                    SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX,
                                    Size) <= length) {
                    PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX entry =
                        (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buffer + offset);
                    if (entry->Size == 0u || entry->Size > length - offset)
                        break;
                    if (entry->Relationship == RelationProcessorCore &&
                        entry->Processor.GroupCount > 0u) {
                        KAFFINITY coreMask = 0u;
                        USHORT g;

                        for (g = 0u; g < entry->Processor.GroupCount; g++) {
                            if (entry->Processor.GroupMask[g].Group == 0u)
                                coreMask |= entry->Processor.GroupMask[g].Mask;
                        }
                        if (coreMask != 0u) {
                            UCHAR eff = entry->Processor.EfficiencyClass;
                            if (!seen) {
                                minEff = eff;
                                maxEff = eff;
                                perfMask = coreMask;
                                seen = TRUE;
                            } else {
                                if (eff < minEff)
                                    minEff = eff;
                                if (eff > maxEff) {
                                    maxEff = eff;
                                    perfMask = coreMask;
                                } else if (eff == maxEff) {
                                    perfMask |= coreMask;
                                }
                            }
                        }
                    }
                    offset += entry->Size;
                }
                if (!seen || maxEff <= minEff)
                    perfMask = 0u;
            }
            ExFreePoolWithTag(buffer, AGXW_COMPLETION_THREAD_TAG);
        }
    }

#if defined(_M_ARM64)
    if (perfMask == 0u) {
        ULONG count = KeQueryActiveProcessorCountEx(0u);
        if (count > 1u && count <= 64u) {
            ULONG minPart = 0xffffffffu;
            ULONG maxPart = 0u;
            BOOLEAN allApple = TRUE;
            BOOLEAN seen = FALSE;
            KAFFINITY partMask = 0u;
            ULONG i;

            for (i = 0u; i < count; i++) {
                GROUP_AFFINITY probeAff;
                GROUP_AFFINITY stepPrev;
                UINT64 midr;
                ULONG impl;
                ULONG part;

                RtlZeroMemory(&probeAff, sizeof(probeAff));
                RtlZeroMemory(&stepPrev, sizeof(stepPrev));
                probeAff.Group = 0u;
                probeAff.Mask = (KAFFINITY)1ULL << i;
                KeSetSystemGroupAffinityThread(&probeAff, &stepPrev);
                midr = (UINT64)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 0, 0));
                KeRevertToUserGroupAffinityThread(&stepPrev);

                impl = (ULONG)((midr >> 24) & 0xffu);
                part = (ULONG)((midr >> 4) & 0xfffu);
                if (impl != 0x61u) {
                    allApple = FALSE;
                    break;
                }
                if (!seen) {
                    minPart = part;
                    maxPart = part;
                    partMask = (KAFFINITY)1ULL << i;
                    seen = TRUE;
                } else {
                    if (part < minPart)
                        minPart = part;
                    if (part > maxPart) {
                        maxPart = part;
                        partMask = (KAFFINITY)1ULL << i;
                    } else if (part == maxPart) {
                        partMask |= (KAFFINITY)1ULL << i;
                    }
                }
            }
            if (allApple && seen && maxPart > minPart)
                perfMask = partMask;
        }
    }
#endif

    return perfMask;
}

ULONG AgxwQueryPerfCoreCount(VOID)
{
    KAFFINITY mask = AgxwQueryPerfCoreMask();
    ULONG count = 0u;

    while (mask != 0u) {
        mask &= mask - 1u;
        count++;
    }
    return count;
}

_Use_decl_annotations_
BOOLEAN AgxwPinCurrentThreadToPerfCores(PGROUP_AFFINITY PreviousAffinity)
{
    KAFFINITY perfMask;

    if (PreviousAffinity == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    RtlZeroMemory(PreviousAffinity, sizeof(*PreviousAffinity));
    perfMask = AgxwQueryPerfCoreMask();

    if (perfMask != 0u) {
        GROUP_AFFINITY aff;

        RtlZeroMemory(&aff, sizeof(aff));
        aff.Group = 0u;
        aff.Mask = perfMask;
        KeSetSystemGroupAffinityThread(&aff, PreviousAffinity);
        return TRUE;
    }
    return FALSE;
}

static VOID AgxwCompletionWorkerThreadMain(_In_ PVOID StartContext)
{
    PAGXW_COMPLETION_THREAD_STATE thread_state =
        (PAGXW_COMPLETION_THREAD_STATE)StartContext;
    PAGXW_ADAPTER adapter = thread_state->Adapter;
    BOOLEAN ta_miss_streak = FALSE;
    GROUP_AFFINITY prev_affinity;
    BOOLEAN pinned_perf;

    /* Pin onto performance cores (avoiding E-core scheduling/wake stalls) and
     * elevate above DWM/MMCSS threads (priority 24) so GPU completion
     * retirement runs immediately after hardware IRQ without preemption lag. */
    pinned_perf = AgxwPinCurrentThreadToPerfCores(&prev_affinity);
    (void)KeSetPriorityThread(
        KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 8);

    for (;;) {
        (void)KeWaitForSingleObject(
            &thread_state->WakeEvent, Executive, KernelMode, FALSE, NULL);
        if (InterlockedCompareExchange(
                &adapter->HardwareCompletionPollWorkQueued, 0, 0) != 0) {
            BOOLEAN skip_initial_pass =
                InterlockedCompareExchange(
                    &adapter->HardwareCompletionPollWorkQueued, 0, 0) == 1 &&
                AgxwCompletionSkipInitialPassForTaWatch(adapter);
            for (;;) {
                LONG state;

                if (!skip_initial_pass) {
                    ta_miss_streak = FALSE;
                    AgxwCompletionHardwarePollExecutePass(adapter);
                    if (InterlockedCompareExchange(
                            &adapter->HardwareCompletionPollWorkQueued, 1, 2) == 2) {
                        (void)InterlockedExchange(
                            &adapter->HardwareCompletionPollWorkFollowup, 0);
                        (void)InterlockedIncrement(
                            &adapter->HardwareCompletionPollWorkEnqueueCount);
                        continue;
                    }
                }
                skip_initial_pass = FALSE;
                /* Lockless split-TA watch outside DeviceLock: when G17 split
                 * mode is waiting for TA completion (no TA IRQ on 25G76),
                 * poll the immutable TA timestamp/outer words briefly (default
                 * 300 us on initial wake, 20 us on timer follow-up wakes) and
                 * then yield to the 250 us EX_TIMER_HIGH_RESOLUTION timer so
                 * this priority-16 thread never starves DWM or input. */
                if (InterlockedCompareExchange(&thread_state->Stop, 0, 0) == 0 &&
                    AgxwUsesAgx3Backend(adapter) &&
                    !adapter->Stopping && !adapter->PnpRetainedStop &&
                    adapter->Started &&
                    AgxwG17RenderHasTaWatch(adapter)) {
                    const ULONG raw_max_us = AgxwG17RenderTaPollMaxUs(adapter);
                    const ULONG max_us =
                        ta_miss_streak && raw_max_us > 20u ? 20u : raw_max_us;
                    BOOLEAN ta_rerun = FALSE;
                    ULONG elapsed_us = 0u;

                    while (elapsed_us < max_us) {
                        ULONG step_us;
                        if (InterlockedCompareExchange(
                                &thread_state->Stop, 0, 0) != 0)
                            break;
                        if (InterlockedCompareExchange(
                                &adapter->HardwareCompletionPollWorkQueued, 0, 0) == 2 ||
                            AgxwG17IrqRingHasPending(adapter)) {
                            ta_rerun = TRUE;
                            break;
                        }
                        if (!AgxwG17RenderHasTaWatch(adapter))
                            break;
                        if (AgxwG17RenderPeekTaReady(adapter)) {
                            AgxwG17RenderNoteTaPollOutcome(adapter, TRUE);
                            ta_rerun = TRUE;
                            break;
                        }
                        step_us = elapsed_us < 200u ? 5u : (elapsed_us < 1500u ? 10u : 25u);
                        KeStallExecutionProcessor(step_us);
                        elapsed_us += step_us;
                    }
                    if (ta_rerun) {
                        ta_miss_streak = FALSE;
                        if (InterlockedCompareExchange(
                                &adapter->HardwareCompletionPollWorkQueued, 1, 2) == 2) {
                            (void)InterlockedExchange(
                                &adapter->HardwareCompletionPollWorkFollowup, 0);
                        }
                        continue;
                    }
                    if (elapsed_us >= max_us && AgxwG17RenderHasTaWatch(adapter)) {
                        if (!ta_miss_streak) {
                            AgxwG17RenderNoteTaPollOutcome(adapter, FALSE);
                            ta_miss_streak = TRUE;
                        }
                        (void)AgxwCompletionArmHardwarePollInternal(
                            adapter, FALSE, TRUE, FALSE);
                    } else {
                        ta_miss_streak = FALSE;
                    }
                } else {
                    ta_miss_streak = FALSE;
                }
                state = InterlockedCompareExchange(
                    &adapter->HardwareCompletionPollWorkQueued, 0, 1);
                if (state == 1)
                    break;
                if (state == 2 && InterlockedCompareExchange(
                        &adapter->HardwareCompletionPollWorkQueued, 1, 2) == 2) {
                    (void)InterlockedExchange(
                        &adapter->HardwareCompletionPollWorkFollowup, 0);
                    (void)InterlockedIncrement(
                        &adapter->HardwareCompletionPollWorkEnqueueCount);
                    continue;
                }
                break;
            }
        }
        if (InterlockedCompareExchange(&thread_state->Stop, 0, 0) != 0)
            break;
    }
    if (pinned_perf)
        KeRevertToUserGroupAffinityThread(&prev_affinity);
    (void)InterlockedExchange(&thread_state->Running, 0);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

_Use_decl_annotations_
VOID AgxwCompletionStartThread(PAGXW_ADAPTER Adapter)
{
    PAGXW_COMPLETION_THREAD_STATE thread_state;
    OBJECT_ATTRIBUTES attributes;
    HANDLE thread_handle = NULL;
    PKTHREAD thread_object = NULL;
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    thread_state = (PAGXW_COMPLETION_THREAD_STATE)Adapter->CompletionThread;
    if (thread_state == NULL || thread_state->ThreadObject != NULL)
        return;
    (void)InterlockedExchange(&thread_state->Stop, 0);
    InitializeObjectAttributes(
        &attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(
        &thread_handle, THREAD_ALL_ACCESS, &attributes, NULL, NULL,
        AgxwCompletionWorkerThreadMain, thread_state);
    if (!NT_SUCCESS(status))
        return;
    status = ObReferenceObjectByHandle(
        thread_handle, THREAD_ALL_ACCESS, NULL, KernelMode,
        (PVOID *)&thread_object, NULL);
    (void)ZwClose(thread_handle);
    if (!NT_SUCCESS(status)) {
        (void)InterlockedExchange(&thread_state->Stop, 1);
        (void)KeSetEvent(&thread_state->WakeEvent, IO_NO_INCREMENT, FALSE);
        return;
    }
    thread_state->ThreadObject = thread_object;
    KeMemoryBarrier();
    (void)InterlockedExchange(&thread_state->Running, 1);
}

_Use_decl_annotations_
VOID AgxwCompletionStopThread(PAGXW_ADAPTER Adapter, BOOLEAN FreeState)
{
    PAGXW_COMPLETION_THREAD_STATE thread_state;
    PKTHREAD thread_object;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    thread_state = FreeState
                       ? (PAGXW_COMPLETION_THREAD_STATE)InterlockedExchangePointer(
                             (PVOID volatile *)&Adapter->CompletionThread, NULL)
                       : (PAGXW_COMPLETION_THREAD_STATE)Adapter->CompletionThread;
    if (thread_state == NULL)
        return;
    (void)InterlockedExchange(&thread_state->Running, 0);
    KeMemoryBarrier();
    KeFlushQueuedDpcs();
    thread_object = (PKTHREAD)InterlockedExchangePointer(
        (PVOID volatile *)&thread_state->ThreadObject, NULL);
    if (thread_object != NULL) {
        (void)InterlockedExchange(&thread_state->Stop, 1);
        (void)KeSetEvent(&thread_state->WakeEvent, IO_NO_INCREMENT, FALSE);
        (void)KeWaitForSingleObject(
            thread_object, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(thread_object);
    }
    if (FreeState)
        ExFreePoolWithTag(thread_state, AGXW_COMPLETION_THREAD_TAG);
}

static VOID AgxwCompletionHardwarePollWorker(PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    LONG state;

    if (adapter == NULL)
        return;
    AgxwCompletionHardwarePollExecutePass(adapter);

    /* A WORK_QUEUE_ITEM is removed from the system queue before this callback
     * starts, so requeueing it from the callback is legal.  Consume state 2
     * while retaining state-1 lifetime ownership. */
    if (InterlockedCompareExchange(
            &adapter->HardwareCompletionPollWorkQueued, 1, 2) == 2) {
        (void)InterlockedExchange(
            &adapter->HardwareCompletionPollWorkFollowup, 0);
        (void)InterlockedIncrement(
            &adapter->HardwareCompletionPollWorkEnqueueCount);
        ExQueueWorkItem(
            &adapter->HardwareCompletionPollWorkItem, CriticalWorkQueue);
        return;
    }

    /* Active was already dropped before this final 1 -> 0 release.  If it
     * succeeds, this CAS is the callback's final adapter access: RemoveDevice
     * may free the adapter as soon as queued and active are both zero. */
    state = InterlockedCompareExchange(
        &adapter->HardwareCompletionPollWorkQueued, 0, 1);
    if (state == 1)
        return;

    /* Only producers publish state 2, and they never remove it.  Therefore a
     * failed 1 -> 0 release must be the release-race rerun request. */
    if (state == 2 && InterlockedCompareExchange(
            &adapter->HardwareCompletionPollWorkQueued, 1, 2) == 2) {
        (void)InterlockedExchange(
            &adapter->HardwareCompletionPollWorkFollowup, 0);
        (void)InterlockedIncrement(
            &adapter->HardwareCompletionPollWorkEnqueueCount);
        ExQueueWorkItem(
            &adapter->HardwareCompletionPollWorkItem, CriticalWorkQueue);
    }
}

_Use_decl_annotations_
VOID AgxwCompletionNotePagingActivity(PAGXW_ADAPTER Adapter)
{
    LARGE_INTEGER due;
    PEX_TIMER ex_timer;

    /* A paging DMA packet is submitted as soon as its first BuildPagingBuffer
     * operation emits the fixed token, while dxgmms2 may continue appending
     * CPU-only operations to the same logical VA transaction.  Keep the
     * already-armed terminal at least one quiet interval behind the newest
     * successful operation.  Otherwise the synthetic DMA_COMPLETED can beat
     * UpdateGpuVirtualAddress's monitored-fence attachment and strand DMM
     * even though every page-table store has completed. */
    if (Adapter == NULL || Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->Started)
        return;
    (void)InterlockedExchange64(
        &Adapter->PagingLastActivityTick, (LONG64)KeQueryInterruptTime());
    if (InterlockedCompareExchange(
            &Adapter->SchedulerCompletionTimerArmed, 0, 0) == 0)
        return;
    ex_timer = Adapter->SchedulerCompletionExTimer;
    if (ex_timer != NULL) {
        (void)ExSetTimer(ex_timer, -AGXW_PAGING_QUIET_WINDOW_100NS, 0, NULL);
    } else {
        due.QuadPart = -AGXW_PAGING_QUIET_WINDOW_100NS;
        (void)KeSetTimer(
            &Adapter->SchedulerCompletionTimer, due,
            &Adapter->SchedulerCompletionTimerDpc);
    }
}

static VOID AgxwCompletionDeferredTimer(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)DeferredContext;
    BOOLEAN residual_generation;
    struct agxw_scheduler_timer_plan plan;

    AGXW_UNUSED(Dpc);
    AGXW_UNUSED(SystemArgument1);
    AGXW_UNUSED(SystemArgument2);
    if (adapter == NULL)
        return;
    (void)InterlockedExchange(
        &adapter->SchedulerCompletionTimerArmed, 0);
    residual_generation =
        InterlockedCompareExchange(
            &adapter->SchedulerDpcRequestGeneration, 0, 0) !=
        InterlockedCompareExchange(
            &adapter->SchedulerDpcAckGeneration, 0, 0);
    plan = agxw_scheduler_timer_plan(
        residual_generation ? true : false,
        adapter->Started ? true : false,
        adapter->DisplayStarted ? true : false,
        adapter->Stopping ? true : false,
        adapter->PnpRetainedStop ? true : false);
    /* QueueDpc(FALSE) can lose the callback-tail race in an otherwise live
     * epoch too. Retry the already-published generation, but do not let that
     * retry consume this timer firing: CPU-completed and preempt terminals
     * still require the PASSIVE worker. 0.1.791 returned here with legacy
     * fence 33 at FIFO depth one and no hardware submission left to create
     * another wake. Once the GPU half is retained-stopped, only a still-live
     * display half may retry its residual DPC; the stop gate below continues
     * to forbid the hardware/scheduler worker. */
    if (plan.retry_residual_dpc) {
        (void)AgxwCompletionRetryDpc(adapter);
    }
    if (!plan.queue_passive_worker) {
        return;
    }
    /* The timer is a DISPATCH_LEVEL handoff only.  Terminal delivery calls
     * DxgkCbSynchronizeExecution and must run in the PASSIVE worker. */
    (void)AgxwCompletionQueueHardwarePollWorker(adapter);
}

static VOID AgxwCompletionHardwarePollTimer(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)DeferredContext;
    LONG prev_tier;
    BOOLEAN g17_irq;

    AGXW_UNUSED(Dpc);
    AGXW_UNUSED(SystemArgument1);
    AGXW_UNUSED(SystemArgument2);
    if (adapter == NULL)
        return;
    prev_tier = InterlockedExchange(
        &adapter->HardwareCompletionPollFastArmed, 0);
    (void)InterlockedExchange(
        &adapter->HardwareCompletionPollTimerArmed, 0);
    (void)InterlockedIncrement(&adapter->HardwareCompletionPollFireCount);
    if (adapter->Stopping || adapter->PnpRetainedStop || !adapter->Started ||
        (AgxwUsesAgx3Backend(adapter) &&
         (AgxwG17RenderIsPowerSuspended(adapter) ||
          AgxwG17RenderIsDisplayOff(adapter)) &&
         !AgxwG17RenderFencesOutstanding(adapter)) ||
        InterlockedCompareExchange(
            &adapter->MailboxQuiescing, 0, 0) != 0 ||
        (InterlockedCompareExchange(
             &adapter->MailboxWorkQueued, 0, 0) &
         AGXW_MAILBOX_WORK_CLOSED) != 0 ||
        !AgxwCompletionHasHardwareOrFenceWork(adapter))
        return;
    g17_irq = AgxwUsesAgx3Backend(adapter) && AgxwG17IrqActive(adapter);
    /* Wave 3 + Boot 22: on IRQ-driven G17, avoid waking the completion thread
     * when either (a) no fences are outstanding, or (b) a stale 250 us fast
     * timer fired whose settle/retry condition was already retired by a
     * hardware IRQ before the timer expired; simply re-arm the 250 ms
     * watchdog timer. */
    if (g17_irq &&
        (!AgxwG17RenderFencesOutstanding(adapter) ||
         (prev_tier >= 2 &&
          !AgxwG17RenderNeedsFastPoll(adapter) &&
          !AgxwG17RenderNeedsTimerFastPoll(adapter))) &&
        !AgxwG17IrqRingHasPending(adapter) &&
        !AgxwG17RenderIdlePollDue(adapter) &&
        ReadULongAcquire(&adapter->LegacySchedulerCount) == 0u &&
        ReadULongAcquire(&adapter->PreemptNotificationCount) == 0u &&
        InterlockedCompareExchange(&adapter->AcceptedSubmissionCount, 0, 0) <= 0 &&
        InterlockedCompareExchange(&adapter->FenceDependencyPendingCount, 0, 0) <= 0 &&
        (adapter->ApplicationRing == NULL ||
         InterlockedCompareExchange(&adapter->ApplicationRingHead, 0, 0) ==
         InterlockedCompareExchange(&adapter->ApplicationRingTail, 0, 0)) &&
        !AgxwCompletionRefusedFencesDue(adapter)) {
        if (!AgxwG17RenderIsPowerSuspended(adapter))
            (void)AgxwCompletionArmHardwarePollInternal(adapter, FALSE, FALSE, TRUE);
        return;
    }
    (void)AgxwCompletionQueueHardwarePollWorker(adapter);
    /* On IRQ-driven G17, re-arm at the 250 ms watchdog tier here instead of
     * blindly re-arming 250 us before CompletionThread executes: if the
     * settle/retry condition still persists after AgxwG17RenderService runs,
     * AgxwG17RenderService promotes the watchdog back to 250 us itself.
     * Non-IRQ / G14 backends keep unconditional re-arming while work remains. */
    (void)AgxwCompletionArmHardwarePollInternal(adapter, FALSE, FALSE, g17_irq);
}

static VOID AgxwCompletionDeferredExTimerCallback(
    _In_ PEX_TIMER Timer,
    _In_opt_ PVOID Context)
{
    AGXW_UNUSED(Timer);
    AgxwCompletionDeferredTimer(NULL, Context, NULL, NULL);
}

static VOID AgxwCompletionHardwarePollExTimerCallback(
    _In_ PEX_TIMER Timer,
    _In_opt_ PVOID Context)
{
    AGXW_UNUSED(Timer);
    AgxwCompletionHardwarePollTimer(NULL, Context, NULL, NULL);
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionKickFenceDependencies(PAGXW_ADAPTER Adapter)
{
    BOOLEAN queued;
    BOOLEAN armed;

    if (Adapter == NULL || Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->Started || InterlockedCompareExchange(
            &Adapter->FenceDependencyPendingCount, 0, 0) <= 0)
        return FALSE;
    /* Queue once for low-latency progress, then retain the timer as the
     * external CPU-signal fallback.  The work-item state and timer CAS each
     * coalesce concurrent producers independently. */
    queued = AgxwCompletionQueueHardwarePollWorker(Adapter);
    armed = AgxwCompletionArmHardwarePoll(Adapter);
    return queued || armed;
}

_Use_decl_annotations_
VOID AgxwCompletionInitializeDeferred(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    KeInitializeTimerEx(
        &Adapter->SchedulerCompletionTimer, NotificationTimer);
    KeInitializeDpc(
        &Adapter->SchedulerCompletionTimerDpc,
        AgxwCompletionDeferredTimer, Adapter);
    if (Adapter->SchedulerCompletionExTimer == NULL) {
        Adapter->SchedulerCompletionExTimer = ExAllocateTimer(
            AgxwCompletionDeferredExTimerCallback, Adapter,
            EX_TIMER_HIGH_RESOLUTION);
    }
    (void)InterlockedExchange(
        &Adapter->SchedulerCompletionTimerArmed, 0);
    (void)InterlockedExchange(
        &Adapter->PreemptNotificationWakePending, 0);
    (void)InterlockedExchange(
        &Adapter->PreemptTransactionState,
        AGXW_PREEMPT_TRANSACTION_DRAINING);
    (void)InterlockedExchange(
        &Adapter->PreemptTransactionFence, 0);
    (void)InterlockedExchange(
        &Adapter->PreemptTransactionEpoch, 0);
    (void)InterlockedExchange(
        &Adapter->PreemptTransactionBoundaryReady, 0);
    (void)InterlockedExchange(
        &Adapter->PreemptTransactionDpcTarget, 0);
    RtlZeroMemory(
        Adapter->PreemptNotificationEpochs,
        sizeof(Adapter->PreemptNotificationEpochs));
    KeInitializeTimerEx(
        &Adapter->HardwareCompletionPollTimer, NotificationTimer);
    KeInitializeDpc(
        &Adapter->HardwareCompletionPollTimerDpc,
        AgxwCompletionHardwarePollTimer, Adapter);
    if (Adapter->HardwareCompletionPollExTimer == NULL) {
        Adapter->HardwareCompletionPollExTimer = ExAllocateTimer(
            AgxwCompletionHardwarePollExTimerCallback, Adapter,
            EX_TIMER_HIGH_RESOLUTION);
    }
    if (Adapter->CompletionThread == NULL) {
        PAGXW_COMPLETION_THREAD_STATE thread_state =
            (PAGXW_COMPLETION_THREAD_STATE)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, sizeof(*thread_state),
                AGXW_COMPLETION_THREAD_TAG);
        if (thread_state != NULL) {
            thread_state->Adapter = Adapter;
            KeInitializeEvent(
                &thread_state->WakeEvent, SynchronizationEvent, FALSE);
            KeInitializeDpc(
                &thread_state->WakeDpc, AgxwCompletionG17WakeDpc, thread_state);
            KeSetImportanceDpc(&thread_state->WakeDpc, HighImportance);
            Adapter->CompletionThread = thread_state;
        }
    }
    KeInitializeDpc(
        &Adapter->SchedulerDpcRetryDpc,
        AgxwCompletionSchedulerDpcRetry, Adapter);
    ExInitializeWorkItem(
        &Adapter->HardwareCompletionPollWorkItem,
        AgxwCompletionHardwarePollWorker, Adapter);
    (void)InterlockedExchange(
        &Adapter->HardwareCompletionPollFastArmed, 0);
    (void)InterlockedExchange(
        &Adapter->HardwareCompletionPollTimerArmed, 0);
}

static VOID AgxwCompletionCancelTimerProducers(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    if (Adapter->SchedulerCompletionExTimer != NULL)
        (void)ExCancelTimer(Adapter->SchedulerCompletionExTimer, NULL);
    (void)KeCancelTimer(&Adapter->SchedulerCompletionTimer);
    if (Adapter->HardwareCompletionPollExTimer != NULL)
        (void)ExCancelTimer(Adapter->HardwareCompletionPollExTimer, NULL);
    (void)KeCancelTimer(&Adapter->HardwareCompletionPollTimer);
    (void)InterlockedExchange(
        &Adapter->SchedulerCompletionTimerArmed, 0);
    (void)InterlockedExchange(
        &Adapter->HardwareCompletionPollFastArmed, 0);
    (void)InterlockedExchange(
        &Adapter->HardwareCompletionPollTimerArmed, 0);
    KeMemoryBarrier();
}

static BOOLEAN AgxwCompletionWaitHardwarePollWorker(PAGXW_ADAPTER Adapter)
{
    struct agxw_kmd_wait wait;

    if (Adapter == NULL)
        return FALSE;
    /* Stage B 3d: 50 s on the interrupt clock, 1 ms steps. */
    AgxwKmdWaitBegin(&wait, AGXW_KMD_WAIT_POLL_WORKER, AGXW_KMD_COMPLETION_QUIESCE_MS, 1u);
    for (;;) {
        if (InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollWorkQueued, 0, 0) == 0 &&
            InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollWorkActive, 0, 0) == 0)
        {
            (void)InterlockedExchange(
                &Adapter->HardwareCompletionPollWorkFollowup, 0);
            AgxwKmdWaitDone(Adapter, &wait);
            return TRUE;
        }
        if (KeGetCurrentIrql() != PASSIVE_LEVEL)
            break;
        if (!AgxwKmdWaitStep(Adapter, &wait, AGXW_COMPLETION_WORK_QUIESCE_DELAY_100NS))
            break;
    }
    if (InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollWorkQueued, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollWorkActive, 0, 0) == 0) {
        (void)InterlockedExchange(
            &Adapter->HardwareCompletionPollWorkFollowup, 0);
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN AgxwCompletionWaitSchedulerDpc(PAGXW_ADAPTER Adapter)
{
    struct agxw_kmd_wait wait;

    if (Adapter == NULL)
        return FALSE;
    /* Stage B 3d: 50 s on the interrupt clock, 1 ms steps. */
    AgxwKmdWaitBegin(&wait, AGXW_KMD_WAIT_SCHEDULER_DPC, AGXW_KMD_COMPLETION_QUIESCE_MS, 1u);
    for (;;) {

        /* Generation equality detects a QueueDpc request which has been
         * published but whose callback has not entered yet.  The callback's
         * stopping path skips all device/display producers but still performs
         * the required NotifyDpc and ack. */
        if (InterlockedCompareExchange(
                &Adapter->SchedulerDpcActive, 0, 0) == 0 &&
            InterlockedCompareExchange(
                &Adapter->SchedulerDpcRequestGeneration, 0, 0) ==
            InterlockedCompareExchange(
                &Adapter->SchedulerDpcAckGeneration, 0, 0)) {
            AgxwKmdWaitDone(Adapter, &wait);
            return TRUE;
        }
        if (KeGetCurrentIrql() != PASSIVE_LEVEL)
            break;
        if (!AgxwKmdWaitStep(Adapter, &wait, AGXW_COMPLETION_WORK_QUIESCE_DELAY_100NS))
            break;
    }
    return InterlockedCompareExchange(
               &Adapter->SchedulerDpcActive, 0, 0) == 0 &&
           InterlockedCompareExchange(
               &Adapter->SchedulerDpcRequestGeneration, 0, 0) ==
           InterlockedCompareExchange(
               &Adapter->SchedulerDpcAckGeneration, 0, 0);
}

static BOOLEAN AgxwPreemptDrainIdleSynchronized(PAGXW_ADAPTER Adapter)
{
    KIRQL old_irql;
    BOOLEAN idle;

    if (Adapter == NULL)
        return FALSE;
    /* Enqueue publishes the FIFO entry and ACTIVE/RERUN while holding this
     * lock. Once Stopping is visible, taking the lock closes the last
     * enqueue-before-quiesce window before owner==0 is accepted. */
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    /* The FIFO and WakePending are retained data, not execution owners.
     * PnP sleep abandons them only after ASC STOP, while reversible rollback
     * re-arms their timer. The no-callback proof here is exactly owner==0. */
    idle = InterlockedCompareExchange(
               &Adapter->LegacySchedulerDrainOwner, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->PreemptNotificationDrainOwner, 0, 0) == 0;
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return idle;
}

static BOOLEAN AgxwCompletionTransientOwnersIdle(PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL &&
        InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollWorkQueued, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollWorkActive, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->CompletionNotificationDrainOwner, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->ApplicationCompletionDrainOwner, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) == 0 &&
        AgxwPreemptDrainIdleSynchronized(Adapter);
}

static BOOLEAN AgxwCompletionOpenFixedPointIdle(PAGXW_ADAPTER Adapter)
{
    LONG mailbox_state;

    if (Adapter == NULL)
        return FALSE;
    mailbox_state = InterlockedCompareExchange(
        &Adapter->MailboxWorkQueued, 0, 0);
    return InterlockedCompareExchange(
               &Adapter->MailboxQuiescing, 0, 0) == 0 &&
        (mailbox_state & (AGXW_MAILBOX_WORK_ACTIVE |
                          AGXW_MAILBOX_WORK_WAKE |
                          AGXW_MAILBOX_WORK_CLOSED |
                          AGXW_MAILBOX_WORK_WAIT_APP)) == 0 &&
        Adapter->MailboxRingHead == Adapter->MailboxRingTail &&
        Adapter->ApplicationRingHead == Adapter->ApplicationRingTail &&
        (!Adapter->MailboxReplayActive || Adapter->MailboxReplayConsumed) &&
        InterlockedCompareExchange(
            &Adapter->SchedulerCompletionTimerArmed, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollTimerArmed, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->SchedulerDpcActive, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->SchedulerDpcRequestGeneration, 0, 0) ==
        InterlockedCompareExchange(
            &Adapter->SchedulerDpcAckGeneration, 0, 0) &&
        AgxwCompletionTransientOwnersIdle(Adapter);
}

static BOOLEAN AgxwCompletionClosedSleepOwnerReady(PAGXW_ADAPTER Adapter)
{
    LONG mailbox_state;

    if (Adapter == NULL)
        return FALSE;
    mailbox_state = InterlockedCompareExchange(
        &Adapter->MailboxWorkQueued, 0, 0);
    /* Raw MailboxRing entries belong to the synchronous RTKit sleep owner.
     * Requiring that SPSC ring to be empty would race the ISR which keeps the
     * level-triggered I2A source drained while asynchronous service is closed. */
    return (mailbox_state & AGXW_MAILBOX_WORK_CLOSED) != 0 &&
        (mailbox_state & (AGXW_MAILBOX_WORK_ACTIVE |
                          AGXW_MAILBOX_WORK_WAKE |
                          AGXW_MAILBOX_WORK_WAIT_APP)) == 0 &&
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) != 0 &&
        InterlockedCompareExchange(
            &Adapter->MailboxPoisoned, 0, 0) == 0 &&
        Adapter->ApplicationRingHead == Adapter->ApplicationRingTail &&
        (!Adapter->MailboxReplayActive || Adapter->MailboxReplayConsumed) &&
        InterlockedCompareExchange(
            &Adapter->SchedulerCompletionTimerArmed, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollTimerArmed, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->SchedulerDpcActive, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->SchedulerDpcRequestGeneration, 0, 0) ==
        InterlockedCompareExchange(
            &Adapter->SchedulerDpcAckGeneration, 0, 0) &&
        AgxwCompletionTransientOwnersIdle(Adapter);
}

static BOOLEAN AgxwCompletionDrainFixedPoint(PAGXW_ADAPTER Adapter)
{
    uint32_t pass;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;

    for (pass = 0u; pass < AGXW_COMPLETION_QUIESCE_FIXED_POINT_PASSES;
         pass++) {
        AgxwCompletionCancelTimerProducers(Adapter);
        if (!AgxwCompletionWaitHardwarePollWorker(Adapter) ||
            !AgxwCompletionWaitSchedulerDpc(Adapter) ||
            !AgxwMailboxDrainAfterCompletionQuiesce(Adapter))
            break;

        /* A mailbox terminal commit publishes a fresh scheduler generation.
         * Wait after the drain, then verify the mailbox again because the
         * stopping DPC deliberately kicks its worker before acknowledging. */
        AgxwCompletionCancelTimerProducers(Adapter);
        if (!AgxwCompletionWaitHardwarePollWorker(Adapter) ||
            !AgxwCompletionWaitSchedulerDpc(Adapter))
            break;
        if (AgxwCompletionOpenFixedPointIdle(Adapter))
            return TRUE;
    }

    /* A canceled completion timer may have been the sole owner of WAIT_APP.
     * Close admission before returning so a delayed retry cannot retain the
     * callback forever across rollback or irreversible display teardown. */
    AgxwCompletionCancelTimerProducers(Adapter);
    (void)AgxwMailboxAbortDrainAndClose(Adapter);
    return FALSE;
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionQuiesceDeferred(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionDrainFixedPoint(Adapter);
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionCloseDeferredForPnpSleep(PAGXW_ADAPTER Adapter)
{
    uint32_t pass;

    if (!AgxwCompletionDrainFixedPoint(Adapter))
        return FALSE;

    for (pass = 0u; pass < AGXW_COMPLETION_QUIESCE_FIXED_POINT_PASSES;
         pass++) {
        if (!AgxwMailboxAbortDrainAndClose(Adapter))
            return FALSE;
        AgxwCompletionCancelTimerProducers(Adapter);
        if (!AgxwCompletionWaitHardwarePollWorker(Adapter) ||
            !AgxwCompletionWaitSchedulerDpc(Adapter))
            return FALSE;
        if (AgxwCompletionClosedSleepOwnerReady(Adapter))
            return TRUE;

        /* A worker which won admission immediately before CLOSED may have
         * retained one application doorbell. Reopen only the mailbox while
         * Stopping/SubmitStopping keep every public producer closed, drain to
         * the open fixed point, then contend for CLOSED again. */
        if (Adapter->ApplicationRingHead != Adapter->ApplicationRingTail) {
            AgxwMailboxOpen(Adapter);
            if (!AgxwCompletionDrainFixedPoint(Adapter))
                return FALSE;
            continue;
        }
    }

    (void)AgxwMailboxAbortDrainAndClose(Adapter);
    return FALSE;
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionCancelDeferred(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    /* Final removal closes timer producers first, waits for every already
     * queued/running timer DPC, and only then proves the PASSIVE work item has
     * left the executive queue and returned.  Reversing the last two steps
     * permits a late poll DPC to enqueue work after the apparent quiescence. */
    AgxwCompletionCancelTimerProducers(Adapter);
    AgxwVideoNodesStop(Adapter);
    KeFlushQueuedDpcs();
    return AgxwCompletionWaitHardwarePollWorker(Adapter) &&
           AgxwCompletionWaitSchedulerDpc(Adapter);
}

static BOOLEAN AgxwApplicationRingPeek(
    PAGXW_ADAPTER Adapter, struct ntasi_asc_message *Message)
{
    LONG head;
    LONG tail;

    if (Adapter == NULL || Message == NULL ||
        Adapter->ApplicationRing == NULL)
        return FALSE;
    head = Adapter->ApplicationRingHead;
    tail = Adapter->ApplicationRingTail;
    if (head == tail)
        return FALSE;
    KeMemoryBarrier();
    *Message = Adapter->ApplicationRing[head];
    return TRUE;
}

static BOOLEAN AgxwApplicationRingCommit(
    PAGXW_ADAPTER Adapter, const struct ntasi_asc_message *Message)
{
    LONG head;
    LONG tail;

    if (Adapter == NULL || Message == NULL ||
        Adapter->ApplicationRing == NULL)
        return FALSE;
    head = Adapter->ApplicationRingHead;
    tail = Adapter->ApplicationRingTail;
    if (head == tail ||
        Adapter->ApplicationRing[head].endpoint != Message->endpoint ||
        Adapter->ApplicationRing[head].payload != Message->payload)
        return FALSE;
    KeMemoryBarrier();
    (void)InterlockedExchange(
        &Adapter->ApplicationRingHead,
        (head + 1) % (LONG)AGXW_APPLICATION_RING_CAPACITY);
    return TRUE;
}

static NTSTATUS AgxwCompletionEventLiveLocked(
    PAGXW_ADAPTER Adapter,
    struct ntasi_agx_event_channel_live *Live)
{
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    PAGXW_INITDATA_ALLOCATION private_record;
    PAGXW_INITDATA_ALLOCATION shared_record;
    PAGXW_INITDATA_ALLOCATION ring_record;
    NTSTATUS status;

    if (Live != NULL)
        RtlZeroMemory(Live, sizeof(*Live));
    if (Adapter == NULL || Live == NULL)
        return STATUS_DEVICE_NOT_READY;
    /*
     * Name the latch instead of returning a bare DEVICE_NOT_READY.
     *
     * All three of these fail identically as 0xC0000A3, and the drain retries
     * 256 times and then declares the firmware dead -- so "the adapter went
     * firmware-down and every CreateAllocation now fails" was reachable from
     * three unrelated causes with nothing recording which.  The code below is
     * a customer-flagged status (0xE0A0xxxx) carrying the latch mask, and it
     * reaches the operator through the drain's existing
     * mailbox_drain_fail_status field with no diagnostics-contract change.
     *   bit 0  InitdataGraphReady is clear
     *   bit 1  InitdataPublished is clear   (cleared by the DMA-stop abandon)
     *   bit 2  EventChannelReady is clear
     */
    if (!Adapter->InitdataGraphReady || !Adapter->InitdataPublished ||
        !Adapter->EventChannelReady) {
        ULONG latch = 0u;

        if (!Adapter->InitdataGraphReady) latch |= 1u;
        if (!Adapter->InitdataPublished) latch |= 2u;
        if (!Adapter->EventChannelReady) latch |= 4u;
        return (NTSTATUS)(AGXW_STATUS_EVENT_LATCH_BASE | latch);
    }
    channel = &Adapter->EventChannel;
    private_record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
    shared_record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    ring_record =
        channel->ring_access == NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ?
            private_record : shared_record;
    if (channel->ring_access != NTASI_AGX_INITDATA_CHANNEL_RING_SHARED ||
        ring_record->Backing.CpuAddress == NULL ||
        ring_record->Backing.Mdl == NULL || !ring_record->PrimaryMapped ||
        shared_record->Backing.CpuAddress == NULL ||
        shared_record->Backing.Mdl == NULL || !shared_record->PrimaryMapped ||
        channel->ring_offset > ring_record->Backing.Size ||
        channel->ring_size >
            ring_record->Backing.Size - channel->ring_offset ||
        channel->state_offset > shared_record->Backing.Size ||
        channel->state_size >
            shared_record->Backing.Size - channel->state_offset ||
        ring_record->PrimaryDva > UINT64_MAX - channel->ring_offset ||
        shared_record->PrimaryDva > UINT64_MAX - channel->state_offset)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (ring_record->Backing.CacheType == MmCached)
        KeFlushIoBuffers(ring_record->Backing.Mdl, TRUE, TRUE);
    if (shared_record != ring_record &&
        shared_record->Backing.CacheType == MmCached)
        KeFlushIoBuffers(shared_record->Backing.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    Live->channel = NTASI_AGX_CHAN_EVENT;
    Live->ring.data = (uint8_t *)ring_record->Backing.CpuAddress +
                      channel->ring_offset;
    Live->ring.size = channel->ring_size;
    Live->ring.dva = ring_record->PrimaryDva + channel->ring_offset;
    Live->state.data = (uint8_t *)shared_record->Backing.CpuAddress +
                       channel->state_offset;
    Live->state.size = channel->state_size;
    Live->state.dva = shared_record->PrimaryDva + channel->state_offset;
    status = AgxwQueueCompletionStampViewLocked(
        Adapter, &Live->firmware_stamps);
    if (!NT_SUCCESS(status))
        RtlZeroMemory(Live, sizeof(*Live));
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionDiscardEventTailAfterFirmwareHaltLocked(
    PAGXW_ADAPTER Adapter)
{
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    struct ntasi_agx_ring geometry;
    PAGXW_INITDATA_ALLOCATION shared;
    uint8_t *state;
    uint32_t rptr;
    uint32_t wptr;
    unsigned int subrings = 0u;

    /* Do not turn this into a generic ring reset.  Only a fresh firmware
     * halted observation makes wptr stable while the AP discards old events;
     * after halted=0 firmware may produce again immediately. */
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(
            &Adapter->TdrFirmwareHalted, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) == 0 ||
        !Adapter->AscCpuStarted ||
        !ntasi_asc_cpu_running(&Adapter->AscTransport) ||
        !Adapter->InitdataGraphReady || !Adapter->InitdataPublished ||
        !Adapter->EventChannelReady)
        return STATUS_DEVICE_BUSY;
    if (ntasi_agx_channel_geom(
            &ntasi_agx_ver_g14x, NTASI_AGX_CHAN_EVENT,
            &geometry, &subrings) != NTASI_AGX_OK ||
        subrings != 1u || geometry.count == 0u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    channel = &Adapter->EventChannel;
    shared = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    if (!shared->PrimaryMapped || shared->Backing.CpuAddress == NULL ||
        shared->Backing.Mdl == NULL ||
        channel->state_offset > shared->Backing.Size ||
        channel->state_size >
            shared->Backing.Size - channel->state_offset ||
        channel->state_size <
            NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    if (shared->Backing.CacheType == MmCached)
        KeFlushIoBuffers(shared->Backing.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    state = (uint8_t *)shared->Backing.CpuAddress + channel->state_offset;
    RtlCopyMemory(&rptr, state + NTASI_AGX_CHANSTATE_RPTR, sizeof(rptr));
    RtlCopyMemory(&wptr, state + NTASI_AGX_CHANSTATE_WPTR, sizeof(wptr));
    if (rptr >= geometry.count || wptr >= geometry.count)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    (void)InterlockedExchange(
        &Adapter->CompletionEventBeforeRptr, (LONG)rptr);
    (void)InterlockedExchange(
        &Adapter->CompletionEventBeforeWptr, (LONG)wptr);
    RtlCopyMemory(state + NTASI_AGX_CHANSTATE_RPTR, &wptr, sizeof(wptr));
    KeMemoryBarrier();
    if (shared->Backing.CacheType == MmCached)
        KeFlushIoBuffers(shared->Backing.Mdl, FALSE, TRUE);
    AgxwQueueCompletionTimeoutResetLocked(Adapter);
    return STATUS_SUCCESS;
}

static bool AgxwCompletionPreemptTailPublishReady(
    void *Context, uint32_t *PublishedCount)
{
    PAGXW_PREEMPT_TAIL_CONTEXT context =
        (PAGXW_PREEMPT_TAIL_CONTEXT)Context;
    ULONG published = 0u;
    BOOLEAN pending;

    if (context == NULL || context->Adapter == NULL ||
        PublishedCount == NULL)
        return false;

    (void)InterlockedIncrement(
        &context->Adapter->PreemptCompletionTailAttempts);
    pending = AgxwCompletionRetryPreemptNotificationInternal(
        context->Adapter, FALSE, &published);
    context->PublishedCount = published;
    if (published != 0u) {
        (void)InterlockedIncrement(
            &context->Adapter->PreemptCompletionTailPublishEvents);
        (void)InterlockedExchangeAdd(
            &context->Adapter->PreemptCompletionTailPublishedCount,
            (LONG)published);
    }
    (void)InterlockedExchange(
        &context->Adapter->PreemptCompletionTailPendingAfterPublish,
        pending ? 1 : 0);
    KeMemoryBarrier();
    context->PublishReturned = TRUE;
    *PublishedCount = (uint32_t)published;
    return pending ? true : false;
}

static bool AgxwCompletionPreemptTailRequestDpc(void *Context)
{
    PAGXW_PREEMPT_TAIL_CONTEXT context =
        (PAGXW_PREEMPT_TAIL_CONTEXT)Context;

    if (context == NULL || context->Adapter == NULL)
        return false;
    (void)InterlockedIncrement(
        &context->Adapter->PreemptCompletionTailDpcRequests);
    KeMemoryBarrier();
    if (!context->PublishReturned) {
        (void)InterlockedIncrement(
            &context->Adapter->PreemptCompletionTailOrderFailures);
    } else if (context->PublishedCount != 0u) {
        (void)InterlockedIncrement(
            &context->Adapter->PreemptCompletionTailPublishBeforeDpc);
    }
    if (context->PublishedCount != 0u)
        return AgxwCompletionQueuePreemptDpc(context->Adapter) ? true : false;
    return AgxwCompletionQueueDpc(context->Adapter) ? true : false;
}

typedef struct _AGXW_COMPLETION_LOCK_PERF {
    BOOLEAN Measure;
    LARGE_INTEGER WaitStart;
    LARGE_INTEGER HoldStart;
} AGXW_COMPLETION_LOCK_PERF, *PAGXW_COMPLETION_LOCK_PERF;

static __forceinline VOID AgxwCompletionDeviceLockAcquire(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Out_ PAGXW_COMPLETION_LOCK_PERF Perf)
{
    Perf->Measure = AgxwDiagnosticsCountersEnabled(Adapter);
    Perf->WaitStart.QuadPart = Perf->Measure ?
        KeQueryPerformanceCounter(NULL).QuadPart : 0;
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    Perf->HoldStart.QuadPart = Perf->Measure ?
        KeQueryPerformanceCounter(NULL).QuadPart : 0;
}

static __forceinline VOID AgxwCompletionDeviceLockRelease(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_COMPLETION_LOCK_PERF *Perf)
{
    LARGE_INTEGER hold_end;

    hold_end.QuadPart = Perf->Measure ?
        KeQueryPerformanceCounter(NULL).QuadPart : 0;
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    if (!Perf->Measure)
        return;
    AgxwPerfRecordQpcInterval(
        &Adapter->CompletionPerfDeviceLockWaitCalls,
        &Adapter->CompletionPerfDeviceLockWaitTicks,
        Perf->WaitStart, Perf->HoldStart);
    AgxwPerfRecordQpcInterval(
        &Adapter->CompletionPerfDeviceLockHoldCalls,
        &Adapter->CompletionPerfDeviceLockHoldTicks,
        Perf->HoldStart, hold_end);
}

static NTSTATUS AgxwCompletionDispatchOutcomesOwned(PAGXW_ADAPTER Adapter)
{
    BOOLEAN dpc_needed = FALSE;
    NTSTATUS final_status = STATUS_SUCCESS;

    for (;;) {
        AGXW_COMPLETION_LOCK_PERF lock_perf;
        struct agxw_completion_notification notification;
        uint32_t receipt_target_stamp[NTASI_AGX_QUEUE_PIPE_COUNT];
        uint8_t receipt_pipe_mask = 0u;
        BOOLEAN receipt_snapshot_valid = FALSE;
        BOOLEAN became_idle = FALSE;
        BOOLEAN has_more = FALSE;
        NTSTATUS status;
        int result;

        RtlZeroMemory(&notification, sizeof(notification));
        RtlZeroMemory(
            receipt_target_stamp, sizeof(receipt_target_stamp));
        KeEnterCriticalRegion();
        AgxwCompletionDeviceLockAcquire(Adapter, &lock_perf);
        result = AgxwQueueCompletionNotificationBeginLocked(
            Adapter, &Adapter->CompletionStore, &notification);
        status = STATUS_SUCCESS;
        if (result == AGXW_COMPLETION_OK &&
            !notification.scheduler_notified) {
            int cancel_result;

            /* A native fragmented-page shadow is private GPU backing. Make
             * this token's exact attachment set CPU-visible before dxgkrnl
             * observes its fence. Direct VidMm leaves never entered the set,
             * so their completion path remains allocation- and copy-free. */
            status = AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(
                Adapter, notification.token,
                notification.succeeded ? TRUE : FALSE);
            if (!NT_SUCCESS(status)) {
                cancel_result = agxw_completion_notification_cancel(
                    &Adapter->CompletionStore, &notification);
                if (cancel_result != AGXW_COMPLETION_OK)
                    status = STATUS_DEVICE_HARDWARE_ERROR;
            } else if (notification.succeeded &&
                       notification.fault ==
                           NTASI_AGX_QUEUE_FAULT_NONE &&
                       NT_SUCCESS(AgxwQueueSnapshotBarrierTerminalLocked(
                           Adapter, &notification, receipt_target_stamp,
                           &receipt_pipe_mask))) {
                receipt_snapshot_valid = TRUE;
            }
        } else if (result == AGXW_COMPLETION_OK) {
            (void)InterlockedIncrement(
                &Adapter->CompletionPostNotifyResumeAttempts);
            if (notification.succeeded &&
                notification.fault == NTASI_AGX_QUEUE_FAULT_NONE &&
                NT_SUCCESS(AgxwQueueSnapshotBarrierTerminalLocked(
                    Adapter, &notification, receipt_target_stamp,
                    &receipt_pipe_mask))) {
                receipt_snapshot_valid = TRUE;
            }
        }
        AgxwCompletionDeviceLockRelease(Adapter, &lock_perf);
        KeLeaveCriticalRegion();
        if (result == AGXW_COMPLETION_EMPTY) {
            final_status = STATUS_SUCCESS;
            break;
        }
        if (result != AGXW_COMPLETION_OK) {
            final_status = STATUS_DEVICE_HARDWARE_ERROR;
            break;
        }
        if (!NT_SUCCESS(status)) {
            final_status = status == STATUS_DEVICE_HARDWARE_ERROR
                               ? status : STATUS_RETRY;
            break;
        }

        /* A SetAddress from Triton's outer runtime device may already be
         * waiting on backing written by the nested Honeykrisp device. The
         * finalizer above cleared that allocation's gpu_dirty ownership under
         * DeviceLock; wake the display worker now that it can safely publish
         * the exact same pages to DCP. The helper is a no-op when no flip is
         * queued, so ordinary render completions do not enqueue work. */
        AgxwQueueDisplayFlipWorker(Adapter);

        if (!notification.scheduler_notified) {
            status = AgxwCompletionNotifyScheduler(Adapter, &notification);
            if (!NT_SUCCESS(status)) {
                int cancel_result;

                KeEnterCriticalRegion();
                AgxwCompletionDeviceLockAcquire(Adapter, &lock_perf);
                cancel_result = agxw_completion_notification_cancel(
                    &Adapter->CompletionStore, &notification);
                AgxwCompletionDeviceLockRelease(Adapter, &lock_perf);
                KeLeaveCriticalRegion();
                if (cancel_result != AGXW_COMPLETION_OK) {
                    final_status = STATUS_DEVICE_HARDWARE_ERROR;
                    break;
                }
                /* Keep both outcome and token-owned backing for a later
                 * DPC/work-item retry. */
                final_status = STATUS_RETRY;
                break;
            }
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (void)InterlockedExchange64(
                    &Adapter->LastGpuCompletionQpc,
                    KeQueryPerformanceCounter(NULL).QuadPart);
            }

        }

        KeEnterCriticalRegion();
        AgxwCompletionDeviceLockAcquire(Adapter, &lock_perf);
        if (!notification.scheduler_notified) {
            result =
                agxw_completion_notification_mark_scheduler_notified(
                    &Adapter->CompletionStore, &notification);
            if (result != AGXW_COMPLETION_OK) {
                AgxwCompletionDeviceLockRelease(Adapter, &lock_perf);
                KeLeaveCriticalRegion();
                final_status = STATUS_DEVICE_HARDWARE_ERROR;
                break;
            }
            notification.scheduler_notified = true;
            (void)InterlockedIncrement(
                &Adapter->CompletionPostNotifyMarked);
        }
        status = AgxwQueueSubmitBackingRetireTokenLocked(
            Adapter, notification.token);
        (void)InterlockedExchange(
            &Adapter->CompletionPostNotifyRetireStatus, (LONG)status);
        if (!NT_SUCCESS(status)) {
            (void)InterlockedIncrement(
                &Adapter->CompletionPostNotifyRetireFailures);
            AgxwCompletionDeviceLockRelease(Adapter, &lock_perf);
            KeLeaveCriticalRegion();
            /* The fence/outcome and AcceptedSubmissionCount remain intact,
             * but scheduler_notified prevents callback replay.  Operation
             * release and heap retirement are explicitly retryable in-place. */
            final_status = STATUS_RETRY;
            break;
        }
        result = AgxwQueueCompletionNotificationCommitLocked(
            Adapter, &Adapter->CompletionStore, &notification);
        status = result == AGXW_COMPLETION_OK ? STATUS_SUCCESS :
                                                STATUS_DEVICE_HARDWARE_ERROR;
        if (NT_SUCCESS(status)) {
            LONG accepted = InterlockedDecrement(
                &Adapter->AcceptedSubmissionCount);

            if (accepted < 0) {
                (void)InterlockedExchange(
                    &Adapter->AcceptedSubmissionCount, 0);
                status = STATUS_DEVICE_HARDWARE_ERROR;
            } else if (accepted == 0) {
                became_idle = TRUE;
            }
        }
        if (NT_SUCCESS(status) && receipt_snapshot_valid) {
            status = AgxwQueuePublishBarrierTerminalReceiptsLocked(
                Adapter, &notification, receipt_target_stamp,
                receipt_pipe_mask, TRUE, TRUE);
        }
        if (NT_SUCCESS(status)) {
            has_more = AgxwQueueHasPendingCompletionOutcomeLocked(Adapter);
        }
        AgxwCompletionDeviceLockRelease(Adapter, &lock_perf);
        KeLeaveCriticalRegion();
        if (!NT_SUCCESS(status)) {
            /* NotifyInterrupt cannot be replayed after dxgkrnl accepted it.
             * A post-notify ledger/backing failure is therefore terminal. */
            final_status = STATUS_DEVICE_HARDWARE_ERROR;
            break;
        }
        /* DestroyAllocation can detach an actively borrowed VM read snapshot
         * and defer its allocation until this terminal drops the last
         * submission reference. No later submit or page-table mutation is
         * guaranteed, so completion must provide the corresponding PASSIVE
         * reaper wake. The pending-count test keeps the ordinary terminal path
         * to one uncontended atomic read. */
        if (InterlockedCompareExchange(
                &Adapter->DestroyAllocationPendingCount, 0, 0) != 0) {
            AgxwReapPendingDestroyAllocations(Adapter);
        }
        if (became_idle && InterlockedCompareExchange(
                &Adapter->PreemptNotificationWakePending, 0, 0) != 0) {
            AGXW_PREEMPT_TAIL_CONTEXT tail_context;
            struct agxw_preempt_tail_result tail_result;

            RtlZeroMemory(&tail_context, sizeof(tail_context));
            RtlZeroMemory(&tail_result, sizeof(tail_result));
            tail_context.Adapter = Adapter;
            if (!agxw_preempt_tail_dispatch(
                    true, &tail_context,
                    AgxwCompletionPreemptTailPublishReady,
                    AgxwCompletionPreemptTailRequestDpc,
                    &tail_result)) {
                (void)InterlockedIncrement(
                    &Adapter->PreemptCompletionTailOrderFailures);
                final_status = STATUS_DEVICE_HARDWARE_ERROR;
                break;
            }
            if (!tail_result.publish_attempted ||
                tail_result.published_count !=
                    (uint32_t)tail_context.PublishedCount) {
                (void)InterlockedIncrement(
                    &Adapter->PreemptCompletionTailOrderFailures);
            }
            dpc_needed = FALSE;
        } else {
            dpc_needed = TRUE;
        }
        if (!has_more) {
            final_status = STATUS_SUCCESS;
            break;
        }
    }
    if (dpc_needed) {
        (void)AgxwCompletionQueueDpc(Adapter);
    }
    return final_status;
}

static NTSTATUS AgxwCompletionDispatchOutcomes(PAGXW_ADAPTER Adapter)
{
    NTSTATUS status;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(
            &Adapter->CompletionNotificationDrainOwner, 1, 0) != 0)
        return STATUS_RETRY;
    status = AgxwCompletionDispatchOutcomesOwned(Adapter);
    (void)InterlockedExchange(
        &Adapter->CompletionNotificationDrainOwner, 0);
    return status;
}

/* 0.1.434: name the site.  Four call sites poison the adapter, clear
 * FirmwareBooted and take the whole GPU down; the latched
 * CompletionMessage* only records the message being processed, which in the
 * observed failure was VALID (endpoint 32 = EP_FIRMWARE, payload
 * 0x0042000000000000 = a well-formed RX doorbell per
 * test_agx_cmdstream.c:41).  Without the site there is no way to tell a
 * protocol violation from an event-channel drain failure from a ring-commit
 * failure -- and the consequence is identical and terminal in all three
 * cases: 3.7M gated interrupts, every teardown failing, no presents. */
#define AGXW_POISON_SITE_NOT_DOORBELL   1u
#define AGXW_POISON_SITE_DRAIN_FAILED   2u
#define AGXW_POISON_SITE_COMMIT_FAILED  3u
#define AGXW_POISON_SITE_POLL_DRAIN     4u

static NTSTATUS AgxwCompletionPoisonAcceptedWorkSite(
    PAGXW_ADAPTER Adapter, NTSTATUS Failure, ULONG Site)
{
    AGXW_COMPLETION_LOCK_PERF lock_perf;
    int result;
    NTSTATUS dispatch_status;

    if (Adapter != NULL) {
        (VOID)InterlockedExchange(
            &Adapter->CompletionPoisonSite, (LONG)Site);
        (VOID)InterlockedExchange(
            &Adapter->CompletionPoisonStatus, (LONG)Failure);
    }

    KeEnterCriticalRegion();
    AgxwCompletionDeviceLockAcquire(Adapter, &lock_perf);
    result = AgxwQueueCompletionFailAllLocked(
        Adapter, NTASI_AGX_QUEUE_FAULT_TRANSPORT);
    AgxwCompletionDeviceLockRelease(Adapter, &lock_perf);
    KeLeaveCriticalRegion();
    dispatch_status = result == AGXW_COMPLETION_OK ?
        AgxwCompletionDispatchOutcomes(Adapter) :
        STATUS_DEVICE_HARDWARE_ERROR;
    if (dispatch_status == STATUS_RETRY) {
        /* SynchronizeExecution can fail transiently.  Keep the failed queue
         * outcomes, token-owned backing, and ApplicationRing message live so
         * the worker/DPC retry can still deliver the mandatory GPU-MMU fault
         * notifications. Terminal adapter poison is set only after those
         * irreversible scheduler notifications have drained. */
        return STATUS_RETRY;
    }
    (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
    (void)InterlockedExchange(&Adapter->MailboxPoisoned, 1);
    AgxwNoteFirmwareDown(Adapter);
    return NT_SUCCESS(dispatch_status) ? Failure :
                                        STATUS_DEVICE_HARDWARE_ERROR;
}

/* The Event TIMEOUT recovery handshake runs only in the PASSIVE completion
 * owner while DeviceLock excludes queue teardown.  TDR/lifecycle poison is
 * published atomically without that lock, so revalidate both before and
 * after the bounded firmware halt/resume transaction. */
static BOOLEAN AgxwCompletionTimeoutRecoveryAllowedLocked(
    PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL &&
        Adapter->Started && Adapter->FirmwareBooted &&
        Adapter->AscCpuStarted && !Adapter->Stopping &&
        !Adapter->PnpRetainedStop &&
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->CompletionPoisoned, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->MailboxPoisoned, 0, 0) == 0;
}

static NTSTATUS AgxwCompletionCaptureFirmwareHalted(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    AGXW_UNUSED(Context);
    (void)AgxwSubmitCaptureLastRenderFirmwareHaltedLocked(Adapter);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionDrainAuxiliaryChannelsLocked(
    PAGXW_ADAPTER Adapter)
{
    static const uint32_t channel_ids[3] = {
        NTASI_AGX_INITDATA_CHAN_FWLOG,
        NTASI_AGX_INITDATA_CHAN_KTRACE,
        NTASI_AGX_INITDATA_CHAN_STATS,
    };
    static const uint32_t expected_subchannels[3] = { 6u, 1u, 1u };
    static const uint32_t expected_message_counts[3] = {
        0x100u, 0x200u, 0x100u,
    };
    static const uint32_t expected_message_sizes[3] = {
        0x38u, 0x38u, 0x40u,
    };
    struct auxiliary_plan {
        volatile uint8_t *state;
        const uint8_t *ring_base;
        size_t ring_bytes;
        uint32_t message_size;
        uint32_t message_count;
        uint32_t channel_id;
        uint32_t subchannel;
        struct agxw_rx_ring_discard discard;
    } plans[8];
    PAGXW_INITDATA_ALLOCATION shared;
    BOOLEAN advanced = FALSE;
    BOOLEAN saw_power_off = FALSE;
    uint32_t plan_count = 0u;
    uint32_t channel_index;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Adapter->InitdataGraphReady || !Adapter->InitdataPublished ||
        !Adapter->EventChannelReady) {
        ULONG latch = 0u;

        if (!Adapter->InitdataGraphReady) latch |= 1u;
        if (!Adapter->InitdataPublished) latch |= 2u;
        if (!Adapter->EventChannelReady) latch |= 4u;
        return (NTSTATUS)(AGXW_STATUS_EVENT_LATCH_BASE | latch);
    }
    if (!Adapter->AuxiliaryRxChannelsReady)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    shared = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    if (!shared->PrimaryMapped || shared->Backing.CpuAddress == NULL ||
        shared->Backing.Mdl == NULL ||
        shared->Backing.CacheType != MmNonCached)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    KeMemoryBarrier();
    (VOID)InterlockedIncrement64(&Adapter->AuxiliaryRxDrainCalls);

    for (channel_index = 0u; channel_index < 3u; channel_index++) {
        const struct ntasi_agx_initdata_channel_layout_entry *channel =
            &Adapter->AuxiliaryRxChannels[channel_index];
        uint32_t subchannel;

        const size_t subchannel_ring_bytes =
            (size_t)expected_message_counts[channel_index] *
            (size_t)expected_message_sizes[channel_index];

        if (channel->ring_access !=
                NTASI_AGX_INITDATA_CHANNEL_RING_SHARED ||
            channel->state_offset > shared->Backing.Size ||
            channel->state_size >
                shared->Backing.Size - channel->state_offset ||
            channel->state_size !=
                (size_t)expected_subchannels[channel_index] *
                    NTASI_AGX_CHANSTATE_SIZE ||
            channel->ring_offset > shared->Backing.Size ||
            channel->ring_size >
                shared->Backing.Size - channel->ring_offset ||
            channel->ring_size !=
                subchannel_ring_bytes *
                    (size_t)expected_subchannels[channel_index] ||
            channel->subchannels != expected_subchannels[channel_index] ||
            channel->message_count !=
                expected_message_counts[channel_index] ||
            channel->message_size !=
                expected_message_sizes[channel_index]) {
            (VOID)InterlockedExchange(
                &Adapter->AuxiliaryRxLastFailureStatus,
                AGXW_RX_RING_ERR_GEOMETRY);
            (VOID)InterlockedExchange(
                &Adapter->AuxiliaryRxLastFailureChannel,
                (LONG)channel_ids[channel_index]);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }

        for (subchannel = 0u; subchannel < channel->subchannels;
             subchannel++) {
            struct auxiliary_plan *plan;
            int result;

            if (plan_count >= RTL_NUMBER_OF(plans))
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            plan = &plans[plan_count];
            plan->state =
                (volatile uint8_t *)shared->Backing.CpuAddress +
                channel->state_offset +
                (size_t)subchannel * NTASI_AGX_CHANSTATE_SIZE;
            plan->ring_base =
                (const uint8_t *)shared->Backing.CpuAddress +
                channel->ring_offset +
                (size_t)subchannel * subchannel_ring_bytes;
            plan->ring_bytes = subchannel_ring_bytes;
            plan->message_size = channel->message_size;
            plan->message_count = channel->message_count;
            plan->channel_id = channel_ids[channel_index];
            plan->subchannel = subchannel;
            result = agxw_rx_ring_plan_sampled_prefix(
                plan->state, NTASI_AGX_CHANSTATE_SIZE,
                plan->message_count, &plan->discard);

            if (result < 0) {
                (VOID)InterlockedExchange(
                    &Adapter->AuxiliaryRxLastFailureStatus, (LONG)result);
                (VOID)InterlockedExchange(
                    &Adapter->AuxiliaryRxLastFailureChannel,
                    (LONG)plan->channel_id);
                (VOID)InterlockedExchange(
                    &Adapter->AuxiliaryRxLastFailureSubchannel,
                    (LONG)plan->subchannel);
                (VOID)InterlockedExchange(
                    &Adapter->AuxiliaryRxLastFailureRptr,
                    (LONG)plan->discard.before_rptr);
                (VOID)InterlockedExchange(
                    &Adapter->AuxiliaryRxLastFailureWptr,
                    (LONG)plan->discard.observed_wptr);
                return result == AGXW_RX_RING_ERR_POINTER ?
                    STATUS_DEVICE_PROTOCOL_ERROR :
                    STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            plan_count++;
        }
    }

    for (channel_index = 0u; channel_index < plan_count; channel_index++) {
        struct auxiliary_plan *plan = &plans[channel_index];
        int result;

        /* Inspect the sampled STATS ring window before advancing rptr, so
         * firmware cannot overwrite those entries concurrently while we scan
         * for StatsMsg::PowerOff. */
        if (plan->channel_id == NTASI_AGX_INITDATA_CHAN_STATS &&
            plan->discard.advanced != 0u &&
            agxw_stats_ring_has_power_off(
                plan->ring_base, plan->ring_bytes, plan->message_size,
                plan->message_count, plan->discard.before_rptr,
                plan->discard.advanced)) {
            saw_power_off = TRUE;
        }
        result = agxw_rx_ring_commit_sampled_prefix(
            plan->state, NTASI_AGX_CHANSTATE_SIZE,
            plan->message_count, &plan->discard);

        if (result < 0) {
            (VOID)InterlockedExchange(
                &Adapter->AuxiliaryRxLastFailureStatus, (LONG)result);
            (VOID)InterlockedExchange(
                &Adapter->AuxiliaryRxLastFailureChannel,
                (LONG)plan->channel_id);
            (VOID)InterlockedExchange(
                &Adapter->AuxiliaryRxLastFailureSubchannel,
                (LONG)plan->subchannel);
            (VOID)InterlockedExchange(
                &Adapter->AuxiliaryRxLastFailureRptr,
                (LONG)plan->discard.before_rptr);
            (VOID)InterlockedExchange(
                &Adapter->AuxiliaryRxLastFailureWptr,
                (LONG)plan->discard.observed_wptr);
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if (result == AGXW_RX_RING_EMPTY)
            continue;

        advanced = TRUE;
        if (plan->channel_id == NTASI_AGX_INITDATA_CHAN_FWLOG) {
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AuxiliaryRxFwLogMessages,
                (LONG64)plan->discard.advanced);
        } else if (plan->channel_id == NTASI_AGX_INITDATA_CHAN_KTRACE) {
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AuxiliaryRxKTraceMessages,
                (LONG64)plan->discard.advanced);
        } else {
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AuxiliaryRxStatsMessages,
                (LONG64)plan->discard.advanced);
        }
    }

    KeMemoryBarrier();
    if (saw_power_off)
        AgxwQueueNoteFirmwarePowerOffLocked(Adapter);
    if (!advanced)
        (VOID)InterlockedIncrement64(&Adapter->AuxiliaryRxEmptyCalls);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwCompletionDrainEventChannelOwned(
    PAGXW_ADAPTER Adapter, BOOLEAN DrainAuxiliary)
{
    NTSTATUS status;

    for (;;) {
        AGXW_COMPLETION_LOCK_PERF lock_perf;
        struct ntasi_agx_event_channel_live live;
        AGXW_COMPLETION_TIMEOUT_ACTION timeout_action =
            AgxwCompletionTimeoutApply;
        BOOLEAN timeout_deferred = FALSE;
        BOOLEAN timeout_discarded = FALSE;
        BOOLEAN timeout_recovery_raced = FALSE;
        BOOLEAN has_pending_outcomes = FALSE;
        ULONG batch_count = 0u;
        int result = AGXW_COMPLETION_EMPTY;

        KeEnterCriticalRegion();
        AgxwCompletionDeviceLockAcquire(Adapter, &lock_perf);
        status = DrainAuxiliary ?
            AgxwCompletionDrainAuxiliaryChannelsLocked(Adapter) :
            STATUS_SUCCESS;
        DrainAuxiliary = FALSE;
        if (NT_SUCCESS(status))
            status = AgxwCompletionEventLiveLocked(Adapter, &live);
        if (NT_SUCCESS(status)) {
            while (batch_count < 16u) {
                BOOLEAN is_flag_event = FALSE;

                result = AgxwQueueCompletionEventPrepareLocked(
                    Adapter, &live, &Adapter->CompletionStore,
                    &Adapter->CompletionTransaction);
                (void)InterlockedExchange(
                    &Adapter->CompletionEventPrepareResult, (LONG)result);
                if (result != AGXW_COMPLETION_OK) {
                    /* No event to consume. Sampling every pipe here reads
                     * uncached memory under DeviceLock. Fault and TDR paths
                     * capture their own progress independently. */
                    if (result == AGXW_COMPLETION_EMPTY && batch_count == 0u &&
                        AgxwDiagnosticsCaptureEnabled(Adapter) &&
                        InterlockedCompareExchange(
                            &Adapter->AcceptedSubmissionCount, 0, 0) > 0) {
                        (void)AgxwQueueCaptureCompletionProgressLocked(
                            Adapter, NULL);
                    }
                    break;
                }
                is_flag_event =
                    Adapter->CompletionTransaction.drain.result.kind ==
                    NTASI_AGX_EVENT_FLAG;
                result = AgxwQueueCompletionTimeoutActionLocked(
                    Adapter, &live, &Adapter->CompletionTransaction,
                    &timeout_action);
                if (result == AGXW_COMPLETION_OK &&
                    timeout_action == AgxwCompletionTimeoutRecover) {
                    AGXW_RECOVERY_REPORT recovery_report;
                    NTSTATUS recovery_status;

                    RtlZeroMemory(
                        &recovery_report, sizeof(recovery_report));
                    if (!AgxwCompletionTimeoutRecoveryAllowedLocked(
                            Adapter)) {
                        result = agxw_completion_event_abort(
                            &Adapter->CompletionTransaction);
                        timeout_recovery_raced =
                            result == AGXW_COMPLETION_OK ? TRUE : FALSE;
                    } else {
                        recovery_status = AgxwRecoveryHaltResume(
                            Adapter, AgxwCompletionCaptureFirmwareHalted,
                            NULL, &recovery_report);
                        AgxwQueueCompletionTimeoutRecoveryResultLocked(
                            Adapter, recovery_status, &recovery_report);
                        if (!AgxwCompletionTimeoutRecoveryAllowedLocked(
                                Adapter)) {
                            result = agxw_completion_event_abort(
                                &Adapter->CompletionTransaction);
                            timeout_recovery_raced =
                                result == AGXW_COMPLETION_OK ? TRUE : FALSE;
                        } else if (NT_SUCCESS(recovery_status) &&
                                   recovery_report.Succeeded != FALSE) {
                            result = agxw_completion_event_abort(
                                &Adapter->CompletionTransaction);
                            timeout_deferred =
                                result == AGXW_COMPLETION_OK ? TRUE : FALSE;
                        } else {
                            AgxwQueueCompletionTimeoutResetLocked(Adapter);
                            (void)AgxwQueueCaptureCompletionProgressLocked(
                                Adapter,
                                &Adapter->CompletionTransaction);
                            result = AgxwQueueCompletionEventApplyLocked(
                                Adapter, &live,
                                &Adapter->CompletionStore,
                                &Adapter->CompletionTransaction);
                        }
                    }
                    break;
                } else if (result == AGXW_COMPLETION_OK &&
                           timeout_action == AgxwCompletionTimeoutDefer) {
                    result = agxw_completion_event_abort(
                        &Adapter->CompletionTransaction);
                    timeout_deferred =
                        result == AGXW_COMPLETION_OK ? TRUE : FALSE;
                    break;
                } else if (result == AGXW_COMPLETION_OK &&
                           timeout_action ==
                               AgxwCompletionTimeoutDiscard) {
                    result = AgxwQueueCompletionTimeoutDiscardLocked(
                        Adapter, &live,
                        &Adapter->CompletionTransaction);
                    timeout_discarded =
                        result == AGXW_COMPLETION_OK ? TRUE : FALSE;
                    break;
                } else if (result == AGXW_COMPLETION_OK) {
                    (void)AgxwQueueCaptureCompletionProgressLocked(
                        Adapter, &Adapter->CompletionTransaction);
                    result = AgxwQueueCompletionEventApplyLocked(
                        Adapter, &live, &Adapter->CompletionStore,
                        &Adapter->CompletionTransaction);
                    if (result != AGXW_COMPLETION_OK)
                        break;
                    batch_count++;
                    if (!is_flag_event)
                        break;
                } else {
                    break;
                }
            }
        } else {
            result = AGXW_COMPLETION_ERR_EVENT;
        }
        has_pending_outcomes =
            AgxwQueueHasPendingCompletionOutcomeLocked(Adapter);
        AgxwCompletionDeviceLockRelease(Adapter, &lock_perf);
        KeLeaveCriticalRegion();
        /* A batch may end on a deferred timeout after earlier FLAGs
         * committed. Dispatch those fences before returning STATUS_RETRY. */
        if (has_pending_outcomes) {
            NTSTATUS dispatch_status =
                AgxwCompletionDispatchOutcomes(Adapter);
            if (!NT_SUCCESS(dispatch_status))
                return dispatch_status;
        }
        if (timeout_recovery_raced)
            return STATUS_RETRY;
        if (timeout_deferred) {
            if (!AgxwCompletionArmHardwarePoll(Adapter) &&
                !Adapter->Stopping && !Adapter->PnpRetainedStop &&
                Adapter->Started &&
                InterlockedCompareExchange(
                    &Adapter->AcceptedSubmissionCount, 0, 0) > 0)
                return STATUS_DEVICE_HARDWARE_ERROR;
            return STATUS_RETRY;
        }
        if (timeout_discarded)
            continue;
        if (result == AGXW_COMPLETION_EMPTY)
            return STATUS_SUCCESS;
        if (result != AGXW_COMPLETION_OK)
            return NT_SUCCESS(status) ? STATUS_DEVICE_PROTOCOL_ERROR : status;
    }
}

/* A drain that cannot run YET is not a protocol violation.
 *
 * AgxwCompletionEventLiveLocked() answers STATUS_DEVICE_NOT_READY purely from
 * three adapter latches -- InitdataGraphReady, InitdataPublished,
 * EventChannelReady -- so it means "the event channel is not published on this
 * adapter right now", never "the firmware misbehaved". Yet a doorbell that
 * arrives before the channel is latched (or while a stop is retiring it) went
 * straight to AGXW_POISON_SITE_DRAIN_FAILED, which sets MailboxPoisoned and
 * takes FirmwareBooted down for the rest of the session. Everything after that
 * is collateral: every DxgkDdiCreateAllocation then fails the FirmwareBooted
 * arm of AgxwMemoryAdapterReady() and returns STATUS_INVALID_PARAMETER, which
 * the runtime reads as "your arguments are wrong" and retries forever, so DWM
 * composes nothing and we blit a black frame that measures perfect end to end.
 * Measured: POISON_SITE site=2 status=0xC00000A3, FIRMWARE_DOWN count=2,
 * CREATE_ALLOCATION_FAILURE count=100 stage=1 reason=0x10 (no_firmware).
 *
 * Treat it as retryable and come back, exactly like the existing STATUS_RETRY
 * arm. The streak bound keeps a genuinely dead adapter from retrying forever:
 * a channel that never publishes still poisons, just not on the first tick.
 */
#define AGXW_COMPLETION_NOT_READY_LIMIT 256u

static BOOLEAN AgxwCompletionDrainNotReadyIsIdle(NTSTATUS Status);

/* Is this "not ready" the absence of a consumer rather than a failure?
 *
 * The queue-backend and event-latch families say the event channel is not
 * published on this adapter right now. With no D3D client there IS no channel
 * and there never will be until one arrives, so this is the ordinary idle
 * state of a GPU nobody is using yet -- not a symptom of anything wrong.
 *
 * Measured: 0xE0A10008, arm bit 8, state->Events == NULL, with Enabled set and
 * Poisoned clear. */
static BOOLEAN AgxwCompletionDrainNotReadyIsIdle(NTSTATUS Status)
{
    return AGXW_STATUS_IS_EVENT_LATCH(Status) ||
           AGXW_STATUS_IS_QUEUE_BACKEND(Status);
}

static BOOLEAN AgxwCompletionDrainNotReadyIsRetryable(
    PAGXW_ADAPTER Adapter, NTSTATUS Status)
{
    LONG streak;

    if (Adapter == NULL ||
        (Status != STATUS_DEVICE_NOT_READY &&
         !AGXW_STATUS_IS_EVENT_LATCH(Status) &&
         !AGXW_STATUS_IS_QUEUE_BACKEND(Status)))
        return FALSE;
    (VOID)InterlockedIncrement(&Adapter->CompletionDrainNotReadyCount);
    streak = InterlockedIncrement(&Adapter->CompletionDrainNotReadyStreak);
    /* The streak bound must NEVER expire on the idle families, and this is the
     * deadlock the comment above only half-anticipated. It reasoned that "a
     * channel that never publishes still poisons, just not on the first tick".
     * But a channel that never publishes is exactly what an adapter with no
     * client looks like, so the bound is guaranteed to expire on an idle
     * desktop -- and everything the comment lists as collateral then happens:
     * MailboxPoisoned, FirmwareBooted down, every CreateAllocation refused on
     * the no-firmware arm, no client can ever be created, and the channel can
     * therefore never publish. The adapter kills itself for being idle and
     * makes the condition permanent.
     *
     * Measured on 0.1.736: DRAIN_NOT_READY streak=257 against a limit of 256,
     * mailbox_drain_fail_status=0xE0A10008 (Events == NULL), FIRMWARE_DOWN
     * count=1, mailbox_poisoned=1, and D3D11CreateDevice returning E_FAIL with
     * feature level 0 so DWM fell back to WARP and composed through CDD.
     *
     * Waiting forever is correct here and costs nothing: the message stays in
     * the ring, the hardware poll is re-armed, and the drain resumes the
     * moment a client publishes a channel. A genuine transport fault does not
     * come through these families, so it still poisons on the old bound. */
    if (AgxwCompletionDrainNotReadyIsIdle(Status)) {
        (void)AgxwCompletionArmHardwarePoll(Adapter);
        return TRUE;
    }
    if ((uint32_t)streak > AGXW_COMPLETION_NOT_READY_LIMIT)
        return FALSE;
    (void)AgxwCompletionArmHardwarePoll(Adapter);
    return TRUE;
}

static NTSTATUS AgxwCompletionDrainApplicationRingOwned(
    PAGXW_ADAPTER Adapter)
{
    struct ntasi_asc_message message;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(
            &Adapter->CompletionPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;

    while (AgxwApplicationRingPeek(Adapter, &message)) {
        NTSTATUS status;

        (void)InterlockedExchange(
            &Adapter->CompletionMessageEndpoint, (LONG)message.endpoint);
        (void)InterlockedExchange(
            &Adapter->CompletionMessagePayloadLow, (LONG)message.payload);
        (void)InterlockedExchange(
            &Adapter->CompletionMessagePayloadHigh,
            (LONG)(message.payload >> 32));

        if (message.endpoint != NTASI_AGX_EP_FIRMWARE ||
            !ntasi_agx_msg_is_rx_doorbell(message.payload))
            return AgxwCompletionPoisonAcceptedWorkSite(
                Adapter, STATUS_DEVICE_PROTOCOL_ERROR,
                AGXW_POISON_SITE_NOT_DOORBELL);
        status = AgxwCompletionDrainEventChannelOwned(Adapter, TRUE);
        if (status == STATUS_RETRY)
            return status;
        if (AgxwCompletionDrainNotReadyIsIdle(status)) {
            /* No event channel is published, so RETAINING this doorbell is
             * meaningless and eventually fatal. A doorbell says "the firmware
             * advanced event stamps, go look"; with no channel there are no
             * stamps we track and nothing to look at. Holding it only fills
             * the ring, and 0.1.737 measured exactly that: the streak fix
             * stopped the 256-tick poison and the ring overflowed instead,
             * mailbox_overflow=1 with streak=2910, which poisoned the mailbox
             * and took firmware down all the same.
             *
             * Consume it. The ring drains, the adapter stays alive while
             * nothing is using it, and the first doorbell after a client
             * publishes a channel drains normally. This is the same
             * ignorable-and-logged discipline the dcpep runtime already
             * applies to foreign endpoints. */
            (VOID)InterlockedIncrement(
                &Adapter->CompletionDrainNotReadyCount);
            if (!AgxwApplicationRingCommit(Adapter, &message))
                return AgxwCompletionPoisonAcceptedWorkSite(
                    Adapter, STATUS_DEVICE_PROTOCOL_ERROR,
                    AGXW_POISON_SITE_COMMIT_FAILED);
            continue;
        }
        if (AgxwCompletionDrainNotReadyIsRetryable(Adapter, status))
            return STATUS_RETRY;
        if (!NT_SUCCESS(status))
            return AgxwCompletionPoisonAcceptedWorkSite(
                Adapter, status, AGXW_POISON_SITE_DRAIN_FAILED);
        (VOID)InterlockedExchange(
            &Adapter->CompletionDrainNotReadyStreak, 0);
        if (!AgxwApplicationRingCommit(Adapter, &message))
            return AgxwCompletionPoisonAcceptedWorkSite(
                Adapter, STATUS_DEVICE_PROTOCOL_ERROR,
                AGXW_POISON_SITE_COMMIT_FAILED);
    }

    /* Firmware may advance Event stamps without delivering a distinct RX
     * doorbell (or may coalesce it with one already drained).  The owner
     * ledger is the durable reason to poll; never infer completion from work
     * queue cursors and never fabricate a scheduler fence. */
    if (InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) > 0) {
        NTSTATUS status = AgxwCompletionDrainEventChannelOwned(
            Adapter, FALSE);

        (void)InterlockedIncrement(&Adapter->HardwareCompletionPollDrainCount);
        if (status == STATUS_RETRY) {
            /* RETRY means "come back later" -- but this poll timer is the sole
             * drain when the firmware advances an Event stamp without an RX
             * doorbell (the mailbox worker only re-queues a DPC when the ring
             * is non-empty).  Re-arm before returning, or a single transient
             * RETRY strands every outstanding completion forever and wedges the
             * serialized node (the "poll timer is the sole drain" class already
             * seen on this hardware). */
            (void)AgxwCompletionArmHardwarePoll(Adapter);
            return status;
        }
        if (AgxwCompletionDrainNotReadyIsRetryable(Adapter, status))
            return STATUS_RETRY;
        if (!NT_SUCCESS(status))
            return AgxwCompletionPoisonAcceptedWorkSite(
                Adapter, status, AGXW_POISON_SITE_POLL_DRAIN);
        (VOID)InterlockedExchange(
            &Adapter->CompletionDrainNotReadyStreak, 0);
        if (InterlockedCompareExchange(
                &Adapter->AcceptedSubmissionCount, 0, 0) > 0)
            (void)AgxwCompletionArmHardwarePoll(Adapter);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionDrainApplicationRing(PAGXW_ADAPTER Adapter)
{
    NTSTATUS status;
    LONG application_head;
    LONG application_tail;
    LONG accepted_submissions;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    application_head = InterlockedCompareExchange(
        &Adapter->ApplicationRingHead, 0, 0);
    application_tail = InterlockedCompareExchange(
        &Adapter->ApplicationRingTail, 0, 0);
    accepted_submissions = InterlockedCompareExchange(
        &Adapter->AcceptedSubmissionCount, 0, 0);
    if (!agxw_completion_drain_has_demand(
            (uint32_t)application_head, (uint32_t)application_tail,
            (uint32_t)accepted_submissions)) {
        return STATUS_SUCCESS;
    }
    (void)InterlockedIncrement(
        &Adapter->ApplicationCompletionDrainEntryCount);
    if (InterlockedCompareExchange(
            &Adapter->ApplicationCompletionDrainOwner, 1, 0) != 0) {
        (void)InterlockedIncrement(
            &Adapter->ApplicationCompletionDrainOwnerBusyCount);
        return STATUS_RETRY;
    }
    (void)InterlockedIncrement(
        &Adapter->ApplicationCompletionDrainOwnedCount);
    status = AgxwCompletionDrainApplicationRingOwned(Adapter);
    (void)InterlockedIncrement(
        &Adapter->ApplicationCompletionDrainExitCount);
    AgxwMailboxCompletionProgress(Adapter);
    /* The owner bit is also the Stop/Remove lifetime reference. Everything
     * above, including the mailbox wake publication, must precede this final
     * adapter access. */
    (void)InterlockedExchange(
        &Adapter->ApplicationCompletionDrainOwner, 0);
    return status;
}

static uint64_t AgxwLegacyNotificationPack(
    uint32_t FenceId, BOOLEAN Fault, BOOLEAN Paging)
{
    return agxw_scheduler_notification_pack(
        FenceId, Fault ? true : false, Paging ? true : false);
}

static BOOLEAN AgxwLegacyNotificationEnqueue(
    PAGXW_ADAPTER Adapter, uint64_t Packed, BOOLEAN AllowDuringQuiesce,
    BOOLEAN *DrainOwned)
{
    KIRQL old_irql;
    BOOLEAN queued = FALSE;

    if (Adapter == NULL || DrainOwned == NULL ||
        (Packed & AGXW_SCHEDULER_NOTIFICATION_VALID) == 0u)
        return FALSE;
    *DrainOwned = FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    /* Test the reset gate while owning the same lock as abandonment's ring
     * filter. A producer that observed the old epoch must either publish
     * before the filter acquires this lock, or observe quiescence and fail;
     * it cannot append a stale nonpaging terminal after the filter. */
    if (!Adapter->Stopping && !Adapter->PnpRetainedStop &&
        Adapter->Started && (AllowDuringQuiesce ||
         InterlockedCompareExchange(
             &Adapter->MailboxQuiescing, 0, 0) == 0) &&
        Adapter->LegacySchedulerCount <
        AGXW_LEGACY_NOTIFICATION_CAPACITY) {
        Adapter->LegacySchedulerNotifications[
            Adapter->LegacySchedulerTail] = Packed;
        Adapter->LegacySchedulerTail =
            (Adapter->LegacySchedulerTail + 1u) %
            AGXW_LEGACY_NOTIFICATION_CAPACITY;
        WriteULongRelease(&Adapter->LegacySchedulerCount,
                          Adapter->LegacySchedulerCount + 1u);
        (void)InterlockedIncrement(&Adapter->LegacyNotifyEnqueued);
        *DrainOwned = AgxwLegacyDrainAcquireOrWake(Adapter);
        queued = TRUE;
    } else {
        (void)InterlockedIncrement(&Adapter->LegacyNotifyRefused);
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    /* A refused enqueue is a scheduler fence that will never be reported.
     * dxgkrnl has no other way to learn the packet finished, so it waits the
     * full TDR timeout -- with nothing outstanding on the GPU side, which is
     * exactly the signature measured on 2026-08-19 (paging fence 203 accepted,
     * last_completed_fence 202, tdr_fence_census_outstanding 0). */
    return queued;
}

static BOOLEAN AgxwLegacyNotificationPeek(
    PAGXW_ADAPTER Adapter, uint64_t *Packed)
{
    KIRQL old_irql;
    BOOLEAN present = FALSE;

    if (Adapter == NULL || Packed == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    if (Adapter->LegacySchedulerCount != 0u) {
        *Packed = Adapter->LegacySchedulerNotifications[
            Adapter->LegacySchedulerHead];
        present = TRUE;
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return present;
}

static BOOLEAN AgxwLegacyNotificationPopExact(
    PAGXW_ADAPTER Adapter, uint64_t Packed)
{
    KIRQL old_irql;
    BOOLEAN popped = FALSE;

    if (Adapter == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    if (Adapter->LegacySchedulerCount != 0u &&
        Adapter->LegacySchedulerNotifications[
            Adapter->LegacySchedulerHead] == Packed) {
        Adapter->LegacySchedulerNotifications[
            Adapter->LegacySchedulerHead] = 0u;
        Adapter->LegacySchedulerHead =
            (Adapter->LegacySchedulerHead + 1u) %
            AGXW_LEGACY_NOTIFICATION_CAPACITY;
        WriteULongRelease(&Adapter->LegacySchedulerCount,
                          Adapter->LegacySchedulerCount - 1u);
        popped = TRUE;
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return popped;
}

/* LegacySchedulerDrainOwner must be owned by the caller. */
static BOOLEAN AgxwLegacyNotificationRetainPagingOwned(
    PAGXW_ADAPTER Adapter, BOOLEAN *RetainedPaging)
{
    KIRQL old_irql;
    uint32_t retained_head;
    uint32_t retained_tail;
    uint32_t retained_count = 0u;
    BOOLEAN valid;

    if (Adapter == NULL || RetainedPaging == NULL ||
        (InterlockedCompareExchange(
             &Adapter->LegacySchedulerDrainOwner, 0, 0) &
         AGXW_LEGACY_DRAIN_ACTIVE) == 0)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    valid = agxw_scheduler_notification_retain_paging(
                Adapter->LegacySchedulerNotifications,
                AGXW_LEGACY_NOTIFICATION_CAPACITY,
                Adapter->LegacySchedulerHead,
                Adapter->LegacySchedulerCount,
                &retained_head, &retained_tail, &retained_count) ?
                TRUE : FALSE;
    if (valid) {
        Adapter->LegacySchedulerHead = retained_head;
        Adapter->LegacySchedulerTail = retained_tail;
        WriteULongRelease(&Adapter->LegacySchedulerCount, retained_count);
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    *RetainedPaging = valid && retained_count != 0u;
    return valid;
}

static BOOLEAN AgxwLegacyDrainReleaseCheckWake(PAGXW_ADAPTER Adapter)
{
    LONG state;
    BOOLEAN had_wake = FALSE;

    if (Adapter == NULL)
        return FALSE;
    for (;;) {
        state = InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 0, 0);
        if ((state & AGXW_LEGACY_DRAIN_WAKE) != 0)
            had_wake = TRUE;
        if (InterlockedCompareExchange(
                &Adapter->LegacySchedulerDrainOwner, 0, state) == state)
            return had_wake;
    }
}

static BOOLEAN AgxwCompletionWakeLegacyAndRelease(PAGXW_ADAPTER Adapter)
{
    if (AgxwUsesAgx3Backend(Adapter) &&
        AgxwCompletionThreadRunning(Adapter)) {
        AGXW_POLL_WORK_CLAIM claim =
            AgxwCompletionClaimHardwarePollWorker(Adapter);
        if (claim != AGXW_POLL_WORK_NONE) {
            /* HardwareCompletionPollWorkQueued is now non-zero (1 or 2),
             * preserving StopDevice's quiesce visibility across the release
             * of LegacySchedulerDrainOwner. Release ACTIVE BEFORE signalling
             * the priority-16 worker thread so it cannot preempt us and
             * observe LegacySchedulerDrainOwner == ACTIVE. */
            BOOLEAN wake_again = AgxwLegacyDrainReleaseCheckWake(Adapter);
            AgxwCompletionDispatchHardwarePollClaim(
                Adapter, claim, IO_NO_INCREMENT);
            if (wake_again &&
                ReadULongAcquire(&Adapter->LegacySchedulerCount) != 0u)
                (void)AgxwCompletionQueueHardwarePollWorker(Adapter);
            return TRUE;
        }
    }
    {
        BOOLEAN armed = AgxwCompletionArmDeferred(Adapter);
        AgxwLegacyDrainRelease(Adapter);
        return armed;
    }
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionEnqueueImmediateFence(
    PAGXW_ADAPTER Adapter, UINT SubmissionFenceId, BOOLEAN Fault)
{
    BOOLEAN drain_owned;
    uint64_t packed;

    if (Adapter == NULL || Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->Started ||
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) != 0)
        return FALSE;
    packed = AgxwLegacyNotificationPack(
        SubmissionFenceId, Fault, FALSE);
    if (!AgxwLegacyNotificationEnqueue(
            Adapter, packed, FALSE, &drain_owned))
        return FALSE;
    if (!drain_owned)
        return TRUE;
    /* Never call DxgkCbNotifyInterrupt reentrantly from a submission DDI. On
     * G17 with the dedicated priority-16 completion thread running, wake that
     * thread directly (<= DISPATCH_LEVEL safe) instead of waiting 500 us on
     * SchedulerCompletionExTimer; keep the timer as fallback. */
    return AgxwCompletionWakeLegacyAndRelease(Adapter);
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionEnqueuePagingFence(
    PAGXW_ADAPTER Adapter, UINT SubmissionFenceId, BOOLEAN Fault)
{
    BOOLEAN armed;
    BOOLEAN drain_owned;
    uint64_t packed;

    /* BuildPagingBuffer already performed this operation on the CPU.  Its
     * scheduler terminal is legal while ResetFromTimeout has firmware and
     * mailbox traffic quiesced: RestoreFromPurge cannot finish (and therefore
     * cannot reach RestartFromTimeout) until this exact fence is reported.
     * StopDevice remains the lifetime boundary. */
    if (Adapter == NULL || Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->Started)
        return FALSE;
    (void)InterlockedExchange64(
        &Adapter->PagingLastActivityTick, (LONG64)KeQueryInterruptTime());
    packed = AgxwLegacyNotificationPack(
        SubmissionFenceId, Fault, TRUE);
    if (!AgxwLegacyNotificationEnqueue(
            Adapter, packed, TRUE, &drain_owned))
        return FALSE;
    if (!drain_owned)
        return TRUE;
    /* Keep paging completions behind the quiet-window timer rather than
     * immediately waking the high-priority completion thread, so DMA_COMPLETED
     * cannot race dxgmms2's trailing CPU-only paging ops or monitored-fence
     * attachment. */
    armed = AgxwCompletionArmDeferredWithDelay(
        Adapter, FALSE, AGXW_PAGING_QUIET_WINDOW_100NS);
    AgxwLegacyDrainRelease(Adapter);
    return armed;
}

static NTSTATUS AgxwLegacyNotificationTry(
    PAGXW_ADAPTER Adapter, uint64_t Packed)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA data;
    uint32_t fence_id = (uint32_t)Packed;

    if (Adapter == NULL ||
        (Packed & AGXW_SCHEDULER_NOTIFICATION_VALID) == 0u)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&data, sizeof(data));
    if ((Packed & AGXW_SCHEDULER_NOTIFICATION_FAULT) == 0u) {
        data.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        data.DmaCompleted.SubmissionFenceId = fence_id;
        data.DmaCompleted.NodeOrdinal = 0u;
        data.DmaCompleted.EngineOrdinal = 0u;
    } else {
        if (InterlockedIncrement(&Adapter->CompletionFaultReports) == 1) {
            (void)InterlockedExchange(
                &Adapter->CompletionFirstFaultFence, (LONG)fence_id);
            (void)InterlockedExchange(
                &Adapter->CompletionFirstFaultReason,
                (LONG)NTASI_AGX_QUEUE_FAULT_TRANSPORT);
        }
        AgxwCompletionBuildPageFault(
            &data, fence_id, NTASI_AGX_QUEUE_FAULT_TRANSPORT, FALSE, 0u);
    }
    {
        return AgxwCompletionSynchronize(Adapter, &data, NULL);
    }
}

static BOOLEAN AgxwLegacyDrainAcquireOrWake(PAGXW_ADAPTER Adapter)
{
    LONG state;

    if (Adapter == NULL)
        return FALSE;
    for (;;) {
        LONG desired;

        state = InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 0, 0);
        desired = (state & AGXW_LEGACY_DRAIN_ACTIVE) != 0
            ? state | AGXW_LEGACY_DRAIN_WAKE
            : AGXW_LEGACY_DRAIN_ACTIVE;
        if (InterlockedCompareExchange(
                &Adapter->LegacySchedulerDrainOwner,
                desired, state) == state) {
            return (state & AGXW_LEGACY_DRAIN_ACTIVE) == 0;
        }
    }
}

static VOID AgxwLegacyDrainRelease(PAGXW_ADAPTER Adapter)
{
    LONG state;

    if (Adapter == NULL)
        return;
    for (;;) {
        state = InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 0, 0);
        if ((state & AGXW_LEGACY_DRAIN_WAKE) != 0) {
            LONG desired = state & ~AGXW_LEGACY_DRAIN_WAKE;

            if (InterlockedCompareExchange(
                    &Adapter->LegacySchedulerDrainOwner,
                    desired, state) != state) {
                continue;
            }
            if (ReadULongAcquire(&Adapter->LegacySchedulerCount) == 0u)
                continue;
            {
                uint64_t head = 0u;
                BOOLEAN head_is_paging =
                    AgxwLegacyNotificationPeek(Adapter, &head) &&
                    agxw_scheduler_notification_is_paging(head);
                if (!head_is_paging &&
                    AgxwUsesAgx3Backend(Adapter) &&
                    AgxwCompletionThreadRunning(Adapter)) {
                    AGXW_POLL_WORK_CLAIM claim =
                        AgxwCompletionClaimHardwarePollWorker(Adapter);
                    if (claim != AGXW_POLL_WORK_NONE) {
                        BOOLEAN more_wake =
                            AgxwLegacyDrainReleaseCheckWake(Adapter);
                        AgxwCompletionDispatchHardwarePollClaim(
                            Adapter, claim, IO_NO_INCREMENT);
                        if (more_wake &&
                            ReadULongAcquire(&Adapter->LegacySchedulerCount) != 0u)
                            (void)AgxwCompletionQueueHardwarePollWorker(Adapter);
                        return;
                    }
                }
                (void)AgxwCompletionArmDeferredWithDelay(
                    Adapter, FALSE,
                    head_is_paging ? AGXW_PAGING_QUIET_WINDOW_100NS
                                   : AGXW_SCHEDULER_COMPLETION_DELAY_100NS);
            }
            continue;
        }
        if (InterlockedCompareExchange(
                &Adapter->LegacySchedulerDrainOwner, 0,
                AGXW_LEGACY_DRAIN_ACTIVE) ==
            AGXW_LEGACY_DRAIN_ACTIVE) {
            return;
        }
    }
}

static BOOLEAN AgxwCompletionRetryLegacyNotificationInternal(
    PAGXW_ADAPTER Adapter,
    BOOLEAN QueueSchedulerDpc,
    PULONG PublishedCount)
{
    uint64_t packed;
    BOOLEAN notified = FALSE;
    BOOLEAN pending;
    BOOLEAN retained_paging;
    ULONG completed = 0u;

    if (PublishedCount != NULL)
        *PublishedCount = 0u;
    /* The legacy FIFO is a dxgkrnl scheduler channel, not an ASC mailbox.
     * TDR abandonment drains the old epoch before firmware quiescence becomes
     * steady state; subsequent entries are CPU-completed VidMm paging work and
     * must be acknowledged so reset cleanup cannot spin forever. */
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->Started)
        return FALSE;
    if (ReadULongAcquire(&Adapter->LegacySchedulerCount) == 0u)
        return FALSE;
    if (!AgxwLegacyDrainAcquireOrWake(Adapter))
        return FALSE;
    /* Reset owns every queued nonpaging fence in the old hardware epoch.
     * Remove those before the first post-quiesce callback, while retaining
     * CPU-completed paging terminals even when abandonment was deferred by a
     * callback that was already in flight. */
    if (InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) != 0 &&
        !AgxwLegacyNotificationRetainPagingOwned(
            Adapter, &retained_paging)) {
        (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
        AgxwLegacyDrainRelease(Adapter);
        return FALSE;
    }
    LONGLONG paging_defer_100ns = 0ll;
    while (completed < AGXW_SCHEDULER_DPC_NOTIFICATION_BUDGET &&
           AgxwLegacyNotificationPeek(Adapter, &packed)) {
        NTSTATUS notify_status;
        ULONG sync_try;

        /* G17 render (A8): a node's fences complete in order. A CPU-completed
         * paging/present fence newer than a G17 fence still queued or running
         * would tell VidSch that render finished; hold it until the G17 fence
         * is reported (the G17 notify kicks this drain again). */
        if (AgxwUsesAgx3Backend(Adapter) &&
            AgxwG17RenderHoldsFence(Adapter, (UINT)(uint32_t)packed))
            break;
        /* Do not let a concurrent render IRQ wake on CompletionThread report
         * a paging DMA_COMPLETED before the quiet window elapses (unless TDR
         * MailboxQuiescing is active and RestoreFromPurge needs immediate
         * paging drainage). */
        if (agxw_scheduler_notification_is_paging(packed) &&
            InterlockedCompareExchange(&Adapter->MailboxQuiescing, 0, 0) == 0) {
            LONG64 last_tick =
                InterlockedCompareExchange64(&Adapter->PagingLastActivityTick, 0, 0);
            LONG64 now_tick = (LONG64)KeQueryInterruptTime();
            if (last_tick > 0 && now_tick >= last_tick &&
                (now_tick - last_tick) < AGXW_PAGING_QUIET_WINDOW_100NS) {
                LONGLONG rem =
                    AGXW_PAGING_QUIET_WINDOW_100NS - (now_tick - last_tick);
                paging_defer_100ns = (rem < 200ll) ? 200ll : rem;
                break;
            }
        }
        for (sync_try = 0u; ; sync_try++) {
            notify_status = AgxwLegacyNotificationTry(Adapter, packed);
            if (notify_status != STATUS_DEVICE_BUSY || sync_try >= 24u ||
                !AgxwUsesAgx3Backend(Adapter) ||
                Adapter->Stopping || Adapter->PnpRetainedStop ||
                !Adapter->Started)
                break;
            KeStallExecutionProcessor(15u);
        }
        if (!NT_SUCCESS(notify_status))
            break;
        if (!AgxwLegacyNotificationPopExact(Adapter, packed)) {
            (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
            break;
        }
        /* A preemption queued behind this CPU-completed scheduler fence may
         * have spent its original timer wake while the fence was still at the
         * head. Republish that wake on the legacy drain edge; the atomic hint
         * makes this a single cheap read in the ordinary no-preempt case. */
        AgxwCompletionWakePreemptIfPending(Adapter);
        /* VA-interlock triage census: this is the exact point a paging
         * packet's DMA_COMPLETED (or fault terminal) was accepted by
         * dxgkrnl -- or subsumed by a newer LastCompletedFence. */
        if (agxw_scheduler_notification_is_paging(packed)) {
            (void)InterlockedIncrement(
                &Adapter->VaDiagPagingCompletedCount);
            (void)InterlockedExchange(&Adapter->VaDiagDirty, 1);
        }
        notified = TRUE;
        completed++;
    }
    pending = AgxwLegacyNotificationPeek(Adapter, &packed);
    if (PublishedCount != NULL)
        *PublishedCount = completed;
    if (notified && QueueSchedulerDpc)
        (void)AgxwCompletionQueueDpc(Adapter);
    if (pending) {
        if (paging_defer_100ns > 0ll)
            (void)AgxwCompletionArmDeferredWithDelay(
                Adapter, FALSE, paging_defer_100ns);
        else
            (void)AgxwCompletionArmDeferred(Adapter);
    }
    /* Queue/timer publication is part of this owner's lifetime. Releasing
     * before it lets Stop observe an idle owner and cross the power boundary
     * while this callback is still creating deferred work. */
    AgxwLegacyDrainRelease(Adapter);
    return pending;
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionRetryLegacyNotification(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionRetryLegacyNotificationInternal(
        Adapter, TRUE, NULL);
}

static BOOLEAN AgxwPreemptNotificationEnqueue(
    PAGXW_ADAPTER Adapter, UINT PreemptionFenceId, ULONG BoundaryEpoch,
    LONG64 CommandQpc, BOOLEAN *DrainOwned)
{
    KIRQL old_irql;
    BOOLEAN queued = FALSE;

    if (Adapter == NULL || DrainOwned == NULL)
        return FALSE;
    *DrainOwned = FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    if (!Adapter->Stopping && !Adapter->PnpRetainedStop &&
        Adapter->Started && InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) == 0 &&
        Adapter->PreemptNotificationCount <
        AGXW_LEGACY_NOTIFICATION_CAPACITY) {
        ULONG tail = Adapter->PreemptNotificationTail;

        Adapter->PreemptNotifications[tail] = PreemptionFenceId;
        Adapter->PreemptNotificationEpochs[tail] = BoundaryEpoch;
        Adapter->PreemptNotificationCommandQpc[tail] = CommandQpc;
        Adapter->PreemptNotificationTail =
            (tail + 1u) %
            AGXW_LEGACY_NOTIFICATION_CAPACITY;
        WriteULongRelease(&Adapter->PreemptNotificationCount,
                          Adapter->PreemptNotificationCount + 1u);
        (void)InterlockedExchange(
            &Adapter->PreemptNotificationWakePending, 1);
        /* Publish owner or rerun before releasing the FIFO lock. Quiesce
         * takes this same lock before accepting owner==0, so it cannot miss
         * an entry which passed the pre-stop admission check. */
        *DrainOwned = AgxwPreemptDrainAcquireOrWake(Adapter);
        queued = TRUE;
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return queued;
}

static BOOLEAN AgxwPreemptNotificationPeek(
    PAGXW_ADAPTER Adapter, UINT *PreemptionFenceId, ULONG *BoundaryEpoch,
    LONG64 *CommandQpc)
{
    KIRQL old_irql;
    BOOLEAN present = FALSE;

    if (Adapter == NULL || PreemptionFenceId == NULL ||
        BoundaryEpoch == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    if (Adapter->PreemptNotificationCount != 0u) {
        *PreemptionFenceId = Adapter->PreemptNotifications[
            Adapter->PreemptNotificationHead];
        *BoundaryEpoch = Adapter->PreemptNotificationEpochs[
            Adapter->PreemptNotificationHead];
        if (CommandQpc != NULL) {
            *CommandQpc = Adapter->PreemptNotificationCommandQpc[
                Adapter->PreemptNotificationHead];
        }
        present = TRUE;
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return present;
}

static BOOLEAN AgxwPreemptNotificationPopExact(
    PAGXW_ADAPTER Adapter, UINT PreemptionFenceId, ULONG BoundaryEpoch,
    LONG64 *CommandQpc)
{
    KIRQL old_irql;
    BOOLEAN popped = FALSE;

    if (Adapter == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    if (Adapter->PreemptNotificationCount != 0u &&
        Adapter->PreemptNotifications[
            Adapter->PreemptNotificationHead] == PreemptionFenceId &&
        Adapter->PreemptNotificationEpochs[
            Adapter->PreemptNotificationHead] == BoundaryEpoch) {
        Adapter->PreemptNotifications[
            Adapter->PreemptNotificationHead] = 0u;
        Adapter->PreemptNotificationEpochs[
            Adapter->PreemptNotificationHead] = 0u;
        if (CommandQpc != NULL) {
            *CommandQpc = Adapter->PreemptNotificationCommandQpc[
                Adapter->PreemptNotificationHead];
        }
        Adapter->PreemptNotificationCommandQpc[
            Adapter->PreemptNotificationHead] = 0;
        Adapter->PreemptNotificationHead =
            (Adapter->PreemptNotificationHead + 1u) %
            AGXW_LEGACY_NOTIFICATION_CAPACITY;
        WriteULongRelease(&Adapter->PreemptNotificationCount,
                          Adapter->PreemptNotificationCount - 1u);
        if (Adapter->PreemptNotificationCount == 0u)
            (void)InterlockedExchange(
                &Adapter->PreemptNotificationWakePending, 0);
        popped = TRUE;
    }
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return popped;
}

static NTSTATUS AgxwPreemptNotificationTry(
    PAGXW_ADAPTER Adapter, UINT PreemptionFenceId)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA data;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&data, sizeof(data));
    data.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    data.DmaPreempted.PreemptionFenceId = PreemptionFenceId;
    data.DmaPreempted.NodeOrdinal = 0u;
    data.DmaPreempted.EngineOrdinal = 0u;
    return AgxwCompletionSynchronize(Adapter, &data, NULL);
}

static VOID AgxwPreemptTimingUpdateMax(
    volatile LONG64 *Maximum, LONG64 Start, LONG64 End)
{
    LONG64 elapsed;
    LONG64 observed;

    if (Maximum == NULL || Start <= 0 || End < Start)
        return;
    elapsed = End - Start;
    observed = InterlockedCompareExchange64(Maximum, 0, 0);
    while (elapsed > observed) {
        LONG64 prior = InterlockedCompareExchange64(
            Maximum, elapsed, observed);

        if (prior == observed)
            return;
        observed = prior;
    }
}

static VOID AgxwPreemptTimingRecordNotify(
    PAGXW_ADAPTER Adapter, UINT PreemptionFenceId, ULONG BoundaryEpoch,
    LONG64 CommandQpc)
{
    LONG64 now;

    if (!AgxwDiagnosticsCountersEnabled(Adapter) || CommandQpc <= 0)
        return;
    now = KeQueryPerformanceCounter(NULL).QuadPart;
    if (InterlockedCompareExchange(
            &Adapter->PreemptTimingLastFence, 0, 0) ==
                (LONG)PreemptionFenceId &&
        InterlockedCompareExchange(
            &Adapter->PreemptTimingLastEpoch, 0, 0) ==
                (LONG)BoundaryEpoch &&
        InterlockedCompareExchange64(
            &Adapter->PreemptTimingCommandQpc, 0, 0) == CommandQpc) {
        (void)InterlockedExchange64(
            &Adapter->PreemptTimingNotifyQpc, now);
    }
    AgxwPreemptTimingUpdateMax(
        &Adapter->PreemptTimingMaxNotifyTicks, CommandQpc, now);
}

static VOID AgxwPreemptTimingRecordCommand(
    PAGXW_ADAPTER Adapter, UINT PreemptionFenceId, ULONG BoundaryEpoch,
    LONG64 CommandQpc)
{
    if (!AgxwDiagnosticsCountersEnabled(Adapter) || CommandQpc <= 0)
        return;
    (void)InterlockedExchange64(
        &Adapter->PreemptTimingNotifyQpc, 0);
    (void)InterlockedExchange64(
        &Adapter->PreemptTimingDpcAckQpc, 0);
    (void)InterlockedExchange64(
        &Adapter->PreemptTimingRetireQpc, 0);
    (void)InterlockedExchange64(
        &Adapter->PreemptTimingCommandQpc, CommandQpc);
    (void)InterlockedExchange(
        &Adapter->PreemptTimingLastEpoch, (LONG)BoundaryEpoch);
    KeMemoryBarrier();
    (void)InterlockedExchange(
        &Adapter->PreemptTimingLastFence, (LONG)PreemptionFenceId);
}

static BOOLEAN AgxwImmediateFenceQueueEmpty(PAGXW_ADAPTER Adapter)
{
    KIRQL old_irql;
    BOOLEAN empty;

    if (Adapter == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    empty = Adapter->LegacySchedulerCount == 0u;
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return empty;
}

static ULONG AgxwImmediateFenceQueueDepth(PAGXW_ADAPTER Adapter)
{
    KIRQL old_irql;
    ULONG depth;

    if (Adapter == NULL)
        return UINT_MAX;
    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    depth = Adapter->LegacySchedulerCount;
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    return depth;
}

/* G17 render (FAILURE-MODEL.md A8): G17 work never raises
 * AcceptedSubmissionCount. Acknowledging while a G17 fence is queued or
 * running reports LastCompletedFenceId below it: VidSch then treats that
 * fence as preempted (to be resubmitted), and the job's own DMA_COMPLETED
 * for it is an invalid fence (0x119/1, boot 93). Wait until every G17 fence
 * was reported; admission is closed, so none can be added meanwhile. G14
 * adapters never take this branch. */
static BOOLEAN AgxwPreemptCanAcknowledge(PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL &&
           !(AgxwUsesAgx3Backend(Adapter) && AgxwG17RenderFencesOutstanding(Adapter)) &&
           AgxwSubmitPreemptAdmissionReferenceCount(Adapter) == 0u &&
           InterlockedCompareExchange(
               &Adapter->PreemptTransactionBoundaryReady, 0, 0) != 0 &&
           InterlockedCompareExchange(
               &Adapter->AcceptedSubmissionCount, 0, 0) == 0 &&
           InterlockedCompareExchange(
               &Adapter->SubmissionPublicationInFlight, 0, 0) == 0 &&
           AgxwImmediateFenceQueueEmpty(Adapter);
}

/* Serialize the DISPATCH-level immediate path and the PASSIVE retry path
 * without losing an enqueue at the owner's release edge. A contender marks
 * WAKE in the same atomic word as ACTIVE. The owner clears WAKE while still
 * active, republishes the timer, and only then attempts ACTIVE -> 0. */
static BOOLEAN AgxwPreemptDrainAcquireOrWake(PAGXW_ADAPTER Adapter)
{
    LONG state;

    if (Adapter == NULL)
        return FALSE;
    for (;;) {
        LONG desired;

        state = InterlockedCompareExchange(
            &Adapter->PreemptNotificationDrainOwner, 0, 0);
        if ((state & AGXW_PREEMPT_DRAIN_ACTIVE) != 0)
            desired = state | AGXW_PREEMPT_DRAIN_WAKE;
        else
            desired = AGXW_PREEMPT_DRAIN_ACTIVE;
        if (InterlockedCompareExchange(
                &Adapter->PreemptNotificationDrainOwner,
                desired, state) == state) {
            return (state & AGXW_PREEMPT_DRAIN_ACTIVE) == 0;
        }
    }
}

static VOID AgxwPreemptDrainRelease(PAGXW_ADAPTER Adapter)
{
    LONG state;

    if (Adapter == NULL)
        return;
    for (;;) {
        state = InterlockedCompareExchange(
            &Adapter->PreemptNotificationDrainOwner, 0, 0);
        if ((state & AGXW_PREEMPT_DRAIN_WAKE) != 0) {
            LONG desired = state & ~AGXW_PREEMPT_DRAIN_WAKE;

            if (InterlockedCompareExchange(
                    &Adapter->PreemptNotificationDrainOwner,
                    desired, state) != state) {
                continue;
            }
            (void)AgxwCompletionArmDeferred(Adapter);
            continue;
        }
        if (InterlockedCompareExchange(
                &Adapter->PreemptNotificationDrainOwner, 0,
                AGXW_PREEMPT_DRAIN_ACTIVE) ==
            AGXW_PREEMPT_DRAIN_ACTIVE) {
            return;
        }
    }
}

static BOOLEAN AgxwCompletionRetryPreemptNotificationInternal(
    PAGXW_ADAPTER Adapter,
    BOOLEAN QueueSchedulerDpc,
    PULONG PublishedCount)
{
    UINT fence_id = 0u;
    ULONG boundary_epoch = 0u;
    LONG64 command_qpc = 0;
    BOOLEAN pending = FALSE;
    ULONG published = 0u;

    if (PublishedCount != NULL)
        *PublishedCount = 0u;
    if (Adapter != NULL)
        (void)InterlockedIncrement(&Adapter->PreemptDeferredAttempts);
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->Started ||
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) != 0)
        return FALSE;
    if (!AgxwPreemptDrainAcquireOrWake(Adapter))
        return FALSE;
    for (;;) {
        LONG transaction_state = InterlockedCompareExchange(
            &Adapter->PreemptTransactionState, 0, 0);

        if (transaction_state == AGXW_PREEMPT_TRANSACTION_REPLAYING) {
            if (AgxwPreemptNotificationPeek(
                    Adapter, &fence_id, &boundary_epoch, NULL)) {
                (void)InterlockedExchange(
                    &Adapter->PreemptTransactionState,
                    AGXW_PREEMPT_TRANSACTION_DRAINING);
                continue;
            }
            pending = AgxwSubmitPreemptAdmissionIsClosed(Adapter);
            break;
        }
        if (transaction_state == AGXW_PREEMPT_TRANSACTION_WAIT_DPC) {
            fence_id = (UINT)InterlockedCompareExchange(
                &Adapter->PreemptTransactionFence, 0, 0);
            boundary_epoch = (ULONG)InterlockedCompareExchange(
                &Adapter->PreemptTransactionEpoch, 0, 0);
            if (!agxw_preempt_transaction_can_retire(
                    (uint32_t)transaction_state,
                    (uint32_t)InterlockedCompareExchange(
                        &Adapter->SchedulerDpcAckGeneration, 0, 0),
                    (uint32_t)InterlockedCompareExchange(
                        &Adapter->PreemptTransactionDpcTarget, 0, 0))) {
                pending = TRUE;
                break;
            }
            if (!AgxwPreemptNotificationPopExact(
                    Adapter, fence_id, boundary_epoch, &command_qpc)) {
                (void)InterlockedIncrement(
                    &Adapter->PreemptTransactionInvariantFailures);
                (void)InterlockedExchange(
                    &Adapter->CompletionPoisoned, 1);
                pending = TRUE;
                break;
            }
            if (AgxwDiagnosticsCountersEnabled(Adapter) &&
                command_qpc > 0) {
                LONG64 now = KeQueryPerformanceCounter(NULL).QuadPart;

                if (InterlockedCompareExchange(
                        &Adapter->PreemptTimingLastFence, 0, 0) ==
                            (LONG)fence_id &&
                    InterlockedCompareExchange(
                        &Adapter->PreemptTimingLastEpoch, 0, 0) ==
                            (LONG)boundary_epoch) {
                    (void)InterlockedExchange64(
                        &Adapter->PreemptTimingRetireQpc, now);
                }
                AgxwPreemptTimingUpdateMax(
                    &Adapter->PreemptTimingMaxRetireTicks,
                    command_qpc, now);
            }
            (void)InterlockedIncrement(
                &Adapter->PreemptDeferredSuccesses);
            (void)InterlockedIncrement(
                &Adapter->PreemptTransactionDpcAckCount);
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionDpcTarget, 0);
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionBoundaryReady, 0);
            if (AgxwPreemptNotificationPeek(
                    Adapter, &fence_id, &boundary_epoch, NULL)) {
                (void)InterlockedExchange(
                    &Adapter->PreemptTransactionState,
                    AGXW_PREEMPT_TRANSACTION_DRAINING);
                continue;
            }
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionState,
                AGXW_PREEMPT_TRANSACTION_REPLAYING);
            /* Replay can materialize GPU work and may itself drain completed
             * dependencies.  Never recurse into it from the completion-ring
             * call chain; queue a new PASSIVE worker pass whose service phase
             * runs before any completion drain. */
            (void)AgxwCompletionKickSchedulerWorker(Adapter);
            pending = TRUE;
            break;
        }
        if (transaction_state == AGXW_PREEMPT_TRANSACTION_NEEDS_DPC) {
            pending = TRUE;
            break;
        }
        if (!AgxwPreemptNotificationPeek(
                Adapter, &fence_id, &boundary_epoch, &command_qpc))
            break;
        if ((UINT)InterlockedCompareExchange(
                &Adapter->PreemptTransactionFence, 0, 0) != fence_id ||
            (ULONG)InterlockedCompareExchange(
                &Adapter->PreemptTransactionEpoch, 0, 0) != boundary_epoch) {
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionFence, (LONG)fence_id);
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionEpoch, (LONG)boundary_epoch);
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionBoundaryReady, 0);
        }
        if (AgxwSubmitPreemptAdmissionReferenceCount(Adapter) != 0u) {
            pending = TRUE;
            break;
        }
        if (InterlockedCompareExchange(
                &Adapter->PreemptTransactionBoundaryReady, 0, 0) == 0) {
            if (!AgxwSubmitPreemptBoundaryDetach(
                    Adapter, boundary_epoch)) {
                pending = TRUE;
                break;
            }
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionBoundaryReady, 1);
        }
        (void)InterlockedExchange(
            &Adapter->PreemptDeferredCanAcknowledge,
            AgxwPreemptCanAcknowledge(Adapter) ? 1 : 0);
        if (!AgxwPreemptCanAcknowledge(Adapter)) {
            pending = TRUE;
            break;
        }
        {
            NTSTATUS notify_status =
                AgxwPreemptNotificationTry(Adapter, fence_id);

            (void)InterlockedExchange(
                &Adapter->PreemptDeferredSyncStatus,
                (LONG)notify_status);
            if (!NT_SUCCESS(notify_status)) {
                pending = TRUE;
                break;
            }
        }
        AgxwPreemptTimingRecordNotify(
            Adapter, fence_id, boundary_epoch, command_qpc);
        (void)InterlockedExchange(
            &Adapter->PreemptTransactionState,
            AGXW_PREEMPT_TRANSACTION_NEEDS_DPC);
        (void)InterlockedIncrement(
            &Adapter->PreemptTransactionNotifyCount);
        published = 1u;
        pending = TRUE;
        break;
    }
    if (PublishedCount != NULL)
        *PublishedCount = published;
    if (published != 0u && QueueSchedulerDpc)
        (void)AgxwCompletionQueuePreemptDpc(Adapter);
    if (agxw_preempt_transaction_needs_timer(
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PreemptTransactionState, 0, 0),
            pending ? true : false)) {
        (void)AgxwCompletionArmDeferred(Adapter);
    }
    AgxwPreemptDrainRelease(Adapter);
    return pending;
}

_Use_decl_annotations_
BOOLEAN AgxwCompletionRetryPreemptNotification(PAGXW_ADAPTER Adapter)
{
    return AgxwCompletionRetryPreemptNotificationInternal(
        Adapter, TRUE, NULL);
}

_Use_decl_annotations_
NTSTATUS AgxwCompletionAbandonAfterDmaStopLocked(
    PAGXW_ADAPTER Adapter,
    BOOLEAN RetainPagingTerminals)
{
    BOOLEAN firmware_halted;
    BOOLEAN physical_stop;
    BOOLEAN retained_paging = FALSE;
    LONG accepted;
    int result;

    /* This is not a scheduler completion path. dxgkrnl's TDR reset owns and
     * discards the old fence state. It is legal only after either physical
     * ASC STOP or a fresh firmware-halted boundary proves firmware cannot
     * mutate submission state. Keep InitdataPublished live until operation
     * pending_submissions is released. */
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_DEVICE_BUSY;
    physical_stop =
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) != 0 &&
        !Adapter->AscCpuStarted && !Adapter->FirmwareBooted &&
        !ntasi_asc_cpu_running(&Adapter->AscTransport);
    firmware_halted =
        InterlockedCompareExchange(
            &Adapter->TdrFirmwareHalted, 0, 0) != 0 &&
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0 &&
        Adapter->AscCpuStarted &&
        ntasi_asc_cpu_running(&Adapter->AscTransport) &&
        Adapter->FirmwareState.started != 0u &&
        Adapter->PowerDomainsAcquired && Adapter->GpuPower.active;
    if (
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) == 0 ||
        (!physical_stop && !firmware_halted) ||
        !Adapter->InitdataPublished ||
        (InterlockedCompareExchange(
             &Adapter->MailboxWorkQueued, 0, 0) &
         AGXW_MAILBOX_WORK_ACTIVE) != 0 ||
        InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) != 0 ||
        AgxwSubmitPreemptAdmissionReferenceCount(Adapter) != 0u ||
        InterlockedCompareExchange(
            &Adapter->CompletionNotificationDrainOwner, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->ApplicationCompletionDrainOwner, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->PreemptNotificationDrainOwner, 0, 0) != 0)
        return STATUS_DEVICE_BUSY;

    /* Reset owns the old scheduler fence epoch.  Deferred placement records
     * and post-boundary held callbacks were accepted by dxgkrnl but never
     * published to firmware, so discard them without manufacturing a DMA
     * completion or fault before retiring the hardware ledger. */
    if (!AgxwSubmitDeferredResetDiscard(Adapter))
        return STATUS_DEVICE_BUSY;

    result = AgxwQueueCompletionFailAllLocked(
        Adapter, NTASI_AGX_QUEUE_FAULT_RESET);
    if (result != AGXW_COMPLETION_OK)
        return STATUS_DEVICE_HARDWARE_ERROR;
    for (;;) {
        struct agxw_completion_notification notification;
        NTSTATUS status;
        int cancel_result;

        RtlZeroMemory(&notification, sizeof(notification));
        result = AgxwQueueCompletionNotificationBeginLocked(
            Adapter, &Adapter->CompletionStore, &notification);
        if (result == AGXW_COMPLETION_EMPTY)
            break;
        if (result != AGXW_COMPLETION_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        status = AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(
            Adapter, notification.token,
            notification.succeeded ? TRUE : FALSE);
        if (!NT_SUCCESS(status)) {
            cancel_result = agxw_completion_notification_cancel(
                &Adapter->CompletionStore, &notification);
            return cancel_result == AGXW_COMPLETION_OK ?
                       status : STATUS_DEVICE_HARDWARE_ERROR;
        }
        /* Backing retirement is deliberately before the ledger commit. It is
         * the final fallible operation and is retryable in-place: operation,
         * scene and heap ownership each retain their remaining state after a
         * partial failure. Keeping the queue outcome and completion owner
         * cancelable until this succeeds prevents a torn TDR epoch where the
         * queue records are FREE but AcceptedSubmissionCount can never fall.
         * The following notification commit is deterministic under the same
         * DeviceLock because backing retirement does not mutate either store. */
        status = AgxwQueueSubmitBackingRetireTokenLocked(
            Adapter, notification.token);
        if (!NT_SUCCESS(status)) {
            cancel_result = agxw_completion_notification_cancel(
                &Adapter->CompletionStore, &notification);
            return cancel_result == AGXW_COMPLETION_OK ?
                       status : STATUS_DEVICE_HARDWARE_ERROR;
        }
        result = AgxwQueueCompletionNotificationCommitLocked(
            Adapter, &Adapter->CompletionStore, &notification);
        if (result != AGXW_COMPLETION_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        accepted = InterlockedDecrement(
            &Adapter->AcceptedSubmissionCount);
        if (accepted < 0) {
            (void)InterlockedExchange(
                &Adapter->AcceptedSubmissionCount, 0);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
    if (InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;

    /* TDR retains CPU-completed cleanup paging. PnP stop discards the entire
     * old scheduler epoch: no delayed terminal may be delivered after the
     * next StartDevice. Claim the drain owner across either operation so a
     * synchronized callback cannot peek the old head while it changes. */
    {
        KIRQL old_irql;
        if (!AgxwLegacyDrainAcquireOrWake(Adapter))
            return STATUS_DEVICE_BUSY;

        if (RetainPagingTerminals) {
            if (!AgxwLegacyNotificationRetainPagingOwned(
                    Adapter, &retained_paging)) {
                AgxwLegacyDrainRelease(Adapter);
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
        } else {
            KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
            RtlZeroMemory(
                Adapter->LegacySchedulerNotifications,
                sizeof(Adapter->LegacySchedulerNotifications));
            Adapter->LegacySchedulerHead = 0u;
            Adapter->LegacySchedulerTail = 0u;
            WriteULongRelease(&Adapter->LegacySchedulerCount, 0u);
            KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
        }
        KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
        RtlZeroMemory(
            Adapter->PreemptNotifications,
            sizeof(Adapter->PreemptNotifications));
        RtlZeroMemory(
            Adapter->PreemptNotificationEpochs,
            sizeof(Adapter->PreemptNotificationEpochs));
        Adapter->PreemptNotificationHead = 0u;
        Adapter->PreemptNotificationTail = 0u;
        WriteULongRelease(&Adapter->PreemptNotificationCount, 0u);
        (void)InterlockedExchange(
            &Adapter->PreemptNotificationWakePending, 0);
        (void)InterlockedExchange(
            &Adapter->PreemptTransactionState,
            AGXW_PREEMPT_TRANSACTION_DRAINING);
        (void)InterlockedExchange(
            &Adapter->PreemptTransactionFence, 0);
        (void)InterlockedExchange(
            &Adapter->PreemptTransactionEpoch, 0);
        (void)InterlockedExchange(
            &Adapter->PreemptTransactionBoundaryReady, 0);
        (void)InterlockedExchange(
            &Adapter->PreemptTransactionDpcTarget, 0);
        (void)InterlockedExchange64(
            &Adapter->PreemptAdmissionRundown, 0);
        KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
    }
    RtlZeroMemory(
        &Adapter->CompletionTransaction,
        sizeof(Adapter->CompletionTransaction));
    agxw_completion_store_init(&Adapter->CompletionStore);
    if (retained_paging)
        (void)AgxwCompletionArmDeferred(Adapter);
    AgxwLegacyDrainRelease(Adapter);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwPreemptCommand(
    CONST HANDLE hAdapter,
    CONST DXGKARG_PREEMPTCOMMAND *pPreemptCommand)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    UINT fence_id;
    ULONG boundary_epoch;
    LONG64 command_qpc;
    BOOLEAN drain_owned = FALSE;

    /* Any error return is VIDEO_SCHEDULER_INTERNAL_ERROR. AGX does not expose
     * useful mid-command preemption yet, so acknowledge at the first
     * drain-to-idle boundary and never while a published owner is live. */
    if (adapter == NULL || pPreemptCommand == NULL)
        return STATUS_SUCCESS;
    /* Stop publishes SubmitStopping and drains this count before accepting a
     * completion/mailbox fixed point. The release on every path below is the
     * DDI's final adapter access. */
    if (!AgxwSubmitDrainGateAcquire(adapter))
        return STATUS_SUCCESS;
    if (AgxwNodeIsAuxiliary(pPreemptCommand->NodeOrdinal)) {
        NTSTATUS videoStatus = AgxwVideoNodePreempt(adapter, pPreemptCommand);
        AgxwSubmitDrainGateRelease(adapter);
        return videoStatus;
    }
    (void)InterlockedIncrement(&adapter->PreemptCommandCount);
    fence_id = pPreemptCommand->PreemptionFenceId;
    (void)InterlockedExchange(
        &adapter->PreemptLastFence,
        (LONG)fence_id);
    (void)InterlockedIncrement(&adapter->PreemptImmediateAttempts);
    (void)InterlockedExchange(
        &adapter->PreemptImmediateIrql, (LONG)KeGetCurrentIrql());
    (void)InterlockedExchange(
        &adapter->PreemptImmediateAccepted,
        InterlockedCompareExchange(
            &adapter->AcceptedSubmissionCount, 0, 0));
    (void)InterlockedExchange(
        &adapter->PreemptImmediatePublishing,
        InterlockedCompareExchange(
            &adapter->SubmissionPublicationInFlight, 0, 0));
    (void)InterlockedExchange(
        &adapter->PreemptImmediateLegacyDepth,
        (LONG)AgxwImmediateFenceQueueDepth(adapter));
    /* This atomic close is the exact scheduler boundary.  SubmitVirtual and
     * the dependency pump acquire references in the same rundown word, so the
     * PASSIVE owner can distinguish work admitted before this request from
     * callbacks that must wait behind its PREEMPTED DPC. */
    command_qpc = AgxwDiagnosticsCountersEnabled(adapter) ?
        KeQueryPerformanceCounter(NULL).QuadPart : 0;
    boundary_epoch = AgxwSubmitPreemptAdmissionClose(adapter);
    AgxwPreemptTimingRecordCommand(
        adapter, fence_id, boundary_epoch, command_qpc);
    if (!AgxwPreemptNotificationEnqueue(
            adapter, fence_id, boundary_epoch, command_qpc,
            &drain_owned)) {
        /* Returning an error here is VIDEO_SCHEDULER_INTERNAL_ERROR, so this
         * must answer SUCCESS -- but the preemption is then never reported and
         * dxgkrnl waits the full TDR timeout for a DMA_PREEMPTED that cannot
         * come.  Count it: a nonzero refusal is a silent, self-inflicted
         * timeout with nothing outstanding anywhere else, which is exactly the
         * signature measured on 2026-08-19. */
        (void)InterlockedIncrement(&adapter->PreemptEnqueueRefused);
        (void)InterlockedExchange(&adapter->CompletionPoisoned, 1);
        (void)InterlockedExchange(&adapter->MailboxPoisoned, 1);
        AgxwSubmitDrainGateRelease(adapter);
        return STATUS_SUCCESS;
    }

    /* Detaching pre-boundary dependency records and waiting for admitted
     * publishers are PASSIVE operations.  The DDI owns only close+enqueue;
     * hand the transaction directly to the existing critical worker. */
    if (drain_owned)
        AgxwPreemptDrainRelease(adapter);
    (void)AgxwCompletionKickSchedulerWorker(adapter);
    AgxwSubmitDrainGateRelease(adapter);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwCddPatchPublicStatus(NTSTATUS Status)
{
    if (NT_SUCCESS(Status) || Status == STATUS_INSUFFICIENT_RESOURCES ||
        Status == STATUS_NO_MEMORY)
        return Status;
    return STATUS_GRAPHICS_CANNOTCOLORCONVERT;
}

static PAGXW_CDD_DMA_PRIVATE AgxwCddPatchPrivateRecord(
    const DXGKARG_PATCH *Patch)
{
    UINT start;
    UINT end;
    PAGXW_CDD_DMA_PRIVATE record;

    if (Patch == NULL || Patch->pDmaBufferPrivateData == NULL)
        return NULL;
    start = Patch->DmaBufferPrivateDataSubmissionStartOffset;
    end = Patch->DmaBufferPrivateDataSubmissionEndOffset;
    if (start > end || end > Patch->DmaBufferPrivateDataSize ||
        end - start != sizeof(*record))
        return NULL;
    record = (PAGXW_CDD_DMA_PRIVATE)(
        (PUCHAR)Patch->pDmaBufferPrivateData + start);
    if (record->Magic != AGXW_CDD_DMA_MAGIC ||
        record->Version != AGXW_CDD_DMA_VERSION ||
        record->StructSize != sizeof(*record) ||
        (record->Flags != AGXW_CDD_DMA_FLAG_BLT &&
         record->Flags != AGXW_CDD_DMA_FLAG_COLOR_FILL) ||
        record->DestinationAllocation == NULL ||
        (record->Flags == AGXW_CDD_DMA_FLAG_BLT &&
         record->SourceAllocation == NULL) ||
        (record->Flags == AGXW_CDD_DMA_FLAG_COLOR_FILL &&
         record->SourceAllocation != NULL) ||
        record->RectCount == 0u ||
        record->RectCount > AGXW_CDD_PRESENT_MAX_RECTS ||
        (record->State != AGXW_CDD_DMA_STATE_BUILT &&
         record->State != AGXW_CDD_DMA_STATE_PATCHED &&
         record->State != AGXW_CDD_DMA_STATE_FAILED))
        return NULL;
    return record;
}

static BOOLEAN AgxwCddPatchEntryValid(
    const D3DDDI_PATCHLOCATIONLIST *Entry, UINT AllocationIndex,
    UINT ExpectedPatchOffset)
{
    return Entry != NULL && Entry->AllocationIndex == AllocationIndex &&
           Entry->SlotId == AllocationIndex &&
           Entry->DriverId == AllocationIndex &&
           Entry->AllocationOffset == 0u &&
           Entry->PatchOffset == ExpectedPatchOffset &&
           Entry->SplitOffset == 0u;
}

_Use_decl_annotations_
NTSTATUS AgxwPatch(CONST HANDLE hAdapter, CONST DXGKARG_PATCH *pPatch)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    PAGXW_CONTEXT context;
    PAGXW_CDD_DMA_PRIVATE record;
    PAGXW_CDD_DMA_MARKER marker;
    const D3DDDI_PATCHLOCATIONLIST *entries;
    const DXGK_ALLOCATIONLIST *source_entry = NULL;
    const DXGK_ALLOCATIONLIST *destination_entry;
    AGXW_DISPLAY_ALLOCATION_VIEW destination_view;
    PHYSICAL_ADDRESS primary_address;
    UINT expected_patch_count;
    UINT dma_start;
    UINT dma_end;
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    BOOLEAN referenced = FALSE;
    BOOLEAN diagnostic_mode = FALSE;
    BOOLEAN color_fill;

    /* Paging tokens contain no patch list and remain the existing no-op.
     * Every malformed Present is marked failed when its private record can
     * be identified, then retired as a fault by SubmitCommand. Patch itself
     * must never expose an internal error across the scheduler boundary. */
    if (adapter != NULL)
        (VOID)InterlockedIncrement(&adapter->CddPatchCallCount);
    if (adapter == NULL || pPatch == NULL || pPatch->Flags.Paging) {
        if (adapter != NULL && pPatch != NULL && pPatch->Flags.Paging)
            (VOID)InterlockedIncrement(&adapter->CddPatchPagingCount);
        return STATUS_SUCCESS;
    }
    (VOID)InterlockedExchange(
        &adapter->CddPatchLastPatchListLength,
        (LONG)pPatch->PatchLocationListSubmissionLength);
    record = AgxwCddPatchPrivateRecord(pPatch);
    if (record == NULL)
        (VOID)InterlockedIncrement(&adapter->CddPatchRecordNullCount);
    if (record == NULL)
        return STATUS_SUCCESS;
    (VOID)InterlockedExchange(&record->State, AGXW_CDD_DMA_STATE_FAILED);
    (VOID)InterlockedExchange(&record->Status, (LONG)status);

    context = (PAGXW_CONTEXT)pPatch->hContext;
    color_fill = record->Flags == AGXW_CDD_DMA_FLAG_COLOR_FILL;
    expected_patch_count = color_fill ? 1u : 2u;
    dma_start = pPatch->DmaBufferSubmissionStartOffset;
    dma_end = pPatch->DmaBufferSubmissionEndOffset;
    if (pPatch->Flags.Value != UINT32_C(0x2) ||
        context == NULL || context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter != adapter || !context->InternalContext ||
        !context->GdiContext || context->Device == NULL ||
        context->Device->Magic != AGXW_DEVICE_MAGIC ||
        context->Device->Adapter != adapter ||
        !context->Device->GdiDevice ||
        pPatch->DmaBufferSegmentId != AGXW_SEGMENT_APERTURE ||
        pPatch->pDmaBuffer == NULL || dma_start > dma_end ||
        dma_end > pPatch->DmaBufferSize ||
        dma_end - dma_start != sizeof(*marker) ||
        pPatch->pAllocationList == NULL ||
        pPatch->AllocationListSize <= DXGK_PRESENT_DESTINATION_INDEX ||
        pPatch->pPatchLocationList == NULL ||
        pPatch->PatchLocationListSubmissionStart >
            pPatch->PatchLocationListSize ||
        pPatch->PatchLocationListSubmissionLength !=
            expected_patch_count ||
        expected_patch_count >
            pPatch->PatchLocationListSize -
                pPatch->PatchLocationListSubmissionStart) {
        goto finish;
    }
    marker = (PAGXW_CDD_DMA_MARKER)(
        (PUCHAR)pPatch->pDmaBuffer + dma_start);
    if (marker->Magic != AGXW_CDD_DMA_MAGIC ||
        marker->Version != AGXW_CDD_DMA_VERSION ||
        marker->StructSize != sizeof(*marker) ||
        marker->Flags != record->Flags) {
        goto finish;
    }
    entries = &pPatch->pPatchLocationList[
        pPatch->PatchLocationListSubmissionStart];
    if ((!color_fill && !AgxwCddPatchEntryValid(
                            &entries[0], DXGK_PRESENT_SOURCE_INDEX,
                            FIELD_OFFSET(
                                AGXW_CDD_DMA_MARKER,
                                SourceApertureOffset))) ||
        !AgxwCddPatchEntryValid(
            &entries[expected_patch_count - 1u],
            DXGK_PRESENT_DESTINATION_INDEX,
            FIELD_OFFSET(
                AGXW_CDD_DMA_MARKER,
                DestinationApertureOffset))) {
        goto finish;
    }
    destination_entry =
        &pPatch->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX];
    if (!color_fill)
        source_entry =
            &pPatch->pAllocationList[DXGK_PRESENT_SOURCE_INDEX];
    if (destination_entry->hDeviceSpecificAllocation !=
            record->DestinationAllocation ||
        destination_entry->SegmentId != AGXW_SEGMENT_APERTURE ||
        destination_entry->PhysicalAddress.QuadPart < 0 ||
        (!color_fill &&
         (source_entry->hDeviceSpecificAllocation !=
              record->SourceAllocation ||
          source_entry->SegmentId != AGXW_SEGMENT_APERTURE ||
          source_entry->PhysicalAddress.QuadPart < 0))) {
        goto finish;
    }

    record->SourceApertureOffset =
        color_fill ? 0u :
            (uint64_t)source_entry->PhysicalAddress.QuadPart;
    record->DestinationApertureOffset =
        (uint64_t)destination_entry->PhysicalAddress.QuadPart;
    marker->SourceApertureOffset = record->SourceApertureOffset;
    marker->DestinationApertureOffset =
        record->DestinationApertureOffset;
    RtlZeroMemory(&destination_view, sizeof(destination_view));
    diagnostic_mode =
        InterlockedCompareExchange(
            &adapter->DisplayScanoutMode, 0, 0) ==
        AGXW_DISPLAY_SCANOUT_UNAVAILABLE;
    /* Reference the destination in every scanout mode.  A runtime-native
     * (bridge) primary is created by the honeykrisp device and carries no
     * driver fallback backing, so the complete-fallback refresh below reports
     * NOT_FOUND and the composed bytes never reach the pages DCP scans;
     * holding the view here keeps that case addressable.
     *
     * The reference is no longer fatal in any mode: the CPU-copy present that
     * made it load-bearing is gone, and AGXW_DISPLAY_SCANOUT_UNAVAILABLE now
     * means "no path to the panel" rather than "the slow path". */
    referenced = AgxwReferenceDisplayAllocation(
        adapter, record->DestinationAllocation, &destination_view);
    if (!referenced) {
        /* Publish the refusal reason through the existing refresh-status
         * field: 0xD1A0.... tags a display-reference refusal so it cannot be
         * confused with a real NTSTATUS from the copy below. */
        (VOID)InterlockedExchange(
            &adapter->CddPresentDiagnosticRefreshStatus,
            (LONG)(0xD1A00000u |
                   (AgxwDescribeDisplayAllocationRefusal(
                        adapter, record->DestinationAllocation) & 0xFFFFu)));
        if (diagnostic_mode) {
            status = STATUS_INVALID_HANDLE;
            goto finish;
        }
    }
    status = AgxwExecuteCddPresentResident(
        adapter, color_fill ? NULL : record->SourceAllocation,
        record->SourceApertureOffset, record->DestinationAllocation,
        record->DestinationApertureOffset, record->DestinationRects,
        record->RectCount, &record->SourceRect,
        &record->DestinationRect, record->Color, color_fill);
    if (NT_SUCCESS(status)) {
        /* DIRECT_V3 counterpart of the diagnostic refresh above.  A
         * section-backed primary is scanned out of its driver-owned
         * complete-fallback backing, which only re-reads the primary at map
         * time and on flip cache-hits.  This blt just changed the primary
         * without a flip, so push the bytes into the panel-source pages now;
         * otherwise every executed CDD present lands in pages DCP never
         * scans and the panel stays on the map-time frame (measured
         * 0.1.325: executed=54/54 with SCANOUT_CONTENT byte_or=0x00).
         * NOT_FOUND = destination is not fallback-scanned, no copy owed.
         * A real refresh failure fails the present: a silently stale panel
         * is the black screen this path exists to prevent. */
        NTSTATUS refresh = AgxwMemoryRefreshDisplayedFallback(
            adapter, record->DestinationAllocation);

        /* The blt changed the primary without a flip, so nothing has told DCP
         * to re-read it.  Queue a flip of this same allocation: the flip
         * worker's GetOrMapSurface cache-hit performs the fallback-backing
         * refresh and then re-presents, which is the only route by which a
         * blt-model compositor's output reaches the panel under DIRECT_V3. */
        primary_address.QuadPart =
            (LONGLONG)record->DestinationApertureOffset;
        (void)AgxwDisplayQueueFlipForBlt(
            adapter, record->DestinationAllocation, primary_address);

        if (refresh != STATUS_NOT_FOUND) {
            (VOID)InterlockedIncrement(
                &adapter->CddPresentDiagnosticRefreshCount);
            (VOID)InterlockedExchange(
                &adapter->CddPresentDiagnosticRefreshStatus,
                (LONG)AgxwCddPatchPublicStatus(refresh));
            status = refresh;
        } else if (referenced) {
            /* NOT_FOUND with a live view is a runtime-native primary rather
             * than a compatibility shadow.  The current Triton bridge creates
             * its donor and adopting primary atomically, so DCP scans those
             * joined pages directly; there is no inherited-framebuffer copy
             * to perform here. */
            (VOID)InterlockedIncrement(
                &adapter->DisplayCompatCopySkippedCount);
        }
    }
    status = AgxwCddPatchPublicStatus(status);

finish:
    if (referenced) {
        AgxwDereferenceDisplayAllocation(
            adapter, destination_view.Allocation);
    }
    if (NT_SUCCESS(status)) {
        (VOID)InterlockedIncrement(
            &adapter->CddPresentPacketExecutedCount);
        (VOID)InterlockedIncrement(&adapter->CddPatchPromotedCount);
        (VOID)InterlockedExchange(
            &record->State, AGXW_CDD_DMA_STATE_PATCHED);
    } else {
        (VOID)InterlockedIncrement(&adapter->CddPresentFailureCount);
        (VOID)InterlockedIncrement(&adapter->CddPatchRejectCount);
        status = AgxwCddPatchPublicStatus(status);
        (VOID)InterlockedExchange(
            &record->State, AGXW_CDD_DMA_STATE_FAILED);
    }
    (VOID)InterlockedExchange(&record->Status, (LONG)status);
    (VOID)InterlockedExchange(
        &adapter->CddPresentLastStatus, (LONG)status);
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwCddLegacySubmitValid(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_SUBMITCOMMAND *Submit)
{
    PAGXW_CONTEXT context;
    PAGXW_CDD_DMA_PRIVATE record;
    UINT private_start;
    UINT private_end;
    UINT dma_start;
    UINT dma_end;

    if (Adapter == NULL || Submit == NULL ||
        Submit->pDmaBufferPrivateData == NULL ||
        Submit->DmaBufferSegmentId != AGXW_SEGMENT_APERTURE ||
        !Submit->Flags.Present ||
        (Submit->Flags.Value & ~(UINT32_C(0x2) | UINT32_C(0x80))) != 0u ||
        Submit->NodeOrdinal != AGXW_NODE_3D ||
        Submit->EngineOrdinal != 0u)
        return FALSE;
    context = (PAGXW_CONTEXT)Submit->hContext;
    if (context == NULL || context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter != Adapter || !context->InternalContext ||
        !context->GdiContext || context->Device == NULL ||
        context->Device->Magic != AGXW_DEVICE_MAGIC ||
        context->Device->Adapter != Adapter ||
        !context->Device->GdiDevice)
        return FALSE;
    dma_start = Submit->DmaBufferSubmissionStartOffset;
    dma_end = Submit->DmaBufferSubmissionEndOffset;
    if (dma_start > dma_end || dma_end > Submit->DmaBufferSize ||
        dma_end - dma_start != sizeof(AGXW_CDD_DMA_MARKER))
        return FALSE;
    private_start =
        Submit->DmaBufferPrivateDataSubmissionStartOffset;
    private_end = Submit->DmaBufferPrivateDataSubmissionEndOffset;
    if (private_start > private_end ||
        private_end > Submit->DmaBufferPrivateDataSize ||
        private_end - private_start != sizeof(*record))
        return FALSE;
    record = (PAGXW_CDD_DMA_PRIVATE)(
        (PUCHAR)Submit->pDmaBufferPrivateData + private_start);
    return record->Magic == AGXW_CDD_DMA_MAGIC &&
           record->Version == AGXW_CDD_DMA_VERSION &&
           record->StructSize == sizeof(*record) &&
           (record->Flags == AGXW_CDD_DMA_FLAG_BLT ||
            record->Flags == AGXW_CDD_DMA_FLAG_COLOR_FILL) &&
           InterlockedCompareExchange(&record->State, 0, 0) ==
               AGXW_CDD_DMA_STATE_PATCHED &&
           NT_SUCCESS((NTSTATUS)InterlockedCompareExchange(
               &record->Status, 0, 0));
}

_Use_decl_annotations_
NTSTATUS AgxwSubmitCommand(
    CONST HANDLE hAdapter,
    CONST DXGKARG_SUBMITCOMMAND *pSubmitCommand)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    uint64_t context = 0u;
    uint64_t dma_va = 0u;
    uint64_t physical = 0u;
    BOOLEAN valid_paging;
    BOOLEAN valid_present;

    /* SubmitCommand is documented as no-fail. BuildPagingBuffer already
     * performed the CPU-virtual update, so the legacy paging packet completes
     * immediately. Any unexpected non-paging use gets a legal GPU-MMU page
     * fault terminal instead of a false success or an error return. */
    if (adapter == NULL || pSubmitCommand == NULL)
        return STATUS_SUCCESS;
    if (AgxwNodeIsAuxiliary(pSubmitCommand->NodeOrdinal)) {
        return AgxwVideoNodeSubmitLegacy(adapter, pSubmitCommand);
    }
    /* 178-fence: this fence is the predecessor of a later refused one.
     * Boot 2, F1: an out-of-order entry here cannot be refused (the DDI is
     * no-fail); it is counted. Its paging work already ran in
     * BuildPagingBuffer, so no GPU access waits on it. */
    (void)AgxwCompletionSubmitOutOfOrder(
        adapter, pSubmitCommand->SubmissionFenceId,
        AgxwCompletionNoteSubmitFence(adapter, pSubmitCommand->SubmissionFenceId),
        pSubmitCommand->Flags.Resubmission ? TRUE : FALSE);
    /* The legacy packet scheduler remains live for paging and CDD presents
     * even when D3D11 uses SubmitCommandVirtual.  It participates in the same
     * PnP rundown: otherwise Stop can observe SubmitInFlight == 0 and release
     * completion/display state underneath this path.  SubmitCommand is a
     * no-fail DDI, so a packet arriving after closure is simply left to
     * dxgkrnl's device-removal transaction. */
    if (InterlockedCompareExchange(
            &adapter->SubmitStopping, 0, 0) != 0 ||
        !AgxwTdrSubmitAdmissionOpen(adapter))
        return STATUS_SUCCESS;
    (VOID)InterlockedIncrement(&adapter->SubmitInFlight);
    if (InterlockedCompareExchange(
            &adapter->SubmitStopping, 0, 0) != 0 ||
        !AgxwTdrSubmitAdmissionOpen(adapter)) {
        (VOID)InterlockedDecrement(&adapter->SubmitInFlight);
        return STATUS_SUCCESS;
    }
    context = AGXW_DIAG_NO_POINTER(pSubmitCommand->hContext); /* K1 */
    dma_va = (uint64_t)pSubmitCommand->DmaBufferVirtualAddress;
    physical = (uint64_t)pSubmitCommand->DmaBufferPhysicalAddress.QuadPart;
    (void)InterlockedIncrement(&adapter->LegacySubmitDiagEntryCount);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagFlags,
        (LONG)pSubmitCommand->Flags.Value);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagNode, (LONG)pSubmitCommand->NodeOrdinal);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagEngine,
        (LONG)pSubmitCommand->EngineOrdinal);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagSegment,
        (LONG)pSubmitCommand->DmaBufferSegmentId);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagDmaSize,
        (LONG)pSubmitCommand->DmaBufferSize);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagStart,
        (LONG)pSubmitCommand->DmaBufferSubmissionStartOffset);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagEnd,
        (LONG)pSubmitCommand->DmaBufferSubmissionEndOffset);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagPrivateSize,
        (LONG)pSubmitCommand->DmaBufferPrivateDataSize);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagPrivateStart,
        (LONG)pSubmitCommand->DmaBufferPrivateDataSubmissionStartOffset);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagPrivateEnd,
        (LONG)pSubmitCommand->DmaBufferPrivateDataSubmissionEndOffset);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagVaLow, (LONG)(uint32_t)dma_va);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagVaHigh,
        (LONG)(uint32_t)(dma_va >> 32));
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagPhysicalLow, (LONG)(uint32_t)physical);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagPhysicalHigh,
        (LONG)(uint32_t)(physical >> 32));
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagContextLow, (LONG)(uint32_t)context);
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagContextHigh,
        (LONG)(uint32_t)(context >> 32));
    (void)InterlockedExchange(
        &adapter->LegacySubmitDiagFence,
        (LONG)pSubmitCommand->SubmissionFenceId);
    /* VA-interlock triage census: a legacy paging packet arrival must reach
     * the registry mirrors (AgxwVaPkLegacy*) within one completion pump. */
    (void)InterlockedExchange(&adapter->VaDiagDirty, 1);
    valid_paging = pSubmitCommand->Flags.Paging &&
                   pSubmitCommand->NodeOrdinal == 0u &&
                   pSubmitCommand->EngineOrdinal == 0u;
    valid_present =
        pSubmitCommand->Flags.Present
            ? AgxwCddLegacySubmitValid(adapter, pSubmitCommand)
            : (!pSubmitCommand->Flags.Paging &&
               (pSubmitCommand->Flags.RedirectedPresent ||
                pSubmitCommand->Flags.Flip) &&
               !pSubmitCommand->Flags.ContextSwitch &&
               !pSubmitCommand->Flags.Resubmission &&
               pSubmitCommand->NodeOrdinal == 0u &&
               pSubmitCommand->EngineOrdinal == 0u &&
               pSubmitCommand->DmaBufferSubmissionStartOffset ==
                   pSubmitCommand->DmaBufferSubmissionEndOffset);
    /* An unrecognised packet shape is NOT a GPU fault.
     *
     * Reporting DXGK_INTERRUPT_DMA_FAULTED obliges dxgkrnl to reset the
     * adapter, so passing `!valid_*` straight through as the fault flag turns
     * "these flags are not the combination I expected" into a mandatory TDR.
     * Measured 2026-08-19 (driver 0.1.580): completion_fault_reports 2, first
     * fault fence 91 reason FAULT_TRANSPORT, with every work queue drained,
     * every submission notified, tdr_fence_census_outstanding 0 and
     * query_engine_status_count 0 -- dxgkrnl never asked whether the engine
     * was responsive because this driver had already declared a fault.
     * Nothing was hung.
     *
     * These packets are CPU-completed before they ever reach here
     * (BuildPagingBuffer for paging; the present path for flips), and the
     * comment in AgxwSubmitSchedulerPacket already records why a strict flag
     * test is wrong: "dxgmms2 is free to carry incidental command flags (for
     * example NullRendering) in addition to Paging."  So report the fence
     * complete and count the shape; a real firmware/queue fault still reaches
     * dxgkrnl through the completion store's own fault path. */
    if (pSubmitCommand->Flags.Paging ? !valid_paging : !valid_present) {
        (void)InterlockedIncrement(&adapter->LegacyUnexpectedShapeCount);
        (void)InterlockedExchange(
            &adapter->LegacyUnexpectedShapeFlags,
            (LONG)pSubmitCommand->Flags.Value);
        (void)InterlockedExchange(
            &adapter->LegacyUnexpectedShapeFence,
            (LONG)pSubmitCommand->SubmissionFenceId);
    }
    if (!(pSubmitCommand->Flags.Paging
              ? AgxwCompletionEnqueuePagingFence(
                    adapter, pSubmitCommand->SubmissionFenceId, FALSE)
              : AgxwCompletionEnqueueImmediateFence(
                    adapter, pSubmitCommand->SubmissionFenceId, FALSE))) {
        /* The preallocated FIFO is sized to the scheduler submission ledger.
         * Exhaustion means dxgkrnl issued more unacknowledged paging packets
         * than the adapter can own. Preserve the older fences and fail-stop;
         * overwriting one would create an undetectable scheduler hang. */
        (void)InterlockedExchange(&adapter->CompletionPoisoned, 1);
        (void)InterlockedExchange(&adapter->MailboxPoisoned, 1);
        (VOID)InterlockedDecrement(&adapter->SubmitInFlight);
        return STATUS_SUCCESS;
    }
    (VOID)InterlockedDecrement(&adapter->SubmitInFlight);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueryCurrentFence(
    CONST HANDLE hAdapter,
    DXGKARG_QUERYCURRENTFENCE *pCurrentFence)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    UINT completed;
    UINT current;

    if (adapter == NULL || pCurrentFence == NULL ||
        pCurrentFence->NodeOrdinal >= AGXW_NODE_COUNT ||
        pCurrentFence->EngineOrdinal != 0u)
        return STATUS_INVALID_PARAMETER;
    if (AgxwNodeIsAuxiliary(pCurrentFence->NodeOrdinal)) {
        pCurrentFence->CurrentFence = AgxwVideoNodeQueryCurrentFence(
            adapter, pCurrentFence->NodeOrdinal);
        return STATUS_SUCCESS;
    }
    /* VA-interlock triage census: dxgkrnl polling this DDI while a paging
     * packet is outstanding is itself evidence of where it thinks the
     * stall is.  Throttle the registry mirror to every 16th poll so a
     * tight dxgkrnl polling loop cannot flood the device key. */
    if ((InterlockedIncrement(&adapter->VaDiagQcfCount) & 0xF) == 1)
        (void)InterlockedExchange(&adapter->VaDiagDirty, 1);
    /* Flush every retryable completion source that can safely be drained at
     * PASSIVE_LEVEL before taking the scheduler-visible fence snapshot. */
    AgxwCompletionRetryLegacyNotification(adapter);
    if (InterlockedCompareExchange(
            &adapter->CompletionPoisoned, 0, 0) == 0)
        (void)AgxwCompletionDrainApplicationRing(adapter);
    /* 178-fence: never behind a refused fence whose earlier fences have all
     * completed. The drain makes the notion durable; the reach answers it
     * even when the boundary was busy. The notion is read again after the
     * scan: a completion that cleared a slot meanwhile wrote it first. */
    (void)AgxwCompletionDrainRefusedFences(adapter);
    completed = (UINT)InterlockedCompareExchange(
        &adapter->LastCompletedFence, 0, 0);
    current = AgxwCompletionRefusedFenceReach(adapter, completed);
    completed = (UINT)InterlockedCompareExchange(
        &adapter->LastCompletedFence, 0, 0);
    if (AgxwFenceIdIsNewer(completed, current))
        current = AgxwCompletionRefusedFenceReach(adapter, completed);
    pCurrentFence->CurrentFence = current;
    return STATUS_SUCCESS;
}

/* =========================================================================
 * Auxiliary WDDM Engine Nodes:
 *   Node 1: Video Decode
 *   Node 2: Video Encode
 *   Node 3: Copy
 *   Node 4: Video Processing
 *
 * Tracks in-flight telemetry DMA packets independently of Node 0
 * (3D/Compute) so Windows Task Manager displays each engine graph with
 * real VidSch running-time utilization.
 *
 * IRQL & locking contract:
 *   - Per-node state lives in non-paged AGXW_ADAPTER::VideoNodes[0..3]
 *     (indexed by NodeOrdinal - 1u), protected by Node->Lock (KSPIN_LOCK).
 *   - DxgkCbNotifyInterrupt is ONLY called at DIRQL inside
 *     AgxwVideoNodeSynchronizedNotify via AgxwSynchronizeDxgkInterrupt
 *     (which requires PASSIVE_LEVEL), NEVER from DISPATCH_LEVEL and NEVER
 *     while holding Node->Lock.
 *   - Node 0's LastCompletedFence / SubmitNewestFence / RefusedFences are
 *     never touched by Nodes 1..4.
 * ========================================================================= */

#define AGXW_VIDEO_WORK_QUEUED      1L
#define AGXW_VIDEO_WORK_RERUN       2L
#define AGXW_VIDEO_SYNC_MAX_RETRIES 24u
#define AGXW_VIDEO_FLUSH_MAX_PASSES 16u
#define AGXW_VIDEO_STOP_WAIT_STEPS  5000u

typedef struct _AGXW_VIDEO_SYNC_NOTIFY_CTX {
    PAGXW_ADAPTER Adapter;
    PAGXW_VIDEO_NODE_STATE Node;
    BOOLEAN SendComplete;
    ULONG CompleteFenceId;
    BOOLEAN SendPreempt;
    ULONG PreemptFenceId;
    BOOLEAN NotifiedAny;
} AGXW_VIDEO_SYNC_NOTIFY_CTX, *PAGXW_VIDEO_SYNC_NOTIFY_CTX;

static VOID AgxwVideoNodeWatchdogDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2);
static VOID AgxwVideoNodeNotifyWorker(_In_ PVOID Parameter);

static PAGXW_VIDEO_NODE_STATE AgxwVideoNodeGet(
    _In_opt_ PAGXW_ADAPTER Adapter, UINT NodeOrdinal)
{
    if (Adapter == NULL || !AgxwNodeIsAuxiliary(NodeOrdinal))
        return NULL;
    return &Adapter->VideoNodes[NodeOrdinal - 1u];
}

static VOID AgxwVideoNodeQueueNotifyWorker(
    _Inout_ PAGXW_VIDEO_NODE_STATE Node)
{
    if (Node == NULL || !Node->Initialized)
        return;
    for (;;) {
        LONG cur = InterlockedCompareExchange(&Node->NotifyWorkState, 0, 0);
        if ((cur & AGXW_VIDEO_WORK_QUEUED) != 0) {
            if ((cur & AGXW_VIDEO_WORK_RERUN) != 0)
                return;
            if (InterlockedCompareExchange(
                    &Node->NotifyWorkState,
                    cur | AGXW_VIDEO_WORK_RERUN, cur) == cur)
                return;
        } else {
            if (InterlockedCompareExchange(
                    &Node->NotifyWorkState,
                    AGXW_VIDEO_WORK_QUEUED, cur) == cur) {
                ExQueueWorkItem(&Node->NotifyWorkItem, CriticalWorkQueue);
                return;
            }
        }
    }
}

static VOID AgxwVideoNodeArmTimerLocked(
    _Inout_ PAGXW_VIDEO_NODE_STATE Node,
    LONGLONG NowQpc,
    LONGLONG TargetQpc)
{
    LARGE_INTEGER dueTime;
    LONGLONG freq = Node->QpcFrequency > 0 ? Node->QpcFrequency : 24000000LL;
    LONGLONG remainingTicks = TargetQpc - NowQpc;
    LONGLONG remaining100ns;

    if (remainingTicks <= 0) {
        remaining100ns = 10000LL; /* 1 ms */
    } else {
        LONGLONG secs = remainingTicks / freq;
        LONGLONG rem = remainingTicks % freq;
        remaining100ns = secs * 10000000LL +
                         (rem * 10000000LL + freq - 1LL) / freq;
        if (remaining100ns < 10000LL)
            remaining100ns = 10000LL;
        if (remaining100ns >
            (LONGLONG)AGXW_VIDEO_NODE_MAX_TIMEOUT_MS * 10000LL) {
            remaining100ns =
                (LONGLONG)AGXW_VIDEO_NODE_MAX_TIMEOUT_MS * 10000LL;
        }
    }
    dueTime.QuadPart = -remaining100ns;
    (VOID)KeSetTimer(&Node->WatchdogTimer, dueTime, &Node->WatchdogDpc);
}

static VOID AgxwVideoNodeAdvanceLocked(
    _Inout_ PAGXW_VIDEO_NODE_STATE Node,
    LONGLONG NowQpc,
    _Out_ PBOOLEAN NeedNotify)
{
    BOOLEAN advanced = FALSE;
    BOOLEAN hasParked = FALSE;
    LONGLONG earliestDeadline = 0;
    ULONG i;

    *NeedNotify = FALSE;
    while (Node->Count > 0u) {
        PAGXW_VIDEO_NODE_SLOT slot = &Node->Ring[Node->Head];
        if (slot->Active && !slot->Done)
            break;
        if (slot->Active) {
            Node->PendingCompletedFence = slot->SubmissionFenceId;
            Node->HasPendingComplete = TRUE;
            advanced = TRUE;
        }
        RtlZeroMemory(slot, sizeof(*slot));
        Node->Head = (Node->Head + 1u) % AGXW_VIDEO_NODE_RING_CAPACITY;
        Node->Count--;
    }

    for (i = 0u; i < Node->Count; i++) {
        ULONG idx = (Node->Head + i) % AGXW_VIDEO_NODE_RING_CAPACITY;
        PAGXW_VIDEO_NODE_SLOT slot = &Node->Ring[idx];
        if (slot->Active && !slot->Done) {
            if (!hasParked || slot->DeadlineQpc < earliestDeadline) {
                earliestDeadline = slot->DeadlineQpc;
                hasParked = TRUE;
            }
        }
    }

    if (hasParked && Node->Active) {
        AgxwVideoNodeArmTimerLocked(Node, NowQpc, earliestDeadline);
    } else if (Node->Initialized) {
        (VOID)KeCancelTimer(&Node->WatchdogTimer);
    }

    if (advanced || Node->HasPendingComplete || Node->PreemptPending) {
        *NeedNotify = TRUE;
    }
}

static BOOLEAN AgxwVideoNodeSynchronizedNotify(_In_ PVOID Context)
{
    PAGXW_VIDEO_SYNC_NOTIFY_CTX ctx = (PAGXW_VIDEO_SYNC_NOTIFY_CTX)Context;
    PAGXW_ADAPTER adapter;
    PAGXW_VIDEO_NODE_STATE node;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA data;

    if (ctx == NULL || ctx->Adapter == NULL || ctx->Node == NULL)
        return FALSE;
    adapter = ctx->Adapter;
    node = ctx->Node;
    if (adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbNotifyInterrupt) ||
        adapter->DxgkInterface.DxgkCbNotifyInterrupt == NULL ||
        adapter->DxgkInterface.DeviceHandle == NULL)
        return FALSE;

    if (ctx->SendComplete) {
        UINT completed = (UINT)InterlockedCompareExchange(
            &node->LastCompletedFence, 0, 0);
        if (!node->HasCompletedFence ||
            AgxwFenceIdIsNewer(ctx->CompleteFenceId, completed)) {
            RtlZeroMemory(&data, sizeof(data));
            data.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
            data.DmaCompleted.SubmissionFenceId = ctx->CompleteFenceId;
            data.DmaCompleted.NodeOrdinal = node->NodeOrdinal;
            data.DmaCompleted.EngineOrdinal = 0u;
            adapter->DxgkInterface.DxgkCbNotifyInterrupt(
                adapter->DxgkInterface.DeviceHandle, &data);
            (VOID)InterlockedExchange(
                &node->LastCompletedFence, (LONG)ctx->CompleteFenceId);
            node->HasCompletedFence = TRUE;
            ctx->NotifiedAny = TRUE;
        }
    }

    if (ctx->SendPreempt) {
        if (!node->HasPreemptedFence ||
            ctx->PreemptFenceId != node->LastPreemptedFence) {
            RtlZeroMemory(&data, sizeof(data));
            data.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
            data.DmaPreempted.PreemptionFenceId = ctx->PreemptFenceId;
            data.DmaPreempted.NodeOrdinal = node->NodeOrdinal;
            data.DmaPreempted.EngineOrdinal = 0u;
            data.DmaPreempted.LastCompletedFenceId =
                (UINT)InterlockedCompareExchange(
                    &node->LastCompletedFence, 0, 0);
            adapter->DxgkInterface.DxgkCbNotifyInterrupt(
                adapter->DxgkInterface.DeviceHandle, &data);
            node->LastPreemptedFence = ctx->PreemptFenceId;
            node->HasPreemptedFence = TRUE;
            ctx->NotifiedAny = TRUE;
        }
    }

    return TRUE;
}

static VOID AgxwVideoNodeFlushNotifyPassive(
    _Inout_ PAGXW_VIDEO_NODE_STATE Node)
{
    PAGXW_ADAPTER adapter;
    ULONG pass;

    if (Node == NULL || !Node->Initialized ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    adapter = Node->Adapter;
    if (adapter == NULL)
        return;

    for (pass = 0u; pass < AGXW_VIDEO_FLUSH_MAX_PASSES; pass++) {
        AGXW_VIDEO_SYNC_NOTIFY_CTX syncCtx;
        KIRQL oldIrql;
        BOOLEAN sendComplete = FALSE;
        ULONG completeFence = 0u;
        BOOLEAN sendPreempt = FALSE;
        ULONG preemptFence = 0u;
        BOOLEAN cbResult = FALSE;
        NTSTATUS status = STATUS_SUCCESS;
        ULONG syncTry;
        BOOLEAN morePending = FALSE;

        if (adapter->Stopping || adapter->PnpRetainedStop ||
            !adapter->Started)
            return;

        KeAcquireSpinLock(&Node->Lock, &oldIrql);
        if (!Node->Active) {
            KeReleaseSpinLock(&Node->Lock, oldIrql);
            return;
        }
        sendComplete = Node->HasPendingComplete;
        completeFence = Node->PendingCompletedFence;
        sendPreempt = Node->PreemptPending;
        preemptFence = Node->PreemptFenceId;
        KeReleaseSpinLock(&Node->Lock, oldIrql);

        if (!sendComplete && !sendPreempt)
            return;

        RtlZeroMemory(&syncCtx, sizeof(syncCtx));
        syncCtx.Adapter = adapter;
        syncCtx.Node = Node;
        syncCtx.SendComplete = sendComplete;
        syncCtx.CompleteFenceId = completeFence;
        syncCtx.SendPreempt = sendPreempt;
        syncCtx.PreemptFenceId = preemptFence;

        for (syncTry = 0u; ; syncTry++) {
            cbResult = FALSE;
            status = AgxwSynchronizeDxgkInterrupt(
                adapter, AgxwVideoNodeSynchronizedNotify, &syncCtx,
                AGXW_SYNC_DEFAULT_MSG, &cbResult);
            if (status != STATUS_DEVICE_BUSY ||
                syncTry >= AGXW_VIDEO_SYNC_MAX_RETRIES ||
                !(*(const volatile BOOLEAN *)&Node->Active) ||
                adapter->Stopping || adapter->PnpRetainedStop ||
                !adapter->Started)
                break;
            KeStallExecutionProcessor(15u);
        }

        if (!NT_SUCCESS(status) || !cbResult) {
            KeAcquireSpinLock(&Node->Lock, &oldIrql);
            if (Node->Active &&
                (Node->HasPendingComplete || Node->PreemptPending)) {
                LARGE_INTEGER retryDue;
                retryDue.QuadPart = -10000LL; /* 1 ms */
                (VOID)KeSetTimer(&Node->WatchdogTimer, retryDue,
                                 &Node->WatchdogDpc);
            }
            KeReleaseSpinLock(&Node->Lock, oldIrql);
            return;
        }

        if (syncCtx.NotifiedAny) {
            (VOID)AgxwCompletionQueueDpc(adapter);
        }

        KeAcquireSpinLock(&Node->Lock, &oldIrql);
        if (sendComplete && Node->HasPendingComplete &&
            Node->PendingCompletedFence == completeFence) {
            Node->HasPendingComplete = FALSE;
        }
        if (sendPreempt && Node->PreemptPending &&
            Node->PreemptFenceId == preemptFence) {
            Node->PreemptPending = FALSE;
        }
        morePending = Node->Active &&
                      (Node->HasPendingComplete || Node->PreemptPending);
        KeReleaseSpinLock(&Node->Lock, oldIrql);

        if (!morePending)
            return;
    }

    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Node->Lock, &oldIrql);
        if (Node->Active &&
            (Node->HasPendingComplete || Node->PreemptPending)) {
            AgxwVideoNodeQueueNotifyWorker(Node);
        }
        KeReleaseSpinLock(&Node->Lock, oldIrql);
    }
}

static VOID AgxwVideoNodeNotifyWorker(_In_ PVOID Parameter)
{
    PAGXW_VIDEO_NODE_STATE node = (PAGXW_VIDEO_NODE_STATE)Parameter;

    if (node == NULL)
        return;

    for (;;) {
        for (;;) {
            LONG cur = InterlockedCompareExchange(&node->NotifyWorkState, 0, 0);
            if (InterlockedCompareExchange(
                    &node->NotifyWorkState,
                    cur & ~AGXW_VIDEO_WORK_RERUN, cur) == cur)
                break;
        }

        AgxwVideoNodeFlushNotifyPassive(node);

        if (InterlockedCompareExchange(
                &node->NotifyWorkState, 0, AGXW_VIDEO_WORK_QUEUED) ==
            AGXW_VIDEO_WORK_QUEUED) {
            return;
        }
    }
}

static VOID AgxwVideoNodeWatchdogDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    PAGXW_VIDEO_NODE_STATE node = (PAGXW_VIDEO_NODE_STATE)DeferredContext;
    LARGE_INTEGER nowQpc;
    BOOLEAN needNotify = FALSE;
    ULONG i;

    AGXW_UNUSED(Dpc);
    AGXW_UNUSED(SystemArgument1);
    AGXW_UNUSED(SystemArgument2);
    if (node == NULL)
        return;

    nowQpc = KeQueryPerformanceCounter(NULL);
    KeAcquireSpinLockAtDpcLevel(&node->Lock);
    if (!node->Active) {
        KeReleaseSpinLockFromDpcLevel(&node->Lock);
        return;
    }
    for (i = 0u; i < node->Count; i++) {
        ULONG idx = (node->Head + i) % AGXW_VIDEO_NODE_RING_CAPACITY;
        PAGXW_VIDEO_NODE_SLOT slot = &node->Ring[idx];
        if (slot->Active && !slot->Done &&
            slot->DeadlineQpc <= nowQpc.QuadPart) {
            slot->Done = TRUE;
        }
    }
    AgxwVideoNodeAdvanceLocked(node, nowQpc.QuadPart, &needNotify);
    if (needNotify) {
        AgxwVideoNodeQueueNotifyWorker(node);
    }
    KeReleaseSpinLockFromDpcLevel(&node->Lock);
}

_Use_decl_annotations_
VOID AgxwVideoNodesInitialize(PAGXW_ADAPTER Adapter)
{
    LARGE_INTEGER qpcFreq;
    ULONG i;

    if (Adapter == NULL)
        return;
    (VOID)KeQueryPerformanceCounter(&qpcFreq);

    for (i = 0u; i < AGXW_VIDEO_NODE_COUNT; i++) {
        PAGXW_VIDEO_NODE_STATE node = &Adapter->VideoNodes[i];
        RtlZeroMemory(node, sizeof(*node));
        KeInitializeSpinLock(&node->Lock);
        KeInitializeTimerEx(&node->WatchdogTimer, NotificationTimer);
        KeInitializeDpc(&node->WatchdogDpc, AgxwVideoNodeWatchdogDpc, node);
        ExInitializeWorkItem(
            &node->NotifyWorkItem, AgxwVideoNodeNotifyWorker, node);
        node->Adapter = Adapter;
        node->NodeOrdinal = 1u + i;
        node->QpcFrequency = qpcFreq.QuadPart > 0 ? qpcFreq.QuadPart : 24000000LL;
        node->Initialized = TRUE;
        node->Active = FALSE;
    }
}

_Use_decl_annotations_
VOID AgxwVideoNodesStart(PAGXW_ADAPTER Adapter)
{
    LARGE_INTEGER qpcFreq;
    ULONG i;

    if (Adapter == NULL)
        return;
    (VOID)KeQueryPerformanceCounter(&qpcFreq);

    for (i = 0u; i < AGXW_VIDEO_NODE_COUNT; i++) {
        PAGXW_VIDEO_NODE_STATE node = &Adapter->VideoNodes[i];
        KIRQL oldIrql;

        if (!node->Initialized)
            continue;
        KeAcquireSpinLock(&node->Lock, &oldIrql);
        RtlZeroMemory(node->Ring, sizeof(node->Ring));
        node->Head = 0u;
        node->Count = 0u;
        node->LastSubmittedFence = 0u;
        node->PendingCompletedFence = 0u;
        (VOID)InterlockedExchange(&node->LastCompletedFence, 0);
        node->PreemptFenceId = 0u;
        node->LastPreemptedFence = 0u;
        node->HasPendingComplete = FALSE;
        node->HasCompletedFence = FALSE;
        node->PreemptPending = FALSE;
        node->HasPreemptedFence = FALSE;
        if (qpcFreq.QuadPart > 0)
            node->QpcFrequency = qpcFreq.QuadPart;
        node->Active = TRUE;
        KeReleaseSpinLock(&node->Lock, oldIrql);
    }
}

_Use_decl_annotations_
VOID AgxwVideoNodesStop(PAGXW_ADAPTER Adapter)
{
    ULONG i;
    BOOLEAN anyInitialized = FALSE;

    if (Adapter == NULL)
        return;

    for (i = 0u; i < AGXW_VIDEO_NODE_COUNT; i++) {
        PAGXW_VIDEO_NODE_STATE node = &Adapter->VideoNodes[i];
        KIRQL oldIrql;

        if (!node->Initialized)
            continue;
        anyInitialized = TRUE;
        KeAcquireSpinLock(&node->Lock, &oldIrql);
        node->Active = FALSE;
        (VOID)KeCancelTimer(&node->WatchdogTimer);
        KeReleaseSpinLock(&node->Lock, oldIrql);
    }

    if (!anyInitialized)
        return;

    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        KeFlushQueuedDpcs();
        for (i = 0u; i < AGXW_VIDEO_NODE_COUNT; i++) {
            PAGXW_VIDEO_NODE_STATE node = &Adapter->VideoNodes[i];
            ULONG step;

            if (!node->Initialized)
                continue;
            for (step = 0u; step < AGXW_VIDEO_STOP_WAIT_STEPS; step++) {
                LARGE_INTEGER delay;
                if (InterlockedCompareExchange(&node->NotifyWorkState, 0, 0) == 0)
                    break;
                delay.QuadPart = -10000LL; /* 1 ms */
                (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
            }
        }
    }

    for (i = 0u; i < AGXW_VIDEO_NODE_COUNT; i++) {
        PAGXW_VIDEO_NODE_STATE node = &Adapter->VideoNodes[i];
        KIRQL oldIrql;

        if (!node->Initialized)
            continue;
        KeAcquireSpinLock(&node->Lock, &oldIrql);
        RtlZeroMemory(node->Ring, sizeof(node->Ring));
        node->Head = 0u;
        node->Count = 0u;
        node->HasPendingComplete = FALSE;
        node->PreemptPending = FALSE;
        KeReleaseSpinLock(&node->Lock, oldIrql);
    }
}

static BOOLEAN AgxwVideoNodeSubmitCommon(
    _Inout_ PAGXW_ADAPTER Adapter,
    UINT NodeOrdinal,
    ULONG SubmissionFenceId,
    _In_opt_ PVOID OwnerContext,
    BOOLEAN SchedulerControlPacket,
    _In_reads_bytes_opt_(PrivateSize) const VOID *PrivateData,
    UINT PrivateSize)
{
    PAGXW_VIDEO_NODE_STATE node = AgxwVideoNodeGet(Adapter, NodeOrdinal);
    BOOLEAN park = FALSE;
    UINT64 tag = 0u;
    ULONG timeoutMs = AGXW_VIDEO_NODE_MIN_TIMEOUT_MS;
    LARGE_INTEGER qpcFreq;
    LARGE_INTEGER nowQpc;
    LONGLONG deadlineQpc = 0;
    KIRQL oldIrql;
    BOOLEAN needNotify = FALSE;
    BOOLEAN advanceNotify = FALSE;
    PAGXW_VIDEO_NODE_SLOT slot;

    if (node == NULL || !node->Initialized)
        return FALSE;

    if (!SchedulerControlPacket && PrivateData != NULL &&
        PrivateSize >= sizeof(struct agxw_video_dma_private)) {
        struct agxw_video_dma_private priv;
        RtlCopyMemory(&priv, PrivateData, sizeof(priv));
        if (priv.magic == AGXW_VIDEO_DMA_MAGIC &&
            priv.version == AGXW_VIDEO_DMA_VERSION &&
            priv.op == AGXW_VIDEO_DMA_OP_BEGIN &&
            priv.tag != 0u) {
            park = TRUE;
            tag = priv.tag;
            timeoutMs = priv.timeout_ms;
            if (timeoutMs < AGXW_VIDEO_NODE_MIN_TIMEOUT_MS)
                timeoutMs = AGXW_VIDEO_NODE_MIN_TIMEOUT_MS;
            else if (timeoutMs > AGXW_VIDEO_NODE_MAX_TIMEOUT_MS)
                timeoutMs = AGXW_VIDEO_NODE_MAX_TIMEOUT_MS;
        }
    }

    nowQpc = KeQueryPerformanceCounter(&qpcFreq);
    if (park) {
        LONGLONG freq = qpcFreq.QuadPart > 0
                            ? qpcFreq.QuadPart
                            : (node->QpcFrequency > 0
                                   ? node->QpcFrequency
                                   : 24000000LL);
        LONGLONG deltaTicks = (freq * (LONGLONG)timeoutMs + 999LL) / 1000LL;
        deadlineQpc = nowQpc.QuadPart + deltaTicks;
    }

    KeAcquireSpinLock(&node->Lock, &oldIrql);
    if (!node->Active) {
        KeReleaseSpinLock(&node->Lock, oldIrql);
        return FALSE;
    }
    if (qpcFreq.QuadPart > 0)
        node->QpcFrequency = qpcFreq.QuadPart;

    if (node->Count >= AGXW_VIDEO_NODE_RING_CAPACITY) {
        node->Ring[node->Head].Done = TRUE;
        AgxwVideoNodeAdvanceLocked(node, nowQpc.QuadPart, &needNotify);
    }

    slot = &node->Ring[(node->Head + node->Count) %
                       AGXW_VIDEO_NODE_RING_CAPACITY];
    RtlZeroMemory(slot, sizeof(*slot));
    slot->Active = TRUE;
    slot->Done = park ? FALSE : TRUE;
    slot->SubmissionFenceId = SubmissionFenceId;
    slot->OwnerContext = OwnerContext;
    slot->Tag = tag;
    slot->DeadlineQpc = deadlineQpc;
    node->Count++;
    node->LastSubmittedFence = SubmissionFenceId;

    AgxwVideoNodeAdvanceLocked(node, nowQpc.QuadPart, &advanceNotify);
    if (needNotify || advanceNotify) {
        AgxwVideoNodeQueueNotifyWorker(node);
    }
    KeReleaseSpinLock(&node->Lock, oldIrql);
    return TRUE;
}

_Use_decl_annotations_
NTSTATUS AgxwVideoNodeSubmitVirtual(
    PAGXW_ADAPTER Adapter,
    CONST DXGKARG_SUBMITCOMMANDVIRTUAL *Submit)
{
    BOOLEAN schedulerControl;
    UINT privateSize = 0u;
    BOOLEAN ok;

    if (Adapter == NULL || Submit == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Submit->EngineOrdinal != 0u)
        return STATUS_INVALID_PARAMETER;
    if (!AgxwSubmitDrainGateAcquire(Adapter))
        return STATUS_INVALID_PARAMETER;

    schedulerControl =
        (Submit->Flags.Paging || Submit->Flags.ContextSwitch) ? TRUE : FALSE;
    if (!schedulerControl && Submit->pDmaBufferPrivateData != NULL &&
        Submit->DmaBufferUmdPrivateDataSize >=
            sizeof(struct agxw_video_dma_private) &&
        Submit->DmaBufferUmdPrivateDataSize <=
            Submit->DmaBufferPrivateDataSize) {
        privateSize = Submit->DmaBufferUmdPrivateDataSize;
    }
    ok = AgxwVideoNodeSubmitCommon(
        Adapter, Submit->NodeOrdinal, Submit->SubmissionFenceId,
        Submit->hContext, schedulerControl,
        Submit->pDmaBufferPrivateData, privateSize);
    AgxwSubmitDrainGateRelease(Adapter);
    return ok ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

_Use_decl_annotations_
NTSTATUS AgxwVideoNodeSubmitLegacy(
    PAGXW_ADAPTER Adapter,
    CONST DXGKARG_SUBMITCOMMAND *Submit)
{
    BOOLEAN schedulerControl;
    const VOID *privPtr = NULL;
    UINT privSize = 0u;

    /* DxgkDdiSubmitCommand is documented as no-fail. */
    if (Adapter == NULL || Submit == NULL)
        return STATUS_SUCCESS;
    if (Submit->EngineOrdinal != 0u)
        return STATUS_SUCCESS;
    if (!AgxwSubmitDrainGateAcquire(Adapter))
        return STATUS_SUCCESS;

    schedulerControl =
        (Submit->Flags.Paging || Submit->Flags.ContextSwitch) ? TRUE : FALSE;
    if (!schedulerControl && Submit->pDmaBufferPrivateData != NULL) {
        UINT start = Submit->DmaBufferPrivateDataSubmissionStartOffset;
        UINT end = Submit->DmaBufferPrivateDataSubmissionEndOffset;
        if (start <= end && end <= Submit->DmaBufferPrivateDataSize &&
            (end - start) >= sizeof(struct agxw_video_dma_private)) {
            privPtr = (const UCHAR *)Submit->pDmaBufferPrivateData + start;
            privSize = end - start;
        }
    }
    (VOID)AgxwVideoNodeSubmitCommon(
        Adapter, Submit->NodeOrdinal, Submit->SubmissionFenceId,
        Submit->hContext, schedulerControl, privPtr, privSize);
    AgxwSubmitDrainGateRelease(Adapter);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwVideoNodePreempt(
    PAGXW_ADAPTER Adapter,
    CONST DXGKARG_PREEMPTCOMMAND *Preempt)
{
    PAGXW_VIDEO_NODE_STATE node;
    LARGE_INTEGER nowQpc;
    KIRQL oldIrql;
    BOOLEAN needNotify = FALSE;
    ULONG i;

    if (Adapter == NULL || Preempt == NULL)
        return STATUS_SUCCESS;
    node = AgxwVideoNodeGet(Adapter, Preempt->NodeOrdinal);
    if (node == NULL || !node->Initialized)
        return STATUS_SUCCESS;

    nowQpc = KeQueryPerformanceCounter(NULL);
    KeAcquireSpinLock(&node->Lock, &oldIrql);
    if (!node->Active) {
        KeReleaseSpinLock(&node->Lock, oldIrql);
        return STATUS_SUCCESS;
    }
    for (i = 0u; i < node->Count; i++) {
        ULONG idx = (node->Head + i) % AGXW_VIDEO_NODE_RING_CAPACITY;
        node->Ring[idx].Done = TRUE;
    }
    AgxwVideoNodeAdvanceLocked(node, nowQpc.QuadPart, &needNotify);
    node->PreemptPending = TRUE;
    node->PreemptFenceId = Preempt->PreemptionFenceId;
    AgxwVideoNodeQueueNotifyWorker(node);
    KeReleaseSpinLock(&node->Lock, oldIrql);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
UINT AgxwVideoNodeQueryCurrentFence(
    PAGXW_ADAPTER Adapter,
    UINT NodeOrdinal)
{
    PAGXW_VIDEO_NODE_STATE node = AgxwVideoNodeGet(Adapter, NodeOrdinal);

    if (node == NULL || !node->Initialized)
        return 0u;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        AgxwVideoNodeFlushNotifyPassive(node);
    }
    return (UINT)InterlockedCompareExchange(&node->LastCompletedFence, 0, 0);
}

_Use_decl_annotations_
VOID AgxwVideoNodeCompleteByTag(
    PAGXW_ADAPTER Adapter,
    UINT NodeOrdinal,
    UINT64 Tag)
{
    PAGXW_VIDEO_NODE_STATE node = AgxwVideoNodeGet(Adapter, NodeOrdinal);
    LARGE_INTEGER nowQpc;
    KIRQL oldIrql;
    BOOLEAN needNotify = FALSE;
    ULONG i;

    if (node == NULL || !node->Initialized || Tag == 0u)
        return;

    nowQpc = KeQueryPerformanceCounter(NULL);
    KeAcquireSpinLock(&node->Lock, &oldIrql);
    if (!node->Active) {
        KeReleaseSpinLock(&node->Lock, oldIrql);
        return;
    }
    for (i = 0u; i < node->Count; i++) {
        ULONG idx = (node->Head + i) % AGXW_VIDEO_NODE_RING_CAPACITY;
        PAGXW_VIDEO_NODE_SLOT slot = &node->Ring[idx];
        if (slot->Active && !slot->Done && slot->Tag == Tag) {
            slot->Done = TRUE;
        }
    }
    AgxwVideoNodeAdvanceLocked(node, nowQpc.QuadPart, &needNotify);
    if (needNotify && oldIrql != PASSIVE_LEVEL) {
        AgxwVideoNodeQueueNotifyWorker(node);
    }
    KeReleaseSpinLock(&node->Lock, oldIrql);

    if (needNotify && oldIrql == PASSIVE_LEVEL) {
        AgxwVideoNodeFlushNotifyPassive(node);
    }
}

_Use_decl_annotations_
VOID AgxwVideoNodeCompleteForContext(
    PAGXW_ADAPTER Adapter,
    PVOID OwnerContext,
    UINT NodeOrdinal)
{
    PAGXW_VIDEO_NODE_STATE node = AgxwVideoNodeGet(Adapter, NodeOrdinal);
    LARGE_INTEGER nowQpc;
    KIRQL oldIrql;
    BOOLEAN needNotify = FALSE;
    ULONG i;

    if (node == NULL || !node->Initialized || OwnerContext == NULL)
        return;

    nowQpc = KeQueryPerformanceCounter(NULL);
    KeAcquireSpinLock(&node->Lock, &oldIrql);
    if (!node->Active) {
        KeReleaseSpinLock(&node->Lock, oldIrql);
        return;
    }
    for (i = 0u; i < node->Count; i++) {
        ULONG idx = (node->Head + i) % AGXW_VIDEO_NODE_RING_CAPACITY;
        PAGXW_VIDEO_NODE_SLOT slot = &node->Ring[idx];
        if (slot->Active && slot->OwnerContext == OwnerContext) {
            slot->OwnerContext = NULL;
            slot->Done = TRUE;
        }
    }
    AgxwVideoNodeAdvanceLocked(node, nowQpc.QuadPart, &needNotify);
    if (needNotify && oldIrql != PASSIVE_LEVEL) {
        AgxwVideoNodeQueueNotifyWorker(node);
    }
    KeReleaseSpinLock(&node->Lock, oldIrql);

    if (needNotify && oldIrql == PASSIVE_LEVEL) {
        AgxwVideoNodeFlushNotifyPassive(node);
    }
}
