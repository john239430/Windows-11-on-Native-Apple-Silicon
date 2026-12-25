/* SPDX-License-Identifier: MIT */
#ifndef AGXW_CONTRACT_H
#define AGXW_CONTRACT_H

/*
 * AppleAgxWddm kernel<->userspace contract ABI.
 *
 * This header is the machine-readable form of drivers/AppleAgxWddm/CONTRACT.md.
 * Read that document first; this file only pins the bytes.
 *
 * SCOPE: every structure that crosses the D3DKMT boundary between the
 * Honeykrisp/D3D user-mode side and the AppleAgxWddm miniport, i.e. the
 * contents of
 *
 *   - D3DKMTQueryAdapterInfo(KMTQAITYPE_UMDRIVERPRIVATE)  -> AGXW_ADAPTER_IDENTITY
 *   - D3DDDI_ALLOCATIONINFO2::pPrivateDriverData          -> AGXW_ALLOC_PRIVATE
 *   - D3DKMT_CREATECONTEXTVIRTUAL::pPrivateDriverData     -> AGXW_CONTEXT_PRIVATE
 *   - D3DKMT_SUBMITCOMMAND::Commands (buffer head)        -> AGXW_DMA_HEADER
 *   - D3DKMT_SUBMITCOMMAND::pPrivateDriverData            -> AGXW_SUBMIT_PRIVATE
 *   - D3DKMT_ESCAPE::pPrivateDriverData                   -> AGXW_ESCAPE_HEADER
 *   - D3DDDI_*GPUVIRTUALADDRESS::DriverProtection         -> enum agxw_va_protection
 *
 * NOT IN SCOPE: anything already defined by the Microsoft D3DKMT headers, and
 * the AGX firmware ABI. The flat command stream carried after AGXW_DMA_HEADER
 * is `struct ntasi_kmd_uapi_cmd_header` + payload, unchanged, from
 * drivers/AppleAgxGpu/cores/kmd-uapi-core/kmd_uapi.h -- this header
 * deliberately does not restate it, so there is exactly one definition.
 *
 * DEPENDENCIES: <stddef.h> and <stdint.h> only. No WDK, no windows.h, no
 * D3DKMT headers. It compiles in kernel mode, in the UMD, in Mesa, and on a
 * host test runner, which is the point.
 *
 * PROVENANCE of the values mirrored from the AGX/DRM side (all MEASURED in
 * kmd_uapi.h, itself a byte-exact mirror of Mesa's asahi_drm.h @ 47c7d2f27d3):
 *   agxw_alloc_flags bits 0-1  <- enum ntasi_kmd_uapi_gem_flags,     kmd_uapi.h:258-261
 *   agxw_va_protection bit 0   <- NTASI_KMD_UAPI_BIND_SINGLE_PAGE,   kmd_uapi.h:294
 *   AGXW_CONTEXT_PRIVATE       <- struct ntasi_kmd_uapi_queue_create, kmd_uapi.h:381-387
 *   AGXW_SYNC                  <- struct ntasi_kmd_uapi_sync,        kmd_uapi.h:412-416
 *   AGXW_PARAMS_GLOBAL_SIZE    <- sizeof(params_global) == 592,      kmd_uapi.h:215
 *   AGXW_GET_TIME_SIZE         <- sizeof(get_time) == 16,            kmd_uapi.h:585
 *   VA layout constants        <- agxkmd_validate.h:48-50, uat.c:667-703
 *
 * EXTENSIBILITY LAW (same as asahi_drm.h:24-27): structures grow only at the
 * tail; every struct carries struct_size; a short struct reads as zero in the
 * missing tail and a long struct has its unknown tail ignored. Enum values are
 * append-only. Any change to an existing field's MEANING bumps
 * AGXW_CONTRACT_VERSION.
 *
 * All structures are plain C structs with hand-inserted explicit padding, so a
 * conforming compiler reproduces the layout without a packing pragma. Every
 * size and offset below is _Static_assert-ed, and asserted again at runtime in
 * tests/AgxwContractTests.c.
 */

/*
 * Compile-time bisect switch (build with /DAGXW_ENABLE_SCANOUT_ADOPTION=0 to
 * turn off).  When 0, every INSTRUCTION of the v51 scanout-donor adoption
 * feature -- the donor-latch helpers, the create/destroy/display-reference
 * branches, the contract validator clauses, the plan-bit mapping and the
 * adoption diagnostics -- compiles OUT of the KMD image for the
 * load-regression bisect.  Data stays: the v51 diagnostics/contract structs,
 * the AGXW_ALLOC_* flag values and the AGXW_ADAPTER tail fields are
 * unchanged in both configurations (they are heap/ABI data, contribute no
 * image bytes a loader could object to, and keeping them pins every
 * crash-forensics offset and the v51 UMD ABI across all bisect
 * combinations).  With the switch off, adopt/donor flags are accepted and
 * IGNORED: creates succeed unlinked, which is the pre-v51 behaviour.
 */
#ifndef AGXW_ENABLE_SCANOUT_ADOPTION
#define AGXW_ENABLE_SCANOUT_ADOPTION 1
#endif

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Contract version
 * ------------------------------------------------------------------------- */

/*
 * Version 3 (2026-08-20) assigns adapter_identity's former reserved tail to
 * submit_private_max_version.  Consumers can now fail adapter discovery when
 * the installed KMD cannot decode the submit-private record they require,
 * instead of discovering the mismatch on the first command submission.
 * The identity remains 48 bytes; changing the field's meaning requires this
 * contract-version bump.
 *
 * Version 2 (2026-08-05). Changed from 1 after task #11's D3DKMT port proved
 * version 1's GEM_BIND_OBJECT mapping unimplementable:
 *
 *   - AGXW_ALLOC_TIMESTAMP (alloc flag bit 3) is REMOVED and its bit is
 *     permanently retired. Timestamp binding is a MAPPING property, not an
 *     allocation property -- exactly the distinction CONTRACT.md SS3.3 draws for
 *     LOW_VA and EXEC, which version 1 then failed to apply to itself.
 *   - AGXW_VAPROT_TIMESTAMP (VA protection bit 3) replaces it. See
 *     CONTRACT.md SS3.5.
 *
 * This is a meaning change to an existing field, so it bumps the version rather
 * than appending. A version 1 consumer setting the old bit 3 now fails
 * validation loudly instead of silently getting different behaviour.
 */
#define AGXW_CONTRACT_VERSION 3u

/* -------------------------------------------------------------------------
 * Adapter identity -- D3DKMTQueryAdapterInfo(KMTQAITYPE_UMDRIVERPRIVATE).
 *
 * This is the ONLY supported way to recognise an AppleAgxWddm adapter.
 * VendorId/DeviceId are not reliable on this platform: the adapter is
 * ACPI-enumerated (ACPI\NTAS0023), there is no PCI config space, and whether
 * dxgkrnl calls DxgkDdiGetVendorAndDevice for a non-PCI adapter is unproven.
 * See CONTRACT.md SS2.3.
 * ------------------------------------------------------------------------- */

#define AGXW_ADAPTER_IDENTITY_MAGIC   0x57584741u /* 'AGXW', little-endian */
#define AGXW_ADAPTER_IDENTITY_VERSION 1u

/* High-bit KMD capability & UMD admission policy flags mirrored in
 * agxw_adapter_identity.features so UMD/Mesa can negotiate EL1 direct-WB cache
 * cleaning and sandboxed AppContainer/UWP/WinUI3 processes (which cannot open
 * HKLM service or display-class keys) read KMD policy over QueryAdapterInfo. */
#define AGXW_IDENTITY_FEAT_DIRECT_WB_CLEAN (UINT64_C(1) << 58)
#define AGXW_IDENTITY_FEAT_D3D11_TEST    (UINT64_C(1) << 59)
#define AGXW_IDENTITY_FEAT_D3D11_PRESENT (UINT64_C(1) << 60)
#define AGXW_IDENTITY_FEAT_D3D11_ALL     (UINT64_C(1) << 61)
#define AGXW_IDENTITY_FEAT_D3D11_UMD     (UINT64_C(1) << 62)
#define AGXW_IDENTITY_FEAT_GATE_POLICY   (UINT64_C(1) << 63)

struct agxw_adapter_identity {
    uint32_t magic;            /* AGXW_ADAPTER_IDENTITY_MAGIC */
    uint32_t version;          /* AGXW_ADAPTER_IDENTITY_VERSION */
    uint32_t struct_size;      /* sizeof(struct agxw_adapter_identity) */
    uint32_t chip_id;          /* BCD; 0x6020 for T6020 (M2 Pro) */
    uint32_t gpu_generation;   /* 14 for G14 */
    uint32_t gpu_variant;      /* character; 'S' (0x53) for G14S */
    uint32_t gpu_revision;     /* BCD; 0x10 == "B0", 0x20 == "C0" */
    uint32_t contract_version; /* AGXW_CONTRACT_VERSION */
    uint64_t features;         /* enum ntasi_kmd_uapi_feature bits, mirrored */
    uint32_t params_blob_size; /* AGXW_PARAMS_GLOBAL_SIZE (G14), or
                                * AGXW_PARAMS_GLOBAL_G17_SIZE for G13 and
                                * the G17 render adapter */
    uint32_t submit_private_max_version; /* Highest accepted submit version */
};

_Static_assert(offsetof(struct agxw_adapter_identity, magic) == 0, "identity.magic");
_Static_assert(offsetof(struct agxw_adapter_identity, version) == 4, "identity.version");
_Static_assert(offsetof(struct agxw_adapter_identity, struct_size) == 8, "identity.struct_size");
_Static_assert(offsetof(struct agxw_adapter_identity, chip_id) == 12, "identity.chip_id");
_Static_assert(offsetof(struct agxw_adapter_identity, gpu_generation) == 16, "identity.gpu_generation");
_Static_assert(offsetof(struct agxw_adapter_identity, gpu_variant) == 20, "identity.gpu_variant");
_Static_assert(offsetof(struct agxw_adapter_identity, gpu_revision) == 24, "identity.gpu_revision");
_Static_assert(offsetof(struct agxw_adapter_identity, contract_version) == 28, "identity.contract_version");
_Static_assert(offsetof(struct agxw_adapter_identity, features) == 32, "identity.features");
_Static_assert(offsetof(struct agxw_adapter_identity, params_blob_size) == 40, "identity.params_blob_size");
_Static_assert(offsetof(struct agxw_adapter_identity,
                        submit_private_max_version) == 44,
               "identity.submit_private_max_version");
_Static_assert(sizeof(struct agxw_adapter_identity) == 48, "sizeof adapter_identity");

/* Exact-size UMDRIVERPRIVATE query for the running unified J813 adapter.
 * This is separate from GPU features and does not extend adapter lifetime. */
#define AGXW_UNIFIED_RUNTIME_MAGIC UINT32_C(0x52554741) /* 'AGUR' */
#define AGXW_UNIFIED_RUNTIME_VERSION 1u
#define AGXW_UNIFIED_RUNTIME_BRIDGE_REQUIRED 0x00000001u
struct agxw_unified_runtime_capabilities {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    uint32_t flags; /* exactly AGXW_UNIFIED_RUNTIME_BRIDGE_REQUIRED in v1 */
    struct agxw_adapter_identity identity;
};
_Static_assert(offsetof(struct agxw_unified_runtime_capabilities, flags) == 12,
               "unified_runtime.flags");
_Static_assert(offsetof(struct agxw_unified_runtime_capabilities, identity) == 16,
               "unified_runtime.identity");
_Static_assert(sizeof(struct agxw_unified_runtime_capabilities) == 64,
               "sizeof unified_runtime");

/* Read-only bring-up diagnostics returned by UMDRIVERPRIVATE when the caller
 * supplies this exact larger output size.  The ordinary 48-byte adapter
 * identity remains unchanged.  This makes VidMm's deliberately normalized
 * public paging failure actionable without logging or registry I/O from the
 * paging callback. */
#define AGXW_PAGING_DIAGNOSTICS_MAGIC   0x44504741u /* 'AGPD' */
#define AGXW_PAGING_DIAGNOSTICS_VERSION 142u

/* v96: small crash-resilient event rings for the first desktop frames.  A
 * compositor can fill several full-screen buffers before its first flip is
 * retired, and a single last-value latch cannot distinguish normal rotation
 * from presenting an unrelated allocation.  Writers publish serial last;
 * readers ignore a slot whose serial does not match its logical event. */
#define AGXW_SCANOUT_EVENT_RING_COUNT 8u

/* v118: bounded display-lifecycle snapshots.  These counts deliberately
 * match the KMD's fixed completion/flip queues; they are diagnostics ABI
 * constants, not a promise that the implementation grows dynamically. */
#define AGXW_DISPLAY_DIAG_FLIP_SLOT_COUNT 8u
#define AGXW_VISIBILITY_EVENT_RING_COUNT 8u
#define AGXW_DISPLAY_DIRECT_V3_DIAGNOSTICS_BYTES 488u

/* v122 submit wall-time partition. Each phase owns disjoint wall-clock
 * intervals. A gated submit can enter BACKING_RETENTION twice, before and
 * after the DeviceLock drop, but its phase call count advances only once. */
enum agxw_submit_perf_phase {
    AGXW_SUBMIT_PERF_PHASE_SETUP = 0u,
    AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_WAIT = 1u,
    AGXW_SUBMIT_PERF_PHASE_PREFLIGHT_PLAN = 2u,
    AGXW_SUBMIT_PERF_PHASE_BACKING_RETENTION = 3u,
    AGXW_SUBMIT_PERF_PHASE_SHADOW_GATE_WAIT = 4u,
    AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_REACQUIRE_WAIT = 5u,
    AGXW_SUBMIT_PERF_PHASE_FINAL_SYNC = 6u,
    AGXW_SUBMIT_PERF_PHASE_MATERIALIZATION = 7u,
    AGXW_SUBMIT_PERF_PHASE_PUBLICATION = 8u,
    AGXW_SUBMIT_PERF_PHASE_CLEANUP = 9u,
    AGXW_SUBMIT_PERF_PHASE_COUNT = 10u,
};

/* v125 backing preparation and retention attribution.  The stages are
 * disjoint.  Provision covers ordinary global and VM backing growth; TPC owns
 * its complete queue-retained preparation path, including any TPC growth. */
enum agxw_submit_backing_perf_stage {
    AGXW_SUBMIT_BACKING_PERF_ALLOCATION = 0u,
    AGXW_SUBMIT_BACKING_PERF_CAPACITY = 1u,
    AGXW_SUBMIT_BACKING_PERF_GLOBAL_RESERVE = 2u,
    AGXW_SUBMIT_BACKING_PERF_VM_RESERVE = 3u,
    AGXW_SUBMIT_BACKING_PERF_TPC = 4u,
    AGXW_SUBMIT_BACKING_PERF_PROVISION = 5u,
    AGXW_SUBMIT_BACKING_PERF_BINDING_BUILD = 6u,
    AGXW_SUBMIT_BACKING_PERF_READ_RETENTION = 7u,
    AGXW_SUBMIT_BACKING_PERF_WRITE_RETENTION = 8u,
    AGXW_SUBMIT_BACKING_PERF_VALIDATION = 9u,
    AGXW_SUBMIT_BACKING_PERF_REBUILD = 10u,
    AGXW_SUBMIT_BACKING_PERF_STAGE_COUNT = 11u,
};

enum agxw_final_sync_perf_source {
    AGXW_FINAL_SYNC_PERF_DECLARED = 0u,
    AGXW_FINAL_SYNC_PERF_PLAN = 1u,
    AGXW_FINAL_SYNC_PERF_COMPUTE_EXECUTABLES = 2u,
    AGXW_FINAL_SYNC_PERF_RENDER_EXECUTABLES = 3u,
    AGXW_FINAL_SYNC_PERF_DIRECT_PUBLISH = 4u,
    AGXW_FINAL_SYNC_PERF_SOURCE_COUNT = 5u,
};

struct agxw_direct_page_seen_entry {
    uint64_t physical_address;
    uint32_t epoch;
    uint32_t reserved;
};

/* Exact set accounting for one direct-page synchronization phase. A return of
 * 1 proves an exact physical duplicate and lets the caller skip repeated cache
 * maintenance. A full or unavailable table keeps the candidate as unique and
 * increments overflow, preserving correctness when dedup cannot be proven. */
static inline int agxw_direct_page_census_add(
    struct agxw_direct_page_seen_entry *entries,
    uint32_t capacity, uint32_t epoch, uint64_t physical_address,
    uint64_t *candidate_pages, uint64_t *unique_pages,
    uint64_t *duplicate_pages, uint64_t *overflow_pages)
{
    uint32_t slot;
    uint32_t probes;

    if (candidate_pages == NULL || unique_pages == NULL ||
        duplicate_pages == NULL || overflow_pages == NULL)
        return -1;
    (*candidate_pages)++;
    if (entries == NULL || capacity == 0u || epoch == 0u ||
        (capacity & (capacity - 1u)) != 0u) {
        (*unique_pages)++;
        (*overflow_pages)++;
        return 0;
    }
    slot = (uint32_t)(((physical_address >> 14) *
                       UINT64_C(11400714819323198485)) &
                      (capacity - 1u));
    for (probes = 0u; probes < capacity; probes++) {
        struct agxw_direct_page_seen_entry *entry = &entries[slot];

        if (entry->epoch != epoch) {
            entry->physical_address = physical_address;
            entry->epoch = epoch;
            (*unique_pages)++;
            return 0;
        }
        if (entry->physical_address == physical_address) {
            (*duplicate_pages)++;
            return 1;
        }
        slot = (slot + 1u) & (capacity - 1u);
    }
    (*unique_pages)++;
    (*overflow_pages)++;
    return 0;
}

/* Small per-submit state used to split one QPC timeline without storing a
 * timestamp for every phase on the kernel stack. transition() returns the
 * completed interval and tells the caller whether to advance that phase's
 * call count. */
struct agxw_perf_scope {
    uint64_t start;
    uint32_t active_phase;
    uint32_t visited_mask;
    uint32_t active;
};

struct agxw_perf_interval {
    uint64_t ticks;
    uint32_t phase;
    uint32_t first_sample;
};

_Static_assert(AGXW_SUBMIT_PERF_PHASE_COUNT <= 32u,
               "performance phase visit mask capacity");

enum agxw_display_completion_mismatch_reason {
    AGXW_DISPLAY_COMPLETION_MISMATCH_NONE = 0u,
    AGXW_DISPLAY_COMPLETION_MISMATCH_NO_PENDING = 1u,
    AGXW_DISPLAY_COMPLETION_MISMATCH_TOKEN = 2u,
};

enum agxw_display_worker_break_reason {
    AGXW_DISPLAY_WORKER_BREAK_NONE = 0u,
    AGXW_DISPLAY_WORKER_BREAK_POISONED = 1u,
    AGXW_DISPLAY_WORKER_BREAK_POWER_WAKE = 2u,
    AGXW_DISPLAY_WORKER_BREAK_COMPLETION_OVERFLOW = 3u,
    AGXW_DISPLAY_WORKER_BREAK_PENDING_PRESENT = 4u,
    AGXW_DISPLAY_WORKER_BREAK_MPO_COMPLETION = 5u,
    AGXW_DISPLAY_WORKER_BREAK_NO_READY_SLOT = 6u,
    AGXW_DISPLAY_WORKER_BREAK_GPU_WRITE_PENDING = 7u,
    AGXW_DISPLAY_WORKER_BREAK_REASON_COUNT = 8u,
    /* Producer S1. Counted in the adapter only: the diagnostics wire record keeps the first REASON_COUNT. */
    AGXW_DISPLAY_WORKER_BREAK_STOPPING = 8u,          /* the display is not live (keep, stop, Remove) */
    AGXW_DISPLAY_WORKER_BREAK_PARKED_SLOTS_BUSY = 9u, /* both snapshot slots unretired: parked */
    AGXW_DISPLAY_WORKER_BREAK_ADAPTER_COUNT = 10u,
};

/* serial is published last.  Readers ignore a slot unless serial matches the
 * logical event whose modulo-8 index selected it.  qpc is the KMD entry-time
 * KeQueryPerformanceCounter sample; duplicate means source and visibility
 * both matched the immediately preceding valid call. */
struct agxw_visibility_event {
    uint32_t serial;
    uint32_t source_id;
    uint32_t visible;
    uint32_t duplicate;
    uint64_t qpc;
};

_Static_assert(sizeof(struct agxw_visibility_event) == 24,
               "sizeof visibility_event");

struct agxw_fullscreen_render_event {
    uint32_t serial;
    uint32_t submit_generation;
    uint32_t width;
    uint32_t height;
    uint32_t target_dva_low;
    uint32_t target_dva_high;
    uint32_t target_pa_low;
    uint32_t target_pa_high;
    int32_t walk_status;
    /* v102: completion-time identity/content proof. completion_serial is
     * published last and must equal serial before these fields are consumed.
     * State 1 is a successful writeback-set match, 2 means the PBE target was
     * absent from that set, and 3 records a failed GPU completion. */
    uint32_t completion_serial;
    uint32_t allocation_low;
    uint32_t allocation_high;
    uint32_t allocation_page_index;
    uint32_t completion_sample_pages;
    uint32_t completion_nonzero_pages;
    uint32_t completion_byte_or;
    uint32_t completion_state;
};

enum agxw_scanout_event_phase {
    AGXW_SCANOUT_EVENT_QUEUED = 1,
    AGXW_SCANOUT_EVENT_PRESENTED = 2,
};

struct agxw_scanout_event {
    uint32_t serial;
    uint32_t phase;
    uint32_t flip_generation_low;
    uint32_t flip_generation_high;
    uint32_t allocation_low;
    uint32_t allocation_high;
    uint32_t primary_address_low;
    uint32_t primary_address_high;
    uint32_t scanout_pa_low;
    uint32_t scanout_pa_high;
    uint32_t reference_kind;
};

/* Runtime diagnostics gate (v88).
 *
 * Every per-submission capture in AppleAgxWddmSubmit.c that walks the UAT,
 * reads physical memory, or copies a fixed word array is measurably expensive:
 * one submission captures 124 compute words and ~250 render words, each array
 * preceded by its own page walk and physical read.  The submit path is the
 * hot path of a windowed D3D11 app, so the whole family is now gated behind
 * one REG_DWORD, `AgxwDiagnosticsLevel`, in the devnode's driver key.
 *
 *   0 OFF      -- no normal diagnostics on the submit/present path. Not a
 *                 walk, copy, scalar telemetry update, or success-path
 *                 registry write. Control state remains, as do bounded
 *                 lifecycle records and records forced by a real failure.
 *   1 COUNTERS -- the scalar stores whose values are already in a register:
 *                 DDI entry/failure counts, plan facts, transport status.  No
 *                 UAT walk, no physical read, no word-array copy, no byte
 *                 sampling of copied frames.
 *   2 FULL     -- explicit forensic capture only. A missing or malformed
 *                 value resolves to OFF; performance-triage packages may
 *                 select COUNTERS without enabling persistent success I/O.
 *
 * The level is snapshotted once at StartDevice (ZwQueryValueKey is
 * PASSIVE_LEVEL-only) and thereafter read as a plain volatile load. */
#define AGXW_DIAG_LEVEL_OFF      0u
#define AGXW_DIAG_LEVEL_COUNTERS 1u
#define AGXW_DIAG_LEVEL_FULL     2u

/* Persistent diagnostics are a separate cost class from scalar counters.
 * A normal success record may touch durable storage only during an explicit
 * FULL forensic run. Failures and lifecycle boundaries remain available even
 * with diagnostics disabled because they are bounded, exceptional events. */
enum agxw_diagnostics_persistence_reason {
    AGXW_DIAG_PERSIST_SUCCESS = 0u,
    AGXW_DIAG_PERSIST_FAILURE = 1u,
    AGXW_DIAG_PERSIST_LIFECYCLE = 2u
};

int agxw_diagnostics_should_persist(
    uint32_t diagnostics_level,
    enum agxw_diagnostics_persistence_reason reason);

/* "This field was never measured."
 *
 * A capture that is switched off must not leave zeroes behind: this project
 * has repeatedly mistaken a not-taken measurement for a measured zero (see the
 * telemetry-fields-must-say-not-taken lesson).  When the level drops below
 * FULL the adapter's capture-owned diagnostic ranges are filled once with this
 * byte, so every walk status, physical address and captured word reads as
 * 0xEEEEEEEE -- not a valid NTSTATUS, not a valid UAT status, not a plausible
 * address, and not zero. */
#define AGXW_DIAG_NOT_CAPTURED_BYTE 0xEEu
#define AGXW_DIAG_NOT_CAPTURED      0xEEEEEEEEu

/* v43 SetRootPageTable decision boundary. The stage is the terminal boundary;
 * detail records its exact first failed predicate. ENTRY_NOT_READY is a
 * benign teardown/lifecycle observation and does not increment failures. */
enum agxw_set_root_stage {
    AGXW_SET_ROOT_STAGE_NONE = 0u,
    AGXW_SET_ROOT_STAGE_ENTRY = 1u,
    AGXW_SET_ROOT_STAGE_ENTRY_NOT_READY = 2u,
    AGXW_SET_ROOT_STAGE_ARGUMENT = 3u,
    AGXW_SET_ROOT_STAGE_CONTEXT = 4u,
    AGXW_SET_ROOT_STAGE_VM = 5u,
    AGXW_SET_ROOT_STAGE_PROCESS = 6u,
    AGXW_SET_ROOT_STAGE_RESOLVE_LIVE = 7u,
    AGXW_SET_ROOT_STAGE_RESOLVE_HISTORY = 8u,
    AGXW_SET_ROOT_STAGE_DESIRED_MATCH = 9u,
    AGXW_SET_ROOT_STAGE_BACKEND = 10u,
    AGXW_SET_ROOT_STAGE_MAPPER = 11u,
    AGXW_SET_ROOT_STAGE_SUCCESS = 12u,
};

enum agxw_set_root_detail {
    AGXW_SET_ROOT_DETAIL_NONE = 0u,
    AGXW_SET_ROOT_DETAIL_NULL_ARGUMENT = 1u,
    AGXW_SET_ROOT_DETAIL_IRQL = 2u,
    AGXW_SET_ROOT_DETAIL_NULL_CONTEXT = 3u,
    AGXW_SET_ROOT_DETAIL_ENTRY_COUNT = 4u,
    AGXW_SET_ROOT_DETAIL_ADDRESS = 5u,
    AGXW_SET_ROOT_DETAIL_ADAPTER_NOT_READY = 6u,
    AGXW_SET_ROOT_DETAIL_CONTEXT_RESOLVE = 7u,
    AGXW_SET_ROOT_DETAIL_VM_LOOKUP = 8u,
    AGXW_SET_ROOT_DETAIL_PROCESS_LOOKUP = 9u,
    AGXW_SET_ROOT_DETAIL_PROCESS_IDENTITY = 10u,
    AGXW_SET_ROOT_DETAIL_BACKEND_LOOKUP = 11u,
    AGXW_SET_ROOT_DETAIL_DESIRED_EMPTY = 12u,
    AGXW_SET_ROOT_DETAIL_DESIRED_GEOMETRY = 13u,
    AGXW_SET_ROOT_DETAIL_LIVE_RESOLVED = 14u,
    AGXW_SET_ROOT_DETAIL_HISTORY_LIVE_OVERLAP = 15u,
    AGXW_SET_ROOT_DETAIL_HISTORY_LEDGER = 16u,
    AGXW_SET_ROOT_DETAIL_HISTORY_ABSENT = 17u,
    AGXW_SET_ROOT_DETAIL_HISTORY_STATE = 18u,
    AGXW_SET_ROOT_DETAIL_HISTORY_OWNER = 19u,
    AGXW_SET_ROOT_DETAIL_HISTORY_ROOT = 20u,
    AGXW_SET_ROOT_DETAIL_HISTORY_AMBIGUOUS = 21u,
    AGXW_SET_ROOT_DETAIL_RESOLVED_INVALID = 22u,
    AGXW_SET_ROOT_DETAIL_RESOLVED_MISMATCH = 23u,
    AGXW_SET_ROOT_DETAIL_BACKEND_SET = 24u,
    AGXW_SET_ROOT_DETAIL_MAPPER_CONFIGURE = 25u,
    AGXW_SET_ROOT_DETAIL_SUCCESS_LIVE = 26u,
    AGXW_SET_ROOT_DETAIL_SUCCESS_HISTORY = 27u,
    AGXW_SET_ROOT_DETAIL_CONTEXT_WRAPPER = 28u,
    AGXW_SET_ROOT_DETAIL_CONTEXT_DEVICE = 29u,
    AGXW_SET_ROOT_DETAIL_CONTEXT_SHAPE = 30u,
    AGXW_SET_ROOT_DETAIL_CONTEXT_COUNTER = 31u,
    AGXW_SET_ROOT_DETAIL_CONTEXT_GDI_IDENTITY = 32u,
    AGXW_SET_ROOT_DETAIL_CONTEXT_VM = 33u,
    AGXW_SET_ROOT_DETAIL_CONTEXT_VM_IDENTITY = 34u,
    AGXW_SET_ROOT_DETAIL_SUCCESS_ROOTLESS_SYSTEM = 35u,
    AGXW_SET_ROOT_DETAIL_CONTEXT_REGISTRY = 36u,
    /* Rule B: the root had no twin; a fresh empty twin was published. */
    AGXW_SET_ROOT_DETAIL_SUCCESS_EMPTY_TWIN = 37u,
    /* Rule B: no twin to be had; the process's devices are in error. */
    AGXW_SET_ROOT_DETAIL_NO_TWIN_PROCESS_ERROR = 38u,
    /* Rule B: a twin recorded as this process's root, not its desired one. */
    AGXW_SET_ROOT_DETAIL_SUCCESS_RECORDED_ROOT = 39u,
};

enum agxw_set_root_context_kind {
    AGXW_SET_ROOT_CONTEXT_NONE = 0u,
    AGXW_SET_ROOT_CONTEXT_USER = 1u,
    AGXW_SET_ROOT_CONTEXT_INTERNAL = 2u,
    AGXW_SET_ROOT_CONTEXT_GDI_INTERNAL = 3u,
    AGXW_SET_ROOT_CONTEXT_SYSTEM_COMPANION = 4u,
    AGXW_SET_ROOT_CONTEXT_SYSTEM_ROOTLESS = 5u,
};

#define AGXW_SET_ROOT_DEVICE_FLAG_SYSTEM_DEVICE UINT32_C(0x00000001)
#define AGXW_SET_ROOT_DEVICE_FLAG_GDI_DEVICE UINT32_C(0x00000002)
#define AGXW_SET_ROOT_DEVICE_FLAG_SYSTEM_CONTEXT UINT32_C(0x00000004)
#define AGXW_SET_ROOT_DEVICE_FLAG_INTERNAL_CONTEXT UINT32_C(0x00000008)
#define AGXW_SET_ROOT_DEVICE_FLAG_GDI_CONTEXT UINT32_C(0x00000010)

/* v41 direct-scanout bridge stages.  The first failed stage plus its raw
 * NTSTATUS separates an unconsumed SetAddress FIFO from allocation-ledger,
 * physical-page, and AppleDisplay MapScanout failures. */
enum agxw_display_get_or_map_stage {
    AGXW_DISPLAY_GET_OR_MAP_STAGE_NONE = 0u,
    AGXW_DISPLAY_GET_OR_MAP_STAGE_ENTRY = 1u,
    AGXW_DISPLAY_GET_OR_MAP_STAGE_VALIDATE_VIEW = 2u,
    AGXW_DISPLAY_GET_OR_MAP_STAGE_CACHE_HIT = 3u,
    AGXW_DISPLAY_GET_OR_MAP_STAGE_EVICT = 4u,
    AGXW_DISPLAY_GET_OR_MAP_STAGE_REFERENCE_PAGES = 5u,
    AGXW_DISPLAY_GET_OR_MAP_STAGE_MAP_SCANOUT = 6u,
    AGXW_DISPLAY_GET_OR_MAP_STAGE_COMPLETE = 7u,
};

enum agxw_display_map_scanout_stage {
    AGXW_DISPLAY_MAP_SCANOUT_STAGE_NONE = 0u,
    AGXW_DISPLAY_MAP_SCANOUT_STAGE_CALL = 1u,
    AGXW_DISPLAY_MAP_SCANOUT_STAGE_RETURNED = 2u,
    AGXW_DISPLAY_MAP_SCANOUT_STAGE_COMPLETE = 3u,
    AGXW_DISPLAY_MAP_SCANOUT_STAGE_CLEANUP_ONLY = 4u,
};

enum agxw_display_compatibility_copy_stage {
    AGXW_DISPLAY_COMPAT_COPY_STAGE_NONE = 0u,
    AGXW_DISPLAY_COMPAT_COPY_STAGE_ENTRY = 1u,
    AGXW_DISPLAY_COMPAT_COPY_STAGE_RESOLVE = 2u,
    AGXW_DISPLAY_COMPAT_COPY_STAGE_FALLBACK_VALIDATE = 3u,
    AGXW_DISPLAY_COMPAT_COPY_STAGE_FALLBACK_COPY = 4u,
    AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_PREFLIGHT = 5u,
    AGXW_DISPLAY_COMPAT_COPY_STAGE_APERTURE_COPY = 6u,
    AGXW_DISPLAY_COMPAT_COPY_STAGE_COMPLETE = 7u,
};

enum agxw_display_compatibility_copy_source {
    AGXW_DISPLAY_COMPAT_COPY_SOURCE_NONE = 0u,
    AGXW_DISPLAY_COMPAT_COPY_SOURCE_FALLBACK_BACKING = 1u,
    AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE = 2u,
};
#define AGXW_CDD_EXECUTE_STAGE_NONE 0u
#define AGXW_CDD_EXECUTE_STAGE_ENTRY 1u
#define AGXW_CDD_EXECUTE_STAGE_LIFECYCLE 2u
#define AGXW_CDD_EXECUTE_STAGE_DESTINATION_HANDLE 3u
#define AGXW_CDD_EXECUTE_STAGE_DESTINATION_METADATA 4u
#define AGXW_CDD_EXECUTE_STAGE_DESTINATION_RESOLVE 5u
#define AGXW_CDD_EXECUTE_STAGE_SOURCE_HANDLE 6u
#define AGXW_CDD_EXECUTE_STAGE_SOURCE_METADATA 7u
#define AGXW_CDD_EXECUTE_STAGE_SOURCE_RESOLVE 8u
#define AGXW_CDD_EXECUTE_STAGE_SOURCE_IDENTITY 9u
#define AGXW_CDD_EXECUTE_STAGE_FORMAT 10u
#define AGXW_CDD_EXECUTE_STAGE_EXTENTS 11u
#define AGXW_CDD_EXECUTE_STAGE_SOURCE_RECT 12u
#define AGXW_CDD_EXECUTE_STAGE_DESTINATION_RECT 13u
#define AGXW_CDD_EXECUTE_STAGE_TRANSLATED_SOURCE_RECT 14u
#define AGXW_CDD_EXECUTE_STAGE_COPY 15u
#define AGXW_CDD_EXECUTE_STAGE_COMPLETE 16u

#define AGXW_CDD_ALLOCATION_STATE_VALID UINT32_C(0x00000001)
#define AGXW_CDD_ALLOCATION_STATE_DESCRIBABLE UINT32_C(0x00000002)
#define AGXW_CDD_ALLOCATION_STATE_CPU_VISIBLE UINT32_C(0x00000004)
#define AGXW_CDD_ALLOCATION_STATE_VM_PRIVATE UINT32_C(0x00000008)
#define AGXW_CDD_ALLOCATION_STATE_SHAREABLE UINT32_C(0x00000010)
#define AGXW_CDD_ALLOCATION_STATE_PRIMARY UINT32_C(0x00000020)
#define AGXW_CDD_ALLOCATION_STATE_FORMAT_A8 UINT32_C(0x00000040)
#define AGXW_CDD_ALLOCATION_STATE_FORMAT_X8 UINT32_C(0x00000080)
#define AGXW_CDD_ALLOCATION_STATE_GEOMETRY UINT32_C(0x00000100)
#define AGXW_CDD_ALLOCATION_STATE_LAYOUT_FITS UINT32_C(0x00000200)
#define AGXW_COMPUTE_DIAG_POINTER_COUNT 12u
#define AGXW_COMPUTE_DIAG_WORK_HEAD_WORDS 16u
#define AGXW_COMPUTE_DIAG_WORK_TAIL_WORDS 20u
#define AGXW_COMPUTE_DIAG_WORK_META_WORDS 16u
#define AGXW_COMPUTE_DIAG_MICRO_HEAD_WORDS 24u
#define AGXW_COMPUTE_DIAG_PIPELINE_WORDS 32u
#define AGXW_COMPUTE_DIAG_CODE_WORDS 16u

enum agxw_submit_compute_exec_failure_range {
    AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM = 0,
    AGXW_SUBMIT_COMPUTE_EXEC_RANGE_PIPELINE = 1,
    AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE = 2,
    AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT = 3,
};
#define AGXW_RENDER_DIAG_POINTER_COUNT 16u
#define AGXW_RENDER_DIAG_VDM_WORDS 32u
#define AGXW_RENDER_DIAG_BLOCK_COUNT 20u
#define AGXW_RENDER_DIAG_BLOCK_WORDS 32u
#define AGXW_RENDER_DIAG_POST_ROLE_COUNT 7u
#define AGXW_RENDER_DIAG_ZERO_ROLE_COUNT 7u
#define AGXW_RENDER_DIAG_WORK_HEAD_WORDS 16u
#define AGXW_RENDER_DIAG_MICRO_HEAD_WORDS 8u
#define AGXW_RENDER_DIAG_ATTACHMENT_WORDS 32u
#define AGXW_RENDER_DIAG_BARRIER_KIND_COUNT 2u
#define AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT 3u
#define AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_OFFSET 0xb40u
#define AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_WORDS 65u
#define AGXW_RENDER_TDR_FRAGMENT_ATTACHMENT_WORDS 6u

enum agxw_tdr_recovery_stage {
    AGXW_TDR_RECOVERY_STAGE_NONE = 0,
    AGXW_TDR_RECOVERY_STAGE_CLOSE_PRODUCERS = 1,
    AGXW_TDR_RECOVERY_STAGE_WAIT_HALT = 2,
    AGXW_TDR_RECOVERY_STAGE_HALTED_ABANDON = 3,
    AGXW_TDR_RECOVERY_STAGE_HALTED_EVENT_DISCARD = 4,
    AGXW_TDR_RECOVERY_STAGE_HALTED_QUEUE_PREPARE = 5,
    AGXW_TDR_RECOVERY_STAGE_RESUME_PUBLISHED = 6,
    AGXW_TDR_RECOVERY_STAGE_RESTART_PUBLISH = 7,
    AGXW_TDR_RECOVERY_STAGE_LIVE = 8,
    AGXW_TDR_RECOVERY_STAGE_PHYSICAL_STOP = 9,
    AGXW_TDR_RECOVERY_STAGE_PHYSICAL_RESTART = 10,
    AGXW_TDR_RECOVERY_STAGE_RESET_ENTRY = 11,
    AGXW_TDR_RECOVERY_STAGE_RESTART_ENTRY = 12,
    AGXW_TDR_RECOVERY_STAGE_DEFERRED_OWNERS = 13,
    AGXW_TDR_RECOVERY_STAGE_ASC_PREPARE_RTKIT = 14,
    AGXW_TDR_RECOVERY_STAGE_ASC_REBUILD_GRAPH = 15,
    AGXW_TDR_RECOVERY_STAGE_ASC_REBUILD_QUEUE = 16,
    AGXW_TDR_RECOVERY_STAGE_ASC_REPLAY_UAT = 17,
    AGXW_TDR_RECOVERY_STAGE_ASC_MAILBOX_PROOF = 18,
    AGXW_TDR_RECOVERY_STAGE_ASC_START = 19,
    AGXW_TDR_RECOVERY_STAGE_ASC_WAIT_UAT = 20,
    AGXW_TDR_RECOVERY_STAGE_ASC_RESTART_FIRMWARE = 21,
    AGXW_TDR_RECOVERY_STAGE_ASC_FAIL_STOP = 22,
    /* ResetFromTimeout found no scheduler-owned or firmware-pending work
     * after closing submit admission.  RestartFromTimeout may leave this
     * healthy epoch intact instead of poisoning an empty queue. */
    AGXW_TDR_RECOVERY_STAGE_BENIGN_IDLE = 23,
    AGXW_TDR_RECOVERY_STAGE_ASC_POWER_CYCLE = 24,
    AGXW_TDR_RECOVERY_STAGE_ASC_MAILBOX_DRAIN = 25,
};

enum agxw_lifecycle_restart_stage {
    AGXW_LIFECYCLE_RESTART_NONE = 0,
    AGXW_LIFECYCLE_RESTART_STOP_ENTRY = 1,
    AGXW_LIFECYCLE_RESTART_DISPLAY_QUIESCED = 2,
    AGXW_LIFECYCLE_RESTART_ASC_STOPPED = 3,
    AGXW_LIFECYCLE_RESTART_OWNERS_DRAINED = 4,
    AGXW_LIFECYCLE_RESTART_FENCES_TERMINAL = 5,
    AGXW_LIFECYCLE_RESTART_RETAINED = 6,
    AGXW_LIFECYCLE_RESTART_FINALIZE = 7,
    AGXW_LIFECYCLE_RESTART_FRESH_FIRMWARE = 8,
    AGXW_LIFECYCLE_RESTART_FRESH_QUEUE = 9,
    AGXW_LIFECYCLE_RESTART_LIVE = 10,
};

/* v52 CreateAllocation failure-stage ABI.  A stage names the operation whose
 * failure status was returned; cache class describes the validated request. */
enum agxw_create_allocation_failure_stage {
    AGXW_CREATE_ALLOCATION_FAILURE_NONE = 0,
    AGXW_CREATE_ALLOCATION_FAILURE_ENTRY = 1,
    AGXW_CREATE_ALLOCATION_FAILURE_CONTRACT = 2,
    AGXW_CREATE_ALLOCATION_FAILURE_METADATA = 3,
    AGXW_CREATE_ALLOCATION_FAILURE_SIZE = 4,
    AGXW_CREATE_ALLOCATION_FAILURE_PRIMARY_RESERVE = 5,
    AGXW_CREATE_ALLOCATION_FAILURE_FALLBACK_PROVISION = 6,
    AGXW_CREATE_ALLOCATION_FAILURE_PRIMARY_ATTACH = 7,
    AGXW_CREATE_ALLOCATION_FAILURE_RESOURCE_METADATA = 8,
    AGXW_CREATE_ALLOCATION_FAILURE_ADMISSION_LIMIT = 9,
    AGXW_CREATE_ALLOCATION_FAILURE_ADOPT = 10,
    AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_RESOURCE = 11,
    AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_DONOR_BLOB = 12,
    AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_PRIMARY_BLOB = 13,
    AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_DONOR_FLAGS = 14,
    AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_PRIMARY_FLAGS = 15,
    AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_SIZE_OVERFLOW = 16,
    AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_SIZE_MISMATCH = 17,
};

enum agxw_create_allocation_cache_class {
    AGXW_CREATE_ALLOCATION_CACHE_UNKNOWN = 0,
    AGXW_CREATE_ALLOCATION_CACHE_CACHED = 1,
    AGXW_CREATE_ALLOCATION_CACHE_NONCACHED = 2,
};

struct agxw_paging_diagnostics {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    uint32_t failure_count;
    int32_t failure_status;
    int32_t failure_operation;
    uint32_t poisoned;
    uint32_t aperture_mapping_count;
    uint32_t page_table_shadow_count;
    uint32_t user_uat_live_count;
    uint32_t last_completed_fence;
    uint32_t legacy_notification_count;
    uint32_t scheduler_timer_armed;
    uint32_t completion_poisoned;
    uint32_t accepted_submission_count;
    uint32_t publication_in_flight;
    uint32_t failure_detail;
    uint32_t update_flags;
    uint32_t page_table_level;
    uint32_t start_index;
    uint32_t entry_count;
    uint32_t allocation_present;
    uint32_t update_mode;
    uint32_t pte_page_table_page_size;
    uint32_t pte_valid;
    uint32_t pte_segment;
    uint32_t first_pte_va_low;
    uint32_t first_pte_va_high;
    uint32_t allocation_offset_low;
    uint32_t allocation_offset_high;
    uint32_t pte_page_address_low;
    uint32_t pte_page_address_high;
    uint32_t queue_create_failure_step;
    int32_t queue_create_failure_status;
    uint32_t root_publish_failure_reason;
    uint32_t root_publish_device_references;
    uint32_t root_publish_matching_vm_count;
    uint32_t root_publish_old_root_low;
    uint32_t root_publish_old_root_high;
    uint32_t root_publish_new_root_low;
    uint32_t root_publish_new_root_high;
    /* Sticky last real SubmitCommandVirtual.  This survives queue/process
     * teardown so a post-process probe can distinguish a command that never
     * reached firmware from one whose user command stream was unreadable. */
    uint32_t submit_generation;
    uint32_t submit_phase;
    uint32_t submit_vm_id;
    uint32_t submit_queue_id;
    uint32_t submit_hardware_command_count;
    uint32_t submit_notification_count;
    uint32_t submit_command_count[3];
    uint32_t submit_event_count[3];
    uint32_t submit_pipe_mask;
    uint32_t submit_cdm_base_low;
    uint32_t submit_cdm_base_high;
    uint32_t submit_cdm_end_low;
    uint32_t submit_cdm_end_high;
    int32_t submit_cdm_walk_status;
    uint32_t submit_cdm_physical_low;
    uint32_t submit_cdm_physical_high;
    uint32_t submit_cdm_word[4];
    uint32_t submit_usc_base_low;
    uint32_t submit_usc_base_high;
    int32_t submit_usc_walk_status;
    uint32_t submit_usc_physical_low;
    uint32_t submit_usc_physical_high;
    uint32_t submit_work_dva_low;
    uint32_t submit_work_dva_high;
    uint32_t submit_compute_ring_count;
    uint32_t submit_target_stamp;
    /* Earliest non-paging public-DDI evidence.  Paging teardown must never
     * overwrite the packet that explains a user submission.  Unlike
     * submit_generation, this advances before argument/context/DMA validation
     * so a scheduler rejection cannot masquerade as "never called". */
    uint32_t submit_ddi_entry_count;
    uint32_t submit_ddi_stage;
    int32_t submit_ddi_status;
    uint32_t submit_ddi_flags;
    uint32_t submit_ddi_node;
    uint32_t submit_ddi_engine;
    uint32_t submit_ddi_dma_size;
    uint32_t submit_ddi_umd_private_size;
    uint32_t submit_ddi_private_size;
    uint32_t submit_ddi_va_low;
    uint32_t submit_ddi_va_high;
    uint32_t submit_ddi_context_low;
    uint32_t submit_ddi_context_high;
    /* DxgkDdiSubmitCommand is normally paging-only on this GPUVA adapter.
     * Capture any non-paging packet precisely: a physical-path selection is
     * otherwise indistinguishable from a missing virtual submission. */
    uint32_t legacy_submit_entry_count;
    uint32_t legacy_submit_flags;
    uint32_t legacy_submit_node;
    uint32_t legacy_submit_engine;
    uint32_t legacy_submit_segment;
    uint32_t legacy_submit_dma_size;
    uint32_t legacy_submit_start;
    uint32_t legacy_submit_end;
    uint32_t legacy_submit_private_size;
    uint32_t legacy_submit_private_start;
    uint32_t legacy_submit_private_end;
    uint32_t legacy_submit_va_low;
    uint32_t legacy_submit_va_high;
    uint32_t legacy_submit_physical_low;
    uint32_t legacy_submit_physical_high;
    uint32_t legacy_submit_context_low;
    uint32_t legacy_submit_context_high;
    uint32_t legacy_submit_fence;
    /* Submit-time hardware-UAT evidence for the DMA buffer itself.  This is
     * captured while the user context and TTBAT slot are still live, before
     * process teardown can clear the ASID.  Each path entry is the physical
     * descriptor address followed by its raw 64-bit value. */
    uint32_t submit_dma_vm_id;
    int32_t submit_dma_fetch_status;
    int32_t submit_dma_walk_status;
    int32_t submit_dma_path_status;
    uint32_t submit_dma_failure_va_low;
    uint32_t submit_dma_failure_va_high;
    uint32_t submit_dma_ttbr0_low;
    uint32_t submit_dma_ttbr0_high;
    uint32_t submit_dma_ttbr1_low;
    uint32_t submit_dma_ttbr1_high;
    uint32_t submit_dma_path_count;
    uint32_t submit_dma_path_pa_low[3];
    uint32_t submit_dma_path_pa_high[3];
    uint32_t submit_dma_path_value_low[3];
    uint32_t submit_dma_path_value_high[3];
    /* Publication and scheduler-terminal evidence. These fields distinguish
     * a command that firmware accepted normally from one the no-fail WDDM
     * submit boundary accepted and immediately terminalized after an
     * irreversible transport or metadata failure. */
    uint32_t submit_transport_attempts;
    int32_t submit_transport_status;
    uint32_t submit_transport_committed;
    uint32_t submit_transport_irreversible;
    uint32_t submit_terminal_faulted;
    int32_t submit_publish_status;
    uint32_t completion_notify_count;
    uint32_t completion_notify_succeeded;
    uint32_t completion_notify_fault;
    uint32_t completion_notify_fence;
    uint32_t completion_notify_interrupt_type;
    uint32_t completion_notify_page_fault_flags;
    int32_t completion_notify_status;
    uint32_t tdr_deferred_abandon;
    /* Snapshot the exact firmware Event and both queue intake layers before
     * Event apply can poison/retire the live queue and before TDR stops ASC.
     * Pipe order is vertex, fragment, compute.  These are observations only;
     * a diagnostic read failure never changes completion behavior. */
    uint32_t completion_message_endpoint;
    uint32_t completion_message_payload_low;
    uint32_t completion_message_payload_high;
    int32_t completion_event_prepare_result;
    uint32_t completion_event_kind;
    uint32_t completion_event_timeout_counter;
    uint32_t completion_event_timeout_unk;
    int32_t completion_event_timeout_slot;
    uint32_t completion_event_before_rptr;
    uint32_t completion_event_before_wptr;
    uint32_t completion_event_action_count;
    uint32_t completion_event_action_token_low;
    uint32_t completion_event_action_token_high;
    int32_t completion_progress_status;
    uint32_t completion_progress_queue_id;
    uint32_t completion_progress_queue_generation;
    uint32_t completion_progress_priority;
    uint32_t completion_pipe_channel_rptr[3];
    uint32_t completion_pipe_channel_wptr[3];
    uint32_t completion_work_queue_doneptr[3];
    uint32_t completion_work_queue_rptr[3];
    uint32_t completion_work_queue_wptr[3];
    /* Exact first-compute materialization evidence, captured while every
     * submission allocation and both TTBAT roots are still live. Pointer
     * order is work, microsequence, notifier, QueueInfo, stats, preempt,
     * timestamps, driver stamp, firmware stamp, shader, helper data and
     * sampler heap. Zero optional pointers retain ARGUMENT walk status. */
    uint32_t submit_compute_helper_binary;
    uint32_t submit_compute_helper_cfg;
    uint32_t submit_compute_sampler_count;
    uint32_t submit_compute_helper_data_low;
    uint32_t submit_compute_helper_data_high;
    uint32_t submit_compute_sampler_heap_low;
    uint32_t submit_compute_sampler_heap_high;
    uint32_t submit_compute_shader_dva_low;
    uint32_t submit_compute_shader_dva_high;
    uint32_t submit_compute_pointer_dva_low[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    uint32_t submit_compute_pointer_dva_high[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    int32_t submit_compute_pointer_walk_status[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    uint32_t submit_compute_pointer_physical_low[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    uint32_t submit_compute_pointer_physical_high[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    uint32_t submit_compute_work_head[AGXW_COMPUTE_DIAG_WORK_HEAD_WORDS];
    uint32_t submit_compute_work_tail[AGXW_COMPUTE_DIAG_WORK_TAIL_WORDS];
    uint32_t submit_compute_work_meta[AGXW_COMPUTE_DIAG_WORK_META_WORDS];
    uint32_t submit_compute_micro_head[AGXW_COMPUTE_DIAG_MICRO_HEAD_WORDS];
    uint32_t context_destroy_entry_count;
    uint32_t context_destroy_success_count;
    uint32_t context_destroy_failure_count;
    int32_t context_destroy_last_status;
    int32_t context_destroy_last_backend_status;
    int32_t context_destroy_last_result;
    uint32_t device_destroy_entry_count;
    uint32_t device_destroy_success_count;
    uint32_t device_destroy_failure_count;
    int32_t device_destroy_last_status;
    uint32_t device_destroy_last_detail;
    int32_t device_destroy_last_vm_result;
    int32_t device_destroy_last_backend_status;
    uint32_t process_destroy_entry_count;
    uint32_t process_destroy_success_count;
    uint32_t process_destroy_failure_count;
    int32_t process_destroy_last_status;
    uint32_t process_destroy_last_detail;
    uint32_t vm_live_count;
    uint32_t context_live_count;
    /* Sticky first failing queue-backend destroy boundary.  DestroyContext
     * is a single-shot WDDM DDI, so a retained queue must remain diagnosable
     * after later lightweight/user contexts tear down successfully. */
    uint32_t queue_destroy_entry_count;
    uint32_t queue_destroy_success_count;
    uint32_t queue_destroy_failure_count;
    uint32_t queue_destroy_last_context_id;
    uint32_t queue_destroy_last_stage;
    int32_t queue_destroy_last_status;
    /* Rolling latest-render evidence. A Vulkan render is normally followed by
     * a compute image copy, so ordinary submit diagnostics are immediately
     * overwritten. This record is replaced only by a RENDER command; its
     * generation is zero during replacement and published last. It captures
     * the exact UAPI payload, user-UAT walks, serialized work heads and the
     * zero-initialized TVB inputs before firmware can mutate them. Pointer
     * order is VDM, vertex shader, fragment shader, bg, eot, partial-bg,
     * partial-eot, vertex helper data, fragment helper data, sampler heap,
     * depth, stencil, scene, tilemap, heapmeta and render-preempt. Zero-role
     * order is control, user, tilemap, heapmeta, preempt, cluster-tilemaps and
     * cluster-meta; UINT32_MAX means the whole binding was zero. */
    uint32_t render_generation;
    uint32_t render_vm_id;
    uint32_t render_queue_id;
    uint32_t render_pipe_mask;
    uint32_t render_event_slot[3];
    uint32_t render_start_stamp[3];
    uint32_t render_target_stamp[3];
    uint32_t render_flags;
    uint32_t render_isp_zls_pixels;
    uint32_t render_vdm_base_low;
    uint32_t render_vdm_base_high;
    uint32_t render_vertex_helper_binary;
    uint32_t render_vertex_helper_cfg;
    uint32_t render_vertex_helper_data_low;
    uint32_t render_vertex_helper_data_high;
    uint32_t render_fragment_helper_binary;
    uint32_t render_fragment_helper_cfg;
    uint32_t render_fragment_helper_data_low;
    uint32_t render_fragment_helper_data_high;
    uint32_t render_bg_usc;
    uint32_t render_bg_rsrc_spec;
    uint32_t render_eot_usc;
    uint32_t render_eot_rsrc_spec;
    uint32_t render_partial_bg_usc;
    uint32_t render_partial_bg_rsrc_spec;
    uint32_t render_partial_eot_usc;
    uint32_t render_partial_eot_rsrc_spec;
    uint32_t render_depth_base_low;
    uint32_t render_depth_base_high;
    uint32_t render_depth_stride;
    uint32_t render_stencil_base_low;
    uint32_t render_stencil_base_high;
    uint32_t render_stencil_stride;
    uint32_t render_zls_ctrl_low;
    uint32_t render_zls_ctrl_high;
    uint32_t render_width_px;
    uint32_t render_height_px;
    uint32_t render_layers;
    uint32_t render_samples;
    uint32_t render_sample_size_b;
    uint32_t render_usc_base_low;
    uint32_t render_usc_base_high;
    uint32_t render_tvb_block_count;
    uint32_t render_clustering;
    uint32_t render_tile_count;
    uint32_t render_tiles_x;
    uint32_t render_tiles_y;
    uint32_t render_pointer_dva_low[AGXW_RENDER_DIAG_POINTER_COUNT];
    uint32_t render_pointer_dva_high[AGXW_RENDER_DIAG_POINTER_COUNT];
    int32_t render_pointer_walk_status[AGXW_RENDER_DIAG_POINTER_COUNT];
    uint32_t render_pointer_physical_low[AGXW_RENDER_DIAG_POINTER_COUNT];
    uint32_t render_pointer_physical_high[AGXW_RENDER_DIAG_POINTER_COUNT];
    int32_t render_vdm_copy_status;
    uint32_t render_vdm_word[AGXW_RENDER_DIAG_VDM_WORDS];
    uint32_t render_zero_first_nonzero[
        AGXW_RENDER_DIAG_ZERO_ROLE_COUNT];
    uint32_t render_vertex_work_dva_low;
    uint32_t render_vertex_work_dva_high;
    uint32_t render_fragment_work_dva_low;
    uint32_t render_fragment_work_dva_high;
    uint32_t render_vertex_work_head[AGXW_RENDER_DIAG_WORK_HEAD_WORDS];
    uint32_t render_fragment_work_head[AGXW_RENDER_DIAG_WORK_HEAD_WORDS];
    uint32_t render_vertex_micro_head[AGXW_RENDER_DIAG_MICRO_HEAD_WORDS];
    uint32_t render_fragment_micro_head[AGXW_RENDER_DIAG_MICRO_HEAD_WORDS];
    /* GPU-physical snapshots of the state blocks named by the VDM stream.
     * Order is vertex pipeline, background program, end-of-tile program, the
     * first three PPP State Update blocks, vertex executable, fragment
     * pipeline/executable, root push constants, stage uniforms and fragment
     * coefficient bindings. These are read through the same UAT+physical path
     * the firmware consumes, not through the UMD CPU mapping, so stale cache
     * contents cannot masquerade as valid commands. */
    uint32_t render_block_dva_low[AGXW_RENDER_DIAG_BLOCK_COUNT];
    uint32_t render_block_dva_high[AGXW_RENDER_DIAG_BLOCK_COUNT];
    int32_t render_block_walk_status[AGXW_RENDER_DIAG_BLOCK_COUNT];
    uint32_t render_block_physical_low[AGXW_RENDER_DIAG_BLOCK_COUNT];
    uint32_t render_block_physical_high[AGXW_RENDER_DIAG_BLOCK_COUNT];
    uint32_t render_block_leaf_low[AGXW_RENDER_DIAG_BLOCK_COUNT];
    uint32_t render_block_leaf_high[AGXW_RENDER_DIAG_BLOCK_COUNT];
    int32_t render_block_copy_status[AGXW_RENDER_DIAG_BLOCK_COUNT];
    uint32_t render_block_declared_words[AGXW_RENDER_DIAG_BLOCK_COUNT];
    uint32_t render_block_word[AGXW_RENDER_DIAG_BLOCK_COUNT]
                              [AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t render_post_generation;
    /* Whole-binding post-TA summaries. The first 128 bytes of a tilemap can
     * legitimately stay zero when geometry lands away from its first tile.
     * Order is scene, tilemap, heapmeta, cluster tilemaps, cluster metadata,
     * render preempt and the queue-retained TPC. UINT32_MAX means no nonzero
     * word was observed anywhere in the binding. */
    uint32_t render_post_size_low[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    uint32_t render_post_size_high[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    uint32_t render_post_nonzero_words[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    uint32_t render_post_first_nonzero[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    uint32_t render_post_last_nonzero[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    uint32_t render_post_xor[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    uint32_t render_post_hash[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    /* v21: native allocation-shadow evidence for the Windows 4K -> AGX 16K
     * bridge. Byte counters prove actual coherency traffic, not just that a
     * shadow object was allocated. */
    uint32_t allocation_count;
    uint32_t allocation_shadow_bound_pages;
    uint32_t allocation_shadow_dirty_pages;
    uint32_t allocation_shadow_sync_failures;
    uint64_t allocation_shadow_copy_in_bytes;
    uint64_t allocation_shadow_copy_out_bytes;
    /* v22: bounded Event polling retained independently of coalescible RX
     * doorbells and of the VidMm paging quiet timer. */
    uint32_t hardware_completion_poll_armed;
    uint32_t hardware_completion_poll_arm_count;
    uint32_t hardware_completion_poll_fire_count;
    uint32_t hardware_completion_poll_drain_count;
    /* v23: read the compute pipeline and the USC executable it names through
     * the exact user-UAT path after the CPU->native-shadow coherency barrier.
     * This distinguishes a valid consumed CDM job whose shader bytes reached
     * GPU-visible memory from a silent all-zero executable stall. */
    int32_t submit_compute_pipeline_copy_status;
    uint32_t submit_compute_pipeline_word[
        AGXW_COMPUTE_DIAG_PIPELINE_WORDS];
    uint32_t submit_compute_code_offset;
    uint32_t submit_compute_code_dva_low;
    uint32_t submit_compute_code_dva_high;
    int32_t submit_compute_code_walk_status;
    uint32_t submit_compute_code_physical_low;
    uint32_t submit_compute_code_physical_high;
    int32_t submit_compute_code_copy_status;
    uint32_t submit_compute_code_nonzero_words;
    uint32_t submit_compute_code_word[AGXW_COMPUTE_DIAG_CODE_WORDS];
    /* v23 ended at 6040 bytes with four bytes of implicit tail padding.  Make
     * that padding explicit so the first v24 field truly appends at +6040. */
    uint32_t reserved_v23_tail;
    /* v24: exact UPDATE_PAGE_TABLE classification evidence.  The stable v1-
     * v23 prefix already records VA, allocation offset, and physical address;
     * this tail proves whether the UMD classified that VA as USC and whether
     * VidMm simultaneously emitted NoExecute, plus the allocation bounds used
     * to validate the request. */
    uint32_t update_driver_protection_low;
    uint32_t update_driver_protection_high;
    uint32_t update_first_pte_flags_low;
    uint32_t update_first_pte_flags_high;
    uint32_t update_first_pte_no_execute;
    uint32_t update_first_pte_read_only;
    uint32_t update_first_pte_zero;
    uint32_t update_first_pte_large_page;
    uint32_t update_allocation_size_low;
    uint32_t update_allocation_size_high;
    /* v25: fragmented 4-KiB fallback is a bounded safety net beneath the
     * advertised 64-KiB allocation contract.  Capacity/high-water/exhaustion
     * make any VidMm demotion measurable instead of silently double-resident. */
    uint32_t allocation_fallback_capacity;
    uint32_t allocation_fallback_in_use;
    uint32_t allocation_fallback_high_water;
    uint32_t allocation_fallback_exhaustions;
    uint32_t allocation_shadow_lookup_count;
    uint32_t allocation_shadow_lookup_generation_low;
    uint32_t allocation_shadow_lookup_generation_high;
    /* v25 ended at 6112 bytes because the structure is 8-byte aligned. Keep
     * that historical tail padding explicit so v26 truly appends. */
    uint32_t reserved_v25_tail;
    /* v26: direct AppleDisplay v3 proof. Mode/caps distinguish POST-only
     * diagnostic copying from DCP takeover; the transaction counters prove
     * exact mapping, submission, uncertainty retention, callback verdicts,
     * and surface retirement independently of what happened to be visible. */
    uint32_t display_scanout_mode;
    uint32_t display_scanout_caps_version;
    uint32_t display_completion_source;
    uint32_t display_retirement_model;
    uint32_t display_map_count;
    uint32_t display_present_attempt_count;
    uint32_t display_present_submitted_count;
    uint32_t display_present_uncertain_count;
    uint32_t display_completion_count;
    uint32_t display_completion_completed_count;
    uint32_t display_completion_abandoned_count;
    uint32_t display_retirement_count;
    /* v27: fixed-refresh proof.  The selected DCP 16.16 rate, WDDM timing,
     * high-resolution executive-timer period/cadence, and fail-closed resume
     * verdicts make a 60/120 mismatch visible without kernel logging. */
    uint32_t display_refresh_hz;
    uint32_t display_refresh_millihz;
    uint32_t display_dcp_timing_fps_16_16;
    uint32_t display_vsync_period_100ns;
    uint32_t display_vsync_enabled;
    uint32_t display_vsync_callback_count_low;
    uint32_t display_vsync_callback_count_high;
    uint32_t display_vsync_notify_count_low;
    uint32_t display_vsync_notify_count_high;
    uint32_t display_resume_success_count;
    uint32_t display_resume_rate_mismatch_count;
    int32_t display_resume_last_status;
    uint32_t display_resume_selected_fps_16_16;
    uint32_t display_fixed_120_enabled;
    /* v28: preserve VidMm/UMD's raw DriverProtection in the v24 fields while
     * recording the effective leaf protection and the narrow USC
     * canonicalization decision. Reasons are
     * AGXW_UPDATE_PROTECTION_CANONICAL_* from agxw_paging.h. */
    uint32_t update_effective_driver_protection_low;
    uint32_t update_effective_driver_protection_high;
    uint32_t update_protection_canonicalization_count;
    uint32_t update_protection_canonicalization_reason;
    /* v29: the first fragment write-set range is captured before firmware
     * publication through the exact user-UAT path. This is normally the
     * render target. It closes the previous diagnostic blind spot where the
     * work item named a valid fragment program but its cache-maintenance
     * attachment had already become unreadable or named stale bytes. */
    uint32_t render_fragment_attachment_count;
    uint32_t render_fragment_attachment_dva_low;
    uint32_t render_fragment_attachment_dva_high;
    uint32_t render_fragment_attachment_cache_lines;
    uint32_t render_fragment_attachment_flags;
    int32_t render_fragment_attachment_walk_status;
    uint32_t render_fragment_attachment_physical_low;
    uint32_t render_fragment_attachment_physical_high;
    uint32_t render_fragment_attachment_leaf_low;
    uint32_t render_fragment_attachment_leaf_high;
    int32_t render_fragment_attachment_copy_status;
    uint32_t render_fragment_attachment_word[
        AGXW_RENDER_DIAG_ATTACHMENT_WORDS];
    uint32_t reserved_v29_tail;
    /* v30: exact pre-publication cross-pipe topology for the sticky first
     * render. Barrier kind order is VDM then CDM; vertex-ring role values are
     * enum ntasi_agx_submission_memory_role. Both event arrays are sampled
     * only after the KMD invalidates their cached backing aliases. These are
     * observations only and never participate in a submit decision. */
    uint32_t render_plan_command_index;
    uint32_t render_plan_explicit_barrier_mask;
    uint32_t render_plan_explicit_barrier_index[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    uint32_t render_init_prediction_valid;
    uint32_t render_init_predicted;
    uint32_t render_init_actual_mask_low;
    uint32_t render_init_actual_mask_high;
    uint32_t render_init_emitted;
    uint32_t render_reserved_ring_count[3];
    uint32_t render_materialized_ring_count[3];
    uint32_t render_vertex_ring_role[
        AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT];
    uint32_t render_vertex_ring_dva_low[
        AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT];
    uint32_t render_vertex_ring_dva_high[
        AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT];
    uint32_t render_scheduler_fence_low;
    uint32_t render_scheduler_fence_high;
    uint32_t render_barrier_source_owner_queue[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    uint32_t render_barrier_source_owner_generation[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    uint32_t render_barrier_source_pipe[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    uint32_t render_barrier_source_slot[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    uint32_t render_barrier_source_target_stamp[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    int32_t render_barrier_source_stamp_status[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    uint32_t render_barrier_source_driver_stamp[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    uint32_t render_barrier_source_firmware_stamp[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    uint32_t render_barrier_destination_pipe[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    uint32_t render_barrier_destination_slot[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    uint32_t render_barrier_destination_start_stamp[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    uint32_t render_barrier_destination_target_stamp[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    uint32_t render_barrier_destination_barrier_stamp[
        AGXW_RENDER_DIAG_BARRIER_KIND_COUNT];
    /* v31: sticky in-place TDR state. This distinguishes firmware that never
     * reached HALTED from a host-ledger drain failure, an ordered resume
     * failure, and the destructive physical fallback. Status fields are raw
     * NTSTATUS values; halt_count is telemetry only, never a success gate. */
    uint32_t tdr_recovery_attempts;
    uint32_t tdr_recovery_stage;
    int32_t tdr_recovery_status;
    uint32_t tdr_recovery_halt_count_entry_low;
    uint32_t tdr_recovery_halt_count_entry_high;
    uint32_t tdr_recovery_halt_count_exit_low;
    uint32_t tdr_recovery_halt_count_exit_high;
    uint32_t tdr_recovery_halted_at_entry;
    uint32_t tdr_recovery_poll_count;
    int32_t tdr_recovery_boundary_status;
    int32_t tdr_recovery_abandon_status;
    int32_t tdr_recovery_event_discard_status;
    int32_t tdr_recovery_queue_prepare_status;
    uint32_t tdr_recovery_ready;
    uint32_t tdr_recovery_successes;
    uint32_t tdr_recovery_fallback_attempts;
    uint32_t tdr_recovery_fallback_successes;
    int32_t tdr_recovery_fallback_status;
    int32_t tdr_recovery_restart_status;
    uint32_t reserved_v31_tail;
    /* v32: latest exact WDDM-only index-zero barrier proof.  v30 topology is
     * the post-policy materialized view; these fields retain the original
     * mask and paired source evidence so an elision remains diagnosable. */
    uint32_t barrier_elision_attempt_count;
    uint32_t barrier_elision_count;
    uint32_t barrier_elision_original_mask;
    uint32_t barrier_elision_post_mask;
    uint32_t barrier_elision_last_reason;
    uint32_t barrier_elision_last_command_index;
    uint32_t barrier_elision_last_kind;
    uint32_t barrier_elision_source_queue;
    uint32_t barrier_elision_source_generation;
    uint32_t barrier_elision_source_pipe;
    uint32_t barrier_elision_source_slot;
    uint32_t barrier_elision_source_target_stamp;
    uint32_t barrier_elision_source_driver_stamp;
    uint32_t barrier_elision_source_firmware_stamp;
    /* v33: scheduler terminal identity backing the v32 proof. */
    uint32_t barrier_elision_source_token_low;
    uint32_t barrier_elision_source_token_high;
    uint32_t barrier_elision_source_scheduler_fence;
    /* Keep the public wire size explicit: the preceding uint64_t members in
     * this structure give it 8-byte alignment, so v33 ends on the next
     * 8-byte boundary. */
    uint32_t reserved_v33_tail;
    /* v34: the deep render record is now rolling instead of first-only.  At
     * ResetFromTimeout entry, before queue rebuild, the KMD also freezes the
     * exact queue progress plus firmware-mutated fragment tail and the two
     * microsequence fields that decide attachment-cache maintenance. */
    uint32_t render_tdr_generation;
    uint32_t render_tdr_fragment_micro_dva_low;
    uint32_t render_tdr_fragment_micro_dva_high;
    int32_t render_tdr_progress_status;
    int32_t render_tdr_fragment_work_copy_status;
    uint32_t render_tdr_fragment_work_tail[
        AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_WORDS];
    int32_t render_tdr_fragment_attachment_copy_status;
    uint32_t render_tdr_fragment_attachment_word[
        AGXW_RENDER_TDR_FRAGMENT_ATTACHMENT_WORDS];
    int32_t render_tdr_fragment_count_copy_status;
    uint32_t render_tdr_fragment_count;
    int32_t render_tdr_fragment_finalize_copy_status;
    uint32_t render_tdr_fragment_finalize_has_attachments;
    /* v35: sticky PnP stop/start evidence. owner_mask uses
     * enum agxw_tdr_transient_owner; status values are raw NTSTATUS.  The
     * success counter advances only after fresh firmware, queue, display and
     * every producer gate are live together. */
    uint32_t pnp_stop_attempts;
    uint32_t pnp_stop_successes;
    uint32_t pnp_restart_attempts;
    uint32_t pnp_restart_successes;
    int32_t pnp_restart_status;
    uint32_t lifecycle_restart_stage;
    int32_t lifecycle_restart_status;
    uint32_t lifecycle_owner_mask;
    uint32_t lifecycle_owner_polls;
    uint32_t reserved_v35_tail;
    /* v35 ended at 7136 through four bytes of implicit structure padding.
     * Materialize them so v36 appends without consuming the frozen ABI tail. */
    uint32_t reserved_v35_alignment_tail;
    /* v36: independent PASSIVE Event/stamp poll proof.  queued is a
     * queued-or-running coalescing owner; active_peak greater than one records
     * legal callback-tail overlap during a same-item handoff.  The
     * drain census distinguishes a worker that never entered from one that
     * reached the completion owner and either won or collided. */
    uint32_t hardware_completion_poll_work_requests;
    uint32_t hardware_completion_poll_work_enqueued;
    uint32_t hardware_completion_poll_work_coalesced;
    uint32_t hardware_completion_poll_work_queued;
    uint32_t hardware_completion_poll_work_followup;
    uint32_t hardware_completion_poll_work_active;
    uint32_t hardware_completion_poll_work_active_peak;
    uint32_t hardware_completion_poll_work_entries;
    uint32_t hardware_completion_poll_work_exits;
    int32_t hardware_completion_poll_work_last_status;
    uint32_t application_completion_drain_entries;
    uint32_t application_completion_drain_owner_busy;
    uint32_t application_completion_drain_owned;
    uint32_t application_completion_drain_exits;
    /* v37: lossless scheduler DPC publication.  Every request generation is
     * acknowledged only after DxgkCbNotifyDpc returns.  Active coalesces
     * requests into the running callback; reruns prove it observed a request
     * published after that pass's snapshot. */
    uint32_t scheduler_dpc_request_generation;
    uint32_t scheduler_dpc_ack_generation;
    uint32_t scheduler_dpc_active;
    uint32_t scheduler_dpc_requests;
    uint32_t scheduler_dpc_queue_attempts;
    uint32_t scheduler_dpc_queue_successes;
    uint32_t scheduler_dpc_queue_false;
    uint32_t scheduler_dpc_coalesced;
    uint32_t scheduler_dpc_entries;
    uint32_t scheduler_dpc_exits;
    uint32_t scheduler_dpc_notifies;
    uint32_t scheduler_dpc_reruns;
    uint32_t scheduler_dpc_retry_attempts;
    uint32_t scheduler_dpc_retry_queued;
    uint32_t scheduler_dpc_retry_coalesced;
    uint32_t scheduler_dpc_retry_fires;
    /* v38: full-WDDM CDD/GDI primary update proof.  SetAddress ordinarily
     * selects one long-lived section-backed primary, so these counters are
     * the only truthful distinction between a desktop that never submitted a
     * copy and a copy/fill/diagnostic-refresh failure after admission. */
    uint32_t cdd_present_entries;
    uint32_t cdd_present_blts;
    uint32_t cdd_present_color_fills;
    uint32_t cdd_present_packets_accepted;
    uint32_t cdd_present_packets_executed;
    uint32_t cdd_present_failures;
    int32_t cdd_present_last_status;
    uint32_t cdd_present_diagnostic_refreshes;
    int32_t cdd_present_diagnostic_refresh_status;
    uint32_t reserved_v38_tail;
    /* v39: raw CDD admission shape. The WDDM 2 Present union is decoded as
     * DXGK_PRESENTALLOCATIONINFO, whose 32-byte stride differs from legacy
     * DXGK_ALLOCATIONLIST. VidMm's handle plus the KMD's exact primary ledger
     * are the authoritative writable destination. */
    uint32_t cdd_present_last_reject_reason;
    uint32_t cdd_present_last_flags;
    uint32_t cdd_present_last_context_flags;
    uint32_t cdd_present_last_source_shape;
    uint32_t cdd_present_last_destination_shape;
    uint32_t cdd_present_last_num_src_allocations;
    uint32_t cdd_present_last_num_dst_allocations;
    uint32_t cdd_present_last_subrect_count;
    uint32_t cdd_present_last_multipass_offset;
    /* Make v39's implicit 8-byte-alignment tail explicit so v40 begins at
     * the old sizeof boundary rather than consuming prefix padding. */
    uint32_t reserved_v39_tail;
    /* v40: last CDD executor decision before Present maps internal failures
     * to STATUS_GRAPHICS_CANNOTCOLORCONVERT.  State masks retain each raw
     * allocation property, while the resolver statuses distinguish metadata
     * rejection from absence or ambiguity in the complete aperture ledger. */
    uint32_t cdd_present_execute_stage;
    int32_t cdd_present_execute_raw_status;
    uint32_t cdd_present_execute_source_state;
    uint32_t cdd_present_execute_destination_state;
    uint32_t cdd_present_execute_source_format;
    uint32_t cdd_present_execute_destination_format;
    uint32_t cdd_present_execute_source_width;
    uint32_t cdd_present_execute_source_height;
    uint32_t cdd_present_execute_destination_width;
    uint32_t cdd_present_execute_destination_height;
    int32_t cdd_present_execute_source_rect_width;
    int32_t cdd_present_execute_source_rect_height;
    int32_t cdd_present_execute_destination_rect_width;
    int32_t cdd_present_execute_destination_rect_height;
    int32_t cdd_present_execute_source_resolve_status;
    int32_t cdd_present_execute_destination_resolve_status;
    /* v41: SetVidPnSourceAddress -> PASSIVE direct-scanout bridge.  The three
     * generations prove publication, FIFO consumption, and exact completion
     * independently.  GetOrMap and MapScanout each retain their own attempt,
     * last raw status, and last stage so a pre-call allocation-ledger failure
     * cannot be mistaken for a DCP/DART map failure. */
    uint32_t display_flip_generation_low;
    uint32_t display_flip_generation_high;
    uint32_t display_flip_dequeued_generation_low;
    uint32_t display_flip_dequeued_generation_high;
    uint32_t display_flip_completed_generation_low;
    uint32_t display_flip_completed_generation_high;
    int32_t display_flip_last_status;
    uint32_t display_get_or_map_attempts;
    int32_t display_get_or_map_last_status;
    uint32_t display_get_or_map_last_stage;
    uint32_t display_map_scanout_attempts;
    int32_t display_map_scanout_last_status;
    uint32_t display_map_scanout_last_stage;
    uint32_t reserved_v41_tail;
    /* v42: exact terminal compatibility-copy source and failure boundary.
     * This fallback completes an accepted display generation when DCP rejects
     * A408; page/state identify a broken stable-backing invariant without
     * requiring another held-kernel structure walk. */
    uint32_t display_compatibility_copy_attempts;
    uint32_t display_compatibility_copy_successes;
    uint32_t display_compatibility_copy_last_stage;
    int32_t display_compatibility_copy_last_status;
    int32_t display_compatibility_copy_last_page_index;
    uint32_t display_compatibility_copy_last_page_state;
    uint32_t display_compatibility_copy_last_source;
    uint32_t display_compatibility_copy_last_length;
    /* v43: complete per-context SetRootPageTable resolver/adoption result. */
    uint32_t set_root_calls;
    uint32_t set_root_successes;
    uint32_t set_root_failures;
    uint32_t set_root_last_stage;
    uint32_t set_root_last_detail;
    uint32_t set_root_context_low;
    uint32_t set_root_context_high;
    uint32_t set_root_segment_id;
    uint32_t set_root_offset_low;
    uint32_t set_root_offset_high;
    uint32_t set_root_num_entries;
    uint32_t set_root_vm_id;
    uint32_t set_root_process_low;
    uint32_t set_root_process_high;
    uint32_t set_root_desired_low;
    uint32_t set_root_desired_high;
    uint32_t set_root_current_low;
    uint32_t set_root_current_high;
    uint32_t set_root_resolved_low;
    uint32_t set_root_resolved_high;
    uint32_t set_root_historical_match;
    int32_t set_root_backend_result;
    int32_t set_root_platform_status;
    int32_t set_root_mapper_status;
    /* v44: wrapper family and exact owning device identity. */
    uint32_t set_root_context_kind;
    uint32_t set_root_device_low;
    uint32_t set_root_device_high;
    uint32_t set_root_device_flags;
    /* v45: the display-aperture ledger's shape for the CDD blit source, the
     * exact per-page predicate that refused its shadow fallback, and whether
     * DxgkDdiPatch is reached at all.  Between them these separate "VidMm
     * never mapped it", "it is mapped in chunks we refused", "its shadow
     * backing is incomplete" and "the resident executor is unreachable" --
     * four states a bare STATUS_NOT_FOUND cannot tell apart. */
    uint32_t cdd_source_resolve_allocation_pages;
    uint32_t cdd_source_resolve_mapping_matches;
    uint32_t cdd_source_resolve_mapped_pages;
    uint32_t cdd_source_resolve_base_found;
    uint32_t cdd_source_resolve_base_offset_pages;
    uint32_t cdd_source_resolve_base_page_count;
    uint32_t cdd_source_resolve_contiguous_pages;
    uint32_t cdd_source_resolve_reject_partial;
    uint32_t cdd_source_resolve_reject_align;
    uint32_t cdd_source_resolve_reject_discontiguous;
    int32_t cdd_fallback_fail_page_index;
    uint32_t cdd_fallback_fail_predicate;
    uint32_t cdd_fallback_fail_record_state;
    uint32_t cdd_patch_call_count;
    uint32_t cdd_patch_paging_count;
    uint32_t cdd_patch_record_null_count;
    uint32_t cdd_patch_reject_count;
    uint32_t cdd_patch_promoted_count;
    uint32_t cdd_patch_last_patch_list_length;
    uint32_t reserved_v45_tail;
    /* v46: the GPU-VA source route.  A CDD blit source under a
     * NoPatchingRequired context is in no segment at all, so
     * AllocationVirtualAddress is the only handle on it; a zero here means
     * dxgkrnl gave us nothing and no copy is possible by any route. */
    uint32_t cdd_source_va_low;
    uint32_t cdd_source_va_high;
    uint32_t cdd_destination_va_low;
    uint32_t cdd_destination_va_high;
    uint32_t cdd_va_copy_attempts;
    uint32_t cdd_va_copy_successes;
    int32_t cdd_va_copy_last_status;
    uint32_t cdd_va_copy_failure_va_low;
    uint32_t cdd_va_copy_failure_va_high;
    uint32_t reserved_v46_tail;
    uint32_t cdd_source_pitch;
    uint32_t cdd_destination_pitch;
    /* v49: does an AIC line reach this driver at all? Counted before every
     * guard, so a zero is proof of non-delivery rather than of a filter. */
    uint32_t isr_entries;
    uint32_t isr_claims;
    uint32_t isr_display_claims;
    uint32_t isr_mailbox_messages;
    /* v47: what the copied source bytes actually contained. */
    uint32_t cdd_va_copy_byte_or;
    uint32_t cdd_va_copy_nonzero_pages;
    uint32_t cdd_va_copy_pages_copied;
    uint32_t cdd_va_copy_first_nonzero_offset;
    /* v50: DCP client mode.  display_dcp_client_mode is the registry knob as
     * read at StartDevice (0 iboot / 1 iomfb -- AppleDisplayDcpClientMode);
     * display_iomfb_client_open reports whether the A401 -> first_client_open
     * -> is_main_display chain fully succeeded, i.e. whether dcpep D589
     * delivery is even possible. Mode=1 open=0 alongside no completion source
     * is the fail-safe CPU-copy fallback signature. */
    uint32_t display_dcp_client_mode;
    uint32_t display_iomfb_client_open;
    /* v51: scanout-donor adoption (AGXW_ALLOC_SCANOUT_DONOR /
     * AGXW_ALLOC_ADOPT_EXISTING) plus a bounded sample of the bytes the
     * display transport is actually scanning out.  The sample is taken at
     * QUERY time from the physical pages latched by the most recent
     * successful display page-reference, so `scanout_sample_byte_or != 0`
     * is direct evidence that the panel's source memory holds pixels --
     * measured at the exact pages DCP maps, not at any allocation's own
     * backing.  adopt_last_failure_reason is enum agxw_adopt_failure_reason. */
    uint32_t adopt_donor_latch_count;
    uint32_t adopt_donor_latch_overwrites;
    uint32_t adopt_success_count;
    uint32_t adopt_failure_count;
    uint32_t adopt_last_failure_reason;
    uint32_t adopt_active_count;
    uint32_t adopt_severed_count;
    uint32_t adopt_display_references;
    uint32_t adopt_display_reference_failures;
    uint32_t adopt_cdd_touch_count;
    int32_t scanout_sample_status;
    uint32_t scanout_sample_pages;
    uint32_t scanout_sample_nonzero_pages;
    uint32_t scanout_sample_byte_or;
    uint32_t scanout_sample_adopted;
    uint32_t scanout_sample_generation;
    /* v52: exact AGBP admission pressure.  Zone triples are used/free/largest
     * contiguous free run in native 16-KiB pages, sampled under DeviceLock.
     * The CreateAllocation latch records only failures; requested_size is the
     * unrounded UMD request and cache_class is the enum above. */
    uint32_t backing_pool_lease_count;
    uint32_t backing_pool_leased_pages;
    uint32_t backing_pool_high_water_pages;
    uint32_t backing_pool_lease_failures;
    uint32_t backing_pool_cached_used_pages;
    uint32_t backing_pool_cached_free_pages;
    uint32_t backing_pool_cached_largest_free_run;
    uint32_t backing_pool_noncached_used_pages;
    uint32_t backing_pool_noncached_free_pages;
    uint32_t backing_pool_noncached_largest_free_run;
    uint32_t create_allocation_failure_count;
    uint32_t create_allocation_failure_stage;
    int32_t create_allocation_failure_status;
    uint32_t create_allocation_failure_requested_size_low;
    uint32_t create_allocation_failure_requested_size_high;
    uint32_t create_allocation_failure_cache_class;
    /* v53: DestroyAllocation refusals.  dxgkrnl never retries a failed
     * DxgkDdiDestroyAllocation, so every refusal here is a permanent backing-
     * pool lease leak -- the pool then fills and CreateAllocation starts
     * answering D3DERR_OUTOFVIDEOMEMORY on a machine with free memory.
     * destroy_allocation_deferred counts allocations that were retired
     * asynchronously instead of refused. */
    uint32_t destroy_allocation_busy_count;
    uint32_t destroy_allocation_deferred_count;
    uint32_t destroy_allocation_pending_count;
    uint32_t destroy_allocation_reaped_count;
    /* v54: what the CDD blit actually READ.  The destination scanout buffer
     * being all zeros does not say whether dxgkrnl handed us a black frame or
     * whether we read the wrong pages -- these say which.  byte_or accumulates
     * sampled source bytes across every copy; nonzero_chunks counts chunks
     * whose sample was not all zero. */
    uint32_t cdd_copy_source_byte_or;
    uint32_t cdd_copy_source_nonzero_chunks;
    uint32_t cdd_copy_source_chunks;
    /* DXGKARG_CREATEALLOCATION.Flags.Value as the KMD received it, latched on
     * the most recent PRIMARY create.  Bit 0 is Resource: dxgkrnl only mints
     * the KM resource (and with it any shareable identity) when it sets that,
     * so this says whether a hkmresource=0 came from the runtime or from us. */
    uint32_t create_allocation_last_ddi_flags;
    /* v55: display-flip poison. Once poisoned every flip and the vsync control
     * refuse, so the VidPn source is never shown again and the compositor
     * never presents -- a black desktop with no other error anywhere. reason
     * is AGXW_FLIP_POISON_* and names the site that fired. */
    /* v56: reclamation accounting -- calls received vs allocations actually
     * retired. Distinguishes "dxgkrnl never asked" from "we did not free". */
    uint32_t destroy_allocation_calls;
    uint32_t destroy_allocation_freed;
    uint32_t display_flip_poisoned;
    uint32_t display_flip_poison_reason;
    /* v57: the FLIP present path DWM actually uses. It was entirely
     * uninstrumented, so "the compositor never presented" and "we refused
     * every present" were indistinguishable. reject_reason is
     * AGXW_FLIP_REJECT_* and names the gate. */
    uint32_t flip_present_entry;
    uint32_t flip_present_ready;
    uint32_t flip_present_reject;
    uint32_t flip_present_reject_reason;
    /* v58: per-MessageNumber ISR entry counts. An interrupt storm (25k/s,
     * nothing claimed) is invisible without knowing which source fires. */
    uint32_t isr_message_counts[8];
    uint32_t isr_last_message;
    uint32_t isr_unclaimed_entries;
    /* v59: which mailbox-drain gate made the ISR abdicate (bitmask). */
    uint32_t isr_last_gate_mask;
    uint32_t isr_gated_entries;
    /* v60: which site poisoned completion / cleared FirmwareBooted. */
    uint32_t completion_poison_site;
    uint32_t completion_poison_status;
    /* v61: submissions the scheduler rejected, and what still pins a queue at
     * DestroyContext.  Only the LAST submit failure was recorded before, so a
     * single late failure and a permanently failing submit path looked the
     * same -- and the desktop being blank while presents are counted is
     * exactly what a failing submit path produces.  The first failure is
     * latched separately from the last because the first one explains the
     * cause and every later one is usually its consequence.
     *
     * queue_destroy_* are the three things ntasi_agx_queue_can_destroy() can
     * refuse on, sampled at the most recent stage-3 refusal.  A queue with
     * live_records != 0 is one whose outcomes were never taken; pending
     * commands/events mean firmware work that never retired. */
    uint32_t submit_ddi_failure_count;
    uint32_t submit_ddi_first_failure_stage;
    int32_t submit_ddi_first_failure_status;
    uint32_t submit_ddi_last_success_entry;
    uint32_t queue_destroy_live_records;
    uint32_t queue_destroy_prepared_record;
    uint32_t queue_destroy_pending_commands;
    uint32_t queue_destroy_pending_events;
    /* v62: the GPU VA whose UAT walk failed while validating a submission's
     * declared read/write set.  STATUS_CONFLICTING_ADDRESSES from those walks
     * means the packet named a range that is not mapped in this VM -- the
     * submission is rejected and the frame is silently lost, with nothing
     * anywhere naming the address.  site is AGXW_SUBMIT_WALK_SITE_*. */
    uint32_t submit_walk_fail_site;
    uint32_t submit_walk_fail_vm;
    uint32_t submit_walk_fail_va_low;
    uint32_t submit_walk_fail_va_high;
    uint32_t submit_advisory_unmapped_count;
    /* v63: WHICH predicate refused a CreateAllocation at stage ENTRY.
     * ENTRY has several distinct STATUS_INVALID_PARAMETER returns and the
     * stage alone cannot tell them apart -- yet they have opposite
     * diagnoses: bad arguments from the runtime vs an adapter that has gone
     * unusable underneath it. Bitmask of AGXW_CREATE_ALLOCATION_ENTRY_*. */
    uint32_t create_allocation_entry_reason;
    /* v63: the firmware retirement itself. mailbox_poisoned was never
     * exposed, so "poison=0" read as healthy while the mailbox path had
     * already taken the firmware down. first_site is the __LINE__ of the
     * first code path that cleared FirmwareBooted. */
    uint32_t mailbox_poisoned;
    uint32_t mailbox_overflow;
    uint32_t firmware_down_first_site;
    uint32_t firmware_down_count;
    /* Drains deferred because the event channel was not published yet. */
    uint32_t completion_drain_not_ready_count;
    uint32_t completion_drain_not_ready_streak;
    int32_t mailbox_drain_fail_status;
    /* v64: multi-plane overlay. mpo_set_address_count > 0 is the proof that
     * DWM stopped blt-presenting and started flipping. */
    uint32_t mpo_check_count;
    uint32_t mpo_check_supported_count;
    uint32_t mpo_check_last_reject;
    uint32_t mpo_set_address_count;
    /* v65: flips queued to re-present the primary after a blt present. */
    uint32_t display_blt_flip_queued;
    uint32_t display_blt_flip_no_slot;
    uint32_t display_blt_flip_refused;
    uint32_t reserved_v65_tail;
    /* v66: WHY the display fallback copy delivers stale bytes.
     *
     * That copy reads an AGBP mirror of the allocation, and the mirror is
     * only filled at MapScanout time or on a flip cache-hit -- neither of
     * which happens for the buffers a compositor rotates through once DCP
     * stops retiring scanout surfaces.  Refreshing each page from the live
     * VidMm alias first was measured NOT to change the panel, which leaves
     * exactly two possibilities, and these fields separate them:
     *
     *  - alias_refresh_skipped_dirty > 0 with alias_byte_or != 0: the source
     *    holds pixels and the gpu_dirty guard is what withholds them.
     *  - alias_byte_or == 0 across alias_pages_sampled: the allocation the
     *    display is copying simply never receives the compositor's output,
     *    and no amount of refreshing it will ever produce a frame.
     *
     * The sample is bounded to a few words per page, taken at copy time. */
    uint32_t alias_byte_or;
    uint32_t alias_pages_sampled;
    uint32_t alias_pages_nonzero;
    uint32_t alias_refresh_ok;
    uint32_t alias_refresh_skipped_dirty;
    uint32_t alias_refresh_failed;
    uint32_t alias_mirror_byte_or;
    uint32_t reserved_v66_tail;
    /* Identity of the allocation the last flip named. */
    uint32_t flip_alloc_width;
    uint32_t flip_alloc_height;
    uint32_t flip_alloc_format;
    uint32_t flip_alloc_size_low;
    uint32_t flip_alloc_size_high;
    uint32_t flip_alloc_shadow_pages;
    /* Which memory the mapped scanout surface is built from, and how often the
     * fallback backing is resynced.  This decides whether the CDD blit writes
     * the pages DCP actually scans: an aperture-direct surface is scanned at
     * the pages the blit already writes, while a fallback-backed surface is
     * scanned at AGBP backing the per-row blit never touches -- which shows as
     * a black panel with every counter green. */
    uint32_t display_scanout_fallback_backed;
    uint32_t display_fallback_resync_count;
    uint32_t display_fallback_resync_failures;
    uint32_t display_compat_copy_skipped;
    /* Which VMs can translate the CDD blit's source VA and which of those hold
     * non-zero bytes.  The blit resolves its source purely by GPU VA in the
     * presenting context's VM (the GDI submission carries no patch list), and
     * that read succeeds while returning zeros -- the signature of a valid VA
     * resolved in the wrong address space.  content_mask names the VM that
     * actually holds the composed pixels, or proves no VM does. */
    uint32_t cdd_vm_translate_mask;
    uint32_t cdd_vm_content_mask;
    uint32_t cdd_vm_used;
    uint32_t reserved_v68_tail;
    /* v69: where a backing lease actually came from.  The carveout is no
     * longer the only source -- a cached request may spill into the noncached
     * half, or be served from chunked contiguous system memory -- so "leased
     * pages" alone can no longer explain a refusal.  Without these an
     * allocator failure and an allocator that never engaged look identical. */
    uint32_t backing_pool_elastic_pages;
    uint32_t backing_pool_elastic_failures;
    uint32_t backing_pool_cached_spill_count;
    uint32_t reserved_v69_tail;
    /* AgxwMemorySourceAliasMapLocked returns NULL for two very different
     * reasons and they demand opposite fixes: the page genuinely has no alias
     * (shadow incomplete) versus its reserved scratch window is already in use
     * (slot contention -- a serialisation problem). 0.1.544's copy failures
     * were attributed to the first without ruling out the second. */
    uint32_t alias_map_null_no_mdl;
    uint32_t alias_map_null_slot_busy;
    /* Which guard in AgxwCddCopyFallbackRowLocked refused. The alias map was
     * cleared as the cause (both counters above read 0 while the copy still
     * failed 5 of 12 presents), so the refusal is one of its own two early
     * returns. Counting them separately avoids a fourth guess. */
    uint32_t cdd_fallback_row_bad_param;
    uint32_t cdd_fallback_row_bad_address;
    /* The reserved-mapping call itself failing was the LAST uninstrumented
     * NULL path and turned out to be the cause of the 0xC000009A presents.
     * Widening the reservation by PAGE_SIZE cut those failures 49% -> 22%, so
     * count what is left AND record the MDL geometry at the failure: if
     * ByteCount exceeds one UAT page the window is still too small, and by
     * exactly how much. */
    uint32_t alias_map_null_map_failed;
    uint32_t alias_map_fail_byte_count;
    uint32_t alias_map_fail_byte_offset;
    uint32_t reserved_v72_tail;

    /* v73: cross-generation scanout coverage.
     *
     * The v51 scanout sampler latched 64 physical pages spread evenly across
     * the display transport's reference list and OR'd the first 4 KiB of
     * each.  Both halves of that are too narrow to support the conclusion it
     * was used for.  The references are 16 KiB UAT pages, so reading
     * PAGE_SIZE covers a QUARTER of each; 64 of ~1500 pages is another 4%.
     * Net coverage of a 3024x1964 BGRA primary is ~1%.
     *
     * That only became visible once the CDD source probe proved the
     * compositor's content is SPARSE within a chunk: a 256-byte stride over
     * the same buffer that a full byte-OR reported as 0xff / 2150 of 4096
     * pages non-zero read back a flat 0x00.  A 1% sample of sparse content
     * reading zero says nothing about whether the primary carries pixels,
     * yet "SCANOUT_CONTENT byte_or=0x00" is exactly what every black-desktop
     * conclusion in this investigation was resting on.
     *
     * So: read the FULL UAT page (4x), rotate the latch phase by generation
     * so successive presents walk different slices, and accumulate here.
     * `scanout_accum_generations` is how many distinct latches have folded
     * in -- once it exceeds the stride, the union has covered the whole
     * surface and only THEN does a zero `scanout_accum_byte_or` mean the
     * scanned-out primary is genuinely black. */
    uint32_t scanout_accum_byte_or;
    uint32_t scanout_accum_nonzero_pages;
    uint32_t scanout_accum_pages;
    uint32_t scanout_accum_generations;

    /* v74: WHERE the content is.  63 of 1450 pages non-zero is a steady state,
     * not a partially written frame -- it holds while presents complete
     * 56/56 -- so the question is which 63.  A contiguous run at page 0 is the
     * top ~85 rows; a run at the tail is the taskbar band.  Without this the
     * page COUNT alone cannot distinguish "one strip composited" from
     * "content scattered everywhere but mostly black". */
    /* v75: physical address of the firmware's fw_status page.
     *
     * The GPU stall is invisible to every failure detector on both sides --
     * FAULT_INFO=0, firmware halted=0, and zero driver-side overflows,
     * refusals or timeouts -- so the only remaining question is whether the
     * FIRMWARE is still making progress. Answering that means reading
     * fw_status while the adapter is wedged, and once wedged the diagnostics
     * probe cannot answer.
     *
     * Publishing the physical address lets the m1n1 hypervisor read the page
     * directly (`abg hv eval` -> p.read*) while Windows is still running,
     * which is possible now that a wedge no longer bugchecks. 0 when the
     * initdata graph is not published. */
    uint64_t firmware_status_physical;

    /* Why firmware_status_physical is 0, so a zero is never ambiguous:
     *   0 published OK              5 Backing.Mdl NULL
     *   1 !InitdataGraphReady       6 Backing.CpuAddress NULL
     *   2 !InitdataPublished        7 Backing.Size too small
     *   3 alloc count too small     8 MmGetMdlPfnArray returned NULL
     *   4 !PrimaryMapped
     * Two blind attempts at this address published 0 with no way to tell
     * which guard refused; do not repeat that. */
    uint32_t firmware_status_physical_reason;

    /* v77: KICKFW doorbell telemetry.
     *
     * There was NO telemetry on the doorbell path at all, which is how a
     * dropped kick could hide through an entire investigation. The only
     * KICKFW send (AgxwQueueSubmissionOperationSend) uses poll_limit = 1, so
     * a momentarily full ASC inbox drops the kick -- and a firmware that is
     * never kicked sits idle, unfaulted and unhalted, with no error counter
     * moving anywhere. That is exactly the observed wedge.
     *
     * attempts counts every KICKFW send; timeouts counts the single-poll
     * exhaustion specifically; failures counts other transport errors; and
     * not_ready counts refusals by the precondition gate. If a wedge shows
     * timeouts > 0 with no corresponding submission failure, the kick was
     * dropped silently and that is the bug. */
    uint32_t kick_send_attempts;
    uint32_t kick_send_timeouts;
    uint32_t kick_send_failures;
    uint32_t kick_send_not_ready;
    uint32_t reserved_v77_tail;

    uint32_t scanout_first_nonzero_page;
    uint32_t scanout_last_nonzero_page;
    uint32_t scanout_longest_run_pages;
    uint32_t reserved_v74_tail;

    /* v78: make a failed TDR render capture attributable.
     *
     * Every one of the four render_tdr_fragment_*_copy_status values came
     * back -2 (ERR_RANGE), and that code was returned from two unrelated
     * places: the bounds/quiesce gate, and "no retained published binding
     * covers this DVA" after the search.  The second now returns
     * AGXW_DMA_COPY_ERR_NOT_RETAINED (-7) instead, and these fields say what
     * the capture aimed at and how much ledger existed to aim into:
     *
     *   status -2, count > 0  -> the DVA really is out of bounds
     *   status -7, count == 0 -> the ledger was abandoned before the capture
     *   status -7, count > 0  -> live ledger, and this DVA is not in it
     *
     * render_fragment_work_dva_* is deliberately NOT the same value: that one
     * tracks the most recent render and keeps being overwritten after the
     * capture runs, so it cannot answer what the capture used. */
    uint32_t render_tdr_fragment_work_dva_low;
    uint32_t render_tdr_fragment_work_dva_high;
    uint32_t render_tdr_retained_backing_count;

    /* Shape of the CDD source-shadow provisioning gap.
     *
     * cdd_fallback_fail_page_index is only the FIRST page that failed the
     * readiness scan, and on its own it cannot distinguish a few stragglers
     * from a surface that is provisioned only at the top.  Measured
     * 2026-08-18 the first bad page walked 128 -> 766 of 5808 as invariants
     * were relaxed -- always a contiguous prefix.  766/5808 is ~259 of 1964
     * rows, which is exactly what a vertically cut-off desktop looks like.
     *
     * like_count is how many pages share that same failure and last_page is
     * the highest one, so a contiguous tail (last == scanned - 1 and
     * like_count == scanned - first) is distinguishable from scattered
     * damage.  Zero like_count means the failing predicate needed the
     * physical/lookup walk and was not re-evaluated rather than that no other
     * page failed. */
    uint32_t cdd_fallback_fail_like_count;
    uint32_t cdd_fallback_fail_last_page;
    uint32_t cdd_fallback_scanned_pages;
    uint32_t reserved_v78_tail;

    /* UAT PPL handoff, as the FIRMWARE left it.
     *
     * The handoff page is the second AP<->GPU coherency mechanism after TLB
     * maintenance: a Dekker lock plus 65 flush slots (contexts 0..63 and 0x40
     * for the ASC itself).  Apple's protocol for safely unmapping GPU memory
     * is remap-shared -> TLBI -> prepare_cacheflush -> FWCtl request -> wait
     * -> unmap -> TLBI -> complete_cacheflush.  This driver performs only the
     * TLBI step; it zeroes the flush slots at init and never uses them, and it
     * publishes an FWCtl ring to firmware that it never writes to.
     *
     * These fields do not fix that.  They answer the prerequisite question --
     * is the firmware's half of the handoff even live, and has it left a slot
     * mid-transaction?  magic_fw_ok is the firmware's PPL readiness stamp.  A
     * flush slot stuck at state 1 means firmware was asked to flush and never
     * finished; stuck at 2 means it finished and the AP never acknowledged,
     * which would leave firmware waiting on us. */
    uint32_t uat_handoff_magic_fw_ok;
    uint32_t uat_handoff_cur_slot;
    uint32_t uat_handoff_flush_pending_count;
    uint32_t uat_handoff_flush_first_index;
    uint32_t uat_handoff_flush_first_state;

    /* v79: what dxgkrnl was still waiting on when it declared the timeout,
     * sampled at ResetFromTimeout ENTRY.
     *
     * Every other TDR capture in this structure runs after the ledger has
     * been abandoned, which is why render_tdr_retained_backing_count reads 0
     * and all four range copies return NOT_RETAINED regardless of what was
     * pending.  A fence owner counts as outstanding once it is published (so
     * firmware can reach it) and its completion has not been reported to the
     * scheduler.  oldest_* names the smallest live token, i.e. the oldest
     * unretired submission -- the one a 2s timeout is about.
     *
     * outstanding == 0 would mean dxgkrnl timed out with nothing published,
     * which points at the paging/preemption path rather than at a stuck
     * render. */
    uint32_t tdr_fence_census_outstanding;
    uint32_t tdr_fence_census_notify_in_progress;
    uint32_t tdr_fence_census_oldest_slot;
    uint32_t tdr_fence_census_oldest_fence;
    uint32_t tdr_fence_census_oldest_queue;
    uint32_t tdr_fence_census_oldest_token_low;
    uint32_t tdr_fence_census_oldest_token_high;
    uint32_t reserved_v79_tail;

    /* v80: the legacy (paging/present) scheduler-notification ring.
     *
     * Paging fences are reported to dxgkrnl through this ring, not through the
     * completion store, so the v79 fence census cannot see them.  Measured
     * 2026-08-19 on an untouched boot: 137 submissions all notified, every GPU
     * work queue drained, tdr_fence_census_outstanding 0 -- and yet dxgkrnl
     * called ResetFromTimeout.  The registry VA counters named the culprit:
     * AgxwVaPkVirtLastFence 203 against last_completed_fence 202, i.e. a
     * paging packet was accepted and its fence never reported.
     *
     * refused counts enqueues dropped by the capacity or quiesce gate -- each
     * one is a fence dxgkrnl will wait the full TDR timeout for.  depth and
     * head_fence are sampled at ResetFromTimeout entry: a non-zero depth names
     * the exact fence still sitting unreported. */
    uint32_t legacy_notify_enqueued;
    uint32_t legacy_notify_refused;
    uint32_t tdr_legacy_notify_depth;
    uint32_t tdr_legacy_notify_head_fence;

    /* v81: the non-DMA completion paths dxgkrnl can wait on.
     *
     * By v80 every DMA-side explanation was eliminated on an untouched boot:
     * 137 submissions all notified, every work queue drained, fence census
     * outstanding 0, legacy ring depth 0 with 0 refusals -- and dxgkrnl still
     * called ResetFromTimeout.  What remains is preemption, which is reported
     * through its own ring, and the query DDIs dxgkrnl uses to decide.
     *
     * AgxwPreemptCommand must answer SUCCESS even when it cannot enqueue
     * (an error return is VIDEO_SCHEDULER_INTERNAL_ERROR), so a refusal is a
     * silent promise never to report DMA_PREEMPTED.  preempt_enqueue_refused
     * nonzero is therefore a self-inflicted timeout.  query_engine_status_count
     * zero would mean dxgkrnl never asked whether the engine was responsive,
     * i.e. the timeout did not come through the engine-hang path at all. */
    uint32_t preempt_command_count;
    uint32_t preempt_last_fence;
    uint32_t preempt_enqueue_refused;
    uint32_t tdr_preempt_depth;
    uint32_t tdr_preempt_head_fence;
    uint32_t query_engine_status_count;
    uint32_t query_engine_status_last_responsive;
    uint32_t reserved_v81_tail;

    /* v82: faults this driver REPORTED to dxgkrnl.
     *
     * Reporting DXGK_INTERRUPT_DMA_FAULTED obliges dxgkrnl to TDR the adapter,
     * so a fault we report is a TDR we caused.  completion_notify_succeeded /
     * _fault are last-wins and both read "success" by the time the blob is
     * persisted, which hides exactly this.  A nonzero count here with
     * query_engine_status_count == 0 (dxgkrnl never asked whether the engine
     * was responsive) means the timeout was self-inflicted, not a GPU hang. */
    uint32_t completion_fault_reports;
    uint32_t completion_first_fault_fence;
    uint32_t completion_first_fault_reason;
    uint32_t reserved_v82_tail;

    /* v83: packet shapes this driver did not recognise.
     *
     * Each of these used to be reported to dxgkrnl as DXGK_INTERRUPT_DMA_FAULTED
     * -- a mandatory adapter reset for "these flags are not the combination I
     * expected".  They are now completed and counted.  A rising count with
     * completion_fault_reports staying 0 is the fix working: dxgkrnl keeps
     * sending shapes this driver does not model, and the desktop survives. */
    uint32_t paging_unexpected_node_count;
    uint32_t paging_unexpected_node_last;
    uint32_t paging_unexpected_engine_last;
    uint32_t legacy_unexpected_shape_count;
    uint32_t legacy_unexpected_shape_flags;
    uint32_t legacy_unexpected_shape_fence;

    /* v84: resubmissions, and the two remaining deliberate fault sites.
     *
     * dxgkrnl resubmits a preempted DMA buffer with Flags.Resubmission, and
     * this driver used to answer that with DXGK_INTERRUPT_DMA_FAULTED -- a
     * mandatory adapter reset for an ordinary scheduler packet.  Nonpaging
     * resubmissions are now executed and counted (the ABI field name is
     * retained).  write_set_fault and gate_fault are the two
     * fail-closed sites that legitimately still report a fault, kept separate
     * so completion_fault_reports stays attributable. */
    uint32_t resubmission_completed_count;
    uint32_t resubmission_last_fence;
    uint32_t write_set_fault_count;
    uint32_t gate_fault_count;
    /* v85: the UMD private flags on the incomplete-write-set packet, so the
     * UMD-side fix is aimed at the right bit rather than guessed. */
    uint32_t write_set_fault_last_flags;
    uint32_t reserved_v85_tail;

    /* v86: DxgkDdiSetVidPnSourceVisibility census.
     *
     * A composing desktop that never presents is explained by dxgkrnl holding
     * the source hidden -- it then never asks the driver to present at all.
     * Measured 2026-08-19 with a live desktop (DWM, explorer, notepad all
     * running): presents 1/1, DxgkDdiPresent never entered, MPO never checked,
     * scanout byte_or 0x00 over all 1450 pages.  last == 0 with off_count
     * greatly exceeding on_count is the hidden-source signature. */
    uint32_t vidpn_visibility_on_count;
    uint32_t vidpn_visibility_off_count;
    uint32_t vidpn_visibility_last;
    uint32_t vidpn_visibility_last_source;

    /* v87: the vsync-driven refresh of a fallback-backed scanout surface.
     * bail is 0 when it queued, 1 when the surface is not fallback-backed,
     * 3 when no allocation has been captured, 4 when no address is displayed,
     * 5 when a refresh is still outstanding, 6 when the resync is compiled off.
     * 6 is the shipping value: see AGXW_DISPLAY_RESYNC_ENABLED for why running
     * it livelocked the guest under AgxwMemoryLock. */
    uint32_t display_resync_flip_queued;
    uint32_t display_resync_bail_reason;

    /* v88: which diagnostics level this adapter is actually running, so any
     * dump is self-describing.  AGXW_DIAG_LEVEL_FULL (2) means every capture
     * field below is a live measurement; anything lower means the expensive
     * capture family was gated off and its fields read AGXW_DIAG_NOT_CAPTURED
     * rather than zero.  Never read a submit/render capture field without
     * reading this one first. */
    uint32_t diagnostics_level;
    uint32_t reserved_v88_tail;

    /* v89: WDDM 2.1 BASE-revision MPO reachability.
     *
     * The adapter reports DXGKDDI_INTERFACE_VERSION 0x6003 and
     * SupportMultiPlaneOverlay, but until v89 only the Support2/Overlay2 and
     * Support3/Overlay3 DDI revisions were registered, and mpo_check_count
     * stayed 0 on every boot -- no revision was ever consulted, and every DWM
     * present arrived as a CDD blt.  v89 registers the base revision
     * (DxgkDdiCheckMultiPlaneOverlaySupport /
     * DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay), the pair a 0x6003
     * table exposes to dxgkrnl, and counts it SEPARATELY from the shared v64
     * counters so one boot answers which revision the OS actually calls:
     *   mpo_check21_count > 0        -- the 2.1 flip gate is being consulted;
     *   mpo_set_address21_count > 0  -- DWM is flipping through the 2.1 DDI
     *                                   (zero-copy scanout of the flipped
     *                                   allocation's own backing pages);
     *   both 0 with mpo_check_count 0 -- the OS never asked, the blt decision
     *                                   is made from caps alone and lives
     *                                   further up.
     * display_scanout_stride is the byte pitch most recently handed to
     * DCP MapScanout for the mapped scanout surface -- the pitch the panel is
     * actually scanning, as opposed to the 12096 (=width*4) the adopted-
     * scanout contract would require or the 12160 AIL alignment produces. */
    uint32_t mpo_check21_count;
    uint32_t mpo_set_address21_count;
    uint32_t display_scanout_stride;
    /* v101 reuses the reserved word without changing the escape ABI: exact
     * MPO3 PresentId completions successfully notified to dxgkrnl. */
    uint32_t reserved_v89_tail;

    /* v90: MPO policy history + display interrupt-control evidence.
     *
     * mpo_flip_policy retains the old AgxwMpoAllowFlip registry snapshot for
     * ABI/forensics compatibility. v101 no longer gates on it: exact type-7
     * and type-10 retirement makes the one-plane path safe by construction.
     * The control_interrupt fields record what dxgkrnl last asked of
     * DxgkDdiControlInterrupt so a boot that goes globally idle shows whether
     * the one synthesized vsync source was disarmed before the silence:
     *   control_interrupt_last_type / last_enable -- the most recent request;
     *   control_interrupt_refused_count -- requests for types this driver
     *     answers STATUS_NOT_IMPLEMENTED (the MPO vsync type lands here);
     *   control_interrupt_vsync_disable_count -- CRTC_VSYNC disables, each of
     *     which cancels the only vsync timer. */
    uint32_t mpo_flip_policy;
    uint32_t control_interrupt_last_type;
    uint32_t control_interrupt_last_enable;
    uint32_t control_interrupt_refused_count;
    uint32_t control_interrupt_vsync_disable_count;
    /* v101: failed attempts to publish an MPO3 PresentId completion. */
    uint32_t reserved_v90_tail;

    /* v91: the LIVE panel-source identity plus CDD alias-map failure locus.
     *
     * scanout_base_low/high is the physical address of retained scanout page
     * zero -- the first page of the exact reference list the display
     * transport was given, re-read at every query, NOT the pre-DCP-takeover
     * boot framebuffer.  scanout_base_pages is the retained page count
     * (16 KiB pages) and scanout_base_contiguous certifies the whole list is
     * one physical run, i.e. a linear read of pages*16KiB from base is the
     * true panel source.  All zero = nothing retained yet (no scanout surface
     * mapped).  Read display_scanout_stride (v89) for the row pitch.
     *
     * cdd_alias_map_fail_page / _site name WHERE the most recent
     * AgxwMemorySourceAliasMapLocked NULL happened on the CDD present path
     * (page index, AGXW_CDD_ALIAS_SITE_*; page 0xffffffff = never).  Pair
     * with the v72 cause counters (RESERVED_MAP / ALIAS_MAP_NULL) which say
     * WHY. */
    uint32_t scanout_base_low;
    uint32_t scanout_base_high;
    uint32_t scanout_base_pages;
    uint32_t scanout_base_contiguous;
    uint32_t cdd_alias_map_fail_page;
    uint32_t cdd_alias_map_fail_site;

    /* v92: CreateAllocation scanout-candidate census -- the KMD-side
     * fingerprint of the user-mode composition-surface EXPORT fix.
     *
     * DirectFlip of DWM's own composition surface (making that surface the
     * scanout buffer so the per-frame CPU copy disappears) requires the
     * surface to be created SHAREABLE: a resource-backed BO the honeykrisp
     * winsys can export as an NT/Win32 handle.  While the winsys refuses that
     * export, DWM's full-screen surfaces reach THIS kmd as plain VM-PRIVATE
     * creates, every count here stays flat, and the blt path is forced ABOVE
     * the driver where no adapter cap can change it.  When the export fix
     * lands, shareable full-screen creates start arriving and the census
     * moves:
     *   create_shareable_count          -- successful creates with SHAREABLE;
     *   create_scanout_candidate_count  -- SHAREABLE and full-screen-class
     *                                      (>= AGXW_SCANOUT_CANDIDATE_MIN_BYTES):
     *                                      the ONE number that goes 0 ->
     *                                      nonzero the first boot the export
     *                                      fix works;
     *   create_scanout_donor_count      -- SCANOUT_DONOR creates (noncached
     *                                      direct-scanout donors);
     *   create_adopt_content_count      -- primaries that consumed a donor
     *                                      latch (ADOPT_EXISTING);
     *   create_primary_count            -- PRIMARY creates (steady non-zero
     *                                      baseline proving the census live).
     * Read with FLIP_PRESENT and CDD_PRESENT this pins the refusing layer on
     * ONE boot:
     *   candidate 0, flip_present_entry 0, cdd_present climbing
     *       -> DWM's surface never became shareable: UMD export (or the
     *          runtime never offered flip-model) -- NOT the caps, NOT the kmd;
     *   candidate > 0, flip_present_entry 0
     *       -> shareable full-screen surfaces exist but the runtime still
     *          won't route a flip present -- eligibility above the kmd;
     *   flip_present_entry > 0
     *       -> a flip present reached the kmd; flip_present_reject_reason
     *          names any kmd-side refusal. */
    uint32_t create_shareable_count;
    uint32_t create_scanout_candidate_count;
    uint32_t create_scanout_donor_count;
    uint32_t create_adopt_content_count;
    uint32_t create_primary_count;
    uint32_t reserved_v92_tail;

    /* v93: the fourth AgxwMemorySourceAliasMapLocked NULL cause -- an alias
     * MDL that exists but was never bound (MDL_PAGES_LOCKED clear).  This was
     * the one uncounted branch, and 0.1.601 measured it live as THE
     * 0xC000009A cause (ALIAS_MAP_FAIL_AT page=468 site=4 while no_mdl,
     * slot_busy and map_failed all read 0): an ordinary allocation's shadow
     * records are bound only where VidMm's 4-KiB groups were fragmented at
     * UPDATE_PAGE_TABLE time, so a CDD source is typically bound for a
     * PREFIX and unbound past it.  With all four causes counted,
     * ALIAS_MAP_NULL + ALIAS_MAP_FAIL_AT now name every NULL completely. */
    uint32_t alias_map_null_unbound;
    uint32_t reserved_v93_tail;

    /* v94: the adoption-chain discriminators, appended at the TAIL.
     *
     * With the export fix live (v92 census: candidate > 0) the remaining
     * DirectFlip chain is: honeykrisp tags DWM's full-screen surface
     * AGXW_ALLOC_SCANOUT_DONOR -> the KMD latches it -> the Aurora D3D UMD
     * creates the runtime primary with AGXW_ALLOC_ADOPT_EXISTING -> the KMD
     * links them -> SetVidPnSourceAddress on the adopted primary scans the
     * donor's own noncached backing.  Zero copies, no cache sweep.
     *
     * The ATTEMPT counters are taken at CreateAllocation ENTRY, before any
     * validation, so a refused create still counts.  Against the v92 census
     * (successes) they pin the failing link on one boot:
     *   donor_attempts 0                      -> the winsys never emits the
     *                                            bit (UMD side, not KMD);
     *   donor_attempts > donor successes      -> the KMD refused a tagged
     *                                            donor; CREATE_ALLOCATION_
     *                                            FAILURE names stage/status
     *                                            (stage 6 cache_class 2 =
     *                                            noncached run unavailable);
     *   donor > 0, adopt_attempts 0           -> the D3D UMD never emits
     *                                            ADOPT_EXISTING on the
     *                                            primary;
     *   adopt_attempts > adopt successes      -> adoption refused; ADOPT
     *                                            failure_reason names why;
     *   adopt > 0, ADOPT_DISPLAY references 0 -> adopted primary exists but
     *                                            dxgkrnl never flipped to it
     *                                            (present routing, above the
     *                                            KMD).
     *
     * backing_pool_donor_reserve_pages is the compile-time donor reserve (the
     * noncached-zone tail the cached spill may not consume, in native 16 KiB
     * pages); backing_pool_spill_reserve_refusals counts spill requests that
     * found a run only inside the reserve and were routed to the elastic path
     * -- the reserve's measured cost, expected small. */
    uint32_t create_scanout_donor_attempts;
    uint32_t create_adopt_attempts;
    uint32_t backing_pool_donor_reserve_pages;
    uint32_t backing_pool_spill_reserve_refusals;

    /* v94 flip-retirement evidence: the CrtcVsync.PhysicalAddress cookie this
     * driver reports to dxgkrnl.  It must echo the PrimaryAddress supplied by
     * SetVidPnSourceAddress.  That value is zero for the GpuMmu primaries on
     * this adapter.  The DCP system-physical address is published separately
     * through SCANOUT_BASE and must never be substituted for this cookie. */
    uint32_t flip_reported_pa_low;
    uint32_t flip_reported_pa_high;

    /* v95: distinguish "DCP mapped the right BO but it stayed black" from
     * "the compositor rendered into a different BO".  The render snapshot is
     * latched only for a target at least as large as the active scanout and
     * within one 64-pixel alignment quantum, so later icon/glyph jobs cannot
     * overwrite the evidence.  reference_kind is the CURRENT mapped surface:
     * 0 aperture, 1 CPU-refreshable mirror, 2 direct allocation backing. */
    uint32_t display_scanout_reference_kind;
    uint32_t fullscreen_render_count;
    uint32_t fullscreen_render_generation;
    uint32_t fullscreen_render_width;
    uint32_t fullscreen_render_height;
    uint32_t fullscreen_render_target_dva_low;
    uint32_t fullscreen_render_target_dva_high;
    uint32_t fullscreen_render_target_pa_low;
    uint32_t fullscreen_render_target_pa_high;
    int32_t fullscreen_render_target_walk_status;

    /* v96: chronological rings.  Counters are monotonic serials; a slot is
     * valid only when event.serial equals the logical serial whose modulo-8
     * index selected it. */
    uint32_t fullscreen_render_event_count;
    uint32_t reserved_v96_render;
    struct agxw_fullscreen_render_event fullscreen_render_events[
        AGXW_SCANOUT_EVENT_RING_COUNT];
    uint32_t scanout_event_count;
    uint32_t reserved_v96_scanout;
    struct agxw_scanout_event scanout_events[
        AGXW_SCANOUT_EVENT_RING_COUNT];

    /* v97: sample the allocation-owned noncached backing at the successful
     * GPU-completion boundary, before stale VidMm source-map authority can
     * suppress the optional shadow copy-out.  The sample reads 64 bytes
     * spread across each 16 KiB page.  A nonzero value here followed by a
     * zero SCANOUT_FULL proves a later clobber; zero here proves the GPU did
     * not publish visible PBE output into the backing DCP was given. */
    uint32_t scanout_writeback_sample_pages;
    uint32_t scanout_writeback_nonzero_pages;
    uint32_t scanout_writeback_byte_or;
    uint32_t scanout_writeback_last_page_or;

    /* v98: exact DxgkDdiPreemptCommand retirement decision.  The scheduler
     * calls this DDI at DISPATCH_LEVEL and requires an already-idle engine to
     * report DMA_PREEMPTED synchronously.  These count-only fields distinguish
     * a false idle predicate, drain-token contention, a failed synchronized
     * callback, and a later PASSIVE fallback without adding file I/O. */
    uint32_t preempt_immediate_attempts;
    uint32_t preempt_immediate_can_acknowledge;
    uint32_t preempt_immediate_irql;
    uint32_t preempt_immediate_accepted;
    uint32_t preempt_immediate_publishing;
    uint32_t preempt_immediate_legacy_depth;
    uint32_t preempt_immediate_drain_busy;
    uint32_t preempt_immediate_sync_attempts;
    uint32_t preempt_immediate_sync_status;
    uint32_t preempt_immediate_callback_result;
    uint32_t preempt_immediate_notified;
    uint32_t preempt_immediate_pop_failures;
    uint32_t preempt_deferred_attempts;
    uint32_t preempt_deferred_can_acknowledge;
    uint32_t preempt_deferred_sync_status;
    uint32_t preempt_deferred_successes;

    /* v99: post-scheduler-notification cleanup transaction.  Once Windows
     * accepts a DMA terminal, fallible operation/backing retirement resumes
     * without replaying DxgkCbNotifyInterrupt and without deleting the
     * authoritative fence first. */
    uint32_t completion_post_notify_marked;
    uint32_t completion_post_notify_resume_attempts;
    uint32_t completion_post_notify_retire_failures;
    uint32_t completion_post_notify_retire_status;

    /* v100: sticky identity of the first rejected user submission. Callback
     * PID names the dxgkrnl caller and is not necessarily the owning app. The
     * ordinary SUBMIT_DDI fields are last-writer telemetry and cannot
     * attribute a single early failure after hundreds of later successes. */
    uint32_t submit_ddi_first_failure_entry;
    uint32_t submit_ddi_first_failure_pid;
    uint32_t submit_ddi_first_failure_context_low;
    uint32_t submit_ddi_first_failure_context_high;
    uint32_t submit_ddi_first_failure_fence_low;
    uint32_t submit_ddi_first_failure_fence_high;
    uint32_t submit_ddi_first_failure_vm;
    uint32_t submit_ddi_first_failure_owner_pid;

    /* v101: exact GPU VA selected by the strict plan synchronizer. */
    uint32_t submit_ddi_first_failure_plan_va_low;
    uint32_t submit_ddi_first_failure_plan_va_high;

    /* v103: count-only submission cost census. All time values are raw QPC
     * ticks in the shared qpc_frequency domain. Timing is taken once around
     * each complete stage, never once per page, so counters-only builds can
     * identify the dominant UMA handoff without recreating the diagnostic
     * overhead this probe is intended to remove. */
    uint64_t submit_perf_qpc_frequency;
    uint64_t submit_perf_calls;
    uint64_t submit_perf_ticks;
    uint64_t submit_perf_read_set_calls;
    uint64_t submit_perf_read_set_ranges;
    uint64_t submit_perf_read_set_bytes;
    uint64_t submit_perf_read_set_pages;
    uint64_t submit_perf_read_set_shadow_pages;
    uint64_t submit_perf_read_set_direct_pages;
    uint64_t submit_perf_read_set_unmapped_pages;
    uint64_t submit_perf_read_set_ticks;
    uint64_t submit_perf_read_retain_calls;
    uint64_t submit_perf_read_retain_pages;
    uint64_t submit_perf_read_retain_refs;
    uint64_t submit_perf_read_retain_ticks;
    uint64_t submit_perf_write_retain_calls;
    uint64_t submit_perf_write_retain_pages;
    uint64_t submit_perf_write_retain_refs;
    uint64_t submit_perf_write_retain_ticks;
    uint64_t submit_perf_writeback_calls;
    uint64_t submit_perf_writeback_refs;
    uint64_t submit_perf_writeback_ticks;

    /* v104: prove that ordered completion batches actually replace per-page
     * publication. Attempts count runs of at least two references; successes
     * and refs count only completed batch publications; fallback records the
     * first rejected batch before the exact per-page path takes over. */
    uint64_t submit_perf_writeback_batch_attempts;
    uint64_t submit_perf_writeback_batch_successes;
    uint64_t submit_perf_writeback_batch_refs;
    uint64_t submit_perf_writeback_batch_fallbacks;

    /* v105: completed shadow writes that remained authoritative in a
     * CPU-inaccessible DEFAULT resource, versus canonical direct-scanout
     * writes that only cleared their in-flight ownership bit.  The existing
     * writeback_refs total minus these two values is the exact number of refs
     * that still required source-alias publication. */
    uint64_t submit_perf_writeback_deferred_refs;
    uint64_t submit_perf_writeback_canonical_refs;

    /* v106: which vsync interrupt type the worker actually published, and the
     * address the legacy payload carried.
     *
     * display_vsync_notify_count alone cannot distinguish a tick that named a
     * retired buffer from one that named nothing, and only the former retires
     * a flip.  legacy_enabled/mpo_enabled/mpo2_enabled are dxgkrnl's live
     * subscriptions, so a dump shows both what was asked for and what was
     * sent.  last_reported_address is the cookie echoed on the legacy payload;
     * it must reach the PrimaryAddress of a completed flip, not stay at the
     * inherited POST framebuffer. */
    uint64_t display_vsync_notify_legacy_count;
    uint64_t display_vsync_notify_mpo_count;
    uint64_t display_vsync_notify_mpo2_count;
    uint64_t display_vsync_last_reported_address;
    uint32_t display_vsync_legacy_enabled;
    uint32_t display_vsync_mpo_enabled;
    uint32_t display_vsync_mpo2_enabled;
    uint32_t display_vsync_reserved0;

    /* v107: partition the submit DDI's two remaining unmeasured costs.
     *
     * read_set_flush_* isolates direct-page cache maintenance from the page
     * table walk that precedes it.  read_set_ticks minus flush_ticks is the
     * walk plus the shadow probe.  Without the split a walk problem and a
     * cache-maintenance problem are indistinguishable, and they have opposite
     * fixes: one wants fewer declared pages, the other fewer mappings.
     *
     * runs/pages/fallback_pages prove the batched publisher engaged.  A build
     * where runs stays low while fallback_pages tracks the page count has
     * silently reverted to the per-page window and must not be read as a win.
     *
     * barrier_* and transport_* count the blocking waits.  SUBMIT_PERF ticks
     * is QPC wall-clock, so a 1 ms KeDelayExecutionThread lands in it exactly
     * like real CPU work and is invisible in the total.  Counting the sleeps
     * separately is the only way to tell a driver that is computing too much
     * from one that is waiting on the previous submit. */
    uint64_t submit_perf_read_set_flush_ticks;
    uint64_t submit_perf_read_set_flush_runs;
    uint64_t submit_perf_read_set_flush_pages;
    uint64_t submit_perf_read_set_flush_fallback_pages;
    uint64_t submit_perf_barrier_wait_ticks;
    uint64_t submit_perf_barrier_wait_sleeps;
    uint64_t submit_perf_transport_wait_ticks;
    uint64_t submit_perf_transport_wait_sleeps;

    /* v108: the first-frame publication gate. held counts flips deferred
     * because the named primary had never held a completed GPU write while a
     * good frame was already on the panel; forced counts the bounded escape,
     * which exists so a legitimately black primary cannot wedge the panel.
     * A boot where held climbs and forced stays near zero is the intended
     * shape; forced climbing means the bound is too short or something never
     * renders into its primary at all. */
    uint64_t display_first_frame_held_count;
    uint64_t display_first_frame_forced_count;

    /* v109: the fallback shadow submission gate, which already counted itself
     * in adapter memory but was never published.
     *
     * This is the prime suspect for the roughly 8.8 ms per submit that the
     * stage partition still cannot account for. The gate waits on the PREVIOUS
     * submission's completion copy-out, and like every other wait in this
     * driver it was quantized to system timer granularity. If wait_count
     * tracks the submit count, that is where the time went; if it stays near
     * zero, the remainder is elsewhere and this rules out a whole branch of
     * the search for free. */
    uint32_t allocation_shadow_gate_bypass_count;
    uint32_t allocation_shadow_gate_acquire_count;
    uint32_t allocation_shadow_gate_wait_count;
    uint32_t allocation_shadow_gate_high_water;

    /* v110: scanout seeding. count/pages record seeds performed, failures
     * record a refused seed (a partial frame is worse than a missing one, so
     * the seed is all-or-nothing). With the policy off these stay zero and the
     * bounded hold is unchanged. */
    uint64_t display_seed_count;
    uint64_t display_seed_pages;
    uint64_t display_seed_failure_count;
    uint32_t display_seed_policy;
    uint32_t display_seed_reserved0;

    /* v111: PresentScanout wall time, and whether the preallocated submit
     * scratch is being claimed.
     *
     * STALE COMMENT CORRECTED: PresentScanout has not blocked on DCP since the
     * v3 path became push-and-return, so this triple no longer contains the
     * per-frame floor. It is now the synchronous prologue only -- runtime
     * mutex, surface publication, mailbox send. The floor lives in the
     * asynchronous tail, measured by present_stage_dcp_* in v139. */
    uint64_t display_present_scanout_ticks;
    uint64_t display_present_scanout_count;
    uint64_t display_present_scanout_max_ticks;
    uint64_t submit_scratch_hit_count;
    uint64_t submit_scratch_miss_count;

    /* v112: what dxgkrnl actually supplied on the last SetVidPnSourceAddress,
     * latched at DDI entry and never derived.
     *
     * VSYNC_NOTIFY reports a zero flip-retirement cookie on every boot, and a
     * legacy SetVidPnSourceAddress flip is retired ONLY by that address. If
     * dxgkrnl cannot match zero, the source's flips retire by timeout, which
     * is the 1.336 s per flip cadence measured on 0.1.710. These fields
     * separate the two possibilities that matter: dxgkrnl handed us zero (the
     * aperture segment descriptor never gets a BaseAddress, so aperture
     * addresses legitimately start at zero), or it handed us an address and we
     * lost it somewhere between the DDI and the vsync payload. Those have
     * completely different fixes and nothing published so far can tell them
     * apart.
     *
     * flags is the raw DXGK_SETVIDPNSOURCEADDRESS_FLAGS word, recorded rather
     * than masked: dxgkrnl commonly sets FlipImmediate together with
     * SharedPrimaryTransition, so any promise-gate keyed on the flip bits
     * alone would misclassify a transition as content-bearing. */
    uint32_t set_address_primary_segment;
    uint32_t set_address_primary_address_low;
    uint32_t set_address_primary_address_high;
    uint32_t set_address_flags;

    /* v113: where a present's 39 ms actually goes.
     *
     * PresentScanout measures 39.37 ms mean over 105 presents, max 75.38 ms,
     * which alone caps the desktop at 25 fps -- and because there is no
     * hardware cursor plane (SetPointerShape returns STATUS_NOT_SUPPORTED)
     * every cursor move needs a full present, so this is the cursor lag too.
     *
     * A present is two synchronous DCPEP round trips: swap_start, then the
     * A408 swap_submit. About 20 ms each is implausible for a mailbox RPC,
     * since macOS drives 120 Hz through this same coprocessor. Either DCP
     * really is that slow to answer or our wait is adding the time, and those
     * have completely different fixes. Splitting the measurement is the only
     * way to tell them apart. */
    uint32_t display_swap_phase_reserved;
    uint64_t display_swap_start_ticks;
    uint64_t display_swap_start_count;
    uint64_t display_swap_start_max_ticks;
    uint64_t display_swap_submit_ticks;
    uint64_t display_swap_submit_count;
    uint64_t display_swap_submit_max_ticks;

    /* v114: the two segments of a present that are NOT the DCPEP round trips.
     * 24.51 ms of the 40.74 ms is swap_start plus A408; the remaining 16.22 ms
     * is either the runtime fast mutex or the callback drain, and those have
     * different fixes. */
    uint64_t display_present_lock_ticks;
    uint64_t display_present_lock_count;
    uint64_t display_present_lock_max_ticks;
    uint64_t display_present_drain_ticks;
    uint64_t display_present_drain_count;
    uint64_t display_present_drain_max_ticks;

    /* v115: why a pushed A407 gave up, and how often.
     *
     * All three of swap_start's failure paths used to return silently after
     * clearing the token, which stranded the present PresentScanout had already
     * accepted and wedged the single outstanding-present slot. A frozen desktop
     * therefore carried no counter naming its own cause. Reason values are
     * APPLE_DISPLAY_SWAP_START_FAIL_* and the field is last-wins. */
    uint64_t display_swap_start_failures;
    uint32_t display_swap_start_fail_reason;
    /* DCP messages the ISR dropped because the software ring was full. */
    uint32_t display_isr_ring_backpressure;

    /* v116: why the display ISR declined vector 935, and how badly.
     * gate_reason is APPLE_DISPLAY_ISR_GATE_*; gated_entries is the current
     * consecutive run; gate_discards counts FIFO entries drained after the
     * bound was exceeded. A non-zero discard count means a gate livelocked
     * and the safety valve saved the machine. */
    uint32_t display_isr_gate_reason;
    uint32_t display_isr_gated_entries;
    uint32_t display_isr_gate_discards;
    uint32_t display_isr_gate_reserved;

    /* v117: exact occluded-flip ownership branches. At a drained snapshot the
     * retry-reference invariant is acquired == validation_released +
     * acquired_transferred. Immediate retirements must not increment any
     * defer or retry-reference counter. */
    uint32_t display_occluded_status_count;
    uint32_t display_occluded_immediate_retire_count;
    uint32_t display_occluded_defer_attempt_count;
    uint32_t display_occluded_defer_success_count;
    uint32_t display_occluded_defer_failure_count;
    uint32_t display_occluded_retry_reference_acquired_count;
    uint32_t display_occluded_retry_reference_validation_released_count;
    uint32_t display_occluded_retry_reference_acquired_transferred_count;

    /* v118: completion, pending-present, flip-queue, worker, SetAddress and
     * visibility lifecycle evidence.  All state is sampled or count-only;
     * this ABI adds no wait, allocation, log write or control decision.
     *
     * A callback can run before PresentScanout returns and before the KMD arms
     * DisplayPendingPresent.  entry_pending/entry_no_pending capture that edge
     * at callback entry.  Drain-side no_pending and token counts then separate
     * a return-to-arm race from an actual token mismatch. */
    uint32_t display_callback_entry_count;
    uint32_t display_callback_entry_pending_count;
    uint32_t display_callback_entry_no_pending_count;
    uint32_t display_callback_drop_count;
    uint64_t display_callback_enqueue_sequence;
    uint64_t display_callback_dequeue_sequence;
    uint32_t display_completion_match_count;
    /* mismatch is the current display session's reason-counter sum.
     * uncorrelated exposes the older adapter-lifetime counter unchanged. */
    uint32_t display_completion_mismatch_count;
    uint32_t display_completion_uncorrelated_count;
    uint32_t display_completion_no_pending_count;
    uint32_t display_completion_token_mismatch_count;
    uint32_t display_completion_overflow;
    uint32_t display_completion_first_mismatch_reason;
    uint32_t display_completion_first_expected_token;
    uint32_t display_completion_first_received_token;
    /* These generations are intentionally named by domain.  The pending flip
     * generation belongs to the KMD queue; the received completion generation
     * is AppleDisplay's independent transport diagnostic counter. */
    uint64_t display_completion_first_pending_flip_generation;
    uint64_t display_completion_first_received_completion_generation;

    /* Current pending transaction. age_ticks is zero when nothing is armed
     * or the publication timestamp was unavailable.  The existing
     * submit_perf_qpc_frequency converts it to time. */
    uint32_t display_pending_present_in_use;
    uint32_t display_pending_present_token;
    uint64_t display_pending_present_generation;
    uint64_t display_pending_present_age_ticks;

    /* Queue census taken by QueryAdapterInfo. READY and DEFERRED are disjoint
     * subsets of BUSY.  Generation zero means the sampled slot carried none. */
    uint32_t display_flip_slot_busy_bitmap;
    uint32_t display_flip_slot_ready_bitmap;
    uint32_t display_flip_slot_deferred_bitmap;
    uint32_t display_flip_slot_reserved;
    uint64_t display_flip_slot_generation[
        AGXW_DISPLAY_DIAG_FLIP_SLOT_COUNT];

    uint32_t display_worker_last_break_reason;
    uint32_t display_worker_break_count[
        AGXW_DISPLAY_WORKER_BREAK_REASON_COUNT];

    /* Calls and outcomes share the adapter lifetime. The accepted generation
     * belongs to the current display queue and resets when that queue starts. */
    uint32_t display_set_address_calls;
    int32_t display_set_address_last_context_count;
    uint32_t display_set_address_last_flags;
    uint32_t display_set_address_accepted_count;
    uint32_t display_set_address_rejected_count;
    uint32_t display_set_address_last_reject_reason;
    int32_t display_set_address_last_status;
    uint64_t display_set_address_last_accepted_generation;

    uint32_t vidpn_visibility_transition_count;
    uint32_t vidpn_visibility_duplicate_count;
    uint32_t vidpn_visibility_event_count;
    uint32_t vidpn_visibility_event_reserved;
    struct agxw_visibility_event vidpn_visibility_events[
        AGXW_VISIBILITY_EVENT_RING_COUNT];

    /* v118: opaque AppleDisplay transport snapshot. Its independent DV3D
     * signature, version and size are defined by
     * AppleDisplayDirectV3Diagnostics.h. Keeping the bytes opaque here avoids
     * making the KMD/userspace contract depend on AppleDisplay's field names
     * while preserving this structure's append-only layout. */
    uint8_t display_direct_v3_diagnostics[
        AGXW_DISPLAY_DIRECT_V3_DIAGNOSTICS_BYTES];

    /* v119: Asahi-style mailbox service ordering. An application doorbell is
     * retained across STATUS_RETRY and drained before the worker consumes the
     * next raw RTKit message. One atomic state carries active, wake, closed
     * and wait-for-application bits, so teardown and final release contend. */
    uint32_t mailbox_application_ring_high_water;
    uint32_t mailbox_application_drain_count;
    uint32_t mailbox_application_drain_success_count;
    uint32_t mailbox_application_drain_retry_count;
    uint32_t mailbox_application_drain_failure_count;
    uint32_t mailbox_worker_rerun_request_count;
    uint32_t mailbox_worker_retry_park_count;
    uint32_t mailbox_worker_retry_arm_failure_count;

    /* v120: observation-only read-set reuse census. Two independent 64-bit
     * signatures compare each VM's consecutive complete declared read sets
     * and the physical pages resolved by the live UAT walk. These fields do
     * not suppress cache maintenance. A match is evidence that the named set
     * or its backing repeated, not evidence that the CPU left it clean. */
    uint64_t submit_read_set_reuse_samples;
    uint64_t submit_read_set_reuse_primed;
    uint64_t submit_read_set_logical_matches;
    uint64_t submit_read_set_logical_changes;
    uint64_t submit_read_set_backing_matches;
    uint64_t submit_read_set_backing_changes;
    uint64_t submit_read_set_repeated_ranges;
    uint64_t submit_read_set_repeated_pages;
    uint64_t submit_read_set_repeated_direct_pages;
    uint64_t submit_read_set_repeated_shadow_pages;
    uint64_t submit_read_set_repeated_bytes;
    uint64_t submit_read_set_stable_backing_pages;
    uint64_t submit_read_set_stable_backing_direct_pages;
    uint64_t submit_read_set_stable_backing_shadow_pages;
    uint64_t submit_read_set_max_logical_streak;

    /* v121: the final DMA completion's PASSIVE worker publishes every preempt
     * made ready by the AcceptedSubmissionCount 1 -> 0 transition before its
     * one scheduler-DPC request.  publish_events and before_dpc must advance
     * together; order_failures must remain zero. */
    uint32_t preempt_completion_tail_attempts;
    uint32_t preempt_completion_tail_publish_events;
    uint32_t preempt_completion_tail_published_count;
    uint32_t preempt_completion_tail_pending_after_publish;
    uint32_t preempt_completion_tail_dpc_requests;
    uint32_t preempt_completion_tail_publish_before_dpc;
    uint32_t preempt_completion_tail_order_failures;
    /* Live admission transaction snapshot: state[1:0], closed[2], boundary
     * detached[3], and the saturated admission-reference count[31:16]. */
    uint32_t preempt_completion_tail_reserved;

    /* The deferred PASSIVE worker drains legacy terminals first and preempts
     * last, then requests one DPC for the combined synthetic batch. */
    uint32_t scheduler_worker_dispatches;
    uint32_t scheduler_worker_legacy_published;
    uint32_t scheduler_worker_legacy_pending;
    uint32_t scheduler_worker_preempt_published;
    uint32_t scheduler_worker_preempt_pending;
    uint32_t scheduler_worker_dpc_requests;
    uint32_t scheduler_worker_published_before_dpc;
    uint32_t scheduler_worker_order_failures;

    /* v122: disjoint SubmitCommandVirtual wall-time intervals plus overlapping
     * lock-ownership totals. Completion lock totals cover every DeviceLock
     * acquisition in AppleAgxWddmCompletion.c. Read-release slots count the
     * full hash capacity scanned, while refs count live entries released. */
    uint64_t submit_perf_phase_calls[AGXW_SUBMIT_PERF_PHASE_COUNT];
    uint64_t submit_perf_phase_ticks[AGXW_SUBMIT_PERF_PHASE_COUNT];
    uint64_t submit_perf_device_lock_hold_segments;
    uint64_t submit_perf_device_lock_hold_ticks;
    uint64_t completion_perf_device_lock_wait_calls;
    uint64_t completion_perf_device_lock_wait_ticks;
    uint64_t completion_perf_device_lock_hold_calls;
    uint64_t completion_perf_device_lock_hold_ticks;
    uint64_t read_retention_release_calls;
    uint64_t read_retention_release_refs;
    uint64_t read_retention_release_slots;
    uint64_t read_retention_release_ticks;

    /* v123: split the materialization interval into the portable core, the
     * optional deep-capture tail, and the core's deterministic passes. Byte
     * totals are the exact ranges cleared, including recycled VM scratch. */
    uint64_t materialize_core_calls;
    uint64_t materialize_core_ticks;
    uint64_t materialize_capture_calls;
    uint64_t materialize_capture_ticks;
    uint64_t materialize_validate_ticks;
    uint64_t materialize_dry_run_ticks;
    uint64_t materialize_global_clear_ticks;
    uint64_t materialize_vm_clear_ticks;
    uint64_t materialize_write_run_ticks;
    uint64_t materialize_global_clear_bytes;
    uint64_t materialize_vm_clear_bytes;

    /* v124: WDDM's Asahi-equivalent VM cache policy. AttrIdx2 shared pages
     * publish through the coherency domain with a release barrier only.
     * AttrIdx0 firmware-private pages retain exact native-page cleaning. */
    uint64_t vm_shared_publish_calls;
    uint64_t vm_shared_publish_bytes;
    uint64_t vm_shared_publish_pages;
    uint64_t vm_private_clean_calls;
    uint64_t vm_private_clean_ticks;
    uint64_t vm_private_clean_bytes;
    uint64_t vm_private_clean_pages;
    uint64_t vm_private_clean_runs;
    uint64_t vm_private_clean_fallback_pages;

    /* v125: submit backing, heap search, firmware-cache flush, and final-sync
     * attribution.  Calls and ticks are cumulative adapter-lifetime totals.
     * Direct-page uniqueness is exact while overflow_pages is zero. */
    uint64_t submit_backing_stage_calls[
        AGXW_SUBMIT_BACKING_PERF_STAGE_COUNT];
    uint64_t submit_backing_stage_ticks[
        AGXW_SUBMIT_BACKING_PERF_STAGE_COUNT];
    uint64_t heap_reserve_calls;
    uint64_t heap_reserve_node_scans;
    uint64_t heap_reserve_gap_scans;
    uint64_t heap_reserve_free_slot_scans;
    uint64_t heap_firmware_flush_calls;
    uint64_t heap_firmware_flush_completions;
    uint64_t heap_firmware_flush_ticks;
    uint64_t heap_firmware_flush_polls;
    uint64_t heap_firmware_flush_objects;
    uint64_t heap_firmware_flush_bytes;
    uint64_t final_sync_direct_candidate_pages;
    uint64_t final_sync_direct_unique_pages;
    uint64_t final_sync_direct_duplicate_pages;
    uint64_t final_sync_direct_overflow_pages;
    uint64_t final_sync_source_calls[AGXW_FINAL_SYNC_PERF_SOURCE_COUNT];
    uint64_t final_sync_source_ticks[AGXW_FINAL_SYNC_PERF_SOURCE_COUNT];

    /* v126: exact VM-epoch read-retention snapshot reuse. A hit proves both
     * the complete v5 range vector and process-root mutation generation match.
     * Hit pages are UAT page visits avoided. Legacy fallback is permitted only
     * for snapshot metadata exhaustion and retains the old exact walk. */
    uint64_t read_retention_cache_lookups;
    uint64_t read_retention_cache_hits;
    uint64_t read_retention_cache_misses;
    uint64_t read_retention_cache_builds;
    uint64_t read_retention_cache_publishes;
    uint64_t read_retention_cache_build_failures;
    uint64_t read_retention_cache_legacy_fallbacks;
    uint64_t read_retention_cache_acquire_failures;
    uint64_t read_retention_cache_hit_ranges;
    uint64_t read_retention_cache_hit_pages;
    uint64_t read_retention_cache_hit_allocations;
    uint64_t read_retention_cache_invalidations;
    uint64_t read_retention_cache_validation_retries;

    /* v127: committed CreateAllocation CPU-class census. Sparse counts are
     * subsets and prove whether WC Honeykrisp BOs avoid eager backing demand. */
    uint64_t create_allocation_cached_count;
    uint64_t create_allocation_write_combined_count;
    uint64_t create_allocation_sparse_cached_count;
    uint64_t create_allocation_sparse_write_combined_count;

    /* v128: messages discarded from the firmware-to-AP channels that Asahi
     * drains before Event on every RX doorbell. */
    uint64_t auxiliary_rx_drain_calls;
    uint64_t auxiliary_rx_empty_calls;
    uint64_t auxiliary_rx_fwlog_messages;
    uint64_t auxiliary_rx_ktrace_messages;
    uint64_t auxiliary_rx_stats_messages;
    int32_t auxiliary_rx_last_failure_status;
    uint32_t auxiliary_rx_last_failure_channel;
    uint32_t auxiliary_rx_last_failure_subchannel;
    uint32_t auxiliary_rx_last_failure_rptr;
    uint32_t auxiliary_rx_last_failure_wptr;
    uint32_t reserved_v128;

    /* v129: end-to-end timing for the most recently requested preemption.
     * The command timestamp is retained beside its FIFO entry, and later
     * stages update the scalar timeline only when its fence/epoch still match.
     * submit_perf_qpc_frequency converts every interval. */
    uint32_t preempt_timing_last_fence;
    uint32_t preempt_timing_last_epoch;
    uint64_t preempt_timing_command_qpc;
    uint64_t preempt_timing_notify_qpc;
    uint64_t preempt_timing_dpc_ack_qpc;
    uint64_t preempt_timing_retire_qpc;
    uint64_t preempt_timing_max_notify_ticks;
    uint64_t preempt_timing_max_retire_ticks;
    uint64_t tdr_reset_entry_qpc;
    uint64_t last_gpu_completion_qpc;

    /* v130: generation-qualified direct binding authority. A successful WC
     * lookup avoids a transient MmCached alias and contributes one page to a
     * single phase-wide WC publication. Missing, stale, or conflicting
     * identity blocks submission. physical_dedup_pages is cache operations
     * removed after exact PFN identity matched within one phase. */
    uint64_t direct_binding_registry_publish_pages;
    uint64_t direct_binding_registry_remove_pages;
    uint64_t direct_binding_registry_growths;
    uint64_t direct_binding_registry_publish_failures;
    uint64_t direct_binding_lookup_pages;
    uint64_t direct_binding_lookup_writeback;
    uint64_t direct_binding_lookup_write_combined;
    uint64_t direct_binding_lookup_missing;
    uint64_t direct_binding_lookup_stale;
    uint64_t direct_binding_lookup_conflicts;
    uint64_t direct_binding_wc_publication_calls;
    uint64_t direct_binding_wc_ordered_pages;
    uint64_t direct_binding_physical_dedup_pages;

    /* v131: exact submit-scoped source->shadow publication deduplication.
     * candidate_pages equals successful unique pages plus same-sync skips and
     * any failed copy attempts. skip_bytes is the physical copy traffic
     * avoided; epochs counts final submit sync brackets, never standalone
     * display/paging refreshes. */
    uint64_t allocation_shadow_copy_in_candidate_pages;
    uint64_t allocation_shadow_copy_in_unique_pages;
    uint64_t allocation_shadow_copy_in_same_sync_skips;
    uint64_t allocation_shadow_copy_in_same_sync_skip_bytes;
    uint64_t allocation_shadow_copy_epochs;

    /* v132: one locked-submit mapping epoch. UAT hits reuse an L3 table base
     * but still read the exact live leaf. Ownership hits skip only the
     * physical registry hash and revalidate the live fallback record and its
     * generation before acquiring another lifetime reference. */
    uint64_t submit_uat_walk_cache_hits;
    uint64_t submit_uat_walk_cache_misses;
    uint64_t submit_resolution_cache_epoch_stale;
    uint64_t submit_ownership_cache_hits;
    uint64_t submit_ownership_cache_misses;
    uint64_t submit_ownership_cache_stale;
    uint64_t submit_ownership_cache_overflows;
    uint64_t submit_resolution_cache_bypass_pages;
    uint64_t submit_resolution_cache_epoch_restarts;

    /* v133: which WC publication contract the KMD used. The local path is
     * legal only for a v5 submit carrying the producer release proof. */
    uint64_t direct_binding_wc_local_publications;
    uint64_t direct_binding_wc_broadcast_publications;

    /* v134: DeviceLock-scoped GPU-VA translation and direct-class reuse.
     * All counters aggregate once when a locked epoch ends. From 0.1.823,
     * publishes consume lookup reservations in O(1); publish_probes and
     * publish_probe_exhaustions are retained ABI evidence and stay zero. */
    uint64_t submit_va_cache_hits;
    uint64_t submit_va_cache_misses;
    uint64_t submit_va_cache_bypasses;
    uint64_t submit_va_cache_publishes;
    uint64_t submit_va_cache_lookup_probes;
    uint64_t submit_va_cache_publish_probes;
    uint64_t submit_va_cache_max_probe;
    uint64_t submit_va_cache_lookup_probe_exhaustions;
    uint64_t submit_va_cache_publish_probe_exhaustions;
    uint64_t submit_va_cache_load_rejects;
    uint64_t submit_va_cache_cached_unmapped_hits;
    uint64_t submit_va_cache_exact_walks;
    uint64_t submit_va_cache_direct_class_hits;
    uint64_t submit_va_cache_direct_class_misses;
    uint64_t submit_va_cache_direct_class_bypasses;
    uint64_t submit_va_cache_direct_class_publishes;
    uint64_t submit_va_cache_direct_class_slot_validations;
    uint64_t submit_va_cache_exact_classifies;
    uint64_t submit_va_cache_occupancy_high_water;
    uint64_t submit_va_cache_epoch_starts;
    uint64_t submit_va_cache_epoch_ends;
    uint64_t submit_va_cache_lock_restarts;

    /* v135: persistent v5 WC clean-range certification. A hit matches
     * the exact range bytes, UAT mutation epoch, process identity, and direct
     * binding mutation epoch. It skips hit_pages exact leaf/class/census
     * visits but never skips the one WC producer publication barrier. */
    uint64_t wc_binding_certificate_lookups;
    uint64_t wc_binding_certificate_hits;
    uint64_t wc_binding_certificate_misses;
    uint64_t wc_binding_certificate_publishes;
    uint64_t wc_binding_certificate_publish_failures;
    uint64_t wc_binding_certificate_invalidations;
    uint64_t wc_binding_certificate_hit_ranges;
    uint64_t wc_binding_certificate_hit_pages;
    uint64_t wc_binding_certificate_uat_epoch_misses;
    uint64_t wc_binding_certificate_binding_epoch_misses;
    uint64_t wc_binding_certificate_range_misses;
    uint64_t wc_binding_certificate_eligibility_rejects;

    /* v136: persistent read-set RANGE certification. One hit replays a whole
     * previously censused all-WC-direct clean range in O(1), skipping
     * hit_pages per-page UAT walks, shadow lookups, and classifications.
     * Authority is the exact WC binding key, the TTBAT/process-root hardware
     * walk identity, and the adapter-wide allocation-shadow publish
     * generation. A root replacement or page becoming a shadow owner retires
     * every certified range. Every hit still executes the one local WC
     * publication barrier; every miss takes the exact walk. */
    uint64_t read_range_certificate_lookups;
    uint64_t read_range_certificate_hits;
    uint64_t read_range_certificate_hit_pages;
    uint64_t read_range_certificate_misses;
    uint64_t read_range_certificate_publishes;
    uint64_t read_range_certificate_publish_failures;
    uint64_t read_range_certificate_invalidations;
    uint64_t read_range_certificate_shadow_epoch_misses;
    uint64_t read_range_certificate_submit_hits;
    uint64_t read_range_certificate_full_submit_hits;
    uint64_t read_range_certificate_stale_drops;
    uint64_t read_range_certificate_occupancy_high_water;

    /* v137: the retention builder reuses the v136 all-WC-direct range proof.
     * One hit proves that the range owns no allocation shadow, so it skips
     * hit_pages UAT walks, physical-owner hashes, and per-page retention
     * visits. A miss or authority change keeps the exact builder. */
    uint64_t read_retention_range_certificate_lookups;
    uint64_t read_retention_range_certificate_hits;
    uint64_t read_retention_range_certificate_hit_pages;
    uint64_t read_retention_range_certificate_misses;
    uint64_t read_retention_range_certificate_stale_drops;

    /* v138: native-granule private BO placement. UnexpectedShadowPages and
     * MixedNativePages are fail-the-iteration counters. Transfers are
     * residency work and must remain absent from steady submission. */
    uint64_t local_segment_eligible_allocation_count;
    uint64_t local_segment_eligible_allocation_bytes;
    uint64_t local_segment_native_leaf_pages;
    uint64_t local_segment_unexpected_shadow_pages;
    uint64_t local_segment_mixed_native_pages;
    uint64_t local_segment_transfer_out_bytes;
    uint64_t local_segment_transfer_in_bytes;
    uint64_t local_segment_transfer_map_count;
    uint64_t local_segment_transfer_busy_rejects;
    uint64_t local_segment_range_rejects;

    /* v139: present round-trip attribution, measured at the WAIT boundaries.
     *
     * Every triple is ticks/count/max on the submit_perf_qpc_frequency
     * timebase.  The producer of each stage stamps QPC when it PUBLISHES the
     * work; the consumer accumulates the gap when it ACTUALLY RUNS, so each
     * number is a scheduling latency, not a code-path cost.
     *
     * Stages 1-7 partition one present and sum to present_round_trip:
     *   queue      SetVidPnSourceAddress published the slot -> the PASSIVE
     *              flip worker dequeued it (dxgkrnl DPC hop + work item hop).
     *   map        dequeue -> PresentScanout entry (surface cache/map).
     *   scanout    PresentScanout itself; already reported as PRESENT_SCANOUT.
     *   dcp        PresentScanout returned -> the DCP present completion
     *              callback entered.  This is the whole A407 -> A408 -> D589
     *              chain including every ISR/DPC/work-item hop inside it.
     *   drain      completion callback entered -> the flip worker consumed it.
     *   retire     retirement cookie latched -> dxgkrnl was told, which only
     *              happens on a tick of the free-running vsync timer.
     *              retire_vsync_ticks counts the timer ticks waited.
     *   turnaround dxgkrnl was told -> the next SetVidPnSourceAddress arrived.
     *
     * The wake triples below are boundary-only and overlap the stages above;
     * they isolate how much of a stage is pure thread-wake latency. */
    uint64_t present_stage_queue_ticks;
    uint64_t present_stage_queue_count;
    uint64_t present_stage_queue_max_ticks;
    uint64_t present_stage_map_ticks;
    uint64_t present_stage_map_count;
    uint64_t present_stage_map_max_ticks;
    uint64_t present_stage_dcp_ticks;
    uint64_t present_stage_dcp_count;
    uint64_t present_stage_dcp_max_ticks;
    uint64_t present_stage_drain_ticks;
    uint64_t present_stage_drain_count;
    uint64_t present_stage_drain_max_ticks;
    uint64_t present_stage_retire_ticks;
    uint64_t present_stage_retire_count;
    uint64_t present_stage_retire_max_ticks;
    uint64_t present_stage_retire_vsync_ticks;
    uint64_t present_stage_turnaround_ticks;
    uint64_t present_stage_turnaround_count;
    uint64_t present_stage_turnaround_max_ticks;
    uint64_t present_round_trip_ticks;
    uint64_t present_round_trip_count;
    uint64_t present_round_trip_max_ticks;
    /* ExQueueWorkItem(CriticalWorkQueue) -> AgxwDisplayFlipWorker entry. */
    uint64_t present_wake_flip_worker_ticks;
    uint64_t present_wake_flip_worker_count;
    uint64_t present_wake_flip_worker_max_ticks;
    /* Vsync timer DPC -> AgxwDisplayVsyncWorker entry. */
    uint64_t present_wake_vsync_worker_ticks;
    uint64_t present_wake_vsync_worker_count;
    uint64_t present_wake_vsync_worker_max_ticks;
    /* DxgkCbQueueDpc requested -> AgxwDpcRoutine entry. */
    uint64_t present_wake_dpc_ticks;
    uint64_t present_wake_dpc_count;
    uint64_t present_wake_dpc_max_ticks;
    /* Cost of one DxgkCbSynchronizeExecution + DxgkCbNotifyInterrupt. */
    uint64_t present_vsync_notify_ticks;
    uint64_t present_vsync_notify_count;
    uint64_t present_vsync_notify_max_ticks;
    /* A vsync tick that published nothing: the previous worker was still
     * queued, or the DIRQL synchronize mutex was held by someone else.  Each
     * one costs the outstanding retirement a whole additional vblank. */
    uint64_t present_vsync_tick_coalesced;
    uint64_t present_vsync_synchronize_busy;

    /* AppleDisplay side: the DCP transport's own wake and RPC hops.
     * ExQueueWorkItem(DelayedWorkQueue) -> AppleDisplayRingWorker entry, and
     * which producer queued it. */
    uint64_t display_ring_worker_wake_ticks;
    uint64_t display_ring_worker_wake_count;
    uint64_t display_ring_worker_wake_max_ticks;
    uint64_t display_ring_worker_wake_present;
    uint64_t display_ring_worker_wake_dpc;
    uint64_t display_ring_worker_wake_watchdog;
    /* A407 pushed -> its ACK dispatched; A408 pushed -> its ACK dispatched;
     * A408 ACK -> D589 swap_complete decoded.  Three serialised DCP round
     * trips, each of which is one full ISR -> DPC -> work item chain. */
    uint64_t display_swap_a407_ack_ticks;
    uint64_t display_swap_a407_ack_count;
    uint64_t display_swap_a407_ack_max_ticks;
    uint64_t display_swap_a408_ack_ticks;
    uint64_t display_swap_a408_ack_count;
    uint64_t display_swap_a408_ack_max_ticks;
    uint64_t display_swap_d589_ticks;
    uint64_t display_swap_d589_count;
    uint64_t display_swap_d589_max_ticks;
    /* v140: submit -> terminal-completion latency, the one interval a blocked
     * producer actually waits on and the only major one this driver had never
     * measured. `unmatched` counts terminal fences whose stamp had wrapped or
     * was never taken, so a low sample count cannot be mistaken for a low
     * latency. */
    uint64_t submit_to_completion_ticks;
    uint64_t submit_to_completion_count;
    uint64_t submit_to_completion_max_ticks;
    uint64_t submit_to_completion_unmatched;

    /* v141: sticky first all-zero render-meta executable discriminator.
     *
     * The original first-failure plan VA was whichever plan range happened to
     * be visited last, not the indirect code VA that stage 1104 rejected.  Keep
     * both exact indirect addresses, their live UAT identities, the clean-set
     * containment result, and a failure-only forced-publication reread.  The
     * original zero observation still rejects the submit; these fields only
     * distinguish publication from mapping/ownership and producer/plan bugs. */
    uint32_t submit_exec_failure_count;
    uint32_t submit_exec_failure_boundary;
    uint32_t submit_exec_failure_command_index;
    uint32_t submit_exec_failure_pipeline_index;
    uint32_t submit_exec_failure_sync_mode;
    uint32_t submit_exec_failure_clean_pipeline_covered;
    uint32_t submit_exec_failure_clean_code_covered;
    int32_t submit_exec_failure_pipeline_walk_status;
    int32_t submit_exec_failure_code_walk_status;
    int32_t submit_exec_failure_republish_status;
    int32_t submit_exec_failure_post_copy_status;
    int32_t submit_exec_failure_shadow_status;
    int32_t submit_exec_failure_direct_status;
    uint32_t submit_exec_failure_direct_cache_class;
    uint32_t submit_exec_failure_source_nonzero_words;
    uint32_t submit_exec_failure_shadow_nonzero_words;
    uint32_t submit_exec_failure_post_nonzero_words;
    uint32_t submit_exec_failure_post_first_nonzero_word;
    uint32_t submit_exec_failure_post_hash;
    uint32_t submit_exec_failure_source_hash;
    uint32_t submit_exec_failure_shadow_hash;
    uint32_t submit_exec_failure_reserved;
    uint64_t submit_exec_failure_pipeline_va;
    uint64_t submit_exec_failure_code_va;
    uint64_t submit_exec_failure_pipeline_physical;
    uint64_t submit_exec_failure_pipeline_leaf;
    uint64_t submit_exec_failure_code_physical;
    uint64_t submit_exec_failure_code_leaf;
    uint64_t submit_exec_failure_shadow_source_physical;
    uint64_t submit_exec_failure_mapping_generation;
    uint64_t submit_exec_failure_direct_binding_generation;
    uint64_t submit_exec_failure_pfn_conflict_generation;
    uint64_t submit_exec_failure_shadow_generation;

    /* v142: sticky first stage-1003 compute-executable discriminator.
     *
     * Unlike v141's one known all-zero render return, compute validation can
     * fail while reading the CDM stream, synchronizing or reading its USC
     * pipeline, decoding that pipeline's shader offset, or synchronizing and
     * reading the final code.  Preserve all three exact indirect ranges and
     * their bytes/provenance.  Only the original all-zero-code boundary forces
     * one exact publication and reread; every other boundary is observational. */
    uint32_t submit_compute_exec_failure_count;
    uint32_t submit_compute_exec_failure_boundary;
    int32_t submit_compute_exec_failure_status;
    uint32_t submit_compute_exec_failure_command_index;
    uint32_t submit_compute_exec_failure_sync_mode;
    uint32_t submit_compute_exec_failure_cdm_block_type;
    uint32_t submit_compute_exec_failure_code_offset;
    uint32_t submit_compute_exec_failure_zero_attribution;
    int32_t submit_compute_exec_failure_cdm_copy_status;
    int32_t submit_compute_exec_failure_pipeline_copy_status;
    int32_t submit_compute_exec_failure_code_copy_status;
    int32_t submit_compute_exec_failure_cdm_snapshot_status;
    int32_t submit_compute_exec_failure_pipeline_snapshot_status;
    int32_t submit_compute_exec_failure_code_snapshot_status;
    int32_t submit_compute_exec_failure_shadow_capture_status;
    int32_t submit_compute_exec_failure_republish_status;
    int32_t submit_compute_exec_failure_post_copy_status;
    uint32_t submit_compute_exec_failure_source_nonzero_words;
    uint32_t submit_compute_exec_failure_shadow_nonzero_words;
    uint32_t submit_compute_exec_failure_post_nonzero_words;
    uint32_t submit_compute_exec_failure_source_hash;
    uint32_t submit_compute_exec_failure_shadow_hash;
    uint32_t submit_compute_exec_failure_post_hash;
    uint32_t submit_compute_exec_failure_post_first_nonzero_word;
    uint64_t submit_compute_exec_failure_cdm_cursor;
    uint64_t submit_compute_exec_failure_cdm_end;
    uint64_t submit_compute_exec_failure_range_va[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    uint64_t submit_compute_exec_failure_range_physical[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    uint64_t submit_compute_exec_failure_range_leaf[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    uint64_t submit_compute_exec_failure_shadow_source_physical;
    uint64_t submit_compute_exec_failure_mapping_generation;
    uint64_t submit_compute_exec_failure_direct_binding_generation;
    uint64_t submit_compute_exec_failure_pfn_conflict_generation;
    uint64_t submit_compute_exec_failure_shadow_generation;
    int32_t submit_compute_exec_failure_range_walk_status[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    int32_t submit_compute_exec_failure_range_shadow_status[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    int32_t submit_compute_exec_failure_range_direct_status[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    uint32_t submit_compute_exec_failure_range_cache_class[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    uint32_t submit_compute_exec_failure_range_clean_covered[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    uint32_t submit_compute_exec_failure_cdm_words[2];
    uint32_t submit_compute_exec_failure_pipeline_words[
        AGXW_COMPUTE_DIAG_PIPELINE_WORDS];
    uint32_t submit_compute_exec_failure_code_words[
        AGXW_COMPUTE_DIAG_CODE_WORDS];
    uint32_t submit_compute_exec_failure_post_words[
        AGXW_COMPUTE_DIAG_CODE_WORDS];
};

/* Why AgxwCreateAllocation refused at stage AGXW_CREATE_ALLOCATION_FAILURE_ENTRY
 * (diagnostics create_allocation_entry_reason). Accumulated, not last-wins:
 * several can be true at once and each rules out a different cause. */
#define AGXW_CREATE_ALLOCATION_ENTRY_NULL_ARGS      0x01u
#define AGXW_CREATE_ALLOCATION_ENTRY_STOPPING       0x02u
#define AGXW_CREATE_ALLOCATION_ENTRY_NOT_STARTED    0x04u
#define AGXW_CREATE_ALLOCATION_ENTRY_NO_HARDWARE    0x08u
#define AGXW_CREATE_ALLOCATION_ENTRY_NO_FIRMWARE    0x10u
#define AGXW_CREATE_ALLOCATION_ENTRY_NO_UAT         0x20u
#define AGXW_CREATE_ALLOCATION_ENTRY_NO_POOL        0x40u
#define AGXW_CREATE_ALLOCATION_ENTRY_BAD_FLAGS      0x80u

/* Which validation walk rejected a submission (diagnostics
 * submit_walk_fail_site). */
#define AGXW_SUBMIT_WALK_SITE_NONE           0u
#define AGXW_SUBMIT_WALK_SITE_SHADOW_SYNC    1u
#define AGXW_SUBMIT_WALK_SITE_RETAIN_WRITE   2u
#define AGXW_SUBMIT_WALK_SITE_RETAIN_READ    3u

_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        direct_binding_wc_local_publications) == 12824,
               "paging_diagnostics.wc_local_publications");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        direct_binding_wc_broadcast_publications) == 12832,
               "paging_diagnostics.wc_broadcast_publications");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        wc_binding_certificate_lookups) == 13016,
               "paging_diagnostics.wc_certificate_lookups");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        wc_binding_certificate_eligibility_rejects) == 13104,
               "paging_diagnostics.wc_certificate_eligibility_rejects");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        read_range_certificate_lookups) == 13112,
               "paging_diagnostics.read_range_certificate_lookups");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        read_range_certificate_occupancy_high_water) ==
                   13200,
               "paging_diagnostics.read_range_certificate_tail");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        read_retention_range_certificate_lookups) ==
                   13208,
               "paging_diagnostics.read_retention_range_certificate");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        read_retention_range_certificate_stale_drops) ==
                   13240,
               "paging_diagnostics.read_retention_range_certificate_tail");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        local_segment_eligible_allocation_count) == 13248,
               "paging_diagnostics.local_segment_start");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        local_segment_range_rejects) == 13320,
               "paging_diagnostics.local_segment_tail");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        present_stage_queue_ticks) == 13328,
               "paging_diagnostics.present_stage_start");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        present_round_trip_ticks) == 13480,
               "paging_diagnostics.present_round_trip");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        display_ring_worker_wake_ticks) == 13616,
               "paging_diagnostics.display_ring_worker_wake");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        display_swap_d589_max_ticks) == 13728,
               "paging_diagnostics.present_stage_tail");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        submit_exec_failure_count) == 13768,
               "paging_diagnostics.submit_exec_failure_start");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        submit_exec_failure_shadow_generation) == 13936,
               "paging_diagnostics.submit_exec_failure_tail");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        submit_compute_exec_failure_count) == 13944,
               "paging_diagnostics.submit_compute_exec_failure_start");
_Static_assert(offsetof(struct agxw_paging_diagnostics,
                        submit_compute_exec_failure_post_words) == 14428,
               "paging_diagnostics.submit_compute_exec_failure_words");
_Static_assert(sizeof(struct agxw_paging_diagnostics) == 14496,
               "sizeof paging_diagnostics");

/* Why an AGXW_ALLOC_ADOPT_EXISTING CreateAllocation was refused (v51
 * diagnostics adopt_last_failure_reason). */
enum agxw_adopt_failure_reason {
    AGXW_ADOPT_FAIL_NONE = 0,
    /* No donor latched for the calling process. */
    AGXW_ADOPT_FAIL_NO_LATCH = 1,
    /* A latch existed but its donor allocation is no longer live. */
    AGXW_ADOPT_FAIL_DONOR_GONE = 2,
    /* Donor byte size does not equal the adopter's rounded plan size. */
    AGXW_ADOPT_FAIL_SIZE_MISMATCH = 3,
    /* Donor already adopted by another primary. */
    AGXW_ADOPT_FAIL_DONOR_BUSY = 4,
    /* Donor failed the donor-policy re-check at adopt time. */
    AGXW_ADOPT_FAIL_DONOR_POLICY = 5
};

/* J414s / M2 Pro pinned identity values. These are what the miniport reports
 * on this target; they are NOT a filter userspace should hard-code, which is
 * what contract_version is for. */
#define AGXW_J414S_CHIP_ID        0x6020u
#define AGXW_J414S_GPU_GENERATION 14u
#define AGXW_J414S_GPU_VARIANT    0x53u /* 'S' */
#define AGXW_J414S_GPU_REVISION   0x10u /* "B0" (Linux); J414s letter unverified */
#define AGXW_J414S_MAX_FREQUENCY_KHZ 1398000u

/* T6000 / M1 Pro pinned values. The maximum is the last entry of this J316s
 * machine's live /arm-io/sgx "perf-states" table (1,296,000,000 Hz); Mu should
 * publish the same number as ntasp,gpu-max-frequency-khz so this is only the
 * fallback when _DSD is unavailable. */
#define AGXW_T6000_CHIP_ID        0x6000u
#define AGXW_T6000_GPU_GENERATION 13u
#define AGXW_T6000_GPU_VARIANT    0x53u /* 'S' */
#define AGXW_T6000_MAX_FREQUENCY_KHZ 1296000u

/* Synthetic PCI-style identity reported through DxgkDdiGetVendorAndDevice, if
 * dxgkrnl asks. Advisory only -- see the header comment above. */
#define AGXW_PCI_VENDOR_ID 0x106Bu /* Apple Inc., real PCI-SIG assignment */
#define AGXW_PCI_DEVICE_ID 0x6020u

/* -------------------------------------------------------------------------
 * Allocation -- D3DDDI_ALLOCATIONINFO2::pPrivateDriverData.
 *
 * NOTE (CONTRACT.md SS3.3): LOW_VA and EXEC are deliberately absent. They are
 * VA-placement and mapping-protection properties, not allocation properties,
 * on AGX as much as on WDDM. LOW_VA -> ReserveGpuVirtualAddress
 * Minimum/MaximumAddress; EXEC -> D3DDDIGPUVIRTUALADDRESS_PROTECTION_TYPE
 * .Execute. enum drm_asahi_gem_flags upstream has exactly the two bits
 * mirrored below (kmd_uapi.h:258-261).
 * ------------------------------------------------------------------------- */

#define AGXW_ALLOC_PRIVATE_VERSION 1u

enum agxw_alloc_flags {
    /* Mirrors NTASI_KMD_UAPI_GEM_WRITEBACK. Set -> MmCached; clear ->
     * MmWriteCombined (the mapping AppleAgxGpu already implements,
     * ioctl_gem.c:166-317). */
    AGXW_ALLOC_WRITEBACK = (1u << 0),
    /* Mirrors NTASI_KMD_UAPI_GEM_VM_PRIVATE: bindable only in the VM of the
     * D3DKMT device that created it. Mutually exclusive with SHAREABLE. */
    AGXW_ALLOC_VM_PRIVATE = (1u << 1),
    /* Eligible for D3DKMTShareObjects / NT-handle sharing across processes. */
    AGXW_ALLOC_SHAREABLE = (1u << 2),
    /* BIT 3 IS PERMANENTLY RETIRED. It was AGXW_ALLOC_TIMESTAMP in contract
     * version 1 and is now AGXW_VAPROT_TIMESTAMP, a mapping property. Never
     * reuse this bit: a stale version 1 caller that sets it must fail
     * validation, not silently acquire some new meaning. */
    /* Refuse D3DKMTLock2 on this allocation; GPU-only. */
    AGXW_ALLOC_NO_CPU_MAP = (1u << 4),
    /* This allocation is a desktop primary.  WDDM forbids a primary from
     * being Cached, PermanentSysMem, Protected, ExistingSysMem, or
     * ExistingKernelSysMem.  Carry the identity explicitly so both UMD
     * primaries and dxgkrnl-created standard shared primaries reach the same
     * fail-closed KMD policy instead of trying to infer it from geometry. */
    AGXW_ALLOC_PRIMARY = (1u << 5),
    /* The KMD chose a 128-byte-aligned pitch for this standard surface rather
     * than the plain width*4 (AgxwStandardAllocationGeometry does this for
     * cross-adapter GDI textures). The row stride is therefore NOT width*4,
     * and any copy that assumes it is will shear the image by
     * (align128(width*4) - width*4) bytes per row -- measured as visible
     * diagonal tearing on the CDD blit path.
     *
     * Carried as a flag bit because struct agxw_alloc_private is a pinned
     * UMD/KMD blob that must not grow, and the choice is binary: the pitch is
     * either width*4 or its 128-byte round-up. */
    AGXW_ALLOC_PITCH_ALIGN128 = (1u << 6),
    /*
     * SCANOUT-DONOR ADOPTION (bits 7 and 8).
     *
     * Why this exists: a desktop primary must be created through the D3D
     * runtime's own device (pfnAllocateCb with Flags.Primary), while the only
     * memory DWM can render into is a Honeykrisp BO owned by DXVK's separate
     * D3DKMT device.  Every cross-device import of one into the other is
     * refused by dxgkrnl before the KMD is consulted (MEASURED: tagged local
     * import 242/242 E_INVALIDARG; D3DKMTShareObjects on a bare allocation
     * handle 0xc000000d).  So the two allocations are joined INSIDE the KMD
     * instead: the Honeykrisp BO declares itself a scanout-content donor at
     * create, the primary created immediately afterwards by the SAME PROCESS
     * adopts it, and the display path scans the donor's physical pages out
     * whenever that primary is the VidPn source.  No handle ever crosses a
     * device boundary.
     *
     * AGXW_ALLOC_SCANOUT_DONOR: this allocation offers itself as the content
     * donor for the next AGXW_ALLOC_ADOPT_EXISTING primary created by the
     * same process.  The KMD latches (process, allocation, size); the latch
     * holds ONE pending donor per process and is consumed by exactly one
     * adoption.  Requires SHAREABLE; WRITEBACK, VM_PRIVATE, NO_CPU_MAP,
     * PRIMARY, PITCH_ALIGN128 and ADOPT_EXISTING are all refused, keeping the
     * donor in the exact write-combined, CPU-visible class the display path
     * has proven.  Only the rebuilt Honeykrisp ICD emits this bit, and only
     * for the strictly validated Aurora tight-linear scanout image.
     */
    AGXW_ALLOC_SCANOUT_DONOR = (1u << 7),
    /*
     * AGXW_ALLOC_ADOPT_EXISTING: this primary's DISPLAYED CONTENT is the
     * donor latched by the current process.  The KMD validates the latch
     * (same process, donor still live, donor byte size equal to this plan's
     * 64 KiB-rounded size, donor not already adopted) and links the two; on
     * ANY mismatch the whole CreateAllocation fails -- a primary backed by
     * the wrong memory must never exist.  Requires PRIMARY (which already
     * enforces SHAREABLE and forbids WRITEBACK/VM_PRIVATE/NO_CPU_MAP);
     * PITCH_ALIGN128 is refused because the adopted scanout contract is the
     * exact width*4 pitch.  Only the Aurora D3D UMD emits this bit.
     */
    AGXW_ALLOC_ADOPT_EXISTING = (1u << 8),
    /*
     * AGXW_ALLOC_DIRECT_SCANOUT: one allocation is simultaneously the D3D
     * runtime primary, Honeykrisp render target, and DCP scanout surface.
     * GPU PTEs and the display page vector must resolve to this allocation's
     * same driver-owned native backing pages; no donor latch, adopter, hidden
     * allocation, or present-time copy exists on this path.
     *
     * Requires PRIMARY|SHAREABLE and the exact tight-pitch, CPU-visible,
     * noncached policy.  WRITEBACK, VM_PRIVATE, NO_CPU_MAP, PITCH_ALIGN128,
     * SCANOUT_DONOR, and ADOPT_EXISTING are refused.  Only the Aurora D3D UMD
     * emits this bit after validating the resource against the active mode.
     */
    AGXW_ALLOC_DIRECT_SCANOUT = (1u << 9),
    /*
     * Measured linear standard primary.  The user-mode driver declares that
     * the image backing this PRIMARY|SHAREABLE allocation is linear with
     * offset 0, rows of exactly width x 4 bytes (agxw_alloc_pitch with
     * PITCH_ALIGN128 clear) and at least pitch x height bytes, as measured
     * from the backend image (vkGetImageSubresourceLayout), and that the
     * allocation is that pitch x height rounded to 64 KiB.  No pitch value
     * is carried: width x 4 is the only legal pitch, and width, height and
     * format are in the standard descriptor (reserved).  Never combined with
     * PITCH_ALIGN128, DIRECT_SCANOUT, NO_CPU_MAP, WRITEBACK, VM_PRIVATE,
     * SCANOUT_DONOR or ADOPT_EXISTING.  A consumer built without this bit
     * refuses it through AGXW_ALLOC_FLAGS_ALL, so both sides fail closed.
     *
     * One tree (0.21.0.0): RESERVED, NOT ACCEPTED.  The kernel has no code
     * that checks the declared layout, and the user-mode driver does not
     * emit the bit (umd/compat/tritonResource.c, "First-draw build"), so it
     * stays out of AGXW_ALLOC_FLAGS_ALL and every consumer refuses it.  It
     * joins FLAGS_ALL only in the same commit as the kernel's check.
     */
    AGXW_ALLOC_LINEAR_TIGHT = (1u << 10),
    /*
     * AGXW_ALLOC_EXPLICIT_CPU_SYNC: VM-private, CPU-visible read-only or
     * executable command-memory allocation whose CPU writes are explicitly
     * declared in the submit v6 read_ranges vector before GPU use (or synced
     * as a whole via AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS on overflow). KMD
     * skips these allocations during the unconditional per-submit
     * CpuAuthShadow walk unless AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS is set.
     */
    AGXW_ALLOC_EXPLICIT_CPU_SYNC = (1u << 11)
};

#define AGXW_ALLOC_FLAG_RETIRED_TIMESTAMP (1u << 3)

#define AGXW_ALLOC_FLAGS_ALL                                                  \
    (AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_VM_PRIVATE | AGXW_ALLOC_SHAREABLE |    \
     AGXW_ALLOC_NO_CPU_MAP | AGXW_ALLOC_PRIMARY | AGXW_ALLOC_PITCH_ALIGN128 | \
     AGXW_ALLOC_SCANOUT_DONOR | AGXW_ALLOC_ADOPT_EXISTING |                   \
     AGXW_ALLOC_DIRECT_SCANOUT | AGXW_ALLOC_EXPLICIT_CPU_SYNC)

_Static_assert((AGXW_ALLOC_FLAGS_ALL & AGXW_ALLOC_LINEAR_TIGHT) == 0,
               "LINEAR_TIGHT is reserved until the kernel checks its layout");

/* Row stride in bytes for a linear standard surface of this width. */
static inline uint32_t agxw_alloc_pitch(uint32_t width, uint32_t flags)
{
    const uint32_t pitch = width * 4u;

    return (flags & AGXW_ALLOC_PITCH_ALIGN128) != 0u
               ? ((pitch + 127u) & ~127u)
               : pitch;
}

_Static_assert((AGXW_ALLOC_FLAGS_ALL & AGXW_ALLOC_FLAG_RETIRED_TIMESTAMP) == 0,
               "the retired timestamp bit must never be accepted again");

struct agxw_alloc_private {
    uint32_t version;     /* AGXW_ALLOC_PRIVATE_VERSION */
    uint32_t struct_size; /* sizeof(struct agxw_alloc_private) */
    uint64_t size;        /* requested bytes; KMD rounds up to AGXW_PAGE_SIZE */
    uint32_t flags;       /* enum agxw_alloc_flags */
    uint32_t align_log2;  /* 0 means AGXW_PAGE_BITS; must be >= AGXW_PAGE_BITS */
    uint64_t reserved;    /* 0, or an AGXW standard-allocation descriptor */
};

/*
 * GetStandardAllocationDriverData has no out-of-band cookie that survives
 * until CreateAllocation.  Preserve the geometry DescribeAllocation needs in
 * the existing 64-bit tail without changing the pinned UMD/KMD blob size.
 * Ordinary UMD allocations keep this field zero.  The compact descriptor is
 * deliberately limited to the linear standard surfaces this miniport emits:
 * 20-bit width, 20-bit height, and a 16-bit D3DDDIFORMAT wire value.
 */
#define AGXW_STANDARD_DESC_TAG UINT64_C(0xa7)
#define AGXW_STANDARD_DESC_BUFFER_TAG UINT64_C(0xa8)
#define AGXW_STANDARD_DESC_DIM_MASK UINT32_C(0x000fffff)
#define AGXW_STANDARD_DESC_FORMAT_MASK UINT32_C(0x0000ffff)

/*
 * PINNED SIZE -- this is a memory-safety property, not a convenience.
 *
 * The D3D runtime does NOT validate the value a UMD returns from
 * pfnCalcPrivateResourceSize / pfnCalcPrivateOpenResourceSize against what the
 * kernel then reads. If the two sides disagree, the kernel reads or writes off
 * the end of a runtime-owned buffer. So both sides assert the size rather than
 * computing it, and a WDK or contract bump that changes it is a build failure
 * on both sides instead of a pool corruption at runtime.
 */
#define AGXW_ALLOC_PRIVATE_SIZE 32u
_Static_assert(sizeof(struct agxw_alloc_private) == AGXW_ALLOC_PRIVATE_SIZE,
               "AGXW_ALLOC_PRIVATE_SIZE must match the struct it describes");

_Static_assert(offsetof(struct agxw_alloc_private, version) == 0, "alloc.version");
_Static_assert(offsetof(struct agxw_alloc_private, struct_size) == 4, "alloc.struct_size");
_Static_assert(offsetof(struct agxw_alloc_private, size) == 8, "alloc.size");
_Static_assert(offsetof(struct agxw_alloc_private, flags) == 16, "alloc.flags");
_Static_assert(offsetof(struct agxw_alloc_private, align_log2) == 20, "alloc.align_log2");
_Static_assert(offsetof(struct agxw_alloc_private, reserved) == 24, "alloc.reserved");
_Static_assert(sizeof(struct agxw_alloc_private) == 32, "sizeof alloc_private");

/* -------------------------------------------------------------------------
 * Resource -- DXGKARG_CREATECALLOCATION::pPrivateDriverData, i.e. the
 * RESOURCE-level blob, as distinct from the per-allocation blob above.
 *
 * This is what a D3D UMD returns the size of from pfnCalcPrivateResourceSize.
 * Honeykrisp does not use it (Vulkan has no resource/allocation split at this
 * layer) and passes size 0, which is legal.
 * ------------------------------------------------------------------------- */

#define AGXW_RESOURCE_PRIVATE_VERSION 1u

struct agxw_resource_private {
    uint32_t version;          /* AGXW_RESOURCE_PRIVATE_VERSION */
    uint32_t struct_size;      /* sizeof(struct agxw_resource_private) */
    uint32_t allocation_count; /* 1 normally; 2 for atomic scanout pair */
    uint32_t flags;            /* MBZ */
};

_Static_assert(offsetof(struct agxw_resource_private, version) == 0, "res.version");
_Static_assert(offsetof(struct agxw_resource_private, struct_size) == 4, "res.struct_size");
_Static_assert(offsetof(struct agxw_resource_private, allocation_count) == 8, "res.allocation_count");
_Static_assert(offsetof(struct agxw_resource_private, flags) == 12, "res.flags");
_Static_assert(sizeof(struct agxw_resource_private) == 16, "sizeof resource_private");

/* Same memory-safety argument as AGXW_ALLOC_PRIVATE_SIZE above. */
#define AGXW_RESOURCE_PRIVATE_SIZE 16u
_Static_assert(sizeof(struct agxw_resource_private) == AGXW_RESOURCE_PRIVATE_SIZE,
               "AGXW_RESOURCE_PRIVATE_SIZE must match the struct it describes");

/* v0.1 supports exactly one allocation per resource (CONTRACT.md SS3.6). */
#define AGXW_MAX_ALLOCATIONS_PER_RESOURCE 1u
/* Direct scanout is the one deliberately multi-allocation resource: the
 * Honeykrisp donor and dxgkrnl primary must enter in one AllocateCb. */
#define AGXW_ATOMIC_SCANOUT_ALLOCATIONS 2u

/* -------------------------------------------------------------------------
 * GPU virtual address regime (CONTRACT.md SS4).
 *
 * Model (a): WDDM 2.0 GpuMmu. Userspace keeps agx_va_alloc() and drives VA
 * through D3DKMTReserveGpuVirtualAddress / MapGpuVirtualAddress /
 * UpdateGpuVirtualAddress / FreeGpuVirtualAddress.
 * ------------------------------------------------------------------------- */

/* UAT geometry. MEASURED: pgtable.rs:39,47-63; agx_uat.h:68. */
#define AGXW_PAGE_BITS 14u
#define AGXW_PAGE_SIZE (UINT64_C(1) << AGXW_PAGE_BITS) /* 16384 */
#define AGXW_PAGE_MASK (AGXW_PAGE_SIZE - 1u)
#define AGXW_VA_BITS 39u                    /* UAT_IAS */
#define AGXW_PAGE_TABLE_LEVELS 3u           /* UAT_LEVELS */
#define AGXW_PT_INDEX_BITS 11u              /* UAT_LVBIT = UAT_PGBIT - PTE_BIT */
#define AGXW_PT_ROOT_INDEX_BITS 3u          /* 39 - 14 - 11 - 11 */

_Static_assert(AGXW_PAGE_BITS + AGXW_PT_INDEX_BITS + AGXW_PT_INDEX_BITS +
                       AGXW_PT_ROOT_INDEX_BITS ==
                   AGXW_VA_BITS,
               "UAT level bit budget must reconstruct the 39-bit input address size");

/* The host page size WDDM counts D3DDDI_MAPGPUVIRTUALADDRESS::OffsetInPages
 * and SizeInPages in. See CONTRACT.md SS4.6 for why this matters. */
#define AGXW_WDDM_PAGE_SIZE UINT64_C(4096)
#define AGXW_PAGES_PER_UAT_PAGE (AGXW_PAGE_SIZE / AGXW_WDDM_PAGE_SIZE) /* 4 */
#define AGXW_WDDM_LARGE_PAGE_BITS 16u
#define AGXW_WDDM_LARGE_PAGE_SIZE \
    (UINT64_C(1) << AGXW_WDDM_LARGE_PAGE_BITS) /* 65536 */
#define AGXW_WDDM_LARGE_PAGE_MASK (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)
#define AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE \
    (AGXW_WDDM_LARGE_PAGE_SIZE / AGXW_PAGE_SIZE) /* 4 */

/*
 * VidMm aperture address space advertised by the first WDDM 2.0 bring-up.
 *
 * This is an address-space/commit ceiling, not a claim of dedicated VRAM:
 * every committed page is still system memory mapped through the UAT.  Keep
 * the initial window deliberately bounded to the source-proven 1 GiB used by
 * the working UTM/virtio-gpu WDDM driver.  It can grow later with measured
 * allocation pressure, but it must never be left zero: a zero-sized sole
 * segment is not a usable VidMm topology.
 */
#define AGXW_APERTURE_SEGMENT_SIZE UINT64_C(0x40000000) /* 1 GiB */

_Static_assert(AGXW_PAGES_PER_UAT_PAGE == 4, "four 4 KiB WDDM pages per UAT page");
_Static_assert(AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE == 4,
               "four native UAT pages per 64 KiB WDDM page");
_Static_assert(AGXW_APERTURE_SEGMENT_SIZE != 0u &&
                   (AGXW_APERTURE_SEGMENT_SIZE % AGXW_WDDM_PAGE_SIZE) == 0u &&
                   (AGXW_APERTURE_SEGMENT_SIZE % AGXW_PAGE_SIZE) == 0u,
               "VidMm aperture must be nonzero and page aligned");

/* User GPU VA window. MEASURED agxkmd_validate.h:48-50, published verbatim as
 * drm_asahi_params_global vm_start / vm_end / vm_kernel_min_size. */
#define AGXW_VM_USER_START UINT64_C(0x0000000000004000)
#define AGXW_VM_USER_END UINT64_C(0x0000007fffff8000)
#define AGXW_VM_KERNEL_MIN_SIZE UINT64_C(0x0000000020000000) /* 512 MiB */

/* A single 16 KiB kernel/firmware page carved out of the MIDDLE of the user
 * window. MEASURED: AgxkmdUatKernelRangeValid classifies it as
 * AgxkmdUatKernelGpuSharedRw (uat.c:667-703, citing agx_initdata.h:1055).
 *
 * This is the single easiest thing to get wrong in the VA plan: code that
 * assumes [vm_start, vm_end) is one unbroken region is WRONG. The miniport
 * reports it through DXGK_DRIVERCAPS::InternalGpuVirtualAddressRangeStart/End
 * so VidMm never hands it out, but the assumption must still be fixed. */
#define AGXW_VM_KERNEL_CARVEOUT_BASE UINT64_C(0x0000002000000000)
#define AGXW_VM_KERNEL_CARVEOUT_SIZE AGXW_PAGE_SIZE

_Static_assert(AGXW_VM_KERNEL_CARVEOUT_BASE > AGXW_VM_USER_START &&
                   AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE <
                       AGXW_VM_USER_END,
               "the kernel carve-out really is inside the user VA window");

/* Driver-defined protection bits, carried in the UINT64 DriverProtection
 * field of D3DDDI_RESERVEGPUVIRTUALADDRESS, D3DDDI_MAPGPUVIRTUALADDRESS and
 * D3DDDI_UPDATEGPUVIRTUALADDRESS_OPERATION::MapProtect.
 *
 * Read/write/execute themselves live in the architected
 * D3DDDIGPUVIRTUALADDRESS_PROTECTION_TYPE bitfield, not here. Only the AGX
 * concepts WDDM has no field for appear below. */
enum agxw_va_protection {
    /* == NTASI_KMD_UAPI_BIND_SINGLE_PAGE (kmd_uapi.h:294): repeat one physical
     * page across the whole mapped range. */
    AGXW_VAPROT_SINGLE_PAGE = (UINT64_C(1) << 0),
    /* BIND_WRITE without BIND_READ. WDDM's Protection has no write-only
     * encoding; AGX's AP bits do. */
    AGXW_VAPROT_WRITE_ONLY = (UINT64_C(1) << 1),
    /* Range is USC-executable: a hint letting the KMD validate that a queue's
     * usc_exec_base and its 32-bit offset window stay inside a real
     * reservation. */
    AGXW_VAPROT_USC = (UINT64_C(1) << 2),
    /*
     * == DRM_ASAHI_BIND_OBJECT_USAGE_TIMESTAMPS. Replaces GEM_BIND_OBJECT
     * entirely (CONTRACT.md SS3.5).
     *
     * Setting this on a D3DKMTMapGpuVirtualAddress additionally binds the same
     * (allocation, offset, size) subrange into the FIRMWARE's address space so
     * the GPU can write timestamps into it, which is exactly what Asahi's
     * map_timestamp_buffer(bo, offset..end) does (file.rs:842). Clearing it --
     * i.e. FreeGpuVirtualAddress or UPDATEGPUVIRTUALADDRESS_UNMAP over the same
     * range -- is the UNBIND.
     *
     * At most ONE timestamp mapping may exist per allocation at a time, so that
     * drm_asahi_timestamp{handle, offset} resolves unambiguously. A second one
     * is refused rather than silently aliasing the first.
     */
    AGXW_VAPROT_TIMESTAMP = (UINT64_C(1) << 3)
};

#define AGXW_VAPROT_ALL                                                       \
    (AGXW_VAPROT_SINGLE_PAGE | AGXW_VAPROT_WRITE_ONLY | AGXW_VAPROT_USC |     \
     AGXW_VAPROT_TIMESTAMP)

/* Validate a DriverProtection value against the mapping it accompanies.
 * `is_map` distinguishes a map/map-protect operation from an unmap. Returns 0
 * on success, -1 on any violation. */
int agxw_va_protection_validate(uint64_t driver_protection, uint64_t base,
                                uint64_t size, int is_map);

/* -------------------------------------------------------------------------
 * Context -- D3DKMT_CREATECONTEXTVIRTUAL::pPrivateDriverData.
 * One D3DKMT context == one AGX command queue.
 * ------------------------------------------------------------------------- */

#define AGXW_CONTEXT_PRIVATE_VERSION 1u

/* This context exists only to give D3DKMTUpdateGpuVirtualAddress the render-
 * context interlock required by WDDM. It owns the parent VM, but deliberately
 * has no AGX WorkQueue until VidMm publishes that VM's root page table. */
#define AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK 0x00000001u
#define AGXW_CONTEXT_PRIVATE_FLAGS_KNOWN \
    AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK

/* Mirrors enum ntasi_kmd_uapi_priority (kmd_uapi.h:373-378). */
enum agxw_queue_priority {
    AGXW_PRIORITY_LOW = 0,
    AGXW_PRIORITY_MEDIUM = 1,
    AGXW_PRIORITY_HIGH = 2,
    AGXW_PRIORITY_REALTIME = 3
};

struct agxw_context_private {
    uint32_t version;       /* AGXW_CONTEXT_PRIVATE_VERSION */
    uint32_t struct_size;   /* sizeof(struct agxw_context_private) */
    uint32_t priority;      /* enum agxw_queue_priority */
    uint32_t flags;         /* AGXW_CONTEXT_PRIVATE_FLAG_* */
    uint64_t usc_exec_base; /* == drm_asahi_queue_create.usc_exec_base.
                             * MUST be AGXW_PAGE_SIZE aligned and MUST lie
                             * inside a VA reservation this device owns. */
};

_Static_assert(offsetof(struct agxw_context_private, version) == 0, "ctx.version");
_Static_assert(offsetof(struct agxw_context_private, struct_size) == 4, "ctx.struct_size");
_Static_assert(offsetof(struct agxw_context_private, priority) == 8, "ctx.priority");
_Static_assert(offsetof(struct agxw_context_private, flags) == 12, "ctx.flags");
_Static_assert(offsetof(struct agxw_context_private, usc_exec_base) == 16, "ctx.usc_exec_base");
_Static_assert(sizeof(struct agxw_context_private) == 24, "sizeof context_private");

/* Byte-compatible with struct ntasi_kmd_uapi_queue_create's tail
 * (priority at +8, usc_exec_base at +16) so the KMD's translation is a field
 * copy, not a re-layout. */
_Static_assert(offsetof(struct agxw_context_private, priority) == 8,
               "context_private.priority must sit where queue_create.priority does");
_Static_assert(offsetof(struct agxw_context_private, usc_exec_base) == 16,
               "context_private.usc_exec_base must sit where queue_create's does");

/* -------------------------------------------------------------------------
 * HANDLE DENSITY -- read this before writing any loop over handles.
 *
 * D3DKMT_HANDLE is minted by VidMm, NOT by this driver. Its values are LARGE
 * and SPARSE: observed around 2^30, with no relationship to allocation order
 * and no upper bound below UINT32_MAX. A D3DKMT_HANDLE is an opaque token to
 * be looked up, never an array index and never a loop bound.
 *
 * This is not a theoretical caveat. Task #11 found two live loops that iterate
 * 0..max_handle calling util_sparse_array_get(), which ALLOCATES per index
 * (agx_device.c:835, agx_bo.c:245). Those are harmless against DRM's dense
 * handles and become an unbounded OOM walk against one D3DKMT handle. Their
 * fix -- keep AGX's dense space in bo->handle and the D3DKMT handle in
 * bo->uapi_handle -- is the pattern any consumer should copy.
 *
 * Where D3DKMT handles appear in this contract, they are ALWAYS lookup tokens:
 *   struct agxw_sync::handle             (a monitored fence)
 *   struct agxw_submit_private::result_allocation
 *   drm_asahi_timestamp::handle          (the allocation, see SS3.5)
 *
 * The AGXW_MAX_* ceilings below bound how many objects may exist AT ONCE. They
 * are emphatically NOT a bound on handle VALUES.
 * ------------------------------------------------------------------------- */

/* True iff `handle` is a syntactically plausible D3DKMT_HANDLE. This is a
 * null/sentinel check only -- there is deliberately no range check, because
 * there is no legitimate range to check against. */
int agxw_handle_is_plausible(uint32_t handle);

/* Object-count ceilings inherited from AppleAgxGpu's fixed object tables
 * (MEASURED agxkmd_objtable.h). Exceeding one is a hard failure, not
 * back-pressure. */
#define AGXW_MAX_DEVICES 63u  /* UAT contexts 1..63; context 0 is firmware */
#define AGXW_MAX_CONTEXTS 256u
#define AGXW_MAX_ALLOCATIONS 32768u
#define AGXW_MAX_BINDINGS 8192u

/* -------------------------------------------------------------------------
 * User-mode driver registration (CONTRACT.md SS13).
 *
 * UMD loading is two independent steps. Step 1 selects the FILE by RUNTIME
 * version -- an index into the miniport's registration table, matching
 * KMTUMDVERSION { KMTUMDVERSION_DX9=0, DX10=1, DX11=2, DX12=3 } (MEASURED
 * d3dkmthk.h:1830-1839). Step 2 negotiates the DDI in user mode after load,
 * via pfnGetSupportedVersions.
 *
 * Because the two steps are independent, registering one DLL at BOTH the DX10
 * and DX11 indices costs nothing and gives two independent chances for one
 * registry value to be right. The miniport does exactly that.
 * ------------------------------------------------------------------------- */

#define AGXW_UMD_INDEX_DX9 0u
#define AGXW_UMD_INDEX_DX10 1u
#define AGXW_UMD_INDEX_DX11 2u
#define AGXW_UMD_INDEX_DX12 3u

/* Bitmask of KMTUMDVERSION indices the miniport registers D3D UMDs at
 * (DX10=1, DX11=2 -> AuroraD3D11, DX12=3 -> AuroraD3D12). */
#define AGXW_UMD_REGISTERED_INDEX_MASK                                        \
    ((1u << AGXW_UMD_INDEX_DX10) | (1u << AGXW_UMD_INDEX_DX11) |              \
     (1u << AGXW_UMD_INDEX_DX12))

/* Memory segments (CONTRACT.md SS5.3). Segment 1 remains the system-memory
 * aperture. Segment 2 is a disjoint firmware-reserved AGBP range whose VidMm
 * placements are natively representable by AGX's 16-KiB leaves. */
#define AGXW_SEGMENT_APERTURE 1u
#define AGXW_SEGMENT_LOCAL 2u
#define AGXW_SEGMENT_COUNT 2u

/* Node topology:
 *   Node 0: 3D/Compute (AGX VDM + CDM + paging companion)
 *   Node 1: Video Decode (Apple AVD telemetry / Task Manager engine)
 *   Node 2: Video Encode (Apple AVE telemetry / Task Manager engine)
 *   Node 3: Copy (DMA / copy telemetry / Task Manager engine)
 *   Node 4: Video Processing (color/scale/post-proc telemetry / Task Manager engine) */
#define AGXW_NODE_COUNT            5u
#define AGXW_NODE_3D               0u
#define AGXW_NODE_VIDEO_DECODE     1u
#define AGXW_NODE_VIDEO_ENCODE     2u
#define AGXW_NODE_COPY             3u
#define AGXW_NODE_VIDEO_PROCESSING 4u

/* Video node DMA private data carried in SubmitCommandVirtual/SubmitCommand
 * pDmaBufferPrivateData for Nodes 1 & 2. */
#define AGXW_VIDEO_DMA_MAGIC    0x56444D41u /* 'AMDV', little-endian */
#define AGXW_VIDEO_DMA_VERSION  1u
#define AGXW_VIDEO_DMA_OP_NOOP  0u
#define AGXW_VIDEO_DMA_OP_BEGIN 1u

struct agxw_video_dma_private {
    uint32_t magic;       /* AGXW_VIDEO_DMA_MAGIC */
    uint32_t version;     /* AGXW_VIDEO_DMA_VERSION */
    uint32_t op;          /* AGXW_VIDEO_DMA_OP_* */
    uint32_t timeout_ms;  /* clamped to [50, 1500] ms */
    uint64_t tag;         /* caller token matched by AGXW_ESC_VIDEO_COMPLETE */
};

_Static_assert(offsetof(struct agxw_video_dma_private, magic) == 0,
               "video_dma.magic");
_Static_assert(offsetof(struct agxw_video_dma_private, version) == 4,
               "video_dma.version");
_Static_assert(offsetof(struct agxw_video_dma_private, op) == 8,
               "video_dma.op");
_Static_assert(offsetof(struct agxw_video_dma_private, timeout_ms) == 12,
               "video_dma.timeout_ms");
_Static_assert(offsetof(struct agxw_video_dma_private, tag) == 16,
               "video_dma.tag");
_Static_assert(sizeof(struct agxw_video_dma_private) == 24,
               "sizeof video_dma_private");

/* -------------------------------------------------------------------------
 * Submission -- D3DKMT_SUBMITCOMMAND.
 * ------------------------------------------------------------------------- */

#define AGXW_DMA_MAGIC 0x314D4441u /* 'ADM1', little-endian */

/* Head of the buffer D3DKMT_SUBMITCOMMAND::Commands points at. Followed
 * immediately by cmdbuf_size bytes of the verbatim AGX flat command stream
 * (struct ntasi_kmd_uapi_cmd_header + payload, repeated) that
 * DRM_IOCTL_ASAHI_SUBMIT takes today. The miniport does not rewrite it. */
struct agxw_dma_header {
    uint32_t magic;       /* AGXW_DMA_MAGIC */
    uint32_t header_size; /* sizeof(struct agxw_dma_header) */
    uint32_t cmdbuf_size; /* <= AGXW_MAX_CMDBUF_BYTES */
    uint32_t reserved;    /* MBZ */
};

_Static_assert(offsetof(struct agxw_dma_header, magic) == 0, "dma.magic");
_Static_assert(offsetof(struct agxw_dma_header, header_size) == 4, "dma.header_size");
_Static_assert(offsetof(struct agxw_dma_header, cmdbuf_size) == 8, "dma.cmdbuf_size");
_Static_assert(offsetof(struct agxw_dma_header, reserved) == 12, "dma.reserved");
_Static_assert(sizeof(struct agxw_dma_header) == 16, "sizeof dma_header");

/* MEASURED agxkmd_validate.h:46-47. */
#define AGXW_MAX_CMDBUF_BYTES (16u * 1024u * 1024u)
#define AGXW_MAX_SYNCS_PER_SUBMIT 64u

/* Mirrors struct ntasi_kmd_uapi_sync (kmd_uapi.h:412-416) field for field,
 * except `handle` is a D3DKMT_HANDLE naming a monitored fence rather than a
 * DRM syncobj handle. Same size, same offsets, deliberately. */
enum agxw_sync_type {
    AGXW_SYNC_BINARY = 0,  /* == NTASI_KMD_UAPI_SYNC_SYNCOBJ */
    AGXW_SYNC_TIMELINE = 1 /* == NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ */
};

struct agxw_sync {
    uint32_t sync_type;      /* enum agxw_sync_type */
    uint32_t handle;         /* D3DKMT_HANDLE of a monitored fence */
    uint64_t timeline_value; /* meaningful only for AGXW_SYNC_TIMELINE */
};

_Static_assert(offsetof(struct agxw_sync, sync_type) == 0, "sync.sync_type");
_Static_assert(offsetof(struct agxw_sync, handle) == 4, "sync.handle");
_Static_assert(offsetof(struct agxw_sync, timeline_value) == 8, "sync.timeline_value");
_Static_assert(sizeof(struct agxw_sync) == 16, "sizeof agxw_sync");

#define AGXW_SUBMIT_PRIVATE_VERSION_V1 1u
#define AGXW_SUBMIT_PRIVATE_VERSION_V2 2u
#define AGXW_SUBMIT_PRIVATE_VERSION_V3 3u
#define AGXW_SUBMIT_PRIVATE_VERSION_V4 4u
#define AGXW_SUBMIT_PRIVATE_VERSION_V5 5u
#define AGXW_SUBMIT_PRIVATE_VERSION_V6 6u
/* Version 5 is the Vulkan default.  It keeps version 3's complete lifetime
 * read set and adds a separate, precise CPU-dirty synchronization set. */
#define AGXW_SUBMIT_PRIVATE_VERSION AGXW_SUBMIT_PRIVATE_VERSION_V5

/* Version 2 turns the old MBZ word into a bounded capability declaration.
 * The UMD sets this bit only after enumerating every shader/fixed-function GPU
 * output into the command stream's attachment records. */
#define AGXW_SUBMIT_WRITE_SET_COMPLETE 0x00000001u
#define AGXW_SUBMIT_READ_SET_COMPLETE  0x00000002u
#define AGXW_SUBMIT_CLEAN_SET_COMPLETE 0x00000004u
/* Version 5 producers set this only after a full host barrier orders every
 * legal CPU writer before D3DKMTSubmitCommand. */
#define AGXW_SUBMIT_HOST_WRITES_RELEASED 0x00000008u
/* Negotiated v6 only: every possible primary write in this one hardware
 * command is covered by its write vector. Not a claim about private scratch. */
#define AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE 0x00000010u
/* Negotiated v6 only: UMD overflowed the bounded read_ranges vector for
 * AGXW_ALLOC_EXPLICIT_CPU_SYNC command-memory allocations in this submit; KMD
 * must include explicit-sync allocations in its pre-submit CpuAuthShadow walk
 * for this submission. */
#define AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS  0x00000020u
#define AGXW_SUBMIT_FLAGS_ALL \
    (AGXW_SUBMIT_WRITE_SET_COMPLETE | AGXW_SUBMIT_READ_SET_COMPLETE | \
     AGXW_SUBMIT_CLEAN_SET_COMPLETE)
#define AGXW_SUBMIT_V5_FLAGS_ALL \
    (AGXW_SUBMIT_FLAGS_ALL | AGXW_SUBMIT_HOST_WRITES_RELEASED)

/* A version-3 submit names a bounded, canonical superset of every CPU-writable
 * GPU range which firmware may read.  Publishing mapped BOs whole is legal and
 * deliberately preserves native 64-KiB allocation efficiency; omitting a
 * potentially CPU-dirty read is not. */
#define AGXW_MAX_READ_RANGES_PER_SUBMIT 256u

struct agxw_submit_read_range {
    uint64_t gpu_va;
    uint64_t length;
};

_Static_assert(offsetof(struct agxw_submit_read_range, gpu_va) == 0,
               "read_range.gpu_va");
_Static_assert(offsetof(struct agxw_submit_read_range, length) == 8,
               "read_range.length");
_Static_assert(sizeof(struct agxw_submit_read_range) == 16,
               "sizeof submit_read_range");

/* D3DKMT_SUBMITCOMMAND::pPrivateDriverData. The sync array follows inline:
 * in_sync_count input syncs first, then out_sync_count output syncs.
 *
 * WARNING: in_sync_count MUST be 0 in contract version 1. AppleAgxGpu's
 * submit path rejects a non-zero input sync count with STATUS_NOT_SUPPORTED
 * (MEASURED submit.c:629-630) and this front end inherits that gap. Express
 * input dependencies with D3DKMTWaitForSynchronizationObjectFromGpu on the
 * context immediately before SubmitCommand -- which is the idiomatic WDDM
 * shape regardless, and remains the recommendation after the gap closes. */
struct agxw_submit_private {
    uint32_t version;           /* AGXW_SUBMIT_PRIVATE_VERSION */
    uint32_t struct_size;       /* sizeof(struct agxw_submit_private) */
    uint32_t in_sync_count;     /* MUST be 0 in contract version 1 */
    uint32_t out_sync_count;
    uint32_t result_allocation; /* D3DKMT_HANDLE of the per-submit result BO,
                                 * or 0 for none */
    uint32_t flags;             /* AGXW_SUBMIT_*; MBZ in version 1 */
    /* struct agxw_sync syncs[in_sync_count + out_sync_count]; */
};

/* Version 3 extends the fixed header.  read ranges immediately follow this
 * header; any agxw_sync records follow the read-range vector.  Keeping the v2
 * prefix byte-for-byte stable permits an old direct-only UMD to fail closed
 * only when fallback-shadow coherency actually requires the new declaration. */
struct agxw_submit_private_v3 {
    struct agxw_submit_private base;
    uint32_t read_range_count;
    uint32_t reserved;
    /* struct agxw_submit_read_range read_ranges[read_range_count]; */
    /* struct agxw_sync syncs[base.in_sync_count + base.out_sync_count]; */
};

#define AGXW_MAX_PRIMARY_WRITE_RANGES 20u
#define AGXW_MAX_PRIMARY_WRITE_PAGES 16384u /* 256 MiB at native 16 KiB */
#define AGXW_MAX_PRIMARY_REFERENCE_PAGES (2u * AGXW_MAX_PRIMARY_WRITE_PAGES)
/* v6 is deliberately independent of v5's clean-set optimization. The complete
 * read vector precedes the primary-write vector; no sync/clean/fence tail.
 * Writes are actual user GPU VAs, not runtime handles or physical pages. */
struct agxw_submit_private_v6 {
    struct agxw_submit_private base;
    uint32_t read_range_count;
    uint32_t primary_write_range_count;
};
_Static_assert(sizeof(struct agxw_submit_private_v6) == 32, "sizeof submit v6");
_Static_assert(offsetof(struct agxw_submit_private_v6, primary_write_range_count) == 28,
               "submit v6 primary writes");

/* Version 5 separates two properties which version 3 conservatively folded
 * together:
 *
 *   read_ranges  retain every possibly referenced backing page until the
 *                submission retires;
 *   clean_ranges name only CPU-dirty bytes which require the host-to-device
 *                cache/shadow ownership handoff before this submission.
 *
 * Both vectors are independently canonical.  The complete read vector comes
 * first, followed immediately by the complete clean vector and then any
 * legacy agxw_sync records.  A producer which cannot prove a precise clean
 * set publishes read_ranges again as clean_ranges. */
struct agxw_submit_private_v5 {
    struct agxw_submit_private base;
    uint32_t read_range_count;
    uint32_t clean_range_count;
    /* struct agxw_submit_read_range read_ranges[read_range_count]; */
    /* struct agxw_submit_read_range clean_ranges[clean_range_count]; */
    /* struct agxw_sync syncs[base.in_sync_count + base.out_sync_count]; */
};

/* Version 4 lets a D3D12 UMD describe the placement-fence operations which
 * bracket one normal WDDM submit.  The KMD accepts an unsatisfied wait
 * without blocking Dxgkrnl's SubmitCommand callback, preserves per-context
 * FIFO order, and publishes the DMA buffer only after every wait is ready.
 * Later version-3 packets join the same context FIFO, so a dependency-free
 * submit cannot overtake a deferred version-4 head. Signal records let the
 * completion path rescan monitored-fence waiters after the GPU has made the
 * corresponding CurrentValue store visible.
 *
 * Records are ordered after the exact read-range vector and before the legacy
 * agxw_sync vector.  A record names GPU virtual addresses supplied by the
 * D3D12 runtime in D3D12DDI_FENCE; it never carries a private allocation or
 * escape handle. */
#define AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT 64u

#define AGXW_SUBMIT_FENCE_WAIT           0x00000001u
#define AGXW_SUBMIT_FENCE_SIGNAL         0x00000002u
#define AGXW_SUBMIT_FENCE_BOTTOM_OF_PIPE 0x00000004u
#define AGXW_SUBMIT_FENCE_FLAGS_ALL \
    (AGXW_SUBMIT_FENCE_WAIT | AGXW_SUBMIT_FENCE_SIGNAL | \
     AGXW_SUBMIT_FENCE_BOTTOM_OF_PIPE)

struct agxw_submit_fence_dependency {
    uint64_t current_gpu_va;
    uint64_t monitored_gpu_va;
    uint64_t value;
    uint32_t flags;
    uint32_t reserved;
};

struct agxw_submit_private_v4 {
    struct agxw_submit_private base;
    uint32_t read_range_count;
    uint32_t fence_dependency_count;
    uint32_t reserved0;
    uint32_t reserved1;
    /* struct agxw_submit_read_range read_ranges[read_range_count]; */
    /* struct agxw_submit_fence_dependency
     *     fence_dependencies[fence_dependency_count]; */
    /* struct agxw_sync syncs[base.in_sync_count + base.out_sync_count]; */
};

_Static_assert(offsetof(struct agxw_submit_private, version) == 0, "submit.version");
_Static_assert(offsetof(struct agxw_submit_private, struct_size) == 4, "submit.struct_size");
_Static_assert(offsetof(struct agxw_submit_private, in_sync_count) == 8, "submit.in_sync_count");
_Static_assert(offsetof(struct agxw_submit_private, out_sync_count) == 12, "submit.out_sync_count");
_Static_assert(offsetof(struct agxw_submit_private, result_allocation) == 16, "submit.result_allocation");
_Static_assert(offsetof(struct agxw_submit_private, flags) == 20, "submit.flags");
_Static_assert(sizeof(struct agxw_submit_private) == 24, "sizeof submit_private");
_Static_assert(offsetof(struct agxw_submit_private_v3, read_range_count) == 24,
               "submit_v3.read_range_count");
_Static_assert(offsetof(struct agxw_submit_private_v3, reserved) == 28,
               "submit_v3.reserved");
_Static_assert(sizeof(struct agxw_submit_private_v3) == 32,
               "sizeof submit_private_v3");
_Static_assert(offsetof(struct agxw_submit_private_v5, read_range_count) == 24,
               "submit_v5.read_range_count");
_Static_assert(offsetof(struct agxw_submit_private_v5, clean_range_count) == 28,
               "submit_v5.clean_range_count");
_Static_assert(sizeof(struct agxw_submit_private_v5) == 32,
               "sizeof submit_private_v5");
_Static_assert(offsetof(struct agxw_submit_fence_dependency,
                        current_gpu_va) == 0,
               "fence_dependency.current_gpu_va");
_Static_assert(offsetof(struct agxw_submit_fence_dependency,
                        monitored_gpu_va) == 8,
               "fence_dependency.monitored_gpu_va");
_Static_assert(offsetof(struct agxw_submit_fence_dependency, value) == 16,
               "fence_dependency.value");
_Static_assert(offsetof(struct agxw_submit_fence_dependency, flags) == 24,
               "fence_dependency.flags");
_Static_assert(offsetof(struct agxw_submit_fence_dependency, reserved) == 28,
               "fence_dependency.reserved");
_Static_assert(sizeof(struct agxw_submit_fence_dependency) == 32,
               "sizeof submit_fence_dependency");
_Static_assert(offsetof(struct agxw_submit_private_v4, read_range_count) == 24,
               "submit_v4.read_range_count");
_Static_assert(offsetof(struct agxw_submit_private_v4,
                        fence_dependency_count) == 28,
               "submit_v4.fence_dependency_count");
_Static_assert(offsetof(struct agxw_submit_private_v4, reserved0) == 32,
               "submit_v4.reserved0");
_Static_assert(offsetof(struct agxw_submit_private_v4, reserved1) == 36,
               "submit_v4.reserved1");
_Static_assert(sizeof(struct agxw_submit_private_v4) == 40,
               "sizeof submit_private_v4");

/* -------------------------------------------------------------------------
 * Escapes -- D3DKMT_ESCAPE::pPrivateDriverData.
 *
 * Three operations, all pure device-property reads with no WDDM
 * equivalent. Nothing that allocates, binds, submits or synchronises goes
 * through an escape; see CONTRACT.md SS1 for why that rule exists.
 * ------------------------------------------------------------------------- */

#define AGXW_ESCAPE_MAGIC 0x45584741u /* 'AGXE', little-endian */
#define AGXW_ESCAPE_VERSION 1u

enum agxw_escape_op {
    AGXW_ESC_GET_PARAMS = 0, /* payload: struct ntasi_kmd_uapi_params_global, or on
                              * G17 struct agxw_g17_params_global; the size is
                              * the identity's params_blob_size */
    AGXW_ESC_GET_TIME = 1,   /* payload: struct ntasi_kmd_uapi_get_time */
    /* Backing-pool availability. A pure device-property read like the other
     * two -- it allocates nothing, binds nothing and synchronises nothing --
     * and it exists because the ICD otherwise has NO way to learn how much of
     * the shared AGBP carveout is actually free. Without it hk can only report
     * a synthetic per-process heap budget, and every value is wrong: too low
     * refuses the compositor's scanout primary outright, too high lets DXVK's
     * chunk cache grow into the pool until the SECOND full-screen primary
     * cannot be backed (measured: leased 59839/65536, DWM's 2nd 3024x1964
     * create fails E_INVALIDARG and it tears down its device). */
    AGXW_ESC_GET_POOL = 2,   /* payload: struct agxw_escape_pool */
    /* Op 3 is reserved for VM_STATUS; it is not implemented or admitted. */
    AGXW_ESC_QUERY_ALLOCATION = 4, /* payload: struct agxw_allocation_info */
    AGXW_ESC_G13_PRESENT_FB = 5,
    AGXW_ESC_G13_PERF = 6,
    AGXW_ESC_VIDEO_COMPLETE = 7, /* payload: struct agxw_video_complete */
    AGXW_ESC_OP_COUNT = 8
};

struct agxw_video_complete {
    uint32_t node_ordinal; /* 1..AGXW_NODE_COUNT-1 (Decode/Encode/Copy/VideoProc) */
    uint32_t flags;        /* MBZ */
    uint64_t tag;          /* matches agxw_video_dma_private::tag */
};

_Static_assert(offsetof(struct agxw_video_complete, node_ordinal) == 0,
               "video_complete.node_ordinal");
_Static_assert(offsetof(struct agxw_video_complete, flags) == 4,
               "video_complete.flags");
_Static_assert(offsetof(struct agxw_video_complete, tag) == 8,
               "video_complete.tag");
_Static_assert(sizeof(struct agxw_video_complete) == 16,
               "sizeof video_complete");

struct agxw_g13_perf_info {
    uint32_t valid;
    uint32_t hwdata_a_size;
    uint32_t max_freq_mhz;
    uint32_t freq_mhz_int;
    uint32_t temp_c;
    uint32_t avg_power_mw;
    uint64_t update_ts;
    uint32_t head_words[24];
};

struct agxw_g13_present_fb {
    uint64_t user_va;
    uint32_t width;
    uint32_t height;
    uint32_t row_pitch;
    uint32_t allocation;
    uint32_t reserved0;
    uint32_t reserved1;
};
_Static_assert(sizeof(struct agxw_g13_present_fb) == 32, "g13_present_fb.size");

/* Device-scoped, read-only metadata for an allocation opened by the caller.
 * This is the wire contract consumed by G17 Mesa's allocation-info v1.
 * The handle is a process-local D3DKMT_HANDLE, never a kernel pointer.
 * Output geometry and flags come from the KMD's immutable allocation plan,
 * not the sharer's untrusted private allocation blob. Output fields are MBZ
 * on input. No mapping, residency or permission is granted by this query. */
#define AGXW_ALLOCATION_INFO_VERSION 1u
struct agxw_allocation_info {
    uint32_t version;
    uint32_t struct_size;
    uint32_t allocation;
    uint32_t flags;
    uint64_t requested_size;
    uint64_t allocation_size;
};
_Static_assert(sizeof(struct agxw_allocation_info) == 32, "allocation_info.size");
_Static_assert(offsetof(struct agxw_allocation_info, version) == 0, "allocation_info.version");
_Static_assert(offsetof(struct agxw_allocation_info, struct_size) == 4, "allocation_info.struct_size");
_Static_assert(offsetof(struct agxw_allocation_info, allocation) == 8, "allocation_info.allocation");
_Static_assert(offsetof(struct agxw_allocation_info, flags) == 12, "allocation_info.flags");
_Static_assert(offsetof(struct agxw_allocation_info, requested_size) == 16, "allocation_info.requested_size");
_Static_assert(offsetof(struct agxw_allocation_info, allocation_size) == 24, "allocation_info.allocation_size");

/* Free/total are in pool pages of page_size bytes. cached/noncached are the
 * two zones; a scanout donor must come from the noncached zone, so the client
 * needs them separately rather than as one total. */
struct agxw_escape_pool {
    uint32_t page_size;
    uint32_t total_pages;
    uint32_t leased_pages;
    uint32_t cached_free_pages;
    uint32_t noncached_free_pages;
    uint32_t noncached_largest_free_run;
    uint32_t reserved0;
    uint32_t reserved1;
};

_Static_assert(sizeof(struct agxw_escape_pool) == 32, "sizeof escape_pool");

struct agxw_escape_header {
    uint32_t magic;        /* AGXW_ESCAPE_MAGIC */
    uint32_t version;      /* AGXW_ESCAPE_VERSION */
    uint32_t op;           /* enum agxw_escape_op */
    uint32_t payload_size; /* bytes following this header */
    int32_t status;        /* out: 0 on success, else a negative errno */
    uint32_t reserved;     /* MBZ */
    /* uint8_t payload[payload_size]; */
};

_Static_assert(offsetof(struct agxw_escape_header, magic) == 0, "esc.magic");
_Static_assert(offsetof(struct agxw_escape_header, version) == 4, "esc.version");
_Static_assert(offsetof(struct agxw_escape_header, op) == 8, "esc.op");
_Static_assert(offsetof(struct agxw_escape_header, payload_size) == 12, "esc.payload_size");
_Static_assert(offsetof(struct agxw_escape_header, status) == 16, "esc.status");
_Static_assert(offsetof(struct agxw_escape_header, reserved) == 20, "esc.reserved");
_Static_assert(sizeof(struct agxw_escape_header) == 24, "sizeof escape_header");

/* Required payload sizes. Pinned here so a mismatch is a compile-time or
 * host-test failure rather than a kernel-side rejection at runtime.
 * MEASURED kmd_uapi.h:215 and :585. */
#define AGXW_PARAMS_GLOBAL_SIZE 592u
#define AGXW_GET_TIME_SIZE 16u
/* sizeof(drm_asahi_params_global) in Mesa cd05d39 / Linux e50ba38
 * asahi_drm.h: the 592-byte block plus usc_generation, gpu_hal_generation,
 * memory_limit and client_memory_limit (core/agxw_agx3_params.h). A tail
 * extension of the 592-byte layout, so the contract version is unchanged.
 * G13 and the G17 render adapter announce it in params_blob_size and answer
 * only that size; G14 keeps the 592-byte reply. */
#define AGXW_PARAMS_GLOBAL_G17_SIZE 616u

/* -------------------------------------------------------------------------
 * Pure validation helpers. Host-testable, no allocation, no OS dependency.
 * The miniport calls these on the kernel side; userspace may call the same
 * code to pre-validate and get identical answers.
 * ------------------------------------------------------------------------- */

/* Contract rule G1 (CONTRACT.md SS4.6): every GPU VA reservation, bind base,
 * bind offset and bind size is a multiple of AGXW_PAGE_SIZE. This is what
 * makes the 16 KiB-vs-4 KiB page-size question invisible to userspace. */
int agxw_va_range_is_bindable(uint64_t base, uint64_t size);

/* True when [base, base+size) lies entirely inside the usable user VA window
 * and does not touch the kernel carve-out page. */
int agxw_va_range_is_user(uint64_t base, uint64_t size);

/*
 * The user GPU VA a device publishes: [user_start, user_end) minus one range
 * inside it that is never the client's. On G13/G14 that range is the single
 * firmware page at AGXW_VM_KERNEL_CARVEOUT_BASE inside the fixed 39-bit
 * window above; every validator without a layout argument uses that layout,
 * unchanged. On J813 (G17) the window is the GET_PARAMS vm_start..vm_end of
 * the 42-bit VM (Linux e50ba38 m5/drm.rs user_range: 0x4000 to 2^42 - 0x8000)
 * and the range is the KMD's fixed driver range
 * [AGXW_J813_DRIVER_START, AGXW_J813_DRIVER_END): every page the KMD maps into
 * a client device VM lies there (core/agxw_agx3_job.c, core/agxw_profile.c).
 * GET_PARAMS cannot describe it: vm_kernel_min_size is Linux's least client
 * reservation, which on M5 the client places (VM_CREATE kernel_start/end).
 */
struct agxw_va_layout {
    uint64_t user_start;
    uint64_t user_end;
    uint64_t internal_start;
    uint64_t internal_end;
    /* Optional secondary KMD driver range (J516c G15C CLIENT_APERTURE
     * [0x70_0000_0000, 0x71_0000_0000); zero on G14 and J813). */
    uint64_t internal2_start;
    uint64_t internal2_end;
};

#define AGXW_J813_VA_LIMIT       (UINT64_C(1) << 42)
#define AGXW_J813_DRIVER_START   UINT64_C(0x1000400000)
#define AGXW_J813_DRIVER_END     UINT64_C(0x1800000000)
#define AGXW_J516C_DRIVER_START  UINT64_C(0x1002000000)
#define AGXW_J516C_DRIVER_END    UINT64_C(0x1080000000)
#define AGXW_J516C_DRIVER2_START UINT64_C(0x7000000000)
#define AGXW_J516C_DRIVER2_END   UINT64_C(0x7100000000)
/* J715 (T8132, G16G): the same two ranges Mesa keeps out of every native AGX3
 * VM (agx_va_runtime_hole.h); the agx16 core's objects are all in the second.
 * Literal, not the J516c names: agx16 places its objects at these fixed VAs
 * (core/agxw_g16_job.c G16_DRIVER_LO/HI). agxw_va_layout_from_params_ex gives
 * every gen-16 reply the J516c windows; agxw_contract.c asserts they are these. */
#define AGXW_J715_DRIVER_START   UINT64_C(0x1002000000)
#define AGXW_J715_DRIVER_END     UINT64_C(0x1080000000)
#define AGXW_J715_DRIVER2_START  UINT64_C(0x7000000000)
#define AGXW_J715_DRIVER2_END    UINT64_C(0x7100000000)
/* J313 (T8103, M1 G13G, 26B131): 39-bit IAS / 40-bit OAS unified driver range
 * (1.5 GiB, 32 MiB leaf aligned, inside Mesa's top-of-VA kernel reservation). */
#define AGXW_J313_DRIVER_START   UINT64_C(0x7f80000000)
#define AGXW_J313_DRIVER_END     UINT64_C(0x7fe0000000)

/* The G13/G14 layout every layout-free validator applies. */
void agxw_va_layout_g14(struct agxw_va_layout *out);

/* The layout a GET_PARAMS reply describes. Native AGX3 parts (G15, G16, and
 * G17P / T8140 when gpu_variant == 'P') take vm_start/vm_end minus the two
 * native-AGX3 driver windows [AGXW_J516C_DRIVER_START, END) and
 * [AGXW_J516C_DRIVER2_START, END); HAL300 parts (M5 G17G/S/C/D and M6 G18G)
 * take vm_start/vm_end minus [AGXW_J813_DRIVER_START, AGXW_J813_DRIVER_END).
 * Earlier generations (< 15) take the fixed G14 layout whatever the reply says.
 * Returns 0, or -1 (and a zeroed `out`) for an ill-formed 42-bit reply. */
int agxw_va_layout_from_params_ex(uint32_t gpu_generation, uint32_t gpu_variant,
                                  uint64_t vm_start, uint64_t vm_end,
                                  uint64_t vm_kernel_min_size,
                                  struct agxw_va_layout *out);

int agxw_va_layout_from_params(uint32_t gpu_generation, uint64_t vm_start,
                               uint64_t vm_end, uint64_t vm_kernel_min_size,
                               struct agxw_va_layout *out);

/* agxw_va_range_is_user against an explicit layout. With the G14 layout it
 * gives the same answer as agxw_va_range_is_user for every input. */
int agxw_va_layout_range_is_user(const struct agxw_va_layout *layout,
                                 uint64_t base, uint64_t size);

/* Validate an allocation private-data blob. Returns 0 on success, -1 on any
 * violation. Accepts a short struct per the extensibility law: `blob_size` is
 * the caller's PrivateDriverDataSize. */
int agxw_alloc_private_validate(const struct agxw_alloc_private *alloc,
                                uint32_t blob_size);

/* Pack/unpack the standard-allocation metadata carried in alloc.reserved.
 * Returns 0 on success and -1 for zero/oversized dimensions, an unrepresentable
 * format, a bad tag, or a NULL out-parameter. */
int agxw_standard_desc_pack(uint32_t width, uint32_t height, uint32_t format,
                            uint64_t *out_descriptor);
int agxw_standard_desc_unpack(uint64_t descriptor, uint32_t *out_width,
                              uint32_t *out_height, uint32_t *out_format);

/*
 * Every GPU VA mapping of one allocation must agree on cacheability
 * (CONTRACT.md SS12.10.4). ARM architecturally forbids mismatched memory
 * attributes for the same physical address, and a shared allocation is mapped
 * independently by each device that opens it. The symptom of getting this wrong
 * is silently stale data, not a fault -- which is why it is checked at every
 * mapping rather than only at the second one.
 *
 * `alloc_flags` is the allocation's agxw_alloc_flags; `mapping_cache_coherent`
 * is the DXGK_PTE.CacheCoherent the mapping requests. Returns 0 if compatible,
 * -1 otherwise.
 */
int agxw_shared_mapping_compatible(uint32_t alloc_flags,
                                   int mapping_cache_coherent);

/* Validate a resource private-data blob. `blob_size` may legally be 0, which
 * means "no resource-level data" (the Honeykrisp case); that is accepted and
 * `res` is then ignored. Returns 0 on success, -1 on any violation. */
int agxw_resource_private_validate(const struct agxw_resource_private *res,
                                   uint32_t blob_size);

/* Validate a context private-data blob against the VA reservation the caller
 * claims to own. `usc_window_base`/`usc_window_size` may be 0 to skip the
 * containment check (used when the KMD has not yet recorded reservations). */
int agxw_context_private_validate(const struct agxw_context_private *ctx,
                                  uint32_t blob_size, uint64_t usc_window_base,
                                  uint64_t usc_window_size);

/* Validate a submit private-data blob plus the trailing sync array.
 * `blob_size` covers the header and the syncs together. */
int agxw_submit_private_validate(const struct agxw_submit_private *submit,
                                 uint32_t blob_size);

/* The two validators above against an explicit user VA layout (the J813 USC
 * window sits at 2^40, outside the G14 window). With the G14 layout they are
 * the functions above. */
int agxw_context_private_validate_layout(
    const struct agxw_context_private *ctx, uint32_t blob_size,
    uint64_t usc_window_base, uint64_t usc_window_size,
    const struct agxw_va_layout *layout);
int agxw_submit_private_validate_layout(
    const struct agxw_submit_private *submit, uint32_t blob_size,
    const struct agxw_va_layout *layout);

/* A v5 clean vector owns the complete CPU-to-GPU ownership handoff. Derived
 * plan and executable ranges still need their normal mapping, permission and
 * command-shape validation. A generation-qualified direct leaf can therefore
 * omit duplicate cache maintenance already covered by clean_ranges. A direct
 * registry miss still takes the full shadow lookup/copy fallback.
 *
 * The caller has already validated the complete private-data blob. This
 * selector still falls back unless the v5 header and completeness flags are
 * exact, so malformed metadata cannot opt out of publication. */
enum agxw_submit_input_sync_mode {
    AGXW_SUBMIT_INPUT_SYNC_PUBLISH = 0,
    AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY = 1,
};

enum agxw_submit_direct_probe_result {
    AGXW_SUBMIT_DIRECT_PROBE_MATCH = 0,
    AGXW_SUBMIT_DIRECT_PROBE_MISSING = 1,
    AGXW_SUBMIT_DIRECT_PROBE_INVALID = 2,
};

enum agxw_submit_input_page_action {
    AGXW_SUBMIT_INPUT_PAGE_PUBLISH = 0,
    AGXW_SUBMIT_INPUT_PAGE_VALIDATED = 1,
    AGXW_SUBMIT_INPUT_PAGE_SHADOW_FALLBACK = 2,
    AGXW_SUBMIT_INPUT_PAGE_REJECT = 3,
};

/* Failure-only interpretation of an all-zero executable reread.  These names
 * deliberately stop at the first proven boundary: a live owner whose bytes
 * remain zero after exact publication is still ambiguous between a producer
 * upload bug and an incorrect-but-live plan address. */
enum agxw_submit_exec_failure_boundary {
    AGXW_SUBMIT_EXEC_BOUNDARY_UNATTRIBUTED = 0,
    AGXW_SUBMIT_EXEC_BOUNDARY_MAPPING_OR_LIFETIME = 1,
    AGXW_SUBMIT_EXEC_BOUNDARY_OWNER_PROVENANCE = 2,
    AGXW_SUBMIT_EXEC_BOUNDARY_REPUBLICATION_REJECTED = 3,
    AGXW_SUBMIT_EXEC_BOUNDARY_SHADOW_PUBLICATION = 4,
    AGXW_SUBMIT_EXEC_BOUNDARY_CLEAN_PUBLICATION = 5,
    AGXW_SUBMIT_EXEC_BOUNDARY_CLEAN_SET_OMISSION = 6,
    AGXW_SUBMIT_EXEC_BOUNDARY_PHYSICAL_READBACK = 7,
    AGXW_SUBMIT_EXEC_BOUNDARY_PRODUCER_OR_PLAN_ZERO = 8,
    AGXW_SUBMIT_EXEC_BOUNDARY_DIRECT_PUBLICATION = 9,
};

/* Exact stage-1003 return boundaries.  Values describe the first condition
 * that made the existing compute executable validator fail closed; they do
 * not reinterpret or relax that validator. */
enum agxw_submit_compute_exec_failure_boundary {
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_UNATTRIBUTED = 0,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_HEAD_TRUNCATED = 1,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_HEAD_READ = 2,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_BLOCK_TYPE = 3,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_LAUNCH_TRUNCATED = 4,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_LAUNCH_READ = 5,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_OFFSET_ZERO = 6,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_OFFSET_OVERFLOW = 7,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_SYNC = 8,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_READ = 9,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_OFFSET_ZERO = 10,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_OFFSET_OVERFLOW = 11,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_SYNC = 12,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_READ = 13,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_ALL_ZERO = 14,
};

uint32_t agxw_submit_compute_exec_failure_range(
    enum agxw_submit_compute_exec_failure_boundary boundary);

int agxw_submit_compute_exec_failure_republishes(
    enum agxw_submit_compute_exec_failure_boundary boundary);

struct agxw_submit_exec_failure_evidence {
    uint8_t mapping_live;
    uint8_t owner_valid;
    uint8_t shadow_owner;
    uint8_t clean_code_covered;
    uint8_t source_nonzero;
    uint8_t shadow_nonzero;
    uint8_t republish_succeeded;
    uint8_t post_nonzero;
    uint8_t validate_only;
};

enum agxw_submit_exec_failure_boundary
agxw_submit_exec_failure_classify(
    const struct agxw_submit_exec_failure_evidence *evidence);

/* Stack-only proof that the KMD synchronized a complete v5 clean vector in
 * one locked VM mutation epoch. This is not wire ABI. Derived ranges covered
 * by the vector have already passed the exact UAT permission, direct-binding
 * and shadow-copy checks, so they do not need a second page walk. */
struct agxw_submit_clean_set_proof {
    const struct agxw_submit_private *submit;
    uintptr_t vm_identity;
    uint64_t mapping_generation;
    uint64_t ttbat_physical;
    uint32_t vm_id;
    uint32_t armed;
};

enum agxw_submit_input_sync_mode
agxw_submit_private_derived_sync_mode(
    const struct agxw_submit_private *submit);

int agxw_submit_private_host_writes_released(
    const struct agxw_submit_private *submit);

enum agxw_submit_input_page_action
agxw_submit_derived_page_action(
    enum agxw_submit_input_sync_mode sync_mode,
    enum agxw_submit_direct_probe_result direct_probe);

int agxw_submit_clean_set_proof_arm(
    struct agxw_submit_clean_set_proof *proof,
    const struct agxw_submit_private *submit,
    uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id, int all_pages_mapped);

int agxw_submit_clean_set_proof_covers(
    const struct agxw_submit_clean_set_proof *proof,
    const struct agxw_submit_private *submit,
    uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id,
    uint64_t gpu_va, uint64_t length);

static inline const struct agxw_submit_read_range *
agxw_submit_private_read_ranges(const struct agxw_submit_private *submit)
{
    if (submit == NULL ||
        (submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V3 &&
         submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V4 &&
         submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
         submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V6) ||
        submit->struct_size < sizeof(struct agxw_submit_private_v3))
        return NULL;
    return (const struct agxw_submit_read_range *)
        ((const uint8_t *)submit + submit->struct_size);
}

static inline uint32_t
agxw_submit_private_read_range_count(
    const struct agxw_submit_private *submit)
{
    if (submit == NULL)
        return 0u;
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V3 &&
        submit->struct_size == sizeof(struct agxw_submit_private_v3))
        return ((const struct agxw_submit_private_v3 *)submit)->read_range_count;
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V4 &&
        submit->struct_size == sizeof(struct agxw_submit_private_v4))
        return ((const struct agxw_submit_private_v4 *)submit)->read_range_count;
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
        submit->struct_size == sizeof(struct agxw_submit_private_v5))
        return ((const struct agxw_submit_private_v5 *)submit)->read_range_count;
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V6 &&
        submit->struct_size == sizeof(struct agxw_submit_private_v6))
        return ((const struct agxw_submit_private_v6 *)submit)->read_range_count;
    return 0u;
}

static inline const struct agxw_submit_read_range *
agxw_submit_private_primary_writes(const struct agxw_submit_private *submit,
                                  uint32_t *count)
{
    const struct agxw_submit_private_v6 *v6;
    if (count != NULL) *count = 0u;
    if (submit == NULL || count == NULL ||
        submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V6 ||
        submit->struct_size != sizeof(*v6))
        return NULL;
    v6 = (const struct agxw_submit_private_v6 *)submit;
    if (v6->read_range_count > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        v6->primary_write_range_count > AGXW_MAX_PRIMARY_WRITE_RANGES)
        return NULL;
    *count = v6->primary_write_range_count;
    return (const struct agxw_submit_read_range *)(v6 + 1) + v6->read_range_count;
}

static inline uint32_t
agxw_submit_private_clean_range_count(
    const struct agxw_submit_private *submit)
{
    if (submit == NULL ||
        submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V5 ||
        submit->struct_size != sizeof(struct agxw_submit_private_v5))
        return 0u;
    return ((const struct agxw_submit_private_v5 *)submit)->clean_range_count;
}

static inline const struct agxw_submit_read_range *
agxw_submit_private_clean_ranges(const struct agxw_submit_private *submit)
{
    const struct agxw_submit_read_range *ranges;

    if (submit == NULL ||
        submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V5 ||
        submit->struct_size != sizeof(struct agxw_submit_private_v5))
        return NULL;
    ranges = agxw_submit_private_read_ranges(submit);
    if (ranges == NULL)
        return NULL;
    return ranges + agxw_submit_private_read_range_count(submit);
}

static inline const struct agxw_submit_fence_dependency *
agxw_submit_private_fence_dependencies(
    const struct agxw_submit_private *submit)
{
    const struct agxw_submit_read_range *ranges;
    uint32_t read_range_count;

    if (submit == NULL ||
        submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V4 ||
        submit->struct_size != sizeof(struct agxw_submit_private_v4))
        return NULL;
    ranges = agxw_submit_private_read_ranges(submit);
    read_range_count = agxw_submit_private_read_range_count(submit);
    if (ranges == NULL)
        return NULL;
    return (const struct agxw_submit_fence_dependency *)
        ((const uint8_t *)ranges +
         (size_t)read_range_count * sizeof(*ranges));
}

/* Validate an escape header and report the payload size the op requires.
 * Writes *out_required_payload on success. Returns 0 or -1. */
int agxw_escape_validate(const struct agxw_escape_header *escape,
                         uint32_t blob_size, uint32_t *out_required_payload);

/* Validate an AGXW_ESC_VIDEO_COMPLETE payload: node_ordinal in
 * [1, AGXW_NODE_COUNT), flags == 0, tag != 0. Returns 0 or -1. */
int agxw_video_complete_validate(const struct agxw_video_complete *req);

/* Convert a WDDM 4 KiB-page-counted range within an allocation into the UAT
 * 16 KiB page range it addresses. Returns 0 on success and writes both
 * out-params; returns -1 if the range is not 16 KiB-aligned (rule G1) or
 * overflows. This is the arithmetic the BuildPagingBuffer coalescing path
 * depends on, so it is pinned and tested rather than open-coded. */
int agxw_wddm_pages_to_uat_pages(uint64_t offset_in_wddm_pages,
                                 uint64_t size_in_wddm_pages,
                                 uint64_t *out_uat_page_index,
                                 uint64_t *out_uat_page_count);

/* Observation-only QPC accounting. The helpers reject a backwards clock or
 * invalid phase without changing Scope. They never allocate or read a clock. */
int agxw_perf_elapsed(uint64_t start, uint64_t end, uint64_t *out_ticks);
int agxw_perf_scope_begin(struct agxw_perf_scope *scope, uint64_t start,
                          uint32_t initial_phase);
int agxw_perf_scope_transition(struct agxw_perf_scope *scope, uint64_t now,
                               uint32_t next_phase,
                               struct agxw_perf_interval *out_interval);
int agxw_perf_scope_finish(struct agxw_perf_scope *scope, uint64_t now,
                           struct agxw_perf_interval *out_interval);

/* The agreement between the kernel driver, our D3D11 DLL and the Vulkan
 * driver: one header, compiled by all three because they all include this
 * one. */
#include "agxw_agreement.h"

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_CONTRACT_H */
