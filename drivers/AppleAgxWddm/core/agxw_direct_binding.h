/* SPDX-License-Identifier: MIT */
#ifndef AGXW_DIRECT_BINDING_H
#define AGXW_DIRECT_BINDING_H

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_DIRECT_BINDING_PAGE_SHIFT 14u
#define AGXW_DIRECT_BINDING_PAGE_SIZE (UINT64_C(1) << AGXW_DIRECT_BINDING_PAGE_SHIFT)
#define AGXW_DIRECT_BINDING_SUBPAGE_SHIFT 12u
#define AGXW_DIRECT_BINDING_SUBPAGES 4u

enum agxw_direct_cache_class {
    AGXW_DIRECT_CACHE_UNKNOWN = 0,
    AGXW_DIRECT_CACHE_WRITEBACK = 1,
    AGXW_DIRECT_CACHE_WRITECOMBINED = 2,
};

enum agxw_direct_binding_result {
    AGXW_DIRECT_BINDING_OK = 0,
    AGXW_DIRECT_BINDING_NOT_FOUND = 1,
    AGXW_DIRECT_BINDING_STALE = 2,
    AGXW_DIRECT_BINDING_CONFLICT = 3,
    AGXW_DIRECT_BINDING_INVALID = -1,
    AGXW_DIRECT_BINDING_FULL = -2,
};

struct agxw_direct_binding_key {
    uintptr_t process_cookie;
    uint64_t process_generation;
    uint64_t gpu_va;
};

#define AGXW_DIRECT_OWNER_OTHER      0u
#define AGXW_DIRECT_OWNER_ALLOCATION 1u

struct agxw_direct_binding_entry {
    struct agxw_direct_binding_key key;
    uintptr_t allocation_cookie;
    uint64_t allocation_generation;
    uint64_t physical_address;
    uint64_t binding_generation;
    uint8_t cache_class;
    uint8_t state;
    uint8_t owner_kind;
    uint8_t reserved[5];
};

/* One cross-index entry per 16-KiB NATIVE page, not per 4-KiB PFN.
 *
 * Every direct binding names a 16-KiB-aligned physical address, so the four
 * Windows PFNs it covers are (pa >> 12) + 0..3: an ALIGNED group of four.
 * Aligned groups are disjoint, so no two native pages ever share a 4-KiB PFN,
 * and the four per-subpage entries the previous layout kept were provably
 * identical at every instant -- publish added one reference to all four and
 * remove dropped one from all four, always together. Keying by
 * pa >> AGXW_DIRECT_BINDING_PAGE_SHIFT collapses those four random hash
 * probes into one without weakening a single check: the question the index
 * exists to answer ("does any OTHER live binding reference this physical page
 * with the opposite CPU cache class?") is answered by the same two counters.
 *
 * The cross-index is consulted once per page per submit classification and the
 * table is multiple megabytes on a live desktop, so each probe is a cache
 * miss; four of them were the dominant cost of classifying a page. */
struct agxw_direct_pfn_entry {
    uint64_t native_page; /* physical_address >> AGXW_DIRECT_BINDING_PAGE_SHIFT */
    uint32_t writeback_refs;
    uint32_t writecombined_refs;
    uint8_t state;
    uint8_t reserved[7];
};

struct agxw_direct_binding_registry {
    struct agxw_direct_binding_entry *bindings;
    struct agxw_direct_pfn_entry *pfns;
    uint32_t binding_capacity;
    uint32_t pfn_capacity;
    uint32_t binding_live;
    uint32_t binding_tombstones;
    uint32_t pfn_live;
    uint32_t pfn_tombstones;
    uint64_t next_binding_generation;
};

/* A persistent WC certificate is usable only while every identity is
 * exact. The UAT epoch covers leaf bytes and permissions. The process epoch
 * covers PFN, allocation lifetime, and CPU cache-class provenance in the
 * direct-binding registry. Ranges are compared byte-for-byte by the helper
 * below; hashes are diagnostics, never authority. */
struct agxw_wc_binding_certificate_key {
    uintptr_t vm_identity;
    uint64_t mapping_generation;
    uintptr_t process_cookie;
    uint64_t process_generation;
    uint64_t binding_mutation_generation;
    uint64_t pfn_conflict_generation;
    uint32_t vm_id;
    uint32_t reserved;
};

enum agxw_wc_binding_certificate_match {
    AGXW_WC_CERTIFICATE_MATCH = 0,
    AGXW_WC_CERTIFICATE_COLD = 1,
    AGXW_WC_CERTIFICATE_UAT_CHANGED = 2,
    AGXW_WC_CERTIFICATE_PROCESS_CHANGED = 3,
    AGXW_WC_CERTIFICATE_BINDING_CHANGED = 4,
    AGXW_WC_CERTIFICATE_RANGES_CHANGED = 5,
    AGXW_WC_CERTIFICATE_INVALID = -1,
};

/* Persistent read-set RANGE certificate.
 *
 * One entry proves that every native page in [gpu_va, gpu_va+length) was
 * walked by the exact per-page census and was a
 * committed WRITE-COMBINED direct binding: zero shadow, zero unmapped, zero
 * writeback pages, and no staged cache maintenance. The table keeps certified
 * intervals sorted and coalesced. A later clean interval wholly contained by
 * one entry therefore reuses the proof even when Honeykrisp split or merged
 * its dirty intervals differently. While the authority key matches, a warm
 * submit may replay that census outcome in O(log n) per range --
 * skipping the per-page UAT walk, shadow-owner lookup, direct-binding
 * classification, and dedup feed -- because every mechanism that could change
 * the outcome moves one of the key's generations:
 *   - a UAT PTE mutation moves mapping_generation (and eagerly resets tables);
 *   - a TTBAT or process-root replacement changes the exact hardware walk
 *     source recorded in the key;
 *   - allocation/binding lifetime and cache-class provenance move the
 *     process/binding/pfn-conflict generations (agxw_wc_binding_certificate);
 *   - a page BECOMING a shadow owner publishes an allocation-shadow lookup
 *     entry, which moves shadow_lookup_generation even when the certified
 *     VM's own mapping did not change (cross-process shared surfaces).
 * The consuming submit still executes the single local WC publication barrier
 * for the replayed pages. Anything else -- a gap, stale entry, malformed native
 * page interval, or key mismatch -- takes the unchanged exact walk. */
struct agxw_read_range_certificate_key {
    struct agxw_wc_binding_certificate_key binding;
    /* The exact hardware translation source used by the submit walker.
     * Mapping generation belongs to the retained KMD mapper, but the walk is
     * rooted by the adapter TTBAT plus the process root published in that
     * slot. A certificate must name both rather than infer them from a state
     * pointer that is one level removed from the hardware walk. */
    uint64_t ttbat_physical;
    uint64_t root_physical_address;
    /* Adapter-wide allocation-shadow publish generation. Zero is a legal
     * value (no shadow ever published) and must still compare exactly. */
    uint64_t shadow_lookup_generation;
};

enum agxw_read_range_certificate_match {
    AGXW_READ_RANGE_CERTIFICATE_MATCH = 0,
    AGXW_READ_RANGE_CERTIFICATE_COLD = 1,
    AGXW_READ_RANGE_CERTIFICATE_UAT_CHANGED = 2,
    AGXW_READ_RANGE_CERTIFICATE_PROCESS_CHANGED = 3,
    AGXW_READ_RANGE_CERTIFICATE_BINDING_CHANGED = 4,
    AGXW_READ_RANGE_CERTIFICATE_SHADOW_CHANGED = 5,
    AGXW_READ_RANGE_CERTIFICATE_INVALID = -1,
};

#define AGXW_READ_RANGE_CERTIFICATE_WAYS 4u

struct agxw_read_range_certificate_entry {
    uint64_t gpu_va;     /* native-page-aligned first byte; nonzero */
    uint64_t length;     /* native-page-aligned certified interval */
    uint64_t page_count; /* length / native page size */
    uint32_t last_used;
    uint32_t reserved;
};

struct agxw_read_range_certificate_table {
    struct agxw_read_range_certificate_entry *entries;
    uint32_t capacity;
    uint32_t live;       /* packed sorted entries in [0, live) */
    uint32_t use_serial;
    uint32_t reserved;
};

int agxw_read_range_certificate_key_match(
    const struct agxw_read_range_certificate_key *cached_key,
    const struct agxw_read_range_certificate_key *requested_key,
    enum agxw_read_range_certificate_match *miss_reason);

int agxw_read_range_certificate_table_init(
    struct agxw_read_range_certificate_table *table,
    struct agxw_read_range_certificate_entry *entries,
    uint32_t capacity);

void agxw_read_range_certificate_table_reset(
    struct agxw_read_range_certificate_table *table);

int agxw_read_range_certificate_lookup(
    struct agxw_read_range_certificate_table *table,
    uint64_t gpu_va, uint64_t length, uint64_t *page_count);

int agxw_read_range_certificate_lookup_prefix(
    struct agxw_read_range_certificate_table *table,
    uint64_t gpu_va, uint64_t max_length,
    uint64_t *covered_length, uint64_t *page_count);

int agxw_read_range_certificate_publish(
    struct agxw_read_range_certificate_table *table,
    uint64_t gpu_va, uint64_t length, uint64_t page_count,
    int *inserted);

#define AGXW_WC_PAGE_CERTIFICATE_WAYS 4u

struct agxw_wc_page_certificate_entry {
    uint64_t gpu_va;
    uint64_t physical_address;
    uint32_t last_used;
    uint32_t reserved;
};

struct agxw_wc_page_certificate_table {
    struct agxw_wc_page_certificate_entry *entries;
    uint32_t capacity;
    uint32_t live;
    uint32_t use_serial;
    uint32_t reserved;
};

int agxw_wc_binding_certificate_key_match(
    const struct agxw_wc_binding_certificate_key *cached_key,
    const struct agxw_wc_binding_certificate_key *requested_key,
    enum agxw_wc_binding_certificate_match *miss_reason);

int agxw_wc_binding_certificate_pages_eligible(
    uint64_t pages, uint64_t direct_pages, uint64_t shadow_pages,
    uint64_t unmapped_pages, uint64_t writeback_pages,
    uint64_t writecombined_pages);

int agxw_wc_page_certificate_table_init(
    struct agxw_wc_page_certificate_table *table,
    struct agxw_wc_page_certificate_entry *entries,
    uint32_t capacity);

void agxw_wc_page_certificate_table_reset(
    struct agxw_wc_page_certificate_table *table);

int agxw_wc_page_certificate_lookup(
    struct agxw_wc_page_certificate_table *table,
    uint64_t gpu_va, uint64_t *physical_address);

int agxw_wc_page_certificate_publish(
    struct agxw_wc_page_certificate_table *table,
    uint64_t gpu_va, uint64_t physical_address, int *inserted);

int agxw_direct_binding_registry_init(
    struct agxw_direct_binding_registry *registry,
    struct agxw_direct_binding_entry *bindings,
    uint32_t binding_capacity,
    struct agxw_direct_pfn_entry *pfns,
    uint32_t pfn_capacity);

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
    struct agxw_direct_binding_entry *replaced_entry_out);

int agxw_direct_binding_registry_publish(
    struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uintptr_t allocation_cookie,
    uint64_t allocation_generation,
    uint64_t physical_address,
    enum agxw_direct_cache_class cache_class,
    uint64_t *binding_generation);

int agxw_direct_binding_registry_remove_ex(
    struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    struct agxw_direct_binding_entry *removed_entry_out);

int agxw_direct_binding_registry_remove(
    struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key);

int agxw_direct_binding_registry_remove_slot(
    struct agxw_direct_binding_registry *registry,
    uint32_t slot);

uint32_t agxw_direct_binding_registry_remove_process(
    struct agxw_direct_binding_registry *registry,
    uintptr_t process_cookie,
    uint64_t process_generation);

uint32_t agxw_direct_binding_registry_remove_allocation(
    struct agxw_direct_binding_registry *registry,
    uintptr_t allocation_cookie,
    uint64_t allocation_generation);

int agxw_direct_binding_registry_lookup(
    const struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uint64_t physical_address,
    enum agxw_direct_cache_class *cache_class,
    uint64_t *binding_generation,
    uintptr_t *allocation_cookie,
    uint64_t *allocation_generation);

/* Look up an exact process/GPU-VA binding when the caller does not yet know
 * its physical address. The native-page cross-index still has to validate the
 * binding's physical page before any identity is returned. */
int agxw_direct_binding_registry_lookup_key(
    const struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key,
    uint64_t *physical_address,
    enum agxw_direct_cache_class *cache_class,
    uint64_t *binding_generation,
    uintptr_t *allocation_cookie,
    uint64_t *allocation_generation);

/* Returns 1 if the exact native page or existing VA binding is currently also
 * referenced with the opposite CPU cache class, 0 if it is not, and a negative
 * result for malformed registry state. Because binding physical addresses are
 * 16-KiB aligned, sharing a 4-KiB PFN and sharing the native page are the same
 * question. */
int agxw_direct_binding_registry_pfn_conflicts(
    const struct agxw_direct_binding_registry *registry,
    uint64_t physical_address,
    enum agxw_direct_cache_class cache_class);

int agxw_direct_binding_registry_key_conflicts(
    const struct agxw_direct_binding_registry *registry,
    const struct agxw_direct_binding_key *key);

int agxw_direct_binding_registry_rehash(
    struct agxw_direct_binding_registry *destination,
    const struct agxw_direct_binding_registry *source);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_DIRECT_BINDING_H */
