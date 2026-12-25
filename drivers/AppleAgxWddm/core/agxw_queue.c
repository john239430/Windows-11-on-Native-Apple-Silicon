/* SPDX-License-Identifier: MIT */

#include "agxw_queue.h"
#include "agx_queue.h"

#include <string.h>

_Static_assert(AGXW_QUEUE_OBJECT_COUNT ==
                   4u + NTASI_AGX_G14X_PIPE_COUNT * 4u,
               "queue object plan count drift");
_Static_assert(AGXW_QUEUE_EVENT_OBJECT_COUNT == 2u,
               "event object plan count drift");
_Static_assert(AGXW_QUEUE_BUFFER_OBJECT_COUNT == 5u,
               "persistent Buffer global plan count drift");
_Static_assert(AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT == 10u,
               "persistent Buffer per-VM plan count drift");
_Static_assert(AGXW_READ_RETENTION_INLINE_CAPACITY != 0u &&
                   (AGXW_READ_RETENTION_INLINE_CAPACITY &
                    (AGXW_READ_RETENTION_INLINE_CAPACITY - 1u)) == 0u,
               "read-retention inline capacity must be a power of two");
_Static_assert(AGXW_READ_RETENTION_MAX_CAPACITY >=
                   AGXW_READ_RETENTION_INLINE_CAPACITY &&
                   (AGXW_READ_RETENTION_MAX_CAPACITY &
                    (AGXW_READ_RETENTION_MAX_CAPACITY - 1u)) == 0u,
               "read-retention maximum must be a power of two");
_Static_assert((uint16_t)AGXW_QUEUE_ROLE_GPU_CONTEXT !=
                   (uint16_t)AGXW_QUEUE_BUFFER_ROLE_BLOCK_CONTROL &&
               (uint16_t)AGXW_QUEUE_ROLE_GPU_CONTEXT !=
                   (uint16_t)AGXW_QUEUE_BUFFER_ROLE_COUNTER &&
               (uint16_t)AGXW_QUEUE_ROLE_GPU_CONTEXT !=
                   (uint16_t)AGXW_QUEUE_BUFFER_ROLE_INFO &&
               (uint16_t)AGXW_QUEUE_ROLE_GPU_CONTEXT !=
                   (uint16_t)AGXW_QUEUE_BUFFER_ROLE_KERNEL &&
               (uint16_t)AGXW_QUEUE_ROLE_GPU_CONTEXT !=
                   (uint16_t)AGXW_QUEUE_BUFFER_ROLE_STATS,
               "GpuContextData role must be unique in the global heap transaction");

static void agxw_queue_add(struct agxw_queue_object_spec *out,
                           uint32_t *count, uint16_t role,
                           enum ntasi_agx_heap_class heap_class,
                           uint64_t size, uint8_t pipe)
{
    struct agxw_queue_object_spec *spec = &out[(*count)++];

    memset(spec, 0, sizeof(*spec));
    spec->size = size;
    spec->alignment = UINT64_C(0x80);
    spec->role = role;
    spec->heap_class = (uint8_t)heap_class;
    spec->pipe = pipe;
}

static uintptr_t *agxw_read_retention_entries(
    struct agxw_read_retention *retention)
{
    return retention->overflow_allocations != NULL
               ? retention->overflow_allocations
               : retention->inline_allocations;
}

static const uintptr_t *agxw_read_retention_const_entries(
    const struct agxw_read_retention *retention)
{
    return retention->overflow_allocations != NULL
               ? retention->overflow_allocations
               : retention->inline_allocations;
}

static int agxw_read_retention_state_valid(
    const struct agxw_read_retention *retention)
{
    if (retention == NULL ||
        retention->capacity < AGXW_READ_RETENTION_INLINE_CAPACITY ||
        retention->capacity > AGXW_READ_RETENTION_MAX_CAPACITY ||
        (retention->capacity & (retention->capacity - 1u)) != 0u ||
        retention->count > retention->capacity)
        return 0;
    if ((retention->count == 0u && retention->last_index != UINT32_MAX) ||
        (retention->count != 0u &&
         retention->last_index >= retention->count))
        return 0;
    if ((retention->capacity == AGXW_READ_RETENTION_INLINE_CAPACITY) !=
        (retention->overflow_allocations == NULL))
        return 0;
    return 1;
}

void agxw_read_retention_init(struct agxw_read_retention *retention)
{
    if (retention == NULL)
        return;
    memset(retention, 0, sizeof(*retention));
    retention->capacity = AGXW_READ_RETENTION_INLINE_CAPACITY;
    retention->last_index = UINT32_MAX;
}

intptr_t agxw_read_retention_visit(
    struct agxw_read_retention *retention,
    const struct agxw_read_retention_ops *ops,
    void *context,
    uint64_t physical_address,
    uint8_t *retained_new_allocation)
{
    uintptr_t allocation_identity = 0u;
    intptr_t result;

    if (retained_new_allocation != NULL)
        *retained_new_allocation = 0u;
    if (!agxw_read_retention_state_valid(retention) || ops == NULL ||
        ops->resolve == NULL || physical_address == 0u)
        return AGXW_READ_RETENTION_ERR_ARGUMENT;
    result = ops->resolve(context, physical_address, &allocation_identity);
    if (result == AGXW_READ_RETENTION_DIRECT)
        return allocation_identity == 0u ? AGXW_READ_RETENTION_OK
                                         : AGXW_READ_RETENTION_ERR_STATE;
    if (result != AGXW_READ_RETENTION_SHADOW)
        return result;
    if (allocation_identity == 0u)
        return AGXW_READ_RETENTION_ERR_STATE;
    return agxw_read_retention_visit_resolved(
        retention, ops, context, allocation_identity,
        retained_new_allocation);
}

intptr_t agxw_read_retention_visit_resolved(
    struct agxw_read_retention *retention,
    const struct agxw_read_retention_ops *ops,
    void *context,
    uintptr_t allocation_identity,
    uint8_t *retained_new_allocation)
{
    uintptr_t *entries;
    uintptr_t *prepared = NULL;
    uint32_t new_capacity = 0u;
    uint32_t index;
    intptr_t result;

    if (retained_new_allocation != NULL)
        *retained_new_allocation = 0u;
    if (!agxw_read_retention_state_valid(retention) || ops == NULL ||
        ops->retain_mapping == NULL || ops->release_mapping == NULL ||
        ops->allocate == NULL || ops->free == NULL ||
        allocation_identity == 0u || retention->active_submissions != 0u)
        return AGXW_READ_RETENTION_ERR_ARGUMENT;
    entries = agxw_read_retention_entries(retention);
    if (retention->last_index < retention->count &&
        entries[retention->last_index] == allocation_identity)
        return AGXW_READ_RETENTION_OK;
    for (index = 0u; index < retention->count; index++) {
        if (entries[index] == allocation_identity) {
            retention->last_index = index;
            return AGXW_READ_RETENTION_OK;
        }
    }
    if (retention->count == retention->capacity) {
        size_t alloc_capacity;

        if (retention->capacity == AGXW_READ_RETENTION_MAX_CAPACITY)
            return AGXW_READ_RETENTION_ERR_CAPACITY;
        new_capacity = retention->capacity * 2u;
        if (new_capacity > AGXW_READ_RETENTION_MAX_CAPACITY)
            new_capacity = AGXW_READ_RETENTION_MAX_CAPACITY;
        alloc_capacity = new_capacity;
        if (alloc_capacity > SIZE_MAX / sizeof(*prepared))
            return AGXW_READ_RETENTION_ERR_CAPACITY;
        prepared = (uintptr_t *)ops->allocate(
            context, alloc_capacity * sizeof(*prepared));
        if (prepared == NULL)
            return AGXW_READ_RETENTION_ERR_NOMEM;
        memcpy(prepared, entries,
               (size_t)retention->count * sizeof(*prepared));
    }
    result = ops->retain_mapping(context, allocation_identity);
    if (result != AGXW_READ_RETENTION_OK) {
        if (prepared != NULL)
            ops->free(context, prepared);
        return result;
    }
    if (prepared != NULL) {
        uintptr_t *old_overflow = retention->overflow_allocations;

        retention->overflow_allocations = prepared;
        retention->capacity = new_capacity;
        entries = prepared;
        if (old_overflow != NULL)
            ops->free(context, old_overflow);
    }
    entries[retention->count] = allocation_identity;
    retention->last_index = retention->count;
    retention->count++;
    if (retained_new_allocation != NULL)
        *retained_new_allocation = 1u;
    return AGXW_READ_RETENTION_OK;
}

intptr_t agxw_read_retention_validate(
    const struct agxw_read_retention *retention,
    const struct agxw_read_retention_ops *ops,
    void *context)
{
    const uintptr_t *entries;
    uint32_t index;

    if (!agxw_read_retention_state_valid(retention) || ops == NULL ||
        ops->validate == NULL)
        return AGXW_READ_RETENTION_ERR_ARGUMENT;
    entries = agxw_read_retention_const_entries(retention);
    for (index = 0u; index < retention->count; index++) {
        intptr_t result = ops->validate(
            context, entries[index],
            retention->active_submissions != 0u ? 1u : 0u);

        if (result != AGXW_READ_RETENTION_OK)
            return result;
    }
    return AGXW_READ_RETENTION_OK;
}

intptr_t agxw_read_retention_acquire_submission(
    struct agxw_read_retention *retention,
    const struct agxw_read_retention_ops *ops,
    void *context)
{
    const uintptr_t *entries;
    uint32_t index;

    if (!agxw_read_retention_state_valid(retention) || ops == NULL ||
        ops->acquire_submission == NULL ||
        ops->release_submission == NULL)
        return AGXW_READ_RETENTION_ERR_ARGUMENT;
    if (retention->active_submissions == UINT32_MAX)
        return AGXW_READ_RETENTION_ERR_CAPACITY;
    if (retention->active_submissions != 0u) {
        retention->active_submissions++;
        return AGXW_READ_RETENTION_OK;
    }
    entries = agxw_read_retention_const_entries(retention);
    for (index = 0u; index < retention->count; index++) {
        intptr_t result =
            ops->acquire_submission(context, entries[index]);

        if (result == AGXW_READ_RETENTION_OK)
            continue;
        while (index != 0u) {
            index--;
            ops->release_submission(context, entries[index]);
        }
        return result;
    }
    retention->active_submissions = 1u;
    return AGXW_READ_RETENTION_OK;
}

intptr_t agxw_read_retention_release_submission(
    struct agxw_read_retention *retention,
    const struct agxw_read_retention_ops *ops,
    void *context)
{
    const uintptr_t *entries;
    uint32_t index;

    if (!agxw_read_retention_state_valid(retention) || ops == NULL ||
        ops->release_submission == NULL ||
        retention->active_submissions == 0u)
        return AGXW_READ_RETENTION_ERR_ARGUMENT;
    retention->active_submissions--;
    if (retention->active_submissions != 0u)
        return AGXW_READ_RETENTION_OK;
    entries = agxw_read_retention_const_entries(retention);
    for (index = retention->count; index != 0u; index--)
        ops->release_submission(context, entries[index - 1u]);
    return AGXW_READ_RETENTION_OK;
}

intptr_t agxw_read_retention_release(
    struct agxw_read_retention *retention,
    const struct agxw_read_retention_ops *ops,
    void *context)
{
    uintptr_t *entries;
    uint32_t index;

    if (!agxw_read_retention_state_valid(retention) || ops == NULL ||
        ops->release_mapping == NULL || ops->free == NULL ||
        retention->active_submissions != 0u)
        return AGXW_READ_RETENTION_ERR_ARGUMENT;
    entries = agxw_read_retention_entries(retention);
    for (index = retention->count; index != 0u; index--)
        ops->release_mapping(context, entries[index - 1u]);
    if (retention->overflow_allocations != NULL)
        ops->free(context, retention->overflow_allocations);
    agxw_read_retention_init(retention);
    return AGXW_READ_RETENTION_OK;
}

int agxw_read_retention_contains(
    const struct agxw_read_retention *retention,
    uintptr_t allocation_identity)
{
    const uintptr_t *entries;
    uint32_t index;

    if (!agxw_read_retention_state_valid(retention) ||
        allocation_identity == 0u)
        return 0;
    entries = agxw_read_retention_const_entries(retention);
    if (retention->last_index < retention->count &&
        entries[retention->last_index] == allocation_identity)
        return 1;
    for (index = 0u; index < retention->count; index++) {
        if (entries[index] == allocation_identity)
            return 1;
    }
    return 0;
}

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
    size_t range_size)
{
    size_t bytes;

    if (cached_vm_identity == 0u || requested_vm_identity == 0u ||
        cached_mapping_generation == 0u ||
        cached_shadow_generation_bound > 1u ||
        requested_mapping_generation == 0u || range_size == 0u ||
        cached_range_count != requested_range_count ||
        cached_range_count > SIZE_MAX / range_size ||
        (cached_range_count != 0u &&
         (cached_ranges == NULL || requested_ranges == NULL)))
        return 0;
    if (cached_vm_identity != requested_vm_identity ||
        cached_mapping_generation != requested_mapping_generation ||
        (cached_shadow_generation_bound != 0u &&
         cached_shadow_generation != requested_shadow_generation))
        return 0;
    bytes = cached_range_count * range_size;
    return bytes == 0u ||
           memcmp(cached_ranges, requested_ranges, bytes) == 0;
}

int agxw_read_retention_ranges_overlap_span(
    const struct agxw_submit_read_range *ranges,
    uint32_t range_count,
    uint64_t mutation_va,
    uint64_t mutation_length)
{
    uint64_t mutation_end;
    uint32_t index;

    if (mutation_length == 0u ||
        mutation_va > UINT64_MAX - mutation_length ||
        range_count > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        (range_count != 0u && ranges == NULL))
        return -1;
    mutation_end = mutation_va + mutation_length;
    for (index = 0u; index < range_count; index++) {
        uint64_t range_end;

        if (ranges[index].length == 0u ||
            ranges[index].gpu_va > UINT64_MAX - ranges[index].length)
            return -1;
        range_end = ranges[index].gpu_va + ranges[index].length;
        if (ranges[index].gpu_va < mutation_end &&
            mutation_va < range_end)
            return 1;
    }
    return 0;
}

void agxw_queue_plan_build(
    struct agxw_queue_object_spec out[AGXW_QUEUE_OBJECT_COUNT],
    bool g13)
{
    uint32_t count = 0;
    uint32_t pipe;

    if (out == NULL)
        return;
    memset(out, 0,
           sizeof(struct agxw_queue_object_spec) * AGXW_QUEUE_OBJECT_COUNT);
    agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_NOTIFIER_LIST,
                   NTASI_AGX_HEAP_SHARED,
                   NTASI_AGX_G14X_NOTIFIER_LIST_SIZE, AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_THRESHOLD,
                   NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_THRESHOLD_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_NOTIFIER,
                   NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_G14X_NOTIFIER_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_GPU_CONTEXT,
                   NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_GPU_CONTEXT_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_PIPE_GPU_BUFFER,
                       NTASI_AGX_HEAP_PRIVATE,
                       NTASI_AGX_G14X_GPU_BUF_SIZE, (uint8_t)pipe);
        agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_PIPE_RING_STATE,
                       NTASI_AGX_HEAP_SHARED,
                       NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE, (uint8_t)pipe);
        agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_PIPE_RING,
                       NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_RING_BYTES,
                       (uint8_t)pipe);
        agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_PIPE_INFO,
                       NTASI_AGX_HEAP_PRIVATE,
                       g13 ? NTASI_AGX_G13_QUEUE_INFO_SIZE
                           : NTASI_AGX_G14X_QUEUE_INFO_SIZE,
                       (uint8_t)pipe);
    }
}

void agxw_queue_event_plan_build(
    struct agxw_queue_object_spec out[AGXW_QUEUE_EVENT_OBJECT_COUNT])
{
    uint32_t count = 0;

    if (out == NULL)
        return;
    memset(out, 0, sizeof(struct agxw_queue_object_spec) *
                       AGXW_QUEUE_EVENT_OBJECT_COUNT);
    agxw_queue_add(out, &count, NTASI_AGX_EVENT_MEMORY_DRIVER_STAMPS,
                   NTASI_AGX_HEAP_SHARED, NTASI_AGX_EVENT_ARRAY_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, NTASI_AGX_EVENT_MEMORY_FIRMWARE_STAMPS,
                   NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_EVENT_ARRAY_SIZE,
                   AGXW_QUEUE_NO_PIPE);
}

void agxw_queue_buffer_plan_build(
    struct agxw_queue_object_spec out[AGXW_QUEUE_BUFFER_OBJECT_COUNT])
{
    uint32_t count = 0;

    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out) * AGXW_QUEUE_BUFFER_OBJECT_COUNT);
    agxw_queue_add(out, &count, AGXW_QUEUE_BUFFER_ROLE_BLOCK_CONTROL,
                   NTASI_AGX_HEAP_SHARED,
                   NTASI_AGX_G14X_BUFFER_BLOCK_CONTROL_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_BUFFER_ROLE_COUNTER,
                   NTASI_AGX_HEAP_SHARED,
                   NTASI_AGX_G14X_BUFFER_COUNTER_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_BUFFER_ROLE_INFO,
                   NTASI_AGX_HEAP_PRIVATE,
                   NTASI_AGX_G14X_BUFFER_INFO_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_BUFFER_ROLE_KERNEL,
                   NTASI_AGX_HEAP_SHARED,
                   NTASI_AGX_G14X_BUFFER_KERNEL_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_BUFFER_ROLE_STATS,
                   NTASI_AGX_HEAP_SHARED,
                   NTASI_AGX_G14X_BUFFER_STATS_SIZE,
                   AGXW_QUEUE_NO_PIPE);
}

int agxw_queue_heap_node_requirements(
    const struct agxw_queue_object_spec *specs,
    uint32_t count,
    uint32_t required[NTASI_AGX_HEAP_CLASS_COUNT])
{
    uint32_t index;

    if (specs == NULL || required == NULL || count == 0u ||
        count > NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS)
        return AGXW_QUEUE_ERR_ARGUMENT;
    memset(required, 0,
           sizeof(*required) * NTASI_AGX_HEAP_CLASS_COUNT);
    for (index = 0u; index < count; index++) {
        uint8_t heap_class = specs[index].heap_class;

        if (heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
            required[heap_class] == UINT32_MAX) {
            memset(required, 0,
                   sizeof(*required) * NTASI_AGX_HEAP_CLASS_COUNT);
            return AGXW_QUEUE_ERR_ARGUMENT;
        }
        required[heap_class]++;
    }
    return AGXW_QUEUE_OK;
}

static void agxw_queue_buffer_vm_add(
    struct agxw_queue_vm_object_spec *out, uint32_t *count,
    uint16_t role, enum ntasi_agx_vm_heap_class heap_class,
    uint64_t size, uint16_t instance)
{
    struct agxw_queue_vm_object_spec *spec = &out[(*count)++];

    memset(spec, 0, sizeof(*spec));
    spec->size = size;
    spec->alignment = NTASI_AGX_VM_HEAP_MIN_ALIGNMENT;
    spec->role = role;
    spec->heap_class = (uint8_t)heap_class;
    spec->instance = instance;
}

void agxw_queue_buffer_vm_plan_build(
    struct agxw_queue_vm_object_spec
        out[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT])
{
    uint32_t count = 0;
    uint32_t block;

    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out) * AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT);
    agxw_queue_buffer_vm_add(
        out, &count, NTASI_AGX_QUEUE_MEMORY_BUFFER_PAGE_LIST,
        NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE,
        NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE, 0u);
    agxw_queue_buffer_vm_add(
        out, &count, NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_LIST,
        NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE,
        NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE, 0u);
    for (block = 0u; block < NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS;
         block++) {
        agxw_queue_buffer_vm_add(
            out, &count, NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK,
            NTASI_AGX_VM_HEAP_GPU_SHARED,
            NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE, (uint16_t)block);
    }
}

static int agxw_queue_view_matches(
    const struct agxw_queue_object_view *view,
    const struct agxw_queue_object_spec *spec)
{
    return view->cpu != NULL && view->dva != 0u &&
           view->size >= spec->size && view->role == spec->role &&
           view->heap_class == spec->heap_class && view->pipe == spec->pipe;
}

static int agxw_queue_vm_view_matches(
    const struct agxw_queue_vm_object_view *view,
    const struct agxw_queue_vm_object_spec *spec)
{
    return view->cpu != NULL && view->dva != 0u &&
           view->size >= spec->size && view->role == spec->role &&
           view->heap_class == spec->heap_class &&
           view->instance == spec->instance;
}

int agxw_queue_firmware_id_reserve(
    uint64_t *next_id, uint32_t *out_id)
{
    uint64_t next;

    if (next_id == NULL || out_id == NULL)
        return AGXW_QUEUE_ERR_ARGUMENT;
    next = *next_id;
    if (next < 2u || next > UINT32_MAX)
        return AGXW_QUEUE_ERR_ID_EXHAUSTED;
    *next_id = next + 1u;
    *out_id = (uint32_t)next;
    return AGXW_QUEUE_OK;
}

int agxw_queue_materialize(
    uint32_t queue_id, uint32_t priority,
    const struct agxw_queue_object_view views[AGXW_QUEUE_OBJECT_COUNT],
    bool g13, struct agxw_queue_materialized *out)
{
    struct agxw_queue_object_spec specs[AGXW_QUEUE_OBJECT_COUNT];
    struct ntasi_agx_g14x_queue_backing_buffers buffers;
    struct ntasi_agx_g14x_queue_backing_config config;
    uint32_t pipe;
    uint32_t index;
    int result;

    if (views == NULL || out == NULL || queue_id == 0u || priority > 3u)
        return AGXW_QUEUE_ERR_ARGUMENT;
    agxw_queue_plan_build(specs, g13);
    for (index = 0; index < AGXW_QUEUE_OBJECT_COUNT; index++)
        if (!agxw_queue_view_matches(&views[index], &specs[index]))
            return AGXW_QUEUE_ERR_LAYOUT;

    memset(&buffers, 0, sizeof(buffers));
    memset(&config, 0, sizeof(config));
    config.queue_id = queue_id;
    config.priority = priority;
    config.ring_entry_count = NTASI_AGX_G14X_WQ_ENTRY_COUNT;
    config.disable_compute_preemption = true;
    config.generation = g13 ? NTASI_AGX_QUEUE_BACKING_G13
                            : NTASI_AGX_QUEUE_BACKING_G14X;
    config.notifier_list = views[0].dva;
    config.threshold = views[1].dva;
    config.notifier = views[2].dva;
    config.gpu_context = views[3].dva;
    buffers.notifier_list.data = views[0].cpu;
    buffers.notifier_list.size = views[0].size;
    buffers.threshold.data = views[1].cpu;
    buffers.threshold.size = views[1].size;
    buffers.notifier.data = views[2].cpu;
    buffers.notifier.size = views[2].size;
    buffers.gpu_context.data = views[3].cpu;
    buffers.gpu_context.size = views[3].size;
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        index = 4u + pipe * 4u;
        config.pipes[pipe].gpu_buf = views[index].dva;
        config.pipes[pipe].ring_state = views[index + 1u].dva;
        config.pipes[pipe].ring = views[index + 2u].dva;
        config.pipes[pipe].queue_info = views[index + 3u].dva;
        buffers.gpu_buf[pipe].data = views[index].cpu;
        buffers.gpu_buf[pipe].size = views[index].size;
        buffers.ring_state[pipe].data = views[index + 1u].cpu;
        buffers.ring_state[pipe].size = views[index + 1u].size;
        buffers.ring[pipe].data = views[index + 2u].cpu;
        buffers.ring[pipe].size = views[index + 2u].size;
        buffers.queue_info[pipe].data = views[index + 3u].cpu;
        buffers.queue_info[pipe].size = views[index + 3u].size;
    }
    result = ntasi_agx_g14x_queue_backing_init(&config, &buffers);
    if (result != NTASI_AGX_QUEUE_BACKING_OK)
        return AGXW_QUEUE_ERR_BACKING;
    out->config = config;
    return AGXW_QUEUE_OK;
}

int agxw_queue_event_materialize(
    const struct agxw_queue_object_view
        views[AGXW_QUEUE_EVENT_OBJECT_COUNT],
    struct ntasi_agx_event_backing_config *out)
{
    struct agxw_queue_object_spec specs[AGXW_QUEUE_EVENT_OBJECT_COUNT];
    struct ntasi_agx_event_backing_buffers buffers;
    struct ntasi_agx_event_backing_config config;
    uint32_t index;

    if (views == NULL || out == NULL)
        return AGXW_QUEUE_ERR_ARGUMENT;
    agxw_queue_event_plan_build(specs);
    for (index = 0; index < AGXW_QUEUE_EVENT_OBJECT_COUNT; index++)
        if (!agxw_queue_view_matches(&views[index], &specs[index]))
            return AGXW_QUEUE_ERR_LAYOUT;
    memset(&config, 0, sizeof(config));
    memset(&buffers, 0, sizeof(buffers));
    config.driver_stamps_dva = views[0].dva;
    config.firmware_stamps_dva = views[1].dva;
    buffers.driver_stamps.data = views[0].cpu;
    buffers.driver_stamps.size = views[0].size;
    buffers.firmware_stamps.data = views[1].cpu;
    buffers.firmware_stamps.size = views[1].size;
    if (ntasi_agx_event_backing_init(&config, &buffers) !=
        NTASI_AGX_EVENT_BACKING_OK)
        return AGXW_QUEUE_ERR_BACKING;
    *out = config;
    return AGXW_QUEUE_OK;
}

int agxw_queue_buffer_materialize(
    const struct agxw_queue_object_view
        global_views[AGXW_QUEUE_BUFFER_OBJECT_COUNT],
    const struct agxw_queue_vm_object_view
        vm_views[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT],
    bool g13,
    struct agxw_queue_buffer_materialized *out)
{
    struct agxw_queue_object_spec global_specs[AGXW_QUEUE_BUFFER_OBJECT_COUNT];
    struct agxw_queue_vm_object_spec
        vm_specs[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT];
    struct ntasi_agx_g14x_buffer_backing_config config;
    struct ntasi_agx_g14x_buffer_backing_buffers buffers;
    uint32_t index;

    if (global_views == NULL || vm_views == NULL || out == NULL)
        return AGXW_QUEUE_ERR_ARGUMENT;
    agxw_queue_buffer_plan_build(global_specs);
    agxw_queue_buffer_vm_plan_build(vm_specs);
    for (index = 0u; index < AGXW_QUEUE_BUFFER_OBJECT_COUNT; index++) {
        if (!agxw_queue_view_matches(&global_views[index],
                                     &global_specs[index]))
            return AGXW_QUEUE_ERR_LAYOUT;
    }
    for (index = 0u; index < AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT; index++) {
        if (!agxw_queue_vm_view_matches(&vm_views[index], &vm_specs[index]))
            return AGXW_QUEUE_ERR_LAYOUT;
    }

    memset(&config, 0, sizeof(config));
    memset(&buffers, 0, sizeof(buffers));
    config.info_shift = g13 ? NTASI_AGX_G13_BUFFER_INFO_SHIFT : 0u;
    config.block_control = global_views[0].dva;
    config.counter = global_views[1].dva;
    buffers.block_control.data = global_views[0].cpu;
    buffers.block_control.size = global_views[0].size;
    buffers.counter.data = global_views[1].cpu;
    buffers.counter.size = global_views[1].size;
    buffers.info.data = global_views[2].cpu;
    buffers.info.size = global_views[2].size;
    buffers.kernel_buffer.data = global_views[3].cpu;
    buffers.kernel_buffer.size = global_views[3].size;
    buffers.stats.data = global_views[4].cpu;
    buffers.stats.size = global_views[4].size;
    config.page_list = vm_views[0].dva;
    config.block_list = vm_views[1].dva;
    buffers.page_list.data = vm_views[0].cpu;
    buffers.page_list.size = vm_views[0].size;
    buffers.block_list.data = vm_views[1].cpu;
    buffers.block_list.size = vm_views[1].size;
    for (index = 0u; index < NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS;
         index++)
        config.tvb_blocks[index] = vm_views[index + 2u].dva;

    if (ntasi_agx_g14x_buffer_backing_init(&config, &buffers) !=
        NTASI_AGX_BUFFER_BACKING_OK)
        return AGXW_QUEUE_ERR_BACKING;
    memset(out, 0, sizeof(*out));
    out->config = config;
    out->info_dva = global_views[2].dva;
    out->kernel_dva = global_views[3].dva;
    out->stats_dva = global_views[4].dva;
    out->tvb_block_count = NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS;
    return AGXW_QUEUE_OK;
}

static uint32_t agxw_queue_read_u32le(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8u) |
           ((uint32_t)bytes[2] << 16u) | ((uint32_t)bytes[3] << 24u);
}

bool agxw_stats_ring_has_power_off(
    const void *ring_base,
    size_t ring_bytes,
    uint32_t item_size,
    uint32_t entry_count,
    uint32_t before_rptr,
    uint32_t advanced)
{
    const uint8_t *bytes = (const uint8_t *)ring_base;
    uint32_t index;

    if (bytes == NULL || item_size < sizeof(uint32_t) || entry_count == 0u ||
        advanced == 0u || advanced > entry_count ||
        ring_bytes < (size_t)item_size * (size_t)entry_count)
        return false;

    for (index = 0u; index < advanced; index++) {
        uint32_t slot = (before_rptr + index) % entry_count;
        size_t offset = (size_t)slot * (size_t)item_size;

        if (agxw_queue_read_u32le(bytes + offset) ==
            AGXW_STATS_MSG_TAG_POWER_OFF)
            return true;
    }
    return false;
}

static int agxw_powered_queue_retire_entry(
    struct ntasi_agx_heap_set *heaps,
    const struct agxw_powered_queue_entry *entry,
    bool discard_unobserved)
{
    uint32_t heap_class;

    for (heap_class = 0u; heap_class < NTASI_AGX_HEAP_CLASS_COUNT;
         heap_class++) {
        uint32_t count = entry->token_count[heap_class];

        if (count > AGXW_QUEUE_OBJECT_COUNT)
            return AGXW_QUEUE_ERR_LAYOUT;
        if (count == 0u)
            continue;
        if (ntasi_agx_heap_validate_tokens(
                &heaps->heaps[heap_class], entry->tokens[heap_class], count,
                NTASI_AGX_HEAP_NODE_PUBLISHED) != NTASI_AGX_HEAP_OK)
            return AGXW_QUEUE_ERR_BACKING;
    }

    for (heap_class = 0u; heap_class < NTASI_AGX_HEAP_CLASS_COUNT;
         heap_class++) {
        uint32_t count = entry->token_count[heap_class];

        if (count == 0u)
            continue;
        if (discard_unobserved) {
            if (ntasi_agx_heap_discard_published_unobserved_many(
                    &heaps->heaps[heap_class], entry->tokens[heap_class],
                    count) != NTASI_AGX_HEAP_OK)
                return AGXW_QUEUE_ERR_BACKING;
        } else {
            uint32_t i;

            for (i = 0u; i < count; i++) {
                if (ntasi_agx_heap_retire(&heaps->heaps[heap_class],
                                          entry->tokens[heap_class][i]) !=
                    NTASI_AGX_HEAP_OK)
                    return AGXW_QUEUE_ERR_BACKING;
            }
        }
    }
    return AGXW_QUEUE_OK;
}

void agxw_powered_queue_ring_init(struct agxw_powered_queue_ring *ring)
{
    if (ring == NULL)
        return;
    memset(ring, 0, sizeof(*ring));
}

int agxw_powered_queue_evict_oldest(
    struct agxw_powered_queue_ring *ring,
    struct ntasi_agx_heap_set *heaps)
{
    uint32_t slot;
    int status;

    if (ring == NULL || heaps == NULL)
        return AGXW_QUEUE_ERR_ARGUMENT;
    if (ring->count == 0u)
        return AGXW_QUEUE_OK;
    if (ring->head >= AGXW_POWERED_QUEUE_CAPACITY ||
        ring->count > AGXW_POWERED_QUEUE_CAPACITY)
        return AGXW_QUEUE_ERR_LAYOUT;

    slot = ring->head;
    status = agxw_powered_queue_retire_entry(
        heaps, &ring->entries[slot], false);
    if (status != AGXW_QUEUE_OK)
        return status;
    memset(&ring->entries[slot], 0, sizeof(ring->entries[slot]));
    ring->head = (ring->head + 1u) % AGXW_POWERED_QUEUE_CAPACITY;
    ring->count--;
    if (ring->count == 0u)
        ring->head = 0u;
    return AGXW_QUEUE_OK;
}

int agxw_powered_queue_push(
    struct agxw_powered_queue_ring *ring,
    struct ntasi_agx_heap_set *heaps,
    struct ntasi_agx_heap_transaction *transaction)
{
    struct agxw_powered_queue_entry entry;
    uint32_t heap_class;
    uint32_t tail;

    if (ring == NULL || heaps == NULL || transaction == NULL)
        return AGXW_QUEUE_ERR_ARGUMENT;
    if (ring->head >= AGXW_POWERED_QUEUE_CAPACITY ||
        ring->count > AGXW_POWERED_QUEUE_CAPACITY ||
        transaction->state != NTASI_AGX_HEAP_TX_PUBLISHED)
        return AGXW_QUEUE_ERR_LAYOUT;

    memset(&entry, 0, sizeof(entry));
    for (heap_class = 0u; heap_class < NTASI_AGX_HEAP_CLASS_COUNT;
         heap_class++) {
        uint32_t count = transaction->token_count[heap_class];

        if (count > AGXW_QUEUE_OBJECT_COUNT)
            return AGXW_QUEUE_ERR_LAYOUT;
        entry.token_count[heap_class] = count;
        if (count != 0u) {
            if (ntasi_agx_heap_validate_tokens(
                    &heaps->heaps[heap_class], transaction->tokens[heap_class],
                    count, NTASI_AGX_HEAP_NODE_PUBLISHED) != NTASI_AGX_HEAP_OK)
                return AGXW_QUEUE_ERR_BACKING;
            memcpy(entry.tokens[heap_class], transaction->tokens[heap_class],
                   sizeof(entry.tokens[heap_class][0]) * count);
        }
    }

    if (ring->count == AGXW_POWERED_QUEUE_CAPACITY) {
        int evict_rc = agxw_powered_queue_evict_oldest(ring, heaps);
        if (evict_rc != AGXW_QUEUE_OK)
            return evict_rc;
    }

    tail = (ring->head + ring->count) % AGXW_POWERED_QUEUE_CAPACITY;
    ring->entries[tail] = entry;
    ring->count++;
    transaction->state = NTASI_AGX_HEAP_TX_RETIRED;
    return AGXW_QUEUE_OK;
}

int agxw_powered_queue_drain_all(
    struct agxw_powered_queue_ring *ring,
    struct ntasi_agx_heap_set *heaps,
    bool discard_unobserved)
{
    if (ring == NULL || heaps == NULL)
        return AGXW_QUEUE_ERR_ARGUMENT;
    if (ring->head >= AGXW_POWERED_QUEUE_CAPACITY ||
        ring->count > AGXW_POWERED_QUEUE_CAPACITY)
        return AGXW_QUEUE_ERR_LAYOUT;

    while (ring->count != 0u) {
        uint32_t slot = ring->head;
        int status = agxw_powered_queue_retire_entry(
            heaps, &ring->entries[slot], discard_unobserved);

        if (status != AGXW_QUEUE_OK)
            return status;
        memset(&ring->entries[slot], 0, sizeof(ring->entries[slot]));
        ring->head = (ring->head + 1u) % AGXW_POWERED_QUEUE_CAPACITY;
        ring->count--;
    }
    ring->head = 0u;
    return AGXW_QUEUE_OK;
}

bool agxw_queue_drain_cold_compute(uint32_t generation, uint8_t new_pipes)
{
    return generation == AGXW_T6000_GPU_GENERATION &&
           (new_pipes & NTASI_AGX_QUEUE_PIPE_COMPUTE_BIT) != 0u;
}
