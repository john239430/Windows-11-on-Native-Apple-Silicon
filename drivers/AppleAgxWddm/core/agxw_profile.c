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
    /* J715 (T8132, G16G, 25G83): 42/42 UAT (GET_PARAMS vm 0x4000 .. 2^42 -
     * 0x8000). The KMD ranges are the two Mesa reserves in every VM of a
     * native AGX3 chip (agx_va_runtime_hole.[ch]): the compact render-state
     * window [0x10_0200_0000, 0x10_8000_0000) and the runtime graph
     * [0x70_0000_0000, 0x71_0000_0000), which holds every driver object of
     * the agx16 core (CU 0x70_0100_0000, RU 0x70_1000_0000, pass slots
     * 0x70_2000_0000, CDM/out/data 0x70_4000_0000.., PB heap 0x70_c000_0000).
     * USC window at 2^40, as the G16G firmware requires. */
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

const struct agxw_hardware_profile *agxw_profile_lookup(uint32_t id)
{
    return id < sizeof(profiles) / sizeof(profiles[0]) ? &profiles[id] : NULL;
}

int agxw_profile_valid(const struct agxw_hardware_profile *profile)
{
    /* Only immutable source-defined profiles; never dereference a foreign
     * pointer to decide whether that pointer was valid. */
    return profile == &profiles[0] || profile == &profiles[1] || profile == &profiles[2] ||
           profile == &profiles[3];
}

int agxw_profile_is_42bit(const struct agxw_hardware_profile *profile)
{
    return agxw_profile_valid(profile) &&
           (profile->id == AGXW_PROFILE_J813 || profile->id == AGXW_PROFILE_J516C ||
            profile->id == AGXW_PROFILE_J715);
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
    if (profile->id == AGXW_PROFILE_G14)
    {
        /* Preserve the established G14 command admission exactly. */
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
        if (!agxw_profile_is_42bit(profile)) return -1;
        const struct agxw_va_layout layout = {
            profile->user_start, profile->user_end,
            profile->private_start, profile->private_end,
            profile->private2_start, profile->private2_end
        };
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
    if (!agxw_profile_is_42bit(profile))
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
