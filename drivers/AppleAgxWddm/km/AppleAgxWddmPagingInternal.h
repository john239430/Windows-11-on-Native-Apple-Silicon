/* SPDX-License-Identifier: MIT */
#ifndef APPLE_AGX_WDDM_PAGING_INTERNAL_H
#define APPLE_AGX_WDDM_PAGING_INTERNAL_H

/*
 * WDDM 2 CPU-virtual page-table updates for the AGX UAT.
 *
 * DXGK_PTE is a Windows description, not the hardware descriptor. VidMm
 * always describes leaf updates in 4 KiB units even though this GPU walks
 * 16 KiB pages. Four Windows entries therefore become one UAT leaf after the
 * portable paging core proves that they are physically contiguous and have
 * identical attributes. Upper levels remain one entry for one table pointer.
 *
 * The operation is deliberately transactional from VidMm's perspective:
 * every source entry is converted into nonpaged staging memory before the
 * first destination descriptor changes. Commit uses aligned atomic 64-bit
 * exchanges. Once commit starts there is no fallible operation, so an error
 * can never expose a partly validated page table. Explicit FLUSH_TLB performs
 * the required per-ASID TLBI after a memory barrier.
 */

#include "AppleAgxWddm.h"
#include "agxw_agx3_boot.h"
#include "agxw_agx3_compute.h"

/* Guard both the primary and optional secondary KMD driver ranges (J516c G15C
 * CLIENT_APERTURE [0x70_0000_0000, 0x71_0000_0000)); a 32 MiB leaf table can
 * overlap at most one of the two ranges. */
static inline int AgxwLeafUpdateProfileDriverSpan(
    const struct agxw_hardware_profile *Profile, uint64_t FirstPteVa,
    uint32_t StartIndex, uint32_t LogicalPageSize, uint32_t DestinationIndex,
    uint32_t OutputCount, uint32_t *SkipFirst, uint32_t *SkipCount)
{
    int rc = agxw_leaf_update_driver_span(
        FirstPteVa, StartIndex, LogicalPageSize, DestinationIndex, OutputCount,
        Profile->private_start, Profile->private_end, SkipFirst, SkipCount);
    if (rc == 0 && *SkipCount == 0u &&
        Profile->private2_end > Profile->private2_start) {
        rc = agxw_leaf_update_driver_span(
            FirstPteVa, StartIndex, LogicalPageSize, DestinationIndex,
            OutputCount, Profile->private2_start, Profile->private2_end,
            SkipFirst, SkipCount);
    }
    return rc;
}

/* Dynamic UMA aperture can exceed AGXW_APERTURE_SEGMENT_SIZE (up to 12 GiB).
 * AGXW_APERTURE_MAPPING_CAPACITY bounds concurrent disjoint MAP intervals
 * (262,144 allocations), while AperturePagePfns / ApertureRevokeFrames scale
 * with Adapter->AperturePageCount. */
C_ASSERT(AGXW_APERTURE_MAPPING_CAPACITY >= AGXW_APERTURE_SEGMENT_SIZE / 4096u);

struct agxw_paging_dma_token {
    uint32_t magic;
    uint16_t version;
    uint16_t operation;
};

C_ASSERT(sizeof(struct agxw_paging_dma_token) == AGXW_PAGING_DMA_TOKEN_SIZE);

#define AGXW_APERTURE_POOL_TAG 'PWGA'
#define AGXW_APERTURE_PFN_POOL_TAG 'FWGA'
#define AGXW_PAGE_TABLE_SHADOW_POOL_TAG 'SWGA'
#define AGXW_PAGE_TABLE_TRANSACTION_POOL_TAG 'TWGA'
#define AGXW_ALLOCATION_SHADOW_LOOKUP_POOL_TAG 'LWGA'
#define AGXW_ALLOCATION_SHADOW_LOOKUP_CAPACITY 16384u
#define AGXW_DXGK_PTE_KNOWN_FLAGS_MASK ((UINT64_C(1) << 19) - 1u)
#define AGXW_WDDM_PAGE_SIZE UINT64_C(4096)
#define AGXW_VA_LIMIT (UINT64_C(1) << AGXW_VA_BITS)
#define AGXW_PHYSICAL_ADDRESS_LIMIT (UINT64_C(1) << 48)
/* The portable contract owns the complete 64-KiB Honeykrisp zero anchor.
 * Keep the VA-interlock triage census on that same span. */
#define AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE 185u
#define AGXW_PAGING_DETAIL_SHADOW_DISPLAY_ACTIVE 187u
#define AGXW_PAGING_DISPLAY_REMOVAL_WAIT_MS 1000u
/* Part 4: a request past a class A bound whose GPU off was not confirmed
 * (nothing applied; the request fails). Boot 2 (item 21): 198, no longer
 * 197, which core/agxw_paging.h gives AGXW_PAGING_DETAIL_SHARED_REQUIRES_DIRECT
 * (a shared surface's leaf refusal, NOT_SUPPORTED): the one exit kept every
 * 197 as this stop, so a shared refusal it should take reached
 * AgxwPagingFailClosed. Boot 178's record (197, 0xC00000BB) is the shared
 * surface's. */
#define AGXW_PAGING_DETAIL_GPU_OFF_UNCONFIRMED 198u
#define AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS \
    (AGXW_PAGING_MAX_STAGED_ENTRIES + 1u)

#define AGXW_PAGE_TABLE_TWIN_FREE 0u
#define AGXW_PAGE_TABLE_TWIN_PREPARED 1u
#define AGXW_PAGE_TABLE_TWIN_LIVE 2u
/* Allocate the fixed transaction reserve in bounded slabs, not 4,096
 * individual MmAllocateContiguousMemory calls.  On Windows ARM64 each call
 * can trade pages and initiate a system-wide cache sweep.  The old loop was
 * caught twice in that path during AddDevice; one boot accumulated enough
 * time at DISPATCH_LEVEL to trip 0x133.  A 4-MiB slab retains the exact same
 * 16-KiB physical-contiguity contract for all 4,096 twins with only 16
 * allocator/cache-maintenance transactions. */
#define AGXW_PAGE_TABLE_TWINS_PER_SLAB 256u
#define AGXW_PAGE_TABLE_TWIN_SLAB_COUNT \
    ((AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY + \
      AGXW_PAGE_TABLE_TWINS_PER_SLAB - 1u) / \
     AGXW_PAGE_TABLE_TWINS_PER_SLAB)

typedef struct _AGXW_PAGE_TABLE_TWIN_RECORD {
    PVOID CpuAddress;
    PHYSICAL_ADDRESS PhysicalAddress;
    ULONG State;
    PAGXW_PAGE_TABLE_SHADOW OwnerShadow;
} AGXW_PAGE_TABLE_TWIN_RECORD, *PAGXW_PAGE_TABLE_TWIN_RECORD;

typedef struct _AGXW_PAGE_TABLE_TWIN_SLAB {
    PVOID AllocationCpuAddress;
    SIZE_T AllocationSize;
    PVOID AlignedCpuAddress;
    PHYSICAL_ADDRESS AlignedPhysicalAddress;
    ULONG FirstTwinIndex;
    ULONG TwinCount;
} AGXW_PAGE_TABLE_TWIN_SLAB, *PAGXW_PAGE_TABLE_TWIN_SLAB;

/* Records remain the first member so the existing adapter field continues to
 * point at the same array ABI while also owning the slab teardown metadata.
 * No AGXW_ADAPTER field or crash-snapshot offset needs to move. */
typedef struct _AGXW_PAGE_TABLE_TWIN_RESERVE {
    AGXW_PAGE_TABLE_TWIN_RECORD
        Records[AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY];
    AGXW_PAGE_TABLE_TWIN_SLAB
        Slabs[AGXW_PAGE_TABLE_TWIN_SLAB_COUNT];
} AGXW_PAGE_TABLE_TWIN_RESERVE, *PAGXW_PAGE_TABLE_TWIN_RESERVE;

_Static_assert(offsetof(AGXW_PAGE_TABLE_TWIN_RESERVE, Records) == 0u,
               "table-twin reserve record ABI");

/* A13: VidMm's page a new twin is built from (its CPU alias, valid during
 * this callback) and the table's level (0 leaf, 1-2 directory). Boot 2
 * (item 1): for a leaf, the GPU VA the table covers, from the UPDATE's own
 * arguments, when they give one (BaseKnown). */
typedef struct _AGXW_PAGE_TABLE_TWIN_SOURCE {
    const volatile LONG64 *Entries;
    UINT Level;
    BOOLEAN BaseKnown;
    uint64_t BaseVa;
} AGXW_PAGE_TABLE_TWIN_SOURCE, *PAGXW_PAGE_TABLE_TWIN_SOURCE;

/* Boot 2 (M3): the kinds of change (PagingWalkedChangeKind). */
#define AGXW_WALKED_CHANGE_REVOKE 0u
#define AGXW_WALKED_CHANGE_UPDATE 1u
#define AGXW_WALKED_CHANGE_DROP 2u
#define AGXW_WALKED_CHANGE_COPY 3u

/* Boot 2 (item 1): AGXW_PAGE_TABLE_SHADOW.LeafBaseState. */
#define AGXW_LEAF_BASE_UNKNOWN 0u
#define AGXW_LEAF_BASE_KNOWN 1u
#define AGXW_LEAF_BASE_MIXED 2u

typedef struct _AGXW_PAGE_TABLE_TRANSACTION_SHADOW {
    PAGXW_PAGE_TABLE_SHADOW Shadow;
    uint64_t CanonicalPhysicalAddress;
    SIZE_T BackingAperturePage;
    uint64_t BackingGeneration;
    HANDLE OwnerProcess;
    BOOLEAN NewShadow;
    BOOLEAN BackingBound;
    /* A13: built from VidMm's page, at this level; its valid entries the
     * resolution wrote invalid (counted and marked at the commit). */
    BOOLEAN Rebuilt;
    UINT RebuildLevel;
    ULONG RebuildInvalidated;
} AGXW_PAGE_TABLE_TRANSACTION_SHADOW,
    *PAGXW_PAGE_TABLE_TRANSACTION_SHADOW;

typedef struct _AGXW_PAGE_TABLE_TRANSACTION {
    PAGXW_ADAPTER Adapter;
    ULONG ShadowCount;
    ULONG ReclaimCount;
    /* Part 6 (C72): a rebuild's COPY marks, spent only at the commit: the
     * marked twins whose marks it applied exactly (up to four; beyond that
     * the marks stay, the safe direction), and the entries it wrote invalid,
     * counted and journalled at the commit. An abort leaves the marks. */
    PAGXW_PAGE_TABLE_SHADOW CopySpent[4];
    ULONG CopySpentCount;
    ULONG CopyInvalidated;
    UINT CopyLevel;
    uint64_t CopyVa;
    /* Boot 2 (item 1): the GPU VA of the leaf table the request names, from
     * its own arguments (AgxwLeafUpdateBaseVa), for a twin built from
     * VidMm's page; set by the UPDATE paths after the begin. */
    BOOLEAN LeafBaseKnown;
    uint64_t LeafBaseVa;
    UCHAR LeafInitialUnit;
    BOOLEAN ContinuedLeafInitial;
    /* Boot 2 (M3): valid entries of found twins this transaction zeroed
     * because their table changed hands (AgxwTwinZeroForNewUseLocked), and
     * the process the zeroing was for; ended with the invalidate at the
     * commit (by the UPDATE) or at the abort. */
    ULONG ChangedValid;
    HANDLE ChangedOwner;
    AGXW_PAGE_TABLE_TRANSACTION_SHADOW
        Shadow[AGXW_PAGE_TABLE_TRANSACTION_MAX_SHADOWS];
    PAGXW_PAGE_TABLE_SHADOW Reclaim[AGXW_PAGE_TABLE_SHADOW_CAPACITY];
} AGXW_PAGE_TABLE_TRANSACTION, *PAGXW_PAGE_TABLE_TRANSACTION;

_Static_assert(sizeof(DXGK_PTE) == 16u, "DXGK_PTE ABI drift");
_Static_assert(offsetof(DXGK_PTE, Flags) == 0u, "DXGK_PTE.Flags ABI drift");
_Static_assert(offsetof(DXGK_PTE, PageAddress) == 8u,
               "DXGK_PTE.PageAddress ABI drift");
_Static_assert(sizeof(DXGK_UPDATEPAGETABLEFLAGS) == sizeof(UINT),
               "DXGK_UPDATEPAGETABLEFLAGS ABI drift");
_Static_assert(PAGE_SIZE == AGXW_WDDM_PAGE_SIZE,
               "WDDM aperture pages must be 4 KiB");


#define AGXW_TWIN_ENTRIES ((ULONG)(AGXW_PAGE_SIZE / sizeof(uint64_t)))

#define AGXW_TABLE_ADMIT 0u
#define AGXW_TABLE_REFUSE_UNOWNED 1u
#define AGXW_TABLE_REFUSE_OWNER 2u
#define AGXW_TABLE_REFUSE_LEVEL 3u
#define AGXW_TABLE_REFUSE_ROOT 4u

#define AGXW_UNNAME_RECLAIM 0u
#define AGXW_UNNAME_CLAIM 1u
#define AGXW_UNNAME_LEVEL 2u
#define AGXW_UNNAME_RELEASE 3u

#define AGXW_APERTURE_DETAIL_MAP_BUSY 200u          /* the new allocation's owner is busy */
#define AGXW_APERTURE_DETAIL_MAP_ARGUMENT 201u      /* a malformed request */
#define AGXW_APERTURE_DETAIL_MAP_LIVE_BUSY 202u     /* a live overlap's owner is busy */
#define AGXW_APERTURE_DETAIL_MAP_NOT_REPLAY 203u    /* the one live overlap is not an exact replay */
#define AGXW_APERTURE_DETAIL_MAP_LIVE_OVERLAP 204u  /* a live overlap among others */
#define AGXW_APERTURE_DETAIL_MAP_LEDGER 205u        /* the ledger breaks its own rules */
#define AGXW_APERTURE_DETAIL_MAP_SLOTS 206u         /* no free ledger slot */
#define AGXW_APERTURE_DETAIL_UNMAP_ARGUMENT 210u    /* a malformed request */
#define AGXW_APERTURE_DETAIL_UNMAP_LIVE_BUSY 211u   /* a live entry's owner is busy */
#define AGXW_APERTURE_DETAIL_UNMAP_DISPLAY 212u     /* the display still holds a live entry */
#define AGXW_APERTURE_DETAIL_UNMAP_SHADOW 213u      /* shadow preflight: a 16 KiB table page cut,
                                                     * or the table transaction already in use */
#define AGXW_APERTURE_DETAIL_UNMAP_LEDGER 215u      /* the ledger breaks its own rules */
#define AGXW_APERTURE_DETAIL_UNMAP_SLOTS 216u       /* no free ledger slot */
/* Boot 2 (M3, case B): a walked process whose twin names the range has
 * work in flight; refused only to be waited for, never returned. */
#define AGXW_APERTURE_DETAIL_UNMAP_WALKED_BUSY 218u
#define AGXW_APERTURE_DETAIL_CPU_USER 217u          /* a kernel CPU user did not drop out within
                                                     * the bound: fatal by design (ruling 2) */

/* A13: the scratch entries of a twin build carry flags above the frame
 * number (a frame number is below 2^34): the 4 KiB parts of the frame seen
 * mapped (bits 60-63), a part under revocation (bit 59), and, for the
 * aperture VIRTUAL_TRANSFER, a frame some chunk reads (bit 57). */
#define AGXW_TWIN_BUILD_FRAME_MASK ((UINT64_C(1) << 52) - 1u)
#define AGXW_TWIN_BUILD_OWNED_PARTS (UINT64_C(0xf) << 52)
#define AGXW_TWIN_BUILD_SOURCE (UINT64_C(1) << 57)
#define AGXW_TWIN_BUILD_OTHER_ALLOCATION (UINT64_C(1) << 56)
#define AGXW_TWIN_BUILD_ALLOCATIONLESS (UINT64_C(1) << 58)
#define AGXW_TWIN_BUILD_REVOKING (UINT64_C(1) << 59)
#define AGXW_TWIN_BUILD_ALL_PARTS (UINT64_C(0xf) << 60)

#define AGXW_PAGING_OWNER_WAIT_MS 11000u
#define AGXW_PAGING_AGX3_RENDER_WAIT_MS 31000u
#define AGXW_PAGING_LONG_COMPUTE_WAIT_MS 61000u
#define AGXW_PAGING_OWNER_POLL_MS 10u

static __inline ULONGLONG AgxwPagingOwnerWait100nsLocked(PAGXW_ADAPTER Adapter)
{
    if (AgxwUsesAgx3Backend(Adapter)) {
        if (AgxwG17RenderHasLongComputeLocked(Adapter))
            return (ULONGLONG)AGXW_PAGING_LONG_COMPUTE_WAIT_MS * 10000u;
        return (ULONGLONG)AGXW_PAGING_AGX3_RENDER_WAIT_MS * 10000u;
    }
    return (ULONGLONG)AGXW_PAGING_OWNER_WAIT_MS * 10000u;
}

/* Internal cross-TU paging prototypes */
#define AGXW_SHADOW_REVOKE_BATCH_CAP 64u

VOID AgxwCopyMarkSetLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Index);
VOID AgxwCopyMarkClearLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Index);
VOID AgxwDirectWbMarksResetLocked(PAGXW_PAGE_TABLE_SHADOW Twin);
VOID AgxwDirectWbMarkSetLocked(PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Index);
VOID AgxwDirectWbMarkClearLocked(PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Index);
uint64_t AgxwUatEntryFrame(uint64_t Entry);
uint64_t AgxwFrameBloomBit(uint64_t Frame);
BOOLEAN AgxwFindPageTableShadowByCanonicalPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t CanonicalPhysical,
    HANDLE OwnerProcess, PAGXW_PAGE_TABLE_SHADOW *ShadowOut);
NTSTATUS AgxwPageTableTransactionBeginLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_PAGE_TABLE_TRANSACTION *TransactionOut);
BOOLEAN AgxwPageTableShadowLiveValid(
    PAGXW_PAGE_TABLE_SHADOW Shadow);
LONG AgxwTwinBuildFrameIndex(
    const uint64_t *Frames, ULONG Count, uint64_t Frame);
VOID AgxwApertureFramesMarkLocked(
    PAGXW_ADAPTER Adapter, uint64_t *Frames, ULONG Count);
BOOLEAN AgxwLeafUpdateBaseVa(
    const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *Update, uint64_t LogicalPageSize, uint64_t *BaseVa);
VOID AgxwLeafTwinBaseNoteLocked(
    PAGXW_PAGE_TABLE_SHADOW Twin, BOOLEAN Known, uint64_t BaseVa);
BOOLEAN AgxwTwinLevelLocked(const AGXW_PAGE_TABLE_SHADOW *Twin, UINT *Level);
BOOLEAN AgxwTwinIsRootLocked(PAGXW_ADAPTER Adapter, const AGXW_PAGE_TABLE_SHADOW *Twin);
ULONG AgxwTableChildAdmitLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process, UINT Level, const AGXW_PAGE_TABLE_SHADOW *Child,
    BOOLEAN CreatedOrClaimedHere);
VOID AgxwTableRefusalNoteLocked(PAGXW_ADAPTER Adapter, ULONG Reason);
VOID AgxwTableDoorNoteLocked(volatile LONG *Counter, PAGXW_ADAPTER Adapter);
ULONG AgxwTwinEntriesResolveLocked(
    PAGXW_ADAPTER Adapter, volatile LONG64 *Twin, ULONG Count, UINT Level,
    HANDLE OwnerProcess, BOOLEAN AuthorityRequired, const volatile LONG64 *Authority);
ULONG AgxwTwinZeroForNewUseLocked(
    PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin, LONG Level, volatile LONG *Counter);
ULONG AgxwTwinUnnameLocked(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin, ULONG Event);
NTSTATUS AgxwPageTableTransactionPrepareShadowLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    uint64_t CanonicalPhysical, const AGXW_PAGE_TABLE_TWIN_SOURCE *Source,
    HANDLE OwnerProcess, PAGXW_PAGE_TABLE_SHADOW *ShadowOut);
NTSTATUS AgxwPageTableTransactionPrepareCpuShadowLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction,
    PVOID VidMmCpuAddress, HANDLE OwnerProcess, BOOLEAN InitialUpdate,
    UINT Level, PAGXW_PAGE_TABLE_SHADOW *ShadowOut);
VOID AgxwPageTableTransactionAbortLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction);
VOID AgxwPageTableTransactionCommitLocked(
    PAGXW_PAGE_TABLE_TRANSACTION Transaction);
VOID AgxwPagingLock(PAGXW_ADAPTER Adapter);
VOID AgxwPagingUnlock(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwPagingAdapterReady(const PAGXW_ADAPTER Adapter);
BOOLEAN AgxwPagingRootAddressValid(
    const D3DGPU_PHYSICAL_ADDRESS *Address);
BOOLEAN AgxwDxgkPteConvert(const DXGK_PTE *Source,
                                  struct agxw_dxgk_pte *Destination);
UINT AgxwUpdateFlagsValue(
    const DXGK_UPDATEPAGETABLEFLAGS *Flags);
BOOLEAN AgxwMappingIsAllocationLocked(
    PAGXW_ADAPTER Adapter, const AGXW_APERTURE_MAPPING *Mapping, HANDLE Allocation, uint64_t Stamp);
ULONG AgxwFramesSortUnique(uint64_t *Frames, ULONG Count);
BOOLEAN AgxwPagingGpuDeadLocked(PAGXW_ADAPTER Adapter);
VOID AgxwPagingChangeEndLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Kind, ULONG Changed, UINT Operation,
    UINT Level, uint64_t Va);
VOID AgxwFlushPublishedUserUatProcessLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE Process);
NTSTATUS AgxwPagingWalkedIdleWaitLocked(
    PAGXW_ADAPTER Adapter, HANDLE Process, BOOLEAN AnyProcess, UINT Operation, BOOLEAN *LockHeld);
NTSTATUS AgxwApertureRequestLocked(
    PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args,
    BOOLEAN *LockHeld);
NTSTATUS AgxwPagingGpuOffLocked(PAGXW_ADAPTER Adapter, UINT Operation);
NTSTATUS AgxwPagingFailClosed(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_BUILDPAGINGBUFFER *Args,
    NTSTATUS InternalStatus,
    BOOLEAN ProcessLatched);

#endif /* APPLE_AGX_WDDM_PAGING_INTERNAL_H */
