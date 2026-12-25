/* SPDX-License-Identifier: MIT */
#include "agx_heap.h"

#include <limits.h>
#include <string.h>

static bool is_power_of_two(uint64_t value)
{
    return value != 0 && (value & (value - 1u)) == 0;
}

static bool align_up(uint64_t value, uint64_t alignment, uint64_t *out)
{
    uint64_t mask = alignment - 1u;

    if (value > UINT64_MAX - mask)
        return false;
    *out = (value + mask) & ~mask;
    return true;
}

static bool add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a > UINT64_MAX - b)
        return false;
    *out = a + b;
    return true;
}

static int node_for_token(const struct ntasi_agx_heap *heap,
                          struct ntasi_agx_heap_token token,
                          const struct ntasi_agx_heap_node **out)
{
    const struct ntasi_agx_heap_node *node;

    if (heap == NULL || token.slot >= NTASI_AGX_HEAP_MAX_NODES ||
        token.reserved != 0)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    node = &heap->nodes[token.slot];
    if (node->state == NTASI_AGX_HEAP_NODE_FREE ||
        node->generation != token.generation)
        return NTASI_AGX_HEAP_ERR_STALE;
    if (out != NULL)
        *out = node;
    return NTASI_AGX_HEAP_OK;
}

static uint32_t first_set_bit_u64(uint64_t value)
{
#if defined(__clang__) || defined(__GNUC__)
    /* All callers reject empty words. AArch64 lowers this to RBIT + CLZ. */
    return (uint32_t)__builtin_ctzll(value);
#else
    uint32_t bit = 0;

    /* value is nonzero. Six bounded branches avoid compiler-specific
     * intrinsics and replace the old 512-slot search. */
    if ((value & UINT64_C(0xffffffff)) == 0) {
        value >>= 32;
        bit += 32;
    }
    if ((value & UINT64_C(0xffff)) == 0) {
        value >>= 16;
        bit += 16;
    }
    if ((value & UINT64_C(0xff)) == 0) {
        value >>= 8;
        bit += 8;
    }
    if ((value & UINT64_C(0xf)) == 0) {
        value >>= 4;
        bit += 4;
    }
    if ((value & UINT64_C(0x3)) == 0) {
        value >>= 2;
        bit += 2;
    }
    if ((value & UINT64_C(0x1)) == 0)
        bit++;
    return bit;
#endif
}

static uint16_t lowest_free_slot(const struct ntasi_agx_heap *heap)
{
    uint64_t valid_summary =
        (UINT64_C(1) << NTASI_AGX_HEAP_FREE_WORDS) - 1u;
    uint32_t word;
    uint32_t bit;

    if (heap->free_slot_summary == 0)
        return NTASI_AGX_HEAP_SLOT_NONE;
    if ((heap->free_slot_summary & ~valid_summary) != 0)
        return NTASI_AGX_HEAP_SLOT_NONE;
    word = first_set_bit_u64(heap->free_slot_summary);
    if (heap->free_slot_words[word] == 0)
        return NTASI_AGX_HEAP_SLOT_NONE;
    bit = first_set_bit_u64(heap->free_slot_words[word]);
    return (uint16_t)(word * 64u + bit);
}

static void claim_free_slot(struct ntasi_agx_heap *heap, uint16_t slot)
{
    uint32_t word = slot / 64u;
    uint64_t mask = UINT64_C(1) << (slot % 64u);

    heap->free_slot_words[word] &= ~mask;
    if (heap->free_slot_words[word] == 0)
        heap->free_slot_summary &= ~(UINT64_C(1) << word);
}

static void release_free_slot(struct ntasi_agx_heap *heap, uint16_t slot)
{
    uint32_t word = slot / 64u;

    heap->free_slot_words[word] |= UINT64_C(1) << (slot % 64u);
    heap->free_slot_summary |= UINT64_C(1) << word;
}

static void set_gap_before_bit(struct ntasi_agx_heap *heap, uint16_t slot,
                               bool has_gap)
{
    uint32_t word = slot / 64u;
    uint64_t mask = UINT64_C(1) << (slot % 64u);

    if (has_gap) {
        heap->gap_before_words[word] |= mask;
        heap->gap_before_summary |= UINT64_C(1) << word;
    } else {
        heap->gap_before_words[word] &= ~mask;
        if (heap->gap_before_words[word] == 0)
            heap->gap_before_summary &= ~(UINT64_C(1) << word);
    }
}

static void update_gap_before(struct ntasi_agx_heap *heap, uint16_t slot)
{
    const struct ntasi_agx_heap_node *node = &heap->nodes[slot];
    uint16_t prev = heap->dva_previous[slot];
    uint64_t cursor;

    if (heap->config.cpu_mapped) {
        uint16_t b = node->block;

        if (prev != NTASI_AGX_HEAP_SLOT_NONE && heap->nodes[prev].block == b)
            cursor = heap->nodes[prev].dva + heap->nodes[prev].size;
        else
            cursor = heap->blocks[b].dva;
    } else {
        if (prev != NTASI_AGX_HEAP_SLOT_NONE)
            cursor = heap->nodes[prev].dva + heap->nodes[prev].size;
        else
            cursor = heap->config.base;
    }
    set_gap_before_bit(heap, slot, node->dva > cursor);
}

static void set_block_tail_gap_bit(struct ntasi_agx_heap *heap, uint32_t b,
                                   bool has_gap)
{
    uint32_t word = b / 64u;
    uint64_t mask = UINT64_C(1) << (b % 64u);

    if (has_gap)
        heap->block_tail_gap_words[word] |= mask;
    else
        heap->block_tail_gap_words[word] &= ~mask;
}

static void update_block_tail(struct ntasi_agx_heap *heap, uint32_t b)
{
    uint16_t last;
    uint64_t cursor;
    uint64_t block_end;

    if (!heap->config.cpu_mapped || b >= heap->block_count)
        return;
    last = heap->block_last_node[b];
    if (last != NTASI_AGX_HEAP_SLOT_NONE)
        cursor = heap->nodes[last].dva + heap->nodes[last].size;
    else
        cursor = heap->blocks[b].dva;
    block_end = heap->blocks[b].dva + heap->blocks[b].size;
    set_block_tail_gap_bit(heap, b, cursor < block_end);
}

static void occupied_insert_after(struct ntasi_agx_heap *heap, uint16_t slot,
                                  uint16_t previous)
{
    uint16_t next = previous == NTASI_AGX_HEAP_SLOT_NONE
                        ? heap->occupied_head
                        : heap->dva_next[previous];

    heap->dva_previous[slot] = previous;
    heap->dva_next[slot] = next;
    if (previous == NTASI_AGX_HEAP_SLOT_NONE)
        heap->occupied_head = slot;
    else
        heap->dva_next[previous] = slot;
    if (next == NTASI_AGX_HEAP_SLOT_NONE)
        heap->occupied_tail = slot;
    else
        heap->dva_previous[next] = slot;

    update_gap_before(heap, slot);
    if (next != NTASI_AGX_HEAP_SLOT_NONE)
        update_gap_before(heap, next);
    if (heap->config.cpu_mapped) {
        uint16_t b = heap->nodes[slot].block;

        if (next == NTASI_AGX_HEAP_SLOT_NONE || heap->nodes[next].block != b) {
            heap->block_last_node[b] = slot;
            update_block_tail(heap, b);
        }
    }
}

static void occupied_remove(struct ntasi_agx_heap *heap, uint16_t slot)
{
    uint16_t previous = heap->dva_previous[slot];
    uint16_t next = heap->dva_next[slot];
    uint16_t b = heap->nodes[slot].block;

    set_gap_before_bit(heap, slot, false);
    if (previous == NTASI_AGX_HEAP_SLOT_NONE)
        heap->occupied_head = next;
    else
        heap->dva_next[previous] = next;
    if (next == NTASI_AGX_HEAP_SLOT_NONE)
        heap->occupied_tail = previous;
    else
        heap->dva_previous[next] = previous;
    heap->dva_previous[slot] = NTASI_AGX_HEAP_SLOT_NONE;
    heap->dva_next[slot] = NTASI_AGX_HEAP_SLOT_NONE;

    if (next != NTASI_AGX_HEAP_SLOT_NONE)
        update_gap_before(heap, next);
    if (heap->config.cpu_mapped && b < heap->block_count &&
        heap->block_last_node[b] == slot) {
        heap->block_last_node[b] =
            (previous != NTASI_AGX_HEAP_SLOT_NONE &&
             heap->nodes[previous].block == b)
                ? previous
                : NTASI_AGX_HEAP_SLOT_NONE;
        update_block_tail(heap, b);
    }
}

static void node_free(struct ntasi_agx_heap *heap, uint16_t slot)
{
    struct ntasi_agx_heap_node *node = &heap->nodes[slot];
    uint32_t generation = node->generation + 1u;

    occupied_remove(heap, slot);
    if (generation == 0)
        generation = 1;
    memset(node, 0, sizeof(*node));
    node->generation = generation;
    heap->quarantine_next[slot] = NTASI_AGX_HEAP_SLOT_NONE;
    release_free_slot(heap, slot);
}

static void bump_lifecycle_epoch(struct ntasi_agx_heap *heap)
{
    heap->lifecycle_epoch++;
    if (heap->lifecycle_epoch == 0)
        heap->lifecycle_epoch = 1;
}

int ntasi_agx_heap_init(struct ntasi_agx_heap *heap,
                        const struct ntasi_agx_heap_config *config)
{
    uint32_t i;

    if (heap == NULL || config == NULL || config->base >= config->end ||
        !is_power_of_two(config->page_size) ||
        !is_power_of_two(config->min_alignment) ||
        config->block_size == 0 ||
        (config->base & (config->page_size - 1u)) != 0 ||
        (config->end & (config->page_size - 1u)) != 0)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;

    /* This object contains 128 blocks and 512 nodes.  A temporary copy makes
     * MSVC reserve roughly 27 KiB on the kernel stack for every initializer,
     * and this function is nested inside ntasi_agx_heap_set_init().  Validate
     * all inputs first, then initialize the caller-owned pool object in place.
     */
    memset(heap, 0, sizeof(*heap));
    heap->config = *config;
    if (heap->config.block_size < heap->config.min_alignment)
        heap->config.block_size = heap->config.min_alignment;
    heap->top = config->base;
    heap->next_reservation_sequence = 1;
    heap->next_quarantine_sequence = 1;
    heap->lifecycle_epoch = 1;
    heap->free_slot_summary =
        (UINT64_C(1) << NTASI_AGX_HEAP_FREE_WORDS) - 1u;
    for (i = 0; i < NTASI_AGX_HEAP_FREE_WORDS; i++)
        heap->free_slot_words[i] = UINT64_MAX;
    heap->occupied_head = NTASI_AGX_HEAP_SLOT_NONE;
    heap->occupied_tail = NTASI_AGX_HEAP_SLOT_NONE;
    heap->quarantine_head = NTASI_AGX_HEAP_SLOT_NONE;
    heap->quarantine_tail = NTASI_AGX_HEAP_SLOT_NONE;
    for (i = 0; i < NTASI_AGX_HEAP_MAX_NODES; i++) {
        heap->nodes[i].generation = 1;
        heap->dva_next[i] = NTASI_AGX_HEAP_SLOT_NONE;
        heap->dva_previous[i] = NTASI_AGX_HEAP_SLOT_NONE;
        heap->quarantine_next[i] = NTASI_AGX_HEAP_SLOT_NONE;
    }
    for (i = 0; i < NTASI_AGX_HEAP_MAX_BLOCKS; i++)
        heap->block_last_node[i] = NTASI_AGX_HEAP_SLOT_NONE;
    return NTASI_AGX_HEAP_OK;
}

static bool consider_gap(uint64_t cursor, uint64_t end, uint64_t size,
                         uint64_t alignment, uint64_t *best_waste,
                         uint64_t *best_dva, uint16_t previous,
                         uint16_t *best_previous)
{
    uint64_t candidate;
    uint64_t candidate_end;

    if (!align_up(cursor, alignment, &candidate) ||
        !add_u64(candidate, size, &candidate_end))
        return false;
    if (candidate_end <= end) {
        uint64_t waste = end - candidate_end;

        if (waste < *best_waste ||
            (waste == *best_waste && candidate < *best_dva)) {
            *best_waste = waste;
            *best_dva = candidate;
            *best_previous = previous;
        }
    }
    return true;
}

static bool find_best_gap(const struct ntasi_agx_heap *heap, uint64_t size,
                          uint64_t alignment, uint64_t *dva_out,
                          uint16_t *block_out, uint16_t *previous_out,
                          bool *index_valid_out,
                          uint64_t *node_scans_out,
                          uint64_t *gap_scans_out)
{
    uint64_t best_waste = UINT64_MAX;
    uint64_t best_dva = 0;
    uint64_t node_scans = 0;
    uint64_t gap_scans = 0;
    bool census = node_scans_out != NULL && gap_scans_out != NULL;
    uint16_t best_block = 0;
    uint16_t best_previous = NTASI_AGX_HEAP_SLOT_NONE;
    uint16_t previous = NTASI_AGX_HEAP_SLOT_NONE;
    uint16_t slot = heap->occupied_head;
    uint32_t visited = 0;
    uint32_t b;

    *index_valid_out = false;
    if (heap->block_count > NTASI_AGX_HEAP_MAX_BLOCKS ||
        (heap->gap_before_summary >> NTASI_AGX_HEAP_FREE_WORDS) != 0u)
        goto fail;
    if (heap->active_count + heap->quarantine_count > 4u) {
        uint64_t summary = heap->gap_before_summary;
        uint32_t w;

        while (summary != 0u) {
            uint32_t word_idx = first_set_bit_u64(summary);
            uint64_t bits = heap->gap_before_words[word_idx];

            summary &= summary - 1u;
            while (bits != 0u) {
                uint32_t bit = first_set_bit_u64(bits);
                uint16_t gslot = (uint16_t)(word_idx * 64u + bit);
                const struct ntasi_agx_heap_node *gnode = &heap->nodes[gslot];
                uint16_t gprev = heap->dva_previous[gslot];
                uint16_t gb = gnode->block;
                if (gnode->state == NTASI_AGX_HEAP_NODE_FREE ||
                    (heap->config.cpu_mapped && gnode->block >= heap->block_count) ||
                    (gprev == NTASI_AGX_HEAP_SLOT_NONE
                         ? heap->occupied_head != gslot
                         : gprev >= NTASI_AGX_HEAP_MAX_NODES ||
                           heap->dva_next[gprev] != gslot))
                    goto fail;
                uint64_t gcursor =
                    (gprev != NTASI_AGX_HEAP_SLOT_NONE &&
                     heap->nodes[gprev].block == gb)
                        ? (heap->nodes[gprev].dva + heap->nodes[gprev].size)
                        : heap->blocks[gb].dva;
                uint64_t old_best = best_waste;
                uint64_t old_dva = best_dva;

                bits &= bits - 1u;
                if (census) {
                    node_scans++;
                    gap_scans++;
                }
                if (!consider_gap(gcursor, gnode->dva, size, alignment,
                                  &best_waste, &best_dva, gprev,
                                  &best_previous))
                    goto fail;
                if (best_waste != old_best || best_dva != old_dva)
                    best_block = gb;
            }
        }
        for (w = 0u; w < 2u; w++) {
            uint64_t bits = heap->block_tail_gap_words[w];

            while (bits != 0u) {
                uint32_t bit = first_set_bit_u64(bits);
                uint32_t gb = w * 64u + bit;
                uint16_t last;
                uint16_t tail_prev;
                uint64_t gcursor;
                uint64_t block_end;
                uint64_t old_best = best_waste;
                uint64_t old_dva = best_dva;

                bits &= bits - 1u;
                if (gb >= heap->block_count)
                    continue;
                last = heap->block_last_node[gb];
                tail_prev = last;
                if (last != NTASI_AGX_HEAP_SLOT_NONE) {
                    if (last >= NTASI_AGX_HEAP_MAX_NODES ||
                        heap->nodes[last].state == NTASI_AGX_HEAP_NODE_FREE ||
                        heap->nodes[last].block != gb)
                        goto fail;
                    gcursor = heap->nodes[last].dva + heap->nodes[last].size;
                } else {
                    uint32_t pb = gb;

                    gcursor = heap->blocks[gb].dva;
                    while (pb > 0u) {
                        pb--;
                        if (heap->block_last_node[pb] !=
                            NTASI_AGX_HEAP_SLOT_NONE) {
                            tail_prev = heap->block_last_node[pb];
                            if (tail_prev >= NTASI_AGX_HEAP_MAX_NODES ||
                                heap->nodes[tail_prev].block != pb ||
                                heap->nodes[tail_prev].state == NTASI_AGX_HEAP_NODE_FREE)
                                goto fail;
                            break;
                        }
                    }
                }
                if (!add_u64(heap->blocks[gb].dva, heap->blocks[gb].size,
                             &block_end))
                    goto fail;
                if (census)
                    gap_scans++;
                if (!consider_gap(gcursor, block_end, size, alignment,
                                  &best_waste, &best_dva, tail_prev,
                                  &best_previous))
                    goto fail;
                if (best_waste != old_best || best_dva != old_dva)
                    best_block = (uint16_t)gb;
            }
        }
        *index_valid_out = true;
        if (best_waste == UINT64_MAX)
            goto fail;
        *dva_out = best_dva;
        *block_out = best_block;
        *previous_out = best_previous;
        if (census) {
            *node_scans_out = node_scans;
            *gap_scans_out = gap_scans;
        }
        return true;
    }
    for (b = 0; b < heap->block_count; b++) {
        uint64_t cursor = heap->blocks[b].dva;
        uint64_t block_end;

        if (!add_u64(cursor, heap->blocks[b].size, &block_end))
            return false;
        while (slot != NTASI_AGX_HEAP_SLOT_NONE) {
            const struct ntasi_agx_heap_node *node;
            uint64_t node_end;
            uint64_t old_best;

            if (slot >= NTASI_AGX_HEAP_MAX_NODES)
                goto fail;
            node = &heap->nodes[slot];
            if (node->state == NTASI_AGX_HEAP_NODE_FREE ||
                heap->dva_previous[slot] != previous || node->block < b)
                goto fail;
            if (node->block != b)
                break;
            if (visited++ >= NTASI_AGX_HEAP_MAX_NODES)
                goto fail;
            if (census) {
                node_scans++;
                gap_scans++;
            }
            old_best = best_waste;
            if (node->dva < cursor ||
                !add_u64(node->dva, node->size, &node_end) ||
                node_end > block_end ||
                !consider_gap(cursor, node->dva, size, alignment,
                              &best_waste, &best_dva, previous,
                              &best_previous))
                goto fail;
            if (best_waste < old_best)
                best_block = (uint16_t)b;
            cursor = node_end;
            previous = slot;
            slot = heap->dva_next[slot];
        }
        {
            uint64_t old_best = best_waste;

            if (census)
                gap_scans++;
            if (!consider_gap(cursor, block_end, size, alignment,
                              &best_waste, &best_dva, previous,
                              &best_previous))
                goto fail;
            if (best_waste < old_best)
                best_block = (uint16_t)b;
        }
    }

    if (slot != NTASI_AGX_HEAP_SLOT_NONE ||
        previous != heap->occupied_tail ||
        visited != heap->active_count + heap->quarantine_count)
        goto fail;
    *index_valid_out = true;
    if (best_waste == UINT64_MAX)
        goto fail;
    *dva_out = best_dva;
    *block_out = best_block;
    *previous_out = best_previous;
    if (census) {
        *node_scans_out = node_scans;
        *gap_scans_out = gap_scans;
    }
    return true;

fail:
    if (census) {
        *node_scans_out = node_scans;
        *gap_scans_out = gap_scans;
    }
    return false;
}

/* GPU-only Asahi heaps are one contiguous GPU VA range: backing-object
 * boundaries are deliberately invisible, and allocations may straddle them.
 * CPU-mapped heaps instead use find_best_gap(), whose per-block search models
 * the guard nodes needed because their CPU VAs are not contiguous. */
static bool find_best_gpu_gap(const struct ntasi_agx_heap *heap, uint64_t size,
                              uint64_t alignment, uint64_t *dva_out,
                              uint16_t *previous_out, bool *index_valid_out,
                              uint64_t *node_scans_out,
                              uint64_t *gap_scans_out)
{
    uint64_t cursor = heap->config.base;
    uint64_t best_waste = UINT64_MAX;
    uint64_t best_dva = 0;
    uint64_t node_scans = 0;
    uint64_t gap_scans = 0;
    bool census = node_scans_out != NULL && gap_scans_out != NULL;
    uint16_t best_previous = NTASI_AGX_HEAP_SLOT_NONE;
    uint16_t previous = NTASI_AGX_HEAP_SLOT_NONE;
    uint16_t slot = heap->occupied_head;
    uint32_t visited = 0;

    *index_valid_out = false;
    if (heap->block_count > NTASI_AGX_HEAP_MAX_BLOCKS ||
        (heap->gap_before_summary >> NTASI_AGX_HEAP_FREE_WORDS) != 0u)
        goto fail;
    if (heap->active_count + heap->quarantine_count > 4u) {
        uint64_t summary = heap->gap_before_summary;
        uint16_t tail = heap->occupied_tail;
        if (tail >= NTASI_AGX_HEAP_MAX_NODES ||
            heap->nodes[tail].state == NTASI_AGX_HEAP_NODE_FREE ||
            heap->dva_next[tail] != NTASI_AGX_HEAP_SLOT_NONE)
            goto fail;
        uint64_t tail_cursor =
            tail != NTASI_AGX_HEAP_SLOT_NONE
                ? (heap->nodes[tail].dva + heap->nodes[tail].size)
                : heap->config.base;

        while (summary != 0u) {
            uint32_t word_idx = first_set_bit_u64(summary);
            uint64_t bits = heap->gap_before_words[word_idx];

            summary &= summary - 1u;
            while (bits != 0u) {
                uint32_t bit = first_set_bit_u64(bits);
                uint16_t gslot = (uint16_t)(word_idx * 64u + bit);
                const struct ntasi_agx_heap_node *gnode = &heap->nodes[gslot];
                uint16_t gprev = heap->dva_previous[gslot];
                if (gnode->state == NTASI_AGX_HEAP_NODE_FREE ||
                    (heap->config.cpu_mapped && gnode->block >= heap->block_count) ||
                    (gprev == NTASI_AGX_HEAP_SLOT_NONE
                         ? heap->occupied_head != gslot
                         : gprev >= NTASI_AGX_HEAP_MAX_NODES ||
                           heap->dva_next[gprev] != gslot))
                    goto fail;
                uint64_t gcursor =
                    gprev != NTASI_AGX_HEAP_SLOT_NONE
                        ? (heap->nodes[gprev].dva + heap->nodes[gprev].size)
                        : heap->config.base;

                bits &= bits - 1u;
                if (census) {
                    node_scans++;
                    gap_scans++;
                }
                if (!consider_gap(gcursor, gnode->dva, size, alignment,
                                  &best_waste, &best_dva, gprev,
                                  &best_previous))
                    goto fail;
            }
        }
        if (census)
            gap_scans++;
        if (!consider_gap(tail_cursor, heap->config.end, size, alignment,
                          &best_waste, &best_dva, tail, &best_previous) ||
            best_waste == UINT64_MAX)
            goto fail;
        *index_valid_out = true;
        *dva_out = best_dva;
        *previous_out = best_previous;
        if (census) {
            *node_scans_out = node_scans;
            *gap_scans_out = gap_scans;
        }
        return true;
    }
    while (slot != NTASI_AGX_HEAP_SLOT_NONE) {
        const struct ntasi_agx_heap_node *node;
        uint64_t node_end;

        if (slot >= NTASI_AGX_HEAP_MAX_NODES ||
            visited++ >= NTASI_AGX_HEAP_MAX_NODES)
            goto fail;
        node = &heap->nodes[slot];
        if (node->state == NTASI_AGX_HEAP_NODE_FREE ||
            heap->dva_previous[slot] != previous || node->dva < cursor ||
            !add_u64(node->dva, node->size, &node_end) ||
            node_end > heap->config.end)
            goto fail;
        if (census) {
            node_scans++;
            gap_scans++;
        }
        if (!consider_gap(cursor, node->dva, size, alignment, &best_waste,
                          &best_dva, previous, &best_previous))
            goto fail;
        cursor = node_end;
        previous = slot;
        slot = heap->dva_next[slot];
    }

    if (previous != heap->occupied_tail ||
        visited != heap->active_count + heap->quarantine_count)
        goto fail;
    *index_valid_out = true;
    if (census)
        gap_scans++;
    if (!consider_gap(cursor, heap->config.end, size, alignment, &best_waste,
                      &best_dva, previous, &best_previous) ||
        best_waste == UINT64_MAX)
        goto fail;
    *dva_out = best_dva;
    *previous_out = best_previous;
    if (census) {
        *node_scans_out = node_scans;
        *gap_scans_out = gap_scans;
    }
    return true;

fail:
    if (census) {
        *node_scans_out = node_scans;
        *gap_scans_out = gap_scans;
    }
    return false;
}

static uint16_t block_for_dva(const struct ntasi_agx_heap *heap, uint64_t dva)
{
    uint32_t first = 0;
    uint32_t count = heap->block_count;

    while (count != 0) {
        uint32_t step = count / 2u;
        uint32_t index = first + step;
        uint64_t end = heap->blocks[index].dva + heap->blocks[index].size;

        if (dva < heap->blocks[index].dva) {
            count = step;
        } else if (dva >= end) {
            first = index + 1u;
            count -= step + 1u;
        } else {
            return (uint16_t)index;
        }
    }
    return (uint16_t)heap->block_count;
}

int ntasi_agx_heap_reserve(struct ntasi_agx_heap *heap, uint64_t size,
                           uint64_t alignment,
                           struct ntasi_agx_heap_allocation *out)
{
    struct ntasi_agx_heap_allocation allocation;
    struct ntasi_agx_heap_node *node;
    uint64_t use_alignment;
    uint64_t reserved_size;
    uint64_t dva;
    uint64_t node_scans = 0;
    uint64_t gap_scans = 0;
    uint16_t block;
    uint16_t previous;
    uint16_t slot;
    bool index_valid;
    bool needs_growth;

    if (heap == NULL || out == NULL || size == 0)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    if (heap->reserve_census)
        heap->reserve_calls++;
    if (heap->next_reservation_sequence == UINT64_MAX)
        return NTASI_AGX_HEAP_ERR_CAPACITY;
    use_alignment = alignment == 0 ? heap->config.min_alignment : alignment;
    if (!is_power_of_two(use_alignment))
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    if (use_alignment < heap->config.min_alignment)
        use_alignment = heap->config.min_alignment;
    if (!align_up(size, use_alignment, &reserved_size))
        return NTASI_AGX_HEAP_ERR_RANGE;

    slot = lowest_free_slot(heap);
    if (slot == NTASI_AGX_HEAP_SLOT_NONE ||
        heap->nodes[slot].state != NTASI_AGX_HEAP_NODE_FREE) {
        if (heap->reserve_census)
            heap->reserve_free_slot_scans++;
        if (heap->active_count + heap->quarantine_count ==
            NTASI_AGX_HEAP_MAX_NODES)
            return NTASI_AGX_HEAP_ERR_CAPACITY;
        return NTASI_AGX_HEAP_ERR_STATE;
    }
    if (heap->reserve_census)
        heap->reserve_free_slot_scans++;

    if (!heap->config.cpu_mapped) {
        uint64_t allocation_end;

        if (!find_best_gpu_gap(heap, reserved_size, use_alignment, &dva,
                               &previous, &index_valid,
                               heap->reserve_census ? &node_scans : NULL,
                               heap->reserve_census ? &gap_scans : NULL)) {
            if (heap->reserve_census) {
                heap->reserve_node_scans += node_scans;
                heap->reserve_gap_scans += gap_scans;
            }
            return index_valid ? NTASI_AGX_HEAP_ERR_CAPACITY
                               : NTASI_AGX_HEAP_ERR_STATE;
        }
        if (!add_u64(dva, reserved_size, &allocation_end))
            goto reserve_capacity;
        block = block_for_dva(heap, dva);
        needs_growth = allocation_end > heap->top;
    } else if (!find_best_gap(heap, reserved_size, use_alignment, &dva,
                              &block, &previous, &index_valid,
                              heap->reserve_census ? &node_scans : NULL,
                              heap->reserve_census ? &gap_scans : NULL)) {
        if (!index_valid) {
            if (heap->reserve_census) {
                heap->reserve_node_scans += node_scans;
                heap->reserve_gap_scans += gap_scans;
            }
            return NTASI_AGX_HEAP_ERR_STATE;
        }
        if (!align_up(heap->top, use_alignment, &dva))
            goto reserve_capacity;
        block = (uint16_t)heap->block_count;
        previous = heap->occupied_tail;
        needs_growth = true;
    } else {
        needs_growth = false;
    }
    if (heap->reserve_census) {
        heap->reserve_node_scans += node_scans;
        heap->reserve_gap_scans += gap_scans;
    }

    if (needs_growth) {
        uint64_t candidate = dva;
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
            !add_u64(candidate, reserved_size, &candidate_end) ||
            (heap->config.cpu_mapped && candidate < heap->top) ||
            candidate_end > heap->config.end)
            return NTASI_AGX_HEAP_ERR_CAPACITY;
        required = candidate_end - heap->top;
        if (required < heap->config.block_size)
            required = heap->config.block_size;
        if (!align_up(required, heap->config.page_size, &mapped_size) ||
            !add_u64(heap->top, mapped_size, &mapped_end) ||
            !add_u64(mapped_end, guard, &new_top) ||
            new_top > heap->config.end)
            return NTASI_AGX_HEAP_ERR_CAPACITY;

        heap->blocks[heap->block_count].dva = heap->top;
        heap->blocks[heap->block_count].size = mapped_size;
        heap->block_last_node[heap->block_count] = NTASI_AGX_HEAP_SLOT_NONE;
        heap->block_count++;
        heap->top = new_top;
        update_block_tail(heap, heap->block_count - 1u);
    }

    claim_free_slot(heap, slot);
    node = &heap->nodes[slot];
    node->dva = dva;
    node->size = reserved_size;
    node->real_size = size;
    node->reservation_sequence = heap->next_reservation_sequence++;
    node->quarantine_sequence = 0;
    node->block = block;
    node->state = NTASI_AGX_HEAP_NODE_RESERVED;
    occupied_insert_after(heap, slot, previous);
    heap->allocated_bytes += size;
    heap->active_count++;

    memset(&allocation, 0, sizeof(allocation));
    allocation.token.slot = (uint16_t)slot;
    allocation.token.generation = node->generation;
    allocation.dva = dva;
    allocation.size = reserved_size;
    allocation.real_size = size;
    allocation.block = block;
    *out = allocation;
    return NTASI_AGX_HEAP_OK;

reserve_capacity:
    if (heap->reserve_census) {
        heap->reserve_node_scans += node_scans;
        heap->reserve_gap_scans += gap_scans;
    }
    return NTASI_AGX_HEAP_ERR_CAPACITY;
}

int ntasi_agx_heap_checkpoint(
    const struct ntasi_agx_heap *heap,
    struct ntasi_agx_heap_checkpoint *out)
{
    struct ntasi_agx_heap_checkpoint checkpoint;

    if (heap == NULL || out == NULL)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    memset(&checkpoint, 0, sizeof(checkpoint));
    checkpoint.top = heap->top;
    checkpoint.reservation_sequence = heap->next_reservation_sequence;
    checkpoint.lifecycle_epoch = heap->lifecycle_epoch;
    checkpoint.block_count = heap->block_count;
    *out = checkpoint;
    return NTASI_AGX_HEAP_OK;
}

static int validate_token_set_indexed(
    const struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count,
    uint8_t required_state,
    uint64_t slots[NTASI_AGX_HEAP_FREE_WORDS])
{
    uint32_t i;
    uint64_t local_slots[NTASI_AGX_HEAP_FREE_WORDS];
    uint64_t *seen = slots == NULL ? local_slots : slots;

    if (heap == NULL || (count != 0 && tokens == NULL) ||
        count > NTASI_AGX_HEAP_MAX_NODES)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    memset(seen, 0, NTASI_AGX_HEAP_FREE_WORDS * sizeof(seen[0]));
    for (i = 0; i < count; i++) {
        const struct ntasi_agx_heap_node *node;
        uint32_t word;
        uint64_t mask;
        int rc = node_for_token(heap, tokens[i], &node);

        if (rc != NTASI_AGX_HEAP_OK)
            return rc;
        if (node->state != required_state)
            return NTASI_AGX_HEAP_ERR_STATE;
        word = tokens[i].slot / 64u;
        mask = UINT64_C(1) << (tokens[i].slot % 64u);
        if ((seen[word] & mask) != 0)
            return NTASI_AGX_HEAP_ERR_ARGUMENT;
        seen[word] |= mask;
    }
    return NTASI_AGX_HEAP_OK;
}

static int validate_token_set(const struct ntasi_agx_heap *heap,
                              const struct ntasi_agx_heap_token *tokens,
                              uint32_t count, uint8_t required_state)
{
    return validate_token_set_indexed(heap, tokens, count, required_state,
                                      NULL);
}

int ntasi_agx_heap_validate_tokens(
    const struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count,
    enum ntasi_agx_heap_node_state required_state)
{
    if (required_state != NTASI_AGX_HEAP_NODE_RESERVED &&
        required_state != NTASI_AGX_HEAP_NODE_PUBLISHED &&
        required_state != NTASI_AGX_HEAP_NODE_QUARANTINED)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    return validate_token_set(heap, tokens, count, (uint8_t)required_state);
}

int ntasi_agx_heap_publish_many(
    struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count)
{
    uint32_t i;
    int rc = validate_token_set(heap, tokens, count,
                                NTASI_AGX_HEAP_NODE_RESERVED);

    if (rc != NTASI_AGX_HEAP_OK)
        return rc;
    for (i = 0; i < count; i++)
        heap->nodes[tokens[i].slot].state = NTASI_AGX_HEAP_NODE_PUBLISHED;
    if (count != 0)
        bump_lifecycle_epoch(heap);
    return NTASI_AGX_HEAP_OK;
}

int ntasi_agx_heap_abort_many(
    struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count)
{
    uint32_t i;
    int rc = validate_token_set(heap, tokens, count,
                                NTASI_AGX_HEAP_NODE_RESERVED);

    if (rc != NTASI_AGX_HEAP_OK)
        return rc;
    for (i = 0; i < count; i++) {
        struct ntasi_agx_heap_node *node = &heap->nodes[tokens[i].slot];

        heap->allocated_bytes -= node->real_size;
        heap->active_count--;
        node_free(heap, tokens[i].slot);
    }
    if (count != 0)
        bump_lifecycle_epoch(heap);
    return NTASI_AGX_HEAP_OK;
}

int ntasi_agx_heap_discard_published_unobserved_many(
    struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count)
{
    uint32_t i;
    int rc = validate_token_set(heap, tokens, count,
                                NTASI_AGX_HEAP_NODE_PUBLISHED);

    if (rc != NTASI_AGX_HEAP_OK)
        return rc;
    for (i = 0; i < count; i++) {
        struct ntasi_agx_heap_node *node = &heap->nodes[tokens[i].slot];

        heap->allocated_bytes -= node->real_size;
        heap->active_count--;
        node_free(heap, tokens[i].slot);
    }
    if (count != 0)
        bump_lifecycle_epoch(heap);
    return NTASI_AGX_HEAP_OK;
}

static bool checkpoint_top_is_valid(
    const struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_checkpoint *checkpoint)
{
    uint64_t expected;
    uint64_t guard = 0;

    if (checkpoint->block_count == 0)
        return checkpoint->top == heap->config.base;
    expected = heap->blocks[checkpoint->block_count - 1u].dva;
    if (!add_u64(expected,
                 heap->blocks[checkpoint->block_count - 1u].size,
                 &expected))
        return false;
    if (heap->config.cpu_mapped) {
        guard = heap->config.page_size;
        if (guard < heap->config.min_alignment)
            guard = heap->config.min_alignment;
    }
    return add_u64(expected, guard, &expected) &&
           expected == checkpoint->top;
}

int ntasi_agx_heap_validate_rollback(
    const struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_checkpoint *checkpoint,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count)
{
    uint64_t token_slots[NTASI_AGX_HEAP_FREE_WORDS];
    uint32_t i;
    int rc;

    if (heap == NULL || checkpoint == NULL || checkpoint->reserved != 0 ||
        checkpoint->block_count > heap->block_count ||
        checkpoint->top < heap->config.base || checkpoint->top > heap->top ||
        checkpoint->reservation_sequence == 0 ||
        checkpoint->reservation_sequence > heap->next_reservation_sequence ||
        checkpoint->lifecycle_epoch != heap->lifecycle_epoch ||
        !checkpoint_top_is_valid(heap, checkpoint))
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    rc = validate_token_set_indexed(heap, tokens, count,
                                    NTASI_AGX_HEAP_NODE_RESERVED,
                                    token_slots);
    if (rc != NTASI_AGX_HEAP_OK)
        return rc;

    for (i = 0; i < count; i++) {
        const struct ntasi_agx_heap_node *node = &heap->nodes[tokens[i].slot];

        if (node->reservation_sequence < checkpoint->reservation_sequence)
            return NTASI_AGX_HEAP_ERR_STATE;
    }
    for (i = 0; i < NTASI_AGX_HEAP_MAX_NODES; i++) {
        const struct ntasi_agx_heap_node *node = &heap->nodes[i];
        uint64_t mask;

        if (node->state == NTASI_AGX_HEAP_NODE_FREE ||
            node->reservation_sequence < checkpoint->reservation_sequence)
            continue;
        if (node->state != NTASI_AGX_HEAP_NODE_RESERVED)
            return NTASI_AGX_HEAP_ERR_STATE;
        mask = UINT64_C(1) << (i % 64u);
        if ((token_slots[i / 64u] & mask) == 0)
            return NTASI_AGX_HEAP_ERR_STATE;
    }
    return NTASI_AGX_HEAP_OK;
}

int ntasi_agx_heap_rollback_to_checkpoint(
    struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_checkpoint *checkpoint,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count)
{
    uint32_t i;
    int rc = ntasi_agx_heap_validate_rollback(heap, checkpoint, tokens, count);

    if (rc != NTASI_AGX_HEAP_OK)
        return rc;
    for (i = 0; i < count; i++) {
        struct ntasi_agx_heap_node *node = &heap->nodes[tokens[i].slot];

        heap->allocated_bytes -= node->real_size;
        heap->active_count--;
        node_free(heap, tokens[i].slot);
    }
    for (i = checkpoint->block_count; i < heap->block_count; i++) {
        heap->block_last_node[i] = NTASI_AGX_HEAP_SLOT_NONE;
        set_block_tail_gap_bit(heap, i, false);
    }
    memset(&heap->blocks[checkpoint->block_count], 0,
           (heap->block_count - checkpoint->block_count) *
               sizeof(heap->blocks[0]));
    heap->block_count = checkpoint->block_count;
    heap->top = checkpoint->top;
    heap->next_reservation_sequence = checkpoint->reservation_sequence;
    bump_lifecycle_epoch(heap);
    return NTASI_AGX_HEAP_OK;
}

static void renumber_quarantine(struct ntasi_agx_heap *heap)
{
    uint64_t new_sequence = 1;
    uint16_t slot = heap->quarantine_head;
    uint32_t visited = 0;

    while (slot != NTASI_AGX_HEAP_SLOT_NONE &&
           visited++ < NTASI_AGX_HEAP_MAX_NODES) {
        heap->nodes[slot].quarantine_sequence = new_sequence++;
        slot = heap->quarantine_next[slot];
    }
    heap->next_quarantine_sequence = new_sequence;
}

int ntasi_agx_heap_retire(struct ntasi_agx_heap *heap,
                          struct ntasi_agx_heap_token token)
{
    struct ntasi_agx_heap_node *node;
    int rc;

    if (heap == NULL)
        return NTASI_AGX_HEAP_ERR_ARGUMENT;
    rc = node_for_token(heap, token, NULL);
    if (rc != NTASI_AGX_HEAP_OK)
        return rc;
    node = &heap->nodes[token.slot];
    if (node->state != NTASI_AGX_HEAP_NODE_PUBLISHED)
        return NTASI_AGX_HEAP_ERR_STATE;

    heap->active_count--;
    if (heap->config.keep_garbage) {
        if (heap->next_quarantine_sequence == UINT64_MAX)
            renumber_quarantine(heap);
        node->state = NTASI_AGX_HEAP_NODE_QUARANTINED;
        node->quarantine_sequence = heap->next_quarantine_sequence++;
        heap->quarantine_next[token.slot] = NTASI_AGX_HEAP_SLOT_NONE;
        if (heap->quarantine_tail == NTASI_AGX_HEAP_SLOT_NONE)
            heap->quarantine_head = token.slot;
        else
            heap->quarantine_next[heap->quarantine_tail] = token.slot;
        heap->quarantine_tail = token.slot;
        heap->quarantine_count++;
        heap->quarantined_bytes += node->real_size;
    } else {
        heap->allocated_bytes -= node->real_size;
        node_free(heap, token.slot);
    }
    bump_lifecycle_epoch(heap);
    return NTASI_AGX_HEAP_OK;
}

uint32_t ntasi_agx_heap_collect_garbage(struct ntasi_agx_heap *heap,
                                        uint32_t count)
{
    uint32_t collected = 0;

    if (heap == NULL)
        return 0;
    while (collected < count && heap->quarantine_count != 0) {
        uint16_t oldest_slot = heap->quarantine_head;

        if (oldest_slot == NTASI_AGX_HEAP_SLOT_NONE ||
            oldest_slot >= NTASI_AGX_HEAP_MAX_NODES ||
            heap->nodes[oldest_slot].state !=
                NTASI_AGX_HEAP_NODE_QUARANTINED)
            break;
        heap->quarantine_head = heap->quarantine_next[oldest_slot];
        if (heap->quarantine_head == NTASI_AGX_HEAP_SLOT_NONE)
            heap->quarantine_tail = NTASI_AGX_HEAP_SLOT_NONE;
        heap->quarantine_next[oldest_slot] = NTASI_AGX_HEAP_SLOT_NONE;
        heap->allocated_bytes -= heap->nodes[oldest_slot].real_size;
        heap->quarantined_bytes -= heap->nodes[oldest_slot].real_size;
        heap->quarantine_count--;
        node_free(heap, oldest_slot);
        collected++;
    }
    if (collected != 0)
        bump_lifecycle_epoch(heap);
    return collected;
}

int ntasi_agx_heap_lookup(const struct ntasi_agx_heap *heap,
                          struct ntasi_agx_heap_token token,
                          struct ntasi_agx_heap_allocation *out,
                          enum ntasi_agx_heap_node_state *state_out)
{
    const struct ntasi_agx_heap_node *node;
    int rc = node_for_token(heap, token, &node);

    if (rc != NTASI_AGX_HEAP_OK)
        return rc;
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->token = token;
        out->dva = node->dva;
        out->size = node->size;
        out->real_size = node->real_size;
        out->block = node->block;
    }
    if (state_out != NULL)
        *state_out = (enum ntasi_agx_heap_node_state)node->state;
    return NTASI_AGX_HEAP_OK;
}
