/* SPDX-License-Identifier: MIT */
/*
 * AppleAgxWddm -- DriverEntry, the DXGK DDI table, and adapter lifecycle.
 *
 * PROOF LEVEL: this compiles against the pinned WDK. It has NEVER been loaded
 * by dxgkrnl. Every DDI below that is not implemented returns
 * STATUS_NOT_IMPLEMENTED; none of them pretend to succeed.
 *
 * See ../README.md for the architecture decision and ../CONTRACT.md for the
 * kernel<->userspace ABI this driver will implement.
 */

#include "AppleAgxWddm.h"
#include "agxw_scheduler_notification.h"
#include "agxw_tdr_policy.h"
#if APPLE_DISPLAY_DIRECT_SESSION
#include "AppleDisplayDirectSessionPlatform.h"
#endif

#define AGXW_MAILBOX_RING_TAG 'RMWA'
#define AGXW_APPLICATION_RING_TAG 'AMWA'
#define AGXW_PAGING_DIAGNOSTICS_TAG 'DPWA'
#define AGXW_DMA_STOP_POLL_LIMIT 2000u
#define AGXW_DMA_STOP_POLL_STALL_US 50u
#define AGXW_MAILBOX_RETRY_FALLBACK_DELAY_100NS (-20000LL)
#define AGXW_SCHEDULER_DPC_MAX_PASSES 2u
#define AGXW_ARM64_CNTPCT_EL0 ARM64_SYSREG(3, 3, 14, 0, 1)

_Static_assert(AGXW_HW_STAGE_COUNT == AGXW_FULL_START_STAGE_COUNT,
               "FULL-start telemetry stage table drift");

static BOOLEAN AgxwQuiesceGpuDmaFailStop(
    PAGXW_ADAPTER Adapter, BOOLEAN RetainPagingTerminals);
static NTSTATUS AgxwFinishFailClosedPnpStop(PAGXW_ADAPTER Adapter);
static uint32_t AgxwTdrTransientOwnerMask(PAGXW_ADAPTER Adapter);
static NTSTATUS AgxwTryInPlaceTdrRecovery(PAGXW_ADAPTER Adapter);
static VOID AgxwPersistTdrPagingDiagnostics(PAGXW_ADAPTER Adapter);

static BOOLEAN AgxwMailboxRingPush(PAGXW_ADAPTER Adapter,
                                   const struct ntasi_asc_message *Message)
{
    LONG tail = Adapter->MailboxRingTail;
    LONG head = Adapter->MailboxRingHead;
    LONG next = (tail + 1) % (LONG)AGXW_MAILBOX_RING_CAPACITY;

    if (next == head) {
        return FALSE;
    }
    Adapter->MailboxRing[tail] = *Message;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Adapter->MailboxRingTail, next);
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AgxwMailboxRingPop(PAGXW_ADAPTER Adapter,
                           struct ntasi_asc_message *Message)
{
    LONG head;
    LONG tail;

    if (Adapter == NULL || Message == NULL || Adapter->MailboxRing == NULL) {
        return FALSE;
    }
    head = Adapter->MailboxRingHead;
    tail = Adapter->MailboxRingTail;
    if (head == tail) {
        return FALSE;
    }
    KeMemoryBarrier();
    *Message = Adapter->MailboxRing[head];
    (VOID)InterlockedExchange(
        &Adapter->MailboxRingHead,
        (head + 1) % (LONG)AGXW_MAILBOX_RING_CAPACITY);
    return TRUE;
}

static BOOLEAN AgxwApplicationRingPush(
    PAGXW_ADAPTER Adapter, const struct ntasi_asc_message *Message)
{
    LONG tail;
    LONG head;
    LONG next;
    LONG occupancy;
    LONG highWater;

    if (Adapter == NULL || Message == NULL ||
        Adapter->ApplicationRing == NULL) {
        return FALSE;
    }
    tail = InterlockedCompareExchange(
        &Adapter->ApplicationRingTail, 0, 0);
    head = InterlockedCompareExchange(
        &Adapter->ApplicationRingHead, 0, 0);
    next = (tail + 1) % (LONG)AGXW_APPLICATION_RING_CAPACITY;
    if (next == head) {
        return FALSE;
    }
    Adapter->ApplicationRing[tail] = *Message;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Adapter->ApplicationRingTail, next);

    /* The mailbox worker is the sole producer. The sampled head can only move
     * forward concurrently, so this is a conservative peak and can never
     * understate the occupancy that existed when this message was published. */
    occupancy = next >= head ? next - head :
        (LONG)AGXW_APPLICATION_RING_CAPACITY - head + next;
    for (;;) {
        highWater = InterlockedCompareExchange(
            &Adapter->MailboxApplicationRingHighWater, 0, 0);
        if (highWater >= occupancy ||
            InterlockedCompareExchange(
                &Adapter->MailboxApplicationRingHighWater,
                occupancy, highWater) == highWater) {
            break;
        }
    }
    return TRUE;
}

static BOOLEAN AgxwApplicationRingPending(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || Adapter->ApplicationRing == NULL) {
        return FALSE;
    }
    return InterlockedCompareExchange(
               &Adapter->ApplicationRingHead, 0, 0) !=
           InterlockedCompareExchange(
               &Adapter->ApplicationRingTail, 0, 0);
}

static BOOLEAN AgxwMailboxRuntimeFaulted(PAGXW_ADAPTER Adapter)
{
    return Adapter == NULL || !Adapter->FirmwareBooted ||
           InterlockedCompareExchange(
               &Adapter->MailboxOverflow, 0, 0) != 0 ||
           InterlockedCompareExchange(
               &Adapter->MailboxPoisoned, 0, 0) != 0 ||
           InterlockedCompareExchange(
               &Adapter->CompletionPoisoned, 0, 0) != 0 ||
           InterlockedCompareExchange(
               &Adapter->PagingPoisoned, 0, 0) != 0;
}

static NTSTATUS AgxwMailboxDrainRetainedApplication(
    PAGXW_ADAPTER Adapter)
{
    NTSTATUS status;

    (VOID)InterlockedIncrement(
        &Adapter->MailboxApplicationDrainCount);
    status = AgxwCompletionDrainApplicationRing(Adapter);
    if (status == STATUS_SUCCESS) {
        (VOID)InterlockedIncrement(
            &Adapter->MailboxApplicationDrainSuccessCount);
    } else if (status == STATUS_RETRY) {
        (VOID)InterlockedIncrement(
            &Adapter->MailboxApplicationDrainRetryCount);
    } else {
        (VOID)InterlockedIncrement(
            &Adapter->MailboxApplicationDrainFailureCount);
    }
    return status;
}

static BOOLEAN AgxwMailboxWorkerSetWaitApplication(
    PAGXW_ADAPTER Adapter)
{
    for (;;) {
        LONG state = InterlockedCompareExchange(
            &Adapter->MailboxWorkQueued, 0, 0);
        LONG desired;

        if ((state & AGXW_MAILBOX_WORK_ACTIVE) == 0 ||
            (state & AGXW_MAILBOX_WORK_CLOSED) != 0)
            return FALSE;
        if ((state & AGXW_MAILBOX_WORK_WAIT_APP) != 0)
            return TRUE;
        desired = state | AGXW_MAILBOX_WORK_WAIT_APP;
        if (InterlockedCompareExchange(
                &Adapter->MailboxWorkQueued, desired, state) == state)
            return TRUE;
    }
}

/* Return TRUE only after consuming a coalesced wake while retaining ACTIVE.
 * FALSE means ACTIVE was cleared and that successful CAS was this callback's
 * final adapter access. CLOSED and WAIT_APP remain published for the lifecycle
 * or completion owner that will reopen the mailbox. */
static BOOLEAN AgxwMailboxWorkerRelease(PAGXW_ADAPTER Adapter)
{
    for (;;) {
        LONG state = InterlockedCompareExchange(
            &Adapter->MailboxWorkQueued, 0, 0);
        LONG desired;

        if ((state & AGXW_MAILBOX_WORK_ACTIVE) == 0)
            return FALSE;
        if ((state & (AGXW_MAILBOX_WORK_CLOSED |
                      AGXW_MAILBOX_WORK_WAIT_APP)) != 0) {
            desired = state & ~AGXW_MAILBOX_WORK_ACTIVE;
            if (InterlockedCompareExchange(
                    &Adapter->MailboxWorkQueued, desired, state) == state)
                return FALSE;
            continue;
        }
        if ((state & AGXW_MAILBOX_WORK_WAKE) != 0) {
            desired = state & ~AGXW_MAILBOX_WORK_WAKE;
            if (InterlockedCompareExchange(
                    &Adapter->MailboxWorkQueued, desired, state) == state)
                return TRUE;
            continue;
        }
        desired = state & ~AGXW_MAILBOX_WORK_ACTIVE;
        if (InterlockedCompareExchange(
                &Adapter->MailboxWorkQueued, desired, state) == state)
            return FALSE;
    }
}

_Use_decl_annotations_
VOID AgxwMailboxClose(PAGXW_ADAPTER Adapter)
{
    LONG state;

    if (Adapter == NULL)
        return;
    for (;;) {
        LONG desired;

        state = InterlockedCompareExchange(
            &Adapter->MailboxWorkQueued, 0, 0);
        desired = state | AGXW_MAILBOX_WORK_CLOSED;
        if (state == desired || InterlockedCompareExchange(
                &Adapter->MailboxWorkQueued, desired, state) == state)
            break;
    }
    (VOID)InterlockedExchange(&Adapter->MailboxQuiescing, 1);
    KeMemoryBarrier();
}

_Use_decl_annotations_
VOID AgxwMailboxOpen(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;

    (VOID)InterlockedExchange(&Adapter->MailboxQuiescing, 0);
    KeMemoryBarrier();
    for (;;) {
        LONG state = InterlockedCompareExchange(
            &Adapter->MailboxWorkQueued, 0, 0);
        LONG desired = state & ~AGXW_MAILBOX_WORK_CLOSED;

        /* A closed epoch has no delayed completion owner. Once ACTIVE is
         * gone, WAIT_APP is stale even if its retained head survived; the
         * unconditional kick below must create the new retry owner. */
        if ((state & AGXW_MAILBOX_WORK_ACTIVE) == 0 ||
            !AgxwApplicationRingPending(Adapter))
            desired &= ~AGXW_MAILBOX_WORK_WAIT_APP;
        if (state == desired || InterlockedCompareExchange(
                &Adapter->MailboxWorkQueued, desired, state) == state)
            break;
    }
    AgxwMailboxQueueWorker(Adapter);
}

_Use_decl_annotations_
VOID AgxwMailboxCompletionProgress(PAGXW_ADAPTER Adapter)
{
    LONG previous;

    if (Adapter == NULL || AgxwApplicationRingPending(Adapter))
        return;
    for (;;) {
        LONG state = InterlockedCompareExchange(
            &Adapter->MailboxWorkQueued, 0, 0);
        LONG desired;

        if ((state & AGXW_MAILBOX_WORK_WAIT_APP) == 0)
            return;
        desired = state & ~AGXW_MAILBOX_WORK_WAIT_APP;
        previous = InterlockedCompareExchange(
            &Adapter->MailboxWorkQueued, desired, state);
        if (previous == state)
            break;
    }
    AgxwMailboxQueueWorker(Adapter);
}

_Use_decl_annotations_
BOOLEAN AgxwMailboxDrainAfterCompletionQuiesce(PAGXW_ADAPTER Adapter)
{
    uint32_t attempt;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    for (attempt = 0u; attempt < AGXW_DMA_STOP_POLL_LIMIT; attempt++) {
        LONG state = InterlockedCompareExchange(
            &Adapter->MailboxWorkQueued, 0, 0);

        if ((state & AGXW_MAILBOX_WORK_CLOSED) != 0 ||
            InterlockedCompareExchange(
                &Adapter->MailboxQuiescing, 0, 0) != 0) {
            return FALSE;
        }
        if (Adapter->MailboxRingHead == Adapter->MailboxRingTail &&
            !AgxwApplicationRingPending(Adapter) &&
            (state & (AGXW_MAILBOX_WORK_ACTIVE |
                      AGXW_MAILBOX_WORK_WAIT_APP |
                      AGXW_MAILBOX_WORK_WAKE)) == 0) {
            return TRUE;
        }

        /* Completion quiesce canceled the timer which normally owns a parked
         * WAIT_APP retry. If no callback is active, atomically retract that
         * stale ownership claim before QueueWorker acquires ACTIVE. The Stop
         * thread does not cross the reversible display boundary until this
         * transfer drains both software rings. */
        if ((state & AGXW_MAILBOX_WORK_ACTIVE) == 0 &&
            (state & AGXW_MAILBOX_WORK_WAIT_APP) != 0) {
            LONG desired = state & ~AGXW_MAILBOX_WORK_WAIT_APP;

            if (InterlockedCompareExchange(
                    &Adapter->MailboxWorkQueued, desired, state) != state)
                continue;
        }
        AgxwMailboxQueueWorker(Adapter);
        KeStallExecutionProcessor(AGXW_DMA_STOP_POLL_STALL_US);
    }
    return InterlockedCompareExchange(
               &Adapter->MailboxQuiescing, 0, 0) == 0 &&
        (InterlockedCompareExchange(
             &Adapter->MailboxWorkQueued, 0, 0) &
         AGXW_MAILBOX_WORK_CLOSED) == 0 &&
        Adapter->MailboxRingHead == Adapter->MailboxRingTail &&
        !AgxwApplicationRingPending(Adapter) &&
        (InterlockedCompareExchange(
             &Adapter->MailboxWorkQueued, 0, 0) &
         (AGXW_MAILBOX_WORK_ACTIVE |
          AGXW_MAILBOX_WORK_WAIT_APP |
          AGXW_MAILBOX_WORK_WAKE)) == 0;
}

_Use_decl_annotations_
BOOLEAN AgxwMailboxAbortDrainAndClose(PAGXW_ADAPTER Adapter)
{
    uint32_t attempt;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;

    /* CLOSED contends with QueueWorker's 0 -> ACTIVE admission on the same
     * word. Once it is visible, no new executive callback can be queued. An
     * already-running callback observes CLOSED at its next entry/retry check
     * and releases ACTIVE as its final adapter access. */
    AgxwMailboxClose(Adapter);
    for (attempt = 0u; attempt < AGXW_DMA_STOP_POLL_LIMIT; attempt++) {
        LONG state = InterlockedCompareExchange(
            &Adapter->MailboxWorkQueued, 0, 0);

        if ((state & AGXW_MAILBOX_WORK_ACTIVE) == 0) {
            LONG desired = (state | AGXW_MAILBOX_WORK_CLOSED) &
                ~(AGXW_MAILBOX_WORK_WAIT_APP |
                  AGXW_MAILBOX_WORK_WAKE);

            if (state == desired || InterlockedCompareExchange(
                    &Adapter->MailboxWorkQueued, desired, state) == state)
                return TRUE;
            continue;
        }
        KeStallExecutionProcessor(AGXW_DMA_STOP_POLL_STALL_US);
    }
    return FALSE;
}

static VOID AgxwMailboxWorker(PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    NTSTATUS completion_status = STATUS_SUCCESS;
    BOOLEAN completion_status_valid = FALSE;

    if (adapter == NULL) {
        return;
    }
drain_again:
    completion_status = STATUS_SUCCESS;
    completion_status_valid = FALSE;
    if ((InterlockedCompareExchange(
             &adapter->MailboxWorkQueued, 0, 0) &
         AGXW_MAILBOX_WORK_CLOSED) != 0 ||
        InterlockedCompareExchange(
            &adapter->MailboxQuiescing, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &adapter->MailboxBootPolling, 0, 0) != 0 ||
        !agxw_mailbox_runtime_service_ready(
            adapter->HardwarePrepared ? true : false,
            adapter->FirmwareBooted ? true : false,
            adapter->RtkitInitialized ? true : false,
            adapter->AscCpuStarted ? true : false,
            adapter->FirmwareState.transition_active != 0u,
            adapter->InitdataGraphReady ? true : false,
            adapter->InitdataPublished ? true : false,
            adapter->EventChannelReady ? true : false)) {
        /* The synchronous RTKit boot owns HELLO and the complete EP0
         * handshake. In particular, never service a pre-boot replay if a
         * future interrupt-lifecycle change places one in the ring:
         * ntasi_rtkit_runtime_service() accepts HELLO and discards it, while
         * ntasi_rtkit_runtime_boot() then waits forever for the message that
         * was just consumed. */
        if (AgxwMailboxWorkerRelease(adapter))
            goto drain_again;
        return;
    }
    if (InterlockedCompareExchange(
            &adapter->MailboxOverflow, 0, 0) != 0) {
        (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 1);
    }

    while (InterlockedCompareExchange(
               &adapter->MailboxPoisoned, 0, 0) == 0 &&
           InterlockedCompareExchange(
               &adapter->MailboxQuiescing, 0, 0) == 0 &&
           (InterlockedCompareExchange(
                &adapter->MailboxWorkQueued, 0, 0) &
            AGXW_MAILBOX_WORK_CLOSED) == 0) {
        struct ntasi_asc_message application_message;
        int result;

        /* Match Asahi's AGX RTKit receive rule: handle the retained RX
         * doorbell before consuming the next raw mailbox message. The
         * application ring is therefore retry storage, not an unbounded
         * staging batch. STATUS_RETRY leaves both FIFO heads untouched. */
        if (AgxwApplicationRingPending(adapter)) {
            if (!AgxwMailboxWorkerSetWaitApplication(adapter))
                break;
            completion_status =
                AgxwMailboxDrainRetainedApplication(adapter);
            completion_status_valid = TRUE;
            if (!AgxwApplicationRingPending(adapter)) {
                AgxwMailboxCompletionProgress(adapter);
                /* RETRY can mean another completion owner won. If that owner
                 * committed the retained head, the Asahi ordering dependency
                 * is satisfied and raw service may resume. */
                if (completion_status == STATUS_RETRY) {
                    completion_status = STATUS_SUCCESS;
                    completion_status_valid = FALSE;
                    continue;
                }
            }
            if (completion_status == STATUS_SUCCESS) {
                continue;
            }
            break;
        }

        if (adapter->MailboxRingHead == adapter->MailboxRingTail)
            break;

        result = ntasi_agx_rtkit_transport_service(
            &adapter->RtkitTransportState, &application_message);

        if (result == NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
            if (!AgxwApplicationRingPush(adapter, &application_message)) {
                /* With one producer and the pre-service drain above, this is
                 * an invariant failure, not flow control. The raw message was
                 * already consumed and cannot be reconstructed. */
                (VOID)InterlockedIncrement(
                    &adapter->MailboxApplicationDrainFailureCount);
                (VOID)InterlockedExchange(&adapter->MailboxOverflow, 1);
                (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 1);
            }
        } else if (result != NTASI_RTKIT_RUNTIME_OK &&
                   result != NTASI_RTKIT_RUNTIME_NO_MESSAGE) {
            (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 1);
        } else if (result == NTASI_RTKIT_RUNTIME_NO_MESSAGE) {
            break;
        }
    }
    if (InterlockedCompareExchange(
            &adapter->MailboxPoisoned, 0, 0) != 0) {
        AgxwNoteFirmwareDown(adapter);
    } else if (InterlockedCompareExchange(
                   &adapter->MailboxQuiescing, 0, 0) == 0 &&
               (InterlockedCompareExchange(
                    &adapter->MailboxWorkQueued, 0, 0) &
                AGXW_MAILBOX_WORK_CLOSED) == 0) {
        if (!completion_status_valid) {
            if (AgxwApplicationRingPending(adapter)) {
                if (AgxwMailboxWorkerSetWaitApplication(adapter)) {
                    completion_status =
                        AgxwMailboxDrainRetainedApplication(adapter);
                } else {
                    completion_status = STATUS_RETRY;
                }
            } else {
                completion_status =
                    AgxwCompletionDrainApplicationRing(adapter);
            }
            completion_status_valid = TRUE;
            if (!AgxwApplicationRingPending(adapter)) {
                AgxwMailboxCompletionProgress(adapter);
                if (completion_status == STATUS_RETRY)
                    completion_status = STATUS_SUCCESS;
            }
        }

        /* A drain that failed ONLY because completion was already poisoned is
         * not new evidence about the firmware.  AgxwCompletionDrainApplication
         * RingOwned() opens with
         *   if (CompletionPoisoned) return STATUS_DEVICE_HARDWARE_ERROR;
         * so once anything sets that latch every later drain reports a
         * hardware error, and escalating it here marked the firmware DOWN.
         * From then on AgxwMemoryAdapterReady() fails its FirmwareBooted arm
         * and EVERY DxgkDdiCreateAllocation returns STATUS_INVALID_PARAMETER,
         * so the compositor cannot allocate a single surface and the panel
         * goes black.  Measured chain: one submit failed at stage 15
         * (backing prepare, 0xC0000483) under pool pressure, its rollback
         * poisoned completion, and the next drain took the whole adapter with
         * it -- CREATE_ALLOCATION_FAILURE count=119 reason=no_firmware.
         *
         * The firmware is still running in that state; only completion
         * delivery is broken.  Losing completions is a TDR-class problem the
         * recovery paths already own.  Record the status and stop draining,
         * but do not convert it into "the GPU is gone". */
        if (completion_status != STATUS_SUCCESS &&
            completion_status != STATUS_RETRY &&
            InterlockedCompareExchange(
                &adapter->CompletionPoisoned, 0, 0) != 0) {
            (void)InterlockedExchange(
                &adapter->MailboxDrainFailStatus, (LONG)completion_status);
        } else if (completion_status != STATUS_SUCCESS &&
            completion_status != STATUS_RETRY) {
            /* This is the ONLY place a drain status retires the firmware
             * without going through AgxwCompletionPoisonAcceptedWorkSite(),
             * so POISON_SITE stays 0 and nothing anywhere records WHICH
             * status did it -- measured FIRMWARE_DOWN first_site=148 with
             * POISON_SITE site=0, which named the line but not the cause. */
            (void)InterlockedExchange(
                &adapter->MailboxDrainFailStatus, (LONG)completion_status);
            (void)InterlockedExchange(&adapter->MailboxPoisoned, 1);
            AgxwNoteFirmwareDown(adapter);
        }
    }

    /* RETRY with a retained head parks raw consumption. The independent 2-ms
     * completion poll is the delayed retry owner; there is no immediate DPC /
     * work-item ping-pong. A successful completion owner clears WAIT_APP and
     * kicks exactly one mailbox callback. */
    if (completion_status == STATUS_RETRY &&
        AgxwApplicationRingPending(adapter) &&
        adapter->FirmwareBooted && adapter->RtkitInitialized &&
        adapter->AscCpuStarted &&
        InterlockedCompareExchange(
            &adapter->MailboxPoisoned, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &adapter->MailboxQuiescing, 0, 0) == 0) {
        if (AgxwMailboxWorkerSetWaitApplication(adapter)) {
            if (!AgxwApplicationRingPending(adapter)) {
                AgxwMailboxCompletionProgress(adapter);
                completion_status = STATUS_SUCCESS;
                goto drain_again;
            }
            (VOID)InterlockedIncrement(
                &adapter->MailboxWorkerRetryParkCount);
            if (!AgxwCompletionArmMailboxRetry(adapter)) {
                LARGE_INTEGER retryDelay;

                (VOID)InterlockedIncrement(
                    &adapter->MailboxWorkerRetryArmFailureCount);
                /* A failed arm has not transferred retry ownership. Retain
                 * ACTIVE across a bounded PASSIVE delay, then recheck CLOSED
                 * and the retained head. Releasing WAIT_APP here would leave
                 * a live mailbox with neither a callback nor a timer owner. */
                retryDelay.QuadPart =
                    AGXW_MAILBOX_RETRY_FALLBACK_DELAY_100NS;
                (VOID)KeDelayExecutionThread(
                    KernelMode, FALSE, &retryDelay);
                goto drain_again;
            }
        }
        if (AgxwMailboxWorkerRelease(adapter))
            goto drain_again;
        return;
    }

    if (completion_status == STATUS_SUCCESS &&
        (adapter->MailboxRingHead != adapter->MailboxRingTail ||
         AgxwApplicationRingPending(adapter)) &&
        adapter->FirmwareBooted && adapter->RtkitInitialized &&
        adapter->AscCpuStarted &&
        InterlockedCompareExchange(
            &adapter->MailboxBootPolling, 0, 0) == 0 &&
        adapter->FirmwareState.transition_active == 0u &&
        InterlockedCompareExchange(
            &adapter->MailboxQuiescing, 0, 0) == 0) {
        goto drain_again;
    }

    if (AgxwMailboxWorkerRelease(adapter))
        goto drain_again;
    return;
}

_Use_decl_annotations_
VOID AgxwMailboxQueueWorker(PAGXW_ADAPTER Adapter)
{
    LONG state;

    if (Adapter == NULL || Adapter->MailboxRing == NULL) {
        return;
    }

    for (;;) {
        LONG desired;

        state = InterlockedCompareExchange(
            &Adapter->MailboxWorkQueued, 0, 0);
        if ((state & AGXW_MAILBOX_WORK_CLOSED) != 0)
            return;
        if ((state & (AGXW_MAILBOX_WORK_ACTIVE |
                      AGXW_MAILBOX_WORK_WAIT_APP)) != 0) {
            if ((state & AGXW_MAILBOX_WORK_WAKE) != 0)
                return;
            desired = state | AGXW_MAILBOX_WORK_WAKE;
            if (InterlockedCompareExchange(
                    &Adapter->MailboxWorkQueued, desired, state) != state)
                continue;
            (VOID)InterlockedIncrement(
                &Adapter->MailboxWorkerRerunRequestCount);
            return;
        }
        desired = (state & ~AGXW_MAILBOX_WORK_WAKE) |
                  AGXW_MAILBOX_WORK_ACTIVE;
        if (InterlockedCompareExchange(
                &Adapter->MailboxWorkQueued, desired, state) == state) {
            ExQueueWorkItem(
                &Adapter->MailboxWorkItem, DelayedWorkQueue);
            return;
        }
    }
}

/*
 * IRQL / PAGEABILITY CONTRACT -- do not weaken this without reading the note.
 *
 * This file deliberately declares NO `#pragma alloc_text(PAGE, ...)` and calls
 * NO `PAGED_CODE()`. Everything lands in .text, which is non-paged.
 *
 * That is not an oversight and it is not merely conservative. Several DXGK DDIs
 * are called at DISPATCH_LEVEL or above -- DxgkDdiPatch, DxgkDdiSubmitCommand,
 * DxgkDdiBuildPagingBuffer, DxgkDdiPreemptCommand, the ISR and the DPC -- and
 * a page fault above APC_LEVEL is bugcheck D1 (DRIVER_IRQL_NOT_LESS_OR_EQUAL).
 * The UTM/virtio-gpu WDDM miniport shipped that exact bug and had to fix it, so
 * it is a paid-for lesson rather than a hypothetical.
 *
 * The trap is that marking code pageable LOOKS like good practice and costs
 * nothing until the machine bugchecks under memory pressure -- which is to say,
 * on someone else's machine, months later. If pageability is ever wanted here,
 * it must be argued per-function against the documented IRQL of that specific
 * DDI, never applied file-wide.
 */

/* ---------------------------------------------------------------------------
 * Adapter lifecycle
 * ------------------------------------------------------------------------- */

/* 0.49.0.0: macOS-style dynamic unified GPU memory aperture sizing.
 * Queries installed OS physical memory and scales Segment 1 (Aperture) to 50%
 * of RAM (64 MiB aligned, clamped [1 GiB, 32 GiB]), with optional driver-key
 * override AgxwApertureSizeMb. Zero static RAM carveout and zero reboot needed
 * to grow/shrink GPU working set dynamically. */
static SIZE_T AgxwComputeDynamicApertureSize(PDEVICE_OBJECT PhysicalDeviceObject)
{
    const UINT64 kAlign = UINT64_C(64) * 1024u * 1024u;
    const UINT64 kMinBytes = (UINT64)AGXW_APERTURE_SEGMENT_SIZE; /* 1 GiB */
    const UINT64 kMaxBytes = UINT64_C(32) * 1024u * 1024u * 1024u; /* 32 GiB */
    UINT64 target = kMinBytes;
    ULONG overrideMb = 0u;

    if (PhysicalDeviceObject != NULL &&
        AgxwReadDriverKeyDword(PhysicalDeviceObject, L"AgxwApertureSizeMb",
                               &overrideMb) &&
        overrideMb != 0u) {
        UINT64 req = (UINT64)overrideMb * 1024u * 1024u;
        req &= ~(kAlign - 1u);
        if (req < kMinBytes)
            req = kMinBytes;
        if (req > kMaxBytes)
            req = kMaxBytes;
        return (SIZE_T)req;
    }

    if (KeGetCurrentIrql() <= APC_LEVEL) {
        PPHYSICAL_MEMORY_RANGE ranges = MmGetPhysicalMemoryRangesEx2(NULL, 0u);
        if (ranges != NULL) {
            UINT64 totalBytes = 0u;
            for (SIZE_T i = 0u; ; i++) {
                if (ranges[i].BaseAddress.QuadPart == 0 &&
                    ranges[i].NumberOfBytes.QuadPart == 0)
                    break;
                if (ranges[i].NumberOfBytes.QuadPart > 0) {
                    UINT64 len = (UINT64)ranges[i].NumberOfBytes.QuadPart;
                    if (totalBytes <= UINT64_MAX - len)
                        totalBytes += len;
                }
            }
            ExFreePool(ranges);
            if (totalBytes >= kMinBytes * 2u) {
                target = (totalBytes / 2u) & ~(kAlign - 1u);
                if (target < kMinBytes)
                    target = kMinBytes;
                if (target > kMaxBytes)
                    target = kMaxBytes;
            }
        }
    }
    return (SIZE_T)target;
}

/* Pure UMA dedicated VRAM reporting size for Segment 2 (reporting-only,
 * PopulatedFromSystemMemory=0, CpuVisible=0, zero physical RAM reserved).
 * Windows Settings -> System -> About (AboutSettingsHandlers.dll) skips any
 * DXGI adapter with DedicatedVideoMemory == 0, and games/engines check
 * DedicatedVideoMemory for texture-budget / VRAM-minimum gates. Default scales
 * to 25% of OS RAM aligned to 64 MiB and clamped [512 MiB, 4096 MiB] (capped
 * at ApertureSegmentSize); override via driver-key DWORD
 * AgxwUmaDedicatedVramMb (0 disables). */
static SIZE_T AgxwComputeUmaDedicatedVramSize(
    PDEVICE_OBJECT PhysicalDeviceObject,
    SIZE_T ApertureSegmentSize)
{
    const UINT64 kAlign = UINT64_C(64) * 1024u * 1024u;
    const UINT64 kDefaultBytes = UINT64_C(512) * 1024u * 1024u;
    const UINT64 kMinOverrideBytes = UINT64_C(64) * 1024u * 1024u;
    const UINT64 kMinAutoBytes = UINT64_C(512) * 1024u * 1024u;
    const UINT64 kMaxBytes = UINT64_C(4096) * 1024u * 1024u;
    ULONG overrideMb = 0u;
    UINT64 target = kDefaultBytes;

    if (PhysicalDeviceObject != NULL &&
        AgxwReadDriverKeyDword(PhysicalDeviceObject, L"AgxwUmaDedicatedVramMb",
                               &overrideMb)) {
        UINT64 req;
        if (overrideMb == 0u)
            return 0u;
        req = (UINT64)overrideMb * 1024u * 1024u;
        req &= ~((UINT64)AGXW_WDDM_LARGE_PAGE_SIZE - 1u);
        if (req < kMinOverrideBytes)
            req = kMinOverrideBytes;
        if (req > kMaxBytes)
            req = kMaxBytes;
        return (SIZE_T)req;
    }

    if (KeGetCurrentIrql() <= APC_LEVEL) {
        PPHYSICAL_MEMORY_RANGE ranges = MmGetPhysicalMemoryRangesEx2(NULL, 0u);
        if (ranges != NULL) {
            UINT64 totalBytes = 0u;
            for (SIZE_T i = 0u; ; i++) {
                if (ranges[i].BaseAddress.QuadPart == 0 &&
                    ranges[i].NumberOfBytes.QuadPart == 0)
                    break;
                if (ranges[i].NumberOfBytes.QuadPart > 0) {
                    UINT64 len = (UINT64)ranges[i].NumberOfBytes.QuadPart;
                    if (totalBytes <= UINT64_MAX - len)
                        totalBytes += len;
                }
            }
            ExFreePool(ranges);
            if (totalBytes >= kMinAutoBytes * 4u) {
                target = (totalBytes / 4u) & ~(kAlign - 1u);
                if (target < kMinAutoBytes)
                    target = kMinAutoBytes;
                if (target > kMaxBytes)
                    target = kMaxBytes;
            }
        }
    }
    if (ApertureSegmentSize != 0u && target > (UINT64)ApertureSegmentSize) {
        target = (UINT64)ApertureSegmentSize & ~(kAlign - 1u);
        if (target < kMinAutoBytes)
            target = (UINT64)ApertureSegmentSize;
    }
    return (SIZE_T)target;
}

static VOID AgxwWriteHardwareInfoString(_In_ HANDLE Key,
                                        _In_ PCWSTR Name,
                                        _In_ PCWSTR Value)
{
    UNICODE_STRING valueName;
    SIZE_T chars = 0u;
    ULONG byteLen;

    if (Name == NULL || Value == NULL)
        return;
    while (Value[chars] != L'\0' && chars < 255u)
        chars++;
    byteLen = (ULONG)((chars + 1u) * sizeof(WCHAR));
    RtlInitUnicodeString(&valueName, Name);
    (VOID)ZwSetValueKey(Key, &valueName, 0, REG_BINARY, (PVOID)Value, byteLen);
}

/* Populate standard WDDM HardwareInformation.* values in the adapter driver
 * key (Control\Video\{GUID}\0000) so KMTQAITYPE_ADAPTERREGISTRYINFO, dxdiag,
 * Win32_VideoController, and system-info utilities receive real GPU identity
 * and VRAM metadata. */
static VOID AgxwPublishHardwareInformation(_In_ const AGXW_ADAPTER *Adapter)
{
    HANDLE key = NULL;
    WCHAR profileNameBuf[48];
    PCWSTR adapterString = L"Apple Silicon AGX GPU";
    PCWSTR chipType = L"Apple Silicon AGX";
    ULONGLONG reportedBytes = 0u;
    ULONG memorySize32 = 0u;
    UNICODE_STRING valueName;
    uint32_t profileId;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;

    profileId = (Adapter->HardwareProfile != NULL)
        ? Adapter->HardwareProfile->id
        : AGXW_PROFILE_G14;
    if (profileId == AGXW_PROFILE_J715) {
        /* J715 (M4, G16G on 25G83 through the agx16 session): the names the
         * J715 packages and agx16kmd have always reported. */
        adapterString = L"Apple M4 GPU";
        chipType = L"Apple M4 (G16G)";
    } else if (profileId != AGXW_PROFILE_G14 && Adapter->HardwareProfile != NULL) {
        const char *ascii = agxw_profile_name(Adapter->HardwareProfile);
        ULONG n = 0u;
        while (n + 1u < RTL_NUMBER_OF(profileNameBuf) && ascii[n] != '\0') {
            profileNameBuf[n] = (WCHAR)(unsigned char)ascii[n];
            n++;
        }
        profileNameBuf[n] = L'\0';
        adapterString = profileNameBuf;
        chipType = profileNameBuf;
    } else if (Adapter->Identity.chip_id == 0x6030u) {
        adapterString = L"Apple M3 Pro G15S";
        chipType = L"Apple M3 Pro G15S";
    } else if (Adapter->Identity.chip_id == 0x6031u ||
               Adapter->Identity.chip_id == 0x6034u ||
               Adapter->Identity.gpu_generation == 15u) {
        adapterString = L"Apple M3 Max G15C";
        chipType = L"Apple M3 Max G15C";
    } else if (Adapter->Identity.chip_id == 0x8142u ||
               Adapter->Identity.gpu_generation == 17u) {
        adapterString = L"Apple M5 G17G";
        chipType = L"Apple M5 G17G";
    } else if (Adapter->Identity.chip_id == 0x8103u) {
        adapterString = L"Apple M1 G13G";
        chipType = L"Apple M1 G13G";
    } else if (Adapter->Identity.chip_id == 0x6000u ||
               Adapter->Identity.gpu_generation == 13u) {
        adapterString = L"Apple M1 Pro G13S";
        chipType = L"Apple M1 Pro G13S";
    } else {
        adapterString = L"Apple M2 Pro G14S";
        chipType = L"Apple M2 Pro G14S";
    }

    if (AgxwG17LocalPoolReady(Adapter)) {
        reportedBytes = Adapter->BackingPoolPartition.vidmm_local_size;
    } else if (!AgxwUsesAgx3Backend(Adapter) &&
               Adapter->BackingPoolPartition.vidmm_local_size != 0u) {
        reportedBytes = Adapter->BackingPoolPartition.vidmm_local_size;
    } else if (Adapter->UmaDedicatedVramSize != 0u) {
        reportedBytes = (ULONGLONG)Adapter->UmaDedicatedVramSize;
    } else {
        reportedBytes = (ULONGLONG)Adapter->ApertureSegmentSize;
    }
    memorySize32 = (reportedBytes > 0x7FFFF000ULL)
        ? 0x7FFFF000u
        : (ULONG)reportedBytes;

    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
                                            PLUGPLAY_REGKEY_DRIVER,
                                            KEY_SET_VALUE, &key)) ||
        key == NULL)
        return;

    AgxwWriteHardwareInfoString(key, L"HardwareInformation.AdapterString",
                                adapterString);
    AgxwWriteHardwareInfoString(key, L"HardwareInformation.ChipType",
                                chipType);
    AgxwWriteHardwareInfoString(key, L"HardwareInformation.DacType",
                                L"Integrated RAMDAC");
    AgxwWriteHardwareInfoString(key, L"HardwareInformation.BiosString",
                                L"Aurora Mu UEFI");

    RtlInitUnicodeString(&valueName, L"HardwareInformation.MemorySize");
    (VOID)ZwSetValueKey(key, &valueName, 0, REG_BINARY,
                        &memorySize32, (ULONG)sizeof(memorySize32));

    RtlInitUnicodeString(&valueName, L"HardwareInformation.qwMemorySize");
    (VOID)ZwSetValueKey(key, &valueName, 0, REG_QWORD,
                        &reportedBytes, (ULONG)sizeof(reportedBytes));

    (VOID)ZwClose(key);
}

_Use_decl_annotations_
static VOID AgxwTopoBlankInit(_Inout_ PAGXW_ADAPTER adapter);
static VOID AgxwTopoBlankCancel(_In_opt_ PAGXW_ADAPTER adapter, _In_ BOOLEAN PermanentStop);

static NTSTATUS AgxwAddDevice(const PDEVICE_OBJECT PhysicalDeviceObject,
                              PVOID *MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter;
    NTSTATUS status;

    if (PhysicalDeviceObject == NULL || MiniportDeviceContext == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    adapter = (PAGXW_ADAPTER)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             sizeof(AGXW_ADAPTER), AGXW_POOL_TAG);
    if (adapter == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(adapter, sizeof(*adapter));
    {
        LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);
        uint64_t z = (uint64_t)qpc.QuadPart ^
                     (uint64_t)KeQueryInterruptTime() ^
                     ((uint64_t)(ULONG_PTR)adapter * UINT64_C(0x9e3779b97f4a7c15));
        z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
        z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
        z ^= (z >> 31);
        adapter->UserBltAuthSecret = z != 0u ? z : UINT64_C(0x544c4255a5a55a5a);
    }
    adapter->MailboxWorkQueued = AGXW_MAILBOX_WORK_CLOSED;
    adapter->MailboxQuiescing = 1;
    status = AppleDisplayLibraryInitializeEmbedded(
        &adapter->Display, sizeof(adapter->Display),
        FIELD_OFFSET(APPLE_DISPLAY_DEVICE, Started),
        FIELD_OFFSET(APPLE_DISPLAY_DEVICE,
                     EmbeddedResourceInventoryReady),
        PhysicalDeviceObject);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(adapter, AGXW_POOL_TAG);
        return status;
    }
    adapter->DisplayInitialized = TRUE;
    AgxwInitializeDisplayFlip(adapter);
    AgxwTopoBlankInit(adapter);
    /* Publish a dynamic unified GPU memory aperture scaled to 50% of OS RAM
     * (clamped [1 GiB, 32 GiB]) from the first capability query. */
    adapter->ApertureSegmentSize =
        AgxwComputeDynamicApertureSize(PhysicalDeviceObject);
    adapter->UmaDedicatedVramSize =
        AgxwComputeUmaDedicatedVramSize(PhysicalDeviceObject,
                                        adapter->ApertureSegmentSize);
    /* Diagnostics are opt-in. Keep the pre-StartDevice window off too: full
     * capture materially perturbs DWM timing and is not correctness state. */
    adapter->TunableDiagnosticsLevel = (LONG)AGXW_DIAG_LEVEL_OFF;
    /* Elastic backing blocks are tracked here; the list must be live before
     * the first allocation can spill out of the carveout. */
    InitializeListHead(&adapter->BackingPoolElasticList);
    adapter->MailboxRing = (struct ntasi_asc_message *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        AGXW_MAILBOX_RING_CAPACITY * sizeof(*adapter->MailboxRing),
        AGXW_MAILBOX_RING_TAG);
    adapter->ApplicationRing =
        (struct ntasi_asc_message *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            AGXW_APPLICATION_RING_CAPACITY *
                sizeof(*adapter->ApplicationRing),
            AGXW_APPLICATION_RING_TAG);
    if (adapter->MailboxRing == NULL || adapter->ApplicationRing == NULL) {
        if (adapter->ApplicationRing != NULL) {
            ExFreePoolWithTag(adapter->ApplicationRing,
                              AGXW_APPLICATION_RING_TAG);
        }
        if (adapter->MailboxRing != NULL) {
            ExFreePoolWithTag(adapter->MailboxRing,
                              AGXW_MAILBOX_RING_TAG);
        }
        (VOID)AppleDisplayLibraryRemoveEmbedded(&adapter->Display);
        ExFreePoolWithTag(adapter, AGXW_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ExInitializeWorkItem(&adapter->MailboxWorkItem,
                         AgxwMailboxWorker, adapter);
    adapter->PhysicalDeviceObject = PhysicalDeviceObject;
    AgxwInitializeDisplayAllocationTrace(adapter);
    ExInitializePushLock(&adapter->DeviceLock);
    KeInitializeSpinLock(&adapter->LegacySchedulerLock);
    adapter->DxgkInterruptSynchronizeOwner = 0;
    ExInitializeFastMutex(&adapter->DxgkInterruptSynchronizeMutex);
    AgxwCompletionInitializeDeferred(adapter);
    AgxwVideoNodesInitialize(adapter);
    AgxwSubmitFenceDependencyInitialize(adapter);
    agxw_completion_store_init(&adapter->CompletionStore);
    agxw_hardware_state_init(&adapter->HardwareState);
    agxw_lifecycle_init(&adapter->Lifecycle);
    agxw_vm_table_init(&adapter->VmTable);
    agxw_context_table_init(&adapter->ContextTable);
    status = AgxwInitializePagingState(adapter);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(adapter->ApplicationRing,
                          AGXW_APPLICATION_RING_TAG);
        ExFreePoolWithTag(adapter->MailboxRing,
                          AGXW_MAILBOX_RING_TAG);
        (VOID)AppleDisplayLibraryRemoveEmbedded(&adapter->Display);
        ExFreePoolWithTag(adapter, AGXW_POOL_TAG);
        return status;
    }
    status = AgxwInitializeQueueBackend(adapter);
    if (!NT_SUCCESS(status)) {
        AgxwDestroyPagingState(adapter);
        ExFreePoolWithTag(adapter->ApplicationRing,
                          AGXW_APPLICATION_RING_TAG);
        ExFreePoolWithTag(adapter->MailboxRing,
                          AGXW_MAILBOX_RING_TAG);
        (VOID)AppleDisplayLibraryRemoveEmbedded(&adapter->Display);
        ExFreePoolWithTag(adapter, AGXW_POOL_TAG);
        return status;
    }
    AgxwInitializeUserUat(adapter);
    AgxwInitializeContext0(adapter);
    AgxwInitializeFirmwareHandoff(adapter);
    AgxwInitializeHardwareBackend(adapter);

    /* Identity is fixed at compile time for this target; the measured values
     * replace the pinned ones once the identity registers have been read in
     * StartDevice. Publishing it here means KMTQAITYPE_UMDRIVERPRIVATE has a
     * truthful answer even if firmware boot later fails. */
    adapter->Identity.magic = AGXW_ADAPTER_IDENTITY_MAGIC;
    adapter->Identity.version = AGXW_ADAPTER_IDENTITY_VERSION;
    adapter->Identity.struct_size = sizeof(struct agxw_adapter_identity);
    adapter->Identity.chip_id = AGXW_J414S_CHIP_ID;
    adapter->Identity.gpu_generation = AGXW_J414S_GPU_GENERATION;
    adapter->Identity.gpu_variant = AGXW_J414S_GPU_VARIANT;
    adapter->Identity.gpu_revision = AGXW_J414S_GPU_REVISION;
    adapter->Identity.contract_version = AGXW_CONTRACT_VERSION;
    adapter->Identity.params_blob_size = AGXW_PARAMS_GLOBAL_SIZE;
    adapter->Identity.submit_private_max_version =
        AGXW_SUBMIT_PRIVATE_VERSION_V5;

    *MiniportDeviceContext = adapter;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwHardwareStatusToNtStatus(
    int status,
    const struct agxw_hardware_state *state)
{
    switch (status) {
    case AGXW_HW_OK:
        return STATUS_SUCCESS;
    case AGXW_HW_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_HW_ERR_BACKEND_UNAVAILABLE:
        return STATUS_NOT_SUPPORTED;
    case AGXW_HW_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    case AGXW_HW_ERR_START:
    case AGXW_HW_ERR_ROLLBACK:
    case AGXW_HW_ERR_STOP:
        if (state != NULL && !NT_SUCCESS((NTSTATUS)state->backend_status)) {
            return (NTSTATUS)state->backend_status;
        }
        return STATUS_UNSUCCESSFUL;
    default:
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
}

static BOOLEAN AgxwLifecycleHasRetainedOwnership(
    const PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return FALSE;
    return Adapter->G17Session != NULL || Adapter->G17PrimaryPool != NULL ||
           Adapter->HardwareState.acquired_mask != 0u ||
           Adapter->DisplayStarted || Adapter->Display.Started ||
           Adapter->Display.DcpTakeoverActive ||
           Adapter->Display.PostDisplayOwned ||
           Adapter->Display.InheritedFallbackActive ||
           Adapter->Display.DcpPlatform.Present;
}

static BOOLEAN AgxwDisplayHasRetainedOwnership(
    const PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL &&
           (Adapter->Display.Started ||
            Adapter->Display.DcpTakeoverActive ||
            Adapter->Display.PostDisplayOwned ||
            Adapter->Display.InheritedFallbackActive ||
            Adapter->Display.DcpPlatform.Present);
}

static VOID AgxwLifecycleRecordStartFailure(
    PAGXW_ADAPTER Adapter, NTSTATUS Status)
{
    uint32_t retained;

    if (Adapter == NULL)
        return;
    retained = AgxwLifecycleHasRetainedOwnership(Adapter) ? 1u : 0u;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    (VOID)agxw_lifecycle_start_failed(
        &Adapter->Lifecycle, (int32_t)Status, retained);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStatus, (LONG)Status);
}

/* Undo a FULL StartDevice attempt without lying about retained ownership.
 * AppleDisplay and agxw_hardware_stop both retain the exact failing release
 * stage for a later RemoveDevice retry.  The public adapter stays closed
 * whenever either half still owns hardware. */
static NTSTATUS AgxwRollbackFailedFullStart(
    PAGXW_ADAPTER Adapter, NTSTATUS PrimaryStatus,
    BOOLEAN DisplayStartAttempted)
{
    NTSTATUS displayStatus = STATUS_SUCCESS;
    NTSTATUS hardwareStatus = STATUS_SUCCESS;
    int stopResult = AGXW_HW_OK;
    BOOLEAN mailboxClosed;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    Adapter->Started = FALSE;
    Adapter->Stopping = TRUE;
    /* Readiness is published before the display start now, so a rollback
     * has to retract it here. Started/Stopping alone would already close
     * every gate, but leaving these set would make the adapter describe
     * firmware it is in the middle of tearing down. */
    Adapter->HardwarePrepared = FALSE;
    Adapter->FirmwareBooted = FALSE;
    (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->MailboxPoisoned, 1);
    mailboxClosed = AgxwMailboxAbortDrainAndClose(Adapter);
    KeMemoryBarrier();

    if (DisplayStartAttempted) {
        DXGK_DISPLAY_INFORMATION displayInfo;

        RtlZeroMemory(&displayInfo, sizeof(displayInfo));
        displayStatus =
            AppleDisplayLibraryStopDeviceAndReleasePostDisplayOwnership(
                &Adapter->Display, APPLE_DISPLAY_VIDPN_TARGET_ID,
                &displayInfo);
    }
    if (!mailboxClosed) {
        /* Runtime receive ownership can now begin before DCP StartDevice
         * completes. Never unmap or power down AGX below a callback which did
         * not acknowledge CLOSED; retain the hardware graph for a later
         * fail-closed cleanup instead. */
        hardwareStatus = STATUS_IO_TIMEOUT;
    } else if (Adapter->HardwareState.acquired_mask != 0u) {
        stopResult = agxw_hardware_stop(&Adapter->HardwareState,
                                        &Adapter->HardwareOps);
        if (stopResult != AGXW_HW_OK) {
            hardwareStatus = AgxwHardwareStatusToNtStatus(
                stopResult, &Adapter->HardwareState);
        }
    }

    Adapter->DisplayStarted =
        AgxwDisplayHasRetainedOwnership(Adapter);
    Adapter->HardwarePrepared =
        Adapter->HardwareState.acquired_mask != 0u;
    AgxwNoteFirmwareDown(Adapter);
    Adapter->Stopping = FALSE;
    if (!NT_SUCCESS(displayStatus))
        PrimaryStatus = displayStatus;
    if (!NT_SUCCESS(hardwareStatus))
        PrimaryStatus = hardwareStatus;
    AgxwLifecycleRecordStartFailure(Adapter, PrimaryStatus);
    return PrimaryStatus;
}

static NTSTATUS AgxwPnpRtkitStatus(int Result)
{
    switch (Result) {
    case NTASI_RTKIT_RUNTIME_OK:
        return STATUS_SUCCESS;
    case NTASI_RTKIT_RUNTIME_ERR_TIMEOUT:
        return STATUS_IO_TIMEOUT;
    case NTASI_RTKIT_RUNTIME_ERR_VERSION:
        return STATUS_REVISION_MISMATCH;
    case NTASI_RTKIT_RUNTIME_ERR_BUFFER:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_RTKIT_RUNTIME_ERR_PROTOCOL:
    case NTASI_RTKIT_RUNTIME_ERR_CRASHED:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    default:
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

/* Stop the PnP firmware lifetime at RTKit's documented sleep boundary.
 *
 * This is deliberately separate from AgxwQuiesceGpuDmaFailStop().  RTKit
 * first receives and acknowledges AP=QUIESCED and IOP=SLEEP; only then does
 * ntasi_rtkit_runtime_sleep() clear ASC CPU_CONTROL.START.  The embedded ASC
 * transport, RTKit system buffers, initdata, queue graph and every firmware-
 * owned word remain byte-for-byte retained.  A later PnP wake can therefore
 * resume the exact firmware PC/state.  TDR's raw fail-stop is not such a
 * contract and must never be upgraded into this state after the fact. */
static NTSTATUS AgxwSleepPnpRetainedFirmware(PAGXW_ADAPTER Adapter)
{
    uint32_t attempt;
    uint32_t ownerMask;
    NTSTATUS status;
    int result;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Adapter->PowerDomainsAcquired || !Adapter->GpuPower.active ||
        !Adapter->GpuPower.committed || !Adapter->GpuPower.auto_enabled ||
        Adapter->GpuPower.recovery_required ||
        !Adapter->AscCpuStarted || !Adapter->FirmwareBooted ||
        !Adapter->RtkitInitialized ||
        !Adapter->RtkitTransportState.rtkit.booted ||
        !Adapter->InitdataPublished ||
        Adapter->FirmwareState.started == 0u ||
        Adapter->FirmwareState.recovery_required != 0u)
        return STATUS_INVALID_DEVICE_STATE;

    if ((InterlockedCompareExchange(
             &Adapter->MailboxWorkQueued, 0, 0) &
         AGXW_MAILBOX_WORK_CLOSED) == 0 ||
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->MailboxPoisoned, 0, 0) != 0)
        return STATUS_INVALID_DEVICE_STATE;

    (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
    KeMemoryBarrier();

    /* Stopping and MailboxQuiescing close every producer/consumer before the
     * synchronous power handshake owns I2A.  Do not sleep while an accepted
     * submission publication or notification drain can still cross it. */
    for (attempt = 0u; attempt < AGXW_DMA_STOP_POLL_LIMIT; attempt++) {
        ownerMask = AgxwTdrTransientOwnerMask(Adapter);
        if (ownerMask == 0u)
            break;
        KeStallExecutionProcessor(AGXW_DMA_STOP_POLL_STALL_US);
    }
    ownerMask = AgxwTdrTransientOwnerMask(Adapter);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleOwnerMask, (LONG)ownerMask);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleOwnerPolls, (LONG)attempt);
    if (ownerMask != 0u ||
        Adapter->ApplicationRingHead != Adapter->ApplicationRingTail ||
        (Adapter->MailboxReplayActive &&
         !Adapter->MailboxReplayConsumed))
        return STATUS_DEVICE_BUSY;

    /* Match m1n1's shutdown receive loop: raw entries already copied by the
     * ISR remain ordered input to this sole synchronous RTKit owner, and an
     * application endpoint interleaved with either power ACK is consumed
     * rather than misclassified as a protocol failure. CLOSED, not poison,
     * excludes the asynchronous worker during the handshake. */
    result = ntasi_rtkit_runtime_sleep_drain_application(
        &Adapter->RtkitTransportState.rtkit);
    if (result != NTASI_RTKIT_RUNTIME_OK) {
        /* A partially acknowledged power transition has no retryable wake
         * contract.  Establish no-DMA, poison the retained state, and make a
         * later Start fail closed instead of guessing at a fresh HELLO. */
        ntasi_asc_cpu_stop(&Adapter->AscTransport);
        if (ntasi_asc_cpu_running(&Adapter->AscTransport)) {
            Adapter->FirmwareState.recovery_required = 1u;
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        Adapter->AscCpuStarted = FALSE;
        (VOID)InterlockedExchange(&Adapter->MailboxPoisoned, 1);
        AgxwNoteFirmwareDown(Adapter);
        Adapter->FirmwareState.recovery_required = 1u;
        (VOID)InterlockedExchange(&Adapter->TdrDmaQuiesced, 1);
        return AgxwPnpRtkitStatus(result);
    }
    if (ntasi_asc_cpu_running(&Adapter->AscTransport)) {
        ntasi_asc_cpu_stop(&Adapter->AscTransport);
        Adapter->FirmwareState.recovery_required = 1u;
        if (!ntasi_asc_cpu_running(&Adapter->AscTransport)) {
            Adapter->AscCpuStarted = FALSE;
            (VOID)InterlockedExchange(&Adapter->MailboxPoisoned, 1);
            AgxwNoteFirmwareDown(Adapter);
            (VOID)InterlockedExchange(&Adapter->TdrDmaQuiesced, 1);
        }
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    Adapter->AscCpuStarted = FALSE;
    /* Healthy retained sleep stays unpoisoned. With ASC stopped the ISR's
     * silence path discards any stale FIFO tail, while a future synchronous
     * wake can receive HELLO/EP0 instead of losing it to the poison path. */
    AgxwNoteFirmwareDown(Adapter);
    (VOID)InterlockedExchange(&Adapter->TdrDmaQuiesced, 1);
    (VOID)InterlockedExchange(&Adapter->TdrDeferredAbandon, 0);
    KeMemoryBarrier();

    /* Firmware can no longer DMA, so retire the old scheduler epoch without
     * touching the retained firmware queue graph.  QueueCompletionFailAll
     * only poisons the host submission ledger; the byte-for-byte firmware
     * WQ/ring state remains owned by the sleeping firmware. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    status = AgxwCompletionAbandonAfterDmaStopLocked(Adapter, FALSE);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (!NT_SUCCESS(status)) {
        Adapter->FirmwareState.recovery_required = 1u;
        return status;
    }
    return STATUS_SUCCESS;
}

/* Resume only an RTKit sleep produced by AgxwSleepPnpRetainedFirmware().
 * m1n1's matching wake is ASC START followed by IOP INIT.  Keep the embedded
 * ASC transport and its FIFO state intact, select the runtime WAKE shape, and
 * restart only the two application endpoints advertised by the resumed
 * RTKit handshake.  In particular this path never drains a mailbox, rewrites
 * queue objects, clears firmware locks/magic, or republishes GPU initdata. */
static NTSTATUS AgxwRestartPnpRetainedHardware(
    PAGXW_ADAPTER Adapter)
{
    NTSTATUS status;
    int result;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Adapter->PnpRetainedStop || !Adapter->HardwarePrepared ||
        Adapter->HardwareState.acquired_mask == 0u ||
        Adapter->Started || Adapter->FirmwareBooted ||
        Adapter->AscCpuStarted ||
        Adapter->RtkitTransportState.rtkit.booted ||
        !Adapter->InitdataPublished ||
        Adapter->FirmwareState.started == 0u ||
        Adapter->FirmwareState.rtkit_booted == 0u ||
        Adapter->FirmwareState.init_published == 0u ||
        Adapter->FirmwareState.firmware_endpoint_started == 0u ||
        Adapter->FirmwareState.doorbell_endpoint_started == 0u ||
        Adapter->FirmwareState.recovery_required != 0u ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrDeferredAbandon, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) != 0) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStage,
        AGXW_LIFECYCLE_RESTART_RETAINED);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStatus, (LONG)STATUS_PENDING);
    KeMemoryBarrier();

    /* The sleep ACK precedes ASC STOP, so asserting START resumes the exact
     * retained firmware PC.  Do not reinitialize AscTransport: RTKit keeps a
     * stable pointer to it and FIFO/mapping ownership crosses this boundary. */
    ntasi_asc_cpu_start(&Adapter->AscTransport);
    if (!ntasi_asc_cpu_running(&Adapter->AscTransport)) {
        status = STATUS_DEVICE_HARDWARE_ERROR;
        goto fail_closed;
    }
    Adapter->AscCpuStarted = TRUE;
    Adapter->RtkitTransportState.rtkit.boot_mode =
        NTASI_RTKIT_BOOT_MODE_WAKE;
    (VOID)InterlockedExchange(&Adapter->MailboxBootPolling, 1);
    result = ntasi_agx_rtkit_transport_boot(
        &Adapter->RtkitTransportState);
    (VOID)InterlockedExchange(&Adapter->MailboxBootPolling, 0);
    status = AgxwPnpRtkitStatus(result);
    if (!NT_SUCCESS(status))
        goto fail_closed;
    result = ntasi_agx_rtkit_transport_start_endpoint(
        &Adapter->RtkitTransportState, NTASI_AGX_EP_FIRMWARE);
    status = AgxwPnpRtkitStatus(result);
    if (!NT_SUCCESS(status))
        goto fail_closed;
    result = ntasi_agx_rtkit_transport_start_endpoint(
        &Adapter->RtkitTransportState, NTASI_AGX_EP_DOORBELL);
    status = AgxwPnpRtkitStatus(result);
    if (!NT_SUCCESS(status))
        goto fail_closed;
    Adapter->FirmwareBooted = TRUE;

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    status = AgxwQueuePublishRetainedFirmwareEpochLocked(Adapter);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (!NT_SUCCESS(status))
        goto fail_closed;
    KeMemoryBarrier();
    return STATUS_SUCCESS;

fail_closed:
    /* A partial wake is neither the old sleep state nor a cold firmware
     * epoch.  Stop ASC, preserve all backing for RemoveDevice, and make every
     * later Start refuse this poisoned contract.  Never fall through to the
     * TDR stage-20 fresh-epoch path. */
    if (Adapter->AscCpuStarted &&
        Adapter->RtkitTransportState.rtkit.booted) {
        result = ntasi_rtkit_runtime_sleep(
            &Adapter->RtkitTransportState.rtkit);
        if (result == NTASI_RTKIT_RUNTIME_OK) {
            Adapter->AscCpuStarted = FALSE;
        } else if (!NT_SUCCESS(AgxwStopRestartedAscCpu(Adapter))) {
            status = STATUS_DEVICE_HARDWARE_ERROR;
        }
    } else if (!NT_SUCCESS(AgxwStopRestartedAscCpu(Adapter))) {
        status = STATUS_DEVICE_HARDWARE_ERROR;
    }
    AgxwNoteFirmwareDown(Adapter);
    Adapter->FirmwareState.recovery_required = 1u;
    (VOID)InterlockedExchange(&Adapter->TdrDmaQuiesced, 1);
    (VOID)InterlockedExchange(
        &Adapter->PnpRestartStatus, (LONG)status);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStatus, (LONG)status);
    AgxwPersistTdrPagingDiagnostics(Adapter);
    return status;
}

/* A retained restart can fail after ASC/firmware came back but before the
 * composite adapter was published.  Never run the normal hardware reverse
 * transaction here: live dxgkrnl objects still own its persistent backing.
 * Return to the same physical-stop/retained state so another PnP Start can
 * retry the exact epoch without a reboot. */
static NTSTATUS AgxwRollbackFailedRetainedStart(
    PAGXW_ADAPTER Adapter, NTSTATUS PrimaryStatus,
    BOOLEAN DisplayStartAttempted)
{
    NTSTATUS displayStatus = STATUS_SUCCESS;
    BOOLEAN mailboxClosed;
    BOOLEAN stopped;
    int lifecycleResult;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    Adapter->Started = FALSE;
    Adapter->Stopping = TRUE;
    (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
    mailboxClosed = AgxwMailboxAbortDrainAndClose(Adapter);
    KeMemoryBarrier();

    if (DisplayStartAttempted) {
        DXGK_DISPLAY_INFORMATION displayInfo;

        RtlZeroMemory(&displayInfo, sizeof(displayInfo));
        displayStatus =
            AppleDisplayLibraryStopDeviceAndReleasePostDisplayOwnership(
                &Adapter->Display, APPLE_DISPLAY_VIDPN_TARGET_ID,
                &displayInfo);
    }
    if (!mailboxClosed) {
        /* The receive callback still owns the RTKit transport.  Publishing
         * CLOSED prevents another callback, but it does not make the active
         * one disappear.  Keep the complete hardware graph mapped and awake;
         * a later fail-closed removal may retry the acknowledged close. */
        stopped = FALSE;
        Adapter->FirmwareState.recovery_required = 1u;
        (VOID)InterlockedExchange(&Adapter->MailboxPoisoned, 1);
        PrimaryStatus = STATUS_IO_TIMEOUT;
    } else if (Adapter->HardwareState.acquired_mask == 0u) {
        stopped = TRUE;
    } else if (Adapter->FirmwareBooted && Adapter->AscCpuStarted &&
               Adapter->RtkitTransportState.rtkit.booted) {
        stopped = NT_SUCCESS(AgxwSleepPnpRetainedFirmware(Adapter));
    } else if (!Adapter->FirmwareBooted && !Adapter->AscCpuStarted &&
               InterlockedCompareExchange(
                   &Adapter->TdrDmaQuiesced, 0, 0) != 0) {
        stopped = TRUE;
    } else {
        /* A partially completed wake cannot be restored to the acknowledged
         * sleep contract.  Fail closed at a raw no-DMA boundary, retain every
         * allocation for RemoveDevice, and poison future warm-wake attempts. */
        stopped = NT_SUCCESS(AgxwStopRestartedAscCpu(Adapter));
        Adapter->FirmwareState.recovery_required = 1u;
        if (stopped)
            (VOID)InterlockedExchange(&Adapter->TdrDmaQuiesced, 1);
    }
    Adapter->DisplayStarted =
        AgxwDisplayHasRetainedOwnership(Adapter);
    Adapter->HardwarePrepared =
        Adapter->HardwareState.acquired_mask != 0u;
    if (stopped || !Adapter->AscCpuStarted)
        AgxwNoteFirmwareDown(Adapter);
    Adapter->PnpRetainedStop = stopped && Adapter->HardwarePrepared;
    if (!NT_SUCCESS(displayStatus))
        PrimaryStatus = displayStatus;
    if (!stopped && mailboxClosed)
        PrimaryStatus = STATUS_DEVICE_HARDWARE_ERROR;

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    lifecycleResult = stopped
        ? agxw_lifecycle_retained_start_failed(
              &Adapter->Lifecycle, (int32_t)PrimaryStatus)
        : agxw_lifecycle_start_failed(
              &Adapter->Lifecycle, (int32_t)PrimaryStatus, 1u);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (lifecycleResult != AGXW_LIFECYCLE_OK)
        PrimaryStatus = STATUS_DRIVER_INTERNAL_ERROR;
    (VOID)InterlockedExchange(
        &Adapter->PnpRestartStatus, (LONG)PrimaryStatus);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStatus, (LONG)PrimaryStatus);
    Adapter->Stopping = FALSE;
    KeMemoryBarrier();
    AgxwPersistTdrPagingDiagnostics(Adapter);
    return PrimaryStatus;
}

/*
 * Finish the hardware half of a prior PnP stop.
 *
 * StopDevice is called while dxgkrnl still owns its system devices and
 * contexts, so it may only establish the no-DMA boundary and retain all
 * persistent backing.  By the following StartDevice, dxgkrnl has closed the
 * device/VM layer.  Only then is it legal to run the normal reverse hardware
 * transaction (which frees RTKit/initdata/UAT state) before starting a fresh
 * firmware lifetime.  Process objects and VidMm's CPU page-table shadows are
 * deliberately allowed to survive; later CreateDevice rebinds their roots.
 */
static NTSTATUS AgxwFinalizePnpRetainedStop(PAGXW_ADAPTER Adapter)
{
    int result;
    int lifecycleResult;
    BOOLEAN busy;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Adapter->PnpRetainedStop)
        return STATUS_SUCCESS;
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStage,
        AGXW_LIFECYCLE_RESTART_FINALIZE);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStatus, (LONG)STATUS_PENDING);
    KeMemoryBarrier();
    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(&Adapter->TdrDmaQuiesced, 0, 0) == 0 ||
        InterlockedCompareExchange(&Adapter->TdrDeferredAbandon, 0, 0) != 0) {
        (VOID)InterlockedExchange(
            &Adapter->LifecycleRestartStatus, (LONG)STATUS_DEVICE_BUSY);
        return STATUS_DEVICE_BUSY;
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    busy = Adapter->DisplayStarted || Adapter->Display.Started ||
           Adapter->VmTable.live_count != 0u ||
           Adapter->ContextTable.live_count != 0u ||
           Adapter->UserUat.live_count != 0u;
    lifecycleResult = busy ? AGXW_LIFECYCLE_ERR_STATE
                           : agxw_lifecycle_begin_finalize(
                                 &Adapter->Lifecycle);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (busy || lifecycleResult != AGXW_LIFECYCLE_OK) {
        (VOID)InterlockedExchange(
            &Adapter->LifecycleRestartStatus, (LONG)STATUS_DEVICE_BUSY);
        return STATUS_DEVICE_BUSY;
    }

    result = agxw_hardware_stop(&Adapter->HardwareState,
                                &Adapter->HardwareOps);
    if (result != AGXW_HW_OK) {
        NTSTATUS status = AgxwHardwareStatusToNtStatus(
            result, &Adapter->HardwareState);

        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        (VOID)agxw_lifecycle_finalize_failed(
            &Adapter->Lifecycle, (int32_t)status);
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
        (VOID)InterlockedExchange(
            &Adapter->LifecycleRestartStatus, (LONG)status);
        return status;
    }

    Adapter->HardwarePrepared = FALSE;
    AgxwNoteFirmwareDown(Adapter);
    Adapter->PnpRetainedStop = FALSE;
    (VOID)InterlockedExchange(&Adapter->TdrDmaQuiesced, 0);
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    (VOID)agxw_lifecycle_finalize_succeeded(&Adapter->Lifecycle);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStatus, (LONG)STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
/* AGXW_START_MODE_G17_RENDER. The prologue mirrors FULL (once-per-boot
 * marker, tunables, size-limited interface copy, lifecycle) and then boots
 * the G17 firmware instead of the G14 stages. A failure keeps everything:
 * firmware-visible memory is retained until reboot. */
/* Stage E (FP23): once the unified arm has been consumed, a failed start
 * leaves no DCP arm set either (Parameters\DcpSessionArm/ProbeArm). */
static VOID AgxwUnifiedStartFailedAfterArm(PAGXW_ADAPTER adapter, BOOLEAN Unified)
{
    if (Unified)
        AgxwUnifiedDeleteDcpArms(adapter);
}

/* First-draw experiment (FAILURE-MODES-first-draw-lift.md A4/A5): what the
 * unified start saw, as the driver-key DWORD AgxwFirstDrawState (0 off,
 * 1 on). A failed write is ignored; the start goes on. PASSIVE. */
static VOID AgxwUnifiedRecordFirstDrawState(PAGXW_ADAPTER adapter)
{
    HANDLE key = NULL;
    UNICODE_STRING value;
    ULONG state = adapter->J813FirstDrawLift ? 1u : 0u;

    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(adapter->PhysicalDeviceObject,
            PLUGPLAY_REGKEY_DRIVER, KEY_WRITE, &key)))
        return;
    RtlInitUnicodeString(&value, L"AgxwFirstDrawState");
    (VOID)ZwSetValueKey(key, &value, 0, REG_DWORD, &state, sizeof(state));
    (VOID)ZwFlushKey(key);
    ZwClose(key);
}

#if APPLE_DISPLAY_DIRECT_SESSION
static BOOLEAN AgxwHasDcpInterrupt(const AGXW_ADAPTER *Adapter)
{
    if (Adapter == NULL)
        return FALSE;
    return AgxwIsSingleAscUnifiedOwner(Adapter)
        ? (Adapter->J813InterruptCount >= 2u)
        : (Adapter->J813InterruptCount >= 3u);
}

static ULONG AgxwDcpSyncMsg(const AGXW_ADAPTER *Adapter)
{
    if (Adapter == NULL)
        return 0u;
    if (AgxwIsSingleAscUnifiedOwner(Adapter))
        return Adapter->J813InterruptCount >= 2u ? 1u : 0u;
    return Adapter->J813InterruptCount >= 3u ? 2u : 0u;
}

static NTSTATUS AgxwUnifiedDcpSyncExec(
    _In_opt_ PVOID Context,
    _In_ PKSYNCHRONIZE_ROUTINE SynchronizeRoutine,
    _In_opt_ PVOID RoutineContext,
    _Out_ PBOOLEAN ReturnValue)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    ULONG msg;

    if (adapter == NULL || SynchronizeRoutine == NULL || ReturnValue == NULL)
        return STATUS_INVALID_PARAMETER;
    msg = AgxwDcpSyncMsg(adapter);
    return AgxwSynchronizeDxgkInterrupt(
        adapter, SynchronizeRoutine, RoutineContext, msg, ReturnValue);
}
#endif

static NTSTATUS AgxwG17BackendStart(PAGXW_ADAPTER adapter,
                                   DXGK_START_INFO *DxgkStartInfo,
                                   DXGKRNL_INTERFACE *DxgkInterface,
                                   PULONG NumberOfVideoPresentSources,
                                   PULONG NumberOfChildren,
                                   BOOLEAN Unified)
{
    ULONG interfaceCopy;
    ULONG displaySources = 0, displayChildren = 0;
    NTSTATUS status;
    int lifecycleResult;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || adapter == NULL ||
        DxgkStartInfo == NULL || DxgkInterface == NULL ||
        NumberOfVideoPresentSources == NULL || NumberOfChildren == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    *NumberOfVideoPresentSources = *NumberOfChildren = 0;
    /* Stage E: the unified start runs only as the admitted FULL start with
     * no GPU producer (the preflight set J813NoGpuProducer). */
    if (Unified && (!adapter->J813UnifiedResourcesReady || !adapter->DisplayInitialized ||
                    !adapter->J813NoGpuProducer ||
                    adapter->G17Session != NULL || adapter->G17PrimaryPool != NULL))
        return STATUS_INVALID_DEVICE_STATE;
    interfaceCopy = DxgkInterface->Size;
    if (interfaceCopy > sizeof(adapter->DxgkInterface))
        interfaceCopy = sizeof(adapter->DxgkInterface);
    if (interfaceCopy < RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DeviceHandle))
        return STATUS_REVISION_MISMATCH;
    adapter->StartMode = Unified ? AGXW_START_MODE_FULL : AGXW_START_MODE_G17_RENDER;
    if (agxw_start_policy_for_mode(adapter->StartMode, &adapter->StartPolicy) != 0)
        return STATUS_INVALID_DEVICE_STATE;
    status = AgxwSelectHardwareProfile(adapter);
    if (!NT_SUCCESS(status))
        return status;
    /* One-shot arm first: an unarmed start (every boot-time start) fails
     * closed without claiming the once-per-boot marker, so an armed
     * restart later in the same boot can still run. */
    status = Unified ? AgxwG17ConsumeUnifiedArm(adapter) : AgxwG17ConsumeRenderArm(adapter);
    if (!NT_SUCCESS(status))
        return status;
    /* First-draw experiment (FAILURE-MODES-first-draw-lift.md A1-A3): read
     * once, here, only for the armed unified start. Absent, not a DWORD or
     * any other value: off. */
    if (Unified) {
        ULONG lift = 0;
        adapter->J813FirstDrawLift =
            (AgxwReadDriverKeyDword(adapter->PhysicalDeviceObject,
                                    L"AgxwFirstDrawLift", &lift) &&
             lift == AGXW_UNIFIED_FIRST_DRAW_LIFT) ? TRUE : FALSE;
        AgxwUnifiedRecordFirstDrawState(adapter);
    }
    if (AgxwClaimStartDeviceMarker()) {
        (VOID)InterlockedIncrement(&AgxwLiveRestartRefusedCount);
        AgxwUnifiedStartFailedAfterArm(adapter, Unified);
        return STATUS_PNP_REBOOT_REQUIRED;
    }
    AgxwLoadTunables(adapter);
    (VOID)InterlockedExchange(&adapter->SubmitStopping, 0);
    (VOID)InterlockedExchange(&adapter->SubmitInFlight, 0);
    agxw_probe_init(&adapter->Probe, adapter->StartMode);
    adapter->Probe.reported_va_bits = AgxwHardwareProfile(adapter)->uat.l0_bit;

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    lifecycleResult = agxw_lifecycle_begin_start(&adapter->Lifecycle);
    if (lifecycleResult == AGXW_LIFECYCLE_OK) {
        adapter->DxgkStartInfo = *DxgkStartInfo;
        RtlZeroMemory(&adapter->DxgkInterface, sizeof(adapter->DxgkInterface));
        RtlCopyMemory(&adapter->DxgkInterface, DxgkInterface, interfaceCopy);
        adapter->DxgkInterfaceSize = interfaceCopy;
    }
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (lifecycleResult != AGXW_LIFECYCLE_OK) {
        AgxwUnifiedStartFailedAfterArm(adapter, Unified);
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (Unified) {
        adapter->G17PrimaryWriteContract = TRUE;
        status = AgxwG17InitializePrimaryPool(adapter);
        if (!NT_SUCCESS(status)) {
            adapter->G17PrimaryWriteContract = FALSE;
            AgxwLifecycleRecordStartFailure(adapter, status);
            AgxwUnifiedStartFailedAfterArm(adapter, Unified);
            return status;
        }
#if APPLE_DISPLAY_DIRECT_SESSION
        /* Pre-arm DCP mailbox DIRQL SPSC ring when ACPI exposes DCP IRQ
         * (J813: 3rd IRQ GSIV 779 -> AIC 779; J516c: 2nd IRQ GSIV 993 -> AIC 1032)
         * so level-high dcp-mbox recv-not-empty can never storm during bring-up. */
        if (AgxwHasDcpInterrupt(adapter)) {
            const struct asi_dcp_board_config *dcpBoard = &asi_dcp_board_j813;
            if (adapter->HardwareProfile != NULL) {
                switch (adapter->HardwareProfile->id) {
                case AGXW_PROFILE_J804:
                    dcpBoard = &asi_dcp_board_j804;
                    break;
                case AGXW_PROFILE_J313:
                    dcpBoard = &asi_dcp_board_j313;
                    break;
                case AGXW_PROFILE_J514S:
                    dcpBoard = &asi_dcp_board_j514s;
                    break;
                case AGXW_PROFILE_J516C:
                    dcpBoard = &asi_dcp_board_j516c;
                    break;
                case AGXW_PROFILE_T8132:
                    dcpBoard = &asi_dcp_board_j713;
                    break;
                case AGXW_PROFILE_T6040:
                    dcpBoard = &asi_dcp_board_j614s;
                    break;
                case AGXW_PROFILE_T6041:
                    dcpBoard = &asi_dcp_board_j614c;
                    break;
                case AGXW_PROFILE_J704:
                    dcpBoard = &asi_dcp_board_j704;
                    break;
                default:
                    dcpBoard = &asi_dcp_board_j813;
                    break;
                }
            }
            status = AppleDisplayDirectIrqPrepareEx(
                dcpBoard, AgxwUnifiedDcpSyncExec, adapter);
            if (!NT_SUCCESS(status)) {
                adapter->G17PrimaryWriteContract = FALSE;
                AgxwLifecycleRecordStartFailure(adapter, status);
                AgxwUnifiedStartFailedAfterArm(adapter, Unified);
                return status;
            }
        }
#endif
    }
    /* J715 (M4, G16G): the agx16 firmware session on fixed T8132 addresses,
     * no _CRS, no register windows, no IRQ (AgxwJ715BootSession). */
    status = (!Unified && AgxwHardwareProfile(adapter)->id == AGXW_PROFILE_J715)
                 ? AgxwJ715BootSession(adapter)
                 : AgxwG17BootSession(adapter, DxgkInterface);
    if (!NT_SUCCESS(status)) {
        AgxwLifecycleRecordStartFailure(adapter, status);
        AgxwUnifiedStartFailedAfterArm(adapter, Unified);
        return status;
    }
    /* GET_PARAMS and the identity's device fields, from the identity the boot
     * just measured; before Started, so the first UMDRIVERPRIVATE query after
     * the start already names the G17G (integration/agx-wddm-g17-params). */
    AgxwG17PublishParams(adapter);
    /* First-draw experiment (FAILURE-MODES-first-draw-lift.md B4): the
     * unified start accepts only v6 submits (AgxwSubmitArgumentsValidate);
     * under the lift the identity says so, so the UMD sends v6. */
    if (Unified && adapter->J813FirstDrawLift)
        adapter->Identity.submit_private_max_version = AGXW_SUBMIT_PRIVATE_VERSION_V6;
    /* G5: J715's render-only start offers v6 for offscreen work (D3D11's
     * runtime-device bridge needs it) without the primary-write contract.
     * No display and no primary here: the profile takes every well-formed
     * v6 record, its write vector included (G5b), and v1/v3/v5 submits keep
     * working. The driver-key DWORD AgxwJ715OffscreenV6 (read here, on that
     * start only; absent: AGXW_OFFSCREEN_V6_DEFAULT) at 0 turns the offer
     * off: the identity keeps v5 and v6 is refused exactly as before G5, so
     * a session can A/B the two without a rebuild. Every other profile and
     * start: unchanged (FALSE, the identity as it was). */
    {
        ULONG offscreenV6 = AGXW_OFFSCREEN_V6_DEFAULT;

        if (agxw_profile_offscreen_v6(AgxwHardwareProfile(adapter), Unified,
                                      AGXW_OFFSCREEN_V6_DEFAULT))
            (VOID)AgxwReadDriverKeyDword(adapter->PhysicalDeviceObject,
                                         L"AgxwJ715OffscreenV6", &offscreenV6);
        adapter->G17OffscreenV6 =
            agxw_profile_offscreen_v6(AgxwHardwareProfile(adapter), Unified,
                                      offscreenV6) ? TRUE : FALSE;
        adapter->Identity.submit_private_max_version =
            agxw_profile_offscreen_v6_max_version(
                AgxwHardwareProfile(adapter), Unified, offscreenV6,
                adapter->Identity.submit_private_max_version);
    }
    /* The dxgkrnl-facing half: VM/context backends, 42-bit root geometry,
     * allocation transaction pool, DDI journal. Nothing is rolled back. */
    status = AgxwG17RenderInitialize(adapter);
    if (!NT_SUCCESS(status)) {
        AgxwLifecycleRecordStartFailure(adapter, status);
        AgxwUnifiedStartFailedAfterArm(adapter, Unified);
        return status;
    }
    /* Option A: if Mu published the 17th AURA8171 resource (reserved contiguous
     * GPU pool) and AgxwPureUma is not forced on, clean/invalidate UEFI WB
     * lines (K1) and publish Local Segment 2 before QuerySegment4 runs. When
     * Mu disables the static pool or AgxwPureUma=1, G17 runs 1-segment Pure
     * Dynamic UMA with zero static RAM carveout. */
    {
        ULONG pureUma = 0u;
        BOOLEAN skipLocal =
            AgxwReadDriverKeyDword(adapter->PhysicalDeviceObject,
                                   L"AgxwPureUma", &pureUma) &&
            pureUma != 0u;
        if (!skipLocal && Unified && adapter->J813UnifiedResourcesReady &&
            adapter->J813HasLocalPool != 0u) {
            status = AgxwG17InitializeLocalPool(adapter);
            if (!NT_SUCCESS(status)) {
                AgxwLifecycleRecordStartFailure(adapter, status);
                AgxwUnifiedStartFailedAfterArm(adapter, Unified);
                return status;
            }
        }
    }
    adapter->HardwarePrepared = TRUE;
    adapter->FirmwareBooted = TRUE;
    (VOID)InterlockedExchange(&adapter->TdrDeferredAbandon, 0);
    (VOID)InterlockedExchange(&adapter->TdrDmaQuiesced, 0);
    (VOID)InterlockedExchange(&adapter->CompletionPoisoned, 0);
    (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 0);
    (VOID)InterlockedExchange(&adapter->PagingPoisoned, 0);
    KeMemoryBarrier();
    AgxwMailboxOpen(adapter);
    if (Unified) {
#if APPLE_DISPLAY_DIRECT_SESSION
        /* Inform Direct DCP of the macOS 27.2 / 27.3 firmware generation
         * detected during GPU startup (26C60/26C62 shifts A521..A542 +1 and
         * grows A458 swap_submit from 0xff4 to 0x1144 bytes). */
        AppleDisplayDirectSetFirmwareProtoOverride(
            AgxwG17GetDetectedDcpProtoOverride(adapter));
#endif
        /* Use the admitted embedded inventory. The independent DCP platform
         * consumes its own one-shot session arm; no G14 resource or IRQ path. */
        status = AppleDisplayLibraryStartDevice(&adapter->Display,
            &adapter->DxgkStartInfo, &adapter->DxgkInterface,
            &displaySources, &displayChildren);
        AgxwWriteAdmissionTrace(adapter, AGXW_ADMISSION_DISPLAY_START,
            adapter->Display.StartTelemetry.stage, status, displaySources,
            displayChildren, adapter->Display.Started ? 1u : 0u,
            AGXW_DIAG_PERSIST_LIFECYCLE);
        if (NT_SUCCESS(status) &&
            (displaySources != APPLE_DISPLAY_VIDPN_SOURCE_COUNT ||
             displayChildren != APPLE_DISPLAY_CHILD_COUNT))
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        if (NT_SUCCESS(status)) {
            adapter->DisplayStarted = TRUE;
            status = AgxwStartDisplayFlip(adapter);
        }
        if (!NT_SUCCESS(status)) {
            /* Firmware and POST may already be visible. Keep all owners and
             * backing; do not call G14 rollback or publish a partial adapter. */
            AgxwG17IrqSilence(adapter);
            (VOID)InterlockedExchange(&adapter->SubmitStopping, 1);
            AgxwLifecycleRecordStartFailure(adapter, status);
            AgxwUnifiedStartFailedAfterArm(adapter, Unified);
            return status;
        }
    }
    AgxwCompletionStartThread(adapter);
    adapter->Started = TRUE;
    (VOID)InterlockedExchange(&adapter->LifecycleRestartStage,
                              AGXW_LIFECYCLE_RESTART_LIVE);
    (VOID)InterlockedExchange(&adapter->LifecycleRestartStatus,
                              (LONG)STATUS_SUCCESS);
    KeMemoryBarrier();
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    lifecycleResult = agxw_lifecycle_start_succeeded(&adapter->Lifecycle);
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (lifecycleResult != AGXW_LIFECYCLE_OK) {
        adapter->Started = FALSE;
        AgxwG17IrqSilence(adapter);
        AgxwUnifiedStartFailedAfterArm(adapter, Unified);
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
    /* Pillar 1: transition G17 & J813 DCP IRQ handling from boot-polling
     * handoff to runtime ISR->DPC->worker wakeups, draining any messages queued
     * during boot. */
    (VOID)InterlockedExchange(&adapter->G17IrqInBoot, 0);
#if APPLE_DISPLAY_DIRECT_SESSION
    if (Unified && AgxwHasDcpInterrupt(adapter))
        AppleDisplayDirectIrqEnterRuntime();
#endif
    KeMemoryBarrier();
    if (AgxwG17IrqRingHasPending(adapter))
        (VOID)AgxwCompletionWakeFromG17Irq(adapter);
    /* Arm the completion timer (25 ms dead-man watchdog when G17 IRQ is active,
     * or 500 us / 16 ms poll on legacy no-IRQ firmware). */
    (VOID)AgxwCompletionArmPoll(adapter);
    /* A7: the job's ~46 MiB of contiguous memory is made by a system work
     * item from here on, outside every DDI and DeviceLock, so the first
     * submit's JOB_OPEN takes it instead of allocating under the lock. */
    /* Stage E (FP18, ruled): no prewarm in the no-GPU-producer state. It
     * only allocates job memory for a first JOB_OPEN that this state refuses;
     * nothing later in the start depends on it.
     * First-draw experiment (FAILURE-MODES-first-draw-lift.md C1-C3): under
     * the lift the first JOB_OPEN can happen, so the prewarm runs. */
    if (!Unified || adapter->J813FirstDrawLift)
        AgxwG17SessionStartPrewarm(adapter);
    AgxwVideoNodesStart(adapter);
    AgxwPublishHardwareInformation(adapter);
    *NumberOfVideoPresentSources = Unified ? displaySources : 0;
    *NumberOfChildren = Unified ? displayChildren : 0;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwStartDevice(const PVOID MiniportDeviceContext,
                                DXGK_START_INFO *DxgkStartInfo,
                                DXGKRNL_INTERFACE *DxgkInterface,
                                PULONG NumberOfVideoPresentSources,
                                PULONG NumberOfChildren)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;
    BOOLEAN pnpRestart;
    BOOLEAN retainedRestart;
    ULONG interfaceCopy;
    int lifecycleResult;

    if (adapter == NULL || DxgkStartInfo == NULL || DxgkInterface == NULL ||
        NumberOfVideoPresentSources == NULL || NumberOfChildren == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (adapter->TopoBlankInit) {
        (VOID)InterlockedExchange(&adapter->TopoBlankStopping, 0);
    }

    /*
     * FAIL CLOSED ON A LIVE RESTART.
     *
     * Starting this device a second time within one boot hangs the machine.
     * The display half re-runs a DCP takeover and the render half re-runs the
     * firmware handoff against hardware the previous instance left owned, and
     * the result is not a failed start but a wedged system: every live
     * `pnputil` bind, every disable/enable, every deploy that restarts the
     * devnode has taken the whole guest down, repeatedly, and the reconcile
     * work (PMGR adopt, ASC quiesce, kernel-root handling) got as far as
     * clearing the power domains and still died in the firmware handoff.
     *
     * Until a restart can be made to work, refuse it before touching any
     * hardware with STATUS_PNP_REBOOT_REQUIRED.  That status states the real
     * recovery contract to PnP instead of disguising an intentionally offline
     * adapter as a power failure.  There is deliberately no registry escape
     * hatch: a field override that re-enters the unproven path turns a safe
     * driver update back into a machine hang.
     */
    if (AgxwReadStartMode(adapter->PhysicalDeviceObject) == AGXW_START_MODE_FULL) {
        BOOLEAN unified = FALSE;
        NTSTATUS unifiedStatus = AgxwUnifiedPreflight(adapter, DxgkInterface, &unified);
        if (!NT_SUCCESS(unifiedStatus)) return unifiedStatus;
        if (unified) return AgxwG17BackendStart(adapter, DxgkStartInfo, DxgkInterface,
            NumberOfVideoPresentSources, NumberOfChildren, TRUE);
    }
    /* J813 G17 boot probe: entirely its own path, with its own one-shot arm
     * and once-per-boot marker, before any lifecycle or dxgkrnl state is
     * committed. It always fails the start (no adapter is published). */
    if (AgxwReadStartMode(adapter->PhysicalDeviceObject) ==
        AGXW_START_MODE_G17_BOOT_PROBE) {
        return AgxwG17StartDevice(adapter, DxgkInterface);
    }
    /* J813 render-only adapter (checkpoint 2): its own compact path, no G14
     * stage, no rollback (G17 memory is firmware-visible until reboot). */
    if (AgxwReadStartMode(adapter->PhysicalDeviceObject) ==
        AGXW_START_MODE_G17_RENDER) {
        return AgxwG17BackendStart(adapter, DxgkStartInfo, DxgkInterface,
                                  NumberOfVideoPresentSources,
                                  NumberOfChildren, FALSE);
    }

    if (AgxwClaimStartDeviceMarker()) {
        (VOID)InterlockedIncrement(&AgxwLiveRestartRefusedCount);
        return STATUS_PNP_REBOOT_REQUIRED;
    }

    /* Snapshot the devnode knobs while we are still at PASSIVE_LEVEL: every
     * reader below this point may be running at DISPATCH or above. */
    AgxwLoadTunables(adapter);

    /* Reopen the submit drain gate: this adapter object can survive the stop
     * that closed it, and a restarted device must accept submits again. */
    (VOID)InterlockedExchange(&adapter->SubmitStopping, 0);
    (VOID)InterlockedExchange(&adapter->SubmitInFlight, 0);

    /*
     * COPY ONLY `Size` BYTES OF DXGKRNL_INTERFACE -- never sizeof().
     *
     * dxgkrnl does not necessarily hand back the same version of
     * DXGKRNL_INTERFACE the driver compiled against. A `*DxgkInterface`
     * struct-copy reads sizeof(DXGKRNL_INTERFACE) bytes out of a buffer that
     * may be SMALLER, i.e. past the end of a system allocation. The
     * virtio-gpu miniport shipped exactly that and crashed on it
     * (reference-utm-neptune-kmd 9165e960, then b56826bc for the
     * larger-than-expected case).
     *
     * Degrading to the smaller of the two is safe in both directions because
     * DXGKRNL_INTERFACE only ever appends: a shorter one means the tail
     * callbacks are absent, which we must then not call, and a longer one
     * means there are callbacks we do not know about, which we will not call
     * anyway. Everything we do use must be null-checked before use rather
     * than assumed present.
     */
    interfaceCopy = DxgkInterface->Size;
    if (interfaceCopy > sizeof(adapter->DxgkInterface)) {
        interfaceCopy = sizeof(adapter->DxgkInterface);
    }
    if (interfaceCopy <
        RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DeviceHandle)) {
        /* Too small to contain even the adapter handle: we cannot call
         * anything back, so there is no safe way to continue. */
        return STATUS_REVISION_MISMATCH;
    }

    /*
     * RENDER-ONLY. Zero sources, zero children.
     *
     * This is the load-bearing consequence of the architecture decision
     * (../README.md SS4): drivers/AppleDisplay keeps the panel and the POST
     * display ownership it takes via DxgkCbAcquirePostDisplayOwnership
     * (AppleDisplay.c:509). We never call that callback, never implement a
     * VidPN DDI, and can never take the desktop down by failing to drive a
     * display we do not own.
     */
    *NumberOfVideoPresentSources = 0;
    *NumberOfChildren = 0;

    /*
     * Start mode is read from the device's driver key and defaults to
     * DISABLED. Everything below is gated on the resolved policy rather than
     * on ad-hoc conditions, so a capability this driver has not positively
     * granted itself cannot be reached.
     */
    adapter->StartMode = AgxwReadStartMode(adapter->PhysicalDeviceObject);
    if (agxw_start_policy_for_mode(adapter->StartMode, &adapter->StartPolicy) != 0) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    {
        NTSTATUS profileStatus = AgxwSelectHardwareProfile(adapter);
        if (!NT_SUCCESS(profileStatus))
            return profileStatus;
    }
    agxw_probe_init(&adapter->Probe, adapter->StartMode);
    adapter->Probe.reported_va_bits = AgxwHardwareProfile(adapter)->uat.l0_bit;
    pnpRestart = adapter->PnpRetainedStop;
    /* A PnP restart must POWER-CYCLE the GPU, not reuse the retained epoch.
     *
     * The AGX firmware is booted once per power cycle: the ASC comes out of
     * reset, RTKit HELLO is exchanged and initdata is published exactly once
     * against a freshly powered GFX/GPX/AFR domain. That is why
     * AgxwAcquirePowerDomains refuses unless FirmwareBooted, AscCpuStarted,
     * RtkitInitialized and every UAT/context count are already clear, and why
     * AgxwReleasePowerDomains answers STATUS_DEVICE_BUSY while any of them is
     * still set -- the two are the same invariant read from both ends. The
     * retained restart deliberately keeps that graph alive and tries to
     * rebuild an epoch on top of a firmware that never went through reset,
     * which is the documented "AGX refuses a second start in the same boot":
     * measured CM_PROB_FAILED_POST_START on every disable/enable, while the
     * DISPLAY half restarts perfectly (start telemetry stage 11 COMPLETE, DCP
     * takeover SUCCESS, boot stage 12 READY, panel powered, pixels written).
     *
     * Linux (asahi) does the honest thing instead: tear the graph down, drop
     * the power domain, and bring the firmware up from scratch -- exactly the
     * cold-boot sequence that is known to work here. AgxwFinalizePnpRetainedStop
     * already implements that conversion, and taking it makes the restart
     * follow the same path a cold boot does. */
    retainedRestart = FALSE;
    (void)adapter->StartPolicy.touch_hardware;
    if (pnpRestart) {
        (VOID)InterlockedIncrement(&adapter->PnpRestartAttempts);
        (VOID)InterlockedExchange(
            &adapter->PnpRestartStatus, (LONG)STATUS_PENDING);
    }

    /* A policy change away from FULL still needs the ordinary reverse
     * transaction.  FULL->FULL keeps the persistent hardware graph and uses
     * the retained restart below; live WDDM objects are expressly allowed to
     * survive that Stop/Start boundary. */
    if (!retainedRestart) {
        NTSTATUS retainedStatus =
            AgxwFinalizePnpRetainedStop(adapter);

        if (!NT_SUCCESS(retainedStatus)) {
            if (pnpRestart)
                (VOID)InterlockedExchange(
                    &adapter->PnpRestartStatus, (LONG)retainedStatus);
            return retainedStatus;
        }
    }

    /* Do not replace the old dxgkrnl callback table until either every old
     * release callback completed or the retained transaction proved it needs
     * no dxgkrnl callback to rebuild ASC/firmware/queues. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    lifecycleResult = retainedRestart
        ? agxw_lifecycle_begin_retained_start(&adapter->Lifecycle)
        : agxw_lifecycle_begin_start(&adapter->Lifecycle);
    if (lifecycleResult == AGXW_LIFECYCLE_OK) {
        adapter->DxgkStartInfo = *DxgkStartInfo;
        RtlZeroMemory(&adapter->DxgkInterface,
                      sizeof(adapter->DxgkInterface));
        RtlCopyMemory(&adapter->DxgkInterface, DxgkInterface,
                      interfaceCopy);
        adapter->DxgkInterfaceSize = interfaceCopy;
    }
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (lifecycleResult != AGXW_LIFECYCLE_OK) {
        if (pnpRestart) {
            (VOID)InterlockedExchange(
                &adapter->PnpRestartStatus,
                (LONG)STATUS_INVALID_DEVICE_STATE);
        }
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (adapter->StartPolicy.touch_hardware) {
        int result;
        NTSTATUS startStatus;
        NTSTATUS displayStatus;
        ULONG displaySources = 0u;
        ULONG displayChildren = 0u;
        int32_t telemetryBackendStatus;
        int32_t telemetryStartBackendStatus;
        struct agxw_full_start_result fullStartResult;

        /*
         * FULL MODE. agxw_hardware_start preflights the complete backend before
         * callback zero, then executes the AppleAgxGpu-proven order and rolls
         * back in reverse. The resource/carveout/aperture/interrupt/PMGR/ASC/
         * context-0/RTKit/initdata/firmware transaction is complete. Every
         * callback is preflighted before callback zero, and each failure
         * retains or reverses its exact ownership prefix.
         */
        RtlZeroMemory(&adapter->AscBootTrace,
                      sizeof(adapter->AscBootTrace));
        if (retainedRestart) {
            startStatus = AgxwRestartPnpRetainedHardware(adapter);
            result = NT_SUCCESS(startStatus)
                         ? AGXW_HW_OK : AGXW_HW_ERR_START;
        } else {
            result = agxw_hardware_start(&adapter->HardwareState,
                                         &adapter->HardwareOps);
            startStatus = AgxwHardwareStatusToNtStatus(
                result, &adapter->HardwareState);
        }
        if (adapter->FirmwareBootTrace.valid != 0u) {
            const struct agxw_firmware_state *firmware =
                &adapter->FirmwareState;

            adapter->FirmwareBootTrace.platform_status =
                firmware->platform_status;
            adapter->FirmwareBootTrace.release_status =
                firmware->release_status;
            adapter->FirmwareBootTrace.firmware_flags =
                ((uint32_t)firmware->initdata_ready << 0) |
                ((uint32_t)firmware->heaps_ready << 1) |
                ((uint32_t)firmware->rtkit_booted << 2) |
                ((uint32_t)firmware->power_auto_enabled << 3) |
                ((uint32_t)firmware->firmware_endpoint_started << 4) |
                ((uint32_t)firmware->doorbell_endpoint_started << 5) |
                ((uint32_t)firmware->init_published << 6) |
                ((uint32_t)firmware->device_control_sent << 7) |
                ((uint32_t)firmware->kick_firmware_sent << 8) |
                ((uint32_t)firmware->power_committed << 9) |
                ((uint32_t)firmware->started << 10) |
                ((uint32_t)firmware->transition_active << 11) |
                ((uint32_t)firmware->recovery_required << 12);
            AgxwWriteFirmwareBootTrace(
                adapter->PhysicalDeviceObject,
                &adapter->FirmwareBootTrace);
        }
        if (adapter->AscBootTrace.valid != 0u) {
            /* Sampling occurred while the hardware transaction owned its
             * mappings. Persist only now, after start/rollback returned, so
             * registry I/O cannot reenter an MMIO recovery callback. */
            AgxwWriteAscBootTrace(
                adapter->PhysicalDeviceObject,
                &adapter->AscBootTrace);
        }
        telemetryBackendStatus = adapter->HardwareState.backend_status;
        telemetryStartBackendStatus =
            adapter->HardwareState.start_backend_status;
        /* The final stage uses ACQUIRE_RETAINED as an outer ownership signal.
         * Preserve the useful nested failure instead: FirmwareState keeps the
         * original platform callback NTSTATUS and the cleanup/quiesce NTSTATUS
         * that forced retention. The mask still unambiguously records that the
         * failed firmware stage remains owned. */
        if (adapter->HardwareState.failed_stage ==
                AGXW_HW_STAGE_FIRMWARE_HANDOFF &&
            adapter->HardwareState.backend_status ==
                AGXW_HW_BACKEND_ACQUIRE_RETAINED) {
            telemetryBackendStatus =
                adapter->FirmwareState.release_status;
            telemetryStartBackendStatus =
                adapter->FirmwareState.platform_status;
        }
        if (result != AGXW_HW_OK) {
            agxw_full_start_result_capture(
                &fullStartResult, (int32_t)result,
                adapter->HardwareState.failed_stage,
                adapter->HardwareState.acquired_mask,
                telemetryBackendStatus,
                telemetryStartBackendStatus,
                (int32_t)startStatus);
            AgxwWriteLatestFullStartResult(adapter->PhysicalDeviceObject,
                                          &fullStartResult,
                                          &adapter->GpuPowerTrace);
            AgxwWriteLatestFullStartResult(adapter->PhysicalDeviceObject,
                                      &fullStartResult,
                                      &adapter->GpuPowerTrace);
        AgxwWriteFirstFullStartResult(adapter->PhysicalDeviceObject,
                                          &fullStartResult);
            if (pnpRestart)
                (VOID)InterlockedExchange(
                    &adapter->PnpRestartStatus, (LONG)startStatus);
            if (retainedRestart) {
                startStatus = AgxwRollbackFailedRetainedStart(
                    adapter, startStatus, FALSE);
            } else {
                AgxwLifecycleRecordStartFailure(adapter, startStatus);
            }
            return startStatus;
        }

        /* Publish hardware/firmware readiness HERE, the moment it becomes
         * true, not after the display half has also started.
         *
         * The hardware start above completed every stage through
         * FIRMWARE_HANDOFF, so firmware is running by this line. Setting the
         * flag only after AppleDisplayLibraryStartDevice left a window in
         * which the adapter reported "no firmware" while firmware was up, and
         * DxgkDdiCreateAllocation refuses outright in that state.
         *
         * That is not a cosmetic ordering bug. CreateAllocation is not
         * retried: a refusal is permanent for that surface, so the flip-model
         * primaries DXGI creates in this window are lost and the compositor
         * falls back to the CDD blt path for the life of the session.
         * Measured on 0.1.734: CREATE_ALLOCATION_FAILURE count=8, stage=ENTRY,
         * status=STATUS_INVALID_PARAMETER, entry reason 0x10 with ONLY the
         * no-firmware bit set (Started, HardwarePrepared, UAT and the backing
         * pool were all ready), then CREATE_SCANOUT shareable=0 candidate=0
         * primary=0 and FLIP_PRESENT entry=0 for the rest of the boot while
         * DWM ran and presented nothing.
         *
         * Nothing is weakened. The gate still refuses caps-probe and disabled
         * adapters, which genuinely never boot firmware; it just stops lying
         * about a FULL adapter whose firmware is already alive. */
        adapter->HardwarePrepared = TRUE;
        adapter->FirmwareBooted = TRUE;

        /* Establish the fresh runtime epoch before receive service opens. A
         * fault observed after this boundary belongs to this boot and must
         * survive through the final StartDevice decision. */
        (VOID)InterlockedExchange(&adapter->TdrDeferredAbandon, 0);
        (VOID)InterlockedExchange(&adapter->TdrDmaQuiesced, 0);
        (VOID)InterlockedExchange(&adapter->CompletionPoisoned, 0);
        (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 0);
        (VOID)InterlockedExchange(&adapter->PagingPoisoned, 0);
        KeMemoryBarrier();

        /* The synchronous RTKit boot owner has returned and KickFW may now
         * produce event doorbells. Transfer the receive path immediately:
         * holding MailboxQuiescing until the independent DCP takeover finished
         * let the ISR fill all 8,192 retry slots without admitting its PASSIVE
         * consumer. Public submissions remain closed behind Started until the
         * complete StartDevice transaction commits. Asahi likewise services
         * RTKit receive traffic continuously once boot hands off to runtime. */
        if (!agxw_mailbox_runtime_service_ready(
                adapter->HardwarePrepared ? true : false,
                adapter->FirmwareBooted ? true : false,
                adapter->RtkitInitialized ? true : false,
                adapter->AscCpuStarted ? true : false,
                adapter->FirmwareState.transition_active != 0u,
                adapter->InitdataGraphReady ? true : false,
                adapter->InitdataPublished ? true : false,
                adapter->EventChannelReady ? true : false)) {
            startStatus = retainedRestart
                ? AgxwRollbackFailedRetainedStart(
                      adapter, STATUS_DEVICE_NOT_READY, FALSE)
                : AgxwRollbackFailedFullStart(
                      adapter, STATUS_DEVICE_NOT_READY, FALSE);
            return startStatus;
        }
        AgxwMailboxOpen(adapter);

        /* A render-only AGX FDO plus a separate KMDOD was proven unusable:
         * LogonUI selected AGX while DWM remained on WARP.  FULL mode is now
         * one adapter.  The same translated resource transaction must carry
         * the exact six DCP windows plus the live POST framebuffer, then the
         * embedded AppleDisplay state machine acquires the panel and exposes
         * its one source/child.  No second hardware consumer exists. */
        if (!adapter->ResourceInventory.unified_display_present) {
            displayStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            displayStatus = AppleDisplayLibrarySetResourceInventory(
                &adapter->Display, &adapter->ResourceInventory.display);
        }
        AgxwWriteAdmissionTrace(
            adapter,
            AGXW_ADMISSION_DISPLAY_RESOURCE,
            adapter->Display.EmbeddedResourceInventoryReady ? 1u : 0u,
            displayStatus,
            adapter->ResourceInventory.unified_display_present,
            adapter->ResourceInventory.display.boot_framebuffer_present
                ? 1u
                : 0u,
            adapter->Display.Started ? 1u : 0u,
            AGXW_DIAG_PERSIST_LIFECYCLE);
        if (NT_SUCCESS(displayStatus)) {
            displayStatus = AppleDisplayLibraryStartDevice(
                &adapter->Display, &adapter->DxgkStartInfo,
                &adapter->DxgkInterface, &displaySources,
                &displayChildren);
            /* Persist the embedded display's own last completed stage before
             * rollback can release its mappings and erase the evidence. The
             * original AppleDisplay hardware-key telemetry is intentionally
             * independent; this adapter-software-key breadcrumb is the one
             * unified WDDM failure record that deployment tooling can always
             * resolve dynamically. */
            AgxwWriteAdmissionTrace(
                adapter,
                AGXW_ADMISSION_DISPLAY_START,
                adapter->Display.StartTelemetry.stage,
                displayStatus,
                (UINT32)adapter->Display.StartTelemetry.device_info_status,
                (UINT32)adapter->Display.StartTelemetry.dcp_prepare_status,
                (UINT32)adapter->Display.StartTelemetry.acquire_post_status,
                AGXW_DIAG_PERSIST_LIFECYCLE);
        }
        if (NT_SUCCESS(displayStatus) &&
            (displaySources != APPLE_DISPLAY_VIDPN_SOURCE_COUNT ||
             displayChildren != APPLE_DISPLAY_CHILD_COUNT)) {
            displayStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (!NT_SUCCESS(displayStatus)) {
            int stopResult;

            startStatus = retainedRestart
                ? AgxwRollbackFailedRetainedStart(
                      adapter, displayStatus, TRUE)
                : AgxwRollbackFailedFullStart(
                      adapter, displayStatus, TRUE);
            stopResult = adapter->HardwareState.acquired_mask == 0u
                             ? AGXW_HW_OK
                             : AGXW_HW_ERR_STOP;
            agxw_full_start_result_capture(
                &fullStartResult, (int32_t)stopResult,
                adapter->HardwareState.failed_stage,
                adapter->HardwareState.acquired_mask,
                (int32_t)displayStatus,
                telemetryStartBackendStatus,
                (int32_t)startStatus);
            AgxwWriteLatestFullStartResult(adapter->PhysicalDeviceObject,
                                          &fullStartResult,
                                          &adapter->GpuPowerTrace);
            AgxwWriteLatestFullStartResult(adapter->PhysicalDeviceObject,
                                      &fullStartResult,
                                      &adapter->GpuPowerTrace);
        AgxwWriteFirstFullStartResult(adapter->PhysicalDeviceObject,
                                          &fullStartResult);
            if (pnpRestart)
                (VOID)InterlockedExchange(
                    &adapter->PnpRestartStatus, (LONG)startStatus);
            return startStatus;
        }

        /* Runtime RX was active throughout DCP takeover. Never revive an AGX
         * fault it found by restating FirmwareBooted or clearing a poison bit.
         * Fail this still-private StartDevice transaction through the ordinary
         * rollback instead. */
        if (AgxwMailboxRuntimeFaulted(adapter)) {
            startStatus = retainedRestart
                ? AgxwRollbackFailedRetainedStart(
                      adapter, STATUS_DEVICE_HARDWARE_ERROR, TRUE)
                : AgxwRollbackFailedFullStart(
                      adapter, STATUS_DEVICE_HARDWARE_ERROR, TRUE);
            return startStatus;
        }
        adapter->DisplayStarted = TRUE;
        /* Our interrupt routine starts forwarding to the display's the instant
         * the flag above is set, so this is the exact point at which the ISR
         * becomes the mailbox's consumer. Arming any earlier starves the
         * display's own PASSIVE reader, which is still finishing its start:
         * measured on 0.1.732 as STATUS_DEVICE_NOT_READY out of the display
         * start admission stage and CM_PROB_FAILED_POST_START on the devnode. */
        AppleDisplayLibraryArmIsrRing(&adapter->Display, TRUE);
        adapter->Started = TRUE;
        if (!retainedRestart) {
            (VOID)InterlockedExchange(
                &adapter->LifecycleRestartStage,
                AGXW_LIFECYCLE_RESTART_FRESH_FIRMWARE);
        }
        displayStatus = retainedRestart
                            ? STATUS_SUCCESS
                            : AgxwEnableQueueBackend(adapter);
        if (NT_SUCCESS(displayStatus) && !retainedRestart) {
            (VOID)InterlockedExchange(
                &adapter->LifecycleRestartStage,
                AGXW_LIFECYCLE_RESTART_FRESH_QUEUE);
        }
        if (NT_SUCCESS(displayStatus))
            displayStatus = AgxwStartDisplayFlip(adapter);
        if (!NT_SUCCESS(displayStatus)) {
            int stopResult;

            startStatus = retainedRestart
                ? AgxwRollbackFailedRetainedStart(
                      adapter, displayStatus, TRUE)
                : AgxwRollbackFailedFullStart(
                      adapter, displayStatus, TRUE);
            stopResult = adapter->HardwareState.acquired_mask == 0u
                             ? AGXW_HW_OK
                             : AGXW_HW_ERR_STOP;
            agxw_full_start_result_capture(
                &fullStartResult, (int32_t)stopResult,
                adapter->HardwareState.failed_stage,
                adapter->HardwareState.acquired_mask,
                (int32_t)displayStatus,
                telemetryStartBackendStatus,
                (int32_t)startStatus);
            AgxwWriteLatestFullStartResult(adapter->PhysicalDeviceObject,
                                          &fullStartResult,
                                          &adapter->GpuPowerTrace);
            AgxwWriteLatestFullStartResult(adapter->PhysicalDeviceObject,
                                      &fullStartResult,
                                      &adapter->GpuPowerTrace);
        AgxwWriteFirstFullStartResult(adapter->PhysicalDeviceObject,
                                          &fullStartResult);
            (VOID)InterlockedExchange(
                &adapter->LifecycleRestartStatus, (LONG)startStatus);
            if (pnpRestart)
                (VOID)InterlockedExchange(
                    &adapter->PnpRestartStatus, (LONG)startStatus);
            return startStatus;
        }
        /* Catch a fault racing queue/display publication as part of this same
         * private start epoch. No poison latch is cleared after runtime RX
         * opens, so successful return cannot resurrect a failed firmware
         * transport. */
        if (AgxwMailboxRuntimeFaulted(adapter)) {
            startStatus = retainedRestart
                ? AgxwRollbackFailedRetainedStart(
                      adapter, STATUS_DEVICE_HARDWARE_ERROR, TRUE)
                : AgxwRollbackFailedFullStart(
                      adapter, STATUS_DEVICE_HARDWARE_ERROR, TRUE);
            return startStatus;
        }
        (VOID)InterlockedExchange(
            &adapter->LifecycleRestartStage,
            AGXW_LIFECYCLE_RESTART_LIVE);
        (VOID)InterlockedExchange(
            &adapter->LifecycleRestartStatus, (LONG)STATUS_SUCCESS);
        KeMemoryBarrier();
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        lifecycleResult =
            agxw_lifecycle_start_succeeded(&adapter->Lifecycle);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (lifecycleResult != AGXW_LIFECYCLE_OK) {
            return retainedRestart
                ? AgxwRollbackFailedRetainedStart(
                      adapter, STATUS_DRIVER_INTERNAL_ERROR, TRUE)
                : AgxwRollbackFailedFullStart(
                      adapter, STATUS_DRIVER_INTERNAL_ERROR, TRUE);
        }
        adapter->PnpRetainedStop = FALSE;
        if (pnpRestart) {
            (VOID)InterlockedExchange(
                &adapter->PnpRestartStatus, (LONG)STATUS_SUCCESS);
            (VOID)InterlockedIncrement(&adapter->PnpRestartSuccesses);
        }
        *NumberOfVideoPresentSources = displaySources;
        *NumberOfChildren = displayChildren;
        AgxwVideoNodesStart(adapter);
        AgxwPublishHardwareInformation(adapter);
        adapter->Probe.start_completed = 1;
        agxw_full_start_result_capture(
            &fullStartResult, (int32_t)AGXW_HW_OK,
            AGXW_FULL_START_NO_STAGE,
            adapter->HardwareState.acquired_mask,
            (int32_t)STATUS_SUCCESS,
            (int32_t)STATUS_SUCCESS,
            (int32_t)STATUS_SUCCESS);
        AgxwWriteLatestFullStartResult(adapter->PhysicalDeviceObject,
                                      &fullStartResult,
                                      &adapter->GpuPowerTrace);
        AgxwWriteFirstFullStartResult(adapter->PhysicalDeviceObject,
                                      &fullStartResult);
        AgxwWriteProbeResult(
            adapter, &adapter->Probe, AGXW_DIAG_PERSIST_LIFECYCLE);
        return STATUS_SUCCESS;
    }

    if (!adapter->StartPolicy.publish_adapter) {
        /* Disabled and unknown modes remain the default fail-closed path. */
        AgxwLifecycleRecordStartFailure(adapter, STATUS_NOT_IMPLEMENTED);
        return STATUS_NOT_IMPLEMENTED;
    }

    /*
     * CAPS-PROBE MODE. Deliberately inert: no MMIO is mapped, no interrupt is
     * connected, no DPC is queued, no firmware is touched. The adapter exists
     * only so dxgkrnl will ask it capability questions, which is the one thing
     * we want measured (core/agxw_startmode.h explains why).
     */
    adapter->Started = TRUE;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    lifecycleResult = agxw_lifecycle_start_succeeded(&adapter->Lifecycle);
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (lifecycleResult != AGXW_LIFECYCLE_OK) {
        adapter->Started = FALSE;
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
    adapter->Probe.start_completed = 1;
    AgxwWriteProbeResult(
        adapter, &adapter->Probe, AGXW_DIAG_PERSIST_LIFECYCLE);
    return STATUS_SUCCESS;
}

/* Finish an irreversible PnP-stop failure without reviving a partially
 * quiesced display or firmware epoch. The raw fail-stop is allowed here only
 * as a terminal no-DMA boundary: backing stays retained for the later normal
 * PnP finalizer, and no Start path may resume this firmware instance. */
static NTSTATUS AgxwFinishFailClosedPnpStop(PAGXW_ADAPTER Adapter)
{
    BOOLEAN displayNeedsQuiesce;
    BOOLEAN retained;
    NTSTATUS displayStatus = STATUS_SUCCESS;
    NTSTATUS status = STATUS_SUCCESS;
    int lifecycleResult = AGXW_LIFECYCLE_OK;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;

    /* A failure at COMPLETION_CLOSED has not entered display quiesce yet; a
     * failure at DISPLAY_ENTERED may have completed only a prefix of it. Mark
     * the entry boundary first, then retry the idempotent display cleanup. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    displayNeedsQuiesce = Adapter->Lifecycle.stop_boundary <
        AGXW_LIFECYCLE_BOUNDARY_DISPLAY_QUIESCED;
    if (displayNeedsQuiesce &&
        Adapter->Lifecycle.stop_boundary <
            AGXW_LIFECYCLE_BOUNDARY_DISPLAY_ENTERED) {
        lifecycleResult = agxw_lifecycle_advance_stop(
            &Adapter->Lifecycle,
            AGXW_LIFECYCLE_BOUNDARY_DISPLAY_ENTERED);
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (lifecycleResult != AGXW_LIFECYCLE_OK)
        status = STATUS_DRIVER_INTERNAL_ERROR;

    if (displayNeedsQuiesce && NT_SUCCESS(status)) {
        if (AgxwDisplayHasRetainedOwnership(Adapter))
            displayStatus = AgxwQuiesceDisplayFlip(Adapter);
        if (NT_SUCCESS(displayStatus)) {
            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&Adapter->DeviceLock);
            lifecycleResult = agxw_lifecycle_advance_stop(
                &Adapter->Lifecycle,
                AGXW_LIFECYCLE_BOUNDARY_DISPLAY_QUIESCED);
            ExReleasePushLockExclusive(&Adapter->DeviceLock);
            KeLeaveCriticalRegion();
            if (lifecycleResult != AGXW_LIFECYCLE_OK)
                status = STATUS_DRIVER_INTERNAL_ERROR;
        } else {
            status = displayStatus;
        }
    }

    /* Even when display cleanup refused, establish physical GPU no-DMA before
     * returning. Promotion remains forbidden until a later retry proves both
     * halves and finishes logical submission abandonment. */
    if (!AgxwQuiesceGpuDmaFailStop(Adapter, FALSE) ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0) {
        status = STATUS_DEVICE_HARDWARE_ERROR;
    } else if (NT_SUCCESS(status) &&
               (InterlockedCompareExchange(
                   &Adapter->TdrDeferredAbandon, 0, 0) != 0 ||
               InterlockedCompareExchange(
                   &Adapter->AcceptedSubmissionCount, 0, 0) != 0 ||
               InterlockedCompareExchange(
                   &Adapter->SubmissionPublicationInFlight, 0, 0) != 0)) {
        status = STATUS_DEVICE_BUSY;
    }
    retained = NT_SUCCESS(status) &&
        Adapter->HardwareState.acquired_mask != 0u;

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    if (NT_SUCCESS(status)) {
        lifecycleResult = agxw_lifecycle_advance_stop(
            &Adapter->Lifecycle,
            AGXW_LIFECYCLE_BOUNDARY_DMA_STOPPED);
        if (lifecycleResult == AGXW_LIFECYCLE_OK) {
            lifecycleResult = retained
                ? agxw_lifecycle_stop_retained(&Adapter->Lifecycle)
                : agxw_lifecycle_stop_succeeded_cold(
                      &Adapter->Lifecycle);
        }
        if (lifecycleResult != AGXW_LIFECYCLE_OK)
            status = STATUS_DRIVER_INTERNAL_ERROR;
    }
    if (!NT_SUCCESS(status)) {
        (VOID)agxw_lifecycle_stop_fail_closed(
            &Adapter->Lifecycle, (int32_t)status);
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();

    Adapter->PnpRetainedStop = NT_SUCCESS(status) && retained;
    Adapter->Started = FALSE;
    AgxwMailboxClose(Adapter);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStatus, (LONG)status);
    if (NT_SUCCESS(status)) {
        (VOID)InterlockedExchange(
            &Adapter->LifecycleRestartStage,
            retained ? AGXW_LIFECYCLE_RESTART_RETAINED
                     : AGXW_LIFECYCLE_RESTART_ASC_STOPPED);
        (VOID)InterlockedIncrement(&Adapter->PnpStopSuccesses);
    }
    KeMemoryBarrier();
    Adapter->Stopping = FALSE;
    AgxwPersistTdrPagingDiagnostics(Adapter);
    return status;
}

static NTSTATUS AgxwRollbackPrePhysicalStop(
    PAGXW_ADAPTER Adapter, NTSTATUS FailureStatus)
{
    BOOLEAN reversible;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    reversible = Adapter->Lifecycle.stop_boundary <
                 AGXW_LIFECYCLE_BOUNDARY_DISPLAY_ENTERED;
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (!reversible) {
        NTSTATUS stopStatus;

        /* BeginScanoutQuiesce can power off the panel and quiesce DCP RTKit.
         * There is no proven inverse operation inside StopDevice. Establish
         * the stronger physical no-DMA boundary now; if a software owner is
         * still unwinding, the STOP_FAILED_CLOSED retry path finishes the
         * retained teardown without ever reopening public producers. */
        stopStatus = AgxwFinishFailClosedPnpStop(Adapter);
        if (NT_SUCCESS(stopStatus)) {
            (VOID)InterlockedExchange(
                &Adapter->LifecycleRestartStatus, (LONG)FailureStatus);
            return STATUS_SUCCESS;
        }
        return stopStatus;
    }
    /* Completion timers were canceled before display/no-DMA quiescence.  If
     * that later preflight refuses the stop, re-arm every retained scheduler
     * owner before reopening public DDIs.  A resume failure cannot safely
     * expose an adapter with accepted work and no completion pump. */
    /* A failed open-drain attempt leaves CLOSED published so a canceled
     * WAIT_APP owner cannot outlive StopDevice. Reopen only the mailbox while
     * Stopping still excludes public DDIs, then restore completion producers. */
    if (!AgxwMailboxAbortDrainAndClose(Adapter) ||
        InterlockedCompareExchange(
            &Adapter->PagingPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->CompletionPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->MailboxPoisoned, 0, 0) != 0)
        goto fail_closed;
    AgxwMailboxOpen(Adapter);
    if (AgxwCompletionResumeDeferred(Adapter)) {
        /* Timer state is visible before public DDIs can admit another fence.
         * Then repeat the idempotent arm after opening the gate: if the 10-ms
         * timer fired inside this narrow transition, its DPC observed Stopping
         * and cleared TimerArmed without polling.  The second arm closes that
         * exact lost-poll race while the first guarantees there was never an
         * exposed adapter with no pump at all. */
        KeMemoryBarrier();
        Adapter->Stopping = FALSE;
        KeMemoryBarrier();
        if (AgxwCompletionResumeDeferred(Adapter)) {
            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&Adapter->DeviceLock);
            (VOID)agxw_lifecycle_stop_failed(
                &Adapter->Lifecycle, (int32_t)FailureStatus);
            ExReleasePushLockExclusive(&Adapter->DeviceLock);
            KeLeaveCriticalRegion();
            return FailureStatus;
        }
        Adapter->Stopping = TRUE;
        KeMemoryBarrier();
    }
    /* The first resume may have reopened the mailbox and armed a timer before
     * the second snapshot discovered a new retained owner. This branch is
     * terminal: cancel those producers and publish CLOSED before Started is
     * retracted, otherwise the ISR/DPC can keep reacquiring ACTIVE forever on
     * an adapter the lifecycle already considers fail-closed. */
fail_closed:
    (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->MailboxPoisoned, 1);
    (void)AgxwCompletionQuiesceDeferred(Adapter);
    (void)AgxwMailboxAbortDrainAndClose(Adapter);
    KeMemoryBarrier();
    Adapter->Started = FALSE;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    (VOID)agxw_lifecycle_stop_fail_closed(
        &Adapter->Lifecycle, (int32_t)STATUS_DEVICE_HARDWARE_ERROR);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStatus,
        (LONG)STATUS_DEVICE_HARDWARE_ERROR);
    KeMemoryBarrier();
    Adapter->Stopping = FALSE;
    return STATUS_DEVICE_HARDWARE_ERROR;
}

/* Close every packet-submission entry point and prove that no caller which
 * entered before the close still owns adapter state.
 *
 * This is a shared precondition for BOTH WDDM PnP-stop callbacks.  A
 * successful DxgkDdiStopDeviceAndReleasePostDisplayOwnership replaces the
 * ordinary DxgkDdiStopDevice call, so putting this drain only in StopDevice
 * leaves the POST path free to release firmware/UAT state underneath DWM.
 *
 * A timeout is a refusal to stop, never permission to continue teardown. A
 * live reversible epoch reopens the gate; an already failed-closed epoch keeps
 * it shut so the next Stop retry cannot admit new work. */
static NTSTATUS AgxwCloseAndDrainSubmissions(PAGXW_ADAPTER Adapter)
{
    BOOLEAN failClosedRetry;
    struct agxw_kmd_wait wait;
    LONG remaining;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    KeEnterCriticalRegion();
    ExAcquirePushLockShared(&Adapter->DeviceLock);
    failClosedRetry = Adapter->Lifecycle.phase ==
        AGXW_LIFECYCLE_STOP_FAILED_CLOSED;
    ExReleasePushLockShared(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    (VOID)InterlockedExchange(&Adapter->SubmitStopping, 1);
    KeMemoryBarrier();
    /* Stage B 3b: 10 s on the interrupt clock, 5 ms steps. */
    AgxwKmdWaitBegin(&wait, AGXW_KMD_WAIT_SUBMIT_DRAIN, AGXW_KMD_SUBMIT_DRAIN_MS,
                     AGXW_SUBMIT_DRAIN_POLL_MS);
    for (;;) {
        if (InterlockedCompareExchange(&Adapter->SubmitInFlight, 0, 0) == 0) {
            AgxwKmdWaitDone(Adapter, &wait);
            break;
        }
        if (!AgxwKmdWaitStep(Adapter, &wait, -10000LL * AGXW_SUBMIT_DRAIN_POLL_MS))
            break;
    }
    remaining = InterlockedCompareExchange(
        &Adapter->SubmitInFlight, 0, 0);
    (VOID)InterlockedExchange(
        &Adapter->SubmitDrainRemaining, remaining);
    if (remaining != 0) {
        /* A live, still-reversible adapter reopens this gate in rollback. A
         * failed-closed epoch must keep it shut while the in-flight DDI
         * unwinds so a repeated Stop can finish the physical fail-stop. */
        if (!failClosedRetry) {
            KeMemoryBarrier();
            (VOID)InterlockedExchange(&Adapter->SubmitStopping, 0);
        }
        return STATUS_DEVICE_BUSY;
    }
    /* No dependency worker can enter after SubmitStopping is published and
     * SubmitInFlight reached zero.  Fault every accepted-but-unpublished v4
     * packet now, while the scheduler notification path is still open, so a
     * placement wait can never pin a PnP stop indefinitely or disappear
     * without a terminal SubmissionFenceId. */
    if (!AgxwSubmitFenceDependencyAbort(Adapter)) {
        if (!failClosedRetry) {
            KeMemoryBarrier();
            (VOID)InterlockedExchange(&Adapter->SubmitStopping, 0);
        }
        return STATUS_DEVICE_BUSY;
    }
    return STATUS_SUCCESS;
}

static VOID AgxwReopenSubmissionsAfterReversibleStopFailure(
    PAGXW_ADAPTER Adapter)
{
    if (Adapter != NULL && Adapter->Started &&
        !Adapter->PnpRetainedStop) {
        KeMemoryBarrier();
        (VOID)InterlockedExchange(&Adapter->SubmitStopping, 0);
        /* Stop may have interrupted the post-DPC REPLAYING phase after its
         * held FIFO became empty.  Clearing SubmitStopping makes replay/reopen
         * legal again; explicitly restore its PASSIVE owner so admission does
         * not remain closed with no external wake source. */
        (void)AgxwCompletionKickSchedulerWorker(Adapter);
    }
}

static NTSTATUS AgxwStopGpuDevice(PAGXW_ADAPTER adapter)
{
    BOOLEAN failClosedRetry;
    int lifecycleResult;

    if (adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    if (adapter->PnpRetainedStop) {
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        return STATUS_SUCCESS;
    }
    if (adapter->Stopping) {
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        return STATUS_DEVICE_BUSY;
    }
    failClosedRetry = adapter->Lifecycle.phase ==
        AGXW_LIFECYCLE_STOP_FAILED_CLOSED;
    lifecycleResult = agxw_lifecycle_begin_stop(&adapter->Lifecycle);
    if (lifecycleResult == AGXW_LIFECYCLE_ALREADY) {
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        return STATUS_SUCCESS;
    }
    if (lifecycleResult != AGXW_LIFECYCLE_OK) {
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        return STATUS_INVALID_DEVICE_STATE;
    }
    adapter->Stopping = TRUE;
    (VOID)InterlockedIncrement(&adapter->PnpStopAttempts);
    (VOID)InterlockedExchange(
        &adapter->LifecycleRestartStage,
        AGXW_LIFECYCLE_RESTART_STOP_ENTRY);
    (VOID)InterlockedExchange(
        &adapter->LifecycleRestartStatus, (LONG)STATUS_PENDING);
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    AgxwWakeAllocationShadowWaiters(adapter);

    if (failClosedRetry)
        return AgxwFinishFailClosedPnpStop(adapter);

    /* Stop the two scheduler timer producers before draining their owners.
     * This deliberately does not KeFlushQueuedDpcs while dxgkrnl owns its PnP
     * synchronization boundary. Any DPC already queued sees Stopping now and
     * PnpRetainedStop after the retained boundary is published. */
    if (!AgxwCompletionQuiesceDeferred(adapter)) {
        (VOID)InterlockedExchange(
            &adapter->LifecycleRestartStatus, (LONG)STATUS_DEVICE_BUSY);
        return AgxwRollbackPrePhysicalStop(
            adapter, STATUS_DEVICE_BUSY);
    }
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    (VOID)agxw_lifecycle_advance_stop(
        &adapter->Lifecycle,
        AGXW_LIFECYCLE_BOUNDARY_COMPLETION_CLOSED);
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();

    {
        NTSTATUS displayFlipStatus;

        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        (VOID)agxw_lifecycle_advance_stop(
            &adapter->Lifecycle,
            AGXW_LIFECYCLE_BOUNDARY_DISPLAY_ENTERED);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        displayFlipStatus = AgxwQuiesceDisplayFlip(adapter);

        if (!NT_SUCCESS(displayFlipStatus)) {
            (VOID)InterlockedExchange(
                &adapter->LifecycleRestartStatus,
                (LONG)displayFlipStatus);
            return AgxwRollbackPrePhysicalStop(
                adapter, displayFlipStatus);
        }
        (VOID)InterlockedExchange(
            &adapter->LifecycleRestartStage,
            AGXW_LIFECYCLE_RESTART_DISPLAY_QUIESCED);
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        (VOID)agxw_lifecycle_advance_stop(
            &adapter->Lifecycle,
            AGXW_LIFECYCLE_BOUNDARY_DISPLAY_QUIESCED);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
    }

    /* Display quiesce closes the last producer which can publish a
     * synchronized VSYNC/flip request after the first completion quiesce.
     * Prove that final request generation acknowledged before crossing into
     * the retained firmware epoch. */
    if (!AgxwCompletionCloseDeferredForPnpSleep(adapter)) {
        (VOID)InterlockedExchange(
            &adapter->LifecycleRestartStatus, (LONG)STATUS_DEVICE_BUSY);
        return AgxwRollbackPrePhysicalStop(
            adapter, STATUS_DEVICE_BUSY);
    }

    if (adapter->HardwareState.acquired_mask != 0u) {
        NTSTATUS sleepStatus;

        /* Windows invokes StopDevice before destroying its contexts/VMs, so
         * retain every persistent allocation.  Unlike TDR, cross the exact
         * acknowledged RTKit SLEEP boundary before ASC STOP; this is the only
         * state which a later live PnP Start is allowed to wake. */
        sleepStatus = AgxwSleepPnpRetainedFirmware(adapter);
        if (!NT_SUCCESS(sleepStatus)) {
            NTSTATUS failStopStatus;

            (VOID)InterlockedExchange(
                &adapter->LifecycleRestartStatus, (LONG)sleepStatus);
            failStopStatus = AgxwFinishFailClosedPnpStop(adapter);
            if (NT_SUCCESS(failStopStatus)) {
                (VOID)InterlockedExchange(
                    &adapter->LifecycleRestartStatus, (LONG)sleepStatus);
                return STATUS_SUCCESS;
            }
            return failStopStatus;
        }
        adapter->Started = FALSE;
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        (VOID)agxw_lifecycle_advance_stop(
            &adapter->Lifecycle,
            AGXW_LIFECYCLE_BOUNDARY_DMA_STOPPED);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        adapter->PnpRetainedStop = TRUE;
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        (VOID)agxw_lifecycle_stop_retained(&adapter->Lifecycle);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        (VOID)InterlockedExchange(
            &adapter->LifecycleRestartStage,
            AGXW_LIFECYCLE_RESTART_RETAINED);
    }

    if (adapter->HardwareState.acquired_mask == 0u) {
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        (VOID)agxw_lifecycle_stop_succeeded_cold(
            &adapter->Lifecycle);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
    }

    AgxwNoteFirmwareDown(adapter);
    adapter->Started = FALSE;
    AgxwMailboxClose(adapter);
    (VOID)InterlockedExchange(
        &adapter->LifecycleRestartStatus, (LONG)STATUS_SUCCESS);
    (VOID)InterlockedIncrement(&adapter->PnpStopSuccesses);
    adapter->Stopping = FALSE;
    return STATUS_SUCCESS;
}

/* Unified J813 owns a one-boot retained firmware epoch. This transaction has
 * no G14 sleep/finalize path and never frees firmware-visible memory. */
static NTSTATUS AgxwStopUnified(PAGXW_ADAPTER Adapter, BOOLEAN ReleasePost,
    D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId, PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    NTSTATUS status = STATUS_DEVICE_BUSY;
    int lifecycleResult;
    struct agxw_kmd_wait wait;
    if (!AgxwIsUnifiedOwner(Adapter) || Adapter->G17Session == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        (ReleasePost && (DisplayInfo == NULL || TargetId != APPLE_DISPLAY_VIDPN_TARGET_ID)))
        return STATUS_INVALID_DEVICE_STATE;
    if (InterlockedCompareExchange(&Adapter->J813UnifiedStopBusy, 1, 0) != 0)
        return STATUS_DEVICE_BUSY;
    if (Adapter->J813UnifiedStopStage == 5u) {
        status = ReleasePost ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
        goto Done;
    }
    status = AgxwCloseAndDrainSubmissions(Adapter);
    if (!NT_SUCCESS(status)) goto Done;
    AgxwVideoNodesStop(Adapter);
    if (Adapter->J813UnifiedStopStage == 0u) {
        /* Keep the normal service pump alive while accepted work retires.
         * Stage B 3a: 10 s on the interrupt clock, 5 ms steps, DeviceLock
         * held only for each test, never across the sleep. */
        AgxwKmdWaitBegin(&wait, AGXW_KMD_WAIT_STOP_RETIRE, AGXW_KMD_STOP_RETIRE_MS,
                         AGXW_SUBMIT_DRAIN_POLL_MS);
        for (;;) {
            BOOLEAN ready;
            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&Adapter->DeviceLock);
            ready = AgxwG17RenderCpuAccessReadyLocked(Adapter);
            if (ready) {
                lifecycleResult = agxw_lifecycle_begin_stop(&Adapter->Lifecycle);
                ready = lifecycleResult == AGXW_LIFECYCLE_OK;
                if (ready) {
                    /* Paging/CPU producers also see this under DeviceLock. */
                    Adapter->Stopping = TRUE;
                    Adapter->J813UnifiedStopStage = 1u;
                }
            }
            ExReleasePushLockExclusive(&Adapter->DeviceLock);
            KeLeaveCriticalRegion();
            if (ready) {
                AgxwKmdWaitDone(Adapter, &wait);
                break;
            }
            if (!AgxwKmdWaitStep(Adapter, &wait, -10000LL * AGXW_SUBMIT_DRAIN_POLL_MS))
                break;
        }
        if (Adapter->J813UnifiedStopStage == 0u) {
            status = STATUS_DEVICE_BUSY; goto Done;
        }
    } else if (Adapter->Lifecycle.phase == AGXW_LIFECYCLE_STOP_FAILED_CLOSED) {
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        lifecycleResult = agxw_lifecycle_begin_stop(&Adapter->Lifecycle);
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (lifecycleResult != AGXW_LIFECYCLE_OK) {
            status = STATUS_INVALID_DEVICE_STATE; goto Done;
        }
    }
    if (Adapter->J813UnifiedStopStage == 1u) {
        status = AgxwQuiesceDisplayFlip(Adapter);
        if (!NT_SUCCESS(status)) goto Failed;
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        (VOID)agxw_lifecycle_advance_stop(&Adapter->Lifecycle,
                                         AGXW_LIFECYCLE_BOUNDARY_DISPLAY_QUIESCED);
        Adapter->J813UnifiedStopStage = 2u;
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
    }
    if (Adapter->J813UnifiedStopStage == 2u) {
        AgxwG17RenderStopThermal(Adapter);
        if (!AgxwG17SessionPrewarmQuiesce(Adapter) ||
            !AgxwCompletionCloseDeferredForPnpSleep(Adapter)) {
            status = STATUS_DEVICE_BUSY; goto Failed;
        }
        Adapter->J813UnifiedStopStage = 3u;
    }
    if (Adapter->J813UnifiedStopStage == 3u) {
        if (!NT_SUCCESS(AgxwG17SessionStopRetained(Adapter))) {
            status = STATUS_DEVICE_BUSY; goto Failed;
        }
        Adapter->J813UnifiedStopStage = 4u;
    }
    status = ReleasePost
        ? AppleDisplayLibraryStopDeviceAndReleasePostDisplayOwnership(
              &Adapter->Display, TargetId, DisplayInfo)
        : AppleDisplayLibraryStopDevice(&Adapter->Display);
    if (!NT_SUCCESS(status)) goto Failed;
    if (ReleasePost && (DisplayInfo->Width == 0 || DisplayInfo->Height == 0 ||
                       DisplayInfo->Pitch == 0 || DisplayInfo->PhysicAddress.QuadPart == 0)) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Failed;
    }
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    lifecycleResult = agxw_lifecycle_stop_retained_owner(&Adapter->Lifecycle);
    if (lifecycleResult == AGXW_LIFECYCLE_OK) {
        Adapter->Started = FALSE;
        Adapter->DisplayStarted = FALSE;
        Adapter->FirmwareBooted = FALSE;
        Adapter->PnpRetainedStop = TRUE;
        Adapter->J813UnifiedStopStage = 5u;
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    status = lifecycleResult == AGXW_LIFECYCLE_OK ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_STATE;
    if (!NT_SUCCESS(status)) goto Failed;
    goto Done;
Failed:
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    (VOID)agxw_lifecycle_stop_fail_closed(&Adapter->Lifecycle, (int32_t)status);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
Done:
    /* Stage B: every stop attempt leaves its measured drains in the trace. */
    AgxwG17PersistKmdWaits(Adapter);
    (VOID)InterlockedExchange(&Adapter->LifecycleRestartStatus, (LONG)status);
    (VOID)InterlockedExchange(&Adapter->J813UnifiedStopBusy, 0);
    return status;
}

/* M1 (rulings 4, 5): keep everything when the unified arm was consumed and
 * the adapter has shown nothing yet (no commit, no accepted present): a
 * failed start (epoch 0) or dxgkrnl failing the adapter after our successful
 * start (FAILURE-MODEL A5). Once kept, always kept (ruling 7). */
static BOOLEAN AgxwUnifiedKeepContext(const AGXW_ADAPTER *Adapter)
{
    return Adapter->J813UnifiedKept ||
           (Adapter->J813UnifiedArmConsumed && !Adapter->J813UnifiedShown);
}

/* M1 (rulings 5, 7): every exit that keeps the context. Software only: no
 * G17 ASC write, no DCP call, no DART or power change, no unmap, no free, no
 * DxgkCb call. What can call back into dxgkrnl, and how each stops:
 * - the 2 ms completion poll (armed at the end of the start) and the
 *   scheduler completion timer: their DPCs and the poll work item reach
 *   DxgkCbNotifyInterrupt/DxgkCbQueueDpc. Stopping and Started block every
 *   re-arm; AgxwCompletionCancelDeferred cancels both timers, flushes queued
 *   DPCs and waits for the poll work item and the scheduler DPC (each wait
 *   bounded at AGXW_KMD_COMPLETION_QUIESCE_MS on the interrupt clock).
 * - the synthesized vsync ExTimer (ControlInterrupt): its worker calls
 *   DxgkCbNotifyInterrupt. Disabled and cancelled; a callback already queued
 *   finds vsync disabled and DisplayStarted clear (AgxwDisplayVsyncCanNotify).
 * - the display's child-connect timer (QueryChildStatus): its DPC calls
 *   DxgkCbIndicateChildStatus. Cancelled and run down.
 * - the present-completion callback registered at the flip start: the owner
 *   thread's D590 delivery reaches AgxwDisplayPresentCompletion ->
 *   DxgkCbQueueDpc, gated on nothing here. Unregistered as AgxwQuiesceDisplay-
 *   Flip does; for J813 that is AppleDisplayDirectScanoutRegister, software only
 *   and serialized with delivery, so none is in flight once it returns.
 * - on a Remove exit (WaitVsyncWorker), a vsync worker that already passed its
 *   gate holds DisplayVsyncRundown across DxgkCbNotifyInterrupt: the timer is
 *   deleted with wait and the rundown waited, as AgxwFinalizeDisplayFlip does.
 *   A Stop exit leaves that wait to Remove (Remove always precedes Unload).
 * Left running: the DCP owner's service thread (no DxgkCb; the image and the
 * PDO are pinned at the arm's consumption) and a queued G17 journal work item
 * (registry only). PASSIVE. Idempotent. */
static VOID AgxwUnifiedKeepAndCancelCallbacks(PAGXW_ADAPTER Adapter, BOOLEAN WaitVsyncWorker)
{
    PEX_TIMER vsyncTimer;

    (VOID)InterlockedExchange(&Adapter->SubmitStopping, 1);
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    Adapter->J813UnifiedKept = TRUE;
    Adapter->Stopping = TRUE;
    Adapter->Started = FALSE;
    Adapter->DisplayStarted = FALSE;
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    /* Producer S1 (I1.11): the park ends with the keep; its DPC, if queued,
     * reaches only the gated wake (which now sees Stopping) and is flushed by
     * AgxwCompletionCancelDeferred below. */
    AgxwTopoBlankCancel(Adapter, TRUE);
    AgxwDisplayCancelPark(Adapter);
    AgxwMailboxClose(Adapter);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncLegacyEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpoEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpo2Enabled, 0);
    if (Adapter->DisplayVsyncTimer != NULL)
        (VOID)ExCancelTimer(Adapter->DisplayVsyncTimer, NULL);
    if (WaitVsyncWorker) {
        if (InterlockedCompareExchange(&Adapter->DisplayVsyncRundownCompleted, 1, 0) == 0)
            ExWaitForRundownProtectionRelease(&Adapter->DisplayVsyncRundown);
        vsyncTimer = Adapter->DisplayVsyncTimer;
        Adapter->DisplayVsyncTimer = NULL;
        if (vsyncTimer != NULL)
            (VOID)ExDeleteTimer(vsyncTimer, TRUE, TRUE, NULL);
    }
    AppleDisplayLibraryQuiesceChildConnect(&Adapter->Display);
    if (InterlockedExchange(&Adapter->DisplayScanoutCallbackRegistered, 0) != 0 &&
        !NT_SUCCESS(Adapter->DisplayScanoutInterface.RegisterPresentCompletion(
            Adapter->DisplayScanoutInterface.InterfaceHeader.Context, NULL, NULL))) {
        /* Still registered: recorded; the context stays kept. */
        (VOID)InterlockedExchange(&Adapter->DisplayScanoutCallbackRegistered, 1);
        (VOID)InterlockedExchange(&Adapter->LifecycleRestartStatus, (LONG)STATUS_DEVICE_BUSY);
    }
    if (!AgxwCompletionCancelDeferred(Adapter))
        (VOID)InterlockedExchange(&Adapter->LifecycleRestartStatus, (LONG)STATUS_DEVICE_BUSY);
    AgxwG17RenderStopThermal(Adapter);
    AgxwDisplayQuiesceSnapshotTelemetry(Adapter, FALSE);
    if (WaitVsyncWorker) {
        PEX_TIMER schedTimer = (PEX_TIMER)InterlockedExchangePointer(
            (PVOID volatile *)&Adapter->SchedulerCompletionExTimer, NULL);
        PEX_TIMER pollTimer = (PEX_TIMER)InterlockedExchangePointer(
            (PVOID volatile *)&Adapter->HardwareCompletionPollExTimer, NULL);
        if (schedTimer != NULL)
            (VOID)ExDeleteTimer(schedTimer, TRUE, TRUE, NULL);
        if (pollTimer != NULL)
            (VOID)ExDeleteTimer(pollTimer, TRUE, TRUE, NULL);
        AgxwCompletionStopThread(Adapter, FALSE);
        AgxwDisplayStopThread(Adapter, FALSE);
        AgxwG17StopPrimaryPoolHelpers(Adapter);
    }
}

_Use_decl_annotations_
static NTSTATUS AgxwStopDevice(const PVOID MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;
    NTSTATUS status;

    AgxwTopoBlankCancel(adapter, TRUE);
    /* M1 (ruling 4): a kept context is stopped by software only. */
    if (adapter != NULL && AgxwUnifiedKeepContext(adapter)) {
        AgxwUnifiedKeepAndCancelCallbacks(adapter, FALSE);
        return STATUS_SUCCESS;
    }
    if (AgxwIsUnifiedOwner(adapter) && adapter->G17Session != NULL) {
        status = AgxwStopUnified(adapter, FALSE, 0, NULL);
        if (!NT_SUCCESS(status)) {
            /* M1 (ruling 7): a unified stop that failed at any stage keeps
             * the context; no failing status from Stop. */
            AgxwUnifiedKeepAndCancelCallbacks(adapter, FALSE);
            return STATUS_SUCCESS;
        }
        return status;
    }
    status = AgxwCloseAndDrainSubmissions(adapter);
    if (!NT_SUCCESS(status))
        return status;

    status = AgxwStopGpuDevice(adapter);
    if (!NT_SUCCESS(status)) {
        AgxwReopenSubmissionsAfterReversibleStopFailure(adapter);
        return status;
    }
    AgxwVideoNodesStop(adapter);
    if (adapter != NULL && adapter->DisplayStarted) {
        status = AppleDisplayLibraryStopDevice(&adapter->Display);
        if (!NT_SUCCESS(status)) {
            (VOID)InterlockedExchange(
                &adapter->LifecycleRestartStatus, (LONG)status);
            return status;
        }
        /* Take the FIFO back before we stop forwarding, or nothing drains
         * it and a level-triggered line has no consumer at all. */
        AppleDisplayLibraryArmIsrRing(&adapter->Display, FALSE);
        adapter->DisplayStarted = FALSE;
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        (VOID)agxw_lifecycle_advance_stop(
            &adapter->Lifecycle,
            AGXW_LIFECYCLE_BOUNDARY_DISPLAY_RELEASED);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
    }
    return STATUS_SUCCESS;
}

/* M1 (FP27): the runner's proof, before it writes the arm, that RemoveDevice
 * completed for a J813 context whose preflight claimed the inventory and that
 * never consumed the arm, so the next start comes with AddDevice (a fresh
 * context) instead of reusing this one. REG_BINARY AgxwUnifiedRemoveV1 in
 * a VOLATILE key under Control (as the once-per-boot start markers): it cannot
 * survive a reboot, so its presence alone means this boot. The times are
 * information only. No pointer. */
#define AGXW_UNIFIED_REMOVE_KEY \
    L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\AppleAgxWddmUnifiedRemove"
static VOID AgxwUnifiedWriteRemoveRecord(PAGXW_ADAPTER Adapter)
{
    struct {
        ULONG magic, version, bytes, claim_released;
        ULONGLONG system_time;    /* KeQuerySystemTime, 100 ns since 1601 */
        ULONGLONG interrupt_time; /* KeQueryInterruptTime, 100 ns since boot */
    } record;
    LARGE_INTEGER now;
    UNICODE_STRING path, value;
    OBJECT_ATTRIBUTES attributes;
    ULONG disposition = 0;
    HANDLE key = NULL;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    RtlZeroMemory(&record, sizeof(record));
    record.magic = 0x5233314au; /* J13R */
    record.version = 1;
    record.bytes = sizeof(record);
    record.claim_released = 1; /* written only after RemoveEmbedded succeeded */
    KeQuerySystemTime(&now);
    record.system_time = (ULONGLONG)now.QuadPart;
    record.interrupt_time = KeQueryInterruptTime();
    RtlInitUnicodeString(&path, AGXW_UNIFIED_REMOVE_KEY);
    InitializeObjectAttributes(&attributes, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    if (!NT_SUCCESS(ZwCreateKey(&key, KEY_SET_VALUE, &attributes, 0, NULL,
                                REG_OPTION_VOLATILE, &disposition)))
        return;
    RtlInitUnicodeString(&value, L"AgxwUnifiedRemoveV1");
    (VOID)ZwSetValueKey(key, &value, 0, REG_BINARY, &record, sizeof(record));
    ZwClose(key);
}

_Use_decl_annotations_
static NTSTATUS AgxwRemoveDevice(const PVOID MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;
    int lifecycleResult;
    NTSTATUS allocationStatus = STATUS_SUCCESS;

    if (adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* M1 (FP27, rulings 4, 5, 7): a unified owner whose arm was consumed and
     * that has shown nothing (a failed start, or dxgkrnl failing the adapter
     * after our start), or a context a Stop already kept, keeps every owner
     * until reboot: no stop stage, nothing freed, the display inventory claim
     * kept, no register access (the image and the PDO were pinned when the
     * arm was consumed). Software-only cancel, then STATUS_SUCCESS: no
     * failing status from Remove on this path (what dxgkrnl does with one is
     * not established). A preflight refusal never sets the flag and is
     * removed as before. */
    if (AgxwUnifiedKeepContext(adapter)) {
        AgxwUnifiedKeepAndCancelCallbacks(adapter, TRUE);
        return STATUS_SUCCESS;
    }
    {
        NTSTATUS status = AgxwStopDevice(adapter);

        if (!NT_SUCCESS(status)) {
            return status;
        }
    }
    /* Neither stopped ASC readback nor POST release grants reclamation of
     * this one-boot G17/DCP epoch. Preserve all storage through reboot.
     * STATUS_SUCCESS (M1 rulings 2, 7): no failing status from Remove; the
     * kept context gets the same software-only cancel. */
    if (AgxwIsUnifiedOwner(adapter) && adapter->G17Session != NULL) {
        AgxwUnifiedKeepAndCancelCallbacks(adapter, TRUE);
        return STATUS_SUCCESS;
    }
    {
        NTSTATUS status = AgxwFinalizePnpRetainedStop(adapter);

        if (!NT_SUCCESS(status))
            return status;
    }
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    lifecycleResult = agxw_lifecycle_begin_remove(&adapter->Lifecycle);
    if (lifecycleResult == AGXW_LIFECYCLE_OK) {
        allocationStatus =
            AgxwValidateAllocationRemoveReadyLocked(adapter);
        if (!NT_SUCCESS(allocationStatus)) {
            (VOID)agxw_lifecycle_remove_failed(
                &adapter->Lifecycle, (int32_t)allocationStatus);
        }
    }
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (lifecycleResult != AGXW_LIFECYCLE_OK)
        return STATUS_INVALID_DEVICE_STATE;
    if (!NT_SUCCESS(allocationStatus))
        return allocationStatus;
    /* G17 render (A7): the job-memory prewarm journals through this adapter;
     * it must be done with it before the adapter is freed below. */
    AgxwG17RenderStopThermal(adapter);
    if (!AgxwG17SessionPrewarmQuiesce(adapter) || !AgxwCompletionCancelDeferred(adapter))
    {
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        (VOID)agxw_lifecycle_remove_failed(
            &adapter->Lifecycle, (int32_t)STATUS_DEVICE_BUSY);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        return STATUS_DEVICE_BUSY;
    }
    {
        PEX_TIMER schedTimer = (PEX_TIMER)InterlockedExchangePointer(
            (PVOID volatile *)&adapter->SchedulerCompletionExTimer, NULL);
        PEX_TIMER pollTimer = (PEX_TIMER)InterlockedExchangePointer(
            (PVOID volatile *)&adapter->HardwareCompletionPollExTimer, NULL);
        if (schedTimer != NULL)
            (VOID)ExDeleteTimer(schedTimer, TRUE, TRUE, NULL);
        if (pollTimer != NULL)
            (VOID)ExDeleteTimer(pollTimer, TRUE, TRUE, NULL);
        AgxwCompletionStopThread(adapter, TRUE);
    }
    if (adapter->DisplayInitialized) {
        NTSTATUS displayStatus;

        AgxwFinalizeDisplayFlip(adapter);
        displayStatus =
            AppleDisplayLibraryRemoveEmbedded(&adapter->Display);
        if (!NT_SUCCESS(displayStatus)) {
            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&adapter->DeviceLock);
            (VOID)agxw_lifecycle_remove_failed(
                &adapter->Lifecycle, (int32_t)displayStatus);
            ExReleasePushLockExclusive(&adapter->DeviceLock);
            KeLeaveCriticalRegion();
            return displayStatus;
        }
        adapter->DisplayInitialized = FALSE;
    }
    /* The translated AGBP resource is adapter-owned across every ordinary
     * Stop/Start epoch.  Remove is the sole unmap boundary, after allocation,
     * submission, display-publication and worker drains have all completed. */
    AgxwDestroyAllocationFallbackPool(adapter);
    {
        NTSTATUS poolStatus = AgxwDestroyBackingPool(adapter);

        if (!NT_SUCCESS(poolStatus)) {
            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&adapter->DeviceLock);
            (VOID)agxw_lifecycle_remove_failed(
                &adapter->Lifecycle, (int32_t)poolStatus);
            ExReleasePushLockExclusive(&adapter->DeviceLock);
            KeLeaveCriticalRegion();
            return poolStatus;
        }
    }
    AgxwDestroyQueueBackend(adapter);
    AgxwDestroyPagingState(adapter);
    AgxwDirectBindingRelease(adapter);
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    (VOID)agxw_lifecycle_remove_succeeded(&adapter->Lifecycle);
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    /* M1: a J813 context that claimed the inventory and never consumed the
     * arm is gone, claim released: the next start runs on a fresh context. */
    if (adapter->J813UnifiedResourcesReady && !adapter->J813UnifiedArmConsumed)
        AgxwUnifiedWriteRemoveRecord(adapter);
    AgxwTopoBlankCancel(adapter, TRUE);
    ExFreePoolWithTag(adapter->ApplicationRing, AGXW_APPLICATION_RING_TAG);
    ExFreePoolWithTag(adapter->MailboxRing, AGXW_MAILBOX_RING_TAG);
    ExFreePoolWithTag(adapter, AGXW_POOL_TAG);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID AgxwUnload(VOID)
{
}

_Use_decl_annotations_
static NTSTATUS AgxwDispatchIoRequest(const PVOID MiniportDeviceContext,
                                      ULONG VidPnSourceId,
                                      PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    AGXW_UNUSED(MiniportDeviceContext);
    AGXW_UNUSED(VidPnSourceId);
    AGXW_UNUSED(VideoRequestPacket);
    /* Legacy VIDEO_REQUEST_PACKET path. Not used by WDDM 2.x miniports. */
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static BOOLEAN AgxwInterruptRoutine(const PVOID MiniportDeviceContext,
                                    ULONG MessageNumber)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;
    BOOLEAN claimed = FALSE;
    BOOLEAN discard = FALSE;
    uint32_t count;
    LONG gate = 0;

    if (adapter == NULL) {
        return FALSE;
    }
    /* FIRST, before every guard. A zero here is only evidence that the line is
     * undelivered if nothing could have skipped the count. */
    (VOID)InterlockedIncrement(&adapter->IsrEntries);
    if (AgxwDiagnosticsCountersEnabled(adapter)) {
        (VOID)InterlockedIncrement(
            &adapter->IsrMessageCounts[MessageNumber < 7u ? MessageNumber : 7u]);
        (VOID)InterlockedExchange(&adapter->IsrLastMessage, (LONG)MessageNumber);
    }

    /* 0.45.0.0 Pillar 1: J813 G17 hardware GPU completion IRQ (AIC 1126 GFX /
     * AIC 1130 GFX1 -> GSIV 998/999). Never falls through to G14 MailboxRing
     * or G14 DCP IRQ forwarding (J813 DCP is polled). */
    if (adapter->J813UnifiedResourcesReady || AgxwUsesAgx3Backend(adapter)) {
        claimed = AgxwG17InterruptRoutine(adapter, MessageNumber);
        if (claimed) {
            (VOID)InterlockedIncrement(&adapter->IsrClaims);
        } else {
            (VOID)InterlockedIncrement(&adapter->IsrUnclaimedEntries);
        }
        return claimed;
    }

    /* A message other than the doorbell is the DCP line firing on its own,
     * which is the only proof that granting the vector bought anything. The
     * display half waits for this before it will take the mailbox. */
    if (MessageNumber != 0u)
        AppleDisplayLibraryObserveIsrDelivery();
    if (adapter->DisplayStarted &&
        AppleDisplayLibraryInterruptRoutine(
            &adapter->Display, MessageNumber)) {
        claimed = TRUE;
        (VOID)InterlockedIncrement(&adapter->IsrDisplayClaims);
        /* Publish durable outer service demand even when dxgkrnl coalesces a
         * DPC at the callback tail.  The child has not notified the scheduler:
         * its queued bit only needs a later PASSIVE consumer. */
        (void)AgxwCompletionQueueServiceDpc(adapter);
    }

    /* Which owner, if any, holds the RTKit handshake right now.  Recorded for
     * diagnosis and used below to decide whether the ring may be serviced --
     * never to decide whether the FIFO may be drained. */
    if (MessageNumber != 0u) gate |= 1;
    if (adapter->MailboxRing == NULL) gate |= 2;
    if (!adapter->FirmwareBooted) gate |= 4;
    if (!adapter->RtkitInitialized) gate |= 8;
    if (!adapter->AscCpuStarted) gate |= 16;
    if (InterlockedCompareExchange(
            &adapter->MailboxBootPolling, 0, 0) != 0) gate |= 32;
    if (adapter->FirmwareState.transition_active != 0u) gate |= 64;
    if (InterlockedCompareExchange(
            &adapter->MailboxQuiescing, 0, 0) != 0) gate |= 128;
    if (gate != 0) {
        (VOID)InterlockedExchange(&adapter->IsrLastGateMask, gate);
        (VOID)InterlockedIncrement(&adapter->IsrGatedEntries);
    }

    /*
     * THIS ROUTINE IS THE ONLY CONSUMER OF THE HARDWARE I2A FIFO.
     *
     * The line is level-sensitive: it stays asserted for exactly as long as
     * the FIFO is non-empty.  Neither of the two things this routine used to
     * do about that works.
     *
     *   Returning unclaimed leaves the message in the FIFO, so the line
     *   re-asserts immediately and Windows sees a line no driver owns.
     *
     *   Claiming without draining (0.1.494) is worse: it promises we serviced
     *   the source when we did not.  The line re-asserts, we claim again, and
     *   the CPU the interrupt targets never leaves DIRQL.  When the thread
     *   that was supposed to drain the FIFO -- the bounded boot poll, a
     *   firmware transition, a quiesce -- is the one being preempted, it never
     *   runs again, the gate never clears, and the storm never ends.  That is
     *   a livelock, and it is how a GPU-active session ends in
     *   DPC_WATCHDOG_VIOLATION (0x133) about a minute in, with nine CPUs idle
     *   in KiIdleLoop and the tenth inside this driver.
     *
     * So drain, always, wherever the FIFO is readable, and push what is
     * drained into the software ring.  Draining is the only thing that
     * deasserts the source, and the ring -- not the FIFO -- is what every
     * other consumer already reads: AgxwAscMailboxRead32() pops it before it
     * touches hardware, and AgxwMailboxWorker() refuses to service it while
     * boot polling, a transition, or a quiesce owns the handshake.  The
     * ownership boundary the previous comment defended is preserved by that
     * refusal, not by leaving messages to rot in a FIFO that keeps screaming.
     *
     * AgxwMailboxReceiveRaw() itself refuses to touch a mailbox whose ASC is
     * stopped or unpowered, so the states with no owner and no hardware to
     * read simply drain nothing and claim nothing -- and assert nothing.
     */
    if (MessageNumber == 0u && adapter->MailboxRing != NULL) {
        /* A poisoned stream has no consumer left; drain to silence the line
         * and discard, exactly as the dead-firmware path used to. */
        BOOLEAN silence = !adapter->AscCpuStarted;

        discard = InterlockedCompareExchange(
                      &adapter->MailboxPoisoned, 0, 0) != 0;
        /* A stopped ASC still asserts vector 46 while its FIFO is non-empty,
         * and AgxwMailboxReceiveRaw will not read a stopped ASC -- so without
         * this the line screams until the machine is unusable. Anything read
         * in that state is discarded: there is no firmware to answer it. */
        if (silence)
            discard = TRUE;
        for (count = 0; count < AGXW_MAILBOX_DRAIN_LIMIT; count++) {
            struct ntasi_asc_message message;

            if (!(silence ? AgxwMailboxReceiveForSilence(adapter, &message)
                          : AgxwMailboxReceiveRaw(adapter, &message))) {
                break;
            }
            claimed = TRUE;
            (VOID)InterlockedIncrement(&adapter->IsrMailboxMessages);
            if (discard) {
                (VOID)InterlockedIncrement(&adapter->IsrDeadFirmwareDiscards);
                continue;
            }
            if (!AgxwMailboxRingPush(adapter, &message)) {
                (VOID)InterlockedExchange(&adapter->MailboxOverflow, 1);
                (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 1);
                break;
            }
        }
        /* Servicing the ring is the worker's job and the worker owns the gate
         * check.  Queue it only when no gate is up: a DPC that is guaranteed
         * to bail is DISPATCH time spent at whatever rate the firmware talks. */
        if (claimed && !discard && gate == 0) {
            (void)AgxwCompletionQueueServiceDpc(adapter);
        }
    }

    if (claimed) {
        (VOID)InterlockedIncrement(&adapter->IsrClaims);
    } else {
        (VOID)InterlockedIncrement(&adapter->IsrUnclaimedEntries);
    }
    return claimed;
}

_Use_decl_annotations_
static VOID AgxwDpcRoutine(const PVOID MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;
    BOOLEAN notify_available;
    LONG request_generation;
    LONG notify_request_generation;
    LONG notify_ack_generation;
    ULONG pass;
    BOOLEAN stopping;

    if (adapter == NULL) {
        return;
    }

    (void)InterlockedExchange(&adapter->SchedulerDpcActive, 1);
    (void)InterlockedIncrement(&adapter->SchedulerDpcEntryCount);
    /* DxgkCbQueueDpc requested -> this DPC actually dispatched.  Every present
     * crosses this boundary at least twice: once for the flip slot and once
     * for its terminal completion. */
    AgxwDisplayAccountWait(
        &adapter->PresentWakeDpcTicks,
        &adapter->PresentWakeDpcCount,
        &adapter->PresentWakeDpcMaxTicks,
        InterlockedExchange64(&adapter->DisplayDpcRequestQpc, 0),
        AgxwQpcAnyIrql());
    notify_available =
        adapter->DxgkInterfaceSize >= RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbNotifyDpc) &&
        adapter->DxgkInterface.DxgkCbNotifyDpc != NULL &&
        adapter->DxgkInterface.DeviceHandle != NULL;
    stopping = adapter->Stopping || adapter->PnpRetainedStop ||
               !adapter->Started;

    for (pass = 0u; pass < AGXW_SCHEDULER_DPC_MAX_PASSES; pass++) {
        stopping = adapter->Stopping || adapter->PnpRetainedStop ||
                   !adapter->Started;
        /* The child owns its queued-DPC bit and rundown reference. Drain it
         * whenever display ISR forwarding is live, including the narrow
         * outer Start and Stop windows where the GPU work is gated. */
        if (adapter->DisplayStarted)
            AppleDisplayLibraryDpcRoutine(&adapter->Display);
        if (!stopping && adapter->DisplayStarted) {
            /* Queue newly published flips and exact completions without
             * promoting panel-off deferred slots.  Only successful child D0
             * is authoritative permission to retry those presents. */
            AgxwQueueDisplayFlipWorker(adapter);
        }
        if (notify_available) {
            /* Coalesce notifications produced by the display child, then
             * snapshot before inspecting the raw mailbox ring.  Mailbox ISR
             * publication orders payload -> tail -> request generation, so
             * work missed by this pass must advance a later generation and
             * force the bounded rerun below. */
            KeMemoryBarrier();
            request_generation = InterlockedCompareExchange(
                &adapter->SchedulerDpcRequestGeneration, 0, 0);
            notify_request_generation = InterlockedCompareExchange(
                &adapter->SchedulerNotifyRequestGeneration, 0, 0);
            notify_ack_generation = InterlockedCompareExchange(
                &adapter->SchedulerNotifyAckGeneration, 0, 0);
            KeMemoryBarrier();
        }
        /* Display, cursor and scheduler terminals share this outer DPC, but
         * none of them imply an AGX mailbox message.  Queue the PASSIVE
         * mailbox owner only for a published raw entry.  Retained application
         * retries have their completion-progress/poll owners, and Stop pumps
         * them explicitly before closing the mailbox. */
        if (adapter->MailboxRing != NULL &&
            agxw_scheduler_dpc_mailbox_has_demand(
                (uint32_t)InterlockedCompareExchange(
                    &adapter->MailboxRingHead, 0, 0),
                (uint32_t)InterlockedCompareExchange(
                    &adapter->MailboxRingTail, 0, 0))) {
            AgxwMailboxQueueWorker(adapter);
        }
        /* 0.45.0.0 Pillar 1: hardware G17 completion IRQ pushed I2A messages
         * into the per-role SPSC ring; wake the PASSIVE completion worker. */
        if (AgxwUsesAgx3Backend(adapter) && AgxwG17IrqRingHasPending(adapter)) {
            (void)AgxwCompletionWakeFromG17Irq(adapter);
        }
#if APPLE_DISPLAY_DIRECT_SESSION
        if (AgxwHasDcpInterrupt(adapter)) {
            AppleDisplayDirectDpcRoutine();
        }
#endif
        if (!notify_available)
            break;
        {
            /* Acknowledge exactly the generation captured before service.
             * Any producer that arrived during this pass advances the live
             * generation and is consumed by the bounded rerun. */
            if (agxw_scheduler_dpc_notify_required(
                    (uint32_t)notify_request_generation,
                    (uint32_t)notify_ack_generation)) {
                adapter->DxgkInterface.DxgkCbNotifyDpc(
                    adapter->DxgkInterface.DeviceHandle);
                (void)InterlockedIncrement(
                    &adapter->SchedulerDpcNotifyCount);
                (void)InterlockedExchange(
                    &adapter->SchedulerNotifyAckGeneration,
                    notify_request_generation);
            }
            (void)InterlockedExchange(
                &adapter->SchedulerDpcAckGeneration, request_generation);
            KeMemoryBarrier();
            AgxwCompletionWakePreemptDpcAck(adapter);
            if (InterlockedCompareExchange(
                    &adapter->SchedulerDpcRequestGeneration, 0, 0) ==
                    request_generation)
                break;
            (void)InterlockedIncrement(&adapter->SchedulerDpcRerunCount);
        }
    }

    /* Never spin at DISPATCH_LEVEL under a sustained producer.  Clear before
     * the final generation check: a request coalesced while Active was one is
     * requeued below, while a later producer observes zero and queues its own
     * callback.  QueueDpc(FALSE) retains the existing bounded timer fallback. */
    (void)InterlockedExchange(&adapter->SchedulerDpcActive, 0);
    KeMemoryBarrier();
    stopping = adapter->Stopping || adapter->PnpRetainedStop ||
               !adapter->Started;
    if (notify_available) {
        BOOLEAN residual_generation =
            InterlockedCompareExchange(
                &adapter->SchedulerDpcRequestGeneration, 0, 0) !=
            InterlockedCompareExchange(
                &adapter->SchedulerDpcAckGeneration, 0, 0);

        if (residual_generation) {
            /* This request was already published.  The scheduler-only retry
             * is required even while Stopping so quiesce can reach req==ack;
             * do not manufacture a second request generation. */
            (void)AgxwCompletionRetryDpc(adapter);
        }
    }
    (void)InterlockedIncrement(&adapter->SchedulerDpcExitCount);
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryChildRelations(const PVOID MiniportDeviceContext,
                                        DXGK_CHILD_DESCRIPTOR *ChildRelations,
                                        ULONG ChildRelationsSize)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!adapter->DisplayStarted) {
        return STATUS_SUCCESS;
    }
    return AppleDisplayLibraryQueryChildRelations(
        &adapter->Display, ChildRelations, ChildRelationsSize);
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryChildStatus(const PVOID MiniportDeviceContext,
                                     PDXGK_CHILD_STATUS ChildStatus,
                                     BOOLEAN NonDestructiveOnly)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryQueryChildStatus(
        &adapter->Display, ChildStatus, NonDestructiveOnly);
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryDeviceDescriptor(const PVOID MiniportDeviceContext,
                                          ULONG ChildUid,
                                          PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_MONITOR_NO_DESCRIPTOR;
    }
    return AppleDisplayLibraryQueryDeviceDescriptor(
        &adapter->Display, ChildUid, DeviceDescriptor);
}

static NTSTATUS AgxwSetPointerPosition(
    const HANDLE hAdapter,
    const DXGKARG_SETPOINTERPOSITION *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibrarySetPointerPosition(&adapter->Display, Args);
}

static NTSTATUS AgxwSetPointerShape(
    const HANDLE hAdapter,
    const DXGKARG_SETPOINTERSHAPE *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibrarySetPointerShape(&adapter->Display, Args);
}

static NTSTATUS AgxwIsSupportedVidPn(
    const HANDLE hAdapter, DXGKARG_ISSUPPORTEDVIDPN *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryIsSupportedVidPn(&adapter->Display, Args);
}

static NTSTATUS AgxwRecommendFunctionalVidPn(
    const HANDLE hAdapter,
    const DXGKARG_RECOMMENDFUNCTIONALVIDPN *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryRecommendFunctionalVidPn(
        &adapter->Display, Args);
}

static NTSTATUS AgxwEnumVidPnCofuncModality(
    const HANDLE hAdapter,
    const DXGKARG_ENUMVIDPNCOFUNCMODALITY *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryEnumVidPnCofuncModality(
        &adapter->Display, Args);
}

static VOID AgxwRecordVidPnVisibilityEvent(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_SETVIDPNSOURCEVISIBILITY *Args)
{
    struct agxw_visibility_event *event;
    LARGE_INTEGER qpc;
    LONG previousValid;
    LONG previousVisible;
    LONG previousSource;
    LONG serial;
    BOOLEAN duplicate;

    if (!AgxwDiagnosticsCountersEnabled(Adapter))
        return;

    previousVisible = InterlockedCompareExchange(
        &Adapter->VidPnVisibilityLast, 0, 0);
    previousSource = InterlockedCompareExchange(
        &Adapter->VidPnVisibilityLastSource, 0, 0);
    previousValid = InterlockedExchange(
        &Adapter->VidPnVisibilityStateValid, 1);
    duplicate = previousValid != 0 &&
        previousVisible == (Args->Visible ? 1 : 0) &&
        previousSource == (LONG)Args->VidPnSourceId;
    if (duplicate) {
        (VOID)InterlockedIncrement(
            &Adapter->VidPnVisibilityDuplicateCount);
    } else if (previousValid != 0) {
        (VOID)InterlockedIncrement(
            &Adapter->VidPnVisibilityTransitionCount);
    }

    serial = InterlockedIncrement(&Adapter->VidPnVisibilityEventCount);
    if (serial <= 0) {
        (VOID)InterlockedExchange(&Adapter->VidPnVisibilityEventCount, 1);
        serial = 1;
    }
    qpc = KeQueryPerformanceCounter(NULL);
    event = &Adapter->VidPnVisibilityEvents[
        ((uint32_t)serial - 1u) % AGXW_VISIBILITY_EVENT_RING_COUNT];
    (VOID)InterlockedExchange((volatile LONG *)&event->serial, 0);
    event->source_id = Args->VidPnSourceId;
    event->visible = Args->Visible ? 1u : 0u;
    event->duplicate = duplicate ? 1u : 0u;
    event->qpc = (uint64_t)qpc.QuadPart;
    KeMemoryBarrier();
    (VOID)InterlockedExchange((volatile LONG *)&event->serial, serial);
}

static NTSTATUS AgxwSetVidPnSourceVisibility(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEVISIBILITY *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Whether dxgkrnl is holding the source hidden is the pivotal unknown for
     * a composing desktop that never presents.  A previously recorded run saw
     * "on x1 / off x176, source_visible=0" (see the SupportDirectFlip comment
     * in AppleAgxWddmCaps.c) and there has been no live signal for it since.
     * With the source hidden dxgkrnl never asks this driver to present, which
     * is exactly the measured state: presents 1/1, DxgkDdiPresent never
     * entered, scanout all black, while DWM, explorer and a GUI app all run. */
    if (Args != NULL) {
        if (Args->Visible) {
            (void)InterlockedIncrement(&adapter->VidPnVisibilityOnCount);
        } else {
            (void)InterlockedIncrement(&adapter->VidPnVisibilityOffCount);
        }
        AgxwRecordVidPnVisibilityEvent(adapter, Args);
        (void)InterlockedExchange(
            &adapter->VidPnVisibilityLast, Args->Visible ? 1 : 0);
        (void)InterlockedExchange(
            &adapter->VidPnVisibilityLastSource,
            (LONG)Args->VidPnSourceId);
    }
    return AppleDisplayLibrarySetVidPnSourceVisibility(
        &adapter->Display, Args);
}

/* M1 (ruling 5): the adapter has shown something; from here a Stop runs the
 * full unified stop. */
static VOID AgxwUnifiedNoteShown(PAGXW_ADAPTER Adapter)
{
    if (Adapter != NULL && !Adapter->J813UnifiedShown) {
        Adapter->J813UnifiedShown = TRUE;
        KeMemoryBarrier();
    }
}

static VOID AgxwTopoBlankWorker(_In_ PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    LONG expectedSeq;

    if (adapter == NULL)
        return;

    expectedSeq = InterlockedCompareExchange(&adapter->TopoBlankExpectedSeq, 0, 0);
    if (!adapter->Stopping &&
        InterlockedCompareExchange(&adapter->TopoBlankStopping, 0, 0) == 0 &&
        adapter->DisplayStarted &&
        InterlockedCompareExchange(&adapter->TopoBlankSeq, 0, 0) == expectedSeq &&
        !AppleDisplayLibraryIsCommitted(&adapter->Display) &&
        AppleDisplayLibraryIsPanelPowered(&adapter->Display)) {
        if (NT_SUCCESS(AgxwBeginDisplayPowerWakeTransition(adapter))) {
            if (!adapter->Stopping &&
                InterlockedCompareExchange(&adapter->TopoBlankStopping, 0, 0) == 0 &&
                InterlockedCompareExchange(&adapter->TopoBlankSeq, 0, 0) == expectedSeq &&
                !AppleDisplayLibraryIsCommitted(&adapter->Display)) {
                AppleDisplayLibraryBlankForTopologyRelease(&adapter->Display);
            }
            (VOID)AgxwEndDisplayPowerWakeTransition(adapter, FALSE);
        }
    }
    (VOID)InterlockedExchange(&adapter->TopoBlankWorkQueued, 0);
    KeSetEvent(&adapter->TopoBlankIdleEvent, IO_NO_INCREMENT, FALSE);
}

static VOID AgxwTopoBlankDpcRoutine(
    _In_ PKDPC Dpc, _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1, _In_opt_ PVOID SystemArgument2)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)DeferredContext;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    if (adapter == NULL || adapter->Stopping ||
        InterlockedCompareExchange(&adapter->TopoBlankStopping, 0, 0) != 0)
        return;
    if (InterlockedCompareExchange(&adapter->TopoBlankWorkQueued, 1, 0) == 0) {
        KeClearEvent(&adapter->TopoBlankIdleEvent);
        ExInitializeWorkItem(&adapter->TopoBlankWork, AgxwTopoBlankWorker, adapter);
        ExQueueWorkItem(&adapter->TopoBlankWork, DelayedWorkQueue);
    }
}

static VOID AgxwTopoBlankInit(_Inout_ PAGXW_ADAPTER adapter)
{
    if (adapter == NULL || adapter->TopoBlankInit)
        return;
    KeInitializeTimer(&adapter->TopoBlankTimer);
    KeInitializeDpc(&adapter->TopoBlankDpc, AgxwTopoBlankDpcRoutine, adapter);
    KeInitializeEvent(&adapter->TopoBlankIdleEvent, NotificationEvent, TRUE);
    adapter->TopoBlankStopping = 0;
    adapter->TopoBlankSeq = 0;
    adapter->TopoBlankExpectedSeq = 0;
    adapter->TopoBlankWorkQueued = 0;
    adapter->TopoBlankInit = TRUE;
}

static VOID AgxwTopoBlankCancel(_In_opt_ PAGXW_ADAPTER adapter, _In_ BOOLEAN PermanentStop)
{
    if (adapter == NULL || !adapter->TopoBlankInit)
        return;
    if (PermanentStop) {
        (VOID)InterlockedExchange(&adapter->TopoBlankStopping, 1);
    }
    (VOID)InterlockedIncrement(&adapter->TopoBlankSeq);
    (VOID)KeCancelTimer(&adapter->TopoBlankTimer);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        if (PermanentStop) {
            KeFlushQueuedDpcs();
        }
        (VOID)KeWaitForSingleObject(
            &adapter->TopoBlankIdleEvent, Executive, KernelMode, FALSE, NULL);
    }
}

static NTSTATUS AgxwCommitVidPn(
    const HANDLE hAdapter, const DXGKARG_COMMITVIDPN *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    NTSTATUS status;
    BOOLEAN displayPowerTransition = FALSE;
    BOOLEAN wasPowered = FALSE;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    AgxwTopoBlankCancel(adapter, FALSE);
    wasPowered = AppleDisplayLibraryIsPanelPowered(&adapter->Display);
    if (!wasPowered) {
        if (NT_SUCCESS(AgxwBeginDisplayPowerWakeTransition(adapter))) {
            displayPowerTransition = TRUE;
        }
    }
    status = AppleDisplayLibraryCommitVidPn(&adapter->Display, Args);
    if (displayPowerTransition) {
        BOOLEAN nowPowered = AppleDisplayLibraryIsPanelPowered(&adapter->Display);
        (VOID)AgxwEndDisplayPowerWakeTransition(
            adapter, NT_SUCCESS(status) && nowPowered);
    }
    if (NT_SUCCESS(status)) {
        AgxwUnifiedNoteShown(adapter);
        if (adapter->TopoBlankInit && !adapter->Stopping &&
            InterlockedCompareExchange(&adapter->TopoBlankStopping, 0, 0) == 0 &&
            !AppleDisplayLibraryIsCommitted(&adapter->Display) &&
            AppleDisplayLibraryIsPanelPowered(&adapter->Display)) {
            LARGE_INTEGER due;
            (VOID)InterlockedExchange(
                &adapter->TopoBlankExpectedSeq,
                InterlockedCompareExchange(&adapter->TopoBlankSeq, 0, 0));
            due.QuadPart = -7000000LL; /* 700 ms debounce: skip transient Win+P switches */
            KeSetTimer(&adapter->TopoBlankTimer, due, &adapter->TopoBlankDpc);
        }
    }
    return status;
}

/* M1 (ruling 5): the first accepted present or flip marks the adapter shown. */
static NTSTATUS AgxwPresentDdi(HANDLE hContext, DXGKARG_PRESENT *pPresent)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)hContext;
    NTSTATUS status = AgxwPresent(hContext, pPresent);

    if (NT_SUCCESS(status) && context != NULL && context->Magic == AGXW_CONTEXT_MAGIC)
        AgxwUnifiedNoteShown(context->Adapter);
    return status;
}

static NTSTATUS AgxwSetVidPnSourceAddressDdi(
    const HANDLE hAdapter, const DXGKARG_SETVIDPNSOURCEADDRESS *Args)
{
    NTSTATUS status = AgxwSetVidPnSourceAddress(hAdapter, Args);

    if (NT_SUCCESS(status))
        AgxwUnifiedNoteShown((PAGXW_ADAPTER)hAdapter);
    return status;
}

static NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlayDdi(
    const HANDLE hAdapter, const DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY *Args)
{
    NTSTATUS status = AgxwSetVidPnSourceAddressWithMultiPlaneOverlay(hAdapter, Args);

    if (NT_SUCCESS(status))
        AgxwUnifiedNoteShown((PAGXW_ADAPTER)hAdapter);
    return status;
}

static NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay3Ddi(
    const HANDLE hAdapter, DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *Args)
{
    NTSTATUS status = AgxwSetVidPnSourceAddressWithMultiPlaneOverlay3(hAdapter, Args);

    if (NT_SUCCESS(status))
        AgxwUnifiedNoteShown((PAGXW_ADAPTER)hAdapter);
    return status;
}

static NTSTATUS AgxwUpdateActiveVidPnPresentPath(
    const HANDLE hAdapter,
    const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryUpdateActiveVidPnPresentPath(
        &adapter->Display, Args);
}

static NTSTATUS AgxwRecommendMonitorModes(
    const HANDLE hAdapter,
    const DXGKARG_RECOMMENDMONITORMODES *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryRecommendMonitorModes(
        &adapter->Display, Args);
}

static NTSTATUS AgxwQueryVidPnHWCapability(
    const HANDLE hAdapter, DXGKARG_QUERYVIDPNHWCAPABILITY *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryQueryVidPnHWCapability(
        &adapter->Display, Args);
}

static NTSTATUS AgxwSystemDisplayEnable(
    PVOID MiniportDeviceContext,
    D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags,
    PUINT Width, PUINT Height, D3DDDIFORMAT *ColorFormat)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibrarySystemDisplayEnable(
        &adapter->Display, TargetId, Flags, Width, Height, ColorFormat);
}

static VOID AgxwSystemDisplayWrite(
    PVOID MiniportDeviceContext, PVOID Source,
    UINT SourceWidth, UINT SourceHeight, UINT SourceStride,
    UINT PositionX, UINT PositionY)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter != NULL && adapter->DisplayStarted) {
        AppleDisplayLibrarySystemDisplayWrite(
            &adapter->Display, Source, SourceWidth, SourceHeight,
            SourceStride, PositionX, PositionY);
    }
}

static uint32_t AgxwTdrTransientOwnerMask(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return UINT32_MAX;
    return agxw_tdr_transient_owner_mask_make(
        (uint32_t)(InterlockedCompareExchange(
            &Adapter->MailboxWorkQueued, 0, 0) &
            AGXW_MAILBOX_WORK_ACTIVE),
        (uint32_t)InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollWorkQueued, 0, 0) |
        (uint32_t)InterlockedCompareExchange(
            &Adapter->HardwareCompletionPollWorkActive, 0, 0) |
        (uint32_t)InterlockedCompareExchange(
            &Adapter->SchedulerDpcActive, 0, 0),
        (uint32_t)InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) |
        (uint32_t)AgxwSubmitPreemptAdmissionReferenceCount(Adapter),
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CompletionNotificationDrainOwner, 0, 0),
        (uint32_t)InterlockedCompareExchange(
            &Adapter->ApplicationCompletionDrainOwner, 0, 0),
        (uint32_t)InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 0, 0),
        (uint32_t)InterlockedCompareExchange(
            &Adapter->PreemptNotificationDrainOwner, 0, 0));
}

static BOOLEAN AgxwTdrTransientOwnersIdle(PAGXW_ADAPTER Adapter)
{
    return AgxwTdrTransientOwnerMask(Adapter) == 0u;
}

/* ResetFromTimeout can be requested for an accounting error after every KMD
 * fence has already retired.  RESET_ENTRY closes all submit DDIs before this
 * function runs.  DeviceLock then gives one exact snapshot of the queue,
 * completion and firmware-pending ledgers.  Any live owner, ring entry,
 * preemption transaction or unmatched interrupt/DPC generation refuses the
 * benign path and falls through to the normal hardware no-DMA recovery.
 *
 * This is intentionally much stronger than the diagnostic fence census.  An
 * empty published-fence array alone misses dependency-held packets, prepared
 * queue owners, pending_submissions and a terminal whose NotifyDpc has not
 * been acknowledged. */
static BOOLEAN AgxwTryBenignIdleTdr(PAGXW_ADAPTER Adapter)
{
    struct agxw_tdr_idle_snapshot snapshot;
    NTSTATUS status;
    KIRQL old_irql;
    LONG64 preempt_admission;
    uint32_t blockers;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Adapter->Started || !Adapter->HardwarePrepared ||
        !Adapter->FirmwareBooted || !Adapter->AscCpuStarted ||
        !Adapter->RtkitInitialized ||
        !Adapter->RtkitTransportState.rtkit.booted ||
        Adapter->FirmwareState.started == 0u ||
        InterlockedCompareExchange(
            &Adapter->TdrInPlaceRecoveryStage, 0, 0) !=
            AGXW_TDR_RECOVERY_STAGE_RESET_ENTRY)
        return FALSE;

    RtlZeroMemory(&snapshot, sizeof(snapshot));
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);

    snapshot.submit_in_flight = (uint32_t)InterlockedCompareExchange(
        &Adapter->SubmitInFlight, 0, 0);
    snapshot.accepted_submissions =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0);
    snapshot.submission_publications =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0);
    snapshot.fence_dependencies =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->FenceDependencyPendingCount, 0, 0);
    snapshot.preempt_held_submissions =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->PreemptHeldSubmitCount, 0, 0);
    snapshot.transient_owners = AgxwTdrTransientOwnerMask(Adapter);

    status = AgxwQueueCaptureIdleLedgerLocked(Adapter, &snapshot);
    if (!NT_SUCCESS(status))
        snapshot.producer_poisoned = 1u;
    /* Never treat a halted firmware epoch as benign-idle: a fault notification
     * can retire all active fences before ResetFromTimeout arrives, leaving
     * FwStatus.halted==1 while every host ledger reads empty. */
    if (AgxwRecoveryIsFirmwareHalted(Adapter))
        snapshot.firmware_halted = 1u;
    /* The next recovery boundary clears FirmwareBooted. Read the last
     * queue's pointers here while its channel and ring are still live. */
    if (snapshot.accepted_submissions != 0u &&
        Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION)
        (VOID)AgxwQueueCaptureCompletionProgressLocked(Adapter, NULL);

    KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
    snapshot.legacy_notifications = Adapter->LegacySchedulerCount;
    snapshot.preempt_notifications = Adapter->PreemptNotificationCount;
    KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);

    snapshot.application_ring_head =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->ApplicationRingHead, 0, 0);
    snapshot.application_ring_tail =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->ApplicationRingTail, 0, 0);
    snapshot.mailbox_ring_head =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->MailboxRingHead, 0, 0);
    snapshot.mailbox_ring_tail =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->MailboxRingTail, 0, 0);
    snapshot.scheduler_dpc_requested =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->SchedulerDpcRequestGeneration, 0, 0);
    snapshot.scheduler_dpc_acknowledged =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->SchedulerDpcAckGeneration, 0, 0);
    snapshot.scheduler_notify_requested =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->SchedulerNotifyRequestGeneration, 0, 0);
    snapshot.scheduler_notify_acknowledged =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->SchedulerNotifyAckGeneration, 0, 0);
    preempt_admission = InterlockedCompareExchange64(
        &Adapter->PreemptAdmissionRundown, 0, 0);
    snapshot.preempt_transaction_busy =
        InterlockedCompareExchange(
            &Adapter->PreemptTransactionState, 0, 0) !=
                AGXW_PREEMPT_TRANSACTION_DRAINING ||
        agxw_preempt_admission_is_closed((uint64_t)preempt_admission) ||
        agxw_preempt_admission_references((uint64_t)preempt_admission) != 0u;
    if (InterlockedCompareExchange(
            &Adapter->PagingPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->CompletionPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->MailboxPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) != 0)
        snapshot.producer_poisoned = 1u;
    if (InterlockedCompareExchange(
            &Adapter->DisplayPendingPresent.InUse, 0, 0) != 0) {
        LONG64 pendingStart = InterlockedCompareExchange64(
            &Adapter->PresentArmPresentReturnQpc, 0, 0);
        LARGE_INTEGER freq;
        LONG64 now = KeQueryPerformanceCounter(&freq).QuadPart;

        if (pendingStart > 0 && freq.QuadPart > 0 &&
            now > pendingStart && (now - pendingStart) >= freq.QuadPart) {
            snapshot.producer_poisoned = 1u;
        }
    }

    blockers = agxw_tdr_idle_blocker_mask(&snapshot);
    if (blockers == 0u &&
        InterlockedCompareExchange(
            &Adapter->TdrInPlaceRecoveryStage,
            AGXW_TDR_RECOVERY_STAGE_BENIGN_IDLE,
            AGXW_TDR_RECOVERY_STAGE_RESET_ENTRY) ==
            AGXW_TDR_RECOVERY_STAGE_RESET_ENTRY) {
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryBoundaryStatus,
            (LONG)STATUS_SUCCESS);
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryLastStatus,
            (LONG)STATUS_SUCCESS);
    } else {
        blockers = blockers == 0u ? UINT32_MAX : blockers;
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    KeMemoryBarrier();
    return blockers == 0u;
}

static NTSTATUS AgxwPrepareInPlaceTdrBoundary(PAGXW_ADAPTER Adapter)
{
    uint32_t attempt;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Adapter->Started || !Adapter->HardwarePrepared ||
        !Adapter->AscCpuStarted || !Adapter->RtkitInitialized ||
        !Adapter->PowerDomainsAcquired || !Adapter->GpuPower.active ||
        Adapter->FirmwareState.started == 0u ||
        !Adapter->InitdataGraphReady || !Adapter->InitdataPublished ||
        !ntasi_asc_cpu_running(&Adapter->AscTransport))
        return STATUS_DEVICE_NOT_READY;
    if (InterlockedCompareExchange(
            &Adapter->TdrInPlaceRecoveryReady, 0, 0) != 0)
        return STATUS_SUCCESS;
    if (InterlockedCompareExchange(
            &Adapter->TdrFirmwareHalted, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrInPlaceRecoveryPrepared, 0, 0) != 0)
        return STATUS_DEVICE_BUSY;

    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryStage,
        AGXW_TDR_RECOVERY_STAGE_CLOSE_PRODUCERS);

    /* Close every host-to-firmware producer before waiting for the firmware's
     * own halt indication.  FirmwareBooted is the public liveness claim, not
     * a physical-stop assertion; clearing it also makes concurrent VidMm
     * flushes use their CPU-only recovery path. */
    (void)InterlockedExchange(&Adapter->PagingPoisoned, 1);
    (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
    (void)InterlockedExchange(&Adapter->MailboxPoisoned, 1);
    AgxwMailboxClose(Adapter);
    (void)InterlockedExchange(&Adapter->TdrDmaQuiesced, 0);
    AgxwNoteFirmwareDown(Adapter);
    Adapter->FirmwareState.recovery_required = 1u;
    KeMemoryBarrier();
    /* Any submit/paging thread parked on the shadow writeback gate holds
     * SubmissionPublicationInFlight while waiting. Wake it now that poison and
     * MailboxQuiescing are visible so transient owners unwind before TDR polls. */
    AgxwWakeAllocationShadowWaiters(Adapter);

    /* A worker or publication that crossed its entry gate before poison owns
     * memory the halted-boundary callback must retire.  Wait only on bounded,
     * preallocated owners.  A synchronized notification re-entry may own one
     * on this stack; that case fails in-place and falls back to verified ASC
     * STOP without ever clearing firmware's halted flag. */
    for (attempt = 0u; attempt < AGXW_DMA_STOP_POLL_LIMIT; attempt++) {
        if (AgxwTdrTransientOwnersIdle(Adapter))
            return STATUS_SUCCESS;
        KeStallExecutionProcessor(AGXW_DMA_STOP_POLL_STALL_US);
    }
    /* ResetFromTimeout can be synchronously re-entered while a scheduler
     * notification/application drain still owns this stack. Record why the
     * firmware-halt boundary could not be entered; Reset must still establish
     * physical no-DMA through verified ASC STOP before reporting success. */
    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryStage,
        AGXW_TDR_RECOVERY_STAGE_DEFERRED_OWNERS);
    KeMemoryBarrier();
    return STATUS_DEVICE_BUSY;
}

static NTSTATUS AgxwInPlaceTdrHaltedBoundary(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    NTSTATUS status;

    AGXW_UNUSED(Context);
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->PagingPoisoned, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->CompletionPoisoned, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->MailboxPoisoned, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) != 0 ||
        !Adapter->AscCpuStarted ||
        !ntasi_asc_cpu_running(&Adapter->AscTransport) ||
        !AgxwTdrTransientOwnersIdle(Adapter))
        return STATUS_DEVICE_BUSY;

    /* Published only after Recovery.c made a fresh cache-invalidated read of
     * fw_status.halted != 0, and cleared there immediately after halted=0 is
     * flushed.  This is a narrower proof than ASC STOP by construction. */
    (void)InterlockedExchange(&Adapter->TdrFirmwareHalted, 1);
    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryStage,
        AGXW_TDR_RECOVERY_STAGE_HALTED_ABANDON);
    KeMemoryBarrier();

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    /* Recovery has cache-invalidated and observed firmware halted.  Refuse
     * in-place abandonment if any TX pipe channel still carries unread
     * RunWorkQueue messages (rptr != wptr): retiring PendingBacking and
     * resuming firmware would let ASC dispatch the just-freed buffers. */
    status = AgxwQueueVerifyPipeChannelsIdleForInPlaceResumeLocked(Adapter);
    if (NT_SUCCESS(status)) {
        /* Freeze the exact retained KMD-owned work objects before abandonment
         * retires their submission backing. */
        (void)AgxwSubmitCaptureLastRenderTdrLocked(Adapter);
        status = AgxwCompletionAbandonAfterDmaStopLocked(Adapter, TRUE);
    }
    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryAbandonStatus, (LONG)status);
    if (NT_SUCCESS(status)) {
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryStage,
            AGXW_TDR_RECOVERY_STAGE_HALTED_EVENT_DISCARD);
        status =
            AgxwCompletionDiscardEventTailAfterFirmwareHaltLocked(Adapter);
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryEventDiscardStatus, (LONG)status);
    }
    if (NT_SUCCESS(status)) {
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryStage,
            AGXW_TDR_RECOVERY_STAGE_HALTED_QUEUE_PREPARE);
        status = AgxwQueuePrepareInPlaceFirmwareEpochLocked(Adapter);
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryQueuePrepareStatus, (LONG)status);
    }
    if (NT_SUCCESS(status)) {
        /* These are AP-owned staging FIFOs.  The firmware Event channel was
         * advanced separately while halted, so neither old doorbells nor
         * already-copied application messages can target the new ledger. */
        (void)InterlockedExchange(&Adapter->MailboxRingHead, 0);
        (void)InterlockedExchange(&Adapter->MailboxRingTail, 0);
        (void)InterlockedExchange(&Adapter->ApplicationRingHead, 0);
        (void)InterlockedExchange(&Adapter->ApplicationRingTail, 0);
        (void)InterlockedExchange(&Adapter->MailboxOverflow, 0);
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryBoundaryStatus, (LONG)status);
    return status;
}

static NTSTATUS AgxwTryInPlaceTdrRecovery(PAGXW_ADAPTER Adapter)
{
    AGXW_RECOVERY_REPORT report;
    NTSTATUS status;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(
            &Adapter->TdrInPlaceRecoveryReady, 0, 0) != 0)
        return STATUS_SUCCESS;
    (void)InterlockedIncrement(&Adapter->TdrInPlaceRecoveryAttempts);
    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryAbandonStatus, STATUS_NOT_FOUND);
    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryEventDiscardStatus, STATUS_NOT_FOUND);
    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryQueuePrepareStatus, STATUS_NOT_FOUND);
    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryBoundaryStatus, STATUS_NOT_FOUND);
    status = AgxwPrepareInPlaceTdrBoundary(Adapter);
    if (NT_SUCCESS(status)) {
        RtlZeroMemory(&report, sizeof(report));
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryStage,
            AGXW_TDR_RECOVERY_STAGE_WAIT_HALT);
        status = AgxwRecoveryHaltResume(
            Adapter, AgxwInPlaceTdrHaltedBoundary, NULL, &report);
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryHaltCountEntryLow,
            (LONG)(uint32_t)report.HaltCountAtEntry);
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryHaltCountEntryHigh,
            (LONG)(uint32_t)(report.HaltCountAtEntry >> 32));
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryHaltCountExitLow,
            (LONG)(uint32_t)report.HaltCountAtExit);
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryHaltCountExitHigh,
            (LONG)(uint32_t)(report.HaltCountAtExit >> 32));
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryHaltedAtEntry,
            (LONG)report.HaltedAtEntry);
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryPollCount,
            (LONG)report.PollCount);
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryBoundaryStatus,
            (LONG)report.BoundaryStatus);
        if (NT_SUCCESS(status) &&
            (!report.Succeeded || !NT_SUCCESS(report.BoundaryStatus) ||
             InterlockedCompareExchange(
                 &Adapter->TdrFirmwareHalted, 0, 0) != 0 ||
             InterlockedCompareExchange(
                 &Adapter->TdrInPlaceRecoveryPrepared, 0, 0) == 0))
            status = STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (NT_SUCCESS(status)) {
        /* Producer and queue poison remain set.  This only records that both
         * ordered writes were published; RestartFromTimeout owns reopening. */
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryReady, 1);
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryReadyObserved, 1);
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryStage,
            AGXW_TDR_RECOVERY_STAGE_RESUME_PUBLISHED);
    }
    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryLastStatus, (LONG)status);
    KeMemoryBarrier();
    return status;
}

static NTSTATUS AgxwRestartInPlaceGpuEpoch(PAGXW_ADAPTER Adapter)
{
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(
            &Adapter->TdrInPlaceRecoveryReady, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrInPlaceRecoveryPrepared, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrFirmwareHalted, 0, 0) != 0 ||
        !Adapter->Started || !Adapter->HardwarePrepared ||
        !Adapter->AscCpuStarted || !Adapter->RtkitInitialized ||
        !Adapter->RtkitTransportState.rtkit.booted ||
        !Adapter->InitdataGraphReady || !Adapter->InitdataPublished ||
        Adapter->FirmwareState.started == 0u ||
        !Adapter->PowerDomainsAcquired || !Adapter->GpuPower.active ||
        !ntasi_asc_cpu_running(&Adapter->AscTransport))
        return STATUS_DEVICE_NOT_READY;

    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryStage,
        AGXW_TDR_RECOVERY_STAGE_RESTART_PUBLISH);
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    status = AgxwQueuePublishInPlaceFirmwareEpochLocked(Adapter);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (!NT_SUCCESS(status))
        return status;

    Adapter->FirmwareState.recovery_required = 0u;
    Adapter->FirmwareBooted = TRUE;
    (void)InterlockedExchange(&Adapter->MailboxOverflow, 0);
    (void)InterlockedExchange(&Adapter->CompletionPoisoned, 0);
    (void)InterlockedExchange(&Adapter->MailboxPoisoned, 0);
    (void)InterlockedExchange(&Adapter->PagingPoisoned, 0);
    (void)InterlockedExchange(&Adapter->TdrInPlaceRecoveryPrepared, 0);
    (void)InterlockedExchange(&Adapter->TdrInPlaceRecoveryReady, 0);
    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryStage,
        AGXW_TDR_RECOVERY_STAGE_LIVE);
    /* A completed halt/resume handshake is only READY.  Count success after
     * the retained queue epoch and every producer are proven live again. */
    (void)InterlockedIncrement(&Adapter->TdrInPlaceRecoverySuccesses);
    KeMemoryBarrier();
    AgxwMailboxOpen(Adapter);
    /* A DevCtrl DestroyContext/HeapFlush sent while firmware was halted may
     * need a fresh doorbell after resume=1 so stage-51 teardown cannot stall. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    AgxwQueueReRingPendingDevCtrlDoorbellLocked(Adapter);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return STATUS_SUCCESS;
}

/*
 * Establish the WDDM TDR no-DMA postcondition without releasing a single
 * VidMm allocation, UAT leaf, persistent queue heap, or initdata page. The
 * poison flags close every producer before DeviceLock waits for an in-progress
 * submit transaction. We terminalize its queue records and stop the firmware
 * worker before touching the ASC transport. Only after physical STOP proof do
 * we abandon the old scheduler epoch and retire its transient submit backing.
 *
 * RTKit quiesce is attempted for the clean protocol transition, but verified
 * ASC STOP is the final ownership boundary. A wedged firmware endpoint can
 * make the first operation fail; it cannot prevent the AP from asserting STOP
 * and reading the independent CPU-status register back. The caller must not
 * return STATUS_SUCCESS if this helper returns FALSE.
 */
static BOOLEAN AgxwQuiesceGpuDmaFailStop(
    PAGXW_ADAPTER Adapter, BOOLEAN RetainPagingTerminals)
{
    uint32_t attempt;
    uint32_t ownerMask;
    BOOLEAN workerIdle;
    BOOLEAN ascInitialized;
    BOOLEAN pmgrPhysicallyOff;
    NTSTATUS abandonStatus = STATUS_SUCCESS;

    if (Adapter == NULL) {
        return TRUE;
    }

    (VOID)InterlockedExchange(&Adapter->TdrDmaQuiesced, 0);
    (VOID)InterlockedExchange(&Adapter->TdrFirmwareHalted, 0);
    (VOID)InterlockedExchange(&Adapter->TdrInPlaceRecoveryPrepared, 0);
    (VOID)InterlockedExchange(&Adapter->TdrInPlaceRecoveryReady, 0);
    (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
    if (RetainPagingTerminals) {
        (VOID)InterlockedExchange(&Adapter->MailboxPoisoned, 1);
    }
    AgxwMailboxClose(Adapter);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStage,
        AGXW_LIFECYCLE_RESTART_STOP_ENTRY);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStatus, (LONG)STATUS_PENDING);
    (VOID)InterlockedExchange(&Adapter->LifecycleOwnerMask, 0);
    (VOID)InterlockedExchange(&Adapter->LifecycleOwnerPolls, 0);
    KeMemoryBarrier();
    AgxwWakeAllocationShadowWaiters(Adapter);

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    AgxwNoteFirmwareDown(Adapter);
    Adapter->FirmwareState.recovery_required = 1u;
    (VOID)AgxwQueueCompletionFailAllLocked(
        Adapter, NTASI_AGX_QUEUE_FAULT_RESET);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();

    /* A worker may already have passed its entry gate. It is allocation-free
     * and bounded; wait only for ownership of the preallocated work item, not
     * for an unbounded executive event. */
    for (attempt = 0u; attempt < AGXW_DMA_STOP_POLL_LIMIT; attempt++) {
        if ((InterlockedCompareExchange(
                 &Adapter->MailboxWorkQueued, 0, 0) &
             AGXW_MAILBOX_WORK_ACTIVE) == 0) {
            break;
        }
        KeStallExecutionProcessor(AGXW_DMA_STOP_POLL_STALL_US);
    }
    workerIdle = (InterlockedCompareExchange(
        &Adapter->MailboxWorkQueued, 0, 0) &
        AGXW_MAILBOX_WORK_ACTIVE) == 0;

    /* A prior lifecycle failure can already have established the stronger
     * PMGR-off no-DMA state. In that state the ASC registers are not a legal
     * observation merely because retained RTKit software ownership remains.
     * Normalize bookkeeping without touching dead SGX MMIO. */
    pmgrPhysicallyOff = !Adapter->PowerDomainsAcquired &&
                        !Adapter->GpuPower.active;
    if ((!Adapter->PowerDomainsAcquired) != (!Adapter->GpuPower.active))
        return FALSE;
    ascInitialized = !pmgrPhysicallyOff &&
                     (Adapter->AscCpuStarted || Adapter->RtkitInitialized);
    if (!RetainPagingTerminals && !pmgrPhysicallyOff && workerIdle &&
        Adapter->RtkitInitialized && Adapter->RtkitTransportState.rtkit.booted) {
        /* This does not call transport_release(): retained RTKit buffers and
         * all higher firmware backing remain owned for StopDevice. Skip this
         * send on TDR fail-stop so an unresponsive IOP is never left with an
         * unconsumable A2I power message blocking retained ASC restart. */
        (VOID)ntasi_rtkit_runtime_quiesce(
            &Adapter->RtkitTransportState.rtkit);
    }
    (VOID)InterlockedExchange(&Adapter->MailboxPoisoned, 1);
    KeMemoryBarrier();

    if (ascInitialized) {
        if (RetainPagingTerminals) {
            for (attempt = 0u; attempt < AGXW_DMA_STOP_POLL_LIMIT; attempt++) {
                if (AgxwAscMailboxA2iEmpty(Adapter)) {
                    break;
                }
                KeStallExecutionProcessor(AGXW_DMA_STOP_POLL_STALL_US);
            }
        }
        if (AgxwPmgrGfxIsClockedActive(Adapter)) {
            ntasi_asc_cpu_stop(&Adapter->AscTransport);
            for (attempt = 0u; attempt < AGXW_DMA_STOP_POLL_LIMIT; attempt++) {
                if (!AgxwPmgrGfxIsClockedActive(Adapter) ||
                    !ntasi_asc_cpu_running(&Adapter->AscTransport)) {
                    break;
                }
                KeStallExecutionProcessor(AGXW_DMA_STOP_POLL_STALL_US);
            }
            /* AppleAscCore intentionally defines CPU_STATUS as diagnostic-only:
             * its STOPPED/RUNNING encoding is not a proven control contract on
             * J414s. CPU_CONTROL.START is the request register used by m1n1,
             * Linux apple.c, and ntasi_asc_cpu_stop_bounded(). A final independent
             * START-clear readback is therefore the durable physical-stop proof. */
            if (AgxwPmgrGfxIsClockedActive(Adapter) &&
                ntasi_asc_cpu_running(&Adapter->AscTransport))
                return FALSE;
        }
        Adapter->AscCpuStarted = FALSE;
    } else if (pmgrPhysicallyOff) {
        Adapter->AscCpuStarted = FALSE;
    }
    (VOID)InterlockedExchange(&Adapter->TdrDmaQuiesced, 1);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStage,
        AGXW_LIFECYCLE_RESTART_ASC_STOPPED);

    if (Adapter->RtkitInitialized) {
        /* CPU STOP is the proof that firmware has relinquished every shared
         * buffer. Record that ownership fact but deliberately do not release
         * any buffer here. */
        (VOID)ntasi_agx_rtkit_transport_mark_firmware_quiesced(
            &Adapter->RtkitTransportState);
        Adapter->RtkitTransportState.rtkit.booted = false;
    }

    /* MailboxQuiescing closed every new drain/publication attempt. Physical
     * ASC STOP is the actual no-DMA proof. Scheduler notification drains may
     * synchronously call ResetFromTimeout from DxgkCbNotifyInterrupt, and a
     * submission publication can still be unwinding after its accepted send.
     * Neither software owner may turn a proven hardware stop into VIDEO_TDR_
     * FAILURE: retain all completion/backing ledgers, leave every producer
     * poisoned, and defer logical abandonment until those owners unwind. */
    AgxwWakeAllocationShadowWaiters(Adapter);
    for (attempt = 0u; attempt < AGXW_DMA_STOP_POLL_LIMIT; attempt++) {
        ownerMask = AgxwTdrTransientOwnerMask(Adapter);
        if (ownerMask == 0u) {
            break;
        }
        KeStallExecutionProcessor(AGXW_DMA_STOP_POLL_STALL_US);
    }
    ownerMask = AgxwTdrTransientOwnerMask(Adapter);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleOwnerMask, (LONG)ownerMask);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleOwnerPolls, (LONG)attempt);
    if (ownerMask != 0u) {
        (VOID)InterlockedExchange(&Adapter->TdrDeferredAbandon, 1);
        (VOID)InterlockedExchange(
            &Adapter->LifecycleRestartStatus, (LONG)STATUS_DEVICE_BUSY);
        KeMemoryBarrier();
        return TRUE;
    }
    (VOID)InterlockedExchange(&Adapter->TdrDeferredAbandon, 0);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStage,
        AGXW_LIFECYCLE_RESTART_OWNERS_DRAINED);

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    /* ASC STOP is the stronger no-DMA proof.  Snapshot before logical
     * abandonment removes the PendingBacking ownership record used by the
     * trusted diagnostic reader. */
    (void)AgxwSubmitCaptureLastRenderTdrLocked(Adapter);
    if (Adapter->InitdataPublished) {
        /* No scheduler notification occurs here: TDR owns and discards the
         * old fence epoch. The completion layer consumes failed outcomes,
         * releases pending_submissions, and retires only per-submit backing.
         * Persistent VidMm/UAT/queue/context/VM allocations remain live. */
        abandonStatus =
            AgxwCompletionAbandonAfterDmaStopLocked(
                Adapter, RetainPagingTerminals);
    } else if (InterlockedCompareExchange(
                   &Adapter->AcceptedSubmissionCount, 0, 0) != 0) {
        abandonStatus = STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (NT_SUCCESS(abandonStatus)) {
        Adapter->InitdataPublished = FALSE;
        (VOID)InterlockedExchange(&Adapter->MailboxRingHead, 0);
        (VOID)InterlockedExchange(&Adapter->MailboxRingTail, 0);
        (VOID)InterlockedExchange(&Adapter->ApplicationRingHead, 0);
        (VOID)InterlockedExchange(&Adapter->ApplicationRingTail, 0);
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (!NT_SUCCESS(abandonStatus)) {
        /* The ledger is retry-retained by every failing abandon primitive.
         * ASC STOP has already made it impossible for firmware to observe
         * that retained state, so fail-stop remains established even when
         * bookkeeping cannot be retired in this callback. */
        (VOID)InterlockedExchange(&Adapter->TdrDeferredAbandon, 1);
        (VOID)InterlockedExchange(
            &Adapter->LifecycleRestartStatus, (LONG)abandonStatus);
        KeMemoryBarrier();
        return TRUE;
    }
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStage,
        AGXW_LIFECYCLE_RESTART_FENCES_TERMINAL);
    (VOID)InterlockedExchange(
        &Adapter->LifecycleRestartStatus, (LONG)STATUS_SUCCESS);
    KeMemoryBarrier();
    return TRUE;
}

static VOID AgxwPersistTdrPagingDiagnostics(PAGXW_ADAPTER Adapter)
{
    struct agxw_paging_diagnostics *diagnostics;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    diagnostics = ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*diagnostics),
        AGXW_PAGING_DIAGNOSTICS_TAG);
    if (diagnostics == NULL) {
        return;
    }
    AgxwCapturePagingDiagnostics(Adapter, diagnostics);
    AgxwWritePagingDiagnostics(
        Adapter->PhysicalDeviceObject, diagnostics);
    ExFreePoolWithTag(diagnostics, AGXW_PAGING_DIAGNOSTICS_TAG);
}

/* Reset and restart are separate callbacks. A completed physical stop
 * must survive the handoff without stopping the same ASC a second time.
 * Recheck all producer gates and owners again before restarting firmware. */
static BOOLEAN AgxwPhysicalStopComplete(PAGXW_ADAPTER Adapter)
{
    if (!Adapter->Started || !Adapter->HardwarePrepared ||
        Adapter->Stopping || Adapter->PnpRetainedStop ||
        Adapter->AscCpuStarted || Adapter->FirmwareBooted ||
        Adapter->InitdataPublished ||
        InterlockedCompareExchange(&Adapter->AdapterWedged, 0, 0) ||
        !InterlockedCompareExchange(&Adapter->TdrDmaQuiesced, 0, 0) ||
        InterlockedCompareExchange(&Adapter->TdrDeferredAbandon, 0, 0) ||
        InterlockedCompareExchange(&Adapter->AcceptedSubmissionCount, 0, 0) ||
        InterlockedCompareExchange(&Adapter->SubmissionPublicationInFlight, 0, 0) ||
        !InterlockedCompareExchange(&Adapter->MailboxQuiescing, 0, 0) ||
        !(InterlockedCompareExchange(&Adapter->MailboxWorkQueued, 0, 0) &
          AGXW_MAILBOX_WORK_CLOSED) ||
        !InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) ||
        !InterlockedCompareExchange(&Adapter->CompletionPoisoned, 0, 0) ||
        !InterlockedCompareExchange(&Adapter->MailboxPoisoned, 0, 0) ||
        !AgxwTdrTransientOwnersIdle(Adapter))
        return FALSE;
    return TRUE;
}

/* Finish the logical half of an already established physical fail-stop.
 *
 * CPU_CONTROL.RUN is only a run request.  Clearing and setting it does not
 * reset the ASC PC, reload GPU firmware, recreate the UAT firmware handoff or
 * establish a fresh RTKit epoch.  Consequently this helper may retry the
 * idempotent no-DMA/abandon transaction after a host owner unwinds, but it
 * must never turn the stopped retained state back into a live adapter.
 */
static NTSTATUS AgxwFinalizeTdrFailStop(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;

    /* A synchronized scheduler callback can make ResetFromTimeout defer the
     * logical abandonment while still proving physical no-DMA.  Restart is
     * allowed to finish that exact retirement once the owner unwinds. */
    if (InterlockedCompareExchange(&Adapter->LifecycleRestartStage, 0, 0) !=
            AGXW_LIFECYCLE_RESTART_FENCES_TERMINAL ||
        !AgxwPhysicalStopComplete(Adapter)) {
        if (!AgxwQuiesceGpuDmaFailStop(Adapter, TRUE))
            return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrDeferredAbandon, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) != 0) {
        /* The sticky owner/ledger fields retain the precise reason.  This
         * callback is not a retry API: BUSY could imply that the stopped ASC
         * might later become restartable, which is exactly the false promise
         * this policy removes. */
        (void)InterlockedExchange(
            &Adapter->TdrInPlaceRecoveryStage,
            AGXW_TDR_RECOVERY_STAGE_ASC_FAIL_STOP);
        KeMemoryBarrier();
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    /* Exact abandonment is complete and all producers remain poisoned.  This
     * is the strongest truthful outcome available without a platform-owned
     * GPU firmware reload/reset contract, so tell dxgkrnl recovery failed. */
    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryStage,
        AGXW_TDR_RECOVERY_STAGE_ASC_FAIL_STOP);
    KeMemoryBarrier();
    return STATUS_DEVICE_HARDWARE_ERROR;
}

_Use_decl_annotations_
static NTSTATUS AgxwSetPowerState(const PVOID MiniportDeviceContext,
                                  ULONG DeviceUid, DEVICE_POWER_STATE DevicePowerState,
                                  POWER_ACTION ActionType)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;
    BOOLEAN displayPowerWakeTransition = FALSE;
    NTSTATUS displayStatus;
    NTSTATUS transitionEndStatus;

    /* M1: a kept context is never touched again, D3 or D0 (shutdown after a
     * kept failure must not reach the fail-stop quiesce or its bugcheck). */
    if (adapter != NULL && adapter->J813UnifiedKept)
        return STATUS_SUCCESS;
    /* A lower adapter D-state is different from the embedded display child's
     * panel power policy: firmware must not be left able to DMA while the
     * platform gates GPX/AFR/GFX. Until retained-state wake is implemented,
     * use the same permanent fail-stop as TDR. The child D0 path below only
     * orders retained display work; it never powers the panel itself. */
    if (adapter != NULL && DeviceUid == DISPLAY_ADAPTER_HW_ID) {
        /* True shutdown/reboot never resumes; Hibernate, Sleep (hybrid sleep),
         * and PowerActionShutdownOff (Fast Startup / Hiberboot) cleanly halt
         * ASC, disarm G17IrqArmed, and power off PMGR_GFX without marking the
         * adapter permanently dead so D0 resume cold-restarts the GPU. */
        BOOLEAN isHardShutdown =
            (ActionType == PowerActionShutdown ||
             ActionType == PowerActionShutdownReset);
        BOOLEAN shouldPowerOffGpu =
            (ActionType == PowerActionHibernate ||
             ActionType == PowerActionShutdownOff ||
             ActionType == PowerActionSleep);
        if (DevicePowerState != PowerDeviceD0) {
            if (AgxwUsesAgx3Backend(adapter) && !isHardShutdown) {
                NTSTATUS suspendStatus =
                    AgxwG17RenderSuspend(adapter, shouldPowerOffGpu);
                if (!NT_SUCCESS(suspendStatus)) {
                    AgxwG17RenderStopThermal(adapter);
                    if (!AgxwQuiesceGpuDmaFailStop(adapter, FALSE)) {
                        KeBugCheckEx(VIDEO_TDR_FAILURE, (ULONG_PTR)adapter,
                                     (ULONG_PTR)DevicePowerState,
                                     (ULONG_PTR)suspendStatus, 0u);
                    }
                    return suspendStatus;
                }
            } else {
                if (AgxwUsesAgx3Backend(adapter)) {
                    (VOID)AgxwG17RenderSuspend(adapter, FALSE);
                    AgxwG17RenderStopThermal(adapter);
                }
                if (!AgxwQuiesceGpuDmaFailStop(adapter, FALSE)) {
                    KeBugCheckEx(VIDEO_TDR_FAILURE, (ULONG_PTR)adapter,
                                 (ULONG_PTR)DevicePowerState, 0u, 0u);
                }
            }
        } else if (AgxwUsesAgx3Backend(adapter)) {
            (VOID)AgxwG17RenderResume(adapter);
        }
    }
    if (adapter != NULL && adapter->DisplayStarted) {
        if (DeviceUid == APPLE_DISPLAY_CHILD_UID && AgxwUsesAgx3Backend(adapter)) {
            AgxwG17RenderSetDisplayOff(adapter, DevicePowerState != PowerDeviceD0);
        }
        if (DeviceUid == APPLE_DISPLAY_CHILD_UID &&
            DevicePowerState == PowerDeviceD0) {
            displayStatus =
                AgxwBeginDisplayPowerWakeTransition(adapter);
            if (!NT_SUCCESS(displayStatus)) {
                return displayStatus;
            }
            displayPowerWakeTransition = TRUE;
        }
        displayStatus = AppleDisplayLibrarySetPowerState(
            &adapter->Display, DeviceUid, DevicePowerState, ActionType);
        if (!NT_SUCCESS(displayStatus)) {
            if (displayPowerWakeTransition) {
                transitionEndStatus =
                    AgxwEndDisplayPowerWakeTransition(adapter, FALSE);
                if (!NT_SUCCESS(transitionEndStatus)) {
                    return transitionEndStatus;
                }
            }
            return displayStatus;
        }
        if (displayPowerWakeTransition) {
            /* AppleDisplay has returned after releasing DcpRuntimeLock and a
             * successful, actual child D0 has restored inherited scanout.
             * Coalesce every slot published while the worker was gated, then
             * retry only the newest exact direct present.  A successful no-op
             * with PanelPowered false must not promote deferred ownership. */
            transitionEndStatus = AgxwEndDisplayPowerWakeTransition(
                adapter,
                AppleDisplayLibraryIsPanelPowered(&adapter->Display));
            if (!NT_SUCCESS(transitionEndStatus)) {
                return transitionEndStatus;
            }
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwNotifyAcpiEvent(const PVOID MiniportDeviceContext,
                                    DXGK_EVENT_TYPE EventType, ULONG Event,
                                    PVOID Argument, PULONG AcpiFlags)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter != NULL && adapter->DisplayStarted) {
        return AppleDisplayLibraryNotifyAcpiEvent(
            &adapter->Display, EventType, Event, Argument, AcpiFlags);
    }
    if (AcpiFlags != NULL) {
        *AcpiFlags = 0;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID AgxwResetDevice(const PVOID MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter != NULL && adapter->DisplayStarted) {
        AppleDisplayLibraryResetDevice(&adapter->Display);
    }
    /* Called at bugcheck time. Must not allocate, must not wait. */
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryInterface(const PVOID MiniportDeviceContext,
                                   PQUERY_INTERFACE QueryInterface)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter != NULL && adapter->DisplayStarted) {
        return AppleDisplayLibraryQueryInterface(
            &adapter->Display, QueryInterface);
    }
    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
static VOID AgxwControlEtwLogging(BOOLEAN Enable, ULONG Flags, UCHAR Level)
{
    AGXW_UNUSED(Enable);
    AGXW_UNUSED(Flags);
    AGXW_UNUSED(Level);
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryAdapterInfoDdi(const HANDLE hAdapter,
                                        const DXGKARG_QUERYADAPTERINFO *pQueryAdapterInfo)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || pQueryAdapterInfo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!adapter->Started ||
        adapter->StartPolicy.answer_capability_queries == 0u) {
        return STATUS_DEVICE_NOT_READY;
    }
    return AgxwQueryAdapterInfo(adapter, pQueryAdapterInfo);
}

static NTSTATUS AgxwStandardAllocationGeometry(
    DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *Args,
    uint64_t *AllocationSize,
    UINT *Width,
    UINT *Height,
    D3DDDIFORMAT *Format,
    BOOLEAN *PitchAligned128)
{
    UINT width;
    UINT height;
    UINT *pitchOut = NULL;
    uint64_t pitch;
    uint64_t rows;
    BOOLEAN crossAdapter = FALSE;

    switch (Args->StandardAllocationType) {
    case D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE:
        if (Args->pCreateSharedPrimarySurfaceData == NULL) {
            return STATUS_NO_MEMORY;
        }
        width = Args->pCreateSharedPrimarySurfaceData->Width;
        height = Args->pCreateSharedPrimarySurfaceData->Height;
        *Format = Args->pCreateSharedPrimarySurfaceData->Format;
        break;
    case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE:
        if (Args->pCreateShadowSurfaceData == NULL) {
            return STATUS_NO_MEMORY;
        }
        width = Args->pCreateShadowSurfaceData->Width;
        height = Args->pCreateShadowSurfaceData->Height;
        *Format = Args->pCreateShadowSurfaceData->Format;
        pitchOut = &Args->pCreateShadowSurfaceData->Pitch;
        break;
    case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE:
        if (Args->pCreateStagingSurfaceData == NULL) {
            return STATUS_NO_MEMORY;
        }
        width = Args->pCreateStagingSurfaceData->Width;
        height = Args->pCreateStagingSurfaceData->Height;
        *Format = D3DDDIFMT_X8R8G8B8;
        pitchOut = &Args->pCreateStagingSurfaceData->Pitch;
        break;
    case D3DKMDT_STANDARDALLOCATION_GDISURFACE:
        if (Args->pCreateGdiSurfaceData == NULL) {
            return STATUS_NO_MEMORY;
        }
        width = Args->pCreateGdiSurfaceData->Width;
        height = Args->pCreateGdiSurfaceData->Height;
        *Format = Args->pCreateGdiSurfaceData->Format;
        pitchOut = &Args->pCreateGdiSurfaceData->Pitch;
        crossAdapter =
            Args->pCreateGdiSurfaceData->Type ==
                D3DKMDT_GDISURFACE_TEXTURE_CROSSADAPTER ||
            Args->pCreateGdiSurfaceData->Type ==
                D3DKMDT_GDISURFACE_TEXTURE_CPUVISIBLE_CROSSADAPTER;
        if (crossAdapter &&
            Args->pCreateGdiSurfaceData->Format == D3DDDIFMT_UNKNOWN) {
            /* A D3D12 cross-adapter heap is described as a byte buffer. */
            if (width == 0u) {
                return STATUS_NO_MEMORY;
            }
            *pitchOut = width;
            *AllocationSize = (uint64_t)width;
            if (PitchAligned128 != NULL) {
                *PitchAligned128 = FALSE;
            }
            *Width = width;
            *Height = 1u;
            return STATUS_SUCCESS;
        }
        break;
    default:
        /* GETSTANDARDALLOCATIONDRIVERDATA documents only SUCCESS and
         * NO_MEMORY.  WDDM 2.0 has no other standard allocation shape that
         * this driver can safely translate into its private contract. */
        return STATUS_NO_MEMORY;
    }

    /* AppleDisplay's proven linear scanout contract is BGRA32 with stride
     * width*4.  The same layout is used for lockable shadow/staging/GDI
     * allocations so that a later Present copy has no format-dependent pitch
     * conversion. */
    pitch = (uint64_t)width * UINT64_C(4);
    rows = (uint64_t)height;
    if (PitchAligned128 != NULL) {
        *PitchAligned128 = crossAdapter ? TRUE : FALSE;
    }
    if (crossAdapter) {
        /* Cross-adapter textures use the runtime-defined 128-byte pitch and
         * four-row height alignment. */
        pitch = (pitch + UINT64_C(127)) & ~UINT64_C(127);
        rows = (rows + UINT64_C(3)) & ~UINT64_C(3);
    }
    if (width == 0u || height == 0u || pitch > MAXULONG ||
        pitch > UINT64_MAX / rows) {
        return STATUS_NO_MEMORY;
    }
    *AllocationSize = pitch * rows;
    *Width = width;
    *Height = height;
    if (pitchOut != NULL) {
        *pitchOut = (UINT)pitch;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwGetStandardAllocationDriverDataImpl(
    const HANDLE hAdapter,
    DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *pGetStandardAllocationDriverData)
{
    struct agxw_resource_private *resourcePrivate;
    struct agxw_alloc_private *allocationPrivate;
    UINT suppliedAllocationSize;
    UINT suppliedResourceSize;
    uint64_t allocationSize;
    uint64_t standardDescriptor;
    UINT width;
    UINT height;
    D3DDDIFORMAT format;
    BOOLEAN pitchAligned128 = FALSE;
    NTSTATUS status;

    if (hAdapter == NULL || pGetStandardAllocationDriverData == NULL ||
        pGetStandardAllocationDriverData->PhysicalAdapterIndex != 0u) {
        /* This callback's documented failure is STATUS_NO_MEMORY; do not leak
         * an undocumented validation status through dxgkrnl's trusted call. */
        return STATUS_NO_MEMORY;
    }

    suppliedAllocationSize =
        pGetStandardAllocationDriverData->AllocationPrivateDriverDataSize;
    suppliedResourceSize =
        pGetStandardAllocationDriverData->ResourcePrivateDriverDataSize;
    pGetStandardAllocationDriverData->AllocationPrivateDriverDataSize =
        (UINT)sizeof(struct agxw_alloc_private);
    pGetStandardAllocationDriverData->ResourcePrivateDriverDataSize =
        (UINT)sizeof(struct agxw_resource_private);

    /* The first call is a size query.  Per the WDK contract it must not mutate
     * the standard-allocation union during this phase. */
    if (pGetStandardAllocationDriverData->pAllocationPrivateDriverData == NULL &&
        pGetStandardAllocationDriverData->pResourcePrivateDriverData == NULL) {
        return STATUS_SUCCESS;
    }
    if ((pGetStandardAllocationDriverData->pAllocationPrivateDriverData != NULL &&
         suppliedAllocationSize < sizeof(struct agxw_alloc_private)) ||
        (pGetStandardAllocationDriverData->pResourcePrivateDriverData != NULL &&
         suppliedResourceSize < sizeof(struct agxw_resource_private))) {
        return STATUS_NO_MEMORY;
    }

    status = AgxwStandardAllocationGeometry(
        pGetStandardAllocationDriverData, &allocationSize, &width, &height,
        &format, &pitchAligned128);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (agxw_standard_desc_pack(width, height, (uint32_t)format,
                                &standardDescriptor) != 0) {
        return STATUS_NO_MEMORY;
    }

    if (pGetStandardAllocationDriverData->pResourcePrivateDriverData != NULL) {
        resourcePrivate = (struct agxw_resource_private *)
            pGetStandardAllocationDriverData->pResourcePrivateDriverData;
        RtlZeroMemory(resourcePrivate, sizeof(*resourcePrivate));
        resourcePrivate->version = AGXW_RESOURCE_PRIVATE_VERSION;
        resourcePrivate->struct_size = (uint32_t)sizeof(*resourcePrivate);
        resourcePrivate->allocation_count =
            AGXW_MAX_ALLOCATIONS_PER_RESOURCE;
    }
    if (pGetStandardAllocationDriverData->pAllocationPrivateDriverData != NULL) {
        allocationPrivate = (struct agxw_alloc_private *)
            pGetStandardAllocationDriverData->pAllocationPrivateDriverData;
        RtlZeroMemory(allocationPrivate, sizeof(*allocationPrivate));
        allocationPrivate->version = AGXW_ALLOC_PRIVATE_VERSION;
        allocationPrivate->struct_size =
            (uint32_t)sizeof(*allocationPrivate);
        allocationPrivate->size = allocationSize;
        allocationPrivate->flags = AGXW_ALLOC_SHAREABLE |
            (pGetStandardAllocationDriverData->StandardAllocationType ==
                     D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE
                 ? AGXW_ALLOC_PRIMARY
                 : AGXW_ALLOC_WRITEBACK);
        /* Record the stride we just told Windows to use. Without this the KMD
         * later assumes width*4 and shears every copy of this surface. */
        if (pitchAligned128) {
            allocationPrivate->flags |= AGXW_ALLOC_PITCH_ALIGN128;
        }
        allocationPrivate->align_log2 = AGXW_PAGE_BITS;
        allocationPrivate->reserved = standardDescriptor;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwGetStandardAllocationDriverData(
    const HANDLE hAdapter,
    DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *pGetStandardAllocationDriverData)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    UINT32 pointerMask = 0u;
    UINT32 suppliedSizes = 0u;
    UINT32 returnedSizes = 0u;
    UINT32 allocationType = MAXULONG;
    enum agxw_diagnostics_persistence_reason reason;
    NTSTATUS status;

    if (pGetStandardAllocationDriverData != NULL) {
        if (pGetStandardAllocationDriverData->pAllocationPrivateDriverData !=
            NULL) {
            pointerMask |= 1u;
        }
        if (pGetStandardAllocationDriverData->pResourcePrivateDriverData !=
            NULL) {
            pointerMask |= 2u;
        }
        allocationType =
            (UINT32)pGetStandardAllocationDriverData->StandardAllocationType;
        suppliedSizes =
            (pGetStandardAllocationDriverData
                 ->AllocationPrivateDriverDataSize & UINT32_C(0xffff)) |
            ((pGetStandardAllocationDriverData
                  ->ResourcePrivateDriverDataSize & UINT32_C(0xffff)) << 16);
    }

    status = AgxwGetStandardAllocationDriverDataImpl(
        hAdapter, pGetStandardAllocationDriverData);
    reason = NT_SUCCESS(status) ? AGXW_DIAG_PERSIST_SUCCESS
                                : AGXW_DIAG_PERSIST_FAILURE;

    if (pGetStandardAllocationDriverData != NULL) {
        returnedSizes =
            (pGetStandardAllocationDriverData
                 ->AllocationPrivateDriverDataSize & UINT32_C(0xffff)) |
            ((pGetStandardAllocationDriverData
                  ->ResourcePrivateDriverDataSize & UINT32_C(0xffff)) << 16);
    }
    if (adapter != NULL && adapter->PhysicalDeviceObject != NULL) {
        (VOID)InterlockedIncrement(
            &adapter->DisplayAllocationTrace.StandardCalls);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.StandardStatus, (LONG)status);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.StandardType,
            (LONG)allocationType);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.StandardPointerMask,
            (LONG)pointerMask);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.StandardSuppliedSizes,
            (LONG)suppliedSizes);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.StandardReturnedSizes,
            (LONG)returnedSizes);
        AgxwWriteDisplayAllocationTrace(adapter, reason);
        AgxwWriteAdmissionTrace(
            adapter,
            AGXW_ADMISSION_STANDARD_ALLOCATION, pointerMask, status,
            allocationType, suppliedSizes, returnedSizes, reason);
    }
    return status;
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryDependentEngineGroup(
    const HANDLE hAdapter,
    DXGKARG_QUERYDEPENDENTENGINEGROUP *pQueryDependentEngineGroup)
{
    /* The WDDM contract includes the node being reset in this mask. Each of
     * the three nodes (3D/Compute, Video Decode, Video Encode) resets
     * independently, so a valid query returns (1 << NodeOrdinal). */
    AGXW_UNUSED(hAdapter);
    if (pQueryDependentEngineGroup == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pQueryDependentEngineGroup->NodeOrdinal >= AGXW_NODE_COUNT ||
        pQueryDependentEngineGroup->EngineOrdinal != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    pQueryDependentEngineGroup->DependentNodeOrdinalMask =
        UINT64_C(1) << pQueryDependentEngineGroup->NodeOrdinal;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwCalibrateGpuClock(
    const HANDLE hAdapter,
    UINT32 NodeOrdinal,
    UINT32 EngineOrdinal,
    DXGKARG_CALIBRATEGPUCLOCK *pClockCalibration)
{
    struct agxw_clock_calibration calibration;
    LARGE_INTEGER qpcBefore;
    LARGE_INTEGER qpcAfter;
    uint64_t counterFrequency;
    uint64_t physicalCounter;
    int status;

    if (hAdapter == NULL || pClockCalibration == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    /* AGX user/command timestamps use the architectural physical counter
     * converted into nanoseconds (the same contract as Linux Asahi GET_TIME),
     * while WDDM requires the corresponding CPU QPC value.  Bracket the one
     * CNTPCT read so the portable core can associate it with the closest
     * overflow-safe QPC midpoint.  No GPU submission or MMIO access is needed
     * and every operation is legal at this DDI's DISPATCH_LEVEL IRQL. */
    counterFrequency = (uint64_t)_ReadStatusReg(ARM64_CNTFRQ_EL0);
    qpcBefore = KeQueryPerformanceCounter(NULL);
    physicalCounter = (uint64_t)_ReadStatusReg(AGXW_ARM64_CNTPCT_EL0);
    qpcAfter = KeQueryPerformanceCounter(NULL);

    status = agxw_clock_calibrate_t6020(
        NodeOrdinal, EngineOrdinal, counterFrequency, physicalCounter,
        (uint64_t)qpcBefore.QuadPart, (uint64_t)qpcAfter.QuadPart,
        &calibration);
    switch (status) {
    case AGXW_CLOCK_OK:
        pClockCalibration->GpuFrequency = calibration.gpu_frequency_hz;
        pClockCalibration->GpuClockCounter = calibration.gpu_clock_counter;
        pClockCalibration->CpuClockCounter = calibration.cpu_clock_counter;
        return STATUS_SUCCESS;
    case AGXW_CLOCK_ERR_FREQUENCY:
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    case AGXW_CLOCK_ERR_OVERFLOW:
        return STATUS_INTEGER_OVERFLOW;
    default:
        return STATUS_INVALID_PARAMETER;
    }
}

_Use_decl_annotations_
static NTSTATUS AgxwFormatHistoryBuffer(
    const HANDLE hContext,
    DXGKARG_FORMATHISTORYBUFFER *pFormatData)
{
    struct agxw_history_format_result result;
    int status;

    if (hContext == NULL || pFormatData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Current allocations never set DXGK_ALLOCATIONINFOFLAGS::HistoryBuffer,
     * so this is an admission-complete path rather than steady-state work.
     * Keep it truthful nonetheless: should dxgkrnl supply a native 64-bit AGX
     * history buffer, copy only its timestamp array, honor multipass Offset,
     * and bound every source and destination byte in the portable core. */
    status = agxw_history_format_64(
        pFormatData->pHistoryBuffer,
        pFormatData->HistoryBufferSize,
        pFormatData->pFormattedBuffer,
        pFormatData->FormattedBufferSize,
        pFormatData->Offset,
        &result);
    if (status == AGXW_HISTORY_ERR_OUTPUT) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (status != AGXW_HISTORY_OK) {
        return STATUS_INVALID_PARAMETER;
    }

    pFormatData->NumTimestamps = result.num_timestamps;
    pFormatData->Precision.PrecisionBits = result.precision_bits;
    pFormatData->Offset = result.next_offset;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID AgxwSetStablePowerState(
    const HANDLE hAdapter,
    const DXGKARG_SETSTABLEPOWERSTATE *pArgs)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pArgs);
    /* Stable-power measurement is advisory and the DDI cannot report failure.
     * PMGR remains at its existing committed operating point. */
}

_Use_decl_annotations_
static NTSTATUS AgxwControlInterrupt(
    const HANDLE hAdapter,
    DXGK_INTERRUPT_TYPE InterruptType,
    BOOLEAN EnableInterrupt)
{
    return AgxwControlDisplayVsync(
        (PAGXW_ADAPTER)hAdapter, InterruptType, EnableInterrupt);
}

_Use_decl_annotations_
static NTSTATUS AgxwEscapeDdi(const HANDLE hAdapter,
                              const DXGKARG_ESCAPE *pEscape)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || pEscape == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!adapter->Started || adapter->StartPolicy.answer_escapes == 0u) {
        return STATUS_NOT_SUPPORTED;
    }
    return AgxwEscape(adapter, pEscape);
}

_Use_decl_annotations_
static NTSTATUS AgxwCollectDbgInfo(HANDLE hAdapter,
                                   const DXGKARG_COLLECTDBGINFO *pCollectDbgInfo)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pCollectDbgInfo);
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwGetNodeMetadata(const PVOID hAdapter, UINT NodeOrdinal,
                                    DXGKARG_GETNODEMETADATA *pGetNodeMetadata)
{
    if (pGetNodeMetadata == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    AGXW_UNUSED(hAdapter);

    NodeOrdinal &= 0xFFFFu;
    RtlZeroMemory(pGetNodeMetadata, sizeof(*pGetNodeMetadata));
    pGetNodeMetadata->GpuMmuSupported = TRUE;
    pGetNodeMetadata->IoMmuSupported = FALSE;

    switch (NodeOrdinal) {
    case AGXW_NODE_3D:
        pGetNodeMetadata->EngineType = DXGK_ENGINE_TYPE_3D;
        RtlCopyMemory(pGetNodeMetadata->FriendlyName, L"AGX 3D/Compute",
                      sizeof(L"AGX 3D/Compute"));
        return STATUS_SUCCESS;
    case AGXW_NODE_VIDEO_DECODE:
        pGetNodeMetadata->EngineType = DXGK_ENGINE_TYPE_VIDEO_DECODE;
        RtlCopyMemory(pGetNodeMetadata->FriendlyName, L"Video Decode",
                      sizeof(L"Video Decode"));
        return STATUS_SUCCESS;
    case AGXW_NODE_VIDEO_ENCODE:
        pGetNodeMetadata->EngineType = DXGK_ENGINE_TYPE_VIDEO_ENCODE;
        RtlCopyMemory(pGetNodeMetadata->FriendlyName, L"Video Encode",
                      sizeof(L"Video Encode"));
        return STATUS_SUCCESS;
    case AGXW_NODE_COPY:
        pGetNodeMetadata->EngineType = DXGK_ENGINE_TYPE_COPY;
        RtlCopyMemory(pGetNodeMetadata->FriendlyName, L"Copy",
                      sizeof(L"Copy"));
        return STATUS_SUCCESS;
    case AGXW_NODE_VIDEO_PROCESSING:
        pGetNodeMetadata->EngineType = DXGK_ENGINE_TYPE_VIDEO_PROCESSING;
        RtlCopyMemory(pGetNodeMetadata->FriendlyName, L"Video Processing",
                      sizeof(L"Video Processing"));
        return STATUS_SUCCESS;
    default:
        return STATUS_INVALID_PARAMETER;
    }
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryEngineStatus(const PVOID hAdapter,
                                      DXGKARG_QUERYENGINESTATUS *pQueryEngineStatus)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    BOOLEAN responsive = FALSE;

    if (adapter != NULL && pQueryEngineStatus != NULL &&
        AgxwNodeIsAuxiliary(pQueryEngineStatus->NodeOrdinal)) {
        responsive = adapter->Started && !adapter->Stopping &&
                     adapter->VideoNodes[pQueryEngineStatus->NodeOrdinal - 1u].Active;
    } else if (adapter != NULL && adapter->Started && !adapter->Stopping &&
        adapter->HardwarePrepared && adapter->FirmwareBooted &&
        adapter->RtkitInitialized && adapter->AscCpuStarted &&
        adapter->FirmwareState.recovery_required == 0u &&
        InterlockedCompareExchange(
            &adapter->PagingPoisoned, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &adapter->CompletionPoisoned, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &adapter->MailboxPoisoned, 0, 0) == 0) {
        responsive = TRUE;
    }
    if (pQueryEngineStatus != NULL) {
        pQueryEngineStatus->EngineStatus.Responsive = responsive;
    }
    /* dxgkrnl asks this before deciding to TDR.  If it is never called, the
     * timeout did not come through the engine-hang path at all. */
    if (adapter != NULL) {
        (void)InterlockedIncrement(&adapter->QueryEngineStatusCount);
        (void)InterlockedExchange(
            &adapter->QueryEngineStatusLastResponsive, responsive ? 1 : 0);
    }
    /* dxgkrnl consumes Responsive as the result. Failing this DDI turns an
     * observed hang into a fatal miniport contract violation. */
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwResetEngine(const PVOID hAdapter,
                                DXGKARG_RESETENGINE *pResetEngine)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pResetEngine);
    /*
     * SEAM (Stage 5): TDR. agx-recovery-core already implements the AGX
     * fault/timeout halt-resume sequence and the RecoverChannel handshake
     * (recovery.c, 370 lines, host-tested). Until it is wired, returning
     * NOT_IMPLEMENTED means a hang escalates to adapter reset rather than
     * being silently "recovered" -- which is the honest failure.
     */
    return STATUS_NOT_IMPLEMENTED;
}

/* M4 (FULL-NO-PRODUCER-FAILURES.md): which TDR handler serves this adapter.
 * The J813 unified owner never falls through to the G14 recovery below
 * (AgxwTryFullGpuRestart: retained-graph rebuild, AgxwRestartAscCpuRetained,
 * a second firmware handoff, which hangs this machine; see AgxwStartDevice),
 * whatever its session or start state: no G17 session, a failed start kept
 * until reboot, or a poisoned owner after D3. Software only: the G17 handler
 * touches no ASC and reports STATUS_SUCCESS (without a session it does
 * nothing else). Any one of the three unified-device facts is enough. */
static BOOLEAN AgxwTdrUsesG17Handler(const AGXW_ADAPTER *Adapter)
{
    if (AgxwUsesAgx3Backend(Adapter))
        return TRUE;
    return Adapter != NULL &&
           (AgxwIsUnifiedOwner(Adapter) || Adapter->J813UnifiedArmConsumed ||
            Adapter->J813UnifiedResourcesReady);
}

_Use_decl_annotations_
static NTSTATUS AgxwResetFromTimeout(const HANDLE hAdapter)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    enum agxw_tdr_reset_disposition disposition =
        AGXW_TDR_RESET_PHYSICAL_STOP;

    /* G17 render: no recovery exists. Wedge (report success, refuse all later
     * work) instead of a guaranteed 0x116; the session is faulted and kept.
     * M4: the J813 unified owner always takes this path. */
    if (AgxwTdrUsesG17Handler(adapter))
        return AgxwG17RenderTimeout(adapter, FALSE);
    if (adapter != NULL) {
        (void)InterlockedIncrement64(&adapter->SubmitResolutionScratchEpoch);
        /* Persist callback entry before any firmware/MMIO/locking work.  The
         * distinct stage plus PENDING status makes a crash inside recovery
         * distinguishable from both the previous boot's record and a helper
         * that returned normally to the final persistence point below. */
        if (AgxwDiagnosticsCountersEnabled(adapter)) {
            (void)InterlockedExchange64(
                &adapter->TdrResetEntryQpc,
                KeQueryPerformanceCounter(NULL).QuadPart);
        }
        (void)InterlockedExchange(
            &adapter->TdrInPlaceRecoveryStage,
            AGXW_TDR_RECOVERY_STAGE_RESET_ENTRY);
        (void)InterlockedExchange(
            &adapter->TdrInPlaceRecoveryLastStatus, (LONG)STATUS_PENDING);
        /* Census the outstanding scheduler fences BEFORE anything is poisoned
         * or abandoned.  This is the only point at which "what work is timing
         * out" is still answerable: every later capture runs after
         * AgxwCompletionAbandonAfterDmaStopLocked has retired the ledger,
         * which is why render_tdr_retained_backing_count reads 0 and all four
         * range copies return NOT_RETAINED.  Deliberately lock-free: this runs
         * on dxgkrnl's timeout callback and must not block behind the very
         * work that is stuck.  A torn field is acceptable in a census; an
         * empty census is itself the finding. */
        AgxwQueueCaptureTimeoutFenceCensusLocked(adapter);
        AgxwQueuePersistProgress(adapter);
        /* One callback epoch owns one frozen render record.  This also makes
         * a later TDR recapture the current rolling submission even if the
         * recovered workload has not materialized another render yet. */
        (void)InterlockedExchange(
            &adapter->SubmitRenderTdrGeneration, 0);
        /* The rolling record is frozen only at a proven firmware halt or
         * physical ASC STOP.  Both paths snapshot under DeviceLock before
         * they retire the retained submission backing. */
        KeMemoryBarrier();
        AgxwPersistTdrPagingDiagnostics(adapter);
        if (AgxwTryBenignIdleTdr(adapter)) {
            status = STATUS_SUCCESS;
            disposition = AGXW_TDR_RESET_CONTINUE_READY;
        } else {
            status = AgxwTryInPlaceTdrRecovery(adapter);
            disposition = agxw_tdr_reset_disposition_make(
                NT_SUCCESS(status) ? 1u : 0u,
                status == STATUS_DEVICE_BUSY ? 1u : 0u,
                (uint32_t)InterlockedCompareExchange(
                    &adapter->TdrInPlaceRecoveryStage, 0, 0),
                AGXW_TDR_RECOVERY_STAGE_DEFERRED_OWNERS);
        }
    }
    if (adapter != NULL &&
        disposition == AGXW_TDR_RESET_PHYSICAL_STOP) {
        BOOLEAN stopped;

        (void)InterlockedIncrement(&adapter->TdrRecoveryFallbackAttempts);
        (void)InterlockedExchange(
            &adapter->TdrInPlaceRecoveryStage,
            AGXW_TDR_RECOVERY_STAGE_PHYSICAL_STOP);
        stopped = AgxwQuiesceGpuDmaFailStop(adapter, TRUE);
        (void)InterlockedExchange(
            &adapter->TdrRecoveryFallbackStatus,
            stopped ? STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR);
        if (!stopped) {
        /* Returning an error makes dxgkrnl bugcheck anyway. If neither the
         * bounded firmware halt nor verified ASC STOP can establish the
         * mandatory no-DMA postcondition, stop here without falsely reporting
         * a reset while the coprocessor can still mutate shared memory. */
            KeBugCheckEx(VIDEO_TDR_FAILURE, (ULONG_PTR)adapter, 0u, 0u, 0u);
        }
    }
    AgxwPersistTdrPagingDiagnostics(adapter);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
/* Restart only after verified STOP and complete logical abandonment. Keep
 * scheduler admission closed through the fresh firmware and queue handoff.
 * A START readback alone cannot prove the ASC has booted a new epoch. */
static NTSTATUS AgxwTryFullGpuRestart(PAGXW_ADAPTER Adapter)
{
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (!AgxwPhysicalStopComplete(Adapter))
        return STATUS_INVALID_DEVICE_STATE;

    /* RTKit buffer release takes DeviceLock internally. */
    (void)InterlockedExchange(&Adapter->TdrInPlaceRecoveryStage,
                              AGXW_TDR_RECOVERY_STAGE_ASC_PREPARE_RTKIT);
    status = AgxwPrepareRtkitRetainedRestart(Adapter);
    if (!NT_SUCCESS(status))
        return status;
    (void)InterlockedExchange(&Adapter->TdrInPlaceRecoveryStage,
                              AGXW_TDR_RECOVERY_STAGE_ASC_REBUILD_GRAPH);
    status = AgxwFirmwareRebuildRetainedGraph(Adapter);
    if (!NT_SUCCESS(status))
        return status;

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    (void)InterlockedExchange(&Adapter->TdrInPlaceRecoveryStage,
                              AGXW_TDR_RECOVERY_STAGE_ASC_REBUILD_QUEUE);
    status = AgxwQueueRebuildRetainedFirmwareEpochLocked(Adapter);
    if (NT_SUCCESS(status)) {
        (void)InterlockedExchange(&Adapter->TdrInPlaceRecoveryStage,
                                  AGXW_TDR_RECOVERY_STAGE_ASC_REPLAY_UAT);
        status = AgxwReplayRetainedUatEpochLocked(Adapter);
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (!NT_SUCCESS(status))
        return status;

    (void)InterlockedExchange(&Adapter->TdrInPlaceRecoveryStage,
                              AGXW_TDR_RECOVERY_STAGE_ASC_MAILBOX_PROOF);
    if (Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION)
        AgxwPersistTdrPagingDiagnostics(Adapter);
    status = AgxwRestartAscCpuRetained(Adapter);
    if (!NT_SUCCESS(status))
        goto fail_closed;
    (void)InterlockedExchange(&Adapter->TdrInPlaceRecoveryStage,
                              AGXW_TDR_RECOVERY_STAGE_ASC_WAIT_UAT);
    if (Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION)
        AgxwPersistTdrPagingDiagnostics(Adapter);
    status = AgxwWaitForFreshUatFirmwareMagic(Adapter);
    if (!NT_SUCCESS(status))
        goto fail_closed;
    (void)InterlockedExchange(&Adapter->TdrInPlaceRecoveryStage,
                              AGXW_TDR_RECOVERY_STAGE_ASC_RESTART_FIRMWARE);
    status = AgxwRestartFirmwareRetained(Adapter);
    if (!NT_SUCCESS(status))
        goto fail_closed;

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    (void)InterlockedExchange(&Adapter->TdrInPlaceRecoveryStage,
                              AGXW_TDR_RECOVERY_STAGE_RESTART_PUBLISH);
    if (InterlockedCompareExchange(&Adapter->MailboxOverflow, 0, 0) ||
        InterlockedCompareExchange(&Adapter->MailboxPoisoned, 0, 0) ||
        Adapter->Stopping || !Adapter->Started) {
        status = STATUS_DEVICE_PROTOCOL_ERROR;
    } else {
        status = AgxwQueuePublishRetainedFirmwareEpochLocked(Adapter);
    }
    if (NT_SUCCESS(status)) {
        (void)InterlockedExchange(&Adapter->TdrDmaQuiesced, 0);
        (void)InterlockedExchange(&Adapter->CompletionPoisoned, 0);
        (void)InterlockedExchange(&Adapter->PagingPoisoned, 0);
        (void)InterlockedIncrement(&Adapter->TdrRecoveryFallbackSuccesses);
        (void)InterlockedExchange(&Adapter->TdrInPlaceRecoveryStage,
                                  AGXW_TDR_RECOVERY_STAGE_LIVE);
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (!NT_SUCCESS(status))
        goto fail_closed;
    AgxwMailboxOpen(Adapter);
    return STATUS_SUCCESS;

fail_closed:
    (void)InterlockedExchange(&Adapter->MailboxPoisoned, 1);
    if (Adapter->AscCpuStarted && !NT_SUCCESS(AgxwStopRestartedAscCpu(Adapter))) {
        (void)InterlockedExchange(&Adapter->TdrDmaQuiesced, 0);
        status = STATUS_DEVICE_HARDWARE_ERROR;
    }
    AgxwNoteFirmwareDown(Adapter);
    Adapter->FirmwareState.recovery_required = 1u;
    return status;
}

_Use_decl_annotations_
static NTSTATUS AgxwRestartFromTimeout(const HANDLE hAdapter)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    NTSTATUS status;
    BOOLEAN benignIdle = FALSE;
    enum agxw_tdr_restart_disposition disposition =
        AGXW_TDR_RESTART_RETRY_HALT;

    /* M4: the J813 unified owner never reaches AgxwTryFullGpuRestart. */
    if (AgxwTdrUsesG17Handler(adapter))
        return AgxwG17RenderTimeout(adapter, TRUE);

    if (adapter != NULL) {
        benignIdle = InterlockedCompareExchange(
            &adapter->TdrInPlaceRecoveryStage, 0, 0) ==
            AGXW_TDR_RECOVERY_STAGE_BENIGN_IDLE;
        /* Restart helpers include power and retained-firmware transactions.
         * Snapshot entry first so an exception or fatal failure inside either
         * path cannot leave only a stale pre-v31 registry record. */
        (void)InterlockedExchange(
            &adapter->TdrInPlaceRecoveryStage,
            AGXW_TDR_RECOVERY_STAGE_RESTART_ENTRY);
        (void)InterlockedExchange(
            &adapter->TdrRecoveryRestartStatus, (LONG)STATUS_PENDING);
        KeMemoryBarrier();
        AgxwPersistTdrPagingDiagnostics(adapter);
    }
    if (adapter != NULL && benignIdle) {
        (void)InterlockedExchange(
            &adapter->TdrInPlaceRecoveryStage,
            AGXW_TDR_RECOVERY_STAGE_LIVE);
        (void)InterlockedExchange(
            &adapter->TdrRecoveryRestartStatus, (LONG)STATUS_SUCCESS);
        KeMemoryBarrier();
        AgxwPersistTdrPagingDiagnostics(adapter);
        return STATUS_SUCCESS;
    }
    /* A ResetFromTimeout synchronized inside a notification drain closes all
     * producers but cannot abandon that owner's ledger on the same stack.
     * Restart runs after the owner unwinds: finish a still-live firmware halt
     * handshake, or finalize an already physical-stopped terminal epoch. */
    if (adapter != NULL) {
        disposition = agxw_tdr_restart_disposition_make(
            (uint32_t)InterlockedCompareExchange(
                &adapter->TdrInPlaceRecoveryReady, 0, 0),
            (uint32_t)InterlockedCompareExchange(
                &adapter->TdrDmaQuiesced, 0, 0));
    }
    if (disposition == AGXW_TDR_RESTART_RETRY_HALT) {
        status = AgxwTryInPlaceTdrRecovery(adapter);
    } else if (disposition == AGXW_TDR_RESTART_PUBLISH_READY) {
        status = STATUS_SUCCESS;
    } else {
        status = AgxwFinalizeTdrFailStop(adapter);
    }
    if (NT_SUCCESS(status))
        status = AgxwRestartInPlaceGpuEpoch(adapter);
    if (!NT_SUCCESS(status) &&
        disposition != AGXW_TDR_RESTART_FAIL_STOPPED) {
        if (adapter != NULL) {
            (void)InterlockedExchange(
                &adapter->TdrInPlaceRecoveryStage,
                AGXW_TDR_RECOVERY_STAGE_PHYSICAL_STOP);
        }
        status = AgxwFinalizeTdrFailStop(adapter);
    }
    /*
     * Last resort before a guaranteed bugcheck: try a REAL restart.
     *
     * Returning a failure from this DDI makes dxgkrnl bugcheck 0x116, so a
     * fail-stop here is fatal to the machine, not just to the adapter. The
     * retained-restart path boots the ASC and firmware again from scratch and
     * does not depend on the firmware honouring a halt, which is precisely
     * the condition that got us here. If it works the session survives; if it
     * refuses, we are no worse off and report the original error.
     */
    if (!NT_SUCCESS(status) && adapter != NULL) {
        const NTSTATUS restartStatus = AgxwTryFullGpuRestart(adapter);

        if (NT_SUCCESS(restartStatus)) {
            status = STATUS_SUCCESS;
        } else {
            /* Keep the existing fail-stop DDI policy, but persist the
             * restart error instead of replacing it with DDI success. */
            (void)InterlockedExchange(&adapter->AdapterWedged, 1);
            AgxwNoteFirmwareDown(adapter);
            (void)InterlockedExchange(
                &adapter->TdrRecoveryRestartStatus, (LONG)restartStatus);
            AgxwPersistTdrPagingDiagnostics(adapter);
            return STATUS_SUCCESS;
        }
    }
    if (adapter != NULL)
        (void)InterlockedExchange(
            &adapter->TdrRecoveryRestartStatus, (LONG)status);
    AgxwPersistTdrPagingDiagnostics(adapter);
    return status;
}

/* M1 (ruling 11): what DxgkDdiStopDeviceAndReleasePostDisplayOwnership returns
 * for a kept context. A failing status touches nothing and fills no
 * DisplayInfo; the WDK header (dispmprt.h) states no fallback. Our boots: on
 * boots 79-88 dxgkrnl called this DDI on the render adapter (FAILURE-MODEL
 * A2); the code then (35653a4:4777-4780) returned STATUS_NOT_SUPPORTED, and A5
 * records Stop, Remove and Unload following on boots 84 and 86, which
 * survived. That status is inferred from the code; it was not logged. A
 * success status here would run the software-only cancel and still fill no
 * DisplayInfo. */
#define AGXW_UNIFIED_KEPT_RELEASE_POST_STATUS STATUS_NOT_SUPPORTED

_Use_decl_annotations_
static NTSTATUS AgxwStopDeviceAndReleasePostDisplayOwnership(
    PVOID MiniportDeviceContext, D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;
    NTSTATUS status;

    if (adapter == NULL || DisplayInfo == NULL ||
        TargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    /* M1 (ruling 11): a kept context touches nothing here and fills no
     * DisplayInfo; the plain StopDevice that follows keeps it (ruling 4). */
    if (AgxwUnifiedKeepContext(adapter)) {
        if (NT_SUCCESS(AGXW_UNIFIED_KEPT_RELEASE_POST_STATUS))
            AgxwUnifiedKeepAndCancelCallbacks(adapter, FALSE);
        return AGXW_UNIFIED_KEPT_RELEASE_POST_STATUS;
    }
    /* Validate before the first destructive action.  A successful return
     * must describe a real visible target; zeroing DisplayInfo and claiming
     * success prevents BasicDisplay from adopting the POST framebuffer. */
    if (!adapter->DisplayStarted ||
        (!adapter->Display.PostDisplayOwned &&
         !adapter->Display.InheritedFallbackActive))
        return STATUS_NOT_SUPPORTED;
    /* A retained session is not a display release. Never return SUCCESS with
     * unfilled DisplayInfo or route this firmware through G14 rollback. */
    if (AgxwIsUnifiedOwner(adapter) && adapter->G17Session != NULL)
        return AgxwStopUnified(adapter, TRUE, TargetId, DisplayInfo);
    if (AgxwUsesAgx3Backend(adapter))
        return STATUS_NOT_SUPPORTED;
    status = AgxwCloseAndDrainSubmissions(adapter);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwStopGpuDevice(adapter);
    if (!NT_SUCCESS(status)) {
        AgxwReopenSubmissionsAfterReversibleStopFailure(adapter);
        return status;
    }
    AgxwVideoNodesStop(adapter);
    status = AppleDisplayLibraryStopDeviceAndReleasePostDisplayOwnership(
        &adapter->Display, TargetId, DisplayInfo);
    if (NT_SUCCESS(status)) {
        /* Take the FIFO back before we stop forwarding, or nothing drains
         * it and a level-triggered line has no consumer at all. */
        AppleDisplayLibraryArmIsrRing(&adapter->Display, FALSE);
        adapter->DisplayStarted = FALSE;
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        (VOID)agxw_lifecycle_advance_stop(
            &adapter->Lifecycle,
            AGXW_LIFECYCLE_BOUNDARY_DISPLAY_RELEASED);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
    }
    return status;
}

/* ---------------------------------------------------------------------------
 * DriverEntry
 * ------------------------------------------------------------------------- */


/*
 * Record how far DriverEntry got, into the service key we were handed.
 *
 * PnP reports a failed load as STATUS_DRIVER_UNABLE_TO_LOAD (0xC000026C)
 * whether the image never mapped at all or DriverEntry ran and returned an
 * error -- those are completely different bugs and the event log cannot tell
 * them apart. Every static difference between a loading and a non-loading
 * build was identical (imports, sections, entry point, checksum, CFG config,
 * signature), so the only way to separate them is to have DriverEntry say so
 * itself. No stage value at all after a failed boot means the image never ran.
 *
 * Flushed immediately: this box is ended with an m1n1-level reset and Windows
 * never writes the hive on a hard reset. Uses only APIs the driver already
 * imports, so it cannot itself change what the loader has to resolve.
 */
static VOID AgxwDriverEntryBreadcrumb(
    _In_ PUNICODE_STRING RegistryPath, ULONG Stage, NTSTATUS Status)
{
    OBJECT_ATTRIBUTES attributes;
    UNICODE_STRING name;
    HANDLE key = NULL;
    ULONG payload[2];

    if (RegistryPath == NULL)
        return;
    payload[0] = Stage;
    payload[1] = (ULONG)Status;
    InitializeObjectAttributes(&attributes, RegistryPath,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&key, KEY_SET_VALUE, &attributes)))
        return;
    RtlInitUnicodeString(&name, L"AgxwDriverEntryStage");
    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, payload, sizeof(payload));
    (VOID)ZwFlushKey(key);
    (VOID)ZwClose(key);
}

PDRIVER_OBJECT AgxwDriverObject = NULL;

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    DRIVER_INITIALIZATION_DATA init;

    if (DriverObject == NULL || RegistryPath == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    AgxwDriverObject = DriverObject;
    AgxwDriverEntryBreadcrumb(RegistryPath, 1u, STATUS_SUCCESS);
    AgxwDisplayVsyncScheduleInit();

    /*
     * NX POOL -- this call is what makes /DPOOL_NX_OPTIN mean anything.
     *
     * Defining POOL_NX_OPTIN alone does NOTHING. It only remaps the legacy
     * ExAllocatePoolWithTag family's NonPagedPool to NonPagedPoolNx, and only
     * once ExInitializeDriverRuntime(DrvRtPoolNxOptIn) has run. A build that
     * defines the macro without this call carries a define that reads like
     * protection while providing none -- which is worse than omitting it,
     * because the next reader believes the property holds. Task #12 caught
     * exactly that here.
     *
     * This call is defence in depth for allocations made by WDK header inlines
     * we do not control. Our OWN code is held to ExAllocatePool2 by
     * tests/check-kernel-safety.py, which is the structural guarantee; a
     * source-scan cannot see inside a header inline, so both are needed and
     * neither is redundant.
     *
     * Must be the first thing DriverEntry does: allocations before it are not
     * covered.
     */
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    AgxwDriverEntryBreadcrumb(RegistryPath, 2u, STATUS_SUCCESS);

    /* Image base and size of this load (KASLR differs per boot), flushed:
     * the hypervisor reports a crash's exception address with no module
     * list, and a later boot can only map it against this record (boot 90's
     * 0x7E). A raw kernel address must not be readable by non-admins (the
     * service key is): it goes to the Forensics subkey, recreated each load
     * with a protected DACL for SYSTEM and Administrators only, who can load
     * kernel code anyway. Kept across unload on purpose: it exists for
     * crashes. */
    {
        /* Self-relative "D:P(A;;KA;;;SY)(A;;KA;;;BA)" (72 bytes): protected
         * DACL, KEY_ALL_ACCESS for S-1-5-18 and S-1-5-32-544, no owner/group
         * (the creator's defaults apply). */
        static const ULONG forensics_sd[18] = {
            0x90040001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000014u,
            0x00340002u, 0x00000002u, 0x00140000u, 0x000f003fu, 0x00000101u,
            0x05000000u, 0x00000012u, 0x00180000u, 0x000f003fu, 0x00000201u,
            0x05000000u, 0x00000020u, 0x00000220u};
        OBJECT_ATTRIBUTES attributes;
        UNICODE_STRING name;
        HANDLE service = NULL;
        HANDLE key = NULL;
        ULONGLONG image[2];

        image[0] = (ULONGLONG)(ULONG_PTR)DriverObject->DriverStart;
        image[1] = (ULONGLONG)DriverObject->DriverSize;
        InitializeObjectAttributes(&attributes, RegistryPath,
                                   OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                                   NULL, NULL);
        if (NT_SUCCESS(ZwOpenKey(&service, KEY_CREATE_SUB_KEY,
                                 &attributes))) {
            RtlInitUnicodeString(&name, L"Forensics");
            /* An existing key keeps the DACL it was created with: delete it
             * so the one below is always the one in force. */
            InitializeObjectAttributes(
                &attributes, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                service, NULL);
            if (NT_SUCCESS(ZwOpenKey(&key, DELETE, &attributes))) {
                (VOID)ZwDeleteKey(key);
                (VOID)ZwClose(key);
                key = NULL;
            }
            InitializeObjectAttributes(
                &attributes, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                service, (PSECURITY_DESCRIPTOR)(ULONG_PTR)forensics_sd);
            if (NT_SUCCESS(ZwCreateKey(&key, KEY_SET_VALUE, &attributes, 0,
                                       NULL, REG_OPTION_NON_VOLATILE,
                                       NULL))) {
                RtlInitUnicodeString(&name, L"AgxwImageBase");
                (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, image,
                                    sizeof(image));
                (VOID)ZwFlushKey(key);
                (VOID)ZwClose(key);
            }
            (VOID)ZwClose(service);
        }
    }

    RtlZeroMemory(&init, sizeof(init));

    /* AppleAgxWddm.h pins this macro before the WDK headers are included, so
     * both this value and DRIVER_INITIALIZATION_DATA's conditional layout are
     * the WDDM 2.1 interface we actually implement. */
    init.Version = DXGKDDI_INTERFACE_VERSION;

    /* --- lifecycle and PnP --- */
    init.DxgkDdiAddDevice = AgxwAddDevice;
    init.DxgkDdiStartDevice = AgxwStartDevice;
    init.DxgkDdiStopDevice = AgxwStopDevice;
    init.DxgkDdiRemoveDevice = AgxwRemoveDevice;
    init.DxgkDdiUnload = AgxwUnload;
    init.DxgkDdiDispatchIoRequest = AgxwDispatchIoRequest;
    init.DxgkDdiInterruptRoutine = AgxwInterruptRoutine;
    init.DxgkDdiDpcRoutine = AgxwDpcRoutine;
    init.DxgkDdiQueryChildRelations = AgxwQueryChildRelations;
    init.DxgkDdiQueryChildStatus = AgxwQueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = AgxwQueryDeviceDescriptor;
    init.DxgkDdiSetPowerState = AgxwSetPowerState;
    init.DxgkDdiNotifyAcpiEvent = AgxwNotifyAcpiEvent;
    init.DxgkDdiResetDevice = AgxwResetDevice;
    init.DxgkDdiQueryInterface = AgxwQueryInterface;
    init.DxgkDdiControlEtwLogging = AgxwControlEtwLogging;
    init.DxgkDdiQueryAdapterInfo = AgxwQueryAdapterInfoDdi;
    init.DxgkDdiEscape = AgxwEscapeDdi;
    init.DxgkDdiCollectDbgInfo = AgxwCollectDbgInfo;
    init.DxgkDdiGetScanLine = AgxwGetScanLine;
    init.DxgkDdiControlInterrupt = AgxwControlInterrupt;
    init.DxgkDdiStopDeviceAndReleasePostDisplayOwnership =
        AgxwStopDeviceAndReleasePostDisplayOwnership;
    init.DxgkDdiSetPointerPosition = AgxwSetPointerPosition;
    init.DxgkDdiSetPointerShape = AgxwSetPointerShape;
    init.DxgkDdiIsSupportedVidPn = AgxwIsSupportedVidPn;
    init.DxgkDdiRecommendFunctionalVidPn = AgxwRecommendFunctionalVidPn;
    init.DxgkDdiEnumVidPnCofuncModality = AgxwEnumVidPnCofuncModality;
    init.DxgkDdiSetVidPnSourceAddress = AgxwSetVidPnSourceAddressDdi;
    /* Multi-plane overlay. DWM refuses a flip-model composition target for an
     * adapter without it and falls back to blt presents, which is what every
     * measurement so far has shown (FLIP_PRESENT entry=0, CDD_PRESENT blt=N).
     * The implementation accepts exactly one unscaled RGB plane and routes it
     * to the same scanout flip queue the legacy DDI uses. */
    /* Do not publish the WDDM 2.0 *2 revision on this WDDM 2.1 adapter.  That
     * ABI has no PresentId and our exact retirement implementation is the
     * base type-7 path plus the WDDM 2.1 MPO3/type-10 path below. */
    /* The BASE revision is the pair a 0x6003 table actually exposes to
     * dxgkrnl below the rev-2/rev-3 revisions, and it was NULL while the caps
     * claimed SupportMultiPlaneOverlay: measured 0.1.590, mpo_check_count 0
     * on a live desktop -- no MPO revision was ever consulted and every DWM
     * present arrived as a blt.  Registering it is what makes the claimed
     * cap answerable at this DDI version; if the OS still never asks, the
     * v89 mpo_check21_count stays 0 and the blt gate lives further up. */
    init.DxgkDdiCheckMultiPlaneOverlaySupport =
        AgxwCheckMultiPlaneOverlaySupport;
    init.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay =
        AgxwSetVidPnSourceAddressWithMultiPlaneOverlayDdi;
    /* MPO3 is the revision modern dxgkrnl actually calls, and it exists only
     * from WDDM 2.1 -- which is the entire reason AGXW_DDI_INTERFACE_VERSION
     * is 0x6003. */
    init.DxgkDdiCheckMultiPlaneOverlaySupport3 =
        AgxwCheckMultiPlaneOverlaySupport3;
    init.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3 =
        AgxwSetVidPnSourceAddressWithMultiPlaneOverlay3Ddi;
    init.DxgkDdiPostMultiPlaneOverlayPresent =
        AgxwPostMultiPlaneOverlayPresent;
    init.DxgkDdiSetVidPnSourceVisibility =
        AgxwSetVidPnSourceVisibility;
    init.DxgkDdiCommitVidPn = AgxwCommitVidPn;
    init.DxgkDdiUpdateActiveVidPnPresentPath =
        AgxwUpdateActiveVidPnPresentPath;
    init.DxgkDdiRecommendMonitorModes = AgxwRecommendMonitorModes;
    init.DxgkDdiQueryVidPnHWCapability = AgxwQueryVidPnHWCapability;
    /* The remaining two WDDM 2.1 display DDIs.  Both answer "no extra
     * capability" for the one fixed internal panel; see AppleAgxWddmDisplay.c
     * for why claiming otherwise would reach the user as a wrong desktop
     * rather than as an error. */
    init.DxgkDdiControlModeBehavior = AgxwControlModeBehavior;
    init.DxgkDdiUpdateMonitorLinkInfo = AgxwUpdateMonitorLinkInfo;
    init.DxgkDdiSystemDisplayEnable = AgxwSystemDisplayEnable;
    init.DxgkDdiSystemDisplayWrite = AgxwSystemDisplayWrite;

    /* --- device and context --- */
    init.DxgkDdiCreateDevice = AgxwCreateDevice;
    init.DxgkDdiDestroyDevice = AgxwDestroyDevice;
    init.DxgkDdiCreateContext = AgxwCreateContext;
    init.DxgkDdiDestroyContext = AgxwDestroyContext;
    init.DxgkDdiCreateProcess = AgxwCreateProcess;
    init.DxgkDdiDestroyProcess = AgxwDestroyProcess;
    init.DxgkDdiGetRootPageTableSize = AgxwGetRootPageTableSize;
    init.DxgkDdiSetRootPageTable = AgxwSetRootPageTable;

    /* --- memory manager --- */
    init.DxgkDdiCreateAllocation = AgxwCreateAllocation;
    init.DxgkDdiDestroyAllocation = AgxwDestroyAllocation;
    /* Standard and cross-adapter resources retain exact linear geometry so
     * dxgkrnl can validate/open them before the Stage-4 AppleDisplay bridge
     * consumes the same allocation. */
    init.DxgkDdiDescribeAllocation = AgxwDescribeAllocation;
    init.DxgkDdiGetStandardAllocationDriverData =
        AgxwGetStandardAllocationDriverData;
    init.DxgkDdiBuildPagingBuffer = AgxwBuildPagingBuffer;
    init.DxgkDdiOpenAllocation = AgxwOpenAllocation;
    init.DxgkDdiCloseAllocation = AgxwCloseAllocation;
    /* WDDM 2.1.  One memory segment means a post-creation retarget can only
     * ever be a no-op or a request for a segment that does not exist. */
    init.DxgkDdiValidateUpdateAllocationProperty =
        AgxwValidateUpdateAllocationProperty;

    /* --- execution --- */
    init.DxgkDdiPatch = AgxwPatch;
    init.DxgkDdiSubmitCommand = AgxwSubmitCommand;
    init.DxgkDdiSubmitCommandVirtual = AgxwSubmitCommandVirtual;
    init.DxgkDdiPreemptCommand = AgxwPreemptCommand;
    init.DxgkDdiRender = AgxwRender;
    init.DxgkDdiPresent = AgxwPresentDdi;
    init.DxgkDdiQueryCurrentFence = AgxwQueryCurrentFence;

    /* --- scheduling, nodes, TDR --- */
    init.DxgkDdiGetNodeMetadata = AgxwGetNodeMetadata;
    init.DxgkDdiQueryEngineStatus = AgxwQueryEngineStatus;
    init.DxgkDdiQueryDependentEngineGroup =
        AgxwQueryDependentEngineGroup;
    init.DxgkDdiResetEngine = AgxwResetEngine;
    init.DxgkDdiResetFromTimeout = AgxwResetFromTimeout;
    init.DxgkDdiRestartFromTimeout = AgxwRestartFromTimeout;
    init.DxgkDdiCalibrateGpuClock = AgxwCalibrateGpuClock;
    init.DxgkDdiFormatHistoryBuffer = AgxwFormatHistoryBuffer;
    init.DxgkDdiSetStablePowerState = AgxwSetStablePowerState;

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
    /* Inert at the 0x6003 pin.  Present so that raising
     * AGXW_DDI_INTERFACE_VERSION to 0x700A is a one-number change: the last
     * attempt at 2.2 failed to load precisely because this block was empty.
     * GetMultiPlaneOverlayCaps is the capability the uplift is FOR; the rest
     * refuse, which is what a driver without hardware scheduling owes the OS
     * (see AppleAgxWddmHwSched.c). */
    init.DxgkDdiGetMultiPlaneOverlayCaps = AgxwGetMultiPlaneOverlayCaps;
    init.DxgkDdiGetPostCompositionCaps = AgxwGetPostCompositionCaps;
    init.DxgkDdiCreateHwContext = AgxwCreateHwContext;
    init.DxgkDdiDestroyHwContext = AgxwDestroyHwContext;
    init.DxgkDdiCreateHwQueue = AgxwCreateHwQueue;
    init.DxgkDdiDestroyHwQueue = AgxwDestroyHwQueue;
    init.DxgkDdiSubmitCommandToHwQueue = AgxwSubmitCommandToHwQueue;
    init.DxgkDdiSwitchToHwContextList = AgxwSwitchToHwContextList;
    init.DxgkDdiResetHwEngine = AgxwResetHwEngine;
    init.DxgkDdiCreatePeriodicFrameNotification =
        AgxwCreatePeriodicFrameNotification;
    init.DxgkDdiDestroyPeriodicFrameNotification =
        AgxwDestroyPeriodicFrameNotification;
#endif /* DXGKDDI_INTERFACE_VERSION_WDDM2_2 */

    /*
     * Deliberately left NULL by the RtlZeroMemory above:
     *
     *  - Direct DART scanout is a later optimization of the registered
     *    SetVidPnSourceAddress path. Its current implementation copies the
     *    resident linear primary into the inherited framebuffer, then reports
     *    CRTC_VSYNC with the exact PrimaryAddress. That is slower but keeps
     *    the WDDM flip/retirement contract truthful for first deployment.
     *  - SetPalette -- the only advertised source mode is 32-bpp.
     *  - The legacy overlay family (CreateOverlay/UpdateOverlay/FlipOverlay).
     *    Multi-plane overlay above supersedes it and is what DWM uses.
     *  - Everything in the WDDM 2.2 block, which this revision has no members
     *    for: the hardware-scheduling family and the periodic frame
     *    notifications are already written as refusals in
     *    AppleAgxWddmHwSched.c, and DxgkDdiGetMultiPlaneOverlayCaps /
     *    DxgkDdiGetPostCompositionCaps in AppleAgxWddmDisplay.c, all behind a
     *    DXGKDDI_INTERFACE_VERSION_WDDM2_2 guard.  DxgkDdiSetTimingsFromVidPn
     *    is deliberately NOT among them: registering it moves dxgkrnl off
     *    DxgkDdiCommitVidPn onto a different mode-set contract, and that has
     *    to be designed against a measured boot rather than guessed.
     *  - The WDDM 3.x native-fence, doorbell, live-migration and dirty-tracking
     *    families. We report WDDM 2.1.
     */

    AgxwDriverEntryBreadcrumb(RegistryPath, 3u, STATUS_SUCCESS);
    {
        NTSTATUS dxgkStatus =
            DxgkInitialize(DriverObject, RegistryPath, &init);

        AgxwDriverEntryBreadcrumb(RegistryPath, 4u, dxgkStatus);
        return dxgkStatus;
    }
}
