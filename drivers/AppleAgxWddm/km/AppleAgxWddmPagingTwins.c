/* SPDX-License-Identifier: MIT */
#include "AppleAgxWddmPagingInternal.h"

static NTSTATUS AgxwAllocatePageTableTwinSlab(
    PAGXW_PAGE_TABLE_TWIN_SLAB Slab, ULONG FirstTwinIndex,
    ULONG TwinCount, PAGXW_PAGE_TABLE_TWIN_RECORD Records)
{
    PHYSICAL_ADDRESS lowest;
    PHYSICAL_ADDRESS highest;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS raw_physical;
    PHYSICAL_ADDRESS aligned_physical;
    SIZE_T twin_bytes;
    SIZE_T allocation_size;
    SIZE_T alignment_offset;
    PVOID raw;
    PUCHAR aligned;
    ULONG index;

    if (Slab == NULL || Records == NULL || TwinCount == 0u ||
        TwinCount > AGXW_PAGE_TABLE_TWINS_PER_SLAB ||
        FirstTwinIndex >= AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY ||
        TwinCount > AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY - FirstTwinIndex)
        return STATUS_INVALID_PARAMETER;
    twin_bytes = (SIZE_T)TwinCount * (SIZE_T)AGXW_PAGE_SIZE;
    if (twin_bytes / (SIZE_T)AGXW_PAGE_SIZE != (SIZE_T)TwinCount ||
        twin_bytes > MAXSIZE_T - ((SIZE_T)AGXW_PAGE_SIZE - PAGE_SIZE))
        return STATUS_INTEGER_OVERFLOW;
    /* Windows guarantees a page-aligned contiguous allocation.  Reserve the
     * maximum additional 12 KiB needed to align that physical run to the
     * AGX native 16-KiB page boundary, then carve fixed-size twins from it. */
    allocation_size = twin_bytes + ((SIZE_T)AGXW_PAGE_SIZE - PAGE_SIZE);
    lowest.QuadPart = (LONGLONG)PAGE_SIZE;
    highest.QuadPart =
        (LONGLONG)(AGXW_PHYSICAL_ADDRESS_LIMIT - UINT64_C(1));
    boundary.QuadPart = 0;
    raw = MmAllocateContiguousMemorySpecifyCache(
        allocation_size, lowest, highest, boundary, MmCached);
    if (raw == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    raw_physical = MmGetPhysicalAddress(raw);
    if (raw_physical.QuadPart <= 0) {
        MmFreeContiguousMemory(raw);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    alignment_offset =
        ((SIZE_T)AGXW_PAGE_SIZE -
         ((SIZE_T)raw_physical.QuadPart &
          ((SIZE_T)AGXW_PAGE_SIZE - 1u))) &
        ((SIZE_T)AGXW_PAGE_SIZE - 1u);
    if (alignment_offset > allocation_size ||
        twin_bytes > allocation_size - alignment_offset) {
        MmFreeContiguousMemory(raw);
        return STATUS_INTEGER_OVERFLOW;
    }
    aligned = (PUCHAR)raw + alignment_offset;
    aligned_physical.QuadPart =
        raw_physical.QuadPart + (LONGLONG)alignment_offset;
    if (((uint64_t)aligned_physical.QuadPart &
         (AGXW_PAGE_SIZE - 1u)) != 0u ||
        (uint64_t)aligned_physical.QuadPart >=
            AGXW_PHYSICAL_ADDRESS_LIMIT ||
        twin_bytes > AGXW_PHYSICAL_ADDRESS_LIMIT -
                         (uint64_t)aligned_physical.QuadPart) {
        MmFreeContiguousMemory(raw);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    RtlZeroMemory(aligned, twin_bytes);
    AgxwCleanDcachePoc(aligned, twin_bytes);
    KeMemoryBarrier();
    Slab->AllocationCpuAddress = raw;
    Slab->AllocationSize = allocation_size;
    Slab->AlignedCpuAddress = aligned;
    Slab->AlignedPhysicalAddress = aligned_physical;
    Slab->FirstTwinIndex = FirstTwinIndex;
    Slab->TwinCount = TwinCount;
    for (index = 0u; index < TwinCount; index++) {
        PAGXW_PAGE_TABLE_TWIN_RECORD record =
            &Records[FirstTwinIndex + index];

        record->CpuAddress =
            aligned + (SIZE_T)index * (SIZE_T)AGXW_PAGE_SIZE;
        record->PhysicalAddress.QuadPart =
            aligned_physical.QuadPart +
            (LONGLONG)((SIZE_T)index * (SIZE_T)AGXW_PAGE_SIZE);
        record->State = AGXW_PAGE_TABLE_TWIN_FREE;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwAllocatePagingDmaTwin(
    PVOID *HardwareOut, PHYSICAL_ADDRESS *PhysicalOut)
{
    PHYSICAL_ADDRESS lowest;
    PHYSICAL_ADDRESS highest;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS physical;
    PVOID hardware;

    if (HardwareOut != NULL) {
        *HardwareOut = NULL;
    }
    if (PhysicalOut != NULL) {
        RtlZeroMemory(PhysicalOut, sizeof(*PhysicalOut));
    }
    if (HardwareOut == NULL || PhysicalOut == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    lowest.QuadPart = (LONGLONG)AGXW_WDDM_LARGE_PAGE_SIZE;
    highest.QuadPart =
        (LONGLONG)(AGXW_PHYSICAL_ADDRESS_LIMIT - UINT64_C(1));
    boundary.QuadPart = (LONGLONG)AGXW_WDDM_LARGE_PAGE_SIZE;
    hardware = MmAllocateContiguousMemorySpecifyCache(
        (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE, lowest, highest,
        boundary, MmCached);
    if (hardware == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    physical = MmGetPhysicalAddress(hardware);
    if (physical.QuadPart <= 0 ||
        ((uint64_t)physical.QuadPart &
         (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)) != 0u ||
        (uint64_t)physical.QuadPart >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        AGXW_WDDM_LARGE_PAGE_SIZE >
            AGXW_PHYSICAL_ADDRESS_LIMIT -
                (uint64_t)physical.QuadPart) {
        MmFreeContiguousMemory(hardware);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    RtlZeroMemory(hardware, (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE);
    KeMemoryBarrier();
    *HardwareOut = hardware;
    *PhysicalOut = physical;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwFreePagingDmaTwin(
    PVOID *Hardware, PHYSICAL_ADDRESS *PhysicalAddress)
{
    if (Hardware != NULL && *Hardware != NULL) {
        MmFreeContiguousMemory(*Hardware);
        *Hardware = NULL;
    }
    if (PhysicalAddress != NULL) {
        RtlZeroMemory(PhysicalAddress, sizeof(*PhysicalAddress));
    }
}

/* Part 6 (C70, C71): the marks a COPY leaves on a twin (AppleAgxWddm.h).
 * DeviceLock held. */

_Static_assert(sizeof(((AGXW_PAGE_TABLE_SHADOW *)0)->CopyMarks) * 8u ==
                   AGXW_PAGE_SIZE / sizeof(uint64_t),
               "one COPY mark per entry of a 16 KiB table");

static VOID AgxwCopyMarksResetLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin)
{
    if (Twin->CopyMarkCount != 0u && Adapter != NULL)
        (VOID)InterlockedDecrement(&Adapter->PagingCopyMarkedTwins);
    Twin->CopyMarkCount = 0u;
    Twin->CopyMarkBaseVa = 0u;
    RtlZeroMemory(Twin->CopyMarks, sizeof(Twin->CopyMarks));
}

VOID AgxwCopyMarkSetLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Index)
{
    const uint64_t bit = UINT64_C(1) << (Index & 63u);

    if (Index >= AGXW_TWIN_ENTRIES || (Twin->CopyMarks[Index >> 6] & bit) != 0u)
        return;
    Twin->CopyMarks[Index >> 6] |= bit;
    if (Twin->CopyMarkCount++ == 0u)
        (VOID)InterlockedIncrement(&Adapter->PagingCopyMarkedTwins);
}

VOID AgxwCopyMarkClearLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Index)
{
    const uint64_t bit = UINT64_C(1) << (Index & 63u);

    if (Twin->CopyMarkCount == 0u || Index >= AGXW_TWIN_ENTRIES ||
        (Twin->CopyMarks[Index >> 6] & bit) == 0u)
        return;
    Twin->CopyMarks[Index >> 6] &= ~bit;
    if (--Twin->CopyMarkCount == 0u) {
        Twin->CopyMarkBaseVa = 0u;
        (VOID)InterlockedDecrement(&Adapter->PagingCopyMarkedTwins);
    }
}

_Static_assert(sizeof(((AGXW_PAGE_TABLE_SHADOW *)0)->DirectWb.words) * 8u ==
                   AGXW_PAGE_SIZE / sizeof(uint64_t),
               "one DirectWb mark per entry of a 16 KiB table");

VOID AgxwDirectWbMarksResetLocked(PAGXW_PAGE_TABLE_SHADOW Twin)
{
    if (Twin == NULL)
        return;
    agxw_direct_wb_marks_reset(&Twin->DirectWb);
}

VOID AgxwDirectWbMarkSetLocked(PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Index)
{
    if (Twin == NULL)
        return;
    agxw_direct_wb_mark_set(&Twin->DirectWb, (uint32_t)Index);
}

VOID AgxwDirectWbMarkClearLocked(PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Index)
{
    if (Twin == NULL)
        return;
    agxw_direct_wb_mark_clear(&Twin->DirectWb, (uint32_t)Index);
}

static VOID AgxwPageTableShadowDiscardBacking(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Shadow)
{
    PAGXW_PAGE_TABLE_TWIN_RECORD twin;

    if (Shadow == NULL)
        return;
    twin = (PAGXW_PAGE_TABLE_TWIN_RECORD)Shadow->TwinRecord;
    if (twin != NULL) {
        if (twin->CpuAddress != NULL) {
            RtlZeroMemory(twin->CpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
            if (AgxwNeedsUatTableClean(Adapter))
                AgxwCleanDcachePoc(twin->CpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
        }
        if (twin->State != AGXW_PAGE_TABLE_TWIN_FREE && Adapter != NULL)
            (VOID)InterlockedDecrement(
                &Adapter->PageTableTwinReserveInUse);
        twin->OwnerShadow = NULL;
        twin->State = AGXW_PAGE_TABLE_TWIN_FREE;
    }
    /* Part 6: its COPY marks go with it. */
    AgxwCopyMarksResetLocked(Adapter, Shadow);
    AgxwDirectWbMarksResetLocked(Shadow);
    RtlZeroMemory(Shadow, sizeof(*Shadow));
}

/* Rule A (revoke): the 16 KiB frame a valid UAT entry names, and one bit of
 * a twin's frame summary for it. */
uint64_t AgxwUatEntryFrame(uint64_t Entry)
{
    return (Entry & NTASI_AGX_UAT_OFFSET_MASK) >> NTASI_AGX_UAT_PAGE_BITS;
}

uint64_t AgxwFrameBloomBit(uint64_t Frame)
{
    return UINT64_C(1) << ((Frame * UINT64_C(0x9E3779B97F4A7C15)) >> 58);
}

/* The frame summary of a whole twin (2,048 entries), for a twin whose bytes
 * were copied rather than written entry by entry. */
static uint64_t AgxwTwinFrameBloom(const volatile LONG64 *Entries)
{
    uint64_t bloom = 0u;
    ULONG index;

    for (index = 0u; index < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t));
         index++) {
        uint64_t entry = (uint64_t)Entries[index];

        if ((entry & NTASI_AGX_UAT_PTE_VALID) != 0u)
            bloom |= AgxwFrameBloomBit(AgxwUatEntryFrame(entry));
    }
    return bloom;
}

static NTSTATUS AgxwInitializePageTableTransactionState(
    PAGXW_ADAPTER Adapter)
{
    PAGXW_PAGE_TABLE_TWIN_RESERVE reserve;
    PAGXW_PAGE_TABLE_TWIN_RECORD records;
    PAGXW_PAGE_TABLE_TWIN_SLAB slabs;
    ULONG slab_index;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Adapter->PageTableShadows == NULL ||
        Adapter->PageTableTwinReserveRecords != NULL ||
        Adapter->PageTableTransactionStorage != NULL)
        return STATUS_INVALID_PARAMETER;

    reserve = (PAGXW_PAGE_TABLE_TWIN_RESERVE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*reserve),
        AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG);
    if (reserve == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(reserve, sizeof(*reserve));
    records = reserve->Records;
    slabs = reserve->Slabs;
    Adapter->PageTableTwinReserveRecords = records;
    Adapter->PageTableTwinReserveCapacity =
        AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY;
    for (slab_index = 0u;
         slab_index < AGXW_PAGE_TABLE_TWIN_SLAB_COUNT;
         slab_index++) {
        ULONG first =
            slab_index * AGXW_PAGE_TABLE_TWINS_PER_SLAB;
        ULONG remaining =
            Adapter->PageTableTwinReserveCapacity - first;
        ULONG count = remaining < AGXW_PAGE_TABLE_TWINS_PER_SLAB
                          ? remaining
                          : AGXW_PAGE_TABLE_TWINS_PER_SLAB;

        status = AgxwAllocatePageTableTwinSlab(
            &slabs[slab_index], first, count, records);
        if (!NT_SUCCESS(status))
            return status;
    }

    Adapter->PageTableTransactionStorageSize =
        sizeof(AGXW_PAGE_TABLE_TRANSACTION);
    Adapter->PageTableTransactionStorage = ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        Adapter->PageTableTransactionStorageSize,
        AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG);
    if (Adapter->PageTableTransactionStorage == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(
        Adapter->PageTableTransactionStorage,
        Adapter->PageTableTransactionStorageSize);
    Adapter->PageTableShadowGeneration = 0u;
    (VOID)InterlockedExchange(&Adapter->PageTableTwinReserveInUse, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTwinReserveHighWater, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTwinReserveExhaustions, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTransactionInUse, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTransactionFaultAfter, 0);
    (VOID)InterlockedExchange(
        &Adapter->PageTableTransactionPrepareOrdinal, 0);
    return STATUS_SUCCESS;
}

static VOID AgxwDestroyPageTableTransactionState(PAGXW_ADAPTER Adapter)
{
    PAGXW_PAGE_TABLE_TWIN_RESERVE reserve;
    PAGXW_PAGE_TABLE_TWIN_RECORD records;
    PAGXW_PAGE_TABLE_TWIN_SLAB slabs;
    ULONG index;

    if (Adapter == NULL)
        return;
    if (Adapter->PageTableShadows != NULL) {
        for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
            PAGXW_PAGE_TABLE_SHADOW shadow =
                &Adapter->PageTableShadows[index];

            AgxwPageTableShadowDiscardBacking(Adapter, shadow);
        }
    }
    records = (PAGXW_PAGE_TABLE_TWIN_RECORD)
        Adapter->PageTableTwinReserveRecords;
    reserve = (PAGXW_PAGE_TABLE_TWIN_RESERVE)records;
    slabs = reserve != NULL ? reserve->Slabs : NULL;
    for (index = 0u;
         slabs != NULL && index < AGXW_PAGE_TABLE_TWIN_SLAB_COUNT;
         index++) {
        if (slabs[index].AllocationCpuAddress != NULL) {
            RtlZeroMemory(
                slabs[index].AlignedCpuAddress,
                (SIZE_T)slabs[index].TwinCount *
                    (SIZE_T)AGXW_PAGE_SIZE);
            MmFreeContiguousMemory(slabs[index].AllocationCpuAddress);
        }
    }
    if (reserve != NULL) {
        RtlZeroMemory(reserve, sizeof(*reserve));
        ExFreePoolWithTag(
            reserve, AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG);
    }
    if (Adapter->PageTableTransactionStorage != NULL) {
        RtlZeroMemory(
            Adapter->PageTableTransactionStorage,
            Adapter->PageTableTransactionStorageSize);
        ExFreePoolWithTag(
            Adapter->PageTableTransactionStorage,
            AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG);
    }
    Adapter->PageTableTwinReserveRecords = NULL;
    Adapter->PageTableTwinReserveCapacity = 0u;
    Adapter->PageTableTransactionStorage = NULL;
    Adapter->PageTableTransactionStorageSize = 0u;
    Adapter->PageTableShadowGeneration = 0u;
    (VOID)InterlockedExchange(&Adapter->PageTableTwinReserveInUse, 0);
    (VOID)InterlockedExchange(&Adapter->PageTableTransactionInUse, 0);
}

_Use_decl_annotations_
NTSTATUS AgxwInitializePagingState(PAGXW_ADAPTER Adapter)
{
    SIZE_T mapping_bytes;
    SIZE_T aperture_pfn_bytes;
    SIZE_T shadow_bytes;
    SIZE_T lookup_bytes;
    NTSTATUS status;

    if (Adapter == NULL || Adapter->ApertureMappings != NULL ||
        Adapter->AperturePagePfns != NULL ||
        Adapter->PageTableShadows != NULL ||
        Adapter->AllocationShadowLookupBuckets != NULL ||
        Adapter->AllocationFallbackRecords != NULL ||
        Adapter->AllocationLeafTransactionStorage != NULL ||
        Adapter->ApertureSegmentSize < PAGE_SIZE ||
        (Adapter->ApertureSegmentSize & (PAGE_SIZE - 1u)) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    mapping_bytes = (SIZE_T)AGXW_APERTURE_MAPPING_CAPACITY *
                    sizeof(*Adapter->ApertureMappings);
    Adapter->ApertureMappings =
        (PAGXW_APERTURE_MAPPING)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, mapping_bytes, AGXW_APERTURE_POOL_TAG);
    if (Adapter->ApertureMappings == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Adapter->ApertureMappings, mapping_bytes);
    Adapter->ApertureMappingCapacity = AGXW_APERTURE_MAPPING_CAPACITY;
    Adapter->ApertureMappingCount = 0u;
    Adapter->ApertureMappingGeneration = 0u;

    Adapter->AperturePageCount =
        Adapter->ApertureSegmentSize / PAGE_SIZE;
    if (Adapter->AperturePageCount > MAXSIZE_T / sizeof(PFN_NUMBER) ||
        Adapter->AperturePageCount > MAXSIZE_T / sizeof(uint64_t)) {
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        Adapter->AperturePageCount = 0u;
        return STATUS_INTEGER_OVERFLOW;
    }
    aperture_pfn_bytes =
        Adapter->AperturePageCount * sizeof(PFN_NUMBER);
    Adapter->AperturePagePfns = (PPFN_NUMBER)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, aperture_pfn_bytes,
        AGXW_APERTURE_PFN_POOL_TAG);
    if (Adapter->AperturePagePfns == NULL) {
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        Adapter->AperturePageCount = 0u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlFillMemory(
        Adapter->AperturePagePfns, aperture_pfn_bytes, 0xff);

    shadow_bytes = (SIZE_T)AGXW_PAGE_TABLE_SHADOW_CAPACITY *
                   sizeof(*Adapter->PageTableShadows);
    Adapter->PageTableShadows =
        (PAGXW_PAGE_TABLE_SHADOW)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, shadow_bytes,
            AGXW_PAGE_TABLE_SHADOW_POOL_TAG);
    if (Adapter->PageTableShadows == NULL) {
        RtlFillMemory(
            Adapter->AperturePagePfns, aperture_pfn_bytes, 0xff);
        ExFreePoolWithTag(
            Adapter->AperturePagePfns, AGXW_APERTURE_PFN_POOL_TAG);
        Adapter->AperturePagePfns = NULL;
        Adapter->AperturePageCount = 0u;
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Adapter->PageTableShadows, shadow_bytes);
    Adapter->PageTableShadowCapacity = AGXW_PAGE_TABLE_SHADOW_CAPACITY;
    Adapter->PageTableShadowCount = 0u;
    status = AgxwInitializePageTableTransactionState(Adapter);
    if (!NT_SUCCESS(status)) {
        AgxwDestroyPagingState(Adapter);
        return status;
    }
    /* Rule A: the revoke's scratch, so an unmap never allocates. */
    Adapter->ApertureRevokeFrames = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, Adapter->AperturePageCount * sizeof(uint64_t),
        AGXW_APERTURE_PFN_POOL_TAG);
    if (Adapter->ApertureRevokeFrames == NULL) {
        AgxwDestroyPagingState(Adapter);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    lookup_bytes =
        (SIZE_T)AGXW_ALLOCATION_SHADOW_LOOKUP_CAPACITY *
        sizeof(*Adapter->AllocationShadowLookupBuckets);
    Adapter->AllocationShadowLookupBuckets =
        (PAGXW_SHADOW_LOOKUP_ENTRY *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, lookup_bytes,
            AGXW_ALLOCATION_SHADOW_LOOKUP_POOL_TAG);
    if (Adapter->AllocationShadowLookupBuckets == NULL) {
        AgxwDestroyPagingState(Adapter);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(
        Adapter->AllocationShadowLookupBuckets, lookup_bytes);
    Adapter->AllocationShadowLookupCapacity =
        AGXW_ALLOCATION_SHADOW_LOOKUP_CAPACITY;
    Adapter->AllocationShadowLookupCount = 0u;
    Adapter->AllocationShadowLookupGeneration = 0u;
    Adapter->UatMutationGeneration = 1u;
    Adapter->G17PrimaryWriteCache = NULL;
    /* Paging-DMA twins are process-owned. Keep the historical adapter fields
     * zero to preserve the append-only crash ABI without retaining a writable
     * alias shared by unrelated clients. */
    Adapter->PagingDmaTwinCpuAddress = NULL;
    RtlZeroMemory(&Adapter->PagingDmaTwinPhysicalAddress,
                  sizeof(Adapter->PagingDmaTwinPhysicalAddress));
    Adapter->GdiKmdProcess = NULL;
    Adapter->GdiInternalContextCount = 0;
    RtlZeroMemory(Adapter->PagingBufferTracks,
                  sizeof(Adapter->PagingBufferTracks));
    Adapter->PagingBufferTrackClock = 0u;
    KeInitializeEvent(
        &Adapter->AllocationShadowSubmissionEvent,
        SynchronizationEvent, TRUE);
    /* Notification, not synchronization: several submits may be waiting on the
     * same retirement and all of them must wake. The waiter clears it while
     * holding DeviceLock, which is the same lock retirement needs, so a wake
     * cannot be lost between the clear and the wait. */
    KeInitializeEvent(
        &Adapter->PriorEventRetirementEvent, NotificationEvent, FALSE);
    (VOID)InterlockedExchange(
        &Adapter->AllocationShadowSubmissionOwned, 0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwDestroyPagingState(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL) {
        return;
    }
    AgxwFreePagingDmaTwin(
        &Adapter->PagingDmaTwinCpuAddress,
        &Adapter->PagingDmaTwinPhysicalAddress);
    Adapter->GdiKmdProcess = NULL;
    Adapter->GdiInternalContextCount = 0;
    if (Adapter->G17PrimaryWriteCache != NULL) {
        ExFreePoolWithTag(Adapter->G17PrimaryWriteCache, 'wPGA');
        Adapter->G17PrimaryWriteCache = NULL;
    }
    Adapter->UatMutationGeneration = 0u;
    AgxwDestroyAllocationFallbackPool(Adapter);
    if (Adapter->AllocationShadowLookupBuckets != NULL) {
        /* Entries are embedded in live allocation metadata. Normal stop
         * destroys allocations first; bucket storage owns no entry objects. */
        RtlZeroMemory(
            Adapter->AllocationShadowLookupBuckets,
            (SIZE_T)Adapter->AllocationShadowLookupCapacity *
                sizeof(*Adapter->AllocationShadowLookupBuckets));
        ExFreePoolWithTag(
            Adapter->AllocationShadowLookupBuckets,
            AGXW_ALLOCATION_SHADOW_LOOKUP_POOL_TAG);
        Adapter->AllocationShadowLookupBuckets = NULL;
        Adapter->AllocationShadowLookupCapacity = 0u;
        Adapter->AllocationShadowLookupCount = 0u;
        Adapter->AllocationShadowLookupGeneration = 0u;
    }
    if (Adapter->PageTableShadows != NULL) {
        AgxwDestroyPageTableTransactionState(Adapter);
        RtlZeroMemory(
            Adapter->PageTableShadows,
            (SIZE_T)Adapter->PageTableShadowCapacity *
                sizeof(*Adapter->PageTableShadows));
        ExFreePoolWithTag(
            Adapter->PageTableShadows, AGXW_PAGE_TABLE_SHADOW_POOL_TAG);
        Adapter->PageTableShadows = NULL;
        Adapter->PageTableShadowCapacity = 0u;
        Adapter->PageTableShadowCount = 0u;
    }
    if (Adapter->ApertureMappings != NULL) {
        RtlZeroMemory(
            Adapter->ApertureMappings,
            (SIZE_T)Adapter->ApertureMappingCapacity *
                sizeof(*Adapter->ApertureMappings));
        ExFreePoolWithTag(
            Adapter->ApertureMappings, AGXW_APERTURE_POOL_TAG);
        Adapter->ApertureMappings = NULL;
        Adapter->ApertureMappingCapacity = 0u;
        Adapter->ApertureMappingCount = 0u;
    }
    if (Adapter->ApertureRevokeFrames != NULL) {
        ExFreePoolWithTag(
            Adapter->ApertureRevokeFrames, AGXW_APERTURE_PFN_POOL_TAG);
        Adapter->ApertureRevokeFrames = NULL;
    }
    if (Adapter->AperturePagePfns != NULL) {
        RtlFillMemory(
            Adapter->AperturePagePfns,
            Adapter->AperturePageCount * sizeof(PFN_NUMBER), 0xff);
        ExFreePoolWithTag(
            Adapter->AperturePagePfns, AGXW_APERTURE_PFN_POOL_TAG);
        Adapter->AperturePagePfns = NULL;
        Adapter->AperturePageCount = 0u;
    }
    RtlZeroMemory(Adapter->PagingBufferTracks,
                  sizeof(Adapter->PagingBufferTracks));
    Adapter->PagingBufferTrackClock = 0u;
}

static BOOLEAN AgxwApertureRangeValid(
    PAGXW_ADAPTER Adapter, SIZE_T OffsetInPages, SIZE_T NumberOfPages)
{
    SIZE_T aperture_pages;

    if (Adapter == NULL || NumberOfPages == 0u ||
        Adapter->ApertureSegmentSize < PAGE_SIZE) {
        return FALSE;
    }
    aperture_pages = Adapter->ApertureSegmentSize / PAGE_SIZE;
    return OffsetInPages < aperture_pages &&
           NumberOfPages <= aperture_pages - OffsetInPages;
}

static BOOLEAN AgxwApertureRangesOverlap(
    SIZE_T FirstOffset, SIZE_T FirstPages,
    SIZE_T SecondOffset, SIZE_T SecondPages)
{
    return FirstOffset < SecondOffset + SecondPages &&
           SecondOffset < FirstOffset + FirstPages;
}

static BOOLEAN AgxwApertureMdlValid(PMDL Mdl, ULONG MdlOffset,
                                    SIZE_T NumberOfPages)
{
    ULONG byte_count;
    ULONG page_count;
    PPFN_NUMBER pfns;
    SIZE_T index;

    if (Mdl == NULL || NumberOfPages == 0u) {
        return FALSE;
    }
    byte_count = MmGetMdlByteCount(Mdl);
    if (byte_count == 0u) {
        return FALSE;
    }
    page_count = ADDRESS_AND_SIZE_TO_SPAN_PAGES(
        MmGetMdlVirtualAddress(Mdl), byte_count);
    if ((SIZE_T)MdlOffset > (SIZE_T)page_count ||
        NumberOfPages > (SIZE_T)page_count - (SIZE_T)MdlOffset) {
        return FALSE;
    }
    pfns = MmGetMdlPfnArray(Mdl);
    for (index = 0u; index < NumberOfPages; index++) {
        uint64_t pfn = (uint64_t)pfns[(SIZE_T)MdlOffset + index];

        if (pfn >= (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT)) {
            return FALSE;
        }
    }
    return TRUE;
}

/* DeviceLock is held. The PFN snapshot, unlike the callback MDL, remains
 * valid until the matching UNMAP transaction replaces it. */
static BOOLEAN AgxwApertureSnapshotMatchesLocked(
    PAGXW_ADAPTER Adapter, SIZE_T OffsetInPages, SIZE_T NumberOfPages,
    PMDL Mdl, ULONG MdlOffset)
{
    PPFN_NUMBER pfns;
    SIZE_T page;

    if (Adapter == NULL || Adapter->AperturePagePfns == NULL ||
        OffsetInPages > Adapter->AperturePageCount ||
        NumberOfPages > Adapter->AperturePageCount - OffsetInPages ||
        !AgxwApertureMdlValid(Mdl, MdlOffset, NumberOfPages)) {
        return FALSE;
    }
    pfns = MmGetMdlPfnArray(Mdl);
    for (page = 0u; page < NumberOfPages; page++) {
        if (Adapter->AperturePagePfns[OffsetInPages + page] !=
            pfns[(SIZE_T)MdlOffset + page]) {
            return FALSE;
        }
    }
    return TRUE;
}

/* DeviceLock is held and every fallible part of MAP has completed. */
static VOID AgxwApertureSnapshotMapLocked(
    PAGXW_ADAPTER Adapter, SIZE_T OffsetInPages, SIZE_T NumberOfPages,
    PMDL Mdl, ULONG MdlOffset)
{
    PPFN_NUMBER pfns = MmGetMdlPfnArray(Mdl);
    SIZE_T page;

    for (page = 0u; page < NumberOfPages; page++) {
        Adapter->AperturePagePfns[OffsetInPages + page] =
            pfns[(SIZE_T)MdlOffset + page];
    }
    KeMemoryBarrier();
}

/* DeviceLock is held and every fallible part of UNMAP has completed. Dummy
 * translations remain in the interval ledger, but deferred scanout must
 * never treat them as allocation pixels. */
static VOID AgxwApertureSnapshotUnmapLocked(
    PAGXW_ADAPTER Adapter, SIZE_T OffsetInPages, SIZE_T NumberOfPages)
{
    SIZE_T page;

    for (page = 0u; page < NumberOfPages; page++) {
        Adapter->AperturePagePfns[OffsetInPages + page] =
            AGXW_APERTURE_INVALID_PFN;
    }
    KeMemoryBarrier();
}

/* DeviceLock must be held. VidMm writes parent DXGK_PTEs with the system
 * physical address of a child table's canonical CPU alias. That address can
 * be only 4 KiB aligned and its four PFNs need not be contiguous, so AGX must
 * consume the physically contiguous hardware twin instead. The canonical PA
 * is captured while VidMm's CPU alias is valid in the creating UPDATE
 * callback. Never pass a retained alias back to MmGetPhysicalAddress here:
 * VidMm may revoke that VA before a later parent update, and the PA field is
 * the ledger's durable identity. Return FALSE only for corrupt/ambiguous
 * shadow state; a successful NULL result means the address is not a
 * driver-shadowed page table. */
BOOLEAN AgxwFindPageTableShadowByCanonicalPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t CanonicalPhysical,
    HANDLE OwnerProcess, PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    PAGXW_PAGE_TABLE_SHADOW found = NULL;
    PAGXW_PAGE_TABLE_SHADOW unowned = NULL;
    ULONG index;
    ULONG active_seen = 0u;

    if (ShadowOut != NULL) {
        *ShadowOut = NULL;
    }
    if (Adapter == NULL || ShadowOut == NULL || CanonicalPhysical == 0u ||
        (CanonicalPhysical & (PAGE_SIZE - 1u)) != 0u ||
        CanonicalPhysical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        Adapter->PageTableShadows == NULL) {
        return FALSE;
    }

    if (Adapter->PageTableShadowCount >
        Adapter->PageTableShadowCapacity) {
        return FALSE;
    }
    for (index = 0u;
         index < Adapter->PageTableShadowCapacity &&
             active_seen < Adapter->PageTableShadowCount;
         index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        const uint64_t identity = shadow->CanonicalPhysicalAddress;

        if (!shadow->InUse) {
            continue;
        }
        active_seen++;
        if (identity == 0u ||
            (identity & (PAGE_SIZE - 1u)) != 0u ||
            identity >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
            return FALSE;
        }
        if (identity != CanonicalPhysical) {
            continue;
        }
        if (shadow->HardwareCpuAddress == NULL ||
            shadow->HardwarePhysicalAddress.QuadPart <= 0 ||
            ((uint64_t)shadow->HardwarePhysicalAddress.QuadPart &
             (AGXW_PAGE_SIZE - 1u)) != 0u ||
            (uint64_t)shadow->HardwarePhysicalAddress.QuadPart >=
                AGXW_PHYSICAL_ADDRESS_LIMIT) {
            return FALSE;
        }
        if (OwnerProcess != NULL) {
            if (shadow->OwnerProcess == OwnerProcess) {
                if (found != NULL) {
                    return FALSE;
                }
                found = shadow;
            } else if (shadow->OwnerProcess == NULL) {
                if (unowned != NULL) {
                    return FALSE;
                }
                unowned = shadow;
            }
            /* A different process is allowed to retain a distinct hardware
             * twin for the same recycled canonical PFN. */
        } else {
            if (found != NULL) {
                return FALSE;
            }
            found = shadow;
        }
    }
    *ShadowOut = found != NULL ? found : unowned;
    return TRUE;
}

/* The twin reserve's diagnostics (the reserve stays 4,096), DeviceLock
 * held: Owner's count of live twins moves by one, and a new high-water is
 * kept on the process and, when it is the largest, on the adapter with the
 * process's id (written as evidence at 1, 2, 4, ... twins). A twin of no
 * process (VidMm's own tables) and a process DestroyProcess has already
 * unlinked are not counted. */
static VOID AgxwPageTableTwinOwnerNoteLocked(
    PAGXW_ADAPTER Adapter, HANDLE Owner, BOOLEAN Added)
{
    PAGXW_PROCESS process;

    if (Adapter == NULL || Owner == NULL)
        return;
    for (process = Adapter->ProcessList; process != NULL;
         process = process->Next) {
        if ((HANDLE)process == Owner)
            break;
    }
    if (process == NULL || process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != Adapter)
        return;
    if (!Added) {
        if (process->PageTableTwins != 0u)
            process->PageTableTwins--;
        return;
    }
    process->PageTableTwins++;
    if (process->PageTableTwins <= process->PageTableTwinHighWater)
        return;
    process->PageTableTwinHighWater = process->PageTableTwins;
    if ((LONG)process->PageTableTwinHighWater <=
        Adapter->PageTableTwinProcessHighWater)
        return;
    Adapter->PageTableTwinProcessHighWater =
        (LONG)process->PageTableTwinHighWater;
    Adapter->PageTableTwinProcessHighWaterPid =
        (LONG64)(ULONG_PTR)process->OwnerProcessId;
    if ((process->PageTableTwinHighWater &
         (process->PageTableTwinHighWater - 1u)) == 0u)
        (VOID)InterlockedOr(
            &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_TWINS);
}

/* The reserve could not give Owner's request a twin: the last exhaustion's
 * process (id, ordinal, its live twins) on the adapter, journalled, and the
 * evidence part due (flushed at 1, 2, 4, ... exhaustions). DeviceLock held. */
static VOID AgxwPageTableTwinExhaustedLocked(
    PAGXW_ADAPTER Adapter, HANDLE Owner, LONG Count)
{
    PAGXW_PROCESS process = NULL;
    ULONG64 process_id = 0u;
    ULONG twins = 0u;

    if (Owner != NULL) {
        for (process = Adapter->ProcessList; process != NULL;
             process = process->Next) {
            if ((HANDLE)process == Owner)
                break;
        }
    }
    if (process != NULL && process->Magic == AGXW_PROCESS_MAGIC &&
        process->Adapter == Adapter) {
        process_id = (ULONG64)(ULONG_PTR)process->OwnerProcessId;
        twins = process->PageTableTwins;
        Adapter->PageTableTwinExhaustionOrdinal =
            (LONG64)AgxwProcessOrdinalLocked(Adapter, Owner);
    } else {
        Adapter->PageTableTwinExhaustionOrdinal = 0;
    }
    Adapter->PageTableTwinExhaustionPid = (LONG64)process_id;
    (VOID)InterlockedExchange(
        &Adapter->PageTableTwinExhaustionProcessTwins, (LONG)twins);
    (VOID)InterlockedOr(
        &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_TWINS);
    if (Count > 0 && (Count & (Count - 1)) == 0)
        (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    AgxwG17RenderJournalTwinExhausted(
        Adapter, twins,
        (ULONG)InterlockedCompareExchange(
            &Adapter->PageTableTwinReserveInUse, 0, 0),
        process_id);
}

/* DeviceLock must be held. */
static VOID AgxwReleasePageTableShadowLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Shadow)
{
    if (Adapter == NULL || Shadow == NULL || !Shadow->InUse) {
        return;
    }
    if (Adapter->AllocationShadowLookupCount != 0u &&
        Shadow->HardwareCpuAddress != NULL &&
        (!Shadow->LevelRecorded || Shadow->TableLevel == 0u)) {
        const volatile LONG64 *entries =
            (const volatile LONG64 *)Shadow->HardwareCpuAddress;
        PVOID deferred_shadows = NULL;
        ULONG e;

        for (e = 0u; e < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); e++) {
            uint64_t val = (uint64_t)entries[e];

            if ((val & NTASI_AGX_UAT_PTE_VALID) != 0u)
                AgxwShadowUatLeafRefDecDeferredLocked(
                    Adapter, Shadow->OwnerProcess, val, &deferred_shadows);
        }
        if (deferred_shadows != NULL) {
            if (AgxwUsesAgx3Backend(Adapter)) {
                if (!AgxwPagingGpuDeadLocked(Adapter))
                    AgxwG17RenderNoteFlushTlb(Adapter);
            } else if (Adapter->UserUat.ops.tlbi_asid != NULL) {
                for (ULONG asid = 0u; asid < AGXW_VM_MAX_USER_CONTEXTS; asid++)
                    Adapter->UserUat.ops.tlbi_asid(
                        Adapter->UserUat.ops.context, asid + 1u);
            }
            AgxwShadowReleaseDeferredListLocked(Adapter, deferred_shadows, FALSE, TRUE);
        }
    }
    AgxwPageTableTwinOwnerNoteLocked(Adapter, Shadow->OwnerProcess, FALSE);
    AgxwPageTableShadowDiscardBacking(Adapter, Shadow);
    if (Adapter->PageTableShadowCount != 0u) {
        Adapter->PageTableShadowCount--;
    }
}

/* DeviceLock must be held. A KMD process object can outlive its last device
 * and the VidMm page-table allocations that device used. If VidMm recycles a
 * canonical PFN for a different process before DestroyProcess, the old
 * unbound hardware twin is stale. Reclaim it only after proving that neither
 * a device, VM slot nor published UAT root can still reach it. */
static BOOLEAN AgxwPageTableTransactionAppendReclaimLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    PAGXW_PAGE_TABLE_SHADOW Shadow)
{
    ULONG index;

    if (Transaction == NULL || Shadow == NULL)
        return FALSE;
    for (index = 0u; index < Transaction->ReclaimCount; index++) {
        if (Transaction->Reclaim[index] == Shadow)
            return TRUE;
    }
    if (Transaction->ReclaimCount >=
        AGXW_PAGE_TABLE_SHADOW_CAPACITY)
        return FALSE;
    Transaction->Reclaim[Transaction->ReclaimCount++] = Shadow;
    return TRUE;
}

/* Validate every stale canonical-PFN owner without changing the live ledger.
 * Reclaimable objects are transferred only by the final no-fail commit. */
static BOOLEAN AgxwPageTableTransactionPreflightOwnerLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, HANDLE RequestedOwner)
{
    PAGXW_ADAPTER Adapter;
    ULONG index;
    ULONG active_remaining;

    if (Transaction == NULL || Transaction->Adapter == NULL ||
        RequestedOwner == NULL)
        return TRUE;
    Adapter = Transaction->Adapter;
    if (
        Adapter->PageTableShadows == NULL) {
        return TRUE;
    }
    if (Adapter->PageTableShadowCount >
        Adapter->PageTableShadowCapacity) {
        return FALSE;
    }
    active_remaining = Adapter->PageTableShadowCount;
    for (index = 0u;
         index < Adapter->PageTableShadowCapacity &&
             active_remaining != 0u;
         index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        PAGXW_PROCESS owner = NULL;
        PAGXW_PROCESS process;
        uint32_t device_references = 0u;
        uint32_t vm_references = 0u;
        uint32_t vm_index;
        int action;

        if (!shadow->InUse) {
            continue;
        }
        active_remaining--;
        if (shadow->CanonicalPhysicalAddress != CanonicalPhysical ||
            shadow->OwnerProcess == NULL ||
            shadow->OwnerProcess == RequestedOwner) {
            continue;
        }

        for (process = Adapter->ProcessList; process != NULL;
             process = process->Next) {
            if ((HANDLE)process == shadow->OwnerProcess) {
                owner = process;
                break;
            }
        }
        if (owner != NULL) {
            if (owner->Magic != AGXW_PROCESS_MAGIC ||
                owner->Adapter != Adapter) {
                return FALSE;
            }
            device_references = owner->DeviceReferences;
        }
        /* Rule B: a root twin is released only at its owner's
         * DestroyProcess, never reclaimed for another process: both keep
         * their own twin. */
        if (shadow->RootOwner != NULL ||
            (owner != NULL &&
             owner->RootPhysicalAddress ==
                 (uint64_t)shadow->HardwarePhysicalAddress.QuadPart)) {
            continue;
        }
        for (vm_index = 0u; vm_index < AGXW_VM_MAX_USER_CONTEXTS;
             vm_index++) {
            const struct agxw_vm_slot *slot =
                &Adapter->VmTable.slots[vm_index];
            const struct agxw_uat_context *context =
                &Adapter->UserUat.contexts[vm_index];

            if (slot->state != AGXW_VM_SLOT_FREE &&
                slot->description.process_cookie ==
                    (uint64_t)(ULONG_PTR)shadow->OwnerProcess) {
                vm_references++;
            }
            if (context->state != AGXW_UAT_CONTEXT_FREE &&
                context->root.physical_address ==
                    (uint64_t)shadow->HardwarePhysicalAddress.QuadPart) {
                vm_references++;
            }
        }
        action = agxw_page_table_shadow_owner_action(
            (uint64_t)(ULONG_PTR)shadow->OwnerProcess,
            (uint64_t)(ULONG_PTR)RequestedOwner,
            shadow->BackingBound ? 1u : 0u,
            device_references, vm_references);
        if (action == AGXW_SHADOW_OWNER_REFUSE) {
            return FALSE;
        }
        if (action == AGXW_SHADOW_OWNER_RECLAIM) {
            if (!AgxwPageTableTransactionAppendReclaimLocked(
                    Transaction, shadow))
                return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN AgxwFindPageTableApertureBackingLocked(
    PAGXW_ADAPTER Adapter, uint64_t CanonicalPhysical,
    SIZE_T *AperturePage, uint64_t *Generation)
{
    BOOLEAN found = FALSE;
    ULONG mapping_index;

    if (AperturePage != NULL)
        *AperturePage = 0u;
    if (Generation != NULL)
        *Generation = 0u;
    if (Adapter == NULL || AperturePage == NULL || Generation == NULL ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL)
        return FALSE;
    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCount;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        SIZE_T relative;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->Allocation != NULL || mapping->Generation == 0u ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        for (relative = 0u;
             relative + AGXW_PAGES_PER_UAT_PAGE <=
                 mapping->NumberOfPages;
             relative++) {
            SIZE_T page = mapping->OffsetInPages + relative;

            if (((uint64_t)Adapter->AperturePagePfns[page] <<
                 PAGE_SHIFT) != CanonicalPhysical)
                continue;
            if (found)
                return FALSE;
            *AperturePage = page;
            *Generation = mapping->Generation;
            found = TRUE;
        }
    }
    return found;
}

/* DeviceLock must be held. MAP_APERTURE_SEGMENT can legally follow the first
 * CPU_VIRTUAL UPDATE_PAGE_TABLE. Bind every provisional shadow whose CPU pages
 * now resolve through the published MDL. Once bound, upper-table descriptors,
 * SetRootPageTable and exact unmap all use the stable MDL identity. */
static VOID AgxwBindProvisionalPageTableShadowsLocked(
    PAGXW_ADAPTER Adapter)
{
    ULONG index;

    if (Adapter == NULL || Adapter->PageTableShadows == NULL) {
        return;
    }
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        SIZE_T aperture_page;
        uint64_t generation;

        if (!shadow->InUse || shadow->BackingBound) {
            continue;
        }
        if (!AgxwFindPageTableApertureBackingLocked(
                Adapter, shadow->CanonicalPhysicalAddress,
                &aperture_page, &generation)) {
            continue;
        }
        shadow->BackingAperturePage = aperture_page;
        shadow->BackingGeneration = generation;
        shadow->LastBackingAperturePage = aperture_page;
        shadow->LastBackingGeneration = generation;
        shadow->BackingBound = TRUE;
        Adapter->PageTableShadowGeneration++;
        if (Adapter->PageTableShadowGeneration == 0u)
            Adapter->PageTableShadowGeneration++;
        shadow->Generation = Adapter->PageTableShadowGeneration;
    }
}

NTSTATUS AgxwPageTableTransactionBeginLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_PAGE_TABLE_TRANSACTION *TransactionOut)
{
    PAGXW_PAGE_TABLE_TRANSACTION transaction;

    if (TransactionOut != NULL)
        *TransactionOut = NULL;
    if (Adapter == NULL || TransactionOut == NULL ||
        Adapter->PageTableTransactionStorage == NULL ||
        Adapter->PageTableTransactionStorageSize <
            sizeof(AGXW_PAGE_TABLE_TRANSACTION) ||
        InterlockedCompareExchange(
            &Adapter->PageTableTransactionInUse, 1, 0) != 0)
        return STATUS_INVALID_DEVICE_STATE;
    transaction = (PAGXW_PAGE_TABLE_TRANSACTION)
        Adapter->PageTableTransactionStorage;
    /* Header only. The release path scrubs the used prefix, so the arrays are
     * already clean up to the counts, and an entry above the counts can never
     * be read. */
    transaction->ShadowCount = 0u;
    transaction->ReclaimCount = 0u;
    transaction->CopySpentCount = 0u;
    transaction->CopyInvalidated = 0u;
    transaction->LeafInitialUnit = 0u;
    transaction->ContinuedLeafInitial = FALSE;
    transaction->LeafBaseKnown = FALSE;
    transaction->LeafBaseVa = 0u;
    transaction->ChangedValid = 0u;
    transaction->ChangedOwner = NULL;
    transaction->Adapter = Adapter;
    (VOID)InterlockedExchange(
        &Adapter->PageTableTransactionPrepareOrdinal, 0);
    *TransactionOut = transaction;
    return STATUS_SUCCESS;
}

static PAGXW_PAGE_TABLE_TWIN_RECORD AgxwPageTableTwinReserveLocked(
    PAGXW_ADAPTER Adapter, HANDLE OwnerProcess)
{
    PAGXW_PAGE_TABLE_TWIN_RECORD records =
        (PAGXW_PAGE_TABLE_TWIN_RECORD)
            Adapter->PageTableTwinReserveRecords;
    ULONG index;

    for (index = 0u;
         records != NULL && index < Adapter->PageTableTwinReserveCapacity;
         index++) {
        LONG in_use;
        LONG high_water;

        if (records[index].State != AGXW_PAGE_TABLE_TWIN_FREE)
            continue;
        records[index].State = AGXW_PAGE_TABLE_TWIN_PREPARED;
        in_use = InterlockedIncrement(
            &Adapter->PageTableTwinReserveInUse);
        high_water = InterlockedCompareExchange(
            &Adapter->PageTableTwinReserveHighWater, 0, 0);
        while (in_use > high_water &&
               InterlockedCompareExchange(
                   &Adapter->PageTableTwinReserveHighWater,
                   in_use, high_water) != high_water) {
            high_water = InterlockedCompareExchange(
                &Adapter->PageTableTwinReserveHighWater, 0, 0);
        }
        return &records[index];
    }
    AgxwPageTableTwinExhaustedLocked(
        Adapter, OwnerProcess,
        InterlockedIncrement(&Adapter->PageTableTwinReserveExhaustions));
    return NULL;
}

static BOOLEAN AgxwPageTableTransactionFaultInjected(
    PAGXW_ADAPTER Adapter)
{
    LONG ordinal = InterlockedIncrement(
        &Adapter->PageTableTransactionPrepareOrdinal);
    LONG fail_after = InterlockedCompareExchange(
        &Adapter->PageTableTransactionFaultAfter, 0, 0);

    return agxw_page_table_transaction_fault_hit(
               (uint32_t)fail_after, (uint32_t)ordinal) != 0
               ? TRUE
               : FALSE;
}

static PAGXW_PAGE_TABLE_TRANSACTION_SHADOW
AgxwPageTableTransactionFindPrepared(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, HANDLE OwnerProcess)
{
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW unowned = NULL;
    ULONG index;

    for (index = 0u; index < Transaction->ShadowCount; index++) {
        PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan =
            &Transaction->Shadow[index];

        if (plan->CanonicalPhysicalAddress != CanonicalPhysical)
            continue;
        if (OwnerProcess == NULL || plan->OwnerProcess == OwnerProcess)
            return plan;
        if (plan->OwnerProcess == NULL) {
            if (unowned != NULL)
                return NULL;
            unowned = plan;
        }
    }
    return unowned;
}

BOOLEAN AgxwPageTableShadowLiveValid(
    PAGXW_PAGE_TABLE_SHADOW Shadow)
{
    PAGXW_PAGE_TABLE_TWIN_RECORD twin;

    if (Shadow == NULL || !Shadow->InUse || Shadow->Prepared ||
        Shadow->HardwareCpuAddress == NULL ||
        Shadow->HardwarePhysicalAddress.QuadPart <= 0 ||
        ((uint64_t)Shadow->HardwarePhysicalAddress.QuadPart &
         (AGXW_PAGE_SIZE - 1u)) != 0u)
        return FALSE;
    twin = (PAGXW_PAGE_TABLE_TWIN_RECORD)Shadow->TwinRecord;
    return twin != NULL && twin->State == AGXW_PAGE_TABLE_TWIN_LIVE &&
           twin->CpuAddress == Shadow->HardwareCpuAddress &&
           twin->PhysicalAddress.QuadPart ==
               Shadow->HardwarePhysicalAddress.QuadPart;
}


LONG AgxwTwinBuildFrameIndex(
    const uint64_t *Frames, ULONG Count, uint64_t Frame)
{
    ULONG low = 0u;
    ULONG high = Count;

    while (low < high) {
        ULONG mid = low + (high - low) / 2u;
        uint64_t value = Frames[mid] & AGXW_TWIN_BUILD_FRAME_MASK;

        if (value == Frame)
            return (LONG)mid;
        if (value < Frame)
            low = mid + 1u;
        else
            high = mid;
    }
    return -1;
}

/* Which of the sorted, unique 16 KiB frames Frames[0, Count) the aperture
 * backs now: for every 4 KiB page of a live entry (the PFN snapshot), the
 * part bit of its frame, and the revoking bit when the page is in the range
 * an unmap is revoking from the display. A frame is backed when all four
 * part bits are set and the revoking bit is not. The rule the A13 builder
 * and the aperture VIRTUAL_TRANSFER and VIRTUAL_FILL share. DeviceLock held. */
VOID AgxwApertureFramesMarkLocked(
    PAGXW_ADAPTER Adapter, uint64_t *Frames, ULONG Count)
{
    ULONG index;

    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];
        SIZE_T page;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        for (page = mapping->OffsetInPages;
             page < mapping->OffsetInPages + mapping->NumberOfPages; page++) {
            PFN_NUMBER pfn = Adapter->AperturePagePfns[page];
            LONG at;

            if (pfn == AGXW_APERTURE_INVALID_PFN)
                continue;
            at = AgxwTwinBuildFrameIndex(
                Frames, Count,
                ((uint64_t)pfn << PAGE_SHIFT) >> NTASI_AGX_UAT_PAGE_BITS);
            if (at < 0)
                continue;
            Frames[at] |= UINT64_C(1) << (60u + (uint32_t)(pfn & 3u));
            if (InterlockedCompareExchange(&Adapter->DisplayRevokeActive, 0, 0) != 0 &&
                page >= Adapter->DisplayRevokeFirstPage &&
                page - Adapter->DisplayRevokeFirstPage < Adapter->DisplayRevokePages)
                Frames[at] |= AGXW_TWIN_BUILD_REVOKING;
        }
    }
}

/* Boot 2 (item 1, a16; the independent review's C2; the delta reader's
 * widening at 7945373e): the resolver's owner bits, set by
 * AgxwApertureFramesMarkOwnerLocked. The VIRTUAL op gives bits 52-56 other
 * meanings (AGXW_TWIN_BUILD_OWNED_PARTS, _OTHER_ALLOCATION); the two never
 * share the scratch, both run under DeviceLock. */
#define AGXW_TWIN_BUILD_OWNER_PARTS (UINT64_C(0xf) << 52)
#define AGXW_TWIN_BUILD_OWNER_CONFLICT (UINT64_C(1) << 56)
/* Boot 2 (C2; C2 round 3): at levels 1-2, why a frame that is a twin is
 * refused as a table frame (AGXW_TABLE_REFUSE_*, bits 52-54; counted when an
 * entry names it). */
#define AGXW_TWIN_BUILD_REASON_SHIFT 52u
#define AGXW_TWIN_BUILD_REASON_MASK (UINT64_C(7) << AGXW_TWIN_BUILD_REASON_SHIFT)
/* An allocationless entry's owner key: its MAP generation, tagged. */
#define AGXW_TWIN_OWNER_KEY_ALLOCATIONLESS (UINT64_C(1) << 63)

static HANDLE AgxwMappingLiveOwnerLocked(PAGXW_ADAPTER Adapter, const AGXW_APERTURE_MAPPING *Mapping);
static VOID AgxwPagingWalkedChangeLocked(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Kind);

/* Which of the sorted, unique frames Frames[0, Count) one live owner maps
 * now, whole and in order: part k of a frame (its 4 KiB page with PFN & 3 ==
 * k) sets owner bit k when it is mapped by a live ledger entry of a live
 * allocation (its stamp found by value in the live list, and not destroyed
 * and deferred) or of an allocationless MAP, at allocation offset o + k,
 * where (owner, o) is the frame's anchor, set by the first part seen
 * (Anchors[2 at], Anchors[2 at + 1]). A part of a frame mapped by a dead or
 * destroy-pending allocation's entry, or by another owner or at another
 * offset than the anchor, sets the conflict bit. A frame is one owner's,
 * mapped now, when all four owner bits are set and the conflict bit is not.
 * The live list is asked once per ledger entry with a page in the frames
 * (FAILURE-MODES-boot2-paging F5). DeviceLock held. */
static VOID AgxwApertureFramesMarkOwnerLocked(
    PAGXW_ADAPTER Adapter, uint64_t *Frames, ULONG Count, uint64_t *Anchors)
{
    ULONG index;

    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];
        LONG usable = -1;
        uint64_t key = 0u;
        SIZE_T page;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        for (page = mapping->OffsetInPages;
             page < mapping->OffsetInPages + mapping->NumberOfPages; page++) {
            PFN_NUMBER pfn = Adapter->AperturePagePfns[page];
            uint64_t part, offset;
            LONG at;

            if (pfn == AGXW_APERTURE_INVALID_PFN)
                continue;
            at = AgxwTwinBuildFrameIndex(
                Frames, Count,
                ((uint64_t)pfn << PAGE_SHIFT) >> NTASI_AGX_UAT_PAGE_BITS);
            if (at < 0)
                continue;
            if (usable < 0) {
                if (mapping->Allocation == NULL) {
                    key = AGXW_TWIN_OWNER_KEY_ALLOCATIONLESS | mapping->Generation;
                    usable = mapping->Generation != 0u ? 1 : 0;
                } else {
                    HANDLE owner = AgxwMappingLiveOwnerLocked(Adapter, mapping);

                    key = mapping->AllocationStamp;
                    usable = owner != NULL &&
                             !AgxwAllocationDestroyPendingByLookupLocked(
                                 Adapter, owner, mapping->AllocationStamp)
                                 ? 1 : 0;
                }
            }
            part = (uint64_t)pfn & 3u;
            offset = (uint64_t)mapping->AllocationPageOffset +
                     (uint64_t)(page - mapping->OffsetInPages);
            if ((Frames[at] & AGXW_TWIN_BUILD_OWNER_CONFLICT) != 0u)
                continue;
            if (usable == 0 || offset < part) {
                Frames[at] |= AGXW_TWIN_BUILD_OWNER_CONFLICT;
                continue;
            }
            if ((Frames[at] & AGXW_TWIN_BUILD_OWNER_PARTS) == 0u) {
                Anchors[2u * (ULONG)at] = key;
                Anchors[2u * (ULONG)at + 1u] = offset - part;
            } else if (Anchors[2u * (ULONG)at] != key ||
                       Anchors[2u * (ULONG)at + 1u] != offset - part) {
                Frames[at] |= AGXW_TWIN_BUILD_OWNER_CONFLICT;
                continue;
            }
            Frames[at] |= UINT64_C(1) << (52u + (uint32_t)part);
        }
    }
}

/* Boot 2 (item 1): the GPU VA a level-0 UPDATE's table covers, from its own
 * arguments (FirstPteVirtualAddress less StartIndex logical pages, as the
 * COPY marks take it); FALSE when they give none (F2). */
BOOLEAN AgxwLeafUpdateBaseVa(
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update, uint64_t LogicalPageSize, uint64_t *BaseVa)
{
    uint64_t back;

    *BaseVa = 0u;
    if (Update->PageTableLevel != 0u || LogicalPageSize == 0u ||
        (uint64_t)Update->StartIndex > UINT64_MAX / LogicalPageSize)
        return FALSE;
    back = (uint64_t)Update->StartIndex * LogicalPageSize;
    if (back > (uint64_t)Update->FirstPteVirtualAddress)
        return FALSE;
    *BaseVa = (uint64_t)Update->FirstPteVirtualAddress - back;
    return TRUE;
}

/* Boot 2 (item 1): a leaf twin written or built for the table at BaseVa.
 * A second base, or none, makes it mixed: no one's authority (F4). */
VOID AgxwLeafTwinBaseNoteLocked(
    PAGXW_PAGE_TABLE_SHADOW Twin, BOOLEAN Known, uint64_t BaseVa)
{
    if (Twin == NULL)
        return;
    if (!Known) {
        Twin->LeafBaseState = AGXW_LEAF_BASE_MIXED;
    } else if (Twin->LeafBaseState == AGXW_LEAF_BASE_UNKNOWN) {
        Twin->LeafBaseVa = BaseVa;
        Twin->LeafBaseState = AGXW_LEAF_BASE_KNOWN;
    } else if (Twin->LeafBaseState == AGXW_LEAF_BASE_KNOWN && Twin->LeafBaseVa != BaseVa) {
        Twin->LeafBaseState = AGXW_LEAF_BASE_MIXED;
    }
}

/* Boot 2 (item 1): the authority for the leaves of OwnerProcess's table at
 * BaseVa: the live leaf twin of that process (or of no process, for the
 * paging process) last written at that base (the highest Generation, F1),
 * NULL when there is none. Rule A keeps every valid entry of a live twin
 * current: an unmap revokes every entry naming its pages, so an entry the
 * authority still holds names a frame mapped, since the UPDATE that wrote
 * it for this address, by the allocation it was written for, at the offset
 * it was written for. A twin being built is Prepared, not InUse, so it is
 * never its own authority. DeviceLock held. */
static const volatile LONG64 *AgxwLeafTwinAuthorityLocked(
    PAGXW_ADAPTER Adapter, HANDLE OwnerProcess, uint64_t BaseVa)
{
    PAGXW_PAGE_TABLE_SHADOW best = NULL;
    ULONG index;

    for (index = 0u; Adapter->PageTableShadows != NULL && index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (!shadow->InUse || shadow->Prepared || shadow->HardwareCpuAddress == NULL ||
            shadow->OwnerProcess != OwnerProcess || shadow->TableLevel != 0u ||
            shadow->LeafBaseState != AGXW_LEAF_BASE_KNOWN || shadow->LeafBaseVa != BaseVa)
            continue;
        if (best == NULL || shadow->Generation > best->Generation)
            best = shadow;
    }
    return best != NULL ? (const volatile LONG64 *)best->HardwareCpuAddress : NULL;
}

/* Boot 2 (C2 round 3; the coordinator's rule A, FAILURE-MODES-boot2-paging.md
 * section 9): why a table pointer is not admitted. */






/* Rule A: a twin's recorded level, the one its own UPDATEs gave it (TableUnit
 * set) or the one the door that created, claimed, zeroed or re-purposed it
 * recorded (LevelRecorded). FALSE: none is recorded. */
BOOLEAN AgxwTwinLevelLocked(const AGXW_PAGE_TABLE_SHADOW *Twin, UINT *Level)
{
    *Level = Twin->TableLevel;
    return Twin->TableUnit != 0u || Twin->LevelRecorded ? TRUE : FALSE;
}

/* Rule A: Twin is somebody's root: recorded as one (RootOwner), or named by
 * a live process's root record. DeviceLock held. */
BOOLEAN AgxwTwinIsRootLocked(PAGXW_ADAPTER Adapter, const AGXW_PAGE_TABLE_SHADOW *Twin)
{
    PAGXW_PROCESS process;

    if (Twin->RootOwner != NULL)
        return TRUE;
    for (process = Adapter->ProcessList; process != NULL; process = process->Next) {
        if (process->RootPhysicalAddress != 0u &&
            process->RootPhysicalAddress == (uint64_t)Twin->HardwarePhysicalAddress.QuadPart)
            return TRUE;
    }
    return FALSE;
}

/* Boot 2 (C2 round 3): the one admission of a table pointer, on every door
 * (rule A). A valid entry at level Level (1 or 2) of a twin owned by Process
 * may name Child only if Child's owner is Process, Child's recorded level is
 * Level - 1, and Child is nobody's root. A twin with no owner or no recorded
 * level qualifies only when this same transaction created it or claimed it
 * empty for Process at that level (CreatedOrClaimedHere, given only by the
 * segment-0 door D1). For the paging process (Process NULL) the admission is
 * rule E's: any twin not recorded as a process's root; D1 adds one thing for
 * it, a child whose recorded level does not match is re-purposed (un-named,
 * zeroed, recorded at the level below) rather than adopted. Returns
 * AGXW_TABLE_ADMIT or the reason. DeviceLock held. */
ULONG AgxwTableChildAdmitLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process, UINT Level, const AGXW_PAGE_TABLE_SHADOW *Child,
    BOOLEAN CreatedOrClaimedHere)
{
    UINT recorded;

    if (Process == NULL)
        return Child->RootOwner != NULL ? AGXW_TABLE_REFUSE_ROOT : AGXW_TABLE_ADMIT;
    if (AgxwTwinIsRootLocked(Adapter, Child))
        return AGXW_TABLE_REFUSE_ROOT;
    if (Child->OwnerProcess == NULL)
        return CreatedOrClaimedHere ? AGXW_TABLE_ADMIT : AGXW_TABLE_REFUSE_UNOWNED;
    if (Child->OwnerProcess != Process)
        return AGXW_TABLE_REFUSE_OWNER;
    if (CreatedOrClaimedHere)
        return AGXW_TABLE_ADMIT;
    if (Level == 0u || !AgxwTwinLevelLocked(Child, &recorded) || recorded + 1u != Level)
        return AGXW_TABLE_REFUSE_LEVEL;
    return AGXW_TABLE_ADMIT;
}

/* Rule C's census: a table pointer refused, by reason (AgxwP8UnownedTwinRefused
 * first, then another owner, a wrong level, a root). DeviceLock held. */
VOID AgxwTableRefusalNoteLocked(PAGXW_ADAPTER Adapter, ULONG Reason)
{
    switch (Reason) {
    case AGXW_TABLE_REFUSE_UNOWNED:
        (VOID)InterlockedIncrement(&Adapter->PagingUnownedTwinRefused);
        break;
    case AGXW_TABLE_REFUSE_OWNER:
        (VOID)InterlockedIncrement(&Adapter->PagingTableRefusedOwner);
        break;
    case AGXW_TABLE_REFUSE_LEVEL:
        (VOID)InterlockedIncrement(&Adapter->PagingTableRefusedLevel);
        break;
    case AGXW_TABLE_REFUSE_ROOT:
        (VOID)InterlockedIncrement(&Adapter->PagingTableRefusedRoot);
        break;
    default:
        return;
    }
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_CENSUS);
}

/* The doors' census by form (segment 0 created or found, aperture found),
 * written with the census at most once a second. DeviceLock held. */
VOID AgxwTableDoorNoteLocked(volatile LONG *Counter, PAGXW_ADAPTER Adapter)
{
    (VOID)InterlockedIncrement(Counter);
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_CENSUS);
}

/* A13 (the coordinator's fix direction, 2026-11-21): the one construction
 * path for the contents of a twin built from VidMm's page (a table seen
 * first by a non-initial UPDATE, a table VidMm restored at another page, a
 * recycled page). Nothing is copied as is: VidMm's entries are read once
 * into the twin, which is not reachable yet, and each valid one is kept only
 * if the UPDATE path could give it to this twin now.
 *   - A leaf (level 0) names a 16 KiB frame. It is kept when all four of the
 *     frame's 4 KiB pages are mapped in the aperture now (the PFN snapshot of
 *     a live entry) and none is in the range an unmap is revoking from the
 *     display, and (boot 2, item 1) all four are one live owner's, in order
 *     (AgxwApertureFramesMarkOwnerLocked: a live, not destroy-pending
 *     allocation's entries at consecutive offsets, or one allocationless
 *     MAP's), and, for a twin built from VidMm's page, the authority for the
 *     table's address (AgxwLeafTwinAuthorityLocked: our twin last written at
 *     that GPU VA, which rule A keeps current) holds exactly the same entry
 *     at the same index. So the frame is mapped now, for the allocation and
 *     address the entry stands for. A build with no authority keeps no
 *     aperture leaf. Or the leaf names this process's paging DMA twin; or, on
 *     the non-G17 adapter, the local memory segment (the segment rule A does
 *     not cover, which the UPDATE path resolves there).
 *   - A table pointer (levels 1-2) is kept when the one admission
 *     (AgxwTableChildAdmitLocked, rule A; boot 2, C2 round 3) admits the
 *     live twin it names: for a process, its own twin only, recorded at the
 *     level below, nobody's root; each refusal counted by reason (an unowned
 *     twin PagingUnownedTwinRefused, another owner, a wrong level, a root).
 *     For the paging process (no process), any live twin that is not a
 *     process's root, so an unowned twin or a process's non-root twin (rule
 *     E). That is harmless to what the GPU reaches: the GPU never walks the
 *     paging process's tree. One exception is not about the GPU's reach: a
 *     client's twin the paging process names (admitted here, or mapped as
 *     data by its initial-table leaf) that the client then re-purposes at
 *     another level, or claims, is un-named from the paging process's tree
 *     with the hole state set (PagingSystemNotEstablished), which arms COPY's
 *     GPU off (rule B, condition (b); the delta reader at df9d4936, N-4).
 *     And no user tree names a system twin, since every door that writes a
 *     table pointer into a process's twin (the rebuild and COPY here, UPDATE
 *     by aperture through the same admission, UPDATE by segment 0, which
 *     claims an unowned twin empty for the process first) takes the
 *     process's own twins only; the root bind and SetRoot take only the
 *     process's own root, and the device-VM mapper names no twin.
 * Everything else is written invalid and counted; the caller marks the
 * process at the commit. VidMm's revoked or freed pages, another process's
 * tables and stale entries of a recycled page therefore never enter a twin.
 * Without the scratch (the adapter not started) nothing is kept. DeviceLock
 * held; the scratch is the revoke's (both run under DeviceLock). */
/* The resolver of the one construction path (A13), on Entries[0, Count) of
 * a table of level Level owned by OwnerProcess: each valid entry is kept
 * only if the UPDATE path could give it now; the rest are written invalid.
 * Its rules are the ones stated above. Used by the builder and by
 * COPY_PAGE_TABLE_ENTRIES (part 4). Boot 2 (item 1): with AuthorityRequired
 * (the builder) a leaf is kept only where Authority, the twin last written
 * for the table's address, holds exactly the same entry at the same index
 * (Authority NULL: no aperture leaf is kept); COPY's entries are its own
 * live twin's, which rule A keeps current, so COPY passes FALSE. Returns
 * the entries written invalid. DeviceLock held. */
ULONG AgxwTwinEntriesResolveLocked(
    PAGXW_ADAPTER Adapter, volatile LONG64 *Twin, ULONG Count, UINT Level,
    HANDLE OwnerProcess, BOOLEAN AuthorityRequired, const volatile LONG64 *Authority)
{
    const ULONG entries = Count;
    const ULONG table_entries = (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t));
    uint64_t *frames = Adapter->ApertureRevokeFrames;
    /* The owner pass's anchors, above the frames in the scratch (F6). */
    uint64_t *anchors = frames != NULL && entries <= table_entries &&
                                Adapter->AperturePageCount >= 3u * (SIZE_T)table_entries
                            ? frames + table_entries
                            : NULL;
    uint64_t dma_twin = 0u;
    BOOLEAN has_dma_twin = FALSE;
    ULONG count = 0u;
    ULONG invalidated = 0u;
    ULONG index;

    for (index = 0u; index < entries; index++) {
        uint64_t value = (uint64_t)Twin[index];

        if ((value & NTASI_AGX_UAT_PTE_VALID) == 0u)
            Twin[index] = 0;
        else if (frames != NULL)
            frames[count++] = AgxwUatEntryFrame(value);
    }
    if (frames != NULL && count != 0u) {
        count = AgxwFramesSortUnique(frames, count);
        if (Level == 0u) {
            AgxwApertureFramesMarkLocked(Adapter, frames, count);
            if (anchors != NULL)
                AgxwApertureFramesMarkOwnerLocked(Adapter, frames, count, anchors);
            has_dma_twin = OwnerProcess != NULL &&
                           AgxwProcessPagingDmaTwinLocked(Adapter, OwnerProcess, &dma_twin) &&
                           dma_twin != 0u;
        } else {
            for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
                PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];
                LONG at;

                ULONG reason;

                if (!shadow->InUse || shadow->HardwarePhysicalAddress.QuadPart <= 0)
                    continue;
                at = AgxwTwinBuildFrameIndex(
                    frames, count,
                    (uint64_t)shadow->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS);
                if (at < 0)
                    continue;
                /* Boot 2 (C2, then C2 round 3, D3 and D4): the one admission
                 * without create or claim. Under a process's directory only
                 * that process's own twins, recorded at the level below and
                 * nobody's root, are table frames; the reason of a refusal
                 * is kept to be counted. The paging process (OwnerProcess
                 * NULL) keeps any twin not recorded as a process's root
                 * (rule E); the GPU never walks the paging process's tree. */
                reason = AgxwTableChildAdmitLocked(Adapter, OwnerProcess, Level, shadow, FALSE);
                if (reason != AGXW_TABLE_ADMIT) {
                    frames[at] |= (uint64_t)reason << AGXW_TWIN_BUILD_REASON_SHIFT;
                    continue;
                }
                frames[at] |= AGXW_TWIN_BUILD_ALL_PARTS;
            }
        }
    }
    for (index = 0u; index < entries; index++) {
        uint64_t value = (uint64_t)Twin[index];
        uint64_t frame;
        LONG at;
        BOOLEAN keep = FALSE;

        if (value == 0u)
            continue;
        frame = AgxwUatEntryFrame(value);
        at = frames != NULL ? AgxwTwinBuildFrameIndex(frames, count, frame) : -1;
        if (at >= 0 && (frames[at] & AGXW_TWIN_BUILD_ALL_PARTS) == AGXW_TWIN_BUILD_ALL_PARTS &&
            (frames[at] & AGXW_TWIN_BUILD_REVOKING) == 0u &&
            (Level != 0u ||
             (anchors != NULL &&
              (frames[at] & AGXW_TWIN_BUILD_OWNER_PARTS) == AGXW_TWIN_BUILD_OWNER_PARTS &&
              (frames[at] & AGXW_TWIN_BUILD_OWNER_CONFLICT) == 0u &&
              (!AuthorityRequired ||
               (Authority != NULL && (uint64_t)Authority[index] == value)))))
            keep = TRUE;
        else if (Level == 0u && has_dma_twin &&
                 (frame << NTASI_AGX_UAT_PAGE_BITS) >= dma_twin &&
                 (frame << NTASI_AGX_UAT_PAGE_BITS) - dma_twin < (uint64_t)AGXW_WDDM_LARGE_PAGE_SIZE)
            keep = TRUE;
        else if (Level == 0u &&
                 (!AgxwUsesAgx3Backend(Adapter) || AgxwG17LocalPoolReady(Adapter)) &&
                 Adapter->BackingPoolPartition.vidmm_local_size != 0u &&
                 (frame << NTASI_AGX_UAT_PAGE_BITS) >= Adapter->BackingPoolPartition.vidmm_local_base &&
                 (frame << NTASI_AGX_UAT_PAGE_BITS) - Adapter->BackingPoolPartition.vidmm_local_base <
                     Adapter->BackingPoolPartition.vidmm_local_size &&
                 (!AgxwUsesAgx3Backend(Adapter) || !AuthorityRequired ||
                  (Authority != NULL && (uint64_t)Authority[index] == value)))
            keep = TRUE;
        if (!keep) {
            /* Boot 2 (C2; C2 round 3, rule C): a pointer to a twin the
             * admission refused is counted by reason. */
            if (Level != 0u && at >= 0)
                AgxwTableRefusalNoteLocked(
                    Adapter, (ULONG)((frames[at] & AGXW_TWIN_BUILD_REASON_MASK) >>
                                     AGXW_TWIN_BUILD_REASON_SHIFT));
            Twin[index] = 0;
            invalidated++;
        }
    }
    return invalidated;
}

static ULONG AgxwPageTableTwinBuildLocked(
    PAGXW_ADAPTER Adapter, volatile LONG64 *Twin,
    const AGXW_PAGE_TABLE_TWIN_SOURCE *Source, HANDLE OwnerProcess)
{
    const ULONG entries = (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t));
    /* Boot 2 (item 1): our twin last written for this table's address. */
    const volatile LONG64 *authority =
        Source->Level == 0u && Source->BaseKnown
            ? AgxwLeafTwinAuthorityLocked(Adapter, OwnerProcess, Source->BaseVa)
            : NULL;
    ULONG index;

    for (index = 0u; index < entries; index++) {
        uint64_t value = (uint64_t)Source->Entries[index];

        Twin[index] = (value & NTASI_AGX_UAT_PTE_VALID) != 0u ? (LONG64)value : 0;
    }
    return AgxwTwinEntriesResolveLocked(Adapter, Twin, entries, Source->Level, OwnerProcess, TRUE,
                                        authority);
}

static NTSTATUS AgxwPageTableTransactionPrepareNewLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, const AGXW_PAGE_TABLE_TWIN_SOURCE *Source,
    HANDLE OwnerProcess, BOOLEAN BackingBound,
    SIZE_T BackingAperturePage, uint64_t BackingGeneration,
    PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    PAGXW_ADAPTER Adapter = Transaction->Adapter;
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan;
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    PAGXW_PAGE_TABLE_TWIN_RECORD twin = NULL;
    ULONG rebuild_invalidated = 0u;
    ULONG index;

    if (Transaction->ShadowCount >=
        AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (AgxwPageTableTransactionFaultInjected(Adapter))
        return STATUS_INSUFFICIENT_RESOURCES;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        if (!Adapter->PageTableShadows[index].InUse &&
            !Adapter->PageTableShadows[index].Prepared) {
            shadow = &Adapter->PageTableShadows[index];
            break;
        }
    }
    if (shadow == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    shadow->Prepared = TRUE;
    /* Part 6: a twin is made with no COPY marks. */
    AgxwCopyMarksResetLocked(Adapter, shadow);
    AgxwDirectWbMarksResetLocked(shadow);
    twin = AgxwPageTableTwinReserveLocked(Adapter, OwnerProcess);
    if (twin == NULL) {
        AgxwPageTableShadowDiscardBacking(Adapter, shadow);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    shadow->TwinRecord = twin;
    twin->OwnerShadow = shadow;
    shadow->HardwareCpuAddress = twin->CpuAddress;
    shadow->HardwarePhysicalAddress = twin->PhysicalAddress;
    /* A13: never a copy. Built from VidMm's page through the resolution
     * (AgxwPageTableTwinBuildLocked), or zeroed. */
    if (Source != NULL && Source->Entries != NULL)
        rebuild_invalidated = AgxwPageTableTwinBuildLocked(
            Adapter, (volatile LONG64 *)twin->CpuAddress, Source, OwnerProcess);
    else
        RtlZeroMemory(twin->CpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
    if (Source != NULL && Source->Entries != NULL &&
        Source->Level == 0u && Source->BaseKnown &&
        Adapter->PageTableShadows != NULL) {
        const volatile LONG64 *rebuilt_entries =
            (const volatile LONG64 *)twin->CpuAddress;
        ULONG cand_idx;

        for (cand_idx = 0u; cand_idx < Adapter->PageTableShadowCapacity;
             cand_idx++) {
            const AGXW_PAGE_TABLE_SHADOW *cand =
                &Adapter->PageTableShadows[cand_idx];
            ULONG w;

            if (cand == shadow || !cand->InUse ||
                cand->DirectWb.count == 0u ||
                cand->OwnerProcess != OwnerProcess ||
                (cand->LevelRecorded && cand->TableLevel != 0u) ||
                cand->LeafBaseState != AGXW_LEAF_BASE_KNOWN ||
                cand->LeafBaseVa != Source->BaseVa)
                continue;
            for (w = 0u; w < AGXW_DIRECT_WB_MARK_WORDS; w++) {
                uint64_t mask = cand->DirectWb.words[w];
                ULONG b;

                if (mask == 0u)
                    continue;
                for (b = 0u; b < 64u && mask != 0u; b++) {
                    if ((mask & (UINT64_C(1) << b)) == 0u)
                        continue;
                    mask &= ~(UINT64_C(1) << b);
                    if ((((uint64_t)rebuilt_entries[(w << 6) | b]) &
                         NTASI_AGX_UAT_PTE_VALID) != 0u) {
                        AgxwDirectWbMarkSetLocked(shadow, (w << 6) | b);
                    }
                }
            }
        }
    }
    if (AgxwNeedsUatTableClean(Adapter))
        AgxwCleanDcachePoc(twin->CpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
    /* Rule A: the twin's frame summary starts from what it now holds. */
    shadow->LeafFrameBloom =
        Source != NULL && Source->Entries != NULL
            ? AgxwTwinFrameBloom((const volatile LONG64 *)twin->CpuAddress)
            : 0u;
    shadow->LeafSummaryValid = TRUE;
    /* Boot 2 (item 1): a twin built for a leaf table's address covers it. */
    if (Source != NULL && Source->Entries != NULL && Source->Level == 0u)
        AgxwLeafTwinBaseNoteLocked(shadow, Source->BaseKnown, Source->BaseVa);
    shadow->CanonicalPhysicalAddress = CanonicalPhysical;
    shadow->OwnerProcess = OwnerProcess;
    shadow->BackingBound = BackingBound;
    shadow->BackingAperturePage = BackingAperturePage;
    shadow->BackingGeneration = BackingGeneration;
    if (BackingBound && BackingGeneration != 0u) {
        shadow->LastBackingAperturePage = BackingAperturePage;
        shadow->LastBackingGeneration = BackingGeneration;
    }
    shadow->Prepared = TRUE;

    plan = &Transaction->Shadow[Transaction->ShadowCount++];
    RtlZeroMemory(plan, sizeof(*plan));
    plan->Shadow = shadow;
    plan->CanonicalPhysicalAddress = CanonicalPhysical;
    plan->BackingAperturePage = BackingAperturePage;
    plan->BackingGeneration = BackingGeneration;
    plan->OwnerProcess = OwnerProcess;
    plan->NewShadow = TRUE;
    plan->BackingBound = BackingBound;
    plan->Rebuilt = Source != NULL && Source->Entries != NULL ? TRUE : FALSE;
    plan->RebuildLevel = Source != NULL ? Source->Level : 0u;
    plan->RebuildInvalidated = rebuild_invalidated;
    *ShadowOut = shadow;
    return STATUS_SUCCESS;
}

/* Part 8 (C1; the independent review's C1, FAILURE-MODES B29-B33): a twin
 * found for a request whose table changed hands is zeroed, and its level
 * set to the request's: an InitialUpdate of a found twin (the table is new
 * to VidMm), a process's claim of an unowned (system) twin, a change of
 * level. Its old entries are never walked again; a GPU walk of a parent
 * that still names it faults. Its COPY marks and frame summary go too. The
 * request then writes what VidMm asked. Counted. DeviceLock held. */
ULONG AgxwTwinZeroForNewUseLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin, LONG Level, volatile LONG *Counter)
{
    volatile LONG64 *entries;
    BOOLEAN track_leaf_shadows;
    ULONG valid = 0u;
    ULONG index;

    if (Twin == NULL || Twin->HardwareCpuAddress == NULL)
        return 0u;
    /* Boot 2 (M3): a twin found for the request may still be reachable; its
     * valid entries removed here are a change, invalidated at its end. */
    track_leaf_shadows =
        (Adapter->AllocationShadowLookupCount != 0u &&
         (!Twin->LevelRecorded || Twin->TableLevel == 0u)) ? TRUE : FALSE;
    entries = (volatile LONG64 *)Twin->HardwareCpuAddress;
    {
        PVOID deferred_shadows = NULL;

        for (index = 0u; index < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); index++) {
            uint64_t entry = (uint64_t)entries[index];

            if ((entry & NTASI_AGX_UAT_PTE_VALID) != 0u) {
                valid++;
                entries[index] = 0;
                if (track_leaf_shadows)
                    AgxwShadowUatLeafRefDecDeferredLocked(
                        Adapter, Twin->OwnerProcess, entry, &deferred_shadows);
            } else if (entry != 0u) {
                entries[index] = 0;
            }
        }
        if (AgxwNeedsUatTableClean(Adapter))
            AgxwCleanDcachePoc(Twin->HardwareCpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
        KeMemoryBarrier();
        if (deferred_shadows != NULL) {
            if (AgxwUsesAgx3Backend(Adapter)) {
                if (!AgxwPagingGpuDeadLocked(Adapter))
                    AgxwG17RenderNoteFlushTlb(Adapter);
            } else if (Adapter->UserUat.ops.tlbi_asid != NULL) {
                for (ULONG asid = 0u; asid < AGXW_VM_MAX_USER_CONTEXTS; asid++)
                    Adapter->UserUat.ops.tlbi_asid(
                        Adapter->UserUat.ops.context, asid + 1u);
            }
            AgxwShadowReleaseDeferredListLocked(Adapter, deferred_shadows, FALSE, TRUE);
        }
    }
    Twin->LeafFrameBloom = 0u;
    Twin->LeafSummaryValid = TRUE;
    Twin->TableLevel = Level >= 0 ? (UCHAR)Level : 0u;
    Twin->TableUnit = 0u;
    Twin->LeafInitialUnit = 0u;
    /* C2 round 4 (N-2): if VidMm moved a process's root elsewhere and is now
     * reusing the old root's page at a non-root level (or a claim), clear its
     * stale RootOwner so the new root can admit it as a child table. */
    if (Twin->RootOwner != NULL && (Level < 0 || Level != 2)) {
        BOOLEAN still_root = FALSE;
        PAGXW_PROCESS proc_entry;

        for (proc_entry = Adapter->ProcessList; proc_entry != NULL; proc_entry = proc_entry->Next) {
            if ((HANDLE)proc_entry == Twin->RootOwner &&
                proc_entry->RootPhysicalAddress == (uint64_t)Twin->HardwarePhysicalAddress.QuadPart) {
                still_root = TRUE;
                break;
            }
        }
        if (!still_root)
            Twin->RootOwner = NULL;
    }
    /* C2 round 3 (rule A): zeroed for a known level, it is recorded; a claim
     * (Level -1) leaves it to the claiming door. */
    Twin->LevelRecorded = Level >= 0 ? TRUE : FALSE;
    /* Boot 2 (item 1, F3): no longer the authority for its old address. */
    Twin->LeafBaseVa = 0u;
    Twin->LeafBaseState = AGXW_LEAF_BASE_UNKNOWN;
    AgxwCopyMarksResetLocked(Adapter, Twin);
    AgxwDirectWbMarksResetLocked(Twin);
    (VOID)InterlockedIncrement(Counter);
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_PART8);
    return valid;
}

/* Rule B's events (boot 2, C2 round 3). */





/* Boot 2 (M4, then C2 round 3: rule B, one un-naming routine for every
 * event). Before a twin changes hands (a claim), changes level, is reclaimed
 * or is released (DestroyProcess), every valid entry of every other live twin
 * that names one of the 16 KiB frames Frames[0, Count) (sorted, unique) is
 * written invalid: directories, roots, and the paging process's leaves (its
 * initial-table leaf names a twin as data). Skipped: Self (a single twin's
 * event), the twins of Releasing (released together), and a leaf twin whose
 * frame summary shares no bit with Bloom; every other twin is scanned whole
 * (2,048 words, a binary search over Frames per valid entry).
 *   - A process's twin that named one is marked (rule B detail 40) and
 *     journalled, once, as M4 marked; at a release that is an anomaly (rule A
 *     forbids it) and counted on its own (PagingReleaseClientNamed).
 *   - The paging process's entries: at a release counted
 *     (PagingReleaseSystemUnnamed) and nothing else (condition (a)); at a
 *     claim or a level change, an anomaly, the conservative setting: the
 *     paging process's hole state (PagingSystemNotEstablished), the one
 *     exit's, since COPY and the VIRTUAL plan read that tree for live
 *     clients' tables (condition (b)); at a reclaim counted, as M4 did.
 *   - Counted by event (PagingReclaimNamesInvalidated, PagingUnnamedClaim,
 *     PagingUnnamedLevel), and the change ended with the invalidate once, with
 *     no process (the owners are marked above; L9).
 * Returns the entries written invalid. No allocation, nothing can fail.
 * DeviceLock held. */
/* C2 round 4 (N-1): TRUE when Target is reachable from OwnerProcess's live
 * RootPhysicalAddress (the root itself, a level-1 directory named by it, or a
 * level-0 table named by one of those level-1 directories). Bounded 3-level
 * walk over live twins; detached stale parents return FALSE. DeviceLock held. */
static BOOLEAN AgxwShadowReachableFromRootLocked(
    PAGXW_ADAPTER Adapter, HANDLE OwnerProcess, PAGXW_PAGE_TABLE_SHADOW Target)
{
    PAGXW_PROCESS owner = NULL;
    PAGXW_PAGE_TABLE_SHADOW root = NULL;
    uint64_t target_frame;
    const volatile LONG64 *root_entries;
    ULONG index;
    ULONG entry;

    if (Adapter == NULL || OwnerProcess == NULL || Target == NULL ||
        Adapter->PageTableShadows == NULL || Target->HardwarePhysicalAddress.QuadPart <= 0)
        return FALSE;
    for (owner = Adapter->ProcessList; owner != NULL; owner = owner->Next) {
        if ((HANDLE)owner == OwnerProcess)
            break;
    }
    if (owner == NULL || owner->RootPhysicalAddress == 0u)
        return FALSE;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW s = &Adapter->PageTableShadows[index];

        if (s->InUse && s->HardwareCpuAddress != NULL &&
            (uint64_t)s->HardwarePhysicalAddress.QuadPart == owner->RootPhysicalAddress) {
            root = s;
            break;
        }
    }
    if (root == NULL)
        return FALSE;
    if (Target == root)
        return TRUE;
    target_frame = (uint64_t)Target->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS;
    root_entries = (const volatile LONG64 *)root->HardwareCpuAddress;
    for (entry = 0u; entry < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); entry++) {
        uint64_t val = (uint64_t)root_entries[entry];
        uint64_t dir_frame;

        if ((val & NTASI_AGX_UAT_PTE_VALID) == 0u)
            continue;
        dir_frame = AgxwUatEntryFrame(val);
        if (dir_frame == target_frame)
            return TRUE;
        if (Target->TableLevel == 0u || !Target->LevelRecorded) {
            for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
                PAGXW_PAGE_TABLE_SHADOW dir = &Adapter->PageTableShadows[index];
                const volatile LONG64 *dir_entries;
                ULONG d;

                if (!dir->InUse || dir->HardwareCpuAddress == NULL ||
                    ((uint64_t)dir->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS) !=
                        dir_frame)
                    continue;
                dir_entries = (const volatile LONG64 *)dir->HardwareCpuAddress;
                for (d = 0u; d < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); d++) {
                    uint64_t dval = (uint64_t)dir_entries[d];

                    if ((dval & NTASI_AGX_UAT_PTE_VALID) != 0u &&
                        AgxwUatEntryFrame(dval) == target_frame)
                        return TRUE;
                }
                break;
            }
        }
    }
    return FALSE;
}

static ULONG AgxwTwinFramesUnnameLocked(
    PAGXW_ADAPTER Adapter, const uint64_t *Frames, ULONG Count, uint64_t Bloom,
    PAGXW_PAGE_TABLE_SHADOW Self, HANDLE Releasing, ULONG Event)
{
    uint64_t low;
    uint64_t high;
    ULONG total = 0u;
    ULONG index;

    if (Count == 0u || Frames == NULL || Adapter->PageTableShadows == NULL)
        return 0u;
    low = Frames[0];
    high = Frames[Count - 1u];
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];
        volatile LONG64 *entries;
        ULONG named = 0u;
        ULONG entry;

        /* The coordinator's ruling on merge 9: the summary is used only for
         * a twin known to be a leaf (level 0 with a leaf unit). Any other twin
         * (a directory, a root, a level never recorded or mixed) is scanned
         * whole. The device-VM mapper's unrecorded stores, leaves and table
         * pointers alike, cannot hide a name: its pages come from an
         * allocator that never frees, and no reserve twin sits inside them
         * (frame disjointness). */
        if (!shadow->InUse || shadow == Self || shadow->HardwareCpuAddress == NULL ||
            (Releasing != NULL && shadow->OwnerProcess == Releasing) ||
            (shadow->LeafSummaryValid && shadow->TableLevel == 0u &&
             (shadow->TableUnit == 1u || shadow->TableUnit == 2u) &&
             (shadow->LeafFrameBloom & Bloom) == 0u))
            continue;
        entries = (volatile LONG64 *)shadow->HardwareCpuAddress;
        {
            PVOID deferred_shadows = NULL;

            for (entry = 0u; entry < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); entry++) {
                uint64_t value = (uint64_t)entries[entry];
                uint64_t frame;

                if ((value & NTASI_AGX_UAT_PTE_VALID) == 0u)
                    continue;
                frame = AgxwUatEntryFrame(value);
                if (frame < low || frame > high || AgxwTwinBuildFrameIndex(Frames, Count, frame) < 0)
                    continue;
                entries[entry] = 0;
                if ((!shadow->LevelRecorded || shadow->TableLevel == 0u) &&
                    Adapter->AllocationShadowLookupCount != 0u)
                    AgxwShadowUatLeafRefDecDeferredLocked(
                        Adapter, shadow->OwnerProcess, value, &deferred_shadows);
                if (shadow->TableLevel == 0u && shadow->LeafBaseState == AGXW_LEAF_BASE_KNOWN)
                    AgxwG17TraceLeafEdit(Adapter, shadow, shadow->LeafBaseVa + entry * (uint64_t)NTASI_AGX_UAT_PAGE_SIZE,
                                         1u, 'T', (UCHAR)Event, NULL, 0u, 0u);
                named++;
            }
            if (named == 0u)
                continue;
            if (AgxwNeedsUatTableClean(Adapter))
                AgxwCleanDcachePoc(shadow->HardwareCpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
            KeMemoryBarrier();
            if (deferred_shadows != NULL) {
                if (AgxwUsesAgx3Backend(Adapter)) {
                    if (!AgxwPagingGpuDeadLocked(Adapter))
                        AgxwG17RenderNoteFlushTlb(Adapter);
                } else if (Adapter->UserUat.ops.tlbi_asid != NULL) {
                    for (ULONG asid = 0u; asid < AGXW_VM_MAX_USER_CONTEXTS; asid++)
                        Adapter->UserUat.ops.tlbi_asid(
                            Adapter->UserUat.ops.context, asid + 1u);
                }
                AgxwShadowReleaseDeferredListLocked(Adapter, deferred_shadows, FALSE, TRUE);
            }
        }
        total += named;
        if (Event == AGXW_UNNAME_RECLAIM)
            (VOID)InterlockedExchangeAdd(&Adapter->PagingReclaimNamesInvalidated, (LONG)named);
        else if (Event == AGXW_UNNAME_CLAIM)
            (VOID)InterlockedExchangeAdd(&Adapter->PagingUnnamedClaim, (LONG)named);
        else if (Event == AGXW_UNNAME_LEVEL)
            (VOID)InterlockedExchangeAdd(&Adapter->PagingUnnamedLevel, (LONG)named);
        if (shadow->OwnerProcess == NULL) {
            if (Event == AGXW_UNNAME_RELEASE)
                (VOID)InterlockedExchangeAdd(&Adapter->PagingReleaseSystemUnnamed, (LONG)named);
            else if (Event == AGXW_UNNAME_CLAIM ||
                     (Event == AGXW_UNNAME_LEVEL && (Self == NULL || Self->OwnerProcess == NULL)))
                /* C2 round 4 (N-4): rule E permits the paging process to name
                 * a client twin; that client changing its own table level is
                 * normal (un-named above without setting hole state). */
                (VOID)InterlockedIncrement(&Adapter->PagingSystemNotEstablished);
            continue;
        }
        if (Event == AGXW_UNNAME_RELEASE)
            (VOID)InterlockedExchangeAdd(&Adapter->PagingReleaseClientNamed, (LONG)named);
        /* C2 round 4 (N-1): a client reusing its own freed table page at
         * another level may still be named in a detached/stale parent twin
         * (zeroed above). Mark the process only if that parent is actually
         * reachable from the process's live root. */
        if (Event == AGXW_UNNAME_LEVEL && Self != NULL &&
            shadow->OwnerProcess == Self->OwnerProcess &&
            !AgxwShadowReachableFromRootLocked(Adapter, shadow->OwnerProcess, shadow))
            continue;
        AgxwG17RenderNoteDroppedLocked(
            Adapter, shadow->OwnerProcess,
            agxw_g17_ddi_drop_where(
                (uint32_t)DXGK_OPERATION_UPDATE_PAGE_TABLE, shadow->TableLevel, 0u,
                AGXW_RULE_B_DETAIL_RECLAIM_NAMED,
                (uint32_t)AgxwProcessNoteDroppedUpdateLocked(
                    Adapter, shadow->OwnerProcess, Frames[0] << NTASI_AGX_UAT_PAGE_BITS,
                    AGXW_RULE_B_DETAIL_RECLAIM_NAMED,
                    (ULONG)DXGK_OPERATION_UPDATE_PAGE_TABLE, shadow->TableLevel, 0u)),
            STATUS_SUCCESS,
            agxw_g17_ddi_drop_detail(Frames[0] << NTASI_AGX_UAT_PAGE_BITS, named, 0u, 0, 0, 0),
            InterlockedIncrement(&Adapter->PagingDroppedUpdates));
    }
    if (total == 0u)
        return 0u;
    AgxwPagingChangeEndLocked(
        Adapter, NULL /* L9: the owners are marked once, above */, AGXW_WALKED_CHANGE_UPDATE, total,
        (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, 0u, Frames[0] << NTASI_AGX_UAT_PAGE_BITS);
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                        AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
    return total;
}

/* Rule B for one twin (a claim, a level change, a reclaim): its frame
 * un-named everywhere else. DeviceLock held. */
ULONG AgxwTwinUnnameLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Event)
{
    uint64_t frame;

    if (Twin == NULL || Twin->HardwarePhysicalAddress.QuadPart <= 0)
        return 0u;
    frame = (uint64_t)Twin->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS;
    return AgxwTwinFramesUnnameLocked(Adapter, &frame, 1u, AgxwFrameBloomBit(frame), Twin, NULL, Event);
}

/* Part 8 (C1(b), H2): the twin of the system process (no process) for a
 * canonical page is the one with no owner; another process's twin for the
 * same page is never adopted. TRUE with *ShadowOut the twin or NULL; FALSE
 * only when two unowned twins name the page (the table cannot be trusted). */
static BOOLEAN AgxwFindSystemTwinByCanonicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t CanonicalPhysical, PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    ULONG index;

    *ShadowOut = NULL;
    for (index = 0u; Adapter->PageTableShadows != NULL && index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (!shadow->InUse || shadow->OwnerProcess != NULL ||
            shadow->CanonicalPhysicalAddress != CanonicalPhysical)
            continue;
        if (*ShadowOut != NULL)
            return FALSE;
        *ShadowOut = shadow;
    }
    return TRUE;
}

NTSTATUS AgxwPageTableTransactionPrepareShadowLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, const AGXW_PAGE_TABLE_TWIN_SOURCE *Source,
    HANDLE OwnerProcess, PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    PAGXW_ADAPTER Adapter = Transaction->Adapter;
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan;
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    SIZE_T backing_aperture_page = 0u;
    uint64_t backing_generation = 0u;
    BOOLEAN has_backing;

    if (ShadowOut != NULL)
        *ShadowOut = NULL;
    if (CanonicalPhysical == 0u ||
        (CanonicalPhysical & (PAGE_SIZE - 1u)) != 0u ||
        CanonicalPhysical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        ShadowOut == NULL)
        return STATUS_INVALID_PARAMETER;

    plan = AgxwPageTableTransactionFindPrepared(
        Transaction, CanonicalPhysical, OwnerProcess);
    if (plan != NULL) {
        if (OwnerProcess != NULL && plan->OwnerProcess == NULL)
            plan->OwnerProcess = OwnerProcess;
        *ShadowOut = plan->Shadow;
        return STATUS_SUCCESS;
    }

    has_backing = AgxwFindPageTableApertureBackingLocked(
        Adapter, CanonicalPhysical,
        &backing_aperture_page, &backing_generation);
    if (!(OwnerProcess != NULL
              ? AgxwFindPageTableShadowByCanonicalPhysicalLocked(
                    Adapter, CanonicalPhysical, OwnerProcess, &shadow)
              : AgxwFindSystemTwinByCanonicalLocked(Adapter, CanonicalPhysical, &shadow))) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 192);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (OwnerProcess != NULL &&
        (shadow == NULL || shadow->OwnerProcess != OwnerProcess) &&
        !AgxwPageTableTransactionPreflightOwnerLocked(
            Transaction, CanonicalPhysical, OwnerProcess)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 191);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (shadow == NULL) {
        return AgxwPageTableTransactionPrepareNewLocked(
            Transaction, CanonicalPhysical, Source,
            OwnerProcess, has_backing, backing_aperture_page,
            backing_generation, ShadowOut);
    }
    if (!AgxwPageTableShadowLiveValid(shadow)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 193);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (shadow->CanonicalPhysicalAddress != CanonicalPhysical) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 194);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (has_backing && shadow->BackingBound &&
        (shadow->BackingAperturePage != backing_aperture_page ||
         shadow->BackingGeneration != backing_generation)) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 195);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (OwnerProcess != NULL && shadow->OwnerProcess != NULL &&
        shadow->OwnerProcess != OwnerProcess) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 196);
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* Part 8 (C1(c)): a process claims an unowned twin: it changes hands.
     * Boot 2 (C2 round 3, rule B): un-named everywhere first (the paging
     * process's directories and initial-table leaves included), then
     * zeroed; its level is left for the claiming door to record. */
    if (OwnerProcess != NULL && shadow->OwnerProcess == NULL) {
        (VOID)AgxwTwinUnnameLocked(Adapter, shadow, AGXW_UNNAME_CLAIM);
        Transaction->ChangedValid += AgxwTwinZeroForNewUseLocked(
            Adapter, shadow, -1, &Adapter->PagingTwinReuseZeroedOwner);
        Transaction->ChangedOwner = OwnerProcess;
    }
    if (Transaction->ShadowCount >=
        AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS)
        return STATUS_INSUFFICIENT_RESOURCES;
    plan = &Transaction->Shadow[Transaction->ShadowCount++];
    RtlZeroMemory(plan, sizeof(*plan));
    plan->Shadow = shadow;
    plan->CanonicalPhysicalAddress = CanonicalPhysical;
    plan->OwnerProcess = OwnerProcess != NULL
                             ? OwnerProcess : shadow->OwnerProcess;
    plan->BackingBound = has_backing ? TRUE : shadow->BackingBound;
    plan->BackingAperturePage = has_backing
                                    ? backing_aperture_page
                                    : shadow->BackingAperturePage;
    plan->BackingGeneration = has_backing
                                  ? backing_generation
                                  : shadow->BackingGeneration;
    *ShadowOut = shadow;
    return STATUS_SUCCESS;
}

/* A twin made for VidMm's table at VidMmCpuAddress, a table of level Level.
 * Rule B (B22): on an InitialUpdate the table is new to VidMm; the page may
 * be one VidMm recycled from another process and still hold the
 * hardware-format entries the driver wrote there for that process, so a new
 * twin is zeroed and VidMm's initialization fills it. A13: otherwise it is
 * built from VidMm's page through the resolution
 * (AgxwPageTableTwinBuildLocked): an evicted and restored table keeps every
 * entry the UPDATE path could still give it, and nothing else. */
NTSTATUS AgxwPageTableTransactionPrepareCpuShadowLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    PVOID VidMmCpuAddress, HANDLE OwnerProcess, BOOLEAN InitialUpdate,
    UINT Level, PAGXW_PAGE_TABLE_SHADOW *ShadowOut)
{
    AGXW_PAGE_TABLE_TWIN_SOURCE source;
    PHYSICAL_ADDRESS canonical;
    NTSTATUS status;
    ULONG index;
    BOOLEAN recorded;
    UINT recorded_level;

    if (VidMmCpuAddress == NULL)
        return STATUS_INVALID_PARAMETER;
    canonical = MmGetPhysicalAddress(VidMmCpuAddress);
    if (canonical.QuadPart <= 0)
        return STATUS_DATATYPE_MISALIGNMENT;
    source.Entries = (const volatile LONG64 *)VidMmCpuAddress;
    source.Level = Level;
    source.BaseKnown = Transaction->LeafBaseKnown;
    source.BaseVa = Transaction->LeafBaseVa;
    status = AgxwPageTableTransactionPrepareShadowLocked(
        Transaction, (uint64_t)canonical.QuadPart,
        InitialUpdate ? NULL : &source, OwnerProcess, ShadowOut);
    if (!NT_SUCCESS(status) || *ShadowOut == NULL)
        return status;
    /* Part 8 (C1(a)): a found twin, not one this transaction made, is zeroed
     * on an InitialUpdate (the table is new to VidMm) and on a change of
     * level; a new one was built or zeroed already (A13, B22). */
    for (index = 0u; index < Transaction->ShadowCount; index++) {
        if (Transaction->Shadow[index].Shadow == *ShadowOut && Transaction->Shadow[index].NewShadow) {
            /* C2 round 3 (rule A): a twin made for a table of Level. */
            (*ShadowOut)->TableLevel = (UCHAR)Level;
            (*ShadowOut)->LevelRecorded = TRUE;
            return status;
        }
    }
    recorded = AgxwTwinLevelLocked(*ShadowOut, &recorded_level);
    if (recorded && recorded_level != Level) {
        /* Boot 2 (C2 round 3, rule B): a change of level, an InitialUpdate's
         * included: un-named everywhere first, then zeroed. */
        (VOID)AgxwTwinUnnameLocked(Transaction->Adapter, *ShadowOut, AGXW_UNNAME_LEVEL);
        Transaction->ChangedValid += AgxwTwinZeroForNewUseLocked(
            Transaction->Adapter, *ShadowOut, (LONG)Level,
            &Transaction->Adapter->PagingTwinReuseZeroedLevel);
        Transaction->ChangedOwner = OwnerProcess;
    } else if (InitialUpdate && OwnerProcess != NULL && Level == 0u &&
               Transaction->LeafInitialUnit != 0u &&
               (*ShadowOut)->LeafInitialUnit == Transaction->LeafInitialUnit &&
               (*ShadowOut)->OwnerProcess == OwnerProcess && recorded &&
               (*ShadowOut)->TableUnit == Transaction->LeafInitialUnit &&
               (*ShadowOut)->LeafBaseState == AGXW_LEAF_BASE_KNOWN &&
               Transaction->LeafBaseKnown && (*ShadowOut)->LeafBaseVa == Transaction->LeafBaseVa) {
        /* VidMm can populate a newly resident table with several ranged
         * InitialUpdates. The preceding fragment already sanitized this twin.
         * A detach, owner/level change, ordinary update or COPY closes it. */
        Transaction->ContinuedLeafInitial = TRUE;
    } else if (InitialUpdate) {
        if (Level == 0u && (*ShadowOut)->LeafBaseState == AGXW_LEAF_BASE_KNOWN)
            AgxwG17TraceLeafEdit(Transaction->Adapter, *ShadowOut, (*ShadowOut)->LeafBaseVa,
                                 agxw_page_table_entry_count(0u), 'Z', 2u, NULL, 0u, 0u);
        /* Condition (ii) (the coordinator's (c)): not a B event. Owner and
         * level are unchanged, so it un-names nothing; its zeroing is a
         * change and ends with the invalidate. */
        Transaction->ChangedValid += AgxwTwinZeroForNewUseLocked(
            Transaction->Adapter, *ShadowOut, (LONG)Level,
            &Transaction->Adapter->PagingTwinReuseZeroedInitial);
        Transaction->ChangedOwner = OwnerProcess;
    } else if (!recorded) {
        (*ShadowOut)->TableLevel = (UCHAR)Level;
        (*ShadowOut)->LevelRecorded = TRUE;
    }
    return status;
}

/* Release the shared page-table transaction, zeroing only what was used.
 *
 * The transaction embeds Shadow[2049] and Reclaim[4096] -- about 130 KB -- and
 * a typical UPDATE_PAGE_TABLE fills one to three shadow slots. Zeroing the
 * whole object at begin AND again at commit/abort was ~260 KB of memset per
 * paging operation, under DeviceLock, to scrub a few hundred used bytes. Under
 * a MakeResident burst that is tens of MB/s of pure memset on the paging
 * thread.
 *
 * Only the prefixes are zeroed because only the prefixes are ever read: every
 * iteration in this file is bounded by ShadowCount or ReclaimCount, never by
 * the array capacity, and each shadow plan is explicitly zeroed as it is
 * appended (AgxwPageTableTransactionAppendShadow). Entries above the counts
 * are unreachable by construction, so scrubbing them bought nothing. */
static VOID AgxwPageTableTransactionScrubLocked(
    _Inout_ PAGXW_PAGE_TABLE_TRANSACTION Transaction)
{
    ULONG shadow_count = Transaction->ShadowCount;
    ULONG reclaim_count = Transaction->ReclaimCount;

    if (shadow_count > AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS)
        shadow_count = AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS;
    if (reclaim_count > AGXW_PAGE_TABLE_SHADOW_CAPACITY)
        reclaim_count = AGXW_PAGE_TABLE_SHADOW_CAPACITY;
    if (shadow_count != 0u) {
        RtlZeroMemory(Transaction->Shadow,
                      (SIZE_T)shadow_count * sizeof(Transaction->Shadow[0]));
    }
    if (reclaim_count != 0u) {
        RtlZeroMemory(Transaction->Reclaim,
                      (SIZE_T)reclaim_count * sizeof(Transaction->Reclaim[0]));
    }
    Transaction->Adapter = NULL;
    Transaction->ShadowCount = 0u;
    Transaction->ReclaimCount = 0u;
    Transaction->CopySpentCount = 0u;
    Transaction->CopyInvalidated = 0u;
    Transaction->LeafInitialUnit = 0u;
    Transaction->ContinuedLeafInitial = FALSE;
    Transaction->LeafBaseKnown = FALSE;
    Transaction->LeafBaseVa = 0u;
    Transaction->ChangedValid = 0u;
    Transaction->ChangedOwner = NULL;
}

VOID AgxwPageTableTransactionAbortLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction)
{
    PAGXW_ADAPTER Adapter;
    ULONG index;

    if (Transaction == NULL || Transaction->Adapter == NULL)
        return;
    Adapter = Transaction->Adapter;
    for (index = 0u; index < Transaction->ShadowCount; index++) {
        PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan =
            &Transaction->Shadow[index];

        if (plan->NewShadow)
            AgxwPageTableShadowDiscardBacking(Adapter, plan->Shadow);
    }
    /* Boot 2 (M3; the fresh reader's M3): a found twin zeroed in prepare
     * stays zeroed when the transaction aborts, and a later prepare (the drop
     * path, the one exit) finds nothing valid there: the change is ended with
     * the invalidate here, before the scrub forgets it, so the request still
     * returns only after it (a walked owner is case A). */
    if (Transaction->ChangedValid != 0u)
        AgxwPagingChangeEndLocked(
            Adapter, Transaction->ChangedOwner, AGXW_WALKED_CHANGE_UPDATE, Transaction->ChangedValid,
            (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, 0u, 0u);
    AgxwPageTableTransactionScrubLocked(Transaction);
    (VOID)InterlockedExchange(
        &Adapter->PageTableTransactionInUse, 0);
}

/* A13, at the commit (nothing can fail now): valid entries of VidMm's page
 * that a twin built from it got invalid (AgxwPageTableTwinBuildLocked). The
 * process's VA space now has holes VidMm does not know about, so it is
 * marked like a dropped update (detail 28: its devices' submits are refused
 * from here on), and the entries are counted and journalled. */
static VOID AgxwPageTableRebuildNoteLocked(
    PAGXW_ADAPTER Adapter, const AGXW_PAGE_TABLE_TRANSACTION_SHADOW *Plan)
{
    (VOID)InterlockedExchangeAdd(
        &Adapter->PagingRebuildInvalidatedEntries, (LONG)Plan->RebuildInvalidated);
    AgxwG17RenderNoteDroppedLocked(
        Adapter, Plan->OwnerProcess,
        agxw_g17_ddi_drop_where(
            (uint32_t)DXGK_OPERATION_UPDATE_PAGE_TABLE, Plan->RebuildLevel, 0u,
            AGXW_RULE_A_DETAIL_REBUILD,
            (uint32_t)AgxwProcessNoteDroppedUpdateLocked(
                Adapter, Plan->OwnerProcess, 0u, AGXW_RULE_A_DETAIL_REBUILD,
                (ULONG)DXGK_OPERATION_UPDATE_PAGE_TABLE, Plan->RebuildLevel, 0u)),
        STATUS_SUCCESS,
        agxw_g17_ddi_drop_detail(0u, Plan->RebuildInvalidated, 0u, 0, 0, 0),
        InterlockedIncrement(&Adapter->PagingDroppedUpdates));
    (VOID)InterlockedOr(
        &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
}

/* Boot 2 (M4; the independent review's M4): before a reclaimed twin is freed
 * (its record zeroed and free for the next twin of any process), every valid
 * entry of every other live twin naming its 16 KiB frame is written invalid,
 * each owner marked (detail 40), counted (PagingReclaimNamesInvalidated) and
 * the change ended with the invalidate: rule B's routine
 * (AgxwTwinFramesUnnameLocked). Nothing can fail. DeviceLock held. */
static VOID AgxwReclaimedTwinUnnameLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Reclaimed)
{
    (VOID)AgxwTwinUnnameLocked(Adapter, Reclaimed, AGXW_UNNAME_RECLAIM);
}

/* All resource work and semantic validation has completed. This routine is a
 * mechanical ownership transfer: it allocates, maps, copies and validates
 * nothing, so no prefix of the hierarchy can become live on failure. */
VOID AgxwPageTableTransactionCommitLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction)
{
    PAGXW_ADAPTER Adapter = Transaction->Adapter;
    ULONG index;

    for (index = 0u; index < Transaction->ReclaimCount; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = Transaction->Reclaim[index];
        PAGXW_PROCESS process;

        for (process = Adapter->ProcessList; process != NULL;
             process = process->Next) {
            if ((HANDLE)process == shadow->OwnerProcess &&
                process->RootPhysicalAddress ==
                    (uint64_t)shadow->HardwarePhysicalAddress.QuadPart) {
                process->RootPhysicalAddress = 0u;
                process->RootEntries = 0u;
                break;
            }
        }
        /* Boot 2 (M4): no live twin names it once it is freed. */
        AgxwReclaimedTwinUnnameLocked(Adapter, shadow);
        AgxwReleasePageTableShadowLocked(Adapter, shadow);
    }
    for (index = 0u; index < Transaction->ShadowCount; index++) {
        PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan =
            &Transaction->Shadow[index];
        PAGXW_PAGE_TABLE_SHADOW shadow = plan->Shadow;

        shadow->CanonicalPhysicalAddress =
            plan->CanonicalPhysicalAddress;
        shadow->BackingAperturePage = plan->BackingAperturePage;
        shadow->BackingGeneration = plan->BackingGeneration;
        if (plan->BackingBound && plan->BackingGeneration != 0u) {
            shadow->LastBackingAperturePage =
                plan->BackingAperturePage;
            shadow->LastBackingGeneration =
                plan->BackingGeneration;
        }
        /* The reserve's diagnostics: a new twin counts for its owner; an
         * existing one whose owner changes (an unowned twin claimed) moves. */
        if (plan->NewShadow) {
            AgxwPageTableTwinOwnerNoteLocked(Adapter, plan->OwnerProcess, TRUE);
        } else if (shadow->OwnerProcess != plan->OwnerProcess) {
            AgxwShadowUatLeafTransferOwnerLocked(
                Adapter, shadow->OwnerProcess, plan->OwnerProcess, shadow);
            AgxwPageTableTwinOwnerNoteLocked(Adapter, shadow->OwnerProcess, FALSE);
            AgxwPageTableTwinOwnerNoteLocked(Adapter, plan->OwnerProcess, TRUE);
        }
        shadow->OwnerProcess = plan->OwnerProcess;
        shadow->BackingBound = plan->BackingBound;
        Adapter->PageTableShadowGeneration++;
        if (Adapter->PageTableShadowGeneration == 0u)
            Adapter->PageTableShadowGeneration++;
        shadow->Generation = Adapter->PageTableShadowGeneration;
        if (plan->NewShadow) {
            PAGXW_PAGE_TABLE_TWIN_RECORD twin =
                (PAGXW_PAGE_TABLE_TWIN_RECORD)shadow->TwinRecord;

            if (twin != NULL)
                twin->State = AGXW_PAGE_TABLE_TWIN_LIVE;
            shadow->Prepared = FALSE;
            shadow->InUse = TRUE;
            Adapter->PageTableShadowCount++;
            if (plan->Rebuilt && plan->RebuildLevel == 0u &&
                shadow->HardwareCpuAddress != NULL &&
                Adapter->AllocationShadowLookupCount != 0u) {
                const volatile LONG64 *rebuilt_entries =
                    (const volatile LONG64 *)shadow->HardwareCpuAddress;
                ULONG e;

                for (e = 0u; e < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); e++) {
                    uint64_t val = (uint64_t)rebuilt_entries[e];
                    if ((val & NTASI_AGX_UAT_PTE_VALID) != 0u)
                        AgxwShadowUatLeafRefIncLocked(
                            Adapter, shadow->OwnerProcess, val);
                }
            }
            if (plan->Rebuilt && plan->RebuildInvalidated != 0u)
                AgxwPageTableRebuildNoteLocked(Adapter, plan);
        }
    }
    /* Part 6 (C72): the rebuild's COPY marks are spent here, and only here. */
    for (index = 0u; index < Transaction->CopySpentCount; index++) {
        if (Transaction->CopySpent[index] != NULL && Transaction->CopySpent[index]->InUse)
            AgxwCopyMarksResetLocked(Adapter, Transaction->CopySpent[index]);
    }
    if (Transaction->CopyInvalidated != 0u) {
        (VOID)InterlockedExchangeAdd(&Adapter->PagingCopyRebuildInvalidated,
                                     (LONG)Transaction->CopyInvalidated);
        AgxwG17RenderJournal(
            Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
            agxw_g17_ddi_drop_where((uint32_t)DXGK_OPERATION_UPDATE_PAGE_TABLE, Transaction->CopyLevel, 0u,
                                    AGXW_RULE_C_DETAIL_COPY_REBUILD, 0u),
            agxw_g17_ddi_drop_detail(Transaction->CopyVa, Transaction->CopyInvalidated, 0u, 0, 0, 0));
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
    }
    AgxwPageTableTransactionScrubLocked(Transaction);
    (VOID)InterlockedExchange(
        &Adapter->PageTableTransactionInUse, 0);
}

/* DeviceLock must be held. DestroyProcess calls this only after device and VM
 * references are gone, so no hardware root can still name these twins. This
 * is the deterministic lifetime boundary for UPDATE-before-MAP provisional
 * shadows, which never acquire an MDL identity and therefore cannot rely on a
 * later UNMAP_APERTURE_SEGMENT callback for collection. */
_Use_decl_annotations_
VOID AgxwReleasePageTableShadowsForProcessLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle)
{
    uint64_t *frames;
    ULONG capacity;
    ULONG index;

    if (Adapter == NULL || ProcessHandle == NULL ||
        Adapter->PageTableShadows == NULL) {
        return;
    }
    /* Boot 2 (C2 round 3, rule B; the coordinator's condition (a)): before
     * the release, every other live twin's entry naming one of the
     * process's twins is un-named (AgxwTwinFramesUnnameLocked, the process's
     * own twins skipped: they go together). Its frames are gathered in the
     * revoke's scratch (DeviceLock held, nothing allocated), sorted, and every
     * other live twin is scanned once, in chunks of the scratch when it is
     * smaller than the twins (never on this adapter: 262,144 entries against
     * 4,096 twins); with no scratch, twin by twin. Nothing can fail. In the
     * ordinary case nothing names them but the paging process (counted, no
     * mark): no hole state and no GPU off. In the anomaly, another client's
     * twin naming one of them, that client is marked
     * (AgxwG17RenderNoteDroppedLocked), and as with any mark its work in
     * flight or queued takes the confirmed GPU off (AgxwG17rLose, then the
     * halt; an off not confirmed is the 'G17H' stop), here inside
     * DestroyProcess. The model's stub of that function shows the mark only
     * (the delta reader at df9d4936, N-6). The hole state is never set. */
    frames = Adapter->ApertureRevokeFrames;
    capacity = frames != NULL
                   ? (Adapter->AperturePageCount > (SIZE_T)0xffffffffu ? 0xffffffffu : (ULONG)Adapter->AperturePageCount)
                   : 0u;
    index = 0u;
    while (index < Adapter->PageTableShadowCapacity) {
        ULONG count = 0u;
        uint64_t bloom = 0u;

        for (; index < Adapter->PageTableShadowCapacity; index++) {
            PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];
            uint64_t frame;

            if (!shadow->InUse || shadow->OwnerProcess != ProcessHandle ||
                shadow->HardwarePhysicalAddress.QuadPart <= 0)
                continue;
            frame = (uint64_t)shadow->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS;
            if (capacity == 0u) {
                (VOID)AgxwTwinFramesUnnameLocked(
                    Adapter, &frame, 1u, AgxwFrameBloomBit(frame), NULL, ProcessHandle,
                    AGXW_UNNAME_RELEASE);
                continue;
            }
            if (count == capacity)
                break;
            frames[count++] = frame;
            bloom |= AgxwFrameBloomBit(frame);
        }
        if (count != 0u) {
            count = AgxwFramesSortUnique(frames, count);
            (VOID)AgxwTwinFramesUnnameLocked(
                Adapter, frames, count, bloom, NULL, ProcessHandle, AGXW_UNNAME_RELEASE);
        }
    }
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->OwnerProcess == ProcessHandle) {
            AgxwReleasePageTableShadowLocked(Adapter, shadow);
        }
    }
}

/* DeviceLock must be held. Partial destruction of one 16 KiB hardware table
 * is never representable and must be refused before the aperture split. */
static NTSTATUS AgxwPageTableShadowUnmapPreflightLocked(
    PAGXW_ADAPTER Adapter, SIZE_T FirstAperturePage,
    SIZE_T NumberOfPages,
    PAGXW_PAGE_TABLE_TRANSACTION *TransactionOut)
{
    PAGXW_PAGE_TABLE_TRANSACTION transaction = NULL;
    ULONG index;
    NTSTATUS status;

    if (TransactionOut == NULL)
        return STATUS_INVALID_PARAMETER;
    *TransactionOut = NULL;
    status = AgxwPageTableTransactionBeginLocked(
        Adapter, &transaction);
    if (!NT_SUCCESS(status))
        return status;

    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        int classification;

        if (!shadow->InUse || !shadow->BackingBound) {
            continue;
        }
        classification = agxw_page_table_shadow_unmap_classify(
            shadow->BackingAperturePage, FirstAperturePage,
            NumberOfPages);
        /* Ruling 5: a range that cuts a table page's 16 KiB is no longer
         * refused; its twin is detached as a contained one is
         * (AgxwDetachPageTableShadowsForUnmapLocked). */
        AGXW_UNUSED(classification);
    }
    *TransactionOut = transaction;
    return STATUS_SUCCESS;
}

/* Keep process-owned twins alive across VidMm eviction: a root or parent
 * descriptor may still reach them. DestroyProcess is the exact final
 * ownership boundary. */
static VOID AgxwDetachPageTableShadowsForUnmapLocked(
    PAGXW_ADAPTER Adapter, SIZE_T FirstAperturePage,
    SIZE_T NumberOfPages)
{
    ULONG index;

    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];
        if (!shadow->InUse || !shadow->BackingBound) {
            continue;
        }
        /* Ruling 5: a twin whose 16 KiB the range cuts (PARTIAL) is detached
         * like one it contains: it stays ours until DestroyProcess, the GPU
         * keeps walking it (our memory, not VidMm's pages), it is no longer
         * bound to aperture pages VidMm has taken back, and a later map of
         * other pages there cannot rebind it (a rebind needs all four of its
         * canonical pages in one mapping). */
        if (agxw_page_table_shadow_unmap_classify(
                shadow->BackingAperturePage, FirstAperturePage,
                NumberOfPages) != AGXW_SHADOW_UNMAP_DISJOINT) {
            /* Preserve LastBacking* as the exact owner-qualified historical
             * identity for a later per-context SetRootPageTable callback. */
            shadow->BackingAperturePage = 0u;
            shadow->BackingGeneration = 0u;
            shadow->BackingBound = FALSE;
            shadow->LeafInitialUnit = 0u;
            Adapter->PageTableShadowGeneration++;
            if (Adapter->PageTableShadowGeneration == 0u)
                Adapter->PageTableShadowGeneration++;
            shadow->Generation = Adapter->PageTableShadowGeneration;
        }
    }
}

/* DeviceLock held. Rule B: Shadow is a root of exactly Process: owned by it
 * and recorded as its root (RootOwner), or, not yet recorded, the twin that
 * Process's own root record names. Found by address alone, a twin is not. */
static BOOLEAN AgxwShadowIsRootOfLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Shadow, HANDLE Process)
{
    PAGXW_PROCESS process;

    if (Shadow == NULL || Process == NULL || Shadow->OwnerProcess != Process)
        return FALSE;
    if (Shadow->RootOwner != NULL)
        return Shadow->RootOwner == Process ? TRUE : FALSE;
    for (process = Adapter->ProcessList; process != NULL;
         process = process->Next) {
        if ((HANDLE)process == Process)
            return process->RootPhysicalAddress != 0u &&
                           process->RootPhysicalAddress ==
                               (uint64_t)Shadow->HardwarePhysicalAddress
                                   .QuadPart
                       ? TRUE
                       : FALSE;
    }
    return FALSE;
}

/* DeviceLock must be held. Rule B (MEMORY-MODEL.md): Purpose says what the
 * caller writes the answer into. A TABLE answer (a parent entry: always
 * 16 KiB) is only ever a kernel-owned twin, never a root of another process;
 * a ROOT answer (SetRootPageTable, the FLUSH_TLB root) is only a twin that is
 * a root of exactly OwnerProcess (AgxwShadowIsRootOfLocked). With no such
 * twin there is no address, never VidMm's raw page. A LEAF answer is the page
 * itself and never a twin, at any length: a twin is not data. */
_Use_decl_annotations_
BOOLEAN AgxwResolveGpuPhysicalAddressLocked(
    PAGXW_ADAPTER Adapter, const D3DGPU_PHYSICAL_ADDRESS *Address,
    SIZE_T Length, HANDLE OwnerProcess, ULONG Purpose,
    uint64_t *PhysicalAddress)
{
    uint64_t offset;
    ULONG index;
    ULONG active_seen = 0u;
    ULONG raw_table_where = 0u;
    const BOOLEAN root = Purpose == AGXW_RESOLVE_ROOT ? TRUE : FALSE;
    const BOOLEAN table =
        (Purpose == AGXW_RESOLVE_TABLE || root) ? TRUE : FALSE;

    if (PhysicalAddress != NULL) {
        *PhysicalAddress = 0u;
    }
    if (Adapter == NULL || Address == NULL || PhysicalAddress == NULL ||
        (Purpose != AGXW_RESOLVE_LEAF && !table) ||
        (root && OwnerProcess == NULL) ||
        (table && Length != (SIZE_T)AGXW_PAGE_SIZE) ||
        Length == 0u || Address->Padding != 0u ||
        (Address->SegmentOffset & (PAGE_SIZE - 1u)) != 0u ||
        (Length & (PAGE_SIZE - 1u)) != 0u) {
        return FALSE;
    }
    offset = Address->SegmentOffset;
    if (offset >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)Length > AGXW_PHYSICAL_ADDRESS_LIMIT - offset) {
        return FALSE;
    }
    if (Address->SegmentId == 0u) {
        PAGXW_PAGE_TABLE_SHADOW shadow = NULL;

        /* UPDATE_PAGE_TABLE parent entries, FLUSH_TLB and SetRootPageTable all
         * name the canonical first PFN even when VidMm's four backing PFNs are
         * discontiguous: only that page's exact hardware twin answers, and
         * only under the ownership its purpose needs. */
        if (table) {
            if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
                    Adapter, offset, OwnerProcess, &shadow) ||
                shadow == NULL ||
                (root ? !AgxwShadowIsRootOfLocked(
                            Adapter, shadow, OwnerProcess)
                      : shadow->RootOwner != NULL &&
                            shadow->RootOwner != OwnerProcess)) {
                return FALSE;
            }
            *PhysicalAddress =
                (uint64_t)shadow->HardwarePhysicalAddress.QuadPart;
            return TRUE;
        }
        *PhysicalAddress = offset;
        return TRUE;
    }
    if (Address->SegmentId == AGXW_SEGMENT_LOCAL) {
        uint64_t local_physical = 0u;

        /* No page table lives in the local segment (PageTableSegmentId is
         * the aperture, AgxwProfileLevelDesc), so nothing here has a twin. */
        if (table) {
            return FALSE;
        }
        if (agxw_backing_pool_local_physical(
                &Adapter->BackingPoolPartition, offset, (uint64_t)Length,
                (uint64_t)PAGE_SIZE, &local_physical) !=
                AGXW_BACKING_POOL_OK ||
            local_physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
            (uint64_t)Length >
                AGXW_PHYSICAL_ADDRESS_LIMIT - local_physical) {
            if (AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->LocalSegmentRangeRejects);
            return FALSE;
        }
        *PhysicalAddress = local_physical;
        return TRUE;
    }
    if (Address->SegmentId != AGXW_SEGMENT_APERTURE ||
        Adapter->ApertureMappings == NULL ||
        offset >= (uint64_t)Adapter->ApertureSegmentSize ||
        (uint64_t)Length >
            (uint64_t)Adapter->ApertureSegmentSize - offset) {
        return FALSE;
    }

    if (Adapter->ApertureMappingCount >
        Adapter->ApertureMappingCapacity) {
        return FALSE;
    }
    for (index = 0u;
         index < Adapter->ApertureMappingCount &&
             active_seen < Adapter->ApertureMappingCount;
         index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[index];
        SIZE_T request_page = (SIZE_T)(offset / PAGE_SIZE);
        SIZE_T request_pages = Length / PAGE_SIZE;
        SIZE_T relative_page;

        if (!mapping->InUse) {
            continue;
        }
        active_seen++;
        if (request_page < mapping->OffsetInPages ||
            request_page - mapping->OffsetInPages > mapping->NumberOfPages ||
            request_pages > mapping->NumberOfPages -
                                (request_page - mapping->OffsetInPages)) {
            continue;
        }
        relative_page = request_page - mapping->OffsetInPages;
        if (mapping->Dummy) {
            /* DummyPage is one 4 KiB page repeated over the unmapped aperture
             * range. It can safely satisfy a single system PTE, but it cannot
             * masquerade as a contiguous 16 KiB hardware page table. */
            /* Part 8 (point 2(b)): a dummy DestroyAllocation's purge left
             * names no dummy page (0), so it gives no address. */
            if (table || request_pages != 1u ||
                mapping->DummyPage.QuadPart <= 0 ||
                ((uint64_t)mapping->DummyPage.QuadPart &
                 (PAGE_SIZE - 1u)) != 0u ||
                (uint64_t)mapping->DummyPage.QuadPart >=
                    AGXW_PHYSICAL_ADDRESS_LIMIT) {
                return FALSE;
            }
            *PhysicalAddress = (uint64_t)mapping->DummyPage.QuadPart;
            return TRUE;
        } else {
            PFN_NUMBER first_pfn;
            uint64_t first;
            SIZE_T page;

            if (Adapter->AperturePagePfns == NULL ||
                request_page > Adapter->AperturePageCount ||
                request_pages >
                    Adapter->AperturePageCount - request_page) {
                return FALSE;
            }
            first_pfn = Adapter->AperturePagePfns[request_page];
            if (first_pfn == AGXW_APERTURE_INVALID_PFN) {
                return FALSE;
            }
            first = (uint64_t)first_pfn << PAGE_SHIFT;

            if (table) {
                PAGXW_PAGE_TABLE_SHADOW shadow = NULL;

                if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
                        Adapter, first, OwnerProcess, &shadow))
                    return FALSE;
                if (shadow != NULL && shadow->BackingBound &&
                    shadow->BackingAperturePage == request_page &&
                    shadow->BackingGeneration == mapping->Generation &&
                    shadow->HardwarePhysicalAddress.QuadPart > 0) {
                    /* Bound here, but owned as the purpose needs? */
                    if (root ? !AgxwShadowIsRootOfLocked(
                                   Adapter, shadow, OwnerProcess)
                             : shadow->RootOwner != NULL &&
                                   shadow->RootOwner != OwnerProcess)
                        return FALSE;
                    *PhysicalAddress =
                        (uint64_t)shadow->HardwarePhysicalAddress.QuadPart;
                    return TRUE;
                }
                /* Q12, rule B: no twin bound to this page. Journalled, and
                 * no address: the raw pages are never a table. */
                raw_table_where =
                    (shadow != NULL ? 1u : 0u) |
                    (shadow != NULL && shadow->BackingBound ? 2u : 0u) |
                    (shadow != NULL && shadow->BackingAperturePage == request_page ? 4u : 0u) |
                    (shadow != NULL && shadow->BackingGeneration == mapping->Generation ? 8u
                                                                                       : 0u) |
                    ((ULONG)(request_page > 0xffffffu ? 0xffffffu : request_page) << 8);
                AgxwG17RenderJournalRawTablePage(Adapter, raw_table_where, first);
                return FALSE;
            }

            for (page = 1u; page < request_pages; page++) {
                uint64_t physical =
                    (uint64_t)Adapter->AperturePagePfns[
                        request_page + page] << PAGE_SHIFT;

                if (Adapter->AperturePagePfns[request_page + page] ==
                        AGXW_APERTURE_INVALID_PFN ||
                    physical != first + (uint64_t)page * PAGE_SIZE) {
                    return FALSE;
                }
            }
            if (first >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
                (uint64_t)Length > AGXW_PHYSICAL_ADDRESS_LIMIT - first) {
                return FALSE;
            }
            *PhysicalAddress = first;
            return TRUE;
        }
    }
    return FALSE;
}

static void AgxwApertureLedgerRead(void *Context, uint32_t Index,
                                   struct agxw_aperture_entry *Out);

/* DeviceLock must be held. VidMm may issue the per-context SetRoot callback
 * after UNMAP_APERTURE_SEGMENT has removed the live MDL/PFN provenance. This
 * resolver accepts only the exact formerly bound table twin for the same
 * process and latest desired root, and only while no live mapping has reused
 * any page in the requested 16-KiB aperture range. */
_Use_decl_annotations_
BOOLEAN AgxwResolveHistoricalPageTableRootLocked(
    PAGXW_ADAPTER Adapter,
    CONST D3DGPU_PHYSICAL_ADDRESS *Address,
    HANDLE OwnerProcess,
    uint64_t DesiredRoot,
    uint64_t *PhysicalAddress,
    UINT *Detail)
{
    PAGXW_PAGE_TABLE_SHADOW found = NULL;
    SIZE_T request_page;
    SIZE_T request_end;
    ULONG active_mappings = 0u;
    ULONG active_shadows = 0u;
    ULONG index;
    UINT mismatch_detail = AGXW_SET_ROOT_DETAIL_HISTORY_ABSENT;

    if (PhysicalAddress != NULL)
        *PhysicalAddress = 0u;
    if (Detail != NULL)
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_ABSENT;
    if (Adapter == NULL || Address == NULL || OwnerProcess == NULL ||
        PhysicalAddress == NULL || Detail == NULL ||
        Address->Padding != 0u ||
        Address->SegmentId != AGXW_SEGMENT_APERTURE ||
        (Address->SegmentOffset & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        Address->SegmentOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
        AGXW_PAGE_SIZE >
            (uint64_t)Adapter->ApertureSegmentSize -
                Address->SegmentOffset ||
        DesiredRoot == 0u ||
        (DesiredRoot & (AGXW_PAGE_SIZE - 1u)) != 0u ||
        (DesiredRoot >> 48) != 0u) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_STATE;
        return FALSE;
    }
    if (Adapter->ApertureMappings == NULL ||
        Adapter->ApertureMappingCount >
            Adapter->ApertureMappingCapacity ||
        Adapter->PageTableShadows == NULL ||
        Adapter->PageTableShadowCount >
            Adapter->PageTableShadowCapacity) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER;
        return FALSE;
    }

    request_page = (SIZE_T)(Address->SegmentOffset / PAGE_SIZE);
    request_end = request_page + AGXW_PAGES_PER_UAT_PAGE;
    if (request_end < request_page ||
        request_end > Adapter->AperturePageCount) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_STATE;
        return FALSE;
    }
    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[index];
        struct agxw_aperture_entry entry;

        if (!mapping->InUse)
            continue;
        active_mappings++;
        if (mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages) {
            *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER;
            return FALSE;
        }
        /* FAILURE-MODES-user-present-path-2.md Q11: only a LIVE mapping over
         * the range blocks; the placeholder the unmap left there does not
         * (core/agxw_paging.c agxw_aperture_history_blocks). */
        AgxwApertureLedgerRead(Adapter, index, &entry);
        if (agxw_aperture_history_blocks(&entry, (uint64_t)request_page,
                                         (uint64_t)(request_end - request_page))) {
            *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LIVE_OVERLAP;
            return FALSE;
        }
    }
    if (active_mappings != Adapter->ApertureMappingCount) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER;
        return FALSE;
    }

    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow =
            &Adapter->PageTableShadows[index];

        if (!shadow->InUse)
            continue;
        active_shadows++;
        if (shadow->LastBackingGeneration == 0u ||
            shadow->LastBackingAperturePage != request_page)
            continue;
        if (shadow->Prepared || shadow->BackingBound ||
            !AgxwPageTableShadowLiveValid(shadow)) {
            mismatch_detail = AGXW_SET_ROOT_DETAIL_HISTORY_STATE;
            continue;
        }
        if (shadow->OwnerProcess != OwnerProcess) {
            mismatch_detail = AGXW_SET_ROOT_DETAIL_HISTORY_OWNER;
            continue;
        }
        if ((uint64_t)shadow->HardwarePhysicalAddress.QuadPart !=
                DesiredRoot ||
            !agxw_page_table_historical_root_match(
                Address->SegmentId, Address->SegmentOffset, 0u,
                shadow->InUse ? 1u : 0u,
                shadow->Prepared ? 1u : 0u,
                shadow->BackingBound ? 1u : 0u,
                (uint64_t)shadow->LastBackingAperturePage,
                shadow->LastBackingGeneration,
                shadow->OwnerProcess == OwnerProcess ? 1u : 0u,
                (uint64_t)shadow->HardwarePhysicalAddress.QuadPart,
                DesiredRoot)) {
            mismatch_detail = AGXW_SET_ROOT_DETAIL_HISTORY_ROOT;
            continue;
        }
        if (found != NULL) {
            *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_AMBIGUOUS;
            return FALSE;
        }
        found = shadow;
    }
    if (active_shadows != Adapter->PageTableShadowCount) {
        *Detail = AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER;
        return FALSE;
    }
    if (found == NULL) {
        *Detail = mismatch_detail;
        return FALSE;
    }
    *PhysicalAddress =
        (uint64_t)found->HardwarePhysicalAddress.QuadPart;
    *Detail = AGXW_SET_ROOT_DETAIL_SUCCESS_HISTORY;
    return TRUE;
}

/* DeviceLock must be held.  Hardware twins already live in sixteen physically
 * contiguous slabs.  Resolve through that ownership ledger directly instead
 * of linearly scanning all 4,096 shadow objects for every command-stream read.
 * A LIVE reserve record is equivalent to an InUse shadow: transaction commit
 * publishes both under DeviceLock and shadow release returns the record to
 * FREE before the lock is dropped. */
static BOOLEAN AgxwResolvePageTableTwinSpanLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress, SIZE_T Length,
    uint64_t *CpuCookie)
{
    PAGXW_PAGE_TABLE_TWIN_RESERVE reserve;
    PAGXW_PAGE_TABLE_TWIN_RECORD records;
    ULONG slab_index;

    if (CpuCookie != NULL)
        *CpuCookie = 0u;
    if (Adapter == NULL || CpuCookie == NULL || Length == 0u ||
        PhysicalAddress == 0u ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)Length >
            AGXW_PHYSICAL_ADDRESS_LIMIT - PhysicalAddress ||
        Adapter->PageTableTwinReserveRecords == NULL ||
        Adapter->PageTableTwinReserveCapacity !=
            AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY)
        return FALSE;

    records = (PAGXW_PAGE_TABLE_TWIN_RECORD)
        Adapter->PageTableTwinReserveRecords;
    reserve = (PAGXW_PAGE_TABLE_TWIN_RESERVE)records;
    for (slab_index = 0u;
         slab_index < AGXW_PAGE_TABLE_TWIN_SLAB_COUNT;
         slab_index++) {
        PAGXW_PAGE_TABLE_TWIN_SLAB slab = &reserve->Slabs[slab_index];
        uint64_t base;
        uint64_t slab_bytes;
        uint64_t offset;
        uint64_t twin_offset;
        SIZE_T within_twin;
        ULONG twin_in_slab;
        ULONG record_index;
        PAGXW_PAGE_TABLE_TWIN_RECORD record;

        if (slab->AlignedCpuAddress == NULL ||
            slab->AlignedPhysicalAddress.QuadPart <= 0 ||
            slab->TwinCount == 0u ||
            slab->TwinCount > AGXW_PAGE_TABLE_TWINS_PER_SLAB ||
            slab->FirstTwinIndex >=
                Adapter->PageTableTwinReserveCapacity ||
            slab->TwinCount > Adapter->PageTableTwinReserveCapacity -
                                  slab->FirstTwinIndex)
            return FALSE;
        base = (uint64_t)slab->AlignedPhysicalAddress.QuadPart;
        slab_bytes = (uint64_t)slab->TwinCount * AGXW_PAGE_SIZE;
        if ((base & (AGXW_PAGE_SIZE - 1u)) != 0u ||
            base >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
            slab_bytes > AGXW_PHYSICAL_ADDRESS_LIMIT - base)
            return FALSE;
        if (PhysicalAddress < base ||
            PhysicalAddress - base >= slab_bytes)
            continue;

        offset = PhysicalAddress - base;
        within_twin = (SIZE_T)(offset & (AGXW_PAGE_SIZE - 1u));
        if (Length > (SIZE_T)AGXW_PAGE_SIZE - within_twin)
            return FALSE;
        twin_in_slab = (ULONG)(offset / AGXW_PAGE_SIZE);
        record_index = slab->FirstTwinIndex + twin_in_slab;
        record = &records[record_index];
        twin_offset = (uint64_t)twin_in_slab * AGXW_PAGE_SIZE;
        if (record->State != AGXW_PAGE_TABLE_TWIN_LIVE ||
            record->CpuAddress !=
                (PVOID)((PUCHAR)slab->AlignedCpuAddress +
                        (SIZE_T)twin_offset) ||
            record->PhysicalAddress.QuadPart <= 0 ||
            (uint64_t)record->PhysicalAddress.QuadPart !=
                base + twin_offset)
            return FALSE;
        *CpuCookie = (uint64_t)(ULONG_PTR)(
            (PUCHAR)record->CpuAddress + within_twin);
        return TRUE;
    }
    return FALSE;
}

/* DeviceLock must be held. Imported tables are allocationless VidMm paging
 * allocations; ordinary BO MDLs are deliberately excluded from this reverse
 * lookup so a large render allocation cannot be mistaken for a page table. */
_Use_decl_annotations_
BOOLEAN AgxwResolveGpuCpuPageLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress, uint64_t *CpuCookie)
{
    if ((PhysicalAddress & (AGXW_PAGE_SIZE - 1u)) != 0u)
        return FALSE;
    return AgxwResolvePageTableTwinSpanLocked(
        Adapter, PhysicalAddress, (SIZE_T)AGXW_PAGE_SIZE, CpuCookie);
}

/* DeviceLock must be held. Resolve only memory whose lifetime is represented
 * by the live paging ledgers. This is the submission-read counterpart to the
 * table-only resolver above: a UAT walk proves the physical address, and this
 * function proves that the CPU alias still belongs to the same retained MDL
 * (or to a retained hardware table twin). */
_Use_decl_annotations_
BOOLEAN AgxwResolveGpuReadbackCpuSpanLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress, SIZE_T Length,
    uint64_t *CpuCookie)
{
    return AgxwResolvePageTableTwinSpanLocked(
        Adapter, PhysicalAddress, Length, CpuCookie);
}

VOID AgxwPagingLock(PAGXW_ADAPTER Adapter)
{
    /* BuildPagingBuffer is PASSIVE_LEVEL in the WDK contract. A push lock in a
     * critical region preserves that IRQL, so the staging allocation and any
     * future page-table backend allocation remain legal. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
}

VOID AgxwPagingUnlock(PAGXW_ADAPTER Adapter)
{
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
}

BOOLEAN AgxwPagingAdapterReady(const PAGXW_ADAPTER Adapter)
{
    /* Firmware state is deliberately absent from this predicate.  Every
     * supported paging operation mutates CPU aliases and driver-owned table
     * twins; the firmware observes them only after a later submission.  A
     * protocol/completion fault can therefore clear FirmwareBooted before
     * dxgkrnl invokes ResetFromTimeout, while VidMm must keep issuing UPDATEs
     * to tear down the failed process.  Gating those UPDATEs on either a live
     * firmware endpoint or a completed TDR stop creates an unbounded
     * INSUFFICIENT_DMA_BUFFER retry storm and prevents ResetFromTimeout from
     * ever reaching its physical-stop boundary.  Stopping is the sole point
     * at which these retained paging resources cease to be usable. */
    /* Part 5 (C67): on G17, StopDevice does not end paging. Windows calls
     * StopDevice before it destroys its contexts and VMs (AppleAgxWddm.c,
     * the stop's own record), so VidMm may still page while it tears them
     * down. Every G17 paging operation is CPU work on driver-owned twins and
     * the aperture ledger, which the stop retains until RemoveDevice, and
     * its flush is a CPU TLB broadcast (none after the GPU off): the normal
     * path is as safe during and after the stop as before it. So a request
     * after Stopping, or after the stop completed (Started clear), goes
     * through its normal path while those structures exist. The legacy
     * backend keeps the gate: its flush writes registers the stop powers
     * down. */
    if (Adapter != NULL && Adapter->Stopping && AgxwUsesAgx3Backend(Adapter))
        return Adapter->HardwarePrepared && Adapter->Uat != NULL;
    /* G17 render: no G14 hardware graph or kernel UAT root exists; the G17
     * firmware session owns TTBAT (AgxwG17RenderSetRootLocked). */
    return Adapter != NULL && !Adapter->Stopping && Adapter->Started &&
           Adapter->HardwarePrepared &&
           ((Adapter->HardwareState.started != 0u && Adapter->Uat != NULL &&
             Adapter->UserUat.kernel_root_configured != 0u) ||
            (AgxwUsesAgx3Backend(Adapter) && Adapter->Uat != NULL));
}

BOOLEAN AgxwPagingRootAddressValid(
    const D3DGPU_PHYSICAL_ADDRESS *Address)
{
    return Address != NULL && Address->Padding == 0u &&
           agxw_root_page_table_address_validate(
               Address->SegmentId, Address->SegmentOffset) == 0;
}

/* DeviceLock held. Rule B: a root names a table page that has no twin of
 * this process. Bind a fresh EMPTY twin taken from the reserve FOR
 * OwnerProcess: zeroed (every entry invalid) by its preparation, owned by and
 * recorded as a root of exactly OwnerProcess (RootOwner) before the commit
 * makes it reachable, released only at that process's DestroyProcess. The GPU
 * walks an empty table and faults. Its identity is the root's canonical first
 * PFN when the address still has one (segment 0, or a mapped aperture page),
 * so VidMm's own UPDATE of that table later fills this very twin; an aperture
 * root with no live PFN has no identity, so its twin is keyed by its own
 * hardware address, which no VidMm address can name, and the process's one
 * such recorded twin is reused. Whatever the preparation finds instead (an
 * existing twin it would rebind, an unowned twin it would claim) is never
 * taken: the transaction is aborted. FALSE: no fresh twin of this process can
 * be had; nothing has changed. */
static BOOLEAN AgxwBindEmptyRootTwinLocked(
    PAGXW_ADAPTER Adapter, const D3DGPU_PHYSICAL_ADDRESS *Address,
    HANDLE OwnerProcess, uint64_t *PhysicalAddress)
{
    PAGXW_PAGE_TABLE_TRANSACTION transaction = NULL;
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan;
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    uint64_t canonical = 0u;
    SIZE_T page;
    ULONG index;
    NTSTATUS status;

    *PhysicalAddress = 0u;
    if (OwnerProcess == NULL || Adapter->PageTableShadows == NULL ||
        !AgxwPagingRootAddressValid(Address))
        return FALSE;
    if (Address->SegmentId == 0u) {
        canonical = Address->SegmentOffset;
    } else {
        page = (SIZE_T)(Address->SegmentOffset / PAGE_SIZE);
        if (Adapter->AperturePagePfns != NULL &&
            page < Adapter->AperturePageCount &&
            Adapter->AperturePagePfns[page] != AGXW_APERTURE_INVALID_PFN)
            canonical = (uint64_t)Adapter->AperturePagePfns[page]
                        << PAGE_SHIFT;
    }
    /* Boot 2 (C2 round 3, D5): a twin the preparation would take or claim
     * for this canonical page (OwnerProcess's own, or an unowned one) aborts
     * the bind before anything is touched: the claim would un-name and zero
     * a twin the bind then refuses. Another process's twin is never taken
     * (the lookup does not return it): a fresh twin is made, as before. */
    if (canonical != 0u) {
        PAGXW_PAGE_TABLE_SHADOW existing = NULL;

        if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
                Adapter, canonical, OwnerProcess, &existing) ||
            existing != NULL)
            return FALSE;
    }
    if (canonical == 0u) {
        for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
            shadow = &Adapter->PageTableShadows[index];
            if (shadow->InUse && shadow->OwnerProcess == OwnerProcess &&
                shadow->RootOwner == OwnerProcess && !shadow->BackingBound &&
                shadow->CanonicalPhysicalAddress ==
                    (uint64_t)shadow->HardwarePhysicalAddress.QuadPart &&
                AgxwPageTableShadowLiveValid(shadow)) {
                *PhysicalAddress = shadow->CanonicalPhysicalAddress;
                return TRUE;
            }
        }
        shadow = NULL;
    }
    if (!NT_SUCCESS(AgxwPageTableTransactionBeginLocked(
            Adapter, &transaction)))
        return FALSE;
    status = canonical != 0u
                 ? AgxwPageTableTransactionPrepareShadowLocked(
                       transaction, canonical, NULL, OwnerProcess, &shadow)
                 : AgxwPageTableTransactionPrepareNewLocked(
                       transaction, 0u, NULL, OwnerProcess, FALSE, 0u, 0u,
                       &shadow);
    plan = NT_SUCCESS(status) && transaction->ShadowCount != 0u
               ? &transaction->Shadow[transaction->ShadowCount - 1u]
               : NULL;
    if (plan == NULL || shadow == NULL || plan->Shadow != shadow ||
        !plan->NewShadow || plan->OwnerProcess != OwnerProcess ||
        shadow->HardwarePhysicalAddress.QuadPart <= 0) {
        AgxwPageTableTransactionAbortLocked(transaction);
        return FALSE;
    }
    if (canonical == 0u) {
        shadow->CanonicalPhysicalAddress =
            (uint64_t)shadow->HardwarePhysicalAddress.QuadPart;
        plan->CanonicalPhysicalAddress = shadow->CanonicalPhysicalAddress;
    }
    shadow->RootOwner = OwnerProcess;
    AgxwPageTableTransactionCommitLocked(transaction);
    *PhysicalAddress = (uint64_t)shadow->HardwarePhysicalAddress.QuadPart;
    return TRUE;
}

/* Part 8, for SetRootPageTable (178-setroot, the coordinator's ruling on
 * open point 3: a smaller NumEntries is honoured by forcing the root twin's
 * entries at or above it invalid; FAILURE-MODES-178-paging.md S1-S8).
 * - Which twin: the live twin at RootHardwarePhysical, only when it is a
 *   root of exactly OwnerProcess (AgxwShadowIsRootOfLocked: owned by it and
 *   recorded as its root, or the twin its own root record names), not
 *   prepared by a transaction, of no other known level, and only while no
 *   page-table transaction is open.
 * - What it writes: entries FirstEntry to the root's last
 *   (agxw_page_table_entry_count(2): 8 at a 39-bit IAS, 64 at J813's 42),
 *   invalid, in the twin only. VidMm's page is not touched: a root VidMm
 *   moves is followed by another SetRoot, which forces them again.
 * - Bookkeeping: an entry written invalid loses its COPY mark (it no longer
 *   holds what a COPY wrote; PagingCopyMarkedTwins follows). The frame
 *   summary only ever gains bits, and a root names tables, not leaf
 *   frames, so it stays right. Generation is the twin's binding epoch,
 *   which an entry write does not change (an UPDATE's commit does not
 *   either). The level is unchanged.
 * - *ValidBefore: how many of those entries were valid before the write.
 * - FALSE, with nothing written and *ValidBefore 0, when the twin is not
 *   that process's root or a transaction is open. TRUE otherwise, also when
 *   FirstEntry is past the last entry (nothing to write).
 * - It marks, flushes and journals nothing: a shrink is legal, the caller
 *   counts and journals, and the GPU translation cache is boot 2's
 *   (MEMORY-MODEL.md). FirstEntry 0 covers NumEntries 0.
 * DeviceLock held. */
_Use_decl_annotations_
BOOLEAN AgxwRootTwinInvalidateFromLocked(
    PAGXW_ADAPTER Adapter, uint64_t RootHardwarePhysical, HANDLE OwnerProcess,
    ULONG FirstEntry, ULONG *ValidBefore)
{
    const ULONG entries = (ULONG)agxw_page_table_entry_count(2u);
    PAGXW_PAGE_TABLE_SHADOW twin = NULL;
    volatile LONG64 *hardware;
    ULONG index;

    if (ValidBefore != NULL)
        *ValidBefore = 0u;
    if (Adapter == NULL || ValidBefore == NULL || OwnerProcess == NULL ||
        RootHardwarePhysical == 0u || Adapter->PageTableShadows == NULL ||
        entries == 0u || entries > AGXW_TWIN_ENTRIES ||
        InterlockedCompareExchange(&Adapter->PageTableTransactionInUse, 0, 0) != 0)
        return FALSE;
    for (index = 0u; twin == NULL && index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->HardwareCpuAddress != NULL &&
            (uint64_t)shadow->HardwarePhysicalAddress.QuadPart == RootHardwarePhysical)
            twin = shadow;
    }
    if (twin == NULL || twin->Prepared ||
        (twin->TableUnit != 0u && twin->TableLevel != 2u) ||
        !AgxwShadowIsRootOfLocked(Adapter, twin, OwnerProcess))
        return FALSE;
    hardware = (volatile LONG64 *)twin->HardwareCpuAddress;
    for (index = FirstEntry; index < entries; index++) {
        if ((((uint64_t)hardware[index]) & NTASI_AGX_UAT_PTE_VALID) != 0u)
            (*ValidBefore)++;
        hardware[index] = 0;
        AgxwCopyMarkClearLocked(Adapter, twin, index);
    }
    if (FirstEntry < entries && AgxwNeedsUatTableClean(Adapter))
        AgxwCleanDcachePoc((const VOID *)&hardware[FirstEntry],
                           (SIZE_T)(entries - FirstEntry) * sizeof(uint64_t));
    KeMemoryBarrier();
    return TRUE;
}

/* DeviceLock held. Rule B: TRUE when HardwarePhysical is a live twin owned by
 * exactly OwnerProcess and recorded as its root (RootOwner): the twin a root
 * path bound for it earlier, or a root a level-2 update published for it.
 * Nothing about the twin's contents is consulted. */
_Use_decl_annotations_
BOOLEAN AgxwRecordedRootTwinLocked(
    PAGXW_ADAPTER Adapter, uint64_t HardwarePhysical, HANDLE OwnerProcess)
{
    ULONG index;

    if (Adapter->PageTableShadows == NULL || OwnerProcess == NULL ||
        HardwarePhysical == 0u)
        return FALSE;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (shadow->InUse &&
            (uint64_t)shadow->HardwarePhysicalAddress.QuadPart ==
                HardwarePhysical)
            return shadow->OwnerProcess == OwnerProcess &&
                           shadow->RootOwner == OwnerProcess
                       ? TRUE
                       : FALSE;
    }
    return FALSE;
}

/* DeviceLock held. Rule B for the two root callers (SetRootPageTable and the
 * FLUSH_TLB root) once the root has resolved to no twin: never a raw page,
 * never an adapter-wide failure. TRUE: a fresh empty twin is bound and is the
 * answer. FALSE: none can be had; OwnerProcess is marked as with a dropped
 * update, so every later submit of its devices is refused (a per-device
 * error, FAILURE-MODES-singlepage.md D4), and the event is counted. */
_Use_decl_annotations_
BOOLEAN AgxwRootWithoutTwinLocked(
    PAGXW_ADAPTER Adapter, const D3DGPU_PHYSICAL_ADDRESS *Address,
    HANDLE OwnerProcess, ULONG Operation, uint64_t *PhysicalAddress)
{
    if (AgxwBindEmptyRootTwinLocked(
            Adapter, Address, OwnerProcess, PhysicalAddress))
        return TRUE;
    (VOID)AgxwProcessNoteDroppedUpdateLocked(
        Adapter, OwnerProcess, 0u, AGXW_RULE_B_DETAIL_ROOT_NO_TWIN,
        Operation, 2u, 0u);
    (VOID)InterlockedIncrement(&Adapter->PagingDroppedUpdates);
    (VOID)InterlockedOr(
        &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
    return FALSE;
}

BOOLEAN AgxwDxgkPteConvert(const DXGK_PTE *Source,
                                  struct agxw_dxgk_pte *Destination)
{
    if (Source == NULL || Destination == NULL ||
        (Source->Flags & ~AGXW_DXGK_PTE_KNOWN_FLAGS_MASK) != 0u) {
        return FALSE;
    }

    RtlZeroMemory(Destination, sizeof(*Destination));
    if (Source->Valid != 0u &&
        agxw_dxgk_pte_address_to_bytes(
            Source->PageAddress, &Destination->page_address) != 0) {
        return FALSE;
    }
    Destination->valid = (uint8_t)Source->Valid;
    Destination->zero = (uint8_t)Source->Zero;
    Destination->cache_coherent = (uint8_t)Source->CacheCoherent;
    Destination->read_only = (uint8_t)Source->ReadOnly;
    Destination->no_execute = (uint8_t)Source->NoExecute;
    Destination->large_page = (uint8_t)Source->LargePage;
    Destination->segment = (uint8_t)Source->Segment;
    Destination->physical_adapter_index =
        (uint8_t)Source->PhysicalAdapterIndex;
    Destination->page_table_page_size =
        (uint8_t)Source->PageTablePageSize;
    return TRUE;
}

UINT AgxwUpdateFlagsValue(
    const DXGK_UPDATEPAGETABLEFLAGS *Flags)
{
    UINT value;

    RtlCopyMemory(&value, Flags, sizeof(value));
    return value;
}

static BOOLEAN AgxwPagingOwnersValidLocked(
    PAGXW_ADAPTER Adapter, HANDLE DeviceHandle, HANDLE AllocationHandle)
{
    PAGXW_DEVICE device = (PAGXW_DEVICE)DeviceHandle;
    struct agxw_allocation_plan plan;

    if (DeviceHandle != NULL &&
        (device->Magic != AGXW_DEVICE_MAGIC ||
         device->Adapter != Adapter)) {
        return FALSE;
    }
    if (AllocationHandle == NULL) {
        /* System page-table commits are allocationless. The MDL/PFN array is
         * sufficient provenance and rejecting this path bugchecks paging. */
        return TRUE;
    }
    return AgxwGetAllocationPagingPlan(Adapter, AllocationHandle, &plan);
}

/* Memory.c owns the standard CPU/GPU source lifetime. */
NTSTATUS AgxwStandardBackingMutationReadyLocked(PAGXW_ADAPTER Adapter, HANDLE Handle);

/* The aperture ledger as core/agxw_paging.c's map plan reads and changes it
 * (FAILURE-MODES-aperture-map.md). DeviceLock is held throughout. */
/* Part 8 (point 2(a)): a ledger entry is Allocation's only when its stamp,
 * recorded at MAP from the allocation's CreateGeneration, is Stamp, the
 * stamp of the allocation Allocation names now. The handle alone never
 * matches again: a recycled address gives a new allocation an old handle.
 * A stamp of 0 (no allocation) matches nothing. A handle that matches with
 * another stamp, a destroyed allocation's entry, is counted. */
BOOLEAN AgxwMappingIsAllocationLocked(
    PAGXW_ADAPTER Adapter, const AGXW_APERTURE_MAPPING *Mapping, HANDLE Allocation, uint64_t Stamp)
{
    if (Allocation == NULL || Mapping->Allocation != Allocation)
        return FALSE;
    if (Stamp != 0u && Mapping->AllocationStamp == Stamp)
        return TRUE;
    (VOID)InterlockedIncrement(&Adapter->PagingLedgerStampMismatches);
    return FALSE;
}

/* Part 8 (P2): the live allocation a ledger entry belongs to, for the
 * owner checks a request asks of it (busy, CPU users): its handle, while
 * that handle names the allocation the entry was made for (the stamp,
 * looked up by value in the live allocation list, so a dead allocation's
 * freed handle is never read), and NULL for an allocationless entry or a
 * dead allocation's, whose handle may name a new allocation at a recycled
 * address. The delta reader's M2: the allocation is the one the MAP's
 * handle resolved to (ResolvedAllocation), so an entry MAPped with an
 * open-allocation handle is its allocation's, live while that allocation
 * is, and its owner checks ask that allocation, never the open node. */
static HANDLE AgxwMappingLiveOwnerLocked(PAGXW_ADAPTER Adapter, const AGXW_APERTURE_MAPPING *Mapping)
{
    if (Mapping->ResolvedAllocation == NULL || Mapping->AllocationStamp == 0u ||
        AgxwAllocationStampByLookupLocked(Adapter, Mapping->ResolvedAllocation) != Mapping->AllocationStamp)
        return NULL;
    return Mapping->ResolvedAllocation;
}

static void AgxwApertureLedgerRead(void *Context, uint32_t Index,
                                   struct agxw_aperture_entry *Out)
{
    const AGXW_APERTURE_MAPPING *mapping =
        &((PAGXW_ADAPTER)Context)->ApertureMappings[Index];

    Out->offset = (uint64_t)mapping->OffsetInPages;
    Out->pages = (uint64_t)mapping->NumberOfPages;
    Out->owner_device = (uint64_t)(ULONG_PTR)mapping->Device;
    Out->owner_allocation = (uint64_t)(ULONG_PTR)mapping->Allocation;
    Out->dummy_page = (uint64_t)mapping->DummyPage.QuadPart;
    Out->in_use = (uint8_t)(mapping->InUse ? 1u : 0u);
    Out->dummy = (uint8_t)(mapping->Dummy ? 1u : 0u);
}

static void AgxwApertureLedgerCopy(void *Context, uint32_t From, uint32_t To)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    adapter->ApertureMappings[To] = adapter->ApertureMappings[From];
    adapter->ApertureMappingCount++;
}

/* A remnant keeps [Offset, Offset + Pages) of itself: it begins further into
 * the allocation by exactly the pages it gave up at its start. */
static void AgxwApertureLedgerKeep(void *Context, uint32_t Index,
                                   uint64_t Offset, uint64_t Pages)
{
    PAGXW_APERTURE_MAPPING mapping =
        &((PAGXW_ADAPTER)Context)->ApertureMappings[Index];

    mapping->AllocationPageOffset += (SIZE_T)Offset - mapping->OffsetInPages;
    mapping->OffsetInPages = (SIZE_T)Offset;
    mapping->NumberOfPages = (SIZE_T)Pages;
}

static void AgxwApertureLedgerRelease(void *Context, uint32_t Index)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    RtlZeroMemory(&adapter->ApertureMappings[Index],
                  sizeof(adapter->ApertureMappings[Index]));
    adapter->ApertureMappingCount--;
}

/* Item 4: after a map or unmap, keep the in-use entries dense in
 * [0, ApertureMappingCount), in order. Nothing holds a slot index across a
 * request: display references, twins and read retention name a mapping by
 * its generation, and the core's plan uses indices within one request. Bound
 * is the walk that request's plan had (no entry lies beyond it). */
static VOID AgxwApertureLedgerCompactLocked(PAGXW_ADAPTER Adapter, ULONG Bound)
{
    ULONG read;
    ULONG write = 0u;

    if (Bound > Adapter->ApertureMappingCapacity)
        Bound = Adapter->ApertureMappingCapacity;
    for (read = 0u; read < Bound; read++) {
        if (!Adapter->ApertureMappings[read].InUse)
            continue;
        if (read != write) {
            Adapter->ApertureMappings[write] = Adapter->ApertureMappings[read];
            RtlZeroMemory(&Adapter->ApertureMappings[read],
                          sizeof(Adapter->ApertureMappings[read]));
        }
        write++;
    }
    Adapter->ApertureMappingCount = write;
}

static VOID AgxwApertureLedger(PAGXW_ADAPTER Adapter,
                               struct agxw_aperture_ledger_ops *Ledger)
{
    /* Item 4: the entries are dense in [0, ApertureMappingCount); the plan
     * walks them and the two free slots after them, never the capacity. */
    Ledger->context = Adapter;
    Ledger->capacity =
        Adapter->ApertureMappingCount + 2u < Adapter->ApertureMappingCapacity
            ? Adapter->ApertureMappingCount + 2u
            : Adapter->ApertureMappingCapacity;
    if ((LONG)Ledger->capacity >
        InterlockedCompareExchange(&Adapter->ApertureLedgerLongestWalk, 0, 0))
        (VOID)InterlockedExchange(
            &Adapter->ApertureLedgerLongestWalk, (LONG)Ledger->capacity);
    Ledger->read = AgxwApertureLedgerRead;
    Ledger->copy = AgxwApertureLedgerCopy;
    Ledger->keep = AgxwApertureLedgerKeep;
    Ledger->release = AgxwApertureLedgerRelease;
}

/* MAP/UNMAP_APERTURE_SEGMENT refusals, one PagingFailureDetail each
 * (FAILURE-MODES-aperture-map.md, the record). All are 200 or more, so no
 * >= 161/181/191 hand-off of the update path can read one as its own. */


















/* A refused map or unmap: its detail, and in the update-shape fields of the
 * failure record (written for UPDATE_PAGE_TABLE otherwise; read them with
 * AgxwPagingFailureOperation 5 or 6) the request and the conflicting entry:
 * StartIndex/EntryCount = the request's first page and pages,
 * AllocationOffset/AllocationSize = the conflicting entry's first page and
 * pages, Mode = 0 none, 1 live, 2 dummy, HasAllocation = the request named an
 * allocation; the other shape fields are zero. Like AgxwCaptureUpdate, an
 * earlier kept refusal (PagingPoisoned) keeps its shape. */
static NTSTATUS AgxwApertureRefuse(PAGXW_ADAPTER Adapter, ULONG Detail, NTSTATUS Status,
                                   SIZE_T Offset, SIZE_T Pages, HANDLE Allocation,
                                   const AGXW_APERTURE_MAPPING *Conflict)
{
    uint64_t conflict_offset = 0u;
    uint64_t conflict_pages = 0u;
    LONG kind = 0;

    (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, (LONG)Detail);
    if (InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0)
        return Status;
    if (Conflict != NULL) {
        conflict_offset = (uint64_t)Conflict->OffsetInPages;
        conflict_pages = (uint64_t)Conflict->NumberOfPages;
        kind = Conflict->Dummy ? 2 : 1;
    }
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFlags, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateLevel, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateStartIndex, (LONG)(ULONG)Offset);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateEntryCount, (LONG)(ULONG)Pages);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationPresent,
                              Allocation != NULL ? 1 : 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateMode, kind);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFirstVaLow, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFirstVaHigh, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationOffsetLow,
                              (LONG)(ULONG)conflict_offset);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationOffsetHigh,
                              (LONG)(ULONG)(conflict_offset >> 32));
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationSizeLow,
                              (LONG)(ULONG)conflict_pages);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationSizeHigh,
                              (LONG)(ULONG)(conflict_pages >> 32));
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePteAddressLow, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePteAddressHigh, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateDriverProtectionLow, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateDriverProtectionHigh, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFirstPteFlagsLow, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFirstPteFlagsHigh, 0);
    return Status;
}

/* OwnerForced (ruling 2): the busy owner did not clear within the bound and
 * the adapter has stopped taking GPU work; its GPU users are no longer asked.
 * The kernel's own CPU users of the pages are always asked: a busy owner
 * gets the revoked mark, so its CPU users drop out, and one still there
 * refuses the request (AGXW_APERTURE_DETAIL_CPU_USER, fatal by design). */
static NTSTATUS AgxwApertureOwnerReadyLocked(
    PAGXW_ADAPTER Adapter, HANDLE Allocation, BOOLEAN OwnerForced,
    ULONG *Detail, ULONG BusyDetail)
{
    NTSTATUS status;

    *Detail = BusyDetail;
    if (OwnerForced) {
        *Detail = AGXW_APERTURE_DETAIL_CPU_USER;
        status = AgxwStandardBackingCpuUserLocked(Adapter, Allocation)
                     ? STATUS_DEVICE_BUSY
                     : STATUS_SUCCESS;
    } else {
        status = AgxwStandardBackingMutationReadyLocked(Adapter, Allocation);
    }
    if (!NT_SUCCESS(status))
        AgxwStandardBackingRevokeCpuUsersLocked(Adapter, Allocation);
    return status;
}

/* A MAP's own argument and range checks (detail 201 when they fail).
 * Part 8 (the delta reader's M3): the MAP's implied unmaps
 * (AgxwApertureMapUnmapDeadLocked) run only after these pass, so a
 * malformed MAP is refused before anything changes. DeviceLock held. */
static BOOLEAN AgxwMapArgumentsValidLocked(PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{
    const SIZE_T pages = Args->MapApertureSegment.NumberOfPages;

    return Args->MapApertureSegment.SegmentId == AGXW_SEGMENT_APERTURE &&
           (Args->MapApertureSegment.Flags.Value & ~0x1u) == 0u && Adapter->AperturePagePfns != NULL &&
           AgxwApertureRangeValid(Adapter, Args->MapApertureSegment.OffsetInPages, pages) &&
           AgxwApertureMdlValid(Args->MapApertureSegment.pMdl, Args->MapApertureSegment.MdlOffset, pages) &&
           AgxwPagingOwnersValidLocked(Adapter, Args->MapApertureSegment.hDevice,
                                       Args->MapApertureSegment.hAllocation);
}

/* The device a MAP names owns the entry: its handle and, N3, its process as
 * of now, so no later lookup reads the device. NULL (the primary, a system
 * mapping) names no owner. DeviceLock held; the MAP validated the device. */
static VOID AgxwApertureRecordOwnerLocked(
    PAGXW_ADAPTER Adapter, PAGXW_APERTURE_MAPPING Mapping, HANDLE Device)
{
    Mapping->Device = Device;
    Mapping->OwnerProcess = Device != NULL ? ((PAGXW_DEVICE)Device)->KmdProcess : NULL;
    Mapping->OwnerProcessOrdinal =
        Mapping->OwnerProcess != NULL ? AgxwProcessOrdinalLocked(Adapter, Mapping->OwnerProcess) : 0u;
}

/* What keeps the MAP from being an exact replay of the live entry it falls
 * on (AGXW_APERTURE_DIFFERS_*, 0: it is one). DeviceLock held. */
static uint32_t AgxwMapReplayDiffersLocked(
    PAGXW_ADAPTER Adapter, const AGXW_APERTURE_MAPPING *Mapping, const DXGKARG_BUILDPAGINGBUFFER *Args)
{
    const HANDLE allocation = Args->MapApertureSegment.hAllocation;
    struct agxw_aperture_identity entry;
    struct agxw_aperture_identity request;
    BOOLEAN same_pages;

    entry.offset = (uint64_t)Mapping->OffsetInPages;
    entry.pages = (uint64_t)Mapping->NumberOfPages;
    entry.device = (uint64_t)(ULONG_PTR)Mapping->Device;
    entry.allocation = (uint64_t)(ULONG_PTR)Mapping->Allocation;
    entry.stamp = Mapping->AllocationStamp;
    entry.flags = Mapping->MapFlags;
    request.offset = (uint64_t)Args->MapApertureSegment.OffsetInPages;
    request.pages = (uint64_t)Args->MapApertureSegment.NumberOfPages;
    request.device = (uint64_t)(ULONG_PTR)Args->MapApertureSegment.hDevice;
    request.allocation = (uint64_t)(ULONG_PTR)allocation;
    request.stamp = AgxwAllocationStampLocked(Adapter, allocation);
    request.flags = Args->MapApertureSegment.Flags.Value;
    if (allocation != NULL && entry.allocation == request.allocation && entry.stamp != request.stamp)
        (VOID)InterlockedIncrement(&Adapter->PagingLedgerStampMismatches);
    same_pages = AgxwApertureSnapshotMatchesLocked(
        Adapter, Args->MapApertureSegment.OffsetInPages, Args->MapApertureSegment.NumberOfPages,
        Args->MapApertureSegment.pMdl, Args->MapApertureSegment.MdlOffset);
    return agxw_aperture_replay_differs(&entry, &request, same_pages ? 1u : 0u);
}

static NTSTATUS AgxwMapApertureSegment(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN OwnerForced)
{
    const SIZE_T offset = Args->MapApertureSegment.OffsetInPages;
    const SIZE_T pages = Args->MapApertureSegment.NumberOfPages;
    PAGXW_APERTURE_MAPPING overlap = NULL;
    struct agxw_aperture_ledger_ops ledger;
    struct agxw_aperture_map_plan plan;
    ULONG index;
    ULONG detail;
    NTSTATUS ownership;
    int result;

    /* Details describe this call only (0: AGXW_UPDATE_DETAIL_NONE). */
    (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 0);
    if (!AgxwMapArgumentsValidLocked(Adapter, Args)) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_MAP_ARGUMENT,
                                  STATUS_INVALID_PARAMETER, offset, pages,
                                  Args->MapApertureSegment.hAllocation, NULL);
    }

    /* The interval decision and the ledger change live in core/agxw_paging.c
     * (host-tested); nothing changes unless the plan returns OK.
     *
     * Rule C (MEMORY-MODEL.md R3; integration/j813-paging-model case c4): an
     * exact replay changes no translation, so it is answered before any owner
     * is asked. A duplicate Map callback is harmless and can occur while VidMm
     * rebuilds a paging buffer or makes its mappings again after a power-down;
     * refusing it because the owner is busy was a refusal of a legal request,
     * which dxgmms2 bugchecks on. It may name another device than the first
     * MAP did (agxw_aperture_replay_differs); the entry then has that owner,
     * as a new mapping would. Its generation stays: display references name
     * the mapping by it, and the pages are the same. Any different overlap
     * would destroy PFN provenance for one of the mappings and is refused
     * atomically. */
    AgxwApertureLedger(Adapter, &ledger);
    result = agxw_aperture_map_plan(&ledger, (uint64_t)offset, (uint64_t)pages, &plan);
    if (result == AGXW_APERTURE_MAP_REPLAY) {
        overlap = &Adapter->ApertureMappings[plan.live_index];
        if (AgxwMapReplayDiffersLocked(Adapter, overlap, Args) == 0u) {
            AgxwApertureRecordOwnerLocked(Adapter, overlap, Args->MapApertureSegment.hDevice);
            return STATUS_SUCCESS;
        }
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_MAP_NOT_REPLAY,
                                  STATUS_INVALID_DEVICE_STATE, offset, pages,
                                  Args->MapApertureSegment.hAllocation, overlap);
    }
    ownership = AgxwApertureOwnerReadyLocked(
        Adapter, Args->MapApertureSegment.hAllocation, OwnerForced, &detail,
        AGXW_APERTURE_DETAIL_MAP_BUSY);
    if (!NT_SUCCESS(ownership))
        return AgxwApertureRefuse(Adapter, detail, ownership, offset,
                                  pages, Args->MapApertureSegment.hAllocation, NULL);
    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING current =
            &Adapter->ApertureMappings[index];

        /* A dummy's pages are VidMm's free space (INVALID in the PFN
         * snapshot, no display reference) and its Allocation may name a
         * destroyed allocation: only a live overlap's owner is asked. */
        if (!current->InUse || current->Dummy ||
            !AgxwApertureRangesOverlap(
                offset, pages, current->OffsetInPages,
                current->NumberOfPages)) {
            continue;
        }
        /* N3: the entry's live allocation, never a dead entry's handle
         * (freed, or a new allocation at its recycled address). */
        ownership = AgxwApertureOwnerReadyLocked(
            Adapter, AgxwMappingLiveOwnerLocked(Adapter, current), OwnerForced, &detail,
            AGXW_APERTURE_DETAIL_MAP_LIVE_BUSY);
        if (!NT_SUCCESS(ownership))
            return AgxwApertureRefuse(Adapter, detail, ownership,
                                      offset, pages, Args->MapApertureSegment.hAllocation,
                                      current);
    }

    if (result == AGXW_APERTURE_MAP_ERR_SLOTS) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_MAP_SLOTS,
                                  STATUS_INSUFFICIENT_RESOURCES, offset, pages,
                                  Args->MapApertureSegment.hAllocation, NULL);
    }
    if (result == AGXW_APERTURE_MAP_ERR_LIVE) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_MAP_LIVE_OVERLAP,
                                  STATUS_INVALID_DEVICE_STATE, offset, pages,
                                  Args->MapApertureSegment.hAllocation,
                                  &Adapter->ApertureMappings[plan.live_index]);
    }
    /* The apply returns without a change on arguments the plan never passes
     * with OK; the slot written below must exist (the damage read's item 2). */
    if (result != AGXW_APERTURE_MAP_OK ||
        plan.new_slot >= Adapter->ApertureMappingCapacity) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_MAP_LEDGER,
                                  STATUS_INVALID_DEVICE_STATE, offset, pages,
                                  Args->MapApertureSegment.hAllocation, NULL);
    }
    /* The full transaction is preflighted. Remnants are published before the
     * new mapping's slot is written, while DeviceLock excludes readers. */
    agxw_aperture_map_apply(&ledger, (uint64_t)offset, (uint64_t)pages, &plan);
    overlap = &Adapter->ApertureMappings[plan.new_slot];
    if (plan.new_slot_fresh) {
        Adapter->ApertureMappingCount++;
    }

    RtlZeroMemory(overlap, sizeof(*overlap));
    overlap->OffsetInPages = offset;
    overlap->NumberOfPages = pages;
    overlap->AllocationPageOffset =
        (SIZE_T)Args->MapApertureSegment.MdlOffset;
    Adapter->ApertureMappingGeneration++;
    if (Adapter->ApertureMappingGeneration == 0u)
        Adapter->ApertureMappingGeneration++;
    overlap->Generation = Adapter->ApertureMappingGeneration;
    overlap->Allocation = Args->MapApertureSegment.hAllocation;
    /* M2: the MAP's own handle, validated live above, read through only here. */
    overlap->ResolvedAllocation = AgxwAllocationResolveLocked(Adapter, Args->MapApertureSegment.hAllocation);
    overlap->AllocationStamp = AgxwAllocationStampLocked(Adapter, Args->MapApertureSegment.hAllocation);
    AgxwApertureRecordOwnerLocked(Adapter, overlap, Args->MapApertureSegment.hDevice);
    overlap->MapFlags = Args->MapApertureSegment.Flags.Value;
    overlap->InUse = TRUE;
    AgxwApertureSnapshotMapLocked(
        Adapter, offset, pages, Args->MapApertureSegment.pMdl,
        Args->MapApertureSegment.MdlOffset);
    AgxwBindProvisionalPageTableShadowsLocked(Adapter);
    /* New pages: the allocation's CPU users may write again. */
    AgxwStandardBackingClearRevokedLocked(
        Adapter, Args->MapApertureSegment.hAllocation);
    AgxwApertureLedgerCompactLocked(Adapter, ledger.capacity);
    return STATUS_SUCCESS;
}

/* Rule A (revoke): heapsort Frames[0..Count) ascending and drop repeats;
 * returns the new count. In place, no allocation. */
ULONG AgxwFramesSortUnique(uint64_t *Frames, ULONG Count)
{
    ULONG start;
    ULONG end;
    ULONG out;
    ULONG index;

    if (Count < 2u)
        return Count;
    for (start = Count / 2u; start-- > 0u;) {
        ULONG root = start;

        for (;;) {
            ULONG child = 2u * root + 1u;
            uint64_t swap;

            if (child >= Count)
                break;
            if (child + 1u < Count && Frames[child] < Frames[child + 1u])
                child++;
            if (Frames[root] >= Frames[child])
                break;
            swap = Frames[root];
            Frames[root] = Frames[child];
            Frames[child] = swap;
            root = child;
        }
    }
    for (end = Count - 1u; end > 0u; end--) {
        uint64_t swap = Frames[0];
        ULONG root = 0u;

        Frames[0] = Frames[end];
        Frames[end] = swap;
        for (;;) {
            ULONG child = 2u * root + 1u;

            if (child >= end)
                break;
            if (child + 1u < end && Frames[child] < Frames[child + 1u])
                child++;
            if (Frames[root] >= Frames[child])
                break;
            swap = Frames[root];
            Frames[root] = Frames[child];
            Frames[child] = swap;
            root = child;
        }
    }
    for (out = 1u, index = 1u; index < Count; index++) {
        if (Frames[index] != Frames[out - 1u])
            Frames[out++] = Frames[index];
    }
    return out;
}

static BOOLEAN AgxwFramesContain(
    const uint64_t *Frames, ULONG Count, uint64_t Frame)
{
    ULONG low = 0u;
    ULONG high = Count;

    while (low < high) {
        ULONG middle = low + (high - low) / 2u;

        if (Frames[middle] == Frame)
            return TRUE;
        if (Frames[middle] < Frame)
            low = middle + 1u;
        else
            high = middle;
    }
    return FALSE;
}

/* Rule A (ruling 1), DeviceLock held. The unmap of aperture pages
 * [First, First + Count) is certain and their PFN snapshot not yet cleared:
 * revoke every valid entry of every live twin that names a 16 KiB frame
 * holding one of those pages, then flush the GPU's translation cache, so the
 * unmap completes with no reachable leaf naming the range. A twin whose
 * recorded frame summary (LeafFrameBloom, kept when its entries are written)
 * shares no bit with the range is skipped; any other live twin is scanned,
 * 2,048 entries, so the work is bounded by the twins in use. A table pointer
 * names a table page, never an aperture page, and is never matched: a twin,
 * or a page the G17 device-VM mapper allocated itself. The process of
 * every twin that lost a leaf is marked, as with a dropped update (its VA
 * space has a hole VidMm does not know about), and the leaves are counted. */
/* Part 4: the adapter is dead until reboot (the GPU off confirmed). */
BOOLEAN AgxwPagingGpuDeadLocked(PAGXW_ADAPTER Adapter)
{
    return InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) != 0 ? TRUE : FALSE;
}
/* Part 4: the GPU off past a class A bound (defined below, with the UPDATE). */

/* The revoke primitive (rule A): every valid entry of
 * every live twin that names one of the sorted, unique 16 KiB frames
 * Frames[0, FrameCount) is zeroed, and the process of each twin that lost
 * one is marked (detail 27) and the event journalled under Operation. The
 * caller flushes. Returns the entries revoked. DeviceLock held. */
static ULONG AgxwRevokeFramesDeferredLocked(
    PAGXW_ADAPTER Adapter, const uint64_t *Frames, ULONG FrameCount,
    UINT Operation, uint64_t JournalVa, PVOID *DeferredShadows)
{
    HANDLE marked[16];
    ULONG marked_count = 0u;
    ULONG revoked = 0u;
    uint64_t range_bloom = 0u;
    ULONG index;

    if (Frames == NULL || FrameCount == 0u || Adapter->PageTableShadows == NULL)
        return 0u;
    for (index = 0u; index < FrameCount; index++)
        range_bloom |= AgxwFrameBloomBit(Frames[index]);
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];
        volatile LONG64 *entries;
        ULONG entry;
        ULONG hit = 0u;
        ULONG seen;

        if (!shadow->InUse || shadow->HardwareCpuAddress == NULL ||
            (shadow->LeafSummaryValid &&
             (shadow->LeafFrameBloom & range_bloom) == 0u))
            continue;
        entries = (volatile LONG64 *)shadow->HardwareCpuAddress;
        for (entry = 0u;
             entry < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); entry++) {
            uint64_t value = (uint64_t)entries[entry];

            if ((value & NTASI_AGX_UAT_PTE_VALID) == 0u ||
                !AgxwFramesContain(Frames, FrameCount,
                                   AgxwUatEntryFrame(value)))
                continue;
            entries[entry] = 0;
            if ((!shadow->LevelRecorded || shadow->TableLevel == 0u) &&
                Adapter->AllocationShadowLookupCount != 0u)
                AgxwShadowUatLeafRefDecDeferredLocked(
                    Adapter, shadow->OwnerProcess, value, DeferredShadows);
            if (shadow->TableLevel == 0u && shadow->LeafBaseState == AGXW_LEAF_BASE_KNOWN)
                AgxwG17TraceLeafEdit(Adapter, shadow, shadow->LeafBaseVa + entry * (uint64_t)NTASI_AGX_UAT_PAGE_SIZE,
                                     1u, 'A', (UCHAR)Operation, NULL, 0u, 0u);
            hit++;
        }
        if (hit == 0u)
            continue;
        if (AgxwNeedsUatTableClean(Adapter))
            AgxwCleanDcachePoc(shadow->HardwareCpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
        revoked += hit;
        for (seen = 0u; seen < marked_count; seen++) {
            if (marked[seen] == shadow->OwnerProcess)
                break;
        }
        if (seen < marked_count)
            continue;
        if (marked_count < RTL_NUMBER_OF(marked))
            marked[marked_count++] = shadow->OwnerProcess;
        /* Item 50+: on AGX3, native TLBI VMALLE1OS (issued by caller) reaches
         * the GPU UAT directly and case-B idle wait already ensured no walked
         * job is in flight over these pages. Zeroing the leaves, bumping UAT
         * mutation generation, and flushing TLB enforces Rule A without
         * permanently poisoning the process with G17DroppedUpdates (VidMm
         * legally issues UNMAP_APERTURE_SEGMENT before UPDATE_PAGE_TABLE on
         * eviction or shared-surface teardown). */
        if (AgxwUsesAgx3Backend(Adapter)) {
            if (shadow->OwnerProcess != NULL) {
                AgxwG17RenderNotePteChangeLocked(Adapter, shadow->OwnerProcess);
                if (AgxwG17RenderProcessWalkedLocked(Adapter, shadow->OwnerProcess))
                    AgxwPagingWalkedChangeLocked(Adapter, shadow->OwnerProcess, AGXW_WALKED_CHANGE_REVOKE);
            }
        } else {
            AgxwG17RenderNoteDroppedLocked(
                Adapter, shadow->OwnerProcess,
                agxw_g17_ddi_drop_where(
                    (uint32_t)Operation, 0u, 0u,
                    AGXW_RULE_A_DETAIL_REVOKED,
                    (uint32_t)AgxwProcessNoteDroppedUpdateLocked(
                        Adapter, shadow->OwnerProcess, 0u,
                        AGXW_RULE_A_DETAIL_REVOKED, (ULONG)Operation, 0u, 0u)),
                STATUS_SUCCESS,
                agxw_g17_ddi_drop_detail(JournalVa, hit, 0u, 0, 0, 0),
                InterlockedIncrement(&Adapter->PagingDroppedUpdates));
        }
    }
    return revoked;
}

static ULONG AgxwRevokeApertureRangeLocked(
    PAGXW_ADAPTER Adapter, SIZE_T First, SIZE_T Count)
{
    uint64_t *frames = Adapter->ApertureRevokeFrames;
    PVOID deferred_shadows = NULL;
    ULONG frame_count = 0u;
    ULONG revoked;
    SIZE_T page;
    ULONG index;

    if (frames == NULL || Adapter->AperturePagePfns == NULL ||
        Adapter->PageTableShadows == NULL)
        return 0u;
    for (page = First; page < First + Count; page++) {
        PFN_NUMBER pfn = Adapter->AperturePagePfns[page];

        if (pfn != AGXW_APERTURE_INVALID_PFN)
            frames[frame_count++] =
                ((uint64_t)pfn << PAGE_SHIFT) >> NTASI_AGX_UAT_PAGE_BITS;
    }
    if (frame_count == 0u)
        return 0u;
    frame_count = AgxwFramesSortUnique(frames, frame_count);
    revoked = AgxwRevokeFramesDeferredLocked(
        Adapter, frames, frame_count,
        (UINT)DXGK_OPERATION_UNMAP_APERTURE_SEGMENT, (uint64_t)First * PAGE_SIZE,
        &deferred_shadows);
    /* Boot 2 (M3; the independent review's M3): the flush is not skipped when
     * nothing was revoked. VidMm may have invalidated the leaves itself (an
     * UPDATE) with its FLUSH_TLB not yet sent; every unmap of mapped pages
     * returns only after the invalidate. */
    KeMemoryBarrier();
    if (AgxwUsesAgx3Backend(Adapter)) {
        /* After the GPU off nothing is left to invalidate, and nothing of
         * the GPU's is touched. */
        if (!AgxwPagingGpuDeadLocked(Adapter))
            AgxwG17RenderNoteFlushTlb(Adapter);
    } else if (Adapter->UserUat.ops.tlbi_asid != NULL) {
        for (index = 0u; index < AGXW_VM_MAX_USER_CONTEXTS; index++)
            Adapter->UserUat.ops.tlbi_asid(
                Adapter->UserUat.ops.context, index + 1u);
    }
    if (deferred_shadows != NULL)
        AgxwShadowReleaseDeferredListLocked(Adapter, deferred_shadows, FALSE, TRUE);
    (VOID)InterlockedExchangeAdd(&Adapter->PagingRevokedLeaves, (LONG)revoked);
    (VOID)InterlockedOr(
        &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
    return revoked;
}

/* Boot 2 (M3; M3-REFERENCE step 2, the coordinator's ruling): the end of a
 * change that removed or replaced Changed valid twin entries of Process's
 * tables (an UPDATE, its drop, a rebuild, COPY): the invalidate, as Linux
 * does inside every unmap, not resting on VidMm's FLUSH_TLB. On G17 the
 * TLBI-all of AgxwG17RenderNoteFlushTlb, the path FLUSH_TLB takes (nothing
 * after the GPU off); counted (PagingChangeFlushes). It does not replace the
 * fallback (case A): its delivery to the GPU is not established. Other
 * backends rely on FLUSH_TLB as before. DeviceLock held. */
/* Item 50 (lifts Boot 2 R3): Boot 183 proved native OS-form TLBI ASIDE1OS and
 * VMALLE1OS reach the G17G UAT directly with zero traps. Walked-process page
 * table changes are still counted (and case-B idle wait + GPU-off-on-hang
 * stays intact), without setting WalkedChangeMarked or refusing future submits.
 * DeviceLock held. */
static VOID AgxwPagingWalkedChangeLocked(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Kind)
{
    AGXW_UNUSED(Process);
    (VOID)InterlockedIncrement(&Adapter->PagingWalkedChanges);
    if (Kind < RTL_NUMBER_OF(Adapter->PagingWalkedChangeKind))
        (VOID)InterlockedIncrement(&Adapter->PagingWalkedChangeKind[Kind]);
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_PART8);
}

VOID AgxwPagingChangeEndLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Kind, ULONG Changed, UINT Operation,
    UINT Level, uint64_t Va)
{
    uint32_t active_context = 0u;
    BOOLEAN needs_flush;

    AGXW_UNUSED(Operation);
    AGXW_UNUSED(Level);
    AGXW_UNUSED(Va);
    if (Changed == 0u)
        return;
    if (!AgxwUsesAgx3Backend(Adapter)) {
        if (Process == NULL)
            AgxwBumpUatMutationGenerationLocked(Adapter);
        AgxwFlushPublishedUserUatProcessLocked(Adapter, Process);
        return;
    }
    if (Process == NULL)
        AgxwBumpUatMutationGenerationLocked(Adapter);
    AgxwG17RenderNotePteChangeLocked(Adapter, Process);
    /* Item 50 (H2):
     * - Process == NULL (multi-owner un-naming, system, COPY): flush active
     *   translations globally (VMALLE1OS).
     * - Process != NULL and currently published in hardware TTBAT[ctx]: flush
     *   that ASID via native TLBI ASIDE1OS(ctx) after dsb sy.
     * - Process != NULL and NOT currently published in hardware TTBAT: skip
     *   immediate TLBI (already flushed at retract and flushed again at next
     *   publish before submit). */
    needs_flush = (Process == NULL) ||
                  AgxwG17RenderProcessPublishedLocked(Adapter, Process, &active_context);
    if (needs_flush) {
        KeMemoryBarrier();
        if (!AgxwPagingGpuDeadLocked(Adapter)) {
            if (Process != NULL && active_context != 0u)
                AgxwG17RenderFlushAsidLocked(Adapter, active_context);
            else
                AgxwG17RenderNoteFlushTlb(Adapter);
        }
        (VOID)InterlockedIncrement(&Adapter->PagingChangeFlushes);
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_PART8);
    }
    if (Process == NULL || !AgxwG17RenderProcessWalkedLocked(Adapter, Process))
        return;
    AgxwPagingWalkedChangeLocked(Adapter, Process, Kind);
}

/* Boot 2 (M3, case B): Process (or, with AnyProcess, any process) is walked
 * (an accepted G17 submit, AgxwG17RenderProcessWalkedLocked) and has work in
 * flight, queued, unproven, faulted, broken or lost
 * (AgxwG17RenderProcessInflightLocked). Never after the GPU off, and never
 * on other backends. DeviceLock held. */
static BOOLEAN AgxwPagingWalkedBusyLocked(PAGXW_ADAPTER Adapter, HANDLE Process, BOOLEAN AnyProcess)
{
    PAGXW_PROCESS process;

    if (!AgxwUsesAgx3Backend(Adapter) || AgxwPagingGpuDeadLocked(Adapter))
        return FALSE;
    if (!AnyProcess)
        return Process != NULL && AgxwG17RenderProcessWalkedLocked(Adapter, Process) &&
               AgxwG17RenderProcessInflightLocked(Adapter, Process);
    for (process = Adapter->ProcessList; process != NULL; process = process->Next) {
        if (AgxwG17RenderProcessWalkedLocked(Adapter, (HANDLE)process) &&
            AgxwG17RenderProcessInflightLocked(Adapter, (HANDLE)process))
            return TRUE;
    }
    return FALSE;
}

/* Boot 2 (M3, case B): a live twin of a walked process with work in flight
 * holds a valid entry naming a 16 KiB frame of the aperture range [First,
 * First + Count): the unmap's change would cut a translation that work may
 * use. The owners are asked once each; the frames are the revoke's own
 * scratch, before the revoke uses it. DeviceLock held. */
static BOOLEAN AgxwRangeWalkedInflightLocked(PAGXW_ADAPTER Adapter, SIZE_T First, SIZE_T Count)
{
    uint64_t *frames = Adapter->ApertureRevokeFrames;
    HANDLE asked[16];
    BOOLEAN busy[16];
    ULONG asked_count = 0u;
    ULONG pfn_count = 0u;
    ULONG extra_shadow_frames = 0u;
    ULONG frame_count = 0u;
    uint64_t range_bloom = 0u;
    SIZE_T page;
    ULONG index;

    if (!AgxwUsesAgx3Backend(Adapter) || AgxwPagingGpuDeadLocked(Adapter) || frames == NULL ||
        Adapter->AperturePagePfns == NULL || Adapter->PageTableShadows == NULL)
        return FALSE;
    for (page = First; page < First + Count; page++) {
        PFN_NUMBER pfn = Adapter->AperturePagePfns[page];

        if (pfn != AGXW_APERTURE_INVALID_PFN)
            frames[pfn_count++] = (uint64_t)pfn;
    }
    if (pfn_count == 0u)
        return FALSE;
    pfn_count = AgxwFramesSortUnique(frames, pfn_count);
    if (Adapter->AllocationShadowLookupCount != 0u) {
        BOOLEAN shadow_write_inflight = FALSE;
        BOOLEAN shadow_overflow = FALSE;
        ULONG spare = (pfn_count < Adapter->AperturePageCount)
                          ? (ULONG)(Adapter->AperturePageCount - pfn_count)
                          : 0u;

        extra_shadow_frames = AgxwCollectShadowBackingFramesForAperturePfnsLocked(
            Adapter, frames, pfn_count,
            spare != 0u ? (frames + pfn_count) : NULL, spare,
            &shadow_write_inflight, &shadow_overflow);
        if (shadow_write_inflight || shadow_overflow)
            return TRUE;
    }
    for (index = 0u; index < pfn_count; index++)
        frames[index] = (frames[index] << PAGE_SHIFT) >> NTASI_AGX_UAT_PAGE_BITS;
    frame_count = AgxwFramesSortUnique(frames, pfn_count + extra_shadow_frames);
    for (index = 0u; index < frame_count; index++)
        range_bloom |= AgxwFrameBloomBit(frames[index]);
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];
        const volatile LONG64 *entries;
        BOOLEAN owner_busy = FALSE;
        ULONG seen;
        ULONG entry;

        if (!shadow->InUse || shadow->HardwareCpuAddress == NULL || shadow->OwnerProcess == NULL ||
            (shadow->LeafSummaryValid && (shadow->LeafFrameBloom & range_bloom) == 0u))
            continue;
        for (seen = 0u; seen < asked_count; seen++) {
            if (asked[seen] == shadow->OwnerProcess)
                break;
        }
        if (seen < asked_count) {
            owner_busy = busy[seen];
        } else {
            owner_busy = AgxwPagingWalkedBusyLocked(Adapter, shadow->OwnerProcess, FALSE);
            if (asked_count < RTL_NUMBER_OF(asked)) {
                asked[asked_count] = shadow->OwnerProcess;
                busy[asked_count++] = owner_busy;
            }
        }
        if (!owner_busy)
            continue;
        entries = (const volatile LONG64 *)shadow->HardwareCpuAddress;
        for (entry = 0u; entry < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); entry++) {
            uint64_t value = (uint64_t)entries[entry];

            if ((value & NTASI_AGX_UAT_PTE_VALID) != 0u &&
                AgxwFramesContain(frames, frame_count, AgxwUatEntryFrame(value)))
                return TRUE;
        }
    }
    return FALSE;
}

static NTSTATUS AgxwUnmapApertureSegment(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN OwnerForced)
{
    const SIZE_T offset = Args->UnmapApertureSegment.OffsetInPages;
    const SIZE_T pages = Args->UnmapApertureSegment.NumberOfPages;
    const uint64_t dummy =
        (uint64_t)Args->UnmapApertureSegment.DummyPage.QuadPart;
    HANDLE unmap_device;
    HANDLE unmap_allocation;
    PAGXW_APERTURE_MAPPING mapping = NULL;
    PAGXW_PAGE_TABLE_TRANSACTION table_transaction = NULL;
    struct agxw_aperture_ledger_ops ledger;
    struct agxw_aperture_map_plan plan;
    ULONG index;
    ULONG detail;
    int result;
    NTSTATUS status;

    /* Details describe this call only (0: AGXW_UPDATE_DETAIL_NONE). */
    (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 0);
    /* The malformed-range refusals stay (class 1). */
    if (Args->UnmapApertureSegment.SegmentId != AGXW_SEGMENT_APERTURE ||
        Adapter->AperturePagePfns == NULL ||
        !AgxwApertureRangeValid(Adapter, offset, pages) ||
        Args->UnmapApertureSegment.DummyPage.QuadPart < 0 ||
        (dummy & (PAGE_SIZE - 1u)) != 0u ||
        dummy >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_UNMAP_ARGUMENT,
                                  STATUS_INVALID_PARAMETER, offset, pages,
                                  Args->UnmapApertureSegment.hAllocation, NULL);
    }
    /* Part 8 (the coordinator's ruling on P2): "An UNMAP is governed by its
     * range. It is never refused for the device or allocation handle it
     * names." A device handle that does not resolve, an allocation handle
     * that does not (a destroyed allocation's: freed memory), or one that is
     * not the allocation of every live entry in the range (NULL over an
     * allocation's entries, another allocation's handle) is counted
     * (PagingUnmapHandleMismatches) and journalled (rule C detail 37), and
     * the range is unmapped as for any UNMAP. Nothing below asks the
     * UNMAP's own handles anything; the dummy records only handles that
     * resolve. Microsoft's page gives NULL only for a DMA buffer
     * (hAllocation) and the primary (hDevice).
     * Neither handle is ever read through (the coordinator's P2 addition):
     * the allocation is looked up by value in the live allocation list
     * (AgxwAllocationStampByLookupLocked). The driver keeps no list of every
     * device (UserDevices holds only devices with a VM), so the device
     * handle is only compared by value with the device each live entry in
     * the range recorded at MAP; a destroyed device named for its own range
     * cannot be told from a live one until such a list exists. */
    {
        const uint64_t stamp =
            AgxwAllocationStampByLookupLocked(Adapter, Args->UnmapApertureSegment.hAllocation);
        const BOOLEAN allocation_resolves =
            Args->UnmapApertureSegment.hAllocation == NULL || stamp != 0u;
        BOOLEAN device_resolves = TRUE;
        BOOLEAN device_seen = FALSE;
        BOOLEAN entries_match = TRUE;
        LONG count;

        for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
            mapping = &Adapter->ApertureMappings[index];
            if (!mapping->InUse || mapping->Dummy ||
                !AgxwApertureRangesOverlap(offset, pages, mapping->OffsetInPages, mapping->NumberOfPages))
                continue;
            if (mapping->AllocationStamp != stamp)
                entries_match = FALSE;
            if (mapping->Device != Args->UnmapApertureSegment.hDevice)
                device_resolves = FALSE;
            else
                device_seen = TRUE;
        }
        unmap_device = device_resolves && device_seen ? Args->UnmapApertureSegment.hDevice : NULL;
        unmap_allocation = allocation_resolves ? Args->UnmapApertureSegment.hAllocation : NULL;
        if (!device_resolves || !allocation_resolves || !entries_match) {
            count = InterlockedIncrement(&Adapter->PagingUnmapHandleMismatches);
            if (count <= 16 || (count & (count - 1)) == 0)
                AgxwG17RenderJournal(
                    Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
                    agxw_g17_ddi_drop_where(
                        (uint32_t)DXGK_OPERATION_UNMAP_APERTURE_SEGMENT, 0u,
                        (device_resolves ? 0u : 1u) | (allocation_resolves ? 0u : 2u) | (entries_match ? 0u : 4u),
                        AGXW_RULE_C_DETAIL_UNMAP_HANDLE_MISMATCH, 0u),
                    agxw_g17_ddi_drop_detail((uint64_t)offset << PAGE_SHIFT, (uint32_t)pages, 0u,
                                             Args->UnmapApertureSegment.hAllocation != NULL, 0, 0));
            (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                                AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
            (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
        }
    }

    /* The interval decision and the ledger change live in core/agxw_paging.c
     * (host-tested); nothing changes unless the plan returns OK. */
    AgxwApertureLedger(Adapter, &ledger);
    result = agxw_aperture_unmap_plan(
        &ledger, (uint64_t)offset, (uint64_t)pages,
        (uint64_t)(ULONG_PTR)Args->UnmapApertureSegment.hDevice,
        (uint64_t)(ULONG_PTR)Args->UnmapApertureSegment.hAllocation,
        (uint64_t)Args->UnmapApertureSegment.DummyPage.QuadPart, &plan);
    if (result == AGXW_APERTURE_UNMAP_NOTHING) {
        /* No entry overlaps the range (dxgkrnl may issue an allocationless
         * detach for system paging state that never acquired a driver
         * allocation; there is no hardware GART to tear down) or an exact
         * replay of the same detach: success, and failing a paging detach is
         * fatal. */
        return STATUS_SUCCESS;
    }
    if (result == AGXW_APERTURE_MAP_ERR_SLOTS) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_UNMAP_SLOTS,
                                  STATUS_INSUFFICIENT_RESOURCES, offset, pages,
                                  Args->UnmapApertureSegment.hAllocation, NULL);
    }
    /* As in the map: the slot written below must exist (item 2). */
    if (result != AGXW_APERTURE_MAP_OK ||
        plan.new_slot >= Adapter->ApertureMappingCapacity) {
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_UNMAP_LEDGER,
                                  STATUS_INVALID_DEVICE_STATE, offset, pages,
                                  Args->UnmapApertureSegment.hAllocation, NULL);
    }
    /* Every live entry the range takes over, whatever its handles (Windows
     * owns the range; FAILURE-MODES-aperture-map.md U4): direct scanout
     * retains its exact durable aperture generation until the display
     * transport retires it, and accepted GPU/CPU work holds a standard
     * primary's pages. A dummy has no pages and its Allocation may name a
     * destroyed allocation: it is not asked. */
    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        mapping = &Adapter->ApertureMappings[index];
        if (!mapping->InUse || mapping->Dummy ||
            !AgxwApertureRangesOverlap(
                offset, pages, mapping->OffsetInPages,
                mapping->NumberOfPages)) {
            continue;
        }
        /* P2: the entry's live allocation, never a new one at a dead
         * entry's recycled handle. */
        status = AgxwApertureOwnerReadyLocked(
            Adapter, AgxwMappingLiveOwnerLocked(Adapter, mapping), OwnerForced, &detail,
            AGXW_APERTURE_DETAIL_UNMAP_LIVE_BUSY);
        if (!NT_SUCCESS(status))
            return AgxwApertureRefuse(Adapter, detail, status,
                                      offset, pages, Args->UnmapApertureSegment.hAllocation,
                                      mapping);
        if (InterlockedCompareExchange(
                &mapping->DisplayReferenceCount, 0, 0) != 0) {
            return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_UNMAP_DISPLAY,
                                      STATUS_DEVICE_BUSY, offset, pages,
                                      Args->UnmapApertureSegment.hAllocation, mapping);
        }
    }
    /* Boot 2 (M3, case B): every allocation, not only standard primaries:
     * a walked process whose twin names the range's pages and has work in
     * flight makes the unmap wait (AgxwApertureRequestOneLocked), and past
     * the bound the confirmed GPU off forces it. */
    if (!OwnerForced && AgxwRangeWalkedInflightLocked(Adapter, offset, pages))
        return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_UNMAP_WALKED_BUSY,
                                  STATUS_DEVICE_BUSY, offset, pages,
                                  Args->UnmapApertureSegment.hAllocation, NULL);
    if (plan.live != 0u) {
        status = AgxwPageTableShadowUnmapPreflightLocked(
            Adapter, offset, pages, &table_transaction);
        if (!NT_SUCCESS(status))
            return AgxwApertureRefuse(Adapter, AGXW_APERTURE_DETAIL_UNMAP_SHADOW, status,
                                      offset, pages, Args->UnmapApertureSegment.hAllocation,
                                      NULL);
        AgxwPageTableTransactionCommitLocked(table_transaction);
        table_transaction = NULL;
        AgxwDetachPageTableShadowsForUnmapLocked(
            Adapter, offset, pages);
    }
    /* The full transaction is preflighted. Remnants are published before the
     * dummy is written, while DeviceLock excludes readers. */
    agxw_aperture_map_apply(&ledger, (uint64_t)offset, (uint64_t)pages, &plan);
    mapping = &Adapter->ApertureMappings[plan.new_slot];
    if (plan.new_slot_fresh) {
        Adapter->ApertureMappingCount++;
    }

    RtlZeroMemory(mapping, sizeof(*mapping));
    mapping->OffsetInPages = offset;
    mapping->NumberOfPages = pages;
    mapping->DummyPage = Args->UnmapApertureSegment.DummyPage;
    mapping->Device = unmap_device;
    mapping->Allocation = unmap_allocation;
    mapping->InUse = TRUE;
    mapping->Dummy = TRUE;
    /* Rule A: every check has passed and nothing below can fail; the PFN
     * snapshot still names the range's pages. */
    (VOID)AgxwRevokeApertureRangeLocked(Adapter, offset, pages);
    if (Adapter->AllocationShadowLookupCount != 0u &&
        Adapter->ApertureRevokeFrames != NULL &&
        Adapter->AperturePagePfns != NULL) {
        uint64_t *pfns = Adapter->ApertureRevokeFrames;
        ULONG pfn_count = 0u;
        SIZE_T page;

        for (page = offset; page < offset + pages; page++) {
            PFN_NUMBER pfn = Adapter->AperturePagePfns[page];

            if (pfn != AGXW_APERTURE_INVALID_PFN)
                pfns[pfn_count++] = (uint64_t)pfn;
        }
        if (pfn_count != 0u) {
            BOOLEAN shadow_overflow = FALSE;
            ULONG cursor_bucket = 0u;

            pfn_count = AgxwFramesSortUnique(pfns, pfn_count);
            do {
                uint64_t shadow_revoke[AGXW_SHADOW_REVOKE_BATCH_CAP];
                PVOID deferred_shadows = NULL;
                ULONG shadow_revoke_count =
                    AgxwRetireShadowsForUnmappedApertureLocked(
                        Adapter, pfns, pfn_count, shadow_revoke,
                        RTL_NUMBER_OF(shadow_revoke), &deferred_shadows,
                        &cursor_bucket, &shadow_overflow);

                if (shadow_revoke_count != 0u) {
                    shadow_revoke_count = AgxwFramesSortUnique(
                        shadow_revoke, shadow_revoke_count);
                    (VOID)AgxwRevokeFramesDeferredLocked(
                        Adapter, shadow_revoke, shadow_revoke_count,
                        (UINT)DXGK_OPERATION_UNMAP_APERTURE_SEGMENT,
                        (uint64_t)offset * PAGE_SIZE, &deferred_shadows);
                    KeMemoryBarrier();
                    if (AgxwUsesAgx3Backend(Adapter)) {
                        if (!AgxwPagingGpuDeadLocked(Adapter))
                            AgxwG17RenderNoteFlushTlb(Adapter);
                    } else if (Adapter->UserUat.ops.tlbi_asid != NULL) {
                        for (index = 0u; index < AGXW_VM_MAX_USER_CONTEXTS; index++)
                            Adapter->UserUat.ops.tlbi_asid(
                                Adapter->UserUat.ops.context, index + 1u);
                    }
                }
                /* Backing pages are freed only AFTER UAT PTE revocation,
                 * PoC cache clean, and GPU TLB invalidation for this batch. */
                if (deferred_shadows != NULL)
                    AgxwShadowReleaseDeferredListLocked(
                        Adapter, deferred_shadows, TRUE, FALSE);
            } while (shadow_overflow);
        }
    }
    AgxwApertureSnapshotUnmapLocked(Adapter, offset, pages);
    AgxwApertureLedgerCompactLocked(Adapter, ledger.capacity);
    return STATUS_SUCCESS;
}

/* Ruling 2: the bound on waiting for a busy owner is the firmware's own job
 * timeout, the longest a job may run before the driver's service faults it:
 * a compute job's install (AGXW_G17_COMPUTE_INSTALL_BUDGET_MS, 1 s) and then
 * its dispatch (AGXW_G17_COMPUTE_DISPATCH_BUDGET_MS, 10 s), each from its
 * doorbell (core/agxw_agx3_compute.h); a render generation after the boot's
 * first has 10 s from publication (core/agxw_agx3_job.c NEXT_WAIT_US). Polled
 * every 10 ms, outside DeviceLock. */
/* Part 3 (detail 217's condition a): the bound of our own CPU users (class
 * B) is our own critical sections, not the GPU's. Each holds DeviceLock for
 * its whole use of the pages (a CDD present: AgxwExecuteCddPresentInternal;
 * the display's fallback copy: AgxwResyncDisplayFallbackBacking; TRANSFER and
 * the aperture VIRTUAL_TRANSFER and VIRTUAL_FILL: BuildPagingBuffer), so this
 * request's reacquisition of DeviceLock after one poll has waited out any of
 * them. One still flagged then has kept its flag past its own exit, or
 * ignores the revoked mark: the wait ends (detail 217, fatal by design). */
#define AGXW_PAGING_CPU_USER_POLLS 1u
C_ASSERT(AGXW_PAGING_OWNER_WAIT_MS ==
         AGXW_G17_COMPUTE_INSTALL_BUDGET_MS +
             AGXW_G17_COMPUTE_DISPATCH_BUDGET_MS);

/* Boot 2 (M3, case B): the longest walked wait, in ms. DeviceLock held. */
static VOID AgxwPagingWalkedWaitNoteLocked(PAGXW_ADAPTER Adapter, ULONGLONG Start)
{
    ULONGLONG now = KeQueryInterruptTime();
    LONG ms = now > Start ? (LONG)((now - Start) / 10000u) : 0;

    if (ms <= 0)
        ms = 1;
    if (ms > InterlockedCompareExchange(&Adapter->PagingWalkedWaitLongestMs, 0, 0))
        (VOID)InterlockedExchange(&Adapter->PagingWalkedWaitLongestMs, ms);
}

/* Boot 2 (M3, case B; the coordinator's ruling): DeviceLock held on entry
 * and on return (*LockHeld says so). Before an UPDATE or COPY that may
 * remove or replace a valid entry of Process's tables (COPY: AnyProcess),
 * wait at PASSIVE outside DeviceLock in 10 ms polls while a walked process
 * has work in flight. The check is made under DeviceLock immediately before
 * the return, so the change follows it with the lock held (a submit runs
 * under DeviceLock too). Past the bound (the firmware's job timeout, 11 s)
 * the GPU is taken off, confirmed, and the change goes on; an off not
 * confirmed fails the request (detail 198, the one stop). Counted: waits,
 * the longest, the offs. */
NTSTATUS AgxwPagingWalkedIdleWaitLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process, BOOLEAN AnyProcess, UINT Operation, BOOLEAN *LockHeld)
{
    ULONGLONG start = 0u;
    ULONGLONG deadline = 0u;
    BOOLEAN waited = FALSE;
    NTSTATUS status = STATUS_SUCCESS;

    for (;;) {
        ULONGLONG now;
        LARGE_INTEGER interval;

        if (!AgxwPagingWalkedBusyLocked(Adapter, Process, AnyProcess))
            break;
        now = KeQueryInterruptTime();
        if (!waited) {
            waited = TRUE;
            start = now;
            deadline = now + AgxwPagingOwnerWait100nsLocked(Adapter);
            (VOID)InterlockedIncrement(&Adapter->PagingWalkedWaits);
        } else {
            ULONGLONG allowed = AgxwPagingOwnerWait100nsLocked(Adapter);
            if (start + allowed > deadline)
                deadline = start + allowed;
        }
        if (now >= deadline) {
            status = AgxwPagingGpuOffLocked(Adapter, Operation);
            if (NT_SUCCESS(status))
                (VOID)InterlockedIncrement(&Adapter->PagingWalkedWaitOffs);
            break;
        }
        if (AgxwUsesAgx3Backend(Adapter)) {
            AgxwG17RenderPrepareIdleWaitLocked(Adapter);
            AgxwPagingUnlock(Adapter);
            *LockHeld = FALSE;
            AgxwG17RenderWaitIdleEvent(Adapter, -10000ll); /* event-driven, 1 ms cap */
        } else {
            interval.QuadPart = -(LONGLONG)AGXW_PAGING_OWNER_POLL_MS * 10000;
            AgxwPagingUnlock(Adapter);
            *LockHeld = FALSE;
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
        }
        AgxwPagingLock(Adapter);
        *LockHeld = TRUE;
        if (!AgxwPagingAdapterReady(Adapter)) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
    }
    if (waited) {
        AgxwPagingWalkedWaitNoteLocked(Adapter, start);
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_PART8);
    }
    return status;
}


static NTSTATUS AgxwApertureOperationLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN OwnerForced)
{
    return Args->Operation == DXGK_OPERATION_MAP_APERTURE_SEGMENT
               ? AgxwMapApertureSegment(Adapter, Args, OwnerForced)
               : AgxwUnmapApertureSegment(Adapter, Args, OwnerForced);
}

/* The unmap was refused only because the display holds a live entry. */
static BOOLEAN AgxwApertureDisplayHeldLocked(
    PAGXW_ADAPTER Adapter, NTSTATUS Status)
{
    return Status == STATUS_DEVICE_BUSY &&
                   InterlockedCompareExchange(
                       &Adapter->PagingFailureDetail, 0, 0) ==
                       (LONG)AGXW_APERTURE_DETAIL_UNMAP_DISPLAY
               ? TRUE
               : FALSE;
}

/* Ruling 2: a kernel CPU user of any owner the request touches is still
 * there (the map's allocation, every live entry the range overlaps). */
static BOOLEAN AgxwApertureCpuUsersRemainLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{
    const BOOLEAN map =
        Args->Operation == DXGK_OPERATION_MAP_APERTURE_SEGMENT ? TRUE : FALSE;
    const SIZE_T offset = map ? Args->MapApertureSegment.OffsetInPages
                              : Args->UnmapApertureSegment.OffsetInPages;
    const SIZE_T pages = map ? Args->MapApertureSegment.NumberOfPages
                             : Args->UnmapApertureSegment.NumberOfPages;
    ULONG index;

    if (map && AgxwStandardBackingCpuUserLocked(
                   Adapter, Args->MapApertureSegment.hAllocation))
        return TRUE;
    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];

        if (mapping->InUse && !mapping->Dummy &&
            AgxwApertureRangesOverlap(offset, pages, mapping->OffsetInPages,
                                      mapping->NumberOfPages) &&
            AgxwStandardBackingCpuUserLocked(Adapter, AgxwMappingLiveOwnerLocked(Adapter, mapping)))
            return TRUE;
    }
    return FALSE;
}

/* The map or unmap was refused only because an owner is busy. */
static BOOLEAN AgxwApertureOwnerBusyLocked(
    PAGXW_ADAPTER Adapter, NTSTATUS Status)
{
    LONG detail =
        InterlockedCompareExchange(&Adapter->PagingFailureDetail, 0, 0);

    return Status == STATUS_DEVICE_BUSY &&
                   (detail == (LONG)AGXW_APERTURE_DETAIL_MAP_BUSY ||
                    detail == (LONG)AGXW_APERTURE_DETAIL_MAP_LIVE_BUSY ||
                    detail == (LONG)AGXW_APERTURE_DETAIL_UNMAP_LIVE_BUSY ||
                    detail == (LONG)AGXW_APERTURE_DETAIL_UNMAP_WALKED_BUSY)
               ? TRUE
               : FALSE;
}

/* Ruling 3: how long the flip worker may take to move scan-out off a range
 * (its own wait for the switch is one frame) and remove the range from the
 * display's translation. That work is ours (class B): past this bound the
 * unmap does not complete. */
/* AGXW_PAGING_DISPLAY_REMOVAL_WAIT_MS is defined in AppleAgxWddmPagingInternal.h. */

/* DeviceLock held on entry and on return (*LockHeld says so). A map or unmap
 * that is refused only because an owner is busy (ruling 2) or the display
 * holds the range (ruling 3) is waited for at PASSIVE outside DeviceLock and
 * re-run from its arguments after each wait, so nothing decided before the
 * unlock is kept.
 *
 * There are two kinds of user and no third. Class A is a device we cut off by
 * removing its translation: the GPU through the twins, the display through
 * its DART. Class B is our own code, which must leave. A busy owner's GPU
 * use is waited for up to the firmware's job timeout and then forced: the
 * adapter stops taking GPU work and an unmap revokes its leaves and flushes;
 * its kernel CPU users are never forced (detail 217). The display is never
 * forced past: the range is revoked for it (no new flip takes it), the flip
 * worker moves scan-out off it and removes it from the display's translation
 * whether or not the switch was acknowledged, and the unmap completes only
 * once the display holds nothing of the range; if our worker has not done
 * that within its bound the unmap fails (fatal by design).
 * Part 8 (N2): this is one request's own loop (AgxwApertureRequestOneLocked);
 * AgxwApertureRequestLocked, below, first has a MAP unmap every dead
 * allocation's live entry over its range (AgxwApertureMapUnmapDeadLocked),
 * each through this loop, then runs the MAP through it, planned from the
 * ledger as it then stands. No path recurses. */
static NTSTATUS AgxwApertureRequestOneLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN *LockHeld);

/* Part 8 (N2; the coordinator's ruling): "A live entry whose allocation is
 * dead (its stamp names no live allocation) never blocks a MAP." Every such
 * entry over the MAP's range (its stamp nonzero and not the stamp its
 * allocation's value names in the live allocation list,
 * AgxwAllocationStampByLookupLocked; the allocation is the one its MAP's
 * handle resolved to, ResolvedAllocation (M2); allocationless entries and
 * dummies are never dead) is unmapped first by the UNMAP path itself, inside the same
 * request: one UNMAP per entry through AgxwApertureRequestOneLocked, naming
 * the entry's own range, device and allocation as recorded (P2 never reads
 * through them) and no dummy page, with that UNMAP's revoke, flush, waits,
 * bounds and failure (its record, returned). Each is counted
 * (PagingMapDeadEntriesUnmapped) and journalled (rule C detail 38). The
 * ledger is looked at again from the start each round, since an UNMAP's
 * wait releases DeviceLock; the MAP's own plan is made only after the last.
 * A live allocation's entry that is not an exact replay stays refused.
 * The coordinator's ruling on DestroyPending: an entry whose allocation
 * Windows has destroyed but whose destroy we deferred (DestroyPending, read
 * from the live allocation found by value with the entry's stamp,
 * AgxwAllocationDestroyPendingByLookupLocked) is taken the same way and
 * counted on its own (PagingMapDestroyPendingUnmapped); the UNMAP path's
 * owner checks still see that allocation live, so its busy owner and CPU
 * users are waited out on their bounds as for any UNMAP. The pending
 * destroy's later retire never touches the ledger: the entries are dummies.
 * The delta reader's M3: nothing is unmapped for a MAP whose own argument
 * and range checks fail (AgxwMapArgumentsValidLocked); the MAP then refuses
 * itself with detail 201 and nothing has changed. An implied UNMAP that
 * fails leaves the request's record as BuildPagingBuffer writes it
 * (operation 5, the MAP, with the UNMAP's 21x detail) and its own journal
 * line here (detail 38, flags 2, the UNMAP's status), which tells it apart.
 * DeviceLock held on entry and on return. */
static NTSTATUS AgxwApertureMapUnmapDeadLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args, BOOLEAN *LockHeld)
{
    const SIZE_T offset = Args->MapApertureSegment.OffsetInPages;
    const SIZE_T pages = Args->MapApertureSegment.NumberOfPages;
    DXGKARG_BUILDPAGINGBUFFER unmap;
    ULONG round;

    if (Adapter->ApertureMappings == NULL || !AgxwMapArgumentsValidLocked(Adapter, Args))
        return STATUS_SUCCESS;                      /* the MAP refuses it itself, nothing changed */
    RtlZeroMemory(&unmap, sizeof(unmap));
    unmap.Operation = DXGK_OPERATION_UNMAP_APERTURE_SEGMENT;
    unmap.hSystemContext = Args->hSystemContext;
    for (round = 0u; round <= Adapter->ApertureMappingCapacity; round++) {
        PAGXW_APERTURE_MAPPING dead = NULL;
        BOOLEAN pending = FALSE;
        ULONG index;
        LONG count;
        NTSTATUS status;

        for (index = 0u; dead == NULL && index < Adapter->ApertureMappingCount; index++) {
            PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];

            if (!mapping->InUse || mapping->Dummy || mapping->AllocationStamp == 0u ||
                !AgxwApertureRangesOverlap(offset, pages, mapping->OffsetInPages, mapping->NumberOfPages))
                continue;
            if (AgxwAllocationStampByLookupLocked(Adapter, mapping->ResolvedAllocation) !=
                mapping->AllocationStamp) {
                dead = mapping;
            } else if (AgxwAllocationDestroyPendingByLookupLocked(
                           Adapter, mapping->ResolvedAllocation, mapping->AllocationStamp)) {
                dead = mapping;
                pending = TRUE;
            }
        }
        if (dead == NULL)
            return STATUS_SUCCESS;
        RtlZeroMemory(&unmap.UnmapApertureSegment, sizeof(unmap.UnmapApertureSegment));
        unmap.UnmapApertureSegment.hDevice = dead->Device;
        /* Boot 2 (K5): the allocation the entry resolved to at MAP (M2), not
         * a recorded open handle no live allocation has, so the implied
         * UNMAP is no handle mismatch. */
        unmap.UnmapApertureSegment.hAllocation =
            dead->ResolvedAllocation != NULL ? dead->ResolvedAllocation : dead->Allocation;
        unmap.UnmapApertureSegment.SegmentId = AGXW_SEGMENT_APERTURE;
        unmap.UnmapApertureSegment.OffsetInPages = dead->OffsetInPages;
        unmap.UnmapApertureSegment.NumberOfPages = dead->NumberOfPages;
        status = AgxwApertureRequestOneLocked(Adapter, &unmap, LockHeld);
        if (!NT_SUCCESS(status)) {
            AgxwG17RenderJournal(
                Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, status,
                agxw_g17_ddi_drop_where((uint32_t)DXGK_OPERATION_MAP_APERTURE_SEGMENT, 0u, pending ? 3u : 2u,
                                        AGXW_RULE_C_DETAIL_MAP_DEAD_ENTRY_UNMAPPED, 0u),
                agxw_g17_ddi_drop_detail((uint64_t)unmap.UnmapApertureSegment.OffsetInPages << PAGE_SHIFT,
                                         (uint32_t)unmap.UnmapApertureSegment.NumberOfPages, 0u,
                                         unmap.UnmapApertureSegment.hAllocation != NULL, 0, 0));
            return status;
        }
        count = InterlockedIncrement(pending ? &Adapter->PagingMapDestroyPendingUnmapped
                                             : &Adapter->PagingMapDeadEntriesUnmapped);
        if (count <= 16 || (count & (count - 1)) == 0)
            AgxwG17RenderJournal(
                Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
                agxw_g17_ddi_drop_where((uint32_t)DXGK_OPERATION_MAP_APERTURE_SEGMENT, 0u, pending ? 1u : 0u,
                                        AGXW_RULE_C_DETAIL_MAP_DEAD_ENTRY_UNMAPPED, 0u),
                agxw_g17_ddi_drop_detail((uint64_t)unmap.UnmapApertureSegment.OffsetInPages << PAGE_SHIFT,
                                         (uint32_t)unmap.UnmapApertureSegment.NumberOfPages, 0u,
                                         unmap.UnmapApertureSegment.hAllocation != NULL, 0, 0));
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                            AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
        (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    }
    return STATUS_SUCCESS;
}

/* One MAP or UNMAP, as BuildPagingBuffer sends it: a MAP first unmaps the
 * dead allocations' entries over its range (N2), then each goes through its
 * own wait loop. */
NTSTATUS AgxwApertureRequestLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN *LockHeld)
{
    if (Args->Operation == DXGK_OPERATION_MAP_APERTURE_SEGMENT) {
        NTSTATUS status = AgxwApertureMapUnmapDeadLocked(Adapter, Args, LockHeld);

        if (!NT_SUCCESS(status))
            return status;
    }
    return AgxwApertureRequestOneLocked(Adapter, Args, LockHeld);
}

static NTSTATUS AgxwApertureRequestOneLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN *LockHeld)
{
    BOOLEAN owner_forced = FALSE;
    BOOLEAN display_revoked = FALSE;
    BOOLEAN walked_wait = FALSE;
    ULONG cpu_user_polls = 0u;
    ULONGLONG owner_start = 0u;
    ULONGLONG owner_deadline = 0u;
    ULONGLONG display_deadline = 0u;
    ULONGLONG walked_start = 0u;
    NTSTATUS status = AgxwApertureOperationLocked(Adapter, Args, FALSE);

    for (;;) {
        const BOOLEAN owner = AgxwApertureOwnerBusyLocked(Adapter, status);
        const BOOLEAN display =
            !owner && AgxwApertureDisplayHeldLocked(Adapter, status);
        ULONGLONG now;
        LARGE_INTEGER interval;

        if ((!owner && !display) || (owner && owner_forced))
            break;
        now = KeQueryInterruptTime();
        if (owner) {
            /* Class B: a CPU user that outlasts its bound ends the wait
             * now: the forced attempt refuses it (217) before anything
             * changes, whatever the GPU's bound still allows. */
            if (AgxwApertureCpuUsersRemainLocked(Adapter, Args)) {
                if (cpu_user_polls >= AGXW_PAGING_CPU_USER_POLLS) {
                    owner_forced = TRUE;
                    status = AgxwApertureOperationLocked(Adapter, Args, TRUE);
                    continue;
                }
                cpu_user_polls++;
            } else if (AgxwPagingGpuDeadLocked(Adapter)) {
                /* Part 4: the adapter is dead, so no GPU user exists: the
                 * request goes through its normal path at once. */
                owner_forced = TRUE;
                status = AgxwApertureOperationLocked(Adapter, Args, TRUE);
                continue;
            }
            if (owner_deadline == 0u) {
                owner_start = now;
                owner_deadline = now + AgxwPagingOwnerWait100nsLocked(Adapter);
                (VOID)InterlockedIncrement(&Adapter->PagingOwnerWaits);
            } else {
                ULONGLONG allowed = AgxwPagingOwnerWait100nsLocked(Adapter);
                if (owner_start + allowed > owner_deadline)
                    owner_deadline = owner_start + allowed;
            }
            /* Boot 2 (M3, case B): a walked process's work in flight. */
            if (!walked_wait &&
                InterlockedCompareExchange(&Adapter->PagingFailureDetail, 0, 0) ==
                    (LONG)AGXW_APERTURE_DETAIL_UNMAP_WALKED_BUSY) {
                walked_wait = TRUE;
                walked_start = now;
                (VOID)InterlockedIncrement(&Adapter->PagingWalkedWaits);
            }
            if (now >= owner_deadline) {
                /* The owner did not clear (a quarantined primary keeps its
                 * references for the boot). Only the GPU as user may be
                 * forced, and only with no kernel CPU user left (each dropped
                 * out at the revoked mark). On G17 the GPU is taken off
                 * (part 4: AgxwPagingGpuOffLocked), and the request then goes
                 * through its normal path; an off not confirmed fails it,
                 * nothing applied. Other backends stop taking GPU work
                 * (PagingPoisoned), and an unmap revokes its leaves and
                 * flushes before completing. A kernel CPU user still there
                 * makes the forced attempt refuse (detail 217) before
                 * anything changes: fatal by design. */
                if (!AgxwApertureCpuUsersRemainLocked(Adapter, Args)) {
                    if (AgxwUsesAgx3Backend(Adapter)) {
                        status = AgxwPagingGpuOffLocked(Adapter, (UINT)Args->Operation);
                        if (!NT_SUCCESS(status))
                            break;
                        if (walked_wait)
                            (VOID)InterlockedIncrement(&Adapter->PagingWalkedWaitOffs);
                    } else {
                        (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
                    }
                    (VOID)InterlockedIncrement(
                        &Adapter->PagingOwnerWaitTimeouts);
                }
                owner_forced = TRUE;
                status = AgxwApertureOperationLocked(Adapter, Args, TRUE);
                continue;
            }
            interval.QuadPart =
                -(LONGLONG)AGXW_PAGING_OWNER_POLL_MS * 10000;
        } else {
            if (!display_revoked) {
                /* (1) no new flip takes the range; (2)-(3) the flip worker
                 * moves scan-out off it and removes it from the display's
                 * translation, whether or not the switch is acknowledged. */
                AgxwDisplayRevokeApertureRangeLocked(
                    Adapter, Args->UnmapApertureSegment.OffsetInPages,
                    Args->UnmapApertureSegment.NumberOfPages);
                AgxwDisplayRequestApertureRemoval(Adapter);
                (VOID)InterlockedIncrement(&Adapter->PagingDisplayRemovals);
                display_revoked = TRUE;
                display_deadline =
                    now + (ULONGLONG)AGXW_PAGING_DISPLAY_REMOVAL_WAIT_MS *
                              10000u;
            }
            if (now >= display_deadline ||
                AgxwDisplayApertureRemovalState(Adapter) == 3)
                break; /* not removed, or not confirmed: the refusal stands */
            interval.QuadPart = -10000; /* 1 ms */
        }
        if ((walked_wait || (owner && !AgxwApertureCpuUsersRemainLocked(Adapter, Args))) &&
            AgxwUsesAgx3Backend(Adapter)) {
            AgxwG17RenderPrepareIdleWaitLocked(Adapter);
            AgxwPagingUnlock(Adapter);
            *LockHeld = FALSE;
            AgxwG17RenderWaitIdleEvent(Adapter, -10000ll); /* event-driven, 1 ms cap */
        } else if (display) {
            AgxwPagingUnlock(Adapter);
            *LockHeld = FALSE;
            AgxwDisplayWaitApertureRemoval(Adapter, -10000ll); /* event-driven, 1 ms cap */
        } else {
            AgxwPagingUnlock(Adapter);
            *LockHeld = FALSE;
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
        }
        AgxwPagingLock(Adapter);
        *LockHeld = TRUE;
        if (!AgxwPagingAdapterReady(Adapter)) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        status = AgxwApertureOperationLocked(Adapter, Args, owner_forced);
    }
    /* (4) the unmap completed, or it stands refused; the range is the
     * display's to take again either way. */
    if (display_revoked)
        AgxwDisplayEndApertureRevokeLocked(Adapter);
    if (walked_wait && *LockHeld) {
        AgxwPagingWalkedWaitNoteLocked(Adapter, walked_start);
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_PART8);
    }
    if (NT_SUCCESS(status) && *LockHeld)
        AgxwBumpUatMutationGenerationLocked(Adapter);
    return status;
}

/* Part 8 (the coordinator's ruling on P1): what DestroyAllocation does with
 * the ledger for boot 178. It never fails and never unmaps (the purge,
 * AgxwApertureUnmapDestroyedAllocationLocked, is boot 2's). Every live entry
 * still carrying the allocation's stamp is counted, entries and pages, and
 * journalled as "allocation destroyed while still mapped" (rule C detail
 * 36, the entries in the where's count). The entries stay live with a stamp
 * no allocation has any more: no lookup matches them (point 2(a)), and
 * VidMm's own UNMAP of the range unmaps them whatever handle it names (P2).
 * DeviceLock held. */
_Use_decl_annotations_
VOID AgxwApertureNoteDestroyedAllocationLocked(PAGXW_ADAPTER Adapter, uint64_t Stamp)
{
    uint64_t first_offset = 0u;
    LONG entries = 0;
    LONG pages = 0;
    ULONG index;

    if (Adapter == NULL || Stamp == 0u || Adapter->ApertureMappings == NULL)
        return;
    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        const AGXW_APERTURE_MAPPING *mapping = &Adapter->ApertureMappings[index];

        if (!mapping->InUse || mapping->Dummy || mapping->AllocationStamp != Stamp)
            continue;
        if (entries == 0)
            first_offset = (uint64_t)mapping->OffsetInPages;
        entries++;
        pages += (LONG)mapping->NumberOfPages;
    }
    if (entries == 0)
        return;
    (VOID)InterlockedAdd(&Adapter->PagingDestroyedMappedEntries, entries);
    (VOID)InterlockedAdd(&Adapter->PagingDestroyedMappedPages, pages);
    AgxwG17RenderJournal(
        Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
        agxw_g17_ddi_drop_where((uint32_t)DXGK_OPERATION_UNMAP_APERTURE_SEGMENT, 0u, 0u,
                                AGXW_RULE_C_DETAIL_DESTROYED_MAPPED, (uint32_t)entries),
        agxw_g17_ddi_drop_detail(first_offset << PAGE_SHIFT, (uint32_t)pages, 0u, 1, 0, 0));
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                        AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
    (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
}


/* Part 8 (point 2(b)): DestroyAllocation's purge. Not called since the
 * coordinator's ruling on P1 (boot 2's list: "the purge at destroy, with P1
 * settled"); kept with its cases. As written it ran first under DeviceLock
 * in AgxwDestroyAllocationSingle, before the allocation's memory was
 * freed. Every live ledger entry carrying the allocation's stamp
 * (whatever handle it recorded) is unmapped by the UNMAP path itself, one
 * UNMAP per entry through AgxwApertureRequestLocked, as BuildPagingBuffer
 * sends VidMm's: the same readiness gate, waits, bounds, revoke, flush and
 * marks, and the same failure (the fail-closed record, whose status is
 * returned: where an UNMAP would end in the one stop, so does this). The
 * UNMAP names the entry's device, range and handle, and no dummy page: the
 * dummy it leaves gives no address (AgxwResolveGpuPhysicalAddressLocked),
 * and VidMm's own later UNMAP of the range replaces it, finding nothing left
 * to revoke. Each UNMAP's waits release DeviceLock, so the ledger is looked
 * at again from the start each round; each successful UNMAP ends at least
 * one entry, so the rounds are bounded by the ledger's capacity. Counted
 * and journalled as "allocation destroyed while still mapped"
 * (PagingDestroyedMappedEntries, PagingDestroyedMappedPages; rule C detail
 * 36, the entries in the where's count). DeviceLock held on entry and on
 * return. */
_Use_decl_annotations_
NTSTATUS AgxwApertureUnmapDestroyedAllocationLocked(
    PAGXW_ADAPTER Adapter, HANDLE Allocation, uint64_t Stamp)
{
    DXGKARG_BUILDPAGINGBUFFER args;
    uint64_t first_offset = 0u;
    LONG entries = 0;
    LONG pages = 0;
    ULONG round;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Allocation == NULL || Stamp == 0u || Adapter->ApertureMappings == NULL)
        return STATUS_SUCCESS;
    RtlZeroMemory(&args, sizeof(args));
    args.Operation = DXGK_OPERATION_UNMAP_APERTURE_SEGMENT;
    for (round = 0u; round <= Adapter->ApertureMappingCapacity; round++) {
        PAGXW_APERTURE_MAPPING found = NULL;
        BOOLEAN held = TRUE;
        ULONG index;

        for (index = 0u; found == NULL && index < Adapter->ApertureMappingCount; index++) {
            PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];

            if (mapping->InUse && !mapping->Dummy && mapping->AllocationStamp == Stamp)
                found = mapping;
        }
        if (found == NULL)
            break;
        RtlZeroMemory(&args.UnmapApertureSegment, sizeof(args.UnmapApertureSegment));
        args.UnmapApertureSegment.hDevice = found->Device;
        args.UnmapApertureSegment.hAllocation = found->Allocation;
        args.UnmapApertureSegment.SegmentId = AGXW_SEGMENT_APERTURE;
        args.UnmapApertureSegment.OffsetInPages = found->OffsetInPages;
        args.UnmapApertureSegment.NumberOfPages = found->NumberOfPages;
        if (entries == 0)
            first_offset = (uint64_t)found->OffsetInPages;
        entries++;
        pages += (LONG)found->NumberOfPages;
        /* BuildPagingBuffer's own gate, then its UNMAP. */
        status = AgxwPagingAdapterReady(Adapter)
                     ? AgxwApertureRequestLocked(Adapter, &args, &held)
                     : STATUS_DEVICE_NOT_READY;
        if (!held)
            AgxwPagingLock(Adapter);
        if (!NT_SUCCESS(status)) {
            status = AgxwPagingFailClosed(Adapter, &args, status, FALSE);
            break;
        }
    }
    if (entries == 0)
        return status;
    (VOID)InterlockedAdd(&Adapter->PagingDestroyedMappedEntries, entries);
    (VOID)InterlockedAdd(&Adapter->PagingDestroyedMappedPages, pages);
    AgxwG17RenderJournal(
        Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, status,
        agxw_g17_ddi_drop_where((uint32_t)DXGK_OPERATION_UNMAP_APERTURE_SEGMENT, 0u, 0u,
                                AGXW_RULE_C_DETAIL_DESTROYED_MAPPED, (uint32_t)entries),
        agxw_g17_ddi_drop_detail(first_offset << PAGE_SHIFT, (uint32_t)pages, 0u, 1, 0, 0));
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                        AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
    (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    return status;
}

/* 0.1.966.12: O(slabs) (~16 slabs) lookup from a hardware twin's CPU address
 * (already cached in ntasi_agx_uat_walk_cache_entry.l3_base) to its owning
 * AGXW_PAGE_TABLE_SHADOW. DeviceLock held. */
PAGXW_PAGE_TABLE_SHADOW AgxwFindPageTableShadowByHardwareCpuLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint64_t HardwareCpu)
{
    PAGXW_PAGE_TABLE_TWIN_RESERVE reserve;
    ULONG slab_index;
    ULONG_PTR addr;

    if (Adapter == NULL || HardwareCpu == 0u ||
        Adapter->PageTableTwinReserveRecords == NULL)
        return NULL;
    reserve = (PAGXW_PAGE_TABLE_TWIN_RESERVE)Adapter->PageTableTwinReserveRecords;
    addr = (ULONG_PTR)HardwareCpu;
    for (slab_index = 0u; slab_index < AGXW_PAGE_TABLE_TWIN_SLAB_COUNT;
         slab_index++) {
        const AGXW_PAGE_TABLE_TWIN_SLAB *slab = &reserve->Slabs[slab_index];
        ULONG_PTR base;
        SIZE_T bytes;

        if (slab->AlignedCpuAddress == NULL || slab->TwinCount == 0u)
            continue;
        base = (ULONG_PTR)slab->AlignedCpuAddress;
        bytes = (SIZE_T)slab->TwinCount * (SIZE_T)AGXW_PAGE_SIZE;
        if (addr >= base && (addr - base) < bytes) {
            ULONG offset = (ULONG)((addr - base) / (SIZE_T)AGXW_PAGE_SIZE);
            ULONG rec_idx = slab->FirstTwinIndex + offset;

            if (rec_idx < AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY &&
                reserve->Records[rec_idx].State == AGXW_PAGE_TABLE_TWIN_LIVE) {
                return reserve->Records[rec_idx].OwnerShadow;
            }
            return NULL;
        }
    }
    return NULL;
}

