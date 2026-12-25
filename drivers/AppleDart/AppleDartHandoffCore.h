/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_HANDOFF_CORE_H
#define NTASI_APPLE_DART_HANDOFF_CORE_H

#include "AppleDartCore.h"

#include <stddef.h>

#define NTASI_DART_HANDOFF_ROOT_COUNT 1u
#define NTASI_DART_HANDOFF_TABLE_ENTRIES 2048u
#define NTASI_DART_HANDOFF_MAX_WINDOWS 8u
#define NTASI_DART_HANDOFF_WINDOW_SIZE \
    ((uint64_t)NTASI_DART_HANDOFF_TABLE_ENTRIES * NTASI_DART_PAGE_SIZE)
#define NTASI_DART_HANDOFF_MAX_PAGES \
    (NTASI_DART_HANDOFF_MAX_WINDOWS * NTASI_DART_HANDOFF_TABLE_ENTRIES)
#define NTASI_DART_HANDOFF_USED_BYTES \
    (NTASI_DART_HANDOFF_MAX_PAGES / 8u)

enum ntasi_dart_handoff_status {
    NTASI_DART_HANDOFF_OK = 0,
    NTASI_DART_HANDOFF_ERR_ARGUMENT = -40,
    NTASI_DART_HANDOFF_ERR_ALIGN = -41,
    NTASI_DART_HANDOFF_ERR_RANGE = -42,
    NTASI_DART_HANDOFF_ERR_CAPACITY = -43,
    NTASI_DART_HANDOFF_ERR_STATE = -44,
    NTASI_DART_HANDOFF_ERR_ALLOCATE = -45,
    NTASI_DART_HANDOFF_ERR_INVALIDATE = -46,
};

struct ntasi_dart_handoff_ops {
    int (*allocate_table)(void *opaque, uint64_t **cpu_address,
                          uint64_t *physical_address);
    void (*release_table)(void *opaque, uint64_t *cpu_address,
                          uint64_t physical_address);
    void (*publish_barrier)(void *opaque);
    int (*invalidate)(void *opaque);
};

struct ntasi_dart_handoff_table {
    uint64_t *cpu_address;
    uint64_t physical_address;
    uint64_t root_entry;
    uint16_t root_index;
    uint8_t root_number;
    uint8_t owned;
};

/*
 * Attach-only allocator for the 256-MiB DCP IOVA arena m1n1 leaves behind.
 * T6020 DCP/disp0 instances are T8110-class and expose one inherited root.
 * This core never
 * clears or rewrites a foreign root entry: only an all-zero L1 slot may be
 * claimed, and only a slot allocated by this runtime may later be detached.
 *
 * Callers must serialize every operation. Table allocation must return one
 * zeroable, CPU-mapped, physically contiguous and physically 16-KiB-aligned
 * page. The CPU virtual address needs only uint64_t alignment: Windows maps
 * contiguous allocations and retained physical roots on its own page
 * boundary, which is not necessarily the DART's 16-KiB page boundary. Leaf
 * mappings may point at noncontiguous physical pages, matching Windows
 * MDL-backed buffers.
 */
struct ntasi_dart_handoff_runtime {
    uint64_t *roots[NTASI_DART_HANDOFF_ROOT_COUNT];
    struct ntasi_dart_handoff_ops ops;
    void *opaque;
    const struct ntasi_dart_params *params;
    uint64_t iova_base;
    uint32_t page_count;
    uint8_t window_count;
    uint8_t initialized;
    uint8_t faulted;
    struct ntasi_dart_handoff_table tables[NTASI_DART_HANDOFF_MAX_WINDOWS];
    uint8_t used[NTASI_DART_HANDOFF_USED_BYTES];
};

int ntasi_dart_handoff_init(
    struct ntasi_dart_handoff_runtime *runtime,
    uint64_t *const roots[NTASI_DART_HANDOFF_ROOT_COUNT],
    uint64_t iova_base, uint64_t length,
    const struct ntasi_dart_handoff_ops *ops, void *opaque);

/* Generation-explicit variant (e.g. &ntasi_dart_params_t8020 on T8103).
 * NULL params defaults to &ntasi_dart_params_t8110. */
int ntasi_dart_handoff_init_with_params(
    struct ntasi_dart_handoff_runtime *runtime,
    uint64_t *const roots[NTASI_DART_HANDOFF_ROOT_COUNT],
    uint64_t iova_base, uint64_t length,
    const struct ntasi_dart_handoff_ops *ops, void *opaque,
    const struct ntasi_dart_params *params);

/*
 * Map page_count physical pages into one contiguous IOVA range. On
 * ERR_INVALIDATE, *iova is still set and ownership is retained: the caller
 * must not free the pages and should retry ntasi_dart_handoff_unmap().
 */
int ntasi_dart_handoff_map_pages(
    struct ntasi_dart_handoff_runtime *runtime,
    const uint64_t *physical_pages, size_t page_count, uint64_t *iova);

/* Exact-placement primitives for a surface that must use one IOVA in both
 * DCP stream 5 and DISP0 stream 0. Availability is read-only. */
int ntasi_dart_handoff_range_available(
    const struct ntasi_dart_handoff_runtime *runtime, uint64_t iova,
    size_t page_count);
int ntasi_dart_handoff_map_pages_at(
    struct ntasi_dart_handoff_runtime *runtime, uint64_t iova,
    const uint64_t *physical_pages, size_t page_count);
int ntasi_dart_handoff_find_common_range(
    const struct ntasi_dart_handoff_runtime *first,
    const struct ntasi_dart_handoff_runtime *second, size_t page_count,
    uint64_t *iova);

/*
 * Remove a complete owned range. If invalidation fails, its bitmap ownership
 * remains reserved even though the leaf entries are cleared, preventing the
 * IOVA or physical pages from being silently reused before a successful
 * retry flushes the stale translation.
 */
int ntasi_dart_handoff_unmap(struct ntasi_dart_handoff_runtime *runtime,
                            uint64_t iova, uint64_t length);

/* Detach only after every mapping has been successfully unmapped. */
int ntasi_dart_handoff_detach(struct ntasi_dart_handoff_runtime *runtime);

/*
 * Hibernation (S4) resume: iBoot cold-booted the coprocessor and built fresh
 * root tables, in its own carveout, so the roots this runtime published into
 * are gone while every owned table and leaf (Windows RAM) came back intact.
 *
 * rebase only points the runtime at the new roots. It writes nothing and
 * refuses (ERR_STATE) unless every owned table's slot in the new roots is
 * either empty or already holds that table: a foreign entry there means the
 * slot is not ours to take back.
 *
 * republish writes one owned window's root entry back into an empty slot (an
 * entry that is already ours is left alone), then flushes. A window this
 * runtime does not own is a no-op. The caller narrows the flush first where
 * its invalidate needs a range. ERR_INVALIDATE leaves the entry published
 * and the runtime faulted, as map does.
 */
int ntasi_dart_handoff_rebase(
    struct ntasi_dart_handoff_runtime *runtime,
    uint64_t *const roots[NTASI_DART_HANDOFF_ROOT_COUNT]);
int ntasi_dart_handoff_republish(
    struct ntasi_dart_handoff_runtime *runtime, size_t window);

#endif
