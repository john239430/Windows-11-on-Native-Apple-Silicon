/* SPDX-License-Identifier: MIT */
#ifndef AGXW_SUBMIT_RESOLUTION_H
#define AGXW_SUBMIT_RESOLUTION_H

#include <stddef.h>
#include <stdint.h>

#include "agx_uat.h"
#include "agxw_direct_binding.h"

#define AGXW_SUBMIT_RESOLUTION_PAGE_SHIFT 14u
#define AGXW_SUBMIT_RESOLUTION_PAGE_SIZE \
    (UINT64_C(1) << AGXW_SUBMIT_RESOLUTION_PAGE_SHIFT)
/* Sized from measurement, not guesswork. At 8192 (load limit 5734) a live
 * desktop pinned occupancy at exactly the limit and then load-rejected 225,699
 * lookups. Every rejection returns an invalid token, which in turn forces the
 * ownership lookup to bypass (195,692 times) and the direct-class lookup to
 * fall through to a full AgxwDirectBindingClassifyLocked (371,844 exact
 * classifies). The cache was not merely cold on those submits -- it was full,
 * so the expensive path ran for every remaining page of the submit.
 *
 * 32768 raised the usable load limit to 22,937 entries and took a windowed
 * D3D11 submit from 9.30 ms to 5.82 ms. It is still not enough headroom: the
 * next loaded capture recorded an occupancy high-water of 22,163 against that
 * 22,937 limit, 96.6% of the cliff. One slightly larger frame re-enters the
 * 8192 failure mode, and the stage that pays for it is the LAST consumer of
 * the epoch -- the plan/executable walk, which runs after retention and the
 * declared clean set have already filled the table.
 *
 * 65536 raises the limit to 45,874, 2.07x the measured peak. It also fixes the
 * probe tail: with double hashing, an unsuccessful search exceeds the 16-probe
 * budget with probability about alpha^16, and a probe exhaustion is as
 * damaging as a load reject (both return an invalid token). At the measured
 * peak that is alpha = 0.677 -> 3.2e-3 before, alpha = 0.338 -> 1.1e-8 after.
 *
 * The 70% load ratio below stays: it is the standard double-hashing bound, and
 * raising it to buy capacity would trade a linear memory saving for an
 * exponential probe-exhaustion tail. Grow the capacity, never the ratio.
 *
 * Cost is 65536 * 40 bytes of paged VA scratch plus an optional 65536 * 32
 * bytes of owner scratch, both individually optional at Start (see
 * AgxwSubmitScratchAcquire); a failed allocation degrades to the exact path
 * rather than failing the adapter. The probe's `occupancy` high-water remains
 * the number that says whether this is enough. */
#define AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY 65536u
#define AGXW_SUBMIT_RESOLUTION_PROBE_LIMIT 16u
#define AGXW_SUBMIT_RESOLUTION_LOAD_LIMIT \
    (AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY * 7u / 10u)

enum agxw_submit_resolution_result {
    AGXW_SUBMIT_RESOLUTION_MISS = 0,
    AGXW_SUBMIT_RESOLUTION_HIT = 1,
    AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT = -1,
    AGXW_SUBMIT_RESOLUTION_ERR_STALE = -2,
    AGXW_SUBMIT_RESOLUTION_ERR_FULL = -3,
};

enum agxw_submit_owner_kind {
    AGXW_SUBMIT_OWNER_UNKNOWN = 0,
    AGXW_SUBMIT_OWNER_DIRECT = 1,
    AGXW_SUBMIT_OWNER_SHADOW = 2,
};

enum agxw_submit_owner_shadow_validation {
    AGXW_SUBMIT_OWNER_SHADOW_NOT_APPLICABLE = 0,
    AGXW_SUBMIT_OWNER_SHADOW_VALID = 1,
    AGXW_SUBMIT_OWNER_SHADOW_STALE = 2,
    AGXW_SUBMIT_OWNER_SHADOW_INVALID = 3,
};

enum agxw_submit_owner_cache_action {
    AGXW_SUBMIT_OWNER_CACHE_EXACT = 0,
    AGXW_SUBMIT_OWNER_CACHE_DIRECT = 1,
    AGXW_SUBMIT_OWNER_CACHE_SHADOW = 2,
    AGXW_SUBMIT_OWNER_CACHE_RETRY = -1,
    AGXW_SUBMIT_OWNER_CACHE_ERROR = -2,
};

struct agxw_submit_owner_resolution {
    uintptr_t allocation_identity;
    size_t page_index;
    uint64_t generation;
    uint8_t kind;
    uint8_t reserved[7];
};

struct agxw_submit_va_resolution {
    uint64_t gpu_va;
    uint64_t physical;
    uint64_t leaf;
    int32_t walk_status;
    uint8_t direct_cache_class;
    uint8_t direct_cache_class_valid;
    uint8_t reserved[2];
};

struct agxw_submit_va_entry {
    uint64_t stamp;
    struct agxw_submit_va_resolution value;
};

struct agxw_submit_resolution_token {
    uint64_t stamp;
    uint64_t gpu_va;
    uint32_t slot;
    uint8_t valid;
    uint8_t insertion_reserved;
    uint8_t reserved[2];
};

/* Exact direct-page publication recorded by the locked retained-read walk.
 * Entries are native-page aligned and strictly VA ordered. A later final-sync
 * pass may consume them only under the same mapper, direct-binding, PFN-class,
 * and shadow-ownership generations. */
struct agxw_submit_publication_page {
    uint64_t gpu_va;
    uint64_t physical;
    uint8_t cache_class;
    uint8_t reserved[7];
};

struct agxw_submit_publication_plan {
    struct agxw_submit_publication_page *pages;
    uint32_t capacity;
    uint32_t count;
    uint8_t sealed;
    uint8_t valid;
    uint8_t reserved[6];
};

/* Every authority that can change the meaning of a captured direct page.
 * vm_identity distinguishes sibling UserUAT roots owned by one process;
 * mapping_generation pins the exact leaves and permissions. The remaining
 * generations pin allocation/cache provenance, PFN alias conflicts, and the
 * direct-versus-shadow ownership decision. */
struct agxw_submit_publication_authority {
    uintptr_t vm_identity;
    uint64_t mapping_generation;
    uint64_t direct_binding_generation;
    uint64_t pfn_conflict_generation;
    uint64_t shadow_lookup_generation;
};

int agxw_submit_publication_authority_matches(
    const struct agxw_submit_publication_authority *captured,
    const struct agxw_submit_publication_authority *current);
int agxw_submit_publication_authority_advance_disjoint(
    struct agxw_submit_publication_authority *captured,
    uint64_t old_mapping_generation,
    uint64_t new_mapping_generation,
    uint64_t current_direct_binding_generation,
    uint64_t current_pfn_conflict_generation,
    uint64_t current_shadow_lookup_generation);

int agxw_submit_publication_plan_init(
    struct agxw_submit_publication_plan *plan,
    struct agxw_submit_publication_page *pages,
    uint32_t capacity);

int agxw_submit_publication_plan_append(
    struct agxw_submit_publication_plan *plan,
    uint64_t gpu_va, uint64_t physical,
    enum agxw_direct_cache_class cache_class);

int agxw_submit_publication_plan_seal(
    struct agxw_submit_publication_plan *plan);

int agxw_submit_publication_plan_lookup_span(
    const struct agxw_submit_publication_plan *plan,
    uint64_t gpu_va, uint64_t length,
    uint32_t *first_page, uint32_t *page_count);

struct agxw_submit_resolution_storage {
    struct agxw_submit_va_entry
        va[AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY];
};

struct agxw_submit_owner_storage {
    struct agxw_submit_owner_resolution
        owners[AGXW_SUBMIT_RESOLUTION_CACHE_CAPACITY];
};

/* One adapter-owned handle for the established VA scratch and the separately
 * allocated, optional owner scratch. The VA table's type and layout remain
 * unchanged when owner allocation is unavailable. */
struct agxw_submit_resolution_scratch {
    struct agxw_submit_resolution_storage resolution;
    struct agxw_submit_owner_storage *owner_storage;
    uint8_t cached_valid;
    uint32_t cached_count;
    uint32_t cached_vm_id;
    uint64_t cached_ttbat_physical;
    uint64_t cached_stamp;
    struct agxw_submit_publication_authority cached_authority;
};

struct agxw_submit_resolution_cache {
    struct agxw_submit_resolution_storage *storage;
    struct agxw_submit_owner_storage *owner_storage;
    uint64_t stamp;
    uintptr_t vm_identity;
    uint64_t mapping_generation;
    uint64_t ttbat_physical;
    uint32_t vm_id;
    uint32_t count;
    uint32_t reserved;
    uint64_t translation_hits;
    uint64_t translation_misses;
    uint64_t translation_bypasses;
    uint64_t translation_publishes;
    uint64_t translation_lookup_probes;
    uint64_t translation_publish_probes;
    uint64_t translation_max_probe;
    uint64_t lookup_probe_exhaustions;
    uint64_t publish_probe_exhaustions;
    uint64_t load_cap_rejects;
    uint64_t cached_unmapped_hits;
    uint64_t exact_walks;
    uint64_t direct_class_hits;
    uint64_t direct_class_misses;
    uint64_t direct_class_bypasses;
    uint64_t direct_class_publishes;
    uint64_t direct_class_slot_validations;
    uint64_t exact_classifies;
    uint64_t owner_hits;
    uint64_t owner_misses;
    uint64_t owner_bypasses;
    uint64_t owner_publishes;
    uint64_t owner_stale;
    uint64_t occupancy_high_water;
};

void agxw_submit_resolution_storage_reset(
    struct agxw_submit_resolution_storage *storage);

int agxw_submit_resolution_cache_begin(
    struct agxw_submit_resolution_cache *cache,
    struct agxw_submit_resolution_storage *storage,
    struct agxw_submit_owner_storage *owner_storage,
    uint64_t stamp, uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id);

void agxw_submit_resolution_cache_end(
    struct agxw_submit_resolution_cache *cache);

int agxw_submit_resolution_lookup(
    struct agxw_submit_resolution_cache *cache,
    uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id, uint64_t gpu_va,
    struct agxw_submit_va_resolution *resolution,
    struct agxw_submit_resolution_token *token);

int agxw_submit_resolution_publish(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    struct agxw_submit_resolution_token *token);

int agxw_submit_resolution_publish_direct_class(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    const struct agxw_submit_resolution_token *token,
    enum agxw_direct_cache_class cache_class);

int agxw_submit_resolution_lookup_direct_class(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    const struct agxw_submit_resolution_token *token,
    enum agxw_direct_cache_class *cache_class);

int agxw_submit_resolution_lookup_owner(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    const struct agxw_submit_resolution_token *token,
    struct agxw_submit_owner_resolution *owner);

int agxw_submit_resolution_publish_owner(
    struct agxw_submit_resolution_cache *cache,
    const struct agxw_submit_va_resolution *resolution,
    const struct agxw_submit_resolution_token *token,
    const struct agxw_submit_owner_resolution *owner);

static inline enum agxw_submit_owner_cache_action
agxw_submit_owner_cache_resolve_action(
    int cache_result,
    const struct agxw_submit_owner_resolution *owner,
    uint64_t current_shadow_generation,
    enum agxw_submit_owner_shadow_validation shadow_validation)
{
    if (cache_result == AGXW_SUBMIT_RESOLUTION_MISS)
        return AGXW_SUBMIT_OWNER_CACHE_EXACT;
    if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE)
        return AGXW_SUBMIT_OWNER_CACHE_RETRY;
    if (cache_result != AGXW_SUBMIT_RESOLUTION_HIT || owner == NULL)
        return AGXW_SUBMIT_OWNER_CACHE_ERROR;
    if (owner->kind == AGXW_SUBMIT_OWNER_DIRECT) {
        if (shadow_validation !=
            AGXW_SUBMIT_OWNER_SHADOW_NOT_APPLICABLE)
            return AGXW_SUBMIT_OWNER_CACHE_ERROR;
        return owner->generation == current_shadow_generation
                   ? AGXW_SUBMIT_OWNER_CACHE_DIRECT
                   : AGXW_SUBMIT_OWNER_CACHE_EXACT;
    }
    if (owner->kind != AGXW_SUBMIT_OWNER_SHADOW)
        return AGXW_SUBMIT_OWNER_CACHE_ERROR;
    if (shadow_validation == AGXW_SUBMIT_OWNER_SHADOW_VALID)
        return AGXW_SUBMIT_OWNER_CACHE_SHADOW;
    if (shadow_validation == AGXW_SUBMIT_OWNER_SHADOW_STALE)
        return AGXW_SUBMIT_OWNER_CACHE_EXACT;
    return AGXW_SUBMIT_OWNER_CACHE_ERROR;
}

#endif
