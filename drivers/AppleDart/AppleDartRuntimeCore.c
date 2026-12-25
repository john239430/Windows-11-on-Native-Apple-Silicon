/* SPDX-License-Identifier: MIT */
#include "AppleDartRuntimeCore.h"

#include <string.h>

_Static_assert(NTASI_DART_MSI_PAGE_BASE + UINT64_C(0x3000) ==
                   NTASI_DART_MSI_DOORBELL_IOVA,
               "MSI doorbell must be inside its 16-KiB DART page");
_Static_assert(NTASI_DART_MSI_WINDOW_BASE +
                       (uint64_t)NTASI_DART_MSI_L2_INDEX *
                           NTASI_DART_PAGE_SIZE ==
                   NTASI_DART_MSI_PAGE_BASE,
               "MSI page must be the final entry in its L2 window");
_Static_assert((NTASI_DART_MSI_WINDOW_BASE >> 25) ==
                   NTASI_DART_MSI_L1_INDEX,
               "MSI L1 index must match the 32-MiB window base");

static int used_get(const uint8_t *used, size_t index)
{
    return (int)(((unsigned)used[index / 8u] >> (index % 8u)) & 1u);
}

static void used_set(uint8_t *used, size_t index, int value)
{
    uint8_t mask = (uint8_t)(1u << (index % 8u));

    if (value)
        used[index / 8u] |= mask;
    else
        used[index / 8u] &= (uint8_t)~mask;
}

static int dart_tables_overlap(const uint64_t *a, const uint64_t *b)
{
    uintptr_t x = (uintptr_t)a;
    uintptr_t y = (uintptr_t)b;

    return (x > y ? x - y : y - x) < NTASI_DART_PAGE_SIZE;
}

int ntasi_dart_runtime_init(struct ntasi_dart_runtime *runtime,
                            uint64_t *l1, uint64_t *l2,
                            uint64_t l1_physical, uint64_t l2_physical,
                            uint64_t iova_base,
                            uint8_t *used)
{
    uint64_t encoded;
    size_t l1_index;
    int status;

    if (runtime == NULL || l1 == NULL || l2 == NULL || used == NULL)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    if (dart_tables_overlap(l1, l2) || l1_physical == l2_physical)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    /* Hardware DART tables require 16-KiB physical alignment, whereas Windows
     * ARM64 uses 4-KiB OS pages so a physically 16-KiB-aligned offset inside a
     * contiguous allocation can have a 4-KiB-aligned virtual address. */
    if ((((uintptr_t)l1 | (uintptr_t)l2) & (sizeof(uint64_t) - 1u)) != 0)
        return NTASI_DART_RUNTIME_ERR_ALIGN;
    if (((l1_physical | l2_physical | iova_base) &
         (NTASI_DART_PAGE_SIZE - 1u)) != 0)
        return NTASI_DART_RUNTIME_ERR_ALIGN;
    if ((iova_base % NTASI_DART_L2_WINDOW_SIZE) != 0 ||
        iova_base >= (1ull << 36))
        return NTASI_DART_RUNTIME_ERR_RANGE;
    l1_index = (size_t)(iova_base >> 25);
    if (l1_index >= NTASI_DART_TABLE_ENTRIES)
        return NTASI_DART_RUNTIME_ERR_RANGE;
    status = ntasi_dart_pte_encode(&ntasi_dart_params_t8110,
                                   l2_physical, 0, &encoded);
    if (status != NTASI_DART_OK)
        return status == NTASI_DART_ERR_ALIGN ?
            NTASI_DART_RUNTIME_ERR_ALIGN : NTASI_DART_RUNTIME_ERR_RANGE;

    memset(l1, 0, NTASI_DART_PAGE_SIZE);
    memset(l2, 0, NTASI_DART_PAGE_SIZE);
    memset(used, 0, NTASI_DART_USED_BYTES);
    l1[l1_index] = (encoded & ntasi_dart_params_t8110.offset_mask) |
                   NTASI_DART_PTE_VALID;
    runtime->l1 = l1;
    runtime->l2 = l2;
    runtime->used = used;
    runtime->iova_base = iova_base;
    runtime->l1_physical = l1_physical;
    runtime->l2_physical = l2_physical;
    runtime->msi_l2 = NULL;
    runtime->msi_l2_physical = 0;
    runtime->msi_installed = 0;
    return NTASI_DART_RUNTIME_OK;
}

int ntasi_dart_runtime_map(struct ntasi_dart_runtime *runtime,
                           uint64_t physical, uint64_t length,
                           uint64_t *iova)
{
    size_t pages;
    size_t first;
    size_t index;
    size_t run = 0;

    if (runtime == NULL || runtime->l2 == NULL || runtime->used == NULL ||
        iova == NULL || length == 0)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    if (((physical | length) & (NTASI_DART_PAGE_SIZE - 1u)) != 0)
        return NTASI_DART_RUNTIME_ERR_ALIGN;
    pages = (size_t)(length / NTASI_DART_PAGE_SIZE);
    if (pages > NTASI_DART_TABLE_ENTRIES)
        return NTASI_DART_RUNTIME_ERR_CAPACITY;

    first = 0;
    for (index = 0; index < NTASI_DART_TABLE_ENTRIES; index++) {
        if (!used_get(runtime->used, index)) {
            if (run == 0)
                first = index;
            run++;
            if (run == pages)
                break;
        } else {
            run = 0;
        }
    }
    if (run != pages)
        return NTASI_DART_RUNTIME_ERR_CAPACITY;

    for (index = 0; index < pages; index++) {
        uint64_t pte;
        int status = ntasi_dart_pte_encode(
            &ntasi_dart_params_t8110,
            physical + (uint64_t)index * NTASI_DART_PAGE_SIZE, 0, &pte);
        if (status != NTASI_DART_OK) {
            while (index != 0) {
                index--;
                runtime->l2[first + index] = 0;
                used_set(runtime->used, first + index, 0);
            }
            return NTASI_DART_RUNTIME_ERR_RANGE;
        }
        runtime->l2[first + index] = pte;
        used_set(runtime->used, first + index, 1);
    }
    *iova = runtime->iova_base + (uint64_t)first * NTASI_DART_PAGE_SIZE;
    return NTASI_DART_RUNTIME_OK;
}

int ntasi_dart_runtime_unmap(struct ntasi_dart_runtime *runtime,
                             uint64_t iova, uint64_t length)
{
    uint64_t offset;
    size_t first;
    size_t pages;
    size_t index;

    if (runtime == NULL || runtime->l2 == NULL || runtime->used == NULL ||
        length == 0)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    if (((iova | length) & (NTASI_DART_PAGE_SIZE - 1u)) != 0)
        return NTASI_DART_RUNTIME_ERR_ALIGN;
    if (iova < runtime->iova_base)
        return NTASI_DART_RUNTIME_ERR_RANGE;
    offset = iova - runtime->iova_base;
    pages = (size_t)(length / NTASI_DART_PAGE_SIZE);
    first = (size_t)(offset / NTASI_DART_PAGE_SIZE);
    if (offset >= NTASI_DART_L2_WINDOW_SIZE ||
        pages > NTASI_DART_TABLE_ENTRIES - first)
        return NTASI_DART_RUNTIME_ERR_RANGE;
    for (index = 0; index < pages; index++) {
        if (!used_get(runtime->used, first + index))
            return NTASI_DART_RUNTIME_ERR_STATE;
    }
    for (index = 0; index < pages; index++) {
        runtime->l2[first + index] = 0;
        used_set(runtime->used, first + index, 0);
    }
    return NTASI_DART_RUNTIME_OK;
}

int ntasi_dart_runtime_install_msi_doorbell(
    struct ntasi_dart_runtime *runtime,
    uint64_t *msi_l2,
    uint64_t msi_l2_physical)
{
    uint64_t l1_entry;
    uint64_t leaf_entry;
    int status;

    if (runtime == NULL || runtime->l1 == NULL || runtime->l2 == NULL ||
        msi_l2 == NULL)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    if (runtime->msi_installed != 0 || runtime->msi_l2 != NULL ||
        runtime->l1[NTASI_DART_MSI_L1_INDEX] != 0)
        return NTASI_DART_RUNTIME_ERR_STATE;
    if (dart_tables_overlap(msi_l2, runtime->l1) ||
        dart_tables_overlap(msi_l2, runtime->l2))
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    if (((uintptr_t)msi_l2 & (sizeof(uint64_t) - 1u)) != 0 ||
        (msi_l2_physical & (NTASI_DART_PAGE_SIZE - 1u)) != 0)
        return NTASI_DART_RUNTIME_ERR_ALIGN;
    if (msi_l2_physical == runtime->l1_physical ||
        msi_l2_physical == runtime->l2_physical)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;

    status = ntasi_dart_pte_encode(&ntasi_dart_params_t8110,
                                   msi_l2_physical, 0, &l1_entry);
    if (status != NTASI_DART_OK)
        return status == NTASI_DART_ERR_ALIGN ?
            NTASI_DART_RUNTIME_ERR_ALIGN : NTASI_DART_RUNTIME_ERR_RANGE;
    status = ntasi_dart_pte_encode(&ntasi_dart_params_t8110,
                                   NTASI_DART_MSI_PAGE_BASE, 0, &leaf_entry);
    if (status != NTASI_DART_OK)
        return NTASI_DART_RUNTIME_ERR_RANGE;

    memset(msi_l2, 0, NTASI_DART_PAGE_SIZE);
    msi_l2[NTASI_DART_MSI_L2_INDEX] = leaf_entry;
    runtime->l1[NTASI_DART_MSI_L1_INDEX] =
        (l1_entry & ntasi_dart_params_t8110.offset_mask) |
        NTASI_DART_PTE_VALID;
    runtime->msi_l2 = msi_l2;
    runtime->msi_l2_physical = msi_l2_physical;
    runtime->msi_installed = 1;
    return NTASI_DART_RUNTIME_OK;
}

int ntasi_dart_runtime_validate_inherited_deny_all(
    const uint64_t *carveout,
    size_t carveout_length,
    uint64_t carveout_physical)
{
    const size_t entries_per_page =
        (size_t)(NTASI_DART_PAGE_SIZE / sizeof(uint64_t));
    const size_t total_entries = entries_per_page * 3u;
    const size_t msi_l2_start = entries_per_page;
    uint64_t expected_l1 = 0;
    uint64_t expected_leaf = 0;
    size_t index;
    int status;

    if (carveout == NULL ||
        carveout_length != (size_t)NTASI_DART_PAGE_SIZE * 3u)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    if ((carveout_physical & (NTASI_DART_PAGE_SIZE - 1u)) != 0u)
        return NTASI_DART_RUNTIME_ERR_ALIGN;

    status = ntasi_dart_pte_encode(
        &ntasi_dart_params_t8110,
        carveout_physical + NTASI_DART_PAGE_SIZE,
        0,
        &expected_l1);
    if (status != NTASI_DART_OK)
        return NTASI_DART_RUNTIME_ERR_RANGE;
    status = ntasi_dart_pte_encode(
        &ntasi_dart_params_t8110,
        NTASI_DART_MSI_PAGE_BASE,
        0,
        &expected_leaf);
    if (status != NTASI_DART_OK)
        return NTASI_DART_RUNTIME_ERR_RANGE;

    for (index = 0u; index < total_entries; index++) {
        uint64_t expected = 0;

        if (index == NTASI_DART_MSI_L1_INDEX)
            expected = expected_l1;
        else if (index == msi_l2_start + NTASI_DART_MSI_L2_INDEX)
            expected = expected_leaf;
        if (carveout[index] != expected)
            return NTASI_DART_RUNTIME_ERR_LAYOUT;
    }

    return NTASI_DART_RUNTIME_OK;
}
