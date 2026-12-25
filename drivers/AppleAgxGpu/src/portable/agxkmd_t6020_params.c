/* SPDX-License-Identifier: MIT */
#include "agxkmd_t6020_params.h"

#include <string.h>

void agxkmd_t6020_params_provisional(struct ntasi_kmd_uapi_params_global *out)
{
    if (out == NULL)
        return;

    memset(out, 0, sizeof(*out));

    out->gpu_generation = 14;
    out->gpu_variant = (uint32_t)'S';
    out->chip_id = 0x6020;
    out->num_dies = 1;

    out->vm_start = 0x4000ull;
    out->vm_end = 0x7fffff8000ull;
    out->vm_kernel_min_size = 0x20000000ull;
    out->max_commands_per_submission = 64;
    out->max_attachments = 16;
    out->command_timestamp_frequency_hz = 1000000000ull;
}

static bool valid_revision(uint32_t revision)
{
    return revision == 0x00u || revision == 0x01u ||
           revision == 0x10u || revision == 0x11u ||
           revision == 0x20u || revision == 0x21u;
}

static uint32_t popcount32(uint32_t value)
{
    uint32_t count = 0;
    while (value != 0) {
        value &= value - 1u;
        count++;
    }
    return count;
}

int agxkmd_t6020_identity_decode(
    const struct agxkmd_t6020_id_registers *registers,
    struct agxkmd_t6020_identity *out)
{
    uint32_t packed[3];
    uint32_t hardware_generation;
    uint32_t hardware_variant;
    uint32_t revision;
    uint32_t clusters_per_die;
    uint32_t num_dies;
    uint32_t num_clusters;
    uint32_t num_cores;
    uint32_t core_mask;

    if (registers == NULL || out == NULL)
        return AGXKMD_T6020_ID_ERR_ARGUMENT;
    hardware_generation = (registers->id_version >> 24) & 0xffu;
    hardware_variant = (registers->id_version >> 16) & 0xffu;
    revision = (registers->id_version >> 8) & 0xffu;
    if (hardware_generation != 6u || hardware_variant != 3u ||
        !valid_revision(revision))
        return AGXKMD_T6020_ID_ERR_VERSION;

    num_cores = registers->id_counts_1 & 0xffu;
    clusters_per_die = (registers->id_counts_1 >> 8) & 0xffu;
    num_dies = (registers->id_counts_1 >> 16) & 0xfu;
    num_clusters = clusters_per_die * num_dies;
    if (num_dies != 1u || clusters_per_die == 0u ||
        num_clusters > 2u || num_cores == 0u || num_cores > 10u)
        return AGXKMD_T6020_ID_ERR_TOPOLOGY;

    packed[0] = registers->core_masks_g14x[0];
    packed[1] = registers->core_masks_g14x[1];
    packed[2] = registers->core_masks_g14x[2];
    core_mask = (1u << num_cores) - 1u;
    memset(out, 0, sizeof(*out));
    out->gpu_revision = revision;
    out->num_clusters = num_clusters;
    out->num_cores = num_cores;
    out->num_gps = (registers->id_counts_2 >> 16) & 0xffu;
    for (uint32_t cluster = 0; cluster < num_clusters; cluster++) {
        uint32_t mask = packed[0] & core_mask;

        if (mask == 0)
            return AGXKMD_T6020_ID_ERR_CORE_MASK;
        out->core_masks[cluster] = mask;
        for (uint32_t word = 0; word < 3u; word++) {
            packed[word] >>= num_cores;
            if (word < 2u)
                packed[word] |= packed[word + 1u] << (32u - num_cores);
        }
        out->total_active_cores += popcount32(mask);
    }
    if (packed[0] != 0 || packed[1] != 0 || packed[2] != 0)
        return AGXKMD_T6020_ID_ERR_CORE_MASK;
    return AGXKMD_T6020_ID_OK;
}

int agxkmd_t6020_params_measured(
    const struct agxkmd_t6020_id_registers *registers,
    uint32_t max_frequency_khz, bool soft_faults,
    struct ntasi_kmd_uapi_params_global *out)
{
    struct agxkmd_t6020_identity identity;
    int rc;

    if (out == NULL)
        return AGXKMD_T6020_ID_ERR_ARGUMENT;
    if (max_frequency_khz == 0)
        return AGXKMD_T6020_ID_ERR_FREQUENCY;
    rc = agxkmd_t6020_identity_decode(registers, &identity);
    if (rc != AGXKMD_T6020_ID_OK)
        return rc;

    agxkmd_t6020_params_provisional(out);
    out->features = soft_faults ? NTASI_KMD_UAPI_FEATURE_SOFT_FAULTS : 0;
    out->gpu_revision = identity.gpu_revision;
    out->num_clusters_total = identity.num_clusters;
    out->num_cores_per_cluster = identity.num_cores;
    out->max_frequency_khz = max_frequency_khz;
    for (uint32_t cluster = 0; cluster < identity.num_clusters; cluster++)
        out->core_masks[cluster] = identity.core_masks[cluster];
    return AGXKMD_T6020_ID_OK;
}

/*
 * Is `p` a complete measured T6020 record, or something that merely claims to
 * be one? Every test below is a fact this driver already proved once when it
 * decoded the identity registers; re-testing them at the publication boundary
 * is what keeps a partially-cleared or stale device context from reaching a
 * user-mode consumer as a plausible-looking device model.
 */
static bool params_measurement_complete(
    const struct ntasi_kmd_uapi_params_global *p)
{
    struct ntasi_kmd_uapi_params_global reference;
    uint64_t mask_limit;

    if (p == NULL)
        return false;

    /* The invariant T6020/G14X identity must still be the one this driver is
     * source-pinned to. */
    agxkmd_t6020_params_provisional(&reference);
    if (p->gpu_generation != reference.gpu_generation ||
        p->gpu_variant != reference.gpu_variant ||
        p->chip_id != reference.chip_id ||
        p->num_dies != reference.num_dies ||
        p->vm_start != reference.vm_start ||
        p->vm_end != reference.vm_end ||
        p->vm_kernel_min_size != reference.vm_kernel_min_size ||
        p->max_commands_per_submission !=
            reference.max_commands_per_submission ||
        p->max_attachments != reference.max_attachments ||
        p->command_timestamp_frequency_hz !=
            reference.command_timestamp_frequency_hz)
        return false;

    /* The measured half must be entirely present. */
    if (p->num_clusters_total == 0u || p->num_clusters_total > 2u ||
        p->num_cores_per_cluster == 0u || p->num_cores_per_cluster > 10u ||
        p->max_frequency_khz == 0u)
        return false;

    mask_limit = (UINT64_C(1) << p->num_cores_per_cluster) - UINT64_C(1);
    for (uint32_t i = 0; i < NTASI_KMD_UAPI_MAX_CLUSTERS; i++) {
        if (i < p->num_clusters_total) {
            if (p->core_masks[i] == 0 || p->core_masks[i] > mask_limit)
                return false;
        } else if (p->core_masks[i] != 0) {
            return false;
        }
    }
    return true;
}

int agxkmd_t6020_params_publish(
    bool measured_valid,
    const struct ntasi_kmd_uapi_params_global *measured,
    struct ntasi_kmd_uapi_params_global *out)
{
    if (out == NULL)
        return AGXKMD_T6020_PARAMS_PROVISIONAL;
    if (!measured_valid || !params_measurement_complete(measured)) {
        agxkmd_t6020_params_provisional(out);
        return AGXKMD_T6020_PARAMS_PROVISIONAL;
    }
    *out = *measured;
    return AGXKMD_T6020_PARAMS_MEASURED;
}


void agxkmd_t6000_params_provisional(struct ntasi_kmd_uapi_params_global *out)
{
    agxkmd_t6020_params_provisional(out);
    if (out == NULL)
        return;
    out->gpu_generation = 13;
    out->gpu_variant = (uint32_t)'S';
    out->chip_id = 0x6000;
    out->num_dies = 1;
}

int agxkmd_t6000_identity_decode(
    const struct agxkmd_t6000_id_registers *registers,
    struct agxkmd_t6000_identity *out)
{
    uint64_t packed;
    uint32_t hardware_generation;
    uint32_t hardware_variant;
    uint32_t revision;
    uint32_t num_clusters;
    uint32_t num_cores;
    uint32_t core_mask;

    if (registers == NULL || out == NULL)
        return AGXKMD_T6020_ID_ERR_ARGUMENT;
    hardware_generation = (registers->id_version >> 24) & 0xffu;
    hardware_variant = (registers->id_version >> 16) & 0xffu;
    revision = (registers->id_version >> 8) & 0xffu;
    if (hardware_generation != 4u || hardware_variant != 3u ||
        !valid_revision(revision))
        return AGXKMD_T6020_ID_ERR_VERSION;

    num_cores = registers->id_counts_1 & 0xffu;
    num_clusters = (registers->id_clusters >> 12) & 0xffu;
    if (num_clusters == 0u || num_clusters > 2u ||
        num_cores == 0u || num_cores > 8u)
        return AGXKMD_T6020_ID_ERR_TOPOLOGY;

    packed = (uint64_t)registers->core_masks[0] |
             ((uint64_t)registers->core_masks[1] << 32);
    core_mask = (1u << num_cores) - 1u;
    memset(out, 0, sizeof(*out));
    out->gpu_revision = revision;
    out->num_clusters = num_clusters;
    out->num_cores = num_cores;
    out->num_gps = (registers->id_counts_2 >> 16) & 0xffu;
    for (uint32_t cluster = 0; cluster < num_clusters; cluster++) {
        uint32_t mask = (uint32_t)(packed & core_mask);

        if (mask == 0)
            return AGXKMD_T6020_ID_ERR_CORE_MASK;
        out->core_masks[cluster] = mask;
        packed >>= num_cores;
        out->total_active_cores += popcount32(mask);
    }
    if (packed != 0)
        return AGXKMD_T6020_ID_ERR_CORE_MASK;
    return AGXKMD_T6020_ID_OK;
}

int agxkmd_t6000_params_measured(
    const struct agxkmd_t6000_id_registers *registers,
    uint32_t max_frequency_khz, bool soft_faults,
    struct ntasi_kmd_uapi_params_global *out)
{
    struct agxkmd_t6000_identity identity;
    int rc;

    if (out == NULL)
        return AGXKMD_T6020_ID_ERR_ARGUMENT;
    if (max_frequency_khz == 0)
        return AGXKMD_T6020_ID_ERR_FREQUENCY;
    rc = agxkmd_t6000_identity_decode(registers, &identity);
    if (rc != AGXKMD_T6020_ID_OK)
        return rc;

    agxkmd_t6000_params_provisional(out);
    out->features = soft_faults ? NTASI_KMD_UAPI_FEATURE_SOFT_FAULTS : 0;
    out->gpu_revision = identity.gpu_revision;
    out->num_clusters_total = identity.num_clusters;
    out->num_cores_per_cluster = identity.num_cores;
    out->max_frequency_khz = max_frequency_khz;
    for (uint32_t cluster = 0; cluster < identity.num_clusters; cluster++)
        out->core_masks[cluster] = identity.core_masks[cluster];
    return AGXKMD_T6020_ID_OK;
}

static bool params_measurement_complete_for(
    const struct ntasi_kmd_uapi_params_global *p,
    const struct ntasi_kmd_uapi_params_global *reference,
    uint32_t max_cores_per_cluster)
{
    uint64_t mask_limit;

    if (p == NULL)
        return false;
    if (p->gpu_generation != reference->gpu_generation ||
        p->gpu_variant != reference->gpu_variant ||
        p->chip_id != reference->chip_id ||
        p->num_dies != reference->num_dies ||
        p->vm_start != reference->vm_start ||
        p->vm_end != reference->vm_end ||
        p->vm_kernel_min_size != reference->vm_kernel_min_size ||
        p->max_commands_per_submission !=
            reference->max_commands_per_submission ||
        p->max_attachments != reference->max_attachments ||
        p->command_timestamp_frequency_hz !=
            reference->command_timestamp_frequency_hz)
        return false;
    if (p->num_clusters_total == 0u || p->num_clusters_total > 2u ||
        p->num_cores_per_cluster == 0u ||
        p->num_cores_per_cluster > max_cores_per_cluster ||
        p->max_frequency_khz == 0u)
        return false;
    mask_limit = (UINT64_C(1) << p->num_cores_per_cluster) - UINT64_C(1);
    for (uint32_t i = 0; i < NTASI_KMD_UAPI_MAX_CLUSTERS; i++) {
        if (i < p->num_clusters_total) {
            if (p->core_masks[i] == 0 || p->core_masks[i] > mask_limit)
                return false;
        } else if (p->core_masks[i] != 0) {
            return false;
        }
    }
    return true;
}

int agxkmd_t6000_params_publish(
    bool measured_valid,
    const struct ntasi_kmd_uapi_params_global *measured,
    struct ntasi_kmd_uapi_params_global *out)
{
    struct ntasi_kmd_uapi_params_global reference;

    if (out == NULL)
        return AGXKMD_T6020_PARAMS_PROVISIONAL;
    agxkmd_t6000_params_provisional(&reference);
    if (!measured_valid ||
        !params_measurement_complete_for(measured, &reference, 8u)) {
        agxkmd_t6000_params_provisional(out);
        return AGXKMD_T6020_PARAMS_PROVISIONAL;
    }
    *out = *measured;
    return AGXKMD_T6020_PARAMS_MEASURED;
}
