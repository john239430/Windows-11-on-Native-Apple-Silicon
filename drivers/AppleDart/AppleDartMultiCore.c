/* SPDX-License-Identifier: MIT */
#include "AppleDartMultiCore.h"

#include <string.h>

/* Largest DVA the T8110 two-level walk can address: 2048 L1 entries * 32 MiB. */
#define NTASI_DART_MULTI_DVA_LIMIT \
    ((uint64_t)NTASI_DART_TABLE_ENTRIES * NTASI_DART_L2_WINDOW_SIZE)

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

static struct ntasi_dart_multi_window *
find_window(struct ntasi_dart_multi *multi, uint32_t l1_index)
{
    uint32_t i;

    for (i = 0; i < multi->window_count; i++) {
        if (multi->windows[i].present &&
            multi->windows[i].l1_index == l1_index)
            return &multi->windows[i];
    }
    return NULL;
}

int ntasi_dart_multi_init(struct ntasi_dart_multi *multi,
                          uint64_t *l1, uint64_t l1_physical)
{
    if (multi == NULL || l1 == NULL)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    if ((((uintptr_t)l1 | l1_physical) & (NTASI_DART_PAGE_SIZE - 1u)) != 0)
        return NTASI_DART_RUNTIME_ERR_ALIGN;

    memset(multi, 0, sizeof(*multi));
    memset(l1, 0, NTASI_DART_PAGE_SIZE);
    multi->l1 = l1;
    multi->l1_physical = l1_physical;
    multi->window_count = 0;
    return NTASI_DART_RUNTIME_OK;
}

int ntasi_dart_multi_add_window(struct ntasi_dart_multi *multi,
                                uint32_t l1_index,
                                uint64_t *l2, uint64_t l2_physical)
{
    struct ntasi_dart_multi_window *slot;
    uint64_t encoded;
    uint32_t i;
    int status;

    if (multi == NULL || multi->l1 == NULL || l2 == NULL)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    if (l1_index >= NTASI_DART_TABLE_ENTRIES)
        return NTASI_DART_RUNTIME_ERR_RANGE;
    if (multi->window_count >= NTASI_DART_MULTI_MAX_WINDOWS)
        return NTASI_DART_RUNTIME_ERR_CAPACITY;
    if ((((uintptr_t)l2 | l2_physical) & (NTASI_DART_PAGE_SIZE - 1u)) != 0)
        return NTASI_DART_RUNTIME_ERR_ALIGN;
    if (l2 == multi->l1 || l2_physical == multi->l1_physical)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    /* The L1 slot must be untouched, and no window may alias this table. */
    if (multi->l1[l1_index] != 0 || find_window(multi, l1_index) != NULL)
        return NTASI_DART_RUNTIME_ERR_STATE;
    for (i = 0; i < multi->window_count; i++) {
        if (!multi->windows[i].present)
            continue;
        if (multi->windows[i].l2 == l2 ||
            multi->windows[i].l2_physical == l2_physical)
            return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    }

    status = ntasi_dart_pte_encode(&ntasi_dart_params_t8110, l2_physical, 0,
                                   &encoded);
    if (status != NTASI_DART_OK)
        return status == NTASI_DART_ERR_ALIGN ?
            NTASI_DART_RUNTIME_ERR_ALIGN : NTASI_DART_RUNTIME_ERR_RANGE;

    slot = &multi->windows[multi->window_count];
    memset(slot, 0, sizeof(*slot));
    memset(l2, 0, NTASI_DART_PAGE_SIZE);
    slot->l2 = l2;
    slot->l2_physical = l2_physical;
    slot->l1_index = l1_index;
    slot->present = 1u;
    multi->l1[l1_index] =
        (encoded & ntasi_dart_params_t8110.offset_mask) | NTASI_DART_PTE_VALID;
    multi->window_count++;
    return NTASI_DART_RUNTIME_OK;
}

int ntasi_dart_multi_map_fixed(struct ntasi_dart_multi *multi,
                               uint64_t dva, uint64_t physical,
                               uint64_t length)
{
    uint64_t pages, i;

    if (multi == NULL || multi->l1 == NULL || length == 0)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    if (((dva | physical | length) & (NTASI_DART_PAGE_SIZE - 1u)) != 0)
        return NTASI_DART_RUNTIME_ERR_ALIGN;
    /* Reject spans that wrap or leave the addressable DVA window. */
    if (dva >= NTASI_DART_MULTI_DVA_LIMIT ||
        length > NTASI_DART_MULTI_DVA_LIMIT - dva)
        return NTASI_DART_RUNTIME_ERR_RANGE;

    pages = length / NTASI_DART_PAGE_SIZE;

    /* Pass 1: prove every page is mappable (window present, leaf free, PTE
     * encodes) so a mid-span failure never leaves a partial mapping. */
    for (i = 0; i < pages; i++) {
        uint64_t cur = dva + i * NTASI_DART_PAGE_SIZE;
        uint32_t l1_index = (uint32_t)(cur >> 25);
        size_t l2_index = (size_t)((cur >> 14) & 0x7ffu);
        struct ntasi_dart_multi_window *win = find_window(multi, l1_index);
        uint64_t pte;

        if (win == NULL)
            return NTASI_DART_RUNTIME_ERR_RANGE;
        if (used_get(win->used, l2_index))
            return NTASI_DART_RUNTIME_ERR_STATE;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110,
                                  physical + i * NTASI_DART_PAGE_SIZE, 0,
                                  &pte) != NTASI_DART_OK)
            return NTASI_DART_RUNTIME_ERR_RANGE;
    }

    /* Pass 2: commit. */
    for (i = 0; i < pages; i++) {
        uint64_t cur = dva + i * NTASI_DART_PAGE_SIZE;
        uint32_t l1_index = (uint32_t)(cur >> 25);
        size_t l2_index = (size_t)((cur >> 14) & 0x7ffu);
        struct ntasi_dart_multi_window *win = find_window(multi, l1_index);
        uint64_t pte;

        (void)ntasi_dart_pte_encode(&ntasi_dart_params_t8110,
                                    physical + i * NTASI_DART_PAGE_SIZE, 0,
                                    &pte);
        win->l2[l2_index] = pte;
        used_set(win->used, l2_index, 1);
    }
    return NTASI_DART_RUNTIME_OK;
}

int ntasi_dart_multi_map_dynamic(struct ntasi_dart_multi *multi,
                                 uint32_t l1_index,
                                 uint64_t physical, uint64_t length,
                                 uint64_t *dva_out)
{
    struct ntasi_dart_multi_window *win;
    size_t pages, first = 0, run = 0, index;

    if (multi == NULL || dva_out == NULL || length == 0)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    if (((physical | length) & (NTASI_DART_PAGE_SIZE - 1u)) != 0)
        return NTASI_DART_RUNTIME_ERR_ALIGN;
    win = find_window(multi, l1_index);
    if (win == NULL)
        return NTASI_DART_RUNTIME_ERR_RANGE;
    pages = (size_t)(length / NTASI_DART_PAGE_SIZE);
    if (pages > NTASI_DART_TABLE_ENTRIES)
        return NTASI_DART_RUNTIME_ERR_CAPACITY;

    for (index = 0; index < NTASI_DART_TABLE_ENTRIES; index++) {
        if (!used_get(win->used, index)) {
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
                win->l2[first + index] = 0;
                used_set(win->used, first + index, 0);
            }
            return NTASI_DART_RUNTIME_ERR_RANGE;
        }
        win->l2[first + index] = pte;
        used_set(win->used, first + index, 1);
    }
    *dva_out = ((uint64_t)l1_index << 25) +
               (uint64_t)first * NTASI_DART_PAGE_SIZE;
    return NTASI_DART_RUNTIME_OK;
}

int ntasi_dart_multi_unmap(struct ntasi_dart_multi *multi,
                           uint64_t dva, uint64_t length)
{
    uint64_t pages, i;

    if (multi == NULL || multi->l1 == NULL || length == 0)
        return NTASI_DART_RUNTIME_ERR_ARGUMENT;
    if (((dva | length) & (NTASI_DART_PAGE_SIZE - 1u)) != 0)
        return NTASI_DART_RUNTIME_ERR_ALIGN;
    if (dva >= NTASI_DART_MULTI_DVA_LIMIT ||
        length > NTASI_DART_MULTI_DVA_LIMIT - dva)
        return NTASI_DART_RUNTIME_ERR_RANGE;

    pages = length / NTASI_DART_PAGE_SIZE;

    for (i = 0; i < pages; i++) {
        uint64_t cur = dva + i * NTASI_DART_PAGE_SIZE;
        uint32_t l1_index = (uint32_t)(cur >> 25);
        size_t l2_index = (size_t)((cur >> 14) & 0x7ffu);
        struct ntasi_dart_multi_window *win = find_window(multi, l1_index);

        if (win == NULL || !used_get(win->used, l2_index))
            return NTASI_DART_RUNTIME_ERR_STATE;
    }
    for (i = 0; i < pages; i++) {
        uint64_t cur = dva + i * NTASI_DART_PAGE_SIZE;
        uint32_t l1_index = (uint32_t)(cur >> 25);
        size_t l2_index = (size_t)((cur >> 14) & 0x7ffu);
        struct ntasi_dart_multi_window *win = find_window(multi, l1_index);

        win->l2[l2_index] = 0;
        used_set(win->used, l2_index, 0);
    }
    return NTASI_DART_RUNTIME_OK;
}
