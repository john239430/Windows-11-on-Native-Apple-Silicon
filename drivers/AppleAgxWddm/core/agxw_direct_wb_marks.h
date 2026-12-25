/* SPDX-License-Identifier: MIT */
#ifndef AGXW_DIRECT_WB_MARKS_H
#define AGXW_DIRECT_WB_MARKS_H
/*
 * Portable bitset & range-cache admission helpers for direct (non-shadowed)
 * CPU-writeback UAT leaf marks. WDK-free so both the kernel paging/CDD paths
 * and AgxwPagingTests execute the exact same overlap-safe copy and cache
 * exclusion logic.
 */
#include <stdint.h>
#include <string.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_DIRECT_WB_MARK_ENTRIES 2048u
#define AGXW_DIRECT_WB_MARK_WORDS   32u
#define AGXW_DIRECT_RANGE_CACHE_SETS 512u
#define AGXW_DIRECT_RANGE_CACHE_WAYS 2u

struct agxw_direct_wb_marks {
    uint32_t count;
    uint64_t words[AGXW_DIRECT_WB_MARK_WORDS];
};

static inline void agxw_direct_wb_marks_reset(struct agxw_direct_wb_marks *m)
{
    if (m == NULL)
        return;
    m->count = 0u;
    memset(m->words, 0, sizeof(m->words));
}

static inline int agxw_direct_wb_mark_test(const struct agxw_direct_wb_marks *m,
                                           uint32_t index)
{
    if (m == NULL || m->count == 0u || index >= AGXW_DIRECT_WB_MARK_ENTRIES)
        return 0;
    return (m->words[index >> 6] & (UINT64_C(1) << (index & 63u))) != 0u ? 1 : 0;
}

static inline void agxw_direct_wb_mark_set(struct agxw_direct_wb_marks *m,
                                           uint32_t index)
{
    const uint64_t bit = UINT64_C(1) << (index & 63u);

    if (m == NULL || index >= AGXW_DIRECT_WB_MARK_ENTRIES ||
        (m->words[index >> 6] & bit) != 0u)
        return;
    m->words[index >> 6] |= bit;
    m->count++;
}

static inline void agxw_direct_wb_mark_clear(struct agxw_direct_wb_marks *m,
                                             uint32_t index)
{
    const uint64_t bit = UINT64_C(1) << (index & 63u);

    if (m == NULL || m->count == 0u || index >= AGXW_DIRECT_WB_MARK_ENTRIES ||
        (m->words[index >> 6] & bit) == 0u)
        return;
    m->words[index >> 6] &= ~bit;
    m->count--;
}

/*
 * Stage `count` source marks starting at `first_source` into `staged_words`
 * BEFORE mutating `destination`, so overlapping copies within one leaf twin
 * (source == destination) never lose a source mark that was overwritten earlier
 * in the loop. Returns 1 if at least one mark in the copied span was set.
 */
static inline int agxw_direct_wb_marks_stage_copy(
    const struct agxw_direct_wb_marks *source,
    uint32_t first_source,
    uint32_t count,
    uint64_t staged_words[AGXW_DIRECT_WB_MARK_WORDS])
{
    uint32_t i;
    int any = 0;

    if (source == NULL || source->count == 0u || count == 0u)
        return 0;
    if (count > AGXW_DIRECT_WB_MARK_ENTRIES ||
        first_source > AGXW_DIRECT_WB_MARK_ENTRIES - count)
        return 0;
    memset(staged_words, 0, AGXW_DIRECT_WB_MARK_WORDS * sizeof(uint64_t));
    for (i = 0u; i < count; i++) {
        if (agxw_direct_wb_mark_test(source, first_source + i)) {
            staged_words[i >> 6] |= (UINT64_C(1) << (i & 63u));
            any = 1;
        }
    }
    return any;
}

static inline int agxw_direct_wb_marks_staged_test(
    const uint64_t staged_words[AGXW_DIRECT_WB_MARK_WORDS],
    int staged_any,
    uint32_t offset)
{
    if (!staged_any || offset >= AGXW_DIRECT_WB_MARK_ENTRIES)
        return 0;
    return (staged_words[offset >> 6] & (UINT64_C(1) << (offset & 63u))) != 0u ? 1 : 0;
}

static inline void agxw_direct_wb_marks_apply_staged_entry(
    struct agxw_direct_wb_marks *destination,
    uint32_t dst_index,
    int new_valid_entry,
    const uint64_t staged_words[AGXW_DIRECT_WB_MARK_WORDS],
    int staged_any,
    uint32_t offset)
{
    if (new_valid_entry &&
        agxw_direct_wb_marks_staged_test(staged_words, staged_any, offset)) {
        agxw_direct_wb_mark_set(destination, dst_index);
    } else {
        agxw_direct_wb_mark_clear(destination, dst_index);
    }
}

struct agxw_direct_range_cache_slot {
    uint64_t StartVa;
    uint64_t EndVa;
    uint32_t Epoch;
    uint8_t Writable;
};

static inline uint32_t agxw_direct_range_cache_set(uint64_t start_va)
{
    return (uint32_t)(((start_va >> 14) ^ (start_va >> 23)) &
                      (AGXW_DIRECT_RANGE_CACHE_SETS - 1u));
}

static inline int agxw_direct_range_cache_lookup(
    const struct agxw_direct_range_cache_slot cache[AGXW_DIRECT_RANGE_CACHE_SETS]
                                                   [AGXW_DIRECT_RANGE_CACHE_WAYS],
    uint32_t epoch,
    uint64_t start_va,
    uint64_t end_va,
    int require_writable)
{
    uint32_t set;
    uint32_t w;

    if (end_va <= start_va)
        return 0;
    set = agxw_direct_range_cache_set(start_va);
    for (w = 0u; w < AGXW_DIRECT_RANGE_CACHE_WAYS; w++) {
        const struct agxw_direct_range_cache_slot *slot = &cache[set][w];
        if (slot->Epoch == epoch &&
            (!require_writable || slot->Writable != 0u) &&
            start_va >= slot->StartVa &&
            end_va <= slot->EndVa)
            return 1;
    }
    return 0;
}

/*
 * Admit [start_va, end_va) into DirectReadRangeCache ONLY when the range
 * touched zero shadow/primary leaves AND zero direct-WB-marked leaves — for
 * both read ranges and write ranges. Caching a write range that touches a
 * direct-WB page would cause a subsequent read of that VA to hit the cache and
 * skip the EL1 DC CVAC clean.
 */
static inline void agxw_direct_range_cache_maybe_insert(
    struct agxw_direct_range_cache_slot cache[AGXW_DIRECT_RANGE_CACHE_SETS]
                                             [AGXW_DIRECT_RANGE_CACHE_WAYS],
    uint32_t *victim,
    uint32_t epoch,
    uint64_t start_va,
    uint64_t end_va,
    int is_write,
    int range_hit_shadow,
    int range_hit_direct_wb)
{
    uint32_t set;
    uint32_t way = AGXW_DIRECT_RANGE_CACHE_WAYS;
    uint32_t w;

    if (range_hit_shadow || range_hit_direct_wb || end_va <= start_va)
        return;
    set = agxw_direct_range_cache_set(start_va);
    for (w = 0u; w < AGXW_DIRECT_RANGE_CACHE_WAYS; w++) {
        if (cache[set][w].Epoch == epoch &&
            cache[set][w].StartVa == start_va &&
            cache[set][w].EndVa == end_va) {
            way = w;
            break;
        }
    }
    if (way >= AGXW_DIRECT_RANGE_CACHE_WAYS) {
        for (w = 0u; w < AGXW_DIRECT_RANGE_CACHE_WAYS; w++) {
            if (cache[set][w].Epoch != epoch) {
                way = w;
                break;
            }
        }
    }
    if (way >= AGXW_DIRECT_RANGE_CACHE_WAYS) {
        way = (*victim) & 1u;
        (*victim)++;
    }
    cache[set][way].StartVa = start_va;
    cache[set][way].EndVa = end_va;
    cache[set][way].Epoch = epoch;
    cache[set][way].Writable = is_write ? 1u : 0u;
}

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_DIRECT_WB_MARKS_H */
