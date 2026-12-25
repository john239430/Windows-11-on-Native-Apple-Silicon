/* SPDX-License-Identifier: MIT */
#include "AppleAgxWddmMemoryInternal.h"

/* Accumulate (never overwrite) the ENTRY refusal reasons: several can be true
 * at once, and a last-wins latch would hide the first and most explanatory. */
static VOID AgxwNoteCreateAllocationEntryReason(
    PAGXW_ADAPTER Adapter, uint32_t Reason)
{
    LONG seen;
    LONG want;

    if (Adapter == NULL || Reason == 0u)
        return;
    do {
        seen = InterlockedCompareExchange(
            &Adapter->CreateAllocationEntryReason, 0, 0);
        want = seen | (LONG)Reason;
        if (want == seen)
            return;
    } while (InterlockedCompareExchange(
                 &Adapter->CreateAllocationEntryReason, want, seen) != seen);
}

static BOOLEAN AgxwMemoryAdapterReady(const PAGXW_ADAPTER Adapter)
{
    /* A successful CreateAllocation invites VidMm to call BuildPagingBuffer.
     * Caps-probe mode intentionally has no UAT or firmware, so succeeding in
     * that mode would turn a diagnostic adapter into a DMA-capable lie. */
    /* G17 render: aperture only, no AGBP (agxw_allocation_plan_restrict_
     * aperture, AgxwG17InitializeAllocationState). */
    return Adapter != NULL && !Adapter->Stopping && Adapter->Started &&
           Adapter->HardwarePrepared &&
           Adapter->FirmwareBooted && Adapter->Uat != NULL &&
           (InterlockedCompareExchange(
                &Adapter->BackingPoolReady, 0, 0) != 0 ||
            AgxwUsesAgx3Backend(Adapter) ||
            (Adapter->G17PrimaryWriteContract && Adapter->G17PrimaryPool != NULL));
}

BOOLEAN AgxwAllocationValid(const AGXW_ALLOCATION *Allocation,
                                    const PAGXW_ADAPTER Adapter)
{
    return Allocation != NULL && Allocation->Magic == AGXW_ALLOCATION_MAGIC &&
           Allocation->Adapter == Adapter;
}

/* These allocation-owned native pages are the authoritative storage domain.
 * VidMm's source PFNs remain bound for residency/accounting and CPU visibility,
 * but they must never be gathered back over completed GPU content. */
BOOLEAN AgxwAllocationOwnsCanonicalBacking(
    const AGXW_ALLOCATION *Allocation)
{
    return Allocation != NULL &&
           (Allocation->DirectScanout || Allocation->ScanoutDonor);
}

/* T6000/G13 v6 Honeykrisp sends no GPU write set for non-primary memory: the
 * attachment hints are AGX3/G18G-only and the v6 primary-write set is kept
 * for primaries only. So no G13 shadow page is ever marked gpu_dirty, and the
 * next submit's read-set sync gathered VidMm's 4 KiB pages over completed GPU
 * output. A GPU-only allocation has no CPU writer (no Lock), so after the
 * bind-time gather its native shadow holds the authoritative bytes. Without
 * this, shared DComp/XAML surfaces that spilled to the aperture reverted to
 * old contents (an atlas icon slot showing old "User" text, black boxes,
 * missing card headers). Kept separate from gpu_dirty: a dirty page refuses
 * unbind, and this state must not. */
BOOLEAN AgxwAllocationShadowGpuAuthoritative(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    const struct ntasi_agx_bo_shadow_page *Page)
{
    return Adapter != NULL && Allocation != NULL && Page != NULL &&
           AgxwHardwareProfile(Adapter)->id == AGXW_PROFILE_T6000_G13 &&
           Allocation->Plan.cpu_visible == 0u &&
           !AgxwAllocationShadowNeedsSourceCoherency(Allocation) &&
           Allocation->Plan.primary == 0u &&
           !AgxwAllocationOwnsCanonicalBacking(Allocation) &&
           Page->bound != 0u &&
           Page->source_count == NTASI_AGX_BO_SHADOW_MAX_SUBPAGES &&
           Page->cpu_authoritative == 0u;
}

/* A GPU-authoritative shadow may be written back only while VidMm still maps
 * the exact source PFNs to this allocation; a recycled PFN must never be
 * written (0x133). DeviceLock is held. */
BOOLEAN AgxwAllocationShadowCanPublishLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    PAGXW_ALLOCATION_FALLBACK_RECORD Record)
{
    return Record != NULL && Record->Allocation == Allocation &&
           Record->Alias.Mdl != NULL &&
           AgxwAllocationShadowGpuAuthoritative(
               Adapter, Allocation, &Record->Page) &&
           AgxwAllocationSourcePagesMapped(
               Adapter, Allocation, Record->Page.source_pa) &&
           AgxwMemorySourceAliasMatches(
               &Record->Alias, Record->Page.source_pa);
}

static BOOLEAN AgxwResourceValid(const AGXW_RESOURCE *Resource,
                                  const PAGXW_ADAPTER Adapter)
{
    return Resource != NULL && Resource->Magic == AGXW_RESOURCE_MAGIC &&
           Resource->Adapter == Adapter;
}

VOID AgxwMemoryLock(PAGXW_ADAPTER Adapter)
{
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
}

VOID AgxwMemoryUnlock(PAGXW_ADAPTER Adapter)
{
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
}

AGXW_ALLOCATION *AgxwAllocationFromDriverHandle(
    HANDLE AllocationHandle, PAGXW_ADAPTER Adapter)
{
    AGXW_ALLOCATION *allocation = (AGXW_ALLOCATION *)AllocationHandle;
    AGXW_OPEN_ALLOCATION *open =
        (AGXW_OPEN_ALLOCATION *)AllocationHandle;

    if (AgxwAllocationValid(allocation, Adapter)) {
        return allocation;
    }
    if (open != NULL && open->Magic == AGXW_OPEN_ALLOCATION_MAGIC &&
        open->Adapter == Adapter &&
        AgxwAllocationValid(open->Allocation, Adapter)) {
        return open->Allocation;
    }
    return NULL;
}

/* Part 8 (point 2(a)): the allocation a ledger entry names, only while it is
 * the allocation the entry was made for: the handle resolves and the stamp
 * recorded at MAP is that allocation's CreateGeneration. The handle alone
 * never matches again (a recycled address gives a new allocation an old
 * handle). DeviceLock held. */
AGXW_ALLOCATION *AgxwAllocationOfMapping(
    const AGXW_APERTURE_MAPPING *Mapping, PAGXW_ADAPTER Adapter)
{
    AGXW_ALLOCATION *allocation =
        AgxwAllocationFromDriverHandle(Mapping->Allocation, Adapter);

    if (allocation == NULL || Mapping->AllocationStamp == 0u ||
        Mapping->AllocationStamp != allocation->CreateGeneration)
        return NULL;
    return allocation;
}

_Use_decl_annotations_
uint64_t AgxwAllocationStampLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation)
{
    const AGXW_ALLOCATION *allocation =
        Allocation != NULL ? AgxwAllocationFromDriverHandle(Allocation, Adapter) : NULL;

    return allocation != NULL ? allocation->CreateGeneration : 0u;
}

/* Part 8 (the delta reader's M2): the allocation a driver handle resolves
 * to, an open-allocation handle's allocation or the allocation itself. It
 * reads through the handle (AgxwAllocationFromDriverHandle), so it is asked
 * only of a handle its caller has just validated live: the MAP's own, which
 * records the answer (AGXW_APERTURE_MAPPING.ResolvedAllocation) so that no
 * later lookup reads the handle, whose open node CloseAllocation frees
 * while the allocation lives on. DeviceLock held. */
_Use_decl_annotations_
HANDLE AgxwAllocationResolveLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation)
{
    return Allocation != NULL ? (HANDLE)AgxwAllocationFromDriverHandle(Allocation, Adapter) : NULL;
}

/* Part 8 (the coordinator's P2 addition): the stamp of the live allocation
 * whose handle value is Allocation, found in the adapter's own allocation
 * list (every allocation from CreateAllocation until its retire, deferred
 * destroys included), comparing values and reading only live list nodes:
 * the handle itself is never read through, so a destroyed allocation's
 * freed handle gives 0. An open-allocation handle is not in the list and
 * gives 0 too: a ledger entry is looked up by the allocation its MAP's
 * handle resolved to (M2, ResolvedAllocation), never by an open handle.
 * DeviceLock held. */
_Use_decl_annotations_
uint64_t AgxwAllocationStampByLookupLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation)
{
    const AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || Allocation == NULL)
        return 0u;
    for (allocation = Adapter->AllocationList; allocation != NULL; allocation = allocation->Next) {
        if ((HANDLE)allocation == Allocation)
            return allocation->CreateGeneration;
    }
    return 0u;
}

/* Part 8 (the coordinator's ruling on DestroyPending): whether the live
 * allocation whose handle value is Allocation and whose CreateGeneration is
 * Stamp has been destroyed by Windows with its destroy deferred (a flip slot
 * or an open count still holds it, so it stays in the list until its
 * retire). Found in the live allocation list by value; DestroyPending is
 * read from that live object, never through the handle; the stamp keeps a
 * recycled address from being taken for it. DeviceLock held. */
_Use_decl_annotations_
BOOLEAN AgxwAllocationDestroyPendingByLookupLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation, uint64_t Stamp)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || Allocation == NULL || Stamp == 0u)
        return FALSE;
    for (allocation = Adapter->AllocationList; allocation != NULL; allocation = allocation->Next) {
        if ((HANDLE)allocation == Allocation)
            return allocation->CreateGeneration == Stamp &&
                           InterlockedCompareExchange(&allocation->DestroyPending, 0, 0) != 0
                       ? TRUE
                       : FALSE;
    }
    return FALSE;
}

PAGXW_KERNEL_ALLOCATION AgxwMemoryShadowBackingAt(
    AGXW_ALLOCATION *Allocation, SIZE_T PageIndex)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD record;

    if (Allocation == NULL || Allocation->Adapter == NULL ||
        Allocation->FallbackRecords == NULL ||
        PageIndex >= Allocation->ShadowPageCount)
        return NULL;
    record = &Allocation->FallbackRecords[PageIndex];
    return record->State == 2u &&
                   record->BackingOwnership == AGXW_SHADOW_BACKING_LIVE &&
                   record->Allocation == Allocation &&
                   record->PageIndex == PageIndex
               ? &record->Backing
               : NULL;
}

/* Latch the page index and call site of the most recent alias-map NULL on
 * the CDD path.  Last-wins on purpose (same rationale as the flip-reject
 * latch): a first-failure latch would pin a boot-time one-off and hide the
 * one refusing every frame. */
VOID AgxwCddNoteAliasMapFail(
    PAGXW_ADAPTER Adapter, SIZE_T PageIndex, ULONG Site)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->CddAliasMapFailPage,
        PageIndex > (SIZE_T)MAXLONG ? -1 : (LONG)PageIndex);
    (VOID)InterlockedExchange(
        &Adapter->CddAliasMapFailSite, (LONG)Site);
}

PAGXW_ALLOCATION_FALLBACK_RECORD AgxwMemoryFallbackAtLocked(
    AGXW_ALLOCATION *Allocation, SIZE_T PageIndex)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD record;

    if (Allocation == NULL || Allocation->Adapter == NULL ||
        Allocation->FallbackRecords == NULL ||
        PageIndex >= Allocation->ShadowPageCount)
        return NULL;
    record = &Allocation->FallbackRecords[PageIndex];
    return record->State == 2u &&
                   record->BackingOwnership == AGXW_SHADOW_BACKING_LIVE &&
                   record->Allocation == Allocation &&
                   record->PageIndex == PageIndex
               ? record
               : NULL;
}

_Use_decl_annotations_
NTSTATUS AgxwBeginAllocationShadowCopyEpochLocked(
    PAGXW_ADAPTER Adapter, uint64_t *EpochOut)
{
    AGXW_ALLOCATION *allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD reserve_records;
    uint64_t epoch;
    uint8_t reset_page_epochs;
    ULONG reserve_index;

    if (EpochOut != NULL)
        *EpochOut = 0u;
    if (Adapter == NULL || EpochOut == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Adapter->AllocationShadowActiveCopyEpoch != 0u) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    epoch = agxw_shadow_copy_epoch_advance(
        (uint64_t)InterlockedCompareExchange64(
            &Adapter->AllocationShadowCopyEpochs, 0, 0),
        &reset_page_epochs);
    if (epoch == 0u)
        return STATUS_INTEGER_OVERFLOW;
    if (reset_page_epochs != 0u) {
        /* Epoch zero is never active.  On the theoretical 2^64-submit wrap,
         * clear every allocation-owned and transaction-reserve stamp before
         * epoch one can compare equal to an ancient live record. */
        for (allocation = Adapter->AllocationList;
             allocation != NULL; allocation = allocation->Next) {
            SIZE_T page_index;

            for (page_index = 0u;
                 allocation->FallbackRecords != NULL &&
                 page_index < allocation->ShadowPageCount;
                 page_index++) {
                allocation->FallbackRecords[page_index]
                    .LastCopyInSyncEpoch = 0u;
            }
        }
        reserve_records = (PAGXW_ALLOCATION_FALLBACK_RECORD)
            Adapter->AllocationFallbackRecords;
        for (reserve_index = 0u;
             reserve_records != NULL &&
             reserve_index < Adapter->AllocationFallbackRecordCapacity;
             reserve_index++) {
            reserve_records[reserve_index].LastCopyInSyncEpoch = 0u;
        }
    }
    (VOID)InterlockedExchange64(
        &Adapter->AllocationShadowCopyEpochs, (LONG64)epoch);
    Adapter->AllocationShadowActiveCopyEpoch = epoch;
    *EpochOut = epoch;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwEndAllocationShadowCopyEpochLocked(
    PAGXW_ADAPTER Adapter, uint64_t Epoch)
{
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (Epoch == 0u || Adapter->AllocationShadowActiveCopyEpoch != Epoch)
        status = STATUS_INVALID_DEVICE_STATE;
    if (Adapter->ShadowCopyInQueueCount != 0u) {
        if (NT_SUCCESS(status))
            status = AgxwFlushShadowCopyInQueueLocked(Adapter);
        else
            AgxwDiscardShadowCopyInQueueLocked(Adapter);
    }
    /* Never let an internal mismatch leave standalone display/paging callers
     * inheriting a stale submit epoch. The submit still fails closed. */
    Adapter->AllocationShadowActiveCopyEpoch = 0u;
    return status;
}

/* -------------------------------------------------------------------------
 * Scanout-donor adoption (AGXW_ALLOC_SCANOUT_DONOR / AGXW_ALLOC_ADOPT_EXISTING,
 * agxw_contract.h).  Every helper below requires DeviceLock; the latch pairs a
 * Honeykrisp donor BO with the runtime primary the same process creates
 * immediately afterwards, because dxgkrnl refuses every cross-device import of
 * one into the other (measured: tagged local import 242/242 E_INVALIDARG,
 * ShareObjects on a bare allocation 0xc000000d).
 * ------------------------------------------------------------------------- */

#if AGXW_ENABLE_SCANOUT_ADOPTION
static PAGXW_ADOPT_DONOR_LATCH AgxwAdoptLatchFindLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessId)
{
    ULONG index;

    for (index = 0u; index < AGXW_ADOPT_LATCH_SLOTS; index++) {
        if (Adapter->AdoptDonorLatch[index].ProcessId == ProcessId)
            return &Adapter->AdoptDonorLatch[index];
    }
    return NULL;
}

static VOID AgxwAdoptLatchDonorLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Donor)
{
    /* PsGetCurrentProcessId, NOT PsGetCurrentProcess: the latter is a
     * wdm.h macro for IoGetCurrentProcess, an import this kernel does not
     * export, and one unresolvable import fails the whole driver load
     * (measured 0xC000026C; same class as KeQuerySystemTimePrecise). */
    HANDLE process_id = PsGetCurrentProcessId();
    PAGXW_ADOPT_DONOR_LATCH slot =
        AgxwAdoptLatchFindLocked(Adapter, process_id);
    ULONG index;

    if (slot == NULL)
        slot = AgxwAdoptLatchFindLocked(Adapter, NULL);
    if (slot == NULL) {
        /* Every slot belongs to another process: evict the stalest pending
         * donor.  Counted; the evicted process's adoption then fails closed
         * with AGXW_ADOPT_FAIL_NO_LATCH rather than pairing wrongly. */
        slot = &Adapter->AdoptDonorLatch[0];
        for (index = 1u; index < AGXW_ADOPT_LATCH_SLOTS; index++) {
            if (Adapter->AdoptDonorLatch[index].DonorGeneration <
                slot->DonorGeneration)
                slot = &Adapter->AdoptDonorLatch[index];
        }
        (VOID)InterlockedIncrement(&Adapter->AdoptDonorLatchOverwrites);
    } else if (slot->Allocation != NULL) {
        /* A pending donor this process never adopted: DWM abandoning a
         * swapchain buffer mid-create.  Replace it and say so. */
        (VOID)InterlockedIncrement(&Adapter->AdoptDonorLatchOverwrites);
    }
    slot->ProcessId = process_id;
    slot->Allocation = Donor;
    slot->DonorGeneration = Donor->CreateGeneration;
    slot->Size = Donor->Plan.allocation_size;
    (VOID)InterlockedIncrement(&Adapter->AdoptDonorLatchCount);
}

static AGXW_ALLOCATION *AgxwAdoptConsumeLatchLocked(
    PAGXW_ADAPTER Adapter, uint64_t AdopterSize, ULONG *FailureReason)
{
    PAGXW_ADOPT_DONOR_LATCH slot = AgxwAdoptLatchFindLocked(
        Adapter, PsGetCurrentProcessId());
    AGXW_ALLOCATION *donor;
    ULONG64 latched_generation;
    uint64_t latched_size;

    *FailureReason = AGXW_ADOPT_FAIL_NONE;
    if (slot == NULL || slot->Allocation == NULL) {
        *FailureReason = AGXW_ADOPT_FAIL_NO_LATCH;
        return NULL;
    }
    donor = (AGXW_ALLOCATION *)slot->Allocation;
    latched_generation = slot->DonorGeneration;
    latched_size = slot->Size;
    /* One-shot: every outcome retires the latch, so a failed adoption can
     * never silently pair a LATER primary with a stale donor. */
    slot->ProcessId = NULL;
    slot->Allocation = NULL;
    slot->DonorGeneration = 0u;
    slot->Size = 0u;
    if (!AgxwAllocationValid(donor, Adapter) ||
        donor->CreateGeneration != latched_generation ||
        !donor->ScanoutDonor) {
        *FailureReason = AGXW_ADOPT_FAIL_DONOR_GONE;
        return NULL;
    }
    if (donor->Plan.allocation_size != AdopterSize ||
        latched_size != AdopterSize) {
        *FailureReason = AGXW_ADOPT_FAIL_SIZE_MISMATCH;
        return NULL;
    }
    if (donor->ContentAdopter != NULL || donor->AdoptSevered) {
        *FailureReason = AGXW_ADOPT_FAIL_DONOR_BUSY;
        return NULL;
    }
    /* Re-prove the donor policy the contract validator admitted at its own
     * create; a plan that drifted is a bug, not a fallback. */
    if (donor->Plan.primary != 0u || donor->Plan.vm_private != 0u ||
        donor->Plan.shareable == 0u || donor->Plan.cached != 0u ||
        donor->Plan.cpu_visible == 0u || donor->ContentDonor != NULL) {
        *FailureReason = AGXW_ADOPT_FAIL_DONOR_POLICY;
        return NULL;
    }
    return donor;
}

static VOID AgxwAdoptLatchDropAllocationLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation)
{
    ULONG index;

    for (index = 0u; index < AGXW_ADOPT_LATCH_SLOTS; index++) {
        PAGXW_ADOPT_DONOR_LATCH slot = &Adapter->AdoptDonorLatch[index];

        if (slot->Allocation == (PVOID)Allocation) {
            slot->ProcessId = NULL;
            slot->Allocation = NULL;
            slot->DonorGeneration = 0u;
            slot->Size = 0u;
        }
    }
}

/* Called at the point of no return in DestroyAllocation, after every busy
 * check has passed.  A donor dying before its adopter (out-of-order process
 * teardown) severs the link so the adopter's later display references fail
 * closed; the common order (adopter first, enforced by the UMD's destroy
 * sequence) simply unlinks. */
static VOID AgxwAdoptUnlinkForDestroyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation)
{
    if (Allocation->ContentAdopter != NULL) {
        AGXW_ALLOCATION *adopter = Allocation->ContentAdopter;

        if (AgxwAllocationValid(adopter, Adapter) &&
            adopter->ContentDonor == Allocation) {
            adopter->ContentDonor = NULL;
            adopter->AdoptSevered = TRUE;
        }
        Allocation->ContentAdopter = NULL;
        (VOID)InterlockedIncrement(&Adapter->AdoptSeveredCount);
        (VOID)InterlockedDecrement(&Adapter->AdoptActiveCount);
    }
    if (Allocation->ContentDonor != NULL) {
        AGXW_ALLOCATION *donor = Allocation->ContentDonor;

        if (AgxwAllocationValid(donor, Adapter) &&
            donor->ContentAdopter == Allocation) {
            donor->ContentAdopter = NULL;
        }
        Allocation->ContentDonor = NULL;
        (VOID)InterlockedDecrement(&Adapter->AdoptActiveCount);
    }
    AgxwAdoptLatchDropAllocationLocked(Adapter, Allocation);
}

/* A CDD present naming an adopted primary reads or writes that primary's OWN
 * pages, which adoption made invisible to the panel.  Nothing in the DWM
 * composition path does this (DWM flips adopted primaries and renders through
 * Honeykrisp), so the count exists to make any future misrender diagnosable
 * in one boot rather than to change behaviour. */
VOID AgxwAdoptNoteCddTouchLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation)
{
    if (Allocation != NULL &&
        (Allocation->ContentDonor != NULL || Allocation->AdoptSevered))
        (VOID)InterlockedIncrement(&Adapter->AdoptCddTouchCount);
}

/* Latch the physical pages just handed to the display transport so the
 * diagnostics query can read the panel-source bytes on demand.  Up to
 * AGXW_DIAG_SCANOUT_SAMPLE_MAX native pages, spread evenly. */
static VOID AgxwDiagLatchScanoutSampleLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_DISPLAY_PHYSICAL_REFERENCE *References,
    SIZE_T ReferenceCount, uint8_t Cached, BOOLEAN Adopted)
{
    SIZE_T step;
    SIZE_T phase;
    SIZE_T taken = 0u;
    SIZE_T index;

    if (References == NULL || ReferenceCount == 0u)
        return;
    step = (ReferenceCount + AGXW_DIAG_SCANOUT_SAMPLE_MAX - 1u) /
           AGXW_DIAG_SCANOUT_SAMPLE_MAX;
    if (step == 0u)
        step = 1u;
    /* Rotate the phase by generation: slot 0 starts at page 0, then 1, then
     * 2 ... so `step` consecutive latches together cover every reference.  A
     * fixed phase re-reads the same 1% of the primary forever, which is how
     * a sparse-but-present desktop reads back as a flat 0x00. */
    phase = (SIZE_T)((ULONG)InterlockedCompareExchange(
                &Adapter->DiagScanoutSampleGeneration, 0, 0)) % step;
    for (index = phase;
         index < ReferenceCount && taken < AGXW_DIAG_SCANOUT_SAMPLE_MAX;
         index += step) {
        Adapter->DiagScanoutSamplePhysical[taken++] =
            References[index].PhysicalAddress;
    }
    (VOID)InterlockedExchange(
        &Adapter->DiagScanoutSampleCount, (LONG)taken);
    (VOID)InterlockedExchange(
        &Adapter->DiagScanoutSampleCached, Cached != 0u ? 1 : 0);
    (VOID)InterlockedExchange(
        &Adapter->DiagScanoutSampleAdopted, Adopted ? 1 : 0);
    (VOID)InterlockedIncrement(&Adapter->DiagScanoutSampleGeneration);

    /* Retain EVERY reference, not a sample of them, so the diagnostics query
     * can OR the whole primary on demand.  NonPagedPoolNx is legal at this
     * IRQL; on failure the wide probe simply reports no pages and the 64-slot
     * sample above still stands. */
    if ((LONG)ReferenceCount >
        InterlockedCompareExchange(&Adapter->DiagScanoutFullCapacity, 0, 0)) {
        PVOID grown = ExAllocatePool2(
            POOL_FLAG_NON_PAGED, ReferenceCount * sizeof(uint64_t),
            AGXW_ALLOCATION_ALIAS_MAPPING_TAG);

        if (grown != NULL) {
            PVOID stale = Adapter->DiagScanoutFullPages;

            (VOID)InterlockedExchange(&Adapter->DiagScanoutFullCount, 0);
            Adapter->DiagScanoutFullPages = grown;
            (VOID)InterlockedExchange(&Adapter->DiagScanoutFullCapacity,
                                      (LONG)ReferenceCount);
            if (stale != NULL)
                ExFreePoolWithTag(stale,
                                  AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
        }
    }
    if (Adapter->DiagScanoutFullPages != NULL &&
        (LONG)ReferenceCount <=
            InterlockedCompareExchange(
                &Adapter->DiagScanoutFullCapacity, 0, 0)) {
        uint64_t *full = (uint64_t *)Adapter->DiagScanoutFullPages;

        for (index = 0u; index < ReferenceCount; index++)
            full[index] = References[index].PhysicalAddress;
        (VOID)InterlockedExchange(&Adapter->DiagScanoutFullCount,
                                  (LONG)ReferenceCount);
    }
}











#endif /* AGXW_ENABLE_SCANOUT_ADOPTION */



enum agxw_leaf_transaction_action {
    AGXW_LEAF_TRANSACTION_DIRECT = 1,
    AGXW_LEAF_TRANSACTION_REPLAY = 2,
    AGXW_LEAF_TRANSACTION_REPLACE = 3
};

typedef struct _AGXW_LEAF_TRANSACTION_PAGE {
    AGXW_ALLOCATION *Allocation;
    SIZE_T PageIndex;
    enum agxw_leaf_transaction_action Action;
    uint64_t DriverProtection;
    uint64_t EncodedPte;
    BOOLEAN Valid;
    BOOLEAN WasBound;
    BOOLEAN OldDirty;
    BOOLEAN OldGpuAuth;
    BOOLEAN SharedAliasExisting;
    BOOLEAN ReadOnly;
    PAGXW_ALLOCATION_FALLBACK_RECORD OldRecord;
    PAGXW_ALLOCATION_FALLBACK_RECORD PreparedRecord;
} AGXW_LEAF_TRANSACTION_PAGE, *PAGXW_LEAF_TRANSACTION_PAGE;

struct _AGXW_ALLOCATION_LEAF_TRANSACTION {
    PAGXW_ADAPTER Adapter;
    uint32_t PageCount;
    AGXW_LEAF_TRANSACTION_PAGE Page[1];
};

_Use_decl_annotations_
VOID AgxwAbortAllocationLeafTransactionLocked(
    PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction)
{
    PAGXW_ADAPTER adapter;
    uint32_t index;

    if (Transaction == NULL)
        return;
    adapter = Transaction->Adapter;
    for (index = 0u; index < Transaction->PageCount; index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            Transaction->Page[index].PreparedRecord;

        if (record != NULL) {
            if (!record->TransactionReserve && record->Allocation != NULL &&
                record->Allocation->Plan.sparse_shadow != 0u &&
                record->BackingOwnership ==
                    AGXW_SHADOW_BACKING_PREPARED) {
                AgxwMemoryFallbackReleaseSparseBackingLocked(
                    adapter, record, AGXW_SHADOW_BACKING_ABORT);
            }
            AgxwMemorySourceAliasRelease(&record->Alias);
            RtlZeroMemory(&record->Page, sizeof(record->Page));
            RtlZeroMemory(&record->Lookup, sizeof(record->Lookup));
            record->LastCopyInSyncEpoch = 0u;
            record->UatLeafRefCount = 0u;
            (VOID)InterlockedExchange(
                &record->DisplayReferenceCount, 0);
            if (record->TransactionReserve) {
                record->Allocation = NULL;
                record->PageIndex = 0u;
            }
            record->State = 0u;
            (VOID)InterlockedDecrement(
                &adapter->AllocationFallbackInUse);
            Transaction->Page[index].PreparedRecord = NULL;
        }
    }
    /* Plain zero, not the secure variant.
     *
     * This runs at the end of every SUCCESSFUL commit, not only on abort, so
     * it is on the paging hot path: at 512 pages it is about 32 KiB per
     * UPDATE_PAGE_TABLE. RtlSecureZeroMemory lowers to a byte-at-a-time loop on
     * this target -- this driver measured it itself and documented the
     * disassembly in AgxwBackingPoolLeaseLocked -- so the secure variant costs
     * roughly an order of magnitude more for no benefit here.
     *
     * The secure variant exists to stop a compiler eliding a scrub before a
     * FREE. This buffer is adapter-owned scratch that is reused, never freed,
     * and every field is written before it is read again. The page-table
     * transaction next door already plain-zeroes the identical shape for the
     * identical reason. */
    RtlZeroMemory(
        Transaction,
        FIELD_OFFSET(AGXW_ALLOCATION_LEAF_TRANSACTION, Page) +
            (SIZE_T)Transaction->PageCount *
                sizeof(AGXW_LEAF_TRANSACTION_PAGE));
    (VOID)InterlockedExchange(
        &adapter->AllocationLeafTransactionInUse, 0);
}

static BOOLEAN AgxwMemoryShadowLookupContainsRecordLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record);

static NTSTATUS AgxwLeafTransactionValidateOldBindingLocked(
    PAGXW_ADAPTER Adapter, const AGXW_LEAF_TRANSACTION_PAGE *Plan)
{
    AGXW_ALLOCATION *allocation = Plan->Allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record = Plan->OldRecord;
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_ALLOCATION_SOURCE_ALIAS alias;
    PAGXW_KERNEL_ALLOCATION backing;

    /* Phase2 is skipped only for exact unchanged REPLAY. Any real binding
     * mutation must preserve the canonical bytes and generation named by DCP. */
    if (Adapter->G17PrimaryWriteContract && allocation != NULL &&
        !AgxwStandardPrimary(allocation) &&
        (InterlockedCompareExchange(&allocation->DisplayReferenceCount, 0, 0) != 0 ||
         (record != NULL && InterlockedCompareExchange(&record->DisplayReferenceCount, 0, 0) != 0))) {
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail,
            AGXW_PAGING_DETAIL_SHADOW_DISPLAY_ACTIVE);
        return STATUS_DEVICE_BUSY;
    }
    if (!Plan->WasBound)
        return STATUS_SUCCESS;
    if (record == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    page = &record->Page;
    alias = &record->Alias;
    backing = &record->Backing;
    /* Part 4 (the GPU off): on a dead adapter no GPU work can exist, so
     * the references left by work that was in flight when it died hold no
     * writer (their completion writes nothing back). No waiver: the dead
     * state is the GPU's own, adapter-wide and permanent. */
    if (InterlockedCompareExchange(
            &allocation->SubmissionReferenceCount, 0, 0) != 0 &&
        InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0) {
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail,
            AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE);
        return STATUS_DEVICE_BUSY;
    }
    if (backing->PhysicalPages == NULL || backing->CpuAddress == NULL ||
        backing->Mdl == NULL ||
        record->Allocation != allocation ||
        record->PageIndex != Plan->PageIndex ||
        !AgxwMemoryShadowLookupContainsRecordLocked(Adapter, record)) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!Plan->OldDirty)
        return STATUS_SUCCESS;
    if (!AgxwAllocationShadowSourceLiveLocked(Adapter, allocation, record)) {
        return STATUS_NOT_FOUND;
    }
    return STATUS_SUCCESS;
}

static PAGXW_ALLOCATION_FALLBACK_RECORD AgxwMemoryFallbackReserveLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation, SIZE_T PageIndex)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD records =
        (PAGXW_ALLOCATION_FALLBACK_RECORD)
            Adapter->AllocationFallbackRecords;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    ULONG index;
    LONG in_use;
    LONG high_water;

    if (Allocation == NULL || Allocation->FallbackRecords == NULL ||
        PageIndex >= Allocation->ShadowPageCount)
        return NULL;
    record = &Allocation->FallbackRecords[PageIndex];
    if (record->State != 0u) {
        record = NULL;
        for (index = 0u;
             records != NULL &&
             index < Adapter->AllocationFallbackRecordCapacity;
             index++) {
            if (records[index].State == 0u) {
                record = &records[index];
                break;
            }
        }
    }
    if (record != NULL) {
        /* A free allocation record can be reused after a failed transaction;
         * it must never inherit the same-submit authority of its old source. */
        record->LastCopyInSyncEpoch = 0u;
        record->UatLeafRefCount = 0u;
        if (record->TransactionReserve) {
            if (record->BackingOwnership !=
                AGXW_SHADOW_BACKING_INACTIVE) {
                return NULL;
            }
            record->Allocation = Allocation;
            record->PageIndex = PageIndex;
        } else if (record->Allocation != Allocation ||
                   record->PageIndex != PageIndex) {
            return NULL;
        } else if (record->BackingOwnership !=
                       (Allocation->Plan.sparse_shadow != 0u
                            ? AGXW_SHADOW_BACKING_INACTIVE
                            : AGXW_SHADOW_BACKING_LIVE)) {
            return NULL;
        }
        record->State = 1u;
        in_use = InterlockedIncrement(&Adapter->AllocationFallbackInUse);
        do {
            high_water = InterlockedCompareExchange(
                &Adapter->AllocationFallbackHighWater, 0, 0);
            if (in_use <= high_water)
                break;
        } while (InterlockedCompareExchange(
                     &Adapter->AllocationFallbackHighWater,
                     in_use, high_water) != high_water);
        return record;
    }
    (VOID)InterlockedIncrement(&Adapter->AllocationFallbackExhaustions);
    return NULL;
}

_Use_decl_annotations_
NTSTATUS AgxwAcquireBackingPool(
    PAGXW_ADAPTER Adapter,
    const struct ntasi_agx_resource_range *Range)
{
    struct agxw_backing_pool_v1 header;
    struct agxw_backing_pool_v1_partition partition;
    PHYSICAL_ADDRESS physical;
    PHYSICAL_ADDRESS observed;
    PVOID header_mapping = NULL;
    PUCHAR cached_mapping = NULL;
    PUCHAR noncached_mapping = NULL;
    PULONG bitmap = NULL;
    SIZE_T bitmap_bytes;
    SIZE_T cached_bytes = 0u;
    SIZE_T noncached_bytes = 0u;
    ULONG scratch_index;
    NTSTATUS status;
    int result;

    if (Adapter == NULL || Range == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Range->start > (uint64_t)MAXLONGLONG ||
        Range->length > (uint64_t)MAXSIZE_T)
        return STATUS_INVALID_PARAMETER;
    if (Range->length < AGXW_BACKING_POOL_V1_RESERVATION_SIZE ||
        Range->length > AGXW_BACKING_POOL_V1_HEADER_SIZE +
            AGXW_BACKING_POOL_V1_MAX_DATA_SIZE ||
        ((Range->length - AGXW_BACKING_POOL_V1_HEADER_SIZE) &
         (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) != 0u ||
        (Range->start & (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) != 0u ||
        Range->start >
            (uint64_t)MAXLONGLONG - (Range->length - 1u))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) != 0) {
        cached_bytes = (SIZE_T)
            Adapter->BackingPoolPartition.kmd_cached_size;
        noncached_bytes = (SIZE_T)
            Adapter->BackingPoolPartition.kmd_noncached_size;
        if (Adapter->BackingPoolMapping == NULL ||
            Adapter->BackingPoolData == NULL ||
            Adapter->BackingPoolNonCachedData == NULL ||
            Adapter->BackingPoolMappingLength !=
                (SIZE_T)AGXW_BACKING_POOL_V1_HEADER_SIZE ||
            Adapter->BackingPoolCachedDataLength != cached_bytes ||
            Adapter->BackingPoolNonCachedDataLength != noncached_bytes ||
            Adapter->BackingPoolHeader.reservation_base != Range->start ||
            Adapter->BackingPoolHeader.reservation_size != Range->length ||
            Adapter->BackingPoolPartition.vidmm_local_size <
                AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE ||
            Adapter->BackingPoolPartition.vidmm_local_size >
                AGXW_BACKING_POOL_V1_MAX_DATA_SIZE ||
            Adapter->AllocationFallbackRecords == NULL)
            return STATUS_INVALID_DEVICE_STATE;
        result = agxw_backing_pool_v1_validate_supported(
            Adapter->BackingPoolMapping,
            (size_t)AGXW_BACKING_POOL_V1_HEADER_SIZE,
            Range->start, Range->length, &header);
        if (result != AGXW_BACKING_POOL_OK ||
            agxw_backing_pool_v1_partition_local(
                &header,
                header.chip_id == AGXW_T6000_CHIP_ID
                    ? (header.data_size >= UINT64_C(0x80000000)
                           ? header.data_size - UINT64_C(0x40000000)
                           : (header.data_size > AGXW_BACKING_POOL_V1_DATA_SIZE
                                  ? header.data_size - UINT64_C(0x20000000)
                                  : AGXW_BACKING_POOL_T6000_LOCAL_SEGMENT_SIZE))
                    : AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE,
                AGXW_BACKING_POOL_DONOR_RESERVE_PAGES,
                &partition) != AGXW_BACKING_POOL_OK ||
            RtlCompareMemory(
                &partition, &Adapter->BackingPoolPartition,
                sizeof(partition)) != sizeof(partition)) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        return STATUS_SUCCESS;
    }

    physical.QuadPart = (LONGLONG)Range->start;
    header_mapping = MmMapIoSpaceEx(
        physical, (SIZE_T)AGXW_BACKING_POOL_V1_HEADER_SIZE,
        PAGE_READWRITE);
    if (header_mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    result = agxw_backing_pool_v1_validate_supported(
        header_mapping, (size_t)AGXW_BACKING_POOL_V1_HEADER_SIZE,
        Range->start, Range->length, &header);
    if (result != AGXW_BACKING_POOL_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    result = agxw_backing_pool_v1_partition_local(
        &header,
        header.chip_id == AGXW_T6000_CHIP_ID
            ? (header.data_size >= UINT64_C(0x80000000)
                   ? header.data_size - UINT64_C(0x40000000)
                   : (header.data_size > AGXW_BACKING_POOL_V1_DATA_SIZE
                          ? header.data_size - UINT64_C(0x20000000)
                          : AGXW_BACKING_POOL_T6000_LOCAL_SEGMENT_SIZE))
            : AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE,
        AGXW_BACKING_POOL_DONOR_RESERVE_PAGES, &partition);
    if (result != AGXW_BACKING_POOL_OK ||
        partition.kmd_cached_size > (uint64_t)MAXSIZE_T ||
        partition.kmd_noncached_size > (uint64_t)MAXSIZE_T) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    cached_bytes = (SIZE_T)partition.kmd_cached_size;
    noncached_bytes = (SIZE_T)partition.kmd_noncached_size;
    observed = MmGetPhysicalAddress(header_mapping);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart != Range->start) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }

    /* The cache classes are disjoint physical ranges, so no PFN has the
     * architecturally forbidden cached/noncached CPU alias pair. */
    physical.QuadPart = (LONGLONG)partition.kmd_cached_base;
    cached_mapping = (PUCHAR)MmMapIoSpaceEx(
        physical, cached_bytes, PAGE_READWRITE);
    physical.QuadPart = (LONGLONG)partition.kmd_noncached_base;
    noncached_mapping = (PUCHAR)MmMapIoSpaceEx(
        physical, noncached_bytes, PAGE_READWRITE | PAGE_NOCACHE);
    if (cached_mapping == NULL || noncached_mapping == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    /* O(1) provenance samples prove both cache-class mappings cover exactly
     * their fixed physical partitions. */
    observed = MmGetPhysicalAddress(cached_mapping);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart != partition.kmd_cached_base) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    observed = MmGetPhysicalAddress(
        cached_mapping + cached_bytes - PAGE_SIZE);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart !=
            partition.kmd_cached_base + cached_bytes - PAGE_SIZE) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    observed = MmGetPhysicalAddress(noncached_mapping);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart !=
            partition.kmd_noncached_base) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    observed = MmGetPhysicalAddress(
        noncached_mapping + noncached_bytes - PAGE_SIZE);
    if (observed.QuadPart < 0 ||
        (uint64_t)observed.QuadPart !=
            partition.kmd_noncached_base + noncached_bytes - PAGE_SIZE) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }

    bitmap_bytes =
        ((SIZE_T)header.page_count + 31u) / 32u *
        sizeof(ULONG);
    bitmap = (PULONG)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, bitmap_bytes,
        AGXW_BACKING_POOL_BITMAP_TAG);
    if (bitmap == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    RtlZeroMemory(bitmap, bitmap_bytes);

    Adapter->BackingPoolHeader = header;
    Adapter->BackingPoolPartition = partition;
    Adapter->BackingPoolMapping = header_mapping;
    Adapter->BackingPoolData = cached_mapping;
    Adapter->BackingPoolNonCachedData = noncached_mapping;
    Adapter->BackingPoolMappingLength =
        (SIZE_T)AGXW_BACKING_POOL_V1_HEADER_SIZE;
    Adapter->BackingPoolCachedDataLength = cached_bytes;
    Adapter->BackingPoolNonCachedDataLength = noncached_bytes;
    Adapter->BackingPoolBitmapBuffer = bitmap;
    Adapter->BackingPoolPageCount = header.page_count;
    RtlInitializeBitMap(
        &Adapter->BackingPoolBitmap, bitmap, header.page_count);
    RtlClearAllBits(&Adapter->BackingPoolBitmap);
    /* AGXW_SOURCE_ALIAS_SCRATCH_COUNT single-page windows, then TWO batched
     * windows of AGXW_SOURCE_ALIAS_BATCH_PAGES.  The first serves fallback
     * alias/backing refreshes; a direct aperture copy needs source and
     * destination mapped simultaneously and therefore owns the second.
     * StartDevice is the only place
     * in this driver allowed to reserve system PTEs, so all of them are taken
     * here, from this one call site. */
    for (scratch_index = 0u;
         scratch_index < AGXW_SOURCE_ALIAS_SCRATCH_COUNT + 2u;
         scratch_index++) {
        /* Reserve the payload PLUS a Windows page.
         *
         * MmMapLockedPagesWithReservedMapping needs room for the MDL's
         * ByteOffset as well as its ByteCount, so a reservation of exactly
         * NTASI_AGX_BO_UAT_PAGE_SIZE fails for any alias MDL that does not
         * start on a UAT-page boundary -- it returns NULL, and the CDD
         * fallback row copy turns that into STATUS_INSUFFICIENT_RESOURCES.
         *
         * Measured 2026-08-18 (0.1.546, contract v71): routing the CDD source
         * through the alias copy gave CDD_PRESENT executed=27/accepted=53
         * failures=26 status=0xC000009A while ALIAS_MAP_NULL no_mdl=0
         * slot_busy=0 and CDD_FB_ROW_REFUSE bad_param=0 bad_address=0 -- every
         * other refusal path proved clean, leaving only the reserved mapping
         * itself. The aliases were present and the slots free; the window was
         * simply too small.  The batched window carries the same slack for the
         * same reason. */
        BOOLEAN batch_window =
            scratch_index >= AGXW_SOURCE_ALIAS_SCRATCH_COUNT;
        SIZE_T window_pages =
            batch_window ? (SIZE_T)AGXW_SOURCE_ALIAS_BATCH_PAGES : 1u;
        PVOID reservation = MmAllocateMappingAddress(
            window_pages * NTASI_AGX_BO_UAT_PAGE_SIZE + PAGE_SIZE,
            AGXW_ALLOCATION_ALIAS_MAPPING_TAG);

        if (scratch_index == AGXW_SOURCE_ALIAS_SCRATCH_COUNT) {
            /* The batched window is a throughput optimisation, not a
             * correctness requirement: without it the whole-surface fallback
             * copy simply keeps using the single-page windows.  Never fail
             * StartDevice over it.
             *
             * The ready-check above already makes a second acquire idempotent,
             * so this release is belt-and-braces: it guarantees the assignment
             * below can never orphan an earlier reservation. */
            AgxwMemorySourceAliasBatchRelease(Adapter);
            Adapter->AllocationSourceAliasBatchScratch = reservation;
            if (!AgxwMemorySourceAliasBatchProvision(Adapter))
                (VOID)InterlockedIncrement(
                    &Adapter->AllocationSourceAliasBatchProvisionFailures);
            continue;
        }
        if (scratch_index ==
                AGXW_SOURCE_ALIAS_SCRATCH_COUNT + 1u) {
            Adapter->AllocationCddDestinationBatchScratch = reservation;
            /* Unlike the original fallback batch, this window has no safe
             * page-at-a-time substitute on a fullscreen path.  A missing
             * reservation makes that frame fail/drop; it must not regress
             * into thousands of runtime mappings. */
            continue;
        }
        Adapter->AllocationSourceAliasScratch[scratch_index] = reservation;
        if (reservation == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail_published;
        }
    }
    Adapter->AllocationSourceAliasScratchMask = 0u;
    Adapter->AllocationPrimaryArena = cached_mapping;
    (VOID)InterlockedExchange(&Adapter->BackingPoolLeaseCount, 0);
    (VOID)InterlockedExchange(&Adapter->BackingPoolLeasedPages, 0);
    (VOID)InterlockedExchange(&Adapter->BackingPoolHighWaterPages, 0);
    (VOID)InterlockedExchange(&Adapter->BackingPoolLeaseFailures, 0);
    (VOID)InterlockedExchange(&Adapter->BackingPoolReady, 1);
    status = AgxwInitializeAllocationFallbackPool(Adapter);
    if (!NT_SUCCESS(status))
        goto fail_published;
    return STATUS_SUCCESS;

fail_published:
    AgxwDestroyAllocationFallbackPool(Adapter);
    (VOID)InterlockedExchange(&Adapter->BackingPoolReady, 0);
    AgxwMemorySourceAliasBatchRelease(Adapter);
    for (scratch_index = 0u;
         scratch_index < AGXW_SOURCE_ALIAS_SCRATCH_COUNT;
         scratch_index++) {
        if (Adapter->AllocationSourceAliasScratch[scratch_index] != NULL) {
            MmFreeMappingAddress(
                Adapter->AllocationSourceAliasScratch[scratch_index],
                AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
            Adapter->AllocationSourceAliasScratch[scratch_index] = NULL;
        }
    }
    Adapter->AllocationPrimaryArena = NULL;
    Adapter->BackingPoolBitmapBuffer = NULL;
    Adapter->BackingPoolPageCount = 0u;
    RtlZeroMemory(&Adapter->BackingPoolBitmap,
                  sizeof(Adapter->BackingPoolBitmap));
    RtlZeroMemory(&Adapter->BackingPoolHeader,
                  sizeof(Adapter->BackingPoolHeader));
    RtlZeroMemory(&Adapter->BackingPoolPartition,
                  sizeof(Adapter->BackingPoolPartition));
    Adapter->BackingPoolMapping = NULL;
    Adapter->BackingPoolData = NULL;
    Adapter->BackingPoolNonCachedData = NULL;
    Adapter->BackingPoolMappingLength = 0u;
    Adapter->BackingPoolCachedDataLength = 0u;
    Adapter->BackingPoolNonCachedDataLength = 0u;
fail:
    if (bitmap != NULL) {
        RtlZeroMemory(bitmap, bitmap_bytes);
        ExFreePoolWithTag(bitmap, AGXW_BACKING_POOL_BITMAP_TAG);
    }
    if (noncached_mapping != NULL)
        MmUnmapIoSpace(noncached_mapping, noncached_bytes);
    if (cached_mapping != NULL)
        MmUnmapIoSpace(cached_mapping, cached_bytes);
    if (header_mapping != NULL)
        MmUnmapIoSpace(
            header_mapping,
            (SIZE_T)AGXW_BACKING_POOL_V1_HEADER_SIZE);
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwDestroyBackingPool(PAGXW_ADAPTER Adapter)
{
    ULONG scratch_index;
    SIZE_T bitmap_bytes;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) == 0)
        return STATUS_SUCCESS;
    if (Adapter->AllocationList != NULL || Adapter->AllocationCount != 0u ||
        Adapter->AllocationShadowLookupCount != 0u ||
        InterlockedCompareExchange(
            &Adapter->BackingPoolLeaseCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->BackingPoolLeasedPages, 0, 0) != 0 ||
        Adapter->AllocationSourceAliasScratchMask != 0u ||
        Adapter->BackingPoolBitmapBuffer == NULL ||
        RtlNumberOfSetBits(&Adapter->BackingPoolBitmap) != 0u)
        return STATUS_DEVICE_BUSY;
    AgxwMemorySourceAliasBatchRelease(Adapter);
    for (scratch_index = 0u;
         scratch_index < AGXW_SOURCE_ALIAS_SCRATCH_COUNT;
         scratch_index++) {
        if (Adapter->AllocationSourceAliasScratch[scratch_index] != NULL) {
            MmFreeMappingAddress(
                Adapter->AllocationSourceAliasScratch[scratch_index],
                AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
            Adapter->AllocationSourceAliasScratch[scratch_index] = NULL;
        }
    }
    if (Adapter->DiagScanoutFullPages != NULL) {
        PVOID pages = Adapter->DiagScanoutFullPages;

        Adapter->DiagScanoutFullPages = NULL;
        (VOID)InterlockedExchange(&Adapter->DiagScanoutFullCount, 0);
        (VOID)InterlockedExchange(&Adapter->DiagScanoutFullCapacity, 0);
        ExFreePoolWithTag(pages, AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
    }
    bitmap_bytes =
        ((SIZE_T)Adapter->BackingPoolPageCount + 31u) / 32u *
        sizeof(ULONG);
    RtlZeroMemory(
        Adapter->BackingPoolBitmapBuffer, bitmap_bytes);
    ExFreePoolWithTag(
        Adapter->BackingPoolBitmapBuffer,
        AGXW_BACKING_POOL_BITMAP_TAG);
    Adapter->BackingPoolBitmapBuffer = NULL;
    RtlZeroMemory(&Adapter->BackingPoolBitmap,
                  sizeof(Adapter->BackingPoolBitmap));
    if (Adapter->BackingPoolNonCachedData != NULL)
        MmUnmapIoSpace(
            Adapter->BackingPoolNonCachedData,
            Adapter->BackingPoolNonCachedDataLength);
    if (Adapter->BackingPoolData != NULL)
        MmUnmapIoSpace(
            Adapter->BackingPoolData,
            Adapter->BackingPoolCachedDataLength);
    if (Adapter->BackingPoolMapping != NULL)
        MmUnmapIoSpace(
            Adapter->BackingPoolMapping,
            Adapter->BackingPoolMappingLength);
    Adapter->BackingPoolMapping = NULL;
    Adapter->BackingPoolData = NULL;
    Adapter->BackingPoolNonCachedData = NULL;
    Adapter->BackingPoolMappingLength = 0u;
    Adapter->BackingPoolCachedDataLength = 0u;
    Adapter->BackingPoolNonCachedDataLength = 0u;
    Adapter->BackingPoolPageCount = 0u;
    Adapter->AllocationPrimaryArena = NULL;
    RtlZeroMemory(
        &Adapter->BackingPoolHeader,
        sizeof(Adapter->BackingPoolHeader));
    RtlZeroMemory(
        &Adapter->BackingPoolPartition,
        sizeof(Adapter->BackingPoolPartition));
    RtlZeroMemory(
        &Adapter->BackingPoolResource,
        sizeof(Adapter->BackingPoolResource));
    (VOID)InterlockedExchange(&Adapter->BackingPoolReady, 0);
    return STATUS_SUCCESS;
}

/* G17 render (no AGBP): the parts of AgxwAcquireBackingPool that do not
 * depend on the pool -- the source-alias scratch windows the shadow copies
 * map through, and the transaction record pool UPDATE_PAGE_TABLE stages leaf
 * groups in. StartDevice only (the windows reserve system PTEs). The G14
 * function is untouched; this is its pool-free subset. */
_Use_decl_annotations_
NTSTATUS AgxwG17InitializeAllocationState(PAGXW_ADAPTER Adapter)
{
    ULONG scratch_index;

    if (!(AgxwUsesAgx3Backend(Adapter) ||
          (Adapter->G17PrimaryWriteContract && Adapter->G17PrimaryPool != NULL)) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) != 0)
        return STATUS_INVALID_DEVICE_STATE;
    if (Adapter->AllocationFallbackRecords != NULL)
        return STATUS_SUCCESS;
    for (scratch_index = 0u;
         scratch_index < AGXW_SOURCE_ALIAS_SCRATCH_COUNT + 2u;
         scratch_index++) {
        BOOLEAN batch_window =
            scratch_index >= AGXW_SOURCE_ALIAS_SCRATCH_COUNT;
        SIZE_T window_pages =
            batch_window ? (SIZE_T)AGXW_SOURCE_ALIAS_BATCH_PAGES : 1u;
        PVOID reservation;

        if ((scratch_index < AGXW_SOURCE_ALIAS_SCRATCH_COUNT &&
             Adapter->AllocationSourceAliasScratch[scratch_index] != NULL) ||
            (scratch_index == AGXW_SOURCE_ALIAS_SCRATCH_COUNT &&
             Adapter->AllocationSourceAliasBatchScratch != NULL) ||
            (scratch_index == AGXW_SOURCE_ALIAS_SCRATCH_COUNT + 1u &&
             Adapter->AllocationCddDestinationBatchScratch != NULL))
            continue;
        reservation = MmAllocateMappingAddress(
            window_pages * NTASI_AGX_BO_UAT_PAGE_SIZE + PAGE_SIZE,
            AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
        if (scratch_index == AGXW_SOURCE_ALIAS_SCRATCH_COUNT) {
            Adapter->AllocationSourceAliasBatchScratch = reservation;
            if (!AgxwMemorySourceAliasBatchProvision(Adapter))
                (VOID)InterlockedIncrement(
                    &Adapter->AllocationSourceAliasBatchProvisionFailures);
            continue;
        }
        if (scratch_index == AGXW_SOURCE_ALIAS_SCRATCH_COUNT + 1u) {
            Adapter->AllocationCddDestinationBatchScratch = reservation;
            continue;
        }
        /* Retained on failure: reservations are released only at teardown,
         * and a G17 adapter is never torn down before reboot. */
        Adapter->AllocationSourceAliasScratch[scratch_index] = reservation;
        if (reservation == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
    }
    Adapter->AllocationSourceAliasScratchMask = 0u;
    return AgxwInitializeAllocationFallbackPool(Adapter);
}

_Use_decl_annotations_
NTSTATUS AgxwInitializeAllocationFallbackPool(PAGXW_ADAPTER Adapter)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD records;
    SIZE_T transaction_size;
    SIZE_T staging_size;
    NTSTATUS status;

    if (Adapter == NULL || Adapter->AllocationFallbackRecords != NULL ||
        Adapter->AllocationLeafTransactionStorage != NULL ||
        Adapter->AllocationLeafTransactionStaging != NULL)
        return STATUS_INVALID_PARAMETER;
    records = NULL;
    status = AgxwMemoryFallbackRecordsProvision(
        Adapter, AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY,
        NULL, TRUE, FALSE,
        AGXW_ALLOCATION_FALLBACK_TAG,
        &records);
    if (NT_SUCCESS(status)) {
        Adapter->AllocationFallbackRecords = records;
        Adapter->AllocationFallbackRecordCapacity =
            AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY;
    }
    transaction_size =
        FIELD_OFFSET(AGXW_ALLOCATION_LEAF_TRANSACTION, Page) +
        (SIZE_T)AGXW_PAGING_MAX_STAGED_ENTRIES *
            sizeof(AGXW_LEAF_TRANSACTION_PAGE);
    staging_size =
        (SIZE_T)AGXW_PAGING_MAX_STAGED_ENTRIES *
        NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (NT_SUCCESS(status)) {
        Adapter->AllocationLeafTransactionStorage = ExAllocatePool2(
            POOL_FLAG_NON_PAGED, transaction_size,
            AGXW_ALLOCATION_FALLBACK_TAG);
        if (Adapter->AllocationLeafTransactionStorage == NULL)
            status = STATUS_INSUFFICIENT_RESOURCES;
        else
            Adapter->AllocationLeafTransactionStorageSize = transaction_size;
    }
    /* Part 8 (V6; the coordinator's condition 3): G17's paging frame copy
     * and fill map each chunk into one of two windows reserved here, once,
     * so the mapping of a chunk cannot fail after an op's first byte. An
     * adapter that cannot reserve them does not start. */
    for (ULONG window = 0u;
         NT_SUCCESS(status) && AgxwUsesAgx3Backend(Adapter) &&
         window < RTL_NUMBER_OF(Adapter->PagingFrameWindow);
         window++) {
        if (Adapter->PagingFrameWindow[window] != NULL)
            continue;
        Adapter->PagingFrameWindow[window] = MmAllocateMappingAddress(
            (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE, /* AGXW_CDD_ALIAS_PAGE_CAPACITY pages */
            AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
        if (Adapter->PagingFrameWindow[window] == NULL)
            status = STATUS_INSUFFICIENT_RESOURCES;
    }
    if (NT_SUCCESS(status)) {
        /* These bytes are transaction-private CPU scratch, never a GPU
         * address. Nonpaged pool therefore supplies the required stability
         * without asking Mm for 2048 physically contiguous 16-KiB chunks. */
        Adapter->AllocationLeafTransactionStaging = ExAllocatePool2(
            POOL_FLAG_NON_PAGED, staging_size,
            AGXW_ALLOCATION_FALLBACK_TAG);
        if (Adapter->AllocationLeafTransactionStaging == NULL)
            status = STATUS_INSUFFICIENT_RESOURCES;
        else
            Adapter->AllocationLeafTransactionStagingSize = staging_size;
    }
    if (!NT_SUCCESS(status)) {
        AgxwDestroyAllocationFallbackPool(Adapter);
        return status;
    }
    (VOID)InterlockedExchange(
        &Adapter->AllocationFallbackCapacity,
        (LONG)AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY);
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackInUse, 0);
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackHighWater, 0);
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackExhaustions, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionInUse, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionFaultAfter, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionPrepareOrdinal, 0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwDestroyAllocationFallbackPool(PAGXW_ADAPTER Adapter)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD records;

    if (Adapter == NULL)
        return;
    records = (PAGXW_ALLOCATION_FALLBACK_RECORD)
        Adapter->AllocationFallbackRecords;
    AgxwMemoryFallbackRecordsDestroy(
        records, Adapter->AllocationFallbackRecordCapacity,
        AGXW_ALLOCATION_FALLBACK_TAG);
    if (Adapter->AllocationLeafTransactionStorage != NULL) {
        RtlZeroMemory(
            Adapter->AllocationLeafTransactionStorage,
            Adapter->AllocationLeafTransactionStorageSize);
        ExFreePoolWithTag(
            Adapter->AllocationLeafTransactionStorage,
            AGXW_ALLOCATION_FALLBACK_TAG);
    }
    if (Adapter->AllocationLeafTransactionStaging != NULL) {
        RtlZeroMemory(
            Adapter->AllocationLeafTransactionStaging,
            Adapter->AllocationLeafTransactionStagingSize);
        ExFreePoolWithTag(
            Adapter->AllocationLeafTransactionStaging,
            AGXW_ALLOCATION_FALLBACK_TAG);
    }
    for (ULONG window = 0u; window < RTL_NUMBER_OF(Adapter->PagingFrameWindow); window++) {
        if (Adapter->PagingFrameWindow[window] != NULL)
            MmFreeMappingAddress(Adapter->PagingFrameWindow[window],
                                 AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
        Adapter->PagingFrameWindow[window] = NULL;
    }
    Adapter->AllocationFallbackRecords = NULL;
    Adapter->AllocationFallbackRecordCapacity = 0u;
    Adapter->AllocationLeafTransactionStorage = NULL;
    Adapter->AllocationLeafTransactionStorageSize = 0u;
    Adapter->AllocationLeafTransactionStaging = NULL;
    Adapter->AllocationLeafTransactionStagingSize = 0u;
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackCapacity, 0);
    (VOID)InterlockedExchange(&Adapter->AllocationFallbackInUse, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionInUse, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionFaultAfter, 0);
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionPrepareOrdinal, 0);
}

_Use_decl_annotations_
NTSTATUS AgxwValidateAllocationRemoveReadyLocked(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    /* Allocation retirement already proves every per-allocation display,
     * source-alias writer, and GPU submission reference is zero.  Requiring
     * the list and lookup registry to be empty composes that proof with the
     * adapter-wide scheduler gates before Remove can release the arena MDL. */
    if (Adapter->AllocationList != NULL || Adapter->AllocationCount != 0u ||
        Adapter->AllocationShadowLookupCount != 0u ||
        InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->AllocationShadowSubmissionOwned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->BackingPoolLeaseCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->BackingPoolLeasedPages, 0, 0) != 0 ||
        Adapter->AllocationSourceAliasScratchMask != 0u ||
        (Adapter->BackingPoolBitmapBuffer != NULL &&
         RtlNumberOfSetBits(&Adapter->BackingPoolBitmap) != 0u)) {
        (VOID)InterlockedIncrement(
            &Adapter->AllocationPrimaryArenaFailureCount);
        (VOID)InterlockedExchange(
            &Adapter->AllocationPrimaryArenaLastStatus,
            (LONG)STATUS_DEVICE_BUSY);
        return STATUS_DEVICE_BUSY;
    }
    (VOID)InterlockedExchange(
        &Adapter->AllocationPrimaryArenaLastStatus, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

static VOID AgxwLeafTransactionSavePreparedBytes(
    PAGXW_ADAPTER Adapter, uint32_t Index)
{
    PVOID destination =
        (PUCHAR)Adapter->AllocationLeafTransactionStaging +
        (SIZE_T)Index * NTASI_AGX_BO_UAT_PAGE_SIZE;

    RtlCopyMemory(
        destination, Adapter->AllocationShadowStaging,
        NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeMemoryBarrier();
}

static BOOLEAN AgxwAllocationLeafTransactionFaultInjected(
    PAGXW_ADAPTER Adapter)
{
    LONG ordinal = InterlockedIncrement(
        &Adapter->AllocationLeafTransactionPrepareOrdinal);
    LONG fail_after = InterlockedCompareExchange(
        &Adapter->AllocationLeafTransactionFaultAfter, 0, 0);

    return agxw_page_table_transaction_fault_hit(
               (uint32_t)fail_after, (uint32_t)ordinal) != 0
               ? TRUE
               : FALSE;
}

static BOOLEAN AgxwMemoryShadowLookupCanPublishLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    uint64_t PhysicalAddress)
{
    PAGXW_SHADOW_LOOKUP_ENTRY entry;
    ULONG bucket;
    BOOLEAN allowSharedAlias =
        AgxwUsesAgx3Backend(Adapter) && Allocation != NULL &&
        Allocation->Plan.shareable != 0u;

    if (Adapter == NULL || PhysicalAddress == 0u ||
        Adapter->AllocationShadowLookupBuckets == NULL ||
        Adapter->AllocationShadowLookupCapacity == 0u ||
        (PhysicalAddress & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u) {
        return FALSE;
    }
    bucket = AgxwMemoryShadowLookupBucket(Adapter, PhysicalAddress);
    for (entry = Adapter->AllocationShadowLookupBuckets[bucket];
         entry != NULL; entry = entry->Next) {
        if (entry->PhysicalAddress == PhysicalAddress) {
            if (!allowSharedAlias || entry->Allocation == NULL ||
                entry->Allocation->Plan.shareable == 0u)
                return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN AgxwMemoryShadowLookupContainsRecordLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record)
{
    PAGXW_SHADOW_LOOKUP_ENTRY entry;
    ULONG bucket;
    uint64_t pa;

    if (Adapter == NULL || Record == NULL ||
        Record->Backing.PhysicalPages == NULL ||
        Adapter->AllocationShadowLookupBuckets == NULL ||
        Adapter->AllocationShadowLookupCapacity == 0u)
        return FALSE;
    pa = Record->Backing.PhysicalPages[0];
    if (pa == 0u || (pa & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u)
        return FALSE;
    bucket = AgxwMemoryShadowLookupBucket(Adapter, pa);
    for (entry = Adapter->AllocationShadowLookupBuckets[bucket];
         entry != NULL; entry = entry->Next) {
        if (entry == &Record->Lookup &&
            entry->Allocation == Record->Allocation &&
            entry->PageIndex == Record->PageIndex &&
            entry->PhysicalAddress == pa)
            return TRUE;
    }
    return FALSE;
}

_Use_decl_annotations_
NTSTATUS AgxwPrepareAllocationLeafTransactionLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t AllocationOffset, const struct agxw_dxgk_pte *SourceGroups,
    uint32_t GroupCount, uint64_t DriverProtection,
    uint64_t *EncodedPtes,
    PAGXW_ALLOCATION_LEAF_TRANSACTION *TransactionOut)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    PAGXW_ALLOCATION_LEAF_TRANSACTION transaction;
    SIZE_T transaction_size;
    uint32_t index;
    NTSTATUS status = STATUS_SUCCESS;

    if (TransactionOut != NULL)
        *TransactionOut = NULL;
    if (Adapter == NULL || allocation == NULL || SourceGroups == NULL ||
        EncodedPtes == NULL || TransactionOut == NULL || GroupCount == 0u ||
        (AllocationOffset & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        (uint64_t)GroupCount >
            UINT64_MAX / NTASI_AGX_BO_UAT_PAGE_SIZE ||
        AllocationOffset > allocation->Plan.allocation_size ||
        (uint64_t)GroupCount * NTASI_AGX_BO_UAT_PAGE_SIZE >
            allocation->Plan.allocation_size - AllocationOffset) {
        return STATUS_INVALID_PARAMETER;
    }
    transaction_size =
        FIELD_OFFSET(AGXW_ALLOCATION_LEAF_TRANSACTION, Page) +
        (SIZE_T)GroupCount * sizeof(AGXW_LEAF_TRANSACTION_PAGE);
    if (transaction_size > Adapter->AllocationLeafTransactionStorageSize ||
        Adapter->AllocationLeafTransactionStorage == NULL ||
        Adapter->AllocationLeafTransactionStaging == NULL ||
        (SIZE_T)GroupCount >
            Adapter->AllocationLeafTransactionStagingSize /
                NTASI_AGX_BO_UAT_PAGE_SIZE ||
        InterlockedCompareExchange(
            &Adapter->AllocationLeafTransactionInUse, 1, 0) != 0)
        return STATUS_INSUFFICIENT_RESOURCES;
    transaction = (PAGXW_ALLOCATION_LEAF_TRANSACTION)
        Adapter->AllocationLeafTransactionStorage;
    RtlZeroMemory(transaction, transaction_size);
    transaction->Adapter = Adapter;
    transaction->PageCount = GroupCount;
    (VOID)InterlockedExchange(
        &Adapter->AllocationLeafTransactionPrepareOrdinal, 0);

    /* Phase 1: validate and classify the complete request without allocating,
     * mapping, gathering source bytes, or touching live allocation state.  A
     * semantic failure in group N therefore makes retrying the request a true
     * zero-churn operation even if groups 0..N-1 need fallback storage. */
    for (index = 0u; index < GroupCount; index++) {
        PAGXW_LEAF_TRANSACTION_PAGE plan = &transaction->Page[index];
        const struct agxw_dxgk_pte *source =
            &SourceGroups[index * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        PAGXW_ALLOCATION_FALLBACK_RECORD old_record;
        struct ntasi_agx_bo_shadow_page *page = NULL;
        PAGXW_ALLOCATION_SOURCE_ALIAS alias;
        PAGXW_KERNEL_ALLOCATION backing;
        struct agxw_dxgk_pte synthetic[
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        uint64_t source_pa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        BOOLEAN direct;
        SIZE_T subpage;

        plan->Allocation = allocation;
        plan->PageIndex =
            (SIZE_T)(AllocationOffset / NTASI_AGX_BO_UAT_PAGE_SIZE) + index;
        plan->DriverProtection = DriverProtection;
        plan->ReadOnly = (source[0].read_only != 0u) ? TRUE : FALSE;
        status = AgxwValidateOneAllocationShadowPageLocked(
            Adapter, allocation, plan->PageIndex, source,
            DriverProtection, &plan->Valid, &direct,
            &plan->EncodedPte);
        if (!NT_SUCCESS(status))
            goto fail;
        old_record = AgxwMemoryFallbackAtLocked(
            allocation, plan->PageIndex);
        plan->OldRecord = old_record;
        if (old_record != NULL) {
            page = &old_record->Page;
            alias = &old_record->Alias;
            backing = &old_record->Backing;
            if (page->bound == 0u ||
                page->source_count !=
                    NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
                alias->Mdl == NULL ||
                backing->PhysicalPages == NULL ||
                backing->CpuAddress == NULL || backing->Mdl == NULL) {
                status = STATUS_INVALID_DEVICE_STATE;
                goto fail;
            }
            plan->WasBound = page->bound != 0u;
            plan->OldDirty = page->gpu_dirty != 0u;
            /* A G13 GPU-only shadow holds the newest bytes; publish it to the
             * old source before the binding retires. Phase 2 drops this for
             * an exact REPLAY and proves the PFNs are still ours otherwise. */
            plan->OldGpuAuth = !plan->OldDirty &&
                AgxwAllocationShadowGpuAuthoritative(
                    Adapter, allocation, page);
        }
        if (!plan->Valid || direct) {
            plan->Action = AGXW_LEAF_TRANSACTION_DIRECT;
            continue;
        }
        if (plan->WasBound) {
            BOOLEAN same = TRUE;

            for (subpage = 0u;
                 subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
                source_pa[subpage] = source[subpage].page_address;
            }
            for (subpage = 0u;
                 subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
                if (page->source_pa[subpage] !=
                    source[subpage].page_address) {
                    same = FALSE;
                }
            }
            if (same && AgxwMemorySourceAliasMatches(alias, source_pa)) {
                if (backing->PhysicalPages == NULL)
                    { status = STATUS_INVALID_DEVICE_STATE; goto fail; }
                for (subpage = 0u;
                     subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
                     subpage++) {
                    synthetic[subpage] = source[subpage];
                    synthetic[subpage].page_address =
                        backing->PhysicalPages[0] +
                        (uint64_t)subpage * PAGE_SIZE;
                    synthetic[subpage].segment = 0u;
                }
                if (agxw_pte_group_coalesce(
                        synthetic, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
                        DriverProtection, &plan->EncodedPte) != 0) {
                    status = STATUS_INVALID_PARAMETER;
                    goto fail;
                }
                plan->Action = AGXW_LEAF_TRANSACTION_REPLAY;
                continue;
            }
        } else {
            for (subpage = 0u;
                 subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
                source_pa[subpage] = source[subpage].page_address;
            }
        }
        plan->Action = AGXW_LEAF_TRANSACTION_REPLACE;
    }

    /* Phase 2: prove every live binding that commit will retire.  Writer
     * conflicts are reported before any fallback resource is consumed. */
    for (index = 0u; index < GroupCount; index++) {
        PAGXW_LEAF_TRANSACTION_PAGE plan = &transaction->Page[index];

        if (plan->Action == AGXW_LEAF_TRANSACTION_REPLAY)
            continue;
        if (plan->OldGpuAuth) {
            /* Publish only to PFNs VidMm still maps to this allocation; a
             * detached source has already been consumed (TRANSFER published
             * it) and must never be written again. */
            plan->OldGpuAuth = AgxwAllocationShadowCanPublishLocked(
                Adapter, allocation, plan->OldRecord);
            plan->OldDirty = plan->OldGpuAuth;
        }
        status = AgxwLeafTransactionValidateOldBindingLocked(Adapter, plan);
        if (!NT_SUCCESS(status))
            goto fail;
    }

    /* Phase 3: prepare every representational fallback.  These objects remain
     * transaction-private until commit; a failure releases all of them and
     * cannot publish a prefix of the update. */
    for (index = 0u; index < GroupCount; index++) {
        PAGXW_LEAF_TRANSACTION_PAGE plan = &transaction->Page[index];
        const struct agxw_dxgk_pte *source =
            &SourceGroups[index * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        struct agxw_dxgk_pte synthetic[
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        uint64_t source_pa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        SIZE_T subpage;

        if (plan->Action != AGXW_LEAF_TRANSACTION_REPLACE)
            continue;
        if (AgxwAllocationLeafTransactionFaultInjected(Adapter)) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        plan->PreparedRecord = AgxwMemoryFallbackReserveLocked(
            Adapter, allocation, plan->PageIndex);
        if (plan->PreparedRecord == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        RtlZeroMemory(
            &plan->PreparedRecord->Page,
            sizeof(plan->PreparedRecord->Page));
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            source_pa[subpage] = source[subpage].page_address;
        }
        plan->SharedAliasExisting = FALSE;
        if (!plan->PreparedRecord->TransactionReserve &&
            allocation->Plan.sparse_shadow != 0u) {
            status = AgxwMemoryFallbackPrepareSparseBackingLocked(
                Adapter, plan->PreparedRecord, source_pa,
                &plan->SharedAliasExisting);
            if (!NT_SUCCESS(status))
                goto fail;
        }
        if (ntasi_agx_bo_shadow_bind(
                &plan->PreparedRecord->Page, source_pa,
                NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
                PAGE_SHIFT, 48u) != NTASI_AGX_BO_BACKING_OK) {
            status = STATUS_DATATYPE_MISALIGNMENT;
            goto fail;
        }
        if (allocation->Plan.cpu_visible != 0u &&
            ((DriverProtection & AGXW_VAPROT_USC) != 0u ||
             (AgxwUsesAgx3Backend(Adapter) && source[0].read_only != 0u)) &&
            ntasi_agx_bo_shadow_mark_cpu_authoritative(
                &plan->PreparedRecord->Page) !=
                NTASI_AGX_BO_BACKING_OK) {
            status = STATUS_INVALID_DEVICE_STATE;
            goto fail;
        }
        if (!plan->WasBound &&
            !AgxwMemoryShadowLookupCanPublishLocked(
                Adapter, allocation,
                plan->PreparedRecord->Backing.PhysicalPages[0])) {
            status = STATUS_OBJECT_NAME_COLLISION;
            goto fail;
        }
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            synthetic[subpage] = source[subpage];
            synthetic[subpage].page_address =
                (plan->WasBound
                     ? plan->OldRecord->Backing.PhysicalPages[0]
                     : plan->PreparedRecord->Backing.PhysicalPages[0]) +
                (uint64_t)subpage * PAGE_SIZE;
            synthetic[subpage].segment = 0u;
        }
        status = AgxwMemorySourceAliasBind(
            allocation, source_pa, &plan->PreparedRecord->Alias);
        if (!NT_SUCCESS(status))
            goto fail;
        if (plan->SharedAliasExisting) {
            /* Joining an already-live cross-process UMA slab: preserve its live
             * GPU contents rather than overwriting with stale Windows pages. */
        } else if (AgxwAllocationOwnsCanonicalBacking(allocation)) {
            PAGXW_KERNEL_ALLOCATION canonical =
                plan->WasBound ? &plan->OldRecord->Backing
                               : &plan->PreparedRecord->Backing;

            if (canonical->CpuAddress == NULL || canonical->Mdl == NULL) {
                status = STATUS_INVALID_DEVICE_STATE;
                goto fail;
            }
            KeFlushIoBuffers(canonical->Mdl, TRUE, TRUE);
            KeMemoryBarrier();
            RtlCopyMemory(
                Adapter->AllocationShadowStaging,
                canonical->CpuAddress,
                NTASI_AGX_BO_UAT_PAGE_SIZE);
            AgxwLeafTransactionSavePreparedBytes(Adapter, index);
        } else {
            status = AgxwMemoryGatherSourcePageLocked(
                Adapter, &plan->PreparedRecord->Alias, source_pa);
            if (!NT_SUCCESS(status))
                goto fail;
            AgxwLeafTransactionSavePreparedBytes(Adapter, index);
        }
        if (agxw_pte_group_coalesce(
                synthetic, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
                DriverProtection, &plan->EncodedPte) != 0) {
            status = STATUS_INVALID_PARAMETER;
            goto fail;
        }
    }
    for (index = 0u; index < GroupCount; index++)
        EncodedPtes[index] = transaction->Page[index].EncodedPte;
    *TransactionOut = transaction;
    return STATUS_SUCCESS;

fail:
    AgxwAbortAllocationLeafTransactionLocked(transaction);
    return status;
}

_Use_decl_annotations_
uint32_t AgxwAllocationLeafTransactionDirectValidCount(
    PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction)
{
    uint32_t count = 0u;
    uint32_t index;

    if (Transaction == NULL)
        return 0u;
    for (index = 0u; index < Transaction->PageCount; index++) {
        if (Transaction->Page[index].Action ==
                AGXW_LEAF_TRANSACTION_DIRECT &&
            Transaction->Page[index].Valid)
            count++;
    }
    return count;
}

_Use_decl_annotations_
VOID AgxwAllocationLeafTransactionShadowCounts(
    PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction,
    uint32_t *Direct, uint32_t *Shadowed, uint32_t *FirstShadowIndex)
{
    uint32_t index;

    *Direct = 0u;
    *Shadowed = 0u;
    *FirstShadowIndex = UINT32_MAX;
    if (Transaction == NULL)
        return;
    for (index = 0u; index < Transaction->PageCount; index++) {
        if (!Transaction->Page[index].Valid)
            continue;
        if (Transaction->Page[index].Action == AGXW_LEAF_TRANSACTION_DIRECT) {
            (*Direct)++;
        } else {
            if (*Shadowed == 0u)
                *FirstShadowIndex = index;
            (*Shadowed)++;
        }
    }
}

_Use_decl_annotations_
VOID AgxwAllocationLeafTransactionRangeDisposition(
    PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction,
    const struct agxw_dxgk_pte *SourceGroups,
    uint32_t GroupCount,
    uint64_t PhysicalBase,
    uint64_t PhysicalSize,
    uint32_t *DirectNativePages,
    uint32_t *UnexpectedShadowPages,
    uint32_t *MixedNativePages)
{
    uint64_t physical_end = 0u;
    uint32_t direct = 0u;
    uint32_t unexpected = 0u;
    uint32_t mixed = 0u;
    uint32_t index;

    if (DirectNativePages != NULL)
        *DirectNativePages = 0u;
    if (UnexpectedShadowPages != NULL)
        *UnexpectedShadowPages = 0u;
    if (MixedNativePages != NULL)
        *MixedNativePages = 0u;
    if (Transaction == NULL || SourceGroups == NULL ||
        DirectNativePages == NULL || UnexpectedShadowPages == NULL ||
        MixedNativePages == NULL || GroupCount == 0u ||
        Transaction->PageCount != GroupCount || PhysicalSize == 0u ||
        PhysicalBase > UINT64_MAX - PhysicalSize)
        return;
    physical_end = PhysicalBase + PhysicalSize;
    for (index = 0u; index < GroupCount; index++) {
        const struct agxw_dxgk_pte *source =
            &SourceGroups[index * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        uint32_t local_subpages = 0u;
        uint32_t subpage;

        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            if (source[subpage].valid && source[subpage].segment == 0u &&
                source[subpage].page_address >= PhysicalBase &&
                source[subpage].page_address < physical_end &&
                PAGE_SIZE <= physical_end - source[subpage].page_address)
                local_subpages++;
        }
        if (local_subpages == 0u)
            continue;
        if (local_subpages != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES) {
            mixed++;
            continue;
        }
        if (Transaction->Page[index].Action ==
                AGXW_LEAF_TRANSACTION_DIRECT &&
            Transaction->Page[index].Valid) {
            direct++;
        } else {
            unexpected++;
        }
    }
    *DirectNativePages = direct;
    *UnexpectedShadowPages = unexpected;
    *MixedNativePages = mixed;
}

static BOOLEAN AgxwCpuAuthShadowEligible(const AGXW_ALLOCATION *Allocation)
{
    return AgxwAllocationShadowNeedsSourceCoherency(Allocation);
}

static VOID AgxwCpuAuthShadowAddLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation, SIZE_T PageIndex)
{
    if (Adapter == NULL || !AgxwCpuAuthShadowEligible(Allocation))
        return;
    if (Allocation->CpuAuthShadowCount == 0u) {
        Allocation->CpuAuthShadowPrev = NULL;
        Allocation->CpuAuthShadowNext = Adapter->CpuAuthShadowHead;
        if (Adapter->CpuAuthShadowHead != NULL)
            Adapter->CpuAuthShadowHead->CpuAuthShadowPrev = Allocation;
        Adapter->CpuAuthShadowHead = Allocation;
        Adapter->CpuAuthShadowAllocCount++;
        Allocation->CpuAuthShadowMinPage = PageIndex;
        Allocation->CpuAuthShadowMaxPage = PageIndex;
    } else {
        if (PageIndex < Allocation->CpuAuthShadowMinPage)
            Allocation->CpuAuthShadowMinPage = PageIndex;
        if (PageIndex > Allocation->CpuAuthShadowMaxPage)
            Allocation->CpuAuthShadowMaxPage = PageIndex;
    }
    Allocation->CpuAuthShadowCount++;
    Adapter->CpuAuthShadowPageCount++;
}

static VOID AgxwCpuAuthShadowRemoveLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation)
{
    if (Adapter == NULL || !AgxwCpuAuthShadowEligible(Allocation) ||
        Allocation->CpuAuthShadowCount == 0u)
        return;
    Allocation->CpuAuthShadowCount--;
    if (Adapter->CpuAuthShadowPageCount > 0u)
        Adapter->CpuAuthShadowPageCount--;
    if (Allocation->CpuAuthShadowCount == 0u) {
        if (Allocation->CpuAuthShadowPrev != NULL)
            Allocation->CpuAuthShadowPrev->CpuAuthShadowNext =
                Allocation->CpuAuthShadowNext;
        else if (Adapter->CpuAuthShadowHead == Allocation)
            Adapter->CpuAuthShadowHead = Allocation->CpuAuthShadowNext;
        if (Allocation->CpuAuthShadowNext != NULL)
            Allocation->CpuAuthShadowNext->CpuAuthShadowPrev =
                Allocation->CpuAuthShadowPrev;
        Allocation->CpuAuthShadowPrev = NULL;
        Allocation->CpuAuthShadowNext = NULL;
        Allocation->CpuAuthShadowMinPage = 0u;
        Allocation->CpuAuthShadowMaxPage = 0u;
        if (Adapter->CpuAuthShadowAllocCount > 0u)
            Adapter->CpuAuthShadowAllocCount--;
    }
}

static VOID AgxwMemoryShadowLookupRemoveCommittedLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record)
{
    PAGXW_SHADOW_LOOKUP_ENTRY *link;
    ULONG bucket = AgxwMemoryShadowLookupBucket(
        Adapter, Record->Lookup.PhysicalAddress);

    link = &Adapter->AllocationShadowLookupBuckets[bucket];
    while (*link != NULL && *link != &Record->Lookup)
        link = &(*link)->Next;
    if (*link == NULL || Adapter->AllocationShadowLookupCount == 0u) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575831u, (ULONG_PTR)Record,
            (ULONG_PTR)Record->Lookup.PhysicalAddress, 0u);
    }
    *link = Record->Lookup.Next;
    Adapter->AllocationShadowLookupCount--;
    Adapter->AllocationShadowLookupGeneration++;
    if (Adapter->AllocationShadowLookupGeneration == 0u)
        Adapter->AllocationShadowLookupGeneration++;
    if (Record->Allocation != NULL &&
        AgxwAllocationShadowNeedsSourceCoherency(Record->Allocation)) {
        if (Adapter->NonPrimaryCpuVisibleShadowCount != 0u)
            Adapter->NonPrimaryCpuVisibleShadowCount--;
        if (Record->Allocation->Plan.explicit_cpu_sync != 0u &&
            Adapter->ExplicitCpuSyncShadowPageCount != 0u)
            Adapter->ExplicitCpuSyncShadowPageCount--;
    }
    if (Record->Page.cpu_authoritative != 0u)
        AgxwCpuAuthShadowRemoveLocked(Adapter, Record->Allocation);
    RtlZeroMemory(&Record->Lookup, sizeof(Record->Lookup));
}

static VOID AgxwMemoryShadowLookupPublishCommittedLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record)
{
    PAGXW_SHADOW_LOOKUP_ENTRY entry = &Record->Lookup;
    ULONG bucket = AgxwMemoryShadowLookupBucket(
        Adapter, Record->Backing.PhysicalPages[0]);

    RtlZeroMemory(entry, sizeof(*entry));
    entry->Allocation = Record->Allocation;
    entry->PageIndex = Record->PageIndex;
    entry->PhysicalAddress = Record->Backing.PhysicalPages[0];
    entry->Record = Record;
    Adapter->AllocationShadowLookupGeneration++;
    if (Adapter->AllocationShadowLookupGeneration == 0u)
        Adapter->AllocationShadowLookupGeneration++;
    entry->Generation = Adapter->AllocationShadowLookupGeneration;
    if (Record->UatLeafRefCount == 0u) {
        PAGXW_SHADOW_LOOKUP_ENTRY sib;

        for (sib = Adapter->AllocationShadowLookupBuckets[bucket];
             sib != NULL; sib = sib->Next) {
            if (sib->PhysicalAddress == entry->PhysicalAddress &&
                sib->Record != NULL) {
                Record->UatLeafRefCount =
                    ((PAGXW_ALLOCATION_FALLBACK_RECORD)sib->Record)
                        ->UatLeafRefCount;
                break;
            }
        }
    }
    entry->Next = Adapter->AllocationShadowLookupBuckets[bucket];
    Adapter->AllocationShadowLookupBuckets[bucket] = entry;
    Adapter->AllocationShadowLookupCount++;
    if (Record->Allocation != NULL &&
        AgxwAllocationShadowNeedsSourceCoherency(Record->Allocation)) {
        Adapter->NonPrimaryCpuVisibleShadowCount++;
        if (Record->Allocation->Plan.explicit_cpu_sync != 0u)
            Adapter->ExplicitCpuSyncShadowPageCount++;
    }
    if (Record->Page.cpu_authoritative != 0u)
        AgxwCpuAuthShadowAddLocked(Adapter, Record->Allocation, Record->PageIndex);
}

static VOID AgxwMemoryCopyShadowBytesCommittedLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record)
{
    SIZE_T subpage;
    PVOID source_mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &Record->Alias, 0u);

    if (source_mapping == NULL)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575836u, (ULONG_PTR)Adapter,
                     (ULONG_PTR)Record, 0x200u);

    KeFlushIoBuffers(Record->Backing.Mdl, TRUE, TRUE);
    if (Record->Alias.CacheType != MmCached) {
        KeFlushIoBuffers(Record->Alias.Mdl, TRUE, TRUE);
    }
    KeMemoryBarrier();
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        RtlCopyMemory(
            (PUCHAR)source_mapping + subpage * PAGE_SIZE,
            (PUCHAR)Record->Backing.CpuAddress + subpage * PAGE_SIZE,
            PAGE_SIZE);
    }
    if (Record->Alias.CacheType != MmCached) {
        KeFlushWriteBuffer();
        KeFlushIoBuffers(Record->Alias.Mdl, TRUE, TRUE);
    } else {
        KeFlushIoBuffers(Record->Alias.Mdl, FALSE, TRUE);
    }
    KeMemoryBarrier();
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, &Record->Alias, source_mapping, 0u);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowCopyOutBytes,
        (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
}

static VOID AgxwMemoryFallbackReleaseCommittedLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record)
{
    AgxwMemorySourceAliasRelease(&Record->Alias);
    RtlZeroMemory(&Record->Page, sizeof(Record->Page));
    Record->LastCopyInSyncEpoch = 0u;
    Record->UatLeafRefCount = 0u;
    (VOID)InterlockedExchange(&Record->DisplayReferenceCount, 0);
    if (!Record->TransactionReserve && Record->Allocation != NULL &&
        Record->Allocation->Plan.sparse_shadow != 0u) {
        AgxwMemoryFallbackReleaseSparseBackingLocked(
            Adapter, Record, AGXW_SHADOW_BACKING_RELEASE);
    }
    if (Record->TransactionReserve) {
        Record->Allocation = NULL;
        Record->PageIndex = 0u;
    }
    Record->State = 0u;
    (VOID)InterlockedDecrement(&Adapter->AllocationFallbackInUse);
}

_Use_decl_annotations_
VOID AgxwCommitAllocationLeafTransactionLocked(
    PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction)
{
    PAGXW_ADAPTER adapter;
    uint32_t index;

    if (Transaction == NULL || Transaction->Adapter == NULL)
        return;
    adapter = Transaction->Adapter;
    for (index = 0u; index < Transaction->PageCount; index++) {
        PAGXW_LEAF_TRANSACTION_PAGE plan = &Transaction->Page[index];
        PAGXW_ALLOCATION_FALLBACK_RECORD old_record = plan->OldRecord;
        PAGXW_ALLOCATION_FALLBACK_RECORD publish_record;
        struct ntasi_agx_bo_shadow_page *page =
            old_record != NULL ? &old_record->Page : NULL;

        if (plan->Action == AGXW_LEAF_TRANSACTION_REPLAY) {
            uint8_t old_auth = page->cpu_authoritative;
            uint8_t new_auth =
                old_record->Allocation->Plan.cpu_visible != 0u &&
                ((plan->DriverProtection & AGXW_VAPROT_USC) != 0u ||
                 (AgxwUsesAgx3Backend(adapter) && plan->ReadOnly)) ? 1u : 0u;
            page->cpu_authoritative = new_auth;
            if (old_auth == 0u && new_auth != 0u)
                AgxwCpuAuthShadowAddLocked(
                    adapter, old_record->Allocation, old_record->PageIndex);
            else if (old_auth != 0u && new_auth == 0u)
                AgxwCpuAuthShadowRemoveLocked(adapter, old_record->Allocation);
            continue;
        }
        if (plan->WasBound) {
            if (plan->OldDirty) {
                AgxwMemoryCopyShadowBytesCommittedLocked(
                    adapter, old_record);
                /* Phase 2 proved this exact live record is bound, dirty, and
                 * still has its canonical source alias.  Clearing the one
                 * ownership bit directly makes commit mechanically no-fail;
                 * calling the validating portable transition here would
                 * reintroduce a fallible operation after publication starts. */
                if (page->gpu_dirty != 0u) {
                    page->gpu_dirty = 0u;
                    (VOID)InterlockedDecrement(
                        &adapter->AllocationShadowDirtyPages);
                }
                if (plan->OldGpuAuth)
                    (VOID)InterlockedIncrement64(
                        &adapter->AllocationShadowGpuAuthPublishes);
            }
            AgxwMemoryShadowLookupRemoveCommittedLocked(
                adapter, old_record);
        }
        if (plan->Action == AGXW_LEAF_TRANSACTION_DIRECT) {
            if (plan->WasBound) {
                BOOLEAN non_primary = !AgxwAllocationOwnsCanonicalBacking(old_record->Allocation);
                uint32_t shadow_bucket = old_record->Allocation->ShadowBucketVmId;
                AgxwMemoryFallbackReleaseCommittedLocked(
                    adapter, old_record);
                (VOID)InterlockedDecrement(
                    &adapter->AllocationShadowBoundPages);
                if (non_primary) {
                    (VOID)InterlockedDecrement(
                        &adapter->AllocationNonPrimaryShadowBoundPages);
                    (VOID)InterlockedDecrement(
                        &adapter->AllocationNonPrimaryShadowPagesByVm[
                            shadow_bucket < AGXW_VM_CONTEXT_COUNT ? shadow_bucket : 0u]);
                }
            }
            continue;
        }

        publish_record = plan->PreparedRecord;
        if (plan->WasBound) {
            /* The allocation-owned backing is the stable live identity.  The
             * CPU staging slab protects the old bytes/source binding
             * until every fallible operation has completed.  Commit copies
             * the prepared bytes into that stable backing, then rebinds the
             * allocation record's own MDL/reservation to the prepared source
             * PFNs. The alias-only reserve never owns or publishes a GPU PA,
             * and its record-anchored resources never move. */
            if (old_record == NULL || old_record->TransactionReserve ||
                publish_record == NULL ||
                !publish_record->TransactionReserve ||
                old_record->Allocation != publish_record->Allocation ||
                old_record->PageIndex != publish_record->PageIndex) {
                KeBugCheckEx(
                    DRIVER_VERIFIER_DETECTED_VIOLATION,
                    0x41575832u, (ULONG_PTR)old_record,
                    (ULONG_PTR)publish_record, index);
            }
            RtlCopyMemory(
                old_record->Backing.CpuAddress,
                (PUCHAR)adapter->AllocationLeafTransactionStaging +
                    (SIZE_T)index * NTASI_AGX_BO_UAT_PAGE_SIZE,
                NTASI_AGX_BO_UAT_PAGE_SIZE);
            KeFlushIoBuffers(old_record->Backing.Mdl, FALSE, TRUE);
            KeMemoryBarrier();
            AgxwMemorySourceAliasAdoptCommitted(
                old_record->Allocation,
                publish_record->Page.source_pa,
                &old_record->Alias,
                &publish_record->Alias);
            old_record->Page = publish_record->Page;
            RtlZeroMemory(
                &publish_record->Page, sizeof(publish_record->Page));
            publish_record = old_record;
        } else {
            /* The allocation-owned record was admitted before publication,
             * but its bytes remain untouched until every group has prepared.
             * This final copy is no-fail and therefore preserves exact
             * rollback if a later alias bind/gather fails in phase 3.
             * When joining an already-live shared UMA slab, preserve its live
             * GPU bytes without overwriting from stale source PFNs. */
            if (!plan->SharedAliasExisting) {
                RtlCopyMemory(
                    publish_record->Backing.CpuAddress,
                    (PUCHAR)adapter->AllocationLeafTransactionStaging +
                        (SIZE_T)index * NTASI_AGX_BO_UAT_PAGE_SIZE,
                    NTASI_AGX_BO_UAT_PAGE_SIZE);
                KeFlushIoBuffers(publish_record->Backing.Mdl, FALSE, TRUE);
                KeMemoryBarrier();
            }
            if (publish_record->Allocation->Plan.sparse_shadow != 0u &&
                agxw_shadow_backing_transition(
                    &publish_record->BackingOwnership,
                    AGXW_SHADOW_BACKING_COMMIT) != AGXW_MEMORY_OK) {
                KeBugCheckEx(
                    DRIVER_VERIFIER_DETECTED_VIOLATION,
                    0x41575838u, (ULONG_PTR)publish_record,
                    publish_record->BackingOwnership,
                    AGXW_SHADOW_BACKING_COMMIT);
            }
        }
        publish_record->State = 2u;
        publish_record->LastCopyInSyncEpoch =
            adapter->AllocationShadowActiveCopyEpoch;
        AgxwMemoryShadowLookupPublishCommittedLocked(
            adapter, publish_record);
        if (plan->WasBound) {
            AgxwMemoryFallbackReleaseCommittedLocked(
                adapter, plan->PreparedRecord);
        }
        plan->PreparedRecord = NULL;
        if (!plan->WasBound) {
            (VOID)InterlockedIncrement(
                &adapter->AllocationShadowBoundPages);
            if (!AgxwAllocationOwnsCanonicalBacking(publish_record->Allocation)) {
                PAGXW_ALLOCATION sa = publish_record->Allocation;
                if (!sa->ShadowBucketLatched) {
                    sa->ShadowBucketVmId =
                        (sa->Plan.shareable == 0u && sa->OwnerVmId > 0u &&
                         sa->OwnerVmId < AGXW_VM_CONTEXT_COUNT)
                            ? sa->OwnerVmId
                            : 0u;
                    sa->ShadowBucketLatched = TRUE;
                }
                (VOID)InterlockedIncrement(
                    &adapter->AllocationNonPrimaryShadowBoundPages);
                (VOID)InterlockedIncrement(
                    &adapter->AllocationNonPrimaryShadowPagesByVm[sa->ShadowBucketVmId]);
            }
        }
        (VOID)InterlockedExchangeAdd64(
            &adapter->AllocationShadowCopyInBytes,
            (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
        if (adapter->AllocationShadowActiveCopyEpoch != 0u) {
            (VOID)InterlockedIncrement64(
                &adapter->AllocationShadowCopyInCandidatePages);
            (VOID)InterlockedIncrement64(
                &adapter->AllocationShadowCopyInUniquePages);
        }
    }
    AgxwAbortAllocationLeafTransactionLocked(Transaction);
}

/* DeviceLock is held. The physical address came from the exact VM's live UAT
 * leaf, whose PTE names one driver-owned native shadow. Matching that leaf is
 * the coherency ownership proof: it avoids the old adapter-global sweep that
 * copied every process (several GiB over a short DWM run) and could later
 * copy unrelated GPU output back over CPU-owned pages. */
BOOLEAN AgxwShadowSlabHasActiveGpuWriteLocked(
    const AGXW_ADAPTER *Adapter, uint64_t PhysicalAddress)
{
    PAGXW_SHADOW_LOOKUP_ENTRY entry;
    ULONG bucket;
    uint64_t page_base;

    if (Adapter == NULL || PhysicalAddress == 0u ||
        Adapter->AllocationShadowLookupBuckets == NULL ||
        Adapter->AllocationShadowLookupCapacity == 0u)
        return FALSE;
    page_base = PhysicalAddress &
                ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    bucket = AgxwMemoryShadowLookupBucket(Adapter, page_base);
    for (entry = Adapter->AllocationShadowLookupBuckets[bucket];
         entry != NULL; entry = entry->Next) {
        PAGXW_ALLOCATION_FALLBACK_RECORD rec;
        if (entry->PhysicalAddress != page_base || entry->Record == NULL)
            continue;
        rec = (PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record;
        if (rec->State == 2u &&
            (rec->Page.gpu_dirty != 0u || rec->NonPrimaryWriteRefs != 0u))
            return TRUE;
    }
    return FALSE;
}

NTSTATUS AgxwFindAllocationShadowPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut)
{
    PAGXW_SHADOW_LOOKUP_ENTRY entry;
    ULONG bucket;
    uint64_t page_base;

    if (AllocationOut != NULL)
        *AllocationOut = NULL;
    if (PageIndexOut != NULL)
        *PageIndexOut = 0u;
    if (Adapter == NULL || AllocationOut == NULL || PageIndexOut == NULL ||
        PhysicalAddress == 0u ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        Adapter->AllocationShadowLookupBuckets == NULL ||
        Adapter->AllocationShadowLookupCapacity == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    page_base = PhysicalAddress &
                ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    bucket = AgxwMemoryShadowLookupBucket(Adapter, page_base);
    for (entry = Adapter->AllocationShadowLookupBuckets[bucket];
         entry != NULL && entry->PhysicalAddress != page_base;
         entry = entry->Next) {
    }
    if (entry == NULL)
        return STATUS_NOT_FOUND;
    if (!AgxwAllocationValid(entry->Allocation, Adapter) ||
        entry->PageIndex >= entry->Allocation->ShadowPageCount ||
        entry->Record == NULL ||
        ((PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record)->State != 2u ||
        ((PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record)->Allocation !=
            entry->Allocation ||
        ((PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record)->PageIndex !=
            entry->PageIndex ||
        ((PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record)
                ->Backing.PhysicalPages == NULL ||
        ((PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record)
                ->Backing.PhysicalPages[0] != page_base) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    *AllocationOut = entry->Allocation;
    *PageIndexOut = entry->PageIndex;
    return STATUS_SUCCESS;
}

/* Resolve a physical page to its owning shadow allocation WITHOUT copying.
 *
 * The per-submit read set walks pages in VA order, which is also allocation
 * page order, so the caller can use this to group consecutive pages of one
 * allocation into a single batched copy instead of paying a map and a
 * TLB-shootdown unmap for each of them. STATUS_NOT_FOUND still means "this is
 * a direct leaf", exactly as the copying path reports it. */
NTSTATUS AgxwLookupAllocationShadowPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut)
{
    return AgxwLookupAllocationShadowPhysicalCachedLocked(
        Adapter, PhysicalAddress, NULL, NULL, NULL,
        AllocationOut, PageIndexOut);
}

static NTSTATUS AgxwSubmissionShadowOwnerValidateLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    const struct agxw_submit_owner_resolution *Owner,
    PAGXW_ALLOCATION *AllocationOut, SIZE_T *PageIndexOut)
{
    PAGXW_ALLOCATION allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    uint64_t physical;

    if (AllocationOut != NULL)
        *AllocationOut = NULL;
    if (PageIndexOut != NULL)
        *PageIndexOut = 0u;
    if (Adapter == NULL || PhysicalAddress == 0u || Owner == NULL ||
        AllocationOut == NULL || PageIndexOut == NULL ||
        Owner->kind != AGXW_SUBMIT_OWNER_SHADOW ||
        Owner->allocation_identity == 0u || Owner->generation == 0u)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    allocation = (PAGXW_ALLOCATION)Owner->allocation_identity;
    if (!AgxwAllocationValid(allocation, Adapter) ||
        Owner->page_index >= allocation->ShadowPageCount)
        return STATUS_RETRY;
    record = AgxwMemoryFallbackAtLocked(allocation, Owner->page_index);
    if (record == NULL || record->Lookup.Allocation != allocation ||
        record->Lookup.PageIndex != Owner->page_index ||
        record->Lookup.PhysicalAddress != physical ||
        record->Lookup.Generation != Owner->generation)
        return STATUS_RETRY;
    if (record->State != 2u || record->Allocation != allocation ||
        record->PageIndex != Owner->page_index ||
        record->Backing.PhysicalPages == NULL ||
        record->Backing.PhysicalPages[0] != physical ||
        record->Page.bound == 0u ||
        record->Page.source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return STATUS_INVALID_DEVICE_STATE;
    *AllocationOut = allocation;
    *PageIndexOut = Owner->page_index;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwLookupAllocationShadowPhysicalCachedLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    struct agxw_submit_resolution_cache *ResolutionCache,
    const struct agxw_submit_va_resolution *Resolution,
    const struct agxw_submit_resolution_token *Token,
    AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut)
{
    struct agxw_submit_owner_resolution owner;
    PAGXW_ALLOCATION allocation = NULL;
    SIZE_T page_index = 0u;
    uint64_t physical;
    NTSTATUS status;
    int cache_result;
    enum agxw_submit_owner_cache_action cache_action;
    enum agxw_submit_owner_shadow_validation shadow_validation;
    BOOLEAN owner_publication_allowed = TRUE;

    if (AllocationOut != NULL)
        *AllocationOut = NULL;
    if (PageIndexOut != NULL)
        *PageIndexOut = 0u;
    if (Adapter == NULL || PhysicalAddress == 0u ||
        AllocationOut == NULL || PageIndexOut == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    RtlZeroMemory(&owner, sizeof(owner));
    if (ResolutionCache != NULL && ResolutionCache->storage != NULL) {
        if (Resolution == NULL || Token == NULL ||
            Resolution->walk_status != NTASI_AGX_UAT_OK ||
            Resolution->physical != physical)
            return STATUS_INVALID_PARAMETER;
        cache_result = agxw_submit_resolution_lookup_owner(
            ResolutionCache, Resolution, Token, &owner);
        shadow_validation = AGXW_SUBMIT_OWNER_SHADOW_NOT_APPLICABLE;
        status = STATUS_SUCCESS;
        if (cache_result == AGXW_SUBMIT_RESOLUTION_HIT &&
            owner.kind == AGXW_SUBMIT_OWNER_SHADOW) {
            status = AgxwSubmissionShadowOwnerValidateLocked(
                Adapter, physical, &owner, AllocationOut, PageIndexOut);
            shadow_validation = NT_SUCCESS(status)
                                    ? AGXW_SUBMIT_OWNER_SHADOW_VALID
                                    : status == STATUS_RETRY
                                          ? AGXW_SUBMIT_OWNER_SHADOW_STALE
                                          : AGXW_SUBMIT_OWNER_SHADOW_INVALID;
        }
        cache_action = agxw_submit_owner_cache_resolve_action(
            cache_result, &owner,
            Adapter->AllocationShadowLookupGeneration,
            shadow_validation);
        if (cache_action == AGXW_SUBMIT_OWNER_CACHE_DIRECT)
            return STATUS_NOT_FOUND;
        if (cache_action == AGXW_SUBMIT_OWNER_CACHE_SHADOW)
            return STATUS_SUCCESS;
        if (cache_action == AGXW_SUBMIT_OWNER_CACHE_RETRY)
            return STATUS_RETRY;
        if (cache_action == AGXW_SUBMIT_OWNER_CACHE_ERROR) {
            return cache_result == AGXW_SUBMIT_RESOLUTION_HIT &&
                           owner.kind == AGXW_SUBMIT_OWNER_SHADOW
                       ? status
                       : STATUS_INVALID_DEVICE_STATE;
        }
        if (cache_result == AGXW_SUBMIT_RESOLUTION_HIT) {
            /* Only a generation-qualified proof that became stale is
             * demoted to the exact registry. Contradictions and malformed
             * cache results were handled above and remain fail-closed. */
            ResolutionCache->owner_stale++;
            owner_publication_allowed = FALSE;
            cache_result = AGXW_SUBMIT_RESOLUTION_MISS;
        }
    }
    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, physical, &allocation, &page_index);
    if (status == STATUS_NOT_FOUND) {
        if (owner_publication_allowed && ResolutionCache != NULL &&
            ResolutionCache->storage != NULL) {
            owner.generation = Adapter->AllocationShadowLookupGeneration;
            owner.kind = AGXW_SUBMIT_OWNER_DIRECT;
            cache_result = agxw_submit_resolution_publish_owner(
                ResolutionCache, Resolution, Token, &owner);
            if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE)
                return STATUS_RETRY;
            if (cache_result != AGXW_SUBMIT_RESOLUTION_HIT &&
                cache_result != AGXW_SUBMIT_RESOLUTION_MISS)
                return STATUS_INVALID_DEVICE_STATE;
        }
        return STATUS_NOT_FOUND;
    }
    if (!NT_SUCCESS(status))
        return status;
    {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(allocation, page_index);

        /* AgxwFindAllocationShadowPhysicalLocked already validated the live
         * shadow binding. Only capture the generation-qualified identity
         * needed by a later cache hit; the consumer retains its unchanged
         * full record validation. */
        if (record == NULL || record->Lookup.Allocation != allocation ||
            record->Lookup.PageIndex != page_index ||
            record->Lookup.PhysicalAddress != physical ||
            record->Lookup.Generation == 0u)
            return STATUS_INVALID_DEVICE_STATE;
        owner.allocation_identity = (uintptr_t)allocation;
        owner.page_index = page_index;
        owner.generation = record->Lookup.Generation;
        owner.kind = AGXW_SUBMIT_OWNER_SHADOW;
    }
    *AllocationOut = allocation;
    *PageIndexOut = page_index;
    if (owner_publication_allowed && ResolutionCache != NULL &&
        ResolutionCache->storage != NULL) {
        cache_result = agxw_submit_resolution_publish_owner(
            ResolutionCache, Resolution, Token, &owner);
        if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE)
            return STATUS_RETRY;
        if (cache_result != AGXW_SUBMIT_RESOLUTION_HIT &&
            cache_result != AGXW_SUBMIT_RESOLUTION_MISS)
            return STATUS_INVALID_DEVICE_STATE;
    }
    return STATUS_SUCCESS;
}

/* Does this page need a source->shadow copy right now?
 *
 * Split out of the per-page sync so a caller can group consecutive pages that
 * all need one and copy them through a single mapping. The predicate is
 * exactly the set of early-outs the per-page path already had, in the same
 * order, so a page this declines is a page that path would have declined. */
static BOOLEAN AgxwAllocationShadowPageNeedsGpuCopyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation, SIZE_T PageIndex,
    BOOLEAN AccountSameSyncSkip)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD record =
        AgxwMemoryFallbackAtLocked(Allocation, PageIndex);
    PAGXW_KERNEL_ALLOCATION backing;

    if (Adapter == NULL || record == NULL || record->Page.bound == 0u ||
        record->Page.source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return FALSE;
    if (InterlockedCompareExchange(&Allocation->DestroyPending, 0, 0) != 0)
        return FALSE;
    if (record->Page.gpu_dirty != 0u)
        return FALSE;
    if (AgxwAllocationOwnsCanonicalBacking(Allocation))
        return FALSE;
    if (AgxwAllocationShadowGpuAuthoritative(
            Adapter, Allocation, &record->Page)) {
        (VOID)InterlockedIncrement64(
            &Adapter->AllocationShadowGpuAuthCopyInSkips);
        return FALSE;
    }
    if (!AgxwMemorySourceAliasMatches(&record->Alias, record->Page.source_pa))
        return FALSE;
    backing = AgxwMemoryShadowBackingAt(Allocation, PageIndex);
    if (backing == NULL || backing->CpuAddress == NULL ||
        backing->Mdl == NULL) {
        return FALSE;
    }
    if (Allocation->Plan.shareable != 0u && backing->PhysicalPages != NULL &&
        AgxwShadowSlabHasActiveGpuWriteLocked(Adapter, backing->PhysicalPages[0])) {
        return FALSE;
    }
    if (agxw_shadow_copy_epoch_is_duplicate(
            Adapter->AllocationShadowActiveCopyEpoch,
            record->LastCopyInSyncEpoch) != 0) {
        if (AccountSameSyncSkip) {
            (VOID)InterlockedIncrement64(
                &Adapter->AllocationShadowCopyInCandidatePages);
            (VOID)InterlockedIncrement64(
                &Adapter->AllocationShadowCopyInSameSyncSkips);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AllocationShadowCopyInSameSyncSkipBytes,
                (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
        }
        return FALSE;
    }
    return TRUE;
}

_Use_decl_annotations_
VOID AgxwDiscardShadowCopyInQueueLocked(PAGXW_ADAPTER Adapter)
{
    ULONG count;
    ULONG i;

    if (Adapter == NULL || Adapter->ShadowCopyInQueue == NULL ||
        Adapter->ShadowCopyInQueueCount == 0u) {
        if (Adapter != NULL)
            Adapter->ShadowCopyInQueueCount = 0u;
        return;
    }
    count = Adapter->ShadowCopyInQueueCount;
    Adapter->ShadowCopyInQueueCount = 0u;
    for (i = 0u; i < count; i++) {
        PAGXW_ALLOCATION alloc = Adapter->ShadowCopyInQueue[i].Allocation;
        SIZE_T page_index = Adapter->ShadowCopyInQueue[i].PageIndex;
        if (alloc != NULL && alloc->FallbackRecords != NULL &&
            page_index < alloc->ShadowPageCount) {
            alloc->FallbackRecords[page_index].LastCopyInSyncEpoch = 0u;
        }
    }
}

static VOID AgxwClearShadowCopyInEpochsLocked(
    PAGXW_SHADOW_COPY_IN_ITEM Items, ULONG StartIndex, ULONG Count)
{
    ULONG i;

    for (i = StartIndex; i < Count; i++) {
        PAGXW_ALLOCATION alloc = Items[i].Allocation;
        SIZE_T page_index = Items[i].PageIndex;
        if (alloc != NULL && alloc->FallbackRecords != NULL &&
            page_index < alloc->ShadowPageCount) {
            alloc->FallbackRecords[page_index].LastCopyInSyncEpoch = 0u;
        }
    }
}

/* Flush all scattered shadow pages queued during the current submit epoch in
 * ONE source-only reserved mapping (no BackingMapping map/unmap, no
 * KeFlushIoBuffers cross-CPU IPIs on ARM64). Each 16 KiB slice is copied
 * straight into its permanently mapped Backing.CpuAddress with 128-byte
 * unrolled ldp/stp and cleaned locally to PoC via hardware-broadcast DC CVAC
 * while still hot in L1D, followed by one DSB SY and one TLB unmap. */
_Use_decl_annotations_
NTSTATUS AgxwFlushShadowCopyInQueueLocked(PAGXW_ADAPTER Adapter)
{
    PAGXW_SHADOW_COPY_IN_ITEM items;
    ULONG count;
    MEMORY_CACHING_TYPE cache;
    ULONG i;
    BOOLEAN can_batch;

    if (Adapter == NULL || Adapter->ShadowCopyInQueueCount == 0u)
        return STATUS_SUCCESS;
    if (Adapter->ShadowCopyInQueue == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    items = Adapter->ShadowCopyInQueue;
    count = Adapter->ShadowCopyInQueueCount;
    cache = Adapter->ShadowCopyInQueueCache;
    Adapter->ShadowCopyInQueueCount = 0u;

    (VOID)InterlockedIncrement64(&Adapter->ShadowCopyInFlushes);
    (VOID)InterlockedExchangeAdd64(&Adapter->ShadowCopyInQueuedPages,
                                   (LONG64)count);

    can_batch =
        count >= 2u &&
        Adapter->AllocationSourceAliasBatchScratch != NULL &&
        Adapter->AllocationSourceAliasBatchMdl != NULL &&
        Adapter->AllocationSourceAliasBatchPageCapacity >= count;

    if (can_batch) {
        for (i = 0u; i < count; i++) {
            PAGXW_ALLOCATION alloc = items[i].Allocation;
            SIZE_T page_index = items[i].PageIndex;
            PAGXW_ALLOCATION_FALLBACK_RECORD rec;
            PAGXW_KERNEL_ALLOCATION backing;

            if (alloc == NULL || alloc->FallbackRecords == NULL ||
                page_index >= alloc->ShadowPageCount) {
                can_batch = FALSE;
                break;
            }
            rec = &alloc->FallbackRecords[page_index];
            backing = AgxwMemoryShadowBackingAt(alloc, page_index);
            if (rec->Alias.Mdl == NULL ||
                (rec->Alias.Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0 ||
                rec->Alias.CacheType != cache ||
                MmGetMdlByteCount(rec->Alias.Mdl) !=
                    NTASI_AGX_BO_UAT_PAGE_SIZE ||
                MmGetMdlByteOffset(rec->Alias.Mdl) != 0u ||
                backing == NULL || backing->CpuAddress == NULL ||
                backing->Mdl == NULL) {
                can_batch = FALSE;
                break;
            }
        }
    }

    if (can_batch) {
        PMDL batch_mdl = Adapter->AllocationSourceAliasBatchMdl;
        SIZE_T byte_count = (SIZE_T)count * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
        PPFN_NUMBER source_pfns;
        AGXW_ALLOCATION_SOURCE_ALIAS batch_alias;
        PVOID source_mapping;

        MmInitializeMdl(batch_mdl, NULL, (ULONG)byte_count);
        source_pfns = MmGetMdlPfnArray(batch_mdl);
        for (i = 0u; i < count; i++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD rec =
                &items[i].Allocation->FallbackRecords[items[i].PageIndex];
            RtlCopyMemory(
                &source_pfns[(SIZE_T)i * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
                MmGetMdlPfnArray(rec->Alias.Mdl),
                (SIZE_T)NTASI_AGX_BO_SHADOW_MAX_SUBPAGES * sizeof(PFN_NUMBER));
        }
        batch_mdl->MdlFlags |= MDL_PAGES_LOCKED;
        RtlZeroMemory(&batch_alias, sizeof(batch_alias));
        batch_alias.Mdl = batch_mdl;
        batch_alias.CacheType = cache;

        source_mapping = AgxwMemorySourceAliasMapLocked(
            Adapter, &batch_alias, AGXW_SOURCE_ALIAS_BATCH_SLOT);
        if (source_mapping != NULL) {
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
            /* CPU-to-CPU reads of MmCached source pages snoop all cores' L1/L2
             * caches in the Inner Shareable domain; only the destination shadow
             * backing needs DC CVAC to PoC (done inside AgxwShadowCopySlice). */
            if (cache == MmCached)
                __dmb(_ARM64_BARRIER_ISH);
            else
                __dsb(_ARM64_BARRIER_SY);
            if (cache != MmCached && count >= 12u &&
                Adapter->ShadowCopyWorkers != NULL &&
                Adapter->ShadowCopyWorkers->HelperCount != 0u) {
                PAGXW_SHADOW_COPY_WORKERS w = Adapter->ShadowCopyWorkers;
                ULONG active = w->HelperCount;
                if (active + 1u > count / 2u)
                    active = (count / 2u) > 1u ? (count / 2u - 1u) : 1u;
                ULONG total_threads = active + 1u;
                ULONG base_chunk = count / total_threads;
                ULONG rem = count % total_threads;
                ULONG cursor = base_chunk + (rem > 0u ? 1u : 0u);
                ULONG caller_end = cursor;

                w->SourceMapping = (const UCHAR *)source_mapping;
                w->Items = items;
                (VOID)InterlockedExchange(&w->Remaining, (LONG)active);
                for (ULONG h = 0u; h < active; h++) {
                    ULONG len = base_chunk + ((h + 1u) < rem ? 1u : 0u);
                    w->SliceStart[h] = cursor;
                    cursor += len;
                    w->SliceEnd[h] = cursor;
                    (VOID)KeSetEvent(&w->WakeEvents[h], IO_NO_INCREMENT, FALSE);
                }
                AgxwShadowCopySlice((const UCHAR *)source_mapping, items,
                                    0u, caller_end);
                (VOID)KeWaitForSingleObject(&w->DoneEvent, Executive,
                                            KernelMode, FALSE, NULL);
            } else {
                AgxwShadowCopySlice((const UCHAR *)source_mapping, items,
                                    0u, count);
            }
            __dsb(_ARM64_BARRIER_SY);
#else
            if (cache == MmCached)
                KeFlushIoBuffers(batch_mdl, FALSE, TRUE);
            KeMemoryBarrier();
            AgxwShadowCopySlice((const UCHAR *)source_mapping, items,
                                0u, count);
            KeMemoryBarrier();
#endif
            AgxwMemorySourceAliasUnmapLocked(
                Adapter, &batch_alias, source_mapping,
                AGXW_SOURCE_ALIAS_BATCH_SLOT);
            batch_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;

            (VOID)InterlockedIncrement(&Adapter->AllocationSourceAliasBatchMaps);
            (VOID)InterlockedExchangeAdd(
                &Adapter->AllocationSourceAliasBatchMappedPages, (LONG)count);
            if ((LONG)count > InterlockedCompareExchange(
                                  &Adapter->AllocationSourceAliasBatchLargestRun,
                                  0, 0)) {
                (VOID)InterlockedExchange(
                    &Adapter->AllocationSourceAliasBatchLargestRun,
                    (LONG)count);
            }
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AllocationShadowCopyInBytes, (LONG64)byte_count);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AllocationShadowCopyInUniquePages, (LONG64)count);
            return STATUS_SUCCESS;
        }

        batch_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
        (VOID)InterlockedIncrement(
            &Adapter->AllocationSourceAliasBatchMapFailures);
        (VOID)InterlockedIncrement64(&Adapter->ShadowCopyInBatchFallbacks);
    }

    /* Single-page fast path (count == 1) or defensive fallback if the batch
     * window could not be mapped. */
    for (i = 0u; i < count; i++) {
        PAGXW_ALLOCATION alloc = items[i].Allocation;
        SIZE_T page_index = items[i].PageIndex;
        PAGXW_ALLOCATION_FALLBACK_RECORD rec;
        PAGXW_KERNEL_ALLOCATION backing;
        NTSTATUS status;

        if (alloc == NULL || alloc->FallbackRecords == NULL ||
            page_index >= alloc->ShadowPageCount) {
            AgxwClearShadowCopyInEpochsLocked(items, i, count);
            return STATUS_INVALID_DEVICE_STATE;
        }
        rec = &alloc->FallbackRecords[page_index];
        backing = AgxwMemoryShadowBackingAt(alloc, page_index);
        status = AgxwMemoryCopySourceIntoShadowLocked(
            Adapter, &rec->Alias, rec->Page.source_pa, backing);
        if (!NT_SUCCESS(status)) {
            AgxwClearShadowCopyInEpochsLocked(items, i, count);
            return status;
        }
        (VOID)InterlockedIncrement64(
            &Adapter->AllocationShadowCopyInUniquePages);
    }
    return STATUS_SUCCESS;
}

/* Copy a run of shadow pages for GPU consumption.
 *
 * Inside an active submit copy epoch, pages are appended to the adapter-wide
 * gather queue (ShadowCopyInQueue) so isolated 1-page shadows, gaps across
 * direct pages, and cross-allocation boundaries are ALL coalesced into a
 * single source-only reserved mapping (512 pages / 8 MiB per flush) instead of
 * firing hundreds of multi-CPU TLB shootdowns per submit. Outside a submit
 * epoch, consecutive runs copy immediately through the same source-only path. */
NTSTATUS AgxwSyncAllocationShadowRunForGpuLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T FirstPage, SIZE_T PageCount)
{
    SIZE_T limit;
    SIZE_T index;

    if (Adapter == NULL || Allocation == NULL || PageCount == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (FirstPage >= Allocation->ShadowPageCount ||
        PageCount > Allocation->ShadowPageCount - FirstPage)
        return STATUS_INVALID_PARAMETER;
    limit = FirstPage + PageCount;

    if (Adapter->AllocationShadowActiveCopyEpoch != 0u &&
        Adapter->ShadowCopyInQueue != NULL &&
        Adapter->ShadowCopyInQueueCapacity != 0u) {
        for (index = FirstPage; index < limit; index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD rec;

            if (!AgxwAllocationShadowPageNeedsGpuCopyLocked(
                    Adapter, Allocation, index, TRUE))
                continue;
            rec = &Allocation->FallbackRecords[index];
            if (Adapter->ShadowCopyInQueueCount != 0u &&
                (Adapter->ShadowCopyInQueueCount >=
                     Adapter->ShadowCopyInQueueCapacity ||
                 Adapter->ShadowCopyInQueueCache != rec->Alias.CacheType)) {
                NTSTATUS status = AgxwFlushShadowCopyInQueueLocked(Adapter);
                if (!NT_SUCCESS(status))
                    return status;
            }
            if (Adapter->ShadowCopyInQueueCount == 0u)
                Adapter->ShadowCopyInQueueCache = rec->Alias.CacheType;
            rec->LastCopyInSyncEpoch = Adapter->AllocationShadowActiveCopyEpoch;
            (VOID)InterlockedIncrement64(
                &Adapter->AllocationShadowCopyInCandidatePages);
            Adapter->ShadowCopyInQueue[Adapter->ShadowCopyInQueueCount]
                .Allocation = Allocation;
            Adapter->ShadowCopyInQueue[Adapter->ShadowCopyInQueueCount]
                .PageIndex = index;
            Adapter->ShadowCopyInQueueCount++;
        }
        return STATUS_SUCCESS;
    }

    for (index = FirstPage; index < limit;) {
        AGXW_SOURCE_ALIAS_BATCH batch;
        BOOLEAN usable = TRUE;
        SIZE_T run_end;
        SIZE_T run;
        SIZE_T byte_count;

        if (!AgxwAllocationShadowPageNeedsGpuCopyLocked(
                Adapter, Allocation, index, TRUE)) {
            index++;
            continue;
        }
        run_end = index + 1u;
        while (run_end < limit &&
               AgxwAllocationShadowPageNeedsGpuCopyLocked(
                   Adapter, Allocation, run_end, FALSE))
            run_end++;
        if (run_end - index < 2u) {
            NTSTATUS status = AgxwMemoryCopySourceToShadowPageLocked(
                Adapter, Allocation, index);

            if (!NT_SUCCESS(status))
                return status;
            index = run_end;
            continue;
        }
        run = AgxwMemorySourceAliasBatchMapLocked(
            Adapter, Allocation->FallbackRecords, index, run_end,
            &batch, &usable);
        if (run < 2u) {
            NTSTATUS status;

            if (run != 0u)
                AgxwMemorySourceAliasBatchUnmapLocked(&batch);
            /* The batch refused this page's shape; the single-page window
             * still handles it. */
            status = AgxwMemoryCopySourceToShadowPageLocked(
                Adapter, Allocation, index);
            if (!NT_SUCCESS(status))
                return status;
            index++;
            continue;
        }
        byte_count = run * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
        if (Adapter->AllocationShadowActiveCopyEpoch != 0u) {
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AllocationShadowCopyInCandidatePages,
                (LONG64)run);
        }
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
        if (batch.Alias.CacheType == MmCached)
            __dmb(_ARM64_BARRIER_ISH);
        else
            __dsb(_ARM64_BARRIER_SY);
        for (SIZE_T p = 0u; p < run; p++) {
            PAGXW_KERNEL_ALLOCATION b =
                AgxwMemoryShadowBackingAt(Allocation, index + p);
            AgxwShadowCopy16K(
                (PUCHAR)b->CpuAddress,
                (const UCHAR *)batch.Mapping +
                    p * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE);
            if (b->CacheType == MmCached)
                AgxwShadowCleanPageNoDsb(b->CpuAddress);
        }
        __dsb(_ARM64_BARRIER_SY);
#else
        if (batch.Alias.CacheType == MmCached)
            KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(batch.BackingMapping, batch.Mapping, byte_count);
        KeMemoryBarrier();
        if (batch.BackingAlias.CacheType == MmCached)
            KeFlushIoBuffers(batch.BackingMdl, FALSE, TRUE);
        KeMemoryBarrier();
#endif
        AgxwMemorySourceAliasBatchUnmapLocked(&batch);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->AllocationShadowCopyInBytes, (LONG64)byte_count);
        if (Adapter->AllocationShadowActiveCopyEpoch != 0u) {
            SIZE_T copied_page;

            for (copied_page = index;
                 copied_page < index + run; copied_page++) {
                Allocation->FallbackRecords[copied_page]
                    .LastCopyInSyncEpoch =
                        Adapter->AllocationShadowActiveCopyEpoch;
            }
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AllocationShadowCopyInUniquePages,
                (LONG64)run);
        }
        index += run;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwSyncAllCpuAuthShadowsForGpuLocked(
    PAGXW_ADAPTER Adapter, uint32_t VmId, BOOLEAN SyncExplicit)
{
    PAGXW_ALLOCATION alloc;
    HANDLE submit_kmd_process = NULL;
    LONG64 cand_before;
    LONG64 skip_before;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_SUCCESS;
    if (Adapter->CpuAuthShadowPageCount == 0u &&
        (!SyncExplicit || Adapter->NonPrimaryCpuVisibleShadowCount == 0u))
        return STATUS_SUCCESS;
    cand_before = Adapter->AllocationShadowCopyInCandidatePages;
    skip_before = Adapter->AllocationShadowCopyInSameSyncSkips;
    if (VmId > 0u && VmId < AGXW_VM_CONTEXT_COUNT &&
        Adapter->UserDevices[VmId] != NULL) {
        submit_kmd_process = Adapter->UserDevices[VmId]->KmdProcess;
    }
    for (alloc = Adapter->CpuAuthShadowHead; alloc != NULL;
         alloc = alloc->CpuAuthShadowNext) {
        SIZE_T limit;
        SIZE_T idx;

        if (!AgxwAllocationValid(alloc, Adapter) ||
            InterlockedCompareExchange(&alloc->DestroyPending, 0, 0) != 0 ||
            alloc->CpuAuthShadowCount == 0u ||
            alloc->FallbackRecords == NULL ||
            alloc->CpuAuthShadowMaxPage >= alloc->ShadowPageCount ||
            alloc->CpuAuthShadowMinPage > alloc->CpuAuthShadowMaxPage)
            continue;
        if (!SyncExplicit && alloc->Plan.explicit_cpu_sync != 0u)
            continue;
        /* Keep cross-process shareable allocations and same-process multi-device
         * allocations coherent across devices (DWM/Explorer/WinUI), while
         * isolating VM-private and other-process private allocations so one
         * process never stalls or touches another process's private buffers. */
        if (VmId != 0u && alloc->Plan.shareable == 0u) {
            if (alloc->Plan.vm_private != 0u &&
                alloc->OwnerVmId != 0u &&
                alloc->OwnerVmId != VmId)
                continue;
            if (submit_kmd_process != NULL &&
                alloc->OwnerKmdProcess != NULL &&
                alloc->OwnerKmdProcess != submit_kmd_process)
                continue;
        }
        limit = alloc->CpuAuthShadowMaxPage + 1u;
        idx = alloc->CpuAuthShadowMinPage;
        while (idx < limit) {
            PAGXW_ALLOCATION_FALLBACK_RECORD r = &alloc->FallbackRecords[idx];
            SIZE_T run_end;
            NTSTATUS status;

            if (r->State != 2u || r->Page.bound == 0u ||
                r->Page.cpu_authoritative == 0u) {
                idx++;
                continue;
            }
            run_end = idx + 1u;
            while (run_end < limit) {
                PAGXW_ALLOCATION_FALLBACK_RECORD rn =
                    &alloc->FallbackRecords[run_end];
                if (rn->State != 2u || rn->Page.bound == 0u ||
                    rn->Page.cpu_authoritative == 0u)
                    break;
                run_end++;
            }
            status = AgxwSyncAllocationShadowRunForGpuLocked(
                Adapter, alloc, idx, run_end - idx);
            if (!NT_SUCCESS(status))
                return status;
            idx = run_end;
        }
    }
    if (SyncExplicit && Adapter->NonPrimaryCpuVisibleShadowCount != 0u &&
        Adapter->AllocationShadowLookupBuckets != NULL &&
        Adapter->AllocationShadowLookupCapacity != 0u) {
        ULONG pass;

        /* Group by source alias cache type (MmCached first, then WC/other) so
         * the gather queue coalesces into 512-page (8 MiB) batches instead of
         * flushing on every WB<->WC transition across physical-address hash
         * buckets. */
        for (pass = 0u; pass < 2u; pass++) {
            BOOLEAN want_cached = (pass == 0u);
            ULONG bucket;

            for (bucket = 0u; bucket < Adapter->AllocationShadowLookupCapacity;
                 bucket++) {
                PAGXW_SHADOW_LOOKUP_ENTRY entry;

                for (entry = Adapter->AllocationShadowLookupBuckets[bucket];
                     entry != NULL; entry = entry->Next) {
                    PAGXW_ALLOCATION_FALLBACK_RECORD r =
                        (PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record;
                    PAGXW_ALLOCATION a = entry->Allocation;
                    NTSTATUS status;

                    if (r == NULL || a == NULL || !AgxwAllocationValid(a, Adapter) ||
                        InterlockedCompareExchange(&a->DestroyPending, 0, 0) != 0 ||
                        r->State != 2u || r->Page.bound == 0u ||
                        r->Page.cpu_authoritative != 0u ||
                        !AgxwCpuAuthShadowEligible(a) ||
                        (r->Alias.CacheType == MmCached) != want_cached)
                        continue;
                    if (VmId != 0u && a->Plan.shareable == 0u) {
                        if (a->Plan.vm_private != 0u && a->OwnerVmId != 0u &&
                            a->OwnerVmId != VmId)
                            continue;
                        if (submit_kmd_process != NULL &&
                            a->OwnerKmdProcess != NULL &&
                            a->OwnerKmdProcess != submit_kmd_process)
                            continue;
                    }
                    status = AgxwSyncAllocationShadowRunForGpuLocked(
                        Adapter, a, r->PageIndex, 1u);
                    if (!NT_SUCCESS(status))
                        return status;
                }
            }
        }
    }
    {
        LONG64 new_pages =
            (Adapter->AllocationShadowCopyInCandidatePages - cand_before) -
            (Adapter->AllocationShadowCopyInSameSyncSkips - skip_before);
        if (new_pages > 0) {
            (VOID)InterlockedExchangeAdd64(
                &Adapter->ShadowCopyInCpuAuthPages, new_pages);
        }
    }
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwSortedU64Contains(
    const uint64_t *Values, ULONG Count, uint64_t Needle)
{
    ULONG low = 0u;
    ULONG high = Count;

    while (low < high) {
        ULONG mid = low + (high - low) / 2u;

        if (Values[mid] == Needle)
            return TRUE;
        if (Values[mid] < Needle)
            low = mid + 1u;
        else
            high = mid;
    }
    return FALSE;
}

static VOID AgxwReleaseOneShadowRecordLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION_FALLBACK_RECORD Record,
    BOOLEAN AllowCopyBack)
{
    PAGXW_ALLOCATION alloc;

    if (Adapter == NULL || Record == NULL || Record->State != 2u)
        return;
    alloc = Record->Allocation;
    if (alloc == NULL || AgxwAllocationOwnsCanonicalBacking(alloc))
        return;
    if (InterlockedCompareExchange(&Record->DisplayReferenceCount, 0, 0) != 0 ||
        Record->NonPrimaryWriteRefs != 0u)
        return;
    if (Record->Page.gpu_dirty != 0u) {
        if (InterlockedCompareExchange(&alloc->DestroyPending, 0, 0) == 0) {
            if (!AllowCopyBack ||
                KeGetCurrentIrql() != PASSIVE_LEVEL ||
                Record->Alias.Mdl == NULL ||
                (Record->Alias.Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0) {
                /* Never silently discard GPU-rendered shadow bytes for a live
                 * allocation; keep the record until UnmapApertureSegment or
                 * DestroyAllocation copies it back or tears it down. */
                return;
            }
            AgxwMemoryCopyShadowBytesCommittedLocked(Adapter, Record);
        }
        Record->Page.gpu_dirty = 0u;
        (VOID)InterlockedDecrement(&Adapter->AllocationShadowDirtyPages);
    }
    AgxwMemoryShadowLookupRemoveCommittedLocked(Adapter, Record);
    if (Record->Page.bound != 0u) {
        uint32_t sb = alloc->ShadowBucketVmId < AGXW_VM_CONTEXT_COUNT
                          ? alloc->ShadowBucketVmId : 0u;
        (VOID)InterlockedDecrement(&Adapter->AllocationShadowBoundPages);
        (VOID)InterlockedDecrement(&Adapter->AllocationNonPrimaryShadowBoundPages);
        (VOID)InterlockedDecrement(&Adapter->AllocationNonPrimaryShadowPagesByVm[sb]);
    }
    AgxwMemoryFallbackReleaseCommittedLocked(Adapter, Record);
}

static PAGXW_PROCESS AgxwShadowLeafOwnerProcessLocked(
    PAGXW_ADAPTER Adapter, HANDLE OwnerProcess)
{
    PAGXW_PROCESS proc = (PAGXW_PROCESS)OwnerProcess;
    if (proc != NULL && proc->Magic == AGXW_PROCESS_MAGIC &&
        proc->Adapter == Adapter)
        return proc;
    return NULL;
}

static VOID AgxwShadowLeafOwnerAccountLocked(
    PAGXW_ADAPTER Adapter, HANDLE OwnerProcess,
    BOOLEAN MatchedNonPrimary, BOOLEAN Increment)
{
    PAGXW_PROCESS proc = AgxwShadowLeafOwnerProcessLocked(Adapter, OwnerProcess);
    if (proc != NULL) {
        if (Increment) {
            if (proc->ShadowUatLeafCount < MAXULONG)
                proc->ShadowUatLeafCount++;
            if (MatchedNonPrimary && proc->NonPrimaryShadowUatLeafCount < MAXULONG)
                proc->NonPrimaryShadowUatLeafCount++;
        } else {
            if (proc->ShadowUatLeafCount > 0u)
                proc->ShadowUatLeafCount--;
            if (MatchedNonPrimary && proc->NonPrimaryShadowUatLeafCount > 0u)
                proc->NonPrimaryShadowUatLeafCount--;
        }
    } else {
        if (Increment) {
            if (Adapter->UnattributedShadowUatLeaves < MAXULONG)
                Adapter->UnattributedShadowUatLeaves++;
        } else {
            if (Adapter->UnattributedShadowUatLeaves > 0u)
                Adapter->UnattributedShadowUatLeaves--;
        }
    }
}

_Use_decl_annotations_
VOID AgxwShadowUatLeafRefIncLocked(
    PAGXW_ADAPTER Adapter, HANDLE OwnerProcess, uint64_t Pte)
{
    uint64_t pa;
    ULONG bucket;
    PAGXW_SHADOW_LOOKUP_ENTRY entry;
    BOOLEAN matched_any = FALSE;
    BOOLEAN matched_non_primary = FALSE;

    if (Adapter == NULL || Adapter->AllocationShadowLookupCount == 0u ||
        Adapter->AllocationShadowLookupBuckets == NULL ||
        Adapter->AllocationShadowLookupCapacity == 0u ||
        (Pte & NTASI_AGX_UAT_PTE_VALID) == 0u)
        return;
    pa = AgxwUatEntryFrame(Pte) << NTASI_AGX_UAT_PAGE_BITS;
    bucket = AgxwMemoryShadowLookupBucket(Adapter, pa);
    for (entry = Adapter->AllocationShadowLookupBuckets[bucket];
         entry != NULL; entry = entry->Next) {
        if (entry->PhysicalAddress == pa && entry->Record != NULL) {
            PAGXW_ALLOCATION_FALLBACK_RECORD rec =
                (PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record;
            if (rec->State == 2u) {
                if (rec->UatLeafRefCount < MAXULONG)
                    rec->UatLeafRefCount++;
                matched_any = TRUE;
                if (entry->Allocation == NULL ||
                    !AgxwAllocationOwnsCanonicalBacking(entry->Allocation))
                    matched_non_primary = TRUE;
            }
        }
    }
    if (matched_any) {
        AgxwShadowLeafOwnerAccountLocked(
            Adapter, OwnerProcess, matched_non_primary, TRUE);
    }
}

static VOID AgxwShadowDeferReleaseRecordLocked(
    PAGXW_ALLOCATION_FALLBACK_RECORD Record, PVOID *DeferredHead)
{
    if (Record == NULL || DeferredHead == NULL || Record->DeferredReleasePending)
        return;
    Record->DeferredReleasePending = TRUE;
    Record->DeferredReleaseNext = (PAGXW_ALLOCATION_FALLBACK_RECORD)*DeferredHead;
    *DeferredHead = Record;
}

_Use_decl_annotations_
VOID AgxwShadowUatLeafRefDecDeferredLocked(
    PAGXW_ADAPTER Adapter, HANDLE OwnerProcess, uint64_t Pte,
    PVOID *DeferredHead)
{
    uint64_t pa;
    ULONG bucket;
    PAGXW_SHADOW_LOOKUP_ENTRY entry;
    BOOLEAN matched_any = FALSE;
    BOOLEAN matched_non_primary = FALSE;

    if (Adapter == NULL || Adapter->AllocationShadowLookupCount == 0u ||
        Adapter->AllocationShadowLookupBuckets == NULL ||
        Adapter->AllocationShadowLookupCapacity == 0u ||
        (Pte & NTASI_AGX_UAT_PTE_VALID) == 0u)
        return;
    pa = AgxwUatEntryFrame(Pte) << NTASI_AGX_UAT_PAGE_BITS;
    bucket = AgxwMemoryShadowLookupBucket(Adapter, pa);
    entry = Adapter->AllocationShadowLookupBuckets[bucket];
    while (entry != NULL) {
        PAGXW_SHADOW_LOOKUP_ENTRY next = entry->Next;

        if (entry->PhysicalAddress == pa && entry->Record != NULL) {
            PAGXW_ALLOCATION_FALLBACK_RECORD rec =
                (PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record;
            if (rec->State == 2u) {
                if (rec->UatLeafRefCount > 0u)
                    rec->UatLeafRefCount--;
                matched_any = TRUE;
                if (entry->Allocation == NULL ||
                    !AgxwAllocationOwnsCanonicalBacking(entry->Allocation))
                    matched_non_primary = TRUE;
                if (rec->UatLeafRefCount == 0u &&
                    entry->Allocation != NULL &&
                    !AgxwAllocationOwnsCanonicalBacking(entry->Allocation)) {
                    AgxwShadowDeferReleaseRecordLocked(rec, DeferredHead);
                }
            }
        }
        entry = next;
    }
    if (matched_any) {
        AgxwShadowLeafOwnerAccountLocked(
            Adapter, OwnerProcess, matched_non_primary, FALSE);
    }
}

_Use_decl_annotations_
VOID AgxwShadowUatLeafTransferOwnerLocked(
    PAGXW_ADAPTER Adapter, HANDLE OldOwner, HANDLE NewOwner,
    const AGXW_PAGE_TABLE_SHADOW *Shadow)
{
    const volatile LONG64 *entries;
    ULONG e;

    if (Adapter == NULL || Shadow == NULL || OldOwner == NewOwner ||
        Adapter->AllocationShadowLookupCount == 0u ||
        Adapter->AllocationShadowLookupBuckets == NULL ||
        Adapter->AllocationShadowLookupCapacity == 0u ||
        Shadow->HardwareCpuAddress == NULL ||
        (Shadow->LevelRecorded && Shadow->TableLevel != 0u))
        return;
    entries = (const volatile LONG64 *)Shadow->HardwareCpuAddress;
    for (e = 0u; e < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); e++) {
        uint64_t val = (uint64_t)entries[e];
        uint64_t pa;
        ULONG bucket;
        PAGXW_SHADOW_LOOKUP_ENTRY entry;
        BOOLEAN matched_any = FALSE;
        BOOLEAN matched_non_primary = FALSE;

        if ((val & NTASI_AGX_UAT_PTE_VALID) == 0u)
            continue;
        pa = AgxwUatEntryFrame(val) << NTASI_AGX_UAT_PAGE_BITS;
        bucket = AgxwMemoryShadowLookupBucket(Adapter, pa);
        for (entry = Adapter->AllocationShadowLookupBuckets[bucket];
             entry != NULL; entry = entry->Next) {
            if (entry->PhysicalAddress == pa && entry->Record != NULL) {
                PAGXW_ALLOCATION_FALLBACK_RECORD rec =
                    (PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record;
                if (rec->State == 2u) {
                    matched_any = TRUE;
                    if (entry->Allocation == NULL ||
                        !AgxwAllocationOwnsCanonicalBacking(entry->Allocation))
                        matched_non_primary = TRUE;
                }
            }
        }
        if (matched_any) {
            AgxwShadowLeafOwnerAccountLocked(
                Adapter, OldOwner, matched_non_primary, FALSE);
            AgxwShadowLeafOwnerAccountLocked(
                Adapter, NewOwner, matched_non_primary, TRUE);
        }
    }
}

_Use_decl_annotations_
VOID AgxwShadowReleaseDeferredListLocked(
    PAGXW_ADAPTER Adapter, PVOID DeferredHead, BOOLEAN AllowCopyBack,
    BOOLEAN RequireZeroLeafRef)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD rec =
        (PAGXW_ALLOCATION_FALLBACK_RECORD)DeferredHead;

    while (rec != NULL) {
        PAGXW_ALLOCATION_FALLBACK_RECORD next = rec->DeferredReleaseNext;

        rec->DeferredReleaseNext = NULL;
        rec->DeferredReleasePending = FALSE;
        if (Adapter != NULL && rec->State == 2u &&
            (!RequireZeroLeafRef || rec->UatLeafRefCount == 0u) &&
            rec->Allocation != NULL &&
            !AgxwAllocationOwnsCanonicalBacking(rec->Allocation)) {
            AgxwReleaseOneShadowRecordLocked(Adapter, rec, AllowCopyBack);
        }
        rec = next;
    }
}

_Use_decl_annotations_
ULONG AgxwCollectShadowBackingFramesForAperturePfnsLocked(
    PAGXW_ADAPTER Adapter,
    const uint64_t *SortedPfns,
    ULONG PfnCount,
    uint64_t *OutFrames,
    ULONG OutCapacity,
    PBOOLEAN AnyWriteInflightOut,
    PBOOLEAN OverflowOut)
{
    ULONG bucket;
    ULONG visited = 0u;
    ULONG total_live;
    ULONG count = 0u;
    uint64_t min_pfn;
    uint64_t max_pfn;

    if (AnyWriteInflightOut != NULL)
        *AnyWriteInflightOut = FALSE;
    if (OverflowOut != NULL)
        *OverflowOut = FALSE;
    if (Adapter == NULL || SortedPfns == NULL || PfnCount == 0u ||
        Adapter->AllocationShadowLookupCount == 0u ||
        Adapter->AllocationShadowLookupBuckets == NULL ||
        Adapter->AllocationShadowLookupCapacity == 0u)
        return 0u;
    total_live = Adapter->AllocationShadowLookupCount;
    min_pfn = SortedPfns[0];
    max_pfn = SortedPfns[PfnCount - 1u];
    for (bucket = 0u;
         bucket < Adapter->AllocationShadowLookupCapacity &&
         visited < total_live;
         bucket++) {
        PAGXW_SHADOW_LOOKUP_ENTRY entry;

        for (entry = Adapter->AllocationShadowLookupBuckets[bucket];
             entry != NULL; entry = entry->Next) {
            PAGXW_ALLOCATION_FALLBACK_RECORD rec =
                (PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record;
            PAGXW_ALLOCATION alloc = entry->Allocation;
            BOOLEAN matched = FALSE;
            SIZE_T sub;

            visited++;
            if (rec == NULL || alloc == NULL || rec->State != 2u ||
                rec->Page.bound == 0u ||
                AgxwAllocationOwnsCanonicalBacking(alloc))
                continue;
            for (sub = 0u; sub < rec->Page.source_count &&
                           sub < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
                 sub++) {
                uint64_t pfn = rec->Page.source_pa[sub] >> PAGE_SHIFT;

                if (pfn >= min_pfn && pfn <= max_pfn &&
                    AgxwSortedU64Contains(SortedPfns, PfnCount, pfn)) {
                    matched = TRUE;
                    break;
                }
            }
            if (!matched)
                continue;
            if (rec->NonPrimaryWriteRefs != 0u) {
                if (AnyWriteInflightOut != NULL)
                    *AnyWriteInflightOut = TRUE;
                return count;
            }
            if (rec->UatLeafRefCount != 0u) {
                if (OutFrames == NULL || count >= OutCapacity) {
                    if (OverflowOut != NULL)
                        *OverflowOut = TRUE;
                    return count;
                }
                OutFrames[count++] =
                    entry->PhysicalAddress >> NTASI_AGX_UAT_PAGE_BITS;
            }
        }
    }
    return count;
}

_Use_decl_annotations_
ULONG AgxwRetireShadowsForUnmappedApertureLocked(
    PAGXW_ADAPTER Adapter,
    const uint64_t *SortedPfns,
    ULONG PfnCount,
    uint64_t *RevokeFramesOut,
    ULONG RevokeFramesCapacity,
    PVOID *DeferredReleaseHead,
    PULONG CursorBucket,
    PBOOLEAN RevokeOverflowOut)
{
    ULONG bucket;
    ULONG start_bucket = (CursorBucket != NULL) ? *CursorBucket : 0u;
    ULONG revoke_count = 0u;
    BOOLEAN overflow = FALSE;
    uint64_t min_pfn;
    uint64_t max_pfn;

    if (RevokeOverflowOut != NULL)
        *RevokeOverflowOut = FALSE;
    if (Adapter == NULL || SortedPfns == NULL || PfnCount == 0u ||
        Adapter->AllocationShadowLookupCount == 0u ||
        Adapter->AllocationShadowLookupBuckets == NULL ||
        Adapter->AllocationShadowLookupCapacity == 0u ||
        start_bucket >= Adapter->AllocationShadowLookupCapacity) {
        if (CursorBucket != NULL && Adapter != NULL)
            *CursorBucket = Adapter->AllocationShadowLookupCapacity;
        return 0u;
    }

    min_pfn = SortedPfns[0];
    max_pfn = SortedPfns[PfnCount - 1u];
    for (bucket = start_bucket;
         bucket < Adapter->AllocationShadowLookupCapacity;
         bucket++) {
        PAGXW_SHADOW_LOOKUP_ENTRY entry =
            Adapter->AllocationShadowLookupBuckets[bucket];

        while (entry != NULL) {
            PAGXW_SHADOW_LOOKUP_ENTRY next = entry->Next;
            PAGXW_ALLOCATION_FALLBACK_RECORD rec =
                (PAGXW_ALLOCATION_FALLBACK_RECORD)entry->Record;
            PAGXW_ALLOCATION alloc = entry->Allocation;
            BOOLEAN matched = FALSE;
            SIZE_T sub;

            if (rec == NULL || alloc == NULL || rec->State != 2u ||
                rec->Page.bound == 0u) {
                entry = next;
                continue;
            }
            for (sub = 0u; sub < rec->Page.source_count &&
                           sub < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
                 sub++) {
                uint64_t pfn = rec->Page.source_pa[sub] >> PAGE_SHIFT;

                if (pfn >= min_pfn && pfn <= max_pfn &&
                    AgxwSortedU64Contains(SortedPfns, PfnCount, pfn)) {
                    matched = TRUE;
                    break;
                }
            }
            if (!matched) {
                entry = next;
                continue;
            }
            if (AgxwAllocationOwnsCanonicalBacking(alloc)) {
                /* Canonical scanout donors keep their driver-owned backing,
                 * but must drop the VidMm source alias before VidMm unlocks
                 * those pages. */
                AgxwMemorySourceAliasRelease(&rec->Alias);
                entry = next;
                continue;
            }
            if (InterlockedCompareExchange(&rec->DisplayReferenceCount, 0, 0) != 0 ||
                rec->NonPrimaryWriteRefs != 0u) {
                /* Still pinned by display scanout or an in-flight GPU write:
                 * never revoke its live backing UAT leaf or spin-loop trying
                 * to release it. Drop only the VidMm source alias before VidMm
                 * unlocks those source pages. */
                AgxwMemorySourceAliasRelease(&rec->Alias);
                entry = next;
                continue;
            }
            if (rec->UatLeafRefCount != 0u) {
                uint64_t backing_frame =
                    entry->PhysicalAddress >> NTASI_AGX_UAT_PAGE_BITS;
                if (RevokeFramesOut != NULL &&
                    revoke_count >= RevokeFramesCapacity) {
                    if (CursorBucket != NULL)
                        *CursorBucket = bucket;
                    overflow = TRUE;
                    goto done;
                }
                if (RevokeFramesOut != NULL &&
                    (revoke_count == 0u ||
                     RevokeFramesOut[revoke_count - 1u] != backing_frame))
                    RevokeFramesOut[revoke_count++] = backing_frame;
                /* Defer backing release until caller has cleared UAT PTEs,
                 * cleaned them to PoC, and invalidated GPU TLBs. */
                AgxwShadowDeferReleaseRecordLocked(rec, DeferredReleaseHead);
            } else {
                AgxwReleaseOneShadowRecordLocked(Adapter, rec, TRUE);
            }
            entry = next;
        }
    }
    if (CursorBucket != NULL)
        *CursorBucket = Adapter->AllocationShadowLookupCapacity;
done:
    if (RevokeOverflowOut != NULL)
        *RevokeOverflowOut = overflow;
    return revoke_count;
}

static VOID AgxwDetachAllocationSourceAliasesLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation, BOOLEAN FlushDirty)
{
    SIZE_T idx;
    BOOLEAN can_flush;

    if (Adapter == NULL || Allocation == NULL ||
        Allocation->FallbackRecords == NULL)
        return;
    can_flush = FlushDirty &&
                !AgxwAllocationOwnsCanonicalBacking(Allocation) &&
                KeGetCurrentIrql() == PASSIVE_LEVEL &&
                InterlockedCompareExchange(&Allocation->DestroyPending, 0, 0) == 0;
    for (idx = 0u; idx < Allocation->ShadowPageCount; idx++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD rec =
            &Allocation->FallbackRecords[idx];

        if (rec->State != 2u || rec->Allocation != Allocation)
            continue;
        if (rec->Page.cpu_authoritative != 0u) {
            rec->Page.cpu_authoritative = 0u;
            AgxwCpuAuthShadowRemoveLocked(Adapter, Allocation);
        }
        if (rec->Page.gpu_dirty != 0u) {
            if (can_flush &&
                rec->Alias.Mdl != NULL &&
                (rec->Alias.Mdl->MdlFlags & MDL_PAGES_LOCKED) != 0 &&
                AgxwAllocationSourcePagesMapped(
                    Adapter, Allocation, rec->Page.source_pa)) {
                AgxwMemoryCopyShadowBytesCommittedLocked(Adapter, rec);
            }
            rec->Page.gpu_dirty = 0u;
            (VOID)InterlockedDecrement(&Adapter->AllocationShadowDirtyPages);
        }
        AgxwMemorySourceAliasRelease(&rec->Alias);
    }
}

static VOID AgxwDetachDestroyedAllocationSourceAliasesLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation)
{
    AgxwDetachAllocationSourceAliasesLocked(Adapter, Allocation, FALSE);
}

_Use_decl_annotations_
VOID AgxwDetachAllocationSourceAliasesByHandleLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle, BOOLEAN FlushDirty)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || AllocationHandle == NULL)
        return;
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL || AgxwAllocationOwnsCanonicalBacking(allocation))
        return;
    AgxwDetachAllocationSourceAliasesLocked(Adapter, allocation, FlushDirty);
}

_Use_decl_annotations_
VOID AgxwDetachSourceAliasesOnResetLocked(
    PAGXW_ADAPTER Adapter, BOOLEAN DropAll, uint32_t FaultVmId)
{
    PAGXW_ALLOCATION alloc;

    if (Adapter == NULL)
        return;
    if (!DropAll && FaultVmId == 0u)
        return;
    for (alloc = Adapter->AllocationList; alloc != NULL;
         alloc = alloc->Next) {
        if (!AgxwAllocationValid(alloc, Adapter) ||
            alloc->FallbackRecords == NULL ||
            alloc->ShadowPageCount == 0u ||
            AgxwAllocationOwnsCanonicalBacking(alloc))
            continue;
        if (!DropAll) {
            if (alloc->Plan.shareable != 0u ||
                (alloc->Plan.vm_private == 0u && alloc->OpenCount > 1u))
                continue;
            if (alloc->OwnerVmId != FaultVmId &&
                !(alloc->ShadowBucketLatched &&
                  alloc->ShadowBucketVmId == FaultVmId))
                continue;
        }
        AgxwDetachAllocationSourceAliasesLocked(Adapter, alloc, FALSE);
    }
}

_Use_decl_annotations_
NTSTATUS AgxwSyncAllocationShadowPhysicalForGpuLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress)
{
    AGXW_ALLOCATION *allocation;
    SIZE_T page_index;
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, PhysicalAddress, &allocation, &page_index);
    if (!NT_SUCCESS(status))
        return status;
    {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(allocation, page_index);

        if (record == NULL || record->Page.bound == 0u)
            return STATUS_INVALID_DEVICE_STATE;
        if (record->Page.gpu_dirty != 0u)
            return STATUS_SUCCESS;
    }
    /* A SCANOUT_DONOR's allocation-owned noncached backing is its canonical
     * storage: Honeykrisp renders there and DCP scans those exact pages.  The
     * VidMm PFNs retained alongside it exist for residency/accounting only.
     *
     * Copying those PFNs into the backing before every fragment write erased
     * the previous composed desktop with stale zeroes.  DWM commonly redraws
     * only dirty tiles, so the following GPU terminal contained just a taskbar
     * strip or an icon and the next flip immediately returned to black.  Live
     * v97 evidence made the transition unambiguous: 10,308/20,300 donor pages
     * were nonzero at successful completion, while the same DCP surface later
     * scanned 0/1450.  Never import a second, non-authoritative storage domain
     * into a donor. */
    if (AgxwAllocationOwnsCanonicalBacking(allocation))
        return STATUS_SUCCESS;
    return AgxwMemoryCopySourceToShadowPageLocked(
        Adapter, allocation, page_index);
}

_Use_decl_annotations_
NTSTATUS AgxwCaptureAllocationShadowSourceForDiagnosticsLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    PVOID SourceBytes, PVOID ShadowBytes, SIZE_T ByteCount,
    uint64_t *SourcePhysicalAddress)
{
    AGXW_ALLOCATION *allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    SIZE_T page_index;
    SIZE_T page_offset;
    SIZE_T subpage;
    SIZE_T subpage_offset;
    PVOID source_mapping;
    NTSTATUS status;

    if (SourcePhysicalAddress != NULL)
        *SourcePhysicalAddress = 0u;
    if (Adapter == NULL || SourceBytes == NULL || ShadowBytes == NULL ||
        SourcePhysicalAddress == NULL || ByteCount == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    page_offset = (SIZE_T)(PhysicalAddress &
                           (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
    if (ByteCount > NTASI_AGX_BO_UAT_PAGE_SIZE - page_offset)
        return STATUS_BUFFER_TOO_SMALL;
    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, PhysicalAddress, &allocation, &page_index);
    if (!NT_SUCCESS(status))
        return status;
    record = AgxwMemoryFallbackAtLocked(allocation, page_index);
    if (record == NULL || record->State != 2u ||
        record->Page.bound == 0u ||
        record->Page.source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
        record->Backing.CpuAddress == NULL || record->Backing.Mdl == NULL ||
        record->Alias.Mdl == NULL ||
        !AgxwMemorySourceAliasMatches(
            &record->Alias, record->Page.source_pa)) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    subpage = page_offset >> PAGE_SHIFT;
    subpage_offset = page_offset & (PAGE_SIZE - 1u);
    if (subpage >= NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
        record->Page.source_pa[subpage] >
            UINT64_MAX - subpage_offset) {
        return STATUS_INTEGER_OVERFLOW;
    }
    source_mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &record->Alias, 0u);
    if (source_mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    /* This is observation only: use the same all-CPU clean and the same
     * cache-compatible source alias as the production gather, then snapshot
     * both sides without changing either ownership or dirty state. */
    KeFlushIoBuffers(record->Alias.Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    RtlCopyMemory(
        SourceBytes,
        (const uint8_t *)source_mapping + page_offset,
        ByteCount);
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, &record->Alias, source_mapping, 0u);
    RtlCopyMemory(
        ShadowBytes,
        (const uint8_t *)record->Backing.CpuAddress + page_offset,
        ByteCount);
    KeMemoryBarrier();

    *SourcePhysicalAddress =
        record->Page.source_pa[subpage] + subpage_offset;
    return STATUS_SUCCESS;
}

/* A direct 64-KiB VidMm allocation leaf and AGX share physical storage, but
 * that fact alone does not make late CPU writes visible to a non-coherent
 * device. Honeykrisp persistently maps executable pools and writes generated
 * BG/EOT shaders immediately before submit; without this clean, AGX observed
 * zero bytes even though older bytes in the same physical page were present.
 *
 * The bounded stack MDL describes exactly one native AGX 16-KiB leaf and owns
 * no pages or virtual mapping. DeviceLock already serializes publication.
 * KeFlushIoBuffers is the WDM cache-maintenance boundary for DMA: FALSE cleans
 * CPU writes before a device read; TRUE invalidates CPU state before a device
 * write so dirty cache lines cannot later overwrite the GPU result. */
_Use_decl_annotations_
NTSTATUS AgxwFlushDirectPhysicalForDeviceLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    BOOLEAN DeviceWritesMemory)
{
    typedef struct _AGXW_DIRECT_FLUSH_MDL {
        MDL Mdl;
        PFN_NUMBER Pfn[NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE];
    } AGXW_DIRECT_FLUSH_MDL;
    const uint64_t page_mask = NTASI_AGX_BO_UAT_PAGE_SIZE - 1u;
    AGXW_DIRECT_FLUSH_MDL flush_mdl;
    PMDL mdl = &flush_mdl.Mdl;
    PPFN_NUMBER pfns;
    PVOID mapped_address;
    ULONG subpage;

    _Static_assert(
        FIELD_OFFSET(AGXW_DIRECT_FLUSH_MDL, Pfn) == sizeof(MDL),
        "direct flush PFNs immediately follow MDL");
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        PhysicalAddress == 0u ||
        (PhysicalAddress & page_mask) != 0u ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        PhysicalAddress > AGXW_PHYSICAL_ADDRESS_LIMIT -
                              NTASI_AGX_BO_UAT_PAGE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&flush_mdl, sizeof(flush_mdl));
    MmInitializeMdl(mdl, NULL, NTASI_AGX_BO_UAT_PAGE_SIZE);
    pfns = MmGetMdlPfnArray(mdl);
    if (pfns == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE;
         subpage++) {
        pfns[subpage] = (PFN_NUMBER)(
            (PhysicalAddress + (uint64_t)subpage * PAGE_SIZE) >> PAGE_SHIFT);
    }
    mdl->MdlFlags |= MDL_PAGES_LOCKED;

    /* A PFN array names DMA pages, but it is not itself a CPU cache range.
     * Give the MDL a transient system alias so the ARM64 implementation of
     * KeFlushIoBuffers can clean/invalidate an address for these exact pages.
     * VidMm retains page ownership; the alias is removed before DeviceLock is
     * released and does not extend allocation lifetime. */
    mapped_address = MmMapLockedPagesSpecifyCache(
        mdl, KernelMode, MmCached, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (mapped_address == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    KeFlushIoBuffers(mdl, DeviceWritesMemory, TRUE);
    KeMemoryBarrier();
    MmUnmapLockedPages(mapped_address, mdl);
    return STATUS_SUCCESS;
}

/* 0.1.966.12: Batch-clean direct (non-shadowed) CPU-cached (WRITEBACK) 16 KiB
 * pages to Point of Coherency using the pre-reserved batch alias window and
 * EL1 hardware-broadcast DC CVAC (zero cross-CPU KeFlushIoBuffers IPIs).
 * DeviceLock held at PASSIVE_LEVEL. */
_Use_decl_annotations_
NTSTATUS AgxwFlushDirectWbCleanBatchLocked(
    PAGXW_ADAPTER Adapter,
    const uint64_t *PhysicalPages,
    ULONG Count)
{
    ULONG p;

    if (Adapter == NULL || PhysicalPages == NULL || Count == 0u)
        return STATUS_SUCCESS;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    if (Adapter->AllocationSourceAliasBatchScratch != NULL &&
        Adapter->AllocationSourceAliasBatchMdl != NULL &&
        Adapter->AllocationSourceAliasBatchPageCapacity >= Count) {
        PMDL batch_mdl = Adapter->AllocationSourceAliasBatchMdl;
        SIZE_T byte_count = (SIZE_T)Count * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
        PPFN_NUMBER pfns;
        AGXW_ALLOCATION_SOURCE_ALIAS batch_alias;
        PVOID mapping;

        MmInitializeMdl(batch_mdl, NULL, (ULONG)byte_count);
        pfns = MmGetMdlPfnArray(batch_mdl);
        for (p = 0u; p < Count; p++) {
            uint64_t base = PhysicalPages[p] &
                            ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
            ULONG s;

            for (s = 0u; s < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; s++) {
                pfns[(SIZE_T)p * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES + s] =
                    (PFN_NUMBER)((base + (uint64_t)s * PAGE_SIZE) >> PAGE_SHIFT);
            }
        }
        batch_mdl->MdlFlags |= MDL_PAGES_LOCKED;
        RtlZeroMemory(&batch_alias, sizeof(batch_alias));
        batch_alias.Mdl = batch_mdl;
        batch_alias.CacheType = MmCached;

        mapping = AgxwMemorySourceAliasMapLocked(
            Adapter, &batch_alias, AGXW_SOURCE_ALIAS_BATCH_SLOT);
        if (mapping != NULL) {
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
            AgxwCleanDcachePoc(mapping, byte_count);
#else
            KeFlushIoBuffers(batch_mdl, FALSE, TRUE);
            KeMemoryBarrier();
#endif
            AgxwMemorySourceAliasUnmapLocked(
                Adapter, &batch_alias, mapping, AGXW_SOURCE_ALIAS_BATCH_SLOT);
            batch_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            return STATUS_SUCCESS;
        }
        batch_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    }

    for (p = 0u; p < Count; p++) {
        NTSTATUS status = AgxwFlushDirectPhysicalForDeviceLocked(
            Adapter, PhysicalPages[p], FALSE);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

/* Batched cache maintenance for direct pages.
 *
 * AgxwFlushDirectPhysicalForDeviceLocked above is correct and stays as the
 * exact fallback, but it costs one MmMapLockedPagesSpecifyCache and one
 * MmUnmapLockedPages per 16 KiB page -- a system-PTE allocation and a TLB
 * teardown each.  The declared read set is the whole live BO table, so an
 * ordinary idle-desktop submit ran that about 9,000 times (measured 0.1.710:
 * 12,080 native pages walked per submit, 9.0 ms of a 14.75 ms submit).
 *
 * An MDL names pages by PFN, not by physical range, so a run does NOT have to
 * be physically contiguous to share one mapping.  Stage the PFNs directly into
 * the pre-allocated window and clean the whole run in one KeFlushIoBuffers.
 * The pages cleaned and the direction of the clean are unchanged; only the
 * number of transient mappings falls.
 *
 * Deferring a page's clean to the end of the run is safe because no GPU work
 * can start until the whole read-set sync returns: the caller holds DeviceLock
 * across it and the firmware is not kicked until long after.  Shadow pages are
 * disjoint from direct pages by construction -- a page is direct exactly when
 * the shadow lookup misses -- so a deferred clean can never race a shadow copy
 * of the same page. */
VOID AgxwDirectFlushRunBegin(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run,
    BOOLEAN DeviceWritesMemory)
{
    AgxwDirectFlushRunBeginAccounted(
        Adapter, Run, DeviceWritesMemory,
        AgxwDirectFlushAccountingReadSet);
}

VOID AgxwDirectFlushRunBeginAccounted(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run,
    BOOLEAN DeviceWritesMemory, AGXW_DIRECT_FLUSH_ACCOUNTING Accounting)
{
    ULONG epoch = 0u;

    if (Run == NULL)
        return;
    Run->PageCount = 0u;
    Run->SeenEpoch = 0u;
    Run->CandidatePages = 0u;
    Run->UniquePages = 0u;
    Run->DuplicatePages = 0u;
    Run->OverflowPages = 0u;
    Run->WriteCombinedPages = 0u;
    Run->DeviceWritesMemory = DeviceWritesMemory;
    Run->CensusEnabled =
        Adapter != NULL &&
        Accounting == AgxwDirectFlushAccountingReadSet &&
        AgxwDiagnosticsCountersEnabled(Adapter);
    Run->CensusPublished = FALSE;
    Run->HostWritesReleased = FALSE;
    Run->WcCertificateDevice = NULL;
    Run->ReadRangeCertDevice = NULL;
    Run->WcCertificatePublished = FALSE;
    Run->WcCertificatePublishFailed = FALSE;
    Run->Accounting = (UCHAR)Accounting;
    Run->Usable = Adapter != NULL &&
                  Adapter->SubmitDirectFlushMdl != NULL &&
                  Adapter->SubmitDirectFlushPageCapacity != 0u;
    if (Adapter != NULL &&
        Adapter->SubmitDirectFlushSeenTable != NULL &&
        Adapter->SubmitDirectFlushSeenCapacity != 0u) {
        epoch = ++Adapter->SubmitDirectFlushSeenEpoch;
        if (epoch == 0u) {
            RtlZeroMemory(
                Adapter->SubmitDirectFlushSeenTable,
                (SIZE_T)Adapter->SubmitDirectFlushSeenCapacity *
                    sizeof(*Adapter->SubmitDirectFlushSeenTable));
            epoch = ++Adapter->SubmitDirectFlushSeenEpoch;
        }
        Run->SeenEpoch = epoch;
    }
}

static BOOLEAN AgxwDirectFlushRunObservePage(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DIRECT_FLUSH_RUN Run,
    uint64_t PhysicalAddress)
{
    int duplicate;

    if (Adapter == NULL || Run == NULL)
        return FALSE;
    duplicate = agxw_direct_page_census_add(
        Adapter->SubmitDirectFlushSeenTable,
        Adapter->SubmitDirectFlushSeenCapacity, Run->SeenEpoch,
        PhysicalAddress, &Run->CandidatePages, &Run->UniquePages,
        &Run->DuplicatePages, &Run->OverflowPages);
    return duplicate == 1;
}

static VOID AgxwDirectFlushRunPublishCensus(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DIRECT_FLUSH_RUN Run)
{
    if (Adapter == NULL || Run == NULL || Run->CensusPublished ||
        !Run->CensusEnabled)
        return;
    Run->CensusPublished = TRUE;
    (VOID)InterlockedExchangeAdd64(
        &Adapter->FinalSyncDirectCandidatePages,
        (LONG64)Run->CandidatePages);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->FinalSyncDirectUniquePages,
        (LONG64)Run->UniquePages);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->FinalSyncDirectDuplicatePages,
        (LONG64)Run->DuplicatePages);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->FinalSyncDirectOverflowPages,
        (LONG64)Run->OverflowPages);
}

static VOID AgxwDirectFlushRunNoteFallback(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run)
{
    if (Run->Accounting == AgxwDirectFlushAccountingReadSet) {
        (VOID)InterlockedIncrement64(
            &Adapter->SubmitPerfReadSetFlushFallbackPages);
    } else if (Run->Accounting == AgxwDirectFlushAccountingVmPrivate) {
        (VOID)InterlockedIncrement64(
            &Adapter->VmPrivateCleanFallbackPages);
    }
}

static NTSTATUS AgxwDirectFlushRunPublishLocked(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run)
{
    PMDL mdl;
    PVOID mapped_address;
    LARGE_INTEGER start;
    BOOLEAN measure;

    if (Adapter == NULL || Run == NULL || Run->PageCount == 0u)
        return STATUS_SUCCESS;
    mdl = Adapter->SubmitDirectFlushMdl;
    if (mdl == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    /* One QPC pair per RUN, not per page: at 512 pages a run this is about
     * 24 samples per submit, which does not perturb the thing it measures. */
    measure = AgxwDiagnosticsCountersEnabled(Adapter) &&
              Run->Accounting == AgxwDirectFlushAccountingReadSet;
    start.QuadPart = measure ? KeQueryPerformanceCounter(NULL).QuadPart : 0;

    /* The PFN array was filled in place by AgxwDirectFlushRunAdd.
     * MmInitializeMdl rewrites the header only, so it must run after staging
     * and before mapping, once the final length is known. */
    MmInitializeMdl(
        mdl, NULL,
        (SIZE_T)Run->PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE);
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    mapped_address = MmMapLockedPagesSpecifyCache(
        mdl, KernelMode, MmCached, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (mapped_address == NULL) {
        mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
        Run->Usable = FALSE;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    KeFlushIoBuffers(mdl, Run->DeviceWritesMemory, TRUE);
    KeMemoryBarrier();
    MmUnmapLockedPages(mapped_address, mdl);
    mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    if (measure) {
        LARGE_INTEGER end = KeQueryPerformanceCounter(NULL);

        if (end.QuadPart >= start.QuadPart) {
            (VOID)InterlockedExchangeAdd64(
                &Adapter->SubmitPerfReadSetFlushTicks,
                end.QuadPart - start.QuadPart);
        }
    }
    if (Run->Accounting == AgxwDirectFlushAccountingReadSet) {
        (VOID)InterlockedIncrement64(&Adapter->SubmitPerfReadSetFlushRuns);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetFlushPages,
            (LONG64)Run->PageCount);
    } else if (Run->Accounting == AgxwDirectFlushAccountingVmPrivate) {
        (VOID)InterlockedIncrement64(&Adapter->VmPrivateCleanRuns);
    }
    Run->PageCount = 0u;
    return STATUS_SUCCESS;
}

/* Preserve every already-staged page when the batched mapping cannot be
 * created. The old fallback switched later additions to the single-page path
 * but left the full staged run behind; Finish then saw Usable == FALSE and
 * discarded it. That could publish a submit whose oldest direct pages had
 * never changed cache ownership. The normal batched path is untouched. */
static NTSTATUS AgxwDirectFlushRunPublishFallbackLocked(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run)
{
    const ULONG subpages_per_native =
        NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE;
    PPFN_NUMBER pfns;
    ULONG page_index;

    if (Adapter == NULL || Run == NULL || Run->PageCount == 0u)
        return STATUS_SUCCESS;
    if (Adapter->SubmitDirectFlushMdl == NULL ||
        Run->PageCount > Adapter->SubmitDirectFlushPageCapacity)
        return STATUS_INVALID_DEVICE_STATE;
    pfns = MmGetMdlPfnArray(Adapter->SubmitDirectFlushMdl);
    if (pfns == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    for (page_index = 0u; page_index < Run->PageCount; page_index++) {
        const SIZE_T first = (SIZE_T)page_index * subpages_per_native;
        const uint64_t physical = (uint64_t)pfns[first] << PAGE_SHIFT;
        ULONG subpage;
        NTSTATUS status;

        for (subpage = 1u; subpage < subpages_per_native; subpage++) {
            if (pfns[first + subpage] != pfns[first] + subpage)
                return STATUS_DATA_ERROR;
        }
        AgxwDirectFlushRunNoteFallback(Adapter, Run);
        status = AgxwFlushDirectPhysicalForDeviceLocked(
            Adapter, physical, Run->DeviceWritesMemory);
        if (!NT_SUCCESS(status))
            return status;
    }
    Run->PageCount = 0u;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDirectFlushRunAdd(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run,
    uint64_t PhysicalAddress)
{
    const uint64_t page_mask = NTASI_AGX_BO_UAT_PAGE_SIZE - 1u;
    uint64_t physical = PhysicalAddress & ~page_mask;
    PPFN_NUMBER pfns;
    ULONG subpage;

    if (Adapter == NULL || Run == NULL)
        return STATUS_INVALID_PARAMETER;
    if (AgxwDirectFlushRunObservePage(Adapter, Run, physical)) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->DirectBindingPhysicalDedupPages);
        return STATUS_SUCCESS;
    }
    if (!Run->Usable) {
        AgxwDirectFlushRunNoteFallback(Adapter, Run);
        return AgxwFlushDirectPhysicalForDeviceLocked(
            Adapter, physical,
            Run->DeviceWritesMemory);
    }
    if (Run->PageCount >= Adapter->SubmitDirectFlushPageCapacity) {
        NTSTATUS status =
            AgxwDirectFlushRunPublishLocked(Adapter, Run);

        if (!NT_SUCCESS(status)) {
            /* The window itself failed. Publish every PFN already staged
             * before switching this and later pages to the exact path. */
            status = AgxwDirectFlushRunPublishFallbackLocked(Adapter, Run);
            if (!NT_SUCCESS(status))
                return status;
            AgxwDirectFlushRunNoteFallback(Adapter, Run);
            return AgxwFlushDirectPhysicalForDeviceLocked(
                Adapter, physical,
                Run->DeviceWritesMemory);
        }
    }
    pfns = MmGetMdlPfnArray(Adapter->SubmitDirectFlushMdl);
    if (pfns == NULL) {
        Run->Usable = FALSE;
        AgxwDirectFlushRunNoteFallback(Adapter, Run);
        return AgxwFlushDirectPhysicalForDeviceLocked(
            Adapter, physical,
            Run->DeviceWritesMemory);
    }
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE; subpage++) {
        pfns[(SIZE_T)Run->PageCount *
                 (NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE) +
             subpage] =
            (PFN_NUMBER)((physical +
                          (uint64_t)subpage * PAGE_SIZE) >> PAGE_SHIFT);
    }
    Run->PageCount++;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDirectFlushRunAddWriteCombined(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run,
    uint64_t PhysicalAddress)
{
    const uint64_t page_mask = NTASI_AGX_BO_UAT_PAGE_SIZE - 1u;
    uint64_t physical = PhysicalAddress & ~page_mask;

    if (Adapter == NULL || Run == NULL)
        return STATUS_INVALID_PARAMETER;
    if (AgxwDirectFlushRunObservePage(Adapter, Run, physical)) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->DirectBindingPhysicalDedupPages);
        return STATUS_SUCCESS;
    }
    Run->WriteCombinedPages++;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDirectFlushRunNoteReplayedWriteCombined(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run, uint64_t Pages)
{
    if (Adapter == NULL || Run == NULL || Pages == 0u)
        return STATUS_INVALID_PARAMETER;
    /* No per-page observe on purpose: a valid read-range certificate already
     * proved every page WRITE-COMBINED direct under a pfn-conflict epoch that
     * excludes cross-class aliasing, and within-class duplicates only inflate
     * the ordered-page count. The pages still participate in the candidate
     * census and, through WriteCombinedPages, in the run's single local
     * publication barrier at Finish. */
    if (Run->CandidatePages <= UINT64_MAX - Pages)
        Run->CandidatePages += Pages;
    else
        Run->CandidatePages = UINT64_MAX;
    if (Run->WriteCombinedPages <= UINT64_MAX - Pages)
        Run->WriteCombinedPages += Pages;
    else
        Run->WriteCombinedPages = UINT64_MAX;
    return STATUS_SUCCESS;
}

static ULONG_PTR AgxwDirectFlushDrainWriteCombinedIpi(ULONG_PTR Context)
{
    UNREFERENCED_PARAMETER(Context);
    KeFlushWriteBuffer();
    KeMemoryBarrier();
    return 0u;
}

_Use_decl_annotations_
NTSTATUS AgxwDirectFlushRunFinish(
    PAGXW_ADAPTER Adapter, PAGXW_DIRECT_FLUSH_RUN Run)
{
    NTSTATUS status;

    if (Adapter == NULL || Run == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Run->PageCount == 0u) {
        status = STATUS_SUCCESS;
    } else if (!Run->Usable) {
        status = AgxwDirectFlushRunPublishFallbackLocked(Adapter, Run);
    } else {
        status = AgxwDirectFlushRunPublishLocked(Adapter, Run);
    }
    if (Run->WriteCombinedPages != 0u) {
        if (Run->HostWritesReleased) {
            /* The v5 producer barrier joined every legal host writer before
             * submission. Match Asahi with one local publication barrier. */
            KeFlushWriteBuffer();
            KeMemoryBarrier();
            if (AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->DirectBindingWcLocalPublications);
        } else {
            (VOID)KeIpiGenericCall(
                AgxwDirectFlushDrainWriteCombinedIpi, 0u);
            if (AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->DirectBindingWcBroadcastPublications);
        }
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement64(
                &Adapter->DirectBindingWcPublicationCalls);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->DirectBindingWcOrderedPages,
                (LONG64)Run->WriteCombinedPages);
        }
    }
    AgxwDirectFlushRunPublishCensus(Adapter, Run);
    return status;
}

/* Seed a freshly created scanout surface with the image currently on the panel.
 *
 * DWM rebuilds its mode-sized composition chain whenever the window set
 * changes, and dxgkrnl then retargets scanout onto a member of the new chain
 * with an address-set that promises no content (ModeChange,
 * SharedPrimaryTransition, IndependentFlipExclusive). Every backing-pool lease
 * is zeroed, so that member is black, and DWM being damage-driven will not
 * compose into it until the next damage event -- seconds away on a static
 * desktop. Publishing it is what the operator sees as the panel blanking on
 * every app open and recovering the moment anything is touched.
 *
 * Withholding the flip instead does not work and three builds proved it:
 * holding breaks the dequeue loop and the worker re-arms immediately, so any
 * bound on the hold is also the only bound on a spin (0.1.715 held=90121,
 * 0.1.717 held=1138296, both poisoning paging), and an unbounded hold never
 * releases because the completed-write signal never fires for surfaces that are
 * not composed through the shadow-reference path (0.1.719, nothing ever
 * presented).
 *
 * Copying is the honest option: after it, the new primary genuinely contains
 * the pixels being displayed, so publishing it is truthful and the flip
 * completes normally. The cost objection does not apply here. This is NOT the
 * per-frame full-surface copy that direct scanout removed in 0.1.710; it runs
 * once per composition-chain transition, measured at roughly 52 primaries per
 * session, and the same range is already memset at lease by
 * AgxwBackingPoolLeaseLocked. */
NTSTATUS AgxwDisplaySeedScanoutPagesLocked(
    PAGXW_ADAPTER Adapter,
    const uint64_t *SourcePages, const uint64_t *DestinationPages,
    SIZE_T PageCount, BOOLEAN Cached)
{
    MEMORY_CACHING_TYPE cache = Cached ? MmCached : MmWriteCombined;
    SIZE_T done = 0u;

    if (Adapter == NULL || SourcePages == NULL || DestinationPages == NULL ||
        PageCount == 0u || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Adapter->SubmitDirectFlushMdl == NULL ||
        Adapter->DisplaySeedSourceMdl == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    while (done < PageCount) {
        SIZE_T window = PageCount - done;
        PMDL source_mdl = Adapter->DisplaySeedSourceMdl;
        PMDL destination_mdl = Adapter->SubmitDirectFlushMdl;
        PPFN_NUMBER source_pfns;
        PPFN_NUMBER destination_pfns;
        PVOID source_map;
        PVOID destination_map;
        SIZE_T index;

        if (window > AGXW_DISPLAY_SEED_WINDOW_PAGES)
            window = AGXW_DISPLAY_SEED_WINDOW_PAGES;
        for (index = 0u; index < window; index++) {
            uint64_t source = SourcePages[done + index];
            uint64_t destination = DestinationPages[done + index];

            /* Refuse the whole seed rather than copy a partial frame: a
             * half-seeded primary is worse than the black one, because it
             * looks like corruption instead of like a missing frame. */
            if (source == 0u || destination == 0u ||
                source >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
                destination >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
                (source & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
                (destination & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u) {
                return STATUS_INVALID_PARAMETER;
            }
        }
        MmInitializeMdl(source_mdl, NULL,
                        window * NTASI_AGX_BO_UAT_PAGE_SIZE);
        MmInitializeMdl(destination_mdl, NULL,
                        window * NTASI_AGX_BO_UAT_PAGE_SIZE);
        source_mdl->MdlFlags |= MDL_PAGES_LOCKED;
        destination_mdl->MdlFlags |= MDL_PAGES_LOCKED;
        source_pfns = MmGetMdlPfnArray(source_mdl);
        destination_pfns = MmGetMdlPfnArray(destination_mdl);
        if (source_pfns == NULL || destination_pfns == NULL) {
            source_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            destination_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            return STATUS_INVALID_DEVICE_STATE;
        }
        for (index = 0u; index < window; index++) {
            SIZE_T sub;

            for (sub = 0u;
                 sub < NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE; sub++) {
                source_pfns[index * (NTASI_AGX_BO_UAT_PAGE_SIZE /
                                     PAGE_SIZE) + sub] =
                    (PFN_NUMBER)((SourcePages[done + index] >>
                                  PAGE_SHIFT) + sub);
                destination_pfns[index * (NTASI_AGX_BO_UAT_PAGE_SIZE /
                                          PAGE_SIZE) + sub] =
                    (PFN_NUMBER)((DestinationPages[done + index] >>
                                  PAGE_SHIFT) + sub);
            }
        }
        source_map = MmMapLockedPagesSpecifyCache(
            source_mdl, KernelMode, cache, NULL, FALSE,
            NormalPagePriority | MdlMappingNoExecute | MdlMappingNoWrite);
        if (source_map == NULL) {
            source_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            destination_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        destination_map = MmMapLockedPagesSpecifyCache(
            destination_mdl, KernelMode, cache, NULL, FALSE,
            NormalPagePriority | MdlMappingNoExecute);
        if (destination_map == NULL) {
            MmUnmapLockedPages(source_map, source_mdl);
            source_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            destination_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory(destination_map, source_map,
                      window * NTASI_AGX_BO_UAT_PAGE_SIZE);
        /* Publish the copied bytes to the device before the surface can be
         * handed to DCP. The destination is a scanout page: the display
         * controller reads it, so the write must be visible to a non-CPU
         * consumer, exactly as the direct read-set path requires. */
        KeFlushIoBuffers(destination_mdl, FALSE, TRUE);
        KeMemoryBarrier();
        MmUnmapLockedPages(destination_map, destination_mdl);
        MmUnmapLockedPages(source_map, source_mdl);
        source_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
        destination_mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
        done += window;
    }
    (VOID)InterlockedIncrement64(&Adapter->DisplaySeedCount);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->DisplaySeedPages, (LONG64)PageCount);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwMarkAllocationShadowPhysicalGpuDirtyLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress)
{
    AGXW_ALLOCATION *allocation;
    struct ntasi_agx_bo_shadow_page *page;
    SIZE_T page_index;
    NTSTATUS status;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, PhysicalAddress, &allocation, &page_index);
    if (!NT_SUCCESS(status))
        return status;
    {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(allocation, page_index);

        if (record == NULL)
            return STATUS_INVALID_DEVICE_STATE;
        page = &record->Page;
    }
    if (page->bound == 0u)
        return STATUS_INVALID_DEVICE_STATE;
    if (page->gpu_dirty != 0u || page->cpu_authoritative != 0u)
        return STATUS_SUCCESS;
    if (ntasi_agx_bo_shadow_mark_gpu_dirty(page) !=
        NTASI_AGX_BO_BACKING_OK) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    (VOID)InterlockedIncrement(&Adapter->AllocationShadowDirtyPages);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwValidateSubmissionShadowReferenceLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_SUBMISSION_SHADOW_REFERENCE *Reference,
    struct ntasi_agx_bo_shadow_page **PageOut)
{
    AGXW_ALLOCATION *allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_KERNEL_ALLOCATION backing;
    uint64_t physical;

    if (PageOut != NULL)
        *PageOut = NULL;
    if (Adapter == NULL || Reference == NULL || PageOut == NULL ||
        Reference->Allocation == NULL || Reference->PhysicalAddress == 0u)
        return STATUS_INVALID_PARAMETER;
    allocation = Reference->Allocation;
    if (!AgxwAllocationValid(allocation, Adapter) ||
        Reference->PageIndex >= allocation->ShadowPageCount ||
        InterlockedCompareExchange(
            &allocation->SubmissionReferenceCount, 0, 0) <= 0)
        return STATUS_INVALID_DEVICE_STATE;
    record = AgxwMemoryFallbackAtLocked(
        allocation, Reference->PageIndex);
    if (record == NULL || record->Lookup.Allocation != allocation ||
        record->Lookup.PageIndex != Reference->PageIndex ||
        record->Lookup.PhysicalAddress != Reference->PhysicalAddress ||
        record->Lookup.Generation != Reference->Generation)
        return STATUS_RETRY;
    backing = &record->Backing;
    if (backing->PhysicalPages == NULL || backing->CpuAddress == NULL ||
        backing->Mdl == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    physical = backing->PhysicalPages[0];
    if (physical != Reference->PhysicalAddress)
        return STATUS_INVALID_DEVICE_STATE;
    page = &record->Page;
    if (page->bound == 0u ||
        page->source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
        RtlCompareMemory(
            page->source_pa, Reference->SourcePa,
            sizeof(Reference->SourcePa)) != sizeof(Reference->SourcePa))
        return STATUS_INVALID_DEVICE_STATE;
    *PageOut = page;
    return STATUS_SUCCESS;
}

struct _AGXW_READ_RETENTION_SNAPSHOT {
    volatile LONG ReferenceCount;
    PAGXW_ADAPTER Adapter;
    uintptr_t VmIdentity;
    uint64_t MappingGeneration;
    uint64_t ShadowGeneration;
    struct agxw_submit_publication_authority PublicationAuthority;
    uint64_t VisitedPages;
    uint32_t RangeCount;
    BOOLEAN ShadowGenerationBound;
    SIZE_T PublicationBytes;
    struct agxw_submit_publication_plan PublicationPlan;
    struct agxw_read_retention Retention;
    struct agxw_submit_read_range Ranges[1];
};

static intptr_t AgxwReadRetentionRetainMapping(
    void *Context, uintptr_t AllocationIdentity)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_ALLOCATION allocation =
        (PAGXW_ALLOCATION)AllocationIdentity;
    LONG references;

    if (!AgxwAllocationValid(allocation, adapter) ||
        InterlockedCompareExchange(
            &allocation->DestroyPending, 0, 0) != 0)
        return (intptr_t)(LONG)STATUS_DELETE_PENDING;
    references = InterlockedIncrement(
        &allocation->ReadMappingReferenceCount);
    if (references <= 0) {
        (VOID)InterlockedDecrement(
            &allocation->ReadMappingReferenceCount);
        return (intptr_t)(LONG)STATUS_INTEGER_OVERFLOW;
    }
    return AGXW_READ_RETENTION_OK;
}

static intptr_t AgxwReadRetentionValidateMapping(
    void *Context, uintptr_t AllocationIdentity, uint8_t Active)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_ALLOCATION allocation =
        (PAGXW_ALLOCATION)AllocationIdentity;

    if (!AgxwAllocationValid(allocation, adapter) ||
        InterlockedCompareExchange(
            &allocation->ReadMappingReferenceCount, 0, 0) <= 0 ||
        (Active != 0u && InterlockedCompareExchange(
            &allocation->SubmissionReferenceCount, 0, 0) <= 0))
        return (intptr_t)(LONG)STATUS_INVALID_DEVICE_STATE;
    return AGXW_READ_RETENTION_OK;
}

static VOID AgxwReadRetentionReleaseMapping(
    void *Context, uintptr_t AllocationIdentity)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_ALLOCATION allocation =
        (PAGXW_ALLOCATION)AllocationIdentity;

    if (!AgxwAllocationValid(allocation, adapter) ||
        InterlockedCompareExchange(
            &allocation->ReadMappingReferenceCount, 0, 0) <= 0 ||
        InterlockedDecrement(
            &allocation->ReadMappingReferenceCount) < 0) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x4157583au, (ULONG_PTR)adapter,
            (ULONG_PTR)allocation, 1u);
    }
}

static intptr_t AgxwReadRetentionAcquireSubmission(
    void *Context, uintptr_t AllocationIdentity)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_ALLOCATION allocation =
        (PAGXW_ALLOCATION)AllocationIdentity;
    LONG references;

    if (!AgxwAllocationValid(allocation, adapter) ||
        InterlockedCompareExchange(
            &allocation->ReadMappingReferenceCount, 0, 0) <= 0 ||
        InterlockedCompareExchange(
            &allocation->DestroyPending, 0, 0) != 0)
        return (intptr_t)(LONG)STATUS_DELETE_PENDING;
    references = InterlockedIncrement(
        &allocation->SubmissionReferenceCount);
    if (references <= 0) {
        (VOID)InterlockedDecrement(
            &allocation->SubmissionReferenceCount);
        return (intptr_t)(LONG)STATUS_INTEGER_OVERFLOW;
    }
    return AGXW_READ_RETENTION_OK;
}

static VOID AgxwReadRetentionReleaseSubmission(
    void *Context, uintptr_t AllocationIdentity)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_ALLOCATION allocation =
        (PAGXW_ALLOCATION)AllocationIdentity;

    if (!AgxwAllocationValid(allocation, adapter) ||
        InterlockedCompareExchange(
            &allocation->SubmissionReferenceCount, 0, 0) <= 0 ||
        InterlockedDecrement(
            &allocation->SubmissionReferenceCount) < 0) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x4157583bu, (ULONG_PTR)adapter,
            (ULONG_PTR)allocation, 1u);
    }
}

static PVOID AgxwReadRetentionAllocate(void *Context, size_t Bytes)
{
    AGXW_UNUSED(Context);
    return ExAllocatePool2(
        POOL_FLAG_NON_PAGED, Bytes,
        AGXW_ALLOCATION_READ_RETENTION_TAG);
}

static VOID AgxwReadRetentionFree(void *Context, void *Allocation)
{
    AGXW_UNUSED(Context);
    ExFreePoolWithTag(
        Allocation, AGXW_ALLOCATION_READ_RETENTION_TAG);
}

static const struct agxw_read_retention_ops gAgxwReadRetentionOps = {
    NULL,
    AgxwReadRetentionRetainMapping,
    AgxwReadRetentionValidateMapping,
    AgxwReadRetentionReleaseMapping,
    AgxwReadRetentionAcquireSubmission,
    AgxwReadRetentionReleaseSubmission,
    AgxwReadRetentionAllocate,
    AgxwReadRetentionFree,
};

static NTSTATUS AgxwReadRetentionResultToStatus(intptr_t Result)
{
    switch (Result) {
    case AGXW_READ_RETENTION_OK:
        return STATUS_SUCCESS;
    case AGXW_READ_RETENTION_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_READ_RETENTION_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    case AGXW_READ_RETENTION_ERR_CAPACITY:
    case AGXW_READ_RETENTION_ERR_NOMEM:
        return STATUS_INSUFFICIENT_RESOURCES;
    default:
        return Result < 0 ? (NTSTATUS)(LONG)Result
                          : STATUS_INVALID_DEVICE_STATE;
    }
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotCreateLocked(
    PAGXW_ADAPTER Adapter, uintptr_t VmIdentity,
    uint64_t MappingGeneration,
    const struct agxw_submit_read_range *Ranges,
    uint32_t RangeCount,
    PAGXW_READ_RETENTION_SNAPSHOT *Snapshot)
{
    PAGXW_READ_RETENTION_SNAPSHOT snapshot;
    SIZE_T snapshot_bytes;

    if (Snapshot != NULL)
        *Snapshot = NULL;
    if (Adapter == NULL || VmIdentity == 0u || MappingGeneration == 0u ||
        Snapshot == NULL || RangeCount > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        (RangeCount != 0u && Ranges == NULL) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    snapshot_bytes = FIELD_OFFSET(
        AGXW_READ_RETENTION_SNAPSHOT, Ranges) +
        (SIZE_T)RangeCount * sizeof(*Ranges);
    snapshot = (PAGXW_READ_RETENTION_SNAPSHOT)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, snapshot_bytes,
        AGXW_READ_RETENTION_SNAPSHOT_TAG);
    if (snapshot == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(snapshot, snapshot_bytes);
    snapshot->ReferenceCount = 1;
    snapshot->Adapter = Adapter;
    snapshot->VmIdentity = VmIdentity;
    snapshot->MappingGeneration = MappingGeneration;
    snapshot->RangeCount = RangeCount;
    agxw_read_retention_init(&snapshot->Retention);
    if (RangeCount != 0u) {
        RtlCopyMemory(
            snapshot->Ranges, Ranges,
            (SIZE_T)RangeCount * sizeof(*Ranges));
    }
    *Snapshot = snapshot;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotBeginPublicationPlanLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uint64_t DirectBindingMutationGeneration,
    uint64_t PfnConflictGeneration,
    uint64_t ShadowLookupGeneration)
{
    struct agxw_submit_publication_page *pages;
    uint64_t capacity64 = 0u;
    uint32_t index;
    SIZE_T bytes;

    if (Snapshot == NULL || Snapshot->PublicationPlan.pages != NULL ||
        Snapshot->Retention.active_submissions != 0u ||
        DirectBindingMutationGeneration == 0u ||
        PfnConflictGeneration == 0u)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < Snapshot->RangeCount; index++) {
        const uint64_t page_mask = NTASI_AGX_BO_UAT_PAGE_SIZE - 1u;
        uint64_t first;
        uint64_t end;
        uint64_t pages_in_range;

        if (Snapshot->Ranges[index].length == 0u ||
            Snapshot->Ranges[index].gpu_va >
                UINT64_MAX - Snapshot->Ranges[index].length)
            return STATUS_INVALID_PARAMETER;
        first = Snapshot->Ranges[index].gpu_va & ~page_mask;
        end = Snapshot->Ranges[index].gpu_va +
              Snapshot->Ranges[index].length;
        pages_in_range = ((end - 1u) & ~page_mask) /
                             NTASI_AGX_BO_UAT_PAGE_SIZE -
                         first / NTASI_AGX_BO_UAT_PAGE_SIZE + 1u;
        if (pages_in_range > AGXW_READ_PUBLICATION_PLAN_MAX_PAGES ||
            capacity64 > AGXW_READ_PUBLICATION_PLAN_MAX_PAGES -
                             pages_in_range)
            return STATUS_BUFFER_OVERFLOW;
        capacity64 += pages_in_range;
    }
    if (capacity64 == 0u)
        return STATUS_NOT_FOUND;
    bytes = (SIZE_T)capacity64 * sizeof(*pages);
    pages = (struct agxw_submit_publication_page *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED | POOL_FLAG_UNINITIALIZED,
        bytes, AGXW_READ_PUBLICATION_PLAN_TAG);
    if (pages == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (agxw_submit_publication_plan_init(
            &Snapshot->PublicationPlan, pages, (uint32_t)capacity64) !=
        AGXW_SUBMIT_RESOLUTION_HIT) {
        ExFreePoolWithTag(pages, AGXW_READ_PUBLICATION_PLAN_TAG);
        return STATUS_INVALID_DEVICE_STATE;
    }
    Snapshot->PublicationBytes = bytes;
    Snapshot->PublicationAuthority.vm_identity = Snapshot->VmIdentity;
    Snapshot->PublicationAuthority.mapping_generation =
        Snapshot->MappingGeneration;
    Snapshot->PublicationAuthority.direct_binding_generation =
        DirectBindingMutationGeneration;
    Snapshot->PublicationAuthority.pfn_conflict_generation =
        PfnConflictGeneration;
    Snapshot->PublicationAuthority.shadow_lookup_generation =
        ShadowLookupGeneration;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
BOOLEAN AgxwReadRetentionSnapshotPublicationPlanBuildingLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot)
{
    return Snapshot != NULL && Snapshot->PublicationPlan.pages != NULL &&
           Snapshot->PublicationPlan.valid != 0u &&
           Snapshot->PublicationPlan.sealed == 0u &&
           Snapshot->Retention.active_submissions == 0u;
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotRecordDirectPageLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uint64_t GpuVa, uint64_t PhysicalAddress,
    enum agxw_direct_cache_class CacheClass)
{
    int result;

    if (!AgxwReadRetentionSnapshotPublicationPlanBuildingLocked(Snapshot))
        return STATUS_INVALID_DEVICE_STATE;
    result = agxw_submit_publication_plan_append(
        &Snapshot->PublicationPlan, GpuVa, PhysicalAddress, CacheClass);
    if (result == AGXW_SUBMIT_RESOLUTION_HIT)
        return STATUS_SUCCESS;
    return result == AGXW_SUBMIT_RESOLUTION_ERR_FULL
               ? STATUS_BUFFER_OVERFLOW
               : STATUS_DATA_ERROR;
}

_Use_decl_annotations_
VOID AgxwReadRetentionSnapshotAbandonPublicationPlanLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    if (Snapshot == NULL || Snapshot->Retention.active_submissions != 0u)
        return;
    if (Snapshot->PublicationPlan.pages != NULL) {
        ExFreePoolWithTag(
            Snapshot->PublicationPlan.pages,
            AGXW_READ_PUBLICATION_PLAN_TAG);
    }
    Snapshot->PublicationBytes = 0u;
    RtlZeroMemory(
        &Snapshot->PublicationAuthority,
        sizeof(Snapshot->PublicationAuthority));
    RtlZeroMemory(
        &Snapshot->PublicationPlan, sizeof(Snapshot->PublicationPlan));
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotSealPublicationPlanLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    if (!AgxwReadRetentionSnapshotPublicationPlanBuildingLocked(Snapshot))
        return STATUS_INVALID_DEVICE_STATE;
    return agxw_submit_publication_plan_seal(
               &Snapshot->PublicationPlan) ==
                   AGXW_SUBMIT_RESOLUTION_HIT
               ? STATUS_SUCCESS
               : STATUS_DATA_ERROR;
}

_Use_decl_annotations_
BOOLEAN AgxwReadRetentionSnapshotPublicationEpochMatchesLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    uintptr_t VmIdentity, uint64_t MappingGeneration,
    uint64_t DirectBindingMutationGeneration,
    uint64_t PfnConflictGeneration,
    uint64_t ShadowLookupGeneration)
{
    struct agxw_submit_publication_authority current;

    RtlZeroMemory(&current, sizeof(current));
    current.vm_identity = VmIdentity;
    current.mapping_generation = MappingGeneration;
    current.direct_binding_generation = DirectBindingMutationGeneration;
    current.pfn_conflict_generation = PfnConflictGeneration;
    current.shadow_lookup_generation = ShadowLookupGeneration;
    return Snapshot != NULL && Snapshot->PublicationPlan.pages != NULL &&
           Snapshot->PublicationPlan.valid != 0u &&
           Snapshot->PublicationPlan.sealed != 0u &&
           Snapshot->Retention.active_submissions != 0u &&
           agxw_submit_publication_authority_matches(
               &Snapshot->PublicationAuthority, &current) ==
               AGXW_SUBMIT_RESOLUTION_HIT;
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotStagePublicationRangeLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    uint64_t GpuVa, uint64_t Length,
    PAGXW_DIRECT_FLUSH_RUN FlushRun,
    PAGXW_DIRECT_RANGE_PUBLICATION Publication)
{
    uint32_t first_page = 0u;
    uint32_t page_count = 0u;
    uint32_t index;
    int lookup;

    if (Publication != NULL)
        RtlZeroMemory(Publication, sizeof(*Publication));
    if (Adapter == NULL || Snapshot == NULL || Snapshot->Adapter != Adapter ||
        Snapshot->Retention.active_submissions == 0u || FlushRun == NULL ||
        Publication == NULL)
        return STATUS_INVALID_PARAMETER;
    lookup = agxw_submit_publication_plan_lookup_span(
        &Snapshot->PublicationPlan, GpuVa, Length,
        &first_page, &page_count);
    if (lookup == AGXW_SUBMIT_RESOLUTION_MISS)
        return STATUS_NOT_FOUND;
    if (lookup != AGXW_SUBMIT_RESOLUTION_HIT)
        return STATUS_RETRY;
    for (index = 0u; index < page_count; index++) {
        const struct agxw_submit_publication_page *page =
            &Snapshot->PublicationPlan.pages[first_page + index];
        NTSTATUS status;

        if (page->cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED) {
            status = AgxwDirectFlushRunAddWriteCombined(
                Adapter, FlushRun, page->physical);
            if (NT_SUCCESS(status) &&
                FlushRun->WcCertificateDevice != NULL) {
                BOOLEAN inserted = FALSE;
                NTSTATUS certificate_status =
                    AgxwUserUatWcCertificatePublishPageLocked(
                        (PAGXW_DEVICE)FlushRun->WcCertificateDevice,
                        page->gpu_va, page->physical, &inserted);

                if (NT_SUCCESS(certificate_status)) {
                    if (inserted)
                        FlushRun->WcCertificatePublished = TRUE;
                } else {
                    /* Certificate population is optional. The retained plan
                     * already proved this page under the same authority; keep
                     * the publication and disable only later certificate
                     * capture, exactly as the exact walk does. */
                    FlushRun->WcCertificatePublishFailed = TRUE;
                    FlushRun->WcCertificateDevice = NULL;
                }
            }
        } else if (page->cache_class == AGXW_DIRECT_CACHE_WRITEBACK) {
            status = AgxwSkipDirectFlush(Adapter)
                         ? STATUS_SUCCESS
                         : AgxwDirectFlushRunAdd(
                               Adapter, FlushRun, page->physical);
        } else {
            return STATUS_INVALID_DEVICE_STATE;
        }
        if (!NT_SUCCESS(status))
            return status;
        Publication->Pages++;
        if (page->cache_class == AGXW_DIRECT_CACHE_WRITEBACK)
            Publication->WritebackPages++;
        else
            Publication->WriteCombinedPages++;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotBindShadowGenerationLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot, uint64_t ShadowGeneration)
{
    if (Snapshot == NULL || Snapshot->Adapter == NULL ||
        Snapshot->Retention.active_submissions != 0u)
        return STATUS_INVALID_PARAMETER;
    if (Snapshot->ShadowGenerationBound) {
        return Snapshot->ShadowGeneration == ShadowGeneration
                   ? STATUS_SUCCESS
                   : STATUS_RETRY;
    }
    Snapshot->ShadowGeneration = ShadowGeneration;
    Snapshot->ShadowGenerationBound = TRUE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotVisitPhysicalLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uint64_t PhysicalAddress,
    BOOLEAN *RetainedNewAllocation,
    BOOLEAN *ShadowOwned)
{
    return AgxwReadRetentionSnapshotVisitPhysicalCachedLocked(
        Adapter, Snapshot, PhysicalAddress, NULL, NULL, NULL,
        RetainedNewAllocation, ShadowOwned);
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotVisitPhysicalCachedLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uint64_t PhysicalAddress,
    struct agxw_submit_resolution_cache *ResolutionCache,
    const struct agxw_submit_va_resolution *Resolution,
    const struct agxw_submit_resolution_token *Token,
    BOOLEAN *RetainedNewAllocation,
    BOOLEAN *ShadowOwned)
{
    PAGXW_ALLOCATION allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    SIZE_T page_index;
    uint64_t physical;
    uint8_t retained_new = 0u;
    intptr_t result;
    NTSTATUS status;

    if (RetainedNewAllocation != NULL)
        *RetainedNewAllocation = FALSE;
    if (ShadowOwned != NULL)
        *ShadowOwned = FALSE;
    if (Adapter == NULL || Snapshot == NULL ||
        Snapshot->Adapter != Adapter || PhysicalAddress == 0u ||
        Snapshot->Retention.active_submissions != 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    status = AgxwLookupAllocationShadowPhysicalCachedLocked(
        Adapter, physical, ResolutionCache, Resolution, Token,
        &allocation, &page_index);
    if (status == STATUS_NOT_FOUND)
        return STATUS_SUCCESS;
    if (!NT_SUCCESS(status))
        return status;
    if (ShadowOwned != NULL)
        *ShadowOwned = TRUE;
    record = AgxwMemoryFallbackAtLocked(allocation, page_index);
    if (record == NULL || record->State != 2u ||
        record->Allocation != allocation || record->PageIndex != page_index ||
        record->Lookup.Allocation != allocation ||
        record->Lookup.PageIndex != page_index ||
        record->Lookup.PhysicalAddress != physical ||
        record->Lookup.Generation == 0u ||
        record->Backing.PhysicalPages == NULL ||
        record->Backing.PhysicalPages[0] != physical ||
        record->Page.bound == 0u ||
        record->Page.source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return STATUS_INVALID_DEVICE_STATE;
    result = agxw_read_retention_visit_resolved(
        &Snapshot->Retention, &gAgxwReadRetentionOps, Adapter,
        (uintptr_t)allocation, &retained_new);
    if (RetainedNewAllocation != NULL)
        *RetainedNewAllocation = retained_new != 0u ? TRUE : FALSE;
    return AgxwReadRetentionResultToStatus(result);
}

_Use_decl_annotations_
BOOLEAN AgxwReadRetentionSnapshotMatchesLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    uintptr_t VmIdentity, uint64_t MappingGeneration,
    uint64_t ShadowGeneration,
    const struct agxw_submit_read_range *Ranges,
    uint32_t RangeCount)
{
    if (Snapshot == NULL || VmIdentity == 0u || MappingGeneration == 0u ||
        RangeCount > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        (RangeCount != 0u && Ranges == NULL))
        return FALSE;
    return agxw_read_retention_key_matches(
               Snapshot->VmIdentity, Snapshot->MappingGeneration,
               Snapshot->ShadowGeneration,
               Snapshot->ShadowGenerationBound ? 1u : 0u,
               Snapshot->Ranges, Snapshot->RangeCount,
               VmIdentity, MappingGeneration, ShadowGeneration,
               Ranges, RangeCount,
               sizeof(*Ranges)) != 0;
}

_Use_decl_annotations_
BOOLEAN AgxwReadRetentionSnapshotEpochMatchesLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    uintptr_t VmIdentity, uint64_t MappingGeneration,
    uint64_t ShadowGeneration)
{
    return Snapshot != NULL && VmIdentity != 0u &&
           MappingGeneration != 0u &&
           Snapshot->VmIdentity == VmIdentity &&
           Snapshot->MappingGeneration == MappingGeneration &&
           (!Snapshot->ShadowGenerationBound ||
            Snapshot->ShadowGeneration == ShadowGeneration);
}

_Use_decl_annotations_
BOOLEAN AgxwReadRetentionSnapshotAdvanceDisjointMappingLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uintptr_t VmIdentity,
    uint64_t OldMappingGeneration,
    uint64_t NewMappingGeneration,
    uint64_t MutationVa,
    uint64_t MutationLength,
    uint64_t DirectBindingGeneration,
    uint64_t PfnConflictGeneration,
    uint64_t ShadowLookupGeneration)
{
    int overlap;

    if (Snapshot == NULL || Snapshot->Adapter == NULL || VmIdentity == 0u ||
        OldMappingGeneration == 0u || NewMappingGeneration == 0u ||
        OldMappingGeneration == NewMappingGeneration ||
        Snapshot->VmIdentity != VmIdentity ||
        Snapshot->MappingGeneration != OldMappingGeneration ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    overlap = agxw_read_retention_ranges_overlap_span(
        Snapshot->Ranges, Snapshot->RangeCount,
        MutationVa, MutationLength);
    if (overlap != 0)
        return FALSE;

    /* The retained ownership and UAT translations cover only Ranges, so an
     * exact disjoint leaf mutation cannot stale them. The direct-page plan
     * advances only if its global PFN-class and shadow-owner authorities did
     * not change; otherwise it remains stale and final sync walks exactly. */
    Snapshot->MappingGeneration = NewMappingGeneration;
    if (Snapshot->PublicationPlan.pages != NULL &&
        Snapshot->PublicationPlan.valid != 0u &&
        Snapshot->PublicationPlan.sealed != 0u) {
        (VOID)agxw_submit_publication_authority_advance_disjoint(
            &Snapshot->PublicationAuthority,
            OldMappingGeneration, NewMappingGeneration,
            DirectBindingGeneration, PfnConflictGeneration,
            ShadowLookupGeneration);
    }
    return TRUE;
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotAcquireSubmissionLocked(
    PAGXW_ADAPTER Adapter, PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    if (Adapter == NULL || Snapshot == NULL ||
        Snapshot->Adapter != Adapter ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    return AgxwReadRetentionResultToStatus(
        agxw_read_retention_acquire_submission(
            &Snapshot->Retention, &gAgxwReadRetentionOps, Adapter));
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotReleaseSubmissionLocked(
    PAGXW_ADAPTER Adapter, PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    if (Adapter == NULL || Snapshot == NULL ||
        Snapshot->Adapter != Adapter ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    return AgxwReadRetentionResultToStatus(
        agxw_read_retention_release_submission(
            &Snapshot->Retention, &gAgxwReadRetentionOps, Adapter));
}

_Use_decl_annotations_
NTSTATUS AgxwReadRetentionSnapshotValidateLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot)
{
    if (Adapter == NULL || Snapshot == NULL ||
        Snapshot->Adapter != Adapter ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    return AgxwReadRetentionResultToStatus(
        agxw_read_retention_validate(
            &Snapshot->Retention, &gAgxwReadRetentionOps, Adapter));
}

_Use_decl_annotations_
VOID AgxwReadRetentionSnapshotReferenceLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    LONG references;

    if (Snapshot == NULL)
        return;
    references = InterlockedIncrement(&Snapshot->ReferenceCount);
    if (references <= 1) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x4157583cu, (ULONG_PTR)Snapshot,
            (ULONG_PTR)references, 1u);
    }
}

_Use_decl_annotations_
VOID AgxwReadRetentionSnapshotReleaseLocked(
    PAGXW_ADAPTER Adapter, PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    LONG references;
    SIZE_T snapshot_bytes;

    if (Adapter == NULL || Snapshot == NULL ||
        Snapshot->Adapter != Adapter)
        return;
    references = InterlockedDecrement(&Snapshot->ReferenceCount);
    if (references > 0)
        return;
    if (references < 0 ||
        agxw_read_retention_release(
            &Snapshot->Retention, &gAgxwReadRetentionOps, Adapter) !=
            AGXW_READ_RETENTION_OK) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x4157583du, (ULONG_PTR)Snapshot,
            (ULONG_PTR)references, 1u);
    }
    AgxwReadRetentionSnapshotAbandonPublicationPlanLocked(Snapshot);
    snapshot_bytes = FIELD_OFFSET(
        AGXW_READ_RETENTION_SNAPSHOT, Ranges) +
        (SIZE_T)Snapshot->RangeCount * sizeof(Snapshot->Ranges[0]);
    RtlZeroMemory(Snapshot, snapshot_bytes);
    ExFreePoolWithTag(Snapshot, AGXW_READ_RETENTION_SNAPSHOT_TAG);
}

_Use_decl_annotations_
uint64_t AgxwReadRetentionSnapshotVisitedPagesLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot)
{
    return Snapshot != NULL ? Snapshot->VisitedPages : 0u;
}

_Use_decl_annotations_
VOID AgxwReadRetentionSnapshotNoteVisitedPageLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    AgxwReadRetentionSnapshotNoteVisitedPagesLocked(Snapshot, 1u);
}

_Use_decl_annotations_
VOID AgxwReadRetentionSnapshotNoteVisitedPagesLocked(
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot, uint64_t PageCount)
{
    if (Snapshot == NULL || PageCount == 0u ||
        Snapshot->VisitedPages == UINT64_MAX)
        return;
    if (PageCount > UINT64_MAX - Snapshot->VisitedPages)
        Snapshot->VisitedPages = UINT64_MAX;
    else
        Snapshot->VisitedPages += PageCount;
}

_Use_decl_annotations_
uint32_t AgxwReadRetentionSnapshotAllocationCountLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot)
{
    return Snapshot != NULL ? Snapshot->Retention.count : 0u;
}

_Use_decl_annotations_
BOOLEAN AgxwReadRetentionSnapshotContainsAllocationLocked(
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    PAGXW_ALLOCATION Allocation)
{
    return Snapshot != NULL && Allocation != NULL &&
           agxw_read_retention_contains(
               &Snapshot->Retention, (uintptr_t)Allocation) != 0;
}

_Use_decl_annotations_
NTSTATUS AgxwReferenceAllocationShadowPhysicalForSubmissionLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    return AgxwReferenceAllocationShadowPhysicalForSubmissionCachedLocked(
        Adapter, PhysicalAddress, NULL, NULL, NULL, Reference);
}

_Use_decl_annotations_
NTSTATUS AgxwReferenceAllocationShadowPhysicalForSubmissionCachedLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    struct agxw_submit_resolution_cache *ResolutionCache,
    const struct agxw_submit_va_resolution *Resolution,
    const struct agxw_submit_resolution_token *Token,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    PAGXW_ALLOCATION allocation;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    struct ntasi_agx_bo_shadow_page *page;
    SIZE_T page_index;
    uint64_t physical;
    LONG references;
    NTSTATUS status;

    if (Reference != NULL)
        RtlZeroMemory(Reference, sizeof(*Reference));
    if (Adapter == NULL || Reference == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    status = AgxwLookupAllocationShadowPhysicalCachedLocked(
        Adapter, physical, ResolutionCache, Resolution, Token,
        &allocation, &page_index);
    if (!NT_SUCCESS(status))
        return status;
    record = AgxwMemoryFallbackAtLocked(allocation, page_index);
    if (record == NULL || record->State != 2u ||
        record->Allocation != allocation || record->PageIndex != page_index ||
        record->Lookup.Allocation != allocation ||
        record->Lookup.PageIndex != page_index ||
        record->Lookup.PhysicalAddress != physical ||
        record->Lookup.Generation == 0u ||
        record->Backing.PhysicalPages == NULL ||
        record->Backing.PhysicalPages[0] != physical ||
        record->Page.bound == 0u ||
        record->Page.source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return STATUS_INVALID_DEVICE_STATE;
    page = &record->Page;
    references = InterlockedIncrement(&allocation->SubmissionReferenceCount);
    if (references <= 0) {
        (VOID)InterlockedDecrement(&allocation->SubmissionReferenceCount);
        return STATUS_INTEGER_OVERFLOW;
    }
    Reference->Allocation = allocation;
    Reference->PageIndex = record->PageIndex;
    Reference->PhysicalAddress = record->Backing.PhysicalPages[0];
    Reference->Generation = record->Lookup.Generation;
    RtlCopyMemory(
        Reference->SourcePa, page->source_pa,
        sizeof(Reference->SourcePa));
    return STATUS_SUCCESS;
}

NTSTATUS AgxwReferenceAllocationShadowRecordForSubmissionLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation, SIZE_T PageIndex,
    uint64_t PhysicalAddress, PAGXW_ALLOCATION_FALLBACK_RECORD Record,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    struct ntasi_agx_bo_shadow_page *page;
    uint64_t physical;
    LONG references;

    if (Reference != NULL)
        RtlZeroMemory(Reference, sizeof(*Reference));
    if (Adapter == NULL || Allocation == NULL || Record == NULL ||
        Reference == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    if (Record->State != 2u ||
        Record->Allocation != Allocation || Record->PageIndex != PageIndex ||
        Record->Lookup.Allocation != Allocation ||
        Record->Lookup.PageIndex != PageIndex ||
        Record->Lookup.PhysicalAddress != physical ||
        Record->Lookup.Generation == 0u ||
        Record->Backing.PhysicalPages == NULL ||
        Record->Backing.PhysicalPages[0] != physical ||
        Record->Page.bound == 0u ||
        Record->Page.source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return STATUS_INVALID_DEVICE_STATE;
    page = &Record->Page;
    references = InterlockedIncrement(&Allocation->SubmissionReferenceCount);
    if (references <= 0) {
        (VOID)InterlockedDecrement(&Allocation->SubmissionReferenceCount);
        return STATUS_INTEGER_OVERFLOW;
    }
    Reference->Allocation = Allocation;
    Reference->PageIndex = Record->PageIndex;
    Reference->PhysicalAddress = Record->Backing.PhysicalPages[0];
    Reference->Generation = Record->Lookup.Generation;
    RtlCopyMemory(
        Reference->SourcePa, page->source_pa,
        sizeof(Reference->SourcePa));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwRetainPrimaryWriteAllocationByPhysicalExLocked(
    PAGXW_ADAPTER Adapter,
    uint64_t PhysicalAddress,
    PAGXW_ALLOCATION *AllocationOut,
    BOOLEAN *IsCanonicalDirectScanoutOut,
    SIZE_T *PageIndexOut)
{
    AGXW_ALLOCATION *allocation = NULL;
    SIZE_T page_index = 0u;
    uint64_t physical;
    NTSTATUS status;

    if (AllocationOut != NULL)
        *AllocationOut = NULL;
    if (IsCanonicalDirectScanoutOut != NULL)
        *IsCanonicalDirectScanoutOut = FALSE;
    if (PageIndexOut != NULL)
        *PageIndexOut = 0u;
    if (Adapter == NULL || AllocationOut == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, physical, &allocation, &page_index);
    if (!NT_SUCCESS(status) || allocation == NULL)
        return STATUS_NOT_FOUND;
    if (!allocation->DirectScanout)
        return STATUS_NOT_FOUND;
    if (InterlockedIncrement(&allocation->SubmissionReferenceCount) <= 0) {
        (VOID)InterlockedDecrement(&allocation->SubmissionReferenceCount);
        return STATUS_INTEGER_OVERFLOW;
    }
    if (InterlockedIncrement(&allocation->PrimaryWriteReferenceCount) <= 0) {
        (VOID)InterlockedDecrement(&allocation->PrimaryWriteReferenceCount);
        (VOID)InterlockedDecrement(&allocation->SubmissionReferenceCount);
        return STATUS_INTEGER_OVERFLOW;
    }
    *AllocationOut = allocation;
    if (IsCanonicalDirectScanoutOut != NULL) {
        *IsCanonicalDirectScanoutOut =
            (AgxwAllocationOwnsCanonicalBacking(allocation) &&
             allocation->Plan.cpu_visible == 0u) ? TRUE : FALSE;
    }
    if (PageIndexOut != NULL)
        *PageIndexOut = page_index;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwRetainPrimaryWriteAllocationByPhysicalLocked(
    PAGXW_ADAPTER Adapter,
    uint64_t PhysicalAddress,
    PAGXW_ALLOCATION *AllocationOut)
{
    return AgxwRetainPrimaryWriteAllocationByPhysicalExLocked(
        Adapter, PhysicalAddress, AllocationOut, NULL, NULL);
}

_Use_decl_annotations_
VOID AgxwReleasePrimaryWriteAllocationLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION Allocation,
    BOOLEAN Succeeded)
{
    if (Adapter == NULL || Allocation == NULL ||
        !AgxwAllocationValid(Allocation, Adapter))
        return;
    if (Succeeded)
        (VOID)InterlockedIncrement(&Allocation->GpuWriteCompletedCount);
    if (InterlockedDecrement(&Allocation->PrimaryWriteReferenceCount) < 0)
        (VOID)InterlockedExchange(&Allocation->PrimaryWriteReferenceCount, 0);
    if (InterlockedDecrement(&Allocation->SubmissionReferenceCount) < 0)
        (VOID)InterlockedExchange(&Allocation->SubmissionReferenceCount, 0);
}

_Use_decl_annotations_
NTSTATUS AgxwRetainPrimaryReadAllocationByPhysicalLocked(
    PAGXW_ADAPTER Adapter,
    uint64_t PhysicalAddress,
    PAGXW_ALLOCATION *AllocationOut)
{
    AGXW_ALLOCATION *allocation = NULL;
    SIZE_T page_index = 0u;
    uint64_t physical;
    NTSTATUS status;

    if (AllocationOut != NULL)
        *AllocationOut = NULL;
    if (Adapter == NULL || AllocationOut == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, physical, &allocation, &page_index);
    if (!NT_SUCCESS(status) || allocation == NULL)
        return STATUS_NOT_FOUND;
    if (InterlockedIncrement(&allocation->SubmissionReferenceCount) <= 0) {
        (VOID)InterlockedDecrement(&allocation->SubmissionReferenceCount);
        return STATUS_INTEGER_OVERFLOW;
    }
    *AllocationOut = allocation;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwReleasePrimaryReadAllocationLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION Allocation)
{
    if (Adapter == NULL || Allocation == NULL ||
        !AgxwAllocationValid(Allocation, Adapter))
        return;
    if (InterlockedDecrement(&Allocation->SubmissionReferenceCount) < 0)
        (VOID)InterlockedExchange(&Allocation->SubmissionReferenceCount, 0);
}

_Use_decl_annotations_
VOID AgxwDereferenceAllocationShadowForSubmissionLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || Reference == NULL ||
        Reference->Allocation == NULL)
        return;
    allocation = Reference->Allocation;
    if (AgxwAllocationValid(allocation, Adapter) &&
        Reference->GpuWriteOwned == 0u &&
        InterlockedDecrement(&allocation->SubmissionReferenceCount) < 0) {
        (VOID)InterlockedExchange(
            &allocation->SubmissionReferenceCount, 0);
    }
    RtlZeroMemory(Reference, sizeof(*Reference));
}

_Use_decl_annotations_
NTSTATUS AgxwValidateAllocationShadowReferenceForSubmissionLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_SUBMISSION_SHADOW_REFERENCE *Reference)
{
    struct ntasi_agx_bo_shadow_page *page;

    return AgxwValidateSubmissionShadowReferenceLocked(
        Adapter, Reference, &page);
}

_Use_decl_annotations_
NTSTATUS AgxwMarkAllocationShadowReferenceGpuDirtyLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    struct ntasi_agx_bo_shadow_page *page;
    NTSTATUS status = AgxwValidateSubmissionShadowReferenceLocked(
        Adapter, Reference, &page);

    if (!NT_SUCCESS(status))
        return status;
    if (Reference->Finalized != 0u)
        return STATUS_INVALID_DEVICE_STATE;
    if (Reference->GpuWriteOwned != 0u)
        return STATUS_SUCCESS;
    if (page->cpu_authoritative != 0u)
        return STATUS_SUCCESS;
    if (AgxwMemoryFallbackAtLocked(
            Reference->Allocation, Reference->PageIndex) == NULL)
        return STATUS_RETRY;
    if (page->gpu_dirty != 0u) {
        /* The adapter-wide shadow submission gate keeps GPU writers
         * serialized through their terminal.  A CPU-inaccessible allocation
         * may therefore begin the next GPU write while its previous completed
         * bytes remain authoritative in the same native backing.  Record the
         * prior ownership so a failed new terminal preserves those bytes.
         * CPU-visible allocations are always published at completion and a
         * dirty page here still means a broken ownership transition. */
        if (Reference->Allocation->Plan.cpu_visible != 0u ||
            AgxwAllocationShadowNeedsSourceCoherency(Reference->Allocation) ||
            AgxwAllocationOwnsCanonicalBacking(Reference->Allocation))
            return STATUS_DEVICE_BUSY;
        Reference->GpuDirtyPreexisting = 1u;
        Reference->GpuWriteOwned = 1u;
        return STATUS_SUCCESS;
    }
    if (ntasi_agx_bo_shadow_mark_gpu_dirty(page) !=
        NTASI_AGX_BO_BACKING_OK) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    (VOID)InterlockedIncrement(&Adapter->AllocationShadowDirtyPages);
    Reference->GpuWriteOwned = 1u;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwFinalizeAllocationShadowReferenceLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference,
    BOOLEAN CopyOut,
    BOOLEAN ClearDirty)
{
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_ALLOCATION_SOURCE_ALIAS alias;
    PAGXW_KERNEL_ALLOCATION backing;
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    PVOID source_mapping = NULL;
    SIZE_T subpage;
    NTSTATUS status;
    uint32_t diagnostic_page_or = 0u;

    if (Reference->Finalized != 0u)
        return STATUS_SUCCESS;
    /* Part 4 (the GPU off; the orphan rule, kept only in this form): work
     * that was in flight when the adapter died. Whatever it wrote is not
     * trusted, its record may already be released and its source pages
     * Windows' again: write nothing back, touch no record, alias or backing;
     * finalize and drop the count. Every allocation, every process. */
    if (InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) != 0 &&
        Reference->Allocation != NULL &&
        AgxwAllocationValid(Reference->Allocation, Adapter)) {
        Reference->GpuWriteOwned = 0u;
        Reference->Finalized = 1u;
        (VOID)InterlockedIncrement(&Adapter->PagingDeadCompletions);
        if (InterlockedDecrement(
                &Reference->Allocation->SubmissionReferenceCount) < 0) {
            (VOID)InterlockedExchange(
                &Reference->Allocation->SubmissionReferenceCount, 0);
            return STATUS_INVALID_DEVICE_STATE;
        }
        return STATUS_SUCCESS;
    }
    status = AgxwValidateSubmissionShadowReferenceLocked(
        Adapter, Reference, &page);
    if (!NT_SUCCESS(status))
        return status;
    if (Reference->GpuWriteOwned == 0u) {
        if (page->cpu_authoritative == 0u)
            return STATUS_INVALID_DEVICE_STATE;
        /* MarkDirty deliberately accepts a CPU-authoritative page without
         * taking GPU ownership.  It still retained one allocation lifetime
         * reference, which must terminalize exactly once here. */
        Reference->Finalized = 1u;
        if (InterlockedDecrement(
                &Reference->Allocation->SubmissionReferenceCount) < 0) {
            (VOID)InterlockedExchange(
                &Reference->Allocation->SubmissionReferenceCount, 0);
            return STATUS_INVALID_DEVICE_STATE;
        }
        return STATUS_SUCCESS;
    }
    record = AgxwMemoryFallbackAtLocked(
        Reference->Allocation, Reference->PageIndex);
    if (record == NULL)
        return STATUS_RETRY;
    alias = &record->Alias;
    backing = &record->Backing;
    if ((CopyOut || ClearDirty) &&
        (Reference->Allocation->ScanoutDonor ||
         Reference->Allocation->DirectScanout) &&
        AgxwDiagnosticsCaptureEnabled(Adapter)) {
        const volatile UCHAR *bytes =
            (const volatile UCHAR *)backing->CpuAddress;
        SIZE_T quarter;
        SIZE_T byte;

        /* The donor carveout has one permanent noncached CPU mapping.  Read
         * that mapping directly: creating a cached diagnostic alias for DCP
         * memory would itself violate the ARM64 attribute contract.  Four
         * cacheline-sized probes cover the page without putting a 16 KiB scan
         * inside the completion lock. */
        KeMemoryBarrier();
        for (quarter = 0u; quarter < 4u; quarter++) {
            SIZE_T offset =
                quarter * (NTASI_AGX_BO_UAT_PAGE_SIZE / 4u);

            for (byte = 0u; byte < 16u; byte++)
                diagnostic_page_or |= bytes[offset + byte];
        }
        Reference->DiagnosticSampled = 1u;
        Reference->DiagnosticByteOr = (uint8_t)diagnostic_page_or;
        (VOID)InterlockedIncrement(
            &Adapter->ScanoutWritebackSamplePages);
        if (diagnostic_page_or != 0u) {
            (VOID)InterlockedIncrement(
                &Adapter->ScanoutWritebackNonzeroPages);
            (VOID)InterlockedOr(
                &Adapter->ScanoutWritebackByteOr,
                (LONG)diagnostic_page_or);
        }
        (VOID)InterlockedExchange(
            &Adapter->ScanoutWritebackLastPageOr,
            (LONG)diagnostic_page_or);
    }
    if (CopyOut) {
        if (!AgxwAllocationShadowSourceLiveLocked(
                Adapter, Reference->Allocation, record)) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowStaleCopyOuts);
            (VOID)InterlockedExchange(
                &Adapter->AllocationShadowStaleLastPaLow,
                (LONG)(uint32_t)Reference->SourcePa[0]);
            (VOID)InterlockedExchange(
                &Adapter->AllocationShadowStaleLastPaHigh,
                (LONG)(uint32_t)(Reference->SourcePa[0] >> 32));
            /* VidMm detached this aperture before the Event completion
             * worker could copy the private shadow back.  The captured PFNs
             * may already have been recycled, so neither the retained alias
             * nor any source byte is safe to touch.  This condition cannot
             * become copyable by retrying: the mapping ledger is the sole
             * source-lifetime authority.  Finalize the token-owned shadow as
             * a discarded stale write and let the already-observed firmware
             * terminal reach dxgkrnl.  Keeping it dirty returned STATUS_RETRY
             * forever, stranded the ordered fence head, and caused 0x116.
             *
             * The allocation/ref and dirty-page ledgers are released by the
             * common tail below, exactly as for an explicit failed terminal;
             * only the Windows-visible successful scheduler outcome remains
             * unchanged. */
            CopyOut = FALSE;
        }
    }
    if (CopyOut) {
        if (alias->Mdl == NULL ||
            !AgxwMemorySourceAliasMatches(alias, Reference->SourcePa))
            return STATUS_NOT_FOUND;
        source_mapping = AgxwMemorySourceAliasMapLocked(
            Adapter, alias, 0u);
        if (source_mapping == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        KeFlushIoBuffers(
            backing->Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            RtlCopyMemory(
                (PUCHAR)source_mapping + subpage * PAGE_SIZE,
                (PUCHAR)backing->CpuAddress + subpage * PAGE_SIZE,
                PAGE_SIZE);
        }
        if (alias->CacheType != MmCached) {
            KeFlushWriteBuffer();
            KeFlushIoBuffers(alias->Mdl, TRUE, TRUE);
        } else {
            KeFlushIoBuffers(alias->Mdl, FALSE, TRUE);
        }
        KeMemoryBarrier();
        AgxwMemorySourceAliasUnmapLocked(
            Adapter, alias, source_mapping, 0u);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->AllocationShadowCopyOutBytes,
            (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
    }
    if (ClearDirty && page->gpu_dirty != 0u) {
        if (ntasi_agx_bo_shadow_complete_copy_out(page) !=
            NTASI_AGX_BO_BACKING_OK) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        (VOID)InterlockedDecrement(&Adapter->AllocationShadowDirtyPages);
    }
    Reference->GpuWriteOwned = 0u;
    Reference->Finalized = 1u;
    if (InterlockedDecrement(
            &Reference->Allocation->SubmissionReferenceCount) < 0) {
        (VOID)InterlockedExchange(
            &Reference->Allocation->SubmissionReferenceCount, 0);
        return STATUS_INVALID_DEVICE_STATE;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwCopyAllocationShadowReferenceForCpuLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    NTSTATUS status = AgxwFinalizeAllocationShadowReferenceLocked(
        Adapter, Reference, TRUE, TRUE);

    if (!NT_SUCCESS(status))
        (VOID)InterlockedIncrement(&Adapter->AllocationShadowSyncFailures);
    return status;
}

_Use_decl_annotations_
BOOLEAN AgxwAllocationShadowReferenceNeedsCpuPublishLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_SUBMISSION_SHADOW_REFERENCE *Reference)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || Reference == NULL ||
        Reference->Allocation == NULL)
        return TRUE;
    allocation = Reference->Allocation;
    if (!AgxwAllocationValid(allocation, Adapter))
        return TRUE;
    return (allocation->Plan.cpu_visible != 0u ||
            AgxwAllocationShadowNeedsSourceCoherency(allocation)) ? TRUE : FALSE;
}

_Use_decl_annotations_
NTSTATUS AgxwCompleteAllocationShadowReferenceLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference,
    BOOLEAN Succeeded)
{
    AGXW_ALLOCATION *allocation;
    BOOLEAN copy_out;
    BOOLEAN clear_dirty;
    BOOLEAN had_gpu_write;
    NTSTATUS status;

    if (Adapter == NULL || Reference == NULL ||
        Reference->Allocation == NULL)
        return STATUS_INVALID_PARAMETER;
    allocation = Reference->Allocation;
    if (!AgxwAllocationValid(allocation, Adapter))
        return STATUS_INVALID_DEVICE_STATE;

    had_gpu_write = Reference->GpuWriteOwned != 0u;
    copy_out = Succeeded &&
               (allocation->Plan.cpu_visible != 0u ||
                AgxwAllocationShadowNeedsSourceCoherency(allocation));
    /* Successful GPU-only resources keep their native backing authoritative.
     * Canonical direct-scanout backing also needs no copy, but clears the bit
     * so the display worker observes the exact firmware terminal.  A failed
     * submission clears only dirtiness first acquired by that submission;
     * otherwise it preserves the preceding completed GPU contents. */
    clear_dirty = copy_out || AgxwAllocationOwnsCanonicalBacking(allocation) ||
                  (!Succeeded && Reference->GpuDirtyPreexisting == 0u);
    status = AgxwFinalizeAllocationShadowReferenceLocked(
        Adapter, Reference, copy_out, clear_dirty);
    if (!NT_SUCCESS(status)) {
        (VOID)InterlockedIncrement(&Adapter->AllocationShadowSyncFailures);
    } else if (Succeeded && had_gpu_write) {
        /* The firmware terminal for this reference is in. Whatever else this
         * allocation is, it now holds bytes a GPU write produced, so the
         * display worker may publish it. Recorded before the diagnostics gate
         * below because publication correctness must not depend on the
         * diagnostics level. */
        (VOID)InterlockedIncrement(&allocation->GpuWriteCompletedCount);
    }
    if (NT_SUCCESS(status) && Succeeded && had_gpu_write &&
        AgxwDiagnosticsCountersEnabled(Adapter)) {
        if (AgxwAllocationOwnsCanonicalBacking(allocation)) {
            (VOID)InterlockedIncrement64(
                &Adapter->SubmitPerfWritebackCanonicalRefs);
        } else if (!copy_out) {
            (VOID)InterlockedIncrement64(
                &Adapter->SubmitPerfWritebackDeferredRefs);
        }
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwCopyAllocationShadowReferenceRunForCpuLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE *References,
    uint32_t ReferenceCount)
{
    AGXW_SOURCE_ALIAS_BATCH batch;
    PAGXW_ALLOCATION allocation;
    SIZE_T first_page;
    SIZE_T run;
    SIZE_T byte_count;
    uint32_t index;
    BOOLEAN usable = TRUE;

    if (Adapter == NULL || References == NULL || ReferenceCount < 2u ||
        ReferenceCount > AGXW_SOURCE_ALIAS_BATCH_PAGES ||
        KeGetCurrentIrql() != PASSIVE_LEVEL || References[0] == NULL ||
        References[0]->Allocation == NULL)
        return STATUS_INVALID_PARAMETER;
    allocation = References[0]->Allocation;
    first_page = References[0]->PageIndex;
    if (!AgxwAllocationValid(allocation, Adapter) ||
        first_page >= allocation->ShadowPageCount ||
        (SIZE_T)ReferenceCount > allocation->ShadowPageCount - first_page)
        return STATUS_INVALID_PARAMETER;

    /* The hash table in the token backing only proves membership.  Re-prove
     * the ordered allocation identity and the still-live VidMm source PFNs
     * before mapping a larger alias; DeviceLock keeps both ledgers stable
     * through the copy. */
    for (index = 0u; index < ReferenceCount; index++) {
        PAGXW_SUBMISSION_SHADOW_REFERENCE reference = References[index];
        PAGXW_ALLOCATION_FALLBACK_RECORD record;
        NTSTATUS status;

        if (reference == NULL || reference->Allocation != allocation ||
            reference->PageIndex != first_page + index ||
            reference->GpuWriteOwned == 0u ||
            reference->Finalized != 0u)
            return STATUS_INVALID_DEVICE_STATE;
        status = AgxwValidateAllocationShadowReferenceForSubmissionLocked(
            Adapter, reference);
        if (!NT_SUCCESS(status))
            return status;
        record = AgxwMemoryFallbackAtLocked(
            allocation, reference->PageIndex);
        if (record == NULL ||
            !AgxwAllocationShadowSourceLiveLocked(
                Adapter, allocation, record) ||
            !AgxwMemorySourceAliasMatches(
                &record->Alias, reference->SourcePa))
            return STATUS_NOT_FOUND;
    }

    run = AgxwMemorySourceAliasBatchMapLocked(
        Adapter, allocation->FallbackRecords, first_page,
        first_page + ReferenceCount, &batch, &usable);
    if (run != ReferenceCount) {
        if (run != 0u)
            AgxwMemorySourceAliasBatchUnmapLocked(&batch);
        return usable ? STATUS_NOT_SUPPORTED :
                        STATUS_INSUFFICIENT_RESOURCES;
    }
    byte_count = run * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;

    /* This is byte-for-byte the former per-page publication boundary: read
     * the GPU-owned cached shadow only after invalidation, copy into the
     * cache-class-correct VidMm alias, then clean it for all CPU consumers.
     * The only change is one map/flush/unmap per run instead of per page. */
    KeFlushIoBuffers(batch.BackingMdl, TRUE, TRUE);
    if (batch.Alias.CacheType != MmCached) {
        KeFlushIoBuffers(batch.Alias.Mdl, TRUE, TRUE);
    }
    KeMemoryBarrier();
    RtlCopyMemory(batch.Mapping, batch.BackingMapping, byte_count);
    if (batch.Alias.CacheType != MmCached) {
        KeFlushWriteBuffer();
        KeFlushIoBuffers(batch.Alias.Mdl, TRUE, TRUE);
    } else {
        KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
    }
    KeMemoryBarrier();
    AgxwMemorySourceAliasBatchUnmapLocked(&batch);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowCopyOutBytes, (LONG64)byte_count);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDiscardAllocationShadowReferenceGpuDirtyLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference)
{
    return AgxwFinalizeAllocationShadowReferenceLocked(
        Adapter, Reference, FALSE, TRUE);
}



_Use_decl_annotations_
BOOLEAN AgxwShadowGateAborted(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || Adapter->Stopping)
        return TRUE;
    return InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0 ||
           InterlockedCompareExchange(&Adapter->CompletionPoisoned, 0, 0) != 0 ||
           InterlockedCompareExchange(&Adapter->MailboxQuiescing, 0, 0) != 0;
}

_Use_decl_annotations_
BOOLEAN AgxwTryAcquireAllocationShadowSubmission(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || AgxwShadowGateAborted(Adapter))
        return FALSE;
    if (InterlockedCompareExchange(
            &Adapter->AllocationShadowSubmissionOwned, 1, 0) != 0)
        return FALSE;
    /* Clear the SynchronizationEvent while we are the sole owner so a later
     * blocking waiter sleeps until our matching release signals it. */
    (VOID)KeResetEvent(&Adapter->AllocationShadowSubmissionEvent);
    (VOID)InterlockedIncrement(&Adapter->AllocationShadowGateAcquireCount);
    if (InterlockedCompareExchange(
            &Adapter->AllocationShadowGateHighWater, 0, 0) < 1) {
        (VOID)InterlockedExchange(
            &Adapter->AllocationShadowGateHighWater, 1);
    }
    return TRUE;
}

_Use_decl_annotations_
VOID AgxwWakeAllocationShadowWaiters(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    (VOID)KeSetEvent(
        &Adapter->AllocationShadowSubmissionEvent, IO_NO_INCREMENT, FALSE);
}

_Use_decl_annotations_
NTSTATUS AgxwAcquireAllocationShadowSubmission(PAGXW_ADAPTER Adapter)
{
    LARGE_INTEGER timeout;
    NTSTATUS status;
    ULONG attempts = 0u;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    timeout.QuadPart = AGXW_ALLOCATION_SHADOW_WAIT_100NS;
    for (;;) {
        if (AgxwShadowGateAborted(Adapter)) {
            /* Cascade-wake any concurrent waiters on this SynchronizationEvent
             * so TDR/stop drains transient owners immediately instead of
             * stalling until the 15 s gate timeout expires. */
            AgxwWakeAllocationShadowWaiters(Adapter);
            return STATUS_DEVICE_REMOVED;
        }
        if (KeReadStateEvent(
                &Adapter->AllocationShadowSubmissionEvent) == 0) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowGateWaitCount);
        }
        status = KeWaitForSingleObject(
            &Adapter->AllocationShadowSubmissionEvent, Executive,
            KernelMode, FALSE, &timeout);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if (AgxwShadowGateAborted(Adapter)) {
            AgxwWakeAllocationShadowWaiters(Adapter);
            return STATUS_DEVICE_REMOVED;
        }
        if (InterlockedCompareExchange(
                &Adapter->AllocationShadowSubmissionOwned, 1, 0) == 0) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowGateAcquireCount);
            if (InterlockedCompareExchange(
                    &Adapter->AllocationShadowGateHighWater, 0, 0) < 1) {
                (VOID)InterlockedExchange(
                    &Adapter->AllocationShadowGateHighWater, 1);
            }
            return STATUS_SUCCESS;
        }
        /* Bound the acquire.  If a prior submission's GPU work never completes
         * it pins ownership forever; without a cap this loop blocks every later
         * submit at PASSIVE on dxgkrnl's scheduler thread and wedges the
         * serialized node (and the whole guest -- observed while iterating the
         * compute-execution stall).  Fail the DDI after a bounded interval so
         * the system stays live and re-triggering no longer needs a hardware
         * reboot.  Only a genuine wait timeout counts toward the cap; a signaled
         * event lost to a CAS race just retries. */
        if (status == STATUS_TIMEOUT &&
            ++attempts >= AGXW_ALLOCATION_SHADOW_WAIT_MAX_ATTEMPTS) {
            (VOID)InterlockedIncrement(
                &Adapter->AllocationShadowSubmissionTimeouts);
            return STATUS_IO_TIMEOUT;
        }
    }
}

_Use_decl_annotations_
VOID AgxwReleaseAllocationShadowSubmission(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL) {
        return;
    }
    if (InterlockedExchange(
            &Adapter->AllocationShadowSubmissionOwned, 0) != 0) {
        (VOID)KeSetEvent(
            &Adapter->AllocationShadowSubmissionEvent, IO_NO_INCREMENT,
            FALSE);
        if (!AgxwShadowGateAborted(Adapter) &&
            (InterlockedCompareExchange(
                 &Adapter->PreemptHeldSubmitCount, 0, 0) > 0 ||
             InterlockedCompareExchange(
                 &Adapter->FenceDependencyPendingCount, 0, 0) > 0)) {
            (void)AgxwCompletionKickSchedulerWorker(Adapter);
        }
    }
}


/* DeviceLock is held at PASSIVE_LEVEL. Build one exact AGX-visible native-page
 * vector for scanout. Direct 4-KiB groups retain their durable aperture-map
 * generation; fragmented groups retain the sparse fallback record/generation.
 * Phase 1 validates the complete range. Phase 2 performs only bounded counter
 * increments, so a refused request cannot leave a partial pin. */
_Use_decl_annotations_
/* Copy the application's primary into the driver-owned backing pages that were
 * substituted for it.
 *
 * Only reachable for a primary that is not natively 16KiB-contiguous.  The
 * backing is what DCP actually scans out, so this copy is not an optimisation
 * detail -- it is the only thing that makes the panel show the current frame.
 * It must therefore run on every present of such a surface, not just at map
 * time, which is why it is factored out of the map path. */
static NTSTATUS AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation)
{
    BOOLEAN batch_usable = TRUE;
    SIZE_T page_index;

    if (Adapter == NULL || Allocation == NULL ||
        Allocation->FallbackRecords == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Adapter->G17PrimaryWriteContract &&
        (AgxwAllocationOwnsCanonicalBacking(Allocation) || AgxwStandardPrimary(Allocation)))
        return STATUS_NOT_SUPPORTED; /* never overwrite GPU-owned primary bytes */
    /* Whole surface, one mapping per AGXW_SOURCE_ALIAS_BATCH_PAGES run: three
     * map/unmap pairs for the 1452-page primary instead of 1452, and three
     * multi-processor TLB shootdowns per refresh instead of 1452.  An
     * unprovisioned or busy batch window is not a failure to copy -- the
     * per-page window below is the unchanged original path. */
    page_index = 0u;
    while (page_index < Allocation->ShadowPageCount) {
        AGXW_SOURCE_ALIAS_BATCH batch;
        PAGXW_ALLOCATION_FALLBACK_RECORD record;
        PVOID source_mapping;
        SIZE_T run = 0u;

        if (batch_usable)
            run = AgxwMemorySourceAliasBatchMapLocked(
                Adapter, Allocation->FallbackRecords, page_index,
                Allocation->ShadowPageCount, &batch, &batch_usable);
        if (run != 0u) {
            SIZE_T bytes = run * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;

            /* Identical cache maintenance to the per-page sequence below,
             * over the identical physical pages, in three calls instead of
             * three per page: clean the source the compositor just wrote,
             * invalidate the backing DCP scans out, copy, clean the backing. */
            KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
            KeFlushIoBuffers(batch.BackingMdl, TRUE, TRUE);
            KeMemoryBarrier();
            RtlCopyMemory(
                batch.BackingCpuAddress, batch.Mapping, bytes);
            KeFlushIoBuffers(batch.BackingMdl, FALSE, TRUE);
            KeMemoryBarrier();
            AgxwMemorySourceAliasBatchUnmapLocked(&batch);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AllocationShadowCopyInBytes, (LONG64)bytes);
            page_index += run;
            continue;
        }
        record = &Allocation->FallbackRecords[page_index];
        source_mapping = AgxwMemorySourceAliasMapLocked(
            Adapter, &record->Alias, 0u);
        if (source_mapping == NULL) {
            AgxwCddNoteAliasMapFail(
                Adapter, page_index, AGXW_CDD_ALIAS_SITE_REFRESH_PAGE);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        KeFlushIoBuffers(record->Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(record->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(
            record->Backing.CpuAddress, source_mapping,
            NTASI_AGX_BO_UAT_PAGE_SIZE);
        KeFlushIoBuffers(record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwMemorySourceAliasUnmapLocked(
            Adapter, &record->Alias, source_mapping, 0u);
        (VOID)InterlockedIncrement(
            &Adapter->AllocationSourceAliasBatchPerPageCopies);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->AllocationShadowCopyInBytes,
            (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
        page_index++;
    }
    return STATUS_SUCCESS;
}

/* Per-present refresh of a fallback-backed scanout surface.  Takes the memory
 * lock; the map path already holds it and calls the Locked helper directly. */
NTSTATUS AgxwResyncDisplayFallbackBacking(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;
    NTSTATUS status;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    AgxwMemoryLock(Adapter);
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    status = allocation == NULL
                 ? STATUS_INVALID_HANDLE
                 : AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(
                       Adapter, allocation);
    AgxwMemoryUnlock(Adapter);
    return status;
}

/* A CDD present writes the primary through its aperture/source pages, but a
 * section-backed primary's panel source is the driver-owned complete-fallback
 * backing published by AgxwReferenceDisplayPhysicalPagesLocked.  That backing
 * receives the primary's bytes at map time and on flip cache-hits ONLY -- and
 * CDD blts do not flip.  Every executed blt after the last flip therefore
 * landed in pages DCP never scans: executed counts green, panel permanently
 * stale (measured 0.1.325: CDD executed=54/54, SCANOUT_CONTENT byte_or=0x00,
 * nonzero_pages=0/64, black panel).  Refresh the backing whenever an executed
 * CDD present's destination is display-live.
 *
 * STATUS_NOT_FOUND means the destination has no display-retained complete
 * fallback backing: either nothing is scanning it, or the panel references
 * its aperture pages directly, which the blt already wrote.  Both need no
 * copy, so the caller treats NOT_FOUND as "nothing to refresh". */
NTSTATUS AgxwMemoryRefreshDisplayedFallback(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;
    BOOLEAN complete = TRUE;
    BOOLEAN live = FALSE;
    SIZE_T index;
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    AgxwMemoryLock(Adapter);
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL) {
        AgxwMemoryUnlock(Adapter);
        return STATUS_INVALID_HANDLE;
    }
    if (allocation->FallbackRecords == NULL ||
        allocation->ShadowPageCount == 0u) {
        AgxwMemoryUnlock(Adapter);
        return STATUS_NOT_FOUND;
    }
    /* The copy helper below assumes the complete-fallback shape (every
     * record admitted and aliased); a fragmented partial ledger keeps its
     * existing map-time/cache-hit behaviour rather than risking a partial
     * mutation here. */
    for (index = 0u; index < allocation->ShadowPageCount; index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &allocation->FallbackRecords[index];

        if (record->State != 2u || record->Allocation != allocation ||
            record->PageIndex != index) {
            complete = FALSE;
            break;
        }
        if (InterlockedCompareExchange(
                &record->DisplayReferenceCount, 0, 0) > 0)
            live = TRUE;
    }
    status = (complete && live)
                 ? AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(
                       Adapter, allocation)
                 : STATUS_NOT_FOUND;
    AgxwMemoryUnlock(Adapter);
    return status;
}

static BOOLEAN AgxwPrimaryDisplayReadyLocked(PAGXW_ADAPTER Adapter,
                                            PAGXW_ALLOCATION Allocation)
{
    /* G17PrimaryPool leases are zero-filled on allocation and DisplayFlipWorker
     * handles never-written hold policy, so initial mode-set and forced black
     * frames must map cleanly as long as no GPU/CPU write is currently live. */
    return !Adapter->G17PrimaryWriteContract || !Allocation->DirectScanout ||
        (!Allocation->PrimaryCpuWriteActive && !Allocation->PrimaryCpuWriteFailed &&
         !AgxwStandardWriteSetsLive(Allocation));
}

_Use_decl_annotations_
VOID AgxwDisplaySetAllocationScanoutActive(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle, BOOLEAN Active)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || AllocationHandle == NULL)
        return;
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL)
        return;
    if (Active) {
        (VOID)InterlockedIncrement(&allocation->DisplayScanoutActiveCount);
    } else {
        LONG previous;
        do {
            previous = InterlockedCompareExchange(
                &allocation->DisplayScanoutActiveCount, 0, 0);
            if (previous <= 0)
                break;
        } while (InterlockedCompareExchange(
                     &allocation->DisplayScanoutActiveCount,
                     previous - 1, previous) != previous);
    }
}

NTSTATUS AgxwReferenceDisplayPhysicalPagesLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t ApertureOffset, SIZE_T Length,
    PAGXW_DISPLAY_PHYSICAL_REFERENCE References,
    SIZE_T ReferenceCapacity, SIZE_T *ReferenceCount)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    uint64_t supplied_offset = ApertureOffset;
    SIZE_T native_count;
    SIZE_T native_index;
    BOOLEAN complete_fallback = FALSE;
    BOOLEAN direct_backing = FALSE;
    BOOLEAN adopted = FALSE;
    NTSTATUS status;

    if (ReferenceCount != NULL)
        *ReferenceCount = 0u;
    if (Adapter == NULL || allocation == NULL || References == NULL ||
        ReferenceCount == NULL || Length == 0u ||
        Length > allocation->Plan.allocation_size ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (AgxwStandardPrimary(allocation))
        return AgxwStandardSnapshotAcquireLocked(Adapter, allocation, Length,
                                                References, ReferenceCapacity, ReferenceCount);
    /* A runtime-owned direct-scanout primary owns the DCP-safe backing.
     * Its SetVidPnSourceAddress value is a VidMm cookie, not a trustworthy
     * aperture offset, so resolve byte zero from the allocation-owned ledger.
     * Falling through with the caller's address makes resolution miss and
     * provisions a blank fallback mirror even though Honeykrisp renders into
     * the primary's own noncached pages (measured 0.1.614: donor=3, adopt=0,
     * fallback_backed=1, scanout byte_or=0). */
#if AGXW_ENABLE_SCANOUT_ADOPTION
    if (allocation->AdoptSevered) {
        (VOID)InterlockedIncrement(
            &Adapter->AdoptDisplayReferenceFailures);
        return STATUS_INVALID_DEVICE_STATE;
    }
#endif
    if (allocation->DirectScanout) {
        if (!AgxwPrimaryDisplayReadyLocked(Adapter, allocation))
            return STATUS_DEVICE_BUSY;
        if (allocation->ContentDonor != NULL ||
            allocation->Plan.direct_scanout == 0u ||
            allocation->Plan.primary == 0u ||
            allocation->Plan.shareable == 0u ||
            allocation->Plan.cached != 0u ||
            allocation->Plan.cpu_visible != 0u) {
            (VOID)InterlockedIncrement(
                &Adapter->AdoptDisplayReferenceFailures);
            return STATUS_INVALID_DEVICE_STATE;
        }
        adopted = TRUE;
        direct_backing = TRUE;
        supplied_offset = 0u;
        ApertureOffset = 0u;
    }
#if AGXW_ENABLE_SCANOUT_ADOPTION
    else if (allocation->ContentDonor != NULL) {
        AGXW_ALLOCATION *donor = allocation->ContentDonor;

        /* Legacy two-allocation adoption: this primary's displayed content IS
         * its donor. Resolve and retain the donor's records/mappings, because
         * the adopter's PrimaryAddress says nothing about donor placement. */
        if (!AgxwAllocationValid(donor, Adapter) ||
            donor->ContentAdopter != allocation ||
            donor->Plan.allocation_size !=
                allocation->Plan.allocation_size ||
            Length > donor->Plan.allocation_size) {
            (VOID)InterlockedIncrement(
                &Adapter->AdoptDisplayReferenceFailures);
            return STATUS_INVALID_DEVICE_STATE;
        }
        allocation = donor;
        adopted = TRUE;
        supplied_offset = 0u;
        ApertureOffset = 0u;
        (VOID)InterlockedIncrement(&Adapter->AdoptDisplayReferences);
    }
#endif
    if (direct_backing) {
        /* Every primary leaf is deliberately encoded to these allocation-
         * owned 16-KiB records (AgxwValidateOneAllocationShadowPageLocked),
         * so they are the GPU render target as well as the DCP scanout
         * vector. Never resolve or synchronize through the VidMm alias here:
         * doing so copied zero source bytes over completed GPU output on
         * 0.1.615 before the first frame reached DCP. */
        status = AgxwMemoryDirectBackingReadyLocked(
            Adapter, allocation);
        complete_fallback = NT_SUCCESS(status) ? TRUE : FALSE;
    } else {
        status = AgxwResolveDisplayApertureOffsetLocked(
            Adapter, allocation, Length, &ApertureOffset, NULL);
        if (status == STATUS_NOT_FOUND && supplied_offset == 0u) {
            status = AgxwMemoryCompleteFallbackReadyLocked(
                Adapter, allocation, TRUE, TRUE, FALSE, NULL, NULL);
            complete_fallback = NT_SUCCESS(status) ? TRUE : FALSE;
        }
    }
    if (!NT_SUCCESS(status) ||
        (!complete_fallback &&
         ((ApertureOffset &
           (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
          ApertureOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
          (uint64_t)Length >
              (uint64_t)Adapter->ApertureSegmentSize - ApertureOffset))) {
        return NT_SUCCESS(status) ? STATUS_INVALID_PARAMETER : status;
    }
    native_count =
        (Length + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
            NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (native_count == 0u || native_count > ReferenceCapacity)
        return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(
        References,
        native_count * sizeof(*References));
    if (complete_fallback) {
        /* The complete-ledger preflight above validated every allocation
         * record, including pages beyond the visible scanout byte count.
         * Publish only the prefix DCP consumes, then share the ordinary
         * fallback-retention commit below. */
        for (native_index = 0u; native_index < native_count; native_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                &allocation->FallbackRecords[native_index];
            PAGXW_DISPLAY_PHYSICAL_REFERENCE reference =
                &References[native_index];

            if (InterlockedCompareExchange(
                    &record->DisplayReferenceCount, 0, 0) >=
                0x7fffffffL) {
                RtlZeroMemory(
                    References,
                    native_count * sizeof(*References));
                return STATUS_INVALID_DEVICE_STATE;
            }
            reference->PhysicalAddress =
                record->Backing.PhysicalPages[0];
            reference->Allocation = allocation;
            reference->Generation = record->Lookup.Generation;
            reference->Record = record;
            reference->Fallback = direct_backing
                ? AGXW_DISPLAY_REFERENCE_DIRECT_BACKING
                : AGXW_DISPLAY_REFERENCE_FALLBACK;
        }
        /* The source alias is CPU-authoritative for every clean page. Copy
         * the complete primary into the already-admitted backing before DCP
         * maps it, so first scanout does not depend on a later dirty rect.
         * All fallible validation and capacity checks have completed; this
         * commit has no partial-failure exit. */
        if (!direct_backing) {
            status = AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(
                Adapter, allocation);
            if (!NT_SUCCESS(status)) {
                RtlZeroMemory(
                    References,
                    native_count * sizeof(*References));
                return status;
            }
        }
        goto retain;
    }
    for (native_index = 0u; native_index < native_count; native_index++) {
        PAGXW_DISPLAY_PHYSICAL_REFERENCE reference =
            &References[native_index];
        SIZE_T aperture_page =
            (SIZE_T)(ApertureOffset / PAGE_SIZE) +
            native_index * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
        PAGXW_APERTURE_MAPPING found_mapping = NULL;
        PAGXW_ALLOCATION_FALLBACK_RECORD found_record = NULL;
        uint64_t source_pa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        ULONG mapping_index;
        SIZE_T record_index;
        SIZE_T subpage;

        if (aperture_page > Adapter->AperturePageCount ||
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES >
                Adapter->AperturePageCount - aperture_page)
            return STATUS_INVALID_PARAMETER;
        for (mapping_index = 0u;
             mapping_index < Adapter->ApertureMappingCount;
             mapping_index++) {
            PAGXW_APERTURE_MAPPING mapping =
                &Adapter->ApertureMappings[mapping_index];
            AGXW_ALLOCATION *mapped_allocation;
            SIZE_T relative;

            if (!mapping->InUse || mapping->Dummy ||
                mapping->Generation == 0u ||
                aperture_page < mapping->OffsetInPages)
                continue;
            relative = aperture_page - mapping->OffsetInPages;
            if (relative > mapping->NumberOfPages ||
                NTASI_AGX_BO_SHADOW_MAX_SUBPAGES >
                    mapping->NumberOfPages - relative)
                continue;
            mapped_allocation = AgxwAllocationOfMapping(mapping, Adapter);
            if (mapped_allocation != allocation)
                continue;
            if (found_mapping != NULL)
                return STATUS_INVALID_DEVICE_STATE;
            found_mapping = mapping;
        }
        if (found_mapping == NULL ||
            InterlockedCompareExchange(
                &found_mapping->DisplayReferenceCount, 0, 0) >= 0x7fffffffL)
            return STATUS_INVALID_DEVICE_STATE;
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            PFN_NUMBER pfn =
                Adapter->AperturePagePfns[aperture_page + subpage];

            if (pfn == AGXW_APERTURE_INVALID_PFN ||
                (uint64_t)pfn >=
                    (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT))
                return STATUS_INVALID_DEVICE_STATE;
            source_pa[subpage] = (uint64_t)pfn << PAGE_SHIFT;
        }
        for (record_index = 0u;
             allocation->FallbackRecords != NULL &&
             record_index < allocation->ShadowPageCount;
             record_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                &allocation->FallbackRecords[record_index];

            if (record->State != 2u ||
                record->Allocation != allocation ||
                record->Page.bound == 0u ||
                record->Page.source_count !=
                    NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
                RtlCompareMemory(
                    record->Page.source_pa, source_pa,
                    sizeof(source_pa)) != sizeof(source_pa))
                continue;
            if (found_record != NULL)
                return STATUS_INVALID_DEVICE_STATE;
            found_record = record;
        }
        reference->Allocation = allocation;
        if (found_record != NULL) {
            if (found_record->Lookup.Allocation != allocation ||
                found_record->Lookup.Generation == 0u ||
                found_record->Backing.PhysicalPages == NULL ||
                InterlockedCompareExchange(
                    &found_record->DisplayReferenceCount, 0, 0) >=
                    0x7fffffffL)
                return STATUS_INVALID_DEVICE_STATE;
            reference->PhysicalAddress =
                found_record->Backing.PhysicalPages[0];
            reference->Generation = found_record->Lookup.Generation;
            reference->Record = found_record;
            reference->Fallback = AGXW_DISPLAY_REFERENCE_FALLBACK;
        } else {
            for (subpage = 1u;
                 subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
                if (source_pa[subpage] !=
                    source_pa[0] + subpage * PAGE_SIZE)
                    return STATUS_DATATYPE_MISALIGNMENT;
            }
            if ((source_pa[0] &
                 (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u)
                return STATUS_DATATYPE_MISALIGNMENT;
            /* Ruling 3 (1): while an unmap of these pages is pending, no new
             * flip may take them. */
            if (InterlockedCompareExchange(&Adapter->DisplayRevokeActive, 0, 0) != 0 &&
                aperture_page < Adapter->DisplayRevokeFirstPage + Adapter->DisplayRevokePages &&
                Adapter->DisplayRevokeFirstPage < aperture_page + NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
                return STATUS_DEVICE_BUSY;
            reference->PhysicalAddress = source_pa[0];
            reference->Generation = found_mapping->Generation;
            reference->AperturePage = aperture_page;
        }
    }

retain:
    for (native_index = 0u; native_index < native_count; native_index++) {
        PAGXW_DISPLAY_PHYSICAL_REFERENCE reference =
            &References[native_index];

        if (reference->Fallback != 0u) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                (PAGXW_ALLOCATION_FALLBACK_RECORD)reference->Record;

            (VOID)InterlockedIncrement(&record->DisplayReferenceCount);
        } else {
            ULONG mapping_index;

            for (mapping_index = 0u;
                 mapping_index < Adapter->ApertureMappingCount;
                 mapping_index++) {
                PAGXW_APERTURE_MAPPING mapping =
                    &Adapter->ApertureMappings[mapping_index];

                if (mapping->InUse &&
                    mapping->Generation == reference->Generation &&
                    reference->AperturePage >= mapping->OffsetInPages &&
                    reference->AperturePage - mapping->OffsetInPages <
                        mapping->NumberOfPages) {
                    (VOID)InterlockedIncrement(
                        &mapping->DisplayReferenceCount);
                    break;
                }
            }
        }
        reference->Retained = 1u;
    }
    AgxwDiagLatchScanoutSampleLocked(
        Adapter, References, native_count,
        allocation->Plan.cached, adopted);
    *ReferenceCount = native_count;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwDereferenceDisplayPhysicalPagesLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_DISPLAY_PHYSICAL_REFERENCE References,
    SIZE_T ReferenceCount)
{
    SIZE_T index;

    if (Adapter == NULL || References == NULL)
        return;
    for (index = 0u; index < ReferenceCount; index++) {
        PAGXW_DISPLAY_PHYSICAL_REFERENCE reference = &References[index];

        if (reference->Retained == 0u)
            continue;
        if (reference->Fallback == AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT) {
            AGXW_G17_PRIMARY_POOL *pool = Adapter->G17PrimaryPool;
            PAGXW_ALLOCATION a = reference->Allocation;
            BOOLEAN released = FALSE;
            if (pool != NULL && AgxwAllocationValid(a, Adapter) && AgxwStandardPrimary(a)) {
                for (UINT slot = 0; slot < 2; slot++) {
                    AGXW_STANDARD_SNAPSHOT *snapshot = &pool->Snapshots[slot];
                    if (reference->Record != snapshot || snapshot->Owner != a ||
                        reference->Generation != snapshot->Generation ||
                        reference->AperturePage >= snapshot->Pages || snapshot->References <= 0 ||
                        snapshot->Retained[reference->AperturePage] != 1 ||
                        reference->PhysicalAddress != AgxwStandardSlotPhysical(pool, snapshot, reference->AperturePage))
                        continue;
                    snapshot->Retained[reference->AperturePage] = 0;
                    if (--snapshot->References == 0) {
                        snapshot->Owner = NULL;
                        InterlockedDecrement(&a->DisplayReferenceCount);
                    }
                    released = TRUE;
                    break;
                }
            }
            if (released) RtlZeroMemory(reference, sizeof(*reference));
            continue; /* stale/unknown page cannot decrement a reused slot */
        }
        if (reference->Fallback != 0u) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                (PAGXW_ALLOCATION_FALLBACK_RECORD)reference->Record;

            if (record != NULL && record->State == 2u &&
                record->Allocation == reference->Allocation &&
                record->Lookup.Generation == reference->Generation &&
                InterlockedDecrement(
                    &record->DisplayReferenceCount) < 0)
                (VOID)InterlockedExchange(
                    &record->DisplayReferenceCount, 0);
        } else {
            ULONG mapping_index;

            for (mapping_index = 0u;
                 mapping_index < Adapter->ApertureMappingCount;
                 mapping_index++) {
                PAGXW_APERTURE_MAPPING mapping =
                    &Adapter->ApertureMappings[mapping_index];

                if (mapping->InUse &&
                    mapping->Generation == reference->Generation &&
                    reference->AperturePage >= mapping->OffsetInPages &&
                    reference->AperturePage - mapping->OffsetInPages <
                        mapping->NumberOfPages) {
                    if (InterlockedDecrement(
                            &mapping->DisplayReferenceCount) < 0)
                        (VOID)InterlockedExchange(
                            &mapping->DisplayReferenceCount, 0);
                    break;
                }
            }
        }
        RtlZeroMemory(reference, sizeof(*reference));
    }
}

_Use_decl_annotations_
/* Diagnostic only: name WHY a display reference is refused.  The CDD present
 * path publishes this mask so one boot separates "not our allocation" from a
 * describability/mapping refusal without adding AGXW_ADAPTER fields (the probe
 * pins its size). */
ULONG AgxwDescribeDisplayAllocationRefusal(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;
    ULONG mask = 0u;

    if (Adapter == NULL || AllocationHandle == NULL)
        return 0x00000001u;
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL)
        return 0x00000002u;
    if (!allocation->Describable)
        mask |= 0x00000004u;
    if (!allocation->Plan.cpu_visible)
        mask |= 0x00000008u;
    if (allocation->Plan.vm_private)
        mask |= 0x00000010u;
    if (allocation->Plan.allocation_size == 0u)
        mask |= 0x00000020u;
    if (allocation->Plan.primary)
        mask |= 0x00000040u;
    if (allocation->FallbackRecords != NULL)
        mask |= 0x00000080u;
    if (allocation->ShadowPageCount != 0u)
        mask |= 0x00000100u;
    return mask;
}

BOOLEAN AgxwReferenceDisplayAllocation(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    PAGXW_DISPLAY_ALLOCATION_VIEW View)
{
    AGXW_ALLOCATION *allocation;
    LONG references;

    if (Adapter == NULL || AllocationHandle == NULL || View == NULL) {
        return FALSE;
    }
    RtlZeroMemory(View, sizeof(*View));
    allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    if (allocation == NULL || !allocation->Describable ||
        (!allocation->Plan.cpu_visible && !allocation->DirectScanout) ||
        allocation->Plan.vm_private ||
        allocation->Plan.allocation_size == 0u) {
        return FALSE;
    }
    /* A destroy-deferred allocation is only waiting for its last reference to
     * drop.  Taking a fresh display reference here would keep it alive forever
     * and scan out a buffer the runtime has already released. */
    if (InterlockedCompareExchange(
            (volatile LONG *)&allocation->DestroyPending, 0, 0) != 0) {
        return FALSE;
    }
    if (InterlockedCompareExchangePointer(
            &Adapter->DisplayRevokeAllocation, NULL, NULL) == allocation) {
        return FALSE;
    }
    /* dxgkrnl owns allocation/DDI serialization and guarantees hAllocation
     * remains live for the duration of SetVidPnSourceAddress. Publish our
     * additional retirement reference before queuing deferred scanout work;
     * DestroyAllocation checks the same interlocked count under DeviceLock. */
    references = InterlockedIncrement(&allocation->DisplayReferenceCount);
    if (references <= 0 || !AgxwAllocationValid(allocation, Adapter)) {
        (VOID)InterlockedDecrement(&allocation->DisplayReferenceCount);
        return FALSE;
    }
    View->Allocation = allocation;
    View->Size = allocation->Plan.allocation_size;
    View->ShadowPageCount = (ULONG)allocation->ShadowPageCount;
    View->Width = allocation->Width;
    View->Height = allocation->Height;
    View->Format = allocation->Format;
    return TRUE;
}

_Use_decl_annotations_
ULONG AgxwDisplayAllocationStride(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || AllocationHandle == NULL)
        return 0u;
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL || allocation->Width == 0u)
        return 0u;
    return agxw_alloc_pitch(allocation->Width, allocation->Plan.flags);
}

_Use_decl_annotations_
HANDLE AgxwCanonicalAllocationHandle(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    if (Adapter == NULL || AllocationHandle == NULL)
        return NULL;
    return (HANDLE)AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
}

_Use_decl_annotations_
BOOLEAN AgxwDisplayAllocationIsPrimary(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || AllocationHandle == NULL)
        return FALSE;
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    return allocation != NULL && allocation->Plan.primary != 0u;
}

_Use_decl_annotations_
BOOLEAN AgxwDisplayAllocationGpuWritePendingLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;
    SIZE_T page_index;

    if (Adapter == NULL || AllocationHandle == NULL)
        return FALSE;
    allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    if (allocation == NULL)
        return FALSE;
    /* Producer S1 (I1.5, rev5 b): a standard primary's flip waits only for a
     * live write set; not for StandardGpuActive, which publish sets for read
     * pages too. */
    if (AgxwStandardPrimary(allocation))
        return AgxwStandardWriteSetsLive(allocation);
    if (!allocation->DirectScanout)
        return FALSE;

    /* A direct primary is the Honeykrisp render target and the DCP surface.
     * Submit validation marks its exact backing pages gpu_dirty before the
     * firmware can write them; completion clears those bits only after the
     * PBE writes are visible. The display worker uses that ownership as the
     * cross-runtime ordering primitive instead of making Triton CPU-wait on
     * a second device's monitored fence. */
    if (InterlockedCompareExchange(
            &allocation->PrimaryWriteReferenceCount, 0, 0) > 0)
        return TRUE;
    if (Adapter->G17PrimaryWriteContract &&
        (allocation->PrimaryCpuWriteActive ||
         AgxwStandardWriteSetsLive(allocation)))
        return TRUE;
    for (page_index = 0u;
         page_index < allocation->ShadowPageCount; page_index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(allocation, page_index);

        if (record != NULL && record->Page.gpu_dirty != 0u)
            return TRUE;
    }
    return FALSE;
}

/* TRUE when publishing this allocation would put a never-written buffer on the
 * panel. Only direct-scanout primaries are judged: everything else reaches the
 * panel through a path that already proves its content. */
_Use_decl_annotations_
BOOLEAN AgxwDisplayAllocationNeverWrittenLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || AllocationHandle == NULL)
        return FALSE;
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL || !allocation->DirectScanout ||
        AgxwHardwareProfile(Adapter)->id == AGXW_PROFILE_T6000_G13)
        return FALSE;
    /* An adopter reads the donor's pages, so the donor's history is the one
     * that matters. */
    if (allocation->ContentDonor != NULL)
        allocation = allocation->ContentDonor;
    if (Adapter->G17PrimaryWriteContract && allocation->PrimaryCpuWriteCompleted &&
        !allocation->PrimaryCpuWriteFailed) return FALSE;
    return InterlockedCompareExchange(
               &allocation->GpuWriteCompletedCount, 0, 0) == 0;
}

/* Producer S1 (D3): what the flip worker needs to know about a standard
 * primary, under DeviceLock (AGXW_DISPLAY_STANDARD_*). */
_Use_decl_annotations_
ULONG AgxwDisplayStandardPrimaryStateLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;
    ULONG state;

    if (Adapter == NULL || AllocationHandle == NULL)
        return 0u;
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL || !AgxwStandardPrimary(allocation))
        return 0u;
    state = AGXW_DISPLAY_STANDARD_PRIMARY;
    if (AgxwStandardQuarantined(allocation))
        state |= AGXW_DISPLAY_STANDARD_QUARANTINED;
    if (allocation->PrimaryCpuWriteFailed)
        state |= AGXW_DISPLAY_STANDARD_CPU_WRITE_FAILED;
    if (InterlockedCompareExchange(&allocation->GpuWriteCompletedCount, 0, 0) == 0 &&
        !allocation->PrimaryCpuWriteCompleted)
        state |= AGXW_DISPLAY_STANDARD_NEVER_WRITTEN;
    if (AgxwStandardWriteSetsLive(allocation))
        state |= AGXW_DISPLAY_STANDARD_WRITE_LIVE;
    return state;
}

_Use_decl_annotations_
BOOLEAN AgxwDisplayAllocationDestroyPending(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || AllocationHandle == NULL)
        return FALSE;
    allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    if (allocation == NULL)
        return FALSE;
    return InterlockedCompareExchange(
        &allocation->DestroyPending, 0, 0) != 0;
}

_Use_decl_annotations_
VOID AgxwDereferenceDisplayAllocation(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{
    AGXW_ALLOCATION *allocation =
        (AGXW_ALLOCATION *)AllocationHandle;

    if (!AgxwAllocationValid(allocation, Adapter)) {
        return;
    }
    if (InterlockedDecrement(&allocation->DisplayReferenceCount) < 0) {
        (VOID)InterlockedExchange(
            &allocation->DisplayReferenceCount, 0);
    }
}

_Use_decl_annotations_
static NTSTATUS AgxwOpenAllocationImpl(
    HANDLE hDevice, const DXGKARG_OPENALLOCATION *pOpenAllocation)
{
    PAGXW_DEVICE device = (PAGXW_DEVICE)hDevice;
    PAGXW_ADAPTER adapter;
    AGXW_OPEN_ALLOCATION *open;
    AGXW_ALLOCATION *allocation;
    DXGKARGCB_GETHANDLEDATA get;
    DXGKARG_RELEASE_HANDLE release_handle = NULL;
    DXGKARGCB_RELEASEHANDLEDATA release;
    DXGK_OPENALLOCATIONINFO *info;
    UINT gdi_pitch = 0u;

    if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
        device->Adapter == NULL || pOpenAllocation == NULL ||
        pOpenAllocation->NumAllocations !=
            AGXW_MAX_ALLOCATIONS_PER_RESOURCE ||
        pOpenAllocation->pOpenAllocation == NULL ||
        (pOpenAllocation->Flags.Value & ~0x3u) != 0u ||
        pOpenAllocation->SubresourceIndex != 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    adapter = device->Adapter;
    if (!AgxwMemoryAdapterReady(adapter) ||
        adapter->DxgkInterfaceSize <
            RTL_SIZEOF_THROUGH_FIELD(
                DXGKRNL_INTERFACE, DxgkCbReleaseHandleData) ||
        adapter->DxgkInterface.DxgkCbAcquireHandleData == NULL ||
        adapter->DxgkInterface.DxgkCbReleaseHandleData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    info = &pOpenAllocation->pOpenAllocation[0];
    if (info->hAllocation == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    info->hDeviceSpecificAllocation = NULL;

    open = (AGXW_OPEN_ALLOCATION *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*open), AGXW_OPEN_ALLOCATION_POOL_TAG);
    if (open == NULL) {
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(open, sizeof(*open));
    RtlZeroMemory(&get, sizeof(get));
    get.hObject = info->hAllocation;
    get.Type = DXGK_HANDLE_ALLOCATION;
    allocation = (AGXW_ALLOCATION *)
        adapter->DxgkInterface.DxgkCbAcquireHandleData(
            &get, &release_handle);
    if (release_handle == NULL ||
        !AgxwAllocationValid(allocation, adapter)) {
        if (release_handle != NULL) {
            RtlZeroMemory(&release, sizeof(release));
            release.ReleaseHandle = release_handle;
            release.Type = DXGK_HANDLE_ALLOCATION;
            adapter->DxgkInterface.DxgkCbReleaseHandleData(release);
        }
        ExFreePoolWithTag(open, AGXW_OPEN_ALLOCATION_POOL_TAG);
        return STATUS_INVALID_PARAMETER;
    }

    /* VM-private allocations may only receive the creator-device Open call.
     * A later Open is cross-device by definition and would make the ownership
     * guarantee unenforceable. */
    if (!pOpenAllocation->Flags.Create && allocation->Plan.vm_private) {
        RtlZeroMemory(&release, sizeof(release));
        release.ReleaseHandle = release_handle;
        release.Type = DXGK_HANDLE_ALLOCATION;
        adapter->DxgkInterface.DxgkCbReleaseHandleData(release);
        ExFreePoolWithTag(open, AGXW_OPEN_ALLOCATION_POOL_TAG);
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    }

    AgxwMemoryLock(adapter);
    if (device->Magic != AGXW_DEVICE_MAGIC || device->Adapter != adapter ||
        !AgxwAllocationValid(allocation, adapter) ||
        allocation->OpenCount == MAXULONG ||
        device->OpenAllocationCount == MAXULONG) {
        AgxwMemoryUnlock(adapter);
        RtlZeroMemory(&release, sizeof(release));
        release.ReleaseHandle = release_handle;
        release.Type = DXGK_HANDLE_ALLOCATION;
        adapter->DxgkInterface.DxgkCbReleaseHandleData(release);
        ExFreePoolWithTag(open, AGXW_OPEN_ALLOCATION_POOL_TAG);
        return STATUS_INVALID_PARAMETER;
    }
    allocation->OpenCount++;
    if (allocation->Plan.shareable == 0u && !allocation->ShadowBucketLatched &&
        pOpenAllocation->Flags.Create && device->VmId > 0u &&
        device->VmId < AGXW_VM_CONTEXT_COUNT) {
        allocation->OwnerVmId = device->VmId;
    } else if (allocation->OpenCount > 1u && !allocation->ShadowBucketLatched) {
        allocation->OwnerVmId = 0u;
    }
    if (allocation->Plan.shareable == 0u) {
        if (pOpenAllocation->Flags.Create) {
            allocation->OwnerKmdProcess = device->KmdProcess;
        } else if (allocation->OwnerKmdProcess != device->KmdProcess) {
            allocation->OwnerKmdProcess = NULL;
        }
    } else {
        allocation->OwnerKmdProcess = NULL;
    }
    device->OpenAllocationCount++;
    open->Magic = AGXW_OPEN_ALLOCATION_MAGIC;
    open->Adapter = adapter;
    open->Device = device;
    open->Allocation = allocation;
    open->RuntimeAllocation = info->hAllocation;
    open->ReadOnly = pOpenAllocation->Flags.ReadOnly ? TRUE : FALSE;
    /* A standard or UMD-created desktop primary is shared, linear, resident
     * in the aperture, and textureable by the render device.  The WDDM 2.0
     * OpenAllocation contract therefore requires the GDI/DWM open to publish
     * its row pitch.  Returning zero made the open itself look successful but
     * left the dedicated GDI device with an unusable primary description;
     * CCD then discarded the otherwise validated VidPN before CommitVidPn.
     * Geometry is immutable after CreateAllocation and the compact standard
     * descriptor already pins this driver's packed four-byte layout. */
    if (allocation->Plan.primary && allocation->Describable &&
        allocation->Width <= MAXULONG / 4u) {
        gdi_pitch = allocation->Width * 4u;
    }
    AgxwMemoryUnlock(adapter);

    RtlZeroMemory(&release, sizeof(release));
    release.ReleaseHandle = release_handle;
    release.Type = DXGK_HANDLE_ALLOCATION;
    adapter->DxgkInterface.DxgkCbReleaseHandleData(release);

    info->hDeviceSpecificAllocation = open;
    /* Subresource zero starts at the allocation base.  Pitch is required for
     * the shared GDI-compatible primary and remains zero for render-only
     * allocations, exactly as DXGKARG_OPENALLOCATION specifies. */
    ((DXGKARG_OPENALLOCATION *)pOpenAllocation)->SubresourceOffset = 0u;
    ((DXGKARG_OPENALLOCATION *)pOpenAllocation)->Pitch = gdi_pitch;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwOpenAllocation(
    HANDLE hDevice, const DXGKARG_OPENALLOCATION *pOpenAllocation)
{
    PAGXW_DEVICE device = (PAGXW_DEVICE)hDevice;
    PAGXW_ADAPTER adapter = NULL;
    UINT32 flags = 0u;
    UINT32 count = 0u;
    UINT32 subresource = 0u;
    enum agxw_diagnostics_persistence_reason reason;
    NTSTATUS status;

    if (device != NULL && device->Magic == AGXW_DEVICE_MAGIC) {
        adapter = device->Adapter;
    }
    if (pOpenAllocation != NULL) {
        flags = pOpenAllocation->Flags.Value;
        count = pOpenAllocation->NumAllocations;
        subresource = pOpenAllocation->SubresourceIndex;
    }
    if (pOpenAllocation != NULL &&
        pOpenAllocation->NumAllocations ==
            AGXW_ATOMIC_SCANOUT_ALLOCATIONS &&
        pOpenAllocation->pOpenAllocation != NULL) {
        DXGKARG_OPENALLOCATION one = *pOpenAllocation;
        UINT opened = 0u;

        status = STATUS_SUCCESS;
        one.NumAllocations = 1u;
        for (UINT index = 0u;
             index < AGXW_ATOMIC_SCANOUT_ALLOCATIONS; index++) {
            one.pOpenAllocation = &pOpenAllocation->pOpenAllocation[index];
            status = AgxwOpenAllocationImpl(hDevice, &one);
            if (!NT_SUCCESS(status))
                break;
            opened++;
        }
        if (!NT_SUCCESS(status) && opened != 0u) {
            DXGKARG_CLOSEALLOCATION close;
            HANDLE handles[AGXW_ATOMIC_SCANOUT_ALLOCATIONS];

            for (UINT index = 0u; index < opened; index++)
                handles[index] =
                    pOpenAllocation->pOpenAllocation[index]
                        .hDeviceSpecificAllocation;
            RtlZeroMemory(&close, sizeof(close));
            close.NumAllocations = opened;
            close.pOpenHandleList = handles;
            (VOID)AgxwCloseAllocation(hDevice, &close);
        }
    } else {
        status = AgxwOpenAllocationImpl(hDevice, pOpenAllocation);
    }
    reason = NT_SUCCESS(status) ? AGXW_DIAG_PERSIST_SUCCESS
                                : AGXW_DIAG_PERSIST_FAILURE;
    if (adapter != NULL && adapter->PhysicalDeviceObject != NULL) {
        (VOID)InterlockedIncrement(
            &adapter->DisplayAllocationTrace.OpenCalls);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.OpenStatus, (LONG)status);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.OpenFlags, (LONG)flags);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.OpenCount, (LONG)count);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.OpenSubresource,
            (LONG)subresource);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.OpenRuntimeHandle,
            pOpenAllocation != NULL &&
                    pOpenAllocation->pOpenAllocation != NULL && count != 0u
                ? (LONG)pOpenAllocation->pOpenAllocation[0].hAllocation
                : 0);
        /* The adapter-memory latches above remain available at COUNTERS.
         * Persistent success records require an explicit FULL run; a real
         * admission failure remains durable at every diagnostics level. */
        AgxwWriteDisplayAllocationTrace(adapter, reason);
        AgxwWriteAdmissionTrace(
            adapter, AGXW_ADMISSION_OPEN_ALLOCATION,
            flags, status, count, subresource,
            pOpenAllocation != NULL &&
                    pOpenAllocation->pOpenAllocation != NULL && count != 0u
                ? (UINT32)pOpenAllocation->pOpenAllocation[0].hAllocation
                : 0u,
            reason);
    }
    return status;
}

/* Resolve the caller's runtime handle through Dxgkrnl, including its
 * device-specific OpenAllocation data. AcquireHandleData pins that data
 * until ReleaseHandleData; do not substitute a raw handle cast, an allocation
 * list scan, or GetHandleData without the lifetime reference. Both callbacks
 * remain on the invoking Escape DDI thread (also required for GPU-PV).
 * The memory lock serializes identity/plan reads with our close/destroy path;
 * the callback reference is acquired and released outside that lock. */
NTSTATUS AgxwQueryAllocationInfo(
    PAGXW_ADAPTER Adapter,
    HANDLE DeviceHandle,
    const struct agxw_allocation_info *Query,
    struct agxw_allocation_info *Info)
{
    PAGXW_DEVICE device = (PAGXW_DEVICE)DeviceHandle;
    AGXW_OPEN_ALLOCATION *open;
    AGXW_ALLOCATION *allocation;
    DXGKARGCB_GETHANDLEDATA get = {0};
    DXGKARG_RELEASE_HANDLE release_handle = NULL;
    DXGKARGCB_RELEASEHANDLEDATA release = {0};
    NTSTATUS status = STATUS_INVALID_HANDLE;

    if (Info == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Info, sizeof(*Info));
    if (Adapter == NULL || device == NULL || Query == NULL ||
        device->Magic != AGXW_DEVICE_MAGIC || device->Adapter != Adapter ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Query->version != AGXW_ALLOCATION_INFO_VERSION ||
        Query->struct_size != sizeof(*Query) || Query->allocation == 0u ||
        Query->flags != 0u || Query->requested_size != 0u ||
        Query->allocation_size != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxwMemoryAdapterReady(Adapter) ||
        Adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbReleaseHandleData) ||
        Adapter->DxgkInterface.DxgkCbAcquireHandleData == NULL ||
        Adapter->DxgkInterface.DxgkCbReleaseHandleData == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    get.hObject = Query->allocation;
    get.Type = DXGK_HANDLE_ALLOCATION;
    get.Flags.DeviceSpecific = 1;
    open = (AGXW_OPEN_ALLOCATION *)
        Adapter->DxgkInterface.DxgkCbAcquireHandleData(&get, &release_handle);
    if (release_handle != NULL) {
        AgxwMemoryLock(Adapter);
        if (open != NULL && open->Magic == AGXW_OPEN_ALLOCATION_MAGIC &&
            open->Adapter == Adapter && open->Device == device &&
            open->RuntimeAllocation == Query->allocation &&
            device->Magic == AGXW_DEVICE_MAGIC && device->Adapter == Adapter &&
            device->OpenAllocationCount != 0u && AgxwMemoryAdapterReady(Adapter)) {
            allocation = open->Allocation;
            if (AgxwAllocationValid(allocation, Adapter) &&
                allocation->OpenCount != 0u && !allocation->DestroyPending &&
                allocation->Plan.requested_size != 0u &&
                allocation->Plan.allocation_size >= allocation->Plan.requested_size &&
                (allocation->Plan.allocation_size & AGXW_WDDM_LARGE_PAGE_MASK) == 0u &&
                (allocation->Plan.flags & ~AGXW_ALLOC_FLAGS_ALL) == 0u) {
                Info->version = AGXW_ALLOCATION_INFO_VERSION;
                Info->struct_size = sizeof(*Info);
                Info->allocation = Query->allocation;
                Info->flags = allocation->Plan.flags;
                Info->requested_size = allocation->Plan.requested_size;
                Info->allocation_size = allocation->Plan.allocation_size;
                status = STATUS_SUCCESS;
            }
        }
        AgxwMemoryUnlock(Adapter);
        release.ReleaseHandle = release_handle;
        release.Type = DXGK_HANDLE_ALLOCATION;
        Adapter->DxgkInterface.DxgkCbReleaseHandleData(release);
    }
    return status;
}

_Use_decl_annotations_
static NTSTATUS AgxwCloseAllocationSingle(
    HANDLE hDevice, const DXGKARG_CLOSEALLOCATION *pCloseAllocation)
{
    PAGXW_DEVICE device = (PAGXW_DEVICE)hDevice;
    PAGXW_ADAPTER adapter;
    AGXW_OPEN_ALLOCATION *open;

    if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
        device->Adapter == NULL || pCloseAllocation == NULL ||
        pCloseAllocation->NumAllocations !=
            AGXW_MAX_ALLOCATIONS_PER_RESOURCE ||
        pCloseAllocation->pOpenHandleList == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    adapter = device->Adapter;
    open = (AGXW_OPEN_ALLOCATION *)pCloseAllocation->pOpenHandleList[0];

    AgxwMemoryLock(adapter);
    if (open == NULL || open->Magic != AGXW_OPEN_ALLOCATION_MAGIC ||
        open->Adapter != adapter || open->Device != device ||
        !AgxwAllocationValid(open->Allocation, adapter) ||
        open->Allocation->OpenCount == 0u ||
        device->OpenAllocationCount == 0u) {
        AgxwMemoryUnlock(adapter);
        return STATUS_INVALID_PARAMETER;
    }
    open->Allocation->OpenCount--;
    device->OpenAllocationCount--;
    open->Magic = 0u;
    open->Adapter = NULL;
    open->Device = NULL;
    open->Allocation = NULL;
    AgxwMemoryUnlock(adapter);

    ExFreePoolWithTag(open, AGXW_OPEN_ALLOCATION_POOL_TAG);
    return STATUS_SUCCESS;
}

NTSTATUS AgxwCloseAllocation(
    HANDLE hDevice, const DXGKARG_CLOSEALLOCATION *pCloseAllocation)
{
    DXGKARG_CLOSEALLOCATION one;
    NTSTATUS status;

    if (pCloseAllocation == NULL ||
        pCloseAllocation->NumAllocations <=
            AGXW_MAX_ALLOCATIONS_PER_RESOURCE)
        return AgxwCloseAllocationSingle(hDevice, pCloseAllocation);
    if (pCloseAllocation->NumAllocations !=
            AGXW_ATOMIC_SCANOUT_ALLOCATIONS ||
        pCloseAllocation->pOpenHandleList == NULL)
        return STATUS_INVALID_PARAMETER;
    one = *pCloseAllocation;
    one.NumAllocations = 1u;
    for (UINT index = 0u;
         index < AGXW_ATOMIC_SCANOUT_ALLOCATIONS; index++) {
        one.pOpenHandleList = &pCloseAllocation->pOpenHandleList[index];
        status = AgxwCloseAllocationSingle(hDevice, &one);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DxgkDdiValidateUpdateAllocationProperty (WDDM 2.1)
 *
 * D3DKMTUpdateAllocationProperty lets a user-mode driver retarget an existing
 * allocation's supported segment set, its preferred segment, or its
 * AccessedPhysically bit AFTER creation.  dxgkrnl asks this DDI first, and
 * applies the change only if the miniport agrees.
 *
 * Segment admission is an immutable per-allocation decision. The first
 * native-local gate admits only WC private BOs, while explicit writeback,
 * shared, imported, display, and page-table allocations remain aperture-only.
 * Therefore:
 *
 *   - SupportedSegmentSet must equal the allocation plan;
 *   - the preferred segment and direction must equal the allocation plan;
 *   - AccessedPhysically is decided once, at CreateAllocation, from the
 *     allocation plan.  Flipping it afterwards would invalidate residency and
 *     patch-location decisions that have already been made against the old
 *     value, and this driver has no path to redo them.
 *
 * A request that names those same values is therefore a no-op and is accepted;
 * anything else is refused.  Accepting a change we then would not make is the
 * failure mode worth avoiding here -- VidMm would believe the allocation had
 * moved and page against a segment that does not exist.
 *
 * AgxwAllocationFromDriverHandle recognizes both driver allocation cookies
 * used by this miniport. The plan is immutable after creation, so the live
 * handle's plan is the exact validator authority without a residency change.
 * ------------------------------------------------------------------------- */
_Use_decl_annotations_
NTSTATUS AgxwValidateUpdateAllocationProperty(
    CONST HANDLE hAdapter,
    CONST DXGKARG_VALIDATEUPDATEALLOCPROPERTY *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    AGXW_ALLOCATION *allocation;
    D3DDDI_SEGMENTPREFERENCE preferred = {0};

    if (adapter == NULL || Args == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    (VOID)InterlockedIncrement(&adapter->ValidateUpdateAllocPropertyCount);
    allocation = AgxwAllocationFromDriverHandle(
        Args->hAllocation, adapter);
    if (allocation == NULL)
        goto refuse;
    preferred.SegmentId0 = (UINT)allocation->Plan.preferred_segment;
    preferred.Direction0 = allocation->Plan.primary != 0u ? 1u : 0u;

    if (Args->SetSupportedSegmentSet != 0u &&
        Args->SupportedSegmentSet !=
            allocation->Plan.supported_segment_set) {
        goto refuse;
    }
    if (Args->SetPreferredSegment != 0u &&
        Args->PreferredSegment.Value != preferred.Value) {
        goto refuse;
    }
    if (Args->SetAccessedPhysically != 0u) {
        goto refuse;
    }
    /* Reserved must be zero: a bit this build does not know the meaning of is
     * a property we cannot have validated. */
    if (Args->Reserved != 0u) {
        goto refuse;
    }
    return STATUS_SUCCESS;

refuse:
    (VOID)InterlockedIncrement(
        &adapter->ValidateUpdateAllocPropertyRejectCount);
    return STATUS_INVALID_PARAMETER;
}

typedef struct _AGXW_CREATE_ALLOCATION_DIAGNOSTIC {
    ULONG Stage;
    uint64_t RequestedSize;
    ULONG CacheClass;
} AGXW_CREATE_ALLOCATION_DIAGNOSTIC;

static VOID AgxwWriteAtomicAllocationTrace(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_CREATEALLOCATION *Request,
    const AGXW_CREATE_ALLOCATION_DIAGNOSTIC *Diagnostic,
    NTSTATUS Status,
    UINT32 Phase)
{
    struct agxw_atomic_allocation_trace trace;
    HANDLE key = NULL;
    NTSTATUS open_status;
    UNICODE_STRING value_name;
    enum agxw_diagnostics_persistence_reason reason;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        Request == NULL || Diagnostic == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    reason = Phase == AGXW_ATOMIC_ALLOCATION_TRACE_EXIT &&
                     !NT_SUCCESS(Status)
                 ? AGXW_DIAG_PERSIST_FAILURE
                 : AGXW_DIAG_PERSIST_SUCCESS;
    if (!AgxwDiagnosticsPersistenceEnabled(Adapter, reason))
        return;

    RtlZeroMemory(&trace, sizeof(trace));
    trace.Magic = AGXW_ATOMIC_ALLOCATION_TRACE_MAGIC;
    trace.Version = AGXW_ATOMIC_ALLOCATION_TRACE_VERSION;
    trace.StructSize = (UINT32)sizeof(trace);
    trace.Phase = Phase;
    trace.RequestFlags = Request->Flags.Value;
    trace.NumAllocations = Request->NumAllocations;
    trace.ResourcePrivateSize = Request->PrivateDriverDataSize;
    trace.Status = (INT32)Status;
    trace.FailureStage = Diagnostic->Stage;
    trace.CacheClass = Diagnostic->CacheClass;
    trace.RequestedSize = Diagnostic->RequestedSize;
    trace.Sequence = (UINT32)InterlockedCompareExchange(
        &Adapter->DisplayAllocationTrace.CreateCalls, 0, 0) + 1u;

    if (Request->pAllocationInfo != NULL &&
        Request->NumAllocations != 0u) {
        trace.AllocationPrivateSizes =
            Request->pAllocationInfo[0].PrivateDriverDataSize &
            UINT32_C(0xffff);
        trace.OutputSize0 = (uint64_t)Request->pAllocationInfo[0].Size;
        if (Request->pAllocationInfo[0].hAllocation != NULL)
            trace.OutputHandleMask |= 1u;
        if (Request->NumAllocations > 1u) {
            trace.AllocationPrivateSizes |=
                (Request->pAllocationInfo[1].PrivateDriverDataSize &
                 UINT32_C(0xffff)) << 16;
            trace.OutputSize1 =
                (uint64_t)Request->pAllocationInfo[1].Size;
            if (Request->pAllocationInfo[1].hAllocation != NULL)
                trace.OutputHandleMask |= 2u;
        }
    }
    trace.ResourceOutputPresent = Request->hResource != NULL ? 1u : 0u;

    open_status = IoOpenDeviceRegistryKey(
        Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
        KEY_SET_VALUE, &key);
    if (!NT_SUCCESS(open_status))
        return;
    RtlInitUnicodeString(
        &value_name, AGXW_ATOMIC_ALLOCATION_TRACE_VALUE_NAME);
    (VOID)ZwSetValueKey(key, &value_name, 0, REG_BINARY,
                        &trace, (ULONG)sizeof(trace));
    ZwClose(key);
}

_Use_decl_annotations_
static NTSTATUS AgxwCreateAllocationImpl(
    HANDLE hAdapter, DXGKARG_CREATEALLOCATION *pCreateAllocation,
    AGXW_CREATE_ALLOCATION_DIAGNOSTIC *Diagnostic)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    DXGK_ALLOCATIONINFO *info;
    const struct agxw_alloc_private *private_data;
    struct agxw_allocation_plan plan;
    AGXW_ALLOCATION *allocation;
    AGXW_RESOURCE *resource = NULL;
    SIZE_T shadow_pages;
    uint32_t standard_format;
    int result;
    NTSTATUS status;

    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ENTRY;
    Diagnostic->RequestedSize = 0u;
    Diagnostic->CacheClass = AGXW_CREATE_ALLOCATION_CACHE_UNKNOWN;
    /* ENTRY has several distinct INVALID_PARAMETER returns whose diagnoses are
     * opposite -- bad runtime arguments vs an adapter that went unusable under
     * a healthy-looking runtime. The stage number alone cannot separate them,
     * and the ambiguity cost a full hardware cycle. Name the predicate. */
    if (adapter == NULL || pCreateAllocation == NULL ||
        pCreateAllocation->pAllocationInfo == NULL) {
        if (adapter != NULL)
            AgxwNoteCreateAllocationEntryReason(
                adapter, AGXW_CREATE_ALLOCATION_ENTRY_NULL_ARGS);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxwMemoryAdapterReady(adapter)) {
        uint32_t reason = 0u;

        if (adapter->Stopping)
            reason |= AGXW_CREATE_ALLOCATION_ENTRY_STOPPING;
        if (!adapter->Started)
            reason |= AGXW_CREATE_ALLOCATION_ENTRY_NOT_STARTED;
        if (!adapter->HardwarePrepared)
            reason |= AGXW_CREATE_ALLOCATION_ENTRY_NO_HARDWARE;
        if (!adapter->FirmwareBooted)
            reason |= AGXW_CREATE_ALLOCATION_ENTRY_NO_FIRMWARE;
        if (adapter->Uat == NULL)
            reason |= AGXW_CREATE_ALLOCATION_ENTRY_NO_UAT;
        if (InterlockedCompareExchange(
                &adapter->BackingPoolReady, 0, 0) == 0)
            reason |= AGXW_CREATE_ALLOCATION_ENTRY_NO_POOL;
        AgxwNoteCreateAllocationEntryReason(adapter, reason);
        return STATUS_INVALID_PARAMETER;
    }
    if ((pCreateAllocation->Flags.Value & ~1u) != 0u) {
        AgxwNoteCreateAllocationEntryReason(
            adapter, AGXW_CREATE_ALLOCATION_ENTRY_BAD_FLAGS);
        return STATUS_INVALID_PARAMETER;
    }

    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_CONTRACT;
    /* Contract v2 is deliberately one allocation per resource. Inspecting
     * pAllocationInfo[0] before checking the count would make a zero-count
     * request an out-of-bounds kernel read. */
    if (pCreateAllocation->NumAllocations !=
        AGXW_MAX_ALLOCATIONS_PER_RESOURCE) {
        return STATUS_INVALID_PARAMETER;
    }

    info = &pCreateAllocation->pAllocationInfo[0];
    private_data =
        (const struct agxw_alloc_private *)info->pPrivateDriverData;
    if (adapter != NULL) {
        (VOID)InterlockedExchange(
            &adapter->CreateAllocationLastDdiFlags,
            (LONG)pCreateAllocation->Flags.Value);
    }
    /* v94 adoption-chain attempt census: count the raw donor/adopt request bits
     * at ENTRY, before validation, so a REFUSED create still counts.  Against
     * the v92 success census (create_scanout_donor_count /
     * create_adopt_content_count) this separates "the UMD never emits the bit"
     * (attempts 0) from "the UMD emits it and the KMD refuses" (attempts >
     * successes, with CREATE_ALLOCATION_FAILURE / ADOPT naming the stage). */
    if (adapter != NULL && AgxwDiagnosticsCountersEnabled(adapter) &&
        private_data != NULL &&
        info->PrivateDriverDataSize >= sizeof(*private_data)) {
        if ((private_data->flags & AGXW_ALLOC_SCANOUT_DONOR) != 0u)
            (VOID)InterlockedIncrement(
                &adapter->CreateScanoutDonorAttemptCount);
        if ((private_data->flags & AGXW_ALLOC_ADOPT_EXISTING) != 0u)
            (VOID)InterlockedIncrement(
                &adapter->CreateAdoptAttemptCount);
    }
    result = agxw_create_allocation_plan(
        (const struct agxw_resource_private *)
            pCreateAllocation->pPrivateDriverData,
        pCreateAllocation->PrivateDriverDataSize,
        pCreateAllocation->Flags.Resource ? 1u : 0u,
        pCreateAllocation->NumAllocations,
        private_data,
        info->PrivateDriverDataSize,
        &plan);
    if (result == AGXW_MEMORY_UNSUPPORTED) {
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    }
    if (result != AGXW_MEMORY_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((AgxwUsesAgx3Backend(adapter) || adapter->G17PrimaryWriteContract) &&
        !(adapter->G17PrimaryWriteContract && adapter->G17PrimaryPool != NULL &&
          (AgxwG17PrimaryPlanValid(&plan) || AgxwG17StandardPrimaryPlanValid(&plan)))) {
        /* Boots 189/192: kernel standard CDD allocations (SHADOWSURFACE /
         * STAGINGSURFACE / GDISURFACE from AgxwGetStandardAllocationDriverData,
         * which uniquely tag align_log2 == AGXW_PAGE_BITS with reserved != 0
         * and SHAREABLE) MUST stay on Aperture Segment 1 (Cached=1,
         * AccessedPhysically=1, matching Boot 187 and G14 0.1.851). Moving
         * CDD's kernel-locked SHADOWSURFACE into Local Segment 2 caused
         * dxgmms2.sys+0x6e7b8 0x7E (0xC0000005) even with UMD disabled. All
         * Triton UMD shared surfaces (align_log2 == 16) and private BOs prefer
         * Local Segment 2 via agxw_allocation_plan_g17_local. */
        BOOLEAN g17_standard_kernel_alloc =
            private_data->align_log2 == AGXW_PAGE_BITS &&
            private_data->reserved != 0u &&
            (private_data->flags & AGXW_ALLOC_SHAREABLE) != 0u;
        /* Explicit private CPU-cached (WRITEBACK / VK HOST_CACHED) allocations
         * stay on Aperture Segment 1 so they retain real MmCached CPU readback
         * speed instead of being downgraded to MmWriteCombined on Local Seg 2. */
        BOOLEAN private_cached_alloc =
            plan.cached != 0u && plan.shareable == 0u;

        if (((AgxwG17LocalPoolReady(adapter) && !g17_standard_kernel_alloc &&
              !private_cached_alloc)
                 ? agxw_allocation_plan_g17_local(&plan)
                 : agxw_allocation_plan_restrict_aperture(&plan)) != AGXW_MEMORY_OK) {
            /* Render-only / Option A: UMD shareable and private allocations
             * prefer Local Segment 2 (when 17-resource pool is ready) or
             * aperture (16-resource legacy / kernel standard CDD surfaces);
             * primary, scanout and adopted-storage shapes remain on the primary
             * pool / outside this branch (S9). */
            AgxwG17RenderJournal(
                adapter, AGXW_G17_DDI_CREATE_ALLOCATION,
                AGXW_G17_REASON_PLAN_REFUSED, STATUS_GRAPHICS_DRIVER_MISMATCH,
                0u, (ULONGLONG)plan.flags | (plan.allocation_size << 32));
            return STATUS_GRAPHICS_DRIVER_MISMATCH;
        }
    }
    if (AgxwHardwareProfile(adapter)->id == AGXW_PROFILE_T6000_G13 &&
        (plan.shareable != 0u || plan.cached == 0u) && plan.primary == 0u &&
        plan.direct_scanout == 0u && plan.scanout_donor == 0u &&
        plan.adopt_content == 0u &&
        !(plan.shareable != 0u &&
          private_data->align_log2 == AGXW_PAGE_BITS &&
          private_data->reserved != 0u)) {
        if (agxw_allocation_plan_g17_local(&plan) == AGXW_MEMORY_OK)
            plan.require_direct_aperture = 0u;
    }
    if (adapter->G17PrimaryWriteContract && AgxwG17StandardPrimaryPlanValid(&plan)) {
        uint32_t width, height, format;
        uint64_t pitch, bytes;
        if (agxw_standard_desc_unpack(private_data->reserved, &width, &height, &format) != 0 ||
            width == 0 || height == 0 ||
            (format != D3DDDIFMT_A8R8G8B8 && format != D3DDDIFMT_X8R8G8B8 &&
             format != D3DDDIFMT_A8B8G8R8))
            return STATUS_INVALID_PARAMETER;
        pitch = agxw_alloc_pitch(width, plan.flags);
        bytes = pitch * height;
        if (pitch == 0 || bytes == 0 || bytes > plan.allocation_size ||
            bytes > UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK ||
            ((bytes + AGXW_WDDM_LARGE_PAGE_MASK) & ~AGXW_WDDM_LARGE_PAGE_MASK) != plan.allocation_size)
            return STATUS_INVALID_PARAMETER;
        plan.shadow_cached = 0; /* GPU mirror/snapshots are NC, CPU source stays WC. */
    }
    Diagnostic->RequestedSize = plan.requested_size;
    Diagnostic->CacheClass = plan.cached
                                 ? AGXW_CREATE_ALLOCATION_CACHE_CACHED
                                 : AGXW_CREATE_ALLOCATION_CACHE_NONCACHED;

    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_METADATA;
    allocation = (AGXW_ALLOCATION *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*allocation), AGXW_ALLOCATION_POOL_TAG);
    if (allocation == NULL) {
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(allocation, sizeof(*allocation));

    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_SIZE;
    if (plan.allocation_size > (uint64_t)MAXULONG ||
        plan.allocation_size > (uint64_t)MAXSIZE_T) {
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return STATUS_NO_MEMORY;
    }
    shadow_pages = (SIZE_T)(plan.allocation_size /
                                 NTASI_AGX_BO_UAT_PAGE_SIZE);
    if (shadow_pages == 0u) {
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return STATUS_NO_MEMORY;
    }
    allocation->Adapter = adapter;
    allocation->Plan = plan;
    allocation->ShadowPageCount = shadow_pages;
    if (plan.primary) {
        Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_PRIMARY_RESERVE;
        status = AgxwMemoryPrimaryArenaReserve(
            adapter, allocation, shadow_pages);
        if (!NT_SUCCESS(status)) {
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
            return status;
        }
    }
    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_FALLBACK_PROVISION;
    status = AgxwMemoryFallbackRecordsProvision(
        adapter, shadow_pages, allocation, FALSE,
        plan.sparse_shadow == 0u ? TRUE : FALSE,
        AGXW_ALLOCATION_SHADOW_META_TAG,
        &allocation->FallbackRecords);
    if (!NT_SUCCESS(status)) {
        AgxwMemoryDestroyAllocationFallbackAdmission(adapter, allocation);
        allocation->Adapter = NULL;
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return status;
    }
    if (adapter->G17PrimaryWriteContract && AgxwG17StandardPrimaryPlanValid(&plan)) {
        status = AgxwStandardSnapshotsReserve(adapter, (ULONG)shadow_pages);
        if (!NT_SUCCESS(status)) {
            AgxwMemoryDestroyAllocationFallbackAdmission(adapter, allocation);
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
            return status;
        }
    }
    if (plan.primary) {
        Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_PRIMARY_ATTACH;
        status = AgxwMemoryPrimaryArenaAttach(adapter, allocation);
        if (!NT_SUCCESS(status)) {
            AgxwMemoryDestroyAllocationFallbackAdmission(
                adapter, allocation);
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
            return status;
        }
    }

    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_RESOURCE_METADATA;
    if (pCreateAllocation->Flags.Resource) {
        resource = (AGXW_RESOURCE *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*resource), AGXW_RESOURCE_POOL_TAG);
        if (resource == NULL) {
            AgxwMemoryDestroyAllocationFallbackAdmission(
                adapter, allocation);
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
            return STATUS_NO_MEMORY;
        }
        RtlZeroMemory(resource, sizeof(*resource));
    }

    allocation->Magic = AGXW_ALLOCATION_MAGIC;
    allocation->Resource = resource;
    if (private_data->reserved != 0u &&
        agxw_standard_desc_unpack(private_data->reserved,
                                  &allocation->Width,
                                  &allocation->Height,
                                  &standard_format) == 0) {
        allocation->Format = (D3DDDIFORMAT)standard_format;
        allocation->Describable = TRUE;
    }

    if (resource != NULL) {
        resource->Magic = AGXW_RESOURCE_MAGIC;
        resource->Adapter = adapter;
        resource->Allocation = allocation;
        resource->AllocationCount = 1u;
    }

    Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ADMISSION_LIMIT;
    AgxwMemoryLock(adapter);
    if (adapter->AllocationCount >= AGXW_MAX_ALLOCATIONS ||
        shadow_pages > (SIZE_T)MAXLONG ||
        InterlockedCompareExchange(
            &adapter->AllocationFallbackCapacity, 0, 0) >
            MAXLONG - (LONG)shadow_pages) {
        AgxwMemoryUnlock(adapter);
        if (resource != NULL) {
            ExFreePoolWithTag(resource, AGXW_RESOURCE_POOL_TAG);
        }
        AgxwMemoryDestroyAllocationFallbackAdmission(adapter, allocation);
        allocation->Adapter = NULL;
        ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        return STATUS_NO_MEMORY;
    }
    allocation->DirectScanout = plan.direct_scanout != 0u ? TRUE : FALSE;
    adapter->AllocationCreateGeneration++;
    if (adapter->AllocationCreateGeneration == 0u)
        adapter->AllocationCreateGeneration++;
    allocation->CreateGeneration = adapter->AllocationCreateGeneration;
#if AGXW_ENABLE_SCANOUT_ADOPTION
    allocation->ScanoutDonor = plan.scanout_donor != 0u ? TRUE : FALSE;
    if (plan.adopt_content != 0u) {
        Diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ADOPT;
        ULONG failure_reason = AGXW_ADOPT_FAIL_NONE;
        AGXW_ALLOCATION *donor = AgxwAdoptConsumeLatchLocked(
            adapter, plan.allocation_size, &failure_reason);

        if (donor == NULL) {
            /* Fail the whole create: a primary whose displayed content is
             * not the donor DWM rendered into must never exist. */
            (VOID)InterlockedIncrement(&adapter->AdoptFailureCount);
            (VOID)InterlockedExchange(
                &adapter->AdoptLastFailureReason, (LONG)failure_reason);
            AgxwMemoryUnlock(adapter);
            if (resource != NULL) {
                ExFreePoolWithTag(resource, AGXW_RESOURCE_POOL_TAG);
            }
            AgxwMemoryDestroyAllocationFallbackAdmission(
                adapter, allocation);
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
            return STATUS_INVALID_PARAMETER;
        }
        allocation->ContentDonor = donor;
        donor->ContentAdopter = allocation;
        (VOID)InterlockedIncrement(&adapter->AdoptSuccessCount);
        (VOID)InterlockedIncrement(&adapter->AdoptActiveCount);
    }
#endif /* AGXW_ENABLE_SCANOUT_ADOPTION */
    allocation->Next = adapter->AllocationList;
    adapter->AllocationList = allocation;
    adapter->AllocationCount++;
    (VOID)InterlockedExchangeAdd(
        &adapter->AllocationFallbackCapacity, (LONG)shadow_pages);
#if AGXW_ENABLE_SCANOUT_ADOPTION
    /* A direct scanout primary owns its DCP-readable pages itself and needs no
     * PID latch.  Only the legacy standalone donor waits for a later adopter. */
    if (allocation->ScanoutDonor && !allocation->Plan.primary) {
        AgxwAdoptLatchDonorLocked(adapter, allocation);
    }
#endif
    AgxwMemoryUnlock(adapter);

    /* This miniport registers the WDDM 2.1 (0x6003) DDI.  Below WDDM 2.2
     * VidMm consumes this union as the byte Alignment member -- the compressed
     * MinimumPageSize/RecommendedPageSize view is a 2.2 reinterpretation of the
     * same four bytes, and the union itself carries no version guard, so
     * nothing in the headers will warn if this is written the wrong way round.
     * Writing the newer view produced the measured non-power-of-two value
     * 0x41000 for CDD's shared primary, so GPUVA mapping failed before
     * CommitVidPn.  A byte-exact 64-KiB alignment, 64-KiB-rounded Size, and
     * the segment's Use64KBPages capability are the documented inputs at this
     * revision that let VidMm select 64-KiB PTEs.  Re-check this the moment
     * AGXW_DDI_INTERFACE_VERSION reaches 0x700A.  VidMm may still convert a
     * range to 4-KiB PTEs in system memory; the admission above provisions
     * every native fallback needed for that conversion. */
    info->Alignment = (UINT)AGXW_WDDM_LARGE_PAGE_SIZE;
    info->Size = (SIZE_T)plan.allocation_size;
    info->PitchAlignedSize = 0;
    info->HintedBank.Value = 0;
    info->PreferredSegment.Value = 0;
    info->PreferredSegment.SegmentId0 = (UINT)plan.preferred_segment;
    /* PreferredSegment takes precedence over FromEndOfSegment.  A primary
     * therefore needs the preference's own top-down direction bit as well;
     * leaving Direction0 at zero made VidMm choose offset zero on 0.1.647
     * despite FromEndOfSegment=1, so SetAddress and every VSync cookie stayed
     * unmatchable. */
    info->PreferredSegment.Direction0 = plan.primary ? 1u : 0u;
    info->MmuSet = plan.supported_segment_set;
    info->SupportedWriteSegmentSet = plan.supported_segment_set;

    /* Stage 5 / Option A: BuildPagingBuffer implements
     * TRANSFER/FILL/DISCARD_CONTENT/NOTIFY_RESIDENCY. Both aperture-only and
     * dual-segment (LOCAL|APERTURE) allocations include Aperture Segment 1 in
     * SupportedWriteSegmentSet and use EvictionSegmentSet = Aperture, matching
     * G14 0.1.851's hardware-proven VidMm contract. */
    info->EvictionSegmentSet = 0;
    if (!plan.primary)
        info->EvictionSegmentSet = 1u << (AGXW_SEGMENT_APERTURE - 1u);
    info->PhysicalAdapterIndex = 0;
    info->FlagsWddm2.Value = 0;
    info->FlagsWddm2.CpuVisible = plan.cpu_visible;
    /* D3DDDI_ALLOCATIONINFO2::Primary makes Cached (and the other system-
     * memory backing flags) illegal in this KMD output.  PRIMARY admission
     * already excludes WRITEBACK, but retain the explicit output guard at
     * the WDDM boundary so a future policy extension cannot regress desktop
     * topology activation into dxgkrnl's pre-commit rejection. */
    info->FlagsWddm2.Cached = plan.primary ? 0u : plan.cached;
    /* A zero segment offset is a valid VidMm placement, but it is not a
     * usable CRTC_VSYNC retirement cookie: dxgkrnl compares the displayed
     * address against the effective PrimaryAddress it supplied to
     * SetVidPnSourceAddress.  Place scanout primaries from the high end of
     * the aperture so their segment address is nonzero without inventing a
     * second address space or changing the GPUVA contract.  The matching
     * PreferredSegment.Direction0 above is authoritative when a preferred
     * segment is present. */
    info->FlagsWddm2.FromEndOfSegment = plan.primary ? 1u : 0u;
    /* This display path consumes the allocation through DCP's physical-page
     * list, so a scanout primary is genuinely physically accessed.  Without
     * this bit VidMm upgrades our aperture-supported allocation to implicit
     * system memory: 0.1.647/648 then received PrimarySegment/Address 0/0,
     * issued no MAP_APERTURE operation, and could never retire a flip.  Keep
     * ordinary GPUVA render allocations and Option A Local Segment 2
     * allocations virtual (AccessedPhysically = 0); only aperture primaries
     * and legacy 16-resource aperture shadows need persistent aperture mapping. */
    info->FlagsWddm2.AccessedPhysically = plan.primary ||
        (adapter->G17PrimaryWriteContract && allocation->Describable &&
         !(AgxwG17LocalPoolReady(adapter) && plan.native_local != 0u) &&
         plan.flags == (AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_WRITEBACK |
                        (plan.flags & AGXW_ALLOC_PITCH_ALIGN128))) ? 1u : 0u;
    allocation->AccessedPhysically =
        info->FlagsWddm2.AccessedPhysically != 0u ? TRUE : FALSE;
    /* Keep large-page mapping enabled when the UMD permits it; the admitted
     * fallback remains available for a legal later 4-KiB conversion. */
    info->FlagsWddm2.DisableLargePageMapping =
        plan.disable_large_page_mapping;
    info->pAllocationUsageHint = NULL;
    /* The scanned-out primary must not be the allocation VidMm chooses to
     * move; everything else is ordinary. */
    info->AllocationPriority = plan.primary
                                   ? D3DDDI_ALLOCATIONPRIORITY_MAXIMUM
                                   : D3DDDI_ALLOCATIONPRIORITY_NORMAL;
    info->hAllocation = allocation;

    if (AgxwDiagnosticsCountersEnabled(adapter)) {
        if (plan.native_local != 0u) {
            (VOID)InterlockedIncrement64(
                &adapter->LocalSegmentEligibleAllocationCount);
            (VOID)InterlockedExchangeAdd64(
                &adapter->LocalSegmentEligibleAllocationBytes,
                (LONG64)plan.allocation_size);
        }
        if (plan.cached != 0u) {
            (VOID)InterlockedIncrement64(
                &adapter->CreateAllocationCachedCount);
            if (plan.sparse_shadow != 0u) {
                (VOID)InterlockedIncrement64(
                    &adapter->CreateAllocationSparseCachedCount);
            }
        } else {
            (VOID)InterlockedIncrement64(
                &adapter->CreateAllocationWriteCombinedCount);
            if (plan.sparse_shadow != 0u) {
                (VOID)InterlockedIncrement64(
                    &adapter->CreateAllocationSparseWriteCombinedCount);
            }
        }
    }

    /* v92 scanout-candidate census: classify this committed allocation so a
     * single boot shows whether DWM's full-screen composition surfaces are
     * reaching the kmd SHAREABLE (the export fix landed, DirectFlip becomes
     * possible) or still VM-private (the winsys export refusal forces the blt
     * path above the driver).  Non-fallible, gated, atomic; the plan is
     * already the final committed policy for this allocation. */
    if (AgxwDiagnosticsCountersEnabled(adapter)) {
        if (plan.shareable) {
            (VOID)InterlockedIncrement(&adapter->CreateShareableCount);
            if (plan.allocation_size >= AGXW_SCANOUT_CANDIDATE_MIN_BYTES) {
                (VOID)InterlockedIncrement(
                    &adapter->CreateScanoutCandidateCount);
            }
        }
        if (plan.scanout_donor) {
            (VOID)InterlockedIncrement(&adapter->CreateScanoutDonorCount);
        }
        if (plan.adopt_content) {
            (VOID)InterlockedIncrement(&adapter->CreateAdoptContentCount);
        }
        if (plan.primary) {
            (VOID)InterlockedIncrement(&adapter->CreatePrimaryCount);
        }
    }

    pCreateAllocation->hResource = resource;
    return STATUS_SUCCESS;
}

/* dxgkrnl permits multiple allocations in one resource only when they are
 * declared in the initial AllocateCb.  Direct scanout uses exactly one such
 * shape: [0] is Honeykrisp's noncached donor and [1] is the runtime primary
 * that adopts it.  Reuse the thoroughly-tested one-allocation creator for
 * each record, then merge their resource metadata before returning the single
 * atomic result to dxgkrnl.  No user-visible partial resource escapes on an
 * error. */
static NTSTATUS AgxwCreateAtomicScanoutPair(
    HANDLE hAdapter, DXGKARG_CREATEALLOCATION *request,
    AGXW_CREATE_ALLOCATION_DIAGNOSTIC *diagnostic)
{
    const struct agxw_resource_private *resource_private;
    const struct agxw_alloc_private *donor_private;
    const struct agxw_alloc_private *primary_private;
    struct agxw_alloc_private derived_primary_private;
    struct agxw_resource_private single_private;
    DXGKARG_CREATEALLOCATION donor_request;
    DXGKARG_CREATEALLOCATION primary_request;
    DXGKARG_DESTROYALLOCATION destroy;
    AGXW_RESOURCE *donor_resource;
    AGXW_RESOURCE *primary_resource;
    AGXW_ALLOCATION *donor;
    AGXW_ALLOCATION *primary;
    HANDLE destroy_list[1];
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    const VOID *original_primary_private;
    UINT original_primary_private_size;
    NTSTATUS status;

    if (diagnostic == NULL)
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ENTRY;
    diagnostic->RequestedSize = 0u;
    diagnostic->CacheClass = AGXW_CREATE_ALLOCATION_CACHE_UNKNOWN;
    if (adapter != NULL && request != NULL) {
        (VOID)InterlockedExchange(
            &adapter->CreateAllocationLastDdiFlags,
            (LONG)request->Flags.Value);
    }
    if (request == NULL || request->pAllocationInfo == NULL ||
        !request->Flags.Resource ||
        request->NumAllocations != AGXW_ATOMIC_SCANOUT_ALLOCATIONS ||
        request->PrivateDriverDataSize != sizeof(*resource_private))
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_CONTRACT;
    resource_private = (const struct agxw_resource_private *)
        request->pPrivateDriverData;
    donor_private = (const struct agxw_alloc_private *)
        request->pAllocationInfo[0].pPrivateDriverData;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_RESOURCE;
    if (agxw_resource_private_validate(
            resource_private, request->PrivateDriverDataSize) != 0 ||
        resource_private->allocation_count !=
            AGXW_ATOMIC_SCANOUT_ALLOCATIONS)
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_DONOR_BLOB;
    if (agxw_alloc_private_validate(
            donor_private,
            request->pAllocationInfo[0].PrivateDriverDataSize) != 0)
        return STATUS_INVALID_PARAMETER;
    diagnostic->RequestedSize = donor_private->size;
    /* dxgkrnl accepts and forwards the two-allocation resource, but on the
     * live WDDM 2.1 callback path it does not preserve allocation #1's UMD
     * private blob (0.1.611: resource and donor validated, stage 13 failed on
     * every one of four DWM buffers).  Allocation #1 is not an independent
     * caller-controlled shape: by definition of this exact atomic envelope it
     * is the same-sized adopter of allocation #0.  Derive that private record
     * in the KMD from the already-validated donor, then feed it to the ordinary
     * one-allocation implementation.  This keeps the policy fail-closed while
     * avoiding dependence on metadata dxgkrnl discards. */
    derived_primary_private = *donor_private;
    derived_primary_private.flags &=
        ~(AGXW_ALLOC_SCANOUT_DONOR | AGXW_ALLOC_WRITEBACK |
          AGXW_ALLOC_VM_PRIVATE | AGXW_ALLOC_NO_CPU_MAP |
          AGXW_ALLOC_PITCH_ALIGN128);
    derived_primary_private.flags |=
        AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SHAREABLE |
        AGXW_ALLOC_ADOPT_EXISTING;
    primary_private = &derived_primary_private;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_PRIMARY_BLOB;
    if (agxw_alloc_private_validate(
            primary_private, sizeof(derived_primary_private)) != 0)
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_DONOR_FLAGS;
    if ((donor_private->flags & AGXW_ALLOC_SCANOUT_DONOR) == 0u ||
        (donor_private->flags &
         (AGXW_ALLOC_PRIMARY | AGXW_ALLOC_ADOPT_EXISTING)) != 0u)
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_PRIMARY_FLAGS;
    if ((primary_private->flags &
         (AGXW_ALLOC_PRIMARY | AGXW_ALLOC_ADOPT_EXISTING)) !=
            (AGXW_ALLOC_PRIMARY | AGXW_ALLOC_ADOPT_EXISTING) ||
        (primary_private->flags & AGXW_ALLOC_SCANOUT_DONOR) != 0u)
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_SIZE_OVERFLOW;
    if (donor_private->size >
            UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK ||
        primary_private->size >
            UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK)
        return STATUS_INVALID_PARAMETER;
    diagnostic->Stage = AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_SIZE_MISMATCH;
    if (((donor_private->size + AGXW_WDDM_LARGE_PAGE_MASK) &
         ~(uint64_t)AGXW_WDDM_LARGE_PAGE_MASK) !=
            ((primary_private->size + AGXW_WDDM_LARGE_PAGE_MASK) &
             ~(uint64_t)AGXW_WDDM_LARGE_PAGE_MASK))
        return STATUS_INVALID_PARAMETER;

    donor_request = *request;
    donor_request.pPrivateDriverData = NULL;
    donor_request.PrivateDriverDataSize = 0u;
    donor_request.hResource = NULL;
    donor_request.NumAllocations = 1u;
    donor_request.pAllocationInfo = &request->pAllocationInfo[0];
    status = AgxwCreateAllocationImpl(
        hAdapter, &donor_request, diagnostic);
    if (!NT_SUCCESS(status))
        return status;

    single_private = *resource_private;
    single_private.allocation_count = 1u;
    primary_request = *request;
    primary_request.pPrivateDriverData = &single_private;
    primary_request.PrivateDriverDataSize = sizeof(single_private);
    primary_request.hResource = NULL;
    primary_request.NumAllocations = 1u;
    primary_request.pAllocationInfo = &request->pAllocationInfo[1];
    original_primary_private =
        request->pAllocationInfo[1].pPrivateDriverData;
    original_primary_private_size =
        request->pAllocationInfo[1].PrivateDriverDataSize;
    request->pAllocationInfo[1].pPrivateDriverData =
        &derived_primary_private;
    request->pAllocationInfo[1].PrivateDriverDataSize =
        sizeof(derived_primary_private);
    status = AgxwCreateAllocationImpl(
        hAdapter, &primary_request, diagnostic);
    request->pAllocationInfo[1].pPrivateDriverData =
        (PVOID)original_primary_private;
    request->pAllocationInfo[1].PrivateDriverDataSize =
        original_primary_private_size;
    if (!NT_SUCCESS(status)) {
        RtlZeroMemory(&destroy, sizeof(destroy));
        destroy_list[0] = request->pAllocationInfo[0].hAllocation;
        destroy.hResource = donor_request.hResource;
        destroy.NumAllocations = 1u;
        destroy.pAllocationList = destroy_list;
        destroy.Flags.DestroyResource = 1u;
        (VOID)AgxwDestroyAllocation(hAdapter, &destroy);
        request->pAllocationInfo[0].hAllocation = NULL;
        return status;
    }

    donor_resource = (AGXW_RESOURCE *)donor_request.hResource;
    primary_resource = (AGXW_RESOURCE *)primary_request.hResource;
    donor = (AGXW_ALLOCATION *)request->pAllocationInfo[0].hAllocation;
    primary = (AGXW_ALLOCATION *)request->pAllocationInfo[1].hAllocation;
    AgxwMemoryLock(adapter);
    if (!AgxwResourceValid(donor_resource, adapter) ||
        !AgxwResourceValid(primary_resource, adapter) ||
        !AgxwAllocationValid(donor, adapter) ||
        !AgxwAllocationValid(primary, adapter) ||
        donor_resource->Allocation != donor ||
        primary_resource->Allocation != primary ||
        donor->Resource != donor_resource ||
        primary->Resource != primary_resource ||
        primary->ContentDonor != donor || donor->ContentAdopter != primary) {
        AgxwMemoryUnlock(adapter);
        /* The second create succeeded, so preserve adopter-before-donor order. */
        RtlZeroMemory(&destroy, sizeof(destroy));
        destroy_list[0] = primary;
        destroy.hResource = primary_resource;
        destroy.NumAllocations = 1u;
        destroy.pAllocationList = destroy_list;
        destroy.Flags.DestroyResource = 1u;
        (VOID)AgxwDestroyAllocation(hAdapter, &destroy);
        RtlZeroMemory(&destroy, sizeof(destroy));
        destroy_list[0] = donor;
        destroy.hResource = donor_resource;
        destroy.NumAllocations = 1u;
        destroy.pAllocationList = destroy_list;
        destroy.Flags.DestroyResource = 1u;
        (VOID)AgxwDestroyAllocation(hAdapter, &destroy);
        request->pAllocationInfo[0].hAllocation = NULL;
        request->pAllocationInfo[1].hAllocation = NULL;
        return STATUS_INVALID_DEVICE_STATE;
    }
    donor_resource->SecondAllocation = primary;
    donor_resource->AllocationCount = AGXW_ATOMIC_SCANOUT_ALLOCATIONS;
    primary->Resource = donor_resource;
    primary_resource->Allocation = NULL;
    primary_resource->Magic = 0u;
    primary_resource->Adapter = NULL;
    AgxwMemoryUnlock(adapter);
    ExFreePoolWithTag(primary_resource, AGXW_RESOURCE_POOL_TAG);
    request->hResource = donor_resource;
    return STATUS_SUCCESS;
}

static VOID AgxwRecordCreateAllocationFailure(
    PAGXW_ADAPTER Adapter,
    const AGXW_CREATE_ALLOCATION_DIAGNOSTIC *Diagnostic,
    NTSTATUS Status)
{
    if (Adapter == NULL || Diagnostic == NULL)
        return;

    AgxwMemoryLock(Adapter);
    (VOID)InterlockedExchange(
        &Adapter->CreateAllocationFailureStage, (LONG)Diagnostic->Stage);
    (VOID)InterlockedExchange(
        &Adapter->CreateAllocationFailureStatus, (LONG)Status);
    (VOID)InterlockedExchange(
        &Adapter->CreateAllocationFailureRequestedSizeLow,
        (LONG)(uint32_t)Diagnostic->RequestedSize);
    (VOID)InterlockedExchange(
        &Adapter->CreateAllocationFailureRequestedSizeHigh,
        (LONG)(uint32_t)(Diagnostic->RequestedSize >> 32));
    (VOID)InterlockedExchange(
        &Adapter->CreateAllocationFailureCacheClass,
        (LONG)Diagnostic->CacheClass);
    (VOID)InterlockedIncrement(&Adapter->CreateAllocationFailureCount);
    AgxwMemoryUnlock(Adapter);
}

_Use_decl_annotations_
NTSTATUS AgxwCreateAllocation(HANDLE hAdapter,
                              DXGKARG_CREATEALLOCATION *pCreateAllocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    UINT32 flags = 0u;
    UINT32 count = 0u;
    UINT32 privateSizes = 0u;
    AGXW_CREATE_ALLOCATION_DIAGNOSTIC diagnostic;
    enum agxw_diagnostics_persistence_reason reason;
    BOOLEAN atomic_request;
    NTSTATUS status;

    if (pCreateAllocation != NULL) {
        flags = pCreateAllocation->Flags.Value;
        count = pCreateAllocation->NumAllocations;
        privateSizes = pCreateAllocation->PrivateDriverDataSize &
                       UINT32_C(0xffff);
        if (pCreateAllocation->pAllocationInfo != NULL && count != 0u) {
            privateSizes |=
                (pCreateAllocation->pAllocationInfo[0]
                     .PrivateDriverDataSize & UINT32_C(0xffff)) << 16;
        }
    }
    atomic_request = pCreateAllocation != NULL &&
                     pCreateAllocation->NumAllocations ==
                         AGXW_ATOMIC_SCANOUT_ALLOCATIONS;
    RtlZeroMemory(&diagnostic, sizeof(diagnostic));
    diagnostic.Stage = AGXW_CREATE_ALLOCATION_FAILURE_ENTRY;
    diagnostic.CacheClass = AGXW_CREATE_ALLOCATION_CACHE_UNKNOWN;
    if (atomic_request) {
        AgxwWriteAtomicAllocationTrace(
            adapter, pCreateAllocation, &diagnostic,
            STATUS_PENDING, AGXW_ATOMIC_ALLOCATION_TRACE_ENTRY);
    }

    /* Reclaim any deferred retirements first: their backing is exactly the
     * memory this create is about to ask for. */
    AgxwReapPendingDestroyAllocations(adapter);
    status = atomic_request
                 ? AgxwCreateAtomicScanoutPair(
                       hAdapter, pCreateAllocation, &diagnostic)
                 : AgxwCreateAllocationImpl(
                       hAdapter, pCreateAllocation, &diagnostic);
    if (status == STATUS_INSUFFICIENT_RESOURCES || status == STATUS_NO_MEMORY) {
        /* A reference may have dropped while the create was running. One
         * bounded retry costs nothing and converts a spurious
         * D3DERR_OUTOFVIDEOMEMORY into a normal allocation. */
        if (atomic_request) {
            AgxwWriteAtomicAllocationTrace(
                adapter, pCreateAllocation, &diagnostic, status,
                AGXW_ATOMIC_ALLOCATION_TRACE_RETRY);
        }
        AgxwDisplayRetryOwedReap(adapter);
        AgxwReapPendingDestroyAllocations(adapter);
        status = atomic_request
                     ? AgxwCreateAtomicScanoutPair(
                           hAdapter, pCreateAllocation, &diagnostic)
                     : AgxwCreateAllocationImpl(
                           hAdapter, pCreateAllocation, &diagnostic);
    }
    if (!NT_SUCCESS(status)) {
        AgxwRecordCreateAllocationFailure(adapter, &diagnostic, status);
        if (AgxwUsesAgx3Backend(adapter)) {
            AgxwG17RenderJournal(
                adapter, AGXW_G17_DDI_CREATE_ALLOCATION,
                AGXW_G17_REASON_ARGUMENT, status,
                (UINT32)diagnostic.Stage | ((UINT32)flags << 16),
                diagnostic.RequestedSize);
        }
    }
    reason = NT_SUCCESS(status) ? AGXW_DIAG_PERSIST_SUCCESS
                                : AGXW_DIAG_PERSIST_FAILURE;
    if (atomic_request) {
        AgxwWriteAtomicAllocationTrace(
            adapter, pCreateAllocation, &diagnostic, status,
            AGXW_ATOMIC_ALLOCATION_TRACE_EXIT);
    }
    if (adapter != NULL && adapter->PhysicalDeviceObject != NULL) {
        (VOID)InterlockedIncrement(
            &adapter->DisplayAllocationTrace.CreateCalls);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.CreateStatus, (LONG)status);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.CreateFlags, (LONG)flags);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.CreateCount, (LONG)count);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.CreatePrivateSizes,
            (LONG)privateSizes);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.CreateOutputSize,
            pCreateAllocation != NULL &&
                    pCreateAllocation->pAllocationInfo != NULL && count != 0u
                ? (LONG)pCreateAllocation->pAllocationInfo[0].Size
                : 0);
        /* The adapter-memory latches above remain available at COUNTERS.
         * Persistent success records require an explicit FULL run; a real
         * admission failure remains durable at every diagnostics level. */
        AgxwWriteDisplayAllocationTrace(adapter, reason);
        AgxwWriteAdmissionTrace(
            adapter,
            AGXW_ADMISSION_CREATE_ALLOCATION, flags, status, count,
            privateSizes,
            pCreateAllocation != NULL &&
                    pCreateAllocation->pAllocationInfo != NULL && count != 0u
                ? (UINT32)pCreateAllocation->pAllocationInfo[0].Size
                : 0u,
            reason);
    }
    return status;
}

_Use_decl_annotations_
static NTSTATUS AgxwDescribeAllocationImpl(
    CONST HANDLE hAdapter,
    DXGKARG_DESCRIBEALLOCATION *pDescribeAllocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    AGXW_ALLOCATION *allocation;
    UINT width;
    UINT height;
    UINT refresh_hz;
    D3DDDIFORMAT format;

    if (adapter == NULL || pDescribeAllocation == NULL ||
        pDescribeAllocation->hAllocation == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }

    AgxwMemoryLock(adapter);
    allocation = AgxwAllocationFromDriverHandle(
        pDescribeAllocation->hAllocation, adapter);
    if (allocation == NULL || !allocation->Describable) {
        AgxwMemoryUnlock(adapter);
        return STATUS_INVALID_PARAMETER;
    }
    width = allocation->Width;
    height = allocation->Height;
    format = allocation->Format;
    refresh_hz = adapter->Display.ActiveRefreshHz;
    AgxwMemoryUnlock(adapter);

    /* DxgkDdiDescribeAllocation documents SUCCESS/INVALID_PARAMETER only, so
     * STATUS_GRAPHICS_INVALID_FREQUENCY was an illegal return. It also fired
     * whenever ActiveRefreshHz was not exactly 60 or 120 -- including 0, its
     * value before the first mode set. */
    if (refresh_hz != ASI_DISP_J414S_FALLBACK_REFRESH_HZ &&
        refresh_hz != ASI_DISP_J414S_REFRESH_HZ) {
        return STATUS_INVALID_PARAMETER;
    }

    pDescribeAllocation->Width = width;
    pDescribeAllocation->Height = height;
    pDescribeAllocation->Format = format;
    pDescribeAllocation->MultisampleMethod.NumSamples = 1u;
    pDescribeAllocation->MultisampleMethod.NumQualityLevels = 0u;
    /* MUST equal the VidPN target mode's VSyncFreq (AppleDisplay.c ~2400).
     * This reported a rounded refresh_hz/1 = 60/1 while the only target mode we
     * publish is 2892500/48209 (59.99917 Hz). D3DKMTSetDisplayMode -- reached
     * ONLY on the exclusive-fullscreen path -- compares a primary's description
     * against the committed mode, so the two disagreed exactly when it mattered
     * and never otherwise. Measured 2026-08-19: SetFullscreenState returned
     * DXGI_ERROR_DEVICE_REMOVED for both flip and blt with no TDR and no PnP
     * restart, i.e. dxgkrnl faulted the mode set rather than resetting us. */
    AppleDisplayLibraryGetVSyncFrequency(
        &adapter->Display,
        &pDescribeAllocation->RefreshRate.Numerator,
        &pDescribeAllocation->RefreshRate.Denominator);
    pDescribeAllocation->PrivateDriverFormatAttribute = 0u;
    pDescribeAllocation->Rotation = D3DDDI_ROTATION_IDENTITY;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDescribeAllocation(
    CONST HANDLE hAdapter,
    DXGKARG_DESCRIBEALLOCATION *pDescribeAllocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    enum agxw_diagnostics_persistence_reason reason;
    NTSTATUS status =
        AgxwDescribeAllocationImpl(hAdapter, pDescribeAllocation);

    reason = NT_SUCCESS(status) ? AGXW_DIAG_PERSIST_SUCCESS
                                : AGXW_DIAG_PERSIST_FAILURE;

    if (adapter != NULL && adapter->PhysicalDeviceObject != NULL) {
        (VOID)InterlockedIncrement(
            &adapter->DisplayAllocationTrace.DescribeCalls);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.DescribeStatus, (LONG)status);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.DescribeWidth,
            pDescribeAllocation != NULL
                ? (LONG)pDescribeAllocation->Width
                : 0);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.DescribeHeight,
            pDescribeAllocation != NULL
                ? (LONG)pDescribeAllocation->Height
                : 0);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.DescribeFormat,
            pDescribeAllocation != NULL
                ? (LONG)pDescribeAllocation->Format
                : 0);
        /* The adapter-memory latches above remain available at COUNTERS.
         * Persistent success records require an explicit FULL run; a real
         * admission failure remains durable at every diagnostics level. */
        AgxwWriteDisplayAllocationTrace(adapter, reason);
        AgxwWriteAdmissionTrace(
            adapter,
            AGXW_ADMISSION_DESCRIBE_ALLOCATION, 0u, status,
            pDescribeAllocation != NULL ? pDescribeAllocation->Width : 0u,
            pDescribeAllocation != NULL ? pDescribeAllocation->Height : 0u,
            pDescribeAllocation != NULL
                ? (UINT32)pDescribeAllocation->Format
                : 0u,
            reason);
    }
    return status;
}

/* The runtime can destroy the resource as soon as DestroyAllocation
 * returns, including when backing retirement must be retried later. */
static VOID AgxwDetachAllocationResourceLocked(
    PAGXW_ADAPTER adapter, AGXW_ALLOCATION *allocation)
{
    AGXW_RESOURCE *resource = allocation->Resource;

    if (resource != NULL && AgxwResourceValid(resource, adapter)) {
        if (resource->Allocation == allocation)
            resource->Allocation = NULL;
        if (resource->SecondAllocation == allocation)
            resource->SecondAllocation = NULL;
    }
    allocation->Resource = NULL;
}

_Use_decl_annotations_
/* Retire one allocation's backing under DeviceLock.
 *
 * Split out of AgxwDestroyAllocation so the deferred reaper runs the identical
 * transactional sequence: prove the whole record registry, then remove it.
 * On success the caller owns *Retired and must finish teardown outside the
 * lock (the admission destroy takes its own locks). */
static NTSTATUS AgxwRetireAllocationBackingLocked(
    PAGXW_ADAPTER adapter, AGXW_ALLOCATION *allocation)
{
    AGXW_ALLOCATION **link;

    link = &adapter->AllocationList;
    while (*link != NULL && *link != allocation) {
        link = &(*link)->Next;
    }
    if (*link != allocation || adapter->AllocationCount == 0u) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    {
        PAGXW_ALLOCATION_FALLBACK_RECORD records =
            allocation->FallbackRecords;
        SIZE_T record_index;

        /* Prove the complete registry set before removing its first
         * member, so allocation retirement is transactional. */
        for (record_index = 0u;
             records != NULL &&
             record_index < allocation->ShadowPageCount;
             record_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                &records[record_index];

            if (record->State != 2u ||
                record->Allocation != allocation)
                continue;
            if (!AgxwMemoryShadowLookupContainsRecordLocked(adapter, record) ||
                InterlockedCompareExchange(
                    &record->DisplayReferenceCount, 0, 0) != 0) {
                return STATUS_INVALID_DEVICE_STATE;
            }
        }
        for (record_index = 0u;
             records != NULL &&
             record_index < allocation->ShadowPageCount;
             record_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                &records[record_index];

            if (record->State != 2u ||
                record->Allocation != allocation)
                continue;
            AgxwMemoryShadowLookupRemoveCommittedLocked(
                adapter, record);
            if (record->Page.bound != 0u) {
                (VOID)InterlockedDecrement(
                    &adapter->AllocationShadowBoundPages);
                if (!AgxwAllocationOwnsCanonicalBacking(allocation)) {
                    uint32_t sb = allocation->ShadowBucketVmId < AGXW_VM_CONTEXT_COUNT
                        ? allocation->ShadowBucketVmId : 0u;
                    (VOID)InterlockedDecrement(
                        &adapter->AllocationNonPrimaryShadowBoundPages);
                    (VOID)InterlockedDecrement(
                        &adapter->AllocationNonPrimaryShadowPagesByVm[sb]);
                }
            }
            if (record->Page.gpu_dirty != 0u) {
                (VOID)InterlockedDecrement(
                    &adapter->AllocationShadowDirtyPages);
            }
            AgxwMemoryFallbackReleaseCommittedLocked(adapter, record);
        }
        if (AgxwUsesAgx3Backend(adapter))
            AgxwG17RenderDrainRetiredUmaSlabsBatchedLocked(adapter);
    }
    AgxwAdoptUnlinkForDestroyLocked(adapter, allocation);
    AgxwDirectBindingRemoveAllocationLocked(
        adapter, (uintptr_t)allocation, allocation->CreateGeneration);
    *link = allocation->Next;
    adapter->AllocationCount--;
    (VOID)InterlockedExchangeAdd(
        &adapter->AllocationFallbackCapacity,
        -(LONG)allocation->ShadowPageCount);
    AgxwDetachAllocationResourceLocked(adapter, allocation);
    AgxwSubmitResolutionInvalidateLocked(adapter);
    allocation->Magic = 0;
    allocation->Next = NULL;
    return STATUS_SUCCESS;
}

/* Is every per-allocation reference gone? These are the only references that
 * can legally reach the backing after the runtime handle is dead. */
static BOOLEAN AgxwAllocationQuiescentLocked(const AGXW_ALLOCATION *allocation)
{
    return !allocation->StandardGpuActive && allocation->OpenCount == 0u &&
           InterlockedCompareExchange(
               (volatile LONG *)&allocation->DisplayReferenceCount, 0, 0) == 0 &&
           InterlockedCompareExchange(
               (volatile LONG *)&allocation->SubmissionReferenceCount, 0, 0) == 0 &&
           InterlockedCompareExchange(
               (volatile LONG *)&allocation->ReadMappingReferenceCount,
               0, 0) == 0;
}

/* Reclaim allocations whose destroy was deferred and whose last reference has
 * since dropped. Runs the retirement under DeviceLock, finishes each teardown
 * outside it. A failed validation leaves the list intact; pass over a wedged
 * record so it can neither spin this loop nor hold the others, and stop when
 * a complete pass makes no progress. */
VOID AgxwReapPendingDestroyAllocations(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (InterlockedCompareExchange(
            &Adapter->DestroyAllocationPendingCount, 0, 0) == 0)
        return;

    for (;;) {
        AGXW_ALLOCATION *victim = NULL;
        AGXW_ALLOCATION *candidate;

        AgxwMemoryLock(Adapter);
        for (candidate = Adapter->AllocationList; candidate != NULL;
             candidate = candidate->Next) {
            if (InterlockedCompareExchange(
                    &candidate->DestroyPending, 0, 0) == 0)
                continue;
            if (!AgxwAllocationQuiescentLocked(candidate))
                continue;
            if (NT_SUCCESS(AgxwRetireAllocationBackingLocked(
                    Adapter, candidate))) {
                victim = candidate;
                break;
            }
        }
        if (victim != NULL) {
            (VOID)InterlockedDecrement(
                &Adapter->DestroyAllocationPendingCount);
            (VOID)InterlockedIncrement(
                &Adapter->DestroyAllocationReapedCount);
        }
        AgxwMemoryUnlock(Adapter);

        if (victim == NULL)
            return;
        AgxwMemoryDestroyAllocationFallbackAdmission(Adapter, victim);
        victim->Adapter = NULL;
        ExFreePoolWithTag(victim, AGXW_ALLOCATION_POOL_TAG);
    }
}

static NTSTATUS AgxwDestroyAllocationSingle(
    HANDLE hAdapter,
    const DXGKARG_DESTROYALLOCATION *pDestroyAllocation)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    AGXW_ALLOCATION *allocation = NULL;
    AGXW_RESOURCE *resource;
    NTSTATUS retire_status;
    BOOLEAN retired = FALSE;
    BOOLEAN request_display_reap = FALSE;

    if (adapter == NULL || pDestroyAllocation == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((pDestroyAllocation->Flags.Value & ~1u) != 0u ||
        pDestroyAllocation->NumAllocations >
            AGXW_MAX_ALLOCATIONS_PER_RESOURCE) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pDestroyAllocation->NumAllocations != 0u) {
        if (pDestroyAllocation->pAllocationList == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        allocation =
            (AGXW_ALLOCATION *)pDestroyAllocation->pAllocationList[0];
        if (!AgxwAllocationValid(allocation, adapter)) {
            return STATUS_INVALID_PARAMETER;
        }
    }

    resource = (AGXW_RESOURCE *)pDestroyAllocation->hResource;
    if (resource != NULL && !AgxwResourceValid(resource, adapter)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pDestroyAllocation->Flags.DestroyResource && resource == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (resource != NULL &&
        ((resource->Allocation != NULL &&
          resource->Allocation != allocation) ||
         (resource->SecondAllocation != NULL &&
          resource->SecondAllocation != allocation)) &&
        pDestroyAllocation->Flags.DestroyResource) {
        /* Never destroy a resource while its allocation still exists. */
        return STATUS_INVALID_DEVICE_STATE;
    }

    (VOID)InterlockedIncrement(&adapter->DestroyAllocationCalls);
    /* Opportunistic: a destroy is the most likely moment for an earlier
     * deferral to have become reapable. */
    AgxwReapPendingDestroyAllocations(adapter);

    if (allocation != NULL) {
        AgxwMemoryLock(adapter);

        /* Part 8 (the coordinator's ruling on P1): the destroy never fails
         * and never unmaps. Ledger entries still mapping this allocation are
         * only counted and journalled, "allocation destroyed while still
         * mapped" (AgxwApertureNoteDestroyedAllocationLocked, Paging.c); they
         * keep a stamp no allocation has any more, which no lookup matches.
         * VidMm normally unmaps first, so this finds nothing. */
        AgxwApertureNoteDestroyedAllocationLocked(adapter, allocation->CreateGeneration);

        /* A cached VM snapshot owns only allocation identity while inactive,
         * so destroy must detach every current cache that names this object.
         * An active borrower keeps its detached snapshot and submission
         * lifetime until completion; an inactive snapshot releases here and
         * can never pin deferred destroy waiting for a future mutation. */
        AgxwInvalidateUserUatReadRetentionAllocationLocked(
            adapter, allocation);

        /* Only per-allocation references may block retirement.  This used to
         * additionally refuse whenever the ADAPTER had any submission accepted,
         * any publication in flight, or any GPU-write-owned shadow page --
         * conditions that are essentially always true under a compositor
         * presenting at 60 Hz.  Since dxgkrnl does not retry a failed
         * DestroyAllocation, that turned every concurrent destroy into a
         * permanent backing-pool lease leak, and the pool then answered
         * D3DERR_OUTOFVIDEOMEMORY on a machine with a gigabyte free.  The
         * per-allocation counters below are the real safety property: a
         * submission holds SubmissionReferenceCount for exactly as long as it
         * can reach this allocation's shadow pages (including while it owns
         * them for GPU write), a cached VM mapping holds
         * ReadMappingReferenceCount until invalidation, and display references
         * are counted the same way. */
        if (!AgxwAllocationQuiescentLocked(allocation)) {
            /* Kill the runtime handle now, retire the backing later.
             * dxgmms2 immediately unlocks/frees the VidMm source pages once
             * DestroyAllocation returns STATUS_SUCCESS, so detach every source
             * alias and unlink from CpuAuthShadowHead right now. */
            if (InterlockedCompareExchange(
                    &allocation->DestroyPending, 1, 0) == 0) {
                (VOID)InterlockedIncrement(
                    &adapter->DestroyAllocationDeferredCount);
                (VOID)InterlockedIncrement(
                    &adapter->DestroyAllocationPendingCount);
            }
            AgxwDetachDestroyedAllocationSourceAliasesLocked(
                adapter, allocation);
            if (InterlockedCompareExchange(
                    &allocation->DisplayReferenceCount, 0, 0) != 0) {
                request_display_reap = TRUE;
            }
            AgxwDetachAllocationResourceLocked(adapter, allocation);
            AgxwMemoryUnlock(adapter);
            if (request_display_reap) {
                (VOID)InterlockedExchange(
                    &adapter->DisplayRetirementReapRequested, 1);
                AgxwQueueDisplayFlipWorker(adapter);
            }
            if (pDestroyAllocation->Flags.DestroyResource) {
                resource->Magic = 0;
                ExFreePoolWithTag(resource, AGXW_RESOURCE_POOL_TAG);
            }
            return STATUS_SUCCESS;
        }

        retire_status = AgxwRetireAllocationBackingLocked(adapter, allocation);
        if (NT_SUCCESS(retire_status)) {
            retired = TRUE;
        } else {
            /* The record registry is inconsistent -- do not free, but do not
             * refuse either: leave it pending so the reaper can retry rather
             * than leaking the lease outright. */
            if (InterlockedCompareExchange(
                    &allocation->DestroyPending, 1, 0) == 0) {
                (VOID)InterlockedIncrement(
                    &adapter->DestroyAllocationBusyCount);
                (VOID)InterlockedIncrement(
                    &adapter->DestroyAllocationPendingCount);
            }
            AgxwDetachDestroyedAllocationSourceAliasesLocked(
                adapter, allocation);
            AgxwDetachAllocationResourceLocked(adapter, allocation);
            if (InterlockedCompareExchange(
                    &allocation->DisplayReferenceCount, 0, 0) != 0) {
                request_display_reap = TRUE;
            }
        }
        AgxwMemoryUnlock(adapter);

        if (request_display_reap) {
            (VOID)InterlockedExchange(
                &adapter->DisplayRetirementReapRequested, 1);
            AgxwQueueDisplayFlipWorker(adapter);
        }

        if (retired) {
            (VOID)InterlockedIncrement(&adapter->DestroyAllocationFreed);
            AgxwMemoryDestroyAllocationFallbackAdmission(adapter, allocation);
            allocation->Adapter = NULL;
            ExFreePoolWithTag(allocation, AGXW_ALLOCATION_POOL_TAG);
        }
    }

    if (pDestroyAllocation->Flags.DestroyResource) {
        resource->Magic = 0;
        ExFreePoolWithTag(resource, AGXW_RESOURCE_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

NTSTATUS AgxwDestroyAllocation(
    HANDLE hAdapter,
    const DXGKARG_DESTROYALLOCATION *pDestroyAllocation)
{
    DXGKARG_DESTROYALLOCATION one;
    HANDLE ordered[AGXW_ATOMIC_SCANOUT_ALLOCATIONS];
    AGXW_ALLOCATION *first;
    AGXW_ALLOCATION *second;
    NTSTATUS status;

    if (pDestroyAllocation == NULL ||
        pDestroyAllocation->NumAllocations <=
            AGXW_MAX_ALLOCATIONS_PER_RESOURCE)
        return AgxwDestroyAllocationSingle(hAdapter, pDestroyAllocation);
    if (pDestroyAllocation->NumAllocations !=
            AGXW_ATOMIC_SCANOUT_ALLOCATIONS ||
        pDestroyAllocation->pAllocationList == NULL)
        return STATUS_INVALID_PARAMETER;

    first = (AGXW_ALLOCATION *)pDestroyAllocation->pAllocationList[0];
    second = (AGXW_ALLOCATION *)pDestroyAllocation->pAllocationList[1];
    /* Retire the adopter before the donor regardless of dxgkrnl's list order. */
    if (first != NULL && second != NULL && first->ContentAdopter == second) {
        ordered[0] = second;
        ordered[1] = first;
    } else {
        ordered[0] = first;
        ordered[1] = second;
    }
    for (ULONG index = 0u;
         index < AGXW_ATOMIC_SCANOUT_ALLOCATIONS; index++) {
        RtlZeroMemory(&one, sizeof(one));
        one.NumAllocations = 1u;
        one.pAllocationList = &ordered[index];
        status = AgxwDestroyAllocationSingle(hAdapter, &one);
        if (!NT_SUCCESS(status))
            return status;
    }
    if (pDestroyAllocation->Flags.DestroyResource) {
        RtlZeroMemory(&one, sizeof(one));
        one.hResource = pDestroyAllocation->hResource;
        one.Flags.DestroyResource = 1u;
        status = AgxwDestroyAllocationSingle(hAdapter, &one);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * v52 backing-pool and CreateAllocation diagnostics.
 *
 * Lease/release and the failure latch both mutate under DeviceLock. Walk the
 * bitmap under that same lock so each used/free/largest-run triple is exact and
 * the multi-field CreateAllocation record cannot be torn across failures.
 * ------------------------------------------------------------------------- */

_Use_decl_annotations_
VOID AgxwFillMemoryDiagnostics(
    PAGXW_ADAPTER Adapter, struct agxw_paging_diagnostics *Diagnostics)
{
    struct agxw_backing_pool_zone_stats cached = {0};
    struct agxw_backing_pool_zone_stats noncached = {0};

    if (Adapter == NULL || Diagnostics == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;

    AgxwMemoryLock(Adapter);
    Diagnostics->backing_pool_lease_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolLeaseCount, 0, 0);
    Diagnostics->backing_pool_leased_pages =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolLeasedPages, 0, 0);
    Diagnostics->backing_pool_high_water_pages =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolHighWaterPages, 0, 0);
    Diagnostics->backing_pool_elastic_pages =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolElasticPages, 0, 0);
    Diagnostics->backing_pool_elastic_failures =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolElasticFailures, 0, 0);
    Diagnostics->backing_pool_cached_spill_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolCachedSpillCount, 0, 0);
    Diagnostics->backing_pool_lease_failures =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolLeaseFailures, 0, 0);
    if (InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) != 0 &&
        Adapter->BackingPoolBitmapBuffer != NULL &&
        Adapter->BackingPoolPageCount >= AGXW_BACKING_POOL_V1_PAGE_COUNT &&
        Adapter->BackingPoolPageCount <= AGXW_BACKING_POOL_V1_MAX_PAGE_COUNT &&
        agxw_backing_pool_zone_stats(
            (const uint32_t *)Adapter->BackingPoolBitmapBuffer,
            Adapter->BackingPoolPageCount,
            Adapter->BackingPoolPartition.kmd_cached_first_page,
            Adapter->BackingPoolPartition.kmd_cached_page_count,
            &cached) ==
            AGXW_BACKING_POOL_OK &&
        agxw_backing_pool_zone_stats(
            (const uint32_t *)Adapter->BackingPoolBitmapBuffer,
            Adapter->BackingPoolPageCount,
            Adapter->BackingPoolPartition.kmd_noncached_first_page,
            Adapter->BackingPoolPartition.kmd_noncached_page_count,
            &noncached) ==
            AGXW_BACKING_POOL_OK) {
        Diagnostics->backing_pool_cached_used_pages = cached.used_pages;
        Diagnostics->backing_pool_cached_free_pages = cached.free_pages;
        Diagnostics->backing_pool_cached_largest_free_run =
            cached.largest_free_run;
        Diagnostics->backing_pool_noncached_used_pages = noncached.used_pages;
        Diagnostics->backing_pool_noncached_free_pages = noncached.free_pages;
        Diagnostics->backing_pool_noncached_largest_free_run =
            noncached.largest_free_run;
    }
    Diagnostics->create_allocation_failure_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CreateAllocationFailureCount, 0, 0);
    Diagnostics->alias_map_null_map_failed =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AliasMapNullMapFailed, 0, 0);
    Diagnostics->alias_map_fail_byte_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AliasMapFailByteCount, 0, 0);
    Diagnostics->alias_map_fail_byte_offset =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AliasMapFailByteOffset, 0, 0);
    Diagnostics->cdd_fallback_row_bad_param =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CddFallbackRowBadParam, 0, 0);
    Diagnostics->cdd_fallback_row_bad_address =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CddFallbackRowBadAddress, 0, 0);
    Diagnostics->alias_map_null_no_mdl = (uint32_t)InterlockedCompareExchange(
        &Adapter->AliasMapNullNoMdl, 0, 0);
    Diagnostics->alias_map_null_slot_busy =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AliasMapNullSlotBusy, 0, 0);
    Diagnostics->create_allocation_failure_stage =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CreateAllocationFailureStage, 0, 0);
    Diagnostics->create_allocation_failure_status =
        InterlockedCompareExchange(
            &Adapter->CreateAllocationFailureStatus, 0, 0);
    Diagnostics->create_allocation_failure_requested_size_low =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CreateAllocationFailureRequestedSizeLow, 0, 0);
    Diagnostics->create_allocation_failure_requested_size_high =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CreateAllocationFailureRequestedSizeHigh, 0, 0);
    Diagnostics->destroy_allocation_busy_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DestroyAllocationBusyCount, 0, 0);
    Diagnostics->destroy_allocation_deferred_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DestroyAllocationDeferredCount, 0, 0);
    Diagnostics->destroy_allocation_pending_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DestroyAllocationPendingCount, 0, 0);
    Diagnostics->destroy_allocation_calls =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DestroyAllocationCalls, 0, 0);
    Diagnostics->destroy_allocation_freed =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DestroyAllocationFreed, 0, 0);
    Diagnostics->display_flip_poisoned =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0);
    Diagnostics->display_flip_poison_reason =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisonReason, 0, 0);
    Diagnostics->create_allocation_last_ddi_flags =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CreateAllocationLastDdiFlags, 0, 0);
    Diagnostics->cdd_copy_source_byte_or =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CddCopySourceByteOr, 0, 0);
    Diagnostics->cdd_copy_source_nonzero_chunks =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CddCopySourceNonZeroChunks, 0, 0);
    Diagnostics->cdd_copy_source_chunks =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CddCopySourceChunks, 0, 0);
    Diagnostics->destroy_allocation_reaped_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->DestroyAllocationReapedCount, 0, 0);
    Diagnostics->create_allocation_failure_cache_class =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->CreateAllocationFailureCacheClass, 0, 0);
    Diagnostics->create_allocation_cached_count =
        (uint64_t)InterlockedCompareExchange64(
            &Adapter->CreateAllocationCachedCount, 0, 0);
    Diagnostics->create_allocation_write_combined_count =
        (uint64_t)InterlockedCompareExchange64(
            &Adapter->CreateAllocationWriteCombinedCount, 0, 0);
    Diagnostics->create_allocation_sparse_cached_count =
        (uint64_t)InterlockedCompareExchange64(
            &Adapter->CreateAllocationSparseCachedCount, 0, 0);
    Diagnostics->create_allocation_sparse_write_combined_count =
        (uint64_t)InterlockedCompareExchange64(
            &Adapter->CreateAllocationSparseWriteCombinedCount, 0, 0);
    AgxwMemoryUnlock(Adapter);
}

/* -------------------------------------------------------------------------
 * v51 diagnostics: adoption counters plus the on-demand panel-source read.
 *
 * The sampler maps the physical pages latched by the most recent successful
 * display page-reference (the exact pages the display transport was given)
 * and ORs their bytes.  scanout_sample_byte_or != 0 is therefore direct
 * evidence that the memory the panel scans out contains pixels -- the
 * one-boot verdict for scanout-donor adoption.  Bounded: at most
 * AGXW_DIAG_SCANOUT_SAMPLE_MAX native pages, first 4 KiB of each, mapped
 * read-only once per query.  Runs only from the PASSIVE QueryAdapterInfo
 * path; a benign race against surface eviction can at worst sample stale
 * pixels, never write anything.
 * ------------------------------------------------------------------------- */

#if AGXW_ENABLE_SCANOUT_ADOPTION
#define AGXW_DIAG_SCANOUT_SUBPAGES \
    ((SIZE_T)(NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE))

typedef struct _AGXW_DIAG_SAMPLE_MDL {
    MDL Mdl;
    PFN_NUMBER Pfns[AGXW_DIAG_SCANOUT_SAMPLE_MAX *
                    (NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE)];
} AGXW_DIAG_SAMPLE_MDL;

/* Full-surface content scan.  Walks every retained scanout page in windows,
 * full byte-OR, no stride and no sampling.  PASSIVE only. */
VOID AgxwDiagScanoutFullScan(
    PAGXW_ADAPTER Adapter, struct agxw_paging_diagnostics *Diagnostics,
    LONG Cached, AGXW_DIAG_SAMPLE_MDL *Scratch)
{
    /* The caller's MDL scratch is reused deliberately: a second one here is
     * ~2 KiB that the linked-kernel-stack budget will not absorb once this
     * helper inlines (measured frame 0x1460 against a 0x1000 ceiling). */
    const uint64_t *full;
    LONG total;
    LONG done = 0;
    uint32_t byte_or = 0u;
    uint32_t nonzero_pages = 0u;
    uint32_t scanned = 0u;
    uint32_t first_nonzero = 0xffffffffu;
    uint32_t last_nonzero = 0u;
    uint32_t run = 0u;
    uint32_t longest_run = 0u;

    Diagnostics->scanout_first_nonzero_page = 0u;
    Diagnostics->scanout_last_nonzero_page = 0u;
    Diagnostics->scanout_longest_run_pages = 0u;
    Diagnostics->scanout_accum_byte_or = 0u;
    Diagnostics->scanout_accum_nonzero_pages = 0u;
    Diagnostics->scanout_accum_pages = 0u;
    Diagnostics->scanout_accum_generations = 0u;
    Diagnostics->scanout_base_low = 0u;
    Diagnostics->scanout_base_high = 0u;
    Diagnostics->scanout_base_pages = 0u;
    Diagnostics->scanout_base_contiguous = 0u;

    AgxwMemoryLock(Adapter);
    full = (const uint64_t *)Adapter->DiagScanoutFullPages;
    total = InterlockedCompareExchange(&Adapter->DiagScanoutFullCount, 0, 0);
    if (full == NULL || total <= 0) {
        AgxwMemoryUnlock(Adapter);
        return;
    }
    /* v91: the LIVE panel-source identity, for out-of-band capture.  These
     * are the exact physical pages the display transport was given (the
     * retained reference list this very scan reads), so an external reader
     * pointed at them sees what DCP scans -- unlike the pre-takeover
     * framebuffer base a capture tool may still be hardcoding.  contiguous=1
     * certifies the whole surface is one physical run (a single backing-pool
     * lease), so a linear read of pages*16KiB from base covers everything;
     * contiguous=0 means the list is scattered (elastic backing) and a
     * linear read is NOT valid past the first break. */
    {
        uint64_t scan_base = full[0];
        uint32_t scan_contiguous = 1u;
        LONG walk;

        for (walk = 0; walk < total; walk++) {
            if (full[walk] !=
                scan_base + (uint64_t)walk * NTASI_AGX_BO_UAT_PAGE_SIZE) {
                scan_contiguous = 0u;
                break;
            }
        }
        Diagnostics->scanout_base_low = (uint32_t)scan_base;
        Diagnostics->scanout_base_high = (uint32_t)(scan_base >> 32);
        Diagnostics->scanout_base_pages = (uint32_t)total;
        Diagnostics->scanout_base_contiguous = scan_contiguous;
    }

    while (done < total) {
        LONG window = total - done;
        PPFN_NUMBER pfns;
        PVOID mapping;
        LONG index;

        if (window > (LONG)AGXW_DIAG_SCANOUT_SAMPLE_MAX)
            window = (LONG)AGXW_DIAG_SCANOUT_SAMPLE_MAX;

        for (index = 0; index < window; index++) {
            uint64_t pa = full[done + index];

            if (pa == 0u || pa >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
                (pa & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u) {
                AgxwMemoryUnlock(Adapter);
                return; /* partial result is worse than none */
            }
        }
        RtlZeroMemory(Scratch, sizeof(*Scratch));
        MmInitializeMdl(&Scratch->Mdl, NULL,
                        (SIZE_T)window * NTASI_AGX_BO_UAT_PAGE_SIZE);
        Scratch->Mdl.MdlFlags |= MDL_PAGES_LOCKED;
        pfns = MmGetMdlPfnArray(&Scratch->Mdl);
        for (index = 0; index < window; index++) {
            SIZE_T sub;

            for (sub = 0u; sub < AGXW_DIAG_SCANOUT_SUBPAGES; sub++) {
                pfns[(SIZE_T)index * AGXW_DIAG_SCANOUT_SUBPAGES + sub] =
                    (PFN_NUMBER)((full[done + index] >> PAGE_SHIFT) + sub);
            }
        }
        mapping = MmMapLockedPagesSpecifyCache(
            &Scratch->Mdl, KernelMode,
            Cached != 0 ? MmCached : MmWriteCombined, NULL, FALSE,
            NormalPagePriority | MdlMappingNoExecute | MdlMappingNoWrite);
        if (mapping == NULL)
            break; /* report what was covered so far */
        for (index = 0; index < window; index++) {
            const UCHAR *page = (const UCHAR *)mapping +
                                (SIZE_T)index * NTASI_AGX_BO_UAT_PAGE_SIZE;
            uint32_t page_or = 0u;
            SIZE_T offset;

            for (offset = 0u; offset < NTASI_AGX_BO_UAT_PAGE_SIZE; offset++)
                page_or |= page[offset];
            byte_or |= page_or;
            if (page_or != 0u) {
                if (first_nonzero == 0xffffffffu)
                    first_nonzero = scanned;
                last_nonzero = scanned;
                nonzero_pages++;
                run++;
                if (run > longest_run)
                    longest_run = run;
            } else {
                run = 0u;
            }
            scanned++;
        }
        MmUnmapLockedPages(mapping, &Scratch->Mdl);
        done += window;
    }
    AgxwMemoryUnlock(Adapter);

    Diagnostics->scanout_accum_byte_or = byte_or;
    Diagnostics->scanout_accum_nonzero_pages = nonzero_pages;
    Diagnostics->scanout_accum_pages = scanned;
    Diagnostics->scanout_accum_generations = (uint32_t)total;
    Diagnostics->scanout_first_nonzero_page =
        (first_nonzero == 0xffffffffu) ? 0u : first_nonzero;
    Diagnostics->scanout_last_nonzero_page = last_nonzero;
    Diagnostics->scanout_longest_run_pages = longest_run;
}

_Use_decl_annotations_
VOID AgxwFillAdoptionDiagnostics(
    PAGXW_ADAPTER Adapter, struct agxw_paging_diagnostics *Diagnostics)
{
    LONG adopted;
    LONG generation;

    if (Adapter == NULL || Diagnostics == NULL)
        return;
    Diagnostics->adopt_donor_latch_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptDonorLatchCount, 0, 0);
    Diagnostics->adopt_donor_latch_overwrites =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptDonorLatchOverwrites, 0, 0);
    Diagnostics->adopt_success_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptSuccessCount, 0, 0);
    Diagnostics->adopt_failure_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptFailureCount, 0, 0);
    Diagnostics->adopt_last_failure_reason =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptLastFailureReason, 0, 0);
    Diagnostics->adopt_active_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptActiveCount, 0, 0);
    Diagnostics->adopt_severed_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptSeveredCount, 0, 0);
    Diagnostics->adopt_display_references =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptDisplayReferences, 0, 0);
    Diagnostics->adopt_display_reference_failures =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptDisplayReferenceFailures, 0, 0);
    Diagnostics->adopt_cdd_touch_count =
        (uint32_t)InterlockedCompareExchange(
            &Adapter->AdoptCddTouchCount, 0, 0);
    /* QueryAdapterInfo is a metadata path. It must not map or byte-scan the
     * live primary: that used to read about 24.8 MB per query while holding
     * DeviceLock and remapped noncached scanout PFNs as write-combined. Apart
     * from stalling submit/completion, that conflicting ARM64 alias was not a
     * safe observation. Preserve the cheap latched identity and make the
     * removed content capture explicit in its status. */
    Diagnostics->scanout_sample_status = (int32_t)STATUS_NOT_SUPPORTED;
    Diagnostics->scanout_sample_pages = 0u;
    Diagnostics->scanout_sample_nonzero_pages = 0u;
    Diagnostics->scanout_sample_byte_or = 0u;
    adopted = InterlockedCompareExchange(
        &Adapter->DiagScanoutSampleAdopted, 0, 0);
    generation = InterlockedCompareExchange(
        &Adapter->DiagScanoutSampleGeneration, 0, 0);
    Diagnostics->scanout_sample_adopted = adopted != 0 ? 1u : 0u;
    Diagnostics->scanout_sample_generation = (uint32_t)generation;
    Diagnostics->scanout_first_nonzero_page = 0u;
    Diagnostics->scanout_last_nonzero_page = 0u;
    Diagnostics->scanout_longest_run_pages = 0u;
    Diagnostics->scanout_accum_byte_or = 0u;
    Diagnostics->scanout_accum_nonzero_pages = 0u;
    Diagnostics->scanout_accum_pages = 0u;
    Diagnostics->scanout_accum_generations = 0u;
    Diagnostics->scanout_base_low = 0u;
    Diagnostics->scanout_base_high = 0u;
    Diagnostics->scanout_base_pages = 0u;
    Diagnostics->scanout_base_contiguous = 0u;
}
#endif /* AGXW_ENABLE_SCANOUT_ADOPTION */
