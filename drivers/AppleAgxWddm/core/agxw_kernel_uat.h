/* SPDX-License-Identifier: MIT */
#ifndef AGXW_KERNEL_UAT_H
#define AGXW_KERNEL_UAT_H

/*
 * Context-0 kernel UAT mapper.
 *
 * The mapper owns L2/L3 page-table pages below two externally owned L1 roots
 * and journals an entire multi-page mutation before publishing one ASID-zero
 * TLBI. Capacity covers the complete G14X firmware graph: RTKit buffers,
 * initdata (including BufferManager's second alias), HwDataB MMIO/SRAM aliases,
 * and later kernel-heap backing. Platform code still validates each mapping
 * against a typed, non-overlapping DVA/protection class.
 */

#include <stddef.h>
#include <stdint.h>

#include "agx_uat.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_KERNEL_UAT_MAX_TABLES 256u
#define AGXW_KERNEL_UAT_MAX_MAPPINGS 512u
/* One caller-owned validated hint per possible table keeps repeated CPU-alias
 * resolution O(1). Keeping this outside the mapper preserves the mapper's
 * frozen embedding layout. */
#define AGXW_KERNEL_UAT_TABLE_LOOKUP_SLOTS 256u

enum agxw_kernel_uat_status {
    AGXW_KERNEL_UAT_OK = 0,
    AGXW_KERNEL_UAT_ERR_ARGUMENT = -1,
    AGXW_KERNEL_UAT_ERR_PLATFORM_UNAVAILABLE = -2,
    AGXW_KERNEL_UAT_ERR_NOT_CONFIGURED = -3,
    AGXW_KERNEL_UAT_ERR_STATE = -4,
    AGXW_KERNEL_UAT_ERR_NO_SPACE = -5,
    AGXW_KERNEL_UAT_ERR_CONFLICT = -6,
    AGXW_KERNEL_UAT_ERR_NOT_FOUND = -7,
    AGXW_KERNEL_UAT_ERR_CORE = -8,
    AGXW_KERNEL_UAT_ERR_PLATFORM = -9,
    AGXW_KERNEL_UAT_ERR_ROLLBACK = -10,
    AGXW_KERNEL_UAT_ERR_RECOVERY_REQUIRED = -11
};

struct agxw_kernel_uat_page {
    uint64_t physical_address;
    uint64_t cpu_cookie;
    uint64_t platform_cookie;
};

typedef int32_t (*agxw_kernel_uat_allocate_page_fn)(
    void *context, uint32_t level, struct agxw_kernel_uat_page *out_page);
typedef void (*agxw_kernel_uat_free_page_fn)(
    void *context, const struct agxw_kernel_uat_page *page);
typedef int32_t (*agxw_kernel_uat_read64_fn)(
    void *context, const struct agxw_kernel_uat_page *page,
    uint32_t offset, uint64_t *out_value);
typedef int32_t (*agxw_kernel_uat_write64_fn)(
    void *context, const struct agxw_kernel_uat_page *page,
    uint32_t offset, uint64_t value);
typedef void (*agxw_kernel_uat_sync_fn)(void *context);
/* Optional resolver for externally owned page-table pages discovered while
 * walking a root the mapper does not own (for example a VidMm TTBR0). The
 * returned page is borrowed: the mapper may read/write it but never frees it. */
typedef int32_t (*agxw_kernel_uat_resolve_page_fn)(
    void *context, uint64_t physical_address,
    struct agxw_kernel_uat_page *out_page);

struct agxw_kernel_uat_ops {
    void *context;
    agxw_kernel_uat_allocate_page_fn allocate_page;
    agxw_kernel_uat_free_page_fn free_page;
    agxw_kernel_uat_read64_fn read64;
    agxw_kernel_uat_write64_fn write64;
    agxw_kernel_uat_sync_fn sync_tlbi;
    agxw_kernel_uat_resolve_page_fn resolve_page;
};

struct agxw_kernel_uat_table {
    struct agxw_kernel_uat_page page;
    uint8_t level;
    uint8_t in_use;
    uint8_t owned;
    uint8_t transaction_existing;
    uint8_t transaction_deferred_free;
    /* Consumes existing 3-byte tail padding (sizeof stays 32 B, preserving
     * AGXW_ADAPTER crash-snapshot layout):
     *   lookup_hint/lookup_valid: 256-slot direct-mapped table index cache.
     *   batch_flags (tables[0] only): bit 0 = batch active, bit 1 = TLBI pending. */
    uint8_t lookup_hint;
    uint8_t lookup_valid;
    uint8_t batch_flags;
};

/* Packed 8-byte ownership record so AGXW_KERNEL_UAT_MAX_MAPPINGS=512 keeps
 * the exact same 4096-byte footprint inside struct agxw_kernel_uat_mapper
 * (preserving the frozen AGXW_ADAPTER crash-snapshot layout):
 *   bit  63     : in_use (0 => entire entry is 0 when unused)
 *   bits 62..35 : page_count (28 bits; 1..(2^28 - 1))
 *   bits 34..0  : signed 35-bit 16-KiB VPN (bit 34 == VA bit 48; covers full
 *                 48-bit lower [0, 2^48) and upper [2^64 - 2^48, 2^64) halves) */
struct agxw_kernel_uat_mapping {
    uint64_t packed;
};

struct agxw_kernel_uat_table_lookup {
    /* Encoded table index plus one. Zero means no hint. */
    uint16_t entries[AGXW_KERNEL_UAT_TABLE_LOOKUP_SLOTS];
};

struct agxw_kernel_uat_mapper {
    struct agxw_kernel_uat_ops ops;
    struct agxw_kernel_uat_table tables[AGXW_KERNEL_UAT_MAX_TABLES];
    struct agxw_kernel_uat_mapping mappings[AGXW_KERNEL_UAT_MAX_MAPPINGS];
    uint64_t ttbr[2];
    uint64_t allowed_start;
    uint64_t allowed_limit;
    int32_t platform_status;
    uint32_t table_count;
    uint32_t mapping_count;
    uint8_t configured;
    uint8_t transaction_active;
    /* G17 also latches allocator ambiguity; retained table descriptors are
     * recorded with owned=0 and must not be freed without external recovery. */
    uint8_t recovery_required;
    /* Consumes existing tail padding; embedded adapter offsets stay stable. */
    uint8_t geometry_id; /* 0 = legacy G14, 1 = 42/42, 2 = 39/40, 3 = 39/42 */
};

void agxw_kernel_uat_init(struct agxw_kernel_uat_mapper *mapper,
                          const struct agxw_kernel_uat_ops *ops);

int agxw_kernel_uat_configure(
    struct agxw_kernel_uat_mapper *mapper,
    const struct agxw_kernel_uat_page *ttbr0_root,
    const struct agxw_kernel_uat_page *ttbr1_root,
    uint64_t allowed_start, uint64_t allowed_limit);
int agxw_kernel_uat_unconfigure(struct agxw_kernel_uat_mapper *mapper);
int agxw_kernel_uat_configure_geometry(struct agxw_kernel_uat_mapper *mapper,
                                       const struct agxw_kernel_uat_page *ttbr0_root,
                                       const struct agxw_kernel_uat_page *ttbr1_root,
                                       uint64_t allowed_start, uint64_t allowed_limit,
                                       const struct ntasi_agx_uat_params *geometry);
int agxw_kernel_uat_translate(struct agxw_kernel_uat_mapper *mapper,
                              uint64_t device_address, uint64_t *physical,
                              uint64_t *pte);

/* Resolve one already-tracked table span to its platform CPU cookie. This is
 * read-only and never imports or allocates a table; callers use it while the
 * platform lock that serializes mapper mutation is held. */
int agxw_kernel_uat_resolve_cpu_span(
    const struct agxw_kernel_uat_mapper *mapper, uint64_t physical_address,
    size_t size, uint64_t *cpu_cookie);
/* Identical authoritative resolution with a caller-owned direct hint. Every
 * hit validates the live table record and exact 16-KiB physical page; stale
 * or colliding hints take the ledger fallback and can only lose speed. */
int agxw_kernel_uat_resolve_cpu_span_cached(
    const struct agxw_kernel_uat_mapper *mapper,
    struct agxw_kernel_uat_table_lookup *lookup,
    uint64_t physical_address, size_t size, uint64_t *cpu_cookie);

/* journal_count must be at least page_count. Callers choose the allocation
 * policy; the portable core never performs an unbounded hidden allocation. */
int agxw_kernel_uat_map_pages(
    struct agxw_kernel_uat_mapper *mapper, uint64_t device_address,
    const uint64_t *physical_pages, uint32_t page_count,
    const struct ntasi_agx_uat_prot *protection,
    struct ntasi_agx_uat_path_snapshot *journal, size_t journal_count);
/* Reassert one already-owned mapping after an external page-table owner has
 * replaced a parent descriptor. The ownership record must match exactly;
 * identical live leaves are no-ops and a different live leaf is a conflict. */
int agxw_kernel_uat_reconcile_pages(
    struct agxw_kernel_uat_mapper *mapper, uint64_t device_address,
    const uint64_t *physical_pages, uint32_t page_count,
    const struct ntasi_agx_uat_prot *protection,
    struct ntasi_agx_uat_path_snapshot *journal, size_t journal_count);
/* Record an externally populated mapping (for example identical driver pool
 * leaves already mapped in shared process page tables) so later reconcile calls
 * can reassert it. An exact existing record is a no-op returning OK; an
 * overlapping different range returns ERR_CONFLICT. */
int agxw_kernel_uat_adopt_mapping(
    struct agxw_kernel_uat_mapper *mapper, uint64_t device_address,
    uint32_t page_count);
/* Link (or reclaim) the L2/L3 tables covering each page without a leaf and
 * without an ownership record. Unlink skips pages that hold a mapping record;
 * unmap of empty tables is the same reclaim the core performs on unmap. */
int agxw_kernel_uat_link_tables(
    struct agxw_kernel_uat_mapper *mapper, const uint64_t *device_addresses,
    uint32_t count, struct ntasi_agx_uat_path_snapshot *journal,
    size_t journal_count);
int agxw_kernel_uat_unlink_tables(
    struct agxw_kernel_uat_mapper *mapper, const uint64_t *device_addresses,
    uint32_t count, struct ntasi_agx_uat_path_snapshot *journal,
    size_t journal_count);
int agxw_kernel_uat_unmap_pages(
    struct agxw_kernel_uat_mapper *mapper, uint64_t device_address,
    uint32_t page_count, struct ntasi_agx_uat_path_snapshot *journal,
    size_t journal_count);

/* Optional batched-TLBI scope: while active, commits that do not release
 * deferred-free tables defer ops.sync_tlbi until agxw_kernel_uat_batch_end().
 * Rollbacks and deferred-free commits always flush immediately. */
void agxw_kernel_uat_batch_begin(struct agxw_kernel_uat_mapper *mapper);
void agxw_kernel_uat_batch_end(struct agxw_kernel_uat_mapper *mapper);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_KERNEL_UAT_H */
