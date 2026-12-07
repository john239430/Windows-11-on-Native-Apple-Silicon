/* SPDX-License-Identifier: MIT */
/* GET_PARAMS for the J813 G17G render adapter: a C11 port of public Linux
 * e50ba38b24140fc0751b811ea093c8f843bcec76 (GPL-2.0-only OR MIT; MIT option)
 * regs.rs get_g17_id/split_core_masks/gpu_revision, the m5/mod.rs probe gate,
 * m5/drm.rs M5DrmGpu::get_params and file.rs get_params, with this KMD's own
 * values where it differs from the Linux kernel. See
 * integration/agx-wddm-g17-params (FAILURE-MODEL.md, run.py). */
#include "agxw_agx3_params.h"

#include <string.h>

/* m5/drm.rs get_params constants. */
#define GPU_GENERATION 17u    /* hw::GpuGen::G17 */
#define GPU_VARIANT 0x47u     /* hw::GpuVariant::G ('G') */
#define CHIP_ID 0x8142u       /* T8142 */
#define MAX_FREQUENCY_KHZ 1578000u /* J813 M5 P12 top operating point (1578 MHz) */
#define USC_GENERATION 3u     /* AGX3 */
#define GPU_HAL_GENERATION 300u /* DRM_ASAHI_GPU_HAL_300 */
#define MAX_COMMANDS 16u      /* Multi-command submissions (up to 16 hardware commands per DMA packet) */
/* file.rs constants. */
#define MAX_ATTACHMENTS 16u   /* microseq::MAX_ATTACHMENTS */
#define TIMESTAMP_HZ UINT64_C(1000000000) /* "User timestamps always in nanoseconds" */
#define VM_KERNEL_MIN_SIZE UINT64_C(0x20000000) /* "Minimum reserved AS for kernel mappings" */

static uint32_t popcount32(uint32_t v)
{
    uint32_t n = 0;
    for (; v != 0u; v &= v - 1u)
        n++;
    return n;
}

/* regs.rs split_core_masks: one mask per cluster, shifted out of the three
 * CORE_MASKS registers, and the active-core total; bits left over are an
 * error (EIO). Rust's checked_shr(32) gives 0 where C would be undefined. */
static int split_core_masks(uint32_t regs[3], uint32_t clusters, uint32_t cores,
                            uint32_t masks[AGXW_G17_PARAMS_MAX_CLUSTERS], uint32_t *count,
                            uint32_t *total)
{
    const uint32_t max_mask = (uint32_t)((UINT64_C(1) << cores) - 1u);

    *count = 0;
    *total = 0;
    for (uint32_t c = 0; c < clusters; c++)
    {
        uint32_t mask = regs[0] & max_mask;
        *total += popcount32(mask);
        /* get_params writes core_masks[i]: a 65th cluster has no slot (EIO).
         * Only the first 64 masks are kept; the shift continues so the
         * leftover check below sees exactly what Rust sees. */
        if (c < AGXW_G17_PARAMS_MAX_CLUSTERS)
            masks[c] = mask;
        for (uint32_t i = 0; i < 3u; i++)
        {
            regs[i] = cores >= 32u ? 0u : regs[i] >> cores;
            if (i < 2u)
                regs[i] |= (32u - cores) >= 32u ? 0u : regs[i + 1u] << (32u - cores);
        }
    }
    if ((regs[0] | regs[1] | regs[2]) != 0u)
        return AGXW_G17_PARAMS_ERR_IO;
    *count = clusters;
    return 0;
}

int agxw_g17_params_build(const struct agxw_g17_params_identity *identity,
                          const struct agxw_hardware_profile *profile,
                          struct agxw_g17_params_global *out)
{
    uint32_t regs[3], masks[AGXW_G17_PARAMS_MAX_CLUSTERS];
    uint32_t dies, clusters, cores, revision, count = 0, total = 0;
    int e;

    if (out == NULL)
        return AGXW_G17_PARAMS_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    if (identity == NULL || !agxw_profile_is_42bit(profile))
        return AGXW_G17_PARAMS_ERR_ARGUMENT;

    /* regs.rs get_g17_id / T6031 G15C identity. */
    dies = (identity->id_counts_1 >> 16) & 0xfu;
    clusters = ((identity->id_counts_1 >> 8) & 0xffu) * dies;
    cores = identity->id_counts_1 & 0xffu;
    if (cores == 0u || cores > 32u || cores * clusters > 3u * 32u)
        return AGXW_G17_PARAMS_ERR_NODEV;
    regs[0] = identity->core_masks[0];
    regs[1] = identity->core_masks[1];
    regs[2] = identity->core_masks[2];
    memset(masks, 0, sizeof(masks));
    if ((e = split_core_masks(regs, clusters, cores, masks, &count, &total)) != 0)
        return e;
    revision = (identity->id_version >> 8) & 0xffu;
    if (revision != 0x00u && revision != 0x01u && revision != 0x10u && revision != 0x11u &&
        revision != 0x20u && revision != 0x21u)
        return AGXW_G17_PARAMS_ERR_NODEV;

    if (profile->id == AGXW_PROFILE_J516C)
    {
        /* T6031 (M3 Max, G15C): family 0x07, variant 0x04 ('C'), 1 die,
         * 4 clusters x 10 cores (30 or 40 active cores). */
        if (((identity->id_version >> 24) & 0xffu) != 0x07u ||
            ((identity->id_version >> 16) & 0xffu) != 0x04u ||
            dies != 1u || clusters != 4u || cores != 10u ||
            total == 0u || total > 40u)
            return AGXW_G17_PARAMS_ERR_NODEV;
        if (count > AGXW_G17_PARAMS_MAX_CLUSTERS)
            return AGXW_G17_PARAMS_ERR_IO;

        out->gpu_generation = 15u;
        out->gpu_variant = 0x43u; /* 'C' */
        out->gpu_revision = revision;
        out->chip_id = 0x6031u;
        out->num_dies = dies;
        out->num_clusters_total = clusters;
        out->num_cores_per_cluster = cores;
        for (uint32_t c = 0; c < count; c++)
            out->core_masks[c] = masks[c];
        out->max_frequency_khz = 1380000u;
        out->usc_generation = USC_GENERATION;
        out->gpu_hal_generation = 0u; /* DRM_ASAHI_GPU_HAL_LEGACY */
        out->max_commands_per_submission = MAX_COMMANDS; /* multi-command submission parity across AGX3 */
        out->max_attachments = MAX_ATTACHMENTS;
        out->command_timestamp_frequency_hz = TIMESTAMP_HZ;
        out->vm_start = profile->user_start;
        out->vm_end = profile->user_end;
        out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;
        out->memory_limit = 0u;
        out->client_memory_limit = 0u;
        out->features = AGXW_G17_FEATURE_SOFT_FAULTS;
        return 0;
    }

    if (profile->id == AGXW_PROFILE_J715)
    {
        /* T8132 (M4, G16G, 25G83), as the agx16 core measured it on J715:
         * ID_VERSION 0x0a021100 (family 0x0a, variant 0x02), 1 die, 1 cluster
         * of 10 cores. Mesa's G16G admission (agx_chip.c) wants chip 0x8132,
         * one die, one cluster, USC 3 and HAL 200. No feature bits: soft
         * faults are not enabled by the agx16 InitData, and the prior-barrier
         * and per-command-sync contracts are not implemented by this KMD. */
        if (((identity->id_version >> 24) & 0xffu) != 0x0au ||
            ((identity->id_version >> 16) & 0xffu) != 0x02u ||
            dies != 1u || clusters != 1u || cores != 10u ||
            total == 0u || total > 10u)
            return AGXW_G17_PARAMS_ERR_NODEV;
        if (count > AGXW_G17_PARAMS_MAX_CLUSTERS)
            return AGXW_G17_PARAMS_ERR_IO;

        out->gpu_generation = 16u;
        out->gpu_variant = 0x47u; /* 'G' */
        out->gpu_revision = revision;
        out->chip_id = 0x8132u;
        out->num_dies = dies;
        out->num_clusters_total = clusters;
        out->num_cores_per_cluster = cores;
        for (uint32_t c = 0; c < count; c++)
            out->core_masks[c] = masks[c];
        out->max_frequency_khz = 1470000u; /* J715 ADT sgx perf-states top: 1470 MHz */
        out->usc_generation = USC_GENERATION;
        out->gpu_hal_generation = 200u; /* DRM_ASAHI_GPU_HAL_200 */
        out->max_commands_per_submission = MAX_COMMANDS;
        out->max_attachments = MAX_ATTACHMENTS;
        out->command_timestamp_frequency_hz = TIMESTAMP_HZ;
        out->vm_start = profile->user_start;
        out->vm_end = profile->user_end;
        out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;
        out->memory_limit = 0u;
        out->client_memory_limit = 0u;
        out->features = 0u;
        return 0;
    }

    /* m5/mod.rs probe: family 0xb, one die, 10 cores or 8 (two fused off). */
    if (((identity->id_version >> 24) & 0xffu) != 0xbu || dies != 1u ||
        (total != 8u && total != 10u))
        return AGXW_G17_PARAMS_ERR_NODEV;
    /* m5/drm.rs get_params: a cluster beyond core_masks[] is EIO. */
    if (count > AGXW_G17_PARAMS_MAX_CLUSTERS)
        return AGXW_G17_PARAMS_ERR_IO;

    /* m5/drm.rs M5DrmGpu::get_params. */
    out->gpu_generation = GPU_GENERATION;
    out->gpu_variant = GPU_VARIANT;
    out->gpu_revision = revision;
    out->chip_id = CHIP_ID;
    out->num_dies = dies;
    out->num_clusters_total = clusters;
    out->num_cores_per_cluster = cores;
    for (uint32_t c = 0; c < count; c++)
        out->core_masks[c] = masks[c];
    out->max_frequency_khz = MAX_FREQUENCY_KHZ;
    out->usc_generation = USC_GENERATION;
    out->gpu_hal_generation = GPU_HAL_GENERATION;
    out->max_commands_per_submission = MAX_COMMANDS;

    /* file.rs get_params, with this KMD's own address space and policy. */
    out->max_attachments = MAX_ATTACHMENTS;
    out->command_timestamp_frequency_hz = TIMESTAMP_HZ;
    /* gpu.user_range() = UAT_PGSZ..USER_END (m5/drm.rs): the J813 profile's
     * user window is Linux's. The KMD admits client pages and read ranges
     * there outside its fixed driver range [private_start, private_end), and
     * the USC window from DRIVER_BASE, as Linux does. */
    out->vm_start = profile->user_start;
    out->vm_end = profile->user_end;
    /* VM_KERNEL_MIN_SIZE (512 MiB), the least a client reserves for the kernel.
     * This KMD's driver range is fixed, not client-placed; Mesa's M5 layout
     * reserves max(this, 32 GiB) at DRIVER_BASE, [0x10_0000_0000,
     * 0x18_0000_0000), which contains it, whichever of the two is reported. */
    out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;
    /* WINDOWS: Linux reports its memacct ledger limits (67 % / 50 % of RAM by
     * default). This KMD keeps no committed-memory ledger on G17 (VidMm owns
     * residency budgets): zero, "no driver limit". */
    out->memory_limit = 0u;
    out->client_memory_limit = 0u;
    /* gpu.rs feature_flags. Advertise M5 render/compute features implemented by
     * the J813 G17 path: SOFT_FAULTS, RENDER_RESOURCES (SET_RENDER_RESOURCES
     * per-program TA/fragment USC storage planning), COMPUTE_MATRIX (16x16x16
     * AGX3C matrix ops), COMPUTE_RESOURCES (SET_COMPUTE_RESOURCES per-dispatch
     * USC storage planning), and COMPUTE_VISIBLE_COMPLETION (memory-scoped
     * strong completion flush on CDM streams). */
    out->features = AGXW_G17_FEATURE_SOFT_FAULTS |
                    AGXW_G17_FEATURE_RENDER_RESOURCES |
                    AGXW_G17_FEATURE_COMPUTE_MATRIX |
                    AGXW_G17_FEATURE_COMPUTE_RESOURCES |
                    AGXW_G17_FEATURE_COMPUTE_VISIBLE_COMPLETION;
    return 0;
}

void agxw_g17_params_identity_fill(const struct agxw_g17_params_global *params,
                                   struct agxw_adapter_identity *identity)
{
    if (params == NULL || identity == NULL)
        return;
    identity->chip_id = params->chip_id;
    identity->gpu_generation = params->gpu_generation;
    identity->gpu_variant = params->gpu_variant;
    identity->gpu_revision = params->gpu_revision;
    identity->features = params->features;
    identity->params_blob_size = (uint32_t)sizeof(*params);
}
