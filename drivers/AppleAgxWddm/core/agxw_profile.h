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
    /* T6000/G13S, M1 Pro/Max. Same 39-bit UAT and user/kernel window as G14;
     * the initdata graph differs and is selected from the measured SGX
     * ID_VERSION generation, not from this profile id alone. */
    AGXW_PROFILE_T6000_G13 = 3,
    /* J313 (T8103, Apple M1 G13G, macOS 27.2.1 / 26B131): unified ACPI\AURA8101
     * adapter with 39-bit IAS / 40-bit OAS UAT, Direct DCP v27.2, and g14_v27_2
     * firmware backend. */
    AGXW_PROFILE_J313 = 4,
    /* J514s (T6030, Apple M3 Pro G15S): unified ACPI\AURA6030 adapter with
     * 42/42 UAT, Direct DCP, and G15 firmware backend (live-verified on J514s). */
    AGXW_PROFILE_J514S = 5,
    /* Compatibility alias for multi-GPU callers referencing T6030 by chip ID. */
    AGXW_PROFILE_T6030 = AGXW_PROFILE_J514S,
    /* J804 / J873 (T8152, Apple M6 G18G, macOS 27.0 / 26A428 & 27.2 / 26B123):
     * unified ACPI\AURA8151 (GPU+DCP) / ACPI\AURA8152 (render-only) adapter with
     * 42-bit IAS / 42-bit OAS UAT, dual ASCWrap-v8 post-office mailboxes, and
     * HAL400 UMA/SMA firmware backend (DRM_ASAHI_GPU_HAL_300 uAPI). */
    AGXW_PROFILE_J804 = 6,
    /* Wave 1 — agxw_g14_v27_2 LAYOUT_G14G (0x0c8a_8342_8392_04c8): */
    AGXW_PROFILE_T8112 = 7,      /* M2 G14G (5:2, 1x10, 39/40) */
    AGXW_PROFILE_T6000_V27 = 8,  /* M1 Pro G13S v27.2 (4:3, 2x8, 39/42) */
    AGXW_PROFILE_T6001 = 9,      /* M1 Max G13C v27.2 (4:4, 4x8, 39/42) */
    AGXW_PROFILE_T6002 = 10,     /* M1 Ultra G13D v27.2 (4:4, 2 dies / 8x8, 39/42) */
    /* Wave 2 — agxw_g15 31-obj single-ASC 26B123: */
    AGXW_PROFILE_T8122 = 11,     /* M3 G15G (7:2, 1x10, 42/42, HAL0) */
    AGXW_PROFILE_T8132 = 12,     /* M4 G16G (a:2, 1x10, 42/42, HAL200) */
    /* Wave 3 — agxw_g14_v27_2 LAYOUT_G14X + A18 Pro G17P + M5 J704: */
    AGXW_PROFILE_T6020 = 13,     /* M2 Pro G14S v27.2 (6:3, 2x10, 39/42) */
    AGXW_PROFILE_T6021 = 14,     /* M2 Max G14C v27.2 (6:4, 4x10, 39/42) */
    AGXW_PROFILE_T6022 = 15,     /* M2 Ultra G14D v27.2 (6:4, 2 dies / 8x10, 39/42) */
    AGXW_PROFILE_T8140 = 16,     /* A18 Pro / J700 Neo G17P (a:0, 1x6, 42/42, HAL200) */
    AGXW_PROFILE_J704 = 17,      /* M5 MBP 14" J704 G17G 13-OPP (b:2, 1x10, 42/42, HAL300) */
    /* Wave 4 — M5 Pro/Max/Ultra G17S/C/D + M4 Pro/Max G16S/C (Mesa G17P): */
    AGXW_PROFILE_T6050_S = 18,   /* M5 Pro G17S (b:3, 2x10, 42/42, HAL300) */
    AGXW_PROFILE_T6050_C = 19,   /* M5 Max G17C (b:4, 4x10, 42/42, HAL300) */
    AGXW_PROFILE_T6050_D = 20,   /* M5 Ultra G17D (b:6, 2 dies / 8x10, 42/42, HAL300) */
    AGXW_PROFILE_T6040 = 21,     /* M4 Pro G16S -> Mesa G17P (a:3, 2x10, 42/42, HAL200) */
    AGXW_PROFILE_T6041 = 22,     /* M4 Max G16C -> Mesa G17P (a:4, 4x10, 42/42, HAL200) */
    /* J715 (MacBook Air 15" M4, T8132, G16G, firmware 25G83) on our agx16 G16G
     * backend (config.g16: core/agxw_g16_boot.c, core/agxw_g16_job.c). Single
     * ASC like J516c; KMD ranges as Mesa reserves them on every native AGX3
     * chip. Selected only by the J715 INFs' AgxwDiagnosticHardwareProfile
     * (ROOT\AGXWJ715R); ACPI\AURA8132 and the live ADT select
     * AGXW_PROFILE_T8132 (agxw_g15, firmware 26B123) instead. It was 3 until
     * upstream took 3..22 (pinned to AppleAdtSelectAgxwProfileId). */
    AGXW_PROFILE_J715 = 23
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
int agxw_profile_is_unified(const struct agxw_hardware_profile *profile);
int agxw_profile_is_g14_v27_2(const struct agxw_hardware_profile *profile);
int agxw_profile_is_g15(const struct agxw_hardware_profile *profile);
int agxw_profile_is_g16x(const struct agxw_hardware_profile *profile);
int agxw_profile_is_agx3_dual(const struct agxw_hardware_profile *profile);
int agxw_profile_is_g18(const struct agxw_hardware_profile *profile);
int agxw_profile_is_single_asc(const struct agxw_hardware_profile *profile);
int agxw_profile_needs_uat_clean(const struct agxw_hardware_profile *profile);
/* The per-submit direct WriteBack flush policy behind AgxwSkipDirectFlush: nonzero when the KMD
 * may skip cleaning a WRITEBACK (CPU-cached) page the GPU reads. `policy` is the driver-key
 * tunable AgxwDirectFlushPolicy as the KMD keeps it: -1 automatic (absent or out of range), 0
 * always clean, 1 skip. Automatic skips on every generation but 13, as upstream decided: G15C and
 * G17G user leaves (UAT AttrIndex 2) snoop the CPU's caches, and G13 showed stale CPU-written
 * atlas pages. J715 never skips, whatever the policy says: its G16G user leaves do not snoop
 * (agx16, session 140: CPU-uploaded textures showed old memory through a cached view).
 * `profile` may be NULL (no profile selected yet). */
int agxw_profile_skip_direct_flush(const struct agxw_hardware_profile *profile,
                                   uint32_t gpu_generation, int32_t policy);
/* The A/B switch for the offscreen v6 offer below: the driver-key DWORD AgxwJ715OffscreenV6, read
 * once by StartDevice on J715's render-only start (absent or not a DWORD: the default). 0 turns
 * the offer off: the start reports submit private v5 and refuses v6, exactly as before G5. Any
 * other value is the default: the offer (G5, with G5b's write vector). */
#define AGXW_OFFSCREEN_V6_OFF 0u
#define AGXW_OFFSCREEN_V6_DEFAULT 1u
/* Submit private v6 for offscreen work on an adapter without the primary-write contract: nonzero
 * only for J715 on its render-only start (G17R, unified_start 0) with `policy` (the switch above)
 * not AGXW_OFFSCREEN_V6_OFF. That adapter (ROOT\AGXWJ715R) owns no display and its allocation
 * plans refuse every primary shape, so nothing on it is a primary: it reports
 * submit_private_max_version 6 (agxw_profile_offscreen_v6_max_version), which Mesa's
 * runtime-device bridge needs for D3D11, takes every well-formed v6 record, its write vector
 * included (agxw_profile_submit_private_validate), and keeps taking v1, v3 and v5. Every other
 * profile and start, whatever `policy` says: 0, as before G5. */
int agxw_profile_offscreen_v6(const struct agxw_hardware_profile *profile, int unified_start,
                              uint32_t policy);
/* The identity's submit_private_max_version once a G17 start has decided the offer above:
 * AGXW_SUBMIT_PRIVATE_VERSION_V6 when agxw_profile_offscreen_v6 offers, otherwise `reported`
 * (what the start reported before: v5 from AddDevice, or v6 for T6000_G13 or under J813's
 * first-draw lift) unchanged. With the switch at 0, J715's render-only start keeps v5. */
uint32_t agxw_profile_offscreen_v6_max_version(const struct agxw_hardware_profile *profile,
                                               int unified_start, uint32_t policy,
                                               uint32_t reported);
uint32_t agxw_profile_chip_id(const struct agxw_hardware_profile *profile);
uint32_t agxw_profile_gpu_generation(const struct agxw_hardware_profile *profile);
uint32_t agxw_profile_chip_variant(const struct agxw_hardware_profile *profile);
uint32_t agxw_profile_t6050_variant_byte(const struct agxw_hardware_profile *profile);
const char *agxw_profile_name(const struct agxw_hardware_profile *profile);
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
 * no syncs, no result allocation. v6 on the unified profiles and T6000_G13:
 * agxw_submit_private_validate_layout in this profile's VA, J715 included:
 * its write vector is every write the CPU or another device may observe
 * (agxw_agreement.h, section 2), not a list of primaries, and is not refused
 * (G5b; agxw_profile_offscreen_v6). Returns 0 or -1. */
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
