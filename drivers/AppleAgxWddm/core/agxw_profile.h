/* SPDX-License-Identifier: MIT */
#ifndef AGXW_PROFILE_H
#define AGXW_PROFILE_H
#include "agx_uat.h"

/* Requested software geometry, not proof of connected hardware identity.
 * Public source: Linux e50ba38b, asahi/{pgtable.rs,m5/drm.rs,m5/vm_layout.rs};
 * Mesa 3d7e4883, src/asahi/lib/agx_m5_va.h. See integration/agx-wddm-profile. */
enum agxw_profile_id
{
    AGXW_PROFILE_G14 = 0,
    AGXW_PROFILE_J813 = 1,
    AGXW_PROFILE_J516C = 2,
    /* J715 (MacBook Air 15" M4, T8132, G16G, firmware 25G83): single ASC
     * like J516c; KMD ranges as Mesa reserves them on every native AGX3 chip. */
    AGXW_PROFILE_J715 = 3
};
struct agxw_hardware_profile
{
    uint32_t id;
    struct ntasi_agx_uat_params uat;
    /* The client's GPU VA: [user_start, user_end) minus [private_start,
     * private_end) and optional [private2_start, private2_end), the KMD's own.
     * J813: Linux m5/drm.rs user_range; J516c: dual 32 MiB-aligned G15C ranges. */
    uint64_t user_start, user_end;
    uint64_t private_start, private_end;
    uint64_t private2_start, private2_end;
    uint64_t compact_end, data_start;
    /* The lowest USC window base and command address (J813: m5/vm_layout.rs
     * DRIVER_BASE, as QueueUscWindow::validate and user_range_contains). */
    uint64_t driver_base;
};
const struct agxw_hardware_profile *agxw_profile_lookup(uint32_t id);
int agxw_profile_valid(const struct agxw_hardware_profile *profile);
int agxw_profile_is_42bit(const struct agxw_hardware_profile *profile);
int agxw_profile_in_driver_range(const struct agxw_hardware_profile *profile,
                                 uint64_t address, uint64_t size);
int agxw_profile_user_range(const struct agxw_hardware_profile *profile,
                            uint64_t address, uint64_t size);
/* Root (level 2) index bits for this profile's IAS: 3 for G14, 6 for J813;
 * 0 for an invalid profile. */
uint32_t agxw_profile_root_index_bits(const struct agxw_hardware_profile *profile);
/* G17 render path. agxw_context_private_validate with the profile's VA
 * limits: the whole 4 GiB USC window starting at usc_exec_base must be user
 * address space from driver_base up; on J813 the base is also 4 GiB aligned
 * (m5/command.rs QueueUscWindow::validate). Returns 0 or -1. */
struct agxw_context_private;
struct agxw_submit_private;
int agxw_profile_context_private_validate(const struct agxw_hardware_profile *profile,
                                          const struct agxw_context_private *ctx,
                                          uint32_t blob_size);
/* G17 render path: submit private data v1 (flags 0) or v5 (read/clean ranges
 * sorted, non-overlapping, clean within read, inside the profile's user VA),
 * no syncs, no result allocation. Returns 0 or -1. */
int agxw_profile_submit_private_validate(const struct agxw_hardware_profile *profile,
                                         const struct agxw_submit_private *submit,
                                         uint32_t blob_size);
/* G17 render (security fix 1a): the part of the driver range that can be
 * reserved per process with DxgkCbReserveGpuVirtualAddressRange, whose base
 * and size must be multiples of VidMm's leaf coverage. For J813 and a 32 MiB
 * coverage that is [0x10_0200_0000, 0x18_0000_0000); the 28 MiB head
 * [0x10_0040_0000, 0x10_0200_0000) shares the first leaf with client pages and
 * is guarded by the paging path instead. Returns 0, or -1 (no such range). */
int agxw_profile_driver_reservation(const struct agxw_hardware_profile *profile,
                                    uint64_t leaf_coverage, uint64_t *base,
                                    uint64_t *size);
/* Secondary leaf-aligned KMD driver reservation (J516c G15C CLIENT_APERTURE
 * [0x70_0000_0000, 0x71_0000_0000)). Returns 0, or -1 if none exists. */
int agxw_profile_driver_reservation_secondary(
    const struct agxw_hardware_profile *profile, uint64_t leaf_coverage,
    uint64_t *base, uint64_t *size);
/* Security fix 4: a journal detail for a context private blob that never
 * reads past blob_size. Tag (bits 56..63) 1: bits 0..55 are usc_exec_base;
 * tag 2: the blob was too short (or NULL) and bits 0..31 are its size. */
#define AGXW_PROFILE_DETAIL_USC_BASE 1u
#define AGXW_PROFILE_DETAIL_SHORT_BLOB 2u
uint64_t agxw_profile_context_private_detail(const struct agxw_context_private *ctx,
                                             uint32_t blob_size);
#endif
