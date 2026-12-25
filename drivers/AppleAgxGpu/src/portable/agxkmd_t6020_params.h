/* SPDX-License-Identifier: MIT */
#ifndef AGXKMD_T6020_PARAMS_H
#define AGXKMD_T6020_PARAMS_H

#include <stdbool.h>
#include <stdint.h>

#include "../../cores/kmd-uapi-core/kmd_uapi.h"

enum agxkmd_t6020_identity_result {
    AGXKMD_T6020_ID_OK = 0,
    AGXKMD_T6020_ID_ERR_ARGUMENT = -1,
    AGXKMD_T6020_ID_ERR_VERSION = -2,
    AGXKMD_T6020_ID_ERR_TOPOLOGY = -3,
    AGXKMD_T6020_ID_ERR_CORE_MASK = -4,
    AGXKMD_T6020_ID_ERR_FREQUENCY = -5,
};

/* Which of the two identities GET_PARAMS actually published. */
enum agxkmd_t6020_params_source {
    AGXKMD_T6020_PARAMS_PROVISIONAL = 0,
    AGXKMD_T6020_PARAMS_MEASURED = 1,
};

struct agxkmd_t6020_id_registers {
    uint32_t id_version;
    uint32_t id_counts_1;
    uint32_t id_counts_2;
    uint32_t core_masks_g14x[3];
};

struct agxkmd_t6020_identity {
    uint32_t gpu_revision;
    uint32_t num_clusters;
    uint32_t num_cores;
    uint32_t num_gps;
    uint32_t total_active_cores;
    uint64_t core_masks[2];
};

/*
 * Fill only the architecture-level T6020/G14X values that are invariant in
 * the pinned Asahi G14X/V13_5 contract. Per-device fused, binned, and runtime
 * fields deliberately remain zero.
 *
 * This is the LAST-RESORT response, used only when nothing has been measured
 * off live SGX identity registers. It is not a description of the part: a
 * consumer that builds a device model from it gets zero clusters, zero cores
 * and zero frequency. See agxkmd_t6020_params_publish().
 */
void agxkmd_t6020_params_provisional(struct ntasi_kmd_uapi_params_global *out);

/* Decode current Linux Asahi's G14X ID_VERSION/COUNTS/core-mask contract.
 * This accepts only the T6020 shape used by this driver: hardware generation
 * code 6, S variant, one die, one or two clusters, at most ten logical cores
 * per cluster, and no leftover packed mask bits. */
int agxkmd_t6020_identity_decode(
    const struct agxkmd_t6020_id_registers *registers,
    struct agxkmd_t6020_identity *out);

/* Build the UAPI response only from decoded live identity plus an ADT-derived
 * maximum frequency. No fused/runtime field is left at a provisional zero. */
int agxkmd_t6020_params_measured(
    const struct agxkmd_t6020_id_registers *registers,
    uint32_t max_frequency_khz, bool soft_faults,
    struct ntasi_kmd_uapi_params_global *out);

/*
 * Decide what GET_PARAMS is allowed to publish, and publish it.
 *
 * `measured_valid` is the KMD's own record of whether
 * agxkmd_t6020_params_measured() ever succeeded against this powered device.
 * A caller that says "valid" is not believed on its word: the record is
 * re-checked here for internal consistency before it is published, because a
 * half-populated topology is strictly worse than none. Mesa's
 * agx_chip_from_params() (src/asahi/lib/agx_chip.c:9-25 at the pinned commit)
 * picks the command-stream architecture from num_clusters_total alone, and
 * agx_get_num_cores() (src/asahi/lib/agx_device.c:940-951) sizes scratch from
 * core_masks[], so both must be right together or neither may be offered.
 *
 * Returns AGXKMD_T6020_PARAMS_MEASURED with `*out` = `*measured`, or
 * AGXKMD_T6020_PARAMS_PROVISIONAL with `*out` = the provisional identity.
 *
 * DELIBERATELY INDEPENDENT OF FIRMWARE STATE. Generation, variant, revision,
 * cluster/core topology, core masks and maximum frequency are fuse and board
 * facts read from the powered SGX identity block and the ACPI _DSD; none of
 * them is produced by, or invalidated by, the GPU firmware coprocessor. Linux
 * Asahi reports exactly these fields straight out of its decoded GpuIdConfig
 * (drivers/gpu/drm/asahi/file.rs:304-330). Ioctls that genuinely need a live
 * firmware peer gate on it themselves.
 */
int agxkmd_t6020_params_publish(
    bool measured_valid,
    const struct ntasi_kmd_uapi_params_global *measured,
    struct ntasi_kmd_uapi_params_global *out);

/* T6000/G13S (M1 Pro/Max). G13 reports a different ID_VERSION generation
 * code (4, not G14X's 6) and keeps its two 32-bit core-mask words at
 * 0xd01500/0xd01514 instead of G14X's packed 0xe01500 array. Cluster count
 * comes from ID_CLUSTERS[19:12], not ID_COUNTS_1. Sources: drm/asahi
 * regs.rs get_gpu_id() G13 branch and hw/t600x.rs max_num_cores=8. */
struct agxkmd_t6000_id_registers {
    uint32_t id_version;
    uint32_t id_counts_1;
    uint32_t id_counts_2;
    uint32_t id_clusters;
    uint32_t core_masks[2];
};

struct agxkmd_t6000_identity {
    uint32_t gpu_revision;
    uint32_t num_clusters;
    uint32_t num_cores;
    uint32_t num_gps;
    uint32_t total_active_cores;
    uint64_t core_masks[2];
};

void agxkmd_t6000_params_provisional(struct ntasi_kmd_uapi_params_global *out);

int agxkmd_t6000_identity_decode(
    const struct agxkmd_t6000_id_registers *registers,
    struct agxkmd_t6000_identity *out);

int agxkmd_t6000_params_measured(
    const struct agxkmd_t6000_id_registers *registers,
    uint32_t max_frequency_khz, bool soft_faults,
    struct ntasi_kmd_uapi_params_global *out);

int agxkmd_t6000_params_publish(
    bool measured_valid,
    const struct ntasi_kmd_uapi_params_global *measured,
    struct ntasi_kmd_uapi_params_global *out);

#endif /* AGXKMD_T6020_PARAMS_H */
