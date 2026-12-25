/* SPDX-License-Identifier: MIT */

#include "agxw_completion.h"

#include <stddef.h>
#include <string.h>

int agxw_rx_ring_plan_sampled_prefix(
    const volatile uint8_t *state, uint32_t state_size,
    uint32_t message_count, struct agxw_rx_ring_discard *discard)
{
    const volatile uint32_t *rptr_address;
    const volatile uint32_t *wptr_address;
    uint32_t rptr;
    uint32_t wptr;

    if (discard != NULL)
        memset(discard, 0, sizeof(*discard));
    if (state == NULL || discard == NULL)
        return AGXW_RX_RING_ERR_ARGUMENT;
    if (state_size < NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t) ||
        message_count < 2u ||
        ((uintptr_t)state & (sizeof(uint32_t) - 1u)) != 0u)
        return AGXW_RX_RING_ERR_GEOMETRY;

    rptr_address =
        (const volatile uint32_t *)(state + NTASI_AGX_CHANSTATE_RPTR);
    wptr_address =
        (const volatile uint32_t *)(state + NTASI_AGX_CHANSTATE_WPTR);
    rptr = *rptr_address;
    wptr = *wptr_address;
    discard->before_rptr = rptr;
    discard->observed_wptr = wptr;
    if (rptr >= message_count || wptr >= message_count)
        return AGXW_RX_RING_ERR_POINTER;
    if (rptr == wptr)
        return AGXW_RX_RING_EMPTY;

    discard->advanced = wptr >= rptr ? wptr - rptr :
        message_count - rptr + wptr;
    return AGXW_RX_RING_OK;
}

int agxw_rx_ring_commit_sampled_prefix(
    volatile uint8_t *state, uint32_t state_size, uint32_t message_count,
    const struct agxw_rx_ring_discard *discard)
{
    volatile uint32_t *rptr_address;
    uint32_t expected_advanced;

    if (state == NULL || discard == NULL)
        return AGXW_RX_RING_ERR_ARGUMENT;
    if (state_size < NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t) ||
        message_count < 2u ||
        ((uintptr_t)state & (sizeof(uint32_t) - 1u)) != 0u ||
        discard->before_rptr >= message_count ||
        discard->observed_wptr >= message_count)
        return AGXW_RX_RING_ERR_GEOMETRY;
    expected_advanced = discard->observed_wptr >= discard->before_rptr ?
        discard->observed_wptr - discard->before_rptr :
        message_count - discard->before_rptr + discard->observed_wptr;
    if (discard->advanced != expected_advanced)
        return AGXW_RX_RING_ERR_ARGUMENT;

    rptr_address = (volatile uint32_t *)(state + NTASI_AGX_CHANSTATE_RPTR);
    if (*rptr_address != discard->before_rptr)
        return AGXW_RX_RING_ERR_POINTER;
    if (discard->advanced == 0u)
        return AGXW_RX_RING_EMPTY;
    *rptr_address = discard->observed_wptr;
    return AGXW_RX_RING_OK;
}

static bool reservation_valid(
    const struct ntasi_agx_queue_reservation *reservation)
{
    return reservation != NULL && reservation->token != 0u &&
           reservation->queue_id != 0u &&
           reservation->queue_id <= NTASI_AGX_QUEUE_MAX_LOGICAL &&
           reservation->queue_generation != 0u;
}

static bool fence_matches(
    const struct agxw_completion_fence_owner *fence,
    uint64_t token, uint32_t queue_id, uint32_t queue_generation)
{
    return fence != NULL && fence->token == token &&
           fence->queue_id == queue_id &&
           fence->queue_generation == queue_generation;
}

static bool notification_matches(
    const struct agxw_completion_fence_owner *fence,
    const struct agxw_completion_notification *notification)
{
    return notification != NULL &&
           fence_matches(fence, notification->token,
                         notification->queue_id,
                         notification->queue_generation) &&
           fence->submission_fence_id ==
               notification->submission_fence_id;
}

void agxw_completion_store_init(struct agxw_completion_store *store)
{
    if (store == NULL)
        return;
    memset(store, 0, sizeof(*store));
    ntasi_agx_submission_owner_store_init(&store->owners);
}

int agxw_completion_owner_register(
    struct agxw_completion_store *store,
    const struct ntasi_agx_queue_reservation *reservation,
    uint32_t submission_fence_id, uint32_t *out_owner_slot)
{
    uint32_t slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    int rc;

    if (store == NULL || !reservation_valid(reservation) ||
        out_owner_slot == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    *out_owner_slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    rc = ntasi_agx_submission_owner_register(
        &store->owners, reservation->token, reservation->queue_id,
        reservation->queue_generation, &slot);
    if (rc != NTASI_AGX_SUBMISSION_OWNER_OK)
        return AGXW_COMPLETION_ERR_OWNER;
    if (slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        store->fences[slot].token != 0u) {
        (void)ntasi_agx_submission_owner_abort(
            &store->owners, slot, reservation->token);
        return AGXW_COMPLETION_ERR_STATE;
    }
    store->fences[slot].token = reservation->token;
    store->fences[slot].queue_id = reservation->queue_id;
    store->fences[slot].queue_generation = reservation->queue_generation;
    store->fences[slot].submission_fence_id = submission_fence_id;
    *out_owner_slot = slot;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_owner_arm(
    struct agxw_completion_store *store, uint32_t owner_slot,
    const struct ntasi_agx_queue_reservation *reservation)
{
    if (store == NULL || owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        !reservation_valid(reservation))
        return AGXW_COMPLETION_ERR_ARGUMENT;
    if (!fence_matches(&store->fences[owner_slot], reservation->token,
                       reservation->queue_id,
                       reservation->queue_generation) ||
        store->fences[owner_slot].published ||
        store->fences[owner_slot].notification_in_progress)
        return AGXW_COMPLETION_ERR_STATE;
    if (ntasi_agx_submission_owner_validate_prepared(
            &store->owners, owner_slot, reservation->token,
            reservation->queue_id, reservation->queue_generation) !=
        NTASI_AGX_SUBMISSION_OWNER_OK)
        return AGXW_COMPLETION_ERR_OWNER;
    if (ntasi_agx_submission_owner_arm(
            &store->owners, owner_slot, reservation->token) !=
        NTASI_AGX_SUBMISSION_OWNER_OK)
        return AGXW_COMPLETION_ERR_OWNER;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_owner_unarm(
    struct agxw_completion_store *store, uint32_t owner_slot,
    uint64_t token)
{
    if (store == NULL || owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        token == 0u)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    if (store->fences[owner_slot].token != token ||
        store->fences[owner_slot].published ||
        store->fences[owner_slot].notification_in_progress)
        return AGXW_COMPLETION_ERR_STATE;
    if (ntasi_agx_submission_owner_unarm(
            &store->owners, owner_slot, token) !=
        NTASI_AGX_SUBMISSION_OWNER_OK)
        return AGXW_COMPLETION_ERR_OWNER;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_owner_abort(
    struct agxw_completion_store *store, uint32_t owner_slot,
    uint64_t token)
{
    if (store == NULL || owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        token == 0u)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    if (store->fences[owner_slot].token != token ||
        store->fences[owner_slot].published ||
        store->fences[owner_slot].notification_in_progress)
        return AGXW_COMPLETION_ERR_STATE;
    if (ntasi_agx_submission_owner_abort(
            &store->owners, owner_slot, token) !=
        NTASI_AGX_SUBMISSION_OWNER_OK)
        return AGXW_COMPLETION_ERR_OWNER;
    memset(&store->fences[owner_slot], 0,
           sizeof(store->fences[owner_slot]));
    return AGXW_COMPLETION_OK;
}

int agxw_completion_owner_publish(
    struct agxw_completion_store *store, uint32_t owner_slot,
    uint64_t token)
{
    const struct ntasi_agx_submission_owner_record *owner;

    if (store == NULL || owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        token == 0u)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    owner = &store->owners.records[owner_slot];
    if (store->fences[owner_slot].token != token ||
        owner->token != token ||
        owner->state != NTASI_AGX_SUBMISSION_OWNER_ARMED ||
        store->fences[owner_slot].published ||
        store->fences[owner_slot].notification_in_progress)
        return AGXW_COMPLETION_ERR_STATE;
    store->fences[owner_slot].published = true;
    return AGXW_COMPLETION_OK;
}

static int validate_completion_actions(
    const struct agxw_completion_store *store,
    const struct ntasi_agx_event_completion_transaction *completion)
{
    uint32_t i;

    for (i = 0; i < completion->action_count; i++) {
        const struct ntasi_agx_event_completion_action *action =
            &completion->actions[i];
        const struct ntasi_agx_submission_owner_record *owner;
        const struct agxw_completion_fence_owner *fence;

        if (action->owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX)
            return AGXW_COMPLETION_ERR_OWNER;
        owner = &store->owners.records[action->owner_slot];
        fence = &store->fences[action->owner_slot];
        if (!fence_matches(fence, action->token, action->queue_id,
                           action->queue_generation) ||
            owner->token != action->token ||
            owner->queue_id != action->queue_id ||
            owner->queue_generation != action->queue_generation ||
            fence->notification_in_progress)
            return AGXW_COMPLETION_ERR_OWNER;
        if (action->kind == NTASI_AGX_EVENT_COMPLETION_ACTION_ABORT) {
            if (owner->state != NTASI_AGX_SUBMISSION_OWNER_PREPARED ||
                fence->published)
                return AGXW_COMPLETION_ERR_OWNER;
        } else if (action->kind ==
                       NTASI_AGX_EVENT_COMPLETION_ACTION_SUCCESS ||
                   action->kind ==
                       NTASI_AGX_EVENT_COMPLETION_ACTION_FAILURE) {
            if (owner->state != NTASI_AGX_SUBMISSION_OWNER_ARMED ||
                !fence->published)
                return AGXW_COMPLETION_ERR_OWNER;
        } else {
            return AGXW_COMPLETION_ERR_EVENT;
        }
    }
    return AGXW_COMPLETION_OK;
}

static void agxw_completion_copy_prepared(
    struct agxw_completion_transaction *dst,
    const struct agxw_completion_transaction *src)
{
    uint32_t action_count = src->completion.action_count;

    if (action_count > NTASI_AGX_EVENT_COMPLETION_MAX_ACTIONS)
        action_count = NTASI_AGX_EVENT_COMPLETION_MAX_ACTIONS;
    dst->drain = src->drain;
    memcpy(&dst->completion, &src->completion,
           offsetof(struct ntasi_agx_event_completion_transaction, actions));
    if (action_count > 0u) {
        memcpy(dst->completion.actions, src->completion.actions,
               (size_t)action_count * sizeof(dst->completion.actions[0]));
    }
    dst->completion.ledger_digest = src->completion.ledger_digest;
    dst->completion.plan_digest = src->completion.plan_digest;
    dst->completion.state = src->completion.state;
    memcpy(dst->completion.reserved, src->completion.reserved,
           sizeof(dst->completion.reserved));
    dst->state = src->state;
}

static void agxw_completion_clear_transaction(
    struct agxw_completion_transaction *tx)
{
    memset(&tx->drain, 0, sizeof(tx->drain));
    memset(&tx->completion, 0,
           offsetof(struct ntasi_agx_event_completion_transaction, actions));
    tx->completion.ledger_digest = 0;
    tx->completion.plan_digest = 0;
    tx->completion.state = 0;
    memset(tx->completion.reserved, 0, sizeof(tx->completion.reserved));
    tx->state = AGXW_COMPLETION_TRANSACTION_EMPTY;
}

int agxw_completion_event_prepare(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_event_channel_live *live,
    const struct ntasi_agx_queue_store *queues,
    const struct agxw_completion_store *store,
    struct agxw_completion_transaction *transaction,
    struct agxw_completion_transaction *workspace)
{
    int rc;

    if (version == NULL || live == NULL || queues == NULL || store == NULL ||
        transaction == NULL || workspace == NULL || workspace == transaction)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    if (transaction->state != AGXW_COMPLETION_TRANSACTION_EMPTY)
        return AGXW_COMPLETION_ERR_STATE;
    /* Probe the event ring before touching the 15 KB completion workspace so
     * empty completion polls do not burn ~15 KB of memset under DeviceLock. */
    memset(&workspace->drain, 0, sizeof(workspace->drain));
    rc = ntasi_agx_event_drain_prepare(version, live, &workspace->drain);
    if (rc == NTASI_AGX_EVENT_DRAIN_ERR_EMPTY)
        return AGXW_COMPLETION_EMPTY;
    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return AGXW_COMPLETION_ERR_EVENT;
    rc = ntasi_agx_event_drain_interpret(version, live, &workspace->drain);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK) {
        (void)ntasi_agx_event_drain_abort(&workspace->drain);
        memset(&workspace->drain, 0, sizeof(workspace->drain));
        return AGXW_COMPLETION_ERR_EVENT;
    }
    rc = ntasi_agx_event_completion_prepare_diagnostic_in_place(
        &workspace->drain, queues, &store->owners,
        &workspace->completion, NULL);
    if (rc != NTASI_AGX_EVENT_COMPLETION_OK) {
        (void)ntasi_agx_event_drain_abort(&workspace->drain);
        agxw_completion_clear_transaction(workspace);
        return AGXW_COMPLETION_ERR_EVENT;
    }
    rc = validate_completion_actions(store, &workspace->completion);
    if (rc != AGXW_COMPLETION_OK) {
        (void)ntasi_agx_event_completion_abort(&workspace->completion);
        (void)ntasi_agx_event_drain_abort(&workspace->drain);
        agxw_completion_clear_transaction(workspace);
        return rc;
    }
    workspace->state = AGXW_COMPLETION_TRANSACTION_PREPARED;
    agxw_completion_copy_prepared(transaction, workspace);
    agxw_completion_clear_transaction(workspace);
    return AGXW_COMPLETION_OK;
}

int agxw_completion_event_apply(
    const struct ntasi_agx_ver *version,
    struct ntasi_agx_event_channel_live *live,
    struct ntasi_agx_queue_store *queues,
    struct agxw_completion_store *store,
    struct agxw_completion_transaction *transaction)
{
    uint32_t i;
    int rc;

    if (version == NULL || live == NULL || queues == NULL || store == NULL ||
        transaction == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    if (transaction->state != AGXW_COMPLETION_TRANSACTION_PREPARED)
        return transaction->state == AGXW_COMPLETION_TRANSACTION_POISONED ?
                   AGXW_COMPLETION_ERR_POISONED :
                   AGXW_COMPLETION_ERR_STATE;
    rc = validate_completion_actions(store, &transaction->completion);
    if (rc != AGXW_COMPLETION_OK)
        return rc;
    rc = ntasi_agx_event_completion_apply(
        &transaction->drain, queues, &store->owners,
        &transaction->completion);
    if (rc != NTASI_AGX_EVENT_COMPLETION_OK) {
        transaction->state = AGXW_COMPLETION_TRANSACTION_POISONED;
        return AGXW_COMPLETION_ERR_POISONED;
    }
    for (i = 0; i < transaction->completion.action_count; i++) {
        const struct ntasi_agx_event_completion_action *action =
            &transaction->completion.actions[i];

        if (action->kind == NTASI_AGX_EVENT_COMPLETION_ACTION_ABORT)
            memset(&store->fences[action->owner_slot], 0,
                   sizeof(store->fences[action->owner_slot]));
    }
    rc = ntasi_agx_event_drain_advance(version, live, &transaction->drain);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK) {
        transaction->state = AGXW_COMPLETION_TRANSACTION_POISONED;
        return AGXW_COMPLETION_ERR_POISONED;
    }
    rc = ntasi_agx_event_drain_commit(&transaction->drain);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK) {
        transaction->state = AGXW_COMPLETION_TRANSACTION_POISONED;
        return AGXW_COMPLETION_ERR_POISONED;
    }
    agxw_completion_clear_transaction(transaction);
    return AGXW_COMPLETION_OK;
}

int agxw_completion_event_abort(
    struct agxw_completion_transaction *transaction)
{
    int completion_rc;
    int drain_rc;

    if (transaction == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    if (transaction->state != AGXW_COMPLETION_TRANSACTION_PREPARED)
        return transaction->state == AGXW_COMPLETION_TRANSACTION_POISONED ?
                   AGXW_COMPLETION_ERR_POISONED :
                   AGXW_COMPLETION_ERR_STATE;
    completion_rc = ntasi_agx_event_completion_abort(
        &transaction->completion);
    drain_rc = ntasi_agx_event_drain_abort(&transaction->drain);
    if (completion_rc != NTASI_AGX_EVENT_COMPLETION_OK ||
        drain_rc != NTASI_AGX_EVENT_DRAIN_OK) {
        transaction->state = AGXW_COMPLETION_TRANSACTION_POISONED;
        return AGXW_COMPLETION_ERR_POISONED;
    }
    agxw_completion_clear_transaction(transaction);
    return AGXW_COMPLETION_OK;
}

static int timeout_live_target(
    const struct ntasi_agx_queue_store *queues,
    const struct agxw_completion_transaction *transaction,
    struct agxw_completion_timeout_identity *identity)
{
    const struct ntasi_agx_queue_slot_state *slot;
    const struct ntasi_agx_queue_state *queue;
    const struct ntasi_agx_queue_pipe_state *pipe;
    uint32_t i;
    bool record_found = false;

    if (queues == NULL || transaction == NULL || identity == NULL ||
        transaction->state != AGXW_COMPLETION_TRANSACTION_PREPARED ||
        transaction->drain.result.kind != NTASI_AGX_EVENT_TIMEOUT ||
        transaction->completion.event_kind != NTASI_AGX_EVENT_TIMEOUT)
        return AGXW_COMPLETION_ERR_STATE;
    if (transaction->drain.result.timeout_slot < 0 ||
        transaction->drain.result.timeout_slot >=
            (int32_t)NTASI_AGX_QUEUE_EVENT_SLOTS)
        return AGXW_COMPLETION_EMPTY;
    identity->event_slot =
        (uint8_t)transaction->drain.result.timeout_slot;
    slot = &queues->slots[identity->event_slot];
    if (!slot->in_use || slot->queue_id == 0u ||
        slot->queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL ||
        slot->queue_generation == 0u ||
        slot->pipe >= NTASI_AGX_QUEUE_PIPE_COUNT)
        return AGXW_COMPLETION_EMPTY;
    queue = &queues->queues[slot->queue_id - 1u];
    if (!queue->in_use || queue->faulted ||
        queue->generation != slot->queue_generation)
        return AGXW_COMPLETION_EMPTY;
    pipe = &queue->pipes[slot->pipe];
    if (pipe->event_slot != identity->event_slot ||
        pipe->submitted_stamp == 0u ||
        (uint8_t)(pipe->submitted_stamp >> 24) != identity->event_slot)
        return AGXW_COMPLETION_EMPTY;

    /* Bind the recovery proof to an actual hardware-live record at the
     * current queue/pipe frontier, not merely the queue's scalar stamp. */
    for (i = 0u; i < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; i++) {
        const struct ntasi_agx_queue_record *record = &queues->records[i];

        if ((record->state == NTASI_AGX_QUEUE_RECORD_ARMED ||
             record->state == NTASI_AGX_QUEUE_RECORD_PUBLISHED) &&
            record->queue_id == slot->queue_id &&
            record->queue_generation == slot->queue_generation &&
            (record->pipe_mask & (uint8_t)(1u << slot->pipe)) != 0u &&
            record->target_stamp[slot->pipe] == pipe->submitted_stamp) {
            if (record_found)
                return AGXW_COMPLETION_ERR_QUEUE;
            record_found = true;
            identity->token = record->token;
            identity->pipe_mask = record->pipe_mask;
            for (uint32_t record_pipe = 0u;
                 record_pipe < NTASI_AGX_QUEUE_PIPE_COUNT;
                 record_pipe++) {
                const struct ntasi_agx_queue_pipe_state *record_pipe_state;

                if ((record->pipe_mask &
                     (uint8_t)(UINT8_C(1) << record_pipe)) == 0u)
                    continue;
                record_pipe_state = &queue->pipes[record_pipe];
                if (record_pipe_state->event_slot >=
                        NTASI_AGX_QUEUE_EVENT_SLOTS ||
                    record->target_stamp[record_pipe] == 0u ||
                    record_pipe_state->submitted_stamp !=
                        record->target_stamp[record_pipe] ||
                    (uint8_t)(record->target_stamp[record_pipe] >> 24) !=
                        record_pipe_state->event_slot)
                    return AGXW_COMPLETION_EMPTY;
                identity->pipe_event_slot[record_pipe] =
                    record_pipe_state->event_slot;
                identity->pipe_target_stamp[record_pipe] =
                    record->target_stamp[record_pipe];
            }
        }
    }
    if (!record_found)
        return AGXW_COMPLETION_EMPTY;
    identity->queue_id = slot->queue_id;
    identity->queue_generation = slot->queue_generation;
    identity->pipe = slot->pipe;
    identity->target_stamp = pipe->submitted_stamp;
    return AGXW_COMPLETION_OK;
}

void agxw_completion_timeout_grace_init(
    struct agxw_completion_timeout_grace *grace,
    const struct agxw_completion_timeout_identity *identity)
{
    if (grace == NULL)
        return;
    memset(grace, 0, sizeof(*grace));
    if (identity == NULL)
        return;
    memcpy(grace->observed_stamp, identity->pipe_observed_stamp,
           sizeof(grace->observed_stamp));
    grace->reached_pipe_mask = identity->reached_pipe_mask;
}

void agxw_completion_timeout_grace_recovered(
    struct agxw_completion_timeout_grace *grace, uint64_t now_100ns)
{
    if (grace == NULL)
        return;
    grace->recovery_start_100ns = now_100ns;
    grace->last_progress_100ns = now_100ns;
    grace->poll_count = 0u;
    grace->idle_poll_count = 0u;
}

enum agxw_completion_timeout_grace_result
agxw_completion_timeout_grace_update(
    struct agxw_completion_timeout_grace *grace,
    const struct agxw_completion_timeout_identity *identity,
    uint64_t now_100ns, uint64_t inactivity_100ns,
    uint64_t absolute_100ns,
    bool *made_progress)
{
    bool progress = false;

    if (made_progress != NULL)
        *made_progress = false;
    if (grace == NULL || identity == NULL || made_progress == NULL ||
        identity->pipe_mask == 0u || inactivity_100ns == 0u ||
        absolute_100ns == 0u ||
        grace->recovery_start_100ns == 0u ||
        grace->last_progress_100ns < grace->recovery_start_100ns ||
        now_100ns < grace->last_progress_100ns)
        return AGXW_COMPLETION_TIMEOUT_GRACE_MISMATCH;
    if ((identity->reached_pipe_mask &
         (uint8_t)~grace->reached_pipe_mask) != 0u)
        progress = true;
    for (uint32_t pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        uint32_t before;
        uint32_t after;
        int32_t delta;

        if ((identity->pipe_mask &
             (uint8_t)(UINT8_C(1) << pipe)) == 0u)
            continue;
        before = grace->observed_stamp[pipe];
        after = identity->pipe_observed_stamp[pipe];
        if (before == after)
            continue;
        delta = ntasi_agx_stamp_delta(after, before);
        if (delta < 0)
            return AGXW_COMPLETION_TIMEOUT_GRACE_MISMATCH;
        if (delta == 0)
            continue;
        grace->observed_stamp[pipe] = after;
        progress = true;
    }
    grace->reached_pipe_mask |= identity->reached_pipe_mask;
    if (progress) {
        grace->last_progress_100ns = now_100ns;
        grace->idle_poll_count = 0u;
    }
    if (now_100ns - grace->recovery_start_100ns >= absolute_100ns ||
        now_100ns - grace->last_progress_100ns >= inactivity_100ns)
        return AGXW_COMPLETION_TIMEOUT_GRACE_EXPIRED;
    if (grace->poll_count != UINT32_MAX)
        grace->poll_count++;
    if (grace->idle_poll_count != UINT32_MAX)
        grace->idle_poll_count++;
    *made_progress = progress;
    return AGXW_COMPLETION_TIMEOUT_GRACE_WAIT;
}

int agxw_completion_event_timeout_probe(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_event_channel_live *live,
    const struct ntasi_agx_queue_store *queues,
    const struct agxw_completion_transaction *transaction,
    enum agxw_completion_timeout_decision *decision,
    struct agxw_completion_timeout_identity *identity)
{
    enum ntasi_agx_event_timeout_probe_result probe;
    struct ntasi_agx_event_timeout_sequence sequence;
    struct agxw_completion_timeout_identity next;
    uint8_t reached_pipe_mask;
    uint32_t observed;
    int rc;

    if (version == NULL || live == NULL || decision == NULL ||
        identity == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    memset(&next, 0, sizeof(next));
    if (transaction != NULL &&
        transaction->state == AGXW_COMPLETION_TRANSACTION_PREPARED &&
        transaction->drain.result.kind == NTASI_AGX_EVENT_TIMEOUT &&
        transaction->completion.event_kind == NTASI_AGX_EVENT_TIMEOUT &&
        transaction->drain.result.timeout_slot < 0) {
        *decision = AGXW_COMPLETION_TIMEOUT_UNSCOPED;
        *identity = next;
        return AGXW_COMPLETION_OK;
    }
    rc = timeout_live_target(queues, transaction, &next);
    if (rc == AGXW_COMPLETION_EMPTY) {
        *decision = AGXW_COMPLETION_TIMEOUT_MISMATCH;
        *identity = next;
        return AGXW_COMPLETION_OK;
    }
    if (rc != AGXW_COMPLETION_OK)
        return rc;
    memset(&sequence, 0, sizeof(sequence));
    memcpy(sequence.target_stamp, next.pipe_target_stamp,
           sizeof(sequence.target_stamp));
    memcpy(sequence.event_slot, next.pipe_event_slot,
           sizeof(sequence.event_slot));
    sequence.pipe_mask = next.pipe_mask;
    sequence.timeout_pipe = next.pipe;
    reached_pipe_mask = 0u;
    rc = ntasi_agx_event_drain_probe_timeout_sequence(
        version, live, &transaction->drain, &sequence, &probe, &observed,
        &reached_pipe_mask, next.pipe_observed_stamp);
    if (rc != NTASI_AGX_EVENT_DRAIN_OK)
        return AGXW_COMPLETION_ERR_EVENT;
    switch (probe) {
    case NTASI_AGX_EVENT_TIMEOUT_WAIT:
        *decision = AGXW_COMPLETION_TIMEOUT_WAIT;
        break;
    case NTASI_AGX_EVENT_TIMEOUT_SUPERSEDED:
        *decision = AGXW_COMPLETION_TIMEOUT_SUPERSEDED;
        break;
    case NTASI_AGX_EVENT_TIMEOUT_MISMATCH:
        *decision = AGXW_COMPLETION_TIMEOUT_MISMATCH;
        break;
    default:
        return AGXW_COMPLETION_ERR_EVENT;
    }
    next.observed_stamp = observed;
    next.reached_pipe_mask = reached_pipe_mask;
    *identity = next;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_event_timeout_discard(
    const struct ntasi_agx_ver *version,
    struct ntasi_agx_event_channel_live *live,
    const struct ntasi_agx_queue_store *queues,
    struct agxw_completion_transaction *transaction)
{
    enum agxw_completion_timeout_decision decision;
    struct agxw_completion_timeout_identity identity;
    int rc;

    memset(&identity, 0, sizeof(identity));
    rc = agxw_completion_event_timeout_probe(
        version, live, queues, transaction, &decision, &identity);
    if (rc != AGXW_COMPLETION_OK)
        return rc;
    if (decision != AGXW_COMPLETION_TIMEOUT_SUPERSEDED ||
        !ntasi_agx_stamp_reached(identity.observed_stamp,
                                 identity.target_stamp))
        return AGXW_COMPLETION_ERR_STATE;

    /* This plan contains only fatal queue/owner outcomes.  Abort it before
     * publishing rptr so no TIMEOUT terminal can escape after the exact
     * same-record Flag-sequence proof. Drain advance remains reversible until
     * its local commit. */
    if (ntasi_agx_event_completion_abort(&transaction->completion) !=
        NTASI_AGX_EVENT_COMPLETION_OK)
        return AGXW_COMPLETION_ERR_EVENT;
    if (ntasi_agx_event_drain_advance(
            version, live, &transaction->drain) !=
        NTASI_AGX_EVENT_DRAIN_OK) {
        (void)ntasi_agx_event_drain_abort(&transaction->drain);
        /* The owner/queue plan was aborted before any apply.  Keep that
         * mutation-free guarantee, but make a failed strict discard terminal:
         * replaying this partly dismantled transaction is forbidden. */
        transaction->state = AGXW_COMPLETION_TRANSACTION_POISONED;
        return AGXW_COMPLETION_ERR_POISONED;
    }
    if (ntasi_agx_event_drain_commit(&transaction->drain) !=
        NTASI_AGX_EVENT_DRAIN_OK) {
        transaction->state = AGXW_COMPLETION_TRANSACTION_POISONED;
        return AGXW_COMPLETION_ERR_POISONED;
    }
    memset(transaction, 0, sizeof(*transaction));
    return AGXW_COMPLETION_OK;
}

int agxw_completion_notification_begin(
    struct ntasi_agx_queue_store *queues,
    struct agxw_completion_store *store,
    struct agxw_completion_notification *notification)
{
    struct ntasi_agx_queue_outcome outcome;
    struct agxw_completion_notification next;
    struct agxw_completion_fence_owner *fence;
    const struct ntasi_agx_submission_owner_record *owner;
    uint32_t slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    int rc;

    if (queues == NULL || store == NULL || notification == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    memset(&outcome, 0, sizeof(outcome));
    rc = ntasi_agx_queue_peek_outcome(queues, &outcome);
    if (rc == NTASI_AGX_QUEUE_ERR_NOT_FOUND)
        return AGXW_COMPLETION_EMPTY;
    if (rc != NTASI_AGX_QUEUE_OK)
        return AGXW_COMPLETION_ERR_QUEUE;
    rc = ntasi_agx_submission_owner_mark_outcome(
        &store->owners, outcome.token, outcome.queue_id,
        outcome.queue_generation, outcome.succeeded, outcome.fault, &slot);
    if (rc != NTASI_AGX_SUBMISSION_OWNER_OK ||
        slot >= NTASI_AGX_SUBMISSION_OWNER_MAX)
        return AGXW_COMPLETION_ERR_OWNER;
    fence = &store->fences[slot];
    owner = &store->owners.records[slot];
    if (!fence_matches(fence, outcome.token, outcome.queue_id,
                       outcome.queue_generation) ||
        !fence->published ||
        (fence->notification_in_progress &&
         !fence->scheduler_notified) ||
        owner->state != NTASI_AGX_SUBMISSION_OWNER_TERMINAL ||
        owner->succeeded != outcome.succeeded ||
        owner->fault != outcome.fault)
        return AGXW_COMPLETION_ERR_OWNER;
    memset(&next, 0, sizeof(next));
    next.token = outcome.token;
    next.queue_id = outcome.queue_id;
    next.queue_generation = outcome.queue_generation;
    next.submission_fence_id = fence->submission_fence_id;
    next.owner_slot = slot;
    next.succeeded = outcome.succeeded;
    next.scheduler_notified = fence->scheduler_notified;
    next.fault = outcome.fault;
    if (!fence->notification_in_progress)
        fence->notification_in_progress = true;
    *notification = next;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_notification_cancel(
    struct agxw_completion_store *store,
    const struct agxw_completion_notification *notification)
{
    struct agxw_completion_fence_owner *fence;

    if (store == NULL || notification == NULL ||
        notification->owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        notification->token == 0u)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    fence = &store->fences[notification->owner_slot];
    if (!notification_matches(fence, notification) ||
        !fence->published || !fence->notification_in_progress ||
        fence->scheduler_notified)
        return AGXW_COMPLETION_ERR_STATE;
    fence->notification_in_progress = false;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_notification_mark_scheduler_notified(
    struct agxw_completion_store *store,
    const struct agxw_completion_notification *notification)
{
    struct agxw_completion_fence_owner *fence;

    if (store == NULL || notification == NULL ||
        notification->owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        notification->token == 0u)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    fence = &store->fences[notification->owner_slot];
    if (!notification_matches(fence, notification) ||
        !fence->published || !fence->notification_in_progress)
        return AGXW_COMPLETION_ERR_STATE;
    fence->scheduler_notified = true;
    return AGXW_COMPLETION_OK;
}

int agxw_completion_notification_commit(
    struct ntasi_agx_queue_store *queues,
    struct agxw_completion_store *store,
    const struct agxw_completion_notification *notification)
{
    struct ntasi_agx_queue_outcome outcome;
    struct ntasi_agx_queue_outcome taken;
    struct agxw_completion_fence_owner *fence;
    const struct ntasi_agx_submission_owner_record *owner;
    int rc;

    if (queues == NULL || store == NULL || notification == NULL ||
        notification->owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        notification->token == 0u)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    fence = &store->fences[notification->owner_slot];
    owner = &store->owners.records[notification->owner_slot];
    if (!notification_matches(fence, notification) ||
        !fence->published || !fence->notification_in_progress ||
        owner->state != NTASI_AGX_SUBMISSION_OWNER_TERMINAL ||
        owner->succeeded != notification->succeeded ||
        owner->fault != notification->fault)
        return AGXW_COMPLETION_ERR_STATE;
    memset(&outcome, 0, sizeof(outcome));
    rc = ntasi_agx_queue_peek_outcome(queues, &outcome);
    if (rc != NTASI_AGX_QUEUE_OK || outcome.token != notification->token ||
        outcome.queue_id != notification->queue_id ||
        outcome.queue_generation != notification->queue_generation ||
        outcome.succeeded != notification->succeeded ||
        outcome.fault != notification->fault)
        return AGXW_COMPLETION_ERR_QUEUE;
    memset(&taken, 0, sizeof(taken));
    rc = ntasi_agx_queue_take_outcome(queues, &taken);
    if (rc != NTASI_AGX_QUEUE_OK || taken.token != notification->token)
        return AGXW_COMPLETION_ERR_QUEUE;
    rc = ntasi_agx_submission_owner_release_terminal(
        &store->owners, notification->owner_slot, notification->token);
    if (rc != NTASI_AGX_SUBMISSION_OWNER_OK)
        return AGXW_COMPLETION_ERR_POISONED;
    memset(fence, 0, sizeof(*fence));
    return AGXW_COMPLETION_OK;
}

bool agxw_completion_reset_owns_halt(
    bool g13, enum agxw_completion_timeout_decision decision,
    const struct agxw_completion_timeout_identity *identity)
{
    return g13 && decision == AGXW_COMPLETION_TIMEOUT_WAIT &&
           identity != NULL && identity->token != 0u &&
           identity->pipe_mask == NTASI_AGX_QUEUE_PIPE_COMPUTE_BIT &&
           (identity->reached_pipe_mask & identity->pipe_mask) == 0u;
}
