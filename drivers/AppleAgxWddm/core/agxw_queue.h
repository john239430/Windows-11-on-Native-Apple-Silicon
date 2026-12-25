/* SPDX-License-Identifier: MIT */
#ifndef AGXW_QUEUE_H
#define AGXW_QUEUE_H

/*
 * Persistent G14X queue graph usable by WDDM CreateContext.
 *
 * Queue::new() owns both the three WorkQueues and one persistent Buffer/TVB
 * object.  The latter is not per-submission: every overlapping render Scene
 * reuses it, and InitBuffer names its page/block lists and active slot.  Keep
 * the original 16 queue-object indices stable for the compute path, with the
 * five global Buffer objects and ten per-VM Buffer objects in explicit side
 * plans.  The bytes are initialized by the same source-pinned cores used by
 * AppleAgxGpu.
 */

#include <stddef.h>
#include <stdint.h>

#include "agxw_contract.h"
#include "agx_event_backing.h"
#include "agx_buffer_backing.h"
#include "agx_heap_set.h"
#include "agx_queue_memory.h"
#include "agx_queue_backing.h"
#include "agx_vm_heap.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_QUEUE_OBJECT_COUNT 16u
#define AGXW_QUEUE_EVENT_OBJECT_COUNT 2u
#define AGXW_QUEUE_BUFFER_OBJECT_COUNT 5u
#define AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT \
    NTASI_AGX_QUEUE_MEMORY_VM_COUNT
#define AGXW_QUEUE_NO_PIPE UINT8_MAX

/* A read snapshot records allocation identity, not one entry per native PTE.
 * Eight entries covers the measured common case. Growth remains bounded by
 * the adapter allocation admission limit. */
#define AGXW_READ_RETENTION_INLINE_CAPACITY 8u
#define AGXW_READ_RETENTION_MAX_CAPACITY 4096u

#define AGXW_STATS_MSG_TAG_POWER_OFF UINT32_C(0x03)
#define AGXW_POWERED_QUEUE_CAPACITY 96u

struct agxw_powered_queue_entry {
    struct ntasi_agx_heap_token
        tokens[NTASI_AGX_HEAP_CLASS_COUNT][AGXW_QUEUE_OBJECT_COUNT];
    uint32_t token_count[NTASI_AGX_HEAP_CLASS_COUNT];
};

struct agxw_powered_queue_ring {
    struct agxw_powered_queue_entry entries[AGXW_POWERED_QUEUE_CAPACITY];
    uint32_t head;
    uint32_t count;
};

enum agxw_queue_status {
    AGXW_QUEUE_OK = 0,
    AGXW_QUEUE_ERR_ARGUMENT = -1,
    AGXW_QUEUE_ERR_LAYOUT = -2,
    AGXW_QUEUE_ERR_BACKING = -3,
    AGXW_QUEUE_ERR_ID_EXHAUSTED = -4
};

#define AGXW_QUEUE_ROLE_NOTIFIER_LIST NTASI_AGX_QUEUE_MEMORY_NOTIFIER_LIST
#define AGXW_QUEUE_ROLE_THRESHOLD NTASI_AGX_QUEUE_MEMORY_THRESHOLD
#define AGXW_QUEUE_ROLE_NOTIFIER NTASI_AGX_QUEUE_MEMORY_NOTIFIER
#define AGXW_QUEUE_ROLE_GPU_CONTEXT NTASI_AGX_QUEUE_MEMORY_GPU_CONTEXT
#define AGXW_QUEUE_ROLE_PIPE_GPU_BUFFER NTASI_AGX_QUEUE_MEMORY_PIPE_GPU_BUFFER
#define AGXW_QUEUE_ROLE_PIPE_RING_STATE NTASI_AGX_QUEUE_MEMORY_PIPE_RING_STATE
#define AGXW_QUEUE_ROLE_PIPE_RING NTASI_AGX_QUEUE_MEMORY_PIPE_RING
#define AGXW_QUEUE_ROLE_PIPE_INFO NTASI_AGX_QUEUE_MEMORY_PIPE_INFO

enum agxw_queue_buffer_role {
    AGXW_QUEUE_BUFFER_ROLE_BLOCK_CONTROL =
        NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_CONTROL,
    AGXW_QUEUE_BUFFER_ROLE_COUNTER =
        NTASI_AGX_QUEUE_MEMORY_BUFFER_COUNTER,
    AGXW_QUEUE_BUFFER_ROLE_INFO =
        NTASI_AGX_QUEUE_MEMORY_BUFFER_INFO,
    AGXW_QUEUE_BUFFER_ROLE_KERNEL =
        NTASI_AGX_QUEUE_MEMORY_BUFFER_KERNEL,
    AGXW_QUEUE_BUFFER_ROLE_STATS =
        NTASI_AGX_QUEUE_MEMORY_BUFFER_STATS
};

struct agxw_queue_object_spec {
    uint64_t size;
    uint64_t alignment;
    uint16_t role;
    uint8_t heap_class;
    uint8_t pipe;
};

struct agxw_queue_object_view {
    uint64_t dva;
    uint8_t *cpu;
    size_t size;
    uint16_t role;
    uint8_t heap_class;
    uint8_t pipe;
};

struct agxw_queue_vm_object_spec {
    uint64_t size;
    uint64_t alignment;
    uint16_t role;
    uint8_t heap_class;
    uint8_t reserved;
    uint16_t instance;
    uint16_t reserved2;
};

struct agxw_queue_vm_object_view {
    uint64_t dva;
    uint8_t *cpu;
    size_t size;
    uint16_t role;
    uint8_t heap_class;
    uint8_t reserved;
    uint16_t instance;
    uint16_t reserved2;
};

struct agxw_queue_materialized {
    struct ntasi_agx_g14x_queue_backing_config config;
};

struct agxw_queue_buffer_materialized {
    struct ntasi_agx_g14x_buffer_backing_config config;
    uint64_t info_dva;
    uint64_t kernel_dva;
    uint64_t stats_dva;
    uint32_t tvb_block_count;
    uint32_t reserved;
};

enum agxw_read_retention_resolve {
    AGXW_READ_RETENTION_SHADOW = 0,
    AGXW_READ_RETENTION_DIRECT = 1,
};

enum agxw_read_retention_status {
    AGXW_READ_RETENTION_OK = 0,
    AGXW_READ_RETENTION_ERR_ARGUMENT = -1,
    AGXW_READ_RETENTION_ERR_STATE = -2,
    AGXW_READ_RETENTION_ERR_CAPACITY = -3,
    AGXW_READ_RETENTION_ERR_NOMEM = -4,
};

/* The mapping reference keeps an allocation identity valid while a VM epoch
 * is cached. It must not block paging. The submission reference is acquired
 * only while at least one firmware submission borrows the snapshot, and is
 * released when the last borrower completes. */
struct agxw_read_retention_ops {
    intptr_t (*resolve)(void *context, uint64_t physical_address,
                        uintptr_t *allocation_identity);
    intptr_t (*retain_mapping)(void *context,
                               uintptr_t allocation_identity);
    intptr_t (*validate)(void *context, uintptr_t allocation_identity,
                         uint8_t active);
    void (*release_mapping)(void *context,
                            uintptr_t allocation_identity);
    intptr_t (*acquire_submission)(void *context,
                                   uintptr_t allocation_identity);
    void (*release_submission)(void *context,
                               uintptr_t allocation_identity);
    void *(*allocate)(void *context, size_t bytes);
    void (*free)(void *context, void *allocation);
};

struct agxw_read_retention {
    uintptr_t inline_allocations[AGXW_READ_RETENTION_INLINE_CAPACITY];
    uintptr_t *overflow_allocations;
    uint32_t count;
    uint32_t capacity;
    uint32_t last_index;
    uint32_t active_submissions;
};

void agxw_read_retention_init(struct agxw_read_retention *retention);
intptr_t agxw_read_retention_visit(
    struct agxw_read_retention *retention,
    const struct agxw_read_retention_ops *ops,
    void *context,
    uint64_t physical_address,
    uint8_t *retained_new_allocation);
intptr_t agxw_read_retention_visit_resolved(
    struct agxw_read_retention *retention,
    const struct agxw_read_retention_ops *ops,
    void *context,
    uintptr_t allocation_identity,
    uint8_t *retained_new_allocation);
intptr_t agxw_read_retention_validate(
    const struct agxw_read_retention *retention,
    const struct agxw_read_retention_ops *ops,
    void *context);
intptr_t agxw_read_retention_acquire_submission(
    struct agxw_read_retention *retention,
    const struct agxw_read_retention_ops *ops,
    void *context);
intptr_t agxw_read_retention_release_submission(
    struct agxw_read_retention *retention,
    const struct agxw_read_retention_ops *ops,
    void *context);
intptr_t agxw_read_retention_release(
    struct agxw_read_retention *retention,
    const struct agxw_read_retention_ops *ops,
    void *context);
int agxw_read_retention_contains(
    const struct agxw_read_retention *retention,
    uintptr_t allocation_identity);
int agxw_read_retention_key_matches(
    uintptr_t cached_vm_identity,
    uint64_t cached_mapping_generation,
    uint64_t cached_shadow_generation,
    uint8_t cached_shadow_generation_bound,
    const void *cached_ranges,
    size_t cached_range_count,
    uintptr_t requested_vm_identity,
    uint64_t requested_mapping_generation,
    uint64_t requested_shadow_generation,
    const void *requested_ranges,
    size_t requested_range_count,
    size_t range_size);
/* Return 1 when any retained half-open range intersects the mutation, 0 when
 * all are disjoint, and -1 for malformed input. Callers must treat -1 as an
 * overlap: only a complete disjointness proof may preserve cached ownership. */
int agxw_read_retention_ranges_overlap_span(
    const struct agxw_submit_read_range *ranges,
    uint32_t range_count,
    uint64_t mutation_va,
    uint64_t mutation_length);

void agxw_queue_plan_build(
    struct agxw_queue_object_spec out[AGXW_QUEUE_OBJECT_COUNT],
    bool g13);
void agxw_queue_event_plan_build(
    struct agxw_queue_object_spec out[AGXW_QUEUE_EVENT_OBJECT_COUNT]);
void agxw_queue_buffer_plan_build(
    struct agxw_queue_object_spec out[AGXW_QUEUE_BUFFER_OBJECT_COUNT]);
int agxw_queue_heap_node_requirements(
    const struct agxw_queue_object_spec *specs,
    uint32_t count,
    uint32_t required[NTASI_AGX_HEAP_CLASS_COUNT]);
void agxw_queue_buffer_vm_plan_build(
    struct agxw_queue_vm_object_spec
        out[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT]);

/* Reserve one firmware-global Queue identity. IDs 0 and 1 are reserved by
 * Asahi; the counter is intentionally 64-bit so 32-bit exhaustion cannot
 * wrap into an older live identity. */
int agxw_queue_firmware_id_reserve(
    uint64_t *next_id, uint32_t *out_id);

int agxw_queue_materialize(
    uint32_t queue_id,
    uint32_t priority,
    const struct agxw_queue_object_view views[AGXW_QUEUE_OBJECT_COUNT],
    bool g13,
    struct agxw_queue_materialized *out);

int agxw_queue_event_materialize(
    const struct agxw_queue_object_view
        views[AGXW_QUEUE_EVENT_OBJECT_COUNT],
    struct ntasi_agx_event_backing_config *out);

int agxw_queue_buffer_materialize(
    const struct agxw_queue_object_view
        global_views[AGXW_QUEUE_BUFFER_OBJECT_COUNT],
    const struct agxw_queue_vm_object_view
        vm_views[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT],
    bool g13,
    struct agxw_queue_buffer_materialized *out);

bool agxw_stats_ring_has_power_off(
    const void *ring_base,
    size_t ring_bytes,
    uint32_t item_size,
    uint32_t entry_count,
    uint32_t before_rptr,
    uint32_t advanced);

void agxw_powered_queue_ring_init(struct agxw_powered_queue_ring *ring);

int agxw_powered_queue_evict_oldest(
    struct agxw_powered_queue_ring *ring,
    struct ntasi_agx_heap_set *heaps);

int agxw_powered_queue_push(
    struct agxw_powered_queue_ring *ring,
    struct ntasi_agx_heap_set *heaps,
    struct ntasi_agx_heap_transaction *transaction);

int agxw_powered_queue_drain_all(
    struct agxw_powered_queue_ring *ring,
    struct ntasi_agx_heap_set *heaps,
    bool discard_unobserved);

bool agxw_queue_drain_cold_compute(uint32_t generation, uint8_t new_pipes);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_QUEUE_H */
