/* SPDX-License-Identifier: MIT */
#ifndef APPLE_AGX_WDDM_MEMORY_INTERNAL_H
#define APPLE_AGX_WDDM_MEMORY_INTERNAL_H

/*
 * AppleAgxWddm -- DxgkDdiCreateAllocation / DestroyAllocation.
 *
 * VidMm owns the Windows-visible physical backing. Apple UAT has a fixed
 * 16-KiB leaf while Windows can describe that leaf with four unrelated 4-KiB
 * PFNs. Direct leaves still encode the VidMm PA without a copy, but every
 * accepted allocation admits inactive native fallback records up front so a
 * later legal 64K-to-4K VidMm conversion cannot fail BuildPagingBuffer. A
 * separate nonpaged CPU slab is transaction-only replacement scratch. The
 * shared agx-bo-backing-core state machine and submit/completion own coherency.
 */

#include "AppleAgxWddm.h"
#include "agxw_agx3_boot.h"

#include "agxw_dma_copy.h"

#define AGXW_ALLOCATION_POOL_TAG 'AWGA'
#define AGXW_RESOURCE_POOL_TAG   'RWGA'
#define AGXW_OPEN_ALLOCATION_POOL_TAG 'OWGA'
#define AGXW_ALLOCATION_SHADOW_POOL_TAG 'BWGA'
#define AGXW_ALLOCATION_SHADOW_META_TAG 'MWGA'
#define AGXW_ALLOCATION_SOURCE_ALIAS_TAG 'SWGA'
#define AGXW_ALLOCATION_READ_RETENTION_TAG 'DQGA'
#define AGXW_READ_RETENTION_SNAPSHOT_TAG 'NQGA'
#define AGXW_READ_PUBLICATION_PLAN_TAG 'PQGA'
#define AGXW_READ_PUBLICATION_PLAN_MAX_PAGES 65536u
/* BuildPagingBuffer cannot legally report ordinary memory exhaustion for a
 * CPU UPDATE_PAGE_TABLE.  Each accepted allocation therefore provisions one
 * fallback backing for every possible native leaf during CreateAllocation,
 * where resource admission is allowed to fail.  This adapter reserve is only
 * transaction scratch: it is exactly large enough to replace every leaf in
 * the largest request without publishing or retiring an old binding first. */
#define AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY \
    AGXW_PAGING_MAX_STAGED_ENTRIES
_Static_assert(
    AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY ==
        AGXW_PAGING_MAX_STAGED_ENTRIES,
    "fallback scratch must cover the largest paging transaction");
_Static_assert(
    (SIZE_T)AGXW_ALLOCATION_FALLBACK_TRANSACTION_CAPACITY <=
        MAXSIZE_T / NTASI_AGX_BO_UAT_PAGE_SIZE,
    "fallback transaction byte capacity overflow");
#define AGXW_ALLOCATION_FALLBACK_TAG 'FWGA'
#define AGXW_ALLOCATION_ALIAS_MAPPING_TAG 'fWGA'
#define AGXW_BACKING_POOL_BITMAP_TAG 'pWGA'
#define AGXW_BACKING_POOL_MAP_TAG 'mWGA'
#define AGXW_BACKING_POOL_KERNEL_MDL_TAG 'dWGA'
#define AGXW_BACKING_POOL_KERNEL_PA_TAG 'aWGA'
#define AGXW_ALLOCATION_SHADOW_WAIT_100NS \
    (-(LONGLONG)5 * 1000 * 1000 * 10)
/* Cap the shadow-submission acquire so a never-completing GPU dispatch fails
 * the DDI (STATUS_IO_TIMEOUT) instead of wedging the node forever.  3 x 5s. */
#define AGXW_ALLOCATION_SHADOW_WAIT_MAX_ATTEMPTS 3u
/* A validated mapping attempted to retire or redirect a shadow still retained
 * as a writer by an in-flight submission. */
#define AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE 185u
#define AGXW_PAGING_DETAIL_SHADOW_DISPLAY_ACTIVE 187u
/* AGX physical apertures never exceed 48 bits; matches AppleAgxWddmPaging.c
 * and the AGXW_SUBMIT_ variant in AppleAgxWddmSubmit.c. */
#define AGXW_PHYSICAL_ADDRESS_LIMIT (UINT64_C(1) << 48)
#define AGXW_ALLOCATION_MAGIC    0x414c5847u /* 'GXLA' */
#define AGXW_RESOURCE_MAGIC      0x53525847u /* 'GXRS' */
#define AGXW_OPEN_ALLOCATION_MAGIC 0x4f415847u /* 'GXAO' */

typedef struct _AGXW_RESOURCE AGXW_RESOURCE;

typedef struct _AGXW_ALLOCATION_SOURCE_ALIAS {
    PMDL Mdl;
    MEMORY_CACHING_TYPE CacheType;
    /* HISTORICAL NOTE (2026-08-18): a persistent per-alias system mapping was
     * tried here to avoid map/unmap on every touch.  It was reverted.  The
     * justification was a suspected TLB-shootdown IPI storm, and measurement
     * later showed the IPI rate is identical with the GPU switched off -- so
     * the cost it removed was never real -- while the cached pointer outlived
     * a rebind and faulted on an unmapped VA (KiDispatchException with
     * far=0xfffff7..0005000, unwind failure, recursive dispatch, stack blown).
     * The bounded two-slot scratch window below is correct because the mapping
     * cannot outlive the copy that took it.  Do not reintroduce a cached
     * mapping without an invalidation tied to every rebind AND a measurement
     * showing it matters. */
    /* System mapping held for the life of the current bind.
     *
     * The display copy paths used to map and unmap this page through a
     * two-slot reserved window on every touch.  A 3024x1964 primary is 1450
     * 16-KiB pages, so one composed frame performed 1450 map/unmap pairs, and
     * every MmUnmapReservedMapping is a TLB invalidation that IPIs the other
     * nine processors -- about thirteen thousand IPIs per frame.  Measured
     * over ninety seconds of a GPU-active session: 1,421,888 IPI accepts
     * against 38,221 hardware interrupts, 1.85M accepts total (~20,500/s) with
     * 214,079 of them spurious.  That storm, not any single long routine, is
     * what kept the machine at raised IRQL until the DPC watchdog fired.
     *
     * The PFNs behind the alias belong to VidMm and change on every rebind, so
     * the mapping is dropped in Bind and Release; within one bind it is stable
     * and costs nothing to keep. */
    PVOID ResidentVa;
} AGXW_ALLOCATION_SOURCE_ALIAS, *PAGXW_ALLOCATION_SOURCE_ALIAS;

struct _AGXW_ALLOCATION {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    AGXW_RESOURCE *Resource;
    PAGXW_ALLOCATION Next;
    struct agxw_allocation_plan Plan;
    /* Direct leaves never publish or copy through these records. They are
     * nevertheless admitted at CreateAllocation because VidMm may legally
     * convert an initially 64-KiB range to fragmented 4-KiB system PTEs. */
    SIZE_T ShadowPageCount;
    struct _AGXW_ALLOCATION_FALLBACK_RECORD *FallbackRecords;
    ULONG OpenCount;
    uint32_t OwnerVmId;
    HANDLE OwnerKmdProcess;
    uint32_t ShadowBucketVmId;
    BOOLEAN ShadowBucketLatched;
    volatile LONG DisplayReferenceCount;
    volatile LONG SubmissionReferenceCount;
    /* Negotiated J813 primary writers, a subset of SubmissionReferenceCount.
     * Read-only primary leases may coexist with DCP scanout readers. */
    volatile LONG PrimaryWriteReferenceCount;
    /* Producer S1 (B3): the written pages of quarantined sets that name this
     * allocation; raised only by AgxwPrimaryWritesQuarantineLocked, never
     * lowered (a quarantined set keeps its references for the boot). */
    volatile LONG QuarantinedWriteRefs;
    /* Cached VM read snapshots keep allocation identity alive between
     * submissions without blocking VidMm leaf replacement. Active borrowers
     * separately hold SubmissionReferenceCount. */
    volatile LONG ReadMappingReferenceCount;
    /* dxgkrnl never retries a failed DxgkDdiDestroyAllocation, so refusing a
     * destroy leaks the allocation's backing-pool lease for the life of the
     * adapter.  When a reference is genuinely still outstanding the allocation
     * is instead marked DestroyPending: the runtime handle dies immediately and
     * DestroyAllocation returns success, while the backing is retired by the
     * reaper once the last reference drops. */
    volatile LONG DestroyPending;
    UINT Width;
    UINT Height;
    D3DDDIFORMAT Format;
    BOOLEAN Describable;
    BOOLEAN PrimaryArenaReserved;
    /* Scanout-donor adoption (agxw_contract.h bits 7/8).  ContentDonor is set
     * on an ADOPT_EXISTING primary and makes every display/content read of
     * this allocation resolve the donor's physical pages instead of its own;
     * ContentAdopter is the reverse link on the donor (at most one adopter).
     * Both links, CreateGeneration and AdoptSevered are mutated only under
     * DeviceLock.  AdoptSevered records that the donor was destroyed first
     * (out-of-order teardown): the adopter then refuses display references
     * rather than ever scanning out its own never-rendered pages as if they
     * were content. */
    struct _AGXW_ALLOCATION *ContentDonor;
    struct _AGXW_ALLOCATION *ContentAdopter;
    ULONG64 CreateGeneration;
    /* Exact DeviceLock-owned count of live entries in DirectBindingRegistry
     * naming this allocation; lets DestroyAllocation skip the O(N) table scan
     * in O(1) whenever VidMm already unmapped the allocation's PTEs. */
    ULONG DirectBindingLiveCount;
    BOOLEAN ScanoutDonor;
    BOOLEAN DirectScanout;
    BOOLEAN AdoptSevered;
    /* Non-zero once a GPU write into this allocation has COMPLETED.
     *
     * AgxwBackingPoolLeaseLocked zeroes every new lease, so a freshly created
     * primary is black by construction. The display worker's only content gate
     * asks whether a GPU write is in FLIGHT, which is false for a buffer
     * nobody has drawn into yet, so a brand-new primary was publishable the
     * instant SetVidPnSourceAddress named it. Measured 2026-08-21 on 0.1.712:
     * opening the Start menu published such a primary and the panel sampled
     * SCANOUT_FULL byte_or=0x00 nonzero_pages=0/1450 -- every page black --
     * while the flip itself completed normally. 0.1.696 measured the same
     * thing during a Notepad open.
     *
     * This is deliberately NOT gated on the diagnostics level: it is a
     * functional ordering input, not telemetry. */
    volatile LONG GpuWriteCompletedCount;
    BOOLEAN PrimaryCpuWriteActive;
    BOOLEAN PrimaryCpuWriteCompleted;
    BOOLEAN PrimaryCpuWriteFailed;
    BOOLEAN StandardGpuActive;
    BOOLEAN AccessedPhysically;
    /* Ruling 2: set by a map or unmap that found this primary's owner busy;
     * the kernel's CPU writers of its pages do not start, and drop out at
     * their next row, while it is set. Cleared when the allocation is mapped
     * again. */
    volatile LONG BackingRevoked;
    /* 0.44.0.0 Pillar 3: count of active/pending DCP scanout references
     * (distinct from DisplayReferenceCount which pins cached DART mappings). */
    volatile LONG DisplayScanoutActiveCount;
    /* Intrusive tracking of non-primary CPU-authoritative (AGXW_VAPROT_USC)
     * bound shadow pages so submit-time sync reaches every shader/Ioto BO
     * regardless of the UMD v6 read-range cap. Mutated only under DeviceLock. */
    ULONG CpuAuthShadowCount;
    SIZE_T CpuAuthShadowMinPage;
    SIZE_T CpuAuthShadowMaxPage;
    struct _AGXW_ALLOCATION *CpuAuthShadowPrev;
    struct _AGXW_ALLOCATION *CpuAuthShadowNext;
};

typedef struct _AGXW_ALLOCATION_FALLBACK_RECORD {
    ULONG State; /* 0 free, 1 transaction-private, 2 live */
    UCHAR BackingOwnership; /* enum agxw_shadow_backing_ownership */
    PAGXW_ALLOCATION Allocation;
    SIZE_T PageIndex;
    AGXW_KERNEL_ALLOCATION Backing;
    AGXW_ALLOCATION_SOURCE_ALIAS Alias;
    struct ntasi_agx_bo_shadow_page Page;
    AGXW_SHADOW_LOOKUP_ENTRY Lookup;
    /* Nonzero only after this exact source identity has been copied into the
     * backing during the adapter's active final-submit sync epoch. DeviceLock
     * serializes the stamp with rebind, release, and every submit walk. */
    uint64_t LastCopyInSyncEpoch;
    volatile LONG DisplayReferenceCount;
    ULONG NonPrimaryWriteRefs;
    ULONG UatLeafRefCount;
    struct _AGXW_ALLOCATION_FALLBACK_RECORD *DeferredReleaseNext;
    BOOLEAN DeferredReleasePending;
    BOOLEAN TransactionReserve;
} AGXW_ALLOCATION_FALLBACK_RECORD,
    *PAGXW_ALLOCATION_FALLBACK_RECORD;

/* One metadata allocation owns the record array and all reusable alias MDLs.
 * Physical slabs remain separate so a failure can roll back each bounded Mm
 * request without needing an allocation-sized physical or virtual extent. */
#define AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC 0x42465741u /* 'AWFB' */
typedef struct _AGXW_ALLOCATION_FALLBACK_BLOCK {
    ULONG Magic;
    SIZE_T RecordCount;
    SIZE_T AllocationSize;
    SIZE_T AliasMdlStride;
    PVOID AliasMdlStorage;
    PVOID BackingMdlStorage;
    uint64_t *PhysicalPages;
    PVOID *ElasticCpuPages;
    PAGXW_ADAPTER Adapter;
    ULONG PoolFirstPage;
    PVOID PoolCpuAddress;
    ULONG PoolPageCount;
    MEMORY_CACHING_TYPE PoolCacheType;
    BOOLEAN PoolLeaseActive;
    BOOLEAN G17PrimaryLease;
    ULONG *G17PrimaryIndices;
    AGXW_ALLOCATION_FALLBACK_RECORD Records[ANYSIZE_ARRAY];
} AGXW_ALLOCATION_FALLBACK_BLOCK,
    *PAGXW_ALLOCATION_FALLBACK_BLOCK;

typedef struct _AGXW_OPEN_ALLOCATION {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    PAGXW_DEVICE Device;
    AGXW_ALLOCATION *Allocation;
    D3DKMT_HANDLE RuntimeAllocation;
    BOOLEAN ReadOnly;
} AGXW_OPEN_ALLOCATION;

struct _AGXW_RESOURCE {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    AGXW_ALLOCATION *Allocation;
    AGXW_ALLOCATION *SecondAllocation;
    ULONG AllocationCount;
};

/* Why the display aperture resolver answered as it did.  STATUS_NOT_FOUND on
 * its own cannot separate "VidMm never mapped this allocation into the
 * aperture" from "it is mapped, in chunks this resolver refused", and those
 * two have entirely different fixes.  Optional: callers that do not care pass
 * NULL. */
struct agxw_aperture_resolve_diag {
    SIZE_T AllocationPages;
    SIZE_T MappedPages;
    SIZE_T BaseOffsetPages;
    SIZE_T BasePageCount;
    SIZE_T ContiguousPages;
    ULONG MappingMatches;
    ULONG RejectAlign;
    ULONG RejectDiscontiguous;
    BOOLEAN BaseFound;
};


/* A bounded primary-only pool, provisioned before adapter publication. These
 * are Windows allocations, not AGBP/ACPI memory and not per-submit shadows. */
#include "agxw_unified_snapshot_copy.h" /* the pool keeps fix (b)'s copy record */
#include "agxw_unified_snapshot_slot.h" /* and U1a's slot record */
#include "agxw_unified_refill_origin.h" /* and the origin counter's record */
#define AGXW_G17_PRIMARY_PAGES_J313 4096u  /* 64 MiB: lean for 8 GiB J313 (2560x1600) */
#define AGXW_G17_PRIMARY_PAGES_J813 8192u
#define AGXW_G17_PRIMARY_PAGES_J514S 24576u /* 384 MiB: fits DWM + dual-display + fullscreen 3024x1964 games */
#define AGXW_G17_PRIMARY_PAGES_J804 16384u /* 256 MiB: fits DWM + fullscreen 3024x1964 games */
#define AGXW_G17_PRIMARY_PAGES_J516C 24576u /* 384 MiB: fits DWM + fullscreen 3456x2234 games */
#define AGXW_G17_PRIMARY_PAGES_MAX AGXW_G17_PRIMARY_PAGES_J516C
#define AGXW_G17_PRIMARY_CHUNK_PAGES 256u
#define AGXW_G17_PRIMARY_CHUNKS_MAX (AGXW_G17_PRIMARY_PAGES_MAX / AGXW_G17_PRIMARY_CHUNK_PAGES)
#define AGXW_G17_PRIMARY_CHUNK_BYTES ((AGXW_G17_PRIMARY_CHUNK_PAGES + 1u) * NTASI_AGX_BO_UAT_PAGE_SIZE)
#define AGXW_G17_STANDARD_SNAPSHOT_MAX_PAGES 2048u /* one DCP 32 MiB window */
/* U1a (0.20.3.0) mode 1: each slot's own write-combined chunks, the pool's
 * chunk size and pattern; 2048 pages (32 MiB) per slot fits both J813
 * 2560x1664 (1040 pages) and J516c 3456x2234 (1885 pages). */
#define AGXW_G17_OWN_CHUNKS_PER_SLOT 8u
#define AGXW_G17_OWN_PAGES_PER_SLOT (AGXW_G17_OWN_CHUNKS_PER_SLOT * AGXW_G17_PRIMARY_CHUNK_PAGES)
/* U1b (0.20.3.0): the source MDL of the whole-frame mapping, made in pieces
 * of at most this many 4 KiB pages (the coordinator's order of 2026-11-19,
 * reviewer part 38). An MDL's Size is a CSHORT, signed 16 bits, and
 * MmInitializeMdl stores sizeof(MDL) + 8 x pages there: one 2560x1664 frame
 * (4160 pages) would store 33,328, negative. 48 + 8 x 4088 = 32,752 stays
 * positive, and 4088 is a multiple of four, so a page-aligned piece ends on a
 * 16 KiB slot page. Two pieces for this panel. */
#define AGXW_CDD_WHOLE_PAGE_CAPACITY 4088u
_Static_assert(sizeof(MDL) + AGXW_CDD_WHOLE_PAGE_CAPACITY * sizeof(PFN_NUMBER) <= 32767u,
    "a whole-frame piece's MDL Size must stay positive as a CSHORT");
_Static_assert(AGXW_CDD_WHOLE_PAGE_CAPACITY % (NTASI_AGX_BO_UAT_PAGE_SIZE / 4096u) == 0u,
    "a page-aligned whole-frame piece ends on a 16 KiB slot page");
typedef struct _AGXW_CDD_WHOLE_MDL {
    MDL Mdl;
    PFN_NUMBER Pfns[AGXW_CDD_WHOLE_PAGE_CAPACITY];
} AGXW_CDD_WHOLE_MDL;
_Static_assert(
    FIELD_OFFSET(AGXW_CDD_WHOLE_MDL, Pfns) == sizeof(MDL),
    "whole-frame MDL PFN vector must immediately follow MDL");
typedef struct _AGXW_STANDARD_SNAPSHOT {
    PAGXW_ALLOCATION Owner;
    uint64_t Generation;
    LONG References;
    ULONG First, Pages;
    /* Fix (b): mapped by the display for the boot; only
     * AgxwStandardSnapshotFillLocked writes it, never a per-allocation lease. */
    BOOLEAN DisplayMapped;
    UCHAR Retained[AGXW_G17_STANDARD_SNAPSHOT_MAX_PAGES];
    /* U1a (0.20.3.0) mode 1: OwnChunks set at the first reservation; then the
     * slot's pages are its own chunks (OwnRaw as allocated, OwnCpu/OwnPhysical
     * each chunk's first 16 KiB-aligned page), never pool pages, read only
     * through the two slot-page helpers. Never freed once published. */
    BOOLEAN OwnChunks;
    PVOID OwnRaw[AGXW_G17_OWN_CHUNKS_PER_SLOT];
    PUCHAR OwnCpu[AGXW_G17_OWN_CHUNKS_PER_SLOT];
    uint64_t OwnPhysical[AGXW_G17_OWN_CHUNKS_PER_SLOT];
} AGXW_STANDARD_SNAPSHOT;
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
#define AGXW_SNAP_HELPER_THREADS 7u
typedef struct _AGXW_G17_PRIMARY_POOL AGXW_G17_PRIMARY_POOL;
typedef struct _AGXW_SNAP_HELPER_CTX {
    AGXW_G17_PRIMARY_POOL *Pool;
    ULONG Index;
} AGXW_SNAP_HELPER_CTX;
#endif
typedef struct _AGXW_G17_PRIMARY_POOL {
    RTL_BITMAP Used;
    ULONG TotalPages;
    ULONG TotalChunks;
    ULONG Bits[AGXW_G17_PRIMARY_PAGES_MAX / 32u];
    PVOID Raw[AGXW_G17_PRIMARY_CHUNKS_MAX];
    PVOID Cpu[AGXW_G17_PRIMARY_PAGES_MAX];
    uint64_t Physical[AGXW_G17_PRIMARY_PAGES_MAX];
    ULONG Leased;
    AGXW_STANDARD_SNAPSHOT Snapshots[2];
    uint64_t SnapshotSerial;
    /* Fix (b) visibility (AgxwSnapshotCopyV1), under DeviceLock. */
    struct agxw_unified_snapshot_copy_v1 CopyRecord;
    uint64_t CopyFlushedAt100ns;
    /* 0.20.3.0 origin counter (AgxwRefillOriginV1), beside the copy
     * record and flushed with it, under DeviceLock. */
    struct agxw_unified_refill_origin_v1 OriginRecord;
    /* U1b (0.20.3.0): the whole-frame source MDL (one piece at a time), used
     * only by AgxwStandardSnapshotCopyLocked under DeviceLock (both its
     * callers hold it); the pieces copied by spans instead (a refused map),
     * and the copies whose every piece was mapped whole. Both persisted in
     * AgxwRefillOriginV1 at the copy record's flush (part 37 item 1). */
    AGXW_CDD_WHOLE_MDL WholeMap;
    ULONG WholeMapFallbacks;
    uint64_t WholeMapCopies;
    /* U1a (0.20.3.0): mode 1's chunks taken at init and not yet published;
     * the AgxwSnapshotSlotV1 record, and whether the first reservation's
     * write is done. Under AgxwMemoryLock after publication. */
    BOOLEAN SlotOwnReady;
    BOOLEAN SlotRecorded;
    struct agxw_unified_snapshot_slot_v1 SlotRecord;
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
    /* Parallel snapshot copy helpers (7 helpers + caller = 8 threads on
     * high-core-count Apple Silicon, e.g. M3 Max 16c @ 3456x2234 120 Hz). */
    ULONG SnapHelperCount;
    volatile LONG SnapStop;
    volatile LONG SnapRemaining;
    KEVENT SnapWakeEvents[AGXW_SNAP_HELPER_THREADS];
    KEVENT SnapDoneEvent;
    PKTHREAD SnapThreads[AGXW_SNAP_HELPER_THREADS];
    AGXW_SNAP_HELPER_CTX SnapCtx[AGXW_SNAP_HELPER_THREADS];
    const AGXW_STANDARD_SNAPSHOT *SnapTarget;
    const UCHAR *SnapSrc;
    SIZE_T SnapPieceFrom;
    BOOLEAN SnapSwizzleRb;
    BOOLEAN SnapBltActive;
    PUCHAR SnapBltDst;
    const UCHAR *SnapBltSrc;
    SIZE_T SnapBltDstPitch;
    SIZE_T SnapBltSrcPitch;
    SIZE_T SnapBltPixels;
    BOOLEAN SnapBltSwapRb;
    BOOLEAN SnapBltForceOpaque;
    BOOLEAN SnapBltCleanDstPoc;
    SIZE_T SnapSliceFrom[AGXW_SNAP_HELPER_THREADS];
    SIZE_T SnapSliceTo[AGXW_SNAP_HELPER_THREADS];
#endif
} AGXW_G17_PRIMARY_POOL;

/* U1a (0.20.3.0): slot page Page's CPU and physical address. A pool slot's are
 * pool->Cpu/Physical[First + Page], the released expressions; an own-chunk
 * slot's page is page Page % 256 of its chunk Page / 256. */
static inline PVOID AgxwStandardSlotCpu(const AGXW_G17_PRIMARY_POOL *Pool,
    const AGXW_STANDARD_SNAPSHOT *Slot, SIZE_T Page)
{
    if (!Slot->OwnChunks)
        return Pool->Cpu[Slot->First + Page];
    return Slot->OwnCpu[Page / AGXW_G17_PRIMARY_CHUNK_PAGES] +
           (Page % AGXW_G17_PRIMARY_CHUNK_PAGES) * NTASI_AGX_BO_UAT_PAGE_SIZE;
}

static inline uint64_t AgxwStandardSlotPhysical(const AGXW_G17_PRIMARY_POOL *Pool,
    const AGXW_STANDARD_SNAPSHOT *Slot, SIZE_T Page)
{
    if (!Slot->OwnChunks)
        return Pool->Physical[Slot->First + Page];
    return Slot->OwnPhysical[Page / AGXW_G17_PRIMARY_CHUNK_PAGES] +
           (uint64_t)(Page % AGXW_G17_PRIMARY_CHUNK_PAGES) * NTASI_AGX_BO_UAT_PAGE_SIZE;
}

_Static_assert(
    sizeof(MDL) + (SIZE_T)AGXW_SOURCE_ALIAS_BATCH_PAGES *
            NTASI_AGX_BO_SHADOW_MAX_SUBPAGES * sizeof(PFN_NUMBER) <
        0x8000u,
    "batch MDL must fit the signed CSHORT MDL.Size field");

typedef struct _AGXW_SOURCE_ALIAS_BATCH {
    PAGXW_ADAPTER Adapter;
    /* A run-sized alias, exactly the same kind of object a per-record alias
     * is: borrowed source PFNs and a cache type, no page ownership.  It is
     * passed to the SAME scratch map/unmap helpers, so the batched window
     * inherits their IRQL ceiling, slot exclusion and unmap bugcheck. */
    AGXW_ALLOCATION_SOURCE_ALIAS Alias;
    AGXW_ALLOCATION_SOURCE_ALIAS BackingAlias;
    PMDL BackingMdl;
    PVOID Mapping;
    PVOID BackingMapping;
    PVOID BackingCpuAddress;
    SIZE_T PageCount;
} AGXW_SOURCE_ALIAS_BATCH;

struct _AGXW_PRIMARY_WRITE_SET {
    struct _AGXW_PRIMARY_WRITE_SET *Next;
    uint32_t VmId, Count, Capacity;
    BOOLEAN Published;
    BOOLEAN Acquired;
    BOOLEAN HasPrimaryPages;
    BOOLEAN HasStandardPrimaryPages;
    BOOLEAN HasNonPrimaryShadowWrites;
    uint64_t AcquiredUatGeneration;
    uint64_t AcquiredShadowGeneration;
    uint32_t DirectWriteRangeCount;
    struct {
        uint64_t StartVa;
        uint64_t EndVa;
    } DirectWriteRanges[20];
    struct {
        uint64_t VirtualAddress, PhysicalAddress;
        BOOLEAN Write;
        BOOLEAN NonPrimaryShadowWrite;
        AGXW_SUBMISSION_SHADOW_REFERENCE Reference;
    } Pages[1];
};

#define AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT 3u

#if AGXW_ENABLE_SCANOUT_ADOPTION
VOID AgxwAdoptNoteCddTouchLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation);
#else /* !AGXW_ENABLE_SCANOUT_ADOPTION */
/* Bisect configuration: the adoption helpers emit no code.  The argument
 * casts keep every call site's locals "used" under /W4 /WX. */
#define AgxwAdoptUnlinkForDestroyLocked(Adapter, Allocation) \
    ((void)(Adapter), (void)(Allocation))
#define AgxwAdoptNoteCddTouchLocked(Adapter, Allocation) \
    ((void)(Adapter), (void)(Allocation))
#define AgxwDiagLatchScanoutSampleLocked(Adapter, Refs, Count, Cached, \
                                         Adopted)                      \
    ((void)(Adapter), (void)(Refs), (void)(Count), (void)(Cached),     \
     (void)(Adopted))
#endif /* AGXW_ENABLE_SCANOUT_ADOPTION */

#define AGXW_CDD_ALIAS_SITE_NONE          0u
#define AGXW_CDD_ALIAS_SITE_LINEAR_DEST   1u
#define AGXW_CDD_ALIAS_SITE_ROWVA_DEST    2u
#define AGXW_CDD_ALIAS_SITE_ROWVA_SRCPROBE 3u
#define AGXW_CDD_ALIAS_SITE_ROW_SOURCE    4u
#define AGXW_CDD_ALIAS_SITE_ROW_DEST      5u
#define AGXW_CDD_ALIAS_SITE_FILL_DEST     6u
#define AGXW_CDD_ALIAS_SITE_REFRESH_PAGE  7u
#define AGXW_CDD_ALIAS_SITE_LINEAR_OVERLAY 8u

#define AGXW_CDD_FB_PRED_NONE            0u
#define AGXW_CDD_FB_PRED_GATE            1u
#define AGXW_CDD_FB_PRED_PAGE_COUNT      2u
#define AGXW_CDD_FB_PRED_STATE           3u
#define AGXW_CDD_FB_PRED_OWNER           4u
#define AGXW_CDD_FB_PRED_PAGE_INDEX      5u
#define AGXW_CDD_FB_PRED_UNBOUND         6u
#define AGXW_CDD_FB_PRED_SUBPAGES        7u
#define AGXW_CDD_FB_PRED_GPU_DIRTY       8u
#define AGXW_CDD_FB_PRED_ALIAS           9u
#define AGXW_CDD_FB_PRED_BACKING        10u
#define AGXW_CDD_FB_PRED_LOOKUP         11u
#define AGXW_CDD_FB_PRED_PHYSICAL       12u

/* Internal cross-TU memory prototypes */
BOOLEAN AgxwAllocationValid(const AGXW_ALLOCATION *Allocation,
                                    const PAGXW_ADAPTER Adapter);
BOOLEAN AgxwAllocationOwnsCanonicalBacking(
    const AGXW_ALLOCATION *Allocation);
BOOLEAN AgxwAllocationShadowGpuAuthoritative(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    const struct ntasi_agx_bo_shadow_page *Page);
BOOLEAN AgxwAllocationShadowCanPublishLocked(
    PAGXW_ADAPTER Adapter, const AGXW_ALLOCATION *Allocation,
    PAGXW_ALLOCATION_FALLBACK_RECORD Record);
VOID AgxwMemoryLock(PAGXW_ADAPTER Adapter);
VOID AgxwMemoryUnlock(PAGXW_ADAPTER Adapter);
AGXW_ALLOCATION *AgxwAllocationFromDriverHandle(
    HANDLE AllocationHandle, PAGXW_ADAPTER Adapter);
AGXW_ALLOCATION *AgxwAllocationOfMapping(
    const AGXW_APERTURE_MAPPING *Mapping, PAGXW_ADAPTER Adapter);
PAGXW_KERNEL_ALLOCATION AgxwMemoryShadowBackingAt(
    AGXW_ALLOCATION *Allocation, SIZE_T PageIndex);
VOID AgxwCddNoteAliasMapFail(
    PAGXW_ADAPTER Adapter, SIZE_T PageIndex, ULONG Site);
PAGXW_ALLOCATION_FALLBACK_RECORD AgxwMemoryFallbackAtLocked(
    AGXW_ALLOCATION *Allocation, SIZE_T PageIndex);
ULONG AgxwMemoryShadowLookupBucket(
    const AGXW_ADAPTER *Adapter, uint64_t PhysicalAddress);
NTSTATUS AgxwMemoryDirectBackingReadyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation);
VOID AgxwStandardSnapshotCopyRange(
    const AGXW_G17_PRIMARY_POOL *pool,
    const AGXW_STANDARD_SNAPSHOT *snapshot,
    const UCHAR *whole_bytes,
    SIZE_T piece_from,
    SIZE_T slice_from,
    SIZE_T slice_to,
    BOOLEAN swizzle_rb);
#if defined(__clang__) && defined(_M_ARM64) && defined(_KERNEL_MODE)
#define AGXW_USER_BLT_NO_SIMD __attribute__((target("no-fp-armv8,no-neon")))
#else
#define AGXW_USER_BLT_NO_SIMD
#endif
AGXW_USER_BLT_NO_SIMD
VOID AgxwUserBltCopyRow(
    PUCHAR Dst,
    const UCHAR *Src,
    SIZE_T Pixels,
    BOOLEAN SwapRb,
    BOOLEAN ForceOpaque);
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
    BOOLEAN CleanDstPoc);
NTSTATUS AgxwStandardSnapshotsReserve(PAGXW_ADAPTER Adapter, ULONG Pages);
BOOLEAN AgxwG17PrimaryPlanValid(const struct agxw_allocation_plan *Plan);
BOOLEAN AgxwG17StandardPrimaryPlanValid(const struct agxw_allocation_plan *Plan);
BOOLEAN AgxwStandardPrimary(const AGXW_ALLOCATION *Allocation);
NTSTATUS AgxwMemoryPrimaryArenaReserve(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation,
    SIZE_T LeafCount);
NTSTATUS AgxwMemoryPrimaryArenaAttach(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation);
VOID AgxwMemorySourceAliasRelease(
    PAGXW_ALLOCATION_SOURCE_ALIAS Alias);
PVOID AgxwMemorySourceAliasMapLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    ULONG Slot);
VOID AgxwMemorySourceAliasUnmapLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    PVOID Mapping,
    ULONG Slot);
VOID AgxwMemorySourceAliasBatchRelease(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwMemorySourceAliasBatchProvision(PAGXW_ADAPTER Adapter);
SIZE_T AgxwMemorySourceAliasBatchMapLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION_FALLBACK_RECORD Records,
    SIZE_T StartIndex, SIZE_T LimitIndex,
    AGXW_SOURCE_ALIAS_BATCH *Batch,
    BOOLEAN *Usable);
VOID AgxwMemorySourceAliasBatchUnmapLocked(
    AGXW_SOURCE_ALIAS_BATCH *Batch);
NTSTATUS AgxwMemoryFallbackRecordsProvision(
    PAGXW_ADAPTER Adapter, SIZE_T RecordCount,
    PAGXW_ALLOCATION Owner, BOOLEAN TransactionReserve,
    BOOLEAN EagerBacking,
    ULONG RecordsTag,
    PAGXW_ALLOCATION_FALLBACK_RECORD *RecordsOut);
NTSTATUS AgxwMemoryFallbackPrepareSparseBackingLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    BOOLEAN *SharedExistingOut);
VOID AgxwMemoryFallbackReleaseSparseBackingLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION_FALLBACK_RECORD Record,
    enum agxw_shadow_backing_event Event);
VOID AgxwMemoryFallbackRecordsDestroy(
    PAGXW_ALLOCATION_FALLBACK_RECORD Records, SIZE_T RecordCount,
    ULONG RecordsTag);
VOID AgxwMemoryDestroyAllocationFallbackAdmission(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation);
BOOLEAN AgxwMemorySourceAliasMatches(
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES]);
NTSTATUS AgxwMemorySourceAliasBind(
    const AGXW_ALLOCATION *Allocation,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    PAGXW_ALLOCATION_SOURCE_ALIAS Alias);
VOID AgxwMemorySourceAliasAdoptCommitted(
    const AGXW_ALLOCATION *Allocation,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    PAGXW_ALLOCATION_SOURCE_ALIAS Destination,
    PAGXW_ALLOCATION_SOURCE_ALIAS Prepared);
NTSTATUS AgxwMemoryGatherSourcePageLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES]);
NTSTATUS AgxwMemoryCopySourceIntoShadowLocked(
    PAGXW_ADAPTER Adapter,
    const AGXW_ALLOCATION_SOURCE_ALIAS *Alias,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    PAGXW_KERNEL_ALLOCATION Backing);
NTSTATUS AgxwMemoryCopySourceToShadowPageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex);
BOOLEAN AgxwAllocationSourcePagesMapped(
    const AGXW_ADAPTER *Adapter, const AGXW_ALLOCATION *Allocation,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES]);
BOOLEAN AgxwShadowSlabHasActiveGpuWriteLocked(
    const AGXW_ADAPTER *Adapter, uint64_t PhysicalAddress);

/* Non-primary allocations whose fragmented Aperture / implicit system-memory
 * 16 KiB shadow slabs must stay coherent with the underlying 4 KiB Windows OS
 * source pages. agxw_allocation_plan_g17_local() clears Plan.cpu_visible on
 * shareable allocations solely so dxgmms2 permits LOCAL|APERTURE residency;
 * when VidMm places or evicts such a shared allocation into fragmented system
 * memory (e.g. shared with WARP / IddCx on an external display), external
 * readers access the OS 4 KiB source pages directly rather than our private
 * shadow slabs. Local Segment 2 allocations never bind shadow slabs and pay
 * zero overhead. */
static __forceinline BOOLEAN AgxwAllocationShadowNeedsSourceCoherency(
    const AGXW_ALLOCATION *Allocation)
{
    if (Allocation == NULL || Allocation->Plan.primary ||
        Allocation->DirectScanout)
        return FALSE;
    return (Allocation->Plan.cpu_visible != 0u ||
            (Allocation->Plan.shareable != 0u &&
             (Allocation->Plan.flags & AGXW_ALLOC_NO_CPU_MAP) == 0u))
               ? TRUE
               : FALSE;
}

/* Source-lifetime check for copying a bound shadow slab back into its 4 KiB
 * Windows source pages:
 *  - AccessedPhysically == TRUE: VidMm tracks source residency via
 *    MAP_APERTURE_SEGMENT / UNMAP_APERTURE_SEGMENT (ApertureMappings ledger).
 *  - AccessedPhysically == FALSE: VidMm uses implicit system memory (Segment 0)
 *    with no MAP_APERTURE_SEGMENT entries; the 4 KiB OS PFNs stay pinned for
 *    as long as the UAT leaf stays bound (and unmap is blocked while
 *    SubmissionReferenceCount > 0). */
static __forceinline BOOLEAN AgxwAllocationShadowSourceLiveLocked(
    const AGXW_ADAPTER *Adapter,
    const AGXW_ALLOCATION *Allocation,
    const AGXW_ALLOCATION_FALLBACK_RECORD *Record)
{
    if (Adapter == NULL || Allocation == NULL || Record == NULL ||
        Record->Page.bound == 0u || Record->Alias.Mdl == NULL ||
        !AgxwMemorySourceAliasMatches(&Record->Alias, Record->Page.source_pa))
        return FALSE;
    if (!Allocation->AccessedPhysically)
        return TRUE;
    return AgxwAllocationSourcePagesMapped(
        Adapter, Allocation, Record->Page.source_pa);
}
NTSTATUS AgxwMemoryCopyShadowBytesToSourcePageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex);
NTSTATUS AgxwMemoryCopyShadowRunToSourceLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T FirstPage, SIZE_T PageCount);
NTSTATUS AgxwMemoryCopyShadowToSourcePageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex);
NTSTATUS AgxwValidateOneAllocationShadowPageLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T PageIndex,
    const struct agxw_dxgk_pte Source[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    uint64_t DriverProtection, BOOLEAN *Valid,
    BOOLEAN *Direct, uint64_t *EncodedPte);
NTSTATUS AgxwFindAllocationShadowPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut);
NTSTATUS AgxwReferenceAllocationShadowRecordForSubmissionLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation, SIZE_T PageIndex,
    uint64_t PhysicalAddress, PAGXW_ALLOCATION_FALLBACK_RECORD Record,
    PAGXW_SUBMISSION_SHADOW_REFERENCE Reference);
NTSTATUS AgxwResolveDisplayApertureOffsetLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T Length, uint64_t *ResolvedOffset,
    struct agxw_aperture_resolve_diag *Diag);
NTSTATUS AgxwMemoryCompleteFallbackReadyLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    BOOLEAN RequirePrimary, BOOLEAN RequireLiveDisplay,
    BOOLEAN AllowUncommittedForRead,
    SIZE_T *FailedPage, ULONG *FailedPredicate);
BOOLEAN AgxwStandardWriteSetsLive(const AGXW_ALLOCATION *Allocation);
BOOLEAN AgxwStandardQuarantined(const AGXW_ALLOCATION *Allocation);
NTSTATUS AgxwStandardSnapshotAcquireLocked(PAGXW_ADAPTER Adapter,
    PAGXW_ALLOCATION Allocation, SIZE_T Length,
    PAGXW_DISPLAY_PHYSICAL_REFERENCE References, SIZE_T Capacity, SIZE_T *Count);

static __forceinline VOID AgxwShadowCopy16K(PUCHAR Dst, const UCHAR *Src)
{
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
    if ((((uintptr_t)Dst | (uintptr_t)Src) & 15u) == 0u) {
        SIZE_T blocks = NTASI_AGX_BO_UAT_PAGE_SIZE >> 7;
        PUCHAR d = Dst;
        const UCHAR *s = Src;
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
        return;
    }
#endif
    RtlCopyMemory(Dst, Src, NTASI_AGX_BO_UAT_PAGE_SIZE);
}

static __forceinline VOID AgxwShadowCleanPageNoDsb(const VOID *Ptr)
{
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
    uintptr_t addr = (uintptr_t)Ptr & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)Ptr + NTASI_AGX_BO_UAT_PAGE_SIZE;
    __dsb(_ARM64_BARRIER_ISHST);
    while (addr < end) {
        __asm__ __volatile__("dc cvac, %0" :: "r"(addr) : "memory");
        addr += 64u;
    }
#else
    UNREFERENCED_PARAMETER(Ptr);
#endif
}

static __forceinline VOID AgxwShadowCopySlice(
    const UCHAR *SourceMapping,
    const AGXW_SHADOW_COPY_IN_ITEM *Items,
    ULONG Start,
    ULONG End)
{
    ULONG i;

    for (i = Start; i < End; i++) {
        PAGXW_KERNEL_ALLOCATION backing = AgxwMemoryShadowBackingAt(
            Items[i].Allocation, Items[i].PageIndex);
        const UCHAR *src_page =
            SourceMapping + (SIZE_T)i * (SIZE_T)NTASI_AGX_BO_UAT_PAGE_SIZE;
        AgxwShadowCopy16K((PUCHAR)backing->CpuAddress, src_page);
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
        if (backing->CacheType == MmCached)
            AgxwShadowCleanPageNoDsb(backing->CpuAddress);
#else
        if (backing->CacheType == MmCached)
            KeFlushIoBuffers(backing->Mdl, FALSE, TRUE);
#endif
    }
}

#endif /* APPLE_AGX_WDDM_MEMORY_INTERNAL_H */
