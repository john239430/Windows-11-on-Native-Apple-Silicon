/* SPDX-License-Identifier: MIT */

#include "agxw_queue.h"
#include "agx_queue.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
static unsigned failures;

static void check(int condition, const char *message)
{
    checks++;
    if (!condition) {
        failures++;
        fprintf(stderr, "FAIL: %s\n", message);
    }
}

#define READ_TEST_ALLOCATION_COUNT 12u
#define READ_TEST_PAGE_COUNT 16u
#define READ_TEST_ERR_NOT_FOUND ((intptr_t)-100)
#define READ_TEST_ERR_RETAIN ((intptr_t)-101)
#define READ_TEST_ERR_ACTIVATE ((intptr_t)-102)
#define READ_TEST_ERR_VALIDATE ((intptr_t)-103)

struct read_test_allocation {
    uint32_t mapping_references;
    uint32_t submission_references;
    uint32_t mapping_retain_calls;
    uint32_t mapping_release_calls;
    uint32_t submission_acquire_calls;
    uint32_t submission_release_calls;
    uint8_t alive;
};

struct read_test_page {
    uint64_t physical;
    uint32_t allocation_index;
    uint8_t direct;
};

struct read_test_context {
    struct read_test_allocation allocation[READ_TEST_ALLOCATION_COUNT];
    struct read_test_page page[READ_TEST_PAGE_COUNT];
    uint32_t page_count;
    uint32_t fail_mapping_index;
    uint32_t fail_submission_index;
    uint32_t allocation_calls;
    uint32_t free_calls;
    uint8_t fail_allocation;
};

static intptr_t read_test_resolve(void *opaque, uint64_t physical,
                                  uintptr_t *allocation_identity)
{
    struct read_test_context *context =
        (struct read_test_context *)opaque;
    uint32_t index;

    *allocation_identity = 0u;
    for (index = 0u; index < context->page_count; index++) {
        if (context->page[index].physical != physical)
            continue;
        if (context->page[index].direct != 0u)
            return AGXW_READ_RETENTION_DIRECT;
        if (context->page[index].allocation_index >=
            READ_TEST_ALLOCATION_COUNT)
            return READ_TEST_ERR_NOT_FOUND;
        *allocation_identity = (uintptr_t)&context->allocation[
            context->page[index].allocation_index];
        return AGXW_READ_RETENTION_SHADOW;
    }
    return READ_TEST_ERR_NOT_FOUND;
}

static intptr_t read_test_retain_mapping(
    void *opaque, uintptr_t allocation_identity)
{
    struct read_test_context *context =
        (struct read_test_context *)opaque;
    struct read_test_allocation *allocation =
        (struct read_test_allocation *)allocation_identity;
    uint32_t index = (uint32_t)(allocation - context->allocation);

    if (index >= READ_TEST_ALLOCATION_COUNT || allocation->alive == 0u ||
        context->fail_mapping_index == index)
        return READ_TEST_ERR_RETAIN;
    allocation->mapping_references++;
    allocation->mapping_retain_calls++;
    return AGXW_READ_RETENTION_OK;
}

static intptr_t read_test_validate(
    void *opaque, uintptr_t allocation_identity, uint8_t active)
{
    struct read_test_context *context =
        (struct read_test_context *)opaque;
    struct read_test_allocation *allocation =
        (struct read_test_allocation *)allocation_identity;
    uint32_t index = (uint32_t)(allocation - context->allocation);

    if (index >= READ_TEST_ALLOCATION_COUNT || allocation->alive == 0u ||
        allocation->mapping_references == 0u ||
        (active != 0u && allocation->submission_references == 0u))
        return READ_TEST_ERR_VALIDATE;
    return AGXW_READ_RETENTION_OK;
}

static void read_test_release_mapping(
    void *opaque, uintptr_t allocation_identity)
{
    struct read_test_context *context =
        (struct read_test_context *)opaque;
    struct read_test_allocation *allocation =
        (struct read_test_allocation *)allocation_identity;

    if (allocation < context->allocation ||
        allocation >= context->allocation + READ_TEST_ALLOCATION_COUNT ||
        allocation->mapping_references == 0u)
        return;
    allocation->mapping_references--;
    allocation->mapping_release_calls++;
}

static intptr_t read_test_acquire_submission(
    void *opaque, uintptr_t allocation_identity)
{
    struct read_test_context *context =
        (struct read_test_context *)opaque;
    struct read_test_allocation *allocation =
        (struct read_test_allocation *)allocation_identity;
    uint32_t index = (uint32_t)(allocation - context->allocation);

    if (index >= READ_TEST_ALLOCATION_COUNT || allocation->alive == 0u ||
        allocation->mapping_references == 0u ||
        context->fail_submission_index == index)
        return READ_TEST_ERR_ACTIVATE;
    allocation->submission_references++;
    allocation->submission_acquire_calls++;
    return AGXW_READ_RETENTION_OK;
}

static void read_test_release_submission(
    void *opaque, uintptr_t allocation_identity)
{
    struct read_test_context *context =
        (struct read_test_context *)opaque;
    struct read_test_allocation *allocation =
        (struct read_test_allocation *)allocation_identity;

    if (allocation < context->allocation ||
        allocation >= context->allocation + READ_TEST_ALLOCATION_COUNT ||
        allocation->submission_references == 0u)
        return;
    allocation->submission_references--;
    allocation->submission_release_calls++;
}

static void *read_test_allocate(void *opaque, size_t bytes)
{
    struct read_test_context *context =
        (struct read_test_context *)opaque;

    context->allocation_calls++;
    if (context->fail_allocation != 0u) {
        context->fail_allocation = 0u;
        return NULL;
    }
    return malloc(bytes);
}

static void read_test_free(void *opaque, void *allocation)
{
    struct read_test_context *context =
        (struct read_test_context *)opaque;

    context->free_calls++;
    free(allocation);
}

static const struct agxw_read_retention_ops read_test_ops = {
    read_test_resolve,
    read_test_retain_mapping,
    read_test_validate,
    read_test_release_mapping,
    read_test_acquire_submission,
    read_test_release_submission,
    read_test_allocate,
    read_test_free,
};

static void read_test_context_init(struct read_test_context *context)
{
    uint32_t index;

    memset(context, 0, sizeof(*context));
    context->fail_mapping_index = UINT32_MAX;
    context->fail_submission_index = UINT32_MAX;
    for (index = 0u; index < READ_TEST_ALLOCATION_COUNT; index++)
        context->allocation[index].alive = 1u;
}

static void read_test_add_page(struct read_test_context *context,
                               uint64_t physical,
                               uint32_t allocation_index,
                               uint8_t direct)
{
    struct read_test_page *page = &context->page[context->page_count++];

    page->physical = physical;
    page->allocation_index = allocation_index;
    page->direct = direct;
}

static void test_read_retention_epoch_lifetime(void)
{
    struct read_test_context context;
    struct agxw_read_retention retention;
    uint8_t retained_new = 0u;
    uint32_t index;

    read_test_context_init(&context);
    agxw_read_retention_init(&retention);
    check(agxw_read_retention_visit_resolved(
              &retention, &read_test_ops, &context,
              (uintptr_t)&context.allocation[2], NULL) ==
              AGXW_READ_RETENTION_OK &&
              context.allocation[2].mapping_references == 1u &&
              context.allocation[2].submission_references == 0u,
          "inactive cache owns only one mapping reference");
    check(agxw_read_retention_release(
              &retention, &read_test_ops, &context) ==
              AGXW_READ_RETENTION_OK &&
              context.allocation[2].mapping_references == 0u,
          "inactive destroy invalidation or VM teardown reaches quiescence");

    agxw_read_retention_init(&retention);
    read_test_add_page(&context, UINT64_C(0x10000), 0u, 0u);
    read_test_add_page(&context, UINT64_C(0x14000), 0u, 0u);
    read_test_add_page(&context, UINT64_C(0x20000), 1u, 0u);
    read_test_add_page(&context, UINT64_C(0x24000), 0u, 1u);

    check(agxw_read_retention_visit(
              &retention, &read_test_ops, &context, UINT64_C(0x10000),
              &retained_new) == AGXW_READ_RETENTION_OK &&
              retained_new == 1u && retention.count == 1u &&
              context.allocation[0].mapping_references == 1u,
          "first shadow page retains one mapping lifetime");
    check(agxw_read_retention_visit(
              &retention, &read_test_ops, &context, UINT64_C(0x14000),
              &retained_new) == AGXW_READ_RETENTION_OK &&
              retained_new == 0u && retention.count == 1u &&
              context.allocation[0].mapping_retain_calls == 1u,
          "another page of one BO reuses its mapping lifetime");
    check(agxw_read_retention_visit(
              &retention, &read_test_ops, &context, UINT64_C(0x24000),
              &retained_new) == AGXW_READ_RETENTION_OK &&
              retained_new == 0u && retention.count == 1u,
          "direct backing does not enter the shadow allocation set");
    check(agxw_read_retention_visit(
              &retention, &read_test_ops, &context, UINT64_C(0x20000),
              &retained_new) == AGXW_READ_RETENTION_OK &&
              retained_new == 1u && retention.count == 2u,
          "a second shadow BO adds one mapping lifetime");
    check(context.allocation[0].submission_references == 0u &&
              context.allocation[0].mapping_references == 1u &&
              agxw_read_retention_contains(
                  &retention,
                  (uintptr_t)&context.allocation[0]) != 0,
          "inactive cache keeps identity alive without blocking paging");
    check(agxw_read_retention_contains(
              &retention,
              (uintptr_t)&context.allocation[2]) == 0,
          "destroy invalidation ignores unrelated allocation identities");

    check(agxw_read_retention_acquire_submission(
              &retention, &read_test_ops, &context) ==
              AGXW_READ_RETENTION_OK &&
              retention.active_submissions == 1u &&
              context.allocation[0].submission_references == 1u &&
              context.allocation[1].submission_references == 1u,
          "first borrower blocks replacement for each distinct BO");
    check(agxw_read_retention_acquire_submission(
              &retention, &read_test_ops, &context) ==
              AGXW_READ_RETENTION_OK &&
              retention.active_submissions == 2u &&
              context.allocation[0].submission_acquire_calls == 1u,
          "overlapping borrower shares the snapshot fence ownership");
    check(agxw_read_retention_release(
              &retention, &read_test_ops, &context) ==
              AGXW_READ_RETENTION_ERR_ARGUMENT,
          "epoch invalidation cannot free an actively borrowed snapshot");
    check(agxw_read_retention_release_submission(
              &retention, &read_test_ops, &context) ==
              AGXW_READ_RETENTION_OK &&
              retention.active_submissions == 1u &&
              context.allocation[0].submission_references == 1u,
          "one completion preserves the other borrower's lifetime");
    check(agxw_read_retention_release_submission(
              &retention, &read_test_ops, &context) ==
              AGXW_READ_RETENTION_OK &&
              retention.active_submissions == 0u &&
              context.allocation[0].submission_references == 0u &&
              context.allocation[1].submission_references == 0u,
          "last completion unblocks paging but keeps mapping identity");
    check(agxw_read_retention_release(
              &retention, &read_test_ops, &context) ==
              AGXW_READ_RETENTION_OK &&
              context.allocation[0].mapping_references == 0u &&
              context.allocation[1].mapping_references == 0u &&
              context.allocation[0].submission_references == 0u &&
              context.allocation[1].submission_references == 0u,
          "detached active cache reaches destroy-quiescent after terminal");

    read_test_context_init(&context);
    agxw_read_retention_init(&retention);
    for (index = 0u; index < 10u; index++) {
        read_test_add_page(
            &context,
            UINT64_C(0x100000) +
                (uint64_t)index * UINT64_C(0x4000),
            index, 0u);
        check(agxw_read_retention_visit(
                  &retention, &read_test_ops, &context,
                  context.page[index].physical, NULL) ==
                  AGXW_READ_RETENTION_OK,
              "distinct BO enters bounded read snapshot");
    }
    check(retention.count == 10u && retention.capacity == 16u &&
              retention.overflow_allocations != NULL &&
              context.allocation_calls == 1u,
          "ninth BO grows the snapshot transactionally");
    context.fail_submission_index = 6u;
    check(agxw_read_retention_acquire_submission(
              &retention, &read_test_ops, &context) ==
              READ_TEST_ERR_ACTIVATE &&
              retention.active_submissions == 0u,
          "failed activation leaves the snapshot inactive");
    for (index = 0u; index < 10u; index++) {
        check(context.allocation[index].submission_references == 0u,
              "failed activation rolls back earlier submission owners");
    }
    for (index = 0u; index < 10u; index++) {
        check(context.allocation[index].mapping_references == 1u,
              "failed activation preserves the inactive cache owner");
    }
    retention.active_submissions = UINT32_MAX;
    check(agxw_read_retention_acquire_submission(
              &retention, &read_test_ops, &context) ==
              AGXW_READ_RETENTION_ERR_CAPACITY &&
              retention.active_submissions == UINT32_MAX,
          "borrower-count overflow leaves snapshot ownership unchanged");
    retention.active_submissions = 0u;
    check(agxw_read_retention_release(
              &retention, &read_test_ops, &context) ==
              AGXW_READ_RETENTION_OK && context.free_calls == 1u,
          "acquire failure needs no later submit or mutation to reclaim");
    for (index = 0u; index < 10u; index++) {
        check(context.allocation[index].mapping_references == 0u,
              "teardown releases every inactive mapping owner");
    }

    read_test_context_init(&context);
    agxw_read_retention_init(&retention);
    for (index = 0u; index < AGXW_READ_RETENTION_INLINE_CAPACITY; index++) {
        check(agxw_read_retention_visit_resolved(
                  &retention, &read_test_ops, &context,
                  (uintptr_t)&context.allocation[index], NULL) ==
                  AGXW_READ_RETENTION_OK,
              "inline snapshot entry requires no allocation");
    }
    context.fail_allocation = 1u;
    check(agxw_read_retention_visit_resolved(
              &retention, &read_test_ops, &context,
              (uintptr_t)&context.allocation[
                  AGXW_READ_RETENTION_INLINE_CAPACITY], NULL) ==
              AGXW_READ_RETENTION_ERR_NOMEM &&
              retention.count == AGXW_READ_RETENTION_INLINE_CAPACITY &&
              context.allocation[
                  AGXW_READ_RETENTION_INLINE_CAPACITY]
                      .mapping_references == 0u,
          "growth allocation failure preserves the old snapshot exactly");
    check(agxw_read_retention_release(
              &retention, &read_test_ops, &context) ==
              AGXW_READ_RETENTION_OK,
          "metadata fallback leaves no mapping lifetime behind");
}

static void test_read_retention_cache_key(void)
{
    struct read_range {
        uint64_t start;
        uint64_t length;
    } cached[2] = {
        {UINT64_C(0x100000), UINT64_C(0x4000)},
        {UINT64_C(0x200000), UINT64_C(0x8000)},
    };
    struct read_range requested[2];

    memcpy(requested, cached, sizeof(requested));
    check(agxw_read_retention_key_matches(
              7u, 19u, 29u, 1u, cached, 2u,
              7u, 19u, 29u, requested, 2u,
              sizeof(cached[0])) != 0,
          "identical range vector and ownership epoch hit the cache");
    requested[1].length += UINT64_C(0x4000);
    check(agxw_read_retention_key_matches(
              7u, 19u, 29u, 1u, cached, 2u,
              7u, 19u, 29u, requested, 2u,
              sizeof(cached[0])) == 0,
          "range content change misses within one mapping epoch");
    memcpy(requested, cached, sizeof(requested));
    check(agxw_read_retention_key_matches(
              7u, 19u, 29u, 1u, cached, 2u,
              7u, 20u, 29u, requested, 2u,
              sizeof(cached[0])) == 0,
          "page-table mutation generation invalidates an exact vector");
    check(agxw_read_retention_key_matches(
              7u, 19u, 29u, 1u, cached, 2u,
              8u, 19u, 29u, requested, 2u,
              sizeof(cached[0])) == 0,
          "another VM cannot borrow an identical range vector");
    check(agxw_read_retention_key_matches(
              7u, 19u, 29u, 1u, NULL, 0u,
              7u, 19u, 29u, NULL, 0u,
              sizeof(cached[0])) != 0,
          "empty complete vectors reuse within the same VM epoch");
    check(agxw_read_retention_key_matches(
              7u, 19u, 29u, 1u, cached, SIZE_MAX,
              7u, 19u, 29u, requested, SIZE_MAX,
              sizeof(cached[0])) == 0,
          "range byte overflow fails the cache key closed");
    check(agxw_read_retention_key_matches(
              7u, 19u, 29u, 1u, cached, 2u,
              7u, 19u, 30u, requested, 2u,
              sizeof(cached[0])) == 0,
          "shadow ownership publication invalidates an exact vector");
    check(agxw_read_retention_key_matches(
              7u, 19u, 29u, 0u, cached, 2u,
              7u, 19u, 30u, requested, 2u,
              sizeof(cached[0])) != 0,
          "an exact-walk snapshot ignores unrelated shadow publication");
    check(agxw_read_retention_key_matches(
              7u, 19u, 29u, 2u, cached, 2u,
              7u, 19u, 29u, requested, 2u,
              sizeof(cached[0])) == 0,
          "malformed shadow-authority state fails the cache key closed");
}

static void test_read_retention_mapping_overlap(void)
{
    const struct agxw_submit_read_range ranges[3] = {
        {UINT64_C(0x10000), UINT64_C(0x4000)},
        {UINT64_C(0x24000), UINT64_C(0x8000)},
        {UINT64_C(0x40000), UINT64_C(0x10000)},
    };
    struct agxw_submit_read_range malformed = {
        UINT64_MAX - UINT64_C(0x1000), UINT64_C(0x2000),
    };

    check(agxw_read_retention_ranges_overlap_span(
              ranges, 3u, UINT64_C(0x18000), UINT64_C(0x4000)) == 0,
          "disjoint page-table mutation preserves a retained read vector");
    check(agxw_read_retention_ranges_overlap_span(
              ranges, 3u, UINT64_C(0x20000), UINT64_C(0x4000)) == 0,
          "half-open mutation ending at a read start stays disjoint");
    check(agxw_read_retention_ranges_overlap_span(
              ranges, 3u, UINT64_C(0x1c000), UINT64_C(0x8000)) == 0,
          "half-open mutation touching a read boundary stays disjoint");
    check(agxw_read_retention_ranges_overlap_span(
              ranges, 3u, UINT64_C(0x20000), UINT64_C(0x8000)) == 1,
          "mutation intersecting the start of a read range invalidates");
    check(agxw_read_retention_ranges_overlap_span(
              ranges, 3u, UINT64_C(0x28000), UINT64_C(0x8000)) == 1,
          "mutation intersecting the end of a read range invalidates");
    check(agxw_read_retention_ranges_overlap_span(
              ranges, 3u, UINT64_C(0x10000), UINT64_C(0x4000)) == 1,
          "exactly replaced read range invalidates");
    check(agxw_read_retention_ranges_overlap_span(
              NULL, 0u, UINT64_C(0x10000), UINT64_C(0x4000)) == 0,
          "valid mutation is disjoint from an empty read vector");
    check(agxw_read_retention_ranges_overlap_span(
              &malformed, 1u, UINT64_C(0x10000), UINT64_C(0x4000)) < 0,
          "overflowing retained range fails disjointness closed");
    check(agxw_read_retention_ranges_overlap_span(
              ranges, 3u, UINT64_MAX - UINT64_C(0x1000),
              UINT64_C(0x2000)) < 0,
          "overflowing mutation fails disjointness closed");
    check(agxw_read_retention_ranges_overlap_span(
              NULL, 1u, UINT64_C(0x10000), UINT64_C(0x4000)) < 0,
          "missing retained ranges fail disjointness closed");
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t get_u64le(const uint8_t *p)
{
    return get_u32le(p) | (uint64_t)get_u32le(p + 4) << 32;
}

static void fill_views(const struct agxw_queue_object_spec *specs,
                       struct agxw_queue_object_view *views, uint32_t count,
                       uint64_t base)
{
    uint32_t index;

    for (index = 0; index < count; index++) {
        views[index].cpu = (uint8_t *)malloc((size_t)specs[index].size);
        check(views[index].cpu != NULL, "test allocation succeeds");
        if (views[index].cpu != NULL)
            memset(views[index].cpu, 0xa5, (size_t)specs[index].size);
        views[index].dva = base + (uint64_t)index * UINT64_C(0x10000);
        views[index].size = (size_t)specs[index].size;
        views[index].role = specs[index].role;
        views[index].heap_class = specs[index].heap_class;
        views[index].pipe = specs[index].pipe;
    }
}

static void free_views(struct agxw_queue_object_view *views, uint32_t count)
{
    uint32_t index;

    for (index = 0; index < count; index++)
        free(views[index].cpu);
}

static void fill_vm_views(
    const struct agxw_queue_vm_object_spec *specs,
    struct agxw_queue_vm_object_view *views, uint32_t count, uint64_t base)
{
    uint32_t index;

    for (index = 0; index < count; index++) {
        views[index].cpu = (uint8_t *)malloc((size_t)specs[index].size);
        check(views[index].cpu != NULL, "per-VM test allocation succeeds");
        if (views[index].cpu != NULL)
            memset(views[index].cpu, 0xa5, (size_t)specs[index].size);
        views[index].dva = base + (uint64_t)index * UINT64_C(0x40000);
        views[index].size = (size_t)specs[index].size;
        views[index].role = specs[index].role;
        views[index].heap_class = specs[index].heap_class;
        views[index].instance = specs[index].instance;
    }
}

static void free_vm_views(struct agxw_queue_vm_object_view *views,
                          uint32_t count)
{
    uint32_t index;

    for (index = 0; index < count; index++)
        free(views[index].cpu);
}

static void test_plan_and_materialize(void)
{
    struct agxw_queue_object_spec specs[AGXW_QUEUE_OBJECT_COUNT];
    struct agxw_queue_object_view views[AGXW_QUEUE_OBJECT_COUNT];
    struct agxw_queue_materialized materialized;
    uint32_t pipe;

    memset(views, 0, sizeof(views));
    agxw_queue_plan_build(specs, false);
    check(specs[0].role == AGXW_QUEUE_ROLE_NOTIFIER_LIST &&
              specs[0].heap_class == NTASI_AGX_HEAP_SHARED,
          "notifier list is shared");
    check(specs[2].role == AGXW_QUEUE_ROLE_NOTIFIER &&
              specs[2].heap_class == NTASI_AGX_HEAP_PRIVATE,
          "notifier is firmware-private");
    check(specs[3].role == AGXW_QUEUE_ROLE_GPU_CONTEXT &&
              specs[3].size == NTASI_AGX_G14X_GPU_CONTEXT_SIZE,
          "one per-context GpuContextData object");
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        uint32_t first = 4u + pipe * 4u;
        check(specs[first].pipe == pipe &&
                  specs[first + 3u].pipe == pipe,
              "every firmware pipe has exact queue objects");
        check(specs[first + 2u].size == NTASI_AGX_G14X_RING_BYTES,
              "every work queue owns a 0x500-entry ring");
    }
    fill_views(specs, views, AGXW_QUEUE_OBJECT_COUNT,
               UINT64_C(0xffffffa100000000));
    check(agxw_queue_materialize(7u, 2u, views, false, &materialized) ==
              AGXW_QUEUE_OK,
          "exact queue graph materializes");
    check(materialized.config.gpu_context == views[3].dva,
          "materialized graph exposes GpuContextData DVA");
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        uint32_t first = 4u + pipe * 4u;
        uint8_t *info = views[first + 3u].cpu;
        uint8_t *state = views[first + 1u].cpu;

        check(get_u64le(info + NTASI_AGX_G14X_QI_STATE) ==
                  views[first + 1u].dva,
              "QueueInfo points at its RingState");
        check(get_u64le(info + NTASI_AGX_G14X_QI_RING) ==
                  views[first + 2u].dva,
              "QueueInfo points at its ring");
        check(get_u32le(state + NTASI_AGX_G14X_RING_RB_SIZE) ==
                  NTASI_AGX_G14X_WQ_ENTRY_COUNT,
              "RingState pins exact entry count");
    }
    views[8].pipe = 0u;
    check(agxw_queue_materialize(7u, 2u, views, false, &materialized) ==
              AGXW_QUEUE_ERR_LAYOUT,
          "pipe-role mismatch is rejected before mutation");
    views[8].pipe = specs[8].pipe;
    views[5].dva = views[4].dva;
    check(agxw_queue_materialize(7u, 2u, views, false, &materialized) ==
              AGXW_QUEUE_ERR_BACKING,
          "overlapping DVA ranges are rejected by proven backing core");
    free_views(views, AGXW_QUEUE_OBJECT_COUNT);
}

static void test_firmware_queue_identity(void)
{
    uint64_t next = 2u;
    uint32_t first = 0u;
    uint32_t second = 0u;
    uint32_t unchanged = 0xfeedu;

    check(agxw_queue_firmware_id_reserve(&next, &first) ==
              AGXW_QUEUE_OK &&
              first == 2u && next == 3u &&
              agxw_queue_firmware_id_reserve(&next, &second) ==
              AGXW_QUEUE_OK &&
              second == 3u && next == 4u,
          "firmware queue identities are global and monotonic");
    next = UINT32_MAX;
    check(agxw_queue_firmware_id_reserve(&next, &first) ==
              AGXW_QUEUE_OK &&
              first == UINT32_MAX && next == (UINT64_C(1) << 32),
          "last 32-bit firmware identity is issued exactly once");
    check(agxw_queue_firmware_id_reserve(&next, &unchanged) ==
              AGXW_QUEUE_ERR_ID_EXHAUSTED &&
              next == (UINT64_C(1) << 32) && unchanged == 0xfeedu,
          "firmware queue identity exhaustion never wraps or mutates output");
    next = 1u;
    check(agxw_queue_firmware_id_reserve(&next, &unchanged) ==
              AGXW_QUEUE_ERR_ID_EXHAUSTED &&
              next == 1u && unchanged == 0xfeedu,
          "reserved firmware identities fail closed");
}

static void test_events(void)
{
    struct agxw_queue_object_spec specs[AGXW_QUEUE_EVENT_OBJECT_COUNT];
    struct agxw_queue_object_view views[AGXW_QUEUE_EVENT_OBJECT_COUNT];
    struct ntasi_agx_event_backing_config config;

    memset(views, 0, sizeof(views));
    agxw_queue_event_plan_build(specs);
    check(specs[0].role == NTASI_AGX_EVENT_MEMORY_DRIVER_STAMPS &&
              specs[0].heap_class == NTASI_AGX_HEAP_SHARED,
          "driver-visible stamps are shared");
    check(specs[1].role == NTASI_AGX_EVENT_MEMORY_FIRMWARE_STAMPS &&
              specs[1].heap_class == NTASI_AGX_HEAP_PRIVATE,
          "firmware-private stamps are private");
    fill_views(specs, views, AGXW_QUEUE_EVENT_OBJECT_COUNT,
               UINT64_C(0xffffffa200000000));
    check(agxw_queue_event_materialize(views, &config) == AGXW_QUEUE_OK,
          "event arrays materialize");
    check(config.driver_stamps_dva == views[0].dva &&
              config.firmware_stamps_dva == views[1].dva,
          "event DVA contract is retained");
    check(get_u32le(views[0].cpu + 127u * 4u) == UINT32_C(0x7f000000),
          "all 128 driver stamps carry source-pinned slot ids");
    check(get_u32le(views[1].cpu + 127u * 4u) == 0u,
          "firmware-private stamp array is zeroed");
    free_views(views, AGXW_QUEUE_EVENT_OBJECT_COUNT);
}

static void test_persistent_buffer(void)
{
    struct agxw_queue_object_spec
        global_specs[AGXW_QUEUE_BUFFER_OBJECT_COUNT];
    struct agxw_queue_object_view
        global_views[AGXW_QUEUE_BUFFER_OBJECT_COUNT];
    struct agxw_queue_vm_object_spec
        vm_specs[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT];
    struct agxw_queue_vm_object_view
        vm_views[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT];
    struct agxw_queue_buffer_materialized materialized;
    uint32_t block;

    memset(global_views, 0, sizeof(global_views));
    memset(vm_views, 0, sizeof(vm_views));
    agxw_queue_buffer_plan_build(global_specs);
    agxw_queue_buffer_vm_plan_build(vm_specs);
    check(global_specs[0].role == AGXW_QUEUE_BUFFER_ROLE_BLOCK_CONTROL &&
              global_specs[0].heap_class == NTASI_AGX_HEAP_SHARED,
          "Buffer block control is persistent shared state");
    check(global_specs[2].role == AGXW_QUEUE_BUFFER_ROLE_INFO &&
              global_specs[2].heap_class == NTASI_AGX_HEAP_PRIVATE,
          "BufferInfo is persistent firmware-private state");
    check(vm_specs[0].role == NTASI_AGX_QUEUE_MEMORY_BUFFER_PAGE_LIST &&
              vm_specs[0].heap_class == NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE,
          "Buffer page list belongs to the user VM firmware-private heap");
    check(vm_specs[1].role == NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_LIST &&
              vm_specs[1].size == NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE,
          "Buffer block-list extent is source-pinned");
    for (block = 0u; block < NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS;
         block++) {
        check(vm_specs[block + 2u].role ==
                  NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK &&
              vm_specs[block + 2u].instance == block &&
              vm_specs[block + 2u].heap_class ==
                  NTASI_AGX_VM_HEAP_GPU_SHARED,
              "every initial TVB block is persistent per-VM shared state");
    }

    fill_views(global_specs, global_views, AGXW_QUEUE_BUFFER_OBJECT_COUNT,
               UINT64_C(0xffffffa300000000));
    fill_vm_views(vm_specs, vm_views, AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT,
                  UINT64_C(0x0000006000000000));
    check(agxw_queue_buffer_materialize(
              global_views, vm_views, false, &materialized) == AGXW_QUEUE_OK,
          "persistent Buffer/TVB graph materializes exactly");
    check(materialized.config.block_control == global_views[0].dva &&
              materialized.config.counter == global_views[1].dva &&
              materialized.config.page_list == vm_views[0].dva &&
              materialized.config.block_list == vm_views[1].dva,
          "materialized Buffer retains global and per-VM DVA identity");
    check(materialized.info_dva == global_views[2].dva &&
              materialized.kernel_dva == global_views[3].dva &&
              materialized.stats_dva == global_views[4].dva &&
              materialized.tvb_block_count ==
                  NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS,
          "materialized Buffer exports submission resource identity");
    check(get_u64le(global_views[2].cpu +
                        NTASI_AGX_G14X_BUFFER_INFO_PAGE_LIST) ==
              vm_views[0].dva &&
              get_u64le(global_views[2].cpu +
                        NTASI_AGX_G14X_BUFFER_INFO_BLOCK_CONTROL) ==
              global_views[0].dva,
          "BufferInfo names the exact retained lists and block control");
    check(get_u32le(vm_views[0].cpu) ==
              (uint32_t)(vm_views[2].dva >> 15) &&
              get_u32le(vm_views[1].cpu) ==
              (uint32_t)(vm_views[2].dva >> 15),
          "initial TVB page/block lists name the first retained block");
    check(get_u32le(global_views[4].cpu + 0x20u) == 1u,
          "persistent Buffer statistics are initialized");

    vm_views[9].instance = 0u;
    check(agxw_queue_buffer_materialize(
              global_views, vm_views, false, &materialized) ==
              AGXW_QUEUE_ERR_LAYOUT,
          "TVB instance alias is rejected before mutation");
    vm_views[9].instance = vm_specs[9].instance;
    vm_views[3].dva = vm_views[2].dva;
    check(agxw_queue_buffer_materialize(
              global_views, vm_views, false, &materialized) ==
              AGXW_QUEUE_ERR_BACKING,
          "overlapping TVB blocks are rejected by the backing core");

    free_vm_views(vm_views, AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT);
    free_views(global_views, AGXW_QUEUE_BUFFER_OBJECT_COUNT);
}

static void test_shared_role_namespace(void)
{
    struct agxw_queue_object_spec queue[AGXW_QUEUE_OBJECT_COUNT];
    struct agxw_queue_object_spec buffer[AGXW_QUEUE_BUFFER_OBJECT_COUNT];
    uint32_t queue_index;
    uint32_t buffer_index;

    agxw_queue_plan_build(queue, false);
    agxw_queue_buffer_plan_build(buffer);
    check(AGXW_QUEUE_ROLE_GPU_CONTEXT ==
              NTASI_AGX_QUEUE_MEMORY_GPU_CONTEXT,
          "GpuContextData uses the shared queue-memory role");
    check(AGXW_QUEUE_ROLE_PIPE_INFO ==
              NTASI_AGX_QUEUE_MEMORY_PIPE_INFO,
          "pipe objects use the shared queue-memory role namespace");
    for (queue_index = 0u; queue_index < AGXW_QUEUE_OBJECT_COUNT;
         queue_index++) {
        for (buffer_index = 0u;
             buffer_index < AGXW_QUEUE_BUFFER_OBJECT_COUNT;
             buffer_index++) {
            check(queue[queue_index].role != buffer[buffer_index].role,
                  "queue and persistent Buffer roles never alias");
        }
    }
}

static void test_heap_transaction_and_generation_ledger(void)
{
    struct ntasi_agx_heap_set *heaps =
        (struct ntasi_agx_heap_set *)calloc(1, sizeof(*heaps));
    struct ntasi_agx_heap_transaction *transaction =
        (struct ntasi_agx_heap_transaction *)calloc(1,
                                                    sizeof(*transaction));
    struct agxw_queue_object_spec specs[AGXW_QUEUE_OBJECT_COUNT];
    struct ntasi_agx_queue_store *store =
        (struct ntasi_agx_queue_store *)calloc(1, sizeof(*store));
    uint32_t generation1 = 0;
    uint32_t generation2 = 0;
    uint32_t active = 0;
    uint32_t index;

    check(heaps != NULL && transaction != NULL && store != NULL,
          "transaction test storage allocates");
    if (heaps == NULL || transaction == NULL || store == NULL)
        goto out;
    check(ntasi_agx_heap_set_init(heaps, NULL) == NTASI_AGX_HEAP_SET_OK,
          "kernel heap set initializes");
    check(ntasi_agx_heap_transaction_begin(heaps, transaction) ==
              NTASI_AGX_HEAP_SET_OK,
          "queue heap transaction begins");
    agxw_queue_plan_build(specs, false);
    for (index = 0; index < AGXW_QUEUE_OBJECT_COUNT; index++) {
        struct ntasi_agx_heap_transaction_allocation allocation;

        check(ntasi_agx_heap_transaction_reserve(
                  heaps, transaction,
                  (enum ntasi_agx_heap_class)specs[index].heap_class,
                  specs[index].role, specs[index].size,
                  specs[index].alignment, &allocation) ==
                  NTASI_AGX_HEAP_SET_OK,
              "every exact queue object reserves transactionally");
    }
    check(transaction->allocation_count == AGXW_QUEUE_OBJECT_COUNT,
          "transaction owns exactly the queue plan");
    check(ntasi_agx_heap_transaction_new_backing_count(heaps, transaction) ==
              2u,
          "first queue needs one persistent private and one shared block");
    check(ntasi_agx_heap_transaction_publish(heaps, transaction) ==
              NTASI_AGX_HEAP_SET_OK,
          "fully prepared queue transaction publishes atomically");
    for (index = 0; index < NTASI_AGX_HEAP_CLASS_COUNT; index++)
        active += heaps->heaps[index].active_count;
    check(active == AGXW_QUEUE_OBJECT_COUNT,
          "published heap ledger owns all 16 objects");

    ntasi_agx_queue_store_init(store);
    check(ntasi_agx_queue_create(store, 9u,
                                 NTASI_AGX_G14X_WQ_ENTRY_COUNT,
                                 &generation1) == NTASI_AGX_QUEUE_OK &&
              generation1 != 0u,
          "queue identity publishes after backing");
    check(ntasi_agx_queue_can_destroy(store, 9u) == NTASI_AGX_QUEUE_OK,
          "idle queue may be destroyed");
    check(ntasi_agx_heap_transaction_discard_unobserved(
              heaps, transaction) == NTASI_AGX_HEAP_SET_OK,
          "unobserved backing discards without firmware quarantine");
    check(ntasi_agx_queue_destroy(store, 9u) == NTASI_AGX_QUEUE_OK,
          "queue identity retires after backing");
    active = 0;
    for (index = 0; index < NTASI_AGX_HEAP_CLASS_COUNT; index++)
        active += heaps->heaps[index].active_count;
    check(active == 0u, "transactional destroy releases every object");
    check(ntasi_agx_queue_create(store, 9u,
                                 NTASI_AGX_G14X_WQ_ENTRY_COUNT,
                                 &generation2) == NTASI_AGX_QUEUE_OK &&
              generation2 != generation1,
          "logical-id reuse advances the queue generation");
    check(ntasi_agx_queue_destroy(store, 9u) == NTASI_AGX_QUEUE_OK,
          "recycled idle queue destroys cleanly");

out:
    free(store);
    free(transaction);
    free(heaps);
}

static void test_persistent_queue_reservation_flush_pressure(void)
{
    struct ntasi_agx_heap_set *heaps =
        (struct ntasi_agx_heap_set *)calloc(1, sizeof(*heaps));
    struct ntasi_agx_heap_transaction *garbage =
        (struct ntasi_agx_heap_transaction *)calloc(1, sizeof(*garbage));
    struct ntasi_agx_heap_transaction *queue =
        (struct ntasi_agx_heap_transaction *)calloc(1, sizeof(*queue));
    struct agxw_queue_object_spec
        specs[AGXW_QUEUE_OBJECT_COUNT + AGXW_QUEUE_BUFFER_OBJECT_COUNT];
    struct ntasi_agx_heap_garbage_snapshot snapshot;
    uint32_t required[NTASI_AGX_HEAP_CLASS_COUNT];
    bool flush_required = false;
    uint32_t index;

    check(heaps != NULL && garbage != NULL && queue != NULL,
          "queue-pressure storage allocates");
    if (heaps == NULL || garbage == NULL || queue == NULL)
        goto out;
    check(ntasi_agx_heap_set_init(heaps, NULL) == NTASI_AGX_HEAP_SET_OK,
          "queue-pressure heap set initializes");
    check(ntasi_agx_heap_transaction_begin(heaps, garbage) ==
              NTASI_AGX_HEAP_SET_OK,
          "queue-pressure garbage transaction begins");
    for (index = 0u; index < NTASI_AGX_HEAP_MAX_NODES - 7u; index++) {
        struct ntasi_agx_heap_transaction_allocation allocation;

        if (ntasi_agx_heap_transaction_reserve(
                heaps, garbage, NTASI_AGX_HEAP_PRIVATE, 1u,
                UINT64_C(0x80), UINT64_C(0x80), &allocation) !=
            NTASI_AGX_HEAP_SET_OK)
            break;
    }
    check(index == NTASI_AGX_HEAP_MAX_NODES - 7u,
          "queue-pressure setup occupies 505 private nodes");
    check(ntasi_agx_heap_transaction_publish(heaps, garbage) ==
              NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_retire(heaps, garbage) ==
                  NTASI_AGX_HEAP_SET_OK,
          "retired private objects enter firmware quarantine");

    agxw_queue_plan_build(specs, false);
    agxw_queue_buffer_plan_build(&specs[AGXW_QUEUE_OBJECT_COUNT]);
    check(agxw_queue_heap_node_requirements(
              specs,
              AGXW_QUEUE_OBJECT_COUNT + AGXW_QUEUE_BUFFER_OBJECT_COUNT,
              required) == AGXW_QUEUE_OK &&
              required[NTASI_AGX_HEAP_PRIVATE] == 8u &&
              required[NTASI_AGX_HEAP_SHARED] == 13u,
          "persistent queue requires eight private and thirteen shared nodes");
    check(ntasi_agx_heap_garbage_flush_required(
              heaps, required, &flush_required) ==
                  NTASI_AGX_HEAP_SET_OK &&
              flush_required,
          "persistent queue detects private-node quarantine pressure");

    check(ntasi_agx_heap_transaction_begin(heaps, queue) ==
              NTASI_AGX_HEAP_SET_OK,
          "unflushed persistent queue transaction begins");
    for (index = 0u;
         index < AGXW_QUEUE_OBJECT_COUNT + AGXW_QUEUE_BUFFER_OBJECT_COUNT;
         index++) {
        struct ntasi_agx_heap_transaction_allocation allocation;

        if (ntasi_agx_heap_transaction_reserve(
                heaps, queue,
                (enum ntasi_agx_heap_class)specs[index].heap_class,
                specs[index].role, specs[index].size,
                specs[index].alignment, &allocation) !=
            NTASI_AGX_HEAP_SET_OK)
            break;
    }
    check(index == AGXW_QUEUE_OBJECT_COUNT + 2u,
          "unflushed queue fails on its eighth private object");
    check(ntasi_agx_heap_transaction_rollback(heaps, queue) ==
              NTASI_AGX_HEAP_SET_OK,
          "failed queue reservation rolls back atomically");

    check(ntasi_agx_heap_garbage_snapshot(heaps, &snapshot) ==
              NTASI_AGX_HEAP_SET_OK &&
              snapshot.private_count == NTASI_AGX_HEAP_MAX_NODES - 7u &&
              ntasi_agx_heap_garbage_collect(heaps, &snapshot) ==
                  NTASI_AGX_HEAP_SET_OK,
          "acknowledged firmware flush releases the quarantined prefix");
    check(ntasi_agx_heap_transaction_begin(heaps, queue) ==
              NTASI_AGX_HEAP_SET_OK,
          "flushed persistent queue transaction begins");
    for (index = 0u;
         index < AGXW_QUEUE_OBJECT_COUNT + AGXW_QUEUE_BUFFER_OBJECT_COUNT;
         index++) {
        struct ntasi_agx_heap_transaction_allocation allocation;

        if (ntasi_agx_heap_transaction_reserve(
                heaps, queue,
                (enum ntasi_agx_heap_class)specs[index].heap_class,
                specs[index].role, specs[index].size,
                specs[index].alignment, &allocation) !=
            NTASI_AGX_HEAP_SET_OK)
            break;
    }
    check(index == AGXW_QUEUE_OBJECT_COUNT + AGXW_QUEUE_BUFFER_OBJECT_COUNT &&
              ntasi_agx_heap_transaction_publish(heaps, queue) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_discard_unobserved(heaps, queue) ==
                  NTASI_AGX_HEAP_SET_OK,
          "firmware-cache collection admits the complete persistent queue");

out:
    free(queue);
    free(garbage);
    free(heaps);
}

static void test_stats_ring_power_off_scan(void)
{
    uint8_t ring[16u * 0x40u];

    memset(ring, 0, sizeof(ring));
    ring[5u * 0x40u] = (uint8_t)AGXW_STATS_MSG_TAG_POWER_OFF;
    check(agxw_stats_ring_has_power_off(ring, sizeof(ring), 0x40u, 16u, 3u,
                                        4u),
          "detects PowerOff tag 0x03 within linear window");
    check(!agxw_stats_ring_has_power_off(ring, sizeof(ring), 0x40u, 16u, 0u,
                                         5u),
          "ignores PowerOff outside exclusive end of window");
    ring[1u * 0x40u] = (uint8_t)AGXW_STATS_MSG_TAG_POWER_OFF;
    ring[5u * 0x40u] = 0u;
    check(agxw_stats_ring_has_power_off(ring, sizeof(ring), 0x40u, 16u, 14u,
                                        4u),
          "detects PowerOff tag across ring wrap boundary");
    check(!agxw_stats_ring_has_power_off(NULL, sizeof(ring), 0x40u, 16u, 0u,
                                         1u),
          "rejects NULL stats ring cleanly");
    check(!agxw_stats_ring_has_power_off(ring, sizeof(ring), 0x40u, 16u, 0u,
                                         17u),
          "rejects over-capacity stats count cleanly");
}

static void test_powered_queue_quarantine_ring(void)
{
    struct ntasi_agx_heap_set *heaps =
        (struct ntasi_agx_heap_set *)calloc(1, sizeof(*heaps));
    struct ntasi_agx_heap_transaction *tx =
        (struct ntasi_agx_heap_transaction *)calloc(1, sizeof(*tx));
    struct agxw_powered_queue_ring *ring =
        (struct agxw_powered_queue_ring *)calloc(1, sizeof(*ring));
    struct agxw_queue_object_spec specs[AGXW_QUEUE_OBJECT_COUNT];
    uint32_t i;

    check(heaps != NULL && tx != NULL && ring != NULL,
          "powered-queue fixture allocates");
    if (heaps == NULL || tx == NULL || ring == NULL)
        goto out;
    check(ntasi_agx_heap_set_init(heaps, NULL) == NTASI_AGX_HEAP_SET_OK,
          "powered-queue heap set initializes");
    agxw_powered_queue_ring_init(ring);
    agxw_queue_plan_build(specs, true);

    for (i = 0u; i <= AGXW_POWERED_QUEUE_CAPACITY; i++) {
        uint32_t j;

        check(ntasi_agx_heap_transaction_begin(heaps, tx) ==
                  NTASI_AGX_HEAP_SET_OK,
              "powered-queue tx begins");
        for (j = 0u; j < AGXW_QUEUE_OBJECT_COUNT; j++) {
            struct ntasi_agx_heap_transaction_allocation ignored;
            check(ntasi_agx_heap_transaction_reserve(
                      heaps, tx,
                      (enum ntasi_agx_heap_class)specs[j].heap_class,
                      specs[j].role, specs[j].size, specs[j].alignment,
                      &ignored) == NTASI_AGX_HEAP_SET_OK,
                  "powered-queue node reserves");
        }
        check(ntasi_agx_heap_transaction_publish(heaps, tx) ==
                  NTASI_AGX_HEAP_SET_OK,
              "powered-queue tx publishes");
        check(agxw_powered_queue_push(ring, heaps, tx) == AGXW_QUEUE_OK &&
                  tx->state == NTASI_AGX_HEAP_TX_RETIRED,
              "powered-queue push retains published allocations cleanly");
    }

    check(ring->count == AGXW_POWERED_QUEUE_CAPACITY,
          "powered-queue FIFO bounds retention and evicts oldest entry");
    check(heaps->heaps[NTASI_AGX_HEAP_PRIVATE].active_count ==
              AGXW_POWERED_QUEUE_CAPACITY * 7u,
          "retained powered queues remain active until PowerOff or eviction");
    check(heaps->heaps[NTASI_AGX_HEAP_PRIVATE].quarantine_count == 7u,
          "evicted oldest queue enters firmware quarantine");

    check(agxw_powered_queue_drain_all(ring, heaps, false) == AGXW_QUEUE_OK &&
              ring->count == 0u &&
              heaps->heaps[NTASI_AGX_HEAP_PRIVATE].active_count == 0u &&
              heaps->heaps[NTASI_AGX_HEAP_SHARED].active_count == 0u,
          "PowerOff drain retires all remaining powered queues cleanly");

    {
        uint32_t quarantine_before =
            heaps->heaps[NTASI_AGX_HEAP_PRIVATE].quarantine_count;

        check(ntasi_agx_heap_transaction_begin(heaps, tx) ==
                  NTASI_AGX_HEAP_SET_OK,
              "discard tx begins");
        for (i = 0u; i < AGXW_QUEUE_OBJECT_COUNT; i++) {
            struct ntasi_agx_heap_transaction_allocation ignored;
            check(ntasi_agx_heap_transaction_reserve(
                      heaps, tx,
                      (enum ntasi_agx_heap_class)specs[i].heap_class,
                      specs[i].role, specs[i].size, specs[i].alignment,
                      &ignored) == NTASI_AGX_HEAP_SET_OK,
                  "discard node reserves");
        }
        check(ntasi_agx_heap_transaction_publish(heaps, tx) ==
                      NTASI_AGX_HEAP_SET_OK &&
                  agxw_powered_queue_push(ring, heaps, tx) == AGXW_QUEUE_OK &&
                  agxw_powered_queue_drain_all(ring, heaps, true) ==
                      AGXW_QUEUE_OK &&
                  heaps->heaps[NTASI_AGX_HEAP_PRIVATE].active_count == 0u &&
                  heaps->heaps[NTASI_AGX_HEAP_PRIVATE].quarantine_count ==
                      quarantine_before,
              "unobserved powered-queue discard frees without quarantine");
    }

out:
    free(ring);
    free(tx);
    free(heaps);
}

int main(void)
{
    check(agxw_queue_drain_cold_compute(13u, 4u) &&
          agxw_queue_drain_cold_compute(13u, 7u) &&
          !agxw_queue_drain_cold_compute(13u, 3u) &&
          !agxw_queue_drain_cold_compute(13u, 0u) &&
          !agxw_queue_drain_cold_compute(14u, 4u),
          "only the first G13 CDM publication needs all writer CPUs");
    test_read_retention_epoch_lifetime();
    test_read_retention_cache_key();
    test_read_retention_mapping_overlap();
    test_firmware_queue_identity();
    test_plan_and_materialize();
    test_events();
    test_persistent_buffer();
    test_shared_role_namespace();
    test_heap_transaction_and_generation_ledger();
    test_persistent_queue_reservation_flush_pressure();
    test_stats_ring_power_off_scan();
    test_powered_queue_quarantine_ring();
    printf("AgxwQueueTests: %u checks, %u failures\n", checks, failures);
    return failures == 0u ? 0 : 1;
}
