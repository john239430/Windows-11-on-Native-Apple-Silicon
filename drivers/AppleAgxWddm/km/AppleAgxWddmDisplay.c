/* SPDX-License-Identifier: MIT */
/*
 * Full-WDDM scanout bridge.
 *
 * AppleDisplay remains the one DCP/VidPN implementation.  This file owns the
 * piece a KMDOD never needed: converting SetVidPnSourceAddress's VidMm
 * allocation into an AppleDisplay v3 DART scanout.  SetVidPnSourceAddress is
 * a DIRQL producer only: it retains the allocation and publishes one immutable
 * entry to a preallocated FIFO.  A PASSIVE worker snapshots the exact
 * AGX-visible 16-KiB leaves, maps them into both display DARTs, and submits a
 * v3 swap.  Neither the allocation nor a fragmented fallback leaf is released
 * until AppleDisplay proves exact retirement and UnmapScanout succeeds.
 *
 * The inherited-framebuffer CPU copy remains the bounded compatibility rung:
 * it is used in POST-only mode and when a successful DCP takeover reports the
 * coherent v3 "no completion / quiesce retirement" pair.  The latter matters
 * because dcpep is optional during bring-up: iBoot can own a perfectly live
 * panel even when endpoint 0x37 is unavailable.  Such a display cannot safely
 * retire direct scanout surfaces, but it can keep scanning the inherited
 * framebuffer while the AGX render path copies completed primaries into it.
 * Every malformed or internally contradictory v3 capability set still fails
 * StartDevice closed.
 */

#include "AppleAgxWddm.h"
#include "AppleAgxWddmFlipSwitch.h"
#include "agxw_agx3_boot.h"
#include "agxw_unified_snapshot_copy.h"
#include "agxw_unified_refill_origin.h"
#include "agxw_vsync_schedule.h"
#if APPLE_DISPLAY_DIRECT_SESSION
#include "AppleDisplayDirectSessionPlatform.h"
#include "AppleDcpIomfbV26Core.h"
#include "agxw_vsync_schedule.h"
#endif

#define AGXW_ARM64_CNTPCT_EL0 ARM64_SYSREG(3, 3, 14, 0, 1)

/* Why the display flip path was poisoned.  Once poisoned, every flip is
 * refused (with AGXW_FLIP_DROPS_ENABLED, 178-flips: dropped, success,
 * counted, its completion still reported) and
 * the vsync control refuses, the VidPn source is never shown again and the
 * compositor never presents -- a black desktop with no other error anywhere.
 * RESET is the initializer's deliberate "not ready yet"; a LATER value means a
 * real failure overwrote it (last write wins). */
#define AGXW_FLIP_POISON_RESET          1u
#define AGXW_FLIP_POISON_STOP           2u
#define AGXW_FLIP_POISON_NO_SLOT        3u
#define AGXW_FLIP_POISON_UNCORRELATED   4u
#define AGXW_FLIP_POISON_INCOMPAT       5u
#define AGXW_FLIP_POISON_NOT_COMPLETED  6u
#define AGXW_FLIP_POISON_OTHER          9u
/* AgxwAdmissionTrace detail (stage AGXW_ADMISSION_DISPLAY_START) when the
 * unified owner's flip start refuses its nominal interval (FP21): Arg0 the
 * period in 100 ns, Arg1 the mode refresh in mHz, Arg2 the refresh in Hz. */
#define AGXW_DISPLAY_START_DETAIL_CADENCE 0xCAD00021u


/* DXGK_SETVIDPNSOURCEADDRESS_FLAGS this driver will act on: ModeChange,
 * FlipImmediate, FlipOnNextVSync, SharedPrimaryTransition,
 * IndependentFlipExclusive -- and, from WDDM 2.1, MoveFlip (0x80).
 *
 * MoveFlip had no bit at all below 2.1, so raising the pin made a flag the OS
 * may now set arrive at a path that refuses every unrecognised bit.  Leaving
 * it out would fail those presents with AGXW_SET_ADDRESS_FLAGS, and a failed
 * present here is a black desktop with no other error -- the exact regression
 * shape this file already documents.  Acting on it is also correct rather than
 * merely safe: MoveFlip says the content is unchanged and only its address or
 * position moved, and the only thing this driver's flip does is re-point DCP
 * at the supplied PrimaryAddress.  There is a single full-screen plane whose
 * position cannot vary, so "move" and "flip" are the same operation here. */
/* MEASURED 2026-08-19: this mask was derived from the WDK's INLINE HEX COMMENTS
 * in d3dkmddi.h, which are stale from FlipStereoPreferRight onward (the header
 * labels both stereo fields 0x10, so every later bit's comment is off by one).
 * By DECLARATION ORDER the real bit positions are:
 *   0 ModeChange, 1 FlipImmediate, 2 FlipOnNextVSync, 3 FlipStereo,
 *   4 FlipStereoTemporaryMono, 5 FlipStereoPreferRight,
 *   6 SharedPrimaryTransition, 7 IndependentFlipExclusive, 8 MoveFlip.
 * So MoveFlip is 0x100 and the old 0xe7 rejected it outright, failing any flip
 * dxgkrnl tagged as a move. Admitting it is safe for the reason above: there is
 * one full-screen plane whose position cannot vary, so move and flip are the
 * same operation here. */
#define AGXW_DISPLAY_FLIP_FLAG_MASK UINT32_C(0x000001e7)
/* FlipImmediate (bit 1) and FlipOnNextVSync (bit 2). An address-set carrying
 * either follows an actual present, so its buffer holds composed pixels.
 * Everything else in the mask -- ModeChange, SharedPrimaryTransition,
 * IndependentFlipExclusive, MoveFlip -- is an ownership or topology
 * transition that promises nothing about content. */
#define AGXW_DISPLAY_FLIP_FLAG_CONTENT_PROMISED UINT32_C(0x00000006)
/* Ruling 8. Not a DXGK flag: the flip slot's recorded flags carry it when the
 * slot was filled by DxgkDdiSetVidPnSourceAddress, which refuses (with
 * AGXW_FLIP_DROPS_ENABLED, 178-flips: drops) a NULL allocation and refuses
 * one it cannot reference before it reserves a slot. dxgkrnl
 * cannot supply it (SetAddress refuses every bit outside
 * AGXW_DISPLAY_FLIP_FLAG_MASK). The recorded flags are read only here in
 * Display.c (the worker's copy into DisplayPendingPresentSetAddressFlags and
 * the cookie latch); SetAddressTrace records Args->Flags.Value, not them. */
#define AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS UINT32_C(0x40000000)
_Static_assert((AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS &
                AGXW_DISPLAY_FLIP_FLAG_MASK) == 0u,
               "the SetAddress marker overlaps a DXGK flag SetAddress accepts");
/* SetAddressTrace.SetAddressRejectReason. With AGXW_FLIP_DROPS_ENABLED
 * (178-flips) a call ending in DISPLAY_STOPPED, PUBLICATION_CLOSED, POISONED,
 * NO_SLOT or NULL_ALLOCATION returns STATUS_SUCCESS (a drop,
 * AgxwDisplayFlipDrop); the trace keeps the case as the call's detail with
 * that status. Without it (boot 178, AppleAgxWddmFlipSwitch.h) each is the
 * refusal it was at a254ea6f. */
enum agxw_set_address_reject_reason {
    AGXW_SET_ADDRESS_ACCEPTED = 0,
    AGXW_SET_ADDRESS_NULL_ARGS = 1,
    AGXW_SET_ADDRESS_SOURCE = 2,
    AGXW_SET_ADDRESS_NULL_ALLOCATION = 3,
    AGXW_SET_ADDRESS_FLAGS = 4,
    AGXW_SET_ADDRESS_FLIP_MODE = 5,
    AGXW_SET_ADDRESS_PRIVATE_DATA = 6,
    AGXW_SET_ADDRESS_NO_DPC = 7,
    AGXW_SET_ADDRESS_DISPLAY_STOPPED = 8,
    AGXW_SET_ADDRESS_PUBLICATION_CLOSED = 9,
    AGXW_SET_ADDRESS_POISONED = 10,
    AGXW_SET_ADDRESS_NO_SLOT = 11,
    AGXW_SET_ADDRESS_ALLOCATION = 12
};
#if AGXW_FLIP_DROPS_ENABLED
/* 178-flips: what AgxwDisplayFlipDropReport did with this vblank. */
#define AGXW_FLIP_DROP_REPORT_NONE 0 /* nothing: the vblank goes on as before */
#define AGXW_FLIP_DROP_REPORT_DONE 1 /* this vblank's notification was a drop's (or it waits for the next) */
#endif
/* Flip drains: 1 ms steps, bounded by AGXW_KMD_FLIP_DRAIN_MS (5 s) on the
 * interrupt clock (stage B 3e; AgxwDisplayDrainZero). */
#define AGXW_DISPLAY_FLIP_DRAIN_MS 1
#define AGXW_DISPLAY_PUBLICATION_CLOSED ((LONG)0x80000000u)
#define AGXW_DISPLAY_PUBLICATION_COUNT_MASK ((LONG)0x7fffffffu)
#define AGXW_DISPLAY_NATIVE_PAGE_SIZE UINT64_C(16384)
/* How many flip-worker passes a never-written primary may hold the panel on
 * its previous frame before it is published anyway.
 *
 * This is a PASS COUNT and must stay one. It was briefly a two-second
 * interrupt-time deadline, on the reasoning that a pass count has no fixed
 * relationship to how long a first render takes. That reasoning was right and
 * the change was still wrong: holding does not park the worker, it breaks the
 * dequeue loop and the worker re-arms immediately, so the pass count was also
 * the only thing bounding the spin. On a two-second deadline the worker span
 * 90,121 times per episode instead of 8 -- measured on 0.1.715 as
 * DISPLAY_FIRST_FRAME held=90121 against held=16 on 0.1.714 -- which starved
 * the completion path badly enough to poison paging, and a poisoned firmware
 * gates the ISR so the level-triggered mailbox FIFO never drains: 1,573,520
 * interrupt entries against 244 claims, and a desktop that never drew LogonUI.
 *
 * Bounding the hold by TIME needs the worker to actually sleep for that time
 * first. Until it does, passes are the honest bound. */
#define AGXW_DISPLAY_FIRST_FRAME_HOLD_TICKS 8u

#define AGXW_DISPLAY_MAX_OUTSTANDING_PRESENTS 1u
#define AGXW_DISPLAY_THREAD_TAG 'T41D'

typedef struct _AGXW_DISPLAY_THREAD_STATE {
    PAGXW_ADAPTER Adapter;
    KEVENT WakeEvent;
    KDPC WakeDpc;
    PKTHREAD ThreadObject;
    volatile LONG Running;
    volatile LONG Stop;
    volatile LONG FlipWake;
    volatile LONG VsyncWake;
    KEVENT VsyncWakeEvent;
    PKTHREAD VsyncThreadObject;
    volatile LONG VsyncRunning;
    volatile LONG VsyncStop;
} AGXW_DISPLAY_THREAD_STATE, *PAGXW_DISPLAY_THREAD_STATE;

static const GUID AgxwDisplayGpuInterfaceV3Guid =
    APPLE_DISPLAY_GPU_INTERFACE_V3_GUID_INITIALIZER;

static VOID AgxwDisplayFlipWorkerRun(
    _Inout_ PAGXW_ADAPTER adapter,
    _Inout_opt_ PAGXW_DISPLAY_THREAD_STATE ThreadState);
static VOID AgxwDisplayFlipWorker(_In_ PVOID Context);
static VOID AgxwDisplayResyncWorker(_In_ PVOID Context);
static VOID AgxwDisplayPresentCompletion(
    _In_opt_ PVOID Context,
    _In_ const struct apple_display_present_completion *Completion);
static VOID AgxwDisplayVsyncTimerCallback(
    _In_ PEX_TIMER Timer, _In_opt_ PVOID Context);
static VOID AgxwDisplayVsyncWorkerRun(_Inout_ PAGXW_ADAPTER adapter);
static VOID AgxwDisplayVsyncWorker(_In_ PVOID Context);
static VOID AgxwDisplayDispatchVsyncWork(_Inout_ PAGXW_ADAPTER Adapter);
static BOOLEAN AgxwDisplayLive(_In_ PAGXW_ADAPTER Adapter);
static BOOLEAN AgxwDisplayHasReadyFlip(_In_ PAGXW_ADAPTER Adapter);
static BOOLEAN AgxwDisplayHasReadyCompletion(_In_ PAGXW_ADAPTER Adapter);
static VOID AgxwDisplayFlipWakeDpc(
    _In_ PKDPC Dpc, _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1, _In_opt_ PVOID SystemArgument2);
static VOID AgxwDisplayKickFlipWorker(_Inout_ PAGXW_ADAPTER Adapter);
static NTSTATUS AgxwSetVidPnSourceAddressInternal(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_SETVIDPNSOURCEADDRESS *Args,
    _In_opt_ const AGXW_DISPLAY_MPO_STATE *MpoState);
static NTSTATUS AgxwDisplayQueueMpoPlaneDisable(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_DISPLAY_MPO_STATE *MpoState);

static VOID AgxwDisplayRecordScanoutEvent(
    _Inout_ PAGXW_ADAPTER Adapter, uint32_t Phase, ULONG64 Generation,
    _In_opt_ HANDLE Allocation, PHYSICAL_ADDRESS PrimaryAddress,
    uint64_t ScanoutPa, uint32_t ReferenceKind)
{
    LONG serial;
    struct agxw_scanout_event *event;
    uint64_t allocation = AGXW_DIAG_NO_POINTER(Allocation); /* K1 */

    serial = InterlockedIncrement(&Adapter->ScanoutEventCount);
    if (serial <= 0) {
        (void)InterlockedExchange(&Adapter->ScanoutEventCount, 1);
        serial = 1;
    }
    event = &Adapter->ScanoutEvents[
        ((uint32_t)serial - 1u) % AGXW_SCANOUT_EVENT_RING_COUNT];
    event->serial = 0u;
    event->phase = Phase;
    event->flip_generation_low = (uint32_t)Generation;
    event->flip_generation_high = (uint32_t)(Generation >> 32);
    event->allocation_low = (uint32_t)allocation;
    event->allocation_high = (uint32_t)(allocation >> 32);
    event->primary_address_low = (uint32_t)PrimaryAddress.QuadPart;
    event->primary_address_high =
        (uint32_t)((uint64_t)PrimaryAddress.QuadPart >> 32);
    event->scanout_pa_low = (uint32_t)ScanoutPa;
    event->scanout_pa_high = (uint32_t)(ScanoutPa >> 32);
    event->reference_kind = ReferenceKind;
    KeMemoryBarrier();
    (void)InterlockedExchange((volatile LONG *)&event->serial, serial);
}

/* Publication is closed across Stop/Remove. The low bits count DIRQL
 * producers that entered before quiesce atomically raised the closed bit. */
static BOOLEAN AgxwDisplayPublicationEnter(_Inout_ PAGXW_ADAPTER Adapter)
{
    LONG observed;

    for (;;) {
        observed = InterlockedCompareExchange(
            &Adapter->DisplayFlipPublicationGate, 0, 0);
        if ((observed & AGXW_DISPLAY_PUBLICATION_CLOSED) != 0 ||
            (observed & AGXW_DISPLAY_PUBLICATION_COUNT_MASK) ==
                AGXW_DISPLAY_PUBLICATION_COUNT_MASK) {
            return FALSE;
        }
        if (InterlockedCompareExchange(
                &Adapter->DisplayFlipPublicationGate, observed + 1,
                observed) == observed) {
            return TRUE;
        }
    }
}

static VOID AgxwDisplayPublicationLeave(_Inout_ PAGXW_ADAPTER Adapter)
{
    (VOID)InterlockedDecrement(&Adapter->DisplayFlipPublicationGate);
}

static PAGXW_DISPLAY_FLIP_SLOT AgxwDisplayReserveFlipSlot(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
        if (InterlockedCompareExchange(
                &Adapter->DisplayFlipSlots[index].Busy, 1, 0) == 0) {
            /* The moment this flip became the driver's problem.  Stamped on
             * reservation rather than on publication so every producer --
             * SetAddress, the MPO plane-off, the blt requeue -- is covered by
             * one site; publication follows within a few hundred cycles. */
            (VOID)InterlockedExchange64(
                &Adapter->DisplayFlipSlotQueueQpc[index],
                KeQueryPerformanceCounter(NULL).QuadPart);
            return &Adapter->DisplayFlipSlots[index];
        }
    }
    return NULL;
}

static PAGXW_DISPLAY_COMPLETION_SLOT AgxwDisplayReserveCompletionSlot(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_COMPLETION_SLOT_COUNT; index++) {
        if (InterlockedCompareExchange(
                &Adapter->DisplayCompletionSlots[index].Busy, 1, 0) == 0) {
            return &Adapter->DisplayCompletionSlots[index];
        }
    }
    return NULL;
}

/* The allocation reference is transferred into a local worker/quiesce view
 * before this reset. Clearing the slot therefore never dereferences it. */
static VOID AgxwDisplayReleaseFlipSlot(
    _Inout_ PAGXW_DISPLAY_FLIP_SLOT Slot)
{
    RtlZeroMemory(&Slot->View, sizeof(Slot->View));
    RtlZeroMemory(&Slot->PrimaryAddress, sizeof(Slot->PrimaryAddress));
    Slot->Generation = 0u;
    (VOID)InterlockedExchange(&Slot->Ready, 0);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Slot->Busy, 0);
}

static VOID AgxwDisplayReleaseCompletionSlot(
    _Inout_ PAGXW_DISPLAY_COMPLETION_SLOT Slot)
{
    RtlZeroMemory(&Slot->Completion, sizeof(Slot->Completion));
    Slot->Sequence = 0u;
    (VOID)InterlockedExchange(&Slot->Ready, 0);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Slot->Busy, 0);
}

/* The cookie rule for a finished flip, however it finishes: content-promised
 * flags, or any SetVidPnSourceAddress present on the J813 unified owner. */
static BOOLEAN AgxwDisplayFlipHasCookie(
    _In_ PAGXW_ADAPTER Adapter, _In_ ULONG Flags)
{
    return (Flags & AGXW_DISPLAY_FLIP_FLAG_CONTENT_PROMISED) != 0u ||
        (AgxwIsUnifiedOwner(Adapter) &&
         (Flags & AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS) != 0u);
}

#if AGXW_FLIP_DROPS_ENABLED
/* ------------------------------------------------------------------------
 * Compiled only with AGXW_FLIP_DROPS_ENABLED (AppleAgxWddmFlipSwitch.h; off
 * for boot 178 by the coordinator's ruling on D2-D5, the boot 2 track's).
 * 178-flips: SetVidPnSourceAddress never fails for a state the driver made
 * itself (the coordinator's shape). The refusals it replaces were the
 * display not started (after the stop), publication closed (the quiesce, or
 * a child-D0 transition), DisplayFlipPoisoned, and no free flip slot; and a
 * NULL hAllocation, which Microsoft's page for DXGKARG_SETVIDPNSOURCEADDRESS
 * describes as "If non-NULL, a handle that the display miniport driver
 * assigned to the allocation", with the duty to reprogram the hardware on
 * that case only. Such a flip is DROPPED: no slot, no reference, nothing
 * published; it is counted under its case (DisplayFlipDrops, written to the
 * driver key as AgxwFlipDropsV1 at PASSIVE), and it still completes.
 *
 * Completing it. Microsoft's page for DxgkDdiSetVidPnSourceAddress: after a
 * flip the driver "must pass the DXGK_INTERRUPT_CRTC_VSYNC interrupt type in
 * the InterruptType parameter in a call to the DxgkCbNotifyInterrupt
 * function to report the effective scan address"; for MPO the VSYNC_INFO2
 * PresentId reports "each plane's flip completion after a VSYNC occurs". A
 * dropped flip leaves the panel on what it scans, so, as for a completion
 * with the retained picture (AgxwDisplayCompleteRetained), the flip's own
 * datum -- its PrimaryAddress under the drain's latch rule, its MPO3
 * PresentId, or for a plane-off the plane disabled -- is what tells dxgkrnl
 * the flip is finished. Each is OWED: queued here, in order, with its
 * position (the generation of the newest flip accepted when it was dropped),
 * and reported by the vsync worker, one per vblank, once nothing older can
 * still complete after it (AgxwDisplayFlipDropPublishable). A newer accepted
 * flip of either kind erases nothing; a newer MPO3 completion waits behind an
 * older owed one (AgxwDisplayPublishLatchedMpoState). A NULL allocation owes
 * nothing (a zero cookie stalls every flip: the 0.1.776 capture at the
 * completion drain), nor does a drop while the display is stopped. The queue
 * is cleared at the end of every stop and at RemoveDevice, so nothing is
 * reported after our stop has returned. The vsync that reports a drop while
 * the flip path is poisoned touches no device: it is the notification to
 * dxgkrnl and its DPC only. The DDI side runs at DIRQL: interlocked
 * operations only.
 * ------------------------------------------------------------------------ */

/* The producers' exclusion: the flip DDIs (DIRQL; dxgkrnl calls them for the
 * one source one at a time, so this never spins in practice) and the clear
 * (PASSIVE). Held for a few stores only. */
static VOID AgxwDisplayFlipDropLock(_Inout_ PAGXW_ADAPTER Adapter)
{
    while (InterlockedCompareExchange(&Adapter->DisplayFlipDropWriter, 1, 0) != 0)
        YieldProcessor();
}

static VOID AgxwDisplayFlipDropUnlock(_Inout_ PAGXW_ADAPTER Adapter)
{
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Adapter->DisplayFlipDropWriter, 0);
}

/* AddDevice (AgxwInitializeDisplayFlip): the record and an empty queue. */
static VOID AgxwDisplayFlipDropInitialize(_Inout_ PAGXW_ADAPTER Adapter)
{
    RtlZeroMemory((PVOID)&Adapter->DisplayFlipDrops,
                  sizeof(Adapter->DisplayFlipDrops));
    Adapter->DisplayFlipDrops.Magic = AGXW_FLIP_DROP_RECORD_MAGIC;
    Adapter->DisplayFlipDrops.Version = AGXW_FLIP_DROP_RECORD_VERSION;
    Adapter->DisplayFlipDrops.StructSize =
        (UINT32)sizeof(Adapter->DisplayFlipDrops);
    RtlZeroMemory((PVOID)Adapter->DisplayFlipDropQueue,
                  sizeof(Adapter->DisplayFlipDropQueue));
    (VOID)InterlockedExchange(&Adapter->DisplayFlipDropHead, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipDropTail, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipDropWriter, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayMpo3PendingGeneration, 0);
}

/* The end of every stop (AgxwQuiesceDisplayFlip), RemoveDevice
 * (AgxwFinalizeDisplayFlip) and the start's publication: every owed
 * completion is cleared and counted, so none is reported after our stop has
 * returned (point 1 (d)). PASSIVE. */
static VOID AgxwDisplayFlipDropClear(_Inout_ PAGXW_ADAPTER Adapter)
{
    LONG head;
    LONG tail;
    LONG index;

    AgxwDisplayFlipDropLock(Adapter);
    head = InterlockedCompareExchange(&Adapter->DisplayFlipDropHead, 0, 0);
    tail = InterlockedCompareExchange(&Adapter->DisplayFlipDropTail, 0, 0);
    for (index = head; index != tail; index++) {
        (VOID)InterlockedExchange(
            &Adapter->DisplayFlipDropQueue[(ULONG)index % AGXW_FLIP_DROP_QUEUE_COUNT].Ready, 0);
    }
    (VOID)InterlockedExchange(&Adapter->DisplayFlipDropHead, tail);
    if (tail != head)
        (VOID)InterlockedExchangeAdd(&Adapter->DisplayFlipDrops.ClearedAtStop,
                                     tail - head);
    AgxwDisplayFlipDropUnlock(Adapter);
}

/* Drop one flip: count it, keep the poisoned case's detail, queue what
 * dxgkrnl still awaits from it. DIRQL. */
static NTSTATUS AgxwDisplayFlipDrop(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ ULONG Reason, _In_ ULONG Flags,
    _In_ LONG64 Address, _In_opt_ const AGXW_DISPLAY_MPO_STATE *MpoState)
{
    volatile LONG *counter = NULL;
    ULONG entry_flags = 0u;
    ULONG64 present_id = 0u;
    PAGXW_FLIP_DROP_ENTRY entry;
    LONG head;
    LONG tail;

    switch (Reason) {
    case AGXW_SET_ADDRESS_DISPLAY_STOPPED:
        counter = &Adapter->DisplayFlipDrops.DisplayStopped;
        break;
    case AGXW_SET_ADDRESS_PUBLICATION_CLOSED:
        counter = &Adapter->DisplayFlipDrops.PublicationClosed;
        break;
    case AGXW_SET_ADDRESS_POISONED:
        counter = &Adapter->DisplayFlipDrops.Poisoned;
        /* Which setter (F28): its reason, and the flip status it left
         * (3915 sets no reason; its status is DEVICE_PROTOCOL_ERROR). */
        (VOID)InterlockedExchange(
            &Adapter->DisplayFlipDrops.LastPoisonReason,
            InterlockedCompareExchange(&Adapter->DisplayFlipPoisonReason, 0, 0));
        (VOID)InterlockedExchange(
            &Adapter->DisplayFlipDrops.LastPoisonFlipStatus,
            InterlockedCompareExchange(&Adapter->DisplayFlipLastStatus, 0, 0));
        break;
    case AGXW_SET_ADDRESS_NO_SLOT:
        counter = &Adapter->DisplayFlipDrops.NoSlot;
        break;
    case AGXW_SET_ADDRESS_NULL_ALLOCATION:
        counter = &Adapter->DisplayFlipDrops.NullAllocation;
        break;
    default:
        break;
    }
    if (counter != NULL)
        (VOID)InterlockedIncrement(counter);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipDrops.LastReason,
                              (LONG)Reason);
    if (MpoState != NULL && MpoState->Kind != AGXW_DISPLAY_MPO_NONE &&
        !MpoState->Enabled)
        (VOID)InterlockedIncrement(&Adapter->DisplayFlipDrops.PlaneOff);
    /* Nothing owed: a NULL allocation (no surface, no cookie), or a stopped
     * display (no vertical sync is left to report in). */
    if (Reason == AGXW_SET_ADDRESS_NULL_ALLOCATION ||
        Reason == AGXW_SET_ADDRESS_DISPLAY_STOPPED)
        return STATUS_SUCCESS;
    if (MpoState != NULL && MpoState->Kind == AGXW_DISPLAY_MPO_BASE)
        entry_flags |= AGXW_FLIP_DROP_ENTRY_BASE;
    if (MpoState != NULL && MpoState->Kind == AGXW_DISPLAY_MPO3) {
        entry_flags |= AGXW_FLIP_DROP_ENTRY_MPO3;
        present_id = MpoState->PresentId;
    }
    if (MpoState != NULL && MpoState->Kind != AGXW_DISPLAY_MPO_NONE &&
        !MpoState->Enabled)
        entry_flags |= AGXW_FLIP_DROP_ENTRY_PLANE_OFF;
    else if (AgxwDisplayFlipHasCookie(Adapter, Flags))
        entry_flags |= AGXW_FLIP_DROP_ENTRY_COOKIE;
    if ((entry_flags & (AGXW_FLIP_DROP_ENTRY_COOKIE |
                        AGXW_FLIP_DROP_ENTRY_PLANE_OFF)) == 0u &&
        present_id == 0u)
        return STATUS_SUCCESS;
    AgxwDisplayFlipDropLock(Adapter);
    head = InterlockedCompareExchange(&Adapter->DisplayFlipDropHead, 0, 0);
    tail = InterlockedCompareExchange(&Adapter->DisplayFlipDropTail, 0, 0);
    if ((ULONG)(tail - head) >= AGXW_FLIP_DROP_QUEUE_COUNT) {
        /* F38: the caps bound what can be owed (MaxQueuedFlipOnVSync 3,
         * MaxQueuedMultiPlaneOverlayFlipVSync 1) below this; counted. */
        (VOID)InterlockedIncrement(&Adapter->DisplayFlipDrops.Overflow);
        AgxwDisplayFlipDropUnlock(Adapter);
        return STATUS_SUCCESS;
    }
    entry = &Adapter->DisplayFlipDropQueue[(ULONG)tail % AGXW_FLIP_DROP_QUEUE_COUNT];
    entry->Flags = entry_flags;
    entry->Position = InterlockedCompareExchange64(&Adapter->DisplayFlipGeneration, 0, 0);
    entry->Cookie = Address;
    entry->PresentId = present_id;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&entry->Ready, 1);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipDropTail, tail + 1);
    (VOID)InterlockedIncrement(&Adapter->DisplayFlipDrops.Queued);
    AgxwDisplayFlipDropUnlock(Adapter);
    return STATUS_SUCCESS;
}

/* A completion is owed and the poison is not the stop's: the vsync runs for
 * it although the flip path is poisoned (point 1 (b)). The stop's poison is
 * told by publication closed, not by the reason: the start clears the
 * poison and not its reason, and the protocol-error setter sets none, so a
 * reason of STOP can outlive its stop (F18b). */
static BOOLEAN AgxwDisplayFlipDropPending(_In_ PAGXW_ADAPTER Adapter)
{
    return InterlockedCompareExchange(&Adapter->DisplayFlipDropTail, 0, 0) !=
            InterlockedCompareExchange(&Adapter->DisplayFlipDropHead, 0, 0) &&
        (InterlockedCompareExchange(&Adapter->DisplayFlipPublicationGate, 0, 0) &
         AGXW_DISPLAY_PUBLICATION_CLOSED) == 0;
}

/* TRUE when an owed completion older than the flip of generation Generation
 * is still unreported. The queue is in position order, so its head says. */
static BOOLEAN AgxwDisplayFlipDropOwedBefore(
    _In_ PAGXW_ADAPTER Adapter, _In_ LONG64 Generation)
{
    LONG head = InterlockedCompareExchange(&Adapter->DisplayFlipDropHead, 0, 0);
    const AGXW_FLIP_DROP_ENTRY *entry;

    if (head == InterlockedCompareExchange(&Adapter->DisplayFlipDropTail, 0, 0))
        return FALSE;
    entry = &Adapter->DisplayFlipDropQueue[(ULONG)head % AGXW_FLIP_DROP_QUEUE_COUNT];
    return InterlockedCompareExchange((volatile LONG *)&entry->Ready, 0, 0) != 0 &&
        entry->Position < Generation;
}

/* AgxwFlipDropsV1 to the driver key. PASSIVE only; anywhere else it does
 * nothing (F9). */
static VOID AgxwDisplayFlipDropWriteEvidence(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ BOOLEAN Flush)
{
    struct agxw_flip_drop_record record;
    HANDLE key = NULL;
    UNICODE_STRING name;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    (VOID)InterlockedIncrement(&Adapter->DisplayFlipDrops.Writes);
    RtlCopyMemory(&record, (const VOID *)&Adapter->DisplayFlipDrops,
                  sizeof(record));
    record.Magic = AGXW_FLIP_DROP_RECORD_MAGIC;
    record.Version = AGXW_FLIP_DROP_RECORD_VERSION;
    record.StructSize = (UINT32)sizeof(record);
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(
            Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
            KEY_SET_VALUE, &key)))
        return;
    RtlInitUnicodeString(&name, AGXW_FLIP_DROP_RECORD_VALUE_NAME);
    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, &record,
                        (ULONG)sizeof(record));
    if (Flush)
        (VOID)ZwFlushKey(key);
    ZwClose(key);
}
#endif /* AGXW_FLIP_DROPS_ENABLED */

static VOID AgxwDisplayFreeSurfaceStorage(
    _Inout_ PAGXW_DISPLAY_SCANOUT_SURFACE Surface)
{
    if (Surface->PhysicalPages != NULL) {
        ExFreePoolWithTag(Surface->PhysicalPages, AGXW_POOL_TAG);
    }
    if (Surface->PhysicalReferences != NULL) {
        ExFreePoolWithTag(Surface->PhysicalReferences, AGXW_POOL_TAG);
    }
    RtlZeroMemory(Surface, sizeof(*Surface));
}

static VOID AgxwDisplaySurfaceSetActive(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ PAGXW_DISPLAY_SCANOUT_SURFACE Surface,
    _In_ BOOLEAN Active)
{
    if (Adapter == NULL || Surface == NULL || Surface->Allocation == NULL)
        return;
    AgxwDisplaySetAllocationScanoutActive(Adapter, Surface->Allocation, Active);
}

static VOID AgxwDisplayReleaseSurfacePages(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DISPLAY_SCANOUT_SURFACE Surface)
{
    HANDLE allocation = Surface->Allocation;

    if (Adapter->DisplayCurrentScanoutSurface == Surface) {
        Adapter->DisplayCurrentScanoutSurface = NULL;
        AgxwDisplaySurfaceSetActive(Adapter, Surface, FALSE);
    }

    if (Surface->PhysicalReferenceCount != 0u) {
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        AgxwDereferenceDisplayPhysicalPagesLocked(
            Adapter, Surface->PhysicalReferences,
            Surface->PhysicalReferenceCount);
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
        Surface->PhysicalReferenceCount = 0u;
    }
    Surface->Allocation = NULL;
    Surface->Handle = NULL;
    Surface->InUse = FALSE;
    Surface->CleanupOnly = FALSE;
    if (Surface >= &Adapter->DisplayScanoutSurfaces[0] &&
        Surface < &Adapter->DisplayScanoutSurfaces[AGXW_DISPLAY_SCANOUT_SURFACE_COUNT]) {
        ULONG surfIdx = (ULONG)(Surface - &Adapter->DisplayScanoutSurfaces[0]);
        RtlZeroMemory(&Adapter->DisplaySurfaceColorCache[surfIdx],
                      sizeof(Adapter->DisplaySurfaceColorCache[surfIdx]));
    }
    if (allocation != NULL) {
        AgxwDereferenceDisplayAllocation(Adapter, allocation);
    }
}

static VOID AgxwDisplayDereferenceV3(_Inout_ PAGXW_ADAPTER Adapter)
{
    if (InterlockedExchange(
            &Adapter->DisplayScanoutInterfaceReferenced, 0) != 0 &&
        Adapter->DisplayScanoutInterface.InterfaceHeader
                .InterfaceDereference != NULL) {
        Adapter->DisplayScanoutInterface.InterfaceHeader
            .InterfaceDereference(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context);
    }
    RtlZeroMemory(&Adapter->DisplayScanoutInterface,
                  sizeof(Adapter->DisplayScanoutInterface));
    RtlZeroMemory(&Adapter->DisplayScanoutCaps,
                  sizeof(Adapter->DisplayScanoutCaps));
}

static KDEFERRED_ROUTINE AgxwDisplayParkDpc;
/* Part 4: the coalesce ends the park of a flip it releases. */
static VOID AgxwDisplayEndPark(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ ULONG64 Generation,
    _In_ enum agxw_display_park_end How);

#define AGXW_DISPLAY_SNAPSHOT_TEL_TAG 'TDgA'

typedef struct _AGXW_DISPLAY_SNAPSHOT_TELEMETRY {
    PAGXW_ADAPTER Adapter;
    KSPIN_LOCK Lock;
    WORK_QUEUE_ITEM WorkItem;
    volatile LONG WorkQueued;
    volatile LONG Stopping;
    BOOLEAN HaveV1;
    BOOLEAN HaveV2;
    struct agxw_unified_snapshot_copy_v1 V1;
    struct agxw_unified_refill_origin_v1 Origin1;
    struct agxw_unified_refill_origin_v2 Origin2;
    struct agxw_unified_snapshot_copy_v2 V2;
} AGXW_DISPLAY_SNAPSHOT_TELEMETRY, *PAGXW_DISPLAY_SNAPSHOT_TELEMETRY;

static VOID AgxwDisplaySnapshotTelemetryWorker(_In_ PVOID Context)
{
    PAGXW_DISPLAY_SNAPSHOT_TELEMETRY tel =
        (PAGXW_DISPLAY_SNAPSHOT_TELEMETRY)Context;

    if (tel == NULL)
        return;
    for (;;) {
        BOOLEAN do_v1 = FALSE;
        BOOLEAN do_v2 = FALSE;
        struct agxw_unified_snapshot_copy_v1 v1;
        struct agxw_unified_refill_origin_v1 o1;
        struct agxw_unified_refill_origin_v2 o2;
        struct agxw_unified_snapshot_copy_v2 v2;
        KIRQL old_irql;

        KeAcquireSpinLock(&tel->Lock, &old_irql);
        if (InterlockedCompareExchange(&tel->Stopping, 0, 0) != 0 ||
            (!tel->HaveV1 && !tel->HaveV2)) {
            tel->HaveV1 = FALSE;
            tel->HaveV2 = FALSE;
            (VOID)InterlockedExchange(&tel->WorkQueued, 0);
            KeReleaseSpinLock(&tel->Lock, old_irql);
            return;
        }
        do_v1 = tel->HaveV1;
        do_v2 = tel->HaveV2;
        if (do_v1) {
            v1 = tel->V1;
            o1 = tel->Origin1;
            o2 = tel->Origin2;
        }
        if (do_v2)
            v2 = tel->V2;
        tel->HaveV1 = FALSE;
        tel->HaveV2 = FALSE;
        KeReleaseSpinLock(&tel->Lock, old_irql);

        if (tel->Adapter != NULL &&
            tel->Adapter->PhysicalDeviceObject != NULL) {
            HANDLE key = NULL;
            if (NT_SUCCESS(IoOpenDeviceRegistryKey(
                    tel->Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
                    KEY_SET_VALUE, &key))) {
                UNICODE_STRING name;
                if (do_v1) {
                    RtlInitUnicodeString(&name, L"AgxwSnapshotCopyV1");
                    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, &v1, sizeof(v1));
                    RtlInitUnicodeString(&name, L"AgxwRefillOriginV1");
                    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, &o1, sizeof(o1));
                    RtlInitUnicodeString(&name, L"AgxwRefillOriginV2");
                    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, &o2, sizeof(o2));
                }
                if (do_v2) {
                    RtlInitUnicodeString(&name, L"AgxwSnapshotCopyV2");
                    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, &v2, sizeof(v2));
                }
                ZwClose(key);
            }
        }
    }
}

static BOOLEAN AgxwDisplayDrainZero(PAGXW_ADAPTER Adapter, volatile LONG *Value, LONG Mask);

VOID AgxwDisplayQuiesceSnapshotTelemetry(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ BOOLEAN FreeState)
{
    PAGXW_DISPLAY_SNAPSHOT_TELEMETRY tel;

    if (Adapter == NULL)
        return;
    tel = (PAGXW_DISPLAY_SNAPSHOT_TELEMETRY)Adapter->DisplaySnapshotTelemetry;
    if (tel == NULL)
        return;
    (VOID)InterlockedExchange(&tel->Stopping, 1);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (!AgxwDisplayDrainZero(Adapter, &tel->WorkQueued, -1))
        return;
    if (FreeState) {
        Adapter->DisplaySnapshotTelemetry = NULL;
        ExFreePoolWithTag(tel, AGXW_DISPLAY_SNAPSHOT_TEL_TAG);
    }
}

static BOOLEAN AgxwDisplayServiceThreadVsync(
    _Inout_ PAGXW_DISPLAY_THREAD_STATE ThreadState)
{
    if (InterlockedExchange(&ThreadState->VsyncWake, 0) == 0)
        return FALSE;
    AgxwDisplayVsyncWorkerRun(ThreadState->Adapter);
    return TRUE;
}

static VOID AgxwDisplayVsyncThreadMain(_In_ PVOID StartContext)
{
    PAGXW_DISPLAY_THREAD_STATE thread_state =
        (PAGXW_DISPLAY_THREAD_STATE)StartContext;

    /* Dedicated priority-24 VSync thread so CRTC_VSYNC notifications to DWM
     * are never stalled behind AgxwDisplayFlipWorkerRun waiting on DeviceLock
     * or synchronous DCP swaps. */
    (VOID)KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 8);

    for (;;) {
        (VOID)KeWaitForSingleObject(
            &thread_state->VsyncWakeEvent, Executive, KernelMode, FALSE, NULL);
        while (AgxwDisplayServiceThreadVsync(thread_state)) {
            /* Drain coalesced VSync wakes. */
        }
        if (InterlockedCompareExchange(&thread_state->VsyncStop, 0, 0) != 0)
            break;
    }
    (VOID)InterlockedExchange(&thread_state->VsyncRunning, 0);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID AgxwDisplayFlipWakeDpc(
    _In_ PKDPC Dpc, _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1, _In_opt_ PVOID SystemArgument2)
{
    PAGXW_DISPLAY_THREAD_STATE thread_state =
        (PAGXW_DISPLAY_THREAD_STATE)DeferredContext;
    PAGXW_ADAPTER adapter;

    AGXW_UNUSED(Dpc);
    AGXW_UNUSED(SystemArgument1);
    AGXW_UNUSED(SystemArgument2);
    if (thread_state == NULL)
        return;
    adapter = thread_state->Adapter;
    if (adapter == NULL || !AgxwDisplayLive(adapter))
        return;
    AgxwQueueDisplayFlipWorker(adapter);
}

static VOID AgxwDisplayKickFlipWorker(_Inout_ PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        if (AgxwDisplayLive(Adapter)) {
            AgxwQueueDisplayFlipWorker(Adapter);
            return;
        }
        (VOID)AgxwCompletionQueueServiceDpc(Adapter);
        return;
    }
    {
        PAGXW_DISPLAY_THREAD_STATE thread_state =
            (PAGXW_DISPLAY_THREAD_STATE)Adapter->DisplayFlipThread;
        if (thread_state != NULL &&
            InterlockedCompareExchange(&thread_state->Running, 0, 0) != 0) {
            (VOID)KeInsertQueueDpc(&thread_state->WakeDpc, NULL, NULL);
            return;
        }
    }
    (VOID)AgxwCompletionQueueServiceDpc(Adapter);
}

static VOID AgxwDisplayWorkerThreadMain(_In_ PVOID StartContext)
{
    PAGXW_DISPLAY_THREAD_STATE thread_state =
        (PAGXW_DISPLAY_THREAD_STATE)StartContext;
    PAGXW_ADAPTER adapter = thread_state->Adapter;
    GROUP_AFFINITY prev_affinity;
    BOOLEAN pinned_perf;

    /* Pin onto performance cores (avoiding E-core wake latency) and elevate
     * above DWM/MMCSS threads (priority 24) so display flip submission and
     * D590 VSync retirement never wait behind user/compositor CPU work. */
    pinned_perf = AgxwPinCurrentThreadToPerfCores(&prev_affinity);
    (VOID)KeSetPriorityThread(
        KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 8);

    for (;;) {
        (VOID)KeWaitForSingleObject(
            &thread_state->WakeEvent, Executive, KernelMode, FALSE, NULL);
        for (;;) {
            BOOLEAN did_work = FALSE;

            if (InterlockedExchange(&thread_state->FlipWake, 0) != 0) {
                AgxwDisplayFlipWorkerRun(adapter, thread_state);
                did_work = TRUE;
            }
            if (InterlockedCompareExchange(
                    &thread_state->VsyncRunning, 0, 0) == 0 &&
                AgxwDisplayServiceThreadVsync(thread_state)) {
                did_work = TRUE;
            }
            if (!did_work)
                break;
        }
        if (InterlockedCompareExchange(&thread_state->Stop, 0, 0) != 0)
            break;
    }
    if (pinned_perf)
        KeRevertToUserGroupAffinityThread(&prev_affinity);
    (VOID)InterlockedExchange(&thread_state->Running, 0);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

VOID AgxwDisplayStartThread(_Inout_ PAGXW_ADAPTER Adapter)
{
    PAGXW_DISPLAY_THREAD_STATE thread_state;
    OBJECT_ATTRIBUTES attributes;
    HANDLE thread_handle = NULL;
    PKTHREAD thread_object = NULL;
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    thread_state = (PAGXW_DISPLAY_THREAD_STATE)Adapter->DisplayFlipThread;
    if (thread_state == NULL)
        return;
    if (thread_state->ThreadObject == NULL) {
        (VOID)InterlockedExchange(&thread_state->Stop, 0);
        InitializeObjectAttributes(
            &attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        status = PsCreateSystemThread(
            &thread_handle, THREAD_ALL_ACCESS, &attributes, NULL, NULL,
            AgxwDisplayWorkerThreadMain, thread_state);
        if (NT_SUCCESS(status)) {
            status = ObReferenceObjectByHandle(
                thread_handle, THREAD_ALL_ACCESS, NULL, KernelMode,
                (PVOID *)&thread_object, NULL);
            (VOID)ZwClose(thread_handle);
            if (!NT_SUCCESS(status)) {
                (VOID)InterlockedExchange(&thread_state->Stop, 1);
                (VOID)KeSetEvent(&thread_state->WakeEvent, IO_NO_INCREMENT, FALSE);
            } else {
                thread_state->ThreadObject = thread_object;
                KeMemoryBarrier();
                (VOID)InterlockedExchange(&thread_state->Running, 1);
            }
        }
    }
    if (thread_state->VsyncThreadObject == NULL) {
        HANDLE vsync_handle = NULL;
        PKTHREAD vsync_object = NULL;

        (VOID)InterlockedExchange(&thread_state->VsyncStop, 0);
        InitializeObjectAttributes(
            &attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        status = PsCreateSystemThread(
            &vsync_handle, THREAD_ALL_ACCESS, &attributes, NULL, NULL,
            AgxwDisplayVsyncThreadMain, thread_state);
        if (NT_SUCCESS(status)) {
            status = ObReferenceObjectByHandle(
                vsync_handle, THREAD_ALL_ACCESS, NULL, KernelMode,
                (PVOID *)&vsync_object, NULL);
            (VOID)ZwClose(vsync_handle);
            if (!NT_SUCCESS(status)) {
                (VOID)InterlockedExchange(&thread_state->VsyncStop, 1);
                (VOID)KeSetEvent(&thread_state->VsyncWakeEvent,
                                 IO_NO_INCREMENT, FALSE);
            } else {
                thread_state->VsyncThreadObject = vsync_object;
                KeMemoryBarrier();
                (VOID)InterlockedExchange(&thread_state->VsyncRunning, 1);
            }
        }
    }
}

VOID AgxwDisplayStopThread(_Inout_ PAGXW_ADAPTER Adapter, _In_ BOOLEAN FreeState)
{
    PAGXW_DISPLAY_THREAD_STATE thread_state;
    PKTHREAD thread_object;
    PKTHREAD vsync_object;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    (VOID)KeSetEvent(&Adapter->DisplayApertureRemovalEvent, IO_NO_INCREMENT, FALSE);
    thread_state = FreeState
                       ? (PAGXW_DISPLAY_THREAD_STATE)InterlockedExchangePointer(
                             (PVOID volatile *)&Adapter->DisplayFlipThread, NULL)
                       : (PAGXW_DISPLAY_THREAD_STATE)Adapter->DisplayFlipThread;
    if (thread_state == NULL)
        return;
    (VOID)InterlockedExchange(&thread_state->VsyncRunning, 0);
    (VOID)InterlockedExchange(&thread_state->Running, 0);
    KeMemoryBarrier();
    KeFlushQueuedDpcs();
    vsync_object = (PKTHREAD)InterlockedExchangePointer(
        (PVOID volatile *)&thread_state->VsyncThreadObject, NULL);
    if (vsync_object != NULL) {
        (VOID)InterlockedExchange(&thread_state->VsyncStop, 1);
        (VOID)KeSetEvent(&thread_state->VsyncWakeEvent, IO_NO_INCREMENT, FALSE);
        (VOID)KeWaitForSingleObject(
            vsync_object, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(vsync_object);
    }
    thread_object = (PKTHREAD)InterlockedExchangePointer(
        (PVOID volatile *)&thread_state->ThreadObject, NULL);
    if (thread_object != NULL) {
        (VOID)InterlockedExchange(&thread_state->Stop, 1);
        (VOID)KeSetEvent(&thread_state->WakeEvent, IO_NO_INCREMENT, FALSE);
        (VOID)KeWaitForSingleObject(
            thread_object, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(thread_object);
    }
    if (FreeState)
        ExFreePoolWithTag(thread_state, AGXW_DISPLAY_THREAD_TAG);
}

static VOID AgxwDisplayDispatchVsyncWork(_Inout_ PAGXW_ADAPTER Adapter)
{
    PAGXW_DISPLAY_THREAD_STATE thread_state =
        (PAGXW_DISPLAY_THREAD_STATE)Adapter->DisplayFlipThread;

    if (thread_state != NULL &&
        InterlockedCompareExchange(&thread_state->VsyncRunning, 0, 0) != 0) {
        (VOID)InterlockedExchange(&thread_state->VsyncWake, 1);
        (VOID)KeSetEvent(&thread_state->VsyncWakeEvent, IO_NO_INCREMENT, FALSE);
        return;
    }
    if (thread_state != NULL &&
        InterlockedCompareExchange(&thread_state->Running, 0, 0) != 0) {
        (VOID)InterlockedExchange(&thread_state->VsyncWake, 1);
        (VOID)KeSetEvent(&thread_state->WakeEvent, IO_NO_INCREMENT, FALSE);
        return;
    }
    ExQueueWorkItem(&Adapter->DisplayVsyncWorkItem, CriticalWorkQueue);
}

VOID AgxwInitializeDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL) {
        return;
    }
    if (Adapter->DisplaySnapshotTelemetry == NULL) {
        PAGXW_DISPLAY_SNAPSHOT_TELEMETRY tel =
            (PAGXW_DISPLAY_SNAPSHOT_TELEMETRY)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, sizeof(*tel), AGXW_DISPLAY_SNAPSHOT_TEL_TAG);
        if (tel != NULL) {
            tel->Adapter = Adapter;
            KeInitializeSpinLock(&tel->Lock);
            ExInitializeWorkItem(&tel->WorkItem,
                                 AgxwDisplaySnapshotTelemetryWorker, tel);
            Adapter->DisplaySnapshotTelemetry = tel;
        }
    }
    if (Adapter->DisplayFlipThread == NULL) {
        PAGXW_DISPLAY_THREAD_STATE thread_state =
            (PAGXW_DISPLAY_THREAD_STATE)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, sizeof(*thread_state),
                AGXW_DISPLAY_THREAD_TAG);
        if (thread_state != NULL) {
            thread_state->Adapter = Adapter;
            KeInitializeEvent(
                &thread_state->WakeEvent, SynchronizationEvent, FALSE);
            KeInitializeEvent(
                &thread_state->VsyncWakeEvent, SynchronizationEvent, FALSE);
            KeInitializeDpc(
                &thread_state->WakeDpc, AgxwDisplayFlipWakeDpc, thread_state);
            KeSetImportanceDpc(&thread_state->WakeDpc, HighImportance);
            Adapter->DisplayFlipThread = thread_state;
        }
    }
    ExInitializeWorkItem(&Adapter->DisplayFlipWorkItem,
                         AgxwDisplayFlipWorker, Adapter);
    KeInitializeEvent(&Adapter->DisplayApertureRemovalEvent, NotificationEvent, FALSE);
    /* Producer S1 (I1.5, E2): the park's one-shot timer and DPC live in the
     * adapter from AddDevice on: nothing is allocated at the flip start, the
     * clock rate is not raised, and nothing is freed under a queued DPC.
     * KeInitializeTimerEx with NotificationTimer is what KeInitializeTimer
     * does, through an import the last loaded kernel already had. */
    KeInitializeTimerEx(&Adapter->DisplayParkTimer, NotificationTimer);
    KeInitializeDpc(&Adapter->DisplayParkDpc, AgxwDisplayParkDpc, Adapter);
    ExInitializeWorkItem(&Adapter->DisplayResyncWorkItem,
                         AgxwDisplayResyncWorker, Adapter);
    ExInitializeWorkItem(&Adapter->DisplayVsyncWorkItem,
                         AgxwDisplayVsyncWorker, Adapter);
    (VOID)InterlockedExchange(&Adapter->DisplayResyncWorkQueued, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncWorkQueued, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayRetirementReapRequested, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayRetirementReapOwed, 0);
    Adapter->DisplayVsyncTimer = NULL;
    KeInitializeSpinLock(&Adapter->DisplayVsyncTimerLock);
    ExInitializeRundownProtection(&Adapter->DisplayVsyncRundown);
    (VOID)InterlockedExchange(
        &Adapter->DisplayVsyncRundownCompleted, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncLegacyEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpoEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpo2Enabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayMpoActiveWriter, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayMpoActiveSequence, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayMpo3CompletionPending, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayMpo3PendingPresentId, 0);
    RtlZeroMemory(Adapter->DisplayMpoFlipStates,
                  sizeof(Adapter->DisplayMpoFlipStates));
    RtlZeroMemory(&Adapter->DisplayPendingMpoState,
                  sizeof(Adapter->DisplayPendingMpoState));
    RtlZeroMemory(&Adapter->DisplayActiveMpoState,
                  sizeof(Adapter->DisplayActiveMpoState));
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncPeriod100ns, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncRefreshMilliHz, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayVsyncCallbackCount, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayVsyncNotifyCount, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayVsyncLastHwQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayPendingSubmitQpc, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayPresentSubmitting, 0);
    RtlZeroMemory(Adapter->DisplaySurfaceColorCache,
                  sizeof(Adapter->DisplaySurfaceColorCache));
    (VOID)InterlockedExchange(
        &Adapter->DisplayFlipPublicationGate,
        AGXW_DISPLAY_PUBLICATION_CLOSED);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutMode, AGXW_DISPLAY_SCANOUT_OFFLINE);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutInterfaceReferenced, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutCallbackRegistered, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayPowerWakeTransition, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayCompletionOverflow, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayScanoutMapCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutPresentAttemptCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutPresentSubmittedCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutPresentUncertainCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutCompletionCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutCompletionCompletedCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutCompletionAbandonedCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutRetirementCount, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayOccludedStatusCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedImmediateRetireCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedDeferAttemptCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedDeferSuccessCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedDeferFailureCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedRetryReferenceAcquiredCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedRetryReferenceValidationReleasedCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedRetryReferenceAcquiredTransferredCount, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayCompletionEnqueueSequence, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayCompletionDequeueSequence, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayCallbackEntryCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCallbackEntryPendingCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCallbackEntryNoPendingCount, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayCallbackDropCount, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayCompletionMatchCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompletionNoPendingCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompletionTokenMismatchCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompletionFirstMismatchReason, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompletionFirstExpectedToken, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompletionFirstReceivedToken, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayCompletionFirstPendingFlipGeneration, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayCompletionFirstReceivedCompletionGeneration, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayPendingDiagToken, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayPendingDiagGeneration, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayPendingDiagStartQpc, 0);
    /* Disarm every present-stage boundary.  A warm Start must not close a
     * stage that a previous epoch opened; the accumulated ticks are kept so a
     * restart does not erase evidence. */
    {
        ULONG resetIndex;

        for (resetIndex = 0u; resetIndex < AGXW_DISPLAY_FLIP_SLOT_COUNT;
             resetIndex++) {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayFlipSlotQueueQpc[resetIndex], 0);
        }
        for (resetIndex = 0u;
             resetIndex < AGXW_DISPLAY_COMPLETION_SLOT_COUNT; resetIndex++) {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayCompletionSlotEnqueueQpc[resetIndex], 0);
        }
    }
    (VOID)InterlockedExchange64(&Adapter->PresentArmQueueQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->PresentArmPresentReturnQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->PresentArmRetireQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->PresentArmRetireVsyncBase, 0);
    (VOID)InterlockedExchange64(&Adapter->PresentArmNotifyQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayFlipWorkerQueueQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayVsyncWorkerQueueQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayDpcRequestQpc, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayWorkerLastBreakReason,
        AGXW_DISPLAY_WORKER_BREAK_NONE);
    RtlZeroMemory(
        (PVOID)Adapter->DisplayWorkerBreakCount,
        sizeof(Adapter->DisplayWorkerBreakCount));
    (VOID)InterlockedExchange64(
        &Adapter->DisplaySetAddressAcceptedGeneration, 0);
    (VOID)InterlockedExchange(
        &Adapter->VidPnVisibilityTransitionCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->VidPnVisibilityDuplicateCount, 0);
    (VOID)InterlockedExchange(&Adapter->VidPnVisibilityEventCount, 0);
    (VOID)InterlockedExchange(&Adapter->VidPnVisibilityStateValid, 0);
    RtlZeroMemory(
        Adapter->VidPnVisibilityEvents,
        sizeof(Adapter->VidPnVisibilityEvents));
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipDisplayedAddress, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayFlipDisplayedAddressValid, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayFlipGeneration, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipDequeuedGeneration, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipCompletedGeneration, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                              (LONG)AGXW_FLIP_POISON_RESET);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipLastStatus,
                              (LONG)STATUS_DEVICE_NOT_READY);
    (VOID)InterlockedExchange(&Adapter->DisplayGetOrMapAttemptCount, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayGetOrMapLastStatus,
                              (LONG)STATUS_NOT_SUPPORTED);
    (VOID)InterlockedExchange(&Adapter->DisplayGetOrMapLastStage,
                              AGXW_DISPLAY_GET_OR_MAP_STAGE_NONE);
    (VOID)InterlockedExchange(&Adapter->DisplayMapScanoutAttemptCount, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayMapScanoutLastStatus,
                              (LONG)STATUS_NOT_SUPPORTED);
    (VOID)InterlockedExchange(&Adapter->DisplayMapScanoutLastStage,
                              AGXW_DISPLAY_MAP_SCANOUT_STAGE_NONE);
#if AGXW_FLIP_DROPS_ENABLED
    AgxwDisplayFlipDropInitialize(Adapter);
#endif
}

static BOOLEAN AgxwDisplayCapsMatchBackend(
    const struct apple_display_scanout_caps_v3 *Caps,
    BOOLEAN J813, uint64_t ActivePeriodNs)
{
    uint64_t delta;
    if (Caps == NULL || Caps->version != APPLE_DISPLAY_GPU_INTERFACE_VERSION_3 ||
        Caps->width == 0u || Caps->width > MAXULONG / 4u || Caps->height == 0u ||
        Caps->stride != Caps->width * 4u ||
        Caps->format != APPLE_DISPLAY_FMT_BGRA8888 ||
        Caps->dart_page_size != AGXW_DISPLAY_NATIVE_PAGE_SIZE ||
        Caps->max_outstanding_presents < AGXW_DISPLAY_MAX_OUTSTANDING_PRESENTS)
        return FALSE;
    if (J813) {
        return (Caps->completion_source == APPLE_DISPLAY_COMPLETION_H17G_D590_POLLED ||
                Caps->completion_source == APPLE_DISPLAY_COMPLETION_H17G_D590_IRQ ||
                Caps->completion_source == APPLE_DISPLAY_COMPLETION_V27_D594_POLLED ||
                Caps->completion_source == APPLE_DISPLAY_COMPLETION_V27_D594_IRQ) &&
            Caps->retirement_model == APPLE_DISPLAY_RETIREMENT_EXACT_SWAP &&
            Caps->supports_surface_switch == 1u && Caps->supports_vsync == 0u &&
            Caps->frame_period_ns == 0u && Caps->completion_max_irql == PASSIVE_LEVEL &&
            Caps->max_outstanding_presents == 1u;
    }
    delta = Caps->frame_period_ns > ActivePeriodNs
        ? Caps->frame_period_ns - ActivePeriodNs : ActivePeriodNs - Caps->frame_period_ns;
    if (Caps->frame_period_ns == 0u || delta > UINT64_C(50)) return FALSE;
    if (Caps->completion_source == APPLE_DISPLAY_COMPLETION_NONE &&
        Caps->retirement_model == APPLE_DISPLAY_RETIREMENT_QUIESCE_BARRIER)
        return TRUE;
    return (Caps->completion_source == APPLE_DISPLAY_COMPLETION_DCPEP_D589 ||
            Caps->completion_source == APPLE_DISPLAY_COMPLETION_DCPEP_POLLED ||
            Caps->completion_source == APPLE_DISPLAY_COMPLETION_IBOOT_SYNC) &&
        Caps->retirement_model == APPLE_DISPLAY_RETIREMENT_EXACT_SWAP;
}

/* Fix (b) (integration/j813-unified-display/SNAPSHOT-FLIP-FAILURES.md): one of
 * the unified owner's two standard snapshot slots, mapped once at the flip
 * start. It holds no allocation (Allocation NULL: the destroy reaper and the
 * occlusion deferral pass it by) and its page references are not retained
 * (the page release skips them). Record carries the slot number plus one. */
static BOOLEAN AgxwDisplaySnapshotSlot(
    _In_ const AGXW_DISPLAY_SCANOUT_SURFACE *Surface, _Out_opt_ ULONG *Slot)
{
    ULONG_PTR tag;

    if (!Surface->InUse || Surface->CleanupOnly || Surface->Allocation != NULL ||
        Surface->PhysicalReferences == NULL || Surface->PhysicalReferenceCount == 0u ||
        Surface->PhysicalReferences[0].Fallback !=
            AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT)
        return FALSE;
    tag = (ULONG_PTR)Surface->PhysicalReferences[0].Record;
    if (tag < 1u || tag > 2u)
        return FALSE;
    if (Slot != NULL)
        *Slot = (ULONG)(tag - 1u);
    return TRUE;
}

/* SF5/SF6: both slots are reserved and mapped here, before publication, into
 * cache entries 0 and 1. A partial map leaves a cleanup-only entry for the
 * caller's failure path to unmap. */
static NTSTATUS AgxwDisplayMapSnapshotSlots(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ uint64_t SurfaceBytes)
{
    ULONG slot;

    for (slot = 0u; slot < 2u; slot++) {
        PAGXW_DISPLAY_SCANOUT_SURFACE surface =
            &Adapter->DisplayScanoutSurfaces[slot];
        SIZE_T count = 0u;
        SIZE_T index;
        NTSTATUS status;

        status = AgxwStandardSnapshotSlotPages(
            Adapter, (SIZE_T)SurfaceBytes, slot, surface->PhysicalPages,
            surface->PhysicalReferenceCapacity, &count);
        if (!NT_SUCCESS(status))
            return status;
        RtlZeroMemory(surface->PhysicalReferences,
                      count * sizeof(*surface->PhysicalReferences));
        for (index = 0u; index < count; index++) {
            surface->PhysicalReferences[index].PhysicalAddress =
                surface->PhysicalPages[index];
            surface->PhysicalReferences[index].AperturePage = index;
            surface->PhysicalReferences[index].Fallback =
                AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT;
        }
        surface->PhysicalReferences[0].Record = (PVOID)(ULONG_PTR)(slot + 1u);
        (VOID)InterlockedIncrement(&Adapter->DisplayMapScanoutAttemptCount);
        surface->Handle = NULL;
        status = Adapter->DisplayScanoutInterface.MapScanout(
            Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
            surface->PhysicalPages, (uint32_t)count,
            Adapter->DisplayScanoutCaps.width, Adapter->DisplayScanoutCaps.height,
            Adapter->DisplayScanoutCaps.stride, APPLE_DISPLAY_FMT_BGRA8888,
            &surface->Handle, &surface->Dva);
        if (!NT_SUCCESS(status)) {
            if (surface->Handle != NULL) {
                surface->InUse = TRUE;
                surface->CleanupOnly = TRUE;
            }
            return status;
        }
        surface->InUse = TRUE;
        surface->CleanupOnly = FALSE;
        surface->Allocation = NULL;
        surface->PrimaryAddress.QuadPart = 0;
        surface->Size = SurfaceBytes;
        surface->Width = Adapter->DisplayScanoutCaps.width;
        surface->Height = Adapter->DisplayScanoutCaps.height;
        surface->Stride = Adapter->DisplayScanoutCaps.stride;
        surface->Format = D3DDDIFMT_X8R8G8B8;
        surface->LastUseGeneration = 0u;
        surface->PhysicalReferenceCount = count;
        (VOID)InterlockedIncrement(&Adapter->DisplayScanoutMapCount);
    }
    return STATUS_SUCCESS;
}

NTSTATUS AgxwStartDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter)
{
    QUERY_INTERFACE query;
    struct apple_display_scanout_caps_v3 observed_caps;
    NTSTATUS status = STATUS_SUCCESS;
    uint64_t active_frame_period_ns;
    BOOLEAN j813;
    uint64_t surface_bytes;
    SIZE_T reference_capacity;
    ULONG index;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* A PnP Stop keeps the adapter and this rundown object alive. Only
     * RemoveDevice completes rundown, so warm Start cannot reinitialize it. */
    if (InterlockedCompareExchange(
            &Adapter->DisplayVsyncRundownCompleted, 0, 0) != 0) {
        return STATUS_DEVICE_NOT_READY;
    }
    j813 = AgxwIsUnifiedOwner(Adapter);
    if (Adapter->Display.ActiveVsyncPeriod100ns == 0u ||
        Adapter->Display.ActiveRefreshMilliHz == 0u ||
        Adapter->Display.ActiveRefreshHz == 0u) {
        return STATUS_GRAPHICS_INVALID_FREQUENCY;
    }
    /* Stage E FP21: the unified owner's cadence is a nominal timer (an
     * accepted limit). Its interval must be the reported mode's refresh
     * within one 100 ns step, checked before the timer, the scanout
     * interface and publication: on a mismatch nothing is queried, mapped,
     * armed or published, the gate stays closed, and the reason is recorded.
     * It checks ActiveVsyncPeriod100ns, the interval the timer is armed
     * from, against ActiveRefreshMilliHz, the figure the caps report; the
     * display core derives both from one RefreshHz with nearest rounding,
     * so they agree within half a step. It never compares against the
     * raster: the J813 60 Hz raster (267.37 MHz, 2640x1688) is 59.997936 Hz,
     * 5.4 steps longer than 166667, about one extra tick every 8.6 minutes.
     * That is part of the accepted
     * limit; a tick advances nothing (the displayed cookie moves on D590). */
    if (j813 && !agxw_unified_cadence_matches(
                    Adapter->Display.ActiveVsyncPeriod100ns,
                    Adapter->Display.ActiveRefreshMilliHz)) {
        (VOID)InterlockedExchange(&Adapter->DisplayFlipLastStatus,
                                  (LONG)STATUS_GRAPHICS_INVALID_FREQUENCY);
        AgxwWriteAdmissionTrace(Adapter, AGXW_ADMISSION_DISPLAY_START,
            AGXW_DISPLAY_START_DETAIL_CADENCE,
            STATUS_GRAPHICS_INVALID_FREQUENCY,
            Adapter->Display.ActiveVsyncPeriod100ns,
            Adapter->Display.ActiveRefreshMilliHz,
            Adapter->Display.ActiveRefreshHz, AGXW_DIAG_PERSIST_LIFECYCLE);
        return STATUS_GRAPHICS_INVALID_FREQUENCY;
    }
    /* ActiveVsyncPeriod100ns is a 32-bit WDDM timer interval, so promoting
     * before multiplication makes the 100 ns -> ns conversion overflow-safe.
     * DCPEP retains the more precise integer-nanosecond 1/rate period. */
    active_frame_period_ns =
        (uint64_t)Adapter->Display.ActiveVsyncPeriod100ns * UINT64_C(100);
    /* J813 uses this nominal/emulated cadence too. Its D590 completion
     * controls buffer retirement independently; no timer tick proves a
     * physical raster phase or permits a scanout page to be reused. */
    if (Adapter->DisplayVsyncTimer == NULL) {
        Adapter->DisplayVsyncTimer = ExAllocateTimer(
            AgxwDisplayVsyncTimerCallback, Adapter,
            EX_TIMER_HIGH_RESOLUTION);
        if (Adapter->DisplayVsyncTimer == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    (VOID)InterlockedExchange(
        &Adapter->DisplayVsyncPeriod100ns,
        (LONG)Adapter->Display.ActiveVsyncPeriod100ns);
    (VOID)InterlockedExchange(
        &Adapter->DisplayVsyncRefreshMilliHz,
        (LONG)Adapter->Display.ActiveRefreshMilliHz);
    if (!j813 && !Adapter->Display.DcpTakeoverActive) {
        /* Explicit POST-only diagnostic mode. Once DCP takeover is active,
         * failure to negotiate exact v3 retirement is fatal. */
        (VOID)InterlockedExchange(
            &Adapter->DisplayScanoutMode,
            AGXW_DISPLAY_SCANOUT_UNAVAILABLE);
        goto OpenPublication;
    }

    RtlZeroMemory(&query, sizeof(query));
    RtlZeroMemory(&Adapter->DisplayScanoutInterface,
                  sizeof(Adapter->DisplayScanoutInterface));
    query.InterfaceType = &AgxwDisplayGpuInterfaceV3Guid;
    query.Size = sizeof(Adapter->DisplayScanoutInterface);
    query.Version = APPLE_DISPLAY_GPU_INTERFACE_VERSION_3;
    query.Interface = (PINTERFACE)&Adapter->DisplayScanoutInterface;
    status = AppleDisplayLibraryQueryInterface(&Adapter->Display, &query);
    if (!NT_SUCCESS(status)) {
        goto DirectFailure;
    }
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutInterfaceReferenced, 1);
    if (Adapter->DisplayScanoutInterface.InterfaceHeader.Size !=
            sizeof(Adapter->DisplayScanoutInterface) ||
        Adapter->DisplayScanoutInterface.InterfaceHeader.Version !=
            APPLE_DISPLAY_GPU_INTERFACE_VERSION_3 ||
        Adapter->DisplayScanoutInterface.QueryScanoutCaps == NULL ||
        Adapter->DisplayScanoutInterface.MapScanout == NULL ||
        Adapter->DisplayScanoutInterface.PresentScanout == NULL ||
        Adapter->DisplayScanoutInterface.UnmapScanout == NULL ||
        Adapter->DisplayScanoutInterface.RegisterPresentCompletion == NULL ||
        Adapter->DisplayScanoutInterface.QuerySurfaceRetired == NULL) {
        status = STATUS_REVISION_MISMATCH;
        goto DirectFailure;
    }
    status = Adapter->DisplayScanoutInterface.QueryScanoutCaps(
        Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
        &Adapter->DisplayScanoutCaps);
    if (!NT_SUCCESS(status)) {
        goto DirectFailure;
    }
    if (!AgxwDisplayCapsMatchBackend(&Adapter->DisplayScanoutCaps, j813,
                                     active_frame_period_ns) ||
        (j813 && (Adapter->DisplayScanoutCaps.width != Adapter->Display.FrameBuffer.width ||
                  Adapter->DisplayScanoutCaps.height != Adapter->Display.FrameBuffer.height ||
                  Adapter->DisplayScanoutCaps.stride != Adapter->Display.FrameBuffer.stride))) {
        status = STATUS_GRAPHICS_DRIVER_MISMATCH;
        goto DirectFailure;
    }
    if (Adapter->DisplayScanoutCaps.completion_source ==
            APPLE_DISPLAY_COMPLETION_NONE &&
        Adapter->DisplayScanoutCaps.retirement_model ==
            APPLE_DISPLAY_RETIREMENT_QUIESCE_BARRIER) {
        /* A coherent v3 no-completion reply is not a driver-version
         * mismatch. It means direct multi-buffer retirement is unavailable
         * in this firmware epoch. Drop the interface reference before
         * opening publication, retain the observed caps for live diagnostics,
         * and use the already-owned inherited framebuffer as a single stable
         * scanout target. GPU rendering remains native; only the final
         * display transfer is a CPU copy. */
        observed_caps = Adapter->DisplayScanoutCaps;
        AgxwDisplayDereferenceV3(Adapter);
        Adapter->DisplayScanoutCaps = observed_caps;
        (VOID)InterlockedExchange(
            &Adapter->DisplayScanoutMode,
            AGXW_DISPLAY_SCANOUT_UNAVAILABLE);
        goto OpenPublication;
    }
    surface_bytes = (uint64_t)Adapter->DisplayScanoutCaps.stride *
                    Adapter->DisplayScanoutCaps.height;
    {
        uint32_t max_stride =
            (Adapter->DisplayScanoutCaps.stride + 127u) & ~127u;
        uint64_t max_surface_bytes =
            (uint64_t)max_stride * Adapter->DisplayScanoutCaps.height;
        if (surface_bytes == 0u || max_surface_bytes == 0u ||
            max_surface_bytes > (uint64_t)MAXULONG_PTR -
                                    (AGXW_DISPLAY_NATIVE_PAGE_SIZE - 1u)) {
            status = STATUS_INTEGER_OVERFLOW;
            goto DirectFailure;
        }
        reference_capacity = (SIZE_T)(
            (max_surface_bytes + AGXW_DISPLAY_NATIVE_PAGE_SIZE - 1u) /
            AGXW_DISPLAY_NATIVE_PAGE_SIZE);
    }
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        PAGXW_DISPLAY_SCANOUT_SURFACE surface =
            &Adapter->DisplayScanoutSurfaces[index];

        surface->PhysicalReferences = ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            reference_capacity * sizeof(*surface->PhysicalReferences),
            AGXW_POOL_TAG);
        surface->PhysicalPages = ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            reference_capacity * sizeof(*surface->PhysicalPages),
            AGXW_POOL_TAG);
        if (surface->PhysicalReferences == NULL ||
            surface->PhysicalPages == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto DirectFailure;
        }
        surface->PhysicalReferenceCapacity = reference_capacity;
    }
    /* Fix (b): the unified owner scans its standard primaries only through
     * the two snapshot slots, each mapped here once, before publication. */
    if (AgxwIsUnifiedOwner(Adapter)) {
        status = AgxwDisplayMapSnapshotSlots(Adapter, surface_bytes);
        if (!NT_SUCCESS(status)) {
            goto DirectFailure;
        }
    }
    status = Adapter->DisplayScanoutInterface.RegisterPresentCompletion(
        Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
        AgxwDisplayPresentCompletion, Adapter);
    if (!NT_SUCCESS(status)) {
        goto DirectFailure;
    }
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutCallbackRegistered, 1);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutMode, AGXW_DISPLAY_SCANOUT_DIRECT_V3);

OpenPublication:
    /* The flip cookie is NOT seeded from the POST framebuffer.
     *
     * Those are two different address spaces and mixing them is the whole bug.
     * PostDisplayInfo.PhysicAddress is a CPU physical address; the cookie
     * dxgkrnl retires a legacy flip against is the PrimaryAddress it handed to
     * DxgkDdiSetVidPnSourceAddress, which for our aperture segment is a
     * segment offset. Seeding the CPU PA meant every vsync before the first
     * managed completion reported an address dxgkrnl had never issued, so the
     * flip it was waiting on could not retire and it gave up on vsync
     * entirely: measured 568 CRTC_VSYNC disables against 0 retirements.
     *
     * Until dxgkrnl supplies one there IS no cookie, and saying so is the
     * honest answer. DisplayFlipReportedScanoutPa keeps the POST address,
     * because that one really is a physical address and the resync path wants
     * it. */
    (VOID)InterlockedExchange64(&Adapter->DisplayFlipDisplayedAddress, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayFlipDisplayedAddressValid, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipReportedScanoutPa,
        Adapter->Display.PostDisplayInfo.PhysicAddress.QuadPart);
    (VOID)InterlockedExchange(
        &Adapter->DisplayPowerWakeTransition, 0);
#if AGXW_FLIP_DROPS_ENABLED
    /* 178-flips: a drop of the previous epoch is never reported in this one
     * (anything queued after the stop's clear is cleared here, under the
     * closed gate, with vsync off since the stop). */
    AgxwDisplayFlipDropClear(Adapter);
#endif
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 0);
    if (Adapter->DisplaySnapshotTelemetry != NULL) {
        PAGXW_DISPLAY_SNAPSHOT_TELEMETRY tel =
            (PAGXW_DISPLAY_SNAPSHOT_TELEMETRY)Adapter->DisplaySnapshotTelemetry;
        (VOID)InterlockedExchange(&tel->Stopping, 0);
    }
    (VOID)InterlockedExchange(&Adapter->DisplayFlipLastStatus,
                              (LONG)STATUS_SUCCESS);
    /* VSync is armed only after dxgkrnl explicitly enables the interrupt. */
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncLegacyEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpoEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpo2Enabled, 0);
    AgxwDisplayStartThread(Adapter);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(
        &Adapter->DisplayFlipPublicationGate, 0);
    KeMemoryBarrier();
    return STATUS_SUCCESS;

DirectFailure:
    /* Fix (b): snapshot slots mapped above were never presented (the scanout
     * core counts a never-submitted surface retired); unmap them first. */
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        PAGXW_DISPLAY_SCANOUT_SURFACE surface =
            &Adapter->DisplayScanoutSurfaces[index];

        if (surface->InUse && surface->Handle != NULL &&
            Adapter->DisplayScanoutInterface.UnmapScanout != NULL) {
            (VOID)Adapter->DisplayScanoutInterface.UnmapScanout(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                surface->Handle);
        }
    }
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        AgxwDisplayFreeSurfaceStorage(
            &Adapter->DisplayScanoutSurfaces[index]);
    }
    AgxwDisplayDereferenceV3(Adapter);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutMode, AGXW_DISPLAY_SCANOUT_POISONED);
    return status;
}

/* Stage B 3e: wait until (*Value & Mask) == 0, at most 5 s of interrupt time
 * in 1 ms steps; the test runs before every expiry check. PASSIVE only.
 * TRUE when it drained. Shared by the five flip drains; it does not touch
 * the 40 ms flip wait (ASI_DIRECT_FLIP_WAIT_US). */
static BOOLEAN AgxwDisplayDrainZero(PAGXW_ADAPTER Adapter, volatile LONG *Value, LONG Mask)
{
    struct agxw_kmd_wait wait;

    AgxwKmdWaitBegin(&wait, AGXW_KMD_WAIT_FLIP_DRAIN, AGXW_KMD_FLIP_DRAIN_MS,
                     AGXW_DISPLAY_FLIP_DRAIN_MS);
    for (;;) {
        if ((InterlockedCompareExchange(Value, 0, 0) & Mask) == 0) {
            AgxwKmdWaitDone(Adapter, &wait);
            return TRUE;
        }
        if (!AgxwKmdWaitStep(Adapter, &wait,
                             -(LONGLONG)AGXW_DISPLAY_FLIP_DRAIN_MS * 10000))
            return FALSE;
    }
}

NTSTATUS AgxwQuiesceDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter)
{
    NTSTATUS status = STATUS_SUCCESS;
    ULONG index;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncLegacyEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpoEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpo2Enabled, 0);
    if (Adapter->DisplayVsyncTimer != NULL) {
        (VOID)ExCancelTimer(Adapter->DisplayVsyncTimer, NULL);
    }
    /* Producer S1 (I1.11): the park ends with the stop; a park DPC already
     * queued reaches only the gated wake, which sees the stop. */
    AgxwDisplayCancelPark(Adapter);
    /* Do not wait for the periodic DPC here.  StopDevice is invoked under
     * dxgkrnl synchronization, while a DPC that already passed the enabled
     * check can be waiting in DxgkCbSynchronizeExecution.  Waiting for its
     * rundown here deadlocks PnP disable.  The adapter remains allocated and
     * poisoned across the retained stop; RemoveDevice performs the final
     * rundown wait after StopDevice has returned to dxgkrnl. */
    (VOID)InterlockedOr(
        &Adapter->DisplayFlipPublicationGate,
        AGXW_DISPLAY_PUBLICATION_CLOSED);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                              (LONG)AGXW_FLIP_POISON_STOP);
    if (!AgxwDisplayDrainZero(Adapter, &Adapter->DisplayFlipPublicationGate,
                              AGXW_DISPLAY_PUBLICATION_COUNT_MASK)) {
        return STATUS_DEVICE_BUSY;
    }

    /* A child-D0 transaction may own the immutable slot snapshot while Stop
     * closes publication.  It observes Stopping/Poisoned and leaves the gate
     * closed; wait for that ownership to drain before releasing any slot. */
    if (!AgxwDisplayDrainZero(Adapter, &Adapter->DisplayPowerWakeTransition, -1)) {
        return STATUS_DEVICE_BUSY;
    }

    if (InterlockedCompareExchange(
            &Adapter->DisplayScanoutMode, 0, 0) ==
        AGXW_DISPLAY_SCANOUT_DIRECT_V3) {
        /* Phase one closes Map/Present and establishes the physical D3 +
         * RTKit barrier that resolves even transport-uncertain swaps. */
        status = AppleDisplayLibraryBeginScanoutQuiesce(&Adapter->Display);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }
    if (!AgxwDisplayDrainZero(Adapter, &Adapter->DisplayFlipWorkQueued, -1)) {
        return STATUS_DEVICE_BUSY;
    }
    AgxwDisplayQuiesceSnapshotTelemetry(Adapter, FALSE);

    /* Any FIFO entry left after the poisoned worker stopped was never
     * presented. Return its DIRQL acquisition reference exactly once. */
    for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
        PAGXW_DISPLAY_FLIP_SLOT slot = &Adapter->DisplayFlipSlots[index];
        AGXW_DISPLAY_ALLOCATION_VIEW view;

        if (InterlockedCompareExchange(&slot->Busy, 0, 0) == 0) {
            continue;
        }
        view = slot->View;
        AgxwDisplayReleaseFlipSlot(slot);
        if (view.Allocation != NULL) {
            AgxwDereferenceDisplayAllocation(Adapter, view.Allocation);
        }
    }
    /* Part 4: no flip is queued now, so no park may stand. The cancel above
     * ran before the drain; a pass past its live check could still arm one. */
    AgxwDisplayCancelPark(Adapter);

    if (InterlockedCompareExchange(
            &Adapter->DisplayScanoutMode, 0, 0) ==
        AGXW_DISPLAY_SCANOUT_DIRECT_V3) {
        for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT;
             index++) {
            PAGXW_DISPLAY_SCANOUT_SURFACE surface =
                &Adapter->DisplayScanoutSurfaces[index];
            uint32_t retired = 0u;

            if (!surface->InUse) {
                continue;
            }
            if (surface->CleanupOnly) {
                /* A partial Map returned a cleanup-only handle that was never
                 * tracked or presentable. The quiesce barrier authorizes its
                 * paired-DART rollback without QuerySurfaceRetired. */
                retired = 1u;
            } else {
                status =
                    Adapter->DisplayScanoutInterface.QuerySurfaceRetired(
                        Adapter->DisplayScanoutInterface.InterfaceHeader
                            .Context,
                        surface->Handle, &retired);
                if (!NT_SUCCESS(status) || retired == 0u) {
                    return NT_SUCCESS(status) ? STATUS_DEVICE_BUSY : status;
                }
            }
            status = Adapter->DisplayScanoutInterface.UnmapScanout(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                surface->Handle);
            if (!NT_SUCCESS(status)) {
                return status;
            }
            (VOID)InterlockedIncrement(
                &Adapter->DisplayScanoutRetirementCount);
            AgxwDisplayReleaseSurfacePages(Adapter, surface);
        }
        if (InterlockedCompareExchange(&Adapter->DisplayPendingPresent.InUse, 0, 0) != 0) {
            AgxwDisplaySurfaceSetActive(
                Adapter, Adapter->DisplayPendingPresent.Surface, FALSE);
        }
        if (Adapter->DisplayCurrentScanoutSurface != NULL) {
            PAGXW_DISPLAY_SCANOUT_SURFACE current =
                Adapter->DisplayCurrentScanoutSurface;
            Adapter->DisplayCurrentScanoutSurface = NULL;
            AgxwDisplaySurfaceSetActive(Adapter, current, FALSE);
        }
        RtlZeroMemory(&Adapter->DisplayPendingPresent,
                      sizeof(Adapter->DisplayPendingPresent));
        (VOID)InterlockedExchange(&Adapter->DisplayPresentSubmitting, 0);
        if (InterlockedExchange(
                &Adapter->DisplayScanoutCallbackRegistered, 0) != 0) {
            status =
                Adapter->DisplayScanoutInterface.RegisterPresentCompletion(
                    Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                    NULL, NULL);
            if (!NT_SUCCESS(status)) {
                (VOID)InterlockedExchange(
                    &Adapter->DisplayScanoutCallbackRegistered, 1);
                return status;
            }
        }
        AgxwDisplayDereferenceV3(Adapter);
    }
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        AgxwDisplayFreeSurfaceStorage(
            &Adapter->DisplayScanoutSurfaces[index]);
    }
    for (index = 0u; index < AGXW_DISPLAY_COMPLETION_SLOT_COUNT; index++) {
        AgxwDisplayReleaseCompletionSlot(
            &Adapter->DisplayCompletionSlots[index]);
    }
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutMode, AGXW_DISPLAY_SCANOUT_OFFLINE);
#if AGXW_FLIP_DROPS_ENABLED
    /* 178-flips: nothing owed is reported after our stop: vsync is off
     * (above) and the queue is cleared; every stop persists the drops so far
     * (flushed); the drops after it reach the record at RemoveDevice
     * (AgxwFinalizeDisplayFlip). */
    AgxwDisplayFlipDropClear(Adapter);
    AgxwDisplayFlipDropWriteEvidence(Adapter, TRUE);
#endif
    return STATUS_SUCCESS;
}

VOID AgxwFinalizeDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter)
{
    PEX_TIMER timer;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    /* Producer S1: Remove cancels the park timer and waits out its DPC before
     * the adapter can go. */
    AgxwDisplayCancelPark(Adapter);
    KeFlushQueuedDpcs();
    /* A D590 callback holding rundown can still be rearming the timer. */
    if (Adapter->DisplayVsyncTimer != NULL)
        (VOID)ExCancelTimer(Adapter->DisplayVsyncTimer, NULL);
    if (InterlockedCompareExchange(
            &Adapter->DisplayVsyncRundownCompleted, 1, 0) == 0) {
        ExWaitForRundownProtectionRelease(
            &Adapter->DisplayVsyncRundown);
    }
    timer = Adapter->DisplayVsyncTimer;
    Adapter->DisplayVsyncTimer = NULL;
    if (timer != NULL) {
        /* Remove runs after retained Stop has returned to dxgkrnl, so waiting
         * for a callback already inside the synchronization boundary is safe. */
        (VOID)ExDeleteTimer(timer, TRUE, TRUE, NULL);
    }
    AgxwDisplayStopThread(Adapter, TRUE);
    AgxwDisplayQuiesceSnapshotTelemetry(Adapter, TRUE);
#if AGXW_FLIP_DROPS_ENABLED
    /* 178-flips: the queue cleared and the last write of the drop record,
     * flushed (no flip can arrive once RemoveDevice runs; the vsync timer and
     * its worker are run down above, so no callback follows). */
    AgxwDisplayFlipDropClear(Adapter);
    AgxwDisplayFlipDropWriteEvidence(Adapter, TRUE);
#endif
}

_Use_decl_annotations_
/*
 * Is DCP currently scanning THIS allocation's own pages?
 *
 * When it is, the full-frame copy into Adapter->Display.FrameBuffer.base is
 * pure waste: that framebuffer is the inherited boot buffer, and
 * AppleDisplayPresentScanoutV3 re-pointed DCP at the mapped surface's IOVA the
 * moment the first MapScanout succeeded.  Measured: one MapScanout followed by
 * 56 cache hits (get_or_map stage CACHE_HIT / STATUS_SUCCESS), while
 * DISPLAY_COMPAT_COPY still ran 71 times at 23,756,544 bytes each -- 1.7 GB of
 * memcpy per twenty seconds painting a buffer nothing displays.  It also tears
 * by construction, because it writes with no vblank fence.
 *
 * Answering TRUE requires positive evidence, not the absence of failure: the
 * scanout mode must be DIRECT_V3, the flip path must not be poisoned, and some
 * live surface must name this exact allocation.  Anything else -- a poisoned
 * flip, a mode set, a power transition, an allocation we never mapped --
 * answers FALSE and the copy runs, so the fallback is automatic and no stale
 * frame can outlive one present.
 */
BOOLEAN AgxwDisplayScanoutIsLiveForAllocation(
    PAGXW_ADAPTER Adapter, HANDLE Allocation)
{
    ULONG index;
    ULONG disable = 0;

    if (Adapter == NULL || Allocation == NULL)
        return FALSE;
    if (InterlockedCompareExchange(&Adapter->DisplayScanoutMode, 0, 0) !=
        AGXW_DISPLAY_SCANOUT_DIRECT_V3)
        return FALSE;
    if (InterlockedCompareExchange(&Adapter->DisplayFlipPoisoned, 0, 0) != 0)
        return FALSE;
    /* Hard kill switch, same shape as AgxwSuppressVsync: set to 1 to restore
     * the unconditional copy without redeploying a driver.  Read from the
     * PASSIVE_LEVEL snapshot -- this path runs per present. */
    disable = (ULONG)InterlockedCompareExchange(
        &Adapter->TunableDisableCopyElision, 0, 0);
    if (disable != 0u)
        return FALSE;
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        const AGXW_DISPLAY_SCANOUT_SURFACE *surface =
            &Adapter->DisplayScanoutSurfaces[index];

        if (surface->InUse && !surface->CleanupOnly &&
            surface->Allocation == Allocation)
            return TRUE;
    }
    return FALSE;
}


typedef struct _AGXW_DISPLAY_VSYNC_NOTIFY {
    PAGXW_ADAPTER Adapter;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;
    DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO MpoInfo;
    DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO2 MpoInfo2;
    BOOLEAN Notified;
} AGXW_DISPLAY_VSYNC_NOTIFY, *PAGXW_DISPLAY_VSYNC_NOTIFY;

static BOOLEAN AgxwDisplayNotifyVsyncSynchronized(_In_ PVOID Context)
{
    PAGXW_DISPLAY_VSYNC_NOTIFY notify =
        (PAGXW_DISPLAY_VSYNC_NOTIFY)Context;

    if (notify == NULL || notify->Adapter == NULL ||
        notify->Adapter->DxgkInterface.DxgkCbNotifyInterrupt == NULL ||
        notify->Adapter->DxgkInterface.DxgkCbQueueDpc == NULL) {
        return FALSE;
    }
    notify->Adapter->DxgkInterface.DxgkCbNotifyInterrupt(
        notify->Adapter->DxgkInterface.DeviceHandle, &notify->Data);
    notify->Notified = TRUE;
    return TRUE;
}

static PAGXW_DISPLAY_MPO_STATE AgxwDisplayMpoStateForSlot(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_DISPLAY_FLIP_SLOT Slot)
{
    ULONG_PTR index;

    if (Adapter == NULL || Slot == NULL ||
        Slot < &Adapter->DisplayFlipSlots[0] ||
        Slot >= &Adapter->DisplayFlipSlots[AGXW_DISPLAY_FLIP_SLOT_COUNT]) {
        return NULL;
    }
    index = (ULONG_PTR)(Slot - &Adapter->DisplayFlipSlots[0]);
    return &Adapter->DisplayMpoFlipStates[index];
}

static VOID AgxwDisplayPublishActiveMpoState(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_DISPLAY_MPO_STATE *State)
{
    while (InterlockedCompareExchange(
               &Adapter->DisplayMpoActiveWriter, 1, 0) != 0) {
        YieldProcessor();
    }
    (VOID)InterlockedIncrement(&Adapter->DisplayMpoActiveSequence);
    KeMemoryBarrier();
    Adapter->DisplayActiveMpoState = *State;
    KeMemoryBarrier();
    (VOID)InterlockedIncrement(&Adapter->DisplayMpoActiveSequence);
    (VOID)InterlockedExchange(&Adapter->DisplayMpoActiveWriter, 0);
}

static BOOLEAN AgxwDisplayReadActiveMpoState(
    _In_ PAGXW_ADAPTER Adapter,
    _Out_ PAGXW_DISPLAY_MPO_STATE State)
{
    ULONG attempt;

    for (attempt = 0u; attempt < 4u; attempt++) {
        LONG before = InterlockedCompareExchange(
            &Adapter->DisplayMpoActiveSequence, 0, 0);
        LONG after;

        if ((before & 1) != 0)
            continue;
        KeMemoryBarrier();
        *State = Adapter->DisplayActiveMpoState;
        KeMemoryBarrier();
        after = InterlockedCompareExchange(
            &Adapter->DisplayMpoActiveSequence, 0, 0);
        if (before == after && (after & 1) == 0)
            return TRUE;
    }
    RtlZeroMemory(State, sizeof(*State));
    return FALSE;
}

/* Close the retirement stage: the completion drain latched a cookie, and this
 * is the moment dxgkrnl was actually handed it.  Also arms the turnaround
 * stage, which ends at the next SetVidPnSourceAddress. */
static VOID AgxwDisplayAccountRetirementPublished(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ LONG64 NotifyQpc)
{
    LONG64 armed = InterlockedExchange64(&Adapter->PresentArmRetireQpc, 0);
    LONG64 base;
    LONG64 ticks;

    if (armed <= 0) {
        return;
    }
    AgxwDisplayAccountWait(
        &Adapter->PresentStageRetireTicks,
        &Adapter->PresentStageRetireCount,
        &Adapter->PresentStageRetireMaxTicks, armed, NotifyQpc);
    /* How many synthesized vblanks the retirement sat through.  One is the
     * floor for a free-running timer; more than one means ticks were
     * coalesced or refused. */
    base = InterlockedExchange64(&Adapter->PresentArmRetireVsyncBase, 0);
    ticks = InterlockedCompareExchange64(
        &Adapter->DisplayVsyncCallbackCount, 0, 0);
    if (ticks >= base) {
        (VOID)InterlockedExchangeAdd64(
            &Adapter->PresentStageRetireVsyncTicks, ticks - base);
    }
    (VOID)InterlockedExchange64(&Adapter->PresentArmNotifyQpc, NotifyQpc);
}

static BOOLEAN AgxwDisplayNotifyMpo3PresentId(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ ULONG64 PresentId)
{
    AGXW_DISPLAY_VSYNC_NOTIFY notify;
    uint64_t counter_ns = 0u;
    BOOLEAN callback_result = FALSE;
    NTSTATUS status;

    if (PresentId == 0u ||
        InterlockedCompareExchange(
            &Adapter->DisplayVsyncEnabled, 0, 0) == 0) {
        return FALSE;
    }
    RtlZeroMemory(&notify, sizeof(notify));
    notify.Adapter = Adapter;
    notify.MpoInfo2.LayerIndex = 0u;
    notify.MpoInfo2.PresentId = PresentId;
    notify.MpoInfo2.Flags.Value = 0u;
    if (agxw_clock_ticks_to_ns(
            (uint64_t)_ReadStatusReg(ARM64_CNTFRQ_EL0),
            (uint64_t)_ReadStatusReg(AGXW_ARM64_CNTPCT_EL0),
            &counter_ns) != AGXW_CLOCK_OK) {
        return FALSE;
    }
    notify.Data.InterruptType =
        DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2;
    notify.Data.CrtcVsyncWithMultiPlaneOverlay2.VidPnTargetId =
        APPLE_DISPLAY_VIDPN_TARGET_ID;
    notify.Data.CrtcVsyncWithMultiPlaneOverlay2
        .MultiPlaneOverlayVsyncInfoCount = 1u;
    notify.Data.CrtcVsyncWithMultiPlaneOverlay2
        .pMultiPlaneOverlayVsyncInfo = &notify.MpoInfo2;
    notify.Data.CrtcVsyncWithMultiPlaneOverlay2.PhysicalAdapterMask = 1u;
    notify.Data.Flags.ValidPhysicalAdapterMask = 1u;
    notify.Data.CrtcVsyncWithMultiPlaneOverlay2.GpuFrequency =
        AGXW_GPU_TIMESTAMP_FREQUENCY_HZ;
    notify.Data.CrtcVsyncWithMultiPlaneOverlay2.GpuClockCounter =
        counter_ns;
    {
        ULONG syncTry;
        for (syncTry = 0u; syncTry < 16u; syncTry++) {
            notify.Notified = FALSE;
            callback_result = FALSE;
            status = AgxwSynchronizeDxgkInterrupt(
                Adapter, AgxwDisplayNotifyVsyncSynchronized, &notify,
                AGXW_SYNC_DEFAULT_MSG, &callback_result);
            if (NT_SUCCESS(status) || status != STATUS_DEVICE_BUSY ||
                Adapter->Stopping || Adapter->PnpRetainedStop ||
                !Adapter->Started) {
                break;
            }
            KeStallExecutionProcessor(20u);
        }
    }
    if (!NT_SUCCESS(status) || !callback_result || !notify.Notified) {
        (VOID)InterlockedIncrement(
            &Adapter->DisplayMpoTypedNotifyFailureCount);
        return FALSE;
    }
    (VOID)AgxwCompletionQueueDpc(Adapter);
    (VOID)InterlockedIncrement(&Adapter->DisplayMpoTypedNotifyCount);
    AgxwDisplayAccountRetirementPublished(
        Adapter, KeQueryPerformanceCounter(NULL).QuadPart);
    return TRUE;
}

/* TRUE if this latch already published its VSync with the MPO3 ID. */
static BOOLEAN AgxwDisplayPublishLatchedMpoState(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_DISPLAY_MPO_STATE *State)
{
    BOOLEAN mpo3_notified = FALSE;

    AgxwDisplayPublishActiveMpoState(Adapter, State);
    if (State->Kind != AGXW_DISPLAY_MPO_NONE && !State->Enabled) {
        /* The inherited surface has physically latched.  Do not let the
         * resync path resurrect the retired user primary after plane-off. */
        (VOID)InterlockedExchangePointer(
            (PVOID volatile *)&Adapter->DisplayResyncAllocation, NULL);
        (VOID)InterlockedExchange64(&Adapter->DisplayResyncAddress, 0);
    }
#if AGXW_FLIP_DROPS_ENABLED
    if (State->Kind == AGXW_DISPLAY_MPO3 && State->PresentId != 0u) {
        /* Both callers set DisplayFlipCompletedGeneration to this flip's
         * generation first. 178-flips (F34): an older dropped flip's owed
         * PresentId goes out first (AgxwDisplayFlipDropReport), so this one
         * waits behind it in the pending slot. */
        LONG64 generation = InterlockedCompareExchange64(
            &Adapter->DisplayFlipCompletedGeneration, 0, 0);

        if (!AgxwDisplayFlipDropOwedBefore(Adapter, generation) &&
            AgxwDisplayNotifyMpo3PresentId(Adapter, State->PresentId)) {
            mpo3_notified = TRUE;
        } else {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayMpo3PendingGeneration, generation);
            (VOID)InterlockedExchange64(
                &Adapter->DisplayMpo3PendingPresentId,
                (LONG64)State->PresentId);
            KeMemoryBarrier();
            (VOID)InterlockedExchange(
                &Adapter->DisplayMpo3CompletionPending, 1);
        } else {
            return TRUE;
        }
    }
#else
    /* a254ea6f's form. */
    if (State->Kind == AGXW_DISPLAY_MPO3 && State->PresentId != 0u) {
        if (AgxwDisplayNotifyMpo3PresentId(Adapter, State->PresentId)) {
            mpo3_notified = TRUE;
        } else {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayMpo3PendingPresentId,
                (LONG64)State->PresentId);
            KeMemoryBarrier();
            (VOID)InterlockedExchange(
                &Adapter->DisplayMpo3CompletionPending, 1);
        }
    }
#endif
    return mpo3_notified;
}

#if AGXW_FLIP_DROPS_ENABLED
/* 178-flips: may the owed completion at Position go out now? Only once
 * nothing older can still complete after it (F15, F16, F24, F36):
 * - not poisoned: no flip slot holds a flip at or below Position (a slot
 *   with no generation yet is a newer one being filled, or one being
 *   released), no present at or below it is pending at the DCP, and no MPO3
 *   completion at or below it is still unreported;
 * - poisoned: AgxwQueueDisplayFlipWorker refuses to queue the worker, so the
 *   queued slots are never consumed and a pending present is never drained;
 *   only a worker pass already in flight (DisplayFlipWorkQueued, set before
 *   the pass is queued and cleared as it ends) can still complete an older
 *   flip. Wait for it, and for an older unreported MPO3 completion. */
static BOOLEAN AgxwDisplayFlipDropPublishable(
    _In_ PAGXW_ADAPTER Adapter, _In_ LONG64 Position)
{
    ULONG index;

    if (InterlockedCompareExchange(&Adapter->DisplayMpo3CompletionPending, 0, 0) != 0 &&
        InterlockedCompareExchange64(&Adapter->DisplayMpo3PendingGeneration, 0, 0) <= Position)
        return FALSE;
    if (InterlockedCompareExchange(&Adapter->DisplayFlipPoisoned, 0, 0) != 0)
        return InterlockedCompareExchange(&Adapter->DisplayFlipWorkQueued, 0, 0) == 0;
    for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
        const AGXW_DISPLAY_FLIP_SLOT *slot = &Adapter->DisplayFlipSlots[index];

        if (InterlockedCompareExchange((volatile LONG *)&slot->Busy, 0, 0) != 0 &&
            slot->Generation != 0u && (LONG64)slot->Generation <= Position)
            return FALSE;
    }
    if (InterlockedCompareExchange(&Adapter->DisplayPendingPresent.InUse, 0, 0) != 0 &&
        (LONG64)Adapter->DisplayPendingPresent.Generation <= Position)
        return FALSE;
    return TRUE;
}

/* A reported drop stays what the panel is taken to show, unless a newer
 * flip has completed meanwhile (the drain on the worker thread):
 * - its cookie becomes the effective scan address the next vblanks report,
 *   by compare-exchange against the address read before the completed
 *   generation (F37);
 * - a plane-off is published disabled, inside the active state's writer
 *   exclusion (the drain publishes through it too), and the resync no
 *   longer names the retired primary.
 * Reporting a dropped plane-off disabled is safe although the plane was not
 * actually taken off: dxgkrnl may then give the primary's pages back, and
 * when Windows takes them back our own revocation cuts the display's reach
 * (AgxwDisplayRevokeApertureRangeLocked and the removal pass,
 * AgxwDisplayServiceApertureRemoval: UnmapScanout before any page is
 * released); a standard primary is scanned through the driver's snapshot
 * slots, never through its own pages. */
static VOID AgxwDisplayFlipDropApply(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ ULONG Flags, _In_ LONG64 Position,
    _In_ LONG64 Cookie)
{
    if ((Flags & AGXW_FLIP_DROP_ENTRY_COOKIE) != 0u) {
        LONG64 seen = InterlockedCompareExchange64(
            &Adapter->DisplayFlipDisplayedAddress, 0, 0);

        if (InterlockedCompareExchange64(
                &Adapter->DisplayFlipCompletedGeneration, 0, 0) <= Position &&
            InterlockedCompareExchange64(
                &Adapter->DisplayFlipDisplayedAddress, Cookie, seen) == seen)
            (VOID)InterlockedExchange(&Adapter->DisplayFlipDisplayedAddressValid, 1);
    }
    if ((Flags & AGXW_FLIP_DROP_ENTRY_PLANE_OFF) != 0u) {
        while (InterlockedCompareExchange(
                   &Adapter->DisplayMpoActiveWriter, 1, 0) != 0) {
            YieldProcessor();
        }
        if (InterlockedCompareExchange64(
                &Adapter->DisplayFlipCompletedGeneration, 0, 0) <= Position) {
            (VOID)InterlockedIncrement(&Adapter->DisplayMpoActiveSequence);
            KeMemoryBarrier();
            Adapter->DisplayActiveMpoState.Kind =
                (Flags & AGXW_FLIP_DROP_ENTRY_MPO3) != 0u
                    ? AGXW_DISPLAY_MPO3 : AGXW_DISPLAY_MPO_BASE;
            Adapter->DisplayActiveMpoState.Enabled = FALSE;
            Adapter->DisplayActiveMpoState.PresentId = 0u;
            KeMemoryBarrier();
            (VOID)InterlockedIncrement(&Adapter->DisplayMpoActiveSequence);
            (VOID)InterlockedExchangePointer(
                (PVOID volatile *)&Adapter->DisplayResyncAllocation, NULL);
            (VOID)InterlockedExchange64(&Adapter->DisplayResyncAddress, 0);
        }
        (VOID)InterlockedExchange(&Adapter->DisplayMpoActiveWriter, 0);
    }
}

/* The head leaves the queue, once (point 1 (c)). A clear at the stop may
 * have moved the head meanwhile: then nothing is counted twice. */
static VOID AgxwDisplayFlipDropPop(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ LONG Head, _In_ BOOLEAN Reported)
{
    LONG reported;

    (VOID)InterlockedExchange(
        &Adapter->DisplayFlipDropQueue[(ULONG)Head % AGXW_FLIP_DROP_QUEUE_COUNT].Ready, 0);
    KeMemoryBarrier();
    if (InterlockedCompareExchange(&Adapter->DisplayFlipDropHead, Head + 1, Head) != Head)
        return;
    if (!Reported) {
        (VOID)InterlockedIncrement(&Adapter->DisplayFlipDrops.Unlistened);
        return;
    }
    reported = InterlockedIncrement(&Adapter->DisplayFlipDrops.Reported);
    if (reported > 0 && (reported & (reported - 1)) == 0)
        AgxwDisplayFlipDropWriteEvidence(Adapter, FALSE);
}

/* The vsync worker (PASSIVE, one at a time: DisplayVsyncWorkQueued), before
 * it builds its own notification: report the oldest owed completion if it
 * may go out (AgxwDisplayFlipDropPublishable), as its own notification,
 * through the same synchronized DxgkCbNotifyInterrupt and DPC the worker
 * uses; nothing else is touched (point 1 (a)). One per vblank, in order;
 * removed only once a notification carrying it reached dxgkrnl, or when
 * dxgkrnl has no vsync type enabled that carries it. */
static LONG AgxwDisplayFlipDropReport(_Inout_ PAGXW_ADAPTER Adapter)
{
    AGXW_DISPLAY_VSYNC_NOTIFY notify;
    AGXW_DISPLAY_MPO_STATE active;
    const AGXW_FLIP_DROP_ENTRY *entry;
    BOOLEAN callback_result = FALSE;
    NTSTATUS status;
    LONG head;
    ULONG flags;
    LONG64 position;
    LONG64 cookie;
    ULONG64 present_id;

    head = InterlockedCompareExchange(&Adapter->DisplayFlipDropHead, 0, 0);
    if (head == InterlockedCompareExchange(&Adapter->DisplayFlipDropTail, 0, 0))
        return AGXW_FLIP_DROP_REPORT_NONE;
    entry = &Adapter->DisplayFlipDropQueue[(ULONG)head % AGXW_FLIP_DROP_QUEUE_COUNT];
    if (InterlockedCompareExchange((volatile LONG *)&entry->Ready, 0, 0) == 0)
        return AGXW_FLIP_DROP_REPORT_NONE;
    KeMemoryBarrier();
    flags = entry->Flags;
    position = entry->Position;
    cookie = entry->Cookie;
    present_id = entry->PresentId;
    if (!AgxwDisplayFlipDropPublishable(Adapter, position))
        return AGXW_FLIP_DROP_REPORT_NONE;
    if (present_id != 0u) {
        if (InterlockedCompareExchange(&Adapter->DisplayVsyncEnabled, 0, 0) == 0) {
            AgxwDisplayFlipDropApply(Adapter, flags, position, cookie);
            AgxwDisplayFlipDropPop(Adapter, head, FALSE);
            return AGXW_FLIP_DROP_REPORT_NONE;
        }
        if (!AgxwDisplayNotifyMpo3PresentId(Adapter, present_id))
            return AGXW_FLIP_DROP_REPORT_DONE; /* again next vblank; nothing newer first */
        AgxwDisplayFlipDropApply(Adapter, flags, position, cookie);
        AgxwDisplayFlipDropPop(Adapter, head, TRUE);
        return AGXW_FLIP_DROP_REPORT_DONE;
    }
    RtlZeroMemory(&notify, sizeof(notify));
    notify.Adapter = Adapter;
    (VOID)AgxwDisplayReadActiveMpoState(Adapter, &active);
    if ((flags & AGXW_FLIP_DROP_ENTRY_COOKIE) != 0u &&
        InterlockedCompareExchange(&Adapter->DisplayVsyncLegacyEnabled, 0, 0) != 0) {
        notify.Data.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        notify.Data.CrtcVsync.VidPnTargetId = APPLE_DISPLAY_VIDPN_TARGET_ID;
        notify.Data.CrtcVsync.PhysicalAddress.QuadPart = cookie;
    } else if ((flags & AGXW_FLIP_DROP_ENTRY_BASE) != 0u &&
               InterlockedCompareExchange(&Adapter->DisplayVsyncMpoEnabled, 0, 0) != 0) {
        BOOLEAN enabled = (flags & AGXW_FLIP_DROP_ENTRY_PLANE_OFF) == 0u;

        notify.Data.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY;
        notify.Data.CrtcVsyncWithMultiPlaneOverlay.VidPnTargetId = APPLE_DISPLAY_VIDPN_TARGET_ID;
        notify.Data.CrtcVsyncWithMultiPlaneOverlay.PhysicalAdapterMask = 1u;
        notify.Data.Flags.ValidPhysicalAdapterMask = 1u;
        notify.MpoInfo.LayerIndex = 0u;
        notify.MpoInfo.Enabled = enabled;
        notify.MpoInfo.PhysicalAddress.QuadPart = enabled ? cookie : 0;
        notify.MpoInfo.PlaneAttributes = active.BaseAttributes;
        notify.Data.CrtcVsyncWithMultiPlaneOverlay.MultiPlaneOverlayVsyncInfoCount = 1u;
        notify.Data.CrtcVsyncWithMultiPlaneOverlay.pMultiPlaneOverlayVsyncInfo = &notify.MpoInfo;
    } else {
        AgxwDisplayFlipDropApply(Adapter, flags, position, cookie);
        AgxwDisplayFlipDropPop(Adapter, head, FALSE);
        return AGXW_FLIP_DROP_REPORT_NONE;
    }
    status = AgxwSynchronizeDxgkInterrupt(
        Adapter, AgxwDisplayNotifyVsyncSynchronized, &notify, AGXW_SYNC_DEFAULT_MSG, &callback_result);
    if (!NT_SUCCESS(status) || !callback_result || !notify.Notified) {
        (VOID)InterlockedIncrement64(&Adapter->PresentVsyncSynchronizeBusy);
        return AGXW_FLIP_DROP_REPORT_DONE; /* again next vblank */
    }
    /* As the worker: the matching DPC only once SynchronizeExecution has
     * unwound (the 0.1.627 0xB8). */
    (VOID)AgxwCompletionQueueDpc(Adapter);
    (VOID)InterlockedIncrement64(&Adapter->DisplayVsyncNotifyCount);
    AgxwDisplayFlipDropApply(Adapter, flags, position, cookie);
    AgxwDisplayFlipDropPop(Adapter, head, TRUE);
    return AGXW_FLIP_DROP_REPORT_DONE;
}
#endif /* AGXW_FLIP_DROPS_ENABLED */

/* Refresh a fallback-backed scanout surface from the primary, on vsync.
 *
 * A section-backed primary cannot be scanned out directly, so the driver
 * substitutes its own 16 KiB-contiguous pages and copies the primary into them
 * at map time.  That copy is refreshed only on a flip cache-hit, and the
 * design assumed blts would drive those flips (AgxwDisplayQueueFlipForBlt).
 *
 * Measured 2026-08-19 on a live desktop: no blt ever arrives.  CDD_PRESENT
 * entry=0 and FLIP_PRESENT entry=0, so DxgkDdiPresent is never entered at all,
 * while SCANOUT_BACKING reports fallback_backed=1 resync=0.  The panel is
 * frozen on whatever the primary held at map time, which is black, and stays
 * there no matter what the desktop draws.  DWM, explorer and ordinary GUI apps
 * all run, the source is visible, and vsync ticks at 60 Hz.
 *
 * Driving the same re-present from vsync closes it without inventing a new
 * scanout path: the flip worker calls AgxwDisplayGetOrMapSurface, hits the
 * surface cache, and the cache-hit branch already performs exactly this
 * refresh before re-presenting.
 *
 * The copy is 23.7 MB, so doing it every vsync would cost about 1.4 GB/s of
 * memcpy.  Divide it down instead.  This is a correctness floor, not the final
 * design: a primary the panel can scan out directly needs no copy at all.
 */
#define AGXW_DISPLAY_RESYNC_VSYNC_DIVISOR 6u /* ~10 Hz at 60 Hz vsync */

/* OFF. Enabling this livelocked the guest before it ever reached a desktop.
 *
 * MEASURED 0.1.589 (the first build where the resync actually ran -- 0.1.588
 * bailed at reason 4 because DisplayResyncAddress did not exist yet): the
 * guest never reached ssh and the clock watchdog eventually halted it. Most
 * CPUs sat in KiIpiWaitForRequestBarrier under KiSweepDcacheBySetWay, reached
 * from MiCopyPage and MiWaitForInPageComplete, with the rest spinning in
 * MiSpinForProtoPoolLock under MmQueryVirtualMemory.
 *
 * The cause is the work this queues. AgxwDisplayQueueFlipForBlt lands in
 * AgxwDisplayGetOrMapSurface's cache-hit branch, which calls
 * AgxwResyncDisplayFallbackBacking -- and that takes AgxwMemoryLock, the
 * driver's GLOBAL memory lock, and holds it across a 23.7 MB copy. That is
 * tolerable on an occasional flip cache-hit. At 10 Hz from a system worker
 * thread it is ~237 MB/s of memcpy under the device-wide lock, starting the
 * instant vsync and a source address exist -- which is early boot, when MM is
 * at its busiest. The whole system livelocks.
 *
 * Re-enabling this needs a design that does NOT hold AgxwMemoryLock across the
 * copy and does not re-copy an unchanged 23.7 MB surface at all. Leave it off
 * until then: with it off the driver boots in ~32 s as 0.1.588 did. */
#define AGXW_DISPLAY_RESYNC_ENABLED 0

/* The vsync timer runs at DISPATCH_LEVEL and AgxwDisplayQueueFlipForBlt walks
 * down to AgxwReferenceDisplayAllocation, which takes DeviceLock as a pushlock
 * and therefore requires APC_LEVEL or below.  Calling it straight from the
 * timer bugchecked the guest with 0x1E KMODE_EXCEPTION_NOT_HANDLED on the
 * first two boots that carried it, reproducibly, even on the no-GPU profile
 * where the display half still runs.  ExQueueWorkItem is callable at
 * DISPATCH_LEVEL, so hand the work to a PASSIVE worker and keep the timer
 * doing nothing but arithmetic. */
/* The address the vsync resync should re-present.  Prefer the one captured
 * alongside the allocation in DxgkDdiSetVidPnSourceAddress; fall back to the
 * last address a present actually put on the panel.  Measured on 0.1.588:
 * with only the fallback available the resync bailed with reason 4 forever,
 * because DisplayFlipDisplayedAddress is seeded at publication from
 * Display.PostDisplayInfo.PhysicAddress and thereafter only moved by a present
 * completion -- and this desktop never presents. */
static LONG64 AgxwDisplayResyncAddress(_In_ PAGXW_ADAPTER Adapter)
{
    LONG64 address = InterlockedCompareExchange64(
        &Adapter->DisplayResyncAddress, 0, 0);
    if (address != 0)
        return address;
    /* Gate on the flag, not on the value. The first primary sits at aperture
     * offset 0, so "== 0" means "displayed at offset 0" just as often as it
     * means "nothing displayed". */
    if (InterlockedCompareExchange(
            &Adapter->DisplayFlipDisplayedAddressValid, 0, 0) == 0)
        return 0;
    return InterlockedCompareExchange64(
        &Adapter->DisplayFlipDisplayedAddress, 0, 0);
}

static VOID AgxwDisplayResyncWorker(_In_ PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    HANDLE allocation;
    PHYSICAL_ADDRESS address;

    if (adapter == NULL)
        return;
    allocation = (HANDLE)InterlockedCompareExchangePointer(
        (PVOID volatile *)&adapter->DisplayResyncAllocation, NULL, NULL);
    address.QuadPart = AgxwDisplayResyncAddress(adapter);
    if (allocation != NULL && address.QuadPart != 0) {
        (VOID)InterlockedExchange(&adapter->DisplayResyncBailReason, 0);
        (VOID)InterlockedIncrement(&adapter->DisplayResyncFlipQueuedCount);
        (VOID)AgxwDisplayQueueFlipForBlt(adapter, allocation, address);
    }
    (VOID)InterlockedExchange(&adapter->DisplayResyncWorkQueued, 0);
}

static VOID AgxwDisplayResyncFallbackScanout(PAGXW_ADAPTER Adapter)
{
    LONG64 count;

    if (!AGXW_DISPLAY_RESYNC_ENABLED) {
        (VOID)InterlockedExchange(&Adapter->DisplayResyncBailReason, 6);
        return;
    }
    if (InterlockedCompareExchange(
            &Adapter->DisplayScanoutFallbackBacked, 0, 0) == 0) {
        (VOID)InterlockedExchange(&Adapter->DisplayResyncBailReason, 1);
        return;
    }
    count = InterlockedCompareExchange64(
        &Adapter->DisplayVsyncCallbackCount, 0, 0);
    if ((count % (LONG64)AGXW_DISPLAY_RESYNC_VSYNC_DIVISOR) != 0)
        return;
    if (InterlockedCompareExchangePointer(
            (PVOID volatile *)&Adapter->DisplayResyncAllocation,
            NULL, NULL) == NULL) {
        (VOID)InterlockedExchange(&Adapter->DisplayResyncBailReason, 3);
        return;
    }
    if (AgxwDisplayResyncAddress(Adapter) == 0) {
        (VOID)InterlockedExchange(&Adapter->DisplayResyncBailReason, 4);
        return;
    }
    /* One worker outstanding at a time.  A refresh that is still running has
     * newer contents than the one this tick would have asked for anyway. */
    if (InterlockedCompareExchange(
            &Adapter->DisplayResyncWorkQueued, 1, 0) != 0) {
        (VOID)InterlockedExchange(&Adapter->DisplayResyncBailReason, 5);
        return;
    }
    ExQueueWorkItem(&Adapter->DisplayResyncWorkItem, DelayedWorkQueue);
}

static BOOLEAN AgxwDisplayVsyncCanNotify(_In_ PAGXW_ADAPTER Adapter)
{
#if AGXW_FLIP_DROPS_ENABLED
    /* 178-flips: a poisoned flip path still owes dxgkrnl the completion of a
     * flip it dropped; the vsync runs for that and nothing else
     * (AgxwDisplayVsyncWorker). The stop's poison never qualifies. */
    return Adapter != NULL &&
        InterlockedCompareExchange(
            &Adapter->DisplayVsyncEnabled, 0, 0) != 0 &&
        (InterlockedCompareExchange(
             &Adapter->DisplayFlipPoisoned, 0, 0) == 0 ||
         AgxwDisplayFlipDropPending(Adapter)) &&
#else
    /* a254ea6f's form: poisoned, no vsync at all. */
    return Adapter != NULL &&
        InterlockedCompareExchange(
            &Adapter->DisplayVsyncEnabled, 0, 0) != 0 &&
        InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) == 0 &&
#endif
        Adapter->DisplayStarted && Adapter->Started &&
        Adapter->DxgkInterfaceSize >= RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbSynchronizeExecution) &&
        Adapter->DxgkInterface.DxgkCbSynchronizeExecution != NULL &&
        Adapter->DxgkInterface.DxgkCbNotifyInterrupt != NULL &&
        Adapter->DxgkInterface.DxgkCbQueueDpc != NULL;
}

static VOID AgxwDisplayVsyncWorkerRun(_Inout_ PAGXW_ADAPTER adapter)
{
    AGXW_DISPLAY_VSYNC_NOTIFY notify;
    AGXW_DISPLAY_MPO_STATE mpo_state;
    BOOLEAN callbackResult = FALSE;
    NTSTATUS synchronizeStatus = STATUS_UNSUCCESSFUL;
    ULONG notifyLoops = 0u;

    if (adapter == NULL)
        return;

    /* Timer DPC or hardware D590 completion published this work item -> the
     * dedicated priority-16 display thread (or CriticalWorkQueue fallback) ran it. */
    AgxwDisplayAccountWait(
        &adapter->PresentWakeVsyncWorkerTicks,
        &adapter->PresentWakeVsyncWorkerCount,
        &adapter->PresentWakeVsyncWorkerMaxTicks,
        InterlockedExchange64(&adapter->DisplayVsyncWorkerQueueQpc, 0),
        KeQueryPerformanceCounter(NULL).QuadPart);

    /* The first snapshot already includes retirements queued before this
     * worker ran. A later completion can still request another snapshot. */
    (VOID)InterlockedAnd(&adapter->DisplayVsyncWorkQueued, ~2L);
RetryNotify:
    /* Consume any pending bit-1 D590 coalesced-wake flag BEFORE reading the
     * latched retirement cookie / MPO3 state below: if D590 arrived while
     * DisplayVsyncWorkQueued was already 1 (e.g. FlipWake ran ahead of
     * VsyncWake on DisplayFlipThread), this pass already reads the updated PA
     * and avoids emitting a duplicate back-to-back CRTC_VSYNC (fakeSamePA). */
    (VOID)InterlockedCompareExchange(&adapter->DisplayVsyncWorkQueued, 1, 3);
    KeMemoryBarrier();
    callbackResult = FALSE;
    synchronizeStatus = STATUS_UNSUCCESSFUL;
    if (AgxwDisplayVsyncCanNotify(adapter)) {
        /* Report the interrupt type that can retire the flip actually
         * outstanding, not the richest type dxgkrnl happens to have enabled.
         *
         * dxgkrnl subscribes to these three independently, and it had enabled
         * the legacy CRTC_VSYNC most recently (control_interrupt_last_type 3,
         * enable 1).  The old order tested MPO2 first and, with no MPO3
         * completion to report, published
         * CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2 carrying
         * MultiPlaneOverlayVsyncInfoCount = 0: a payload that names no retired
         * PresentId and no PhysicalAddress.  Every flip this driver makes
         * arrives through the LEGACY SetVidPnSourceAddress DDI -- measured on
         * 0.1.710, mpo_check 0, mpo_set_address 0 and mpo3_completed 0 against
         * 1113 accepted flips -- and a legacy flip is retired only by the
         * PhysicalAddress cookie on DXGK_INTERRUPT_CRTC_VSYNC.  dxgkrnl was
         * therefore told a vblank had happened 88,157 times and was never once
         * told which buffer had reached the panel.
         *
         * A present with no retirement datum can only complete by timeout.
         * Measured on 0.1.710: 1,100 accepted flip presents in 1,470 s is
         * 1.336 s each, about 80 vsync periods.  That is a timeout cadence,
         * not a damage cadence, and it is why the desktop composites below
         * 1 fps while the driver's own flip queue sits idle and drained.
         *
         * Most specific first.  An MPO3 flip is retired by its PresentId, so
         * report that whenever one is pending.  Otherwise report the legacy
         * cookie whenever dxgkrnl subscribed to it.  The bare zero-plane MPO2
         * tick survives only for the case where legacy is NOT enabled, so a
         * subscriber still learns the vblank occurred. */
#if AGXW_FLIP_DROPS_ENABLED
        /* 178-flips: the oldest owed completion of a dropped flip goes out
         * first, as this vblank's notification, once nothing older can still
         * complete (AgxwDisplayFlipDropReport). Poisoned, the vblank goes out
         * only for such a completion or an MPO3 one still unreported. */
        if (AgxwDisplayFlipDropReport(adapter) == AGXW_FLIP_DROP_REPORT_DONE ||
            (InterlockedCompareExchange(
                 &adapter->DisplayFlipPoisoned, 0, 0) != 0 &&
             InterlockedCompareExchange(
                 &adapter->DisplayMpo3CompletionPending, 0, 0) == 0)) {
            goto WorkerDone;
        }
#endif
        RtlZeroMemory(&notify, sizeof(notify));
        notify.Adapter = adapter;
        if (InterlockedCompareExchange(
                &adapter->DisplayVsyncEnabled, 0, 0) != 0 &&
            InterlockedCompareExchange(
                &adapter->DisplayMpo3CompletionPending, 0, 0) != 0) {
            ULONG64 present_id =
                (ULONG64)InterlockedCompareExchange64(
                    &adapter->DisplayMpo3PendingPresentId, 0, 0);

            if (AgxwDisplayNotifyMpo3PresentId(adapter, present_id)) {
                (VOID)InterlockedExchange(
                    &adapter->DisplayMpo3CompletionPending, 0);
                AgxwQueueDisplayFlipWorker(adapter);
                (VOID)InterlockedIncrement64(
                    &adapter->DisplayVsyncNotifyMpo2Count);
            }
            goto WorkerDone;
        } else if (InterlockedCompareExchange(
                       &adapter->DisplayVsyncLegacyEnabled, 0, 0) != 0) {
            notify.Data.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
            notify.Data.CrtcVsync.VidPnTargetId =
                APPLE_DISPLAY_VIDPN_TARGET_ID;
            /* This is the exact segment cookie dxgkrnl supplied, not DCP's
             * CPU physical page.  Managed completions replace the inherited
             * POST seed with DisplayPendingPresent.PrimaryAddress, which is
             * verbatim the Args->PrimaryAddress of the flip that DCP has now
             * confirmed on the panel. */
            notify.Data.CrtcVsync.PhysicalAddress.QuadPart =
                InterlockedCompareExchange64(
                    &adapter->DisplayFlipDisplayedAddress, 0, 0);
            (VOID)InterlockedExchange64(
                &adapter->DisplayVsyncLastReportedAddress,
                notify.Data.CrtcVsync.PhysicalAddress.QuadPart);
            (VOID)InterlockedIncrement64(
                &adapter->DisplayVsyncNotifyLegacyCount);
        } else if (InterlockedCompareExchange(
                       &adapter->DisplayVsyncMpo2Enabled, 0, 0) != 0) {
            uint64_t counter_ns = 0u;

            if (agxw_clock_ticks_to_ns(
                    (uint64_t)_ReadStatusReg(ARM64_CNTFRQ_EL0),
                    (uint64_t)_ReadStatusReg(AGXW_ARM64_CNTPCT_EL0),
                    &counter_ns) != AGXW_CLOCK_OK) {
                goto WorkerDone;
            }
            notify.Data.InterruptType =
                DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay2.VidPnTargetId =
                APPLE_DISPLAY_VIDPN_TARGET_ID;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay2
                .PhysicalAdapterMask = 1u;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay2
                .MultiPlaneOverlayVsyncInfoCount = 0u;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay2
                .pMultiPlaneOverlayVsyncInfo = NULL;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay2.GpuFrequency =
                AGXW_GPU_TIMESTAMP_FREQUENCY_HZ;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay2.GpuClockCounter =
                counter_ns;
            notify.Data.Flags.ValidPhysicalAdapterMask = 1u;
            (VOID)InterlockedIncrement64(
                &adapter->DisplayVsyncNotifyMpo2Count);
        } else if (InterlockedCompareExchange(
                       &adapter->DisplayVsyncMpoEnabled, 0, 0) != 0) {
            notify.Data.InterruptType =
                DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay.VidPnTargetId =
                APPLE_DISPLAY_VIDPN_TARGET_ID;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay
                .PhysicalAdapterMask = 1u;
            notify.Data.Flags.ValidPhysicalAdapterMask = 1u;
            if (AgxwDisplayReadActiveMpoState(adapter, &mpo_state) &&
                mpo_state.Kind == AGXW_DISPLAY_MPO_BASE) {
                notify.MpoInfo.LayerIndex = 0u;
                notify.MpoInfo.Enabled = mpo_state.Enabled;
                notify.MpoInfo.PhysicalAddress.QuadPart =
                    mpo_state.Enabled
                        ? InterlockedCompareExchange64(
                              &adapter->DisplayFlipDisplayedAddress, 0, 0)
                        : 0;
                notify.MpoInfo.PlaneAttributes =
                    mpo_state.BaseAttributes;
                notify.Data.CrtcVsyncWithMultiPlaneOverlay
                    .MultiPlaneOverlayVsyncInfoCount = 1u;
                notify.Data.CrtcVsyncWithMultiPlaneOverlay
                    .pMultiPlaneOverlayVsyncInfo = &notify.MpoInfo;
            }
            (VOID)InterlockedIncrement64(
                &adapter->DisplayVsyncNotifyMpoCount);
        } else {
            notify.Data.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
            notify.Data.CrtcVsync.VidPnTargetId =
                APPLE_DISPLAY_VIDPN_TARGET_ID;
            notify.Data.CrtcVsync.PhysicalAddress.QuadPart =
                InterlockedCompareExchange64(
                    &adapter->DisplayFlipDisplayedAddress, 0, 0);
            (VOID)InterlockedExchange64(
                &adapter->DisplayVsyncLastReportedAddress,
                notify.Data.CrtcVsync.PhysicalAddress.QuadPart);
            (VOID)InterlockedIncrement64(
                &adapter->DisplayVsyncNotifyLegacyCount);
        }
        {
            LONG64 notifyStart = KeQueryPerformanceCounter(NULL).QuadPart;
            LONG64 notifyEnd;
            ULONG syncTry;

            for (syncTry = 0u; syncTry < 16u; syncTry++) {
                notify.Notified = FALSE;
                callbackResult = FALSE;
                synchronizeStatus = AgxwSynchronizeDxgkInterrupt(
                    adapter, AgxwDisplayNotifyVsyncSynchronized, &notify, AGXW_SYNC_DEFAULT_MSG,
                    &callbackResult);
                if (NT_SUCCESS(synchronizeStatus) ||
                    synchronizeStatus != STATUS_DEVICE_BUSY ||
                    adapter->Stopping || adapter->PnpRetainedStop ||
                    !adapter->Started) {
                    break;
                }
                KeStallExecutionProcessor(20u);
            }
            notifyEnd = KeQueryPerformanceCounter(NULL).QuadPart;
            AgxwDisplayAccountWait(
                &adapter->PresentVsyncNotifyTicks,
                &adapter->PresentVsyncNotifyCostCount,
                &adapter->PresentVsyncNotifyMaxTicks,
                notifyStart, notifyEnd);
            /* AgxwSynchronizeDxgkInterrupt only TRIES the mutex, so a lost
             * race publishes nothing at all and the outstanding retirement
             * waits another whole vblank.  Count that explicitly. */
            if (!NT_SUCCESS(synchronizeStatus)) {
                (VOID)InterlockedIncrement64(
                    &adapter->PresentVsyncSynchronizeBusy);
            } else if (callbackResult && notify.Notified) {
                AgxwDisplayAccountRetirementPublished(adapter, notifyEnd);
            }
        }
        if (NT_SUCCESS(synchronizeStatus) && callbackResult &&
            notify.Notified) {
            /* DxgkCbQueueDpc is legal at any IRQL, but do not request it
             * inside the synchronized DIRQL callback.  Two consecutive
             * 0.1.627 boots failed with ATTEMPTED_SWITCH_FROM_DPC (0xB8):
             * the original System worker's saved stack contained this
             * synchronize callback and the return from DxgkCbQueueDpc.
             * Publishing the interrupt remains serialized at DIRQL; asking
             * for its matching DPC after SynchronizeExecution has completely
             * unwound prevents dxgkrnl from trying to dispatch a thread from
             * inside that raised-IRQL boundary. */
            (VOID)AgxwCompletionQueueDpc(adapter);
            (VOID)InterlockedIncrement64(
                &adapter->DisplayVsyncNotifyCount);
        }
    }

WorkerDone:
    /* DisplayVsyncWorkQueued bit 0 = worker active, bit 1 = D590 hardware
     * VBlank completion arrived while worker was running.  Atomically clear
     * bit 1 and re-notify, or transition to 0 only when no retirement is owed. */
    for (;;) {
        LONG cur = InterlockedCompareExchange(&adapter->DisplayVsyncWorkQueued, 0, 0);
        if ((cur & 2) != 0 && notifyLoops < 3u && AgxwDisplayVsyncCanNotify(adapter)) {
            if (InterlockedCompareExchange(&adapter->DisplayVsyncWorkQueued, 1, cur) == cur) {
                notifyLoops++;
                goto RetryNotify;
            }
            continue;
        }
        if (InterlockedCompareExchange(&adapter->DisplayVsyncWorkQueued, 0, cur) == cur) {
            break;
        }
    }
    /* The timer or D590 trigger transferred this rundown reference when it
     * queued us.  This release is the callback's final adapter access:
     * RemoveDevice may free the adapter as soon as the rundown count reaches
     * zero. */
    ExReleaseRundownProtection(&adapter->DisplayVsyncRundown);
}

static VOID AgxwDisplayVsyncWorker(_In_ PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    KPRIORITY prevPriority;

    if (adapter == NULL)
        return;
    /* Match completion worker priority on the CriticalWorkQueue fallback. */
    prevPriority = KeSetPriorityThread(
        KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 8);
    AgxwDisplayVsyncWorkerRun(adapter);
    (VOID)KeSetPriorityThread(KeGetCurrentThread(), prevPriority);
}

/* FAILURE-MODES-vsync-schedule.md: the CRTC_VSYNC timer is a ONE-SHOT armed
 * for an absolute due point on the performance counter (AgxwQpcAnyIrql).
 * A periodic high-resolution ExTimer re-queued from its late expiry measured
 * 8.4-8.9 ms per 8.333 ms period on J316c (114-117 Hz).  Arming only while
 * enabled and re-checking after ExSetTimer keeps disable/stop authoritative
 * (V1); the delay is clamped so a past due point cannot storm (V3). */
#define AGXW_VSYNC_MIN_DELAY_100NS 1000ll

/* Kept outside AGXW_ADAPTER, whose layout is frozen for the crash-snapshot
 * decoders; one display adapter per system.  Performance-counter due point
 * of the armed tick. */
static volatile LONG64 g_AgxwVsyncNextDueQpc;
static volatile LONG64 g_AgxwVsyncQpcFrequency;
/* V7: serializes "read due point, decide, store, ExSetTimer" across the timer
 * callback, the swap-completion re-phase and ControlInterrupt(enable), so the
 * last due point stored is the one armed and an older callback cannot
 * overwrite a newer re-phase.  Only ExSetTimer/ExCancelTimer run under it
 * (V8).  Initialized once in DriverEntry, before any adapter exists. */
static KSPIN_LOCK g_AgxwVsyncScheduleLock;

VOID AgxwDisplayVsyncScheduleInit(VOID)
{
    KeInitializeSpinLock(&g_AgxwVsyncScheduleLock);
}

/* B2: 0 when the frequency is unknown; callers then do not arm. */
static LONG64 AgxwVsyncQpcFrequency(VOID)
{
    LONG64 freq = InterlockedCompareExchange64(&g_AgxwVsyncQpcFrequency, 0, 0);

    if (freq <= 0) {
        LARGE_INTEGER f;

        (VOID)KeQueryPerformanceCounter(&f);
        freq = f.QuadPart;
        if (freq > 0) {
            (VOID)InterlockedExchange64(&g_AgxwVsyncQpcFrequency, freq);
        }
    }
    return freq;
}

static LONGLONG AgxwVsyncPeriodQpc(LONG Period100ns, LONG64 Freq)
{
    return ((LONGLONG)Period100ns * Freq) / 10000000ll;
}

/* Caller holds g_AgxwVsyncScheduleLock. */
static VOID AgxwDisplayVsyncArmAtLocked(_Inout_ PAGXW_ADAPTER Adapter,
                                        LONGLONG DueQpc, LONGLONG NowQpc,
                                        LONG64 Freq)
{
    EXT_SET_PARAMETERS timerParams;
    LONGLONG delayQpc = DueQpc - NowQpc;
    LONGLONG delay;

    if (Adapter->DisplayVsyncTimer == NULL || Freq <= 0 ||
        InterlockedCompareExchange(&Adapter->DisplayVsyncEnabled, 0, 0) == 0) {
        return;
    }
    /* B2: callers keep the due point within a few periods; clamp to one
     * second anyway so the multiply cannot overflow. */
    if (delayQpc > Freq) {
        delayQpc = Freq;
        DueQpc = NowQpc + Freq;
    }
    delay = delayQpc > 0 ? (delayQpc * 10000000ll) / Freq : 0;
    /* V3/V9: never fire sooner than 0.1 ms, but keep the requested due point
     * stored so the absolute schedule does not shift. */
    if (delay < AGXW_VSYNC_MIN_DELAY_100NS) {
        delay = AGXW_VSYNC_MIN_DELAY_100NS;
    }
    (VOID)InterlockedExchange64(&g_AgxwVsyncNextDueQpc, DueQpc);
    ExInitializeSetTimerParameters(&timerParams);
    timerParams.NoWakeTolerance = 0;
    (VOID)ExSetTimer(Adapter->DisplayVsyncTimer, -delay, 0, &timerParams);
    if (InterlockedCompareExchange(&Adapter->DisplayVsyncEnabled, 0, 0) == 0) {
        (VOID)ExCancelTimer(Adapter->DisplayVsyncTimer, NULL);
    }
}

/* Re-phase or enable: arm one period (plus Extra100ns) from now.  The newest
 * arm always wins (V7). */
static VOID AgxwDisplayVsyncArmFromNow(_Inout_ PAGXW_ADAPTER Adapter,
                                       LONG Period100ns)
{
    const LONG64 freq = AgxwVsyncQpcFrequency();
    KIRQL oldIrql;
    LONGLONG nowQpc;

    KeAcquireSpinLock(&g_AgxwVsyncScheduleLock, &oldIrql);
    nowQpc = AgxwQpcAnyIrql();
    AgxwDisplayVsyncArmAtLocked(Adapter,
                                nowQpc + AgxwVsyncPeriodQpc(Period100ns, freq),
                                nowQpc, freq);
    KeReleaseSpinLock(&g_AgxwVsyncScheduleLock, oldIrql);
}

/* Timer callback: advance the schedule from a due point that has passed, or
 * re-arm a due point that is still owed (a newer re-phase, or an early
 * expiry) unchanged (agxw_vsync_callback_next_due, V7/V9). */
static VOID AgxwDisplayVsyncArmNextTick(_Inout_ PAGXW_ADAPTER Adapter,
                                        LONG Period100ns)
{
    const LONG64 freq = AgxwVsyncQpcFrequency();
    const LONGLONG periodQpc =
        Period100ns > 0 ? AgxwVsyncPeriodQpc(Period100ns, freq) : 0;
    KIRQL oldIrql;
    LONGLONG nowQpc;
    int64_t nextQpc = 0;

    if (periodQpc <= 0) {
        return;
    }
    KeAcquireSpinLock(&g_AgxwVsyncScheduleLock, &oldIrql);
    nowQpc = AgxwQpcAnyIrql();
    if (agxw_vsync_callback_next_due(
            InterlockedCompareExchange64(&g_AgxwVsyncNextDueQpc, 0, 0),
            nowQpc, periodQpc, &nextQpc)) {
        AgxwDisplayVsyncArmAtLocked(Adapter, nextQpc, nowQpc, freq);
    }
    KeReleaseSpinLock(&g_AgxwVsyncScheduleLock, oldIrql);
}

/* Phase-lock the fallback periodic VSync timer to DCP's real hardware VBlank
 * (D590 swap completion) and immediately wake the VSync worker to publish the
 * newly-latched retirement cookie.  Eliminates the ~9.3 ms double-VBlank stall
 * caused by waiting for an unsynchronized free-running software timer after
 * hardware VBlank retirement. */
static VOID AgxwDisplayTriggerHardwareVsync(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ BOOLEAN AlreadyNotified)
{
    LONG period100ns;
    KIRQL oldIrql;
    LONG cur;

    if (Adapter == NULL ||
        !ExAcquireRundownProtection(&Adapter->DisplayVsyncRundown)) {
        return;
    }
    if (!AgxwDisplayVsyncCanNotify(Adapter)) {
        ExReleaseRundownProtection(&Adapter->DisplayVsyncRundown);
        return;
    }
    (VOID)InterlockedExchange64(&Adapter->DisplayVsyncLastHwQpc,
                                KeQueryPerformanceCounter(NULL).QuadPart);
    period100ns = InterlockedCompareExchange(
        &Adapter->DisplayVsyncPeriod100ns, 0, 0);
    KeAcquireSpinLock(&Adapter->DisplayVsyncTimerLock, &oldIrql);
    if (period100ns > 0 && Adapter->DisplayVsyncTimer != NULL &&
        InterlockedCompareExchange(&Adapter->DisplayVsyncEnabled, 0, 0) != 0) {
        /* Give DCP's real hardware D590 a 1.5 ms grace margin past one nominal
         * frame period so normal swap-completion jitter (0.8-1.5 ms under load)
         * does not let the fallback software timer beat D590 and double-fire
         * CRTC_VSYNC for the same VBlank (measured ~128-132 Hz at 0.75 ms). */
        AgxwDisplayVsyncArmFromNow(Adapter, period100ns + 15000);
    }
    KeReleaseSpinLock(&Adapter->DisplayVsyncTimerLock, oldIrql);
    if (AlreadyNotified &&
        InterlockedCompareExchange(
            &Adapter->DisplayVsyncLegacyEnabled, 0, 0) == 0) {
        /* MPO3 PresentId VSync was just delivered on this D590 and legacy
         * CRTC_VSYNC is not enabled; timer is now phase-locked, so do not emit
         * a redundant zero-plane MPO2 VSync on the same hardware VBlank.
         * When DisplayVsyncLegacyEnabled != 0, dxgkrnl explicitly subscribed
         * to DXGK_INTERRUPT_CRTC_VSYNC (which carries PhysicalAddress instead
         * of MPO2's PA=0x0) and must still receive it. */
        ExReleaseRundownProtection(&Adapter->DisplayVsyncRundown);
        return;
    }
    cur = InterlockedCompareExchange(&Adapter->DisplayVsyncWorkQueued, 0, 0);
    for (;;) {
        LONG next = (cur == 0) ? 1 : (cur | 2);
        LONG seen = InterlockedCompareExchange(
            &Adapter->DisplayVsyncWorkQueued, next, cur);
        if (seen == cur) {
            if (cur == 0) {
                (VOID)InterlockedExchange64(
                    &Adapter->DisplayVsyncWorkerQueueQpc,
                    KeQueryPerformanceCounter(NULL).QuadPart);
                if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
                    AgxwDisplayVsyncWorkerRun(Adapter);
                } else {
                    AgxwDisplayDispatchVsyncWork(Adapter);
                }
            } else {
                ExReleaseRundownProtection(&Adapter->DisplayVsyncRundown);
            }
            return;
        }
        cur = seen;
    }
}

static VOID AgxwDisplayVsyncTimerCallback(
    _In_ PEX_TIMER Timer, _In_opt_ PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    AGXW_UNUSED(Timer);
    if (adapter == NULL ||
        !ExAcquireRundownProtection(&adapter->DisplayVsyncRundown)) {
        return;
    }
    /* V2: schedule the next tick before any early return below. */
    AgxwDisplayVsyncArmNextTick(
        adapter,
        InterlockedCompareExchange(&adapter->DisplayVsyncPeriod100ns, 0, 0));
    (VOID)InterlockedIncrement64(&adapter->DisplayVsyncCallbackCount);
    if (!AgxwDisplayVsyncCanNotify(adapter)) {
        ExReleaseRundownProtection(&adapter->DisplayVsyncRundown);
        return;
    }
    /* When a real hardware flip is in flight to DCP, actively submitting to
     * PresentScanout, or completing in DisplayCompletionSlots, suppress
     * synthetic timer VSyncs with the stale PA until a genuine watchdog
     * deadline elapses (>= 25 ms, or period + 10 ms for low refresh modes).
     * Do NOT suppress merely for a parked flip in DisplayFlipSlots (e.g. a
     * primary waiting on GPU write retirement), so DWM's VSync clock is never
     * starved while a flip is parked before reaching DCP. */
    if (InterlockedCompareExchange(&adapter->DisplayPendingPresent.InUse, 0, 0) != 0 ||
        InterlockedCompareExchange(&adapter->DisplayPresentSubmitting, 0, 0) != 0 ||
        AgxwDisplayHasReadyCompletion(adapter)) {
        LARGE_INTEGER freq;
        LONGLONG nowQpc = KeQueryPerformanceCounter(&freq).QuadPart;
        LONGLONG submitQpc = InterlockedCompareExchange64(
            &adapter->DisplayPendingSubmitQpc, 0, 0);
        LONGLONG hwQpc = InterlockedCompareExchange64(
            &adapter->DisplayVsyncLastHwQpc, 0, 0);
        LONGLONG refQpc = (submitQpc > hwQpc) ? submitQpc : hwQpc;
        LONG period100ns = InterlockedCompareExchange(
            &adapter->DisplayVsyncPeriod100ns, 0, 0);
        ULONGLONG periodUs = (period100ns > 0)
                                 ? ((ULONGLONG)period100ns / 10ull)
                                 : 8333ull;
        ULONGLONG watchdogUs = (periodUs + 10000ull > 25000ull)
                                   ? (periodUs + 10000ull)
                                   : 25000ull;

        if (refQpc > 0 && freq.QuadPart > 0 && nowQpc >= refQpc) {
            LONGLONG watchdogTicks = (LONGLONG)(
                ((ULONGLONG)freq.QuadPart * watchdogUs) / 1000000ull);
            if ((nowQpc - refQpc) < watchdogTicks) {
                ExReleaseRundownProtection(&adapter->DisplayVsyncRundown);
                return;
            }
        }
    }
    AgxwDisplayResyncFallbackScanout(adapter);
    if (InterlockedCompareExchange(
            &adapter->DisplayVsyncWorkQueued, 1, 0) != 0) {
        /* The previous worker has not run yet, so this vblank publishes
         * nothing.  An outstanding retirement pays a whole extra period. */
        (VOID)InterlockedIncrement64(&adapter->PresentVsyncTickCoalesced);
        ExReleaseRundownProtection(&adapter->DisplayVsyncRundown);
        return;
    }
    (VOID)InterlockedExchange64(
        &adapter->DisplayVsyncWorkerQueueQpc,
        KeQueryPerformanceCounter(NULL).QuadPart);

    /* Never enter dxgkrnl's interrupt-synchronization boundary from this
     * timer DPC.  The PASSIVE worker owns both that operation and the rundown
     * reference acquired above; coalescing means at most one worker exists. */
    AgxwDisplayDispatchVsyncWork(adapter);
}

_Use_decl_annotations_
NTSTATUS AgxwControlDisplayVsync(
    PAGXW_ADAPTER Adapter, DXGK_INTERRUPT_TYPE InterruptType,
    BOOLEAN EnableInterrupt)
{
    KIRQL oldIrql;
    LONG period100ns;
    ULONG suppress = 0;

    /* Evidence first, decisions second: the synthesized CRTC_VSYNC timer is
     * this adapter's ONLY interrupt-shaped display event, so a boot that goes
     * globally quiet must be able to show, from its dump alone, whether
     * dxgkrnl disarmed it (VsyncDisableCount) or asked for a type this driver
     * refuses (RefusedCount + LastType -- CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY
     * being the expected offender once any MPO plane is accepted).  Cheap
     * interlocked scalars; DxgkDdiControlInterrupt runs at DISPATCH_LEVEL. */
    if (Adapter != NULL) {
        (VOID)InterlockedExchange(
            &Adapter->ControlInterruptLastType, (LONG)InterruptType);
        (VOID)InterlockedExchange(
            &Adapter->ControlInterruptLastEnable,
            EnableInterrupt ? 1 : 0);
        if (!EnableInterrupt &&
            InterruptType == DXGK_INTERRUPT_CRTC_VSYNC) {
            (VOID)InterlockedIncrement(
                &Adapter->ControlInterruptVsyncDisableCount);
        }
    }

    /*
     * Stability experiment knob: AgxwSuppressVsync=1 refuses to arm the VSync
     * timer.
     *
     * A GPU-active session ends in IRQL_UNEXPECTED_VALUE (0xC8, all parameters
     * zero) and does so SOONER the more display work runs -- measured 45s with
     * a compositing desktop against 80-120s without. The only thing on the
     * display path with a fixed high rate is this timer: 1209 notifications in
     * roughly twenty seconds (60Hz, period_100ns=166667), each one raising to
     * DIRQL through DxgkCbSynchronizeExecution to call DxgkCbNotifyInterrupt.
     * That is the load-bearing candidate, and this knob is how the experiment
     * gets run without disturbing anything else.
     *
     * Suppressing it stalls a compositor that waits on vblank, so it is a
     * diagnostic, not a fix, and it defaults to off.
     */
    /* DxgkDdiControlInterrupt runs at DISPATCH_LEVEL; the snapshot is what
     * makes this knob legal to consult here at all. */
    if (Adapter != NULL && EnableInterrupt &&
        (suppress = (ULONG)InterlockedCompareExchange(
             &Adapter->TunableSuppressVsync, 0, 0)) != 0u) {
        KeAcquireSpinLock(&Adapter->DisplayVsyncTimerLock, &oldIrql);
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncLegacyEnabled, 0);
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpoEnabled, 0);
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpo2Enabled, 0);
        /*
         * CANCEL, do not merely decline to arm.  ExSetTimer below creates a
         * PERIODIC timer, which keeps firing until ExCancelTimer regardless of
         * DisplayVsyncEnabled, so refusing a later enable did nothing once
         * anything had armed it: measured 2026-08-18 with the knob set, the
         * timer's own callback counter (DisplayVsyncCallbackCount, bumped in
         * AgxwDisplayVsyncTimerCallback) kept climbing 0x360 -> 0x5e9.
         *
         * The knob was therefore a no-op, and every earlier result attributed
         * to it -- including "45s compositing vs 80-120s idle" -- was measured
         * with the timer still running and has to be re-taken.
         */
        if (Adapter->DisplayVsyncTimer != NULL) {
            KIRQL schedIrql;

            KeAcquireSpinLock(&g_AgxwVsyncScheduleLock, &schedIrql);
            (VOID)InterlockedExchange64(&g_AgxwVsyncNextDueQpc, 0);
            (VOID)ExCancelTimer(Adapter->DisplayVsyncTimer, NULL);
            KeReleaseSpinLock(&g_AgxwVsyncScheduleLock, schedIrql);
        }
        KeReleaseSpinLock(&Adapter->DisplayVsyncTimerLock, oldIrql);
        return STATUS_SUCCESS;
    }

    if (Adapter == NULL ||
        (InterruptType != DXGK_INTERRUPT_CRTC_VSYNC &&
         InterruptType !=
             DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY &&
         InterruptType !=
             DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2)) {
        if (Adapter != NULL) {
            (VOID)InterlockedIncrement(
                &Adapter->ControlInterruptRefusedCount);
        }
        return STATUS_NOT_IMPLEMENTED;
    }
    /* Serialize the three independent subscriptions with D590 rephasing.
     * Repeated enables must preserve the next deadline, even at 120 Hz. */
    KeAcquireSpinLock(&Adapter->DisplayVsyncTimerLock, &oldIrql);
    if (EnableInterrupt) {
        if (!Adapter->DisplayStarted ||
            InterlockedCompareExchange(
                &Adapter->DisplayFlipPoisoned, 0, 0) != 0 ||
            InterlockedCompareExchange(
                &Adapter->DisplayVsyncRundownCompleted, 0, 0) != 0 ||
            Adapter->DisplayVsyncTimer == NULL) {
#if AGXW_FLIP_DROPS_ENABLED
            /* 178-flips, point 2: the refusal stays (boots 164-166 ran it);
             * counted while poisoned, and whether a dropped flip's completion
             * was owed at that moment (it then has no vblank to go out in). */
            if (InterlockedCompareExchange(
                    &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
                (VOID)InterlockedIncrement(
                    &Adapter->DisplayFlipDrops.VsyncEnableRefusedPoisoned);
                if (InterlockedCompareExchange(&Adapter->DisplayFlipDropTail, 0, 0) !=
                    InterlockedCompareExchange(&Adapter->DisplayFlipDropHead, 0, 0))
                    (VOID)InterlockedIncrement(
                        &Adapter->DisplayFlipDrops.VsyncEnableRefusedOwed);
            }
#endif
            KeReleaseSpinLock(&Adapter->DisplayVsyncTimerLock, oldIrql);
            return STATUS_DEVICE_NOT_READY;
        }
        period100ns = InterlockedCompareExchange(
            &Adapter->DisplayVsyncPeriod100ns, 0, 0);
        if (period100ns <= 0) {
            KeReleaseSpinLock(&Adapter->DisplayVsyncTimerLock, oldIrql);
            return STATUS_GRAPHICS_INVALID_FREQUENCY;
        }
        if (InterruptType == DXGK_INTERRUPT_CRTC_VSYNC) {
            (VOID)InterlockedExchange(
                &Adapter->DisplayVsyncLegacyEnabled, 1);
        } else if (InterruptType ==
                   DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY) {
            (VOID)InterlockedExchange(
                &Adapter->DisplayVsyncMpoEnabled, 1);
        } else {
            (VOID)InterlockedExchange(
                &Adapter->DisplayVsyncMpo2Enabled, 1);
        }
        if (InterlockedExchange(&Adapter->DisplayVsyncEnabled, 1) == 0) {
            AgxwDisplayVsyncArmFromNow(Adapter, period100ns);
        }
    } else {
        if (InterruptType == DXGK_INTERRUPT_CRTC_VSYNC) {
            (VOID)InterlockedExchange(
                &Adapter->DisplayVsyncLegacyEnabled, 0);
        } else if (InterruptType ==
                   DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY) {
            (VOID)InterlockedExchange(
                &Adapter->DisplayVsyncMpoEnabled, 0);
        } else {
            (VOID)InterlockedExchange(
                &Adapter->DisplayVsyncMpo2Enabled, 0);
        }
        LONG any_enabled =
            InterlockedCompareExchange(
                &Adapter->DisplayVsyncLegacyEnabled, 0, 0) |
            InterlockedCompareExchange(
                &Adapter->DisplayVsyncMpoEnabled, 0, 0) |
            InterlockedCompareExchange(
                &Adapter->DisplayVsyncMpo2Enabled, 0, 0);

        (VOID)InterlockedExchange(
            &Adapter->DisplayVsyncEnabled, any_enabled != 0 ? 1 : 0);
        if (any_enabled == 0 && Adapter->DisplayVsyncTimer != NULL) {
            KIRQL schedIrql;

            KeAcquireSpinLock(&g_AgxwVsyncScheduleLock, &schedIrql);
            (VOID)InterlockedExchange64(&g_AgxwVsyncNextDueQpc, 0);
            (VOID)ExCancelTimer(Adapter->DisplayVsyncTimer, NULL);
            KeReleaseSpinLock(&g_AgxwVsyncScheduleLock, schedIrql);
        }
    }
    KeReleaseSpinLock(&Adapter->DisplayVsyncTimerLock, oldIrql);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwGetScanLine(
    const HANDLE hAdapter, DXGKARG_GETSCANLINE *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || Args == NULL ||
        Args->VidPnTargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    if (AgxwIsUnifiedOwner(adapter))
        return STATUS_NOT_SUPPORTED;

    /*
     * DCP exposes completed swaps but no raster scan counter or periodic
     * hardware vblank edge.  Do not invent a scan position from wall-clock
     * time: it would have no phase relationship with the panel.  The working
     * UTM/virtio full-WDDM implementation uses the same representation for a
     * scanout engine without a per-line model: always in vblank, line zero.
     * This tells legacy present-statistics callers that there is no active
     * scan interval to wait out.  The independently synchronized CRTC_VSYNC
     * timer remains the source of WDDM refresh notifications.
     *
     * Target dxgkrnl also requires GetScanLine and ControlInterrupt to be
     * registered as an all-or-neither pair.  Keeping this callback next to
     * AgxwControlDisplayVsync makes that display contract explicit.
     */
    Args->InVerticalBlank = TRUE;
    Args->ScanLine = 0u;
    return STATUS_SUCCESS;
}

static PAGXW_DISPLAY_FLIP_SLOT AgxwDisplayTakeNextFlip(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    PAGXW_DISPLAY_FLIP_SLOT oldest = NULL;
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
        PAGXW_DISPLAY_FLIP_SLOT slot = &Adapter->DisplayFlipSlots[index];

        if (InterlockedCompareExchange(&slot->Busy, 0, 0) == 0 ||
            InterlockedCompareExchange(&slot->Ready, 0, 0) !=
                AGXW_DISPLAY_FLIP_READY ||
            slot->Generation == 0u) {
            continue;
        }
        if (oldest == NULL || slot->Generation < oldest->Generation) {
            oldest = slot;
        }
    }
    return oldest;
}

static PAGXW_DISPLAY_COMPLETION_SLOT AgxwDisplayTakeNextCompletion(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    PAGXW_DISPLAY_COMPLETION_SLOT oldest = NULL;
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_COMPLETION_SLOT_COUNT; index++) {
        PAGXW_DISPLAY_COMPLETION_SLOT slot =
            &Adapter->DisplayCompletionSlots[index];

        if (InterlockedCompareExchange(&slot->Busy, 0, 0) == 0 ||
            slot->Sequence == 0u) {
            continue;
        }
        if (oldest == NULL || slot->Sequence < oldest->Sequence) {
            oldest = slot;
        }
    }
    if (oldest == NULL ||
        InterlockedCompareExchange(&oldest->Ready, 0, 0) == 0) {
        return NULL;
    }
    return oldest;
}

static BOOLEAN AgxwDisplayHasReadyFlip(_In_ PAGXW_ADAPTER Adapter)
{
    /* Deferred generations are ordered for child-D0 replay, but must not
     * prevent a newer READY SetAddress (which already returned SUCCESS) from
     * receiving its bounded inherited-framebuffer compatibility completion. */
    return AgxwDisplayTakeNextFlip(Adapter) != NULL;
}

static BOOLEAN AgxwDisplayHasReadyCompletion(_In_ PAGXW_ADAPTER Adapter)
{
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_COMPLETION_SLOT_COUNT; index++) {
        if (InterlockedCompareExchange(
                &Adapter->DisplayCompletionSlots[index].Ready, 0, 0) != 0) {
            return TRUE;
        }
    }
    return FALSE;
}

/* The v3 callback is nonpaged, reentrant, and lock-free. It never invokes the
 * interface; it only publishes one immutable event and asks dxgkrnl for the
 * ordinary adapter DPC, which in turn queues the PASSIVE worker. */
static VOID AgxwDisplayPresentCompletion(
    _In_opt_ PVOID Context,
    _In_ const struct apple_display_present_completion *Completion)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_DISPLAY_COMPLETION_SLOT slot;
    BOOLEAN diagnosticsEnabled;
    LONG pendingAtEntry = 0;

    if (adapter == NULL) {
        return;
    }
    diagnosticsEnabled = AgxwDiagnosticsCountersEnabled(adapter);
    if (diagnosticsEnabled) {
        pendingAtEntry = InterlockedCompareExchange(
            &adapter->DisplayPendingPresent.InUse, 0, 0);
        (VOID)InterlockedIncrement(&adapter->DisplayCallbackEntryCount);
        if (pendingAtEntry != 0) {
            (VOID)InterlockedIncrement(
                &adapter->DisplayCallbackEntryPendingCount);
        } else {
            (VOID)InterlockedIncrement(
                &adapter->DisplayCallbackEntryNoPendingCount);
        }
    }
    if (Completion == NULL) {
        if (diagnosticsEnabled) {
            (VOID)InterlockedIncrement(&adapter->DisplayCallbackDropCount);
        }
        return;
    }
    slot = AgxwDisplayReserveCompletionSlot(adapter);
    if (slot == NULL) {
        if (diagnosticsEnabled) {
            (VOID)InterlockedIncrement(&adapter->DisplayCallbackDropCount);
        }
        (VOID)InterlockedExchange(&adapter->DisplayCompletionOverflow, 1);
        (VOID)InterlockedExchange(&adapter->DisplayFlipPoisoned, 1);
        (VOID)InterlockedExchange(&adapter->DisplayFlipPoisonReason,
                                  (LONG)AGXW_FLIP_POISON_NO_SLOT);
        return;
    }
    slot->Sequence = (ULONG64)InterlockedIncrement64(
        &adapter->DisplayCompletionEnqueueSequence);
    slot->Completion = *Completion;
    {
        LONG64 now = KeQueryPerformanceCounter(NULL).QuadPart;

        (VOID)InterlockedExchange64(
            &adapter->DisplayCompletionSlotEnqueueQpc[
                (ULONG)(slot - &adapter->DisplayCompletionSlots[0])],
            now);
        /* PresentScanout returned -> this terminal event arrived.  The entire
         * A407/A408/D589 chain, including every ISR, DPC and work-item hop
         * inside the display transport, is inside this one number. */
        AgxwDisplayAccountWait(
            &adapter->PresentStageDcpTicks,
            &adapter->PresentStageDcpCount,
            &adapter->PresentStageDcpMaxTicks,
            InterlockedExchange64(
                &adapter->PresentArmPresentReturnQpc, 0),
            now);
    }
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&slot->Ready, AGXW_DISPLAY_FLIP_READY);
    /* This callback publishes only private flip-retirement work.  Wake the
     * dedicated DisplayFlipThread directly (zero DxgkCbQueueDpc hop / tail-race
     * retry penalty); the PASSIVE worker sends any later MPO/VSync interrupt
     * and queues that interrupt's matching scheduler DPC itself. */
    AgxwDisplayKickFlipWorker(adapter);
}

static NTSTATUS AgxwDisplayEvictOneRetiredInUseSurface(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Outptr_ PAGXW_DISPLAY_SCANOUT_SURFACE *SurfaceOut)
{
    PAGXW_DISPLAY_SCANOUT_SURFACE oldest = NULL;
    ULONG index;

    *SurfaceOut = NULL;
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        PAGXW_DISPLAY_SCANOUT_SURFACE surface =
            &Adapter->DisplayScanoutSurfaces[index];

        if (!surface->InUse) {
            continue;
        }
        /* Fix (b), SF5: the snapshot slots stay mapped until the stop. */
        if (AgxwDisplaySnapshotSlot(surface, NULL)) {
            continue;
        }
        if (InterlockedCompareExchange(
                &Adapter->DisplayPendingPresent.InUse, 0, 0) != 0 &&
            Adapter->DisplayPendingPresent.Surface == surface) {
            continue;
        }
        if (oldest == NULL ||
            surface->LastUseGeneration < oldest->LastUseGeneration) {
            oldest = surface;
        }
    }
    while (oldest != NULL) {
        uint32_t retired = 0u;
        NTSTATUS status;

        if (oldest->CleanupOnly) {
            retired = 1u;
        } else {
            status = Adapter->DisplayScanoutInterface.QuerySurfaceRetired(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                oldest->Handle, &retired);
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
        if (retired != 0u) {
            status = Adapter->DisplayScanoutInterface.UnmapScanout(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                oldest->Handle);
            if (!NT_SUCCESS(status)) {
                return status;
            }
            (VOID)InterlockedIncrement(
                &Adapter->DisplayScanoutRetirementCount);
            AgxwDisplayReleaseSurfacePages(Adapter, oldest);
            *SurfaceOut = oldest;
            return STATUS_SUCCESS;
        }
        /* Exact retirement refused the least-recently-used surface. Search
         * the remaining cache entries without ever unmapping an active one. */
        {
            PAGXW_DISPLAY_SCANOUT_SURFACE next = NULL;

            for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT;
                 index++) {
                PAGXW_DISPLAY_SCANOUT_SURFACE candidate =
                    &Adapter->DisplayScanoutSurfaces[index];

                if (!candidate->InUse || candidate == oldest ||
                    AgxwDisplaySnapshotSlot(candidate, NULL) ||
                    (InterlockedCompareExchange(
                         &Adapter->DisplayPendingPresent.InUse, 0, 0) != 0 &&
                     Adapter->DisplayPendingPresent.Surface == candidate) ||
                    candidate->LastUseGeneration <=
                        oldest->LastUseGeneration) {
                    continue;
                }
                if (next == NULL || candidate->LastUseGeneration <
                                        next->LastUseGeneration) {
                    next = candidate;
                }
            }
            oldest = next;
        }
    }
    return STATUS_DEVICE_BUSY;
}

static NTSTATUS AgxwDisplayEvictRetiredSurface(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Outptr_ PAGXW_DISPLAY_SCANOUT_SURFACE *SurfaceOut)
{
    ULONG index;

    *SurfaceOut = NULL;
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        PAGXW_DISPLAY_SCANOUT_SURFACE surface =
            &Adapter->DisplayScanoutSurfaces[index];

        if (!surface->InUse) {
            *SurfaceOut = surface;
            return STATUS_SUCCESS;
        }
    }
    return AgxwDisplayEvictOneRetiredInUseSurface(Adapter, SurfaceOut);
}

/* Retire cached surfaces whose runtime allocation handle is already dead.
 *
 * The eight-entry cache intentionally keeps a live swap chain mapped so a
 * normal X,Y,Z -> Y,Z,X rotation is allocation-free. It must not keep an
 * obsolete chain after dxgkrnl destroys those allocations, however. A display
 * reference makes DestroyAllocation defer the backing teardown; if the cache
 * waits until it is full before checking exact DCP retirement, each compositor
 * chain transition pins another three fullscreen noncached primaries.
 *
 * This runs only in the sole PASSIVE display worker. DestroyPending is the
 * lifetime discriminator: live swap-chain surfaces remain cached, while a
 * dead surface is unmapped only after AppleDisplay proves that exact v3 token
 * retired. The display reference keeps Allocation valid through the test and
 * UnmapScanout. Reaping happens only after every surface/page reference drops.
 */
static VOID AgxwDisplayReapDestroyedRetiredSurfaces(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    BOOLEAN released = FALSE;
    NTSTATUS refused = STATUS_SUCCESS;
    ULONG_PTR refusedHandle = 0u;
    ULONG owed = 0u;
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        PAGXW_DISPLAY_SCANOUT_SURFACE surface =
            &Adapter->DisplayScanoutSurfaces[index];
        HANDLE allocation;
        uint32_t retired = 0u;
        NTSTATUS status;

        if (!surface->InUse ||
            (InterlockedCompareExchange(
                 &Adapter->DisplayPendingPresent.InUse, 0, 0) != 0 &&
             Adapter->DisplayPendingPresent.Surface == surface)) {
            continue;
        }
        allocation = surface->Allocation;
        if (allocation == NULL ||
            !AgxwDisplayAllocationDestroyPending(Adapter, allocation)) {
            continue;
        }
        if (surface->CleanupOnly) {
            retired = 1u;
        } else {
            status = Adapter->DisplayScanoutInterface.QuerySurfaceRetired(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                surface->Handle, &retired);
            if (!NT_SUCCESS(status)) {
                refused = status;
                refusedHandle = (ULONG_PTR)surface->Handle;
                owed++;
                continue;
            }
        }
        if (retired == 0u) {
            owed++;
            continue;
        }
        status = Adapter->DisplayScanoutInterface.UnmapScanout(
            Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
            surface->Handle);
        if (!NT_SUCCESS(status)) {
            refused = status;
            refusedHandle = (ULONG_PTR)surface->Handle;
            owed++;
            continue;
        }
        if (InterlockedCompareExchangePointer(
                (PVOID volatile *)&Adapter->DisplayResyncAllocation,
                NULL, allocation) == allocation) {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayResyncAddress, 0);
        }
        if (InterlockedCompareExchangePointer(
                (PVOID volatile *)&Adapter->DisplayBltFlipPendingAllocation,
                NULL, allocation) == allocation) {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayBltFlipPendingAddress, 0);
        }
        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutRetirementCount);
        AgxwDisplayReleaseSurfacePages(Adapter, surface);
        released = TRUE;
    }
    if (released) {
        AgxwReapPendingDestroyAllocations(Adapter);
    }
    /* A refusal keeps display memory: journal the first of a row. */
    if (InterlockedExchange(&Adapter->DisplayRetirementReapOwed,
                            (LONG)owed) == 0 &&
        !NT_SUCCESS(refused) && AgxwUsesAgx3Backend(Adapter)) {
        AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SERVICE,
                             AGXW_G17_REASON_SURFACE_KEPT, refused, owed,
                             refusedHandle);
    }
}

/* Ask the display worker for another pass if the last one left something. */
VOID AgxwDisplayRetryOwedReap(_Inout_ PAGXW_ADAPTER Adapter)
{
    if (InterlockedCompareExchange(
            &Adapter->DisplayRetirementReapOwed, 0, 0) != 0) {
        (VOID)InterlockedExchange(
            &Adapter->DisplayRetirementReapRequested, 1);
        AgxwQueueDisplayFlipWorker(Adapter);
    }
}

static NTSTATUS AgxwDisplayGetOrMapResult(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ NTSTATUS Status,
    _In_ enum agxw_display_get_or_map_stage Stage)
{
    (VOID)InterlockedExchange(
        &Adapter->DisplayGetOrMapLastStage, (LONG)Stage);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(
        &Adapter->DisplayGetOrMapLastStatus, (LONG)Status);
    return Status;
}

static VOID AgxwDisplayMapScanoutResult(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ NTSTATUS Status,
    _In_ enum agxw_display_map_scanout_stage Stage)
{
    (VOID)InterlockedExchange(
        &Adapter->DisplayMapScanoutLastStage, (LONG)Stage);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(
        &Adapter->DisplayMapScanoutLastStatus, (LONG)Status);
}

static VOID AgxwDisplayStageSnapshotTelemetry(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ const struct agxw_unified_snapshot_copy_v1 *V1,
    _In_opt_ const struct agxw_unified_refill_origin_v1 *Origin1,
    _In_opt_ const struct agxw_unified_refill_origin_v2 *Origin2,
    _In_opt_ const struct agxw_unified_snapshot_copy_v2 *V2)
{
    PAGXW_DISPLAY_SNAPSHOT_TELEMETRY tel =
        (PAGXW_DISPLAY_SNAPSHOT_TELEMETRY)Adapter->DisplaySnapshotTelemetry;
    BOOLEAN queue_now = FALSE;
    KIRQL old_irql;

    if (tel == NULL)
        return;
    KeAcquireSpinLock(&tel->Lock, &old_irql);
    if (InterlockedCompareExchange(&tel->Stopping, 0, 0) == 0) {
        if (V1 != NULL && Origin1 != NULL && Origin2 != NULL) {
            tel->V1 = *V1;
            tel->Origin1 = *Origin1;
            tel->Origin2 = *Origin2;
            tel->HaveV1 = TRUE;
        }
        if (V2 != NULL) {
            tel->V2 = *V2;
            tel->HaveV2 = TRUE;
        }
        if ((tel->HaveV1 || tel->HaveV2) &&
            InterlockedCompareExchange(&tel->WorkQueued, 1, 0) == 0) {
            queue_now = TRUE;
        }
    }
    KeReleaseSpinLock(&tel->Lock, old_irql);
    if (queue_now)
        ExQueueWorkItem(&tel->WorkItem, DelayedWorkQueue);
}

/* Producer S1 (D3): AgxwSnapshotCopyV2 (core/agxw_unified_snapshot_copy.h),
 * V1 as last written plus the park and completion counters; staged onto
 * DelayedWorkQueue at most once a second so the flip worker never stalls on
 * registry I/O. */
static VOID AgxwDisplayFlushSnapshotV2(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ BOOLEAN Force)
{
    struct agxw_unified_snapshot_copy_v2 record;
    LONG64 now = (LONG64)KeQueryInterruptTime();

    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        (!Force && Adapter->DisplaySnapshotV2FlushedAt != 0 &&
         now - Adapter->DisplaySnapshotV2FlushedAt <
             (LONG64)AGXW_UNIFIED_SNAPSHOT_COPY_FLUSH_100NS))
        return;
    Adapter->DisplaySnapshotV2FlushedAt = now != 0 ? now : 1;
    /* The counters, read whole (each is interlocked; the record is a
     * snapshot, not a transaction). */
    record = Adapter->DisplaySnapshotV2;
    record.magic = AGXW_UNIFIED_SNAPSHOT_COPY_V2_MAGIC;
    record.version = AGXW_UNIFIED_SNAPSHOT_COPY_V2_VERSION;
    record.bytes = (uint32_t)sizeof(record);
    record.flushes = ++Adapter->DisplaySnapshotV2.flushes;
    AgxwDisplayStageSnapshotTelemetry(Adapter, NULL, NULL, NULL, &record);
}

/* Fix (b) visibility, SF17: count, total and maximum of the DeviceLock wait
 * and of the copy under it, per refill, and the presents held; offloaded to
 * DelayedWorkQueue at most once a second so the flip worker never blocks on
 * IoOpenDeviceRegistryKey/ZwSetValueKey. */
static VOID AgxwDisplayAccountSnapshotCopy(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ BOOLEAN Held, _In_ BOOLEAN Copied,
    _In_ ULONG SetAddressFlags,
    _In_ LONG64 LockWaitTicks, _In_ LONG64 CopyTicks, _In_ LONG64 Frequency,
    _In_ SIZE_T Bytes)
{
    struct agxw_unified_snapshot_copy_v1 record;
    struct agxw_unified_refill_origin_v1 origin;
    struct agxw_unified_refill_origin_v2 origin2;
    struct agxw_unified_snapshot_copy_v2 v2;
    const struct agxw_unified_snapshot_copy_v2 *s = &Adapter->DisplaySnapshotV2;
    uint64_t wait_us = 0u;
    uint64_t copy_us = 0u;
    LONG64 now;
    BOOLEAN due;

    if (Frequency > 0) {
        if (LockWaitTicks > 0)
            wait_us = (uint64_t)LockWaitTicks * 1000000u / (uint64_t)Frequency;
        if (CopyTicks > 0)
            copy_us = (uint64_t)CopyTicks * 1000000u / (uint64_t)Frequency;
    }
    RtlZeroMemory(&record, sizeof(record));
    RtlZeroMemory(&origin, sizeof(origin));
    due = AgxwStandardSnapshotAccount(
        Adapter, Held, Copied,
        (SetAddressFlags & AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS) != 0u,
        wait_us, copy_us, Bytes, &record, &origin);
    if (!due)
        return;

    RtlZeroMemory(&origin2, sizeof(origin2));
    origin2.magic = origin.magic;
    origin2.version = AGXW_UNIFIED_REFILL_ORIGIN_V2_VERSION;
    origin2.bytes = (uint32_t)sizeof(origin2);
    origin2.set_address_copies = origin.set_address_copies;
    origin2.blt_represent_copies = origin.blt_represent_copies;
    origin2.whole_map_copies = origin.whole_map_copies;
    origin2.whole_map_fallbacks = origin.whole_map_fallbacks;
    origin2.flushes = origin.flushes;
    origin2.retained_completions =
        (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)&s->cwrc_never_written, 0, 0) +
        (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)&s->cwrc_size_mismatch, 0, 0) +
        (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)&s->cwrc_expired, 0, 0) +
        (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)&s->cwrc_quarantined, 0, 0) +
        (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)&s->cwrc_cpu_write_failed, 0, 0) +
        (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)&s->cwrc_not_scannable, 0, 0);

    /* Producer S1: V2 is written whenever V1 is, coalesced into one worker pass. */
    now = (LONG64)KeQueryInterruptTime();
    Adapter->DisplaySnapshotV2FlushedAt = now != 0 ? now : 1;
    Adapter->DisplaySnapshotV2.v1 = record;
    v2 = Adapter->DisplaySnapshotV2;
    v2.magic = AGXW_UNIFIED_SNAPSHOT_COPY_V2_MAGIC;
    v2.version = AGXW_UNIFIED_SNAPSHOT_COPY_V2_VERSION;
    v2.bytes = (uint32_t)sizeof(v2);
    v2.flushes = ++Adapter->DisplaySnapshotV2.flushes;

    AgxwDisplayStageSnapshotTelemetry(Adapter, &record, &origin, &origin2, &v2);
}

static VOID AgxwDisplayGetActiveMode(
    _In_ const AGXW_ADAPTER *Adapter,
    _Out_ uint32_t *WidthOut,
    _Out_ uint32_t *HeightOut)
{
    uint32_t w = 0u;
    uint32_t h = 0u;

    AppleDisplayLibraryGetActiveSourceMode(&Adapter->Display, &w, &h);
    if (w == 0u || h == 0u) {
        w = Adapter->DisplayScanoutCaps.width;
        h = Adapter->DisplayScanoutCaps.height;
    }
    *WidthOut = w;
    *HeightOut = h;
}

/* Fix (b), SF1-SF4, SF7, SF11, SF15, SF16: a standard primary's present.
 * Refill the slot the DCP retired that is not the pending present's, then
 * name that slot. Both slots busy: hold (STATUS_DEVICE_BUSY, nothing copied).
 * The worker never gets here while a present is pending (the
 * PENDING_PRESENT break), so a late or missing D590 copies nothing. The
 * worker drops the view's allocation reference after the present: the slot
 * holds the bytes, not the allocation. */
static NTSTATUS AgxwDisplayRefillSnapshotSlot(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_DISPLAY_ALLOCATION_VIEW View,
    _In_ PHYSICAL_ADDRESS PrimaryAddress,
    _In_ ULONG64 Generation,
    _In_ ULONG SetAddressFlags,
    _In_ uint32_t Width,
    _In_ uint32_t Height,
    _In_ uint32_t Stride,
    _In_ SIZE_T Length,
    _Outptr_ PAGXW_DISPLAY_SCANOUT_SURFACE *SurfaceOut)
{
    PAGXW_DISPLAY_SCANOUT_SURFACE target = NULL;
    LARGE_INTEGER frequency, lock_requested, lock_acquired, copy_done;
    ULONG target_slot = 0u;
    ULONG found = 0u;
    ULONG index;
    NTSTATUS status;

    (VOID)InterlockedExchange(&Adapter->DisplayRefillSlotsBusy, 0);
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        PAGXW_DISPLAY_SCANOUT_SURFACE surface =
            &Adapter->DisplayScanoutSurfaces[index];
        uint32_t retired = 0u;
        ULONG slot = 0u;

        if (!AgxwDisplaySnapshotSlot(surface, &slot)) {
            continue;
        }
        found++;
        if (InterlockedCompareExchange(
                &Adapter->DisplayPendingPresent.InUse, 0, 0) != 0 &&
            Adapter->DisplayPendingPresent.Surface == surface) {
            continue;
        }
        status = Adapter->DisplayScanoutInterface.QuerySurfaceRetired(
            Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
            surface->Handle, &retired);
        if (!NT_SUCCESS(status)) {
            return AgxwDisplayGetOrMapResult(
                Adapter, status, AGXW_DISPLAY_GET_OR_MAP_STAGE_EVICT);
        }
        if (retired == 0u) {
            continue;
        }
        /* Before the first present both are retired: take the older. */
        if (target == NULL ||
            surface->LastUseGeneration < target->LastUseGeneration) {
            target = surface;
            target_slot = slot;
        }
    }
    if (found != 2u) {
        return AgxwDisplayGetOrMapResult(
            Adapter, STATUS_DEVICE_NOT_READY,
            AGXW_DISPLAY_GET_OR_MAP_STAGE_REFERENCE_PAGES);
    }
    if (target == NULL) {
        /* Producer S1 (I1.5 b): the worker parks on this, not on the status. */
        (VOID)InterlockedExchange(&Adapter->DisplayRefillSlotsBusy, 1);
        AgxwDisplayAccountSnapshotCopy(Adapter, TRUE, FALSE, SetAddressFlags, 0, 0, 0, 0u);
        return AgxwDisplayGetOrMapResult(
            Adapter, STATUS_DEVICE_BUSY, AGXW_DISPLAY_GET_OR_MAP_STAGE_EVICT);
    }
    if (target->Width != Width || target->Height != Height ||
        target->Stride != Stride) {
#if APPLE_DISPLAY_DIRECT_SESSION
        if (AppleDisplayDirectOwnerActive()) {
            status = AppleDisplayDirectScanoutReconfigure(
                target->Handle, Width, Height, Stride);
            if (!NT_SUCCESS(status)) {
                return AgxwDisplayGetOrMapResult(
                    Adapter, status,
                    AGXW_DISPLAY_GET_OR_MAP_STAGE_MAP_SCANOUT);
            }
            target->Width = Width;
            target->Height = Height;
            target->Stride = Stride;
            target->Size = Length;
        } else
#endif
        {
            return AgxwDisplayGetOrMapResult(
                Adapter, STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE,
                AGXW_DISPLAY_GET_OR_MAP_STAGE_VALIDATE_VIEW);
        }
    }
    (VOID)AgxwDisplayGetOrMapResult(
        Adapter, STATUS_PENDING, AGXW_DISPLAY_GET_OR_MAP_STAGE_REFERENCE_PAGES);
    lock_requested = KeQueryPerformanceCounter(&frequency);
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    lock_acquired = KeQueryPerformanceCounter(NULL);
    status = AgxwStandardSnapshotFillLocked(
        Adapter, View->Allocation, Length, target_slot);
    copy_done = KeQueryPerformanceCounter(NULL);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    AgxwDisplayAccountSnapshotCopy(
        Adapter, FALSE, NT_SUCCESS(status), SetAddressFlags,
        lock_acquired.QuadPart - lock_requested.QuadPart,
        copy_done.QuadPart - lock_acquired.QuadPart, frequency.QuadPart, Length);
    if (!NT_SUCCESS(status)) {
        if (status == STATUS_DEVICE_BUSY)
            (VOID)InterlockedIncrement64((volatile LONG64 *)&Adapter->DisplaySnapshotV2.busy_gpu);
        return AgxwDisplayGetOrMapResult(
            Adapter, status, AGXW_DISPLAY_GET_OR_MAP_STAGE_REFERENCE_PAGES);
    }
    /* Producer S1: the D8 boot's central counter (the copy no longer waits on
     * the GPU's global state). */
    if (AgxwG17RenderOutstandingCount(Adapter) > 0)
        (VOID)InterlockedIncrement64((volatile LONG64 *)&Adapter->DisplaySnapshotV2.copies_with_gpu_outstanding);
    target->PrimaryAddress = PrimaryAddress;
    target->LastUseGeneration = Generation;
    (VOID)InterlockedExchange(&Adapter->DisplayScanoutFallbackBacked, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutReferenceKind,
        AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT);
    *SurfaceOut = target;
    return AgxwDisplayGetOrMapResult(
        Adapter, STATUS_SUCCESS, AGXW_DISPLAY_GET_OR_MAP_STAGE_CACHE_HIT);
}

static NTSTATUS AgxwDisplayGetOrMapSurface(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DISPLAY_ALLOCATION_VIEW View,
    _In_ PHYSICAL_ADDRESS PrimaryAddress,
    _In_ ULONG64 Generation,
    _In_ ULONG SetAddressFlags,
    _Outptr_ PAGXW_DISPLAY_SCANOUT_SURFACE *SurfaceOut)
{
    PAGXW_DISPLAY_SCANOUT_SURFACE surface;
    uint64_t length;
    SIZE_T reference_count = 0u;
    SIZE_T index;
    NTSTATUS status;

    *SurfaceOut = NULL;
    (VOID)InterlockedIncrement(&Adapter->DisplayGetOrMapAttemptCount);
    (VOID)AgxwDisplayGetOrMapResult(
        Adapter, STATUS_PENDING, AGXW_DISPLAY_GET_OR_MAP_STAGE_ENTRY);
    uint32_t mode_w = 0u;
    uint32_t mode_h = 0u;
    uint32_t panel_w = Adapter->DisplayScanoutCaps.width;
    uint32_t panel_h = Adapter->DisplayScanoutCaps.height;
    BOOLEAN mode_ok;
    BOOLEAN format_ok;
    uint32_t scanout_stride = AgxwDisplayAllocationStride(Adapter, View->Allocation);

    AgxwDisplayGetActiveMode(Adapter, &mode_w, &mode_h);
    if (scanout_stride == 0u) {
        scanout_stride = (View->Width != 0u)
            ? (View->Width * 4u)
            : Adapter->DisplayScanoutCaps.stride;
    }
    length = (uint64_t)scanout_stride * View->Height;
    mode_ok = (View->Width == mode_w && View->Height == mode_h);
#if APPLE_DISPLAY_DIRECT_SESSION
    if (!mode_ok && AppleDisplayDirectOwnerActive() &&
        panel_w != 0u && panel_h != 0u) {
        mode_ok = asi_disp_mode_is_supported_for_panel(
            panel_w, panel_h, View->Width, View->Height);
    }
#endif
    format_ok = (View->Format == D3DDDIFMT_A8R8G8B8 ||
                 View->Format == D3DDDIFMT_X8R8G8B8 ||
                 View->Format == D3DDDIFMT_A8B8G8R8
#if APPLE_DISPLAY_DIRECT_SESSION
                 || (AppleDisplayDirectOwnerHdrCapable() &&
                     View->Format == D3DDDIFMT_A2R10G10B10 &&
                     !AgxwDisplayAllocationNeedsSnapshot(Adapter, View->Allocation))
#endif
    );
    (VOID)AgxwDisplayGetOrMapResult(
        Adapter, STATUS_PENDING,
        AGXW_DISPLAY_GET_OR_MAP_STAGE_VALIDATE_VIEW);
    if (PrimaryAddress.QuadPart < 0 || !mode_ok || !format_ok ||
        length == 0u || length > View->Size) {
        return AgxwDisplayGetOrMapResult(
            Adapter, STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE,
            AGXW_DISPLAY_GET_OR_MAP_STAGE_VALIDATE_VIEW);
    }
    /* A non-primary here is a DirectFlip/independent flip of an ordinary
     * shared allocation (AgxwDisplayAllocationIsPrimary): counted always;
     * with AgxwScanoutPrimaryOnly=2 refused as an unscannable view. */
    if (!AgxwDisplayAllocationIsPrimary(Adapter, View->Allocation)) {
        (VOID)InterlockedIncrement(&Adapter->DisplayNonPrimaryScanoutCount);
        if (InterlockedCompareExchange(
                &Adapter->TunableScanoutPrimaryOnly, 0, 0) >= 2)
            return AgxwDisplayGetOrMapResult(
                Adapter, STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE,
                AGXW_DISPLAY_GET_OR_MAP_STAGE_VALIDATE_VIEW);
    }
    /* Fix (b), SF1/SF5/SF11: a standard primary is scanned only from the two
     * snapshot slots: never matched by (allocation, address) below, never
     * mapped here. */
    if (AgxwDisplayAllocationNeedsSnapshot(Adapter, View->Allocation)) {
        return AgxwDisplayRefillSnapshotSlot(
            Adapter, View, PrimaryAddress, Generation, SetAddressFlags,
            View->Width, View->Height, scanout_stride,
            (SIZE_T)length, SurfaceOut);
    }
    /* Direct DCP scanout only supports native BGRA8 / L10R; RGBA8 primaries
     * must travel through the swizzled snapshot path above so R and B are
     * never swapped on the panel. */
    if (View->Format == D3DDDIFMT_A8B8G8R8) {
        return AgxwDisplayGetOrMapResult(
            Adapter, STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE,
            AGXW_DISPLAY_GET_OR_MAP_STAGE_VALIDATE_VIEW);
    }
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        surface = &Adapter->DisplayScanoutSurfaces[index];
        if (surface->InUse && !surface->CleanupOnly &&
            surface->Allocation == View->Allocation &&
            surface->PrimaryAddress.QuadPart == PrimaryAddress.QuadPart &&
            surface->Width == View->Width &&
            surface->Height == View->Height &&
            surface->Stride == scanout_stride &&
            surface->Format == View->Format) {
            surface->LastUseGeneration = Generation;
            (VOID)InterlockedExchange(
                &Adapter->DisplayScanoutFallbackBacked,
                surface->FallbackBacked ? 1 : 0);
            (VOID)InterlockedExchange(
                &Adapter->DisplayScanoutReferenceKind,
                surface->PhysicalReferenceCount != 0u
                    ? surface->PhysicalReferences[0].Fallback
                    : AGXW_DISPLAY_REFERENCE_APERTURE);
            /* A cache hit skips MapScanout, which is the point -- but a
             * fallback-backed surface is scanned out of driver-owned pages
             * that only got the primary's contents at map time.  Without this
             * the panel would keep showing the frame that was current when the
             * surface was first mapped. */
            if (surface->FallbackBacked) {
                NTSTATUS resync = AgxwResyncDisplayFallbackBacking(
                    Adapter, surface->Allocation);
                (VOID)InterlockedIncrement(
                    &Adapter->DisplayFallbackResyncCount);
                if (!NT_SUCCESS(resync)) {
                    (VOID)InterlockedIncrement(
                        &Adapter->DisplayFallbackResyncFailures);
                    return AgxwDisplayGetOrMapResult(
                        Adapter, resync,
                        AGXW_DISPLAY_GET_OR_MAP_STAGE_CACHE_HIT);
                }
            }
            *SurfaceOut = surface;
            /* The vsync resync needs an allocation handle it can re-present.
             * Capture it wherever a surface is actually resolved rather than
             * only on the flip-completion path, which may not run. */
            (VOID)InterlockedExchangePointer(
                (PVOID volatile *)&Adapter->DisplayResyncAllocation,
                surface->Allocation);
            return AgxwDisplayGetOrMapResult(
                Adapter, STATUS_SUCCESS,
                AGXW_DISPLAY_GET_OR_MAP_STAGE_CACHE_HIT);
        }
    }
    (VOID)AgxwDisplayGetOrMapResult(
        Adapter, STATUS_PENDING, AGXW_DISPLAY_GET_OR_MAP_STAGE_EVICT);
    status = AgxwDisplayEvictRetiredSurface(Adapter, &surface);
    if (!NT_SUCCESS(status)) {
        return AgxwDisplayGetOrMapResult(
            Adapter, status, AGXW_DISPLAY_GET_OR_MAP_STAGE_EVICT);
    }
    (VOID)AgxwDisplayGetOrMapResult(
        Adapter, STATUS_PENDING,
        AGXW_DISPLAY_GET_OR_MAP_STAGE_REFERENCE_PAGES);
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    status = AgxwReferenceDisplayPhysicalPagesLocked(
        Adapter, View->Allocation, (uint64_t)PrimaryAddress.QuadPart,
        (SIZE_T)length, surface->PhysicalReferences,
        surface->PhysicalReferenceCapacity, &reference_count);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (!NT_SUCCESS(status)) {
        return AgxwDisplayGetOrMapResult(
            Adapter, status,
            AGXW_DISPLAY_GET_OR_MAP_STAGE_REFERENCE_PAGES);
    }
    surface->PhysicalReferenceCount = reference_count;
    surface->FallbackBacked = FALSE;
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutReferenceKind,
        reference_count != 0u
            ? surface->PhysicalReferences[0].Fallback
            : AGXW_DISPLAY_REFERENCE_APERTURE);
    for (index = 0u; index < reference_count; index++) {
        surface->PhysicalPages[index] =
            surface->PhysicalReferences[index].PhysicalAddress;
        if (surface->PhysicalReferences[index].Fallback ==
                AGXW_DISPLAY_REFERENCE_FALLBACK) {
            surface->FallbackBacked = TRUE;
            (VOID)InterlockedExchange(
                &Adapter->DisplayScanoutFallbackBacked, 1);
        }
    }
    if (!surface->FallbackBacked) {
        (VOID)InterlockedExchange(
            &Adapter->DisplayScanoutFallbackBacked, 0);
    }
    (VOID)AgxwDisplayGetOrMapResult(
        Adapter, STATUS_PENDING,
        AGXW_DISPLAY_GET_OR_MAP_STAGE_MAP_SCANOUT);
    (VOID)InterlockedIncrement(&Adapter->DisplayMapScanoutAttemptCount);
    AgxwDisplayMapScanoutResult(
        Adapter, STATUS_PENDING, AGXW_DISPLAY_MAP_SCANOUT_STAGE_CALL);
    status = Adapter->DisplayScanoutInterface.MapScanout(
        Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
        surface->PhysicalPages, (uint32_t)reference_count,
        View->Width, View->Height, scanout_stride,
        (View->Format == D3DDDIFMT_A2R10G10B10)
            ? APPLE_DISPLAY_FMT_X2R10G10B10
            : APPLE_DISPLAY_FMT_BGRA8888,
        &surface->Handle, &surface->Dva);
    if (status == STATUS_DEVICE_BUSY && surface->Handle == NULL) {
        /* DCP DART has fewer usable 32 MiB windows (6) than the 8-slot
         * DisplayScanoutSurfaces cache (e.g. 2 snapshot + 3 DWM + fullscreen
         * app DirectFlip). Evict one retired non-snapshot surface and retry. */
        PAGXW_DISPLAY_SCANOUT_SURFACE evicted = NULL;

        if (NT_SUCCESS(AgxwDisplayEvictOneRetiredInUseSurface(
                Adapter, &evicted))) {
            (VOID)InterlockedIncrement(&Adapter->DisplayMapScanoutAttemptCount);
            AgxwDisplayMapScanoutResult(
                Adapter, STATUS_PENDING, AGXW_DISPLAY_MAP_SCANOUT_STAGE_CALL);
            status = Adapter->DisplayScanoutInterface.MapScanout(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                surface->PhysicalPages, (uint32_t)reference_count,
                View->Width, View->Height, scanout_stride,
                (View->Format == D3DDDIFMT_A2R10G10B10)
                    ? APPLE_DISPLAY_FMT_X2R10G10B10
                    : APPLE_DISPLAY_FMT_BGRA8888,
                &surface->Handle, &surface->Dva);
        }
    }
    AgxwDisplayMapScanoutResult(
        Adapter, status,
        NT_SUCCESS(status)
            ? AGXW_DISPLAY_MAP_SCANOUT_STAGE_COMPLETE
            : (surface->Handle != NULL
                   ? AGXW_DISPLAY_MAP_SCANOUT_STAGE_CLEANUP_ONLY
                   : AGXW_DISPLAY_MAP_SCANOUT_STAGE_RETURNED));
    if (!NT_SUCCESS(status) && surface->Handle == NULL) {
        AgxwDisplayReleaseSurfacePages(Adapter, surface);
        return AgxwDisplayGetOrMapResult(
            Adapter, status, AGXW_DISPLAY_GET_OR_MAP_STAGE_MAP_SCANOUT);
    }
    surface->InUse = TRUE;
    surface->CleanupOnly = !NT_SUCCESS(status);
    surface->Allocation = View->Allocation;
    surface->PrimaryAddress = PrimaryAddress;
    surface->Size = length;
    surface->Width = View->Width;
    surface->Height = View->Height;
    surface->Stride = scanout_stride;
    surface->Format = View->Format;
    surface->LastUseGeneration = Generation;
    View->Allocation = NULL; /* transfer the DIRQL allocation reference */
    if (!NT_SUCCESS(status)) {
        return AgxwDisplayGetOrMapResult(
            Adapter, status, AGXW_DISPLAY_GET_OR_MAP_STAGE_MAP_SCANOUT);
    }
    (VOID)InterlockedIncrement(&Adapter->DisplayScanoutMapCount);
    /* The pitch DCP is now actually scanning.  Cheap scalar latch so a dump
     * can compare it against the tight width*4 pitch the adopted-scanout
     * contract requires without instrumenting the display transport. */
    if (AgxwDiagnosticsCountersEnabled(Adapter)) {
        (VOID)InterlockedExchange(
            &Adapter->DisplayScanoutLastStride,
            (LONG)scanout_stride);
    }
    *SurfaceOut = surface;
    return AgxwDisplayGetOrMapResult(
        Adapter, STATUS_SUCCESS, AGXW_DISPLAY_GET_OR_MAP_STAGE_COMPLETE);
}

static VOID AgxwDisplayRecordCompletionMismatch(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ enum agxw_display_completion_mismatch_reason Reason,
    _In_ uint32_t ExpectedToken,
    _In_ ULONG64 ExpectedGeneration,
    _In_ const struct apple_display_present_completion *Completion)
{
    if (!AgxwDiagnosticsCountersEnabled(Adapter) || Completion == NULL)
        return;

    if (Reason == AGXW_DISPLAY_COMPLETION_MISMATCH_NO_PENDING) {
        (VOID)InterlockedIncrement(
            &Adapter->DisplayCompletionNoPendingCount);
    } else if (Reason == AGXW_DISPLAY_COMPLETION_MISMATCH_TOKEN) {
        (VOID)InterlockedIncrement(
            &Adapter->DisplayCompletionTokenMismatchCount);
    }

    /* The PASSIVE display worker is the sole drain owner.  Publish reason
     * last so a concurrent QueryAdapterInfo either sees no first mismatch or
     * the complete expected/received record, never a half-written one. */
    if (InterlockedCompareExchange(
            &Adapter->DisplayCompletionFirstMismatchReason, 0, 0) ==
        AGXW_DISPLAY_COMPLETION_MISMATCH_NONE) {
        (VOID)InterlockedExchange(
            &Adapter->DisplayCompletionFirstExpectedToken,
            (LONG)ExpectedToken);
        (VOID)InterlockedExchange(
            &Adapter->DisplayCompletionFirstReceivedToken,
            (LONG)Completion->swap_id);
        (VOID)InterlockedExchange64(
            &Adapter->DisplayCompletionFirstPendingFlipGeneration,
            (LONG64)ExpectedGeneration);
        (VOID)InterlockedExchange64(
            &Adapter->DisplayCompletionFirstReceivedCompletionGeneration,
            (LONG64)Completion->completion_generation);
        KeMemoryBarrier();
        (VOID)InterlockedCompareExchange(
            &Adapter->DisplayCompletionFirstMismatchReason,
            (LONG)Reason,
            AGXW_DISPLAY_COMPLETION_MISMATCH_NONE);
    }
}

static BOOLEAN AgxwDisplayDrainOneCompletion(_Inout_ PAGXW_ADAPTER Adapter)
{
    PAGXW_DISPLAY_COMPLETION_SLOT slot =
        AgxwDisplayTakeNextCompletion(Adapter);
    LONG pendingInUse;
    uint32_t expectedToken = 0u;
    ULONG64 expectedGeneration = 0u;
    LONG64 drainQpc;

    if (slot == NULL) {
        return FALSE;
    }
    drainQpc = KeQueryPerformanceCounter(NULL).QuadPart;
    /* Terminal event published -> the sole PASSIVE drain owner ran.  One
     * dxgkrnl DPC hop plus one CriticalWorkQueue thread wake. */
    AgxwDisplayAccountWait(
        &Adapter->PresentStageDrainTicks,
        &Adapter->PresentStageDrainCount,
        &Adapter->PresentStageDrainMaxTicks,
        InterlockedExchange64(
            &Adapter->DisplayCompletionSlotEnqueueQpc[
                (ULONG)(slot - &Adapter->DisplayCompletionSlots[0])],
            0),
        drainQpc);
    pendingInUse = InterlockedCompareExchange(
        &Adapter->DisplayPendingPresent.InUse, 0, 0);
    if (pendingInUse != 0) {
        expectedToken = Adapter->DisplayPendingPresent.SwapId;
        expectedGeneration = Adapter->DisplayPendingPresent.Generation;
    }
    if (pendingInUse == 0 || expectedToken != slot->Completion.swap_id) {
        enum agxw_display_completion_mismatch_reason mismatchReason =
            pendingInUse == 0
                ? AGXW_DISPLAY_COMPLETION_MISMATCH_NO_PENDING
                : AGXW_DISPLAY_COMPLETION_MISMATCH_TOKEN;

        AgxwDisplayRecordCompletionMismatch(
            Adapter, mismatchReason, expectedToken, expectedGeneration,
            &slot->Completion);
        /* An uncorrelated terminal event must never release any surface --
         * but it must not kill the display either.
         *
         * DCP delivers completions this driver did not originate: swaps issued
         * before takeover (the boot spinner), and late or duplicate terminal
         * events for a present already retired. Poisoning here was fatal and
         * silent: once poisoned every flip and the vsync control refuse, the
         * VidPn source is never shown again, and the compositor therefore
         * never presents at all -- a black desktop with no error reported
         * anywhere else. Measured: two completions correlated, the third did
         * not, and the desktop never came back (FLIP_POISON reason=4 with
         * DISPLAY_FLIP stuck at generation 2).
         *
         * Dropping the event is the conservative action: no surface is
         * released and no state advances, so a genuinely broken stream still
         * shows up as a stalled flip generation instead of a dead adapter. */
        (VOID)InterlockedIncrement(&Adapter->DisplayUncorrelatedCompletions);
    } else if (slot->Completion.status ==
               APPLE_DISPLAY_PRESENT_COMPLETED) {
        LONG64 completedGeneration = InterlockedCompareExchange64(
            &Adapter->DisplayFlipCompletedGeneration, 0, 0);

        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplayCompletionMatchCount);
        }
        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutCompletionCount);
        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutCompletionCompletedCount);
        if ((LONG64)Adapter->DisplayPendingPresent.Generation >
            completedGeneration) {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayFlipCompletedGeneration,
                (LONG64)Adapter->DisplayPendingPresent.Generation);
            /* A ZERO PrimaryAddress is not a surface, so it must never become
             * the retirement cookie.
             *
             * DisplayFlipDisplayedAddress is what DxgkDdiNotifyInterrupt hands
             * dxgkrnl as DXGK_INTERRUPT_CRTC_VSYNC PhysicalAddress, and a
             * legacy flip is retired ONLY by matching that cookie. Zero matches
             * nothing, so every outstanding flip stops retiring, DWM's present
             * queue never drains, and DWM stops submitting entirely.
             *
             * Captured 0.1.776 with the Start menu open: SET_ADDRESS went
             * flags=0x04 primary=0x2d60000 -> flags=0x01 primary=0x0,
             * DISPLAY_FIRST_FRAME forced went 32 -> 78 (46 forced publications
             * of that zero primary), VSYNC_NOTIFY reported_address became
             * 0x0 while notify kept climbing 5740 -> 14280, and FLIP_PRESENT
             * froze at 255 for the entire time the flyout was up. The panel was
             * not black -- it held the last real frame -- which is exactly what
             * a stalled retirement looks like from the user's side.
             *
             * The panel is still scanning out whatever the last real
             * publication put there, so the honest cookie is the one already
             * recorded. Leave it, and leave Valid alone with it.
             *
             * Ruling 8, the unified owner: dxgkrnl's mode-set address set
             * carries ModeChange only (flags 0x01), and refusing it left the
             * cookie 0 for good. There any SetVidPnSourceAddress present
             * (marked FROM_SET_ADDRESS; it always names a referenced
             * allocation) latches its primary once its D590 is here, whatever
             * its flags; a blt re-present or plane-off is never marked and
             * leaves the cookie on the last address set's primary. Other
             * owners keep the flag test alone. */
            if (AgxwDisplayFlipHasCookie(
                    Adapter,
                    (ULONG)InterlockedCompareExchange(
                        &Adapter->DisplayPendingPresentSetAddressFlags, 0,
                        0))) {
                (VOID)InterlockedExchange64(
                    &Adapter->DisplayFlipDisplayedAddress,
                    Adapter->DisplayPendingPresent.PrimaryAddress.QuadPart);
                (VOID)InterlockedExchange(
                    &Adapter->DisplayFlipDisplayedAddressValid, 1);
            } else {
                (VOID)InterlockedIncrement64(
                    &Adapter->DisplayFlipZeroCookieRefusals);
            }
            (VOID)InterlockedExchange64(
                &Adapter->DisplayFlipReportedScanoutPa,
                Adapter->DisplayPendingPresent.PrimaryAddress.QuadPart);
            /* The retirement cookie is now latched on DCP's real hardware
             * VBlank (D590).  Arm the stage here, publish the latched MPO
             * state, and immediately trigger the hardware-phased VSync worker
             * so dxgkrnl retires the flip within microseconds instead of
             * sitting idle until the next unsynchronized software timer tick. */
            (VOID)InterlockedExchange64(
                &Adapter->PresentArmRetireVsyncBase,
                InterlockedCompareExchange64(
                    &Adapter->DisplayVsyncCallbackCount, 0, 0));
            (VOID)InterlockedExchange64(
                &Adapter->PresentArmRetireQpc, drainQpc);
            {
                BOOLEAN mpo3Notified = AgxwDisplayPublishLatchedMpoState(
                    Adapter, &Adapter->DisplayPendingMpoState);
                AgxwDisplayTriggerHardwareVsync(Adapter, mpo3Notified);
            }
        }
        {
            PAGXW_DISPLAY_SCANOUT_SURFACE old_surface =
                Adapter->DisplayCurrentScanoutSurface;
            PAGXW_DISPLAY_SCANOUT_SURFACE new_surface =
                Adapter->DisplayPendingPresent.Surface;

            Adapter->DisplayCurrentScanoutSurface = new_surface;
            AgxwDisplaySurfaceSetActive(Adapter, old_surface, FALSE);
        }
        (VOID)InterlockedExchange(
            &Adapter->DisplayPendingPresent.InUse, 0);
        RtlZeroMemory(&Adapter->DisplayPendingPresent,
                      sizeof(Adapter->DisplayPendingPresent));
        (VOID)InterlockedExchange(&Adapter->DisplayPresentSubmitting, 0);
        RtlZeroMemory(&Adapter->DisplayPendingMpoState,
                      sizeof(Adapter->DisplayPendingMpoState));
    } else if (slot->Completion.status ==
               APPLE_DISPLAY_PRESENT_ABANDONED) {
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplayCompletionMatchCount);
        }
        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutCompletionCount);
        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutCompletionAbandonedCount);
        /* There is no CPU fallback any more.  Finishing a firmware-rejected
         * swap by hand meant writing a full frame into the inherited
         * framebuffer while DCP scanned something else, which advanced the
         * logical CRTC on a frame the panel never showed.  A rejected swap is
         * a failed swap; report it as one. */
        (VOID)InterlockedIncrement(&Adapter->DisplayCompatCopySkippedCount);
        (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
        (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                                  (LONG)AGXW_FLIP_POISON_INCOMPAT);
        (VOID)InterlockedExchange(
            &Adapter->DisplayFlipLastStatus,
            (LONG)STATUS_INVALID_DEVICE_STATE);
        AgxwDisplaySurfaceSetActive(
            Adapter, Adapter->DisplayPendingPresent.Surface, FALSE);
        (VOID)InterlockedExchange(
            &Adapter->DisplayPendingPresent.InUse, 0);
        RtlZeroMemory(&Adapter->DisplayPendingPresent,
                      sizeof(Adapter->DisplayPendingPresent));
        (VOID)InterlockedExchange(&Adapter->DisplayPresentSubmitting, 0);
        RtlZeroMemory(&Adapter->DisplayPendingMpoState,
                      sizeof(Adapter->DisplayPendingMpoState));
    } else {
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplayCompletionMatchCount);
        }
        (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
        (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                                  (LONG)AGXW_FLIP_POISON_NOT_COMPLETED);
        (VOID)InterlockedExchange(
            &Adapter->DisplayFlipLastStatus,
            (LONG)STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE);
    }
    (VOID)InterlockedExchange64(
        &Adapter->DisplayCompletionDequeueSequence, (LONG64)slot->Sequence);
    AgxwDisplayReleaseCompletionSlot(slot);
    return TRUE;
}

/* A successful child D0 makes only the newest accepted SetAddress relevant
 * to physical scanout.  Older generations may already have advanced the
 * logical CRTC through the inherited compatibility copy; replaying them on
 * DCP would visibly regress the desktop and the completion generation.  The
 * PASSIVE worker is the sole consumer, so it can retire those FIFO references
 * exactly once while leaving their cached surfaces for ordinary exact
 * retirement. */
static VOID AgxwDisplayCoalescePowerWake(_Inout_ PAGXW_ADAPTER Adapter)
{
    PAGXW_DISPLAY_FLIP_SLOT newest = NULL;
    ULONG64 newestGeneration = 0u;
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
        PAGXW_DISPLAY_FLIP_SLOT slot = &Adapter->DisplayFlipSlots[index];
        LONG state = InterlockedCompareExchange(&slot->Ready, 0, 0);

        if (InterlockedCompareExchange(&slot->Busy, 0, 0) == 0 ||
            slot->Generation == 0u ||
            (state != AGXW_DISPLAY_FLIP_READY &&
             state != AGXW_DISPLAY_FLIP_DEFERRED_OCCLUDED)) {
            continue;
        }
        if (newest == NULL || slot->Generation > newestGeneration) {
            newest = slot;
            newestGeneration = slot->Generation;
        }
    }
    if (newest == NULL) {
        return;
    }
    for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
        PAGXW_DISPLAY_FLIP_SLOT slot = &Adapter->DisplayFlipSlots[index];
        AGXW_DISPLAY_ALLOCATION_VIEW view;
        LONG state;

        if (slot == newest ||
            InterlockedCompareExchange(&slot->Busy, 0, 0) == 0) {
            continue;
        }
        state = InterlockedCompareExchange(&slot->Ready, 0, 0);
        if (state != AGXW_DISPLAY_FLIP_READY &&
            state != AGXW_DISPLAY_FLIP_DEFERRED_OCCLUDED) {
            continue;
        }
        view = slot->View;
        /* Part 4: a park never outlives its flip (keyed: a no-op unless this
         * slot's generation is the parked one). No worker runs here. */
        AgxwDisplayEndPark(Adapter, slot->Generation,
                           (enum agxw_display_park_end)agxw_display_park_end_for_exit(
                               AGXW_DISPLAY_FLIP_EXIT_RELEASED, AGXW_DISPLAY_CWRC_NONE));
        AgxwDisplayReleaseFlipSlot(slot);
        if (view.Allocation != NULL) {
            AgxwDereferenceDisplayAllocation(Adapter, view.Allocation);
        }
    }
    (VOID)InterlockedExchange(
        &newest->Ready, AGXW_DISPLAY_FLIP_READY);
}

/* MapScanout transfers the SetAddress allocation reference into the cached
 * surface.  An occluded Present must keep both that cache ownership and one
 * independent FIFO ownership: otherwise Stop/Remove can either double-drop
 * the transferred reference or evict the only object that makes the retry
 * valid.  Cache-hit retries already arrive with the FIFO reference and do not
 * acquire another one. */
static BOOLEAN AgxwDisplayDeferOccludedFlip(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DISPLAY_FLIP_SLOT Slot,
    _Inout_ PAGXW_DISPLAY_ALLOCATION_VIEW View,
    _In_ PHYSICAL_ADDRESS PrimaryAddress,
    _In_ ULONG64 Generation,
    _In_ PAGXW_DISPLAY_SCANOUT_SURFACE Surface)
{
    AGXW_DISPLAY_ALLOCATION_VIEW retryView;
    PAGXW_DISPLAY_ALLOCATION_VIEW transferView = View;
    BOOLEAN retryReferenceAcquired = FALSE;

    if (Adapter == NULL || Slot == NULL || View == NULL ||
        Surface == NULL || !Surface->InUse || Surface->CleanupOnly ||
        Surface->Allocation == NULL) {
        return FALSE;
    }
    RtlZeroMemory(&retryView, sizeof(retryView));
    if (View->Allocation == NULL) {
        if (!AgxwReferenceDisplayAllocation(
                Adapter, Surface->Allocation, &retryView)) {
            return FALSE;
        }
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplayOccludedRetryReferenceAcquiredCount);
        }
        transferView = &retryView;
        retryReferenceAcquired = TRUE;
    }
    if (transferView->Allocation != Surface->Allocation ||
        transferView->Size != Surface->Size ||
        transferView->Width != Surface->Width ||
        transferView->Height != Surface->Height ||
        transferView->Format != Surface->Format ||
        PrimaryAddress.QuadPart != Surface->PrimaryAddress.QuadPart) {
        if (retryReferenceAcquired && retryView.Allocation != NULL) {
            AgxwDereferenceDisplayAllocation(
                Adapter, retryView.Allocation);
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->DisplayOccludedRetryReferenceValidationReleasedCount);
            }
        }
        return FALSE;
    }

    Slot->View = *transferView;
    Slot->PrimaryAddress = PrimaryAddress;
    Slot->Generation = Generation;
    /* Transfer exactly one FIFO retry reference. This clears the worker's
     * local owner when present, or the helper's newly acquired owner when the
     * caller's view is empty. */
    transferView->Allocation = NULL;
    if (retryReferenceAcquired &&
        AgxwDiagnosticsCountersEnabled(Adapter)) {
        (VOID)InterlockedIncrement(
            &Adapter->DisplayOccludedRetryReferenceAcquiredTransferredCount);
    }
    KeMemoryBarrier();
    (VOID)InterlockedExchange(
        &Slot->Ready, AGXW_DISPLAY_FLIP_DEFERRED_OCCLUDED);
    return TRUE;
}

static VOID AgxwDisplayRecordWorkerBreak(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ enum agxw_display_worker_break_reason Reason)
{
    if (!AgxwDiagnosticsCountersEnabled(Adapter) ||
        Reason <= AGXW_DISPLAY_WORKER_BREAK_NONE ||
        Reason >= AGXW_DISPLAY_WORKER_BREAK_ADAPTER_COUNT) {
        return;
    }
    (VOID)InterlockedExchange(
        &Adapter->DisplayWorkerLastBreakReason, (LONG)Reason);
    if (Reason < AGXW_DISPLAY_WORKER_BREAK_REASON_COUNT)
        (VOID)InterlockedIncrement(&Adapter->DisplayWorkerBreakCount[Reason]);
    else
        (VOID)InterlockedIncrement(&Adapter->DisplayWorkerBreakCountS1[
            Reason - AGXW_DISPLAY_WORKER_BREAK_REASON_COUNT]);
}

/* ---- Producer S1 (D3): the park, its gated wakes, and completion with
 * retained content (N/j813-producer-mode-design-rev5-S1-20261117.md) ---- */

/* The park's causes; its 250 ms bound, the completion causes and the
 * decisions are core's (core/agxw_scanout.h, host-tested). */
#define AGXW_DISPLAY_PARK_GPU_WRITE 1
#define AGXW_DISPLAY_PARK_SLOTS_BUSY 2

/* enum agxw_display_park_end is core's (core/agxw_scanout.h, part 4). */

/* I1.11: the scheduler DPC's own test before it queues the worker
 * (AppleAgxWddm.c AgxwDpcRoutine). The keep path clears these under
 * DeviceLock, so after a keep no S1 wake queues a worker, and a worker that
 * runs anyway stops before the DCP. */
static BOOLEAN AgxwDisplayLive(_In_ PAGXW_ADAPTER Adapter)
{
    return Adapter->DisplayStarted && !Adapter->Stopping &&
           !Adapter->PnpRetainedStop && Adapter->Started;
}

/* I1.8: the sink wake. Interlocked only (AgxwQueueDisplayFlipWorker is), so
 * legal under DeviceLock at PASSIVE and from the park DPC at DISPATCH. */
_Use_decl_annotations_
VOID AgxwDisplayStandardWriteSetFinished(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    if (!AgxwDisplayLive(Adapter)) {
        (VOID)InterlockedIncrement64((volatile LONG64 *)&Adapter->DisplaySnapshotV2.wake_suppressed_not_live);
        return;
    }
    AgxwQueueDisplayFlipWorker(Adapter);
}

/* I1.5 (E1): the park timer's DPC decides nothing and touches no park state:
 * it only wakes the worker, which reads the park's own Deadline. A stale DPC
 * of an earlier park is one extra wake. */
static VOID AgxwDisplayParkDpc(
    _In_ PKDPC Dpc, _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1, _In_opt_ PVOID SystemArgument2)
{
    AGXW_UNUSED(Dpc);
    AGXW_UNUSED(SystemArgument1);
    AGXW_UNUSED(SystemArgument2);
    AgxwDisplayStandardWriteSetFinished((PAGXW_ADAPTER)DeferredContext);
}

_Use_decl_annotations_
VOID AgxwDisplayCancelPark(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    (VOID)KeCancelTimer(&Adapter->DisplayParkTimer);
    (VOID)InterlockedExchange(&Adapter->DisplayParkCause, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayParkGeneration, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayParkDeadline, 0);
}

/* I1.5: park the oldest READY flip (Generation). The first park of a
 * generation records its cause and a 250 ms deadline and sets the timer; a
 * later pass re-arms the remainder (an early wake), or answers TRUE at or
 * after the deadline (the caller completes with retained content). One
 * deadline per generation, whatever the cause. */
static BOOLEAN AgxwDisplayParkExpired(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ ULONG64 Generation, _In_ LONG Cause)
{
    LONG64 now = (LONG64)KeQueryInterruptTime();
    int64_t deadline = 0;
    LARGE_INTEGER due;
    uint32_t verdict;

    /* The clock is core's (agxw_display_park_decide, host-tested). */
    verdict = agxw_display_park_decide(
        (uint32_t)InterlockedCompareExchange(&Adapter->DisplayParkCause, 0, 0),
        (uint64_t)InterlockedCompareExchange64(&Adapter->DisplayParkGeneration, 0, 0),
        InterlockedCompareExchange64(&Adapter->DisplayParkDeadline, 0, 0),
        Generation, now, &deadline);
    if (verdict == AGXW_DISPLAY_PARK_EXPIRED)
        return TRUE;
    if (verdict == AGXW_DISPLAY_PARK_NEW) {
        (VOID)InterlockedExchange64(&Adapter->DisplayParkGeneration, (LONG64)Generation);
        (VOID)InterlockedExchange64(&Adapter->DisplayParkDeadline, deadline);
        (VOID)InterlockedExchange(&Adapter->DisplayParkCause, Cause);
        (VOID)InterlockedIncrement64(Cause == AGXW_DISPLAY_PARK_GPU_WRITE
                                         ? (volatile LONG64 *)&Adapter->DisplaySnapshotV2.parked_gpu_write
                                         : (volatile LONG64 *)&Adapter->DisplaySnapshotV2.parked_slots_busy);
    } else {
        if (InterlockedExchange(&Adapter->DisplayParkCause, Cause) != Cause)
            (VOID)InterlockedIncrement64(Cause == AGXW_DISPLAY_PARK_GPU_WRITE
                                             ? (volatile LONG64 *)&Adapter->DisplaySnapshotV2.parked_gpu_write
                                             : (volatile LONG64 *)&Adapter->DisplaySnapshotV2.parked_slots_busy);
    }
    due.QuadPart = -(deadline - now); /* relative: the same absolute deadline */
    (VOID)KeSetTimer(&Adapter->DisplayParkTimer, due, &Adapter->DisplayParkDpc);
    AgxwDisplayFlushSnapshotV2(Adapter, FALSE);
    return FALSE;
}

/* The park of Generation (if any) ends: cancel the timer, clear, count.
 * Part 4 invariant: park state set implies the parked flip is still queued
 * READY. Every exit by which a flip leaves calls this with its own generation
 * (the worker's FlipDone, the coalesce, the stop's cancel); keyed and
 * idempotent, so a second call or another generation's call does nothing. */
static VOID AgxwDisplayEndPark(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ ULONG64 Generation,
    _In_ enum agxw_display_park_end How)
{
    LONG cause;

    if (How == AGXW_DISPLAY_PARK_END_KEEP)
        return;
    if ((ULONG64)InterlockedCompareExchange64(
            &Adapter->DisplayParkGeneration, 0, 0) != Generation)
        return;
    cause = InterlockedExchange(&Adapter->DisplayParkCause, 0);
    if (cause == 0)
        return;
    (VOID)KeCancelTimer(&Adapter->DisplayParkTimer);
    (VOID)InterlockedExchange64(&Adapter->DisplayParkGeneration, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayParkDeadline, 0);
    if (How == AGXW_DISPLAY_PARK_END_COPIED)
        (VOID)InterlockedIncrement64(cause == AGXW_DISPLAY_PARK_GPU_WRITE
                                         ? (volatile LONG64 *)&Adapter->DisplaySnapshotV2.park_woken_by_sink
                                         : (volatile LONG64 *)&Adapter->DisplaySnapshotV2.park_woken_by_d590);
    else if (How == AGXW_DISPLAY_PARK_END_EXPIRED)
        (VOID)InterlockedIncrement64((volatile LONG64 *)&Adapter->DisplaySnapshotV2.park_expired);
    else if (How == AGXW_DISPLAY_PARK_END_LOSS && cause == AGXW_DISPLAY_PARK_GPU_WRITE)
        (VOID)InterlockedIncrement64((volatile LONG64 *)&Adapter->DisplaySnapshotV2.park_released_by_loss);
}

/* Round 2 (FAILURE-MODES-user-present-path-2.md Q6, Q9): a retained
 * completion names this flip's address done while the DCP keeps scanning what
 * it scans. That releases nothing only when what it scans is the driver's own
 * pool (a snapshot slot). TRUE when any cached surface other than a snapshot
 * slot is in use (a superset of "the panel may scan an allocation's own
 * pages"). The worker's own cache; read without DeviceLock as the seed scan
 * does. */
static BOOLEAN AgxwDisplayDirectSurfaceCached(_In_ PAGXW_ADAPTER Adapter)
{
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        const AGXW_DISPLAY_SCANOUT_SURFACE *surface = &Adapter->DisplayScanoutSurfaces[index];

        if (surface->InUse && !AgxwDisplaySnapshotSlot(surface, NULL))
            return TRUE;
    }
    return FALSE;
}

/* I1.9: complete with retained content. No copy and no swap: the panel keeps
 * the slot it scans (in copy mode never the primary), so naming this flip's
 * own address only tells dxgkrnl the flip is finished. The caller releases
 * the slot and drops the allocation reference, once, like any completed
 * flip. DisplayResyncAllocation is untouched. */
static VOID AgxwDisplayCompleteRetained(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ const AGXW_DISPLAY_MPO_STATE *Mpo,
    _In_ PHYSICAL_ADDRESS Address, _In_ ULONG64 Generation,
    _In_ enum agxw_display_cwrc_cause Cause)
{
    volatile LONG64 *counter = NULL; /* a field of Adapter->DisplaySnapshotV2 */

    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipCompletedGeneration, (LONG64)Generation);
    if (Mpo->Kind == AGXW_DISPLAY_MPO3 && Mpo->PresentId != 0u) {
        /* The one MPO3 completion slot; the vsync worker reports it once
         * (with AGXW_FLIP_DROPS_ENABLED, 178-flips: after any older dropped
         * flip's owed one). */
#if AGXW_FLIP_DROPS_ENABLED
        (VOID)InterlockedExchange64(
            &Adapter->DisplayMpo3PendingGeneration, (LONG64)Generation);
#endif
        (VOID)InterlockedExchange64(
            &Adapter->DisplayMpo3PendingPresentId, (LONG64)Mpo->PresentId);
        KeMemoryBarrier();
        (VOID)InterlockedExchange(&Adapter->DisplayMpo3CompletionPending, 1);
    } else {
        /* The pair the D590 latch sets: the next CRTC_VSYNC retires it. */
        (VOID)InterlockedExchange64(
            &Adapter->DisplayFlipDisplayedAddress, Address.QuadPart);
        (VOID)InterlockedExchange(&Adapter->DisplayFlipDisplayedAddressValid, 1);
    }
    switch (Cause) {
    case AGXW_DISPLAY_CWRC_NEVER_WRITTEN: counter = (volatile LONG64 *)&Adapter->DisplaySnapshotV2.cwrc_never_written; break;
    case AGXW_DISPLAY_CWRC_SIZE_MISMATCH: counter = (volatile LONG64 *)&Adapter->DisplaySnapshotV2.cwrc_size_mismatch; break;
    case AGXW_DISPLAY_CWRC_EXPIRED: counter = (volatile LONG64 *)&Adapter->DisplaySnapshotV2.cwrc_expired; break;
    case AGXW_DISPLAY_CWRC_QUARANTINED: counter = (volatile LONG64 *)&Adapter->DisplaySnapshotV2.cwrc_quarantined; break;
    case AGXW_DISPLAY_CWRC_CPU_WRITE_FAILED: counter = (volatile LONG64 *)&Adapter->DisplaySnapshotV2.cwrc_cpu_write_failed; break;
    case AGXW_DISPLAY_CWRC_NOT_SCANNABLE: counter = (volatile LONG64 *)&Adapter->DisplaySnapshotV2.cwrc_not_scannable; break;
    default: break;
    }
    if (counter != NULL)
        (VOID)InterlockedIncrement64(counter);
    AgxwDisplayFlushSnapshotV2(Adapter, FALSE);
}

/* Part 3 R1 (the coordinator's decision; FAILURE-MODES-user-present-path-2.md
 * part 3): TRUE to complete a FLIP_RETAIN flip with the retained picture.
 * FALSE while a non-snapshot surface is cached, for EVERY cause: the caller
 * takes today's drop, counted here (cwrc_direct_cached for S1's causes,
 * l2_held_direct_cached for L2). S1's bound on a completion is given up in
 * exactly that case; the flip still leaves the queue at FlipDone. The rule is
 * core's (agxw_display_retained_allowed, host-tested). */
static BOOLEAN AgxwDisplayRetainedAllowed(_Inout_ PAGXW_ADAPTER Adapter, _In_ ULONG Cause)
{
    if (Cause == AGXW_DISPLAY_CWRC_NONE)
        return FALSE;
    if (agxw_display_retained_allowed(Cause, AgxwDisplayDirectSurfaceCached(Adapter) ? 1 : 0))
        return TRUE;
    (VOID)InterlockedIncrement64(
        Cause == AGXW_DISPLAY_CWRC_NOT_SCANNABLE
            ? (volatile LONG64 *)&Adapter->DisplaySnapshotV2.l2_held_direct_cached
            : (volatile LONG64 *)&Adapter->DisplaySnapshotV2.cwrc_direct_cached);
    return FALSE;
}

/* Part 3 R2, part 4: the worker's tail, after it cleared WorkQueued. TRUE when
 * the park this pass armed (HeldGeneration; 0: none) still stands and its
 * timer fired during the pass (its DPC's queue attempt may have met
 * WorkQueued at 1 and been lost) or its deadline passed. Never for park state
 * left from another flip. KeSetTimer resets the timer's signal state at every
 * arming, and the tail never arms it. The rule is core's
 * (agxw_display_park_tail_requeue, host-tested). */
static BOOLEAN AgxwDisplayParkRequeueDue(_In_ PAGXW_ADAPTER Adapter, _In_ ULONG64 HeldGeneration)
{
    return agxw_display_park_tail_requeue(
               AgxwDisplayLive(Adapter) ? 1 : 0,
               (uint32_t)InterlockedCompareExchange(&Adapter->DisplayParkCause, 0, 0),
               (uint64_t)InterlockedCompareExchange64(&Adapter->DisplayParkGeneration, 0, 0),
               (uint64_t)HeldGeneration,
               InterlockedCompareExchange64(&Adapter->DisplayParkDeadline, 0, 0),
               (int64_t)KeQueryInterruptTime(),
               KeReadStateTimer(&Adapter->DisplayParkTimer) ? 1 : 0) != 0;
}

/* ---- Ruling 3: the display as a class-A user of aperture pages ---------- */

_Use_decl_annotations_
VOID AgxwDisplayRevokeApertureRangeLocked(PAGXW_ADAPTER Adapter, SIZE_T FirstPage, SIZE_T Pages)
{
    Adapter->DisplayRevokeFirstPage = FirstPage;
    Adapter->DisplayRevokePages = Pages;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Adapter->DisplayRevokeActive, 1);
}

_Use_decl_annotations_
VOID AgxwDisplayEndApertureRevokeLocked(PAGXW_ADAPTER Adapter)
{
    (VOID)InterlockedExchange(&Adapter->DisplayRevokeActive, 0);
}

_Use_decl_annotations_
VOID AgxwDisplayRevokeAllocationLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    HANDLE canonical = AgxwCanonicalAllocationHandle(Adapter, AllocationHandle);

    if (canonical == NULL)
        canonical = AllocationHandle;
    (VOID)InterlockedExchangePointer(&Adapter->DisplayRevokeAllocation, canonical);
}

_Use_decl_annotations_
VOID AgxwDisplayEndAllocationRevoke(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchangePointer(&Adapter->DisplayRevokeAllocation, NULL);
    AgxwQueueDisplayFlipWorker(Adapter);
}

_Use_decl_annotations_
VOID AgxwDisplayRequestApertureRemoval(PAGXW_ADAPTER Adapter)
{
    (VOID)KeClearEvent(&Adapter->DisplayApertureRemovalEvent);
    (VOID)InterlockedExchange(&Adapter->DisplayApertureRemovalState, 0);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Adapter->DisplayApertureRemovalRequested, 1);
    AgxwQueueDisplayFlipWorker(Adapter);
}

_Use_decl_annotations_
LONG AgxwDisplayApertureRemovalState(PAGXW_ADAPTER Adapter)
{
    return InterlockedCompareExchange(&Adapter->DisplayApertureRemovalState, 0, 0);
}

_Use_decl_annotations_
VOID AgxwDisplayWaitApertureRemoval(PAGXW_ADAPTER Adapter, LONGLONG Timeout100ns)
{
    LARGE_INTEGER due;

    due.QuadPart = Timeout100ns < 0 ? Timeout100ns : -10000ll;
    if (Adapter != NULL)
        (VOID)KeWaitForSingleObject(&Adapter->DisplayApertureRemovalEvent, Executive,
                                    KernelMode, FALSE, &due);
    else
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &due);
}

/* The flip worker's pass for a pending removal (it owns the surface cache and
 * the scan-out mappings). Every cached surface with an aperture reference in
 * the revoked range is removed from the display's translation: unmapped from
 * the display's DART (UnmapScanout) and, only once that succeeded, its
 * references released, which ends the ledger's hold and frees its cache
 * slot. Our scan-out interface has no other way to remove a DART entry, so a
 * failed UnmapScanout leaves the surface and its pages held and the removal
 * failed (state 3): the unmap then fails closed, the surface named in
 * DisplayRemovalFailureSurface. A surface a pending present still names is
 * left for a later pass (the present's completion wakes the worker), so its
 * slot cannot be reused under it; snapshot slots hold driver pages and are
 * never in the range. A surface still on screen would first be switched to a
 * buffer the driver owns; that switch is not implemented, so removing one
 * marks the display path lost (a wrong frame or a display fault, touching
 * nobody's memory). */
static VOID AgxwDisplayServiceApertureRemoval(_Inout_ PAGXW_ADAPTER Adapter)
{
    HANDLE revoke_alloc;
    BOOLEAN range_revoke;
    BOOLEAN lost = FALSE;
    BOOLEAN deferred = FALSE;
    ULONG index;

    if (InterlockedCompareExchange(&Adapter->DisplayApertureRemovalRequested, 0, 0) == 0)
        return;
    revoke_alloc = InterlockedCompareExchangePointer(
        &Adapter->DisplayRevokeAllocation, NULL, NULL);
    range_revoke =
        (InterlockedCompareExchange(&Adapter->DisplayRevokeActive, 0, 0) != 0);
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        PAGXW_DISPLAY_SCANOUT_SURFACE surface = &Adapter->DisplayScanoutSurfaces[index];
        BOOLEAN matched = FALSE;
        uint32_t retired = 1u;
        SIZE_T reference;
        NTSTATUS status;

        if (!surface->InUse || surface->CleanupOnly || surface->PhysicalReferences == NULL ||
            AgxwDisplaySnapshotSlot(surface, NULL))
            continue;
        if (revoke_alloc != NULL && surface->Allocation == revoke_alloc) {
            matched = TRUE;
        } else if (range_revoke) {
            for (reference = 0u; reference < surface->PhysicalReferenceCount; reference++) {
                const AGXW_DISPLAY_PHYSICAL_REFERENCE *r = &surface->PhysicalReferences[reference];

                if (r->Retained != 0u && r->Fallback == AGXW_DISPLAY_REFERENCE_APERTURE &&
                    r->AperturePage < Adapter->DisplayRevokeFirstPage + Adapter->DisplayRevokePages &&
                    Adapter->DisplayRevokeFirstPage < r->AperturePage + 4u) {
                    matched = TRUE;
                    break;
                }
            }
        }
        if (!matched)
            continue;
        if (InterlockedCompareExchange(&Adapter->DisplayPendingPresent.InUse, 0, 0) != 0 &&
            Adapter->DisplayPendingPresent.Surface == surface) {
            deferred = TRUE; /* a later pass, once the present has drained */
            continue;
        }
        if (!NT_SUCCESS(Adapter->DisplayScanoutInterface.QuerySurfaceRetired(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                surface->Handle, &retired)) || retired == 0u) {
            /* Surface is currently live on DCP scanout. Switch DCP cleanly to
             * the driver-owned inherited framebuffer (Handle=NULL) once no
             * present is pending, then wait for D590/D594 to retire this
             * surface so UnmapScanout succeeds without marking the display
             * path lost. */
            if (InterlockedCompareExchange(&Adapter->DisplayPendingPresent.InUse, 0, 0) != 0) {
                deferred = TRUE;
                continue;
            }
            if (InterlockedCompareExchange(&Adapter->DisplayScanoutMode, 0, 0) ==
                AGXW_DISPLAY_SCANOUT_DIRECT_V3) {
                uint32_t handoff_swap_id = 0u;
                NTSTATUS handoff_status;

                (VOID)InterlockedExchange(&Adapter->DisplayPresentSubmitting, 1);
                handoff_status = Adapter->DisplayScanoutInterface.PresentScanout(
                    Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                    NULL, &handoff_swap_id);
                if (NT_SUCCESS(handoff_status)) {
                    if (Adapter->DisplayScanoutCaps.completion_source ==
                        APPLE_DISPLAY_COMPLETION_IBOOT_SYNC) {
                        PAGXW_DISPLAY_SCANOUT_SURFACE old_surface =
                            Adapter->DisplayCurrentScanoutSurface;
                        Adapter->DisplayCurrentScanoutSurface = NULL;
                        AgxwDisplaySurfaceSetActive(Adapter, old_surface, FALSE);
                        (VOID)InterlockedExchange(&Adapter->DisplayPresentSubmitting, 0);
                        retired = 0u;
                        (VOID)Adapter->DisplayScanoutInterface.QuerySurfaceRetired(
                            Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                            surface->Handle, &retired);
                        if (retired == 0u)
                            lost = TRUE;
                    } else if (handoff_swap_id != 0u) {
                        Adapter->DisplayPendingPresent.SwapId = handoff_swap_id;
                        Adapter->DisplayPendingPresent.Surface = NULL;
                        Adapter->DisplayPendingPresent.PrimaryAddress.QuadPart = 0;
                        Adapter->DisplayPendingPresent.Generation = 0u;
                        RtlZeroMemory(&Adapter->DisplayPendingMpoState,
                                      sizeof(Adapter->DisplayPendingMpoState));
                        KeMemoryBarrier();
                        (VOID)InterlockedExchange(
                            &Adapter->DisplayPendingPresent.InUse, 1);
                        (VOID)InterlockedExchange(
                            &Adapter->DisplayPresentSubmitting, 0);
                        deferred = TRUE;
                        continue;
                    } else {
                        (VOID)InterlockedExchange(&Adapter->DisplayPresentSubmitting, 0);
                        lost = TRUE;
                    }
                } else {
                    PAGXW_DISPLAY_SCANOUT_SURFACE old_surface;

                    if (handoff_status != STATUS_GRAPHICS_PRESENT_OCCLUDED) {
                        (VOID)InterlockedExchange(
                            &Adapter->DisplayPresentSubmitting, 0);
                        lost = TRUE;
                    } else {
                        /* Panel is powered off or source is occluded. The
                         * display may still have let the surface go, because
                         * nothing scans it (after a cold restart of the DCP).
                         * If not, defer without permanently poisoning
                         * DisplayPathLost = 1. */
                        retired = 0u;
                        if (!NT_SUCCESS(Adapter->DisplayScanoutInterface.QuerySurfaceRetired(
                                Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                                surface->Handle, &retired)) || retired == 0u) {
                            (VOID)InterlockedExchange(
                                &Adapter->DisplayPresentSubmitting, 0);
                            deferred = TRUE;
                            continue;
                        }
                        old_surface = Adapter->DisplayCurrentScanoutSurface;
                        Adapter->DisplayCurrentScanoutSurface = NULL;
                        AgxwDisplaySurfaceSetActive(Adapter, old_surface, FALSE);
                        (VOID)InterlockedExchange(
                            &Adapter->DisplayPresentSubmitting, 0);
                    }
                }
            } else {
                lost = TRUE;
            }
        }
        status = Adapter->DisplayScanoutInterface.UnmapScanout(
            Adapter->DisplayScanoutInterface.InterfaceHeader.Context, surface->Handle);
        if (!NT_SUCCESS(status)) {
            /* Not confirmed gone from the DART: nothing is released. */
            (VOID)InterlockedExchange64(
                &Adapter->DisplayRemovalFailureSurface, (LONG64)(ULONG_PTR)surface->Handle);
            (VOID)InterlockedExchange(&Adapter->DisplayRemovalFailureStatus, (LONG)status);
            KeMemoryBarrier();
            (VOID)InterlockedExchange(&Adapter->DisplayApertureRemovalState, 3);
            (VOID)InterlockedExchange(&Adapter->DisplayApertureRemovalRequested, 0);
            (VOID)KeSetEvent(&Adapter->DisplayApertureRemovalEvent, IO_NO_INCREMENT, FALSE);
            return;
        }
        if (surface->Allocation != NULL) {
            if (InterlockedCompareExchangePointer(
                    (PVOID volatile *)&Adapter->DisplayResyncAllocation,
                    NULL, surface->Allocation) == surface->Allocation) {
                (VOID)InterlockedExchange64(&Adapter->DisplayResyncAddress, 0);
            }
            if (InterlockedCompareExchangePointer(
                    (PVOID volatile *)&Adapter->DisplayBltFlipPendingAllocation,
                    NULL, surface->Allocation) == surface->Allocation) {
                (VOID)InterlockedExchange64(
                    &Adapter->DisplayBltFlipPendingAddress, 0);
            }
        }
        AgxwDisplayReleaseSurfacePages(Adapter, surface);
    }
    /* For allocation-targeted revocation, also drain any queued READY flip
     * slots still holding a View.Allocation reference to the revoked primary,
     * completing their generation without presenting revoked pages. */
    if (revoke_alloc != NULL && !deferred) {
        for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
            PAGXW_DISPLAY_FLIP_SLOT fslot = &Adapter->DisplayFlipSlots[index];
            HANDLE held;
            ULONG64 gen;

            if (InterlockedCompareExchange(&fslot->Busy, 0, 0) == 0 ||
                InterlockedCompareExchange(&fslot->Ready, 0, 0) !=
                    AGXW_DISPLAY_FLIP_READY ||
                fslot->View.Allocation != revoke_alloc) {
                continue;
            }
            held = fslot->View.Allocation;
            gen = fslot->Generation;
            if (gen > (ULONG64)InterlockedCompareExchange64(
                          &Adapter->DisplayFlipCompletedGeneration, 0, 0)) {
                (VOID)InterlockedExchange64(
                    &Adapter->DisplayFlipCompletedGeneration, (LONG64)gen);
            }
            AgxwDisplayReleaseFlipSlot(fslot);
            if (held != NULL) {
                AgxwDereferenceDisplayAllocation(Adapter, held);
            }
        }
    }
    if (lost)
        (VOID)InterlockedExchange(&Adapter->DisplayPathLost, 1);
    if (deferred)
        return; /* still requested: the worker comes back after the present */
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Adapter->DisplayApertureRemovalState, lost ? 2 : 1);
    (VOID)InterlockedExchange(&Adapter->DisplayApertureRemovalRequested, 0);
    (VOID)KeSetEvent(&Adapter->DisplayApertureRemovalEvent, IO_NO_INCREMENT, FALSE);
}

static BOOLEAN AgxwDisplayHasMaintenance(_In_ PAGXW_ADAPTER Adapter)
{
    return InterlockedCompareExchange(
               &Adapter->DisplayApertureRemovalRequested, 0, 0) != 0 ||
           InterlockedCompareExchange(
               &Adapter->DisplayRetirementReapRequested, 0, 0) != 0;
}

static VOID AgxwDisplayFlipWorkerRun(
    _Inout_ PAGXW_ADAPTER adapter,
    _Inout_opt_ PAGXW_DISPLAY_THREAD_STATE ThreadState)
{
    HANDLE gpu_write_blocked_allocation = NULL;
    BOOLEAN stopping = FALSE;          /* producer S1, I1.11 */
    BOOLEAN removal_waiting = FALSE;
    BOOLEAN parked_slots_busy = FALSE; /* producer S1, I1.5 (b) */
    ULONG64 park_held_generation = 0u; /* part 4: the park this pass armed */

    if (adapter == NULL) {
        return;
    }
    /* Work item published -> dedicated priority-16 display thread (or
     * CriticalWorkQueue fallback) ran it. Both flip start and completion
     * drain pay this wake. */
    AgxwDisplayAccountWait(
        &adapter->PresentWakeFlipWorkerTicks,
        &adapter->PresentWakeFlipWorkerCount,
        &adapter->PresentWakeFlipWorkerMaxTicks,
        InterlockedExchange64(&adapter->DisplayFlipWorkerQueueQpc, 0),
        KeQueryPerformanceCounter(NULL).QuadPart);
    for (;;) {
        PAGXW_DISPLAY_FLIP_SLOT slot;
        AGXW_DISPLAY_ALLOCATION_VIEW view;
        AGXW_DISPLAY_MPO_STATE mpo_state;
        PAGXW_DISPLAY_MPO_STATE slot_mpo_state;
        PHYSICAL_ADDRESS address;
        ULONG set_address_flags = 0u;
        BOOLEAN seed_candidate = FALSE;
        ULONG64 generation;
        BOOLEAN deferred = FALSE;
        LONG64 presentReturnQpc = 0;
        LONG64 dequeueQpc = 0;
        NTSTATUS status;
        enum agxw_display_worker_break_reason breakReason =
            AGXW_DISPLAY_WORKER_BREAK_NONE;
        ULONG standard_state = 0u;
        enum agxw_display_cwrc_cause cwrc = AGXW_DISPLAY_CWRC_NONE;
        BOOLEAN park_gpu_write = FALSE;
        BOOLEAN live_lost = FALSE;

        /* Ruling 3: an unmap waiting on the display is served first. */
        removal_waiting = InterlockedCompareExchange(
            &adapter->DisplayApertureRemovalRequested, 0, 0) != 0;
        if (removal_waiting) {
            AgxwDisplayServiceApertureRemoval(adapter);
            removal_waiting = InterlockedCompareExchange(
                &adapter->DisplayApertureRemovalRequested, 0, 0) != 0;
        }
        /* Producer S1 (I1.11): a worker that runs after a keep, a stop or a
         * Remove stops here, before the drain and anything in the DCP. */
        if (!AgxwDisplayLive(adapter)) {
            stopping = TRUE;
            (VOID)InterlockedIncrement64((volatile LONG64 *)&adapter->DisplaySnapshotV2.worker_stopping_breaks);
            AgxwDisplayRecordWorkerBreak(adapter, AGXW_DISPLAY_WORKER_BREAK_STOPPING);
            break;
        }
        while (AgxwDisplayDrainOneCompletion(adapter)) {
            /* Drain exact terminal events before starting another present. */
        }
        /* A completion drained above may have released the exact surface
         * the removal was waiting for. Retry before accepting another flip. */
        if (removal_waiting && InterlockedCompareExchange(
                &adapter->DisplayPendingPresent.InUse, 0, 0) == 0) {
            AgxwDisplayServiceApertureRemoval(adapter);
            removal_waiting = FALSE;
        }
        (VOID)InterlockedExchange(
            &adapter->DisplayRetirementReapRequested, 0);
        AgxwDisplayReapDestroyedRetiredSurfaces(adapter);
        if (InterlockedCompareExchange(
                &adapter->DisplayFlipPoisoned, 0, 0) != 0) {
            breakReason = InterlockedCompareExchange(
                              &adapter->DisplayCompletionOverflow, 0, 0) != 0
                              ? AGXW_DISPLAY_WORKER_BREAK_COMPLETION_OVERFLOW
                              : AGXW_DISPLAY_WORKER_BREAK_POISONED;
        } else if (InterlockedCompareExchange(
                       &adapter->DisplayPowerWakeTransition, 0, 0) != 0) {
            breakReason = AGXW_DISPLAY_WORKER_BREAK_POWER_WAKE;
        } else if (InterlockedCompareExchange(
                       &adapter->DisplayCompletionOverflow, 0, 0) != 0) {
            breakReason = AGXW_DISPLAY_WORKER_BREAK_COMPLETION_OVERFLOW;
        } else if (InterlockedCompareExchange(
                       &adapter->DisplayPendingPresent.InUse, 0, 0) != 0) {
            breakReason = AGXW_DISPLAY_WORKER_BREAK_PENDING_PRESENT;
        }
        if (breakReason != AGXW_DISPLAY_WORKER_BREAK_NONE) {
            AgxwDisplayRecordWorkerBreak(adapter, breakReason);
            break;
        }
        /* There is only one retained MPO3 completion slot.  Do not consume
         * another physical flip until the exact completed PresentId has been
         * reported to dxgkrnl; otherwise a transient synchronized-notify
         * failure could silently overwrite the retirement dependency. */
        if (InterlockedCompareExchange(
                &adapter->DisplayMpo3CompletionPending, 0, 0) != 0) {
            AgxwDisplayRecordWorkerBreak(
                adapter, AGXW_DISPLAY_WORKER_BREAK_MPO_COMPLETION);
            break;
        }
        if (InterlockedCompareExchangePointer(
                &adapter->DisplayRevokeAllocation, NULL, NULL) != NULL) {
            /* Hold new flip dequeue until BuildPagingBuffer clears its
             * allocation revocation; EndAllocationRevoke requeues us. */
            break;
        }
        slot = AgxwDisplayTakeNextFlip(adapter);
        if (slot == NULL) {
            AgxwDisplayRecordWorkerBreak(
                adapter, AGXW_DISPLAY_WORKER_BREAK_NO_READY_SLOT);
            break;
        }
        dequeueQpc = KeQueryPerformanceCounter(NULL).QuadPart;
        /* Slot published by SetVidPnSourceAddress -> dequeued here.  One
         * DxgkCbQueueDpc hop plus one work-item thread wake. */
        AgxwDisplayAccountWait(
            &adapter->PresentStageQueueTicks,
            &adapter->PresentStageQueueCount,
            &adapter->PresentStageQueueMaxTicks,
            InterlockedExchange64(
                &adapter->DisplayFlipSlotQueueQpc[
                    (ULONG)(slot - &adapter->DisplayFlipSlots[0])], 0),
            dequeueQpc);
        view = slot->View;
        address = slot->PrimaryAddress;
        set_address_flags = adapter->DisplayFlipSlotSetAddressFlags[
            (ULONG)(slot - &adapter->DisplayFlipSlots[0])];
        generation = slot->Generation;
        RtlZeroMemory(&mpo_state, sizeof(mpo_state));
        slot_mpo_state = AgxwDisplayMpoStateForSlot(adapter, slot);
        if (slot_mpo_state != NULL)
            mpo_state = *slot_mpo_state;

        /* Triton renders through a nested Honeykrisp runtime device, while
         * DXGI queues Present through the outer runtime device. A CPU fence
         * between those devices is neither required nor reliable: the KMD
         * already owns the exact backing-page write lifetime. Leave the slot
         * READY until completion clears gpu_dirty, then let the completion
         * path wake this worker. */
        if (mpo_state.Kind == AGXW_DISPLAY_MPO_NONE || mpo_state.Enabled) {
            KeEnterCriticalRegion();
            ExAcquirePushLockShared(&adapter->DeviceLock);
            if (!AgxwDisplayLive(adapter)) {
                /* Producer S1 (I1.11): the keep sets its flags under this lock. */
                live_lost = TRUE;
            } else if ((standard_state = AgxwDisplayStandardPrimaryStateLocked(
                            adapter, view.Allocation)) != 0u) {
                /* Producer S1 (D3): a standard primary never takes the
                 * never-written hold below (PM15) and never waits on the
                 * GPU's global state. In this order: (d) completes at once;
                 * (a) only in producer mode; a live write set parks; else
                 * the refill. */
                /* The decision is core's (agxw_display_flip_before_refill,
                 * host-tested); the expiry is decided below, unlocked. */
                uint32_t cause = AGXW_DISPLAY_CWRC_NONE;
                uint32_t action = agxw_display_flip_before_refill(
                    standard_state, AgxwUnifiedProducerMode(adapter) ? 1 : 0, 0, &cause);

                if (action == AGXW_DISPLAY_FLIP_RETAIN)
                    cwrc = (enum agxw_display_cwrc_cause)cause;
                else if (action == AGXW_DISPLAY_FLIP_PARK_WRITE)
                    park_gpu_write = TRUE;
                else
                    (VOID)InterlockedExchange(
                        &adapter->DisplayFirstFrameHoldPasses, 0);
            } else if (AgxwDisplayAllocationGpuWritePendingLocked(
                    adapter, view.Allocation)) {
                gpu_write_blocked_allocation = view.Allocation;
            } else if (AgxwDisplayAllocationNeverWrittenLocked(
                           adapter, view.Allocation) &&
                       InterlockedCompareExchange64(
                           &adapter->DisplayFlipCompletedGeneration,
                           0, 0) != 0) {
                /* The named primary has never held a completed GPU write, and
                 * something correct is already on the panel.
                 *
                 * AgxwBackingPoolLeaseLocked zeroes every new lease, so a
                 * primary created for a new swapchain is black until its first
                 * render retires.  The pending-write check above cannot see
                 * this: nothing is in flight into a buffer nobody has drawn
                 * into yet.  Publishing it puts a fully black frame on the
                 * panel, which is exactly what opening an app looked like --
                 * measured 0.1.712 with SCANOUT_FULL byte_or=0x00
                 * nonzero_pages=0/1450 while the flip completed normally, and
                 * measured again on 0.1.696 during a Notepad open.
                 *
                 * Hold the flip instead.  The panel keeps the previous, correct
                 * frame and this flip completes as soon as the first real
                 * render retires; the worker already re-arms on that edge, so
                 * no new wake path is needed.  This publishes strictly LATER,
                 * never earlier, so no cache maintenance is skipped and no
                 * fence is exposed before its bytes are visible.
                 *
                 * Bounded, because a legitimately black primary is legal: a
                 * lock screen or a blanked desktop must not wedge the panel
                 * forever. */
                /* Hold on the PROMISE, not on a clock.
                 *
                 * A never-written primary named by an address-set that carries
                 * no content promise must never reach DCP: dxgkrnl is
                 * transferring scanout ownership to a freshly created,
                 * zero-filled chain member, and DWM -- being damage-driven --
                 * will not compose into it until the next damage event. That is
                 * seconds away when the desktop is otherwise static, which is
                 * exactly the reported symptom: the panel blanks on app open
                 * and returns the moment the user touches anything.
                 *
                 * No timeout can fix that, and 0.1.713 through 0.1.715 proved
                 * it: every bound simply chose how long the panel showed black
                 * before showing it anyway (held=192 forced=24 with
                 * SCANOUT_FULL byte_or=0x00 across all 1450 pages). So this
                 * case has no bound at all. The panel keeps the previous
                 * surface, which the surface cache still holds mapped, until
                 * the first completed GPU write lands. Allocation destruction
                 * and VidPn teardown release it, not wall time.
                 *
                 * A never-written primary named by a real FlipImmediate or
                 * FlipOnNextVSync address-set is a different claim: dxgkrnl
                 * says a present happened, so content is expected and a
                 * driver-side disagreement must stay bounded. That keeps the
                 * pass budget. */
                /* BOUNDED, and it must stay bounded until holding actually
                 * PARKS this worker.
                 *
                 * Holding does not park anything: it breaks the dequeue loop
                 * and the worker is re-invoked immediately from the scheduler
                 * DPC's pass loop, so whatever bounds the hold is also the only
                 * thing bounding the spin. 0.1.715 learned this with a
                 * two-second deadline (held=90121) and 0.1.717 learned it again
                 * with no bound at all (held=1138296, forced=0) -- both starved
                 * completion into poisoning paging, and a poisoned firmware
                 * gates the ISR so the level-triggered mailbox FIFO never
                 * drained.
                 *
                 * The semantics below are still right: an address-set with no
                 * content promise should hold indefinitely, because DWM is
                 * damage-driven and will not compose into a freshly zeroed
                 * chain member until the next damage. Implementing that needs
                 * the worker to stop re-evaluating a held generation until a
                 * GPU write actually completes -- a real park, not a break. The
                 * flags are recorded and carried for that work; until it
                 * exists, both cases share the pass budget. */
                seed_candidate = TRUE;
                if (InterlockedIncrement(
                        &adapter->DisplayFirstFrameHoldPasses) <=
                    (LONG)AGXW_DISPLAY_FIRST_FRAME_HOLD_TICKS) {
                    gpu_write_blocked_allocation = view.Allocation;
                    (VOID)InterlockedIncrement64(
                        &adapter->DisplayFirstFrameHeldCount);
                } else {
                    /* Budget spent: publish anyway, and RESET so the next
                     * never-written primary gets its own hold budget.  Leaving
                     * the counter latched above the bound would make the very
                     * first forced publication disable the gate for the rest
                     * of the boot -- every later app open would blank again,
                     * and the counters would still look like the gate was
                     * working. */
                    (VOID)InterlockedExchange(
                        &adapter->DisplayFirstFrameHoldPasses, 0);
                    (VOID)InterlockedIncrement64(
                        &adapter->DisplayFirstFrameForcedCount);
                }
            } else {
                (VOID)InterlockedExchange(
                    &adapter->DisplayFirstFrameHoldPasses, 0);
            }
            ExReleasePushLockShared(&adapter->DeviceLock);
            KeLeaveCriticalRegion();
        }
        if (live_lost) {
            stopping = TRUE;
            (VOID)InterlockedIncrement64((volatile LONG64 *)&adapter->DisplaySnapshotV2.worker_stopping_breaks);
            AgxwDisplayRecordWorkerBreak(adapter, AGXW_DISPLAY_WORKER_BREAK_STOPPING);
            break;
        }
        /* Producer S1 (I1.5 a): park on the live write set, bounded; the sink
         * wake or the park timer runs this again. */
        if (park_gpu_write) {
            uint32_t cause = AGXW_DISPLAY_CWRC_NONE;

            if (agxw_display_flip_before_refill(
                    standard_state, AgxwUnifiedProducerMode(adapter) ? 1 : 0,
                    AgxwDisplayParkExpired(adapter, generation, AGXW_DISPLAY_PARK_GPU_WRITE)
                        ? 1 : 0,
                    &cause) == AGXW_DISPLAY_FLIP_RETAIN) {
                cwrc = (enum agxw_display_cwrc_cause)cause;
            } else {
                gpu_write_blocked_allocation = view.Allocation;
                /* Part 4: the park this pass armed; the tail's term is its. */
                park_held_generation = generation;
            }
        }
        if (gpu_write_blocked_allocation != NULL) {
            AgxwDisplayRecordWorkerBreak(
                adapter, AGXW_DISPLAY_WORKER_BREAK_GPU_WRITE_PENDING);
            break;
        }

        (VOID)InterlockedExchange64(
            &adapter->DisplayFlipDequeuedGeneration, (LONG64)generation);
        if (cwrc != AGXW_DISPLAY_CWRC_NONE) {
            const BOOLEAN allowed = AgxwDisplayRetainedAllowed(adapter, (ULONG)cwrc);

            /* The end kind is core's (part 4); the same as before here. */
            AgxwDisplayEndPark(adapter, generation,
                               (enum agxw_display_park_end)agxw_display_park_end_for_exit(
                                   allowed ? AGXW_DISPLAY_FLIP_EXIT_COMPLETED
                                           : AGXW_DISPLAY_FLIP_EXIT_DROPPED,
                                   (uint32_t)cwrc));
            if (allowed) {
                AgxwDisplayCompleteRetained(adapter, &mpo_state, address, generation, cwrc);
                status = STATUS_SUCCESS;
            } else {
                /* R1: today's drop (no completion), as for a refused refill. */
                status = STATUS_DEVICE_BUSY;
                /* Part 4, report-only: a sticky cause drops every later flip
                 * of this primary while the direct surface stays cached. */
                if (cwrc == AGXW_DISPLAY_CWRC_QUARANTINED ||
                    cwrc == AGXW_DISPLAY_CWRC_CPU_WRITE_FAILED)
                    AgxwG17RenderJournalStickyDrop(adapter, (ULONG)cwrc, generation);
            }
            goto FlipDone;
        }

        if (InterlockedCompareExchange(
                &adapter->DisplayScanoutMode, 0, 0) ==
            AGXW_DISPLAY_SCANOUT_UNAVAILABLE) {
            if (AgxwHardwareProfile(adapter)->id == AGXW_PROFILE_T6000_G13 &&
                adapter->Display.FrameBuffer.base != NULL &&
                adapter->Display.FrameBuffer.stride != 0u &&
                adapter->Display.FrameBuffer.height != 0u &&
                (SIZE_T)adapter->Display.FrameBuffer.height <=
                    MAXSIZE_T / (SIZE_T)adapter->Display.FrameBuffer.stride) {
                BOOLEAN copied = FALSE;

                LONG fb_seq = InterlockedCompareExchange(
                    &adapter->G13DirectFbPresentSeq, 0, 0);
                if (mpo_state.Kind != AGXW_DISPLAY_MPO_NONE &&
                    !mpo_state.Enabled) {
                    copied = TRUE;
                } else if (fb_seq != 0 &&
                           fb_seq != InterlockedCompareExchange(
                                         &adapter->G13DirectFbConsumedSeq, 0, 0)) {
                    (VOID)InterlockedExchange(
                        &adapter->G13DirectFbConsumedSeq, fb_seq);
                    copied = TRUE;
                } else if (view.Allocation != NULL) {
                    SIZE_T fb_bytes =
                        (SIZE_T)adapter->Display.FrameBuffer.stride *
                        (SIZE_T)adapter->Display.FrameBuffer.height;

                    LONG64 copy_start =
                        KeQueryPerformanceCounter(NULL).QuadPart;
                    LONG64 copy_end;

                    KeEnterCriticalRegion();
                    ExAcquirePushLockExclusive(&adapter->DeviceLock);
                    copied = AgxwCopyApertureAllocationToBufferLocked(
                        adapter, view.Allocation, (uint64_t)address.QuadPart,
                        adapter->Display.FrameBuffer.base, fb_bytes);
                    ExReleasePushLockExclusive(&adapter->DeviceLock);
                    KeLeaveCriticalRegion();
                    copy_end = KeQueryPerformanceCounter(NULL).QuadPart;
                    AgxwDisplayAccountWait(
                        &adapter->PresentStageMapTicks,
                        &adapter->PresentStageMapCount,
                        &adapter->PresentStageMapMaxTicks,
                        copy_start, copy_end);
                }
                if (copied) {
                    status = STATUS_SUCCESS;
                    (VOID)InterlockedIncrement(
                        &adapter->DisplayScanoutPresentAttemptCount);
                    (VOID)InterlockedIncrement(
                        &adapter->DisplayScanoutPresentSubmittedCount);
                    (VOID)InterlockedIncrement(
                        &adapter->DisplayScanoutCompletionCount);
                    (VOID)InterlockedIncrement(
                        &adapter->DisplayScanoutCompletionCompletedCount);
                    (VOID)InterlockedExchange64(
                        &adapter->DisplayFlipCompletedGeneration,
                        (LONG64)generation);
                    (VOID)InterlockedExchange64(
                        &adapter->DisplayFlipDisplayedAddress,
                        address.QuadPart);
                    (VOID)InterlockedExchange(
                        &adapter->DisplayFlipDisplayedAddressValid, 1);
                    (VOID)InterlockedExchange64(
                        &adapter->DisplayFlipReportedScanoutPa,
                        address.QuadPart);
                    AgxwDisplayPublishLatchedMpoState(adapter, &mpo_state);
                } else {
                    status = STATUS_DEVICE_BUSY;
                }
            } else {
                /* DIAGNOSTIC_CPU was the full-frame CPU copy, and that is gone.
                 * Refuse rather than silently presenting nothing: a mode that
                 * cannot put a pixel on the panel must not report success. */
                status = STATUS_NOT_SUPPORTED;
                (VOID)InterlockedIncrement(
                    &adapter->DisplayCompatCopySkippedCount);
            }
        } else {
            PAGXW_DISPLAY_SCANOUT_SURFACE surface = NULL;
            uint32_t swap_id = 0u;

            if (mpo_state.Kind != AGXW_DISPLAY_MPO_NONE &&
                !mpo_state.Enabled) {
                status = STATUS_SUCCESS;
            } else {
                /* 0.20.3.0 origin counter: the flip's own SetAddress flags. */
                status = AgxwDisplayGetOrMapSurface(
                    adapter, &view, address, generation, set_address_flags,
                    &surface);
            }
            /* Producer S1 (I1.5 b, I1.9 b) and L2: the refill's outcome; the
             * decision is core's (agxw_display_flip_after_refill). A flip
             * that cannot get new pixels completes with the retained picture;
             * a park waits, bounded; anything else is today's drop. */
            {
                uint32_t outcome;
                uint32_t cause = AGXW_DISPLAY_CWRC_NONE;
                uint32_t action;
                BOOLEAN expired = FALSE;

                if (NT_SUCCESS(status))
                    outcome = AGXW_DISPLAY_REFILL_COPIED;
                else if (status == STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE)
                    outcome = AGXW_DISPLAY_REFILL_VIEW_REFUSED;
                else if (standard_state != 0u &&
                         InterlockedExchange(&adapter->DisplayRefillSlotsBusy, 0) != 0)
                    outcome = AGXW_DISPLAY_REFILL_SLOTS_BUSY;
                else
                    outcome = AGXW_DISPLAY_REFILL_OTHER;
                if (outcome == AGXW_DISPLAY_REFILL_SLOTS_BUSY)
                    expired = AgxwDisplayParkExpired(
                        adapter, generation, AGXW_DISPLAY_PARK_SLOTS_BUSY);
                action = agxw_display_flip_after_refill(
                    standard_state, outcome, expired ? 1 : 0, &cause);
                if (action == AGXW_DISPLAY_FLIP_PARK_SLOTS) {
                    /* Both slots unretired (a late D590): park, slot READY. */
                    parked_slots_busy = TRUE;
                    /* Part 4: the park this pass armed; the tail's term is its. */
                    park_held_generation = generation;
                    AgxwDisplayRecordWorkerBreak(
                        adapter, AGXW_DISPLAY_WORKER_BREAK_PARKED_SLOTS_BUSY);
                    break;
                }
                if (action == AGXW_DISPLAY_FLIP_RETAIN) {
                    const BOOLEAN allowed = AgxwDisplayRetainedAllowed(adapter, cause);

                    AgxwDisplayEndPark(adapter, generation,
                                       (enum agxw_display_park_end)agxw_display_park_end_for_exit(
                                           allowed ? AGXW_DISPLAY_FLIP_EXIT_COMPLETED
                                                   : AGXW_DISPLAY_FLIP_EXIT_DROPPED,
                                           cause));
                    if (allowed) {
                        AgxwDisplayCompleteRetained(adapter, &mpo_state, address, generation,
                                                    (enum agxw_display_cwrc_cause)cause);
                        status = STATUS_SUCCESS;
                        goto FlipDone;
                    }
                    /* R1: a non-snapshot surface is cached: today's drop,
                     * with the refill's own failure status (no completion). */
                }
                if (action == AGXW_DISPLAY_FLIP_REFILL && standard_state != 0u)
                    /* The refill copied: a park of this flip ends, woken. */
                    AgxwDisplayEndPark(adapter, generation,
                                       (enum agxw_display_park_end)agxw_display_park_end_for_exit(
                                           AGXW_DISPLAY_FLIP_EXIT_COPIED, AGXW_DISPLAY_CWRC_NONE));
                /* A DROP (any other refill failure) ends the park at FlipDone. */
            }
            /* Seed a never-written primary from what the panel is already
             * showing, so a content-free ownership transition publishes a
             * truthful frame instead of a zeroed one.
             *
             * Off by default. See TunableDisplaySeedPolicy for why this is a
             * knob and not a behaviour: a production miniport does not seed,
             * and whether this removes the blank tells us which defect we
             * actually have. */
            /* Fix (b): a snapshot slot was just filled with the primary's
             * own bytes; seeding would overwrite them. */
            if (NT_SUCCESS(status) && surface != NULL &&
                !AgxwDisplaySnapshotSlot(surface, NULL) &&
                seed_candidate &&
                InterlockedCompareExchange(
                    &adapter->TunableDisplaySeedPolicy, 0, 0) != 0) {
                PAGXW_DISPLAY_SCANOUT_SURFACE displayed = NULL;
                ULONG scan;

                /* Pick the seed source by GENERATION, not by matching the
                 * displayed ADDRESS.
                 *
                 * Matching the address is what made seeding dead code. An
                 * APERTURE segment is addressed from zero, so dxgkrnl
                 * legitimately flips the primary to offset 0x0 -- traced live
                 * while the Start menu was open: SET_ADDRESS primary=0x0
                 * flags=4 (FlipOnNextVSync). DisplayFlipDisplayedAddress then
                 * holds 0, no cached surface carries PrimaryAddress 0, the
                 * search finds nothing, and the never-written primary is
                 * published zero-filled. That is the blank, and the counters
                 * show it exactly: DISPLAY_FIRST_FRAME went held 80 -> 288 and
                 * forced 10 -> 36 across one episode, twenty-six black frames,
                 * while DISPLAY_SEED stayed at seeds=1 for the whole boot.
                 *
                 * The most recently completed surface is what the panel is
                 * actually showing, and its generation says so without
                 * reference to any address. Zero is a real offset here; it must
                 * never be read as "nothing". */
                for (scan = 0u;
                     scan < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; scan++) {
                    PAGXW_DISPLAY_SCANOUT_SURFACE candidate =
                        &adapter->DisplayScanoutSurfaces[scan];

                    if (candidate->InUse && !candidate->CleanupOnly &&
                        candidate != surface &&
                        candidate->PhysicalPages != NULL &&
                        candidate->PhysicalReferenceCount ==
                            surface->PhysicalReferenceCount &&
                        (displayed == NULL ||
                         candidate->LastUseGeneration >
                             displayed->LastUseGeneration)) {
                        displayed = candidate;
                    }
                }
                if (displayed != NULL &&
                    surface->PhysicalPages != NULL &&
                    surface->PhysicalReferenceCount != 0u) {
                    NTSTATUS seed;

                    KeEnterCriticalRegion();
                    ExAcquirePushLockExclusive(&adapter->DeviceLock);
                    seed = AgxwDisplaySeedScanoutPagesLocked(
                        adapter, displayed->PhysicalPages,
                        surface->PhysicalPages,
                        surface->PhysicalReferenceCount, FALSE);
                    ExReleasePushLockExclusive(&adapter->DeviceLock);
                    KeLeaveCriticalRegion();
                    if (!NT_SUCCESS(seed)) {
                        (VOID)InterlockedIncrement64(
                            &adapter->DisplaySeedFailureCount);
                    }
                }
            }
            if (NT_SUCCESS(status)) {
                uint64_t scanout_pa =
                    (surface != NULL && surface->PhysicalPages != NULL &&
                     surface->PhysicalReferenceCount != 0u)
                        ? surface->PhysicalPages[0]
                        : 0u;
                uint32_t reference_kind =
                    (surface != NULL &&
                     surface->PhysicalReferenceCount != 0u)
                        ? surface->PhysicalReferences[0].Fallback
                        : AGXW_DISPLAY_REFERENCE_APERTURE;

                AgxwDisplayRecordScanoutEvent(
                    adapter, AGXW_SCANOUT_EVENT_PRESENTED, generation,
                    surface != NULL ? surface->Allocation : NULL, address,
                    scanout_pa, reference_kind);
                (VOID)InterlockedIncrement(
                    &adapter->DisplayScanoutPresentAttemptCount);
                {
                    LARGE_INTEGER present_start =
                        KeQueryPerformanceCounter(NULL);
                    LARGE_INTEGER present_end;
                    LONG64 present_delta;

                    /* Dequeue -> the DCP call.  Surface cache lookup, and on a
                     * fallback-backed primary the whole per-present copy. */
                    AgxwDisplayAccountWait(
                        &adapter->PresentStageMapTicks,
                        &adapter->PresentStageMapCount,
                        &adapter->PresentStageMapMaxTicks,
                        dequeueQpc, present_start.QuadPart);
                    AgxwDisplaySurfaceSetActive(
                        adapter,
                        (mpo_state.Kind != AGXW_DISPLAY_MPO_NONE &&
                         !mpo_state.Enabled)
                            ? NULL
                            : surface,
                        TRUE);
#if APPLE_DISPLAY_DIRECT_SESSION
                    if (AppleDisplayDirectOwnerHdrCapable() &&
                        surface != NULL && surface->Handle != NULL &&
                        (mpo_state.Kind == AGXW_DISPLAY_MPO_NONE ||
                         mpo_state.Enabled)) {
                        uint8_t dcpCs = ASI_DCP_H17G_COLORSPACE_P3_D65;
                        uint8_t dcpXfer = ASI_DCP_H17G_XFER_SRGB;
                        uint32_t edrHm = 1000u;
                        if (mpo_state.Kind == AGXW_DISPLAY_MPO3) {
                            if (mpo_state.ColorSpaceTag == 1u ||
                                mpo_state.ColorSpaceTag == 2u) {
                                ULONG curNits =
                                    AppleDisplayDirectOwnerGetBrightness();
                                uint32_t sdrNits =
                                    curNits >= 50u ? (uint32_t)curNits : 250u;
                                if (mpo_state.ColorSpaceTag == 1u) {
                                    dcpCs = ASI_DCP_H17G_COLORSPACE_BT2020;
                                    dcpXfer = ASI_DCP_H17G_XFER_PQ;
                                } else {
                                    dcpCs = ASI_DCP_H17G_COLORSPACE_BT709;
                                    dcpXfer = ASI_DCP_H17G_XFER_LINEAR;
                                }
                                {
                                    const struct asi_dcp_board_config *dcpBoard =
                                        AppleDisplayDirectOwnerBoard();
                                    uint32_t peakNits =
                                        (dcpBoard != NULL && dcpBoard->panel_peak_nits != 0u)
                                            ? dcpBoard->panel_peak_nits
                                            : ASI_J516C_PANEL_PEAK_NITS;
                                    uint32_t edrCeil =
                                        (dcpBoard != NULL && dcpBoard->edr_ceiling_x1000 != 0u)
                                            ? dcpBoard->edr_ceiling_x1000
                                            : ASI_J516C_EDR_CEILING_X1000;
                                    edrHm = (peakNits * 1000u) / sdrNits;
                                    if (edrHm > edrCeil)
                                        edrHm = edrCeil;
                                }
                            } else if (mpo_state.ColorSpaceTag == 3u) {
                                dcpCs = ASI_DCP_H17G_COLORSPACE_BT2020;
                                dcpXfer = ASI_DCP_H17G_XFER_SRGB;
                            }
                        }
                        {
                            BOOLEAN needSetColor = TRUE;
                            ULONG surfIdx = AGXW_DISPLAY_SCANOUT_SURFACE_COUNT;
                            if (surface >= &adapter->DisplayScanoutSurfaces[0] &&
                                surface <
                                    &adapter->DisplayScanoutSurfaces
                                         [AGXW_DISPLAY_SCANOUT_SURFACE_COUNT]) {
                                surfIdx = (ULONG)(
                                    surface -
                                    &adapter->DisplayScanoutSurfaces[0]);
                                {
                                    const AGXW_DISPLAY_SURFACE_COLOR_CACHE *cc =
                                        &adapter
                                             ->DisplaySurfaceColorCache[surfIdx];
                                    if (cc->Valid != 0u &&
                                        cc->Handle == surface->Handle &&
                                        cc->Colorspace == dcpCs &&
                                        cc->XferFunc == dcpXfer &&
                                        cc->EdrHeadroomX1000 == edrHm) {
                                        needSetColor = FALSE;
                                    }
                                }
                            }
                            if (needSetColor) {
                                NTSTATUS colorStatus =
                                    AppleDisplayDirectScanoutSetColor(
                                        surface->Handle, dcpCs, dcpXfer, edrHm);
                                if (NT_SUCCESS(colorStatus) &&
                                    surfIdx <
                                        AGXW_DISPLAY_SCANOUT_SURFACE_COUNT) {
                                    PAGXW_DISPLAY_SURFACE_COLOR_CACHE cc =
                                        &adapter
                                             ->DisplaySurfaceColorCache[surfIdx];
                                    cc->Handle = surface->Handle;
                                    cc->Colorspace = dcpCs;
                                    cc->XferFunc = dcpXfer;
                                    cc->EdrHeadroomX1000 = edrHm;
                                    cc->Valid = 1u;
                                }
                            }
                        }
                    }
#endif
                    (VOID)InterlockedExchange64(
                        &adapter->DisplayPendingSubmitQpc,
                        present_start.QuadPart);
                    KeMemoryBarrier();
                    (VOID)InterlockedExchange(
                        &adapter->DisplayPresentSubmitting, 1);
                    {
                        const ULONG maxAttempts = 25u;
                        ULONG retryIdx;
                        LARGE_INTEGER retryDelay;
                        retryDelay.QuadPart = -20000LL; /* 2 ms */
                        for (retryIdx = 0u; retryIdx < maxAttempts; ++retryIdx) {
                            swap_id = 0u;
                            status =
                                adapter->DisplayScanoutInterface.PresentScanout(
                                    adapter->DisplayScanoutInterface
                                        .InterfaceHeader.Context,
                                    (mpo_state.Kind != AGXW_DISPLAY_MPO_NONE &&
                                     !mpo_state.Enabled)
                                        ? NULL
                                        : surface->Handle,
                                    &swap_id);
                            if (swap_id != 0u ||
                                (status != STATUS_DEVICE_BUSY &&
                                 status != STATUS_DEVICE_NOT_READY)) {
                                break;
                            }
                            if (retryIdx + 1u == maxAttempts ||
                                KeGetCurrentIrql() != PASSIVE_LEVEL) {
                                break;
                            }
                            (VOID)KeDelayExecutionThread(KernelMode, FALSE,
                                                         &retryDelay);
                            /* A refused swap owns no new retirement. Service
                             * queued VSync on the same thread before retrying
                             * so DCP backpressure cannot delay the existing
                             * retirement for the entire retry window. */
                            if (ThreadState != NULL &&
                                InterlockedCompareExchange(
                                    &ThreadState->VsyncRunning, 0, 0) == 0)
                                (VOID)AgxwDisplayServiceThreadVsync(ThreadState);
                            if (!AgxwDisplayLive(adapter) ||
                                InterlockedCompareExchange(
                                    &adapter->DisplayPowerWakeTransition, 0, 0) != 0 ||
                                InterlockedCompareExchange(
                                    &adapter->DisplayFlipPoisoned, 0, 0) != 0) {
                                break;
                            }
                        }
                    }
                    present_end = KeQueryPerformanceCounter(NULL);
                    presentReturnQpc = present_end.QuadPart;
                    present_delta =
                        present_end.QuadPart - present_start.QuadPart;
                    if (present_delta > 0) {
                        LONG64 previous_max;

                        (VOID)InterlockedExchangeAdd64(
                            &adapter->DisplayPresentScanoutTicks,
                            present_delta);
                        (VOID)InterlockedIncrement64(
                            &adapter->DisplayPresentScanoutCount);
                        do {
                            previous_max = InterlockedCompareExchange64(
                                &adapter->DisplayPresentScanoutMaxTicks,
                                0, 0);
                            if (present_delta <= previous_max)
                                break;
                        } while (InterlockedCompareExchange64(
                                     &adapter->DisplayPresentScanoutMaxTicks,
                                     present_delta, previous_max) !=
                                 previous_max);
                    }
                }
                if (swap_id != 0u &&
                    (NT_SUCCESS(status) ||
                     adapter->DisplayScanoutCaps.completion_source !=
                         APPLE_DISPLAY_COMPLETION_IBOOT_SYNC)) {
                    (VOID)InterlockedIncrement(
                        &adapter->DisplayScanoutPresentSubmittedCount);
                    if (!NT_SUCCESS(status)) {
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayScanoutPresentUncertainCount);
                    }
                    adapter->DisplayPendingPresent.SwapId = swap_id;
                    adapter->DisplayPendingPresent.Surface = surface;
                    adapter->DisplayPendingPresent.PrimaryAddress = address;
                    (VOID)InterlockedExchange(
                        &adapter->DisplayPendingPresentSetAddressFlags,
                        (LONG)set_address_flags);
                    /* The physical base DCP is actually scanning for this
                     * present -- what dxgkrnl must be handed at vsync to
                     * retire the flip.  Captured by value here. */
                    adapter->DisplayPendingScanoutBasePa =
                        (surface != NULL &&
                         surface->PhysicalPages != NULL &&
                         surface->PhysicalReferenceCount != 0u)
                            ? surface->PhysicalPages[0]
                            : 0u;
                    adapter->DisplayPendingPresent.Generation = generation;
                    adapter->DisplayPendingMpoState = mpo_state;
                    /* Arm the asynchronous tail: everything from here to the
                     * present completion callback belongs to DCP transport. */
                    (VOID)InterlockedExchange64(
                        &adapter->PresentArmPresentReturnQpc,
                        presentReturnQpc);
                    if (AgxwDiagnosticsCountersEnabled(adapter)) {
                        (VOID)InterlockedExchange(
                            &adapter->DisplayPendingDiagToken,
                            (LONG)swap_id);
                        (VOID)InterlockedExchange64(
                            &adapter->DisplayPendingDiagGeneration,
                            (LONG64)generation);
                        (VOID)InterlockedExchange64(
                            &adapter->DisplayPendingDiagStartQpc,
                            presentReturnQpc);
                    }
                    (VOID)InterlockedExchange64(
                        &adapter->DisplayPendingSubmitQpc,
                        presentReturnQpc);
                    KeMemoryBarrier();
                    (VOID)InterlockedExchange(
                        &adapter->DisplayPendingPresent.InUse, 1);
                    (VOID)InterlockedExchange(
                        &adapter->DisplayPresentSubmitting, 0);
                    /*
                     * IBOOT_SYNC has no asynchronous completion to wait for.
                     * PresentScanout returned only after DCP acknowledged the
                     * surface change over a blocking EPIC command, so the
                     * present is already complete and must be retired here --
                     * the same thing the DIAGNOSTIC_CPU branch above does on a
                     * successful copy.
                     *
                     * Without this the CRTC stream never advances: the first
                     * flip is dequeued and never completed, dxgkrnl never
                     * retires it, no second SetVidPnSourceAddress is ever
                     * issued, and the panel holds whatever that one flip left.
                     * That is exactly the presents=1/1 completions=0 signature
                     * measured on 0.1.318.
                     */
                    if (NT_SUCCESS(status) &&
                        adapter->DisplayScanoutCaps.completion_source ==
                            APPLE_DISPLAY_COMPLETION_IBOOT_SYNC) {
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayScanoutCompletionCount);
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayScanoutCompletionCompletedCount);
                        (VOID)InterlockedExchange64(
                            &adapter->DisplayFlipCompletedGeneration,
                            (LONG64)generation);
                        (VOID)InterlockedExchange64(
                            &adapter->DisplayFlipDisplayedAddress,
                            address.QuadPart);
                        (VOID)InterlockedExchange(
                            &adapter->DisplayFlipDisplayedAddressValid, 1);
                        (VOID)InterlockedExchange64(
                            &adapter->DisplayFlipReportedScanoutPa,
                            address.QuadPart);
                        AgxwDisplayPublishLatchedMpoState(
                            adapter, &mpo_state);
                        /* Remember what is on the panel so the vsync resync
                         * can re-present the same allocation without walking
                         * the surface cache at DISPATCH_LEVEL.
                         *
                         * Never store NULL here.  This used to write the
                         * pending surface unconditionally, so a completion
                         * that arrived with no pending surface CLEARED a
                         * handle the other capture sites had already taken --
                         * and nothing put it back, because the cache-hit
                         * capture only runs when a present arrives and the
                         * resync exists precisely because presents never
                         * arrive.  Measured on 0.1.587 as DISPLAY_RESYNC
                         * queued=0 bail=3 (no allocation captured) while
                         * SCANOUT_BACKING reported fallback_backed=1 and
                         * FLIP_ALLOC 3024x1964 was captured. */
                        if (adapter->DisplayPendingPresent.Surface != NULL) {
                            (VOID)InterlockedExchangePointer(
                                (PVOID volatile *)
                                    &adapter->DisplayResyncAllocation,
                                adapter->DisplayPendingPresent.Surface
                                    ->Allocation);
                        }
                        {
                            PAGXW_DISPLAY_SCANOUT_SURFACE old_surface =
                                adapter->DisplayCurrentScanoutSurface;
                            adapter->DisplayCurrentScanoutSurface =
                                adapter->DisplayPendingPresent.Surface;
                            AgxwDisplaySurfaceSetActive(
                                adapter, old_surface, FALSE);
                        }
                        (VOID)InterlockedExchange(
                            &adapter->DisplayPendingPresent.InUse, 0);
                        RtlZeroMemory(&adapter->DisplayPendingPresent,
                                      sizeof(adapter->DisplayPendingPresent));
                        RtlZeroMemory(&adapter->DisplayPendingMpoState,
                                      sizeof(adapter->DisplayPendingMpoState));
                    }
                } else {
                    (VOID)InterlockedExchange(
                        &adapter->DisplayPresentSubmitting, 0);
                    if (swap_id != 0u) {
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayScanoutPresentSubmittedCount);
                        if (!NT_SUCCESS(status)) {
                            (VOID)InterlockedIncrement(
                                &adapter->DisplayScanoutPresentUncertainCount);
                        }
                    }
                    AgxwDisplaySurfaceSetActive(
                        adapter,
                        (mpo_state.Kind != AGXW_DISPLAY_MPO_NONE &&
                         !mpo_state.Enabled)
                            ? NULL
                            : surface,
                        FALSE);
                    if (NT_SUCCESS(status)) {
                        status = STATUS_DEVICE_PROTOCOL_ERROR;
                        (VOID)InterlockedExchange(
                            &adapter->DisplayFlipPoisoned, 1);
                    } else if (status == STATUS_GRAPHICS_PRESENT_OCCLUDED ||
                               status == STATUS_DEVICE_BUSY ||
                               status == STATUS_DEVICE_NOT_READY ||
                               adapter->DisplayScanoutCaps.completion_source ==
                                   APPLE_DISPLAY_COMPLETION_IBOOT_SYNC) {
                    LONG64 completedGeneration =
                        InterlockedCompareExchange64(
                            &adapter->DisplayFlipCompletedGeneration, 0, 0);

                    if (AgxwDiagnosticsCountersEnabled(adapter)) {
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayOccludedStatusCount);
                    }

                    /* SetAddress already returned SUCCESS.  While Windows
                     * intentionally keeps the child in D3, publish this one
                     * generation through the inherited framebuffer so the
                     * synchronized CRTC stream truthfully advances instead
                     * of timing out -- but publishing it cost a full-frame CPU
                     * copy into a buffer the panel was not scanning, so the
                     * generation is simply left unadvanced now.  Child D0 must
                     * still retry the same slot so later CDD writes are
                     * scanned directly even if no new SetAddress arrives. */
                    if (completedGeneration < (LONG64)generation) {
                        if (AgxwDiagnosticsCountersEnabled(adapter)) {
                            (VOID)InterlockedIncrement(
                                &adapter->DisplayOccludedImmediateRetireCount);
                        }
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayCompatCopySkippedCount);
                        /* RETIRE the occluded flip instead of leaving the
                         * generation unadvanced.
                         *
                         * The reasoning above was written when publishing a
                         * generation cost a full-frame CPU copy into a buffer
                         * the panel was not scanning, so leaving it unadvanced
                         * was the cheaper of two bad options. DIRECT_V3 has no
                         * copy: advancing costs nothing now.
                         *
                         * Leaving it unadvanced is what freezes the desktop.
                         * dxgkrnl holds an outstanding flip that never retires,
                         * stops issuing SetVidPnSourceAddress, and the panel
                         * sits on its last frame until the source comes back --
                         * measured as a hard freeze for as long as Search is
                         * open, because Search keeps the source hidden.
                         *
                         * Retiring is truthful. The flip IS finished: it had
                         * nowhere visible to land and never will, so there is
                         * nothing left to wait for. No swap is invented, which
                         * is what made 0.1.757's SUCCESS return strand the
                         * caller and TDR the adapter.
                         *
                         * dxgkrnl learns of it only through a vsync, so report
                         * it as any other retirement: address, typed present
                         * ID, then an immediate notification, before the next
                         * flip replaces the address.  MEASURED on J416s: on
                         * panel wake two flips arrive before the source is
                         * visible again.  Unreported, dxgkrnl waited 5 s for
                         * them and reset the GPU (0x117, reason 3).  The
                         * address is only a cookie; the surface being scanned
                         * out is DisplayCurrentScanoutSurface. */
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayScanoutCompletionCount);
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayScanoutCompletionCompletedCount);
                        (VOID)InterlockedExchange64(
                            &adapter->DisplayFlipCompletedGeneration,
                            (LONG64)generation);
                        if (AgxwDisplayFlipHasCookie(adapter,
                                                     set_address_flags)) {
                            (VOID)InterlockedExchange64(
                                &adapter->DisplayFlipDisplayedAddress,
                                address.QuadPart);
                            (VOID)InterlockedExchange(
                                &adapter->DisplayFlipDisplayedAddressValid, 1);
                        }
                        AgxwDisplayTriggerHardwareVsync(
                            adapter, AgxwDisplayPublishLatchedMpoState(
                                         adapter, &mpo_state));
                        /* Retired, so it is NOT deferred.
                         *
                         * Deferring keeps the slot and makes the worker
                         * `continue` onto the same generation again. Combined
                         * with the retirement above that is a loop: the flip is
                         * complete and still queued, so it is re-processed
                         * forever. 0.1.759 shipped exactly that and turned an
                         * intermittent flyout freeze into a reliable one.
                         *
                         * A retired flip has to leave the queue like any other
                         * completed flip: fall through, release the slot, drop
                         * the allocation reference. Deferral is only for a flip
                         * that still has to be retried later. */
                        deferred = FALSE;
                    } else if (status == STATUS_GRAPHICS_PRESENT_OCCLUDED ||
                               status == STATUS_DEVICE_BUSY ||
                               status == STATUS_DEVICE_NOT_READY) {
                        if (AgxwDiagnosticsCountersEnabled(adapter)) {
                            (VOID)InterlockedIncrement(
                                &adapter->DisplayOccludedDeferAttemptCount);
                        }
                        if (AgxwDisplayDeferOccludedFlip(
                                adapter, slot, &view, address, generation,
                                surface)) {
                            if (AgxwDiagnosticsCountersEnabled(adapter)) {
                                (VOID)InterlockedIncrement(
                                    &adapter->DisplayOccludedDeferSuccessCount);
                            }
                            deferred = TRUE;
                        } else {
                            if (AgxwDiagnosticsCountersEnabled(adapter)) {
                                (VOID)InterlockedIncrement(
                                    &adapter->DisplayOccludedDeferFailureCount);
                            }
                        }
                    }
                    }
                }
            }
        }
FlipDone:
        (VOID)InterlockedExchange(
            &adapter->DisplayFlipLastStatus, (LONG)status);
        /* Part 4: this flip leaves the READY queue here by every path (the
         * slot is released below, or deferred occluded): a park of its
         * generation ends now. A no-op when an earlier exit ended it or it
         * was never parked; covers the refill DROP and the scan-out-
         * unavailable exits, which had no end of their own. */
        AgxwDisplayEndPark(adapter, generation,
                           (enum agxw_display_park_end)agxw_display_park_end_for_exit(
                               AGXW_DISPLAY_FLIP_EXIT_DONE, AGXW_DISPLAY_CWRC_NONE));
        if (deferred) {
            /* DEFERRED_OCCLUDED is invisible to the ordinary queue helper,
             * but a later SetAddress is still runnable and needs its own
             * compatibility completion.  Keep draining READY generations;
             * successful child D0 drains this worker, coalesces the complete
             * slot set, and promotes only its newest exact generation. */
            continue;
        }
        AgxwDisplayReleaseFlipSlot(slot);
        if (view.Allocation != NULL) {
            AgxwDereferenceDisplayAllocation(adapter, view.Allocation);
        }
        /* The current slot is now genuinely free.  A queue-full CDD retry
         * performed before AgxwDisplayReleaseFlipSlot was guaranteed to see
         * all slots busy again, relatch itself, and then remain stranded once
         * this worker went idle.  Take the last-writer-wins request only after
         * releasing the slot so an idle desktop's final copied frame is
         * always publishable.  A concurrent newer CDD request either wins
         * this exchange or occupies another slot; both outcomes preserve the
         * newest available frame. */
        {
            HANDLE pending = (HANDLE)InterlockedExchangePointer(
                (PVOID volatile *)&adapter->DisplayBltFlipPendingAllocation,
                NULL);

            if (pending != NULL) {
                PHYSICAL_ADDRESS pending_address;

                pending_address.QuadPart = InterlockedCompareExchange64(
                    &adapter->DisplayBltFlipPendingAddress, 0, 0);
                (VOID)InterlockedIncrement(
                    &adapter->DisplayBltFlipRequeueCount);
                (void)AgxwDisplayQueueFlipForBlt(
                    adapter, pending, pending_address);
            }
        }
    }
    (VOID)InterlockedExchange(&adapter->DisplayFlipWorkQueued, 0);
    KeMemoryBarrier();
    /* Close the producer race around WorkQueued: a SetAddress/DPC that
     * published while this worker was active could not queue another item. */
    if (stopping) {
        /* Producer S1 (I1.11): not live; no self-requeue (it would spin). */
    } else if (removal_waiting) {
        /* Re-running a removal against the same in-flight surface cannot
         * make progress. The completion wakes us. Cover a completion or
         * retirement request that raced the WorkQueued clear. */
        if (AgxwDisplayHasReadyCompletion(adapter) ||
            InterlockedCompareExchange(
                &adapter->DisplayRetirementReapRequested, 0, 0) != 0 ||
            InterlockedCompareExchange(
                &adapter->DisplayPendingPresent.InUse, 0, 0) == 0)
            AgxwQueueDisplayFlipWorker(adapter);
    } else if ((parked_slots_busy || gpu_write_blocked_allocation != NULL) &&
               (AgxwDisplayHasReadyCompletion(adapter) ||
                AgxwDisplayHasMaintenance(adapter))) {
        /* A parked flip cannot suppress independent work published while
         * this worker owned the queue bit. */
        AgxwQueueDisplayFlipWorker(adapter);
    } else if (parked_slots_busy) {
        if (AgxwDisplayParkRequeueDue(adapter, park_held_generation))
            AgxwQueueDisplayFlipWorker(adapter);
    } else if (gpu_write_blocked_allocation != NULL) {
        BOOLEAN still_pending;

        /* Completion can race the WorkQueued clear: if it finalized before
         * the clear, its wake observed this worker as active. Recheck after
         * publication so either this side or the completion side queues the
         * now-runnable flip, with no polling loop while the write is live. */
        KeEnterCriticalRegion();
        ExAcquirePushLockShared(&adapter->DeviceLock);
        still_pending = AgxwDisplayAllocationGpuWritePendingLocked(
            adapter, gpu_write_blocked_allocation);
        ExReleasePushLockShared(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        /* Part 3 R2: also a park whose timer wake this pass may have lost,
         * part 4: only the write-set park this pass armed. A direct-primary
         * GPU-write hold passes 0 and behaves exactly as at b8fb1a9. */
        if (!still_pending || AgxwDisplayHasReadyCompletion(adapter) ||
            AgxwDisplayParkRequeueDue(adapter, park_held_generation))
            AgxwQueueDisplayFlipWorker(adapter);
    } else {
        AgxwQueueDisplayFlipWorker(adapter);
    }
}

static VOID AgxwDisplayFlipWorker(_In_ PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    KPRIORITY prevPriority;

    if (adapter == NULL) {
        return;
    }
    /* Match completion worker priority on the CriticalWorkQueue fallback. */
    prevPriority = KeSetPriorityThread(
        KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 8);
    AgxwDisplayFlipWorkerRun(adapter, NULL);
    (VOID)KeSetPriorityThread(KeGetCurrentThread(), prevPriority);
}

VOID AgxwQueueDisplayFlipWorker(_Inout_ PAGXW_ADAPTER Adapter)
{
    BOOLEAN pending;

    if (Adapter == NULL || InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->DisplayPowerWakeTransition, 0, 0) != 0) {
        return;
    }
    pending = AgxwDisplayHasReadyCompletion(Adapter) ||
        AgxwDisplayHasMaintenance(Adapter) ||
        (InterlockedCompareExchange(
             &Adapter->DisplayPendingPresent.InUse, 0, 0) == 0 &&
         InterlockedCompareExchange(
             &Adapter->DisplayMpo3CompletionPending, 0, 0) == 0 &&
         InterlockedCompareExchangePointer(
             &Adapter->DisplayRevokeAllocation, NULL, NULL) == NULL &&
         AgxwDisplayHasReadyFlip(Adapter));
    if (pending && InterlockedCompareExchange(
            &Adapter->DisplayFlipWorkQueued, 1, 0) == 0) {
        KeMemoryBarrier();
#if AGXW_FLIP_DROPS_ENABLED
        if (InterlockedCompareExchange(
                &Adapter->DisplayPowerWakeTransition, 0, 0) != 0 ||
            InterlockedCompareExchange(
                &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
#else
        /* a254ea6f's form. 2a07aefb's poison re-read exists for drop
         * publication only, and it can only cancel passes, each of which
         * serves a pending aperture removal first (D1): not for boot 178. */
        if (InterlockedCompareExchange(
                &Adapter->DisplayPowerWakeTransition, 0, 0) != 0) {
#endif
            /* Close the gate-vs-CAS race: Begin may have observed zero only
             * after this producer's first gate read.  Cancel publication
             * before ExQueueWorkItem so the transition drain has a stable
             * zero and no latent worker can appear after panel power-on.
             * 178-flips: the same for the poison. A dropped flip's owed
             * completion goes out under the poison once DisplayFlipWorkQueued
             * reads zero (AgxwDisplayFlipDropPublishable); a pass queued
             * after that read, by a caller that read the poison clear just
             * before it was set, would drain an older completion behind it. */
            (VOID)InterlockedExchange(
                &Adapter->DisplayFlipWorkQueued, 0);
            return;
        }
        (VOID)InterlockedExchange64(
            &Adapter->DisplayFlipWorkerQueueQpc,
            KeQueryPerformanceCounter(NULL).QuadPart);
        {
            PAGXW_DISPLAY_THREAD_STATE thread_state =
                (PAGXW_DISPLAY_THREAD_STATE)Adapter->DisplayFlipThread;
            if (thread_state != NULL &&
                InterlockedCompareExchange(&thread_state->Running, 0, 0) != 0) {
                (VOID)InterlockedExchange(&thread_state->FlipWake, 1);
                (VOID)KeSetEvent(&thread_state->WakeEvent, IO_NO_INCREMENT, FALSE);
                return;
            }
        }
        ExQueueWorkItem(&Adapter->DisplayFlipWorkItem,
                        CriticalWorkQueue);
    }
}

NTSTATUS AgxwBeginDisplayPowerWakeTransition(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Adapter->Stopping || InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (InterlockedCompareExchange(
            &Adapter->DisplayPowerWakeTransition, 1, 0) != 0) {
        return STATUS_DEVICE_BUSY;
    }
    KeMemoryBarrier();
    if (Adapter->Stopping || InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
        (VOID)InterlockedExchange(
            &Adapter->DisplayPowerWakeTransition, 0);
        return STATUS_DEVICE_NOT_READY;
    }
    if (AgxwDisplayDrainZero(Adapter, &Adapter->DisplayFlipWorkQueued, -1)) {
        if (Adapter->Stopping || InterlockedCompareExchange(
                &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            return STATUS_DEVICE_NOT_READY;
        }
        return STATUS_SUCCESS;
    }
    (VOID)InterlockedExchange(&Adapter->DisplayPowerWakeTransition, 0);
    KeMemoryBarrier();
    AgxwQueueDisplayFlipWorker(Adapter);
    return STATUS_DEVICE_BUSY;
}

NTSTATUS AgxwEndDisplayPowerWakeTransition(
    _Inout_ PAGXW_ADAPTER Adapter, BOOLEAN PromoteNewest)
{
    LONG publicationState = 0;
    BOOLEAN drained;

    if (Adapter == NULL || InterlockedCompareExchange(
            &Adapter->DisplayPowerWakeTransition, 0, 0) == 0) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (PromoteNewest) {
        /* Begin drained the sole consumer before AppleDisplay changed panel
         * power. SetAddress may have published while that call ran, so close
         * the DIRQL publication gate briefly and drain every producer before
         * the two-pass newest-selection/release transaction. */
        publicationState = InterlockedOr(
            &Adapter->DisplayFlipPublicationGate,
            AGXW_DISPLAY_PUBLICATION_CLOSED);
        if ((publicationState & AGXW_DISPLAY_PUBLICATION_CLOSED) != 0) {
            /* Another owner (normally Stop) already closed publication. Do
             * not reopen its gate or run against a mutable/tearing-down slot
             * set after physical D0. */
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                                      (LONG)AGXW_FLIP_POISON_OTHER);
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            KeMemoryBarrier();
            return STATUS_DEVICE_BUSY;
        }
        drained = AgxwDisplayDrainZero(Adapter, &Adapter->DisplayFlipPublicationGate,
                                       AGXW_DISPLAY_PUBLICATION_COUNT_MASK);
        if (!drained ||
            InterlockedCompareExchange(
                &Adapter->DisplayFlipWorkQueued, 0, 0) != 0) {
            /* Keep publication closed if a producer failed to drain: clearing
             * its counted gate would corrupt the later Leave operation. The
             * physically powered panel remains fail-closed rather than
             * presenting from an unstable newest-generation snapshot. */
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                                      (LONG)AGXW_FLIP_POISON_OTHER);
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            KeMemoryBarrier();
            return STATUS_DEVICE_BUSY;
        }
        if (Adapter->Stopping || InterlockedCompareExchange(
                &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
            /* Stop owns the already-closed publication gate and waits for
             * this transition below. Leave its slots untouched. */
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            KeMemoryBarrier();
            return STATUS_DEVICE_BUSY;
        }
        AgxwDisplayCoalescePowerWake(Adapter);
        if (Adapter->Stopping || InterlockedCompareExchange(
                &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
            /* Quiesce cannot release slots until Transition reaches zero, so
             * a Stop racing the bounded coalesce is serialized. Never reopen
             * the publication gate after Stop has claimed it. */
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            KeMemoryBarrier();
            return STATUS_DEVICE_BUSY;
        }
    }
    if (PromoteNewest) {
        if (InterlockedCompareExchange(
                &Adapter->DisplayFlipPublicationGate, 0,
                AGXW_DISPLAY_PUBLICATION_CLOSED) !=
            AGXW_DISPLAY_PUBLICATION_CLOSED) {
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                                      (LONG)AGXW_FLIP_POISON_OTHER);
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            return STATUS_DEVICE_BUSY;
        }
        KeMemoryBarrier();
        if (Adapter->Stopping || InterlockedCompareExchange(
                &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
            /* Stop raced the owned reopen. Restore CLOSED before releasing
             * transition ownership; Quiesce drains any producer that entered
             * during this bounded window. */
            (VOID)InterlockedOr(
                &Adapter->DisplayFlipPublicationGate,
                AGXW_DISPLAY_PUBLICATION_CLOSED);
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            KeMemoryBarrier();
            return STATUS_DEVICE_BUSY;
        }
    }
    (VOID)InterlockedExchange(&Adapter->DisplayPowerWakeTransition, 0);
    KeMemoryBarrier();
    AgxwDisplayRetryOwedReap(Adapter);
    AgxwQueueDisplayFlipWorker(Adapter);
    return STATUS_SUCCESS;
}

static VOID AgxwTraceSetAddressEntry(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ const DXGKARG_SETVIDPNSOURCEADDRESS *Args)
{
    ULONG64 allocation = 0u;
    ULONG64 primary_address = 0u;

    if (Adapter == NULL)
        return;
    if (Args != NULL) {
        allocation = AGXW_DIAG_NO_POINTER(Args->hAllocation); /* K1 */
        primary_address = (ULONG64)Args->PrimaryAddress.QuadPart;
    }
    (VOID)InterlockedIncrement(&Adapter->SetAddressTrace.SetAddressCalls);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressStatus,
                              (LONG)STATUS_PENDING);
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressRejectReason,
        (LONG)AGXW_SET_ADDRESS_NULL_ARGS);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressIrql,
                              (LONG)KeGetCurrentIrql());
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressSourceId,
                              Args != NULL ? (LONG)Args->VidPnSourceId : -1);
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressAllocationNull,
        Args == NULL || Args->hAllocation == NULL ? 1 : 0);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressAllocationLow,
                              (LONG)(UINT32)allocation);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressAllocationHigh,
                              (LONG)(UINT32)(allocation >> 32));
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressPrimarySegment,
        Args != NULL ? (LONG)Args->PrimarySegment : -1);
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressPrimaryAddressLow,
        (LONG)(UINT32)primary_address);
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressPrimaryAddressHigh,
        (LONG)(UINT32)(primary_address >> 32));
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressContextCount,
                              Args != NULL ? (LONG)Args->ContextCount : -1);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressFlags,
                              Args != NULL ? (LONG)Args->Flags.Value : -1);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressPrivateSize,
                              Args != NULL ?
                                  (LONG)Args->DriverPrivateDataSize : -1);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressPrivateNull,
                              Args == NULL ||
                                  Args->pDriverPrivateData == NULL ? 1 : 0);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressDisplayStarted,
                              Adapter->DisplayStarted ? 1 : 0);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressQueueDpcPresent,
                              Adapter->DxgkInterface.DxgkCbQueueDpc != NULL ? 1 : 0);
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressPublicationEntered, 0);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressPoisoned,
                              InterlockedCompareExchange(
                                  &Adapter->DisplayFlipPoisoned, 0, 0) != 0 ? 1 : 0);
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressAllocationReferenced, 0);
    (VOID)InterlockedExchange(&Adapter->FlipAllocWidth, 0);
    (VOID)InterlockedExchange(&Adapter->FlipAllocHeight, 0);
    (VOID)InterlockedExchange(&Adapter->FlipAllocFormat, 0);
    (VOID)InterlockedExchange(&Adapter->FlipAllocSizeLow, 0);
    (VOID)InterlockedExchange(&Adapter->FlipAllocSizeHigh, 0);
    (VOID)InterlockedExchange(&Adapter->FlipAllocShadowPages, 0);
}

/* SetVidPnSourceAddress is callable at DISPATCH_LEVEL.  Its diagnostics must
 * never acquire DeviceLock: a contended executive pushlock waits and bugchecks
 * 0xB8 from dxgkrnl's DPC.  AgxwReferenceDisplayAllocation has already taken a
 * lock-free interlocked lifetime reference and copied this immutable shape, so
 * publish that same accepted view instead of looking the handle up again. */
static VOID AgxwTraceSetAddressAllocationView(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_DISPLAY_ALLOCATION_VIEW *View)
{
    if (Adapter == NULL || View == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->FlipAllocWidth, (LONG)View->Width);
    (VOID)InterlockedExchange(
        &Adapter->FlipAllocHeight, (LONG)View->Height);
    (VOID)InterlockedExchange(
        &Adapter->FlipAllocFormat, (LONG)View->Format);
    (VOID)InterlockedExchange(
        &Adapter->FlipAllocSizeLow, (LONG)(UINT32)View->Size);
    (VOID)InterlockedExchange(
        &Adapter->FlipAllocSizeHigh, (LONG)(UINT32)(View->Size >> 32));
    (VOID)InterlockedExchange(
        &Adapter->FlipAllocShadowPages, (LONG)View->ShadowPageCount);
}

static NTSTATUS AgxwTraceSetAddressResult(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ NTSTATUS Status,
    _In_ enum agxw_set_address_reject_reason Reason)
{
    if (Adapter != NULL) {
#if AGXW_FLIP_DROPS_ENABLED
        /* 178-flips: a drop (success with a case's reason) is counted in
         * DisplayFlipDrops, so accepted + rejected + drops = calls. */
        if (Reason == AGXW_SET_ADDRESS_ACCEPTED) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplaySetAddressAcceptedCount);
        } else if (!NT_SUCCESS(Status)) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplaySetAddressRejectedCount);
        }
        (VOID)InterlockedExchange(
            &Adapter->SetAddressTrace.SetAddressStatus, (LONG)Status);
        (VOID)InterlockedExchange(
            &Adapter->SetAddressTrace.SetAddressRejectReason,
            (LONG)Reason);
        AgxwWriteSetAddressTrace(
            Adapter,
            NT_SUCCESS(Status) && Reason == AGXW_SET_ADDRESS_ACCEPTED
                ? AGXW_DIAG_PERSIST_SUCCESS
                : AGXW_DIAG_PERSIST_FAILURE);
        if (NT_SUCCESS(Status) && Reason != AGXW_SET_ADDRESS_ACCEPTED)
            AgxwDisplayFlipDropWriteEvidence(Adapter, FALSE);
#else
        /* a254ea6f's form: every reason but ACCEPTED is a refusal. */
        if (Reason == AGXW_SET_ADDRESS_ACCEPTED) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplaySetAddressAcceptedCount);
        } else {
            (VOID)InterlockedIncrement(
                &Adapter->DisplaySetAddressRejectedCount);
        }
        (VOID)InterlockedExchange(
            &Adapter->SetAddressTrace.SetAddressStatus, (LONG)Status);
        (VOID)InterlockedExchange(
            &Adapter->SetAddressTrace.SetAddressRejectReason,
            (LONG)Reason);
        AgxwWriteSetAddressTrace(
            Adapter,
            NT_SUCCESS(Status) ? AGXW_DIAG_PERSIST_SUCCESS
                               : AGXW_DIAG_PERSIST_FAILURE);
#endif
    }
    return Status;
}

_Use_decl_annotations_
/* -------------------------------------------------------------------------
 * Multi-plane overlay -- the minimum that makes DWM flip instead of blt.
 *
 * DWM builds a BLT-model swapchain on this adapter (measured: three back
 * buffers created with pPrimaryDesc == NULL plus a separate primary,
 * pfnRotateResourceIdentities never called once, DXGI DDI SetDisplayMode used,
 * and every present arriving as DxgkDdiPresent Blt -- CDD_PRESENT blt=69 with
 * FLIP_PRESENT entry=0).  That happens even though the adapter already reports
 * SupportDirectFlip, FlipCaps.FlipIndependent and DdiPresentForIFlip, and the
 * runtime never once calls the UMD's CheckDirectFlipSupport -- so the refusal
 * is made above the user-mode driver, from adapter capability alone.  The one
 * capability still missing is multi-plane overlay, which is the path modern
 * DWM uses to put its composition surface on screen.
 *
 * This is deliberately the SMALLEST honest MPO: exactly one RGB plane (DWM's
 * own primary), no scaling, no rotation, no YUV, no post-composition.  Anything
 * else is refused, so the runtime can only ever hand us the one configuration
 * the DCP scanout path already implements -- pointing the panel at a different
 * allocation, which is precisely what DxgkDdiSetVidPnSourceAddress does today.
 * The flip itself therefore reuses that exact queue rather than adding a second
 * scanout mechanism.
 * ------------------------------------------------------------------------- */

/* MPO3 -- the WDDM 2.1 revision of the pair above.  DRIVER_INITIALIZATION_DATA
 * only has members to hold these from _WDDM2_1 onwards, which is the whole
 * reason AGXW_DDI_INTERFACE_VERSION is 0x6003 and not 0x5023. */
static BOOLEAN AgxwMpoRectIsFullMode(
    _In_ PAGXW_ADAPTER Adapter, _In_ const RECT *Rect)
{
    uint32_t mode_w = 0u;
    uint32_t mode_h = 0u;

    AgxwDisplayGetActiveMode(Adapter, &mode_w, &mode_h);
    return Rect != NULL && Rect->left == 0 && Rect->top == 0 &&
        Rect->right == (LONG)mode_w &&
        Rect->bottom == (LONG)mode_h &&
        Rect->right > Rect->left && Rect->bottom > Rect->top;
}

/* A primary (direct-scanout or standard) is the only allocation shape the
 * display path can put in front of DCP truthfully: tight-linear BGRA whose
 * bytes it resolves (canonical direct pages, or the snapshot slots). Any
 * other Describable allocation -- an application's shared flip-model buffer
 * offered for independent flip -- is optimal/twiddled and possibly lossless-
 * compressed, and its GPU output lives in shadow pages the aperture lookup
 * may not find; DCP would scan tile-shaped garbage and stale page contents
 * while every capture (DWM composes for it) looks clean. */
static BOOLEAN AgxwMpoAllocationIsScanoutCompatible(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE Allocation,
    _In_ BOOLEAN RequirePrimary)
{
    AGXW_DISPLAY_ALLOCATION_VIEW view;
    uint32_t mode_w = 0u;
    uint32_t mode_h = 0u;
    BOOLEAN compatible;

    if (Allocation == NULL ||
        !AgxwReferenceDisplayAllocation(Adapter, Allocation, &view)) {
        return FALSE;
    }
    /* view holds a display reference, so the allocation is live here. */
    if (RequirePrimary &&
        !AgxwDisplayAllocationIsPrimary(Adapter, view.Allocation)) {
        AgxwDereferenceDisplayAllocation(Adapter, view.Allocation);
        return FALSE;
    }
    AgxwDisplayGetActiveMode(Adapter, &mode_w, &mode_h);
    compatible =
        view.Width == mode_w &&
        view.Height == mode_h &&
        (view.Format == D3DDDIFMT_A8R8G8B8 ||
         view.Format == D3DDDIFMT_X8R8G8B8
#if APPLE_DISPLAY_DIRECT_SESSION
         || (AppleDisplayDirectOwnerHdrCapable() &&
             view.Format == D3DDDIFMT_A2R10G10B10)
#endif
        );
    AgxwDereferenceDisplayAllocation(Adapter, view.Allocation);
    return compatible;
}

static BOOLEAN AgxwMpo3AttributesSupported(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES3 *Attributes)
{
    BOOLEAN colorOk;

    if (Attributes == NULL)
        return FALSE;
    colorOk = (Attributes->ColorSpaceType ==
               D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
#if APPLE_DISPLAY_DIRECT_SESSION
    if (!colorOk && AppleDisplayDirectOwnerHdrCapable()) {
        colorOk =
            Attributes->ColorSpaceType ==
                D3DDDI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
            Attributes->ColorSpaceType ==
                D3DDDI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 ||
            Attributes->ColorSpaceType ==
                D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020;
    }
#endif
    return Attributes->Flags.Value == 0u &&
        Attributes->Rotation == D3DDDI_ROTATION_IDENTITY &&
        Attributes->Blend.Value == 0u &&
        colorOk &&
        AgxwMpoRectIsFullMode(Adapter, &Attributes->SrcRect) &&
        AgxwMpoRectIsFullMode(Adapter, &Attributes->DstRect) &&
        AgxwMpoRectIsFullMode(Adapter, &Attributes->ClipRect);
}

/* Plane-off is a physical scanout transition, not VidPN source withdrawal.
 * Queue it through the same PASSIVE DCP FIFO as an enabled flip so the old
 * user allocation remains pinned until inherited scanout actually latches,
 * and only then retire the MPO3 PresentId.  This producer has the same DIRQL
 * constraints as SetVidPnSourceAddress: fixed storage and interlocks only. */
static NTSTATUS AgxwDisplayQueueMpoPlaneDisable(
    PAGXW_ADAPTER Adapter, const AGXW_DISPLAY_MPO_STATE *MpoState)
{
    PAGXW_DISPLAY_FLIP_SLOT slot;
    PAGXW_DISPLAY_MPO_STATE slot_state;
    LONG64 generation;

#if AGXW_FLIP_DROPS_ENABLED
    if (Adapter == NULL || MpoState == NULL || MpoState->Enabled ||
        MpoState->Kind == AGXW_DISPLAY_MPO_NONE ||
        Adapter->DxgkInterface.DxgkCbQueueDpc == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* 178-flips: the driver's own states drop the plane-off (success); an
     * MPO3 one completes through its PresentId (AgxwDisplayFlipDrop). */
    if (!Adapter->DisplayStarted)
        return AgxwDisplayFlipDrop(Adapter, AGXW_SET_ADDRESS_DISPLAY_STOPPED,
                                   0u, 0, MpoState);
    if (!AgxwDisplayPublicationEnter(Adapter))
        return AgxwDisplayFlipDrop(Adapter, AGXW_SET_ADDRESS_PUBLICATION_CLOSED,
                                   0u, 0, MpoState);
    if (InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
        AgxwDisplayPublicationLeave(Adapter);
        return AgxwDisplayFlipDrop(Adapter, AGXW_SET_ADDRESS_POISONED,
                                   0u, 0, MpoState);
    }
    slot = AgxwDisplayReserveFlipSlot(Adapter);
    if (slot == NULL) {
        AgxwDisplayPublicationLeave(Adapter);
        return AgxwDisplayFlipDrop(Adapter, AGXW_SET_ADDRESS_NO_SLOT,
                                   0u, 0, MpoState);
    }
#else
    /* a254ea6f's form. */
    if (Adapter == NULL || MpoState == NULL || MpoState->Enabled ||
        MpoState->Kind == AGXW_DISPLAY_MPO_NONE ||
        Adapter->DxgkInterface.DxgkCbQueueDpc == NULL ||
        !Adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxwDisplayPublicationEnter(Adapter))
        return STATUS_DEVICE_NOT_READY;
    if (InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
        AgxwDisplayPublicationLeave(Adapter);
        return STATUS_DEVICE_NOT_READY;
    }
    slot = AgxwDisplayReserveFlipSlot(Adapter);
    if (slot == NULL) {
        AgxwDisplayPublicationLeave(Adapter);
        return STATUS_DEVICE_BUSY;
    }
#endif
    generation = InterlockedIncrement64(&Adapter->DisplayFlipGeneration);
    if (generation <= 0) {
        (VOID)InterlockedExchange64(&Adapter->DisplayFlipGeneration, 1);
        generation = 1;
    }
    RtlZeroMemory(&slot->View, sizeof(slot->View));
    slot->PrimaryAddress.QuadPart = 0;
    slot->Generation = (ULONG64)generation;
    /* Ruling 8, as for the blt re-present: a plane-off is not an address set,
     * and on the unified owner it must not inherit a stale marker that would
     * latch its zero PrimaryAddress. */
    if (AgxwIsUnifiedOwner(Adapter))
        Adapter->DisplayFlipSlotSetAddressFlags[
            (ULONG)(slot - &Adapter->DisplayFlipSlots[0])] = 0u;
    slot_state = AgxwDisplayMpoStateForSlot(Adapter, slot);
    if (slot_state == NULL) {
        AgxwDisplayReleaseFlipSlot(slot);
        AgxwDisplayPublicationLeave(Adapter);
        return STATUS_INVALID_DEVICE_STATE;
    }
    *slot_state = *MpoState;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&slot->Ready, AGXW_DISPLAY_FLIP_READY);
    /* Slot publication is service demand, not a scheduler interrupt. */
    AgxwDisplayKickFlipWorker(Adapter);
    AgxwDisplayPublicationLeave(Adapter);
    return STATUS_SUCCESS;
}

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
/* DxgkDdiGetMultiPlaneOverlayCaps is 2.2, not 2.1: at 0x6003 dxgkrnl learns
 * the same facts from DXGK_DRIVERCAPS::SupportMultiPlaneOverlay plus the
 * per-configuration answers CheckMultiPlaneOverlaySupport3 gives below. */
NTSTATUS AgxwGetMultiPlaneOverlayCaps(
    const HANDLE hAdapter,
    DXGKARG_GETMULTIPLANEOVERLAYCAPS *Caps)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || Caps == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Caps->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID)
        return STATUS_INVALID_PARAMETER;
    (VOID)InterlockedIncrement(&adapter->MpoCapsQueryCount);
    /* One plane, and that plane IS the DWM primary.  Claiming more would
     * invite a composition this driver cannot honour: DCP scanout retargets
     * which allocation the panel reads, it does not blend or scale planes. */
    Caps->MaxPlanes = 1;
    Caps->MaxRGBPlanes = 1;
    Caps->MaxYUVPlanes = 0;
    Caps->OverlayCaps.Value = 0;
    /* The PASSIVE DCP worker completes on the physical latch; it is not an
     * immediate-MPO engine. Rotation, filtering and stretch remain absent. */
    Caps->MaxStretchFactor = 1.0f;
    Caps->MaxShrinkFactor = 1.0f;
    return STATUS_SUCCESS;
}

/* Post-composition is rotation/stretch applied to the composed result.  The
 * DCP scanout path retargets which allocation the panel reads and does nothing
 * else, so the only honest factors are 1.0 in both directions -- which is what
 * "no post-composition" is spelled as here, because the DDI has no boolean. */
NTSTATUS AgxwGetPostCompositionCaps(
    CONST HANDLE hAdapter,
    DXGKARG_GETPOSTCOMPOSITIONCAPS *Caps)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || Caps == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Caps->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID)
        return STATUS_INVALID_PARAMETER;
    Caps->MaxStretchFactor = 1.0f;
    Caps->MaxShrinkFactor = 1.0f;
    return STATUS_SUCCESS;
}
#endif /* DXGKDDI_INTERFACE_VERSION_WDDM2_2 */

NTSTATUS AgxwCheckMultiPlaneOverlaySupport3(
    const HANDLE hAdapter,
    DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT3 *Check)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    const DXGK_MULTIPLANE_OVERLAY_PLANE_WITH_SOURCE2 *plane;

    if (adapter == NULL || Check == NULL)
        return STATUS_INVALID_PARAMETER;
    Check->Supported = FALSE;
    RtlZeroMemory(&Check->ReturnInfo, sizeof(Check->ReturnInfo));
    (VOID)InterlockedIncrement(&adapter->MpoCheckCount);
    if (Check->PlaneCount != 1u || Check->ppPlanes == NULL ||
        Check->ppPlanes[0] == NULL) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 1);
        return STATUS_SUCCESS;
    }
    /* Post-composition is rotation/scaling of the composed result. Refuse it
     * rather than ignoring it: a wrong answer here reaches the user as a
     * rotated or stretched desktop, not as an error. */
    if (Check->PostCompositionCount != 0u) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 2);
        return STATUS_SUCCESS;
    }
    plane = Check->ppPlanes[0];
    if (plane->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID ||
        plane->LayerIndex != 0u) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 3);
        return STATUS_SUCCESS;
    }
    if (!AgxwMpo3AttributesSupported(adapter, &plane->PlaneAttributes) ||
        !AgxwMpoAllocationIsScanoutCompatible(
            adapter, plane->hAllocation, FALSE)) {
        Check->ReturnInfo.FailingPlane = 0u;
        Check->ReturnInfo.TryAgain = 0u;
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 6);
        return STATUS_SUCCESS;
    }
    /* Independent flip of anything but a primary puts bytes DCP cannot read
     * correctly on the panel (AgxwDisplayAllocationIsPrimary). Refusing makes
     * DWM compose it instead. Reject code 7 says this gate refused. */
    if (InterlockedCompareExchange(&adapter->TunableScanoutPrimaryOnly, 0, 0) != 0 &&
        !AgxwMpoAllocationIsScanoutCompatible(
            adapter, plane->hAllocation, TRUE)) {
        Check->ReturnInfo.FailingPlane = 0u;
        Check->ReturnInfo.TryAgain = 0u;
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 7);
        return STATUS_SUCCESS;
    }
    Check->Supported = TRUE;
    (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 0);
    (VOID)InterlockedIncrement(&adapter->MpoCheckSupportedCount);
    return STATUS_SUCCESS;
}

NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay3(
    const HANDLE hAdapter,
    DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    DXGK_MULTIPLANE_OVERLAY_PLANE3 *plane;
    const DXGK_PRIMARYCONTEXTDATA *context;
    DXGKARG_SETVIDPNSOURCEADDRESS legacy;
    AGXW_DISPLAY_MPO_STATE mpo_state;

    if (adapter == NULL || Args == NULL)
        return STATUS_INVALID_PARAMETER;
    /* PrePresentNeeded is an OUT bit that asks dxgkrnl to call back before the
     * present.  Nothing here needs one, and the caller's structure is not
     * guaranteed zeroed, so state it rather than inherit it. */
    Args->OutputFlags.Value = 0u;
    if (Args->PlaneCount == 0u)
        return STATUS_SUCCESS;
    (VOID)InterlockedIncrement(&adapter->MpoSetAddressCount);
    if (Args->PlaneCount != 1u || Args->ppPlanes == NULL ||
        Args->ppPlanes[0] == NULL)
        return STATUS_INVALID_PARAMETER;
    /* CheckMultiPlaneOverlaySupport3 refuses every configuration that carries
     * post-composition, so receiving one means the OS is presenting something
     * it was told this driver cannot do.  Refuse instead of ignoring: post
     * composition is rotation and stretch of the composed result, and silently
     * dropping it puts an unrotated, unscaled desktop on the panel -- a wrong
     * picture the user sees, not an error anyone can find. */
    if (Args->pPostComposition != NULL)
        return STATUS_INVALID_PARAMETER;
    plane = Args->ppPlanes[0];
    plane->OutputFlags.Value = 0u;
    if (Args->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID ||
        plane->LayerIndex != 0u ||
        (plane->InputFlags.Value & ~UINT32_C(0x0000001d)) != 0u ||
        plane->InputFlags.FlipImmediate) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&mpo_state, sizeof(mpo_state));
    mpo_state.Kind = AGXW_DISPLAY_MPO3;
    mpo_state.Enabled = plane->InputFlags.Enabled ? TRUE : FALSE;
    mpo_state.PresentId = plane->PresentId;
    if (!plane->InputFlags.Enabled) {
        return AgxwDisplayQueueMpoPlaneDisable(adapter, &mpo_state);
    }
    if (!AgxwMpo3AttributesSupported(adapter, &plane->PlaneAttributes)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (plane->PlaneAttributes.ColorSpaceType ==
        D3DDDI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
        mpo_state.ColorSpaceTag = 1u;
    else if (plane->PlaneAttributes.ColorSpaceType ==
             D3DDDI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)
        mpo_state.ColorSpaceTag = 2u;
    else if (plane->PlaneAttributes.ColorSpaceType ==
             D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020)
        mpo_state.ColorSpaceTag = 3u;
    else
        mpo_state.ColorSpaceTag = 0u;
    if (plane->ContextCount == 0u || plane->ppContextData == NULL ||
        plane->ppContextData[0] == NULL)
        return STATUS_INVALID_PARAMETER;
    context = plane->ppContextData[0];
    if (!AgxwMpoAllocationIsScanoutCompatible(
            adapter, context->hAllocation,
            InterlockedCompareExchange(
                &adapter->TunableScanoutPrimaryOnly, 0, 0) != 0))
        return STATUS_INVALID_PARAMETER;

    /* Reuse the one scanout mechanism this driver has.  An MPO plane names the
     * same two things the legacy DDI does -- an allocation and the address the
     * panel should read -- so translate rather than duplicate: every fix to the
     * flip queue, the occlusion deferral and the DCP handshake then applies to
     * both entry points automatically. */
    RtlZeroMemory(&legacy, sizeof(legacy));
    legacy.VidPnSourceId = Args->VidPnSourceId;
    legacy.PrimaryAddress = context->SegmentAddress;
    legacy.hAllocation = context->hAllocation;
    legacy.PrimarySegment = context->SegmentId;
    legacy.Duration = Args->Duration;
    legacy.Flags.FlipOnNextVSync = plane->InputFlags.FlipOnNextVSync;
    return AgxwSetVidPnSourceAddressInternal(
        adapter, &legacy, &mpo_state);
}

/* This callback is requested only when a type-10 completion sets
 * PostPresentNeeded.  The one-plane path always reports that bit clear, so the
 * callback is registered defensively but is not part of normal retirement. */
NTSTATUS AgxwPostMultiPlaneOverlayPresent(
    CONST HANDLE hAdapter,
    CONST DXGKARG_POSTMULTIPLANEOVERLAYPRESENT *PostPresent)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || PostPresent == NULL)
        return STATUS_INVALID_PARAMETER;
    (VOID)InterlockedIncrement(&adapter->MpoPostPresentCount);
    /* One panel, one plane. A present naming any other target or layer did not
     * come from the configuration CheckMultiPlaneOverlaySupport3 accepted, so
     * record it instead of silently treating it as ours. */
    if (PostPresent->VidPnTargetId != APPLE_DISPLAY_VIDPN_TARGET_ID ||
        PostPresent->LayerIndex != 0u) {
        (VOID)InterlockedIncrement(&adapter->MpoPostPresentRejectCount);
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

/* ControlModeBehavior lets the OS ask for two mode-enumeration policies:
 * PrioritizeHDR (rank HDR-capable modes first) and ColorimetricControl (let
 * the OS drive the wire colorimetry rather than the driver).  This driver
 * exposes neither: the mode list comes from the panel's fixed timing set and
 * colorimetry is owned end-to-end by DCP, which we do not reprogram.
 *
 * The contract is that Satisfied and NotSatisfied together account for every
 * requested bit, so the honest answer is Satisfied = 0 and NotSatisfied =
 * Request.  Reporting a request as satisfied when nothing changed would make
 * the OS enumerate modes expecting an HDR-first ordering it never gets, and
 * that surfaces to the user as a display that silently refuses HDR content
 * rather than as an error.  STATUS_SUCCESS is still correct -- the call was
 * serviced; the answer is simply "no". */
NTSTATUS AgxwControlModeBehavior(
    CONST HANDLE hAdapter,
    DXGKARG_CONTROLMODEBEHAVIOR *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || Args == NULL)
        return STATUS_INVALID_PARAMETER;
    (VOID)InterlockedIncrement(&adapter->ControlModeBehaviorCount);
    (VOID)InterlockedExchange(&adapter->ControlModeBehaviorLastRequest,
                              (LONG)Args->Request.Value);
    Args->Satisfied.Value = 0u;
    Args->NotSatisfied.Value = Args->Request.Value;
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerHdrCapable() && Args->Request.PrioritizeHDR) {
        Args->Satisfied.PrioritizeHDR = 1u;
        Args->NotSatisfied.PrioritizeHDR = 0u;
    }
#endif
    return STATUS_SUCCESS;
}

/* UpdateMonitorLinkInfo reports STATIC per-monitor link capabilities. The OS
 * supplies UsageHints (its own overrides, e.g. "this target is a head-mounted
 * display") as input and the driver fills Capabilities.
 *
 * Every bit in DXGK_MONITORLINKINFO_CAPABILITIES is a claim about the wire
 * between us and the panel -- stereo, wide/high colour space -- and the link
 * here is an internal eDP owned by DCP. This driver never programs the wire
 * format, so it cannot honour a mode the OS would only enumerate because we
 * claimed one of these. Leaving Capabilities exactly as the OS supplied it
 * (which is zero) is therefore the accurate report, not a placeholder: the
 * driver adds no capability beyond what the panel's mode list already implies.
 * UsageHints is an input and is deliberately left untouched.
 *
 * The target check is not defensive noise -- with a single fixed panel there
 * is exactly one legal target, and a call naming another one means the VidPn
 * topology this driver reported and the one dxgkrnl is acting on have
 * diverged, which is worth counting rather than answering. */
NTSTATUS AgxwUpdateMonitorLinkInfo(
    CONST HANDLE hAdapter,
    DXGKARG_UPDATEMONITORLINKINFO *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || Args == NULL)
        return STATUS_INVALID_PARAMETER;
    (VOID)InterlockedIncrement(&adapter->UpdateMonitorLinkInfoCount);
    if (Args->VideoPresentTargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        (VOID)InterlockedIncrement(
            &adapter->UpdateMonitorLinkInfoRejectCount);
        return STATUS_INVALID_PARAMETER;
    }
    Args->MonitorLinkInfo.Capabilities.Value = 0u;
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AppleDisplayDirectOwnerHdrCapable()) {
        Args->MonitorLinkInfo.Capabilities.WideColorSpace = 1u;
        Args->MonitorLinkInfo.Capabilities.HighColorSpace = 1u;
    }
#endif
    return STATUS_SUCCESS;
}

/* Re-present the primary to DCP after a blt.
 *
 * Under AGXW_DISPLAY_SCANOUT_DIRECT_V3 the panel reads the surface handed to
 * PresentScanout, and for a section-backed primary that surface is
 * driver-owned pages which only receive the primary's bytes at map time and on
 * flip cache-hits (see the FallbackBacked branch in
 * AgxwDisplayGetOrMapSurface).  DWM presents by BLT, which by design never
 * changes the primary address, so dxgkrnl calls DxgkDdiSetVidPnSourceAddress
 * exactly twice -- at mode set -- and never again.  Every executed blt after
 * that lands in memory DCP does not read, and the panel stays frozen on the
 * frame that was current when the surface was first mapped.  Measured across
 * many boots: CDD_PRESENT executed=54..69 of 54..69 with DISPLAY_SCANOUT
 * presents=2/2 and a visibly stale panel.
 *
 * Queueing a flip of the SAME allocation is what closes it: the flip worker
 * calls AgxwDisplayGetOrMapSurface, which hits the surface cache, and the
 * cache-hit path already performs exactly the refresh this needs before
 * re-presenting.  No new scanout mechanism, and the occlusion deferral, the
 * generation bookkeeping and the DCP completion handshake are all the ones
 * already in use. */
NTSTATUS AgxwDisplayQueueFlipForBlt(
    PAGXW_ADAPTER Adapter, HANDLE Allocation,
    PHYSICAL_ADDRESS PrimaryAddress)
{
    PAGXW_DISPLAY_FLIP_SLOT slot;
    AGXW_DISPLAY_ALLOCATION_VIEW view;
    LONG64 generation;

    if (Adapter == NULL || Allocation == NULL)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(
            &Adapter->DisplayScanoutMode, 0, 0) !=
        AGXW_DISPLAY_SCANOUT_DIRECT_V3)
        return STATUS_NOT_SUPPORTED;
    if (InterlockedCompareExchange(&Adapter->DisplayFlipPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_NOT_READY;
    /* A blt-driven re-present is an optimisation of an already-successful
     * present: never fail the present because the queue is momentarily full,
     * the next blt will carry the newer frame anyway. */
    slot = AgxwDisplayReserveFlipSlot(Adapter);
    if (slot == NULL) {
        /* Canonical ownership cannot enqueue an unreferenced allocation or
         * claim publication from a successful CPU write alone. */
        if (Adapter->G17PrimaryWriteContract) return STATUS_DEVICE_BUSY;
        /*
         * "The next blt will carry the newer frame" is true only while blts
         * keep coming.  A desktop goes idle: the LAST blt before it settles is
         * the one that matters, and dropping that one leaves the panel on the
         * previous frame forever with every counter green.  Measured 34 of 59
         * blt-driven flips dropped here.
         *
         * Latch the newest request instead (last writer wins -- an older
         * pending frame is worthless once a newer one exists) and let the flip
         * worker re-queue it as soon as a slot frees.
         */
        (VOID)InterlockedIncrement(&Adapter->DisplayBltFlipNoSlotCount);
        (VOID)InterlockedExchange64(
            &Adapter->DisplayBltFlipPendingAddress, PrimaryAddress.QuadPart);
        (VOID)InterlockedExchangePointer(
            (PVOID volatile *)&Adapter->DisplayBltFlipPendingAllocation,
            Allocation);
        return STATUS_SUCCESS;
    }
    RtlZeroMemory(&view, sizeof(view));
    if (!AgxwReferenceDisplayAllocation(Adapter, Allocation, &view)) {
        AgxwDisplayReleaseFlipSlot(slot);
        (VOID)InterlockedIncrement(&Adapter->DisplayBltFlipRefusedCount);
        return Adapter->G17PrimaryWriteContract ? STATUS_DEVICE_BUSY : STATUS_SUCCESS;
    }
    generation = InterlockedIncrement64(&Adapter->DisplayFlipGeneration);
    if (generation <= 0) {
        (VOID)InterlockedExchange64(&Adapter->DisplayFlipGeneration, 1);
        generation = 1;
    }
    slot->View = view;
    slot->PrimaryAddress = PrimaryAddress;
    slot->Generation = (ULONG64)generation;
    /* Ruling 8: on the unified owner a blt re-present latches no cookie, so
     * its flip slot records no SetAddress flags. Without this it carries
     * those of whichever address set last used the slot index (the release
     * does not clear them), and a stale FlipOnNextVSync latched the blt's
     * address. Other owners keep their blt latching as it is. */
    if (AgxwIsUnifiedOwner(Adapter))
        Adapter->DisplayFlipSlotSetAddressFlags[
            (ULONG)(slot - &Adapter->DisplayFlipSlots[0])] = 0u;
    {
        PAGXW_DISPLAY_MPO_STATE mpo_state =
            AgxwDisplayMpoStateForSlot(Adapter, slot);

        if (mpo_state != NULL)
            RtlZeroMemory(mpo_state, sizeof(*mpo_state));
    }
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&slot->Ready, 1);
    (VOID)InterlockedIncrement(&Adapter->DisplayBltFlipQueuedCount);
    /* Slot publication is service demand, not a scheduler interrupt. */
    AgxwDisplayKickFlipWorker(Adapter);
    return STATUS_SUCCESS;
}

NTSTATUS AgxwCheckMultiPlaneOverlaySupport2(
    const HANDLE hAdapter,
    DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT2 *Check)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    const DXGK_MULTIPLANE_OVERLAY_PLANE_WITH_SOURCE *plane;

    if (adapter == NULL || Check == NULL)
        return STATUS_INVALID_PARAMETER;
    Check->Supported = FALSE;
    RtlZeroMemory(&Check->ReturnInfo, sizeof(Check->ReturnInfo));
    (VOID)InterlockedIncrement(&adapter->MpoCheckCount);
    if (Check->PlaneCount != 1u || Check->pPlanes == NULL) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 1);
        return STATUS_SUCCESS;
    }
    plane = &Check->pPlanes[0];
    if (plane->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID ||
        plane->LayerIndex != 0u) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 3);
        return STATUS_SUCCESS;
    }
    /* As in Support3: only a primary may become the plane. */
    if (InterlockedCompareExchange(&adapter->TunableScanoutPrimaryOnly, 0, 0) != 0 &&
        !AgxwMpoAllocationIsScanoutCompatible(
            adapter, plane->hAllocation, TRUE)) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 7);
        return STATUS_SUCCESS;
    }
    Check->Supported = TRUE;
    (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 0);
    (VOID)InterlockedIncrement(&adapter->MpoCheckSupportedCount);
    return STATUS_SUCCESS;
}

NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay2(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY2 *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    const DXGK_MULTIPLANE_OVERLAY_PLANE2 *plane;
    DXGKARG_SETVIDPNSOURCEADDRESS legacy;

    if (adapter == NULL || Args == NULL)
        return STATUS_INVALID_PARAMETER;
    (VOID)InterlockedIncrement(&adapter->MpoSetAddressCount);
    if (Args->PlaneCount != 1u || Args->pPlanes == NULL)
        return STATUS_INVALID_PARAMETER;
    plane = &Args->pPlanes[0];
    if (!plane->Enabled || plane->hAllocation == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&legacy, sizeof(legacy));
    legacy.VidPnSourceId = Args->VidPnSourceId;
    legacy.PrimaryAddress = plane->AllocationAddress;
    legacy.hAllocation = plane->hAllocation;
    legacy.PrimarySegment = plane->AllocationSegment;
    legacy.Duration = Args->Duration;
    legacy.Flags = Args->Flags;
    return AgxwSetVidPnSourceAddress(hAdapter, &legacy);
}

/* BASE (WDDM 2.1-visible) revision of the MPO pair.
 *
 * This driver reports DXGKDDI_INTERFACE_VERSION 0x6003 and
 * SupportMultiPlaneOverlay = TRUE, but registered only the *2 and *3 DDI
 * revisions -- and MEASURED (0.1.590, live desktop): mpo_check_count stayed 0,
 * meaning NO MPO revision was ever consulted, while every DWM present arrived
 * as a CDD blt (CDD_PRESENT blt=N, FLIP_PRESENT entry=0).  The two slots a
 * 0x6003 DRIVER_INITIALIZATION_DATA exposes below those revisions --
 * DxgkDdiCheckMultiPlaneOverlaySupport and
 * DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay -- were left NULL, so the
 * adapter claimed MPO while every MPO entry point reachable at the reported
 * DDI version was absent.  Registering the base pair removes that
 * contradiction in the direction the cap already points.
 *
 * Policy matches the rev-2/rev-3 wrappers: exactly one full-screen, unrotated,
 * unstretched, opaque RGB plane, translated onto the one scanout mechanism
 * this driver has (the legacy SetVidPnSourceAddress flip queue).  WDDM 2.1
 * has no GetMultiPlaneOverlayCaps, so this Check IS the entire policy gate:
 * anything the DCP retarget path cannot honour is refused here, which
 * degrades to the blt path DWM uses today rather than to a wrong picture.
 * MpoCheckLastReject: 1=shape, 3=wrong source/target, 4=flip-or-rotation,
 * 5=not the full mode / stretched, 6=video-format/stereo/YCbCr/blend. */
NTSTATUS AgxwCheckMultiPlaneOverlaySupport(
    const HANDLE hAdapter,
    DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT *Check)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    const DXGK_CHECK_MULTIPLANE_OVERLAY_SUPPORT_PLANE *plane;
    const DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES *attributes;
    LONG mode_width;
    LONG mode_height;

    if (adapter == NULL || Check == NULL)
        return STATUS_INVALID_PARAMETER;
    Check->Supported = FALSE;
    RtlZeroMemory(&Check->ReturnInfo, sizeof(Check->ReturnInfo));
    (VOID)InterlockedIncrement(&adapter->MpoCheckCount);
    if (AgxwDiagnosticsCountersEnabled(adapter))
        (VOID)InterlockedIncrement(&adapter->MpoCheck21Count);
    /* The old policy gate existed because accepted MPO frames had no typed
     * retirement interrupt.  The base path now carries exact plane state to
     * type-7 VSync, so refusing it here would recreate the caps/DDI
     * contradiction this implementation removes. */
    if (Check->PlaneCount != 1u || Check->pPlanes == NULL) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 1);
        return STATUS_SUCCESS;
    }
    plane = &Check->pPlanes[0];
    if (plane->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 3);
        return STATUS_SUCCESS;
    }
    if (!AgxwMpoAllocationIsScanoutCompatible(
            adapter, plane->hAllocation, FALSE)) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 6);
        return STATUS_SUCCESS;
    }
    /* As in Support3: only a primary may become the plane. */
    if (InterlockedCompareExchange(&adapter->TunableScanoutPrimaryOnly, 0, 0) != 0 &&
        !AgxwMpoAllocationIsScanoutCompatible(
            adapter, plane->hAllocation, TRUE)) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 7);
        return STATUS_SUCCESS;
    }
    attributes = &plane->PlaneAttributes;
    /* DCP retargets which allocation the panel reads; it does not mirror,
     * rotate, scale, deinterlace or blend. */
    if (attributes->Flags.Value != 0u ||
        attributes->Rotation != D3DDDI_ROTATION_IDENTITY) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 4);
        return STATUS_SUCCESS;
    }
    {
        uint32_t active_w = 0u;
        uint32_t active_h = 0u;
        AgxwDisplayGetActiveMode(adapter, &active_w, &active_h);
        mode_width = (LONG)active_w;
        mode_height = (LONG)active_h;
    }
    if (mode_width == 0 || mode_height == 0 ||
        attributes->SrcRect.left != 0 || attributes->SrcRect.top != 0 ||
        attributes->SrcRect.right != mode_width ||
        attributes->SrcRect.bottom != mode_height ||
        attributes->DstRect.left != 0 || attributes->DstRect.top != 0 ||
        attributes->DstRect.right != mode_width ||
        attributes->DstRect.bottom != mode_height ||
        attributes->ClipRect.left != 0 || attributes->ClipRect.top != 0 ||
        attributes->ClipRect.right != mode_width ||
        attributes->ClipRect.bottom != mode_height) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 5);
        return STATUS_SUCCESS;
    }
    if (attributes->VideoFrameFormat !=
            DXGK_MULTIPLANE_OVERLAY_VIDEO_FRAME_FORMAT_PROGRESSIVE ||
        attributes->YCbCrFlags.Value != 0u ||
        attributes->StereoFormat !=
            DXGK_MULTIPLANE_OVERLAY_STEREO_FORMAT_MONO ||
        attributes->StereoFlipMode !=
            DXGK_MULTIPLANE_OVERLAY_STEREO_FLIP_NONE ||
        attributes->Blend.Value != 0u) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 6);
        return STATUS_SUCCESS;
    }
    Check->Supported = TRUE;
    (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 0);
    (VOID)InterlockedIncrement(&adapter->MpoCheckSupportedCount);
    return STATUS_SUCCESS;
}

NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    const DXGK_MULTIPLANE_OVERLAY_PLANE *plane;
    DXGKARG_SETVIDPNSOURCEADDRESS legacy;
    AGXW_DISPLAY_MPO_STATE mpo_state;

    if (adapter == NULL || Args == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Args->PlaneCount == 0u)
        return STATUS_SUCCESS;
    (VOID)InterlockedIncrement(&adapter->MpoSetAddressCount);
    if (AgxwDiagnosticsCountersEnabled(adapter))
        (VOID)InterlockedIncrement(&adapter->MpoSetAddress21Count);
    if (Args->PlaneCount != 1u || Args->pPlanes == NULL)
        return STATUS_INVALID_PARAMETER;
    plane = &Args->pPlanes[0];
    RtlZeroMemory(&mpo_state, sizeof(mpo_state));
    mpo_state.Kind = AGXW_DISPLAY_MPO_BASE;
    mpo_state.Enabled = plane->Enabled;
    mpo_state.BaseAttributes = plane->PlaneAttributes;
    if (!plane->Enabled) {
        return AgxwDisplayQueueMpoPlaneDisable(adapter, &mpo_state);
    }
    if (plane->hAllocation == NULL)
        return STATUS_INVALID_PARAMETER;
    /* Same translation as the *2 wrapper: an MPO plane names an allocation
     * and the address the panel should read, which is exactly the legacy
     * DDI's contract, so every fix to the flip queue, occlusion deferral and
     * DCP handshake applies to this entry point automatically. */
    RtlZeroMemory(&legacy, sizeof(legacy));
    legacy.VidPnSourceId = Args->VidPnSourceId;
    legacy.PrimaryAddress = plane->AllocationAddress;
    legacy.hAllocation = plane->hAllocation;
    legacy.PrimarySegment = plane->AllocationSegment;
    legacy.Duration = Args->Duration;
    legacy.Flags = Args->Flags;
    return AgxwSetVidPnSourceAddressInternal(
        adapter, &legacy, &mpo_state);
}

static NTSTATUS AgxwSetVidPnSourceAddressInternal(
    PAGXW_ADAPTER adapter,
    const DXGKARG_SETVIDPNSOURCEADDRESS *Args,
    const AGXW_DISPLAY_MPO_STATE *MpoState)
{
    PAGXW_DISPLAY_FLIP_SLOT slot;
    PAGXW_DISPLAY_MPO_STATE slot_mpo_state;
    AGXW_DISPLAY_ALLOCATION_VIEW view;
    LONG64 generation;

    if (adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    AgxwTraceSetAddressEntry(adapter, Args);
    if (Args == NULL)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_NULL_ARGS);
    if (Args->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_SOURCE);
#if !AGXW_FLIP_DROPS_ENABLED
    /* a254ea6f's form: NULL refused, and before the flag test. */
    if (Args->hAllocation == NULL)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER,
            AGXW_SET_ADDRESS_NULL_ALLOCATION);
#endif
    if ((Args->Flags.Value & ~AGXW_DISPLAY_FLIP_FLAG_MASK) != 0u)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_FLAGS);
    if (Args->Flags.FlipImmediate && Args->Flags.FlipOnNextVSync)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_FLIP_MODE);
    if (Args->DriverPrivateDataSize != 0u ||
        Args->pDriverPrivateData != NULL)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_PRIVATE_DATA);
    if (adapter->DxgkInterface.DxgkCbQueueDpc == NULL)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_NO_DPC);
#if AGXW_FLIP_DROPS_ENABLED
    /* 178-flips: from here a refusal would be of a state the driver made
     * itself, or (NULL hAllocation) of a legal input: each is a drop,
     * success with its case as the trace's detail (AgxwDisplayFlipDrop).
     * The NULL test follows the parameter tests above, so an invalid flag
     * on a NULL call is still refused for the flag. DXGKARG_SETVIDPNSOURCE-
     * ADDRESS: hAllocation "If non-NULL, a handle that the display miniport
     * driver assigned to the allocation"; the driver then "must reprogram
     * graphics hardware according to the specific private properties of the
     * allocation". With NULL there is nothing to reprogram: the panel keeps
     * what it scans and nothing is latched. */
    if (Args->hAllocation == NULL) {
        (VOID)AgxwDisplayFlipDrop(
            adapter, AGXW_SET_ADDRESS_NULL_ALLOCATION,
            Args->Flags.Value | AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS,
            Args->PrimaryAddress.QuadPart, MpoState);
        return AgxwTraceSetAddressResult(
            adapter, STATUS_SUCCESS, AGXW_SET_ADDRESS_NULL_ALLOCATION);
    }
    if (!adapter->DisplayStarted) {
        (VOID)AgxwDisplayFlipDrop(
            adapter, AGXW_SET_ADDRESS_DISPLAY_STOPPED,
            Args->Flags.Value | AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS,
            Args->PrimaryAddress.QuadPart, MpoState);
        return AgxwTraceSetAddressResult(
            adapter, STATUS_SUCCESS, AGXW_SET_ADDRESS_DISPLAY_STOPPED);
    }
    if (!AgxwDisplayPublicationEnter(adapter)) {
        (VOID)AgxwDisplayFlipDrop(
            adapter, AGXW_SET_ADDRESS_PUBLICATION_CLOSED,
            Args->Flags.Value | AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS,
            Args->PrimaryAddress.QuadPart, MpoState);
        return AgxwTraceSetAddressResult(
            adapter, STATUS_SUCCESS, AGXW_SET_ADDRESS_PUBLICATION_CLOSED);
    }
    (VOID)InterlockedExchange(
        &adapter->SetAddressTrace.SetAddressPublicationEntered, 1);
    if (InterlockedCompareExchange(
            &adapter->DisplayFlipPoisoned, 0, 0) != 0) {
        (VOID)InterlockedExchange(
            &adapter->SetAddressTrace.SetAddressPoisoned, 1);
        AgxwDisplayPublicationLeave(adapter);
        (VOID)AgxwDisplayFlipDrop(
            adapter, AGXW_SET_ADDRESS_POISONED,
            Args->Flags.Value | AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS,
            Args->PrimaryAddress.QuadPart, MpoState);
        return AgxwTraceSetAddressResult(
            adapter, STATUS_SUCCESS, AGXW_SET_ADDRESS_POISONED);
    }
    slot = AgxwDisplayReserveFlipSlot(adapter);
    if (slot == NULL) {
        AgxwDisplayPublicationLeave(adapter);
        (VOID)AgxwDisplayFlipDrop(
            adapter, AGXW_SET_ADDRESS_NO_SLOT,
            Args->Flags.Value | AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS,
            Args->PrimaryAddress.QuadPart, MpoState);
        return AgxwTraceSetAddressResult(
            adapter, STATUS_SUCCESS, AGXW_SET_ADDRESS_NO_SLOT);
    }
#else
    /* a254ea6f's form: the driver's own states are refusals. */
    if (!adapter->DisplayStarted)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_DISPLAY_STOPPED);
    if (!AgxwDisplayPublicationEnter(adapter)) {
        return AgxwTraceSetAddressResult(
            adapter, STATUS_DEVICE_NOT_READY,
            AGXW_SET_ADDRESS_PUBLICATION_CLOSED);
    }
    (VOID)InterlockedExchange(
        &adapter->SetAddressTrace.SetAddressPublicationEntered, 1);
    if (InterlockedCompareExchange(
            &adapter->DisplayFlipPoisoned, 0, 0) != 0) {
        (VOID)InterlockedExchange(
            &adapter->SetAddressTrace.SetAddressPoisoned, 1);
        AgxwDisplayPublicationLeave(adapter);
        return AgxwTraceSetAddressResult(
            adapter, STATUS_DEVICE_NOT_READY, AGXW_SET_ADDRESS_POISONED);
    }
    slot = AgxwDisplayReserveFlipSlot(adapter);
    if (slot == NULL) {
        AgxwDisplayPublicationLeave(adapter);
        return AgxwTraceSetAddressResult(
            adapter, STATUS_DEVICE_BUSY, AGXW_SET_ADDRESS_NO_SLOT);
    }
#endif
    if (!AgxwReferenceDisplayAllocation(
            adapter, Args->hAllocation, &view)) {
        AgxwDisplayReleaseFlipSlot(slot);
        AgxwDisplayPublicationLeave(adapter);
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_ALLOCATION);
    }
    (VOID)InterlockedExchange(
        &adapter->SetAddressTrace.SetAddressAllocationReferenced, 1);
    AgxwTraceSetAddressAllocationView(adapter, &view);
    /* Capture the primary here too, not only on the present and completion
     * paths.  dxgkrnl programs the source address even for a desktop that
     * never presents, so for the case the vsync resync was written to rescue
     * -- source visible, DxgkDdiPresent never entered -- this is the only
     * capture that ever runs.  AgxwDisplayQueueFlipForBlt re-references the
     * handle before use, so a handle that has since been destroyed is
     * refused rather than dereferenced. */
    (VOID)InterlockedExchangePointer(
        (PVOID volatile *)&adapter->DisplayResyncAllocation,
        Args->hAllocation);
    (VOID)InterlockedExchange64(
        &adapter->DisplayResyncAddress, Args->PrimaryAddress.QuadPart);
    generation = InterlockedIncrement64(&adapter->DisplayFlipGeneration);
    if (generation <= 0) {
        (VOID)InterlockedExchange64(
            &adapter->DisplayFlipGeneration, 1);
        generation = 1;
    }
    slot->View = view;
    adapter->DisplayFlipSlotSetAddressFlags[
        (ULONG)(slot - &adapter->DisplayFlipSlots[0])] =
        Args->Flags.Value | AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS;
    slot->PrimaryAddress = Args->PrimaryAddress;
    slot->Generation = (ULONG64)generation;
    slot_mpo_state = AgxwDisplayMpoStateForSlot(adapter, slot);
    if (slot_mpo_state != NULL) {
        if (MpoState != NULL)
            *slot_mpo_state = *MpoState;
        else
            RtlZeroMemory(slot_mpo_state, sizeof(*slot_mpo_state));
    }
    AgxwDisplayRecordScanoutEvent(
        adapter, AGXW_SCANOUT_EVENT_QUEUED, (ULONG64)generation,
        view.Allocation, Args->PrimaryAddress, 0u,
        AGXW_DISPLAY_REFERENCE_APERTURE);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&slot->Ready, 1);
    {
        LONG64 publishQpc = KeQueryPerformanceCounter(NULL).QuadPart;
        LONG64 previousPublishQpc;

        /* dxgkrnl was told the previous flip retired -> it asked for the next
         * one.  This is DWM/dxgkrnl/app turnaround, entirely outside the
         * driver, and it closes the round trip. */
        AgxwDisplayAccountWait(
            &adapter->PresentStageTurnaroundTicks,
            &adapter->PresentStageTurnaroundCount,
            &adapter->PresentStageTurnaroundMaxTicks,
            InterlockedExchange64(&adapter->PresentArmNotifyQpc, 0),
            publishQpc);
        previousPublishQpc = InterlockedExchange64(
            &adapter->PresentArmQueueQpc, publishQpc);
        AgxwDisplayAccountWait(
            &adapter->PresentRoundTripTicks,
            &adapter->PresentRoundTripCount,
            &adapter->PresentRoundTripMaxTicks,
            previousPublishQpc, publishQpc);
    }
    (VOID)InterlockedExchange64(
        &adapter->DisplaySetAddressAcceptedGeneration, generation);
    /* Slot publication is service demand, not a scheduler interrupt. */
    AgxwDisplayKickFlipWorker(adapter);
    AgxwDisplayPublicationLeave(adapter);
    return AgxwTraceSetAddressResult(
        adapter, STATUS_SUCCESS, AGXW_SET_ADDRESS_ACCEPTED);
}

NTSTATUS AgxwSetVidPnSourceAddress(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEADDRESS *Args)
{
    return AgxwSetVidPnSourceAddressInternal(
        (PAGXW_ADAPTER)hAdapter, Args, NULL);
}
