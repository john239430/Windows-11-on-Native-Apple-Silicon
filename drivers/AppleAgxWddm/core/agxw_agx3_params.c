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
#define MAX_COMMANDS 64u      /* Multi-command submissions (<= AGXW_G17R_MAX_COMMANDS) */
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
    if (identity == NULL || !agxw_profile_is_unified(profile))
        return AGXW_G17_PARAMS_ERR_ARGUMENT;

    /* Explicit scope boundary: T6032 (M3 Ultra, G15D, family 0x07 variant 0x06)
     * is unsupported in upstream Linux and must always be refused cleanly. */
    if (((identity->id_version >> 24) & 0xffu) == 0x07u &&
        ((identity->id_version >> 16) & 0xffu) == 0x06u)
        return AGXW_G17_PARAMS_ERR_NODEV;

    /* regs.rs get_g17_id / T6031 G15C / T6030 G15S / T8122 G15G identity.
     * On T6030 (J514s, G15S), SGX_ID_COUNTS_1 reports 9 cores/cluster (0x00110209),
     * while SGX_CORE_MASK_0 packs each cluster at a 10-bit stride (e.g. 0x0006f5bd =
     * (0x1bd << 10) | 0x1bd for 2x7 = 14 active cores).
     * On T8122 (G15G), hardware masks the low byte (0) for 10 core slots per cluster. */
    dies = (identity->id_counts_1 >> 16) & 0xfu;
    clusters = ((identity->id_counts_1 >> 8) & 0xffu) * dies;
    cores = identity->id_counts_1 & 0xffu;
    if (profile->id == AGXW_PROFILE_T8122 && cores == 0u)
        cores = 10u;
    uint32_t mask_stride = (profile->id == AGXW_PROFILE_J514S && cores == 9u) ? 10u : cores;
    if (mask_stride == 0u || mask_stride > 32u || mask_stride * clusters > 3u * 32u)
        return AGXW_G17_PARAMS_ERR_NODEV;
    regs[0] = identity->core_masks[0];
    regs[1] = identity->core_masks[1];
    regs[2] = identity->core_masks[2];
    memset(masks, 0, sizeof(masks));
    if ((e = split_core_masks(regs, clusters, mask_stride, masks, &count, &total)) != 0)
        return e;
    revision = (identity->id_version >> 8) & 0xffu;
    if (revision != 0x00u && revision != 0x01u && revision != 0x10u && revision != 0x11u &&
        revision != 0x20u && revision != 0x21u)
        return AGXW_G17_PARAMS_ERR_NODEV;

    if (profile->id == AGXW_PROFILE_J313)
    {
        /* T8103 (Apple M1, G13G): family 0x04, variant 0x02 ('G'), 1 die,
         * 1 cluster x 8 cores (7 or 8 active cores on MacBook Air J313). */
        if (((identity->id_version >> 24) & 0xffu) != 0x04u ||
            ((identity->id_version >> 16) & 0xffu) != 0x02u ||
            dies != 1u || clusters != 1u || cores != 8u ||
            (total != 7u && total != 8u))
            return AGXW_G17_PARAMS_ERR_NODEV;
        if (count > AGXW_G17_PARAMS_MAX_CLUSTERS)
            return AGXW_G17_PARAMS_ERR_IO;

        out->gpu_generation = 13u;
        out->gpu_variant = 0x47u; /* 'G' */
        out->gpu_revision = revision;
        out->chip_id = 0x8103u;
        out->num_dies = dies;
        out->num_clusters_total = clusters;
        out->num_cores_per_cluster = cores;
        for (uint32_t c = 0; c < count; c++)
            out->core_masks[c] = masks[c];
        out->max_frequency_khz = 1278000u;
        out->usc_generation = 2u; /* AGX2 */
        out->gpu_hal_generation = 0u; /* DRM_ASAHI_GPU_HAL_LEGACY */
        out->max_commands_per_submission = MAX_COMMANDS;
        out->max_attachments = MAX_ATTACHMENTS;
        out->command_timestamp_frequency_hz = TIMESTAMP_HZ;
        out->vm_start = profile->user_start;
        out->vm_end = profile->user_end;
        out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;
        out->memory_limit = 0u;
        out->client_memory_limit = 0u;
        /* G13G 27.2 does NOT support SOFT_FAULTS; advertise fragment barriers
         * and published hardware timestamps. */
        out->features = AGXW_G17_FEATURE_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_ORDERED_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED;
        return 0;
    }

    if (profile->id == AGXW_PROFILE_T8112 || profile->id == AGXW_PROFILE_T6000_V27 ||
        profile->id == AGXW_PROFILE_T6001 || profile->id == AGXW_PROFILE_T6002 ||
        profile->id == AGXW_PROFILE_T6020 || profile->id == AGXW_PROFILE_T6021 ||
        profile->id == AGXW_PROFILE_T6022)
    {
        uint32_t want_fam = 0u, want_var = 0u, want_dies = 1u, want_clusters = 1u, want_cores = 8u;
        uint32_t gpu_gen = 13u, gpu_var_ch = 0x47u, chip_id = 0u, max_freq = 1296000u;
        switch (profile->id)
        {
        case AGXW_PROFILE_T8112:
            want_fam = 0x05u; want_var = 0x02u; want_dies = 1u; want_clusters = 1u; want_cores = 10u;
            gpu_gen = 14u; gpu_var_ch = 0x47u; /* 'G' */ chip_id = 0x8112u; max_freq = 1398000u;
            break;
        case AGXW_PROFILE_T6000_V27:
            want_fam = 0x04u; want_var = 0x03u; want_dies = 1u; want_clusters = 2u; want_cores = 8u;
            gpu_gen = 13u; gpu_var_ch = 0x53u; /* 'S' */ chip_id = 0x6000u; max_freq = 1296000u;
            break;
        case AGXW_PROFILE_T6001:
            want_fam = 0x04u; want_var = 0x04u; want_dies = 1u; want_clusters = 4u; want_cores = 8u;
            gpu_gen = 13u; gpu_var_ch = 0x43u; /* 'C' */ chip_id = 0x6001u; max_freq = 1296000u;
            break;
        case AGXW_PROFILE_T6002:
            want_fam = 0x04u; want_var = 0x04u; want_dies = 2u; want_clusters = 8u; want_cores = 8u;
            gpu_gen = 13u; gpu_var_ch = 0x44u; /* 'D' */ chip_id = 0x6002u; max_freq = 1296000u;
            break;
        case AGXW_PROFILE_T6020:
            want_fam = 0x06u; want_var = 0x03u; want_dies = 1u; want_clusters = 2u; want_cores = 10u;
            gpu_gen = 14u; gpu_var_ch = 0x53u; /* 'S' */ chip_id = 0x6020u; max_freq = 1398000u;
            break;
        case AGXW_PROFILE_T6021:
            want_fam = 0x06u; want_var = 0x04u; want_dies = 1u; want_clusters = 4u; want_cores = 10u;
            gpu_gen = 14u; gpu_var_ch = 0x43u; /* 'C' */ chip_id = 0x6021u; max_freq = 1398000u;
            break;
        case AGXW_PROFILE_T6022:
            want_fam = 0x06u; want_var = 0x04u; want_dies = 2u; want_clusters = 8u; want_cores = 10u;
            gpu_gen = 14u; gpu_var_ch = 0x44u; /* 'D' */ chip_id = 0x6022u; max_freq = 1398000u;
            break;
        default:
            return AGXW_G17_PARAMS_ERR_NODEV;
        }
        if (((identity->id_version >> 24) & 0xffu) != want_fam ||
            ((identity->id_version >> 16) & 0xffu) != want_var ||
            dies != want_dies || clusters != want_clusters ||
            (cores != want_cores && !(profile->id == AGXW_PROFILE_T8112 && cores == 8u)) ||
            total == 0u || total > want_clusters * want_cores)
            return AGXW_G17_PARAMS_ERR_NODEV;
        if (count > AGXW_G17_PARAMS_MAX_CLUSTERS)
            return AGXW_G17_PARAMS_ERR_IO;

        out->gpu_generation = gpu_gen;
        out->gpu_variant = gpu_var_ch;
        out->gpu_revision = revision;
        out->chip_id = chip_id;
        out->num_dies = dies;
        out->num_clusters_total = clusters;
        out->num_cores_per_cluster = cores;
        for (uint32_t c = 0; c < count; c++)
            out->core_masks[c] = masks[c];
        out->max_frequency_khz = max_freq;
        out->usc_generation = 2u; /* AGX2 */
        out->gpu_hal_generation = 0u; /* DRM_ASAHI_GPU_HAL_LEGACY */
        out->max_commands_per_submission = MAX_COMMANDS;
        out->max_attachments = MAX_ATTACHMENTS;
        out->command_timestamp_frequency_hz = TIMESTAMP_HZ;
        out->vm_start = profile->user_start;
        out->vm_end = profile->user_end;
        out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;
        out->memory_limit = 0u;
        out->client_memory_limit = 0u;
        out->features = AGXW_G17_FEATURE_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_ORDERED_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED;
        return 0;
    }

    if (profile->id == AGXW_PROFILE_T8122 || profile->id == AGXW_PROFILE_T8132)
    {
        uint32_t want_fam = 0x07u, want_var = 0x02u, want_clusters = 1u;
        uint32_t gpu_gen = 15u, gpu_var_ch = 0x47u, chip_id = 0x8122u;
        uint32_t max_freq = 1398000u, hal_gen = 0u;
        uint64_t feats = AGXW_G17_FEATURE_VM_STATUS |
                         AGXW_G17_FEATURE_PER_COMMAND_INPUT_SYNCS |
                         AGXW_G17_FEATURE_EXACT_PRIOR_BARRIERS |
                         AGXW_G17_FEATURE_FRAGMENT_BARRIERS |
                         AGXW_G17_FEATURE_RENDER_RAY_QUERY |
                         AGXW_G17_FEATURE_BOUNDED_AS_BUILD |
                         AGXW_G17_FEATURE_COMPUTE_NO_QUERY_ACCESS |
                         AGXW_G17_FEATURE_RENDER_STAGE_PREFIXES_V2 |
                         AGXW_G17_FEATURE_RENDER_MESH_OUTPUT |
                         AGXW_G17_FEATURE_VDM_USC_INVALIDATE |
                         AGXW_G17_FEATURE_ORDERED_FRAGMENT_BARRIERS |
                         AGXW_G17_FEATURE_ORDERED_PARTIAL_RENDERS |
                         AGXW_G17_FEATURE_COMPUTE_TI_SPILL_LAUNCH |
                         AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED;
        if (profile->id == AGXW_PROFILE_T8122)
        {
            want_fam = 0x07u; want_var = 0x02u; want_clusters = 1u;
            gpu_gen = 15u; gpu_var_ch = 0x47u; /* 'G' */ chip_id = 0x8122u;
            max_freq = 1398000u; hal_gen = 0u;
        }
        else /* AGXW_PROFILE_T8132 */
        {
            want_fam = 0x0au; want_var = 0x02u; want_clusters = 1u;
            gpu_gen = 16u; gpu_var_ch = 0x47u; /* 'G' */ chip_id = 0x8132u;
            max_freq = 1470000u; hal_gen = 200u;
            feats |= AGXW_G17_FEATURE_FEW_PRIMITIVES | AGXW_G17_FEATURE_TILE_BUFFER_48K;
        }
        if (((identity->id_version >> 24) & 0xffu) != want_fam ||
            ((identity->id_version >> 16) & 0xffu) != want_var ||
            dies != 1u || clusters != want_clusters || cores != 10u ||
            total == 0u || total > want_clusters * 10u)
            return AGXW_G17_PARAMS_ERR_NODEV;
        if (count > AGXW_G17_PARAMS_MAX_CLUSTERS)
            return AGXW_G17_PARAMS_ERR_IO;

        out->gpu_generation = gpu_gen;
        out->gpu_variant = gpu_var_ch;
        out->gpu_revision = revision;
        out->chip_id = chip_id;
        out->num_dies = dies;
        out->num_clusters_total = clusters;
        out->num_cores_per_cluster = cores;
        for (uint32_t c = 0; c < count; c++)
            out->core_masks[c] = masks[c];
        out->max_frequency_khz = max_freq;
        out->usc_generation = USC_GENERATION;
        out->gpu_hal_generation = hal_gen;
        out->max_commands_per_submission = MAX_COMMANDS;
        out->max_attachments = MAX_ATTACHMENTS;
        out->command_timestamp_frequency_hz = TIMESTAMP_HZ;
        out->vm_start = profile->user_start;
        out->vm_end = profile->user_end;
        out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;
        out->memory_limit = 0u;
        out->client_memory_limit = 0u;
        out->features = feats;
        return 0;
    }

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
        out->max_commands_per_submission = 64u; /* multi-command submission (<= AGXW_G17R_MAX_COMMANDS) */
        out->max_attachments = MAX_ATTACHMENTS;
        out->command_timestamp_frequency_hz = TIMESTAMP_HZ;
        out->vm_start = profile->user_start;
        out->vm_end = profile->user_end;
        out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;
        out->memory_limit = 0u;
        out->client_memory_limit = 0u;
        /* G15C 26B123 runs Linux's g16 backend (g16/mod.rs:1159 soft_faults()=true,
         * g16/fw/initdata.rs:535 GLOBALS +0x1235=3 and +0x1239=1), supporting
         * hardware SOFT_FAULTS (can still be masked via DriverKey AgxwG15SoftFaults=0). */
        out->features = AGXW_G17_FEATURE_SOFT_FAULTS |
                        AGXW_G17_FEATURE_EXACT_PRIOR_BARRIERS |
                        AGXW_G17_FEATURE_FEW_PRIMITIVES |
                        AGXW_G17_FEATURE_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_RENDER_RAY_QUERY |
                        AGXW_G17_FEATURE_BOUNDED_AS_BUILD |
                        AGXW_G17_FEATURE_COMPUTE_NO_QUERY_ACCESS |
                        AGXW_G17_FEATURE_RENDER_STAGE_PREFIXES_V2 |
                        AGXW_G17_FEATURE_RENDER_MESH_OUTPUT |
                        AGXW_G17_FEATURE_VDM_USC_INVALIDATE |
                        AGXW_G17_FEATURE_ORDERED_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_ORDERED_PARTIAL_RENDERS |
                        AGXW_G17_FEATURE_TILE_BUFFER_48K |
                        AGXW_G17_FEATURE_COMPUTE_TI_SPILL_LAUNCH |
                        AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED;
        return 0;
    }

    if (profile->id == AGXW_PROFILE_J715)
    {
        /* T8132 (M4, G16G, 25G83) on the agx16 backend, as the agx16 core
         * measured it on J715: ID_VERSION 0x0a021100 (family 0x0a, variant
         * 0x02), 1 die, 1 cluster of 10 cores. Mesa's G16G admission
         * (agx_chip.c) wants chip 0x8132, one die, one cluster, USC 3 and
         * HAL 200. No feature bits (AGXW_PROFILE_T8132's set is the agxw_g15
         * 26B123 backend's): soft faults are not enabled by the agx16
         * InitData, and the prior-barrier and per-command-sync contracts are
         * not implemented by the G16G job backend. MAX_COMMANDS (64 since
         * upstream 0c915f5b) is the KMD's AGXW_G17R_MAX_COMMANDS: it parses a
         * submission into single commands and this backend runs them one at a
         * time (can_pipeline 0). */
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

    if (profile->id == AGXW_PROFILE_J514S)
    {
        /* T6030 (M3 Pro, G15S): family 0x07, variant 0x03 ('S'), 1 die,
         * 2 clusters x 9 cores (10-bit core_mask stride; 14 or 18 active cores). */
        if (((identity->id_version >> 24) & 0xffu) != 0x07u ||
            ((identity->id_version >> 16) & 0xffu) != 0x03u ||
            dies != 1u || clusters != 2u || (cores != 9u && cores != 10u) ||
            total == 0u || total > 20u)
            return AGXW_G17_PARAMS_ERR_NODEV;
        if (count > AGXW_G17_PARAMS_MAX_CLUSTERS)
            return AGXW_G17_PARAMS_ERR_IO;

        out->gpu_generation = 15u;
        out->gpu_variant = 0x53u; /* 'S' */
        out->gpu_revision = revision;
        out->chip_id = 0x6030u;
        out->num_dies = dies;
        out->num_clusters_total = clusters;
        out->num_cores_per_cluster = mask_stride;
        for (uint32_t c = 0; c < count; c++)
            out->core_masks[c] = masks[c];
        out->max_frequency_khz = 1380000u;
        out->usc_generation = USC_GENERATION;
        out->gpu_hal_generation = 0u; /* DRM_ASAHI_GPU_HAL_LEGACY */
        out->max_commands_per_submission = 64u; /* multi-command submission (<= AGXW_G17R_MAX_COMMANDS) */
        out->max_attachments = MAX_ATTACHMENTS;
        out->command_timestamp_frequency_hz = TIMESTAMP_HZ;
        out->vm_start = profile->user_start;
        out->vm_end = profile->user_end;
        out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;
        out->memory_limit = 0u;
        out->client_memory_limit = 0u;
        /* Match G15C 26B123 feature parity (Linux g16/mod.rs:1159 + initdata +0xe2d=3/+0xe31=1). */
        out->features = AGXW_G17_FEATURE_SOFT_FAULTS |
                        AGXW_G17_FEATURE_EXACT_PRIOR_BARRIERS |
                        AGXW_G17_FEATURE_FEW_PRIMITIVES |
                        AGXW_G17_FEATURE_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_RENDER_RAY_QUERY |
                        AGXW_G17_FEATURE_BOUNDED_AS_BUILD |
                        AGXW_G17_FEATURE_COMPUTE_NO_QUERY_ACCESS |
                        AGXW_G17_FEATURE_RENDER_STAGE_PREFIXES_V2 |
                        AGXW_G17_FEATURE_RENDER_MESH_OUTPUT |
                        AGXW_G17_FEATURE_VDM_USC_INVALIDATE |
                        AGXW_G17_FEATURE_ORDERED_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_ORDERED_PARTIAL_RENDERS |
                        AGXW_G17_FEATURE_TILE_BUFFER_48K |
                        AGXW_G17_FEATURE_COMPUTE_TI_SPILL_LAUNCH |
                        AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED;
        return 0;
    }

    if (profile->id == AGXW_PROFILE_J804)
    {
        /* T8152 (Apple M6, G18G — J804 MBP / J873 Mac mini): family 0x0c,
         * variant 0x02 ('G'), 1 die, 2 clusters (mGPUs) x 6 cores = 12 max
         * (binned nonzero masks 1..12 admitted). Mesa agx_chip.c gates 0x8152
         * on DRM_ASAHI_GPU_HAL_300 (300), NOT 400. Do NOT set SOFT_FAULTS
         * without fault_control=0xb, and do NOT set EXACT_PRIOR_BARRIERS
         * (asserted false in Mesa hk_queue.c:3677 on G18 scratch renders). */
        if (((identity->id_version >> 24) & 0xffu) != 0x0cu ||
            ((identity->id_version >> 16) & 0xffu) != 0x02u ||
            dies != 1u || clusters != 2u || cores != 6u ||
            total == 0u || total > 12u)
            return AGXW_G17_PARAMS_ERR_NODEV;
        if (count > AGXW_G17_PARAMS_MAX_CLUSTERS)
            return AGXW_G17_PARAMS_ERR_IO;

        out->gpu_generation = 18u;
        out->gpu_variant = 0x47u; /* 'G' */
        out->gpu_revision = revision;
        out->chip_id = 0x8152u;
        out->num_dies = dies;
        out->num_clusters_total = clusters;
        out->num_cores_per_cluster = cores;
        for (uint32_t c = 0; c < count; c++)
            out->core_masks[c] = masks[c];
        out->max_frequency_khz = 1735000u; /* J873 default P13; live ADT overrides via agxw_g18_params_apply_max_freq */
        out->usc_generation = USC_GENERATION;
        out->gpu_hal_generation = GPU_HAL_GENERATION; /* DRM_ASAHI_GPU_HAL_300 */
        out->max_commands_per_submission = MAX_COMMANDS;
        out->max_attachments = MAX_ATTACHMENTS;
        out->command_timestamp_frequency_hz = TIMESTAMP_HZ;
        out->vm_start = profile->user_start;
        out->vm_end = profile->user_end;
        out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;
        out->memory_limit = 0u;
        out->client_memory_limit = 0u;
        out->features = AGXW_G17_FEATURE_VM_STATUS |
                        AGXW_G17_FEATURE_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_COMPUTE_NO_QUERY_ACCESS |
                        AGXW_G17_FEATURE_G18_GRAPHICS_SCRATCH |
                        AGXW_G17_FEATURE_G18_NATIVE_TILE_SAMPLES |
                        AGXW_G17_FEATURE_ORDERED_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_ORDERED_PARTIAL_RENDERS |
                        AGXW_G17_FEATURE_G18_COMPUTE_RESOURCES |
                        AGXW_G17_FEATURE_RETIRED_RENDER_STAMPS |
                        AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED;
        return 0;
    }

    if (profile->id == AGXW_PROFILE_T8140 || profile->id == AGXW_PROFILE_T6040 ||
        profile->id == AGXW_PROFILE_T6041)
    {
        /* AGX_CHIP_G17P native HAL200 SoCs:
         *   T8140 (A18 Pro, J700 Neo): family 0x0a, variant 0x00 ('P'), 1 die, 1x6 cores
         *   T6040 (M4 Pro):            family 0x0a, variant 0x03 ('S'), 1 die, 2x10 cores
         *   T6041 (M4 Max):            family 0x0a, variant 0x04 ('C'), 1 die, 4x10 cores
         * Mesa agx_chip.h maps (0x8140,17,'P'), (0x6040,16,'S',HAL200) and
         * (0x6041,16,'C',HAL200) to AGX_CHIP_G17P (AGX_SOC_NATIVE). */
        uint32_t want_fam = 0x0au, want_var = 0x00u, want_clusters = 1u, want_cores = 6u;
        uint32_t gpu_gen = 17u, gpu_var_ch = 0x50u, chip_id = 0x8140u, max_freq = 1470000u;
        if (profile->id == AGXW_PROFILE_T6040)
        {
            want_var = 0x03u; want_clusters = 2u; want_cores = 10u;
            gpu_gen = 16u; gpu_var_ch = 0x53u; /* 'S' */ chip_id = 0x6040u; max_freq = 1578000u;
        }
        else if (profile->id == AGXW_PROFILE_T6041)
        {
            want_var = 0x04u; want_clusters = 4u; want_cores = 10u;
            gpu_gen = 16u; gpu_var_ch = 0x43u; /* 'C' */ chip_id = 0x6041u; max_freq = 1578000u;
        }
        if (((identity->id_version >> 24) & 0xffu) != want_fam ||
            ((identity->id_version >> 16) & 0xffu) != want_var ||
            dies != 1u || clusters != want_clusters || cores != want_cores ||
            total == 0u || total > want_clusters * want_cores)
            return AGXW_G17_PARAMS_ERR_NODEV;
        if (count > AGXW_G17_PARAMS_MAX_CLUSTERS)
            return AGXW_G17_PARAMS_ERR_IO;

        out->gpu_generation = gpu_gen;
        out->gpu_variant = gpu_var_ch;
        out->gpu_revision = revision;
        out->chip_id = chip_id;
        out->num_dies = dies;
        out->num_clusters_total = clusters;
        out->num_cores_per_cluster = cores;
        for (uint32_t c = 0; c < count; c++)
            out->core_masks[c] = masks[c];
        out->max_frequency_khz = max_freq;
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
        out->features = AGXW_G17_FEATURE_VM_STATUS |
                        AGXW_G17_FEATURE_PER_COMMAND_INPUT_SYNCS |
                        AGXW_G17_FEATURE_EXACT_PRIOR_BARRIERS |
                        AGXW_G17_FEATURE_FEW_PRIMITIVES |
                        AGXW_G17_FEATURE_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_RENDER_RAY_QUERY |
                        AGXW_G17_FEATURE_BOUNDED_AS_BUILD |
                        AGXW_G17_FEATURE_COMPUTE_NO_QUERY_ACCESS |
                        AGXW_G17_FEATURE_RENDER_STAGE_PREFIXES_V2 |
                        AGXW_G17_FEATURE_RENDER_MESH_OUTPUT |
                        AGXW_G17_FEATURE_VDM_USC_INVALIDATE |
                        AGXW_G17_FEATURE_ORDERED_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_ORDERED_PARTIAL_RENDERS |
                        AGXW_G17_FEATURE_TILE_BUFFER_48K |
                        AGXW_G17_FEATURE_COMPUTE_TI_SPILL_LAUNCH |
                        AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED;
        return 0;
    }

    if (profile->id == AGXW_PROFILE_T6050_S || profile->id == AGXW_PROFILE_T6050_C ||
        profile->id == AGXW_PROFILE_T6050_D)
    {
        /* T6050 (Apple M5 Pro G17S, M5 Max G17C, M5 Ultra G17D):
         *   G17S: family 0x0b, variant 0x03 ('S'), 1 die, 2x10 cores
         *   G17C: family 0x0b, variant 0x04 ('C'), 1 die, 4x10 cores
         *   G17D: family 0x0b, variant 0x04/0x06 ('D'), 2 dies, 8x10 cores */
        uint32_t want_dies = 1u, want_clusters = 2u, gpu_var_ch = 0x53u;
        const uint32_t hw_fam = (identity->id_version >> 24) & 0xffu;
        const uint32_t hw_var = (identity->id_version >> 16) & 0xffu;
        int var_ok = 0;
        if (profile->id == AGXW_PROFILE_T6050_S)
        {
            want_dies = 1u; want_clusters = 2u; gpu_var_ch = 0x53u; /* 'S' */
            var_ok = (hw_var == 0x03u);
        }
        else if (profile->id == AGXW_PROFILE_T6050_C)
        {
            want_dies = 1u; want_clusters = 4u; gpu_var_ch = 0x43u; /* 'C' */
            var_ok = (hw_var == 0x04u);
        }
        else
        {
            want_dies = 2u; want_clusters = 8u; gpu_var_ch = 0x44u; /* 'D' */
            var_ok = (hw_var == 0x04u || hw_var == 0x06u);
        }
        if (hw_fam != 0x0bu || !var_ok || dies != want_dies || clusters != want_clusters ||
            cores != 10u || total == 0u || total > want_clusters * 10u)
            return AGXW_G17_PARAMS_ERR_NODEV;
        if (count > AGXW_G17_PARAMS_MAX_CLUSTERS)
            return AGXW_G17_PARAMS_ERR_IO;

        out->gpu_generation = GPU_GENERATION;
        out->gpu_variant = gpu_var_ch;
        out->gpu_revision = revision;
        out->chip_id = 0x6050u;
        out->num_dies = dies;
        out->num_clusters_total = clusters;
        out->num_cores_per_cluster = cores;
        for (uint32_t c = 0; c < count; c++)
            out->core_masks[c] = masks[c];
        out->max_frequency_khz = 1620000u; /* M5 Pro/Max/Ultra P13 top operating point */
        out->usc_generation = USC_GENERATION;
        out->gpu_hal_generation = GPU_HAL_GENERATION;
        out->max_commands_per_submission = MAX_COMMANDS;
        out->max_attachments = MAX_ATTACHMENTS;
        out->command_timestamp_frequency_hz = TIMESTAMP_HZ;
        out->vm_start = profile->user_start;
        out->vm_end = profile->user_end;
        out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;
        out->memory_limit = 0u;
        out->client_memory_limit = 0u;
        out->features = AGXW_G17_FEATURE_SOFT_FAULTS |
                        AGXW_G17_FEATURE_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_RENDER_RESOURCES |
                        AGXW_G17_FEATURE_COMPUTE_MATRIX |
                        AGXW_G17_FEATURE_COMPUTE_RESOURCES |
                        AGXW_G17_FEATURE_COMPUTE_VISIBLE_COMPLETION |
                        AGXW_G17_FEATURE_ORDERED_FRAGMENT_BARRIERS |
                        AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED;
        return 0;
    }

    /* m5/mod.rs probe (J813 / J704 T8142 G17G): family 0xb, one die, 10 cores or 8 (two fused off). */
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
    out->max_frequency_khz = profile->id == AGXW_PROFILE_J704 ? 1620000u : MAX_FREQUENCY_KHZ;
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
                    AGXW_G17_FEATURE_FRAGMENT_BARRIERS |
                    AGXW_G17_FEATURE_RENDER_RESOURCES |
                    AGXW_G17_FEATURE_COMPUTE_MATRIX |
                    AGXW_G17_FEATURE_COMPUTE_RESOURCES |
                    AGXW_G17_FEATURE_COMPUTE_VISIBLE_COMPLETION |
                    AGXW_G17_FEATURE_COMPUTE_NO_QUERY_ACCESS |
                    AGXW_G17_FEATURE_ORDERED_FRAGMENT_BARRIERS |
                    AGXW_G17_FEATURE_TILE_BUFFER_48K;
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

void agxw_g18_params_apply_max_freq(struct agxw_g17_params_global *params,
                                    uint32_t max_frequency_khz)
{
    if (params != NULL && max_frequency_khz >= 100000u && max_frequency_khz <= 4000000u)
        params->max_frequency_khz = max_frequency_khz;
}
