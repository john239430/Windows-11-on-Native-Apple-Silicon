/* SPDX-License-Identifier: MIT */
#include "AppleAgxWddmMemoryInternal.h"

static NTSTATUS AgxwMemoryCopyCompleteFallbackToBufferLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    PVOID Destination, SIZE_T Length, SIZE_T *FailedPage,
    ULONG *FailedState);
static VOID AgxwDisplayCompatibilityCopyTrace(
    PAGXW_ADAPTER Adapter,
    enum agxw_display_compatibility_copy_stage Stage,
    NTSTATUS Status, SIZE_T PageIndex, ULONG PageState,
    enum agxw_display_compatibility_copy_source Source,
    SIZE_T Length);

/* DeviceLock is held at IRQL <= APC_LEVEL.  The diagnostic display worker
 * enters at PASSIVE_LEVEL, then ExAcquireFastMutex(DcpRuntimeLock) raises it
 * to APC_LEVEL before this helper is called.  The copy path is nonpageable;
 * its reserved-alias mapping helpers have the same APC ceiling.  Requiring
 * exact PASSIVE here made every diagnostic/inherited-framebuffer copy reject
 * at ENTRY even though the allocation and aperture ledger were valid.
 *
 * PrimaryAddress is an aperture segment offset, not an
 * allocation-relative byte offset. Prove that every covered page is still
 * mapped to this canonical allocation, then copy from the PFNs snapshotted
 * while VidMm's MAP_APERTURE_SEGMENT MDL was valid. */
_Use_decl_annotations_
BOOLEAN AgxwCopyApertureAllocationToBufferLocked(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t ApertureOffset, PVOID Destination, SIZE_T Length)
{
    AGXW_ALLOCATION *allocation;
    uint64_t supplied_offset = ApertureOffset;
    NTSTATUS resolve_status;
    SIZE_T first_page;
    SIZE_T first_byte;
    SIZE_T required_pages;
    SIZE_T covered_pages = 0u;
    SIZE_T copied_bytes = 0u;

    if (Adapter == NULL)
        return FALSE;
    (VOID)InterlockedIncrement(
        &Adapter->DisplayCompatibilityCopyAttemptCount);
    AgxwDisplayCompatibilityCopyTrace(
        Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_ENTRY, STATUS_PENDING,
        MAXSIZE_T, 0u, AGXW_DISPLAY_COMPAT_COPY_SOURCE_NONE, Length);

    allocation = AgxwAllocationFromDriverHandle(
        AllocationHandle, Adapter);
    if (allocation == NULL || Destination == NULL || Length == 0u ||
        Length > allocation->Plan.allocation_size ||
        Adapter->AperturePagePfns == NULL ||
        Adapter->ApertureMappings == NULL ||
        KeGetCurrentIrql() > APC_LEVEL) {
        AgxwDisplayCompatibilityCopyTrace(
            Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_ENTRY,
            STATUS_INVALID_PARAMETER, MAXSIZE_T, 0u,
            AGXW_DISPLAY_COMPAT_COPY_SOURCE_NONE, Length);
        return FALSE;
    }
    resolve_status = AgxwResolveDisplayApertureOffsetLocked(
        Adapter, allocation, Length, &ApertureOffset, NULL);
    AgxwDisplayCompatibilityCopyTrace(
        Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_RESOLVE, resolve_status,
        MAXSIZE_T, 0u, AGXW_DISPLAY_COMPAT_COPY_SOURCE_NONE, Length);
    if (resolve_status == STATUS_NOT_FOUND && supplied_offset == 0u) {
        SIZE_T failed_page = MAXSIZE_T;
        ULONG failed_state = 0u;
        ULONG failed_predicate = AGXW_CDD_FB_PRED_NONE;
        NTSTATUS fallback_status = AgxwMemoryCompleteFallbackReadyLocked(
            Adapter, allocation, TRUE, TRUE,
            FALSE, &failed_page, &failed_predicate);
        (VOID)failed_predicate;

        AgxwDisplayCompatibilityCopyTrace(
            Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_FALLBACK_VALIDATE,
            fallback_status, failed_page, failed_state,
            AGXW_DISPLAY_COMPAT_COPY_SOURCE_FALLBACK_BACKING, Length);
        if (!NT_SUCCESS(fallback_status))
            return FALSE;
        fallback_status = AgxwMemoryCopyCompleteFallbackToBufferLocked(
            Adapter, allocation, Destination, Length,
            &failed_page, &failed_state);
        AgxwDisplayCompatibilityCopyTrace(
            Adapter,
            NT_SUCCESS(fallback_status)
                ? AGXW_DISPLAY_COMPAT_COPY_STAGE_COMPLETE
                : AGXW_DISPLAY_COMPAT_COPY_STAGE_FALLBACK_COPY,
            fallback_status, failed_page, failed_state,
            AGXW_DISPLAY_COMPAT_COPY_SOURCE_FALLBACK_BACKING, Length);
        if (NT_SUCCESS(fallback_status)) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplayCompatibilityCopySuccessCount);
            return TRUE;
        }
        return FALSE;
    }
    if (!NT_SUCCESS(resolve_status) ||
        ApertureOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
        (uint64_t)Length >
            (uint64_t)Adapter->ApertureSegmentSize - ApertureOffset) {
        AgxwDisplayCompatibilityCopyTrace(
            Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_RESOLVE,
            NT_SUCCESS(resolve_status) ? STATUS_INVALID_PARAMETER
                                       : resolve_status,
            MAXSIZE_T, 0u, AGXW_DISPLAY_COMPAT_COPY_SOURCE_NONE, Length);
        return FALSE;
    }
    AgxwDisplayCompatibilityCopyTrace(
        Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT,
        STATUS_PENDING, MAXSIZE_T, 0u,
        AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
    first_page = (SIZE_T)(ApertureOffset / PAGE_SIZE);
    first_byte = (SIZE_T)(ApertureOffset & (PAGE_SIZE - 1u));
    if (Length > MAXSIZE_T - first_byte) {
        AgxwDisplayCompatibilityCopyTrace(
            Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT,
            STATUS_INTEGER_OVERFLOW, first_page, 0u,
            AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
        return FALSE;
    }
    required_pages =
        (first_byte + Length + PAGE_SIZE - 1u) / PAGE_SIZE;
    if (required_pages == 0u || first_page > Adapter->AperturePageCount ||
        required_pages > Adapter->AperturePageCount - first_page) {
        AgxwDisplayCompatibilityCopyTrace(
            Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT,
            STATUS_INVALID_PARAMETER, first_page, 0u,
            AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
        return FALSE;
    }

    /* Preflight complete mapping ownership before touching the framebuffer.
     * Handles can be allocation- or open-allocation-specific, so compare the
     * canonical private allocation rather than raw handle values. */
    while (covered_pages < required_pages) {
        SIZE_T aperture_page = first_page + covered_pages;
        SIZE_T span = 0u;
        ULONG index;

        for (index = 0u; index < Adapter->ApertureMappingCount; index++) {
            PAGXW_APERTURE_MAPPING mapping =
                &Adapter->ApertureMappings[index];
            AGXW_ALLOCATION *mapped_allocation;
            SIZE_T relative;

            if (!mapping->InUse || mapping->Dummy ||
                aperture_page < mapping->OffsetInPages) {
                continue;
            }
            relative = aperture_page - mapping->OffsetInPages;
            if (relative >= mapping->NumberOfPages) {
                continue;
            }
            mapped_allocation = AgxwAllocationOfMapping(mapping, Adapter);
            if (mapped_allocation != allocation) {
                AgxwDisplayCompatibilityCopyTrace(
                    Adapter,
                    AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT,
                    STATUS_INVALID_DEVICE_STATE, aperture_page, 0u,
                    AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
                return FALSE;
            }
            span = mapping->NumberOfPages - relative;
            if (span > required_pages - covered_pages) {
                span = required_pages - covered_pages;
            }
            break;
        }
        if (span == 0u) {
            AgxwDisplayCompatibilityCopyTrace(
                Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT,
                STATUS_NOT_FOUND, aperture_page, 0u,
                AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
            return FALSE;
        }
        while (span != 0u) {
            if (Adapter->AperturePagePfns[aperture_page] ==
                    AGXW_APERTURE_INVALID_PFN ||
                (uint64_t)Adapter->AperturePagePfns[aperture_page] >=
                    (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT)) {
                AgxwDisplayCompatibilityCopyTrace(
                    Adapter,
                    AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT,
                    STATUS_INVALID_ADDRESS, aperture_page, 0u,
                    AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
                return FALSE;
            }
            aperture_page++;
            span--;
        }
        covered_pages = aperture_page - first_page;
    }

    KeMemoryBarrier();
    {
        const SIZE_T kFastChunkPages = 1024u;
        const SIZE_T kFastChunkBytes = kFastChunkPages * PAGE_SIZE;
        SIZE_T mdl_bytes = MmSizeOfMdl(NULL, kFastChunkBytes + PAGE_SIZE);
        PMDL fast_mdl = (PMDL)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, mdl_bytes, AGXW_POOL_TAG);

        if (fast_mdl != NULL) {
            while (copied_bytes < Length) {
                uint64_t source_offset = ApertureOffset + copied_bytes;
                SIZE_T chunk_first_page = (SIZE_T)(source_offset / PAGE_SIZE);
                SIZE_T chunk_page_offset =
                    (SIZE_T)(source_offset & (PAGE_SIZE - 1u));
                SIZE_T chunk = Length - copied_bytes;
                SIZE_T chunk_pages;
                PPFN_NUMBER pfns;
                PVOID mapping;
                BOOLEAN mapped_cached = TRUE;

                if (chunk > kFastChunkBytes)
                    chunk = kFastChunkBytes;
                chunk_pages =
                    (chunk_page_offset + chunk + PAGE_SIZE - 1u) / PAGE_SIZE;
                MmInitializeMdl(fast_mdl, NULL, (ULONG)(chunk_pages * PAGE_SIZE));
                fast_mdl->MdlFlags |= MDL_PAGES_LOCKED;
                pfns = MmGetMdlPfnArray(fast_mdl);
                RtlCopyMemory(
                    pfns, &Adapter->AperturePagePfns[chunk_first_page],
                    chunk_pages * sizeof(*pfns));
                mapping = MmMapLockedPagesSpecifyCache(
                    fast_mdl, KernelMode, MmCached, NULL, FALSE,
                    NormalPagePriority | MdlMappingNoExecute);
                if (mapping == NULL) {
                    mapped_cached = FALSE;
                    mapping = MmMapLockedPagesSpecifyCache(
                        fast_mdl, KernelMode, MmWriteCombined, NULL, FALSE,
                        NormalPagePriority | MdlMappingNoExecute);
                }
                if (mapping == NULL)
                    break;
                if (mapped_cached && allocation->Plan.cached == 0u)
                    KeFlushIoBuffers(fast_mdl, TRUE, TRUE);
                RtlCopyMemory(
                    (PUCHAR)Destination + copied_bytes,
                    (PUCHAR)mapping + chunk_page_offset, chunk);
                if (mapped_cached && allocation->Plan.cached == 0u)
                    KeFlushIoBuffers(fast_mdl, TRUE, TRUE);
                MmUnmapLockedPages(mapping, fast_mdl);
                copied_bytes += chunk;
            }
            ExFreePoolWithTag(fast_mdl, AGXW_POOL_TAG);
        }
    }
    while (copied_bytes < Length) {
        uint64_t source_offset = ApertureOffset + copied_bytes;
        SIZE_T page_index = (SIZE_T)(source_offset / PAGE_SIZE);
        SIZE_T page_offset = (SIZE_T)(source_offset & (PAGE_SIZE - 1u));
        SIZE_T bytes = Length - copied_bytes;
        SIZE_T pages_in_chunk;
        SIZE_T page;
        MM_COPY_ADDRESS source;
        SIZE_T copied = 0u;
        NTSTATUS status;

        if (bytes > sizeof(Adapter->AllocationShadowStaging)) {
            bytes = sizeof(Adapter->AllocationShadowStaging);
        }
        pages_in_chunk =
            (page_offset + bytes + PAGE_SIZE - 1u) / PAGE_SIZE;
        for (page = 1u; page < pages_in_chunk; page++) {
            if (Adapter->AperturePagePfns[page_index + page] !=
                Adapter->AperturePagePfns[page_index] + page) {
                bytes = page * PAGE_SIZE - page_offset;
                break;
            }
        }
        RtlZeroMemory(&source, sizeof(source));
        source.PhysicalAddress.QuadPart =
            (LONGLONG)(((uint64_t)Adapter->AperturePagePfns[page_index]
                        << PAGE_SHIFT) + page_offset);
        status = MmCopyMemory(
            Adapter->AllocationShadowStaging, source, bytes,
            MM_COPY_MEMORY_PHYSICAL, &copied);
        if (!NT_SUCCESS(status) || copied != bytes) {
            AgxwDisplayCompatibilityCopyTrace(
                Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_COPY,
                NT_SUCCESS(status) ? STATUS_PARTIAL_COPY : status,
                page_index, 0u,
                AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
            return FALSE;
        }
        RtlCopyMemory(
            (PUCHAR)Destination + copied_bytes,
            Adapter->AllocationShadowStaging, bytes);
        copied_bytes += bytes;
    }
    KeMemoryBarrier();
    AgxwDisplayCompatibilityCopyTrace(
        Adapter, AGXW_DISPLAY_COMPAT_COPY_STAGE_COMPLETE, STATUS_SUCCESS,
        MAXSIZE_T, 0u, AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE, Length);
    (VOID)InterlockedIncrement(
        &Adapter->DisplayCompatibilityCopySuccessCount);
    return TRUE;
}

/* A section-backed shared primary still owns an aperture mapping, but VidMm's
 * SetVidPnSourceAddress address may describe the section-residency view rather
 * than our hardware aperture offset. Resolve the scanout address from the
 * canonical allocation-owned ledger. Because the current ledger has no
 * allocation-relative offset, accept only one unambiguous mapping of the
 * complete allocation; partial or duplicate mappings fail closed. DeviceLock
 * is held at PASSIVE_LEVEL. */
NTSTATUS AgxwResolveDisplayApertureOffsetLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T Length, uint64_t *ResolvedOffset,
    struct agxw_aperture_resolve_diag *Diag)
{
    SIZE_T required_pages;
    SIZE_T allocation_pages;
    SIZE_T base_offset = 0u;
    SIZE_T covered_pages = 0u;
    BOOLEAN found = FALSE;
    ULONG mapping_index;

    if (Diag != NULL)
        RtlZeroMemory(Diag, sizeof(*Diag));
    if (Adapter == NULL || Allocation == NULL || ResolvedOffset == NULL ||
        Length == 0u || Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL)
        return STATUS_INVALID_PARAMETER;
    required_pages =
        (Length + PAGE_SIZE - 1u) / PAGE_SIZE;
    if ((Allocation->Plan.allocation_size & (PAGE_SIZE - 1u)) != 0u)
        return STATUS_INVALID_DEVICE_STATE;
    allocation_pages =
        (SIZE_T)(Allocation->Plan.allocation_size / PAGE_SIZE);
    if (required_pages == 0u ||
        required_pages > Adapter->AperturePageCount ||
        allocation_pages == 0u ||
        allocation_pages > Adapter->AperturePageCount ||
        required_pages > allocation_pages)
        return STATUS_INVALID_PARAMETER;
    if (Diag != NULL)
        Diag->AllocationPages = allocation_pages;

    /* Pass 1 -- locate allocation byte zero.  VidMm is free to build one
     * allocation out of several MapApertureSegment calls (64-KiB chunks are
     * routine once Use64KBPages is in play), so the base is the mapping whose
     * allocation-relative offset is zero, not "the one mapping that happens to
     * span everything".  A duplicate base would make the primary's byte zero
     * ambiguous, so it fails closed exactly as before. */
    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCount;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        AGXW_ALLOCATION *mapped_allocation;

        if (!mapping->InUse || mapping->Dummy || mapping->Generation == 0u ||
            mapping->NumberOfPages == 0u ||
            mapping->OffsetInPages > Adapter->AperturePageCount ||
            mapping->NumberOfPages >
                Adapter->AperturePageCount - mapping->OffsetInPages)
            continue;
        mapped_allocation = AgxwAllocationOfMapping(mapping, Adapter);
        if (mapped_allocation != Allocation)
            continue;
        if (Diag != NULL) {
            Diag->MappingMatches++;
            Diag->MappedPages += mapping->NumberOfPages;
        }
        if (mapping->AllocationPageOffset != 0u)
            continue;
        /* Byte zero must stay UAT-subpage aligned: the row copies alias
         * aperture PFNs through 16-KiB shadow groups. */
        if ((mapping->OffsetInPages &
             (NTASI_AGX_BO_SHADOW_MAX_SUBPAGES - 1u)) != 0u) {
            if (Diag != NULL)
                Diag->RejectAlign++;
            continue;
        }
        if (found)
            return STATUS_INVALID_DEVICE_STATE;
        found = TRUE;
        base_offset = mapping->OffsetInPages;
        if (Diag != NULL) {
            Diag->BaseFound = TRUE;
            Diag->BaseOffsetPages = mapping->OffsetInPages;
            Diag->BasePageCount = mapping->NumberOfPages;
        }
    }
    if (!found)
        return STATUS_NOT_FOUND;

    /* Pass 2 -- prove the first Length bytes are one contiguous segment run
     * starting at the base.  The row copies index Adapter->AperturePagePfns
     * by absolute segment page, so contiguity in the segment is the whole
     * requirement; how many Map calls built it is irrelevant.  Every chunk
     * must therefore sit at base + its own allocation-relative offset.
     * Mappings cannot overlap (AgxwMapApertureSegment refuses that), so the
     * clipped page counts sum without double counting and reaching
     * required_pages proves complete tiling. */
    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCount;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        AGXW_ALLOCATION *mapped_allocation;
        SIZE_T available;
        SIZE_T contribution;

        if (!mapping->InUse || mapping->Dummy || mapping->Generation == 0u ||
            mapping->NumberOfPages == 0u)
            continue;
        mapped_allocation = AgxwAllocationOfMapping(mapping, Adapter);
        if (mapped_allocation != Allocation)
            continue;
        if (mapping->AllocationPageOffset > allocation_pages ||
            mapping->NumberOfPages >
                allocation_pages - mapping->AllocationPageOffset)
            return STATUS_INVALID_DEVICE_STATE;
        if (mapping->OffsetInPages !=
            base_offset + mapping->AllocationPageOffset) {
            /* A chunk that is not where the base says it should be means the
             * allocation is not one contiguous segment run, so the aperture
             * row copies cannot address it.  Report NOT_FOUND, not a device
             * fault: the ledger is intact, this allocation simply is not
             * resolvable this way, and NOT_FOUND is the one status the callers
             * treat as "try the shadow fallback instead". */
            if (Diag != NULL)
                Diag->RejectDiscontiguous++;
            return STATUS_NOT_FOUND;
        }
        if (mapping->AllocationPageOffset >= required_pages)
            continue;
        available = required_pages - mapping->AllocationPageOffset;
        contribution = mapping->NumberOfPages < available
                           ? mapping->NumberOfPages
                           : available;
        covered_pages += contribution;
    }
    if (Diag != NULL)
        Diag->ContiguousPages = covered_pages;
    if (covered_pages != required_pages)
        return STATUS_NOT_FOUND;
    if (base_offset > Adapter->AperturePageCount ||
        required_pages > Adapter->AperturePageCount - base_offset)
        return STATUS_INVALID_ADDRESS;

    *ResolvedOffset = (uint64_t)base_offset * PAGE_SIZE;
    return STATUS_SUCCESS;
}

/* CDD's basic-display Present stream copies a CPU-authored shadow surface into
 * the section-backed primary selected earlier by SetVidPnSourceAddress.  AGX
 * cannot execute that privileged internal context, so use bounded aliases of
 * the exact VidMm PFNs retained by the aperture ledger.  Sixteen pages keeps
 * each mapping at one WDDM large page while allowing discontiguous PFNs. */
#define AGXW_CDD_ALIAS_PAGE_CAPACITY \
    (AGXW_WDDM_LARGE_PAGE_SIZE / PAGE_SIZE)

typedef struct _AGXW_CDD_ALIAS_MDL {
    MDL Mdl;
    PFN_NUMBER Pfns[AGXW_CDD_ALIAS_PAGE_CAPACITY];
} AGXW_CDD_ALIAS_MDL, *PAGXW_CDD_ALIAS_MDL;

typedef struct _AGXW_CDD_MAPPED_SPAN {
    PVOID Mapping;
    PUCHAR Bytes;
    SIZE_T ByteCount;
    SIZE_T MappingByteCount;
    PMDL Mdl;
    BOOLEAN IoSpaceMapping;
    /* Part 8: mapped into a window reserved at adapter start. */
    PVOID ReservedWindow;
} AGXW_CDD_MAPPED_SPAN, *PAGXW_CDD_MAPPED_SPAN;

_Static_assert(
    FIELD_OFFSET(AGXW_CDD_ALIAS_MDL, Pfns) == sizeof(MDL),
    "CDD alias MDL PFN vector must immediately follow MDL");
_Static_assert(AGXW_CDD_ALIAS_PAGE_CAPACITY != 0u,
               "CDD alias must map at least one page");

static ULONG AgxwCddAllocationStateLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation)
{
    ULONG state = 0u;
    uint64_t pitch;
    uint64_t bytes;

    if (!AgxwAllocationValid(Allocation, Adapter))
        return state;
    state |= AGXW_CDD_ALLOCATION_STATE_VALID;
    if (Allocation->Describable)
        state |= AGXW_CDD_ALLOCATION_STATE_DESCRIBABLE;
    if (Allocation->Plan.cpu_visible)
        state |= AGXW_CDD_ALLOCATION_STATE_CPU_VISIBLE;
    if (Allocation->Plan.vm_private)
        state |= AGXW_CDD_ALLOCATION_STATE_VM_PRIVATE;
    if (Allocation->Plan.shareable)
        state |= AGXW_CDD_ALLOCATION_STATE_SHAREABLE;
    if (Allocation->Plan.primary)
        state |= AGXW_CDD_ALLOCATION_STATE_PRIMARY;
    if (Allocation->Format == D3DDDIFMT_A8R8G8B8)
        state |= AGXW_CDD_ALLOCATION_STATE_FORMAT_A8;
    if (Allocation->Format == D3DDDIFMT_X8R8G8B8)
        state |= AGXW_CDD_ALLOCATION_STATE_FORMAT_X8;
    if (Allocation->Width == 0u || Allocation->Height == 0u)
        return state;
    state |= AGXW_CDD_ALLOCATION_STATE_GEOMETRY;
    pitch = (uint64_t)Allocation->Width * UINT64_C(4);
    if (pitch == 0u || pitch > MAXULONG ||
        pitch > UINT64_MAX / (uint64_t)Allocation->Height) {
        return state;
    }
    bytes = pitch * (uint64_t)Allocation->Height;
    if (bytes != 0u && bytes <= Allocation->Plan.allocation_size &&
        Allocation->Plan.allocation_size <= (uint64_t)MAXSIZE_T) {
        state |= AGXW_CDD_ALLOCATION_STATE_LAYOUT_FITS;
    }
    return state;
}

/* A WDDM 2 no-patching Present is scheduled only after VidMm has made its
 * allocation references resident, but section-backed GDI allocations do not
 * acquire a MAP_APERTURE_SEGMENT entry.  The retained 4K->16K fallback ledger
 * is the only driver-owned CPU/scanout identity in that case.  Validate the
 * complete allocation before a caller reads, writes, or pins even one page;
 * this helper is deliberately pure and never changes a counter or page. */
NTSTATUS AgxwMemoryCompleteFallbackReadyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    BOOLEAN RequirePrimary, BOOLEAN RequireLiveDisplay,
    BOOLEAN AllowUncommittedForRead,
    SIZE_T *FailedPage, ULONG *FailedPredicate)
{
    SIZE_T expected_pages;
    SIZE_T page_index;

    if (FailedPage != NULL)
        *FailedPage = MAXSIZE_T;
    if (FailedPredicate != NULL)
        *FailedPredicate = AGXW_CDD_FB_PRED_NONE;

    if (Adapter == NULL ||
        !AgxwAllocationValid(Allocation, Adapter) ||
        !Allocation->Describable || !Allocation->Plan.cpu_visible ||
        Allocation->Plan.vm_private || !Allocation->Plan.shareable ||
        (RequirePrimary && !Allocation->Plan.primary) ||
        (RequireLiveDisplay &&
         InterlockedCompareExchange(
             &Allocation->DisplayReferenceCount, 0, 0) <= 0) ||
        Allocation->Width == 0u || Allocation->Height == 0u ||
        (Allocation->Format != D3DDDIFMT_A8R8G8B8 &&
         Allocation->Format != D3DDDIFMT_X8R8G8B8 &&
         Allocation->Format != D3DDDIFMT_A8B8G8R8) ||
        Allocation->Plan.allocation_size == 0u ||
        Allocation->Plan.allocation_size > (uint64_t)MAXSIZE_T ||
        (Allocation->Plan.allocation_size &
         (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        Allocation->FallbackRecords == NULL) {
        if (FailedPredicate != NULL)
            *FailedPredicate = AGXW_CDD_FB_PRED_GATE;
        return STATUS_GRAPHICS_CANNOTCOLORCONVERT;
    }
    expected_pages = (SIZE_T)(
        Allocation->Plan.allocation_size / NTASI_AGX_BO_UAT_PAGE_SIZE);
    if (expected_pages == 0u ||
        expected_pages != Allocation->ShadowPageCount) {
        if (FailedPredicate != NULL)
            *FailedPredicate = AGXW_CDD_FB_PRED_PAGE_COUNT;
        return STATUS_INVALID_BUFFER_SIZE;
    }
    for (page_index = 0u; page_index < expected_pages; page_index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &Allocation->FallbackRecords[page_index];
        AGXW_ALLOCATION *lookup_allocation = NULL;
        SIZE_T lookup_page = 0u;
        uint64_t physical;

        ULONG predicate = AGXW_CDD_FB_PRED_NONE;

        /* State 2 means the page's leaf transaction was COMMITTED, and
         * `State = 2u` is assigned in exactly one place --
         * AgxwCommitAllocationLeafTransactionLocked. A CPU-authored CDD
         * SOURCE is never committed across its whole extent: measured
         * 2026-08-18, pages 0..127 of the 5808-page desktop surface were
         * committed and page 128 onward had their MDLs but no commit
         * (CDD_FALLBACK_FAIL page=128 predicate=3 record_state=0x18). The
         * readiness scan stopped there, the fallback route was refused, and
         * the blit fell through to the GPU VA -- which reads a view WITHOUT
         * the compositor's writes. That was the black desktop.
         *
         * Committing matters for GPU visibility. It does not matter for a
         * CPU-side READ of the compositor's own pages: with Alias.Mdl and a
         * valid Backing present the bytes are readable regardless. So a
         * read-only caller may accept an uncommitted page; every writer still
         * demands State 2.
         *
         * DO NOT extend this to Page.bound (PRED_UNBOUND). It was tried in
         * 0.1.542 and REGRESSED: CDD_PRESENT went from failures=0 to
         * failures=4 and the refusal simply moved to PRED_SUBPAGES at page 47
         * -- earlier than the page 1024 that relaxing State alone reached.
         * Relaxing invariants one at a time just walks to the next one,
         * because these records really are not fully provisioned; the fix is
         * to COMPLETE the source's shadow (commit/bind it), not to bypass the
         * checks that notice it is incomplete. State is relaxed here only
         * because it is a pure GPU-visibility marker and measurably cost
         * nothing (failures stayed 0). */
        if (record->State != 2u &&
            !(AllowUncommittedForRead && record->Alias.Mdl != NULL &&
              record->Backing.Mdl != NULL &&
              record->Backing.CpuAddress != NULL))
            predicate = AGXW_CDD_FB_PRED_STATE;
        else if (record->Allocation != Allocation)
            predicate = AGXW_CDD_FB_PRED_OWNER;
        else if (record->PageIndex != page_index)
            predicate = AGXW_CDD_FB_PRED_PAGE_INDEX;
        else if (record->Page.bound == 0u)
            predicate = AGXW_CDD_FB_PRED_UNBOUND;
        else if (record->Page.source_count !=
                 NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
            predicate = AGXW_CDD_FB_PRED_SUBPAGES;
        else if (record->Page.gpu_dirty != 0u)
            predicate = AGXW_CDD_FB_PRED_GPU_DIRTY;
        else if (record->Alias.Mdl == NULL ||
                 !AgxwMemorySourceAliasMatches(
                     &record->Alias, record->Page.source_pa))
            predicate = AGXW_CDD_FB_PRED_ALIAS;
        else if (record->Backing.Mdl == NULL ||
                 record->Backing.CpuAddress == NULL ||
                 record->Backing.PhysicalPages == NULL ||
                 record->Backing.PageCount != 1u ||
                 record->Backing.Size != NTASI_AGX_BO_UAT_PAGE_SIZE)
            predicate = AGXW_CDD_FB_PRED_BACKING;
        else if (record->Lookup.Allocation != Allocation ||
                 record->Lookup.PageIndex != page_index ||
                 record->Lookup.Record != record ||
                 record->Lookup.Generation == 0u)
            predicate = AGXW_CDD_FB_PRED_LOOKUP;
        if (predicate != AGXW_CDD_FB_PRED_NONE) {
            if (FailedPage != NULL)
                *FailedPage = page_index;
            if (FailedPredicate != NULL)
                *FailedPredicate = predicate;
            return STATUS_INVALID_DEVICE_STATE;
        }
        physical = record->Backing.PhysicalPages[0];
        if (physical == 0u ||
            physical >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
            (physical & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
            record->Lookup.PhysicalAddress != physical ||
            !NT_SUCCESS(AgxwFindAllocationShadowPhysicalLocked(
                Adapter, physical, &lookup_allocation, &lookup_page)) ||
            lookup_allocation != Allocation || lookup_page != page_index) {
            if (FailedPage != NULL)
                *FailedPage = page_index;
            if (FailedPredicate != NULL)
                *FailedPredicate = AGXW_CDD_FB_PRED_PHYSICAL;
            return STATUS_INVALID_DEVICE_STATE;
        }
    }
    return STATUS_SUCCESS;
}

/* How many pages share the failure that stopped the readiness scan, and where
 * the last one is.
 *
 * The scan reports only the FIRST bad page, which cannot tell "a handful of
 * stragglers" from "everything past here is unprovisioned" -- and that
 * distinction is the entire shape of the fix.  Measured on 2026-08-18 the
 * first bad page walked 128 -> 766 of 5808 as invariants were relaxed, always
 * a contiguous prefix, i.e. a surface that is provisioned only at the top.
 * A 766/5808 prefix is ~259 of 1964 rows, which is what a vertically cut-off
 * desktop looks like from the panel.
 *
 * Only the cheap per-record predicates can be re-evaluated here; anything
 * needing the physical/lookup walk reports zero rather than a wrong number. */
static VOID AgxwCddFallbackFailureCensus(
    _In_ const AGXW_ALLOCATION *Allocation, _In_ ULONG Predicate,
    _Out_ SIZE_T *LikeCount, _Out_ SIZE_T *LastPage)
{
    SIZE_T page_index;

    *LikeCount = 0u;
    *LastPage = MAXSIZE_T;
    if (Allocation == NULL || Allocation->FallbackRecords == NULL ||
        Allocation->ShadowPageCount == 0u)
        return;
    for (page_index = 0u; page_index < Allocation->ShadowPageCount;
         page_index++) {
        const AGXW_ALLOCATION_FALLBACK_RECORD *record =
            &Allocation->FallbackRecords[page_index];
        BOOLEAN matches;

        switch (Predicate) {
        case AGXW_CDD_FB_PRED_STATE:
            matches = record->State != 2u;
            break;
        case AGXW_CDD_FB_PRED_UNBOUND:
            matches = record->Page.bound == 0u;
            break;
        case AGXW_CDD_FB_PRED_SUBPAGES:
            matches = record->Page.source_count !=
                      NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
            break;
        case AGXW_CDD_FB_PRED_GPU_DIRTY:
            matches = record->Page.gpu_dirty != 0u;
            break;
        default:
            return;
        }
        if (matches) {
            (*LikeCount)++;
            *LastPage = page_index;
        }
    }
}

static ULONG AgxwDisplayCompatibilityRecordState(
    const AGXW_ALLOCATION_FALLBACK_RECORD *Record)
{
    ULONG state = 0u;

    if (Record == NULL)
        return state;
    if (Record->State == 2u)
        state |= 0x01u;
    if (Record->Page.bound != 0u)
        state |= 0x02u;
    if (Record->Page.gpu_dirty != 0u)
        state |= 0x04u;
    if (Record->Alias.Mdl != NULL)
        state |= 0x08u;
    if (Record->Backing.Mdl != NULL &&
        Record->Backing.CpuAddress != NULL)
        state |= 0x10u;
    if (Record->Lookup.Generation != 0u)
        state |= 0x20u;
    return state;
}

static VOID AgxwDisplayCompatibilityCopyTrace(
    PAGXW_ADAPTER Adapter,
    enum agxw_display_compatibility_copy_stage Stage,
    NTSTATUS Status, SIZE_T PageIndex, ULONG PageState,
    enum agxw_display_compatibility_copy_source Source,
    SIZE_T Length)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompatibilityCopyLastPageIndex,
        PageIndex > (SIZE_T)MAXLONG ? -1 : (LONG)PageIndex);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompatibilityCopyLastPageState, (LONG)PageState);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompatibilityCopyLastSource, (LONG)Source);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompatibilityCopyLastLength,
        Length > (SIZE_T)MAXLONG ? MAXLONG : (LONG)Length);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompatibilityCopyLastStage, (LONG)Stage);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompatibilityCopyLastStatus, (LONG)Status);
}

static NTSTATUS AgxwMemoryCopyCompleteFallbackToBufferLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    PVOID Destination, SIZE_T Length, SIZE_T *FailedPage,
    ULONG *FailedState)
{
    SIZE_T copied = 0u;

    if (FailedPage != NULL)
        *FailedPage = MAXSIZE_T;
    if (FailedState != NULL)
        *FailedState = 0u;
    if (Adapter == NULL || Allocation == NULL || Destination == NULL ||
        Length == 0u || Length > Allocation->Plan.allocation_size)
        return STATUS_INVALID_PARAMETER;
    while (copied < Length) {
        SIZE_T page_index = copied / NTASI_AGX_BO_UAT_PAGE_SIZE;
        SIZE_T page_offset = copied &
            (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
        SIZE_T chunk = Length - copied;
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &Allocation->FallbackRecords[page_index];
        PAGXW_KERNEL_ALLOCATION backing = &record->Backing;
        ULONG record_state =
            AgxwDisplayCompatibilityRecordState(record);

        if (chunk > NTASI_AGX_BO_UAT_PAGE_SIZE - page_offset)
            chunk = NTASI_AGX_BO_UAT_PAGE_SIZE - page_offset;
        if ((record_state & (0x01u | 0x02u | 0x08u | 0x10u | 0x20u)) !=
                (0x01u | 0x02u | 0x08u | 0x10u | 0x20u) ||
            (record_state & 0x04u) != 0u ||
            record->Allocation != Allocation ||
            record->PageIndex != page_index ||
            backing->Size != NTASI_AGX_BO_UAT_PAGE_SIZE) {
            if (FailedPage != NULL)
                *FailedPage = page_index;
            if (FailedState != NULL)
                *FailedState = record_state;
            return STATUS_INVALID_DEVICE_STATE;
        }
        /* REFRESH FROM THE SOURCE ALIAS BEFORE READING THE MIRROR.
         *
         * This backing is a MIRROR of the allocation's real pages, and it is
         * only ever filled at MapScanout time or on a flip cache-hit, so a
         * reader that trusts it without refreshing sees structurally valid but
         * stale bytes -- the "executed counts green, panel byte-zero"
         * signature this driver has recorded repeatedly.
         *
         * CORRECTION (2026-08-17): an earlier version of this comment blamed
         * DCP for "never reporting a surface retired", citing get_or_map=19
         * against map_scanout=1.  That reading was wrong and cost real time.
         * A high get_or_map with a low map_scanout is the CACHE-HIT signature
         * -- the surface is already mapped and being reused, which is the
         * healthy case -- not a mapping failure.  Retirement counters
         * (DISPLAY_SCANOUT retirements=) are the field that actually answers
         * that question; read those before drawing conclusions here.
         *
         * Pull each page from record->Alias, the live VidMm alias holding the
         * pixels the compositor just wrote, before copying it out.  This is
         * the same gather the shadow path already uses, so it inherits its
         * ownership checks; a page it declines to refresh keeps the previous
         * mirror contents rather than failing the frame. */
        {
            /* Separate "the guard withheld the pixels" from "the source has
             * none": record why the refresh did or did not happen, sample the
             * alias itself, and sample the mirror we are about to read. */
            NTSTATUS refresh_status = AgxwMemoryCopySourceToShadowPageLocked(
                Adapter, Allocation, page_index);

            if (!NT_SUCCESS(refresh_status)) {
                (VOID)InterlockedIncrement(&Adapter->AliasRefreshFailed);
            } else if (record->Page.gpu_dirty != 0u) {
                (VOID)InterlockedIncrement(&Adapter->AliasRefreshSkippedDirty);
            } else {
                (VOID)InterlockedIncrement(&Adapter->AliasRefreshOk);
            }
            if (record->Alias.Mdl != NULL &&
                AgxwDiagnosticsCaptureEnabled(Adapter)) {
                /* Bounded slot-1 window, NOT MmGetSystemAddressForMdlSafe:
                 * the "safe" call would leave a PERMANENT system mapping on
                 * this DISPLAYED PRIMARY's record MDL -- the exact MDL every
                 * CDD present must reserved-map -- and it goes stale on the
                 * next rebind.  This is a diagnostics-only sample, so a busy
                 * or refused window simply skips the sample. */
                PVOID sample_mapping = AgxwMemorySourceAliasMapLocked(
                    Adapter, &record->Alias, 1u);

                if (sample_mapping != NULL) {
                    const UCHAR *alias_bytes = (const UCHAR *)sample_mapping;
                    ULONG probe_or = 0u;
                    SIZE_T probe_index;

                    for (probe_index = 0u; probe_index < 128u; probe_index++)
                        probe_or |= alias_bytes[probe_index];
                    (VOID)InterlockedOr(&Adapter->AliasByteOr, (LONG)probe_or);
                    (VOID)InterlockedIncrement(&Adapter->AliasPagesSampled);
                    if (probe_or != 0u)
                        (VOID)InterlockedIncrement(&Adapter->AliasPagesNonZero);
                    AgxwMemorySourceAliasUnmapLocked(
                        Adapter, &record->Alias, sample_mapping, 1u);
                }
            }
            if (backing->CpuAddress != NULL &&
                AgxwDiagnosticsCaptureEnabled(Adapter)) {
                ULONG mirror_or = 0u;
                SIZE_T probe_index;
                const UCHAR *mirror = (const UCHAR *)backing->CpuAddress;

                for (probe_index = 0u; probe_index < 128u; probe_index++)
                    mirror_or |= mirror[probe_index];
                (VOID)InterlockedOr(
                    &Adapter->AliasMirrorByteOr, (LONG)mirror_or);
            }
        }

        KeFlushIoBuffers(backing->Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(
            (PUCHAR)Destination + copied,
            (const PUCHAR)backing->CpuAddress + page_offset,
            chunk);
        if (AgxwDiagnosticsCaptureEnabled(Adapter)) {
            /* v54: sample what this blit actually READ.  An all-zero scanout
             * buffer alone cannot distinguish "the compositor handed us a
             * black frame" from "we read pages nothing renders into"; this
             * does.  Bounded to a few words per 16-KiB page, but it is still
             * a read of every chunk of a 23 MiB frame. */
            const UCHAR *probe =
                (const UCHAR *)backing->CpuAddress + page_offset;
            SIZE_T probe_index;
            ULONG probe_or = 0u;

            for (probe_index = 0u;
                 probe_index < 64u && probe_index < chunk; probe_index++)
                probe_or |= probe[probe_index];
            if (chunk > 128u) {
                for (probe_index = chunk / 2u;
                     probe_index < (chunk / 2u) + 64u &&
                     probe_index < chunk; probe_index++)
                    probe_or |= probe[probe_index];
            }
            (VOID)InterlockedOr(
                &Adapter->CddCopySourceByteOr, (LONG)probe_or);
            (VOID)InterlockedIncrement(&Adapter->CddCopySourceChunks);
            if (probe_or != 0u) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddCopySourceNonZeroChunks);
            }
        }
        copied += chunk;
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwCddAllocationReadyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    BOOLEAN RequirePrimary, uint64_t *ApertureOffset,
    NTSTATUS *ResolverStatus,
    struct agxw_aperture_resolve_diag *Diag)
{
    uint64_t pitch;
    uint64_t bytes;
    NTSTATUS status;

    if (ResolverStatus == NULL)
        return STATUS_INVALID_PARAMETER;
    *ResolverStatus = STATUS_PENDING;
    if (Adapter == NULL || Allocation == NULL || ApertureOffset == NULL ||
        !AgxwAllocationValid(Allocation, Adapter) ||
        !Allocation->Describable || !Allocation->Plan.cpu_visible ||
        Allocation->Plan.vm_private || !Allocation->Plan.shareable ||
        (RequirePrimary && !Allocation->Plan.primary) ||
        Allocation->Width == 0u || Allocation->Height == 0u ||
        (Allocation->Format != D3DDDIFMT_A8R8G8B8 &&
         Allocation->Format != D3DDDIFMT_X8R8G8B8 &&
         Allocation->Format != D3DDDIFMT_A8B8G8R8)) {
        return STATUS_GRAPHICS_CANNOTCOLORCONVERT;
    }
    pitch = (uint64_t)agxw_alloc_pitch(
        (uint32_t)Allocation->Width, Allocation->Plan.flags);
    if (pitch == 0u ||
        pitch > UINT64_MAX / (uint64_t)Allocation->Height) {
        return STATUS_INTEGER_OVERFLOW;
    }
    bytes = pitch * (uint64_t)Allocation->Height;
    if (pitch > MAXULONG || bytes == 0u ||
        bytes > Allocation->Plan.allocation_size ||
        Allocation->Plan.allocation_size > (uint64_t)MAXSIZE_T) {
        return STATUS_INVALID_BUFFER_SIZE;
    }
    status = AgxwResolveDisplayApertureOffsetLocked(
        Adapter, Allocation, (SIZE_T)Allocation->Plan.allocation_size,
        ApertureOffset, Diag);
    *ResolverStatus = status;
    if (!NT_SUCCESS(status))
        return status;
    if (*ApertureOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
        Allocation->Plan.allocation_size >
            (uint64_t)Adapter->ApertureSegmentSize - *ApertureOffset) {
        return STATUS_INVALID_ADDRESS;
    }
    return STATUS_SUCCESS;
}

/* Patch supplies the resident segment-one offset selected by VidMm. Validate
 * that it still denotes one complete, unique allocation mapping and preflight
 * every PFN before the first destination byte is changed. DeviceLock excludes
 * Map/UnmapAperture mutations for the duration of the later row copies. */
static NTSTATUS AgxwCddAllocationReadyAtOffsetLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    BOOLEAN RequirePrimary, uint64_t ApertureOffset,
    NTSTATUS *ResolverStatus)
{
    SIZE_T allocation_pages;
    SIZE_T first_page;
    SIZE_T page;
    ULONG mapping_index;
    BOOLEAN found = FALSE;
    NTSTATUS status;
    uint64_t ignored = 0u;

    if (ResolverStatus == NULL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwCddAllocationReadyLocked(
        Adapter, Allocation, RequirePrimary, &ignored, ResolverStatus, NULL);
    if (NT_SUCCESS(status)) {
        /* The generic validator resolved whichever mapping was live. The
         * patched address is authoritative, so require exact agreement. */
        if (ignored != ApertureOffset) {
            *ResolverStatus = STATUS_INVALID_ADDRESS;
            return STATUS_INVALID_ADDRESS;
        }
    } else if (*ResolverStatus != STATUS_NOT_FOUND) {
        return status;
    }

    /* A NOT_FOUND result above can only occur before the Patch residency
     * transition becomes visible. Re-run the metadata-independent exact
     * mapping proof using the patched offset. */
    if (Adapter == NULL || Allocation == NULL ||
        (ApertureOffset & (PAGE_SIZE - 1u)) != 0u ||
        (Allocation->Plan.allocation_size & (PAGE_SIZE - 1u)) != 0u ||
        Allocation->Plan.allocation_size == 0u ||
        Allocation->Plan.allocation_size > (uint64_t)MAXSIZE_T ||
        ApertureOffset >= (uint64_t)Adapter->ApertureSegmentSize ||
        Allocation->Plan.allocation_size >
            (uint64_t)Adapter->ApertureSegmentSize - ApertureOffset ||
        Adapter->ApertureMappings == NULL ||
        Adapter->AperturePagePfns == NULL) {
        *ResolverStatus = STATUS_INVALID_ADDRESS;
        return STATUS_INVALID_ADDRESS;
    }
    allocation_pages =
        (SIZE_T)(Allocation->Plan.allocation_size / PAGE_SIZE);
    first_page = (SIZE_T)(ApertureOffset / PAGE_SIZE);
    if (allocation_pages == 0u ||
        first_page > Adapter->AperturePageCount ||
        allocation_pages > Adapter->AperturePageCount - first_page) {
        *ResolverStatus = STATUS_INVALID_ADDRESS;
        return STATUS_INVALID_ADDRESS;
    }
    for (mapping_index = 0u;
         mapping_index < Adapter->ApertureMappingCount;
         mapping_index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[mapping_index];
        AGXW_ALLOCATION *mapped_allocation;

        if (!mapping->InUse || mapping->Dummy ||
            mapping->Generation == 0u ||
            mapping->OffsetInPages != first_page ||
            mapping->NumberOfPages != allocation_pages)
            continue;
        mapped_allocation = AgxwAllocationOfMapping(mapping, Adapter);
        if (mapped_allocation != Allocation)
            continue;
        if (found) {
            *ResolverStatus = STATUS_INVALID_DEVICE_STATE;
            return STATUS_INVALID_DEVICE_STATE;
        }
        found = TRUE;
    }
    if (!found) {
        *ResolverStatus = STATUS_NOT_FOUND;
        return STATUS_NOT_FOUND;
    }
    for (page = 0u; page < allocation_pages; page++) {
        PFN_NUMBER pfn = Adapter->AperturePagePfns[first_page + page];

        if (pfn == AGXW_APERTURE_INVALID_PFN ||
            (uint64_t)pfn >=
                (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT)) {
            *ResolverStatus = STATUS_INVALID_ADDRESS;
            return STATUS_INVALID_ADDRESS;
        }
    }
    *ResolverStatus = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

static LONG AgxwCddTraceRectExtent(LONG End, LONG Start)
{
    int64_t extent = (int64_t)End - (int64_t)Start;

    if (extent > MAXLONG)
        return MAXLONG;
    if (extent < (-MAXLONG - 1))
        return (-MAXLONG - 1);
    return (LONG)extent;
}

static VOID AgxwCddTraceReset(
    PAGXW_ADAPTER Adapter, const RECT *SourceRect,
    const RECT *DestinationRect)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteStage,
        (LONG)AGXW_CDD_EXECUTE_STAGE_NONE);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteRawStatus, (LONG)STATUS_PENDING);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceState, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationState, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceFormat, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationFormat, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceWidth, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceHeight, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationWidth, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationHeight, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceRectWidth,
        SourceRect != NULL
            ? AgxwCddTraceRectExtent(SourceRect->right, SourceRect->left)
            : 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceRectHeight,
        SourceRect != NULL
            ? AgxwCddTraceRectExtent(SourceRect->bottom, SourceRect->top)
            : 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationRectWidth,
        DestinationRect != NULL
            ? AgxwCddTraceRectExtent(
                  DestinationRect->right, DestinationRect->left)
            : 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationRectHeight,
        DestinationRect != NULL
            ? AgxwCddTraceRectExtent(
                  DestinationRect->bottom, DestinationRect->top)
            : 0);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteSourceResolveStatus,
        (LONG)STATUS_PENDING);
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationResolveStatus,
        (LONG)STATUS_PENDING);
    /* Publish ENTRY last so a reader cannot mistake a partially reset record
     * for the terminal decision from the preceding Present. */
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteStage,
        (LONG)AGXW_CDD_EXECUTE_STAGE_ENTRY);
}

static VOID AgxwCddTraceAllocation(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    ULONG State, BOOLEAN Source)
{
    volatile LONG *state_field;
    volatile LONG *format_field;
    volatile LONG *width_field;
    volatile LONG *height_field;

    if (Adapter == NULL)
        return;
    state_field = Source ? &Adapter->CddPresentExecuteSourceState
                         : &Adapter->CddPresentExecuteDestinationState;
    format_field = Source ? &Adapter->CddPresentExecuteSourceFormat
                          : &Adapter->CddPresentExecuteDestinationFormat;
    width_field = Source ? &Adapter->CddPresentExecuteSourceWidth
                         : &Adapter->CddPresentExecuteDestinationWidth;
    height_field = Source ? &Adapter->CddPresentExecuteSourceHeight
                          : &Adapter->CddPresentExecuteDestinationHeight;
    (VOID)InterlockedExchange(
        format_field, Allocation != NULL ? (LONG)Allocation->Format : 0);
    (VOID)InterlockedExchange(
        width_field, Allocation != NULL ? (LONG)Allocation->Width : 0);
    (VOID)InterlockedExchange(
        height_field, Allocation != NULL ? (LONG)Allocation->Height : 0);
    (VOID)InterlockedExchange(state_field, (LONG)State);
}

/* v45.  A bare STATUS_NOT_FOUND from the aperture resolver is not actionable:
 * "never mapped" and "mapped in chunks we refused" need different fixes, and
 * only the ledger shape tells them apart. */
static VOID AgxwCddPublishSourceResolveDiag(
    PAGXW_ADAPTER Adapter, const struct agxw_aperture_resolve_diag *Diag)
{
    if (Adapter == NULL || Diag == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveAllocationPages,
        (LONG)Diag->AllocationPages);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveMappingMatches,
        (LONG)Diag->MappingMatches);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveMappedPages, (LONG)Diag->MappedPages);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveBaseFound, Diag->BaseFound ? 1 : 0);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveBaseOffsetPages,
        (LONG)Diag->BaseOffsetPages);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveBasePageCount,
        (LONG)Diag->BasePageCount);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveContiguousPages,
        (LONG)Diag->ContiguousPages);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveRejectPartial, 0);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveRejectAlign, (LONG)Diag->RejectAlign);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceResolveRejectDiscontiguous,
        (LONG)Diag->RejectDiscontiguous);
}

static VOID AgxwCddTraceStage(PAGXW_ADAPTER Adapter, ULONG Stage)
{
    if (Adapter != NULL) {
        (VOID)InterlockedExchange(
            &Adapter->CddPresentExecuteStage, (LONG)Stage);
    }
}

static VOID AgxwCddTraceFinish(
    PAGXW_ADAPTER Adapter, ULONG Stage, NTSTATUS Status)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteRawStatus, (LONG)Status);
    /* Stage is the terminal commit marker for the complete raw record. */
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteStage, (LONG)Stage);
}

static NTSTATUS AgxwCddMapSpanLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    uint64_t ApertureOffset, uint64_t AllocationOffset,
    SIZE_T RequestedBytes, PAGXW_CDD_ALIAS_MDL Storage,
    PAGXW_CDD_MAPPED_SPAN Span)
{
    uint64_t absolute;
    SIZE_T first_page;
    SIZE_T page_offset;
    SIZE_T maximum_bytes;
    SIZE_T page_count;
    PPFN_NUMBER pfns;
    SIZE_T index;
    MEMORY_CACHING_TYPE cache_type;

    if (Adapter == NULL || Allocation == NULL || Storage == NULL ||
        Span == NULL || RequestedBytes == 0u ||
        AllocationOffset >= Allocation->Plan.allocation_size ||
        (uint64_t)RequestedBytes >
            Allocation->Plan.allocation_size - AllocationOffset ||
        ApertureOffset > UINT64_MAX - AllocationOffset) {
        return STATUS_INVALID_PARAMETER;
    }
    absolute = ApertureOffset + AllocationOffset;
    first_page = (SIZE_T)(absolute / PAGE_SIZE);
    page_offset = (SIZE_T)(absolute & (PAGE_SIZE - 1u));
    maximum_bytes =
        (SIZE_T)AGXW_CDD_ALIAS_PAGE_CAPACITY * PAGE_SIZE - page_offset;
    if (RequestedBytes > maximum_bytes)
        RequestedBytes = maximum_bytes;
    page_count =
        (page_offset + RequestedBytes + PAGE_SIZE - 1u) / PAGE_SIZE;
    if (page_count == 0u ||
        page_count > (SIZE_T)AGXW_CDD_ALIAS_PAGE_CAPACITY ||
        first_page > Adapter->AperturePageCount ||
        page_count > Adapter->AperturePageCount - first_page) {
        return STATUS_INVALID_ADDRESS;
    }

    RtlZeroMemory(Storage, sizeof(*Storage));
    RtlZeroMemory(Span, sizeof(*Span));
    MmInitializeMdl(
        &Storage->Mdl, NULL, (ULONG)(page_count * PAGE_SIZE));
    Storage->Mdl.MdlFlags |= MDL_PAGES_LOCKED;
    pfns = MmGetMdlPfnArray(&Storage->Mdl);
    for (index = 0u; index < page_count; index++) {
        PFN_NUMBER pfn =
            Adapter->AperturePagePfns[first_page + index];

        if (pfn == AGXW_APERTURE_INVALID_PFN ||
            (uint64_t)pfn >=
                (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT)) {
            RtlZeroMemory(Storage, sizeof(*Storage));
            return STATUS_INVALID_ADDRESS;
        }
        pfns[index] = pfn;
    }
    cache_type = Allocation->Plan.cached != 0u
                     ? MmCached : MmWriteCombined;
    Span->Mapping = MmMapLockedPagesSpecifyCache(
        &Storage->Mdl, KernelMode, cache_type, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (Span->Mapping == NULL) {
        RtlZeroMemory(Storage, sizeof(*Storage));
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Span->Bytes = (PUCHAR)Span->Mapping + page_offset;
    Span->ByteCount = RequestedBytes;
    Span->Mdl = &Storage->Mdl;
    return STATUS_SUCCESS;
}

static VOID AgxwCddUnmapSpan(
    PAGXW_CDD_ALIAS_MDL Storage, PAGXW_CDD_MAPPED_SPAN Span)
{
    if (Span != NULL && Span->Mapping != NULL) {
        if (Span->IoSpaceMapping) {
            if (Span->MappingByteCount == 0u)
                KeBugCheckEx(
                    DRIVER_VERIFIER_DETECTED_VIOLATION,
                    0x4157583au, (ULONG_PTR)Span, 0u, 0u);
            MmUnmapIoSpace(Span->Mapping, Span->MappingByteCount);
        } else if (Span->ReservedWindow != NULL && Span->Mdl != NULL) {
            MmUnmapReservedMapping(Span->ReservedWindow, AGXW_ALLOCATION_ALIAS_MAPPING_TAG, Span->Mdl);
        } else if (Span->Mdl != NULL) {
            MmUnmapLockedPages(Span->Mapping, Span->Mdl);
        }
    }
    if (Span != NULL)
        RtlZeroMemory(Span, sizeof(*Span));
    if (Storage != NULL)
        RtlZeroMemory(Storage, sizeof(*Storage));
}

/* U1b pieces (0.20.3.0): the range and every PFN of a whole refill, checked
 * once before its first piece is mapped, so an invalid page fails the refill
 * before any byte moves, as one whole-frame map did. AgxwCddMapWholeLocked's
 * rules, which it still applies to each piece. */
static NTSTATUS AgxwCddWholePagesValidLocked(
    PAGXW_ADAPTER Adapter, uint64_t ApertureOffset, SIZE_T Length)
{
    SIZE_T first_page;
    SIZE_T page_count;
    SIZE_T index;

    if (Adapter == NULL || Length == 0u ||
        ApertureOffset > UINT64_MAX - Length) {
        return STATUS_INVALID_PARAMETER;
    }
    first_page = (SIZE_T)(ApertureOffset / PAGE_SIZE);
    page_count = ((SIZE_T)(ApertureOffset & (PAGE_SIZE - 1u)) + Length +
                  PAGE_SIZE - 1u) / PAGE_SIZE;
    if (first_page > Adapter->AperturePageCount ||
        page_count > Adapter->AperturePageCount - first_page) {
        return STATUS_INVALID_ADDRESS;
    }
    for (index = 0u; index < page_count; index++) {
        PFN_NUMBER pfn =
            Adapter->AperturePagePfns[first_page + index];

        if (pfn == AGXW_APERTURE_INVALID_PFN ||
            (uint64_t)pfn >=
                (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT)) {
            return STATUS_INVALID_ADDRESS;
        }
    }
    return STATUS_SUCCESS;
}

/* U1b (0.20.3.0): Length bytes of Allocation from ApertureOffset in ONE
 * mapping, through Mdl (Capacity PFNs). The PFN checks, the cache-type rule
 * and the mapping arguments are AgxwCddMapSpanLocked's: BugCheckOnFailure
 * FALSE, so a refused mapping returns NULL. STATUS_INSUFFICIENT_RESOURCES
 * means only "not mappable at once" (that NULL, or more pages than Mdl
 * holds), and the caller then copies by spans; an invalid PFN or range fails
 * before anything is mapped. Unmap with AgxwCddUnmapSpan(NULL, Span). */
static NTSTATUS AgxwCddMapWholeLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    uint64_t ApertureOffset, SIZE_T Length, PMDL Mdl, SIZE_T Capacity,
    PAGXW_CDD_MAPPED_SPAN Span)
{
    SIZE_T first_page;
    SIZE_T page_offset;
    SIZE_T page_count;
    PPFN_NUMBER pfns;
    SIZE_T index;
    MEMORY_CACHING_TYPE cache_type;

    if (Adapter == NULL || Allocation == NULL || Mdl == NULL ||
        Span == NULL || Length == 0u ||
        (uint64_t)Length > Allocation->Plan.allocation_size ||
        ApertureOffset > UINT64_MAX - Length) {
        return STATUS_INVALID_PARAMETER;
    }
    first_page = (SIZE_T)(ApertureOffset / PAGE_SIZE);
    page_offset = (SIZE_T)(ApertureOffset & (PAGE_SIZE - 1u));
    page_count = (page_offset + Length + PAGE_SIZE - 1u) / PAGE_SIZE;
    if (first_page > Adapter->AperturePageCount ||
        page_count > Adapter->AperturePageCount - first_page) {
        return STATUS_INVALID_ADDRESS;
    }
    if (page_count > Capacity)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(Span, sizeof(*Span));
    MmInitializeMdl(Mdl, NULL, (ULONG)(page_count * PAGE_SIZE));
    Mdl->MdlFlags |= MDL_PAGES_LOCKED;
    pfns = MmGetMdlPfnArray(Mdl);
    for (index = 0u; index < page_count; index++) {
        PFN_NUMBER pfn =
            Adapter->AperturePagePfns[first_page + index];

        if (pfn == AGXW_APERTURE_INVALID_PFN ||
            (uint64_t)pfn >=
                (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT)) {
            return STATUS_INVALID_ADDRESS;
        }
        pfns[index] = pfn;
    }
    cache_type = Allocation->Plan.cached != 0u
                     ? MmCached : MmWriteCombined;
    Span->Mapping = MmMapLockedPagesSpecifyCache(
        Mdl, KernelMode, cache_type, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (Span->Mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    Span->Bytes = (PUCHAR)Span->Mapping + page_offset;
    Span->ByteCount = Length;
    Span->Mdl = Mdl;
    return STATUS_SUCCESS;
}

/* Option A (FAILURE-MODES-J813-GPU-POOL.md K1; SHARED-SURFACES.md S7/S8):
 * validate provenance and clean+invalidate any UEFI WB cache lines across the
 * 17th AURA8171 reserved GPU pool before any WC mapping exists, then publish
 * Local Segment 2 via BackingPoolPartition + G17LocalPoolReady (never setting
 * J414s AGBP BackingPoolReady). Runs once at PASSIVE_LEVEL in AgxwG17BackendStart. */
_Use_decl_annotations_
NTSTATUS AgxwG17InitializeLocalPool(PAGXW_ADAPTER Adapter)
{
    const SIZE_T kChunkPages = 1024u; /* 4 MiB chunks -> 256 iterations for 1 GiB */
    const SIZE_T kChunkBytes = kChunkPages * PAGE_SIZE;
    struct agxw_unified_resource pool;
    PMDL mdl;
    uint64_t offset;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (!Adapter->J813UnifiedResourcesReady ||
        Adapter->J813HasLocalPool == 0u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    pool = Adapter->J813LocalPool;
    if (pool.flags != AGXW_UNIFIED_MEMORY_COMBINEDWRITE ||
        pool.start < UINT64_C(0x10000000000) ||
        pool.start >= (UINT64_C(1) << 42) ||
        pool.length > (UINT64_C(1) << 42) - pool.start ||
        ((pool.start | pool.length) & (AGXW_UNIFIED_LOCAL_POOL_ALIGN - 1u)) != 0u ||
        pool.length < AGXW_UNIFIED_LOCAL_POOL_MIN_SIZE ||
        pool.length > AGXW_UNIFIED_LOCAL_POOL_MAX_SIZE ||
        pool.start > (uint64_t)MAXLONGLONG ||
        pool.length > (uint64_t)MAXSIZE_T)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    mdl = (PMDL)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        sizeof(MDL) + kChunkPages * sizeof(PFN_NUMBER),
        AGXW_BACKING_POOL_KERNEL_MDL_TAG);
    if (mdl == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    /* K1: UEFI mapped DRAM write-back during boot services. Before any WC
     * mapping is created on these pages, temporarily map each 4 MiB slice WB
     * (PAGE_READWRITE), verify physical provenance, clean+invalidate every
     * line to DRAM, and unmap. After the loop, DSB SY closes the WB phase so
     * no WB and WC alias ever coexist (S8). */
    for (offset = 0u; offset < pool.length;) {
        uint64_t chunk_phys = pool.start + offset;
        SIZE_T chunk = (SIZE_T)((pool.length - offset) > (uint64_t)kChunkBytes
                                    ? (uint64_t)kChunkBytes
                                    : (pool.length - offset));
        SIZE_T pages = chunk / PAGE_SIZE;
        PHYSICAL_ADDRESS pa;
        PVOID mapping;
        PPFN_NUMBER pfns;
        SIZE_T page_index;
        PHYSICAL_ADDRESS check_first;
        PHYSICAL_ADDRESS check_last;

        pa.QuadPart = (LONGLONG)chunk_phys;
        mapping = MmMapIoSpaceEx(pa, chunk, PAGE_READWRITE);
        if (mapping == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        check_first = MmGetPhysicalAddress(mapping);
        check_last = MmGetPhysicalAddress(
            (PUCHAR)mapping + chunk - PAGE_SIZE);
        if ((uint64_t)check_first.QuadPart != chunk_phys ||
            (uint64_t)check_last.QuadPart != chunk_phys + chunk - PAGE_SIZE) {
            MmUnmapIoSpace(mapping, chunk);
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        MmInitializeMdl(mdl, mapping, (ULONG)chunk);
        mdl->MdlFlags |= MDL_PAGES_LOCKED | MDL_MAPPED_TO_SYSTEM_VA;
        mdl->MappedSystemVa = mapping;
        pfns = MmGetMdlPfnArray(mdl);
        for (page_index = 0u; page_index < pages; page_index++)
            pfns[page_index] =
                (PFN_NUMBER)((chunk_phys + (uint64_t)page_index * PAGE_SIZE) >>
                             PAGE_SHIFT);
        KeFlushIoBuffers(mdl, FALSE, TRUE);
        KeFlushIoBuffers(mdl, TRUE, TRUE);
        MmUnmapIoSpace(mapping, chunk);
        offset += chunk;
    }
    ExFreePoolWithTag(mdl, AGXW_BACKING_POOL_KERNEL_MDL_TAG);
    if (!NT_SUCCESS(status))
        return status;

    _DataSynchronizationBarrier();
    RtlZeroMemory(
        &Adapter->BackingPoolPartition, sizeof(Adapter->BackingPoolPartition));
    Adapter->BackingPoolPartition.vidmm_local_base = pool.start;
    Adapter->BackingPoolPartition.vidmm_local_size = pool.length;
    Adapter->BackingPoolPartition.vidmm_local_page_count =
        (uint32_t)(pool.length >> AGXW_BACKING_POOL_V1_PAGE_SHIFT);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Adapter->G17LocalPoolReady, 1);
    return STATUS_SUCCESS;
}

/* Only the local fill paths use the larger scratch MDL. Transfers and
 * scanout retain their original one-large-page alias bound. */
static NTSTATUS AgxwMapLocalWindowLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    uint64_t PhysicalAddress,
    SIZE_T RequestedBytes, PMDL Mdl, SIZE_T PageCapacity,
    PAGXW_CDD_MAPPED_SPAN Span)
{
    SIZE_T page_offset;
    SIZE_T maximum_bytes;
    SIZE_T page_count;
    SIZE_T mapping_bytes;
    PPFN_NUMBER pfns;
    SIZE_T index;
    PHYSICAL_ADDRESS mapping_physical;

    if (Adapter == NULL || Allocation == NULL || Mdl == NULL ||
        Span == NULL || RequestedBytes == 0u)
        return STATUS_INVALID_PARAMETER;
    /* Option A (S8): G17 local pool pages are strictly write-combined; never
     * create a WB mapping alias on G17 reserved local pages. */
    if (AgxwUsesAgx3Backend(Adapter) && Allocation->Plan.cached != 0u)
        return STATUS_INVALID_PARAMETER;
    if (PhysicalAddress <
            Adapter->BackingPoolPartition.vidmm_local_base ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)RequestedBytes >
            AGXW_PHYSICAL_ADDRESS_LIMIT - PhysicalAddress ||
        agxw_backing_pool_local_physical(
            &Adapter->BackingPoolPartition,
            PhysicalAddress -
                Adapter->BackingPoolPartition.vidmm_local_base,
            (uint64_t)RequestedBytes, 1u, &PhysicalAddress) !=
            AGXW_BACKING_POOL_OK) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->LocalSegmentRangeRejects);
        return STATUS_INVALID_ADDRESS;
    }

    page_offset = (SIZE_T)(PhysicalAddress & (PAGE_SIZE - 1u));
    maximum_bytes =
        (SIZE_T)PageCapacity * PAGE_SIZE - page_offset;
    if (RequestedBytes > maximum_bytes)
        RequestedBytes = maximum_bytes;
    page_count =
        (page_offset + RequestedBytes + PAGE_SIZE - 1u) / PAGE_SIZE;
    if (page_count == 0u ||
        page_count > (SIZE_T)PageCapacity)
        return STATUS_INVALID_ADDRESS;

    mapping_bytes = page_count * PAGE_SIZE;
    mapping_physical.QuadPart = (LONGLONG)(
        PhysicalAddress & ~(uint64_t)(PAGE_SIZE - 1u));
    RtlZeroMemory(Mdl, sizeof(MDL));
    RtlZeroMemory(Span, sizeof(*Span));
    Span->Mapping = MmMapIoSpaceEx(
        mapping_physical, mapping_bytes,
        Allocation->Plan.cached != 0u
            ? PAGE_READWRITE
            : PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (Span->Mapping == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    MmInitializeMdl(Mdl, Span->Mapping, (ULONG)mapping_bytes);
    Mdl->MdlFlags |=
        MDL_PAGES_LOCKED | MDL_MAPPED_TO_SYSTEM_VA;
    Mdl->MappedSystemVa = Span->Mapping;
    pfns = MmGetMdlPfnArray(Mdl);
    for (index = 0u; index < page_count; index++) {
        uint64_t page_physical =
            (PhysicalAddress & ~(uint64_t)(PAGE_SIZE - 1u)) +
            (uint64_t)index * PAGE_SIZE;

        if (page_physical >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
            MmUnmapIoSpace(Span->Mapping, mapping_bytes);
            RtlZeroMemory(Span, sizeof(*Span));
            RtlZeroMemory(Mdl, sizeof(MDL));
            return STATUS_INVALID_ADDRESS;
        }
        pfns[index] = (PFN_NUMBER)(page_physical >> PAGE_SHIFT);
    }
    Span->Bytes = (PUCHAR)Span->Mapping + page_offset;
    Span->ByteCount = RequestedBytes;
    Span->MappingByteCount = mapping_bytes;
    Span->Mdl = Mdl;
    Span->IoSpaceMapping = TRUE;
    if (AgxwDiagnosticsCountersEnabled(Adapter))
        (VOID)InterlockedIncrement64(
            &Adapter->LocalSegmentTransferMapCount);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwMapLocalPhysicalSpanLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    uint64_t PhysicalAddress,
    SIZE_T RequestedBytes, PAGXW_CDD_ALIAS_MDL Storage,
    PAGXW_CDD_MAPPED_SPAN Span)
{
    if (Storage == NULL)
        return STATUS_INVALID_PARAMETER;
    return AgxwMapLocalWindowLocked(Adapter, Allocation, PhysicalAddress,
        RequestedBytes, &Storage->Mdl, AGXW_CDD_ALIAS_PAGE_CAPACITY, Span);
}

/* Contiguous, range-checked VidMm fills. Keep stack use fixed and fall
 * back to the normal 64 KiB window if system PTEs are scarce. */
typedef struct _AGXW_FILL_MDL {
    MDL Mdl;
    PFN_NUMBER Pfns[64];
} AGXW_FILL_MDL;
_Static_assert(FIELD_OFFSET(AGXW_FILL_MDL, Pfns) == sizeof(MDL),
               "Fill PFNs must immediately follow the MDL");

static NTSTATUS AgxwMapFillWindowLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    uint64_t PhysicalAddress, SIZE_T RequestedBytes,
    AGXW_FILL_MDL *Storage, PAGXW_CDD_MAPPED_SPAN Span)
{
    NTSTATUS status = AgxwMapLocalWindowLocked(Adapter, Allocation,
        PhysicalAddress, RequestedBytes, &Storage->Mdl,
        RTL_NUMBER_OF(Storage->Pfns), Span);
    if (status == STATUS_INSUFFICIENT_RESOURCES &&
        RequestedBytes > AGXW_WDDM_LARGE_PAGE_SIZE)
        status = AgxwMapLocalWindowLocked(Adapter, Allocation,
            PhysicalAddress, RequestedBytes, &Storage->Mdl,
            AGXW_CDD_ALIAS_PAGE_CAPACITY, Span);
    return status;
}

/* Little-endian repeating pattern. Align wide stores even for a sub-page
 * fill. No reads from the write-combined destination, including the tail. */
static VOID AgxwFillPatternBytes(PUCHAR Bytes, SIZE_T Count, ULONG Pattern,
                                 SIZE_T Phase)
{
    while (Count != 0u && ((ULONG_PTR)Bytes & 7u) != 0u) {
        *Bytes++ = (UCHAR)(Pattern >> (8u * (Phase++ & 3u)));
        --Count;
    }
    if (Count >= 8u) {
        uint64_t pair = (uint64_t)Pattern | ((uint64_t)Pattern << 32);
        ULONG word = (ULONG)(pair >> (8u * (Phase & 3u)));
        pair = (uint64_t)word | ((uint64_t)word << 32);
        while (Count >= 8u) {
            RtlCopyMemory(Bytes, &pair, sizeof(pair));
            Bytes += sizeof(pair);
            Count -= sizeof(pair);
        }
    }
    while (Count != 0u) {
        *Bytes++ = (UCHAR)(Pattern >> (8u * (Phase++ & 3u)));
        --Count;
    }
}

static NTSTATUS AgxwMapLocalSpanLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    uint64_t SegmentAddress, uint64_t AllocationOffset,
    SIZE_T RequestedBytes, PAGXW_CDD_ALIAS_MDL Storage,
    PAGXW_CDD_MAPPED_SPAN Span)
{
    uint64_t physical;

    if (Adapter == NULL || Allocation == NULL || Storage == NULL ||
        Span == NULL || RequestedBytes == 0u ||
        AllocationOffset >= Allocation->Plan.allocation_size ||
        (uint64_t)RequestedBytes >
            Allocation->Plan.allocation_size - AllocationOffset)
        return STATUS_INVALID_PARAMETER;
    if (agxw_backing_pool_local_transfer_physical(
            &Adapter->BackingPoolPartition, SegmentAddress,
            AllocationOffset, (uint64_t)RequestedBytes, &physical) !=
            AGXW_BACKING_POOL_OK) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->LocalSegmentRangeRejects);
        return STATUS_INVALID_ADDRESS;
    }
    return AgxwMapLocalPhysicalSpanLocked(
        Adapter, Allocation, physical, RequestedBytes, Storage, Span);
}

typedef struct _AGXW_CDD_APERTURE_BATCH {
    AGXW_ALLOCATION_SOURCE_ALIAS SourceAlias;
    AGXW_ALLOCATION_SOURCE_ALIAS DestinationAlias;
    PVOID SourceMapping;
    PVOID DestinationMapping;
    PUCHAR SourceBytes;
    PUCHAR DestinationBytes;
    SIZE_T ByteCount;
} AGXW_CDD_APERTURE_BATCH, *PAGXW_CDD_APERTURE_BATCH;

/* Build two run-sized MDLs from the already-preflighted aperture PFN ledger
 * and map them into adapter-lifetime reservations.  This is the fullscreen
 * CDD copy primitive: never allocate a system mapping here and never fall
 * back to the per-row mapper when either reservation is unavailable. */
static NTSTATUS AgxwCddMapApertureBatchLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Source,
    uint64_t SourceApertureOffset, const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, SIZE_T RequestedBytes,
    PAGXW_CDD_APERTURE_BATCH Batch)
{
    uint64_t source_absolute;
    uint64_t destination_absolute;
    SIZE_T source_first_page;
    SIZE_T destination_first_page;
    SIZE_T source_page_offset;
    SIZE_T destination_page_offset;
    SIZE_T source_page_count;
    SIZE_T destination_page_count;
    SIZE_T capacity_pages;
    PPFN_NUMBER source_pfns;
    PPFN_NUMBER destination_pfns;
    SIZE_T index;

    if (Batch == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Batch, sizeof(*Batch));
    if (Adapter == NULL || Source == NULL || Destination == NULL ||
        RequestedBytes == 0u ||
        Adapter->AllocationSourceAliasBatchScratch == NULL ||
        Adapter->AllocationCddDestinationBatchScratch == NULL ||
        Adapter->AllocationSourceAliasBatchMdl == NULL ||
        Adapter->AllocationSourceAliasBatchBackingMdl == NULL ||
        Adapter->AllocationSourceAliasBatchPageCapacity == 0u ||
        SourceApertureOffset > UINT64_MAX - RequestedBytes ||
        DestinationApertureOffset > UINT64_MAX - RequestedBytes)
        return STATUS_INSUFFICIENT_RESOURCES;

    source_absolute = SourceApertureOffset;
    destination_absolute = DestinationApertureOffset;
    source_first_page = (SIZE_T)(source_absolute / PAGE_SIZE);
    destination_first_page = (SIZE_T)(destination_absolute / PAGE_SIZE);
    source_page_offset = (SIZE_T)(source_absolute & (PAGE_SIZE - 1u));
    destination_page_offset =
        (SIZE_T)(destination_absolute & (PAGE_SIZE - 1u));
    Batch->ByteCount = agxw_cdd_batch_chunk(
        RequestedBytes, source_page_offset, destination_page_offset);
    if (Batch->ByteCount == 0u)
        return STATUS_INVALID_BUFFER_SIZE;
    source_page_count =
        (source_page_offset + Batch->ByteCount + PAGE_SIZE - 1u) /
        PAGE_SIZE;
    destination_page_count =
        (destination_page_offset + Batch->ByteCount + PAGE_SIZE - 1u) /
        PAGE_SIZE;
    capacity_pages =
        (SIZE_T)Adapter->AllocationSourceAliasBatchPageCapacity *
        NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
    if (source_page_count == 0u || destination_page_count == 0u ||
        source_page_count > capacity_pages ||
        destination_page_count > capacity_pages ||
        source_first_page > Adapter->AperturePageCount ||
        source_page_count > Adapter->AperturePageCount - source_first_page ||
        destination_first_page > Adapter->AperturePageCount ||
        destination_page_count >
            Adapter->AperturePageCount - destination_first_page)
        return STATUS_INVALID_ADDRESS;

    MmInitializeMdl(
        Adapter->AllocationSourceAliasBatchMdl, NULL,
        source_page_count * PAGE_SIZE);
    MmInitializeMdl(
        Adapter->AllocationSourceAliasBatchBackingMdl, NULL,
        destination_page_count * PAGE_SIZE);
    source_pfns = MmGetMdlPfnArray(
        Adapter->AllocationSourceAliasBatchMdl);
    destination_pfns = MmGetMdlPfnArray(
        Adapter->AllocationSourceAliasBatchBackingMdl);
    for (index = 0u; index < source_page_count; index++) {
        PFN_NUMBER pfn =
            Adapter->AperturePagePfns[source_first_page + index];

        if (pfn == AGXW_APERTURE_INVALID_PFN ||
            (uint64_t)pfn >=
                (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT))
            return STATUS_INVALID_ADDRESS;
        source_pfns[index] = pfn;
    }
    for (index = 0u; index < destination_page_count; index++) {
        PFN_NUMBER pfn =
            Adapter->AperturePagePfns[destination_first_page + index];

        if (pfn == AGXW_APERTURE_INVALID_PFN ||
            (uint64_t)pfn >=
                (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT))
            return STATUS_INVALID_ADDRESS;
        destination_pfns[index] = pfn;
    }
    Adapter->AllocationSourceAliasBatchMdl->MdlFlags |= MDL_PAGES_LOCKED;
    Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags |=
        MDL_PAGES_LOCKED;
    Batch->SourceAlias.Mdl = Adapter->AllocationSourceAliasBatchMdl;
    Batch->SourceAlias.CacheType =
        Source->Plan.cached != 0u ? MmCached : MmWriteCombined;
    Batch->DestinationAlias.Mdl =
        Adapter->AllocationSourceAliasBatchBackingMdl;
    Batch->DestinationAlias.CacheType =
        Destination->Plan.cached != 0u ? MmCached : MmWriteCombined;
    Batch->SourceMapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &Batch->SourceAlias, AGXW_SOURCE_ALIAS_BATCH_SLOT);
    if (Batch->SourceMapping == NULL)
        goto map_failed;
    Batch->DestinationMapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &Batch->DestinationAlias,
        AGXW_CDD_BATCH_DESTINATION_SLOT);
    if (Batch->DestinationMapping == NULL) {
        AgxwMemorySourceAliasUnmapLocked(
            Adapter, &Batch->SourceAlias, Batch->SourceMapping,
            AGXW_SOURCE_ALIAS_BATCH_SLOT);
        goto map_failed;
    }
    Batch->SourceBytes =
        (PUCHAR)Batch->SourceMapping + source_page_offset;
    Batch->DestinationBytes =
        (PUCHAR)Batch->DestinationMapping + destination_page_offset;
    return STATUS_SUCCESS;

map_failed:
    Adapter->AllocationSourceAliasBatchMdl->MdlFlags &=
        ~MDL_PAGES_LOCKED;
    Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags &=
        ~MDL_PAGES_LOCKED;
    RtlZeroMemory(Batch, sizeof(*Batch));
    return STATUS_INSUFFICIENT_RESOURCES;
}

static VOID AgxwCddUnmapApertureBatchLocked(
    PAGXW_ADAPTER Adapter, PAGXW_CDD_APERTURE_BATCH Batch)
{
    if (Adapter == NULL || Batch == NULL ||
        Batch->SourceMapping == NULL ||
        Batch->DestinationMapping == NULL)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575838u, (ULONG_PTR)Adapter,
                     Batch != NULL ? (ULONG_PTR)Batch->SourceMapping : 0u,
                     Batch != NULL
                         ? (ULONG_PTR)Batch->DestinationMapping : 0u);
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, &Batch->DestinationAlias, Batch->DestinationMapping,
        AGXW_CDD_BATCH_DESTINATION_SLOT);
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, &Batch->SourceAlias, Batch->SourceMapping,
        AGXW_SOURCE_ALIAS_BATCH_SLOT);
    Adapter->AllocationSourceAliasBatchMdl->MdlFlags &=
        ~MDL_PAGES_LOCKED;
    Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags &=
        ~MDL_PAGES_LOCKED;
    RtlZeroMemory(Batch, sizeof(*Batch));
}

typedef struct _AGXW_CDD_DESTINATION_BATCH {
    AGXW_ALLOCATION_SOURCE_ALIAS Alias;
    PVOID Mapping;
    PUCHAR Bytes;
    SIZE_T ByteCount;
} AGXW_CDD_DESTINATION_BATCH, *PAGXW_CDD_DESTINATION_BATCH;

/* Map only the direct aperture destination.  CDD's measured transition source
 * exists solely at a GPU VA, so the two-aperture helper above cannot represent
 * it.  The PFNs still come from the same preflighted aperture ledger and use
 * the same adapter-lifetime destination reservation; no mapping allocation is
 * permitted here. */
static NTSTATUS AgxwCddMapApertureDestinationBatchLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, uint64_t AllocationOffset,
    SIZE_T RequestedBytes, PAGXW_CDD_DESTINATION_BATCH Batch)
{
    uint64_t absolute;
    SIZE_T first_page;
    SIZE_T page_offset;
    SIZE_T page_count;
    SIZE_T capacity_pages;
    PPFN_NUMBER pfns;
    SIZE_T index;

    if (Batch == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Batch, sizeof(*Batch));
    if (Adapter == NULL || Destination == NULL || RequestedBytes == 0u ||
        Adapter->AllocationCddDestinationBatchScratch == NULL ||
        Adapter->AllocationSourceAliasBatchBackingMdl == NULL ||
        Adapter->AllocationSourceAliasBatchPageCapacity == 0u ||
        AllocationOffset > Destination->Plan.allocation_size ||
        (uint64_t)RequestedBytes >
            Destination->Plan.allocation_size - AllocationOffset ||
        DestinationApertureOffset > UINT64_MAX - AllocationOffset)
        return STATUS_INVALID_PARAMETER;

    absolute = DestinationApertureOffset + AllocationOffset;
    first_page = (SIZE_T)(absolute / PAGE_SIZE);
    page_offset = (SIZE_T)(absolute & (PAGE_SIZE - 1u));
    if (RequestedBytes > MAXSIZE_T - page_offset ||
        page_offset + RequestedBytes > MAXSIZE_T - (PAGE_SIZE - 1u))
        return STATUS_INVALID_BUFFER_SIZE;
    page_count =
        (page_offset + RequestedBytes + PAGE_SIZE - 1u) / PAGE_SIZE;
    capacity_pages =
        (SIZE_T)Adapter->AllocationSourceAliasBatchPageCapacity *
        NTASI_AGX_BO_SHADOW_MAX_SUBPAGES;
    if (page_count == 0u || page_count > capacity_pages ||
        first_page > Adapter->AperturePageCount ||
        page_count > Adapter->AperturePageCount - first_page)
        return STATUS_INVALID_ADDRESS;

    MmInitializeMdl(
        Adapter->AllocationSourceAliasBatchBackingMdl, NULL,
        page_count * PAGE_SIZE);
    pfns = MmGetMdlPfnArray(
        Adapter->AllocationSourceAliasBatchBackingMdl);
    for (index = 0u; index < page_count; index++) {
        PFN_NUMBER pfn = Adapter->AperturePagePfns[first_page + index];

        if (pfn == AGXW_APERTURE_INVALID_PFN ||
            (uint64_t)pfn >=
                (AGXW_PHYSICAL_ADDRESS_LIMIT >> PAGE_SHIFT))
            return STATUS_INVALID_ADDRESS;
        pfns[index] = pfn;
    }
    Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags |=
        MDL_PAGES_LOCKED;
    Batch->Alias.Mdl = Adapter->AllocationSourceAliasBatchBackingMdl;
    Batch->Alias.CacheType =
        Destination->Plan.cached != 0u ? MmCached : MmWriteCombined;
    Batch->Mapping = AgxwMemorySourceAliasMapLocked(
        Adapter, &Batch->Alias, AGXW_CDD_BATCH_DESTINATION_SLOT);
    if (Batch->Mapping == NULL) {
        Adapter->AllocationSourceAliasBatchBackingMdl->MdlFlags &=
            ~MDL_PAGES_LOCKED;
        RtlZeroMemory(Batch, sizeof(*Batch));
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Batch->Bytes = (PUCHAR)Batch->Mapping + page_offset;
    Batch->ByteCount = RequestedBytes;
    return STATUS_SUCCESS;
}

static VOID AgxwCddUnmapApertureDestinationBatchLocked(
    PAGXW_ADAPTER Adapter, PAGXW_CDD_DESTINATION_BATCH Batch)
{
    if (Adapter == NULL || Batch == NULL || Batch->Alias.Mdl == NULL ||
        Batch->Mapping == NULL)
        KeBugCheckEx(DRIVER_VERIFIER_DETECTED_VIOLATION,
                     0x41575839u, (ULONG_PTR)Adapter,
                     Batch != NULL ? (ULONG_PTR)Batch->Mapping : 0u, 0u);
    AgxwMemorySourceAliasUnmapLocked(
        Adapter, &Batch->Alias, Batch->Mapping,
        AGXW_CDD_BATCH_DESTINATION_SLOT);
    Batch->Alias.Mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    RtlZeroMemory(Batch, sizeof(*Batch));
}

/* Execute one fullscreen direct-aperture copy with a statically bounded
 * number of map/flush/unmap operations.  At 3024x1964 this is three batches
 * (six reserved mappings), versus the captured 1964 row pairs.  DeviceLock
 * still protects the PFN ledger, but it can no longer be held by an unbounded
 * page/row loop: oversize work is refused before the first write and a budget
 * overrun stops before the next batch. */
static NTSTATUS AgxwCddCopyLinearApertureLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Source,
    uint64_t SourceApertureOffset, const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, SIZE_T ByteCount)
{
    struct agxw_cdd_linear_plan plan;
    LARGE_INTEGER frequency;
    LARGE_INTEGER start;
    SIZE_T completed = 0u;
    uint32_t batches = 0u;

    if (Adapter == NULL || Source == NULL || Destination == NULL ||
        ByteCount == 0u ||
        agxw_cdd_linear_plan_offsets(
            (uint64_t)ByteCount,
            (SIZE_T)(SourceApertureOffset & (PAGE_SIZE - 1u)),
            (SIZE_T)(DestinationApertureOffset & (PAGE_SIZE - 1u)),
            &plan) != 0)
        return STATUS_NOT_SUPPORTED;
    start = KeQueryPerformanceCounter(&frequency);
    if (start.QuadPart < 0 || frequency.QuadPart <= 0)
        return STATUS_DEVICE_NOT_READY;

    while (completed < ByteCount) {
        AGXW_CDD_APERTURE_BATCH batch;
        NTSTATUS status = AgxwCddMapApertureBatchLocked(
            Adapter, Source, SourceApertureOffset + completed,
            Destination, DestinationApertureOffset + completed,
            ByteCount - completed, &batch);

        if (!NT_SUCCESS(status))
            return status;
        /* A noncached/write-combined allocation has no dirty CPU cache lines
         * to rendezvous across CPUs.  Calling KeFlushIoBuffers for it was pure
         * global-IPI overhead and is exactly where the hardware capture sat.
         * Preserve the WDDM cache-ownership boundary for genuinely cached
         * allocations only. */
        if (Source->Plan.cached != 0u) {
        /* CLEAN THEN INVALIDATE, because this source was written by the GPU.
         *
         * KeFlushIoBuffers' second argument is ReadOperation: FALSE cleans CPU
         * writes out before a device READ, TRUE invalidates CPU state so the
         * CPU can see what the device WROTE. A CDD blt copies a surface the GPU
         * just rendered, so the CPU is the reader and only the invalidate can
         * discard stale lines. Cleaning alone leaves them, and the copy
         * faithfully propagates whatever the CPU already had cached.
         *
         * Measured 0.1.775 on the boot spinner: CDD_PRESENT entry=47 blt=47
         * accepted=47 executed=47 failures=0 with CDD_COPY_SOURCE byte_or=0x00
         * over every sampled chunk -- 47 successful copies of nothing.
         *
         * The clean is KEPT and ordered first rather than replaced. Invalidate
         * alone would discard any genuinely pending CPU write to this source;
         * clean-then-invalidate is correct whichever side wrote it last. */
            KeFlushIoBuffers(batch.SourceAlias.Mdl, FALSE, TRUE);
            KeFlushIoBuffers(batch.SourceAlias.Mdl, TRUE, TRUE);
        }
        if (Destination->Plan.cached != 0u)
            KeFlushIoBuffers(batch.DestinationAlias.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(
            batch.DestinationBytes, batch.SourceBytes, batch.ByteCount);
        if (Destination->Plan.cached != 0u)
            KeFlushIoBuffers(batch.DestinationAlias.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        completed += batch.ByteCount;
        batches++;
        AgxwCddUnmapApertureBatchLocked(Adapter, &batch);
        if (completed < ByteCount) {
            LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);

            if (now.QuadPart < 0 ||
                agxw_cdd_qpc_budget_expired(
                    (uint64_t)start.QuadPart, (uint64_t)now.QuadPart,
                    (uint64_t)frequency.QuadPart,
                    AGXW_CDD_COPY_LOCK_BUDGET_US) != 0)
                return STATUS_IO_TIMEOUT;
        }
    }
    return batches == plan.batch_count ? STATUS_SUCCESS
                                       : STATUS_INVALID_DEVICE_STATE;
}

static BOOLEAN AgxwCddRectInside(
    const RECT *Rect, UINT Width, UINT Height)
{
    return Rect != NULL && Rect->left >= 0 && Rect->top >= 0 &&
           Rect->right > Rect->left && Rect->bottom > Rect->top &&
           (uint64_t)Rect->right <= (uint64_t)Width &&
           (uint64_t)Rect->bottom <= (uint64_t)Height;
}

static BOOLEAN AgxwCddFormatsByteCompatible(
    D3DDDIFORMAT SourceFormat, D3DDDIFORMAT DestinationFormat)
{
    /* CDD may pair an X8 shadow with the A8 shared primary it updates (both
     * packed BGRA32; scanout ignores alpha), or pair two A8B8G8R8 (RGBA32)
     * surfaces directly. Keep cross-channel BGRA<->RGBA and every other pair
     * fail-closed so a byte copy never swaps R and B. */
    BOOLEAN src_bgra = (SourceFormat == D3DDDIFMT_A8R8G8B8 ||
                        SourceFormat == D3DDDIFMT_X8R8G8B8);
    BOOLEAN dst_bgra = (DestinationFormat == D3DDDIFMT_A8R8G8B8 ||
                        DestinationFormat == D3DDDIFMT_X8R8G8B8);
    return (src_bgra && dst_bgra) ||
           (SourceFormat == D3DDDIFMT_A8B8G8R8 &&
            DestinationFormat == D3DDDIFMT_A8B8G8R8);
}

/*
 * STAGE 5 -- eviction transfer.
 *
 * VidMm may only evict an allocation if the driver can move its bytes, and it
 * only asks when EvictionSegmentSet is non-zero.  Those two must ship together:
 * a non-zero set with no transfer deadlocks paging, and a transfer with a zero
 * set is dead code.  Until now both were absent, so nothing could ever be
 * evicted from the aperture and the 1 GiB carveout simply filled and stayed
 * full (measured: 65175/65536 pages leased, 161 new lease failures in 50 s, a
 * client device destroyed every ~8 s as each failed create lost its device).
 *
 * The paging buffer is CPU-written scratch here -- we report
 * DXGK_PAGETABLEUPDATE_CPU_VIRTUAL and the GPU never executes it -- so the move
 * is performed synchronously with the CPU and consumes zero DMA bytes.  Only
 * aperture<->system is implemented, because those are the only two places an
 * allocation of ours can live; anything else is refused rather than reported as
 * a move that did not happen.
 */
static NTSTATUS AgxwPagingTransferSideBegin(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    UINT SegmentId, LARGE_INTEGER SegmentAddress, MDL *Mdl, UINT MdlOffset,
    SIZE_T TransferProgress, uint64_t AllocationOffset,
    SIZE_T RequestedBytes,
    PAGXW_CDD_ALIAS_MDL Storage, PAGXW_CDD_MAPPED_SPAN Span,
    PUCHAR *Bytes, SIZE_T *Available)
{
    *Bytes = NULL;
    *Available = 0u;

    if (SegmentId == 0u) {
        /* System memory: VidMm owns the MDL and it is already locked.  The
         * mapping belongs to the MDL, so it is not unmapped per chunk. */
        PUCHAR base;
        SIZE_T mdl_bytes;
        SIZE_T skip;

        if (Mdl == NULL)
            return STATUS_INVALID_PARAMETER;
        base = (PUCHAR)MmGetSystemAddressForMdlSafe(Mdl, NormalPagePriority);
        if (base == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        mdl_bytes = MmGetMdlByteCount(Mdl);
        skip = (SIZE_T)MdlOffset * PAGE_SIZE;
        if (skip > mdl_bytes || TransferProgress > mdl_bytes - skip)
            return STATUS_INVALID_ADDRESS;
        skip += TransferProgress;
        if (skip >= mdl_bytes)
            return STATUS_INVALID_ADDRESS;
        *Bytes = base + skip;
        *Available = mdl_bytes - skip;
        if (*Available > RequestedBytes)
            *Available = RequestedBytes;
        return STATUS_SUCCESS;
    }

    if (SegmentAddress.QuadPart < 0)
        return STATUS_NOT_SUPPORTED;

    if (SegmentId == AGXW_SEGMENT_LOCAL) {
        NTSTATUS status = AgxwMapLocalSpanLocked(
            Adapter, Allocation, (uint64_t)SegmentAddress.QuadPart,
            AllocationOffset, RequestedBytes, Storage, Span);

        if (!NT_SUCCESS(status))
            return status;
        *Bytes = Span->Bytes;
        *Available = Span->ByteCount;
        return STATUS_SUCCESS;
    }

    if (SegmentId != AGXW_SEGMENT_APERTURE)
        return STATUS_NOT_SUPPORTED;

    {
        NTSTATUS status = AgxwCddMapSpanLocked(
            Adapter, Allocation, (uint64_t)SegmentAddress.QuadPart,
            AllocationOffset, RequestedBytes, Storage, Span);

        if (!NT_SUCCESS(status))
            return status;
        *Bytes = Span->Bytes;
        *Available = Span->ByteCount;
    }
    return STATUS_SUCCESS;
}

/* G13 GPU-authoritative shadows (AgxwAllocationShadowGpuAuthoritative) whose
 * source PFNs a TRANSFER or VIRTUAL_FILL writes. ToSource publishes each bound page before the
 * copy and reports whether any exists; !ToSource gathers the merged source
 * back afterwards. Only PFNs VidMm still maps to this allocation are touched.
 * DeviceLock is held. */
static NTSTATUS AgxwPagingTransferGpuAuthPagesLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    uint64_t Offset, uint64_t Size, BOOLEAN ToSource, BOOLEAN *Found)
{
    SIZE_T page_index;
    SIZE_T end_page;

    if (Found != NULL)
        *Found = FALSE;
    if (Size == 0u || Allocation->FallbackRecords == NULL ||
        Allocation->ShadowPageCount == 0u ||
        Offset > UINT64_MAX - Size)
        return STATUS_SUCCESS;
    page_index = (SIZE_T)(Offset / NTASI_AGX_BO_UAT_PAGE_SIZE);
    end_page = (SIZE_T)(1u + (Offset + Size - 1u) / NTASI_AGX_BO_UAT_PAGE_SIZE);
    if (end_page > Allocation->ShadowPageCount)
        end_page = Allocation->ShadowPageCount;
    for (; page_index < end_page; page_index++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            AgxwMemoryFallbackAtLocked(Allocation, page_index);
        NTSTATUS status;

        if (record == NULL || record->State != 2u ||
            !AgxwAllocationShadowCanPublishLocked(Adapter, Allocation, record))
            continue;
        /* A completed GPU-only write deliberately stays dirty. Publish
         * before a partial restore and gather its merged bytes afterwards.
         * Never race the producer on a SYSTEM -> APERTURE transfer. */
        if (ToSource && InterlockedCompareExchange(
                &Allocation->SubmissionReferenceCount, 0, 0) != 0)
            return STATUS_DEVICE_BUSY;
        if (Found != NULL)
            *Found = TRUE;
        status = ToSource
                     ? AgxwMemoryCopyShadowToSourcePageLocked(
                           Adapter, Allocation, page_index)
                     : AgxwMemoryCopySourceIntoShadowLocked(
                           Adapter, &record->Alias, record->Page.source_pa,
                           &record->Backing);
        if (!NT_SUCCESS(status)) {
            (VOID)InterlockedIncrement(&Adapter->AllocationShadowSyncFailures);
            return status;
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwMemoryPagingMergeFillLocked(
    PAGXW_ADAPTER Adapter, HANDLE Handle, uint64_t Offset,
    uint64_t Size, BOOLEAN ToSource, BOOLEAN *Found)
{
    AGXW_ALLOCATION *allocation = AgxwAllocationFromDriverHandle(Handle, Adapter);

    if (allocation == NULL)
        return STATUS_INVALID_HANDLE;
    if (Offset > allocation->Plan.allocation_size ||
        Size > allocation->Plan.allocation_size - Offset)
        return STATUS_INVALID_ADDRESS;
    return AgxwPagingTransferGpuAuthPagesLocked(
        Adapter, allocation, Offset, Size, ToSource, Found);
}

_Use_decl_annotations_
NTSTATUS AgxwMemoryPagingTransferLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{
    AGXW_ALLOCATION *allocation;
    SIZE_T moved = 0u;
    SIZE_T total;
    BOOLEAN local_to_local;
    BOOLEAN reverse_order = FALSE;
    BOOLEAN identical_local = FALSE;
    BOOLEAN gpu_auth_destination = FALSE;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Args == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    total = Args->Transfer.TransferSize;
    if (total == 0u)
        return STATUS_SUCCESS;
    local_to_local =
        Args->Transfer.Source.SegmentId == AGXW_SEGMENT_LOCAL &&
        Args->Transfer.Destination.SegmentId == AGXW_SEGMENT_LOCAL;
    /* Same segment on both sides is legal only for Local Segment 2 relocation;
     * every other same-segment request moves nothing and is refused. */
    if (Args->Transfer.Source.SegmentId ==
            Args->Transfer.Destination.SegmentId &&
        !local_to_local)
        return STATUS_NOT_SUPPORTED;

    allocation = AgxwAllocationFromDriverHandle(
        Args->Transfer.hAllocation, Adapter);
    if (allocation == NULL)
        return STATUS_INVALID_HANDLE;
    /* Legacy TRANSFER reads/writes VidMm PFNs, not this allocation's canonical
     * primary pages. Do not report stale bytes as a successful migration. */
    if (Adapter->G17PrimaryWriteContract &&
        (allocation->Plan.primary || allocation->DirectScanout)) {
        if (!AgxwStandardPrimary(allocation)) return STATUS_NOT_SUPPORTED;
        if (allocation->StandardGpuActive || allocation->PrimaryCpuWriteActive ||
            allocation->PrimaryCpuWriteFailed || allocation->SubmissionReferenceCount != 0 ||
            allocation->ReadMappingReferenceCount != 0 ||
            !AgxwG17RenderCpuAccessReadyLocked(Adapter)) return STATUS_DEVICE_BUSY;
    }
    if ((uint64_t)Args->Transfer.TransferOffset >
            allocation->Plan.allocation_size ||
        (uint64_t)total >
            allocation->Plan.allocation_size -
                (uint64_t)Args->Transfer.TransferOffset) {
        return STATUS_INVALID_ADDRESS;
    }

    /* A CPU-inaccessible DEFAULT resource may retain completed GPU bytes in
     * native backing across submissions.  Eviction is the boundary where
     * VidMm consumes the aperture/system backing again, so publish only the
     * affected dirty native pages immediately before an aperture->system
     * transfer.  Normal rendering never enters this path; readback through a
     * GPU copy targets a CPU-visible staging allocation whose completion is
     * already published eagerly. */
    if (Args->Transfer.Source.SegmentId != 0u ||
        Args->Transfer.Destination.SegmentId == AGXW_SEGMENT_LOCAL) {
        BOOLEAN gpu_busy =
            InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0 &&
            InterlockedCompareExchange(
                &allocation->SubmissionReferenceCount, 0, 0) != 0;
        BOOLEAN local_busy =
            (Args->Transfer.Source.SegmentId == AGXW_SEGMENT_LOCAL ||
             Args->Transfer.Destination.SegmentId == AGXW_SEGMENT_LOCAL) &&
            (InterlockedCompareExchange(
                 &allocation->DisplayReferenceCount, 0, 0) != 0 ||
             InterlockedCompareExchange(
                 &allocation->ReadMappingReferenceCount, 0, 0) != 0);

        if (gpu_busy || local_busy) {
            if ((Args->Transfer.Source.SegmentId == AGXW_SEGMENT_LOCAL ||
                 Args->Transfer.Destination.SegmentId == AGXW_SEGMENT_LOCAL) &&
                AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->LocalSegmentTransferBusyRejects);
            return STATUS_DEVICE_BUSY;
        }
    }
    if (local_to_local) {
        uint64_t src_phys = 0u;
        uint64_t dst_phys = 0u;

        if (Args->Transfer.Source.SegmentAddress.QuadPart < 0 ||
            Args->Transfer.Destination.SegmentAddress.QuadPart < 0 ||
            agxw_backing_pool_local_transfer_physical(
                &Adapter->BackingPoolPartition,
                (uint64_t)Args->Transfer.Source.SegmentAddress.QuadPart,
                (uint64_t)Args->Transfer.TransferOffset, (uint64_t)total,
                &src_phys) != AGXW_BACKING_POOL_OK ||
            agxw_backing_pool_local_transfer_physical(
                &Adapter->BackingPoolPartition,
                (uint64_t)Args->Transfer.Destination.SegmentAddress.QuadPart,
                (uint64_t)Args->Transfer.TransferOffset, (uint64_t)total,
                &dst_phys) != AGXW_BACKING_POOL_OK) {
            if (AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->LocalSegmentRangeRejects);
            return STATUS_INVALID_ADDRESS;
        }
        if (src_phys == dst_phys) {
            identical_local = TRUE;
        } else if (dst_phys > src_phys &&
                   dst_phys - src_phys < (uint64_t)total) {
            reverse_order = TRUE;
        }
    }
    if (Args->Transfer.Source.SegmentId == AGXW_SEGMENT_APERTURE) {
        SIZE_T first_page =
            (SIZE_T)((uint64_t)Args->Transfer.TransferOffset /
                     NTASI_AGX_BO_UAT_PAGE_SIZE);
        uint64_t transfer_end =
            (uint64_t)Args->Transfer.TransferOffset + (uint64_t)total;
        SIZE_T end_page = transfer_end == 0u ? 0u : (SIZE_T)(
            1u + (transfer_end - 1u) / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T page_index;

        if (end_page > allocation->ShadowPageCount)
            return STATUS_INVALID_ADDRESS;
        for (page_index = first_page; page_index < end_page; page_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                AgxwMemoryFallbackAtLocked(allocation, page_index);

            if (record == NULL ||
                (record->Page.gpu_dirty == 0u &&
                 !AgxwAllocationShadowGpuAuthoritative(
                     Adapter, allocation, &record->Page)))
                continue;
            status = AgxwMemoryCopyShadowToSourcePageLocked(
                Adapter, allocation, page_index);
            if (!NT_SUCCESS(status)) {
                (VOID)InterlockedIncrement(
                    &Adapter->AllocationShadowSyncFailures);
                return status;
            }
        }
    }
    /* TRANSFER writes VidMm's aperture pages directly. A still-bound G13
     * GPU-authoritative shadow of those pages skips later source gathers, so
     * merge here: publish it first (keeps any bytes outside the range), then
     * gather the merged page back once the copy is done. */
    if (Args->Transfer.Destination.SegmentId == AGXW_SEGMENT_APERTURE) {
        status = AgxwPagingTransferGpuAuthPagesLocked(
            Adapter, allocation, (uint64_t)Args->Transfer.TransferOffset,
            (uint64_t)total, TRUE, &gpu_auth_destination);
        if (!NT_SUCCESS(status))
            return status;
    }

    if (identical_local) {
        moved = total;
        KeMemoryBarrier();
    } else if (reverse_order) {
        SIZE_T remaining = total;
        const SIZE_T max_chunk = (SIZE_T)AGXW_CDD_ALIAS_PAGE_CAPACITY * PAGE_SIZE;

        while (remaining > 0u) {
            AGXW_CDD_ALIAS_MDL source_storage;
            AGXW_CDD_ALIAS_MDL destination_storage;
            AGXW_CDD_MAPPED_SPAN source_span;
            AGXW_CDD_MAPPED_SPAN destination_span;
            PUCHAR source_bytes = NULL;
            PUCHAR destination_bytes = NULL;
            SIZE_T source_available = 0u;
            SIZE_T destination_available = 0u;
            SIZE_T chunk = remaining > max_chunk ? max_chunk : remaining;
            SIZE_T chunk_start = remaining - chunk;
            uint64_t offset = (uint64_t)Args->Transfer.TransferOffset + chunk_start;

            /* Keep each reverse chunk inside a single mapped local span so
             * partial-page starts never shrink available below chunk. */
            {
                SIZE_T src_page_off =
                    (SIZE_T)(((uint64_t)Args->Transfer.Source.SegmentAddress.QuadPart + offset) &
                             (PAGE_SIZE - 1u));
                SIZE_T dst_page_off =
                    (SIZE_T)(((uint64_t)Args->Transfer.Destination.SegmentAddress.QuadPart + offset) &
                             (PAGE_SIZE - 1u));
                SIZE_T max_avail = max_chunk -
                    (src_page_off > dst_page_off ? src_page_off : dst_page_off);

                if (chunk > max_avail) {
                    chunk = max_avail;
                    chunk_start = remaining - chunk;
                    offset = (uint64_t)Args->Transfer.TransferOffset + chunk_start;
                }
            }
            RtlZeroMemory(&source_storage, sizeof(source_storage));
            RtlZeroMemory(&destination_storage, sizeof(destination_storage));
            RtlZeroMemory(&source_span, sizeof(source_span));
            RtlZeroMemory(&destination_span, sizeof(destination_span));

            status = AgxwPagingTransferSideBegin(
                Adapter, allocation, Args->Transfer.Source.SegmentId,
                Args->Transfer.Source.SegmentAddress,
                Args->Transfer.Source.pMdl, Args->Transfer.MdlOffset,
                chunk_start, offset, chunk, &source_storage, &source_span,
                &source_bytes, &source_available);
            if (!NT_SUCCESS(status))
                break;
            status = AgxwPagingTransferSideBegin(
                Adapter, allocation, Args->Transfer.Destination.SegmentId,
                Args->Transfer.Destination.SegmentAddress,
                Args->Transfer.Destination.pMdl, Args->Transfer.MdlOffset,
                chunk_start, offset, chunk, &destination_storage, &destination_span,
                &destination_bytes, &destination_available);
            if (!NT_SUCCESS(status)) {
                AgxwCddUnmapSpan(&source_storage, &source_span);
                break;
            }
            if (source_available < chunk || destination_available < chunk) {
                AgxwCddUnmapSpan(&destination_storage, &destination_span);
                AgxwCddUnmapSpan(&source_storage, &source_span);
                status = STATUS_INVALID_BUFFER_SIZE;
                break;
            }
            KeMemoryBarrier();
            RtlMoveMemory(destination_bytes, source_bytes, chunk);
            if (allocation->Plan.cached != 0u)
                KeFlushIoBuffers(destination_span.Mdl, FALSE, TRUE);
            else
                KeFlushWriteBuffer();
            KeMemoryBarrier();
            AgxwCddUnmapSpan(&destination_storage, &destination_span);
            AgxwCddUnmapSpan(&source_storage, &source_span);
            remaining -= chunk;
            moved += chunk;
        }
    } else {
        while (moved < total) {
            AGXW_CDD_ALIAS_MDL source_storage;
            AGXW_CDD_ALIAS_MDL destination_storage;
            AGXW_CDD_MAPPED_SPAN source_span;
            AGXW_CDD_MAPPED_SPAN destination_span;
            PUCHAR source_bytes = NULL;
            PUCHAR destination_bytes = NULL;
            SIZE_T source_available = 0u;
            SIZE_T destination_available = 0u;
            SIZE_T chunk = total - moved;
            uint64_t offset = (uint64_t)Args->Transfer.TransferOffset + moved;

            RtlZeroMemory(&source_storage, sizeof(source_storage));
            RtlZeroMemory(&destination_storage, sizeof(destination_storage));
            RtlZeroMemory(&source_span, sizeof(source_span));
            RtlZeroMemory(&destination_span, sizeof(destination_span));

            status = AgxwPagingTransferSideBegin(
                Adapter, allocation, Args->Transfer.Source.SegmentId,
                Args->Transfer.Source.SegmentAddress,
                Args->Transfer.Source.pMdl, Args->Transfer.MdlOffset,
                moved, offset, chunk, &source_storage, &source_span,
                &source_bytes, &source_available);
            if (!NT_SUCCESS(status))
                break;
            status = AgxwPagingTransferSideBegin(
                Adapter, allocation, Args->Transfer.Destination.SegmentId,
                Args->Transfer.Destination.SegmentAddress,
                Args->Transfer.Destination.pMdl, Args->Transfer.MdlOffset,
                moved, offset, chunk, &destination_storage, &destination_span,
                &destination_bytes, &destination_available);
            if (!NT_SUCCESS(status)) {
                AgxwCddUnmapSpan(&source_storage, &source_span);
                break;
            }
            if (chunk > source_available)
                chunk = source_available;
            if (chunk > destination_available)
                chunk = destination_available;
            if (chunk == 0u) {
                AgxwCddUnmapSpan(&destination_storage, &destination_span);
                AgxwCddUnmapSpan(&source_storage, &source_span);
                status = STATUS_INVALID_BUFFER_SIZE;
                break;
            }
            if (allocation->Plan.cached != 0u &&
                Args->Transfer.Source.SegmentId != 0u) {
                KeFlushIoBuffers(source_span.Mdl, FALSE, TRUE);
                KeFlushIoBuffers(source_span.Mdl, TRUE, TRUE);
            }
            if (allocation->Plan.cached != 0u &&
                Args->Transfer.Destination.SegmentId != 0u)
                KeFlushIoBuffers(destination_span.Mdl, TRUE, TRUE);
            KeMemoryBarrier();
            RtlMoveMemory(destination_bytes, source_bytes, chunk);
            if (Args->Transfer.Destination.SegmentId != 0u) {
                if (allocation->Plan.cached != 0u)
                    KeFlushIoBuffers(destination_span.Mdl, FALSE, TRUE);
                else
                    KeFlushWriteBuffer();
            }
            KeMemoryBarrier();
            AgxwCddUnmapSpan(&destination_storage, &destination_span);
            AgxwCddUnmapSpan(&source_storage, &source_span);
            moved += chunk;
        }
    }
    if (NT_SUCCESS(status) && gpu_auth_destination) {
        status = AgxwPagingTransferGpuAuthPagesLocked(
            Adapter, allocation, (uint64_t)Args->Transfer.TransferOffset,
            (uint64_t)total, FALSE, NULL);
    }
    if (NT_SUCCESS(status))
        (VOID)InterlockedAdd64(
            &Adapter->PagingTransferBytes, (LONG64)moved);
    else
        (VOID)InterlockedExchange(
            &Adapter->PagingTransferLastStatus, (LONG)status);
    (VOID)InterlockedIncrement(&Adapter->PagingTransferCount);
    if (NT_SUCCESS(status) && AgxwDiagnosticsCountersEnabled(Adapter)) {
        if (Args->Transfer.Source.SegmentId == AGXW_SEGMENT_LOCAL)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentTransferOutBytes, (LONG64)moved);
        if (Args->Transfer.Destination.SegmentId == AGXW_SEGMENT_LOCAL)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentTransferInBytes, (LONG64)moved);
    }
    if (!NT_SUCCESS(status) && moved != 0 && AgxwStandardPrimary(allocation))
        allocation->PrimaryCpuWriteFailed = TRUE;
    return status;
}

/* Option A: real CPU fill for DXGK_OPERATION_FILL on Local Segment 2. Uses
 * WC mapping (never WB on G17 local pages, S8), exact 32-bit FillPattern with
 * byte phase, and write-buffer flush + memory barrier. DeviceLock held. */
_Use_decl_annotations_
NTSTATUS AgxwMemoryPagingFillLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{
    AGXW_ALLOCATION *allocation;
    SIZE_T total;
    SIZE_T filled = 0u;
    uint64_t destination_physical = 0u;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Args == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    total = Args->Fill.FillSize;
    if (total == 0u)
        return STATUS_SUCCESS;
    if (Args->Fill.Destination.SegmentId != AGXW_SEGMENT_LOCAL)
        return STATUS_NOT_SUPPORTED;
    if (Args->Fill.Destination.SegmentAddress.QuadPart < 0)
        return STATUS_INVALID_ADDRESS;

    allocation = AgxwAllocationFromDriverHandle(
        Args->Fill.hAllocation, Adapter);
    if (allocation == NULL)
        return STATUS_INVALID_HANDLE;
    if ((uint64_t)total > allocation->Plan.allocation_size)
        return STATUS_INVALID_ADDRESS;
    if ((InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0 &&
         InterlockedCompareExchange(
             &allocation->SubmissionReferenceCount, 0, 0) != 0) ||
        InterlockedCompareExchange(
            &allocation->DisplayReferenceCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &allocation->ReadMappingReferenceCount, 0, 0) != 0) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(
                &Adapter->LocalSegmentTransferBusyRejects);
        return STATUS_DEVICE_BUSY;
    }
    if (agxw_backing_pool_local_transfer_physical(
            &Adapter->BackingPoolPartition,
            (uint64_t)Args->Fill.Destination.SegmentAddress.QuadPart,
            0u, (uint64_t)total, &destination_physical) !=
        AGXW_BACKING_POOL_OK) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (VOID)InterlockedIncrement64(&Adapter->LocalSegmentRangeRejects);
        return STATUS_INVALID_ADDRESS;
    }

    while (filled < total) {
        AGXW_FILL_MDL storage;
        AGXW_CDD_MAPPED_SPAN span;
        SIZE_T requested = total - filled;
        RtlZeroMemory(&span, sizeof(span));
        status = AgxwMapFillWindowLocked(
            Adapter, allocation, destination_physical + filled,
            requested, &storage, &span);
        if (!NT_SUCCESS(status))
            break;
        if (span.ByteCount == 0u) {
            AgxwCddUnmapSpan(NULL, &span);
            status = STATUS_INVALID_BUFFER_SIZE;
            break;
        }
        if (allocation->Plan.cached != 0u)
            KeFlushIoBuffers(span.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        AgxwFillPatternBytes(span.Bytes, span.ByteCount, Args->Fill.FillPattern, filled);
        if (allocation->Plan.cached != 0u)
            KeFlushIoBuffers(span.Mdl, FALSE, TRUE);
        else
            KeFlushWriteBuffer();
        KeMemoryBarrier();
        filled += span.ByteCount;
        AgxwCddUnmapSpan(NULL, &span);
    }

    if (NT_SUCCESS(status))
        (VOID)InterlockedAdd64(&Adapter->PagingTransferBytes, (LONG64)filled);
    else
        (VOID)InterlockedExchange(&Adapter->PagingTransferLastStatus, (LONG)status);
    (VOID)InterlockedIncrement(&Adapter->PagingTransferCount);
    if (NT_SUCCESS(status) && AgxwDiagnosticsCountersEnabled(Adapter))
        (VOID)InterlockedExchangeAdd64(
            &Adapter->LocalSegmentTransferInBytes, (LONG64)filled);
    return status;
}

/* Option A: real DXGK_OPERATION_DISCARD_CONTENT handler. Validates Local
 * Segment 2 bounds when named, drops any stale shadow dirty marks on an idle
 * allocation, and issues a memory barrier. Safe for NULL hAllocation. */
_Use_decl_annotations_
NTSTATUS AgxwMemoryPagingDiscardContentLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{
    AGXW_ALLOCATION *allocation;

    if (Adapter == NULL || Args == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (Args->DiscardContent.hAllocation == NULL) {
        KeMemoryBarrier();
        return STATUS_SUCCESS;
    }
    allocation = AgxwAllocationFromDriverHandle(
        Args->DiscardContent.hAllocation, Adapter);
    if (allocation == NULL)
        return STATUS_INVALID_HANDLE;
    if (Args->DiscardContent.SegmentId == AGXW_SEGMENT_LOCAL) {
        uint64_t physical = 0u;

        if (Args->DiscardContent.SegmentAddress.QuadPart < 0 ||
            agxw_backing_pool_local_transfer_physical(
                &Adapter->BackingPoolPartition,
                (uint64_t)Args->DiscardContent.SegmentAddress.QuadPart,
                0u, allocation->Plan.allocation_size, &physical) !=
                AGXW_BACKING_POOL_OK) {
            if (AgxwDiagnosticsCountersEnabled(Adapter))
                (VOID)InterlockedIncrement64(
                    &Adapter->LocalSegmentRangeRejects);
            return STATUS_INVALID_ADDRESS;
        }
    }
    if (allocation->FallbackRecords != NULL &&
        allocation->ShadowPageCount != 0u &&
        InterlockedCompareExchange(
            &allocation->SubmissionReferenceCount, 0, 0) == 0) {
        SIZE_T page_index;

        for (page_index = 0u; page_index < allocation->ShadowPageCount;
             page_index++) {
            PAGXW_ALLOCATION_FALLBACK_RECORD record =
                AgxwMemoryFallbackAtLocked(allocation, page_index);

            if (record != NULL && record->State == 2u &&
                record->Page.gpu_dirty != 0u &&
                ntasi_agx_bo_shadow_complete_copy_out(&record->Page) ==
                    NTASI_AGX_BO_BACKING_OK) {
                (VOID)InterlockedDecrement(
                    &Adapter->AllocationShadowDirtyPages);
            }
        }
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

typedef struct _AGXW_PAGING_VIRTUAL_WALK_CONTEXT {
    PAGXW_ADAPTER Adapter;
    uint32_t VmId;
} AGXW_PAGING_VIRTUAL_WALK_CONTEXT,
    *PAGXW_PAGING_VIRTUAL_WALK_CONTEXT;

enum agxw_paging_virtual_backing_kind {
    AGXW_PAGING_VIRTUAL_BACKING_LOCAL = 1,
    AGXW_PAGING_VIRTUAL_BACKING_SHADOW = 2,
    AGXW_PAGING_VIRTUAL_BACKING_DIRECT = 3,
};

typedef struct _AGXW_PAGING_VIRTUAL_SIDE {
    enum agxw_paging_virtual_backing_kind Kind;
    uint64_t PhysicalAddress;
    PAGXW_ALLOCATION_FALLBACK_RECORD Shadow;
} AGXW_PAGING_VIRTUAL_SIDE, *PAGXW_PAGING_VIRTUAL_SIDE;

typedef struct _AGXW_PAGING_VIRTUAL_MAPPING {
    AGXW_CDD_ALIAS_MDL Storage;
    AGXW_CDD_MAPPED_SPAN Span;
    PUCHAR Bytes;
    SIZE_T ByteCount;
    PAGXW_ALLOCATION_FALLBACK_RECORD Shadow;
    BOOLEAN Write;
} AGXW_PAGING_VIRTUAL_MAPPING, *PAGXW_PAGING_VIRTUAL_MAPPING;

/* BuildPagingBuffer holds DeviceLock, so every page-table CPU twin and TTBAT
 * slot stays live while this reader is in use. Keep the same authenticated
 * read boundary as SubmitCommandVirtual: TTBAT comes from its stamped _CRS
 * aperture and descendants only from the exact VM's retained UAT pages. */
static int AgxwMemoryPagingVirtualRead64(
    void *Context, uint64_t PhysicalAddress, uint64_t *Value)
{
    PAGXW_PAGING_VIRTUAL_WALK_CONTEXT context =
        (PAGXW_PAGING_VIRTUAL_WALK_CONTEXT)Context;
    PAGXW_ADAPTER adapter = context != NULL ? context->Adapter : NULL;
    const struct ntasi_agx_resource_range *ttbs;
    uint64_t cpu_cookie = 0u;
    uint64_t offset;

    if (adapter == NULL || Value == NULL)
        return -1;
    if (adapter->ApertureBases[NTASI_AGX_RESOURCE_TTBS] != NULL) {
        ttbs = &adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_TTBS];
        if (ttbs->start != 0u && PhysicalAddress >= ttbs->start) {
            offset = PhysicalAddress - ttbs->start;
            if (offset <= ttbs->length &&
                sizeof(*Value) <= ttbs->length - offset) {
                KeMemoryBarrier();
                RtlCopyMemory(
                    Value,
                    (const UCHAR *)adapter->ApertureBases[
                        NTASI_AGX_RESOURCE_TTBS] + (SIZE_T)offset,
                    sizeof(*Value));
                KeMemoryBarrier();
                return 0;
            }
        }
    }
    if (!AgxwResolveUserUatCpuSpanLocked(
            adapter, context->VmId, PhysicalAddress,
            sizeof(*Value), &cpu_cookie) &&
        !AgxwResolveGpuReadbackCpuSpanLocked(
            adapter, PhysicalAddress, sizeof(*Value), &cpu_cookie))
        return -1;
    KeMemoryBarrier();
    RtlCopyMemory(Value, (const void *)(ULONG_PTR)cpu_cookie, sizeof(*Value));
    KeMemoryBarrier();
    return 0;
}

static NTSTATUS AgxwMemoryPagingVirtualWalkRootLocked(
    PAGXW_ADAPTER Adapter, uint64_t RootPhysical, uint64_t VirtualAddress,
    uint8_t RequiredPermissions, uint64_t *PhysicalAddress, int *WalkResult);

static NTSTATUS AgxwMemoryPagingVirtualWalkRootCachedLocked(
    PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t RootPhysical,
    uint64_t VirtualAddress, uint8_t RequiredPermissions,
    struct ntasi_agx_uat_walk_cache *WalkCache,
    uint64_t *PhysicalAddress, int *WalkResult)
{
    const struct ntasi_agx_uat_params *uat = &AgxwHardwareProfile(Adapter)->uat;
    struct ntasi_agx_uat_walk_cache_entry *entry;
    uint64_t window;
    uint32_t slot;
    unsigned idx3;
    uint64_t leaf;
    uint64_t pa;

    if (WalkCache == NULL) {
        return AgxwMemoryPagingVirtualWalkRootLocked(
            Adapter, RootPhysical, VirtualAddress, RequiredPermissions,
            PhysicalAddress, WalkResult);
    }
    if (RootPhysical == 0u ||
        (RootPhysical & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u) {
        if (WalkResult != NULL)
            *WalkResult = NTASI_AGX_UAT_ERR_ARGUMENT;
        return STATUS_INVALID_PARAMETER;
    }
    idx3 = ntasi_agx_uat_index(uat, VirtualAddress, 3u);
    if (idx3 == ~0u) {
        if (WalkResult != NULL)
            *WalkResult = NTASI_AGX_UAT_ERR_ARGUMENT;
        return STATUS_INVALID_PARAMETER;
    }

    window = VirtualAddress >> NTASI_AGX_UAT_L2_BIT;
    slot = (uint32_t)(window ^ (RootPhysical >> NTASI_AGX_UAT_PAGE_BITS) ^
                      (uint64_t)VmId) &
           (NTASI_AGX_UAT_WALK_CACHE_ENTRY_COUNT - 1u);
    entry = &WalkCache->entries[slot];
    if (entry->valid && entry->ttbat_base == RootPhysical &&
        entry->vm_ctx == VmId && entry->sel == 0x524f4f54u &&
        entry->window == window && entry->l3_base != 0u) {
        WalkCache->hits++;
        leaf = ((const volatile uint64_t *)(ULONG_PTR)entry->l3_base)[idx3];
    } else {
        AGXW_PAGING_VIRTUAL_WALK_CONTEXT context;
        unsigned idx1;
        unsigned idx2;
        uint64_t pte1 = 0u;
        uint64_t pte2 = 0u;
        uint64_t l3_pa;
        uint64_t l3_cpu = 0u;

        WalkCache->misses++;
        entry->valid = 0;
        idx1 = ntasi_agx_uat_index(uat, VirtualAddress, 1u);
        idx2 = ntasi_agx_uat_index(uat, VirtualAddress, 2u);
        if (idx1 == ~0u || idx2 == ~0u) {
            if (WalkResult != NULL)
                *WalkResult = NTASI_AGX_UAT_ERR_ARGUMENT;
            return STATUS_INVALID_PARAMETER;
        }
        context.Adapter = Adapter;
        context.VmId = VmId;
        if (AgxwMemoryPagingVirtualRead64(
                &context, RootPhysical + (uint64_t)idx1 * 8u, &pte1) != 0) {
            if (WalkResult != NULL)
                *WalkResult = NTASI_AGX_UAT_ERR_READ;
            return STATUS_INVALID_ADDRESS;
        }
        if ((pte1 & NTASI_AGX_UAT_PTE_VALID) == 0u) {
            if (WalkResult != NULL)
                *WalkResult = NTASI_AGX_UAT_ERR_UNMAPPED;
            return STATUS_INVALID_ADDRESS;
        }
        if (AgxwMemoryPagingVirtualRead64(
                &context, (pte1 & NTASI_AGX_UAT_OFFSET_MASK) +
                              (uint64_t)idx2 * 8u,
                &pte2) != 0) {
            if (WalkResult != NULL)
                *WalkResult = NTASI_AGX_UAT_ERR_READ;
            return STATUS_INVALID_ADDRESS;
        }
        if ((pte2 & NTASI_AGX_UAT_PTE_VALID) == 0u) {
            if (WalkResult != NULL)
                *WalkResult = NTASI_AGX_UAT_ERR_UNMAPPED;
            return STATUS_INVALID_ADDRESS;
        }
        l3_pa = pte2 & NTASI_AGX_UAT_OFFSET_MASK;
        if ((l3_pa & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u ||
            (!AgxwResolveUserUatCpuSpanLocked(
                 Adapter, VmId, l3_pa, NTASI_AGX_UAT_PAGE_SIZE, &l3_cpu) &&
             !AgxwResolveGpuReadbackCpuSpanLocked(
                 Adapter, l3_pa, NTASI_AGX_UAT_PAGE_SIZE, &l3_cpu)) ||
            l3_cpu == 0u) {
            return AgxwMemoryPagingVirtualWalkRootLocked(
                Adapter, RootPhysical, VirtualAddress, RequiredPermissions,
                PhysicalAddress, WalkResult);
        }
        /* DeviceLock is held Exclusive across the walk cache's lifetime: one
         * barrier on L3 miss guarantees visibility for all 2,048 leaves in
         * this 32 MiB window without per-page DSB SY storms. */
        KeMemoryBarrier();
        entry->ttbat_base = RootPhysical;
        entry->l3_base = l3_cpu;
        entry->window = window;
        entry->vm_ctx = VmId;
        entry->sel = 0x524f4f54u;
        entry->valid = 1;
        leaf = ((const volatile uint64_t *)(ULONG_PTR)l3_cpu)[idx3];
    }

    if (!ntasi_agx_uat_pte_valid_page(leaf)) {
        if (WalkResult != NULL)
            *WalkResult = NTASI_AGX_UAT_ERR_UNMAPPED;
        return STATUS_INVALID_ADDRESS;
    }
    pa = (leaf & NTASI_AGX_UAT_OFFSET_MASK) |
         (VirtualAddress & (NTASI_AGX_UAT_PAGE_SIZE - 1u));
    if (WalkResult != NULL)
        *WalkResult = NTASI_AGX_UAT_OK;
    if (pa == 0u || pa >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
        *PhysicalAddress = 0u;
        return STATUS_INVALID_ADDRESS;
    }
    if ((ntasi_agx_uat_perm_gpu(leaf) & RequiredPermissions) !=
        RequiredPermissions) {
        *PhysicalAddress = 0u;
        return STATUS_ACCESS_DENIED;
    }
    *PhysicalAddress = pa;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwMemoryPagingVirtualWalkLocked(
    PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t VirtualAddress,
    uint8_t RequiredPermissions,
    struct ntasi_agx_uat_walk_cache *WalkCache,
    uint64_t *PhysicalAddress, int *WalkResult)
{
    AGXW_PAGING_VIRTUAL_WALK_CONTEXT context;
    const struct ntasi_agx_resource_range *ttbs;
    uint64_t leaf = 0u;
    int result;

    if (WalkResult != NULL)
        *WalkResult = NTASI_AGX_UAT_ERR_ARGUMENT;
    if (PhysicalAddress != NULL)
        *PhysicalAddress = 0u;
    if (Adapter == NULL || VmId == 0u ||
        VmId >= AGXW_VM_CONTEXT_COUNT || VirtualAddress == 0u ||
        PhysicalAddress == NULL)
        return STATUS_INVALID_PARAMETER;
    if (AgxwUsesAgx3Backend(Adapter) || Adapter->G17PrimaryWriteContract) {
        /* G17 TTBAT lives in the boot session's region, indexed by the G17
         * context, not in the G14 _CRS aperture: walk the VM's published
         * root directly (with L3 leaf-table caching in WalkCache). */
        uint64_t root = 0u;

        if (!AgxwG17RenderVmRootLocked(Adapter, VmId, &root))
            return STATUS_INVALID_DEVICE_STATE;
        return AgxwMemoryPagingVirtualWalkRootCachedLocked(
            Adapter, VmId, root, VirtualAddress, RequiredPermissions,
            WalkCache, PhysicalAddress, WalkResult);
    }
    ttbs = &Adapter->ResourceInventory.ranges[
        NTASI_AGX_RESOURCE_TTBS];
    if (ttbs->start == 0u ||
        Adapter->ApertureBases[NTASI_AGX_RESOURCE_TTBS] == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    context.Adapter = Adapter;
    context.VmId = VmId;
    result = ntasi_agx_uat_walk_cached(
        &AgxwHardwareProfile(Adapter)->uat,
        AgxwMemoryPagingVirtualRead64, &context,
        ttbs->start, VmId, VirtualAddress, WalkCache,
        PhysicalAddress, &leaf);
    if (WalkResult != NULL)
        *WalkResult = result;
    if (result != NTASI_AGX_UAT_OK || *PhysicalAddress == 0u ||
        *PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT)
        return STATUS_INVALID_ADDRESS;
    if ((ntasi_agx_uat_perm_gpu(leaf) & RequiredPermissions) !=
        RequiredPermissions)
        return STATUS_ACCESS_DENIED;
    return STATUS_SUCCESS;
}

/* The rootless counterpart of AgxwMemoryPagingVirtualWalkLocked. The paging
 * context owns real page tables -- the driver wrote every one of their PTEs in
 * UPDATE_PAGE_TABLE -- it simply has no TTBAT slot to look a root up in. Walk
 * from the root those same transactions published for the process. The reader
 * is unchanged and still admits only retained hardware table twins, so this
 * widens the address authority without widening what memory can be read. */
static NTSTATUS AgxwMemoryPagingVirtualWalkRootLocked(
    PAGXW_ADAPTER Adapter, uint64_t RootPhysical, uint64_t VirtualAddress,
    uint8_t RequiredPermissions, uint64_t *PhysicalAddress, int *WalkResult)
{
    AGXW_PAGING_VIRTUAL_WALK_CONTEXT context;
    uint64_t leaf = 0u;
    int result;

    if (WalkResult != NULL)
        *WalkResult = NTASI_AGX_UAT_ERR_ARGUMENT;
    if (PhysicalAddress != NULL)
        *PhysicalAddress = 0u;
    if (Adapter == NULL || RootPhysical == 0u || VirtualAddress == 0u ||
        PhysicalAddress == NULL)
        return STATUS_INVALID_PARAMETER;
    context.Adapter = Adapter;
    context.VmId = 0u;
    result = ntasi_agx_uat_walk_root(
        &AgxwHardwareProfile(Adapter)->uat,
        AgxwMemoryPagingVirtualRead64, &context,
        RootPhysical, VirtualAddress, PhysicalAddress, &leaf);
    if (WalkResult != NULL)
        *WalkResult = result;
    if (result != NTASI_AGX_UAT_OK || *PhysicalAddress == 0u ||
        *PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
        *PhysicalAddress = 0u;
        return STATUS_INVALID_ADDRESS;
    }
    if ((ntasi_agx_uat_perm_gpu(leaf) & RequiredPermissions) !=
        RequiredPermissions) {
        *PhysicalAddress = 0u;
        return STATUS_ACCESS_DENIED;
    }
    return STATUS_SUCCESS;
}

/* J813 primary writer leases. DeviceLock serializes admission, DCP acquisition,
 * paging and completion. A retained reference is to allocation-owned backing,
 * never a client PFN declaration. Quarantine deliberately keeps every reference
 * after ambiguous publication/loss; no display/reuse/free success is reported. */


















/* DeviceLock held. CPU source identity is independently checked against the
 * live aperture ledger. A leaf/alias pointer alone does not retain VidMm PFNs. */
static NTSTATUS AgxwStandardNativeReadyLocked(PAGXW_ADAPTER Adapter,
                                             PAGXW_ALLOCATION Allocation)
{
    if (!AgxwStandardPrimary(Allocation) || Allocation->PrimaryCpuWriteActive ||
        Allocation->PrimaryCpuWriteFailed || Allocation->FallbackRecords == NULL ||
        Allocation->ShadowPageCount == 0 || Allocation->StandardGpuActive) {
        ULONG mask =
            (!AgxwStandardPrimary(Allocation) ? (1u << 0) : 0u) |
            (Allocation != NULL && Allocation->PrimaryCpuWriteActive ? (1u << 1) : 0u) |
            (Allocation != NULL && Allocation->PrimaryCpuWriteFailed ? (1u << 2) : 0u) |
            (Allocation == NULL || Allocation->FallbackRecords == NULL ||
                     Allocation->ShadowPageCount == 0
                 ? (1u << 3) : 0u) |
            (Allocation != NULL && Allocation->StandardGpuActive ? (1u << 4) : 0u);
        AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                             STATUS_DEVICE_BUSY, (0x15u << 24) | mask,
                             Allocation != NULL ? (ULONGLONG)Allocation->ShadowPageCount : 0u);
        return STATUS_DEVICE_BUSY;
    }
    for (SIZE_T i = 0; i < Allocation->ShadowPageCount; i++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD r = &Allocation->FallbackRecords[i];
        ULONG mask =
            (r->State != 2 ? (1u << 5) : 0u) |
            (r->Allocation != Allocation || r->PageIndex != i ? (1u << 6) : 0u) |
            (!r->Page.bound || r->Page.source_count != NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ? (1u << 7) : 0u) |
            (r->Backing.CpuAddress == NULL || r->Backing.Mdl == NULL ? (1u << 8) : 0u) |
            (r->Backing.CacheType != MmNonCached ? (1u << 9) : 0u) |
            (r->Alias.Mdl == NULL || r->Alias.CacheType != MmWriteCombined ? (1u << 10) : 0u) |
            (!AgxwMemorySourceAliasMatches(&r->Alias, r->Page.source_pa) ? (1u << 11) : 0u) |
            (!AgxwAllocationSourcePagesMapped(Adapter, Allocation, r->Page.source_pa) ? (1u << 12) : 0u);
        if (mask != 0u) {
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                 STATUS_INVALID_DEVICE_STATE,
                                 (0x15u << 24) | (((ULONG)r->State & 0xfu) << 16) | mask,
                                 ((ULONGLONG)i << 32) | (ULONGLONG)Allocation->ShadowPageCount);
            return STATUS_INVALID_DEVICE_STATE;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwStandardNativeCopyLocked(PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION Allocation, BOOLEAN ToCpu)
{
    NTSTATUS status;
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    BOOLEAN batch_usable = TRUE;
    SIZE_T i = 0u;

    while (i < Allocation->ShadowPageCount) {
        AGXW_SOURCE_ALIAS_BATCH batch;
        SIZE_T run = 0u;

        if (batch_usable) {
            run = AgxwMemorySourceAliasBatchMapLocked(
                Adapter, Allocation->FallbackRecords, i,
                Allocation->ShadowPageCount, &batch, &batch_usable);
        }
        if (run != 0u) {
            SIZE_T bytes = run * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;

            if (ToCpu) {
                KeFlushIoBuffers(batch.BackingMdl, TRUE, TRUE);
                KeMemoryBarrier();
                RtlCopyMemory(batch.Mapping, batch.BackingMapping, bytes);
                KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
                KeMemoryBarrier();
                AgxwMemorySourceAliasBatchUnmapLocked(&batch);
                (VOID)InterlockedExchangeAdd64(
                    &Adapter->AllocationShadowCopyOutBytes, (LONG64)bytes);
            } else {
                KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
                KeFlushIoBuffers(batch.BackingMdl, TRUE, TRUE);
                KeMemoryBarrier();
                RtlCopyMemory(batch.BackingCpuAddress, batch.Mapping, bytes);
                KeFlushIoBuffers(batch.BackingMdl, FALSE, TRUE);
                KeMemoryBarrier();
                AgxwMemorySourceAliasBatchUnmapLocked(&batch);
                (VOID)InterlockedExchangeAdd64(
                    &Adapter->AllocationShadowCopyInBytes, (LONG64)bytes);
            }
            i += run;
            continue;
        }
        {
            PAGXW_ALLOCATION_FALLBACK_RECORD r = &Allocation->FallbackRecords[i];
            status = ToCpu ? AgxwMemoryCopyShadowBytesToSourcePageLocked(Adapter, Allocation, i) :
                AgxwMemoryCopySourceIntoShadowLocked(Adapter, &r->Alias, r->Page.source_pa, &r->Backing);
            if (!NT_SUCCESS(status)) {
                Allocation->PrimaryCpuWriteFailed = TRUE;
                return status; /* partial content is not reusable or displayable */
            }
        }
        i++;
    }
    return STATUS_SUCCESS;
#else
    for (SIZE_T i = 0; i < Allocation->ShadowPageCount; i++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD r = &Allocation->FallbackRecords[i];
        status = ToCpu ? AgxwMemoryCopyShadowBytesToSourcePageLocked(Adapter, Allocation, i) :
            AgxwMemoryCopySourceIntoShadowLocked(Adapter, &r->Alias, r->Page.source_pa, &r->Backing);
        if (!NT_SUCCESS(status)) {
            Allocation->PrimaryCpuWriteFailed = TRUE;
            return status; /* partial content is not reusable or displayable */
        }
    }
    return STATUS_SUCCESS;
#endif
}

static BOOLEAN AgxwPrimaryWriteAllocationValid(PAGXW_ALLOCATION Allocation)
{
    return (AgxwStandardPrimary(Allocation) ||
            (Allocation->DirectScanout && Allocation->Plan.primary &&
             Allocation->Plan.direct_scanout && Allocation->Plan.shareable &&
             !Allocation->Plan.cpu_visible && !Allocation->Plan.cached)) &&
           Allocation->ContentDonor == NULL &&
           !Allocation->PrimaryCpuWriteActive && !Allocation->PrimaryCpuWriteFailed;
}

/* Producer S1 (D3), B3: a live write set names P while P's written-page
 * references exceed the quarantined ones; P is quarantined once any
 * quarantined set names it. Both under DeviceLock. */
BOOLEAN AgxwStandardWriteSetsLive(const AGXW_ALLOCATION *Allocation)
{
    return InterlockedCompareExchange(
               (volatile LONG *)&Allocation->PrimaryWriteReferenceCount, 0, 0) -
           InterlockedCompareExchange(
               (volatile LONG *)&Allocation->QuarantinedWriteRefs, 0, 0) > 0;
}

BOOLEAN AgxwStandardQuarantined(const AGXW_ALLOCATION *Allocation)
{
    return InterlockedCompareExchange(
               (volatile LONG *)&Allocation->QuarantinedWriteRefs, 0, 0) > 0;
}

static BOOLEAN AgxwPrimaryWritesNamePrimary(const AGXW_PRIMARY_WRITE_SET *Set)
{
    for (uint32_t i = 0; i < Set->Count; i++) {
        PAGXW_ALLOCATION a = Set->Pages[i].Reference.Allocation;
        if (a != NULL && (AgxwStandardPrimary(a) || a->DirectScanout))
            return TRUE;
    }
    return FALSE;
}

VOID AgxwPrimaryWritesQuarantineLocked(PAGXW_ADAPTER Adapter,
    AGXW_PRIMARY_WRITE_SET **Set)
{
    BOOLEAN wake_display;
    if (Adapter == NULL || Set == NULL || *Set == NULL) return;
    /* B3: the set's written pages stay referenced for the boot; count them
     * once, here, so WriteSetsLive falls for the allocations it names. */
    for (uint32_t i = 0; i < (*Set)->Count; i++)
        if ((*Set)->Pages[i].Write && !(*Set)->Pages[i].NonPrimaryShadowWrite &&
            (*Set)->Pages[i].Reference.Allocation != NULL)
            (VOID)InterlockedIncrement(&(*Set)->Pages[i].Reference.Allocation->QuarantinedWriteRefs);
    wake_display = AgxwPrimaryWritesNamePrimary(*Set);
    (*Set)->Next = Adapter->G17PrimaryWriteQuarantine;
    Adapter->G17PrimaryWriteQuarantine = *Set;
    Adapter->G17PrimaryWriteQuarantineCount++;
    *Set = NULL;
    /* I1.8 + Pillar 3: wake display flip worker for both standard and direct
     * primaries on loss/TDR/failed publish. */
    if (wake_display) AgxwDisplayStandardWriteSetFinished(Adapter);
}

VOID AgxwPrimaryWritesReleaseAfterDrainedRecoveryLocked(PAGXW_ADAPTER Adapter,
    AGXW_PRIMARY_WRITE_SET **Set)
{
    AGXW_PRIMARY_WRITE_SET *set;
    if (Adapter == NULL || Set == NULL || *Set == NULL) return;
    set = *Set;
    /* Only called after hardware recovery has proven all firmware queues and
     * GPU DMA are drained and idle, so Published sets can safely drop their
     * SubmissionReferenceCount, NonPrimaryWriteRefs, PrimaryWriteReferenceCount
     * and StandardGpuActive without leaking UMA shadow slabs for the boot.
     * Never copies potentially corrupt GPU bytes out to CPU source pages. */
    if (set->Published) {
        if (!set->Acquired || set->HasStandardPrimaryPages) {
            for (uint32_t i = 0; i < set->Count; i++) {
                PAGXW_ALLOCATION a = set->Pages[i].Reference.Allocation;
                if (AgxwStandardPrimary(a))
                    a->StandardGpuActive = FALSE;
            }
        }
        set->Published = FALSE;
    }
    AgxwPrimaryWritesCancelLocked(Adapter, Set);
}

VOID AgxwPrimaryWritesCancelLocked(PAGXW_ADAPTER Adapter,
    AGXW_PRIMARY_WRITE_SET **Set)
{
    AGXW_PRIMARY_WRITE_SET *set;
    BOOLEAN wake_display;
    if (Adapter == NULL || Set == NULL || *Set == NULL) return;
    set = *Set;
    if (set->Published) {
        AgxwPrimaryWritesQuarantineLocked(Adapter, Set);
        return;
    }
    if (set->Acquired && !set->HasPrimaryPages && !set->HasNonPrimaryShadowWrites) {
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
        AGXW_PRIMARY_WRITE_SET *cached =
            (AGXW_PRIMARY_WRITE_SET *)Adapter->G17PrimaryWriteCache;
        if (set->Capacity <= 256u &&
            (cached == NULL || set->Capacity > cached->Capacity)) {
            if (cached != NULL)
                ExFreePoolWithTag(cached, 'wPGA');
            set->Next = NULL;
            set->Count = 0u;
            set->Published = FALSE;
            set->Acquired = FALSE;
            set->HasPrimaryPages = FALSE;
            set->HasStandardPrimaryPages = FALSE;
            set->HasNonPrimaryShadowWrites = FALSE;
            set->DirectWriteRangeCount = 0u;
            Adapter->G17PrimaryWriteCache = set;
        } else {
            ExFreePoolWithTag(set, 'wPGA');
        }
#else
        ExFreePoolWithTag(set, 'wPGA');
#endif
        *Set = NULL;
        return;
    }
    wake_display = AgxwPrimaryWritesNamePrimary(set);
    for (uint32_t i = 0; i < set->Count; i++) {
        if (set->Pages[i].NonPrimaryShadowWrite &&
            set->Pages[i].Reference.Allocation != NULL) {
            PAGXW_ALLOCATION a = set->Pages[i].Reference.Allocation;
            PAGXW_ALLOCATION_FALLBACK_RECORD r =
                AgxwMemoryFallbackAtLocked(a, set->Pages[i].Reference.PageIndex);
            if (r != NULL) {
                if (r->NonPrimaryWriteRefs > 0u)
                    r->NonPrimaryWriteRefs--;
                if (r->NonPrimaryWriteRefs == 0u && r->Page.gpu_dirty != 0u &&
                    ntasi_agx_bo_shadow_complete_copy_out(&r->Page) ==
                        NTASI_AGX_BO_BACKING_OK) {
                    (VOID)InterlockedDecrement(&Adapter->AllocationShadowDirtyPages);
                }
            }
            set->Pages[i].NonPrimaryShadowWrite = FALSE;
            set->Pages[i].Write = FALSE;
        } else if (set->Pages[i].Write && set->Pages[i].Reference.Allocation != NULL) {
            (VOID)InterlockedDecrement(&set->Pages[i].Reference.Allocation->PrimaryWriteReferenceCount);
        }
        AgxwDereferenceAllocationShadowForSubmissionLocked(Adapter,
            &set->Pages[i].Reference);
    }
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    {
        AGXW_PRIMARY_WRITE_SET *cached =
            (AGXW_PRIMARY_WRITE_SET *)Adapter->G17PrimaryWriteCache;
        if (set->Capacity <= 256u &&
            (cached == NULL || set->Capacity > cached->Capacity)) {
            if (cached != NULL)
                ExFreePoolWithTag(cached, 'wPGA');
            set->Next = NULL;
            set->Count = 0u;
            set->Published = FALSE;
            set->Acquired = FALSE;
            set->HasPrimaryPages = FALSE;
            set->HasStandardPrimaryPages = FALSE;
            set->HasNonPrimaryShadowWrites = FALSE;
            set->DirectWriteRangeCount = 0u;
            Adapter->G17PrimaryWriteCache = set;
        } else {
            ExFreePoolWithTag(set, 'wPGA');
        }
    }
#else
    ExFreePoolWithTag(set, 'wPGA');
#endif
    *Set = NULL;
    /* I1.8 + Pillar 3: wake display flip worker when a standard or direct
     * primary GPU write retires (Complete ends here) or cancels. */
    if (wake_display) AgxwDisplayStandardWriteSetFinished(Adapter);
}

_Use_decl_annotations_
NTSTATUS AgxwSyncNonPrimaryShadowRangeCachedForGpuLocked(
    PAGXW_ADAPTER Adapter,
    uint32_t VmId,
    uint64_t GpuVa,
    uint64_t Length,
    struct ntasi_agx_uat_walk_cache *WalkCache)
{
    uint64_t va;
    uint64_t end;
    PAGXW_ALLOCATION run_alloc = NULL;
    SIZE_T run_start = 0u;
    SIZE_T run_count = 0u;
    NTSTATUS status = STATUS_SUCCESS;
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    struct ntasi_agx_uat_walk_cache local_walk_cache;
    struct ntasi_agx_uat_walk_cache *active_walk_cache = WalkCache;
#else
    AGXW_UNUSED(WalkCache);
#endif

    if (Adapter == NULL || GpuVa == 0u || Length == 0u ||
        !AgxwG17RenderHasLiveShadowSlabs(Adapter) ||
        Adapter->NonPrimaryCpuVisibleShadowCount == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_SUCCESS;
    if (Length > UINT64_MAX - GpuVa)
        return STATUS_SUCCESS;
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    if (active_walk_cache == NULL) {
        RtlZeroMemory(&local_walk_cache, sizeof(local_walk_cache));
        active_walk_cache = &local_walk_cache;
    }
#endif
    end = GpuVa + Length;
    for (va = GpuVa & ~UINT64_C(0x3fff); va < end; va += NTASI_AGX_UAT_PAGE_SIZE) {
        uint64_t physical = 0u;
        PAGXW_ALLOCATION allocation = NULL;
        SIZE_T page_index = 0u;
        status = AgxwMemoryPagingVirtualWalkLocked(
            Adapter, VmId, va, NTASI_AGX_UAT_PERM_R,
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
            active_walk_cache,
#else
            NULL,
#endif
            &physical, NULL);
        if (!NT_SUCCESS(status)) {
            /* Control-stream ranges may be shorter than the conservative upper
             * bound (e.g., 64 KiB vs 128 KiB VDM buffer): stop cleanly at the
             * first unmapped page once any run has been flushed. */
            status = STATUS_SUCCESS;
            break;
        }
        status = AgxwFindAllocationShadowPhysicalLocked(
            Adapter, physical, &allocation, &page_index);
        if (status == STATUS_NOT_FOUND || !NT_SUCCESS(status)) {
            if (run_alloc != NULL) {
                status = AgxwSyncAllocationShadowRunForGpuLocked(
                    Adapter, run_alloc, run_start, run_count);
                run_alloc = NULL;
                run_count = 0u;
                if (!NT_SUCCESS(status))
                    return status;
            }
            status = STATUS_SUCCESS;
            continue;
        }
        if (AgxwAllocationShadowNeedsSourceCoherency(allocation)) {
            if (run_alloc == allocation && run_start + run_count == page_index) {
                run_count++;
            } else {
                if (run_alloc != NULL) {
                    status = AgxwSyncAllocationShadowRunForGpuLocked(
                        Adapter, run_alloc, run_start, run_count);
                    run_alloc = NULL;
                    run_count = 0u;
                    if (!NT_SUCCESS(status))
                        return status;
                }
                run_alloc = allocation;
                run_start = page_index;
                run_count = 1u;
            }
        } else if (run_alloc != NULL) {
            status = AgxwSyncAllocationShadowRunForGpuLocked(
                Adapter, run_alloc, run_start, run_count);
            run_alloc = NULL;
            run_count = 0u;
            if (!NT_SUCCESS(status))
                return status;
        }
    }
    if (run_alloc != NULL) {
        status = AgxwSyncAllocationShadowRunForGpuLocked(
            Adapter, run_alloc, run_start, run_count);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwSyncNonPrimaryShadowRangeForGpuLocked(
    PAGXW_ADAPTER Adapter,
    uint32_t VmId,
    uint64_t GpuVa,
    uint64_t Length)
{
    return AgxwSyncNonPrimaryShadowRangeCachedForGpuLocked(
        Adapter, VmId, GpuVa, Length, NULL);
}

_Use_decl_annotations_
NTSTATUS AgxwSyncExplicitSubmitReadRangesForGpuLocked(
    PAGXW_ADAPTER Adapter,
    uint32_t VmId,
    const struct agxw_submit_private *Private,
    uint32_t PrivateBytes,
    struct ntasi_agx_uat_walk_cache *WalkCache)
{
    const struct agxw_submit_read_range *ranges;
    uint32_t read_count;
    PAGXW_ALLOCATION run_alloc = NULL;
    SIZE_T run_start = 0u;
    SIZE_T run_count = 0u;
    PAGXW_ALLOCATION prev_alloc = NULL;
    SIZE_T prev_page_index = 0u;
    NTSTATUS status = STATUS_SUCCESS;
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    struct ntasi_agx_uat_walk_cache local_walk_cache;
    struct ntasi_agx_uat_walk_cache *active_walk_cache = WalkCache;
#else
    AGXW_UNUSED(WalkCache);
#endif

    if (Adapter == NULL || Private == NULL ||
        Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V6 ||
        !AgxwG17RenderHasLiveShadowSlabs(Adapter) ||
        Adapter->NonPrimaryCpuVisibleShadowCount == 0u ||
        Adapter->ExplicitCpuSyncShadowPageCount == 0u ||
        Adapter->AllocationShadowLookupCount == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_SUCCESS;
    if (agxw_profile_submit_private_validate(
            AgxwHardwareProfile(Adapter), Private, PrivateBytes) != 0)
        return STATUS_SUCCESS;
    read_count = agxw_submit_private_read_range_count(Private);
    ranges = agxw_submit_private_read_ranges(Private);
    if (read_count == 0u || ranges == NULL)
        return STATUS_SUCCESS;
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    if (active_walk_cache == NULL) {
        RtlZeroMemory(&local_walk_cache, sizeof(local_walk_cache));
        active_walk_cache = &local_walk_cache;
    }
#endif
    for (uint32_t i = 0u; i < read_count; i++) {
        uint64_t end;
        if (ranges[i].length == 0u ||
            ranges[i].gpu_va > UINT64_MAX - ranges[i].length)
            continue;
        end = ranges[i].gpu_va + ranges[i].length;
        for (uint64_t va = ranges[i].gpu_va & ~UINT64_C(0x3fff);
             va < end; va += NTASI_AGX_UAT_PAGE_SIZE) {
            uint64_t physical = 0u;
            uint64_t page_base;
            PAGXW_ALLOCATION allocation = NULL;
            SIZE_T page_index = 0u;

            status = AgxwMemoryPagingVirtualWalkLocked(
                Adapter, VmId, va, NTASI_AGX_UAT_PERM_R,
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
                active_walk_cache,
#else
                NULL,
#endif
                &physical, NULL);
            if (!NT_SUCCESS(status)) {
                prev_alloc = NULL;
                if (run_alloc != NULL) {
                    status = AgxwSyncAllocationShadowRunForGpuLocked(
                        Adapter, run_alloc, run_start, run_count);
                    run_alloc = NULL;
                    run_count = 0u;
                    if (!NT_SUCCESS(status))
                        return status;
                }
                status = STATUS_SUCCESS;
                continue;
            }
            page_base = physical & ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
            if (prev_alloc != NULL &&
                prev_page_index + 1u < prev_alloc->ShadowPageCount &&
                prev_alloc->FallbackRecords != NULL) {
                PAGXW_ALLOCATION_FALLBACK_RECORD cand =
                    &prev_alloc->FallbackRecords[prev_page_index + 1u];
                if (cand->State == 2u && cand->Allocation == prev_alloc &&
                    cand->PageIndex == prev_page_index + 1u &&
                    cand->Lookup.Allocation == prev_alloc &&
                    cand->Lookup.PageIndex == prev_page_index + 1u &&
                    cand->Lookup.PhysicalAddress == page_base &&
                    cand->Backing.PhysicalPages != NULL &&
                    cand->Backing.PhysicalPages[0] == page_base) {
                    allocation = prev_alloc;
                    page_index = prev_page_index + 1u;
                    status = STATUS_SUCCESS;
                } else {
                    status = AgxwFindAllocationShadowPhysicalLocked(
                        Adapter, physical, &allocation, &page_index);
                }
            } else {
                status = AgxwFindAllocationShadowPhysicalLocked(
                    Adapter, physical, &allocation, &page_index);
            }
            if (status == STATUS_NOT_FOUND || !NT_SUCCESS(status)) {
                prev_alloc = NULL;
                if (run_alloc != NULL) {
                    status = AgxwSyncAllocationShadowRunForGpuLocked(
                        Adapter, run_alloc, run_start, run_count);
                    run_alloc = NULL;
                    run_count = 0u;
                    if (!NT_SUCCESS(status))
                        return status;
                }
                status = STATUS_SUCCESS;
                continue;
            }
            prev_alloc = allocation;
            prev_page_index = page_index;
            if (!allocation->Plan.primary && !allocation->DirectScanout &&
                allocation->Plan.cpu_visible != 0u &&
                allocation->Plan.explicit_cpu_sync != 0u) {
                if (run_alloc == allocation &&
                    run_start + run_count == page_index) {
                    run_count++;
                } else {
                    if (run_alloc != NULL) {
                        status = AgxwSyncAllocationShadowRunForGpuLocked(
                            Adapter, run_alloc, run_start, run_count);
                        run_alloc = NULL;
                        run_count = 0u;
                        if (!NT_SUCCESS(status))
                            return status;
                    }
                    run_alloc = allocation;
                    run_start = page_index;
                    run_count = 1u;
                }
            } else if (run_alloc != NULL) {
                status = AgxwSyncAllocationShadowRunForGpuLocked(
                    Adapter, run_alloc, run_start, run_count);
                run_alloc = NULL;
                run_count = 0u;
                if (!NT_SUCCESS(status))
                    return status;
            }
        }
    }
    if (run_alloc != NULL) {
        status = AgxwSyncAllocationShadowRunForGpuLocked(
            Adapter, run_alloc, run_start, run_count);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

#define AGXW_CDM_WALK_CHUNK_BYTES 2048u

static BOOLEAN AgxwReadVmU32PhysicalLocked(
    PAGXW_ADAPTER Adapter,
    uint32_t VmId,
    struct ntasi_agx_uat_walk_cache *WalkCache,
    uint64_t *CachedPageVa,
    uint64_t *CachedPagePa,
    uint64_t *CachedChunkVa,
    uint8_t ChunkBuf[AGXW_CDM_WALK_CHUNK_BYTES],
    uint64_t GpuVa,
    uint32_t *OutWord)
{
    uint64_t page_va = GpuVa & ~UINT64_C(0x3fff);
    uint64_t chunk_va = GpuVa & ~((uint64_t)AGXW_CDM_WALK_CHUNK_BYTES - 1u);
    uint64_t chunk_off = GpuVa & ((uint64_t)AGXW_CDM_WALK_CHUNK_BYTES - 1u);
    uint64_t page_pa;

    if (OutWord == NULL || (GpuVa & 3u) != 0u ||
        chunk_off + sizeof(*OutWord) > AGXW_CDM_WALK_CHUNK_BYTES)
        return FALSE;
    if (*CachedChunkVa != chunk_va) {
        MM_COPY_ADDRESS copy_addr;
        SIZE_T copied = 0u;
        if (*CachedPageVa == page_va && *CachedPagePa != 0u) {
            page_pa = *CachedPagePa;
        } else {
            NTSTATUS st = AgxwMemoryPagingVirtualWalkLocked(
                Adapter, VmId, page_va, NTASI_AGX_UAT_PERM_R,
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
                WalkCache,
#else
                NULL,
#endif
                &page_pa, NULL);
            if (!NT_SUCCESS(st) || page_pa == 0u)
                return FALSE;
            *CachedPageVa = page_va;
            *CachedPagePa = page_pa;
        }
        copy_addr.PhysicalAddress.QuadPart =
            (LONGLONG)(page_pa + (chunk_va - page_va));
        if (!NT_SUCCESS(MmCopyMemory(ChunkBuf, copy_addr,
                                     AGXW_CDM_WALK_CHUNK_BYTES,
                                     MM_COPY_MEMORY_PHYSICAL, &copied)) ||
            copied != AGXW_CDM_WALK_CHUNK_BYTES) {
            *CachedChunkVa = UINT64_MAX;
            return FALSE;
        }
        *CachedChunkVa = chunk_va;
    }
    RtlCopyMemory(OutWord, ChunkBuf + chunk_off, sizeof(*OutWord));
    return TRUE;
}

_Use_decl_annotations_
NTSTATUS AgxwSyncLinkedCdmStreamForGpuLocked(
    PAGXW_ADAPTER Adapter,
    uint32_t VmId,
    uint64_t BaseVa,
    uint64_t EndVa,
    PULONG LinksSyncedOut)
{
    uint64_t len;
    uint64_t va;
    uint64_t chunk_end;
    uint64_t visited[128];
    uint8_t chunk_buf[AGXW_CDM_WALK_CHUNK_BYTES];
    uint32_t links = 0u;
    uint32_t steps;
    uint64_t cached_page_va = UINT64_MAX;
    uint64_t cached_page_pa = 0u;
    uint64_t cached_chunk_va = UINT64_MAX;
    struct ntasi_agx_uat_walk_cache walk_cache;
    NTSTATUS status;

    if (LinksSyncedOut != NULL)
        *LinksSyncedOut = 0u;
    if (Adapter == NULL || BaseVa == 0u || EndVa <= BaseVa ||
        !AgxwG17RenderHasLiveShadowSlabs(Adapter) ||
        Adapter->AllocationShadowLookupCount == 0u ||
        Adapter->NonPrimaryCpuVisibleShadowCount == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_SUCCESS;
    len = EndVa - BaseVa;
    if (len > UINT64_C(0x100000))
        len = UINT64_C(0x100000);
    {
        ULONG q_before = Adapter->ShadowCopyInQueueCount;
        LONG64 f_before = Adapter->ShadowCopyInFlushes;
        status = AgxwSyncNonPrimaryShadowRangeForGpuLocked(Adapter, VmId, BaseVa, len);
        if (!NT_SUCCESS(status))
            return status;
        if ((Adapter->ShadowCopyInQueueCount != q_before ||
             Adapter->ShadowCopyInFlushes != f_before) &&
            Adapter->ShadowCopyInQueueCount != 0u) {
            status = AgxwFlushShadowCopyInQueueLocked(Adapter);
            if (!NT_SUCCESS(status))
                return status;
        }
    }

    /* Walk AGX3/G15C CDM stream records and sync every linked 128 KiB chunk
     * (AGX_CDM_BLOCK_TYPE_STREAM_LINK = 1, matching HK_CMD_BO_SIZE) so
     * shadow-backed continuation chunks are never read as stale/zero memory by
     * CDM. */
    RtlZeroMemory(&walk_cache, sizeof(walk_cache));
    va = BaseVa;
    chunk_end = BaseVa + len;
    visited[0] = BaseVa;
    for (steps = 0u; steps < 65536u; steps++) {
        uint32_t w0 = 0u;
        uint32_t type;

        if (va + 4u > chunk_end)
            break;
        if (!AgxwReadVmU32PhysicalLocked(Adapter, VmId, &walk_cache,
                                         &cached_page_va, &cached_page_pa,
                                         &cached_chunk_va, chunk_buf,
                                         va, &w0))
            break;
        type = w0 >> 29u;
        if (type == 0u) { /* AGX_CDM_BLOCK_TYPE_LAUNCH */
            uint32_t mode = (w0 >> 27u) & 3u;
            uint32_t rec_len = (mode == 2u) ? 24u
                             : (mode == 1u) ? 36u
                             : (mode == 0u) ? 40u : 0u;
            if (rec_len == 0u || va + rec_len > chunk_end)
                break;
            va += rec_len;
        } else if (type == 1u) { /* AGX_CDM_BLOCK_TYPE_STREAM_LINK */
            uint32_t w1 = 0u;
            uint64_t target;
            BOOLEAN seen = FALSE;
            BOOLEAN with_return = ((w0 >> 28u) & 1u) != 0u;
            if (va + 8u > chunk_end || (w0 & 0x0fff0000u) != 0u || links >= 127u)
                break;
            if (!AgxwReadVmU32PhysicalLocked(Adapter, VmId, &walk_cache,
                                             &cached_page_va, &cached_page_pa,
                                             &cached_chunk_va, chunk_buf,
                                             va + 4u, &w1))
                break;
            target = ((uint64_t)(w0 & 0xffffu) << 32) | (uint64_t)w1;
            if (target == 0u || (target & 3u) != 0u)
                break;
            for (uint32_t k = 0u; k <= links; k++) {
                if (visited[k] == target) {
                    seen = TRUE;
                    break;
                }
            }
            if (!seen) {
                ULONG q_before = Adapter->ShadowCopyInQueueCount;
                LONG64 f_before = Adapter->ShadowCopyInFlushes;
                status = AgxwSyncNonPrimaryShadowRangeForGpuLocked(
                    Adapter, VmId, target, UINT64_C(0x20000));
                if (!NT_SUCCESS(status))
                    return status;
                if (!with_return &&
                    (Adapter->ShadowCopyInQueueCount != q_before ||
                     Adapter->ShadowCopyInFlushes != f_before) &&
                    Adapter->ShadowCopyInQueueCount != 0u) {
                    status = AgxwFlushShadowCopyInQueueLocked(Adapter);
                    if (!NT_SUCCESS(status))
                        return status;
                }
                links++;
                visited[links] = target;
            }
            if (with_return) {
                va += 8u;
            } else {
                if (seen)
                    break;
                va = target;
                chunk_end = target + UINT64_C(0x20000);
                cached_page_va = UINT64_MAX;
                cached_page_pa = 0u;
                cached_chunk_va = UINT64_MAX;
            }
        } else if (type == 2u || type == 4u) { /* STREAM_TERMINATE / RETURN */
            break;
        } else if (type == 3u || type == 5u) { /* BARRIER / LINK_PADDING */
            va += 4u;
        } else {
            break;
        }
    }
    if (LinksSyncedOut != NULL)
        *LinksSyncedOut = links;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwCaptureFaultShadowMetaLocked(
    PAGXW_ADAPTER Adapter,
    uint64_t PhysicalPage,
    uint32_t PageOffset,
    uint8_t *OutBuf)
{
    PAGXW_ALLOCATION allocation = NULL;
    SIZE_T page_index = 0u;
    uint32_t meta[8];
    NTSTATUS st;

    if (OutBuf == NULL)
        return;
    RtlZeroMemory(OutBuf, 1024u);
    RtlZeroMemory(meta, sizeof(meta));
    if (Adapter == NULL || PhysicalPage == 0u || KeGetCurrentIrql() > APC_LEVEL)
        return;

    st = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, PhysicalPage, &allocation, &page_index);
    if (!NT_SUCCESS(st) || allocation == NULL) {
        meta[0] = 0x45524944u; /* 'DIRE' (direct-mapped, not shadow) */
        meta[1] = (uint32_t)Adapter->AllocationShadowLookupCount;
        meta[2] = (uint32_t)(PhysicalPage & 0xffffffffu);
        meta[3] = (uint32_t)(PhysicalPage >> 32);
        RtlCopyMemory(OutBuf, meta, sizeof(meta));
        return;
    }

    PAGXW_ALLOCATION_FALLBACK_RECORD rec =
        AgxwMemoryFallbackAtLocked(allocation, page_index);
    meta[0] = 0x57444853u; /* 'SHDW' */
    if (rec != NULL) {
        uint32_t flags = 0u;
        if (rec->Page.bound != 0u) flags |= (1u << 0);
        if (rec->Page.gpu_dirty != 0u) flags |= (1u << 1);
        if (rec->Page.cpu_authoritative != 0u) flags |= (1u << 2);
        if (allocation->Plan.cpu_visible != 0u) flags |= (1u << 3);
        if (allocation->Plan.cached != 0u) flags |= (1u << 4);
        if (AgxwAllocationOwnsCanonicalBacking(allocation)) flags |= (1u << 5);
        if (AgxwMemorySourceAliasMatches(&rec->Alias, rec->Page.source_pa)) flags |= (1u << 6);
        if (allocation->Plan.primary) flags |= (1u << 7);
        flags |= ((uint32_t)(rec->NonPrimaryWriteRefs & 0xffu) << 8);
        flags |= ((uint32_t)(rec->Page.source_count & 0xffu) << 16);
        meta[1] = flags;
        meta[2] = (uint32_t)(rec->Page.source_pa[0] & 0xffffffffu);
        meta[3] = (uint32_t)(rec->Page.source_pa[0] >> 32);
        meta[4] = (uint32_t)(rec->LastCopyInSyncEpoch & 0xffffffffu);
        meta[5] = (uint32_t)(rec->LastCopyInSyncEpoch >> 32);
        meta[6] = (uint32_t)page_index;
        meta[7] = (uint32_t)allocation->Plan.flags;

        uint32_t sub = (PageOffset >> 12) & 3u;
        uint32_t sub_off = PageOffset & 0xfffu;
        if (sub < rec->Page.source_count && rec->Page.source_pa[sub] != 0u) {
            SIZE_T to_copy = 1024u - sizeof(meta);
            if (sub_off + to_copy > PAGE_SIZE)
                to_copy = PAGE_SIZE - sub_off;
            MM_COPY_ADDRESS src_addr;
            SIZE_T copied = 0u;
            src_addr.PhysicalAddress.QuadPart =
                (LONGLONG)(rec->Page.source_pa[sub] + sub_off);
            (VOID)MmCopyMemory(OutBuf + sizeof(meta), src_addr, to_copy,
                               MM_COPY_MEMORY_PHYSICAL, &copied);
        }
    }
    RtlCopyMemory(OutBuf, meta, sizeof(meta));
}

static NTSTATUS AgxwPrimaryWritesEnsureCapacityLocked(
    PAGXW_ADAPTER Adapter,
    uint32_t VmId,
    uint64_t TargetCapacity,
    AGXW_PRIMARY_WRITE_SET **Set)
{
    AGXW_PRIMARY_WRITE_SET *old_set = *Set;
    AGXW_PRIMARY_WRITE_SET *new_set = NULL;

    if (old_set != NULL && old_set->Count < old_set->Capacity)
        return STATUS_SUCCESS;
    if (TargetCapacity == 0u || TargetCapacity > AGXW_MAX_PRIMARY_REFERENCE_PAGES)
        return STATUS_INVALID_DEVICE_STATE;
    if (old_set != NULL && TargetCapacity <= old_set->Capacity)
        return STATUS_INVALID_DEVICE_STATE;
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    if (old_set == NULL) {
        AGXW_PRIMARY_WRITE_SET *cached =
            (AGXW_PRIMARY_WRITE_SET *)Adapter->G17PrimaryWriteCache;
        if (cached != NULL && cached->Capacity >= (uint32_t)TargetCapacity &&
            cached->Capacity <= (uint32_t)TargetCapacity * 4u + 64u) {
            Adapter->G17PrimaryWriteCache = NULL;
            new_set = cached;
            new_set->Next = NULL;
            new_set->VmId = VmId;
            new_set->Count = 0u;
            new_set->Published = FALSE;
            new_set->Acquired = FALSE;
            new_set->HasPrimaryPages = FALSE;
            new_set->HasStandardPrimaryPages = FALSE;
            new_set->HasNonPrimaryShadowWrites = FALSE;
            new_set->AcquiredUatGeneration = 0u;
            new_set->AcquiredShadowGeneration = 0u;
            new_set->DirectWriteRangeCount = 0u;
        }
    }
#endif
    if (new_set == NULL) {
        new_set = ExAllocatePool2(POOL_FLAG_NON_PAGED,
            FIELD_OFFSET(AGXW_PRIMARY_WRITE_SET, Pages) +
                (SIZE_T)TargetCapacity * sizeof(new_set->Pages[0]), 'wPGA');
        if (new_set == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        if (old_set != NULL) {
            RtlCopyMemory(new_set, old_set,
                FIELD_OFFSET(AGXW_PRIMARY_WRITE_SET, Pages) +
                    (SIZE_T)old_set->Count * sizeof(old_set->Pages[0]));
            ExFreePoolWithTag(old_set, 'wPGA');
        } else {
            new_set->VmId = VmId;
        }
        new_set->Capacity = (uint32_t)TargetCapacity;
    }
    *Set = new_set;
    return STATUS_SUCCESS;
}

NTSTATUS AgxwPrimaryWritesAcquireLocked(PAGXW_ADAPTER Adapter, uint32_t VmId,
    const struct agxw_submit_private *Private, uint32_t Bytes,
    AGXW_PRIMARY_WRITE_SET **Set)
{
    const struct agxw_submit_read_range *ranges;
    uint32_t count = 0, read_count;
    uint64_t capacity = 0;
    uint64_t write_capacity = 0;
    AGXW_PRIMARY_WRITE_SET *set = NULL;
    NTSTATUS status;
    uint32_t fail_site = 0u;
    uint32_t fail_range = 0u;
    uint64_t fail_detail = 0u;
    int walk_result = NTASI_AGX_UAT_ERR_ARGUMENT;
    if (Set == NULL) return STATUS_INVALID_PARAMETER;
    *Set = NULL;
    if (Adapter == NULL || Private == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !agxw_profile_is_unified(AgxwHardwareProfile(Adapter)) ||
        agxw_profile_submit_private_validate(AgxwHardwareProfile(Adapter),
            Private, Bytes) != 0) {
        if (Adapter != NULL)
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                 STATUS_INVALID_PARAMETER, (1u << 24) | (VmId & 0xffu), Bytes);
        return STATUS_INVALID_PARAMETER;
    }
    /* No contract, no primary to own. G17OffscreenV6 (J715's render-only
     * start): a v6 submit got here as a well-formed record (the profile
     * check above); its write vector names what the CPU may observe, not a
     * primary (that start can hold none), so there is nothing to acquire. */
    if (!Adapter->G17PrimaryWriteContract)
        return (Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V6 &&
                !Adapter->G17OffscreenV6)
            ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
    if (Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V6)
        return STATUS_REVISION_MISMATCH;
    ranges = agxw_submit_private_primary_writes(Private, &count);
    read_count = agxw_submit_private_read_range_count(Private);
    count += read_count;
    ranges = agxw_submit_private_read_ranges(Private);
    for (uint32_t i = 0; i < count; i++) {
        uint64_t rpages = ((ranges[i].gpu_va + ranges[i].length - 1u) >> 14) -
                          (ranges[i].gpu_va >> 14) + 1u;
        capacity += rpages;
        if (i >= read_count)
            write_capacity += rpages;
    }
    if (capacity == 0u)
        return STATUS_SUCCESS;
    if (capacity > AGXW_MAX_PRIMARY_REFERENCE_PAGES) {
        AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                             STATUS_INVALID_PARAMETER, (3u << 24) | ((count & 0xffffu) << 8) | (VmId & 0xffu),
                             capacity);
        return STATUS_INVALID_PARAMETER;
    }
    /* Non-primary READ ranges only need CPU->shadow sync here and do not hold
     * submission references. Under AGXW_SOURCE_ALIAS_BATCH_PAGES, direct-only
     * WRITE ranges are tracked compactly in DirectWriteRanges[] and cached in
     * DirectReadRangeCache (Writable=TRUE), avoiding multi-hundred-KiB
     * ExAllocatePool2 and page-by-page UAT walks on conservative compute submits. */
#ifndef AGXW_SOURCE_ALIAS_BATCH_PAGES
    if (write_capacity > 0u) {
        status = AgxwPrimaryWritesEnsureCapacityLocked(
            Adapter, VmId, write_capacity, Set);
        if (!NT_SUCCESS(status)) {
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                 status, (4u << 24) | (VmId & 0xffu), write_capacity);
            return status;
        }
        set = *Set;
    }
#else
    AGXW_UNUSED(write_capacity);
#endif
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    struct ntasi_agx_uat_walk_cache walk_cache;
    PAGXW_DEVICE range_cache_dev = NULL;
    BOOLEAN vm_has_any_shadow_leaves = TRUE;
    BOOLEAN need_direct_wb_clean =
        InterlockedCompareExchange(&Adapter->PagingGroupsDirectWb, 0, 0) != 0
            ? TRUE
            : FALSE;
    uint64_t walk_root_pa = 0u;
    BOOLEAN have_walk_root =
        need_direct_wb_clean &&
        AgxwG17RenderVmRootLocked(Adapter, VmId, &walk_root_pa);
    uint64_t last_l3_base = 0u;
    PAGXW_PAGE_TABLE_SHADOW last_l3_shadow = NULL;
    ULONG direct_wb_count = 0u;
    uint32_t range_cache_epoch = 0u;
    RtlZeroMemory(&walk_cache, sizeof(walk_cache));
    if (count != 0u && VmId > 0u && VmId < AGXW_VM_CONTEXT_COUNT) {
        PAGXW_DEVICE cand_dev = Adapter->UserDevices[VmId];
        if (cand_dev != NULL && cand_dev->Magic == AGXW_DEVICE_MAGIC &&
            cand_dev->Adapter == Adapter && cand_dev->VmId == VmId) {
            PAGXW_PROCESS cand_proc =
                cand_dev->KmdProcess != NULL
                    ? (PAGXW_PROCESS)cand_dev->KmdProcess
                    : NULL;
            if (Adapter->UnattributedShadowUatLeaves == 0u &&
                cand_proc != NULL &&
                cand_proc->Magic == AGXW_PROCESS_MAGIC &&
                cand_proc->Adapter == Adapter &&
                cand_proc->ShadowUatLeafCount == 0u) {
                vm_has_any_shadow_leaves = FALSE;
            }
            uint64_t cur_uat_gen =
                ((Adapter->UatMutationGeneration & 0xffffffffULL) << 32) |
                (AgxwG17RenderVmUatGenLocked(Adapter, VmId) & 0xffffffffULL);
            uint64_t cur_shadow_gen = Adapter->AllocationShadowLookupGeneration;
            if (cand_dev->DirectReadRangeCacheEpoch == 0u ||
                cand_dev->DirectReadRangeCacheUatGen != cur_uat_gen ||
                cand_dev->DirectReadRangeCacheShadowGen != cur_shadow_gen) {
                cand_dev->DirectReadRangeCacheUatGen = cur_uat_gen;
                cand_dev->DirectReadRangeCacheShadowGen = cur_shadow_gen;
                cand_dev->DirectReadRangeCacheEpoch++;
                if (cand_dev->DirectReadRangeCacheEpoch == 0u) {
                    RtlZeroMemory(cand_dev->DirectReadRangeCache,
                                  sizeof(cand_dev->DirectReadRangeCache));
                    cand_dev->DirectReadRangeCacheEpoch = 1u;
                }
            }
            range_cache_dev = cand_dev;
            range_cache_epoch = cand_dev->DirectReadRangeCacheEpoch;
        }
    }
    /* When this VM's UAT has zero mapped shadow or primary/DirectScanout leaves
     * and the adapter has never mapped a direct WB page, read ranges need no
     * CPU->shadow copy-in, no direct WB DC CVAC, and have no primary references. */
    if (!vm_has_any_shadow_leaves && !need_direct_wb_clean && read_count == count)
        return STATUS_SUCCESS;
#endif
    uint64_t shadow_epoch = 0u;
    BOOLEAN owns_shadow_epoch = FALSE;
    PAGXW_ALLOCATION shadow_run_alloc = NULL;
    SIZE_T shadow_run_start = 0u;
    SIZE_T shadow_run_count = 0u;
    uint32_t shadow_run_range = 0u;
    uint64_t shadow_run_va = 0u;
    PAGXW_ALLOCATION prev_alloc = NULL;
    SIZE_T prev_page_index = 0u;
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    uint32_t first_range =
        (!vm_has_any_shadow_leaves && !need_direct_wb_clean) ? read_count : 0u;
    if (vm_has_any_shadow_leaves && count != 0u &&
        Adapter->AllocationShadowActiveCopyEpoch == 0u) {
#else
    uint32_t first_range = 0u;
    if (count != 0u && Adapter->AllocationShadowActiveCopyEpoch == 0u) {
#endif
        status = AgxwBeginAllocationShadowCopyEpochLocked(Adapter, &shadow_epoch);
        if (!NT_SUCCESS(status)) {
            fail_site = 11u; fail_range = 0u;
            fail_detail = Adapter->AllocationShadowActiveCopyEpoch;
            goto Fail;
        }
        owns_shadow_epoch = TRUE;
    }
    for (uint32_t i = first_range; i < count; i++) {
        uint64_t start_va = ranges[i].gpu_va & ~UINT64_C(0x3fff);
        uint64_t end = ranges[i].gpu_va + ranges[i].length;
        uint64_t end_va = (end + UINT64_C(0x3fff)) & ~UINT64_C(0x3fff);
        BOOLEAN range_hit_shadow = FALSE;
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
        BOOLEAN range_hit_direct_wb = FALSE;
        uint64_t direct_run_start = 0u;
        uint64_t direct_run_end = 0u;
#endif
        if (i < read_count) {
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
            if (Adapter->AllocationShadowLookupCount == 0u && !need_direct_wb_clean)
                continue;
#else
            if (Adapter->AllocationShadowLookupCount == 0u)
                continue;
#endif
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
            if (range_cache_dev != NULL &&
                agxw_direct_range_cache_lookup(
                    range_cache_dev->DirectReadRangeCache, range_cache_epoch,
                    start_va, end_va, 0) != 0) {
                prev_alloc = NULL;
                if (shadow_run_alloc != NULL) {
                    status = AgxwSyncAllocationShadowRunForGpuLocked(
                        Adapter, shadow_run_alloc, shadow_run_start,
                        shadow_run_count);
                    shadow_run_alloc = NULL;
                    shadow_run_count = 0u;
                    if (!NT_SUCCESS(status)) {
                        fail_site = 8u; fail_range = shadow_run_range;
                        fail_detail = shadow_run_va; goto Fail;
                    }
                }
                continue;
            }
#endif
        }
        if (i >= read_count && shadow_run_alloc != NULL) {
            status = AgxwSyncAllocationShadowRunForGpuLocked(
                Adapter, shadow_run_alloc, shadow_run_start, shadow_run_count);
            shadow_run_alloc = NULL;
            shadow_run_count = 0u;
            if (!NT_SUCCESS(status)) {
                fail_site = 8u; fail_range = shadow_run_range;
                fail_detail = shadow_run_va; goto Fail;
            }
        }
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
        if (i >= read_count && range_cache_dev != NULL &&
            (set == NULL || set->DirectWriteRangeCount < 20u) &&
            agxw_direct_range_cache_lookup(
                range_cache_dev->DirectReadRangeCache, range_cache_epoch,
                start_va, end_va, 1) != 0) {
            prev_alloc = NULL;
            if (set == NULL) {
                status = AgxwPrimaryWritesEnsureCapacityLocked(
                    Adapter, VmId, 1u, Set);
                if (!NT_SUCCESS(status)) {
                    fail_site = 6u; fail_range = i; fail_detail = start_va;
                    goto Fail;
                }
                set = *Set;
            }
            set->DirectWriteRanges[set->DirectWriteRangeCount].StartVa = start_va;
            set->DirectWriteRanges[set->DirectWriteRangeCount].EndVa = end_va;
            set->DirectWriteRangeCount++;
            continue;
        }
#endif
        for (uint64_t va = ranges[i].gpu_va & ~UINT64_C(0x3fff);
             va < end; va += NTASI_AGX_UAT_PAGE_SIZE) {
            uint64_t physical;
            uint64_t page_base;
            PAGXW_ALLOCATION allocation = NULL;
            PAGXW_ALLOCATION_FALLBACK_RECORD record = NULL;
            SIZE_T page_index = 0u;
            status = AgxwMemoryPagingVirtualWalkLocked(Adapter, VmId, va,
                i < read_count ? NTASI_AGX_UAT_PERM_R : NTASI_AGX_UAT_PERM_W,
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
                &walk_cache,
#else
                NULL,
#endif
                &physical, &walk_result);
            if (!NT_SUCCESS(status)) {
                /* Conservative read/primary-write ranges (e.g. a borrowed DXGI
                 * swapchain backbuffer unmapped concurrently by ResizeBuffers /
                 * DestroyResource, or a freed upload heap whose VA was reused
                 * for a GPU write-only allocation on another queue before this
                 * submit reached VidSch) can name a VA whose UAT leaf is
                 * unmapped or (for read ranges) GPU write-only without read
                 * permission. Neither can carry GPU-readable CPU-authoritative
                 * shadow data (hardware MMU faults any GPU read), matching
                 * AgxwSyncExplicitSubmitReadRangesForGpuLocked. Primary-write
                 * ranges still fail closed on permission errors. */
                if ((status == STATUS_INVALID_ADDRESS &&
                     walk_result == NTASI_AGX_UAT_ERR_UNMAPPED) ||
                    (i < read_count && status == STATUS_ACCESS_DENIED &&
                     walk_result == NTASI_AGX_UAT_OK)) {
                    prev_alloc = NULL;
                    if (shadow_run_alloc != NULL) {
                        status = AgxwSyncAllocationShadowRunForGpuLocked(
                            Adapter, shadow_run_alloc, shadow_run_start,
                            shadow_run_count);
                        shadow_run_alloc = NULL;
                        shadow_run_count = 0u;
                        if (!NT_SUCCESS(status)) {
                            fail_site = 8u; fail_range = shadow_run_range;
                            fail_detail = shadow_run_va; goto Fail;
                        }
                    }
                    continue;
                }
                fail_site = 5u; fail_range = i; fail_detail = va; goto Fail;
            }
            page_base = physical &
                        ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
            if (Adapter->AllocationShadowLookupCount == 0u) {
                status = STATUS_NOT_FOUND;
            } else if (prev_alloc != NULL &&
                       prev_page_index + 1u < prev_alloc->ShadowPageCount &&
                       prev_alloc->FallbackRecords != NULL) {
                PAGXW_ALLOCATION_FALLBACK_RECORD cand =
                    &prev_alloc->FallbackRecords[prev_page_index + 1u];
                if (cand->State == 2u && cand->Allocation == prev_alloc &&
                    cand->PageIndex == prev_page_index + 1u &&
                    cand->Lookup.Allocation == prev_alloc &&
                    cand->Lookup.PageIndex == prev_page_index + 1u &&
                    cand->Lookup.PhysicalAddress == page_base &&
                    cand->Backing.PhysicalPages != NULL &&
                    cand->Backing.PhysicalPages[0] == page_base) {
                    allocation = prev_alloc;
                    page_index = prev_page_index + 1u;
                    record = cand;
                    status = STATUS_SUCCESS;
                } else {
                    status = AgxwFindAllocationShadowPhysicalLocked(
                        Adapter, physical, &allocation, &page_index);
                }
            } else {
                status = AgxwFindAllocationShadowPhysicalLocked(
                    Adapter, physical, &allocation, &page_index);
            }
            if (status == STATUS_NOT_FOUND) {
                prev_alloc = NULL;
                if (shadow_run_alloc != NULL) {
                    status = AgxwSyncAllocationShadowRunForGpuLocked(
                        Adapter, shadow_run_alloc, shadow_run_start,
                        shadow_run_count);
                    shadow_run_alloc = NULL;
                    shadow_run_count = 0u;
                    if (!NT_SUCCESS(status)) {
                        fail_site = 8u; fail_range = shadow_run_range;
                        fail_detail = shadow_run_va; goto Fail;
                    }
                }
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
                if (have_walk_root) {
                    const struct ntasi_agx_uat_params *uat =
                        &AgxwHardwareProfile(Adapter)->uat;
                    uint64_t window = va >> NTASI_AGX_UAT_L2_BIT;
                    uint32_t wslot =
                        (uint32_t)(window ^
                                   (walk_root_pa >> NTASI_AGX_UAT_PAGE_BITS) ^
                                   (uint64_t)VmId) &
                        (NTASI_AGX_UAT_WALK_CACHE_ENTRY_COUNT - 1u);
                    const struct ntasi_agx_uat_walk_cache_entry *wentry =
                        &walk_cache.entries[wslot];

                    if (wentry->valid && wentry->ttbat_base == walk_root_pa &&
                        wentry->vm_ctx == VmId && wentry->sel == 0x524f4f54u &&
                        wentry->window == window && wentry->l3_base != 0u) {
                        if (wentry->l3_base != last_l3_base) {
                            last_l3_base = wentry->l3_base;
                            last_l3_shadow =
                                AgxwFindPageTableShadowByHardwareCpuLocked(
                                    Adapter, last_l3_base);
                        }
                        if (last_l3_shadow != NULL &&
                            last_l3_shadow->DirectWb.count != 0u) {
                            unsigned idx3 = ntasi_agx_uat_index(uat, va, 3u);
                            if (idx3 != ~0u &&
                                AgxwDirectWbMarkTestLocked(last_l3_shadow,
                                                           idx3)) {
                                /* Never let DirectReadRangeCache cache & skip
                                 * a read or write range touching direct WB leaves. */
                                range_hit_direct_wb = TRUE;
                                if (i < read_count) {
                                    if (Adapter->DirectWbCleanPas != NULL &&
                                        Adapter->DirectWbCleanCapacity != 0u) {
                                        if (direct_wb_count >=
                                            Adapter->DirectWbCleanCapacity) {
                                            status = AgxwFlushDirectWbCleanBatchLocked(
                                                Adapter, Adapter->DirectWbCleanPas,
                                                direct_wb_count);
                                            direct_wb_count = 0u;
                                            if (!NT_SUCCESS(status)) {
                                                fail_site = 13u; fail_range = i;
                                                fail_detail = va; goto Fail;
                                            }
                                        }
                                        Adapter->DirectWbCleanPas[direct_wb_count++] =
                                            page_base;
                                    } else {
                                        status = AgxwFlushDirectPhysicalForDeviceLocked(
                                            Adapter, page_base, FALSE);
                                        if (!NT_SUCCESS(status)) {
                                            fail_site = 13u; fail_range = i;
                                            fail_detail = va; goto Fail;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
#endif
                if (i >= read_count) {
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
                    if (direct_run_end > direct_run_start && direct_run_end == va) {
                        direct_run_end = va + NTASI_AGX_UAT_PAGE_SIZE;
                        continue;
                    }
                    if (direct_run_end > direct_run_start &&
                        (set == NULL || set->DirectWriteRangeCount < 20u)) {
                        if (set == NULL) {
                            status = AgxwPrimaryWritesEnsureCapacityLocked(
                                Adapter, VmId, 1u, Set);
                            if (!NT_SUCCESS(status)) {
                                fail_site = 6u; fail_range = i; fail_detail = direct_run_start;
                                goto Fail;
                            }
                            set = *Set;
                        }
                        set->DirectWriteRanges[set->DirectWriteRangeCount].StartVa = direct_run_start;
                        set->DirectWriteRanges[set->DirectWriteRangeCount].EndVa = direct_run_end;
                        set->DirectWriteRangeCount++;
                        direct_run_start = 0u;
                        direct_run_end = 0u;
                    }
                    if (set == NULL || set->DirectWriteRangeCount < 20u) {
                        direct_run_start = va;
                        direct_run_end = va + NTASI_AGX_UAT_PAGE_SIZE;
                        continue;
                    }
#endif
                    status = AgxwPrimaryWritesEnsureCapacityLocked(
                        Adapter, VmId, capacity, Set);
                    if (!NT_SUCCESS(status)) {
                        fail_site = 6u; fail_range = i; fail_detail = va;
                        goto Fail;
                    }
                    set = *Set;
                    set->Pages[set->Count].VirtualAddress = va;
                    set->Pages[set->Count].PhysicalAddress = physical;
                    set->Pages[set->Count].Write = TRUE;
                    set->Pages[set->Count].NonPrimaryShadowWrite = FALSE;
                    RtlZeroMemory(&set->Pages[set->Count].Reference,
                                  sizeof(set->Pages[set->Count].Reference));
                    set->Count++;
                }
                continue; /* ordinary direct leaf */
            }
            if (!NT_SUCCESS(status)) {
                fail_site = 7u; fail_range = i; fail_detail = physical; goto Fail;
            }
            range_hit_shadow = TRUE;
            prev_alloc = allocation;
            prev_page_index = page_index;
            if (!allocation->Plan.primary && !allocation->DirectScanout) {
                BOOLEAN needs_source_sync =
                    AgxwAllocationShadowNeedsSourceCoherency(allocation);
                if (i < read_count && needs_source_sync) {
                    if (shadow_run_alloc == allocation &&
                        shadow_run_start + shadow_run_count == page_index) {
                        shadow_run_count++;
                    } else {
                        if (shadow_run_alloc != NULL) {
                            status = AgxwSyncAllocationShadowRunForGpuLocked(
                                Adapter, shadow_run_alloc, shadow_run_start,
                                shadow_run_count);
                            shadow_run_alloc = NULL;
                            shadow_run_count = 0u;
                            if (!NT_SUCCESS(status)) {
                                fail_site = 8u; fail_range = shadow_run_range;
                                fail_detail = shadow_run_va; goto Fail;
                            }
                        }
                        shadow_run_alloc = allocation;
                        shadow_run_start = page_index;
                        shadow_run_count = 1u;
                        shadow_run_range = i;
                        shadow_run_va = va;
                    }
                } else {
                    if (shadow_run_alloc != NULL) {
                        status = AgxwSyncAllocationShadowRunForGpuLocked(
                            Adapter, shadow_run_alloc, shadow_run_start,
                            shadow_run_count);
                        shadow_run_alloc = NULL;
                        shadow_run_count = 0u;
                        if (!NT_SUCCESS(status)) {
                            fail_site = 8u; fail_range = shadow_run_range;
                            fail_detail = shadow_run_va; goto Fail;
                        }
                    }
                    if (i >= read_count) {
                        status = AgxwPrimaryWritesEnsureCapacityLocked(
                            Adapter, VmId, capacity, Set);
                        if (!NT_SUCCESS(status)) {
                            fail_site = 6u; fail_range = i; fail_detail = va;
                            goto Fail;
                        }
                        set = *Set;
                        set->Pages[set->Count].VirtualAddress = va;
                        set->Pages[set->Count].PhysicalAddress = physical;
                        set->Pages[set->Count].Write = TRUE;
                        set->Pages[set->Count].NonPrimaryShadowWrite = FALSE;
                        RtlZeroMemory(&set->Pages[set->Count].Reference,
                                      sizeof(set->Pages[set->Count].Reference));
                        set->Count++;
                        if (needs_source_sync) {
                            if (record == NULL)
                                record = AgxwMemoryFallbackAtLocked(allocation, page_index);
                            if (record != NULL && record->Page.bound != 0u &&
                                record->Page.cpu_authoritative == 0u) {
                                if (record->Page.gpu_dirty == 0u &&
                                    !(allocation->Plan.shareable != 0u &&
                                      AgxwShadowSlabHasActiveGpuWriteLocked(Adapter, page_base))) {
                                    status = AgxwSyncAllocationShadowRunForGpuLocked(
                                        Adapter, allocation, page_index, 1u);
                                    if (!NT_SUCCESS(status)) {
                                        fail_site = 8u; fail_range = i; fail_detail = va;
                                        goto Fail;
                                    }
                                }
                                status = AgxwReferenceAllocationShadowRecordForSubmissionLocked(
                                    Adapter, allocation, page_index, page_base, record,
                                    &set->Pages[set->Count - 1u].Reference);
                                if (!NT_SUCCESS(status)) {
                                    fail_site = 9u; fail_range = i; fail_detail = va;
                                    goto Fail;
                                }
                                if (record->NonPrimaryWriteRefs == 0u &&
                                    record->Page.gpu_dirty == 0u) {
                                    if (ntasi_agx_bo_shadow_mark_gpu_dirty(&record->Page) !=
                                        NTASI_AGX_BO_BACKING_OK) {
                                        AgxwDereferenceAllocationShadowForSubmissionLocked(
                                            Adapter, &set->Pages[set->Count - 1u].Reference);
                                        fail_site = 8u; fail_range = i; fail_detail = va;
                                        status = STATUS_INVALID_DEVICE_STATE;
                                        goto Fail;
                                    }
                                    (VOID)InterlockedIncrement(&Adapter->AllocationShadowDirtyPages);
                                }
                                record->NonPrimaryWriteRefs++;
                                set->Pages[set->Count - 1u].NonPrimaryShadowWrite = TRUE;
                                set->HasNonPrimaryShadowWrites = TRUE;
                            }
                        }
                    }
                }
                continue;
            }
            if (shadow_run_alloc != NULL) {
                status = AgxwSyncAllocationShadowRunForGpuLocked(
                    Adapter, shadow_run_alloc, shadow_run_start,
                    shadow_run_count);
                shadow_run_alloc = NULL;
                shadow_run_count = 0u;
                if (!NT_SUCCESS(status)) {
                    fail_site = 8u; fail_range = shadow_run_range;
                    fail_detail = shadow_run_va; goto Fail;
                }
            }
            if (record == NULL)
                record = AgxwMemoryFallbackAtLocked(allocation, page_index);
            if (!AgxwPrimaryWriteAllocationValid(allocation) || record == NULL) {
                fail_site = 8u; fail_range = i;
                fail_detail = ((ULONGLONG)allocation->Plan.flags << 32) |
                              ((ULONGLONG)(allocation->Plan.native_local ? 1u : 0u) << 16) |
                              ((ULONGLONG)(allocation->ContentDonor != NULL ? 1u : 0u) << 17) |
                              ((ULONGLONG)(allocation->PrimaryCpuWriteActive ? 1u : 0u) << 18) |
                              ((ULONGLONG)(allocation->PrimaryCpuWriteFailed ? 1u : 0u) << 19) |
                              ((ULONGLONG)(record == NULL ? 1u : 0u) << 20) |
                              (page_index & 0xffffu);
                status = STATUS_DEVICE_BUSY; goto Fail;
            }
            status = AgxwPrimaryWritesEnsureCapacityLocked(
                Adapter, VmId, capacity, Set);
            if (!NT_SUCCESS(status)) {
                fail_site = 6u; fail_range = i; fail_detail = va;
                goto Fail;
            }
            set = *Set;
            set->Pages[set->Count].VirtualAddress = va;
            set->Pages[set->Count].PhysicalAddress = physical;
            set->Pages[set->Count].Write = i >= read_count;
            set->Pages[set->Count].NonPrimaryShadowWrite = FALSE;
            RtlZeroMemory(&set->Pages[set->Count].Reference,
                          sizeof(set->Pages[set->Count].Reference));
            set->Count++;
            /* 0.44.0.0 Pillar 3: Direct-scanout primaries stay cached in
             * DisplayScanoutSurfaces[] (DisplayReferenceCount > 0) across
             * flips so swapchain rotation never pays DART map/unmap churn.
             * Both UAT and DISP0 SID0 DART reference the same immutable
             * MmNonCached G17PrimaryPool pages (pinned by SubmissionReference-
             * Count and DisplayReferenceCount), and AgxwDisplayFlipWorker
             * orders GPU completion before PresentScanout via PrimaryWrite-
             * ReferenceCount. Do not reject cached or conservative-write-set
             * GPU submits with STATUS_DEVICE_BUSY (matching J414s G14). */
            status = AgxwReferenceAllocationShadowRecordForSubmissionLocked(
                Adapter, allocation, page_index, page_base, record,
                &set->Pages[set->Count - 1u].Reference);
            if (!NT_SUCCESS(status)) {
                fail_site = 9u; fail_range = i; fail_detail = va; goto Fail;
            }
            set->HasPrimaryPages = TRUE;
            if (AgxwStandardPrimary(allocation))
                set->HasStandardPrimaryPages = TRUE;
            if (i >= read_count &&
                InterlockedIncrement(&allocation->PrimaryWriteReferenceCount) <= 0) {
                (VOID)InterlockedDecrement(&allocation->PrimaryWriteReferenceCount);
                set->Pages[set->Count - 1u].Write = FALSE;
                fail_site = 10u; fail_range = i; fail_detail = va;
                status = STATUS_INTEGER_OVERFLOW; goto Fail;
            }
        }
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
        if (i >= read_count && direct_run_end > direct_run_start) {
            if (set == NULL) {
                status = AgxwPrimaryWritesEnsureCapacityLocked(
                    Adapter, VmId, 1u, Set);
                if (!NT_SUCCESS(status)) {
                    fail_site = 6u; fail_range = i; fail_detail = direct_run_start;
                    goto Fail;
                }
                set = *Set;
            }
            if (set->DirectWriteRangeCount < 20u) {
                set->DirectWriteRanges[set->DirectWriteRangeCount].StartVa = direct_run_start;
                set->DirectWriteRanges[set->DirectWriteRangeCount].EndVa = direct_run_end;
                set->DirectWriteRangeCount++;
            } else {
                for (uint64_t dva = direct_run_start; dva < direct_run_end;
                     dva += NTASI_AGX_UAT_PAGE_SIZE) {
                    uint64_t dphys = 0u;
                    if (!NT_SUCCESS(AgxwMemoryPagingVirtualWalkLocked(
                            Adapter, VmId, dva, NTASI_AGX_UAT_PERM_W,
                            &walk_cache, &dphys, NULL)))
                        continue;
                    status = AgxwPrimaryWritesEnsureCapacityLocked(
                        Adapter, VmId, capacity, Set);
                    if (!NT_SUCCESS(status)) {
                        fail_site = 6u; fail_range = i; fail_detail = dva;
                        goto Fail;
                    }
                    set = *Set;
                    set->Pages[set->Count].VirtualAddress = dva;
                    set->Pages[set->Count].PhysicalAddress = dphys;
                    set->Pages[set->Count].Write = TRUE;
                    set->Pages[set->Count].NonPrimaryShadowWrite = FALSE;
                    RtlZeroMemory(&set->Pages[set->Count].Reference,
                                  sizeof(set->Pages[set->Count].Reference));
                    set->Count++;
                }
            }
        }
        if (range_cache_dev != NULL) {
            agxw_direct_range_cache_maybe_insert(
                range_cache_dev->DirectReadRangeCache,
                &range_cache_dev->DirectReadRangeCacheVictim,
                range_cache_epoch,
                start_va,
                end_va,
                (i >= read_count) ? 1 : 0,
                range_hit_shadow ? 1 : 0,
                range_hit_direct_wb ? 1 : 0);
        }
#endif
    }
    if (shadow_run_alloc != NULL) {
        status = AgxwSyncAllocationShadowRunForGpuLocked(
            Adapter, shadow_run_alloc, shadow_run_start, shadow_run_count);
        shadow_run_alloc = NULL;
        shadow_run_count = 0u;
        if (!NT_SUCCESS(status)) {
            fail_site = 8u; fail_range = shadow_run_range;
            fail_detail = shadow_run_va; goto Fail;
        }
    }
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    if (direct_wb_count != 0u) {
        status = AgxwFlushDirectWbCleanBatchLocked(
            Adapter, Adapter->DirectWbCleanPas, direct_wb_count);
        direct_wb_count = 0u;
        if (!NT_SUCCESS(status)) {
            fail_site = 13u; fail_range = count; fail_detail = 0u;
            goto Fail;
        }
    }
#endif
    if (owns_shadow_epoch && shadow_epoch != 0u) {
        NTSTATUS epoch_status = AgxwEndAllocationShadowCopyEpochLocked(
            Adapter, shadow_epoch);
        shadow_epoch = 0u;
        owns_shadow_epoch = FALSE;
        if (!NT_SUCCESS(epoch_status)) {
            fail_site = 12u; fail_range = 0u; fail_detail = 0u;
            status = epoch_status; goto Fail;
        }
    }
    if (set != NULL) {
        if (set->Count == 0u && set->DirectWriteRangeCount == 0u) {
            set->Acquired = TRUE;
            AgxwPrimaryWritesCancelLocked(Adapter, Set);
            return STATUS_SUCCESS;
        }
        set->Acquired = TRUE;
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
        set->AcquiredUatGeneration =
            ((Adapter->UatMutationGeneration & 0xffffffffULL) << 32) |
            (AgxwG17RenderVmUatGenLocked(Adapter, VmId) & 0xffffffffULL);
        set->AcquiredShadowGeneration = Adapter->AllocationShadowLookupGeneration;
#endif
    }
    return STATUS_SUCCESS;
Fail:
    AgxwDiscardShadowCopyInQueueLocked(Adapter);
    if (owns_shadow_epoch && shadow_epoch != 0u) {
        (VOID)AgxwEndAllocationShadowCopyEpochLocked(Adapter, shadow_epoch);
        shadow_epoch = 0u;
        owns_shadow_epoch = FALSE;
    }
    if (fail_site != 0u) {
        AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                             status,
                             (fail_site << 24) |
                                 ((fail_range < read_count ? 0u : 1u) << 23) |
                                 ((fail_range & 0x7fffu) << 8) | (VmId & 0xffu),
                             fail_detail);
        if (fail_site == 5u && fail_range < count) {
            LARGE_INTEGER failure_time;
            KeQuerySystemTime(&failure_time);
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                 (LONG)ranges[fail_range].length,
                                 (0x55u << 24) | ((read_count & 0xffu) << 16) |
                                     ((count & 0xffu) << 8) | (VmId & 0xffu),
                                 ranges[fail_range].gpu_va);
            /* The UMD timestamps resource destruction in guest UTC. Keep the
             * walker's precise result and matching FILETIME on the same event. */
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                 (LONG)walk_result, (0x56u << 24) | (VmId & 0xffu),
                                 (ULONGLONG)failure_time.QuadPart);
            AgxwG17TraceLeafHistory(Adapter, VmId, fail_detail, FALSE);
            if (set != NULL && set->Count)
                AgxwG17TraceLeafHistory(Adapter, VmId, set->Pages[set->Count - 1u].VirtualAddress, TRUE);
        }
    }
    AgxwPrimaryWritesCancelLocked(Adapter, Set);
    return status;
}

NTSTATUS AgxwPrimaryWritesValidateLocked(PAGXW_ADAPTER Adapter,
    AGXW_PRIMARY_WRITE_SET *Set, BOOLEAN CheckMapping)
{
    BOOLEAN walk_mappings = CheckMapping;
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    struct ntasi_agx_uat_walk_cache walk_cache;
    RtlZeroMemory(&walk_cache, sizeof(walk_cache));
#endif
    if (Set == NULL) return STATUS_SUCCESS; /* unchanged old contract */
    if (!Adapter->G17PrimaryWriteContract || Set->Count > Set->Capacity ||
        Set->Capacity > AGXW_MAX_PRIMARY_REFERENCE_PAGES)
        return STATUS_INVALID_DEVICE_STATE;
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    /* Wave 3: if neither any UAT page table / aperture mapping nor any shadow
     * lookup entry mutated since AgxwPrimaryWritesAcquireLocked, every recorded
     * VA -> PA + permission and non-primary classification is provably intact;
     * skip the redundant full UAT re-walk while still validating primary refs
     * and copying standard primaries. */
    if (CheckMapping && Set->Acquired && Set->AcquiredUatGeneration != 0u &&
        Set->AcquiredUatGeneration ==
            (((Adapter->UatMutationGeneration & 0xffffffffULL) << 32) |
             (AgxwG17RenderVmUatGenLocked(Adapter, Set->VmId) & 0xffffffffULL)) &&
        Set->AcquiredShadowGeneration == Adapter->AllocationShadowLookupGeneration) {
        walk_mappings = FALSE;
    }
#endif
    if (!walk_mappings && Set->Acquired && !Set->HasPrimaryPages && !Set->HasNonPrimaryShadowWrites)
        return STATUS_SUCCESS;
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
    if (walk_mappings && Set->DirectWriteRangeCount > 0u) {
        for (uint32_t ri = 0u; ri < Set->DirectWriteRangeCount; ri++) {
            uint64_t r_start = Set->DirectWriteRanges[ri].StartVa;
            uint64_t r_end = Set->DirectWriteRanges[ri].EndVa;
            for (uint64_t va = r_start; va < r_end; va += NTASI_AGX_UAT_PAGE_SIZE) {
                uint64_t physical = 0u;
                enum ntasi_agx_uat_status wr = NTASI_AGX_UAT_OK;
                NTSTATUS st = AgxwMemoryPagingVirtualWalkLocked(Adapter, Set->VmId, va,
                    NTASI_AGX_UAT_PERM_W, &walk_cache, &physical, &wr);
                if (!NT_SUCCESS(st)) {
                    if (st == STATUS_INVALID_ADDRESS && wr == NTASI_AGX_UAT_ERR_UNMAPPED)
                        continue;
                    AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                         st, (0x11u << 24) | ((ri & 0xffffu) << 8) | (Set->VmId & 0xffu),
                                         va);
                    return st;
                }
                if (Adapter->AllocationShadowLookupCount != 0u) {
                    PAGXW_ALLOCATION allocation = NULL;
                    SIZE_T page_index = 0u;
                    st = AgxwFindAllocationShadowPhysicalLocked(Adapter, physical,
                        &allocation, &page_index);
                    if (st != STATUS_NOT_FOUND && !NT_SUCCESS(st)) {
                        AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                             st, (0x13u << 24) | ((ri & 0xffffu) << 8) | (Set->VmId & 0xffu),
                                             physical);
                        return st;
                    }
                    if (NT_SUCCESS(st) &&
                        (allocation->Plan.primary || allocation->DirectScanout)) {
                        AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                             STATUS_RETRY, (0x14u << 24) | ((ri & 0xffffu) << 8) | (Set->VmId & 0xffu),
                                             va);
                        return STATUS_RETRY;
                    }
                }
            }
        }
    }
#endif
    for (uint32_t i = 0; i < Set->Count; i++) {
        AGXW_SUBMISSION_SHADOW_REFERENCE *ref = &Set->Pages[i].Reference;
        PAGXW_ALLOCATION_FALLBACK_RECORD record;
        uint64_t physical;
        NTSTATUS status;
        if (walk_mappings) {
            status = AgxwMemoryPagingVirtualWalkLocked(Adapter, Set->VmId,
                Set->Pages[i].VirtualAddress,
                Set->Pages[i].Write ? NTASI_AGX_UAT_PERM_W : NTASI_AGX_UAT_PERM_R,
#ifdef AGXW_SOURCE_ALIAS_BATCH_PAGES
                &walk_cache,
#else
                NULL,
#endif
                &physical, NULL);
            if (!NT_SUCCESS(status)) {
                AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                     status, (0x11u << 24) | ((i & 0xffffu) << 8) | (Set->VmId & 0xffu),
                                     Set->Pages[i].VirtualAddress);
                return status;
            }
            if (physical != Set->Pages[i].PhysicalAddress) {
                AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                     STATUS_RETRY, (0x12u << 24) | ((i & 0xffffu) << 8) | (Set->VmId & 0xffu),
                                     Set->Pages[i].VirtualAddress);
                return STATUS_RETRY;
            }
        }
        if (ref->Allocation == NULL) {
            if (walk_mappings) {
                PAGXW_ALLOCATION allocation;
                SIZE_T page_index;
                status = AgxwFindAllocationShadowPhysicalLocked(Adapter,
                    Set->Pages[i].PhysicalAddress, &allocation, &page_index);
                if (status != STATUS_NOT_FOUND && !NT_SUCCESS(status)) {
                    AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                         status, (0x13u << 24) | ((i & 0xffffu) << 8) | (Set->VmId & 0xffu),
                                         Set->Pages[i].PhysicalAddress);
                    return status;
                }
                if (NT_SUCCESS(status) &&
                    (allocation->Plan.primary || allocation->DirectScanout)) {
                    AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                         STATUS_RETRY, (0x14u << 24) | ((i & 0xffffu) << 8) | (Set->VmId & 0xffu),
                                         Set->Pages[i].VirtualAddress);
                    return STATUS_RETRY; /* cannot acquire an unheld primary later */
                }
            }
            continue;
        }
        status = AgxwValidateAllocationShadowReferenceForSubmissionLocked(Adapter, ref);
        if (!NT_SUCCESS(status)) {
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                 status, (0x16u << 24) | ((i & 0xffffu) << 8) | (Set->VmId & 0xffu),
                                 Set->Pages[i].VirtualAddress);
            return status;
        }
        record = AgxwMemoryFallbackAtLocked(ref->Allocation, ref->PageIndex);
        if (Set->Pages[i].NonPrimaryShadowWrite) {
            if (record == NULL || record->NonPrimaryWriteRefs == 0u) {
                AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                     STATUS_DEVICE_BUSY, (0x17u << 24) | ((i & 0xffffu) << 8) | (Set->VmId & 0xffu),
                                     Set->Pages[i].VirtualAddress);
                return STATUS_DEVICE_BUSY;
            }
            continue;
        }
        if (!AgxwPrimaryWriteAllocationValid(ref->Allocation) || record == NULL ||
            (Set->Pages[i].Write &&
             InterlockedCompareExchange(&ref->Allocation->PrimaryWriteReferenceCount, 0, 0) <= 0)) {
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                 STATUS_DEVICE_BUSY, (0x17u << 24) | ((i & 0xffffu) << 8) | (Set->VmId & 0xffu),
                                 Set->Pages[i].VirtualAddress);
            return STATUS_DEVICE_BUSY;
        }
        /* 0.44.0.0 Pillar 3: cached DART mappings (DisplayReferenceCount > 0)
         * coexist with GPU writes to immutable G17PrimaryPool direct-scanout
         * pages; flip ordering is enforced by PrimaryWriteReferenceCount. */
    }
    if (CheckMapping && !Set->Published && (!Set->Acquired || Set->HasStandardPrimaryPages)) {
        /* Validate every unique standard source once before any copy, then
         * copy each unique allocation once.  Deduplicating before ReadyLocked
         * avoids repeating the full-surface shadow walk once per page (which
         * was O(pages^2) = 3,120 x 1,040 checks for three 2560x1664 primaries
         * and held DeviceLock past TDR). */
        PAGXW_ALLOCATION unique[32];
        uint32_t unique_count = 0u;
        BOOLEAN overflow = FALSE;

        for (uint32_t i = 0; i < Set->Count; i++) {
            PAGXW_ALLOCATION a = Set->Pages[i].Reference.Allocation;
            BOOLEAN seen = FALSE;
            if (!AgxwStandardPrimary(a)) continue;
            for (uint32_t u = 0; u < unique_count; u++) {
                if (unique[u] == a) {
                    seen = TRUE;
                    break;
                }
            }
            if (seen) continue;
            if (unique_count < 32u) {
                unique[unique_count++] = a;
            } else {
                overflow = TRUE;
                for (uint32_t j = 0; j < i; j++) {
                    if (Set->Pages[j].Reference.Allocation == a) {
                        seen = TRUE;
                        break;
                    }
                }
                if (seen) continue;
            }
            {
                NTSTATUS status = AgxwStandardNativeReadyLocked(Adapter, a);
                if (!NT_SUCCESS(status)) return status;
            }
        }
        for (uint32_t u = 0; u < unique_count; u++) {
            NTSTATUS status = AgxwStandardNativeCopyLocked(Adapter, unique[u], FALSE);
            if (!NT_SUCCESS(status)) {
                AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                                     status, (0x18u << 24) | ((u & 0xffffu) << 8) | (Set->VmId & 0xffu),
                                     (ULONGLONG)unique[u]->ShadowPageCount);
                return status;
            }
        }
        if (overflow) {
            for (uint32_t i = 0; i < Set->Count; i++) {
                PAGXW_ALLOCATION a = Set->Pages[i].Reference.Allocation;
                BOOLEAN seen = FALSE;
                if (!AgxwStandardPrimary(a)) continue;
                for (uint32_t u = 0; u < unique_count; u++)
                    if (unique[u] == a) { seen = TRUE; break; }
                if (seen) continue;
                for (uint32_t j = 0; j < i; j++)
                    if (Set->Pages[j].Reference.Allocation == a) { seen = TRUE; break; }
                if (!seen) {
                    NTSTATUS status = AgxwStandardNativeCopyLocked(Adapter, a, FALSE);
                    if (!NT_SUCCESS(status)) return status;
                }
            }
        }
    }
    return STATUS_SUCCESS;
}

BOOLEAN AgxwPrimaryWritesHasStandardPrimary(const AGXW_PRIMARY_WRITE_SET *Set)
{
    return Set != NULL && (!Set->Acquired || Set->HasStandardPrimaryPages);
}

BOOLEAN AgxwPrimaryWritesIsPublished(const AGXW_PRIMARY_WRITE_SET *Set)
{
    return Set != NULL && Set->Published;
}

BOOLEAN AgxwPrimaryWritesPublished(const AGXW_PRIMARY_WRITE_SET *Set)
{
    return Set != NULL && Set->Published ? TRUE : FALSE;
}

VOID AgxwPrimaryWritesPublishedLocked(AGXW_PRIMARY_WRITE_SET *Set)
{
    if (Set != NULL) {
        Set->Published = TRUE;
        if (!Set->Acquired || Set->HasStandardPrimaryPages) {
            for (uint32_t i = 0; i < Set->Count; i++) {
                PAGXW_ALLOCATION a = Set->Pages[i].Reference.Allocation;
                if (AgxwStandardPrimary(a)) a->StandardGpuActive = TRUE;
            }
        }
    }
}

NTSTATUS AgxwPrimaryWritesCompleteLocked(PAGXW_ADAPTER Adapter,
    AGXW_PRIMARY_WRITE_SET **Set)
{
    AGXW_PRIMARY_WRITE_SET *set;
    NTSTATUS status;
    if (Set == NULL || *Set == NULL) return STATUS_SUCCESS;
    set = *Set;
    if (!set->Published) return STATUS_INVALID_DEVICE_STATE;
    /* Wave 3: fast O(1) completion when AcquireLocked proved this set holds
     * zero primary/direct-scanout or non-primary shadow write page references. */
    if (set->Acquired && !set->HasPrimaryPages && !set->HasNonPrimaryShadowWrites) {
        if (!Adapter->G17PrimaryWriteContract || set->Count > set->Capacity ||
            set->Capacity > AGXW_MAX_PRIMARY_REFERENCE_PAGES)
            return STATUS_INVALID_DEVICE_STATE;
        set->Published = FALSE;
        AgxwPrimaryWritesCancelLocked(Adapter, Set);
        return STATUS_SUCCESS;
    }
    status = AgxwPrimaryWritesValidateLocked(Adapter, set, FALSE);
    if (!NT_SUCCESS(status)) return status; /* caller quarantines all */
    KeMemoryBarrier();
    if (set->HasNonPrimaryShadowWrites) {
        for (uint32_t i = 0; i < set->Count; ) {
            PAGXW_ALLOCATION a = set->Pages[i].Reference.Allocation;
            PAGXW_ALLOCATION_FALLBACK_RECORD r;
            SIZE_T first_page;
            uint32_t run_end;
            if (!set->Pages[i].NonPrimaryShadowWrite || a == NULL) {
                i++;
                continue;
            }
            first_page = set->Pages[i].Reference.PageIndex;
            run_end = i + 1u;
            r = AgxwMemoryFallbackAtLocked(a, first_page);
            if (r != NULL && r->Page.bound != 0u &&
                AgxwAllocationShadowSourceLiveLocked(Adapter, a, r)) {
                while (run_end < set->Count &&
                       set->Pages[run_end].NonPrimaryShadowWrite &&
                       set->Pages[run_end].Reference.Allocation == a &&
                       set->Pages[run_end].Reference.PageIndex ==
                           first_page + (SIZE_T)(run_end - i)) {
                    PAGXW_ALLOCATION_FALLBACK_RECORD nr =
                        AgxwMemoryFallbackAtLocked(
                            a, set->Pages[run_end].Reference.PageIndex);
                    if (nr == NULL || nr->Page.bound == 0u ||
                        !AgxwAllocationShadowSourceLiveLocked(Adapter, a, nr))
                        break;
                    run_end++;
                }
                (VOID)AgxwMemoryCopyShadowRunToSourceLocked(
                    Adapter, a, first_page, (SIZE_T)(run_end - i));
            }
            for (uint32_t j = i; j < run_end; j++) {
                PAGXW_ALLOCATION_FALLBACK_RECORD jr =
                    AgxwMemoryFallbackAtLocked(a, set->Pages[j].Reference.PageIndex);
                if (jr != NULL && jr->Page.bound != 0u) {
                    if (jr->NonPrimaryWriteRefs > 0u)
                        jr->NonPrimaryWriteRefs--;
                    if (jr->NonPrimaryWriteRefs == 0u && jr->Page.gpu_dirty != 0u &&
                        ntasi_agx_bo_shadow_complete_copy_out(&jr->Page) ==
                            NTASI_AGX_BO_BACKING_OK) {
                        (VOID)InterlockedDecrement(&Adapter->AllocationShadowDirtyPages);
                    }
                }
                set->Pages[j].NonPrimaryShadowWrite = FALSE;
                set->Pages[j].Write = FALSE;
            }
            i = run_end;
        }
    }
    if (!set->Acquired || set->HasStandardPrimaryPages) {
        PAGXW_ALLOCATION unique[32];
        uint32_t unique_count = 0u;
        for (uint32_t i = 0; i < set->Count; i++) {
            PAGXW_ALLOCATION a = set->Pages[i].Reference.Allocation;
            BOOLEAN earlier_write = FALSE;
            if (!AgxwStandardPrimary(a) || !set->Pages[i].Write) continue;
            for (uint32_t u = 0; u < unique_count; u++) {
                if (unique[u] == a) { earlier_write = TRUE; break; }
            }
            if (earlier_write) continue;
            if (unique_count < 32u) {
                unique[unique_count++] = a;
            } else {
                for (uint32_t j = 0; j < i; j++)
                    if (set->Pages[j].Reference.Allocation == a && set->Pages[j].Write) {
                        earlier_write = TRUE;
                        break;
                    }
                if (earlier_write) continue;
            }
            /* The caller has already proved genuine all-queue retirement. Keep
             * active ownership until every copy-out finishes; failure quarantines
             * the entire set, including partially published CPU contents. */
            a->StandardGpuActive = FALSE;
            status = AgxwStandardNativeReadyLocked(Adapter, a);
            a->StandardGpuActive = TRUE;
            if (NT_SUCCESS(status)) status = AgxwStandardNativeCopyLocked(Adapter, a, TRUE);
            if (!NT_SUCCESS(status)) {
                for (uint32_t j = 0; j < set->Count; j++)
                    if (AgxwStandardPrimary(set->Pages[j].Reference.Allocation))
                        set->Pages[j].Reference.Allocation->PrimaryCpuWriteFailed = TRUE;
                return status;
            }
        }
        for (uint32_t i = 0; i < set->Count; i++) {
            PAGXW_ALLOCATION a = set->Pages[i].Reference.Allocation;
            if (AgxwStandardPrimary(a)) a->StandardGpuActive = FALSE;
        }
    }
    for (uint32_t i = 0; i < set->Count; i++) {
        /* A nonzero terminal history is sufficient; saturation avoids signed
         * wrap after many pages/submissions. Every reference remains held until
         * the whole vector validated and genuine all-queue completion passed. */
        if (set->Pages[i].Write && set->Pages[i].Reference.Allocation != NULL)
            InterlockedExchange(&set->Pages[i].Reference.Allocation->GpuWriteCompletedCount, 1);
    }
    set->Published = FALSE;
    AgxwPrimaryWritesCancelLocked(Adapter, Set);
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwMemoryPagingVirtualRangeIsUser(
    PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t VirtualAddress, uint64_t Size)
{
    uint64_t first_page;
    uint64_t end;
    uint64_t page_end;

    if (Adapter == NULL || VirtualAddress == 0u || Size == 0u ||
        VirtualAddress > UINT64_MAX - Size)
        return FALSE;
    first_page = VirtualAddress &
        ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
    end = VirtualAddress + Size;
    if (end > UINT64_MAX -
                  (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u))
        return FALSE;
    page_end = (end + AGXW_DIRECT_BINDING_PAGE_SIZE - 1u) &
        ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
    if (page_end <= first_page)
        return FALSE;
    if (AgxwUsesAgx3Backend(Adapter)) {
        const struct agxw_hardware_profile *profile =
            AgxwHardwareProfile(Adapter);
        uint64_t limit = UINT64_C(1) << profile->uat.l0_bit;

        if (VmId == 0u)
            return first_page >= profile->user_start && page_end <= limit;
        return agxw_profile_user_range(
                   profile, first_page, page_end - first_page) != 0;
    }
    return agxw_va_range_is_user(
               first_page, page_end - first_page) != 0;
}

/* Map a direct system-memory leaf only after the exact process/allocation UAT
 * and direct-binding registries have both authenticated its physical address.
 * This is not an arbitrary physical mapper. */
static NTSTATUS AgxwMapPagingDirectPhysicalSpanLocked(
    const AGXW_ALLOCATION *Allocation, uint64_t PhysicalAddress,
    SIZE_T RequestedBytes, PAGXW_CDD_ALIAS_MDL Storage,
    PAGXW_CDD_MAPPED_SPAN Span, PVOID Window)
{
    SIZE_T page_offset;
    SIZE_T page_count;
    SIZE_T maximum_bytes;
    PPFN_NUMBER pfns;
    SIZE_T index;

    if (Allocation == NULL || Storage == NULL || Span == NULL ||
        RequestedBytes == 0u || PhysicalAddress == 0u ||
        PhysicalAddress >= AGXW_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)RequestedBytes >
            AGXW_PHYSICAL_ADDRESS_LIMIT - PhysicalAddress)
        return STATUS_INVALID_PARAMETER;
    page_offset = (SIZE_T)(PhysicalAddress & (PAGE_SIZE - 1u));
    maximum_bytes =
        (SIZE_T)AGXW_CDD_ALIAS_PAGE_CAPACITY * PAGE_SIZE - page_offset;
    if (RequestedBytes > maximum_bytes)
        RequestedBytes = maximum_bytes;
    page_count =
        (page_offset + RequestedBytes + PAGE_SIZE - 1u) / PAGE_SIZE;
    if (page_count == 0u ||
        page_count > (SIZE_T)AGXW_CDD_ALIAS_PAGE_CAPACITY)
        return STATUS_INVALID_ADDRESS;

    RtlZeroMemory(Storage, sizeof(*Storage));
    RtlZeroMemory(Span, sizeof(*Span));
    MmInitializeMdl(
        &Storage->Mdl, NULL, (ULONG)(page_count * PAGE_SIZE));
    Storage->Mdl.MdlFlags |= MDL_PAGES_LOCKED;
    pfns = MmGetMdlPfnArray(&Storage->Mdl);
    for (index = 0u; index < page_count; index++) {
        uint64_t page_physical =
            (PhysicalAddress & ~(uint64_t)(PAGE_SIZE - 1u)) +
            (uint64_t)index * PAGE_SIZE;

        if (page_physical >= AGXW_PHYSICAL_ADDRESS_LIMIT) {
            RtlZeroMemory(Storage, sizeof(*Storage));
            return STATUS_INVALID_ADDRESS;
        }
        pfns[index] = (PFN_NUMBER)(page_physical >> PAGE_SHIFT);
    }
    /* Part 8 (V6): a window reserved at adapter start, when given, maps
     * without allocating. */
    if (Window != NULL) {
        Span->Mapping = MmMapLockedPagesWithReservedMapping(
            Window, AGXW_ALLOCATION_ALIAS_MAPPING_TAG, &Storage->Mdl,
            Allocation->Plan.cached != 0u ? MmCached : MmWriteCombined);
        Span->ReservedWindow = Span->Mapping != NULL ? Window : NULL;
    } else {
        Span->Mapping = MmMapLockedPagesSpecifyCache(
            &Storage->Mdl, KernelMode,
            Allocation->Plan.cached != 0u ? MmCached : MmWriteCombined,
            NULL, FALSE, NormalPagePriority | MdlMappingNoExecute);
    }
    if (Span->Mapping == NULL) {
        RtlZeroMemory(Storage, sizeof(*Storage));
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Span->Bytes = (PUCHAR)Span->Mapping + page_offset;
    Span->ByteCount = RequestedBytes;
    Span->Mdl = &Storage->Mdl;
    return STATUS_SUCCESS;
}

/* Virtual-paging side-resolution refusal codes. 0.1.847 proved the transfer is
 * now entered and refused internally (operation 8, STATUS_NOT_FOUND, detail 0),
 * so the remaining question is purely which side and which step came up empty.
 * Encode both. Stays below 161 so AgxwUpdatePageTable's "keep the deeper
 * detail" thresholds cannot mistake it for a page-table code. */
#define AGXW_PAGING_DETAIL_SIDE_BASE 130
#define AGXW_PAGING_DETAIL_SIDE_SYSTEM 8

enum agxw_paging_side_step {
    AGXW_PAGING_SIDE_STEP_WALK = 1,
    AGXW_PAGING_SIDE_STEP_BINDING = 2,
    AGXW_PAGING_SIDE_STEP_IDENTITY = 3,
    AGXW_PAGING_SIDE_STEP_PARTITION = 4,
    AGXW_PAGING_SIDE_STEP_SHADOW_ABSENT = 5,
    AGXW_PAGING_SIDE_STEP_SHADOW_RECORD = 6,
    AGXW_PAGING_SIDE_STEP_ADDRESS = 7,
};

static NTSTATUS AgxwPagingSideRefuse(
    PAGXW_ADAPTER Adapter, BOOLEAN Local,
    enum agxw_paging_side_step Step, NTSTATUS Status)
{
    if (Adapter != NULL)
        (VOID)InterlockedExchange(
            &Adapter->PagingFailureDetail,
            (LONG)(AGXW_PAGING_DETAIL_SIDE_BASE +
                   (Local ? 0 : AGXW_PAGING_DETAIL_SIDE_SYSTEM) +
                   (int)Step));
    return Status;
}

static NTSTATUS AgxwMemoryPagingVirtualResolveSideLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation,
    HANDLE ProcessHandle, uint32_t VmId, HANDLE AllocationHandle,
    uint64_t VirtualAddress, uint64_t AllocationPageOffset,
    BOOLEAN Local, uint8_t RequiredPermissions,
    struct ntasi_agx_uat_walk_cache *WalkCache,
    uint64_t *LocalPhysicalBase,
    BOOLEAN *LocalPhysicalBaseValid, PAGXW_PAGING_VIRTUAL_SIDE Side)
{
    enum agxw_direct_cache_class cache_class =
        AGXW_DIRECT_CACHE_UNKNOWN;
    enum agxw_direct_cache_class expected_class;
    AGXW_ALLOCATION *shadow_allocation = NULL;
    SIZE_T shadow_page = 0u;
    uint64_t physical = 0u;
    uint64_t registered_physical = 0u;
    BOOLEAN rootless = (VmId == 0u);
    BOOLEAN walked = FALSE;
    NTSTATUS status;

    /* VmId 0 is lawful here and is in fact the only shape this hardware ever
     * produces: VidMm issues every virtual paging operation from the
     * adapter-global paging context, which has no user UAT root (0.1.846
     * measured AgxwVaClsCompanion=0 against AgxwVaClsGlobal=5676).  With no
     * root to walk, the allocation itself is the address authority -- exactly
     * as it already is for the hardware-proven VIRTUAL_FILL path. */
    if (Adapter == NULL || Allocation == NULL || ProcessHandle == NULL ||
        VmId >= AGXW_VM_CONTEXT_COUNT ||
        AllocationHandle == NULL || VirtualAddress == 0u ||
        LocalPhysicalBase == NULL || LocalPhysicalBaseValid == NULL ||
        Side == NULL ||
        (VirtualAddress & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        (AllocationPageOffset &
         (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Side, sizeof(*Side));
    expected_class = Allocation->Plan.cached != 0u
                         ? AGXW_DIRECT_CACHE_WRITEBACK
                         : AGXW_DIRECT_CACHE_WRITECOMBINED;
    if (!rootless) {
        status = AgxwMemoryPagingVirtualWalkLocked(
            Adapter, VmId, VirtualAddress, RequiredPermissions,
            WalkCache, &physical, NULL);
        if (!NT_SUCCESS(status))
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_WALK, status);
        if ((physical & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_WALK,
                STATUS_INVALID_ADDRESS);
        walked = TRUE;
    } else {
        /* 0.1.848 named the remaining failure exactly: system side, shadow
         * absent. An eviction destination is plain VidMm system memory that no
         * shadow record and no direct binding describes -- only the PTE the
         * preceding UPDATE_PAGE_TABLE wrote does. That PTE is reachable: the
         * paging context has no TTBAT slot but it does have a published root.
         * Walk it. The binding and shadow paths below stay as corroboration,
         * and as the fallback for a process whose root is not yet published. */
        uint64_t root_physical = 0u;

        if (AgxwProcessPagingRootLocked(
                Adapter, ProcessHandle, &root_physical)) {
            status = AgxwMemoryPagingVirtualWalkRootLocked(
                Adapter, root_physical, VirtualAddress,
                RequiredPermissions, &physical, NULL);
            if (NT_SUCCESS(status)) {
                if ((physical &
                     (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
                    return AgxwPagingSideRefuse(
                        Adapter, Local, AGXW_PAGING_SIDE_STEP_WALK,
                        STATUS_INVALID_ADDRESS);
                walked = TRUE;
            } else {
                physical = 0u;
            }
        }
    }

    if (Local) {
        BOOLEAN binding_found = FALSE;

        status = AgxwDirectBindingResolveAllocationLocked(
            Adapter, ProcessHandle, AllocationHandle, VirtualAddress,
            &registered_physical, &cache_class);
        if (NT_SUCCESS(status)) {
            binding_found = TRUE;
        } else if (status == STATUS_NOT_FOUND && walked &&
                   AgxwUsesAgx3Backend(Adapter) &&
                   AgxwG17LocalPoolReady(Adapter)) {
            /* Option A: the root walk already authenticated this leaf through
             * driver-owned hardware page-table twins under DeviceLock, and the
             * partition/contiguity checks below verify every local page lies
             * inside the reserved G17 pool at the exact allocation offset. */
            registered_physical = physical;
            cache_class = expected_class;
        } else {
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_BINDING, status);
        }
        /* The registry entry is authenticated against the allocation's own
         * binding cookie and generation, so it is the same authority the fill
         * path already trusts.  When a root existed the two must agree; when it
         * did not, this IS the resolution. */
        if (!walked) {
            physical = registered_physical;
            if (physical == 0u ||
                (physical & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
                return AgxwPagingSideRefuse(
                    Adapter, Local, AGXW_PAGING_SIDE_STEP_ADDRESS,
                    STATUS_INVALID_ADDRESS);
        }
        if ((binding_found &&
             (registered_physical != physical ||
              cache_class != expected_class)) ||
            physical < AllocationPageOffset)
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_IDENTITY,
                STATUS_INVALID_DEVICE_STATE);
        if (!*LocalPhysicalBaseValid) {
            uint64_t allocation_physical = 0u;

            *LocalPhysicalBase = physical - AllocationPageOffset;
            if (*LocalPhysicalBase <
                    Adapter->BackingPoolPartition.vidmm_local_base ||
                agxw_backing_pool_local_physical(
                    &Adapter->BackingPoolPartition,
                    *LocalPhysicalBase -
                        Adapter->BackingPoolPartition.vidmm_local_base,
                    Allocation->Plan.allocation_size,
                    AGXW_DIRECT_BINDING_PAGE_SIZE,
                    &allocation_physical) != AGXW_BACKING_POOL_OK ||
                allocation_physical != *LocalPhysicalBase)
                return AgxwPagingSideRefuse(
                    Adapter, Local, AGXW_PAGING_SIDE_STEP_PARTITION,
                    STATUS_INVALID_ADDRESS);
            *LocalPhysicalBaseValid = TRUE;
        } else if (*LocalPhysicalBase >
                       UINT64_MAX - AllocationPageOffset ||
                   physical != *LocalPhysicalBase + AllocationPageOffset) {
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_IDENTITY,
                STATUS_INVALID_DEVICE_STATE);
        }
        if (physical < Adapter->BackingPoolPartition.vidmm_local_base ||
            agxw_backing_pool_local_physical(
                &Adapter->BackingPoolPartition,
                physical -
                    Adapter->BackingPoolPartition.vidmm_local_base,
                AGXW_DIRECT_BINDING_PAGE_SIZE,
                AGXW_DIRECT_BINDING_PAGE_SIZE,
                &registered_physical) != AGXW_BACKING_POOL_OK ||
            registered_physical != physical)
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_PARTITION,
                STATUS_INVALID_ADDRESS);
        Side->Kind = AGXW_PAGING_VIRTUAL_BACKING_LOCAL;
        Side->PhysicalAddress = physical;
        return STATUS_SUCCESS;
    }

    if (!walked) {
        /* No page-table root was available, so fall back to deriving the system
         * location from the allocation: both aliases name the same allocation
         * at the same offset, and the validation below already required the
         * walked address to agree with that record.  This cannot describe an
         * eviction destination -- plain VidMm system memory the allocation has
         * never owned -- which is exactly why the walk above exists. */
        SIZE_T rootless_page = (SIZE_T)(
            AllocationPageOffset / AGXW_DIRECT_BINDING_PAGE_SIZE);
        PAGXW_ALLOCATION_FALLBACK_RECORD rootless_record =
            AgxwMemoryFallbackAtLocked(Allocation, rootless_page);

        if (rootless_record != NULL &&
            rootless_record->Backing.PhysicalPages != NULL) {
            physical = rootless_record->Backing.PhysicalPages[0];
        } else {
            status = AgxwDirectBindingResolveAllocationLocked(
                Adapter, ProcessHandle, AllocationHandle, VirtualAddress,
                &registered_physical, &cache_class);
            if (!NT_SUCCESS(status))
                return AgxwPagingSideRefuse(
                    Adapter, Local,
                    AGXW_PAGING_SIDE_STEP_SHADOW_ABSENT, status);
            if (cache_class != expected_class)
                return AgxwPagingSideRefuse(
                    Adapter, Local, AGXW_PAGING_SIDE_STEP_IDENTITY,
                    STATUS_INVALID_DEVICE_STATE);
            physical = registered_physical;
        }
        if (physical == 0u ||
            (physical & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_ADDRESS,
                STATUS_INVALID_ADDRESS);
    }

    {
        SIZE_T expected_page =
            (SIZE_T)(AllocationPageOffset / AGXW_DIRECT_BINDING_PAGE_SIZE);
        PAGXW_ALLOCATION_FALLBACK_RECORD own_record =
            Allocation->Plan.shareable != 0u
                ? AgxwMemoryFallbackAtLocked(Allocation, expected_page)
                : NULL;

        if (own_record != NULL && own_record->State == 2u &&
            own_record->Allocation == Allocation &&
            own_record->PageIndex == expected_page &&
            own_record->Page.bound != 0u &&
            own_record->Page.source_count ==
                NTASI_AGX_BO_SHADOW_MAX_SUBPAGES &&
            own_record->Backing.CpuAddress != NULL &&
            own_record->Backing.Mdl != NULL &&
            own_record->Backing.PhysicalPages != NULL &&
            own_record->Backing.PhysicalPages[0] == physical &&
            own_record->Alias.Mdl != NULL) {
            Side->Kind = AGXW_PAGING_VIRTUAL_BACKING_SHADOW;
            Side->PhysicalAddress = physical;
            Side->Shadow = own_record;
            return STATUS_SUCCESS;
        }
    }
    status = AgxwFindAllocationShadowPhysicalLocked(
        Adapter, physical, &shadow_allocation, &shadow_page);
    if (NT_SUCCESS(status)) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record;

        if (shadow_allocation != Allocation ||
            shadow_page != (SIZE_T)(
                AllocationPageOffset / AGXW_DIRECT_BINDING_PAGE_SIZE))
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_IDENTITY,
                STATUS_INVALID_DEVICE_STATE);
        record = AgxwMemoryFallbackAtLocked(Allocation, shadow_page);
        if (record == NULL || record->State != 2u ||
            record->Allocation != Allocation ||
            record->PageIndex != shadow_page ||
            record->Page.bound == 0u ||
            record->Page.source_count !=
                NTASI_AGX_BO_SHADOW_MAX_SUBPAGES ||
            record->Backing.CpuAddress == NULL ||
            record->Backing.Mdl == NULL ||
            record->Backing.PhysicalPages == NULL ||
            record->Backing.PhysicalPages[0] != physical ||
            record->Alias.Mdl == NULL)
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_SHADOW_RECORD,
                STATUS_INVALID_DEVICE_STATE);
        Side->Kind = AGXW_PAGING_VIRTUAL_BACKING_SHADOW;
        Side->PhysicalAddress = physical;
        Side->Shadow = record;
        return STATUS_SUCCESS;
    }
    if (status != STATUS_NOT_FOUND)
        return AgxwPagingSideRefuse(
            Adapter, Local, AGXW_PAGING_SIDE_STEP_SHADOW_RECORD, status);

    status = AgxwDirectBindingResolveAllocationLocked(
        Adapter, ProcessHandle, AllocationHandle, VirtualAddress,
        &registered_physical, &cache_class);
    if (NT_SUCCESS(status)) {
        if (registered_physical != physical ||
            cache_class != expected_class)
            return AgxwPagingSideRefuse(
                Adapter, Local, AGXW_PAGING_SIDE_STEP_IDENTITY,
                STATUS_INVALID_DEVICE_STATE);
    } else if (!walked || status != STATUS_NOT_FOUND) {
        return AgxwPagingSideRefuse(
            Adapter, Local, AGXW_PAGING_SIDE_STEP_BINDING, status);
    }
    /* A walked leaf with no registry entry is the normal shape of an eviction
     * destination, not an error: VidMm hands the driver plain system memory the
     * allocation has never owned, so neither a shadow record nor a direct
     * binding can describe it. 0.1.849 proved the walk itself is sound -- it
     * runs over page tables this driver exclusively owns under DeviceLock,
     * rooted at a physical address the driver published, through a reader that
     * admits only retained hardware table twins -- so the PTE is the authority
     * and a registry hit is corroboration when available, not a precondition.
     * Requiring one refused a must-succeed transfer and froze DWM (0.1.850,
     * operation 8, STATUS_NOT_FOUND, detail 140). The partition check below is
     * the one rule that still must hold: a system side may never name AGBP
     * local memory. */
    if (physical >= Adapter->BackingPoolPartition.vidmm_local_base &&
        physical - Adapter->BackingPoolPartition.vidmm_local_base <
            Adapter->BackingPoolPartition.vidmm_local_size)
        return AgxwPagingSideRefuse(
            Adapter, Local, AGXW_PAGING_SIDE_STEP_PARTITION,
            STATUS_INVALID_DEVICE_STATE);
    Side->Kind = AGXW_PAGING_VIRTUAL_BACKING_DIRECT;
    Side->PhysicalAddress = physical;
    return STATUS_SUCCESS;
}

static PVOID AgxwMemoryPagingFrameWindow(const AGXW_ADAPTER *Adapter, ULONG Side);

static NTSTATUS AgxwMemoryPagingVirtualMapSideLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation,
    const AGXW_PAGING_VIRTUAL_SIDE *Side, SIZE_T PageOffset,
    SIZE_T RequestedBytes, BOOLEAN Write,
    PAGXW_PAGING_VIRTUAL_MAPPING Mapping)
{
    NTSTATUS status;

    if (Adapter == NULL || Allocation == NULL || Side == NULL ||
        Mapping == NULL || RequestedBytes == 0u ||
        PageOffset >= AGXW_DIRECT_BINDING_PAGE_SIZE ||
        RequestedBytes > AGXW_DIRECT_BINDING_PAGE_SIZE - PageOffset)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Mapping, sizeof(*Mapping));
    Mapping->Write = Write;
    if (Side->Kind == AGXW_PAGING_VIRTUAL_BACKING_SHADOW) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record = Side->Shadow;

        if (record == NULL || record->Allocation != Allocation)
            return STATUS_INVALID_DEVICE_STATE;
        /* Refresh CPU-authored system pages before reading or partially
         * overwriting the native shadow. A GPU-dirty shadow is already the
         * authoritative system-location image and intentionally skips gather. */
        status = AgxwMemoryCopySourceToShadowPageLocked(
            Adapter, Allocation, record->PageIndex);
        if (!NT_SUCCESS(status))
            return status;
        KeFlushIoBuffers(record->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        Mapping->Bytes =
            (PUCHAR)record->Backing.CpuAddress + PageOffset;
        Mapping->ByteCount = RequestedBytes;
        Mapping->Shadow = record;
        return STATUS_SUCCESS;
    }
    if (Side->Kind == AGXW_PAGING_VIRTUAL_BACKING_LOCAL) {
        status = AgxwMapLocalPhysicalSpanLocked(
            Adapter, Allocation, Side->PhysicalAddress + PageOffset,
            RequestedBytes, &Mapping->Storage, &Mapping->Span);
    } else if (Side->Kind == AGXW_PAGING_VIRTUAL_BACKING_DIRECT) {
        status = AgxwMapPagingDirectPhysicalSpanLocked(
            Allocation, Side->PhysicalAddress + PageOffset,
            RequestedBytes, &Mapping->Storage, &Mapping->Span,
            AgxwMemoryPagingFrameWindow(Adapter, Write ? 1u : 0u));
    } else {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!NT_SUCCESS(status))
        return status;
    if (Allocation->Plan.cached != 0u && !Write)
        KeFlushIoBuffers(Mapping->Span.Mdl, FALSE, TRUE);
    if (Allocation->Plan.cached != 0u)
        KeFlushIoBuffers(Mapping->Span.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    Mapping->Bytes = Mapping->Span.Bytes;
    Mapping->ByteCount = Mapping->Span.ByteCount;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwMemoryPagingVirtualUnmapSideLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation,
    PAGXW_PAGING_VIRTUAL_MAPPING Mapping)
{
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Allocation == NULL || Mapping == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Mapping->Write && Mapping->Shadow != NULL) {
        PAGXW_ALLOCATION_FALLBACK_RECORD record = Mapping->Shadow;

        KeFlushIoBuffers(record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        status = AgxwMemoryCopyShadowBytesToSourcePageLocked(
            Adapter, Allocation, record->PageIndex);
        if (NT_SUCCESS(status) && record->Page.gpu_dirty != 0u) {
            if (ntasi_agx_bo_shadow_complete_copy_out(&record->Page) !=
                NTASI_AGX_BO_BACKING_OK) {
                status = STATUS_INVALID_DEVICE_STATE;
            } else {
                (VOID)InterlockedDecrement(
                    &Adapter->AllocationShadowDirtyPages);
            }
        }
    } else if (Mapping->Write && Mapping->Span.Mdl != NULL) {
        if (Allocation->Plan.cached != 0u)
            KeFlushIoBuffers(Mapping->Span.Mdl, FALSE, TRUE);
        else
            KeFlushWriteBuffer();
        KeMemoryBarrier();
    }
    AgxwCddUnmapSpan(&Mapping->Storage, &Mapping->Span);
    RtlZeroMemory(Mapping, sizeof(*Mapping));
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwMemoryPagingTransferVirtualLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle, uint32_t VmId,
    const DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL *Transfer)
{
    PAGXW_ALLOCATION allocation;
    uint64_t allocation_end;
    uint64_t source_local_base = 0u;
    uint64_t destination_local_base = 0u;
    BOOLEAN source_local_base_valid = FALSE;
    BOOLEAN destination_local_base_valid = FALSE;
    BOOLEAN source_local;
    BOOLEAN destination_local;
    BOOLEAN identical_local = FALSE;
    BOOLEAN reverse_order = FALSE;
    struct ntasi_agx_uat_walk_cache walk_cache;
    uint64_t completed;
    NTSTATUS status = STATUS_SUCCESS;

    /* VmId 0 means the caller is the rootless adapter-global paging context.
     * That is the normal case on this hardware; see the side resolver. */
    if (Adapter == NULL || ProcessHandle == NULL ||
        VmId >= AGXW_VM_CONTEXT_COUNT || Transfer == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (Transfer->TransferSizeInBytes == 0u)
        return STATUS_SUCCESS;
    if (Transfer->SourceVirtualAddress == 0u ||
        Transfer->DestinationVirtualAddress == 0u ||
        !AgxwMemoryPagingVirtualRangeIsUser(
            Adapter, VmId, Transfer->SourceVirtualAddress,
            Transfer->TransferSizeInBytes) ||
        !AgxwMemoryPagingVirtualRangeIsUser(
            Adapter, VmId, Transfer->DestinationVirtualAddress,
            Transfer->TransferSizeInBytes) ||
        Transfer->Flags.Reserved != 0u ||
        Transfer->AllocationOffsetInBytes >
            UINT64_MAX - Transfer->TransferSizeInBytes ||
        Transfer->SourceVirtualAddress >
            UINT64_MAX - Transfer->TransferSizeInBytes ||
        Transfer->DestinationVirtualAddress >
            UINT64_MAX - Transfer->TransferSizeInBytes)
        return STATUS_INVALID_ADDRESS;
    allocation_end = Transfer->AllocationOffsetInBytes +
        Transfer->TransferSizeInBytes;
    allocation = AgxwAllocationFromDriverHandle(
        Transfer->hAllocation, Adapter);
    if (allocation == NULL)
        return STATUS_INVALID_HANDLE;
    if (allocation_end > allocation->Plan.allocation_size ||
        allocation->Plan.native_local == 0u ||
        (allocation->Plan.supported_segment_set &
         AGXW_LOCAL_SEGMENT_SET) == 0u)
        return STATUS_INVALID_ADDRESS;
    if (!AgxwUsesAgx3Backend(Adapter) &&
        InterlockedCompareExchange(
            &allocation->DestroyPending, 0, 0) != 0)
        return STATUS_DELETE_PENDING;
    if ((InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0 &&
         InterlockedCompareExchange(
             &allocation->SubmissionReferenceCount, 0, 0) != 0) ||
        InterlockedCompareExchange(
            &allocation->DisplayReferenceCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &allocation->ReadMappingReferenceCount, 0, 0) != 0)
        return STATUS_DEVICE_BUSY;

    switch (Transfer->TransferDirection) {
    case DXGK_MEMORY_TRANSFER_LOCAL_TO_SYSTEM:
        source_local = TRUE;
        destination_local = FALSE;
        break;
    case DXGK_MEMORY_TRANSFER_SYSTEM_TO_LOCAL:
        source_local = FALSE;
        destination_local = TRUE;
        break;
    case DXGK_MEMORY_TRANSFER_LOCAL_TO_LOCAL:
        source_local = TRUE;
        destination_local = TRUE;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }
    if (((uint64_t)Transfer->SourceVirtualAddress &
         (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) !=
            (Transfer->AllocationOffsetInBytes &
             (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) ||
        ((uint64_t)Transfer->DestinationVirtualAddress &
         (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) !=
            (Transfer->AllocationOffsetInBytes &
             (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)))
        return STATUS_INVALID_ADDRESS;
    RtlZeroMemory(&walk_cache, sizeof(walk_cache));

    /* Validate every source and destination leaf before the first copy. VidMm
     * can retry a refused paging operation; partial transfers are therefore
     * forbidden. DeviceLock makes the second pass use the same UAT, binding,
     * allocation-generation, and shadow-owner state. */
    completed = 0u;
    while (completed < Transfer->TransferSizeInBytes) {
        AGXW_PAGING_VIRTUAL_SIDE source;
        AGXW_PAGING_VIRTUAL_SIDE destination;
        uint64_t allocation_position =
            Transfer->AllocationOffsetInBytes + completed;
        uint64_t page_offset = allocation_position &
            (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
        uint64_t allocation_page_offset =
            allocation_position - page_offset;
        uint64_t source_page_va =
            Transfer->SourceVirtualAddress + completed - page_offset;
        uint64_t destination_page_va =
            Transfer->DestinationVirtualAddress + completed - page_offset;
        uint64_t chunk = AGXW_DIRECT_BINDING_PAGE_SIZE - page_offset;

        if (chunk > Transfer->TransferSizeInBytes - completed)
            chunk = Transfer->TransferSizeInBytes - completed;
        status = AgxwMemoryPagingVirtualResolveSideLocked(
            Adapter, allocation, ProcessHandle, VmId,
            Transfer->hAllocation, source_page_va,
            allocation_page_offset, source_local,
            NTASI_AGX_UAT_PERM_R,
            &walk_cache,
            &source_local_base, &source_local_base_valid, &source);
        if (!NT_SUCCESS(status))
            return status;
        status = AgxwMemoryPagingVirtualResolveSideLocked(
            Adapter, allocation, ProcessHandle, VmId,
            Transfer->hAllocation, destination_page_va,
            allocation_page_offset, destination_local,
            NTASI_AGX_UAT_PERM_W,
            &walk_cache,
            &destination_local_base, &destination_local_base_valid,
            &destination);
        if (!NT_SUCCESS(status))
            return status;
        completed += chunk;
    }

    if (source_local && destination_local) {
        uint64_t source_physical = source_local_base +
            Transfer->AllocationOffsetInBytes;
        uint64_t destination_physical = destination_local_base +
            Transfer->AllocationOffsetInBytes;

        if (source_physical == destination_physical) {
            identical_local = TRUE;
        } else if (destination_physical > source_physical &&
                   destination_physical - source_physical <
                       Transfer->TransferSizeInBytes) {
            /* Overlapping LOCAL_TO_LOCAL where destination lies above source:
             * copy in reverse chunk order so no unread source byte is clobbered. */
            reverse_order = TRUE;
        }
    }

    completed = identical_local ? Transfer->TransferSizeInBytes : 0u;
    while (completed < Transfer->TransferSizeInBytes) {
        AGXW_PAGING_VIRTUAL_SIDE source;
        AGXW_PAGING_VIRTUAL_SIDE destination;
        AGXW_PAGING_VIRTUAL_MAPPING source_mapping;
        AGXW_PAGING_VIRTUAL_MAPPING destination_mapping;
        uint64_t allocation_position;
        SIZE_T page_offset;
        uint64_t allocation_page_offset;
        uint64_t source_page_va;
        uint64_t destination_page_va;
        SIZE_T chunk;
        NTSTATUS destination_status;
        NTSTATUS source_status;

        if (reverse_order) {
            uint64_t remaining = Transfer->TransferSizeInBytes - completed;
            uint64_t chunk_end_alloc =
                Transfer->AllocationOffsetInBytes + remaining;
            uint64_t page_start_alloc = (chunk_end_alloc - 1u) &
                ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
            uint64_t chunk_start_alloc =
                page_start_alloc < Transfer->AllocationOffsetInBytes
                    ? Transfer->AllocationOffsetInBytes
                    : page_start_alloc;
            uint64_t chunk_offset_in_transfer =
                chunk_start_alloc - Transfer->AllocationOffsetInBytes;

            allocation_position = chunk_start_alloc;
            page_offset = (SIZE_T)(chunk_start_alloc - page_start_alloc);
            allocation_page_offset = page_start_alloc;
            source_page_va =
                Transfer->SourceVirtualAddress + chunk_offset_in_transfer -
                page_offset;
            destination_page_va =
                Transfer->DestinationVirtualAddress +
                chunk_offset_in_transfer - page_offset;
            chunk = (SIZE_T)(chunk_end_alloc - chunk_start_alloc);
        } else {
            allocation_position =
                Transfer->AllocationOffsetInBytes + completed;
            page_offset = (SIZE_T)(allocation_position &
                (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u));
            allocation_page_offset = allocation_position - page_offset;
            source_page_va =
                Transfer->SourceVirtualAddress + completed - page_offset;
            destination_page_va =
                Transfer->DestinationVirtualAddress + completed - page_offset;
            chunk = (SIZE_T)(AGXW_DIRECT_BINDING_PAGE_SIZE - page_offset);
            if ((uint64_t)chunk >
                Transfer->TransferSizeInBytes - completed)
                chunk = (SIZE_T)(Transfer->TransferSizeInBytes - completed);
        }
        status = AgxwMemoryPagingVirtualResolveSideLocked(
            Adapter, allocation, ProcessHandle, VmId,
            Transfer->hAllocation, source_page_va,
            allocation_page_offset, source_local,
            NTASI_AGX_UAT_PERM_R,
            &walk_cache,
            &source_local_base, &source_local_base_valid, &source);
        if (!NT_SUCCESS(status))
            break;
        status = AgxwMemoryPagingVirtualResolveSideLocked(
            Adapter, allocation, ProcessHandle, VmId,
            Transfer->hAllocation, destination_page_va,
            allocation_page_offset, destination_local,
            NTASI_AGX_UAT_PERM_W,
            &walk_cache,
            &destination_local_base, &destination_local_base_valid,
            &destination);
        if (!NT_SUCCESS(status))
            break;
        status = AgxwMemoryPagingVirtualMapSideLocked(
            Adapter, allocation, &source, page_offset, chunk,
            FALSE, &source_mapping);
        if (!NT_SUCCESS(status))
            break;
        status = AgxwMemoryPagingVirtualMapSideLocked(
            Adapter, allocation, &destination, page_offset, chunk,
            TRUE, &destination_mapping);
        if (!NT_SUCCESS(status)) {
            (VOID)AgxwMemoryPagingVirtualUnmapSideLocked(
                Adapter, allocation, &source_mapping);
            break;
        }
        if (source_mapping.ByteCount < chunk ||
            destination_mapping.ByteCount < chunk) {
            status = STATUS_INVALID_BUFFER_SIZE;
        } else {
            RtlMoveMemory(
                destination_mapping.Bytes, source_mapping.Bytes, chunk);
            KeMemoryBarrier();
        }
        destination_status = AgxwMemoryPagingVirtualUnmapSideLocked(
            Adapter, allocation, &destination_mapping);
        source_status = AgxwMemoryPagingVirtualUnmapSideLocked(
            Adapter, allocation, &source_mapping);
        if (NT_SUCCESS(status) && !NT_SUCCESS(destination_status))
            status = destination_status;
        if (NT_SUCCESS(status) && !NT_SUCCESS(source_status))
            status = source_status;
        if (!NT_SUCCESS(status))
            break;
        completed += chunk;
    }

    if (NT_SUCCESS(status))
        (VOID)InterlockedAdd64(
            &Adapter->PagingTransferBytes, (LONG64)completed);
    else
        (VOID)InterlockedExchange(
            &Adapter->PagingTransferLastStatus, (LONG)status);
    (VOID)InterlockedIncrement(&Adapter->PagingTransferCount);
    if (NT_SUCCESS(status) && AgxwDiagnosticsCountersEnabled(Adapter)) {
        if (source_local)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentTransferOutBytes,
                (LONG64)completed);
        if (destination_local)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->LocalSegmentTransferInBytes,
                (LONG64)completed);
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwMemoryPagingFillVirtualLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle,
    const DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL *Fill)
{
    AGXW_ALLOCATION *allocation;
    uint64_t destination;
    uint64_t allocation_offset;
    uint64_t fill_size;
    uint64_t first_page_va;
    uint64_t last_page_va;
    uint64_t first_physical = 0u;
    uint64_t allocation_page_offset;
    uint64_t allocation_physical_base = 0u;
    BOOLEAN base_valid = FALSE;
    uint64_t root_physical = 0u;
    BOOLEAN has_root = FALSE;
    enum agxw_direct_cache_class cache_class =
        AGXW_DIRECT_CACHE_UNKNOWN;
    enum agxw_direct_cache_class expected_class;
    uint64_t page_va;
    NTSTATUS status;

    if (Adapter == NULL || ProcessHandle == NULL || Fill == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    fill_size = Fill->FillSizeInBytes;
    if (fill_size == 0u)
        return STATUS_SUCCESS;
    destination = (uint64_t)Fill->DestinationVirtualAddress;
    allocation_offset = Fill->AllocationOffsetInBytes;
    if (destination == 0u || fill_size > (uint64_t)MAXSIZE_T ||
        destination > UINT64_MAX - fill_size ||
        allocation_offset > UINT64_MAX - fill_size ||
        !AgxwMemoryPagingVirtualRangeIsUser(Adapter, 0u, destination, fill_size))
        return STATUS_INVALID_ADDRESS;
    allocation = AgxwAllocationFromDriverHandle(
        Fill->hAllocation, Adapter);
    if (allocation == NULL)
        return STATUS_INVALID_HANDLE;
    if (allocation_offset > allocation->Plan.allocation_size ||
        fill_size > allocation->Plan.allocation_size - allocation_offset)
        return STATUS_INVALID_ADDRESS;
    if (allocation->Plan.native_local == 0u ||
        (allocation->Plan.supported_segment_set &
         AGXW_LOCAL_SEGMENT_SET) == 0u)
        return STATUS_INVALID_DEVICE_STATE;
    if (!AgxwUsesAgx3Backend(Adapter) &&
        InterlockedCompareExchange(
            &allocation->DestroyPending, 0, 0) != 0)
        return STATUS_DELETE_PENDING;
    if ((InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0 &&
         InterlockedCompareExchange(
             &allocation->SubmissionReferenceCount, 0, 0) != 0) ||
        InterlockedCompareExchange(
            &allocation->DisplayReferenceCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &allocation->ReadMappingReferenceCount, 0, 0) != 0)
        return STATUS_DEVICE_BUSY;

    first_page_va = destination &
        ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
    last_page_va = (destination + fill_size - 1u) &
        ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
    if ((destination - first_page_va) !=
        (allocation_offset &
         (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)))
        return STATUS_INVALID_ADDRESS;
    allocation_page_offset = allocation_offset &
        ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
    expected_class = allocation->Plan.cached != 0u
                         ? AGXW_DIRECT_CACHE_WRITEBACK
                         : AGXW_DIRECT_CACHE_WRITECOMBINED;
    has_root = AgxwProcessPagingRootLocked(
        Adapter, ProcessHandle, &root_physical);

    /* Validate the whole allocation/GPUVA/physical relationship before the
     * first write. DeviceLock keeps both registries and page-table twins
     * stable through the second pass, so a stale leaf can never produce a
     * partial semantic fill. */
    page_va = first_page_va;
    for (;;) {
        uint64_t walked_physical = 0u;
        uint64_t registered_physical = 0u;
        uint64_t physical = 0u;
        uint64_t page_allocation_offset =
            allocation_page_offset + (page_va - first_page_va);
        BOOLEAN walked = FALSE;
        BOOLEAN binding_found = FALSE;

        if (page_allocation_offset < allocation_page_offset)
            return STATUS_INVALID_DEVICE_STATE;
        if (has_root) {
            status = AgxwMemoryPagingVirtualWalkRootLocked(
                Adapter, root_physical, page_va, NTASI_AGX_UAT_PERM_W,
                &walked_physical, NULL);
            if (NT_SUCCESS(status)) {
                if ((walked_physical & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
                    return STATUS_INVALID_ADDRESS;
                walked = TRUE;
                physical = walked_physical;
            }
        }
        status = AgxwDirectBindingResolveAllocationLocked(
            Adapter, ProcessHandle, Fill->hAllocation, page_va,
            &registered_physical, &cache_class);
        if (NT_SUCCESS(status)) {
            binding_found = TRUE;
        } else if (status == STATUS_NOT_FOUND && walked &&
                   AgxwUsesAgx3Backend(Adapter) &&
                   AgxwG17LocalPoolReady(Adapter)) {
            registered_physical = physical;
            cache_class = expected_class;
        } else {
            return status;
        }
        if (!walked) {
            physical = registered_physical;
            if (physical == 0u ||
                (physical & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
                return STATUS_INVALID_ADDRESS;
        }
        if ((binding_found &&
             (registered_physical != physical ||
              cache_class != expected_class)) ||
            physical < page_allocation_offset)
            return STATUS_INVALID_DEVICE_STATE;
        if (!base_valid) {
            uint64_t allocation_physical = 0u;

            first_physical = physical;
            allocation_physical_base = first_physical - page_allocation_offset;
            if (allocation_physical_base <
                    Adapter->BackingPoolPartition.vidmm_local_base ||
                agxw_backing_pool_local_physical(
                    &Adapter->BackingPoolPartition,
                    allocation_physical_base -
                        Adapter->BackingPoolPartition.vidmm_local_base,
                    allocation->Plan.allocation_size,
                    AGXW_DIRECT_BINDING_PAGE_SIZE,
                    &allocation_physical) != AGXW_BACKING_POOL_OK ||
                allocation_physical != allocation_physical_base)
                return STATUS_INVALID_ADDRESS;
            base_valid = TRUE;
        } else if (allocation_physical_base >
                       UINT64_MAX - page_allocation_offset ||
                   physical != allocation_physical_base +
                                   page_allocation_offset) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        if (physical <
                Adapter->BackingPoolPartition.vidmm_local_base ||
            agxw_backing_pool_local_physical(
                &Adapter->BackingPoolPartition,
                physical -
                    Adapter->BackingPoolPartition.vidmm_local_base,
                AGXW_DIRECT_BINDING_PAGE_SIZE,
                AGXW_DIRECT_BINDING_PAGE_SIZE, &physical) !=
                AGXW_BACKING_POOL_OK)
            return STATUS_INVALID_DEVICE_STATE;
        if (page_va >= last_page_va)
            break;
        if (page_va > UINT64_MAX - AGXW_DIRECT_BINDING_PAGE_SIZE)
            return STATUS_INVALID_ADDRESS;
        page_va += AGXW_DIRECT_BINDING_PAGE_SIZE;
    }

    {
        uint64_t completed = 0u;
        uint64_t physical = allocation_physical_base + allocation_offset;
        while (completed < fill_size) {
            AGXW_FILL_MDL storage;
            AGXW_CDD_MAPPED_SPAN span;
            SIZE_T requested = (SIZE_T)(fill_size - completed);
            RtlZeroMemory(&span, sizeof(span));
            status = AgxwMapFillWindowLocked(
                Adapter, allocation, physical + completed,
                requested, &storage, &span);
            if (!NT_SUCCESS(status))
                return status;
            if (allocation->Plan.cached != 0u)
                KeFlushIoBuffers(span.Mdl, TRUE, TRUE);
            KeMemoryBarrier();
            AgxwFillPatternBytes(span.Bytes, span.ByteCount, Fill->FillPattern, completed);
            if (allocation->Plan.cached != 0u)
                KeFlushIoBuffers(span.Mdl, FALSE, TRUE);
            else
                KeFlushWriteBuffer();
            KeMemoryBarrier();
            completed += span.ByteCount;
            AgxwCddUnmapSpan(NULL, &span);
        }
    }
    return STATUS_SUCCESS;
}

/* Part 3, the aperture VIRTUAL_TRANSFER and VIRTUAL_FILL (Paging.c,
 * AgxwVirtualApertureOpLocked): the CPU work on one 16 KiB frame that
 * Paging.c resolved through the paging process's tables and proved backed by
 * the aperture. Mapped as the local path maps a direct side
 * (AgxwMapPagingDirectPhysicalSpanLocked, the allocation's cache attribute),
 * with the same flushes. */
/* Part 8 (V6): the window reserved at adapter start for side Side (0 the
 * source, 1 the destination), G17 only; NULL maps as before. The frame copy
 * and fill run only under DeviceLock held exclusive (AgxwPagingLock), and
 * each unmaps before it returns, so a window is never mapped twice at once. */
static PVOID AgxwMemoryPagingFrameWindow(const AGXW_ADAPTER *Adapter, ULONG Side)
{
    if (Adapter == NULL || Side >= RTL_NUMBER_OF(Adapter->PagingFrameWindow) ||
        !AgxwUsesAgx3Backend(Adapter))
        return NULL;
    return Adapter->PagingFrameWindow[Side];
}

static NTSTATUS AgxwMemoryPagingFrameMapLocked(
    const AGXW_ALLOCATION *Allocation, uint64_t Physical, SIZE_T Offset,
    SIZE_T Bytes, BOOLEAN Write, PAGXW_CDD_ALIAS_MDL Storage,
    PAGXW_CDD_MAPPED_SPAN Span, PVOID Window)
{
    NTSTATUS status;

    if (Allocation == NULL || Physical == 0u ||
        (Physical & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u ||
        Offset > NTASI_AGX_UAT_PAGE_SIZE || Bytes == 0u ||
        Bytes > NTASI_AGX_UAT_PAGE_SIZE - Offset)
        return STATUS_INVALID_PARAMETER;
    status = AgxwMapPagingDirectPhysicalSpanLocked(
        Allocation, Physical + Offset, Bytes, Storage, Span, Window);
    if (!NT_SUCCESS(status))
        return status;
    if (Span->ByteCount < Bytes) {
        AgxwCddUnmapSpan(Storage, Span);
        return STATUS_INVALID_BUFFER_SIZE;
    }
    if (Allocation->Plan.cached != 0u)
        KeFlushIoBuffers(Span->Mdl, Write ? FALSE : TRUE, TRUE);
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static VOID AgxwMemoryPagingFrameUnmapLocked(
    const AGXW_ALLOCATION *Allocation, BOOLEAN Write,
    PAGXW_CDD_ALIAS_MDL Storage, PAGXW_CDD_MAPPED_SPAN Span)
{
    if (Write) {
        if (Allocation->Plan.cached != 0u)
            KeFlushIoBuffers(Span->Mdl, FALSE, TRUE);
        else
            KeFlushWriteBuffer();
        KeMemoryBarrier();
    }
    AgxwCddUnmapSpan(Storage, Span);
}

_Use_decl_annotations_
NTSTATUS AgxwMemoryPagingFrameCopyLocked(
    PAGXW_ADAPTER Adapter, HANDLE Allocation, uint64_t DestinationPhysical,
    uint64_t SourcePhysical, SIZE_T Offset, SIZE_T Bytes)
{
    const AGXW_ALLOCATION *allocation =
        AgxwAllocationFromDriverHandle(Allocation, Adapter);
    AGXW_CDD_ALIAS_MDL source_storage;
    AGXW_CDD_ALIAS_MDL destination_storage;
    AGXW_CDD_MAPPED_SPAN source_span;
    AGXW_CDD_MAPPED_SPAN destination_span;
    NTSTATUS status;

    if (allocation == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&source_storage, sizeof(source_storage));
    RtlZeroMemory(&destination_storage, sizeof(destination_storage));
    RtlZeroMemory(&source_span, sizeof(source_span));
    RtlZeroMemory(&destination_span, sizeof(destination_span));
    status = AgxwMemoryPagingFrameMapLocked(
        allocation, SourcePhysical, Offset, Bytes, FALSE, &source_storage, &source_span,
        AgxwMemoryPagingFrameWindow(Adapter, 0u));
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwMemoryPagingFrameMapLocked(
        allocation, DestinationPhysical, Offset, Bytes, TRUE,
        &destination_storage, &destination_span,
        AgxwMemoryPagingFrameWindow(Adapter, 1u));
    if (!NT_SUCCESS(status)) {
        AgxwMemoryPagingFrameUnmapLocked(allocation, FALSE, &source_storage, &source_span);
        return status;
    }
    RtlMoveMemory(destination_span.Bytes, source_span.Bytes, Bytes);
    KeMemoryBarrier();
    AgxwMemoryPagingFrameUnmapLocked(allocation, TRUE, &destination_storage, &destination_span);
    AgxwMemoryPagingFrameUnmapLocked(allocation, FALSE, &source_storage, &source_span);
    (VOID)InterlockedAdd64(&Adapter->PagingTransferBytes, (LONG64)Bytes);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwMemoryPagingFrameFillLocked(
    PAGXW_ADAPTER Adapter, HANDLE Allocation, uint64_t DestinationPhysical,
    SIZE_T Offset, SIZE_T Bytes, UINT Pattern, uint64_t PatternPhase)
{
    const AGXW_ALLOCATION *allocation =
        AgxwAllocationFromDriverHandle(Allocation, Adapter);
    AGXW_CDD_ALIAS_MDL storage;
    AGXW_CDD_MAPPED_SPAN span;
    NTSTATUS status;

    if (allocation == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&storage, sizeof(storage));
    RtlZeroMemory(&span, sizeof(span));
    status = AgxwMemoryPagingFrameMapLocked(
        allocation, DestinationPhysical, Offset, Bytes, TRUE, &storage, &span,
        AgxwMemoryPagingFrameWindow(Adapter, 1u));
    if (!NT_SUCCESS(status))
        return status;
    AgxwFillPatternBytes(span.Bytes, Bytes, Pattern, PatternPhase);
    KeMemoryBarrier();
    AgxwMemoryPagingFrameUnmapLocked(allocation, TRUE, &storage, &span);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwCddCopyRowLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION *Source, uint64_t SourceApertureOffset,
    uint64_t SourceOffset,
    const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, uint64_t DestinationOffset,
    SIZE_T ByteCount)
{
    SIZE_T copied = 0u;

    while (copied < ByteCount) {
        AGXW_CDD_ALIAS_MDL source_storage;
        AGXW_CDD_ALIAS_MDL destination_storage;
        AGXW_CDD_MAPPED_SPAN source_span;
        AGXW_CDD_MAPPED_SPAN destination_span;
        SIZE_T chunk = ByteCount - copied;
        NTSTATUS status;

        RtlZeroMemory(&source_storage, sizeof(source_storage));
        RtlZeroMemory(&destination_storage, sizeof(destination_storage));
        RtlZeroMemory(&source_span, sizeof(source_span));
        RtlZeroMemory(&destination_span, sizeof(destination_span));
        status = AgxwCddMapSpanLocked(
            Adapter, Source, SourceApertureOffset,
            SourceOffset + copied, chunk, &source_storage, &source_span);
        if (!NT_SUCCESS(status))
            return status;
        status = AgxwCddMapSpanLocked(
            Adapter, Destination, DestinationApertureOffset,
            DestinationOffset + copied, chunk,
            &destination_storage, &destination_span);
        if (!NT_SUCCESS(status)) {
            AgxwCddUnmapSpan(&source_storage, &source_span);
            return status;
        }
        if (chunk > source_span.ByteCount)
            chunk = source_span.ByteCount;
        if (chunk > destination_span.ByteCount)
            chunk = destination_span.ByteCount;
        if (chunk == 0u) {
            AgxwCddUnmapSpan(
                &destination_storage, &destination_span);
            AgxwCddUnmapSpan(&source_storage, &source_span);
            return STATUS_INVALID_BUFFER_SIZE;
        }
        /* CLEAN THEN INVALIDATE, because this source was written by the GPU.
         *
         * KeFlushIoBuffers' second argument is ReadOperation: FALSE cleans CPU
         * writes out before a device READ, TRUE invalidates CPU state so the
         * CPU can see what the device WROTE. A CDD blt copies a surface the GPU
         * just rendered, so the CPU is the reader and only the invalidate can
         * discard stale lines. Cleaning alone leaves them, and the copy
         * faithfully propagates whatever the CPU already had cached.
         *
         * Measured 0.1.775 on the boot spinner: CDD_PRESENT entry=47 blt=47
         * accepted=47 executed=47 failures=0 with CDD_COPY_SOURCE byte_or=0x00
         * over every sampled chunk -- 47 successful copies of nothing.
         *
         * The clean is KEPT and ordered first rather than replaced. Invalidate
         * alone would discard any genuinely pending CPU write to this source;
         * clean-then-invalidate is correct whichever side wrote it last. */
        KeFlushIoBuffers(source_span.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(source_span.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(destination_span.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(destination_span.Bytes, source_span.Bytes, chunk);
        if (AgxwDiagnosticsCaptureEnabled(Adapter)) {
            /* Sample what we just READ.  Bounded to a few words per chunk,
             * but it is telemetry, so it stops when diagnostics do. */
            const UCHAR *probe = (const UCHAR *)source_span.Bytes;
            SIZE_T probe_index;
            ULONG probe_or = 0u;

            for (probe_index = 0u; probe_index < 64u &&
                 probe_index < chunk; probe_index++)
                probe_or |= probe[probe_index];
            if (chunk > 128u) {
                for (probe_index = chunk / 2u;
                     probe_index < (chunk / 2u) + 64u &&
                     probe_index < chunk; probe_index++)
                    probe_or |= probe[probe_index];
            }
            (VOID)InterlockedOr(&Adapter->CddCopySourceByteOr,
                                (LONG)probe_or);
            (VOID)InterlockedIncrement(&Adapter->CddCopySourceChunks);
            if (probe_or != 0u) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddCopySourceNonZeroChunks);
            }
        }
        KeFlushIoBuffers(destination_span.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwCddUnmapSpan(&destination_storage, &destination_span);
        AgxwCddUnmapSpan(&source_storage, &source_span);
        copied += chunk;
    }
    return STATUS_SUCCESS;
}

/* Copy one row from a source that lives only at a GPU virtual address.
 *
 * The GDI context declares Caps.NoPatchingRequired, so dxgkrnl addresses the
 * CDD blit source by GPU VA and never maps it into the aperture segment. The
 * aperture ledger therefore cannot describe it, and neither can the shadow
 * fallback, whose per-page invariants only hold for an allocation the GPU page
 * tables actually reference. The destination primary IS aperture-mapped, so
 * this walks the source through the UAT and writes the destination with the
 * same bounded span mapper every other row copy uses. */
static NTSTATUS AgxwCddCopyRowFromGpuVaLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *CopySource,
    uint64_t SourceVirtualAddress, uint64_t SourceOffset,
    const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, uint64_t DestinationOffset,
    SIZE_T ByteCount, uint64_t *FailureVa)
{
    SIZE_T completed = 0u;

    if (Adapter == NULL || CopySource == NULL || Destination == NULL ||
        SourceVirtualAddress == 0u || ByteCount == 0u)
        return STATUS_INVALID_PARAMETER;
    if (SourceOffset > UINT64_MAX - SourceVirtualAddress ||
        (uint64_t)ByteCount >
            UINT64_MAX - (SourceVirtualAddress + SourceOffset))
        return STATUS_INTEGER_OVERFLOW;

    while (completed < ByteCount) {
        AGXW_CDD_ALIAS_MDL destination_storage;
        AGXW_CDD_MAPPED_SPAN destination_span;
        SIZE_T requested = ByteCount - completed;
        NTSTATUS status;
        int result;

        RtlZeroMemory(&destination_storage, sizeof(destination_storage));
        RtlZeroMemory(&destination_span, sizeof(destination_span));
        status = AgxwCddMapSpanLocked(
            Adapter, Destination, DestinationApertureOffset,
            DestinationOffset + completed, requested,
            &destination_storage, &destination_span);
        if (!NT_SUCCESS(status))
            return status;
        if (destination_span.ByteCount == 0u) {
            AgxwCddUnmapSpan(&destination_storage, &destination_span);
            return STATUS_INVALID_BUFFER_SIZE;
        }
        KeFlushIoBuffers(destination_span.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        result = agxw_dma_copy_from_gpu(
            CopySource,
            SourceVirtualAddress + SourceOffset + (uint64_t)completed,
            destination_span.Bytes, destination_span.ByteCount,
            FailureVa);
        KeFlushIoBuffers(destination_span.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwCddUnmapSpan(&destination_storage, &destination_span);
        if (result != AGXW_DMA_COPY_OK)
            return STATUS_DEVICE_DATA_ERROR;
        completed += destination_span.ByteCount;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwCddFillRowLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, uint64_t DestinationOffset,
    SIZE_T PixelCount, UINT Color)
{
    SIZE_T completed = 0u;

    while (completed < PixelCount) {
        AGXW_CDD_ALIAS_MDL destination_storage;
        AGXW_CDD_MAPPED_SPAN destination_span;
        SIZE_T requested_pixels = PixelCount - completed;
        SIZE_T mapped_pixels;
        SIZE_T index;
        NTSTATUS status;

        RtlZeroMemory(&destination_storage, sizeof(destination_storage));
        RtlZeroMemory(&destination_span, sizeof(destination_span));
        if (requested_pixels > MAXSIZE_T / sizeof(UINT32))
            return STATUS_INTEGER_OVERFLOW;
        status = AgxwCddMapSpanLocked(
            Adapter, Destination, DestinationApertureOffset,
            DestinationOffset + completed * sizeof(UINT32),
            requested_pixels * sizeof(UINT32),
            &destination_storage, &destination_span);
        if (!NT_SUCCESS(status))
            return status;
        mapped_pixels = destination_span.ByteCount / sizeof(UINT32);
        if (mapped_pixels == 0u) {
            AgxwCddUnmapSpan(
                &destination_storage, &destination_span);
            return STATUS_INVALID_BUFFER_SIZE;
        }
        KeFlushIoBuffers(destination_span.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        for (index = 0u; index < mapped_pixels; index++)
            ((UINT32 *)destination_span.Bytes)[index] = (UINT32)Color;
        KeFlushIoBuffers(destination_span.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwCddUnmapSpan(&destination_storage, &destination_span);
        completed += mapped_pixels;
    }
    return STATUS_SUCCESS;
}

/* No mapping is created at the scheduler boundary.  The complete fallback
 * ledger was preflighted before the first row; address each retained 16-KiB
 * alias/backing pair directly and mirror destination bytes into both views.
 * VidMm/CDD observes Alias while AGX/DCP scans Backing.  gpu_dirty==0 and a
 * zero writer count make Alias authoritative for every source byte. */
static NTSTATUS AgxwCddCopyFallbackRowLocked(
    const AGXW_ALLOCATION *Source, uint64_t SourceOffset,
    const AGXW_ALLOCATION *Destination, uint64_t DestinationOffset,
    SIZE_T ByteCount)
{
    SIZE_T copied = 0u;
    PAGXW_ADAPTER adapter;

    if (Source == NULL || Destination == NULL || ByteCount == 0u ||
        Source->Adapter == NULL || Source->Adapter != Destination->Adapter ||
        Source->FallbackRecords == NULL ||
        Destination->FallbackRecords == NULL ||
        SourceOffset >= Source->Plan.allocation_size ||
        DestinationOffset >= Destination->Plan.allocation_size ||
        (uint64_t)ByteCount >
            Source->Plan.allocation_size - SourceOffset ||
        (uint64_t)ByteCount >
            Destination->Plan.allocation_size - DestinationOffset) {
        if (Source != NULL && Source->Adapter != NULL)
            (VOID)InterlockedIncrement(
                &Source->Adapter->CddFallbackRowBadParam);
        return STATUS_INVALID_PARAMETER;
    }
    /* allocation_size is the GPU-visible size and is NOT a bound on the
     * shadow record array: a surface can be larger than the pages that were
     * shadowed for it.  Indexing FallbackRecords[] off the byte offset alone
     * -- which is what this loop used to do -- reads past the array and then
     * dereferences whatever it finds as an MDL.  The GPU-VA sibling already
     * checks ShadowPageCount per iteration; this one never did. */
    if ((SourceOffset + ByteCount + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
            NTASI_AGX_BO_UAT_PAGE_SIZE > Source->ShadowPageCount ||
        (DestinationOffset + ByteCount + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
            NTASI_AGX_BO_UAT_PAGE_SIZE > Destination->ShadowPageCount) {
        if (Source->Adapter != NULL)
            (VOID)InterlockedIncrement(
                &Source->Adapter->CddFallbackRowBadAddress);
        return STATUS_INVALID_ADDRESS;
    }
    adapter = Source->Adapter;
    while (copied < ByteCount) {
        uint64_t source_position = SourceOffset + copied;
        uint64_t destination_position = DestinationOffset + copied;
        SIZE_T source_page = (SIZE_T)(
            source_position / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T destination_page = (SIZE_T)(
            destination_position / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T source_page_offset = (SIZE_T)(
            source_position & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
        SIZE_T destination_page_offset = (SIZE_T)(
            destination_position & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
        SIZE_T chunk = ByteCount - copied;
        PAGXW_ALLOCATION_FALLBACK_RECORD source_record =
            &Source->FallbackRecords[source_page];
        PAGXW_ALLOCATION_FALLBACK_RECORD destination_record =
            &Destination->FallbackRecords[destination_page];
        PVOID source_mapping;
        PVOID destination_mapping;

        if (chunk > NTASI_AGX_BO_UAT_PAGE_SIZE - source_page_offset)
            chunk = NTASI_AGX_BO_UAT_PAGE_SIZE - source_page_offset;
        if (chunk > NTASI_AGX_BO_UAT_PAGE_SIZE - destination_page_offset)
            chunk = NTASI_AGX_BO_UAT_PAGE_SIZE - destination_page_offset;
        source_mapping = AgxwMemorySourceAliasMapLocked(
            adapter, &source_record->Alias, 0u);
        if (source_mapping == NULL) {
            AgxwCddNoteAliasMapFail(
                adapter, source_page, AGXW_CDD_ALIAS_SITE_ROW_SOURCE);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        destination_mapping = AgxwMemorySourceAliasMapLocked(
            adapter, &destination_record->Alias, 1u);
        if (destination_mapping == NULL) {
            AgxwCddNoteAliasMapFail(
                adapter, destination_page, AGXW_CDD_ALIAS_SITE_ROW_DEST);
            AgxwMemorySourceAliasUnmapLocked(
                adapter, &source_record->Alias, source_mapping, 0u);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        /* CLEAN THEN INVALIDATE, because this source was written by the GPU.
         *
         * KeFlushIoBuffers' second argument is ReadOperation: FALSE cleans CPU
         * writes out before a device READ, TRUE invalidates CPU state so the
         * CPU can see what the device WROTE. A CDD blt copies a surface the GPU
         * just rendered, so the CPU is the reader and only the invalidate can
         * discard stale lines. Cleaning alone leaves them, and the copy
         * faithfully propagates whatever the CPU already had cached.
         *
         * Measured 0.1.775 on the boot spinner: CDD_PRESENT entry=47 blt=47
         * accepted=47 executed=47 failures=0 with CDD_COPY_SOURCE byte_or=0x00
         * over every sampled chunk -- 47 successful copies of nothing.
         *
         * The clean is KEPT and ordered first rather than replaced. Invalidate
         * alone would discard any genuinely pending CPU write to this source;
         * clean-then-invalidate is correct whichever side wrote it last. */
        KeFlushIoBuffers(source_record->Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(source_record->Alias.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(destination_record->Alias.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(destination_record->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        /* Sample what this route actually moves.
         *
         * The existing content probe lives in the GPU-VA sibling, so once the
         * source is routed here CDD_VA_CONTENT and ALIAS_VS_MIRROR both read
         * 0/0 and say NOTHING -- "still black" then becomes an absence of
         * measurement rather than a measurement of absence.  Reuse the same
         * counters (the probe prints them as CDD_VA_CONTENT) so this route is
         * not blind.  Bounded by the same budget, and it ORs the bytes we are
         * about to copy, i.e. the compositor's own pixels. */
        if (adapter != NULL &&
            InterlockedCompareExchange(
                &adapter->CddVaCopyPagesCopied, 0, 0) <
                AGXW_CDD_VA_CONTENT_PROBE_PAGES) {
            const UCHAR *probe_bytes =
                (const PUCHAR)source_mapping + source_page_offset;
            ULONG probe_or = 0u;
            SIZE_T probe_index;

            /* FULL byte-OR.  Never stride here -- measured, twice:
             *
             *   full OR (0.1.551, two boots)  0xff, 2322/4096 and 2150/4096
             *   256-byte stride (0.1.552/553) 0x00,    0/2868 and    0/3844
             *
             * Same buffer, same route: the stride reports a flat black
             * desktop where the full OR reports content on half the pages.
             * Compositor content is sparse WITHIN a 16 KiB chunk, so "BGRA
             * is never a single isolated non-zero byte in a span" -- which is
             * what the stride was justified with -- is simply false.
             *
             * The stride's other justification is dead too: it was believed
             * that ORing every byte cost 4% -> 20% present failures.  The
             * CHEAPER probe then measured 37%.  Probe cost is not what varies
             * the failure rate; that remains unexplained, and cheapening this
             * loop buys nothing but a false negative on the one question the
             * probe exists to answer. */
            for (probe_index = 0u; probe_index < chunk; probe_index++)
                probe_or |= probe_bytes[probe_index];
            (VOID)InterlockedOr(&adapter->CddVaCopyByteOr, (LONG)probe_or);
            (VOID)InterlockedIncrement(&adapter->CddVaCopyPagesCopied);
            if (probe_or != 0u) {
                (VOID)InterlockedIncrement(
                    &adapter->CddVaCopyNonZeroPages);
                (VOID)InterlockedCompareExchange(
                    &adapter->CddVaCopyFirstNonZeroOffset,
                    (LONG)(uint32_t)destination_position, 0);
            }
        }
        RtlCopyMemory(
            (PUCHAR)destination_mapping +
                destination_page_offset,
            (const PUCHAR)source_mapping +
                source_page_offset,
            chunk);
        RtlCopyMemory(
            (PUCHAR)destination_record->Backing.CpuAddress +
                destination_page_offset,
            (const PUCHAR)source_mapping +
                source_page_offset,
            chunk);
        KeFlushIoBuffers(destination_record->Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(destination_record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwMemorySourceAliasUnmapLocked(
            adapter, &destination_record->Alias, destination_mapping, 1u);
        AgxwMemorySourceAliasUnmapLocked(
            adapter, &source_record->Alias, source_mapping, 0u);
        copied += chunk;
    }
    return STATUS_SUCCESS;
}

/* GPU-VA source into a fallback-backed destination.
 *
 * This is the combination the CDD blit actually presents on this target: the
 * source exists only at a GPU virtual address (dxgkrnl never placed it in a
 * segment), and the primary is served by its shadow records rather than an
 * aperture mapping.  Read straight into the alias mapping, then mirror into the
 * backing page exactly as the fill path does, so both views of the primary stay
 * identical. */
static NTSTATUS AgxwCddCopyFallbackRowFromGpuVaLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *CopySource,
    uint64_t SourceVirtualAddress, uint64_t SourceOffset,
    const AGXW_ALLOCATION *Source,
    const AGXW_ALLOCATION *Destination, uint64_t DestinationOffset,
    SIZE_T ByteCount, uint64_t *FailureVa)
{
    SIZE_T completed = 0u;

    if (Adapter == NULL || CopySource == NULL || Destination == NULL ||
        Destination->FallbackRecords == NULL ||
        SourceVirtualAddress == 0u || ByteCount == 0u ||
        DestinationOffset >= Destination->Plan.allocation_size ||
        (uint64_t)ByteCount >
            Destination->Plan.allocation_size - DestinationOffset ||
        SourceOffset > UINT64_MAX - SourceVirtualAddress ||
        (uint64_t)ByteCount >
            UINT64_MAX - (SourceVirtualAddress + SourceOffset)) {
        return STATUS_INVALID_PARAMETER;
    }

    while (completed < ByteCount) {
        uint64_t position = DestinationOffset + (uint64_t)completed;
        SIZE_T page_index =
            (SIZE_T)(position / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T page_offset =
            (SIZE_T)(position & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
        SIZE_T chunk = (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE - page_offset;
        PAGXW_ALLOCATION_FALLBACK_RECORD record;
        PVOID mapping;
        int result;

        if (page_index >= Destination->ShadowPageCount)
            return STATUS_INVALID_ADDRESS;
        if (chunk > ByteCount - completed)
            chunk = ByteCount - completed;
        record = &Destination->FallbackRecords[page_index];
        if (record->Alias.Mdl == NULL || record->Backing.Mdl == NULL ||
            record->Backing.CpuAddress == NULL)
            return STATUS_INVALID_DEVICE_STATE;
        mapping = AgxwMemorySourceAliasMapLocked(
            Adapter, &record->Alias, 0u);
        if (mapping == NULL) {
            AgxwCddNoteAliasMapFail(
                Adapter, page_index, AGXW_CDD_ALIAS_SITE_ROWVA_DEST);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        KeFlushIoBuffers(record->Alias.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(record->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        result = agxw_dma_copy_from_gpu(
            CopySource,
            SourceVirtualAddress + SourceOffset + (uint64_t)completed,
            (PUCHAR)mapping + page_offset, chunk, FailureVa);
        if (result == AGXW_DMA_COPY_OK) {
            const UCHAR *bytes = (const UCHAR *)mapping + page_offset;
            ULONG acc = 0u;
            SIZE_T scan;

            /* OR every byte we just pulled in.  A whole-surface copy that
             * reports success and still paints black is ambiguous: the source
             * may be blank, or we may be reading the wrong pages.  This says
             * which, without another build.
             *
             * Bounded to the first pages of the session: the question it
             * answers is answered once, and re-reading every byte of every
             * present for the life of the adapter doubles the cost of the
             * only remaining per-frame copy on the display path. */
            if (InterlockedCompareExchange(
                    &Adapter->CddVaCopyPagesCopied, 0, 0) <
                AGXW_CDD_VA_CONTENT_PROBE_PAGES) {
                for (scan = 0u; scan < chunk; scan++)
                    acc |= bytes[scan];
            }
            if (acc != 0u) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddVaCopyNonZeroPages);
                (VOID)InterlockedCompareExchange(
                    &Adapter->CddVaCopyFirstNonZeroOffset,
                    (LONG)(uint32_t)(DestinationOffset +
                                     (uint64_t)completed),
                    0);
            }
            (VOID)InterlockedOr(&Adapter->CddVaCopyByteOr, (LONG)acc);
            (VOID)InterlockedIncrement(&Adapter->CddVaCopyPagesCopied);
            /* Read the SAME bytes through the SOURCE allocation's live VidMm
             * alias and publish them beside the GPU-VA result.  This is the
             * one comparison that separates the only two explanations for a
             * faithful blit of an all-zero surface, which cost this project
             * several sessions of guessing:
             *
             *   alias != 0 while CDD_VA_CONTENT == 0  -> the compositor DID
             *      draw and the UAT walk resolves different pages (shadow
             *      desync); fix the source resolve, not the compositor.
             *   alias == 0 and CDD_VA_CONTENT == 0    -> nothing was drawn;
             *      the display path is innocent, look upstream at rendering.
             *
             * Bounded by the same probe budget as the GPU-VA sample so it
             * cannot cost a frame once the question is answered.  Reported as
             * ALIAS_VS_MIRROR alias_byte_or / alias_nonzero, which until now
             * never sampled on this route (0/0). */
            /* NOT gated by the probe budget: the budget bounds the
             * diagnostic OR-scan only.  An earlier revision put the copy
             * itself behind it, which would have corrected exactly the first
             * AGXW_CDD_VA_CONTENT_PROBE_PAGES chunks of a session and then
             * silently reverted to the stale view -- a fix that measures as
             * working and then stops. */
            if (Source != NULL && Source->FallbackRecords != NULL) {
                uint64_t source_position = SourceOffset + (uint64_t)completed;
                SIZE_T source_index =
                    (SIZE_T)(source_position / NTASI_AGX_BO_UAT_PAGE_SIZE);
                SIZE_T source_page_offset =
                    (SIZE_T)(source_position &
                             (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));

                if (source_index < Source->ShadowPageCount) {
                    PAGXW_ALLOCATION_FALLBACK_RECORD source_record =
                        &Source->FallbackRecords[source_index];

                    /* Attempt the map only for a BOUND alias (the same
                     * precondition the map itself enforces).  An unbound
                     * record's map was guaranteed NULL, so attempting it
                     * only buried real site-3 failures under benign noise --
                     * measured 0.1.603: ALIAS_MAP_NULL_UNBOUND=404, all of
                     * them this probe skipping unbound pages whose walk
                     * bytes are already the live direct-leaf pages.  The
                     * skip semantics are identical; the counter now stays
                     * zero unless something is actually wrong. */
                    if (source_record->Alias.Mdl != NULL &&
                        (source_record->Alias.Mdl->MdlFlags &
                         MDL_PAGES_LOCKED) != 0) {
                        /* Bounded slot-1 window, NOT
                         * MmGetSystemAddressForMdlSafe: the "safe" call
                         * attaches a PERMANENT system mapping to the record's
                         * MDL (MDL_MAPPED_TO_SYSTEM_VA survives every later
                         * rebind, whose PFN rewrite then leaves the cached
                         * MappedSystemVa pointing at the OLD pages), and a
                         * record MDL carrying a live system mapping is the
                         * one in-source state that can make the reserved-
                         * window map of that same MDL refuse.  Slot 1 is free
                         * on this route (slot 0 holds the destination).  A
                         * NULL here skips the overwrite exactly as a NULL
                         * from the old call did -- the DMA bytes stand -- but
                         * is now counted and located. */
                        PVOID alias_probe_mapping =
                            AgxwMemorySourceAliasMapLocked(
                                Adapter, &source_record->Alias, 1u);
                        PUCHAR alias_bytes = (PUCHAR)alias_probe_mapping;

                        if (alias_bytes == NULL) {
                            AgxwCddNoteAliasMapFail(
                                Adapter, source_index,
                                AGXW_CDD_ALIAS_SITE_ROWVA_SRCPROBE);
                        }
                        if (alias_bytes != NULL) {
                            ULONG alias_or = 0u;
                            SIZE_T alias_scan;
                            SIZE_T alias_span = chunk;

                            if (source_page_offset + alias_span >
                                NTASI_AGX_BO_UAT_PAGE_SIZE) {
                                alias_span = NTASI_AGX_BO_UAT_PAGE_SIZE -
                                             source_page_offset;
                            }
                            /* alias_or drives the COPY, so it must be
                             * computed every time -- only the diagnostic
                             * counters are budgeted. An earlier revision left
                             * this inside the budget, which would have stopped
                             * correcting after the first
                             * AGXW_CDD_VA_CONTENT_PROBE_PAGES chunks. */
                            for (alias_scan = 0u; alias_scan < alias_span;
                                 alias_scan++) {
                                alias_or |=
                                    alias_bytes[source_page_offset +
                                                alias_scan];
                            }
                            /* alias_or itself is load-bearing below (the
                             * copy USES the alias when it holds content), so
                             * only the census stores are gated here. */
                            if (AgxwDiagnosticsCountersEnabled(Adapter) &&
                                InterlockedCompareExchange(
                                    &Adapter->AliasPagesSampled, 0, 0) <
                                AGXW_CDD_VA_CONTENT_PROBE_PAGES) {
                                (VOID)InterlockedOr(
                                    &Adapter->AliasByteOr, (LONG)alias_or);
                                (VOID)InterlockedIncrement(
                                    &Adapter->AliasPagesSampled);
                                if (alias_or != 0u) {
                                    (VOID)InterlockedIncrement(
                                        &Adapter->AliasPagesNonZero);
                                }
                            }
                            /* USE the alias when it holds content.
                             *
                             * CDD authors this surface with the CPU and the VA
                             * route reads PHYSICAL memory, so it misses dirty
                             * write-back lines -- the call site in
                             * AppleAgxWddmSubmit.c says exactly this and gates
                             * an IPI drain (AgxwCddIpiDrain) on it. Even with
                             * that drain ENABLED the VA read still returns
                             * zeros while the allocation's own alias is full:
                             *
                             *   ALIAS_VS_MIRROR alias_byte_or=0xff 4096/4096
                             *   CDD_VA_CONTENT  byte_or=0x00 0/6524
                             *
                             * reproduced across two boots, both with DWM
                             * confirmed compositing ON THE GPU. (Earlier boots
                             * that sampled an EMPTY alias were boots where the
                             * zeroed Vulkan ICD had silently put DWM on WARP,
                             * so nothing was drawn at all -- that is why an
                             * earlier attempt at this copy appeared to fail.)
                             *
                             * Only overwrite when the alias actually has
                             * content: a blank alias must never clobber a DMA
                             * result that did read something. */
                            if (alias_or != 0u) {
                                RtlCopyMemory(
                                    (PUCHAR)mapping + page_offset,
                                    alias_bytes + source_page_offset,
                                    alias_span);
                            }
                        }
                        if (alias_probe_mapping != NULL) {
                            AgxwMemorySourceAliasUnmapLocked(
                                Adapter, &source_record->Alias,
                                alias_probe_mapping, 1u);
                        }
                    }
                }
            }
            RtlCopyMemory(
                (PUCHAR)record->Backing.CpuAddress + page_offset,
                (PUCHAR)mapping + page_offset, chunk);
        }
        KeFlushIoBuffers(record->Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwMemorySourceAliasUnmapLocked(
            Adapter, &record->Alias, mapping, 0u);
        if (result != AGXW_DMA_COPY_OK)
            return STATUS_DEVICE_DATA_ERROR;
        completed += chunk;
    }
    return STATUS_SUCCESS;
}

/* Does this SOURCE page have a live, bound alias to consult?  Mirrors the
 * exact precondition AgxwMemorySourceAliasMapLocked enforces (an MDL with
 * MDL_PAGES_LOCKED, which AgxwMemorySourceAliasBind alone sets), so a TRUE
 * here that still fails to map is a real fault, never an unbound page. */
static BOOLEAN AgxwCddSourceAliasBound(
    const AGXW_ALLOCATION *Source, SIZE_T PageIndex)
{
    const AGXW_ALLOCATION_FALLBACK_RECORD *record;

    if (Source == NULL || Source->FallbackRecords == NULL ||
        PageIndex >= Source->ShadowPageCount)
        return FALSE;
    record = &Source->FallbackRecords[PageIndex];
    return record->Alias.Mdl != NULL &&
           (record->Alias.Mdl->MdlFlags & MDL_PAGES_LOCKED) != 0;
}

/* Exact "does this span hold any non-zero byte" test, early-exit.  Used for
 * per-page content authority: it is NOT a sampling stride (those were measured
 * to false-negative on sparse compositor content); the early exit merely stops
 * at the first non-zero byte, which for BGRA desktop content is typically
 * within the first pixel. */
static BOOLEAN AgxwCddSpanHasContent(const VOID *Bytes, SIZE_T Length)
{
    const UCHAR *bytes = (const UCHAR *)Bytes;
    SIZE_T index;

    for (index = 0u; index < Length; index++) {
        if (bytes[index] != 0u)
            return TRUE;
    }
    return FALSE;
}

static NTSTATUS AgxwCddCopyMappedRectRowsFromGpuVaLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *CopySource,
    uint64_t SourceVirtualAddress, uint64_t SourceOffset,
    uint64_t SourcePitch, const AGXW_ALLOCATION *Source,
    PUCHAR DestinationMapping, PUCHAR BackingMapping,
    uint64_t DestinationPageBase, uint64_t DestinationOffset,
    uint64_t DestinationPitch, SIZE_T RowBytes, UINT RowCount,
    uint64_t *FailureVa)
{
    LARGE_INTEGER frequency;
    LARGE_INTEGER start;
    UINT row;

    if (Adapter == NULL || CopySource == NULL || Source == NULL ||
        DestinationMapping == NULL || SourceVirtualAddress == 0u ||
        RowBytes == 0u || RowCount == 0u ||
        DestinationOffset < DestinationPageBase)
        return STATUS_INVALID_PARAMETER;
    start = KeQueryPerformanceCounter(&frequency);
    if (start.QuadPart < 0 || frequency.QuadPart <= 0)
        return STATUS_DEVICE_NOT_READY;

    for (row = 0u; row < RowCount; row++) {
        uint64_t source_row = SourceOffset + (uint64_t)row * SourcePitch;
        uint64_t destination_row =
            DestinationOffset + (uint64_t)row * DestinationPitch;
        SIZE_T destination_relative = (SIZE_T)(
            destination_row - DestinationPageBase);
        PUCHAR destination_bytes =
            DestinationMapping + destination_relative;
        SIZE_T alias_done = 0u;
        int copy_result;

        copy_result = agxw_dma_copy_from_gpu(
            CopySource, SourceVirtualAddress + source_row,
            destination_bytes, RowBytes, FailureVa);
        if (copy_result != AGXW_DMA_COPY_OK)
            return STATUS_DEVICE_DATA_ERROR;

        while (alias_done < RowBytes) {
            uint64_t source_position = source_row + (uint64_t)alias_done;
            SIZE_T source_index = (SIZE_T)(
                source_position / NTASI_AGX_BO_UAT_PAGE_SIZE);
            SIZE_T source_page_offset = (SIZE_T)(
                source_position & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
            SIZE_T chunk =
                (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE - source_page_offset;

            if (chunk > RowBytes - alias_done)
                chunk = RowBytes - alias_done;
            if (AgxwCddSourceAliasBound(Source, source_index)) {
                PAGXW_ALLOCATION_FALLBACK_RECORD source_record =
                    &Source->FallbackRecords[source_index];
                PVOID alias_mapping = AgxwMemorySourceAliasMapLocked(
                    Adapter, &source_record->Alias, 1u);
                const UCHAR *alias_bytes;

                if (alias_mapping == NULL) {
                    AgxwCddNoteAliasMapFail(
                        Adapter, source_index,
                        AGXW_CDD_ALIAS_SITE_ROWVA_SRCPROBE);
                    return STATUS_INSUFFICIENT_RESOURCES;
                }
                alias_bytes =
                    (const UCHAR *)alias_mapping + source_page_offset;
                if (AgxwCddSpanHasContent(alias_bytes, chunk)) {
                    RtlCopyMemory(
                        destination_bytes + alias_done,
                        alias_bytes, chunk);
                }
                AgxwMemorySourceAliasUnmapLocked(
                    Adapter, &source_record->Alias,
                    alias_mapping, 1u);
            }
            alias_done += chunk;
        }

        if (AgxwDiagnosticsCountersEnabled(Adapter) &&
            InterlockedCompareExchange(
                &Adapter->CddVaCopyPagesCopied, 0, 0) <
                AGXW_CDD_VA_CONTENT_PROBE_PAGES) {
            ULONG acc = 0u;
            SIZE_T scan;

            for (scan = 0u; scan < RowBytes; scan++)
                acc |= destination_bytes[scan];
            (VOID)InterlockedOr(&Adapter->CddVaCopyByteOr, (LONG)acc);
            (VOID)InterlockedIncrement(&Adapter->CddVaCopyPagesCopied);
            if (acc != 0u) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddVaCopyNonZeroPages);
                (VOID)InterlockedCompareExchange(
                    &Adapter->CddVaCopyFirstNonZeroOffset,
                    (LONG)(uint32_t)destination_row, 0);
            }
        }
        if (BackingMapping != NULL) {
            RtlCopyMemory(
                BackingMapping + destination_relative,
                destination_bytes, RowBytes);
        }

        if (row + 1u < RowCount) {
            LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);

            if (now.QuadPart < 0 ||
                agxw_cdd_qpc_budget_expired(
                    (uint64_t)start.QuadPart, (uint64_t)now.QuadPart,
                    (uint64_t)frequency.QuadPart,
                    AGXW_CDD_COPY_LOCK_BUDGET_US) != 0)
                return STATUS_IO_TIMEOUT;
        }
    }
    return STATUS_SUCCESS;
}

/* Copy one strided GPU-VA dirty rectangle through a single destination batch
 * mapping.  The live 0.1.676 transition was 81x84 pixels: the old row helper
 * would map/unmap the destination 84 times (and conservatively estimated 168
 * total mappings), while the bounding span is only 62 native pages and fits
 * in the adapter-lifetime batch window.  Map that span once, update only the
 * row bytes, mirror those exact bytes into the scanout backing, then unmap.
 *
 * Source authority remains identical to the proven row/linear paths: the UAT
 * walk supplies the initial bytes and a nonblank bound VidMm alias overrides
 * them.  Blank aliases never erase nonblank GPU bytes.  The portable planner
 * bounds both the destination span and every possible source-alias map before
 * the first write; a QPC deadline is checked between rows so this transition
 * cannot recreate an unbounded DeviceLock residency. */
static NTSTATUS AgxwCddCopyFallbackRectFromGpuVaLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *CopySource,
    uint64_t SourceVirtualAddress, uint64_t SourceOffset,
    uint64_t SourcePitch, const AGXW_ALLOCATION *Source,
    const AGXW_ALLOCATION *Destination, uint64_t DestinationOffset,
    uint64_t DestinationPitch, SIZE_T RowBytes, UINT RowCount,
    uint64_t *FailureVa)
{
    struct agxw_cdd_rect_plan plan;
    AGXW_SOURCE_ALIAS_BATCH batch;
    SIZE_T destination_start_index;
    SIZE_T destination_limit_index;
    uint64_t source_span_bytes;
    uint64_t destination_mapped_bytes;
    BOOLEAN batch_usable = TRUE;
    SIZE_T run;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || CopySource == NULL || Source == NULL ||
        Destination == NULL || Destination->FallbackRecords == NULL ||
        SourceVirtualAddress == 0u || RowBytes == 0u || RowCount == 0u ||
        SourceOffset >= Source->Plan.allocation_size ||
        DestinationOffset >= Destination->Plan.allocation_size ||
        agxw_cdd_rect_plan(
            SourceOffset, SourcePitch, DestinationOffset,
            DestinationPitch, (uint64_t)RowBytes, (uint32_t)RowCount,
            &plan) != 0) {
        return STATUS_NOT_SUPPORTED;
    }
    source_span_bytes =
        (uint64_t)(RowCount - 1u) * SourcePitch + (uint64_t)RowBytes;
    destination_mapped_bytes =
        (uint64_t)plan.destination_page_count *
        NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (plan.destination_page_base > Destination->Plan.allocation_size ||
        destination_mapped_bytes >
            Destination->Plan.allocation_size -
            plan.destination_page_base) {
        return STATUS_INVALID_ADDRESS;
    }
    if (plan.destination_span_bytes >
            Destination->Plan.allocation_size - DestinationOffset ||
        source_span_bytes > Source->Plan.allocation_size - SourceOffset ||
        SourceVirtualAddress > UINT64_MAX - SourceOffset ||
        source_span_bytes >
            UINT64_MAX - (SourceVirtualAddress + SourceOffset)) {
        return STATUS_INVALID_ADDRESS;
    }

    destination_start_index = (SIZE_T)(
        plan.destination_page_base / NTASI_AGX_BO_UAT_PAGE_SIZE);
    if (destination_start_index > Destination->ShadowPageCount ||
        (SIZE_T)plan.destination_page_count >
        Destination->ShadowPageCount - destination_start_index) {
        return STATUS_INVALID_ADDRESS;
    }
    destination_limit_index =
        destination_start_index + (SIZE_T)plan.destination_page_count;
    run = AgxwMemorySourceAliasBatchMapLocked(
        Adapter, Destination->FallbackRecords,
        destination_start_index, destination_limit_index,
        &batch, &batch_usable);
    if (run != (SIZE_T)plan.destination_page_count) {
        if (run != 0u)
            AgxwMemorySourceAliasBatchUnmapLocked(&batch);
        return batch_usable ? STATUS_NOT_SUPPORTED
                            : STATUS_INSUFFICIENT_RESOURCES;
    }

    if (Destination->Plan.cached != 0u) {
        KeFlushIoBuffers(batch.Alias.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(batch.BackingMdl, TRUE, TRUE);
    }
    KeMemoryBarrier();
    status = AgxwCddCopyMappedRectRowsFromGpuVaLocked(
        Adapter, CopySource, SourceVirtualAddress,
        SourceOffset, SourcePitch, Source,
        (PUCHAR)batch.Mapping, (PUCHAR)batch.BackingCpuAddress,
        plan.destination_page_base, DestinationOffset,
        DestinationPitch, RowBytes, RowCount, FailureVa);
    if (Destination->Plan.cached != 0u) {
        KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(batch.BackingMdl, FALSE, TRUE);
    }
    KeMemoryBarrier();
    AgxwMemorySourceAliasBatchUnmapLocked(&batch);
    return status;
}

/* The same bounded strided copy when the destination is a direct aperture
 * primary.  This is the exact 0.1.678 hardware route: source_va_route=TRUE,
 * destination_fallback=FALSE.  One retained-PFN destination mapping replaces
 * every per-row MmMap/MmUnmap pair; source authority and the deadline are
 * shared with the fallback helper above. */
static NTSTATUS AgxwCddCopyApertureRectFromGpuVaLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *CopySource,
    uint64_t SourceVirtualAddress, uint64_t SourceOffset,
    uint64_t SourcePitch, const AGXW_ALLOCATION *Source,
    const AGXW_ALLOCATION *Destination,
    uint64_t DestinationApertureOffset, uint64_t DestinationOffset,
    uint64_t DestinationPitch, SIZE_T RowBytes, UINT RowCount,
    uint64_t *FailureVa)
{
    struct agxw_cdd_rect_plan plan;
    AGXW_CDD_DESTINATION_BATCH batch;
    uint64_t source_span_bytes;
    uint64_t destination_mapped_bytes;
    NTSTATUS status;

    if (Adapter == NULL || CopySource == NULL || Source == NULL ||
        Destination == NULL || SourceVirtualAddress == 0u ||
        RowBytes == 0u || RowCount == 0u ||
        SourceOffset >= Source->Plan.allocation_size ||
        DestinationOffset >= Destination->Plan.allocation_size ||
        agxw_cdd_rect_plan(
            SourceOffset, SourcePitch, DestinationOffset,
            DestinationPitch, (uint64_t)RowBytes, (uint32_t)RowCount,
            &plan) != 0)
        return STATUS_NOT_SUPPORTED;

    source_span_bytes =
        (uint64_t)(RowCount - 1u) * SourcePitch + (uint64_t)RowBytes;
    destination_mapped_bytes =
        (uint64_t)plan.destination_page_count *
        NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (plan.destination_page_base > Destination->Plan.allocation_size ||
        destination_mapped_bytes >
            Destination->Plan.allocation_size -
            plan.destination_page_base ||
        plan.destination_span_bytes >
            Destination->Plan.allocation_size - DestinationOffset ||
        source_span_bytes > Source->Plan.allocation_size - SourceOffset ||
        SourceVirtualAddress > UINT64_MAX - SourceOffset ||
        source_span_bytes >
            UINT64_MAX - (SourceVirtualAddress + SourceOffset))
        return STATUS_INVALID_ADDRESS;

    status = AgxwCddMapApertureDestinationBatchLocked(
        Adapter, Destination, DestinationApertureOffset,
        plan.destination_page_base, (SIZE_T)destination_mapped_bytes,
        &batch);
    if (!NT_SUCCESS(status))
        return status;
    if (Destination->Plan.cached != 0u)
        KeFlushIoBuffers(batch.Alias.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    status = AgxwCddCopyMappedRectRowsFromGpuVaLocked(
        Adapter, CopySource, SourceVirtualAddress,
        SourceOffset, SourcePitch, Source,
        batch.Bytes, NULL, plan.destination_page_base,
        DestinationOffset, DestinationPitch,
        RowBytes, RowCount, FailureVa);
    if (Destination->Plan.cached != 0u)
        KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    AgxwCddUnmapApertureDestinationBatchLocked(Adapter, &batch);
    return status;
}

/* Whole-surface GPU-VA copy into a fallback-backed destination.
 *
 * The per-row entry point costs a destination alias map plus a UAT walk plus a
 * physical read for every row -- roughly 8000 of each for a 3024x1964 blit,
 * every present, synchronously under DeviceLock. That is what tripped
 * VIDEO_TDR_FAILURE on 0.1.312.
 *
 * CDD's blit is congruent: full surface, identical geometry, zero delta. So the
 * two images are byte-identical in layout and destination page N is exactly
 * source bytes [N*page, (N+1)*page). Walking the destination pages ONCE and
 * pulling one page-sized range each collapses it to ~1450 of each. */
static NTSTATUS AgxwCddCopyLinearFromGpuVaLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *CopySource,
    uint64_t SourceVirtualAddress,
    const AGXW_ALLOCATION *Source,
    const AGXW_ALLOCATION *Destination, SIZE_T ByteCount,
    uint64_t *FailureVa)
{
    SIZE_T completed = 0u;

    if (Adapter == NULL || CopySource == NULL || Destination == NULL ||
        Destination->FallbackRecords == NULL ||
        SourceVirtualAddress == 0u || ByteCount == 0u ||
        (uint64_t)ByteCount > Destination->Plan.allocation_size ||
        (uint64_t)ByteCount > UINT64_MAX - SourceVirtualAddress) {
        return STATUS_INVALID_PARAMETER;
    }

    /* RANGE-MAP FIRST, one page at a time only as the fallback.
     *
     * The per-page shape of this loop -- map one 16 KiB destination record
     * through the single-page reserved window, copy, unmap, 1450 times per
     * present under the device lock -- is both the recorded TLB/IPI storm
     * (one shootdown per unmap) and the measured 0xC000009A source: under
     * concurrent present load the per-page MmMapLockedPagesWithReservedMapping
     * intermittently returns NULL (0.1.600: CDD_PRESENT failures 136/256,
     * failure rate DOUBLING while Explorer opened), and one NULL failed the
     * whole 23.7 MB blit.  The whole-surface refresh already routes the very
     * same records through the adapter's batched window and measured ZERO
     * failures in the same sessions (SCANOUT_BACKING resync=121
     * resync_failures=0), so this path now takes the identical route: one
     * mapping per run of up to AGXW_SOURCE_ALIAS_BATCH_PAGES records, PFNs
     * concatenated into the adapter-lifetime scratch MDLs reserved at
     * StartDevice.  No new allocation, no new backing-pool pages, no larger
     * footprint: the batch window and both scratch MDLs already exist.
     *
     * Failure semantics are unchanged and fail-closed: a page that cannot be
     * mapped still fails the present (never skipped, never faked), it is
     * merely no longer asked to survive 1450 separate map calls to get there.
     * The content probe keeps the same counters but adopts the row-path's
     * budget: the "does the source hold pixels" question is answered once per
     * session, not re-paid on every page of every present forever. */
    {
        BOOLEAN batch_usable = TRUE;

        while (completed < ByteCount) {
            SIZE_T page_index =
                (SIZE_T)((uint64_t)completed / NTASI_AGX_BO_UAT_PAGE_SIZE);
            SIZE_T chunk = (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
            PAGXW_ALLOCATION_FALLBACK_RECORD record;
            PVOID mapping;
            int result;

            if (page_index >= Destination->ShadowPageCount)
                return STATUS_INVALID_ADDRESS;
            if (batch_usable) {
                AGXW_SOURCE_ALIAS_BATCH batch;
                SIZE_T limit_index =
                    (SIZE_T)((ByteCount + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
                             NTASI_AGX_BO_UAT_PAGE_SIZE);
                SIZE_T run;

                if (limit_index > Destination->ShadowPageCount)
                    limit_index = Destination->ShadowPageCount;
                run = AgxwMemorySourceAliasBatchMapLocked(
                    Adapter, Destination->FallbackRecords, page_index,
                    limit_index, &batch, &batch_usable);
                if (run != 0u) {
                    SIZE_T run_done = 0u;
                    SIZE_T page;

                    KeFlushIoBuffers(batch.Alias.Mdl, TRUE, TRUE);
                    KeFlushIoBuffers(batch.BackingMdl, TRUE, TRUE);
                    KeMemoryBarrier();
                    result = AGXW_DMA_COPY_OK;
                    for (page = 0u;
                         page < run && completed + run_done < ByteCount;
                         page++) {
                        SIZE_T page_chunk =
                            (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
                        PUCHAR page_bytes =
                            (PUCHAR)batch.Mapping +
                            page * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
                        BOOLEAN page_written = FALSE;

                        if (page_chunk >
                            ByteCount - completed - run_done)
                            page_chunk = ByteCount - completed - run_done;
                        /* CONTENT-BASED AUTHORITY, decided per page from the
                         * bytes themselves, because NO trustworthy per-page
                         * last-writer signal exists: gpu_dirty is a WRITE-
                         * INTENT latch (set at submission validation for
                         * every writable shadow reference, long before -- or
                         * without -- any actual GPU write), and CPU writes
                         * through the VidMm section are invisible to this
                         * driver.  Two builds proved both global assumptions
                         * wrong in opposite directions: 0.1.603's
                         * unconditional alias overlay blanked the bound tail
                         * (70 pages, the taskbar), 0.1.604's gpu_dirty gate
                         * blanked the ENTIRE panel (0/1450 nonzero with
                         * failures=0 -- the walk bytes are blank and the
                         * alias held the content all along).
                         *
                         * ALIAS FIRST: the alias is the machinery's own
                         * canonical view -- completion copy-out writes GPU
                         * results back INTO it
                         * (AgxwFinalizeAllocationShadowReferenceLocked) --
                         * and it held the live bytes for 1380/1450 pages on
                         * 0.1.603.  A non-blank alias is copied and the walk
                         * is SKIPPED (no UAT walk, no physical read: the
                         * common case got cheaper).  A blank or absent alias
                         * falls to the walk, read into the adapter STAGING
                         * page -- never into the destination -- and only
                         * non-blank walk bytes are published.  A page with
                         * neither leaves the destination UNTOUCHED.  This
                         * loop is therefore structurally incapable of
                         * writing zeros over content; its worst failure mode
                         * is a stale page, never a blank one. */
                        if (AgxwCddSourceAliasBound(
                                Source, page_index + page)) {
                            PAGXW_ALLOCATION_FALLBACK_RECORD source_record =
                                &Source->FallbackRecords[page_index + page];
                            PVOID overlay = AgxwMemorySourceAliasMapLocked(
                                Adapter, &source_record->Alias, 1u);

                            if (overlay == NULL) {
                                AgxwCddNoteAliasMapFail(
                                    Adapter, page_index + page,
                                    AGXW_CDD_ALIAS_SITE_LINEAR_OVERLAY);
                                KeFlushIoBuffers(
                                    batch.Alias.Mdl, FALSE, TRUE);
                                KeFlushIoBuffers(
                                    batch.BackingMdl, FALSE, TRUE);
                                KeMemoryBarrier();
                                AgxwMemorySourceAliasBatchUnmapLocked(&batch);
                                return STATUS_INSUFFICIENT_RESOURCES;
                            }
                            if (AgxwCddSpanHasContent(overlay, page_chunk)) {
                                RtlCopyMemory(
                                    page_bytes, overlay, page_chunk);
                                page_written = TRUE;
                            }
                            AgxwMemorySourceAliasUnmapLocked(
                                Adapter, &source_record->Alias, overlay, 1u);
                        }
                        if (!page_written) {
                            result = agxw_dma_copy_from_gpu(
                                CopySource,
                                SourceVirtualAddress +
                                    (uint64_t)completed + (uint64_t)run_done,
                                Adapter->AllocationShadowStaging,
                                page_chunk, FailureVa);
                            if (result != AGXW_DMA_COPY_OK)
                                break;
                            if (AgxwCddSpanHasContent(
                                    Adapter->AllocationShadowStaging,
                                    page_chunk)) {
                                RtlCopyMemory(
                                    page_bytes,
                                    Adapter->AllocationShadowStaging,
                                    page_chunk);
                                page_written = TRUE;
                            }
                        }
                        if (InterlockedCompareExchange(
                                &Adapter->CddVaCopyPagesCopied, 0, 0) <
                            AGXW_CDD_VA_CONTENT_PROBE_PAGES) {
                            ULONG acc = 0u;
                            SIZE_T scan;

                            for (scan = 0u; scan < page_chunk; scan++)
                                acc |= page_bytes[scan];
                            if (acc != 0u) {
                                (VOID)InterlockedIncrement(
                                    &Adapter->CddVaCopyNonZeroPages);
                                (VOID)InterlockedCompareExchange(
                                    &Adapter->CddVaCopyFirstNonZeroOffset,
                                    (LONG)(uint32_t)(completed + run_done),
                                    0);
                            }
                            (VOID)InterlockedOr(
                                &Adapter->CddVaCopyByteOr, (LONG)acc);
                            (VOID)InterlockedIncrement(
                                &Adapter->CddVaCopyPagesCopied);
                        }
                        run_done += page_chunk;
                    }
                    /* Publish exactly the pages that copied, even on a DMA
                     * failure mid-run -- identical to the per-page path,
                     * where each successful page reached the backing before
                     * the failing one aborted the present. */
                    if (run_done != 0u) {
                        RtlCopyMemory(
                            batch.BackingCpuAddress, batch.Mapping,
                            run_done);
                    }
                    KeFlushIoBuffers(batch.Alias.Mdl, FALSE, TRUE);
                    KeFlushIoBuffers(batch.BackingMdl, FALSE, TRUE);
                    KeMemoryBarrier();
                    AgxwMemorySourceAliasBatchUnmapLocked(&batch);
                    if (result != AGXW_DMA_COPY_OK)
                        return STATUS_DEVICE_DATA_ERROR;
                    completed += run_done;
                    continue;
                }
            }
            if (chunk > ByteCount - completed)
                chunk = ByteCount - completed;
            record = &Destination->FallbackRecords[page_index];
            if (record->Alias.Mdl == NULL || record->Backing.Mdl == NULL ||
                record->Backing.CpuAddress == NULL)
                return STATUS_INVALID_DEVICE_STATE;
            mapping = AgxwMemorySourceAliasMapLocked(
                Adapter, &record->Alias, 0u);
            if (mapping == NULL) {
                AgxwCddNoteAliasMapFail(
                    Adapter, page_index, AGXW_CDD_ALIAS_SITE_LINEAR_DEST);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            KeFlushIoBuffers(record->Alias.Mdl, TRUE, TRUE);
            KeFlushIoBuffers(record->Backing.Mdl, TRUE, TRUE);
            KeMemoryBarrier();
            /* Same content-based authority as the batch run above: alias
             * first (skipping the walk when it holds content), walk into the
             * staging page otherwise, destination untouched when both are
             * blank.  No gpu_dirty term -- see the batch-run comment for the
             * two-build measurement that killed it. */
            result = AGXW_DMA_COPY_OK;
            {
                BOOLEAN page_written = FALSE;

                if (AgxwCddSourceAliasBound(Source, page_index)) {
                    PAGXW_ALLOCATION_FALLBACK_RECORD source_record =
                        &Source->FallbackRecords[page_index];
                    PVOID overlay = AgxwMemorySourceAliasMapLocked(
                        Adapter, &source_record->Alias, 1u);

                    if (overlay == NULL) {
                        AgxwCddNoteAliasMapFail(
                            Adapter, page_index,
                            AGXW_CDD_ALIAS_SITE_LINEAR_OVERLAY);
                        KeFlushIoBuffers(record->Alias.Mdl, FALSE, TRUE);
                        KeFlushIoBuffers(record->Backing.Mdl, FALSE, TRUE);
                        KeMemoryBarrier();
                        AgxwMemorySourceAliasUnmapLocked(
                            Adapter, &record->Alias, mapping, 0u);
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }
                    if (AgxwCddSpanHasContent(overlay, chunk)) {
                        RtlCopyMemory(mapping, overlay, chunk);
                        page_written = TRUE;
                    }
                    AgxwMemorySourceAliasUnmapLocked(
                        Adapter, &source_record->Alias, overlay, 1u);
                }
                if (!page_written) {
                    result = agxw_dma_copy_from_gpu(
                        CopySource,
                        SourceVirtualAddress + (uint64_t)completed,
                        Adapter->AllocationShadowStaging, chunk,
                        FailureVa);
                    if (result == AGXW_DMA_COPY_OK &&
                        AgxwCddSpanHasContent(
                            Adapter->AllocationShadowStaging, chunk)) {
                        RtlCopyMemory(
                            mapping, Adapter->AllocationShadowStaging,
                            chunk);
                        page_written = TRUE;
                    }
                }
            }
            if (result == AGXW_DMA_COPY_OK) {
                if (InterlockedCompareExchange(
                        &Adapter->CddVaCopyPagesCopied, 0, 0) <
                    AGXW_CDD_VA_CONTENT_PROBE_PAGES) {
                    const UCHAR *bytes = (const UCHAR *)mapping;
                    ULONG acc = 0u;
                    SIZE_T scan;

                    for (scan = 0u; scan < chunk; scan++)
                        acc |= bytes[scan];
                    if (acc != 0u) {
                        (VOID)InterlockedIncrement(
                            &Adapter->CddVaCopyNonZeroPages);
                        (VOID)InterlockedCompareExchange(
                            &Adapter->CddVaCopyFirstNonZeroOffset,
                            (LONG)(uint32_t)completed, 0);
                    }
                    (VOID)InterlockedOr(
                        &Adapter->CddVaCopyByteOr, (LONG)acc);
                    (VOID)InterlockedIncrement(
                        &Adapter->CddVaCopyPagesCopied);
                }
                RtlCopyMemory(record->Backing.CpuAddress, mapping, chunk);
            }
            KeFlushIoBuffers(record->Alias.Mdl, FALSE, TRUE);
            KeFlushIoBuffers(record->Backing.Mdl, FALSE, TRUE);
            KeMemoryBarrier();
            AgxwMemorySourceAliasUnmapLocked(
                Adapter, &record->Alias, mapping, 0u);
            if (result != AGXW_DMA_COPY_OK)
                return STATUS_DEVICE_DATA_ERROR;
            completed += chunk;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwCddFillFallbackRowLocked(
    const AGXW_ALLOCATION *Destination, uint64_t DestinationOffset,
    SIZE_T PixelCount, UINT Color)
{
    SIZE_T completed = 0u;
    PAGXW_ADAPTER adapter;

    if (Destination == NULL || Destination->Adapter == NULL ||
        PixelCount == 0u ||
        PixelCount > MAXSIZE_T / sizeof(UINT32) ||
        DestinationOffset >= Destination->Plan.allocation_size ||
        (uint64_t)(PixelCount * sizeof(UINT32)) >
            Destination->Plan.allocation_size - DestinationOffset) {
        return STATUS_INVALID_PARAMETER;
    }
    adapter = Destination->Adapter;
    while (completed < PixelCount) {
        uint64_t position =
            DestinationOffset + completed * sizeof(UINT32);
        SIZE_T page_index = (SIZE_T)(
            position / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T page_offset = (SIZE_T)(
            position & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
        SIZE_T pixels = PixelCount - completed;
        SIZE_T page_pixels =
            (NTASI_AGX_BO_UAT_PAGE_SIZE - page_offset) /
                sizeof(UINT32);
        SIZE_T index;
        PAGXW_ALLOCATION_FALLBACK_RECORD record =
            &Destination->FallbackRecords[page_index];
        PVOID destination_mapping;

        if (pixels > page_pixels)
            pixels = page_pixels;
        destination_mapping = AgxwMemorySourceAliasMapLocked(
            adapter, &record->Alias, 0u);
        if (destination_mapping == NULL) {
            AgxwCddNoteAliasMapFail(
                adapter, page_index, AGXW_CDD_ALIAS_SITE_FILL_DEST);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        KeFlushIoBuffers(record->Alias.Mdl, TRUE, TRUE);
        KeFlushIoBuffers(record->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        for (index = 0u; index < pixels; index++) {
            ((UINT32 *)((PUCHAR)destination_mapping + page_offset))[index]
                = (UINT32)Color;
            ((UINT32 *)((PUCHAR)record->Backing.CpuAddress + page_offset))[index]
                = (UINT32)Color;
        }
        KeFlushIoBuffers(record->Alias.Mdl, FALSE, TRUE);
        KeFlushIoBuffers(record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        AgxwMemorySourceAliasUnmapLocked(
            adapter, &record->Alias, destination_mapping, 0u);
        completed += pixels;
    }
    return STATUS_SUCCESS;
}

/* CPU compatibility producers use canonical NC backing, never the legacy
 * alias/nonzero overwrite heuristic. DeviceLock spans begin, rows and finish. */
/* Standard surfaces retain the public CPU mapping contract. Present orders
 * unlocked shadow access; DeviceLock only excludes our own paging/submit work. */
static BOOLEAN AgxwStandardShadow(const AGXW_ALLOCATION *Allocation)
{
    return Allocation != NULL && Allocation->Plan.cpu_visible &&
        Allocation->Plan.flags == (AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_WRITEBACK |
                                   (Allocation->Plan.flags & AGXW_ALLOC_PITCH_ALIGN128));
}

/* Producer S1 (D3, rev5): the readiness no longer consults the GPU's global
 * state. Snapshot (the two snapshot callers, which only READ P's CPU
 * backing): exact, refused only by a live write set or a quarantine; a read
 * reference touches only the shadow and copy-in only reads the backing
 * (AgxwPrimaryWritesValidateLocked), so SubmissionReferenceCount,
 * ReadMappingReferenceCount and StandardGpuActive are not tested. The CDD
 * callers write: they keep today's terms, SubmissionReferenceCount included. */
static NTSTATUS AgxwStandardCpuReadyLocked(PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION Allocation, BOOLEAN Snapshot, uint64_t *Aperture)
{
    struct agxw_standard_ready_facts facts;
    NTSTATUS resolved;

    /* The rule is core's (agxw_standard_cpu_busy, host-tested). */
    RtlZeroMemory(&facts, sizeof(facts));
    facts.standard = (uint8_t)(AgxwStandardPrimary(Allocation) || AgxwStandardShadow(Allocation));
    facts.cpu_write_active = (uint8_t)(Allocation->PrimaryCpuWriteActive ? 1u : 0u);
    facts.cpu_write_failed = (uint8_t)(Allocation->PrimaryCpuWriteFailed ? 1u : 0u);
    facts.destroy_pending = (uint8_t)(Allocation->DestroyPending ? 1u : 0u);
    facts.gpu_active = (uint8_t)(Allocation->StandardGpuActive ? 1u : 0u);
    facts.gpu_idle = (uint8_t)(AgxwG17RenderCpuAccessReadyLocked(Adapter) ? 1u : 0u);
    facts.submission_refs = InterlockedCompareExchange(&Allocation->SubmissionReferenceCount, 0, 0);
    facts.read_mapping_refs = InterlockedCompareExchange(&Allocation->ReadMappingReferenceCount, 0, 0);
    facts.write_refs = InterlockedCompareExchange(&Allocation->PrimaryWriteReferenceCount, 0, 0);
    facts.quarantined_refs = InterlockedCompareExchange(&Allocation->QuarantinedWriteRefs, 0, 0);
    if (agxw_standard_cpu_busy(&facts, Snapshot ? 1 : 0))
        return STATUS_DEVICE_BUSY;
    return AgxwCddAllocationReadyLocked(Adapter, Allocation, FALSE, Aperture, &resolved, NULL);
}

static NTSTATUS AgxwStandardCddLocked(PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION Source, PAGXW_ALLOCATION Destination,
    const RECT *Rects, UINT Count, const RECT *SourceRect, const RECT *DestinationRect,
    UINT Color, BOOLEAN Fill, PAGXW_DISPLAY_ALLOCATION_VIEW View)
{
    uint64_t src = 0, dst = 0, sp = 0, dp;
    int64_t dx = 0, dy = 0;
    NTSTATUS status;
    if (Destination == NULL || View == NULL || View->Allocation != NULL ||
        Count == 0 || Count > AGXW_CDD_PRESENT_MAX_RECTS || Rects == NULL ||
        !AgxwCddRectInside(DestinationRect, Destination->Width, Destination->Height))
        return STATUS_INVALID_PARAMETER;
    if ((!AgxwStandardPrimary(Destination) || (!Fill && !AgxwStandardShadow(Source))) &&
        (Fill || !AgxwStandardPrimary(Source) || !AgxwStandardShadow(Destination)))
        return STATUS_NOT_SUPPORTED;
    status = AgxwStandardCpuReadyLocked(Adapter, Destination, FALSE, &dst);
    if (!NT_SUCCESS(status)) return status;
    dp = agxw_alloc_pitch(Destination->Width, Destination->Plan.flags);
    if (!Fill) {
        if (Source == Destination || Source->Width != Destination->Width ||
            Source->Height != Destination->Height ||
            !AgxwCddFormatsByteCompatible(Source->Format, Destination->Format) ||
            !AgxwCddRectInside(SourceRect, Source->Width, Source->Height) ||
            (int64_t)SourceRect->right - SourceRect->left !=
                (int64_t)DestinationRect->right - DestinationRect->left ||
            (int64_t)SourceRect->bottom - SourceRect->top !=
                (int64_t)DestinationRect->bottom - DestinationRect->top)
            return STATUS_INVALID_PARAMETER;
        status = AgxwStandardCpuReadyLocked(Adapter, Source, FALSE, &src);
        if (!NT_SUCCESS(status)) return status;
        if (src == dst || (src < dst && Source->Plan.allocation_size > dst - src) ||
            (dst < src && Destination->Plan.allocation_size > src - dst))
            return STATUS_INVALID_PARAMETER;
        sp = agxw_alloc_pitch(Source->Width, Source->Plan.flags);
        dx = (int64_t)SourceRect->left - DestinationRect->left;
        dy = (int64_t)SourceRect->top - DestinationRect->top;
    }
    for (UINT i = 0; i < Count; i++) {
        const RECT *r = &Rects[i];
        if (!AgxwCddRectInside(r, Destination->Width, Destination->Height) ||
            r->left < DestinationRect->left || r->top < DestinationRect->top ||
            r->right > DestinationRect->right || r->bottom > DestinationRect->bottom ||
            (!Fill && ((int64_t)r->left + dx < 0 || (int64_t)r->top + dy < 0 ||
             (int64_t)r->right + dx > Source->Width || (int64_t)r->bottom + dy > Source->Height)))
            return STATUS_INVALID_PARAMETER;
    }
    BOOLEAN full = Count == 1 && (Fill || (dp == sp && dx == 0 && dy == 0)) &&
        Rects[0].left == 0 && Rects[0].top == 0 &&
        Rects[0].right == (LONG)Destination->Width && Rects[0].bottom == (LONG)Destination->Height;
    if (!full) {
        uint32_t maps = 0;
        BOOLEAN exceeded = FALSE;
        for (UINT i = 0; i < Count; i++)
            if (agxw_cdd_row_map_count_add((uint64_t)(Rects[i].bottom - Rects[i].top),
                    (uint64_t)(Rects[i].right - Rects[i].left) * 4, Fill ? 1 : 2, &maps) != 0) {
                exceeded = TRUE;
                break;
            }
        /* For large partial dirty rects (e.g. > 64 rows during window drag),
         * promote congruent BLTs to the batched whole-surface copy rather than
         * dropping the update with STATUS_NOT_SUPPORTED; reject huge
         * non-congruent row-map storms so DeviceLock is never held for seconds. */
        if (exceeded) {
            if (!Fill && dp == sp && dx == 0 && dy == 0)
                full = TRUE;
            else
                return STATUS_NOT_SUPPORTED;
        }
    }
    /* Ruling 2: never start a write on a revoked backing. */
    if (InterlockedCompareExchange(&Destination->BackingRevoked, 0, 0) != 0)
        return STATUS_CANCELLED;
    Destination->PrimaryCpuWriteActive = TRUE;
    if (full) status = Fill ? AgxwCddFillRowLocked(Adapter, Destination, dst, 0,
        (SIZE_T)(dp * Destination->Height / 4), Color) :
        AgxwCddCopyLinearApertureLocked(Adapter, Source, src,
            Destination, dst, (SIZE_T)(dp * Destination->Height));
    else {
        status = STATUS_SUCCESS;
        for (UINT i = 0; i < Count && NT_SUCCESS(status); i++) {
            const RECT *r = &Rects[i];
            for (LONG y = r->top; y < r->bottom && NT_SUCCESS(status); y++) {
                uint64_t off = (uint64_t)y * dp + (uint64_t)r->left * 4;
                /* Ruling 2: a revoked backing ends the write at this row. */
                if (InterlockedCompareExchange(&Destination->BackingRevoked, 0, 0) != 0) {
                    status = STATUS_CANCELLED;
                    break;
                }
                SIZE_T pixels = (SIZE_T)(r->right - r->left);
                status = Fill ? AgxwCddFillRowLocked(Adapter, Destination, dst, off, pixels, Color) :
                    AgxwCddCopyRowLocked(Adapter, Source, src,
                        (uint64_t)((int64_t)y + dy) * sp + (uint64_t)((int64_t)r->left + dx) * 4,
                        Destination, dst, off, pixels * 4);
            }
        }
    }
    KeMemoryBarrier();
    Destination->PrimaryCpuWriteActive = FALSE;
    if (!NT_SUCCESS(status)) {
        Destination->PrimaryCpuWriteFailed = TRUE;
        return status;
    }
    Destination->PrimaryCpuWriteCompleted = TRUE;
    if (AgxwStandardPrimary(Destination) &&
        !AgxwReferenceDisplayAllocation(Adapter, Destination, View))
        return STATUS_INVALID_HANDLE;
    return STATUS_SUCCESS; /* shadow destination deliberately returns no flip lease */
}

BOOLEAN AgxwDisplayAllocationNeedsSnapshot(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    BOOLEAN result;
    if (Adapter == NULL) return FALSE;
    AgxwMemoryLock(Adapter);
    result = AgxwStandardPrimary(AgxwAllocationFromDriverHandle(Handle, Adapter));
    AgxwMemoryUnlock(Adapter);
    return result;
}


/* Length bytes of Allocation (CPU-ready at Aperture) into Snapshot's pages,
 * then a full barrier: every byte is in the slot before anything can name it
 * to the DCP. The slots are MmNonCached (mode 0) or, with U1a's mode 1, their
 * own write-combined chunks; a DSB SY completes every store. DeviceLock held.
 * U1b (0.20.3.0): the source is mapped through the pool's MDL in pieces of at
 * most AGXW_CDD_WHOLE_PAGE_CAPACITY pages (each MDL's Size stays positive:
 * two pieces for a 2560x1664 frame), one piece mapped at a time, and each
 * piece is copied in pieces that end at its own edge and at every 16 KiB slot
 * page (pool pages are VA-contiguous only inside a chunk, a slot may start
 * mid-chunk, and an unaligned source puts a map-piece edge inside a slot
 * page). A piece that cannot be mapped (a NULL map) is copied by the released
 * 64 KiB span loop from where the copy stopped, counted; the bytes already
 * copied stay. The range and every PFN are checked before the first piece, so
 * an invalid PFN fails the refill before any byte is copied. No mapping is
 * kept across refills: VidMm may move the primary's pages. */
static NTSTATUS AgxwStandardSnapshotCopyLocked(PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION Allocation, uint64_t aperture, SIZE_T Length,
    AGXW_STANDARD_SNAPSHOT *snapshot)
{
    AGXW_G17_PRIMARY_POOL *pool = Adapter->G17PrimaryPool;
    AGXW_CDD_MAPPED_SPAN whole;
    NTSTATUS status;
    SIZE_T from, to;
    BOOLEAN fell_back = FALSE;
    BOOLEAN swizzle_rb = (Allocation->Format == D3DDDIFMT_A8B8G8R8);
    status = AgxwCddWholePagesValidLocked(Adapter, aperture, Length);
    if (!NT_SUCCESS(status))
        return status;
    for (from = 0; from < Length; from = to) {
        /* A piece ends after AGXW_CDD_WHOLE_PAGE_CAPACITY source pages: only the
         * first piece of an unaligned source starts inside a page. */
        to = from + (SIZE_T)AGXW_CDD_WHOLE_PAGE_CAPACITY * PAGE_SIZE -
             (SIZE_T)((aperture + from) & (PAGE_SIZE - 1u));
        if (to > Length) to = Length;
        status = AgxwCddMapWholeLocked(Adapter, Allocation, aperture + from, to - from,
                                       &pool->WholeMap.Mdl,
                                       AGXW_CDD_WHOLE_PAGE_CAPACITY, &whole);
        if (NT_SUCCESS(status)) {
            if (Allocation->Plan.cached) KeFlushIoBuffers(whole.Mdl, FALSE, TRUE);
            KeMemoryBarrier();
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
            if (pool->SnapHelperCount > 0u && (to - from) >= (1u << 20)) {
                ULONG n_helpers = pool->SnapHelperCount;
                ULONG n_threads = n_helpers + 1u;
                SIZE_T total_bytes = to - from;
                SIZE_T slice_bytes =
                    ((total_bytes / n_threads) + (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) &
                    ~((SIZE_T)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u));
                SIZE_T c_to = from + slice_bytes;
                if (c_to > to) c_to = to;

                pool->SnapBltActive = FALSE;
                pool->SnapTarget = snapshot;
                pool->SnapSrc = whole.Bytes;
                pool->SnapPieceFrom = from;
                pool->SnapSwizzleRb = swizzle_rb;
                for (ULONG i = 0u; i < n_helpers; i++) {
                    SIZE_T s_from = from + (SIZE_T)(i + 1u) * slice_bytes;
                    SIZE_T s_to = (i + 1u == n_helpers) ? to : (s_from + slice_bytes);
                    if (s_from > to) s_from = to;
                    if (s_to > to) s_to = to;
                    pool->SnapSliceFrom[i] = s_from;
                    pool->SnapSliceTo[i] = s_to;
                }
                (VOID)InterlockedExchange(&pool->SnapRemaining, (LONG)n_helpers);
                KeMemoryBarrier();
                for (ULONG i = 0u; i < n_helpers; i++)
                    (VOID)KeSetEvent(&pool->SnapWakeEvents[i], IO_NO_INCREMENT, FALSE);
                AgxwStandardSnapshotCopyRange(pool, snapshot, whole.Bytes, from, from, c_to, swizzle_rb);
                (VOID)KeWaitForSingleObject(&pool->SnapDoneEvent, Executive,
                                            KernelMode, FALSE, NULL);
            } else
#endif
            {
                AgxwStandardSnapshotCopyRange(pool, snapshot, whole.Bytes, from, from, to, swizzle_rb);
            }
            AgxwCddUnmapSpan(NULL, &whole);
            continue;
        }
        if (status != STATUS_INSUFFICIENT_RESOURCES)
            return status;
        pool->WholeMapFallbacks++;
        fell_back = TRUE;
        for (SIZE_T done = from; done < to; ) {
            AGXW_CDD_ALIAS_MDL storage;
            AGXW_CDD_MAPPED_SPAN span;
            status = AgxwCddMapSpanLocked(Adapter, Allocation, aperture, done,
                                        to - done, &storage, &span);
            if (!NT_SUCCESS(status)) return status;
            if (span.ByteCount == 0) { AgxwCddUnmapSpan(&storage, &span); return STATUS_INVALID_BUFFER_SIZE; }
            if (Allocation->Plan.cached) KeFlushIoBuffers(span.Mdl, FALSE, TRUE);
            KeMemoryBarrier();
            SIZE_T used = 0;
            while (used < span.ByteCount) {
                SIZE_T at = done + used, index = at / NTASI_AGX_BO_UAT_PAGE_SIZE;
                SIZE_T offset = at % NTASI_AGX_BO_UAT_PAGE_SIZE;
                SIZE_T n = NTASI_AGX_BO_UAT_PAGE_SIZE - offset;
                if (n > span.ByteCount - used) n = span.ByteCount - used;
                if (swizzle_rb) {
                    PUCHAR dst_p = (PUCHAR)AgxwStandardSlotCpu(pool, snapshot, index) + offset;
                    const UCHAR *src_p = span.Bytes + used;
                    for (SIZE_T k = 0u; k + 4u <= n; k += 4u) {
                        dst_p[k + 0u] = src_p[k + 2u];
                        dst_p[k + 1u] = src_p[k + 1u];
                        dst_p[k + 2u] = src_p[k + 0u];
                        dst_p[k + 3u] = src_p[k + 3u];
                    }
                } else {
                    RtlCopyMemory((PUCHAR)AgxwStandardSlotCpu(pool, snapshot, index) + offset, span.Bytes + used, n);
                }
                used += n;
            }
            done += span.ByteCount;
            AgxwCddUnmapSpan(&storage, &span);
        }
    }
    _DataSynchronizationBarrier(); /* U1a: DSB SY, not DMB: every slot store is complete */
    if (!fell_back)
        pool->WholeMapCopies++;
    return STATUS_SUCCESS;
}

NTSTATUS AgxwStandardSnapshotAcquireLocked(PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION Allocation, SIZE_T Length,
    PAGXW_DISPLAY_PHYSICAL_REFERENCE References, SIZE_T Capacity, SIZE_T *Count)
{
    AGXW_G17_PRIMARY_POOL *pool = Adapter->G17PrimaryPool;
    AGXW_STANDARD_SNAPSHOT *snapshot = NULL;
    uint64_t aperture;
    SIZE_T pages = (Length + NTASI_AGX_BO_UAT_PAGE_SIZE - 1) / NTASI_AGX_BO_UAT_PAGE_SIZE;
    NTSTATUS status = AgxwStandardCpuReadyLocked(Adapter, Allocation, TRUE, &aperture);
    if (!NT_SUCCESS(status)) return status;
    if (pool == NULL || Length == 0 || Length > Allocation->Plan.allocation_size ||
        pages > Capacity || pages > MAXLONG || pool->SnapshotSerial == UINT64_MAX ||
        Allocation->DisplayReferenceCount == MAXLONG)
        return STATUS_INVALID_PARAMETER;
    for (UINT slot = 0; slot < 2; slot++) {
        if (pool->Snapshots[slot].References == 0 && pool->Snapshots[slot].Owner == NULL &&
            !pool->Snapshots[slot].DisplayMapped &&
            pool->Snapshots[slot].Pages >= pages) { snapshot = &pool->Snapshots[slot]; break; }
    }
    if (snapshot == NULL) return STATUS_DEVICE_BUSY;
    /* No slot lease is published until all bytes are copied. A failed source
     * map changes only the unused candidate slot; the current slot is immutable. */
    status = AgxwStandardSnapshotCopyLocked(Adapter, Allocation, aperture, Length, snapshot);
    if (!NT_SUCCESS(status)) return status;
    snapshot->Generation = ++pool->SnapshotSerial;
    snapshot->Owner = Allocation;
    snapshot->References = (LONG)pages;
    /* One extra owner lease, released only after the final exact page. */
    InterlockedIncrement(&Allocation->DisplayReferenceCount);
    RtlZeroMemory(References, pages * sizeof(*References));
    for (SIZE_T i = 0; i < pages; i++) {
        snapshot->Retained[i] = 1;
        References[i].PhysicalAddress = AgxwStandardSlotPhysical(pool, snapshot, i);
        References[i].Allocation = Allocation;
        References[i].Generation = snapshot->Generation;
        References[i].AperturePage = i;
        References[i].Record = snapshot;
        References[i].Fallback = AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT;
        References[i].Retained = 1;
    }
    *Count = pages;
    return STATUS_SUCCESS;
}

/* Fix (b), SF5/SF13: reserve both slots for a primary of Length bytes (64 KiB
 * granules, as CreateAllocation sizes it, so the primary's own reservation
 * later finds them large enough) and hand slot Slot's pages to the display,
 * which maps them once. A slot so handed is never leased per allocation. */
NTSTATUS AgxwStandardSnapshotSlotPages(PAGXW_ADAPTER Adapter, SIZE_T Length, ULONG Slot,
    uint64_t *Pages, SIZE_T Capacity, SIZE_T *Count)
{
    AGXW_G17_PRIMARY_POOL *pool;
    AGXW_STANDARD_SNAPSHOT *snapshot;
    uint64_t reserved;
    SIZE_T pages;
    NTSTATUS status;

    if (Count != NULL) *Count = 0;
    if (Adapter == NULL || Pages == NULL || Count == NULL || Slot >= 2u || Length == 0u ||
        (uint64_t)Length > UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    reserved = ((uint64_t)Length + AGXW_WDDM_LARGE_PAGE_MASK) & ~(uint64_t)AGXW_WDDM_LARGE_PAGE_MASK;
    pages = (Length + NTASI_AGX_BO_UAT_PAGE_SIZE - 1) / NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (pages > Capacity || reserved / NTASI_AGX_BO_UAT_PAGE_SIZE > AGXW_G17_STANDARD_SNAPSHOT_MAX_PAGES)
        return STATUS_INVALID_PARAMETER;
    status = AgxwStandardSnapshotsReserve(Adapter, (ULONG)(reserved / NTASI_AGX_BO_UAT_PAGE_SIZE));
    if (!NT_SUCCESS(status)) return status;
    AgxwMemoryLock(Adapter);
    pool = Adapter->G17PrimaryPool;
    snapshot = pool != NULL ? &pool->Snapshots[Slot] : NULL;
    if (snapshot == NULL || snapshot->Pages < pages || snapshot->References != 0 ||
        snapshot->Owner != NULL) {
        AgxwMemoryUnlock(Adapter);
        return STATUS_DEVICE_BUSY;
    }
    for (SIZE_T i = 0; i < pages; i++)
        Pages[i] = AgxwStandardSlotPhysical(pool, snapshot, i);
    snapshot->DisplayMapped = TRUE;
    AgxwMemoryUnlock(Adapter);
    *Count = pages;
    return STATUS_SUCCESS;
}

/* Fix (b), SF1/SF7/SF12/SF14: the per-present refill of a display slot the
 * caller proved retired. Copy first, barrier, then a new generation; on any
 * failure the slot is left unnamed (the DCP is not scanning it). The slot
 * holds bytes, not the allocation: no lease outlives the copy (SF8, SF9). */
NTSTATUS AgxwStandardSnapshotFillLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    SIZE_T Length, ULONG Slot)
{
    AGXW_G17_PRIMARY_POOL *pool;
    PAGXW_ALLOCATION allocation;
    AGXW_STANDARD_SNAPSHOT *snapshot;
    uint64_t aperture = 0;
    SIZE_T pages;
    NTSTATUS status;

    if (Adapter == NULL || Slot >= 2u || Length == 0u)
        return STATUS_INVALID_PARAMETER;
    pool = Adapter->G17PrimaryPool;
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (pool == NULL || allocation == NULL || !AgxwStandardPrimary(allocation) ||
        Length > allocation->Plan.allocation_size)
        return STATUS_INVALID_PARAMETER;
    snapshot = &pool->Snapshots[Slot];
    pages = (Length + NTASI_AGX_BO_UAT_PAGE_SIZE - 1) / NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (!snapshot->DisplayMapped || pages > snapshot->Pages || snapshot->References != 0 ||
        snapshot->Owner != NULL || pool->SnapshotSerial == UINT64_MAX)
        return STATUS_INVALID_PARAMETER;
    status = AgxwStandardCpuReadyLocked(Adapter, allocation, TRUE, &aperture);
    if (!NT_SUCCESS(status)) return status;
    status = AgxwStandardSnapshotCopyLocked(Adapter, allocation, aperture, Length, snapshot);
    if (!NT_SUCCESS(status)) return status;
    snapshot->Generation = ++pool->SnapshotSerial;
    return STATUS_SUCCESS;
}

/* Fix (b) visibility, SF17: account one refill attempt in the pool's copy
 * record. Returns TRUE with Record filled when the 1 s registry flush is due;
 * the caller writes it outside DeviceLock. PASSIVE; takes DeviceLock.
 * 0.20.3.0 origin counter (design r2 E): a copied refill is also counted by
 * its origin, FromSetAddress (the flip's own flags carried
 * AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS) or the blt re-present, and Origin
 * is filled exactly when Record is: the caller writes it right after V1. */
BOOLEAN AgxwStandardSnapshotAccount(PAGXW_ADAPTER Adapter, BOOLEAN Held, BOOLEAN Copied,
    BOOLEAN FromSetAddress, uint64_t LockWaitUs, uint64_t CopyUs, SIZE_T Bytes,
    struct agxw_unified_snapshot_copy_v1 *Record, struct agxw_unified_refill_origin_v1 *Origin)
{
    AGXW_G17_PRIMARY_POOL *pool;
    uint64_t now = KeQueryInterruptTime();
    BOOLEAN due = FALSE;

    if (Adapter == NULL || Record == NULL || Origin == NULL)
        return FALSE;
    AgxwMemoryLock(Adapter);
    pool = Adapter->G17PrimaryPool;
    if (pool != NULL) {
        agxw_unified_snapshot_copy_add(&pool->CopyRecord, Held, Copied, LockWaitUs, CopyUs, Bytes);
        if (!Held && Copied) {
            if (FromSetAddress)
                pool->OriginRecord.set_address_copies++;
            else
                pool->OriginRecord.blt_represent_copies++;
        }
        if (pool->CopyFlushedAt100ns == 0 ||
            now - pool->CopyFlushedAt100ns >= AGXW_UNIFIED_SNAPSHOT_COPY_FLUSH_100NS) {
            pool->CopyFlushedAt100ns = now != 0 ? now : 1;
            pool->CopyRecord.flushes++;
            *Record = pool->CopyRecord;
            pool->OriginRecord.magic = AGXW_UNIFIED_REFILL_ORIGIN_MAGIC;
            pool->OriginRecord.version = AGXW_UNIFIED_REFILL_ORIGIN_VERSION;
            pool->OriginRecord.bytes = (uint32_t)sizeof(pool->OriginRecord);
            pool->OriginRecord.reserved = 0u;
            pool->OriginRecord.flushes++;
            /* Part 37 item 1: the whole-frame map's counts, persisted. */
            pool->OriginRecord.whole_map_copies = pool->WholeMapCopies;
            pool->OriginRecord.whole_map_fallbacks = pool->WholeMapFallbacks;
            *Origin = pool->OriginRecord;
            due = TRUE;
        }
    }
    AgxwMemoryUnlock(Adapter);
    return due;
}

static NTSTATUS AgxwPrimaryCpuBeginLocked(PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION Allocation)
{
    if (!Adapter->G17PrimaryWriteContract || Allocation == NULL ||
        !AgxwPrimaryWriteAllocationValid(Allocation) ||
        InterlockedCompareExchange(&Allocation->BackingRevoked, 0, 0) != 0 ||
        InterlockedCompareExchange(&Allocation->DestroyPending, 0, 0) != 0 ||
        InterlockedCompareExchange(&Allocation->SubmissionReferenceCount, 0, 0) != 0 ||
        InterlockedCompareExchange(&Allocation->ReadMappingReferenceCount, 0, 0) != 0 ||
        InterlockedCompareExchange(&Allocation->DisplayReferenceCount, 0, 0) != 0 ||
        (!AgxwStandardPrimary(Allocation) && !AgxwG17RenderCpuAccessReadyLocked(Adapter)))
        return STATUS_DEVICE_BUSY;
    /* Producer S1 (I1.4, rev5 a): a standard primary no longer waits on the
     * GPU's global state. The SubmissionReferenceCount term above already
     * refuses while any live or quarantined set references it (as the
     * readiness's CDD form does, AgxwStandardCpuReadyLocked); nothing else
     * is added. Direct primaries keep the global term. */
    if (Allocation->FallbackRecords == NULL || Allocation->ShadowPageCount == 0 ||
        Allocation->Plan.allocation_size !=
            (uint64_t)Allocation->ShadowPageCount * NTASI_AGX_BO_UAT_PAGE_SIZE)
        return STATUS_INVALID_DEVICE_STATE;
    for (SIZE_T i = 0; i < Allocation->ShadowPageCount; i++) {
        PAGXW_ALLOCATION_FALLBACK_RECORD r = &Allocation->FallbackRecords[i];
        if (r->State != 2 || r->Allocation != Allocation || r->PageIndex != i ||
            r->Page.bound == 0 || r->Backing.CpuAddress == NULL ||
            r->Backing.PhysicalPages == NULL || r->Backing.Mdl == NULL ||
            r->Backing.PageCount != 1 || r->Backing.Size != NTASI_AGX_BO_UAT_PAGE_SIZE ||
            r->Backing.CacheType != MmNonCached ||
            r->Lookup.Allocation != Allocation || r->Lookup.PageIndex != i ||
            r->Lookup.Record != r || r->Lookup.Generation == 0 ||
            r->Lookup.PhysicalAddress != r->Backing.PhysicalPages[0] ||
            InterlockedCompareExchange(&r->DisplayReferenceCount, 0, 0) != 0)
            return STATUS_INVALID_DEVICE_STATE;
    }
    Allocation->PrimaryCpuWriteActive = TRUE;
    Allocation->PrimaryCpuWriteCompleted = FALSE;
    InterlockedExchange(&Allocation->GpuWriteCompletedCount, 0);
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwPrimaryCpuRowLocked(PAGXW_ALLOCATION Allocation,
    uint64_t Offset, SIZE_T Bytes, BOOLEAN Fill, UINT Color,
    const struct agxw_dma_copy_source *Source, uint64_t SourceVa, uint64_t *FailureVa)
{
    SIZE_T done = 0;
    if (Allocation == NULL || !Allocation->PrimaryCpuWriteActive || Bytes == 0 ||
        (Offset & 3u) != 0 || (Bytes & 3u) != 0 ||
        Offset > Allocation->Plan.allocation_size ||
        Bytes > Allocation->Plan.allocation_size - Offset ||
        (!Fill && (Source == NULL || SourceVa == 0 || SourceVa > UINT64_MAX - Bytes)))
        return STATUS_INVALID_PARAMETER;
    /* Ruling 2: a revoked backing ends the write at this row. */
    if (InterlockedCompareExchange(&Allocation->BackingRevoked, 0, 0) != 0)
        return STATUS_CANCELLED;
    while (done < Bytes) {
        uint64_t at = Offset + done;
        SIZE_T page = (SIZE_T)(at / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T within = (SIZE_T)(at % NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T n = NTASI_AGX_BO_UAT_PAGE_SIZE - within;
        PUCHAR dst = (PUCHAR)Allocation->FallbackRecords[page].Backing.CpuAddress + within;
        if (n > Bytes - done) n = Bytes - done;
        if (Fill) {
            for (SIZE_T i = 0; i < n / sizeof(UINT32); i++)
                ((UINT32 *)dst)[i] = Color;
        } else if (agxw_dma_copy_from_gpu_profile(AgxwHardwareProfile(Allocation->Adapter),
                       Source, SourceVa + done, dst, n, FailureVa) != AGXW_DMA_COPY_OK) {
            return STATUS_DEVICE_DATA_ERROR;
        }
        done += n;
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static VOID AgxwPrimaryCpuEndLocked(PAGXW_ALLOCATION Allocation, NTSTATUS Status)
{
    KeMemoryBarrier();
    if (NT_SUCCESS(Status)) Allocation->PrimaryCpuWriteCompleted = TRUE;
    else Allocation->PrimaryCpuWriteFailed = TRUE;
    Allocation->PrimaryCpuWriteActive = FALSE;
}

/* DeviceLock held. The caller supplies retained physical readers and a
 * logical VM id; only the G17 owner resolves that VM's actual TTBAT context. */
static NTSTATUS AgxwPrimaryCpuBindSourceLocked(PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *Source, struct agxw_dma_copy_source *Bound)
{
    uint32_t context = 0;
    uint64_t ttbat = 0;
    if (Bound == NULL) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Bound, sizeof(*Bound));
    if (Adapter == NULL || !Adapter->G17PrimaryWriteContract || Source == NULL ||
        Source->read64 == NULL || Source->read == NULL || Source->context == NULL ||
        Source->vm_id == 0 || Source->vm_id >= AGXW_VM_CONTEXT_COUNT)
        return STATUS_INVALID_PARAMETER;
    if (!AgxwG17RenderVmWalkLocked(Adapter, Source->vm_id, &context, &ttbat) ||
        context == 0 || ttbat == 0)
        return STATUS_INVALID_DEVICE_STATE;
    *Bound = *Source;
    Bound->vm_id = context;
    Bound->ttbat_physical = ttbat;
    return STATUS_SUCCESS;
}

/* The CPU-to-display handoff is atomic under DeviceLock. Keep this temporary
 * read lease until the flip queue owns a second reference or refuses. */
static NTSTATUS AgxwPrimaryCpuFinishAndReferenceLocked(PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION Allocation, NTSTATUS Status, PAGXW_DISPLAY_ALLOCATION_VIEW View)
{
    AgxwPrimaryCpuEndLocked(Allocation, Status);
    if (!NT_SUCCESS(Status)) return Status;
    if (View == NULL || View->Allocation != NULL ||
        !AgxwReferenceDisplayAllocation(Adapter, Allocation, View))
        return STATUS_INVALID_HANDLE;
    return STATUS_SUCCESS;
}

/* Option A: CDD Present BLT when the standard shadow surface resides in G17
 * Local Segment 2 (WC) while the shared primary remains on Aperture Segment 1
 * (S9). Preserves AgxwStandardCddLocked untouched for 16-resource legacy and
 * cpu-users verification. DeviceLock held, PASSIVE_LEVEL. */
static NTSTATUS AgxwStandardCddLocalCopyRowLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Source, BOOLEAN SourceLocal,
    uint64_t SourceBase, uint64_t SourceOffset, PAGXW_ALLOCATION Destination,
    BOOLEAN DestinationLocal, uint64_t DestinationBase,
    uint64_t DestinationOffset, SIZE_T ByteCount)
{
    SIZE_T copied = 0u;

    while (copied < ByteCount) {
        AGXW_CDD_ALIAS_MDL src_storage;
        AGXW_CDD_ALIAS_MDL dst_storage;
        AGXW_CDD_MAPPED_SPAN src_span;
        AGXW_CDD_MAPPED_SPAN dst_span;
        SIZE_T chunk = ByteCount - copied;
        NTSTATUS status;

        RtlZeroMemory(&src_storage, sizeof(src_storage));
        RtlZeroMemory(&dst_storage, sizeof(dst_storage));
        RtlZeroMemory(&src_span, sizeof(src_span));
        RtlZeroMemory(&dst_span, sizeof(dst_span));
        status = SourceLocal
                     ? AgxwMapLocalSpanLocked(
                           Adapter, Source, SourceBase, SourceOffset + copied,
                           chunk, &src_storage, &src_span)
                     : AgxwCddMapSpanLocked(
                           Adapter, Source, SourceBase, SourceOffset + copied,
                           chunk, &src_storage, &src_span);
        if (!NT_SUCCESS(status))
            return status;
        status = DestinationLocal
                     ? AgxwMapLocalSpanLocked(
                           Adapter, Destination, DestinationBase,
                           DestinationOffset + copied, chunk, &dst_storage,
                           &dst_span)
                     : AgxwCddMapSpanLocked(
                           Adapter, Destination, DestinationBase,
                           DestinationOffset + copied, chunk, &dst_storage,
                           &dst_span);
        if (!NT_SUCCESS(status)) {
            AgxwCddUnmapSpan(&src_storage, &src_span);
            return status;
        }
        if (chunk > src_span.ByteCount)
            chunk = src_span.ByteCount;
        if (chunk > dst_span.ByteCount)
            chunk = dst_span.ByteCount;
        if (chunk == 0u) {
            AgxwCddUnmapSpan(&dst_storage, &dst_span);
            AgxwCddUnmapSpan(&src_storage, &src_span);
            return STATUS_INVALID_BUFFER_SIZE;
        }
        if (!SourceLocal && Source->Plan.cached != 0u)
            KeFlushIoBuffers(src_span.Mdl, FALSE, TRUE);
        if (!DestinationLocal && Destination->Plan.cached != 0u)
            KeFlushIoBuffers(dst_span.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlCopyMemory(dst_span.Bytes, src_span.Bytes, chunk);
        if (!DestinationLocal && Destination->Plan.cached != 0u)
            KeFlushIoBuffers(dst_span.Mdl, FALSE, TRUE);
        else
            KeFlushWriteBuffer();
        KeMemoryBarrier();
        AgxwCddUnmapSpan(&dst_storage, &dst_span);
        AgxwCddUnmapSpan(&src_storage, &src_span);
        copied += chunk;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwStandardLocalReadyLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation, uint64_t LocalAddress,
    uint64_t *ValidatedAddress)
{
    struct agxw_standard_ready_facts facts;
    uint64_t phys = 0u;

    RtlZeroMemory(&facts, sizeof(facts));
    facts.standard = (uint8_t)(AgxwStandardShadow(Allocation) ? 1u : 0u);
    facts.cpu_write_active = (uint8_t)(Allocation->PrimaryCpuWriteActive ? 1u : 0u);
    facts.cpu_write_failed = (uint8_t)(Allocation->PrimaryCpuWriteFailed ? 1u : 0u);
    facts.destroy_pending = (uint8_t)(Allocation->DestroyPending ? 1u : 0u);
    facts.gpu_active = (uint8_t)(Allocation->StandardGpuActive ? 1u : 0u);
    facts.gpu_idle = (uint8_t)(AgxwG17RenderCpuAccessReadyLocked(Adapter) ? 1u : 0u);
    facts.submission_refs = InterlockedCompareExchange(&Allocation->SubmissionReferenceCount, 0, 0);
    facts.read_mapping_refs = InterlockedCompareExchange(&Allocation->ReadMappingReferenceCount, 0, 0);
    facts.write_refs = InterlockedCompareExchange(&Allocation->PrimaryWriteReferenceCount, 0, 0);
    facts.quarantined_refs = InterlockedCompareExchange(&Allocation->QuarantinedWriteRefs, 0, 0);
    if (agxw_standard_cpu_busy(&facts, 0))
        return STATUS_DEVICE_BUSY;
    if (agxw_backing_pool_local_transfer_physical(
            &Adapter->BackingPoolPartition, LocalAddress, 0u,
            Allocation->Plan.allocation_size, &phys) != AGXW_BACKING_POOL_OK)
        return STATUS_NOT_FOUND;
    *ValidatedAddress = phys;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwStandardCddLocalLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Source, uint64_t SourceLocalAddress,
    PAGXW_ALLOCATION Destination, uint64_t DestinationLocalAddress,
    const RECT *Rects, UINT Count, const RECT *SourceRect,
    const RECT *DestinationRect, UINT Color, BOOLEAN Fill,
    PAGXW_DISPLAY_ALLOCATION_VIEW View)
{
    uint64_t src_base = 0u;
    uint64_t dst_base = 0u;
    uint64_t sp = 0u;
    uint64_t dp;
    int64_t dx = 0;
    int64_t dy = 0;
    BOOLEAN src_local = !Fill && Source != NULL && Source->Plan.native_local != 0u;
    BOOLEAN dst_local = Destination != NULL && Destination->Plan.native_local != 0u;
    NTSTATUS status;

    if (Destination == NULL || View == NULL || View->Allocation != NULL ||
        Count == 0u || Count > AGXW_CDD_PRESENT_MAX_RECTS || Rects == NULL ||
        !AgxwCddRectInside(DestinationRect, Destination->Width, Destination->Height))
        return STATUS_INVALID_PARAMETER;
    if ((!AgxwStandardPrimary(Destination) || (!Fill && !AgxwStandardShadow(Source))) &&
        (Fill || !AgxwStandardPrimary(Source) || !AgxwStandardShadow(Destination)))
        return STATUS_NOT_SUPPORTED;
    status = dst_local
                 ? AgxwStandardLocalReadyLocked(
                       Adapter, Destination, DestinationLocalAddress, &dst_base)
                 : AgxwStandardCpuReadyLocked(Adapter, Destination, FALSE, &dst_base);
    if (!NT_SUCCESS(status))
        return status;
    dp = agxw_alloc_pitch(Destination->Width, Destination->Plan.flags);
    if (!Fill) {
        if (Source == Destination || Source->Width != Destination->Width ||
            Source->Height != Destination->Height ||
            !AgxwCddFormatsByteCompatible(Source->Format, Destination->Format) ||
            !AgxwCddRectInside(SourceRect, Source->Width, Source->Height) ||
            (int64_t)SourceRect->right - SourceRect->left !=
                (int64_t)DestinationRect->right - DestinationRect->left ||
            (int64_t)SourceRect->bottom - SourceRect->top !=
                (int64_t)DestinationRect->bottom - DestinationRect->top)
            return STATUS_INVALID_PARAMETER;
        status = src_local
                     ? AgxwStandardLocalReadyLocked(
                           Adapter, Source, SourceLocalAddress, &src_base)
                     : AgxwStandardCpuReadyLocked(Adapter, Source, FALSE, &src_base);
        if (!NT_SUCCESS(status))
            return status;
        sp = agxw_alloc_pitch(Source->Width, Source->Plan.flags);
        dx = (int64_t)SourceRect->left - DestinationRect->left;
        dy = (int64_t)SourceRect->top - DestinationRect->top;
    }
    for (UINT i = 0u; i < Count; i++) {
        const RECT *r = &Rects[i];
        if (!AgxwCddRectInside(r, Destination->Width, Destination->Height) ||
            r->left < DestinationRect->left || r->top < DestinationRect->top ||
            r->right > DestinationRect->right || r->bottom > DestinationRect->bottom ||
            (!Fill && ((int64_t)r->left + dx < 0 || (int64_t)r->top + dy < 0 ||
                       (int64_t)r->right + dx > Source->Width ||
                       (int64_t)r->bottom + dy > Source->Height)))
            return STATUS_INVALID_PARAMETER;
    }
    if (InterlockedCompareExchange(&Destination->BackingRevoked, 0, 0) != 0)
        return STATUS_CANCELLED;
    Destination->PrimaryCpuWriteActive = TRUE;
    status = STATUS_SUCCESS;
    for (UINT i = 0u; i < Count && NT_SUCCESS(status); i++) {
        const RECT *r = &Rects[i];
        for (LONG y = r->top; y < r->bottom && NT_SUCCESS(status); y++) {
            uint64_t off = (uint64_t)y * dp + (uint64_t)r->left * 4u;
            SIZE_T pixels = (SIZE_T)(r->right - r->left);

            if (InterlockedCompareExchange(&Destination->BackingRevoked, 0, 0) != 0) {
                status = STATUS_CANCELLED;
                break;
            }
            if (Fill) {
                status = AgxwCddFillRowLocked(Adapter, Destination, dst_base, off, pixels, Color);
            } else {
                status = AgxwStandardCddLocalCopyRowLocked(
                    Adapter, Source, src_local, src_base,
                    (uint64_t)((int64_t)y + dy) * sp + (uint64_t)((int64_t)r->left + dx) * 4u,
                    Destination, dst_local, dst_base, off, pixels * 4u);
            }
        }
    }
    KeMemoryBarrier();
    Destination->PrimaryCpuWriteActive = FALSE;
    if (!NT_SUCCESS(status)) {
        Destination->PrimaryCpuWriteFailed = TRUE;
        return status;
    }
    Destination->PrimaryCpuWriteCompleted = TRUE;
    if (AgxwStandardPrimary(Destination) &&
        !AgxwReferenceDisplayAllocation(Adapter, Destination, View))
        return STATUS_INVALID_HANDLE;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwExecuteCddPresentInternal(
    PAGXW_ADAPTER Adapter, HANDLE SourceAllocation,
    uint64_t SourceResidentOffset, HANDLE DestinationAllocation,
    uint64_t DestinationResidentOffset, BOOLEAN UseResidentOffsets,
    const RECT *DestinationRects,
    UINT RectCount, const RECT *SourceRect,
    const RECT *DestinationRect, UINT Color, BOOLEAN ColorFill,
    uint64_t SourceVirtualAddress,
    const struct agxw_dma_copy_source *CopySource,
    PAGXW_DISPLAY_ALLOCATION_VIEW ProducedView)
{
    BOOLEAN source_va_route = FALSE;
    BOOLEAN primary_cpu = FALSE, primary_cpu_started = FALSE;
    struct agxw_dma_copy_source primary_source;
    uint64_t source_va_failure = 0u;
    AGXW_ALLOCATION *source;
    AGXW_ALLOCATION *destination;
    uint64_t source_aperture = 0u;
    uint64_t destination_aperture = 0u;
    BOOLEAN source_fallback = FALSE;
    BOOLEAN destination_fallback = FALSE;
    struct agxw_aperture_resolve_diag source_resolve_diag;
    uint64_t source_pitch = 0u;
    uint64_t destination_pitch = 0u;
    int64_t delta_x = 0;
    int64_t delta_y = 0;
    UINT rect_index;
    ULONG trace_stage = AGXW_CDD_EXECUTE_STAGE_ENTRY;
    ULONG source_state = 0u;
    ULONG destination_state = 0u;
    NTSTATUS source_resolve_status = STATUS_PENDING;
    NTSTATUS destination_resolve_status = STATUS_PENDING;
    NTSTATUS status = STATUS_SUCCESS;

    RtlZeroMemory(&source_resolve_diag, sizeof(source_resolve_diag));
    AgxwCddTraceReset(Adapter, SourceRect, DestinationRect);
    if (Adapter == NULL || DestinationAllocation == NULL ||
        DestinationRects == NULL || RectCount == 0u ||
        DestinationRect == NULL || (!ColorFill && SourceRect == NULL) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        AgxwCddTraceFinish(
            Adapter, trace_stage, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    AgxwMemoryLock(Adapter);
    trace_stage = AGXW_CDD_EXECUTE_STAGE_LIFECYCLE;
    AgxwCddTraceStage(Adapter, trace_stage);
    if (Adapter->Stopping || !Adapter->Started ||
        !Adapter->HardwarePrepared || !Adapter->DisplayStarted) {
        status = STATUS_DEVICE_NOT_READY;
        goto exit;
    }
    destination = AgxwAllocationFromDriverHandle(
        DestinationAllocation, Adapter);
    source = ColorFill ? NULL : AgxwAllocationFromDriverHandle(SourceAllocation, Adapter);
    if (Adapter->G17PrimaryWriteContract &&
        (AgxwStandardPrimary(destination) || AgxwStandardPrimary(source))) {
        if (UseResidentOffsets) {
            status = STATUS_NOT_SUPPORTED;
        } else if (AgxwG17LocalPoolReady(Adapter) &&
                   ((!ColorFill && source != NULL && source->Plan.native_local != 0u) ||
                    (destination != NULL && destination->Plan.native_local != 0u))) {
            status = AgxwStandardCddLocalLocked(
                Adapter, source, SourceResidentOffset, destination,
                DestinationResidentOffset, DestinationRects, RectCount,
                SourceRect, DestinationRect, Color, ColorFill, ProducedView);
        } else {
            status = AgxwStandardCddLocked(
                Adapter, source, destination, DestinationRects, RectCount,
                SourceRect, DestinationRect, Color, ColorFill, ProducedView);
        }
        goto exit;
    }
    if (Adapter->G17PrimaryWriteContract && destination != NULL &&
        (destination->Plan.primary || destination->DirectScanout)) {
        if (UseResidentOffsets || ProducedView == NULL || ProducedView->Allocation != NULL ||
            !AgxwPrimaryWriteAllocationValid(destination)) {
            status = STATUS_NOT_SUPPORTED; goto exit;
        }
        primary_cpu = TRUE;
        destination_fallback = TRUE;
    }
    if (Adapter->G17PrimaryWriteContract && !primary_cpu) {
        status = STATUS_NOT_SUPPORTED; goto exit;
    }
    AgxwAdoptNoteCddTouchLocked(Adapter, destination);
    destination_state =
        AgxwCddAllocationStateLocked(Adapter, destination);
    AgxwCddTraceAllocation(
        Adapter, destination, destination_state, FALSE);
    trace_stage = AGXW_CDD_EXECUTE_STAGE_DESTINATION_HANDLE;
    AgxwCddTraceStage(Adapter, trace_stage);
    status = primary_cpu ? STATUS_SUCCESS : UseResidentOffsets
                 ? AgxwCddAllocationReadyAtOffsetLocked(
                       Adapter, destination, TRUE,
                       DestinationResidentOffset,
                       &destination_resolve_status)
                 : AgxwCddAllocationReadyLocked(
                       Adapter, destination, TRUE,
                       &destination_aperture,
                       &destination_resolve_status, NULL);
    if (!primary_cpu && !UseResidentOffsets && status == STATUS_NOT_FOUND &&
        destination_resolve_status == STATUS_NOT_FOUND) {
        status = AgxwMemoryCompleteFallbackReadyLocked(
            Adapter, destination, TRUE, TRUE, FALSE, NULL, NULL);
        if (NT_SUCCESS(status)) {
            destination_fallback = TRUE;
            destination_resolve_status = STATUS_SUCCESS;
        }
    }
    if (NT_SUCCESS(status) && UseResidentOffsets)
        destination_aperture = DestinationResidentOffset;
    /*
     * WRITE THROUGH THE VIEW THE PANEL IS ACTUALLY SCANNING.
     *
     * A display-live primary has two views of the same surface: the aperture
     * range resolved above, and the driver-owned complete-fallback backing
     * that DCP scans.  The fallback route was only taken when the aperture
     * resolve returned NOT_FOUND, so a primary that resolves BOTH ways took
     * the aperture path and the scanned pages never saw the bytes -- measured
     * with the compositor working: the blit read real pixels
     * (CDD_VA_CONTENT byte_or=0xff, 705 non-zero pages) and wrote 129/129
     * successfully, while SCANOUT_CONTENT stayed byte_or=0x00 across an
     * evenly-spread 64-page sample of the pages the display references.
     *
     * When the destination is the live scanout surface, prefer the fallback
     * route: AgxwCddCopyFallbackRowFromGpuVaLocked writes the alias AND the
     * backing, so one write lands in both views instead of only the one
     * nothing displays.
     */
    if (NT_SUCCESS(status) && !UseResidentOffsets && !destination_fallback &&
        AgxwDisplayScanoutIsLiveForAllocation(Adapter, DestinationAllocation)) {
        NTSTATUS scanned = AgxwMemoryCompleteFallbackReadyLocked(
            Adapter, destination, TRUE, TRUE, FALSE, NULL, NULL);

        if (NT_SUCCESS(scanned)) {
            destination_fallback = TRUE;
            destination_resolve_status = STATUS_SUCCESS;
        }
    }
    (VOID)InterlockedExchange(
        &Adapter->CddPresentExecuteDestinationResolveStatus,
        (LONG)destination_resolve_status);
    if (!NT_SUCCESS(status)) {
        trace_stage = destination_resolve_status == STATUS_PENDING
                          ? AGXW_CDD_EXECUTE_STAGE_DESTINATION_METADATA
                          : AGXW_CDD_EXECUTE_STAGE_DESTINATION_RESOLVE;
        goto exit;
    }
    trace_stage = AGXW_CDD_EXECUTE_STAGE_DESTINATION_RESOLVE;
    AgxwCddTraceStage(Adapter, trace_stage);

    source = NULL;
    if (!ColorFill) {
        source = AgxwAllocationFromDriverHandle(SourceAllocation, Adapter);
        AgxwAdoptNoteCddTouchLocked(Adapter, source);
        source_state = AgxwCddAllocationStateLocked(Adapter, source);
        AgxwCddTraceAllocation(
            Adapter, source, source_state, TRUE);
        trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_HANDLE;
        AgxwCddTraceStage(Adapter, trace_stage);
        if (source == NULL) {
            status = STATUS_INVALID_PARAMETER;
            goto exit;
        }
        if (primary_cpu && (source->PrimaryCpuWriteActive || source->PrimaryCpuWriteFailed)) {
            status = STATUS_DEVICE_BUSY; goto exit;
        }
        if (primary_cpu) {
            status = AgxwPrimaryCpuBindSourceLocked(Adapter, CopySource, &primary_source);
            if (!NT_SUCCESS(status)) goto exit;
            CopySource = &primary_source;
        }
        /* Use the GPU-VA copy engine with the source allocation as its
         * authority overlay.
         *
         * 0.1.535 sampled BOTH views of the SAME bytes inside the
         * same copy, with a live desktop and content on screen:
         *
         *     CDD_VA_CONTENT  byte_or=0x00 nonzero_pages=0/6610
         *     ALIAS_VS_MIRROR alias_byte_or=0xff alias_nonzero=4096/4096
         *
         * Every sampled page of the source's live VidMm alias holds content;
         * the UAT walk behind the same source GPU VA returns zeros.  The blit
         * was faithful all along -- it was faithfully copying the wrong pages,
         * and that is the whole black desktop.  DWM and LogonUI render
         * correctly.
         *
         * The linear GPU-VA helper now receives `source` and applies that
         * evidence page by page: a nonblank bound alias wins; otherwise the
         * UAT walk supplies the bytes. This preserves the measured alias
         * authority while allowing the congruent full-surface fast path.
         *
         * If this ever regresses, re-run the comparison before changing the
         * preference back -- ALIAS_VS_MIRROR vs CDD_VA_CONTENT answers it in
         * one boot ([[source-alias-vs-gpuva-probe]]), and guessing at it cost
         * several sessions. */
        {
            /* A valid BLT must have both the runtime allocation identity and
             * the virtual-address packet. Missing either is malformed and was
             * rejected above/below; the old `source == NULL` condition was
             * both inverted and unsafe because later validation unconditionally
             * dereferences source geometry. */
            if (!UseResidentOffsets && SourceVirtualAddress != 0u &&
                CopySource != NULL && source != NULL) {
                source_va_route = TRUE;
                source_resolve_status = STATUS_SUCCESS;
                status = STATUS_SUCCESS;
                (VOID)InterlockedIncrement(&Adapter->CddVaCopyAttempts);
            }
        }
        if (source_va_route) {
            /* resolved above */
        } else {
        status = UseResidentOffsets
                     ? AgxwCddAllocationReadyAtOffsetLocked(
                           Adapter, source, FALSE,
                           SourceResidentOffset,
                           &source_resolve_status)
                     : AgxwCddAllocationReadyLocked(
                           Adapter, source, FALSE,
                           &source_aperture,
                           &source_resolve_status, &source_resolve_diag);
        if (!UseResidentOffsets && status == STATUS_NOT_FOUND &&
            source_resolve_status == STATUS_NOT_FOUND) {
            SIZE_T fallback_page = MAXSIZE_T;
            ULONG fallback_predicate = AGXW_CDD_FB_PRED_NONE;

            /* TRUE = read-only: this is the CDD blit's SOURCE, which we only
             * ever read.  See the State predicate for why an uncommitted page
             * is still readable from its alias. */
            status = AgxwMemoryCompleteFallbackReadyLocked(
                Adapter, source, FALSE, FALSE,
                TRUE, &fallback_page, &fallback_predicate);
            (VOID)InterlockedExchange(
                &Adapter->CddFallbackFailPageIndex,
                fallback_page == MAXSIZE_T ? -1 : (LONG)fallback_page);
            (VOID)InterlockedExchange(
                &Adapter->CddFallbackFailPredicate,
                (LONG)fallback_predicate);
            {
                SIZE_T like_count = 0u;
                SIZE_T last_page = MAXSIZE_T;

                AgxwCddFallbackFailureCensus(
                    source, fallback_predicate, &like_count, &last_page);
                (VOID)InterlockedExchange(
                    &Adapter->CddFallbackFailLikeCount,
                    like_count > (SIZE_T)MAXLONG ? -1 : (LONG)like_count);
                (VOID)InterlockedExchange(
                    &Adapter->CddFallbackFailLastPage,
                    last_page == MAXSIZE_T ? -1 : (LONG)last_page);
                (VOID)InterlockedExchange(
                    &Adapter->CddFallbackScannedPages,
                    (source != NULL &&
                     source->ShadowPageCount <= (SIZE_T)MAXLONG)
                        ? (LONG)source->ShadowPageCount : -1);
            }
            (VOID)InterlockedExchange(
                &Adapter->CddFallbackFailRecordState,
                (fallback_page != MAXSIZE_T &&
                 source->FallbackRecords != NULL &&
                 fallback_page < source->ShadowPageCount)
                    ? (LONG)AgxwDisplayCompatibilityRecordState(
                          &source->FallbackRecords[fallback_page])
                    : 0);
            if (NT_SUCCESS(status)) {
                source_fallback = TRUE;
                source_resolve_status = STATUS_SUCCESS;
            } else if (SourceVirtualAddress != 0u && CopySource != NULL) {
                /* The 0.1.550 DIAGNOSTIC ROUTE that used to sit here --
                 * "readiness failed but the records exist, force the
                 * fallback route anyway, revert after the reading" -- is
                 * REVERTED.  The reading is in: 0.1.601 measured its exact
                 * failure shape live (ALIAS_MAP_FAIL_AT page=468 site=4,
                 * SCANOUT_WHERE first=0 last=467 longest_run=468, a
                 * deterministic top-third-only desktop).  The readiness scan
                 * refuses precisely because the source shadow is bound only
                 * for a prefix -- an ordinary allocation's records are bound
                 * ONLY where VidMm's 4-KiB groups were fragmented at
                 * UPDATE_PAGE_TABLE time (AgxwValidateOneAllocationShadowPage
                 * Locked binds non-primaries lazily like that) -- and the
                 * row copy it was forced into requires an alias for EVERY
                 * page, so it died at the first direct page, every time.
                 * Overriding a readiness refusal is exactly the "relax the
                 * predicate" fix the census machinery warns against.  Fall
                 * through to the GPU-VA route instead: it reads unbound
                 * (direct-leaf) pages through the UAT walk, which for a
                 * direct leaf IS the live VidMm page, and overlays bound
                 * pages from their live alias -- built for precisely this
                 * mixed bound/unbound shape. */
                /* Neither the aperture ledger nor the shadow records can
                 * describe this surface, because dxgkrnl never placed it in a
                 * segment -- it only ever gave us a GPU virtual address.  Read
                 * it through the page tables instead.  The destination is
                 * written through whichever route resolved it. */
                source_va_route = TRUE;
                source_resolve_status = STATUS_SUCCESS;
                status = STATUS_SUCCESS;
                (VOID)InterlockedIncrement(&Adapter->CddVaCopyAttempts);
            }
        }
        if (NT_SUCCESS(status) && UseResidentOffsets)
            source_aperture = SourceResidentOffset;
        }
        (VOID)InterlockedExchange(
            &Adapter->CddPresentExecuteSourceResolveStatus,
            (LONG)source_resolve_status);
        AgxwCddPublishSourceResolveDiag(Adapter, &source_resolve_diag);
        if (!NT_SUCCESS(status)) {
            trace_stage = source_resolve_status == STATUS_PENDING
                              ? AGXW_CDD_EXECUTE_STAGE_SOURCE_METADATA
                              : AGXW_CDD_EXECUTE_STAGE_SOURCE_RESOLVE;
            goto exit;
        }
        trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_RESOLVE;
        AgxwCddTraceStage(Adapter, trace_stage);
        if (source == destination) {
            trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_IDENTITY;
            status = STATUS_GRAPHICS_CANNOTCOLORCONVERT;
            goto exit;
        }
        if (!source_va_route && source_fallback != destination_fallback) {
            trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_IDENTITY;
            status = STATUS_INVALID_DEVICE_STATE;
            goto exit;
        }
        if (!source_va_route && !source_fallback &&
            (source_aperture == destination_aperture ||
             (source_aperture < destination_aperture &&
              source->Plan.allocation_size >
                  destination_aperture - source_aperture) ||
             (destination_aperture < source_aperture &&
              destination->Plan.allocation_size >
                  source_aperture - destination_aperture))) {
            trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_IDENTITY;
            status = STATUS_GRAPHICS_CANNOTCOLORCONVERT;
            goto exit;
        }
        trace_stage = AGXW_CDD_EXECUTE_STAGE_FORMAT;
        AgxwCddTraceStage(Adapter, trace_stage);
        if (!AgxwCddFormatsByteCompatible(
                source->Format, destination->Format)) {
            status = STATUS_GRAPHICS_CANNOTCOLORCONVERT;
            goto exit;
        }
        trace_stage = AGXW_CDD_EXECUTE_STAGE_EXTENTS;
        AgxwCddTraceStage(Adapter, trace_stage);
        if (
            (int64_t)SourceRect->right - SourceRect->left !=
                (int64_t)DestinationRect->right - DestinationRect->left ||
            (int64_t)SourceRect->bottom - SourceRect->top !=
                (int64_t)DestinationRect->bottom - DestinationRect->top) {
            status = STATUS_GRAPHICS_CANNOTCOLORCONVERT;
            goto exit;
        }
        trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_RECT;
        AgxwCddTraceStage(Adapter, trace_stage);
        if (!AgxwCddRectInside(
                SourceRect, source->Width, source->Height)) {
            status = STATUS_GRAPHICS_CANNOTCOLORCONVERT;
            goto exit;
        }
        delta_x = (int64_t)SourceRect->left - DestinationRect->left;
        delta_y = (int64_t)SourceRect->top - DestinationRect->top;
    }
    /* Validate every rectangle before changing the destination. A malformed
     * later rectangle therefore cannot leave a partially updated primary. */
    for (rect_index = 0u; rect_index < RectCount; rect_index++) {
        const RECT *destination_rect = &DestinationRects[rect_index];

        trace_stage = AGXW_CDD_EXECUTE_STAGE_DESTINATION_RECT;
        AgxwCddTraceStage(Adapter, trace_stage);
        if (!AgxwCddRectInside(
                destination_rect, destination->Width,
                destination->Height)) {
            status = STATUS_INVALID_PARAMETER;
            goto exit;
        }
        if (!ColorFill) {
            int64_t source_left =
                (int64_t)destination_rect->left + delta_x;
            int64_t source_top =
                (int64_t)destination_rect->top + delta_y;
            int64_t source_right =
                (int64_t)destination_rect->right + delta_x;
            int64_t source_bottom =
                (int64_t)destination_rect->bottom + delta_y;

            trace_stage = AGXW_CDD_EXECUTE_STAGE_TRANSLATED_SOURCE_RECT;
            AgxwCddTraceStage(Adapter, trace_stage);
            if (source_left < 0 || source_top < 0 ||
                source_right <= source_left ||
                source_bottom <= source_top ||
                (uint64_t)source_right > (uint64_t)source->Width ||
                (uint64_t)source_bottom > (uint64_t)source->Height) {
                status = STATUS_INVALID_PARAMETER;
                goto exit;
            }
        }
    }
    destination_pitch = (uint64_t)agxw_alloc_pitch(
        (uint32_t)destination->Width, destination->Plan.flags);
    source_pitch = (source != NULL)
                       ? (uint64_t)agxw_alloc_pitch(
                             (uint32_t)source->Width, source->Plan.flags)
                       : destination_pitch;
    (VOID)InterlockedExchange(
        &Adapter->CddSourcePitch, (LONG)source_pitch);
    (VOID)InterlockedExchange(
        &Adapter->CddDestinationPitch, (LONG)destination_pitch);
    trace_stage = AGXW_CDD_EXECUTE_STAGE_COPY;
    AgxwCddTraceStage(Adapter, trace_stage);
    /* Congruent whole-surface blit: identical geometry, zero delta, one rect
     * covering everything. That is what CDD issues, and it lets the copy run as
     * one linear pass over the destination pages instead of per row. */
    if (!primary_cpu && source_va_route && destination_fallback && !ColorFill &&
        RectCount == 1u && delta_x == 0 && delta_y == 0 &&
        source_pitch == destination_pitch &&
        source_pitch == (uint64_t)destination->Width * sizeof(UINT32) &&
        source->Width == destination->Width &&
        source->Height == destination->Height &&
        DestinationRects[0].left == 0 && DestinationRects[0].top == 0 &&
        (uint64_t)DestinationRects[0].right == (uint64_t)destination->Width &&
        (uint64_t)DestinationRects[0].bottom ==
            (uint64_t)destination->Height) {
        uint64_t surface_bytes =
            (uint64_t)destination->Width * (uint64_t)destination->Height *
            sizeof(UINT32);

        if (surface_bytes != 0u &&
            surface_bytes <= destination->Plan.allocation_size &&
            surface_bytes <= (uint64_t)MAXSIZE_T) {
            status = AgxwCddCopyLinearFromGpuVaLocked(
                Adapter, CopySource, SourceVirtualAddress, source,
                destination, (SIZE_T)surface_bytes, &source_va_failure);
            if (!NT_SUCCESS(status))
                goto exit;
            trace_stage = AGXW_CDD_EXECUTE_STAGE_COMPLETE;
            goto exit;
        }
    }
    /* The captured 0.1.657 soft stall was this exact shape taking the generic
     * row path: 1964 iterations, two fresh mappings and three global cache
     * flushes per row, all under DeviceLock.  Direct aperture primaries have
     * one byte-identical linear layout, so use the pre-reserved two-window
     * batch path.  Failure never falls through to rows. */
    if (!primary_cpu && !source_va_route && !source_fallback && !destination_fallback &&
        !ColorFill && RectCount == 1u && delta_x == 0 && delta_y == 0 &&
        source_pitch == destination_pitch &&
        source_pitch == (uint64_t)destination->Width * sizeof(UINT32) &&
        source->Width == destination->Width &&
        source->Height == destination->Height &&
        DestinationRects[0].left == 0 && DestinationRects[0].top == 0 &&
        (uint64_t)DestinationRects[0].right ==
            (uint64_t)destination->Width &&
        (uint64_t)DestinationRects[0].bottom ==
            (uint64_t)destination->Height) {
        uint64_t surface_bytes =
            (uint64_t)destination->Width *
            (uint64_t)destination->Height * sizeof(UINT32);

        if (surface_bytes == 0u ||
            surface_bytes > destination->Plan.allocation_size ||
            surface_bytes > source->Plan.allocation_size ||
            surface_bytes > (uint64_t)MAXSIZE_T) {
            status = STATUS_INVALID_BUFFER_SIZE;
            goto exit;
        }
        status = AgxwCddCopyLinearApertureLocked(
            Adapter, source, source_aperture, destination,
            destination_aperture, (SIZE_T)surface_bytes);
        if (!NT_SUCCESS(status))
            goto exit;
        trace_stage = AGXW_CDD_EXECUTE_STAGE_COMPLETE;
        goto exit;
    }
    /* Strided dirty-rectangle transition: keep the destination fallback
     * mapped once across the bounding span and update only the requested row
     * bytes.  STATUS_NOT_SUPPORTED means the portable preflight could not
     * prove the shape fits the fixed batch/source-map budgets, so the small
     * generic path below may still accept it; every operational failure is
     * terminal and never falls back after a partial write. */
    UINT first_pending_rect = 0u;
    if (!primary_cpu && source_va_route && !ColorFill && RectCount >= 1u) {
        for (rect_index = 0u; rect_index < RectCount; rect_index++) {
            const RECT *rect = &DestinationRects[rect_index];
            uint64_t source_row =
                (uint64_t)((int64_t)rect->top + delta_y);
            uint64_t source_column =
                (uint64_t)((int64_t)rect->left + delta_x);
            uint64_t source_offset =
                source_row * source_pitch +
                source_column * sizeof(UINT32);
            uint64_t destination_offset =
                (uint64_t)(UINT)rect->top * destination_pitch +
                (uint64_t)(UINT)rect->left * sizeof(UINT32);
            SIZE_T row_bytes =
                (SIZE_T)(rect->right - rect->left) * sizeof(UINT32);
            UINT row_count = (UINT)(rect->bottom - rect->top);

            status = destination_fallback
                         ? AgxwCddCopyFallbackRectFromGpuVaLocked(
                               Adapter, CopySource, SourceVirtualAddress,
                               source_offset, source_pitch, source, destination,
                               destination_offset, destination_pitch,
                               row_bytes, row_count, &source_va_failure)
                         : AgxwCddCopyApertureRectFromGpuVaLocked(
                               Adapter, CopySource, SourceVirtualAddress,
                               source_offset, source_pitch, source, destination,
                               destination_aperture, destination_offset,
                               destination_pitch, row_bytes, row_count,
                               &source_va_failure);
            if (NT_SUCCESS(status))
                continue;
            if (status != STATUS_NOT_SUPPORTED)
                goto exit;
            first_pending_rect = rect_index;
            status = STATUS_SUCCESS;
            break;
        }
        if (rect_index == RectCount) {
            trace_stage = AGXW_CDD_EXECUTE_STAGE_COMPLETE;
            goto exit;
        }
    }
    /* Dirty-rectangle compatibility work remains legal only while its entire
     * map count is small. This preflight runs before the first write and
     * prevents any non-congruent frame from recreating a fullscreen row/page
     * map storm while holding DeviceLock (which causes 2 s TDRs). */
    if (!(primary_cpu && ColorFill)) {
        uint32_t row_mappings = 0u;

        for (rect_index = first_pending_rect; rect_index < RectCount; rect_index++) {
            const RECT *rect = &DestinationRects[rect_index];
            uint64_t rows =
                (uint64_t)((int64_t)rect->bottom - (int64_t)rect->top);
            uint64_t row_bytes =
                (uint64_t)((int64_t)rect->right - (int64_t)rect->left) *
                sizeof(UINT32);

            if (agxw_cdd_row_map_count_add(
                    rows, row_bytes, ColorFill ? 1u : 2u,
                    &row_mappings) != 0) {
                status = STATUS_NOT_SUPPORTED;
                goto exit;
            }
        }
    }
    if (primary_cpu) {
        if (!ColorFill && !source_va_route) { status = STATUS_NOT_SUPPORTED; goto exit; }
        status = AgxwPrimaryCpuBeginLocked(Adapter, destination);
        if (!NT_SUCCESS(status)) goto exit;
        primary_cpu_started = TRUE;
    }
    for (rect_index = first_pending_rect; rect_index < RectCount; rect_index++) {
        const RECT *destination_rect = &DestinationRects[rect_index];
        LONG row;

        for (row = destination_rect->top;
             row < destination_rect->bottom; row++) {
            /* Each surface has its own stride. Using width*4 for a surface
             * the KMD gave a 128-byte-aligned pitch shears the image by the
             * difference on every row -- visible as diagonal tearing. */
            uint64_t destination_offset =
                (uint64_t)(UINT)row * destination_pitch +
                (uint64_t)(UINT)destination_rect->left * sizeof(UINT32);
            SIZE_T pixels =
                (SIZE_T)(destination_rect->right -
                         destination_rect->left);

            if (primary_cpu) {
                uint64_t source_offset = ColorFill ? 0 :
                    (uint64_t)((int64_t)row + delta_y) * source_pitch +
                    (uint64_t)((int64_t)destination_rect->left + delta_x) * sizeof(UINT32);
                if (!ColorFill && SourceVirtualAddress > UINT64_MAX - source_offset) {
                    status = STATUS_INVALID_ADDRESS; goto exit;
                }
                status = AgxwPrimaryCpuRowLocked(destination, destination_offset,
                    pixels * sizeof(UINT32), ColorFill, Color, CopySource,
                    ColorFill ? 0 : SourceVirtualAddress + source_offset, &source_va_failure);
            } else if (ColorFill) {
                status = destination_fallback
                             ? AgxwCddFillFallbackRowLocked(
                                   destination, destination_offset,
                                   pixels, Color)
                             : AgxwCddFillRowLocked(
                                   Adapter, destination,
                                   destination_aperture,
                                   destination_offset, pixels, Color);
            } else {
                uint64_t source_row =
                    (uint64_t)((int64_t)row + delta_y);
                uint64_t source_column =
                    (uint64_t)((int64_t)destination_rect->left + delta_x);
                uint64_t source_offset =
                    source_row * source_pitch +
                    source_column * sizeof(UINT32);

                if (source_va_route) {
                    status = destination_fallback
                                 ? AgxwCddCopyFallbackRowFromGpuVaLocked(
                                       Adapter, CopySource,
                                       SourceVirtualAddress, source_offset,
                                       source, destination,
                                       destination_offset,
                                       pixels * sizeof(UINT32),
                                       &source_va_failure)
                                 : AgxwCddCopyRowFromGpuVaLocked(
                                       Adapter, CopySource,
                                       SourceVirtualAddress, source_offset,
                                       destination, destination_aperture,
                                       destination_offset,
                                       pixels * sizeof(UINT32),
                                       &source_va_failure);
                } else {
                    status = source_fallback
                                 ? AgxwCddCopyFallbackRowLocked(
                                       source, source_offset, destination,
                                       destination_offset,
                                       pixels * sizeof(UINT32))
                                 : AgxwCddCopyRowLocked(
                                       Adapter, source, source_aperture,
                                       source_offset, destination,
                                       destination_aperture,
                                       destination_offset,
                                       pixels * sizeof(UINT32));
                }
            }
            if (!NT_SUCCESS(status))
                goto exit;
        }
    }
    trace_stage = AGXW_CDD_EXECUTE_STAGE_COMPLETE;

exit:
    if (primary_cpu_started)
        status = AgxwPrimaryCpuFinishAndReferenceLocked(Adapter, destination, status, ProducedView);
    if (source_va_route && Adapter != NULL) {
        (VOID)InterlockedExchange(
            &Adapter->CddVaCopyLastStatus, (LONG)status);
        (VOID)InterlockedExchange(
            &Adapter->CddVaCopyFailureVaLow,
            (LONG)(uint32_t)source_va_failure);
        (VOID)InterlockedExchange(
            &Adapter->CddVaCopyFailureVaHigh,
            (LONG)(uint32_t)(source_va_failure >> 32));
        if (NT_SUCCESS(status))
            (VOID)InterlockedIncrement(&Adapter->CddVaCopySuccesses);
    }
    AgxwMemoryUnlock(Adapter);
    AgxwCddTraceFinish(Adapter, trace_stage, status);
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwExecuteCddPresent(
    PAGXW_ADAPTER Adapter, HANDLE SourceAllocation,
    HANDLE DestinationAllocation, const RECT *DestinationRects,
    UINT RectCount, const RECT *SourceRect,
    const RECT *DestinationRect, UINT Color, BOOLEAN ColorFill,
    uint64_t SourceVirtualAddress,
    const struct agxw_dma_copy_source *CopySource,
    PAGXW_DISPLAY_ALLOCATION_VIEW ProducedView)
{
    return AgxwExecuteCddPresentInternal(
        Adapter, SourceAllocation, 0u, DestinationAllocation, 0u,
        FALSE, DestinationRects, RectCount, SourceRect,
        DestinationRect, Color, ColorFill,
        SourceVirtualAddress, CopySource, ProducedView);
}

_Use_decl_annotations_
NTSTATUS AgxwMemoryResolveLocalVirtualBase(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle, HANDLE AllocationHandle,
    uint64_t VirtualAddress, uint64_t *LocalPhysicalAddress)
{
    AGXW_ALLOCATION *allocation;
    uint64_t page_va;
    uint64_t physical = 0u;
    uint64_t validated = 0u;
    uint64_t root_physical = 0u;
    enum agxw_direct_cache_class cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
    NTSTATUS status;

    if (LocalPhysicalAddress != NULL)
        *LocalPhysicalAddress = 0u;
    if (Adapter == NULL || ProcessHandle == NULL || AllocationHandle == NULL ||
        VirtualAddress == 0u || LocalPhysicalAddress == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (!AgxwG17LocalPoolReady(Adapter))
        return STATUS_NOT_SUPPORTED;
    page_va = VirtualAddress & ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
    if (page_va != VirtualAddress)
        return STATUS_INVALID_ADDRESS;

    AgxwMemoryLock(Adapter);
    if (Adapter->Stopping || !Adapter->Started || !Adapter->HardwarePrepared) {
        AgxwMemoryUnlock(Adapter);
        return STATUS_DEVICE_NOT_READY;
    }
    allocation = AgxwAllocationFromDriverHandle(AllocationHandle, Adapter);
    if (allocation == NULL || allocation->Plan.native_local == 0u) {
        AgxwMemoryUnlock(Adapter);
        return STATUS_NOT_FOUND;
    }
    status = AgxwDirectBindingResolveAllocationLocked(
        Adapter, ProcessHandle, AllocationHandle, page_va, &physical,
        &cache_class);
    if (!NT_SUCCESS(status) &&
        AgxwProcessPagingRootLocked(Adapter, ProcessHandle, &root_physical)) {
        status = AgxwMemoryPagingVirtualWalkRootLocked(
            Adapter, root_physical, page_va, NTASI_AGX_UAT_PERM_R, &physical, NULL);
    }
    if (NT_SUCCESS(status)) {
        if (agxw_backing_pool_local_transfer_physical(
                &Adapter->BackingPoolPartition, physical, 0u,
                allocation->Plan.allocation_size, &validated) ==
            AGXW_BACKING_POOL_OK) {
            *LocalPhysicalAddress = validated;
            status = STATUS_SUCCESS;
        } else {
            status = STATUS_INVALID_ADDRESS;
        }
    }
    AgxwMemoryUnlock(Adapter);
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwExecuteCddPresentWithLocal(
    PAGXW_ADAPTER Adapter, HANDLE SourceAllocation,
    uint64_t SourceLocalAddress, HANDLE DestinationAllocation,
    uint64_t DestinationLocalAddress, const RECT *DestinationRects,
    UINT RectCount, const RECT *SourceRect,
    const RECT *DestinationRect, UINT Color, BOOLEAN ColorFill,
    uint64_t SourceVirtualAddress,
    const struct agxw_dma_copy_source *CopySource,
    PAGXW_DISPLAY_ALLOCATION_VIEW ProducedView)
{
    return AgxwExecuteCddPresentInternal(
        Adapter, SourceAllocation, SourceLocalAddress,
        DestinationAllocation, DestinationLocalAddress,
        FALSE, DestinationRects, RectCount, SourceRect,
        DestinationRect, Color, ColorFill,
        SourceVirtualAddress, CopySource, ProducedView);
}

_Use_decl_annotations_
NTSTATUS AgxwExecuteCddPresentResident(
    PAGXW_ADAPTER Adapter, HANDLE SourceAllocation,
    uint64_t SourceApertureOffset, HANDLE DestinationAllocation,
    uint64_t DestinationApertureOffset,
    const RECT *DestinationRects, UINT RectCount,
    const RECT *SourceRect, const RECT *DestinationRect,
    UINT Color, BOOLEAN ColorFill)
{
    return AgxwExecuteCddPresentInternal(
        Adapter, SourceAllocation, SourceApertureOffset,
        DestinationAllocation, DestinationApertureOffset, TRUE,
        DestinationRects, RectCount, SourceRect, DestinationRect,
        Color, ColorFill, 0u, NULL, NULL);
}

/* =========================================================================
 * User-Context Blt Present Executor (DXGI_SWAP_EFFECT_DISCARD / SEQUENTIAL)
 *
 * Copies a user swapchain backbuffer (Local Segment 2, Aperture Segment 1, or
 * Segment-0 GPUVA / shadow pages) into the dxgkrnl-supplied DWM window
 * redirection surface using 16 MiB chunked window mappings, cached UAT walks,
 * 128-byte 8-way unrolled integer GPR copy/swizzle loops, and parallel P-core
 * band dispatch under DeviceLock.
 * ========================================================================= */
#define AGXW_USER_BLT_CHUNK_PAGES AGXW_CDD_WHOLE_PAGE_CAPACITY /* 4088 pages (~16 MiB) */
#define AGXW_USER_BLT_FALLBACK_CHUNK_PAGES 1024u /* 4 MiB fallback under tight System PTEs */
#define AGXW_USER_BLT_MDL_TAG 'TLBU'
#define AGXW_USER_BLT_WALK_TAG 'WLBU'

typedef enum _AGXW_USER_BLT_MODE {
    AGXW_USER_BLT_MODE_NONE = 0,
    AGXW_USER_BLT_MODE_LOCAL = 1,
    AGXW_USER_BLT_MODE_APERTURE = 2,
    AGXW_USER_BLT_MODE_VIRTUAL = 3,
} AGXW_USER_BLT_MODE;

#define AGXW_USER_BLT_MAX_UAT_PAGES \
    ((AGXW_USER_BLT_CHUNK_PAGES + (NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE) - 1u) / \
     (NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE))
#define AGXW_USER_BLT_DIRTY_WORDS ((AGXW_USER_BLT_MAX_UAT_PAGES + 63u) / 64u)

typedef struct _AGXW_USER_BLT_WINDOW {
    AGXW_USER_BLT_MODE Mode;
    BOOLEAN IsWrite;
    BOOLEAN Mapped;
    BOOLEAN Dirty;
    MEMORY_CACHING_TYPE MappedCacheType;
    uint32_t VmId;
    uint64_t Base;
    uint64_t RootPhysical;
    uint64_t VirtualAddress;
    HANDLE ProcessHandle;
    struct ntasi_agx_uat_walk_cache *WalkCache;
    uint64_t MapStart;
    SIZE_T MapLen;
    SIZE_T DirtyMin;
    SIZE_T DirtyMax;
    uint64_t DirtyUatMask[AGXW_USER_BLT_DIRTY_WORDS];
    PMDL Mdl;
    PVOID IoMapping;
    SIZE_T IoMapBytes;
    AGXW_CDD_MAPPED_SPAN Span;
    PUCHAR Bytes;
} AGXW_USER_BLT_WINDOW, *PAGXW_USER_BLT_WINDOW;

static BOOLEAN AgxwUserBltFormatSupported(
    D3DDDIFORMAT Format, BOOLEAN *IsRgba, BOOLEAN *ForceOpaque)
{
    switch (Format) {
    case D3DDDIFMT_A8R8G8B8:
        *IsRgba = FALSE;
        *ForceOpaque = FALSE;
        return TRUE;
    case D3DDDIFMT_X8R8G8B8:
        *IsRgba = FALSE;
        *ForceOpaque = TRUE;
        return TRUE;
    case D3DDDIFMT_A8B8G8R8:
        *IsRgba = TRUE;
        *ForceOpaque = FALSE;
        return TRUE;
    case D3DDDIFMT_X8B8G8R8:
        *IsRgba = TRUE;
        *ForceOpaque = TRUE;
        return TRUE;
    default:
        return FALSE;
    }
}

static VOID AgxwUserBltWindowFlushAndUnmapLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    PAGXW_USER_BLT_WINDOW Win)
{
    BOOLEAN was_dirty;
    uint64_t prev_start;
    SIZE_T prev_len;
    SIZE_T prev_dirty_min;
    SIZE_T prev_dirty_max;
    uint64_t dirty_uat_mask[AGXW_USER_BLT_DIRTY_WORDS];

    if (Win == NULL || !Win->Mapped)
        return;
    was_dirty = Win->IsWrite && Win->Dirty && Win->Bytes != NULL &&
                Win->MapLen != 0u;
    prev_start = Win->MapStart;
    prev_len = Win->MapLen;
    prev_dirty_min = Win->DirtyMin;
    prev_dirty_max = Win->DirtyMax;
    if (was_dirty) {
        RtlCopyMemory(dirty_uat_mask, Win->DirtyUatMask,
                      sizeof(dirty_uat_mask));
    }

    if (was_dirty && Win->DirtyMin < Win->DirtyMax &&
        Win->DirtyMax <= Win->MapLen) {
        if (Win->Mode != AGXW_USER_BLT_MODE_LOCAL &&
            Win->MappedCacheType == MmCached) {
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
            AgxwCleanDcachePoc(
                Win->Bytes + Win->DirtyMin,
                Win->DirtyMax - Win->DirtyMin);
            __dsb(_ARM64_BARRIER_SY);
#else
            if (Win->Span.Mdl != NULL)
                KeFlushIoBuffers(Win->Span.Mdl, FALSE, TRUE);
            KeMemoryBarrier();
#endif
        } else {
            KeFlushWriteBuffer();
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
            __dsb(_ARM64_BARRIER_SY);
#else
            KeMemoryBarrier();
#endif
        }
    }
    if (Win->Mode == AGXW_USER_BLT_MODE_LOCAL) {
        if (Win->IoMapping != NULL && Win->IoMapBytes != 0u)
            MmUnmapIoSpace(Win->IoMapping, Win->IoMapBytes);
        Win->IoMapping = NULL;
        Win->IoMapBytes = 0u;
    } else {
        AgxwCddUnmapSpan(NULL, &Win->Span);
    }
    Win->Bytes = NULL;
    Win->MapStart = 0u;
    Win->MapLen = 0u;
    Win->DirtyMin = MAXSIZE_T;
    Win->DirtyMax = 0u;
    RtlZeroMemory(Win->DirtyUatMask, sizeof(Win->DirtyUatMask));
    Win->Mapped = FALSE;
    Win->Dirty = FALSE;

    if (was_dirty && Win->Mode == AGXW_USER_BLT_MODE_VIRTUAL &&
        Adapter != NULL && Allocation != NULL &&
        Allocation->FallbackRecords != NULL &&
        prev_dirty_min < prev_dirty_max && prev_dirty_max <= prev_len) {
        SIZE_T base_pg = (SIZE_T)(prev_start / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T first_rel = prev_dirty_min / NTASI_AGX_BO_UAT_PAGE_SIZE;
        SIZE_T end_rel = (prev_dirty_max + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
                         NTASI_AGX_BO_UAT_PAGE_SIZE;
        SIZE_T rel_pg;

        if (end_rel > AGXW_USER_BLT_MAX_UAT_PAGES)
            end_rel = AGXW_USER_BLT_MAX_UAT_PAGES;
        for (rel_pg = first_rel; rel_pg < end_rel; rel_pg++) {
            SIZE_T pg = base_pg + rel_pg;
            PAGXW_ALLOCATION_FALLBACK_RECORD rec;
            if ((dirty_uat_mask[rel_pg / 64u] &
                 (UINT64_C(1) << (rel_pg % 64u))) == 0u)
                continue;
            if (pg >= Allocation->ShadowPageCount)
                break;
            rec = AgxwMemoryFallbackAtLocked(Allocation, pg);
            if (rec != NULL && rec->Page.bound != 0u &&
                rec->NonPrimaryWriteRefs == 0u) {
                (VOID)AgxwMemoryCopyShadowBytesToSourcePageLocked(
                    Adapter, Allocation, pg);
            }
        }
    }
}

static VOID AgxwUserBltMarkDirtyRange(
    PAGXW_USER_BLT_WINDOW Win, uint64_t StartOff, SIZE_T Len)
{
    SIZE_T rel_start;
    SIZE_T rel_end;
    SIZE_T first_pg;
    SIZE_T end_pg;
    SIZE_T pg;

    if (Win == NULL || !Win->Mapped || Len == 0u ||
        StartOff < Win->MapStart ||
        StartOff - Win->MapStart > (uint64_t)Win->MapLen)
        return;
    rel_start = (SIZE_T)(StartOff - Win->MapStart);
    rel_end = (Len <= Win->MapLen - rel_start) ? (rel_start + Len) : Win->MapLen;
    if (rel_start < Win->DirtyMin)
        Win->DirtyMin = rel_start;
    if (rel_end > Win->DirtyMax)
        Win->DirtyMax = rel_end;
    first_pg = rel_start / NTASI_AGX_BO_UAT_PAGE_SIZE;
    end_pg = (rel_end + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
             NTASI_AGX_BO_UAT_PAGE_SIZE;
    if (end_pg > AGXW_USER_BLT_MAX_UAT_PAGES)
        end_pg = AGXW_USER_BLT_MAX_UAT_PAGES;
    for (pg = first_pg; pg < end_pg; pg++) {
        Win->DirtyUatMask[pg / 64u] |= (UINT64_C(1) << (pg % 64u));
    }
    Win->Dirty = TRUE;
}

static NTSTATUS AgxwUserBltResolveVirtualUatPageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    const AGXW_USER_BLT_WINDOW *Win, SIZE_T UatPageIndex,
    PPFN_NUMBER OutPfns, MEMORY_CACHING_TYPE *OutCacheType)
{
    const SIZE_T subpages = NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE;
    uint64_t page_offset = (uint64_t)UatPageIndex * NTASI_AGX_BO_UAT_PAGE_SIZE;
    uint64_t physical = 0u;
    MEMORY_CACHING_TYPE cache_type =
        Allocation->Plan.cached != 0u ? MmCached : MmWriteCombined;
    NTSTATUS status = STATUS_NOT_FOUND;
    SIZE_T s;

    for (s = 0u; s < subpages; s++)
        OutPfns[s] = 0u;
    if (OutCacheType != NULL)
        *OutCacheType = cache_type;
    if (Allocation->FallbackRecords != NULL &&
        UatPageIndex < Allocation->ShadowPageCount) {
        PAGXW_ALLOCATION_FALLBACK_RECORD rec =
            AgxwMemoryFallbackAtLocked(Allocation, UatPageIndex);
        if (rec != NULL && rec->Page.bound != 0u) {
            /* Fast path for read-only Blt sources whose canonical pixels are
             * already in the VidMm 4 KiB source pages (gpu_dirty == 0, e.g.
             * after AgxwPrimaryWritesComplete copied Backing -> Alias): map
             * the 4 source PFNs directly instead of copying 16 KiB back from
             * Alias -> Backing one page at a time for every scanline band. */
            if (!Win->IsWrite && rec->Page.gpu_dirty == 0u &&
                rec->Alias.Mdl != NULL &&
                (rec->Alias.Mdl->MdlFlags & MDL_PAGES_LOCKED) != 0 &&
                rec->Page.source_count == subpages &&
                AgxwMemorySourceAliasMatches(&rec->Alias, rec->Page.source_pa)) {
                const PFN_NUMBER *src_pfns = MmGetMdlPfnArray(rec->Alias.Mdl);
                if (src_pfns != NULL) {
                    for (s = 0u; s < subpages; s++)
                        OutPfns[s] = src_pfns[s];
                    if (OutCacheType != NULL)
                        *OutCacheType = rec->Alias.CacheType;
                    return STATUS_SUCCESS;
                }
            }
            if (rec->Backing.PhysicalPages != NULL &&
                rec->Backing.PhysicalPages[0] != 0u) {
                /* If Alias holds canonical bytes (gpu_dirty == 0), sync Alias ->
                 * Backing before mapping Backing so partial writes never flush
                 * stale shadow bytes back over Alias. */
                if (rec->Page.gpu_dirty == 0u) {
                    NTSTATUS sync_status = AgxwSyncAllocationShadowRunForGpuLocked(
                        Adapter, Allocation, UatPageIndex, 1u);
                    if (!NT_SUCCESS(sync_status))
                        return sync_status;
                }
                physical = rec->Backing.PhysicalPages[0];
                cache_type = rec->Backing.CacheType;
                status = STATUS_SUCCESS;
            }
        }
    }
    if (!NT_SUCCESS(status) && Win->RootPhysical != 0u &&
        Win->VirtualAddress != 0u &&
        Win->VirtualAddress <= UINT64_MAX - page_offset) {
        status = AgxwMemoryPagingVirtualWalkRootCachedLocked(
            Adapter, Win->VmId, Win->RootPhysical,
            Win->VirtualAddress + page_offset,
            Win->IsWrite ? NTASI_AGX_UAT_PERM_W : NTASI_AGX_UAT_PERM_R,
            Win->WalkCache, &physical, NULL);
    }
    if (!NT_SUCCESS(status) && Win->ProcessHandle != NULL &&
        Win->VirtualAddress != 0u &&
        Win->VirtualAddress <= UINT64_MAX - page_offset) {
        enum agxw_direct_cache_class cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
        status = AgxwDirectBindingResolveAllocationLocked(
            Adapter, Win->ProcessHandle, Allocation,
            Win->VirtualAddress + page_offset, &physical, &cache_class);
    }
    if (!NT_SUCCESS(status))
        return status;
    if (physical == 0u ||
        (physical & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u ||
        physical > AGXW_PHYSICAL_ADDRESS_LIMIT - NTASI_AGX_BO_UAT_PAGE_SIZE)
        return STATUS_INVALID_ADDRESS;
    {
        PFN_NUMBER base_pfn = (PFN_NUMBER)(physical >> PAGE_SHIFT);
        for (s = 0u; s < subpages; s++)
            OutPfns[s] = base_pfn + (PFN_NUMBER)s;
    }
    if (OutCacheType != NULL)
        *OutCacheType = cache_type;
    return STATUS_SUCCESS;
}

static AGXW_USER_BLT_NO_SIMD NTSTATUS AgxwUserBltWindowEnsureLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    PAGXW_USER_BLT_WINDOW Win, uint64_t Offset, SIZE_T NeedBytes,
    PUCHAR *OutPtr, SIZE_T *OutAvailBytes)
{
    const SIZE_T max_win_bytes = (SIZE_T)AGXW_USER_BLT_CHUNK_PAGES * PAGE_SIZE;
    const SIZE_T fallback_win_bytes =
        (SIZE_T)AGXW_USER_BLT_FALLBACK_CHUNK_PAGES * PAGE_SIZE;
    uint64_t align_mask;
    uint64_t page_start;
    uint64_t avail;
    SIZE_T map_bytes;
    SIZE_T avail_from_offset;

    if (OutPtr != NULL)
        *OutPtr = NULL;
    if (OutAvailBytes != NULL)
        *OutAvailBytes = 0u;
    if (Adapter == NULL || Allocation == NULL || Win == NULL ||
        OutPtr == NULL || NeedBytes == 0u ||
        Offset >= Allocation->Plan.allocation_size ||
        (uint64_t)NeedBytes > Allocation->Plan.allocation_size - Offset)
        return STATUS_INVALID_PARAMETER;

    if (Win->Mapped && Offset >= Win->MapStart &&
        Offset - Win->MapStart <= (uint64_t)Win->MapLen) {
        SIZE_T rel = (SIZE_T)(Offset - Win->MapStart);
        avail_from_offset = Win->MapLen - rel;
        if (avail_from_offset >= NeedBytes) {
            *OutPtr = Win->Bytes + rel;
            if (OutAvailBytes != NULL)
                *OutAvailBytes = avail_from_offset;
            return STATUS_SUCCESS;
        }
    }

    AgxwUserBltWindowFlushAndUnmapLocked(Adapter, Allocation, Win);

    align_mask = (Win->Mode == AGXW_USER_BLT_MODE_VIRTUAL)
                     ? (uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)
                     : (uint64_t)(PAGE_SIZE - 1u);
    page_start = Offset & ~align_mask;
    if ((Offset - page_start) + (uint64_t)NeedBytes > (uint64_t)max_win_bytes)
        return STATUS_INVALID_BUFFER_SIZE;
    avail = Allocation->Plan.allocation_size - page_start;
    map_bytes = avail > (uint64_t)max_win_bytes ? max_win_bytes : (SIZE_T)avail;
    map_bytes = (map_bytes + PAGE_SIZE - 1u) & ~(SIZE_T)(PAGE_SIZE - 1u);
    if ((uint64_t)map_bytes > avail)
        map_bytes = (SIZE_T)avail;

    if (Win->Mode == AGXW_USER_BLT_MODE_LOCAL) {
        uint64_t physical = 0u;
        PHYSICAL_ADDRESS pa;
        PVOID mapping;

        /* Honor S8: G17 local pool pages are strictly write-combined. */
        if (AgxwUsesAgx3Backend(Adapter) && Allocation->Plan.cached != 0u)
            return STATUS_INVALID_PARAMETER;
        if (agxw_backing_pool_local_transfer_physical(
                &Adapter->BackingPoolPartition, Win->Base, page_start,
                (uint64_t)map_bytes, &physical) != AGXW_BACKING_POOL_OK)
            return STATUS_INVALID_ADDRESS;
        pa.QuadPart = (LONGLONG)physical;
        mapping = MmMapIoSpaceEx(
            pa, map_bytes, PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (mapping == NULL && map_bytes > fallback_win_bytes &&
            (Offset - page_start) + (uint64_t)NeedBytes <=
                (uint64_t)fallback_win_bytes) {
            map_bytes = fallback_win_bytes;
            mapping = MmMapIoSpaceEx(
                pa, map_bytes, PAGE_READWRITE | PAGE_WRITECOMBINE);
        }
        if (mapping == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        Win->IoMapping = mapping;
        Win->IoMapBytes = map_bytes;
        Win->MappedCacheType = MmWriteCombined;
        Win->Bytes = (PUCHAR)mapping;
    } else if (Win->Mode == AGXW_USER_BLT_MODE_APERTURE) {
        NTSTATUS status;

        if (Win->Mdl == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        status = AgxwCddMapWholeLocked(
            Adapter, Allocation, Win->Base + page_start, map_bytes, Win->Mdl,
            AGXW_USER_BLT_CHUNK_PAGES, &Win->Span);
        if (status == STATUS_INSUFFICIENT_RESOURCES &&
            map_bytes > fallback_win_bytes &&
            (Offset - page_start) + (uint64_t)NeedBytes <=
                (uint64_t)fallback_win_bytes) {
            map_bytes = fallback_win_bytes;
            status = AgxwCddMapWholeLocked(
                Adapter, Allocation, Win->Base + page_start, map_bytes,
                Win->Mdl, AGXW_USER_BLT_CHUNK_PAGES, &Win->Span);
        }
        if (!NT_SUCCESS(status))
            return status;
        Win->MappedCacheType =
            Allocation->Plan.cached != 0u ? MmCached : MmWriteCombined;
        if (!Win->IsWrite && Win->MappedCacheType == MmCached &&
            Win->Span.Mdl != NULL) {
            KeFlushIoBuffers(Win->Span.Mdl, TRUE, TRUE);
            KeMemoryBarrier();
        }
        Win->Bytes = Win->Span.Bytes;
    } else if (Win->Mode == AGXW_USER_BLT_MODE_VIRTUAL) {
        SIZE_T uat_pages = (map_bytes + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
                           NTASI_AGX_BO_UAT_PAGE_SIZE;
        SIZE_T first_uat = (SIZE_T)(page_start / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T subpage_count;
        SIZE_T packed_uat = 0u;
        PPFN_NUMBER pfns;
        SIZE_T u;
        SIZE_T dst_idx = 0u;
        MEMORY_CACHING_TYPE win_cache_type = MmWriteCombined;
        PVOID mapping;
        NTSTATUS status;

        if (Win->Mdl == NULL || uat_pages == 0u ||
            uat_pages * (NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE) >
                AGXW_USER_BLT_CHUNK_PAGES)
            return STATUS_INSUFFICIENT_RESOURCES;

        RtlZeroMemory(&Win->Span, sizeof(Win->Span));
        pfns = MmGetMdlPfnArray(Win->Mdl);
        for (u = 0u; u < uat_pages; u++) {
            PFN_NUMBER page_pfns[NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE];
            MEMORY_CACHING_TYPE page_cache = MmWriteCombined;
            SIZE_T s;

            status = AgxwUserBltResolveVirtualUatPageLocked(
                Adapter, Allocation, Win, first_uat + u, page_pfns,
                &page_cache);
            if (!NT_SUCCESS(status)) {
                if (u == 0u)
                    return status;
                break;
            }
            if (u == 0u) {
                win_cache_type = page_cache;
            } else if (page_cache != win_cache_type) {
                /* Never mix MmCached shadow pages and MmWriteCombined direct
                 * pages inside one MDL mapping. Stop the window cleanly here. */
                break;
            }
            for (s = 0u; s < (NTASI_AGX_BO_UAT_PAGE_SIZE / PAGE_SIZE); s++) {
                pfns[dst_idx++] = page_pfns[s];
            }
            packed_uat++;
        }
        map_bytes = packed_uat * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
        if ((uint64_t)map_bytes > avail)
            map_bytes = (SIZE_T)avail;
        subpage_count = (map_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;
        if (subpage_count == 0u || subpage_count > dst_idx)
            return STATUS_INSUFFICIENT_RESOURCES;

        MmInitializeMdl(Win->Mdl, NULL, (ULONG)(subpage_count * PAGE_SIZE));
        Win->Mdl->MdlFlags |= MDL_PAGES_LOCKED;
        mapping = MmMapLockedPagesSpecifyCache(
            Win->Mdl, KernelMode, win_cache_type, NULL, FALSE,
            NormalPagePriority | MdlMappingNoExecute);
        if (mapping == NULL && subpage_count > AGXW_USER_BLT_FALLBACK_CHUNK_PAGES) {
            subpage_count = AGXW_USER_BLT_FALLBACK_CHUNK_PAGES;
            map_bytes = subpage_count * PAGE_SIZE;
            if ((uint64_t)map_bytes > avail)
                map_bytes = (SIZE_T)avail;
            MmInitializeMdl(Win->Mdl, NULL, (ULONG)(subpage_count * PAGE_SIZE));
            Win->Mdl->MdlFlags |= MDL_PAGES_LOCKED;
            mapping = MmMapLockedPagesSpecifyCache(
                Win->Mdl, KernelMode, win_cache_type, NULL, FALSE,
                NormalPagePriority | MdlMappingNoExecute);
        }
        if (mapping == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        Win->Span.Mapping = mapping;
        Win->Span.Bytes = (PUCHAR)mapping;
        Win->Span.ByteCount = map_bytes;
        Win->Span.Mdl = Win->Mdl;
        Win->MappedCacheType = win_cache_type;
        if (!Win->IsWrite && win_cache_type == MmCached) {
            KeFlushIoBuffers(Win->Mdl, TRUE, TRUE);
            KeMemoryBarrier();
        }
        Win->Bytes = (PUCHAR)mapping;
    } else {
        return STATUS_INVALID_DEVICE_STATE;
    }

    Win->MapStart = page_start;
    Win->MapLen = map_bytes;
    Win->DirtyMin = MAXSIZE_T;
    Win->DirtyMax = 0u;
    RtlZeroMemory(Win->DirtyUatMask, sizeof(Win->DirtyUatMask));
    Win->Mapped = TRUE;
    Win->Dirty = FALSE;
    avail_from_offset = Win->MapLen - (SIZE_T)(Offset - page_start);
    if (OutAvailBytes == NULL && avail_from_offset < NeedBytes) {
        AgxwUserBltWindowFlushAndUnmapLocked(Adapter, Allocation, Win);
        return STATUS_INVALID_BUFFER_SIZE;
    }
    *OutPtr = Win->Bytes + (SIZE_T)(Offset - page_start);
    if (OutAvailBytes != NULL)
        *OutAvailBytes = avail_from_offset;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwUserBltResolveSurfaceLocked(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle, AGXW_ALLOCATION *Allocation,
    ULONG RecordedFlags, ULONG LocalFlagBit, ULONG ApertureFlagBit,
    uint64_t RecordedOffset, uint64_t VirtualAddress,
    AGXW_USER_BLT_MODE *OutMode, uint64_t *OutBase,
    uint64_t *OutRootPhysical)
{
    uint64_t validated = 0u;
    uint64_t aperture = 0u;
    uint64_t root_physical = 0u;
    NTSTATUS status;

    if (OutMode != NULL)
        *OutMode = AGXW_USER_BLT_MODE_NONE;
    if (OutBase != NULL)
        *OutBase = 0u;
    if (OutRootPhysical != NULL)
        *OutRootPhysical = 0u;
    if (Adapter == NULL || Allocation == NULL || OutMode == NULL ||
        OutBase == NULL || OutRootPhysical == NULL ||
        !AgxwAllocationValid(Allocation, Adapter) ||
        !Allocation->Describable || Allocation->Width == 0u ||
        Allocation->Height == 0u ||
        InterlockedCompareExchange(&Allocation->DestroyPending, 0, 0) != 0 ||
        InterlockedCompareExchange(&Allocation->BackingRevoked, 0, 0) != 0)
        return STATUS_INVALID_PARAMETER;

    /* 1. Explicit Local Segment 2 physical hint from pPresent->pAllocationInfo. */
    if ((RecordedFlags & LocalFlagBit) != 0u && RecordedOffset != 0u &&
        AgxwG17LocalPoolReady(Adapter)) {
        if (agxw_backing_pool_local_transfer_physical(
                &Adapter->BackingPoolPartition, RecordedOffset, 0u,
                Allocation->Plan.allocation_size, &validated) ==
            AGXW_BACKING_POOL_OK) {
            *OutMode = AGXW_USER_BLT_MODE_LOCAL;
            *OutBase = validated;
            return STATUS_SUCCESS;
        }
    }

    /* 2. Explicit Aperture Segment 1 offset hint from pPresent->pAllocationInfo. */
    if ((RecordedFlags & ApertureFlagBit) != 0u &&
        RecordedOffset < (uint64_t)Adapter->ApertureSegmentSize &&
        Allocation->Plan.allocation_size <=
            (uint64_t)Adapter->ApertureSegmentSize - RecordedOffset &&
        NT_SUCCESS(AgxwCddWholePagesValidLocked(
            Adapter, RecordedOffset, (SIZE_T)Allocation->Plan.allocation_size))) {
        *OutMode = AGXW_USER_BLT_MODE_APERTURE;
        *OutBase = RecordedOffset;
        return STATUS_SUCCESS;
    }

    /* 3. Native-local allocation without explicit segment hint: resolve via
     *    direct-binding registry or UAT page-table walk. */
    if (Allocation->Plan.native_local != 0u && AgxwG17LocalPoolReady(Adapter) &&
        ProcessHandle != NULL && VirtualAddress != 0u) {
        uint64_t page_va =
            VirtualAddress & ~(uint64_t)(AGXW_DIRECT_BINDING_PAGE_SIZE - 1u);
        uint64_t physical = 0u;
        enum agxw_direct_cache_class cache_class = AGXW_DIRECT_CACHE_UNKNOWN;

        if (page_va == VirtualAddress) {
            status = AgxwDirectBindingResolveAllocationLocked(
                Adapter, ProcessHandle, Allocation, page_va, &physical,
                &cache_class);
            if (!NT_SUCCESS(status) &&
                AgxwProcessPagingRootLocked(Adapter, ProcessHandle,
                                            &root_physical)) {
                status = AgxwMemoryPagingVirtualWalkRootLocked(
                    Adapter, root_physical, page_va, NTASI_AGX_UAT_PERM_R,
                    &physical, NULL);
            }
            if (NT_SUCCESS(status) &&
                agxw_backing_pool_local_transfer_physical(
                    &Adapter->BackingPoolPartition, physical, 0u,
                    Allocation->Plan.allocation_size, &validated) ==
                    AGXW_BACKING_POOL_OK) {
                *OutMode = AGXW_USER_BLT_MODE_LOCAL;
                *OutBase = validated;
                return STATUS_SUCCESS;
            }
        }
    }

    /* 4. Aperture Segment 1 ledger lookup (works for GDISURFACE/SHADOWSURFACE
     *    owned by win32k/DWM even when SegmentId==0 and VA==0). */
    status = AgxwResolveDisplayApertureOffsetLocked(
        Adapter, Allocation, (SIZE_T)Allocation->Plan.allocation_size,
        &aperture, NULL);
    if (NT_SUCCESS(status) &&
        aperture < (uint64_t)Adapter->ApertureSegmentSize &&
        Allocation->Plan.allocation_size <=
            (uint64_t)Adapter->ApertureSegmentSize - aperture) {
        *OutMode = AGXW_USER_BLT_MODE_APERTURE;
        *OutBase = aperture;
        return STATUS_SUCCESS;
    }

    /* 5. Segment-0 implicit system memory (non-AccessedPhysically GPUVA
     *    backbuffers on 16-resource unified platforms such as J514s/T6030):
     *    walk the process UAT page table and/or allocation shadow records. */
    root_physical = 0u;
    if (ProcessHandle != NULL)
        (VOID)AgxwProcessPagingRootLocked(Adapter, ProcessHandle, &root_physical);
    if ((VirtualAddress != 0u &&
         (VirtualAddress & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) == 0u &&
         (root_physical != 0u || ProcessHandle != NULL)) ||
        (Allocation->FallbackRecords != NULL &&
         Allocation->ShadowPageCount != 0u)) {
        *OutMode = AGXW_USER_BLT_MODE_VIRTUAL;
        *OutBase = 0u;
        *OutRootPhysical = root_physical;
        return STATUS_SUCCESS;
    }

    return STATUS_NOT_FOUND;
}

static AGXW_USER_BLT_NO_SIMD VOID AgxwUserBltStretchRow(
    PUCHAR Dst, const UCHAR *SrcRow, LONG DstXStart, LONG DstXEnd,
    LONG DstRectLeft, int64_t DstWidth, LONG SrcRectLeft, int64_t SrcWidth,
    LONG SrcMaxWidth, BOOLEAN SwapRb, BOOLEAN ForceOpaque)
{
    const uint32_t alpha32 = ForceOpaque ? UINT32_C(0xFF000000) : 0u;
    LONG x;

    for (x = DstXStart; x < DstXEnd; x++) {
        int64_t sx = (int64_t)SrcRectLeft +
                     (((int64_t)(x - DstRectLeft) * SrcWidth) / DstWidth);
        uint32_t v;

        if (sx < 0)
            sx = 0;
        else if (sx >= (int64_t)SrcMaxWidth)
            sx = (int64_t)SrcMaxWidth - 1;
        v = *(const uint32_t *)(SrcRow + (SIZE_T)sx * 4u);
        if (SwapRb) {
            v = (v & UINT32_C(0xFF00FF00)) |
                ((v & UINT32_C(0x00FF0000)) >> 16) |
                ((v & UINT32_C(0x000000FF)) << 16);
        }
        *(uint32_t *)(Dst + (SIZE_T)(x - DstXStart) * 4u) = v | alpha32;
    }
}

_Use_decl_annotations_
AGXW_USER_BLT_NO_SIMD
NTSTATUS AgxwExecuteUserBltPresent(
    PAGXW_ADAPTER Adapter, HANDLE ProcessHandle, uint32_t VmId,
    PAGXW_CDD_DMA_PRIVATE Record)
{
    AGXW_ALLOCATION *source = NULL;
    AGXW_ALLOCATION *destination = NULL;
    AGXW_USER_BLT_MODE src_mode = AGXW_USER_BLT_MODE_NONE;
    AGXW_USER_BLT_MODE dst_mode = AGXW_USER_BLT_MODE_NONE;
    uint64_t src_base = 0u;
    uint64_t dst_base = 0u;
    uint64_t src_root = 0u;
    uint64_t dst_root = 0u;
    BOOLEAN src_rgba = FALSE;
    BOOLEAN dst_rgba = FALSE;
    BOOLEAN src_opaque = FALSE;
    BOOLEAN dst_opaque = FALSE;
    BOOLEAN swap_rb = FALSE;
    BOOLEAN force_opaque = FALSE;
    uint64_t src_pitch;
    uint64_t dst_pitch;
    RECT src_rect;
    RECT dst_rect;
    int64_t src_w = 0;
    int64_t src_h = 0;
    int64_t dst_w = 0;
    int64_t dst_h = 0;
    BOOLEAN same_size = FALSE;
    AGXW_USER_BLT_WINDOW src_win;
    AGXW_USER_BLT_WINDOW dst_win;
    PMDL src_mdl = NULL;
    PMDL dst_mdl = NULL;
    struct ntasi_agx_uat_walk_cache *walk_cache = NULL;
    uint64_t min_dst_off = UINT64_MAX;
    uint64_t max_dst_off = 0u;
    BOOLEAN wrote_any = FALSE;
    NTSTATUS status = STATUS_SUCCESS;
    UINT ri;

    RtlZeroMemory(&src_win, sizeof(src_win));
    RtlZeroMemory(&dst_win, sizeof(dst_win));

    if (Adapter == NULL || Record == NULL ||
        Record->SourceAllocation == NULL ||
        Record->DestinationAllocation == NULL ||
        Record->RectCount == 0u ||
        Record->RectCount > AGXW_CDD_PRESENT_MAX_RECTS ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;

    AgxwMemoryLock(Adapter);
    if (Adapter->Stopping || !Adapter->Started || !Adapter->HardwarePrepared) {
        status = STATUS_DEVICE_NOT_READY;
        goto unlock;
    }

    source = AgxwAllocationFromDriverHandle(Record->SourceAllocation, Adapter);
    destination =
        AgxwAllocationFromDriverHandle(Record->DestinationAllocation, Adapter);
    if (source == NULL || destination == NULL || source == destination) {
        status = STATUS_INVALID_PARAMETER;
        goto unlock;
    }

    if (!AgxwUserBltFormatSupported(source->Format, &src_rgba, &src_opaque) ||
        !AgxwUserBltFormatSupported(destination->Format, &dst_rgba,
                                    &dst_opaque)) {
        status = STATUS_GRAPHICS_CANNOTCOLORCONVERT;
        goto unlock;
    }

    status = AgxwUserBltResolveSurfaceLocked(
        Adapter, ProcessHandle, source, Record->Flags,
        AGXW_USER_BLT_FLAG_SRC_LOCAL, AGXW_USER_BLT_FLAG_SRC_APERTURE,
        Record->SourceApertureOffset, Record->SourceVirtualAddress,
        &src_mode, &src_base, &src_root);
    if (!NT_SUCCESS(status))
        goto unlock;

    status = AgxwUserBltResolveSurfaceLocked(
        Adapter, ProcessHandle, destination, Record->Flags,
        AGXW_USER_BLT_FLAG_DST_LOCAL, AGXW_USER_BLT_FLAG_DST_APERTURE,
        Record->DestinationApertureOffset, Record->DestinationVirtualAddress,
        &dst_mode, &dst_base, &dst_root);
    if (!NT_SUCCESS(status))
        goto unlock;

    src_pitch = (uint64_t)agxw_alloc_pitch(
        (uint32_t)source->Width, source->Plan.flags);
    dst_pitch = (uint64_t)agxw_alloc_pitch(
        (uint32_t)destination->Width, destination->Plan.flags);
    if (src_pitch == 0u || dst_pitch == 0u ||
        src_pitch > UINT64_MAX / (uint64_t)source->Height ||
        dst_pitch > UINT64_MAX / (uint64_t)destination->Height ||
        src_pitch * (uint64_t)source->Height > source->Plan.allocation_size ||
        dst_pitch * (uint64_t)destination->Height >
            destination->Plan.allocation_size) {
        status = STATUS_INVALID_BUFFER_SIZE;
        goto unlock;
    }

    src_rect = Record->SourceRect;
    dst_rect = Record->DestinationRect;
    if (src_rect.left < 0) src_rect.left = 0;
    if (src_rect.top < 0) src_rect.top = 0;
    if (src_rect.right > (LONG)source->Width)
        src_rect.right = (LONG)source->Width;
    if (src_rect.bottom > (LONG)source->Height)
        src_rect.bottom = (LONG)source->Height;
    src_w = (int64_t)src_rect.right - (int64_t)src_rect.left;
    src_h = (int64_t)src_rect.bottom - (int64_t)src_rect.top;
    dst_w = (int64_t)dst_rect.right - (int64_t)dst_rect.left;
    dst_h = (int64_t)dst_rect.bottom - (int64_t)dst_rect.top;
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        status = STATUS_SUCCESS;
        goto unlock;
    }

    /* If source lives in Aperture and still has GPU-dirty shadow pages, flush
     * them into the source's canonical Aperture backing before reading. */
    if (src_mode == AGXW_USER_BLT_MODE_APERTURE &&
        source->FallbackRecords != NULL) {
        SIZE_T spg;
        for (spg = 0u; spg < source->ShadowPageCount; ) {
            PAGXW_ALLOCATION_FALLBACK_RECORD sr =
                AgxwMemoryFallbackAtLocked(source, spg);
            SIZE_T send;
            if (sr == NULL || sr->Page.bound == 0u || sr->Page.gpu_dirty == 0u) {
                spg++;
                continue;
            }
            send = spg + 1u;
            while (send < source->ShadowPageCount) {
                PAGXW_ALLOCATION_FALLBACK_RECORD nsr =
                    AgxwMemoryFallbackAtLocked(source, send);
                if (nsr == NULL || nsr->Page.bound == 0u || nsr->Page.gpu_dirty == 0u)
                    break;
                send++;
            }
            (VOID)AgxwMemoryCopyShadowRunToSourceLocked(
                Adapter, source, spg, send - spg);
            spg = send;
        }
    }

    /* If destination lives in Aperture and has GPU-dirty shadow pages that
     * overlap the destination rects, flush them to Aperture before the Blt so
     * partial-rect or disjoint-rect copies never clobber untouched GPU pixels
     * when shadow slabs are re-synced after the Blt. */
    if (dst_mode == AGXW_USER_BLT_MODE_APERTURE &&
        destination->FallbackRecords != NULL) {
        uint64_t pre_min = UINT64_MAX;
        uint64_t pre_max = 0u;
        for (ri = 0u; ri < Record->RectCount; ri++) {
            RECT r = Record->DestinationRects[ri];
            if (r.left < dst_rect.left) r.left = dst_rect.left;
            if (r.top < dst_rect.top) r.top = dst_rect.top;
            if (r.right > dst_rect.right) r.right = dst_rect.right;
            if (r.bottom > dst_rect.bottom) r.bottom = dst_rect.bottom;
            if (r.left < 0) r.left = 0;
            if (r.top < 0) r.top = 0;
            if (r.right > (LONG)destination->Width)
                r.right = (LONG)destination->Width;
            if (r.bottom > (LONG)destination->Height)
                r.bottom = (LONG)destination->Height;
            if (r.left >= r.right || r.top >= r.bottom)
                continue;
            {
                uint64_t r_start = (uint64_t)r.top * dst_pitch +
                                   (uint64_t)r.left * 4u;
                uint64_t r_end = (uint64_t)(r.bottom - 1) * dst_pitch +
                                 (uint64_t)r.right * 4u;
                if (r_start < pre_min)
                    pre_min = r_start;
                if (r_end > pre_max)
                    pre_max = r_end;
            }
        }
        if (pre_max > pre_min) {
            SIZE_T dpg_start = (SIZE_T)(pre_min / NTASI_AGX_BO_UAT_PAGE_SIZE);
            SIZE_T dpg_end = (SIZE_T)((pre_max + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
                                      NTASI_AGX_BO_UAT_PAGE_SIZE);
            SIZE_T dpg;
            if (dpg_end > destination->ShadowPageCount)
                dpg_end = destination->ShadowPageCount;
            for (dpg = dpg_start; dpg < dpg_end; ) {
                PAGXW_ALLOCATION_FALLBACK_RECORD dr =
                    AgxwMemoryFallbackAtLocked(destination, dpg);
                SIZE_T dend;
                if (dr == NULL || dr->Page.bound == 0u ||
                    dr->Page.gpu_dirty == 0u || dr->NonPrimaryWriteRefs != 0u) {
                    dpg++;
                    continue;
                }
                dend = dpg + 1u;
                while (dend < dpg_end) {
                    PAGXW_ALLOCATION_FALLBACK_RECORD ndr =
                        AgxwMemoryFallbackAtLocked(destination, dend);
                    if (ndr == NULL || ndr->Page.bound == 0u ||
                        ndr->Page.gpu_dirty == 0u || ndr->NonPrimaryWriteRefs != 0u)
                        break;
                    dend++;
                }
                (VOID)AgxwMemoryCopyShadowRunToSourceLocked(
                    Adapter, destination, dpg, dend - dpg);
                dpg = dend;
            }
        }
    }

    {
        const SIZE_T mdl_bytes =
            sizeof(MDL) + (SIZE_T)AGXW_USER_BLT_CHUNK_PAGES * sizeof(PFN_NUMBER);
        if (src_mode != AGXW_USER_BLT_MODE_LOCAL) {
            src_mdl = (PMDL)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, mdl_bytes, AGXW_USER_BLT_MDL_TAG);
            if (src_mdl == NULL) {
                status = STATUS_INSUFFICIENT_RESOURCES;
                goto unlock;
            }
        }
        if (dst_mode != AGXW_USER_BLT_MODE_LOCAL) {
            dst_mdl = (PMDL)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, mdl_bytes, AGXW_USER_BLT_MDL_TAG);
            if (dst_mdl == NULL) {
                status = STATUS_INSUFFICIENT_RESOURCES;
                goto unlock;
            }
        }
        if (src_mode == AGXW_USER_BLT_MODE_VIRTUAL ||
            dst_mode == AGXW_USER_BLT_MODE_VIRTUAL) {
            walk_cache = (struct ntasi_agx_uat_walk_cache *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, sizeof(*walk_cache),
                AGXW_USER_BLT_WALK_TAG);
            if (walk_cache != NULL)
                RtlZeroMemory(walk_cache, sizeof(*walk_cache));
        }
    }

    src_win.Mode = src_mode;
    src_win.IsWrite = FALSE;
    src_win.VmId = VmId;
    src_win.Base = src_base;
    src_win.RootPhysical = src_root;
    src_win.VirtualAddress = Record->SourceVirtualAddress;
    src_win.ProcessHandle = ProcessHandle;
    src_win.WalkCache = walk_cache;
    src_win.Mdl = src_mdl;

    dst_win.Mode = dst_mode;
    dst_win.IsWrite = TRUE;
    dst_win.VmId = VmId;
    dst_win.Base = dst_base;
    dst_win.RootPhysical = dst_root;
    dst_win.VirtualAddress = Record->DestinationVirtualAddress;
    dst_win.ProcessHandle = ProcessHandle;
    dst_win.WalkCache = walk_cache;
    dst_win.Mdl = dst_mdl;

    swap_rb = (src_rgba != dst_rgba) ? TRUE : FALSE;
    force_opaque = (src_opaque || dst_opaque) ? TRUE : FALSE;
    same_size = (src_w == dst_w && src_h == dst_h) ? TRUE : FALSE;

    for (ri = 0u; ri < Record->RectCount && NT_SUCCESS(status); ri++) {
        RECT r = Record->DestinationRects[ri];
        LONG y;

        if (r.left < dst_rect.left) r.left = dst_rect.left;
        if (r.top < dst_rect.top) r.top = dst_rect.top;
        if (r.right > dst_rect.right) r.right = dst_rect.right;
        if (r.bottom > dst_rect.bottom) r.bottom = dst_rect.bottom;
        if (r.left < 0) r.left = 0;
        if (r.top < 0) r.top = 0;
        if (r.right > (LONG)destination->Width)
            r.right = (LONG)destination->Width;
        if (r.bottom > (LONG)destination->Height)
            r.bottom = (LONG)destination->Height;
        if (r.right <= r.left || r.bottom <= r.top)
            continue;

        for (y = r.top; y < r.bottom && NT_SUCCESS(status); ) {
            SIZE_T pixels = (SIZE_T)(r.right - r.left);
            SIZE_T row_bytes = pixels * 4u;
            uint64_t dst_off =
                (uint64_t)y * dst_pitch + (uint64_t)r.left * 4u;
            PUCHAR dst_ptr = NULL;
            PUCHAR src_ptr = NULL;

            if (InterlockedCompareExchange(&destination->BackingRevoked, 0, 0) != 0 ||
                InterlockedCompareExchange(&source->BackingRevoked, 0, 0) != 0) {
                status = STATUS_CANCELLED;
                break;
            }

            if (same_size) {
                int64_t sy = (int64_t)src_rect.top + ((int64_t)y - (int64_t)dst_rect.top);
                int64_t sx = (int64_t)src_rect.left + ((int64_t)r.left - (int64_t)dst_rect.left);
                uint64_t src_off;
                SIZE_T dst_avail = 0u;
                SIZE_T src_avail = 0u;

                if (sy < 0 || sy >= (int64_t)source->Height ||
                    sx < 0 || sx + (int64_t)pixels > (int64_t)source->Width) {
                    y++;
                    continue;
                }
                src_off = (uint64_t)sy * src_pitch + (uint64_t)sx * 4u;
                status = AgxwUserBltWindowEnsureLocked(
                    Adapter, destination, &dst_win, dst_off, row_bytes,
                    &dst_ptr, &dst_avail);
                if (!NT_SUCCESS(status))
                    break;
                status = AgxwUserBltWindowEnsureLocked(
                    Adapter, source, &src_win, src_off, row_bytes,
                    &src_ptr, &src_avail);
                if (!NT_SUCCESS(status))
                    break;

                if (dst_avail >= row_bytes && src_avail >= row_bytes) {
                    SIZE_T max_rows = (SIZE_T)(r.bottom - y);
                    SIZE_T dst_rows;
                    SIZE_T src_rows;
                    uint64_t band_end_off;
                    BOOLEAN band_copied = FALSE;

                    if ((int64_t)max_rows > (int64_t)source->Height - sy)
                        max_rows = (SIZE_T)((int64_t)source->Height - sy);
                    dst_rows = 1u + (dst_avail - row_bytes) / (SIZE_T)dst_pitch;
                    src_rows = 1u + (src_avail - row_bytes) / (SIZE_T)src_pitch;
                    if (dst_rows < max_rows)
                        max_rows = dst_rows;
                    if (src_rows < max_rows)
                        max_rows = src_rows;

#if defined(_M_ARM64) && defined(_KERNEL_MODE)
                    {
                        AGXW_G17_PRIMARY_POOL *pool = Adapter->G17PrimaryPool;
                        if (pool != NULL && pool->SnapHelperCount > 0u &&
                            max_rows >= 32u &&
                            (uint64_t)max_rows * (uint64_t)row_bytes >=
                                (512u << 10)) {
                            ULONG n_helpers = pool->SnapHelperCount;
                            ULONG n_threads = n_helpers + 1u;
                            SIZE_T slice_rows =
                                (max_rows + n_threads - 1u) / n_threads;
                            SIZE_T c_to = slice_rows > max_rows
                                              ? max_rows
                                              : slice_rows;
                            BOOLEAN clean_poc =
                                (dst_win.Mode != AGXW_USER_BLT_MODE_LOCAL &&
                                 dst_win.Mode != AGXW_USER_BLT_MODE_VIRTUAL &&
                                 dst_win.MappedCacheType == MmCached)
                                    ? TRUE
                                    : FALSE;
                            ULONG hi;

                            pool->SnapBltActive = TRUE;
                            pool->SnapBltDst = dst_ptr;
                            pool->SnapBltSrc = src_ptr;
                            pool->SnapBltDstPitch = (SIZE_T)dst_pitch;
                            pool->SnapBltSrcPitch = (SIZE_T)src_pitch;
                            pool->SnapBltPixels = pixels;
                            pool->SnapBltSwapRb = swap_rb;
                            pool->SnapBltForceOpaque = force_opaque;
                            pool->SnapBltCleanDstPoc = clean_poc;
                            for (hi = 0u; hi < n_helpers; hi++) {
                                SIZE_T s_from = (SIZE_T)(hi + 1u) * slice_rows;
                                SIZE_T s_to = (hi + 1u == n_helpers)
                                                  ? max_rows
                                                  : (s_from + slice_rows);
                                if (s_from > max_rows)
                                    s_from = max_rows;
                                if (s_to > max_rows)
                                    s_to = max_rows;
                                pool->SnapSliceFrom[hi] = s_from;
                                pool->SnapSliceTo[hi] = s_to;
                            }
                            (VOID)InterlockedExchange(
                                &pool->SnapRemaining, (LONG)n_helpers);
                            KeMemoryBarrier();
                            for (hi = 0u; hi < n_helpers; hi++) {
                                (VOID)KeSetEvent(
                                    &pool->SnapWakeEvents[hi],
                                    IO_NO_INCREMENT, FALSE);
                            }
                            AgxwUserBltCopyBand(
                                dst_ptr, (SIZE_T)dst_pitch,
                                src_ptr, (SIZE_T)src_pitch,
                                pixels, 0u, c_to, swap_rb, force_opaque,
                                clean_poc);
                            (VOID)KeWaitForSingleObject(
                                &pool->SnapDoneEvent, Executive,
                                KernelMode, FALSE, NULL);
                            pool->SnapBltActive = FALSE;
                            band_copied = TRUE;
                            if (!clean_poc) {
                                AgxwUserBltMarkDirtyRange(
                                    &dst_win, dst_off,
                                    (max_rows - 1u) * (SIZE_T)dst_pitch +
                                        row_bytes);
                            } else {
                                dst_win.Dirty = TRUE;
                            }
                        }
                    }
#endif
                    if (!band_copied) {
                        AgxwUserBltCopyBand(
                            dst_ptr, (SIZE_T)dst_pitch,
                            src_ptr, (SIZE_T)src_pitch,
                            pixels, 0u, max_rows, swap_rb, force_opaque, FALSE);
                        AgxwUserBltMarkDirtyRange(
                            &dst_win, dst_off,
                            (max_rows - 1u) * (SIZE_T)dst_pitch + row_bytes);
                    }
                    wrote_any = TRUE;
                    band_end_off =
                        dst_off + (uint64_t)(max_rows - 1u) * dst_pitch +
                        (uint64_t)row_bytes;
                    if (dst_off < min_dst_off)
                        min_dst_off = dst_off;
                    if (band_end_off > max_dst_off)
                        max_dst_off = band_end_off;
                    y += (LONG)max_rows;
                } else {
                    /* Rare shadow/direct cache-type transition inside one row:
                     * split cleanly across homogeneous sub-row windows. */
                    SIZE_T done_px = 0u;
                    while (done_px < pixels && NT_SUCCESS(status)) {
                        SIZE_T rem_bytes = (pixels - done_px) * 4u;
                        SIZE_T chunk_bytes;
                        SIZE_T chunk_px;

                        status = AgxwUserBltWindowEnsureLocked(
                            Adapter, destination, &dst_win,
                            dst_off + (uint64_t)done_px * 4u, rem_bytes,
                            &dst_ptr, &dst_avail);
                        if (!NT_SUCCESS(status))
                            break;
                        status = AgxwUserBltWindowEnsureLocked(
                            Adapter, source, &src_win,
                            src_off + (uint64_t)done_px * 4u, rem_bytes,
                            &src_ptr, &src_avail);
                        if (!NT_SUCCESS(status))
                            break;
                        chunk_bytes = rem_bytes;
                        if (dst_avail < chunk_bytes)
                            chunk_bytes = dst_avail;
                        if (src_avail < chunk_bytes)
                            chunk_bytes = src_avail;
                        chunk_px = chunk_bytes / 4u;
                        if (chunk_px == 0u) {
                            status = STATUS_INVALID_BUFFER_SIZE;
                            break;
                        }
                        AgxwUserBltCopyRow(
                            dst_ptr, src_ptr, chunk_px, swap_rb, force_opaque);
                        AgxwUserBltMarkDirtyRange(
                            &dst_win, dst_off + (uint64_t)done_px * 4u,
                            chunk_px * 4u);
                        wrote_any = TRUE;
                        done_px += chunk_px;
                    }
                    if (!NT_SUCCESS(status))
                        break;
                    if (dst_off < min_dst_off)
                        min_dst_off = dst_off;
                    if (dst_off + (uint64_t)row_bytes > max_dst_off)
                        max_dst_off = dst_off + (uint64_t)row_bytes;
                    y++;
                }
            } else {
                int64_t sy = (int64_t)src_rect.top +
                             (((int64_t)(y - dst_rect.top) * src_h) / dst_h);
                uint64_t src_row_off;

                if (sy < 0)
                    sy = 0;
                else if (sy >= (int64_t)source->Height)
                    sy = (int64_t)source->Height - 1;
                src_row_off = (uint64_t)sy * src_pitch;
                status = AgxwUserBltWindowEnsureLocked(
                    Adapter, destination, &dst_win, dst_off, row_bytes,
                    &dst_ptr, NULL);
                if (!NT_SUCCESS(status))
                    break;
                status = AgxwUserBltWindowEnsureLocked(
                    Adapter, source, &src_win, src_row_off,
                    (SIZE_T)source->Width * 4u, &src_ptr, NULL);
                if (!NT_SUCCESS(status))
                    break;
                AgxwUserBltStretchRow(
                    dst_ptr, src_ptr, r.left, r.right, dst_rect.left, dst_w,
                    src_rect.left, src_w, (LONG)source->Width,
                    swap_rb, force_opaque);
                AgxwUserBltMarkDirtyRange(&dst_win, dst_off, row_bytes);
                wrote_any = TRUE;
                if (dst_off < min_dst_off)
                    min_dst_off = dst_off;
                if (dst_off + (uint64_t)row_bytes > max_dst_off)
                    max_dst_off = dst_off + (uint64_t)row_bytes;
                y++;
            }
        }
    }

    AgxwUserBltWindowFlushAndUnmapLocked(Adapter, destination, &dst_win);
    AgxwUserBltWindowFlushAndUnmapLocked(Adapter, source, &src_win);

    /* Keep DWM's bound 16 KiB GPU shadow slabs coherent with our Aperture write,
     * skipping any page with active non-primary GPU write references. */
    if (wrote_any && dst_mode == AGXW_USER_BLT_MODE_APERTURE &&
        destination->FallbackRecords != NULL && max_dst_off > min_dst_off) {
        SIZE_T first_pg = (SIZE_T)(min_dst_off / NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T end_pg = (SIZE_T)((max_dst_off + NTASI_AGX_BO_UAT_PAGE_SIZE - 1u) /
                                 NTASI_AGX_BO_UAT_PAGE_SIZE);
        SIZE_T pg = first_pg;

        if (end_pg > destination->ShadowPageCount)
            end_pg = destination->ShadowPageCount;
        while (pg < end_pg) {
            PAGXW_ALLOCATION_FALLBACK_RECORD dr =
                AgxwMemoryFallbackAtLocked(destination, pg);
            SIZE_T run_start;
            if (dr == NULL || dr->Page.bound == 0u ||
                dr->NonPrimaryWriteRefs != 0u) {
                pg++;
                continue;
            }
            run_start = pg;
            while (pg < end_pg) {
                dr = AgxwMemoryFallbackAtLocked(destination, pg);
                if (dr == NULL || dr->Page.bound == 0u ||
                    dr->NonPrimaryWriteRefs != 0u)
                    break;
                if (dr->Page.gpu_dirty != 0u) {
                    dr->Page.gpu_dirty = 0u;
                    (VOID)InterlockedDecrement(&Adapter->AllocationShadowDirtyPages);
                }
                dr->LastCopyInSyncEpoch = 0u;
                pg++;
            }
            if (pg > run_start) {
                (VOID)AgxwSyncAllocationShadowRunForGpuLocked(
                    Adapter, destination, run_start, pg - run_start);
            }
        }
    }

unlock:
    AgxwMemoryUnlock(Adapter);
    if (walk_cache != NULL)
        ExFreePoolWithTag(walk_cache, AGXW_USER_BLT_WALK_TAG);
    if (dst_mdl != NULL)
        ExFreePoolWithTag(dst_mdl, AGXW_USER_BLT_MDL_TAG);
    if (src_mdl != NULL)
        ExFreePoolWithTag(src_mdl, AGXW_USER_BLT_MDL_TAG);
    return status;
}
