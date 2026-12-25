/* SPDX-License-Identifier: MIT */
#include "AppleAgxWddmPagingInternal.h"

static BOOLEAN AgxwNormalizeDxgkPteLocked(
    PAGXW_ADAPTER Adapter, struct agxw_dxgk_pte *Pte, SIZE_T Length,
    ULONG Purpose, HANDLE OwnerProcess)
{
    D3DGPU_PHYSICAL_ADDRESS address;
    uint64_t physical;

    if (Pte == NULL || !Pte->valid) {
        return Pte != NULL;
    }
    RtlZeroMemory(&address, sizeof(address));
    address.SegmentId = Pte->segment;
    address.SegmentOffset = Pte->page_address;
    if (!AgxwResolveGpuPhysicalAddressLocked(
            Adapter, &address, Length, OwnerProcess, Purpose, &physical)) {
        return FALSE;
    }
    Pte->page_address = physical;
    Pte->segment = 0u;
    return TRUE;
}

/* DeviceLock must be held. VidMm creates privileged DMA buffers itself, so
 * UPDATE_PAGE_TABLE is documented to carry a NULL hAllocation for them. Do
 * not turn that into a general allocationless-leaf escape: prove that every
 * original PTE names consecutive pages of one live, non-dummy aperture MAP
 * whose allocation handle was also NULL. The durable PFN snapshot is used
 * because the MAP callback's MDL is not owned past BuildPagingBuffer. */
static BOOLEAN AgxwAllocationlessDmaRunMappedLocked(
    PAGXW_ADAPTER Adapter, const struct agxw_dxgk_pte *Ptes,
    uint32_t EntryCount, SIZE_T EntryLength)
{
    SIZE_T pages_per_entry;
    SIZE_T total_pages;
    ULONG mapping_index;

    if (Adapter == NULL || Ptes == NULL || EntryCount == 0u ||
        Adapter->ApertureMappingCount == 0u ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL ||
        (EntryLength != (SIZE_T)AGXW_WDDM_PAGE_SIZE &&
         EntryLength != (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE) ||
        (EntryLength & (PAGE_SIZE - 1u)) != 0u) {
        return FALSE;
    }
    pages_per_entry = EntryLength / PAGE_SIZE;
    if ((SIZE_T)EntryCount > MAXSIZE_T / pages_per_entry) {
        return FALSE;
    }
    total_pages = (SIZE_T)EntryCount * pages_per_entry;

    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCount;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        SIZE_T relative;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->Allocation != NULL ||
            mapping->NumberOfPages < total_pages ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages) {
            continue;
        }
        for (relative = 0u;
             relative <= mapping->NumberOfPages - total_pages;
             relative++) {
            SIZE_T entry;
            BOOLEAN match = TRUE;

            for (entry = 0u; entry < (SIZE_T)EntryCount && match;
                 entry++) {
                const struct agxw_dxgk_pte *pte = &Ptes[entry];
                SIZE_T subpage;

                if (!pte->valid || pte->zero || pte->large_page ||
                    pte->physical_adapter_index != 0u ||
                    (pte->page_address & (PAGE_SIZE - 1u)) != 0u ||
                    (pte->segment != 0u &&
                     pte->segment != AGXW_SEGMENT_APERTURE)) {
                    match = FALSE;
                    break;
                }
                for (subpage = 0u; subpage < pages_per_entry;
                     subpage++) {
                    SIZE_T aperture_page =
                        mapping->OffsetInPages + relative +
                        entry * pages_per_entry + subpage;
                    PFN_NUMBER snapshot =
                        Adapter->AperturePagePfns[aperture_page];

                    if (snapshot == AGXW_APERTURE_INVALID_PFN) {
                        match = FALSE;
                        break;
                    }
                    if (pte->segment == 0u) {
                        uint64_t expected =
                            pte->page_address +
                            (uint64_t)subpage * PAGE_SIZE;

                        if (expected >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
                            (uint64_t)snapshot !=
                                (expected >> PAGE_SHIFT)) {
                            match = FALSE;
                            break;
                        }
                    } else if ((pte->page_address >> PAGE_SHIFT) +
                                   subpage !=
                               (uint64_t)aperture_page) {
                        match = FALSE;
                        break;
                    }
                }
            }
            if (match) {
                return TRUE;
            }
        }
    }
    return FALSE;
}

/* DeviceLock must be held. Every kernel-owned lightweight SystemContext or
 * InternalContext can receive a scheduler DMA pool. VidMm has mapped these as
 * either sixteen discontiguous 4-KiB PFNs for a 64-KiB allocation or four
 * contiguous PFNs for one native 16-KiB page. Both requests are handleless and
 * can arrive before CreateContext. The portable validator pins their complete
 * geometry and proves the substituted per-process twin group by group. */
static BOOLEAN AgxwPagingDmaTwinUpdateValidLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    UINT Flags, BOOLEAN Repeat, uint64_t *TwinPhysicalAddress)
{
    struct agxw_dxgk_pte entries[
        AGXW_WDDM_LARGE_PAGE_SIZE / AGXW_WDDM_PAGE_SIZE];
    uint64_t twin_physical = 0u;
    uint32_t index;

    if (TwinPhysicalAddress != NULL)
        *TwinPhysicalAddress = 0u;
    if (Adapter == NULL || Update == NULL || Repeat ||
        TwinPhysicalAddress == NULL ||
        (Flags != 0u && Flags != 0x2u) ||
        !AgxwProcessPagingDmaTwinLocked(
            Adapter, Update->hProcess, &twin_physical) ||
        (twin_physical &
         (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)) != 0u ||
        Update->hAllocation != NULL || Update->PageTableLevel != 0u ||
        Update->DriverProtection != 0u ||
        Update->AllocationOffsetInBytes != 0u ||
        (Update->NumPageTableEntries != AGXW_PTE_GROUP_COALESCE_4K &&
         Update->NumPageTableEntries !=
             AGXW_WDDM_LARGE_PAGE_SIZE / PAGE_SIZE) ||
        Update->pPageTableEntries == NULL ||
        Update->pPageTableEntries64KB != NULL) {
        return FALSE;
    }
    for (index = 0u; index < Update->NumPageTableEntries; index++) {
        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[index], &entries[index])) {
            return FALSE;
        }
    }
    if (agxw_paging_dma_twin_leaf_span_validate(
            entries, Update->NumPageTableEntries, Update->StartIndex,
            (uint64_t)Update->FirstPteVirtualAddress,
            twin_physical, AGXW_PHYSICAL_ADDRESS_LIMIT) != 0) {
        return FALSE;
    }
    *TwinPhysicalAddress = twin_physical;
    return TRUE;
}

static NTSTATUS AgxwValidateAllocationRange(
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    const struct agxw_allocation_plan *Plan,
    BOOLEAN HasPlan,
    uint64_t LogicalPageSize)
{
    uint64_t length;

    if (Update->PageTableLevel != 0u) {
        return STATUS_SUCCESS;
    }
    if (LogicalPageSize != AGXW_WDDM_PAGE_SIZE &&
        LogicalPageSize != AGXW_WDDM_LARGE_PAGE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((uint64_t)Update->NumPageTableEntries >
        UINT64_MAX / LogicalPageSize) {
        return STATUS_INVALID_PARAMETER;
    }
    length = (uint64_t)Update->NumPageTableEntries * LogicalPageSize;
    if (Update->hAllocation == NULL) {
        return STATUS_SUCCESS; /* valid PTEs are rejected during translation */
    }
    if (!HasPlan || Update->AllocationOffsetInBytes > Plan->allocation_size ||
        length > Plan->allocation_size - Update->AllocationOffsetInBytes) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((Update->AllocationOffsetInBytes & (LogicalPageSize - 1u)) != 0u ||
        (length & (LogicalPageSize - 1u)) != 0u) {
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    return STATUS_SUCCESS;
}

static VOID AgxwGetLocalLeafDisposition(
    PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction,
    const struct agxw_dxgk_pte *SourceGroups,
    uint32_t GroupCount,
    LONG *DirectNativePages,
    LONG *UnexpectedShadowPages,
    LONG *MixedNativePages)
{
    uint32_t direct = 0u;
    uint32_t unexpected = 0u;
    uint32_t mixed = 0u;

    if (DirectNativePages == NULL || UnexpectedShadowPages == NULL ||
        MixedNativePages == NULL)
        return;
    *DirectNativePages = 0;
    *UnexpectedShadowPages = 0;
    *MixedNativePages = 0;
    if (!AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    AgxwAllocationLeafTransactionRangeDisposition(
        Transaction, SourceGroups, GroupCount,
        Adapter->BackingPoolPartition.vidmm_local_base,
        Adapter->BackingPoolPartition.vidmm_local_size,
        &direct, &unexpected, &mixed);
    *DirectNativePages = (LONG)direct;
    *UnexpectedShadowPages = (LONG)unexpected;
    *MixedNativePages = (LONG)mixed;
}

static NTSTATUS AgxwPrepareLeafEntries64K(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN HasPlan,
    BOOLEAN AllowAllocationlessDma,
    BOOLEAN Repeat,
    uint64_t DriverProtection,
    uint64_t *Staged,
    uint32_t OutputCount,
    PAGXW_ALLOCATION_LEAF_TRANSACTION *TransactionOut,
    LONG *ZeroCopyDelta,
    LONG *LocalDirectDelta,
    LONG *LocalUnexpectedDelta,
    LONG *LocalMixedDelta)
{
    uint32_t input_count;
    uint32_t input_index;
    LONG zero_copy_delta = 0;

    if (TransactionOut != NULL)
        *TransactionOut = NULL;
    if (ZeroCopyDelta != NULL)
        *ZeroCopyDelta = 0;
    if (LocalDirectDelta != NULL)
        *LocalDirectDelta = 0;
    if (LocalUnexpectedDelta != NULL)
        *LocalUnexpectedDelta = 0;
    if (LocalMixedDelta != NULL)
        *LocalMixedDelta = 0;

    if (TransactionOut == NULL || ZeroCopyDelta == NULL ||
        LocalDirectDelta == NULL || LocalUnexpectedDelta == NULL ||
        LocalMixedDelta == NULL ||
        OutputCount == 0u ||
        OutputCount % AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    input_count = OutputCount / AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
    for (input_index = 0u; input_index < input_count; input_index++) {
        struct agxw_dxgk_pte pte;
        BOOLEAN allocationless_dma;
        uint32_t source_index = Repeat ? 0u : input_index;

        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[source_index], &pte)) {
            return STATUS_DATA_ERROR;
        }
        allocationless_dma =
            AllowAllocationlessDma &&
            AgxwAllocationlessDmaRunMappedLocked(
                Adapter, &pte, 1u,
                (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE);
        if (!AgxwNormalizeDxgkPteLocked(
                Adapter, &pte, (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE,
                AGXW_RESOLVE_LEAF, Update->hProcess)) {
            return STATUS_CONFLICTING_ADDRESSES;
        }
        if (pte.valid && !HasPlan && !allocationless_dma) {
            return STATUS_INVALID_HANDLE;
        }
        /* CreateAllocation and the resident aperture segment both require
         * VidMm's 64-KiB page format. One normalized source PTE therefore
         * names a physically contiguous 64-KiB run, which the AGX UAT can
         * address directly as four 16-KiB leaves. */
        if (HasPlan) {
            uint32_t native_page;

            for (native_page = 0u;
                 native_page < AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
                 native_page++) {
                uint32_t output_index =
                    input_index * AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE +
                    native_page;
                uint32_t subpage;

                for (subpage = 0u;
                     subpage < AGXW_PTE_GROUP_COALESCE_4K; subpage++) {
                    struct agxw_dxgk_pte *group_pte =
                        &Adapter->PagingLeafSourceGroups[
                            output_index * AGXW_PTE_GROUP_COALESCE_4K +
                            subpage];

                    *group_pte = pte;
                    if (pte.valid) {
                        group_pte->page_address =
                            pte.page_address +
                            (uint64_t)native_page * AGXW_PAGE_SIZE +
                            (uint64_t)subpage * AGXW_WDDM_PAGE_SIZE;
                    }
                }
            }
        } else if (agxw_pte_expand_64k(
                       &pte, DriverProtection,
                       &Staged[input_index *
                               AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE]) != 0) {
            return STATUS_DATATYPE_MISALIGNMENT;
        }
        if (pte.valid && (HasPlan || allocationless_dma))
            zero_copy_delta++;
    }
    if (HasPlan) {
        NTSTATUS status = AgxwPrepareAllocationLeafTransactionLocked(
            Adapter, Update->hAllocation,
            Update->AllocationOffsetInBytes,
            Adapter->PagingLeafSourceGroups, OutputCount,
            DriverProtection, Staged, TransactionOut);

        if (!NT_SUCCESS(status))
            return status;
        AgxwGetLocalLeafDisposition(
            Adapter, *TransactionOut, Adapter->PagingLeafSourceGroups,
            OutputCount, LocalDirectDelta, LocalUnexpectedDelta,
            LocalMixedDelta);
    }
    *ZeroCopyDelta = zero_copy_delta;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwPrepareLeafEntries(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN HasPlan,
    BOOLEAN AllowAllocationlessDma,
    uint64_t PagingDmaTwinAddress,
    BOOLEAN Repeat,
    uint64_t DriverProtection,
    uint64_t *Staged,
    uint32_t OutputCount,
    PAGXW_ALLOCATION_LEAF_TRANSACTION *TransactionOut,
    LONG *ZeroCopyDelta,
    LONG *LocalDirectDelta,
    LONG *LocalUnexpectedDelta,
    LONG *LocalMixedDelta)
{
    uint32_t output_index;
    LONG zero_copy_delta = 0;

    if (TransactionOut == NULL || ZeroCopyDelta == NULL ||
        LocalDirectDelta == NULL || LocalUnexpectedDelta == NULL ||
        LocalMixedDelta == NULL)
        return STATUS_INVALID_PARAMETER;
    *TransactionOut = NULL;
    *ZeroCopyDelta = 0;
    *LocalDirectDelta = 0;
    *LocalUnexpectedDelta = 0;
    *LocalMixedDelta = 0;

    for (output_index = 0; output_index < OutputCount; output_index++) {
        struct agxw_dxgk_pte *group =
            &Adapter->PagingLeafSourceGroups[
                output_index * AGXW_PTE_GROUP_COALESCE_4K];
        BOOLEAN allocationless_dma;
        uint32_t group_index;

        /* Preserve original segment/PFN identity until the complete
         * allocationless DMA group has been proven against the MAP ledger. */
        for (group_index = 0;
             group_index < AGXW_PTE_GROUP_COALESCE_4K;
             group_index++) {
            uint32_t source_index =
                Repeat ? 0u
                       : output_index * AGXW_PTE_GROUP_COALESCE_4K +
                             group_index;

            if (!AgxwDxgkPteConvert(
                    &Update->pPageTableEntries[source_index],
                    &group[group_index])) {
                return STATUS_DATA_ERROR;
            }
        }
        allocationless_dma = PagingDmaTwinAddress != 0u;
        if (PagingDmaTwinAddress != 0u) {
            uint64_t twin =
                PagingDmaTwinAddress +
                (uint64_t)output_index * AGXW_PAGE_SIZE;

            for (group_index = 0;
                 group_index < AGXW_PTE_GROUP_COALESCE_4K;
                 group_index++) {
                group[group_index].page_address =
                    twin + (uint64_t)group_index * PAGE_SIZE;
                group[group_index].segment = 0u;
            }
        } else {
            allocationless_dma =
                AllowAllocationlessDma &&
                AgxwAllocationlessDmaRunMappedLocked(
                    Adapter, group, AGXW_PTE_GROUP_COALESCE_4K,
                    (SIZE_T)AGXW_WDDM_PAGE_SIZE);
        }
        for (group_index = 0;
             group_index < AGXW_PTE_GROUP_COALESCE_4K;
             group_index++) {
            if (!AgxwNormalizeDxgkPteLocked(
                    Adapter, &group[group_index],
                    (SIZE_T)AGXW_WDDM_PAGE_SIZE, AGXW_RESOLVE_LEAF,
                    Update->hProcess)) {
                return STATUS_CONFLICTING_ADDRESSES;
            }
            if (group[group_index].valid) {
                /* DXGK_PTE.CacheCoherent selects the GPU-side UAT memory
                 * attribute; WDDM does not promise it equals the allocation's
                 * CPU caching flag. The portable encoder validates both legal
                 * UAT policies, so only missing allocation ownership is an
                 * error here. */
                if (!HasPlan && !allocationless_dma) {
                    return STATUS_INVALID_HANDLE;
                }
            }
        }
        if (!HasPlan) {
            /* Handleless paging leaves have no allocation-owned native
             * backing.  Keep them fail-closed unless the GDI twin or live
             * aperture proof above made the four source pages representable
             * as one attribute-identical AGX leaf. */
            if (group[0].valid && allocationless_dma)
                zero_copy_delta++;
            if (agxw_pte_group_coalesce(
                    group, AGXW_PTE_GROUP_COALESCE_4K,
                    DriverProtection,
                    &Staged[output_index]) != 0) {
                return STATUS_DATATYPE_MISALIGNMENT;
            }
        }
    }
    if (HasPlan) {
        NTSTATUS status = AgxwPrepareAllocationLeafTransactionLocked(
            Adapter, Update->hAllocation,
            Update->AllocationOffsetInBytes,
            Adapter->PagingLeafSourceGroups, OutputCount,
            DriverProtection, Staged, TransactionOut);

        if (!NT_SUCCESS(status))
            return status;
        zero_copy_delta = (LONG)
            AgxwAllocationLeafTransactionDirectValidCount(*TransactionOut);
        AgxwGetLocalLeafDisposition(
            Adapter, *TransactionOut, Adapter->PagingLeafSourceGroups,
            OutputCount, LocalDirectDelta, LocalUnexpectedDelta,
            LocalMixedDelta);
    }
    *ZeroCopyDelta = zero_copy_delta;
    return STATUS_SUCCESS;
}

/* Boot 2 (C2 round 3): the live twin whose hardware page is Physical, or
 * NULL. DeviceLock held. */
static PAGXW_PAGE_TABLE_SHADOW AgxwTwinAtHardwareLocked(PAGXW_ADAPTER Adapter, uint64_t Physical)
{
    ULONG index;

    for (index = 0u; Adapter->PageTableShadows != NULL && index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->HardwarePhysicalAddress.QuadPart > 0 &&
            (uint64_t)shadow->HardwarePhysicalAddress.QuadPart == Physical)
            return shadow;
    }
    return NULL;
}

/* Boot 2 (C2 round 3, rule C's census): the aperture page an unresolved
 * TABLE pointer names is bound to a twin of a process other than Process.
 * For the count only. DeviceLock held. */
static BOOLEAN AgxwApertureTableOtherOwnerLocked(
    PAGXW_ADAPTER Adapter, const struct agxw_dxgk_pte *Pte, HANDLE Process)
{
    SIZE_T page;
    PFN_NUMBER pfn;
    ULONG index;

    if (Pte->segment != AGXW_SEGMENT_APERTURE || Adapter->AperturePagePfns == NULL ||
        Adapter->PageTableShadows == NULL || (Pte->page_address & (PAGE_SIZE - 1u)) != 0u)
        return FALSE;
    page = (SIZE_T)(Pte->page_address / PAGE_SIZE);
    if (page >= Adapter->AperturePageCount)
        return FALSE;
    pfn = Adapter->AperturePagePfns[page];
    if (pfn == AGXW_APERTURE_INVALID_PFN)
        return FALSE;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->BackingBound && shadow->BackingAperturePage == page &&
            shadow->CanonicalPhysicalAddress == ((uint64_t)pfn << PAGE_SHIFT) &&
            shadow->OwnerProcess != NULL && shadow->OwnerProcess != Process)
            return TRUE;
    }
    return FALSE;
}

/* Boot 2 (C2 round 3, rule D): Physical is a page VidMm keeps a table in,
 * the canonical page of a live twin. DeviceLock held. */
static BOOLEAN AgxwPageIsTwinCanonicalLocked(PAGXW_ADAPTER Adapter, uint64_t Physical)
{
    ULONG index;

    for (index = 0u; Adapter->PageTableShadows != NULL && index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->CanonicalPhysicalAddress == Physical)
            return TRUE;
    }
    return FALSE;
}

/* C2 round 4 (N-3): TRUE when Physical is the canonical page of a live twin
 * that is actually active as a table (a root, or referenced by a valid entry
 * of another live twin). Stale/freed leaf twins whose canonical page VidMm
 * later reuses for an allocationless aperture DMA mapping return FALSE so they
 * fall through to the ordinary partial-leaf path without marking the process. */
static BOOLEAN AgxwPageIsActiveTableTwinCanonicalLocked(PAGXW_ADAPTER Adapter, uint64_t Physical)
{
    ULONG index;

    if (Adapter == NULL || Adapter->PageTableShadows == NULL)
        return FALSE;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];
        uint64_t frame;
        ULONG other;

        if (!shadow->InUse || shadow->CanonicalPhysicalAddress != Physical)
            continue;
        if (shadow->RootOwner != NULL)
            return TRUE;
        if (shadow->HardwarePhysicalAddress.QuadPart <= 0)
            continue;
        frame = (uint64_t)shadow->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS;
        for (other = 0u; other < Adapter->PageTableShadowCapacity; other++) {
            PAGXW_PAGE_TABLE_SHADOW parent = &Adapter->PageTableShadows[other];
            const volatile LONG64 *entries;
            ULONG entry;

            if (!parent->InUse || parent == shadow || parent->HardwareCpuAddress == NULL)
                continue;
            if (parent->LevelRecorded && parent->TableLevel == 0u &&
                parent->OwnerProcess != NULL)
                continue;
            entries = (const volatile LONG64 *)parent->HardwareCpuAddress;
            for (entry = 0u; entry < (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)); entry++) {
                uint64_t val = (uint64_t)entries[entry];

                if ((val & NTASI_AGX_UAT_PTE_VALID) != 0u && AgxwUatEntryFrame(val) == frame)
                    return TRUE;
            }
        }
    }
    return FALSE;
}

/* Rule B (MEMORY-MODEL.md): an entry whose table page has no twin to be had
 * (the resolver gives a TABLE request no address, or the child's twin cannot
 * be made because the reserve is exhausted) is staged invalid and counted in
 * *InvalidatedOut instead of failing the update; the caller journals and
 * counts it after the commit. The GPU faults below that entry and is never
 * handed VidMm's page. */
static NTSTATUS AgxwPrepareTableEntries(
    PAGXW_ADAPTER Adapter,
    PAGXW_PAGE_TABLE_TRANSACTION TableTransaction,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN Repeat,
    uint64_t *Staged,
    uint32_t OutputCount,
    uint32_t *InvalidatedOut)
{
    uint32_t output_index;
    uint32_t invalidated = 0u;

    *InvalidatedOut = 0u;
    for (output_index = 0; output_index < OutputCount; output_index++) {
        struct agxw_dxgk_pte pte;
        PAGXW_PAGE_TABLE_SHADOW child_shadow = NULL;
        PAGXW_PAGE_TABLE_SHADOW found;
        uint32_t source_index = Repeat ? 0u : output_index;
        NTSTATUS status;
        BOOLEAN made;
        BOOLEAN claimed;
        ULONG reclaim_before;
        LONG detail_before;
        ULONG plan_index;
        ULONG reason;
        UINT recorded_level;

        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[source_index], &pte)) {
            (VOID)InterlockedExchange(
                &Adapter->PagingFailureDetail, 181);
            return STATUS_INVALID_PARAMETER;
        }

        /* Windows can publish a parent PTE before the child's first UPDATE or
         * MAP callback. Segment 0 then contains only the child's canonical
         * first 4 KiB PFN, which is often not 16 KiB aligned and says nothing
         * about the other three PFNs. Materialize/reuse the process-owned AGX
         * twin before encoding the parent pointer. Later child callbacks bind
         * their CPU/MDL identity to this exact provisional shadow. */
        if (pte.valid && pte.segment == 0u) {
            if (pte.zero) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 182);
                return STATUS_INVALID_PARAMETER;
            }
            if (pte.large_page) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 183);
                return STATUS_INVALID_PARAMETER;
            }
            if (pte.physical_adapter_index != 0u) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 184);
                return STATUS_INVALID_PARAMETER;
            }
            if (pte.page_table_page_size > 1u ||
                (Update->PageTableLevel != 1u &&
                 pte.page_table_page_size != 0u)) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 185);
                return STATUS_INVALID_PARAMETER;
            }
            if (pte.page_address == 0u ||
                (pte.page_address & (PAGE_SIZE - 1u)) != 0u) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 186);
                return STATUS_INVALID_PARAMETER;
            }
            /* Boot 2 (C2 round 3, D1): the one admission with create or
             * claim. A root is never a table pointer here, the process's own
             * included (a lookup with no process finds any owner, and for the
             * paging process only a twin recorded as a root is refused, rule
             * E). Checked before the preparation, so nothing is rebound or
             * claimed. For the paging process D1 also re-purposes a child
             * whose recorded level does not match (below), where it adopted
             * it before. */
            found = NULL;
            if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
                    Adapter, pte.page_address, Update->hProcess, &found))
                found = NULL;
            if (found != NULL &&
                (Update->hProcess != NULL ? AgxwTwinIsRootLocked(Adapter, found)
                                          : found->RootOwner != NULL)) {
                AgxwTableRefusalNoteLocked(Adapter, AGXW_TABLE_REFUSE_ROOT);
                Staged[output_index] = 0u;
                invalidated++;
                continue;
            }
            claimed = Update->hProcess != NULL && found != NULL &&
                      found->OwnerProcess == NULL ? TRUE : FALSE;
            reclaim_before = TableTransaction->ReclaimCount;
            detail_before = InterlockedCompareExchange(&Adapter->PagingFailureDetail, 0, 0);
            child_shadow = NULL;
            status = AgxwPageTableTransactionPrepareShadowLocked(
                TableTransaction, pte.page_address, NULL,
                Update->hProcess, &child_shadow);
            if (status == STATUS_INSUFFICIENT_RESOURCES) {
                /* Rule B (B5): no twin can be made for the child (nothing
                 * was prepared for it). The entry is written invalid. */
                Staged[output_index] = 0u;
                invalidated++;
                continue;
            }
            if (!NT_SUCCESS(status)) {
                LONG detail = InterlockedCompareExchange(
                    &Adapter->PagingFailureDetail, 0, 0);

                /* C2 round 3 (the coordinator's (d)): another process's twin
                 * the preflight will not reclaim (191), or one found owned
                 * by another process (196), makes this entry invalid,
                 * counted as another owner; the update's other entries are
                 * written. The reclaim list and the detail are as before
                 * this entry. */
                if (Update->hProcess != NULL && (detail == 191 || detail == 196)) {
                    TableTransaction->ReclaimCount = reclaim_before;
                    (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, detail_before);
                    AgxwTableRefusalNoteLocked(Adapter, AGXW_TABLE_REFUSE_OWNER);
                    Staged[output_index] = 0u;
                    invalidated++;
                    continue;
                }
                if (detail < 191) {
                    (VOID)InterlockedExchange(
                        &Adapter->PagingFailureDetail, 188);
                }
                return status;
            }
            if (child_shadow == NULL ||
                child_shadow->HardwarePhysicalAddress.QuadPart <= 0) {
                (VOID)InterlockedExchange(
                    &Adapter->PagingFailureDetail, 189);
                return STATUS_INVALID_DEVICE_STATE;
            }
            made = FALSE;
            for (plan_index = 0u; plan_index < TableTransaction->ShadowCount; plan_index++)
                if (TableTransaction->Shadow[plan_index].Shadow == child_shadow &&
                    TableTransaction->Shadow[plan_index].NewShadow)
                    made = TRUE;
            reason = AgxwTableChildAdmitLocked(
                Adapter, Update->hProcess, Update->PageTableLevel, child_shadow, made || claimed);
            if (Update->hProcess == NULL && reason == AGXW_TABLE_ADMIT && !made &&
                AgxwTwinLevelLocked(child_shadow, &recorded_level) &&
                recorded_level + 1u != Update->PageTableLevel)
                reason = AGXW_TABLE_REFUSE_LEVEL;
            if (reason == AGXW_TABLE_REFUSE_LEVEL && Update->PageTableLevel != 0u) {
                /* Part 8 (C1(a)), then C2 round 3 (rule B, M-1): a child of
                 * level L-1 found at another level, or with none recorded,
                 * is re-purposed: un-named everywhere first, zeroed into the
                 * transaction's changed count (so the change ends with the
                 * invalidate, and case A applies), its level recorded. */
                (VOID)AgxwTwinUnnameLocked(Adapter, child_shadow, AGXW_UNNAME_LEVEL);
                TableTransaction->ChangedValid += AgxwTwinZeroForNewUseLocked(
                    Adapter, child_shadow, (LONG)Update->PageTableLevel - 1,
                    &Adapter->PagingTwinReuseZeroedLevel);
                TableTransaction->ChangedOwner = Update->hProcess;
                reason = AGXW_TABLE_ADMIT;
            }
            if (reason != AGXW_TABLE_ADMIT) {
                AgxwTableRefusalNoteLocked(Adapter, reason);
                Staged[output_index] = 0u;
                invalidated++;
                continue;
            }
            /* Rule A: a twin this door created or claimed empty is recorded
             * at the level below. */
            if ((made || claimed) && Update->PageTableLevel != 0u) {
                child_shadow->TableLevel = (UCHAR)(Update->PageTableLevel - 1u);
                child_shadow->LevelRecorded = TRUE;
            }
            AgxwTableDoorNoteLocked(made ? &Adapter->PagingDoorSeg0Created : &Adapter->PagingDoorSeg0Found,
                                    Adapter);
            pte.page_address =
                (uint64_t)child_shadow->HardwarePhysicalAddress.QuadPart;
            pte.segment = 0u;
        } else if (pte.valid) {
            const struct agxw_dxgk_pte named = pte;
            PAGXW_PAGE_TABLE_SHADOW child = NULL;
            ULONG reason;

            /* Boot 2 (C2 round 3, D2): an aperture-segment pointer. The TABLE
             * resolve finds the twin bound at that page and generation (the
             * process's own or an unowned one; any for the paging process);
             * the one admission without create or claim decides. */
            if (!AgxwNormalizeDxgkPteLocked(
                    Adapter, &pte, (SIZE_T)AGXW_PAGE_SIZE,
                    AGXW_RESOLVE_TABLE, Update->hProcess)) {
                /* Rule B: the table page has no twin of this process, so the
                 * pointer gets no address. The entry is written invalid; a
                 * twin of another process bound there is counted (rule C). */
                if (Update->hProcess != NULL &&
                    AgxwApertureTableOtherOwnerLocked(Adapter, &named, Update->hProcess))
                    AgxwTableRefusalNoteLocked(Adapter, AGXW_TABLE_REFUSE_OWNER);
                Staged[output_index] = 0u;
                invalidated++;
                continue;
            }
            child = AgxwTwinAtHardwareLocked(Adapter, pte.page_address);
            reason = child != NULL
                         ? AgxwTableChildAdmitLocked(
                               Adapter, Update->hProcess, Update->PageTableLevel, child, FALSE)
                         : AGXW_TABLE_REFUSE_OWNER;
            if (reason != AGXW_TABLE_ADMIT) {
                AgxwTableRefusalNoteLocked(Adapter, reason);
                Staged[output_index] = 0u;
                invalidated++;
                continue;
            }
            AgxwTableDoorNoteLocked(&Adapter->PagingDoorApertureFound, Adapter);
        }

        /* DriverProtection is the UMD's leaf-mapping metadata and VidMm
         * propagates it while constructing the intermediate tables for that
         * VA.  AGX non-leaf descriptors carry no leaf permissions or object
         * semantics, so validate the bits once at the request boundary and
         * deliberately encode the parent pointer with zero protection. */
        if (agxw_table_pte_from_dxgk(
                &pte, Update->PageTableLevel, 0u,
                &Staged[output_index]) != 0) {
            (VOID)InterlockedExchange(
                &Adapter->PagingFailureDetail, 190);
            return STATUS_INVALID_PARAMETER;
        }
    }
    *InvalidatedOut = invalidated;
    return STATUS_SUCCESS;
}

enum agxw_paging_update_detail {
    AGXW_UPDATE_DETAIL_NONE = 0,
    AGXW_UPDATE_DETAIL_HEADER = 1,
    AGXW_UPDATE_DETAIL_PROCESS = 2,
    AGXW_UPDATE_DETAIL_FLAGS = 3,
    AGXW_UPDATE_DETAIL_64K_LEVEL = 4,
    AGXW_UPDATE_DETAIL_PROTECTION = 5,
    AGXW_UPDATE_DETAIL_PARTIAL_CLEAR = 6,
    AGXW_UPDATE_DETAIL_INITIAL_PTE = 7,
    AGXW_UPDATE_DETAIL_SPAN = 8,
    AGXW_UPDATE_DETAIL_VA = 9,
    AGXW_UPDATE_DETAIL_ALLOCATION = 10,
    AGXW_UPDATE_DETAIL_ALLOCATION_RANGE = 11,
    AGXW_UPDATE_DETAIL_SHADOW = 12,
    AGXW_UPDATE_DETAIL_STAGING = 13,
    AGXW_UPDATE_DETAIL_CHILD_SHADOW = 14,
    AGXW_UPDATE_DETAIL_INITIAL_ENCODE = 15,
    AGXW_UPDATE_DETAIL_LEAF_64K = 16,
    AGXW_UPDATE_DETAIL_LEAF_4K = 17,
    AGXW_UPDATE_DETAIL_TABLE = 18,
    AGXW_UPDATE_DETAIL_PARTIAL_LIVE = 19,
    /* FAILURE-MODES-singlepage.md: a DriverProtection SINGLE_PAGE update the
     * KMD will not map (it is dropped in a client process). */
    AGXW_UPDATE_DETAIL_SP_USE64K = 20,         /* valid Use64KBPages entries */
    AGXW_UPDATE_DETAIL_SP_MIXED = 21,          /* valid and invalid entries */
    AGXW_UPDATE_DETAIL_SP_NOT_REPEATING = 22,  /* a 16 KiB group differs */
    AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS = 23, /* not one 16 KiB page */
    AGXW_UPDATE_DETAIL_SP_WRITABLE = 24,       /* not provably read-only */
    /* Boot 2 (C2 round 3, rule D): a client's one-entry InitialUpdate leaf
     * naming a page VidMm keeps a table in (dropped in a client process). Its
     * number is the rule-detail space's AGXW_RULE_D_DETAIL_TABLE_AS_DATA (41),
     * not the next update detail: 25 is AGXW_RULE_B_DETAIL_TABLE_ENTRY, and
     * both reach the process record and the drop journal (N-5). */
    AGXW_UPDATE_DETAIL_TABLE_AS_DATA = AGXW_RULE_D_DETAIL_TABLE_AS_DATA
};

/* Virtual paging context-resolution refusals. The low nibble carries the
 * agxw_set_root_system_context_class of the SystemContext that issued the
 * operation (0 unknown, 1 companion, 2 adapter-global), so a crash record names
 * the context shape instead of only the fact that resolution failed.
 *
 * These stay below 161 on purpose. AgxwUpdatePageTable preserves an already
 * recorded detail when it reads >= 161/181/191, so a stale virtual-paging code
 * in that range would silently suppress a later page-table refusal detail. */
#define AGXW_PAGING_DETAIL_VIRTUAL_FILL_NO_PROCESS 100
#define AGXW_PAGING_DETAIL_VIRTUAL_TRANSFER_NO_DEVICE 120

static NTSTATUS AgxwUpdateRefuse(
    PAGXW_ADAPTER Adapter, enum agxw_paging_update_detail Detail,
    NTSTATUS Status)
{
    (VOID)InterlockedExchange(
        &Adapter->PagingFailureDetail, (LONG)Detail);
    return Status;
}

static VOID AgxwCaptureUpdate(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN Refused)
{
    struct agxw_allocation_plan plan;
    struct agxw_dxgk_pte pte;
    uint64_t first_va = 0u;
    uint64_t allocation_offset = 0u;
    uint64_t allocation_size = 0u;
    uint64_t driver_protection = 0u;
    uint64_t first_pte_flags = 0u;
    uint64_t pte_address = 0u;
    UINT flags = 0u;

    /* The first rejected UPDATE_PAGE_TABLE is the actionable one.  VidMm can
     * issue more recovery paging after the public boundary returns BUSY; do
     * not let a later valid callback erase the exact failing shape/detail. */
    if (InterlockedCompareExchange(
            &Adapter->PagingPoisoned, 0, 0) != 0) {
        return;
    }
    /* A dropped update (never-fail client paging) latched the first-failure
     * record; only another refusal may replace it. */
    if (!Refused &&
        InterlockedCompareExchange(&Adapter->PagingFailureLatched, 0, 0) != 0) {
        return;
    }
    /* Roughly forty-five interlocked full-barrier stores follow, on every
     * UPDATE_PAGE_TABLE, and they are pure telemetry: the capture exists to
     * describe a REJECTED update, and a rejection latches PagingPoisoned above.
     * The driver's own contract is explicit that "level 0 means no telemetry
     * whatsoever, down to the individual InterlockedIncrement"; this site
     * predates that rule. Under a MakeResident burst it is thousands of
     * uncontended-but-serializing RMWs per second inside DeviceLock. */
    /* A refusal is always captured (boot 89: diagnostics off left the
     * refused shape all zero); it keeps the detail the refusal just set. */
    if (!Refused && !AgxwDiagnosticsCountersEnabled(Adapter))
        return;

    if (!Refused)
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail, AGXW_UPDATE_DETAIL_NONE);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateLevel, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateStartIndex, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateEntryCount, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateAllocationPresent, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateMode, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePtePageSize, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePteValid, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdatePteSegment, 0);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteNoExecute, 0);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteReadOnly, 0);
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFirstPteZero, 0);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteLargePage, 0);
    if (Update != NULL) {
        flags = AgxwUpdateFlagsValue(&Update->Flags);
        first_va = (uint64_t)Update->FirstPteVirtualAddress;
        allocation_offset = (uint64_t)Update->AllocationOffsetInBytes;
        driver_protection = Update->DriverProtection;
        if (Update->hAllocation != NULL &&
            AgxwGetAllocationPagingPlan(
                Adapter, Update->hAllocation, &plan)) {
            allocation_size = plan.allocation_size;
        }
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateLevel, (LONG)Update->PageTableLevel);
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateStartIndex, (LONG)Update->StartIndex);
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateEntryCount,
            (LONG)Update->NumPageTableEntries);
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateAllocationPresent,
            Update->hAllocation != NULL ? 1 : 0);
        (VOID)InterlockedExchange(
            &Adapter->PagingUpdateMode, (LONG)Update->UpdateMode);

        RtlZeroMemory(&pte, sizeof(pte));
        if (Update->pPageTableEntries != NULL) {
            first_pte_flags = Update->pPageTableEntries[0].Flags;
        }
        if (Update->pPageTableEntries != NULL &&
            AgxwDxgkPteConvert(&Update->pPageTableEntries[0], &pte)) {
            pte_address = pte.page_address;
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdatePtePageSize,
                (LONG)pte.page_table_page_size);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdatePteValid, (LONG)pte.valid);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdatePteSegment, (LONG)pte.segment);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdateFirstPteNoExecute,
                (LONG)pte.no_execute);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdateFirstPteReadOnly,
                (LONG)pte.read_only);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdateFirstPteZero, (LONG)pte.zero);
            (VOID)InterlockedExchange(
                &Adapter->PagingUpdateFirstPteLargePage,
                (LONG)pte.large_page);
        }
    }
    (VOID)InterlockedExchange(&Adapter->PagingUpdateFlags, (LONG)flags);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstVaLow, (LONG)(uint32_t)first_va);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstVaHigh, (LONG)(uint32_t)(first_va >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateAllocationOffsetLow,
        (LONG)(uint32_t)allocation_offset);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateAllocationOffsetHigh,
        (LONG)(uint32_t)(allocation_offset >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdatePteAddressLow, (LONG)(uint32_t)pte_address);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdatePteAddressHigh,
        (LONG)(uint32_t)(pte_address >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateDriverProtectionLow,
        (LONG)(uint32_t)driver_protection);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateDriverProtectionHigh,
        (LONG)(uint32_t)(driver_protection >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateEffectiveDriverProtectionLow,
        (LONG)(uint32_t)driver_protection);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateEffectiveDriverProtectionHigh,
        (LONG)(uint32_t)(driver_protection >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateProtectionCanonicalizationReason,
        AGXW_UPDATE_PROTECTION_CANONICAL_NONE);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteFlagsLow,
        (LONG)(uint32_t)first_pte_flags);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateFirstPteFlagsHigh,
        (LONG)(uint32_t)(first_pte_flags >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateAllocationSizeLow,
        (LONG)(uint32_t)allocation_size);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateAllocationSizeHigh,
        (LONG)(uint32_t)(allocation_size >> 32));
}

/* DeviceLock is held by BuildPagingBuffer. A non-fixed zero USC decision must
 * be based on a complete same-process inventory: any live/transitional slot
 * that cannot be traced through its VM to a valid KMD device makes the proof
 * incomplete and therefore preserves the raw USC bit. */
static VOID AgxwInspectProcessUscWindowsLocked(
    PAGXW_ADAPTER Adapter,
    HANDLE ProcessHandle,
    uint64_t UpdateBase,
    uint64_t UpdateSize,
    uint32_t *LiveWindowCount,
    BOOLEAN *InventoryComplete,
    BOOLEAN *OverlapsWindow)
{
    uint64_t update_end;
    uint32_t index;

    if (LiveWindowCount == NULL || InventoryComplete == NULL ||
        OverlapsWindow == NULL) {
        return;
    }
    *LiveWindowCount = 0u;
    *InventoryComplete = FALSE;
    *OverlapsWindow = FALSE;
    if (Adapter == NULL || ProcessHandle == NULL || UpdateSize == 0u ||
        (UpdateBase & AGXW_PAGE_MASK) != 0u ||
        (UpdateSize & AGXW_PAGE_MASK) != 0u ||
        UpdateBase > UINT64_MAX - UpdateSize) {
        return;
    }
    update_end = UpdateBase + UpdateSize;
    *InventoryComplete = TRUE;

    for (index = 0u; index < AGXW_MAX_CONTEXTS; index++) {
        const struct agxw_context_slot *slot =
            &Adapter->ContextTable.slots[index];
        PAGXW_DEVICE device;
        uint32_t vm_id;
        uint64_t usc_base;
        uint64_t usc_end;

        if (slot->state == AGXW_CONTEXT_SLOT_FREE)
            continue;
        if (slot->state != AGXW_CONTEXT_SLOT_LIVE) {
            *InventoryComplete = FALSE;
            continue;
        }
        if ((slot->description.private_flags &
             AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK) != 0u) {
            /* The VA-interlock context is deliberately queue-less: it is the
             * first same-process owner available while VidMm establishes the
             * user root and therefore is valid only in this exact shape. */
            if (slot->description.private_flags !=
                    AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK ||
                slot->backend_materialized != 0u ||
                slot->backend_cookie != 0u) {
                *InventoryComplete = FALSE;
                continue;
            }
        } else if (slot->backend_materialized == 0u ||
                   slot->backend_cookie == 0u) {
            *InventoryComplete = FALSE;
            continue;
        }

        vm_id = slot->description.vm_id;
        if (vm_id == 0u || vm_id >= AGXW_VM_CONTEXT_COUNT) {
            *InventoryComplete = FALSE;
            continue;
        }
        device = Adapter->UserDevices[vm_id];
        if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
            device->Adapter != Adapter || device->VmId != vm_id ||
            device->KmdProcess == NULL) {
            *InventoryComplete = FALSE;
            continue;
        }
        if (device->KmdProcess != ProcessHandle)
            continue;

        (*LiveWindowCount)++;
        usc_base = slot->description.usc_exec_base;
        if ((usc_base & AGXW_PAGE_MASK) != 0u ||
            !agxw_va_range_is_user(
                usc_base, AGXW_USC_EXEC_WINDOW_SIZE)) {
            *InventoryComplete = FALSE;
            continue;
        }
        usc_end = usc_base + AGXW_USC_EXEC_WINDOW_SIZE;
        if (UpdateBase < usc_end && usc_base < update_end)
            *OverlapsWindow = TRUE;
    }
}

static VOID AgxwCaptureEffectiveUpdateProtection(
    PAGXW_ADAPTER Adapter,
    uint64_t EffectiveDriverProtection,
    uint32_t CanonicalizationReason)
{
    /* Preserve the first poisoned callback exactly like AgxwCaptureUpdate. */
    if (InterlockedCompareExchange(
            &Adapter->PagingPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->PagingFailureLatched, 0, 0) != 0) {
        return;
    }
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateEffectiveDriverProtectionLow,
        (LONG)(uint32_t)EffectiveDriverProtection);
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateEffectiveDriverProtectionHigh,
        (LONG)(uint32_t)(EffectiveDriverProtection >> 32));
    (VOID)InterlockedExchange(
        &Adapter->PagingUpdateProtectionCanonicalizationReason,
        (LONG)CanonicalizationReason);
    if (CanonicalizationReason !=
        AGXW_UPDATE_PROTECTION_CANONICAL_NONE) {
        (VOID)InterlockedIncrement(
            &Adapter->PagingUpdateProtectionCanonicalizationCount);
    }
}

/* DeviceLock is held. Resolve the exact process object and decide whether
 * this UPDATE publishes, replays, or merely prepares a replacement root
 * before any table transaction becomes live.  A publish candidate remains
 * stable until commit because process destruction takes the same lock. */
static BOOLEAN AgxwPageTableRootPreflightLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle,
    uint64_t RootPhysicalAddress, UINT RootEntries,
    BOOLEAN InitialUpdate,
    PAGXW_PROCESS *PublishProcess)
{
    PAGXW_PROCESS process;
    UINT expected_entries = agxw_page_table_entry_count(2u);
    int action;

    if (PublishProcess == NULL)
        return FALSE;
    *PublishProcess = NULL;

    for (process = Adapter->ProcessList; process != NULL;
         process = process->Next) {
        if ((HANDLE)process == ProcessHandle)
            break;
    }
    if (process == NULL || process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != Adapter || process->NumPasid != 1u)
        return FALSE;

    action = agxw_page_table_root_update_action(
        process->RootPhysicalAddress, process->RootEntries,
        RootPhysicalAddress, RootEntries, expected_entries,
        InitialUpdate ? 1u : 0u);
    if (action == AGXW_ROOT_UPDATE_REFUSE)
        return FALSE;
    if (action == AGXW_ROOT_UPDATE_PUBLISH)
        *PublishProcess = process;
    return TRUE;
}

/* Preflight already retained this exact object under DeviceLock. Publish is
 * assignment-only and therefore cannot strand a committed table update. */
static VOID AgxwPageTableRootCommitLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PROCESS Process,
    uint64_t RootPhysicalAddress, UINT RootEntries)
{
    uint32_t matching_vms = 0u;
    uint32_t index;

    (VOID)InterlockedExchange(
        &Adapter->RootPublishNewRootLow,
        (LONG)(uint32_t)RootPhysicalAddress);
    (VOID)InterlockedExchange(
        &Adapter->RootPublishNewRootHigh,
        (LONG)(uint32_t)(RootPhysicalAddress >> 32));
    (VOID)InterlockedExchange(
        &Adapter->RootPublishOldRootLow,
        (LONG)(uint32_t)Process->RootPhysicalAddress);
    (VOID)InterlockedExchange(
        &Adapter->RootPublishOldRootHigh,
        (LONG)(uint32_t)(Process->RootPhysicalAddress >> 32));
    (VOID)InterlockedExchange(
        &Adapter->RootPublishDeviceReferences,
        (LONG)Process->DeviceReferences);
    for (index = 0u; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
        const struct agxw_vm_slot *slot = &Adapter->VmTable.slots[index];

        if (slot->state != AGXW_VM_SLOT_FREE &&
            slot->description.process_cookie ==
                (uint64_t)(ULONG_PTR)Process)
            matching_vms++;
    }
    (VOID)InterlockedExchange(
        &Adapter->RootPublishMatchingVmCount, (LONG)matching_vms);
    Process->RootPhysicalAddress = RootPhysicalAddress;
    Process->RootEntries = RootEntries;
    (VOID)InterlockedExchange(&Adapter->RootPublishFailureReason, 0);
}

/* FAILURE-MODES-singlepage.md A: CONTRACT.md SS3.5/SS4.7 SINGLE_PAGE on a
 * level-0 update that names an allocation. Honeykrisp binds its 64 KiB zero
 * BO over 32 MiB this way (hk_descriptor_table.c:136); VidMm splits it per
 * leaf and sends each piece with the allocation's PFNs. The linear
 * allocation-range test cannot describe that, and the per-page allocation
 * leaf transaction (offset + i * 16 KiB) would run past the BO, so neither is
 * used: the source entries are validated as one repeated 16 KiB page and the
 * one read-only AGX PTE the core proves goes into every output entry. No
 * shadow is ever created here. DeviceLock held. */
typedef struct _AGXW_SINGLE_PAGE_APPLY {
    uint64_t Pte;
    uint64_t FirstPhysical;
    uint32_t Verdict; /* enum agxw_g17_single_page_verdict */
} AGXW_SINGLE_PAGE_APPLY;

static NTSTATUS AgxwPrepareSinglePageLeafEntries(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN Use64K,
    BOOLEAN Repeat,
    uint64_t DriverProtection,
    uint64_t *Staged,
    uint32_t OutputCount,
    AGXW_SINGLE_PAGE_APPLY *Apply,
    PAGXW_ALLOCATION_LEAF_TRANSACTION *TransactionOut)
{
    struct agxw_dxgk_pte *groups = Adapter->PagingLeafSourceGroups;
    uint32_t output_index;
    uint32_t group_index;
    uint32_t verdict = 0u;
    uint64_t pte = 0u;
    int result;

    RtlZeroMemory(Apply, sizeof(*Apply));
    if (TransactionOut != NULL)
        *TransactionOut = NULL;
    if (OutputCount == 0u || OutputCount > AGXW_PAGING_MAX_STAGED_ENTRIES)
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_STAGING, STATUS_INVALID_PARAMETER);
    if (Use64K) {
        /* A 64 KiB entry repeated repeats 64 KiB, not the 16 KiB page the
         * UMD asked for (FAILURE-MODES U1). Only an all-invalid update, the
         * unmap or eviction of a fill, is representable. */
        uint32_t input_count = OutputCount / AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
        uint32_t input_index;

        for (input_index = 0u; input_index < input_count; input_index++) {
            struct agxw_dxgk_pte entry;

            if (!AgxwDxgkPteConvert(
                    &Update->pPageTableEntries[Repeat ? 0u : input_index],
                    &entry))
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_LEAF_64K, STATUS_DATA_ERROR);
            if (entry.valid)
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_SP_USE64K,
                    STATUS_NOT_SUPPORTED);
            if (entry.zero || entry.large_page ||
                entry.physical_adapter_index != 0u)
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS,
                    STATUS_INVALID_PARAMETER);
        }
        RtlZeroMemory(Staged, (SIZE_T)OutputCount * sizeof(Staged[0]));
        Apply->Verdict = AGXW_G17_SINGLE_PAGE_INVALID;
        return STATUS_SUCCESS;
    }
    for (output_index = 0u; output_index < OutputCount; output_index++) {
        for (group_index = 0u; group_index < AGXW_PTE_GROUP_COALESCE_4K;
             group_index++) {
            struct agxw_dxgk_pte *entry =
                &groups[output_index * AGXW_PTE_GROUP_COALESCE_4K +
                        group_index];
            uint32_t source_index =
                Repeat ? 0u
                       : output_index * AGXW_PTE_GROUP_COALESCE_4K +
                             group_index;

            if (!AgxwDxgkPteConvert(
                    &Update->pPageTableEntries[source_index], entry))
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_LEAF_4K, STATUS_DATA_ERROR);
            if (!AgxwNormalizeDxgkPteLocked(
                    Adapter, entry, (SIZE_T)AGXW_WDDM_PAGE_SIZE,
                    AGXW_RESOLVE_LEAF, Update->hProcess))
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_LEAF_4K,
                    STATUS_CONFLICTING_ADDRESSES);
        }
    }
    result = agxw_single_page_leaf_encode(
        groups, OutputCount, DriverProtection, &pte, &verdict);
    switch (result) {
    case AGXW_SINGLE_PAGE_OK:
        break;
    case AGXW_SINGLE_PAGE_ERR_MIXED:
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SP_MIXED, STATUS_INVALID_PARAMETER);
    case AGXW_SINGLE_PAGE_ERR_NOT_REPEATING:
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SP_NOT_REPEATING,
            STATUS_INVALID_PARAMETER);
    case AGXW_SINGLE_PAGE_ERR_NOT_CONTIGUOUS:
        if (groups[0].valid && AgxwUsesAgx3Backend(Adapter) &&
            Update->hAllocation != NULL && TransactionOut != NULL) {
            uint64_t shadow_pte = 0u;
            uint64_t shadow_pa = 0u;
            struct ntasi_agx_uat_prot got, read_only;
            NTSTATUS shadow_status;

            /* Pure 1-segment UMA RAM fragmentation can back a 64 KiB single-page
             * read-only allocation (e.g. Vulkan sparse zero page) with non-contiguous
             * or non-16 KiB-aligned 4 KiB pages. Materialize one allocation-owned
             * 16 KiB UMA shadow slab via the standard leaf transaction and verify
             * the resulting PTE is strictly read-only before broadcasting it. */
            shadow_status = AgxwPrepareAllocationLeafTransactionLocked(
                Adapter, Update->hAllocation, 0u,
                groups, 1u, DriverProtection, &shadow_pte, TransactionOut);
            if (NT_SUCCESS(shadow_status) && shadow_pte != 0u &&
                ntasi_agx_uat_pte_decode(&ntasi_agx_uat_params_g13g14,
                                         shadow_pte, &shadow_pa, &got) ==
                    NTASI_AGX_UAT_OK &&
                ntasi_agx_uat_user_protection(true, false, &read_only) ==
                    NTASI_AGX_UAT_OK &&
                got.os == read_only.os && got.ap == read_only.ap &&
                got.uxn == read_only.uxn && got.pxn == read_only.pxn &&
                got.attridx == read_only.attridx && got.sh == read_only.sh &&
                got.ng == read_only.ng) {
                pte = shadow_pte;
                verdict = OutputCount >= 2u ? AGXW_G17_SINGLE_PAGE_REPEATED
                                            : AGXW_G17_SINGLE_PAGE_ONE_GROUP;
                for (output_index = 0u; output_index < OutputCount; output_index++)
                    Staged[output_index] = pte;
                Apply->Pte = pte;
                Apply->FirstPhysical = shadow_pa;
                Apply->Verdict = verdict;
                return STATUS_SUCCESS;
            }
            if (*TransactionOut != NULL) {
                AgxwAbortAllocationLeafTransactionLocked(*TransactionOut);
                *TransactionOut = NULL;
            }
        }
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS,
            STATUS_DATATYPE_MISALIGNMENT);
    case AGXW_SINGLE_PAGE_ERR_WRITABLE:
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SP_WRITABLE, STATUS_INVALID_PARAMETER);
    default:
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_STAGING, STATUS_INVALID_PARAMETER);
    }
    for (output_index = 0u; output_index < OutputCount; output_index++)
        Staged[output_index] = pte;
    Apply->Pte = pte;
    Apply->FirstPhysical = groups[0].valid ? groups[0].page_address : 0u;
    Apply->Verdict = verdict;
    return STATUS_SUCCESS;
}

/* Telemetry (0.19.17.0): cumulative 16 KiB groups this path encoded, split
 * by whether they map the source pages directly or through a shadow, and by
 * the allocation's CPU cache class as the direct-binding registry resolves it
 * (AgxwGetAllocationBindingIdentityLocked: AGXW_ALLOCATION.Plan.cached).
 * Allocationless updates have no class. The first shadowed group is recorded
 * once and persisted urgently. DeviceLock held. */
static VOID AgxwNoteEncodedGroupsLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    uint32_t Direct, uint32_t Shadowed, uint32_t FirstShadowIndex)
{
    enum agxw_direct_cache_class cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
    uintptr_t cookie = 0u;
    uint64_t generation = 0u;
    LONG total;

    if (Update->hAllocation == NULL ||
        !AgxwGetAllocationBindingIdentityLocked(
            Adapter, Update->hAllocation, &cookie, &generation,
            &cache_class)) {
        (VOID)InterlockedExchangeAdd(
            &Adapter->PagingGroupsUnknownClass, (LONG)(Direct + Shadowed));
    } else if (cache_class == AGXW_DIRECT_CACHE_WRITEBACK) {
        (VOID)InterlockedExchangeAdd(&Adapter->PagingGroupsDirectWb, (LONG)Direct);
        (VOID)InterlockedExchangeAdd(&Adapter->PagingGroupsShadowWb, (LONG)Shadowed);
    } else {
        (VOID)InterlockedExchangeAdd(&Adapter->PagingGroupsDirectWc, (LONG)Direct);
        (VOID)InterlockedExchangeAdd(&Adapter->PagingGroupsShadowWc, (LONG)Shadowed);
    }
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_GROUPS);
    if (Shadowed == 0u)
        return;
    total = InterlockedExchangeAdd(&Adapter->PagingShadowGroups, (LONG)Shadowed) +
            (LONG)Shadowed;
    if (InterlockedCompareExchange(&Adapter->PagingShadowFirstRecorded, 1, 0) == 0) {
        uint64_t va = ((uint64_t)Update->FirstPteVirtualAddress &
                       ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u)) +
                      (uint64_t)(FirstShadowIndex == UINT32_MAX ? 0u : FirstShadowIndex) *
                          NTASI_AGX_UAT_PAGE_SIZE;

        Adapter->PagingShadowFirstVa = (LONG64)va;
        /* K1: identities, never the handles. */
        Adapter->PagingShadowFirstAllocationGeneration = (LONG64)generation;
        Adapter->PagingShadowFirstProcessOrdinal =
            (LONG64)AgxwProcessOrdinalLocked(Adapter, Update->hProcess);
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_SHADOW);
        (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    } else if (total <= 64 || (total & (total - 1)) == 0) {
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_SHADOW);
    }
}

/* After commit, DeviceLock held: the journal line and the persisted summary
 * the next hardware boot reads to confirm VidMm's inferred repeat encoding
 * (FAILURE-MODES E1). */
static VOID AgxwNoteSinglePageApplyLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    UINT Flags, uint64_t LogicalPageSize,
    const AGXW_SINGLE_PAGE_APPLY *Apply)
{
    struct agxw_allocation_plan plan;
    uint64_t allocation_size = 0u;
    uint64_t back = (uint64_t)Update->StartIndex * LogicalPageSize;
    uint64_t first_va = (uint64_t)Update->FirstPteVirtualAddress;
    uint64_t leaf_base = back <= first_va ? first_va - back : 0u;
    uint64_t end_va;
    LONG applies;

    if (AgxwGetAllocationPagingPlan(Adapter, Update->hAllocation, &plan))
        allocation_size = plan.allocation_size;
    AgxwG17RenderJournal(
        Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_SINGLE_PAGE,
        (LONG)(allocation_size > 0xffffffffu ? 0xffffffffu
                                             : (uint32_t)allocation_size),
        agxw_g17_ddi_single_page_where(
            Update->StartIndex, Update->NumPageTableEntries, Apply->Verdict,
            Flags),
        agxw_g17_ddi_single_page_detail(
            Apply->FirstPhysical, leaf_base,
            (uint64_t)Update->AllocationOffsetInBytes));
    if (Apply->Verdict == AGXW_G17_SINGLE_PAGE_INVALID) {
        (VOID)InterlockedIncrement(&Adapter->PagingSinglePageInvalidApplies);
        (VOID)InterlockedOr(&Adapter->PagingSinglePageVerdict, 0x4);
        return;
    }
    applies = InterlockedIncrement(&Adapter->PagingSinglePageApplies);
    (VOID)InterlockedExchangeAdd(
        &Adapter->PagingSinglePageEntries,
        (LONG)((uint64_t)Update->NumPageTableEntries *
               (LogicalPageSize / AGXW_WDDM_PAGE_SIZE)));
    (VOID)InterlockedOr(
        &Adapter->PagingSinglePageVerdict,
        Apply->Verdict == AGXW_G17_SINGLE_PAGE_REPEATED ? 0x1 : 0x2);
    end_va = first_va +
             (uint64_t)Update->NumPageTableEntries * LogicalPageSize;
    if (applies == 1) {
        Adapter->PagingSinglePageFirstStart = (LONG)Update->StartIndex;
        Adapter->PagingSinglePageFirstCount =
            (LONG)Update->NumPageTableEntries;
        Adapter->PagingSinglePageFirstPfn =
            (LONG64)(Apply->FirstPhysical >> 12);
        Adapter->PagingSinglePageLowVa = (LONG64)first_va;
        Adapter->PagingSinglePageHighVa = (LONG64)end_va;
    } else {
        if (first_va < (uint64_t)Adapter->PagingSinglePageLowVa)
            Adapter->PagingSinglePageLowVa = (LONG64)first_va;
        if (end_va > (uint64_t)Adapter->PagingSinglePageHighVa)
            Adapter->PagingSinglePageHighVa = (LONG64)end_va;
    }
    /* Persisted after DeviceLock (E2): every one of the first 64, then at
     * powers of two; the first four are flushed to the hive. */
    if (applies <= 64 || (applies & (applies - 1)) == 0) {
        (VOID)InterlockedOr(
            &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_SINGLE_PAGE);
        if (applies <= 4)
            (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    }
}

/* Rule B, DeviceLock held, after the commit: Count entries of this directory
 * update were written invalid because their table page had no twin
 * (AgxwPrepareTableEntries); Windows got success. The process's VA space now
 * has a hole VidMm does not know about, so it is marked like a dropped update
 * (its devices' submits are refused from here on, FAILURE-MODES-singlepage.md
 * D4), counted with the drops and journalled. */
static VOID AgxwNoteTableEntriesInvalidatedLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update, UINT Flags,
    uint32_t Count)
{
    uint64_t va = (uint64_t)Update->FirstPteVirtualAddress;
    LONG process_count;
    LONG adapter_count;

    process_count = AgxwProcessNoteDroppedUpdateLocked(
        Adapter, Update->hProcess, va, AGXW_RULE_B_DETAIL_TABLE_ENTRY,
        (ULONG)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel,
        Flags);
    adapter_count = InterlockedIncrement(&Adapter->PagingDroppedUpdates);
    (VOID)InterlockedOr(
        &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
    if (adapter_count <= 16 || (adapter_count & (adapter_count - 1)) == 0)
        (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    AgxwG17RenderNoteDroppedLocked(
        Adapter, Update->hProcess,
        agxw_g17_ddi_drop_where(
            (uint32_t)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel,
            Flags, AGXW_RULE_B_DETAIL_TABLE_ENTRY, (uint32_t)process_count),
        STATUS_SUCCESS,
        agxw_g17_ddi_drop_detail(
            va, Count, 0u, Update->hAllocation != NULL, 0, 0),
        adapter_count);
}

/* Part 5 (C68): a valid leaf entry names a live twin's 16 KiB page (the
 * paging process's mapping of one of its page tables). DeviceLock held. */
static BOOLEAN AgxwEntryNamesLiveTwinLocked(PAGXW_ADAPTER Adapter, uint64_t Entry)
{
    const uint64_t frame = AgxwUatEntryFrame(Entry);
    ULONG index;

    if ((Entry & NTASI_AGX_UAT_PTE_VALID) == 0u || Adapter->PageTableShadows == NULL)
        return FALSE;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        const PAGXW_PAGE_TABLE_SHADOW shadow = &Adapter->PageTableShadows[index];

        if (shadow->InUse && shadow->HardwarePhysicalAddress.QuadPart > 0 &&
            ((uint64_t)shadow->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS) == frame)
            return TRUE;
    }
    return FALSE;
}

/* Part 6 (C70; the coordinator's ruling on c13j). Shadow was just built
 * from VidMm's page (A13) for the UPDATE: VidMm moved a table there. Every
 * entry a COPY wrote in the table it moved is written invalid here, before
 * anything can reach the new twin: VidMm's page never received the copy, and
 * after the move neither VidMm's older value nor our copied one is known to
 * be current; a fault is the safe direction. For a leaf the moved table is a
 * marked twin of the same process whose marks were written at the VA this
 * UPDATE's own arguments name (FirstPteVirtualAddress less StartIndex); that
 * twin's marks are then spent, at the commit (C72: an abort leaves them).
 * A directory or root has no such VA in its
 * UPDATE, so every marked twin of that process and level counts. The entries
 * are added to the build's own count, so the commit writes them invalid in
 * VidMm's new page too and marks the process (AgxwPageTableRebuildNoteLocked).
 * Counted and journalled. DeviceLock held. */
static VOID AgxwCopyMarksApplyToRebuildLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    PAGXW_PAGE_TABLE_SHADOW Shadow,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update, uint64_t LogicalPageSize)
{
    PAGXW_PAGE_TABLE_TRANSACTION_SHADOW plan = NULL;
    volatile LONG64 *twin;
    const volatile LONG64 *vidmm = (const volatile LONG64 *)Update->PageTableAddress.CpuVirtual;
    uint64_t base = UINT64_MAX;
    ULONG invalidated = 0u;
    /* Boot 2 (item 1): copied entries the build itself already wrote
     * invalid (VidMm's page holds a valid entry there that the authority,
     * holding the copy, does not): still a copied index the rebuild wrote
     * invalid, so counted here too, and not twice in the build's count. */
    ULONG already = 0u;
    ULONG index;

    if (InterlockedCompareExchange(&Adapter->PagingCopyMarkedTwins, 0, 0) == 0 ||
        Shadow == NULL || Shadow->HardwareCpuAddress == NULL)
        return;
    for (index = 0u; index < Transaction->ShadowCount; index++) {
        if (Transaction->Shadow[index].Shadow == Shadow && Transaction->Shadow[index].NewShadow &&
            Transaction->Shadow[index].Rebuilt)
            plan = &Transaction->Shadow[index];
    }
    if (plan == NULL)
        return;
    if (Update->PageTableLevel == 0u &&
        (uint64_t)Update->StartIndex * LogicalPageSize <= (uint64_t)Update->FirstPteVirtualAddress)
        base = (uint64_t)Update->FirstPteVirtualAddress -
               (uint64_t)Update->StartIndex * LogicalPageSize;
    twin = (volatile LONG64 *)Shadow->HardwareCpuAddress;
    for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW marked = &Adapter->PageTableShadows[index];
        BOOLEAN exact;
        ULONG word;

        if (!marked->InUse || marked == Shadow || marked->CopyMarkCount == 0u ||
            marked->OwnerProcess != Update->hProcess ||
            marked->TableLevel != (UCHAR)Update->PageTableLevel)
            continue;
        exact = Update->PageTableLevel == 0u && base != UINT64_MAX &&
                marked->CopyMarkBaseVa == base;
        if (Update->PageTableLevel == 0u && !exact && marked->CopyMarkBaseVa != UINT64_MAX)
            continue;
        for (word = 0u; word < RTL_NUMBER_OF(marked->CopyMarks); word++) {
            uint64_t bits = marked->CopyMarks[word];
            ULONG bit;

            for (bit = 0u; bits != 0u && bit < 64u; bit++) {
                if ((bits & (UINT64_C(1) << bit)) == 0u)
                    continue;
                bits &= ~(UINT64_C(1) << bit);
                if (twin[word * 64u + bit] != 0) {
                    twin[word * 64u + bit] = 0;
                    invalidated++;
                } else if (vidmm != NULL &&
                           ((uint64_t)vidmm[word * 64u + bit] & NTASI_AGX_UAT_PTE_VALID) != 0u) {
                    already++;
                }
            }
        }
        /* C72: spent only when the transaction commits. */
        if (invalidated != 0u && AgxwNeedsUatTableClean(Adapter))
            AgxwCleanDcachePoc(Shadow->HardwareCpuAddress, (SIZE_T)AGXW_PAGE_SIZE);
        if (exact && Transaction->CopySpentCount < RTL_NUMBER_OF(Transaction->CopySpent))
            Transaction->CopySpent[Transaction->CopySpentCount++] = marked;
    }
    if (invalidated == 0u && already == 0u)
        return;
    plan->RebuildInvalidated += invalidated;
    Transaction->CopyInvalidated += invalidated + already;
    Transaction->CopyLevel = Update->PageTableLevel;
    Transaction->CopyVa = (uint64_t)Update->FirstPteVirtualAddress;
}

static NTSTATUS AgxwUpdatePageTable(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update)
{
    struct agxw_allocation_plan plan;
    struct agxw_dxgk_pte initial_table_pte;
    struct agxw_dxgk_pte repeated_pte;
    struct agxw_dxgk_pte repeated_group[AGXW_PTE_GROUP_COALESCE_4K];
    PAGXW_ALLOCATION_LEAF_TRANSACTION leaf_transaction = NULL;
    PAGXW_PAGE_TABLE_TRANSACTION table_transaction = NULL;
    PAGXW_PAGE_TABLE_SHADOW table_shadow;
    PAGXW_PROCESS root_process = NULL;
    volatile LONG64 *canonical_destination;
    volatile LONG64 *hardware_destination;
    uint64_t *staged = Adapter->PagingStaging;
    uint32_t destination_index;
    uint32_t group_size;
    uint32_t output_count;
    UINT flags;
    uint64_t logical_page_size = AGXW_WDDM_PAGE_SIZE;
    uint64_t base_va = 0u;
    BOOLEAN base_known = FALSE;
    ULONG changed_valid = 0u;
    ULONG new_valid = 0u;
    uint64_t effective_driver_protection = 0u;
    BOOLEAN has_plan = FALSE;
    BOOLEAN allow_allocationless_dma = FALSE;
    BOOLEAN use_paging_dma_twin = FALSE;
    uint64_t paging_dma_twin_address = 0u;
    BOOLEAN partial_initial_clear = FALSE;
    BOOLEAN g17_partial_leaf = FALSE;
    uint32_t g17_partial_valid = 0u;
    BOOLEAN initial_table_leaf = FALSE;
    BOOLEAN entries_prepared = FALSE;
    BOOLEAN repeat;
    BOOLEAN use64k;
    NTSTATUS status;
    LONG zero_copy_64k_delta = 0;
    LONG zero_copy_4k_delta = 0;
    LONG local_direct_delta = 0;
    LONG local_unexpected_delta = 0;
    LONG local_mixed_delta = 0;
    uint32_t protection_reason =
        AGXW_UPDATE_PROTECTION_CANONICAL_NONE;
    uint32_t index;
    uint32_t g17_skip_first = 0u;
    uint32_t g17_skip_count = 0u;
    uint32_t g17_skip_valid = 0u;
    BOOLEAN single_page = FALSE;
    AGXW_SINGLE_PAGE_APPLY single_page_apply;
    uint32_t encoded_direct = 0u;
    uint32_t encoded_shadowed = 0u;
    uint32_t first_shadow_index = UINT32_MAX;
    uint32_t table_invalidated = 0u;
    BOOLEAN clear_canonical = FALSE;
    BOOLEAN mirror_rebuild = FALSE;
    BOOLEAN new_leaf = FALSE;
    UCHAR leaf_initial_unit = 0u;

    RtlZeroMemory(&single_page_apply, sizeof(single_page_apply));
    AgxwCaptureUpdate(Adapter, Update, FALSE);
    /* Details describe this call only: the drop decision (never-fail client
     * paging) and the >= 161/181/191 hand-offs below must never read a
     * detail left by an earlier callback. */
    (VOID)InterlockedExchange(
        &Adapter->PagingFailureDetail, AGXW_UPDATE_DETAIL_NONE);

    if (Update == NULL || Update->PageTableAddress.CpuVirtual == NULL ||
        Update->pPageTableEntries == NULL ||
        (((ULONG_PTR)Update->PageTableAddress.CpuVirtual) &
         (sizeof(uint64_t) - 1u)) != 0u ||
        Update->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL ||
        Update->Reserved0 != 0u || Update->pPageTableEntries64KB != NULL) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_HEADER, STATUS_INVALID_PARAMETER);
    }
    if (Update->hProcess != NULL &&
        !AgxwProcessHandleValid(Adapter, Update->hProcess)) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_PROCESS, STATUS_INVALID_HANDLE);
    }

    flags = AgxwUpdateFlagsValue(&Update->Flags);
    /* Repeat, InitialUpdate, NotifyEviction and Use64KBPages are the complete
     * WDDM 2.0 flag set. DualPteSupported=0 means the 64 KiB entries remain in
     * pPageTableEntries; pPageTableEntries64KB stays NULL. */
    if ((flags & ~0xfu) != 0u) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_FLAGS, STATUS_NOT_SUPPORTED);
    }
    repeat = (flags & 0x1u) != 0u ? TRUE : FALSE;
    use64k = (flags & 0x8u) != 0u ? TRUE : FALSE;
    /* The privileged DMA-pool allocation is created by VidMm, not by the
     * miniport, so its first GPU mapping has no hAllocation. Keep this
     * exception initial/non-repeated and require leaf preparation to prove
     * every source page against one live allocationless aperture MAP. */
    allow_allocationless_dma =
        Update->hAllocation == NULL && !repeat &&
        (flags == 0x2u || flags == 0xau) &&
        Update->AllocationOffsetInBytes == 0u;
    use_paging_dma_twin = AgxwPagingDmaTwinUpdateValidLocked(
        Adapter, Update, flags, repeat, &paging_dma_twin_address);
    if (use64k) {
        if (Update->PageTableLevel != 0u) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_64K_LEVEL,
                STATUS_INVALID_PARAMETER);
        }
        logical_page_size = AGXW_WDDM_LARGE_PAGE_SIZE;
    }
    group_size = Update->PageTableLevel == 0u
                     ? AGXW_PTE_GROUP_COALESCE_4K
                     : AGXW_PTE_GROUP_NATIVE_16K;
    /* DriverProtection is leaf metadata. VidMm propagates the client's
     * bits into the directory updates it makes for that VA, and directory
     * entries are encoded with zero protection (AgxwPrepareTableEntries), so
     * the bits are validated only where they are used: level 0. A client's
     * unknown bit must not fail a level-1/2 write (FAILURE-MODES D15). */
    if (Update->PageTableLevel == 0u &&
        (Update->DriverProtection & ~(uint64_t)AGXW_VAPROT_ALL) != 0u) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_PROTECTION,
            STATUS_INVALID_PARAMETER);
    }
    single_page = Update->PageTableLevel == 0u &&
                  Update->hAllocation != NULL &&
                  (Update->DriverProtection & AGXW_VAPROT_SINGLE_PAGE) != 0u;

    /* VidMm's paging-process initialization on Windows 11 clears logical leaf
     * indices 1..8191 with one repeated zero PTE. The AGX leaf has 2048
     * physical 16 KiB entries, so this first-time invalid clear must round out
     * to groups 0..2047. Never grant that rounding to a valid PTE or a live
     * update: doing so could unmap or replace neighbouring 4 KiB state. */
    if (!use64k && Update->PageTableLevel == 0u &&
        group_size == AGXW_PTE_GROUP_COALESCE_4K && repeat &&
        (flags & 0x2u) != 0u &&
        ((Update->StartIndex % group_size) != 0u ||
         (Update->NumPageTableEntries % group_size) != 0u)) {
        uint32_t group_index;
        uint64_t encoded = UINT64_MAX;

        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[0], &repeated_pte) ||
            repeated_pte.valid) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_PARTIAL_CLEAR,
                STATUS_INVALID_PARAMETER);
        }
        for (group_index = 0u;
             group_index < AGXW_PTE_GROUP_COALESCE_4K;
             group_index++) {
            repeated_group[group_index] = repeated_pte;
        }
        if (agxw_pte_group_coalesce(
                repeated_group, AGXW_PTE_GROUP_COALESCE_4K,
                Update->DriverProtection, &encoded) != 0 || encoded != 0u) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_PARTIAL_CLEAR,
                STATUS_INVALID_PARAMETER);
        }
        partial_initial_clear = TRUE;
    }

    /* The next paging-process callback maps one VidMm-owned page-table
     * allocation through a logical leaf PTE. It has no KMD allocation handle,
     * and its wire PA is only the canonical first 4 KiB PFN. Admit only the
     * exact captured InitialUpdate shape; the existing hardware-table shadow
     * lookup below must prove and substitute its contiguous 16 KiB AGX twin. */
    RtlZeroMemory(&initial_table_pte, sizeof(initial_table_pte));
    /* Boot 2 (C2 round 3, rule D): the shape is special for the paging
     * process only, whose tree the GPU never walks. For a client it is an
     * ordinary update, never one that maps a table twin as data; one that
     * names a page VidMm keeps a table in (a live twin's canonical page) is
     * refused by the R0 drop. A client's paging DMA twin (its own contiguous
     * allocation) and the pages of one allocationless aperture MAP (the DMA
     * pool's, which hold no table) are never a twin's canonical page, so
     * they keep today's leaf rules below. */
    if (!use64k && Update->PageTableLevel == 0u &&
        Update->hAllocation == NULL && Update->hProcess != NULL &&
        Update->NumPageTableEntries == 1u && flags == 0x2u) {
        struct agxw_dxgk_pte shape_pte;
        BOOLEAN is_aperture;

        if (AgxwDxgkPteConvert(&Update->pPageTableEntries[0], &shape_pte) && shape_pte.valid) {
            is_aperture = shape_pte.segment != 0u;
            if (AgxwNormalizeDxgkPteLocked(Adapter, &shape_pte, (SIZE_T)AGXW_WDDM_PAGE_SIZE,
                                           AGXW_RESOLVE_LEAF, Update->hProcess) &&
                (is_aperture
                     ? AgxwPageIsActiveTableTwinCanonicalLocked(Adapter, shape_pte.page_address)
                     : AgxwPageIsTwinCanonicalLocked(Adapter, shape_pte.page_address)))
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_TABLE_AS_DATA, STATUS_INVALID_PARAMETER);
        }
    }
    if (!use64k && Update->PageTableLevel == 0u &&
        Update->hAllocation == NULL && Update->hProcess == NULL &&
        Update->NumPageTableEntries == 1u && flags == 0x2u) {
        if (!AgxwDxgkPteConvert(
                &Update->pPageTableEntries[0], &initial_table_pte)) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_INITIAL_PTE,
                STATUS_INVALID_PARAMETER);
        }
        if (agxw_initial_table_leaf_span(
                Update->PageTableLevel, Update->StartIndex,
                Update->NumPageTableEntries, 1u, repeat ? 1u : 0u, 1u,
                initial_table_pte.valid, &destination_index,
                &output_count) == 0) {
            if (Update->DriverProtection != 0u ||
                initial_table_pte.zero != 0u ||
                initial_table_pte.large_page != 0u ||
                initial_table_pte.physical_adapter_index != 0u ||
                initial_table_pte.page_table_page_size != 0u) {
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_INITIAL_PTE,
                    STATUS_INVALID_PARAMETER);
            }
            /* Part 8 (U1; the coordinator: "segment 1 is our normal
             * segment, so `segment != 0` is a wrong check, not a refusal
             * to convert. Accept what AgxwNormalizeDxgkPteLocked accepts").
             * The table page named by aperture offset is normalized to its
             * canonical page, as every other PTE is (a segment-0 PTE is
             * unchanged); only a PTE the normalization cannot resolve is
             * refused, and that refusal takes the one exit. */
            if (!AgxwNormalizeDxgkPteLocked(
                    Adapter, &initial_table_pte, (SIZE_T)AGXW_PAGE_SIZE,
                    AGXW_RESOLVE_LEAF, Update->hProcess)) {
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_INITIAL_PTE,
                    STATUS_INVALID_PARAMETER);
            }
            initial_table_leaf = TRUE;
        }
    }
    /* G17 render: a 4 KiB leaf update that is not whole 16 KiB groups
     * (VidMm's own 4 KiB mappings; boot 89 refused one as SPAN and VidMm
     * bugchecked 0x10E/0xB, because BuildPagingBuffer may not fail) cannot
     * be represented on the 16 KiB AGX leaf without granting the neighbouring
     * 4 KiB pages. Invalidate every group it touches instead: the AGX side
     * never gets more access than VidMm asked for, and a GPU access to those
     * pages faults (G17 fault = adapter lost) rather than crashing Windows.
     * Only allocationless (VidMm-internal) updates take this path, so no KMD
     * allocation's leaf bookkeeping is bypassed; client allocations are
     * 64 KiB-aligned and 64 KiB-sized (CreateAllocation) and keep the
     * ordinary refusal. Before the commit every touched group must already be
     * invalid in the AGX twin (PARTIAL_LIVE otherwise), so a live neighbouring
     * mapping is never zeroed. */
    if ((AgxwUsesAgx3Backend(Adapter) ||
         AgxwHardwareProfile(Adapter)->id == AGXW_PROFILE_T6000_G13) &&
        !initial_table_leaf && !use64k &&
        !partial_initial_clear && Update->PageTableLevel == 0u &&
        Update->hAllocation == NULL &&
        ((Update->StartIndex % group_size) != 0u ||
         (Update->NumPageTableEntries % group_size) != 0u)) {
        struct agxw_dxgk_pte partial_pte;
        uint32_t partial_index;

        g17_partial_leaf = TRUE;
        for (partial_index = 0u;
             partial_index < Update->NumPageTableEntries;
             partial_index++) {
            RtlZeroMemory(&partial_pte, sizeof(partial_pte));
            if (AgxwDxgkPteConvert(
                    &Update->pPageTableEntries[repeat ? 0u : partial_index],
                    &partial_pte) &&
                partial_pte.valid)
                g17_partial_valid++;
        }
    }
    if (!initial_table_leaf) {
        int span_status = use64k
                              ? agxw_update_page_table_span_64k(
                                    Update->StartIndex,
                                    Update->NumPageTableEntries,
                                    &destination_index, &output_count)
                              : agxw_update_page_table_span(
                                    Update->PageTableLevel,
                                    Update->StartIndex,
                                    Update->NumPageTableEntries, group_size,
                                    (partial_initial_clear ||
                                     g17_partial_leaf) ? 1u : 0u,
                                    &destination_index, &output_count);
        if (span_status != 0) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_SPAN,
                STATUS_INVALID_PARAMETER);
        }
    }

    if (Update->PageTableLevel == 0u) {
        /* G17 render: J813 user pages reach 2^42 (USC window at 2^40). */
        if ((AgxwUsesAgx3Backend(Adapter)
                 ? agxw_leaf_update_va_validate_bits(
                       Update->FirstPteVirtualAddress,
                       Update->NumPageTableEntries, logical_page_size,
                       (partial_initial_clear || g17_partial_leaf) ? 1u : 0u,
                       AgxwHardwareProfile(Adapter)->uat.l0_bit)
                 : agxw_leaf_update_va_validate(
                       Update->FirstPteVirtualAddress,
                       Update->NumPageTableEntries,
                       logical_page_size,
                       (partial_initial_clear || g17_partial_leaf) ? 1u : 0u)) != 0) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_VA,
                STATUS_INVALID_PARAMETER);
        }
    }

    RtlZeroMemory(&plan, sizeof(plan));
    if (Update->hAllocation != NULL && !g17_partial_leaf) {
        has_plan = AgxwGetAllocationPagingPlan(
            Adapter, Update->hAllocation, &plan);
        if (!has_plan) {
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_ALLOCATION,
                STATUS_INVALID_HANDLE);
        }
    }
    /* A SINGLE_PAGE alias may be longer than its allocation by design; its
     * PFNs, not its offset, are validated (AgxwPrepareSinglePageLeafEntries). */
    status = (g17_partial_leaf || single_page)
                 ? STATUS_SUCCESS
                 : AgxwValidateAllocationRange(
                       Update, &plan, has_plan, logical_page_size);
    if (!NT_SUCCESS(status)) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_ALLOCATION_RANGE, status);
    }

    effective_driver_protection = Update->DriverProtection;
    if (has_plan && Update->PageTableLevel == 0u) {
        uint64_t update_size =
            (uint64_t)Update->NumPageTableEntries * logical_page_size;
        uint32_t live_window_count;
        BOOLEAN inventory_complete;
        BOOLEAN overlaps_window;

        AgxwInspectProcessUscWindowsLocked(
            Adapter, Update->hProcess,
            (uint64_t)Update->FirstPteVirtualAddress, update_size,
            &live_window_count, &inventory_complete, &overlaps_window);
        effective_driver_protection =
            agxw_update_protection_canonicalize(
                Update->DriverProtection,
                (uint64_t)Update->FirstPteVirtualAddress, update_size,
                live_window_count, inventory_complete ? 1u : 0u,
                overlaps_window ? 1u : 0u, &protection_reason);
        AgxwCaptureEffectiveUpdateProtection(
            Adapter, effective_driver_protection, protection_reason);
    }

    if (output_count > AGXW_PAGING_MAX_STAGED_ENTRIES) {
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_STAGING,
            STATUS_INVALID_PARAMETER);
    }

    /* J815 boot 17: VidMm delivered AGXW_VAPROT_SINGLE_PAGE on ordinary
     * read-write buffer maps (Protection.Write, DriverProtection 0 at the
     * UMD), so every process lost its first buffers and all its submits were
     * refused (detail 24/22). A real fill is one read-only page repeated and
     * is longer than its allocation; an update whose source PTEs say
     * otherwise is encoded as the ordinary map VidMm described, but only if
     * it passes the ordinary allocation-range check SINGLE_PAGE skips. A real
     * fill that fails the fill rules therefore still fails that check and is
     * dropped, and no page is ever repeated writable (W1). */
    if (single_page && !initial_table_leaf && !g17_partial_leaf) {
        status = AgxwPrepareSinglePageLeafEntries(
            Adapter, Update, use64k, repeat,
            effective_driver_protection, staged, output_count,
            &single_page_apply, &leaf_transaction);
        if (!NT_SUCCESS(status)) {
            LONG sp_detail = InterlockedCompareExchange(
                &Adapter->PagingFailureDetail, 0, 0);
            NTSTATUS range_status;
            LONG fallbacks;

            if (sp_detail != AGXW_UPDATE_DETAIL_SP_USE64K &&
                sp_detail != AGXW_UPDATE_DETAIL_SP_MIXED &&
                sp_detail != AGXW_UPDATE_DETAIL_SP_NOT_REPEATING &&
                sp_detail != AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS &&
                sp_detail != AGXW_UPDATE_DETAIL_SP_WRITABLE)
                return status;
            if ((effective_driver_protection &
                 (AGXW_VAPROT_WRITE_ONLY | AGXW_VAPROT_TIMESTAMP)) != 0u)
                return status; /* asked writable as a fill: W1 drop */
            if (leaf_transaction != NULL) {
                AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
                leaf_transaction = NULL;
            }
            range_status = AgxwValidateAllocationRange(
                Update, &plan, has_plan, logical_page_size);
            if (!NT_SUCCESS(range_status))
                return status; /* a real fill: keep the precise SP detail */
            (VOID)InterlockedExchange(
                &Adapter->PagingFailureDetail, AGXW_UPDATE_DETAIL_NONE);
            single_page = FALSE;
            effective_driver_protection &= ~(uint64_t)AGXW_VAPROT_SINGLE_PAGE;
            RtlZeroMemory(&single_page_apply, sizeof(single_page_apply));
            fallbacks = InterlockedIncrement(
                &Adapter->PagingSinglePageFallbacks);
            if (fallbacks == 1) {
                Adapter->PagingSinglePageFallbackFirstDetail = sp_detail;
                Adapter->PagingSinglePageFallbackFirstCount =
                    (LONG)Update->NumPageTableEntries;
                Adapter->PagingSinglePageFallbackFirstVa =
                    (LONG64)(uint64_t)Update->FirstPteVirtualAddress;
            }
            if (fallbacks <= 64 || (fallbacks & (fallbacks - 1)) == 0) {
                (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                                    AGXW_PAGING_EVIDENCE_SINGLE_PAGE);
                if (fallbacks <= 4)
                    (VOID)InterlockedExchange(
                        &Adapter->PagingEvidenceFlush, 1);
            }
        }
    }

    /* Prepare the complete leaf transaction before publishing even the page-
     * table twin that will receive it.  This makes late semantic/resource
     * failures incapable of leaving a shadow table or an allocation prefix
     * behind.  The transaction remains private until the final no-fail
     * commit below. */
    if (!initial_table_leaf && Update->PageTableLevel == 0u) {
        if (g17_partial_leaf) {
            /* Invalid hardware PTEs for every touched group; no source is
             * gathered and no allocation leaf transaction is opened. */
            RtlZeroMemory(staged, (SIZE_T)output_count * sizeof(staged[0]));
            status = STATUS_SUCCESS;
        } else if (single_page) {
            status = STATUS_SUCCESS; /* prepared above */
        } else if (use64k) {
            status = AgxwPrepareLeafEntries64K(
                Adapter, Update, has_plan, allow_allocationless_dma,
                repeat, effective_driver_protection, staged, output_count,
                &leaf_transaction,
                &zero_copy_64k_delta, &local_direct_delta,
                &local_unexpected_delta, &local_mixed_delta);
        } else {
            status = AgxwPrepareLeafEntries(
                Adapter, Update, has_plan, allow_allocationless_dma,
                use_paging_dma_twin ? paging_dma_twin_address : 0u,
                repeat, effective_driver_protection,
                staged, output_count,
                &leaf_transaction, &zero_copy_4k_delta,
                &local_direct_delta, &local_unexpected_delta,
                &local_mixed_delta);
        }
        if (!NT_SUCCESS(status)) {
            enum agxw_paging_update_detail detail =
                use64k ? AGXW_UPDATE_DETAIL_LEAF_64K
                       : AGXW_UPDATE_DETAIL_LEAF_4K;
            LONG cur_detail = InterlockedCompareExchange(
                &Adapter->PagingFailureDetail, 0, 0);

            if ((!use64k && cur_detail >= 161) ||
                cur_detail == (LONG)AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE ||
                cur_detail == (LONG)AGXW_PAGING_DETAIL_SHADOW_DISPLAY_ACTIVE) {
                return status;
            }
            return AgxwUpdateRefuse(Adapter, detail, status);
        }
        entries_prepared = TRUE;
    }
    status = AgxwPageTableTransactionBeginLocked(
        Adapter, &table_transaction);
    if (!NT_SUCCESS(status)) {
        AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SHADOW, status);
    }
    base_known = AgxwLeafUpdateBaseVa(Update, logical_page_size, &base_va);
    table_transaction->LeafBaseKnown = base_known;
    table_transaction->LeafBaseVa = base_va;
    if ((AgxwUsesAgx3Backend(Adapter) ||
         AgxwHardwareProfile(Adapter)->id == AGXW_PROFILE_T6000_G13) &&
        Update->hProcess != NULL && Update->PageTableLevel == 0u &&
        (flags & 6u) == 2u && base_known && output_count < agxw_page_table_entry_count(0u))
        leaf_initial_unit = use64k ? 2u : 1u;
    table_transaction->LeafInitialUnit = leaf_initial_unit;
    status = AgxwPageTableTransactionPrepareCpuShadowLocked(
        table_transaction, Update->PageTableAddress.CpuVirtual,
        Update->hProcess, (flags & 0x2u) != 0u ? TRUE : FALSE,
        Update->PageTableLevel, &table_shadow);
    if (!NT_SUCCESS(status)) {
        AgxwPageTableTransactionAbortLocked(table_transaction);
        AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
        if (InterlockedCompareExchange(
                &Adapter->PagingFailureDetail, 0, 0) >= 191) {
            return status;
        }
        return AgxwUpdateRefuse(
            Adapter, AGXW_UPDATE_DETAIL_SHADOW, status);
    }
    AgxwCopyMarksApplyToRebuildLocked(
        Adapter, table_transaction, table_shadow, Update, logical_page_size);

    if (initial_table_leaf) {
        PAGXW_PAGE_TABLE_SHADOW child_shadow = NULL;

        if (output_count != 1u) {
            AgxwPageTableTransactionAbortLocked(table_transaction);
            AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_CHILD_SHADOW,
                STATUS_INVALID_PARAMETER);
        }
        status = AgxwPageTableTransactionPrepareShadowLocked(
            table_transaction, initial_table_pte.page_address, NULL,
            Update->hProcess, &child_shadow);
        if (!NT_SUCCESS(status) || child_shadow == NULL) {
            AgxwPageTableTransactionAbortLocked(table_transaction);
            AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
            if (InterlockedCompareExchange(
                    &Adapter->PagingFailureDetail, 0, 0) >= 191) {
                return NT_SUCCESS(status)
                           ? STATUS_INVALID_DEVICE_STATE
                           : status;
            }
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_CHILD_SHADOW,
                NT_SUCCESS(status) ? STATUS_INVALID_DEVICE_STATE : status);
        }
        initial_table_pte.page_address =
            (uint64_t)child_shadow->HardwarePhysicalAddress.QuadPart;
        initial_table_pte.segment = 0u;
        if (agxw_pte_group_coalesce(
                &initial_table_pte, AGXW_PTE_GROUP_NATIVE_16K,
                Update->DriverProtection, &staged[0]) != 0 ||
            staged[0] == 0u) {
            AgxwPageTableTransactionAbortLocked(table_transaction);
            AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
            return AgxwUpdateRefuse(
                Adapter, AGXW_UPDATE_DETAIL_INITIAL_ENCODE,
                STATUS_INVALID_PARAMETER);
        }
        status = STATUS_SUCCESS;
    } else if (entries_prepared) {
        status = STATUS_SUCCESS;
    } else {
        status = AgxwPrepareTableEntries(
            Adapter, table_transaction, Update, repeat, staged,
            output_count, &table_invalidated);
    }
    if (!NT_SUCCESS(status)) {
        AgxwPageTableTransactionAbortLocked(table_transaction);
        AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
        enum agxw_paging_update_detail detail =
            use64k ? AGXW_UPDATE_DETAIL_LEAF_64K
                   : (Update->PageTableLevel == 0u
                          ? AGXW_UPDATE_DETAIL_LEAF_4K
                          : AGXW_UPDATE_DETAIL_TABLE);
        if (detail == AGXW_UPDATE_DETAIL_TABLE &&
            InterlockedCompareExchange(
                &Adapter->PagingFailureDetail, 0, 0) >= 181) {
            return status;
        }
        if (detail == AGXW_UPDATE_DETAIL_LEAF_4K &&
            InterlockedCompareExchange(
                &Adapter->PagingFailureDetail, 0, 0) >= 161) {
            return status;
        }
        return AgxwUpdateRefuse(Adapter, detail, status);
    }

    if (Update->PageTableLevel == 2u && Update->hProcess != NULL) {
        if (!AgxwPageTableRootPreflightLocked(
                Adapter, Update->hProcess,
                (uint64_t)table_shadow->HardwarePhysicalAddress.QuadPart,
                agxw_page_table_entry_count(2u),
                (flags & 0x2u) != 0u ? TRUE : FALSE,
                &root_process)) {
            AgxwPageTableTransactionAbortLocked(table_transaction);
            AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
            return STATUS_INVALID_DEVICE_STATE;
        }
    }

    /* G17 render (security fix 1b): in a guarded process, VidMm's leaf
     * writes never reach the hardware twin inside the driver range. VidMm
     * maps no client page there (the range is reserved per process and the
     * client contract excludes it), so what VidMm writes there is only the
     * invalid entry of a table (re)initialisation; skipping it keeps the
     * driver objects' PTEs instead of erasing them. VidMm's canonical copy is
     * still written exactly as asked, so VidMm's own view is unchanged. A
     * valid entry skipped means VidMm did place a page there: that client
     * access faults instead of overwriting driver memory, and is journaled.
     * Computed here, before the no-fail commit. */
    if (AgxwUsesAgx3Backend(Adapter) && Update->PageTableLevel == 0u &&
        output_count != 0u && !initial_table_leaf &&
        AgxwG17RenderGuardedProcessLocked(Adapter, Update->hProcess)) {
        const struct agxw_hardware_profile *profile =
            AgxwHardwareProfile(Adapter);

        if (AgxwLeafUpdateProfileDriverSpan(
                profile, (uint64_t)Update->FirstPteVirtualAddress,
                Update->StartIndex, logical_page_size, destination_index,
                output_count, &g17_skip_first, &g17_skip_count) != 0) {
            /* Unplaceable leaf in a guarded process: write nothing to the
             * hardware twin rather than risk the driver range. */
            g17_skip_first = 0u;
            g17_skip_count = output_count;
        }
    }

    canonical_destination =
        (volatile LONG64 *)Update->PageTableAddress.CpuVirtual +
        destination_index;
    hardware_destination =
        (volatile LONG64 *)table_shadow->HardwareCpuAddress +
        destination_index;

    /* G17 partial leaf: refuse rather than zero a live group. Groups the
     * driver-range guard keeps are not written to the twin and are exempt.
     * Part 5 (C68): so is the exact inverse of the paging process's one-
     * entry table mapping (the construction shape admitted above as
     * initial_table_leaf): one invalid logical entry at a group's start, no
     * InitialUpdate, whose 16 KiB hardware entry names a live twin. That
     * entry is the table's mapping alone; no neighbouring page lives in it. */
    if (g17_partial_leaf) {
        for (index = 0; index < output_count; index++) {
            if (index - g17_skip_first < g17_skip_count)
                continue;
            if ((((uint64_t)hardware_destination[index]) &
                 NTASI_AGX_UAT_PTE_VALID) != 0u &&
                !(output_count == 1u && Update->NumPageTableEntries == 1u &&
                  (Update->StartIndex % group_size) == 0u &&
                  g17_partial_valid == 0u && (flags & 0x2u) == 0u &&
                  AgxwEntryNamesLiveTwinLocked(
                      Adapter, (uint64_t)hardware_destination[index]))) {
                AgxwPageTableTransactionAbortLocked(table_transaction);
                AgxwAbortAllocationLeafTransactionLocked(leaf_transaction);
                return AgxwUpdateRefuse(
                    Adapter, AGXW_UPDATE_DETAIL_PARTIAL_LIVE,
                    STATUS_INVALID_PARAMETER);
            }
        }
    }

    /* Telemetry (0.19.17.0): what this update encodes, read before the
     * transaction is consumed by commit. */
    if (Update->PageTableLevel == 0u && !initial_table_leaf) {
        if (single_page) {
            if (leaf_transaction != NULL) {
                encoded_shadowed = output_count;
            } else {
                encoded_direct =
                    single_page_apply.Verdict != AGXW_G17_SINGLE_PAGE_INVALID
                        ? output_count : 0u;
            }
        } else if (leaf_transaction != NULL) {
            AgxwAllocationLeafTransactionShadowCounts(
                leaf_transaction, &encoded_direct, &encoded_shadowed,
                &first_shadow_index);
        } else {
            for (index = 0; index < output_count; index++) {
                if ((staged[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
                    encoded_direct++;
            }
        }
    }

    /* All validation, allocation, source gathering, alias creation, table-
     * shadow resolution, and PTE encoding has completed.  Commit cannot fail:
     * dirty old bytes copy through mappings proven during preflight, embedded
     * lookup entries publish under DeviceLock, then the exact staged PTE image
     * becomes canonical and hardware-visible. */
    /* Rule B (B22): a twin made by this InitialUpdate started zeroed, not as
     * a copy of VidMm's page; that page may still hold another process's
     * entries outside the range written here, which a later eviction and
     * restore would copy back into a twin. Read before the commit scrubs the
     * transaction; the page is cleared below. */
    for (index = 0u; index < table_transaction->ShadowCount; index++) {
        const AGXW_PAGE_TABLE_TRANSACTION_SHADOW *plan =
            &table_transaction->Shadow[index];

        if (plan->Shadow != table_shadow || !plan->NewShadow)
            continue;
        new_leaf = base_known;
        if ((flags & 0x2u) != 0u)
            clear_canonical = TRUE;
        /* A13: entries the build wrote invalid are written invalid in
         * VidMm's copy too, below. */
        if (plan->Rebuilt && plan->RebuildInvalidated != 0u)
            mirror_rebuild = TRUE;
    }
    if (leaf_initial_unit != 0u && !table_transaction->ContinuedLeafInitial)
        clear_canonical = TRUE;
    /* Boot 2 (M3): found twins the prepare zeroed, read before the commit
     * scrubs the transaction. */
    changed_valid = table_transaction->ChangedValid;
    AgxwCommitAllocationLeafTransactionLocked(leaf_transaction);
    leaf_transaction = NULL;
    AgxwPageTableTransactionCommitLocked(table_transaction);
    table_transaction = NULL;
    if (new_leaf)
        AgxwG17TraceLeafEdit(Adapter, table_shadow, base_va, agxw_page_table_entry_count(0u),
                             'B', (UCHAR)flags, (const uint64_t *)table_shadow->HardwareCpuAddress, 0u, 0u);
    if (zero_copy_64k_delta != 0)
        (VOID)InterlockedExchangeAdd(
            &Adapter->ZcLeaf64KValidCount, zero_copy_64k_delta);
    if (zero_copy_4k_delta != 0)
        (VOID)InterlockedExchangeAdd(
            &Adapter->ZcLeaf4KValidCount, zero_copy_4k_delta);
    if (AgxwDiagnosticsCountersEnabled(Adapter)) {
        if (local_direct_delta != 0)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentNativeLeafPages,
                (LONG64)local_direct_delta);
        if (local_unexpected_delta != 0)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentUnexpectedShadowPages,
                (LONG64)local_unexpected_delta);
        if (local_mixed_delta != 0)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentMixedNativePages,
                (LONG64)local_mixed_delta);
    }

    /* COPY_PAGE_TABLE_ENTRIES (AgxwCopyPageTableEntriesLocked) is the other
     * way leaves are written: every guard below (the driver range, the
     * direct-binding provenance, the mutation note, the directory re-assert)
     * is kept there too, and one added here is added there.
     *
     * All fallible work is complete. VidMm's allocation is the persisted
     * canonical copy; AGX walks the physically contiguous hardware twin.
     * Mirroring the exact hardware-format bytes makes eviction/remap lossless.
     *
     * PageTableAddress.CpuVirtual is an OS-provided paging alias whose ARM64
     * memory type is not guaranteed to support exclusive accesses. The first
     * live initial update proved that InterlockedExchange64 emits LDAXR/STLXR
     * and traps with STATUS_ILLEGAL_INSTRUCTION on this alias. DeviceLock is
     * the sole paging writer, each destination is naturally 64-bit aligned,
     * and FlushTlb is the visibility boundary, so ordinary volatile 64-bit
     * stores are the required contract here. Publish canonical first, then
     * the live hardware table. */
    if (clear_canonical) {
        volatile LONG64 *canonical_page =
            (volatile LONG64 *)Update->PageTableAddress.CpuVirtual;

        for (index = 0u;
             index < (uint32_t)(AGXW_PAGE_SIZE / sizeof(uint64_t)); index++) {
            if (index - destination_index >= output_count)
                canonical_page[index] = 0;
        }
    }
    if (mirror_rebuild) {
        volatile LONG64 *canonical_page =
            (volatile LONG64 *)Update->PageTableAddress.CpuVirtual;
        const volatile LONG64 *twin_page =
            (const volatile LONG64 *)table_shadow->HardwareCpuAddress;

        for (index = 0u;
             index < (uint32_t)(AGXW_PAGE_SIZE / sizeof(uint64_t)); index++) {
            if (index - destination_index >= output_count &&
                twin_page[index] == 0 && canonical_page[index] != 0)
                canonical_page[index] = 0;
        }
    }
    PVOID deferred_shadows = NULL;
    {
        const BOOLEAN track_leaf_shadows =
            (Update->PageTableLevel == 0u &&
             Adapter->AllocationShadowLookupCount != 0u) ? TRUE : FALSE;
        BOOLEAN alloc_is_direct_wb = FALSE;

        if (Update->PageTableLevel == 0u && Update->hAllocation != NULL &&
            !single_page) {
            uintptr_t wb_cookie = 0u;
            uint64_t wb_generation = 0u;
            enum agxw_direct_cache_class wb_cache_class =
                AGXW_DIRECT_CACHE_UNKNOWN;

            if (AgxwGetAllocationBindingIdentityLocked(
                    Adapter, Update->hAllocation, &wb_cookie, &wb_generation,
                    &wb_cache_class) &&
                wb_cache_class == AGXW_DIRECT_CACHE_WRITEBACK) {
                alloc_is_direct_wb = TRUE;
            }
        }

        for (index = 0; index < output_count; index++) {
            uint64_t old_hw;
            uint64_t new_hw;
            BOOLEAN old_valid;
            BOOLEAN new_valid_entry;

            canonical_destination[index] = (LONG64)staged[index];
            if (index - g17_skip_first < g17_skip_count) {
                if ((staged[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
                    g17_skip_valid++;
                continue;
            }
            old_hw = (uint64_t)hardware_destination[index];
            new_hw = staged[index];
            old_valid = (old_hw & NTASI_AGX_UAT_PTE_VALID) != 0u;
            new_valid_entry = (new_hw & NTASI_AGX_UAT_PTE_VALID) != 0u;
            /* Boot 2 (M3): a valid entry removed or replaced is a change. */
            if (old_valid && old_hw != new_hw) {
                changed_valid++;
            } else if (!old_valid && new_valid_entry) {
                new_valid++;
            }
            hardware_destination[index] = (LONG64)new_hw;
            if (Update->PageTableLevel == 0u) {
                BOOLEAN is_direct_wb_leaf = FALSE;

                if (alloc_is_direct_wb && new_valid_entry) {
                    uint64_t leaf_pa = new_hw & NTASI_AGX_UAT_OFFSET_MASK;
                    PAGXW_ALLOCATION tmp_alloc = NULL;
                    SIZE_T tmp_page = 0u;

                    if (Adapter->AllocationShadowLookupCount == 0u ||
                        AgxwFindAllocationShadowPhysicalLocked(
                            Adapter, leaf_pa, &tmp_alloc, &tmp_page) ==
                            STATUS_NOT_FOUND) {
                        is_direct_wb_leaf = TRUE;
                    }
                }
                if (is_direct_wb_leaf)
                    AgxwDirectWbMarkSetLocked(
                        table_shadow, destination_index + index);
                else
                    AgxwDirectWbMarkClearLocked(
                        table_shadow, destination_index + index);
            }
            if (track_leaf_shadows) {
                BOOLEAN frame_changed =
                    (old_valid != new_valid_entry) ||
                    (old_valid &&
                     AgxwUatEntryFrame(old_hw) != AgxwUatEntryFrame(new_hw));
                if (frame_changed) {
                    if (new_valid_entry)
                        AgxwShadowUatLeafRefIncLocked(
                            Adapter, table_shadow->OwnerProcess, new_hw);
                    if (old_valid)
                        AgxwShadowUatLeafRefDecDeferredLocked(
                            Adapter, table_shadow->OwnerProcess, old_hw,
                            &deferred_shadows);
                }
            }
            /* Part 6 (C71): VidMm's page and the twin agree here again. */
            AgxwCopyMarkClearLocked(Adapter, table_shadow, destination_index + index);
            /* Rule A: record what the twin's entries now name (the revoke's
             * back-reference). */
            if (new_valid_entry)
                table_shadow->LeafFrameBloom |=
                    AgxwFrameBloomBit(AgxwUatEntryFrame(new_hw));
        }
    }
    if (output_count != 0u && AgxwNeedsUatTableClean(Adapter))
        AgxwCleanDcachePoc((const VOID *)hardware_destination,
                           (SIZE_T)output_count * sizeof(uint64_t));
    KeMemoryBarrier();
    if (base_known)
        AgxwG17TraceLeafEdit(Adapter, table_shadow,
                             base_va + destination_index * (uint64_t)NTASI_AGX_UAT_PAGE_SIZE,
                             output_count, 'U', (UCHAR)(flags | (Update->hAllocation != NULL ? 0x10 : 0)),
                             staged, g17_skip_first, g17_skip_count);
    if (g17_skip_count != 0u)
        AgxwG17RenderNoteLeafSkip(
            Adapter, Update->hProcess, g17_skip_count, g17_skip_valid,
            (uint64_t)Update->FirstPteVirtualAddress);
    if (g17_partial_leaf)
        AgxwG17RenderNotePartialLeaf(
            Adapter, Update->StartIndex, Update->NumPageTableEntries,
            g17_partial_valid, (uint64_t)Update->FirstPteVirtualAddress);
    if (table_invalidated != 0u)
        AgxwNoteTableEntriesInvalidatedLocked(
            Adapter, Update, flags, table_invalidated);
    /* G17 submits never query DirectBindingClassifyLocked and all G17 local
     * transfer/fill resolvers walk the driver-owned hardware UAT twins directly.
     * Skipping per-page DirectBinding table updates/rehashes on G17 avoids
     * millions of hash probes and multi-MB rehashes under exclusive DeviceLock
     * during WinUI 3 / DComp resize churn. */
    if (!AgxwUsesAgx3Backend(Adapter) && Update->PageTableLevel == 0u &&
        Update->hProcess != NULL && output_count != 0u) {
        uint64_t first_binding_va =
            (uint64_t)Update->FirstPteVirtualAddress &
            ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u);

        /* The hardware-format image is now committed and DeviceLock still
         * excludes remap/destroy. Publish the exact cache provenance for
         * direct leaves; shadow and invalid leaves remove any older binding.
         * A SINGLE_PAGE run aliases one page of its allocation everywhere,
         * not the allocation's pages linearly: it is never a direct binding,
         * and any older binding of these VAs goes (FAILURE-MODES S2). */
        if (single_page)
            AgxwDirectBindingRemoveRangeLocked(
                Adapter, Update->hProcess, first_binding_va,
                (SIZE_T)output_count);
        else
            AgxwDirectBindingApplyPageTableUpdateLocked(
                Adapter, Update->hProcess, Update->hAllocation,
                first_binding_va, staged, output_count);
    }
    if (single_page)
        AgxwNoteSinglePageApplyLocked(
            Adapter, Update, flags, logical_page_size, &single_page_apply);
    if (encoded_direct != 0u || encoded_shadowed != 0u)
        AgxwNoteEncodedGroupsLocked(
            Adapter, Update, encoded_direct, encoded_shadowed,
            first_shadow_index);
    /* Part 4: the table's level and index unit, for COPY_PAGE_TABLE_ENTRIES. */
    {
        UCHAR unit = Update->PageTableLevel != 0u ? 3u : (use64k ? 2u : 1u);

        if (table_shadow->TableUnit == 0u) {
            table_shadow->TableLevel = (UCHAR)Update->PageTableLevel;
            table_shadow->TableUnit = unit;
        } else if (table_shadow->TableLevel != (UCHAR)Update->PageTableLevel ||
                   table_shadow->TableUnit != unit) {
            table_shadow->TableUnit = 0xffu;
        }
    }
    table_shadow->LeafInitialUnit = leaf_initial_unit;
    /* Boot 2 (item 1): the GPU VA this leaf table covers (F2-F4). */
    if (Update->PageTableLevel == 0u)
        AgxwLeafTwinBaseNoteLocked(table_shadow, base_known, base_va);
    /* Boot 2 (M3): the change ends with the invalidate; a rebuild that wrote
     * VidMm's entries invalid is ended the same way. */
    if (changed_valid != 0u || mirror_rebuild)
        AgxwPagingChangeEndLocked(
            Adapter, Update->hProcess, AGXW_WALKED_CHANGE_UPDATE,
            changed_valid != 0u ? changed_valid : 1u,
            (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel,
            (uint64_t)Update->FirstPteVirtualAddress);
    else if (new_valid != 0u && AgxwUsesAgx3Backend(Adapter)) {
        /* Apple UAT caches negative (unmapped) translations and intermediate
         * table walks (Asahi Linux mmu.rs sm_step_map invalidates on every
         * map). Flush the active ASID when installing new valid entries for a
         * published process without counting a walked-change replace/revoke. */
        uint32_t active_context = 0u;
        BOOLEAN needs_flush =
            (Update->hProcess == NULL) ||
            AgxwG17RenderProcessPublishedLocked(Adapter, Update->hProcess, &active_context);
        if (needs_flush && !AgxwPagingGpuDeadLocked(Adapter)) {
            KeMemoryBarrier();
            if (Update->hProcess != NULL && active_context != 0u)
                AgxwG17RenderFlushAsidLocked(Adapter, active_context);
            else
                AgxwG17RenderNoteFlushTlb(Adapter);
        }
    } else if (new_valid != 0u) {
        /* Legacy UserUat caches negative (0 -> valid) translations and
         * intermediate table walks too; flush active ASIDs even when
         * changed_valid == 0. */
        AgxwFlushPublishedUserUatProcessLocked(Adapter, Update->hProcess);
    }
    if (deferred_shadows != NULL) {
        if (!AgxwUsesAgx3Backend(Adapter) &&
            Adapter->UserUat.ops.tlbi_asid != NULL) {
            for (ULONG asid = 0u; asid < AGXW_VM_MAX_USER_CONTEXTS; asid++)
                Adapter->UserUat.ops.tlbi_asid(
                    Adapter->UserUat.ops.context, asid + 1u);
        }
        AgxwShadowReleaseDeferredListLocked(Adapter, deferred_shadows, TRUE, TRUE);
    }
    if (root_process != NULL) {
        AgxwPageTableRootCommitLocked(
            Adapter, root_process,
            (uint64_t)table_shadow->HardwarePhysicalAddress.QuadPart,
            agxw_page_table_entry_count(2u));
        /* Rule B: the published root is recorded on its twin, which is this
         * process's own, so it stays a root of exactly this process and is
         * released only at its DestroyProcess. */
        if (table_shadow->OwnerProcess == (HANDLE)root_process &&
            table_shadow->RootOwner == NULL)
            table_shadow->RootOwner = (HANDLE)root_process;
    }
    /* VidMm owns the process hierarchy and can replace a hardware-table twin
     * while servicing any level of the logical update. That can orphan a
     * descriptor below which the queue mapper installed KMD-only scratch
     * leaves even though the allocation record and root PA are unchanged.
     * Mark every configured generation for this process; the next submit or
     * teardown reconciles the exact owned mappings before using them. */
    AgxwBumpUatMutationGenerationLocked(Adapter);
    if (Update->hProcess != NULL) {
        uint64_t mutation_va = 0u;
        uint64_t mutation_length = 0u;

        /* A leaf callback gives the exact AGX-native span that changed.
         * Upper-level replacement can affect an unknown subtree and therefore
         * passes an unprovable span, forcing conservative invalidation. */
        if (Update->PageTableLevel == 0u && output_count != 0u) {
            mutation_va =
                (uint64_t)Update->FirstPteVirtualAddress &
                ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u);
            mutation_length =
                (uint64_t)output_count * NTASI_AGX_UAT_PAGE_SIZE;
        }
        AgxwNoteUserUatProcessPageTableMutationLocked(
            Adapter, Update->hProcess, mutation_va, mutation_length);
    }
    /* G17 render (security fix 1c): a non-leaf write may have replaced a PDE
     * above driver leaves; re-assert them now, while the space is idle. */
    if (AgxwUsesAgx3Backend(Adapter) && Update->PageTableLevel != 0u &&
        Update->hProcess != NULL)
        AgxwG17RenderPageTableChangedLocked(
            Adapter, Update->hProcess, Update->PageTableLevel);
    return STATUS_SUCCESS;
}

/* Never-fail client paging (FAILURE-MODES-singlepage.md B). dxgmms2
 * 26100.9168 bugchecks 0x10E/0xB on any BuildPagingBuffer status but SUCCESS
 * and a genuine INSUFFICIENT_DMA_BUFFER (HARDWARE-ITERATIONS.md:3942-3945),
 * so a level-0 update the KMD will not apply in a client (guarded) process is
 * dropped instead. These are input refusals and failures to obtain a fallback
 * shadow; in each the leaf transaction was aborted before anything was
 * published. Statuses that say KMD state cannot be trusted, the shadow-writer
 * retry, header/process/twin failures, directory levels and the system
 * process keep the failure (see the kept list in the report). */
static BOOLEAN AgxwUpdateDroppableLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    NTSTATUS Status, LONG Detail)
{
    if (!AgxwUsesAgx3Backend(Adapter) || Update == NULL ||
        Update->PageTableLevel != 0u || Update->hProcess == NULL ||
        Update->PageTableAddress.CpuVirtual == NULL ||
        (((ULONG_PTR)Update->PageTableAddress.CpuVirtual) &
         (sizeof(uint64_t) - 1u)) != 0u ||
        Update->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL ||
        !AgxwProcessHandleValid(Adapter, Update->hProcess) ||
        !AgxwG17RenderGuardedProcessLocked(Adapter, Update->hProcess))
        return FALSE;
    switch (Status) {
    case STATUS_INVALID_PARAMETER:
    case STATUS_INVALID_HANDLE:
    case STATUS_NOT_SUPPORTED:
    case STATUS_DATATYPE_MISALIGNMENT:
    case STATUS_CONFLICTING_ADDRESSES:
    case STATUS_DATA_ERROR:
    case STATUS_INSUFFICIENT_RESOURCES:
    case STATUS_OBJECT_NAME_COLLISION:
        break;
    default:
        return FALSE;
    }
    switch (Detail) {
    case AGXW_UPDATE_DETAIL_FLAGS:
    case AGXW_UPDATE_DETAIL_PROTECTION:
    case AGXW_UPDATE_DETAIL_PARTIAL_CLEAR:
    case AGXW_UPDATE_DETAIL_SPAN:
    case AGXW_UPDATE_DETAIL_VA:
    case AGXW_UPDATE_DETAIL_ALLOCATION:
    case AGXW_UPDATE_DETAIL_ALLOCATION_RANGE:
    case AGXW_UPDATE_DETAIL_LEAF_64K:
    case AGXW_UPDATE_DETAIL_LEAF_4K:
    case AGXW_UPDATE_DETAIL_PARTIAL_LIVE:
    case AGXW_UPDATE_DETAIL_SP_USE64K:
    case AGXW_UPDATE_DETAIL_SP_MIXED:
    case AGXW_UPDATE_DETAIL_SP_NOT_REPEATING:
    case AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS:
    case AGXW_UPDATE_DETAIL_SP_WRITABLE:
    case AGXW_UPDATE_DETAIL_TABLE_AS_DATA:
    case AGXW_PAGING_DETAIL_SHARED_REQUIRES_DIRECT: /* pure shared PFN refusal */
    case 183: /* PFN alignment */
        return TRUE;
    default:
        /* 161-179: leaf semantics (zero, adapter index, segment, large
         * page, protection, WRITE_ONLY vs ReadOnly, USC vs NoExecute, mixed
         * groups, coalesce). */
        return Detail >= 161 && Detail <= 179;
    }
}

/* Every entry Update touches written invalid, in its twin and in VidMm's
 * page. At level 0 the touched 16 KiB entries are rounded out and clamped
 * to the leaf, so even a refused span has a defined invalidation
 * (FAILURE-MODES D1), and a guarded process's driver range keeps its
 * objects (S4); at a directory level the entries themselves (one to one),
 * clamped to the table. A failure status, with nothing written, when there
 * is no twin to write (D11). *HardwareSkipped: the VA could not be placed,
 * so the hardware twin was left unwritten (D2). DeviceLock held. */
static NTSTATUS AgxwUpdatePageTableInvalidateLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    BOOLEAN *HardwareSkipped)
{
    const struct agxw_hardware_profile *profile = AgxwHardwareProfile(Adapter);
    PAGXW_PAGE_TABLE_TRANSACTION table_transaction = NULL;
    PAGXW_PAGE_TABLE_SHADOW table_shadow = NULL;
    volatile LONG64 *canonical;
    volatile LONG64 *hardware;
    const UINT level = Update->PageTableLevel;
    UINT flags = AgxwUpdateFlagsValue(&Update->Flags);
    BOOLEAN use64k = (flags & 0x8u) != 0u ? TRUE : FALSE;
    uint64_t logical_page_size =
        use64k ? AGXW_WDDM_LARGE_PAGE_SIZE : AGXW_WDDM_PAGE_SIZE;
    uint64_t va = (uint64_t)Update->FirstPteVirtualAddress;
    uint64_t base_va = 0u;
    BOOLEAN base_known;
    ULONG changed_valid = 0u;
    uint32_t entries = agxw_page_table_entry_count(level);
    uint32_t destination = 0u;
    uint32_t count = 0u;
    uint32_t skip_first = 0u;
    uint32_t skip_count = 0u;
    BOOLEAN mirror_rebuild = FALSE;
    uint32_t index;
    NTSTATUS status;

    *HardwareSkipped = FALSE;
    if (Update->PageTableAddress.CpuVirtual == NULL ||
        (((ULONG_PTR)Update->PageTableAddress.CpuVirtual) & (sizeof(uint64_t) - 1u)) != 0u ||
        Update->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL || entries == 0u)
        return STATUS_INVALID_PARAMETER;
    if (level == 0u) {
        (VOID)agxw_leaf_drop_span(
            Update->StartIndex, Update->NumPageTableEntries, use64k ? 1u : 0u,
            &destination, &count);
    } else if (Update->StartIndex < entries) {
        destination = Update->StartIndex;
        count = Update->NumPageTableEntries < entries - Update->StartIndex
                    ? Update->NumPageTableEntries : entries - Update->StartIndex;
    }
    if (count == 0u)
        return STATUS_SUCCESS;
    status = AgxwPageTableTransactionBeginLocked(Adapter, &table_transaction);
    if (!NT_SUCCESS(status))
        return status;
    base_known = AgxwLeafUpdateBaseVa(Update, logical_page_size, &base_va);
    table_transaction->LeafBaseKnown = base_known;
    table_transaction->LeafBaseVa = base_va;
    if ((AgxwUsesAgx3Backend(Adapter) ||
         AgxwHardwareProfile(Adapter)->id == AGXW_PROFILE_T6000_G13) &&
        Update->hProcess != NULL && level == 0u &&
        (flags & 6u) == 2u && base_known && count < entries)
        table_transaction->LeafInitialUnit = use64k ? 2u : 1u;
    status = AgxwPageTableTransactionPrepareCpuShadowLocked(
        table_transaction, Update->PageTableAddress.CpuVirtual,
        Update->hProcess, (flags & 0x2u) != 0u ? TRUE : FALSE,
        level, &table_shadow);
    if (!NT_SUCCESS(status)) {
        AgxwPageTableTransactionAbortLocked(table_transaction);
        return status;
    }
    AgxwCopyMarksApplyToRebuildLocked(
        Adapter, table_transaction, table_shadow, Update, logical_page_size);
    /* The driver range keeps its objects (S4). An unplaceable VA leaves
     * the whole hardware twin unwritten; the submit refusal then carries
     * the safety (D2). */
    if (level == 0u &&
        AgxwLeafUpdateProfileDriverSpan(
            profile, va, Update->StartIndex, logical_page_size, destination,
            count, &skip_first, &skip_count) != 0) {
        skip_first = 0u;
        skip_count = count;
        *HardwareSkipped = TRUE;
    }
    for (index = 0u; index < table_transaction->ShadowCount; index++) {
        if (table_transaction->Shadow[index].Shadow == table_shadow &&
            table_transaction->Shadow[index].NewShadow &&
            table_transaction->Shadow[index].Rebuilt &&
            table_transaction->Shadow[index].RebuildInvalidated != 0u)
            mirror_rebuild = TRUE;
    }
    changed_valid = table_transaction->ChangedValid;
    AgxwPageTableTransactionCommitLocked(table_transaction);
    table_transaction = NULL;
    table_shadow->LeafInitialUnit = 0u;
    if (mirror_rebuild) {
        /* A13: what the build wrote invalid, in VidMm's copy too. */
        canonical = (volatile LONG64 *)Update->PageTableAddress.CpuVirtual;
        hardware = (volatile LONG64 *)table_shadow->HardwareCpuAddress;
        for (index = 0u;
             index < (uint32_t)(AGXW_PAGE_SIZE / sizeof(uint64_t)); index++) {
            if (index - destination >= count && hardware[index] == 0 &&
                canonical[index] != 0)
                canonical[index] = 0;
        }
    }
    canonical = (volatile LONG64 *)Update->PageTableAddress.CpuVirtual +
                destination;
    hardware = (volatile LONG64 *)table_shadow->HardwareCpuAddress +
               destination;
    {
        const BOOLEAN track_leaf_shadows =
            (level == 0u && Adapter->AllocationShadowLookupCount != 0u)
                ? TRUE : FALSE;
        PVOID drop_deferred_shadows = NULL;

        for (index = 0; index < count; index++) {
            uint64_t old_hw;

            canonical[index] = 0;
            if (index - skip_first < skip_count)
                continue;
            old_hw = (uint64_t)hardware[index];
            hardware[index] = 0;
            /* Boot 2 (M3): a valid entry removed is a change. */
            if ((old_hw & NTASI_AGX_UAT_PTE_VALID) != 0u) {
                changed_valid++;
                if (track_leaf_shadows)
                    AgxwShadowUatLeafRefDecDeferredLocked(
                        Adapter, table_shadow->OwnerProcess, old_hw,
                        &drop_deferred_shadows);
            }
        }
        if (count != 0u && AgxwNeedsUatTableClean(Adapter))
            AgxwCleanDcachePoc((const VOID *)hardware,
                               (SIZE_T)count * sizeof(uint64_t));
        KeMemoryBarrier();
        if (base_known)
            AgxwG17TraceLeafEdit(Adapter, table_shadow, base_va + destination * (uint64_t)NTASI_AGX_UAT_PAGE_SIZE,
                                 count, 'D', (UCHAR)flags, NULL, skip_first, skip_count);
        /* Boot 2 (M3): the drop's change ends with the invalidate. */
        AgxwBumpUatMutationGenerationLocked(Adapter);
        if (changed_valid != 0u || mirror_rebuild)
            AgxwPagingChangeEndLocked(
                Adapter, Update->hProcess, AGXW_WALKED_CHANGE_DROP,
                changed_valid != 0u ? changed_valid : 1u,
                (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, level, va);
        if (drop_deferred_shadows != NULL) {
            if (!AgxwUsesAgx3Backend(Adapter) &&
                Adapter->UserUat.ops.tlbi_asid != NULL) {
                for (ULONG asid = 0u; asid < AGXW_VM_MAX_USER_CONTEXTS; asid++)
                    Adapter->UserUat.ops.tlbi_asid(
                        Adapter->UserUat.ops.context, asid + 1u);
            }
            AgxwShadowReleaseDeferredListLocked(
                Adapter, drop_deferred_shadows, TRUE, TRUE);
        }
    }
    if (level != 0u) {
        /* A directory entry's subtree is not a provable span; the driver's
         * own leaves under it are re-asserted (security fix 1c). */
        AgxwNoteUserUatProcessPageTableMutationLocked(Adapter, Update->hProcess, 0u, 0u);
        if (Update->hProcess != NULL)
            AgxwG17RenderPageTableChangedLocked(Adapter, Update->hProcess, level);
        return STATUS_SUCCESS;
    }
    if (skip_count != 0u && !*HardwareSkipped)
        AgxwG17RenderNoteLeafSkip(
            Adapter, Update->hProcess, skip_count, 0u, va);
    if (!AgxwUsesAgx3Backend(Adapter))
        AgxwDirectBindingRemoveRangeLocked(
            Adapter, Update->hProcess,
            (va & ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u)), (SIZE_T)count);
    AgxwNoteUserUatProcessPageTableMutationLocked(
        Adapter, Update->hProcess,
        va & ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u),
        (uint64_t)count * NTASI_AGX_UAT_PAGE_SIZE);
    return STATUS_SUCCESS;
}

/* DeviceLock held, after AgxwUpdatePageTable refused `Update` with
 * InternalStatus. Returns STATUS_SUCCESS when the update was dropped, or
 * InternalStatus when it must stay a failure. */
/* Boot 2 (item 20): the latched record's process, so the next boot says
 * which process a drop or the one exit marked: its owner pid (as
 * AgxwProcessOwnerPidLocked reads it) and its create flags; 0 and
 * 0xffffffff for no process (the paging process, or one not found).
 * DeviceLock held. */
static VOID AgxwPagingLatchProcessLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    PAGXW_PROCESS process;
    LONG pid = 0;
    LONG flags = (LONG)0xffffffffu;

    for (process = Adapter->ProcessList; Process != NULL && process != NULL; process = process->Next) {
        if ((HANDLE)process == Process && process->Magic == AGXW_PROCESS_MAGIC &&
            process->Adapter == Adapter) {
            pid = (LONG)(ULONG)(ULONG_PTR)process->OwnerProcessId;
            flags = (LONG)process->Flags;
            break;
        }
    }
    (VOID)InterlockedExchange(&Adapter->PagingFailureLatchedProcessId, pid);
    (VOID)InterlockedExchange(&Adapter->PagingFailureLatchedProcessFlags, flags);
}

static NTSTATUS AgxwUpdatePageTableDropLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    NTSTATUS InternalStatus)
{
    LONG detail = InterlockedCompareExchange(&Adapter->PagingFailureDetail, 0, 0);
    UINT flags = AgxwUpdateFlagsValue(&Update->Flags);
    uint64_t va = (uint64_t)Update->FirstPteVirtualAddress;
    BOOLEAN hardware_skipped = FALSE;
    LONG process_count;
    LONG adapter_count;

    if (!AgxwUpdateDroppableLocked(Adapter, Update, InternalStatus, detail))
        return InternalStatus;
    if (!NT_SUCCESS(AgxwUpdatePageTableInvalidateLocked(Adapter, Update, &hardware_skipped))) {
        /* Nowhere to write the invalidation: keep the failure (D11). */
        (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, detail);
        return InternalStatus;
    }
    (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, detail);
    process_count = AgxwProcessNoteDroppedUpdateLocked(
        Adapter, Update->hProcess, va, (ULONG)detail,
        (ULONG)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel, flags);
    adapter_count = InterlockedIncrement(&Adapter->PagingDroppedUpdates);
    if (InterlockedCompareExchange(&Adapter->PagingFailureLatched, 0, 0) == 0) {
        /* The first-failure record: this drop's exact shape (C), and the
         * process it marked (boot 2, item 20). */
        AgxwCaptureUpdate(Adapter, Update, TRUE);
        AgxwPagingLatchProcessLocked(Adapter, Update->hProcess);
        (VOID)InterlockedExchange(&Adapter->PagingFailureStatus, (LONG)InternalStatus);
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureOperation, (LONG)DXGK_OPERATION_UPDATE_PAGE_TABLE);
        (VOID)InterlockedExchange(&Adapter->PagingFailureLatchedDetail, detail);
        (VOID)InterlockedExchange(&Adapter->PagingFailureLatched, 1);
        (VOID)InterlockedExchange(&Adapter->PagingRecordPersistPending, 1);
    } else {
        (VOID)InterlockedOr(
            &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
        if (adapter_count <= 16 || (adapter_count & (adapter_count - 1)) == 0)
            (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    }
    if (detail == AGXW_UPDATE_DETAIL_SP_NOT_REPEATING ||
        detail == AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS ||
        detail == AGXW_UPDATE_DETAIL_SP_MIXED ||
        detail == AGXW_UPDATE_DETAIL_SP_USE64K) {
        /* Evidence that VidMm's encoding is not the inferred repeat. */
        (VOID)InterlockedOr(&Adapter->PagingSinglePageVerdict, 0x8);
        (VOID)InterlockedOr(
            &Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_SINGLE_PAGE);
    }
    AgxwG17RenderNoteDroppedLocked(
        Adapter, Update->hProcess,
        agxw_g17_ddi_drop_where(
            (uint32_t)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel,
            flags, (uint32_t)detail, (uint32_t)process_count),
        InternalStatus,
        agxw_g17_ddi_drop_detail(
            va, Update->NumPageTableEntries, Update->DriverProtection,
            Update->hAllocation != NULL, hardware_skipped,
            (Update->DriverProtection & AGXW_VAPROT_SINGLE_PAGE) != 0u),
        adapter_count);
    return STATUS_SUCCESS;
}

/* Part 8 ((c), (d)): the class of an UPDATE refusal that took the one exit,
 * the index of its counter in PagingNotEstablished. */
#define AGXW_NOT_ESTABLISHED_CLASS_INITIAL_PTE 0u
#define AGXW_NOT_ESTABLISHED_CLASS_SPAN 1u
#define AGXW_NOT_ESTABLISHED_CLASS_VA 2u
#define AGXW_NOT_ESTABLISHED_CLASS_LEAF 3u           /* leaf preparation and semantics */
#define AGXW_NOT_ESTABLISHED_CLASS_TABLE 4u          /* table preparation (18, 180-189) */
#define AGXW_NOT_ESTABLISHED_CLASS_SHADOW 5u         /* no twin, staging */
#define AGXW_NOT_ESTABLISHED_CLASS_CHILD_SHADOW 6u
#define AGXW_NOT_ESTABLISHED_CLASS_INITIAL_ENCODE 7u
#define AGXW_NOT_ESTABLISHED_CLASS_OWNER 8u          /* twin ownership (191-196) */
#define AGXW_NOT_ESTABLISHED_CLASS_PARTIAL 9u        /* PARTIAL_LIVE */
#define AGXW_NOT_ESTABLISHED_CLASS_ALLOCATION 10u
#define AGXW_NOT_ESTABLISHED_CLASS_OTHER 11u

static ULONG AgxwNotEstablishedClass(LONG Detail)
{
    switch (Detail) {
    case AGXW_UPDATE_DETAIL_INITIAL_PTE: return AGXW_NOT_ESTABLISHED_CLASS_INITIAL_PTE;
    case AGXW_UPDATE_DETAIL_SPAN: return AGXW_NOT_ESTABLISHED_CLASS_SPAN;
    case AGXW_UPDATE_DETAIL_VA: return AGXW_NOT_ESTABLISHED_CLASS_VA;
    case AGXW_UPDATE_DETAIL_PROTECTION:
    case AGXW_UPDATE_DETAIL_PARTIAL_CLEAR:
    case AGXW_UPDATE_DETAIL_LEAF_64K:
    case AGXW_UPDATE_DETAIL_LEAF_4K:
    case AGXW_UPDATE_DETAIL_SP_USE64K:
    case AGXW_UPDATE_DETAIL_SP_MIXED:
    case AGXW_UPDATE_DETAIL_SP_NOT_REPEATING:
    case AGXW_UPDATE_DETAIL_SP_NOT_CONTIGUOUS:
    case AGXW_UPDATE_DETAIL_SP_WRITABLE:
    case AGXW_UPDATE_DETAIL_TABLE_AS_DATA:
    case AGXW_PAGING_DETAIL_SHARED_REQUIRES_DIRECT:
    case 183:
        return AGXW_NOT_ESTABLISHED_CLASS_LEAF;
    case AGXW_UPDATE_DETAIL_TABLE: return AGXW_NOT_ESTABLISHED_CLASS_TABLE;
    case AGXW_UPDATE_DETAIL_SHADOW:
    case AGXW_UPDATE_DETAIL_STAGING:
        return AGXW_NOT_ESTABLISHED_CLASS_SHADOW;
    case AGXW_UPDATE_DETAIL_CHILD_SHADOW: return AGXW_NOT_ESTABLISHED_CLASS_CHILD_SHADOW;
    case AGXW_UPDATE_DETAIL_INITIAL_ENCODE: return AGXW_NOT_ESTABLISHED_CLASS_INITIAL_ENCODE;
    case AGXW_UPDATE_DETAIL_PARTIAL_LIVE: return AGXW_NOT_ESTABLISHED_CLASS_PARTIAL;
    case AGXW_UPDATE_DETAIL_ALLOCATION:
    case AGXW_UPDATE_DETAIL_ALLOCATION_RANGE:
        return AGXW_NOT_ESTABLISHED_CLASS_ALLOCATION;
    default:
        if (Detail >= 161 && Detail <= 179)
            return AGXW_NOT_ESTABLISHED_CLASS_LEAF;
        if (Detail >= 180 && Detail <= 189)
            return AGXW_NOT_ESTABLISHED_CLASS_TABLE;
        if (Detail >= 191 && Detail <= 196)
            return AGXW_NOT_ESTABLISHED_CLASS_OWNER;
        return AGXW_NOT_ESTABLISHED_CLASS_OTHER;
    }
}

/* Part 8 ((c), (d); the coordinator's one exit). An UPDATE the driver
 * refused and the drop above keeps (a directory level, the system process,
 * a detail the drop keeps), where the code cannot show the request
 * impossible: the request succeeds; the entries it touches are written
 * invalid in the twin and in VidMm's page where they can be placed
 * (AgxwUpdatePageTableInvalidateLocked), so a later VIRTUAL op finds no
 * leaf there and takes the backing path; the refusal is counted by its
 * class (PagingNotEstablished, PagingNotEstablishedLastDetail), latched as
 * the first-failure record if none is, and journalled (rule C detail 35);
 * and the process that owns the tables is marked. The paging process (the
 * system process, hProcess NULL, or a system-flagged one) stops there when
 * its entries were written invalid, counted in PagingSystemNotEstablished,
 * with no GPU off (the coordinator's ruling 1; where nothing could be
 * placed, the off, as before): the GPU walks no system process's tables, the VIRTUAL op plans
 * from the allocation's own ledger (rows T3-T8 decide when content is at
 * stake), and the one other reader, COPY, takes the off itself when a range
 * finds no twin after such a hole. A process that is gone (our bookkeeping
 * broken) takes the adapter dead by the confirmed-off path; an off not
 * confirmed is the one stop left (198). Kept as refusals, because the code shows them impossible or they
 * are that stop (FAILURE-MODES-178-paging.md U4): HEADER, PROCESS, FLAGS and
 * 64K_LEVEL; the level-2 root preflight (INVALID_DEVICE_STATE with no
 * detail); 198 (the GPU off not confirmed); a device not ready; the shadow-writer retry (DEVICE_BUSY).
 * G17 only: the legacy backend keeps its refusals. DeviceLock held. */
static NTSTATUS AgxwUpdatePageTableNotEstablishedLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    NTSTATUS InternalStatus)
{
    LONG detail = InterlockedCompareExchange(&Adapter->PagingFailureDetail, 0, 0);
    BOOLEAN hardware_skipped = FALSE;
    BOOLEAN placed;
    BOOLEAN markable;
    BOOLEAN paging;
    UINT flags;
    ULONG cls;

    if (!AgxwUsesAgx3Backend(Adapter) || Update == NULL || NT_SUCCESS(InternalStatus) ||
        InternalStatus == STATUS_DEVICE_BUSY || InternalStatus == STATUS_DEVICE_NOT_READY ||
        detail == AGXW_UPDATE_DETAIL_HEADER || detail == AGXW_UPDATE_DETAIL_PROCESS ||
        detail == AGXW_UPDATE_DETAIL_FLAGS || detail == AGXW_UPDATE_DETAIL_64K_LEVEL ||
        detail == (LONG)AGXW_PAGING_DETAIL_GPU_OFF_UNCONFIRMED ||
        (Update->PageTableLevel == 2u && detail == AGXW_UPDATE_DETAIL_NONE &&
         InternalStatus == STATUS_INVALID_DEVICE_STATE))
        return InternalStatus;
    flags = AgxwUpdateFlagsValue(&Update->Flags);
    cls = AgxwNotEstablishedClass(detail);
    (VOID)InterlockedIncrement(&Adapter->PagingNotEstablished[cls]);
    (VOID)InterlockedExchange(&Adapter->PagingNotEstablishedLastDetail, detail);
    placed = NT_SUCCESS(AgxwUpdatePageTableInvalidateLocked(Adapter, Update, &hardware_skipped));
    (VOID)InterlockedExchange(&Adapter->PagingFailureDetail, detail);
    markable = AgxwG17RenderGuardedProcessLocked(Adapter, Update->hProcess);
    paging = !markable &&
             (Update->hProcess == NULL || AgxwProcessHandleValid(Adapter, Update->hProcess));
    if (InterlockedCompareExchange(&Adapter->PagingFailureLatched, 0, 0) == 0) {
        AgxwCaptureUpdate(Adapter, Update, TRUE);
        AgxwPagingLatchProcessLocked(Adapter, Update->hProcess);
        (VOID)InterlockedExchange(&Adapter->PagingFailureStatus, (LONG)InternalStatus);
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureOperation, (LONG)DXGK_OPERATION_UPDATE_PAGE_TABLE);
        (VOID)InterlockedExchange(&Adapter->PagingFailureLatchedDetail, detail);
        (VOID)InterlockedExchange(&Adapter->PagingFailureLatched, 1);
        (VOID)InterlockedExchange(&Adapter->PagingRecordPersistPending, 1);
    }
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                        AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
    (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
    AgxwG17RenderJournal(
        Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, InternalStatus,
        agxw_g17_ddi_drop_where(
            (uint32_t)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel, flags,
            AGXW_RULE_C_DETAIL_UPDATE_NOT_ESTABLISHED,
            cls | (placed ? 0x10u : 0u) | (markable ? 0x20u : 0u) | (paging ? 0x40u : 0u)),
        agxw_g17_ddi_drop_detail(
            (uint64_t)Update->FirstPteVirtualAddress, Update->NumPageTableEntries,
            Update->DriverProtection, Update->hAllocation != NULL, hardware_skipped,
            (Update->DriverProtection & AGXW_VAPROT_SINGLE_PAGE) != 0u));
    if (markable) {
        (VOID)AgxwProcessNoteDroppedUpdateLocked(
            Adapter, Update->hProcess, (uint64_t)Update->FirstPteVirtualAddress, (ULONG)detail,
            (ULONG)DXGK_OPERATION_UPDATE_PAGE_TABLE, Update->PageTableLevel, flags);
        return STATUS_SUCCESS;
    }
    /* The review of ruling 1: no off only where the entries were written
     * invalid; otherwise the paging process's old entries stay live. */
    if (paging && placed) {
        (VOID)InterlockedIncrement(&Adapter->PagingSystemNotEstablished);
        return STATUS_SUCCESS;
    }
    return AgxwPagingGpuOffLocked(Adapter, (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE);
}

/* Part 4: the GPU off (the coordinator's decision; FAILURE-MODES C59-C66),
 * the forced path for every class A user on the GPU side past its bound, on
 * the G17 backend: the busy owner of a map or unmap (ruling 2) and the
 * shadow-writer gate's GPU work (detail 185). In order:
 *   1. poison: no new GPU work is accepted (PagingPoisoned: every submit is
 *      refused), and the session starts no new mailbox traffic (the first act
 *      of step 2 closes its runtime services);
 *   2. the firmware stopped on both roles, confirmed by the retained stop's
 *      readback (agxw_g17_boot_stop_retained's);
 *   3. GFX, then GPX, OFF, each confirmed by PS_ACTUAL, bounded;
 *   4. the adapter dead until reboot (G17GpuOff): every register, mailbox
 *      and TLB access sits behind it. Only now does the waiting request go
 *      through its normal path.
 * Steps 2-4 are AgxwG17SessionGpuOffLocked. If step 2 or 3 is not confirmed
 * within its bound nothing is applied and the request fails: "could not
 * confirm the GPU off", fatal by design (REFUSALS-FATAL.md), journalled with
 * the step and the last values read. That is the only stop left on this
 * path. STATUS_SUCCESS once the adapter is dead (at once if it was already).
 * DeviceLock held, PASSIVE: every runtime user of the session is held out. */
NTSTATUS AgxwPagingGpuOffLocked(PAGXW_ADAPTER Adapter, UINT Operation)
{
    ULONG step = 0u;
    ULONG64 last = 0u;
    NTSTATUS status;

    if (AgxwPagingGpuDeadLocked(Adapter))
        return STATUS_SUCCESS;
    /* 1. */
    (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
    KeMemoryBarrier();
    /* 2-4. */
    status = AgxwG17SessionGpuOffLocked(Adapter, &step, &last);
    if (NT_SUCCESS(status)) {
        (VOID)InterlockedIncrement(&Adapter->PagingGpuOffs);
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_PART8);
        (VOID)InterlockedExchange(&Adapter->PagingEvidenceFlush, 1);
        return STATUS_SUCCESS;
    }
    (VOID)InterlockedIncrement(&Adapter->PagingGpuOffFailures);
    (VOID)InterlockedExchange(
        &Adapter->PagingFailureDetail, (LONG)AGXW_PAGING_DETAIL_GPU_OFF_UNCONFIRMED);
    AgxwG17RenderJournal(
        Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED,
        STATUS_INVALID_DEVICE_STATE,
        agxw_g17_ddi_drop_where(Operation, 0u, step, AGXW_RULE_C_DETAIL_GPU_OFF_UNCONFIRMED, 0u),
        last);
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
    return STATUS_INVALID_DEVICE_STATE;
}

/* The shadow-writer gate held past its bound, or its holder still there
 * after the gate's wait: on G17 the GPU off, then the UPDATE through its
 * normal path (the writer check passes on a dead adapter: no GPU work can
 * exist). Other backends keep the refusal (185). DeviceLock held. */
static NTSTATUS AgxwUpdatePageTablePastBoundLocked(
    PAGXW_ADAPTER Adapter, const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update,
    NTSTATUS Refusal)
{
    NTSTATUS status;

    if (!AgxwUsesAgx3Backend(Adapter))
        return Refusal;
    status = AgxwPagingGpuOffLocked(Adapter, (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE);
    if (!NT_SUCCESS(status))
        return status;
    return AgxwUpdatePageTable(Adapter, Update);
}

/* ---- Part 3, step 3: VIRTUAL_TRANSFER and VIRTUAL_FILL of an aperture
 * allocation, as CPU work through the aperture pages (FAILURE-MODES C32-C37).
 * They are class B users: the whole operation is one DeviceLock critical
 * section with no wait on the GPU or on Windows, and the allocation's revoked
 * mark is looked at before every 16 KiB chunk. ---------------------------- */

/* The walk's reader: a 64-bit word of a live twin, by hardware address, and
 * nothing else (the same authority as the resolver's TABLE answers). The
 * last twins read are kept, since a range walks the same three tables. */
typedef struct _AGXW_TWIN_READER {
    PAGXW_ADAPTER Adapter;
    PAGXW_PAGE_TABLE_SHADOW Recent[3];
    ULONG Next;
} AGXW_TWIN_READER, *PAGXW_TWIN_READER;

static int AgxwTwinRead64(void *Context, uint64_t PhysicalAddress, uint64_t *Value)
{
    PAGXW_TWIN_READER reader = (PAGXW_TWIN_READER)Context;
    uint64_t base = PhysicalAddress & ~(uint64_t)(AGXW_PAGE_SIZE - 1u);
    uint64_t offset = PhysicalAddress & (AGXW_PAGE_SIZE - 1u);
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    ULONG index;

    if (reader == NULL || Value == NULL || (offset & 7u) != 0u)
        return -1;
    for (index = 0u; index < RTL_NUMBER_OF(reader->Recent); index++) {
        PAGXW_PAGE_TABLE_SHADOW recent = reader->Recent[index];

        if (recent != NULL && recent->InUse &&
            (uint64_t)recent->HardwarePhysicalAddress.QuadPart == base)
            shadow = recent;
    }
    for (index = 0u; shadow == NULL && reader->Adapter->PageTableShadows != NULL &&
                     index < reader->Adapter->PageTableShadowCapacity; index++) {
        PAGXW_PAGE_TABLE_SHADOW candidate = &reader->Adapter->PageTableShadows[index];

        if (candidate->InUse && candidate->HardwareCpuAddress != NULL &&
            (uint64_t)candidate->HardwarePhysicalAddress.QuadPart == base) {
            shadow = candidate;
            reader->Recent[reader->Next] = shadow;
            reader->Next = (reader->Next + 1u) % RTL_NUMBER_OF(reader->Recent);
        }
    }
    if (shadow == NULL || shadow->HardwareCpuAddress == NULL)
        return -1;
    *Value = (uint64_t)((volatile LONG64 *)shadow->HardwareCpuAddress)[offset / sizeof(uint64_t)];
    return 0;
}

/* The 16 KiB frame the paging process's tables give the page at PageVa,
 * with Permissions; FALSE when they give none. */
static BOOLEAN AgxwVirtualPageFrameLocked(
    PAGXW_ADAPTER Adapter, PAGXW_TWIN_READER Reader, uint64_t Root,
    uint64_t PageVa, uint8_t Permissions, uint64_t *Frame)
{
    uint64_t physical = 0u;
    uint64_t leaf = 0u;

    *Frame = 0u;
    if (ntasi_agx_uat_walk_root(&AgxwHardwareProfile(Adapter)->uat, AgxwTwinRead64, Reader,
                                Root, PageVa, &physical, &leaf) != NTASI_AGX_UAT_OK ||
        physical == 0u || physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (physical & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u ||
        (ntasi_agx_uat_perm_gpu(leaf) & Permissions) != Permissions)
        return FALSE;
    *Frame = physical >> NTASI_AGX_UAT_PAGE_BITS;
    return TRUE;
}

/* The operation left the pages alone (the revoked mark, a range under
 * revocation): counted and journalled; Windows gets success (R0). */
static NTSTATUS AgxwVirtualApertureLeftLocked(
    PAGXW_ADAPTER Adapter, UINT Operation, uint64_t Va, uint64_t Size)
{
    LONG count = InterlockedIncrement(&Adapter->PagingVirtualOpsLeft);

    if (count <= 16 || (count & (count - 1)) == 0)
        AgxwG17RenderJournal(
            Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
            agxw_g17_ddi_drop_where(Operation, 0u, 0u, AGXW_RULE_C_DETAIL_VIRTUAL_LEFT, 0u),
            agxw_g17_ddi_drop_detail(Va, (uint32_t)(Size / NTASI_AGX_UAT_PAGE_SIZE), 0u, 1, 0, 0));
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
    return STATUS_SUCCESS;
}

/* ---- Part 8 (b): one aperture VIRTUAL_TRANSFER or VIRTUAL_FILL, in two
 * phases (the coordinator's shape). The table of outcomes, one case per row,
 * is "The VIRTUAL op in two phases" in FAILURE-MODES-178-paging.md.
 *
 * Phase 1 moves no byte. It resolves the whole range into a plan and decides
 * the outcome from the plan alone:
 *   - per 16 KiB page of the op: established (the paging process's tables
 *     give each side a leaf, a write leaf for the destination and a read
 *     leaf for a transfer's source, whose frame's four 4 KiB parts are
 *     mapped now, none under revocation, all by live ledger entries of the
 *     op's own allocation, and the allocation not revoked), or not: no leaf,
 *     not owned, not backed;
 *   - per 4 KiB piece of the allocation in a page that is not established,
 *     looked up only through that allocation's own live ledger entries: live,
 *     not live (not the allocation's now: nothing of it can leak there), or
 *     live but not writable (the allocation does not resolve).
 * The outcomes:
 *   - refused before any byte, both backends, as before: arithmetic
 *     overflow, no destination, a range past the scratch (T11a). On G17 a
 *     range past the allocation's size is planned (T11b), an op out of the
 *     16 KiB phase uses no leaf (T11c), and a transfer through its leaves
 *     whose chunk writes what another chunk reads is zero-and-mark (T11d);
 *     the legacy backend refuses those three as before (T11L);
 *   - the legacy backend keeps its old outcomes, every check made as here:
 *     an allocation that does not resolve, no root and a walk that fails are
 *     refused; any other page not established leaves the op (success, no
 *     byte); every page established is done through the leaves, and a chunk
 *     that fails returns its status (T12-T14);
 *   - G17, zero-and-mark when a piece cannot be written, or a TRANSFER has a
 *     live piece in a page not established: every live piece zero through
 *     the allocation's own backing, and the content's owner marked; with
 *     nobody to mark, the adapter dead by the confirmed-off path (T6-T8);
 *   - G17, otherwise done: established pages through their leaves, a FILL's
 *     live pieces through the backing with its pattern, pieces not live
 *     nothing (T1-T5).
 * Phase 2 executes the plan. On G17 every frame copy and fill maps into a
 * window reserved at adapter start, so a chunk's mapping cannot fail after
 * the first byte. A write that fails anyway is zeroed where it can be,
 * counted, and the op ends marked (T9, T10).
 *
 * DeviceLock is held exclusive throughout, at PASSIVE, with no wait, so the
 * plan cannot change between the phases. The frame scratch is the revoke's. */
typedef enum _AGXW_VIRTUAL_PAGE {
    AgxwVirtualPageEstablished = 0,
    AgxwVirtualPageNoLeaf,
    AgxwVirtualPageNotOwned,
    AgxwVirtualPageNotBacked
} AGXW_VIRTUAL_PAGE;

typedef struct _AGXW_VIRTUAL_OP {
    PAGXW_ADAPTER Adapter;
    HANDLE Allocation;
    uint64_t Stamp;         /* the allocation's stamp now (point 2(a)) */
    BOOLEAN Transfer;
    BOOLEAN Resolved;       /* the allocation's paging plan */
    BOOLEAN Rooted;         /* the paging process's published root */
    uint64_t Root;
    uint64_t Offset;        /* the range in the allocation */
    uint64_t Size;
    uint64_t InPage;        /* Offset within its 16 KiB page */
    uint64_t SourceVa;
    uint64_t DestinationVa;
    AGXW_TWIN_READER Reader;
    uint64_t *Frames;       /* every side's frame: sorted, unique, marked */
    ULONG FrameCount;
} AGXW_VIRTUAL_OP, *PAGXW_VIRTUAL_OP;

/* The plan of the op's page Page: established, with its frames, or why
 * not. */
static AGXW_VIRTUAL_PAGE AgxwVirtualOpPageLocked(
    PAGXW_VIRTUAL_OP Op, uint64_t Page, uint64_t *Destination, uint64_t *Source)
{
    ULONG side;

    *Destination = 0u;
    *Source = 0u;
    for (side = 0u; side < (Op->Transfer ? 2u : 1u); side++) {
        uint64_t *frame = side == 0u ? Destination : Source;
        LONG at;

        if (!Op->Rooted ||
            !AgxwVirtualPageFrameLocked(
                Op->Adapter, &Op->Reader, Op->Root,
                (side == 0u ? Op->DestinationVa : Op->SourceVa) - Op->InPage +
                    Page * NTASI_AGX_UAT_PAGE_SIZE,
                side == 0u ? NTASI_AGX_UAT_PERM_W : NTASI_AGX_UAT_PERM_R, frame))
            return AgxwVirtualPageNoLeaf;
        at = AgxwTwinBuildFrameIndex(Op->Frames, Op->FrameCount, *frame);
        if (at < 0 ||
            (Op->Frames[at] & AGXW_TWIN_BUILD_ALL_PARTS) != AGXW_TWIN_BUILD_ALL_PARTS ||
            (Op->Frames[at] & AGXW_TWIN_BUILD_REVOKING) != 0u)
            return AgxwVirtualPageNotBacked;
        if ((Op->Frames[at] & AGXW_TWIN_BUILD_OWNED_PARTS) != AGXW_TWIN_BUILD_OWNED_PARTS)
            return AgxwVirtualPageNotOwned;
    }
    if (AgxwAllocationBackingRevokedLocked(Op->Adapter, Op->Allocation))
        return AgxwVirtualPageNotBacked;
    return AgxwVirtualPageEstablished;
}

/* The allocation's page Piece (bytes [From, To) of it), looked up only
 * through its own live, non-dummy ledger entries, placed by each entry's
 * AllocationPageOffset and never by a search for a frame. TRUE when it is
 * live: an entry maps it now, the PFN is valid, none under the display's
 * revocation, and the allocation not revoked. With Write, every live mapping
 * of it gets Pattern (byte k of the op is Pattern's byte k & 3; 0 for
 * zeros). A write that fails is counted, retried with zeros, and *Failed
 * set. An allocation that does not resolve is never written. */
static BOOLEAN AgxwVirtualOpPieceLocked(
    PAGXW_VIRTUAL_OP Op, uint64_t Piece, uint64_t From, uint64_t To,
    BOOLEAN Write, UINT Pattern, BOOLEAN *Failed)
{
    PAGXW_ADAPTER adapter = Op->Adapter;
    const uint64_t phase = Piece * PAGE_SIZE + From - Op->Offset;
    BOOLEAN live = FALSE;
    ULONG index;

    if (Op->Allocation == NULL || AgxwAllocationBackingRevokedLocked(adapter, Op->Allocation))
        return FALSE;
    for (index = 0u; index < adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &adapter->ApertureMappings[index];
        SIZE_T aperture_page;
        PFN_NUMBER pfn;
        uint64_t physical;
        uint64_t frame;

        if (!mapping->InUse || mapping->Dummy ||
            !AgxwMappingIsAllocationLocked(adapter, mapping, Op->Allocation, Op->Stamp) ||
            Piece < (uint64_t)mapping->AllocationPageOffset ||
            Piece - (uint64_t)mapping->AllocationPageOffset >= (uint64_t)mapping->NumberOfPages)
            continue;
        aperture_page = mapping->OffsetInPages + (SIZE_T)(Piece - (uint64_t)mapping->AllocationPageOffset);
        if (aperture_page >= adapter->AperturePageCount ||
            (InterlockedCompareExchange(&adapter->DisplayRevokeActive, 0, 0) != 0 &&
             aperture_page >= adapter->DisplayRevokeFirstPage &&
             aperture_page - adapter->DisplayRevokeFirstPage < adapter->DisplayRevokePages))
            continue;
        pfn = adapter->AperturePagePfns[aperture_page];
        if (pfn == AGXW_APERTURE_INVALID_PFN)
            continue;
        live = TRUE;
        if (!Write || !Op->Resolved)
            continue;
        physical = (uint64_t)pfn << PAGE_SHIFT;
        frame = physical & ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u);
        if (!NT_SUCCESS(AgxwMemoryPagingFrameFillLocked(
                adapter, Op->Allocation, frame, (SIZE_T)(physical - frame + From),
                (SIZE_T)(To - From), Pattern, phase))) {
            (VOID)InterlockedIncrement(&adapter->PagingVirtualWriteFailures);
            *Failed = TRUE;
            (VOID)AgxwMemoryPagingFrameFillLocked(
                adapter, Op->Allocation, frame, (SIZE_T)(physical - frame + From),
                (SIZE_T)(To - From), 0u, 0u);
        }
    }
    return live;
}

/* The pieces of the op's page Page, through AgxwVirtualOpPieceLocked:
 * counted (phase 1) or written (phase 2). */
static VOID AgxwVirtualOpPagePiecesLocked(
    PAGXW_VIRTUAL_OP Op, uint64_t Page, BOOLEAN Write, UINT Pattern,
    ULONG *Live, ULONG *NotLive, ULONG *Unwritable, BOOLEAN *Failed)
{
    const uint64_t start = Op->Offset - Op->InPage + Page * NTASI_AGX_UAT_PAGE_SIZE;
    const uint64_t low = start > Op->Offset ? start : Op->Offset;
    const uint64_t high = Op->Offset + Op->Size - start < NTASI_AGX_UAT_PAGE_SIZE
                              ? Op->Offset + Op->Size : start + NTASI_AGX_UAT_PAGE_SIZE;
    uint64_t piece;

    for (piece = low / PAGE_SIZE; piece <= (high - 1u) / PAGE_SIZE; piece++) {
        const uint64_t from = low > piece * PAGE_SIZE ? low - piece * PAGE_SIZE : 0u;
        const uint64_t to = high - piece * PAGE_SIZE < PAGE_SIZE ? high - piece * PAGE_SIZE : PAGE_SIZE;

        if (!AgxwVirtualOpPieceLocked(Op, piece, from, to, Write, Pattern, Failed))
            (*NotLive)++;
        else if (Op->Resolved)
            (*Live)++;
        else
            (*Unwritable)++;
    }
}

/* Part 8 (V1): which 4 KiB parts of the sorted, unique frames the
 * allocation itself maps now: every page of its live, non-dummy ledger
 * entries. DeviceLock held. */
static VOID AgxwApertureFramesMarkOwnedLocked(
    PAGXW_ADAPTER Adapter, uint64_t *Frames, ULONG Count, HANDLE Allocation, uint64_t Stamp)
{
    ULONG index;

    for (index = 0u; Allocation != NULL && index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];
        SIZE_T page;

        if (!mapping->InUse || mapping->Dummy ||
            !AgxwMappingIsAllocationLocked(Adapter, mapping, Allocation, Stamp) ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages > Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        for (page = mapping->OffsetInPages; page < mapping->OffsetInPages + mapping->NumberOfPages; page++) {
            PFN_NUMBER pfn = Adapter->AperturePagePfns[page];
            LONG at;

            if (pfn == AGXW_APERTURE_INVALID_PFN)
                continue;
            at = AgxwTwinBuildFrameIndex(Frames, Count,
                                         ((uint64_t)pfn << PAGE_SHIFT) >> NTASI_AGX_UAT_PAGE_BITS);
            if (at >= 0)
                Frames[at] |= UINT64_C(1) << (52u + (uint32_t)(pfn & 3u));
        }
    }
}

/* Part 8 (the coordinator's ruling 2): which of the sorted, unique frames
 * another allocation maps now (some part in a live, non-dummy ledger entry
 * of a different allocation), and which an allocationless mapping does.
 * For the count of T6's premise only. DeviceLock held. */
static VOID AgxwApertureFramesMarkMappersLocked(
    PAGXW_ADAPTER Adapter, uint64_t *Frames, ULONG Count, HANDLE Allocation, uint64_t Stamp)
{
    ULONG index;

    for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];
        SIZE_T page;

        /* A destroyed allocation's entry with the same handle is another
         * allocation's (point 2(a)). */
        if (!mapping->InUse || mapping->Dummy ||
            AgxwMappingIsAllocationLocked(Adapter, mapping, Allocation, Stamp) ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages > Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        for (page = mapping->OffsetInPages; page < mapping->OffsetInPages + mapping->NumberOfPages; page++) {
            PFN_NUMBER pfn = Adapter->AperturePagePfns[page];
            LONG at;

            if (pfn == AGXW_APERTURE_INVALID_PFN)
                continue;
            at = AgxwTwinBuildFrameIndex(Frames, Count,
                                         ((uint64_t)pfn << PAGE_SHIFT) >> NTASI_AGX_UAT_PAGE_BITS);
            if (at >= 0)
                Frames[at] |= mapping->Allocation != NULL ? AGXW_TWIN_BUILD_OTHER_ALLOCATION
                                                          : AGXW_TWIN_BUILD_ALLOCATIONLESS;
        }
    }
}

/* Part 8 (V1-V4): the owner of an allocation's content, its device's
 * process, from a live ledger entry of it; NULL when none names one. N3:
 * the process recorded at MAP, found in the adapter's process list by
 * value, never the device read through its handle (it may be destroyed
 * while the allocation lives). The review of 524c583e: with its ordinal
 * recorded at MAP too (AgxwProcessOrdinalLocked: found by value, then its
 * never-reused DirectBindingGeneration), so a new process created at a
 * destroyed one's address never matches; then there is no live owner. */
static HANDLE AgxwAllocationContentOwnerLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation)
{
    const uint64_t stamp = AgxwAllocationStampLocked(Adapter, Allocation);
    ULONG index;

    for (index = 0u; Allocation != NULL && index < Adapter->ApertureMappingCount; index++) {
        PAGXW_APERTURE_MAPPING mapping = &Adapter->ApertureMappings[index];

        if (mapping->InUse && !mapping->Dummy &&
            AgxwMappingIsAllocationLocked(Adapter, mapping, Allocation, stamp) &&
            mapping->OwnerProcess != NULL && mapping->OwnerProcessOrdinal != 0u &&
            AgxwProcessOrdinalLocked(Adapter, mapping->OwnerProcess) == mapping->OwnerProcessOrdinal)
            return mapping->OwnerProcess;
    }
    return NULL;
}

/* Part 8 (the coordinator's ruling 2): for a page not established, each
 * side whose frame is not established for the op's allocation (not mapped
 * now, under revocation, or not all its own), by what maps it: bit
 * side * 3 + kind of *Seen, kind 0 another allocation, 1 an allocationless
 * mapping, 2 nothing live. A side the tables give no leaf is not counted
 * here (PagingVirtualNoLeaf). */
static VOID AgxwVirtualOpPageMappersLocked(PAGXW_VIRTUAL_OP Op, uint64_t Page, ULONG *Seen)
{
    ULONG side;

    for (side = 0u; Op->Rooted && side < (Op->Transfer ? 2u : 1u); side++) {
        uint64_t frame;
        uint64_t marks;
        LONG at;

        if (!AgxwVirtualPageFrameLocked(
                Op->Adapter, &Op->Reader, Op->Root,
                (side == 0u ? Op->DestinationVa : Op->SourceVa) - Op->InPage + Page * NTASI_AGX_UAT_PAGE_SIZE,
                side == 0u ? NTASI_AGX_UAT_PERM_W : NTASI_AGX_UAT_PERM_R, &frame))
            continue;
        at = AgxwTwinBuildFrameIndex(Op->Frames, Op->FrameCount, frame);
        marks = at >= 0 ? Op->Frames[at] : 0u;
        if ((marks & AGXW_TWIN_BUILD_ALL_PARTS) == AGXW_TWIN_BUILD_ALL_PARTS &&
            (marks & AGXW_TWIN_BUILD_REVOKING) == 0u &&
            (marks & AGXW_TWIN_BUILD_OWNED_PARTS) == AGXW_TWIN_BUILD_OWNED_PARTS)
            continue;
        *Seen |= 1u << (side * 3u + ((marks & AGXW_TWIN_BUILD_OTHER_ALLOCATION) != 0u ? 0u
                                     : (marks & AGXW_TWIN_BUILD_ALLOCATIONLESS) != 0u ? 1u : 2u));
    }
}

/* The op (see the head of this part). Process is the paging process, NULL
 * when the request names none; SourceVa is 0 for a FILL. */
static NTSTATUS AgxwVirtualApertureOpLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process, HANDLE Allocation, UINT Operation,
    uint64_t Offset, uint64_t Size, uint64_t SourceVa, uint64_t DestinationVa,
    UINT Pattern)
{
    const uint64_t page_size = NTASI_AGX_UAT_PAGE_SIZE;
    const uint64_t capacity = (uint64_t)(Adapter->AperturePageCount / 2u);
    const BOOLEAN g17 =
        AgxwUsesAgx3Backend(Adapter) ||
        AgxwHardwareProfile(Adapter)->id == AGXW_PROFILE_T6000_G13;
    struct agxw_allocation_plan plan;
    AGXW_VIRTUAL_OP op;
    uint64_t pages;
    uint64_t page;
    uint64_t frame;
    uint64_t destination;
    uint64_t source;
    ULONG count = 0u;
    ULONG established = 0u;
    ULONG no_leaf = 0u;
    ULONG not_owned = 0u;
    ULONG live = 0u;
    ULONG not_live = 0u;
    ULONG unwritable = 0u;
    ULONG mappers = 0u;
    ULONG unused[3];
    BOOLEAN walk_failed = FALSE;
    BOOLEAN zero_and_mark;
    BOOLEAN failed = FALSE;
    BOOLEAN past;
    BOOLEAN out_of_phase;
    BOOLEAN overlap = FALSE;
    BOOLEAN merge_fill = FALSE;
    HANDLE owner;
    LONG left = 0;
    NTSTATUS status;

    if (Size == 0u)
        return STATUS_SUCCESS;
    RtlZeroMemory(&op, sizeof(op));
    op.Adapter = Adapter;
    op.Allocation = Allocation;
    op.Stamp = AgxwAllocationStampLocked(Adapter, Allocation);
    op.Transfer = SourceVa != 0u ? TRUE : FALSE;
    op.Offset = Offset;
    op.Size = Size;
    op.InPage = Offset & (page_size - 1u);
    op.SourceVa = SourceVa;
    op.DestinationVa = DestinationVa;
    op.Reader.Adapter = Adapter;
    op.Frames = Adapter->ApertureRevokeFrames;

    /* Phase 1a, the request. Refused before any byte, both backends, as
     * before (T11a, T12): arithmetic overflow and no destination (and the
     * scratch, below). An allocation that does not resolve is never walked,
     * so only the range's own bounds apply to it. */
    op.Resolved = AgxwGetAllocationPagingPlan(Adapter, Allocation, &plan);
    if (!op.Resolved && !g17)
        return STATUS_INVALID_HANDLE;
    if (Size > UINT64_MAX - page_size || Offset > UINT64_MAX - Size - page_size ||
        (op.Resolved &&
         (DestinationVa == 0u || DestinationVa > UINT64_MAX - Size - page_size ||
          (op.Transfer && SourceVa > UINT64_MAX - Size - page_size))))
        return STATUS_INVALID_ADDRESS;
    /* The coordinator's point 1. Microsoft's pages bound the op neither by
     * the allocation's size (the Size we report, plan.allocation_size) nor
     * by the 16 KiB phase of its addresses (DXGK_BUILDPAGINGBUFFER_
     * TRANSFERVIRTUAL, _FILLVIRTUAL). The legacy backend refuses both as
     * before (T11L). On G17 a range past the allocation is planned as usual,
     * its pieces past the allocation's entries not live (T11b), and an op
     * out of phase does not use its leaves: the plan works from the backing
     * (T11c). */
    past = op.Resolved && (Offset > plan.allocation_size || Size > plan.allocation_size - Offset);
    out_of_phase = op.Resolved &&
                   ((DestinationVa & (page_size - 1u)) != op.InPage ||
                    (op.Transfer && (SourceVa & (page_size - 1u)) != op.InPage));
    if (!g17 && (past || out_of_phase))
        return STATUS_INVALID_ADDRESS;
    if (past)
        (VOID)InterlockedIncrement(&Adapter->PagingVirtualPastAllocation);
    if (out_of_phase)
        (VOID)InterlockedIncrement(&Adapter->PagingVirtualPhaseMismatch);
    op.Rooted = op.Resolved && !out_of_phase && AgxwProcessPagingRootLocked(Adapter, Process, &op.Root);
    if (op.Resolved && !op.Rooted && !g17)
        return STATUS_INVALID_DEVICE_STATE;
    pages = (op.InPage + Size + page_size - 1u) / page_size;
    if (op.Frames == NULL || pages > capacity)
        return STATUS_INVALID_PARAMETER;

    /* Phase 1b: every side of every page walked once, and the frames marked
     * (their parts mapped now, under revocation, by this allocation). */
    for (page = 0u; op.Rooted && page < pages; page++) {
        ULONG side;

        for (side = 0u; side < (op.Transfer ? 2u : 1u); side++) {
            if (AgxwVirtualPageFrameLocked(
                    Adapter, &op.Reader, op.Root,
                    (side == 0u ? DestinationVa : SourceVa) - op.InPage + page * page_size,
                    side == 0u ? NTASI_AGX_UAT_PERM_W : NTASI_AGX_UAT_PERM_R, &frame))
                op.Frames[count++] = frame;
            else
                walk_failed = TRUE;
        }
    }
    if (walk_failed && !g17)
        return STATUS_INVALID_ADDRESS;
    op.FrameCount = AgxwFramesSortUnique(op.Frames, count);
    AgxwApertureFramesMarkLocked(Adapter, op.Frames, op.FrameCount);
    AgxwApertureFramesMarkOwnedLocked(Adapter, op.Frames, op.FrameCount, Allocation, op.Stamp);
    AgxwApertureFramesMarkMappersLocked(Adapter, op.Frames, op.FrameCount, Allocation, op.Stamp);

    /* Phase 1c, the plan: an established page needs nothing more (a
     * transfer's source frame is marked for the order check); every other
     * page's pieces are looked up through the backing. */
    for (page = 0u; page < pages; page++) {
        switch (AgxwVirtualOpPageLocked(&op, page, &destination, &source)) {
        case AgxwVirtualPageEstablished: {
            LONG at = AgxwTwinBuildFrameIndex(op.Frames, op.FrameCount, source);

            established++;
            if (op.Transfer && at >= 0)
                op.Frames[at] |= AGXW_TWIN_BUILD_SOURCE;
            continue;
        }
        case AgxwVirtualPageNoLeaf:
            no_leaf++;
            break;
        case AgxwVirtualPageNotOwned:
            not_owned++;
            AgxwVirtualOpPageMappersLocked(&op, page, &mappers);
            break;
        default:
            AgxwVirtualOpPageMappersLocked(&op, page, &mappers);
            break;
        }
        AgxwVirtualOpPagePiecesLocked(&op, page, FALSE, 0u, &live, &not_live, &unwritable, &failed);
    }

    /* Phase 1d, the outcome, from the plan alone. */
    if (!g17 && established != pages)
        return AgxwVirtualApertureLeftLocked(Adapter, Operation, DestinationVa, Size);
    zero_and_mark = unwritable != 0u || (op.Transfer && live != 0u);
    for (page = 0u; op.Transfer && !zero_and_mark && page < pages; page++) {
        LONG at;

        if (AgxwVirtualOpPageLocked(&op, page, &destination, &source) != AgxwVirtualPageEstablished)
            continue;
        at = AgxwTwinBuildFrameIndex(op.Frames, op.FrameCount, destination);
        if (destination != source && at >= 0 && (op.Frames[at] & AGXW_TWIN_BUILD_SOURCE) != 0u) {
            /* The coordinator's point 1 (T11d): on G17 the op is
             * zero-and-mark, counted on its own; the legacy backend keeps
             * its refusal (T11L). */
            if (!g17)
                return STATUS_NOT_SUPPORTED;
            overlap = TRUE;
            zero_and_mark = TRUE;
        }
    }

    /* For a G13 aperture fill the writer below targets VidMm PFNs. A
     * bound GPU-only shadow skips the usual submit-time gather. Preserve
     * bytes outside the fill before the write, then merge the changed PFNs
     * while the same mappings and allocation are still locked. */
    if (AgxwHardwareProfile(Adapter)->id == AGXW_PROFILE_T6000_G13 &&
        op.Resolved && !op.Transfer && !past && !failed && !zero_and_mark &&
        (live != 0u || established != 0u) &&
        !AgxwAllocationBackingRevokedLocked(Adapter, Allocation)) {
        status = AgxwMemoryPagingMergeFillLocked(
            Adapter, Allocation, Offset, Size, TRUE, &merge_fill);
        if (!NT_SUCCESS(status))
            return status;
    }

    /* Phase 2: the plan executed. */
    for (page = 0u; page < pages; page++) {
        const uint64_t first = page == 0u ? op.InPage : 0u;
        const uint64_t end = page + 1u == pages ? op.InPage + Size - page * page_size : page_size;

        /* The revoked mark, looked at before every chunk as before. It
         * cannot change under DeviceLock; if it did, the rest is not the
         * allocation's and gets nothing. */
        if (AgxwAllocationBackingRevokedLocked(Adapter, Allocation)) {
            if (!g17)
                return AgxwVirtualApertureLeftLocked(Adapter, Operation, DestinationVa, Size);
            break;
        }
        if (zero_and_mark ||
            AgxwVirtualOpPageLocked(&op, page, &destination, &source) != AgxwVirtualPageEstablished) {
            if (zero_and_mark || !op.Transfer)
                AgxwVirtualOpPagePiecesLocked(&op, page, TRUE, zero_and_mark ? 0u : Pattern,
                                              &unused[0], &unused[1], &unused[2], &failed);
            continue;
        }
        if (op.Transfer && source == destination)
            continue;
        status = op.Transfer
                     ? AgxwMemoryPagingFrameCopyLocked(
                           Adapter, Allocation, destination << NTASI_AGX_UAT_PAGE_BITS,
                           source << NTASI_AGX_UAT_PAGE_BITS, (SIZE_T)first, (SIZE_T)(end - first))
                     : AgxwMemoryPagingFrameFillLocked(
                           Adapter, Allocation, destination << NTASI_AGX_UAT_PAGE_BITS,
                           (SIZE_T)first, (SIZE_T)(end - first), Pattern,
                           page * page_size + first - op.InPage);
        if (NT_SUCCESS(status))
            continue;
        if (!g17)
            return status;
        (VOID)InterlockedIncrement(&Adapter->PagingVirtualWriteFailures);
        failed = TRUE;
        (VOID)AgxwMemoryPagingFrameFillLocked(
            Adapter, Allocation, destination << NTASI_AGX_UAT_PAGE_BITS,
            (SIZE_T)first, (SIZE_T)(end - first), 0u, 0u);
    }

    if (merge_fill && !failed) {
        status = AgxwMemoryPagingMergeFillLocked(
            Adapter, Allocation, Offset, Size, FALSE, NULL);
        if (!NT_SUCCESS(status))
            return status;
    }

    /* G17: what the end-of-boot read finds, then the mark. */
    if (established == pages && !failed && !zero_and_mark)
        return STATUS_SUCCESS;
    if (overlap)
        (VOID)InterlockedIncrement(&Adapter->PagingVirtualOverlapZeroMarked);
    if (established != pages || zero_and_mark) {
        left = InterlockedIncrement(&Adapter->PagingVirtualOpsLeft);
        if (no_leaf != 0u && !out_of_phase)
            (VOID)InterlockedIncrement(&Adapter->PagingVirtualNoLeaf);
        if (not_owned != 0u)
            (VOID)InterlockedIncrement(&Adapter->PagingVirtualNotOwned);
        if (!op.Resolved)
            (VOID)InterlockedIncrement(&Adapter->PagingVirtualUnresolved);
        (VOID)InterlockedAdd(&Adapter->PagingVirtualNotLive, (LONG)not_live);
        for (ULONG kind = 0u; kind < RTL_NUMBER_OF(Adapter->PagingVirtualNotOwnedBy); kind++) {
            if ((mappers & (1u << kind)) != 0u)
                (VOID)InterlockedIncrement(&Adapter->PagingVirtualNotOwnedBy[kind]);
        }
    }
    zero_and_mark = zero_and_mark || failed;
    owner = zero_and_mark ? AgxwAllocationContentOwnerLocked(Adapter, Allocation) : NULL;
    if (zero_and_mark || left <= 16 || (left & (left - 1)) == 0)
        AgxwG17RenderJournal(
            Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
            agxw_g17_ddi_drop_where(
                Operation, 0u,
                (established != pages ? 1u : 0u) | (zero_and_mark ? 2u : 0u) | (failed ? 4u : 0u) |
                    (overlap ? 8u : 0u),
                AGXW_RULE_C_DETAIL_NOT_ESTABLISHED, owner != NULL ? 1u : 0u),
            agxw_g17_ddi_drop_detail(DestinationVa, (uint32_t)pages, 0u, Allocation != NULL, 0, 0));
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending,
                        AGXW_PAGING_EVIDENCE_DROP_COUNTER | AGXW_PAGING_EVIDENCE_PART8);
    if (!zero_and_mark)
        return STATUS_SUCCESS;
    (VOID)InterlockedIncrement(&Adapter->PagingVirtualZeroMarked);
    if (owner != NULL) {
        (VOID)AgxwProcessNoteDroppedUpdateLocked(
            Adapter, owner, DestinationVa, AGXW_RULE_C_DETAIL_NOT_ESTABLISHED, Operation, 0u, 0u);
        return STATUS_SUCCESS;
    }
    return AgxwPagingGpuOffLocked(Adapter, Operation);
}

/* ---- Part 4, step 2: COPY_PAGE_TABLE_ENTRIES, defensively ---------------
 * Microsoft's documentation does not say when it is issued ("This operation
 * is called to copy page table entries from one location to another.
 * Available starting with WDDM 2.0."). Each range's source and destination
 * page tables are named by GPU virtual address (DXGK_BUILDPAGINGBUFFER_
 * COPY_RANGE, d3dkmddi.h 4676-4683): each is walked through the paging
 * process's own tables to the page-table page, whose twin is found by that
 * canonical page. The entries are never copied as raw bits: they are read
 * once from the source twin and re-resolved by the one construction path's
 * resolver (AgxwTwinEntriesResolveLocked), which writes invalid and counts
 * what the UPDATE path would not give. A range that names no twin of ours,
 * or whose geometry is not known and equal on both sides, writes nothing and
 * is counted and journalled. Windows gets success (R0). DeviceLock held. */
static PAGXW_PAGE_TABLE_SHADOW AgxwCopyRangeTwinLocked(
    PAGXW_ADAPTER Adapter, PAGXW_TWIN_READER Reader, uint64_t Root,
    uint64_t PageTableVa, uint8_t Permissions)
{
    PAGXW_PAGE_TABLE_SHADOW twin = NULL;
    uint64_t frame;

    if (PageTableVa == 0u ||
        !AgxwVirtualPageFrameLocked(
            Adapter, Reader, Root,
            PageTableVa & ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u), Permissions,
            &frame))
        return NULL;
    if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
            Adapter,
            (frame << NTASI_AGX_UAT_PAGE_BITS) +
                (PageTableVa & (NTASI_AGX_UAT_PAGE_SIZE - 1u)),
            NULL, &twin) ||
        twin == NULL || !twin->InUse || twin->HardwareCpuAddress == NULL)
        return NULL;
    return twin;
}

/* The GPU VA a leaf twin covers, from the current hierarchy (C58): its
 * process's root walked top-down and every directory entry naming the twin
 * found. Exactly one gives the base; none (never confirmed), more than one
 * (aliased), or no root gives none, and the caller writes nothing. Nothing is
 * stored, so nothing can go stale: the answer is the hierarchy's at the
 * moment of the write (DeviceLock held). UPDATE needs none of this: its
 * driver-range guard takes the VA from its own arguments. */
static BOOLEAN AgxwLeafTwinBaseVaLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Leaf, uint64_t *BaseVa)
{
    const struct ntasi_agx_uat_params *u = &AgxwHardwareProfile(Adapter)->uat;
    const uint64_t table = NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE;
    const uint64_t leaf = (uint64_t)Leaf->HardwarePhysicalAddress.QuadPart >> NTASI_AGX_UAT_PAGE_BITS;
    const ULONG directory_entries = 1u << NTASI_AGX_UAT_LX_INDEX_BITS;
    AGXW_TWIN_READER reader;
    uint64_t root = 0u;
    ULONG root_entries = agxw_page_table_entry_count(2u);
    ULONG links = 0u;
    ULONG r;
    ULONG d;

    *BaseVa = 0u;
    if (Leaf->OwnerProcess == NULL || Leaf->HardwarePhysicalAddress.QuadPart <= 0 ||
        u->l0_bit <= NTASI_AGX_UAT_L1_BIT || u->l0_bit >= 64u ||
        !AgxwProcessPagingRootLocked(Adapter, Leaf->OwnerProcess, &root))
        return FALSE;
    if (root_entries > (1u << (u->l0_bit - NTASI_AGX_UAT_L1_BIT)))
        root_entries = 1u << (u->l0_bit - NTASI_AGX_UAT_L1_BIT);
    RtlZeroMemory(&reader, sizeof(reader));
    reader.Adapter = Adapter;
    for (r = 0u; r < root_entries; r++) {
        uint64_t entry;
        uint64_t directory;

        if (AgxwTwinRead64(&reader, root + (uint64_t)r * sizeof(uint64_t), &entry) != 0)
            return FALSE;                       /* the root is no live twin */
        if ((entry & table) != table)
            continue;
        directory = AgxwUatEntryFrame(entry) << NTASI_AGX_UAT_PAGE_BITS;
        for (d = 0u; d < directory_entries; d++) {
            if (AgxwTwinRead64(&reader, directory + (uint64_t)d * sizeof(uint64_t), &entry) != 0)
                break;                          /* no twin: nothing of ours below */
            if ((entry & table) != table || AgxwUatEntryFrame(entry) != leaf)
                continue;
            if (++links > 1u)
                return FALSE;
            *BaseVa = ((uint64_t)r << NTASI_AGX_UAT_L1_BIT) | ((uint64_t)d << NTASI_AGX_UAT_L2_BIT);
        }
    }
    return links == 1u;
}

static VOID AgxwCopyRangeSkippedLocked(PAGXW_ADAPTER Adapter, uint64_t Va)
{
    LONG count = InterlockedIncrement(&Adapter->PagingCopyRangesSkipped);

    if (count <= 16 || (count & (count - 1)) == 0)
        AgxwG17RenderJournal(
            Adapter, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, STATUS_SUCCESS,
            agxw_g17_ddi_drop_where((uint32_t)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, 0u, 0u,
                                    AGXW_RULE_C_DETAIL_COPY_SKIPPED, 0u),
            agxw_g17_ddi_drop_detail(Va, 0u, 0u, 0, 0, 0));
    (VOID)InterlockedOr(&Adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_DROP_COUNTER);
}

static NTSTATUS AgxwCopyPageTableEntriesLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process,
    const DXGK_BUILDPAGINGBUFFER_COPYPAGETABLEENTRIES *Copy)
{
    const ULONG table_entries = (ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t));
    AGXW_TWIN_READER reader;
    uint64_t root = 0u;
    BOOLEAN has_root;
    UINT range;

    if (Copy->NumRanges == 0u)
        return STATUS_SUCCESS;
    if (Copy->pRanges == NULL)
        return STATUS_INVALID_PARAMETER;
    has_root = Process != NULL && AgxwProcessPagingRootLocked(Adapter, Process, &root);
    RtlZeroMemory(&reader, sizeof(reader));
    reader.Adapter = Adapter;
    for (range = 0u; range < Copy->NumRanges; range++) {
        const DXGK_BUILDPAGINGBUFFER_COPY_RANGE *r = &Copy->pRanges[range];
        PAGXW_PAGE_TABLE_SHADOW source;
        PAGXW_PAGE_TABLE_SHADOW destination;
        volatile LONG64 *to;
        uint64_t *staged = Adapter->PagingStaging;
        uint64_t first_source;
        uint64_t first_destination;
        uint64_t count;
        uint64_t first_va = 0u;
        uint64_t copy_base = UINT64_MAX;
        uint32_t skip_first = 0u;
        uint32_t skip_count = 0u;
        ULONG changed_valid = 0u;
        ULONG new_valid = 0u;
        ULONG skip_valid = 0u;
        HANDLE owner;
        ULONG invalidated;
        ULONG index;

        if (r->NumPageTableEntries == 0u)
            continue;
        source = has_root ? AgxwCopyRangeTwinLocked(
                                Adapter, &reader, root, (uint64_t)r->SrcPageTableAddress,
                                NTASI_AGX_UAT_PERM_R)
                          : NULL;
        destination = has_root ? AgxwCopyRangeTwinLocked(
                                     Adapter, &reader, root, (uint64_t)r->DstPageTableAddress,
                                     NTASI_AGX_UAT_PERM_W)
                               : NULL;
        /* The geometry: both twins known, of one level and one index unit,
         * of one process; whole 16 KiB entries; inside both tables. */
        if (source == NULL || destination == NULL ||
            source->OwnerProcess != destination->OwnerProcess ||
            source->TableUnit == 0u || source->TableUnit == 0xffu ||
            source->TableUnit != destination->TableUnit ||
            source->TableLevel != destination->TableLevel) {
            AgxwCopyRangeSkippedLocked(Adapter, (uint64_t)r->DstPageTableAddress);
            /* Part 8 (the coordinator's ruling 1): a range that finds no
             * twin after the paging process's one exit wrote a hole in its
             * tables may leave a client's table stale; COPY is the reader of
             * those leaves that is not the VIRTUAL plan, so the GPU off is
             * taken here, counted on its own. */
            if ((source == NULL || destination == NULL) && AgxwUsesAgx3Backend(Adapter) &&
                InterlockedCompareExchange(&Adapter->PagingSystemNotEstablished, 0, 0) != 0 &&
                !AgxwPagingGpuDeadLocked(Adapter)) {
                NTSTATUS off = AgxwPagingGpuOffLocked(
                    Adapter, (UINT)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES);

                if (!NT_SUCCESS(off))
                    return off;
                (VOID)InterlockedIncrement(&Adapter->PagingCopyHoleGpuOffs);
            }
            continue;
        }
        if (source->TableUnit == 1u) {
            if ((r->SrcStartPteIndex % AGXW_PTE_GROUP_COALESCE_4K) != 0u ||
                (r->DstStartPteIndex % AGXW_PTE_GROUP_COALESCE_4K) != 0u ||
                (r->NumPageTableEntries % AGXW_PTE_GROUP_COALESCE_4K) != 0u) {
                AgxwCopyRangeSkippedLocked(Adapter, (uint64_t)r->DstPageTableAddress);
                continue;
            }
            first_source = r->SrcStartPteIndex / AGXW_PTE_GROUP_COALESCE_4K;
            first_destination = r->DstStartPteIndex / AGXW_PTE_GROUP_COALESCE_4K;
            count = r->NumPageTableEntries / AGXW_PTE_GROUP_COALESCE_4K;
        } else if (source->TableUnit == 2u) {
            first_source = (uint64_t)r->SrcStartPteIndex * AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
            first_destination = (uint64_t)r->DstStartPteIndex * AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
            count = (uint64_t)r->NumPageTableEntries * AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE;
        } else {
            first_source = r->SrcStartPteIndex;
            first_destination = r->DstStartPteIndex;
            count = r->NumPageTableEntries;
        }
        if (count > table_entries || first_source > table_entries - count ||
            first_destination > table_entries - count) {
            AgxwCopyRangeSkippedLocked(Adapter, (uint64_t)r->DstPageTableAddress);
            continue;
        }
        owner = destination->OwnerProcess;
        /* COPY keeps every guard UPDATE keeps (the security review of
         * 6560f99). A leaf's guards are placed by the VA it covers, from the
         * current hierarchy (C58): without one the range is not written
         * (C55). */
        if (source->TableLevel == 0u) {
            uint64_t base_va;

            if (!AgxwLeafTwinBaseVaLocked(Adapter, destination, &base_va)) {
                AgxwCopyRangeSkippedLocked(Adapter, (uint64_t)r->DstPageTableAddress);
                continue;
            }
            first_va = base_va + first_destination * NTASI_AGX_UAT_PAGE_SIZE;
            copy_base = base_va;
            /* UPDATE's driver-range guard, by UPDATE's own helper: in a
             * guarded process the entries inside the driver range are not
             * written; an unplaceable span writes none (C54). */
            if (AgxwUsesAgx3Backend(Adapter) && AgxwG17RenderGuardedProcessLocked(Adapter, owner)) {
                const struct agxw_hardware_profile *profile = AgxwHardwareProfile(Adapter);

                if (AgxwLeafUpdateProfileDriverSpan(
                        profile, base_va, 0u, AGXW_WDDM_PAGE_SIZE,
                        (uint32_t)first_destination, (uint32_t)count,
                        &skip_first, &skip_count) != 0) {
                    skip_first = 0u;
                    skip_count = (uint32_t)count;
                }
            }
        }
        /* Every source entry and its DirectWb mark are staged before any
         * destination entry is written (a copy within one table may overlap),
         * then re-resolved. */
        int staged_wb_any = 0;
        if (source->TableLevel == 0u) {
            staged_wb_any = agxw_direct_wb_marks_stage_copy(
                &source->DirectWb, (uint32_t)first_source, (uint32_t)count,
                Adapter->PagingStagingDirectWbMarks);
        }
        for (index = 0u; index < (ULONG)count; index++)
            staged[index] = (uint64_t)((volatile LONG64 *)source->HardwareCpuAddress)[first_source + index];
        invalidated = AgxwTwinEntriesResolveLocked(
            Adapter, (volatile LONG64 *)staged, (ULONG)count, source->TableLevel,
            destination->OwnerProcess, FALSE, NULL);
        to = (volatile LONG64 *)destination->HardwareCpuAddress + first_destination;
        /* Part 6 (C70): the entries written here are not in VidMm's page.
         * A leaf's marks remember the VA it covered (UINT64_MAX once two
         * COPYs into it disagree); a directory's or root's take no VA. */
        if (destination->CopyMarkCount == 0u)
            destination->CopyMarkBaseVa = copy_base;
        else if (destination->CopyMarkBaseVa != copy_base)
            destination->CopyMarkBaseVa = UINT64_MAX;
        {
            const BOOLEAN track_leaf_shadows =
                (source->TableLevel == 0u &&
                 Adapter->AllocationShadowLookupCount != 0u) ? TRUE : FALSE;
            PVOID copy_deferred_shadows = NULL;

            for (index = 0u; index < (ULONG)count; index++) {
                uint64_t old_hw;
                uint64_t new_hw;
                BOOLEAN old_valid;
                BOOLEAN new_valid_entry;

                if (index - skip_first < skip_count) {
                    if ((staged[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
                        skip_valid++;
                    continue;
                }
                old_hw = (uint64_t)to[index];
                new_hw = staged[index];
                old_valid = (old_hw & NTASI_AGX_UAT_PTE_VALID) != 0u;
                new_valid_entry = (new_hw & NTASI_AGX_UAT_PTE_VALID) != 0u;
                /* Boot 2 (M3): a valid entry removed or replaced is a change. */
                if (old_valid && old_hw != new_hw) {
                    changed_valid++;
                } else if (!old_valid && new_valid_entry) {
                    new_valid++;
                }
                to[index] = (LONG64)new_hw;
                if (source->TableLevel == 0u) {
                    agxw_direct_wb_marks_apply_staged_entry(
                        &destination->DirectWb,
                        (uint32_t)(first_destination + index),
                        new_valid_entry ? 1 : 0,
                        Adapter->PagingStagingDirectWbMarks,
                        staged_wb_any,
                        (uint32_t)index);
                }
                if (track_leaf_shadows) {
                    BOOLEAN frame_changed =
                        (old_valid != new_valid_entry) ||
                        (old_valid &&
                         AgxwUatEntryFrame(old_hw) != AgxwUatEntryFrame(new_hw));
                    if (frame_changed) {
                        if (new_valid_entry)
                            AgxwShadowUatLeafRefIncLocked(
                                Adapter, destination->OwnerProcess, new_hw);
                        if (old_valid)
                            AgxwShadowUatLeafRefDecDeferredLocked(
                                Adapter, destination->OwnerProcess, old_hw,
                                &copy_deferred_shadows);
                    }
                }
                AgxwCopyMarkSetLocked(Adapter, destination, (ULONG)first_destination + index);
                /* Rule A, and boot 2's M4: what the twin's entries now name, at
                 * every level (a directory COPY's table pointers included), as
                 * UPDATE's commit records them. */
                if (new_valid_entry)
                    destination->LeafFrameBloom |= AgxwFrameBloomBit(AgxwUatEntryFrame(new_hw));
            }
            destination->LeafInitialUnit = 0u;
            if (count != 0u && AgxwNeedsUatTableClean(Adapter))
                AgxwCleanDcachePoc((const VOID *)to,
                                   (SIZE_T)count * sizeof(uint64_t));
            KeMemoryBarrier();
            if (source->TableLevel == 0u)
                AgxwG17TraceLeafEdit(Adapter, destination, first_va, (ULONG)count,
                                     'C', 0u, staged, skip_first, skip_count);
            /* Boot 2 (M3): the COPY's change ends with the invalidate. */
            AgxwBumpUatMutationGenerationLocked(Adapter);
            AgxwPagingChangeEndLocked(
                Adapter, destination->OwnerProcess, AGXW_WALKED_CHANGE_COPY, changed_valid,
                (UINT)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, source->TableLevel,
                (uint64_t)r->DstPageTableAddress);
            if (changed_valid == 0u && new_valid != 0u && AgxwUsesAgx3Backend(Adapter)) {
                uint32_t active_context = 0u;
                BOOLEAN needs_flush =
                    (destination->OwnerProcess == NULL) ||
                    AgxwG17RenderProcessPublishedLocked(Adapter, destination->OwnerProcess, &active_context);
                if (needs_flush && !AgxwPagingGpuDeadLocked(Adapter)) {
                    KeMemoryBarrier();
                    if (destination->OwnerProcess != NULL && active_context != 0u)
                        AgxwG17RenderFlushAsidLocked(Adapter, active_context);
                    else
                        AgxwG17RenderNoteFlushTlb(Adapter);
                }
            } else if (changed_valid == 0u && new_valid != 0u) {
                AgxwFlushPublishedUserUatProcessLocked(
                    Adapter, destination->OwnerProcess);
            }
            if (copy_deferred_shadows != NULL) {
                if (!AgxwUsesAgx3Backend(Adapter) &&
                    Adapter->UserUat.ops.tlbi_asid != NULL) {
                    for (ULONG asid = 0u; asid < AGXW_VM_MAX_USER_CONTEXTS; asid++)
                        Adapter->UserUat.ops.tlbi_asid(
                            Adapter->UserUat.ops.context, asid + 1u);
                }
                AgxwShadowReleaseDeferredListLocked(
                    Adapter, copy_deferred_shadows, TRUE, TRUE);
            }
        }
        if (skip_count != 0u)
            AgxwG17RenderNoteLeafSkip(Adapter, owner, skip_count, skip_valid, first_va);
        if (owner != NULL) {
            /* The destination's direct-binding records go (C56): what they
             * name is no longer what those entries map, and COPY has no
             * allocation to record a new binding for. */
            if (!AgxwUsesAgx3Backend(Adapter) && source->TableLevel == 0u)
                AgxwDirectBindingRemoveRangeLocked(Adapter, owner, first_va, (SIZE_T)count);
            /* The queue mapper reconciles the span (a directory's is
             * unprovable), and a directory write re-asserts the driver
             * leaves below it, as UPDATE (C57). */
            AgxwNoteUserUatProcessPageTableMutationLocked(
                Adapter, owner, source->TableLevel == 0u ? first_va : 0u,
                source->TableLevel == 0u ? count * NTASI_AGX_UAT_PAGE_SIZE : 0u);
            if (AgxwUsesAgx3Backend(Adapter) && source->TableLevel != 0u)
                AgxwG17RenderPageTableChangedLocked(Adapter, owner, source->TableLevel);
        }
        (VOID)InterlockedExchangeAdd(&Adapter->PagingCopyEntries, (LONG)(count - skip_count));
        if (invalidated != 0u) {
            /* The process's VA space now has holes VidMm does not know about. */
            (VOID)InterlockedExchangeAdd(&Adapter->PagingCopyEntriesInvalidated, (LONG)invalidated);
            AgxwG17RenderNoteDroppedLocked(
                Adapter, destination->OwnerProcess,
                agxw_g17_ddi_drop_where(
                    (uint32_t)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, source->TableLevel, 0u,
                    AGXW_RULE_C_DETAIL_COPY_INVALIDATED,
                    (uint32_t)AgxwProcessNoteDroppedUpdateLocked(
                        Adapter, destination->OwnerProcess, (uint64_t)r->DstPageTableAddress,
                        AGXW_RULE_C_DETAIL_COPY_INVALIDATED,
                        (ULONG)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, source->TableLevel, 0u)),
                STATUS_SUCCESS,
                agxw_g17_ddi_drop_detail((uint64_t)r->DstPageTableAddress, invalidated, 0u, 0, 0, 0),
                InterlockedIncrement(&Adapter->PagingDroppedUpdates));
        }
    }
    return STATUS_SUCCESS;
}

/* PASSIVE, no lock held: the evidence the paging path latched under
 * DeviceLock reaches the registry here (FAILURE-MODES E2, D3). */
static VOID AgxwPagingPersistEvidence(PAGXW_ADAPTER Adapter)
{
    LONG what;
    LONG flush;
    ULONGLONG now;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (InterlockedExchange(&Adapter->PagingRecordPersistPending, 0) != 0) {
        /* The whole record, flushed (the counter is part of it). */
        (VOID)InterlockedExchange(&Adapter->VaDiagDirty, 1);
        AgxwVaDiagFlushIfDirty(Adapter, AGXW_DIAG_PERSIST_FAILURE);
    }
    what = InterlockedExchange(&Adapter->PagingEvidencePending, 0);
    if (what == 0)
        return;
    flush = InterlockedExchange(&Adapter->PagingEvidenceFlush, 0);
    /* Group counters, the census, and part-8 counters are written at most once
     * a second unless an explicit flush or drop counter accompanies them. */
    now = KeQueryInterruptTime();
    if ((what & ~(AGXW_PAGING_EVIDENCE_GROUPS | AGXW_PAGING_EVIDENCE_CENSUS |
                  AGXW_PAGING_EVIDENCE_PART8)) == 0 && flush == 0 &&
        now - (ULONGLONG)Adapter->PagingEvidenceLastPersist < 10000000u) {
        (VOID)InterlockedOr(&Adapter->PagingEvidencePending, what);
        return;
    }
    Adapter->PagingEvidenceLastPersist = (LONG64)now;
    AgxwWritePagingEvidence(Adapter, (ULONG)(what | AGXW_PAGING_EVIDENCE_GROUPS),
                            flush != 0 ? TRUE : FALSE);
}

_Use_decl_annotations_
VOID AgxwFlushPublishedUserUatProcessLocked(
    PAGXW_ADAPTER Adapter,
    HANDLE Process)
{
    uint32_t index;
    BOOLEAN flushed_any = FALSE;

    if (Adapter == NULL || AgxwUsesAgx3Backend(Adapter) ||
        !Adapter->HardwarePrepared || !Adapter->FirmwareBooted ||
        Adapter->UserUat.ops.tlbi_asid == NULL ||
        InterlockedCompareExchange(&Adapter->TdrDmaQuiesced, 0, 0) != 0)
        return;

    KeMemoryBarrier();
    for (index = 0u; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
        const struct agxw_vm_slot *slot = &Adapter->VmTable.slots[index];
        struct agxw_uat_context context;
        uint32_t vm_id = index + 1u;

        if (slot->state != AGXW_VM_SLOT_LIVE)
            continue;
        if (Process != NULL &&
            slot->description.process_cookie !=
                (uint64_t)(ULONG_PTR)Process)
            continue;
        RtlZeroMemory(&context, sizeof(context));
        if (agxw_uat_backend_context_lookup(
                &Adapter->UserUat, vm_id, &context) == AGXW_UAT_BACKEND_OK &&
            context.state == AGXW_UAT_CONTEXT_PUBLISHED) {
            Adapter->UserUat.ops.tlbi_asid(
                Adapter->UserUat.ops.context, vm_id);
            flushed_any = TRUE;
        }
    }
    if (flushed_any &&
        Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION) {
        AgxwUatInvalidateGlobalMappings();
    }
}

static NTSTATUS AgxwFlushTlb(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_FLUSHTLB *Flush)
{
    uint32_t index;
    uint32_t observed_live = 0u;
    uint32_t invalidated = 0u;
    uint64_t targets = 0u;
    uint64_t root_physical = 0u;
    BOOLEAN conservative_all = FALSE;

    if (Flush == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (AgxwUsesAgx3Backend(Adapter)) {
        /* Avoid redundant global TLBI VMALLE1OS when RootPageTableAddress
         * matches a known published VM whose ASID was already flushed by
         * AgxwPagingChangeEndLocked since the last valid PTE change. Fall back
         * conservatively to global invalidation for any unknown/ambiguous root
         * or pending UMA slab retirement; after GPU off, touch nothing. */
        if (!AgxwPagingGpuDeadLocked(Adapter)) {
            if (Flush->hProcess != NULL &&
                AgxwPagingRootAddressValid(&Flush->RootPageTableAddress) &&
                AgxwProcessHandleValid(Adapter, Flush->hProcess) &&
                AgxwResolveGpuPhysicalAddressLocked(
                    Adapter, &Flush->RootPageTableAddress,
                    (SIZE_T)AGXW_PAGE_SIZE, Flush->hProcess, AGXW_RESOLVE_ROOT,
                    &root_physical) &&
                root_physical != 0u &&
                (root_physical & (AGXW_PAGE_SIZE - 1u)) == 0u) {
                AgxwG17RenderFlushTlbForRootLocked(
                    Adapter, Flush->hProcess, root_physical);
            } else {
                AgxwG17RenderNoteFlushTlb(Adapter);
            }
        }
        return STATUS_SUCCESS;
    }
    if (Adapter->UserUat.live_count == 0u) {
        BOOLEAN tables_empty =
            Adapter->VmTable.live_count == 0u ? TRUE : FALSE;

        for (index = 0u;
             tables_empty && index < AGXW_VM_MAX_USER_CONTEXTS;
             index++) {
            if (Adapter->VmTable.slots[index].state !=
                    AGXW_VM_SLOT_FREE ||
                Adapter->UserUat.contexts[index].state !=
                    AGXW_UAT_CONTEXT_FREE) {
                tables_empty = FALSE;
            }
        }
        /* Paging-process tables are initialized before a user ASID exists.
         * There is no hardware translation to invalidate yet, and returning
         * success avoids turning harmless initialization into a paging
         * dependency cycle.  A mismatched zero counter is instead treated as
         * an identity ambiguity and falls through to all-ASID invalidation. */
        if (tables_empty) {
            KeMemoryBarrier();
            return STATUS_SUCCESS;
        }
        conservative_all = TRUE;
    }
    if (Adapter->UserUat.ops.tlbi_asid == NULL ||
        !Adapter->HardwarePrepared) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (!Adapter->FirmwareBooted) {
        /* A terminal completion/protocol fault closes every submission
         * producer before it clears FirmwareBooted.  VidMm must still be able
         * to retire CPU page-table updates while dxgkrnl transitions into
         * ResetFromTimeout, but there is no legal GPU consumer to invalidate
         * in that interval.  Treat this FLUSH as the CPU visibility barrier;
         * the later physical stop/reset owns hardware cache destruction. */
        KeMemoryBarrier();
        return STATUS_SUCCESS;
    }

    /* A full-ASID invalidation does not depend on the range or root hint.
     * Treat malformed/stale callback identity as a request to invalidate more,
     * never as a semantic paging failure which dxgmms2 cannot repair. */
    if (!conservative_all &&
        (!AgxwPagingRootAddressValid(&Flush->RootPageTableAddress) ||
        Flush->StartVirtualAddress > Flush->EndVirtualAddress ||
        Flush->StartVirtualAddress > AGXW_VA_LIMIT ||
        Flush->EndVirtualAddress > AGXW_VA_LIMIT ||
        (Flush->StartVirtualAddress &
         (AGXW_WDDM_PAGE_SIZE - 1u)) != 0u ||
        (Flush->EndVirtualAddress &
         (AGXW_WDDM_PAGE_SIZE - 1u)) != 0u ||
        (Flush->hProcess != NULL &&
         !AgxwProcessHandleValid(Adapter, Flush->hProcess)))) {
        conservative_all = TRUE;
    }
    if (!conservative_all &&
        !AgxwResolveGpuPhysicalAddressLocked(
            Adapter, &Flush->RootPageTableAddress,
            (SIZE_T)AGXW_PAGE_SIZE, Flush->hProcess, AGXW_RESOLVE_ROOT,
            &root_physical)) {
        /* Rule B: the root is no root twin of hProcess, so the targeted
         * flush has nothing it may aim at: invalidate every ASID. Give the
         * root a fresh empty twin of hProcess for a later SetRoot or, when
         * none can be had (reserve exhausted, or the page already has a twin
         * that is not this process's root), put hProcess's devices in error.
         * Never a raw page, never a failure. The paging process (no
         * hProcess) gets no twin. */
        if (Flush->hProcess != NULL)
            (VOID)AgxwRootWithoutTwinLocked(
                Adapter, &Flush->RootPageTableAddress, Flush->hProcess,
                (ULONG)DXGK_OPERATION_FLUSH_TLB, &root_physical);
        conservative_all = TRUE;
    }
    if (!conservative_all &&
        (root_physical == 0u ||
         (root_physical & (AGXW_PAGE_SIZE - 1u)) != 0u)) {
        conservative_all = TRUE;
    }

    /* CreateDevice can precede CreateContext/SetRootPageTable. Such a VM still
     * owns its temporary driver root and cannot cache translations from
     * VidMm's root, so it is intentionally skipped. This lets MapGpuVA finish
     * without invalidating unrelated ASIDs or introducing a paging cycle. */
    KeMemoryBarrier();
    if (!conservative_all) {
        for (index = 0; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
            const struct agxw_vm_slot *slot = &Adapter->VmTable.slots[index];
            struct agxw_uat_context context;
            uint32_t vm_id = index + 1u;
            int backend_result;
            int action;

            RtlZeroMemory(&context, sizeof(context));
            backend_result = agxw_uat_backend_context_lookup(
                &Adapter->UserUat, vm_id, &context);
            action = agxw_flush_tlb_slot_action(
                slot->state == AGXW_VM_SLOT_FREE ? 1u : 0u,
                slot->state == AGXW_VM_SLOT_LIVE ? 1u : 0u,
                slot->vm_id, vm_id,
                backend_result == AGXW_UAT_BACKEND_OK ? 1u : 0u,
                Flush->hProcess != NULL ? 1u : 0u,
                slot->description.process_cookie ==
                        (uint64_t)(ULONG_PTR)Flush->hProcess
                    ? 1u
                    : 0u,
                context.root_owned, context.root.physical_address,
                root_physical);
            if (action == AGXW_FLUSH_SLOT_FALLBACK_ALL) {
                conservative_all = TRUE;
                break;
            }
            if (slot->state == AGXW_VM_SLOT_LIVE)
                observed_live++;
            if (action == AGXW_FLUSH_SLOT_TARGET)
                targets |= UINT64_C(1) << index;
        }
        if (observed_live != Adapter->VmTable.live_count ||
            observed_live != Adapter->UserUat.live_count) {
            conservative_all = TRUE;
        }
    }

    if (conservative_all) {
        /* A stale table identity or half-transitioned VM makes filtering less
         * trustworthy, not the invalidation itself.  Invalidating all 63 user
         * ASIDs is bounded, allocation-free, and cannot expose memory. */
        for (index = 0; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
            Adapter->UserUat.ops.tlbi_asid(
                Adapter->UserUat.ops.context, index + 1u);
            invalidated++;
        }
    } else {
        for (index = 0; index < AGXW_VM_MAX_USER_CONTEXTS; index++) {
            if ((targets & (UINT64_C(1) << index)) == 0u)
                continue;
            Adapter->UserUat.ops.tlbi_asid(
                Adapter->UserUat.ops.context, index + 1u);
            invalidated++;
        }
    }
    /* Zero targets is valid: page-table initialization and MapGpuVA commonly
     * happen before a context binds this VidMm root to any hardware ASID. */
    AGXW_UNUSED(invalidated);
    return STATUS_SUCCESS;
}

/* Live SystemContext registry: the robust replacement for the per-buffer
 * address heuristics that preceded it.  DXGKARG_BUILDPAGINGBUFFER.hSystemContext
 * (d3dkmddi.h, base struct, present at every DDI version) is the driver's own
 * PAGXW_CONTEXT for the paging stream whose DMA buffer is being built.  The two
 * streams dxgmms2 drives are distinct contexts on distinct device classes:
 *
 *  - UpdateGpuVirtualAddress companion: a SystemContext admitted on an ORDINARY
 *    user device (SystemContext && !Device->SystemDevice).  Its packet
 *    completion is what advances the caller's monitored fence, so EVERY op must
 *    emit a token -- a byte-free op lets dxgmms2 skip SubmitCommand and strands
 *    the fence at N forever (the Honeykrisp device-open / vkcompute hang).
 *
 *  - Adapter-global paging context: a SystemContext on the SYSTEM paging device
 *    (SystemContext && Device->SystemDevice).  dxgkrnl completes its byte-free
 *    packets inline on the CPU and waits synchronously on that immediate
 *    completion (CreateSynchronizationObject fence-storage residency); forcing
 *    those through the scheduler wedged 0.1.162.  Keep the 0.1.161-proven
 *    aligned-packet-start rule: only a fresh 4-KiB-aligned start tokens.
 *
 * All three routines run under DeviceLock (Create/DestroyContext via
 * AgxwContextLock; BuildPagingBuffer via AgxwPagingLock -- the same push lock),
 * so the set is never observed mid-mutation and a classified pointer is never
 * dereferenced (classification is stored at register time). */
/* DeviceLock must be held. */
_Use_decl_annotations_
UINT AgxwPagingClassifySystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    ULONG index;

    if (Context == NULL) {
        return AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN;
    }
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context == Context) {
            return Adapter->PagingCtxReg[index].IsCompanion
                       ? AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION
                       : AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL;
        }
    }
    for (index = 0u; index < Adapter->PagingCtxRegOverflowCount; index++) {
        if (Adapter->PagingCtxRegOverflow[index].Context == Context) {
            return Adapter->PagingCtxRegOverflow[index].IsCompanion
                       ? AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION
                       : AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL;
        }
    }
    return AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN;
}

/* DeviceLock owns the live SystemContext registry and device lifetime. Return
 * only the ordinary companion device carried by a still-registered paging
 * context. Virtual paging aliases live in that device's process UAT; the
 * adapter-global paging context deliberately has no process VM. */
static PAGXW_DEVICE AgxwPagingDeviceFromSystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)Context;
    BOOLEAN found = FALSE;
    BOOLEAN is_companion = FALSE;
    ULONG index;

    if (Adapter == NULL || Context == NULL)
        return NULL;
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context == Context) {
            found = TRUE;
            is_companion = Adapter->PagingCtxReg[index].IsCompanion;
            break;
        }
    }
    if (!found) {
        for (index = 0u; index < Adapter->PagingCtxRegOverflowCount; index++) {
            if (Adapter->PagingCtxRegOverflow[index].Context == Context) {
                found = TRUE;
                is_companion = Adapter->PagingCtxRegOverflow[index].IsCompanion;
                break;
            }
        }
    }
    if (!found || !is_companion ||
        context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter != Adapter || !context->SystemContext ||
        context->Device == NULL ||
        context->Device->Magic != AGXW_DEVICE_MAGIC ||
        context->Device->Adapter != Adapter ||
        context->Device->SystemDevice ||
        context->Device->KmdProcess == NULL ||
        context->Device->VmId == 0u ||
        context->Device->VmId >= AGXW_VM_CONTEXT_COUNT ||
        Adapter->UserDevices[context->Device->VmId] != context->Device)
        return NULL;
    return context->Device;
}

/* DeviceLock owns the live SystemContext registry and device lifetime. Return
 * the KMD process of ANY still-registered paging SystemContext, companion or
 * adapter-global.
 *
 * VIRTUAL_FILL needs a process handle and nothing else: it resolves every leaf
 * through the direct-binding registry keyed by (process, allocation), never
 * through a UAT root.  VidMm issues those fills from its own worker thread
 * (ProcessDeferredCommand -> PageInOneAllocation -> CommitResource ->
 * TransferToSegment -> FillAllocation), which runs on the adapter-global paging
 * context -- the one that is deliberately rootless.  Requiring a companion
 * device there refused a fill dxgmms2 treats as must-succeed and bugchecked
 * 0.1.845 with 0x10E/0xB.  Keep this predicate exactly as permissive as the
 * hardware-proven 0.1.844 shape. */
static HANDLE AgxwPagingProcessFromSystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)Context;
    BOOLEAN found = FALSE;
    ULONG index;

    if (Adapter == NULL || Context == NULL)
        return NULL;
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context == Context) {
            found = TRUE;
            break;
        }
    }
    if (!found) {
        for (index = 0u; index < Adapter->PagingCtxRegOverflowCount; index++) {
            if (Adapter->PagingCtxRegOverflow[index].Context == Context) {
                found = TRUE;
                break;
            }
        }
    }
    if (!found ||
        context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter != Adapter || !context->SystemContext ||
        context->Device == NULL ||
        context->Device->Magic != AGXW_DEVICE_MAGIC ||
        context->Device->Adapter != Adapter)
        return NULL;
    return context->Device->KmdProcess;
}

_Use_decl_annotations_
VOID AgxwPagingRegisterSystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context, BOOLEAN IsCompanion)
{
    ULONG index;

    if (Adapter == NULL || Context == NULL) {
        return;
    }
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context == Context) {
            Adapter->PagingCtxReg[index].IsCompanion = IsCompanion;
            return;
        }
    }
    for (index = 0u; index < Adapter->PagingCtxRegOverflowCount; index++) {
        if (Adapter->PagingCtxRegOverflow[index].Context == Context) {
            Adapter->PagingCtxRegOverflow[index].IsCompanion = IsCompanion;
            return;
        }
    }
    if (Adapter->PagingCtxRegCount < AGXW_PAGING_CTX_REG_CAP) {
        Adapter->PagingCtxReg[Adapter->PagingCtxRegCount].Context = Context;
        Adapter->PagingCtxReg[Adapter->PagingCtxRegCount].IsCompanion =
            IsCompanion;
        Adapter->PagingCtxRegCount++;
    } else if (Adapter->PagingCtxRegOverflowCount <
               AGXW_PAGING_CTX_REG_OVERFLOW_CAP) {
        ULONG slot = Adapter->PagingCtxRegOverflowCount++;
        Adapter->PagingCtxRegOverflow[slot].Context = Context;
        Adapter->PagingCtxRegOverflow[slot].IsCompanion = IsCompanion;
    }
}

_Use_decl_annotations_
VOID AgxwPagingUnregisterSystemContextLocked(
    PAGXW_ADAPTER Adapter, PVOID Context)
{
    ULONG index;

    if (Adapter == NULL || Context == NULL) {
        return;
    }
    for (index = 0u; index < Adapter->PagingCtxRegCount; index++) {
        if (Adapter->PagingCtxReg[index].Context == Context) {
            if (Adapter->PagingCtxRegOverflowCount > 0u) {
                ULONG last = --Adapter->PagingCtxRegOverflowCount;
                Adapter->PagingCtxReg[index].Context =
                    Adapter->PagingCtxRegOverflow[last].Context;
                Adapter->PagingCtxReg[index].IsCompanion =
                    Adapter->PagingCtxRegOverflow[last].IsCompanion;
            } else {
                Adapter->PagingCtxReg[index] =
                    Adapter->PagingCtxReg[Adapter->PagingCtxRegCount - 1u];
                Adapter->PagingCtxRegCount--;
            }
            return;
        }
    }
    for (index = 0u; index < Adapter->PagingCtxRegOverflowCount; index++) {
        if (Adapter->PagingCtxRegOverflow[index].Context == Context) {
            Adapter->PagingCtxRegOverflow[index] =
                Adapter->PagingCtxRegOverflow[
                    Adapter->PagingCtxRegOverflowCount - 1u];
            Adapter->PagingCtxRegOverflowCount--;
            return;
        }
    }
}

NTSTATUS AgxwPagingFailClosed(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_BUILDPAGINGBUFFER *Args,
    NTSTATUS InternalStatus,
    BOOLEAN ProcessLatched)
{
    BOOLEAN poison = FALSE;

    if (Adapter != NULL) {
        /* A kept failure replaces any dropped-update record: it is the
         * event that ends this boot. Boot 2 (L2): its process too. An
         * UPDATE's was latched under DeviceLock by BuildPagingBuffer before
         * the lock was released (ProcessLatched); otherwise, and for any
         * other operation, the record names no process (0, 0xffffffff): not
         * every caller holds DeviceLock, so the process list is not read
         * here. */
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureLatchedDetail,
            InterlockedCompareExchange(&Adapter->PagingFailureDetail, 0, 0));
        if (!ProcessLatched) {
            (VOID)InterlockedExchange(&Adapter->PagingFailureLatchedProcessId, 0);
            (VOID)InterlockedExchange(&Adapter->PagingFailureLatchedProcessFlags, (LONG)0xffffffffu);
        }
        (VOID)InterlockedExchange(&Adapter->PagingFailureLatched, 1);
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureStatus, (LONG)InternalStatus);
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureOperation,
            Args != NULL ? (LONG)Args->Operation : -1);
        (VOID)InterlockedIncrement(&Adapter->PagingFailureCount);
        /* Malformed or unrepresentable mapping input is refused before live
         * state changes and must not permanently disable an otherwise healthy
         * adapter.  Poison only statuses that prove retained driver state or
         * the hardware contract itself is no longer trustworthy. */
        poison = InternalStatus == STATUS_INVALID_DEVICE_STATE ||
                 InternalStatus == STATUS_DEVICE_NOT_READY ||
                 InternalStatus == STATUS_DEVICE_REMOVED ||
                 InternalStatus == STATUS_IO_TIMEOUT ||
                 InternalStatus == STATUS_DATA_ERROR ||
                 InternalStatus == STATUS_INTERNAL_ERROR;
        if (poison)
            (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
        /* This path is exceptional, not frame telemetry. Persist the exact
         * already-captured shape once while still at PASSIVE_LEVEL so a
         * watchdog reset cannot erase the first refusal. */
        (VOID)InterlockedExchange(&Adapter->VaDiagDirty, 1);
        AgxwVaDiagFlushIfDirty(
            Adapter, AGXW_DIAG_PERSIST_FAILURE);
    }

    /* NOT legal on this path. dxgmms2 26100.9168 accepts only SUCCESS and a
     * genuine INSUFFICIENT_DMA_BUFFER from BuildPagingBuffer; every other
     * status, ALLOCATION_BUSY included, bugchecks 0x10E/0xB
     * (HARDWARE-ITERATIONS.md:3942-3945; boot 105 is this return). There is
     * no failure status VidMm tolerates, so client-process refusals are
     * dropped before reaching here (AgxwUpdatePageTableDropLocked) and only
     * the kept failures arrive. ALLOCATION_BUSY is kept as the least
     * misleading code; InternalStatus stays in the persisted record. */
    return STATUS_GRAPHICS_ALLOCATION_BUSY;
}

/* 0.51.0.0: On ARMv8 / Apple UAT, invalid (valid == 0) PTEs are never cached
 * in the TLB. When a Level-0 UPDATE_PAGE_TABLE writes only into currently
 * invalid hardware PTE slots (or creates a brand-new zeroed InitialUpdate leaf
 * twin with no shadow reclaim/zeroing of valid entries), waiting for a walked
 * process's in-flight GPU work to drain is unnecessary. Any Level != 0 update,
 * eviction, twin owner/level transition, or target slot that currently holds a
 * valid PTE returns FALSE and keeps the full AgxwPagingWalkedIdleWaitLocked.
 * DeviceLock held. */
static BOOLEAN AgxwUpdatePageTableCanSkipWalkedWaitLocked(
    PAGXW_ADAPTER Adapter,
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update)
{
    UINT flags;
    BOOLEAN use64k;
    BOOLEAN initial_update;
    uint64_t logical_page_size;
    uint32_t destination_index = 0u;
    uint32_t output_count = 0u;
    PHYSICAL_ADDRESS canonical;
    PAGXW_PAGE_TABLE_SHADOW shadow = NULL;
    uint32_t index;

    if (!AgxwUsesAgx3Backend(Adapter) || Update == NULL ||
        Update->PageTableLevel != 0u || Update->hProcess == NULL ||
        Update->PageTableAddress.CpuVirtual == NULL ||
        (((ULONG_PTR)Update->PageTableAddress.CpuVirtual) &
         (sizeof(uint64_t) - 1u)) != 0u ||
        Update->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL ||
        Update->Reserved0 != 0u || Update->pPageTableEntries == NULL ||
        Update->pPageTableEntries64KB != NULL)
        return FALSE;

    flags = AgxwUpdateFlagsValue(&Update->Flags);
    if ((flags & ~0xfu) != 0u || (flags & 0x4u) != 0u)
        return FALSE;
    initial_update = (flags & 0x2u) != 0u ? TRUE : FALSE;
    use64k = (flags & 0x8u) != 0u ? TRUE : FALSE;
    logical_page_size =
        use64k ? AGXW_WDDM_LARGE_PAGE_SIZE : AGXW_WDDM_PAGE_SIZE;

    if (!use64k &&
        ((Update->StartIndex % AGXW_PTE_GROUP_COALESCE_4K) != 0u ||
         (Update->NumPageTableEntries % AGXW_PTE_GROUP_COALESCE_4K) != 0u))
        return FALSE;

    if ((use64k
             ? agxw_update_page_table_span_64k(
                   Update->StartIndex, Update->NumPageTableEntries,
                   &destination_index, &output_count)
             : agxw_update_page_table_span(
                   0u, Update->StartIndex, Update->NumPageTableEntries,
                   AGXW_PTE_GROUP_COALESCE_4K, 0u,
                   &destination_index, &output_count)) != 0 ||
        output_count == 0u ||
        destination_index > agxw_page_table_entry_count(0u) ||
        output_count > agxw_page_table_entry_count(0u) - destination_index)
        return FALSE;

    canonical = MmGetPhysicalAddress(Update->PageTableAddress.CpuVirtual);
    if (canonical.QuadPart <= 0)
        return FALSE;

    if (!AgxwFindPageTableShadowByCanonicalPhysicalLocked(
            Adapter, (uint64_t)canonical.QuadPart, Update->hProcess, &shadow))
        return FALSE;

    if (shadow == NULL) {
        if (!initial_update || Adapter->PageTableShadows == NULL)
            return FALSE;
        for (index = 0u; index < Adapter->PageTableShadowCapacity; index++) {
            if (Adapter->PageTableShadows[index].InUse &&
                Adapter->PageTableShadows[index].CanonicalPhysicalAddress ==
                    (uint64_t)canonical.QuadPart)
                return FALSE;
        }
        return TRUE;
    }

    if (!AgxwPageTableShadowLiveValid(shadow) ||
        shadow->HardwareCpuAddress == NULL ||
        shadow->OwnerProcess != Update->hProcess)
        return FALSE;

    {
        UINT recorded_level = 0u;
        BOOLEAN recorded = AgxwTwinLevelLocked(shadow, &recorded_level);

        if (recorded && recorded_level != 0u)
            return FALSE;

        if (initial_update) {
            uint64_t base_va = 0u;
            BOOLEAN base_known =
                AgxwLeafUpdateBaseVa(Update, logical_page_size, &base_va);
            UCHAR leaf_initial_unit =
                ((flags & 6u) == 2u && base_known &&
                 output_count < agxw_page_table_entry_count(0u))
                    ? (use64k ? 2u : 1u)
                    : 0u;
            BOOLEAN continued_initial =
                leaf_initial_unit != 0u &&
                shadow->LeafInitialUnit == leaf_initial_unit &&
                recorded && shadow->TableUnit == leaf_initial_unit &&
                shadow->LeafBaseState == AGXW_LEAF_BASE_KNOWN &&
                shadow->LeafBaseVa == base_va;

            if (!continued_initial) {
                const volatile LONG64 *all =
                    (const volatile LONG64 *)shadow->HardwareCpuAddress;
                const uint32_t total = agxw_page_table_entry_count(0u);
                for (index = 0u; index < total; index++) {
                    if (((uint64_t)all[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
                        return FALSE;
                }
                return TRUE;
            }
        }
    }

    {
        const volatile LONG64 *hw =
            (const volatile LONG64 *)shadow->HardwareCpuAddress +
            destination_index;
        for (index = 0u; index < output_count; index++) {
            if (((uint64_t)hw[index] & NTASI_AGX_UAT_PTE_VALID) != 0u)
                return FALSE;
        }
    }
    return TRUE;
}

/* 0.51.0.0: Inspect COPY_PAGE_TABLE_ENTRIES ranges under DeviceLock to narrow
 * the walked-process idle wait to a single known destination->OwnerProcess
 * when every range targets the same owner; fall back to AnyProcess = TRUE on
 * any unknown or multi-owner copy. */
static BOOLEAN AgxwCopyPageTableSingleOwnerLocked(
    PAGXW_ADAPTER Adapter, HANDLE SystemProcess,
    const DXGK_BUILDPAGINGBUFFER_COPYPAGETABLEENTRIES *Copy,
    HANDLE *OwnerOut, BOOLEAN *HasWorkOut)
{
    AGXW_TWIN_READER reader;
    uint64_t root = 0u;
    HANDLE owner = NULL;
    BOOLEAN has_work = FALSE;
    UINT range;

    *OwnerOut = NULL;
    *HasWorkOut = FALSE;
    if (Copy == NULL || Copy->NumRanges == 0u)
        return TRUE;
    if (Copy->pRanges == NULL || SystemProcess == NULL ||
        !AgxwProcessPagingRootLocked(Adapter, SystemProcess, &root))
        return FALSE;
    RtlZeroMemory(&reader, sizeof(reader));
    reader.Adapter = Adapter;
    for (range = 0u; range < Copy->NumRanges; range++) {
        const DXGK_BUILDPAGINGBUFFER_COPY_RANGE *r = &Copy->pRanges[range];
        PAGXW_PAGE_TABLE_SHADOW destination;

        if (r->NumPageTableEntries == 0u)
            continue;
        has_work = TRUE;
        destination = AgxwCopyRangeTwinLocked(
            Adapter, &reader, root, (uint64_t)r->DstPageTableAddress,
            NTASI_AGX_UAT_PERM_W);
        if (destination == NULL || destination->OwnerProcess == NULL)
            return FALSE;
        if (owner == NULL)
            owner = destination->OwnerProcess;
        else if (owner != destination->OwnerProcess)
            return FALSE;
    }
    *OwnerOut = owner;
    *HasWorkOut = has_work;
    return TRUE;
}

_Use_decl_annotations_
NTSTATUS AgxwBuildPagingBuffer(
    CONST HANDLE hAdapter,
    DXGKARG_BUILDPAGINGBUFFER *pBuildPagingBuffer)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    struct agxw_paging_dma_token token;
    BOOLEAN emit_token;
    BOOLEAN packet_token_required = FALSE;
    BOOLEAN paging_lock_held = FALSE;
    BOOLEAN shadow_gate_acquired = FALSE;
    BOOLEAN process_latched = FALSE;
    UINT pctx = AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN;
    NTSTATUS status;

    if (adapter == NULL || pBuildPagingBuffer == NULL) {
        return AgxwPagingFailClosed(
            adapter, pBuildPagingBuffer, STATUS_INVALID_PARAMETER, FALSE);
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return AgxwPagingFailClosed(
            adapter, NULL, STATUS_INVALID_DEVICE_STATE, FALSE);
    }

    /* Per-operation census (IRQL-safe increments).  Runs BEFORE any FailClosed
     * or the switch so a rejected operation is still recorded.  UPDATE_PAGE_
     * TABLE / FLUSH_TLB are counted in the success path; MAP/UNMAP and any
     * unexpected operation code are counted here so the exact operation mix
     * dxgmms2 sends for the interlock is visible. */
    switch (pBuildPagingBuffer->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpMapCount);
        break;
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpUnmapCount);
        break;
    case DXGK_OPERATION_UPDATE_PAGE_TABLE:
    case DXGK_OPERATION_FLUSH_TLB:
        break; /* counted in the success path below */
    /* Part 8: the VIRTUAL ops by their own operation, so the other codes'
     * last code stays readable; all three are paging evidence (PART8 group,
     * throttled like GROUPS). */
    case DXGK_OPERATION_VIRTUAL_TRANSFER:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpVirtualTransferCount);
        (VOID)InterlockedOr(&adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_CENSUS);
        break;
    case DXGK_OPERATION_VIRTUAL_FILL:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpVirtualFillCount);
        (VOID)InterlockedOr(&adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_CENSUS);
        break;
    default:
        (VOID)InterlockedIncrement(&adapter->VaDiagOpOtherCount);
        (VOID)InterlockedExchange(
            &adapter->VaDiagOpOtherLastCode,
            (LONG)pBuildPagingBuffer->Operation);
        (VOID)InterlockedOr(&adapter->PagingEvidencePending, AGXW_PAGING_EVIDENCE_CENSUS);
        (VOID)InterlockedExchange(&adapter->VaDiagDirty, 1);
        AgxwVaDiagFlushIfDirty(
            adapter, AGXW_DIAG_PERSIST_SUCCESS);
        break;
    }

    /* Ordinary CPU-virtual work needs a non-empty scheduler packet. With zero
     * emitted bytes dxgmms2 can skip SubmitCommand and strand the monitored
     * paging fence. Microsoft separately requires paging-process table
     * initialization to arrive with pDmaBuffer == NULL and be applied
     * immediately, so that exact CPU UPDATE shape intentionally emits no
     * token and has no scheduler fence to acknowledge. */
    emit_token = pBuildPagingBuffer->pDmaBuffer != NULL ? TRUE : FALSE;
    if (!emit_token &&
        (pBuildPagingBuffer->Operation != DXGK_OPERATION_UPDATE_PAGE_TABLE ||
         pBuildPagingBuffer->UpdatePageTable.UpdateMode !=
             DXGK_PAGETABLEUPDATE_CPU_VIRTUAL)) {
        return AgxwPagingFailClosed(
            adapter, pBuildPagingBuffer, STATUS_INVALID_PARAMETER, FALSE);
    }
    AgxwPagingLock(adapter);
    paging_lock_held = TRUE;
    if (!AgxwPagingAdapterReady(adapter)) {
        AgxwPagingUnlock(adapter);
        paging_lock_held = FALSE;
        return AgxwPagingFailClosed(
            adapter, pBuildPagingBuffer, STATUS_DEVICE_NOT_READY, FALSE);
    }
    if (emit_token) {
        BOOLEAN aligned =
            (((ULONG_PTR)pBuildPagingBuffer->pDmaBuffer) &
             (PAGE_SIZE - 1u)) == 0u;

        /* Classify the paging stream by its own context handle (the semantic
         * bit, not an address heuristic).  The UpdateGpuVirtualAddress
         * companion (SystemContext on an ordinary user device) must token
         * EVERY op so its packet submits and the monitored fence advances; a
         * byte-free companion op strands the fence at N forever (the device-
         * open / vkcompute hang).  The adapter-global paging context
         * (SystemContext on the system paging device) keeps the 0.1.161-proven
         * aligned-packet-start rule -- dxgkrnl completes its byte-free packets
         * inline and waits on them synchronously, so forcing them through the
         * scheduler wedged CreateSynchronizationObject (0.1.162).  An unknown
         * handle falls back to the conservative aligned-start rule. */
        pctx = AgxwPagingClassifySystemContextLocked(
            adapter, pBuildPagingBuffer->hSystemContext);
        if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) {
            /* 0.19.18.0 K1: no longer records the handle's low word. */
            (VOID)InterlockedIncrement(&adapter->VaDiagClsCompanionCount);
        } else if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL) {
            (VOID)InterlockedIncrement(&adapter->VaDiagClsGlobalCount);
        } else {
            (VOID)InterlockedIncrement(&adapter->VaDiagClsUnknownCount);
        }

        packet_token_required =
            (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) ? TRUE : aligned;

        if (packet_token_required &&
            pBuildPagingBuffer->DmaSize <
                (UINT)sizeof(struct agxw_paging_dma_token)) {
            if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION || aligned) {
                /* Never strand a companion, and keep the aligned-start
                 * retriable path: ask dxgmms2 for a larger buffer. */
                AgxwPagingUnlock(adapter);
                paging_lock_held = FALSE;
                return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
            }
            /* Unaligned continuation on a non-companion stream with no room:
             * degrade to byte-free rather than looping on
             * INSUFFICIENT_DMA_BUFFER (the 0.1.162 spin). */
            packet_token_required = FALSE;
        }
    }

    switch (pBuildPagingBuffer->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        /* Rulings 2 and 3: waited for, bounded, never refused for a busy
         * owner or the display's hold (AgxwApertureRequestLocked). */
        status = AgxwApertureRequestLocked(
            adapter, pBuildPagingBuffer, &paging_lock_held);
        break;
    case DXGK_OPERATION_UPDATE_PAGE_TABLE: {
        BOOLEAN skipped_walked_wait =
            AgxwUpdatePageTableCanSkipWalkedWaitLocked(
                adapter, &pBuildPagingBuffer->UpdatePageTable);
        if (!skipped_walked_wait) {
            /* Boot 2 (M3, case B): nothing of a walked process's tables changes
             * while its work is in flight. */
            status = AgxwPagingWalkedIdleWaitLocked(
                adapter, pBuildPagingBuffer->UpdatePageTable.hProcess, FALSE,
                (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, &paging_lock_held);
            if (!NT_SUCCESS(status)) {
                AgxwCaptureUpdate(adapter, &pBuildPagingBuffer->UpdatePageTable, TRUE);
                break;
            }
        }
        status = AgxwUpdatePageTable(
            adapter, &pBuildPagingBuffer->UpdatePageTable);
        if (status == STATUS_DEVICE_BUSY &&
            InterlockedCompareExchange(
                &adapter->PagingFailureDetail, 0, 0) ==
                (LONG)AGXW_PAGING_DETAIL_SHADOW_DISPLAY_ACTIVE &&
            pBuildPagingBuffer->UpdatePageTable.hAllocation != NULL) {
            /* A direct primary still sits in DisplayScanoutSurfaces[] (e.g.
             * during a resolution/mode switch or VidMm eviction). Ask the
             * display worker to hand off scanout to the driver-owned inherited
             * buffer if currently displayed, unmap it from DCP DART, and
             * release its display references, then retry UPDATE_PAGE_TABLE. */
            const ULONGLONG display_deadline =
                KeQueryInterruptTime() +
                (ULONGLONG)AGXW_PAGING_DISPLAY_REMOVAL_WAIT_MS * 10000u;

            AgxwDisplayRevokeAllocationLocked(
                adapter, pBuildPagingBuffer->UpdatePageTable.hAllocation);
            AgxwDisplayRequestApertureRemoval(adapter);
            (VOID)InterlockedIncrement(&adapter->PagingDisplayRemovals);
            while (status == STATUS_DEVICE_BUSY &&
                   InterlockedCompareExchange(
                       &adapter->PagingFailureDetail, 0, 0) ==
                       (LONG)AGXW_PAGING_DETAIL_SHADOW_DISPLAY_ACTIVE) {
                if (KeQueryInterruptTime() >= display_deadline ||
                    AgxwDisplayApertureRemovalState(adapter) == 3) {
                    break;
                }
                /* Re-kick removal on each pass in case a concurrent DIRQL flip
                 * retired a surface slot after the previous scan completed. */
                AgxwDisplayRequestApertureRemoval(adapter);
                AgxwPagingUnlock(adapter);
                paging_lock_held = FALSE;
                AgxwDisplayWaitApertureRemoval(adapter, -10000ll);
                AgxwPagingLock(adapter);
                paging_lock_held = TRUE;
                if (!AgxwPagingAdapterReady(adapter)) {
                    status = STATUS_DEVICE_NOT_READY;
                    break;
                }
                status = AgxwPagingWalkedIdleWaitLocked(
                    adapter, pBuildPagingBuffer->UpdatePageTable.hProcess,
                    FALSE, (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE,
                    &paging_lock_held);
                if (!NT_SUCCESS(status)) {
                    break;
                }
                skipped_walked_wait = FALSE;
                status = AgxwUpdatePageTable(
                    adapter, &pBuildPagingBuffer->UpdatePageTable);
            }
            AgxwDisplayEndAllocationRevoke(adapter);
        }
        if (status == STATUS_DEVICE_BUSY &&
            InterlockedCompareExchange(
                &adapter->PagingFailureDetail, 0, 0) ==
                AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE) {
            /* The exact fallback leaf is retained by GPU work.  UPDATE has
             * published nothing, and BuildPagingBuffer is PASSIVE, so wait
             * outside DeviceLock for completion's ownership gate.  Reacquire
             * the lock and rebuild the entire transaction from the original
             * callback arguments; generation/source validation is repeated
             * by AgxwUpdatePageTable before anything can commit. Boot 2 (M1):
             * the bound runs from here. */
            const ULONGLONG writer_since = KeQueryInterruptTime();

            AgxwPagingUnlock(adapter);
            paging_lock_held = FALSE;
            status = AgxwAcquireAllocationShadowSubmission(adapter);
            if (NT_SUCCESS(status)) {
                shadow_gate_acquired = TRUE;
                AgxwPagingLock(adapter);
                paging_lock_held = TRUE;
                if (!AgxwPagingAdapterReady(adapter)) {
                    status = STATUS_DEVICE_NOT_READY;
                } else if (!NT_SUCCESS(status = AgxwPagingWalkedIdleWaitLocked(
                               adapter, pBuildPagingBuffer->UpdatePageTable.hProcess, FALSE,
                               (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, &paging_lock_held))) {
                    /* Boot 2 (M3): the lock was released; the walked check
                     * again, and an off not confirmed stands. */
                } else {
                    skipped_walked_wait = FALSE;
                    status = AgxwUpdatePageTable(
                        adapter,
                        &pBuildPagingBuffer->UpdatePageTable);
                    /* Boot 2 (M1; the independent review's M1): the gate is
                     * free while a read reference holds the binding (it takes
                     * no gate), so the bound is waited out here: the UPDATE is
                     * re-run after each 10 ms wait outside DeviceLock, from its
                     * arguments, until the writer clears or the bound (the
                     * firmware's job timeout, from the first 185) has really
                     * elapsed. The M3 walked check is made again after each
                     * release of the lock. */
                    while (status == STATUS_DEVICE_BUSY &&
                           InterlockedCompareExchange(
                               &adapter->PagingFailureDetail, 0, 0) ==
                               AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE &&
                           KeQueryInterruptTime() - writer_since <
                               AgxwPagingOwnerWait100nsLocked(adapter)) {
                        if (AgxwUsesAgx3Backend(adapter)) {
                            AgxwG17RenderPrepareIdleWaitLocked(adapter);
                            AgxwPagingUnlock(adapter);
                            paging_lock_held = FALSE;
                            AgxwG17RenderWaitIdleEvent(adapter, -10000ll);
                        } else {
                            LARGE_INTEGER interval;

                            interval.QuadPart = -(LONGLONG)AGXW_PAGING_OWNER_POLL_MS * 10000;
                            AgxwPagingUnlock(adapter);
                            paging_lock_held = FALSE;
                            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
                        }
                        AgxwPagingLock(adapter);
                        paging_lock_held = TRUE;
                        if (!AgxwPagingAdapterReady(adapter)) {
                            status = STATUS_DEVICE_NOT_READY;
                            break;
                        }
                        status = AgxwPagingWalkedIdleWaitLocked(
                            adapter, pBuildPagingBuffer->UpdatePageTable.hProcess, FALSE,
                            (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, &paging_lock_held);
                        if (!NT_SUCCESS(status))
                            break;
                        status = AgxwUpdatePageTable(
                            adapter, &pBuildPagingBuffer->UpdatePageTable);
                    }
                    /* Part 4: GPU work still writes the binding after the
                     * gate's wait: the same holder past the same bound. */
                    if (status == STATUS_DEVICE_BUSY &&
                        InterlockedCompareExchange(
                            &adapter->PagingFailureDetail, 0, 0) ==
                            AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE)
                        status = AgxwUpdatePageTablePastBoundLocked(
                            adapter, &pBuildPagingBuffer->UpdatePageTable,
                            status);
                }
            } else if (status == STATUS_IO_TIMEOUT &&
                       AgxwUsesAgx3Backend(adapter)) {
                /* Part 4: the gate held past its bound by GPU work (class
                 * A): the GPU off, then the UPDATE, not a failure. */
                AgxwPagingLock(adapter);
                paging_lock_held = TRUE;
                status = AgxwPagingAdapterReady(adapter)
                             ? AgxwUpdatePageTablePastBoundLocked(
                                   adapter,
                                   &pBuildPagingBuffer->UpdatePageTable,
                                   status)
                             : STATUS_DEVICE_NOT_READY;
            }
        }
        if (!NT_SUCCESS(status) && status != STATUS_DEVICE_BUSY) {
            /* Never-fail client paging: a droppable refusal becomes an
             * invalidation, a process mark and SUCCESS. The shadow-writer
             * retry above (DEVICE_BUSY) is never dropped. */
            if ((!paging_lock_held && !shadow_gate_acquired) || skipped_walked_wait) {
                NTSTATUS walked;

                if (!paging_lock_held) {
                    AgxwPagingLock(adapter);
                    paging_lock_held = TRUE;
                }
                /* Boot 2 (M3): the drop changes entries; ensure walked idle wait
                 * ran if the lock was released or the fast path skipped it. */
                walked = AgxwPagingAdapterReady(adapter)
                             ? AgxwPagingWalkedIdleWaitLocked(
                                   adapter, pBuildPagingBuffer->UpdatePageTable.hProcess, FALSE,
                                   (UINT)DXGK_OPERATION_UPDATE_PAGE_TABLE, &paging_lock_held)
                             : STATUS_SUCCESS;
                if (!NT_SUCCESS(walked)) {
                    AgxwCaptureUpdate(adapter, &pBuildPagingBuffer->UpdatePageTable, TRUE);
                    status = walked;
                    break;
                }
            }
            if (paging_lock_held && AgxwPagingAdapterReady(adapter))
                status = AgxwUpdatePageTableDropLocked(
                    adapter, &pBuildPagingBuffer->UpdatePageTable, status);
            /* Part 8 ((c), (d)): what the drop keeps takes the one exit. */
            if (!NT_SUCCESS(status) && paging_lock_held && AgxwPagingAdapterReady(adapter))
                status = AgxwUpdatePageTableNotEstablishedLocked(
                    adapter, &pBuildPagingBuffer->UpdatePageTable, status);
        }
        if (!NT_SUCCESS(status))
            AgxwCaptureUpdate(
                adapter, &pBuildPagingBuffer->UpdatePageTable, TRUE);
        break;
    }
    case DXGK_OPERATION_FLUSH_TLB:
        status = AgxwFlushTlb(adapter, &pBuildPagingBuffer->FlushTlb);
        break;
    case DXGK_OPERATION_TRANSFER:
        /* Stage 5 / Option A: the CPU performs the move and no DMA bytes are
         * consumed; see AgxwMemoryPagingTransferLocked. DeviceLock is held. */
        status = AgxwMemoryPagingTransferLocked(
            adapter, pBuildPagingBuffer);
        break;
    case DXGK_OPERATION_FILL:
        /* Option A: real CPU fill of Local Segment 2 (32-bit pattern, WC +
         * write-buffer flush). DeviceLock is already held. */
        status = AgxwMemoryPagingFillLocked(
            adapter, pBuildPagingBuffer);
        break;
    case DXGK_OPERATION_VIRTUAL_TRANSFER:
    {
        /* 0.1.846 measured this exactly: every virtual paging operation on this
         * hardware arrives on the adapter-global paging context, which is
         * rootless, so a companion device's VmId is never on offer.  Take the
         * process the fill path already proves works, and pass the user VM only
         * when a companion really did carry the request; VmId 0 tells the
         * transfer to resolve through the allocation instead of a UAT root. */
        HANDLE paging_process =
            AgxwPagingProcessFromSystemContextLocked(
                adapter, pBuildPagingBuffer->hSystemContext);
        PAGXW_DEVICE paging_device =
            AgxwPagingDeviceFromSystemContextLocked(
                adapter, pBuildPagingBuffer->hSystemContext);

        if (paging_process == NULL && !AgxwUsesAgx3Backend(adapter)) {
            (VOID)InterlockedExchange(
                &adapter->PagingFailureDetail,
                AGXW_PAGING_DETAIL_VIRTUAL_TRANSFER_NO_DEVICE +
                    (LONG)(pctx & 0xfu));
            status = STATUS_INVALID_HANDLE;
        } else {
            struct agxw_allocation_plan virtual_plan;
            const DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL *t =
                &pBuildPagingBuffer->TransferVirtual;
            BOOLEAN has_plan =
                AgxwGetAllocationPagingPlan(adapter, t->hAllocation, &virtual_plan);
            BOOLEAN is_local =
                has_plan && virtual_plan.native_local != 0u &&
                (virtual_plan.supported_segment_set & AGXW_LOCAL_SEGMENT_SET) != 0u;
            BOOLEAN use_aperture =
                (AgxwUsesAgx3Backend(adapter) &&
                 (!AgxwG17LocalPoolReady(adapter) || !is_local || paging_process == NULL)) ||
                (!AgxwUsesAgx3Backend(adapter) && has_plan && !is_local);

            /* Part 3 / Option A: aperture allocations (and all 16-resource G17
             * allocations) use the two-phase aperture op; G17 Local Segment 2
             * allocations (when the 1 GiB pool is ready) and G14 AGBP local
             * allocations use the real local-segment VIRTUAL_TRANSFER path. */
            if (!use_aperture) {
                status = AgxwMemoryPagingTransferVirtualLocked(
                    adapter, paging_process,
                    paging_device != NULL ? paging_device->VmId : 0u,
                    &pBuildPagingBuffer->TransferVirtual);
                /* Option A dual-segment (LOCAL | APERTURE) allocations can
                 * spill or evict to Aperture Segment 1; TransferVirtualLocked
                 * validates all pages before copying any byte, so fall back
                 * cleanly to the G17 aperture path when the pages are not in
                 * Local Segment 2. */
                if ((AgxwUsesAgx3Backend(adapter) ||
                     AgxwHardwareProfile(adapter)->id == AGXW_PROFILE_T6000_G13) &&
                    (status == STATUS_INVALID_ADDRESS ||
                     status == STATUS_NOT_FOUND ||
                     status == STATUS_INVALID_DEVICE_STATE)) {
                    use_aperture = TRUE;
                }
            }
            if (use_aperture)
                status = t->Flags.Reserved != 0u ||
                                 (UINT)t->TransferDirection > (UINT)DXGK_MEMORY_TRANSFER_LOCAL_TO_LOCAL
                             ? STATUS_INVALID_PARAMETER
                         : t->SourceVirtualAddress == 0u && t->TransferSizeInBytes != 0u
                             ? STATUS_INVALID_ADDRESS
                             : AgxwVirtualApertureOpLocked(
                                   adapter, paging_process, t->hAllocation,
                                   (UINT)DXGK_OPERATION_VIRTUAL_TRANSFER,
                                   t->AllocationOffsetInBytes, t->TransferSizeInBytes,
                                   t->SourceVirtualAddress, t->DestinationVirtualAddress, 0u);
        }
        break;
    }
    case DXGK_OPERATION_VIRTUAL_FILL:
    {
        HANDLE paging_process =
            AgxwPagingProcessFromSystemContextLocked(
                adapter, pBuildPagingBuffer->hSystemContext);

        if (paging_process == NULL && !AgxwUsesAgx3Backend(adapter)) {
            (VOID)InterlockedExchange(
                &adapter->PagingFailureDetail,
                AGXW_PAGING_DETAIL_VIRTUAL_FILL_NO_PROCESS +
                    (LONG)(pctx & 0xfu));
            status = STATUS_INVALID_HANDLE;
        } else {
            struct agxw_allocation_plan virtual_plan;
            const DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL *f =
                &pBuildPagingBuffer->FillVirtual;
            BOOLEAN has_plan =
                AgxwGetAllocationPagingPlan(adapter, f->hAllocation, &virtual_plan);
            BOOLEAN is_local =
                has_plan && virtual_plan.native_local != 0u &&
                (virtual_plan.supported_segment_set & AGXW_LOCAL_SEGMENT_SET) != 0u;
            BOOLEAN use_aperture =
                (AgxwUsesAgx3Backend(adapter) &&
                 (!AgxwG17LocalPoolReady(adapter) || !is_local || paging_process == NULL)) ||
                (!AgxwUsesAgx3Backend(adapter) && has_plan && !is_local);

            /* Part 3 / Option A: aperture allocations use the aperture op; G17
             * Local Segment 2 allocations use the real local VIRTUAL_FILL. */
            if (!use_aperture) {
                status = AgxwMemoryPagingFillVirtualLocked(
                    adapter, paging_process,
                    &pBuildPagingBuffer->FillVirtual);
                /* Option A dual-segment (LOCAL | APERTURE) allocations can
                 * spill or evict to Aperture Segment 1 (Boot 198 0x10e/0xb
                 * STATUS_INVALID_ADDRESS on Op 9). FillVirtualLocked validates
                 * all pages before writing any byte, so fall back cleanly to
                 * the G17 aperture path when the pages live in Aperture. */
                if ((AgxwUsesAgx3Backend(adapter) ||
                     AgxwHardwareProfile(adapter)->id == AGXW_PROFILE_T6000_G13) &&
                    (status == STATUS_INVALID_ADDRESS ||
                     status == STATUS_NOT_FOUND ||
                     status == STATUS_INVALID_DEVICE_STATE)) {
                    use_aperture = TRUE;
                }
            }
            if (use_aperture)
                status = AgxwVirtualApertureOpLocked(
                    adapter, paging_process, f->hAllocation,
                    (UINT)DXGK_OPERATION_VIRTUAL_FILL, f->AllocationOffsetInBytes,
                    f->FillSizeInBytes, 0u, f->DestinationVirtualAddress,
                    f->FillPattern);
        }
        break;
    }
    case DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES: {
        HANDLE copy_system_process =
            AgxwPagingProcessFromSystemContextLocked(
                adapter, pBuildPagingBuffer->hSystemContext);
        HANDLE copy_owner = NULL;
        BOOLEAN copy_has_work = FALSE;
        BOOLEAN single_owner =
            AgxwCopyPageTableSingleOwnerLocked(
                adapter, copy_system_process,
                &pBuildPagingBuffer->CopyPageTableEntries,
                &copy_owner, &copy_has_work);

        if (single_owner && !copy_has_work) {
            status = STATUS_SUCCESS;
        } else if (single_owner && copy_owner != NULL) {
            status = AgxwPagingWalkedIdleWaitLocked(
                adapter, copy_owner, FALSE,
                (UINT)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, &paging_lock_held);
            if (NT_SUCCESS(status)) {
                /* Re-verify destination owner if the wait released DeviceLock. */
                HANDLE verify_owner = NULL;
                BOOLEAN verify_has_work = FALSE;
                if (!AgxwCopyPageTableSingleOwnerLocked(
                        adapter, copy_system_process,
                        &pBuildPagingBuffer->CopyPageTableEntries,
                        &verify_owner, &verify_has_work) ||
                    (verify_has_work && verify_owner != copy_owner)) {
                    status = AgxwPagingWalkedIdleWaitLocked(
                        adapter, NULL, TRUE,
                        (UINT)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES,
                        &paging_lock_held);
                }
            }
        } else {
            /* Boot 2 (M3, case B): fallback to AnyProcess when destination
             * owners span multiple processes or cannot be resolved upfront. */
            status = AgxwPagingWalkedIdleWaitLocked(
                adapter, NULL, TRUE,
                (UINT)DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES, &paging_lock_held);
        }
        if (!NT_SUCCESS(status))
            break;
        /* Part 4: defensively (AgxwCopyPageTableEntriesLocked). */
        status = AgxwCopyPageTableEntriesLocked(
            adapter, copy_system_process,
            &pBuildPagingBuffer->CopyPageTableEntries);
        break;
    }
    case DXGK_OPERATION_DISCARD_CONTENT:
        /* Option A: validate local/aperture discard target, drop dirty state,
         * and issue memory barrier. Safe for NULL hAllocation. */
        status = AgxwMemoryPagingDiscardContentLocked(
            adapter, pBuildPagingBuffer);
        break;
    case DXGK_OPERATION_NOTIFY_RESIDENCY:
        /* When VidMm notifies eviction (Resident == 0), flush any GPU-dirty
         * shadow pages while the source PFNs are still locked and detach all
         * source aliases / CpuAuthShadowHead links before VidMm unlocks them. */
        if (pBuildPagingBuffer->NotifyResidency.hAllocation != NULL &&
            pBuildPagingBuffer->NotifyResidency.Resident == 0u) {
            AgxwDetachAllocationSourceAliasesByHandleLocked(
                adapter, pBuildPagingBuffer->NotifyResidency.hAllocation, TRUE);
        }
        status = STATUS_SUCCESS;
        break;
    default:
        /* Anything still unimplemented is refused rather than reported as a
         * move that did not happen. */
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    /* Boot 2 (L2): a kept UPDATE failure's process, latched while DeviceLock
     * still makes the process list readable. */
    if (!NT_SUCCESS(status) && paging_lock_held &&
        pBuildPagingBuffer->Operation == DXGK_OPERATION_UPDATE_PAGE_TABLE) {
        AgxwPagingLatchProcessLocked(adapter, pBuildPagingBuffer->UpdatePageTable.hProcess);
        process_latched = TRUE;
    }
    if (paging_lock_held) {
        AgxwPagingUnlock(adapter);
        paging_lock_held = FALSE;
    }
    if (shadow_gate_acquired) {
        AgxwReleaseAllocationShadowSubmission(adapter);
        shadow_gate_acquired = FALSE;
    }
    AgxwPagingPersistEvidence(adapter);
    if (!NT_SUCCESS(status)) {
        return AgxwPagingFailClosed(adapter, pBuildPagingBuffer, status, process_latched);
    }

    /* The first token can already be scheduler-visible while dxgmms2 keeps
     * issuing byte-free CPU operations for this VA transaction.  Extend the
     * retained terminal to a quiet interval after this successful operation;
     * no hardware, allocation, or fallible paging work is introduced here. */
    AgxwCompletionNotePagingActivity(adapter);

    /* VA-interlock triage census (successful operations only).  The zero
     * page anchor at 1ull<<32 is the FIRST bind of every Honeykrisp device
     * open, so an UPDATE_PAGE_TABLE covering it proves dxgkrnl executed the
     * deferred UpdateGpuVirtualAddress ops; its absence proves the op was
     * parked upstream.  Token-vs-byte-free counts expose the "zero emitted
     * bytes lets dxgmms2 skip SubmitCommand and strand the monitored
     * fence" hazard documented above. */
    (VOID)InterlockedExchange(
        &adapter->VaDiagLastDmaSize, (LONG)pBuildPagingBuffer->DmaSize);
    if (pBuildPagingBuffer->Operation == DXGK_OPERATION_UPDATE_PAGE_TABLE) {
        uint64_t first_va = (uint64_t)
            pBuildPagingBuffer->UpdatePageTable.FirstPteVirtualAddress;

        UINT upt_flags = *(const UINT *)
            (const void *)&pBuildPagingBuffer->UpdatePageTable.Flags;
        LONG upt_info =
            ((LONG)pBuildPagingBuffer->UpdatePageTable.PageTableLevel << 24) |
            ((LONG)pBuildPagingBuffer->UpdatePageTable.UpdateMode << 16) |
            (pBuildPagingBuffer->UpdatePageTable.hAllocation != NULL
                 ? 0x100 : 0) |
            (pBuildPagingBuffer->UpdatePageTable.hProcess != NULL ? 0x1 : 0);

        (VOID)InterlockedIncrement(&adapter->VaDiagUptCount);
        /* Capture the distinguisher fields split by the token decision.  The
         * companion's stranded op lands in the byte-free slot; the residency
         * op that must stay byte-free lands there too -- comparing their VA /
         * flags / level / mode / alloc / process reveals a robust rule to
         * replace the fragile alignment heuristic. */
        if (emit_token && packet_token_required) {
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastTokUptVaLow, (LONG)(uint32_t)first_va);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastTokUptVaHigh,
                (LONG)(uint32_t)(first_va >> 32));
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastTokUptFlags, (LONG)upt_flags);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastTokUptInfo, upt_info);
        } else {
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastBfUptVaLow, (LONG)(uint32_t)first_va);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastBfUptVaHigh,
                (LONG)(uint32_t)(first_va >> 32));
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastBfUptFlags, (LONG)upt_flags);
            (VOID)InterlockedExchange(
                &adapter->VaDiagLastBfUptInfo, upt_info);
        }
        (VOID)InterlockedExchange(&adapter->VaDiagDirty, 1);
        if (first_va >= AGXW_HONEYKRISP_ZERO_PAGE_BASE &&
            first_va < AGXW_HONEYKRISP_ZERO_PAGE_BASE +
                       AGXW_HONEYKRISP_ZERO_PAGE_SPAN) {
            (VOID)InterlockedIncrement(&adapter->VaDiagUptZeroPageCount);
            (VOID)InterlockedExchange(
                &adapter->VaDiagUptZeroPageLevel,
                (LONG)pBuildPagingBuffer->UpdatePageTable.PageTableLevel);
            (VOID)InterlockedExchange(&adapter->VaDiagDirty, 1);
        }
    } else if (pBuildPagingBuffer->Operation == DXGK_OPERATION_FLUSH_TLB) {
        (VOID)InterlockedIncrement(&adapter->VaDiagFlushTlbCount);
    }

    if (!emit_token || !packet_token_required) {
        (VOID)InterlockedIncrement(&adapter->VaDiagByteFreeCount);
        if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) {
            /* Should stay at ~0 once the rule holds: a byte-free companion op
             * strands its monitored fence. */
            (VOID)InterlockedIncrement(&adapter->VaDiagCompanionBfCount);
        }
        AgxwVaDiagFlushIfDirty(
            adapter, AGXW_DIAG_PERSIST_SUCCESS);
        return STATUS_SUCCESS;
    }
    if (pctx == AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) {
        (VOID)InterlockedIncrement(&adapter->VaDiagCompanionTokCount);
    }

    /* The operation itself is complete in the CPU aliases. Emit one durable
     * no-op token solely to force the paging SubmitCommand boundary; that
     * DDI reports DMA_COMPLETED and lets dxgkrnl advance the monitored
     * UpdateGpuVirtualAddress fence. The cursor is advanced by eight bytes so
     * dxgmms2 accounts the emitted bytes. Token emission is per PACKET, not
     * per operation: aligned packet starts and each packet on a tracked
     * (UpdateGpuVirtualAddress companion) buffer get exactly one token, so no
     * interlock bind slips through byte-free, while all other operations stay
     * byte-free and keep VidMm's immediate CPU completion. */
    token.magic = AGXW_PAGING_DMA_TOKEN_MAGIC;
    token.version = AGXW_PAGING_DMA_TOKEN_VERSION;
    token.operation = (uint16_t)pBuildPagingBuffer->Operation;
    RtlCopyMemory(pBuildPagingBuffer->pDmaBuffer, &token, sizeof(token));
    pBuildPagingBuffer->pDmaBuffer =
        (UCHAR *)pBuildPagingBuffer->pDmaBuffer + sizeof(token);
    (VOID)InterlockedIncrement(&adapter->VaDiagTokenCount);
    AgxwVaDiagFlushIfDirty(
        adapter, AGXW_DIAG_PERSIST_SUCCESS);
    /* DmaSize is the input capacity, not an output cursor.  The WDDM paging
     * ABI records consumption solely by advancing pDmaBuffer; Microsoft's
     * render-only and compute-only samples both preserve DmaSize.  Mutating
     * both fields corrupts dxgmms2's packet accounting on a reused paging
     * buffer. */
    return STATUS_SUCCESS;
}
