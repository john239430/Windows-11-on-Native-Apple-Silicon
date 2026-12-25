/* SPDX-License-Identifier: MIT */
#include "AppleAgxWddmMemoryInternal.h"

ULONG AgxwMemoryShadowLookupBucket(
    const AGXW_ADAPTER *Adapter, uint64_t PhysicalAddress)
{
    uint64_t page = PhysicalAddress >> NTASI_AGX_BO_UAT_PAGE_SHIFT;

    return (ULONG)((page ^ (page >> 17) ^ (page >> 37)) &
                   (Adapter->AllocationShadowLookupCapacity - 1u));
}

static SIZE_T AgxwMemoryLeafMdlStride(VOID)
{
    SIZE_T bytes = sizeof(MDL) +
        (SIZE_T)NTASI_AGX_BO_SHADOW_MAX_SUBPAGES * sizeof(PFN_NUMBER);

    return ALIGN_UP_BY(bytes, MEMORY_ALLOCATION_ALIGNMENT);
}

static BOOLEAN AgxwBackingPoolCacheClass(
    PAGXW_ADAPTER Adapter, MEMORY_CACHING_TYPE CacheType,
    ULONG *ZoneFirstPage, ULONG *ZonePageCount, PUCHAR *ZoneData)
{
    if (Adapter == NULL || ZoneFirstPage == NULL || ZonePageCount == NULL ||
        ZoneData == NULL)
        return FALSE;
    if (CacheType == MmCached) {
        *ZoneFirstPage = Adapter->BackingPoolPartition.kmd_cached_first_page;
        *ZonePageCount = Adapter->BackingPoolPartition.kmd_cached_page_count;
        *ZoneData = Adapter->BackingPoolData;
        return Adapter->BackingPoolData != NULL &&
               Adapter->BackingPoolCachedDataLength ==
                   (SIZE_T)*ZonePageCount *
                       NTASI_AGX_BO_UAT_PAGE_SIZE;
    }
    if (CacheType == MmNonCached) {
        *ZoneFirstPage =
            Adapter->BackingPoolPartition.kmd_noncached_first_page;
        *ZonePageCount =
            Adapter->BackingPoolPartition.kmd_noncached_page_count;
        *ZoneData = Adapter->BackingPoolNonCachedData;
        return Adapter->BackingPoolNonCachedData != NULL &&
               Adapter->BackingPoolNonCachedDataLength ==
                   (SIZE_T)*ZonePageCount *
                       NTASI_AGX_BO_UAT_PAGE_SIZE;
    }
    return FALSE;
}

static NTSTATUS AgxwBackingPoolLeaseRangeLocked(
    PAGXW_ADAPTER Adapter, ULONG PageCount,
    MEMORY_CACHING_TYPE CacheType, BOOLEAN AllowCachedSpill,
    BOOLEAN ZeroUnderLock, ULONG *FirstPage, PVOID *CpuAddress)
{
    ULONG first;
    ULONG zone_first;
    ULONG zone_pages;
    PUCHAR zone_data;
    LONG leased;
    LONG high_water;

    if (Adapter == NULL || FirstPage == NULL || CpuAddress == NULL ||
        PageCount == 0u ||
        PageCount > Adapter->BackingPoolPageCount ||
        InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) == 0 ||
        Adapter->BackingPoolBitmapBuffer == NULL ||
        !AgxwBackingPoolCacheClass(
            Adapter, CacheType, &zone_first, &zone_pages, &zone_data))
        return STATUS_INVALID_DEVICE_STATE;
    if (PageCount > zone_pages)
        return STATUS_INSUFFICIENT_RESOURCES;
    first = RtlFindClearBits(
        &Adapter->BackingPoolBitmap, PageCount, zone_first);
    if (first == 0xffffffffu || first < zone_first ||
        first > zone_first + zone_pages - PageCount) {
        /*
         * ONE-WAY SPILL: cached -> noncached.
         *
         * The zones are not symmetric.  Noncached is the STRICTER attribute,
         * so serving a cached request from the noncached half is always
         * correct -- it only forgoes caching.  The reverse is not: a scanout
         * donor in the cached half would be scanned by DCP while the CPU could
         * hold those lines dirty, so noncached never spills.
         *
         * This is what lets the 25/75 split work.  Measured with a live
         * desktop at that split: the cached half was down to 735 free pages
         * (largest run 268) and DWM was refused a 23 MB surface, while the
         * noncached half had 3170 free with a 2048-page run that would have
         * satisfied it.  The elastic path cannot always cover the gap either,
         * because it must find the whole allocation CONTIGUOUS and 23 MB of
         * contiguous system memory is not dependable.
         */
        BOOLEAN spilled = FALSE;

        if (CacheType == MmCached && AllowCachedSpill) {
            ULONG spill_first =
                Adapter->BackingPoolPartition.kmd_noncached_first_page;
            ULONG spill_pages =
                Adapter->BackingPoolPartition.kmd_noncached_page_count;
            /* The cached->noncached spill may consume only the HEAD of the
             * noncached zone; its TAIL is reserved for scanout donors, which
             * need one CONTIGUOUS full-screen run in a zone that never grows
             * and never downgrades.  Without this the spill fragments the zone
             * and the first donor create fails 0xC000009A at
             * FALLBACK_PROVISION.  A cached request that only fits inside the
             * reserve is refused so the caller can apply a class-specific
             * policy. Direct MmNonCached leases (donors, firmware) are
             * unchanged: they still search the whole zone; only the cached
             * spill is bounded. */
            ULONG spillable_pages =
                spill_pages > AGXW_BACKING_POOL_DONOR_RESERVE_PAGES
                    ? spill_pages - AGXW_BACKING_POOL_DONOR_RESERVE_PAGES
                    : 0u;

            if (PageCount <= spillable_pages) {
                first = RtlFindClearBits(
                    &Adapter->BackingPoolBitmap, PageCount, spill_first);
                if (first != 0xffffffffu && first >= spill_first &&
                    first <= spill_first + spillable_pages - PageCount) {
                    zone_first = spill_first;
                    zone_pages = spill_pages;
                    zone_data = Adapter->BackingPoolNonCachedData;
                    spilled = zone_data != NULL;
                }
            }
        }
        if (!spilled) {
            (VOID)InterlockedIncrement(&Adapter->BackingPoolLeaseFailures);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        (VOID)InterlockedIncrement(&Adapter->BackingPoolCachedSpillCount);
    }
    if (first > Adapter->BackingPoolPageCount - PageCount) {
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
    RtlSetBits(&Adapter->BackingPoolBitmap, first, PageCount);
    /* ZERO_ON_LEASE is authenticated in the v1 header.  Zero the exact range
     * before any MDL/PFN identity is published to an allocation.
     *
     * RtlZeroMemory, NOT RtlSecureZeroMemory.  The "secure" variant is
     * SPECIFIED to defeat the optimizer -- it writes through volatile and
     * lowers to a byte-at-a-time loop (`strb wzr, [x10], #0x1`).  Here that
     * means zeroing PageCount * 16 KiB one byte at a time WHILE HOLDING the
     * memory lock, and a lease can be thousands of pages; part of this pool
     * is the noncached zone, where every single byte is its own bus
     * transaction.
     *
     * Caught by sampling guest CPU state ~1 Hz through a live session:
     * AgxwBackingPoolLeaseLocked+0x24c was the hottest driver frame on the
     * machine, and stalling this path is what pushes GPU submission past
     * dxgkrnl's timeout into 0x116 VIDEO_TDR_ERROR.
     *
     * Nothing is lost by the change: the secure variant exists to stop dead-
     * store elimination of secrets that are never read again, and this range
     * is published to an allocation immediately afterwards, so the compiler
     * could not have elided it in the first place. */
    if (ZeroUnderLock) {
        RtlZeroMemory(
            zone_data + (SIZE_T)(first - zone_first) *
                            NTASI_AGX_BO_UAT_PAGE_SIZE,
            (SIZE_T)PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE);
        KeMemoryBarrier();
    }
    leased = InterlockedExchangeAdd(
                 &Adapter->BackingPoolLeasedPages, (LONG)PageCount) +
             (LONG)PageCount;
    (VOID)InterlockedIncrement(&Adapter->BackingPoolLeaseCount);
    do {
        high_water = InterlockedCompareExchange(
            &Adapter->BackingPoolHighWaterPages, 0, 0);
        if (leased <= high_water)
            break;
    } while (InterlockedCompareExchange(
                 &Adapter->BackingPoolHighWaterPages,
                 leased, high_water) != high_water);
    *FirstPage = first;
    *CpuAddress = zone_data +
        (SIZE_T)(first - zone_first) * NTASI_AGX_BO_UAT_PAGE_SIZE;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwBackingPoolLeaseLocked(
    PAGXW_ADAPTER Adapter, ULONG PageCount,
    MEMORY_CACHING_TYPE CacheType, BOOLEAN AllowCachedSpill,
    ULONG *FirstPage, PVOID *CpuAddress)
{
    return AgxwBackingPoolLeaseRangeLocked(
        Adapter, PageCount, CacheType, AllowCachedSpill, TRUE,
        FirstPage, CpuAddress);
}

/* Direct scanout deliberately advertises NonCpuVisiblePrimary.  Its DCP
 * readiness is therefore the allocation-owned backing/lookup contract, not
 * the CPU alias contract used by CDD.  Keep this separate so no CDD caller can
 * accidentally treat a GPU-only primary as lockable. */
NTSTATUS AgxwMemoryDirectBackingReadyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation)
{
    SIZE_T expected_pages;
    SIZE_T page_index;

    if (Adapter == NULL ||
        !AgxwAllocationValid(Allocation, Adapter) ||
        !Allocation->Describable || !Allocation->DirectScanout ||
        Allocation->Plan.direct_scanout == 0u ||
        Allocation->Plan.primary == 0u ||
        Allocation->Plan.shareable == 0u ||
        Allocation->Plan.cached != 0u ||
        Allocation->Plan.cpu_visible != 0u ||
        Allocation->Plan.vm_private != 0u ||
        InterlockedCompareExchange(
            &Allocation->DisplayReferenceCount, 0, 0) <= 0 ||
        Allocation->Plan.allocation_size == 0u ||
        Allocation->Plan.allocation_size > (uint64_t)MAXSIZE_T ||
        (Allocation->Plan.allocation_size &
         (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        Allocation->FallbackRecords == NULL) {
        return STATUS_GRAPHICS_CANNOTCOLORCONVERT;
    }
    expected_pages = (SIZE_T)(
        Allocation->Plan.allocation_size / NTASI_AGX_BO_UAT_PAGE_SIZE);
    if (expected_pages == 0u ||
        expected_pages != Allocation->ShadowPageCount)
        return STATUS_INVALID_BUFFER_SIZE;

    for (page_index = 0u; page_index < expected_pages; page_index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &Allocation->FallbackRecords[page_index];
        AGXW_ALLOCATION *lookup_allocation = NULL;
        SIZE_T lookup_page = 0u;
        uint64_t physical;

        if (record->State != 2u || record->Allocation != Allocation ||
            record->PageIndex != page_index || record->Page.bound == 0u ||
            record->Page.source_count !=
                NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
            record->Page.gpu_dirty != 0u ||
            record->Backing.Mdl == NULL ||
            record->Backing.CpuAddress == NULL ||
            record->Backing.PhysicalPages == NULL ||
            record->Backing.PageCount != 1u ||
            record->Backing.Size != NTASI_AGX_BO_UAT_PAGE_SIZE ||
            record->Lookup.Allocation != Allocation ||
            record->Lookup.PageIndex != page_index ||
            record->Lookup.Record != record ||
            record->Lookup.Generation == 0u) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        physical = record->Backing.PhysicalPages[0];
        if (physical == 0u || physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
            (physical & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
            record->Lookup.PhysicalAddress != physical ||
            !NT_SUCCESS(AgxwFindAllocationShadowPhysicalLocked(
                Adapter, physical, &lookup_allocation, &lookup_page)) ||
            lookup_allocation != Allocation || lookup_page != page_index) {
            return STATUS_INVALID_DEVICE_STATE;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwBackingPoolLease(
    PAGXW_ADAPTER Adapter, ULONG PageCount,
    MEMORY_CACHING_TYPE CacheType, BOOLEAN AllowCachedSpill,
    ULONG *FirstPage, PVOID *CpuAddress)
{
    NTSTATUS status;

    AgxwMemoryLock(Adapter);
    status = AgxwBackingPoolLeaseRangeLocked(
        Adapter, PageCount, CacheType, AllowCachedSpill, FALSE,
        FirstPage, CpuAddress);
    AgxwMemoryUnlock(Adapter);
    if (NT_SUCCESS(status)) {
        /* Bits are already reserved exclusively in BackingPoolBitmap; zero
         * outside DeviceLock so multi-MiB noncached leases never stall DWM
         * submits or destroys. */
        RtlZeroMemory(
            *CpuAddress, (SIZE_T)PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE);
        KeMemoryBarrier();
    }
    return status;
}

/* Which carveout zone owns this pool page index.  See the note in
 * AgxwBackingPoolReleaseLocked: after the one-way cached->noncached spill, an
 * allocation's CacheType no longer identifies its zone. */
static BOOLEAN AgxwBackingPoolZoneForPage(
    PAGXW_ADAPTER Adapter, ULONG FirstPage,
    ULONG *ZoneFirstPage, ULONG *ZonePageCount, PUCHAR *ZoneData)
{
    static const MEMORY_CACHING_TYPE classes[2] = { MmCached, MmNonCached };
    ULONG index;

    if (Adapter == NULL || ZoneFirstPage == NULL || ZonePageCount == NULL ||
        ZoneData == NULL)
        return FALSE;
    for (index = 0u; index < ARRAYSIZE(classes); index++) {
        ULONG first = 0u;
        ULONG pages = 0u;
        PUCHAR data = NULL;

        if (!AgxwBackingPoolCacheClass(
                Adapter, classes[index], &first, &pages, &data))
            continue;
        if (FirstPage >= first && FirstPage < first + pages) {
            *ZoneFirstPage = first;
            *ZonePageCount = pages;
            *ZoneData = data;
            return TRUE;
        }
    }
    return FALSE;
}

static VOID AgxwBackingPoolReleaseLocked(
    PAGXW_ADAPTER Adapter, ULONG FirstPage, ULONG PageCount,
    MEMORY_CACHING_TYPE CacheType)
{
    ULONG clear;
    ULONG zone_first;
    ULONG zone_pages;
    PUCHAR zone_data;

    /* Resolve by PAGE INDEX, not CacheType.  A cached request may have spilled
     * into the noncached half, so its CacheType no longer says where its pages
     * are; asking by CacheType resolved the wrong zone and tripped the range
     * assertion below on the first free of a spilled lease (measured: bugcheck
     * 0xC4 'AWX5' with FirstPage 56718, which is in the noncached zone). */
    AGXW_UNUSED(CacheType);
    if (Adapter == NULL || PageCount == 0u ||
        PageCount > Adapter->BackingPoolPageCount ||
        FirstPage > Adapter->BackingPoolPageCount - PageCount ||
        Adapter->BackingPoolBitmapBuffer == NULL ||
        !AgxwBackingPoolZoneForPage(
            Adapter, FirstPage, &zone_first, &zone_pages, &zone_data) ||
        FirstPage < zone_first ||
        FirstPage > zone_first + zone_pages - PageCount)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575835u, (ULONG_PTR)Adapter,
                     FirstPage, PageCount);
    clear = RtlNumberOfSetBitsInRange(
        &Adapter->BackingPoolBitmap, FirstPage, PageCount);
    if (clear != PageCount)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575835u, (ULONG_PTR)Adapter,
                     FirstPage, clear);
    /* Zero the exact lease while its bits remain owned.  Only after the
     * barrier may another allocation observe the range as free.
     *
     * RtlZeroMemory for the same reason as the lease path above: the secure
     * variant's byte-at-a-time volatile loop is ruinous over 16 KiB pages of
     * (partly noncached) pool memory held under the lock. */
    RtlZeroMemory(
        zone_data + (SIZE_T)(FirstPage - zone_first) *
                        NTASI_AGX_BO_UAT_PAGE_SIZE,
        (SIZE_T)PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeMemoryBarrier();
    RtlClearBits(&Adapter->BackingPoolBitmap, FirstPage, PageCount);
    if (InterlockedExchangeAdd(
            &Adapter->BackingPoolLeasedPages, -(LONG)PageCount) <
            (LONG)PageCount ||
        InterlockedDecrement(&Adapter->BackingPoolLeaseCount) < 0)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575835u, (ULONG_PTR)Adapter,
                     FirstPage, 4u);
}

static VOID AgxwBackingPoolRelease(
    PAGXW_ADAPTER Adapter, ULONG FirstPage, ULONG PageCount,
    MEMORY_CACHING_TYPE CacheType)
{
    ULONG clear;
    ULONG zone_first;
    ULONG zone_pages;
    PUCHAR zone_data;
    PVOID zero_va;

    AGXW_UNUSED(CacheType);
    AgxwMemoryLock(Adapter);
    if (Adapter == NULL || PageCount == 0u ||
        PageCount > Adapter->BackingPoolPageCount ||
        FirstPage > Adapter->BackingPoolPageCount - PageCount ||
        Adapter->BackingPoolBitmapBuffer == NULL ||
        !AgxwBackingPoolZoneForPage(
            Adapter, FirstPage, &zone_first, &zone_pages, &zone_data) ||
        FirstPage < zone_first ||
        FirstPage > zone_first + zone_pages - PageCount) {
        AgxwMemoryUnlock(Adapter);
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575835u, (ULONG_PTR)Adapter,
                     FirstPage, PageCount);
    }
    clear = RtlNumberOfSetBitsInRange(
        &Adapter->BackingPoolBitmap, FirstPage, PageCount);
    if (clear != PageCount) {
        AgxwMemoryUnlock(Adapter);
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575835u, (ULONG_PTR)Adapter,
                     FirstPage, clear);
    }
    zero_va = zone_data + (SIZE_T)(FirstPage - zone_first) *
                              NTASI_AGX_BO_UAT_PAGE_SIZE;
    AgxwMemoryUnlock(Adapter);

    /* Bits remain set in BackingPoolBitmap while zeroing, so no concurrent
     * lease can observe or claim this range until RtlClearBits runs below. */
    RtlZeroMemory(zero_va, (SIZE_T)PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeMemoryBarrier();

    AgxwMemoryLock(Adapter);
    clear = RtlNumberOfSetBitsInRange(
        &Adapter->BackingPoolBitmap, FirstPage, PageCount);
    if (clear != PageCount) {
        AgxwMemoryUnlock(Adapter);
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575835u, (ULONG_PTR)Adapter,
                     FirstPage, clear);
    }
    RtlClearBits(&Adapter->BackingPoolBitmap, FirstPage, PageCount);
    if (InterlockedExchangeAdd(
            &Adapter->BackingPoolLeasedPages, -(LONG)PageCount) <
            (LONG)PageCount ||
        InterlockedDecrement(&Adapter->BackingPoolLeaseCount) < 0) {
        AgxwMemoryUnlock(Adapter);
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575835u, (ULONG_PTR)Adapter,
                     FirstPage, 4u);
    }
    AgxwMemoryUnlock(Adapter);
}

static SIZE_T AgxwBackingPoolKernelMdlSize(SIZE_T Size)
{
    SIZE_T windows_pages;

    if (Size == 0u || Size > MAXULONG ||
        (Size & (PAGE_SIZE - 1u)) != 0u)
        return 0u;
    windows_pages = Size / PAGE_SIZE;
    if (windows_pages > (MAXUSHORT - sizeof(MDL)) / sizeof(PFN_NUMBER))
        return 0u;
    return sizeof(MDL) + windows_pages * sizeof(PFN_NUMBER);
}

/* Chunked elastic backing shared by both consumers of the pool.
 *
 * Allocates NativePages 16 KiB pages from contiguous system memory in modest
 * chunks -- contiguity is only required WITHIN a UAT page -- fills
 * PhysicalPages with the per-page physical bases.  Kernel allocations request
 * one contiguous system VA through Mdl; fallback blocks instead request a CPU
 * pointer for every native page, avoiding the 16-bit MDL Size ceiling.  The
 * record is retained on the adapter so the free path can find it by its first
 * mapped address.
 *
 * CACHED only: a noncached system allocation would leave a cached linear-map
 * alias behind, the ARM64 hazard the carveout exists to avoid. */
static NTSTATUS AgxwBackingPoolElasticAllocateLocked(
    PAGXW_ADAPTER Adapter, SIZE_T NativePages, PMDL CallerMdl,
    uint64_t *PhysicalPages, PVOID *CpuAddress, PVOID *CpuPages)
{
    /* The mapping MDL is allocated here and owned by the record.
     *
     * It must NOT be borrowed from the caller: the block path's
     * BackingMdlStorage is an array of one MDL per 16 KiB record, so
     * initialising a single block-spanning MDL over it overruns into the
     * following entries, and the per-record loop then re-initialises the same
     * bytes underneath a live mapping -- bugcheck 0xDA SYSTEM_PTE_MISUSE
     * (P1 0x302). */
    PAGXW_ELASTIC_RECORD record = NULL;
    PMDL Mdl = CallerMdl;
    SIZE_T mdl_bytes;
    BOOLEAN owns_mdl = FALSE;
    SIZE_T chunk_pages = AGXW_ELASTIC_CHUNK_PAGES;
    SIZE_T chunk_bytes;
    SIZE_T chunk_count;
    SIZE_T chunk_index;
    SIZE_T record_bytes;
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary;
    PPFN_NUMBER pfns;
    PVOID mapped = NULL;
    BOOLEAN page_mapped = CpuPages != NULL;

    if (Adapter == NULL || PhysicalPages == NULL ||
        CpuAddress == NULL || NativePages == 0u ||
        (page_mapped && CallerMdl != NULL) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    *CpuAddress = NULL;
    if (page_mapped)
        RtlZeroMemory(CpuPages, NativePages * sizeof(*CpuPages));
    /* The caller may supply the MDL it will keep in its own record -- the
     * mapping and the recorded MDL MUST be the same object, or later
     * KeFlushIoBuffers calls run against an MDL with no PFN vector and fault on
     * the mapped view (measured: KiDispatchException with
     * far=0xfffff7da40005000, unwind failure, recursive dispatch, stack blown).
     * The block path cannot supply one -- its storage is an array of per-record
     * MDLs -- and instead supplies CpuPages.  NULL means "allocate and own one"
     * only for the contiguous-VA mode. */
    if (Mdl == NULL && !page_mapped) {
        mdl_bytes = AgxwBackingPoolKernelMdlSize(
            NativePages * NTASI_AGX_BO_UAT_PAGE_SIZE);
        if (mdl_bytes == 0u)
            return STATUS_INTEGER_OVERFLOW;
        Mdl = (PMDL)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, mdl_bytes,
            AGXW_BACKING_POOL_KERNEL_MDL_TAG);
        if (Mdl == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        owns_mdl = TRUE;
    }
    if (chunk_pages > NativePages)
        chunk_pages = NativePages;
    chunk_bytes = chunk_pages * NTASI_AGX_BO_UAT_PAGE_SIZE;
    chunk_count = (NativePages + chunk_pages - 1u) / chunk_pages;
    low.QuadPart = 0;
    high.QuadPart = MAXLONGLONG;
    boundary.QuadPart = 0;
    record_bytes = FIELD_OFFSET(AGXW_ELASTIC_RECORD, Chunks) +
                   chunk_count * sizeof(PVOID);
    record = (PAGXW_ELASTIC_RECORD)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, record_bytes,
        AGXW_BACKING_POOL_KERNEL_PA_TAG);
    if (record == NULL) {
        (VOID)InterlockedIncrement(&Adapter->BackingPoolElasticFailures);
        if (owns_mdl)
            ExFreePoolWithTag(Mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    record->ChunkBytes = chunk_bytes + NTASI_AGX_BO_UAT_PAGE_SIZE;
    record->ChunkCount = 0u;
    if (!page_mapped) {
        MmInitializeMdl(
            Mdl, NULL, (ULONG)(NativePages * NTASI_AGX_BO_UAT_PAGE_SIZE));
        pfns = MmGetMdlPfnArray(Mdl);
    } else {
        pfns = NULL;
    }
    for (chunk_index = 0u; chunk_index < chunk_count; chunk_index++) {
        SIZE_T pages_here = NativePages - chunk_index * chunk_pages;
        PHYSICAL_ADDRESS raw_physical;
        uint64_t aligned_physical;
        PVOID raw;
        SIZE_T page_in_chunk;

        if (pages_here > chunk_pages)
            pages_here = chunk_pages;
        raw = MmAllocateContiguousMemorySpecifyCacheNode(
            record->ChunkBytes, low, high, boundary, MmCached,
            MM_ANY_NODE_OK);
        if (raw == NULL) {
            (VOID)InterlockedIncrement(
                &Adapter->BackingPoolElasticFailures);
            goto fail;
        }
        record->Chunks[record->ChunkCount++] = raw;
        raw_physical = MmGetPhysicalAddress(raw);
        aligned_physical =
            ((uint64_t)raw_physical.QuadPart +
             NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) &
            ~((uint64_t)NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
        for (page_in_chunk = 0u; page_in_chunk < pages_here;
             page_in_chunk++) {
            SIZE_T native_index = chunk_index * chunk_pages + page_in_chunk;
            uint64_t page_physical =
                aligned_physical +
                (uint64_t)page_in_chunk * NTASI_AGX_BO_UAT_PAGE_SIZE;
            SIZE_T sub;
            SIZE_T aligned_offset =
                (SIZE_T)(aligned_physical -
                         (uint64_t)raw_physical.QuadPart);

            PhysicalPages[native_index] = page_physical;
            if (page_mapped) {
                CpuPages[native_index] =
                    (PUCHAR)raw + aligned_offset +
                    page_in_chunk * NTASI_AGX_BO_UAT_PAGE_SIZE;
            }
            for (sub = 0u;
                 !page_mapped &&
                 sub < NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE; sub++) {
                SIZE_T windows_index =
                    native_index *
                        (NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE) + sub;

                pfns[windows_index] = (PFN_NUMBER)(
                    (page_physical + sub * PAGE_SIZE) >> PAGE_SHIFT);
            }
        }
    }
    if (page_mapped) {
        mapped = CpuPages[0];
    } else {
        Mdl->MdlFlags |= MDL_PAGES_LOCKED;
        mapped = MmMapLockedPagesSpecifyCache(
            Mdl, KernelMode, MmCached, NULL, FALSE,
            NormalPagePriority | MdlMappingNoExecute);
        if (mapped == NULL) {
            (VOID)InterlockedIncrement(&Adapter->BackingPoolElasticFailures);
            goto fail;
        }
    }
    record->CpuAddress = mapped;
    record->Mdl = Mdl;
    record->OwnsMdl = owns_mdl ? 1u : 0u;
    InsertTailList(&Adapter->BackingPoolElasticList, &record->Link);
    (VOID)InterlockedAdd(
        &Adapter->BackingPoolElasticPages, (LONG)NativePages);
    *CpuAddress = mapped;
    return STATUS_SUCCESS;

fail:
    {
        ULONG unwind;

        for (unwind = 0u; unwind < record->ChunkCount; unwind++)
            MmFreeContiguousMemorySpecifyCache(
                record->Chunks[unwind], record->ChunkBytes, MmCached);
    }
    ExFreePoolWithTag(record, AGXW_BACKING_POOL_KERNEL_PA_TAG);
    if (owns_mdl)
        ExFreePoolWithTag(Mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
    return STATUS_INSUFFICIENT_RESOURCES;
}

/* Release an elastic block by its mapped address.  FALSE means the address is
 * not elastic, so the caller falls through to the bitmap path. */
static BOOLEAN AgxwBackingPoolElasticReleaseLocked(
    PAGXW_ADAPTER Adapter, PVOID CpuAddress, SIZE_T NativePages)
{
    PLIST_ENTRY entry;

    if (Adapter == NULL || CpuAddress == NULL)
        return FALSE;
    for (entry = Adapter->BackingPoolElasticList.Flink;
         entry != &Adapter->BackingPoolElasticList;
         entry = entry->Flink) {
        PAGXW_ELASTIC_RECORD record =
            CONTAINING_RECORD(entry, AGXW_ELASTIC_RECORD, Link);
        ULONG chunk;

        if (record->CpuAddress != CpuAddress)
            continue;
        RemoveEntryList(&record->Link);
        if (record->Mdl != NULL)
            MmUnmapLockedPages(record->CpuAddress, record->Mdl);
        for (chunk = 0u; chunk < record->ChunkCount; chunk++)
            MmFreeContiguousMemorySpecifyCache(
                record->Chunks[chunk], record->ChunkBytes, MmCached);
        if (record->OwnsMdl)
            ExFreePoolWithTag(
                record->Mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
        ExFreePoolWithTag(record, AGXW_BACKING_POOL_KERNEL_PA_TAG);
        (VOID)InterlockedAdd(
            &Adapter->BackingPoolElasticPages, -(LONG)NativePages);
        return TRUE;
    }
    return FALSE;
}

_Use_decl_annotations_
NTSTATUS AgxwBackingPoolAllocateKernelLocked(
    PAGXW_ADAPTER Adapter, SIZE_T Size,
    MEMORY_CACHING_TYPE CacheType, BOOLEAN AllowCachedSpill,
    PAGXW_KERNEL_ALLOCATION Allocation)
{
    SIZE_T native_pages;
    SIZE_T windows_pages;
    SIZE_T mdl_size;
    PMDL mdl = NULL;
    uint64_t *physical_pages = NULL;
    PPFN_NUMBER pfns;
    PVOID cpu_address = NULL;
    ULONG first_page = 0u;
    SIZE_T native_page;
    SIZE_T windows_page;
    BOOLEAN elastic_mapped = FALSE;
    uint64_t physical_base = 0u;
    NTSTATUS status;

    if (Adapter == NULL || Allocation == NULL || Size == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        (CacheType != MmCached && CacheType != MmNonCached) ||
        (Size & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        PAGE_SIZE > NTASI_AGX_BO_UAT_PAGE_SIZE ||
        (NTASI_AGX_BO_UAT_PAGE_SIZE % PAGE_SIZE) != 0u ||
        Size > MAXULONG)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Allocation, sizeof(*Allocation));
    native_pages = Size / NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (native_pages == 0u || native_pages > MAXULONG ||
        native_pages > MAXSIZE_T / sizeof(*physical_pages))
        return STATUS_INTEGER_OVERFLOW;
    mdl_size = AgxwBackingPoolKernelMdlSize(Size);
    if (mdl_size == 0u)
        return STATUS_INTEGER_OVERFLOW;
    mdl = (PMDL)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, mdl_size,
        AGXW_BACKING_POOL_KERNEL_MDL_TAG);
    physical_pages = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        native_pages * sizeof(*physical_pages),
        AGXW_BACKING_POOL_KERNEL_PA_TAG);
    if (mdl == NULL || physical_pages == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    RtlZeroMemory(mdl, mdl_size);
    RtlZeroMemory(
        physical_pages, native_pages * sizeof(*physical_pages));
    status = AgxwBackingPoolLeaseLocked(
        Adapter, (ULONG)native_pages, CacheType, AllowCachedSpill,
        &first_page, &cpu_address);
    if (NT_SUCCESS(status)) {
        physical_base = Adapter->BackingPoolHeader.data_base +
                        (uint64_t)first_page * NTASI_AGX_BO_UAT_PAGE_SIZE;
    } else if (CacheType == MmCached) {
        /* Cached requests may outgrow both carveout halves; see the GPU MEMORY
         * ARCHITECTURE note in AppleAgxWddm.h.  One implementation, shared with
         * the display shadow/fallback block path -- an earlier revision had a
         * second copy inlined here, and its failure path freed a record that
         * was already linked into BackingPoolElasticList, corrupting the list
         * (bugcheck 0x139 KERNEL_SECURITY_CHECK_FAILURE, P1=3). */
        status = AgxwBackingPoolElasticAllocateLocked(
            Adapter, native_pages, mdl, physical_pages, &cpu_address, NULL);
        if (!NT_SUCCESS(status))
            goto fail;
        elastic_mapped = TRUE;
    } else {
        goto fail;
    }

    if (!elastic_mapped) {
        MmInitializeMdl(mdl, cpu_address, (ULONG)Size);
        pfns = MmGetMdlPfnArray(mdl);
        windows_pages = Size / PAGE_SIZE;
        for (windows_page = 0u; windows_page < windows_pages;
             windows_page++) {
            uint64_t physical = physical_base + windows_page * PAGE_SIZE;

            pfns[windows_page] = (PFN_NUMBER)(physical >> PAGE_SHIFT);
        }
        mdl->MdlFlags |= MDL_PAGES_LOCKED | MDL_MAPPED_TO_SYSTEM_VA;
        mdl->MappedSystemVa = cpu_address;
        for (native_page = 0u; native_page < native_pages; native_page++) {
            physical_pages[native_page] =
                physical_base +
                (uint64_t)native_page * NTASI_AGX_BO_UAT_PAGE_SIZE;
        }
    }
    Allocation->Mdl = mdl;
    Allocation->CpuAddress = cpu_address;
    Allocation->PhysicalPages = physical_pages;
    Allocation->PageCount = native_pages;
    Allocation->Size = Size;
    Allocation->CacheType = CacheType;
    return STATUS_SUCCESS;

fail:
    /* An elastic block that was published is owned by the adapter list, so it
     * is released through the same path any other free takes -- never freed
     * here, which is what corrupted the list in an earlier revision. */
    if (elastic_mapped && cpu_address != NULL)
        (void)AgxwBackingPoolElasticReleaseLocked(
            Adapter, cpu_address, native_pages);
    if (physical_pages != NULL) {
        RtlZeroMemory(
            physical_pages, native_pages * sizeof(*physical_pages));
        ExFreePoolWithTag(
            physical_pages, AGXW_BACKING_POOL_KERNEL_PA_TAG);
    }
    if (mdl != NULL) {
        RtlZeroMemory(mdl, mdl_size);
        ExFreePoolWithTag(mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
    }
    return status;
}

/* Which carveout zone physically contains this CPU address, if any.
 *
 * The release path cannot ask AgxwBackingPoolCacheClass() with the
 * allocation's CacheType any more: a cached request that spilled into the
 * noncached half would be resolved to the wrong zone and its bitmap bits freed
 * at the wrong offsets.  Address containment is the only reliable answer, and
 * "in neither zone" is exactly the elastic case. */
static BOOLEAN AgxwBackingPoolZoneForAddress(
    PAGXW_ADAPTER Adapter, PVOID CpuAddress,
    ULONG *ZoneFirstPage, ULONG *ZonePageCount, PUCHAR *ZoneData)
{
    static const MEMORY_CACHING_TYPE classes[2] = { MmCached, MmNonCached };
    ULONG index;

    if (Adapter == NULL || CpuAddress == NULL || ZoneFirstPage == NULL ||
        ZonePageCount == NULL || ZoneData == NULL)
        return FALSE;
    for (index = 0u; index < ARRAYSIZE(classes); index++) {
        ULONG first = 0u;
        ULONG pages = 0u;
        PUCHAR data = NULL;

        if (!AgxwBackingPoolCacheClass(
                Adapter, classes[index], &first, &pages, &data) ||
            data == NULL)
            continue;
        if ((PUCHAR)CpuAddress >= data &&
            (PUCHAR)CpuAddress <
                data + (SIZE_T)pages * NTASI_AGX_BO_UAT_PAGE_SIZE) {
            *ZoneFirstPage = first;
            *ZonePageCount = pages;
            *ZoneData = data;
            return TRUE;
        }
    }
    return FALSE;
}

_Use_decl_annotations_
VOID AgxwBackingPoolReleaseKernelLocked(
    PAGXW_ADAPTER Adapter, PAGXW_KERNEL_ALLOCATION Allocation)
{
    ULONG zone_first;
    ULONG zone_pages;
    PUCHAR zone_data;
    ULONG first_page;
    SIZE_T mdl_size;
    SIZE_T native_page;
    ULONG_PTR offset;

    if (Adapter == NULL || Allocation == NULL)
        return;
    if (Allocation->Mdl == NULL && Allocation->CpuAddress == NULL &&
        Allocation->PhysicalPages == NULL && Allocation->PageCount == 0u &&
        Allocation->Size == 0u) {
        RtlZeroMemory(Allocation, sizeof(*Allocation));
        return;
    }
    /* Elastic allocations live in contiguous system memory, not the carveout,
     * so none of the zone geometry below applies to them.  They are recognised
     * by falling outside the cached zone; the raw base and length come from the
     * header in the block's own alignment prefix. */
    /* Resolve the owning zone by ADDRESS, not by CacheType: a cached request
     * may have been spilled into the noncached half, so its CacheType no
     * longer identifies where its pages live.  Only an allocation that is in
     * neither zone is elastic. */
    if (Allocation->CpuAddress != NULL &&
        !AgxwBackingPoolZoneForAddress(
            Adapter, Allocation->CpuAddress,
            &zone_first, &zone_pages, &zone_data)) {
        SIZE_T elastic_pages = Allocation->PageCount;
        PAGXW_ELASTIC_RECORD record = NULL;
        PLIST_ENTRY entry;

        for (entry = Adapter->BackingPoolElasticList.Flink;
             entry != &Adapter->BackingPoolElasticList;
             entry = entry->Flink) {
            PAGXW_ELASTIC_RECORD candidate =
                CONTAINING_RECORD(entry, AGXW_ELASTIC_RECORD, Link);

            if (candidate->CpuAddress == Allocation->CpuAddress) {
                record = candidate;
                break;
            }
        }
        if (record == NULL) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x41575836u, (ULONG_PTR)Adapter,
                (ULONG_PTR)Allocation, 4u);
        }
        RemoveEntryList(&record->Link);

        if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x41575836u, (ULONG_PTR)Adapter,
                (ULONG_PTR)Allocation, 3u);
        }
        /* Drop the system mapping BEFORE the chunks it points at are
         * returned; the mapping was created by MmMapLockedPagesSpecifyCache
         * over a hand-built PFN vector, so it must be torn down explicitly. */
        if (Allocation->Mdl != NULL && Allocation->CpuAddress != NULL)
            MmUnmapLockedPages(Allocation->CpuAddress, Allocation->Mdl);
        if (Allocation->PhysicalPages != NULL) {
            RtlZeroMemory(
                Allocation->PhysicalPages,
                elastic_pages * sizeof(*Allocation->PhysicalPages));
            ExFreePoolWithTag(
                Allocation->PhysicalPages,
                AGXW_BACKING_POOL_KERNEL_PA_TAG);
        }
        if (Allocation->Mdl != NULL) {
            SIZE_T elastic_mdl_size =
                AgxwBackingPoolKernelMdlSize(Allocation->Size);

            if (elastic_mdl_size != 0u)
                RtlZeroMemory(Allocation->Mdl, elastic_mdl_size);
            ExFreePoolWithTag(
                Allocation->Mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
        }
        RtlZeroMemory(Allocation, sizeof(*Allocation));
        {
            ULONG chunk;

            for (chunk = 0u; chunk < record->ChunkCount; chunk++)
                MmFreeContiguousMemorySpecifyCache(
                    record->Chunks[chunk], record->ChunkBytes, MmCached);
        }
        ExFreePoolWithTag(record, AGXW_BACKING_POOL_KERNEL_PA_TAG);
        (VOID)InterlockedAdd(
            &Adapter->BackingPoolElasticPages, -(LONG)elastic_pages);
        return;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Allocation->Mdl == NULL || Allocation->CpuAddress == NULL ||
        Allocation->PhysicalPages == NULL || Allocation->PageCount == 0u ||
        Allocation->PageCount > MAXULONG ||
        Allocation->Size !=
            Allocation->PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE ||
        !AgxwBackingPoolZoneForAddress(
            Adapter, Allocation->CpuAddress,
            &zone_first, &zone_pages, &zone_data) ||
        Allocation->PageCount > zone_pages ||
        (PUCHAR)Allocation->CpuAddress < zone_data) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575836u, (ULONG_PTR)Adapter,
            (ULONG_PTR)Allocation, 1u);
    }
    offset = (ULONG_PTR)((PUCHAR)Allocation->CpuAddress - zone_data);
    if ((offset & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        offset / NTASI_AGX_BO_UAT_PAGE_SIZE > MAXULONG) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575836u, (ULONG_PTR)Adapter,
            (ULONG_PTR)Allocation, 2u);
    }
    first_page = zone_first +
        (ULONG)(offset / NTASI_AGX_BO_UAT_PAGE_SIZE);
    if (first_page < zone_first ||
        first_page > zone_first + zone_pages - (ULONG)Allocation->PageCount) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575836u, (ULONG_PTR)Adapter,
            (ULONG_PTR)Allocation, 3u);
    }
    for (native_page = 0u;
         native_page < Allocation->PageCount; native_page++) {
        uint64_t expected = Adapter->BackingPoolHeader.data_base +
            ((uint64_t)first_page + native_page) *
                NTASI_AGX_BO_UAT_PAGE_SIZE;

        if (Allocation->PhysicalPages[native_page] != expected) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x41575836u, (ULONG_PTR)Adapter,
                (ULONG_PTR)Allocation, 4u);
        }
    }
    mdl_size = AgxwBackingPoolKernelMdlSize(Allocation->Size);
    if (mdl_size == 0u) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575836u, (ULONG_PTR)Adapter,
            (ULONG_PTR)Allocation, 5u);
    }
    AgxwBackingPoolReleaseLocked(
        Adapter, first_page, (ULONG)Allocation->PageCount,
        Allocation->CacheType);
    RtlZeroMemory(
        Allocation->PhysicalPages,
        Allocation->PageCount * sizeof(*Allocation->PhysicalPages));
    ExFreePoolWithTag(
        Allocation->PhysicalPages, AGXW_BACKING_POOL_KERNEL_PA_TAG);
    RtlZeroMemory(Allocation->Mdl, mdl_size);
    ExFreePoolWithTag(
        Allocation->Mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
    RtlZeroMemory(Allocation, sizeof(*Allocation));
}

_Use_decl_annotations_
NTSTATUS AgxwBackingPoolAllocateKernel(
    PAGXW_ADAPTER Adapter, SIZE_T Size,
    MEMORY_CACHING_TYPE CacheType, PAGXW_KERNEL_ALLOCATION Allocation)
{
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    AgxwMemoryLock(Adapter);
    status = AgxwBackingPoolAllocateKernelLocked(
        Adapter, Size, CacheType, TRUE, Allocation);
    AgxwMemoryUnlock(Adapter);
    return status;
}

_Use_decl_annotations_
VOID AgxwBackingPoolReleaseKernel(
    PAGXW_ADAPTER Adapter, PAGXW_KERNEL_ALLOCATION Allocation)
{
    if (Adapter == NULL || Allocation == NULL)
        return;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575836u, (ULONG_PTR)Adapter,
            (ULONG_PTR)Allocation, 6u);
    }
    AgxwMemoryLock(Adapter);
    AgxwBackingPoolReleaseKernelLocked(Adapter, Allocation);
    AgxwMemoryUnlock(Adapter);
}

/* U1a (0.20.3.0): the primary pool's start parameters (driver-key DWORDs, read
 * once at pool init, PASSIVE, before Started) and its AgxwSnapshotSlotV1
 * record (written as the flip worker writes AgxwSnapshotCopyV1, never under
 * AgxwMemoryLock; Flush adds one ZwFlushKey). */
#include "agxw_unified_snapshot_slot.h"
static BOOLEAN AgxwG17PoolParameter(PAGXW_ADAPTER Adapter, PCWSTR Name, ULONG *Value)
{
    return Adapter->PhysicalDeviceObject != NULL &&
           AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, Name, Value);
}

static VOID AgxwStandardSnapshotSlotRecordWrite(PAGXW_ADAPTER Adapter,
    const struct agxw_unified_snapshot_slot_v1 *Record, BOOLEAN Flush)
{
    HANDLE key;
    UNICODE_STRING name;

    if (Adapter->PhysicalDeviceObject == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
            PLUGPLAY_REGKEY_DRIVER, KEY_SET_VALUE, &key)))
        return;
    RtlInitUnicodeString(&name, L"AgxwSnapshotSlotV1");
    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)Record, sizeof(*Record));
    if (Flush)
        (VOID)ZwFlushKey(key);
    ZwClose(key);
}





































































































































/* U1a (0.20.3.0) mode 1: 2 slots x 5 chunks, MmWriteCombined, in the pool's own
 * pattern (one page over-allocated, the base checked below 2^42 and rounded up
 * to 16 KiB, 256 pages used), so every page PA passes the DART hand-off's
 * J813S_PAGE check. Nothing else maps them. On a refusal the chunks already
 * taken are freed with MmWriteCombined (never published) and the status is
 * returned: pool init then keeps mode 0. */
static NTSTATUS AgxwG17OwnSlotChunksAllocate(AGXW_G17_PRIMARY_POOL *pool,
    PHYSICAL_ADDRESS low, PHYSICAL_ADDRESS high, PHYSICAL_ADDRESS boundary)
{
    NTSTATUS status = STATUS_SUCCESS;
    for (ULONG slot = 0; slot < 2 && NT_SUCCESS(status); slot++) {
        AGXW_STANDARD_SNAPSHOT *s = &pool->Snapshots[slot];
        for (ULONG chunk = 0; chunk < AGXW_G17_OWN_CHUNKS_PER_SLOT; chunk++) {
            uint64_t own_raw, own_aligned;
            s->OwnRaw[chunk] = MmAllocateContiguousMemorySpecifyCacheNode(
                AGXW_G17_PRIMARY_CHUNK_BYTES, low, high, boundary,
                MmWriteCombined, MM_ANY_NODE_OK);
            if (s->OwnRaw[chunk] == NULL) {
                status = STATUS_INSUFFICIENT_RESOURCES; break;
            }
            own_raw = (uint64_t)MmGetPhysicalAddress(s->OwnRaw[chunk]).QuadPart;
            if (own_raw == 0 ||
                own_raw > (uint64_t)high.QuadPart ||
                (uint64_t)high.QuadPart - own_raw < AGXW_G17_PRIMARY_CHUNK_BYTES - 1u) {
                status = STATUS_INVALID_ADDRESS; break;
            }
            own_aligned = (own_raw + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) &
                          ~((uint64_t)NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
            s->OwnPhysical[chunk] = own_aligned;
            s->OwnCpu[chunk] = (PUCHAR)s->OwnRaw[chunk] + (SIZE_T)(own_aligned - own_raw);
        }
    }
    if (NT_SUCCESS(status))
        return status;
    for (ULONG slot = 0; slot < 2; slot++) {
        AGXW_STANDARD_SNAPSHOT *s = &pool->Snapshots[slot];
        for (ULONG chunk = 0; chunk < AGXW_G17_OWN_CHUNKS_PER_SLOT; chunk++) {
            if (s->OwnRaw[chunk] != NULL)
                MmFreeContiguousMemorySpecifyCache(s->OwnRaw[chunk],
                    AGXW_G17_PRIMARY_CHUNK_BYTES, MmWriteCombined);
            s->OwnRaw[chunk] = NULL;
            s->OwnCpu[chunk] = NULL;
            s->OwnPhysical[chunk] = 0;
        }
    }
    return status;
}

/* Swap R and B bytes across 32-bit pixels (RGBA8 <-> BGRA8) using GPRs only
 * so kernel-mode callers never touch FP/SIMD state. */
static VOID AgxwCopySwizzleRb(
    _Out_writes_bytes_(Bytes) PUCHAR Dst,
    _In_reads_bytes_(Bytes) const UCHAR *Src,
    _In_ SIZE_T Bytes)
{
    SIZE_T i = 0u;

    if ((((uintptr_t)Dst | (uintptr_t)Src) & 7u) == 0u) {
        SIZE_T pairs = Bytes >> 3;
        uint64_t *d64 = (uint64_t *)Dst;
        const uint64_t *s64 = (const uint64_t *)Src;
        while (pairs-- != 0u) {
            uint64_t v = *s64++;
            *d64++ = (v & UINT64_C(0xFF00FF00FF00FF00)) |
                     ((v & UINT64_C(0x00FF000000FF0000)) >> 16) |
                     ((v & UINT64_C(0x000000FF000000FF)) << 16);
        }
        i = Bytes & ~(SIZE_T)7u;
    }
    for (; i + 4u <= Bytes; i += 4u) {
        Dst[i + 0u] = Src[i + 2u];
        Dst[i + 1u] = Src[i + 1u];
        Dst[i + 2u] = Src[i + 0u];
        Dst[i + 3u] = Src[i + 3u];
    }
    for (; i < Bytes; i++)
        Dst[i] = Src[i];
}

VOID AgxwStandardSnapshotCopyRange(
    const AGXW_G17_PRIMARY_POOL *pool,
    const AGXW_STANDARD_SNAPSHOT *snapshot,
    const UCHAR *whole_bytes,
    SIZE_T piece_from,
    SIZE_T slice_from,
    SIZE_T slice_to,
    BOOLEAN swizzle_rb)
{
    for (SIZE_T at = slice_from; at < slice_to; ) {
        SIZE_T page_idx = at / NTASI_AGX_BO_UAT_PAGE_SIZE;
        SIZE_T page_off = at % NTASI_AGX_BO_UAT_PAGE_SIZE;
        SIZE_T piece = snapshot->OwnChunks
            ? (AGXW_G17_PRIMARY_CHUNK_PAGES -
               (page_idx % AGXW_G17_PRIMARY_CHUNK_PAGES)) *
                  NTASI_AGX_BO_UAT_PAGE_SIZE - page_off
            : NTASI_AGX_BO_UAT_PAGE_SIZE - page_off;
        if (piece > slice_to - at) piece = slice_to - at;
        {
            PUCHAR dst_ptr = (PUCHAR)AgxwStandardSlotCpu(pool, snapshot, page_idx) + page_off;
            const UCHAR *src_ptr = whole_bytes + (at - piece_from);
            if (swizzle_rb) {
                AgxwCopySwizzleRb(dst_ptr, src_ptr, piece);
            } else
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
            if ((((uintptr_t)dst_ptr | (uintptr_t)src_ptr) & 15u) == 0u && piece >= 128u) {
                SIZE_T blocks = piece >> 7;
                PUCHAR d = dst_ptr;
                const UCHAR *s = src_ptr;
                while (blocks-- != 0u) {
                    uint64_t r0, r1, r2, r3, r4, r5, r6, r7;
                    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
                    __asm__ __volatile__(
                        "ldp %0, %1, [%16, #0]\n\t"
                        "ldp %2, %3, [%16, #16]\n\t"
                        "ldp %4, %5, [%16, #32]\n\t"
                        "ldp %6, %7, [%16, #48]\n\t"
                        "ldp %8, %9, [%16, #64]\n\t"
                        "ldp %10, %11, [%16, #80]\n\t"
                        "ldp %12, %13, [%16, #96]\n\t"
                        "ldp %14, %15, [%16, #112]\n\t"
                        "stp %0, %1, [%17, #0]\n\t"
                        "stp %2, %3, [%17, #16]\n\t"
                        "stp %4, %5, [%17, #32]\n\t"
                        "stp %6, %7, [%17, #48]\n\t"
                        "stp %8, %9, [%17, #64]\n\t"
                        "stp %10, %11, [%17, #80]\n\t"
                        "stp %12, %13, [%17, #96]\n\t"
                        "stp %14, %15, [%17, #112]\n\t"
                        : "=&r"(r0), "=&r"(r1), "=&r"(r2), "=&r"(r3),
                          "=&r"(r4), "=&r"(r5), "=&r"(r6), "=&r"(r7),
                          "=&r"(r8), "=&r"(r9), "=&r"(r10), "=&r"(r11),
                          "=&r"(r12), "=&r"(r13), "=&r"(r14), "=&r"(r15)
                        : "r"(s), "r"(d)
                        : "memory");
                    s += 128u;
                    d += 128u;
                }
                if ((piece & 127u) != 0u)
                    RtlCopyMemory(d, s, piece & 127u);
            } else
#endif
                RtlCopyMemory(dst_ptr, src_ptr, piece);
        }
        at += piece;
    }
    _DataSynchronizationBarrier(); /* flush this core's WC store buffer to PoC */
}

#define AGXW_USER_BLT_SWAR_RB(v) \
    (((v) & UINT64_C(0xFF00FF00FF00FF00)) | \
     (((v) & UINT64_C(0x00FF000000FF0000)) >> 16) | \
     (((v) & UINT64_C(0x000000FF000000FF)) << 16))

#define AGXW_USER_BLT_SWAR_RB_OPAQUE(v) \
    (((v) & UINT64_C(0x0000FF000000FF00)) | \
     (((v) & UINT64_C(0x00FF000000FF0000)) >> 16) | \
     (((v) & UINT64_C(0x000000FF000000FF)) << 16) | \
     UINT64_C(0xFF000000FF000000))

AGXW_USER_BLT_NO_SIMD
VOID AgxwUserBltCopyRow(
    PUCHAR Dst,
    const UCHAR *Src,
    SIZE_T Pixels,
    BOOLEAN SwapRb,
    BOOLEAN ForceOpaque)
{
    SIZE_T i = 0u;
    const uint32_t alpha32 = ForceOpaque ? UINT32_C(0xFF000000) : 0u;

    if (Pixels == 0u)
        return;

    /* Align both pointers to 8 bytes if both start at an odd pixel offset. */
    if ((((uintptr_t)Dst & 7u) == 4u) && (((uintptr_t)Src & 7u) == 4u)) {
        uint32_t v = *(const uint32_t *)Src;
        if (SwapRb) {
            v = (v & UINT32_C(0xFF00FF00)) |
                ((v & UINT32_C(0x00FF0000)) >> 16) |
                ((v & UINT32_C(0x000000FF)) << 16);
        }
        *(uint32_t *)Dst = v | alpha32;
        Dst += 4u;
        Src += 4u;
        Pixels--;
        if (Pixels == 0u)
            return;
    }

#if defined(_M_ARM64) && defined(_KERNEL_MODE)
    /* 128-byte (32-pixel) 8-way unrolled GPR ldp/stp loop: hides Normal-NC
     * (MmWriteCombined) read latency across 8 concurrent 16-byte loads while
     * using zero FP/SIMD registers. */
    if ((((uintptr_t)Dst | (uintptr_t)Src) & 7u) == 0u && Pixels >= 32u) {
        SIZE_T blocks = Pixels >> 5;
        PUCHAR d = Dst;
        const UCHAR *s = Src;

        if (!SwapRb && !ForceOpaque) {
            while (blocks-- != 0u) {
                uint64_t r0, r1, r2, r3, r4, r5, r6, r7;
                uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
                __asm__ __volatile__(
                    "ldp %0, %1, [%16, #0]\n\t"
                    "ldp %2, %3, [%16, #16]\n\t"
                    "ldp %4, %5, [%16, #32]\n\t"
                    "ldp %6, %7, [%16, #48]\n\t"
                    "ldp %8, %9, [%16, #64]\n\t"
                    "ldp %10, %11, [%16, #80]\n\t"
                    "ldp %12, %13, [%16, #96]\n\t"
                    "ldp %14, %15, [%16, #112]\n\t"
                    "stp %0, %1, [%17, #0]\n\t"
                    "stp %2, %3, [%17, #16]\n\t"
                    "stp %4, %5, [%17, #32]\n\t"
                    "stp %6, %7, [%17, #48]\n\t"
                    "stp %8, %9, [%17, #64]\n\t"
                    "stp %10, %11, [%17, #80]\n\t"
                    "stp %12, %13, [%17, #96]\n\t"
                    "stp %14, %15, [%17, #112]\n\t"
                    : "=&r"(r0), "=&r"(r1), "=&r"(r2), "=&r"(r3),
                      "=&r"(r4), "=&r"(r5), "=&r"(r6), "=&r"(r7),
                      "=&r"(r8), "=&r"(r9), "=&r"(r10), "=&r"(r11),
                      "=&r"(r12), "=&r"(r13), "=&r"(r14), "=&r"(r15)
                    : "r"(s), "r"(d)
                    : "memory");
                s += 128u;
                d += 128u;
            }
        } else if (!SwapRb) {
            const uint64_t am = UINT64_C(0xFF000000FF000000);
            while (blocks-- != 0u) {
                uint64_t r0, r1, r2, r3, r4, r5, r6, r7;
                uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
                __asm__ __volatile__(
                    "ldp %0, %1, [%16, #0]\n\t"
                    "ldp %2, %3, [%16, #16]\n\t"
                    "ldp %4, %5, [%16, #32]\n\t"
                    "ldp %6, %7, [%16, #48]\n\t"
                    "ldp %8, %9, [%16, #64]\n\t"
                    "ldp %10, %11, [%16, #80]\n\t"
                    "ldp %12, %13, [%16, #96]\n\t"
                    "ldp %14, %15, [%16, #112]\n\t"
                    : "=&r"(r0), "=&r"(r1), "=&r"(r2), "=&r"(r3),
                      "=&r"(r4), "=&r"(r5), "=&r"(r6), "=&r"(r7),
                      "=&r"(r8), "=&r"(r9), "=&r"(r10), "=&r"(r11),
                      "=&r"(r12), "=&r"(r13), "=&r"(r14), "=&r"(r15)
                    : "r"(s)
                    : "memory");
                r0 |= am;  r1 |= am;  r2 |= am;  r3 |= am;
                r4 |= am;  r5 |= am;  r6 |= am;  r7 |= am;
                r8 |= am;  r9 |= am;  r10 |= am; r11 |= am;
                r12 |= am; r13 |= am; r14 |= am; r15 |= am;
                __asm__ __volatile__(
                    "stp %0, %1, [%16, #0]\n\t"
                    "stp %2, %3, [%16, #16]\n\t"
                    "stp %4, %5, [%16, #32]\n\t"
                    "stp %6, %7, [%16, #48]\n\t"
                    "stp %8, %9, [%16, #64]\n\t"
                    "stp %10, %11, [%16, #80]\n\t"
                    "stp %12, %13, [%16, #96]\n\t"
                    "stp %14, %15, [%16, #112]\n\t"
                    :
                    : "r"(r0), "r"(r1), "r"(r2), "r"(r3),
                      "r"(r4), "r"(r5), "r"(r6), "r"(r7),
                      "r"(r8), "r"(r9), "r"(r10), "r"(r11),
                      "r"(r12), "r"(r13), "r"(r14), "r"(r15),
                      "r"(d)
                    : "memory");
                s += 128u;
                d += 128u;
            }
        } else if (ForceOpaque) {
            while (blocks-- != 0u) {
                uint64_t r0, r1, r2, r3, r4, r5, r6, r7;
                uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
                __asm__ __volatile__(
                    "ldp %0, %1, [%16, #0]\n\t"
                    "ldp %2, %3, [%16, #16]\n\t"
                    "ldp %4, %5, [%16, #32]\n\t"
                    "ldp %6, %7, [%16, #48]\n\t"
                    "ldp %8, %9, [%16, #64]\n\t"
                    "ldp %10, %11, [%16, #80]\n\t"
                    "ldp %12, %13, [%16, #96]\n\t"
                    "ldp %14, %15, [%16, #112]\n\t"
                    : "=&r"(r0), "=&r"(r1), "=&r"(r2), "=&r"(r3),
                      "=&r"(r4), "=&r"(r5), "=&r"(r6), "=&r"(r7),
                      "=&r"(r8), "=&r"(r9), "=&r"(r10), "=&r"(r11),
                      "=&r"(r12), "=&r"(r13), "=&r"(r14), "=&r"(r15)
                    : "r"(s)
                    : "memory");
                r0 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r0);
                r1 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r1);
                r2 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r2);
                r3 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r3);
                r4 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r4);
                r5 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r5);
                r6 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r6);
                r7 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r7);
                r8 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r8);
                r9 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r9);
                r10 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r10);
                r11 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r11);
                r12 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r12);
                r13 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r13);
                r14 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r14);
                r15 = AGXW_USER_BLT_SWAR_RB_OPAQUE(r15);
                __asm__ __volatile__(
                    "stp %0, %1, [%16, #0]\n\t"
                    "stp %2, %3, [%16, #16]\n\t"
                    "stp %4, %5, [%16, #32]\n\t"
                    "stp %6, %7, [%16, #48]\n\t"
                    "stp %8, %9, [%16, #64]\n\t"
                    "stp %10, %11, [%16, #80]\n\t"
                    "stp %12, %13, [%16, #96]\n\t"
                    "stp %14, %15, [%16, #112]\n\t"
                    :
                    : "r"(r0), "r"(r1), "r"(r2), "r"(r3),
                      "r"(r4), "r"(r5), "r"(r6), "r"(r7),
                      "r"(r8), "r"(r9), "r"(r10), "r"(r11),
                      "r"(r12), "r"(r13), "r"(r14), "r"(r15),
                      "r"(d)
                    : "memory");
                s += 128u;
                d += 128u;
            }
        } else {
            while (blocks-- != 0u) {
                uint64_t r0, r1, r2, r3, r4, r5, r6, r7;
                uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
                __asm__ __volatile__(
                    "ldp %0, %1, [%16, #0]\n\t"
                    "ldp %2, %3, [%16, #16]\n\t"
                    "ldp %4, %5, [%16, #32]\n\t"
                    "ldp %6, %7, [%16, #48]\n\t"
                    "ldp %8, %9, [%16, #64]\n\t"
                    "ldp %10, %11, [%16, #80]\n\t"
                    "ldp %12, %13, [%16, #96]\n\t"
                    "ldp %14, %15, [%16, #112]\n\t"
                    : "=&r"(r0), "=&r"(r1), "=&r"(r2), "=&r"(r3),
                      "=&r"(r4), "=&r"(r5), "=&r"(r6), "=&r"(r7),
                      "=&r"(r8), "=&r"(r9), "=&r"(r10), "=&r"(r11),
                      "=&r"(r12), "=&r"(r13), "=&r"(r14), "=&r"(r15)
                    : "r"(s)
                    : "memory");
                r0 = AGXW_USER_BLT_SWAR_RB(r0);
                r1 = AGXW_USER_BLT_SWAR_RB(r1);
                r2 = AGXW_USER_BLT_SWAR_RB(r2);
                r3 = AGXW_USER_BLT_SWAR_RB(r3);
                r4 = AGXW_USER_BLT_SWAR_RB(r4);
                r5 = AGXW_USER_BLT_SWAR_RB(r5);
                r6 = AGXW_USER_BLT_SWAR_RB(r6);
                r7 = AGXW_USER_BLT_SWAR_RB(r7);
                r8 = AGXW_USER_BLT_SWAR_RB(r8);
                r9 = AGXW_USER_BLT_SWAR_RB(r9);
                r10 = AGXW_USER_BLT_SWAR_RB(r10);
                r11 = AGXW_USER_BLT_SWAR_RB(r11);
                r12 = AGXW_USER_BLT_SWAR_RB(r12);
                r13 = AGXW_USER_BLT_SWAR_RB(r13);
                r14 = AGXW_USER_BLT_SWAR_RB(r14);
                r15 = AGXW_USER_BLT_SWAR_RB(r15);
                __asm__ __volatile__(
                    "stp %0, %1, [%16, #0]\n\t"
                    "stp %2, %3, [%16, #16]\n\t"
                    "stp %4, %5, [%16, #32]\n\t"
                    "stp %6, %7, [%16, #48]\n\t"
                    "stp %8, %9, [%16, #64]\n\t"
                    "stp %10, %11, [%16, #80]\n\t"
                    "stp %12, %13, [%16, #96]\n\t"
                    "stp %14, %15, [%16, #112]\n\t"
                    :
                    : "r"(r0), "r"(r1), "r"(r2), "r"(r3),
                      "r"(r4), "r"(r5), "r"(r6), "r"(r7),
                      "r"(r8), "r"(r9), "r"(r10), "r"(r11),
                      "r"(r12), "r"(r13), "r"(r14), "r"(r15),
                      "r"(d)
                    : "memory");
                s += 128u;
                d += 128u;
            }
        }
        i = Pixels & ~(SIZE_T)31u;
    }
#endif

    if (!SwapRb && !ForceOpaque) {
        if (i < Pixels)
            RtlCopyMemory(Dst + i * 4u, Src + i * 4u, (Pixels - i) * 4u);
        return;
    }
    if ((((uintptr_t)Dst | (uintptr_t)Src) & 7u) == 0u) {
        const uint64_t alpha_mask =
            ForceOpaque ? UINT64_C(0xFF000000FF000000) : 0u;
        if (SwapRb) {
            while (i + 2u <= Pixels) {
                uint64_t v = *(const uint64_t *)(Src + i * 4u);
                *(uint64_t *)(Dst + i * 4u) =
                    AGXW_USER_BLT_SWAR_RB(v) | alpha_mask;
                i += 2u;
            }
        } else {
            while (i + 2u <= Pixels) {
                uint64_t v = *(const uint64_t *)(Src + i * 4u);
                *(uint64_t *)(Dst + i * 4u) = v | alpha_mask;
                i += 2u;
            }
        }
    }
    while (i < Pixels) {
        uint32_t v = *(const uint32_t *)(Src + i * 4u);
        if (SwapRb) {
            v = (v & UINT32_C(0xFF00FF00)) |
                ((v & UINT32_C(0x00FF0000)) >> 16) |
                ((v & UINT32_C(0x000000FF)) << 16);
        }
        *(uint32_t *)(Dst + i * 4u) = v | alpha32;
        i++;
    }
}

AGXW_USER_BLT_NO_SIMD
VOID AgxwUserBltCopyBand(
    PUCHAR Dst,
    SIZE_T DstPitch,
    const UCHAR *Src,
    SIZE_T SrcPitch,
    SIZE_T Pixels,
    SIZE_T RowFrom,
    SIZE_T RowTo,
    BOOLEAN SwapRb,
    BOOLEAN ForceOpaque,
    BOOLEAN CleanDstPoc)
{
    SIZE_T row;
    SIZE_T row_bytes = Pixels * 4u;

    for (row = RowFrom; row < RowTo; row++) {
        AgxwUserBltCopyRow(
            Dst + row * DstPitch,
            Src + row * SrcPitch,
            Pixels, SwapRb, ForceOpaque);
    }
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
    if (CleanDstPoc && RowTo > RowFrom && row_bytes != 0u) {
        __dsb(_ARM64_BARRIER_ISHST);
        if (row_bytes == DstPitch) {
            uintptr_t addr = (uintptr_t)(Dst + RowFrom * DstPitch) & ~(uintptr_t)63u;
            uintptr_t end = (uintptr_t)(Dst + RowTo * DstPitch);
            while (addr < end) {
                __asm__ __volatile__("dc cvac, %0" :: "r"(addr) : "memory");
                addr += 64u;
            }
        } else {
            for (row = RowFrom; row < RowTo; row++) {
                uintptr_t addr = (uintptr_t)(Dst + row * DstPitch) & ~(uintptr_t)63u;
                uintptr_t end = (uintptr_t)(Dst + row * DstPitch + row_bytes);
                while (addr < end) {
                    __asm__ __volatile__("dc cvac, %0" :: "r"(addr) : "memory");
                    addr += 64u;
                }
            }
        }
        __dsb(_ARM64_BARRIER_SY);
    } else {
        _DataSynchronizationBarrier();
    }
#else
    UNREFERENCED_PARAMETER(CleanDstPoc);
    KeMemoryBarrier();
#endif
}

#if defined(_M_ARM64) && defined(_KERNEL_MODE)
static VOID AgxwSnapCopyWorker(_In_ PVOID Context)
{
    AGXW_SNAP_HELPER_CTX *ctx = (AGXW_SNAP_HELPER_CTX *)Context;
    AGXW_G17_PRIMARY_POOL *pool = ctx->Pool;
    ULONG idx = ctx->Index;
    GROUP_AFFINITY prevAff;
    BOOLEAN pinned;

    /* Pin onto performance cores at priority 24 (matching DisplayFlipThread)
     * so snapshot copies never stall on an E-core straggler or suffer priority
     * inversion while DisplayFlipThread holds DeviceLock. */
    pinned = AgxwPinCurrentThreadToPerfCores(&prevAff);
    (VOID)KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 8);
    for (;;) {
        (VOID)KeWaitForSingleObject(&pool->SnapWakeEvents[idx], Executive,
                                    KernelMode, FALSE, NULL);
        if (InterlockedCompareExchange(&pool->SnapStop, 0, 0) != 0)
            break;
        if (pool->SnapSliceFrom[idx] < pool->SnapSliceTo[idx]) {
            if (pool->SnapBltActive) {
                AgxwUserBltCopyBand(
                    pool->SnapBltDst, pool->SnapBltDstPitch,
                    pool->SnapBltSrc, pool->SnapBltSrcPitch,
                    pool->SnapBltPixels,
                    pool->SnapSliceFrom[idx], pool->SnapSliceTo[idx],
                    pool->SnapBltSwapRb, pool->SnapBltForceOpaque,
                    pool->SnapBltCleanDstPoc);
            } else {
                AgxwStandardSnapshotCopyRange(
                    pool, pool->SnapTarget, pool->SnapSrc,
                    pool->SnapPieceFrom, pool->SnapSliceFrom[idx],
                    pool->SnapSliceTo[idx], pool->SnapSwizzleRb);
            }
        }
        if (InterlockedDecrement(&pool->SnapRemaining) == 0)
            (VOID)KeSetEvent(&pool->SnapDoneEvent, IO_NO_INCREMENT, FALSE);
    }
    if (pinned)
        KeRevertToUserGroupAffinityThread(&prevAff);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID AgxwG17StartPrimaryPoolHelpers(AGXW_G17_PRIMARY_POOL *pool)
{
    ULONG cpus = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    ULONG pcores = AgxwQueryPerfCoreCount();
    ULONG target = 0u;
    ULONG created = 0u;

    if (pcores >= 2u) {
        target = pcores - 1u;
        if (target > AGXW_SNAP_HELPER_THREADS)
            target = AGXW_SNAP_HELPER_THREADS;
    } else if (pcores == 0u && cpus >= 8u) {
        target = AGXW_SNAP_HELPER_THREADS;
    }
    if (target == 0u)
        return;
    KeInitializeEvent(&pool->SnapDoneEvent, SynchronizationEvent, FALSE);
    (VOID)InterlockedExchange(&pool->SnapStop, 0);
    for (ULONG i = 0u; i < target; i++) {
        OBJECT_ATTRIBUTES attrs;
        HANDLE handle = NULL;
        PKTHREAD thread = NULL;
        NTSTATUS st;

        KeInitializeEvent(&pool->SnapWakeEvents[i], SynchronizationEvent, FALSE);
        pool->SnapCtx[i].Pool = pool;
        pool->SnapCtx[i].Index = i;
        InitializeObjectAttributes(&attrs, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        st = PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, &attrs, NULL, NULL,
                                  AgxwSnapCopyWorker, &pool->SnapCtx[i]);
        if (!NT_SUCCESS(st))
            break;
        st = ObReferenceObjectByHandle(handle, THREAD_ALL_ACCESS, NULL, KernelMode,
                                       (PVOID *)&thread, NULL);
        (VOID)ZwClose(handle);
        if (!NT_SUCCESS(st)) {
            (VOID)InterlockedExchange(&pool->SnapStop, 1);
            (VOID)KeSetEvent(&pool->SnapWakeEvents[i], IO_NO_INCREMENT, FALSE);
            break;
        }
        pool->SnapThreads[i] = thread;
        created++;
    }
    if (created != target) {
        (VOID)InterlockedExchange(&pool->SnapStop, 1);
        for (ULONG i = 0u; i < created; i++)
            (VOID)KeSetEvent(&pool->SnapWakeEvents[i], IO_NO_INCREMENT, FALSE);
        for (ULONG i = 0u; i < created; i++) {
            (VOID)KeWaitForSingleObject(pool->SnapThreads[i], Executive,
                                        KernelMode, FALSE, NULL);
            ObDereferenceObject(pool->SnapThreads[i]);
            pool->SnapThreads[i] = NULL;
        }
        pool->SnapHelperCount = 0u;
        return;
    }
    pool->SnapHelperCount = target;
}
#endif

VOID AgxwG17StopPrimaryPoolHelpers(PAGXW_ADAPTER Adapter)
{
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
    AGXW_G17_PRIMARY_POOL *pool;
    PKTHREAD threads[AGXW_SNAP_HELPER_THREADS];
    ULONG count = 0u;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    pool = (AGXW_G17_PRIMARY_POOL *)Adapter->G17PrimaryPool;
    if (pool != NULL && pool->SnapHelperCount > 0u) {
        count = pool->SnapHelperCount;
        pool->SnapHelperCount = 0u;
        (VOID)InterlockedExchange(&pool->SnapStop, 1);
        for (ULONG i = 0u; i < count; i++) {
            threads[i] = pool->SnapThreads[i];
            pool->SnapThreads[i] = NULL;
        }
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (count == 0u)
        return;
    for (ULONG i = 0u; i < count; i++)
        (VOID)KeSetEvent(&pool->SnapWakeEvents[i], IO_NO_INCREMENT, FALSE);
    for (ULONG i = 0u; i < count; i++) {
        if (threads[i] != NULL) {
            (VOID)KeWaitForSingleObject(threads[i], Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(threads[i]);
        }
    }
#else
    AGXW_UNUSED(Adapter);
#endif
}

NTSTATUS AgxwG17InitializePrimaryPool(PAGXW_ADAPTER Adapter)
{
    AGXW_G17_PRIMARY_POOL *pool;
    PHYSICAL_ADDRESS low, high, boundary;
    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
    struct agxw_unified_snapshot_slot_v1 *record;
    ULONG requested = 0;
    const struct agxw_hardware_profile *profile;
    uint64_t paLimit;
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !agxw_profile_is_unified(AgxwHardwareProfile(Adapter)) ||
        !Adapter->G17PrimaryWriteContract || Adapter->Started ||
        Adapter->Stopping || Adapter->G17PrimaryPool != NULL)
        return STATUS_INVALID_DEVICE_STATE;
    profile = AgxwHardwareProfile(Adapter);
    paLimit = (profile->uat.oas != 0u) ? (UINT64_C(1) << profile->uat.oas) : (UINT64_C(1) << 42);
    pool = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*pool), 'pPGA');
    if (pool == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    pool->TotalPages =
        agxw_profile_is_g14_v27_2(profile)
            ? AGXW_G17_PRIMARY_PAGES_J313
            : (profile->id == AGXW_PROFILE_J514S
                   ? AGXW_G17_PRIMARY_PAGES_J514S
                   : ((agxw_profile_is_g15(profile) || agxw_profile_is_g16x(profile))
                          ? AGXW_G17_PRIMARY_PAGES_J516C
                          : (agxw_profile_is_g18(profile)
                                 ? AGXW_G17_PRIMARY_PAGES_J804
                                 : AGXW_G17_PRIMARY_PAGES_J813)));
    pool->TotalChunks = pool->TotalPages / AGXW_G17_PRIMARY_CHUNK_PAGES;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(paLimit - 1u);
    boundary.QuadPart = 0;
    for (ULONG chunk = 0; chunk < pool->TotalChunks; chunk++) {
        uint64_t raw, aligned;
        pool->Raw[chunk] = MmAllocateContiguousMemorySpecifyCacheNode(
            AGXW_G17_PRIMARY_CHUNK_BYTES, low, high, boundary,
            MmNonCached, MM_ANY_NODE_OK);
        if (pool->Raw[chunk] == NULL) goto Fail;
        raw = (uint64_t)MmGetPhysicalAddress(pool->Raw[chunk]).QuadPart;
        if (raw == 0 || raw > paLimit - AGXW_G17_PRIMARY_CHUNK_BYTES) {
            status = STATUS_INVALID_ADDRESS; goto Fail;
        }
        aligned = (raw + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) &
                  ~((uint64_t)NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
        for (ULONG page = 0; page < AGXW_G17_PRIMARY_CHUNK_PAGES; page++) {
            ULONG index = chunk * AGXW_G17_PRIMARY_CHUNK_PAGES + page;
            pool->Physical[index] = aligned + (uint64_t)page * NTASI_AGX_BO_UAT_PAGE_SIZE;
            pool->Cpu[index] = (PUCHAR)pool->Raw[chunk] + (SIZE_T)(aligned - raw) +
                              (SIZE_T)page * NTASI_AGX_BO_UAT_PAGE_SIZE;
        }
    }
    /* U1a (0.20.3.0): the slot parameter, read once here. 1 takes mode 1's own
     * write-combined chunks now, never at a reservation; a refusal keeps the
     * released pool slots (mode 0), recorded, and pool init still succeeds.
     * Absent, 0 or anything else is mode 0. */
    record = &pool->SlotRecord;
    record->magic = AGXW_UNIFIED_SNAPSHOT_SLOT_MAGIC;
    record->version = AGXW_UNIFIED_SNAPSHOT_SLOT_VERSION;
    record->bytes = (uint32_t)sizeof(*record);
    record->requested = AGXW_UNIFIED_SNAPSHOT_SLOT_ABSENT;
    record->applied = AGXW_UNIFIED_SNAPSHOT_SLOT_RELEASED;
    record->copy_loop_requested = AGXW_UNIFIED_SNAPSHOT_SLOT_ABSENT;
    if (AgxwG17PoolParameter(Adapter, L"AgxwSnapshotSlotCache", &requested))
        record->requested = requested;
    if (record->requested == AGXW_UNIFIED_SNAPSHOT_SLOT_OWN_WC) {
        NTSTATUS own = AgxwG17OwnSlotChunksAllocate(pool, low, high, boundary);
        record->status = (int32_t)own;
        if (NT_SUCCESS(own)) {
            pool->SlotOwnReady = TRUE;
            record->own_capacity_pages = AGXW_G17_OWN_PAGES_PER_SLOT;
        }
    } else if (record->requested != AGXW_UNIFIED_SNAPSHOT_SLOT_ABSENT &&
               record->requested != AGXW_UNIFIED_SNAPSHOT_SLOT_RELEASED) {
        record->status = (int32_t)STATUS_NOT_SUPPORTED; /* unknown: mode 0 */
    }
    RtlInitializeBitMap(&pool->Used, pool->Bits, pool->TotalPages);
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
    if (agxw_profile_is_unified(profile))
        AgxwG17StartPrimaryPoolHelpers(pool);
#endif
    KeMemoryBarrier();
    Adapter->G17PrimaryPool = pool;
    AgxwStandardSnapshotSlotRecordWrite(Adapter, record, FALSE);
    /* Successful pools remain session-owned until reboot. Returning a surface
     * lease below reuses pages, never frees physical memory behind firmware. */
    return STATUS_SUCCESS;
Fail:
    for (ULONG chunk = 0; chunk < pool->TotalChunks; chunk++)
        if (pool->Raw[chunk] != NULL)
            MmFreeContiguousMemorySpecifyCache(pool->Raw[chunk],
                AGXW_G17_PRIMARY_CHUNK_BYTES, MmNonCached);
    ExFreePoolWithTag(pool, 'pPGA');
    return status;
}

static NTSTATUS AgxwG17PrimaryPoolLease(PAGXW_ADAPTER Adapter, ULONG Pages,
    uint64_t *Physical, PVOID *Cpu, ULONG *First, ULONG **IndicesOut)
{
    AGXW_G17_PRIMARY_POOL *pool;
    ULONG first;
    if (Adapter == NULL || !Adapter->G17PrimaryWriteContract ||
        Physical == NULL || Cpu == NULL || First == NULL || IndicesOut == NULL ||
        Pages == 0 || Pages > AGXW_G17_PRIMARY_PAGES_MAX ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    *IndicesOut = NULL;
    AgxwMemoryLock(Adapter);
    pool = Adapter->G17PrimaryPool;
    if (pool == NULL || Adapter->Stopping) {
        AgxwMemoryUnlock(Adapter); return STATUS_DEVICE_NOT_READY;
    }
    if (Pages > pool->TotalPages || pool->Leased > pool->TotalPages - Pages) {
        AgxwMemoryUnlock(Adapter); return STATUS_INSUFFICIENT_RESOURCES;
    }
    first = RtlFindClearBitsAndSet(&pool->Used, Pages, 0);
    if (first != MAXULONG) {
        for (ULONG i = 0; i < Pages; i++) {
            Physical[i] = pool->Physical[first + i];
            Cpu[i] = pool->Cpu[first + i];
        }
        pool->Leased += Pages;
        *First = first;
        AgxwMemoryUnlock(Adapter);
    } else {
        /* Contiguous bitmap run unavailable due to mixed-size primary
         * fragmentation, but total free pages >= Pages. Gather non-contiguous
         * pool pages; every page is already tracked independently in Physical
         * and Cpu arrays. */
        ULONG *indices = (ULONG *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
            (SIZE_T)Pages * sizeof(*indices), AGXW_ALLOCATION_SHADOW_POOL_TAG);
        if (indices == NULL) {
            AgxwMemoryUnlock(Adapter); return STATUS_INSUFFICIENT_RESOURCES;
        }
        ULONG gathered = 0;
        ULONG hint = 0;
        while (gathered < Pages) {
            ULONG idx = RtlFindClearBitsAndSet(&pool->Used, 1u, hint);
            if (idx == MAXULONG) {
                for (ULONG j = 0; j < gathered; j++)
                    RtlClearBits(&pool->Used, indices[j], 1u);
                AgxwMemoryUnlock(Adapter);
                ExFreePoolWithTag(indices, AGXW_ALLOCATION_SHADOW_POOL_TAG);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            indices[gathered] = idx;
            Physical[gathered] = pool->Physical[idx];
            Cpu[gathered] = pool->Cpu[idx];
            gathered++;
            hint = (idx + 1u < pool->TotalPages) ? (idx + 1u) : 0u;
        }
        pool->Leased += Pages;
        *First = MAXULONG;
        *IndicesOut = indices;
        AgxwMemoryUnlock(Adapter);
    }
    /* Pages are exclusively reserved in pool->Used; zero MmNonCached backing
     * outside DeviceLock so primary creation never stalls DWM submits. */
    for (ULONG i = 0; i < Pages; i++) {
        RtlZeroMemory(Cpu[i], NTASI_AGX_BO_UAT_PAGE_SIZE);
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static VOID AgxwG17PrimaryPoolRelease(PAGXW_ADAPTER Adapter, ULONG First,
    ULONG Pages, ULONG *Indices)
{
    AGXW_G17_PRIMARY_POOL *pool;
    AgxwMemoryLock(Adapter);
    pool = Adapter->G17PrimaryPool;
    if (pool == NULL || Pages == 0 || Pages > pool->TotalPages ||
        pool->Leased < Pages) {
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575839u, (ULONG_PTR)Adapter, First, Pages);
    }
    if (Indices != NULL) {
        for (ULONG i = 0; i < Pages; i++) {
            ULONG idx = Indices[i];
            if (idx >= pool->TotalPages || !RtlAreBitsSet(&pool->Used, idx, 1u)) {
                KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                    0x41575839u, (ULONG_PTR)Adapter, idx, Pages);
            }
            RtlClearBits(&pool->Used, idx, 1u);
        }
        pool->Leased -= Pages;
        AgxwMemoryUnlock(Adapter);
        ExFreePoolWithTag(Indices, AGXW_ALLOCATION_SHADOW_POOL_TAG);
        return;
    }
    if (First > pool->TotalPages - Pages ||
        !RtlAreBitsSet(&pool->Used, First, Pages)) {
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575839u, (ULONG_PTR)Adapter, First, Pages);
    }
    RtlClearBits(&pool->Used, First, Pages);
    pool->Leased -= Pages;
    AgxwMemoryUnlock(Adapter);
}

/* Session-owned slots are shared by every standard primary. Reserve both
 * atomically; no per-allocation snapshot multiplication or live resizing. */
NTSTATUS AgxwStandardSnapshotsReserve(PAGXW_ADAPTER Adapter, ULONG Pages)
{
    AGXW_G17_PRIMARY_POOL *pool;
    NTSTATUS status = STATUS_SUCCESS;
    struct agxw_unified_snapshot_slot_v1 record;
    BOOLEAN recorded = FALSE;
    if (Pages == 0 || Pages > AGXW_G17_STANDARD_SNAPSHOT_MAX_PAGES)
        return STATUS_NOT_SUPPORTED;
    AgxwMemoryLock(Adapter);
    pool = Adapter->G17PrimaryPool;
    if (pool == NULL || Adapter->Stopping) status = STATUS_DEVICE_NOT_READY;
    else if (pool->Snapshots[0].Pages != 0) {
        if (Pages > pool->Snapshots[0].Pages || pool->Snapshots[1].Pages != pool->Snapshots[0].Pages)
            status = STATUS_NOT_SUPPORTED;
    } else if (pool->SlotOwnReady && Pages <= AGXW_G17_OWN_PAGES_PER_SLOT) {
        /* U1a mode 1: the slots are published in their own chunks; no pool
         * page is taken. */
        for (UINT slot = 0; slot < 2; slot++) {
            pool->Snapshots[slot].OwnChunks = TRUE;
            pool->Snapshots[slot].First = 0;
            pool->Snapshots[slot].Pages = Pages;
        }
        pool->SlotRecord.applied = AGXW_UNIFIED_SNAPSHOT_SLOT_OWN_WC;
    } else {
        /* Mode 0, the released path. Mode 1's chunks too small for this
         * reservation (another mode size): recorded, and they stay unused. */
        if (pool->SlotOwnReady)
            pool->SlotRecord.status = (int32_t)STATUS_BUFFER_TOO_SMALL;
        ULONG first = RtlFindClearBitsAndSet(&pool->Used, Pages, 0);
        ULONG second = first == MAXULONG ? MAXULONG : RtlFindClearBitsAndSet(&pool->Used, Pages, 0);
        if (second == MAXULONG) {
            if (first != MAXULONG) RtlClearBits(&pool->Used, first, Pages);
            status = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            pool->Snapshots[0].First = first;
            pool->Snapshots[1].First = second;
            pool->Snapshots[0].Pages = pool->Snapshots[1].Pages = Pages;
            pool->Leased += 2 * Pages;
        }
    }
    if (NT_SUCCESS(status) && !pool->SlotRecorded && pool->Snapshots[0].Pages != 0) {
        pool->SlotRecorded = TRUE;
        pool->SlotRecord.slot_pages = pool->Snapshots[0].Pages;
        record = pool->SlotRecord;
        recorded = TRUE;
    }
    AgxwMemoryUnlock(Adapter);
    /* The first reservation makes applied final: that record gets one key
     * flush (it is what a boot after a bugcheck must find). */
    if (recorded)
        AgxwStandardSnapshotSlotRecordWrite(Adapter, &record, TRUE);
    return status;
}

BOOLEAN AgxwG17PrimaryPlanValid(const struct agxw_allocation_plan *Plan)
{
    return Plan->primary && Plan->direct_scanout && Plan->shareable &&
           !Plan->cpu_visible && !Plan->cached && !Plan->shadow_cached &&
           !Plan->vm_private && !Plan->scanout_donor && !Plan->adopt_content &&
           !Plan->sparse_shadow && !Plan->native_local;
}

BOOLEAN AgxwG17StandardPrimaryPlanValid(const struct agxw_allocation_plan *Plan)
{
    return Plan->flags == (AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SHAREABLE |
                          (Plan->flags & AGXW_ALLOC_PITCH_ALIGN128)) &&
           Plan->primary && Plan->shareable && Plan->cpu_visible &&
           !Plan->direct_scanout && !Plan->cached && !Plan->vm_private &&
           !Plan->scanout_donor && !Plan->adopt_content && !Plan->native_local;
}

/* L3 (FAILURE-MODES-user-present-path-2.md): Present's record of its source. */
_Use_decl_annotations_
BOOLEAN AgxwAllocationPlanStandardPrimary(const struct agxw_allocation_plan *Plan)
{
    return Plan != NULL && AgxwG17StandardPrimaryPlanValid(Plan);
}

BOOLEAN AgxwStandardPrimary(const AGXW_ALLOCATION *Allocation)
{
    return Allocation != NULL && Allocation->Adapter->G17PrimaryWriteContract &&
           AgxwG17StandardPrimaryPlanValid(&Allocation->Plan);
}

/* DeviceLock held by aperture paging. Immutable DCP snapshots no longer
 * depend on these PFNs, but accepted GPU/CPU work does. PrimaryCpuWriteFailed
 * is a content quarantine, not work in flight (its write cleared
 * PrimaryCpuWriteActive in the same step): it keeps the partial contents from
 * being displayed or written again, and must not refuse Windows' map or unmap
 * of the backing, which is fatal (FAILURE-MODES-user-present-path.md A3). */
NTSTATUS AgxwStandardBackingMutationReadyLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    PAGXW_ALLOCATION a = AgxwAllocationFromDriverHandle(Handle, Adapter);
    if (!AgxwStandardPrimary(a)) return STATUS_SUCCESS;
    return a->StandardGpuActive || a->PrimaryCpuWriteActive ||
        a->SubmissionReferenceCount != 0 || a->ReadMappingReferenceCount != 0
        ? STATUS_DEVICE_BUSY : STATUS_SUCCESS;
}

/* Ruling 2 (a forced map or unmap): the busy terms above are the GPU as user
 * (StandardGpuActive, SubmissionReferenceCount, and ReadMappingReferenceCount,
 * which only keeps the allocation's identity for a cached VM epoch and "must
 * not block paging", core/agxw_queue.h) and the kernel's own CPU writer
 * (PrimaryCpuWriteActive). Only the GPU may be forced. Both CPU writers
 * (AgxwStandardCddLocked; AgxwPrimaryCpuBeginLocked to AgxwPrimaryCpuEndLocked)
 * set and clear the flag inside one DeviceLock critical section with no wait,
 * so a map or unmap, holding that lock, finds it set only if a writer failed
 * to clear it. */
BOOLEAN AgxwStandardBackingCpuUserLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    PAGXW_ALLOCATION a = AgxwAllocationFromDriverHandle(Handle, Adapter);
    return AgxwStandardPrimary(a) && a->PrimaryCpuWriteActive ? TRUE : FALSE;
}

/* Part 3: the mark is kept on every allocation, not only standard primaries:
 * the aperture VIRTUAL_TRANSFER and VIRTUAL_FILL are class B users of any
 * allocation's pages and look at it before every chunk. */
VOID AgxwStandardBackingRevokeCpuUsersLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    PAGXW_ALLOCATION a = AgxwAllocationFromDriverHandle(Handle, Adapter);
    if (a != NULL)
        (VOID)InterlockedExchange(&a->BackingRevoked, 1);
}

VOID AgxwStandardBackingClearRevokedLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    PAGXW_ALLOCATION a = AgxwAllocationFromDriverHandle(Handle, Adapter);
    if (a != NULL)
        (VOID)InterlockedExchange(&a->BackingRevoked, 0);
}

_Use_decl_annotations_
BOOLEAN AgxwAllocationBackingRevokedLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    PAGXW_ALLOCATION a = AgxwAllocationFromDriverHandle(Handle, Adapter);
    return a != NULL && InterlockedCompareExchange(&a->BackingRevoked, 0, 0) != 0 ? TRUE : FALSE;
}

NTSTATUS AgxwMemoryPrimaryArenaReserve(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation,
    SIZE_T LeafCount)
{
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Allocation == NULL ||
        !Allocation->Plan.primary || LeafCount == 0u ||
        LeafCount > MAXULONG)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(
            &Adapter->AllocationPrimaryArenaFaultMode, 0, 0) != 0)
        status = STATUS_INSUFFICIENT_RESOURCES;
    else
        Allocation->PrimaryArenaReserved = TRUE;
    if (NT_SUCCESS(status))
        (VOID)InterlockedIncrement(
            &Adapter->AllocationPrimaryArenaReserveCount);
    else
        (VOID)InterlockedIncrement(
            &Adapter->AllocationPrimaryArenaFailureCount);
    (VOID)InterlockedExchange(
        &Adapter->AllocationPrimaryArenaLastStatus, (LONG)status);
    return status;
}

NTSTATUS AgxwMemoryPrimaryArenaAttach(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation)
{
    SIZE_T index;

    if (Adapter == NULL || Allocation == NULL ||
        !Allocation->PrimaryArenaReserved ||
        Allocation->FallbackRecords == NULL ||
        Allocation->ShadowPageCount == 0u)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < Allocation->ShadowPageCount; index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &Allocation->FallbackRecords[index];

        if (record->Backing.Mdl == NULL ||
            record->Backing.CpuAddress == NULL ||
            record->Backing.PhysicalPages == NULL ||
            record->Alias.Mdl == NULL)
            return STATUS_INVALID_DEVICE_STATE;
    }
    return STATUS_SUCCESS;
}

static VOID AgxwMemoryPrimaryArenaReleaseReservation(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation)
{
    if (Adapter == NULL || Allocation == NULL ||
        !Allocation->PrimaryArenaReserved)
        return;
    Allocation->PrimaryArenaReserved = FALSE;
    (VOID)InterlockedIncrement(
        &Adapter->AllocationPrimaryArenaReleaseCount);
    (VOID)InterlockedExchange(
        &Adapter->AllocationPrimaryArenaLastStatus, STATUS_SUCCESS);
}

_Use_decl_annotations_
BOOLEAN AgxwGetAllocationPagingPlan(
    PAGXW_ADAPTER Adapter,
    HANDLE AllocationHandle,
    struct agxw_allocation_plan *Plan)
{
    const AGXW_ALLOCATION *allocation;

    if (Plan == NULL) {
        return FALSE;
    }
    RtlZeroMemory(Plan, sizeof(*Plan));
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL) {
        return FALSE;
    }
    *Plan = allocation->Plan;
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AgxwGetAllocationBindingIdentityLocked(
    PAGXW_ADAPTER Adapter,
    HANDLE AllocationHandle,
    uintptr_t *AllocationCookie,
    uint64_t *AllocationGeneration,
    enum agxw_direct_cache_class *CacheClass)
{
    const AGXW_ALLOCATION *allocation;

    if (AllocationCookie != NULL)
        *AllocationCookie = (uintptr_t)0u;
    if (AllocationGeneration != NULL)
        *AllocationGeneration = 0u;
    if (CacheClass != NULL)
        *CacheClass = AGXW_DIRECT_CACHE_UNKNOWN;
    if (Adapter == NULL || AllocationHandle == NULL ||
        AllocationCookie == NULL || AllocationGeneration == NULL ||
        CacheClass == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    if (allocation == NULL || allocation->CreateGeneration == 0u)
        return FALSE;
    *AllocationCookie = (uintptr_t)allocation;
    *AllocationGeneration = allocation->CreateGeneration;
    *CacheClass = allocation->Plan.cached != 0u
                      ? AGXW_DIRECT_CACHE_WRITEBACK
                      : AGXW_DIRECT_CACHE_WRITECOMBINED;
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AgxwAllocationGetDirectBindingCountLocked(
    PAGXW_ADAPTER Adapter,
    uintptr_t AllocationCookie,
    uint64_t AllocationGeneration,
    ULONG *LiveCountOut)
{
    const AGXW_ALLOCATION *allocation;

    if (LiveCountOut != NULL)
        *LiveCountOut = 0u;
    if (Adapter == NULL || AllocationCookie == (uintptr_t)0u ||
        AllocationGeneration == 0u || LiveCountOut == NULL)
        return FALSE;
    allocation = (const AGXW_ALLOCATION *)AllocationCookie;
    if (!AgxwAllocationValid(allocation, Adapter) ||
        allocation->CreateGeneration != AllocationGeneration)
        return FALSE;
    *LiveCountOut = allocation->DirectBindingLiveCount;
    return TRUE;
}

_Use_decl_annotations_
VOID AgxwAllocationAdjustDirectBindingCountLocked(
    PAGXW_ADAPTER Adapter,
    uintptr_t AllocationCookie,
    uint64_t AllocationGeneration,
    LONG Delta)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || AllocationCookie == (uintptr_t)0u ||
        AllocationGeneration == 0u || Delta == 0)
        return;
    allocation = (AGXW_ALLOCATION *)AllocationCookie;
    if (!AgxwAllocationValid(allocation, Adapter) ||
        allocation->CreateGeneration != AllocationGeneration)
        return;
    if (Delta > 0) {
        allocation->DirectBindingLiveCount += (ULONG)Delta;
    } else {
        ULONG dec = (ULONG)(-Delta);
        if (allocation->DirectBindingLiveCount >= dec)
            allocation->DirectBindingLiveCount -= dec;
        else
            allocation->DirectBindingLiveCount = 0u;
    }
}

/* VidMm's MAP_APERTURE_SEGMENT MDL is callback-scoped: it commonly disappears
 * before the GPU completes. Keep an independent MDL *description* of the
 * still-resident allocation PFNs for each bound native page. We do not lock,
 * unlock, allocate, or free the underlying pages; VidMm residency owns them.
 * The alias is released before the corresponding UAT binding is discarded. */
VOID AgxwMemorySourceAliasRelease(
    PAGXW_ALLOCATION_SOURCE_ALIAS Alias)
{
    PMDL mdl;

    if (Alias == NULL) {
        return;
    }
    mdl = Alias->Mdl;
    if (mdl != NULL)
        mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    RtlZeroMemory(Alias, sizeof(*Alias));
    Alias->Mdl = mdl;
}

/* Which reservation a slot names.  Slots below AGXW_SOURCE_ALIAS_SCRATCH_COUNT
 * are the two single-page windows; AGXW_SOURCE_ALIAS_BATCH_SLOT is the one
 * batched window.  Both are reserved by StartDevice and both are leased
 * through the same mask, so the exclusion invariant, the IRQL ceiling and the
 * unmap bugcheck below cover the batched window for free. */
static PVOID AgxwMemorySourceAliasWindow(
    const AGXW_ADAPTER *Adapter, ULONG Slot)
{
    if (Adapter == NULL)
        return NULL;
    if (Slot == AGXW_SOURCE_ALIAS_BATCH_SLOT)
        return Adapter->AllocationSourceAliasBatchScratch;
    if (Slot == AGXW_CDD_BATCH_DESTINATION_SLOT)
        return Adapter->AllocationCddDestinationBatchScratch;
    if (Slot < AGXW_SOURCE_ALIAS_SCRATCH_COUNT)
        return Adapter->AllocationSourceAliasScratch[Slot];
    return NULL;
}

PVOID AgxwMemorySourceAliasMapLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    ULONG Slot)
{
    PVOID window = AgxwMemorySourceAliasWindow(Adapter, Slot);
    PVOID mapping;
    ULONG bit;

    if (Adapter == NULL || Alias == NULL || Alias->Mdl == NULL ||
        (Alias->Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0 ||
        Slot > AGXW_CDD_BATCH_DESTINATION_SLOT ||
        KeGetCurrentIrql() > APC_LEVEL ||
        window == NULL)
        {
        if (Adapter != NULL && Alias != NULL && Alias->Mdl == NULL) {
            (VOID)InterlockedIncrement(&Adapter->AliasMapNullNoMdl);
        } else if (Adapter != NULL && Alias != NULL &&
                   Alias->Mdl != NULL &&
                   (Alias->Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0) {
            /* v93: the ONE previously uncounted NULL branch, and it was the
             * live 0.1.601 failure: an alias whose MDL exists but was never
             * BOUND (MDL_PAGES_LOCKED is set only by
             * AgxwMemorySourceAliasBind).  All four causes now count. */
            (VOID)InterlockedIncrement(&Adapter->AliasMapNullUnbound);
        }
        return NULL;
    }
    bit = 1u << Slot;
    if ((Adapter->AllocationSourceAliasScratchMask & bit) != 0u) {
        (VOID)InterlockedIncrement(&Adapter->AliasMapNullSlotBusy);
        return NULL;
    }
    Adapter->AllocationSourceAliasScratchMask |= bit;
    mapping = MmMapLockedPagesWithReservedMapping(
        window,
        AGXW_ALLOCATION_ALIAS_MAPPING_TAG,
        Alias->Mdl, Alias->CacheType);
    if (mapping == NULL) {
        Adapter->AllocationSourceAliasScratchMask &= ~bit;
        (VOID)InterlockedIncrement(&Adapter->AliasMapNullMapFailed);
        (VOID)InterlockedExchange(
            &Adapter->AliasMapFailByteCount,
            (LONG)MmGetMdlByteCount(Alias->Mdl));
        (VOID)InterlockedExchange(
            &Adapter->AliasMapFailByteOffset,
            (LONG)MmGetMdlByteOffset(Alias->Mdl));
    }
    return mapping;
}

VOID AgxwMemorySourceAliasUnmapLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    PVOID Mapping,
    ULONG Slot)
{
    ULONG bit;

    if (Adapter == NULL || Alias == NULL || Alias->Mdl == NULL ||
        Mapping == NULL || Slot > AGXW_CDD_BATCH_DESTINATION_SLOT ||
        KeGetCurrentIrql() > APC_LEVEL)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575836u, (ULONG_PTR)Adapter,
                     (ULONG_PTR)Mapping, Slot);
    bit = 1u << Slot;
    if ((Adapter->AllocationSourceAliasScratchMask & bit) == 0u)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575836u, (ULONG_PTR)Adapter,
                     (ULONG_PTR)Mapping, Slot + 0x100u);
    MmUnmapReservedMapping(
        Mapping, AGXW_ALLOCATION_ALIAS_MAPPING_TAG, Alias->Mdl);
    Adapter->AllocationSourceAliasScratchMask &= ~bit;
}

/* ---------------------------------------------------------------------------
 * BATCHED source-alias mapping.
 *
 * A whole-surface fallback refresh used to take the single-page window above
 * once per native page: 1452 MmMapLockedPagesWithReservedMapping /
 * MmUnmapReservedMapping pairs for one 3024x1964 BGRA primary.  Every unmap
 * is a TLB shootdown that IPIs all ten processors, and the refresh runs on
 * every flip cache-hit, so a composing desktop kept the machine in a
 * permanent shootdown storm.  Measured live 2026-08-19, mid-boot:
 *
 *   cpu 4  ntoskrnl!KxFlushMultipleTb <- MiFlushTbList <- MiUnmapMdlCommon
 *          <- MmUnmapReservedMapping <- AppleAgxWddm.sys
 *   all other CPUs parked in ntoskrnl!HalProcessorIdle -- starved.
 *
 * A RUN of consecutive records is instead described by one scratch MDL whose
 * PFN array is the concatenation of the per-record alias PFN arrays, mapped
 * once into one adapter-lifetime reservation.  That is sound because the
 * per-record alias is nothing BUT durable source-PFN identity for pages VidMm
 * keeps resident (see AGXW_ALLOCATION_SOURCE_ALIAS and
 * AgxwMemorySourceAliasBind): the batch borrows the same PFNs under the same
 * MDL_PAGES_LOCKED contract and owns no page lifetime of its own.
 *
 * A SECOND scratch MDL describes the same run's backing pages, so the three
 * KeFlushIoBuffers the per-page path performed per page become three per run
 * over exactly the same physical pages.  No cache maintenance is dropped.
 *
 * This is NOT the persistent per-alias mapping reverted on 2026-08-18 (see the
 * historical note on AGXW_ALLOCATION_SOURCE_ALIAS): the batch mapping is taken
 * and released inside one copy, under the same lock, so nothing cached here
 * can outlive a rebind.
 * ------------------------------------------------------------------------ */





















static SIZE_T AgxwMemoryBatchMdlBytes(SIZE_T NativePages)
{
    SIZE_T bytes = sizeof(MDL) +
        NativePages * (SIZE_T)NTASI_AGX_BO_SHADOW_MAX_SUBPAGES *
            sizeof(PFN_NUMBER);

    return ALIGN_UP_BY(bytes, MEMORY_ALLOCATION_ALIGNMENT);
}

static VOID AgxwDisplaySeedWindowRelease(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || Adapter->DisplaySeedSourceMdl == NULL)
        return;
    RtlZeroMemory(Adapter->DisplaySeedSourceMdl,
                  Adapter->DisplaySeedSourceMdlBytes);
    ExFreePoolWithTag(Adapter->DisplaySeedSourceMdl,
                      AGXW_ALLOCATION_SHADOW_META_TAG);
    Adapter->DisplaySeedSourceMdl = NULL;
    Adapter->DisplaySeedSourceMdlBytes = 0u;
}

static VOID AgxwSubmitDirectFlushWindowRelease(PAGXW_ADAPTER Adapter)
{
    AgxwDisplaySeedWindowRelease(Adapter);
    AgxwSubmitScratchRelease(Adapter);
    if (Adapter != NULL && Adapter->SubmitDirectFlushSeenTable != NULL) {
        RtlZeroMemory(
            Adapter->SubmitDirectFlushSeenTable,
            (SIZE_T)Adapter->SubmitDirectFlushSeenCapacity *
                sizeof(*Adapter->SubmitDirectFlushSeenTable));
        ExFreePoolWithTag(
            Adapter->SubmitDirectFlushSeenTable,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        Adapter->SubmitDirectFlushSeenTable = NULL;
        Adapter->SubmitDirectFlushSeenCapacity = 0u;
        Adapter->SubmitDirectFlushSeenEpoch = 0u;
    }
    if (Adapter == NULL || Adapter->SubmitDirectFlushMdl == NULL)
        return;
    RtlZeroMemory(
        Adapter->SubmitDirectFlushMdl, Adapter->SubmitDirectFlushMdlBytes);
    ExFreePoolWithTag(
        Adapter->SubmitDirectFlushMdl, AGXW_ALLOCATION_SHADOW_META_TAG);
    Adapter->SubmitDirectFlushMdl = NULL;
    Adapter->SubmitDirectFlushMdlBytes = 0u;
    Adapter->SubmitDirectFlushPageCapacity = 0u;
}

/* One MDL big enough to describe AGXW_SOURCE_ALIAS_BATCH_PAGES native pages.
 * It owns no pages and no mapping: AgxwDirectFlushRunAdd stages borrowed PFNs
 * into it and AgxwDirectFlushRunPublishLocked maps, cleans and unmaps inside
 * one call, under the DeviceLock the read-set sync already holds. */
static BOOLEAN AgxwSubmitDirectFlushWindowProvision(PAGXW_ADAPTER Adapter)
{
    SIZE_T mdl_bytes;

    if (Adapter == NULL)
        return FALSE;
    mdl_bytes = AgxwMemoryBatchMdlBytes(AGXW_SOURCE_ALIAS_BATCH_PAGES);
    Adapter->SubmitDirectFlushMdl = (PMDL)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, mdl_bytes,
        AGXW_ALLOCATION_SHADOW_META_TAG);
    if (Adapter->SubmitDirectFlushMdl == NULL)
        return FALSE;
    Adapter->SubmitDirectFlushMdlBytes = mdl_bytes;
    Adapter->SubmitDirectFlushPageCapacity = AGXW_SOURCE_ALIAS_BATCH_PAGES;
    {
        SIZE_T seen_bytes =
            (SIZE_T)AGXW_FINAL_SYNC_SEEN_CAPACITY *
                sizeof(*Adapter->SubmitDirectFlushSeenTable);

        /* This table now enforces physical-page deduplication. Counters are
         * still optional, but the set itself belongs to the submit path. */
        Adapter->SubmitDirectFlushSeenTable =
            (struct agxw_direct_page_seen_entry *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, seen_bytes,
                AGXW_ALLOCATION_SHADOW_META_TAG);
        if (Adapter->SubmitDirectFlushSeenTable != NULL) {
            Adapter->SubmitDirectFlushSeenCapacity =
                AGXW_FINAL_SYNC_SEEN_CAPACITY;
        }
    }
    /* Seed source window. Sized for the seed window rather than the flush
     * capacity, because a seed maps source and destination at once and the
     * destination borrows the flush MDL above. Failure is not fatal: without
     * it seeding is refused and the old bounded gate behaviour stands. */
    {
        SIZE_T seed_bytes =
            AgxwMemoryBatchMdlBytes(AGXW_DISPLAY_SEED_WINDOW_PAGES);

        Adapter->DisplaySeedSourceMdl = (PMDL)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, seed_bytes,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        Adapter->DisplaySeedSourceMdlBytes =
            Adapter->DisplaySeedSourceMdl != NULL ? seed_bytes : 0u;
    }
    AgxwSubmitScratchProvision(Adapter);
    return TRUE;
}

#if defined(_M_ARM64) && defined(_KERNEL_MODE)
static VOID AgxwShadowCopyWorkerProc(_In_ PVOID Context)
{
    PAGXW_SHADOW_COPY_WORKERS w = NULL;
    ULONG idx = 0u;

    if (Context != NULL) {
        /* Context points to &w->Ctx[idx]. */
        w = *(PAGXW_SHADOW_COPY_WORKERS *)Context;
        idx = *(const ULONG *)((const UCHAR *)Context + sizeof(PVOID));
    }
    if (w == NULL || idx >= AGXW_SHADOW_COPY_HELPER_THREADS)
        PsTerminateSystemThread(STATUS_INVALID_PARAMETER);

    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    for (;;) {
        (VOID)KeWaitForSingleObject(&w->WakeEvents[idx], Executive,
                                    KernelMode, FALSE, NULL);
        if (InterlockedCompareExchange(&w->Stop, 0, 0) != 0)
            break;
        if (w->SliceStart[idx] < w->SliceEnd[idx]) {
            AgxwShadowCopySlice(w->SourceMapping, w->Items,
                                w->SliceStart[idx], w->SliceEnd[idx]);
            __dsb(_ARM64_BARRIER_SY);
        }
        if (InterlockedDecrement(&w->Remaining) == 0)
            (VOID)KeSetEvent(&w->DoneEvent, IO_NO_INCREMENT, FALSE);
    }
    (VOID)KeSetEvent(&w->ExitedEvents[idx], IO_NO_INCREMENT, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID AgxwShadowCopyWorkersStart(PAGXW_ADAPTER Adapter)
{
    ULONG cpus;
    ULONG target;
    ULONG created = 0u;
    PAGXW_SHADOW_COPY_WORKERS w;

    if (Adapter == NULL || Adapter->ShadowCopyWorkers != NULL)
        return;
    cpus = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    if (cpus < 4u)
        return;
    target = cpus - 2u;
    if (target > AGXW_SHADOW_COPY_HELPER_THREADS)
        target = AGXW_SHADOW_COPY_HELPER_THREADS;

    w = (PAGXW_SHADOW_COPY_WORKERS)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*w), AGXW_ALLOCATION_SHADOW_META_TAG);
    if (w == NULL)
        return;
    w->Adapter = Adapter;
    KeInitializeEvent(&w->DoneEvent, SynchronizationEvent, FALSE);
    (VOID)InterlockedExchange(&w->Stop, 0);

    for (ULONG i = 0u; i < target; i++) {
        OBJECT_ATTRIBUTES attrs;
        HANDLE handle = NULL;
        PKTHREAD thread = NULL;
        NTSTATUS st;

        KeInitializeEvent(&w->WakeEvents[i], SynchronizationEvent, FALSE);
        KeInitializeEvent(&w->ExitedEvents[i], NotificationEvent, FALSE);
        w->Ctx[i].Workers = w;
        w->Ctx[i].Index = i;
        InitializeObjectAttributes(&attrs, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        st = PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, &attrs, NULL, NULL,
                                  AgxwShadowCopyWorkerProc, &w->Ctx[i]);
        if (!NT_SUCCESS(st))
            break;
        st = ObReferenceObjectByHandle(handle, THREAD_ALL_ACCESS, NULL,
                                       KernelMode, (PVOID *)&thread, NULL);
        (VOID)ZwClose(handle);
        if (!NT_SUCCESS(st)) {
            /* Signal Stop and drain thread i (via its ExitedEvents[i]) plus
             * every earlier helper before freeing w so no worker can touch
             * freed memory and w is never published with Stop == 1. */
            (VOID)InterlockedExchange(&w->Stop, 1);
            for (ULONG j = 0u; j <= i; j++)
                (VOID)KeSetEvent(&w->WakeEvents[j], IO_NO_INCREMENT, FALSE);
            (VOID)KeWaitForSingleObject(&w->ExitedEvents[i], Executive,
                                        KernelMode, FALSE, NULL);
            for (ULONG j = 0u; j < created; j++) {
                if (w->Threads[j] != NULL) {
                    (VOID)KeWaitForSingleObject(w->Threads[j], Executive,
                                                KernelMode, FALSE, NULL);
                    ObDereferenceObject(w->Threads[j]);
                    w->Threads[j] = NULL;
                }
            }
            ExFreePoolWithTag(w, AGXW_ALLOCATION_SHADOW_META_TAG);
            return;
        }
        w->Threads[i] = thread;
        created++;
    }
    if (created == 0u) {
        ExFreePoolWithTag(w, AGXW_ALLOCATION_SHADOW_META_TAG);
        return;
    }
    w->HelperCount = created;
    Adapter->ShadowCopyWorkers = w;
}

static VOID AgxwShadowCopyWorkersStop(PAGXW_ADAPTER Adapter)
{
    PAGXW_SHADOW_COPY_WORKERS w;

    if (Adapter == NULL || Adapter->ShadowCopyWorkers == NULL)
        return;
    w = Adapter->ShadowCopyWorkers;
    Adapter->ShadowCopyWorkers = NULL;
    (VOID)InterlockedExchange(&w->Stop, 1);
    for (ULONG i = 0u; i < w->HelperCount; i++)
        (VOID)KeSetEvent(&w->WakeEvents[i], IO_NO_INCREMENT, FALSE);
    for (ULONG i = 0u; i < w->HelperCount; i++) {
        if (w->Threads[i] != NULL) {
            (VOID)KeWaitForSingleObject(w->Threads[i], Executive,
                                        KernelMode, FALSE, NULL);
            ObDereferenceObject(w->Threads[i]);
            w->Threads[i] = NULL;
        }
    }
    ExFreePoolWithTag(w, AGXW_ALLOCATION_SHADOW_META_TAG);
}
#endif

VOID AgxwMemorySourceAliasBatchRelease(PAGXW_ADAPTER Adapter)
{
    SIZE_T mdl_bytes;

    if (Adapter == NULL)
        return;
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
    AgxwShadowCopyWorkersStop(Adapter);
#endif
    AgxwSubmitDirectFlushWindowRelease(Adapter);
    mdl_bytes = Adapter->AllocationSourceAliasBatchMdlBytes;
    if (Adapter->AllocationSourceAliasBatchScratch != NULL) {
        MmFreeMappingAddress(
            Adapter->AllocationSourceAliasBatchScratch,
            AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
        Adapter->AllocationSourceAliasBatchScratch = NULL;
    }
    if (Adapter->AllocationCddDestinationBatchScratch != NULL) {
        MmFreeMappingAddress(
            Adapter->AllocationCddDestinationBatchScratch,
            AGXW_ALLOCATION_ALIAS_MAPPING_TAG);
        Adapter->AllocationCddDestinationBatchScratch = NULL;
    }
    if (Adapter->AllocationSourceAliasBatchMdl != NULL) {
        RtlZeroMemory(
            Adapter->AllocationSourceAliasBatchMdl, mdl_bytes);
        ExFreePoolWithTag(
            Adapter->AllocationSourceAliasBatchMdl,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        Adapter->AllocationSourceAliasBatchMdl = NULL;
    }
    if (Adapter->AllocationSourceAliasBatchBackingMdl != NULL) {
        RtlZeroMemory(
            Adapter->AllocationSourceAliasBatchBackingMdl, mdl_bytes);
        ExFreePoolWithTag(
            Adapter->AllocationSourceAliasBatchBackingMdl,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        Adapter->AllocationSourceAliasBatchBackingMdl = NULL;
    }
    Adapter->AllocationSourceAliasBatchMdlBytes = 0u;
    Adapter->AllocationSourceAliasBatchPageCapacity = 0u;
    if (Adapter->ShadowCopyInQueue != NULL) {
        ExFreePoolWithTag(
            Adapter->ShadowCopyInQueue,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        Adapter->ShadowCopyInQueue = NULL;
    }
    Adapter->ShadowCopyInQueueCapacity = 0u;
    Adapter->ShadowCopyInQueueCount = 0u;
    if (Adapter->DirectWbCleanPas != NULL) {
        ExFreePoolWithTag(
            Adapter->DirectWbCleanPas,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        Adapter->DirectWbCleanPas = NULL;
    }
    Adapter->DirectWbCleanCapacity = 0u;
}

/* Attach the two scratch MDLs to the reservation StartDevice already took.
 *
 * The reservation itself is NOT taken here.  Reserving system PTEs is a
 * StartDevice-only privilege in this driver, matching the two single-page
 * windows, so AgxwAcquireBackingPool calls MmAllocateMappingAddress and then
 * this helper completes the object.
 *
 * Failure is never fatal.  A NULL batch window leaves the whole-surface copy
 * on the unchanged single-page path: slower, still correct. */
BOOLEAN AgxwMemorySourceAliasBatchProvision(PAGXW_ADAPTER Adapter)
{
    SIZE_T mdl_bytes;

    if (Adapter == NULL ||
        Adapter->AllocationSourceAliasBatchScratch == NULL) {
        return FALSE;
    }
    mdl_bytes = AgxwMemoryBatchMdlBytes(AGXW_SOURCE_ALIAS_BATCH_PAGES);
    Adapter->AllocationSourceAliasBatchMdlBytes = mdl_bytes;
    Adapter->AllocationSourceAliasBatchMdl = (PMDL)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, mdl_bytes,
        AGXW_ALLOCATION_SHADOW_META_TAG);
    Adapter->AllocationSourceAliasBatchBackingMdl = (PMDL)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, mdl_bytes,
        AGXW_ALLOCATION_SHADOW_META_TAG);
    if (Adapter->AllocationSourceAliasBatchMdl == NULL ||
        Adapter->AllocationSourceAliasBatchBackingMdl == NULL) {
        AgxwMemorySourceAliasBatchRelease(Adapter);
        return FALSE;
    }
    Adapter->AllocationSourceAliasBatchPageCapacity =
        AGXW_SOURCE_ALIAS_BATCH_PAGES;
    Adapter->ShadowCopyInQueue = (PAGXW_SHADOW_COPY_IN_ITEM)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)AGXW_SOURCE_ALIAS_BATCH_PAGES *
            sizeof(AGXW_SHADOW_COPY_IN_ITEM),
        AGXW_ALLOCATION_SHADOW_META_TAG);
    Adapter->ShadowCopyInQueueCapacity =
        Adapter->ShadowCopyInQueue != NULL
            ? AGXW_SOURCE_ALIAS_BATCH_PAGES : 0u;
    Adapter->ShadowCopyInQueueCount = 0u;
    Adapter->DirectWbCleanPas = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)AGXW_SOURCE_ALIAS_BATCH_PAGES * sizeof(uint64_t),
        AGXW_ALLOCATION_SHADOW_META_TAG);
    Adapter->DirectWbCleanCapacity =
        Adapter->DirectWbCleanPas != NULL
            ? AGXW_SOURCE_ALIAS_BATCH_PAGES : 0u;
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
    AgxwShadowCopyWorkersStart(Adapter);
#endif
    /* Independent of the alias window: this one needs no reserved VA and no
     * scratch slot, so its failure must not fail the alias provisioning. */
    (VOID)AgxwSubmitDirectFlushWindowProvision(Adapter);
    return TRUE;
}

/* Map the longest run of records starting at StartIndex that can share one
 * mapping, and return its length in native pages.  0 means "no batch": the
 * caller must fall back to the single-page window for THAT page and try again
 * at the next one, so a single odd record costs one slow page, never the
 * whole surface.
 *
 * *Usable is cleared when the batch window itself is unavailable -- absent, or
 * refused by the mapping call.  That is a property of the adapter, not of one
 * record, so the caller must stop attempting batches for the rest of the copy:
 * without it every remaining page would pay a full run scan and two PFN-array
 * fills before falling back, which is slower than never having tried. */
SIZE_T AgxwMemorySourceAliasBatchMapLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION_FALLBACK_RECORD Records,
    SIZE_T StartIndex, SIZE_T LimitIndex,
    AGXW_SOURCE_ALIAS_BATCH *Batch,
    BOOLEAN *Usable)
{
    MEMORY_CACHING_TYPE cache;
    MEMORY_CACHING_TYPE backing_cache;
    PPFN_NUMBER source_pfns;
    PPFN_NUMBER backing_pfns;
    SIZE_T capacity;
    SIZE_T run;
    SIZE_T index;

    if (Batch == NULL || Usable == NULL)
        return 0u;
    RtlZeroMemory(Batch, sizeof(*Batch));
    if (Adapter == NULL || Records == NULL ||
        KeGetCurrentIrql() > APC_LEVEL ||
        Adapter->AllocationSourceAliasBatchScratch == NULL ||
        Adapter->AllocationSourceAliasBatchMdl == NULL ||
        Adapter->AllocationSourceAliasBatchBackingMdl == NULL ||
        Adapter->AllocationSourceAliasBatchPageCapacity == 0u) {
        *Usable = FALSE;
        return 0u;
    }
    if (StartIndex >= LimitIndex)
        return 0u;
    capacity = (SIZE_T)Adapter->AllocationSourceAliasBatchPageCapacity;
    /* Everything the single-page window implicitly relied on is made explicit
     * here, because a run is only admissible if every record in it agrees:
     * one cache type per mapping and one 16-KiB leaf per record at ByteOffset
     * 0. Backing CPU virtual addresses need NOT be contiguous: cached spill
     * and elastic blocks legitimately stitch an allocation from multiple
     * chunks. The backing PFNs are mapped into the second pre-reserved batch
     * window below, so virtual chunk boundaries cannot reject an otherwise
     * valid physical record run. */
    cache = Records[StartIndex].Alias.CacheType;
    backing_cache = Records[StartIndex].Backing.CacheType;
    run = 0u;
    for (index = StartIndex; index < LimitIndex && run < capacity; index++) {
        const AGXW_ALLOCATION_FALLBACK_RECORD *record = &Records[index];

        if (record->Alias.Mdl == NULL ||
            (record->Alias.Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0 ||
            record->Alias.CacheType != cache ||
            MmGetMdlByteCount(record->Alias.Mdl) !=
                NTASI_AGX_BO_UAT_PAGE_SIZE ||
            MmGetMdlByteOffset(record->Alias.Mdl) != 0u ||
            record->Backing.Mdl == NULL ||
            record->Backing.CpuAddress == NULL ||
            record->Backing.CacheType != backing_cache ||
            (record->Backing.Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0 ||
            MmGetMdlByteCount(record->Backing.Mdl) !=
                NTASI_AGX_BO_UAT_PAGE_SIZE ||
            MmGetMdlByteOffset(record->Backing.Mdl) != 0u)
            break;
        run++;
    }
    /* One page through a batch costs strictly more than one page through the
     * single-page window, so do not take the batch for it. */
    if (run < 2u)
        return 0u;
    MmInitializeMdl(
        Adapter->AllocationSourceAliasBatchMdl, NULL,
        run * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE);
    MmInitializeMdl(
        Adapter->AllocationSourceAliasBatchBackingMdl, NULL,
        run * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE);
    source_pfns = MmGetMdlPfnArray(Adapter->AllocationSourceAliasBatchMdl);
    backing_pfns =
        MmGetMdlPfnArray(Adapter->AllocationSourceAliasBatchBackingMdl);
    for (index = 0u; index < run; index++) {
        const AGXW_ALLOCATION_FALLBACK_RECORD *record =
            &Records[StartIndex + index];

        RtlCopyMemory(
            &source_pfns[index * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
            MmGetMdlPfnArray(record->Alias.Mdl),
            (SIZE_T)NTASI_AGX_BO_SHADOW_MAX_SUBPAGES *
                sizeof(PFN_NUMBER));
        RtlCopyMemory(
            &backing_pfns[index * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
            MmGetMdlPfnArray(record->Backing.Mdl),
            (SIZE_T)NTASI_AGX_BO_SHADOW_MAX_SUBPAGES *
                sizeof(PFN_NUMBER));
    }
    Adapter->AllocationSourceAliasBatchMdl->MdlFlags |= MDL_PAGES_LOCKED;
    Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags |=
        MDL_PAGES_LOCKED;
    Batch->Alias.Mdl = Adapter->AllocationSourceAliasBatchMdl;
    Batch->Alias.CacheType = cache;
    Batch->BackingAlias.Mdl =
        Adapter->AllocationSourceAliasBatchBackingMdl;
    Batch->BackingAlias.CacheType = backing_cache;
    Batch->Mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &Batch->Alias, AGXW_SOURCE_ALIAS_BATCH_SLOT);
    if (Batch->Mapping == NULL) {
        Adapter->AllocationSourceAliasBatchMdl->MdlFlags &=
            ~MDL_PAGES_LOCKED;
        Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags &=
            ~MDL_PAGES_LOCKED;
        (VOID)InterlockedIncrement(
            &Adapter->AllocationSourceAliasBatchMapFailures);
        RtlZeroMemory(Batch, sizeof(*Batch));
        *Usable = FALSE;
        return 0u;
    }
    Batch->BackingMapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &Batch->BackingAlias,
        AGXW_CDD_BATCH_DESTINATION_SLOT);
    if (Batch->BackingMapping == NULL) {
        AgxwMemorySourceAliasUnmapLocked(
            Adapter, &Batch->Alias, Batch->Mapping,
            AGXW_SOURCE_ALIAS_BATCH_SLOT);
        Adapter->AllocationSourceAliasBatchMdl->MdlFlags &=
            ~MDL_PAGES_LOCKED;
        Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags &=
            ~MDL_PAGES_LOCKED;
        (VOID)InterlockedIncrement(
            &Adapter->AllocationSourceAliasBatchMapFailures);
        RtlZeroMemory(Batch, sizeof(*Batch));
        *Usable = FALSE;
        return 0u;
    }
    Batch->Adapter = Adapter;
    Batch->BackingMdl = Adapter->AllocationSourceAliasBatchBackingMdl;
    Batch->BackingCpuAddress = Batch->BackingMapping;
    Batch->PageCount = run;
    (VOID)InterlockedIncrement(&Adapter->AllocationSourceAliasBatchMaps);
    (VOID)InterlockedExchangeAdd(
        &Adapter->AllocationSourceAliasBatchMappedPages, (LONG)run);
    if ((LONG)run > InterlockedCompareExchange(
                        &Adapter->AllocationSourceAliasBatchLargestRun, 0, 0))
        (VOID)InterlockedExchange(
            &Adapter->AllocationSourceAliasBatchLargestRun, (LONG)run);
    return run;
}

VOID AgxwMemorySourceAliasBatchUnmapLocked(
    AGXW_SOURCE_ALIAS_BATCH *Batch)
{
    PAGXW_ADAPTER adapter;

    if (Batch == NULL)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575837u, 0u, 0u, 0u);
    adapter = Batch->Adapter;
    if (adapter == NULL || Batch->Alias.Mdl == NULL ||
        Batch->Mapping == NULL || Batch->BackingAlias.Mdl == NULL ||
        Batch->BackingMapping == NULL ||
        Batch->Alias.Mdl != adapter->AllocationSourceAliasBatchMdl)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575837u, (ULONG_PTR)adapter,
                     (ULONG_PTR)Batch->Mapping, Batch->PageCount);
    /* Same helper the single-page windows use: it owns the IRQL ceiling, the
     * slot-exclusion release and the paired-lease bugcheck. */
    AgxwMemorySourceAliasUnmapLocked(
        adapter, &Batch->BackingAlias, Batch->BackingMapping,
        AGXW_CDD_BATCH_DESTINATION_SLOT);
    AgxwMemorySourceAliasUnmapLocked(
        adapter, &Batch->Alias, Batch->Mapping,
        AGXW_SOURCE_ALIAS_BATCH_SLOT);
    Batch->Alias.Mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    if (Batch->BackingMdl != NULL)
        Batch->BackingMdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    RtlZeroMemory(Batch, sizeof(*Batch));
}

/* Every allocation admits dense record and MDL metadata here.  Display,
 * shared and externally visible allocations also take one eager bitmap range.
 * Ordinary VM-private allocations leave each backing inactive and lease one
 * physical native page only when a fragmented REPLACE needs it.  Transaction
 * records are source-PFN metadata only; replacement retains the live
 * allocation record's physical identity.
 *
 * This matches Asahi's ownership boundary: gem::new_object admits the BO,
 * while mmu::bind_object obtains its SG table when the VM mapping is created.
 * WDDM has already supplied source PFNs, so only an unrepresentable 4-KiB
 * group needs extra driver-owned storage. */
NTSTATUS AgxwMemoryFallbackRecordsProvision(
    PAGXW_ADAPTER Adapter, SIZE_T RecordCount,
    PAGXW_ALLOCATION Owner, BOOLEAN TransactionReserve,
    BOOLEAN EagerBacking,
    ULONG RecordsTag,
    PAGXW_ALLOCATION_FALLBACK_RECORD *RecordsOut)
{
    PAGXW_ALLOCATION_FALLBACK_BLOCK block;
    PAGXW_ALLOCATION_FALLBACK_RECORD records;
    SIZE_T block_size;
    SIZE_T records_size;
    SIZE_T alias_mdl_size;
    SIZE_T backing_mdl_size;
    SIZE_T mdl_stride;
    SIZE_T index;
    PVOID lease_cpu = NULL;
    BOOLEAN g17_primary = Adapter != NULL && Adapter->G17PrimaryWriteContract &&
        Owner != NULL && EagerBacking && (AgxwG17PrimaryPlanValid(&Owner->Plan) ||
                                            AgxwG17StandardPrimaryPlanValid(&Owner->Plan));
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || RecordCount == 0u || RecordsOut == NULL ||
        *RecordsOut != NULL ||
        RecordCount > MAXSIZE_T / sizeof(*records) ||
        RecordCount > MAXULONG ||
        (InterlockedCompareExchange(
             &Adapter->BackingPoolReady, 0, 0) == 0 &&
         /* G17 render: metadata-only records need no pool; their pages are
          * leased lazily (AgxwG17RenderLeaseShadowPage). */
         !(AgxwUsesAgx3Backend(Adapter) && !EagerBacking) &&
         !(Adapter->G17PrimaryWriteContract && Adapter->G17PrimaryPool != NULL &&
           (!EagerBacking || g17_primary))) ||
        TransactionReserve == (Owner != NULL) ||
        (TransactionReserve && EagerBacking)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!TransactionReserve && EagerBacking && !g17_primary &&
        RecordCount > Adapter->BackingPoolPageCount)
        return STATUS_INSUFFICIENT_RESOURCES;
    records_size = RecordCount * sizeof(*records);
    if (records_size > MAXSIZE_T -
                           FIELD_OFFSET(
                               AGXW_ALLOCATION_FALLBACK_BLOCK, Records)) {
        return STATUS_INTEGER_OVERFLOW;
    }
    block_size = FIELD_OFFSET(
                     AGXW_ALLOCATION_FALLBACK_BLOCK, Records) +
                 records_size;
    mdl_stride = AgxwMemoryLeafMdlStride();
    if (mdl_stride == 0u || RecordCount > MAXSIZE_T / mdl_stride)
        return STATUS_INTEGER_OVERFLOW;
    alias_mdl_size = RecordCount * mdl_stride;
    backing_mdl_size = TransactionReserve ? 0u : alias_mdl_size;
    if (RecordCount > MAXSIZE_T / NTASI_AGX_BO_UAT_PAGE_SIZE)
        return STATUS_INTEGER_OVERFLOW;
    block = (PAGXW_ALLOCATION_FALLBACK_BLOCK)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, block_size, RecordsTag);
    if (block == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(block, block_size);
    block->Magic = AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC;
    block->RecordCount = RecordCount;
    block->AllocationSize = block_size;
    block->AliasMdlStride = mdl_stride;
    block->Adapter = Adapter;
    block->AliasMdlStorage = ExAllocatePool2(
        POOL_FLAG_NON_PAGED, alias_mdl_size,
        AGXW_ALLOCATION_SHADOW_META_TAG);
    if (!TransactionReserve) {
        block->BackingMdlStorage = ExAllocatePool2(
            POOL_FLAG_NON_PAGED, backing_mdl_size,
            AGXW_ALLOCATION_SHADOW_META_TAG);
        block->PhysicalPages = (uint64_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            RecordCount * sizeof(*block->PhysicalPages),
            AGXW_ALLOCATION_SHADOW_POOL_TAG);
    }
    if (block->AliasMdlStorage == NULL ||
        (!TransactionReserve &&
         (block->BackingMdlStorage == NULL ||
          block->PhysicalPages == NULL))) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    RtlZeroMemory(block->AliasMdlStorage, alias_mdl_size);
    if (!TransactionReserve) {
        block->PoolCacheType = Owner->Plan.shadow_cached
                                   ? MmCached : MmNonCached;
        RtlZeroMemory(block->BackingMdlStorage, backing_mdl_size);
        RtlZeroMemory(
            block->PhysicalPages,
            RecordCount * sizeof(*block->PhysicalPages));
        if (g17_primary) {
            block->ElasticCpuPages = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                RecordCount * sizeof(*block->ElasticCpuPages), AGXW_ALLOCATION_SHADOW_POOL_TAG);
            if (block->ElasticCpuPages == NULL) { status = STATUS_INSUFFICIENT_RESOURCES; goto fail; }
            status = AgxwG17PrimaryPoolLease(Adapter, (ULONG)RecordCount,
                block->PhysicalPages, block->ElasticCpuPages, &block->PoolFirstPage,
                &block->G17PrimaryIndices);
            if (!NT_SUCCESS(status)) goto fail;
            block->G17PrimaryLease = TRUE;
            block->PoolPageCount = (ULONG)RecordCount;
            block->PoolCacheType = MmNonCached;
        }
        /* Shared, imported and display-capable allocations remain eager until
         * their backing ledger becomes per-VM. Keep those leases inside the
         * boot-reserved AGBP extent: cached requests may use the bounded head
         * of the noncached zone, while the four-donor tail stays unavailable
         * to spill. Runtime contiguous system allocation in this DDI caused
         * the measured 0x133 MM address-space-swap DPC timeout. */
        status = EagerBacking && !g17_primary
                     ? AgxwBackingPoolLease(
                           Adapter, (ULONG)RecordCount,
                           block->PoolCacheType, TRUE,
                           &block->PoolFirstPage, &lease_cpu)
                     : STATUS_SUCCESS;
        if (!NT_SUCCESS(status))
            goto fail;
        if (EagerBacking && !g17_primary) {
            if (block->PoolFirstPage >=
                Adapter->BackingPoolPartition.kmd_noncached_first_page) {
                block->PoolCacheType = MmNonCached;
            }
            block->PoolPageCount = (ULONG)RecordCount;
            block->PoolCpuAddress = lease_cpu;
            block->PoolLeaseActive = TRUE;
        }
    }
    records = block->Records;
    for (index = 0u; index < RecordCount; index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record = &records[index];
        PMDL alias_mdl =
            (PMDL)((PUCHAR)block->AliasMdlStorage +
                   index * mdl_stride);

        record->Allocation = Owner;
        record->PageIndex = index;
        record->TransactionReserve = TransactionReserve;
        MmInitializeMdl(
            alias_mdl, NULL, NTASI_AGX_BO_UAT_PAGE_SIZE);
        record->Alias.Mdl = alias_mdl;
        if (!TransactionReserve && EagerBacking) {
            PMDL backing_mdl =
                (PMDL)((PUCHAR)block->BackingMdlStorage +
                       index * mdl_stride);
            PPFN_NUMBER pfns;
            SIZE_T subpage;
            /* An elastic block's pages are scattered across chunks, so the
             * physical bases were filled by the allocator and must not be
             * recomputed from a carveout offset. */
            uint64_t physical =
                (block->G17PrimaryLease || block->PoolFirstPage == AGXW_BACKING_POOL_PAGE_ELASTIC)
                    ? block->PhysicalPages[index]
                    : Adapter->BackingPoolHeader.data_base +
                          ((uint64_t)block->PoolFirstPage + index) *
                              NTASI_AGX_BO_UAT_PAGE_SIZE;

            block->PhysicalPages[index] = physical;
            MmInitializeMdl(
                backing_mdl, NULL, NTASI_AGX_BO_UAT_PAGE_SIZE);
            pfns = MmGetMdlPfnArray(backing_mdl);
            for (subpage = 0u;
                 subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
                 subpage++) {
                pfns[subpage] = (PFN_NUMBER)(
                    (physical + subpage * PAGE_SIZE) >> PAGE_SHIFT);
            }
            backing_mdl->MdlFlags |= MDL_PAGES_LOCKED;
            record->Backing.Mdl = backing_mdl;
            record->Backing.CpuAddress =
                (block->G17PrimaryLease || block->PoolFirstPage == AGXW_BACKING_POOL_PAGE_ELASTIC)
                    ? block->ElasticCpuPages[index]
                    : (PUCHAR)lease_cpu +
                          index * NTASI_AGX_BO_UAT_PAGE_SIZE;
            record->Backing.PhysicalPages =
                &block->PhysicalPages[index];
            record->Backing.PageCount = 1u;
            record->Backing.Size = NTASI_AGX_BO_UAT_PAGE_SIZE;
            record->Backing.CacheType = block->PoolCacheType;
            record->BackingOwnership = AGXW_SHADOW_BACKING_LIVE;
        }
    }
    *RecordsOut = records;
    return STATUS_SUCCESS;

fail:
    if (block != NULL) {
        records = block->Records;
        for (index = 0u; index < RecordCount; index++)
            AgxwMemorySourceAliasRelease(&records[index].Alias);
        if (block->G17PrimaryLease) {
            AgxwG17PrimaryPoolRelease(Adapter, block->PoolFirstPage, block->PoolPageCount,
                block->G17PrimaryIndices);
            block->G17PrimaryIndices = NULL;
        }
        if (block->PoolLeaseActive)
            AgxwBackingPoolRelease(
                Adapter, block->PoolFirstPage, block->PoolPageCount,
                block->PoolCacheType);
        if (block->PhysicalPages != NULL) {
            RtlZeroMemory(
                block->PhysicalPages,
                RecordCount * sizeof(*block->PhysicalPages));
            ExFreePoolWithTag(
                block->PhysicalPages,
                AGXW_ALLOCATION_SHADOW_POOL_TAG);
        }
        if (block->ElasticCpuPages != NULL) {
            RtlZeroMemory(
                block->ElasticCpuPages,
                RecordCount * sizeof(*block->ElasticCpuPages));
            ExFreePoolWithTag(
                block->ElasticCpuPages,
                AGXW_ALLOCATION_SHADOW_POOL_TAG);
        }
        if (block->BackingMdlStorage != NULL) {
            RtlZeroMemory(
                block->BackingMdlStorage, backing_mdl_size);
            ExFreePoolWithTag(
                block->BackingMdlStorage,
                AGXW_ALLOCATION_SHADOW_META_TAG);
        }
        if (block->AliasMdlStorage != NULL) {
            RtlZeroMemory(
                block->AliasMdlStorage, alias_mdl_size);
            ExFreePoolWithTag(
                block->AliasMdlStorage,
                AGXW_ALLOCATION_SHADOW_META_TAG);
        }
        RtlZeroMemory(block, block_size);
        ExFreePoolWithTag(block, RecordsTag);
    }
    return status;
}

static PAGXW_ALLOCATION_FALLBACK_BLOCK AgxwMemoryFallbackBlockForRecord(
    PAGXW_ALLOCATION_FALLBACK_RECORD Record, SIZE_T *IndexOut)
{
    PAGXW_ALLOCATION_FALLBACK_BLOCK block;
    SIZE_T index;

    if (Record == NULL || Record->TransactionReserve ||
        Record->Allocation == NULL ||
        Record->Allocation->FallbackRecords == NULL ||
        Record < Record->Allocation->FallbackRecords ||
        Record >= Record->Allocation->FallbackRecords +
                      Record->Allocation->ShadowPageCount) {
        return NULL;
    }
    index = (SIZE_T)(Record - Record->Allocation->FallbackRecords);
    block = CONTAINING_RECORD(
        Record->Allocation->FallbackRecords,
        AGXW_ALLOCATION_FALLBACK_BLOCK, Records);
    if (block->Magic != AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC ||
        block->RecordCount != Record->Allocation->ShadowPageCount ||
        block->BackingMdlStorage == NULL || block->PhysicalPages == NULL ||
        block->AliasMdlStride != AgxwMemoryLeafMdlStride()) {
        return NULL;
    }
    if (IndexOut != NULL)
        *IndexOut = index;
    return block;
}

/* DeviceLock is held.  This is the sole sparse physical-acquire point.  The
 * record remains transaction-private until commit changes PREPARED to LIVE,
 * so any later prepare failure can return this exact one-page lease. */
NTSTATUS AgxwMemoryFallbackPrepareSparseBackingLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    BOOLEAN *SharedExistingOut)
{
    PAGXW_ALLOCATION_FALLBACK_BLOCK block;
    PMDL mdl;
    PPFN_NUMBER pfns;
    PVOID cpu_address = NULL;
    uint64_t *physical_slot;
    uint64_t physical;
    ULONG first_page = 0u;
    SIZE_T index;
    SIZE_T subpage;
    BOOLEAN shared_existing = FALSE;
    NTSTATUS status;

    if (SharedExistingOut != NULL)
        *SharedExistingOut = FALSE;
    if (Adapter == NULL || Record == NULL || Record->State != 1u ||
        Record->Allocation == NULL ||
        Record->Allocation->Plan.sparse_shadow == 0u ||
        Record->BackingOwnership != AGXW_SHADOW_BACKING_INACTIVE ||
        Record->Backing.Mdl != NULL || Record->Backing.CpuAddress != NULL ||
        Record->Backing.PhysicalPages != NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    block = AgxwMemoryFallbackBlockForRecord(Record, &index);
    if (block == NULL || block->PoolLeaseActive ||
        block->ElasticCpuPages != NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    mdl = (PMDL)((PUCHAR)block->BackingMdlStorage +
                 index * block->AliasMdlStride);
    physical_slot = &block->PhysicalPages[index];
    if (*physical_slot != 0u)
        return STATUS_INVALID_DEVICE_STATE;
    RtlZeroMemory(mdl, block->AliasMdlStride);
    if (AgxwUsesAgx3Backend(Adapter)) {
        /* 0.49.0.0: reclaimable, refcounted 16 KiB dynamic UMA slab backed by
         * Windows RAM; shared allocations alias the same slab across openers
         * keyed by their 4x4K source PFNs. */
        status = AgxwG17RenderLeaseShadowPageEx(
            Adapter, SourcePa,
            Record->Allocation->Plan.shareable != 0u ? TRUE : FALSE,
            &physical, &cpu_address, &shared_existing);
        if (!NT_SUCCESS(status)) {
            *physical_slot = 0u;
            RtlZeroMemory(mdl, block->AliasMdlStride);
            return status;
        }
        *physical_slot = physical;
        MmInitializeMdl(mdl, NULL, NTASI_AGX_BO_UAT_PAGE_SIZE);
        pfns = MmGetMdlPfnArray(mdl);
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            pfns[subpage] = (PFN_NUMBER)(
                (physical + subpage * PAGE_SIZE) >> PAGE_SHIFT);
        }
        mdl->MdlFlags |= MDL_PAGES_LOCKED;
        Record->Backing.Mdl = mdl;
        Record->Backing.CpuAddress = cpu_address;
        Record->Backing.PhysicalPages = physical_slot;
        Record->Backing.PageCount = 1u;
        Record->Backing.Size = NTASI_AGX_BO_UAT_PAGE_SIZE;
        Record->Backing.CacheType = MmCached;
        if (agxw_shadow_backing_transition(
                &Record->BackingOwnership,
                AGXW_SHADOW_BACKING_PREPARE) != AGXW_MEMORY_OK) {
            AgxwG17RenderShadowReleasedEx(Adapter, cpu_address, TRUE);
            *physical_slot = 0u;
            RtlZeroMemory(mdl, block->AliasMdlStride);
            RtlZeroMemory(&Record->Backing, sizeof(Record->Backing));
            return STATUS_INVALID_DEVICE_STATE;
        }
        if (SharedExistingOut != NULL)
            *SharedExistingOut = shared_existing;
        return STATUS_SUCCESS;
    }
    status = AgxwBackingPoolLeaseLocked(
        Adapter, 1u, Record->Allocation->Plan.shadow_cached != 0u
                         ? MmCached : MmNonCached,
        TRUE, &first_page, &cpu_address);
    if (!NT_SUCCESS(status)) {
        *physical_slot = 0u;
        RtlZeroMemory(mdl, block->AliasMdlStride);
        return status;
    }
    if (first_page >= Adapter->BackingPoolPageCount || cpu_address == NULL) {
        AgxwBackingPoolReleaseLocked(
            Adapter, first_page, 1u,
            Record->Allocation->Plan.shadow_cached != 0u
                ? MmCached : MmNonCached);
        *physical_slot = 0u;
        RtlZeroMemory(mdl, block->AliasMdlStride);
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
    physical = Adapter->BackingPoolHeader.data_base +
               (uint64_t)first_page * NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (physical == 0u || physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (physical & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u) {
        AgxwBackingPoolReleaseLocked(
            Adapter, first_page, 1u,
            Record->Allocation->Plan.shadow_cached != 0u
                ? MmCached : MmNonCached);
        *physical_slot = 0u;
        RtlZeroMemory(mdl, block->AliasMdlStride);
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
    *physical_slot = physical;
    MmInitializeMdl(mdl, NULL, NTASI_AGX_BO_UAT_PAGE_SIZE);
    pfns = MmGetMdlPfnArray(mdl);
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        pfns[subpage] = (PFN_NUMBER)(
            (physical + subpage * PAGE_SIZE) >> PAGE_SHIFT);
    }
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    Record->Backing.Mdl = mdl;
    Record->Backing.CpuAddress = cpu_address;
    Record->Backing.PhysicalPages = physical_slot;
    Record->Backing.PageCount = 1u;
    Record->Backing.Size = NTASI_AGX_BO_UAT_PAGE_SIZE;
    Record->Backing.CacheType =
        first_page >= Adapter->BackingPoolPartition.kmd_noncached_first_page
            ? MmNonCached
            : MmCached;
    if (agxw_shadow_backing_transition(
            &Record->BackingOwnership,
            AGXW_SHADOW_BACKING_PREPARE) != AGXW_MEMORY_OK) {
        AgxwBackingPoolReleaseLocked(
            Adapter, first_page, 1u, Record->Backing.CacheType);
        *physical_slot = 0u;
        RtlZeroMemory(mdl, block->AliasMdlStride);
        RtlZeroMemory(&Record->Backing, sizeof(Record->Backing));
        return STATUS_INVALID_DEVICE_STATE;
    }
    return STATUS_SUCCESS;
}

/* DeviceLock is held.  Abort releases PREPARED; shadow-to-direct and destroy
 * release LIVE.  Eager records never call this because their backing belongs
 * to the allocation-wide lease. */
VOID AgxwMemoryFallbackReleaseSparseBackingLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record,
    enum agxw_shadow_backing_event Event)
{
    PAGXW_ALLOCATION_FALLBACK_BLOCK block;
    PMDL mdl;
    uint64_t *physical_slot;
    uint64_t physical;
    ULONG first_page = 0u;
    ULONG zone_first = 0u;
    ULONG zone_pages = 0u;
    PUCHAR zone_data = NULL;
    SIZE_T index;
    BOOLEAN pool_backed;

    block = AgxwMemoryFallbackBlockForRecord(Record, &index);
    if (Adapter == NULL || block == NULL ||
        Record->Allocation->Plan.sparse_shadow == 0u ||
        Record->Backing.Mdl == NULL || Record->Backing.CpuAddress == NULL ||
        Record->Backing.PhysicalPages == NULL ||
        Record->Backing.PageCount != 1u ||
        Record->Backing.Size != NTASI_AGX_BO_UAT_PAGE_SIZE) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575838u, (ULONG_PTR)Record,
            Record != NULL ? Record->BackingOwnership : 0u, Event);
    }
    mdl = Record->Backing.Mdl;
    physical_slot = Record->Backing.PhysicalPages;
    physical = *physical_slot;
    pool_backed = AgxwBackingPoolZoneForAddress(
        Adapter, Record->Backing.CpuAddress,
        &zone_first, &zone_pages, &zone_data);
    if (physical == 0u || physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (physical & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        (!pool_backed && Record->Backing.CacheType != MmCached)) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575838u, (ULONG_PTR)Record,
            (ULONG_PTR)physical, 1u);
    }
    if (pool_backed) {
        if (physical < Adapter->BackingPoolHeader.data_base ||
            (physical - Adapter->BackingPoolHeader.data_base) %
                    NTASI_AGX_BO_UAT_PAGE_SIZE != 0u ||
            (physical - Adapter->BackingPoolHeader.data_base) /
                    NTASI_AGX_BO_UAT_PAGE_SIZE > MAXULONG) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x41575838u, (ULONG_PTR)Record,
                (ULONG_PTR)physical, 2u);
        }
        first_page = (ULONG)(
            (physical - Adapter->BackingPoolHeader.data_base) /
            NTASI_AGX_BO_UAT_PAGE_SIZE);
        if (first_page >= Adapter->BackingPoolPageCount ||
            first_page < zone_first || first_page >= zone_first + zone_pages ||
            Record->Backing.CpuAddress !=
                zone_data + (SIZE_T)(first_page - zone_first) *
                                NTASI_AGX_BO_UAT_PAGE_SIZE) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x41575838u, (ULONG_PTR)Record,
                first_page, Adapter->BackingPoolPageCount);
        }
    }
    if (agxw_shadow_backing_transition(
            &Record->BackingOwnership, Event) != AGXW_MEMORY_OK) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575838u, (ULONG_PTR)Record,
            Record->BackingOwnership, Event);
    }
    if (pool_backed) {
        AgxwBackingPoolReleaseLocked(
            Adapter, first_page, 1u, Record->Backing.CacheType);
    } else if (AgxwUsesAgx3Backend(Adapter)) {
        /* 0.49.0.0: decrement slab refcount; abort frees immediately, committed
         * unmap/destroy retires to UmaRetireHead and frees after hardware TLBI. */
        AgxwG17RenderShadowReleasedEx(
            Adapter, Record->Backing.CpuAddress,
            Event == AGXW_SHADOW_BACKING_ABORT ? TRUE : FALSE);
    } else if (!AgxwBackingPoolElasticReleaseLocked(
                   Adapter, Record->Backing.CpuAddress, 1u)) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575838u, (ULONG_PTR)Record,
            (ULONG_PTR)Record->Backing.CpuAddress, 3u);
    }
    *physical_slot = 0u;
    RtlZeroMemory(mdl, block->AliasMdlStride);
    RtlZeroMemory(&Record->Backing, sizeof(Record->Backing));
}

VOID AgxwMemoryFallbackRecordsDestroy(
    PAGXW_ALLOCATION_FALLBACK_RECORD Records, SIZE_T RecordCount,
    ULONG RecordsTag)
{
    PAGXW_ALLOCATION_FALLBACK_BLOCK block;
    SIZE_T index;

    if (Records == NULL)
        return;
    block = CONTAINING_RECORD(
        Records, AGXW_ALLOCATION_FALLBACK_BLOCK, Records);
    if (block->Magic != AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC ||
        block->RecordCount != RecordCount ||
        block->AliasMdlStride != AgxwMemoryLeafMdlStride()) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575833u, (ULONG_PTR)Records,
            (ULONG_PTR)RecordCount, (ULONG_PTR)block->Magic);
    }
    /* Returning a primary lease is the final reuse boundary. Check before
     * touching any record, even on an unexpected direct teardown entry. */
    if (block->G17PrimaryLease) {
        for (index = 0u; index < RecordCount; index++) {
            PAGXW_ALLOCATION owner = Records[index].Allocation;
            if (owner == NULL ||
                InterlockedCompareExchange(&owner->SubmissionReferenceCount, 0, 0) != 0 ||
                InterlockedCompareExchange(&owner->DisplayReferenceCount, 0, 0) != 0 ||
                InterlockedCompareExchange(&Records[index].DisplayReferenceCount, 0, 0) != 0) {
                KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                    0x41575839u, (ULONG_PTR)Records, index, 1u);
            }
        }
    }
    for (index = 0u; Records != NULL && index < RecordCount; index++) {
        UCHAR expected_ownership = (block->PoolLeaseActive || block->G17PrimaryLease)
                                       ? AGXW_SHADOW_BACKING_LIVE
                                       : AGXW_SHADOW_BACKING_INACTIVE;

        if (Records[index].BackingOwnership != expected_ownership) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x41575838u, (ULONG_PTR)&Records[index],
                Records[index].BackingOwnership, expected_ownership);
        }
        AgxwMemorySourceAliasRelease(&Records[index].Alias);
        RtlZeroMemory(&Records[index].Backing,
                      sizeof(Records[index].Backing));
    }
    if (block->G17PrimaryLease) {
        AgxwG17PrimaryPoolRelease(block->Adapter, block->PoolFirstPage, block->PoolPageCount,
            block->G17PrimaryIndices);
        block->G17PrimaryIndices = NULL;
        block->G17PrimaryLease = FALSE;
    }
    if (block->PoolLeaseActive) {
        if (block->PoolFirstPage == AGXW_BACKING_POOL_PAGE_ELASTIC) {
            AgxwMemoryLock(block->Adapter);
            (void)AgxwBackingPoolElasticReleaseLocked(
                block->Adapter, block->PoolCpuAddress,
                block->PoolPageCount);
            AgxwMemoryUnlock(block->Adapter);
        } else {
            AgxwBackingPoolRelease(
                block->Adapter, block->PoolFirstPage, block->PoolPageCount,
                block->PoolCacheType);
        }
        block->PoolLeaseActive = FALSE;
    }
    if (block->PhysicalPages != NULL) {
        RtlZeroMemory(
            block->PhysicalPages,
            RecordCount * sizeof(*block->PhysicalPages));
        ExFreePoolWithTag(
            block->PhysicalPages,
            AGXW_ALLOCATION_SHADOW_POOL_TAG);
    }
    if (block->ElasticCpuPages != NULL) {
        RtlZeroMemory(
            block->ElasticCpuPages,
            RecordCount * sizeof(*block->ElasticCpuPages));
        ExFreePoolWithTag(
            block->ElasticCpuPages,
            AGXW_ALLOCATION_SHADOW_POOL_TAG);
    }
    if (block->BackingMdlStorage != NULL) {
        RtlZeroMemory(
            block->BackingMdlStorage,
            RecordCount * block->AliasMdlStride);
        ExFreePoolWithTag(
            block->BackingMdlStorage,
            AGXW_ALLOCATION_SHADOW_META_TAG);
    }
    if (block->AliasMdlStorage != NULL) {
        RtlZeroMemory(
            block->AliasMdlStorage,
            RecordCount * block->AliasMdlStride);
        ExFreePoolWithTag(
            block->AliasMdlStorage,
            AGXW_ALLOCATION_SHADOW_META_TAG);
    }
    RtlZeroMemory(block, block->AllocationSize);
    ExFreePoolWithTag(block, RecordsTag);
}

VOID AgxwMemoryDestroyAllocationFallbackAdmission(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation)
{
    if (Allocation == NULL)
        return;
    AgxwMemoryFallbackRecordsDestroy(
        Allocation->FallbackRecords, Allocation->ShadowPageCount,
        AGXW_ALLOCATION_SHADOW_META_TAG);
    Allocation->FallbackRecords = NULL;
    AgxwMemoryPrimaryArenaReleaseReservation(Adapter, Allocation);
}

BOOLEAN AgxwMemorySourceAliasMatches(
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{
    PPFN_NUMBER pfns;
    SIZE_T subpage;

    if (Alias == NULL || Alias->Mdl == NULL ||
        (Alias->Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0 ||
        SourcePa == NULL) {
        return FALSE;
    }
    pfns = MmGetMdlPfnArray(Alias->Mdl);
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        if ((uint64_t)pfns[subpage] !=
            (SourcePa[subpage] >> PAGE_SHIFT)) {
            return FALSE;
        }
    }
    return TRUE;
}

NTSTATUS AgxwMemorySourceAliasBind(
    const AGXW_ALLOCATION *Allocation,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    PAGXW_ALLOCATION_SOURCE_ALIAS Alias)
{
    PPFN_NUMBER pfns;
    SIZE_T subpage;

    if (Allocation == NULL || SourcePa == NULL || Alias == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Alias->Mdl == NULL ||
        (Alias->Mdl->MdlFlags & MDL_PAGES_LOCKED) != 0)
        return STATUS_INVALID_DEVICE_STATE;
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        if ((SourcePa[subpage] & (PAGE_SIZE - 1u)) != 0u ||
            (SourcePa[subpage] >> 48) != 0u) {
            return STATUS_DATATYPE_MISALIGNMENT;
        }
    }
    pfns = MmGetMdlPfnArray(Alias->Mdl);
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        pfns[subpage] = (PFN_NUMBER)(SourcePa[subpage] >> PAGE_SHIFT);
    }
    Alias->Mdl->MdlFlags |= MDL_PAGES_LOCKED;
    Alias->CacheType = Allocation->Plan.cached != 0u
                           ? MmCached : MmWriteCombined;
    return STATUS_SUCCESS;
}

/* Commit may transfer a prepared source identity into an already-live
 * allocation record, but the alias resources themselves are record-owned:
 * the MDL lives inside that record block's AliasMdlStorage. Moving the whole
 * Alias struct makes that pointer cross ownership domains and eventually dangle when the
 * transaction block is reused or destroyed. Rebind only the four PFNs into
 * Destination's anchored MDL after all fallible transaction work has
 * completed. This operation allocates and maps nothing, so commit remains
 * mechanically no-fail. */
VOID AgxwMemorySourceAliasAdoptCommitted(
    const AGXW_ALLOCATION *Allocation,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    PAGXW_ALLOCATION_SOURCE_ALIAS Destination,
    PAGXW_ALLOCATION_SOURCE_ALIAS Prepared)
{
    PMDL destination_mdl;
    PMDL prepared_mdl;
    NTSTATUS status;

    if (Allocation == NULL || SourcePa == NULL || Destination == NULL ||
        Prepared == NULL || Destination == Prepared ||
        Destination->Mdl == NULL || Prepared->Mdl == NULL ||
        Destination->Mdl == Prepared->Mdl ||
        !AgxwMemorySourceAliasMatches(Prepared, SourcePa)) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575834u, (ULONG_PTR)Destination,
            (ULONG_PTR)Prepared, 1u);
    }
    destination_mdl = Destination->Mdl;
    prepared_mdl = Prepared->Mdl;

    AgxwMemorySourceAliasRelease(Destination);
    status = AgxwMemorySourceAliasBind(
        Allocation, SourcePa, Destination);
    if (!NT_SUCCESS(status) || Destination->Mdl != destination_mdl ||
        !AgxwMemorySourceAliasMatches(Destination, SourcePa)) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575834u, (ULONG_PTR)Destination,
            (ULONG_PTR)status, 2u);
    }
    AgxwMemorySourceAliasRelease(Prepared);
    if (Prepared->Mdl != prepared_mdl ||
        (Prepared->Mdl->MdlFlags & MDL_PAGES_LOCKED) != 0) {
        KeBugCheckEx(
            DRIVER_VERIFIER_DETECTED_VIOLATION,
            0x41575834u, (ULONG_PTR)Prepared,
            (ULONG_PTR)prepared_mdl, 3u);
    }
}

/* Gather is deliberately separate from publication.  The paging path uses
 * the adapter-owned staging page to prove every source read before it changes
 * the live alias, shadow identity, shadow bytes, or accounting. */
/* Stage one source page into the adapter staging buffer.
 *
 * Kept for the page-table transaction path only, which needs the bytes held
 * somewhere it can still abandon: it stages, then decides whether to publish.
 * The per-submit shadow sync does NOT come through here, because for it the
 * staging round trip was a second full copy of every page for nothing. See
 * AgxwMemoryCopySourceIntoShadowLocked. */
NTSTATUS AgxwMemoryGatherSourcePageLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{
    PVOID source_mapping;

    if (Adapter == NULL || Alias == NULL || SourcePa == NULL ||
        Alias->Mdl == NULL ||
        !AgxwMemorySourceAliasMatches(Alias, SourcePa)) {
        return STATUS_INVALID_PARAMETER;
    }
    KeFlushIoBuffers(Alias->Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    source_mapping = AgxwMemorySourceAliasMapLocked(Adapter, Alias, 0u);
    if (source_mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(
        Adapter->AllocationShadowStaging, source_mapping,
        NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeMemoryBarrier();
    AgxwMemorySourceAliasUnmapLocked(Adapter, Alias, source_mapping, 0u);
    return STATUS_SUCCESS;
}

/* Copy one source page straight into its shadow backing.
 *
 * This used to route through Adapter->AllocationShadowStaging: source ->
 * staging, unmap, staging -> backing. That bounce copied every page TWICE and
 * bought nothing. The destination is backing->CpuAddress, a persistent kernel
 * mapping that is valid for the whole life of the allocation, so both ends can
 * be live at once and one copy does the job.
 *
 * Measured on a live desktop: 2,237 shadow pages per submit at 16 KiB each is
 * about 36 MB of real work and was 72 MB with the bounce. The single
 * adapter-wide staging buffer also serialised every shadow copy in the driver
 * against every other one, which this removes as a side effect.
 *
 * The cache discipline is unchanged and still ordered the same way. The source
 * pages are CPU-authored through VidMm mappings, and on Apple Silicon reading
 * those PFNs through a raw physical path can bypass dirty CPU lines and gather
 * stale DRAM (the measured first BG/EOT meta-shader page came back all zero),
 * so the alias is cleaned before the read and the native 16 KiB shadow MDL is
 * cleaned after the write. Nothing is published earlier than before: the
 * caller still marks the page only after this returns success. */
NTSTATUS AgxwMemoryCopySourceIntoShadowLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    PAGXW_KERNEL_ALLOCATION Backing)
{
    PVOID source_mapping;

    if (Adapter == NULL || Alias == NULL || SourcePa == NULL ||
        Alias->Mdl == NULL || Backing == NULL ||
        Backing->CpuAddress == NULL || Backing->Mdl == NULL ||
        !AgxwMemorySourceAliasMatches(Alias, SourcePa)) {
        return STATUS_INVALID_PARAMETER;
    }

#if defined(_M_ARM64) && defined(_KERNEL_MODE)
    /* On ARM64, KeFlushIoBuffers on an unmapped MDL maps/unmaps System PTEs
     * and broadcasts cross-CPU IPIs even for write-combined pages that have no
     * dirty CPU cache lines. Map the single source window first, clean cached
     * sources locally via hardware-broadcast DC CVAC, copy directly into the
     * permanent Backing->CpuAddress, and clean the cached shadow backing to
     * PoC with DC CVAC + DSB SY (zero OS IPIs). */
    source_mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, Alias, 0u);
    if (source_mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (Alias->CacheType == MmCached)
        __dmb(_ARM64_BARRIER_ISH);
    else
        __dsb(_ARM64_BARRIER_SY);
    AgxwShadowCopy16K(
        (PUCHAR)Backing->CpuAddress, (const UCHAR *)source_mapping);
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, Alias, source_mapping, 0u);
    if (Backing->CacheType == MmCached)
        AgxwCleanDcachePoc(Backing->CpuAddress, NTASI_AGX_BO_UAT_PAGE_SIZE);
    else
        __dsb(_ARM64_BARRIER_SY);
#else
    if (Alias->CacheType == MmCached)
        KeFlushIoBuffers(Alias->Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    source_mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, Alias, 0u);
    if (source_mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(
        Backing->CpuAddress, source_mapping, NTASI_AGX_BO_UAT_PAGE_SIZE);
    KeMemoryBarrier();
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, Alias, source_mapping, 0u);
    if (Backing->CacheType == MmCached)
        KeFlushIoBuffers(Backing->Mdl, FALSE, TRUE);
    KeMemoryBarrier();
#endif
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowCopyInBytes,
        (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
    return STATUS_SUCCESS;
}

NTSTATUS AgxwMemoryCopySourceToShadowPageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_KERNEL_ALLOCATION backing;
    NTSTATUS status;

    if (Adapter == NULL || Allocation == NULL ||
        PageIndex >= Allocation->ShadowPageCount) {
        return STATUS_INVALID_PARAMETER;
    }
    record = AgxwMemoryFallbackAtLocked(Allocation, PageIndex);
    if (record == NULL)
        return STATUS_NOT_FOUND;
    backing = &record->Backing;
    if (backing->CpuAddress == NULL ||
        backing->Mdl == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    page = &record->Page;
    if (page->bound == 0u || page->source_count !=
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (page->gpu_dirty != 0u) {
        return STATUS_SUCCESS;
    }
    if (Allocation->Plan.shareable != 0u && backing->PhysicalPages != NULL &&
        AgxwShadowSlabHasActiveGpuWriteLocked(Adapter, backing->PhysicalPages[0])) {
        return STATUS_SUCCESS;
    }
    if (AgxwAllocationOwnsCanonicalBacking(Allocation))
        return STATUS_SUCCESS;
    /* The bind-time gather already brought the source in; after that a G13
     * GPU-only shadow is newer than VidMm's pages (AgxwAllocationShadowGpu
     * Authoritative). TRANSFER into the aperture refreshes it explicitly. */
    if (AgxwAllocationShadowGpuAuthoritative(Adapter, Allocation, page)) {
        (VOID)InterlockedIncrement64(
            &Adapter->AllocationShadowGpuAuthCopyInSkips);
        return STATUS_SUCCESS;
    }
    if (agxw_shadow_copy_epoch_is_duplicate(
            Adapter->AllocationShadowActiveCopyEpoch,
            record->LastCopyInSyncEpoch) != 0) {
        (VOID)InterlockedIncrement64(
            &Adapter->AllocationShadowCopyInCandidatePages);
        (VOID)InterlockedIncrement64(
            &Adapter->AllocationShadowCopyInSameSyncSkips);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->AllocationShadowCopyInSameSyncSkipBytes,
            (LONG64)NTASI_AGX_BO_UAT_PAGE_SIZE);
        return STATUS_SUCCESS;
    }
    if (Adapter->AllocationShadowActiveCopyEpoch != 0u) {
        (VOID)InterlockedIncrement64(
            &Adapter->AllocationShadowCopyInCandidatePages);
    }
    status = AgxwMemoryCopySourceIntoShadowLocked(
        Adapter, &record->Alias, page->source_pa,
        AgxwMemoryShadowBackingAt(Allocation, PageIndex));
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (Adapter->AllocationShadowActiveCopyEpoch != 0u) {
        record->LastCopyInSyncEpoch =
            Adapter->AllocationShadowActiveCopyEpoch;
        (VOID)InterlockedIncrement64(
            &Adapter->AllocationShadowCopyInUniquePages);
    }
    return STATUS_SUCCESS;
}

/* DeviceLock must be held (every caller holds it; it also guards
 * ApertureMappings).  Authoritative "VidMm still owns these source pages for
 * us" test that the self-referential AgxwMemorySourceAliasMatches cannot give:
 * every source subpage PA must still be reachable through a LIVE, non-Dummy
 * aperture mapping for THIS allocation.  When VidMm reclaims an allocation it
 * detaches the aperture first (AgxwUnmapApertureSegment replaces the range with
 * a Dummy mapping) before the backing pages are freed and recycled, so a source
 * PA that no longer appears in any live mapping is a page the driver must never
 * write -- doing so is the completion-time 16 KiB write-after-free that
 * bugchecks 0x133 once the pages have been recycled into user page tables. */
BOOLEAN AgxwAllocationSourcePagesMapped(
    const AGXW_ADAPTER *Adapter, const AGXW_ALLOCATION *Allocation,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{
    static uint64_t last_stamp = 0u;
    static SIZE_T last_offset = 0u;
    BOOLEAN found[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES] = { FALSE };
    SIZE_T remaining = NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
    SIZE_T subpage;
    ULONG index;

    if (Adapter == NULL || Allocation == NULL || SourcePa == NULL ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL) {
        return FALSE;
    }
    /* One pass over the mapping ledger for all four subpages, not one pass
     * each.  Within a matching mapping, start at the sequential hint cursor
     * (all callers hold DeviceLock) and wrap around the full mapping range so
     * sequential scans of large surfaces (e.g., 1,040-page primaries) run in
     * O(N) instead of O(N^2) while still checking every PFN identically. */
    for (index = 0u;
         index < Adapter->ApertureMappingCount && remaining != 0u;
         index++) {
        const AGXW_APERTURE_MAPPING *mapping =
            &Adapter->ApertureMappings[index];
        SIZE_T count;
        SIZE_T start_rel = 0u;
        SIZE_T step;
        SIZE_T last_hit = 0u;
        BOOLEAN hit_any = FALSE;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->NumberOfPages == 0u ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages) {
            continue;
        }
        /* The callback MDL is borrowed from VidMm and is not a durable
         * completion-time object. Compare canonical allocation identity
         * and the PFN snapshot captured by MAP_APERTURE_SEGMENT instead.
         * Part 8 (N3): the identity is the entry's stamp against this live
         * allocation's CreateGeneration, so the entry's handle is never
         * read through (a dead entry's is freed); this runs on the UPDATE
         * path (AgxwLeafTransactionValidateOldBindingLocked). */
        if (Allocation == NULL || mapping->AllocationStamp == 0u ||
            mapping->AllocationStamp != Allocation->CreateGeneration)
            continue;
        count = mapping->NumberOfPages;
        if (last_stamp == Allocation->CreateGeneration &&
            last_offset >= mapping->OffsetInPages &&
            last_offset < mapping->OffsetInPages + count) {
            start_rel = last_offset - mapping->OffsetInPages;
        }
        for (step = 0u; step < count && remaining != 0u; step++) {
            SIZE_T rel = start_rel + step;
            SIZE_T aperture_page;
            PFN_NUMBER have;

            if (rel >= count)
                rel -= count;
            aperture_page = mapping->OffsetInPages + rel;
            have = Adapter->AperturePagePfns[aperture_page];

            for (subpage = 0u;
                 subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
                if (found[subpage])
                    continue;
                if (have == (PFN_NUMBER)(SourcePa[subpage] >> PAGE_SHIFT)) {
                    found[subpage] = TRUE;
                    remaining--;
                    last_hit = aperture_page;
                    hit_any = TRUE;
                    break;
                }
            }
        }
        if (hit_any) {
            last_stamp = Allocation->CreateGeneration;
            last_offset = (last_hit + 1u < mapping->OffsetInPages + count)
                              ? (last_hit + 1u)
                              : mapping->OffsetInPages;
        }
    }
    return remaining == 0u ? TRUE : FALSE;
}

NTSTATUS AgxwMemoryCopyShadowBytesToSourcePageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex)
{
    PAGXW_ALLOCATION_FALLBACK_RECORD record;
    struct ntasi_agx_bo_shadow_page *page;
    PAGXW_ALLOCATION_SOURCE_ALIAS alias;
    PAGXW_KERNEL_ALLOCATION backing;
    PVOID source_mapping;
    SIZE_T subpage;

    if (Adapter == NULL || Allocation == NULL ||
        PageIndex >= Allocation->ShadowPageCount) {
        return STATUS_INVALID_PARAMETER;
    }
    record = AgxwMemoryFallbackAtLocked(Allocation, PageIndex);
    if (record == NULL)
        return STATUS_NOT_FOUND;
    backing = &record->Backing;
    if (backing->CpuAddress == NULL ||
        backing->Mdl == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    page = &record->Page;
    if (page->bound == 0u ||
        page->source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        return STATUS_INVALID_DEVICE_STATE;
    alias = &record->Alias;
    if (alias->Mdl == NULL ||
        !AgxwMemorySourceAliasMatches(alias, page->source_pa)) {
        return STATUS_NOT_FOUND;
    }
    source_mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, alias, 0u);
    if (source_mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    KeFlushIoBuffers(backing->Mdl, TRUE, TRUE);
    if (alias->CacheType != MmCached) {
        KeFlushIoBuffers(alias->Mdl, TRUE, TRUE);
    }
    KeMemoryBarrier();
    for (subpage = 0u; subpage < page->source_count; subpage++) {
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
    return STATUS_SUCCESS;
}

NTSTATUS AgxwMemoryCopyShadowRunToSourceLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T FirstPage, SIZE_T PageCount)
{
    SIZE_T limit;
    SIZE_T index;
    BOOLEAN batch_usable = TRUE;

    if (Adapter == NULL || Allocation == NULL || PageCount == 0u ||
        FirstPage >= Allocation->ShadowPageCount ||
        PageCount > Allocation->ShadowPageCount - FirstPage)
        return STATUS_INVALID_PARAMETER;
    if (PageCount < 2u || Allocation->FallbackRecords == NULL)
        return AgxwMemoryCopyShadowBytesToSourcePageLocked(
            Adapter, Allocation, FirstPage);

    limit = FirstPage + PageCount;
    for (index = FirstPage; index < limit;) {
        AGXW_SOURCE_ALIAS_BATCH batch;
        SIZE_T run = 0u;

        if (batch_usable && (limit - index) >= 2u) {
            run = AgxwMemorySourceAliasBatchMapLocked(
                Adapter, Allocation->FallbackRecords, index, limit,
                &batch, &batch_usable);
        }
        if (run >= 2u) {
            SIZE_T bytes = run * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;

            KeFlushIoBuffers(batch.BackingMdl, TRUE, TRUE);
            if (batch.Alias.CacheType != MmCached)
                KeFlushIoBuffers(batch.Alias.Mdl, TRUE, TRUE);
            KeMemoryBarrier();
            RtlCopyMemory(batch.Mapping, batch.BackingMapping, bytes);
            if (batch.Alias.CacheType != MmCached) {
                KeFlushWriteBuffer();
                KeFlushIoBuffers(batch.Alias.Mdl, TRUE, TRUE);
            } else {
                KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
            }
            KeMemoryBarrier();
            AgxwMemorySourceAliasBatchUnmapLocked(&batch);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->AllocationShadowCopyOutBytes, (LONG64)bytes);
            index += run;
            continue;
        }
        if (run != 0u)
            AgxwMemorySourceAliasBatchUnmapLocked(&batch);
        (VOID)AgxwMemoryCopyShadowBytesToSourcePageLocked(
            Adapter, Allocation, index);
        index++;
    }
    return STATUS_SUCCESS;
}

NTSTATUS AgxwMemoryCopyShadowToSourcePageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex)
{
    struct ntasi_agx_bo_shadow_page *page;
    NTSTATUS status;
    BOOLEAN gpu_auth = FALSE;

    if (Adapter == NULL || Allocation == NULL ||
        PageIndex >= Allocation->ShadowPageCount)
        return STATUS_INVALID_PARAMETER;
    {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(Allocation, PageIndex);

        if (record == NULL)
            return STATUS_SUCCESS;
        page = &record->Page;
        if (page->gpu_dirty == 0u)
            gpu_auth = AgxwAllocationShadowCanPublishLocked(
                Adapter, Allocation, record);
    }
    if (page->bound == 0u || (page->gpu_dirty == 0u && !gpu_auth) ||
        page->source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES) {
        return STATUS_SUCCESS;
    }
    /* A retained alias can outlive VidMm's aperture ownership. Check
     * dirty G13 evictions too, before writing or clearing the dirty bit. */
    if (page->gpu_dirty != 0u &&
        AgxwHardwareProfile(Adapter)->id == AGXW_PROFILE_T6000_G13 &&
        !AgxwAllocationSourcePagesMapped(Adapter, Allocation, page->source_pa))
        return STATUS_DEVICE_BUSY;
    status = AgxwMemoryCopyShadowBytesToSourcePageLocked(
        Adapter, Allocation, PageIndex);
    if (!NT_SUCCESS(status))
        return status;
    if (gpu_auth) {
        (VOID)InterlockedIncrement64(
            &Adapter->AllocationShadowGpuAuthPublishes);
        return STATUS_SUCCESS;
    }
    if (ntasi_agx_bo_shadow_complete_copy_out(page) !=
        NTASI_AGX_BO_BACKING_OK) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    (VOID)InterlockedDecrement(&Adapter->AllocationShadowDirtyPages);
    return STATUS_SUCCESS;
}

/* Pure leaf preflight.  In particular, this function must never allocate an
 * alias, bind/unbind a shadow, copy memory, or update shadow counters.  VidMm
 * retries a refused paging buffer, so even one such side effect turns a stable
 * semantic refusal into unbounded memory traffic.
 *
 * A naturally contiguous, aligned 4x4-KiB source group is already one legal
 * AGX 16-KiB leaf for an ordinary allocation.  A shared primary is different:
 * SetVidPnSourceAddress can arrive with PrimaryAddress == 0 and without a
 * MAP_APERTURE_SEGMENT ledger, so direct scanout needs one stable,
 * allocation-owned physical identity for every native page.  Force even a
 * directly representable primary group through its already-admitted fallback
 * record; ordinary allocations retain the zero-copy direct encoding. */
NTSTATUS AgxwValidateOneAllocationShadowPageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex,
    const struct agxw_dxgk_pte Source[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    uint64_t DriverProtection, BOOLEAN *Valid,
    BOOLEAN *Direct, uint64_t *EncodedPte)
{
    struct ntasi_agx_uat_prot first_protection;
    BOOLEAN valid;
    uint64_t ignored;
    SIZE_T subpage;

    if (Adapter == NULL || Allocation == NULL || Source == NULL ||
        Valid == NULL || Direct == NULL || EncodedPte == NULL ||
        PageIndex >= Allocation->ShadowPageCount) {
        if (Adapter != NULL) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 172);
        }
        return STATUS_INVALID_PARAMETER;
    }
    *Valid = FALSE;
    *Direct = FALSE;
    *EncodedPte = 0u;
    valid = Source[0].valid != 0u;
    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        if ((Source[subpage].valid != 0u) != valid) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 173);
            return STATUS_DATATYPE_MISALIGNMENT;
        }
    }
    if ((DriverProtection & ~(uint64_t)AGXW_VAPROT_ALL) != 0u) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 165);
        return STATUS_INVALID_PARAMETER;
    }
    if (!valid) {
        if (agxw_pte_group_coalesce(
                Source, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
                DriverProtection, &ignored) != 0 || ignored != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 177);
            return STATUS_INVALID_PARAMETER;
        }
        *Valid = FALSE;
        *Direct = TRUE;
        return STATUS_SUCCESS;
    }

    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        if (Source[subpage].zero != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 161);
            return STATUS_INVALID_PARAMETER;
        }
        if (Source[subpage].physical_adapter_index != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 162);
            return STATUS_INVALID_PARAMETER;
        }
        if (Source[subpage].segment != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 163);
            return STATUS_INVALID_PARAMETER;
        }
        if (Source[subpage].large_page != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 164);
            return STATUS_INVALID_PARAMETER;
        }
        if ((DriverProtection & AGXW_VAPROT_WRITE_ONLY) != 0u &&
            Source[subpage].read_only != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 166);
            return STATUS_INVALID_PARAMETER;
        }
        if ((DriverProtection & AGXW_VAPROT_USC) != 0u &&
            Source[subpage].no_execute != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 167);
            return STATUS_INVALID_PARAMETER;
        }
    }
    if (agxw_pte_prot_from_dxgk(
            &Source[0], DriverProtection, &first_protection) != 0) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 168);
        return STATUS_INVALID_PARAMETER;
    }
    for (subpage = 1u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        struct ntasi_agx_uat_prot protection;

        if (agxw_pte_prot_from_dxgk(
                &Source[subpage], DriverProtection, &protection) != 0) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 178);
            return STATUS_INVALID_PARAMETER;
        }
        if (protection.os != first_protection.os ||
            protection.ap != first_protection.ap ||
            protection.uxn != first_protection.uxn ||
            protection.pxn != first_protection.pxn ||
            protection.attridx != first_protection.attridx ||
            protection.sh != first_protection.sh ||
            protection.ng != first_protection.ng) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 179);
            return STATUS_INVALID_PARAMETER;
        }
    }
    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        if (Source[subpage].page_address == 0u ||
            (Source[subpage].page_address & (PAGE_SIZE - 1u)) != 0u ||
            (Source[subpage].page_address >> 48) != 0u) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 183);
            return STATUS_DATATYPE_MISALIGNMENT;
        }
    }

    *Valid = TRUE;
    if (agxw_pte_group_coalesce(
            Source, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
            DriverProtection, EncodedPte) == 0 &&
        !Allocation->Plan.primary) {
        *Direct = TRUE;
        return STATUS_SUCCESS;
    }

    if (Allocation->Plan.require_direct_aperture != 0u &&
        !AgxwUsesAgx3Backend(Adapter)) {
        /* Legacy non-G17 sharing is direct VidMm backing only. On G17,
         * fragmented shareable aperture leaves alias a refcounted 16 KiB UMA
         * slab keyed by their exact 4x4K source PFNs across openers. */
        *Valid = FALSE;
        *EncodedPte = 0u;
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail,
            AGXW_PAGING_DETAIL_SHARED_REQUIRES_DIRECT);
        return STATUS_NOT_SUPPORTED;
    }

    /* All semantic and attribute checks succeeded.  Either physical
     * contiguity failed, or this is a primary whose full driver-owned page
     * ledger is required by the direct-scanout lifetime contract.  Commit may
     * now publish the already-admitted native record and encode its PA. */
    *EncodedPte = 0u;
    *Direct = FALSE;
    return STATUS_SUCCESS;
}

#if 0 /* Superseded by sparse-record identity classification. */
static BOOLEAN AgxwMemoryShadowPageMatches(
    const struct ntasi_agx_bo_shadow_page *Page,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES])
{
    SIZE_T subpage;

    if (Page == NULL || SourcePa == NULL || Page->bound == 0u ||
        Page->source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES) {
        return FALSE;
    }
    for (subpage = 0u;
         subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
        if (Page->source_pa[subpage] != SourcePa[subpage]) {
            return FALSE;
        }
    }
    return TRUE;
}

static NTSTATUS AgxwMemoryRetireShadowBindingLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex)
{
    struct ntasi_agx_bo_shadow_page *page =
        &Allocation->ShadowPages[PageIndex];
    PAGXW_ALLOCATION_SOURCE_ALIAS alias =
        &Allocation->SourceAliases[PageIndex];
    PAGXW_KERNEL_ALLOCATION backing =
        AgxwMemoryShadowBackingAt(Allocation, PageIndex);
    uint64_t physical =
        backing != NULL && backing->PhysicalPages != NULL
            ? backing->PhysicalPages[0]
            : 0u;
    NTSTATUS status;

    if (page->gpu_dirty != 0u) {
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail,
            AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE);
        return STATUS_DEVICE_BUSY;
    }
    if (InterlockedCompareExchange(
            &record->DisplayReferenceCount, 0, 0) != 0) {
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail,
            AGXW_PAGING_DETAIL_SHADOW_DISPLAY_ACTIVE);
        return STATUS_DEVICE_BUSY;
    }
    if (page->bound == 0u) {
        AgxwMemorySourceAliasRelease(alias);
        AgxwMemoryShadowBackingRelease(backing);
        return STATUS_SUCCESS;
    }
    if (page->gpu_dirty != 0u) {
        status = AgxwMemoryCopyShadowToSourcePageLocked(
            Adapter, Allocation, PageIndex);
        if (!NT_SUCCESS(status)) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 174);
            return status;
        }
    }
    if (ntasi_agx_bo_shadow_unbind(page) != NTASI_AGX_BO_BACKING_OK) {
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 175);
        return STATUS_INVALID_DEVICE_STATE;
    }
    AgxwMemorySourceAliasRelease(alias);
    if (!NT_SUCCESS(AgxwMemoryShadowLookupRemoveLocked(
            Adapter, Allocation, PageIndex, physical))) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    AgxwMemoryShadowBackingRelease(backing);
    (VOID)InterlockedDecrement(&Adapter->AllocationShadowBoundPages);
    if (!AgxwAllocationOwnsCanonicalBacking(Allocation)) {
        uint32_t sb = Allocation->ShadowBucketVmId < AGXW_VM_CONTEXT_COUNT
            ? Allocation->ShadowBucketVmId : 0u;
        (VOID)InterlockedDecrement(&Adapter->AllocationNonPrimaryShadowBoundPages);
        (VOID)InterlockedDecrement(&Adapter->AllocationNonPrimaryShadowPagesByVm[sb]);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwPrepareOneAllocationShadowPageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex,
    const struct agxw_dxgk_pte Source[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    uint64_t DriverProtection, uint64_t *EncodedPte)
{
    struct ntasi_agx_bo_shadow_page *page;
    struct ntasi_agx_bo_shadow_page next_page;
    struct agxw_dxgk_pte synthetic[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    uint64_t source_pa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    AGXW_KERNEL_ALLOCATION prepared_backing;
    AGXW_ALLOCATION_SOURCE_ALIAS prepared_alias;
    PAGXW_ALLOCATION_SOURCE_ALIAS active_alias;
    PAGXW_KERNEL_ALLOCATION active_backing;
    BOOLEAN valid;
    BOOLEAN direct;
    BOOLEAN alias_matches;
    BOOLEAN was_bound;
    BOOLEAN backing_prepared = FALSE;
    PAGXW_SHADOW_LOOKUP_ENTRY prepared_lookup = NULL;
    uint64_t encoded;
    SIZE_T subpage;
    NTSTATUS status;

    if (EncodedPte == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *EncodedPte = 0u;
    status = AgxwValidateOneAllocationShadowPageLocked(
        Adapter, Allocation, PageIndex, Source, DriverProtection,
        &valid, &direct, &encoded);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    /* Invalid leaves and directly representable valid leaves need no shadow.
     * Retire a prior fallback binding only after the new leaf was completely
     * validated.  Dirty output is copied to its old canonical source first. */
    if (!valid || direct) {
        if (Allocation->ShadowPages != NULL ||
            Allocation->SourceAliases != NULL) {
            if (Allocation->ShadowPages == NULL ||
                Allocation->SourceAliases == NULL) {
                return STATUS_INVALID_DEVICE_STATE;
            }
            status = AgxwMemoryRetireShadowBindingLocked(
                Adapter, Allocation, PageIndex);
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
        if (valid) {
            (VOID)InterlockedIncrement(&Adapter->ZcLeaf4KValidCount);
        }
        *EncodedPte = encoded;
        return STATUS_SUCCESS;
    }

    if (Allocation->ShadowPages == NULL ||
        Allocation->SourceAliases == NULL ||
        Allocation->ShadowBackings == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    page = &Allocation->ShadowPages[PageIndex];
    active_alias = &Allocation->SourceAliases[PageIndex];
    active_backing = &Allocation->ShadowBackings[PageIndex];

    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        source_pa[subpage] = Source[subpage].page_address;
    }
    was_bound = page->bound != 0u;
    alias_matches = was_bound &&
        AgxwMemoryShadowPageMatches(page, source_pa) &&
        AgxwMemorySourceAliasMatches(active_alias, source_pa);
    if (alias_matches) {
        if (active_backing->PhysicalPages == NULL) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; subpage++) {
            synthetic[subpage] = Source[subpage];
            synthetic[subpage].page_address =
                active_backing->PhysicalPages[0] +
                (uint64_t)subpage * PAGE_SIZE;
            synthetic[subpage].segment = 0u;
        }
        if (agxw_pte_group_coalesce(
                synthetic, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
                DriverProtection, &encoded) != 0) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 177);
            return STATUS_INVALID_PARAMETER;
        }
        /* A replay of the same valid UPDATE is an idempotent metadata hit.
         * Submit-time range synchronization refreshes CPU-owned contents.
         * Read-only SRV promotion to cpu_authoritative applies only to the
         * AGX3 (G15C+) backend; on G13/G14 16K shadow pages, render targets
         * are also mapped read-only as SRVs and must retain GPU CopyOut. */
        {
            const BOOLEAN want_cpu_auth =
                ((DriverProtection & AGXW_VAPROT_USC) != 0u ||
                 (AgxwUsesAgx3Backend(Adapter) && Source[0].read_only != 0u));

            if (want_cpu_auth &&
                page->cpu_authoritative == 0u &&
                ntasi_agx_bo_shadow_mark_cpu_authoritative(page) !=
                    NTASI_AGX_BO_BACKING_OK) {
                (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 181);
                return STATUS_INVALID_DEVICE_STATE;
            }
            if (!want_cpu_auth) {
                page->cpu_authoritative = 0u;
            }
        }
        *EncodedPte = encoded;
        return STATUS_SUCCESS;
    }
    if (page->gpu_dirty != 0u) {
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail,
            AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE);
        return STATUS_DEVICE_BUSY;
    }

    RtlZeroMemory(&prepared_backing, sizeof(prepared_backing));
    if (active_backing->CpuAddress == NULL) {
        status = AgxwMemoryShadowBackingAllocate(
            (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE,
            Allocation->Plan.shadow_cached != 0u, &prepared_backing);
        if (!NT_SUCCESS(status)) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 184);
            return status;
        }
        backing_prepared = TRUE;
    }
    for (subpage = 0u; subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
         subpage++) {
        PAGXW_KERNEL_ALLOCATION encode_backing =
            backing_prepared ? &prepared_backing : active_backing;

        synthetic[subpage] = Source[subpage];
        synthetic[subpage].page_address =
            encode_backing->PhysicalPages[0] +
            (uint64_t)subpage * PAGE_SIZE;
        synthetic[subpage].segment = 0u;
    }
    if (agxw_pte_group_coalesce(
            synthetic, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
            DriverProtection, &encoded) != 0) {
        AgxwMemoryShadowBackingRelease(&prepared_backing);
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 177);
        return STATUS_INVALID_PARAMETER;
    }
    if (backing_prepared) {
        status = AgxwMemoryShadowLookupPublishLocked(
            Adapter, Allocation, PageIndex,
            prepared_backing.PhysicalPages[0], &prepared_lookup);
        if (!NT_SUCCESS(status)) {
            AgxwMemoryShadowBackingRelease(&prepared_backing);
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 186);
            return status;
        }
    }

    RtlZeroMemory(&prepared_alias, sizeof(prepared_alias));
    status = AgxwMemorySourceAliasCreate(
        Allocation, source_pa, &prepared_alias);
    if (!NT_SUCCESS(status)) {
        if (prepared_lookup != NULL) {
            (VOID)AgxwMemoryShadowLookupRemoveLocked(
                Adapter, Allocation, PageIndex,
                prepared_backing.PhysicalPages[0]);
        }
        AgxwMemoryShadowBackingRelease(&prepared_backing);
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 182);
        return status;
    }
    status = AgxwMemoryGatherSourcePageLocked(
        Adapter, &prepared_alias, source_pa);
    if (!NT_SUCCESS(status)) {
        AgxwMemorySourceAliasRelease(&prepared_alias);
        if (prepared_lookup != NULL) {
            (VOID)AgxwMemoryShadowLookupRemoveLocked(
                Adapter, Allocation, PageIndex,
                prepared_backing.PhysicalPages[0]);
        }
        AgxwMemoryShadowBackingRelease(&prepared_backing);
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 176);
        return status;
    }

    /* A dirty old identity stays authoritative until the replacement alias
     * and all replacement bytes are ready.  A failed copy-out leaves the old
     * binding intact; a later failure can at worst leave it clean, never lose
     * GPU output or publish a half-prepared replacement. */
    if (page->gpu_dirty != 0u) {
        status = AgxwMemoryCopyShadowToSourcePageLocked(
            Adapter, Allocation, PageIndex);
        if (!NT_SUCCESS(status)) {
            AgxwMemorySourceAliasRelease(&prepared_alias);
            if (prepared_lookup != NULL) {
                (VOID)AgxwMemoryShadowLookupRemoveLocked(
                    Adapter, Allocation, PageIndex,
                    prepared_backing.PhysicalPages[0]);
            }
            AgxwMemoryShadowBackingRelease(&prepared_backing);
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 174);
            return status;
        }
    }
    next_page = *page;
    next_page.cpu_authoritative = 0u;
    if (ntasi_agx_bo_shadow_bind(
            &next_page, source_pa, NTASI_AGX_BO_SHADOW_MAX_SUBPAGES,
            PAGE_SHIFT, 48u) != NTASI_AGX_BO_BACKING_OK) {
        AgxwMemorySourceAliasRelease(&prepared_alias);
        if (prepared_lookup != NULL) {
            (VOID)AgxwMemoryShadowLookupRemoveLocked(
                Adapter, Allocation, PageIndex,
                prepared_backing.PhysicalPages[0]);
        }
        AgxwMemoryShadowBackingRelease(&prepared_backing);
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 175);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    if (((DriverProtection & AGXW_VAPROT_USC) != 0u ||
         (AgxwUsesAgx3Backend(Adapter) && Source[0].read_only != 0u)) &&
        next_page.cpu_authoritative == 0u &&
        ntasi_agx_bo_shadow_mark_cpu_authoritative(&next_page) !=
            NTASI_AGX_BO_BACKING_OK) {
        AgxwMemorySourceAliasRelease(&prepared_alias);
        if (prepared_lookup != NULL) {
            (VOID)AgxwMemoryShadowLookupRemoveLocked(
                Adapter, Allocation, PageIndex,
                prepared_backing.PhysicalPages[0]);
        }
        AgxwMemoryShadowBackingRelease(&prepared_backing);
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 181);
        return STATUS_INVALID_DEVICE_STATE;
    }

    /* No fallible work remains.  Publish bytes, alias, and identity while the
     * DeviceLock excludes submit/completion walkers. */
    if (backing_prepared) {
        *active_backing = prepared_backing;
        RtlZeroMemory(&prepared_backing, sizeof(prepared_backing));
    }
    AgxwMemoryPublishStagedShadowPageLocked(
        Adapter, Allocation, PageIndex);
    AgxwMemorySourceAliasRelease(active_alias);
    *active_alias = prepared_alias;
    RtlZeroMemory(&prepared_alias, sizeof(prepared_alias));
    *page = next_page;
    if (!was_bound) {
        (VOID)InterlockedIncrement(&Adapter->AllocationShadowBoundPages);
        if (!AgxwAllocationOwnsCanonicalBacking(Allocation)) {
            if (!Allocation->ShadowBucketLatched) {
                Allocation->ShadowBucketVmId =
                    (Allocation->Plan.shareable == 0u && Allocation->OwnerVmId > 0u &&
                     Allocation->OwnerVmId < AGXW_VM_CONTEXT_COUNT)
                        ? Allocation->OwnerVmId
                        : 0u;
                Allocation->ShadowBucketLatched = TRUE;
            }
            (VOID)InterlockedIncrement(&Adapter->AllocationNonPrimaryShadowBoundPages);
            (VOID)InterlockedIncrement(
                &Adapter->AllocationNonPrimaryShadowPagesByVm[Allocation->ShadowBucketVmId]);
        }
    }
    *EncodedPte = encoded;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwValidateAllocationLeafShadowLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t AllocationOffset, const struct agxw_dxgk_pte *Source,
    uint64_t DriverProtection, uint64_t *EncodedPte)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    BOOLEAN valid;
    BOOLEAN direct;
    SIZE_T page_index;

    if (allocation == NULL || Source == NULL || EncodedPte == NULL ||
        (AllocationOffset & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        AllocationOffset > allocation->Plan.allocation_size ||
        NTASI_AGX_BO_UAT_PAGE_SIZE >
            allocation->Plan.allocation_size - AllocationOffset) {
        if (Adapter != NULL) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 171);
        }
        return STATUS_INVALID_PARAMETER;
    }
    page_index = (SIZE_T)(AllocationOffset /
                              NTASI_AGX_BO_UAT_PAGE_SIZE);
    return AgxwValidateOneAllocationShadowPageLocked(
        Adapter, allocation, page_index, Source, DriverProtection,
        &valid, &direct, EncodedPte);
}

_Use_decl_annotations_
NTSTATUS AgxwPrepareAllocationLeafShadowLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t AllocationOffset, const struct agxw_dxgk_pte *Source,
    uint64_t DriverProtection, uint64_t *EncodedPte)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    SIZE_T page_index;

    if (allocation == NULL || Source == NULL || EncodedPte == NULL ||
        (AllocationOffset & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        AllocationOffset > allocation->Plan.allocation_size ||
        NTASI_AGX_BO_UAT_PAGE_SIZE >
            allocation->Plan.allocation_size - AllocationOffset) {
        if (Adapter != NULL) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, 171);
        }
        return STATUS_INVALID_PARAMETER;
    }
    page_index = (SIZE_T)(AllocationOffset /
                              NTASI_AGX_BO_UAT_PAGE_SIZE);
    return AgxwPrepareOneAllocationShadowPageLocked(
        Adapter, allocation, page_index, Source, DriverProtection,
        EncodedPte);
}

_Use_decl_annotations_
NTSTATUS AgxwPrepareAllocationLeafShadow64KLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t AllocationOffset, const struct agxw_dxgk_pte *Source,
    uint64_t DriverProtection, uint64_t *EncodedPtes)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    SIZE_T first_page;
    SIZE_T native_page;

    if (allocation == NULL || Source == NULL || EncodedPtes == NULL ||
        (AllocationOffset & (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)) != 0u ||
        AllocationOffset > allocation->Plan.allocation_size ||
        AGXW_WDDM_LARGE_PAGE_SIZE >
            allocation->Plan.allocation_size - AllocationOffset) {
        return STATUS_INVALID_PARAMETER;
    }
    first_page = (SIZE_T)(AllocationOffset /
                              NTASI_AGX_BO_UAT_PAGE_SIZE);
    for (native_page = 0u;
         native_page < AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
         native_page++) {
        struct agxw_dxgk_pte group[
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
        SIZE_T subpage;
        NTSTATUS status;

        for (subpage = 0u;
             subpage < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
             subpage++) {
            group[subpage] = *Source;
            if (Source->valid != 0u) {
                group[subpage].page_address =
                    Source->page_address +
                    native_page * NTASI_AGX_BO_UAT_PAGE_SIZE +
                    subpage * PAGE_SIZE;
            }
        }
        status = AgxwPrepareOneAllocationShadowPageLocked(
            Adapter, allocation, first_page + native_page, group,
            DriverProtection, &EncodedPtes[native_page]);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }
    return STATUS_SUCCESS;
}
#endif
