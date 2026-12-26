/* SPDX-License-Identifier: MIT */
#include <stddef.h>
#include "agxw_profile.h"
#include "agxw_contract.h"
#include "agxw_vm.h"

static const struct agxw_hardware_profile profiles[] = {
    {AGXW_PROFILE_G14,
     {39, 0},
     AGXW_VM_USER_START,
     AGXW_VM_USER_END,
     AGXW_VM_KERNEL_START,
     AGXW_VM_ADDRESS_END,
     0,
     0,
     0,
     0,
     AGXW_VM_USER_START},
    /* The client's window is Linux's (m5/drm.rs user_range: UAT_PGSZ to
     * 2^42 - 2 pages). Driver objects (agxw_agx3_job.h) live in
     * [0x10_0040_0000, 0x18_0000_0000) inside each device VM, the contract's
     * fixed J813 driver range; the client's own pages may sit below that (the
     * zero and scratch pages at 4 GiB, the M5 VDM stream at 0x10_0001_8000)
     * and above it (the USC window at 0x100_0000_0000). */
    {AGXW_PROFILE_J813,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J813_DRIVER_START,
     AGXW_J813_DRIVER_END,
     0,
     0,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    /* J516c (T6031, G15C, 26B123): 42/42 UAT with dual 32 MiB-aligned KMD
     * driver ranges:
     *   1. [0x10_0200_0000, 0x10_8000_0000) compact pass slots & PB_PAGE_LIST
     *   2. [0x70_0000_0000, 0x71_0000_0000) CLIENT_APERTURE (UMA/TPC/CT/PB)
     * Leaves Mesa's g17p_vdm_alias_heap ([0x10_0080_0000, 0x10_0200_0000) and
     * [0x10_8000_0000, 0x11_0000_0000)) and main/shader heaps uncontested. */
    {AGXW_PROFILE_J516C,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J516C_DRIVER_START,
     AGXW_J516C_DRIVER_END,
     AGXW_J516C_DRIVER2_START,
     AGXW_J516C_DRIVER2_END,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    /* T6000/G13S: the G13/G14 39-bit UAT and the G14 user/kernel split. */
    {AGXW_PROFILE_T6000_G13,
     {39, 0},
     AGXW_VM_USER_START,
     AGXW_VM_USER_END,
     AGXW_VM_KERNEL_START,
     AGXW_VM_ADDRESS_END,
     0,
     0,
     0,
     0,
     AGXW_VM_USER_START},
    /* J313 (T8103, M1 G13G, 26B131): 39-bit IAS / 40-bit OAS unified UAT.
     * Driver objects live in [0x7f_8000_0000, 0x7f_e000_0000) (1.5 GiB, 32 MiB
     * leaf aligned, inside Mesa's top-of-VA kernel reservation); private2 holds
     * the 16 KiB carveout at 0x20_0000_0000 so user ranges never collide with it. */
    {AGXW_PROFILE_J313,
     {39, 40},
     AGXW_VM_USER_START,
     AGXW_VM_USER_END,
     AGXW_J313_DRIVER_START,
     AGXW_J313_DRIVER_END,
     AGXW_VM_KERNEL_CARVEOUT_BASE,
     AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE,
     0,
     0,
     AGXW_VM_USER_START},
    /* [5] J514s (T6030, G15S, 26B123/26C60): 42/42 UAT with dual 32 MiB-aligned KMD
     * driver ranges matching J516c G15C layout (live-verified on J514s). */
    {AGXW_PROFILE_J514S,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J516C_DRIVER_START,
     AGXW_J516C_DRIVER_END,
     AGXW_J516C_DRIVER2_START,
     AGXW_J516C_DRIVER2_END,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    /* [6] J804 / J873 (T8152, Apple M6 G18G, 26A428 / 26B123): 42/42 UAT sharing
     * Mesa's HAL300 / M5 42-bit VA layout. All 0x70_xxxx_xxxx G18 kernel-lower
     * aliases live strictly in context 0 (ttb0), leaving user main/shader heaps
     * completely uncontested. */
    {AGXW_PROFILE_J804,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J813_DRIVER_START,
     AGXW_J813_DRIVER_END,
     0,
     0,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    /* Wave 1 — agxw_g14_v27_2 LAYOUT_G14G (T8112 39/40; T6000/T6001/T6002 39/42). */
    {AGXW_PROFILE_T8112,
     {39, 40},
     AGXW_VM_USER_START,
     AGXW_VM_USER_END,
     AGXW_J313_DRIVER_START,
     AGXW_J313_DRIVER_END,
     AGXW_VM_KERNEL_CARVEOUT_BASE,
     AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE,
     0,
     0,
     AGXW_VM_USER_START},
    {AGXW_PROFILE_T6000_V27,
     {39, 42},
     AGXW_VM_USER_START,
     AGXW_VM_USER_END,
     AGXW_J313_DRIVER_START,
     AGXW_J313_DRIVER_END,
     AGXW_VM_KERNEL_CARVEOUT_BASE,
     AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE,
     0,
     0,
     AGXW_VM_USER_START},
    {AGXW_PROFILE_T6001,
     {39, 42},
     AGXW_VM_USER_START,
     AGXW_VM_USER_END,
     AGXW_J313_DRIVER_START,
     AGXW_J313_DRIVER_END,
     AGXW_VM_KERNEL_CARVEOUT_BASE,
     AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE,
     0,
     0,
     AGXW_VM_USER_START},
    {AGXW_PROFILE_T6002,
     {39, 42},
     AGXW_VM_USER_START,
     AGXW_VM_USER_END,
     AGXW_J313_DRIVER_START,
     AGXW_J313_DRIVER_END,
     AGXW_VM_KERNEL_CARVEOUT_BASE,
     AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE,
     0,
     0,
     AGXW_VM_USER_START},
    /* Wave 2 — agxw_g15 31-obj single-ASC 26B123 (T8122, T8132; T6030 is [5] J514S). */
    {AGXW_PROFILE_T8122,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J516C_DRIVER_START,
     AGXW_J516C_DRIVER_END,
     AGXW_J516C_DRIVER2_START,
     AGXW_J516C_DRIVER2_END,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    {AGXW_PROFILE_T8132,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J516C_DRIVER_START,
     AGXW_J516C_DRIVER_END,
     AGXW_J516C_DRIVER2_START,
     AGXW_J516C_DRIVER2_END,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    /* Wave 3 — agxw_g14_v27_2 LAYOUT_G14X (T6020/T6021/T6022 39/42) + T8140 + J704. */
    {AGXW_PROFILE_T6020,
     {39, 42},
     AGXW_VM_USER_START,
     AGXW_VM_USER_END,
     AGXW_J313_DRIVER_START,
     AGXW_J313_DRIVER_END,
     AGXW_VM_KERNEL_CARVEOUT_BASE,
     AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE,
     0,
     0,
     AGXW_VM_USER_START},
    {AGXW_PROFILE_T6021,
     {39, 42},
     AGXW_VM_USER_START,
     AGXW_VM_USER_END,
     AGXW_J313_DRIVER_START,
     AGXW_J313_DRIVER_END,
     AGXW_VM_KERNEL_CARVEOUT_BASE,
     AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE,
     0,
     0,
     AGXW_VM_USER_START},
    {AGXW_PROFILE_T6022,
     {39, 42},
     AGXW_VM_USER_START,
     AGXW_VM_USER_END,
     AGXW_J313_DRIVER_START,
     AGXW_J313_DRIVER_END,
     AGXW_VM_KERNEL_CARVEOUT_BASE,
     AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE,
     0,
     0,
     AGXW_VM_USER_START},
    {AGXW_PROFILE_T8140,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J516C_DRIVER_START,
     AGXW_J516C_DRIVER_END,
     AGXW_J516C_DRIVER2_START,
     AGXW_J516C_DRIVER2_END,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    {AGXW_PROFILE_J704,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J813_DRIVER_START,
     AGXW_J813_DRIVER_END,
     0,
     0,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    /* Wave 4 — M5 Pro/Max/Ultra (T6050) + M4 Pro/Max (T6040/T6041). */
    {AGXW_PROFILE_T6050_S,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J813_DRIVER_START,
     AGXW_J813_DRIVER_END,
     0,
     0,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    {AGXW_PROFILE_T6050_C,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J813_DRIVER_START,
     AGXW_J813_DRIVER_END,
     0,
     0,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    {AGXW_PROFILE_T6050_D,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J813_DRIVER_START,
     AGXW_J813_DRIVER_END,
     0,
     0,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    {AGXW_PROFILE_T6040,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J516C_DRIVER_START,
     AGXW_J516C_DRIVER_END,
     AGXW_J516C_DRIVER2_START,
     AGXW_J516C_DRIVER2_END,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    {AGXW_PROFILE_T6041,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J516C_DRIVER_START,
     AGXW_J516C_DRIVER_END,
     AGXW_J516C_DRIVER2_START,
     AGXW_J516C_DRIVER2_END,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
    /* [23] J715 (T8132, G16G, 25G83) on the agx16 backend: 42/42 UAT
     * (GET_PARAMS vm 0x4000 .. 2^42 - 0x8000). The KMD ranges are the two Mesa
     * reserves in every VM of a native AGX3 chip (agx_va_runtime_hole.[ch]):
     * the compact render-state window [0x10_0200_0000, 0x10_8000_0000) and the
     * runtime graph [0x70_0000_0000, 0x71_0000_0000), which holds every driver
     * object of the agx16 core (CU 0x70_0100_0000, RU 0x70_1000_0000, pass
     * slots 0x70_2000_0000, CDM/out/data 0x70_4000_0000.., PB heap
     * 0x70_c000_0000). USC window at 2^40, as the G16G firmware requires. */
    {AGXW_PROFILE_J715,
     {42, 42},
     UINT64_C(0x4000),
     (UINT64_C(1) << 42) - UINT64_C(0x8000),
     AGXW_J715_DRIVER_START,
     AGXW_J715_DRIVER_END,
     AGXW_J715_DRIVER2_START,
     AGXW_J715_DRIVER2_END,
     UINT64_C(0x1100000000),
     UINT64_C(0x4000000000),
     UINT64_C(0x1000000000)},
};
_Static_assert(sizeof(profiles) / sizeof(profiles[0]) == AGXW_PROFILE_J715 + 1u,
               "profiles[] indices must match enum agxw_profile_id");

const struct agxw_hardware_profile *agxw_profile_lookup(uint32_t id)
{
    return id < sizeof(profiles) / sizeof(profiles[0]) ? &profiles[id] : NULL;
}

int agxw_profile_valid(const struct agxw_hardware_profile *profile)
{
    /* Only immutable source-defined profiles; never dereference a foreign
     * pointer to decide whether that pointer was valid. */
    for (size_t i = 0; i < sizeof(profiles) / sizeof(profiles[0]); i++)
    {
        if (profile == &profiles[i])
            return 1;
    }
    return 0;
}

int agxw_profile_is_42bit(const struct agxw_hardware_profile *profile)
{
    return agxw_profile_valid(profile) && profile->uat.l0_bit == 42u;
}

int agxw_profile_is_unified(const struct agxw_hardware_profile *profile)
{
    /* Every profile but the legacy G13/G14 adapter. J715 is one: its GET_PARAMS
     * (agxw_g17_params_build), driver reservations and VM descriptions take
     * these rules, as J813's and J516c's do. */
    return agxw_profile_valid(profile) &&
           profile->id != AGXW_PROFILE_G14 &&
           profile->id != AGXW_PROFILE_T6000_G13;
}

int agxw_profile_is_g14_v27_2(const struct agxw_hardware_profile *profile)
{
    if (!agxw_profile_valid(profile))
        return 0;
    switch (profile->id) {
    case AGXW_PROFILE_J313:
    case AGXW_PROFILE_T8112:
    case AGXW_PROFILE_T6000_V27:
    case AGXW_PROFILE_T6001:
    case AGXW_PROFILE_T6002:
    case AGXW_PROFILE_T6020:
    case AGXW_PROFILE_T6021:
    case AGXW_PROFILE_T6022:
        return 1;
    default:
        return 0;
    }
}

int agxw_profile_is_g15(const struct agxw_hardware_profile *profile)
{
    if (!agxw_profile_valid(profile))
        return 0;
    switch (profile->id) {
    case AGXW_PROFILE_J516C:
    case AGXW_PROFILE_J514S:
    case AGXW_PROFILE_T8122:
    case AGXW_PROFILE_T8132:
        return 1;
    default:
        return 0;
    }
}

int agxw_profile_is_g16x(const struct agxw_hardware_profile *profile)
{
    if (!agxw_profile_valid(profile))
        return 0;
    return profile->id == AGXW_PROFILE_T6040 || profile->id == AGXW_PROFILE_T6041;
}

int agxw_profile_is_agx3_dual(const struct agxw_hardware_profile *profile)
{
    if (!agxw_profile_valid(profile))
        return 0;
    switch (profile->id) {
    case AGXW_PROFILE_J813:
    case AGXW_PROFILE_J704:
    case AGXW_PROFILE_T8140:
    case AGXW_PROFILE_T6050_S:
    case AGXW_PROFILE_T6050_C:
    case AGXW_PROFILE_T6050_D:
        return 1;
    default:
        return 0;
    }
}

int agxw_profile_is_g18(const struct agxw_hardware_profile *profile)
{
    return agxw_profile_valid(profile) && profile->id == AGXW_PROFILE_J804;
}

int agxw_profile_is_single_asc(const struct agxw_hardware_profile *profile)
{
    return agxw_profile_is_g14_v27_2(profile) || agxw_profile_is_g15(profile) ||
           agxw_profile_is_g16x(profile);
}

int agxw_profile_needs_uat_clean(const struct agxw_hardware_profile *profile)
{
    /* G13/G14/G15/G16 and T6050 (M5 Pro/Max/Ultra) GPU UAT table walkers do not
     * snoop CPU caches (Linux asahi hw/t6050.rs clean_tables: true, mmu.rs
     * clean_poc: true). J813/J704/T8140/G18 snoop coherently.
     * J715 (T8132 on the agx16 backend) has one ASC but stays out of
     * agxw_profile_is_single_asc (which selects the g14_v27_2/g15/g16x KMD
     * paths, not its own). It cleans like upstream's T8132 profile: agx16's
     * own firmware memory runs fine on cached RAM with ordering only
     * (km/AppleAgxWddmJ715Gpu.c J715Order), but that does not prove the G16
     * table walker snoops the page tables VidMm writes; a clean only adds
     * cache maintenance. */
    if (!agxw_profile_valid(profile))
        return 0;
    return agxw_profile_is_single_asc(profile) ||
           profile->id == AGXW_PROFILE_J715 ||
           profile->id == AGXW_PROFILE_T6050_S ||
           profile->id == AGXW_PROFILE_T6050_C ||
           profile->id == AGXW_PROFILE_T6050_D;
}

int agxw_profile_skip_direct_flush(const struct agxw_hardware_profile *profile,
                                   uint32_t gpu_generation, int32_t policy)
{
    /* J715 (T8132 G16G on the agx16 backend): the registry cannot turn the clean off. Upstream's
     * T8132 profile (12, firmware 26B123) keeps upstream's rule below. */
    if (agxw_profile_valid(profile) && profile->id == AGXW_PROFILE_J715)
        return 0;
    if (policy < 0)
        return gpu_generation != AGXW_T6000_GPU_GENERATION;
    return policy != 0;
}

int agxw_profile_offscreen_v6(const struct agxw_hardware_profile *profile, int unified_start,
                              uint32_t policy)
{
    /* Only J715's render-only start (G17R, ROOT\AGXWJ715R): no display there, so nothing on the
     * adapter is a primary. Its unified start would own a display (and the primary-write
     * contract), so it does not take this; no other profile changes. The switch turns the offer
     * off on that start only (G5b's A/B). */
    return agxw_profile_valid(profile) && profile->id == AGXW_PROFILE_J715 && !unified_start &&
           policy != AGXW_OFFSCREEN_V6_OFF;
}

uint32_t agxw_profile_offscreen_v6_max_version(const struct agxw_hardware_profile *profile,
                                               int unified_start, uint32_t policy,
                                               uint32_t reported)
{
    return agxw_profile_offscreen_v6(profile, unified_start, policy)
               ? AGXW_SUBMIT_PRIVATE_VERSION_V6
               : reported;
}

uint32_t agxw_profile_chip_id(const struct agxw_hardware_profile *profile)
{
    if (!agxw_profile_valid(profile))
        return 0u;
    switch (profile->id) {
    case AGXW_PROFILE_J313: return 0x8103u;
    case AGXW_PROFILE_T8112: return 0x8112u;
    case AGXW_PROFILE_T6000_G13:
    case AGXW_PROFILE_T6000_V27: return 0x6000u;
    case AGXW_PROFILE_T6001: return 0x6001u;
    case AGXW_PROFILE_T6002: return 0x6002u;
    case AGXW_PROFILE_G14:
    case AGXW_PROFILE_T6020: return 0x6020u;
    case AGXW_PROFILE_T6021: return 0x6021u;
    case AGXW_PROFILE_T6022: return 0x6022u;
    case AGXW_PROFILE_T8122: return 0x8122u;
    case AGXW_PROFILE_J514S: return 0x6030u;
    case AGXW_PROFILE_J516C: return 0x6031u;
    case AGXW_PROFILE_T8132:
    case AGXW_PROFILE_J715: return 0x8132u;
    case AGXW_PROFILE_T6040: return 0x6040u;
    case AGXW_PROFILE_T6041: return 0x6041u;
    case AGXW_PROFILE_T8140: return 0x8140u;
    case AGXW_PROFILE_J813:
    case AGXW_PROFILE_J704: return 0x8142u;
    case AGXW_PROFILE_T6050_S:
    case AGXW_PROFILE_T6050_C:
    case AGXW_PROFILE_T6050_D: return 0x6050u;
    case AGXW_PROFILE_J804: return 0x8152u;
    default: return 0u;
    }
}

uint32_t agxw_profile_gpu_generation(const struct agxw_hardware_profile *profile)
{
    if (!agxw_profile_valid(profile))
        return 0u;
    switch (profile->id) {
    case AGXW_PROFILE_J313:
    case AGXW_PROFILE_T6000_G13:
    case AGXW_PROFILE_T6000_V27:
    case AGXW_PROFILE_T6001:
    case AGXW_PROFILE_T6002: return 13u;
    case AGXW_PROFILE_G14:
    case AGXW_PROFILE_T8112:
    case AGXW_PROFILE_T6020:
    case AGXW_PROFILE_T6021:
    case AGXW_PROFILE_T6022: return 14u;
    case AGXW_PROFILE_T8122:
    case AGXW_PROFILE_J514S:
    case AGXW_PROFILE_J516C: return 15u;
    case AGXW_PROFILE_T8132:
    case AGXW_PROFILE_J715:
    case AGXW_PROFILE_T6040:
    case AGXW_PROFILE_T6041: return 16u;
    case AGXW_PROFILE_T8140:
    case AGXW_PROFILE_J813:
    case AGXW_PROFILE_J704:
    case AGXW_PROFILE_T6050_S:
    case AGXW_PROFILE_T6050_C:
    case AGXW_PROFILE_T6050_D: return 17u;
    case AGXW_PROFILE_J804: return 18u;
    default: return 0u;
    }
}

uint32_t agxw_profile_chip_variant(const struct agxw_hardware_profile *profile)
{
    if (!agxw_profile_valid(profile))
        return 0u;
    switch (profile->id) {
    case AGXW_PROFILE_J313:
    case AGXW_PROFILE_T8112:
    case AGXW_PROFILE_T8122:
    case AGXW_PROFILE_T8132:
    case AGXW_PROFILE_J715:
    case AGXW_PROFILE_J813:
    case AGXW_PROFILE_J704:
    case AGXW_PROFILE_J804: return (uint32_t)'G';
    case AGXW_PROFILE_T6000_G13:
    case AGXW_PROFILE_T6000_V27:
    case AGXW_PROFILE_G14:
    case AGXW_PROFILE_T6020:
    case AGXW_PROFILE_J514S:
    case AGXW_PROFILE_T6040:
    case AGXW_PROFILE_T6050_S: return (uint32_t)'S';
    case AGXW_PROFILE_T6001:
    case AGXW_PROFILE_T6021:
    case AGXW_PROFILE_J516C:
    case AGXW_PROFILE_T6041:
    case AGXW_PROFILE_T6050_C: return (uint32_t)'C';
    case AGXW_PROFILE_T6002:
    case AGXW_PROFILE_T6022:
    case AGXW_PROFILE_T6050_D: return (uint32_t)'D';
    case AGXW_PROFILE_T8140: return (uint32_t)'P';
    default: return 0u;
    }
}

uint32_t agxw_profile_t6050_variant_byte(const struct agxw_hardware_profile *profile)
{
    if (!agxw_profile_valid(profile))
        return 0u;
    switch (profile->id) {
    case AGXW_PROFILE_T6050_S: return 3u;
    case AGXW_PROFILE_T6050_C: return 4u;
    case AGXW_PROFILE_T6050_D: return 6u;
    default: return 0u;
    }
}

const char *agxw_profile_name(const struct agxw_hardware_profile *profile)
{
    if (!agxw_profile_valid(profile))
        return "Apple Silicon AGX GPU";
    switch (profile->id) {
    case AGXW_PROFILE_J313: return "Apple M1 G13G";
    case AGXW_PROFILE_T8112: return "Apple M2 G14G";
    case AGXW_PROFILE_T6000_G13:
    case AGXW_PROFILE_T6000_V27: return "Apple M1 Pro G13S";
    case AGXW_PROFILE_T6001: return "Apple M1 Max G13C";
    case AGXW_PROFILE_T6002: return "Apple M1 Ultra G13D";
    case AGXW_PROFILE_G14:
    case AGXW_PROFILE_T6020: return "Apple M2 Pro G14S";
    case AGXW_PROFILE_T6021: return "Apple M2 Max G14C";
    case AGXW_PROFILE_T6022: return "Apple M2 Ultra G14D";
    case AGXW_PROFILE_T8122: return "Apple M3 G15G";
    case AGXW_PROFILE_J514S: return "Apple M3 Pro G15S";
    case AGXW_PROFILE_J516C: return "Apple M3 Max G15C";
    case AGXW_PROFILE_T8132:
    case AGXW_PROFILE_J715: return "Apple M4 G16G";
    case AGXW_PROFILE_T6040: return "Apple M4 Pro G16S";
    case AGXW_PROFILE_T6041: return "Apple M4 Max G16C";
    case AGXW_PROFILE_T8140: return "Apple A18 Pro G17P";
    case AGXW_PROFILE_J813:
    case AGXW_PROFILE_J704: return "Apple M5 G17G";
    case AGXW_PROFILE_T6050_S: return "Apple M5 Pro G17S";
    case AGXW_PROFILE_T6050_C: return "Apple M5 Max G17C";
    case AGXW_PROFILE_T6050_D: return "Apple M5 Ultra G17D";
    case AGXW_PROFILE_J804: return "Apple M6 G18G";
    default: return "Apple Silicon AGX GPU";
    }
}

int agxw_profile_in_driver_range(const struct agxw_hardware_profile *profile,
                                 uint64_t address, uint64_t size)
{
    if (!agxw_profile_valid(profile) || size == 0u || size > UINT64_MAX - address)
        return 0;
    if (address >= profile->private_start && address <= profile->private_end &&
        size <= profile->private_end - address)
        return 1;
    if (profile->private2_end > profile->private2_start &&
        address >= profile->private2_start && address <= profile->private2_end &&
        size <= profile->private2_end - address)
        return 1;
    return 0;
}

int agxw_profile_user_range(const struct agxw_hardware_profile *profile,
                            uint64_t address, uint64_t size)
{
    uint64_t end;
    if (!agxw_profile_valid(profile) || size == 0 || size > UINT64_MAX - address)
        return 0;
    end = address + size;
    if (address < profile->user_start || end > profile->user_end)
        return 0;
    if (profile->id == AGXW_PROFILE_G14 ||
        profile->id == AGXW_PROFILE_T6000_G13)
    {
        /* Preserve the established 39-bit command admission exactly. */
        return !(address <
                     AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE &&
                 AGXW_VM_KERNEL_CARVEOUT_BASE < end);
    }
    if (address < profile->private_end && profile->private_start < end)
        return 0;
    if (profile->private2_end > profile->private2_start &&
        address < profile->private2_end && profile->private2_start < end)
        return 0;
    return 1;
}

uint32_t agxw_profile_root_index_bits(const struct agxw_hardware_profile *profile)
{
    /* 16 KiB pages, two 11-bit table levels below the root. */
    if (!agxw_profile_valid(profile) || profile->uat.l0_bit <= 36u ||
        profile->uat.l0_bit - 36u > AGXW_PT_INDEX_BITS)
        return 0;
    return (uint32_t)profile->uat.l0_bit - 36u;
}

int agxw_profile_context_private_validate(const struct agxw_hardware_profile *profile,
                                          const struct agxw_context_private *ctx,
                                          uint32_t blob_size)
{
    /* agxw_context_private_validate with the profile's VA limits in place of
     * the 39-bit G14 user window: the whole 32-bit USC window must be user
     * address space of this profile (J813: 0x100_0000_0000 + 4 GiB). On J813
     * it is QueueUscWindow::validate (base 4 GiB aligned, from DRIVER_BASE to
     * USER_END), and never the driver range. */
    const uint64_t usc_window = UINT64_C(1) << 32;
    if (!agxw_profile_valid(profile) || ctx == NULL ||
        blob_size < sizeof(struct agxw_context_private) ||
        ctx->version != AGXW_CONTEXT_PRIVATE_VERSION ||
        ctx->struct_size < sizeof(struct agxw_context_private) ||
        ctx->struct_size > blob_size || ctx->priority > (uint32_t)AGXW_PRIORITY_REALTIME ||
        (ctx->flags & ~AGXW_CONTEXT_PRIVATE_FLAGS_KNOWN) != 0u ||
        (ctx->usc_exec_base & AGXW_PAGE_MASK) != 0u ||
        ctx->usc_exec_base < profile->driver_base ||
        (agxw_profile_is_42bit(profile) && (ctx->usc_exec_base & (usc_window - 1u)) != 0u))
        return -1;
    /* J715 (G16G): the job backend (agxw_g16_job.c) runs every job with the USC
     * window at 2^40, Mesa's G16G shader base, so a queue may name only that. */
    if (profile->id == AGXW_PROFILE_J715 && ctx->usc_exec_base != (UINT64_C(1) << 40))
        return -1;
    return agxw_profile_user_range(profile, ctx->usc_exec_base, usc_window) ? 0 : -1;
}

static int agxw_profile_ranges_valid(const struct agxw_hardware_profile *profile,
                                     const struct agxw_submit_read_range *ranges,
                                     uint32_t count)
{
    uint64_t previous_end = 0;
    for (uint32_t i = 0; i < count; i++)
    {
        if (ranges[i].length == 0u || ranges[i].gpu_va > UINT64_MAX - ranges[i].length ||
            !agxw_profile_user_range(profile, ranges[i].gpu_va, ranges[i].length) ||
            (i != 0u && ranges[i].gpu_va < previous_end))
            return 0;
        previous_end = ranges[i].gpu_va + ranges[i].length;
    }
    return 1;
}

int agxw_profile_submit_private_validate(const struct agxw_hardware_profile *profile,
                                         const struct agxw_submit_private *submit,
                                         uint32_t blob_size)
{
    const struct agxw_submit_read_range *read, *clean;
    uint32_t reads = 0, cleans = 0;
    uint64_t bytes;

    if (agxw_profile_valid(profile) && submit != NULL &&
        blob_size >= sizeof(*submit) &&
        submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V6) {
        if (!agxw_profile_is_unified(profile) && profile->id != AGXW_PROFILE_T6000_G13) return -1;
        const struct agxw_va_layout layout = {
            profile->user_start, profile->user_end,
            profile->private_start, profile->private_end,
            profile->private2_start, profile->private2_end
        };
        /* J715's render-only start (agxw_profile_offscreen_v6) takes the write vector as Mesa
         * sends it: every write the CPU or another device may observe (render attachments that
         * are CPU-mappable or shared, transfer destinations not proven private, the
         * conservative CPU-visible set of a compute outside a transfer scope, deferred-clear
         * fills; agxw_agreement.h, section 2), not a list of primaries. G5 refused every v6
         * record with a write range here, so every job whose result the CPU reads was refused
         * (session 190). That start can hold no primary (the AGX3 allocation plans refuse
         * PRIMARY, DIRECT_SCANOUT, SCANOUT_DONOR and ADOPT_EXISTING without the contract), and
         * without the contract nothing after this check reads the vector
         * (AgxwPrimaryWritesAcquireLocked returns first; a shadow copy-in reads the read vector
         * only): it is checked for shape here, as on every v6 profile, and then unused, as a v3
         * or v5 record carries none. */
        return agxw_submit_private_validate_layout(submit, blob_size, &layout);
    }

    if (!agxw_profile_valid(profile) || submit == NULL ||
        blob_size < sizeof(struct agxw_submit_private) || submit->struct_size > blob_size ||
        submit->in_sync_count != 0u || submit->out_sync_count != 0u ||
        submit->result_allocation != 0u || (submit->flags & ~AGXW_SUBMIT_V5_FLAGS_ALL) != 0u)
        return -1;
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V1)
        return submit->struct_size == sizeof(*submit) && submit->flags == 0u ? 0 : -1;
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V3)
    {
        /* The D3DKMT winsys's record: base + read ranges, no clean set. The
         * generic v3 rules (agxw_submit_private_validate), with this
         * profile's user window in place of the 39-bit G14 one. */
        const struct agxw_submit_private_v3 *v3 = (const struct agxw_submit_private_v3 *)submit;
        if (submit->struct_size != sizeof(*v3) || v3->reserved != 0u ||
            (submit->flags & ~AGXW_SUBMIT_FLAGS_ALL) != 0u ||
            (submit->flags & AGXW_SUBMIT_READ_SET_COMPLETE) == 0u ||
            (submit->flags & AGXW_SUBMIT_CLEAN_SET_COMPLETE) != 0u)
            return -1;
        reads = v3->read_range_count;
    }
    else if (submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V5 ||
             submit->struct_size != sizeof(struct agxw_submit_private_v5))
        return -1;
    else
    {
        reads = ((const struct agxw_submit_private_v5 *)submit)->read_range_count;
        cleans = ((const struct agxw_submit_private_v5 *)submit)->clean_range_count;
    }
    if (reads > AGXW_MAX_READ_RANGES_PER_SUBMIT || cleans > AGXW_MAX_READ_RANGES_PER_SUBMIT)
        return -1;
    bytes = (uint64_t)submit->struct_size +
            ((uint64_t)reads + cleans) * sizeof(struct agxw_submit_read_range);
    if (bytes > blob_size)
        return -1;
    read = agxw_submit_private_read_ranges(submit);
    clean = agxw_submit_private_clean_ranges(submit);
    if ((reads != 0u && read == NULL) || (cleans != 0u && clean == NULL) ||
        !agxw_profile_ranges_valid(profile, read, reads) ||
        !agxw_profile_ranges_valid(profile, clean, cleans))
        return -1;
    /* Every clean byte must also be in the read set (as the G14 validator). */
    for (uint32_t i = 0, r = 0; i < cleans; i++)
    {
        while (r < reads && read[r].gpu_va + read[r].length <= clean[i].gpu_va)
            r++;
        if (r == reads || clean[i].gpu_va < read[r].gpu_va ||
            clean[i].gpu_va + clean[i].length > read[r].gpu_va + read[r].length)
            return -1;
    }
    return 0;
}

static int agxw_profile_align_reservation(uint64_t range_start, uint64_t range_end,
                                          uint64_t leaf_coverage, uint64_t *base,
                                          uint64_t *size)
{
    uint64_t first, end;

    if (base != NULL)
        *base = 0;
    if (size != NULL)
        *size = 0;
    if (base == NULL || size == NULL || leaf_coverage == 0u ||
        (leaf_coverage & (leaf_coverage - 1u)) != 0u ||
        range_end <= range_start ||
        range_start > UINT64_MAX - (leaf_coverage - 1u))
        return -1;
    first = (range_start + leaf_coverage - 1u) & ~(leaf_coverage - 1u);
    end = range_end & ~(leaf_coverage - 1u);
    if (first >= end)
        return -1;
    *base = first;
    *size = end - first;
    return 0;
}

int agxw_profile_driver_reservation(const struct agxw_hardware_profile *profile,
                                    uint64_t leaf_coverage, uint64_t *base,
                                    uint64_t *size)
{
    if (!agxw_profile_is_unified(profile))
    {
        if (base != NULL) *base = 0;
        if (size != NULL) *size = 0;
        return -1;
    }
    return agxw_profile_align_reservation(profile->private_start, profile->private_end,
                                          leaf_coverage, base, size);
}

int agxw_profile_driver_reservation_secondary(
    const struct agxw_hardware_profile *profile, uint64_t leaf_coverage,
    uint64_t *base, uint64_t *size)
{
    if (!agxw_profile_is_42bit(profile) || profile->private2_end <= profile->private2_start)
    {
        if (base != NULL) *base = 0;
        if (size != NULL) *size = 0;
        return -1;
    }
    return agxw_profile_align_reservation(profile->private2_start, profile->private2_end,
                                          leaf_coverage, base, size);
}

uint64_t agxw_profile_context_private_detail(const struct agxw_context_private *ctx,
                                             uint32_t blob_size)
{
    if (ctx == NULL ||
        blob_size < offsetof(struct agxw_context_private, usc_exec_base) + sizeof(uint64_t))
        return ((uint64_t)AGXW_PROFILE_DETAIL_SHORT_BLOB << 56) | blob_size;
    return ((uint64_t)AGXW_PROFILE_DETAIL_USC_BASE << 56) |
           (ctx->usc_exec_base & UINT64_C(0x00ffffffffffffff));
}
