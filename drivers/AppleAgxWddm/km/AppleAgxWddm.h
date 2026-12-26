/* SPDX-License-Identifier: MIT */
#ifndef APPLE_AGX_WDDM_H
#define APPLE_AGX_WDDM_H

/*
 * AppleAgxWddm -- WDDM render miniport for the Apple AGX GPU (G14S / T6020).
 *
 * This is the dxgkrnl-facing front end. It owns no GPU hardware logic of its
 * own: every hardware decision is delegated to the portable cores under
 * drivers/AppleAgxGpu/cores/, which are already OS-independent and host-tested.
 * See ../README.md for the architecture decision and ../CONTRACT.md for the
 * kernel<->userspace ABI.
 *
 * AppleAgxWddm is the sole live AGX owner in the production NTAS0024 topology.
 * AppleDisplay owns the separate DCP scanout engine; AppleAgxGpu contributes
 * the portable cores compiled into this binary but does not bind concurrently.
 * Entry points fail closed rather than succeeding silently -- a miniport that
 * lies to dxgkrnl corrupts the desktop.
 */

/*
 * Pin the functional DDI revision before any WDK header is included.
 *
 * d3dukmdt.h deliberately defaults an undefined DXGKDDI_INTERFACE_VERSION to
 * the newest revision in that WDK.  The pinned 26100 WDK therefore made this
 * driver register a WDDM 3.2 DRIVER_INITIALIZATION_DATA even though its real
 * callback surface was much older.  dxgkrnl quite correctly rejected the later
 * capability claim as STATUS_REVISION_MISMATCH.  The value has to be numeric
 * here because the symbolic name is declared by the header whose conditional
 * layout this definition controls.
 *
 * 0x6003 is DXGKDDI_INTERFACE_VERSION_WDDM2_1.
 *
 * WHY 2.1 AND NOT 2.0.  DWM will not build a flip-model composition target for
 * an adapter whose multi-plane-overlay surface it does not recognise, and the
 * MPO revision dxgkrnl asks a modern driver for is MPO3
 * (DxgkDdiCheckMultiPlaneOverlaySupport3 /
 * DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3).  Both live in the 2.1
 * block of DRIVER_INITIALIZATION_DATA and are unreachable at 2.0 -- the struct
 * literally has no member to store them in.
 *
 * WHAT 2.1 COSTS.  Exactly six DDIs, and this driver now implements all six:
 *   DxgkDdiCheckMultiPlaneOverlaySupport3          AppleAgxWddmDisplay.c
 *   DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3
 *   DxgkDdiPostMultiPlaneOverlayPresent            AppleAgxWddmDisplay.c
 *   DxgkDdiControlModeBehavior                     AppleAgxWddmDisplay.c
 *   DxgkDdiUpdateMonitorLinkInfo                   AppleAgxWddmDisplay.c
 *   DxgkDdiValidateUpdateAllocationProperty        AppleAgxWddmMemory.c
 * That is the complete 2.1 delta, confirmed against the pinned WDK's
 * dispmprt.h.  The hardware-scheduling family (CreateHwContext/CreateHwQueue/
 * SubmitCommandToHwQueue/SwitchToHwContextList/ResetHwEngine), the periodic
 * frame notifications, DxgkDdiSetTimingsFromVidPn, the DxgkDdiSetTarget*
 * family, DxgkDdiDisplayDetectControl, DxgkDdiQueryConnectionChange,
 * DxgkDdiExchangePreStartInfo and DxgkDdiGetMultiPlaneOverlayCaps are all in
 * the 2.2 block, NOT 2.1 -- an earlier note in this file attributed them to
 * 2.1 and that was wrong.
 *
 * TRIED AND REVERTED (0.1.463): 0x700A (WDDM 2.2).  It compiled and the GPU
 * then failed to load: CM_PROB_FAILED_ADD, ProblemStatus 0xC0000219
 * STATUS_DRIVER_UNABLE_TO_LOAD -- the 2.2 surface above was entirely absent.
 * AppleAgxWddmHwSched.c now holds that family behind a 2.2 guard so the next
 * uplift is a change to this one number rather than new code.
 */
#define AGXW_DDI_INTERFACE_VERSION 0x9006
#if defined(DXGKDDI_INTERFACE_VERSION)
#if DXGKDDI_INTERFACE_VERSION != AGXW_DDI_INTERFACE_VERSION
#error AppleAgxWddm must be compiled with the WDDM 2.4 DDI interface
#endif
#else
#define DXGKDDI_INTERFACE_VERSION AGXW_DDI_INTERFACE_VERSION
#endif

#include <ntddk.h>
#include <dispmprt.h>

_Static_assert(DXGKDDI_INTERFACE_VERSION ==
                   DXGKDDI_INTERFACE_VERSION_WDDM2_4,
               "AppleAgxWddm DDI table must be WDDM 2.4");

#include "agxw_contract.h"
#include "agxw_dma_copy.h"
#include "agxw_barrier_elision.h"
#include "agxw_backing_pool.h"
#include "agxw_completion.h"
#include "agxw_clock.h"
#include "agxw_unified_snapshot_copy.h"
#include "agxw_scanout.h"
#include "agxw_cdd_copy.h"
#include "agxw_context.h"
#include "agxw_context0.h"
#include "agxw_direct_binding.h"
#include "agxw_firmware.h"
#include "agxw_hardware.h"
#include "agxw_history.h"
#include "agxw_lifecycle.h"
#include "agxw_kernel_uat.h"
#include "agxw_kernel_policy.h"
#include "agxw_kmd_wait.h"
#include "agxw_unified_admission.h"
#include "agxw_memory.h"
#include "agxw_paging.h"
#include "agxw_direct_wb_marks.h"
#include "agxw_queue.h"
#include "agxw_resources.h"
#include "agxw_startmode.h"
#include "agxw_submit_resolution.h"
#include "agxw_uat_backend.h"
#include "agxw_vm.h"
#include "apple_pmgr.h"
#include "AppleAscCore.h"
#include "agx_rtkit_transport.h"
#include "agx_initdata.h"
#include "agx_hwdata_iomap.h"
#include "agx_cmdstream.h"
#include "agx_queue.h"
#include "agx_publication_coordinator.h"
#include "agx_submission_ring_publish.h"
#include "agx_heap_set.h"
#include "agx_time.h"
#include "agx_bo_backing.h"
#include "agx_recovery.h"
#include "agxkmd_t6020_params.h"
#include "agxw_agx3_params.h"
#include "agxw_unified_resources.h"
#include "AppleDisplayLibrary.h"

/*
 * AGXW_ADAPTER embeds APPLE_DISPLAY_DEVICE, which embeds DXGKRNL_INTERFACE,
 * whose layout is selected by DXGKDDI_INTERFACE_VERSION -- and AppleDisplay.c
 * is a SEPARATE translation unit that pins its own copy of that macro before
 * any WDK header (see drivers/AppleDisplay/AppleDisplay.h).  If the two pins
 * disagree, both halves of this binary compile cleanly and then disagree about
 * where every APPLE_DISPLAY_DEVICE field after DxgkInterface lives.  WDDM 2.1
 * moves them 16 bytes on its own; that exact shift has already been observed
 * live, as three impossible NULL/state predicates failing unified StartDevice.
 *
 * This is the only cheap place the two constants are visible at once, so this
 * is where they are held equal.  A runtime sizeof/offset check in
 * AppleDisplayLibraryInitializeEmbedded catches the same drift, but only after
 * a boot; this catches it here.
 */
_Static_assert(APPLE_DISPLAY_EMBEDDED_DDI_INTERFACE_VERSION ==
                   AGXW_DDI_INTERFACE_VERSION,
               "embedded AppleDisplay DDI pin must equal the miniport's");

#define AGXW_POOL_TAG 'WXGA' /* "AGXW" */
#define AGXW_SOURCE_ALIAS_SCRATCH_COUNT 2u
/* Native UAT pages covered by ONE batched source-alias mapping.
 *
 * The two single-page scratch windows above are the right shape for the
 * paging/transaction paths, which touch one leaf at a time.  They are the
 * wrong shape for a whole-surface refresh: a 3024x1964 BGRA primary is 1452
 * native pages, and mapping/unmapping each one separately costs 1452
 * MmUnmapReservedMapping calls, every one of which is a TLB shootdown that
 * IPIs all ten processors.  Measured live 2026-08-19 during boot: CPU 4 in
 * KxFlushMultipleTb <- MiFlushTbList <- MmUnmapReservedMapping <-
 * AppleAgxWddm.sys, every other processor parked in HalProcessorIdle, i.e.
 * starved by the shootdown traffic.
 *
 * The ceiling is MDL.Size, a CSHORT: sizeof(MDL) + 8 * ADDRESS_AND_SIZE_TO_
 * SPAN_PAGES must stay under 0x8000 or the field goes negative.  That caps a
 * single MDL at 4089 4-KiB PFNs = 1022 native pages.  512 leaves generous
 * headroom (2048 PFNs, MDL.Size 0x4030) and still turns the 1452-page primary
 * into three map/unmap pairs instead of 1452.  Anything larger buys at most
 * one fewer shootdown per frame.
 *
 * This is NOT the reverted persistent per-alias mapping (see the historical
 * note in AppleAgxWddmMemory.c): the batch mapping still cannot outlive the
 * copy that took it, so no cached pointer can survive a rebind. */
#define AGXW_SOURCE_ALIAS_BATCH_PAGES 512u
#define AGXW_FINAL_SYNC_SEEN_CAPACITY 32768u

/* v92 scanout-candidate census threshold: a SHAREABLE CreateAllocation of at
 * least this many bytes is counted as a full-screen-class DWM composition
 * surface (the DirectFlip candidate), not a small shared texture.  The native
 * panel primary is 3024*1964*4 = 23756800 bytes; 20 MiB cleanly separates a
 * full-screen surface from the sub-megabyte shared textures apps also create,
 * without hard-coding an exact resolution. */
#define AGXW_SCANOUT_CANDIDATE_MIN_BYTES (20u * 1024u * 1024u)
/* The batched window is scratch SLOT AGXW_SOURCE_ALIAS_SCRATCH_COUNT: it is
 * leased through the same AllocationSourceAliasScratchMask and the same
 * map/unmap helpers as the two single-page windows, so it inherits their IRQL
 * ceiling, their exclusive-slot invariant and their unmap bugcheck rather than
 * introducing a second, unaudited reserved-mapping protocol.  The number of
 * SINGLE-PAGE windows is still exactly two. */
#define AGXW_SOURCE_ALIAS_BATCH_SLOT AGXW_SOURCE_ALIAS_SCRATCH_COUNT
#define AGXW_CDD_BATCH_DESTINATION_SLOT \
    (AGXW_SOURCE_ALIAS_BATCH_SLOT + 1u)

_Static_assert(
    (SIZE_T)AGXW_SOURCE_ALIAS_BATCH_PAGES *
            NTASI_AGX_BO_UAT_PAGE_SIZE ==
        (SIZE_T)AGXW_CDD_COPY_BATCH_BYTES,
    "CDD portable and kernel batch sizes must agree");

#define AGXW_CHIP_ID_T6020 0x6020u
/* How many pages of a GPU-VA CDD copy get their content sampled before
 * the probe stops paying for itself.  See AgxwCddCopyFallbackRowFrom
 * GpuVaLocked. */
#define AGXW_CDD_VA_CONTENT_PROBE_PAGES 4096
/* Customer-flagged status family carrying which event-channel readiness latch
 * refused a completion drain.  See AgxwCompletionEventLiveLocked. */
#define AGXW_STATUS_EVENT_LATCH_BASE ((NTSTATUS)0xE0A00000L)
#define AGXW_STATUS_IS_EVENT_LATCH(s) \
    (((ULONG)(s) & 0xFFFFFFF0u) == (ULONG)AGXW_STATUS_EVENT_LATCH_BASE)
/* Which arm of the queue-backend readiness gate refused.  See
 * AgxwQueueCompletionStampViewLocked. */
#define AGXW_STATUS_QUEUE_BACKEND_BASE ((NTSTATUS)0xE0A10000L)
#define AGXW_STATUS_IS_QUEUE_BACKEND(s) \
    (((ULONG)(s) & 0xFFFF0000u) == (ULONG)AGXW_STATUS_QUEUE_BACKEND_BASE)
/* How much contiguous system memory the cached zone may grow by before the
 * driver stops advertising headroom.  One carveout's worth: enough to unstick a
 * compositor working set that does not fit 1 GiB, without pretending the whole
 * of system RAM is GPU-addressable. */
#define AGXW_BACKING_POOL_ELASTIC_MAX_PAGES 65536u
#define AGXW_MAILBOX_DRAIN_LIMIT 1024u
#define AGXW_MAILBOX_RING_CAPACITY 8193u
#define AGXW_APPLICATION_RING_CAPACITY 1025u
#define AGXW_MAILBOX_WORK_ACTIVE   0x1L
#define AGXW_MAILBOX_WORK_WAKE     0x2L
#define AGXW_MAILBOX_WORK_CLOSED   0x4L
#define AGXW_MAILBOX_WORK_WAIT_APP 0x8L
#define AGXW_LEGACY_NOTIFICATION_CAPACITY 256u
#define AGXW_SCHEDULER_DPC_NOTIFICATION_BUDGET 64u

typedef struct _AGXW_QUEUE_BACKEND_STATE AGXW_QUEUE_BACKEND_STATE,
    *PAGXW_QUEUE_BACKEND_STATE;
typedef struct _AGXW_SUBMIT_BACKING AGXW_SUBMIT_BACKING,
    *PAGXW_SUBMIT_BACKING;
typedef struct _AGXW_READ_RETENTION_SNAPSHOT
    AGXW_READ_RETENTION_SNAPSHOT,
    *PAGXW_READ_RETENTION_SNAPSHOT;
typedef struct _AGXW_ALLOCATION AGXW_ALLOCATION, *PAGXW_ALLOCATION;
typedef struct _AGXW_ALLOCATION_LEAF_TRANSACTION
    AGXW_ALLOCATION_LEAF_TRANSACTION,
    *PAGXW_ALLOCATION_LEAF_TRANSACTION;
typedef struct _AGXW_SHADOW_LOOKUP_ENTRY {
    PAGXW_ALLOCATION Allocation;
    SIZE_T PageIndex;
    uint64_t PhysicalAddress;
    uint64_t Generation;
    PVOID Record;
    struct _AGXW_SHADOW_LOOKUP_ENTRY *Next;
} AGXW_SHADOW_LOOKUP_ENTRY, *PAGXW_SHADOW_LOOKUP_ENTRY;
typedef struct _AGXW_SUBMISSION_SHADOW_REFERENCE {
    PAGXW_ALLOCATION Allocation;
    SIZE_T PageIndex;
    uint64_t PhysicalAddress;
    uint64_t Generation;
    uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    uint8_t GpuWriteOwned;
    uint8_t Finalized;
    uint8_t DiagnosticSampled;
    uint8_t DiagnosticByteOr;
    /* The page was already authoritative in native GPU backing before this
     * serialized submission acquired write ownership.  A failed terminal
     * must preserve that older content instead of clearing gpu_dirty. */
    uint8_t GpuDirtyPreexisting;
} AGXW_SUBMISSION_SHADOW_REFERENCE,
    *PAGXW_SUBMISSION_SHADOW_REFERENCE;
/* Opaque retained physical leaf for direct scanout. Callers consume only
 * PhysicalAddress; the remaining identity fields are passed back unchanged
 * to the locked dereference helper. */
typedef struct _AGXW_DISPLAY_PHYSICAL_REFERENCE {
    uint64_t PhysicalAddress;
    PAGXW_ALLOCATION Allocation;
    uint64_t Generation;
    SIZE_T AperturePage;
    PVOID Record;
    /* 0 = durable aperture mapping, 1 = CPU-synchronized fallback mirror,
     * 2 = primary's own GPU/DCP backing record.  Both record-backed forms
     * use the same retention/release machinery, but only 1 may be refreshed
     * from the VidMm source alias on a flip cache hit. */
    uint8_t Fallback;
    uint8_t Retained;
} AGXW_DISPLAY_PHYSICAL_REFERENCE,
    *PAGXW_DISPLAY_PHYSICAL_REFERENCE;

#define AGXW_DISPLAY_REFERENCE_APERTURE       0u
#define AGXW_DISPLAY_REFERENCE_FALLBACK       1u
#define AGXW_DISPLAY_REFERENCE_DIRECT_BACKING 2u
/* A page of one of the two standard snapshot slots (AppleAgxWddmMemory.c
 * defines the same value). */
#define AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT 3u
struct ntasi_agx_submission_memory_plan;
struct ntasi_agx_submission_binding_set;
struct ntasi_agx_submit_plan;
struct ntasi_agx_publication_owner_live;
struct agxw_submit_transaction;
struct agxw_completion_store;
struct agxw_completion_transaction;
struct agxw_completion_notification;
struct agxw_tdr_idle_snapshot;
struct ntasi_agx_event_channel_live;
struct ntasi_agx_event_drain_buffer;

typedef struct _AGXW_KERNEL_ALLOCATION {
    PMDL Mdl;
    PVOID CpuAddress;
    uint64_t *PhysicalPages;
    SIZE_T PageCount;
    SIZE_T Size;
    MEMORY_CACHING_TYPE CacheType;
} AGXW_KERNEL_ALLOCATION, *PAGXW_KERNEL_ALLOCATION;

/* Header for an "elastic" backing block -- contiguous system memory used when
 * the carveout's cached zone is exhausted.  It is stored in the block's own
 * alignment prefix, immediately BELOW the aligned CpuAddress, because
 * AGXW_KERNEL_ALLOCATION sits inside AGXW_ADAPTER and growing it would move
 * every pinned crash-forensics offset.  The prefix is always at least one
 * Windows page: the allocator aligns up from raw_pa + 1 so the delta can never
 * be zero.  Such a block is recognised by its CpuAddress lying outside the
 * carveout zone, so no flag is needed in the allocation itself. */
/* One elastic backing block: contiguous system memory used when the carveout's
 * cached zone is exhausted.
 *
 * Contiguity is only required WITHIN each 16 KiB UAT page -- the GPU page table
 * is filled per page from PhysicalPages -- so a large allocation is stitched
 * from modest chunks rather than demanding one huge contiguous run.  That
 * matters: DWM's surfaces are ~23 MB and a 23 MB contiguous system allocation
 * is not dependable, which is why the first (single-chunk) version of this
 * could not rescue the allocation that actually mattered.
 *
 * Each chunk is over-allocated by one native page so its PHYSICAL base can be
 * rounded up to a 16 KiB boundary; the raw pointer is retained because it is
 * the only one MmFreeContiguousMemorySpecifyCache accepts.  The record is kept
 * in an adapter-owned list rather than in AGXW_KERNEL_ALLOCATION, which cannot
 * grow without moving every pinned crash-forensics offset. */
/* PoolFirstPage sentinel: this block is elastic, not a bitmap lease. */
#define AGXW_BACKING_POOL_PAGE_ELASTIC 0xFFFFFFFFu
#define AGXW_ELASTIC_CHUNK_PAGES 16u  /* 256 KiB of 16 KiB UAT pages */
typedef struct _AGXW_ELASTIC_RECORD {
    LIST_ENTRY Link;
    PVOID CpuAddress;
    PMDL Mdl;
    SIZE_T ChunkBytes;
    ULONG ChunkCount;
    ULONG OwnsMdl;
    PVOID Chunks[ANYSIZE_ARRAY];
} AGXW_ELASTIC_RECORD, *PAGXW_ELASTIC_RECORD;

/* ---------------------------------------------------------------------------
 * GPU MEMORY ARCHITECTURE
 *
 * Four sources back GPU-visible memory.  They are not interchangeable, and
 * which one an allocation lands in is decided by exactly two properties:
 * cacheability and whether it must be physically reserved.
 *
 *   1. AGBP carveout, NONCACHED half.  Real reserved DRAM carved by m1n1
 *      before Windows boots.  MANDATORY for DCP scanout donors: ARM64 forbids
 *      mapping one page both cached and noncached, and Windows maps all
 *      ordinary RAM write-back, so a scanout page can never be an ordinary
 *      system page.  This half cannot grow.  It is the only hard limit left.
 *
 *   2. AGBP carveout, CACHED half.  Firmware initdata and RTKit rings live
 *      here permanently (they need fixed physical addresses established before
 *      the OS boots); ordinary cached GPU buffers use it as a fast reserve.
 *
 *   3. Cached -> noncached SPILL.  When the cached half is exhausted a cached
 *      request is served from the noncached half.  One-way by construction:
 *      noncached is the stricter attribute, so this only forgoes caching,
 *      whereas the reverse would hand DCP pages the CPU may hold dirty.
 *
 *   4. ELASTIC backing.  Beyond both halves, cached requests come from
 *      contiguous system memory in 256 KiB chunks.  Contiguity is required
 *      only WITHIN a 16 KiB UAT page (the page table is filled per page from
 *      PhysicalPages), so large allocations are stitched, not demanded whole.
 *      Cached only, for the reason in (1).
 *
 * VidMm sits alongside all of this, not above it: the aperture segment we
 * advertise is 1 GiB and eviction (BuildPagingBuffer TRANSFER +
 * EvictionSegmentSet) is implemented, but honeykrisp leases from the carveout
 * DIRECTLY, so the pool that runs dry is not a WDDM segment and VidMm cannot
 * relieve it.  That asymmetry is the single most surprising thing about this
 * driver's memory model; a comparable WDDM driver over a virtual GPU has one
 * memory system and never hits it.
 *
 * CONSEQUENCES worth knowing before changing anything here:
 *   - An allocation's CacheType does NOT identify where its pages live once
 *     (3) or (4) can fire.  Resolve the owning zone by ADDRESS or PAGE INDEX.
 *     Two release paths got this wrong and one bugchecked the machine.
 *   - Only SCANOUT_DONOR/PRIMARY should ever request noncached.  Defaulting
 *     everything without AGXW_ALLOC_WRITEBACK to noncached exhausted the one
 *     inelastic resource while the elastic one sat unused.
 *   - HOW NONCACHED EXHAUSTION PRESENTS: as a BLACK DESKTOP, several layers
 *     away, with no error anywhere near the display path.  Measured end to end
 *     on 0.1.532 (2026-08-18):
 *
 *       noncached half 46974/49152 leased, 2178 free
 *         -> a 23,789,568-byte NONCACHED shadow provision fails
 *            (CREATE_ALLOCATION_FAILURE stage=6 FALLBACK_PROVISION,
 *             cache_class=2 NONCACHED, status=0xC000009A)
 *         -> AgxwQueueBufferVmPrepareLocked cannot build the queue buffer VM
 *            (QUEUE_CREATE step=12, STATUS_INSUFFICIENT_RESOURCES)
 *         -> submits fail STATUS_CONFLICTING_ADDRESSES (SUBMIT_DDI stage=10)
 *         -> SUBMIT_TRANSPORT attempts=0: nothing reaches the firmware
 *         -> nothing renders, so the surface the display path reads is
 *            legitimately all zeros (CDD_VA_CONTENT byte_or=0x00)
 *         -> black panel, with failures=0 on every display counter.
 *
 *     Read BACKING_POOL (used/free/largest_free_run per zone),
 *     CREATE_ALLOCATION_FAILURE and QUEUE_CREATE *first* when the desktop is
 *     black.  A whole session was spent downstream of this -- on the CDD copy
 *     path, aperture resolution, VidPn visibility, scanout adoption and Win32
 *     surface sharing -- all of which measured CORRECT while the allocator was
 *     quietly out of its one inelastic resource.  FIRMWARE_DOWN=0 and a
 *     healthy VidPn do not mean the GPU is being fed.
 * ------------------------------------------------------------------------- */

/* AGBP ownership is derived from the authenticated header before any data
 * alias exists: 512 MiB cached KMD, a 0-48 KiB 64-KiB-alignment gap, 256 MiB
 * VidMm local, then the roughly 256-MiB noncached KMD/DCP tail. No byte
 * belongs to two owners or appears through conflicting ARM64 attributes. */

/* DONOR RESERVE: the tail of the noncached zone that the one-way
 * cached->noncached SPILL may never consume.
 *
 * A scanout donor (AGXW_ALLOC_SCANOUT_DONOR) needs one CONTIGUOUS
 * 1452-native-page run in the noncached zone -- 23,789,568 B (the 64
 * KiB-rounded 3024x1964x4 panel surface) / 16 KiB -- and that class has no
 * elastic escape and no downgrade (ARM64 forbids the cached alias; a refused
 * noncached lease is final).  Without a reserve the spill fills and FRAGMENTS
 * the zone long before DWM creates its first donor (measured: noncached-zone
 * occupancy >80% at peak with donor=0 -- all of it elastic-eligible spilled
 * cached content), so the first donor create would fail 0xC000009A at
 * FALLBACK_PROVISION and adoption could never engage.
 *
 * Four donors: DWM's flip chain is measured at 3 buffers, +1 for swapchain
 * regeneration overlap.  Direct MmNonCached leases (donors, firmware objects)
 * still search the WHOLE zone. The reserve only stops cached spill; a request
 * that fits only in that tail is refused so its caller can apply an explicit,
 * class-specific policy without consuming scanout capacity. */
#define AGXW_SCANOUT_DONOR_NATIVE_PAGES 1452u
#define AGXW_BACKING_POOL_DONOR_RESERVE_PAGES \
    (4u * AGXW_SCANOUT_DONOR_NATIVE_PAGES)
_Static_assert(
    AGXW_BACKING_POOL_DONOR_RESERVE_PAGES <
        AGXW_BACKING_POOL_V1_PAGE_COUNT / 8u,
    "native local pilot must retain the four-donor tail");

typedef struct _AGXW_INITDATA_ALLOCATION {
    AGXW_KERNEL_ALLOCATION Backing;
    uint64_t PrimaryDva;
    uint64_t SecondaryDva;
    BOOLEAN PrimaryMapped;
    BOOLEAN SecondaryMapped;
} AGXW_INITDATA_ALLOCATION, *PAGXW_INITDATA_ALLOCATION;

/* Exact Asahi fw_status halt/resume evidence. Success means firmware accepted
 * the ordered halted=0, resume=1 publication; it does not by itself prove a
 * later queue epoch healthy. The TDR coordinator must retain that distinction. */
typedef struct _AGXW_RECOVERY_REPORT {
    ULONGLONG HaltCountAtEntry;
    ULONGLONG HaltCountAtExit;
    ULONG HaltedAtEntry;
    ULONG PollCount;
    NTSTATUS BoundaryStatus;
    BOOLEAN Succeeded;
} AGXW_RECOVERY_REPORT, *PAGXW_RECOVERY_REPORT;

typedef enum _AGXW_COMPLETION_TIMEOUT_ACTION {
    AgxwCompletionTimeoutApply = 0,
    AgxwCompletionTimeoutRecover,
    AgxwCompletionTimeoutDefer,
    AgxwCompletionTimeoutDiscard,
} AGXW_COMPLETION_TIMEOUT_ACTION;

struct _AGXW_ADAPTER;
typedef NTSTATUS (*AGXW_RECOVERY_HALTED_CALLBACK)(
    _Inout_ struct _AGXW_ADAPTER *Adapter,
    _Inout_opt_ PVOID Context);

typedef struct _AGXW_MMIO_MAPPING {
    BOOLEAN InUse;
    uint64_t Dva;
    SIZE_T PageCount;
} AGXW_MMIO_MAPPING, *PAGXW_MMIO_MAPPING;

#define AGXW_FIRMWARE_BOOT_TRACE_VALUE_NAME L"AgxwFirmwareBootTrace"
#define AGXW_FIRMWARE_BOOT_TRACE_MAGIC 0x54465741u /* 'AWFT', LE */
#define AGXW_FIRMWARE_BOOT_TRACE_VERSION 1u

#define AGXW_ASC_BOOT_TRACE_VALUE_NAME L"AgxwAscBootTrace"
#define AGXW_ASC_BOOT_TRACE_MAGIC 0x54534141u /* 'AAST', LE */
#define AGXW_ASC_BOOT_TRACE_VERSION 1u
#define AGXW_PAGING_DIAGNOSTICS_VALUE_NAME L"AgxwPagingDiagnostics"
/* REG_DWORD knob in the devnode driver key selecting how much the
 * per-submission diagnostics capture family does.  See AGXW_DIAG_LEVEL_*
 * in agxw_contract.h. Absent or malformed means AGXW_DIAG_LEVEL_OFF. */
#define AGXW_DIAGNOSTICS_LEVEL_VALUE_NAME L"AgxwDiagnosticsLevel"
#define AGXW_ASC_BOOT_TRACE_FLAG_PRE_RELEASE (1u << 0)
#define AGXW_ASC_BOOT_TRACE_FLAG_POST_RELEASE (1u << 1)
#define AGXW_ASC_BOOT_TRACE_FLAG_BOOT_TERMINAL (1u << 2)
#define AGXW_ASC_BOOT_TRACE_FLAG_MASK                                      \
    (AGXW_ASC_BOOT_TRACE_FLAG_PRE_RELEASE |                               \
     AGXW_ASC_BOOT_TRACE_FLAG_POST_RELEASE |                              \
     AGXW_ASC_BOOT_TRACE_FLAG_BOOT_TERMINAL)

/* Volatile boot evidence is copied before firmware rollback can reset RTKit,
 * then written at PASSIVE_LEVEL after the outer hardware transaction returns.
 * This deliberately remains separate from the stable 48-byte FULL result. */
struct agxw_firmware_boot_trace {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    uint32_t valid;
    int32_t rtkit_result;
    int32_t platform_status;
    int32_t release_status;
    uint32_t firmware_flags;
    uint32_t boot_step;
    uint32_t poll_attempts;
    uint32_t epmap_rounds;
    uint32_t messages_received;
    uint32_t messages_sent;
    uint32_t hello_version;
    uint32_t last_rx_endpoint;
    uint32_t last_tx_endpoint;
    uint64_t last_rx_payload;
    uint64_t last_tx_payload;
    int32_t last_sync_status;
    uint32_t sync_calls;
    uint32_t sync_failures;
    uint32_t direct_fallback_messages;
    uint32_t raw_i2a_control;
    uint32_t runtime_booted;
    uint32_t runtime_crashed;
    uint32_t reserved;
};

_Static_assert(sizeof(struct agxw_firmware_boot_trace) == 112u,
               "firmware boot trace ABI drift");

/*
 * ASC release-boundary evidence is intentionally a separate registry ABI.
 * AWFT v1 is already deployed and its exact 112-byte decoder must remain
 * useful for older packages. AAST v1 records only observations; none of its
 * values are consulted by the start or recovery path.
 *
 * Mailbox control words carry ENABLE bit 0, WPTR [11:8], RPTR [15:12],
 * FULL/EMPTY/OVERFLOW bits [16:18], and FIFOCNT [23:20]. Keeping the raw A2I
 * and I2A words makes pointer/fifo diagnosis possible without baking those
 * fields into this ABI. The pre/post samples bracket the proven Asahi-shaped
 * SGX-poke + CPU_CONTROL.START release sequence. The terminal sample is
 * frozen immediately when the bounded RTKit boot returns, before rollback.
 */
struct agxw_asc_boot_trace {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    uint32_t valid;
    uint32_t sample_flags;
    uint32_t reserved_header;

    uint32_t cpu_control_before;
    uint32_t cpu_status_before;
    uint32_t a2i_control_before;
    uint32_t i2a_control_before;

    uint32_t cpu_control_after;
    uint32_t cpu_status_after;
    uint32_t a2i_control_after;
    uint32_t i2a_control_after;

    uint32_t cpu_control_terminal;
    uint32_t cpu_status_terminal;
    uint32_t a2i_control_terminal;
    uint32_t i2a_control_terminal;

    uint32_t pmgr_gpx_before;
    uint32_t pmgr_afr_before;
    uint32_t pmgr_gfx_before;
    uint32_t pmgr_gpx_terminal;
    uint32_t pmgr_afr_terminal;
    uint32_t pmgr_gfx_terminal;

    uint32_t sgx_poke_before;
    uint32_t sgx_poke_after;
    uint32_t sgx_poke_terminal;
    uint32_t reserved_tail;
};

_Static_assert(sizeof(struct agxw_asc_boot_trace) == 112u,
               "ASC boot trace ABI drift");

/* The SDK's UNREFERENCED_PARAMETER expands to a bare `(P)`, which trips
 * -Wunused-value under clang-cl at /W4 /WX when it appears inside a macro
 * expansion. `(void)(P)` is the form clang accepts everywhere. */
#define AGXW_UNUSED(P) ((void)(P))

/* VidMm's aperture offsets are not AGX bus addresses. Each live range is
 * backed by an MDL whose PFN array is the sole provenance for translating the
 * segment offset into a system physical address. The array is allocated once
 * at AddDevice, so BuildPagingBuffer never allocates from the paging path. */
/* Item 4 (the coordinator's ledger decision, 2026-11-21): one entry per page
 * of the 1 GiB aperture (AGXW_APERTURE_SEGMENT_SIZE / 4 KiB), about 18 MiB
 * allocated at adapter start: the entries are disjoint, non-empty intervals
 * of aperture pages, so they can never outnumber it and the ledger cannot
 * fill. Every walk is bounded by the entries in use (they are kept dense). */
#define AGXW_APERTURE_MAPPING_CAPACITY 262144u
#define AGXW_PAGE_TABLE_SHADOW_CAPACITY 4096u
#define AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY \
    AGXW_PAGE_TABLE_SHADOW_CAPACITY
#define AGXW_APERTURE_INVALID_PFN ((PFN_NUMBER)-1)

typedef struct _AGXW_APERTURE_MAPPING {
    SIZE_T OffsetInPages;
    SIZE_T NumberOfPages;
    /* Page offset of this mapping's first page WITHIN the allocation, taken
     * verbatim from the MapApertureSegment MdlOffset argument.  This is an
     * index, never a retained MDL pointer -- the PFN snapshot stays the only
     * lifetime-safe view of the pages.  Without this index the ledger cannot
     * say which part of an allocation a mapping covers, so a multi-call
     * (64-KiB-chunked) mapping is indistinguishable from a partial alias and
     * has to fail closed. */
    SIZE_T AllocationPageOffset;
    uint64_t Generation;
    PHYSICAL_ADDRESS DummyPage;
    HANDLE Device;
    HANDLE Allocation;
    /* Part 8 (M2): the allocation Allocation resolved to at MAP (an open
     * handle's allocation; Allocation itself otherwise), looked up by value. */
    HANDLE ResolvedAllocation;
    /* Part 8 (point 2(a)): the allocation's stamp at MAP, its CreateGeneration
     * (never reused, never 0). Every lookup that matches an entry to an
     * allocation requires it: the handle alone never matches again, since a
     * recycled address gives a new allocation the old handle. 0: no
     * allocation (an allocationless MAP, a dummy), which matches nothing. */
    uint64_t AllocationStamp;
    /* Part 8 (N3): the owning device's process, read at MAP from the live
     * device the MAP names, so no later lookup reads the device through its
     * handle (a device destroyed while its allocation lives). */
    HANDLE OwnerProcess;
    /* and that process's never-reused ordinal (AgxwProcessOrdinalLocked), so
     * a new process at a destroyed one's address never matches. */
    ULONG64 OwnerProcessOrdinal;
    UINT MapFlags;
    volatile LONG DisplayReferenceCount;
    BOOLEAN InUse;
    BOOLEAN Dummy;
} AGXW_APERTURE_MAPPING, *PAGXW_APERTURE_MAPPING;

/*
 * VidMm backs an aperture allocation with arbitrary 4 KiB PFNs. AGX table
 * descriptors, however, name one physically contiguous/aligned 16 KiB page.
 * Each live implicit page-table allocation therefore has a driver-owned
 * hardware twin. The VidMm bytes remain canonical and are mirrored on every
 * UPDATE_PAGE_TABLE so eviction/remap can reconstruct a new twin exactly.
 *
 * VidMm can publish the canonical first PFN before the corresponding
 * MAP_APERTURE_SEGMENT. CanonicalPhysicalAddress is therefore the earliest
 * identity. MAP binds only a durable aperture-page/PFN-snapshot generation;
 * callback-scoped CPU aliases and MDLs are never retained. HardwareCpuAddress
 * owns one MmAllocateContiguousMemory allocation; no copied/split aperture
 * ledger entry ever owns that allocation.
 */
typedef struct _AGXW_PAGE_TABLE_SHADOW {
    SIZE_T BackingAperturePage;
    uint64_t BackingGeneration;
    /* Retained exact live identity for a later per-context SetRoot callback
     * after VidMm has already unmapped the aperture range. */
    SIZE_T LastBackingAperturePage;
    uint64_t LastBackingGeneration;
    uint64_t Generation;
    PVOID HardwareCpuAddress;
    PHYSICAL_ADDRESS HardwarePhysicalAddress;
    uint64_t CanonicalPhysicalAddress;
    HANDLE OwnerProcess;
    /* Rule B: the one process this twin is a root of (it equals
     * OwnerProcess): set when SetRootPageTable or FLUSH_TLB bound it as a
     * fresh empty root, or when a level-2 update published it as the
     * process's root; never changed after; gone only when the twin is
     * released at that process's DestroyProcess (no reclaim takes it). */
    HANDLE RootOwner;
    /* Rule A (revoke): what this twin's valid entries may name: one bit per
     * hash of each 16 KiB frame (AgxwFrameBloomBit), only ever added. The
     * build, UPDATE's commit and COPY record every valid entry they write, at
     * every level. The G17 device-VM mapper (G17Render.c AgxwG17rUatWrite)
     * also writes into twins, the first 32 MiB leaf twin included (the driver
     * range's 28 MiB head shares VidMm's leaf at 0x1000000000, Process.c),
     * and records nothing: what protects the summary's users from it is frame
     * disjointness, since its pages come from an allocator that never frees
     * (AgxwG17SessionAllocate, AgxwG17AllocateContiguous), which neither the
     * twin reserve nor the aperture can sit inside. LeafSummaryValid is set
     * when a twin is made or zeroed and nothing clears it; a twin with it
     * clear (never set) is scanned whole. M4 scans non-leaf twins whole as a
     * belt against a store nobody recorded. */
    uint64_t LeafFrameBloom;
    PVOID TwinRecord;
    BOOLEAN InUse;
    BOOLEAN BackingBound;
    BOOLEAN Prepared;
    BOOLEAN LeafSummaryValid;
    /* Part 4 (COPY_PAGE_TABLE_ENTRIES): the table's level and the unit of
     * its entry indices, as VidMm's UPDATEs of it gave them (Unit 0 unknown,
     * 1 a leaf of 4 KiB entries, 2 a leaf of 64 KiB entries, 3 a directory,
     * 0xff mixed). A COPY between two twins needs both known and equal. */
    UCHAR TableLevel;
    UCHAR TableUnit;
    /* Consecutive partial CPU InitialUpdates on this resident client leaf. */
    UCHAR LeafInitialUnit;
    /* Part 6 (C70, C71): the entries a COPY wrote, which VidMm's own page
     * never received (one bit per entry of the 16 KiB table, 2,048), their
     * count, and for a leaf the VA it covered when they were written (from
     * the hierarchy; UINT64_MAX when written under different VAs). When
     * VidMm moves the table, the new twin built from VidMm's page gets every
     * marked entry invalid. An UPDATE of an entry clears its mark. Reset when
     * the twin is made, cleared when it is released. */
    ULONG CopyMarkCount;
    uint64_t CopyMarkBaseVa;
    uint64_t CopyMarks[32];
    /* 0.1.966.12: one bit per entry (2,048 entries of a 16 KiB leaf twin)
     * marking valid direct (non-shadowed) leaf PTEs belonging to CPU-cached
     * (AGXW_DIRECT_CACHE_WRITEBACK) allocations so AgxwPrimaryWritesAcquireLocked
     * can batch-clean them with EL1 DC CVAC in O(1) without hash tables. */
    struct agxw_direct_wb_marks DirectWb;
    /* Boot 2 (item 1, a16; the independent review's C2): for a leaf table,
     * the GPU VA it covers, as VidMm's level-0 UPDATEs of it name it
     * (FirstPteVirtualAddress less StartIndex). LeafBaseState: 0 unknown, 1
     * LeafBaseVa known, 2 mixed (two UPDATEs disagreed, or no base). Set
     * when the twin is built or written; reset when it changes hands. The
     * most recent twin of a process at a base is the authority a twin
     * rebuilt for that base is checked against. */
    uint64_t LeafBaseVa;
    UCHAR LeafBaseState;
    /* Boot 2 (C2 round 3, rule A): TableLevel is this twin's recorded level
     * although TableUnit is still 0. Set by the door that created, claimed,
     * zeroed or re-purposed it for a known level (a segment-0 parent naming
     * a child it made, a table's own UPDATE); TableUnit stays 0 until the
     * table's own UPDATE, so COPY's geometry check is unchanged. A twin's
     * recorded level is TableLevel when TableUnit or this is set
     * (AgxwTwinLevelLocked). */
    BOOLEAN LevelRecorded;
} AGXW_PAGE_TABLE_SHADOW, *PAGXW_PAGE_TABLE_SHADOW;

/* Per-DMA-buffer paging-packet tracking (DeviceLock).
 *
 * dxgmms2 runs two kinds of CPU-virtual paging buffer against this driver,
 * MEASURED on hardware in 0.1.161/0.1.162:
 *
 *  - the adapter-global paging queue presents byte-free/aligned packets whose
 *    operations VidMm completes immediately on the CPU when no DMA bytes are
 *    consumed (this immediate path is what CreateSynchronizationObject's
 *    fence-storage residency and the memory probe depend on); and
 *  - the dedicated UpdateGpuVirtualAddress paging companion reuses ONE
 *    persistent buffer whose packet-start cursor never re-aligns (it is
 *    presented at base+8 for every packet after the first), and whose
 *    monitored-fence signal is attached to the SUBMITTED scheduler packet --
 *    a byte-free packet there is never submitted and strands the fence.
 *
 * Each tracked buffer is identified by its stable end pointer
 * (pDmaBuffer + DmaSize).  Only buffers that have emitted a token are
 * tracked; on them the recorded packet-start rewind point and the expected
 * in-packet continuation cursor distinguish "first operation of a new packet"
 * (token required) from "further operation of the current packet" (byte-free,
 * preserving VidMm's immediate completion). */
#define AGXW_PAGING_BUFFER_TRACK_CAPACITY 32u

/* Live SystemContext registry capacity.  One adapter-global paging context
 * plus one UpdateGpuVirtualAddress companion per rendering device; 64 covers
 * many concurrent GPU clients with margin. */
#define AGXW_PAGING_CTX_REG_CAP 64u

typedef struct _AGXW_PAGING_BUFFER_TRACK {
    ULONG_PTR BufferEnd;    /* pDmaBuffer + DmaSize: stable buffer identity */
    ULONG_PTR Continuation; /* expected cursor of the next in-packet op */
    ULONG_PTR PacketStart;  /* observed persistent packet-start rewind point */
    ULONG LastSeen;         /* rolling clock for least-recently-seen reuse */
    BOOLEAN InUse;
} AGXW_PAGING_BUFFER_TRACK, *PAGXW_PAGING_BUFFER_TRACK;

typedef struct _AGXW_DISPLAY_ALLOCATION_VIEW {
    HANDLE Allocation;
    uint64_t Size;
    UINT Width;
    UINT Height;
    D3DDDIFORMAT Format;
    /* Occupies the structure's former alignment tail, preserving every
     * crash-snapshot offset for the eight embedded flip slots. */
    ULONG ShadowPageCount;
} AGXW_DISPLAY_ALLOCATION_VIEW, *PAGXW_DISPLAY_ALLOCATION_VIEW;

#define AGXW_DISPLAY_FLIP_SLOT_COUNT 8u
#define AGXW_DISPLAY_COMPLETION_SLOT_COUNT 8u
#define AGXW_DISPLAY_SCANOUT_SURFACE_COUNT 8u
#define AGXW_DISPLAY_FLIP_READY 1
#define AGXW_DISPLAY_FLIP_DEFERRED_OCCLUDED 2

_Static_assert(
    AGXW_DISPLAY_FLIP_SLOT_COUNT == AGXW_DISPLAY_DIAG_FLIP_SLOT_COUNT,
    "display flip diagnostics slot count drift");

enum agxw_display_scanout_mode {
    AGXW_DISPLAY_SCANOUT_OFFLINE = 0,
    /* No scanout path: DCP takeover is not active, or exact v3 retirement
     * could not be negotiated.  Nothing reaches the panel in this state.
     *
     * This was AGXW_DISPLAY_SCANOUT_UNAVAILABLE, which published frames by
     * copying the whole primary into the inherited framebuffer.  That copy is
     * gone (it wrote into a buffer DCP scans at 60 Hz, so it tore by
     * construction, and it cost 23.7 MB per present).  The state remains
     * because the two negotiation failures above are real and must be
     * distinguishable from OFFLINE -- but it is now honestly named: selecting
     * it means the display is unavailable, not that a slower path took over. */
    AGXW_DISPLAY_SCANOUT_UNAVAILABLE = 1,
    AGXW_DISPLAY_SCANOUT_DIRECT_V3 = 2,
    AGXW_DISPLAY_SCANOUT_POISONED = 3,
};

typedef struct _AGXW_DISPLAY_FLIP_SLOT {
    volatile LONG Busy;
    volatile LONG Ready;
    AGXW_DISPLAY_ALLOCATION_VIEW View;
    PHYSICAL_ADDRESS PrimaryAddress;
    ULONG64 Generation;
} AGXW_DISPLAY_FLIP_SLOT, *PAGXW_DISPLAY_FLIP_SLOT;

enum agxw_display_mpo_kind {
    AGXW_DISPLAY_MPO_NONE = 0,
    AGXW_DISPLAY_MPO_BASE = 1,
    AGXW_DISPLAY_MPO3 = 2,
};

/* Kept outside AGXW_DISPLAY_FLIP_SLOT so adding the WDDM MPO retirement
 * contract does not move the long-standing crash-snapshot fields that follow
 * the embedded flip-slot array.  Ready is the publication barrier for the
 * corresponding entry: the producer fills this sidecar before setting Ready,
 * and the flip worker snapshots it before releasing the slot. */
typedef struct _AGXW_DISPLAY_MPO_STATE {
    ULONG Kind;
    BOOLEAN Enabled;
    UCHAR ColorSpaceTag; /* 0=sRGB/P3, 1=PQ/BT2020, 2=Linear/BT709, 3=sRGB/BT2020 */
    UCHAR Reserved[2];
    ULONG64 PresentId;
    DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES BaseAttributes;
} AGXW_DISPLAY_MPO_STATE, *PAGXW_DISPLAY_MPO_STATE;

typedef struct _AGXW_DISPLAY_COMPLETION_SLOT {
    volatile LONG Busy;
    volatile LONG Ready;
    struct apple_display_present_completion Completion;
    ULONG64 Sequence;
} AGXW_DISPLAY_COMPLETION_SLOT, *PAGXW_DISPLAY_COMPLETION_SLOT;

typedef struct _AGXW_DISPLAY_SCANOUT_SURFACE {
    BOOLEAN InUse;
    BOOLEAN CleanupOnly;
    /* This surface is not scanned out from the application's pages.  Its
     * primary was not natively 16KiB-contiguous, so driver-owned backing was
     * substituted and the primary copied into it at map time.  The copy is
     * therefore stale the moment the application draws again, and a cache hit
     * re-presents without remapping -- so the copy has to be redone per
     * present.  Sits in the existing padding before Allocation: no ABI growth. */
    BOOLEAN FallbackBacked;
    HANDLE Allocation;
    PHYSICAL_ADDRESS PrimaryAddress;
    uint64_t Size;
    UINT Width;
    UINT Height;
    UINT Stride;
    D3DDDIFORMAT Format;
    APPLE_DISPLAY_SCANOUT_HANDLE Handle;
    uint64_t Dva;
    PAGXW_DISPLAY_PHYSICAL_REFERENCE PhysicalReferences;
    uint64_t *PhysicalPages;
    SIZE_T PhysicalReferenceCapacity;
    SIZE_T PhysicalReferenceCount;
    ULONG64 LastUseGeneration;
} AGXW_DISPLAY_SCANOUT_SURFACE, *PAGXW_DISPLAY_SCANOUT_SURFACE;

typedef struct _AGXW_DISPLAY_SURFACE_COLOR_CACHE {
    APPLE_DISPLAY_SCANOUT_HANDLE Handle;
    uint32_t EdrHeadroomX1000;
    uint8_t Colorspace;
    uint8_t XferFunc;
    uint8_t Valid;
    uint8_t Pad;
} AGXW_DISPLAY_SURFACE_COLOR_CACHE, *PAGXW_DISPLAY_SURFACE_COLOR_CACHE;

typedef struct _AGXW_DISPLAY_PENDING_PRESENT {
    volatile LONG InUse;
    uint32_t SwapId;
    PAGXW_DISPLAY_SCANOUT_SURFACE Surface;
    PHYSICAL_ADDRESS PrimaryAddress;
    ULONG64 Generation;
} AGXW_DISPLAY_PENDING_PRESENT, *PAGXW_DISPLAY_PENDING_PRESENT;

/* One pending scanout-content donor for one process (AGXW_ALLOC_SCANOUT_DONOR
 * / AGXW_ALLOC_ADOPT_EXISTING; see agxw_contract.h).  Allocation is the
 * driver allocation object, stored opaquely because AGXW_ALLOCATION is
 * private to AppleAgxWddmMemory.c; DonorGeneration is the allocation's
 * create-generation stamp, revalidated at adoption so a freed-and-reused
 * allocation address can never be adopted.  Mutated only under DeviceLock.
 *
 * The process identity is PsGetCurrentProcessId(), NOT PsGetCurrentProcess():
 * the latter is a wdm.h macro for IoGetCurrentProcess, an import this kernel
 * does not export -- one such import makes the whole driver image fail to
 * load (measured: 0xC000026C, exactly like KeQuerySystemTimePrecise). */
typedef struct _AGXW_ADOPT_DONOR_LATCH {
    HANDLE ProcessId;      /* PsGetCurrentProcessId() at donor create */
    PVOID Allocation;      /* AGXW_ALLOCATION*, opaque here */
    ULONG64 DonorGeneration;
    uint64_t Size;         /* donor plan.allocation_size */
} AGXW_ADOPT_DONOR_LATCH, *PAGXW_ADOPT_DONOR_LATCH;

/* DWM plus one transient compositor is the realistic population; a fifth
 * process wanting adoption evicts the oldest latch and is counted. */
#define AGXW_ADOPT_LATCH_SLOTS 4u

/* Native 16 KiB pages sampled from the latched scanout page vector.  64 pages
 * spread across a 1,452-page 3024x1964 surface is one page every ~23 --
 * abundant for the "is the panel source still all zero" verdict while keeping
 * the diagnostics query bounded. */
#define AGXW_DIAG_SCANOUT_SAMPLE_MAX 64u
/* Native pages mapped per seed iteration. 64 pages is 1 MiB per window, so a
 * full 1450-page primary is 23 map/copy/unmap rounds: few enough that the
 * mapping cost is noise against the copy, small enough that the two MDLs stay
 * well inside the signed CSHORT MDL.Size ceiling. */
#define AGXW_DISPLAY_SEED_WINDOW_PAGES ((SIZE_T)64)

/* Per-submission scratch pool tags. Shared rather than private to Submit.c
 * because the preallocated set is provisioned and released alongside the other
 * adapter-lifetime windows in AppleAgxWddmMemory.c. */
#define AGXW_SUBMIT_CMDBUF_TAG 'BSGA'
#define AGXW_SUBMIT_PREFLIGHT_TAG 'PSGA'
#define AGXW_SUBMIT_MEMORY_TAG 'MSGA'
#define AGXW_SUBMIT_TRANSACTION_TAG 'TSGA'
#define AGXW_SUBMIT_PUBLICATION_TAG 'LSGA'
#define AGXW_SUBMIT_RESOLUTION_TAG 'RSGA'
#define AGXW_SUBMIT_OWNER_TAG 'OSGA'

#define AGXW_DISPLAY_ALLOCATION_TRACE_MAGIC 0x54414441u /* 'ADAT', LE */
#define AGXW_DISPLAY_ALLOCATION_TRACE_VERSION 1u
#define AGXW_DISPLAY_ALLOCATION_TRACE_VALUE_NAME \
    L"AgxwDisplayAllocationTrace"

/* Cumulative display-topology allocation evidence. AgxwAdmissionTrace keeps
 * the last global admission callback and can be overwritten by DWM context
 * creation; this record retains every relevant call family independently. */
struct agxw_display_allocation_trace {
    UINT32 Magic;
    UINT32 Version;
    UINT32 StructSize;

    volatile LONG StandardCalls;
    volatile LONG StandardStatus;
    volatile LONG StandardType;
    volatile LONG StandardPointerMask;
    volatile LONG StandardSuppliedSizes;
    volatile LONG StandardReturnedSizes;

    volatile LONG CreateCalls;
    volatile LONG CreateStatus;
    volatile LONG CreateFlags;
    volatile LONG CreateCount;
    volatile LONG CreatePrivateSizes;
    volatile LONG CreateOutputSize;

    volatile LONG OpenCalls;
    volatile LONG OpenStatus;
    volatile LONG OpenFlags;
    volatile LONG OpenCount;
    volatile LONG OpenSubresource;
    volatile LONG OpenRuntimeHandle;

    volatile LONG DescribeCalls;
    volatile LONG DescribeStatus;
    volatile LONG DescribeWidth;
    volatile LONG DescribeHeight;
    volatile LONG DescribeFormat;
};

_Static_assert(sizeof(struct agxw_display_allocation_trace) == 104u,
               "display-allocation telemetry ABI drift");

#define AGXW_ATOMIC_ALLOCATION_TRACE_MAGIC 0x52544141u /* 'AATR', LE */
#define AGXW_ATOMIC_ALLOCATION_TRACE_VERSION 1u
#define AGXW_ATOMIC_ALLOCATION_TRACE_VALUE_NAME \
    L"AgxwAtomicAllocationTrace"
#define AGXW_ATOMIC_ALLOCATION_TRACE_ENTRY 1u
#define AGXW_ATOMIC_ALLOCATION_TRACE_RETRY 2u
#define AGXW_ATOMIC_ALLOCATION_TRACE_EXIT 3u

/* Small PASSIVE-level breadcrumb for the two-allocation scanout transaction.
 * It is deliberately independent of the large paging-diagnostics ABI: this
 * record remains readable when a full diagnostics query or user-mode log file
 * cannot complete.  ENTRY proves dxgkrnl reached the KMD; EXIT names the exact
 * KMD stage/status and which output handles were populated. */
struct agxw_atomic_allocation_trace {
    UINT32 Magic;
    UINT32 Version;
    UINT32 StructSize;
    UINT32 Phase;
    UINT32 RequestFlags;
    UINT32 NumAllocations;
    UINT32 ResourcePrivateSize;
    UINT32 AllocationPrivateSizes;
    INT32 Status;
    UINT32 FailureStage;
    UINT32 CacheClass;
    UINT32 OutputHandleMask;
    UINT32 ResourceOutputPresent;
    UINT32 Sequence;
    uint64_t RequestedSize;
    uint64_t OutputSize0;
    uint64_t OutputSize1;
};

_Static_assert(sizeof(struct agxw_atomic_allocation_trace) == 80u,
               "atomic-allocation telemetry ABI drift");

#define AGXW_SET_ADDRESS_TRACE_MAGIC 0x54415341u /* 'ASAT', LE */
#define AGXW_SET_ADDRESS_TRACE_VERSION 1u
#define AGXW_SET_ADDRESS_TRACE_VALUE_NAME L"AgxwSetAddressTrace"

/* Append-only SetVidPnSourceAddress handoff evidence.  Keeping this separate
 * from DisplayAllocationTrace preserves every frozen crash-forensics offset
 * in AGXW_ADAPTER. */
struct agxw_set_address_trace {
    UINT32 Magic;
    UINT32 Version;
    UINT32 StructSize;
    volatile LONG SetAddressCalls;
    volatile LONG SetAddressStatus;
    volatile LONG SetAddressRejectReason;
    volatile LONG SetAddressIrql;
    volatile LONG SetAddressSourceId;
    volatile LONG SetAddressAllocationNull;
    volatile LONG SetAddressAllocationLow;
    volatile LONG SetAddressAllocationHigh;
    volatile LONG SetAddressPrimarySegment;
    volatile LONG SetAddressPrimaryAddressLow;
    volatile LONG SetAddressPrimaryAddressHigh;
    volatile LONG SetAddressContextCount;
    volatile LONG SetAddressFlags;
    volatile LONG SetAddressPrivateSize;
    volatile LONG SetAddressPrivateNull;
    volatile LONG SetAddressDisplayStarted;
    volatile LONG SetAddressQueueDpcPresent;
    volatile LONG SetAddressPublicationEntered;
    volatile LONG SetAddressPoisoned;
    volatile LONG SetAddressAllocationReferenced;
};

_Static_assert(sizeof(struct agxw_set_address_trace) == 92u,
               "SetAddress telemetry ABI drift");

/* 178-flips: SetVidPnSourceAddress (and the MPO revisions and plane-off)
 * never fails for a state the driver made itself; such a flip is dropped
 * (Display.c, AgxwDisplayFlipDrop). Every drop is counted here under its case,
 * with the last poisoned drop's detail; its owed completion's way to dxgkrnl
 * (queued, reported by a vsync notification, or removed because dxgkrnl had
 * no vsync type enabled that carries it, or cleared at the stop); and the
 * vsync enables DxgkDdiControlInterrupt refused while poisoned, with whether
 * a completion was owed then. Written whole as REG_BINARY
 * AGXW_FLIP_DROP_RECORD_VALUE_NAME in the driver key at PASSIVE only: at the
 * end of every stop (AgxwQuiesceDisplayFlip) and at RemoveDevice
 * (AgxwFinalizeDisplayFlip), each followed by ZwFlushKey; also after a drop at
 * PASSIVE and at the 1st, 2nd, 4th, ... reported completion. Counts, reasons
 * and statuses only (K1). Little-endian 32-bit words in this order. */
#define AGXW_FLIP_DROP_RECORD_MAGIC 0x31445046u /* 'FPD1', LE */
#define AGXW_FLIP_DROP_RECORD_VERSION 1u
#define AGXW_FLIP_DROP_RECORD_VALUE_NAME L"AgxwFlipDropsV1"
struct agxw_flip_drop_record {
    UINT32 Magic;
    UINT32 Version;
    UINT32 StructSize;
    volatile LONG Writes;               /* registry writes, this one included */
    volatile LONG DisplayStopped;       /* DisplayStarted clear: after the stop */
    volatile LONG PublicationClosed;    /* the quiesce (or a D0 transition) closed publication */
    volatile LONG Poisoned;             /* DisplayFlipPoisoned set */
    volatile LONG NoSlot;               /* every flip slot busy */
    volatile LONG NullAllocation;       /* hAllocation NULL (legacy DDI) */
    volatile LONG LastPoisonReason;     /* DisplayFlipPoisonReason at the last poisoned drop */
    volatile LONG LastPoisonFlipStatus; /* DisplayFlipLastStatus at the last poisoned drop */
    volatile LONG LastReason;           /* the last drop's agxw_set_address_reject_reason */
    volatile LONG Queued;               /* owed completions queued for the vsync */
    volatile LONG Overflow;             /* owed completions not queued: the queue was full */
    volatile LONG Reported;             /* carried by a vsync notification dxgkrnl received */
    volatile LONG Unlistened;           /* removed: dxgkrnl had no vsync type enabled that carries it */
    volatile LONG PlaneOff;             /* drops that were MPO plane-offs (counted above too) */
    volatile LONG ClearedAtStop;        /* owed completions cleared at the stop or RemoveDevice */
    volatile LONG VsyncEnableRefusedPoisoned; /* DxgkDdiControlInterrupt enables refused while poisoned */
    volatile LONG VsyncEnableRefusedOwed;     /* ... of them, with a completion owed at that moment */
};

_Static_assert(sizeof(struct agxw_flip_drop_record) == 80u,
               "AgxwFlipDropsV1 layout drift");

/* One owed completion of a dropped flip (Display.c): Ready once the DDI has
 * filled it; Flags AGXW_FLIP_DROP_ENTRY_*; Position, the generation of the
 * newest flip accepted when it was dropped (flips at or below it are older,
 * flips above it newer); the cookie; the MPO3 PresentId (0: none). */
#define AGXW_FLIP_DROP_QUEUE_COUNT 8u
#define AGXW_FLIP_DROP_ENTRY_COOKIE 0x1u
#define AGXW_FLIP_DROP_ENTRY_PLANE_OFF 0x2u
#define AGXW_FLIP_DROP_ENTRY_BASE 0x4u
#define AGXW_FLIP_DROP_ENTRY_MPO3 0x8u
typedef struct _AGXW_FLIP_DROP_ENTRY {
    volatile LONG Ready;
    ULONG Flags;
    LONG64 Position;
    LONG64 Cookie;
    ULONG64 PresentId;
} AGXW_FLIP_DROP_ENTRY, *PAGXW_FLIP_DROP_ENTRY;

_Static_assert(sizeof(AGXW_FLIP_DROP_ENTRY) == 32u,
               "flip drop entry layout drift");

/*
 * Adapter context. One per physical adapter, allocated by DxgkDdiAddDevice and
 * handed back to dxgkrnl as the opaque MiniportDeviceContext.
 */
/* Which gate refused a FLIP present (AGXW_ADAPTER::FlipPresentLastRejectReason). */
#define AGXW_FLIP_REJECT_NONE            0u
#define AGXW_FLIP_REJECT_CONTEXT_KIND    1u  /* system/internal ctx, or no alloc list */

/* Entries dxgkrnl needs to hand a Present its source and destination.
 *
 * DXGKARG_PRESENT has NO size field of its own: pAllocationInfo is a union
 * member over the CONTEXT's allocation list, and DXGK_PRESENT_SOURCE_INDEX /
 * DXGK_PRESENT_DESTINATION_INDEX are 1 and 2 (d3dkmddi.h). Three is the hard
 * floor for a blt present; an MPO present wants one entry per plane. Sized
 * like the GDI context so both present-capable context classes agree.
 * Leaving this 0 is why DxgkDdiPresent was never entered on any UMD context. */
#define AGXW_PRESENT_ALLOCATION_LIST_SIZE DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT
#define AGXW_FLIP_REJECT_NOT_FLIP        2u  /* neither Flip nor RedirectedFlip */
#define AGXW_FLIP_REJECT_FLAGS           3u  /* flags outside the accepted mask */
#define AGXW_FLIP_REJECT_NO_SOURCE       4u  /* source hDeviceSpecificAllocation NULL */
#define AGXW_FLIP_REJECT_CONTEXT_STATE   5u  /* ctx/device identity or generation */
#define AGXW_FLIP_REJECT_ADAPTER_STATE   6u  /* stopping/started/hw/firmware/poison */
#define AGXW_FLIP_REJECT_CONTEXT_TABLE   7u  /* lookup, vm_id or private_flags */
#define AGXW_FLIP_REJECT_PAGING_PLAN     8u  /* GetAllocationPagingPlan failed */
#define AGXW_FLIP_REJECT_NOT_SHAREABLE   9u  /* plan.shareable == 0 */
#define AGXW_FLIP_REJECT_NOT_LIFTED      10u /* J813 unified owner without AgxwFirstDrawLift */

/* Submit-latency stamp ring. Power of two so the index is a mask, and large
 * enough that a fence cannot wrap within one submit's flight time at any rate
 * this driver has ever sustained (measured peak ~45 submits/s). */
#define AGXW_SUBMIT_LATENCY_SLOTS 256u

/* 178-fence (integration/j813-paging-model/FAILURE-MODES-178-fence.md): a
 * refused DxgkDdiSubmitCommandVirtual's fence counts as completed in order.
 * One slot per refused fence still waiting for an earlier fence: each is a
 * different device, since the OS fails every later call on a device in
 * error. SubmitNewestFence's valid bit. The DDI journal's statuses under
 * AGXW_G17_REASON_FENCE_REFUSED (outside enum agxw_g17_fence_refusal's 1-4):
 * on SUBMIT, a refusal, where = refusals so far, detail = predecessor << 32 |
 * fence (QUEUED: it waits in a slot; REPEATED: refused again, or already at
 * or below LastCompletedFence; OVERFLOW: no free slot, a newer terminal
 * covers it); on NOTIFY, COMPLETED, where = refused fences a newer terminal
 * covered, detail = refused fences counted completed << 32 | the newest of
 * them; on NOTIFY, SILENCED, a terminal for a refused fence still waiting
 * was not sent (F25), detail = silenced so far << 32 | fence. The first
 * AGXW_REFUSED_FENCE_JOURNAL_FIRST of each kind are journalled, then powers
 * of two. */
#define AGXW_REFUSED_FENCE_SLOTS 32u
#define AGXW_SUBMIT_FENCE_VALID ((LONG64)1 << 32)
#define AGXW_REFUSED_FENCE_JOURNAL_QUEUED 0x10
#define AGXW_REFUSED_FENCE_JOURNAL_COMPLETED 0x11
#define AGXW_REFUSED_FENCE_JOURNAL_REPEATED 0x12
#define AGXW_REFUSED_FENCE_JOURNAL_OVERFLOW 0x13
#define AGXW_REFUSED_FENCE_JOURNAL_SILENCED 0x14
/* Boot 2, F1 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md R8):
 * a fence that entered older than the newest that entered before it, on
 * SUBMIT: refused (the virtual DDI) or only counted (the legacy one); where =
 * such entries so far, detail = the newest << 32 | fence. */
#define AGXW_REFUSED_FENCE_JOURNAL_OUT_OF_ORDER 0x15
#define AGXW_REFUSED_FENCE_JOURNAL_FIRST 16u

/* Auxiliary WDDM engine node state (Nodes 1..AGXW_NODE_COUNT-1: Video Decode,
 * Video Encode, Copy, Video Processing). Protected by per-node non-paged
 * KSPIN_LOCK; zero paged pool at DISPATCH. */
#define AGXW_VIDEO_NODE_COUNT          (AGXW_NODE_COUNT - 1u)
#define AGXW_VIDEO_NODE_RING_CAPACITY  32u
#define AGXW_VIDEO_NODE_MIN_TIMEOUT_MS 50u
#define AGXW_VIDEO_NODE_MAX_TIMEOUT_MS 1500u

static __forceinline BOOLEAN AgxwNodeIsAuxiliary(UINT NodeOrdinal)
{
    return NodeOrdinal >= 1u && NodeOrdinal < AGXW_NODE_COUNT;
}

typedef struct _AGXW_VIDEO_NODE_SLOT {
    BOOLEAN Active;
    BOOLEAN Done;
    UCHAR Reserved[2];
    ULONG SubmissionFenceId;
    PVOID OwnerContext;
    UINT64 Tag;
    LONGLONG DeadlineQpc;
} AGXW_VIDEO_NODE_SLOT, *PAGXW_VIDEO_NODE_SLOT;

typedef struct _AGXW_VIDEO_NODE_STATE {
    KSPIN_LOCK Lock;
    AGXW_VIDEO_NODE_SLOT Ring[AGXW_VIDEO_NODE_RING_CAPACITY];
    ULONG Head;
    ULONG Count;
    ULONG LastSubmittedFence;
    ULONG PendingCompletedFence;
    volatile LONG LastCompletedFence;
    ULONG PreemptFenceId;
    ULONG LastPreemptedFence;
    ULONG NodeOrdinal;
    BOOLEAN HasPendingComplete;
    BOOLEAN HasCompletedFence;
    BOOLEAN PreemptPending;
    BOOLEAN HasPreemptedFence;
    BOOLEAN Initialized;
    BOOLEAN Active;
    UCHAR Reserved[2];
    volatile LONG NotifyWorkState;
    ULONG ReservedPad;
    KTIMER WatchdogTimer;
    KDPC WatchdogDpc;
    WORK_QUEUE_ITEM NotifyWorkItem;
    struct _AGXW_ADAPTER *Adapter;
    LONGLONG QpcFrequency;
} AGXW_VIDEO_NODE_STATE, *PAGXW_VIDEO_NODE_STATE;

typedef struct _AGXW_ADAPTER {
    /* --- dxgkrnl linkage --- */
    DEVICE_OBJECT *PhysicalDeviceObject;
    DXGKRNL_INTERFACE DxgkInterface;
    /* Bytes actually copied from dxgkrnl's DXGKRNL_INTERFACE. It may be
     * SMALLER than sizeof(DXGKRNL_INTERFACE) -- dxgkrnl need not hand back the
     * version we compiled against. Any callback past this offset is absent and
     * must not be called. See AgxwStartDevice. */
    ULONG DxgkInterfaceSize;
    DXGK_START_INFO DxgkStartInfo;

    /* --- lifecycle --- */
    enum agxw_start_mode StartMode;
    struct agxw_start_policy StartPolicy;
    struct agxw_probe_result Probe;
    struct agxw_display_allocation_trace DisplayAllocationTrace;
    BOOLEAN Started;
    BOOLEAN Stopping;
    /* PnP StopDevice cannot require dxgkrnl to destroy its system devices,
     * VMs and contexts before the stop callback returns.  A retained stop
     * proves ASC DMA is off while leaving those logical objects reachable;
     * the next StartDevice finishes the old hardware transaction only after
     * dxgkrnl has released the device/VM layer, then performs a fresh boot. */
    BOOLEAN PnpRetainedStop;
    BOOLEAN HardwarePrepared;
    BOOLEAN FirmwareBooted;
    /* The panel/DCP/VidPN implementation is the same AppleDisplay state
     * machine used by the former standalone KMDOD, embedded here so dxgkrnl
     * sees one full display+render adapter rather than two competing FDOs. */
    APPLE_DISPLAY_DEVICE Display;
    BOOLEAN DisplayInitialized;
    BOOLEAN DisplayStarted;
    /* SetVidPnSourceAddress may run at DIRQL. Immutable preallocated slots
     * form a ticket-ordered bounded FIFO without a spin lock whose PASSIVE
     * owner could be interrupted on the same CPU. The high bit closes
     * publication; low bits count producers quiesce must drain. */
    volatile LONG DisplayFlipPublicationGate;
    AGXW_DISPLAY_FLIP_SLOT DisplayFlipSlots[
        AGXW_DISPLAY_FLIP_SLOT_COUNT];
    AGXW_DISPLAY_COMPLETION_SLOT DisplayCompletionSlots[
        AGXW_DISPLAY_COMPLETION_SLOT_COUNT];
    AGXW_DISPLAY_SCANOUT_SURFACE DisplayScanoutSurfaces[
        AGXW_DISPLAY_SCANOUT_SURFACE_COUNT];
    AGXW_DISPLAY_PENDING_PRESENT DisplayPendingPresent;
    APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3 DisplayScanoutInterface;
    struct apple_display_scanout_caps_v3 DisplayScanoutCaps;
    volatile LONG DisplayScanoutMode;
    volatile LONG DisplayScanoutInterfaceReferenced;
    volatile LONG DisplayScanoutCallbackRegistered;
    volatile LONG DisplayCompletionOverflow;
    volatile LONG DisplayScanoutMapCount;
    volatile LONG DisplayScanoutPresentAttemptCount;
    volatile LONG DisplayScanoutPresentSubmittedCount;
    volatile LONG DisplayScanoutPresentUncertainCount;
    volatile LONG DisplayScanoutCompletionCount;
    volatile LONG DisplayScanoutCompletionCompletedCount;
    volatile LONG DisplayScanoutCompletionAbandonedCount;
    volatile LONG DisplayScanoutRetirementCount;
    volatile LONG64 DisplayCompletionEnqueueSequence;
    volatile LONG64 DisplayCompletionDequeueSequence;
    WORK_QUEUE_ITEM DisplayFlipWorkItem;
    /* A full WDDM adapter must publish a steady CRTC cadence even when no new
     * flip is armed.  The high-resolution executive timer uses the exact
     * 100-ns period derived from AppleDisplay's active WDDM signal, then enters
     * dxgkrnl's interrupt-synchronization boundary before reporting the address
     * actually displayed. */
    PEX_TIMER DisplayVsyncTimer;
    EX_RUNDOWN_REF DisplayVsyncRundown;
    volatile LONG DisplayVsyncRundownCompleted;
    volatile LONG DisplayVsyncEnabled;
    volatile LONG DisplayVsyncPeriod100ns;
    volatile LONG DisplayVsyncRefreshMilliHz;
    volatile LONG64 DisplayVsyncCallbackCount;
    volatile LONG64 DisplayVsyncNotifyCount;
    volatile LONG64 DisplayFlipDisplayedAddress;
    volatile LONG DisplayFlipWorkQueued;
    volatile LONG DisplayFlipPoisoned;
    volatile LONG64 DisplayFlipGeneration;
    volatile LONG64 DisplayFlipDequeuedGeneration;
    volatile LONG64 DisplayFlipCompletedGeneration;
    volatile LONG DisplayFlipLastStatus;
    /* Set only after the TDR fail-stop independently reads CPU_CONTROL.START
     * clear. AppleAscCore deliberately treats CPU_STATUS as diagnostic-only;
     * later no-ACK teardown must use this control-register proof instead of
     * inferring quiescence from lifecycle bits. */
    volatile LONG TdrDmaQuiesced;
    /* Mutually exclusive no-DMA proofs used by TDR cleanup.  FirmwareHalted
     * is set only around the exact fresh fw_status.halted observation and is
     * cleared before/with resume publication.  InPlaceRecoveryReady means the
     * complete ordered halted=0/resume=1 handshake was published while all
     * producers and queues remained poisoned; RestartFromTimeout is the sole
     * owner allowed to reopen that epoch. */
    volatile LONG TdrFirmwareHalted;
    volatile LONG TdrInPlaceRecoveryPrepared;
    volatile LONG TdrInPlaceRecoveryReady;
    volatile LONG TdrInPlaceRecoveryReadyObserved;
    volatile LONG TdrInPlaceRecoveryAttempts;
    volatile LONG TdrInPlaceRecoverySuccesses;
    volatile LONG TdrInPlaceRecoveryStage;
    volatile LONG TdrInPlaceRecoveryLastStatus;
    volatile LONG TdrInPlaceRecoveryBoundaryStatus;
    volatile LONG TdrInPlaceRecoveryHaltCountEntryLow;
    volatile LONG TdrInPlaceRecoveryHaltCountEntryHigh;
    volatile LONG TdrInPlaceRecoveryHaltCountExitLow;
    volatile LONG TdrInPlaceRecoveryHaltCountExitHigh;
    volatile LONG TdrInPlaceRecoveryHaltedAtEntry;
    volatile LONG TdrInPlaceRecoveryPollCount;
    volatile LONG TdrInPlaceRecoveryAbandonStatus;
    volatile LONG TdrInPlaceRecoveryEventDiscardStatus;
    volatile LONG TdrInPlaceRecoveryQueuePrepareStatus;
    volatile LONG TdrRecoveryFallbackAttempts;
    volatile LONG TdrRecoveryFallbackSuccesses;
    volatile LONG TdrRecoveryFallbackStatus;
    volatile LONG TdrRecoveryRestartStatus;
    struct agxw_hardware_state HardwareState;
    struct agxw_hardware_ops HardwareOps;

    /* Translated `_CRS` and owned aperture mappings. The first four
     * HardwareOps stages populate these in order and clear them in reverse. */
    DXGK_DEVICE_INFO DeviceInfo;
    struct agxw_resource_inventory ResourceInventory;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR InterruptResource;
    PVOID ApertureBases[NTASI_AGX_RESOURCE_COUNT];
    SIZE_T ApertureLengths[NTASI_AGX_RESOURCE_COUNT];
    BOOLEAN ResourceContractValid;
    BOOLEAN CarveoutsValidated;
    BOOLEAN AperturesMapped;
    BOOLEAN InterruptResourceValid;
    BOOLEAN HandoffValidated;

    /* --- identity, published through KMTQAITYPE_UMDRIVERPRIVATE --- */
    struct agxw_adapter_identity Identity;
    /* The complete GET_PARAMS record is measured from the powered SGX ID
     * registers.  It is immutable after StartDevice publishes Started. */
    struct ntasi_kmd_uapi_params_global MeasuredParams;
    BOOLEAN MeasuredParamsValid;

    /*
     * --- seams into drivers/AppleAgxGpu ---
     *
     * These are phase-owned aliases to the existing portable cores' live state.
     * The typed storage follows below; aliases remain NULL until their acquire
     * transaction publishes the corresponding state and return to NULL only
     * after its release transaction proves quiescence.
     *
     * Every one of these is a core that is already written, already
     * OS-independent, and already host-tested in its own cores/<seam>/ tree:
     *
     *   ResourceContract  <- agx-resource-core        (_CRS role validation)
     *   Pmgr              <- apple-pmgr-core          (GPX/AFR/GFX power)
     *   RtkitTransport    <- agx-rtkit-transport-core (ASC mailbox)
     *   InitData          <- agx-initdata-core        (firmware handoff graph)
     *   Uat               <- agx-uat-core             (3-level 16 KiB page tables)
     *   HeapSet           <- agx-cmdstream-core       (kernel heaps)
     *   SyncStore         <- kmd-syncobj-core         (timeline fences)
     *   Recovery          <- agx-recovery-core        (fault/timeout halt-resume)
     *   StartGuard        <- agx-start-guard-core     (crash-once-then-refuse)
     *
     * The void* aliases are not alternate implementations. They are uniform
     * lifecycle sentinels used by the nine-stage HardwareOps transaction while
     * the real, typed core state is embedded below.
     */
    void *ResourceContract;
    void *Pmgr;
    void *RtkitTransport;
    void *InitData;
    void *Uat;
    void *HeapSet;
    void *SyncStore;
    void *Recovery;
    void *StartGuard;

    /* apple-pmgr-core owns the reversible GPX/AFR/GFX transaction. The trace
     * is retained across failure because a collapsed NTSTATUS cannot identify
     * which live PMGR predicate failed. */
    struct apple_pmgr_gpu_power GpuPower;
    struct apple_pmgr_gpu_trace GpuPowerTrace;
    BOOLEAN PowerDomainsAcquired;

    /* ASC ownership is separate from RTKit transport ownership. Context-0
     * waits for firmware's UAT magic, so the coprocessor must execute first;
     * teardown clears slot zero before it is stopped. */
    struct ntasi_asc_transport AscTransport;
    BOOLEAN AscCpuStarted;
    ULONG SgxPokeOriginal;
    BOOLEAN SgxPokeWritten;

    /* --- UAT firmware-shared mappings and user roots ---
     * The aperture stage supplies Ttbat/Handoff and their mapped extents. The
     * context-0 stage supplies KernelTtbr1Physical and configures UserUat.
     * VmBackend is already wired to this object, but returns DEVICE_NOT_READY
     * until those hardware-owned facts exist. */
    volatile struct ntasi_agx_uat_slot_ttbs *UatTtbat;
    SIZE_T UatTtbatLength;
    volatile struct ntasi_agx_uat_handoff *UatHandoff;
    SIZE_T UatHandoffLength;
    uint64_t KernelTtbr1Physical;
    struct agxw_context0_ops Context0Ops;
    struct agxw_context0_state Context0State;
    struct agxw_kernel_uat_ops KernelUatOps;
    struct agxw_kernel_uat_mapper KernelUatMapper;
    struct agxw_uat_backend UserUat;

    /* RTKit is initialized only after ASC and context-0 are live. Firmware
     * boot remains a later HardwareOps stage; initialization alone sends no
     * mailbox message and allocates no system buffer. */
    struct ntasi_agx_rtkit_transport RtkitTransportState;
    struct ntasi_agx_rtkit_dva_allocator RtkitDvaAllocator;
    BOOLEAN RtkitInitialized;

    /* Final firmware-stage ownership. Initdata and MMIO records are retained
     * on any failed quiesce/unmap so a later StopDevice can retry safely. */
    struct agxw_firmware_ops FirmwareOps;
    struct agxw_firmware_state FirmwareState;
    struct agxw_firmware_boot_trace FirmwareBootTrace;
    struct agxw_asc_boot_trace AscBootTrace;
    struct ntasi_agx_initdata_g14x_v13_5_plan InitdataPlan;
    struct ntasi_agx_initdata_g14x_v13_5_addresses InitdataAddresses;
    AGXW_INITDATA_ALLOCATION
        InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_COUNT];
    uint32_t InitdataAllocationCount;
    /* The firmware stage validates and freezes the source-generated DevCtrl
     * channel entry once. Queue teardown reuses this compact view instead of
     * placing the complete ~1 KiB channel-layout graph on dxgkrnl's already
     * deep DestroyContext stack. */
    struct ntasi_agx_initdata_channel_layout_entry DeviceControlChannel;
    BOOLEAN DeviceControlChannelReady;
    /* Completion and the exact firmware-halted TDR boundary need only the
     * compact Event entry.  Caching it with DevCtrl avoids putting the full
     * generated channel-layout graph on either already-deep kernel stack. */
    struct ntasi_agx_initdata_channel_layout_entry EventChannel;
    BOOLEAN EventChannelReady;
    AGXW_MMIO_MAPPING MmioMappings[NTASI_AGX_IOMAP_MAX_ENTRIES + 1u];
    uint32_t MmioMappingCount;
    struct ntasi_agx_heap_set *HeapSetState;
    BOOLEAN InitdataGraphReady;
    BOOLEAN InitdataPublished;

    /* DIRQL acknowledges the level-triggered ASC line by copying raw FIFO
     * messages into MailboxRing. A preallocated system worker replays them
     * through RTKit at PASSIVE_LEVEL. Application messages are retained in a
     * second ring for the later Event/fence consumer and never discarded. */
    struct ntasi_asc_message *MailboxRing;
    struct ntasi_asc_message *ApplicationRing;
    volatile LONG MailboxRingHead;
    volatile LONG MailboxRingTail;
    volatile LONG ApplicationRingHead;
    volatile LONG ApplicationRingTail;
    volatile LONG MailboxOverflow;
    /* One atomic admission and ownership state. ACTIVE is the only lifetime
     * owner; WAKE coalesces producers, CLOSED excludes teardown races, and
     * WAIT_APP parks raw consumption behind a retained firmware doorbell. */
    volatile LONG MailboxWorkQueued;
    volatile LONG MailboxQuiescing;
    volatile LONG MailboxPoisoned;
    /* Synchronous RTKit boot runs inside DxgkDdiStartDevice, before dxgkrnl
     * necessarily has a usable interrupt synchronization object. A failed
     * DxgkCbSynchronizeExecution may fall back to one direct raw FIFO read
     * only while this flag is set; normal runtime polling remains strictly
     * serialized against the ISR. */
    volatile LONG MailboxBootPolling;
    WORK_QUEUE_ITEM MailboxWorkItem;
    struct ntasi_asc_message MailboxReplayMessage;
    BOOLEAN MailboxReplayActive;
    BOOLEAN MailboxReplayConsumed;

    /* --- memory manager state --- */
    SIZE_T ApertureSegmentSize;

    /* One Dxgk device is one UAT context/ASID. The push lock serializes the
     * portable transaction and its PASSIVE_LEVEL page-table backend without
     * using a WDF object in this display miniport. VmBackend owns real NT root
     * allocation and TTBAT/TLBI callbacks but stays hardware-gated until the
     * context-0 startup stage configures its inherited TTBR1. */
    EX_PUSH_LOCK DeviceLock;
    struct agxw_vm_table VmTable;
    struct agxw_vm_backend VmBackend;
    struct _AGXW_DEVICE *UserDevices[AGXW_VM_CONTEXT_COUNT];
    /* Process objects are linked under DeviceLock. Opaque WDDM process
     * handles are matched in this list before their contents are touched. */
    struct _AGXW_PROCESS *ProcessList;
    /* VidMm can back a logical 16-KiB AGX leaf with four unrelated Windows
     * PFNs. Each live allocation therefore owns a native-page shadow and is
     * linked here for the conservative pre-submit / pre-notify coherency
     * barriers. The allocation objects remain private to Memory.c. */
    PAGXW_ALLOCATION AllocationList;
    ULONG AllocationCount;
    /* Direct native-shadow PA registry. Entries are allocation-owned and
     * published/removed under DeviceLock with the corresponding leaf. */
    PAGXW_SHADOW_LOOKUP_ENTRY *AllocationShadowLookupBuckets;
    ULONG AllocationShadowLookupCapacity;
    ULONG AllocationShadowLookupCount;
    uint64_t AllocationShadowLookupGeneration;
    volatile LONG AllocationFallbackCapacity;
    volatile LONG AllocationFallbackInUse;
    volatile LONG AllocationFallbackHighWater;
    volatile LONG AllocationFallbackExhaustions;
    PVOID AllocationFallbackRecords;
    ULONG AllocationFallbackRecordCapacity;
    PVOID AllocationLeafTransactionStorage;
    SIZE_T AllocationLeafTransactionStorageSize;
    volatile LONG AllocationLeafTransactionInUse;
    volatile LONG AllocationShadowBoundPages;
    volatile LONG AllocationNonPrimaryShadowBoundPages;
    volatile LONG AllocationShadowDirtyPages;
    volatile LONG64 AllocationShadowCopyInBytes;
    volatile LONG64 AllocationShadowCopyOutBytes;
    volatile LONG AllocationShadowSyncFailures;
    volatile LONG AllocationShadowFullSyncPages;
    volatile LONG AllocationShadowSubmissionTimeouts;
    volatile LONG AllocationShadowGateBypassCount;
    volatile LONG AllocationShadowGateAcquireCount;
    volatile LONG AllocationShadowGateWaitCount;
    volatile LONG AllocationShadowGateHighWater;
    volatile LONG64 AllocationShadowAttachmentCount;
    volatile LONG64 AllocationShadowAttachmentBytes;
    /* Ownership-proof guard: a completion copy-out was refused because the
     * source pages are no longer backed by a live, non-Dummy aperture mapping
     * for the allocation (VidMm reclaimed them).  A nonzero count is direct
     * evidence the driver would otherwise have written 16 KiB through a stale
     * alias into recycled physical pages (the 0x133 write-after-free). */
    volatile LONG AllocationShadowStaleCopyOuts;
    volatile LONG AllocationShadowStaleLastPaLow;
    volatile LONG AllocationShadowStaleLastPaHigh;
    volatile LONG AllocationDestroyDeferrals;
    /* Zero-copy UMA census: valid allocation leaves encoded directly from the
     * source PA.  ZcLeaf4KValidCount is expected to stay 0 (everything is 64K
     * under the byte Alignment=64K contract); nonzero proves an allocation
     * slipped through 4K-granular and needs the group-coalesce contiguity. */
    volatile LONG ZcLeaf64KValidCount;
    volatile LONG ZcLeaf4KValidCount;
    UCHAR AllocationShadowStaging[NTASI_AGX_BO_UAT_PAGE_SIZE];
    KEVENT AllocationShadowSubmissionEvent;
    volatile LONG AllocationShadowSubmissionOwned;

    /* One WDDM context is one persistent AGX command queue. QueueInfo,
     * GpuContextData, all three rings and device-global Event arrays are
     * UAT-backed here. Buffer/TVB and command publication remain properties
     * of the later SubmitCommandVirtual transaction. */
    struct agxw_context_table ContextTable;
    struct agxw_context_backend ContextBackend;
    DXGK_CONTEXTINFO ContextInfoTemplate;
    BOOLEAN ContextBackendInstalled;
    /* Allocated at AddDevice so a successful firmware start cannot later be
     * invalidated by nonpaged queue-ledger allocation failure. Heap blocks
     * themselves are provisioned lazily and retained through firmware ACK. */
    PAGXW_QUEUE_BACKEND_STATE QueueBackendState;
    /* BuildPagingBuffer is serialized by DeviceLock. Keeping the largest
     * possible translated table in the adapter removes a nonpaged-pool
     * allocation (and therefore an unrecoverable low-memory failure) from
     * VidMm's paging path. */
    uint64_t PagingStaging[AGXW_PAGING_MAX_STAGED_ENTRIES];
    /* Normalized 4-KiB source groups for one complete leaf update.  This is
     * adapter-owned because BuildPagingBuffer cannot depend on a fresh pool
     * allocation merely to validate or stage a CPU-virtual update. */
    struct agxw_dxgk_pte PagingLeafSourceGroups[
        AGXW_PAGING_MAX_STAGED_ENTRIES *
        NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    PAGXW_APERTURE_MAPPING ApertureMappings;
    ULONG ApertureMappingCapacity;
    ULONG ApertureMappingCount;
    uint64_t ApertureMappingGeneration;
    /* Snapshot of the resident PFN behind every 4-KiB aperture page. VidMm's
     * MAP_APERTURE_SEGMENT MDL is callback-scoped, so deferred display work
     * must use this preallocated table rather than retaining the MDL or its
     * system mapping. DeviceLock serializes MAP/UNMAP with scanout copies. */
    PPFN_NUMBER AperturePagePfns;
    SIZE_T AperturePageCount;
    PAGXW_PAGE_TABLE_SHADOW PageTableShadows;
    ULONG PageTableShadowCapacity;
    ULONG PageTableShadowCount;
    uint64_t PageTableShadowGeneration;
    /* Page-table backing is a fixed adapter-start reserve. Unlike ordinary
     * allocation leaves, a VidMm table has no allocation handle that can pin
     * native-contiguous PFNs after UNMAP_APERTURE_SEGMENT. Therefore the
     * lifetime-safe representation is always a retained 16-KiB hardware twin;
     * the allocation leaf path remains the zero-copy native 16/64-KiB fast
     * path. A request-wide preallocated transaction owns every table record
     * until the complete hierarchy update can commit without failure. */
    PVOID PageTableTwinReserveRecords;
    ULONG PageTableTwinReserveCapacity;
    volatile LONG PageTableTwinReserveInUse;
    volatile LONG PageTableTwinReserveHighWater;
    volatile LONG PageTableTwinReserveExhaustions;
    PVOID PageTableTransactionStorage;
    SIZE_T PageTableTransactionStorageSize;
    volatile LONG PageTableTransactionInUse;
    /* Debugger-controlled deterministic preparation failure. Zero disables;
     * N fails before the Nth newly prepared table resource is published. */
    volatile LONG PageTableTransactionFaultAfter;
    volatile LONG PageTableTransactionPrepareOrdinal;
    /* Historical adapter-global paging-DMA twin fields. They remain in place
     * only to preserve pinned crash offsets and stay zero; live twins are
     * isolated per AGXW_PROCESS so writable mappings cannot alias clients. */
    PVOID PagingDmaTwinCpuAddress;
    PHYSICAL_ADDRESS PagingDmaTwinPhysicalAddress;
    HANDLE GdiKmdProcess;
    ULONG GdiInternalContextCount;
    /* Token-emitting paging-buffer identities (DeviceLock).  Bounds the
     * per-packet scheduler token to the buffers that need it -- see
     * AGXW_PAGING_BUFFER_TRACK. */
    AGXW_PAGING_BUFFER_TRACK PagingBufferTracks[
        AGXW_PAGING_BUFFER_TRACK_CAPACITY];
    ULONG PagingBufferTrackClock;
    volatile LONG PagingPoisoned;
    /* Preserve the exact internal paging refusal for debugger inspection.
     * DxgkDdiBuildPagingBuffer may return only SUCCESS, ALLOCATION_BUSY, or
     * INSUFFICIENT_DMA_BUFFER; raw internal NTSTATUS values never cross the
     * public DDI boundary. */
    volatile LONG PagingFailureCount;
    volatile LONG PagingFailureStatus;
    volatile LONG PagingFailureOperation;
    volatile LONG PagingFailureDetail;
    volatile LONG PagingUpdateFlags;
    volatile LONG PagingUpdateLevel;
    volatile LONG PagingUpdateStartIndex;
    volatile LONG PagingUpdateEntryCount;
    volatile LONG PagingUpdateAllocationPresent;
    volatile LONG PagingUpdateMode;
    volatile LONG PagingUpdatePtePageSize;
    volatile LONG PagingUpdatePteValid;
    volatile LONG PagingUpdatePteSegment;
    volatile LONG PagingUpdateFirstVaLow;
    volatile LONG PagingUpdateFirstVaHigh;
    volatile LONG PagingUpdateAllocationOffsetLow;
    volatile LONG PagingUpdateAllocationOffsetHigh;
    volatile LONG PagingUpdatePteAddressLow;
    volatile LONG PagingUpdatePteAddressHigh;
    volatile LONG PagingUpdateDriverProtectionLow;
    volatile LONG PagingUpdateDriverProtectionHigh;
    volatile LONG PagingUpdateEffectiveDriverProtectionLow;
    volatile LONG PagingUpdateEffectiveDriverProtectionHigh;
    volatile LONG PagingUpdateProtectionCanonicalizationCount;
    volatile LONG PagingUpdateProtectionCanonicalizationReason;
    volatile LONG PagingUpdateFirstPteFlagsLow;
    volatile LONG PagingUpdateFirstPteFlagsHigh;
    volatile LONG PagingUpdateFirstPteNoExecute;
    volatile LONG PagingUpdateFirstPteReadOnly;
    volatile LONG PagingUpdateFirstPteZero;
    volatile LONG PagingUpdateFirstPteLargePage;
    volatile LONG PagingUpdateAllocationSizeLow;
    volatile LONG PagingUpdateAllocationSizeHigh;
    volatile LONG QueueCreateFailureStep;
    volatile LONG QueueCreateFailureStatus;
    volatile LONG QueueDestroyEntryCount;
    volatile LONG QueueDestroySuccessCount;
    volatile LONG QueueDestroyFailureCount;
    volatile LONG QueueDestroyLastContextId;
    volatile LONG QueueDestroyLastStage;
    volatile LONG QueueDestroyLastStatus;
    volatile LONG RootPublishFailureReason;
    volatile LONG RootPublishDeviceReferences;
    volatile LONG RootPublishMatchingVmCount;
    volatile LONG RootPublishOldRootLow;
    volatile LONG RootPublishOldRootHigh;
    volatile LONG RootPublishNewRootLow;
    volatile LONG RootPublishNewRootHigh;
    /* Sticky lifecycle evidence for process-exit leaks.  Successful user
     * submission is not a teardown proof: dxgkrnl can discard a failed
     * DestroyContext/Device return and leave an ASID plus its VidMm table
     * twins resident.  These counters make the exact first broken boundary
     * observable through the existing read-only paging diagnostics. */
    volatile LONG ContextDestroyEntryCount;
    volatile LONG ContextDestroySuccessCount;
    volatile LONG ContextDestroyFailureCount;
    volatile LONG ContextDestroyLastStatus;
    volatile LONG ContextDestroyLastBackendStatus;
    volatile LONG ContextDestroyLastResult;
    volatile LONG DeviceDestroyEntryCount;
    volatile LONG DeviceDestroySuccessCount;
    volatile LONG DeviceDestroyFailureCount;
    volatile LONG DeviceDestroyLastStatus;
    volatile LONG DeviceDestroyLastDetail;
    volatile LONG DeviceDestroyLastVmResult;
    volatile LONG DeviceDestroyLastBackendStatus;
    volatile LONG ProcessDestroyEntryCount;
    volatile LONG ProcessDestroySuccessCount;
    volatile LONG ProcessDestroyFailureCount;
    volatile LONG ProcessDestroyLastStatus;
    volatile LONG ProcessDestroyLastDetail;
    volatile LONG SubmitDiagGeneration;
    volatile LONG SubmitDiagPhase;
    volatile LONG SubmitDiagVmId;
    volatile LONG SubmitDiagQueueId;
    volatile LONG SubmitDiagHardwareCommandCount;
    volatile LONG SubmitDiagNotificationCount;
    volatile LONG SubmitDiagCommandCount[3];
    volatile LONG SubmitDiagEventCount[3];
    volatile LONG SubmitDiagPipeMask;
    volatile LONG SubmitDiagCdmBaseLow;
    volatile LONG SubmitDiagCdmBaseHigh;
    volatile LONG SubmitDiagCdmEndLow;
    volatile LONG SubmitDiagCdmEndHigh;
    volatile LONG SubmitDiagCdmWalkStatus;
    volatile LONG SubmitDiagCdmPhysicalLow;
    volatile LONG SubmitDiagCdmPhysicalHigh;
    volatile LONG SubmitDiagCdmWord[4];
    volatile LONG SubmitDiagUscBaseLow;
    volatile LONG SubmitDiagUscBaseHigh;
    volatile LONG SubmitDiagUscWalkStatus;
    volatile LONG SubmitDiagUscPhysicalLow;
    volatile LONG SubmitDiagUscPhysicalHigh;
    volatile LONG SubmitDiagWorkDvaLow;
    volatile LONG SubmitDiagWorkDvaHigh;
    volatile LONG SubmitDiagComputeRingCount;
    volatile LONG SubmitDiagTargetStamp;
    volatile LONG SubmitDiagDdiEntryCount;
    volatile LONG SubmitDiagDdiStage;
    volatile LONG SubmitDiagDdiStatus;
    volatile LONG SubmitDiagDdiFlags;
    volatile LONG SubmitDiagDdiNode;
    volatile LONG SubmitDiagDdiEngine;
    volatile LONG SubmitDiagDdiDmaSize;
    volatile LONG SubmitDiagDdiUmdPrivateSize;
    volatile LONG SubmitDiagDdiPrivateSize;
    volatile LONG SubmitDiagDdiVaLow;
    volatile LONG SubmitDiagDdiVaHigh;
    volatile LONG SubmitDiagDdiContextLow;
    volatile LONG SubmitDiagDdiContextHigh;
    volatile LONG LegacySubmitDiagEntryCount;
    volatile LONG LegacySubmitDiagFlags;
    volatile LONG LegacySubmitDiagNode;
    volatile LONG LegacySubmitDiagEngine;
    volatile LONG LegacySubmitDiagSegment;
    volatile LONG LegacySubmitDiagDmaSize;
    volatile LONG LegacySubmitDiagStart;
    volatile LONG LegacySubmitDiagEnd;
    volatile LONG LegacySubmitDiagPrivateSize;
    volatile LONG LegacySubmitDiagPrivateStart;
    volatile LONG LegacySubmitDiagPrivateEnd;
    volatile LONG LegacySubmitDiagVaLow;
    volatile LONG LegacySubmitDiagVaHigh;
    volatile LONG LegacySubmitDiagPhysicalLow;
    volatile LONG LegacySubmitDiagPhysicalHigh;
    volatile LONG LegacySubmitDiagContextLow;
    volatile LONG LegacySubmitDiagContextHigh;
    volatile LONG LegacySubmitDiagFence;
    volatile LONG SubmitDiagDmaVmId;
    volatile LONG SubmitDiagDmaFetchStatus;
    volatile LONG SubmitDiagDmaWalkStatus;
    volatile LONG SubmitDiagDmaPathStatus;
    volatile LONG SubmitDiagDmaFailureVaLow;
    volatile LONG SubmitDiagDmaFailureVaHigh;
    volatile LONG SubmitDiagDmaTtbr0Low;
    volatile LONG SubmitDiagDmaTtbr0High;
    volatile LONG SubmitDiagDmaTtbr1Low;
    volatile LONG SubmitDiagDmaTtbr1High;
    volatile LONG SubmitDiagDmaPathCount;
    volatile LONG SubmitDiagDmaPathPaLow[3];
    volatile LONG SubmitDiagDmaPathPaHigh[3];
    volatile LONG SubmitDiagDmaPathValueLow[3];
    volatile LONG SubmitDiagDmaPathValueHigh[3];
    volatile LONG SubmitTransportAttempts;
    volatile LONG SubmitTransportStatus;
    volatile LONG SubmitTransportCommitted;
    volatile LONG SubmitTransportIrreversible;
    volatile LONG SubmitTerminalFaulted;
    volatile LONG SubmitPublishStatus;
    volatile LONG CompletionNotifyCount;
    volatile LONG CompletionNotifySucceeded;
    volatile LONG CompletionNotifyFault;
    volatile LONG CompletionNotifyFence;
    volatile LONG CompletionNotifyInterruptType;
    volatile LONG CompletionNotifyPageFaultFlags;
    volatile LONG CompletionNotifyStatus;
    volatile LONG TdrDeferredAbandon;
    volatile LONG CompletionMessageEndpoint;
    volatile LONG CompletionMessagePayloadLow;
    volatile LONG CompletionMessagePayloadHigh;
    volatile LONG CompletionEventPrepareResult;
    volatile LONG CompletionEventKind;
    volatile LONG CompletionEventTimeoutCounter;
    volatile LONG CompletionEventTimeoutUnk;
    volatile LONG CompletionEventTimeoutSlot;
    volatile LONG CompletionEventBeforeRptr;
    volatile LONG CompletionEventBeforeWptr;
    volatile LONG CompletionEventActionCount;
    volatile LONG CompletionEventActionTokenLow;
    volatile LONG CompletionEventActionTokenHigh;
    volatile LONG CompletionProgressStatus;
    volatile LONG CompletionProgressQueueId;
    volatile LONG CompletionProgressQueueGeneration;
    volatile LONG CompletionProgressPriority;
    volatile LONG CompletionPipeChannelRptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    volatile LONG CompletionPipeChannelWptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    volatile LONG CompletionWorkQueueDoneptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    volatile LONG CompletionWorkQueueRptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    volatile LONG CompletionWorkQueueWptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    volatile LONG SubmitComputeHelperBinary;
    volatile LONG SubmitComputeHelperCfg;
    volatile LONG SubmitComputeSamplerCount;
    volatile LONG SubmitComputeHelperDataLow;
    volatile LONG SubmitComputeHelperDataHigh;
    volatile LONG SubmitComputeSamplerHeapLow;
    volatile LONG SubmitComputeSamplerHeapHigh;
    volatile LONG SubmitComputeShaderDvaLow;
    volatile LONG SubmitComputeShaderDvaHigh;
    volatile LONG SubmitComputePointerDvaLow[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    volatile LONG SubmitComputePointerDvaHigh[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    volatile LONG SubmitComputePointerWalkStatus[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    volatile LONG SubmitComputePointerPhysicalLow[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    volatile LONG SubmitComputePointerPhysicalHigh[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    volatile LONG SubmitComputeWorkHead[AGXW_COMPUTE_DIAG_WORK_HEAD_WORDS];
    volatile LONG SubmitComputeWorkTail[AGXW_COMPUTE_DIAG_WORK_TAIL_WORDS];
    volatile LONG SubmitComputeWorkMeta[AGXW_COMPUTE_DIAG_WORK_META_WORDS];
    volatile LONG SubmitComputeMicroHead[AGXW_COMPUTE_DIAG_MICRO_HEAD_WORDS];
    volatile LONG SubmitComputePipelineCopyStatus;
    volatile LONG SubmitComputePipelineWord[
        AGXW_COMPUTE_DIAG_PIPELINE_WORDS];
    volatile LONG SubmitComputeCodeOffset;
    volatile LONG SubmitComputeCodeDvaLow;
    volatile LONG SubmitComputeCodeDvaHigh;
    volatile LONG SubmitComputeCodeWalkStatus;
    volatile LONG SubmitComputeCodePhysicalLow;
    volatile LONG SubmitComputeCodePhysicalHigh;
    volatile LONG SubmitComputeCodeCopyStatus;
    volatile LONG SubmitComputeCodeNonzeroWords;
    volatile LONG SubmitComputeCodeWord[AGXW_COMPUTE_DIAG_CODE_WORDS];
    /* Rolling latest-render snapshot. Unlike the generic/compute record this
     * is not cleared by the image-copy submit Honeykrisp emits immediately
     * after rendering. Generation is cleared during replacement and published
     * last so a TDR preserves an exact complete render record. */
    volatile LONG SubmitRenderGeneration;
    volatile LONG SubmitRenderVmId;
    volatile LONG SubmitRenderQueueId;
    volatile LONG SubmitRenderPipeMask;
    volatile LONG SubmitRenderEventSlot[3];
    volatile LONG SubmitRenderStartStamp[3];
    volatile LONG SubmitRenderTargetStamp[3];
    volatile LONG SubmitRenderFlags;
    volatile LONG SubmitRenderIspZlsPixels;
    volatile LONG SubmitRenderVdmBaseLow;
    volatile LONG SubmitRenderVdmBaseHigh;
    volatile LONG SubmitRenderVertexHelperBinary;
    volatile LONG SubmitRenderVertexHelperCfg;
    volatile LONG SubmitRenderVertexHelperDataLow;
    volatile LONG SubmitRenderVertexHelperDataHigh;
    volatile LONG SubmitRenderFragmentHelperBinary;
    volatile LONG SubmitRenderFragmentHelperCfg;
    volatile LONG SubmitRenderFragmentHelperDataLow;
    volatile LONG SubmitRenderFragmentHelperDataHigh;
    volatile LONG SubmitRenderBgUsc;
    volatile LONG SubmitRenderBgRsrcSpec;
    volatile LONG SubmitRenderEotUsc;
    volatile LONG SubmitRenderEotRsrcSpec;
    volatile LONG SubmitRenderPartialBgUsc;
    volatile LONG SubmitRenderPartialBgRsrcSpec;
    volatile LONG SubmitRenderPartialEotUsc;
    volatile LONG SubmitRenderPartialEotRsrcSpec;
    volatile LONG SubmitRenderDepthBaseLow;
    volatile LONG SubmitRenderDepthBaseHigh;
    volatile LONG SubmitRenderDepthStride;
    volatile LONG SubmitRenderStencilBaseLow;
    volatile LONG SubmitRenderStencilBaseHigh;
    volatile LONG SubmitRenderStencilStride;
    volatile LONG SubmitRenderZlsCtrlLow;
    volatile LONG SubmitRenderZlsCtrlHigh;
    volatile LONG SubmitRenderWidthPx;
    volatile LONG SubmitRenderHeightPx;
    volatile LONG SubmitRenderLayers;
    volatile LONG SubmitRenderSamples;
    volatile LONG SubmitRenderSampleSizeB;
    volatile LONG SubmitRenderUscBaseLow;
    volatile LONG SubmitRenderUscBaseHigh;
    volatile LONG SubmitRenderTvbBlockCount;
    volatile LONG SubmitRenderClustering;
    volatile LONG SubmitRenderTileCount;
    volatile LONG SubmitRenderTilesX;
    volatile LONG SubmitRenderTilesY;
    volatile LONG SubmitRenderPointerDvaLow[AGXW_RENDER_DIAG_POINTER_COUNT];
    volatile LONG SubmitRenderPointerDvaHigh[AGXW_RENDER_DIAG_POINTER_COUNT];
    volatile LONG SubmitRenderPointerWalkStatus[AGXW_RENDER_DIAG_POINTER_COUNT];
    volatile LONG SubmitRenderPointerPhysicalLow[AGXW_RENDER_DIAG_POINTER_COUNT];
    volatile LONG SubmitRenderPointerPhysicalHigh[AGXW_RENDER_DIAG_POINTER_COUNT];
    volatile LONG SubmitRenderVdmCopyStatus;
    volatile LONG SubmitRenderVdmWord[AGXW_RENDER_DIAG_VDM_WORDS];
    volatile LONG SubmitRenderZeroFirstNonzero[
        AGXW_RENDER_DIAG_ZERO_ROLE_COUNT];
    volatile LONG SubmitRenderVertexWorkDvaLow;
    volatile LONG SubmitRenderVertexWorkDvaHigh;
    volatile LONG SubmitRenderFragmentWorkDvaLow;
    volatile LONG SubmitRenderFragmentWorkDvaHigh;
    volatile LONG SubmitRenderVertexWorkHead[AGXW_RENDER_DIAG_WORK_HEAD_WORDS];
    volatile LONG SubmitRenderFragmentWorkHead[AGXW_RENDER_DIAG_WORK_HEAD_WORDS];
    volatile LONG SubmitRenderVertexMicroHead[AGXW_RENDER_DIAG_MICRO_HEAD_WORDS];
    volatile LONG SubmitRenderFragmentMicroHead[AGXW_RENDER_DIAG_MICRO_HEAD_WORDS];
    volatile LONG SubmitRenderBlockDvaLow[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockDvaHigh[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockWalkStatus[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockPhysicalLow[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockPhysicalHigh[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockLeafLow[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockLeafHigh[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockCopyStatus[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockDeclaredWords[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockWord[AGXW_RENDER_DIAG_BLOCK_COUNT]
                                           [AGXW_RENDER_DIAG_BLOCK_WORDS];
    volatile LONG SubmitRenderPostGeneration;
    volatile LONG SubmitRenderPostSizeLow[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderPostSizeHigh[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderPostNonzeroWords[
        AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderPostFirstNonzero[
        AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderPostLastNonzero[
        AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderPostXor[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderPostHash[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderFragmentAttachmentCount;
    volatile LONG SubmitRenderFragmentAttachmentDvaLow;
    volatile LONG SubmitRenderFragmentAttachmentDvaHigh;
    volatile LONG SubmitRenderFragmentAttachmentCacheLines;
    volatile LONG SubmitRenderFragmentAttachmentFlags;
    volatile LONG SubmitRenderFragmentAttachmentWalkStatus;
    volatile LONG SubmitRenderFragmentAttachmentPhysicalLow;
    volatile LONG SubmitRenderFragmentAttachmentPhysicalHigh;
    volatile LONG SubmitRenderFragmentAttachmentLeafLow;
    volatile LONG SubmitRenderFragmentAttachmentLeafHigh;
    volatile LONG SubmitRenderFragmentAttachmentCopyStatus;
    volatile LONG SubmitRenderFragmentAttachmentWord[
        AGXW_RENDER_DIAG_ATTACHMENT_WORDS];
    /* v30 render topology, now rolling with the parent record. Generation is
     * still published last after this observation-only tail is recorded. */
    volatile LONG SubmitRenderPlanCommandIndex;
    volatile LONG SubmitRenderPlanExplicitBarrierMask;
    volatile LONG SubmitRenderPlanExplicitBarrierIndex[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderInitPredictionValid;
    volatile LONG SubmitRenderInitPredicted;
    volatile LONG SubmitRenderInitActualMaskLow;
    volatile LONG SubmitRenderInitActualMaskHigh;
    volatile LONG SubmitRenderInitEmitted;
    volatile LONG SubmitRenderReservedRingCount[3];
    volatile LONG SubmitRenderMaterializedRingCount[3];
    volatile LONG SubmitRenderVertexRingRole[
        AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT];
    volatile LONG SubmitRenderVertexRingDvaLow[
        AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT];
    volatile LONG SubmitRenderVertexRingDvaHigh[
        AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT];
    volatile LONG SubmitRenderSchedulerFenceLow;
    volatile LONG SubmitRenderSchedulerFenceHigh;
    volatile LONG SubmitRenderBarrierSourceOwnerQueue[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderBarrierSourceOwnerGeneration[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderBarrierSourcePipe[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderBarrierSourceSlot[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderBarrierSourceTargetStamp[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderBarrierSourceStampStatus[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderBarrierSourceDriverStamp[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderBarrierSourceFirmwareStamp[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderBarrierDestinationPipe[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderBarrierDestinationSlot[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderBarrierDestinationStartStamp[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderBarrierDestinationTargetStamp[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    volatile LONG SubmitRenderBarrierDestinationBarrierStamp[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];

    /* Exact WDDM-only redundant-barrier proof.  These stay internal until a
     * diagnostics ABI append can be coordinated atomically; unlike the v30
     * topology (which records the post-policy plan), this record preserves
     * the original mask and the last proof outcome. */
    volatile LONG SubmitBarrierElisionAttemptCount;
    volatile LONG SubmitBarrierElisionCount;
    volatile LONG SubmitBarrierElisionOriginalMask;
    volatile LONG SubmitBarrierElisionPostMask;
    volatile LONG SubmitBarrierElisionLastReason;
    volatile LONG SubmitBarrierElisionLastCommandIndex;
    volatile LONG SubmitBarrierElisionLastKind;
    volatile LONG SubmitBarrierElisionSourceQueue;
    volatile LONG SubmitBarrierElisionSourceGeneration;
    volatile LONG SubmitBarrierElisionSourcePipe;
    volatile LONG SubmitBarrierElisionSourceSlot;
    volatile LONG SubmitBarrierElisionSourceTargetStamp;
    volatile LONG SubmitBarrierElisionSourceDriverStamp;
    volatile LONG SubmitBarrierElisionSourceFirmwareStamp;
    volatile LONG SubmitBarrierElisionSourceTokenLow;
    volatile LONG SubmitBarrierElisionSourceTokenHigh;
    volatile LONG SubmitBarrierElisionSourceSchedulerFence;

    /* Rolling render/TDR evidence.  SubmitRender* is published with the exact
     * latest submit generation; ResetFromTimeout freezes these firmware-
     * mutated fields before any queue ledger or retained epoch is rebuilt. */
    volatile LONG SubmitRenderTdrGeneration;
    volatile LONG SubmitRenderTdrFragmentMicroDvaLow;
    volatile LONG SubmitRenderTdrFragmentMicroDvaHigh;
    volatile LONG SubmitRenderTdrProgressStatus;
    volatile LONG SubmitRenderTdrFragmentWorkCopyStatus;
    volatile LONG SubmitRenderTdrFragmentWorkTail[
        AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_WORDS];
    volatile LONG SubmitRenderTdrFragmentAttachmentCopyStatus;
    volatile LONG SubmitRenderTdrFragmentAttachmentWord[
        AGXW_RENDER_TDR_FRAGMENT_ATTACHMENT_WORDS];
    volatile LONG SubmitRenderTdrFragmentCountCopyStatus;
    volatile LONG SubmitRenderTdrFragmentCount;
    volatile LONG SubmitRenderTdrFragmentFinalizeCopyStatus;
    volatile LONG SubmitRenderTdrFragmentFinalizeHasAttachments;
    /* Per logical queue/pipe receipt published only after dxgkrnl accepted a
     * successful scheduler terminal and the live terminal ledgers committed
     * their release. DeviceLock serializes receipt readers/writers. */
    struct agxw_barrier_terminal_receipt
        BarrierTerminalReceipts[AGXW_MAX_CONTEXTS]
                               [NTASI_AGX_QUEUE_PIPE_COUNT];

    /* WDDM scheduler completion ownership. DeviceLock serializes the Event,
     * queue-outcome and SubmissionFenceId ledgers. The Event transaction is
     * preallocated because accepted GPU work must remain completable even
     * under nonpaged-pool pressure. The spin-locked legacy FIFO retains every
     * paging fence if interrupt synchronization must be retried from DPC. */
    struct agxw_completion_store CompletionStore;
    struct agxw_completion_transaction CompletionTransaction;
    volatile LONG CompletionPoisoned;
    volatile LONG AcceptedSubmissionCount;
    /* Covers the executing DeviceLock-held gap from first reversible queue
     * reservation to its single exit after publication or rollback handling.
     * Persistent ledgers, not this counter, retain any surviving queue record.
     * Preempt cannot report idle while the publishing stack remains active. */
    volatile LONG SubmissionPublicationInFlight;
    volatile LONG LastCompletedFence;
    volatile LONG CompletionNotificationDrainOwner;
    volatile LONG ApplicationCompletionDrainOwner;
    KSPIN_LOCK LegacySchedulerLock;
    uint64_t LegacySchedulerNotifications[
        AGXW_LEGACY_NOTIFICATION_CAPACITY];
    ULONG LegacySchedulerHead;
    ULONG LegacySchedulerTail;
    ULONG LegacySchedulerCount;
    volatile LONG LegacySchedulerDrainOwner;
    /* CPU-virtual paging completes before SubmitCommandVirtual, but dxgmms2
     * attaches UpdateGpuVirtualAddress's monitored-fence signal immediately
     * after the paging submission returns. A short nonperiodic timer keeps
     * our synthetic DMA_COMPLETED terminal asynchronous, matching real GPU
     * execution and preventing completion from racing that attachment. */
    KTIMER SchedulerCompletionTimer;
    KDPC SchedulerCompletionTimerDpc;
    volatile LONG SchedulerCompletionTimerArmed;
    /* Firmware Event completion is independently pollable from mailbox RX.
     * Keep its short timer separate from the 500-ms VidMm quiet timer: a late
     * paging operation may extend that timer, but must never extend a live GPU
     * scheduler owner toward TDR. */
    KTIMER HardwareCompletionPollTimer;
    KDPC HardwareCompletionPollTimerDpc;
    volatile LONG HardwareCompletionPollTimerArmed;
    volatile LONG HardwareCompletionPollArmCount;
    volatile LONG HardwareCompletionPollFireCount;
    volatile LONG HardwareCompletionPollDrainCount;
    UINT PreemptNotifications[AGXW_LEGACY_NOTIFICATION_CAPACITY];
    ULONG PreemptNotificationHead;
    ULONG PreemptNotificationTail;
    ULONG PreemptNotificationCount;
    volatile LONG PreemptNotificationDrainOwner;

    /* --- one-boot VA-interlock triage ---
     * Dedicated cumulative census, mirrored as individual AgxwVa* REG_DWORD
     * values under the device driver key (AgxwWriteVaInterlockDiagnostics).
     * Unlike the single last-writer AgxwAdmissionTrace record, counters
     * cannot be overwritten into ambiguity.  All increments are DISPATCH-
     * safe; the registry flush runs only at PASSIVE via
     * AgxwVaDiagFlushIfDirty. */
    volatile LONG VaDiagDirty;
    volatile LONG VaDiagCcTotal;
    volatile LONG VaDiagCcSystemAdmit;
    volatile LONG VaDiagCcSystemRefuse;
    volatile LONG VaDiagCcNullAdmit;
    volatile LONG VaDiagCcNullRefuse;
    volatile LONG VaDiagCcUserAdmit;
    volatile LONG VaDiagCcOtherRefuse;
    volatile LONG VaDiagCcLastKernelFlags;
    volatile LONG VaDiagCcLastKernelNode;
    volatile LONG VaDiagCcLastKernelPrivSize;
    volatile LONG VaDiagUptCount;
    volatile LONG VaDiagUptZeroPageCount;
    volatile LONG VaDiagUptZeroPageLevel;
    volatile LONG VaDiagFlushTlbCount;
    volatile LONG VaDiagTokenCount;
    volatile LONG VaDiagByteFreeCount;
    volatile LONG VaDiagReservedDmaPtr;   /* 0.19.18.0 K1: never written (was a kernel VA) */
    volatile LONG VaDiagLastDmaSize;
    volatile LONG VaDiagPagingVirtCount;
    volatile LONG VaDiagPagingVirtLastFence;
    volatile LONG VaDiagPagingCompletedCount;
    volatile LONG VaDiagQcfCount;

    /* Per-operation census + UPDATE_PAGE_TABLE distinguisher capture.  This
     * driver negotiates WDDM 2.1 (static-asserted), so the monitored fence
     * Mesa's VA-interlock waits on signals via paging-packet COMPLETION
     * (DMA_COMPLETED), not the WDDM 2.2+ SIGNAL_MONITORED_FENCE op.  The open
     * question is what reliably separates the companion's byte-free UPT ops
     * (must emit a token so the packet submits and the fence signals) from the
     * CreateSynchronizationObject residency ops (must stay byte-free).  Capture
     * the VA / flags / allocation / process of the last byte-free vs last
     * tokened UPT so a robust rule can replace the address-alignment heuristic.
     * OpOther catches any unexpected operation code dxgmms2 sends. */
    volatile LONG VaDiagOpMapCount;
    volatile LONG VaDiagOpUnmapCount;
    volatile LONG VaDiagOpOtherCount;
    volatile LONG VaDiagOpOtherLastCode;
    volatile LONG VaDiagLastBfUptVaLow;
    volatile LONG VaDiagLastBfUptVaHigh;
    volatile LONG VaDiagLastBfUptFlags;
    volatile LONG VaDiagLastBfUptInfo;    /* (level<<24)|(mode<<16)|hasAlloc<<8|hasProc */
    volatile LONG VaDiagLastTokUptVaLow;
    volatile LONG VaDiagLastTokUptVaHigh;
    volatile LONG VaDiagLastTokUptFlags;
    volatile LONG VaDiagLastTokUptInfo;

    /* hSystemContext classification census (DeviceLock-serialized paths, but
     * counted with interlocked ops so a concurrent PASSIVE reader is safe).
     * DXGKARG_BUILDPAGINGBUFFER.hSystemContext is the driver's own
     * PAGXW_CONTEXT for the paging stream: the UpdateGpuVirtualAddress
     * companion is a SystemContext on an ORDINARY user device (token every op
     * so the packet submits and its monitored fence advances); the adapter-
     * global paging context is a SystemContext on the SYSTEM paging device
     * (keep byte-free / aligned-start, else CreateSynchronizationObject wedges).
     * Companion{Tok,Bf} should read Companion≈Tok, Bf≈0 once the rule holds. */
    volatile LONG VaDiagClsCompanionCount;
    volatile LONG VaDiagClsGlobalCount;
    volatile LONG VaDiagClsUnknownCount;
    volatile LONG VaDiagReservedCompanionCtx; /* 0.19.18.0 K1: never written (was a handle) */
    volatile LONG VaDiagReservedGlobalCtx;    /* 0.19.18.0 K1: never written (was a handle) */
    volatile LONG VaDiagCompanionTokCount;
    volatile LONG VaDiagCompanionBfCount;

    /* Live SystemContext registry (DeviceLock).  Register/unregister at
     * Create/DestroyContext; BuildPagingBuffer classifies hSystemContext
     * against this set without ever dereferencing a possibly-freed context. */
    struct {
        PVOID Context;
        BOOLEAN IsCompanion;
    } PagingCtxReg[AGXW_PAGING_CTX_REG_CAP];
    ULONG PagingCtxRegCount;

    /* --- interrupt --- */
    ULONG InterruptMessageNumber;

    /* Keep transaction-only fallback bytes after the crash-forensics fields
     * so the frozen diagnostic offsets do not move. This is ordinary
     * nonpaged CPU scratch: it never supplies a GPU PA and has no physical
     * contiguity requirement. */
    PVOID AllocationLeafTransactionStaging;
    SIZE_T AllocationLeafTransactionStagingSize;
    /* Debugger-controlled kth-record preparation failure. It validates that
     * request abort releases every earlier alias and never modifies an
     * allocation-owned backing before final commit. */
    volatile LONG AllocationLeafTransactionFaultAfter;
    volatile LONG AllocationLeafTransactionPrepareOrdinal;
    /* Appended after every frozen crash field: adding this trace and later
     * lifecycle telemetry must not move the TDR/render/completion offsets
     * above. */
    struct agxw_set_address_trace SetAddressTrace;
    volatile LONG PnpStopAttempts;
    volatile LONG PnpStopSuccesses;
    volatile LONG PnpRestartAttempts;
    volatile LONG PnpRestartSuccesses;
    volatile LONG PnpRestartStatus;
    volatile LONG LifecycleRestartStage;
    volatile LONG LifecycleRestartStatus;
    volatile LONG LifecycleOwnerMask;
    volatile LONG LifecycleOwnerPolls;
    /* A timer DPC cannot itself take DeviceLock or read firmware-owned Event
     * memory at PASSIVE_LEVEL.  Do not route its poll through dxgkrnl's shared
     * DPC/mailbox worker: a delayed mailbox item can otherwise suppress every
     * later poll.  Appended after all frozen crash fields, this dedicated
     * CriticalWorkQueue item coalesces while queued or running and retains its
     * own lifetime/forward-progress census. */
    WORK_QUEUE_ITEM HardwareCompletionPollWorkItem;
    volatile LONG HardwareCompletionPollWorkQueued;
    volatile LONG HardwareCompletionPollWorkFollowup;
    volatile LONG HardwareCompletionPollWorkActive;
    volatile LONG HardwareCompletionPollWorkActivePeak;
    volatile LONG HardwareCompletionPollWorkRequestCount;
    volatile LONG HardwareCompletionPollWorkEnqueueCount;
    volatile LONG HardwareCompletionPollWorkCoalescedCount;
    volatile LONG HardwareCompletionPollWorkEntryCount;
    volatile LONG HardwareCompletionPollWorkExitCount;
    volatile LONG HardwareCompletionPollWorkLastStatus;
    volatile LONG ApplicationCompletionDrainEntryCount;
    volatile LONG ApplicationCompletionDrainOwnerBusyCount;
    volatile LONG ApplicationCompletionDrainOwnedCount;
    volatile LONG ApplicationCompletionDrainExitCount;
    /* DxgkCbNotifyInterrupt only publishes a scheduler terminal; dxgkrnl
     * consumes it after DxgkCbNotifyDpc.  Keep an append-only request/ack
     * handshake around the one per-adapter DPC so a QueueDpc(FALSE) race with
     * an already-running callback cannot strand DMA_COMPLETED/PREEMPTED. */
    volatile LONG SchedulerDpcRequestGeneration;
    volatile LONG SchedulerDpcAckGeneration;
    volatile LONG SchedulerDpcActive;
    volatile LONG SchedulerDpcRequestCount;
    volatile LONG SchedulerDpcQueueAttemptCount;
    volatile LONG SchedulerDpcQueueSuccessCount;
    volatile LONG SchedulerDpcQueueFalseCount;
    volatile LONG SchedulerDpcCoalescedCount;
    volatile LONG SchedulerDpcEntryCount;
    volatile LONG SchedulerDpcExitCount;
    volatile LONG SchedulerDpcNotifyCount;
    volatile LONG SchedulerDpcRerunCount;
    /* Dedicated ISR-safe retry.  This KDPC is independent of both completion
     * timers, so a DIRQL QueueDpc(FALSE) can hand off to DISPATCH_LEVEL and
     * legally arm the bounded timer if dxgkrnl still rejects the retry. */
    KDPC SchedulerDpcRetryDpc;
    volatile LONG SchedulerDpcRetryAttemptCount;
    volatile LONG SchedulerDpcRetryQueuedCount;
    volatile LONG SchedulerDpcRetryCoalescedCount;
    volatile LONG SchedulerDpcRetryFireCount;
    /* Appended transactional PnP truth.  The portable state machine is
     * mutated only by PASSIVE lifecycle callbacks under DeviceLock. */
    struct agxw_lifecycle_state Lifecycle;
    /* CDD/basic-display source-to-primary Present path.  Append-only after
     * every frozen crash-forensics field so a live probe can distinguish
     * "CDD never called us" from validation, copy, or inherited-framebuffer
     * refresh failure without moving any established offset. */
    volatile LONG CddPresentEntryCount;
    volatile LONG CddPresentBltCount;
    volatile LONG CddPresentColorFillCount;
    volatile LONG CddPresentPacketAcceptedCount;
    volatile LONG CddPresentPacketExecutedCount;
    volatile LONG CddPresentFailureCount;
    volatile LONG CddPresentLastStatus;
    volatile LONG CddPresentDiagnosticRefreshCount;
    volatile LONG CddPresentDiagnosticRefreshStatus;
    volatile LONG CddPresentLastRejectReason;
    volatile LONG CddPresentLastFlags;
    volatile LONG CddPresentLastContextFlags;
    volatile LONG CddPresentLastSourceShape;
    volatile LONG CddPresentLastDestinationShape;
    volatile LONG CddPresentLastNumSrcAllocations;
    volatile LONG CddPresentLastNumDstAllocations;
    volatile LONG CddPresentLastSubRectCount;
    volatile LONG CddPresentLastMultipassOffset;
    /* v40 executor decision matrix.  Append-only: v39 and every frozen
     * crash-forensics offset above remain unchanged. */
    volatile LONG CddPresentExecuteStage;
    volatile LONG CddPresentExecuteRawStatus;
    volatile LONG CddPresentExecuteSourceState;
    volatile LONG CddPresentExecuteDestinationState;
    volatile LONG CddPresentExecuteSourceFormat;
    volatile LONG CddPresentExecuteDestinationFormat;
    volatile LONG CddPresentExecuteSourceWidth;
    volatile LONG CddPresentExecuteSourceHeight;
    volatile LONG CddPresentExecuteDestinationWidth;
    volatile LONG CddPresentExecuteDestinationHeight;
    volatile LONG CddPresentExecuteSourceRectWidth;
    volatile LONG CddPresentExecuteSourceRectHeight;
    volatile LONG CddPresentExecuteDestinationRectWidth;
    volatile LONG CddPresentExecuteDestinationRectHeight;
    volatile LONG CddPresentExecuteSourceResolveStatus;
    volatile LONG CddPresentExecuteDestinationResolveStatus;
    /* v41 direct-scanout bridge truth.  These are append-only after every
     * frozen crash-forensics field. */
    volatile LONG DisplayGetOrMapAttemptCount;
    volatile LONG DisplayGetOrMapLastStatus;
    volatile LONG DisplayGetOrMapLastStage;
    volatile LONG DisplayMapScanoutAttemptCount;
    volatile LONG DisplayMapScanoutLastStatus;
    volatile LONG DisplayMapScanoutLastStage;
    /* Compatibility telemetry for primary admission. Keep this tail
     * append-only: every v41 crash-forensics offset above is frozen. The
     * pointer aliases the authenticated AGBP mapping; individual primaries
     * own ordinary bitmap leases rather than a separate physical arena. */
    PVOID AllocationPrimaryArena;
    volatile LONG AllocationPrimaryArenaFaultMode;
    volatile LONG AllocationPrimaryArenaReserveCount;
    volatile LONG AllocationPrimaryArenaReleaseCount;
    volatile LONG AllocationPrimaryArenaFailureCount;
    volatile LONG AllocationPrimaryArenaLastStatus;
    /* Child-D0 ordering gate.  Append-only after the v41 and primary-arena
     * tails: it closes the PASSIVE display worker before panel power changes,
     * so deferred SetAddress slots can be coalesced without a stale replay. */
    volatile LONG DisplayPowerWakeTransition;
    /* Authenticated resource-15 GPU backing.  This tail remains mapped across
     * PnP Stop and firmware restart epochs; Remove releases it only after the
     * allocation/display/submission drain gate.  Bitmap operations are made
     * under DeviceLock and reserve one contiguous native-16K range per
     * allocation rather than one OS memory-manager request per leaf. */
    struct ntasi_agx_resource_range BackingPoolResource;
    struct agxw_backing_pool_v1 BackingPoolHeader;
    PVOID BackingPoolMapping;
    PUCHAR BackingPoolData;
    SIZE_T BackingPoolMappingLength;
    RTL_BITMAP BackingPoolBitmap;
    PULONG BackingPoolBitmapBuffer;
    ULONG BackingPoolPageCount;
    volatile LONG BackingPoolReady;
    volatile LONG BackingPoolLeaseCount;
    volatile LONG BackingPoolLeasedPages;
    volatile LONG BackingPoolHighWaterPages;
    volatile LONG BackingPoolLeaseFailures;
    /* Two adapter-lifetime mapping reservations replace thousands of
     * per-record reservations. Source aliases retain PFN identity only; a
     * Locked copy maps into one scratch slot and unmaps before publication or
     * DeviceLock release. CDD source/destination copies use both slots. */
    PVOID AllocationSourceAliasScratch[
        AGXW_SOURCE_ALIAS_SCRATCH_COUNT];
    ULONG AllocationSourceAliasScratchMask;
    /* Disjoint aliases for the fixed AGBP cache-class partition.  The legacy
     * BackingPoolMapping is header-only and BackingPoolData is the cached
     * lower half; this append-only tail preserves every frozen diagnostic
     * field and makes the noncached upper half explicit. */
    PUCHAR BackingPoolNonCachedData;
    SIZE_T BackingPoolCachedDataLength;
    SIZE_T BackingPoolNonCachedDataLength;
    /* v42: exact inherited-framebuffer compatibility-copy result.  This is
     * append-only after every frozen crash field and records the page/stage
     * that prevented an A408-rejection fallback from terminalizing the
     * accepted SetAddress generation. */
    volatile LONG DisplayCompatibilityCopyAttemptCount;
    volatile LONG DisplayCompatibilityCopySuccessCount;
    volatile LONG DisplayCompatibilityCopyLastStage;
    volatile LONG DisplayCompatibilityCopyLastStatus;
    volatile LONG DisplayCompatibilityCopyLastPageIndex;
    volatile LONG DisplayCompatibilityCopyLastPageState;
    volatile LONG DisplayCompatibilityCopyLastSource;
    volatile LONG DisplayCompatibilityCopyLastLength;
    /* v43: append-only SetRootPageTable resolver/backend/mapper boundary. */
    volatile LONG SetRootCalls;
    volatile LONG SetRootSuccesses;
    volatile LONG SetRootFailures;
    volatile LONG SetRootLastStage;
    volatile LONG SetRootLastDetail;
    volatile LONG SetRootContextLow;
    volatile LONG SetRootContextHigh;
    volatile LONG SetRootSegmentId;
    volatile LONG SetRootOffsetLow;
    volatile LONG SetRootOffsetHigh;
    volatile LONG SetRootNumEntries;
    volatile LONG SetRootVmId;
    volatile LONG SetRootProcessLow;
    volatile LONG SetRootProcessHigh;
    volatile LONG SetRootDesiredLow;
    volatile LONG SetRootDesiredHigh;
    volatile LONG SetRootCurrentLow;
    volatile LONG SetRootCurrentHigh;
    volatile LONG SetRootResolvedLow;
    volatile LONG SetRootResolvedHigh;
    volatile LONG SetRootHistoricalMatch;
    volatile LONG SetRootBackendResult;
    volatile LONG SetRootPlatformStatus;
    volatile LONG SetRootMapperStatus;
    /* v44: exact SetRoot wrapper family and owning device identity. */
    volatile LONG SetRootContextKind;
    volatile LONG SetRootDeviceLow;
    volatile LONG SetRootDeviceHigh;
    volatile LONG SetRootDeviceFlags;
    /* v45: why the display aperture resolver answered as it did for the CDD
     * blit source.  STATUS_NOT_FOUND alone cannot distinguish "VidMm never
     * mapped this allocation" from "it is mapped, in chunks the resolver
     * refused", and those two have completely different fixes. */
    volatile LONG CddSourceResolveAllocationPages;
    volatile LONG CddSourceResolveMappingMatches;
    volatile LONG CddSourceResolveMappedPages;
    volatile LONG CddSourceResolveBaseFound;
    volatile LONG CddSourceResolveBaseOffsetPages;
    volatile LONG CddSourceResolveBasePageCount;
    volatile LONG CddSourceResolveContiguousPages;
    volatile LONG CddSourceResolveRejectPartial;
    volatile LONG CddSourceResolveRejectAlign;
    volatile LONG CddSourceResolveRejectDiscontiguous;
    /* v45: the fallback validator collapses ~20 per-page predicates into one
     * STATUS_INVALID_DEVICE_STATE.  Name the page and the predicate. */
    volatile LONG CddFallbackFailPageIndex;
    volatile LONG CddFallbackFailPredicate;
    volatile LONG CddFallbackFailRecordState;
    /* v45: DxgkDdiPatch entry accounting.  Under GpuMmu there is no patch
     * list, so the resident CDD executor may never be reachable at all --
     * but nothing measured that, which left it looking like a live path. */
    volatile LONG CddPatchCallCount;
    volatile LONG CddPatchPagingCount;
    volatile LONG CddPatchRecordNullCount;
    volatile LONG CddPatchRejectCount;
    volatile LONG CddPatchPromotedCount;
    volatile LONG CddPatchLastPatchListLength;
    /* v46: the GPU-VA source route -- the only way to reach a CDD blit source
     * that dxgkrnl never put in a segment. */
    volatile LONG CddSourceVaLow;
    volatile LONG CddSourceVaHigh;
    volatile LONG CddDestinationVaLow;
    volatile LONG CddDestinationVaHigh;
    volatile LONG CddVaCopyAttempts;
    volatile LONG CddVaCopySuccesses;
    volatile LONG CddVaCopyLastStatus;
    volatile LONG CddVaCopyLastResult;
    volatile LONG CddVaCopyFailureVaLow;
    volatile LONG CddVaCopyFailureVaHigh;
    volatile LONG CddVaCopyRowsCopied;
    volatile LONG CddVaCopyBytesLow;
    /* v47: what the source actually CONTAINED.  The copy can succeed across the
     * whole surface and still deliver a black frame, and status alone cannot
     * say whether the source was empty or we read the wrong memory.  OR-ing
     * every byte we copy answers it: zero means the source really is blank. */
    volatile LONG CddVaCopyByteOr;
    volatile LONG CddVaCopyNonZeroPages;
    volatile LONG CddVaCopyPagesCopied;
    volatile LONG CddVaCopyFirstNonZeroOffset;
    /* v48: the stride actually used for each surface. width*4 and the
     * 128-byte-aligned variant differ by 64 bytes at 3024 wide, which is a
     * one-row-per-189-rows shear -- visible tearing, not a subtle artifact. */
    volatile LONG CddSourcePitch;
    volatile LONG CddDestinationPitch;
    /* v49: unconditional ISR accounting.
     *
     * Counted as the FIRST statement of AgxwInterruptRoutine, before every
     * guard, because the question these answer is "does an AIC line reach a
     * Windows driver on this machine AT ALL" -- and any guard in front of the
     * counter makes a zero unfalsifiable. AppleAgxGpu records isr_entries=0 on
     * AIC 1146 and AppleIsp has never seen 569 fire; the unified adapter had no
     * counter whatsoever, so it could not even join that evidence.
     *
     * IsrEntries == 0 after a boot with interrupts published proves the line is
     * not delivered. IsrEntries > 0 with IsrClaims == 0 proves it is delivered
     * but nothing recognises it. */
    volatile LONG IsrEntries;
    volatile LONG IsrClaims;
    volatile LONG IsrDisplayClaims;
    volatile LONG IsrMailboxMessages;
    /* How often a present had to re-copy the whole primary because the surface
     * is fallback-backed.  Zero means every scanout surface was natively
     * contiguous and the flip path is genuinely zero-copy; non-zero means it
     * is not, and says exactly how much. */
    volatile LONG DisplayFallbackResyncCount;
    volatile LONG DisplayFallbackResyncFailures;
    /* v51: scanout-donor adoption (appended at the tail so every pinned
     * crash-forensics offset above is unchanged; only the total size assert
     * moves).  Latch slots and generations are mutated only under DeviceLock
     * (AgxwMemoryLock); counters are interlocked. */
    AGXW_ADOPT_DONOR_LATCH AdoptDonorLatch[AGXW_ADOPT_LATCH_SLOTS];
    ULONG64 AllocationCreateGeneration; /* under DeviceLock */
    volatile LONG AdoptDonorLatchCount;
    volatile LONG AdoptDonorLatchOverwrites;
    volatile LONG AdoptSuccessCount;
    volatile LONG AdoptFailureCount;
    volatile LONG AdoptLastFailureReason;
    volatile LONG AdoptActiveCount;
    volatile LONG AdoptSeveredCount;
    volatile LONG AdoptDisplayReferences;
    volatile LONG AdoptDisplayReferenceFailures;
    volatile LONG AdoptCddTouchCount;
    /* Bounded latch of the physical pages most recently handed to the display
     * transport, refreshed by every successful display page-reference under
     * DeviceLock.  The diagnostics query maps and ORs these bytes on demand,
     * so the panel-source content check needs no per-frame work. */
    uint64_t DiagScanoutSamplePhysical[AGXW_DIAG_SCANOUT_SAMPLE_MAX];
    volatile LONG DiagScanoutSampleCount;
    volatile LONG DiagScanoutSampleCached;
    volatile LONG DiagScanoutSampleAdopted;
    volatile LONG DiagScanoutSampleGeneration;
    /* v52: last failed CreateAllocation request.  Written and sampled under
     * DeviceLock so status/stage/size/cache class describe one failure. */
    volatile LONG CreateAllocationFailureCount;
    volatile LONG CreateAllocationFailureStage;
    volatile LONG CreateAllocationFailureStatus;
    volatile LONG CreateAllocationFailureRequestedSizeLow;
    volatile LONG CreateAllocationFailureRequestedSizeHigh;
    volatile LONG CreateAllocationFailureCacheClass;
    /* v53 destroy accounting.  DestroyAllocationBusy counts outright refusals
     * (each one leaks a backing-pool lease permanently, because dxgkrnl does
     * not retry); Deferred counts allocations retired asynchronously instead;
     * Pending is the live deferred depth and Reaped the number reclaimed. */
    volatile LONG DestroyAllocationBusyCount;
    volatile LONG DestroyAllocationDeferredCount;
    volatile LONG DestroyAllocationPendingCount;
    volatile LONG DestroyAllocationReapedCount;
    /* v54 CDD blit source content sampling. */
    volatile LONG CddCopySourceByteOr;
    volatile LONG CddCopySourceNonZeroChunks;
    volatile LONG CddCopySourceChunks;
    volatile LONG CreateAllocationLastDdiFlags;
    /* Which site poisoned the display flip path (see AGXW_FLIP_POISON_*).
     * Once poisoned, every flip and the vsync control refuse, the VidPn source
     * is never shown again and the compositor never presents -- a black
     * desktop with no errors anywhere else. Knowing WHICH site fired is the
     * difference between a guess and a fix. */
    volatile LONG DisplayFlipPoisonReason;
    /* Terminal events from DCP that matched no pending present. Counted, not
     * fatal: see AgxwDisplayDrainOneCompletion. */
    volatile LONG DisplayUncorrelatedCompletions;
    /* Reclamation accounting. If dxgkrnl never asks us to destroy a dead
     * process's allocations, DestroyAllocationCalls stays far below the number
     * created and the leak is above us; if it matches but the pool does not
     * shrink, the leak is ours. */
    volatile LONG DestroyAllocationCalls;
    volatile LONG DestroyAllocationFreed;
    /* 0.1.426: the FLIP present path -- the one DWM actually uses -- had no
     * instrumentation at all.  Every rejection returned STATUS_INVALID_PARAMETER
     * or STATUS_GRAPHICS_CANNOTCOLORCONVERT from a 15-term predicate, so a
     * compositor that never reaches the screen looked identical to one that was
     * never called.  Entry counts the DDI, Ready counts the packets we accepted,
     * and LastRejectReason names WHICH gate refused (AGXW_FLIP_REJECT_*). */
    volatile LONG FlipPresentEntryCount;
    volatile LONG FlipPresentReadyCount;
    volatile LONG FlipPresentRejectCount;
    volatile LONG FlipPresentLastRejectReason;
    /* 0.1.431: WHICH interrupt is storming.  Measured 25,725 ISR entries/sec
     * with claims frozen at 224 and display_claims at 0 -- an interrupt is
     * asserted, we return FALSE, and it re-fires immediately, burning 22% CPU.
     * The ISR never recorded MessageNumber, so the source was unidentifiable.
     * Index 7 is the >=7 bucket. UnclaimedEntries counts every entry that
     * returned FALSE, so "stormed" and "handled" cannot be confused. */
    volatile LONG IsrMessageCounts[8];
    volatile LONG IsrLastMessage;
    volatile LONG IsrUnclaimedEntries;
    /* 0.1.432: WHICH gate makes the ISR abdicate.  msg0 accounts for 100% of a
     * 2.98M-entry storm and every one is unclaimed, so the mailbox-drain guard
     * is returning early on a condition that never clears.  Bitmask:
     * 1=msg!=0 2=no ring 4=!FirmwareBooted 8=!RtkitInitialized
     * 16=!AscCpuStarted 32=BootPolling 64=transition_active 128=Quiescing. */
    volatile LONG IsrLastGateMask;
    volatile LONG IsrGatedEntries;
    /* 0.1.434: which of the four AgxwCompletionPoisonAcceptedWork sites took
     * the firmware down, and with what NTSTATUS.  AGXW_POISON_SITE_*. */
    volatile LONG CompletionPoisonSite;
    volatile LONG CompletionPoisonStatus;
    /* 0.1.445: messages drained and discarded because the firmware is gone,
     * to stop a dead firmware storming the ISR at ~25k/s. Non-zero here means
     * the storm guard fired, i.e. the GPU died and we contained it. */
    volatile LONG IsrDeadFirmwareDiscards;
    volatile LONG IsrDeadFirmwarePad;
    /* What ntasi_agx_queue_can_destroy() refused on, at the last stage-3
     * refusal.  live_records != 0 means outcomes that were never taken. */
    volatile LONG QueueDestroyLiveRecords;
    volatile LONG QueueDestroyPreparedRecord;
    volatile LONG QueueDestroyPendingCommands;
    volatile LONG QueueDestroyPendingEvents;
    /* Submissions the scheduler rejected. The first failure is latched apart
     * from the last: the first explains the cause, later ones its fallout. */
    volatile LONG SubmitDiagDdiFailureCount;
    volatile LONG SubmitDiagDdiFirstFailureStage;
    volatile LONG SubmitDiagDdiFirstFailureStatus;
    volatile LONG SubmitDiagDdiLastSuccessEntry;
    /* First GPU VA that failed a submission-validation UAT walk, and which
     * walk rejected it (AGXW_SUBMIT_WALK_SITE_*). */
    volatile LONG SubmitDiagWalkFailSite;
    volatile LONG SubmitDiagWalkFailVm;
    volatile LONG SubmitDiagWalkFailVaLow;
    volatile LONG SubmitDiagWalkFailVaHigh;
    /* Declared-read-set ranges skipped because they are not mapped in the
     * submitting VM. Advisory: they cannot have been read by the GPU. */
    volatile LONG SubmitDiagAdvisoryUnmappedCount;
    volatile LONG SubmitDiagAdvisoryUnmappedPad;
    /* Bitmask of AGXW_CREATE_ALLOCATION_ENTRY_* predicates that have refused
     * a CreateAllocation at stage ENTRY. Accumulated, never overwritten. */
    volatile LONG CreateAllocationEntryReason;
    volatile LONG CreateAllocationEntryReasonPad;
    /* Source line of the FIRST site that cleared FirmwareBooted, and how many
     * times any site did. FirmwareBooted going false silently converts every
     * later CreateAllocation into STATUS_INVALID_PARAMETER, which the runtime
     * reads as "your arguments are wrong" and retries forever -- so knowing
     * WHICH path took the firmware down is the whole diagnosis. */
    volatile LONG FirmwareDownFirstSite;
    volatile LONG FirmwareDownCount;
    /* Event-channel drains deferred because the channel was not published
     * yet. Streak resets on the first successful drain; only an unbroken
     * streak past AGXW_COMPLETION_NOT_READY_LIMIT still poisons. */
    volatile LONG CompletionDrainNotReadyCount;
    volatile LONG CompletionDrainNotReadyStreak;
    /* The drain status that retired the firmware at the mailbox worker. */
    volatile LONG MailboxDrainFailStatus;
    volatile LONG MailboxDrainFailPad;
    /* Multi-plane overlay: did the runtime ever ask, and did we accept?
     * MpoSetAddressCount > 0 is the proof that DWM is finally flipping. */
    volatile LONG MpoCapsQueryCount;
    volatile LONG MpoCheckCount;
    volatile LONG MpoCheckSupportedCount;
    volatile LONG MpoCheckLastReject;
    volatile LONG MpoSetAddressCount;
    volatile LONG MpoPad;
    /* Flips queued to re-present the primary after a blt present, and the two
     * reasons one was skipped. Queued > 0 with a live panel is the desktop. */
    volatile LONG DisplayBltFlipQueuedCount;
    volatile LONG DisplayBltFlipNoSlotCount;
    volatile LONG DisplayBltFlipRefusedCount;
    volatile LONG DisplayBltFlipPad;
    /* Submit drain gate.  Stop must not tear the adapter down underneath a
     * submit that is already running. */
    volatile LONG SubmitStopping;
    volatile LONG SubmitInFlight;
    /* Submits still running when the drain gave up; nonzero means the wait
     * timed out and the teardown proceeded anyway. */
    /* v66 alias-vs-mirror evidence for the display fallback copy. */
    volatile LONG AliasByteOr;
    volatile LONG AliasPagesSampled;
    volatile LONG AliasPagesNonZero;
    volatile LONG AliasRefreshOk;
    volatile LONG AliasRefreshSkippedDirty;
    volatile LONG AliasRefreshFailed;
    volatile LONG AliasMirrorByteOr;
    volatile LONG AliasDiagPad;
    /* Identity of the allocation the last flip named.  Kept at the adapter
     * TAIL: agxw_set_address_trace sits ahead of pinned crash-forensics
     * offsets and cannot grow in place. */
    volatile LONG FlipAllocWidth;
    volatile LONG FlipAllocHeight;
    volatile LONG FlipAllocFormat;
    volatile LONG FlipAllocSizeLow;
    volatile LONG FlipAllocSizeHigh;
    volatile LONG FlipAllocShadowPages;
    /* ISR entries claimed across a transient gate rather than handed back
     * unowned; see the claim rationale in AgxwInterruptRoutine. */
    volatile LONG IsrGatedClaims;
    volatile LONG IsrGatedClaimsPad;
    /* Latched from the mapped scanout surface: 1 when DCP is scanning AGBP
     * fallback backing rather than the allocation's aperture pages. */
    volatile LONG DisplayScanoutFallbackBacked;
    volatile LONG DisplayScanoutFallbackBackedPad;
    /* Which VMs can translate the CDD blit's source VA, and which of those
     * actually hold pixels.  Names the address space the compositor wrote. */
    volatile LONG CddVmSweepCount;
    volatile LONG CddVmTranslateMask;
    volatile LONG CddVmContentMask;
    volatile LONG CddVmSweepUsedVm;
    /* Full-frame framebuffer copies skipped because DCP was already scanning
     * the allocation's own pages. */
    volatile LONG DisplayCompatCopySkippedCount;
    volatile LONG DisplayCompatCopySkippedPad;
    volatile LONG DisplayTestPatternCount;
    volatile LONG DisplayTestPatternPad;
    volatile LONG SubmitDrainRemaining;
    volatile LONG SubmitDrainPad;
    /* WDDM 2.1 delta. Each of these is entered only by a revision the driver
     * could not previously declare, so a zero here separates "0x6003 was
     * rejected and we are running the old surface" from "0x6003 loaded and
     * the OS simply never used that DDI". PostPresent is expected only when a
     * type-10 completion requests it; this driver deliberately leaves
     * PostPresentNeeded clear. */
    volatile LONG MpoPostPresentCount;
    volatile LONG MpoPostPresentRejectCount;
    volatile LONG ControlModeBehaviorCount;
    volatile LONG ControlModeBehaviorLastRequest;
    volatile LONG UpdateMonitorLinkInfoCount;
    volatile LONG UpdateMonitorLinkInfoRejectCount;
    volatile LONG ValidateUpdateAllocPropertyCount;
    volatile LONG ValidateUpdateAllocPropertyRejectCount;
    /* Devnode driver-key knobs, snapshotted once at PASSIVE_LEVEL.
     *
     * ZwQueryValueKey is a PASSIVE_LEVEL-only call into pageable registry
     * code, and these knobs were being read from paths that raise: the vsync
     * arm (DxgkDdiControlInterrupt runs at DISPATCH_LEVEL) and the per-frame
     * framebuffer copy.  Driver Verifier caught it as DRIVER_VERIFIER_DETECTED
     * _VIOLATION (0xC4) inside DifZwQueryValueKeyWrapper with
     * AgxwReadDriverKeyDword+0x9c as the caller, roughly twenty seconds into a
     * GPU-active boot.  Reading them once and caching keeps the knobs without
     * putting a registry transaction on a display hot path. */
    /* First failing TPC rollback, so an adapter that died of a leaked
     * reservation says which step leaked it. */
    /* Stage 5 eviction transfer accounting. */
    /* Newest blt-driven flip that found no free slot, re-queued by the flip
     * worker so an idle desktop still lands its final frame. */
    HANDLE volatile DisplayBltFlipPendingAllocation;
    volatile LONG64 DisplayBltFlipPendingAddress;
    volatile LONG DisplayBltFlipRequeueCount;
    volatile LONG DisplayBltFlipRequeuePad;
    /* Pages served from contiguous system memory because the carveout's cached
     * zone was exhausted. */
    /* Elastic backing blocks, keyed by their mapped CpuAddress. */
    LIST_ENTRY BackingPoolElasticList;
    volatile LONG BackingPoolCachedSpillCount;
    volatile LONG BackingPoolCachedSpillPad;
    volatile LONG BackingPoolElasticPages;
    volatile LONG BackingPoolElasticFailures;
    volatile LONG PagingTransferCount;
    volatile LONG PagingTransferLastStatus;
    volatile LONG64 PagingTransferBytes;
    volatile LONG QueueTpcRollbackStatus;
    volatile LONG QueueTpcRollbackVmResult;
    volatile LONG TunablesLoaded;
    volatile LONG TunableSuppressVsync;
    volatile LONG TunableDisableCopyElision;
    volatile LONG TunableFrameBufferTestPattern;
    /* Which branch of AgxwMemorySourceAliasMapLocked returned NULL.  Appended
     * at the tail: AGXW_ADAPTER has pinned crash-forensics offsets. */
    volatile LONG AliasMapNullNoMdl;
    volatile LONG AliasMapNullSlotBusy;
    volatile LONG CddFallbackRowBadParam;
    volatile LONG CddFallbackRowBadAddress;
    volatile LONG AliasMapNullMapFailed;
    volatile LONG AliasMapFailByteCount;
    volatile LONG AliasMapFailByteOffset;
    /* v73: cross-generation scanout coverage accumulators.  The 64-slot
     * latch above can only ever see a fraction of the primary in one shot,
     * and the latch array cannot grow -- the crash-forensics offsets below
     * it are pinned.  Instead the latch rotates its phase by generation and
     * each diagnostics query folds its slice in here, so the union widens
     * with every present.  Only once AccumGenerations exceeds the latch
     * stride has the whole surface been covered. */
    volatile LONG DiagScanoutAccumOr;
    volatile LONG DiagScanoutAccumNonzero;
    volatile LONG DiagScanoutAccumPages;
    volatile LONG DiagScanoutAccumGenerations;
    volatile LONG DiagScanoutAccumLastGeneration;
    LONG DiagScanoutAccumPad;

    /* v73: the FULL scanout page list, retained so a diagnostics query can
     * OR the entire primary rather than a sample of it.
     *
     * The 64-slot latch above cannot answer "is the scanned-out primary
     * black?".  It covers 63 of ~1500 pages, and rotating its phase per
     * generation does not help: the flip chain is double-buffered, so each
     * primary is mapped ONCE and then flipped repeatedly (measured
     * DISPLAY_SCANOUT maps=2 against presents=27/27).  Two latches is all
     * there will ever be, so 4% coverage is that sampler's permanent
     * ceiling -- against content already proven sparse, a zero from it means
     * nothing.
     *
     * The array is pool-allocated and reached through this pointer because
     * the crash-forensics offsets above are pinned and cannot absorb a
     * ~12 KiB inline array. */
    /* Sticky: recovery from a GPU timeout failed and the adapter is dead.
     * Set instead of failing DxgkDdiRestartFromTimeout, which would bugcheck
     * 0x116 and take the machine down over one dead adapter. */
    volatile LONG AdapterWedged;
    LONG AdapterWedgedPad;

    /* Physical address of the firmware's fw_status page, LATCHED when initdata
     * is published rather than computed on demand.
     *
     * It must be latched: the diagnostics capture runs during TDR recovery,
     * and recovery's RTKit quiesce clears InitdataPublished BEFORE the capture
     * -- so computing the address from live state on that path always yields
     * nothing (measured: reason code 2, !InitdataPublished). Latching at
     * publish time is the only way the address survives to where it is
     * actually needed: reading firmware progress from the hypervisor while the
     * adapter is wedged. */
    uint64_t FirmwareStatusPhysicalLatched;

    /* KICKFW doorbell telemetry -- see the contract comment on
     * kick_send_attempts. The doorbell path had no counters at all. */
    volatile LONG KickSendAttempts;
    volatile LONG KickSendTimeouts;
    volatile LONG KickSendFailures;
    volatile LONG KickSendNotReady;

    PVOID DiagScanoutFullPages;
    volatile LONG DiagScanoutFullCount;
    volatile LONG DiagScanoutFullCapacity;

    /* What the TDR render capture actually aimed at, and what it had to aim
     * into.  The blob already carried the LAST render's fragment work DVA,
     * but that field keeps being overwritten by later renders, so it is not
     * evidence about the capture.  These two are written by the capture
     * itself, at the moment it runs. */
    volatile LONG SubmitRenderTdrFragmentWorkDvaLow;
    volatile LONG SubmitRenderTdrFragmentWorkDvaHigh;
    volatile LONG SubmitRenderTdrRetainedBackingCount;

    /* Shape of the CDD source-shadow provisioning gap: how many pages share
     * the failure that stopped the readiness scan, the last such page, and
     * how many were scanned.  The first-bad-page index alone cannot separate
     * a few stragglers from an unprovisioned tail. */
    volatile LONG CddFallbackFailLikeCount;
    volatile LONG CddFallbackFailLastPage;
    volatile LONG CddFallbackScannedPages;

    /* Outstanding scheduler fences at ResetFromTimeout ENTRY -- see
     * AgxwCaptureTimeoutFenceCensus. */
    volatile LONG TdrFenceCensusOutstanding;
    volatile LONG TdrFenceCensusNotifyInProgress;
    volatile LONG TdrFenceCensusOldestSlot;
    volatile LONG TdrFenceCensusOldestFence;
    volatile LONG TdrFenceCensusOldestQueue;
    volatile LONG TdrFenceCensusOldestTokenLow;
    volatile LONG TdrFenceCensusOldestTokenHigh;

    /* Legacy (paging/present) scheduler-notification ring.  Paging fences are
     * reported through this ring, NOT through the completion store's fence
     * owners, so they are invisible to the fence census above. */
    volatile LONG LegacyNotifyEnqueued;
    volatile LONG LegacyNotifyRefused;
    volatile LONG TdrLegacyNotifyDepth;
    volatile LONG TdrLegacyNotifyHeadFence;

    /* Preemption is the last completion path dxgkrnl can wait on that is not
     * a DMA fence.  AgxwPreemptCommand must answer SUCCESS even when it cannot
     * enqueue, so a refusal is invisible without this. */
    volatile LONG PreemptCommandCount;
    volatile LONG PreemptLastFence;
    volatile LONG PreemptEnqueueRefused;
    volatile LONG TdrPreemptDepth;
    volatile LONG TdrPreemptHeadFence;
    volatile LONG QueryEngineStatusCount;
    volatile LONG QueryEngineStatusLastResponsive;
    volatile LONG QueryCurrentFenceCount;
    volatile LONG QueryCurrentFenceLast;
    volatile LONG CompletionFaultReports;
    volatile LONG CompletionFirstFaultFence;
    volatile LONG CompletionFirstFaultReason;
    /* Packet shapes this driver did not recognise.  Formerly each of these
     * was reported to dxgkrnl as a DMA fault, i.e. a mandatory adapter reset;
     * they are now completed and counted instead. */
    volatile LONG PagingUnexpectedNodeCount;
    volatile LONG PagingUnexpectedNodeLast;
    volatile LONG PagingUnexpectedEngineLast;
    volatile LONG LegacyUnexpectedShapeCount;
    volatile LONG LegacyUnexpectedShapeFlags;
    volatile LONG LegacyUnexpectedShapeFence;
    /* Nonpaging resubmissions executed rather than faulted (the ABI counter
     * name is retained), plus the two deliberate fail-closed fault sites. */
    volatile LONG ResubmissionCompletedCount;
    volatile LONG ResubmissionLastFence;
    volatile LONG WriteSetFaultCount;
    volatile LONG GateFaultCount;
    volatile LONG WriteSetFaultLastFlags;
    /* DxgkDdiSetVidPnSourceVisibility census -- see the DDI for why. */
    volatile LONG VidPnVisibilityOnCount;
    volatile LONG VidPnVisibilityOffCount;
    volatile LONG VidPnVisibilityLast;
    volatile LONG VidPnVisibilityLastSource;
    /* Vsync-driven refresh of a fallback-backed scanout surface. */
    PVOID volatile DisplayResyncAllocation;
    /* The primary address that goes with DisplayResyncAllocation.  Captured
     * from the same DxgkDdiSetVidPnSourceAddress call, so the pair is always
     * self-consistent.  DisplayFlipDisplayedAddress cannot serve here: it is
     * seeded at publication from Display.PostDisplayInfo.PhysicAddress (the
     * POST framebuffer Mu hands over) and thereafter only updated by a present
     * completion, so on a desktop that never presents it stays 0 and the
     * resync bails with reason 4. */
    volatile LONG64 DisplayResyncAddress;
    volatile LONG DisplayResyncFlipQueuedCount;
    volatile LONG DisplayResyncBailReason;
    volatile LONG DisplayResyncWorkQueued;
    WORK_QUEUE_ITEM DisplayResyncWorkItem;

    /* --- Appended at the TAIL on purpose ---------------------------------
     * Everything the crash decoder anchors on sits above and must not move,
     * so the runtime diagnostics gate goes here and nowhere else.
     *
     * TunableDiagnosticsLevel is one of the AGXW_DIAG_LEVEL_* values, read
     * once from AgxwDiagnosticsLevel at StartDevice and seeded OFF in
     * AgxwAddDevice so the window before the snapshot is quiet. The submit
     * hot path tests it with a plain
     * volatile load -- never a registry hit.
     *
     * SubmitDiagNotCapturedSeeded is the one-shot latch for stamping the
     * capture-owned adapter ranges with AGXW_DIAG_NOT_CAPTURED, so a gated
     * boot's dump says "not measured" instead of "measured zero" without
     * paying for the stamp on every submission. */
    volatile LONG TunableDiagnosticsLevel;
    volatile LONG SubmitDiagNotCapturedSeeded;

    /* --- Batched source-alias mapping, also appended at the TAIL ---------
     * One adapter-lifetime reservation of AGXW_SOURCE_ALIAS_BATCH_PAGES
     * native pages, plus the two scratch MDLs that describe a run of source
     * and backing pages as a single object.  The reservation is taken by
     * StartDevice alongside the two single-page windows, because reserving
     * system PTEs from an arbitrary runtime path would make allocation
     * behavior depend on transient system-PTE pressure. Failing to get the
     * startup reservation is not fatal; it leaves the slower per-page path.
     *
     * There is no separate busy flag: the batched window is slot
     * AGXW_SOURCE_ALIAS_BATCH_SLOT of the existing
     * AllocationSourceAliasScratchMask, so it inherits the one exclusion
     * invariant, and every teardown gate that already refuses on a non-zero
     * mask covers it unchanged.
     *
     * The counters exist because the per-page path is still reachable (a run
     * that fails its shape predicates, or a provisioning failure), and
     * "the fix silently stopped applying" must be readable from a dump rather
     * than inferred from an IPI rate. */
    PVOID AllocationSourceAliasBatchScratch;
    PMDL AllocationSourceAliasBatchMdl;
    PMDL AllocationSourceAliasBatchBackingMdl;
    SIZE_T AllocationSourceAliasBatchMdlBytes;
    ULONG AllocationSourceAliasBatchPageCapacity;
    volatile LONG AllocationSourceAliasBatchMaps;
    volatile LONG AllocationSourceAliasBatchMappedPages;
    volatile LONG AllocationSourceAliasBatchPerPageCopies;
    volatile LONG AllocationSourceAliasBatchProvisionFailures;
    volatile LONG AllocationSourceAliasBatchMapFailures;
    volatile LONG AllocationSourceAliasBatchLargestRun;

    /* --- v89 flip-gate discriminators, appended at the TAIL --------------
     * MpoCheck21Count / MpoSetAddress21Count count entries into the BASE
     * (WDDM 2.1-visible) MPO DDI revision only; the shared v64 counters
     * (MpoCheckCount / MpoSetAddressCount) keep counting every revision, so
     * the pair separates "the 2.1 slots opened the gate" from "a rev-2/rev-3 slot
     * did".  DisplayScanoutLastStride latches the byte pitch most recently
     * handed to DCP MapScanout -- the pitch the panel actually scans. */
    volatile LONG MpoCheck21Count;
    volatile LONG MpoSetAddress21Count;
    volatile LONG DisplayScanoutLastStride;
    volatile LONG MpoDiag21Pad;

    /* --- v90 MPO interrupt-control evidence, at the TAIL ----------------
     * TunableMpoAllowFlip is retained only for crash-layout compatibility;
     * v101 removed that obsolete policy gate after adding exact type-7/type-10
     * retirement.  The ControlInterrupt latches record what dxgkrnl asked
     * interrupt, so a wedge dump SHOWS whether the vsync source was disarmed
     * (VsyncDisableCount grew) or an unsupported type was requested
     * (RefusedCount grew, LastType names it) before the machine went quiet. */
    volatile LONG TunableMpoAllowFlip;
    volatile LONG ControlInterruptLastType;
    volatile LONG ControlInterruptLastEnable;
    volatile LONG ControlInterruptRefusedCount;
    volatile LONG ControlInterruptVsyncDisableCount;
    volatile LONG ControlInterruptPad;

    /* --- v91 CDD alias-map failure identity, at the TAIL ----------------
     * WHERE (page index) and WHO (call site, AGXW_CDD_ALIAS_SITE_*) last saw
     * AgxwMemorySourceAliasMapLocked return NULL on the CDD present path.
     * The ALIAS_MAP_NULL cause counters (v72) say WHY; these say WHERE, which
     * separates "same page every time" (per-MDL state) from "moves with load"
     * (transient contention).  -1 = never. */
    volatile LONG CddAliasMapFailPage;
    volatile LONG CddAliasMapFailSite;

    /* --- v92 CreateAllocation scanout-candidate census, at the TAIL ------
     * The KMD-side fingerprint of the user-mode composition-surface EXPORT
     * fix.  DirectFlip of DWM's own surface needs that surface created
     * SHAREABLE (a resource-backed BO the winsys can export as an NT handle);
     * while the honeykrisp winsys refuses that export, DWM's full-screen
     * surfaces arrive here VM-private and every count below stays flat.  A
     * "scanout candidate" is a SHAREABLE create of at least
     * AGXW_SCANOUT_CANDIDATE_MIN_BYTES -- a full-screen composition surface,
     * not a small shared texture.  See the v92 block in core/agxw_contract.h
     * for how these read against FLIP_PRESENT / CDD_PRESENT to pin the
     * refusing layer on one boot. */
    volatile LONG CreateShareableCount;
    volatile LONG CreateScanoutCandidateCount;
    volatile LONG CreateScanoutDonorCount;
    volatile LONG CreateAdoptContentCount;
    volatile LONG CreatePrimaryCount;
    volatile LONG CreateScanoutCensusPad;

    /* --- v93: the fourth alias-map NULL cause, at the TAIL ---------------
     * An alias MDL that exists but was never bound (MDL_PAGES_LOCKED clear;
     * only AgxwMemorySourceAliasBind sets it).  This was the one uncounted
     * branch of AgxwMemorySourceAliasMapLocked, and 0.1.601 measured it as
     * the live 0xC000009A cause (ALIAS_MAP_FAIL_AT site=4 page=468 with all
     * three counted causes at zero). */
    volatile LONG AliasMapNullUnbound;
    volatile LONG AliasMapNullUnboundPad;

    /* --- v94 adoption-chain discriminators, at the TAIL ------------------
     * CreateScanoutDonorAttemptCount / CreateAdoptAttemptCount count creates
     * whose UMD blob CARRIES the SCANOUT_DONOR / ADOPT_EXISTING bit at entry,
     * before any validation -- against the v92 census (successes) they
     * separate "the UMD never emits the bit" (attempts 0) from "the UMD emits
     * it and the KMD refuses" (attempts > successes; CREATE_ALLOCATION_FAILURE
     * then names the stage).  BackingPoolSpillReserveRefusals counts cached
     * spill requests that found a run ONLY inside the donor reserve and were
     * sent to the elastic path instead -- the running cost of the reserve. */
    volatile LONG CreateScanoutDonorAttemptCount;
    volatile LONG CreateAdoptAttemptCount;
    volatile LONG BackingPoolSpillReserveRefusals;
    volatile LONG AdoptDiscriminatorPad;

    /* --- displayed retirement cookie and pending DCP PA, at the TAIL -----
     * DisplayFlipReportedScanoutPa mirrors the completed PrimaryAddress for
     * diagnostics.  CRTC_VSYNC reports that exact effective segment address
     * through DisplayFlipDisplayedAddress so dxgkrnl can match and retire the
     * flip.  DisplayPendingScanoutBasePa separately records DCP's CPU physical
     * backing page for scanout correlation only; it is not a WDDM cookie. */
    volatile LONG64 DisplayFlipReportedScanoutPa;
    volatile LONG64 DisplayPendingScanoutBasePa;

    /* --- v95 fullscreen render/scanout identity, at the TAIL -------------
     * A one-boot discriminator for the black direct-flip primary: latch the
     * desktop-sized PBE target and its translated physical page, and publish
     * the current scanout reference kind next to it. */
    volatile LONG DisplayScanoutReferenceKind;
    volatile LONG FullscreenRenderCount;
    volatile LONG FullscreenRenderGeneration;
    volatile LONG FullscreenRenderWidth;
    volatile LONG FullscreenRenderHeight;
    volatile LONG FullscreenRenderTargetDvaLow;
    volatile LONG FullscreenRenderTargetDvaHigh;
    volatile LONG FullscreenRenderTargetPaLow;
    volatile LONG FullscreenRenderTargetPaHigh;
    volatile LONG FullscreenRenderTargetWalkStatus;

    /* --- v96 early desktop identity rings, at the TAIL ------------------
     * Preserve every full-screen PBE target and every accepted/presented
     * scanout allocation through the first DWM stall or firmware TDR. */
    volatile LONG FullscreenRenderEventCount;
    LONG FullscreenRenderEventPad;
    struct agxw_fullscreen_render_event FullscreenRenderEvents[
        AGXW_SCANOUT_EVENT_RING_COUNT];
    volatile LONG ScanoutEventCount;
    LONG ScanoutEventPad;
    struct agxw_scanout_event ScanoutEvents[
        AGXW_SCANOUT_EVENT_RING_COUNT];

    /* --- v97 completed scanout-write sample, at the TAIL ---------------
     * Capture-only and allocation-local: 64 noncached bytes per native page
     * after a successful GPU terminal, before optional VidMm copy-out. */
    volatile LONG ScanoutWritebackSamplePages;
    volatile LONG ScanoutWritebackNonzeroPages;
    volatile LONG ScanoutWritebackByteOr;
    volatile LONG ScanoutWritebackLastPageOr;

    /* The executive timer callback runs as a DPC.  DxgkCbSynchronizeExecution
     * is documented as callable at DISPATCH_LEVEL, but it can wait for the
     * interrupt synchronization boundary.  At a sustained 60 Hz that
     * eventually attempted a thread switch from the timer DPC (bugcheck B8).
     * Transfer one rundown reference to this PASSIVE worker instead. */
    WORK_QUEUE_ITEM DisplayVsyncWorkItem;
    volatile LONG DisplayVsyncWorkQueued;

    /* dxgkrnl's interrupt synchronization lock is shared by the real ISR,
     * render-completion notifications, synthetic VSync and mailbox polling.
     * Admit only one retryable PASSIVE producer with a nonblocking interlocked
     * gate plus the fast-mutex APC envelope live-proved by 0.1.631.  The
     * mandatory DISPATCH-level idle-preemption response calls the documented
     * dxgkrnl synchronization primitive directly; it cannot be deferred behind
     * this driver gate.  A blocking wait can invert against a scheduler lock
     * already held by the
     * caller, while the fast mutex's APC envelope is required by the live
     * ARM64 synchronize/queue path. Every producer retries after BUSY. The ISR
     * never takes this gate. */
    volatile LONG DxgkInterruptSynchronizeOwner;
    FAST_MUTEX DxgkInterruptSynchronizeMutex;

    /* --- v98 synchronous idle-preemption decision, at the TAIL -------- */
    volatile LONG PreemptImmediateAttempts;
    volatile LONG PreemptImmediateCanAcknowledge;
    volatile LONG PreemptImmediateIrql;
    volatile LONG PreemptImmediateAccepted;
    volatile LONG PreemptImmediatePublishing;
    volatile LONG PreemptImmediateLegacyDepth;
    volatile LONG PreemptImmediateDrainBusy;
    volatile LONG PreemptImmediateSyncAttempts;
    volatile LONG PreemptImmediateSyncStatus;
    volatile LONG PreemptImmediateCallbackResult;
    volatile LONG PreemptImmediateNotified;
    volatile LONG PreemptImmediatePopFailures;
    volatile LONG PreemptDeferredAttempts;
    volatile LONG PreemptDeferredCanAcknowledge;
    volatile LONG PreemptDeferredSyncStatus;
    volatile LONG PreemptDeferredSuccesses;

    /* --- v99 retryable post-notify cleanup, at the TAIL -------------- */
    volatile LONG CompletionPostNotifyMarked;
    volatile LONG CompletionPostNotifyResumeAttempts;
    volatile LONG CompletionPostNotifyRetireFailures;
    volatile LONG CompletionPostNotifyRetireStatus;

    /* Lock-free preempt-wake hint, at the TAIL.  The queue protected by
     * LegacySchedulerLock remains authoritative; this only keeps ordinary
     * submission/completion gate transitions off that spin lock. */
    volatile LONG PreemptNotificationWakePending;

    /* --- v100 D3D12 placement-fence dependency queue, at the TAIL -------
     * D3D12 gives the UMD raw CurrentValue/MonitoredValue GPU placements, not
     * a D3DKMT synchronization-object handle.  A v4 normal submit can therefore
     * be accepted by SubmitCommandVirtual while its wait prefix is unsatisfied,
     * then published from the existing PASSIVE completion pump once every
     * CurrentValue has reached the requested value.  The per-context links
     * below AGXW_CONTEXT preserve FIFO order; this adapter list owns record
     * lifetime and lets stop/remove prove that no deferred DMA remains. */
    KSPIN_LOCK FenceDependencyLock;
    LIST_ENTRY FenceDependencyList;
    volatile LONG FenceDependencyPendingCount;
    volatile LONG FenceDependencyPumpGeneration;
    volatile LONG FenceDependencyPumpCount;
    volatile LONG FenceDependencyReadyCount;
    volatile LONG FenceDependencyWaitCount;
    volatile LONG FenceDependencyFaultCount;

    /* --- v101 one-plane MPO retirement, at the TAIL -------------------
     * WDDM completes base MPO with interrupt type 7 and MPO3 with type 10.
     * The per-slot sidecar travels with the exact physical flip; Pending is
     * the one DCP transaction awaiting an asynchronous completion, and Active
     * is a seqlock-published snapshot used by periodic type-7 VSync. */
    AGXW_DISPLAY_MPO_STATE DisplayMpoFlipStates[
        AGXW_DISPLAY_FLIP_SLOT_COUNT];
    AGXW_DISPLAY_MPO_STATE DisplayPendingMpoState;
    AGXW_DISPLAY_MPO_STATE DisplayActiveMpoState;
    volatile LONG DisplayMpoActiveWriter;
    volatile LONG DisplayMpoActiveSequence;
    volatile LONG DisplayVsyncLegacyEnabled;
    volatile LONG DisplayVsyncMpoEnabled;
    volatile LONG DisplayVsyncMpo2Enabled;
    volatile LONG DisplayMpo3CompletionPending;
    volatile LONG DisplayMpoTypedNotifyCount;
    volatile LONG DisplayMpoTypedNotifyFailureCount;
    volatile LONG64 DisplayMpo3PendingPresentId;

    /* --- v106 vsync retirement evidence, appended at the TAIL ------------
     * dxgkrnl subscribes to the three vsync interrupt types independently and
     * retires a flip only through the type that names it: a legacy
     * SetVidPnSourceAddress flip by CrtcVsync.PhysicalAddress, an MPO3 flip by
     * PresentId.  Which type the worker actually published was previously
     * unreadable from a dump, so a driver that ticked 88,157 times without
     * ever naming a retired buffer looked identical to a healthy one.
     *
     * Count each published type separately, and latch the address the legacy
     * payload carried.  A boot where LegacyCount stays zero while dxgkrnl's
     * last ControlInterrupt was type 3 is the failure this build exists to
     * remove; a boot where LegacyCount climbs but LastReportedAddress never
     * matches the pending flip cookie is the next, different bug. */
    volatile LONG64 DisplayVsyncNotifyLegacyCount;
    volatile LONG64 DisplayVsyncNotifyMpoCount;
    volatile LONG64 DisplayVsyncNotifyMpo2Count;
    volatile LONG64 DisplayVsyncLastReportedAddress;

    /* --- v107 submit-stage partition, appended at the TAIL ---------------
     * SUBMIT_PERF ticks is QPC wall-clock over the whole DDI, so a blocking
     * KeDelayExecutionThread is indistinguishable in it from real CPU work.
     * Count the flush stage and the two sleep loops separately. */
    volatile LONG64 SubmitPerfReadSetFlushTicks;
    volatile LONG64 SubmitPerfReadSetFlushRuns;
    volatile LONG64 SubmitPerfReadSetFlushPages;
    volatile LONG64 SubmitPerfReadSetFlushFallbackPages;
    volatile LONG64 SubmitPerfBarrierWaitTicks;
    volatile LONG64 SubmitPerfBarrierWaitSleeps;
    volatile LONG64 SubmitPerfTransportWaitTicks;
    volatile LONG64 SubmitPerfTransportWaitSleeps;

    /* --- v107 first-frame publication gate --------------------------------
     * Held counts flips deferred because the named primary had never held a
     * completed GPU write while a good frame was already on the panel; Forced
     * counts the bounded escape that publishes anyway, so a legitimately black
     * primary (lock screen, blanked desktop) can never wedge the panel. */
    volatile LONG64 DisplayFirstFrameHeldCount;
    volatile LONG64 DisplayFirstFrameForcedCount;
    volatile LONG DisplayFirstFrameHoldPasses;

    /* --- address-set flags per flip slot, appended at the TAIL ------------
     * Kept out of AGXW_DISPLAY_FLIP_SLOT for the same reason
     * DisplayMpoFlipStates is: the slot array is embedded in this adapter, so
     * growing the slot moves every crash-decoder anchor after it.
     *
     * The flags used to be validated and then dropped, which erased the only
     * distinction that matters for a never-written primary -- whether dxgkrnl
     * PROMISED pixels. FlipImmediate and FlipOnNextVSync follow a present, so
     * the buffer holds composed content. ModeChange, SharedPrimaryTransition
     * and IndependentFlipExclusive are ownership transitions that promise
     * nothing: dxgkrnl programs the source address for a desktop that never
     * presented. Measured FLIP_PRESENT ready=235 against DISPLAY_SCANOUT
     * presents=317, so a large share of physical flips have no present at
     * all. */
    ULONG DisplayFlipSlotSetAddressFlags[AGXW_DISPLAY_FLIP_SLOT_COUNT];

    /* --- scanout seeding, appended at the TAIL ---------------------------
     * A second MDL window so a seed can hold the source and destination
     * mapped at once; the destination reuses SubmitDirectFlushMdl, which is
     * idle whenever the display worker runs. */
    PMDL DisplaySeedSourceMdl;
    SIZE_T DisplaySeedSourceMdlBytes;
    volatile LONG64 DisplaySeedCount;
    volatile LONG64 DisplaySeedPages;
    volatile LONG64 DisplaySeedFailureCount;
    /* AgxwDisplaySeedPolicy: 0 (absent, shipped default) keeps the bounded
     * hold; 1 seeds a never-written primary from the displayed image before
     * publishing it.
     *
     * A knob rather than a behaviour because its necessity is itself evidence.
     * A production miniport does not seed anything: it programs the scanout
     * address when told to, and the OS does not ask it to display an
     * uncomposed buffer. If seeding removes the blank, the buffer really was
     * uncomposed and we are being asked to show it, which is a modelling
     * difference worth chasing. If it does not, the composition is landing in
     * the other storage domain -- the hazard Memory.c already documents from
     * 0.1.615, where resolving through the VidMm alias copied zero bytes over
     * completed GPU output -- and the fix is a resolution bug, not a copy. */
    volatile LONG TunableDisplaySeedPolicy;

    /* --- preallocated submit scratch, appended at the TAIL ---------------
     * Every submission allocated five pool buffers totalling roughly 210 KiB
     * (a 64 KiB command buffer plus the preflight, memory-plan, transaction
     * and publication structures), had the allocator zero all of it, then
     * freed all of it. That is five ExAllocatePool2 and five ExFreePoolWithTag
     * per submit, on the DDI thread, at whatever rate the compositor and
     * applications submit.
     *
     * One set is preallocated at StartDevice and claimed with a CAS. The
     * claim is not a lock: a second concurrent submission simply falls back to
     * the old pool path, so nothing serializes and the slow path stays exactly
     * as it was. The buffers are reused rather than reallocated, so the claim
     * zeroes what the allocator used to zero. */
    PVOID SubmitScratchCmdbuf;
    PVOID SubmitScratchPreflight;
    PVOID SubmitScratchMemoryPlan;
    PVOID SubmitScratchTransaction;
    PVOID SubmitScratchPublication;
    SIZE_T SubmitScratchCmdbufBytes;
    volatile LONG SubmitScratchInUse;
    volatile LONG64 SubmitScratchHitCount;
    volatile LONG64 SubmitScratchMissCount;

    /* --- PresentScanout wall time, appended at the TAIL ------------------
     * STALE COMMENT CORRECTED. PresentScanout no longer blocks on DCP:
     * AppleDisplayAwaitPollingSwap was deleted when the v3 path became
     * push-and-return (A407 is queued, A408 is issued from its completion,
     * D589 arrives later still). There is no polling swap wait left to
     * measure, so this triple is now the cost of the runtime mutex, the
     * surface publication and the mailbox send -- microseconds, not a frame.
     * The per-frame floor moved into the ASYNCHRONOUS tail; that is what the
     * v139 present_stage_dcp triple measures. */
    volatile LONG64 DisplayPresentScanoutTicks;
    volatile LONG64 DisplayPresentScanoutCount;
    volatile LONG64 DisplayPresentScanoutMaxTicks;

    /* --- flip retirement cookie validity, appended at the TAIL -----------
     * DisplayFlipDisplayedAddress carries the cookie dxgkrnl retires a legacy
     * flip against, and that cookie lives in dxgkrnl's address space: it is
     * the PrimaryAddress handed to DxgkDdiSetVidPnSourceAddress, which for an
     * APERTURE segment is a segment OFFSET. Measured on this panel the first
     * one is literally 0, so 0 cannot double as "nothing displayed yet".
     * Hence an explicit flag rather than a sentinel value. */
    volatile LONG DisplayFlipDisplayedAddressValid;

    /* --- submit-scoped direct flush run, appended at the TAIL -------------
     * The declared read set already stages its direct-page cleans into one
     * batched run, but the plan and attachment passes that follow it in the
     * SAME submit passed no run and fell back to a map/clean/unmap per 16 KiB
     * page. A single render target is ~1,450 pages, so that was ~1,450
     * multi-CPU TLB shootdowns per submit re-cleaning pages the read set had
     * just cleaned.
     *
     * Scoping one run to the submit fixes it without threading a parameter
     * through four wrappers. DeviceLock is held across the whole sequence, so
     * exactly one submit owns this at a time, and it is cleared before the
     * lock is dropped. */
    struct _AGXW_DIRECT_FLUSH_RUN *SubmitDirectFlushRun;


    /* --- prior-event retirement wake, appended at the TAIL ---------------
     * Signalled when a completion commit releases a queue event slot, which is
     * the exact edge a submit blocked on prior-event retirement waits for.
     *
     * That wait used to sleep 1 ms and re-query. KeDelayExecutionThread rounds
     * up to system timer granularity, so it measured 8.15 ms and cost 5.81 ms
     * per submit -- while the firmware doorbell interrupt had already delivered
     * the completion (measured: ISR entries 8897, claims 8897, unclaimed 0,
     * 18433 mailbox messages). The driver was waiting on a timer to notice
     * something an interrupt had already told it.
     *
     * Asahi's driver on this silicon has no equivalent wait: the doorbell IRQ
     * drains the event ring and signals owners directly, with no msleep,
     * udelay or usleep_range anywhere on its completion path.
     *
     * NotificationEvent, because several submits may wait on the same
     * retirement and all must wake. The waiter clears it while holding
     * DeviceLock -- the same lock retirement needs -- so no wake is lost
     * between the clear and the wait. */
    KEVENT PriorEventRetirementEvent;

    /* -1 selects the hardware default after identification. An explicit
     * 0 forces publication, 1 allows skipping direct write-back cleans. */
    volatile LONG TunableDirectFlushPolicy;

    /* --- v107 batched direct-page cache maintenance window ----------------
     * The declared read set is the whole live BO table, so an idle-desktop
     * submit walked 12,080 native pages and cleaned about 9,000 of them one
     * at a time: one MmMapLockedPagesSpecifyCache and one MmUnmapLockedPages
     * per 16 KiB page, measured at 9.0 ms of a 14.75 ms submit on 0.1.710.
     *
     * An MDL is a PFN array rather than a physical range, so pages need not be
     * adjacent to share one mapping.  Stage a run of them and clean it in one
     * call.  The set of pages cleaned, and the direction of the clean, are
     * exactly what the per-page path did.
     *
     * Allocated at StartDevice like the source-alias batch.  Failure is not
     * fatal: a NULL window leaves every page on the single-page publisher. */
    PMDL SubmitDirectFlushMdl;
    SIZE_T SubmitDirectFlushMdlBytes;
    ULONG SubmitDirectFlushPageCapacity;

    /* --- bounded CDD destination batch window, at the TAIL ------------
     * Source and destination must coexist during RtlCopyMemory; sharing the
     * source reservation would force the old row/page map churn.  Keep this
     * pointer at the true append-only tail so every existing crash-forensics
     * offset remains byte-identical. */
    PVOID AllocationCddDestinationBatchScratch;

    /* --- diagnostics v100 first rejected-submit identity, at the TAIL --
     * Callback PID is diagnostic caller identity, not app ownership. */
    volatile LONG SubmitDiagDdiFirstFailureEntry;
    volatile LONG SubmitDiagDdiFirstFailurePid;
    volatile LONG SubmitDiagDdiFirstFailureContextLow;
    volatile LONG SubmitDiagDdiFirstFailureContextHigh;
    volatile LONG SubmitDiagDdiFirstFailureFenceLow;
    volatile LONG SubmitDiagDdiFirstFailureFenceHigh;
    volatile LONG SubmitDiagDdiFirstFailureVm;
    volatile LONG SubmitDiagDdiFirstFailureOwnerPid;
    volatile LONG SubmitDiagDdiFirstFailurePlanVaLow;
    volatile LONG SubmitDiagDdiFirstFailurePlanVaHigh;

    /* DestroyAllocation can run after the last physical completion. This
     * one-shot tail field wakes the PASSIVE display worker so cached display
     * references do not depend on a future flip. Keep it at the append-only
     * tail: moving the display worker fields would invalidate every pinned
     * crash-snapshot offset below them. */
    volatile LONG DisplayRetirementReapRequested;
    /* The last pass left a destroyed surface mapped (still on screen, or
     * AppleDisplay refused): the end of a panel wake and a create that found
     * no memory ask for another pass. */
    volatile LONG DisplayRetirementReapOwed;

    /* --- v103 count-only UMA handoff performance census, at the TAIL --
     * Raw QPC totals and scalar page/reference counts only. Keep these after
     * every crash-forensics anchor and collect them only at diagnostics level
     * 1 or higher. */
    volatile LONG64 SubmitPerfCalls;
    volatile LONG64 SubmitPerfTicks;
    volatile LONG64 SubmitPerfReadSetCalls;
    volatile LONG64 SubmitPerfReadSetRanges;
    volatile LONG64 SubmitPerfReadSetBytes;
    volatile LONG64 SubmitPerfReadSetPages;
    volatile LONG64 SubmitPerfReadSetShadowPages;
    volatile LONG64 SubmitPerfReadSetDirectPages;
    volatile LONG64 SubmitPerfReadSetUnmappedPages;
    volatile LONG64 SubmitPerfReadSetTicks;
    volatile LONG64 SubmitPerfReadRetainCalls;
    volatile LONG64 SubmitPerfReadRetainPages;
    volatile LONG64 SubmitPerfReadRetainRefs;
    volatile LONG64 SubmitPerfReadRetainTicks;
    volatile LONG64 SubmitPerfWriteRetainCalls;
    volatile LONG64 SubmitPerfWriteRetainPages;
    volatile LONG64 SubmitPerfWriteRetainRefs;
    volatile LONG64 SubmitPerfWriteRetainTicks;
    volatile LONG64 SubmitPerfWritebackCalls;
    volatile LONG64 SubmitPerfWritebackRefs;
    volatile LONG64 SubmitPerfWritebackTicks;

    /* --- v104 ordered completion-batch proof, at the TAIL --- */
    volatile LONG64 SubmitPerfWritebackBatchAttempts;
    volatile LONG64 SubmitPerfWritebackBatchSuccesses;
    volatile LONG64 SubmitPerfWritebackBatchRefs;
    volatile LONG64 SubmitPerfWritebackBatchFallbacks;

    /* --- v105 CPU-inaccessible/canonical publication census, at the TAIL --- */
    volatile LONG64 SubmitPerfWritebackDeferredRefs;
    volatile LONG64 SubmitPerfWritebackCanonicalRefs;

    /* --- Flip park: what makes an unbounded content-free hold affordable ----
     *
     * Holding a never-written primary only breaks the dequeue loop, and the
     * scheduler DPC re-invokes the worker immediately -- so whatever bounds the
     * hold also bounds the spin. That is why 0.1.715 and 0.1.717 measured
     * held=90121 and held=1138296 and starved completion.
     *
     * The hold is now unbounded for an address-set that promises no content, so
     * the spin has to be answered directly rather than by a budget. These
     * record WHICH allocation is parked and the completion generation it was
     * parked at; while that generation has not moved, the worker returns
     * without re-walking anything. A completed GPU write is the only thing that
     * can change the answer, and it is exactly what advances the generation. */
    /* The DXGK_SETVIDPNSOURCEADDRESS_FLAGS of the present now pending, so the
     * completion can tell a real flip from an ownership transition.
     *
     * At the adapter TAIL and not inside AGXW_DISPLAY_PENDING_PRESENT: that
     * struct is embedded, so growing it shifts every crash-decoder offset
     * after it and breaks CreateAllocationFailureCount, TdrInPlaceRecoveryStage
     * and Identity at once.
     *
     * The ADDRESS cannot answer this question: the first primary legitimately
     * sits at aperture offset 0, so a zero is a real surface exactly as often
     * as it is none. Keying on the value refused the logon flip and hung
     * bring-up; keying on the promise does not. */
    volatile LONG DisplayPendingPresentSetAddressFlags;

    /* How many times a zero PrimaryAddress was refused as a retirement cookie.
     * Non-zero means dxgkrnl handed us an ownership transition naming no
     * surface and we declined to tell it a vblank retired nothing. */
    volatile LONG64 DisplayFlipZeroCookieRefusals;

    /* Append-only v117 occluded-flip ownership census. Keep every
     * crash-forensics offset above stable; these counters are observations. */
    volatile LONG DisplayOccludedStatusCount;
    volatile LONG DisplayOccludedImmediateRetireCount;
    volatile LONG DisplayOccludedDeferAttemptCount;
    volatile LONG DisplayOccludedDeferSuccessCount;
    volatile LONG DisplayOccludedDeferFailureCount;
    volatile LONG DisplayOccludedRetryReferenceAcquiredCount;
    volatile LONG DisplayOccludedRetryReferenceValidationReleasedCount;
    volatile LONG DisplayOccludedRetryReferenceAcquiredTransferredCount;

    /* Append-only v118 display lifecycle census.  These are observation-only
     * fields below every frozen crash-decoder anchor. */
    volatile LONG DisplayCallbackEntryCount;
    volatile LONG DisplayCallbackEntryPendingCount;
    volatile LONG DisplayCallbackEntryNoPendingCount;
    volatile LONG DisplayCallbackDropCount;
    volatile LONG DisplayCompletionMatchCount;
    volatile LONG DisplayCompletionNoPendingCount;
    volatile LONG DisplayCompletionTokenMismatchCount;
    volatile LONG DisplayCompletionFirstMismatchReason;
    volatile LONG DisplayCompletionFirstExpectedToken;
    volatile LONG DisplayCompletionFirstReceivedToken;
    volatile LONG64 DisplayCompletionFirstPendingFlipGeneration;
    volatile LONG64 DisplayCompletionFirstReceivedCompletionGeneration;
    volatile LONG DisplayPendingDiagToken;
    volatile LONG DisplayWorkerLastBreakReason;
    volatile LONG64 DisplayPendingDiagGeneration;
    volatile LONG64 DisplayPendingDiagStartQpc;
    volatile LONG DisplayWorkerBreakCount[
        AGXW_DISPLAY_WORKER_BREAK_REASON_COUNT];
    volatile LONG DisplaySetAddressAcceptedCount;
    volatile LONG DisplaySetAddressRejectedCount;
    volatile LONG64 DisplaySetAddressAcceptedGeneration;
    volatile LONG VidPnVisibilityTransitionCount;
    volatile LONG VidPnVisibilityDuplicateCount;
    volatile LONG VidPnVisibilityEventCount;
    volatile LONG VidPnVisibilityStateValid;
    struct agxw_visibility_event VidPnVisibilityEvents[
        AGXW_VISIBILITY_EVENT_RING_COUNT];

    /* Append-only v119 mailbox-flow proof. Keep these below every frozen
     * crash-decoder anchor; they observe the worker but do not control it. */
    volatile LONG MailboxApplicationRingHighWater;
    volatile LONG MailboxApplicationDrainCount;
    volatile LONG MailboxApplicationDrainSuccessCount;
    volatile LONG MailboxApplicationDrainRetryCount;
    volatile LONG MailboxApplicationDrainFailureCount;
    volatile LONG MailboxWorkerRerunRequestCount;
    volatile LONG MailboxWorkerRetryParkCount;
    volatile LONG MailboxWorkerRetryArmFailureCount;

    /* Append-only v120 read-set reuse measurement. DeviceLock owns the
     * per-VM signatures and streaks. The cumulative counters are copied with
     * interlocked reads by QueryAdapterInfo. Nothing here participates in a
     * cache, residency or submission decision. */
    volatile LONG64 SubmitReadSetReuseSamples;
    volatile LONG64 SubmitReadSetReusePrimed;
    volatile LONG64 SubmitReadSetLogicalMatches;
    volatile LONG64 SubmitReadSetLogicalChanges;
    volatile LONG64 SubmitReadSetBackingMatches;
    volatile LONG64 SubmitReadSetBackingChanges;
    volatile LONG64 SubmitReadSetRepeatedRanges;
    volatile LONG64 SubmitReadSetRepeatedPages;
    volatile LONG64 SubmitReadSetRepeatedDirectPages;
    volatile LONG64 SubmitReadSetRepeatedShadowPages;
    volatile LONG64 SubmitReadSetRepeatedBytes;
    volatile LONG64 SubmitReadSetStableBackingPages;
    volatile LONG64 SubmitReadSetStableBackingDirectPages;
    volatile LONG64 SubmitReadSetStableBackingShadowPages;
    volatile LONG64 SubmitReadSetMaxLogicalStreak;
    uint64_t SubmitReadSetLastLogicalSignatureA[AGXW_VM_CONTEXT_COUNT];
    uint64_t SubmitReadSetLastLogicalSignatureB[AGXW_VM_CONTEXT_COUNT];
    uint64_t SubmitReadSetLastBackingSignatureA[AGXW_VM_CONTEXT_COUNT];
    uint64_t SubmitReadSetLastBackingSignatureB[AGXW_VM_CONTEXT_COUNT];
    uint32_t SubmitReadSetLogicalStreak[AGXW_VM_CONTEXT_COUNT];
    uint64_t SubmitReadSetValidVmMask;

    /* Append-only v121 final-completion preempt handoff proof.  These fields
     * are observational: the stack-local tail transaction and the preempt
     * FIFO remain authoritative.  A publish event must be counted before its
     * paired scheduler-DPC request, and order failures must remain zero. */
    volatile LONG PreemptCompletionTailAttempts;
    volatile LONG PreemptCompletionTailPublishEvents;
    volatile LONG PreemptCompletionTailPublishedCount;
    volatile LONG PreemptCompletionTailPendingAfterPublish;
    volatile LONG PreemptCompletionTailDpcRequests;
    volatile LONG PreemptCompletionTailPublishBeforeDpc;
    volatile LONG PreemptCompletionTailOrderFailures;
    volatile LONG PreemptCompletionTailReserved;

    /* Append-only v121 PASSIVE scheduler-worker transaction proof.  Legacy
     * terminals drain before hardware/fence service, preempts drain after it,
     * and every synthetic terminal batch publishes one scheduler DPC. */
    volatile LONG SchedulerWorkerDispatches;
    volatile LONG SchedulerWorkerLegacyPublished;
    volatile LONG SchedulerWorkerLegacyPending;
    volatile LONG SchedulerWorkerPreemptPublished;
    volatile LONG SchedulerWorkerPreemptPending;
    volatile LONG SchedulerWorkerDpcRequests;
    volatile LONG SchedulerWorkerPublishedBeforeDpc;
    volatile LONG SchedulerWorkerOrderFailures;

    /* Append-only v122 timing attribution. Submit phase calls count distinct
     * submits that completed an interval in the phase; ticks sum every interval
     * so the two backing-retention intervals around a gate wait remain exact.
     * Completion lock counters cover acquisitions made by the completion
     * subsystem, not callers that already own DeviceLock. */
    volatile LONG64 SubmitPerfPhaseCalls[AGXW_SUBMIT_PERF_PHASE_COUNT];
    volatile LONG64 SubmitPerfPhaseTicks[AGXW_SUBMIT_PERF_PHASE_COUNT];
    volatile LONG64 SubmitPerfDeviceLockHoldSegments;
    volatile LONG64 SubmitPerfDeviceLockHoldTicks;
    volatile LONG64 CompletionPerfDeviceLockWaitCalls;
    volatile LONG64 CompletionPerfDeviceLockWaitTicks;
    volatile LONG64 CompletionPerfDeviceLockHoldCalls;
    volatile LONG64 CompletionPerfDeviceLockHoldTicks;
    volatile LONG64 ReadRetentionReleaseCalls;
    volatile LONG64 ReadRetentionReleaseRefs;
    volatile LONG64 ReadRetentionReleaseSlots;
    volatile LONG64 ReadRetentionReleaseTicks;

    /* Append-only v123 materializer attribution. The portable pass uses the
     * optional KMD QPC callback only while diagnostics counters are enabled. */
    volatile LONG64 MaterializeCoreCalls;
    volatile LONG64 MaterializeCoreTicks;
    volatile LONG64 MaterializeCaptureCalls;
    volatile LONG64 MaterializeCaptureTicks;
    volatile LONG64 MaterializeValidateTicks;
    volatile LONG64 MaterializeDryRunTicks;
    volatile LONG64 MaterializeGlobalClearTicks;
    volatile LONG64 MaterializeVmClearTicks;
    volatile LONG64 MaterializeWriteRunTicks;
    volatile LONG64 MaterializeGlobalClearBytes;
    volatile LONG64 MaterializeVmClearBytes;

    /* Append-only v124 VM publication coherency attribution. */
    volatile LONG64 VmSharedPublishCalls;
    volatile LONG64 VmSharedPublishBytes;
    volatile LONG64 VmSharedPublishPages;
    volatile LONG64 VmPrivateCleanCalls;
    volatile LONG64 VmPrivateCleanTicks;
    volatile LONG64 VmPrivateCleanBytes;
    volatile LONG64 VmPrivateCleanPages;
    volatile LONG64 VmPrivateCleanRuns;
    volatile LONG64 VmPrivateCleanFallbackPages;

    /* Admission-closed preemption transaction.  The aligned 64-bit rundown
     * packs epoch, closed state and publication references so reopen cannot
     * race a post-boundary submit between two independent atomic words.
     * Dependency and held-submit lists share FenceDependencyLock so the
     * PASSIVE owner can detach one exact preemption boundary without an
     * allocation or a lock-order inversion. */
    volatile LONG64 PreemptAdmissionRundown;
    ULONG PreemptNotificationEpochs[AGXW_LEGACY_NOTIFICATION_CAPACITY];
    LIST_ENTRY PreemptHeldSubmitList;
    volatile LONG PreemptHeldSubmitCount;
    volatile LONG PreemptTransactionState;
    volatile LONG PreemptTransactionFence;
    volatile LONG PreemptTransactionEpoch;
    volatile LONG PreemptTransactionBoundaryReady;
    volatile LONG PreemptTransactionDpcTarget;
    volatile LONG PreemptAdmissionCloseCount;
    volatile LONG PreemptAdmissionAcquireCount;
    volatile LONG PreemptAdmissionHeldCount;
    volatile LONG PreemptAdmissionReleaseWakeCount;
    volatile LONG PreemptBoundaryDependencyDiscardCount;
    volatile LONG PreemptBoundaryHeldDiscardCount;
    volatile LONG PreemptTransactionNotifyCount;
    volatile LONG PreemptTransactionDpcBindCount;
    volatile LONG PreemptTransactionDpcAckCount;
    volatile LONG PreemptTransactionReopenCount;
    volatile LONG PreemptTransactionInvariantFailures;

    /* Append-only v125 submit cost attribution.  Keep the scratch table and
     * counters at the true tail so crash-decoder offsets remain stable. */
    volatile LONG64 SubmitBackingStageCalls[
        AGXW_SUBMIT_BACKING_PERF_STAGE_COUNT];
    volatile LONG64 SubmitBackingStageTicks[
        AGXW_SUBMIT_BACKING_PERF_STAGE_COUNT];
    volatile LONG64 HeapReserveCalls;
    volatile LONG64 HeapReserveNodeScans;
    volatile LONG64 HeapReserveGapScans;
    volatile LONG64 HeapReserveFreeSlotScans;
    volatile LONG64 HeapFirmwareFlushCalls;
    volatile LONG64 HeapFirmwareFlushCompletions;
    volatile LONG64 HeapFirmwareFlushTicks;
    volatile LONG64 HeapFirmwareFlushPolls;
    volatile LONG64 HeapFirmwareFlushObjects;
    volatile LONG64 HeapFirmwareFlushBytes;
    volatile LONG64 FinalSyncDirectCandidatePages;
    volatile LONG64 FinalSyncDirectUniquePages;
    volatile LONG64 FinalSyncDirectDuplicatePages;
    volatile LONG64 FinalSyncDirectOverflowPages;
    volatile LONG64 FinalSyncSourceCalls[
        AGXW_FINAL_SYNC_PERF_SOURCE_COUNT];
    volatile LONG64 FinalSyncSourceTicks[
        AGXW_FINAL_SYNC_PERF_SOURCE_COUNT];
    struct agxw_direct_page_seen_entry *SubmitDirectFlushSeenTable;
    ULONG SubmitDirectFlushSeenCapacity;
    ULONG SubmitDirectFlushSeenEpoch;

    /* Append-only v126 VM read-snapshot reuse. Hit pages are page-table walks
     * avoided by an exact vector and process-root generation match. */
    volatile LONG64 ReadRetentionCacheLookups;
    volatile LONG64 ReadRetentionCacheHits;
    volatile LONG64 ReadRetentionCacheMisses;
    volatile LONG64 ReadRetentionCacheBuilds;
    volatile LONG64 ReadRetentionCachePublishes;
    volatile LONG64 ReadRetentionCacheBuildFailures;
    volatile LONG64 ReadRetentionCacheLegacyFallbacks;
    volatile LONG64 ReadRetentionCacheAcquireFailures;
    volatile LONG64 ReadRetentionCacheHitRanges;
    volatile LONG64 ReadRetentionCacheHitPages;
    volatile LONG64 ReadRetentionCacheHitAllocations;
    volatile LONG64 ReadRetentionCacheInvalidations;
    volatile LONG64 ReadRetentionCacheValidationRetries;

    /* Append-only v127 allocation CPU-cache-class census. */
    volatile LONG64 CreateAllocationCachedCount;
    volatile LONG64 CreateAllocationWriteCombinedCount;
    volatile LONG64 CreateAllocationSparseCachedCount;
    volatile LONG64 CreateAllocationSparseWriteCombinedCount;

    /* v128: source-generated firmware RX geometry and the discarded
     * auxiliary-prefix census. Firmware owns wptr; this driver owns rptr. */
    struct ntasi_agx_initdata_channel_layout_entry AuxiliaryRxChannels[3];
    BOOLEAN AuxiliaryRxChannelsReady;
    volatile LONG64 AuxiliaryRxDrainCalls;
    volatile LONG64 AuxiliaryRxEmptyCalls;
    volatile LONG64 AuxiliaryRxFwLogMessages;
    volatile LONG64 AuxiliaryRxKTraceMessages;
    volatile LONG64 AuxiliaryRxStatsMessages;
    volatile LONG AuxiliaryRxLastFailureStatus;
    volatile LONG AuxiliaryRxLastFailureChannel;
    volatile LONG AuxiliaryRxLastFailureSubchannel;
    volatile LONG AuxiliaryRxLastFailureRptr;
    volatile LONG AuxiliaryRxLastFailureWptr;

    /* v129: each preempt FIFO entry owns its command timestamp until the exact
     * fence/epoch head is retired. The scalar latches expose the last complete
     * transaction and the reset boundary without affecting scheduling. */
    volatile LONG64 PreemptNotificationCommandQpc[
        AGXW_LEGACY_NOTIFICATION_CAPACITY];
    volatile LONG PreemptTimingLastFence;
    volatile LONG PreemptTimingLastEpoch;
    volatile LONG64 PreemptTimingCommandQpc;
    volatile LONG64 PreemptTimingNotifyQpc;
    volatile LONG64 PreemptTimingDpcAckQpc;
    volatile LONG64 PreemptTimingRetireQpc;
    volatile LONG64 PreemptTimingMaxNotifyTicks;
    volatile LONG64 PreemptTimingMaxRetireTicks;
    volatile LONG64 TdrResetEntryQpc;
    volatile LONG64 LastGpuCompletionQpc;

    /* Append-only v130 direct-page cache provenance. The opaque registry has
     * exact process-generation/VA bindings and a four-PFN cache-class index. */
    PVOID DirectBindingRegistry;
    ULONG64 DirectBindingProcessGeneration; /* under DeviceLock */
    volatile LONG64 DirectBindingRegistryPublishPages;
    volatile LONG64 DirectBindingRegistryRemovePages;
    volatile LONG64 DirectBindingRegistryGrowths;
    volatile LONG64 DirectBindingRegistryPublishFailures;
    volatile LONG64 DirectBindingLookupPages;
    volatile LONG64 DirectBindingLookupWriteback;
    volatile LONG64 DirectBindingLookupWriteCombined;
    volatile LONG64 DirectBindingLookupMissing;
    volatile LONG64 DirectBindingLookupStale;
    volatile LONG64 DirectBindingLookupConflicts;
    volatile LONG64 DirectBindingWcPublicationCalls;
    volatile LONG64 DirectBindingWcOrderedPages;
    volatile LONG64 DirectBindingPhysicalDedupPages;

    /* Append-only v131 scheduler-notification obligation.  The outer DPC is
     * also used to move ISR-captured AGX/DCP messages to their PASSIVE
     * owners; those service callbacks must not call DxgkCbNotifyDpc unless a
     * producer actually paired them with DxgkCbNotifyInterrupt. */
    volatile LONG SchedulerNotifyRequestGeneration;
    volatile LONG SchedulerNotifyAckGeneration;

    /* Append-only v132 submit-scoped shadow-copy authority. Epoch zero means
     * standalone semantics: no page is suppressed. The active value and page
     * stamps are mutated only under DeviceLock; cumulative fields are read by
     * the lock-free diagnostics snapshot through interlocked operations. */
    volatile LONG64 AllocationShadowCopyEpochs;
    ULONG64 AllocationShadowActiveCopyEpoch;
    volatile LONG64 AllocationShadowCopyInCandidatePages;
    volatile LONG64 AllocationShadowCopyInUniquePages;
    volatile LONG64 AllocationShadowCopyInSameSyncSkips;
    volatile LONG64 AllocationShadowCopyInSameSyncSkipBytes;

    /* Append-only v133 submit-scoped translation/ownership resolution. The
     * storage is optional reusable scratch. A losing concurrent submit or a
     * provisioning failure takes the unchanged exact path. */
    struct agxw_submit_resolution_scratch *SubmitResolutionScratch;
    volatile LONG64 SubmitResolutionScratchEpoch;
    volatile LONG64 SubmitUatWalkCacheHits;
    volatile LONG64 SubmitUatWalkCacheMisses;
    volatile LONG64 SubmitResolutionCacheEpochStale;
    volatile LONG64 SubmitOwnershipCacheHits;
    volatile LONG64 SubmitOwnershipCacheMisses;
    volatile LONG64 SubmitOwnershipCacheStale;
    volatile LONG64 SubmitOwnershipCacheOverflows;
    volatile LONG64 SubmitResolutionCacheBypassPages;
    volatile LONG64 SubmitResolutionCacheEpochRestarts;

    /* Append-only v133 WC producer-release proof census. */
    volatile LONG64 DirectBindingWcLocalPublications;
    volatile LONG64 DirectBindingWcBroadcastPublications;

    /* Append-only v134 locked submit GPU-VA resolution cache. These two
     * stack pointers are valid only while DeviceLock remains held. Every
     * release clears both before dropping the lock. From 0.1.823 every KMD
     * publish consumes the empty slot reserved by lookup, so the preserved
     * publish-probe counters are expected to remain zero. */
    struct agxw_submit_resolution_cache *SubmitActiveResolutionCache;
    struct ntasi_agx_uat_walk_cache *SubmitActiveUatWalkCache;
    volatile LONG64 SubmitVaCacheHits;
    volatile LONG64 SubmitVaCacheMisses;
    volatile LONG64 SubmitVaCacheBypasses;
    volatile LONG64 SubmitVaCachePublishes;
    volatile LONG64 SubmitVaCacheLookupProbes;
    volatile LONG64 SubmitVaCachePublishProbes;
    volatile LONG64 SubmitVaCacheMaxProbe;
    volatile LONG64 SubmitVaCacheLookupProbeExhaustions;
    volatile LONG64 SubmitVaCachePublishProbeExhaustions;
    volatile LONG64 SubmitVaCacheLoadRejects;
    volatile LONG64 SubmitVaCacheCachedUnmappedHits;
    volatile LONG64 SubmitVaCacheExactWalks;
    volatile LONG64 SubmitVaCacheDirectClassHits;
    volatile LONG64 SubmitVaCacheDirectClassMisses;
    volatile LONG64 SubmitVaCacheDirectClassBypasses;
    volatile LONG64 SubmitVaCacheDirectClassPublishes;
    volatile LONG64 SubmitVaCacheDirectClassSlotValidations;
    volatile LONG64 SubmitVaCacheExactClassifies;
    volatile LONG64 SubmitVaCacheOccupancyHighWater;
    volatile LONG64 SubmitVaCacheEpochStarts;
    volatile LONG64 SubmitVaCacheEpochEnds;
    volatile LONG64 SubmitVaCacheLockRestarts;

    /* Append-only v135 persistent WC clean-range certificate census. */
    volatile LONG64 WcBindingCertificateLookups;
    volatile LONG64 WcBindingCertificateHits;
    volatile LONG64 WcBindingCertificateMisses;
    volatile LONG64 WcBindingCertificatePublishes;
    volatile LONG64 WcBindingCertificatePublishFailures;
    volatile LONG64 WcBindingCertificateInvalidations;
    volatile LONG64 WcBindingCertificateHitRanges;
    volatile LONG64 WcBindingCertificateHitPages;
    volatile LONG64 WcBindingCertificateUatEpochMisses;
    volatile LONG64 WcBindingCertificateBindingEpochMisses;
    volatile LONG64 WcBindingCertificateRangeMisses;
    volatile LONG64 WcBindingCertificateEligibilityRejects;

    /* Append-only v136 persistent read-set RANGE certificate census. */
    volatile LONG64 ReadRangeCertificateLookups;
    volatile LONG64 ReadRangeCertificateHits;
    volatile LONG64 ReadRangeCertificateHitPages;
    volatile LONG64 ReadRangeCertificateMisses;
    volatile LONG64 ReadRangeCertificatePublishes;
    volatile LONG64 ReadRangeCertificatePublishFailures;
    volatile LONG64 ReadRangeCertificateInvalidations;
    volatile LONG64 ReadRangeCertificateShadowEpochMisses;
    volatile LONG64 ReadRangeCertificateSubmitHits;
    volatile LONG64 ReadRangeCertificateFullSubmitHits;
    volatile LONG64 ReadRangeCertificateStaleDrops;
    volatile LONG64 ReadRangeCertificateOccupancyHighWater;

    /* Append-only v137 retention reuse of the v136 direct-range proof. */
    volatile LONG64 ReadRetentionRangeCertificateLookups;
    volatile LONG64 ReadRetentionRangeCertificateHits;
    volatile LONG64 ReadRetentionRangeCertificateHitPages;
    volatile LONG64 ReadRetentionRangeCertificateMisses;
    volatile LONG64 ReadRetentionRangeCertificateStaleDrops;

    /* Native-16K private-memory pilot. The authenticated AGBP partition is
     * derived before any data mapping; VidMm exclusively owns its local span. */
    struct agxw_backing_pool_v1_partition BackingPoolPartition;
    volatile LONG64 LocalSegmentEligibleAllocationCount;
    volatile LONG64 LocalSegmentEligibleAllocationBytes;
    volatile LONG64 LocalSegmentNativeLeafPages;
    volatile LONG64 LocalSegmentUnexpectedShadowPages;
    volatile LONG64 LocalSegmentMixedNativePages;
    volatile LONG64 LocalSegmentTransferOutBytes;
    volatile LONG64 LocalSegmentTransferInBytes;
    volatile LONG64 LocalSegmentTransferMapCount;
    volatile LONG64 LocalSegmentTransferBusyRejects;
    volatile LONG64 LocalSegmentRangeRejects;

    /* Append-only v139 present round-trip attribution.
     *
     * Producers stamp QPC where they PUBLISH work; consumers accumulate the
     * gap where they actually RUN, so every triple below is a scheduling
     * latency rather than a code-path cost.  Nothing here is load bearing:
     * a zero stamp simply means the stage was not armed and is skipped.
     *
     * The two per-slot arrays are parallel to the embedded slot arrays for
     * the same reason DisplayFlipSlotSetAddressFlags is -- AGXW_DISPLAY_FLIP_SLOT
     * and AGXW_DISPLAY_COMPLETION_SLOT sit ahead of the crash-decoder anchors
     * and must not grow. */
    volatile LONG64 DisplayFlipSlotQueueQpc[AGXW_DISPLAY_FLIP_SLOT_COUNT];
    volatile LONG64
        DisplayCompletionSlotEnqueueQpc[AGXW_DISPLAY_COMPLETION_SLOT_COUNT];
    /* One present is in flight at a time (max_outstanding_presents == 1), so
     * a single armed stamp per stage boundary is exact.  Zero means unarmed. */
    volatile LONG64 PresentArmQueueQpc;
    volatile LONG64 PresentArmPresentReturnQpc;
    volatile LONG64 PresentArmRetireQpc;
    volatile LONG64 PresentArmRetireVsyncBase;
    volatile LONG64 PresentArmNotifyQpc;
    volatile LONG64 DisplayFlipWorkerQueueQpc;
    volatile LONG64 DisplayVsyncWorkerQueueQpc;
    volatile LONG64 DisplayDpcRequestQpc;

    volatile LONG64 PresentStageQueueTicks;
    volatile LONG64 PresentStageQueueCount;
    volatile LONG64 PresentStageQueueMaxTicks;
    volatile LONG64 PresentStageMapTicks;
    volatile LONG64 PresentStageMapCount;
    volatile LONG64 PresentStageMapMaxTicks;
    volatile LONG64 PresentStageDcpTicks;
    volatile LONG64 PresentStageDcpCount;
    volatile LONG64 PresentStageDcpMaxTicks;
    volatile LONG64 PresentStageDrainTicks;
    volatile LONG64 PresentStageDrainCount;
    volatile LONG64 PresentStageDrainMaxTicks;
    volatile LONG64 PresentStageRetireTicks;
    volatile LONG64 PresentStageRetireCount;
    volatile LONG64 PresentStageRetireMaxTicks;
    volatile LONG64 PresentStageRetireVsyncTicks;
    volatile LONG64 PresentStageTurnaroundTicks;
    volatile LONG64 PresentStageTurnaroundCount;
    volatile LONG64 PresentStageTurnaroundMaxTicks;
    volatile LONG64 PresentRoundTripTicks;
    volatile LONG64 PresentRoundTripCount;
    volatile LONG64 PresentRoundTripMaxTicks;
    volatile LONG64 PresentWakeFlipWorkerTicks;
    volatile LONG64 PresentWakeFlipWorkerCount;
    volatile LONG64 PresentWakeFlipWorkerMaxTicks;
    volatile LONG64 PresentWakeVsyncWorkerTicks;
    volatile LONG64 PresentWakeVsyncWorkerCount;
    volatile LONG64 PresentWakeVsyncWorkerMaxTicks;
    volatile LONG64 PresentWakeDpcTicks;
    volatile LONG64 PresentWakeDpcCount;
    volatile LONG64 PresentWakeDpcMaxTicks;
    volatile LONG64 PresentVsyncNotifyTicks;
    volatile LONG64 PresentVsyncNotifyCostCount;
    volatile LONG64 PresentVsyncNotifyMaxTicks;
    volatile LONG64 PresentVsyncTickCoalesced;
    volatile LONG64 PresentVsyncSynchronizeBusy;

    /* Append-only v140: submit -> terminal-completion latency.
     *
     * v139 measured the present round trip and found 79.6% of it in
     * "turnaround" -- the interval between this driver retiring one present and
     * dxgkrnl handing it the next.  Removing the app's vsync throttle
     * (Present SyncInterval 1 -> 0) moved 600 frames only from 23.55 to 24.38
     * fps, so that interval is NOT vblank pacing: the producer is blocked on
     * something.  The one latency this driver owns and has never measured is
     * how long a submitted command takes to report terminal completion, which
     * is exactly what a blocked producer waits on.
     *
     * Keyed by SubmissionFenceId because the retire path knows the fence and
     * not the owner slot.  A slot is consumed only when its recorded fence
     * matches exactly, so a wrapped or reused id yields no sample rather than a
     * fabricated one.  Nothing here is load bearing. */
    volatile LONG64 SubmitLatencyStampQpc[AGXW_SUBMIT_LATENCY_SLOTS];
    volatile LONG SubmitLatencyStampFence[AGXW_SUBMIT_LATENCY_SLOTS];
    volatile LONG64 SubmitToCompletionTicks;
    volatile LONG64 SubmitToCompletionCount;
    volatile LONG64 SubmitToCompletionMaxTicks;
    volatile LONG64 SubmitToCompletionUnmatched;

    /* Append-only v141: first all-zero render-meta executable discriminator.
     * Written only on the rare fail-closed path and published by Count last. */
    volatile LONG SubmitExecFailureCount;
    volatile LONG SubmitExecFailureBoundary;
    volatile LONG SubmitExecFailureCommandIndex;
    volatile LONG SubmitExecFailurePipelineIndex;
    volatile LONG SubmitExecFailureSyncMode;
    volatile LONG SubmitExecFailureCleanPipelineCovered;
    volatile LONG SubmitExecFailureCleanCodeCovered;
    volatile LONG SubmitExecFailurePipelineWalkStatus;
    volatile LONG SubmitExecFailureCodeWalkStatus;
    volatile LONG SubmitExecFailureRepublishStatus;
    volatile LONG SubmitExecFailurePostCopyStatus;
    volatile LONG SubmitExecFailureShadowStatus;
    volatile LONG SubmitExecFailureDirectStatus;
    volatile LONG SubmitExecFailureDirectCacheClass;
    volatile LONG SubmitExecFailureSourceNonzeroWords;
    volatile LONG SubmitExecFailureShadowNonzeroWords;
    volatile LONG SubmitExecFailurePostNonzeroWords;
    volatile LONG SubmitExecFailurePostFirstNonzeroWord;
    volatile LONG SubmitExecFailurePostHash;
    volatile LONG SubmitExecFailureSourceHash;
    volatile LONG SubmitExecFailureShadowHash;
    volatile LONG SubmitExecFailureReserved;
    volatile LONG64 SubmitExecFailurePipelineVa;
    volatile LONG64 SubmitExecFailureCodeVa;
    volatile LONG64 SubmitExecFailurePipelinePhysical;
    volatile LONG64 SubmitExecFailurePipelineLeaf;
    volatile LONG64 SubmitExecFailureCodePhysical;
    volatile LONG64 SubmitExecFailureCodeLeaf;
    volatile LONG64 SubmitExecFailureShadowSourcePhysical;
    volatile LONG64 SubmitExecFailureMappingGeneration;
    volatile LONG64 SubmitExecFailureDirectBindingGeneration;
    volatile LONG64 SubmitExecFailurePfnConflictGeneration;
    volatile LONG64 SubmitExecFailureShadowGeneration;

    /* Append-only v142: exact stage-1003 compute-executable discriminator.
     * Written only on a fail-closed path and published by Count last. */
    volatile LONG SubmitComputeExecFailureCount;
    volatile LONG SubmitComputeExecFailureBoundary;
    volatile LONG SubmitComputeExecFailureStatus;
    volatile LONG SubmitComputeExecFailureCommandIndex;
    volatile LONG SubmitComputeExecFailureSyncMode;
    volatile LONG SubmitComputeExecFailureCdmBlockType;
    volatile LONG SubmitComputeExecFailureCodeOffset;
    volatile LONG SubmitComputeExecFailureZeroAttribution;
    volatile LONG SubmitComputeExecFailureCdmCopyStatus;
    volatile LONG SubmitComputeExecFailurePipelineCopyStatus;
    volatile LONG SubmitComputeExecFailureCodeCopyStatus;
    volatile LONG SubmitComputeExecFailureCdmSnapshotStatus;
    volatile LONG SubmitComputeExecFailurePipelineSnapshotStatus;
    volatile LONG SubmitComputeExecFailureCodeSnapshotStatus;
    volatile LONG SubmitComputeExecFailureShadowCaptureStatus;
    volatile LONG SubmitComputeExecFailureRepublishStatus;
    volatile LONG SubmitComputeExecFailurePostCopyStatus;
    volatile LONG SubmitComputeExecFailureSourceNonzeroWords;
    volatile LONG SubmitComputeExecFailureShadowNonzeroWords;
    volatile LONG SubmitComputeExecFailurePostNonzeroWords;
    volatile LONG SubmitComputeExecFailureSourceHash;
    volatile LONG SubmitComputeExecFailureShadowHash;
    volatile LONG SubmitComputeExecFailurePostHash;
    volatile LONG SubmitComputeExecFailurePostFirstNonzeroWord;
    volatile LONG64 SubmitComputeExecFailureCdmCursor;
    volatile LONG64 SubmitComputeExecFailureCdmEnd;
    volatile LONG64 SubmitComputeExecFailureRangeVa[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    volatile LONG64 SubmitComputeExecFailureRangePhysical[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    volatile LONG64 SubmitComputeExecFailureRangeLeaf[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    volatile LONG64 SubmitComputeExecFailureShadowSourcePhysical;
    volatile LONG64 SubmitComputeExecFailureMappingGeneration;
    volatile LONG64 SubmitComputeExecFailureDirectBindingGeneration;
    volatile LONG64 SubmitComputeExecFailurePfnConflictGeneration;
    volatile LONG64 SubmitComputeExecFailureShadowGeneration;
    volatile LONG SubmitComputeExecFailureRangeWalkStatus[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    volatile LONG SubmitComputeExecFailureRangeShadowStatus[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    volatile LONG SubmitComputeExecFailureRangeDirectStatus[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    volatile LONG SubmitComputeExecFailureRangeCacheClass[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    volatile LONG SubmitComputeExecFailureRangeCleanCovered[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    volatile LONG SubmitComputeExecFailureCdmWords[2];
    volatile LONG SubmitComputeExecFailurePipelineWords[
        AGXW_COMPUTE_DIAG_PIPELINE_WORDS];
    volatile LONG SubmitComputeExecFailureCodeWords[
        AGXW_COMPUTE_DIAG_CODE_WORDS];
    volatile LONG SubmitComputeExecFailurePostWords[
        AGXW_COMPUTE_DIAG_CODE_WORDS];

    /* Append-only diagnostic selection; preceding crash offsets stay stable. */
    const struct agxw_hardware_profile *HardwareProfile;
    /* v143: AGXW_START_MODE_G17_RENDER's G17 firmware session (struct
     * agxw_g17_platform, km/AppleAgxWddmUnifiedGpu.c), retained until reboot.
     * Appended so every pinned crash-snapshot offset stays put. */
    PVOID G17Session;
    /* v144: G17 render GET_PARAMS, the 616-byte record built from the
     * identity the G17 boot measured (core/agxw_agx3_params.c), published
     * before Started and immutable afterwards; G17ParamsStatus is the
     * builder's result. Appended for the same reason. */
    struct agxw_g17_params_global G17Params;
    LONG G17ParamsStatus;
    BOOLEAN G17ParamsValid;
    /* v145 (0.19.17.0, FAILURE-MODES-singlepage.md): never-fail client
     * paging, SINGLE_PAGE fills and paging telemetry. Appended so every
     * pinned crash-snapshot offset stays put. Written under DeviceLock,
     * persisted at PASSIVE by AgxwPagingPersistEvidence (Paging.c) through
     * AgxwWriteVaInterlockDiagnostics / AgxwWritePagingEvidence (Probe.c). */
    volatile LONG PagingDroppedUpdates;       /* adapter-wide drops */
    volatile LONG PagingFailureLatched;       /* first record frozen */
    volatile LONG PagingFailureLatchedDetail; /* that record's detail */
    volatile LONG PagingRecordPersistPending; /* first drop: whole record */
    volatile LONG PagingEvidencePending;      /* AGXW_PAGING_EVIDENCE_* */
    volatile LONG PagingEvidenceFlush;        /* ZwFlushKey on the next write */
    volatile LONG PagingSinglePageApplies;    /* valid fills applied */
    volatile LONG PagingSinglePageInvalidApplies;
    volatile LONG PagingSinglePageEntries;    /* 4 KiB entries, valid fills */
    /* bit0 a repeated 4-PFN cycle, bit1 a one-group fill, bit2 an invalid
     * (unmap/eviction) apply, bit3 a fill dropped as not one repeated page */
    volatile LONG PagingSinglePageVerdict;
    LONG PagingSinglePageFirstStart;
    LONG PagingSinglePageFirstCount;
    LONG64 PagingSinglePageLowVa;
    LONG64 PagingSinglePageHighVa;            /* exclusive */
    LONG64 PagingSinglePageFirstPfn;
    /* 16 KiB groups encoded, by mapping and by the allocation's cache class
     * (AgxwGetAllocationBindingIdentityLocked: Plan.cached). */
    volatile LONG PagingGroupsDirectWb;
    volatile LONG PagingGroupsDirectWc;
    volatile LONG PagingGroupsShadowWb;
    volatile LONG PagingGroupsShadowWc;
    volatile LONG PagingGroupsUnknownClass;   /* allocationless */
    volatile LONG PagingShadowGroups;
    volatile LONG PagingShadowFirstRecorded;
    LONG PagingEvidenceReserved;
    LONG64 PagingShadowFirstVa;
    LONG64 PagingShadowFirstAllocationGeneration; /* its CreateGeneration (K1) */
    LONG64 PagingShadowFirstProcessOrdinal;       /* AgxwProcessOrdinalLocked (K1) */
    LONG64 PagingEvidenceLastPersist;         /* KeQueryInterruptTime */
    /* Closed until the unified primary allocation/start transaction is
     * implemented. No current start path or registry value enables this. */
    BOOLEAN G17PrimaryWriteContract;
    /* J715's render-only start only (agxw_profile_offscreen_v6, set once in
     * StartDevice unless the driver-key DWORD AgxwJ715OffscreenV6 is 0):
     * submit private v6 without the primary-write contract, for offscreen
     * work. The identity reports v6; the profile takes every well-formed v6
     * record, its write vector included (there is no primary on this start,
     * so the vector is checked for shape and unused, G5b); v1/v3/v5 still
     * pass. FALSE: the pre-G5 rules (v5 identity, v6 refused). Never set
     * together with G17PrimaryWriteContract. Takes padding before the next
     * pointer: no offset change. */
    BOOLEAN G17OffscreenV6;
    PVOID G17PrimaryWriteQuarantine; /* retained through loss until reboot */
    ULONG G17PrimaryWriteQuarantineCount;
    PVOID G17PrimaryPool; /* bounded pre-publication NC backing; session-owned */
    /* Immutable single-PDO snapshot, published only after both GPU/DCP admission. */
    struct agxw_unified_inventory J813UnifiedResources;
    BOOLEAN J813UnifiedResourcesReady;
    volatile LONG J813UnifiedStopBusy;
    ULONG J813UnifiedStopStage; /* monotonic, firmware/pool remain retained */
    /* Stage E (FULL-NO-PRODUCER-FAILURES.md): no GPU producer for this boot,
     * set once by the unified preflight's admission before the start and
     * written by nothing else; refused submissions counted per
     * enum agxw_unified_np_kind. */
    BOOLEAN J813NoGpuProducer;
    /* M1 (FP27): set only by AgxwG17ConsumeUnifiedArm, when the unified arm
     * was consumed (SUCCESS) or its consumption was attempted and not proven
     * (ARM_STUCK). From then on a start that fails keeps every owner until
     * reboot (AgxwRemoveDevice). Takes a reserved byte: no size or offset
     * change. */
    BOOLEAN J813UnifiedArmConsumed;
    /* M1 (ruling 5): set at the first successful CommitVidPn or the first
     * accepted Present/SetVidPnSourceAddress* (the DDI wrappers in
     * AppleAgxWddm.c). Until then a Stop or Remove of a unified owner whose
     * arm was consumed keeps everything (AgxwUnifiedKeepContext). */
    BOOLEAN J813UnifiedShown;
    /* M1 (rulings 4, 7): a Stop or Remove kept this context (software-only
     * cancel ran); every later Stop or Remove keeps it too. The two bytes
     * were J813NoGpuProducerReserved: no size or offset change. */
    BOOLEAN J813UnifiedKept;
    volatile LONG J813NoProducerRefused[AGXW_UNIFIED_NP_KINDS];
    /* First-draw experiment (FAILURE-MODES-first-draw-lift.md): TRUE only when
     * the unified start, after consuming its arm, read the driver-key DWORD
     * AgxwFirstDrawLift equal to AGXW_UNIFIED_FIRST_DRAW_LIFT. Written once by
     * AgxwG17BackendStart before Started, by nothing else; zeroed (off) at
     * allocation. Takes a reserved byte: no size or offset change. */
    BOOLEAN J813FirstDrawLift;
    BOOLEAN IsJ516cUnified;
    BOOLEAN IsJ313Unified;
    BOOLEAN IsJ804Unified;
    /* Producer S1 (D3): the one park of the oldest READY flip (a standard
     * primary named by a live write set, or both snapshot slots unretired).
     * The worker owns it; AgxwDisplayCancelPark clears it. The timer and its
     * DPC live here (initialized at AddDevice), so nothing is allocated at
     * the flip start and nothing is freed under a queued DPC; the DPC only
     * calls the gated wake. Deadline is interrupt time (100 ns). */
    KTIMER DisplayParkTimer;
    KDPC DisplayParkDpc;
    volatile LONG64 DisplayParkGeneration;
    volatile LONG DisplayParkCause;
    volatile LONG64 DisplayParkDeadline;
    /* Set by the snapshot refill when both slots are unretired (the park's
     * SLOTS test, not the busy status a destroy-pending fill shares). */
    volatile LONG DisplayRefillSlotsBusy;
    /* AgxwSnapshotCopyV2 (core/agxw_unified_snapshot_copy.h), kept as the
     * record itself: its counters are incremented in place (interlocked, at
     * the record's own field names), its header and V1 copy filled when it is
     * written. */
    struct agxw_unified_snapshot_copy_v2 DisplaySnapshotV2;
    LONG64 DisplaySnapshotV2FlushedAt;
    /* Producer S1: the two break reasons past the diagnostics wire record's
     * AGXW_DISPLAY_WORKER_BREAK_REASON_COUNT (STOPPING, PARKED_SLOTS_BUSY). */
    volatile LONG DisplayWorkerBreakCountS1[
        AGXW_DISPLAY_WORKER_BREAK_ADAPTER_COUNT -
        AGXW_DISPLAY_WORKER_BREAK_REASON_COUNT];
    /* Rule A (ruling 1), appended: the revoke's scratch, one 16 KiB frame
     * number per aperture page (allocated with the PFN snapshot, so an
     * unmap never allocates), and the number of leaves revoked. */
    uint64_t *ApertureRevokeFrames;
    volatile LONG PagingRevokedLeaves;
    /* Ruling 2, appended: maps and unmaps that waited for a busy owner, and
     * those whose owner did not clear within the bound (the adapter then
     * stops taking GPU work). */
    volatile LONG PagingOwnerWaits;
    volatile LONG PagingOwnerWaitTimeouts;
    /* Ruling 3, appended: the display as a class-A user. The range an unmap
     * revoked (no new flip may take it), the removal the flip worker is asked
     * for and its state (0 pending, 1 switched and removed, 2 removed with
     * the display path lost), the display path lost, and the unmaps that
     * needed a removal. */
    SIZE_T DisplayRevokeFirstPage;
    SIZE_T DisplayRevokePages;
    volatile LONG DisplayRevokeActive;
    volatile LONG DisplayApertureRemovalRequested;
    volatile LONG DisplayApertureRemovalState;
    volatile LONG DisplayPathLost;
    volatile LONG PagingDisplayRemovals;
    /* The surface whose UnmapScanout failed during a removal (state 3), and
     * its status: the unmap waiting on it failed closed. */
    volatile LONG64 DisplayRemovalFailureSurface;
    volatile LONG DisplayRemovalFailureStatus;
    /* Item 4, appended: the longest walk of the aperture ledger (the entries
     * in use + 2 at its longest). */
    volatile LONG ApertureLedgerLongestWalk;
    /* The twin reserve's diagnostics, appended (the reserve stays 4,096;
     * PageTableTwinReserveInUse/HighWater/Exhaustions are the adapter's):
     * the largest per-process high-water and that process's id, and the
     * last exhaustion's process (id, ordinal, its live twins). Written
     * under DeviceLock; read by the paging evidence part
     * AGXW_PAGING_EVIDENCE_TWINS. */
    volatile LONG PageTableTwinProcessHighWater;
    volatile LONG PageTableTwinExhaustionProcessTwins;
    LONG64 PageTableTwinProcessHighWaterPid;
    LONG64 PageTableTwinExhaustionPid;
    LONG64 PageTableTwinExhaustionOrdinal;
    /* A13, appended: valid entries of VidMm's page that a twin built from
     * it got invalid (AgxwPageTableTwinBuildLocked). */
    volatile LONG PagingRebuildInvalidatedEntries;
    /* Part 3, appended: aperture VIRTUAL_TRANSFERs and VIRTUAL_FILLs that
     * left their pages alone (AgxwVirtualApertureLeftLocked). */
    volatile LONG PagingVirtualOpsLeft;
    /* Part 4 (the GPU off past a class A bound), appended: the adapter dead
     * until reboot (GFX and GPX confirmed OFF; set once, never cleared), the
     * offs made, the offs not confirmed (each request failed), and the
     * shadow completions that wrote nothing because the adapter was dead. */
    volatile LONG G17GpuOff;
    volatile LONG PagingGpuOffs;
    volatile LONG PagingGpuOffFailures;
    volatile LONG PagingDeadCompletions;
    /* Part 4, appended: COPY_PAGE_TABLE_ENTRIES, entries copied, entries the
     * resolver wrote invalid, ranges left undone (no twin, unknown geometry). */
    volatile LONG PagingCopyEntries;
    volatile LONG PagingCopyEntriesInvalidated;
    volatile LONG PagingCopyRangesSkipped;
    /* Part 6, appended: twins carrying COPY marks, and the copied entries a
     * rebuild from VidMm's page wrote invalid. */
    volatile LONG PagingCopyMarkedTwins;
    volatile LONG PagingCopyRebuildInvalidated;
    /* Part 8 (C1), appended: twins found for a request and zeroed because
     * the table changed hands: an InitialUpdate of a found twin, a claim of
     * an unowned twin by a process, a change of level. */
    volatile LONG PagingTwinReuseZeroedInitial;
    volatile LONG PagingTwinReuseZeroedOwner;
    volatile LONG PagingTwinReuseZeroedLevel;
    /* Part 8 (V1-V9), appended: VIRTUAL ops with a page not established
     * for their allocation, by reason (a frame another allocation maps, no
     * leaf at the address, an allocation the driver cannot resolve); ops
     * whose content was left to the owner mark (zero-and-mark, or a write
     * that failed); writes that failed; and 4 KiB pieces of not-established
     * pages that are not the allocation's now. */
    volatile LONG PagingVirtualNotOwned;
    volatile LONG PagingVirtualNoLeaf;
    volatile LONG PagingVirtualUnresolved;
    volatile LONG PagingVirtualZeroMarked;
    volatile LONG PagingVirtualWriteFailures;
    volatile LONG PagingVirtualNotLive;
    /* Part 8 (V6; the coordinator's condition 3), appended: two mapping
     * windows reserved once at adapter start (source and destination) for
     * the paging frame copy and fill, so a chunk's CPU mapping cannot fail
     * after the first byte (MmMapLockedPagesWithReservedMapping allocates
     * nothing). NULL when the reservation failed: the frame helpers then map
     * as before, and the one exit handles a later failure. */
    PVOID PagingFrameWindow[2];
    /* Part 8 ((c), (d)), appended: UPDATE refusals that took the one exit,
     * by class (AGXW_NOT_ESTABLISHED_CLASS_*, AppleAgxWddmPaging.c), and the
     * refusal detail of the last one. */
    volatile LONG PagingNotEstablished[12];
    volatile LONG PagingNotEstablishedLastDetail;
    /* Part 8, appended: the operation census's VIRTUAL_TRANSFER and
     * VIRTUAL_FILL (VaDiagOpOtherCount keeps every other unexpected code). */
    volatile LONG VaDiagOpVirtualTransferCount;
    volatile LONG VaDiagOpVirtualFillCount;
    /* 178-fence, appended after part 8 at the merge (FAILURE-MODES-178-fence.md): refused fences
     * counted completed by the rule (the driver's notion moved to them). */
    volatile LONG RefusedFenceCompleted;
    /* The newest fence that entered a submit DDI, with
     * AGXW_SUBMIT_FENCE_VALID; a refused fence's predecessor is its value
     * before that fence entered (AgxwCompletionNoteSubmitFence). */
    volatile LONG64 SubmitNewestFence;
    /* Refused fences waiting for their predecessor: fence << 32 | the
     * distance back to the predecessor; 0 is free. Claimed and cleared only
     * by interlocked compare-exchange; LastCompletedFence moves to them only
     * inside a DxgkCbSynchronizeExecution routine (Completion.c). */
    volatile LONG64 RefusedFences[AGXW_REFUSED_FENCE_SLOTS];
    /* Refused submits seen; refused fences a newer terminal covered first;
     * refused again (or already at or below the notion); refused with no
     * free slot; the newest fence counted completed by the rule. */
    volatile LONG RefusedFenceSeen;
    volatile LONG RefusedFenceCovered;
    volatile LONG RefusedFenceRepeated;
    volatile LONG RefusedFenceOverflow;
    volatile LONG RefusedFenceLast;
    /* Terminals for a refused fence still waiting, silenced at the completion
     * boundary (F25). */
    volatile LONG RefusedFenceLateSilenced;
    /* 178-flips, appended after 178-fence at the merge: the drop record (above, AgxwFlipDropsV1); the
     * queue of dropped flips' owed completions (Display.c): its consumer
     * index (the vsync worker), its producer index (the flip DDIs), the
     * producers' exclusion and a pad; the generation of the pending MPO3
     * completion (DisplayMpo3PendingPresentId); the entries. */
    struct agxw_flip_drop_record DisplayFlipDrops;
    volatile LONG DisplayFlipDropHead;
    volatile LONG DisplayFlipDropTail;
    volatile LONG DisplayFlipDropWriter;
    LONG DisplayFlipDropReserved;
    volatile LONG64 DisplayMpo3PendingGeneration;
    AGXW_FLIP_DROP_ENTRY DisplayFlipDropQueue[AGXW_FLIP_DROP_QUEUE_COUNT];
    /* Part 8 (the coordinator's ruling 1), appended: one exits of the
     * paging process (hProcess NULL or system-flagged) that wrote its
     * entries invalid and took no GPU off; and the GPU offs a COPY took
     * because a range found no twin after such a hole (a subset of
     * PagingGpuOffs). */
    volatile LONG PagingSystemNotEstablished;
    volatile LONG PagingCopyHoleGpuOffs;
    /* Part 8 (the coordinator's ruling 2), appended: VIRTUAL ops with a
     * side whose frame is not established for the op's allocation, by side
     * (0-2 the destination, 3-5 the source) and by what maps the frame (the
     * other allocation, an allocationless mapping, nothing live); once per
     * op and kind (AGXW_VIRTUAL_NOT_OWNED_*, AppleAgxWddmPaging.c). */
    volatile LONG PagingVirtualNotOwnedBy[6];
    /* Part 8 (point 2(a)), appended: ledger entries whose handle matched an
     * allocation's but whose stamp did not (a destroyed allocation's entry). */
    volatile LONG PagingLedgerStampMismatches;
    /* Part 8 (point 2(b)), appended: "allocation destroyed while still
     * mapped": the live ledger entries DestroyAllocation found naming the
     * allocation, and their pages, each unmapped by the UNMAP path. */
    volatile LONG PagingDestroyedMappedEntries;
    volatile LONG PagingDestroyedMappedPages;
    /* Part 8 (the coordinator's point 1), appended: G17 VIRTUAL ops whose
     * range runs past the allocation's size, whose addresses are out of the
     * allocation offset's 16 KiB phase (their leaves not used), and whose
     * transfer chunk would write what another reads (zero-and-mark). */
    volatile LONG PagingVirtualPastAllocation;
    volatile LONG PagingVirtualPhaseMismatch;
    volatile LONG PagingVirtualOverlapZeroMarked;
    /* Part 8 (the coordinator's ruling on P2), appended: UNMAPs whose device
     * or allocation handle does not resolve, is NULL over an allocation's
     * entries, or names another allocation than the entries in its range:
     * the range is unmapped as for any UNMAP. */
    volatile LONG PagingUnmapHandleMismatches;
    /* Part 8 (N2), appended: live entries of dead allocations (their stamp
     * names no live allocation) that a MAP over their range unmapped first,
     * by the UNMAP path, inside the same request. */
    volatile LONG PagingMapDeadEntriesUnmapped;
    /* Part 8 (the ruling on DestroyPending), appended: live entries of
     * allocations Windows has destroyed whose destroy we deferred
     * (DestroyPending) that a MAP over their range unmapped first. */
    volatile LONG PagingMapDestroyPendingUnmapped;
    /* Boot 2, F1 (FAILURE-MODES-boot2-fence.md R8), appended: fences that
     * entered either submit DDI older than the newest that entered before
     * them (AgxwCompletionSubmitOutOfOrder). */
    volatile LONG SubmitOutOfOrder;
    /* Boot 2 (M3, the paging worker's accepted design), appended: changes
     * that removed or replaced a valid entry of a walked process (one with
     * an accepted G17 submit), in all and by kind (AGXW_WALKED_CHANGE_*:
     * revoke, update, drop, copy); submits refused while that mark stands;
     * the requests that waited for a walked process's work in flight, the
     * longest such wait in ms, and the GPU offs past its bound; and the
     * invalidates that ended a change (Paging.c). */
    volatile LONG PagingWalkedChanges;
    volatile LONG PagingWalkedChangeKind[4];
    volatile LONG PagingWalkedMarkRefusals;
    volatile LONG PagingWalkedWaits;
    volatile LONG PagingWalkedWaitLongestMs;
    volatile LONG PagingWalkedWaitOffs;
    volatile LONG PagingChangeFlushes;
    /* Boot 2 (M4), appended: entries of live twins naming a twin reclaimed
     * for another process, written invalid before it was freed. */
    volatile LONG PagingReclaimNamesInvalidated;
    /* Boot 2 (item 20), appended: the latched paging record's process, set
     * with the latched shape by the drop and the UPDATE one exit: its owner
     * pid and create flags (0 and 0xffffffff for no process). */
    volatile LONG PagingFailureLatchedProcessId;
    volatile LONG PagingFailureLatchedProcessFlags;
    /* Boot 2 (C2), appended: pointers to an unowned twin refused as table
     * frames under a process's directory (a rebuild, a COPY). */
    volatile LONG PagingUnownedTwinRefused;
    /* Boot 2 (C2 round 3), appended: table pointers refused by the
     * admission (AgxwTableChildAdmitLocked) for another owner, a wrong level
     * and a root (an unowned twin is PagingUnownedTwinRefused above); the
     * doors' census by form (a segment-0 pointer whose twin was created, or
     * found, and an aperture pointer admitted); entries un-named before a
     * claim and before a level change (rule B); and the release's un-named
     * entries at DestroyProcess: another client's (an anomaly, its owner
     * marked) and the paging process's. */
    volatile LONG PagingTableRefusedOwner;
    volatile LONG PagingTableRefusedLevel;
    volatile LONG PagingTableRefusedRoot;
    volatile LONG PagingDoorSeg0Created;
    volatile LONG PagingDoorSeg0Found;
    volatile LONG PagingDoorApertureFound;
    volatile LONG PagingUnnamedClaim;
    volatile LONG PagingUnnamedLevel;
    volatile LONG PagingReleaseClientNamed;
    volatile LONG PagingReleaseSystemUnnamed;
    /* Option A: J813 17th AURA8171 reserved GPU local pool and ready latch
     * (appended at 0x5bdf8; all earlier crash-decoder offsets unchanged).
     * Distinct from BackingPoolReady (J414s AGBP KMD bitmap leases). */
    struct agxw_unified_resource J813LocalPool;
    ULONG J813HasLocalPool;
    volatile LONG G17LocalPoolReady;
    /* 0.44.0.0: high-resolution G17 completion poll timer and busy/idle rate
     * latch (appended at 0x5be18; all earlier crash-decoder offsets unchanged). */
    PEX_TIMER HardwareCompletionPollExTimer;
    volatile LONG HardwareCompletionPollFastArmed;
    /* 0.44.0.0 Pillar 3: currently scanning direct surface on DCP (appended at
     * 0x5be28; all earlier crash-decoder offsets unchanged). */
    PAGXW_DISPLAY_SCANOUT_SURFACE DisplayCurrentScanoutSurface;
    /* 0.45.0.0 Pillar 1: J813 hardware GPU completion IRQ state (appended at
     * 0x5be30; all earlier crash-decoder offsets unchanged). */
    ULONG J813InterruptCount;
    volatile LONG G17IrqArmed;          /* 0=off/unmapped, 1=active, 2=silence-discard */
    volatile LONG G17IrqInBoot;         /* 1 during AgxwG17BootSession, 0 in runtime */
    volatile LONG G17IrqOverflow;
    volatile LONG G17IrqMessages[2];    /* [0]=GFX (AIC 1126), [1]=GFX1 (AIC 1130) */
    volatile LONG G17IrqWakeDpc;
    volatile LONG G17IrqSilenceDiscards;
    PVOID G17IrqRings;                  /* non-paged retained per-role SPSC rings */
    PUCHAR G17IrqWindows[2];            /* mapped GFX/GFX1 ASCWrap v6 register windows */
    /* 0.47.3.0: dedicated LOW_REALTIME_PRIORITY completion thread + IRQ latency stamp. */
    PVOID CompletionThread;
    volatile LONG64 G17LastIrqQpc;
    /* 0.47.10.0: high-resolution scheduler completion / DPC-retry timer. */
    PEX_TIMER SchedulerCompletionExTimer;
    /* 0.47.11.0: J813 multi-line interrupt IRQL/vector audit & highest-IRQL sync routing. */
    ULONG J813InterruptLevel[2];      /* TranslatedResourceList u.Interrupt.Level for msg 0/1 */
    ULONG J813InterruptVector[2];     /* TranslatedResourceList u.Interrupt.Vector for msg 0/1 */
    ULONG J813SyncMessageNumber;      /* Chosen MessageNumber for DxgkCbSynchronizeExecution */
    ULONG J813SyncProbeIrqlMask;      /* [0..7]=Irql(0), [8..15]=Irql(1), [16..23]=Irql(-1), [24..26]=ok */
    volatile LONG J813IsrIrqlMask;    /* [0..7]=IsrIrql(0), [8..15]=IsrIrql(1) */
    volatile LONG J813SyncProbed;     /* 0=not yet probed, 1=probed at first runtime sync */
    /* 0.51.0.0: offloaded display snapshot telemetry writer (DelayedWorkQueue). */
    PVOID DisplaySnapshotTelemetry;
    /* Wave 3: monotonic UAT mutation generation (DeviceLock) and single-slot
     * AGXW_PRIMARY_WRITE_SET pool cache (DeviceLock). */
    uint64_t UatMutationGeneration;
    PVOID G17PrimaryWriteCache;
    /* Wave 4: dedicated LOW_REALTIME_PRIORITY display flip/vsync thread. */
    PVOID DisplayFlipThread;
    /* Pure UMA reporting-only dedicated VRAM size (default 512 MiB, zero RAM). */
    SIZE_T UmaDedicatedVramSize;
    PUCHAR T6000PmgrAfrPage;
    PUCHAR T6000PmgrGfxPage;
    volatile LONG G13DirectFbPresentSeq;
    volatile LONG G13DirectFbConsumedSeq;
    volatile LONG AllocationNonPrimaryShadowPagesByVm[AGXW_VM_CONTEXT_COUNT];
    /* 0.1.879.0 (J815): AGXW_VAPROT_SINGLE_PAGE updates that are not a fill
     * (writable, non-repeating, mixed or 64 KiB source PTEs) and passed the
     * ordinary allocation-range check, so they were encoded as an ordinary
     * map instead of dropped. First one's SP_* detail, entry count and VA. */
    volatile LONG PagingSinglePageFallbacks;
    LONG PagingSinglePageFallbackFirstDetail;
    LONG PagingSinglePageFallbackFirstCount;
    LONG PagingSinglePageFallbackReserved;
    LONG64 PagingSinglePageFallbackFirstVa;
    /* Non-primary CPU-authoritative (AGXW_VAPROT_USC) bound shadow list (DeviceLock). */
    PAGXW_ALLOCATION CpuAuthShadowHead;
    ULONG CpuAuthShadowAllocCount;
    ULONG CpuAuthShadowPageCount;
    /* Non-primary, non-scanout, CPU-visible live shadow page counts (DeviceLock). */
    ULONG NonPrimaryCpuVisibleShadowCount;
    ULONG ExplicitCpuSyncShadowPageCount;
    /* Boot 15: in-flight hardware flip VSync suppression timestamps and per-surface
     * DCP color-state cache (appended at 0x5c040; all earlier crash-decoder offsets unchanged). */
    volatile LONG64 DisplayVsyncLastHwQpc;
    volatile LONG64 DisplayPendingSubmitQpc;
    volatile LONG DisplayPresentSubmitting;
    ULONG DisplayVsyncSuppressionPad;
    AGXW_DISPLAY_SURFACE_COLOR_CACHE DisplaySurfaceColorCache[
        AGXW_DISPLAY_SCANOUT_SURFACE_COUNT];
    /* G15H (agxw_g15_hang_diag, appended at 0x5c0d8; every earlier offset
     * unchanged): DxgkDdiCreateDevice admission evidence and DestroyDevice
     * entry/exit times (KeQueryInterruptTime), all interlocked. */
    volatile LONG64 DeviceCreateLastFailTime;
    volatile LONG64 DeviceCreateLastOkTime;
    volatile LONG64 DeviceDestroyLastEntryTime;
    volatile LONG64 DeviceDestroyLastExitTime;
    volatile LONG DeviceCreateCalls;
    volatile LONG DeviceCreateFailures;
    volatile LONG DeviceCreateLastFailDetail;
    volatile LONG DeviceCreateLastFailStatus;
    /* Auxiliary WDDM engine nodes: Video Decode (1), Video Encode (2), Copy (3),
     * Video Processing (4) at indices 0..3 (appended at 0x5c108; all earlier
     * crash-forensics offsets unchanged). */
    AGXW_VIDEO_NODE_STATE VideoNodes[AGXW_VIDEO_NODE_COUNT];
    /* Topology-release blanking state (appended after VideoNodes so all
     * earlier crash-forensics offsets remain frozen). */
    KTIMER TopoBlankTimer;
    KDPC TopoBlankDpc;
    WORK_QUEUE_ITEM TopoBlankWork;
    KEVENT TopoBlankIdleEvent;
    BOOLEAN TopoBlankInit;
    volatile LONG TopoBlankStopping;
    volatile LONG TopoBlankSeq;
    volatile LONG TopoBlankExpectedSeq;
    volatile LONG TopoBlankWorkQueued;
    /* Event-driven wake for display aperture removal (appended at tail;
     * all earlier crash-forensics offsets unchanged). */
    KEVENT DisplayApertureRemovalEvent;
    /* 0.1.922.0: Submit-wide scattered shadow copy-in gather queue (DeviceLock).
     * Collects isolated and cross-allocation shadow pages across the submit
     * epoch and flushes them in a single source-only reserved mapping without
     * BackingMapping or cross-CPU KeFlushIoBuffers IPIs. */
    struct _AGXW_SHADOW_COPY_IN_ITEM *ShadowCopyInQueue;
    ULONG ShadowCopyInQueueCapacity;
    ULONG ShadowCopyInQueueCount;
    MEMORY_CACHING_TYPE ShadowCopyInQueueCache;
    volatile LONG64 SubmitSyncTotalUs;
    volatile LONG64 SubmitSyncCount;
    volatile LONG64 ShadowCopyInFlushes;
    volatile LONG64 ShadowCopyInQueuedPages;
    volatile LONG64 ShadowCopyInCpuAuthPages;
    volatile LONG64 ShadowCopyInSyncExplicitHits;
    volatile LONG64 ShadowCopyInBatchFallbacks;
    struct _AGXW_SHADOW_COPY_WORKERS *ShadowCopyWorkers;
    /* 0.1.946.0: Allocation-targeted display eviction for UPDATE_PAGE_TABLE on
     * a cached direct primary (mode switch / VidMm eviction). Appended at tail
     * so all earlier crash-forensics offsets remain frozen. */
    PVOID volatile DisplayRevokeAllocation;
    /* J804 (T8152, M6 G18G) extra subpage post-office & PSD MMIOs (appended at
     * tail; all earlier crash-forensics offsets unchanged). */
    struct agxw_j804_extra_resources J804ExtraResources;
    /* Unified ACPI HWID-selected profile ID (AGXW_PROFILE_*, appended at tail;
     * 0 when non-unified or legacy J813 fallback; all earlier offsets frozen). */
    uint32_t UnifiedProfileId;
    /* DeviceLock-owned count of live shadow/primary UAT leaf PTEs mapped in
     * page-table twins with NULL/unattributed OwnerProcess. When zero, per-
     * process ShadowUatLeafCount / NonPrimaryShadowUatLeafCount are exact. */
    ULONG UnattributedShadowUatLeaves;
    /* Kernel-side authentication table for user-context Blt present packets
     * built by AgxwPresent(Flags.Blt=1) and consumed once by
     * AgxwSubmitUserPresentPacket (appended at tail; earlier offsets frozen). */
#define AGXW_USER_BLT_AUTH_SLOTS 64u
    uint64_t UserBltAuthSecret;
    ULONG UserBltAuthNextSeq;
    struct _AGXW_USER_BLT_AUTH_ENTRY {
        BOOLEAN InUse;
        ULONG Token;
        HANDLE ContextHandle;
        HANDLE SourceAllocation;
        HANDLE DestinationAllocation;
        uint64_t SourceApertureOffset;
        uint64_t DestinationApertureOffset;
        uint64_t SourceVirtualAddress;
        uint64_t DestinationVirtualAddress;
        ULONG Flags;
    } UserBltAuthSlots[AGXW_USER_BLT_AUTH_SLOTS];
    /* 0.1.966.12: DeviceLock-owned batch buffer for direct WB page PAs
     * cleaned via EL1 AgxwCleanDcachePoc inside AgxwPrimaryWritesAcquireLocked. */
    uint64_t *DirectWbCleanPas;
    ULONG DirectWbCleanCapacity;
    /* 0.1.966.17: DeviceLock-owned staging bitset for intra-table overlapping
     * COPY_PAGE_TABLE_ENTRIES direct-WB mark propagation (appended at tail so
     * all earlier crash-forensics offsets remain frozen). */
    uint64_t PagingStagingDirectWbMarks[AGXW_DIRECT_WB_MARK_WORDS];
    /* Current PKTHREAD running AgxwCompletionHardwarePollExecutePass (NULL
     * when idle); lets waits detect self-execution on the completion worker. */
    volatile PVOID HardwareCompletionPollOwnerThread;
    /* Interrupt-time timestamp (100 ns units) of the newest BuildPagingBuffer
     * operation so CompletionThread does not fire DMA_COMPLETED ahead of
     * dxgmms2's trailing CPU-only ops or monitored-fence attachment. */
    volatile LONG64 PagingLastActivityTick;
    /* Overflow entries beyond the frozen 64-slot PagingCtxReg[] so high
     * device-count sessions never drop companion contexts to UNKNOWN. */
#define AGXW_PAGING_CTX_REG_OVERFLOW_CAP 448u
    struct {
        PVOID Context;
        BOOLEAN IsCompanion;
    } PagingCtxRegOverflow[AGXW_PAGING_CTX_REG_OVERFLOW_CAP];
    ULONG PagingCtxRegOverflowCount;
    /* AgxwScanoutPrimaryOnly (driver key DWORD, default 1). Which allocations
     * DCP may be pointed at. Only a primary (direct-scanout or standard) is
     * tight-linear BGRA whose bytes the display path can prove; an ordinary
     * shared texture is optimal/twiddled, possibly lossless-compressed, and
     * its GPU writes live in shadow pages the display does not resolve.
     *   0  old behaviour: MPO accepts any full-screen BGRA allocation.
     *   1  the MPO checks (2.1, 2, 3) accept primaries only.
     *   2  as 1, and a SetVidPnSourceAddress naming a non-primary is mapped
     *      as an unscannable view (the flip completes retained or drops, as
     *      any unscannable view does) -- diagnostic only.
     * DisplayNonPrimaryScanoutCount counts flips that named a non-primary,
     * whatever the policy. */
    volatile LONG TunableScanoutPrimaryOnly;
    volatile LONG DisplayNonPrimaryScanoutCount;
    /* G13 GPU-authoritative shadow pages (AgxwAllocationShadowGpuAuthoritative):
     * source gathers skipped after bind, and shadow write-backs to still-mapped
     * source PFNs when VidMm consumes them again (appended at tail). */
    volatile LONG64 AllocationShadowGpuAuthCopyInSkips;
    volatile LONG64 AllocationShadowGpuAuthPublishes;
    KSPIN_LOCK DisplayVsyncTimerLock;
} AGXW_ADAPTER, *PAGXW_ADAPTER;

/* AgxwLoadTunables runs with a provisional G14 identity. Resolve auto
 * here, after handoff, so cold start and retained restart agree. The rule is
 * agxw_profile_skip_direct_flush (host-tested): J715's G16G user leaves do not
 * snoop, so J715 never skips, whatever AgxwDirectFlushPolicy says. */
static __forceinline BOOLEAN AgxwSkipDirectFlush(PAGXW_ADAPTER Adapter)
{
    LONG policy = InterlockedCompareExchange(&Adapter->TunableDirectFlushPolicy, 0, 0);
    return agxw_profile_skip_direct_flush(Adapter->HardwareProfile,
                                          Adapter->Identity.gpu_generation,
                                          (int32_t)policy) != 0;
}

#define AGXW_SHADOW_COPY_HELPER_THREADS 5u

typedef struct _AGXW_SHADOW_COPY_IN_ITEM {
    PAGXW_ALLOCATION Allocation;
    SIZE_T PageIndex;
} AGXW_SHADOW_COPY_IN_ITEM, *PAGXW_SHADOW_COPY_IN_ITEM;

typedef struct _AGXW_SHADOW_COPY_WORKERS {
    PAGXW_ADAPTER Adapter;
    ULONG HelperCount;
    volatile LONG Stop;
    volatile LONG Remaining;
    KEVENT DoneEvent;
    KEVENT WakeEvents[AGXW_SHADOW_COPY_HELPER_THREADS];
    KEVENT ExitedEvents[AGXW_SHADOW_COPY_HELPER_THREADS];
    PKTHREAD Threads[AGXW_SHADOW_COPY_HELPER_THREADS];
    ULONG SliceStart[AGXW_SHADOW_COPY_HELPER_THREADS];
    ULONG SliceEnd[AGXW_SHADOW_COPY_HELPER_THREADS];
    const UCHAR *SourceMapping;
    PAGXW_SHADOW_COPY_IN_ITEM Items;
    struct {
        struct _AGXW_SHADOW_COPY_WORKERS *Workers;
        ULONG Index;
    } Ctx[AGXW_SHADOW_COPY_HELPER_THREADS];
} AGXW_SHADOW_COPY_WORKERS, *PAGXW_SHADOW_COPY_WORKERS;

static __forceinline VOID AgxwBumpUatMutationGenerationLocked(PAGXW_ADAPTER Adapter)
{
    if (Adapter != NULL) {
        uint64_t next = Adapter->UatMutationGeneration + 1u;
        Adapter->UatMutationGeneration = next != 0u ? next : 1u;
    }
}

/* Stage B group 3: where the stop and teardown drains' measured times go:
 * the G17 session's boot trace (version 3 kmd_waits), NULL without a session.
 * The adapter itself is a fixed-size crash snapshot and gains no field. */
struct agxw_kmd_wait_record *AgxwKmdWaitRecord(PAGXW_ADAPTER Adapter);

/* Stage B (waits design group 3): a drain measured on the interrupt clock.
 * Begin at loop entry; after each failed condition test call
 * AgxwKmdWaitStep, which records an expiry and returns FALSE, or sleeps one
 * step (a negative relative 100 ns interval) and returns TRUE; Done when the
 * condition held. Never called above PASSIVE_LEVEL. */
FORCEINLINE VOID AgxwKmdWaitBegin(struct agxw_kmd_wait *Wait, ULONG Class, ULONG DeadlineMs,
                                  ULONG StepMs)
{
    agxw_kmd_wait_begin(Wait, Class, DeadlineMs, StepMs, KeQueryInterruptTime());
}

FORCEINLINE BOOLEAN AgxwKmdWaitExpired(PAGXW_ADAPTER Adapter, struct agxw_kmd_wait *Wait)
{
    int why = agxw_kmd_wait_expired(Wait, KeQueryInterruptTime());
    if (why == 0)
        return FALSE;
    agxw_kmd_wait_expire(AgxwKmdWaitRecord(Adapter), Wait, KeQueryInterruptTime(), why);
    return TRUE;
}

FORCEINLINE BOOLEAN AgxwKmdWaitStep(PAGXW_ADAPTER Adapter, struct agxw_kmd_wait *Wait,
                                    LONGLONG Step100ns)
{
    LARGE_INTEGER delay;
    if (AgxwKmdWaitExpired(Adapter, Wait))
        return FALSE;
    delay.QuadPart = Step100ns;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    return TRUE;
}

FORCEINLINE VOID AgxwKmdWaitDone(PAGXW_ADAPTER Adapter, const struct agxw_kmd_wait *Wait)
{
    agxw_kmd_wait_done(AgxwKmdWaitRecord(Adapter), Wait, KeQueryInterruptTime());
}

typedef struct _AGXW_PRIMARY_WRITE_SET AGXW_PRIMARY_WRITE_SET;
NTSTATUS AgxwG17InitializePrimaryPool(PAGXW_ADAPTER Adapter);
VOID AgxwG17StopPrimaryPoolHelpers(PAGXW_ADAPTER Adapter);
NTSTATUS AgxwPrimaryWritesAcquireLocked(PAGXW_ADAPTER Adapter, uint32_t VmId,
    const struct agxw_submit_private *Private, uint32_t Bytes,
    AGXW_PRIMARY_WRITE_SET **Set);
NTSTATUS AgxwPrimaryWritesValidateLocked(PAGXW_ADAPTER Adapter,
    AGXW_PRIMARY_WRITE_SET *Set, BOOLEAN CheckMapping);
VOID AgxwPrimaryWritesPublishedLocked(AGXW_PRIMARY_WRITE_SET *Set);
BOOLEAN AgxwPrimaryWritesHasStandardPrimary(const AGXW_PRIMARY_WRITE_SET *Set);
BOOLEAN AgxwPrimaryWritesIsPublished(const AGXW_PRIMARY_WRITE_SET *Set);
NTSTATUS AgxwPrimaryWritesCompleteLocked(PAGXW_ADAPTER Adapter,
    AGXW_PRIMARY_WRITE_SET **Set);
VOID AgxwPrimaryWritesCancelLocked(PAGXW_ADAPTER Adapter,
    AGXW_PRIMARY_WRITE_SET **Set);
VOID AgxwPrimaryWritesReleaseAfterDrainedRecoveryLocked(PAGXW_ADAPTER Adapter,
    AGXW_PRIMARY_WRITE_SET **Set);
VOID AgxwPrimaryWritesQuarantineLocked(PAGXW_ADAPTER Adapter,
    AGXW_PRIMARY_WRITE_SET **Set);
/* TRUE once AgxwPrimaryWritesPublishedLocked ran on Set (FALSE for NULL). */
BOOLEAN AgxwPrimaryWritesPublished(const AGXW_PRIMARY_WRITE_SET *Set);

/* ResetFromTimeout publishes RESET_ENTRY before taking its idle snapshot.
 * That stage is the admission close for every submit DDI, including deferred
 * dependency and preemption workers.  Only the ordinary and recovered-live
 * stages accept a new scheduler packet. */
static __forceinline BOOLEAN AgxwTdrSubmitAdmissionOpen(
    _In_opt_ PAGXW_ADAPTER Adapter)
{
    LONG stage;

    if (Adapter == NULL)
        return FALSE;
    stage = InterlockedCompareExchange(
        &Adapter->TdrInPlaceRecoveryStage, 0, 0);
    return stage == AGXW_TDR_RECOVERY_STAGE_NONE ||
           stage == AGXW_TDR_RECOVERY_STAGE_LIVE;
}

/* Take the firmware down and record where. Use INSTEAD OF assigning
 * FirmwareBooted = FALSE, so no path can retire the firmware anonymously. */
#define AgxwNoteFirmwareDown(a) \
    AgxwNoteFirmwareDownAt((a), (uint32_t)__LINE__)

static __forceinline VOID AgxwNoteFirmwareDownAt(
    PAGXW_ADAPTER Adapter, uint32_t Site)
{
    if (Adapter == NULL)
        return;
    Adapter->FirmwareBooted = FALSE;
    (VOID)InterlockedIncrement(&Adapter->FirmwareDownCount);
    (VOID)InterlockedCompareExchange(
        &Adapter->FirmwareDownFirstSite, (LONG)Site, 0);
}

/* The one runtime diagnostics gate, read on the submit hot path.
 *
 * Deliberately a plain volatile load of a value snapshotted once at
 * StartDevice: the whole point of the gate is that testing it must cost
 * essentially nothing next to the capture it suppresses. A NULL adapter
 * answers OFF; diagnostics never become enabled by an invalid caller. */
static __forceinline ULONG AgxwDiagnosticsLevel(_In_opt_ const AGXW_ADAPTER *Adapter)
{
    if (Adapter == NULL)
        return AGXW_DIAG_LEVEL_OFF;
    return (ULONG)Adapter->TunableDiagnosticsLevel;
}

/* Is the expensive capture family (UAT page walks, physical reads, fixed word
 * arrays) allowed to run at all? */
static __forceinline BOOLEAN AgxwDiagnosticsCaptureEnabled(
    _In_opt_ const AGXW_ADAPTER *Adapter)
{
    return AgxwDiagnosticsLevel(Adapter) >= AGXW_DIAG_LEVEL_FULL;
}

/* Are the cheap scalar diagnostic counters allowed to run?
 *
 * FALSE at AGXW_DIAG_LEVEL_OFF: level 0 means no telemetry whatsoever, down to
 * the individual InterlockedIncrement.  Counters this driver READS to decide
 * what to do (SubmitInFlight, SubmissionPublicationInFlight, the poison
 * latches, Started/Stopping) are control state and are never gated on this. */
static __forceinline BOOLEAN AgxwDiagnosticsCountersEnabled(
    _In_opt_ const AGXW_ADAPTER *Adapter)
{
    return AgxwDiagnosticsLevel(Adapter) >= AGXW_DIAG_LEVEL_COUNTERS;
}

/* Record one already-delimited QPC interval. Callers take the two timestamps
 * at their actual ownership boundaries so these interlocked updates are not
 * charged to the interval they publish. */
static __forceinline VOID AgxwPerfRecordQpcInterval(
    _Inout_ volatile LONG64 *Calls,
    _Inout_ volatile LONG64 *Ticks,
    LARGE_INTEGER Start,
    LARGE_INTEGER End)
{
    uint64_t elapsed;

    if (Calls == NULL || Ticks == NULL || Start.QuadPart < 0 ||
        End.QuadPart < 0 ||
        agxw_perf_elapsed(
            (uint64_t)Start.QuadPart, (uint64_t)End.QuadPart,
            &elapsed) != 0 ||
        elapsed > (uint64_t)MAXLONGLONG) {
        return;
    }
    (VOID)InterlockedIncrement64(Calls);
    (VOID)InterlockedExchangeAdd64(Ticks, (LONG64)elapsed);
}

/* A performance-counter read that is legal from the ISR (DIRQL).
 *
 * 0.47.13.0: Use KeQueryPerformanceCounter(NULL) directly instead of
 * KeQueryInterruptTimePrecise(&qpc).  KeQueryPerformanceCounter is WDK-documented
 * for any IRQL (<= HIGH_LEVEL) and reads CNTVCT_EL0 + bias directly on ARM64
 * without touching KUSER_SHARED_DATA->InterruptTime or the clock-owner CPU's
 * KiUpdateTime seqlock state at DIRQL. */
static __forceinline LONG64 AgxwQpcAnyIrql(VOID)
{
    return KeQueryPerformanceCounter(NULL).QuadPart;
}

/* Record one wait boundary: Start is when the work was PUBLISHED, End is when
 * the consumer actually RAN.  An unarmed (zero or negative) Start, or a clock
 * that went backwards across a boundary, records nothing rather than a lie. */
static __forceinline VOID AgxwDisplayAccountWait(
    _Inout_ volatile LONG64 *Ticks,
    _Inout_ volatile LONG64 *Count,
    _Inout_ volatile LONG64 *MaxTicks,
    LONG64 Start,
    LONG64 End)
{
    LONG64 elapsed;

    if (Ticks == NULL || Count == NULL || MaxTicks == NULL ||
        Start <= 0 || End < Start) {
        return;
    }
    elapsed = End - Start;
    (VOID)InterlockedExchangeAdd64(Ticks, elapsed);
    (VOID)InterlockedIncrement64(Count);
    for (;;) {
        LONG64 seen = InterlockedCompareExchange64(MaxTicks, 0, 0);

        if (elapsed <= seen ||
            InterlockedCompareExchange64(MaxTicks, elapsed, seen) == seen) {
            break;
        }
    }
}

static __forceinline LARGE_INTEGER AgxwPerfCounterStart(
    _In_opt_ const AGXW_ADAPTER *Adapter)
{
    LARGE_INTEGER start;

    start.QuadPart = AgxwDiagnosticsCountersEnabled(Adapter) ?
        KeQueryPerformanceCounter(NULL).QuadPart : -1;
    return start;
}

static __forceinline VOID AgxwSubmitBackingPerfStop(
    _Inout_ PAGXW_ADAPTER Adapter,
    enum agxw_submit_backing_perf_stage Stage,
    LARGE_INTEGER Start)
{
    LARGE_INTEGER end;

    if (Adapter == NULL || Start.QuadPart < 0 ||
        (uint32_t)Stage >= AGXW_SUBMIT_BACKING_PERF_STAGE_COUNT)
        return;
    end = KeQueryPerformanceCounter(NULL);
    AgxwPerfRecordQpcInterval(
        &Adapter->SubmitBackingStageCalls[(uint32_t)Stage],
        &Adapter->SubmitBackingStageTicks[(uint32_t)Stage], Start, end);
}

static __forceinline VOID AgxwFinalSyncPerfStop(
    _Inout_ PAGXW_ADAPTER Adapter,
    enum agxw_final_sync_perf_source Source,
    LARGE_INTEGER Start)
{
    LARGE_INTEGER end;

    if (Adapter == NULL || Start.QuadPart < 0 ||
        (uint32_t)Source >= AGXW_FINAL_SYNC_PERF_SOURCE_COUNT)
        return;
    end = KeQueryPerformanceCounter(NULL);
    AgxwPerfRecordQpcInterval(
        &Adapter->FinalSyncSourceCalls[(uint32_t)Source],
        &Adapter->FinalSyncSourceTicks[(uint32_t)Source], Start, end);
}

static __forceinline BOOLEAN AgxwDiagnosticsPersistenceEnabled(
    _In_opt_ const AGXW_ADAPTER *Adapter,
    enum agxw_diagnostics_persistence_reason Reason)
{
    return agxw_diagnostics_should_persist(
               AgxwDiagnosticsLevel(Adapter), Reason) != 0;
}

/* These offsets are a deliberate crash-forensics ABI for the exact production
 * ARM64 miniport.  A held VIDEO_TDR_FAILURE has no guest agent, so the bounded
 * BigPool reader validates Identity and reads only this one allocation.  Fail
 * the strict build if a source edit would silently invalidate that decoder.
 *
 * They also move whenever AGXW_DDI_INTERFACE_VERSION does, because AGXW_ADAPTER
 * embeds WDK structures (DXGKRNL_INTERFACE among them) whose layout is under
 * the same conditional.  These numbers are the WDDM 2.1 (0x6003) set; the
 * 0x5023 set they replaced was 32 bytes lower from TdrInPlaceRecoveryStage
 * onwards; sizeof moved a further 32 for the WDDM 2.1 DDI counters at the tail
 * of the structure.  A decoder built against the old table will silently
 * mis-read a dump, so re-pin these and the reader together, never one alone. */


/* 0x575b0 -> 0x575e8 for the v78/v79 TDR-capture, CDD-shadow-shape and fence-census fields appended at the
 * tail.  Everything the crash decoder anchors on sits below them and is
 * unmoved; the three offset assertions below re-prove that. */
/* 0x576a0 -> 0x576a8 for the two runtime-diagnostics-gate fields appended at
 * the tail.  The four offset assertions below are unchanged, which is the
 * proof that nothing the crash decoder anchors on moved. */
/* 0x576a8 -> 0x576e8 for the eleven batched-source-alias fields appended at
 * the tail.  Same rule, same proof: every offset assertion below is
 * unchanged, so the crash decoder's anchors did not move. */
/* 0x576e8 -> 0x576f8 for the four v89 flip-gate discriminators appended at
 * the tail (MpoCheck21Count / MpoSetAddress21Count /
 * DisplayScanoutLastStride / pad).  Same rule, same proof. */
/* 0x576f8 -> 0x57710 for the six v90 fields appended at the tail
 * (TunableMpoAllowFlip + the four ControlInterrupt latches + pad).
 * Same rule, same proof. */
/* 0x57710 -> 0x57718 for the two v91 CDD alias-map failure latches appended
 * at the tail.  Same rule, same proof. */
/* 0x57718 -> 0x57730 for the six v92 CreateAllocation scanout-census fields,
 * then -> 0x57738 for the v93 unbound-alias NULL counter + pad.  Same rule,
 * same proof: every offset assertion below is unchanged. */
/* 0x57738 -> 0x57748 for the four v94 adoption-chain discriminators appended
 * at the tail (donor/adopt attempt counters, spill reserve refusals + pad),
 * then -> 0x57758 for the two LONG64 flip-retirement scanout-PA fields
 * (DisplayFlipReportedScanoutPa, DisplayPendingScanoutBasePa).  Same rule,
 * same proof: every offset assertion below is unchanged. */
/* 0x57758 -> 0x57780 for the ten v95 fullscreen-render/scanout identity
 * fields appended at the tail.  All crash-decoder anchors remain unmoved. */
/* 0x57780 -> 0x57a10 for v96 rings; -> 0x57a20 for v97 samples;
 * -> 0x57a48 for the PASSIVE-level synthetic-vsync work item;
 * -> 0x57a80 for the try-only interrupt-synchronization fast mutex;
 * -> 0x57ac0 for the v98 idle-preemption decision census;
 * -> 0x57ad0 for the v99 post-notify cleanup transaction;
 * -> 0x57ad8 for the preempt-wake hint plus natural tail alignment;
 * -> 0x57b08 for the v100 D3D12 placement-fence queue state. */
/* 0x57f40 -> 0x57f48 for the append-only CDD destination batch window;
 * -> 0x57f68 for diagnostics-v100 first-failure identity;
 * -> 0x57f70 for diagnostics-v101 strict-plan failure VA;
 * -> 0x58070 for diagnostics-v102 per-primary completion evidence;
 * -> 0x58078 for the display-retirement one-shot and alignment pad;
 * -> 0x58120 for the v103 count-only UMA handoff census;
 * -> 0x58140 for the v104 ordered completion-batch proof;
 * -> 0x58150 for the v105 deferred/canonical publication census;
 * -> 0x58170 for the v106 vsync-retirement evidence;
 * -> 0x581c8 for the v107 submit-stage partition and the batched
 *    direct-page cache-maintenance window;
 * -> 0x581e0 for the v108 first-frame publication gate;
 * -> 0x581e8 for its interrupt-time deadline;
 * -> 0x58200 for the prior-event retirement wake;
 * -> 0x58220 for the per-slot address-set flags;
 * -> 0x58250 for the scanout seed window, census and policy knob;
 * -> 0x58298 for the preallocated per-submission scratch;
 * -> 0x582b0 for PresentScanout wall time;
 * -> 0x582b8 for the flip cookie validity flag;
 * -> 0x582c0 for the submit-scoped direct flush run;
 * -> 0x582d0 for the pending set-address flags and the zero-cookie refusals;
 * -> 0x582f0 for the v117 occluded-ownership census;
 * -> 0x58440 for the v118 display lifecycle census and visibility ring;
 * -> 0x58460 for the v119 mailbox-flow proof;
 * -> 0x58de0 for the v120 read-set reuse census and per-VM signatures;
 * -> 0x58e00 for the v121 final-completion preempt handoff proof;
 * -> 0x58e20 for the v121 PASSIVE scheduler-worker transaction;
 * -> 0x58f10 for the v122 submit/completion timing attribution;
 * -> 0x58f68 for the v123 materializer attribution;
 * -> 0x58fb0 for the v124 VM coherency attribution;
 * -> 0x59410 for the append-only preemption admission epoch FIFO,
 *    held-submit list, transaction state and counters;
 * -> 0x59590 for the v125 submit substage counters and direct-page table;
 * -> 0x595f8 for the v126 VM read-snapshot reuse counters;
 * -> 0x59618 for the v127 allocation CPU-cache-class census;
 * -> 0x596f0 for the v128 auxiliary RX geometry and census;
 * -> 0x59f38 for the v129 preemption timeline;
 * -> 0x59fb0 for the v130 direct-binding registry and counters;
 * -> 0x59fb8 for the v131 scheduler-notification obligation;
 * -> 0x59fe8 for the v132 submit-scoped shadow-copy epoch and counters;
 * -> 0x5a040 for the submit-resolution scratch and counters;
 * -> 0x5a050 for the v133 WC publication-path counters;
 * -> 0x5a110 for the v134 submit GPU-VA cache pointers and counters;
 * -> 0x5a170 for the v135 persistent WC certificate counters;
 * -> 0x5a1d0 for the v136 read-set range certificate counters;
 * -> 0x5a1f8 for the v137 retention range-reuse counters;
 * -> 0x5a2a8 for the v138 native-local partition and counters;
 * -> 0x5a488 for the v139 present round-trip stage and wake counters;
 * -> 0x5b0a8 for the v140 submit-to-completion latency ring and counters;
 * -> 0x5b158 for the v141 stage-1104 executable discriminator;
 * -> 0x5b380 for the v142 stage-1003 executable discriminator;
 * -> 0x5b390 for the v143 G17 render session pointer;
 * -> 0x5b600 for the v144 G17 GET_PARAMS record;
 * -> 0x5b688 for the v145 never-fail paging, SINGLE_PAGE and paging
 *    telemetry fields (0.19.17.0);
 * -> 0x5b800 for the J813 unified resource snapshot and stop transaction;
 * -> 0x5b818 for the stage E no-GPU-producer state and refusal counters;
 * -> 0x5b9a0 for producer S1's park, its AgxwSnapshotCopyV2 counters and
 *    the two S1 worker break reasons (appended; earlier offsets unchanged);
 * -> 0x5b9b8 for first-draw round 2's L2 counts (cwrc_not_scannable,
 *    l2_held_direct_cached, cwrc_direct_cached, appended to
 *    AgxwSnapshotCopyV2 inside DisplaySnapshotV2);
 * -> 0x5ba08 for the paging rules' fields, appended after
 *    DisplayWorkerBreakCountS1 (earlier offsets unchanged): the revoke's
 *    scratch and count (ruling 1), the owner waits (ruling 2), the display
 *    removal (ruling 3) and the ledger's longest walk (item 4);
 * -> 0x5ba28 for the twin reserve's diagnostics (appended);
 * -> 0x5ba30 for A13's PagingRebuildInvalidatedEntries (appended, 4 bytes
 *    and the 8-byte tail padding); part 3's PagingVirtualOpsLeft takes that
 *    padding (the size stays);
 * -> 0x5ba40 for part 4's GPU off: the dead state and its three counters
 *    (appended; they replaced the forced UPDATE's counters and waiver, the
 *    same 16 bytes);
 * -> 0x5ba50 for part 4's COPY_PAGE_TABLE_ENTRIES counters (appended);
 * -> 0x5ba58 for part 6's COPY mark counters (appended);
 * -> 0x5ba60 for part 8's twin reuse counters (appended);
 * -> 0x5ba70 for part 8's VIRTUAL not-established counters (appended);
 * -> 0x5ba78 for part 8's backing-write counters (appended);
 * -> 0x5ba88 for part 8's paging frame windows (appended);
 * -> 0x5bac0 for part 8's UPDATE one-exit counters (appended);
 * -> 0x5bac8 for part 8's VIRTUAL census (appended);
 * -> 0x5bbe8 for 178-fence's refused-fence slots and counters (appended after part 8 at the merge:
 *    RefusedFenceCompleted takes the tail padding at 0x5bac4, the 64-bit SubmitNewestFence and the
 *    slots start 8-aligned at 0x5bac8);
 * -> 0x5bd50 for 178-flips' drop record and the queue of dropped flips' owed completions
 *    (appended after 178-fence at the merge: the record at 0x5bbe8, the 64-bit generation at
 *    0x5bc48, the queue at 0x5bc50);
 * -> 0x5bd58 for part 8's paging-process one exits and COPY hole offs (ruling 1, appended);
 * -> 0x5bd70 for part 8's not-owned split (ruling 2, appended);
 * -> 0x5bd78 for part 8's ledger stamp mismatches (point 2(a), appended);
 * -> 0x5bd80 for part 8's destroyed-while-mapped counts (point 2(b), appended);
 * -> 0x5bd88 for part 8's converted VIRTUAL refusals (point 1, appended);
 * -> 0x5bd90 for part 8's UNMAP handle mismatches (P2, appended);
 * -> 0x5bd90 still with part 8's dead entries a MAP unmapped (N2, appended: the
 *    LONG takes the tail padding at 0x5bd8c);
 * -> 0x5bd98 for part 8's destroy-pending entries a MAP unmapped (appended);
 * -> 0x5bd98 still with boot 2's F1 out-of-order count (appended: the LONG
 *    takes the tail padding at 0x5bd94);
 * -> 0x5bdc0 for boot 2's M3 counters (ten LONGs appended after it, from
 *    0x5bd98; merge 8);
 * -> 0x5bdd0 for boot 2's M4 counter at 0x5bdc0 and the latched record
 *    process's two LONGs at 0x5bdc4 (merge 9: the tail at 0x5bdcc padded
 *    to 8);
 * -> 0x5bdd0 still with boot 2's C2 counter (merge 12: the LONG takes the
 *    tail padding at 0x5bdcc);
 * -> 0x5bdf8 for C2 round 3's ten LONGs from 0x5bdd0;
 * -> 0x5be18 for Option A's J813LocalPool (24 B), J813HasLocalPool (4 B) and
 *    G17LocalPoolReady (4 B) appended from 0x5bdf8 (all earlier offsets unchanged);
 * -> 0x5be28 for 0.44.0.0's HardwareCompletionPollExTimer (8 B),
 *    HardwareCompletionPollFastArmed (4 B) and tail pad (4 B) appended at 0x5be18;
 * -> 0x5be30 for DisplayCurrentScanoutSurface (8 B) appended at 0x5be28;
 * -> 0x5be68 for 0.45.0.0 Pillar 1 G17 hardware IRQ state (56 B) appended at 0x5be30;
 * -> 0x5be78 for 0.47.3.0 CompletionThread (8 B) and G17LastIrqQpc (8 B) appended at 0x5be68;
 * -> 0x5be80 for 0.47.10.0 SchedulerCompletionExTimer (8 B) appended at 0x5be78;
 * -> 0x5bea0 for 0.47.11.0 J813 multi-line IRQ IRQL/vector/sync state (32 B) appended at 0x5be80;
 * -> 0x5bea8 for 0.51.0.0 DisplaySnapshotTelemetry (8 B) appended at 0x5bea0;
 * -> 0x5beb8 for Wave 3 UatMutationGeneration (8 B) and G17PrimaryWriteCache (8 B) appended at 0x5bea8;
 * -> 0x5bec0 for Wave 4 DisplayFlipThread (8 B) appended at 0x5beb8;
 * -> 0x5bec8 for UmaDedicatedVramSize (8 B) appended at 0x5bec0;
 * -> 0x5bef8 (+0x30) for ntasi_asc_ops v8 post-office callbacks (d897b894:
 *    +0x18 in Display.Rtkit and +0x18 in GPU Rtkit);
 * -> 0x5bf10 (+0x18) for PagingSinglePageFallback* telemetry (5b0fdbdb);
 * -> 0x5c028 (+0x118) for T6000/G13S unified-windows fields (PR #76);
 * -> 0x5c038 (+0x10) for CpuAuthShadowHead/AllocCount/PageCount;
 * -> 0x5c040 (+0x08) for NonPrimaryCpuVisibleShadowCount/Pad;
 * -> 0x5c0d8 (+0x98) for Boot 15 DisplayVsyncLastHwQpc, DisplayPendingSubmitQpc,
 *    DisplayPresentSubmitting/Pad, and DisplaySurfaceColorCache[8];
 * -> 0x5c108 (+0x30) for the G15H CreateDevice/DestroyDevice evidence;
 * -> 0x5d4a8 (+0x13a0) for VideoNodes[4] (Decode / Encode / Copy / VideoProc);
 * -> +0x18 across Display-following fields for J313 AppleDisplay/AppleDart
 *    direct-session T8020 DART params & stream-aware invalidate (+0x08 in
 *    asi_direct_session_ops + 2 * 0x08 in ntasi_dart_handoff_runtime);
 * -> +0x100 across all post-Display fields for WDDM 2.1 (0x6003) -> WDDM 2.4
 *    (0x9006) uplift (2 * +0x80 for AGXW_ADAPTER::DxgkInterface and embedded
 *    APPLE_DISPLAY_DEVICE::DxgkInterface, 16 callbacks added in 2.2/2.3/2.4);
 * -> +0x58 after DisplayApertureRemovalEvent for 0.1.922.0/0.1.923.0 submit-wide
 *    ShadowCopyInQueue, shadow copy telemetry, and ShadowCopyWorkers pointer;
 * -> +0x20 at TdrInPlaceRecoveryStage/Identity and +0x40 across post-Display
 *    fields after PR #121 DCP S2R fields and ASCWrap v8 mailbox_read/write_pair
 *    in asi_direct_session_ops;
 * -> +0x08 appended at tail for TunableScanoutPrimaryOnly (4 B) and
 *    DisplayNonPrimaryScanoutCount (4 B);
 * -> AllocationShadowGpuAuth* and DisplayVsyncTimerLock appended at tail. */
_Static_assert(FIELD_OFFSET(AGXW_ADAPTER, VideoNodes) == 0x5c260u,
               "AGXW_ADAPTER VideoNodes append offset");
_Static_assert(FIELD_OFFSET(AGXW_ADAPTER, TopoBlankTimer) ==
                   0x5c260u + sizeof(AGXW_VIDEO_NODE_STATE) * AGXW_VIDEO_NODE_COUNT,
               "AGXW_ADAPTER TopoBlank append offset");
_Static_assert((FIELD_OFFSET(AGXW_ADAPTER, SubmitSyncTotalUs) & 7u) == 0u,
               "AGXW_ADAPTER shadow copy 64-bit interlocked alignment");
_Static_assert((FIELD_OFFSET(AGXW_ADAPTER, DeviceCreateLastFailTime) & 7u) == 0u,
               "AGXW_ADAPTER G15H 64-bit interlocked alignment");
/* ARM64 64-bit interlocked operations need natural alignment. */
_Static_assert(FIELD_OFFSET(AGXW_ADAPTER, SubmitNewestFence) == 0x5bc50u &&
                   (FIELD_OFFSET(AGXW_ADAPTER, RefusedFences) & 7u) == 0u,
               "AGXW_ADAPTER refused-fence slots offset and alignment");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, SubmitComputeExecFailureCount) == 0x5b2e0u,
    "AGXW_ADAPTER compute executable failure offset");
_Static_assert(
    (FIELD_OFFSET(AGXW_ADAPTER, PreemptAdmissionRundown) & 7u) == 0u,
    "preemption admission rundown must be naturally 64-bit aligned");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, PreemptAdmissionRundown) == 0x59138u,
    "AGXW_ADAPTER preemption admission offset");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, CreateAllocationFailureCount) == 0x574c0u,
    "AGXW_ADAPTER CreateAllocation failure offset");
_Static_assert(FIELD_OFFSET(AGXW_ADAPTER, TdrInPlaceRecoveryStage) == 0x51b0u,
               "AGXW_ADAPTER TDR offset");
_Static_assert(FIELD_OFFSET(AGXW_ADAPTER, Identity) == 0x5510u,
               "AGXW_ADAPTER identity offset");
_Static_assert(FIELD_OFFSET(AGXW_ADAPTER, SubmitDiagGeneration) == 0x48050u,
               "AGXW_ADAPTER submit offset");
_Static_assert(FIELD_OFFSET(AGXW_ADAPTER, SubmitRenderGeneration) == 0x4858cu,
               "AGXW_ADAPTER render offset");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, SubmitBarrierElisionAttemptCount) == 0x49824u,
    "AGXW_ADAPTER barrier offset");
_Static_assert(FIELD_OFFSET(AGXW_ADAPTER, SubmitRenderTdrGeneration) == 0x49868u,
               "AGXW_ADAPTER render TDR offset");
_Static_assert(FIELD_OFFSET(AGXW_ADAPTER, CompletionPoisoned) == 0x55b70u,
               "AGXW_ADAPTER completion offset");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, MailboxApplicationRingHighWater) == 0x585c8u,
    "AGXW_ADAPTER v119 mailbox tail offset");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, MailboxWorkerRetryArmFailureCount) == 0x585e4u,
    "AGXW_ADAPTER v119 mailbox tail end");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, SubmitReadSetReuseSamples) == 0x585e8u,
    "AGXW_ADAPTER v120 read-set tail offset");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, SubmitReadSetValidVmMask) == 0x58f60u,
    "AGXW_ADAPTER v120 read-set tail end");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, PreemptCompletionTailAttempts) == 0x58f68u,
    "AGXW_ADAPTER v121 preempt-tail offset");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, PreemptCompletionTailOrderFailures) ==
        0x58f80u,
    "AGXW_ADAPTER v121 preempt-tail order-failure offset");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, SchedulerWorkerDispatches) == 0x58f88u,
    "AGXW_ADAPTER v121 scheduler-worker offset");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, SchedulerWorkerOrderFailures) == 0x58fa4u,
    "AGXW_ADAPTER v121 scheduler-worker tail offset");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, SubmitPerfPhaseCalls) == 0x58fa8u,
    "AGXW_ADAPTER v122 submit phases offset");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, ReadRetentionReleaseTicks) == 0x59090u,
    "AGXW_ADAPTER v122 attribution tail end");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, MaterializeCoreCalls) == 0x59098u,
    "AGXW_ADAPTER v123 materializer offset");
_Static_assert(
    FIELD_OFFSET(AGXW_ADAPTER, MaterializeVmClearBytes) == 0x590e8u,
    "AGXW_ADAPTER v123 materializer tail end");

#define AGXW_DEVICE_MAGIC 0x44565847u /* 'GXVD' */
#define AGXW_CONTEXT_MAGIC 0x54584347u /* 'GCXT' */
#define AGXW_PAGING_DMA_TOKEN_MAGIC 0x30504741u /* 'AGP0' */
#define AGXW_PAGING_DMA_TOKEN_VERSION 1u
#define AGXW_PAGING_DMA_TOKEN_SIZE 8u

typedef struct _AGXW_USER_UAT_STATE AGXW_USER_UAT_STATE,
                                    *PAGXW_USER_UAT_STATE;

typedef struct _AGXW_DEVICE {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    HANDLE RuntimeHandle;
    HANDLE KmdProcess;
    ULONG Pasid;
    ULONG CreateFlags;
    uint32_t VmId;
    ULONG OpenAllocationCount;
    ULONG SystemContextCount;
    ULONG InternalContextCount;
    BOOLEAN SystemProcessOwner;
    BOOLEAN SystemDevice;
    BOOLEAN GdiDevice;
    PAGXW_USER_UAT_STATE UserUatState;
    /* Per-VM direct-only read/write-range 512-set x 2-way hash cache for
     * AgxwPrimaryWritesAcquireLocked (DeviceLock held). Keyed on
     * (UatMutationGeneration, VmUatGen, AllocationShadowLookupGeneration) with
     * O(1) DirectReadRangeCacheEpoch invalidation. Each valid entry proves
     * [StartVa, EndVa) contains zero shadow, primary, or DirectScanout leaves
     * under the current UAT and shadow generations. */
    uint64_t DirectReadRangeCacheUatGen;
    uint64_t DirectReadRangeCacheShadowGen;
    uint32_t DirectReadRangeCacheEpoch;
    uint32_t DirectReadRangeCacheVictim;
    struct agxw_direct_range_cache_slot DirectReadRangeCache[AGXW_DIRECT_RANGE_CACHE_SETS]
                                                            [AGXW_DIRECT_RANGE_CACHE_WAYS];
} AGXW_DEVICE, *PAGXW_DEVICE;

#define AGXW_PROCESS_MAGIC 0x50585847u /* 'GXXP' */
#define AGXW_ADMISSION_TRACE_MAGIC 0x41584741u /* 'AGXA', little-endian */
#define AGXW_ADMISSION_TRACE_VERSION 1u
#define AGXW_ADMISSION_TRACE_VALUE_NAME L"AgxwAdmissionTrace"

enum agxw_admission_stage {
    AGXW_ADMISSION_CREATE_PROCESS = 1u,
    AGXW_ADMISSION_CREATE_DEVICE = 2u,
    AGXW_ADMISSION_CREATE_CONTEXT = 3u,
    AGXW_ADMISSION_DISPLAY_RESOURCE = 4u,
    AGXW_ADMISSION_DISPLAY_START = 5u,
    AGXW_ADMISSION_STANDARD_ALLOCATION = 6u,
    AGXW_ADMISSION_CREATE_ALLOCATION = 7u,
    AGXW_ADMISSION_OPEN_ALLOCATION = 8u,
    AGXW_ADMISSION_DESCRIBE_ALLOCATION = 9u
};

struct agxw_admission_trace {
    UINT32 Magic;
    UINT32 Version;
    UINT32 StructSize;
    UINT32 Stage;
    UINT32 Detail;
    INT32 Status;
    UINT32 Arg0;
    UINT32 Arg1;
    UINT32 Arg2;
    UINT32 Reserved;
};

_Static_assert(sizeof(struct agxw_admission_trace) == 40u,
               "admission telemetry ABI drift");

/* 0.19.18.0 (FAILURE-MODES-refusal-evidence.md K1): no kernel pointer or
 * handle is persisted, journaled or returned in a diagnostic record. A field
 * that recorded one keeps its layout and is written as 0; its companion
 * (null flag, kind, ordinal, id) says what is known. */
#define AGXW_DIAG_NO_POINTER(p) ((void)(p), (uint64_t)0u)

typedef struct _AGXW_PROCESS {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    struct _AGXW_PROCESS *Next;
    HANDLE DxgkProcess;
    HANDLE OwnerProcessId;
    ULONG Flags;
    ULONG Pasid;
    ULONG NumPasid;
    ULONG DeviceReferences;
    /* DeviceLock-owned count of live kernel lightweight contexts whose
     * allocationless 64-KiB paging DMA pool may use this process's isolated
     * twin. The backing is allocated before the process is published and is
     * released only after every device/context/root reference is gone. */
    ULONG PagingDmaContextReferences;
    PVOID PagingDmaTwinCpuAddress;
    PHYSICAL_ADDRESS PagingDmaTwinPhysicalAddress;
    uint64_t RootPhysicalAddress;
    UINT RootEntries;
    /* Monotonic adapter-local identity. A recycled process pointer can never
     * authenticate a stale direct-page cache-class binding. */
    ULONG64 DirectBindingGeneration;
    /* Every semantic direct binding change advances this DeviceLock-owned
     * epoch. UINT64_MAX retires certification for the process instead of
     * wrapping to an old certificate value. */
    ULONG64 DirectBindingMutationGeneration;
    /* Exact DeviceLock-owned count of live direct-binding entries owned by
     * this process; enables O(1) skip and early-exit teardown. */
    ULONG DirectBindingLiveCount;
    /* G17 render (security fix 1a): the driver range's per-process VA
     * reservation (AGXW_G17_RESERVATION_*) and what dxgkrnl returned. */
    LONG G17Reservation;
    NTSTATUS G17ReservationStatus;
    uint64_t G17ReservedBase;
    /* 0.19.17.0 never-fail paging (DeviceLock): level-0 updates dropped in
     * this process, which refuse every G17 submit of its devices while
     * nonzero, and the first one's VA, detail, operation, level and flags. */
    LONG G17DroppedUpdates;
    ULONG G17FirstDropDetail;
    uint64_t G17FirstDropVa;
    ULONG G17FirstDropOperation;
    ULONG G17FirstDropLevel;
    ULONG G17FirstDropFlags;
    /* The twin reserve's diagnostics (the coordinator's decision of
     * 2026-11-21: the reserve stays 4,096), DeviceLock: the live page-table
     * twins this process owns and their high-water
     * (AgxwPageTableTwinOwnerNoteLocked). */
    ULONG PageTableTwins;
    ULONG PageTableTwinHighWater;
    /* Boot 2 (M3), appended, DeviceLock: a valid entry of this process
     * changed after its first accepted G17 submit (walked); its submits are
     * refused by the mark, and each refusal counted. */
    BOOLEAN WalkedChangeMarked;
    /* DeviceLock-owned counts of live shadow/primary UAT leaf PTEs mapped in
     * this process's hardware page-table twins. When UnattributedShadowUatLeaves
     * is 0, NonPrimaryShadowUatLeafCount == 0 proves this process has zero
     * non-primary UMA shadow slabs mapped, and ShadowUatLeafCount == 0 proves
     * it has neither shadow slabs nor primary/DirectScanout leaves mapped. */
    ULONG ShadowUatLeafCount;
    ULONG NonPrimaryShadowUatLeafCount;
} AGXW_PROCESS, *PAGXW_PROCESS;

struct _AGXW_FENCE_DEPENDENCY_SUBMIT;

typedef struct _AGXW_CONTEXT {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    PAGXW_DEVICE Device;
    HANDLE RuntimeHandle;
    uint32_t ContextId;
    uint32_t Generation;
    BOOLEAN SystemContext;
    BOOLEAN InternalContext;
    BOOLEAN GdiContext;
    BOOLEAN IsVideoNodeContext;
    UINT NodeOrdinal;
    /* FenceDependencyLock owns these three fields.  They are deliberately on
     * the runtime context rather than in a global hash: the D3D12 queue's WDDM
     * context is already the scheduler ordering domain. */
    struct _AGXW_FENCE_DEPENDENCY_SUBMIT *FenceDependencyHead;
    struct _AGXW_FENCE_DEPENDENCY_SUBMIT *FenceDependencyTail;
    BOOLEAN FenceDependencyActive;
} AGXW_CONTEXT, *PAGXW_CONTEXT;

/*
 * DxgkDdiPresent builds this fixed scheduler-owned record for the privileged
 * GDI context.  The allocation handles remain live through Patch because the
 * matching Present allocation-list references own the packet.  Patch is the
 * first boundary at which VidMm supplies resident aperture addresses; it
 * executes the CPU fallback there and records a terminal consumed by the
 * no-fail legacy SubmitCommand callback.
 */
#define AGXW_CDD_PRESENT_MAX_RECTS 64u
#define AGXW_CDD_DMA_MAGIC UINT32_C(0x50444443) /* 'CDDP' */
#define AGXW_USER_BLT_DMA_MAGIC UINT32_C(0x544C4255) /* 'UBLT' */
#define AGXW_CDD_DMA_VERSION 2u
#define AGXW_CDD_DMA_FLAG_BLT UINT32_C(0x1)
#define AGXW_CDD_DMA_FLAG_COLOR_FILL UINT32_C(0x2)
#define AGXW_USER_BLT_FLAG_SRC_LOCAL UINT32_C(0x100)
#define AGXW_USER_BLT_FLAG_DST_LOCAL UINT32_C(0x200)
#define AGXW_USER_BLT_FLAG_SRC_APERTURE UINT32_C(0x400)
#define AGXW_USER_BLT_FLAG_DST_APERTURE UINT32_C(0x800)
#define AGXW_CDD_REJECT_DIRECT_FLIP_ONLY 1u
#define AGXW_CDD_DMA_STATE_BUILT 1u
#define AGXW_CDD_DMA_STATE_PATCHED 2u
#define AGXW_CDD_DMA_STATE_FAILED 3u

typedef struct _AGXW_CDD_DMA_MARKER {
    ULONG Magic;
    ULONG Version;
    ULONG StructSize;
    ULONG Flags;
    uint64_t SourceApertureOffset;
    uint64_t DestinationApertureOffset;
} AGXW_CDD_DMA_MARKER, *PAGXW_CDD_DMA_MARKER;

typedef struct _AGXW_CDD_DMA_PRIVATE {
    ULONG Magic;
    ULONG Version;
    ULONG StructSize;
    ULONG Flags;
    HANDLE SourceAllocation;
    HANDLE DestinationAllocation;
    UINT RectCount;
    UINT Color;
    RECT SourceRect;
    RECT DestinationRect;
    RECT DestinationRects[AGXW_CDD_PRESENT_MAX_RECTS];
    volatile LONG State;
    volatile LONG Status;
    uint64_t SourceApertureOffset;
    uint64_t DestinationApertureOffset;
    /* v2.  The GDI context declares Caps.NoPatchingRequired, so dxgkrnl never
     * calls DxgkDdiPatch and never places these allocations in the aperture
     * segment -- it addresses them by GPU virtual address instead.  The
     * unified direct-scanout driver retires these compatibility packets
     * without executing their CPU copy; the fields remain ABI-stable so an
     * already-built packet can be retired during the transition to flips.
     * DXGK_PRESENTALLOCATIONINFO's
     * AllocationVirtualAddress is the only handle we are given on it.  Zero
     * means dxgkrnl supplied no VA for that surface. */
    uint64_t SourceVirtualAddress;
    uint64_t DestinationVirtualAddress;
} AGXW_CDD_DMA_PRIVATE, *PAGXW_CDD_DMA_PRIVATE;

_Static_assert(sizeof(AGXW_CDD_DMA_MARKER) == 32u,
               "CDD DMA marker ABI drift");
_Static_assert(sizeof(AGXW_CDD_DMA_PRIVATE) == 1136u,
               "CDD DMA private ABI drift");

/* Immutable submit snapshot. The CPU aliases in Rings remain valid only
 * while DeviceLock is held; no caller may cache them past that boundary. */
typedef struct _AGXW_SUBMIT_CONTEXT_VIEW {
    uint32_t ContextId;
    uint32_t ContextGeneration;
    uint32_t QueueGeneration;
    uint32_t VmId;
    uint32_t Priority;
    uint32_t FirmwareQueueId;
    uint64_t UscExecBase;
    struct ntasi_agx_g14x_queue_backing_config Queue;
    struct agxw_queue_buffer_materialized Buffer;
    struct ntasi_agx_event_backing_config Events;
    struct ntasi_agx_submission_ring_live Rings;
} AGXW_SUBMIT_CONTEXT_VIEW, *PAGXW_SUBMIT_CONTEXT_VIEW;

enum agxw_start_mode AgxwReadStartMode(_In_ DEVICE_OBJECT *PhysicalDeviceObject);
VOID AgxwWriteProbeResult(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_probe_result *Result,
    _In_ enum agxw_diagnostics_persistence_reason Reason);
VOID AgxwCapturePagingDiagnostics(
    _In_ PAGXW_ADAPTER Adapter,
    _Out_ struct agxw_paging_diagnostics *Diagnostics);
VOID AgxwWritePagingDiagnostics(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_paging_diagnostics *Diagnostics);
VOID AgxwWriteVaInterlockDiagnostics(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ PAGXW_ADAPTER Adapter);
VOID AgxwVaDiagFlushIfDirty(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ enum agxw_diagnostics_persistence_reason Reason);
/* 0.19.17.0 paging evidence (FAILURE-MODES-singlepage.md), PASSIVE with no
 * lock held: the named parts of the persisted record set, cheaper than the
 * whole AgxwWriteVaInterlockDiagnostics set. */
#define AGXW_PAGING_EVIDENCE_DROP_COUNTER 0x1
#define AGXW_PAGING_EVIDENCE_SINGLE_PAGE 0x2
#define AGXW_PAGING_EVIDENCE_SHADOW 0x4
#define AGXW_PAGING_EVIDENCE_GROUPS 0x8
/* The twin reserve: in use, high-waters, the last exhaustion's process. */
#define AGXW_PAGING_EVIDENCE_TWINS 0x10
/* Part 8: the one exit's counters and the operation census (Probe.c). */
#define AGXW_PAGING_EVIDENCE_PART8 0x20
/* Part 8: the operation census (throttled like GROUPS). */
#define AGXW_PAGING_EVIDENCE_CENSUS 0x40
VOID AgxwWritePagingEvidence(
    _In_ PAGXW_ADAPTER Adapter, _In_ ULONG What, _In_ BOOLEAN Flush);
/* 0.19.18.0 (FAILURE-MODES-refusal-evidence.md P1-P4): AgxwRefusalRecord
 * (when Record != NULL) and AgxwRefusalCount; PASSIVE, no driver lock.
 * Returns the record write's status (the count's without a record). */
struct agxw_g17_refusal_record;
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS AgxwWriteG17RefusalEvidence(
    _In_ PAGXW_ADAPTER Adapter,
    _In_opt_ const struct agxw_g17_refusal_record *Record,
    _In_ ULONG Count, _In_ BOOLEAN Flush);
/* Always-overwritten companion to AgxwWriteFirstFullStartResult(): records the
 * MOST RECENT full start, which is the only way a PnP restart failure leaves
 * any AGX-side evidence at all. */
/* One millisecond of reset settle at the one-microsecond-per-poll service
 * callback this driver uses, matching the bounded-stop contract. */
#define AGXW_ASC_RESET_SETTLE_POLLS 1000u

/* Restart diagnostics: which AgxwAcquirePowerDomains precondition refused
 * (one bit each), and what the inherited-state reconcile actually did. */
extern volatile LONG AgxwPowerGateRefuseMask;
extern volatile LONG AgxwRestartAdoptedCount;
extern volatile LONG AgxwRestartAdoptDownStatus;
extern volatile LONG AgxwRestartRecoveryCleared;
/* Resource-acquire forensics.
 *
 * File scope, not AGXW_ADAPTER fields, for two reasons that both matter here:
 * the adapter's crash-decoder anchors must not move, and a devnode that fails
 * StartDevice has no adapter to interrogate anyway. These reach the driver key
 * beside the full-start record, which is readable over SSH with no GPU. */
extern volatile LONG AgxwResourceAcquireFailureSite;
extern volatile LONG AgxwResourceAcquireInterruptCount;
extern volatile LONG AgxwResourceAcquireDisplayInterruptCount;
extern volatile LONG AgxwResourceAcquireFirstDisplayVector;
extern volatile LONG AgxwResourceAcquireFinalizeResult;
extern volatile LONG AgxwResourceAcquireMemoryCount;
extern volatile LONG AgxwResourceAcquireDisplayResult;
extern volatile LONG AgxwResourceAcquireDisplayDegraded;
extern volatile LONG AgxwRestartAscInherited;
extern volatile LONG AgxwRestartAscStopStatus;
extern volatile LONG AgxwRestartEscalatedCount;
extern volatile LONG AgxwRestartDriveAfrStatus;
extern volatile LONG AgxwRestartDriveAfrObserved;
extern volatile LONG AgxwRestartDriveGfxStatus;
extern volatile LONG AgxwRestartDriveGfxObserved;
extern volatile LONG AgxwRestartGfxDownStatus;
extern volatile LONG AgxwRestartGfxDownObserved;
extern volatile LONG AgxwRestartGfxCycleStatus;
extern volatile LONG AgxwRestartGfxCycleObserved;
extern volatile LONG AgxwPowerAcquireCount;
extern volatile LONG AgxwFirstAcquireAfr;
extern volatile LONG AgxwFirstAcquireGfx;
extern volatile LONG AgxwLastUatResult;
extern volatile LONG AgxwFirmwareStartFlags;
extern volatile LONG AgxwFirmwareStartResult;
extern volatile LONG AgxwFirmwarePlatformStatus;
extern volatile LONG AgxwStartIsRestart;

/* Submit drain gate: how long stop waits for in-flight submits to finish.
 * 5 ms steps; stage B: bounded at AGXW_KMD_SUBMIT_DRAIN_MS (10 s) on the
 * interrupt clock instead of 400 counted sleeps (agxw_kmd_wait.h). */
#define AGXW_SUBMIT_DRAIN_POLL_MS 5
extern volatile LONG AgxwRestartKernelRootCleared;
extern volatile LONG AgxwPowerAutoSkipped;
extern volatile LONG AgxwLiveRestartRefusedCount;

/* Escalated restart budget: 40ms at 20us granularity.  Two thousand reads is
 * a bounded, passive-level cost paid once per failed parity attempt. */
#define AGXW_PMGR_ESCALATED_DRIVE_US 40000u
#define AGXW_PMGR_ESCALATED_INTERVAL_US 20u

BOOLEAN AgxwReadDriverKeyDword(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ PCWSTR Name,
    _Out_ ULONG *Value);

BOOLEAN AgxwDisplayScanoutIsLiveForAllocation(
    PAGXW_ADAPTER Adapter, HANDLE Allocation);

BOOLEAN AgxwClaimUptimeMarkerNamed(_In_ PCWSTR KeyPath);
BOOLEAN AgxwClaimUptimeStartMarker(VOID);
BOOLEAN AgxwClaimStartDeviceMarker(VOID);
/* J813: polled G17 two-processor firmware startup (AppleAgxWddmUnifiedGpu.c). */
/* AGXW_START_MODE_G17_RENDER: admit, map and boot the G17 firmware and keep
 * the session in Adapter->G17Session. PASSIVE_LEVEL. */
NTSTATUS AgxwG17BootSession(PAGXW_ADAPTER Adapter, const DXGKRNL_INTERFACE *DxgkInterface);
/* J715 (M4, G16G): the same for the agx16 firmware session on fixed T8132
 * addresses (AppleAgxWddmUnifiedGpu.c over AppleAgxWddmJ715Gpu.c). */
NTSTATUS AgxwJ715BootSession(PAGXW_ADAPTER Adapter);
struct agxw_j715_probe;
struct agxw_g17_boot_trace;
/* The J715 records (AgxwJ715Probe, AgxwBootTrace, AgxwBootOutcome) in the
 * driver key (AppleAgxWddmJ715.c). PASSIVE_LEVEL. */
VOID AgxwJ715PersistRecord(PAGXW_ADAPTER Adapter, const struct agxw_j715_probe *Probe,
                           const struct agxw_g17_boot_trace *Trace, NTSTATUS Outcome);
/* G6 (part 2): the J715 render start's experiment gates (AppleAgxWddmJ715.c), off by default. ApplyGates:
 * read once from AgxwG17PublishParams with the session idle; turns on what they ask for and returns the GET_PARAMS
 * feature bits that go with it (0 without a gate). PersistGated: the journal flush's part, what they turned on,
 * and the render room record (AgxwJ715Room) at every flush.
 * PASSIVE_LEVEL. */
struct agxw_g17_boot;
struct agxw_g17_job;
uint64_t AgxwJ715ApplyGates(PAGXW_ADAPTER Adapter, struct agxw_g17_boot *Boot);
VOID AgxwJ715PersistGated(PAGXW_ADAPTER Adapter, HANDLE Key, struct agxw_g17_boot *Boot,
                          const struct agxw_g17_job *Job);
#if APPLE_DISPLAY_DIRECT_SESSION
/* After a successful AgxwG17BootSession: returns enum asi_dcp_proto_override
 * corresponding to the booted macOS GPU firmware (V27_3 on 26C60/26C62, V27_2
 * on T8142 26B123, or NONE to keep the board default). */
uint32_t AgxwG17GetDetectedDcpProtoOverride(PAGXW_ADAPTER Adapter);
#endif
/* After a successful AgxwG17BootSession: build GET_PARAMS from the measured
 * identity and publish the matching adapter identity. A refusal leaves
 * GET_PARAMS answering ENODEV (the winsys then enumerates no device). */
VOID AgxwG17PublishParams(PAGXW_ADAPTER Adapter);
/* Consume the one-shot AgxwRenderArm; anything but STATUS_SUCCESS means
 * the start must fail closed before touching hardware. */
NTSTATUS AgxwG17ConsumeRenderArm(PAGXW_ADAPTER Adapter);
NTSTATUS AgxwG17ConsumeUnifiedArm(PAGXW_ADAPTER Adapter);

/* ---- AGXW_START_MODE_G17_RENDER: WDDM glue (AppleAgxWddmUnifiedRender.c) ------------ */
/* Backend identity is separate from presentation mode: FULL retains its
 * display DDIs while using the admitted J813 G17 session for GPU operations. */
static __forceinline uint32_t AgxwUnifiedExpectedProfileId(const AGXW_ADAPTER *Adapter)
{
    if (Adapter == NULL)
        return AGXW_PROFILE_G14;
    if (Adapter->UnifiedProfileId != 0u)
        return Adapter->UnifiedProfileId;
    if (Adapter->IsJ804Unified)
        return AGXW_PROFILE_J804;
    if (Adapter->IsJ313Unified)
        return AGXW_PROFILE_J313;
    if (Adapter->IsJ516cUnified)
        return AGXW_PROFILE_J516C;
    return AGXW_PROFILE_J813;
}
static __forceinline BOOLEAN AgxwIsUnifiedOwner(const AGXW_ADAPTER *Adapter)
{
    return Adapter != NULL && Adapter->StartMode == AGXW_START_MODE_FULL &&
           Adapter->J813UnifiedResourcesReady && Adapter->HardwareProfile != NULL &&
           agxw_profile_is_unified(Adapter->HardwareProfile) &&
           Adapter->HardwareProfile->id == AgxwUnifiedExpectedProfileId(Adapter);
}
static __forceinline BOOLEAN AgxwIsJ516cUnifiedOwner(const AGXW_ADAPTER *Adapter)
{
    return AgxwIsUnifiedOwner(Adapter) &&
           Adapter->HardwareProfile->id == AGXW_PROFILE_J516C;
}
static __forceinline BOOLEAN AgxwIsJ514sUnifiedOwner(const AGXW_ADAPTER *Adapter)
{
    return AgxwIsUnifiedOwner(Adapter) &&
           Adapter->HardwareProfile->id == AGXW_PROFILE_J514S;
}
static __forceinline BOOLEAN AgxwIsJ313UnifiedOwner(const AGXW_ADAPTER *Adapter)
{
    return AgxwIsUnifiedOwner(Adapter) &&
           Adapter->HardwareProfile->id == AGXW_PROFILE_J313;
}
static __forceinline BOOLEAN AgxwIsJ804UnifiedOwner(const AGXW_ADAPTER *Adapter)
{
    return AgxwIsUnifiedOwner(Adapter) &&
           Adapter->HardwareProfile->id == AGXW_PROFILE_J804;
}
static __forceinline BOOLEAN AgxwIsSingleAscUnifiedOwner(const AGXW_ADAPTER *Adapter)
{
    return AgxwIsUnifiedOwner(Adapter) &&
           agxw_profile_is_single_asc(Adapter->HardwareProfile);
}
/* G13/G14/G15/G16 GPU UAT table walkers do not snoop CPU data caches
 * (Linux asahi mmu.rs clean_poc: true). Clean modified UAT table lines to PoC. */
static __forceinline BOOLEAN AgxwNeedsUatTableClean(const AGXW_ADAPTER *Adapter)
{
    return Adapter != NULL && agxw_profile_needs_uat_clean(Adapter->HardwareProfile);
}
static __forceinline VOID AgxwCleanDcachePoc(const VOID *Ptr, SIZE_T Len)
{
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
    if (Ptr != NULL && Len != 0u) {
        uintptr_t addr = (uintptr_t)Ptr & ~(uintptr_t)63u;
        uintptr_t end = (uintptr_t)Ptr + Len;
        __dsb(_ARM64_BARRIER_ISHST);
        while (addr < end) {
            __asm__ __volatile__("dc cvac, %0" :: "r"(addr) : "memory");
            addr += 64u;
        }
        __dsb(_ARM64_BARRIER_SY);
    }
#else
    UNREFERENCED_PARAMETER(Ptr);
    UNREFERENCED_PARAMETER(Len);
#endif
}
static __forceinline BOOLEAN AgxwUsesAgx3Backend(const AGXW_ADAPTER *Adapter)
{
    return Adapter != NULL && Adapter->G17Session != NULL &&
           (Adapter->StartMode == AGXW_START_MODE_G17_RENDER ||
            AgxwIsUnifiedOwner(Adapter));
}
/* Option A: TRUE only on G17 after AgxwG17InitializeLocalPool validated,
 * cache-hygiene-cleaned, and published the 17th AURA8171 reserved pool. */
static __forceinline BOOLEAN AgxwG17LocalPoolReady(const AGXW_ADAPTER *Adapter)
{
    return Adapter != NULL && AgxwUsesAgx3Backend(Adapter) &&
           InterlockedCompareExchange(
               (volatile LONG *)&Adapter->G17LocalPoolReady, 0, 0) != 0 &&
           Adapter->BackingPoolPartition.vidmm_local_size != 0u;
}
/* Historical callers that specifically test the render-only public mode. */
static __forceinline BOOLEAN AgxwIsG17Render(const AGXW_ADAPTER *Adapter)
{
    return Adapter != NULL && Adapter->StartMode == AGXW_START_MODE_G17_RENDER &&
           Adapter->G17Session != NULL;
}
struct agxw_g17_boot;
struct agxw_g17_job;
struct agxw_g17_job_ops;
/* Session accessors (AppleAgxWddmUnifiedGpu.c). NULL outside G17_RENDER. */
struct agxw_g17_boot *AgxwG17SessionBoot(PAGXW_ADAPTER Adapter);
NTSTATUS AgxwG17SessionStopRetained(PAGXW_ADAPTER Adapter);
/* DeviceLock held, PASSIVE: the GPU off's steps 2-4 (AppleAgxWddmUnifiedGpu.c). */
NTSTATUS AgxwG17SessionGpuOffLocked(PAGXW_ADAPTER Adapter, ULONG *Step, ULONG64 *Last);
/* DeviceLock held, PASSIVE: cleanly halt ASC, disarm G17IrqArmed, and power off
 * PMGR_GFX/AFR/GPX for S4/Fast Startup suspend without marking the GPU dead. */
NTSTATUS AgxwG17SessionSuspendGpuOffLocked(PAGXW_ADAPTER Adapter);
/* DeviceLock held, PASSIVE: the session after hibernation. PowerLost is 0 while
 * the firmware still runs, else an AGXW_G17_POWER_LOST_* reason. */
ULONG AgxwG17SessionPowerLostLocked(PAGXW_ADAPTER Adapter);
NTSTATUS AgxwG17SessionColdRestartLocked(PAGXW_ADAPTER Adapter);
const uint8_t *AgxwG17SessionGfxData(PAGXW_ADAPTER Adapter);
PVOID *AgxwG17SessionRenderSlot(PAGXW_ADAPTER Adapter);
PAGXW_ADAPTER AgxwG17SessionPlatformAdapter(void *PlatformContext);
BOOLEAN AgxwG17SessionJobOps(PAGXW_ADAPTER Adapter, struct agxw_g17_job_ops *Ops);
PUCHAR AgxwG17SessionAllocate(SIZE_T Size, BOOLEAN WriteCombined, uint64_t *Physical);
VOID AgxwG17SessionTlbiAll(VOID);
VOID AgxwG17SessionTlbiAsid(uint32_t Asid);
VOID AgxwG17SessionPersistJob(PAGXW_ADAPTER Adapter, struct agxw_g17_job *Job, LONG Result);
/* Job memory pool (FAILURE-MODEL.md A7, AppleAgxWddmUnifiedGpu.c): contiguous
 * write-combined blocks for agxw_g17_job_memory_plan, made by a system work
 * item outside every DDI and DeviceLock; job allocations take an exact match
 * or allocate live, never waiting. Blocks are never freed. */
typedef struct _AGXW_G17_POOL_COUNTERS {
    ULONG Hits;         /* job allocations served from the pool */
    ULONG Live;         /* job allocations made live (pool misses) */
    ULONG64 LiveUs;     /* time spent in those live allocations */
    LONG PrewarmStatus; /* last finished pass; STATUS_PENDING before the first */
} AGXW_G17_POOL_COUNTERS;
/* End of a successful G17 render start, PASSIVE: queue the first pass. */
VOID AgxwG17SessionStartPrewarm(PAGXW_ADAPTER Adapter);
/* Any IRQL <= DISPATCH: queue a pass that refills taken slots. */
VOID AgxwG17SessionPoolRefill(PAGXW_ADAPTER Adapter);
VOID AgxwG17SessionPoolCounters(PAGXW_ADAPTER Adapter, AGXW_G17_POOL_COUNTERS *Counters);
struct agxw_g17_perf_snapshot;
VOID AgxwG17SessionPmcCounters(PAGXW_ADAPTER Adapter, ULONG *Raised, LONG *Status);
BOOLEAN AgxwG17SessionReadPerf(PAGXW_ADAPTER Adapter, struct agxw_g17_perf_snapshot *Out);
BOOLEAN AgxwG17RenderVmBusyLocked(PAGXW_ADAPTER Adapter, uint32_t VmId);
/* G15H teardown evidence (DestroyDevice, PASSIVE). BusyAtEntry: the VM had
 * G17 work in flight or queued when DestroyDevice began; PredrainMs: how long
 * the unlocked pre-drain waited; Expired: it ran out of budget still busy. */
VOID AgxwG17RenderNoteDestroyPredrain(PAGXW_ADAPTER Adapter, BOOLEAN BusyAtEntry,
                                      ULONG PredrainMs, BOOLEAN Expired);
/* DeviceLock held, PASSIVE. A departing device's G17 VM that is not on the
 * firmware: its never-published submits are cancelled and their fences
 * retired in ring order (dxgkrnl's node fence keeps advancing; nothing of
 * them ever ran). Returns the number of submits cancelled; 0 when the VM is
 * in flight (its work must drain or be recovered instead) or has none. */
ULONG AgxwG17RenderCancelDepartingVmLocked(PAGXW_ADAPTER Adapter, uint32_t VmId);
BOOLEAN AgxwG17RenderHasLongComputeLocked(PAGXW_ADAPTER Adapter);
LONG AgxwG17RenderGpuTempDeciC(PAGXW_ADAPTER Adapter);
ULONG AgxwG17RenderSmcFanRpm(PAGXW_ADAPTER Adapter);
ULONG AgxwG17RenderSmcMaxFanRpm(PAGXW_ADAPTER Adapter);
ULONG AgxwG17RenderSmcPowerDeciW(PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderStopThermal(PAGXW_ADAPTER Adapter);
/* RemoveDevice, PASSIVE, no lock: stop for good and wait for the work item
 * to stop touching the adapter. FALSE if it did not within the bound. */
BOOLEAN AgxwG17SessionPrewarmQuiesce(PAGXW_ADAPTER Adapter);
/* Stage E, section C: the no-GPU-producer gate, called first by
 * AgxwG17RenderSubmitLocked. STATUS_SUCCESS when the adapter admits GPU work;
 * otherwise records the refusal (journal reason AGXW_G17_REASON_NO_PRODUCER,
 * J813NoProducerRefused[kind]) and returns STATUS_NOT_SUPPORTED. */
/* Stage E (FP23): delete Parameters\DcpSessionArm and \DcpProbeArm. */
VOID AgxwUnifiedDeleteDcpArms(PAGXW_ADAPTER Adapter);
NTSTATUS AgxwUnifiedNoProducerRefuse(PAGXW_ADAPTER Adapter, const uint8_t *Cmdbuf, uint32_t CmdbufSize,
                                  const struct agxw_submit_private *Private, uint32_t PrivateBytes,
                                  UINT SubmissionFenceId);
/* First-draw experiment (FAILURE-MODES-first-draw-lift.md): the driver-key
 * DWORD AgxwFirstDrawLift turns the lift on only with exactly this value;
 * the start echoes what it saw as AgxwFirstDrawState (0 off, 1 on). */
#define AGXW_UNIFIED_FIRST_DRAW_LIFT 0x4631334Au /* 'J13F' */
/* Under the lift, a submit refused for its private version is journalled as
 * SUBMIT / AGXW_G17_REASON_PRIVATE_DATA, where = AGXW_UNIFIED_FD_WHERE_VERSION |
 * site, detail = refusal count << 32 | the private's version, at counts 1, 2,
 * 4, 8, ... only. Sites: AgxwSubmitArgumentsValidate, AgxwSubmitG17Locked. */
#define AGXW_UNIFIED_FD_WHERE_VERSION 0x46440000u /* 'FD' << 16 */
#define AGXW_UNIFIED_FD_SITE_VALIDATE 1u
#define AGXW_UNIFIED_FD_SITE_DISPATCH 2u
/* TRUE once per G17 session: the first submit the lift lets through. */
BOOLEAN AgxwG17RenderFirstDrawPassFirst(PAGXW_ADAPTER Adapter);
/* Count a version refusal and journal it at power-of-two counts (above). */
VOID AgxwG17RenderJournalVersionRefused(PAGXW_ADAPTER Adapter, LONG Status, ULONG Site, ULONG Version);
/* Stage B: write AgxwBootTrace again, with the drains' kmd_waits
 * (no-op without a G17 session). PASSIVE only. */
VOID AgxwG17PersistKmdWaits(PAGXW_ADAPTER Adapter);
/* The driver object from DriverEntry: the prewarm work item's I/O object, so
 * the image stays loaded until the work routine has returned. */
extern PDRIVER_OBJECT AgxwDriverObject;
/* StartDevice, after AgxwG17BootSession reached RUNNING; PASSIVE. Installs the
 * G17 VM and context backends, the 42-bit root geometry, the allocation
 * transaction pool, and writes the first journal entry. On any G17 start on
 * the J813 a present AgxwReserveVa of 0 makes it refuse, closed, with this
 * status and a START RESERVATION line: the memory model's rule that the GPU
 * walks no system process's tables rests on the job open's reservation check,
 * which that value would turn off (MEMORY-MODEL.md). */
#define AGXW_G17_RESERVE_VA_OFF_REFUSED STATUS_INVALID_PARAMETER_MIX
NTSTATUS AgxwG17RenderInitialize(PAGXW_ADAPTER Adapter);
/* DDI journal: any IRQL <= DISPATCH; persisted at PASSIVE (directly when
 * APCs are enabled, otherwise through a work item). */
VOID AgxwG17RenderJournal(PAGXW_ADAPTER Adapter, USHORT Ddi, USHORT Reason, LONG Status,
                          ULONG Where, ULONGLONG Detail);
VOID AgxwG17RenderFlushJournal(PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderFlushJournalDeferred(PAGXW_ADAPTER Adapter);
/* Makes the next AgxwG17RenderFlushJournal write at once (no rate limit). */
VOID AgxwG17RenderJournalUrgent(PAGXW_ADAPTER Adapter);
/* G15H: CreateDevice failure / DestroyDevice exit; PASSIVE or a push-lock
 * critical region (then deferred to a work item). G15C only, 1 Hz write-through. */
VOID AgxwG17RenderNoteDeviceDdi(PAGXW_ADAPTER Adapter);
/* FAILURE-MODES-user-present-path.md: C1 a Present call of a non-GDI context
 * (PASSIVE, no driver lock held; the first 16, the first flushed at once); C2 a
 * present packet the user-present handler took (DeviceLock held; the first 16
 * and every failed queue); C3 a present packet the TDR drain gate refused. */
VOID AgxwG17RenderJournalPresentCall(PAGXW_ADAPTER Adapter, LONG Status, ULONG Where,
                                     ULONGLONG Detail);
VOID AgxwG17RenderJournalPresentPacket(PAGXW_ADAPTER Adapter, LONG Status, ULONG Where,
                                       ULONGLONG Detail);
VOID AgxwG17RenderJournalPresentDrainRefused(PAGXW_ADAPTER Adapter, ULONG Flags, ULONG Fence);
/* FAILURE-MODES-user-present-path-2.md, records only (DeviceLock held; at
 * counts 1, 2, 4, ...): L4 a write set refused for a displayed direct primary;
 * Q12 a 16 KiB aperture table address resolved to its raw pages. */
VOID AgxwG17RenderJournalDirectPrimaryBusy(PAGXW_ADAPTER Adapter, ULONG VmId, ULONG Site,
                                           BOOLEAN AllocationHeld, BOOLEAN RecordHeld,
                                           ULONGLONG GpuVa);
VOID AgxwG17RenderJournalRawTablePage(PAGXW_ADAPTER Adapter, ULONG Where, ULONGLONG RawPhysical);
/* The twin reserve exhausted (layout at AGXW_G17_REASON_TWIN_RESERVE_EXHAUSTED). */
VOID AgxwG17RenderJournalTwinExhausted(PAGXW_ADAPTER Adapter, ULONG ProcessTwins, ULONG ReserveInUse,
                                       ULONG64 ProcessId);
/* Part 4: a sticky-cause flip dropped under R1 (flip worker, PASSIVE). */
VOID AgxwG17RenderJournalStickyDrop(PAGXW_ADAPTER Adapter, ULONG Cause, ULONG64 Generation);
/* L3: TRUE when Plan is a standard primary's plan (Memory.c's own test). */
BOOLEAN AgxwAllocationPlanStandardPrimary(const struct agxw_allocation_plan *Plan);
/* 0.20.3.0 U2b: TRUE the first time this adapter query (type, status) pair is seen. */
BOOLEAN AgxwG17RenderJournalQueryFirst(PAGXW_ADAPTER Adapter, ULONG Type, LONG Status);
/* 0.20.3.0 U2c: a failing query's probe write is due (first pair, or a second since the last). */
BOOLEAN AgxwG17RenderQueryFailureWriteDue(PAGXW_ADAPTER Adapter, BOOLEAN FirstPair);
VOID AgxwG17RenderNoteFlushTlb(PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderFlushAsidLocked(PAGXW_ADAPTER Adapter, uint32_t Context);
VOID AgxwG17RenderNotePteChangeLocked(PAGXW_ADAPTER Adapter, HANDLE Process);
uint64_t AgxwG17RenderVmUatGenLocked(PAGXW_ADAPTER Adapter, ULONG VmId);
VOID AgxwG17RenderFlushTlbForRootLocked(PAGXW_ADAPTER Adapter, HANDLE Process,
                                        uint64_t RootPhysical);
BOOLEAN AgxwG17RenderProcessPublishedLocked(_In_ PAGXW_ADAPTER Adapter, _In_opt_ HANDLE Process,
                                            _Out_opt_ uint32_t *Context);
/* DeviceLock held. Besides STATUS_SUCCESS, two answers are about this VM's
 * slot alone (REFUSALS-FATAL bug 4): AGXW_G17_SET_ROOT_NOT_READY, the VM has
 * no TTBAT slot, context or empty root assigned; AGXW_G17_SET_ROOT_SLOT_TAKEN,
 * its first publication found the slot holding something, which is never
 * overwritten. SetRootPageTable marks the process for those two. Every other
 * failure (no G17 state, the session lost or not usable, the firmware holding
 * the handoff lock, an invalid root) is the adapter's. */
#define AGXW_G17_SET_ROOT_NOT_READY STATUS_DEVICE_NOT_READY
#define AGXW_G17_SET_ROOT_SLOT_TAKEN STATUS_CONFLICTING_ADDRESSES
NTSTATUS AgxwG17RenderSetRootLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t Root);
/* REFUSALS-FATAL bug 4 (boot 178): SetRootPageTable outcomes that are one
 * process's, never the adapter's. The marks are recorded on the process like
 * a dropped update (AgxwProcessNoteDroppedUpdateLocked, operation
 * AGXW_RULE_B_OPERATION_SET_ROOT, level 2), so every later G17 submit of its
 * devices is refused (AgxwG17RenderBindsDroppedLocked): a NumEntries above
 * the root's own (or a smaller one whose twin cannot be written), the
 * backend's NOT_READY, its PUBLISH_FAILED with the slot taken. Two are
 * successes: DESIRED_EMPTY_BOUND, the process's empty root twin published
 * before its first level-2 publish; ENTRY_COUNT_HONOURED, a NumEntries below
 * the root's own honoured by writing the twin's entries at or above it
 * invalid before the publication (AgxwRootTwinInvalidateFromLocked). */
#define AGXW_SET_ROOT_MARK_ENTRY_COUNT 40u
#define AGXW_SET_ROOT_MARK_NOT_READY 41u
#define AGXW_SET_ROOT_MARK_PUBLISH_FAILED 42u
#define AGXW_SET_ROOT_DESIRED_EMPTY_BOUND 43u
#define AGXW_SET_ROOT_ENTRY_COUNT_HONOURED 44u
/* DeviceLock held: count one of the five (Detail) in the G17 render state.
 * A mark is journalled at counts 1, 2, 4, ... of its own count as SET_ROOT
 * PAGING_DROPPED: where = agxw_g17_ddi_drop_where(SET_ROOT, 2, 0, Detail,
 * Count, the process's marks), status = Status, detail =
 * agxw_g17_ddi_drop_detail(Value, the mark's count, 0, 0, 0, 0), Value being
 * NumEntries for the entry count and the refused root for the backend's two.
 * For ENTRY_COUNT_HONOURED, Count is the number of entries that were valid
 * when forced invalid (added up; a nonzero one makes the next journal write
 * urgent: a finding) and Value the NumEntries. The journal's writer
 * (AgxwG17RenderFlushJournal) writes the counts as driver-key REG_DWORDs:
 * AgxwSetRootDesiredEmptyBinds, AgxwSetRootEntryCountMarks,
 * AgxwSetRootNotReadyMarks, AgxwSetRootPublishFailedMarks,
 * AgxwSetRootEntryCountHonoured, AgxwSetRootEntriesValidWhenForced, and
 * AgxwSetRootLastNumEntries (the SetRoot trace's SetRootNumEntries: the last
 * NumEntries a SetRoot carried). */
VOID AgxwG17RenderNoteSetRootLocked(PAGXW_ADAPTER Adapter, ULONG Detail, LONG Status, LONG Count,
                                    ULONG64 Value);
BOOLEAN AgxwG17RenderVmRootLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t *Root);
BOOLEAN AgxwG17RenderVmWalkLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint32_t *Context,
                                  uint64_t *TtbatPhysical);
/* 0 and *Value when Physical lies in the G17 TTBS region, else -1. */
int AgxwG17RenderTtbsRead64(PAGXW_ADAPTER Adapter, uint64_t Physical, uint64_t *Value);
/* Item 50: VM-aware TTBS read; returns VmId's recorded Ttb[0..1] when Physical
 * targets that VM's shared TTBAT slot even while another VM occupies hardware
 * TTBAT, falling back to AgxwG17RenderTtbsRead64 otherwise. */
int AgxwG17RenderVmTtbsRead64(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t Physical,
                              uint64_t *Value);
NTSTATUS AgxwG17RenderResolveContextLocked(PAGXW_ADAPTER Adapter, HANDLE hContext,
                                           PAGXW_CONTEXT *Context, uint32_t *VmId);
NTSTATUS AgxwG17RenderSubmitLocked(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context,
                                   uint32_t VmId, const uint8_t *Cmdbuf, uint32_t CmdbufSize,
                                   const struct agxw_submit_private *Private, uint32_t PrivateBytes,
                                   UINT SubmissionFenceId, BOOLEAN *ArmPoll,
                                   BOOLEAN *WakeTaWatch);
/* The 2 ms completion worker (PASSIVE, no lock held). */
VOID AgxwG17RenderService(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17RenderCpuAccessReadyLocked(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17RenderWorkOutstanding(PAGXW_ADAPTER Adapter);
/* Any IRQL: a G17 fence is queued or running (not yet reported). The preempt
 * acknowledgement waits on it (FAILURE-MODEL.md A8). */
BOOLEAN AgxwG17RenderFencesOutstanding(PAGXW_ADAPTER Adapter);
/* Any IRQL: TRUE when idle G17 service (effort drop, idle boot poll, pending
 * timeout or urgent journal/persist flush) is actually due. */
BOOLEAN AgxwG17RenderIdlePollDue(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17RenderIsPowerSuspended(_In_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17RenderIsDisplayOff(_In_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwG17RenderSuspend(_Inout_ PAGXW_ADAPTER Adapter, _In_ BOOLEAN PowerOffGpu);
NTSTATUS AgxwG17RenderResume(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderSetDisplayOff(_Inout_ PAGXW_ADAPTER Adapter, _In_ BOOLEAN DisplayOff);
/* Any IRQL: TRUE when an in-flight G17 job is in a phase without a firmware
 * completion IRQ (TA split wait, compute queue install, or post-signal settle). */
BOOLEAN AgxwG17RenderNeedsFastPoll(PAGXW_ADAPTER Adapter);
/* Any IRQL: TRUE when non-TA fast polling is required (compute install or
 * post-signal draw settle), requiring the 100 us ExSetTimer tier even when
 * the completion thread is running lockless TaWatch. */
BOOLEAN AgxwG17RenderNeedsTimerFastPoll(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17RenderHasTaWatch(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17RenderPeekTaReady(PAGXW_ADAPTER Adapter);
ULONG AgxwG17RenderTaPollMaxUs(PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderNoteTaPollOutcome(PAGXW_ADAPTER Adapter, BOOLEAN Hit);
/* 0.45.0.0 Pillar 1: J813 hardware GPU completion IRQ (AppleAgxWddmUnifiedGpu.c). */
BOOLEAN AgxwG17InterruptRoutine(_Inout_ PAGXW_ADAPTER Adapter, _In_ ULONG MessageNumber);
BOOLEAN AgxwG17IrqRingHasPending(_In_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17IrqActive(_In_ PAGXW_ADAPTER Adapter);
VOID AgxwG17IrqSilence(_Inout_ PAGXW_ADAPTER Adapter);
#define AGXW_SYNC_DEFAULT_MSG ((ULONG)0xFFFFFFFEu)
VOID AgxwG17ProbeSyncMessageLocked(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwG17DiagGet(
    _Out_ ULONG *IsrState,
    _Out_ ULONG *IsrEnters,
    _Out_ ULONG *IsrExits,
    _Out_ ULONG *SyncState);
VOID AgxwG17DiagNoteSync(_In_ ULONG Stage);
VOID AgxwG17DiagFlushToRegistry(_In_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionWakeFromG17Irq(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionQueueG17IrqDpc(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwCompletionStartThread(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwCompletionStopThread(_Inout_ PAGXW_ADAPTER Adapter, _In_ BOOLEAN FreeState);
LONG AgxwCompletionThreadWakeCount(_In_opt_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwPinCurrentThreadToPerfCores(_Out_ PGROUP_AFFINITY PreviousAffinity);
ULONG AgxwQueryPerfCoreCount(VOID);
/* Any IRQL: a CPU-completed fence `Fence` must wait because an older G17
 * fence is still queued or running (journaled once per held fence). */
BOOLEAN AgxwG17RenderHoldsFence(PAGXW_ADAPTER Adapter, UINT Fence);
/* DxgkDdiResetFromTimeout / RestartFromTimeout: no G17 recovery. */
NTSTATUS AgxwG17RenderTimeout(PAGXW_ADAPTER Adapter, BOOLEAN Restart);
/* Dynamic UMA shadow slabs (DeviceLock held, PASSIVE): 16 KiB contiguous cached
 * slabs backed by Windows RAM, refcounted by 4x4K source PFNs for cross-process
 * shared aliasing, and reclaimed via MmFreeContiguousMemorySpecifyCache strictly
 * after UAT PTE invalidation and hardware TLBI. */
NTSTATUS AgxwG17RenderLeaseShadowPage(PAGXW_ADAPTER Adapter, uint64_t *Physical,
                                      PVOID *CpuAddress);
NTSTATUS AgxwG17RenderLeaseShadowPageEx(
    PAGXW_ADAPTER Adapter,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    BOOLEAN Shared,
    uint64_t *Physical,
    PVOID *CpuAddress,
    BOOLEAN *ExistingOut);
VOID AgxwG17RenderShadowReleased(PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderShadowReleasedEx(PAGXW_ADAPTER Adapter,
                                   PVOID CpuAddress,
                                   BOOLEAN Immediate);
VOID AgxwG17RenderDrainRetiredUmaSlabsLocked(PAGXW_ADAPTER Adapter,
                                             BOOLEAN FlushTlbFirst);
VOID AgxwG17RenderDrainRetiredUmaSlabsBatchedLocked(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17RenderHasLiveShadowSlabs(PAGXW_ADAPTER Adapter);
/* Security fix 1 (FAILURE-MODEL.md F1). Paging path, DeviceLock held:
 * re-assert driver mappings after VidMm changed a non-leaf table of Process,
 * and journal VidMm leaf writes that were kept out of the driver range. */
VOID AgxwG17RenderPageTableChangedLocked(PAGXW_ADAPTER Adapter, HANDLE Process, UINT Level);
/* Bounded paging provenance for a refused v6 surface. DeviceLock held. */
VOID AgxwG17TraceLeafEdit(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin,
                          uint64_t FirstVa, ULONG Count, UCHAR Operation, UCHAR Flags,
                          const uint64_t *Entries, ULONG SkipFirst, ULONG SkipCount);
VOID AgxwG17TraceLeafHistory(PAGXW_ADAPTER Adapter, ULONG VmId, uint64_t Va, BOOLEAN Control);
VOID AgxwG17RenderNoteLeafSkip(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Skipped,
                               ULONG ValidSkipped, ULONGLONG FirstVa);
/* A 4 KiB leaf update that is not whole 16 KiB groups, invalidated instead
 * of mapped (G17 render, AgxwUpdatePageTable). */
VOID AgxwG17RenderNotePartialLeaf(PAGXW_ADAPTER Adapter, ULONG StartIndex, ULONG Count,
                                  ULONG Valid, ULONGLONG FirstVa);
/* AppleAgxWddmProcess.c: the per-process DxgkCbReserveGpuVirtualAddressRange
 * of the driver range (fix 1a), and whether a process's page tables are
 * guarded (a non-system process on a G17 adapter). DeviceLock held. */
#define AGXW_G17_RESERVATION_NONE 0
#define AGXW_G17_RESERVATION_OK 1
#define AGXW_G17_RESERVATION_FAILED 2
#define AGXW_G17_RESERVATION_UNAVAILABLE 3
LONG AgxwG17RenderProcessReservationLocked(PAGXW_ADAPTER Adapter, HANDLE Process);
BOOLEAN AgxwG17RenderGuardedProcessLocked(PAGXW_ADAPTER Adapter, HANDLE Process);
/* 0.19.17.0 never-fail paging, DeviceLock held (AppleAgxWddmProcess.c): mark
 * a dropped update on Process (returns its new count, 0 if unknown), and read
 * the mark back. */
LONG AgxwProcessNoteDroppedUpdateLocked(PAGXW_ADAPTER Adapter, HANDLE Process, uint64_t Va,
                                        ULONG Detail, ULONG Operation, ULONG Level,
                                        ULONG Flags);
BOOLEAN AgxwProcessDroppedUpdatesLocked(PAGXW_ADAPTER Adapter, HANDLE Process, LONG *Count,
                                        uint64_t *FirstVa, ULONG *Detail, ULONG *Operation,
                                        ULONG *Level, ULONG *Flags);
/* AppleAgxWddmUnifiedRender.c, DeviceLock held: journal a dropped update (rate
 * limited by the adapter count) and stop any work of that process already on
 * the GPU; refuse a submit whose process has drops (journaled). */
VOID AgxwG17RenderNoteDroppedLocked(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Where,
                                    LONG Status, ULONGLONG Detail, LONG AdapterCount);
NTSTATUS AgxwG17RenderBindsDroppedLocked(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context,
                                         uint32_t VmId, UINT SubmissionFenceId);
/* Boot 2, M3's calls (AppleAgxWddmUnifiedRender.c; integration/j813-paging-model/
 * FAILURE-MODES-boot2-fence.md W). DeviceLock held, non-blocking. Walked:
 * TRUE once any VM ever bound to Process had an accepted G17 submit, sticky
 * until reboot. */
BOOLEAN AgxwG17RenderProcessWalkedLocked(_In_ PAGXW_ADAPTER Adapter, _In_opt_ HANDLE Process);
/* Inflight: TRUE while any VM bound to Process, live or retained, has a
 * generation in flight or queued, an unproven retirement, a faulted job or a
 * broken VM, or any job on a lost session. */
BOOLEAN AgxwG17RenderProcessInflightLocked(_In_ PAGXW_ADAPTER Adapter, _In_opt_ HANDLE Process);
/* Reclaim UAT page tables owned by a process that has no remaining live/retained
 * VMs (called from AgxwDestroyProcess under DeviceLock). */
VOID AgxwG17RenderDestroyProcessLocked(_In_ PAGXW_ADAPTER Adapter, _In_opt_ HANDLE Process);
/* Event-driven idle wait for BuildPagingBuffer walked waits (avoids 10 ms blind sleep). */
VOID AgxwG17RenderPrepareIdleWaitLocked(_In_ PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderWaitIdleEvent(_In_ PAGXW_ADAPTER Adapter, _In_ LONGLONG Timeout100ns);
VOID AgxwG17RenderNotifyIrqProgress(_In_ PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderWaitFenceClear(_In_ PAGXW_ADAPTER Adapter, _In_ UINT Fence,
                                 _In_ ULONGLONG Deadline100ns);
/* Cumulative shadow-page leases and live shadow bindings (0 outside G17). */
VOID AgxwG17RenderShadowCounters(PAGXW_ADAPTER Adapter, LONG *Leases, LONG *Live);
/* AppleAgxWddmMemory.c: the allocation transaction pool without AGBP. */
NTSTATUS AgxwG17InitializeAllocationState(PAGXW_ADAPTER Adapter);
/* AppleAgxWddmCompletion.c: arm the completion watchdog/fast-poll timer for G17 work. */
BOOLEAN AgxwCompletionArmPoll(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionArmFastPoll(PAGXW_ADAPTER Adapter);
VOID AgxwCompletionPausePollForSuspend(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionIsCurrentWorker(_In_ PAGXW_ADAPTER Adapter);

NTSTATUS AgxwG17StartDevice(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKRNL_INTERFACE *DxgkInterface);
/* J715 (M4) boot probe (AppleAgxWddmJ715.c): reached from AgxwG17StartDevice
 * with the J715 profile; always fails the start on purpose. PASSIVE_LEVEL. */
NTSTATUS AgxwJ715StartDevice(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwLoadTunables(_Inout_ PAGXW_ADAPTER Adapter);
/* Option A: validate provenance, clean/invalidate UEFI WB lines (K1), and
 * publish the 17th AURA8171 reserved pool as G17 Local Segment 2. PASSIVE. */
NTSTATUS AgxwG17InitializeLocalPool(_Inout_ PAGXW_ADAPTER Adapter);
/* BuildPagingBuffer holds Adapter->DeviceLock across this call. */
NTSTATUS AgxwMemoryPagingTransferLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_BUILDPAGINGBUFFER *Args);
/* Pair under DeviceLock across the write phase of an aperture fill. */
NTSTATUS AgxwMemoryPagingMergeFillLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE Handle,
    uint64_t Offset, uint64_t Size, BOOLEAN ToSource,
    _Out_opt_ BOOLEAN *Found);
/* BuildPagingBuffer holds Adapter->DeviceLock across this call. */
NTSTATUS AgxwMemoryPagingFillLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_BUILDPAGINGBUFFER *Args);
/* BuildPagingBuffer holds Adapter->DeviceLock across this call. */
NTSTATUS AgxwMemoryPagingDiscardContentLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_BUILDPAGINGBUFFER *Args);
/* BuildPagingBuffer holds Adapter->DeviceLock across this call. */
NTSTATUS AgxwMemoryPagingTransferVirtualLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle,
    uint32_t VmId,
    _In_ const DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL *Transfer);
/* BuildPagingBuffer holds Adapter->DeviceLock across this call. */
/* Part 3, the aperture VIRTUAL_TRANSFER and VIRTUAL_FILL (Paging.c): the
 * bytes [Offset, Offset + Bytes) of one 16 KiB frame copied from another, or
 * filled with the 32-bit Pattern (byte k of the fill is Pattern's byte
 * (PatternPhase + k) mod 4), through CPU mappings with Allocation's cache
 * attribute. DeviceLock held, PASSIVE. */
NTSTATUS AgxwMemoryPagingFrameCopyLocked(
    _In_ PAGXW_ADAPTER Adapter, _In_ HANDLE Allocation,
    _In_ uint64_t DestinationPhysical, _In_ uint64_t SourcePhysical,
    _In_ SIZE_T Offset, _In_ SIZE_T Bytes);
NTSTATUS AgxwMemoryPagingFrameFillLocked(
    _In_ PAGXW_ADAPTER Adapter, _In_ HANDLE Allocation,
    _In_ uint64_t DestinationPhysical, _In_ SIZE_T Offset, _In_ SIZE_T Bytes,
    _In_ UINT Pattern, _In_ uint64_t PatternPhase);
/* Part 3: the revoked mark of any allocation (set while a map or unmap of
 * its pages waits for its users, cleared by its next map). DeviceLock held. */
BOOLEAN AgxwAllocationBackingRevokedLocked(_In_ PAGXW_ADAPTER Adapter, _In_ HANDLE Handle);
NTSTATUS AgxwMemoryPagingFillVirtualLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle,
    _In_ const DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL *Fill);

VOID AgxwWriteLatestFullStartResult(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_full_start_result *Result,
    _In_opt_ const struct apple_pmgr_gpu_trace *PmgrTrace);
VOID AgxwWriteFirstFullStartResult(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_full_start_result *Result);
VOID AgxwWriteFirmwareBootTrace(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_firmware_boot_trace *Trace);
VOID AgxwWriteAscBootTrace(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_asc_boot_trace *Trace);
VOID AgxwWriteAdmissionTrace(
    _In_opt_ PAGXW_ADAPTER Adapter,
    _In_ UINT32 Stage,
    _In_ UINT32 Detail,
    _In_ NTSTATUS Status,
    _In_ UINT32 Arg0,
    _In_ UINT32 Arg1,
    _In_ UINT32 Arg2,
    _In_ enum agxw_diagnostics_persistence_reason Reason);
VOID AgxwInitializeDisplayAllocationTrace(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwWriteDisplayAllocationTrace(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ enum agxw_diagnostics_persistence_reason Reason);
VOID AgxwWriteSetAddressTrace(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ enum agxw_diagnostics_persistence_reason Reason);

BOOLEAN AgxwRecoveryIsFirmwareHalted(
    _In_ PAGXW_ADAPTER Adapter);

NTSTATUS AgxwRecoveryHaltResume(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ AGXW_RECOVERY_HALTED_CALLBACK HaltedCallback,
    _Inout_opt_ PVOID HaltedContext,
    _Out_opt_ PAGXW_RECOVERY_REPORT Report);

/* Escape handling lives in its own file so the two supported operations stay
 * visibly separate from the DDI table. */
NTSTATUS AgxwEscape(_In_ PAGXW_ADAPTER Adapter,
                    _In_ CONST DXGKARG_ESCAPE *Escape);

/* AppleAgxWddmMemory.c -- the first Stage-2 DDIs. Allocation creation is
 * contract-complete but gated on a hardware-prepared adapter; caps-probe mode
 * can never manufacture a usable allocation. */
NTSTATUS AgxwCreateAllocation(
    _In_ HANDLE hAdapter,
    _Inout_ DXGKARG_CREATEALLOCATION *pCreateAllocation);
/* Reclaim allocations whose DestroyAllocation was deferred and whose last
 * per-allocation reference has since dropped.  Takes DeviceLock; never call it
 * with that lock already held.  PASSIVE_LEVEL only. */
VOID AgxwReapPendingDestroyAllocations(PAGXW_ADAPTER Adapter);

NTSTATUS AgxwDestroyAllocation(
    _In_ HANDLE hAdapter,
    _In_ CONST DXGKARG_DESTROYALLOCATION *pDestroyAllocation);
NTSTATUS AgxwDescribeAllocation(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_DESCRIBEALLOCATION *pDescribeAllocation);
NTSTATUS AgxwOpenAllocation(
    _In_ HANDLE hDevice,
    _In_ CONST DXGKARG_OPENALLOCATION *pOpenAllocation);

NTSTATUS AgxwQueryAllocationInfo(
    PAGXW_ADAPTER Adapter,
    HANDLE DeviceHandle,
    const struct agxw_allocation_info *Query,
    struct agxw_allocation_info *Info);
NTSTATUS AgxwCloseAllocation(
    _In_ HANDLE hDevice,
    _In_ CONST DXGKARG_CLOSEALLOCATION *pCloseAllocation);
BOOLEAN AgxwGetAllocationPagingPlan(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle,
    _Out_ struct agxw_allocation_plan *Plan);
BOOLEAN AgxwGetAllocationBindingIdentityLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE AllocationHandle,
    _Out_ uintptr_t *AllocationCookie,
    _Out_ uint64_t *AllocationGeneration,
    _Out_ enum agxw_direct_cache_class *CacheClass);
BOOLEAN AgxwAllocationGetDirectBindingCountLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uintptr_t AllocationCookie,
    uint64_t AllocationGeneration,
    _Out_ ULONG *LiveCountOut);
VOID AgxwAllocationAdjustDirectBindingCountLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uintptr_t AllocationCookie,
    uint64_t AllocationGeneration,
    LONG Delta);
/* Whole-request allocation leaf preparation. No live fallback record, source
 * copy, counter, or destination PTE is published until commit. */
NTSTATUS AgxwPrepareAllocationLeafTransactionLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle,
    _In_ uint64_t AllocationOffset,
    _In_reads_(GroupCount * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        const struct agxw_dxgk_pte *SourceGroups,
    _In_ uint32_t GroupCount,
    _In_ uint64_t DriverProtection,
    _Out_writes_(GroupCount) uint64_t *EncodedPtes,
    _Outptr_ PAGXW_ALLOCATION_LEAF_TRANSACTION *TransactionOut);
VOID AgxwCommitAllocationLeafTransactionLocked(
    _Inout_opt_ PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction);
VOID AgxwAbortAllocationLeafTransactionLocked(
    _Inout_opt_ PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction);
uint32_t AgxwAllocationLeafTransactionDirectValidCount(
    _In_opt_ PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction);
/* Telemetry: valid groups mapped directly, valid groups mapped through a
 * fallback shadow, and the first shadowed group's index (UINT32_MAX: none). */
VOID AgxwAllocationLeafTransactionShadowCounts(
    _In_opt_ PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction,
    _Out_ uint32_t *Direct, _Out_ uint32_t *Shadowed,
    _Out_ uint32_t *FirstShadowIndex);
VOID AgxwAllocationLeafTransactionRangeDisposition(
    _In_opt_ PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction,
    _In_reads_(GroupCount * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES)
        const struct agxw_dxgk_pte *SourceGroups,
    _In_ uint32_t GroupCount,
    _In_ uint64_t PhysicalBase,
    _In_ uint64_t PhysicalSize,
    _Out_ uint32_t *DirectNativePages,
    _Out_ uint32_t *UnexpectedShadowPages,
    _Out_ uint32_t *MixedNativePages);
NTSTATUS AgxwInitializeAllocationFallbackPool(
    _Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwDestroyAllocationFallbackPool(
    _Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwAcquireBackingPool(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_resource_range *Range);
NTSTATUS AgxwDestroyBackingPool(
    _Inout_ PAGXW_ADAPTER Adapter);
/* Adapter-owned native-16K backing for firmware/RTKit/queue objects.  Locked
 * variants require PASSIVE_LEVEL with DeviceLock held; unlocked variants
 * acquire it.  CpuAddress is a permanent cache-class-correct pool alias and
 * Mdl/PhysicalPages retain the exact physical identity until Release. */
NTSTATUS AgxwBackingPoolAllocateKernelLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    SIZE_T Size,
    MEMORY_CACHING_TYPE CacheType,
    BOOLEAN AllowCachedSpill,
    _Out_ PAGXW_KERNEL_ALLOCATION Allocation);
VOID AgxwBackingPoolReleaseKernelLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_KERNEL_ALLOCATION Allocation);
NTSTATUS AgxwBackingPoolAllocateKernel(
    _Inout_ PAGXW_ADAPTER Adapter,
    SIZE_T Size,
    MEMORY_CACHING_TYPE CacheType,
    _Out_ PAGXW_KERNEL_ALLOCATION Allocation);
VOID AgxwBackingPoolReleaseKernel(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_KERNEL_ALLOCATION Allocation);
/* DeviceLock is held.  Remove may release adapter-owned primary backing only
 * after every allocation and submission/display reference is gone. */
NTSTATUS AgxwValidateAllocationRemoveReadyLocked(
    _In_ PAGXW_ADAPTER Adapter);
/* Resolve one physical AGX leaf back to the allocation shadow that owns it.
 * Submit obtains this address from the live per-VM UAT walk, so these helpers
 * never scan/copy unrelated processes or allocations. DeviceLock is held. */
/* Resolve a physical page to its owning shadow allocation without copying, so
 * the caller can group consecutive pages into one batched copy.
 * STATUS_NOT_FOUND means the page is a direct leaf. */
NTSTATUS AgxwFindAllocationShadowPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut);
NTSTATUS AgxwLookupAllocationShadowPhysicalLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut);
NTSTATUS AgxwLookupAllocationShadowPhysicalCachedLocked(
    PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache,
    _In_opt_ const struct agxw_submit_va_resolution *Resolution,
    _In_opt_ const struct agxw_submit_resolution_token *Token,
    AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut);

/* Batched source->shadow sync for a run of consecutive pages. One mapping per
 * run instead of one per page, which is what keeps MmUnmapReservedMapping's
 * multi-CPU TLB shootdown off the per-submit path. */
BOOLEAN AgxwAllocationOwnsCanonicalBacking(
    _In_opt_ const AGXW_ALLOCATION *Allocation);
NTSTATUS AgxwSyncAllocationShadowRunForGpuLocked(
    PAGXW_ADAPTER Adapter, AGXW_ALLOCATION *Allocation,
    SIZE_T FirstPage, SIZE_T PageCount);

/* Bracket one final submit sync. Epoch zero remains reserved for standalone
 * display/paging and legacy callers, which therefore keep copying exactly as
 * before. DeviceLock is held for both calls and the complete bracket. */
NTSTATUS AgxwBeginAllocationShadowCopyEpochLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Out_ uint64_t *EpochOut);
NTSTATUS AgxwEndAllocationShadowCopyEpochLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t Epoch);
NTSTATUS AgxwFlushShadowCopyInQueueLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwDiscardShadowCopyInQueueLocked(
    _Inout_ PAGXW_ADAPTER Adapter);

NTSTATUS AgxwSyncAllocationShadowPhysicalForGpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t PhysicalAddress);
NTSTATUS AgxwSyncNonPrimaryShadowRangeForGpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint32_t VmId,
    _In_ uint64_t GpuVa,
    _In_ uint64_t Length);
NTSTATUS AgxwSyncNonPrimaryShadowRangeCachedForGpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint32_t VmId,
    _In_ uint64_t GpuVa,
    _In_ uint64_t Length,
    _Inout_opt_ struct ntasi_agx_uat_walk_cache *WalkCache);
NTSTATUS AgxwSyncLinkedCdmStreamForGpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint32_t VmId,
    _In_ uint64_t BaseVa,
    _In_ uint64_t EndVa,
    _Out_opt_ PULONG LinksSyncedOut);
VOID AgxwCaptureFaultShadowMetaLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t PhysicalPage,
    _In_ uint32_t PageOffset,
    _Out_writes_bytes_(1024) uint8_t *OutBuf);
NTSTATUS AgxwSyncAllCpuAuthShadowsForGpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint32_t VmId,
    _In_ BOOLEAN SyncExplicit);
NTSTATUS AgxwSyncExplicitSubmitReadRangesForGpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint32_t VmId,
    _In_reads_bytes_(PrivateBytes) const struct agxw_submit_private *Private,
    _In_ uint32_t PrivateBytes,
    _Inout_opt_ struct ntasi_agx_uat_walk_cache *WalkCache);
VOID AgxwDetachAllocationSourceAliasesByHandleLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle,
    _In_ BOOLEAN FlushDirty);
VOID AgxwDetachSourceAliasesOnResetLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ BOOLEAN DropAll,
    _In_ uint32_t FaultVmId);
uint64_t AgxwUatEntryFrame(uint64_t Entry);
uint64_t AgxwFrameBloomBit(uint64_t Frame);
ULONG AgxwFramesSortUnique(
    _Inout_updates_(Count) uint64_t *Frames,
    _In_ ULONG Count);
VOID AgxwShadowUatLeafRefIncLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE OwnerProcess,
    _In_ uint64_t Pte);
VOID AgxwShadowUatLeafRefDecDeferredLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE OwnerProcess,
    _In_ uint64_t Pte,
    _Inout_ PVOID *DeferredHead);
VOID AgxwShadowUatLeafTransferOwnerLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE OldOwner,
    _In_opt_ HANDLE NewOwner,
    _In_ const AGXW_PAGE_TABLE_SHADOW *Shadow);
VOID AgxwShadowReleaseDeferredListLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ PVOID DeferredHead,
    _In_ BOOLEAN AllowCopyBack,
    _In_ BOOLEAN RequireZeroLeafRef);
ULONG AgxwCollectShadowBackingFramesForAperturePfnsLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_reads_(PfnCount) const uint64_t *SortedPfns,
    _In_ ULONG PfnCount,
    _Out_writes_to_(OutCapacity, return) uint64_t *OutFrames,
    _In_ ULONG OutCapacity,
    _Out_ PBOOLEAN AnyWriteInflightOut,
    _Out_opt_ PBOOLEAN OverflowOut);
ULONG AgxwRetireShadowsForUnmappedApertureLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_reads_(PfnCount) const uint64_t *SortedPfns,
    _In_ ULONG PfnCount,
    _Out_writes_to_(RevokeFramesCapacity, return) uint64_t *RevokeFramesOut,
    _In_ ULONG RevokeFramesCapacity,
    _Inout_ PVOID *DeferredReleaseHead,
    _Inout_ PULONG CursorBucket,
    _Out_opt_ PBOOLEAN RevokeOverflowOut);
/* Diagnostic-only comparison of the exact VidMm source bytes and the native
 * fallback backing bytes for one live fragmented leaf. DeviceLock is held. */
NTSTATUS AgxwCaptureAllocationShadowSourceForDiagnosticsLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t PhysicalAddress,
    _Out_writes_bytes_(ByteCount) PVOID SourceBytes,
    _Out_writes_bytes_(ByteCount) PVOID ShadowBytes,
    _In_ SIZE_T ByteCount,
    _Out_ uint64_t *SourcePhysicalAddress);
/* A run of direct (non-shadow) pages staged for one cache-maintenance call.
 *
 * Usable goes FALSE when the adapter has no batch window or a mapping was
 * refused.  That is a property of the adapter rather than of one page, so the
 * caller stops staging and every remaining page takes the single-page window
 * directly instead of paying a failed stage first. */
typedef struct _AGXW_DIRECT_FLUSH_RUN {
    ULONG PageCount;
    ULONG SeenEpoch;
    uint64_t CandidatePages;
    uint64_t UniquePages;
    uint64_t DuplicatePages;
    uint64_t OverflowPages;
    uint64_t WriteCombinedPages;
    BOOLEAN DeviceWritesMemory;
    BOOLEAN Usable;
    BOOLEAN CensusEnabled;
    BOOLEAN CensusPublished;
    BOOLEAN HostWritesReleased;
    PVOID WcCertificateDevice;
    PVOID ReadRangeCertDevice;
    BOOLEAN WcCertificatePublished;
    BOOLEAN WcCertificatePublishFailed;
    UCHAR Accounting;
} AGXW_DIRECT_FLUSH_RUN, *PAGXW_DIRECT_FLUSH_RUN;

typedef struct _AGXW_DIRECT_RANGE_PUBLICATION {
    uint64_t Pages;
    uint64_t WritebackPages;
    uint64_t WriteCombinedPages;
} AGXW_DIRECT_RANGE_PUBLICATION, *PAGXW_DIRECT_RANGE_PUBLICATION;

/* DeviceLock-scoped proof. Prepare validates the complete publication
 * authority once; the lock prevents every keyed generation from changing
 * while the declared ranges replay through this immutable snapshot. */
typedef struct _AGXW_SUBMIT_PUBLICATION_VIEW {
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot;
} AGXW_SUBMIT_PUBLICATION_VIEW, *PAGXW_SUBMIT_PUBLICATION_VIEW;

typedef enum _AGXW_DIRECT_FLUSH_ACCOUNTING {
    AgxwDirectFlushAccountingReadSet = 0,
    AgxwDirectFlushAccountingVmPrivate = 1,
    AgxwDirectFlushAccountingNone = 2
} AGXW_DIRECT_FLUSH_ACCOUNTING;

VOID AgxwDirectFlushRunBegin(
    _In_opt_ PAGXW_ADAPTER Adapter, _Out_ PAGXW_DIRECT_FLUSH_RUN Run,
    _In_ BOOLEAN DeviceWritesMemory);
VOID AgxwDirectFlushRunBeginAccounted(
    _In_opt_ PAGXW_ADAPTER Adapter, _Out_ PAGXW_DIRECT_FLUSH_RUN Run,
    _In_ BOOLEAN DeviceWritesMemory,
    _In_ AGXW_DIRECT_FLUSH_ACCOUNTING Accounting);
_Must_inspect_result_
NTSTATUS AgxwDirectFlushRunAdd(
    _Inout_ PAGXW_ADAPTER Adapter, _Inout_ PAGXW_DIRECT_FLUSH_RUN Run,
    _In_ uint64_t PhysicalAddress);
_Must_inspect_result_
NTSTATUS AgxwDirectFlushRunAddWriteCombined(
    _Inout_ PAGXW_ADAPTER Adapter, _Inout_ PAGXW_DIRECT_FLUSH_RUN Run,
    _In_ uint64_t PhysicalAddress);
/* Account read-range-certificate replayed WC pages into the run's publication
 * census WITHOUT the per-page dedup feed. Legal only for pages a valid
 * certificate proved WRITE-COMBINED direct: the run's Finish barrier is one
 * local publication regardless of count, and cross-cache-class aliasing is
 * excluded by the certificate's pfn-conflict generation, so skipping the
 * observe can only leave MORE maintenance staged elsewhere, never less. */
_Must_inspect_result_
NTSTATUS AgxwDirectFlushRunNoteReplayedWriteCombined(
    _Inout_ PAGXW_ADAPTER Adapter, _Inout_ PAGXW_DIRECT_FLUSH_RUN Run,
    _In_ uint64_t Pages);
_Must_inspect_result_
NTSTATUS AgxwDirectFlushRunFinish(
    _Inout_ PAGXW_ADAPTER Adapter, _Inout_ PAGXW_DIRECT_FLUSH_RUN Run);

NTSTATUS AgxwFlushDirectPhysicalForDeviceLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t PhysicalAddress,
    _In_ BOOLEAN DeviceWritesMemory);
NTSTATUS AgxwMarkAllocationShadowPhysicalGpuDirtyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t PhysicalAddress);
/* Exact fragmented-leaf ownership retained by one submission backing. The
 * source PFN vector is snapshotted so a later paging rebind cannot redirect a
 * completion copy-out. DeviceLock is held for every operation. */
NTSTATUS AgxwReferenceAllocationShadowPhysicalForSubmissionLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t PhysicalAddress,
    _Out_ PAGXW_SUBMISSION_SHADOW_REFERENCE Reference);
NTSTATUS AgxwReferenceAllocationShadowPhysicalForSubmissionCachedLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t PhysicalAddress,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache,
    _In_opt_ const struct agxw_submit_va_resolution *Resolution,
    _In_opt_ const struct agxw_submit_resolution_token *Token,
    _Out_ PAGXW_SUBMISSION_SHADOW_REFERENCE Reference);
VOID AgxwDereferenceAllocationShadowForSubmissionLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMISSION_SHADOW_REFERENCE Reference);
NTSTATUS AgxwReadRetentionSnapshotCreateLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uintptr_t VmIdentity,
    _In_ uint64_t MappingGeneration,
    _In_reads_(RangeCount) const struct agxw_submit_read_range *Ranges,
    _In_ uint32_t RangeCount,
    _Outptr_ PAGXW_READ_RETENTION_SNAPSHOT *Snapshot);
NTSTATUS AgxwReadRetentionSnapshotVisitPhysicalLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    _In_ uint64_t PhysicalAddress,
    _Out_opt_ BOOLEAN *RetainedNewAllocation,
    _Out_opt_ BOOLEAN *ShadowOwned);
NTSTATUS AgxwReadRetentionSnapshotVisitPhysicalCachedLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    _In_ uint64_t PhysicalAddress,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache,
    _In_opt_ const struct agxw_submit_va_resolution *Resolution,
    _In_opt_ const struct agxw_submit_resolution_token *Token,
    _Out_opt_ BOOLEAN *RetainedNewAllocation,
    _Out_opt_ BOOLEAN *ShadowOwned);
NTSTATUS AgxwReadRetentionSnapshotBeginPublicationPlanLocked(
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uint64_t DirectBindingMutationGeneration,
    uint64_t PfnConflictGeneration,
    uint64_t ShadowLookupGeneration);
BOOLEAN AgxwReadRetentionSnapshotPublicationPlanBuildingLocked(
    _In_ const AGXW_READ_RETENTION_SNAPSHOT *Snapshot);
NTSTATUS AgxwReadRetentionSnapshotRecordDirectPageLocked(
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uint64_t GpuVa, uint64_t PhysicalAddress,
    enum agxw_direct_cache_class CacheClass);
VOID AgxwReadRetentionSnapshotAbandonPublicationPlanLocked(
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot);
NTSTATUS AgxwReadRetentionSnapshotSealPublicationPlanLocked(
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot);
BOOLEAN AgxwReadRetentionSnapshotPublicationEpochMatchesLocked(
    _In_ const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    uintptr_t VmIdentity, uint64_t MappingGeneration,
    uint64_t DirectBindingMutationGeneration,
    uint64_t PfnConflictGeneration,
    uint64_t ShadowLookupGeneration);
NTSTATUS AgxwReadRetentionSnapshotStagePublicationRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    uint64_t GpuVa, uint64_t Length,
    _Inout_ PAGXW_DIRECT_FLUSH_RUN FlushRun,
    _Out_ PAGXW_DIRECT_RANGE_PUBLICATION Publication);
NTSTATUS AgxwReadRetentionSnapshotBindShadowGenerationLocked(
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    _In_ uint64_t ShadowGeneration);
BOOLEAN AgxwReadRetentionSnapshotMatchesLocked(
    _In_ const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    _In_ uintptr_t VmIdentity,
    _In_ uint64_t MappingGeneration,
    _In_ uint64_t ShadowGeneration,
    _In_reads_(RangeCount) const struct agxw_submit_read_range *Ranges,
    _In_ uint32_t RangeCount);
BOOLEAN AgxwReadRetentionSnapshotEpochMatchesLocked(
    _In_ const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    _In_ uintptr_t VmIdentity,
    _In_ uint64_t MappingGeneration,
    _In_ uint64_t ShadowGeneration);
BOOLEAN AgxwReadRetentionSnapshotAdvanceDisjointMappingLocked(
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    _In_ uintptr_t VmIdentity,
    _In_ uint64_t OldMappingGeneration,
    _In_ uint64_t NewMappingGeneration,
    _In_ uint64_t MutationVa,
    _In_ uint64_t MutationLength,
    _In_ uint64_t DirectBindingGeneration,
    _In_ uint64_t PfnConflictGeneration,
    _In_ uint64_t ShadowLookupGeneration);
NTSTATUS AgxwReadRetentionSnapshotAcquireSubmissionLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot);
NTSTATUS AgxwReadRetentionSnapshotReleaseSubmissionLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot);
NTSTATUS AgxwReadRetentionSnapshotValidateLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_READ_RETENTION_SNAPSHOT *Snapshot);
VOID AgxwReadRetentionSnapshotReferenceLocked(
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot);
VOID AgxwReadRetentionSnapshotReleaseLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot);
uint64_t AgxwReadRetentionSnapshotVisitedPagesLocked(
    _In_ const AGXW_READ_RETENTION_SNAPSHOT *Snapshot);
VOID AgxwReadRetentionSnapshotNoteVisitedPageLocked(
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot);
VOID AgxwReadRetentionSnapshotNoteVisitedPagesLocked(
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    _In_ uint64_t PageCount);
uint32_t AgxwReadRetentionSnapshotAllocationCountLocked(
    _In_ const AGXW_READ_RETENTION_SNAPSHOT *Snapshot);
BOOLEAN AgxwReadRetentionSnapshotContainsAllocationLocked(
    _In_ const AGXW_READ_RETENTION_SNAPSHOT *Snapshot,
    _In_ PAGXW_ALLOCATION Allocation);
NTSTATUS AgxwMarkAllocationShadowReferenceGpuDirtyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMISSION_SHADOW_REFERENCE Reference);
NTSTATUS AgxwCopyAllocationShadowReferenceForCpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMISSION_SHADOW_REFERENCE Reference);
BOOLEAN AgxwAllocationShadowReferenceNeedsCpuPublishLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMISSION_SHADOW_REFERENCE *Reference);
NTSTATUS AgxwCompleteAllocationShadowReferenceLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMISSION_SHADOW_REFERENCE Reference,
    _In_ BOOLEAN Succeeded);
/* Copy one physically consecutive, token-retained shadow run back through a
 * single pair of cache-compatible reserved aliases.  This only publishes the
 * bytes; the caller must finalize every reference after success. */
NTSTATUS AgxwCopyAllocationShadowReferenceRunForCpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_reads_(ReferenceCount)
        PAGXW_SUBMISSION_SHADOW_REFERENCE *References,
    _In_ uint32_t ReferenceCount);
NTSTATUS AgxwDiscardAllocationShadowReferenceGpuDirtyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMISSION_SHADOW_REFERENCE Reference);
NTSTATUS AgxwValidateAllocationShadowReferenceForSubmissionLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMISSION_SHADOW_REFERENCE *Reference);
/* The adapter-global full-sync walkers that used to live here are gone.
 * They copied the entire allocation list on every submit -- ZEROCOPY-DESIGN.md
 * measures it at 55,000 to 75,000 pages per run and calls the design unusable
 * -- and had no callers left once the per-reference token path landed. Deleted
 * rather than left dormant: they were one accidental call away from
 * reintroducing a cost the tree already knows is fatal. */
BOOLEAN AgxwShadowGateAborted(
    _In_opt_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwTryAcquireAllocationShadowSubmission(
    _Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwWakeAllocationShadowWaiters(
    _Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwAcquireAllocationShadowSubmission(
    _Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwReleaseAllocationShadowSubmission(
    _Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCopyApertureAllocationToBufferLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle,
    _In_ uint64_t ApertureOffset,
    _Out_writes_bytes_(Length) PVOID Destination,
    _In_ SIZE_T Length);
/* SourceVirtualAddress/CopySource are the GpuMmu route: used only when the
 * source is describable by neither the aperture ledger nor its shadow records,
 * which is the normal state for a CDD blit source under a NoPatchingRequired
 * context.  Pass 0/NULL to keep the aperture-only behaviour. */
NTSTATUS AgxwExecuteCddPresent(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE SourceAllocation,
    _In_ HANDLE DestinationAllocation,
    _In_reads_(RectCount) const RECT *DestinationRects,
    _In_ UINT RectCount,
    _In_ const RECT *SourceRect,
    _In_ const RECT *DestinationRect,
    _In_ UINT Color,
    _In_ BOOLEAN ColorFill,
    _In_ uint64_t SourceVirtualAddress,
    _In_opt_ const struct agxw_dma_copy_source *CopySource,
    _Inout_ PAGXW_DISPLAY_ALLOCATION_VIEW ProducedView);
NTSTATUS AgxwMemoryResolveLocalVirtualBase(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle,
    _In_ HANDLE AllocationHandle,
    _In_ uint64_t VirtualAddress,
    _Out_ uint64_t *LocalPhysicalAddress);
NTSTATUS AgxwExecuteCddPresentWithLocal(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE SourceAllocation,
    _In_ uint64_t SourceLocalAddress,
    _In_ HANDLE DestinationAllocation,
    _In_ uint64_t DestinationLocalAddress,
    _In_reads_(RectCount) const RECT *DestinationRects,
    _In_ UINT RectCount,
    _In_ const RECT *SourceRect,
    _In_ const RECT *DestinationRect,
    _In_ UINT Color,
    _In_ BOOLEAN ColorFill,
    _In_ uint64_t SourceVirtualAddress,
    _In_opt_ const struct agxw_dma_copy_source *CopySource,
    _Inout_ PAGXW_DISPLAY_ALLOCATION_VIEW ProducedView);
NTSTATUS AgxwExecuteCddPresentResident(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE SourceAllocation,
    _In_ uint64_t SourceApertureOffset,
    _In_ HANDLE DestinationAllocation,
    _In_ uint64_t DestinationApertureOffset,
    _In_reads_(RectCount) const RECT *DestinationRects,
    _In_ UINT RectCount,
    _In_opt_ const RECT *SourceRect,
    _In_ const RECT *DestinationRect,
    _In_ UINT Color,
    _In_ BOOLEAN ColorFill);
NTSTATUS AgxwExecuteUserBltPresent(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE ProcessHandle,
    _In_ uint32_t VmId,
    _Inout_ PAGXW_CDD_DMA_PRIVATE Record);
ULONG AgxwDescribeDisplayAllocationRefusal(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle);
BOOLEAN AgxwDisplayAllocationNeedsSnapshot(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle);
/* Fix (b) (integration/j813-unified-display/SNAPSHOT-FLIP-FAILURES.md): the
 * two standard snapshot slots belong to the display, which maps each once at
 * the flip start. SlotPages reserves both slots, sized as CreateAllocation
 * sizes a primary of Length bytes, and returns slot Slot's first
 * pages(Length) physical pages; PASSIVE, takes DeviceLock. FillLocked copies
 * a standard primary's first Length bytes into slot Slot, which the caller
 * proved the DCP retired; DeviceLock held. */
NTSTATUS AgxwStandardSnapshotSlotPages(PAGXW_ADAPTER Adapter, SIZE_T Length, ULONG Slot,
    uint64_t *Pages, SIZE_T Capacity, SIZE_T *Count);
NTSTATUS AgxwStandardSnapshotFillLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    SIZE_T Length, ULONG Slot);
struct agxw_unified_snapshot_copy_v1;
struct agxw_unified_refill_origin_v1;
BOOLEAN AgxwStandardSnapshotAccount(PAGXW_ADAPTER Adapter, BOOLEAN Held, BOOLEAN Copied,
    BOOLEAN FromSetAddress, uint64_t LockWaitUs, uint64_t CopyUs, SIZE_T Bytes,
    struct agxw_unified_snapshot_copy_v1 *Record, struct agxw_unified_refill_origin_v1 *Origin);
NTSTATUS AgxwStandardBackingMutationReadyLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle);
/* Ruling 2, DeviceLock held (AppleAgxWddmMemory.c): the kernel's own CPU
 * writer of a standard primary's pages is in a write; the revoked mark that
 * makes every such writer drop out at its next row, and its clearing when the
 * allocation is mapped again. */
BOOLEAN AgxwStandardBackingCpuUserLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle);
VOID AgxwStandardBackingRevokeCpuUsersLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle);
VOID AgxwStandardBackingClearRevokedLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle);
/* Ruling 3, the display as a class-A user of aperture pages
 * (AppleAgxWddmDisplay.c). DeviceLock held: no new flip may take pages
 * [FirstPage, FirstPage + Pages) until the revoke ends. PASSIVE, any lock:
 * ask the flip worker to move scan-out off the range and remove the range
 * from the display's translation; the state is 0 while pending, 1 done with
 * the switch acknowledged, 2 done with the display path lost, 3 failed (an
 * UnmapScanout failed: nothing released, the unmap must fail closed). */
VOID AgxwDisplayRevokeApertureRangeLocked(PAGXW_ADAPTER Adapter, SIZE_T FirstPage, SIZE_T Pages);
VOID AgxwDisplayRequestApertureRemoval(PAGXW_ADAPTER Adapter);
LONG AgxwDisplayApertureRemovalState(PAGXW_ADAPTER Adapter);
VOID AgxwDisplayWaitApertureRemoval(PAGXW_ADAPTER Adapter, LONGLONG Timeout100ns);
VOID AgxwDisplayEndApertureRevokeLocked(PAGXW_ADAPTER Adapter);
VOID AgxwDisplayRevokeAllocationLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle);
VOID AgxwDisplayEndAllocationRevoke(PAGXW_ADAPTER Adapter);
HANDLE AgxwCanonicalAllocationHandle(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle);

BOOLEAN AgxwReferenceDisplayAllocation(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle,
    _Out_ PAGXW_DISPLAY_ALLOCATION_VIEW View);
ULONG AgxwDisplayAllocationStride(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle);
BOOLEAN AgxwDisplayAllocationIsPrimary(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle);
BOOLEAN AgxwDisplayAllocationGpuWritePendingLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle);
BOOLEAN AgxwDisplayAllocationNeverWrittenLocked(
    _In_ PAGXW_ADAPTER Adapter, _In_ HANDLE AllocationHandle);
/* Producer S1 (D3): a standard primary's state for the flip worker, under
 * DeviceLock (AGXW_DISPLAY_STANDARD_*, core/agxw_scanout.h). 0 for anything
 * that is not a standard primary. */
ULONG AgxwDisplayStandardPrimaryStateLocked(
    _In_ PAGXW_ADAPTER Adapter, _In_ HANDLE AllocationHandle);
/* Producer S1: the sink wake, called by AgxwPrimaryWritesCancelLocked's
 * unpublished branch and AgxwPrimaryWritesQuarantineLocked when the set names
 * a standard primary (PASSIVE, DeviceLock held; interlocked only). */
VOID AgxwDisplayStandardWriteSetFinished(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwDisplaySetAllocationScanoutActive(
    _In_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE AllocationHandle,
    _In_ BOOLEAN Active);
/* Producer S1: cancel the park timer and clear the park (keep, stop, Remove). */
VOID AgxwDisplayCancelPark(_Inout_ PAGXW_ADAPTER Adapter);
/* Producer S1: FALSE until step S4 admits producer mode. */
BOOLEAN AgxwUnifiedProducerMode(_In_ PAGXW_ADAPTER Adapter);
/* Producer S1: the G17 render state's Outstanding count (0 without one). */
LONG AgxwG17RenderOutstandingCount(_In_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwDisplayAllocationDestroyPending(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle);
VOID AgxwDereferenceDisplayAllocation(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle);
/* Copy the displayed image into a freshly created scanout surface so a
 * content-free ownership transition can publish truthfully instead of showing
 * a zeroed buffer. PASSIVE only; DeviceLock held. */
/* One reusable set of the five per-submission buffers, provisioned and
 * released with the other adapter-lifetime windows. Defined in Submit.c where
 * the buffer types are visible. */
VOID AgxwSubmitScratchProvision(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwSubmitResolutionInvalidateLocked(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwSubmitScratchRelease(_Inout_ PAGXW_ADAPTER Adapter);

NTSTATUS AgxwDisplaySeedScanoutPagesLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_reads_(PageCount) const uint64_t *SourcePages,
    _In_reads_(PageCount) const uint64_t *DestinationPages,
    _In_ SIZE_T PageCount, _In_ BOOLEAN Cached);

NTSTATUS AgxwResyncDisplayFallbackBacking(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle);
/* Post-CDD-present refresh: if the destination primary's display-live panel
 * source is its complete-fallback backing, copy the just-blitted primary
 * into it.  STATUS_NOT_FOUND = destination is not fallback-scanned (no copy
 * needed).  PASSIVE only; takes the memory lock. */
NTSTATUS AgxwMemoryRefreshDisplayedFallback(
    _In_ PAGXW_ADAPTER Adapter, _In_ HANDLE AllocationHandle);

NTSTATUS AgxwReferenceDisplayPhysicalPagesLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle,
    _In_ uint64_t ApertureOffset,
    _In_ SIZE_T Length,
    _Out_writes_to_(ReferenceCapacity, *ReferenceCount)
        PAGXW_DISPLAY_PHYSICAL_REFERENCE References,
    _In_ SIZE_T ReferenceCapacity,
    _Out_ SIZE_T *ReferenceCount);
VOID AgxwDereferenceDisplayPhysicalPagesLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_updates_(ReferenceCount)
        PAGXW_DISPLAY_PHYSICAL_REFERENCE References,
    _In_ SIZE_T ReferenceCount);
/* v52 diagnostics: exact backing-pool bitmap census plus the consistent last
 * CreateAllocation failure latch. PASSIVE only; takes DeviceLock briefly. */
struct agxw_paging_diagnostics;
VOID AgxwFillMemoryDiagnostics(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_paging_diagnostics *Diagnostics);
/* v51 diagnostics: adoption counters plus the on-demand bounded read of the
 * latched scanout page vector.  PASSIVE only; takes DeviceLock briefly. */
VOID AgxwFillAdoptionDiagnostics(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_paging_diagnostics *Diagnostics);
NTSTATUS AgxwCopyDisplayAllocationRectsToFrameBuffer(
    PAGXW_ADAPTER Adapter,
    const AGXW_DISPLAY_ALLOCATION_VIEW *View,
    PHYSICAL_ADDRESS PrimaryAddress,
    const RECT *Rects,
    UINT RectCount);

VOID AgxwInitializeDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwStartDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwQuiesceDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwFinalizeDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwDisplayStartThread(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwDisplayStopThread(_Inout_ PAGXW_ADAPTER Adapter, _In_ BOOLEAN FreeState);
VOID AgxwDisplayQuiesceSnapshotTelemetry(_Inout_ PAGXW_ADAPTER Adapter,
                                         _In_ BOOLEAN FreeState);
VOID AgxwQueueDisplayFlipWorker(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwDisplayRetryOwedReap(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwBeginDisplayPowerWakeTransition(
    _Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwEndDisplayPowerWakeTransition(
    _Inout_ PAGXW_ADAPTER Adapter, BOOLEAN PromoteNewest);
VOID AgxwDisplayVsyncScheduleInit(VOID);
NTSTATUS AgxwControlDisplayVsync(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ DXGK_INTERRUPT_TYPE InterruptType,
    _In_ BOOLEAN EnableInterrupt);
NTSTATUS AgxwGetScanLine(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_GETSCANLINE *Args);
NTSTATUS AgxwDisplayQueueFlipForBlt(
    PAGXW_ADAPTER Adapter, HANDLE Allocation,
    PHYSICAL_ADDRESS PrimaryAddress);
NTSTATUS AgxwCheckMultiPlaneOverlaySupport2(
    const HANDLE hAdapter,
    DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT2 *Check);
NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay2(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY2 *Args);
/* BASE revision of the MPO pair -- the two slots a 0x6003
 * DRIVER_INITIALIZATION_DATA actually exposes to dxgkrnl below the rev-2/rev-3
 * revisions.  See the registration comment in AppleAgxWddm.c and the
 * implementation rationale in AppleAgxWddmDisplay.c. */
NTSTATUS AgxwCheckMultiPlaneOverlaySupport(
    const HANDLE hAdapter,
    DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT *Check);
NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY *Args);
NTSTATUS AgxwSetVidPnSourceAddress(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETVIDPNSOURCEADDRESS *Args);

/* ---------------------------------------------------------------------------
 * The WDDM 2.1 delta.  These six are the entire set DRIVER_INITIALIZATION_DATA
 * gains between DXGKDDI_INTERFACE_VERSION_WDDM2_0 and _WDDM2_1, so they are
 * exactly what the 0x6003 pin at the top of this file costs.  Five are display
 * side and live in AppleAgxWddmDisplay.c; ValidateUpdateAllocationProperty is
 * a memory-manager DDI and lives with the rest of the allocation surface in
 * AppleAgxWddmMemory.c.
 * ------------------------------------------------------------------------- */
NTSTATUS AgxwCheckMultiPlaneOverlaySupport3(
    const HANDLE hAdapter,
    DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT3 *Check);
NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay3(
    const HANDLE hAdapter,
    DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *Args);
NTSTATUS AgxwPostMultiPlaneOverlayPresent(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_POSTMULTIPLANEOVERLAYPRESENT *PostPresent);
NTSTATUS AgxwControlModeBehavior(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_CONTROLMODEBEHAVIOR *Args);
NTSTATUS AgxwUpdateMonitorLinkInfo(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_UPDATEMONITORLINKINFO *Args);
/* AppleAgxWddmMemory.c */
NTSTATUS AgxwValidateUpdateAllocationProperty(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_VALIDATEUPDATEALLOCPROPERTY *Args);

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
/* WDDM 2.2 surface.  Compiled out at the 0x6003 pin above and kept only so
 * that raising AGXW_DDI_INTERFACE_VERSION to 0x700A is a change to one number.
 * AppleAgxWddmDisplay.c owns the overlay caps queries; AppleAgxWddmHwSched.c
 * owns the hardware-scheduling family and the periodic frame notifications,
 * all of which refuse rather than pretend (see that file's header comment). */
NTSTATUS AgxwGetMultiPlaneOverlayCaps(
    const HANDLE hAdapter,
    DXGKARG_GETMULTIPLANEOVERLAYCAPS *Caps);
NTSTATUS AgxwGetPostCompositionCaps(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_GETPOSTCOMPOSITIONCAPS *Caps);
NTSTATUS AgxwCreateHwContext(
    _In_ CONST HANDLE hDevice,
    _Inout_ DXGKARG_CREATEHWCONTEXT *Args);
NTSTATUS AgxwDestroyHwContext(_In_ CONST HANDLE hHwContext);
NTSTATUS AgxwCreateHwQueue(
    _In_ CONST HANDLE hHwContext,
    _Inout_ DXGKARG_CREATEHWQUEUE *Args);
NTSTATUS AgxwDestroyHwQueue(_In_ CONST HANDLE hHwQueue);
NTSTATUS AgxwSubmitCommandToHwQueue(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SUBMITCOMMANDTOHWQUEUE *Args);
NTSTATUS AgxwSwitchToHwContextList(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SWITCHTOHWCONTEXTLIST *Args);
NTSTATUS AgxwResetHwEngine(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_RESETHWENGINE *Args);
NTSTATUS AgxwCreatePeriodicFrameNotification(
    _Inout_ DXGKARG_CREATEPERIODICFRAMENOTIFICATION *Args);
NTSTATUS AgxwDestroyPeriodicFrameNotification(
    _In_ CONST DXGKARG_DESTROYPERIODICFRAMENOTIFICATION *Args);
#endif /* DXGKDDI_INTERFACE_VERSION_WDDM2_2 */

/* AppleAgxWddmRender.c -- UTM-style classic command-to-DMA translation.
 * Hardware publication remains exclusively in SubmitCommandVirtual. */
NTSTATUS AgxwRender(_In_ HANDLE hContext,
                    _Inout_ DXGKARG_RENDER *pRender);
NTSTATUS AgxwPresent(_In_ HANDLE hContext,
                     _Inout_ DXGKARG_PRESENT *pPresent);

/* AppleAgxWddmPaging.c -- immediate CPU-virtual WDDM 2 page-table updates
 * and explicit per-ASID TLB invalidation. */
NTSTATUS AgxwBuildPagingBuffer(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_BUILDPAGINGBUFFER *pBuildPagingBuffer);
NTSTATUS AgxwInitializePagingState(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwDestroyPagingState(_Inout_ PAGXW_ADAPTER Adapter);
/* Live SystemContext registry maintenance.  Both must be called with
 * DeviceLock held (Create/DestroyContext hold it via AgxwContextLock, which is
 * the same push lock BuildPagingBuffer takes via AgxwPagingLock). */
VOID AgxwPagingRegisterSystemContextLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ PVOID Context,
    _In_ BOOLEAN IsCompanion);
VOID AgxwPagingUnregisterSystemContextLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ PVOID Context);
UINT AgxwPagingClassifySystemContextLocked(
    _In_ PAGXW_ADAPTER Adapter, _In_ PVOID Context);
/* DeviceLock must be held after all devices/VMs for ProcessHandle are gone. */
VOID AgxwReleasePageTableShadowsForProcessLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle);
/* Rule B (MEMORY-MODEL.md): what a resolver caller writes the answer into.
 * A TABLE answer (a parent entry; 16 KiB) is only ever a kernel-owned twin,
 * never another process's root; a ROOT answer (SetRootPageTable, the
 * FLUSH_TLB root) is a TABLE answer that is a root of exactly OwnerProcess;
 * a LEAF answer is never a twin. */
#define AGXW_RESOLVE_LEAF 1u
#define AGXW_RESOLVE_TABLE 2u
#define AGXW_RESOLVE_ROOT 3u
/* Rule B outcomes, recorded like a dropped update (the process mark of
 * AgxwProcessNoteDroppedUpdateLocked, PagingDroppedUpdates): beyond the
 * agxw_paging_update_detail values and below 161. */
#define AGXW_RULE_B_DETAIL_TABLE_ENTRY 25u  /* a directory entry written invalid */
#define AGXW_RULE_B_DETAIL_ROOT_NO_TWIN 26u /* a root with no twin to be had */
#define AGXW_RULE_B_OPERATION_SET_ROOT 63u  /* not a DXGK_OPERATION: SetRootPageTable */
/* Boot 2 (M4): a twin of this process named a twin reclaimed for another
 * process; the entry was written invalid before the record was freed. */
#define AGXW_RULE_B_DETAIL_RECLAIM_NAMED 40u
/* Boot 2 (C2 round 3, rule D; the delta reader at df9d4936, N-5): a
 * client's one-entry InitialUpdate leaf naming a page VidMm keeps a table in,
 * dropped (AGXW_UPDATE_DETAIL_TABLE_AS_DATA has this value): its own number
 * in this space, the next free one after 40. */
#define AGXW_RULE_D_DETAIL_TABLE_AS_DATA 41u
/* Rule A: a leaf naming an unmapped aperture page was revoked (ruling 1). */
#define AGXW_RULE_A_DETAIL_REVOKED 27u
/* A13: a twin built from VidMm's page got some of its entries invalid. */
#define AGXW_RULE_A_DETAIL_REBUILD 28u
/* Boot 2 (M3, case A): a valid entry of a walked process (one with an
 * accepted G17 submit) was removed or replaced; no later submit of it runs. */
#define AGXW_RULE_A_DETAIL_WALKED_CHANGE 39u
/* Part 3: an aperture VIRTUAL_TRANSFER or VIRTUAL_FILL left its pages alone
 * (the revoked mark, a range under revocation). */
#define AGXW_RULE_C_DETAIL_VIRTUAL_LEFT 29u
/* Part 4: COPY_PAGE_TABLE_ENTRIES wrote an entry invalid (the process is
 * marked) or left a range undone, and a request past a class A bound failed
 * because the GPU off was not confirmed (the step in the where's flags). */
#define AGXW_RULE_C_DETAIL_COPY_INVALIDATED 30u
#define AGXW_RULE_C_DETAIL_COPY_SKIPPED 31u
#define AGXW_RULE_C_DETAIL_GPU_OFF_UNCONFIRMED 32u
/* Part 6: a rebuild from VidMm's page wrote entries a COPY had written invalid. */
#define AGXW_RULE_C_DETAIL_COPY_REBUILD 33u
/* Part 8: a VIRTUAL op met a range not established for its allocation and
 * moved no further byte (the one exit). */
#define AGXW_RULE_C_DETAIL_NOT_ESTABLISHED 34u
/* Part 8: an UPDATE refusal took the one exit: the request succeeded, its
 * entries were written invalid where they could be placed, the process
 * marked or the adapter taken dead (the class in the where's count). */
#define AGXW_RULE_C_DETAIL_UPDATE_NOT_ESTABLISHED 35u
/* Part 8 (point 2(b)): an allocation destroyed while still mapped; its
 * entries unmapped by the UNMAP path (the entries in the where's count). */
#define AGXW_RULE_C_DETAIL_DESTROYED_MAPPED 36u
/* Part 8 (P2): an UNMAP whose handles do not match the range it names; the
 * range unmapped as for any UNMAP. */
#define AGXW_RULE_C_DETAIL_UNMAP_HANDLE_MISMATCH 37u
/* Part 8 (N2): a MAP unmapped a dead allocation's live entry over its range
 * first, by the UNMAP path. */
#define AGXW_RULE_C_DETAIL_MAP_DEAD_ENTRY_UNMAPPED 38u
/* DeviceLock must be held. Resolves Segment0 directly and Segment1 only
 * through the live aperture MDL ledger; Purpose is AGXW_RESOLVE_LEAF,
 * AGXW_RESOLVE_TABLE or AGXW_RESOLVE_ROOT. */
BOOLEAN AgxwResolveGpuPhysicalAddressLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ CONST D3DGPU_PHYSICAL_ADDRESS *Address,
    SIZE_T Length,
    _In_opt_ HANDLE OwnerProcess,
    ULONG Purpose,
    _Out_ uint64_t *PhysicalAddress);
/* DeviceLock must be held. Rule B for the two root callers (SetRootPageTable
 * and the FLUSH_TLB root) when the root has no twin: TRUE with a fresh empty
 * twin bound and returned; FALSE when none can be had, and OwnerProcess's
 * devices are then in error (never the adapter). */
BOOLEAN AgxwRootWithoutTwinLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ CONST D3DGPU_PHYSICAL_ADDRESS *Address,
    _In_opt_ HANDLE OwnerProcess,
    ULONG Operation,
    _Out_ uint64_t *PhysicalAddress);
/* DeviceLock must be held. Part 8 (the coordinator's ruling on P1): what
 * DestroyAllocation does with the ledger. It never fails and never unmaps:
 * the live entries still carrying the allocation's stamp are counted
 * (entries and pages) and journalled as "allocation destroyed while still
 * mapped", and stay live with a stamp no allocation has any more, which no
 * lookup matches. */
VOID AgxwApertureNoteDestroyedAllocationLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint64_t Stamp);
/* DeviceLock must be held (and is held again on return; an UNMAP's waits
 * release it). Part 8 (point 2(b)): DestroyAllocation's purge, not called
 * since the ruling on P1 (boot 2's list). Every live
 * ledger entry of the allocation Allocation names with stamp Stamp is
 * unmapped by the UNMAP path itself (AgxwApertureRequestLocked), with its
 * outcomes and bounds, before the allocation's memory is freed. Counted and
 * journalled as "allocation destroyed while still mapped". A failure is the
 * UNMAP's own (the fail-closed record). */
NTSTATUS AgxwApertureUnmapDestroyedAllocationLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE Allocation,
    uint64_t Stamp);
/* Part 8 (point 2(a)): the stamp of the allocation Allocation names, its
 * CreateGeneration (64-bit, taken at CreateAllocation, never reused, never
 * 0); 0 for a handle that names no live allocation (Memory.c). */
uint64_t AgxwAllocationStampLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE Allocation);
/* DeviceLock must be held. Part 8 (P2): the same stamp, found by looking the
 * handle's value up in the adapter's live allocation list, never by reading
 * through it, so a destroyed allocation's freed handle is never read. */
uint64_t AgxwAllocationStampByLookupLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE Allocation);
/* DeviceLock must be held. Part 8 (M2): the allocation a live driver handle
 * resolves to (an open handle's allocation), read through it; NULL if none. */
HANDLE AgxwAllocationResolveLocked(_In_ PAGXW_ADAPTER Adapter, _In_opt_ HANDLE Allocation);
/* DeviceLock must be held. Part 8: TRUE when the live allocation whose
 * handle value is Allocation and whose CreateGeneration is Stamp, found in
 * the live allocation list by value, has been destroyed by Windows with its
 * destroy deferred (DestroyPending), read from that live object. */
BOOLEAN AgxwAllocationDestroyPendingByLookupLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE Allocation,
    uint64_t Stamp);
/* DeviceLock must be held. Part 8, for SetRootPageTable (178-setroot, the
 * coordinator's ruling on open point 3: a smaller NumEntries is honoured).
 * Root entries FirstEntry to the root's last (agxw_page_table_entry_count(2))
 * written invalid in the twin only, and only when the live twin at
 * RootHardwarePhysical is a root of exactly OwnerProcess and no page-table
 * transaction is open. *ValidBefore: how many of them were valid. FALSE,
 * with nothing written and *ValidBefore 0, otherwise. Marks, flushes and
 * journals nothing. FirstEntry 0 covers NumEntries 0. */
BOOLEAN AgxwRootTwinInvalidateFromLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint64_t RootHardwarePhysical,
    _In_ HANDLE OwnerProcess,
    ULONG FirstEntry,
    _Out_ ULONG *ValidBefore);
/* DeviceLock must be held. Rule B: TRUE when HardwarePhysical is a live
 * twin owned by exactly OwnerProcess and recorded as its root (RootOwner). */
BOOLEAN AgxwRecordedRootTwinLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint64_t HardwarePhysical,
    _In_ HANDLE OwnerProcess);
/* DeviceLock must be held. Exact historical Segment-1 SetRoot identity only;
 * arbitrary unresolved aperture offsets are never accepted. */
BOOLEAN AgxwResolveHistoricalPageTableRootLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ CONST D3DGPU_PHYSICAL_ADDRESS *Address,
    _In_ HANDLE OwnerProcess,
    uint64_t DesiredRoot,
    _Out_ uint64_t *PhysicalAddress,
    _Out_ UINT *Detail);
BOOLEAN AgxwResolveGpuCpuPageLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint64_t PhysicalAddress,
    _Out_ uint64_t *CpuCookie);
/* DeviceLock must be held. Unlike the table-only resolver above, this span
 * resolver deliberately includes live allocation MDLs and is used only to
 * read a UAT-proven submission payload. */
BOOLEAN AgxwResolveGpuReadbackCpuSpanLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint64_t PhysicalAddress,
    SIZE_T Length,
    _Out_ uint64_t *CpuCookie);
PAGXW_PAGE_TABLE_SHADOW AgxwFindPageTableShadowByHardwareCpuLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint64_t HardwareCpu);
NTSTATUS AgxwFlushDirectWbCleanBatchLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_reads_(Count) const uint64_t *PhysicalPages,
    ULONG Count);
static __forceinline BOOLEAN AgxwDirectWbMarkTestLocked(
    _In_opt_ const AGXW_PAGE_TABLE_SHADOW *Twin,
    ULONG Index)
{
    if (Twin == NULL)
        return FALSE;
    return agxw_direct_wb_mark_test(&Twin->DirectWb, (uint32_t)Index) != 0
               ? TRUE
               : FALSE;
}

/* AppleAgxWddmDevice.c -- one WDDM device per real user UAT context. */
NTSTATUS AgxwCreateDevice(_In_ HANDLE hAdapter,
                          _Inout_ DXGKARG_CREATEDEVICE *pCreateDevice);
NTSTATUS AgxwDestroyDevice(_In_ HANDLE hDevice);
/* Both process helpers require the caller to hold Adapter->DeviceLock. This
 * permits pointer-identity validation without dereferencing an opaque handle
 * and makes process destruction atomic with device/paging use. */
BOOLEAN AgxwProcessHandleValid(
    _In_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE ProcessHandle);
BOOLEAN AgxwProcessDeviceCompatible(
    _In_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE ProcessHandle,
    ULONG Pasid);
BOOLEAN AgxwProcessDeviceReferenceLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle,
    ULONG Pasid,
    _Out_ BOOLEAN *SystemProcessOwner);
BOOLEAN AgxwProcessDeviceDereferenceLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle);
BOOLEAN AgxwProcessPagingDmaContextReferenceLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle);
BOOLEAN AgxwProcessPagingDmaContextDereferenceLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle);
BOOLEAN AgxwProcessOwnsPagingDmaContextLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle);
BOOLEAN AgxwProcessPagingDmaTwinLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle,
    _Out_ uint64_t *PhysicalAddress);
NTSTATUS AgxwAllocatePagingDmaTwin(
    _Outptr_result_bytebuffer_(AGXW_WDDM_LARGE_PAGE_SIZE) PVOID *HardwareOut,
    _Out_ PHYSICAL_ADDRESS *PhysicalOut);
VOID AgxwFreePagingDmaTwin(
    _Inout_ PVOID *Hardware,
    _Inout_ PHYSICAL_ADDRESS *PhysicalAddress);
/* DeviceLock: the process's per-boot ordinal (its CreateProcess order,
 * DirectBindingGeneration), 0 when unknown. Persisted and journaled in place
 * of the handle (FAILURE-MODES-refusal-evidence.md K1). */
ULONG64 AgxwProcessOrdinalLocked(PAGXW_ADAPTER Adapter, HANDLE ProcessHandle);
HANDLE AgxwProcessOwnerPidLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle);
BOOLEAN AgxwProcessPagingRootLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle,
    _Out_ uint64_t *RootPhysicalAddress);
BOOLEAN AgxwProcessRootSnapshotLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle,
    ULONG Pasid,
    _Out_ uint64_t *RootPhysicalAddress,
    _Out_ UINT *RootEntries);
/* AppleAgxWddmProcess.c -- WDDM process handles and VidMm root publication. */
NTSTATUS AgxwCreateProcess(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_CREATEPROCESS *pArgs);
NTSTATUS AgxwDestroyProcess(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST HANDLE hKmdProcess);
SIZE_T AgxwGetRootPageTableSize(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_GETROOTPAGETABLESIZE *pArgs);
VOID AgxwSetRootPageTable(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETROOTPAGETABLE *pSetPageTable);

/* AppleAgxWddmContext.c -- one WDDM context per real persistent AGX queue. */
NTSTATUS AgxwCreateContext(_In_ HANDLE hDevice,
                           _Inout_ DXGKARG_CREATECONTEXT *pCreateContext);
NTSTATUS AgxwDestroyContext(_In_ HANDLE hContext);
/* Acquires DeviceLock internally; callers must resolve before taking it. */
BOOLEAN AgxwResolveContextVmId(_In_ HANDLE hContext,
                               _In_ PAGXW_ADAPTER Adapter,
                               _Out_ uint32_t *VmId);
/* DeviceLock must be held. SetRootPageTable additionally admits exact
 * lightweight wrappers that own an ordinary device VM; a SystemDevice
 * SystemContext is returned as the explicit rootless kind with VmId zero. */
BOOLEAN AgxwResolveSetRootContextLocked(
    _In_ HANDLE hContext,
    _In_ PAGXW_ADAPTER Adapter,
    _Out_ uint32_t *VmId,
    _Out_ UINT *ContextKind,
    _Outptr_ PAGXW_DEVICE *Device,
    _Out_ UINT *Detail);
/* DeviceLock is the sole queue-lifetime/ledger lock today: there is no
 * independent QueueLock. SubmitCommandVirtual acquires DeviceLock exclusive,
 * resolves this view, and retains the lock through ledger reservation, ring
 * mutation/publication and AgxwQueueMarkFirmwareObserved. If a QueueLock is
 * introduced later, the only legal nesting is DeviceLock -> QueueLock. */
NTSTATUS AgxwResolveSubmitContextLocked(
    _In_ HANDLE hContext,
    _In_ PAGXW_ADAPTER Adapter,
    _Out_ PAGXW_SUBMIT_CONTEXT_VIEW View);

/* AppleAgxWddmQueue.c -- persistent context queue/UAT backing. */
NTSTATUS AgxwInitializeQueueBackend(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwEnableQueueBackend(_Inout_ PAGXW_ADAPTER Adapter);
/* PASSIVE_LEVEL + DeviceLock. Rebuild every firmware-visible retained queue
 * byte after a verified TDR ASC stop; no backing or DVA changes ownership. */
NTSTATUS AgxwQueueRebuildRetainedFirmwareEpochLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
/* PASSIVE_LEVEL + DeviceLock. Reopen the rebuilt queue only after retained
 * ASC/RTKit/initdata freshness has been proved by the lifecycle owner. */
NTSTATUS AgxwQueuePublishRetainedFirmwareEpochLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
/* PASSIVE_LEVEL + DeviceLock. The prepare half runs only while fw_status says
 * halted and leaves the backend globally poisoned. The publish half runs from
 * RestartFromTimeout only after the ordered resume publication succeeded. */
NTSTATUS AgxwQueueVerifyPipeChannelsIdleForInPlaceResumeLocked(
    _In_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwQueuePrepareInPlaceFirmwareEpochLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwQueuePublishInPlaceFirmwareEpochLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwQueueReRingPendingDevCtrlDoorbellLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwQueueBackendReleaseHeaps(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwDestroyQueueBackend(_Inout_ PAGXW_ADAPTER Adapter);
/* Caller holds DeviceLock. SubmitCommandVirtual calls this only after the
 * first RunWorkQueue transport send for this exact ledger generation. */
NTSTATUS AgxwQueueMarkFirmwareObserved(_Inout_ PAGXW_ADAPTER Adapter,
                                      uint32_t ContextId,
                                      uint32_t QueueGeneration);
NTSTATUS AgxwCompletionDrainAuxiliaryChannelsLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwQueueNoteFirmwarePowerOffLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwQueueResolveSubmitViewLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint32_t VmId,
    uint32_t ContextGeneration,
    uint32_t Priority,
    uint64_t UscExecBase,
    _Out_ PAGXW_SUBMIT_CONTEXT_VIEW View);
NTSTATUS AgxwQueueQueryPriorEventsLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    _Out_writes_(2) bool PriorEvents[2]);
VOID AgxwQueueElideRedundantPriorBarriersLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    _Inout_ struct ntasi_agx_submit_plan *Plan);
NTSTATUS AgxwQueuePredictInitBufferLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint32_t RequiredBlocks,
    _Out_ BOOLEAN *NeedInitBuffer);
NTSTATUS AgxwQueueEnsureTvbForRenderLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint32_t RequiredBlocks,
    _Out_ BOOLEAN *Grew);
NTSTATUS AgxwQueueSceneBeginLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    _Out_ uint32_t *Slot,
    _Out_ BOOLEAN *Rebind);
NTSTATUS AgxwQueueSceneCompleteLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint32_t Slot);
NTSTATUS AgxwQueueSceneInvalidateLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration);
uint64_t AgxwQueueTpcCurrentSizeLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration);
NTSTATUS AgxwQueueTpcPrepareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint64_t SubmissionToken,
    uint64_t RequiredSize,
    _In_opt_ const struct ntasi_agx_vm_heap_transaction_allocation
        *NewAllocation,
    _Out_ struct ntasi_agx_vm_heap_transaction_allocation *Selected);
NTSTATUS AgxwQueueTpcAbortLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint64_t SubmissionToken);
NTSTATUS AgxwQueueTpcPublishLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint64_t SubmissionToken);
NTSTATUS AgxwQueueTpcCompleteLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint64_t SubmissionToken);
/* DeviceLock-held, PASSIVE_LEVEL submission backing transaction. The opaque
 * object owns global + per-VM heap reservations and their CPU aliases until
 * abort or completion retirement. */
NTSTATUS AgxwQueueSubmitBackingPrepareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DEVICE Device,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submission_memory_plan *Memory,
    _In_ const struct agxw_submit_transaction *Transaction,
    _In_reads_(NTASI_AGX_SUBMIT_MAX_HW_COMMANDS)
        const uint32_t SceneSlot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    uint64_t SceneMask,
    uint64_t RebindMask,
    _Outptr_ PAGXW_SUBMIT_BACKING *Backing);
const struct ntasi_agx_submission_binding_set *
AgxwQueueSubmitBackingBindingsLocked(
    _In_ const AGXW_SUBMIT_BACKING *Backing);
NTSTATUS AgxwQueueSubmitBackingAbortLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing);
NTSTATUS AgxwQueueSubmitBackingPublishLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing);
NTSTATUS AgxwQueueSubmitBackingRetireLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing);
NTSTATUS AgxwQueueSubmitBackingAttachTokenLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _In_ const struct agxw_submit_transaction *Transaction);
/* The operation transaction owns initdata.pending_submissions from the
 * accepted KickFW until completion retires this exact token. Attach prepares
 * it; acquire is idempotent across provably-prewrite mailbox backpressure. */
NTSTATUS AgxwQueueSubmitBackingOperationAcquireLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing);
NTSTATUS AgxwQueueSubmitBackingRetainWritebackPhysicalLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _In_ uint64_t PhysicalAddress);
NTSTATUS AgxwRetainPrimaryWriteAllocationByPhysicalLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t PhysicalAddress,
    _Outptr_ PAGXW_ALLOCATION *AllocationOut);
NTSTATUS AgxwRetainPrimaryWriteAllocationByPhysicalExLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t PhysicalAddress,
    _Outptr_ PAGXW_ALLOCATION *AllocationOut,
    _Out_opt_ BOOLEAN *IsCanonicalDirectScanoutOut,
    _Out_opt_ SIZE_T *PageIndexOut);
VOID AgxwReleasePrimaryWriteAllocationLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_ALLOCATION Allocation,
    _In_ BOOLEAN Succeeded);
NTSTATUS AgxwRetainPrimaryReadAllocationByPhysicalLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t PhysicalAddress,
    _Outptr_ PAGXW_ALLOCATION *AllocationOut);
VOID AgxwReleasePrimaryReadAllocationLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_ALLOCATION Allocation);
NTSTATUS AgxwQueueSubmitBackingRetainPrimaryWritePhysicalLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _In_ uint64_t PhysicalAddress);
NTSTATUS AgxwQueueSubmitBackingRetainPrimaryWritePhysicalExLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _In_ uint64_t PhysicalAddress,
    _Out_opt_ BOOLEAN *IsCanonicalDirectScanoutOut,
    _Out_opt_ PAGXW_ALLOCATION *AllocationOut,
    _Out_opt_ SIZE_T *PageIndexOut);
NTSTATUS AgxwQueueSubmitBackingRetainPrimaryReadPhysicalLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _In_ uint64_t PhysicalAddress);
NTSTATUS AgxwQueueSubmitBackingRetainWritebackPhysicalCachedLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _In_ uint64_t PhysicalAddress,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache,
    _In_opt_ const struct agxw_submit_va_resolution *Resolution,
    _In_opt_ const struct agxw_submit_resolution_token *Token);
BOOLEAN AgxwQueueSubmitBackingHasWritebackLocked(
    _In_ const AGXW_SUBMIT_BACKING *Backing);
VOID AgxwQueueSubmitBackingSetFullscreenDiagnosticLocked(
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    uint32_t RenderSerial,
    uint64_t TargetPhysical);
NTSTATUS AgxwQueueSubmitBackingValidateWritebackLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_BACKING *Backing);
NTSTATUS AgxwQueueSubmitBackingResetWritebackLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing);
NTSTATUS AgxwQueueSubmitBackingRetainReadPhysicalLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _In_ uint64_t PhysicalAddress);
NTSTATUS AgxwQueueSubmitBackingAdoptReadSnapshotLocked(
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot);
NTSTATUS AgxwQueueSubmitBackingValidateReadsLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_BACKING *Backing);
NTSTATUS AgxwQueueSubmitBackingPreparePublicationLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_BACKING *Backing,
    _Out_ PAGXW_SUBMIT_PUBLICATION_VIEW View);
NTSTATUS AgxwQueueSubmitPublicationStageRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_PUBLICATION_VIEW *View,
    uint64_t GpuVa, uint64_t Length,
    _Inout_ PAGXW_DIRECT_FLUSH_RUN FlushRun,
    _Out_ PAGXW_DIRECT_RANGE_PUBLICATION Publication);
NTSTATUS AgxwQueueSubmitBackingResetReadsLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing);
NTSTATUS AgxwQueueSubmitBackingClaimWritebackGateLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing);
NTSTATUS AgxwQueueSubmitBackingMarkWritebackDirtyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing);
NTSTATUS AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint64_t Token,
    _In_ BOOLEAN Succeeded);
NTSTATUS AgxwQueueSubmitBackingRetireTokenLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint64_t Token);
NTSTATUS AgxwQueueSubmitTransactionReserveLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Submit,
    _In_reads_(NTASI_AGX_QUEUE_PIPE_COUNT)
        const uint32_t CommandCount[NTASI_AGX_QUEUE_PIPE_COUNT],
    _Inout_ struct agxw_submit_transaction *Transaction);
NTSTATUS AgxwQueueSubmitTransactionMaterializeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Submit,
    _In_ const struct ntasi_agx_submission_memory_plan *Memory,
    _In_ const AGXW_SUBMIT_BACKING *Backing,
    _Inout_ struct agxw_submit_transaction *Transaction);
NTSTATUS AgxwQueueSubmitTransactionAbortLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_submit_transaction *Transaction,
    BOOLEAN LiveVisibility);
NTSTATUS AgxwQueueSubmitTransactionArmLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_submit_transaction *Transaction,
    uint64_t SubmissionFenceId,
    BOOLEAN BackingDurable,
    BOOLEAN SchedulerFenceOwned);
NTSTATUS AgxwQueueSubmitTransactionPublishLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_submit_transaction *Transaction,
    BOOLEAN LiveRingVisible,
    BOOLEAN TransportAccepted,
    BOOLEAN CompletionRouteReady);
/* Accepted/uncertain transport cannot be rolled back. This allocation-free
 * fallback terminalizes the exact armed record, commits its reserved counter,
 * and retains all token backing for the normal fault-notification retirement
 * path. */
NTSTATUS AgxwQueueSubmitTransactionFailIrreversibleLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_submit_transaction *Transaction,
    enum ntasi_agx_queue_fault Fault);
NTSTATUS AgxwQueuePublicationThresholdLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_submit_transaction *Transaction,
    _Outptr_result_bytebuffer_(*Size) uint8_t **Data,
    _Out_ SIZE_T *Size);
NTSTATUS AgxwQueuePublicationBufferCounterLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_submit_transaction *Transaction,
    _Outptr_result_bytebuffer_(*Size) uint8_t **Data,
    _Out_ SIZE_T *Size);
NTSTATUS AgxwQueuePublicationBufferCounterFlushLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_submit_transaction *Transaction);
NTSTATUS AgxwQueuePublicationBoundaryLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_submit_transaction *Transaction,
    enum ntasi_agx_publication_boundary Boundary,
    uint8_t PipeMask);
int AgxwQueueCompletionEventPrepareLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_event_channel_live *Live,
    _In_ const struct agxw_completion_store *CompletionStore,
    _Inout_ struct agxw_completion_transaction *Transaction);
NTSTATUS AgxwQueueCaptureCompletionProgressLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ const struct agxw_completion_transaction *Transaction);
/* TDR-only reader for exact fragment work/microsequence subranges still
 * owned by a published PendingBacking.  This never accepts UMD memory or an
 * arbitrary context-0 DVA and requires a proven firmware/DMA stop. */
int AgxwQueueCopyRetainedSubmissionRangeLocked(
    _In_ PAGXW_ADAPTER Adapter, uint16_t Role, uint64_t Dva,
    _Out_writes_bytes_(Size) PVOID Destination, SIZE_T Size);
/* Lock-free census of outstanding scheduler fences, for ResetFromTimeout
 * entry.  Named ...Locked for consistency with its neighbours; it deliberately
 * takes no lock, because it runs on dxgkrnl's timeout callback. */
VOID AgxwQueuePersistProgress(_In_ PAGXW_ADAPTER Adapter);
VOID AgxwQueueCaptureTimeoutFenceCensusLocked(_In_opt_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwQueueCaptureIdleLedgerLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_tdr_idle_snapshot *Snapshot);

_IRQL_requires_(PASSIVE_LEVEL)
uint32_t AgxwQueueCountRetainedSubmissionsLocked(
    _In_opt_ PAGXW_ADAPTER Adapter);

NTSTATUS AgxwSubmitCaptureLastRenderTdrLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwSubmitCaptureLastRenderFirmwareHaltedLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
int AgxwQueueCompletionEventApplyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct ntasi_agx_event_channel_live *Live,
    _Inout_ struct agxw_completion_store *CompletionStore,
    _Inout_ struct agxw_completion_transaction *Transaction);
int AgxwQueueCompletionTimeoutActionLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_event_channel_live *Live,
    _In_ const struct agxw_completion_transaction *Transaction,
    _Out_ AGXW_COMPLETION_TIMEOUT_ACTION *Action);
int AgxwQueueCompletionTimeoutDiscardLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct ntasi_agx_event_channel_live *Live,
    _Inout_ struct agxw_completion_transaction *Transaction);
VOID AgxwQueueCompletionTimeoutRecoveryResultLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ NTSTATUS Status,
    _In_ const AGXW_RECOVERY_REPORT *Report);
VOID AgxwQueueCompletionTimeoutResetLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
int AgxwQueueCompletionNotificationBeginLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_completion_store *CompletionStore,
    _Out_ struct agxw_completion_notification *Notification);
BOOLEAN AgxwQueueHasPendingCompletionOutcomeLocked(
    _In_ PAGXW_ADAPTER Adapter);
int AgxwQueueCompletionNotificationCommitLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_completion_store *CompletionStore,
    _In_ const struct agxw_completion_notification *Notification);
NTSTATUS AgxwQueueSnapshotBarrierTerminalLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_completion_notification *Notification,
    _Out_writes_(NTASI_AGX_QUEUE_PIPE_COUNT) uint32_t TargetStamp[
        NTASI_AGX_QUEUE_PIPE_COUNT],
    _Out_ uint8_t *PipeMask);
NTSTATUS AgxwQueuePublishBarrierTerminalReceiptsLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_completion_notification *Notification,
    _In_reads_(NTASI_AGX_QUEUE_PIPE_COUNT) const uint32_t TargetStamp[
        NTASI_AGX_QUEUE_PIPE_COUNT],
    uint8_t PipeMask,
    BOOLEAN SchedulerNotified,
    BOOLEAN LedgerCommitted);
int AgxwQueueCompletionFailAllLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    enum ntasi_agx_queue_fault Fault);
NTSTATUS AgxwQueueCompletionStampViewLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _Out_ struct ntasi_agx_event_drain_buffer *FirmwareStamps);
NTSTATUS AgxwQueueDiagReadEventStampPairLocked(
    _In_ PAGXW_ADAPTER Adapter, uint32_t EventSlot,
    _Out_ uint32_t *DriverStamp, _Out_ uint32_t *FirmwareStamp);
NTSTATUS AgxwQueueVmHeapDestroyLocked(_Inout_ PAGXW_DEVICE Device);
/* A process heap has one logical DVA allocator but may temporarily span two
 * VidMm TTBR0 generations while SetRootPageTable migrates sibling ASIDs one
 * at a time. These helpers mirror/withdraw every live heap block in one
 * explicit mapper generation transactionally. DeviceLock is held. */
NTSTATUS AgxwQueueMapProcessRootGenerationLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE KmdProcess, ULONG Pasid,
    _Inout_ PAGXW_USER_UAT_STATE State);
NTSTATUS AgxwQueueUnmapProcessRootGenerationLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE KmdProcess, ULONG Pasid,
    _Inout_ PAGXW_USER_UAT_STATE State);

/* AppleAgxWddmDirectBinding.c -- direct VidMm PFN cache provenance. */
VOID AgxwDirectBindingRelease(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwDirectBindingApplyPageTableUpdateLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE ProcessHandle,
    _In_opt_ HANDLE AllocationHandle, uint64_t FirstGpuVa,
    _In_reads_(PageCount) const uint64_t *EncodedPtes,
    uint32_t PageCount);
NTSTATUS AgxwDirectBindingApplyKmdMapLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE ProcessHandle,
    uint64_t DeviceAddress,
    _In_reads_(PageCount) const uint64_t *PhysicalPages,
    SIZE_T PageCount, enum agxw_direct_cache_class CacheClass,
    uintptr_t OwnerCookie, uint64_t OwnerGeneration);
VOID AgxwDirectBindingRemoveRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE ProcessHandle,
    uint64_t DeviceAddress, SIZE_T PageCount);
VOID AgxwDirectBindingRemoveProcessLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE ProcessHandle);
VOID AgxwDirectBindingRemoveAllocationLocked(
    _Inout_ PAGXW_ADAPTER Adapter, uintptr_t AllocationCookie,
    uint64_t AllocationGeneration);
NTSTATUS AgxwDirectBindingClassifyLocked(
    _Inout_ PAGXW_ADAPTER Adapter, uint32_t VmId,
    uint64_t GpuVa, uint64_t PhysicalAddress,
    _Out_ enum agxw_direct_cache_class *CacheClass);
NTSTATUS AgxwDirectBindingResolveAllocationLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE ProcessHandle,
    _In_ HANDLE AllocationHandle, uint64_t GpuVa,
    _Out_ uint64_t *PhysicalAddress,
    _Out_ enum agxw_direct_cache_class *CacheClass);
uint64_t AgxwDirectBindingMutationGenerationLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE ProcessHandle);
uint64_t AgxwDirectBindingPfnConflictGenerationLocked(
    _Inout_ PAGXW_ADAPTER Adapter);

/* AppleAgxWddmSubmit.c -- WDDM 2 GPU-VA command fetch/preflight. */
NTSTATUS AgxwSubmitCommandVirtual(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand);
BOOLEAN AgxwSubmitDrainGateAcquire(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwSubmitDrainGateRelease(_Inout_ PAGXW_ADAPTER Adapter);
ULONG AgxwSubmitPreemptAdmissionClose(_Inout_ PAGXW_ADAPTER Adapter);
/* Always returns one stable-state reference on a valid call. TRUE permits
 * publication; FALSE requires the caller to stage post-boundary work. Both
 * outcomes must be paired with AgxwSubmitPreemptAdmissionRelease. */
BOOLEAN AgxwSubmitPreemptAdmissionAcquire(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Out_ ULONG *Epoch);
VOID AgxwSubmitPreemptAdmissionRelease(_Inout_ PAGXW_ADAPTER Adapter);
ULONG AgxwSubmitPreemptAdmissionReferenceCount(
    _Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwSubmitPreemptAdmissionIsClosed(
    _Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwSubmitPreemptBoundaryDetach(
    _Inout_ PAGXW_ADAPTER Adapter,
    ULONG BoundaryEpoch);
BOOLEAN AgxwSubmitDeferredResetDiscard(
    _Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwSubmitPreemptAdmissionReopen(
    _Inout_ PAGXW_ADAPTER Adapter,
    ULONG BoundaryEpoch);
ULONG AgxwSubmitPreemptHeldPump(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwSubmitFenceDependencyInitialize(_Inout_ PAGXW_ADAPTER Adapter);
ULONG AgxwSubmitFenceDependencyPump(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwSubmitFenceDependencyAbort(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwSubmitFenceDependencyContextIdle(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_CONTEXT Context);

/* AppleAgxWddmCompletion.c -- scheduler notification and the legacy paging
 * submission acknowledgement required by CPU-virtual BuildPagingBuffer. */
NTSTATUS AgxwPatch(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_PATCH *pPatch);
NTSTATUS AgxwSubmitCommand(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SUBMITCOMMAND *pSubmitCommand);
NTSTATUS AgxwPreemptCommand(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_PREEMPTCOMMAND *pPreemptCommand);
NTSTATUS AgxwQueryCurrentFence(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_QUERYCURRENTFENCE *pCurrentFence);
NTSTATUS AgxwCompletionNotifyScheduler(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_completion_notification *Notification);
/* As above; *Subsumed is TRUE when the terminal was not newer than
 * LastCompletedFence at the synchronized boundary and nothing was sent. */
NTSTATUS AgxwCompletionNotifySchedulerEx(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_completion_notification *Notification,
    _Out_opt_ PBOOLEAN Subsumed);
NTSTATUS AgxwSynchronizeDxgkInterrupt(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PKSYNCHRONIZE_ROUTINE SynchronizeRoutine,
    _In_opt_ PVOID Context,
    _In_ ULONG MessageNumber,
    _Out_ PBOOLEAN ReturnValue);
BOOLEAN AgxwCompletionQueueDpc(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionQueueServiceDpc(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionRetryDpc(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwCompletionWakePreemptDpcAck(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwCompletionInitializeDeferred(_Inout_ PAGXW_ADAPTER Adapter);
/* PnP stop cancels both timer producers without globally flushing unrelated
 * DPCs while dxgkrnl owns its synchronization boundary. */
BOOLEAN AgxwCompletionQuiesceDeferred(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionCloseDeferredForPnpSleep(
    _Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionCancelDeferred(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionResumeDeferred(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionKickFenceDependencies(
    _Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionKickSchedulerWorker(
    _Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwCompletionNotePagingActivity(_Inout_ PAGXW_ADAPTER Adapter);
LONG AgxwCompletionPublicationRelease(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionRetryLegacyNotification(
    _Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionRetryPreemptNotification(
    _Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionEnqueueImmediateFence(
    _Inout_ PAGXW_ADAPTER Adapter,
    UINT SubmissionFenceId,
    BOOLEAN Fault);
/* Scheduler-only terminal for CPU-completed VidMm paging. Unlike hardware
 * outcomes, this remains legal across ResetFromTimeout mailbox quiescence. */
BOOLEAN AgxwCompletionEnqueuePagingFence(
    _Inout_ PAGXW_ADAPTER Adapter,
    UINT SubmissionFenceId,
    BOOLEAN Fault);

/* Video Decode (Node 1) & Video Encode (Node 2) WDDM engine node helpers
 * (implemented in AppleAgxWddmCompletion.c). */
VOID AgxwVideoNodesInitialize(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwVideoNodesStart(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwVideoNodesStop(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwVideoNodeSubmitVirtual(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ CONST DXGKARG_SUBMITCOMMANDVIRTUAL *Submit);
NTSTATUS AgxwVideoNodeSubmitLegacy(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ CONST DXGKARG_SUBMITCOMMAND *Submit);
NTSTATUS AgxwVideoNodePreempt(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ CONST DXGKARG_PREEMPTCOMMAND *Preempt);
UINT AgxwVideoNodeQueryCurrentFence(
    _Inout_ PAGXW_ADAPTER Adapter,
    UINT NodeOrdinal);
VOID AgxwVideoNodeCompleteByTag(
    _Inout_ PAGXW_ADAPTER Adapter,
    UINT NodeOrdinal,
    UINT64 Tag);
VOID AgxwVideoNodeCompleteForContext(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PVOID OwnerContext,
    UINT NodeOrdinal);
/* 178-fence (FAILURE-MODES-178-fence.md). At the entry of both submit DDIs:
 * records the fence as the newest that entered and returns the value before
 * it (the fence's predecessor, with AGXW_SUBMIT_FENCE_VALID). */
LONG64 AgxwCompletionNoteSubmitFence(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ UINT SubmissionFenceId);
/* Boot 2, F1 (FAILURE-MODES-boot2-fence.md R1-R8). Right after
 * AgxwCompletionNoteSubmitFence: TRUE when the fence entered older than the
 * newest that entered before it (Newest, its return) and is not a flagged
 * resubmission. Counted and journalled; the virtual DDI then refuses it. */
BOOLEAN AgxwCompletionSubmitOutOfOrder(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ UINT SubmissionFenceId,
    _In_ LONG64 Newest,
    _In_ BOOLEAN Resubmission);
/* DxgkDdiSubmitCommandVirtual answered STATUS_INVALID_PARAMETER: the fence
 * counts as completed once LastCompletedFence reaches Predecessor (the
 * AgxwCompletionNoteSubmitFence value). Never reported as DMA_COMPLETED.
 * PASSIVE, no lock held; never calls into dxgkrnl. */
VOID AgxwCompletionRefuseFence(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ UINT SubmissionFenceId,
    _In_ LONG64 Predecessor);
/* PASSIVE: moves LastCompletedFence to every due refused fence inside the
 * synchronized boundary. TRUE when due work is left (the boundary was busy;
 * the deferred timer is re-armed). */
BOOLEAN AgxwCompletionDrainRefusedFences(_Inout_ PAGXW_ADAPTER Adapter);
/* PASSIVE_LEVEL, DeviceLock held. Legal only after either verified ASC STOP or
 * a fresh fw_status.halted observation, plus mailbox quiescence. TDR/dxgkrnl
 * owns and discards the old scheduler fence state.  A PnP stop passes FALSE
 * because no scheduler terminal from the stopped adapter may cross into the
 * next StartDevice epoch; TDR passes TRUE for CPU-completed cleanup paging. */
NTSTATUS AgxwCompletionAbandonAfterDmaStopLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    BOOLEAN RetainPagingTerminals);
NTSTATUS AgxwCompletionDiscardEventTailAfterFirmwareHaltLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwCompletionDrainApplicationRing(
    _Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwCompletionOwnerRegisterLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_queue_reservation *Reservation,
    UINT SubmissionFenceId,
    _Out_ UINT *OwnerSlot);
NTSTATUS AgxwCompletionOwnerArmLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    UINT OwnerSlot,
    _In_ const struct ntasi_agx_queue_reservation *Reservation);
NTSTATUS AgxwCompletionOwnerUnarmLocked(
    _Inout_ PAGXW_ADAPTER Adapter, UINT OwnerSlot, uint64_t Token);
NTSTATUS AgxwCompletionOwnerAbortLocked(
    _Inout_ PAGXW_ADAPTER Adapter, UINT OwnerSlot, uint64_t Token);
NTSTATUS AgxwCompletionOwnerPublishLocked(
    _Inout_ PAGXW_ADAPTER Adapter, UINT OwnerSlot, uint64_t Token);
NTSTATUS AgxwCompletionOwnerLiveLocked(
    _In_ PAGXW_ADAPTER Adapter,
    UINT OwnerSlot,
    _In_ const struct ntasi_agx_queue_reservation *Reservation,
    _Out_ struct ntasi_agx_publication_owner_live *Owner);

/* AppleAgxWddmUat.c -- NT physical-root/TTBAT/TLBI platform for UserUat. */
VOID AgxwInitializeUserUat(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwInitializeContext0(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwUatInvalidateGlobalMappings(VOID);
NTSTATUS AgxwInitializeUserUatDevice(_Inout_ PAGXW_DEVICE Device);
NTSTATUS AgxwConfigureUserUatVmLocked(_Inout_ PAGXW_ADAPTER Adapter,
                                      uint32_t VmId);
BOOLEAN AgxwResolveUserUatCpuSpanLocked(
    _In_ PAGXW_ADAPTER Adapter, uint32_t VmId,
    uint64_t PhysicalAddress, SIZE_T Length,
    _Out_ uint64_t *CpuCookie);
NTSTATUS AgxwEnsureUserUatConfiguredLocked(
    _Inout_ PAGXW_DEVICE Device);
BOOLEAN AgxwUserUatDeviceCanDestroyLocked(_In_ PAGXW_DEVICE Device);
NTSTATUS AgxwDestroyUserUatDeviceLocked(_Inout_ PAGXW_DEVICE Device);
BOOLEAN AgxwUserUatStateIsConfiguredLocked(
    _In_ PAGXW_USER_UAT_STATE State);
BOOLEAN AgxwUserUatStateMatchesProcessLocked(
    _In_ PAGXW_USER_UAT_STATE State, _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE KmdProcess, ULONG Pasid);
NTSTATUS AgxwUserUatSubmitEpochLocked(
    _In_ PAGXW_DEVICE Device,
    _Out_ uintptr_t *VmIdentity,
    _Out_ uint64_t *MappingGeneration);
BOOLEAN AgxwUserUatSubmitEpochCurrentLocked(
    _In_ PAGXW_DEVICE Device,
    _In_ uintptr_t VmIdentity,
    _In_ uint64_t MappingGeneration);
NTSTATUS AgxwUserUatWcCertificatePrepareLocked(
    _Inout_ PAGXW_DEVICE Device,
    _Out_ enum agxw_wc_binding_certificate_match *MatchReason);
NTSTATUS AgxwUserUatWcCertificateReplayRangeLocked(
    _Inout_ PAGXW_DEVICE Device,
    _In_ const struct agxw_submit_read_range *Range,
    _Inout_ PAGXW_DIRECT_FLUSH_RUN FlushRun,
    _Out_ uint64_t *PageCount);
NTSTATUS AgxwUserUatWcCertificatePublishPageLocked(
    _Inout_ PAGXW_DEVICE Device, _In_ uint64_t GpuVa,
    _In_ uint64_t PhysicalAddress, _Out_ BOOLEAN *Inserted);
/* Read-set RANGE certificate: O(1) replay of a previously censused
 * all-WC-direct clean range. DeviceLock is held; PASSIVE_LEVEL only. Replay
 * accounts the range's pages into the flush run's WC publication census
 * without touching any leaf, shadow, or direct-binding slot; a hit therefore
 * still ends in the run's single local WC publication barrier. Every
 * non-STATUS_NOT_FOUND failure invalidates and fails closed to the exact
 * per-page walk. TtbatPhysical is part of the proof because it is part of the
 * hardware walk that produced the census. */
NTSTATUS AgxwUserUatReadRangeCertificatePrepareLocked(
    _Inout_ PAGXW_DEVICE Device,
    _In_ uint64_t TtbatPhysical,
    _Out_ enum agxw_read_range_certificate_match *MatchReason);
NTSTATUS AgxwUserUatReadRangeCertificateReplayRangeLocked(
    _Inout_ PAGXW_DEVICE Device,
    _In_ const struct agxw_submit_read_range *Range,
    _Inout_ PAGXW_DIRECT_FLUSH_RUN FlushRun,
    _Out_ uint64_t *PageCount);
NTSTATUS AgxwUserUatReadRangeCertificateReplayPrefixLocked(
    _Inout_ PAGXW_DEVICE Device,
    uint64_t GpuVa,
    uint64_t MaxLength,
    _Inout_ PAGXW_DIRECT_FLUSH_RUN FlushRun,
    _Out_ uint64_t *CoveredLength,
    _Out_ uint64_t *PageCount);
NTSTATUS AgxwUserUatReadRangeCertificateProveDirectRangeLocked(
    _Inout_ PAGXW_DEVICE Device,
    _In_ const struct agxw_submit_read_range *Range,
    _Out_ uint64_t *PageCount);
NTSTATUS AgxwUserUatReadRangeCertificatePublishRangeLocked(
    _Inout_ PAGXW_DEVICE Device,
    _In_ const struct agxw_submit_read_range *Range,
    _In_ uint64_t PageCount, _Out_ BOOLEAN *Inserted);
uint32_t AgxwUserUatReadRangeCertificateOccupancyLocked(
    _In_ PAGXW_DEVICE Device);
/* PASSIVE_LEVEL; caller holds Adapter->DeviceLock. Caller retains physical
 * page ownership. Only missing intermediate tables are KMD-owned, and any
 * failed map rolls back all PTEs/tables before an exact-ASID TLBI. */
NTSTATUS AgxwUserUatStateMapPagesLocked(
    _Inout_ PAGXW_USER_UAT_STATE State, uint64_t DeviceAddress,
    _In_reads_(PageCount) const uint64_t *PhysicalPages,
    SIZE_T PageCount,
    _In_ const struct ntasi_agx_uat_prot *Protection);
NTSTATUS AgxwUserUatStateReconcilePagesLocked(
    _Inout_ PAGXW_USER_UAT_STATE State, uint64_t DeviceAddress,
    _In_reads_(PageCount) const uint64_t *PhysicalPages,
    SIZE_T PageCount,
    _In_ const struct ntasi_agx_uat_prot *Protection);
BOOLEAN AgxwUserUatStateNeedsQueueReconcileLocked(
    _In_ PAGXW_USER_UAT_STATE State);
VOID AgxwUserUatStateMarkQueueReconciledLocked(
    _Inout_ PAGXW_USER_UAT_STATE State);
VOID AgxwNoteUserUatProcessPageTableMutationLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE KmdProcess,
    _In_ uint64_t MutationVa, _In_ uint64_t MutationLength);
NTSTATUS AgxwUserUatReadRetentionLookupLocked(
    _Inout_ PAGXW_DEVICE Device,
    _In_reads_(RangeCount) const struct agxw_submit_read_range *Ranges,
    _In_ uint32_t RangeCount,
    _Out_ uintptr_t *VmIdentity,
    _Out_ uint64_t *MappingGeneration,
    _Outptr_result_maybenull_ PAGXW_READ_RETENTION_SNAPSHOT *Snapshot);
NTSTATUS AgxwUserUatReadRetentionPublishLocked(
    _Inout_ PAGXW_DEVICE Device,
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    _In_reads_(RangeCount) const struct agxw_submit_read_range *Ranges,
    _In_ uint32_t RangeCount);
BOOLEAN AgxwUserUatReadRetentionSnapshotCurrentLocked(
    _In_ PAGXW_DEVICE Device,
    _In_ const AGXW_READ_RETENTION_SNAPSHOT *Snapshot);
VOID AgxwInvalidateUserUatReadRetentionAllocationLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_ALLOCATION Allocation);
NTSTATUS AgxwUserUatStateUnmapPagesLocked(
    _Inout_ PAGXW_USER_UAT_STATE State, uint64_t DeviceAddress,
    SIZE_T PageCount);
NTSTATUS AgxwUserUatMapPagesLocked(
    _Inout_ PAGXW_DEVICE Device, uint64_t DeviceAddress,
    _In_reads_(PageCount) const uint64_t *PhysicalPages,
    SIZE_T PageCount,
    _In_ const struct ntasi_agx_uat_prot *Protection);
NTSTATUS AgxwUserUatUnmapPagesLocked(
    _Inout_ PAGXW_DEVICE Device, uint64_t DeviceAddress,
    SIZE_T PageCount);
int32_t AgxwAcquireKernelUat(_In_ void *Context);
int32_t AgxwReleaseKernelUat(_In_ void *Context);
NTSTATUS AgxwKernelUatMapPages(
    _Inout_ PAGXW_ADAPTER Adapter, uint64_t DeviceAddress,
    _In_reads_(PageCount) const uint64_t *PhysicalPages,
    SIZE_T PageCount, AGXW_KERNEL_PROTECTION Protection);
NTSTATUS AgxwKernelUatUnmapPages(
    _Inout_ PAGXW_ADAPTER Adapter, uint64_t DeviceAddress,
    SIZE_T PageCount);

/* AppleAgxWddmRtkit.c -- NT pages + context-0 map platform and the RTKit
 * HardwareOps lifetime. */
int32_t AgxwAcquireRtkitTransport(_In_ void *Context);
int32_t AgxwReleaseRtkitTransport(_In_ void *Context);
NTSTATUS AgxwPrepareRtkitRetainedRestart(
    _Inout_ PAGXW_ADAPTER Adapter);
int32_t AgxwAcquireFirmwareHandoff(_In_ void *Context);
int32_t AgxwReleaseFirmwareHandoff(_In_ void *Context);
int32_t AgxwEnablePowerAuto(_In_ void *Context);
int32_t AgxwCommitPower(_In_ void *Context);
VOID AgxwInitializeFirmwareHandoff(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwFirmwareRebuildRetainedGraph(
    _Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwRestartFirmwareRetained(
    _Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwMailboxRingPop(_Inout_ PAGXW_ADAPTER Adapter,
                           _Out_ struct ntasi_asc_message *Message);
VOID AgxwMailboxQueueWorker(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwMailboxClose(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwMailboxOpen(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwMailboxCompletionProgress(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwMailboxDrainAfterCompletionQuiesce(
    _Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwMailboxAbortDrainAndClose(
    _Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionArmMailboxRetry(_Inout_ PAGXW_ADAPTER Adapter);
/* Read the I2A FIFO purely to deassert vector 46 when the ASC CPU is stopped.
 * Keeps the power and mapping checks; drops only the firmware-liveness one. */
BOOLEAN AgxwMailboxReceiveForSilence(_Inout_ PAGXW_ADAPTER Adapter,
                                     _Out_ struct ntasi_asc_message *Message);

BOOLEAN AgxwMailboxReceiveRaw(_Inout_ PAGXW_ADAPTER Adapter,
                              _Out_ struct ntasi_asc_message *Message);
BOOLEAN AgxwAscMailboxA2iEmpty(_In_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwPmgrGfxIsClockedActive(_In_ PAGXW_ADAPTER Adapter);
VOID AgxwAscBootTraceCaptureTerminal(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwConfigureUserUatKernelRoot(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint64_t KernelTtbr1Physical);
NTSTATUS AgxwUnconfigureUserUatKernelRoot(_Inout_ PAGXW_ADAPTER Adapter);
/* PASSIVE_LEVEL + DeviceLock after verified ASC STOP, with the committed
 * active+auto PMGR transaction retained, and before ASC release. */
NTSTATUS AgxwReplayRetainedUatEpochLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
/* PASSIVE_LEVEL, no DeviceLock. Accepts only firmware-produced magic from the
 * fresh epoch established by AgxwReplayRetainedUatEpochLocked. */
NTSTATUS AgxwWaitForFreshUatFirmwareMagic(
    _Inout_ PAGXW_ADAPTER Adapter);

/* AppleAgxWddmHardware.c -- the translated-resource/carveout/aperture/
 * interrupt/PMGR/ASC/context-0/RTKit/firmware implementation of FULL-mode
 * HardwareOps. Default disabled/caps-probe modes remain hardware-inert; FULL
 * is an explicit, hardware-gated opt-in. */
VOID AgxwInitializeHardwareBackend(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwRestartAscCpuRetained(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwStopRestartedAscCpu(_Inout_ PAGXW_ADAPTER Adapter);

/* Adapter capability reporting: DXGK_DRIVERCAPS, DXGK_GPUMMUCAPS,
 * DXGK_PAGE_TABLE_LEVEL_DESC, DXGK_QUERYSEGMENTOUT4 and the identity blob. */
NTSTATUS AgxwQueryAdapterInfo(_In_ PAGXW_ADAPTER Adapter,
                              _In_ CONST DXGKARG_QUERYADAPTERINFO *Query);

/* Diagnostic profile selection precedes all hardware lifecycle actions. */
NTSTATUS AgxwSelectHardwareProfile(PAGXW_ADAPTER Adapter);
/* Replace the default G14 profile with the one the measured SGX identity
 * names (G13 -> T6000, G14X -> G14). Diagnostic J813/J516C selections are
 * left alone. Called after AgxwMeasureGpuParams and before firmware boot. */
NTSTATUS AgxwAdoptMeasuredGpuProfile(PAGXW_ADAPTER Adapter,
                                     uint32_t GpuGeneration);
const struct agxw_hardware_profile *AgxwHardwareProfile(PAGXW_ADAPTER Adapter);
VOID AgxwProfileMmuCaps(PAGXW_ADAPTER Adapter, DXGK_GPUMMUCAPS *Caps);
NTSTATUS AgxwProfileLevelDesc(PAGXW_ADAPTER Adapter, UINT Level,
                              DXGK_PAGE_TABLE_LEVEL_DESC *Desc);
NTSTATUS AgxwQueryGpuVersion(PAGXW_ADAPTER Adapter, const DXGKARG_QUERYADAPTERINFO *Query);

/* Closed J813 unified owner admission; no FULL publication. */
NTSTATUS AgxwUnifiedPreflight(PAGXW_ADAPTER Adapter,
    const DXGKRNL_INTERFACE *Dxgk, PBOOLEAN Handled);

#endif /* APPLE_AGX_WDDM_H */
