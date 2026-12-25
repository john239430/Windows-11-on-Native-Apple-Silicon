/* SPDX-License-Identifier: MIT */
#ifndef AGXW_MEMORY_H
#define AGXW_MEMORY_H

/*
 * Pure allocation planning for DxgkDdiCreateAllocation.
 *
 * This is the policy boundary between the contract blobs emitted by both
 * Honeykrisp and the D3D UMD and the WDDM allocation fields filled by the
 * miniport.  It deliberately has no WDK dependency: malformed private data,
 * resource/allocation lifetime mismatches, 64 KiB WDDM rounding, and cache/CPU-map
 * policy are exercised under ASan/UBSan before any request reaches VidMm.
 */

#include <stdint.h>

#include "agxw_contract.h"

#if defined(__cplusplus)
extern "C" {
#endif

enum agxw_memory_result {
    AGXW_MEMORY_OK = 0,
    AGXW_MEMORY_INVALID = -1,
    AGXW_MEMORY_UNSUPPORTED = -2
};

/* WDDM segment masks use bit (segment_id - 1). */
#define AGXW_APERTURE_SEGMENT_SET (1u << (AGXW_SEGMENT_APERTURE - 1u))
#define AGXW_LOCAL_SEGMENT_SET (1u << (AGXW_SEGMENT_LOCAL - 1u))

struct agxw_allocation_plan {
    uint64_t requested_size;
    uint64_t allocation_size;
    uint32_t flags;
    uint32_t align_log2;
    uint32_t preferred_segment;
    uint32_t supported_segment_set;
    uint8_t cpu_visible;
    /* CPU mapping class of the VidMm allocation. */
    uint8_t cached;
    /* CPU mapping class of driver-owned representational backing. */
    uint8_t shadow_cached;
    uint8_t disable_large_page_mapping;
    uint8_t vm_private;
    uint8_t shareable;
    uint8_t primary;
    /* AGXW_ALLOC_DIRECT_SCANOUT: this primary's allocation-owned native pages
     * are the sole GPU/render/display storage domain. */
    uint8_t direct_scanout;
    /* AGXW_ALLOC_SCANOUT_DONOR: latch this allocation as the calling
     * process's pending scanout-content donor. */
    uint8_t scanout_donor;
    /* AGXW_ALLOC_ADOPT_EXISTING: this primary must consume the calling
     * process's donor latch or fail creation entirely. */
    uint8_t adopt_content;
    /* Ordinary VM-private BOs admit fallback metadata at create time but do
     * not consume a physical native-page shadow until a fragmented mapping
     * actually needs one.  Shared, display, direct-scanout and standard WDDM
     * allocations keep eager backing because other devices or DDIs may need a
     * stable physical identity before the first GPU page-table update. G17
     * shared non-primary overrides this only with require_direct_aperture: its
     * authoritative storage remains the actual VidMm pages, never a shadow. */
    uint8_t sparse_shadow;
    /* Private, non-shared BOs prefer native local backing. Aperture residency
     * and sparse shadows remain available for eviction and fail-closed repair. */
    uint8_t native_local;
    /* G17 shared non-primary aperture storage must remain the actual VidMm
     * pages. Until G17 has a complete shadow write/retirement contract, an
     * unrepresentable leaf must fail during pure paging preflight. */
    uint8_t require_direct_aperture;
    /* AGXW_ALLOC_EXPLICIT_CPU_SYNC: UMD declares active CPU-written ranges in
     * v6 read_ranges (or sets AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS on
     * overflow), so per-submit CpuAuthShadow sweeps skip this allocation by
     * default. */
    uint8_t explicit_cpu_sync;
};

/* Resolve an allocation wholly contained in one backing block to the exact
 * native pages that cover it. Both DVAs and the block size must be native-page
 * aligned, so the returned span cannot include a preceding allocation. */
int agxw_native_page_span(
    uint64_t block_dva,
    uint64_t block_size,
    uint64_t allocation_dva,
    uint64_t allocation_size,
    uint64_t page_size,
    uint64_t *first_page,
    uint64_t *page_count);

/* Resolve an arbitrarily aligned suballocation to every native page it
 * intersects. The containing block remains native-page aligned; the returned
 * span deliberately includes shared leading and trailing pages. */
int agxw_native_page_cover(
    uint64_t block_dva,
    uint64_t block_size,
    uint64_t allocation_dva,
    uint64_t allocation_size,
    uint64_t page_size,
    uint64_t *first_page,
    uint64_t *page_count);

enum agxw_shadow_backing_ownership {
    AGXW_SHADOW_BACKING_INACTIVE = 0,
    AGXW_SHADOW_BACKING_PREPARED = 1,
    AGXW_SHADOW_BACKING_LIVE = 2
};

enum agxw_shadow_backing_event {
    AGXW_SHADOW_BACKING_PREPARE = 1,
    AGXW_SHADOW_BACKING_COMMIT = 2,
    AGXW_SHADOW_BACKING_ABORT = 3,
    AGXW_SHADOW_BACKING_RELEASE = 4
};

/* Apply one physical-shadow ownership transition.  The KMD calls this at the
 * same points where it leases, publishes, aborts or releases one native page.
 * Invalid transitions leave the input state unchanged. */
int agxw_shadow_backing_transition(
    uint8_t *state, enum agxw_shadow_backing_event event);

/* Advance the submit-scoped source->shadow publication epoch. Epoch zero is
 * reserved for callers outside a final submit sync, so wrapping UINT64_MAX
 * returns one and tells the KMD to clear every live page's old stamp first. */
uint64_t agxw_shadow_copy_epoch_advance(
    uint64_t current_epoch, uint8_t *reset_page_epochs);

/* A zero active epoch deliberately never suppresses a copy: display refresh,
 * paging, and legacy standalone callers retain their pre-epoch semantics. */
int agxw_shadow_copy_epoch_is_duplicate(
    uint64_t active_epoch, uint64_t page_epoch);

/*
 * Validate one complete CreateAllocation request and produce the WDDM-neutral
 * output policy for its single allocation.
 *
 * `resource_requested` is DXGK_CREATEALLOCATIONFLAGS.Resource. Contract v2
 * supports one allocation per resource. A Vulkan BO has no resource-level
 * object (`resource_requested == 0`, `resource_blob_size == 0`); a shared
 * allocation must have one because dxgkrnl shares resource handles.
 *
 * On every failure, `out_plan` is zeroed. Returns enum agxw_memory_result.
 */
int agxw_create_allocation_plan(
    const struct agxw_resource_private *resource,
    uint32_t resource_blob_size,
    uint32_t resource_requested,
    uint32_t allocation_count,
    const struct agxw_alloc_private *allocation,
    uint32_t allocation_blob_size,
    struct agxw_allocation_plan *out_plan);

/*
 * J813 G17 render-only adapter: one aperture segment, no AGBP local segment
 * and no eager backing. Refuses (AGXW_MEMORY_UNSUPPORTED, plan untouched)
 * shareable, primary, direct-scanout, donor and adopt shapes; otherwise forces
 * APERTURE-only placement and sparse (lazily leased) fallback records.
 */
int agxw_allocation_plan_restrict_aperture(struct agxw_allocation_plan *plan);

/*
 * Option A (SHARED-SURFACES.md): J813 G17 adapter with the 1 GiB firmware-
 * reserved contiguous local GPU pool (Segment 2). Places non-primary UMD
 * GPU-visible allocations (Triton shared surfaces, swapchains, and private BOs
 * including WRITEBACK requests) preferring Local Segment 2 with LOCAL|APERTURE
 * support and WC-only CPU mappings (S8/S11: zero WB/WC alias, zero shadow
 * leases, matching G14's proven dual-segment contract); refuses primaries,
 * direct-scanout, donor and adopt shapes so scanout stays on the primary pool
 * unchanged (S9). Kernel standard CDD surfaces stay on Aperture Segment 1.
 */
int agxw_allocation_plan_g17_local(struct agxw_allocation_plan *plan);

/*
 * A standard primary's CPU readiness (FAILURE-MODES-user-present-path-2.md Q3,
 * Q7): the facts AgxwStandardCpuReadyLocked (km/AppleAgxWddmMemory.c) reads,
 * and whether the CPU may touch the primary's CPU backing now. `snapshot` is
 * nonzero for the snapshot refill (it only reads the backing), zero for the
 * CDD writers. Nonzero = busy.
 */
struct agxw_standard_ready_facts {
    uint8_t standard;         /* a standard primary or a standard shadow */
    uint8_t cpu_write_active; /* PrimaryCpuWriteActive */
    uint8_t cpu_write_failed; /* PrimaryCpuWriteFailed */
    uint8_t destroy_pending;
    uint8_t gpu_active;       /* StandardGpuActive (a published set names it) */
    uint8_t gpu_idle;         /* every G17 VM idle (AgxwG17RenderCpuAccessReadyLocked) */
    int32_t submission_refs;  /* SubmissionReferenceCount */
    int32_t read_mapping_refs; /* ReadMappingReferenceCount */
    int32_t write_refs;       /* PrimaryWriteReferenceCount: written pages of live sets */
    int32_t quarantined_refs; /* QuarantinedWriteRefs: written pages of quarantined sets */
};
int agxw_standard_cpu_busy(const struct agxw_standard_ready_facts *facts, int snapshot);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_MEMORY_H */
