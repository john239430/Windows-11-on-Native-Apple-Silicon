/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_HEAP_H
#define NTASI_AGX_HEAP_H

/*
 * Fixed-capacity firmware/GPU heap state machine derived from Linux Asahi's
 * alloc.rs HeapAllocator. It models mapped backing-block growth, minimum
 * alignment, CPU-map guard pages, unpublished rollback, and the firmware
 * cache quarantine used by the private and GPU-RO heaps. It allocates DVAs
 * only; the platform layer owns physical pages, UAT mappings, and CPU VAs.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NTASI_AGX_HEAP_MAX_BLOCKS 128u
#define NTASI_AGX_HEAP_MAX_NODES 2048u
#define NTASI_AGX_HEAP_FREE_WORDS (NTASI_AGX_HEAP_MAX_NODES / 64u)
#define NTASI_AGX_HEAP_SLOT_NONE UINT16_MAX

#if (NTASI_AGX_HEAP_MAX_NODES % 64u) != 0 || \
    NTASI_AGX_HEAP_FREE_WORDS >= 64u
#error "AGX heap free-slot bitmap constants are inconsistent"
#endif

enum ntasi_agx_heap_status {
    NTASI_AGX_HEAP_OK = 0,
    NTASI_AGX_HEAP_ERR_ARGUMENT = -1,
    NTASI_AGX_HEAP_ERR_RANGE = -2,
    NTASI_AGX_HEAP_ERR_CAPACITY = -3,
    NTASI_AGX_HEAP_ERR_STALE = -4,
    NTASI_AGX_HEAP_ERR_STATE = -5,
};

enum ntasi_agx_heap_node_state {
    NTASI_AGX_HEAP_NODE_FREE = 0,
    NTASI_AGX_HEAP_NODE_RESERVED = 1,
    NTASI_AGX_HEAP_NODE_PUBLISHED = 2,
    NTASI_AGX_HEAP_NODE_QUARANTINED = 3,
};

struct ntasi_agx_heap_config {
    uint64_t base;
    uint64_t end; /* exclusive */
    uint64_t page_size;
    uint64_t min_alignment;
    uint64_t block_size;
    bool cpu_mapped;
    bool keep_garbage;
};

struct ntasi_agx_heap_token {
    uint16_t slot;
    uint16_t reserved;
    uint32_t generation;
};

struct ntasi_agx_heap_allocation {
    struct ntasi_agx_heap_token token;
    uint64_t dva;
    uint64_t size;      /* aligned reserved extent */
    uint64_t real_size; /* caller-requested bytes */
    uint16_t block;
};

struct ntasi_agx_heap_block {
    uint64_t dva;
    uint64_t size; /* mapped bytes; excludes trailing CPU guard */
};

struct ntasi_agx_heap_node {
    uint64_t dva;
    uint64_t size;
    uint64_t real_size;
    uint64_t reservation_sequence;
    uint64_t quarantine_sequence;
    uint32_t generation;
    uint16_t block;
    uint8_t state;
};

struct ntasi_agx_heap {
    struct ntasi_agx_heap_config config;
    uint64_t top;
    uint64_t allocated_bytes;
    uint64_t quarantined_bytes;
    uint64_t next_reservation_sequence;
    uint64_t next_quarantine_sequence;
    uint64_t lifecycle_epoch;
    uint64_t reserve_calls;
    uint64_t reserve_node_scans;
    uint64_t reserve_gap_scans;
    uint64_t reserve_free_slot_scans;
    bool reserve_census;
    uint32_t block_count;
    uint32_t active_count;
    uint32_t quarantine_count;
    struct ntasi_agx_heap_block blocks[NTASI_AGX_HEAP_MAX_BLOCKS];
    struct ntasi_agx_heap_node nodes[NTASI_AGX_HEAP_MAX_NODES];

    /*
     * Host-only indexes. The heap object is private to one compiled driver and
     * every owner allocates it with sizeof. Tokens, allocations, backing
     * requests, and all firmware-visible data keep their exact ABI.
     *
     * The two-level bitmap returns the lowest free token slot without a
     * 512-node scan. The DVA links cover every non-free node, including
     * quarantined nodes, in ascending address order. The quarantine links
     * preserve retirement order without searching for the oldest object.
     */
    uint64_t free_slot_summary;
    uint64_t free_slot_words[NTASI_AGX_HEAP_FREE_WORDS];
    uint16_t occupied_head;
    uint16_t occupied_tail;
    uint16_t quarantine_head;
    uint16_t quarantine_tail;
    uint16_t dva_next[NTASI_AGX_HEAP_MAX_NODES];
    uint16_t dva_previous[NTASI_AGX_HEAP_MAX_NODES];
    uint16_t quarantine_next[NTASI_AGX_HEAP_MAX_NODES];
    uint64_t gap_before_summary;
    uint64_t gap_before_words[NTASI_AGX_HEAP_FREE_WORDS];
    uint64_t block_tail_gap_words[2];
    uint16_t block_last_node[NTASI_AGX_HEAP_MAX_BLOCKS];
};

/* Captures the heap-growth boundary before a platform transaction begins.
 * The platform may reserve several objects, map every newly appended backing
 * block, and either publish the objects or atomically roll all of them back.
 * Callers must serialize all heap operations while a checkpoint is live. */
struct ntasi_agx_heap_checkpoint {
    uint64_t top;
    uint64_t reservation_sequence;
    uint64_t lifecycle_epoch;
    uint32_t block_count;
    uint32_t reserved;
};

int ntasi_agx_heap_init(struct ntasi_agx_heap *heap,
                        const struct ntasi_agx_heap_config *config);

/* Reserves a DVA but does not make it firmware-visible. A caller may abort
 * this token immediately without quarantine until publish succeeds. */
int ntasi_agx_heap_reserve(struct ntasi_agx_heap *heap, uint64_t size,
                           uint64_t alignment,
                           struct ntasi_agx_heap_allocation *out);

int ntasi_agx_heap_checkpoint(
    const struct ntasi_agx_heap *heap,
    struct ntasi_agx_heap_checkpoint *out);

/* Aborts exactly the complete set of reservations made since checkpoint and
 * removes any backing-block descriptions appended for them. The platform
 * must unmap/free corresponding physical backing before calling this API.
 * No state changes if the token set is incomplete, stale, or published. */
int ntasi_agx_heap_rollback_to_checkpoint(
    struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_checkpoint *checkpoint,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count);

/* Read-only half of rollback_to_checkpoint, exposed so a transaction spanning
 * several independent heaps can preflight every heap before mutating any. */
int ntasi_agx_heap_validate_rollback(
    const struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_checkpoint *checkpoint,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count);

int ntasi_agx_heap_validate_tokens(
    const struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count,
    enum ntasi_agx_heap_node_state required_state);

/* Validates the complete token set before changing any node. */
int ntasi_agx_heap_publish_many(
    struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count);

/* Rolls back only unpublished reservations. The complete set is preflighted
 * so an invalid later token cannot partially abort earlier reservations. */
int ntasi_agx_heap_abort_many(
    struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count);

/* Frees an exact published token set without entering firmware-cache
 * quarantine. This is legal only when the platform can prove no pointer to
 * any token crossed a firmware visibility boundary. The complete set is
 * preflighted before mutation. */
int ntasi_agx_heap_discard_published_unobserved_many(
    struct ntasi_agx_heap *heap,
    const struct ntasi_agx_heap_token *tokens,
    uint32_t count);

/* Retires a published allocation. keep_garbage heaps quarantine its address
 * until a proven firmware cache flush calls collect_garbage. */
int ntasi_agx_heap_retire(struct ntasi_agx_heap *heap,
                          struct ntasi_agx_heap_token token);

/* Releases up to count oldest quarantined nodes after cache invalidation.
 * count==UINT32_MAX collects the entire quarantine. */
uint32_t ntasi_agx_heap_collect_garbage(struct ntasi_agx_heap *heap,
                                        uint32_t count);

int ntasi_agx_heap_lookup(const struct ntasi_agx_heap *heap,
                          struct ntasi_agx_heap_token token,
                          struct ntasi_agx_heap_allocation *out,
                          enum ntasi_agx_heap_node_state *state_out);

#endif /* NTASI_AGX_HEAP_H */
