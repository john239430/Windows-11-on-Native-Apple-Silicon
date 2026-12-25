/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_vm.h"
#include "agxw_profile.h"
#include "agxw_contract.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-vm: FAIL: %s\n", what);
        exit(1);
    }
}

struct backend {
    uint32_t events[256];
    uint32_t event_count;
    uint32_t fail_create_id;
    uint32_t fail_destroy_id;
};

static int32_t create_context(void *context, uint32_t vm_id,
                              const struct agxw_vm_description *description)
{
    struct backend *backend = (struct backend *)context;

    check(description != NULL, "create receives a description");
    backend->events[backend->event_count++] = vm_id;
    if (backend->fail_create_id == vm_id) {
        return -1001;
    }
    return 0;
}

static int32_t destroy_context(void *context, uint32_t vm_id,
                               const struct agxw_vm_description *description)
{
    struct backend *backend = (struct backend *)context;

    check(description != NULL, "destroy receives a description");
    backend->events[backend->event_count++] = 100u + vm_id;
    if (backend->fail_destroy_id == vm_id) {
        return -1002;
    }
    return 0;
}

static void init_backend(struct backend *backend, struct agxw_vm_backend *ops)
{
    memset(backend, 0, sizeof(*backend));
    memset(ops, 0, sizeof(*ops));
    ops->context = backend;
    ops->create_context = create_context;
    ops->destroy_context = destroy_context;
}

static struct agxw_vm_description make_description(void)
{
    struct agxw_vm_description description;

    agxw_vm_description_init(&description);
    description.runtime_device_cookie = UINT64_C(0x123456789abcdef0);
    description.process_cookie = UINT64_C(0xfedcba9876543210);
    description.pasid = 47u;
    return description;
}

static void test_default_description_and_validation(void)
{
    struct agxw_vm_table table;
    struct agxw_vm_backend ops;
    struct agxw_vm_description description = make_description();
    struct backend backend;
    int32_t backend_status;
    uint32_t vm_id;

    check(description.kernel_start == AGXW_VM_KERNEL_START &&
              description.kernel_end == AGXW_VM_ADDRESS_END,
          "default VM uses measured T6020 kernel carveout");
    check((description.kernel_start & (AGXW_VM_PAGE_SIZE - 1u)) == 0u &&
              (description.kernel_end & (AGXW_VM_PAGE_SIZE - 1u)) == 0u,
          "default VM boundaries are 16 KiB aligned");

    agxw_vm_table_init(&table);
    init_backend(&backend, &ops);
    description.kernel_start++;
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_ERR_ARGUMENT,
          "misaligned kernel carveout rejected");
    description = make_description();
    description.kernel_start = description.kernel_end;
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_ERR_ARGUMENT,
          "empty kernel carveout rejected");
    check(backend.event_count == 0u && table.live_count == 0u,
          "invalid descriptions never reach hardware");
}

static void test_backend_preflight_and_transaction(void)
{
    struct agxw_vm_table table;
    struct agxw_vm_backend ops;
    struct agxw_vm_description description = make_description();
    struct agxw_vm_slot slot;
    struct backend backend;
    int32_t backend_status = 99;
    uint32_t vm_id = 99;

    agxw_vm_table_init(&table);
    init_backend(&backend, &ops);
    ops.create_context = NULL;
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_ERR_BACKEND_UNAVAILABLE,
          "missing UAT create callback rejected");
    check(vm_id == 0u && backend_status == 0 && table.live_count == 0u &&
              backend.event_count == 0u,
          "backend preflight is inert and clears outputs");

    init_backend(&backend, &ops);
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_OK,
          "real backend creates a UAT context");
    check(vm_id == 1u && table.live_count == 1u && backend.events[0] == 1u,
          "first WDDM device owns ASID one");
    check(agxw_vm_lookup(&table, vm_id, &slot) == AGXW_VM_OK,
          "published VM can be looked up");
    check(slot.state == AGXW_VM_SLOT_LIVE && slot.vm_id == 1u &&
              slot.description.runtime_device_cookie ==
                  description.runtime_device_cookie &&
              slot.description.process_cookie == description.process_cookie &&
              slot.description.pasid == description.pasid,
          "runtime/process/PASID identity published after UAT succeeds");
    check(agxw_vm_destroy(&table, &ops, vm_id, &backend_status) == AGXW_VM_OK,
          "UAT context destroys");
    check(table.live_count == 0u && backend.events[1] == 101u,
          "hardware destroy precedes slot release");
    check(agxw_vm_lookup(&table, vm_id, &slot) == AGXW_VM_ERR_NOT_FOUND,
          "destroyed VM identity is gone");
    check(agxw_vm_destroy(&table, &ops, vm_id, &backend_status) ==
              AGXW_VM_ERR_NOT_FOUND,
          "double destroy is refused");
}

static void test_create_and_destroy_failures_are_recoverable(void)
{
    struct agxw_vm_table table;
    struct agxw_vm_backend ops;
    struct agxw_vm_description description = make_description();
    struct agxw_vm_slot slot;
    struct backend backend;
    int32_t backend_status;
    uint32_t vm_id;

    agxw_vm_table_init(&table);
    init_backend(&backend, &ops);
    backend.fail_create_id = 1u;
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_ERR_BACKEND,
          "UAT allocation failure is returned");
    check(backend_status == -1001 && vm_id == 0u && table.live_count == 0u,
          "failed create publishes no identity");
    backend.fail_create_id = 0u;
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_OK && vm_id == 1u,
          "failed create returns its ASID slot for reuse");

    backend.fail_destroy_id = 1u;
    check(agxw_vm_destroy(&table, &ops, vm_id, &backend_status) ==
              AGXW_VM_ERR_BACKEND,
          "TTBAT unpublish failure is returned");
    check(backend_status == -1002 && table.live_count == 1u &&
              agxw_vm_lookup(&table, vm_id, &slot) == AGXW_VM_OK,
          "failed hardware destroy preserves the live identity");
    backend.fail_destroy_id = 0u;
    check(agxw_vm_destroy(&table, &ops, vm_id, &backend_status) == AGXW_VM_OK,
          "failed hardware destroy can be retried");
}

static void test_busy_lifetime(void)
{
    struct agxw_vm_table table;
    struct agxw_vm_backend ops;
    struct agxw_vm_description description = make_description();
    struct backend backend;
    int32_t backend_status;
    uint32_t vm_id;

    agxw_vm_table_init(&table);
    init_backend(&backend, &ops);
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_OK,
          "busy test creates VM");
    check(agxw_vm_retain(&table, vm_id) == AGXW_VM_OK,
          "child context retains VM");
    check(agxw_vm_destroy(&table, &ops, vm_id, &backend_status) ==
              AGXW_VM_ERR_BUSY,
          "live child blocks UAT teardown");
    check(backend.event_count == 1u,
          "busy destroy never calls hardware backend");
    check(agxw_vm_release(&table, vm_id) == AGXW_VM_OK,
          "child context releases VM");
    check(agxw_vm_release(&table, vm_id) == AGXW_VM_ERR_STATE,
          "retain underflow refused");
    check(agxw_vm_destroy(&table, &ops, vm_id, &backend_status) == AGXW_VM_OK,
          "VM destroys after last child release");
}

static void test_all_63_asids(void)
{
    struct agxw_vm_table table;
    struct agxw_vm_backend ops;
    struct agxw_vm_description description = make_description();
    struct backend backend;
    int32_t backend_status;
    uint32_t ids[AGXW_VM_MAX_USER_CONTEXTS];
    uint32_t i;
    uint32_t extra;

    agxw_vm_table_init(&table);
    init_backend(&backend, &ops);
    for (i = 0; i < AGXW_VM_MAX_USER_CONTEXTS; i++) {
        check(agxw_vm_create(&table, &ops, &description, &ids[i],
                             &backend_status) == AGXW_VM_OK,
              "ASID slot creates");
        check(ids[i] == i + 1u, "ASIDs are exactly 1 through 63");
    }
    check(table.live_count == 63u, "all 63 user contexts are live");
    check(agxw_vm_create(&table, &ops, &description, &extra,
                         &backend_status) == AGXW_VM_ERR_CAPACITY,
          "context zero stays reserved and a 64th device is refused");
    for (i = 0; i < AGXW_VM_MAX_USER_CONTEXTS; i++) {
        check(agxw_vm_destroy(&table, &ops, ids[i], &backend_status) ==
                  AGXW_VM_OK,
              "each ASID destroys");
    }
    check(table.live_count == 0u, "all ASID slots returned");
}

/* FAILURE-MODES-user-present-path.md P2 (the damage class): a CPU-completed
 * present fence is reported only after every older G17 fence, whatever that
 * work's state; never twice; never when an older or equal fence was already
 * reported. These are the rules the legacy drain applies
 * (AgxwG17RenderHoldsFence -> agxw_vm_g17_fence_holds) and the notify's
 * subsumption (agxw_vm_g17_fence_newer against LastCompletedFence). */
static struct agxw_vm_g17_fence_ring g_ring;

static void ring_reset(void)
{
    memset(&g_ring, 0, sizeof(g_ring));
}

static void ring_push(uint32_t fence, uint8_t state)
{
    struct agxw_vm_g17_fence *f;

    check(agxw_vm_g17_fence_push(&g_ring, fence, 1u, AGXW_VM_G17_FENCE_QUEUED) == 0,
          "fence order: push a G17 fence");
    f = agxw_vm_g17_fence_find(&g_ring, fence, 1u);
    check(f != NULL, "fence order: find the pushed fence");
    if (f != NULL)
        f->state = state;
}

/* The G17 notify: report or drop the head while it may go; returns reports. */
static uint32_t ring_notify(uint32_t *last_completed)
{
    struct agxw_vm_g17_fence head;
    uint32_t reports = 0u;

    for (;;) {
        uint32_t action = agxw_vm_g17_fence_report(&g_ring, *last_completed, &head);

        if (action == AGXW_VM_G17_REPORT_WAIT)
            return reports;
        if (action == AGXW_VM_G17_REPORT_SEND) {
            *last_completed = head.fence;
            reports++;
        }
        check(agxw_vm_g17_fence_pop(&g_ring, head.fence) == 0, "fence order: pop the head");
    }
}

/* The legacy drain for one queued present fence: 1 reported, 0 held, 2 subsumed. */
static int present_drain(uint32_t present, uint32_t *last_completed)
{
    if (agxw_vm_g17_fence_holds(agxw_vm_g17_fence_snapshot(&g_ring), present))
        return 0;
    if (!agxw_vm_g17_fence_newer(present, *last_completed))
        return 2;
    *last_completed = present;
    return 1;
}

static void test_present_fence_order(void)
{
    static const uint8_t live_states[] = {AGXW_VM_G17_FENCE_QUEUED, AGXW_VM_G17_FENCE_PUBLISHED,
                                          AGXW_VM_G17_FENCE_RETIRED, AGXW_VM_G17_FENCE_FAULTED};
    uint32_t last = 0u;

    ring_reset();
    check(present_drain(5u, &last) == 1 && last == 5u,
          "fence order: no G17 work: the present fence is reported at once");
    check(present_drain(5u, &last) == 2,
          "fence order: the same present fence again is subsumed, never reported twice");

    /* Older G17 work in each state holds a newer present fence until reported. */
    for (uint32_t i = 0u; i < sizeof(live_states); i++) {
        ring_reset();
        last = 9u;
        ring_push(10u, live_states[i]);
        check(present_drain(11u, &last) == 0 && last == 9u,
              "fence order: older G17 work (queued, published, retired or faulted, not yet "
              "reported) holds the present fence");
        check(present_drain(9u, &last) == 2,
              "fence order: a present fence older than the G17 work is not held, and is "
              "subsumed when already covered");
        if (live_states[i] == AGXW_VM_G17_FENCE_RETIRED ||
            live_states[i] == AGXW_VM_G17_FENCE_FAULTED) {
            check(ring_notify(&last) == 1u && last == 10u,
                  "fence order: the G17 fence is reported first");
            check(present_drain(11u, &last) == 1 && last == 11u,
                  "fence order: then the present fence, once");
        } else {
            check(ring_notify(&last) == 0u && present_drain(11u, &last) == 0,
                  "fence order: work still running keeps the present fence held");
        }
    }

    /* Cancelled work (its slot's fences dropped) and a lost adapter (all
     * dropped): never reported, popped, and the present fence goes. */
    ring_reset();
    last = 9u;
    ring_push(10u, AGXW_VM_G17_FENCE_QUEUED);
    check(agxw_vm_g17_fence_drop(&g_ring, 1u) == 1u, "fence order: cancel the slot's work");
    check(present_drain(11u, &last) == 0, "fence order: dropped but not yet popped still holds");
    check(ring_notify(&last) == 0u && last == 9u, "fence order: a dropped fence is never reported");
    check(present_drain(11u, &last) == 1 && last == 11u,
          "fence order: after the drop the present fence is reported");

    ring_reset();
    last = 99u;
    ring_push(100u, AGXW_VM_G17_FENCE_PUBLISHED);
    ring_push(102u, AGXW_VM_G17_FENCE_QUEUED);
    check(agxw_vm_g17_fence_drop(&g_ring, AGXW_VM_G17_ALL_SLOTS) == 2u,
          "fence order: the adapter lost: every fence dropped");
    check(ring_notify(&last) == 0u && present_drain(103u, &last) == 1,
          "fence order: a lost adapter releases the present fence without reporting G17");

    /* Two G17 fences around a present fence: it waits for the older one only. */
    ring_reset();
    last = 9u;
    ring_push(10u, AGXW_VM_G17_FENCE_RETIRED);
    ring_push(12u, AGXW_VM_G17_FENCE_QUEUED);
    check(present_drain(11u, &last) == 0, "fence order: held by the older G17 fence 10");
    check(ring_notify(&last) == 1u && last == 10u, "fence order: 10 reported, 12 still running");
    check(present_drain(11u, &last) == 1 && last == 11u,
          "fence order: 11 goes before the newer 12");
    check(present_drain(13u, &last) == 0, "fence order: 13 waits for 12");

    /* Fence ids wrap: an id past 0xffffffff is still newer. */
    ring_reset();
    last = UINT32_C(0xfffffffd);
    ring_push(UINT32_C(0xfffffffe), AGXW_VM_G17_FENCE_PUBLISHED);
    check(present_drain(1u, &last) == 0, "fence order: a wrapped present fence is held");
}

static void test_t6000_profile(void)
{
    const struct agxw_hardware_profile *g13 =
        agxw_profile_lookup(AGXW_PROFILE_T6000_G13);

    check(g13 != NULL && agxw_profile_valid(g13),
          "T6000/G13 profile is a source-defined profile");
    check(g13->id == AGXW_PROFILE_T6000_G13 && g13->uat.l0_bit == 39 &&
              g13->uat.oas == 0 && !agxw_profile_is_42bit(g13),
          "T6000 keeps the 39-bit G13/G14 UAT geometry");
    check(g13->user_start == AGXW_VM_USER_START &&
              g13->user_end == AGXW_VM_USER_END &&
              g13->private_start == AGXW_VM_KERNEL_START &&
              agxw_profile_root_index_bits(g13) == 3,
          "T6000 user/kernel windows and root index match G14");
    check(agxw_profile_user_range(g13, AGXW_VM_USER_START, 0x4000) &&
              !agxw_profile_user_range(
                  g13, AGXW_VM_KERNEL_CARVEOUT_BASE, 0x4000),
          "T6000 command admission keeps the G14 kernel carveout exclusion");
}

int main(void)
{
    test_default_description_and_validation();
    test_t6000_profile();
    test_backend_preflight_and_transaction();
    test_create_and_destroy_failures_are_recoverable();
    test_busy_lifetime();
    test_all_63_asids();
    test_present_fence_order();
    printf("agxw-vm: OK (%d checks)\n", g_checks);
    return 0;
}
