/* SPDX-License-Identifier: MIT */
#include "AppleDartHandoffCore.h"

#include <string.h>

static int used_get(const struct ntasi_dart_handoff_runtime *runtime,
                    size_t page)
{
    return (int)(((unsigned)runtime->used[page / 8u] >> (page % 8u)) & 1u);
}

static void used_set(struct ntasi_dart_handoff_runtime *runtime, size_t page,
                     int value)
{
    uint8_t mask = (uint8_t)(1u << (page % 8u));

    if (value != 0) {
        runtime->used[page / 8u] |= mask;
    } else {
        runtime->used[page / 8u] &= (uint8_t)~mask;
    }
}

static void slot_for_iova(uint64_t iova, uint8_t *root_number,
                          uint16_t *root_index)
{
    *root_number = (uint8_t)((iova >> 36) & 3u);
    *root_index = (uint16_t)((iova >> 25) & 0x7ffu);
}

static int root_slot_available(
    const struct ntasi_dart_handoff_runtime *runtime, size_t window)
{
    const struct ntasi_dart_handoff_table *table = &runtime->tables[window];
    uint64_t entry = runtime->roots[table->root_number][table->root_index];

    return table->owned != 0 ? entry == table->root_entry : entry == 0;
}

static int table_aliases(const struct ntasi_dart_handoff_runtime *runtime,
                         size_t window, uint64_t *cpu_address,
                         uint64_t physical_address)
{
    size_t index;

    for (index = 0; index < NTASI_DART_HANDOFF_ROOT_COUNT; index++) {
        if (cpu_address == runtime->roots[index]) {
            return 1;
        }
    }
    for (index = 0; index < runtime->window_count; index++) {
        if (index != window && runtime->tables[index].owned != 0 &&
            (cpu_address == runtime->tables[index].cpu_address ||
             physical_address == runtime->tables[index].physical_address)) {
            return 1;
        }
    }
    return 0;
}

static void reset_table_identity(struct ntasi_dart_handoff_runtime *runtime,
                                 size_t window)
{
    struct ntasi_dart_handoff_table *table = &runtime->tables[window];

    memset(table, 0, sizeof(*table));
    slot_for_iova(runtime->iova_base +
                      (uint64_t)window * NTASI_DART_HANDOFF_WINDOW_SIZE,
                  &table->root_number, &table->root_index);
}

static const struct ntasi_dart_params *handoff_params(
    const struct ntasi_dart_handoff_runtime *runtime)
{
    return runtime->params != NULL ? runtime->params : &ntasi_dart_params_t8110;
}

static int allocate_table(struct ntasi_dart_handoff_runtime *runtime,
                          size_t window)
{
    const struct ntasi_dart_params *params = handoff_params(runtime);
    struct ntasi_dart_handoff_table *table = &runtime->tables[window];
    uint64_t encoded;
    int status;

    status = runtime->ops.allocate_table(runtime->opaque,
                                         &table->cpu_address,
                                         &table->physical_address);
    if (status != 0 || table->cpu_address == NULL) {
        reset_table_identity(runtime, window);
        return NTASI_DART_HANDOFF_ERR_ALLOCATE;
    }
    if (((uintptr_t)table->cpu_address & (sizeof(uint64_t) - 1u)) != 0 ||
        (table->physical_address & (NTASI_DART_PAGE_SIZE - 1u)) != 0 ||
        table_aliases(runtime, window, table->cpu_address,
                      table->physical_address)) {
        runtime->ops.release_table(runtime->opaque, table->cpu_address,
                                   table->physical_address);
        reset_table_identity(runtime, window);
        return NTASI_DART_HANDOFF_ERR_ALIGN;
    }
    status = ntasi_dart_pte_encode(params, table->physical_address, 0,
                                   &encoded);
    if (status != NTASI_DART_OK) {
        runtime->ops.release_table(runtime->opaque, table->cpu_address,
                                   table->physical_address);
        reset_table_identity(runtime, window);
        return NTASI_DART_HANDOFF_ERR_RANGE;
    }
    slot_for_iova(runtime->iova_base +
                      (uint64_t)window * NTASI_DART_HANDOFF_WINDOW_SIZE,
                  &table->root_number, &table->root_index);
    table->root_entry = (encoded & params->offset_mask) | NTASI_DART_PTE_VALID;
    memset(table->cpu_address, 0, NTASI_DART_PAGE_SIZE);
    table->owned = 1;
    return NTASI_DART_HANDOFF_OK;
}

static void release_unpublished_table(
    struct ntasi_dart_handoff_runtime *runtime, size_t window)
{
    struct ntasi_dart_handoff_table *table = &runtime->tables[window];

    if (table->owned != 0) {
        runtime->ops.release_table(runtime->opaque, table->cpu_address,
                                   table->physical_address);
        reset_table_identity(runtime, window);
    }
}

static int all_pages_free(const struct ntasi_dart_handoff_runtime *runtime)
{
    size_t index;

    for (index = 0; index < runtime->page_count; index++) {
        if (used_get(runtime, index)) {
            return 0;
        }
    }
    return 1;
}

int ntasi_dart_handoff_init_with_params(
    struct ntasi_dart_handoff_runtime *runtime,
    uint64_t *const roots[NTASI_DART_HANDOFF_ROOT_COUNT],
    uint64_t iova_base, uint64_t length,
    const struct ntasi_dart_handoff_ops *ops, void *opaque,
    const struct ntasi_dart_params *params)
{
    uint64_t end;
    size_t index;

    if (runtime == NULL || roots == NULL || ops == NULL ||
        ops->allocate_table == NULL || ops->release_table == NULL ||
        ops->publish_barrier == NULL || ops->invalidate == NULL ||
        length == 0) {
        return NTASI_DART_HANDOFF_ERR_ARGUMENT;
    }
    if (params == NULL) {
        params = &ntasi_dart_params_t8110;
    }
    if (((iova_base | length) &
         (NTASI_DART_HANDOFF_WINDOW_SIZE - 1u)) != 0) {
        return NTASI_DART_HANDOFF_ERR_ALIGN;
    }
    if (length > (uint64_t)NTASI_DART_HANDOFF_MAX_WINDOWS *
                     NTASI_DART_HANDOFF_WINDOW_SIZE ||
        iova_base > UINT64_MAX - length) {
        return NTASI_DART_HANDOFF_ERR_RANGE;
    }
    end = iova_base + length;
    if (end <= iova_base) {
        return NTASI_DART_HANDOFF_ERR_RANGE;
    }
    /* T8020 DART has a 32-bit input address space (4 GiB = 128 L1 slots). */
    if (params == &ntasi_dart_params_t8020 && end > (UINT64_C(1) << 32)) {
        return NTASI_DART_HANDOFF_ERR_RANGE;
    }

    memset(runtime, 0, sizeof(*runtime));
    runtime->ops = *ops;
    runtime->opaque = opaque;
    runtime->params = params;
    runtime->iova_base = iova_base;
    runtime->window_count = (uint8_t)(length /
                                      NTASI_DART_HANDOFF_WINDOW_SIZE);
    runtime->page_count = (uint32_t)(length / NTASI_DART_PAGE_SIZE);
    for (index = 0; index < NTASI_DART_HANDOFF_ROOT_COUNT; index++) {
        if (roots[index] == NULL ||
            ((uintptr_t)roots[index] & (sizeof(uint64_t) - 1u)) != 0) {
            memset(runtime, 0, sizeof(*runtime));
            return NTASI_DART_HANDOFF_ERR_ALIGN;
        }
        runtime->roots[index] = roots[index];
    }
    for (index = 0; index < runtime->window_count; index++) {
        struct ntasi_dart_handoff_table *table = &runtime->tables[index];
        slot_for_iova(iova_base +
                          (uint64_t)index * NTASI_DART_HANDOFF_WINDOW_SIZE,
                      &table->root_number, &table->root_index);
        if (table->root_number >= NTASI_DART_HANDOFF_ROOT_COUNT) {
            memset(runtime, 0, sizeof(*runtime));
            return NTASI_DART_HANDOFF_ERR_RANGE;
        }
        if (index != 0) {
            const struct ntasi_dart_handoff_table *previous =
                &runtime->tables[index - 1u];
            if (table->root_number == previous->root_number &&
                table->root_index == previous->root_index) {
                memset(runtime, 0, sizeof(*runtime));
                return NTASI_DART_HANDOFF_ERR_RANGE;
            }
        }
    }
    runtime->initialized = 1;
    return NTASI_DART_HANDOFF_OK;
}

int ntasi_dart_handoff_init(
    struct ntasi_dart_handoff_runtime *runtime,
    uint64_t *const roots[NTASI_DART_HANDOFF_ROOT_COUNT],
    uint64_t iova_base, uint64_t length,
    const struct ntasi_dart_handoff_ops *ops, void *opaque)
{
    return ntasi_dart_handoff_init_with_params(
        runtime, roots, iova_base, length, ops, opaque,
        &ntasi_dart_params_t8110);
}

int ntasi_dart_handoff_range_available(
    const struct ntasi_dart_handoff_runtime *runtime, uint64_t iova,
    size_t page_count)
{
    uint64_t offset;
    size_t first;
    size_t index;

    if (runtime == NULL || page_count == 0) {
        return NTASI_DART_HANDOFF_ERR_ARGUMENT;
    }
    if (runtime->initialized == 0 || runtime->faulted != 0) {
        return NTASI_DART_HANDOFF_ERR_STATE;
    }
    if ((iova & (NTASI_DART_PAGE_SIZE - 1u)) != 0) {
        return NTASI_DART_HANDOFF_ERR_ALIGN;
    }
    if (iova < runtime->iova_base) {
        return NTASI_DART_HANDOFF_ERR_RANGE;
    }
    offset = iova - runtime->iova_base;
    first = (size_t)(offset / NTASI_DART_PAGE_SIZE);
    if (offset >= (uint64_t)runtime->page_count * NTASI_DART_PAGE_SIZE ||
        page_count > runtime->page_count - first) {
        return NTASI_DART_HANDOFF_ERR_RANGE;
    }
    for (index = 0; index < page_count; index++) {
        size_t page = first + index;
        size_t window = page / NTASI_DART_HANDOFF_TABLE_ENTRIES;

        if (used_get(runtime, page) ||
            !root_slot_available(runtime, window)) {
            return NTASI_DART_HANDOFF_ERR_CAPACITY;
        }
    }
    return NTASI_DART_HANDOFF_OK;
}

int ntasi_dart_handoff_find_common_range(
    const struct ntasi_dart_handoff_runtime *first,
    const struct ntasi_dart_handoff_runtime *second, size_t page_count,
    uint64_t *iova)
{
    size_t candidate = 0;
    size_t run = 0;
    size_t index;

    if (first == NULL || second == NULL || iova == NULL || page_count == 0) {
        return NTASI_DART_HANDOFF_ERR_ARGUMENT;
    }
    if (first->initialized == 0 || second->initialized == 0 ||
        first->faulted != 0 || second->faulted != 0) {
        return NTASI_DART_HANDOFF_ERR_STATE;
    }
    if (first->iova_base != second->iova_base ||
        first->page_count != second->page_count) {
        return NTASI_DART_HANDOFF_ERR_RANGE;
    }
    if (page_count > first->page_count) {
        return NTASI_DART_HANDOFF_ERR_CAPACITY;
    }
    for (index = 0; index < first->page_count; index++) {
        size_t window = index / NTASI_DART_HANDOFF_TABLE_ENTRIES;
        int available = !used_get(first, index) &&
                        !used_get(second, index) &&
                        root_slot_available(first, window) &&
                        root_slot_available(second, window);

        if (available) {
            if (run == 0) {
                candidate = index;
            }
            run++;
            if (run == page_count) {
                *iova = first->iova_base +
                        (uint64_t)candidate * NTASI_DART_PAGE_SIZE;
                return NTASI_DART_HANDOFF_OK;
            }
        } else {
            run = 0;
        }
    }
    return NTASI_DART_HANDOFF_ERR_CAPACITY;
}

static int map_pages_internal(
    struct ntasi_dart_handoff_runtime *runtime,
    const uint64_t *physical_pages, size_t page_count, uint64_t *iova,
    int exact)
{
    size_t first = 0;
    size_t run = 0;
    size_t index;
    uint8_t newly_allocated[NTASI_DART_HANDOFF_MAX_WINDOWS] = {0};

    const struct ntasi_dart_params *params;

    if (runtime == NULL || physical_pages == NULL || iova == NULL ||
        page_count == 0) {
        return NTASI_DART_HANDOFF_ERR_ARGUMENT;
    }
    if (runtime->initialized == 0 || runtime->faulted != 0) {
        return NTASI_DART_HANDOFF_ERR_STATE;
    }
    if (page_count > runtime->page_count) {
        return NTASI_DART_HANDOFF_ERR_CAPACITY;
    }
    params = handoff_params(runtime);
    for (index = 0; index < page_count; index++) {
        uint64_t ignored;
        int status = ntasi_dart_pte_encode(params, physical_pages[index], 0,
                                           &ignored);
        if (status != NTASI_DART_OK) {
            return status == NTASI_DART_ERR_ALIGN
                       ? NTASI_DART_HANDOFF_ERR_ALIGN
                       : NTASI_DART_HANDOFF_ERR_RANGE;
        }
    }
    if (exact != 0) {
        int status = ntasi_dart_handoff_range_available(
            runtime, *iova, page_count);

        if (status != NTASI_DART_HANDOFF_OK) {
            return status;
        }
        first = (size_t)((*iova - runtime->iova_base) /
                         NTASI_DART_PAGE_SIZE);
        run = page_count;
    } else {
        for (index = 0; index < runtime->page_count; index++) {
            size_t window = index / NTASI_DART_HANDOFF_TABLE_ENTRIES;
            if (!used_get(runtime, index) &&
                root_slot_available(runtime, window)) {
                if (run == 0) {
                    first = index;
                }
                run++;
                if (run == page_count) {
                    break;
                }
            } else {
                run = 0;
            }
        }
    }
    if (run != page_count) {
        return NTASI_DART_HANDOFF_ERR_CAPACITY;
    }

    for (index = first / NTASI_DART_HANDOFF_TABLE_ENTRIES;
         index <= (first + page_count - 1u) /
                      NTASI_DART_HANDOFF_TABLE_ENTRIES;
         index++) {
        if (runtime->tables[index].owned == 0) {
            int status;
            if (!root_slot_available(runtime, index)) {
                status = NTASI_DART_HANDOFF_ERR_STATE;
            } else {
                status = allocate_table(runtime, index);
            }
            if (status != NTASI_DART_HANDOFF_OK) {
                size_t rollback;
                for (rollback = 0; rollback < runtime->window_count;
                     rollback++) {
                    if (newly_allocated[rollback] != 0) {
                        release_unpublished_table(runtime, rollback);
                    }
                }
                return status;
            }
            newly_allocated[index] = 1;
        }
    }

    for (index = 0; index < runtime->window_count; index++) {
        struct ntasi_dart_handoff_table *table = &runtime->tables[index];
        if (newly_allocated[index] != 0 &&
            runtime->roots[table->root_number][table->root_index] != 0) {
            size_t rollback;
            for (rollback = 0; rollback < runtime->window_count;
                 rollback++) {
                if (newly_allocated[rollback] != 0) {
                    release_unpublished_table(runtime, rollback);
                }
            }
            return NTASI_DART_HANDOFF_ERR_STATE;
        }
    }

    for (index = 0; index < page_count; index++) {
        size_t page = first + index;
        size_t window = page / NTASI_DART_HANDOFF_TABLE_ENTRIES;
        size_t leaf = page % NTASI_DART_HANDOFF_TABLE_ENTRIES;
        uint64_t pte;
        (void)ntasi_dart_pte_encode(params, physical_pages[index], 0, &pte);
        runtime->tables[window].cpu_address[leaf] = pte;
        used_set(runtime, page, 1);
    }
    runtime->ops.publish_barrier(runtime->opaque);
    for (index = 0; index < runtime->window_count; index++) {
        struct ntasi_dart_handoff_table *table = &runtime->tables[index];
        if (newly_allocated[index] != 0) {
            uint64_t *entry = &runtime->roots[table->root_number]
                                           [table->root_index];
            if (*entry != 0) {
                runtime->faulted = 1;
                *iova = runtime->iova_base +
                        (uint64_t)first * NTASI_DART_PAGE_SIZE;
                return NTASI_DART_HANDOFF_ERR_STATE;
            }
            *entry = table->root_entry;
        }
    }
    runtime->ops.publish_barrier(runtime->opaque);
    *iova = runtime->iova_base +
            (uint64_t)first * NTASI_DART_PAGE_SIZE;
    if (runtime->ops.invalidate(runtime->opaque) != 0) {
        runtime->faulted = 1;
        return NTASI_DART_HANDOFF_ERR_INVALIDATE;
    }
    return NTASI_DART_HANDOFF_OK;
}

int ntasi_dart_handoff_map_pages(
    struct ntasi_dart_handoff_runtime *runtime,
    const uint64_t *physical_pages, size_t page_count, uint64_t *iova)
{
    return map_pages_internal(runtime, physical_pages, page_count, iova, 0);
}

int ntasi_dart_handoff_map_pages_at(
    struct ntasi_dart_handoff_runtime *runtime, uint64_t iova,
    const uint64_t *physical_pages, size_t page_count)
{
    return map_pages_internal(runtime, physical_pages, page_count, &iova, 1);
}

int ntasi_dart_handoff_unmap(struct ntasi_dart_handoff_runtime *runtime,
                            uint64_t iova, uint64_t length)
{
    uint64_t offset;
    size_t first;
    size_t pages;
    size_t index;

    if (runtime == NULL || length == 0) {
        return NTASI_DART_HANDOFF_ERR_ARGUMENT;
    }
    if (runtime->initialized == 0) {
        return NTASI_DART_HANDOFF_ERR_STATE;
    }
    if (((iova | length) & (NTASI_DART_PAGE_SIZE - 1u)) != 0) {
        return NTASI_DART_HANDOFF_ERR_ALIGN;
    }
    if (iova < runtime->iova_base) {
        return NTASI_DART_HANDOFF_ERR_RANGE;
    }
    offset = iova - runtime->iova_base;
    pages = (size_t)(length / NTASI_DART_PAGE_SIZE);
    first = (size_t)(offset / NTASI_DART_PAGE_SIZE);
    if (offset >= (uint64_t)runtime->page_count * NTASI_DART_PAGE_SIZE ||
        pages > runtime->page_count - first) {
        return NTASI_DART_HANDOFF_ERR_RANGE;
    }
    for (index = 0; index < pages; index++) {
        size_t page = first + index;
        size_t window = page / NTASI_DART_HANDOFF_TABLE_ENTRIES;
        if (!used_get(runtime, page) || runtime->tables[window].owned == 0 ||
            !root_slot_available(runtime, window)) {
            return NTASI_DART_HANDOFF_ERR_STATE;
        }
    }
    for (index = 0; index < pages; index++) {
        size_t page = first + index;
        size_t window = page / NTASI_DART_HANDOFF_TABLE_ENTRIES;
        size_t leaf = page % NTASI_DART_HANDOFF_TABLE_ENTRIES;
        runtime->tables[window].cpu_address[leaf] = 0;
    }
    runtime->ops.publish_barrier(runtime->opaque);
    if (runtime->ops.invalidate(runtime->opaque) != 0) {
        runtime->faulted = 1;
        return NTASI_DART_HANDOFF_ERR_INVALIDATE;
    }
    for (index = 0; index < pages; index++) {
        used_set(runtime, first + index, 0);
    }
    runtime->faulted = 0;
    return NTASI_DART_HANDOFF_OK;
}

int ntasi_dart_handoff_detach(struct ntasi_dart_handoff_runtime *runtime)
{
    uint64_t saved[NTASI_DART_HANDOFF_MAX_WINDOWS] = {0};
    size_t index;

    if (runtime == NULL || runtime->initialized == 0) {
        return NTASI_DART_HANDOFF_ERR_STATE;
    }
    if (!all_pages_free(runtime)) {
        return NTASI_DART_HANDOFF_ERR_STATE;
    }
    for (index = 0; index < runtime->window_count; index++) {
        struct ntasi_dart_handoff_table *table = &runtime->tables[index];
        if (table->owned != 0) {
            uint64_t *entry = &runtime->roots[table->root_number]
                                           [table->root_index];
            if (*entry != table->root_entry) {
                return NTASI_DART_HANDOFF_ERR_STATE;
            }
            saved[index] = *entry;
            *entry = 0;
        }
    }
    runtime->ops.publish_barrier(runtime->opaque);
    if (runtime->ops.invalidate(runtime->opaque) != 0) {
        for (index = 0; index < runtime->window_count; index++) {
            struct ntasi_dart_handoff_table *table = &runtime->tables[index];
            if (saved[index] != 0) {
                runtime->roots[table->root_number][table->root_index] =
                    saved[index];
            }
        }
        runtime->ops.publish_barrier(runtime->opaque);
        runtime->faulted = 1;
        return NTASI_DART_HANDOFF_ERR_INVALIDATE;
    }
    for (index = 0; index < runtime->window_count; index++) {
        if (runtime->tables[index].owned != 0) {
            runtime->ops.release_table(
                runtime->opaque, runtime->tables[index].cpu_address,
                runtime->tables[index].physical_address);
        }
    }
    memset(runtime, 0, sizeof(*runtime));
    return NTASI_DART_HANDOFF_OK;
}

int ntasi_dart_handoff_rebase(
    struct ntasi_dart_handoff_runtime *runtime,
    uint64_t *const roots[NTASI_DART_HANDOFF_ROOT_COUNT])
{
    size_t index;

    if (runtime == NULL || roots == NULL) {
        return NTASI_DART_HANDOFF_ERR_ARGUMENT;
    }
    if (runtime->initialized == 0) {
        return NTASI_DART_HANDOFF_ERR_STATE;
    }
    for (index = 0; index < NTASI_DART_HANDOFF_ROOT_COUNT; index++) {
        if (roots[index] == NULL ||
            ((uintptr_t)roots[index] & (sizeof(uint64_t) - 1u)) != 0) {
            return NTASI_DART_HANDOFF_ERR_ALIGN;
        }
    }
    for (index = 0; index < runtime->window_count; index++) {
        const struct ntasi_dart_handoff_table *table =
            &runtime->tables[index];
        uint64_t entry;

        if (table->owned == 0) {
            continue;
        }
        entry = roots[table->root_number][table->root_index];
        if (entry != 0 && entry != table->root_entry) {
            return NTASI_DART_HANDOFF_ERR_STATE;
        }
    }
    for (index = 0; index < NTASI_DART_HANDOFF_ROOT_COUNT; index++) {
        runtime->roots[index] = roots[index];
    }
    return NTASI_DART_HANDOFF_OK;
}

int ntasi_dart_handoff_republish(
    struct ntasi_dart_handoff_runtime *runtime, size_t window)
{
    struct ntasi_dart_handoff_table *table;
    uint64_t *entry;

    if (runtime == NULL) {
        return NTASI_DART_HANDOFF_ERR_ARGUMENT;
    }
    if (runtime->initialized == 0) {
        return NTASI_DART_HANDOFF_ERR_STATE;
    }
    if (window >= runtime->window_count) {
        return NTASI_DART_HANDOFF_ERR_RANGE;
    }
    table = &runtime->tables[window];
    if (table->owned == 0) {
        return NTASI_DART_HANDOFF_OK;
    }
    entry = &runtime->roots[table->root_number][table->root_index];
    if (*entry != 0 && *entry != table->root_entry) {
        return NTASI_DART_HANDOFF_ERR_STATE;
    }
    if (*entry == 0) {
        /* The leaves were written before the hibernation image was; order
         * them ahead of the root entry all the same. */
        runtime->ops.publish_barrier(runtime->opaque);
        *entry = table->root_entry;
        runtime->ops.publish_barrier(runtime->opaque);
    }
    if (runtime->ops.invalidate(runtime->opaque) != 0) {
        runtime->faulted = 1;
        return NTASI_DART_HANDOFF_ERR_INVALIDATE;
    }
    runtime->faulted = 0;
    return NTASI_DART_HANDOFF_OK;
}
