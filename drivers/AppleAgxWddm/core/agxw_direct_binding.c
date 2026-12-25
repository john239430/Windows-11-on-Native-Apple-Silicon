/* SPDX-License-Identifier: MIT */

#include "agxw_direct_binding.h"

#include <string.h>

#define AGXW_DIRECT_SLOT_EMPTY 0u
#define AGXW_DIRECT_SLOT_LIVE 1u
#define AGXW_DIRECT_SLOT_TOMBSTONE 2u

static int agxw_wc_binding_certificate_key_valid(
    const struct agxw_wc_binding_certificate_key *key)
{
    return key != NULL && key->vm_identity != (uintptr_t)0u &&
           key->mapping_generation != 0u &&
           key->process_cookie != (uintptr_t)0u &&
           key->process_generation != 0u &&
           key->binding_mutation_generation != 0u && key->vm_id != 0u &&
           key->pfn_conflict_generation != 0u && key->reserved == 0u;
}

int agxw_wc_binding_certificate_key_match(
    const struct agxw_wc_binding_certificate_key *cached_key,
    const struct agxw_wc_binding_certificate_key *requested_key,
    enum agxw_wc_binding_certificate_match *miss_reason)
{
    int reason;

    if (miss_reason != NULL)
        *miss_reason = AGXW_WC_CERTIFICATE_INVALID;
    if (requested_key == NULL || miss_reason == NULL)
        return AGXW_WC_CERTIFICATE_INVALID;
    if (cached_key == NULL) {
        *miss_reason = AGXW_WC_CERTIFICATE_COLD;
        return AGXW_WC_CERTIFICATE_COLD;
    }
    if (!agxw_wc_binding_certificate_key_valid(cached_key) ||
        !agxw_wc_binding_certificate_key_valid(requested_key))
        return AGXW_WC_CERTIFICATE_INVALID;
    if (cached_key->vm_identity != requested_key->vm_identity ||
        cached_key->mapping_generation != requested_key->mapping_generation ||
        cached_key->vm_id != requested_key->vm_id)
        reason = AGXW_WC_CERTIFICATE_UAT_CHANGED;
    else if (cached_key->process_cookie != requested_key->process_cookie ||
             cached_key->process_generation !=
                 requested_key->process_generation)
        reason = AGXW_WC_CERTIFICATE_PROCESS_CHANGED;
    else if (cached_key->binding_mutation_generation !=
                 requested_key->binding_mutation_generation ||
             cached_key->pfn_conflict_generation !=
                 requested_key->pfn_conflict_generation)
        reason = AGXW_WC_CERTIFICATE_BINDING_CHANGED;
    else
        reason = AGXW_WC_CERTIFICATE_MATCH;
    *miss_reason = (enum agxw_wc_binding_certificate_match)reason;
    return reason;
}

int agxw_read_range_certificate_key_match(
    const struct agxw_read_range_certificate_key *cached_key,
    const struct agxw_read_range_certificate_key *requested_key,
    enum agxw_read_range_certificate_match *miss_reason)
{
    enum agxw_wc_binding_certificate_match binding_reason;
    int binding_match;
    int reason;

    if (miss_reason != NULL)
        *miss_reason = AGXW_READ_RANGE_CERTIFICATE_INVALID;
    if (requested_key == NULL || miss_reason == NULL)
        return AGXW_READ_RANGE_CERTIFICATE_INVALID;
    if (requested_key->ttbat_physical == 0u ||
        requested_key->root_physical_address == 0u)
        return AGXW_READ_RANGE_CERTIFICATE_INVALID;
    if (cached_key == NULL) {
        *miss_reason = AGXW_READ_RANGE_CERTIFICATE_COLD;
        return AGXW_READ_RANGE_CERTIFICATE_COLD;
    }
    if (cached_key->ttbat_physical == 0u ||
        cached_key->root_physical_address == 0u)
        return AGXW_READ_RANGE_CERTIFICATE_INVALID;
    binding_match = agxw_wc_binding_certificate_key_match(
        &cached_key->binding, &requested_key->binding, &binding_reason);
    switch (binding_match) {
    case AGXW_WC_CERTIFICATE_MATCH:
        /* The shadow map is the one authority the binding key does not
         * carry: a page that BECOMES a shadow owner must retire every
         * certified range even when no PTE or binding of this VM moved. */
        if (cached_key->ttbat_physical !=
                requested_key->ttbat_physical ||
            cached_key->root_physical_address !=
                requested_key->root_physical_address) {
            reason = AGXW_READ_RANGE_CERTIFICATE_UAT_CHANGED;
        } else {
            reason = cached_key->shadow_lookup_generation ==
                             requested_key->shadow_lookup_generation
                         ? AGXW_READ_RANGE_CERTIFICATE_MATCH
                         : AGXW_READ_RANGE_CERTIFICATE_SHADOW_CHANGED;
        }
        break;
    case AGXW_WC_CERTIFICATE_COLD:
        reason = AGXW_READ_RANGE_CERTIFICATE_COLD;
        break;
    case AGXW_WC_CERTIFICATE_UAT_CHANGED:
        reason = AGXW_READ_RANGE_CERTIFICATE_UAT_CHANGED;
        break;
    case AGXW_WC_CERTIFICATE_PROCESS_CHANGED:
        reason = AGXW_READ_RANGE_CERTIFICATE_PROCESS_CHANGED;
        break;
    case AGXW_WC_CERTIFICATE_BINDING_CHANGED:
        reason = AGXW_READ_RANGE_CERTIFICATE_BINDING_CHANGED;
        break;
    default:
        reason = AGXW_READ_RANGE_CERTIFICATE_INVALID;
        break;
    }
    *miss_reason = (enum agxw_read_range_certificate_match)reason;
    return reason;
}

static void agxw_read_range_certificate_touch(
    struct agxw_read_range_certificate_table *table,
    struct agxw_read_range_certificate_entry *entry)
{
    uint32_t serial = table->use_serial + 1u;

    if (serial == 0u) {
        uint32_t index;

        /* Rebase the bounded recency clock without changing authority. */
        for (index = 0u; index < table->live; index++)
            table->entries[index].last_used = 1u;
        serial = 2u;
    }
    table->use_serial = serial;
    entry->last_used = serial;
}

static int agxw_read_range_certificate_interval_valid(
    uint64_t gpu_va, uint64_t length, uint64_t *end,
    uint64_t *page_count)
{
    if (end != NULL)
        *end = 0u;
    if (page_count != NULL)
        *page_count = 0u;
    if (gpu_va == 0u || length == 0u ||
        (gpu_va & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        (length & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        gpu_va > UINT64_MAX - length)
        return 0;
    if (end != NULL)
        *end = gpu_va + length;
    if (page_count != NULL)
        *page_count = length / AGXW_DIRECT_BINDING_PAGE_SIZE;
    return 1;
}

/* Return the first packed entry whose start is greater than `gpu_va`. */
static uint32_t agxw_read_range_certificate_upper_bound(
    const struct agxw_read_range_certificate_table *table,
    uint64_t gpu_va)
{
    uint32_t first = 0u;
    uint32_t count = table->live;

    while (count != 0u) {
        uint32_t step = count / 2u;
        uint32_t probe = first + step;

        if (table->entries[probe].gpu_va <= gpu_va) {
            first = probe + 1u;
            count -= step + 1u;
        } else {
            count = step;
        }
    }
    return first;
}

int agxw_read_range_certificate_table_init(
    struct agxw_read_range_certificate_table *table,
    struct agxw_read_range_certificate_entry *entries,
    uint32_t capacity)
{
    uint32_t buckets;

    if (table == NULL || entries == NULL ||
        capacity < AGXW_READ_RANGE_CERTIFICATE_WAYS * 2u ||
        (capacity % AGXW_READ_RANGE_CERTIFICATE_WAYS) != 0u)
        return AGXW_DIRECT_BINDING_INVALID;
    buckets = capacity / AGXW_READ_RANGE_CERTIFICATE_WAYS;
    if ((buckets & (buckets - 1u)) != 0u)
        return AGXW_DIRECT_BINDING_INVALID;
    memset(entries, 0, (size_t)capacity * sizeof(*entries));
    memset(table, 0, sizeof(*table));
    table->entries = entries;
    table->capacity = capacity;
    return AGXW_DIRECT_BINDING_OK;
}

void agxw_read_range_certificate_table_reset(
    struct agxw_read_range_certificate_table *table)
{
    if (table == NULL || table->entries == NULL || table->capacity == 0u)
        return;
    memset(table->entries, 0,
           (size_t)table->capacity * sizeof(*table->entries));
    table->live = 0u;
    table->use_serial = 0u;
}

int agxw_read_range_certificate_lookup(
    struct agxw_read_range_certificate_table *table,
    uint64_t gpu_va, uint64_t length, uint64_t *page_count)
{
    struct agxw_read_range_certificate_entry *entry;
    uint64_t request_end;
    uint64_t request_pages;
    uint64_t entry_end;
    uint64_t entry_pages;
    uint32_t upper;

    if (page_count != NULL)
        *page_count = 0u;
    if (table == NULL || table->entries == NULL ||
        table->capacity < AGXW_READ_RANGE_CERTIFICATE_WAYS * 2u ||
        table->live > table->capacity || page_count == NULL ||
        !agxw_read_range_certificate_interval_valid(
            gpu_va, length, &request_end, &request_pages))
        return AGXW_DIRECT_BINDING_INVALID;
    upper = agxw_read_range_certificate_upper_bound(table, gpu_va);
    if (upper == 0u)
        return AGXW_DIRECT_BINDING_NOT_FOUND;
    entry = &table->entries[upper - 1u];
    if (!agxw_read_range_certificate_interval_valid(
            entry->gpu_va, entry->length, &entry_end, &entry_pages) ||
        entry->page_count != entry_pages || entry->reserved != 0u)
        return AGXW_DIRECT_BINDING_STALE;
    if (entry->gpu_va > gpu_va || entry_end < request_end)
        return AGXW_DIRECT_BINDING_NOT_FOUND;
    agxw_read_range_certificate_touch(table, entry);
    *page_count = request_pages;
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_read_range_certificate_lookup_prefix(
    struct agxw_read_range_certificate_table *table,
    uint64_t gpu_va, uint64_t max_length,
    uint64_t *covered_length, uint64_t *page_count)
{
    struct agxw_read_range_certificate_entry *entry;
    uint64_t request_end;
    uint64_t request_pages;
    uint64_t entry_end;
    uint64_t entry_pages;
    uint64_t covered;
    uint32_t upper;

    if (covered_length != NULL)
        *covered_length = 0u;
    if (page_count != NULL)
        *page_count = 0u;
    if (table == NULL || table->entries == NULL ||
        table->capacity < AGXW_READ_RANGE_CERTIFICATE_WAYS * 2u ||
        table->live > table->capacity || covered_length == NULL ||
        page_count == NULL ||
        !agxw_read_range_certificate_interval_valid(
            gpu_va, max_length, &request_end, &request_pages))
        return AGXW_DIRECT_BINDING_INVALID;
    upper = agxw_read_range_certificate_upper_bound(table, gpu_va);
    if (upper == 0u)
        return AGXW_DIRECT_BINDING_NOT_FOUND;
    entry = &table->entries[upper - 1u];
    if (!agxw_read_range_certificate_interval_valid(
            entry->gpu_va, entry->length, &entry_end, &entry_pages) ||
        entry->page_count != entry_pages || entry->reserved != 0u)
        return AGXW_DIRECT_BINDING_STALE;
    if (entry->gpu_va > gpu_va || entry_end <= gpu_va)
        return AGXW_DIRECT_BINDING_NOT_FOUND;
    covered = entry_end < request_end ? (entry_end - gpu_va) : max_length;
    if (covered == 0u || (covered & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
        return AGXW_DIRECT_BINDING_NOT_FOUND;
    agxw_read_range_certificate_touch(table, entry);
    *covered_length = covered;
    *page_count = covered / AGXW_DIRECT_BINDING_PAGE_SIZE;
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_read_range_certificate_publish(
    struct agxw_read_range_certificate_table *table,
    uint64_t gpu_va, uint64_t length, uint64_t page_count,
    int *inserted)
{
    struct agxw_read_range_certificate_entry merged;
    uint64_t request_end;
    uint64_t request_pages;
    uint64_t merged_end;
    uint32_t oldest = UINT32_MAX;
    uint32_t first;
    uint32_t last;
    uint32_t index;
    uint32_t old_live;
    uint32_t victim = UINT32_MAX;

    if (inserted != NULL)
        *inserted = 0;
    if (table == NULL || table->entries == NULL ||
        table->capacity < AGXW_READ_RANGE_CERTIFICATE_WAYS * 2u ||
        table->live > table->capacity || inserted == NULL ||
        !agxw_read_range_certificate_interval_valid(
            gpu_va, length, &request_end, &request_pages) ||
        page_count != request_pages)
        return AGXW_DIRECT_BINDING_INVALID;
    old_live = table->live;

    first = agxw_read_range_certificate_upper_bound(table, gpu_va);
    if (first != 0u) {
        struct agxw_read_range_certificate_entry *previous =
            &table->entries[first - 1u];
        uint64_t previous_end;
        uint64_t previous_pages;

        if (!agxw_read_range_certificate_interval_valid(
                previous->gpu_va, previous->length,
                &previous_end, &previous_pages) ||
            previous->page_count != previous_pages ||
            previous->reserved != 0u)
            return AGXW_DIRECT_BINDING_STALE;
        if (previous_end >= gpu_va)
            first--;
    }

    merged_end = request_end;
    last = first;
    while (last < table->live) {
        const struct agxw_read_range_certificate_entry *entry =
            &table->entries[last];
        uint64_t entry_end;
        uint64_t entry_pages;

        if (entry->gpu_va > merged_end)
            break;
        if (!agxw_read_range_certificate_interval_valid(
                entry->gpu_va, entry->length, &entry_end, &entry_pages) ||
            entry->page_count != entry_pages || entry->reserved != 0u)
            return AGXW_DIRECT_BINDING_STALE;
        if (entry_end > merged_end)
            merged_end = entry_end;
        last++;
    }

    if (last == first + 1u &&
        table->entries[first].gpu_va <= gpu_va &&
        table->entries[first].gpu_va + table->entries[first].length >=
            request_end) {
        agxw_read_range_certificate_touch(table, &table->entries[first]);
        return AGXW_DIRECT_BINDING_OK;
    }

    if (last == first && table->live == table->capacity) {
        for (index = 0u; index < table->live; index++) {
            if (table->entries[index].last_used < oldest) {
                oldest = table->entries[index].last_used;
                victim = index;
            }
        }
        if (victim == UINT32_MAX)
            return AGXW_DIRECT_BINDING_FULL;
        memmove(&table->entries[victim], &table->entries[victim + 1u],
                (size_t)(table->live - victim - 1u) *
                    sizeof(*table->entries));
        table->live--;
        memset(&table->entries[table->live], 0,
               sizeof(*table->entries));
        first = agxw_read_range_certificate_upper_bound(table, gpu_va);
        last = first;
    }

    memset(&merged, 0, sizeof(merged));
    merged.gpu_va = first < last && table->entries[first].gpu_va < gpu_va
                        ? table->entries[first].gpu_va
                        : gpu_va;
    merged.length = merged_end - merged.gpu_va;
    merged.page_count =
        merged.length / AGXW_DIRECT_BINDING_PAGE_SIZE;
    if (last > first) {
        memmove(&table->entries[first + 1u], &table->entries[last],
                (size_t)(table->live - last) * sizeof(*table->entries));
        table->live -= last - first;
    } else {
        memmove(&table->entries[first + 1u], &table->entries[first],
                (size_t)(table->live - first) * sizeof(*table->entries));
    }
    table->entries[first] = merged;
    table->live++;
    if (table->live < old_live) {
        memset(&table->entries[table->live], 0,
               (size_t)(old_live - table->live) *
                   sizeof(*table->entries));
    }
    agxw_read_range_certificate_touch(table, &table->entries[first]);
    *inserted = 1;
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_wc_binding_certificate_pages_eligible(
    uint64_t pages, uint64_t direct_pages, uint64_t shadow_pages,
    uint64_t unmapped_pages, uint64_t writeback_pages,
    uint64_t writecombined_pages)
{
    return pages != 0u && direct_pages == pages && shadow_pages == 0u &&
           unmapped_pages == 0u && writeback_pages == 0u &&
           writecombined_pages == pages;
}

static int agxw_wc_page_certificate_valid_address(uint64_t address)
{
    return address != 0u &&
           (address & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) == 0u;
}

static uint32_t agxw_wc_page_certificate_bucket(
    const struct agxw_wc_page_certificate_table *table, uint64_t gpu_va)
{
    uint64_t page = gpu_va >> AGXW_DIRECT_BINDING_PAGE_SHIFT;
    uint64_t mixed = page;
    uint32_t buckets = table->capacity / AGXW_WC_PAGE_CERTIFICATE_WAYS;

    mixed ^= mixed >> 30;
    mixed *= UINT64_C(0xbf58476d1ce4e5b9);
    mixed ^= mixed >> 27;
    mixed *= UINT64_C(0x94d049bb133111eb);
    mixed ^= mixed >> 31;
    return (uint32_t)mixed & (buckets - 1u);
}

static void agxw_wc_page_certificate_touch(
    struct agxw_wc_page_certificate_table *table,
    struct agxw_wc_page_certificate_entry *entry)
{
    uint32_t serial = table->use_serial + 1u;

    if (serial == 0u) {
        uint32_t index;

        /* Rebase the bounded recency clock without changing authority. */
        for (index = 0u; index < table->capacity; index++) {
            if (table->entries[index].gpu_va != 0u)
                table->entries[index].last_used = 1u;
        }
        serial = 2u;
    }
    table->use_serial = serial;
    entry->last_used = serial;
}

int agxw_wc_page_certificate_table_init(
    struct agxw_wc_page_certificate_table *table,
    struct agxw_wc_page_certificate_entry *entries,
    uint32_t capacity)
{
    uint32_t buckets;

    if (table == NULL || entries == NULL ||
        capacity < AGXW_WC_PAGE_CERTIFICATE_WAYS * 2u ||
        (capacity % AGXW_WC_PAGE_CERTIFICATE_WAYS) != 0u)
        return AGXW_DIRECT_BINDING_INVALID;
    buckets = capacity / AGXW_WC_PAGE_CERTIFICATE_WAYS;
    if ((buckets & (buckets - 1u)) != 0u)
        return AGXW_DIRECT_BINDING_INVALID;
    memset(entries, 0, (size_t)capacity * sizeof(*entries));
    memset(table, 0, sizeof(*table));
    table->entries = entries;
    table->capacity = capacity;
    return AGXW_DIRECT_BINDING_OK;
}

void agxw_wc_page_certificate_table_reset(
    struct agxw_wc_page_certificate_table *table)
{
    if (table == NULL || table->entries == NULL || table->capacity == 0u)
        return;
    memset(table->entries, 0,
           (size_t)table->capacity * sizeof(*table->entries));
    table->live = 0u;
    table->use_serial = 0u;
}

int agxw_wc_page_certificate_lookup(
    struct agxw_wc_page_certificate_table *table,
    uint64_t gpu_va, uint64_t *physical_address)
{
    uint32_t bucket;
    uint32_t way;

    if (physical_address != NULL)
        *physical_address = 0u;
    if (table == NULL || table->entries == NULL ||
        table->capacity < AGXW_WC_PAGE_CERTIFICATE_WAYS * 2u ||
        physical_address == NULL ||
        !agxw_wc_page_certificate_valid_address(gpu_va))
        return AGXW_DIRECT_BINDING_INVALID;
    bucket = agxw_wc_page_certificate_bucket(table, gpu_va);
    for (way = 0u; way < AGXW_WC_PAGE_CERTIFICATE_WAYS; way++) {
        struct agxw_wc_page_certificate_entry *entry =
            &table->entries[bucket * AGXW_WC_PAGE_CERTIFICATE_WAYS + way];

        if (entry->gpu_va != gpu_va)
            continue;
        if (!agxw_wc_page_certificate_valid_address(
                entry->physical_address) || entry->reserved != 0u)
            return AGXW_DIRECT_BINDING_STALE;
        agxw_wc_page_certificate_touch(table, entry);
        *physical_address = entry->physical_address;
        return AGXW_DIRECT_BINDING_OK;
    }
    return AGXW_DIRECT_BINDING_NOT_FOUND;
}

int agxw_wc_page_certificate_publish(
    struct agxw_wc_page_certificate_table *table,
    uint64_t gpu_va, uint64_t physical_address, int *inserted)
{
    struct agxw_wc_page_certificate_entry *victim = NULL;
    uint32_t oldest = UINT32_MAX;
    uint32_t bucket;
    uint32_t way;

    if (inserted != NULL)
        *inserted = 0;
    if (table == NULL || table->entries == NULL ||
        table->capacity < AGXW_WC_PAGE_CERTIFICATE_WAYS * 2u ||
        inserted == NULL ||
        !agxw_wc_page_certificate_valid_address(gpu_va) ||
        !agxw_wc_page_certificate_valid_address(physical_address))
        return AGXW_DIRECT_BINDING_INVALID;
    bucket = agxw_wc_page_certificate_bucket(table, gpu_va);
    for (way = 0u; way < AGXW_WC_PAGE_CERTIFICATE_WAYS; way++) {
        struct agxw_wc_page_certificate_entry *entry =
            &table->entries[bucket * AGXW_WC_PAGE_CERTIFICATE_WAYS + way];

        if (entry->gpu_va == gpu_va) {
            if (entry->physical_address != physical_address ||
                entry->reserved != 0u)
                return AGXW_DIRECT_BINDING_STALE;
            agxw_wc_page_certificate_touch(table, entry);
            return AGXW_DIRECT_BINDING_OK;
        }
        if (entry->gpu_va == 0u) {
            victim = entry;
            oldest = 0u;
            break;
        }
        if (entry->last_used < oldest) {
            oldest = entry->last_used;
            victim = entry;
        }
    }
    if (victim == NULL)
        return AGXW_DIRECT_BINDING_FULL;
    if (victim->gpu_va == 0u)
        table->live++;
    memset(victim, 0, sizeof(*victim));
    victim->gpu_va = gpu_va;
    victim->physical_address = physical_address;
    agxw_wc_page_certificate_touch(table, victim);
    *inserted = 1;
    return AGXW_DIRECT_BINDING_OK;
}

static uint64_t agxw_direct_mix64(uint64_t value)
{
    value ^= value >> 30;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 27;
    value *= UINT64_C(0x94d049bb133111eb);
    value ^= value >> 31;
    return value;
}

static int agxw_direct_power_of_two(uint32_t value)
{
    return value >= 8u && (value & (value - 1u)) == 0u;
}

static int agxw_direct_key_valid(const struct agxw_direct_binding_key *key)
{
    return key != NULL && key->process_cookie != (uintptr_t)0u &&
           key->process_generation != 0u &&
           key->gpu_va != 0u &&
           (key->gpu_va & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) == 0u;
}

static uint32_t agxw_direct_binding_hash(
    const struct agxw_direct_binding_key *key, uint32_t capacity)
{
    uint64_t value = (uint64_t)key->process_cookie;

    value ^= agxw_direct_mix64(key->process_generation);
    value ^= agxw_direct_mix64(key->gpu_va >> AGXW_DIRECT_BINDING_PAGE_SHIFT);
    return (uint32_t)(agxw_direct_mix64(value) & (capacity - 1u));
}

static int agxw_direct_key_equal(
    const struct agxw_direct_binding_key *left,
    const struct agxw_direct_binding_key *right)
{
    return left->process_cookie == right->process_cookie &&
           left->process_generation == right->process_generation &&
           left->gpu_va == right->gpu_va;
}

static int agxw_direct_binding_slot(
    const struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uint32_t *slot,
    int *found)
{
    uint32_t first_tombstone = UINT32_MAX;
    uint32_t current;
    uint32_t probes;

    if (registry == NULL || key == NULL || slot == NULL || found == NULL ||
        registry->bindings == NULL ||
        !agxw_direct_power_of_two(registry->binding_capacity))
        return AGXW_DIRECT_BINDING_INVALID;
    current = agxw_direct_binding_hash(key, registry->binding_capacity);
    for (probes = 0u; probes < registry->binding_capacity; probes++) {
        const struct agxw_direct_binding_entry *entry =
            &registry->bindings[current];

        if (entry->state == AGXW_DIRECT_SLOT_EMPTY) {
            *slot = first_tombstone != UINT32_MAX ? first_tombstone : current;
            *found = 0;
            return AGXW_DIRECT_BINDING_OK;
        }
        if (entry->state == AGXW_DIRECT_SLOT_TOMBSTONE) {
            if (first_tombstone == UINT32_MAX)
                first_tombstone = current;
        } else if (entry->state == AGXW_DIRECT_SLOT_LIVE &&
                   agxw_direct_key_equal(&entry->key, key)) {
            *slot = current;
            *found = 1;
            return AGXW_DIRECT_BINDING_OK;
        } else if (entry->state != AGXW_DIRECT_SLOT_LIVE) {
            return AGXW_DIRECT_BINDING_INVALID;
        }
        current = (current + 1u) & (registry->binding_capacity - 1u);
    }
    if (first_tombstone != UINT32_MAX) {
        *slot = first_tombstone;
        *found = 0;
        return AGXW_DIRECT_BINDING_OK;
    }
    return AGXW_DIRECT_BINDING_FULL;
}

/* The cross-index key. Callers have already proved the address 16-KiB
 * aligned and nonzero, so the result is nonzero and the four 4-KiB PFNs it
 * stands for -- (pa >> 12) + 0..3 -- belong to this native page alone. */
static uint64_t agxw_direct_native_page(uint64_t physical_address)
{
    return physical_address >> AGXW_DIRECT_BINDING_PAGE_SHIFT;
}

static int agxw_direct_pfn_slot(
    const struct agxw_direct_binding_registry *registry,
    uint64_t native_page,
    uint32_t *slot,
    int *found)
{
    uint32_t first_tombstone = UINT32_MAX;
    uint32_t current;
    uint32_t probes;

    if (registry == NULL || slot == NULL || found == NULL ||
        native_page == 0u || registry->pfns == NULL ||
        !agxw_direct_power_of_two(registry->pfn_capacity))
        return AGXW_DIRECT_BINDING_INVALID;
    current = (uint32_t)(agxw_direct_mix64(native_page) &
                         (registry->pfn_capacity - 1u));
    for (probes = 0u; probes < registry->pfn_capacity; probes++) {
        const struct agxw_direct_pfn_entry *entry = &registry->pfns[current];

        if (entry->state == AGXW_DIRECT_SLOT_EMPTY) {
            *slot = first_tombstone != UINT32_MAX ? first_tombstone : current;
            *found = 0;
            return AGXW_DIRECT_BINDING_OK;
        }
        if (entry->state == AGXW_DIRECT_SLOT_TOMBSTONE) {
            if (first_tombstone == UINT32_MAX)
                first_tombstone = current;
        } else if (entry->state == AGXW_DIRECT_SLOT_LIVE &&
                   entry->native_page == native_page) {
            *slot = current;
            *found = 1;
            return AGXW_DIRECT_BINDING_OK;
        } else if (entry->state != AGXW_DIRECT_SLOT_LIVE) {
            return AGXW_DIRECT_BINDING_INVALID;
        }
        current = (current + 1u) & (registry->pfn_capacity - 1u);
    }
    if (first_tombstone != UINT32_MAX) {
        *slot = first_tombstone;
        *found = 0;
        return AGXW_DIRECT_BINDING_OK;
    }
    return AGXW_DIRECT_BINDING_FULL;
}

static int agxw_direct_pfn_add(
    struct agxw_direct_binding_registry *registry,
    uint64_t native_page,
    enum agxw_direct_cache_class cache_class)
{
    struct agxw_direct_pfn_entry *entry;
    uint32_t slot;
    int found;
    int result = agxw_direct_pfn_slot(registry, native_page, &slot, &found);

    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    entry = &registry->pfns[slot];
    if (!found) {
        if (entry->state == AGXW_DIRECT_SLOT_TOMBSTONE)
            registry->pfn_tombstones--;
        memset(entry, 0, sizeof(*entry));
        entry->native_page = native_page;
        entry->state = AGXW_DIRECT_SLOT_LIVE;
        registry->pfn_live++;
    }
    if (cache_class == AGXW_DIRECT_CACHE_WRITEBACK) {
        if (entry->writeback_refs == UINT32_MAX)
            return AGXW_DIRECT_BINDING_FULL;
        entry->writeback_refs++;
    } else if (cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED) {
        if (entry->writecombined_refs == UINT32_MAX)
            return AGXW_DIRECT_BINDING_FULL;
        entry->writecombined_refs++;
    } else {
        return AGXW_DIRECT_BINDING_INVALID;
    }
    return AGXW_DIRECT_BINDING_OK;
}

static int agxw_direct_pfn_remove(
    struct agxw_direct_binding_registry *registry,
    uint64_t native_page,
    enum agxw_direct_cache_class cache_class)
{
    struct agxw_direct_pfn_entry *entry;
    uint32_t slot;
    int found;
    int result = agxw_direct_pfn_slot(registry, native_page, &slot, &found);

    if (result != AGXW_DIRECT_BINDING_OK || !found)
        return AGXW_DIRECT_BINDING_STALE;
    entry = &registry->pfns[slot];
    if (cache_class == AGXW_DIRECT_CACHE_WRITEBACK) {
        if (entry->writeback_refs == 0u)
            return AGXW_DIRECT_BINDING_STALE;
        entry->writeback_refs--;
    } else if (cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED) {
        if (entry->writecombined_refs == 0u)
            return AGXW_DIRECT_BINDING_STALE;
        entry->writecombined_refs--;
    } else {
        return AGXW_DIRECT_BINDING_INVALID;
    }
    if (entry->writeback_refs == 0u && entry->writecombined_refs == 0u) {
        memset(entry, 0, sizeof(*entry));
        entry->state = AGXW_DIRECT_SLOT_TOMBSTONE;
        registry->pfn_live--;
        registry->pfn_tombstones++;
    }
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_direct_binding_registry_pfn_conflicts(
    const struct agxw_direct_binding_registry *registry,
    uint64_t physical_address,
    enum agxw_direct_cache_class cache_class)
{
    uint32_t slot;
    int found;
    int result;

    if (registry == NULL || physical_address == 0u ||
        (physical_address & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        cache_class < AGXW_DIRECT_CACHE_WRITEBACK ||
        cache_class > AGXW_DIRECT_CACHE_WRITECOMBINED)
        return AGXW_DIRECT_BINDING_INVALID;
    result = agxw_direct_pfn_slot(
        registry, agxw_direct_native_page(physical_address), &slot, &found);
    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    if (!found)
        return 0;
    if ((cache_class == AGXW_DIRECT_CACHE_WRITEBACK &&
         registry->pfns[slot].writecombined_refs != 0u) ||
        (cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED &&
         registry->pfns[slot].writeback_refs != 0u))
        return 1;
    return 0;
}

int agxw_direct_binding_registry_key_conflicts(
    const struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key)
{
    const struct agxw_direct_binding_entry *entry;
    uint32_t slot;
    int found;
    int result;

    if (registry == NULL || !agxw_direct_key_valid(key))
        return AGXW_DIRECT_BINDING_INVALID;
    result = agxw_direct_binding_slot(registry, key, &slot, &found);
    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    if (!found)
        return 0;
    entry = &registry->bindings[slot];
    return agxw_direct_binding_registry_pfn_conflicts(
        registry, entry->physical_address,
        (enum agxw_direct_cache_class)entry->cache_class);
}

static int agxw_direct_binding_remove_slot(
    struct agxw_direct_binding_registry *registry, uint32_t slot)
{
    struct agxw_direct_binding_entry *entry;
    int result;

    if (registry == NULL || slot >= registry->binding_capacity)
        return AGXW_DIRECT_BINDING_INVALID;
    entry = &registry->bindings[slot];
    if (entry->state != AGXW_DIRECT_SLOT_LIVE)
        return AGXW_DIRECT_BINDING_NOT_FOUND;
    result = agxw_direct_pfn_remove(
        registry, agxw_direct_native_page(entry->physical_address),
        (enum agxw_direct_cache_class)entry->cache_class);
    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    memset(entry, 0, sizeof(*entry));
    entry->state = AGXW_DIRECT_SLOT_TOMBSTONE;
    registry->binding_live--;
    registry->binding_tombstones++;
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_direct_binding_registry_init(
    struct agxw_direct_binding_registry *registry,
    struct agxw_direct_binding_entry *bindings,
    uint32_t binding_capacity,
    struct agxw_direct_pfn_entry *pfns,
    uint32_t pfn_capacity)
{
    if (registry == NULL || bindings == NULL || pfns == NULL ||
        !agxw_direct_power_of_two(binding_capacity) ||
        !agxw_direct_power_of_two(pfn_capacity) ||
        (uint64_t)pfn_capacity <
            (uint64_t)binding_capacity * AGXW_DIRECT_BINDING_SUBPAGES)
        return AGXW_DIRECT_BINDING_INVALID;
    memset(bindings, 0, (size_t)binding_capacity * sizeof(*bindings));
    memset(pfns, 0, (size_t)pfn_capacity * sizeof(*pfns));
    memset(registry, 0, sizeof(*registry));
    registry->bindings = bindings;
    registry->pfns = pfns;
    registry->binding_capacity = binding_capacity;
    registry->pfn_capacity = pfn_capacity;
    registry->next_binding_generation = 1u;
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_direct_binding_registry_publish_ex(
    struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uintptr_t allocation_cookie,
    uint64_t allocation_generation,
    uint8_t owner_kind,
    uint64_t physical_address,
    enum agxw_direct_cache_class cache_class,
    uint64_t *binding_generation,
    int *replaced_out,
    struct agxw_direct_binding_entry *replaced_entry_out)
{
    struct agxw_direct_binding_entry next;
    struct agxw_direct_binding_entry old_entry;
    int had_old = 0;
    uint64_t native_page;
    uint32_t binding_slot;
    uint32_t pfn_slot;
    int found;
    int result;

    if (binding_generation != NULL)
        *binding_generation = 0u;
    if (replaced_out != NULL)
        *replaced_out = 0;
    if (replaced_entry_out != NULL)
        memset(replaced_entry_out, 0, sizeof(*replaced_entry_out));
    if (registry == NULL || !agxw_direct_key_valid(key) ||
        allocation_cookie == (uintptr_t)0u || allocation_generation == 0u ||
        physical_address == 0u ||
        (physical_address & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        cache_class < AGXW_DIRECT_CACHE_WRITEBACK ||
        cache_class > AGXW_DIRECT_CACHE_WRITECOMBINED)
        return AGXW_DIRECT_BINDING_INVALID;
    result = agxw_direct_binding_slot(
        registry, key, &binding_slot, &found);
    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    native_page = agxw_direct_native_page(physical_address);
    /* Prove the exact native-page insertion before mutating either index.
     * A replacement may already own the same page/class reference, so that
     * reference will be removed before the new one is added and does not make
     * a saturated counter fail spuriously. */
    {
        const struct agxw_direct_binding_entry *previous =
            &registry->bindings[binding_slot];
        int previous_owns_reference =
            previous->state == AGXW_DIRECT_SLOT_LIVE &&
            previous->physical_address == physical_address &&
            previous->cache_class == (uint8_t)cache_class;

        result = agxw_direct_pfn_slot(
            registry, native_page, &pfn_slot, &found);
        if (result != AGXW_DIRECT_BINDING_OK)
            return result;
        if (found && !previous_owns_reference &&
            ((cache_class == AGXW_DIRECT_CACHE_WRITEBACK &&
              registry->pfns[pfn_slot].writeback_refs == UINT32_MAX) ||
             (cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED &&
              registry->pfns[pfn_slot].writecombined_refs == UINT32_MAX)))
            return AGXW_DIRECT_BINDING_FULL;
    }
    if (registry->next_binding_generation == UINT64_MAX)
        return AGXW_DIRECT_BINDING_FULL;
    memset(&old_entry, 0, sizeof(old_entry));
    if (registry->bindings[binding_slot].state == AGXW_DIRECT_SLOT_LIVE) {
        old_entry = registry->bindings[binding_slot];
        had_old = 1;
        result = agxw_direct_binding_remove_slot(registry, binding_slot);
        if (result != AGXW_DIRECT_BINDING_OK)
            return result;
    }
    result = agxw_direct_pfn_add(registry, native_page, cache_class);
    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    memset(&next, 0, sizeof(next));
    next.key = *key;
    next.allocation_cookie = allocation_cookie;
    next.allocation_generation = allocation_generation;
    next.physical_address = physical_address;
    next.binding_generation = registry->next_binding_generation++;
    next.cache_class = (uint8_t)cache_class;
    next.state = AGXW_DIRECT_SLOT_LIVE;
    next.owner_kind = owner_kind;
    if (registry->bindings[binding_slot].state == AGXW_DIRECT_SLOT_TOMBSTONE)
        registry->binding_tombstones--;
    registry->bindings[binding_slot] = next;
    registry->binding_live++;
    if (binding_generation != NULL)
        *binding_generation = next.binding_generation;
    if (replaced_out != NULL)
        *replaced_out = had_old;
    if (replaced_entry_out != NULL && had_old)
        *replaced_entry_out = old_entry;
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_direct_binding_registry_publish(
    struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uintptr_t allocation_cookie,
    uint64_t allocation_generation,
    uint64_t physical_address,
    enum agxw_direct_cache_class cache_class,
    uint64_t *binding_generation)
{
    return agxw_direct_binding_registry_publish_ex(
        registry, key, allocation_cookie, allocation_generation,
        AGXW_DIRECT_OWNER_OTHER, physical_address, cache_class,
        binding_generation, NULL, NULL);
}

int agxw_direct_binding_registry_remove_ex(
    struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    struct agxw_direct_binding_entry *removed_entry_out)
{
    uint32_t slot;
    int found;
    int result;

    if (removed_entry_out != NULL)
        memset(removed_entry_out, 0, sizeof(*removed_entry_out));
    if (registry == NULL || !agxw_direct_key_valid(key))
        return AGXW_DIRECT_BINDING_INVALID;
    result = agxw_direct_binding_slot(registry, key, &slot, &found);
    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    if (!found)
        return AGXW_DIRECT_BINDING_NOT_FOUND;
    if (removed_entry_out != NULL)
        *removed_entry_out = registry->bindings[slot];
    return agxw_direct_binding_remove_slot(registry, slot);
}

int agxw_direct_binding_registry_remove(
    struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key)
{
    return agxw_direct_binding_registry_remove_ex(registry, key, NULL);
}

int agxw_direct_binding_registry_remove_slot(
    struct agxw_direct_binding_registry *registry,
    uint32_t slot)
{
    return agxw_direct_binding_remove_slot(registry, slot);
}

uint32_t agxw_direct_binding_registry_remove_process(
    struct agxw_direct_binding_registry *registry,
    uintptr_t process_cookie,
    uint64_t process_generation)
{
    uint32_t removed = 0u;
    uint32_t slot;

    if (registry == NULL || process_cookie == (uintptr_t)0u ||
        process_generation == 0u)
        return 0u;
    for (slot = 0u; slot < registry->binding_capacity; slot++) {
        struct agxw_direct_binding_entry *entry = &registry->bindings[slot];

        if (entry->state != AGXW_DIRECT_SLOT_LIVE ||
            entry->key.process_cookie != process_cookie ||
            entry->key.process_generation != process_generation)
            continue;
        if (agxw_direct_binding_remove_slot(registry, slot) !=
            AGXW_DIRECT_BINDING_OK)
            return removed;
        removed++;
    }
    return removed;
}

uint32_t agxw_direct_binding_registry_remove_allocation(
    struct agxw_direct_binding_registry *registry,
    uintptr_t allocation_cookie,
    uint64_t allocation_generation)
{
    uint32_t removed = 0u;
    uint32_t slot;

    if (registry == NULL || allocation_cookie == (uintptr_t)0u ||
        allocation_generation == 0u)
        return 0u;
    for (slot = 0u; slot < registry->binding_capacity; slot++) {
        struct agxw_direct_binding_entry *entry = &registry->bindings[slot];

        if (entry->state != AGXW_DIRECT_SLOT_LIVE ||
            entry->allocation_cookie != allocation_cookie ||
            entry->allocation_generation != allocation_generation)
            continue;
        if (agxw_direct_binding_remove_slot(registry, slot) !=
            AGXW_DIRECT_BINDING_OK)
            return removed;
        removed++;
    }
    return removed;
}

int agxw_direct_binding_registry_lookup_key(
    const struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uint64_t *physical_address,
    enum agxw_direct_cache_class *cache_class,
    uint64_t *binding_generation,
    uintptr_t *allocation_cookie,
    uint64_t *allocation_generation)
{
    const struct agxw_direct_binding_entry *entry;
    const struct agxw_direct_pfn_entry *pfn_entry;
    uint32_t slot;
    uint32_t pfn_slot;
    int found;
    int result;

    if (physical_address != NULL)
        *physical_address = 0u;
    if (cache_class != NULL)
        *cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
    if (binding_generation != NULL)
        *binding_generation = 0u;
    if (allocation_cookie != NULL)
        *allocation_cookie = (uintptr_t)0u;
    if (allocation_generation != NULL)
        *allocation_generation = 0u;
    if (registry == NULL || !agxw_direct_key_valid(key) ||
        physical_address == NULL || cache_class == NULL)
        return AGXW_DIRECT_BINDING_INVALID;
    result = agxw_direct_binding_slot(registry, key, &slot, &found);
    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    if (!found)
        return AGXW_DIRECT_BINDING_NOT_FOUND;
    entry = &registry->bindings[slot];
    if (entry->state != AGXW_DIRECT_SLOT_LIVE ||
        entry->physical_address == 0u ||
        (entry->physical_address &
         (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u ||
        entry->allocation_cookie == (uintptr_t)0u ||
        entry->allocation_generation == 0u ||
        entry->binding_generation == 0u ||
        (entry->cache_class != AGXW_DIRECT_CACHE_WRITEBACK &&
         entry->cache_class != AGXW_DIRECT_CACHE_WRITECOMBINED))
        return AGXW_DIRECT_BINDING_STALE;
    result = agxw_direct_pfn_slot(
        registry, agxw_direct_native_page(entry->physical_address),
        &pfn_slot, &found);
    if (result != AGXW_DIRECT_BINDING_OK || !found)
        return AGXW_DIRECT_BINDING_STALE;
    pfn_entry = &registry->pfns[pfn_slot];
    if (pfn_entry->state != AGXW_DIRECT_SLOT_LIVE ||
        pfn_entry->native_page !=
            agxw_direct_native_page(entry->physical_address))
        return AGXW_DIRECT_BINDING_STALE;
    if (pfn_entry->writeback_refs != 0u &&
        pfn_entry->writecombined_refs != 0u)
        return AGXW_DIRECT_BINDING_CONFLICT;
    if ((entry->cache_class == AGXW_DIRECT_CACHE_WRITEBACK &&
         pfn_entry->writeback_refs == 0u) ||
        (entry->cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED &&
         pfn_entry->writecombined_refs == 0u))
        return AGXW_DIRECT_BINDING_STALE;
    *physical_address = entry->physical_address;
    *cache_class = (enum agxw_direct_cache_class)entry->cache_class;
    if (binding_generation != NULL)
        *binding_generation = entry->binding_generation;
    if (allocation_cookie != NULL)
        *allocation_cookie = entry->allocation_cookie;
    if (allocation_generation != NULL)
        *allocation_generation = entry->allocation_generation;
    return AGXW_DIRECT_BINDING_OK;
}

int agxw_direct_binding_registry_lookup(
    const struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uint64_t physical_address,
    enum agxw_direct_cache_class *cache_class,
    uint64_t *binding_generation,
    uintptr_t *allocation_cookie,
    uint64_t *allocation_generation)
{
    uint64_t observed_physical = 0u;
    int result;

    if (cache_class != NULL)
        *cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
    if (binding_generation != NULL)
        *binding_generation = 0u;
    if (allocation_cookie != NULL)
        *allocation_cookie = (uintptr_t)0u;
    if (allocation_generation != NULL)
        *allocation_generation = 0u;
    if (physical_address == 0u ||
        (physical_address & (AGXW_DIRECT_BINDING_PAGE_SIZE - 1u)) != 0u)
        return AGXW_DIRECT_BINDING_INVALID;
    result = agxw_direct_binding_registry_lookup_key(
        registry, key, &observed_physical, cache_class,
        binding_generation, allocation_cookie, allocation_generation);
    if (result != AGXW_DIRECT_BINDING_OK)
        return result;
    if (observed_physical == physical_address)
        return AGXW_DIRECT_BINDING_OK;
    *cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
    if (binding_generation != NULL)
        *binding_generation = 0u;
    if (allocation_cookie != NULL)
        *allocation_cookie = (uintptr_t)0u;
    if (allocation_generation != NULL)
        *allocation_generation = 0u;
    return AGXW_DIRECT_BINDING_STALE;
}

int agxw_direct_binding_registry_rehash(
    struct agxw_direct_binding_registry *destination,
    const struct agxw_direct_binding_registry *source)
{
    uint32_t slot;

    if (destination == NULL || source == NULL ||
        destination->bindings == NULL || destination->pfns == NULL ||
        source->bindings == NULL || source->pfns == NULL ||
        destination->binding_capacity <= source->binding_live ||
        destination->pfn_capacity <= source->pfn_live)
        return AGXW_DIRECT_BINDING_INVALID;
    for (slot = 0u; slot < source->binding_capacity; slot++) {
        const struct agxw_direct_binding_entry *entry =
            &source->bindings[slot];
        int result;

        if (entry->state != AGXW_DIRECT_SLOT_LIVE)
            continue;
        result = agxw_direct_binding_registry_publish_ex(
            destination, &entry->key, entry->allocation_cookie,
            entry->allocation_generation, entry->owner_kind,
            entry->physical_address,
            (enum agxw_direct_cache_class)entry->cache_class, NULL, NULL, NULL);
        if (result != AGXW_DIRECT_BINDING_OK)
            return result;
        {
            uint32_t destination_slot;
            int found;

            result = agxw_direct_binding_slot(
                destination, &entry->key, &destination_slot, &found);
            if (result != AGXW_DIRECT_BINDING_OK || !found)
                return AGXW_DIRECT_BINDING_STALE;
            destination->bindings[destination_slot].binding_generation =
                entry->binding_generation;
        }
    }
    if (destination->next_binding_generation <
        source->next_binding_generation)
        destination->next_binding_generation =
            source->next_binding_generation;
    return AGXW_DIRECT_BINDING_OK;
}
