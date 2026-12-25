/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agx_queue.h"
#include "agxw_context.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-context: FAIL: %s\n", what);
        exit(1);
    }
}

static struct agxw_set_root_context_shape make_set_root_shape(void)
{
    struct agxw_set_root_context_shape shape;

    memset(&shape, 0, sizeof(shape));
    shape.context_id = 7u;
    shape.generation = 11u;
    shape.vm_id = 3u;
    return shape;
}

static void test_set_root_wrapper_shapes(void)
{
    struct agxw_set_root_context_shape shape = make_set_root_shape();

    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_USER,
          "ordinary generation-safe context owns a SetRoot VM");

    shape = make_set_root_shape();
    shape.context_id = 0u;
    shape.generation = 0u;
    shape.internal_context = 1u;
    shape.internal_context_count = 1u;
    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_INTERNAL,
          "zero-private internal companion owns its device VM");
    shape.gdi_context = 1u;
    shape.gdi_device = 1u;
    shape.gdi_identity_matches = 1u;
    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_GDI_INTERNAL,
          "exact live GDI internal wrapper owns its device VM");
    shape.gdi_identity_matches = 0u;
    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_NONE,
          "foreign GDI process identity is rejected");
    shape.gdi_identity_matches = 1u;
    shape.gdi_device = 0u;
    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_NONE,
          "GDI wrapper on a non-GDI device is rejected");

    shape = make_set_root_shape();
    shape.context_id = 0u;
    shape.generation = 0u;
    shape.system_context = 1u;
    shape.system_context_count = 1u;
    shape.system_registry_class =
        AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION;
    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_SYSTEM_COMPANION,
          "registered UpdateGpuVA SystemContext owns its device VM");
    shape.system_registry_class = AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN;
    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_NONE,
          "unregistered companion pointer is rejected");
    shape.system_registry_class = AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL;
    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_NONE,
          "global registry identity cannot authenticate a companion");

    shape = make_set_root_shape();
    shape.context_id = 0u;
    shape.generation = 0u;
    shape.vm_id = 0u;
    shape.system_context = 1u;
    shape.system_context_count = 1u;
    shape.system_device = 1u;
    shape.system_registry_class = AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL;
    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_SYSTEM_ROOTLESS,
          "registered adapter-global SystemContext is explicitly rootless");
    shape.vm_id = 3u;
    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_NONE,
          "rootless system wrapper cannot guess a user VM");
    shape.vm_id = 0u;
    shape.system_registry_class =
        AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION;
    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_NONE,
          "companion registry identity cannot authenticate global context");

    shape = make_set_root_shape();
    shape.context_id = 0u;
    shape.generation = 0u;
    shape.internal_context = 1u;
    shape.internal_context_count = 0u;
    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_NONE,
          "destroyed internal wrapper count is rejected");
    shape.internal_context_count = 1u;
    shape.system_context = 1u;
    check(agxw_set_root_context_kind_classify(&shape) ==
              AGXW_SET_ROOT_CONTEXT_NONE,
          "mixed System/Internal wrapper flags are rejected");
    check(agxw_set_root_context_kind_classify(NULL) ==
              AGXW_SET_ROOT_CONTEXT_NONE,
          "null wrapper shape is rejected");
}

struct fixture {
    struct agxw_vm_table vms;
    struct agxw_vm_backend vm_backend;
    struct agxw_context_table contexts;
    struct agxw_context_backend context_backend;
    struct ntasi_agx_queue_store queues;
    uint32_t vm_id;
    uint32_t creates;
    uint32_t destroys;
    int32_t fail_create;
    int32_t fail_destroy;
};

/* The proven queue ledger is intentionally large fixed storage, just as it is
 * in AppleAgxGpu. Keep the test fixture out of the host thread's stack. */
static struct fixture g_fixture;

static int32_t vm_create(void *context, uint32_t vm_id,
                         const struct agxw_vm_description *description)
{
    (void)context;
    (void)vm_id;
    (void)description;
    return 0;
}

static int32_t vm_destroy(void *context, uint32_t vm_id,
                          const struct agxw_vm_description *description)
{
    (void)context;
    (void)vm_id;
    (void)description;
    return 0;
}

static int32_t queue_create(
    void *context, uint32_t context_id,
    const struct agxw_context_description *description,
    uint64_t *out_backend_cookie)
{
    struct fixture *fixture = (struct fixture *)context;
    uint32_t generation = 0;
    int result;

    fixture->creates++;
    check(description->vm_id == fixture->vm_id,
          "backend receives exact parent VM");
    if (fixture->fail_create != 0) {
        return fixture->fail_create;
    }
    result = ntasi_agx_queue_create(
        &fixture->queues, context_id, 0x100u, &generation);
    if (result != NTASI_AGX_QUEUE_OK) {
        return -800 + result;
    }
    *out_backend_cookie = generation;
    return 0;
}

static int32_t queue_destroy(
    void *context, uint32_t context_id, uint64_t backend_cookie,
    const struct agxw_context_description *description)
{
    struct fixture *fixture = (struct fixture *)context;
    int result;

    fixture->destroys++;
    check(description->vm_id == fixture->vm_id,
          "destroy receives exact parent VM");
    check(backend_cookie != 0u, "destroy receives queue generation cookie");
    if (fixture->fail_destroy != 0) {
        return fixture->fail_destroy;
    }
    result = ntasi_agx_queue_destroy(&fixture->queues, context_id);
    if (result == NTASI_AGX_QUEUE_ERR_BUSY) {
        return -702;
    }
    if (result != NTASI_AGX_QUEUE_OK) {
        return -900 + result;
    }
    return 0;
}

static void init_fixture(struct fixture *fixture)
{
    struct agxw_vm_description description;
    int32_t backend_status = 0;

    memset(fixture, 0, sizeof(*fixture));
    agxw_vm_table_init(&fixture->vms);
    fixture->vm_backend.context = fixture;
    fixture->vm_backend.create_context = vm_create;
    fixture->vm_backend.destroy_context = vm_destroy;
    agxw_vm_description_init(&description);
    check(agxw_vm_create(&fixture->vms, &fixture->vm_backend,
                         &description, &fixture->vm_id,
                         &backend_status) == AGXW_VM_OK,
          "fixture owns live VM");
    agxw_context_table_init(&fixture->contexts);
    ntasi_agx_queue_store_init(&fixture->queues);
    fixture->context_backend.context = fixture;
    fixture->context_backend.create_queue = queue_create;
    fixture->context_backend.destroy_queue = queue_destroy;
}

static struct agxw_context_description make_description(uint32_t vm_id,
                                                         uint64_t cookie)
{
    struct agxw_context_description description;

    memset(&description, 0, sizeof(description));
    description.runtime_context_cookie = cookie;
    description.usc_exec_base = UINT64_C(0x100000);
    description.vm_id = vm_id;
    description.node_ordinal = AGXW_NODE_3D;
    description.engine_affinity = 1u;
    description.create_flags = AGXW_CONTEXT_VIRTUAL_ADDRESSING_FLAG;
    description.priority = AGXW_PRIORITY_MEDIUM;
    return description;
}

static void check_vm_references(struct fixture *fixture, uint32_t expected,
                                const char *what)
{
    struct agxw_vm_slot vm;

    check(agxw_vm_lookup(&fixture->vms, fixture->vm_id, &vm) == AGXW_VM_OK,
          "parent VM lookup succeeds");
    check(vm.live_references == expected, what);
}

static void test_fail_closed_preflight(void)
{
    struct fixture *fixture = &g_fixture;
    struct agxw_context_description description;
    struct agxw_context_backend incomplete;
    uint32_t context_id = 99u;
    uint32_t generation = 99u;
    int32_t backend_status = 99;

    init_fixture(fixture);
    description = make_description(fixture->vm_id, UINT64_C(0x1111));
    memset(&incomplete, 0, sizeof(incomplete));
    incomplete.context = fixture;
    incomplete.create_queue = queue_create;
    check(!agxw_context_backend_is_ready(&incomplete),
          "partial backend is not ready");
    check(agxw_context_create(&fixture->contexts, &fixture->vms,
                              &incomplete, &description, &context_id,
                              &generation, &backend_status) ==
              AGXW_CONTEXT_ERR_BACKEND_UNAVAILABLE,
          "partial backend fails closed");
    check(context_id == 0u && generation == 0u && backend_status == 0,
          "failed preflight clears every output");
    check(fixture->creates == 0u && fixture->contexts.live_count == 0u,
          "failed preflight invokes no backend and publishes no slot");
    check_vm_references(fixture, 0u, "failed preflight retains no VM");
}

static void test_success_destroy_and_generation(void)
{
    struct fixture *fixture = &g_fixture;
    struct agxw_context_description description;
    struct agxw_context_slot slot;
    uint32_t first_id;
    uint32_t first_generation;
    uint32_t second_id;
    uint32_t second_generation;
    int32_t backend_status;

    init_fixture(fixture);
    description = make_description(fixture->vm_id, UINT64_C(0x2222));
    check(agxw_context_create(&fixture->contexts, &fixture->vms,
                              &fixture->context_backend, &description,
                              &first_id, &first_generation,
                              &backend_status) == AGXW_CONTEXT_OK,
          "real queue-backed context creates");
    check(first_id == 1u && first_generation == 1u &&
              fixture->contexts.live_count == 1u,
          "first context has deterministic identity");
    check_vm_references(fixture, 1u, "live context retains VM once");
    check(agxw_context_lookup(&fixture->contexts, first_id,
                              first_generation, &slot) == AGXW_CONTEXT_OK,
          "live context lookup succeeds");
    check(slot.description.runtime_context_cookie == UINT64_C(0x2222) &&
              slot.backend_cookie == 1u &&
              slot.backend_materialized == 1u,
          "lookup preserves runtime and backend identity");
    check(agxw_vm_destroy(&fixture->vms, &fixture->vm_backend,
                          fixture->vm_id, &backend_status) ==
              AGXW_VM_ERR_BUSY,
          "live context prevents parent VM destruction");
    check(agxw_context_destroy(&fixture->contexts, &fixture->vms,
                               &fixture->context_backend, first_id,
                               first_generation, &backend_status) ==
              AGXW_CONTEXT_OK,
          "hardware-first context destroy succeeds");
    check_vm_references(fixture, 0u, "destroy releases exact VM retain");
    check(fixture->contexts.live_count == 0u && fixture->destroys == 1u,
          "destroy removes portable identity after backend");

    check(agxw_context_create(&fixture->contexts, &fixture->vms,
                              &fixture->context_backend, &description,
                              &second_id, &second_generation,
                              &backend_status) == AGXW_CONTEXT_OK,
          "destroyed slot can be reused");
    check(second_id == first_id && second_generation == 2u,
          "reused id advances generation");
    check(agxw_context_lookup(&fixture->contexts, second_id,
                              first_generation, &slot) ==
              AGXW_CONTEXT_ERR_STALE,
          "stale generation cannot name recycled context");
    check(agxw_context_destroy(&fixture->contexts, &fixture->vms,
                               &fixture->context_backend, second_id,
                               first_generation, &backend_status) ==
              AGXW_CONTEXT_ERR_STALE,
          "stale generation cannot destroy recycled queue");
    check_vm_references(fixture, 1u, "stale destroy changes no ownership");
    check(agxw_context_destroy(&fixture->contexts, &fixture->vms,
                               &fixture->context_backend, second_id,
                               second_generation, &backend_status) ==
              AGXW_CONTEXT_OK,
          "current generation destroys");
}

static void test_create_and_destroy_failures(void)
{
    struct fixture *fixture = &g_fixture;
    struct agxw_context_description description;
    uint32_t context_id;
    uint32_t generation;
    int32_t backend_status;

    init_fixture(fixture);
    description = make_description(fixture->vm_id, UINT64_C(0x3333));
    fixture->fail_create = -701;
    check(agxw_context_create(&fixture->contexts, &fixture->vms,
                              &fixture->context_backend, &description,
                              &context_id, &generation, &backend_status) ==
              AGXW_CONTEXT_ERR_BACKEND && backend_status == -701,
          "backend create failure is exact");
    check(context_id == 0u && generation == 0u &&
              fixture->contexts.live_count == 0u,
          "failed backend create publishes no identity");
    check_vm_references(fixture, 0u, "failed create rolls VM retain back");

    fixture->fail_create = 0;
    check(agxw_context_create(&fixture->contexts, &fixture->vms,
                              &fixture->context_backend, &description,
                              &context_id, &generation, &backend_status) ==
              AGXW_CONTEXT_OK && context_id == 1u && generation == 1u,
          "failed create leaves first slot and generation reusable");
    fixture->fail_destroy = -703;
    check(agxw_context_destroy(&fixture->contexts, &fixture->vms,
                               &fixture->context_backend, context_id,
                               generation, &backend_status) ==
              AGXW_CONTEXT_ERR_BACKEND && backend_status == -703,
          "backend destroy failure is exact");
    check(fixture->contexts.slots[0].state == AGXW_CONTEXT_SLOT_LIVE &&
              fixture->contexts.slots[0].backend_materialized == 1u,
          "failed destroy restores live retryable slot");
    check_vm_references(fixture, 1u, "failed destroy retains parent VM");
    fixture->fail_destroy = 0;
    check(agxw_context_destroy(&fixture->contexts, &fixture->vms,
                               &fixture->context_backend, context_id,
                               generation, &backend_status) ==
              AGXW_CONTEXT_OK,
          "failed destroy retries exact queue");
}

static void test_va_interlock_has_vm_identity_without_queue(void)
{
    struct fixture *fixture = &g_fixture;
    struct agxw_context_description description;
    struct agxw_context_slot slot;
    uint32_t context_id;
    uint32_t generation;
    int32_t backend_status;

    init_fixture(fixture);
    description = make_description(fixture->vm_id, UINT64_C(0x3a3a));
    description.private_flags = AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK;
    check(agxw_context_create(&fixture->contexts, &fixture->vms,
                              &fixture->context_backend, &description,
                              &context_id, &generation, &backend_status) ==
              AGXW_CONTEXT_OK,
          "VA interlock context creates before user queue backing");
    check(fixture->creates == 0u && fixture->destroys == 0u,
          "VA interlock invokes no queue backend");
    check(agxw_context_lookup(&fixture->contexts, context_id, generation,
                              &slot) == AGXW_CONTEXT_OK &&
              slot.backend_materialized == 0u &&
              slot.backend_cookie == 0u &&
              slot.description.vm_id == fixture->vm_id,
          "VA interlock preserves generation-safe VM identity only");
    check_vm_references(fixture, 1u,
                        "VA interlock retains its parent VM");
    check(agxw_context_destroy(&fixture->contexts, &fixture->vms,
                               &fixture->context_backend, context_id,
                               generation, &backend_status) ==
              AGXW_CONTEXT_OK,
          "VA interlock destroy invokes no queue backend");
    check(fixture->destroys == 0u,
          "VA interlock destroy invokes no queue backend");
    check_vm_references(fixture, 0u,
                        "VA interlock destroy releases its VM retain");
}

static void test_video_node_contexts_skip_3d_queue_backend(void)
{
    struct fixture *fixture = &g_fixture;
    struct agxw_context_description description;
    struct agxw_context_slot slot;
    uint32_t ids[AGXW_NODE_COUNT - 1u];
    uint32_t gens[AGXW_NODE_COUNT - 1u];
    uint32_t bad_id, bad_gen;
    uint32_t node;
    int32_t backend_status;

    init_fixture(fixture);
    for (node = 1u; node < AGXW_NODE_COUNT; node++) {
        description = make_description(fixture->vm_id, UINT64_C(0x3b00) + node);
        description.node_ordinal = node;
        check(agxw_context_create(&fixture->contexts, &fixture->vms,
                                  &fixture->context_backend, &description,
                                  &ids[node - 1u], &gens[node - 1u],
                                  &backend_status) == AGXW_CONTEXT_OK,
              "auxiliary node context creates");
    }
    check(fixture->creates == 0u && fixture->destroys == 0u,
          "auxiliary node contexts invoke no 3D queue backend");
    for (node = 1u; node < AGXW_NODE_COUNT; node++) {
        check(agxw_context_lookup(&fixture->contexts, ids[node - 1u],
                                  gens[node - 1u], &slot) == AGXW_CONTEXT_OK &&
                  slot.backend_materialized == 0u &&
                  slot.description.node_ordinal == node,
              "auxiliary slot preserves node ordinal without backend queue");
    }
    description = make_description(fixture->vm_id, UINT64_C(0x3b99));
    description.node_ordinal = AGXW_NODE_COUNT;
    check(agxw_context_create(&fixture->contexts, &fixture->vms,
                              &fixture->context_backend, &description,
                              &bad_id, &bad_gen, &backend_status) ==
              AGXW_CONTEXT_ERR_ARGUMENT,
          "out-of-range node ordinal rejected");
    for (node = 1u; node < AGXW_NODE_COUNT; node++) {
        check(agxw_context_destroy(&fixture->contexts, &fixture->vms,
                                   &fixture->context_backend, ids[node - 1u],
                                   gens[node - 1u], &backend_status) ==
                  AGXW_CONTEXT_OK,
              "auxiliary context destroys without backend");
    }
    check(fixture->destroys == 0u,
          "auxiliary context destroy invokes no 3D queue backend");
    check_vm_references(fixture, 0u,
                        "auxiliary contexts release parent VM cleanly");
}

static void test_real_queue_busy_is_retryable(void)
{
    struct fixture *fixture = &g_fixture;
    struct agxw_context_description description;
    struct ntasi_agx_queue_reservation reservation;
    const uint32_t commands[NTASI_AGX_QUEUE_PIPE_COUNT] = {1u, 0u, 0u};
    const uint32_t events[NTASI_AGX_QUEUE_PIPE_COUNT] = {1u, 0u, 0u};
    uint32_t context_id;
    uint32_t generation;
    int32_t backend_status;

    init_fixture(fixture);
    description = make_description(fixture->vm_id, UINT64_C(0x4444));
    check(agxw_context_create(&fixture->contexts, &fixture->vms,
                              &fixture->context_backend, &description,
                              &context_id, &generation,
                              &backend_status) == AGXW_CONTEXT_OK,
          "busy test context creates");
    check(ntasi_agx_queue_prepare(&fixture->queues, context_id,
                                  commands, events, NULL, 0u,
                                  &reservation) == NTASI_AGX_QUEUE_OK,
          "proven queue ledger has prepared work");
    check(agxw_context_destroy(&fixture->contexts, &fixture->vms,
                               &fixture->context_backend, context_id,
                               generation, &backend_status) ==
              AGXW_CONTEXT_ERR_BACKEND && backend_status == -702,
          "real queue busy blocks context destroy");
    check_vm_references(fixture, 1u, "busy queue retains VM and identity");
    check(ntasi_agx_queue_abort(&fixture->queues, reservation.token) ==
              NTASI_AGX_QUEUE_OK,
          "unpublished queue transaction aborts");
    check(agxw_context_destroy(&fixture->contexts, &fixture->vms,
                               &fixture->context_backend, context_id,
                               generation, &backend_status) ==
              AGXW_CONTEXT_OK,
          "idle queue retirement retry succeeds");
}

static void test_validation_and_capacity(void)
{
    struct fixture *fixture = &g_fixture;
    struct agxw_context_description description;
    uint32_t ids[AGXW_MAX_CONTEXTS];
    uint32_t generations[AGXW_MAX_CONTEXTS];
    uint32_t context_id;
    uint32_t generation;
    uint32_t i;
    int32_t backend_status;

    init_fixture(fixture);
    description = make_description(fixture->vm_id, UINT64_C(0x5000));
    description.engine_affinity = 0u;
    check(agxw_context_create(&fixture->contexts, &fixture->vms,
                              &fixture->context_backend, &description,
                              &context_id, &generation, &backend_status) ==
              AGXW_CONTEXT_ERR_ARGUMENT && fixture->creates == 0u,
          "wrong engine affinity rejected before backend");
    description = make_description(fixture->vm_id, UINT64_C(0x5000));
    description.create_flags = 0u;
    check(agxw_context_create(&fixture->contexts, &fixture->vms,
                              &fixture->context_backend, &description,
                              &context_id, &generation, &backend_status) ==
              AGXW_CONTEXT_ERR_ARGUMENT && fixture->creates == 0u,
          "physical context rejected before backend");
    description = make_description(fixture->vm_id, UINT64_C(0x5000));
    description.usc_exec_base++;
    check(agxw_context_create(&fixture->contexts, &fixture->vms,
                              &fixture->context_backend, &description,
                              &context_id, &generation, &backend_status) ==
              AGXW_CONTEXT_ERR_ARGUMENT && fixture->creates == 0u,
          "misaligned USC base rejected before backend");

    for (i = 0; i < AGXW_MAX_CONTEXTS; i++) {
        description = make_description(
            fixture->vm_id, UINT64_C(0x6000) + (uint64_t)i);
        check(agxw_context_create(&fixture->contexts, &fixture->vms,
                                  &fixture->context_backend, &description,
                                  &ids[i], &generations[i],
                                  &backend_status) == AGXW_CONTEXT_OK,
              "all 256 proven queue slots materialize");
    }
    description = make_description(fixture->vm_id, UINT64_C(0x7000));
    check(agxw_context_create(&fixture->contexts, &fixture->vms,
                              &fixture->context_backend, &description,
                              &context_id, &generation, &backend_status) ==
              AGXW_CONTEXT_ERR_CAPACITY,
          "257th context is refused before backend");
    check_vm_references(fixture, AGXW_MAX_CONTEXTS,
                        "capacity owns one VM retain per context");
    for (i = 0; i < AGXW_MAX_CONTEXTS; i++) {
        check(agxw_context_destroy(&fixture->contexts, &fixture->vms,
                                   &fixture->context_backend, ids[i],
                                   generations[i], &backend_status) ==
                  AGXW_CONTEXT_OK,
              "capacity teardown retires every real queue");
    }
    check_vm_references(fixture, 0u,
                        "capacity teardown releases every VM retain");
}

int main(void)
{
    test_set_root_wrapper_shapes();
    test_fail_closed_preflight();
    test_success_destroy_and_generation();
    test_create_and_destroy_failures();
    test_va_interlock_has_vm_identity_without_queue();
    test_video_node_contexts_skip_3d_queue_backend();
    test_real_queue_busy_is_retryable();
    test_validation_and_capacity();
    printf("agxw-context: OK (%d checks)\n", g_checks);
    return 0;
}
