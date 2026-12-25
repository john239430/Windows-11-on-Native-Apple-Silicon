/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G17_PARAMS_H
#define AGXW_G17_PARAMS_H
/*
 * GET_PARAMS for the J813 (M5, T8142, G17G) render-only adapter.
 *
 * The bytes Linux e50ba38 returns from DRM_IOCTL_ASAHI_GET_PARAMS on M5
 * (file.rs get_params + m5/drm.rs M5DrmGpu::get_params + gpu.rs feature_flags,
 * identity from regs.rs get_g17_id), except where this KMD differs from the
 * Linux kernel; each difference is named at its field in agxw_agx3_params.c and
 * checked against the Rust in integration/agx-wddm-g17-params. Pure C11: no
 * allocation, no I/O; the identity words are the ones the G17 boot read
 * (agxw_g17_boot_trace).
 */
#include <stddef.h>
#include <stdint.h>

#include "agxw_contract.h"
#include "agxw_profile.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_G17_PARAMS_MAX_CLUSTERS 64u /* DRM_ASAHI_MAX_CLUSTERS */

/* drm_asahi_feature bits (asahi_drm.h). */
#define AGXW_G17_FEATURE_SOFT_FAULTS (UINT64_C(1) << 0)
#define AGXW_G17_FEATURE_VM_STATUS (UINT64_C(1) << 1)
#define AGXW_G17_FEATURE_PER_COMMAND_INPUT_SYNCS (UINT64_C(1) << 10)
#define AGXW_G17_FEATURE_VM_STATUS_MIRROR (UINT64_C(1) << 11)
#define AGXW_G17_FEATURE_EXACT_PRIOR_BARRIERS (UINT64_C(1) << 12)
#define AGXW_G17_FEATURE_FRAGMENT_BARRIERS (UINT64_C(1) << 14)
#define AGXW_G17_FEATURE_RENDER_RAY_QUERY (UINT64_C(1) << 15)
#define AGXW_G17_FEATURE_BOUNDED_AS_BUILD (UINT64_C(1) << 16)
#define AGXW_G17_FEATURE_RENDER_RESOURCES (UINT64_C(1) << 17)
#define AGXW_G17_FEATURE_SPARSE_TILES (UINT64_C(1) << 19)
#define AGXW_G17_FEATURE_COMPUTE_MATRIX (UINT64_C(1) << 20)
#define AGXW_G17_FEATURE_COMPUTE_RESOURCES (UINT64_C(1) << 28)
#define AGXW_G17_FEATURE_CUMULATIVE_SIGNALS (UINT64_C(1) << 29)
#define AGXW_G17_FEATURE_COMPUTE_NO_QUERY_ACCESS (UINT64_C(1) << 30)
#define AGXW_G17_FEATURE_G18_GRAPHICS_SCRATCH (UINT64_C(1) << 31)
#define AGXW_G17_FEATURE_G18_NATIVE_TILE_SAMPLES (UINT64_C(1) << 32)
#define AGXW_G17_FEATURE_COMPUTE_VISIBLE_COMPLETION (UINT64_C(1) << 34)
#define AGXW_G17_FEATURE_COMPUTE_TIMEOUT (UINT64_C(1) << 36)
#define AGXW_G17_FEATURE_ASYNC_SUBMIT (UINT64_C(1) << 39)
#define AGXW_G17_FEATURE_VDM_USC_INVALIDATE (UINT64_C(1) << 40)
#define AGXW_G17_FEATURE_ORDERED_FRAGMENT_BARRIERS (UINT64_C(1) << 44)
#define AGXW_G17_FEATURE_ORDERED_PARTIAL_RENDERS (UINT64_C(1) << 45)
#define AGXW_G17_FEATURE_TILE_BUFFER_48K (UINT64_C(1) << 46)
#define AGXW_G17_FEATURE_COMPUTE_TI_SPILL_LAUNCH (UINT64_C(1) << 47)
#define AGXW_G17_FEATURE_SUBMIT_REFUSAL_UNTOUCHED (UINT64_C(1) << 48)
#define AGXW_G17_FEATURE_G18_COMPUTE_RESOURCES (UINT64_C(1) << 52)
#define AGXW_G17_FEATURE_RETIRED_RENDER_STAMPS (UINT64_C(1) << 53)
#define AGXW_G17_FEATURE_FEW_PRIMITIVES (UINT64_C(1) << 13)
#define AGXW_G17_FEATURE_RENDER_STAGE_PREFIXES_V2 (UINT64_C(1) << 33)
#define AGXW_G17_FEATURE_RENDER_MESH_OUTPUT (UINT64_C(1) << 38)
#define AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED (UINT64_C(1) << 63)

/* struct drm_asahi_params_global, Mesa cd05d39 include/drm-uapi/asahi_drm.h
 * (identical in Linux e50ba38 include/uapi/drm/asahi_drm.h). */
struct agxw_g17_params_global {
    uint64_t features;
    uint32_t gpu_generation;
    uint32_t gpu_variant;
    uint32_t gpu_revision;
    uint32_t chip_id;
    uint32_t num_dies;
    uint32_t num_clusters_total;
    uint32_t num_cores_per_cluster;
    uint32_t max_frequency_khz;
    uint64_t core_masks[AGXW_G17_PARAMS_MAX_CLUSTERS];
    uint64_t vm_start;
    uint64_t vm_end;
    uint64_t vm_kernel_min_size;
    uint32_t max_commands_per_submission;
    uint32_t max_attachments;
    uint64_t command_timestamp_frequency_hz;
    uint32_t usc_generation;
    uint32_t gpu_hal_generation;
    uint64_t memory_limit;
    uint64_t client_memory_limit;
};

_Static_assert(offsetof(struct agxw_g17_params_global, gpu_generation) == 8, "gpu_generation");
_Static_assert(offsetof(struct agxw_g17_params_global, chip_id) == 20, "chip_id");
_Static_assert(offsetof(struct agxw_g17_params_global, max_frequency_khz) == 36, "max_frequency");
_Static_assert(offsetof(struct agxw_g17_params_global, core_masks) == 40, "core_masks");
_Static_assert(offsetof(struct agxw_g17_params_global, vm_start) == 552, "vm_start");
_Static_assert(offsetof(struct agxw_g17_params_global, vm_kernel_min_size) == 568, "vm_kernel_min");
_Static_assert(offsetof(struct agxw_g17_params_global, max_commands_per_submission) == 576,
               "max_commands");
_Static_assert(offsetof(struct agxw_g17_params_global, command_timestamp_frequency_hz) == 584,
               "timestamp frequency");
_Static_assert(offsetof(struct agxw_g17_params_global, usc_generation) == 592, "usc_generation");
_Static_assert(offsetof(struct agxw_g17_params_global, gpu_hal_generation) == 596, "hal");
_Static_assert(offsetof(struct agxw_g17_params_global, memory_limit) == 600, "memory_limit");
_Static_assert(offsetof(struct agxw_g17_params_global, client_memory_limit) == 608, "client limit");
_Static_assert(sizeof(struct agxw_g17_params_global) == AGXW_PARAMS_GLOBAL_G17_SIZE,
               "sizeof drm_asahi_params_global");

/* The SGX identity words the G17 boot read before power gating
 * (agxw_g17_boot_trace id_version, id_counts_1, core_masks[3]; regs.rs
 * ID_VERSION 0xd04000, ID_COUNTS_1 0xd04010, CORE_MASKS_G14X 0xe01500..8). */
struct agxw_g17_params_identity {
    uint32_t id_version;
    uint32_t id_counts_1;
    uint32_t core_masks[3];
};

enum agxw_g17_params_status {
    AGXW_G17_PARAMS_OK = 0,
    AGXW_G17_PARAMS_ERR_ARGUMENT = -22, /* NULL input or a foreign profile */
    AGXW_G17_PARAMS_ERR_NODEV = -19,    /* get_g17_id's ENODEV: cores, revision */
    AGXW_G17_PARAMS_ERR_IO = -5         /* leftover core mask bits, > 64 clusters */
};

/* Fill all 616 bytes of `out` from the measured identity and the J813
 * profile's VA layout. On refusal `out` is zeroed. */
int agxw_g17_params_build(const struct agxw_g17_params_identity *identity,
                          const struct agxw_hardware_profile *profile,
                          struct agxw_g17_params_global *out);

/* The adapter identity's device fields from the published params, so the two
 * queries cannot disagree (the winsys refuses the adapter if they do):
 * chip, generation, variant, revision, features and params_blob_size. */
void agxw_g17_params_identity_fill(const struct agxw_g17_params_global *params,
                                   struct agxw_adapter_identity *identity);

/* Override max_frequency_khz from a live board ADT perf-states ladder when
 * nonzero (e.g. J804 laptop vs J873 Mac mini). */
void agxw_g18_params_apply_max_freq(struct agxw_g17_params_global *params,
                                    uint32_t max_frequency_khz);

#if defined(__cplusplus)
}
#endif
#endif
