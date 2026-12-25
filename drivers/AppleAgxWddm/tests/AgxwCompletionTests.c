/* SPDX-License-Identifier: MIT */

#include "agxw_completion.h"
#include "agxw_scheduler_notification.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct agxw_completion_transaction completion_workspace;
#define agxw_completion_event_prepare(...) \
    agxw_completion_event_prepare(__VA_ARGS__, &completion_workspace)

struct fixture {
    struct ntasi_agx_queue_store queues;
    struct agxw_completion_store completions;
    struct ntasi_agx_event_channel_live live;
    uint8_t *ring;
    uint8_t *state;
    uint8_t *stamps;
};

static unsigned int checks;

static void check(int condition, const char *message)
{
    checks++;
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static void store_u32le(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static uint32_t load_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void fixture_init(struct fixture *fixture)
{
    size_t ring_size = (size_t)NTASI_AGX_EVENT_DRAIN_RING_COUNT *
                       NTASI_AGX_EVENT_MSG_SIZE;

    memset(fixture, 0, sizeof(*fixture));
    fixture->ring = (uint8_t *)calloc(1, ring_size);
    fixture->state = (uint8_t *)calloc(1, NTASI_AGX_CHANSTATE_SIZE);
    fixture->stamps = (uint8_t *)calloc(1, NTASI_AGX_EVENT_ARRAY_SIZE);
    check(fixture->ring != NULL && fixture->state != NULL &&
              fixture->stamps != NULL,
          "allocate completion fixture");
    ntasi_agx_queue_store_init(&fixture->queues);
    agxw_completion_store_init(&fixture->completions);
    fixture->live.channel = NTASI_AGX_CHAN_EVENT;
    fixture->live.ring.data = fixture->ring;
    fixture->live.ring.size = ring_size;
    fixture->live.ring.dva = UINT64_C(0xffffffa500000000);
    fixture->live.state.data = fixture->state;
    fixture->live.state.size = NTASI_AGX_CHANSTATE_SIZE;
    fixture->live.state.dva = UINT64_C(0xffffffa600000000);
    fixture->live.firmware_stamps.data = fixture->stamps;
    fixture->live.firmware_stamps.size = NTASI_AGX_EVENT_ARRAY_SIZE;
    fixture->live.firmware_stamps.dva = UINT64_C(0xffffffa700000000);
}

static void fixture_fini(struct fixture *fixture)
{
    free(fixture->stamps);
    free(fixture->state);
    free(fixture->ring);
    memset(fixture, 0, sizeof(*fixture));
}

static struct ntasi_agx_queue_reservation submit_pipe(
    struct fixture *fixture, uint32_t queue_id, uint32_t fence_id,
    uint32_t *owner_slot, bool publish, unsigned pipe)
{
    struct ntasi_agx_queue_reservation reservation;
    uint32_t counts[NTASI_AGX_QUEUE_PIPE_COUNT] = {0};
    uint32_t generation;

    counts[pipe] = 1u;

    memset(&reservation, 0, sizeof(reservation));
    check(ntasi_agx_queue_create(
              &fixture->queues, queue_id, 32u, &generation) ==
              NTASI_AGX_QUEUE_OK,
          "create logical queue");
    check(ntasi_agx_queue_prepare(
              &fixture->queues, queue_id, counts, counts, NULL, 0u,
              &reservation) == NTASI_AGX_QUEUE_OK,
          "reserve queue submission");
    check(agxw_completion_owner_register(
              &fixture->completions, &reservation, fence_id, owner_slot) ==
              AGXW_COMPLETION_OK,
          "retain WDDM scheduler fence owner");
    check(agxw_completion_owner_arm(
              &fixture->completions, *owner_slot, &reservation) ==
              AGXW_COMPLETION_OK &&
              ntasi_agx_queue_arm(
                  &fixture->queues, reservation.token) ==
                  NTASI_AGX_QUEUE_OK,
          "arm completion and queue ledgers");
    if (publish) {
        check(ntasi_agx_queue_publish(
                  &fixture->queues, reservation.token) ==
                  NTASI_AGX_QUEUE_OK &&
                  agxw_completion_owner_publish(
                      &fixture->completions, *owner_slot,
                      reservation.token) == AGXW_COMPLETION_OK,
              "publish queue and scheduler ownership");
    }
    return reservation;
}

static struct ntasi_agx_queue_reservation submit(
    struct fixture *fixture, uint32_t queue_id, uint32_t fence_id,
    uint32_t *owner_slot, bool publish)
{
    return submit_pipe(fixture, queue_id, fence_id, owner_slot, publish, 1u);
}

static struct ntasi_agx_queue_reservation submit_multi_pipe(
    struct fixture *fixture, uint32_t queue_id, uint32_t fence_id,
    uint32_t *owner_slot)
{
    struct ntasi_agx_queue_reservation reservation;
    const uint32_t counts[NTASI_AGX_QUEUE_PIPE_COUNT] = {1u, 1u, 0u};
    uint32_t generation;

    memset(&reservation, 0, sizeof(reservation));
    check(ntasi_agx_queue_create(
              &fixture->queues, queue_id, 32u, &generation) ==
              NTASI_AGX_QUEUE_OK,
          "create multi-pipe logical queue");
    check(ntasi_agx_queue_prepare(
              &fixture->queues, queue_id, counts, counts, NULL, 0u,
              &reservation) == NTASI_AGX_QUEUE_OK,
          "reserve multi-pipe queue submission");
    check(agxw_completion_owner_register(
              &fixture->completions, &reservation, fence_id, owner_slot) ==
              AGXW_COMPLETION_OK &&
              agxw_completion_owner_arm(
                  &fixture->completions, *owner_slot, &reservation) ==
              AGXW_COMPLETION_OK &&
              ntasi_agx_queue_arm(
                  &fixture->queues, reservation.token) ==
              NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_publish(
                  &fixture->queues, reservation.token) ==
              NTASI_AGX_QUEUE_OK &&
              agxw_completion_owner_publish(
                  &fixture->completions, *owner_slot,
                  reservation.token) == AGXW_COMPLETION_OK,
          "publish multi-pipe queue and scheduler ownership");
    return reservation;
}

static void post_flag(struct fixture *fixture, uint32_t entry_index,
                      uint8_t slot, uint32_t stamp)
{
    uint8_t *message = fixture->ring +
                       (size_t)entry_index * NTASI_AGX_EVENT_MSG_SIZE;

    memset(message, 0, NTASI_AGX_EVENT_MSG_SIZE);
    store_u32le(message, NTASI_AGX_EVENT_FLAG);
    store_u32le(message + 4u + (size_t)(slot / 32u) * 4u,
                UINT32_C(1) << (slot % 32u));
    store_u32le(fixture->stamps + (size_t)slot *
                                    NTASI_AGX_EVENT_STAMP_SIZE,
                stamp);
    store_u32le(fixture->state + NTASI_AGX_CHANSTATE_RPTR, entry_index);
    store_u32le(fixture->state + NTASI_AGX_CHANSTATE_WPTR,
                (entry_index + 1u) % NTASI_AGX_EVENT_DRAIN_RING_COUNT);
}

static void post_timeout(struct fixture *fixture, uint32_t entry_index,
                         int32_t slot, uint32_t pending_count)
{
    uint8_t *message = fixture->ring +
                       (size_t)entry_index * NTASI_AGX_EVENT_MSG_SIZE;

    memset(message, 0, NTASI_AGX_EVENT_MSG_SIZE);
    store_u32le(message, NTASI_AGX_EVENT_TIMEOUT);
    store_u32le(message + 0x0cu, (uint32_t)slot);
    store_u32le(fixture->state + NTASI_AGX_CHANSTATE_RPTR, entry_index);
    store_u32le(fixture->state + NTASI_AGX_CHANSTATE_WPTR,
                (entry_index + pending_count) %
                    NTASI_AGX_EVENT_DRAIN_RING_COUNT);
}

static void post_flag_message(struct fixture *fixture,
                              uint32_t entry_index, uint8_t slot)
{
    uint8_t *message = fixture->ring +
                       (size_t)entry_index * NTASI_AGX_EVENT_MSG_SIZE;

    memset(message, 0, NTASI_AGX_EVENT_MSG_SIZE);
    store_u32le(message, NTASI_AGX_EVENT_FLAG);
    store_u32le(message + 4u + (size_t)(slot / 32u) * 4u,
                UINT32_C(1) << (slot % 32u));
}

static void test_success_retry_and_exact_retirement(void)
{
    struct agxw_completion_transaction transaction;
    struct agxw_completion_notification notification;
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t owner_slot;

    fixture_init(&fixture);
    reservation = submit(&fixture, 7u, UINT32_C(0xfedcba98),
                         &owner_slot, true);
    post_flag(&fixture, 0u, reservation.event_slot[1],
              reservation.target_stamp[1]);
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK,
          "prepare Event completion without consuming rptr");
    check(load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 0u,
          "prepare retains application/Event message ownership");
    check(agxw_completion_event_apply(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 1u,
          "apply retires queue before committing Event rptr");

    memset(&notification, 0, sizeof(notification));
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              notification.token == reservation.token &&
              notification.owner_slot == owner_slot &&
              notification.submission_fence_id == UINT32_C(0xfedcba98) &&
              notification.succeeded &&
              notification.fault == NTASI_AGX_QUEUE_FAULT_NONE,
          "begin exact WDDM DMA-completed notification");
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
              AGXW_COMPLETION_ERR_OWNER,
          "in-flight scheduler callback cannot duplicate notification");
    check(agxw_completion_notification_cancel(
              &fixture.completions, &notification) == AGXW_COMPLETION_OK,
          "failed synchronize callback retains outcome for retry");
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              !notification.scheduler_notified &&
              agxw_completion_notification_mark_scheduler_notified(
                  &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              agxw_completion_notification_cancel(
                  &fixture.completions, &notification) ==
                  AGXW_COMPLETION_ERR_STATE,
          "accepted scheduler callback becomes a one-way boundary");
    memset(&notification, 0, sizeof(notification));
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              notification.scheduler_notified &&
              agxw_completion_notification_commit(
                  &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK,
          "post-notify cleanup retry resumes without replaying callback");
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_EMPTY &&
              fixture.completions.owners.records[owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_FREE &&
              fixture.completions.fences[owner_slot].token == 0u,
          "terminal owner and fence ledger release together");
    fixture_fini(&fixture);
}

static void test_unpublished_event_is_retained(void)
{
    struct agxw_completion_transaction transaction;
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t owner_slot;

    fixture_init(&fixture);
    reservation = submit(&fixture, 8u, 0u, &owner_slot, false);
    check(ntasi_agx_queue_publish(&fixture.queues, reservation.token) ==
              NTASI_AGX_QUEUE_OK,
          "publish queue before scheduler owner for negative test");
    post_flag(&fixture, 0u, reservation.event_slot[1],
              reservation.target_stamp[1]);
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_ERR_OWNER &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 0u &&
              transaction.state == AGXW_COMPLETION_TRANSACTION_EMPTY,
          "completion before durable scheduler owner cannot consume Event");
    check(agxw_completion_owner_publish(
              &fixture.completions, owner_slot, reservation.token) ==
              AGXW_COMPLETION_OK &&
              agxw_completion_event_prepare(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_OK &&
              agxw_completion_event_apply(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_OK,
          "same retained Event completes after scheduler owner publication");
    fixture_fini(&fixture);
}

static void test_host_failure_uses_same_fence_route(void)
{
    struct agxw_completion_notification notification;
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t owner_slot;

    fixture_init(&fixture);
    reservation = submit(&fixture, 9u, 77u, &owner_slot, true);
    ntasi_agx_queue_fail_all(
        &fixture.queues, NTASI_AGX_QUEUE_FAULT_TRANSPORT);
    memset(&notification, 0, sizeof(notification));
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              notification.token == reservation.token &&
              notification.submission_fence_id == 77u &&
              !notification.succeeded &&
              notification.fault == NTASI_AGX_QUEUE_FAULT_TRANSPORT,
          "host fail-all terminalizes exact published WDDM owner");
    check(agxw_completion_notification_commit(
              &fixture.queues, &fixture.completions, &notification) ==
              AGXW_COMPLETION_OK,
          "legal scheduler fault notification retires failed outcome");
    fixture_fini(&fixture);
}

static void test_failstop_backing_failure_retains_accepted_owner(void)
{
    struct agxw_completion_notification notification;
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t accepted_submission_count = 1u;
    uint32_t owner_slot;
    uint32_t index;

    fixture_init(&fixture);
    reservation = submit(&fixture, 12u, 14u, &owner_slot, true);
    ntasi_agx_queue_fail_all(
        &fixture.queues, NTASI_AGX_QUEUE_FAULT_RESET);

    /* Inject a writeback-finalization failure. The kernel must cancel the
     * begun notification before returning so the exact failed outcome and
     * owner remain available to the next physical-abandon pass. */
    memset(&notification, 0, sizeof(notification));
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              agxw_completion_notification_cancel(
                  &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              accepted_submission_count == 1u &&
              fixture.completions.fences[owner_slot].published &&
              !fixture.completions.fences[owner_slot]
                   .notification_in_progress,
          "writeback failure retains retryable accepted owner");

    /* Inject the second fallible point: backing retirement. This must have
     * the same cancellation semantics and still must not consume the count. */
    memset(&notification, 0, sizeof(notification));
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              notification.token == reservation.token &&
              agxw_completion_notification_cancel(
                  &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              accepted_submission_count == 1u,
          "backing-retire failure retains outcome and accepted count");

    /* Once backing cleanup succeeds, the same-lock commit is the first point
     * allowed to consume the outcome/owner; only that commit owns the count
     * decrement. This models the kernel's fixed abandon ordering. */
    memset(&notification, 0, sizeof(notification));
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              agxw_completion_notification_commit(
                  &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK,
          "successful retry commits retained fail-stop outcome");
    accepted_submission_count--;
    check(accepted_submission_count == 0u &&
              fixture.completions.owners.records[owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_FREE &&
              fixture.completions.fences[owner_slot].token == 0u &&
              agxw_completion_notification_begin(
                  &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_EMPTY,
          "successful fail-stop retry reaches zero accepted owners");
    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        check(fixture.queues.records[index].state ==
                  NTASI_AGX_QUEUE_RECORD_FREE,
              "successful fail-stop retry leaves no orphan queue record");
    }
    fixture_fini(&fixture);
}

static void test_reversible_owner_and_poison_boundary(void)
{
    struct agxw_completion_transaction transaction;
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t owner_slot;

    fixture_init(&fixture);
    reservation = submit(&fixture, 10u, 5u, &owner_slot, false);
    check(agxw_completion_owner_unarm(
              &fixture.completions, owner_slot, reservation.token) ==
                  AGXW_COMPLETION_OK &&
              ntasi_agx_queue_unarm_retained(
                  &fixture.queues, reservation.token) ==
                  NTASI_AGX_QUEUE_OK &&
              ntasi_agx_queue_abort(
                  &fixture.queues, reservation.token) ==
                  NTASI_AGX_QUEUE_OK &&
              agxw_completion_owner_abort(
                  &fixture.completions, owner_slot, reservation.token) ==
                  AGXW_COMPLETION_OK,
          "pre-visible arm can unwind without scheduler notification");
    fixture_fini(&fixture);

    fixture_init(&fixture);
    reservation = submit(&fixture, 11u, 6u, &owner_slot, true);
    post_flag(&fixture, 0u, reservation.event_slot[1],
              reservation.target_stamp[1]);
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK,
          "prepare poison-boundary Event");
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR, 2u);
    check(agxw_completion_event_apply(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_ERR_POISONED &&
              transaction.state == AGXW_COMPLETION_TRANSACTION_POISONED,
          "post-outcome rptr invariant breach poisons instead of replaying");
    check(agxw_completion_event_apply(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_ERR_POISONED &&
              agxw_completion_event_abort(&transaction) ==
                  AGXW_COMPLETION_ERR_POISONED,
          "poisoned Event transaction permits neither replay nor rollback");
    fixture_fini(&fixture);
}

static void test_compute_timeout_reset_owner(void)
{
    struct agxw_completion_timeout_identity identity = {0};
    enum agxw_completion_timeout_decision decision =
        AGXW_COMPLETION_TIMEOUT_MISMATCH;
    struct agxw_completion_transaction transaction = {0};
    struct agxw_completion_notification notification = {0};
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t owner;

    fixture_init(&fixture);
    reservation = submit_pipe(&fixture, 72u, 78796u, &owner, true, 2u);
    post_timeout(&fixture, 0u, reservation.event_slot[2], 1u);
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
          agxw_completion_event_timeout_probe(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &transaction, &decision, &identity) == AGXW_COMPLETION_OK &&
          decision == AGXW_COMPLETION_TIMEOUT_WAIT &&
          agxw_completion_reset_owns_halt(true, decision, &identity),
          "unreached G13 compute timeout leaves the halt to reset");
    check(!agxw_completion_reset_owns_halt(false, decision, &identity) &&
          !agxw_completion_reset_owns_halt(
              true, AGXW_COMPLETION_TIMEOUT_SUPERSEDED, &identity),
          "other hardware and proved late Flags retain worker recovery");
    check(agxw_completion_event_apply(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
          agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
          !notification.succeeded &&
          notification.fault == NTASI_AGX_QUEUE_FAULT_TIMEOUT &&
          notification.submission_fence_id == 78796u,
          "the original compute fence faults without fabricated completion");
    fixture_fini(&fixture);
}

static void test_timeout_recovery_precedes_late_flag_grace(void)
{
    struct agxw_completion_timeout_identity identity;
    enum agxw_completion_timeout_decision decision;
    struct agxw_completion_transaction transaction;
    struct agxw_completion_notification notification;
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t owner_slot;
    uint32_t recovery_attempts = 0u;
    bool firmware_halted = true;
    uint8_t slot;

    fixture_init(&fixture);
    reservation = submit(&fixture, 12u, 35u, &owner_slot, true);
    slot = reservation.event_slot[1];
    post_timeout(&fixture, 0u, slot, 1u);
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK,
          "prepare held-shape TIMEOUT before adjacent Flag arrives");
    memset(&identity, 0, sizeof(identity));
    check(agxw_completion_event_timeout_probe(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &transaction, &decision, &identity) ==
                  AGXW_COMPLETION_OK &&
              decision == AGXW_COMPLETION_TIMEOUT_WAIT &&
              !agxw_completion_reset_owns_halt(true, decision, &identity) &&
              identity.queue_id == reservation.queue_id &&
              identity.queue_generation == reservation.queue_generation &&
              identity.event_slot == slot && identity.pipe == 1u &&
              identity.target_stamp == reservation.target_stamp[1] &&
              identity.observed_stamp == 0u &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 0u,
          "stamp alone retains exact timeout owner and rptr");
    check(agxw_completion_event_abort(&transaction) ==
              AGXW_COMPLETION_OK &&
              fixture.completions.owners.records[owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_ARMED,
          "defer abort leaves queue/owner terminalization untouched");

    /* `.302` regression: firmware publishes neither the success stamp nor
     * its Flag while halted.  The KMD must perform exactly one recovery
     * before beginning its acquired-snapshot grace window. */
    recovery_attempts++;
    firmware_halted = false;
    store_u32le(fixture.stamps + (size_t)slot * 4u,
                reservation.target_stamp[1]);
    post_flag_message(&fixture, 1u, slot);
    store_u32le(fixture.state + NTASI_AGX_CHANSTATE_WPTR, 2u);
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
              agxw_completion_event_timeout_probe(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &transaction, &decision, &identity) ==
                  AGXW_COMPLETION_OK &&
              decision == AGXW_COMPLETION_TIMEOUT_SUPERSEDED &&
              identity.observed_stamp == reservation.target_stamp[1] &&
              !firmware_halted && recovery_attempts == 1u,
          "one recovery releases the adjacent same-slot success Flag");
    check(agxw_completion_event_timeout_discard(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &transaction) == AGXW_COMPLETION_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 1u &&
              fixture.completions.owners.records[owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_ARMED,
          "discard advances only TIMEOUT and preserves exact owner");
    memset(&notification, 0, sizeof(notification));
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
              AGXW_COMPLETION_EMPTY,
          "discard fabricates no scheduler terminal");
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
              agxw_completion_event_apply(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 2u,
          "ordinary adjacent Flag path performs sole completion apply");
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              notification.token == reservation.token &&
              notification.submission_fence_id == 35u &&
              notification.succeeded &&
              notification.fault == NTASI_AGX_QUEUE_FAULT_NONE,
          "late Flag emits exact normal scheduler success once");
    fixture_fini(&fixture);
}

static void test_timeout_grace_ineligible_and_expiry_stay_fatal(void)
{
    struct agxw_completion_timeout_identity identity;
    enum agxw_completion_timeout_decision decision;
    struct agxw_completion_transaction transaction;
    struct agxw_completion_notification notification;
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t owner_slot;
    uint32_t record_index;
    uint8_t slot;

    fixture_init(&fixture);
    reservation = submit(&fixture, 13u, 41u, &owner_slot, true);
    slot = reservation.event_slot[1];
    post_timeout(&fixture, 0u, slot, 2u);
    post_flag_message(&fixture, 1u, slot);
    store_u32le(fixture.stamps + (size_t)slot * 4u,
                reservation.target_stamp[1] - 0x100u);
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
              agxw_completion_event_timeout_probe(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &transaction, &decision, &identity) ==
                  AGXW_COMPLETION_OK &&
              decision == AGXW_COMPLETION_TIMEOUT_WAIT,
          "same-slot Flag behind target remains grace-only");
    check(agxw_completion_event_apply(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK,
          "bounded grace expiry preserves original TIMEOUT apply");
    memset(&notification, 0, sizeof(notification));
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              !notification.succeeded &&
              notification.fault == NTASI_AGX_QUEUE_FAULT_TIMEOUT,
          "expired TIMEOUT emits original scheduler fault");
    fixture_fini(&fixture);

    fixture_init(&fixture);
    reservation = submit(&fixture, 14u, 42u, &owner_slot, true);
    slot = reservation.event_slot[1];
    post_timeout(&fixture, 0u, slot, 2u);
    post_flag_message(
        &fixture, 1u,
        (uint8_t)((slot + 1u) % NTASI_AGX_EVENT_SLOT_COUNT));
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
              agxw_completion_event_timeout_probe(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &transaction, &decision, &identity) ==
                  AGXW_COMPLETION_OK &&
              decision == AGXW_COMPLETION_TIMEOUT_MISMATCH &&
              agxw_completion_event_apply(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_OK,
          "wrong-slot adjacent Flag applies TIMEOUT immediately");
    fixture_fini(&fixture);

    fixture_init(&fixture);
    post_timeout(&fixture, 7u, 9, 1u);
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
              agxw_completion_event_timeout_probe(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &transaction, &decision, &identity) ==
                  AGXW_COMPLETION_OK &&
              decision == AGXW_COMPLETION_TIMEOUT_MISMATCH &&
              agxw_completion_event_apply(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 8u,
          "no-live TIMEOUT keeps legacy consume/apply semantics");
    fixture_fini(&fixture);

    fixture_init(&fixture);
    reservation = submit(&fixture, 15u, 43u, &owner_slot, true);
    post_timeout(&fixture, 0u, -1, 1u);
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
              agxw_completion_event_timeout_probe(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &transaction, &decision, &identity) ==
                  AGXW_COMPLETION_OK &&
              decision == AGXW_COMPLETION_TIMEOUT_UNSCOPED &&
              agxw_completion_event_apply(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_OK,
          "negative-slot TIMEOUT requires unscoped recovery before apply");
    fixture_fini(&fixture);

    fixture_init(&fixture);
    reservation = submit(&fixture, 16u, 44u, &owner_slot, true);
    slot = reservation.event_slot[1];
    post_timeout(&fixture, 0u, slot, 2u);
    post_flag_message(&fixture, 1u, slot);
    store_u32le(fixture.stamps + (size_t)slot * 4u,
                reservation.target_stamp[1]);
    fixture.queues.slots[slot].queue_generation++;
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
              agxw_completion_event_timeout_probe(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &transaction, &decision, &identity) ==
                  AGXW_COMPLETION_OK &&
              decision == AGXW_COMPLETION_TIMEOUT_MISMATCH &&
              agxw_completion_event_apply(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_OK,
          "stale slot generation cannot discharge an older TIMEOUT");
    fixture_fini(&fixture);

    fixture_init(&fixture);
    reservation = submit(&fixture, 17u, 45u, &owner_slot, true);
    slot = reservation.event_slot[1];
    post_timeout(&fixture, 0u, slot, 2u);
    post_flag_message(&fixture, 1u, slot);
    store_u32le(fixture.stamps + (size_t)slot * 4u,
                reservation.target_stamp[1]);
    memset(&transaction, 0, sizeof(transaction));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK,
          "prepare TIMEOUT before frontier record disappears");
    for (record_index = 0u;
         record_index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS;
         record_index++) {
        if (fixture.queues.records[record_index].token ==
            reservation.token) {
            fixture.queues.records[record_index].state =
                NTASI_AGX_QUEUE_RECORD_FREE;
            break;
        }
    }
    check(record_index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS &&
              agxw_completion_event_timeout_probe(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &transaction, &decision, &identity) ==
                  AGXW_COMPLETION_OK &&
              decision == AGXW_COMPLETION_TIMEOUT_MISMATCH &&
              agxw_completion_event_abort(&transaction) ==
                  AGXW_COMPLETION_OK,
          "record-not-frontier TIMEOUT cannot enter grace or supersede");
    fixture_fini(&fixture);
}

static void test_timeout_progress_grace_uses_monotonic_time(void)
{
    struct agxw_completion_timeout_identity identity;
    struct agxw_completion_timeout_grace grace;
    enum agxw_completion_timeout_grace_result result;
    bool made_progress;

    memset(&identity, 0, sizeof(identity));
    identity.pipe_mask = UINT8_C(0x3);
    identity.pipe_observed_stamp[0] = UINT32_C(0x03000100);
    identity.pipe_observed_stamp[1] = UINT32_C(0x04000100);
    agxw_completion_timeout_grace_init(&grace, &identity);
    agxw_completion_timeout_grace_recovered(&grace, UINT64_C(1000));

    for (unsigned int invocation = 0u; invocation < 256u; invocation++) {
        made_progress = true;
        result = agxw_completion_timeout_grace_update(
            &grace, &identity, UINT64_C(1050), UINT64_C(100),
            UINT64_C(1000), &made_progress);
        check(result == AGXW_COMPLETION_TIMEOUT_GRACE_WAIT &&
                  !made_progress,
              "rapid drain invocations cannot consume a time window");
    }
    made_progress = true;
    check(agxw_completion_timeout_grace_update(
              &grace, &identity, UINT64_C(1099), UINT64_C(100),
              UINT64_C(1000), &made_progress) ==
                  AGXW_COMPLETION_TIMEOUT_GRACE_WAIT &&
              !made_progress,
          "no-progress grace remains live before monotonic inactivity");
    check(agxw_completion_timeout_grace_update(
              &grace, &identity, UINT64_C(1100), UINT64_C(100),
              UINT64_C(1000), &made_progress) ==
                  AGXW_COMPLETION_TIMEOUT_GRACE_EXPIRED,
          "no-progress grace expires at monotonic inactivity boundary");

    agxw_completion_timeout_grace_init(&grace, &identity);
    agxw_completion_timeout_grace_recovered(&grace, UINT64_C(1200));
    identity.pipe_observed_stamp[0] |= UINT32_C(0x5a);
    check(agxw_completion_timeout_grace_update(
              &grace, &identity, UINT64_C(1250), UINT64_C(100),
              UINT64_C(1000), &made_progress) ==
                  AGXW_COMPLETION_TIMEOUT_GRACE_WAIT &&
              !made_progress && grace.last_progress_100ns == UINT64_C(1200),
          "low-byte stamp status churn cannot refresh inactivity");
    identity.pipe_observed_stamp[0] ^= UINT32_C(0x5a);

    agxw_completion_timeout_grace_init(&grace, &identity);
    agxw_completion_timeout_grace_recovered(&grace, UINT64_C(2000));
    identity.pipe_observed_stamp[1] = UINT32_C(0x04000200);
    check(agxw_completion_timeout_grace_update(
              &grace, &identity, UINT64_C(2090), UINT64_C(100),
              UINT64_C(1000), &made_progress) ==
                  AGXW_COMPLETION_TIMEOUT_GRACE_WAIT &&
              made_progress && grace.last_progress_100ns == UINT64_C(2090),
          "exact same-record stamp progress refreshes inactivity");
    made_progress = true;
    check(agxw_completion_timeout_grace_update(
              &grace, &identity, UINT64_C(2189), UINT64_C(100),
              UINT64_C(1000), &made_progress) ==
                  AGXW_COMPLETION_TIMEOUT_GRACE_WAIT &&
              !made_progress,
          "refreshed inactivity remains bounded by progress time");
    identity.reached_pipe_mask = UINT8_C(0x2);
    check(agxw_completion_timeout_grace_update(
              &grace, &identity, UINT64_C(2190), UINT64_C(100),
              UINT64_C(1000), &made_progress) ==
                  AGXW_COMPLETION_TIMEOUT_GRACE_WAIT &&
              made_progress && grace.last_progress_100ns == UINT64_C(2190),
          "new exact sibling Flag progress refreshes inactivity only");

    for (uint64_t now = UINT64_C(2280); now < UINT64_C(3000);
         now += UINT64_C(90)) {
        identity.pipe_observed_stamp[1] =
            ntasi_agx_stamp_next(identity.pipe_observed_stamp[1]);
        check(agxw_completion_timeout_grace_update(
                  &grace, &identity, now, UINT64_C(100),
                  UINT64_C(1000), &made_progress) ==
                      AGXW_COMPLETION_TIMEOUT_GRACE_WAIT &&
                  made_progress,
              "exact progress may extend inactivity before absolute cap");
    }
    identity.pipe_observed_stamp[1] =
        ntasi_agx_stamp_next(identity.pipe_observed_stamp[1]);
    check(agxw_completion_timeout_grace_update(
              &grace, &identity, UINT64_C(3000), UINT64_C(100),
              UINT64_C(1000), &made_progress) ==
                  AGXW_COMPLETION_TIMEOUT_GRACE_EXPIRED,
          "repeated progress cannot cross absolute monotonic deadline");

    identity.pipe_mask = UINT8_C(0x1);
    identity.reached_pipe_mask = 0u;
    identity.pipe_observed_stamp[0] = UINT32_C(0xffffff00);
    identity.pipe_observed_stamp[1] = 0u;
    agxw_completion_timeout_grace_init(&grace, &identity);
    agxw_completion_timeout_grace_recovered(&grace, UINT64_C(4000));
    identity.pipe_observed_stamp[0] = UINT32_C(0x00000000);
    check(agxw_completion_timeout_grace_update(
              &grace, &identity, UINT64_C(4010), UINT64_C(100),
              UINT64_C(1000), &made_progress) ==
                  AGXW_COMPLETION_TIMEOUT_GRACE_WAIT &&
              made_progress,
          "stamp wrap is monotonic progress, never synthetic completion");
    identity.pipe_observed_stamp[0] = UINT32_C(0xfffffe00);
    check(agxw_completion_timeout_grace_update(
              &grace, &identity, UINT64_C(4020), UINT64_C(100),
              UINT64_C(1000), &made_progress) ==
                  AGXW_COMPLETION_TIMEOUT_GRACE_MISMATCH,
          "stamp regression fails closed instead of inheriting grace");
}

static void test_timeout_multi_pipe_flag_reordering(void)
{
    struct agxw_completion_timeout_identity identity;
    enum agxw_completion_timeout_decision decision;
    struct agxw_completion_transaction transaction;
    struct agxw_completion_notification notification;
    struct ntasi_agx_queue_reservation reservation;
    struct fixture fixture;
    uint32_t owner_slot;

    fixture_init(&fixture);
    reservation = submit_multi_pipe(&fixture, 18u, 46u, &owner_slot);
    post_timeout(&fixture, 0u, reservation.event_slot[0], 3u);
    post_flag_message(&fixture, 1u, reservation.event_slot[1]);
    post_flag_message(&fixture, 2u, reservation.event_slot[0]);
    store_u32le(
        fixture.stamps + (size_t)reservation.event_slot[0] * 4u,
        reservation.target_stamp[0]);
    store_u32le(
        fixture.stamps + (size_t)reservation.event_slot[1] * 4u,
        reservation.target_stamp[1]);
    memset(&transaction, 0, sizeof(transaction));
    memset(&identity, 0, sizeof(identity));
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
              agxw_completion_event_timeout_probe(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &transaction, &decision, &identity) ==
                  AGXW_COMPLETION_OK &&
              decision == AGXW_COMPLETION_TIMEOUT_SUPERSEDED &&
              identity.token == reservation.token &&
              identity.pipe_mask == UINT8_C(0x3) &&
              identity.reached_pipe_mask == UINT8_C(0x3) &&
              identity.event_slot == reservation.event_slot[0] &&
              identity.target_stamp == reservation.target_stamp[0],
          ".305 exact sibling-pipe Flag precedes timed-out pipe Flag");
    check(agxw_completion_event_timeout_discard(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &transaction) == AGXW_COMPLETION_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 1u &&
              fixture.completions.owners.records[owner_slot].state ==
                  NTASI_AGX_SUBMISSION_OWNER_ARMED,
          "multi-pipe proof discards only TIMEOUT");
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
              agxw_completion_event_apply(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 2u,
          "ordinary sibling Flag retires only its pipe");
    memset(&notification, 0, sizeof(notification));
    check(agxw_completion_notification_begin(
              &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_EMPTY,
          "sibling Flag cannot terminalize multi-pipe owner early");
    check(agxw_completion_event_prepare(
              &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
              &fixture.completions, &transaction) == AGXW_COMPLETION_OK &&
              agxw_completion_event_apply(
                  &ntasi_agx_ver_g14x, &fixture.live, &fixture.queues,
                  &fixture.completions, &transaction) ==
                  AGXW_COMPLETION_OK &&
              load_u32le(fixture.state + NTASI_AGX_CHANSTATE_RPTR) == 3u &&
              agxw_completion_notification_begin(
                  &fixture.queues, &fixture.completions, &notification) ==
                  AGXW_COMPLETION_OK &&
              notification.token == reservation.token &&
              notification.submission_fence_id == 46u &&
              notification.succeeded,
          "timed-out pipe Flag emits one normal multi-pipe success");
    fixture_fini(&fixture);
}

static void test_reset_retains_only_paging_scheduler_terminals(void)
{
    uint64_t ring[8] = {0u};
    uint32_t head;
    uint32_t tail;
    uint32_t count;

    ring[6] = agxw_scheduler_notification_pack(4u, false, true);
    ring[7] = agxw_scheduler_notification_pack(5u, false, false);
    ring[0] = agxw_scheduler_notification_pack(7u, false, true);
    ring[1] = agxw_scheduler_notification_pack(8u, true, false);
    ring[2] = agxw_scheduler_notification_pack(9u, true, true);
    check(agxw_scheduler_notification_retain_paging(
              ring, 8u, 6u, 5u, &head, &tail, &count),
          "compact wrapped reset scheduler ring");
    check(head == 6u && tail == 1u && count == 3u,
          "reset retains exact wrapped paging population");
    check((uint32_t)ring[6] == 4u &&
              agxw_scheduler_notification_is_paging(ring[6]) &&
              (uint32_t)ring[7] == 7u &&
              agxw_scheduler_notification_is_paging(ring[7]) &&
              (uint32_t)ring[0] == 9u &&
              agxw_scheduler_notification_is_paging(ring[0]),
          "reset preserves paging FIFO order and fault terminal");
    check(ring[1] == 0u && ring[2] == 0u,
          "reset discards stale nonpaging terminals");

    ring[3] = agxw_scheduler_notification_pack(10u, false, false);
    ring[4] = agxw_scheduler_notification_pack(11u, true, false);
    check(agxw_scheduler_notification_retain_paging(
              ring, 8u, 3u, 2u, &head, &tail, &count) &&
              head == 0u && tail == 0u && count == 0u &&
              ring[3] == 0u && ring[4] == 0u,
          "all-nonpaging reset epoch becomes an empty canonical ring");
}

enum preempt_tail_test_event {
    PREEMPT_TAIL_TEST_PUBLISH = 1,
    PREEMPT_TAIL_TEST_DPC = 2,
};

struct preempt_tail_test_backend {
    unsigned int events[2];
    unsigned int event_count;
    unsigned int publish_calls;
    unsigned int dpc_calls;
    uint32_t published_count;
    bool pending_after_publish;
    bool dpc_result;
};

static bool preempt_tail_test_publish(
    void *context, uint32_t *published_count)
{
    struct preempt_tail_test_backend *backend =
        (struct preempt_tail_test_backend *)context;

    backend->publish_calls++;
    backend->events[backend->event_count++] = PREEMPT_TAIL_TEST_PUBLISH;
    *published_count = backend->published_count;
    return backend->pending_after_publish;
}

static bool preempt_tail_test_dpc(void *context)
{
    struct preempt_tail_test_backend *backend =
        (struct preempt_tail_test_backend *)context;

    backend->dpc_calls++;
    backend->events[backend->event_count++] = PREEMPT_TAIL_TEST_DPC;
    return backend->dpc_result;
}

static void test_preempt_tail_publishes_before_one_dpc(void)
{
    struct preempt_tail_test_backend backend;
    struct agxw_preempt_tail_result result;

    memset(&backend, 0, sizeof(backend));
    memset(&result, 0xff, sizeof(result));
    backend.published_count = 1u;
    backend.dpc_result = true;
    check(agxw_preempt_tail_dispatch(
              true, &backend, preempt_tail_test_publish,
              preempt_tail_test_dpc, &result),
          "dispatch idle completion tail");
    check(backend.event_count == 2u &&
              backend.events[0] == PREEMPT_TAIL_TEST_PUBLISH &&
              backend.events[1] == PREEMPT_TAIL_TEST_DPC,
          "ready preempts publish before scheduler DPC request");
    check(backend.publish_calls == 1u && backend.dpc_calls == 1u,
          "idle tail performs one preempt drain and one DPC request");
    check(result.publish_attempted && result.published_count == 1u &&
              !result.pending_after_publish && result.dpc_request_result,
          "idle tail returns exact publish and DPC outcomes");

    memset(&backend, 0, sizeof(backend));
    backend.pending_after_publish = true;
    check(agxw_preempt_tail_dispatch(
              true, &backend, preempt_tail_test_publish,
              preempt_tail_test_dpc, &result) &&
              result.publish_attempted && result.pending_after_publish &&
              !result.dpc_request_result,
          "failed or coalesced DPC preserves pending-preempt result");
    check(backend.publish_calls == 1u && backend.dpc_calls == 1u &&
              backend.events[0] == PREEMPT_TAIL_TEST_PUBLISH &&
              backend.events[1] == PREEMPT_TAIL_TEST_DPC,
          "pending preempt still precedes the single DPC request");

    memset(&backend, 0, sizeof(backend));
    backend.dpc_result = true;
    check(agxw_preempt_tail_dispatch(
              false, &backend, NULL, preempt_tail_test_dpc, &result),
          "dispatch non-idle completion tail");
    check(backend.publish_calls == 0u && backend.dpc_calls == 1u &&
              backend.event_count == 1u &&
              backend.events[0] == PREEMPT_TAIL_TEST_DPC &&
              !result.publish_attempted && result.published_count == 0u,
          "non-idle completion requests one DPC without preempt drain");

    memset(&backend, 0, sizeof(backend));
    check(!agxw_preempt_tail_dispatch(
              true, &backend, NULL, preempt_tail_test_dpc, &result) &&
              backend.event_count == 0u,
          "missing idle publish callback fails before side effects");
    check(!agxw_preempt_tail_dispatch(
              true, &backend, preempt_tail_test_publish, NULL, &result) &&
              backend.event_count == 0u,
          "missing DPC callback fails before side effects");
}

enum scheduler_worker_test_event {
    SCHEDULER_WORKER_TEST_LEGACY = 1,
    SCHEDULER_WORKER_TEST_SERVICE = 2,
    SCHEDULER_WORKER_TEST_PREEMPT = 3,
    SCHEDULER_WORKER_TEST_DPC = 4,
};

struct scheduler_worker_test_backend {
    unsigned int events[4];
    unsigned int event_count;
    uint32_t legacy_published;
    uint32_t preempt_published;
    bool legacy_pending;
    bool preempt_pending;
    bool dpc_result;
};

static bool scheduler_worker_test_legacy(
    void *context, uint32_t *published_count)
{
    struct scheduler_worker_test_backend *backend =
        (struct scheduler_worker_test_backend *)context;

    backend->events[backend->event_count++] = SCHEDULER_WORKER_TEST_LEGACY;
    *published_count = backend->legacy_published;
    return backend->legacy_pending;
}

static void scheduler_worker_test_service(void *context)
{
    struct scheduler_worker_test_backend *backend =
        (struct scheduler_worker_test_backend *)context;

    backend->events[backend->event_count++] = SCHEDULER_WORKER_TEST_SERVICE;
}

static bool scheduler_worker_test_preempt(
    void *context, uint32_t *published_count)
{
    struct scheduler_worker_test_backend *backend =
        (struct scheduler_worker_test_backend *)context;

    backend->events[backend->event_count++] = SCHEDULER_WORKER_TEST_PREEMPT;
    *published_count = backend->preempt_published;
    return backend->preempt_pending;
}

static bool scheduler_worker_test_request_dpc(void *context)
{
    struct scheduler_worker_test_backend *backend =
        (struct scheduler_worker_test_backend *)context;

    backend->events[backend->event_count++] = SCHEDULER_WORKER_TEST_DPC;
    return backend->dpc_result;
}

static void test_scheduler_worker_drains_legacy_then_preempt_before_one_dpc(void)
{
    struct scheduler_worker_test_backend backend;
    struct agxw_scheduler_worker_result result;

    memset(&backend, 0, sizeof(backend));
    backend.legacy_published = 1u;
    backend.preempt_published = 1u;
    backend.dpc_result = true;
    check(agxw_scheduler_worker_dispatch(
              &backend, scheduler_worker_test_legacy,
              scheduler_worker_test_service,
              scheduler_worker_test_preempt,
              scheduler_worker_test_request_dpc, &result),
          "dispatch PASSIVE scheduler worker transaction");
    check(backend.event_count == 4u &&
              backend.events[0] == SCHEDULER_WORKER_TEST_LEGACY &&
              backend.events[1] == SCHEDULER_WORKER_TEST_SERVICE &&
              backend.events[2] == SCHEDULER_WORKER_TEST_PREEMPT &&
              backend.events[3] == SCHEDULER_WORKER_TEST_DPC,
          "legacy and preempt notifications precede one scheduler DPC");
    check(result.legacy_published_count == 1u &&
              result.preempt_published_count == 1u &&
              result.dpc_request_attempted && result.dpc_request_result,
          "scheduler worker reports exact combined publication result");

    memset(&backend, 0, sizeof(backend));
    backend.legacy_pending = true;
    backend.preempt_pending = true;
    check(agxw_scheduler_worker_dispatch(
              &backend, scheduler_worker_test_legacy,
              scheduler_worker_test_service,
              scheduler_worker_test_preempt,
              scheduler_worker_test_request_dpc, &result),
          "dispatch worker with retained synthetic terminals");
    check(backend.event_count == 3u &&
              backend.events[0] == SCHEDULER_WORKER_TEST_LEGACY &&
              backend.events[1] == SCHEDULER_WORKER_TEST_SERVICE &&
              backend.events[2] == SCHEDULER_WORKER_TEST_PREEMPT &&
              result.legacy_pending && result.preempt_pending &&
              !result.dpc_request_attempted,
          "empty publication requests no spurious scheduler DPC");
}

static void test_scheduler_timer_retries_dpc_and_queues_worker(void)
{
    struct agxw_scheduler_timer_plan plan;

    plan = agxw_scheduler_timer_plan(true, true, false, false, false);
    check(plan.retry_residual_dpc && plan.queue_passive_worker,
          "live residual generation also queues PASSIVE terminal worker");

    plan = agxw_scheduler_timer_plan(true, false, true, false, true);
    check(plan.retry_residual_dpc && !plan.queue_passive_worker,
          "retained GPU stop retries only the live display DPC");

    plan = agxw_scheduler_timer_plan(false, true, false, false, false);
    check(!plan.retry_residual_dpc && plan.queue_passive_worker,
          "synthetic terminal worker does not require residual DPC");

    plan = agxw_scheduler_timer_plan(true, true, true, true, false);
    check(plan.retry_residual_dpc && !plan.queue_passive_worker,
          "stopping adapter forbids PASSIVE worker after DPC retry");
}

static void test_preempt_admission_epochs_define_exact_boundaries(void)
{
    uint64_t open = agxw_preempt_admission_pack(0u, false, 0u);
    uint64_t first_closed;
    uint64_t first_open;
    uint64_t second_closed;
    uint64_t wrapped_closed;

    first_closed = agxw_preempt_admission_close(open);
    check(agxw_preempt_admission_is_closed(first_closed) &&
              agxw_preempt_admission_epoch(first_closed) == 1u,
          "first preempt atomically closes admission in epoch one");
    check(agxw_preempt_epoch_before(0u, 1u) &&
              !agxw_preempt_epoch_before(1u, 1u),
          "only pre-boundary work is detached from the first epoch");

    first_open = agxw_preempt_admission_reopen(first_closed);
    check(!agxw_preempt_admission_is_closed(first_open) &&
              agxw_preempt_admission_epoch(first_open) == 1u,
          "DPC acknowledgement reopens without changing the boundary");
    second_closed = agxw_preempt_admission_close(first_open);
    check(agxw_preempt_admission_epoch(second_closed) == 2u &&
              agxw_preempt_epoch_before(1u, 2u) &&
              !agxw_preempt_epoch_before(2u, 1u),
          "a second queued preempt subsumes work held after the first");

    wrapped_closed = agxw_preempt_admission_close(
        agxw_preempt_admission_pack(UINT32_MAX, false, 0u));
    check(agxw_preempt_admission_is_closed(wrapped_closed) &&
              agxw_preempt_admission_epoch(wrapped_closed) == 0u &&
              agxw_preempt_epoch_before(
                  UINT32_MAX, 0u),
          "32-bit admission epoch wraps without losing old-work order");

    first_closed = agxw_preempt_admission_close(
        agxw_preempt_admission_acquire(open));
    check(agxw_preempt_admission_is_closed(first_closed) &&
              agxw_preempt_admission_references(first_closed) == 1u &&
              !agxw_preempt_admission_can_reopen(
                  first_closed, 1u, true),
          "atomic close preserves an admitted pre-boundary reference");
    first_closed = agxw_preempt_admission_acquire(first_closed);
    check(agxw_preempt_admission_references(first_closed) == 2u,
          "post-boundary submit holds the same closed rundown while staging");
    first_closed = agxw_preempt_admission_release(first_closed);
    first_closed = agxw_preempt_admission_release(first_closed);
    check(!agxw_preempt_admission_can_reopen(
              first_closed, 1u, false) &&
              agxw_preempt_admission_can_reopen(
                  first_closed, 1u, true),
          "zero references cannot reopen until every held submit is staged");
}

static void test_preempt_terminal_waits_for_exact_dpc_generation(void)
{
    const uint32_t target = UINT32_C(77);

    check(!agxw_preempt_transaction_can_retire(
              AGXW_PREEMPT_TRANSACTION_NEEDS_DPC, target, target),
          "published PREEMPTED cannot retire before a DPC target is bound");
    check(!agxw_preempt_transaction_can_retire(
              AGXW_PREEMPT_TRANSACTION_WAIT_DPC, target - 1u, target),
          "transaction stays closed before its exact scheduler DPC ack");
    check(agxw_preempt_transaction_can_retire(
              AGXW_PREEMPT_TRANSACTION_WAIT_DPC, target, target) &&
              agxw_preempt_transaction_can_retire(
                  AGXW_PREEMPT_TRANSACTION_WAIT_DPC,
                  target + 1u, target),
          "exact or later DPC acknowledgement retires the terminal");
    check(!agxw_scheduler_dpc_generation_reached(
              UINT32_MAX - 1u, UINT32_MAX) &&
              agxw_scheduler_dpc_generation_reached(0u, UINT32_MAX),
          "scheduler DPC acknowledgement comparison is wrap safe");
    check(agxw_preempt_diagnostic_state(
              AGXW_PREEMPT_TRANSACTION_WAIT_DPC,
              agxw_preempt_admission_pack(1u, true, 7u), true) ==
              (AGXW_PREEMPT_TRANSACTION_WAIT_DPC | (1u << 2) |
               (1u << 3) | (7u << 16)),
          "diagnostic snapshot exposes closed, detached and admitted state");
    check(!agxw_preempt_dpc_bind_allowed(
              AGXW_PREEMPT_TRANSACTION_NEEDS_DPC, false) &&
              !agxw_preempt_dpc_bind_allowed(
                  AGXW_PREEMPT_TRANSACTION_DRAINING, true) &&
              agxw_preempt_dpc_bind_allowed(
                  AGXW_PREEMPT_TRANSACTION_NEEDS_DPC, true),
          "only the explicit post-notification request binds a DPC target");
    check(agxw_preempt_transaction_requires_service(
              AGXW_PREEMPT_TRANSACTION_REPLAYING, true, 0u) &&
              agxw_preempt_transaction_requires_service(
                  AGXW_PREEMPT_TRANSACTION_REPLAYING, false, 1u) &&
              !agxw_preempt_transaction_requires_service(
                  AGXW_PREEMPT_TRANSACTION_WAIT_DPC, true, 1u) &&
              !agxw_preempt_transaction_requires_service(
                  AGXW_PREEMPT_TRANSACTION_NEEDS_DPC, true, 1u) &&
              !agxw_preempt_transaction_requires_service(
                  AGXW_PREEMPT_TRANSACTION_DRAINING, false, 0u),
          "empty replay phase still schedules the PASSIVE reopen owner");
    check(agxw_preempt_transaction_needs_timer(
              AGXW_PREEMPT_TRANSACTION_DRAINING, true) &&
              agxw_preempt_transaction_needs_timer(
                  AGXW_PREEMPT_TRANSACTION_REPLAYING, true) &&
              !agxw_preempt_transaction_needs_timer(
                  AGXW_PREEMPT_TRANSACTION_NEEDS_DPC, true) &&
              !agxw_preempt_transaction_needs_timer(
                  AGXW_PREEMPT_TRANSACTION_WAIT_DPC, true) &&
              !agxw_preempt_transaction_needs_timer(
                  AGXW_PREEMPT_TRANSACTION_DRAINING, false),
          "exact DPC wake suppresses preempt timer polling");
    check(!agxw_preempt_transaction_requires_passive_service(
              AGXW_PREEMPT_TRANSACTION_WAIT_DPC, target - 1u, target,
              true, 0u),
          "preempt waits for its exact DPC before scheduling retirement");
    check(agxw_preempt_transaction_requires_passive_service(
              AGXW_PREEMPT_TRANSACTION_WAIT_DPC, target, target,
              true, 0u),
          "an acknowledged idle-tail preempt schedules its PASSIVE "
          "retire owner");
    check(agxw_preempt_transaction_requires_passive_service(
              AGXW_PREEMPT_TRANSACTION_WAIT_DPC, 0u, UINT32_MAX,
              true, 0u),
          "wrapped DPC acknowledgement schedules PASSIVE retirement");
    check(agxw_preempt_transaction_requires_passive_service(
              AGXW_PREEMPT_TRANSACTION_REPLAYING, 0u, 0u,
              true, 0u) &&
              agxw_preempt_transaction_requires_passive_service(
                  AGXW_PREEMPT_TRANSACTION_REPLAYING, 0u, 0u,
                  false, 1u) &&
              !agxw_preempt_transaction_requires_passive_service(
                  AGXW_PREEMPT_TRANSACTION_DRAINING, 0u, 0u,
                  false, 0u),
          "PASSIVE scheduling preserves replay and idle transaction policy");
    check(agxw_submit_resubmission_requires_execution(
              false, false, true) &&
              !agxw_submit_resubmission_requires_execution(
                  true, false, true) &&
              !agxw_submit_resubmission_requires_execution(
                  false, true, true),
          "only nonpaging GPU resubmissions execute their DMA again");
}

static void test_dpc_mailbox_and_completion_demand(void)
{
    check(!agxw_scheduler_dpc_notify_required(19u, 19u) &&
              agxw_scheduler_dpc_notify_required(20u, 19u) &&
              agxw_scheduler_dpc_notify_required(0u, UINT32_MAX),
          "service-only DPCs do not manufacture a scheduler notification");
    check(!agxw_scheduler_dpc_mailbox_has_demand(7u, 7u) &&
              agxw_scheduler_dpc_mailbox_has_demand(7u, 8u) &&
              agxw_scheduler_dpc_mailbox_has_demand(255u, 0u),
          "shared DPC queues mailbox work only for a published raw entry");
    check(!agxw_completion_drain_has_demand(3u, 3u, 0u) &&
              agxw_completion_drain_has_demand(3u, 4u, 0u) &&
              agxw_completion_drain_has_demand(3u, 3u, 1u),
          "completion drain runs only for an application entry or accepted work");

    /* Producer order is payload -> tail -> generation.  If the pass captured
     * the old generation and missed the later tail, the later generation is
     * necessarily residual.  If it captured the new generation, the tail was
     * already visible and the current pass services it. */
    check(agxw_scheduler_dpc_mailbox_has_demand(9u, 10u) &&
              !agxw_scheduler_dpc_generation_reached(40u, 41u) &&
              agxw_scheduler_dpc_generation_reached(41u, 41u),
          "mailbox publication is current demand or a later DPC generation");
}

static void test_mailbox_runtime_ownership_precedes_public_start(void)
{
    check(agxw_mailbox_runtime_service_ready(
              true, true, true, true, false, true, true, true),
          "completed AGX boot transfers mailbox ownership before public start");
    check(!agxw_mailbox_runtime_service_ready(
               true, true, true, true, true, true, true, true) &&
              !agxw_mailbox_runtime_service_ready(
                  true, true, true, true, false, true, false, true) &&
              !agxw_mailbox_runtime_service_ready(
                  true, true, true, true, false, true, true, false) &&
              !agxw_mailbox_runtime_service_ready(
                  false, true, true, true, false, true, true, true),
          "mailbox runtime refuses every incomplete AGX handoff");
}

static void test_rx_ring_discards_only_sampled_prefix(void)
{
    _Alignas(uint32_t) uint8_t state[NTASI_AGX_CHANSTATE_SIZE] = {0};
    struct agxw_rx_ring_discard discard;
    volatile uint32_t *rptr = (volatile uint32_t *)(
        state + NTASI_AGX_CHANSTATE_RPTR);
    volatile uint32_t *wptr = (volatile uint32_t *)(
        state + NTASI_AGX_CHANSTATE_WPTR);

    *rptr = 17u;
    *wptr = 23u;
    check(agxw_rx_ring_plan_sampled_prefix(
              state, sizeof(state), 256u, &discard) == AGXW_RX_RING_OK &&
              discard.before_rptr == 17u &&
              discard.observed_wptr == 23u && discard.advanced == 6u &&
              *rptr == 17u &&
              agxw_rx_ring_commit_sampled_prefix(
                  state, sizeof(state), 256u, &discard) ==
                  AGXW_RX_RING_OK && *rptr == 23u,
          "RX plan leaves state unchanged before one exact commit");

    *rptr = 254u;
    *wptr = 3u;
    check(agxw_rx_ring_plan_sampled_prefix(
              state, sizeof(state), 256u, &discard) == AGXW_RX_RING_OK &&
              discard.advanced == 5u && *rptr == 254u &&
              agxw_rx_ring_commit_sampled_prefix(
                  state, sizeof(state), 256u, &discard) ==
                  AGXW_RX_RING_OK && *rptr == 3u,
          "RX discard computes wrapped prefix length");

    check(agxw_rx_ring_plan_sampled_prefix(
              state, sizeof(state), 256u, &discard) ==
              AGXW_RX_RING_EMPTY &&
              discard.advanced == 0u && *rptr == 3u &&
              agxw_rx_ring_commit_sampled_prefix(
                  state, sizeof(state), 256u, &discard) ==
                  AGXW_RX_RING_EMPTY,
          "RX discard leaves an empty ring unchanged");

    *rptr = 256u;
    *wptr = 1u;
    check(agxw_rx_ring_plan_sampled_prefix(
              state, sizeof(state), 256u, &discard) ==
              AGXW_RX_RING_ERR_POINTER &&
              *rptr == 256u && discard.before_rptr == 256u &&
              discard.observed_wptr == 1u,
          "RX discard rejects an invalid cursor without publishing rptr");

    *rptr = 4u;
    *wptr = 7u;
    check(agxw_rx_ring_plan_sampled_prefix(
              state, NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t) - 1u,
              256u, &discard) == AGXW_RX_RING_ERR_GEOMETRY &&
              *rptr == 4u,
          "RX discard rejects truncated state without mutation");

    *rptr = 9u;
    *wptr = 12u;
    check(agxw_rx_ring_plan_sampled_prefix(
              state, sizeof(state), 256u, &discard) == AGXW_RX_RING_OK,
          "RX commit-race fixture plans");
    *rptr = 10u;
    check(agxw_rx_ring_commit_sampled_prefix(
              state, sizeof(state), 256u, &discard) ==
              AGXW_RX_RING_ERR_POINTER && *rptr == 10u,
          "RX commit rejects a changed AP cursor");
}

int main(void)
{
    test_success_retry_and_exact_retirement();
    test_unpublished_event_is_retained();
    test_host_failure_uses_same_fence_route();
    test_failstop_backing_failure_retains_accepted_owner();
    test_reversible_owner_and_poison_boundary();
    test_compute_timeout_reset_owner();
    test_timeout_recovery_precedes_late_flag_grace();
    test_timeout_grace_ineligible_and_expiry_stay_fatal();
    test_timeout_multi_pipe_flag_reordering();
    test_timeout_progress_grace_uses_monotonic_time();
    test_reset_retains_only_paging_scheduler_terminals();
    test_preempt_tail_publishes_before_one_dpc();
    test_scheduler_worker_drains_legacy_then_preempt_before_one_dpc();
    test_scheduler_timer_retries_dpc_and_queues_worker();
    test_preempt_admission_epochs_define_exact_boundaries();
    test_preempt_terminal_waits_for_exact_dpc_generation();
    test_dpc_mailbox_and_completion_demand();
    test_mailbox_runtime_ownership_precedes_public_start();
    test_rx_ring_discards_only_sampled_prefix();
    printf("AgxwCompletionTests: PASS (%u checks)\n", checks);
    return 0;
}
