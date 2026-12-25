/* SPDX-License-Identifier: MIT */
#include "agx_heap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-heap: FAIL: %s\n", what);
        exit(1);
    }
}

static struct ntasi_agx_heap_config standard_config(bool keep_garbage)
{
    struct ntasi_agx_heap_config config;

    memset(&config, 0, sizeof(config));
    config.base = UINT64_C(0xffffffa600000000);
    config.end = UINT64_C(0xffffffa600100000);
    config.page_size = 0x4000;
    config.min_alignment = 0x80;
    config.block_size = 0x8000;
    config.cpu_mapped = true;
    config.keep_garbage = keep_garbage;
    return config;
}

static void test_growth_alignment_and_reuse(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation a;
    struct ntasi_agx_heap_allocation b;
    struct ntasi_agx_heap_allocation c;
    struct ntasi_agx_heap_token aborts[1];

    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK,
          "initialize GPU-RO heap");
    check(ntasi_agx_heap_reserve(&heap, 0x81, 0, &a) == NTASI_AGX_HEAP_OK,
          "reserve first minimum-aligned object");
    check(a.dva == config.base && a.size == 0x100 && a.real_size == 0x81 &&
              a.block == 0 && heap.block_count == 1 &&
              heap.blocks[0].size == 0x8000 &&
              heap.top == config.base + 0xc000,
          "first object grows one mapped block plus CPU guard page");
    check(ntasi_agx_heap_reserve(&heap, 0x400, 0x1000, &b) ==
              NTASI_AGX_HEAP_OK && b.dva == config.base + 0x1000 &&
              b.size == 0x1000 && b.block == 0,
          "larger alignment stays within one CPU-mapped backing block");

    aborts[0] = a.token;
    check(ntasi_agx_heap_abort_many(&heap, aborts, 1) == NTASI_AGX_HEAP_OK,
          "abort unpublished first object");
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &c) == NTASI_AGX_HEAP_OK &&
              c.dva == config.base,
          "best-fit allocator immediately reuses unpublished rollback gap");
    check(heap.allocated_bytes == b.real_size + c.real_size &&
              heap.active_count == 2 && heap.quarantine_count == 0,
          "active byte/count accounting excludes aborted object");
}

static void test_reserve_scan_census(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation first;
    struct ntasi_agx_heap_allocation second;

    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK,
          "initialize heap scan census");
    check(!heap.reserve_census && heap.reserve_calls == 0 &&
              heap.reserve_node_scans == 0 && heap.reserve_gap_scans == 0 &&
              heap.reserve_free_slot_scans == 0,
          "heap scan census defaults to disabled and empty");
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &first) ==
              NTASI_AGX_HEAP_OK && heap.reserve_calls == 0 &&
              heap.reserve_node_scans == 0 && heap.reserve_gap_scans == 0 &&
              heap.reserve_free_slot_scans == 0,
          "disabled heap scan census does not mutate telemetry");
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK,
          "reset heap before enabling scan census");
    heap.reserve_census = true;
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &first) ==
              NTASI_AGX_HEAP_OK,
          "first scan-census reservation grows an empty heap");
    check(heap.reserve_calls == 1 &&
              heap.reserve_free_slot_scans == 1 &&
              heap.reserve_gap_scans == 0 &&
              heap.reserve_node_scans == 0,
          "empty heap records one free-slot probe and no gap walk");
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &second) ==
              NTASI_AGX_HEAP_OK,
          "second scan-census reservation reuses the mapped block");
    check(heap.reserve_calls == 2 &&
              heap.reserve_free_slot_scans == 2 &&
              heap.reserve_gap_scans == 2 &&
              heap.reserve_node_scans == 1,
          "indexed occupied list reports one bitmap and one node visit");

    config.cpu_mapped = false;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK,
          "initialize contiguous GPU heap scan census");
    heap.reserve_census = true;
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &first) ==
              NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x80, 0, &second) ==
              NTASI_AGX_HEAP_OK && heap.reserve_calls == 2 &&
              heap.reserve_free_slot_scans == 2 &&
              heap.reserve_gap_scans == 3 &&
              heap.reserve_node_scans == 1,
          "contiguous GPU heap reports exact indexed node and gap visits");
}

static void test_atomic_publish_and_abort(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation a;
    struct ntasi_agx_heap_allocation b;
    struct ntasi_agx_heap_token tokens[2];
    struct ntasi_agx_heap_token bad;
    enum ntasi_agx_heap_node_state state;

    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x100, 0, &a) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x100, 0, &b) ==
                  NTASI_AGX_HEAP_OK,
          "reserve atomic token fixture");
    tokens[0] = a.token;
    bad = b.token;
    bad.generation++;
    tokens[1] = bad;
    check(ntasi_agx_heap_publish_many(&heap, tokens, 2) ==
              NTASI_AGX_HEAP_ERR_STALE,
          "stale later publish token rejected");
    check(ntasi_agx_heap_lookup(&heap, a.token, NULL, &state) ==
                  NTASI_AGX_HEAP_OK &&
              state == NTASI_AGX_HEAP_NODE_RESERVED,
          "failed publish preflight leaves earlier token unpublished");

    tokens[1] = b.token;
    check(ntasi_agx_heap_publish_many(&heap, tokens, 2) == NTASI_AGX_HEAP_OK,
          "publish complete reservation set");
    check(ntasi_agx_heap_abort_many(&heap, tokens, 2) ==
              NTASI_AGX_HEAP_ERR_STATE,
          "published objects cannot take unpublished rollback path");
    check(ntasi_agx_heap_retire(&heap, a.token) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_retire(&heap, b.token) == NTASI_AGX_HEAP_OK &&
              heap.active_count == 0 && heap.allocated_bytes == 0,
          "non-quarantined heap retires published objects immediately");
    check(ntasi_agx_heap_lookup(&heap, a.token, NULL, NULL) ==
              NTASI_AGX_HEAP_ERR_STALE,
          "generation rejects a token after retirement");
}

static void test_quarantine_and_collection(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(true);
    struct ntasi_agx_heap_allocation a;
    struct ntasi_agx_heap_allocation blocked;
    struct ntasi_agx_heap_allocation reused;

    config.end = config.base + 0x8000; /* one 0x4000 block + one guard */
    config.block_size = 0x4000;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x4000, 0, &a) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_publish_many(&heap, &a.token, 1) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_retire(&heap, a.token) == NTASI_AGX_HEAP_OK,
          "retire firmware-visible object into cache quarantine");
    check(heap.active_count == 0 && heap.quarantine_count == 1 &&
              heap.allocated_bytes == 0x4000 &&
              heap.quarantined_bytes == 0x4000,
          "quarantined object retains allocation accounting");
    memset(&blocked, 0xa5, sizeof(blocked));
    check(ntasi_agx_heap_reserve(&heap, 0x4000, 0, &blocked) ==
              NTASI_AGX_HEAP_ERR_CAPACITY,
          "quarantined address cannot be reused before firmware flush");
    check(((const uint8_t *)&blocked)[0] == 0xa5 &&
              ((const uint8_t *)&blocked)[sizeof(blocked) - 1] == 0xa5,
          "failed reserve leaves caller output untouched");
    check(ntasi_agx_heap_collect_garbage(&heap, 1) == 1 &&
              heap.quarantine_count == 0 && heap.allocated_bytes == 0,
          "cache flush collection releases oldest quarantined object");
    check(ntasi_agx_heap_reserve(&heap, 0x4000, 0, &reused) ==
                  NTASI_AGX_HEAP_OK &&
              reused.dva == config.base &&
              reused.token.generation != a.token.generation,
          "collected DVA is generation-safely reusable");
}

static void test_block_boundaries(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation a;
    struct ntasi_agx_heap_allocation b;

    config.block_size = 0x4000;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x3f80, 0x80, &a) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x100, 0x80, &b) ==
                  NTASI_AGX_HEAP_OK,
          "grow second backing block when object cannot straddle CPU maps");
    check(a.block == 0 && b.block == 1 &&
              heap.blocks[1].dva == config.base + 0x8000 &&
              b.dva == config.base + 0x8000 &&
              heap.top == config.base + 0x10000,
          "guard page separates CPU-mapped backing blocks");
}

static void test_gpu_only_block_straddling(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation a;
    struct ntasi_agx_heap_allocation b;

    config.cpu_mapped = false;
    config.block_size = 0x4000;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x3f80, 0x80, &a) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x100, 0x80, &b) ==
                  NTASI_AGX_HEAP_OK,
          "reserve across contiguous GPU-only backing blocks");
    check(a.block == 0 && b.block == 0 &&
              b.dva == config.base + 0x3f80 && heap.block_count == 2 &&
              heap.blocks[1].dva == config.base + 0x4000 &&
              heap.top == config.base + 0x8000,
          "GPU-only heap has no artificial backing-boundary hole");
}

static void test_checkpoint_growth_rollback(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_checkpoint checkpoint;
    struct ntasi_agx_heap_allocation seed;
    struct ntasi_agx_heap_allocation gap;
    struct ntasi_agx_heap_allocation growth;
    struct ntasi_agx_heap_token tokens[2];
    uint64_t checkpoint_bytes;
    uint32_t checkpoint_active;

    config.block_size = 0x4000;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x100, 0, &seed) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_abort_many(&heap, &seed.token, 1) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_checkpoint(&heap, &checkpoint) ==
                  NTASI_AGX_HEAP_OK,
          "establish backing rollback checkpoint");
    checkpoint_bytes = heap.allocated_bytes;
    checkpoint_active = heap.active_count;
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &gap) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x4000, 0, &growth) ==
                  NTASI_AGX_HEAP_OK &&
              heap.block_count == checkpoint.block_count + 1,
          "transaction consumes an old gap and appends a backing block");
    tokens[0] = gap.token;
    tokens[1] = growth.token;
    check(ntasi_agx_heap_rollback_to_checkpoint(&heap, &checkpoint, tokens,
                                                 1) ==
                  NTASI_AGX_HEAP_ERR_STATE &&
              heap.block_count == checkpoint.block_count + 1,
          "incomplete rollback token set is rejected without truncation");
    check(ntasi_agx_heap_rollback_to_checkpoint(&heap, &checkpoint, tokens,
                                                 2) ==
                  NTASI_AGX_HEAP_OK &&
              heap.block_count == checkpoint.block_count &&
              heap.top == checkpoint.top &&
              heap.allocated_bytes == checkpoint_bytes &&
              heap.active_count == checkpoint_active &&
              heap.blocks[checkpoint.block_count].dva == 0,
          "backing failure rolls reservations and heap growth back exactly");
    check(ntasi_agx_heap_lookup(&heap, gap.token, NULL, NULL) ==
                  NTASI_AGX_HEAP_ERR_STALE &&
              ntasi_agx_heap_lookup(&heap, growth.token, NULL, NULL) ==
                  NTASI_AGX_HEAP_ERR_STALE,
          "rolled-back transaction tokens are generation-stale");
}

static void test_checkpoint_rejects_published_transaction(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_checkpoint checkpoint;
    struct ntasi_agx_heap_allocation allocation;

    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_checkpoint(&heap, &checkpoint) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x100, 0, &allocation) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_publish_many(&heap, &allocation.token, 1) ==
                  NTASI_AGX_HEAP_OK,
          "publish post-checkpoint fixture");
    check(ntasi_agx_heap_rollback_to_checkpoint(
              &heap, &checkpoint, &allocation.token, 1) ==
              NTASI_AGX_HEAP_ERR_ARGUMENT,
          "published transaction cannot use backing-failure rollback");
}

static void test_large_minimum_alignment_guard(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation allocation;

    config.min_alignment = 0x8000;
    config.block_size = 0x4000;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              heap.config.block_size == 0x8000 &&
              ntasi_agx_heap_reserve(&heap, 1, 0, &allocation) ==
                  NTASI_AGX_HEAP_OK &&
              allocation.size == 0x8000 &&
              heap.top == config.base + 0x10000,
          "CPU guard and block size honor minimum alignment above page size");
}

static void test_argument_guards(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation allocation;

    config.min_alignment = 0x81;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_ERR_ARGUMENT,
          "non-power-of-two minimum alignment rejected");
    config = standard_config(false);
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK,
          "restore valid heap");
    check(ntasi_agx_heap_reserve(&heap, 0, 0, &allocation) ==
              NTASI_AGX_HEAP_ERR_ARGUMENT,
          "zero-sized allocation rejected");
    check(ntasi_agx_heap_reserve(&heap, 0x100, 3, &allocation) ==
              NTASI_AGX_HEAP_ERR_ARGUMENT,
          "non-power-of-two requested alignment rejected");
}

static bool reference_align_up(uint64_t value, uint64_t alignment,
                               uint64_t *out)
{
    uint64_t mask = alignment - 1u;

    if (value > UINT64_MAX - mask)
        return false;
    *out = (value + mask) & ~mask;
    return true;
}

static bool reference_add(uint64_t left, uint64_t right, uint64_t *out)
{
    if (left > UINT64_MAX - right)
        return false;
    *out = left + right;
    return true;
}

static bool reference_node_occupies(const struct ntasi_agx_heap_node *node,
                                    uint16_t block)
{
    return node->state != NTASI_AGX_HEAP_NODE_FREE && node->block == block;
}

static bool reference_find_cpu_gap(const struct ntasi_agx_heap *heap,
                                   uint64_t size, uint64_t alignment,
                                   uint64_t *dva_out, uint16_t *block_out)
{
    uint64_t best_waste = UINT64_MAX;
    uint64_t best_dva = 0;
    uint16_t best_block = 0;

    for (uint32_t block = 0; block < heap->block_count; block++) {
        uint64_t cursor = heap->blocks[block].dva;
        uint64_t block_end = cursor + heap->blocks[block].size;

        for (;;) {
            uint64_t next_start = block_end;
            uint64_t next_end = block_end;
            uint64_t candidate;
            uint64_t candidate_end;

            for (uint32_t slot = 0; slot < NTASI_AGX_HEAP_MAX_NODES;
                 slot++) {
                const struct ntasi_agx_heap_node *node = &heap->nodes[slot];

                if (!reference_node_occupies(node, (uint16_t)block) ||
                    node->dva < cursor)
                    continue;
                if (node->dva < next_start) {
                    next_start = node->dva;
                    next_end = node->dva + node->size;
                }
            }
            if (!reference_align_up(cursor, alignment, &candidate) ||
                !reference_add(candidate, size, &candidate_end))
                return false;
            if (candidate_end <= next_start) {
                uint64_t waste = next_start - candidate_end;

                if (waste < best_waste) {
                    best_waste = waste;
                    best_dva = candidate;
                    best_block = (uint16_t)block;
                }
            }
            if (next_start == block_end)
                break;
            cursor = next_end;
        }
    }
    if (best_waste == UINT64_MAX)
        return false;
    *dva_out = best_dva;
    *block_out = best_block;
    return true;
}

static bool reference_find_gpu_gap(const struct ntasi_agx_heap *heap,
                                   uint64_t size, uint64_t alignment,
                                   uint64_t *dva_out)
{
    uint64_t cursor = heap->config.base;
    uint64_t best_waste = UINT64_MAX;
    uint64_t best_dva = 0;

    for (;;) {
        uint64_t next_start = heap->config.end;
        uint64_t next_end = heap->config.end;
        uint64_t candidate;
        uint64_t candidate_end;

        for (uint32_t slot = 0; slot < NTASI_AGX_HEAP_MAX_NODES; slot++) {
            const struct ntasi_agx_heap_node *node = &heap->nodes[slot];

            if (node->state == NTASI_AGX_HEAP_NODE_FREE ||
                node->dva < cursor)
                continue;
            if (node->dva < next_start) {
                next_start = node->dva;
                next_end = node->dva + node->size;
            }
        }
        if (!reference_align_up(cursor, alignment, &candidate) ||
            !reference_add(candidate, size, &candidate_end))
            return false;
        if (candidate_end <= next_start) {
            uint64_t waste = next_start - candidate_end;

            if (waste < best_waste) {
                best_waste = waste;
                best_dva = candidate;
            }
        }
        if (next_start == heap->config.end)
            break;
        cursor = next_end;
    }
    if (best_waste == UINT64_MAX)
        return false;
    *dva_out = best_dva;
    return true;
}

static uint16_t reference_block_for_dva(const struct ntasi_agx_heap *heap,
                                        uint64_t dva)
{
    for (uint32_t block = 0; block < heap->block_count; block++) {
        uint64_t end = heap->blocks[block].dva + heap->blocks[block].size;

        if (dva >= heap->blocks[block].dva && dva < end)
            return (uint16_t)block;
    }
    return (uint16_t)heap->block_count;
}

static int reference_reserve(const struct ntasi_agx_heap *heap, uint64_t size,
                             uint64_t alignment,
                             struct ntasi_agx_heap_allocation *out)
{
    struct ntasi_agx_heap_allocation allocation;
    uint64_t use_alignment;
    uint64_t reserved_size;
    uint64_t dva;
    uint16_t block;
    uint32_t slot;
    bool needs_growth;

    if (size == 0)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    if (heap->next_reservation_sequence == UINT64_MAX)
        return NTASI_AGX_HEAP_ERR_CAPACITY;
    use_alignment = alignment == 0 ? heap->config.min_alignment : alignment;
    if (use_alignment == 0 ||
        (use_alignment & (use_alignment - 1u)) != 0)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    if (use_alignment < heap->config.min_alignment)
        use_alignment = heap->config.min_alignment;
    if (!reference_align_up(size, use_alignment, &reserved_size))
        return NTASI_AGX_HEAP_ERR_RANGE;

    for (slot = 0; slot < NTASI_AGX_HEAP_MAX_NODES; slot++)
        if (heap->nodes[slot].state == NTASI_AGX_HEAP_NODE_FREE)
            break;
    if (slot == NTASI_AGX_HEAP_MAX_NODES)
        return NTASI_AGX_HEAP_ERR_CAPACITY;

    if (!heap->config.cpu_mapped) {
        uint64_t allocation_end;

        if (!reference_find_gpu_gap(heap, reserved_size, use_alignment,
                                    &dva) ||
            !reference_add(dva, reserved_size, &allocation_end))
            return NTASI_AGX_HEAP_ERR_CAPACITY;
        block = reference_block_for_dva(heap, dva);
        needs_growth = allocation_end > heap->top;
    } else if (!reference_find_cpu_gap(heap, reserved_size, use_alignment,
                                       &dva, &block)) {
        if (!reference_align_up(heap->top, use_alignment, &dva))
            return NTASI_AGX_HEAP_ERR_CAPACITY;
        block = (uint16_t)heap->block_count;
        needs_growth = true;
    } else {
        needs_growth = false;
    }

    if (needs_growth) {
        uint64_t candidate_end;
        uint64_t required;
        uint64_t mapped_size;
        uint64_t mapped_end;
        uint64_t new_top;
        uint64_t guard = 0;

        if (heap->config.cpu_mapped) {
            guard = heap->config.page_size;
            if (guard < heap->config.min_alignment)
                guard = heap->config.min_alignment;
        }
        if (heap->block_count >= NTASI_AGX_HEAP_MAX_BLOCKS ||
            !reference_add(dva, reserved_size, &candidate_end) ||
            (heap->config.cpu_mapped && dva < heap->top) ||
            candidate_end > heap->config.end)
            return NTASI_AGX_HEAP_ERR_CAPACITY;
        required = candidate_end - heap->top;
        if (required < heap->config.block_size)
            required = heap->config.block_size;
        if (!reference_align_up(required, heap->config.page_size,
                                &mapped_size) ||
            !reference_add(heap->top, mapped_size, &mapped_end) ||
            !reference_add(mapped_end, guard, &new_top) ||
            new_top > heap->config.end)
            return NTASI_AGX_HEAP_ERR_CAPACITY;
    }

    memset(&allocation, 0, sizeof(allocation));
    allocation.token.slot = (uint16_t)slot;
    allocation.token.generation = heap->nodes[slot].generation;
    allocation.dva = dva;
    allocation.size = reserved_size;
    allocation.real_size = size;
    allocation.block = block;
    *out = allocation;
    return NTASI_AGX_HEAP_OK;
}

static void validate_indexes(const struct ntasi_agx_heap *heap)
{
    uint64_t free_words[NTASI_AGX_HEAP_FREE_WORDS];
    uint64_t free_summary = 0;
    uint64_t allocated_bytes = 0;
    uint64_t quarantined_bytes = 0;
    uint64_t previous_end = 0;
    uint64_t previous_quarantine_sequence = 0;
    uint8_t occupied_seen[NTASI_AGX_HEAP_MAX_NODES];
    uint8_t quarantine_seen[NTASI_AGX_HEAP_MAX_NODES];
    uint16_t previous = NTASI_AGX_HEAP_SLOT_NONE;
    uint16_t slot = heap->occupied_head;
    uint32_t active_count = 0;
    uint32_t quarantine_count = 0;
    uint32_t occupied_count = 0;

    memset(free_words, 0, sizeof(free_words));
    memset(occupied_seen, 0, sizeof(occupied_seen));
    memset(quarantine_seen, 0, sizeof(quarantine_seen));
    for (uint32_t index = 0; index < NTASI_AGX_HEAP_MAX_NODES; index++) {
        const struct ntasi_agx_heap_node *node = &heap->nodes[index];

        check(node->generation != 0, "indexed heap keeps nonzero generations");
        check(node->state <= NTASI_AGX_HEAP_NODE_QUARANTINED,
              "indexed heap keeps valid node states");
        if (node->state == NTASI_AGX_HEAP_NODE_FREE) {
            free_words[index / 64u] |= UINT64_C(1) << (index % 64u);
            check(heap->dva_next[index] == NTASI_AGX_HEAP_SLOT_NONE &&
                      heap->dva_previous[index] == NTASI_AGX_HEAP_SLOT_NONE &&
                      heap->quarantine_next[index] ==
                          NTASI_AGX_HEAP_SLOT_NONE,
                  "free slots leave every occupied index");
            continue;
        }
        allocated_bytes += node->real_size;
        if (node->state == NTASI_AGX_HEAP_NODE_QUARANTINED) {
            quarantine_count++;
            quarantined_bytes += node->real_size;
        } else {
            active_count++;
            check(heap->quarantine_next[index] == NTASI_AGX_HEAP_SLOT_NONE,
                  "active slots stay out of quarantine FIFO");
        }
    }
    for (uint32_t word = 0; word < NTASI_AGX_HEAP_FREE_WORDS; word++)
        if (free_words[word] != 0)
            free_summary |= UINT64_C(1) << word;
    check(memcmp(free_words, heap->free_slot_words, sizeof(free_words)) == 0 &&
              free_summary == heap->free_slot_summary,
          "free-slot bitmap exactly matches node states");

    while (slot != NTASI_AGX_HEAP_SLOT_NONE) {
        const struct ntasi_agx_heap_node *node;

        check(slot < NTASI_AGX_HEAP_MAX_NODES &&
                  occupied_count < NTASI_AGX_HEAP_MAX_NODES,
              "DVA index is bounded");
        node = &heap->nodes[slot];
        check(node->state != NTASI_AGX_HEAP_NODE_FREE &&
                  occupied_seen[slot] == 0 &&
                  heap->dva_previous[slot] == previous,
              "DVA index covers each occupied slot once");
        if (occupied_count != 0)
            check(previous_end <= node->dva,
                  "DVA index is sorted and non-overlapping");
        occupied_seen[slot] = 1;
        previous_end = node->dva + node->size;
        previous = slot;
        slot = heap->dva_next[slot];
        occupied_count++;
    }
    check(previous == heap->occupied_tail &&
              occupied_count == active_count + quarantine_count,
          "DVA index head and tail cover every occupied slot");
    for (uint32_t index = 0; index < NTASI_AGX_HEAP_MAX_NODES; index++)
        check(occupied_seen[index] ==
                  (heap->nodes[index].state != NTASI_AGX_HEAP_NODE_FREE),
              "DVA membership matches node state");

    slot = heap->quarantine_head;
    previous = NTASI_AGX_HEAP_SLOT_NONE;
    occupied_count = 0;
    while (slot != NTASI_AGX_HEAP_SLOT_NONE) {
        const struct ntasi_agx_heap_node *node;

        check(slot < NTASI_AGX_HEAP_MAX_NODES &&
                  occupied_count < NTASI_AGX_HEAP_MAX_NODES,
              "quarantine FIFO is bounded");
        node = &heap->nodes[slot];
        check(node->state == NTASI_AGX_HEAP_NODE_QUARANTINED &&
                  quarantine_seen[slot] == 0 &&
                  node->quarantine_sequence > previous_quarantine_sequence,
              "quarantine FIFO preserves retirement order");
        quarantine_seen[slot] = 1;
        previous_quarantine_sequence = node->quarantine_sequence;
        previous = slot;
        slot = heap->quarantine_next[slot];
        occupied_count++;
    }
    check(previous == heap->quarantine_tail &&
              occupied_count == quarantine_count,
          "quarantine FIFO head and tail cover every retired slot");
    for (uint32_t index = 0; index < NTASI_AGX_HEAP_MAX_NODES; index++)
        check(quarantine_seen[index] ==
                  (heap->nodes[index].state ==
                   NTASI_AGX_HEAP_NODE_QUARANTINED),
              "quarantine membership matches node state");

    check(heap->active_count == active_count &&
              heap->quarantine_count == quarantine_count &&
              heap->allocated_bytes == allocated_bytes &&
              heap->quarantined_bytes == quarantined_bytes,
          "indexed heap accounting matches nodes");
}

static uint32_t random_u32(uint32_t *state)
{
    uint32_t value = *state;

    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    *state = value;
    return value;
}

static uint16_t random_slot_in_state(const struct ntasi_agx_heap *heap,
                                     uint8_t state, uint32_t *random_state)
{
    uint32_t first = random_u32(random_state) % NTASI_AGX_HEAP_MAX_NODES;

    for (uint32_t offset = 0; offset < NTASI_AGX_HEAP_MAX_NODES; offset++) {
        uint32_t slot = (first + offset) % NTASI_AGX_HEAP_MAX_NODES;

        if (heap->nodes[slot].state == state)
            return (uint16_t)slot;
    }
    return NTASI_AGX_HEAP_SLOT_NONE;
}

static void parity_reserve(struct ntasi_agx_heap *heap, uint64_t size,
                           uint64_t alignment,
                           struct ntasi_agx_heap_allocation *actual_out)
{
    struct ntasi_agx_heap_allocation expected;
    struct ntasi_agx_heap_allocation actual;
    int expected_result = reference_reserve(heap, size, alignment, &expected);
    int actual_result = ntasi_agx_heap_reserve(heap, size, alignment, &actual);

    check(actual_result == expected_result,
          "indexed reserve matches brute-force result");
    if (actual_result == NTASI_AGX_HEAP_OK) {
        check(memcmp(&actual, &expected, sizeof(actual)) == 0,
              "indexed reserve matches brute-force DVA, block, slot, and generation");
        if (actual_out != NULL)
            *actual_out = actual;
    }
}

static void run_randomized_parity(bool cpu_mapped, bool keep_garbage,
                                  uint32_t seed)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(keep_garbage);
    static const uint64_t alignments[] = {0, 0x80, 0x100, 0x400, 0x1000};
    uint32_t random_state = seed;

    config.base = UINT64_C(0x100000000);
    config.end = config.base + UINT64_C(0x1000000);
    config.block_size = 0x4000;
    config.cpu_mapped = cpu_mapped;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK,
          "initialize randomized parity heap");

    for (uint32_t iteration = 0; iteration < 12000; iteration++) {
        uint32_t operation = random_u32(&random_state) % 100u;

        if (operation < 40u) {
            uint64_t size = (random_u32(&random_state) % 0x5000u) + 1u;
            uint64_t alignment =
                alignments[random_u32(&random_state) %
                           (sizeof(alignments) / sizeof(alignments[0]))];

            parity_reserve(&heap, size, alignment, NULL);
        } else if (operation < 55u) {
            uint16_t slot = random_slot_in_state(
                &heap, NTASI_AGX_HEAP_NODE_RESERVED, &random_state);

            if (slot != NTASI_AGX_HEAP_SLOT_NONE) {
                struct ntasi_agx_heap_token token = {
                    slot, 0, heap.nodes[slot].generation};
                check(ntasi_agx_heap_publish_many(&heap, &token, 1) ==
                          NTASI_AGX_HEAP_OK,
                      "randomized publish succeeds");
            }
        } else if (operation < 68u) {
            uint16_t slot = random_slot_in_state(
                &heap, NTASI_AGX_HEAP_NODE_RESERVED, &random_state);

            if (slot != NTASI_AGX_HEAP_SLOT_NONE) {
                struct ntasi_agx_heap_token token = {
                    slot, 0, heap.nodes[slot].generation};
                check(ntasi_agx_heap_abort_many(&heap, &token, 1) ==
                          NTASI_AGX_HEAP_OK,
                      "randomized abort succeeds");
            }
        } else if (operation < 82u) {
            uint16_t slot = random_slot_in_state(
                &heap, NTASI_AGX_HEAP_NODE_PUBLISHED, &random_state);

            if (slot != NTASI_AGX_HEAP_SLOT_NONE) {
                struct ntasi_agx_heap_token token = {
                    slot, 0, heap.nodes[slot].generation};
                check(ntasi_agx_heap_retire(&heap, token) ==
                          NTASI_AGX_HEAP_OK,
                      "randomized retire succeeds");
            }
        } else if (operation < 90u) {
            uint32_t requested = random_u32(&random_state) % 9u;
            uint32_t expected = requested;

            if (expected > heap.quarantine_count)
                expected = heap.quarantine_count;
            check(ntasi_agx_heap_collect_garbage(&heap, requested) == expected,
                  "randomized collection releases exact FIFO prefix");
        } else {
            struct ntasi_agx_heap_checkpoint checkpoint;
            struct ntasi_agx_heap_token tokens[8];
            uint32_t token_count = 0;
            uint32_t reserve_count = (random_u32(&random_state) % 8u) + 1u;

            check(ntasi_agx_heap_checkpoint(&heap, &checkpoint) ==
                      NTASI_AGX_HEAP_OK,
                  "randomized transaction captures checkpoint");
            for (uint32_t index = 0; index < reserve_count; index++) {
                struct ntasi_agx_heap_allocation allocation;
                uint64_t size =
                    (random_u32(&random_state) % 0x3000u) + 1u;
                uint64_t alignment =
                    alignments[random_u32(&random_state) %
                               (sizeof(alignments) /
                                sizeof(alignments[0]))];
                struct ntasi_agx_heap_allocation expected;
                int expected_result =
                    reference_reserve(&heap, size, alignment, &expected);
                int actual_result = ntasi_agx_heap_reserve(
                    &heap, size, alignment, &allocation);

                check(actual_result == expected_result,
                      "transactional reserve matches brute-force result");
                if (actual_result != NTASI_AGX_HEAP_OK)
                    break;
                check(memcmp(&allocation, &expected, sizeof(allocation)) == 0,
                      "transactional reserve matches brute-force allocation");
                tokens[token_count++] = allocation.token;
            }
            if ((random_u32(&random_state) & 1u) != 0) {
                check(ntasi_agx_heap_rollback_to_checkpoint(
                          &heap, &checkpoint, tokens, token_count) ==
                          NTASI_AGX_HEAP_OK,
                      "randomized transaction rolls back exact token set");
            } else {
                check(ntasi_agx_heap_publish_many(&heap, tokens,
                                                  token_count) ==
                          NTASI_AGX_HEAP_OK,
                      "randomized transaction publishes exact token set");
                for (uint32_t index = 0; index < token_count; index++)
                    check(ntasi_agx_heap_retire(&heap, tokens[index]) ==
                              NTASI_AGX_HEAP_OK,
                          "randomized transaction retires published tokens");
            }
        }
        validate_indexes(&heap);
    }
}

static void test_randomized_allocator_parity(void)
{
    run_randomized_parity(true, true, UINT32_C(0x91e10da5));
    run_randomized_parity(false, false, UINT32_C(0x5a17c3e9));
}

static void test_full_index_capacity(void)
{
    static struct ntasi_agx_heap heap;
    static struct ntasi_agx_heap_token tokens[NTASI_AGX_HEAP_MAX_NODES];
    struct ntasi_agx_heap_config config = standard_config(true);
    struct ntasi_agx_heap_allocation allocation;
    struct ntasi_agx_heap_token holes[5];
    static const uint16_t hole_slots[] = {0, 63, 64, 511, NTASI_AGX_HEAP_MAX_NODES - 1u};

    check(NTASI_AGX_HEAP_MAX_NODES >= 2048u,
          "heap supports >= 2048 nodes for powered-context quarantine");
    config.end = config.base + UINT64_C(0x1000000);
    config.block_size = 0x100000;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK,
          "initialize full-capacity index heap");
    for (uint32_t slot = 0; slot < NTASI_AGX_HEAP_MAX_NODES; slot++) {
        parity_reserve(&heap, 0x80, 0, &allocation);
        check(allocation.token.slot == slot,
              "free bitmap returns exact lowest slot across every word");
        tokens[slot] = allocation.token;
    }
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &allocation) ==
              NTASI_AGX_HEAP_ERR_CAPACITY,
          "full free bitmap reports capacity");
    for (uint32_t index = 0;
         index < sizeof(hole_slots) / sizeof(hole_slots[0]); index++)
        holes[index] = tokens[hole_slots[index]];
    check(ntasi_agx_heap_abort_many(
              &heap, holes,
              (uint32_t)(sizeof(holes) / sizeof(holes[0]))) ==
              NTASI_AGX_HEAP_OK,
          "free bitmap accepts holes across summary words");
    for (uint32_t index = 0;
         index < sizeof(hole_slots) / sizeof(hole_slots[0]); index++) {
        parity_reserve(&heap, 0x80, 0, &allocation);
        check(allocation.token.slot == hole_slots[index] &&
                  allocation.token.generation == 2,
              "free bitmap reuses holes in exact legacy slot order");
        tokens[hole_slots[index]] = allocation.token;
    }
    check(ntasi_agx_heap_publish_many(&heap, tokens,
                                      NTASI_AGX_HEAP_MAX_NODES) ==
              NTASI_AGX_HEAP_OK,
          "indexed validation publishes full-capacity token set");
    for (uint32_t slot = 0; slot < NTASI_AGX_HEAP_MAX_NODES; slot++)
        check(ntasi_agx_heap_retire(&heap, tokens[slot]) ==
                  NTASI_AGX_HEAP_OK,
              "full-capacity retirement enters FIFO");
    check(ntasi_agx_heap_collect_garbage(&heap, UINT32_MAX) ==
                  NTASI_AGX_HEAP_MAX_NODES &&
              heap.active_count == 0 && heap.quarantine_count == 0 &&
              heap.free_slot_summary ==
                  ((UINT64_C(1) << NTASI_AGX_HEAP_FREE_WORDS) - 1u),
          "one flush releases the full quarantine in FIFO order");
    validate_indexes(&heap);
}

int main(void)
{
    test_growth_alignment_and_reuse();
    test_reserve_scan_census();
    test_atomic_publish_and_abort();
    test_quarantine_and_collection();
    test_block_boundaries();
    test_gpu_only_block_straddling();
    test_checkpoint_growth_rollback();
    test_checkpoint_rejects_published_transaction();
    test_large_minimum_alignment_guard();
    test_argument_guards();
    test_randomized_allocator_parity();
    test_full_index_capacity();
    printf("agx-heap: indexed allocation parity and transactional contract passed\n");
    return 0;
}
