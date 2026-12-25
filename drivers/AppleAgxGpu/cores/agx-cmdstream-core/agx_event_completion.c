/* SPDX-License-Identifier: MIT */

#include "agx_event_completion.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define NTASI_AGX_EVENT_DRAIN_INTERPRETED 2u
#define NTASI_AGX_EVENT_DRAIN_ADVANCED 3u
#define NTASI_AGX_EVENT_COMPLETION_PREPARED 1u
#define NTASI_AGX_EVENT_COMPLETION_APPLIED 2u
#define NTASI_AGX_EVENT_COMPLETION_POISONED 3u

#define FNV_OFFSET UINT64_C(14695981039346656037)
#define FNV_PRIME UINT64_C(1099511628211)

static void hash_byte(uint64_t *hash, uint8_t value)
{
    *hash ^= value;
    *hash *= FNV_PRIME;
}

static void hash_u32(uint64_t *hash, uint32_t value)
{
    *hash ^= (uint64_t)value;
    *hash *= FNV_PRIME;
}

static void hash_u64(uint64_t *hash, uint64_t value)
{
    *hash ^= value;
    *hash *= FNV_PRIME;
}

static uint64_t load_u64le(const uint8_t *p)
{
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

static void hash_bytes(uint64_t *hash, const uint8_t *data, size_t size)
{
    size_t offset = 0;

    while (offset + 8u <= size) {
        hash_u64(hash, load_u64le(data + offset));
        offset += 8u;
    }
    while (offset < size) {
        hash_byte(hash, data[offset]);
        offset++;
    }
}

static uint64_t event_digest(
    const struct ntasi_agx_event_drain_transaction *event)
{
    uint64_t hash = FNV_OFFSET;
    uint32_t fired_limit;
    uint32_t i;

    hash_u32(&hash, event->state);
    hash_u32(&hash, event->message_size);
    hash_bytes(&hash, event->message, NTASI_AGX_EVENT_MSG_SIZE);
    hash_u32(&hash, (uint32_t)event->result.kind);
    hash_u32(&hash, event->result.fired_count);
    fired_limit = event->result.fired_count < NTASI_AGX_EVENT_DRAIN_MAX_FIRED ?
        event->result.fired_count :
        NTASI_AGX_EVENT_DRAIN_MAX_FIRED;
    for (i = 0; i < fired_limit; i++) {
        hash_u64(&hash, ((uint64_t)event->result.fired_slot[i] << 32) |
                            (uint64_t)event->result.observed_stamp[i]);
    }
    hash_u64(&hash, ((uint64_t)event->result.timeout_counter << 32) |
                        (uint64_t)event->result.timeout_unk);
    hash_u64(&hash, ((uint64_t)(uint32_t)event->result.timeout_slot << 32) |
                        (uint64_t)event->result.grow_vm_id);
    hash_u64(&hash, ((uint64_t)event->result.grow_buffer_id << 32) |
                        (uint64_t)event->result.grow_counter);
    hash_u64(&hash, ((uint64_t)event->result.channel_error_type << 32) |
                        (uint64_t)event->result.channel_pipe_type);
    hash_u64(&hash, ((uint64_t)event->result.channel_event_slot << 32) |
                        (uint64_t)event->result.channel_event_value);
    hash_u32(&hash, event->result.channel_observed_stamp);
    return hash;
}

static uint64_t queue_digest(const struct ntasi_agx_queue_store *queues,
                             uint64_t hash)
{
    uint64_t active_mask = 0;
    uint32_t i;
    uint32_t j;

    hash_u64(&hash, queues->next_token);
    for (i = 0; i < NTASI_AGX_QUEUE_MAX_LOGICAL; i++) {
        const struct ntasi_agx_queue_state *queue = &queues->queues[i];

        if (queue->in_use) {
            active_mask |= UINT64_C(1) << (i & 63u);
            hash_u64(&hash, ((uint64_t)i << 32) |
                                ((uint64_t)(queue->faulted ? 1u : 0u) << 24) |
                                (uint64_t)queue->live_records);
            hash_u64(&hash, ((uint64_t)queue->generation << 32) |
                                (uint64_t)queue->prepared_record);
            for (j = 0; j < NTASI_AGX_QUEUE_PIPE_COUNT; j++) {
                const struct ntasi_agx_queue_pipe_state *pipe =
                    &queue->pipes[j];

                hash_u64(&hash, ((uint64_t)pipe->wptr << 32) |
                                    (uint64_t)pipe->pending_commands);
                hash_u64(&hash, ((uint64_t)pipe->pending_events << 32) |
                                    (uint64_t)pipe->submitted_stamp);
                hash_u64(&hash, ((uint64_t)pipe->completed_stamp << 32) |
                                    (uint64_t)pipe->ring_count);
                hash_u64(&hash, pipe->event_seq);
                hash_u32(&hash, ((uint32_t)pipe->event_slot << 8) |
                                    (pipe->is_new ? 1u : 0u));
            }
        }
        if ((i & 63u) == 63u || i + 1u == NTASI_AGX_QUEUE_MAX_LOGICAL) {
            hash_u64(&hash, active_mask);
            active_mask = 0;
        }
    }
    for (i = 0; i < NTASI_AGX_QUEUE_EVENT_SLOTS; i++) {
        const struct ntasi_agx_queue_slot_state *slot = &queues->slots[i];

        if (slot->in_use) {
            active_mask |= UINT64_C(1) << (i & 63u);
            hash_u64(&hash, ((uint64_t)i << 40) | ((uint64_t)slot->pipe << 32) |
                                (uint64_t)slot->queue_id);
            hash_u64(&hash, ((uint64_t)slot->queue_generation << 32) |
                                (uint64_t)slot->last_stamp);
        }
        if ((i & 63u) == 63u || i + 1u == NTASI_AGX_QUEUE_EVENT_SLOTS) {
            hash_u64(&hash, active_mask);
            active_mask = 0;
        }
    }
    for (i = 0; i < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; i++) {
        const struct ntasi_agx_queue_record *record = &queues->records[i];

        if (record->state != NTASI_AGX_QUEUE_RECORD_FREE) {
            active_mask |= UINT64_C(1) << (i & 63u);
            hash_u64(&hash, ((uint64_t)i << 32) | (uint64_t)record->state);
            hash_u64(&hash, record->token);
            hash_u64(&hash, ((uint64_t)record->queue_id << 32) |
                                (uint64_t)record->queue_generation);
            hash_u64(&hash, ((uint64_t)record->pipe_mask << 40) |
                                ((uint64_t)record->pipe_done_mask << 32) |
                                (uint64_t)record->fault);
            for (j = 0; j < NTASI_AGX_QUEUE_PIPE_COUNT; j++) {
                hash_u64(&hash, ((uint64_t)record->command_count[j] << 32) |
                                    (uint64_t)record->event_count[j]);
                hash_u64(&hash, ((uint64_t)record->start_wptr[j] << 32) |
                                    (uint64_t)record->end_wptr[j]);
                hash_u64(&hash, ((uint64_t)record->start_stamp[j] << 32) |
                                    (uint64_t)record->target_stamp[j]);
                hash_u64(&hash, record->start_event_seq[j]);
            }
            hash_u32(&hash, record->out_sync_count);
            for (j = 0; j < record->out_sync_count &&
                        j < NTASI_AGX_QUEUE_MAX_OUT_SYNCS; j++) {
                hash_u64(&hash, ((uint64_t)record->out_syncs[j].kind << 32) |
                                    (uint64_t)record->out_syncs[j].handle);
                hash_u64(&hash, record->out_syncs[j].point);
            }
        }
        if ((i & 63u) == 63u || i + 1u == NTASI_AGX_QUEUE_MAX_SUBMISSIONS) {
            hash_u64(&hash, active_mask);
            active_mask = 0;
        }
    }
    return hash;
}

static uint64_t owner_digest(
    const struct ntasi_agx_submission_owner_store *owners, uint64_t hash)
{
    uint64_t active_mask = 0;
    uint32_t i;

    for (i = 0; i < NTASI_AGX_SUBMISSION_OWNER_MAX; i++) {
        const struct ntasi_agx_submission_owner_record *owner =
            &owners->records[i];

        if (owner->state != NTASI_AGX_SUBMISSION_OWNER_FREE) {
            active_mask |= UINT64_C(1) << (i & 63u);
            hash_u64(&hash, owner->token);
            hash_u64(&hash, ((uint64_t)owner->queue_id << 32) |
                                (uint64_t)owner->queue_generation);
            hash_u64(&hash, ((uint64_t)i << 40) |
                                ((uint64_t)(owner->succeeded ? 1u : 0u) << 32) |
                                ((uint64_t)owner->state << 16) |
                                (uint64_t)owner->fault);
        }
        if ((i & 63u) == 63u || i + 1u == NTASI_AGX_SUBMISSION_OWNER_MAX) {
            hash_u64(&hash, active_mask);
            active_mask = 0;
        }
    }
    return hash;
}

static uint64_t ledger_digest(
    const struct ntasi_agx_event_drain_transaction *event,
    const struct ntasi_agx_queue_store *queues,
    const struct ntasi_agx_submission_owner_store *owners)
{
    uint64_t hash = event_digest(event);

    hash = queue_digest(queues, hash);
    return owner_digest(owners, hash);
}

static uint64_t plan_digest(
    const struct ntasi_agx_event_completion_transaction *transaction)
{
    uint64_t hash = FNV_OFFSET;
    uint32_t fired_limit;
    uint32_t action_limit;
    uint32_t i;

    hash_u64(&hash, ((uint64_t)(uint32_t)transaction->event_kind << 32) |
                        (uint64_t)transaction->fired_count);
    hash_u64(&hash, ((uint64_t)transaction->stale_count << 32) |
                        (uint64_t)transaction->duplicate_count);
    hash_u64(&hash, ((uint64_t)transaction->progress_count << 32) |
                        (uint64_t)transaction->invalid_count);
    hash_u32(&hash, transaction->action_count);
    fired_limit = transaction->fired_count < NTASI_AGX_EVENT_DRAIN_MAX_FIRED ?
        transaction->fired_count :
        NTASI_AGX_EVENT_DRAIN_MAX_FIRED;
    for (i = 0; i < fired_limit; i++) {
        hash_u64(&hash, ((uint64_t)transaction->fired_slot[i] << 40) |
                            ((uint64_t)transaction->slot_class[i] << 32) |
                            (uint64_t)transaction->observed_stamp[i]);
        hash_u32(&hash, transaction->slot_queue_id[i]);
    }
    hash_bytes(&hash, transaction->fault_queue, NTASI_AGX_QUEUE_MAX_LOGICAL);
    hash_u64(&hash, ((uint64_t)transaction->channel_queue_id << 32) |
                        (uint64_t)transaction->channel_queue_generation);
    hash_u64(&hash, ((uint64_t)transaction->channel_event_slot << 32) |
                        (uint64_t)transaction->channel_pipe_type);
    hash_u64(&hash, ((uint64_t)transaction->channel_event_value << 32) |
                        (uint64_t)transaction->channel_observed_stamp);
    action_limit =
        transaction->action_count < NTASI_AGX_EVENT_COMPLETION_MAX_ACTIONS ?
            transaction->action_count :
            NTASI_AGX_EVENT_COMPLETION_MAX_ACTIONS;
    for (i = 0; i < action_limit; i++) {
        const struct ntasi_agx_event_completion_action *action =
            &transaction->actions[i];

        hash_u64(&hash, action->token);
        hash_u64(&hash, ((uint64_t)action->queue_id << 32) |
                            (uint64_t)action->queue_generation);
        hash_u64(&hash, ((uint64_t)action->owner_slot << 32) |
                            ((uint64_t)(uint32_t)action->kind << 16) |
                            (uint64_t)(uint32_t)action->fault);
    }
    return hash;
}

static int validate_event(
    const struct ntasi_agx_event_drain_transaction *event,
    struct ntasi_agx_event_message *decoded)
{
    uint8_t slots[NTASI_AGX_EVENT_SLOT_COUNT];
    unsigned int count;
    uint32_t i;

    if (event == NULL || decoded == NULL)
        return NTASI_AGX_EVENT_COMPLETION_ERR_ARGUMENT;
    if (event->state != NTASI_AGX_EVENT_DRAIN_INTERPRETED &&
        event->state != NTASI_AGX_EVENT_DRAIN_ADVANCED)
        return NTASI_AGX_EVENT_COMPLETION_ERR_STATE;
    if (event->message_size != NTASI_AGX_EVENT_MSG_SIZE ||
        ntasi_agx_decode_event_message(event->message, event->message_size,
                                       decoded) != NTASI_AGX_OK ||
        decoded->kind != event->result.kind)
        return NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER;
    if (decoded->kind != NTASI_AGX_EVENT_FLAG) {
        if (decoded->kind == NTASI_AGX_EVENT_CHANNEL_ERROR) {
            if (event->result.fired_count != 1u ||
                event->result.fired_slot[0] >= NTASI_AGX_EVENT_SLOT_COUNT ||
                event->result.fired_slot[0] != decoded->channel_event_slot)
                return NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER;
        } else if (event->result.fired_count != 0) {
            return NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER;
        }
        if (decoded->kind == NTASI_AGX_EVENT_TIMEOUT &&
            (decoded->timeout_counter != event->result.timeout_counter ||
             decoded->timeout_unk != event->result.timeout_unk ||
             decoded->timeout_slot != event->result.timeout_slot))
            return NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER;
        if (decoded->kind == NTASI_AGX_EVENT_GROW_TVB &&
            (decoded->grow_vm_id != event->result.grow_vm_id ||
             decoded->grow_buffer_id != event->result.grow_buffer_id ||
             decoded->grow_counter != event->result.grow_counter))
            return NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER;
        if (decoded->kind == NTASI_AGX_EVENT_CHANNEL_ERROR &&
            (decoded->channel_error_type !=
                 event->result.channel_error_type ||
             decoded->channel_pipe_type !=
                 event->result.channel_pipe_type ||
             decoded->channel_event_slot !=
                 event->result.channel_event_slot ||
             decoded->channel_event_value !=
                 event->result.channel_event_value))
            return NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER;
        return NTASI_AGX_EVENT_COMPLETION_OK;
    }
    count = ntasi_agx_event_flag_slots(decoded->firing, slots);
    if (count != event->result.fired_count ||
        count > NTASI_AGX_EVENT_DRAIN_MAX_FIRED)
        return NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER;
    for (i = 0; i < count; i++) {
        if (event->result.fired_slot[i] != slots[i])
            return NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER;
    }
    return NTASI_AGX_EVENT_COMPLETION_OK;
}

static bool record_is_hardware_live(
    const struct ntasi_agx_queue_record *record)
{
    return record->state == NTASI_AGX_QUEUE_RECORD_ARMED ||
           record->state == NTASI_AGX_QUEUE_RECORD_PUBLISHED;
}

static int mark_live_queues(
    const struct ntasi_agx_queue_store *queues,
    struct ntasi_agx_event_completion_transaction *transaction,
    enum ntasi_agx_queue_fault default_fault, uint32_t culprit_queue,
    enum ntasi_agx_queue_fault culprit_fault)
{
    uint32_t i;

    for (i = 0; i < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; i++) {
        const struct ntasi_agx_queue_record *record = &queues->records[i];
        uint32_t queue_index;

        if (!record_is_hardware_live(record))
            continue;
        if (record->queue_id == 0 ||
            record->queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL)
            return NTASI_AGX_EVENT_COMPLETION_ERR_LEDGER;
        queue_index = record->queue_id - 1u;
        if (!queues->queues[queue_index].in_use ||
            queues->queues[queue_index].faulted ||
            queues->queues[queue_index].generation !=
                record->queue_generation)
            return NTASI_AGX_EVENT_COMPLETION_ERR_LEDGER;
        transaction->fault_queue[queue_index] =
            (uint8_t)(record->queue_id == culprit_queue ? culprit_fault :
                                                         default_fault);
    }
    return NTASI_AGX_EVENT_COMPLETION_OK;
}

static int classify_terminal_event(
    const struct ntasi_agx_event_drain_transaction *event,
    const struct ntasi_agx_queue_store *queues,
    struct ntasi_agx_event_completion_transaction *transaction)
{
    uint32_t culprit_queue = 0;

    if (event->result.kind == NTASI_AGX_EVENT_FAULT)
        /* Linux Asahi further maps an MMU Fault to Killed for work owned by
         * another VM slot.  This portable layer has no trusted MMU register
         * sample, so retain the stronger firmware-fault result for every
         * hardware-live queue and let the platform quiesce fail-closed. */
        return mark_live_queues(
            queues, transaction, NTASI_AGX_QUEUE_FAULT_FIRMWARE, 0,
            NTASI_AGX_QUEUE_FAULT_FIRMWARE);

    if (event->result.kind == NTASI_AGX_EVENT_TIMEOUT) {
        if (event->result.timeout_slot >= 0 &&
            event->result.timeout_slot <
                (int32_t)NTASI_AGX_QUEUE_EVENT_SLOTS) {
            const struct ntasi_agx_queue_slot_state *slot =
                &queues->slots[(uint32_t)event->result.timeout_slot];

            if (slot->in_use)
                culprit_queue = slot->queue_id;
        }
        return mark_live_queues(
            queues, transaction,
            event->result.timeout_slot < 0 ?
                NTASI_AGX_QUEUE_FAULT_TIMEOUT :
                NTASI_AGX_QUEUE_FAULT_RESET,
            culprit_queue, NTASI_AGX_QUEUE_FAULT_TIMEOUT);
    }

    if (event->result.kind == NTASI_AGX_EVENT_CHANNEL_ERROR) {
        const struct ntasi_agx_queue_slot_state *slot;
        const struct ntasi_agx_queue_state *queue;

        if (event->result.channel_event_slot >=
            NTASI_AGX_QUEUE_EVENT_SLOTS)
            return NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER;
        slot = &queues->slots[event->result.channel_event_slot];
        if (!slot->in_use)
            return NTASI_AGX_EVENT_COMPLETION_OK;
        if (slot->queue_id == 0 ||
            slot->queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL ||
            slot->pipe >= NTASI_AGX_QUEUE_PIPE_COUNT)
            return NTASI_AGX_EVENT_COMPLETION_ERR_LEDGER;
        queue = &queues->queues[slot->queue_id - 1u];
        if (!queue->in_use || queue->faulted ||
            queue->generation != slot->queue_generation ||
            queue->pipes[slot->pipe].event_slot !=
                event->result.channel_event_slot)
            return NTASI_AGX_EVENT_COMPLETION_ERR_LEDGER;
        if (event->result.channel_pipe_type >=
                NTASI_AGX_QUEUE_PIPE_COUNT ||
            event->result.channel_pipe_type != slot->pipe ||
            !ntasi_agx_stamp_reached(
                queue->pipes[slot->pipe].submitted_stamp,
                event->result.channel_observed_stamp) ||
            !ntasi_agx_stamp_reached(
                queue->pipes[slot->pipe].submitted_stamp,
                event->result.channel_event_value))
            return NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER;
        transaction->fired_count = 1u;
        transaction->fired_slot[0] =
            (uint8_t)event->result.channel_event_slot;
        transaction->slot_class[0] =
            NTASI_AGX_EVENT_COMPLETION_SLOT_PROGRESS;
        transaction->observed_stamp[0] =
            event->result.channel_observed_stamp;
        transaction->slot_queue_id[0] = slot->queue_id;
        transaction->progress_count = 1u;
        transaction->channel_queue_id = slot->queue_id;
        transaction->channel_queue_generation = slot->queue_generation;
        transaction->channel_event_slot = event->result.channel_event_slot;
        transaction->channel_pipe_type = event->result.channel_pipe_type;
        transaction->channel_event_value = event->result.channel_event_value;
        transaction->channel_observed_stamp =
            event->result.channel_observed_stamp;
        return NTASI_AGX_EVENT_COMPLETION_OK;
    }
    return NTASI_AGX_EVENT_COMPLETION_ERR_UNSUPPORTED;
}

static int find_owner(
    const struct ntasi_agx_submission_owner_store *owners, uint64_t token,
    uint32_t queue_id, uint32_t queue_generation,
    enum ntasi_agx_event_completion_action_kind kind,
    enum ntasi_agx_queue_fault fault, uint32_t *owner_slot,
    struct ntasi_agx_event_completion_owner_failure *failure)
{
    const struct ntasi_agx_submission_owner_record *found = NULL;
    uint32_t found_slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    uint32_t i;

    for (i = 0; i < NTASI_AGX_SUBMISSION_OWNER_MAX; i++) {
        if (owners->records[i].state != NTASI_AGX_SUBMISSION_OWNER_FREE &&
            owners->records[i].token == token) {
            if (failure->token_match_count <
                NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_MAX_MATCHES) {
                struct ntasi_agx_event_completion_owner_match *match =
                    &failure->matches[failure->token_match_count];

                match->token = owners->records[i].token;
                match->slot = i;
                match->queue_id = owners->records[i].queue_id;
                match->queue_generation =
                    owners->records[i].queue_generation;
                match->state = (uint32_t)owners->records[i].state;
                match->succeeded = owners->records[i].succeeded ? 1u : 0u;
                match->fault = (uint32_t)owners->records[i].fault;
            }
            failure->token_match_count++;
            if (found != NULL) {
                failure->reason =
                    NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_DUP_TOKEN;
                return NTASI_AGX_EVENT_COMPLETION_ERR_OWNER;
            }
            found = &owners->records[i];
            found_slot = i;
        }
    }
    if (found == NULL) {
        failure->reason =
            NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_NOT_FOUND;
        return NTASI_AGX_EVENT_COMPLETION_ERR_OWNER;
    }
    if (found->queue_id != queue_id ||
        found->queue_generation != queue_generation) {
        failure->reason =
            NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_IDENTITY_MISMATCH;
        return NTASI_AGX_EVENT_COMPLETION_ERR_OWNER;
    }
    if (kind == NTASI_AGX_EVENT_COMPLETION_ACTION_ABORT) {
        if (found->state != NTASI_AGX_SUBMISSION_OWNER_PREPARED) {
            failure->reason =
                NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_BAD_STATE;
            return NTASI_AGX_EVENT_COMPLETION_ERR_OWNER;
        }
    } else if (found->state == NTASI_AGX_SUBMISSION_OWNER_TERMINAL) {
        bool succeeded = kind == NTASI_AGX_EVENT_COMPLETION_ACTION_SUCCESS;

        if (found->succeeded != succeeded || found->fault != fault) {
            failure->reason =
                NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_TERMINAL_OUTCOME_MISMATCH;
            return NTASI_AGX_EVENT_COMPLETION_ERR_OWNER;
        }
    } else if (found->state != NTASI_AGX_SUBMISSION_OWNER_ARMED) {
        failure->reason =
            NTASI_AGX_EVENT_COMPLETION_OWNER_FAILURE_BAD_STATE;
        return NTASI_AGX_EVENT_COMPLETION_ERR_OWNER;
    }
    *owner_slot = found_slot;
    return NTASI_AGX_EVENT_COMPLETION_OK;
}

static int append_action(
    const struct ntasi_agx_submission_owner_store *owners,
    struct ntasi_agx_event_completion_transaction *transaction,
    const struct ntasi_agx_queue_record *record, uint32_t record_slot,
    enum ntasi_agx_event_completion_action_kind kind,
    enum ntasi_agx_queue_fault fault,
    struct ntasi_agx_event_completion_owner_failure *owner_failure)
{
    struct ntasi_agx_event_completion_action action;
    struct ntasi_agx_event_completion_owner_failure failure;
    uint32_t pipe;
    int rc;

    if (transaction->action_count >= NTASI_AGX_EVENT_COMPLETION_MAX_ACTIONS)
        return NTASI_AGX_EVENT_COMPLETION_ERR_LEDGER;
    memset(&action, 0, sizeof(action));
    action.token = record->token;
    action.queue_id = record->queue_id;
    action.queue_generation = record->queue_generation;
    action.kind = kind;
    action.fault = fault;
    memset(&failure, 0, sizeof(failure));
    failure.action_token = action.token;
    failure.action_queue_id = action.queue_id;
    failure.action_queue_generation = action.queue_generation;
    failure.action_kind = (uint32_t)kind;
    failure.action_fault = (uint32_t)fault;
    failure.matches[0].slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    failure.matches[1].slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    failure.queue_record_slot = record_slot;
    failure.queue_record_state = (uint32_t)record->state;
    failure.queue_record_queue_id = record->queue_id;
    failure.queue_record_queue_generation = record->queue_generation;
    failure.queue_record_pipe_mask = record->pipe_mask;
    failure.queue_record_pipe_done_mask = record->pipe_done_mask;
    failure.queue_record_fault = (uint32_t)record->fault;
    failure.queue_record_out_sync_count = record->out_sync_count;
    for (pipe = 0; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++)
        failure.queue_record_target_stamp[pipe] = record->target_stamp[pipe];
    rc = find_owner(owners, action.token, action.queue_id,
                    action.queue_generation, kind, fault,
                    &action.owner_slot, &failure);
    if (rc != NTASI_AGX_EVENT_COMPLETION_OK) {
        *owner_failure = failure;
        return rc;
    }
    transaction->actions[transaction->action_count++] = action;
    return NTASI_AGX_EVENT_COMPLETION_OK;
}

static int classify_flag_slots(
    const struct ntasi_agx_event_drain_transaction *event,
    const struct ntasi_agx_queue_store *queues,
    struct ntasi_agx_event_completion_transaction *transaction)
{
    uint32_t i;

    transaction->fired_count = event->result.fired_count;
    for (i = 0; i < transaction->fired_count; i++) {
        uint8_t event_slot = event->result.fired_slot[i];
        uint32_t observed = event->result.observed_stamp[i];
        const struct ntasi_agx_queue_slot_state *slot =
            &queues->slots[event_slot];
        const struct ntasi_agx_queue_state *queue;
        const struct ntasi_agx_queue_pipe_state *pipe;

        transaction->fired_slot[i] = event_slot;
        transaction->observed_stamp[i] = observed;
        if (!slot->in_use) {
            transaction->slot_class[i] =
                NTASI_AGX_EVENT_COMPLETION_SLOT_STALE;
            transaction->stale_count++;
            continue;
        }
        if (slot->queue_id == 0 ||
            slot->queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL ||
            slot->pipe >= NTASI_AGX_QUEUE_PIPE_COUNT)
            return NTASI_AGX_EVENT_COMPLETION_ERR_LEDGER;
        queue = &queues->queues[slot->queue_id - 1u];
        if (!queue->in_use || queue->faulted ||
            queue->generation != slot->queue_generation)
            return NTASI_AGX_EVENT_COMPLETION_ERR_LEDGER;
        pipe = &queue->pipes[slot->pipe];
        if (pipe->event_slot != event_slot)
            return NTASI_AGX_EVENT_COMPLETION_ERR_LEDGER;
        transaction->slot_queue_id[i] = slot->queue_id;
        if (ntasi_agx_stamp_reached(pipe->completed_stamp, observed)) {
            transaction->slot_class[i] =
                NTASI_AGX_EVENT_COMPLETION_SLOT_DUPLICATE;
            transaction->duplicate_count++;
        } else if (!ntasi_agx_stamp_reached(pipe->submitted_stamp,
                                            observed)) {
            transaction->slot_class[i] =
                NTASI_AGX_EVENT_COMPLETION_SLOT_INVALID;
            transaction->fault_queue[slot->queue_id - 1u] =
                NTASI_AGX_QUEUE_FAULT_INVALID_STAMP;
            transaction->invalid_count++;
        } else {
            transaction->slot_class[i] =
                NTASI_AGX_EVENT_COMPLETION_SLOT_PROGRESS;
            transaction->progress_count++;
        }
    }
    return NTASI_AGX_EVENT_COMPLETION_OK;
}

static uint8_t simulated_done_mask(
    const struct ntasi_agx_queue_store *queues,
    const struct ntasi_agx_queue_record *record,
    const struct ntasi_agx_event_completion_transaction *transaction)
{
    uint8_t done = record->pipe_done_mask;
    uint32_t i;

    for (i = 0; i < transaction->fired_count; i++) {
        const struct ntasi_agx_queue_slot_state *slot;
        uint8_t pipe_bit;

        if (transaction->slot_class[i] !=
            NTASI_AGX_EVENT_COMPLETION_SLOT_PROGRESS)
            continue;
        slot = &queues->slots[transaction->fired_slot[i]];
        if (slot->queue_id != record->queue_id ||
            slot->queue_generation != record->queue_generation)
            continue;
        pipe_bit = (uint8_t)(1u << slot->pipe);
        if ((record->pipe_mask & pipe_bit) != 0 &&
            ntasi_agx_stamp_reached(transaction->observed_stamp[i],
                                    record->target_stamp[slot->pipe]))
            done |= pipe_bit;
    }
    return done;
}

static bool channel_record_needs_failure(
    const struct ntasi_agx_queue_record *record,
    const struct ntasi_agx_event_completion_transaction *transaction)
{
    uint8_t pipe_bit;

    if (transaction->event_kind != NTASI_AGX_EVENT_CHANNEL_ERROR ||
        record->queue_id != transaction->channel_queue_id ||
        record->queue_generation != transaction->channel_queue_generation ||
        transaction->channel_pipe_type >= NTASI_AGX_QUEUE_PIPE_COUNT)
        return false;
    pipe_bit = (uint8_t)(1u << transaction->channel_pipe_type);
    return (record->pipe_mask & pipe_bit) != 0 &&
           (record->pipe_done_mask & pipe_bit) == 0 &&
           ntasi_agx_stamp_reached(
               transaction->channel_event_value,
               record->target_stamp[transaction->channel_pipe_type]) &&
           !ntasi_agx_stamp_reached(
               transaction->channel_observed_stamp,
               record->target_stamp[transaction->channel_pipe_type]);
}

static int plan_actions(
    const struct ntasi_agx_queue_store *queues,
    const struct ntasi_agx_submission_owner_store *owners,
    struct ntasi_agx_event_completion_transaction *transaction,
    struct ntasi_agx_event_completion_owner_failure *owner_failure)
{
    uint32_t i;

    for (i = 0; i < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; i++) {
        const struct ntasi_agx_queue_record *record = &queues->records[i];
        enum ntasi_agx_queue_fault queue_fault;
        int rc;

        if (record->state == NTASI_AGX_QUEUE_RECORD_FREE)
            continue;
        if (record->queue_id == 0 ||
            record->queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL)
            return NTASI_AGX_EVENT_COMPLETION_ERR_LEDGER;
        if (channel_record_needs_failure(record, transaction))
            queue_fault = NTASI_AGX_QUEUE_FAULT_FIRMWARE;
        else
            queue_fault = (enum ntasi_agx_queue_fault)
                transaction->fault_queue[record->queue_id - 1u];
        if (queue_fault != NTASI_AGX_QUEUE_FAULT_NONE) {
            if (record->state == NTASI_AGX_QUEUE_RECORD_PREPARED) {
                /* Firmware cannot own a host-only PREPARED record.  Queue
                 * recovery must serialize and resolve it before applying a
                 * hardware terminal event; never revoke it under this lock. */
                return NTASI_AGX_EVENT_COMPLETION_ERR_STATE;
            } else if (record->state == NTASI_AGX_QUEUE_RECORD_ARMED ||
                       record->state == NTASI_AGX_QUEUE_RECORD_PUBLISHED) {
                rc = append_action(
                    owners, transaction, record, i,
                    NTASI_AGX_EVENT_COMPLETION_ACTION_FAILURE,
                    queue_fault, owner_failure);
            } else {
                continue;
            }
            if (rc != NTASI_AGX_EVENT_COMPLETION_OK)
                return rc;
        } else if (record->state == NTASI_AGX_QUEUE_RECORD_PUBLISHED &&
                   simulated_done_mask(queues, record, transaction) ==
                       record->pipe_mask) {
            rc = append_action(
                owners, transaction, record, i,
                NTASI_AGX_EVENT_COMPLETION_ACTION_SUCCESS,
                NTASI_AGX_QUEUE_FAULT_NONE, owner_failure);
            if (rc != NTASI_AGX_EVENT_COMPLETION_OK)
                return rc;
        }
    }
    return NTASI_AGX_EVENT_COMPLETION_OK;
}

int ntasi_agx_event_completion_prepare_diagnostic_in_place(
    const struct ntasi_agx_event_drain_transaction *event,
    const struct ntasi_agx_queue_store *queues,
    const struct ntasi_agx_submission_owner_store *owners,
    struct ntasi_agx_event_completion_transaction *workspace,
    struct ntasi_agx_event_completion_owner_failure *owner_failure)
{
    struct ntasi_agx_event_completion_owner_failure failure;
    struct ntasi_agx_event_message decoded;
    int rc;

    if (owner_failure != NULL)
        memset(owner_failure, 0, sizeof(*owner_failure));
    if (event == NULL || queues == NULL || owners == NULL ||
        workspace == NULL)
        return NTASI_AGX_EVENT_COMPLETION_ERR_ARGUMENT;
    rc = validate_event(event, &decoded);
    if (rc != NTASI_AGX_EVENT_COMPLETION_OK)
        return rc;
    memset(workspace, 0,
           offsetof(struct ntasi_agx_event_completion_transaction, actions));
    workspace->ledger_digest = 0;
    workspace->plan_digest = 0;
    workspace->state = 0;
    memset(workspace->reserved, 0, sizeof(workspace->reserved));
    workspace->event_kind = decoded.kind;
    if (decoded.kind == NTASI_AGX_EVENT_FLAG)
        rc = classify_flag_slots(event, queues, workspace);
    else
        rc = classify_terminal_event(event, queues, workspace);
    if (rc != NTASI_AGX_EVENT_COMPLETION_OK)
        return rc;
    memset(&failure, 0, sizeof(failure));
    rc = plan_actions(queues, owners, workspace, &failure);
    if (rc != NTASI_AGX_EVENT_COMPLETION_OK) {
        if (rc == NTASI_AGX_EVENT_COMPLETION_ERR_OWNER &&
            owner_failure != NULL)
            *owner_failure = failure;
        return rc;
    }
    workspace->ledger_digest = ledger_digest(event, queues, owners);
    workspace->state = NTASI_AGX_EVENT_COMPLETION_PREPARED;
    workspace->plan_digest = plan_digest(workspace);
    return NTASI_AGX_EVENT_COMPLETION_OK;
}

int ntasi_agx_event_completion_prepare_diagnostic(
    const struct ntasi_agx_event_drain_transaction *event,
    const struct ntasi_agx_queue_store *queues,
    const struct ntasi_agx_submission_owner_store *owners,
    struct ntasi_agx_event_completion_transaction *transaction,
    struct ntasi_agx_event_completion_transaction *workspace,
    struct ntasi_agx_event_completion_owner_failure *owner_failure)
{
    int rc;

    if (owner_failure != NULL)
        memset(owner_failure, 0, sizeof(*owner_failure));
    if (transaction == NULL || workspace == NULL ||
        transaction == workspace)
        return NTASI_AGX_EVENT_COMPLETION_ERR_ARGUMENT;
    rc = ntasi_agx_event_completion_prepare_diagnostic_in_place(
        event, queues, owners, workspace, owner_failure);
    if (rc == NTASI_AGX_EVENT_COMPLETION_OK)
        *transaction = *workspace;
    memset(workspace, 0,
           offsetof(struct ntasi_agx_event_completion_transaction, actions));
    workspace->ledger_digest = 0;
    workspace->plan_digest = 0;
    workspace->state = 0;
    memset(workspace->reserved, 0, sizeof(workspace->reserved));
    return rc;
}

int ntasi_agx_event_completion_prepare(
    const struct ntasi_agx_event_drain_transaction *event,
    const struct ntasi_agx_queue_store *queues,
    const struct ntasi_agx_submission_owner_store *owners,
    struct ntasi_agx_event_completion_transaction *transaction,
    struct ntasi_agx_event_completion_transaction *workspace)
{
    return ntasi_agx_event_completion_prepare_diagnostic(
        event, queues, owners, transaction, workspace, NULL);
}

static int poison(struct ntasi_agx_event_completion_transaction *transaction)
{
    transaction->state = NTASI_AGX_EVENT_COMPLETION_POISONED;
    return NTASI_AGX_EVENT_COMPLETION_ERR_POISONED;
}

int ntasi_agx_event_completion_apply(
    const struct ntasi_agx_event_drain_transaction *event,
    struct ntasi_agx_queue_store *queues,
    struct ntasi_agx_submission_owner_store *owners,
    struct ntasi_agx_event_completion_transaction *transaction)
{
    uint32_t i;

    if (event == NULL || queues == NULL || owners == NULL ||
        transaction == NULL)
        return NTASI_AGX_EVENT_COMPLETION_ERR_ARGUMENT;
    if (transaction->state != NTASI_AGX_EVENT_COMPLETION_PREPARED)
        return NTASI_AGX_EVENT_COMPLETION_ERR_STATE;
    if (transaction->plan_digest != plan_digest(transaction))
        return NTASI_AGX_EVENT_COMPLETION_ERR_TAMPER;
    if (transaction->ledger_digest != ledger_digest(event, queues, owners))
        return NTASI_AGX_EVENT_COMPLETION_ERR_STATE;

    if (transaction->event_kind == NTASI_AGX_EVENT_CHANNEL_ERROR &&
        ntasi_agx_queue_channel_error(
            queues, (uint8_t)transaction->channel_event_slot,
            transaction->channel_observed_stamp,
            transaction->channel_event_value,
            NTASI_AGX_QUEUE_FAULT_FIRMWARE) != NTASI_AGX_QUEUE_OK)
        return poison(transaction);

    for (i = 0; i < NTASI_AGX_QUEUE_MAX_LOGICAL; i++) {
        enum ntasi_agx_queue_fault fault;

        if (transaction->fault_queue[i] == 0)
            continue;
        fault = (enum ntasi_agx_queue_fault)transaction->fault_queue[i];
        if (ntasi_agx_queue_fail(queues, i + 1u, fault) !=
            NTASI_AGX_QUEUE_OK)
            return poison(transaction);
    }
    for (i = 0; i < transaction->fired_count; i++) {
        uint32_t queue_id = transaction->slot_queue_id[i];

        if (transaction->slot_class[i] !=
                NTASI_AGX_EVENT_COMPLETION_SLOT_PROGRESS ||
            (queue_id != 0 &&
             transaction->fault_queue[queue_id - 1u] != 0))
            continue;
        if (ntasi_agx_queue_complete_slot(
                queues, transaction->fired_slot[i],
                transaction->observed_stamp[i]) != NTASI_AGX_QUEUE_OK)
            return poison(transaction);
    }

    for (i = 0; i < transaction->action_count; i++) {
        const struct ntasi_agx_event_completion_action *action =
            &transaction->actions[i];
        int rc;

        if (action->kind == NTASI_AGX_EVENT_COMPLETION_ACTION_ABORT) {
            rc = ntasi_agx_submission_owner_abort(
                owners, action->owner_slot, action->token);
        } else {
            uint32_t owner_slot;
            bool succeeded =
                action->kind == NTASI_AGX_EVENT_COMPLETION_ACTION_SUCCESS;

            rc = ntasi_agx_submission_owner_mark_outcome(
                owners, action->token, action->queue_id,
                action->queue_generation, succeeded, action->fault,
                &owner_slot);
            if (rc == NTASI_AGX_SUBMISSION_OWNER_OK &&
                owner_slot != action->owner_slot)
                rc = NTASI_AGX_SUBMISSION_OWNER_ERR_STALE;
        }
        if (rc != NTASI_AGX_SUBMISSION_OWNER_OK)
            return poison(transaction);
    }
    transaction->state = NTASI_AGX_EVENT_COMPLETION_APPLIED;
    return NTASI_AGX_EVENT_COMPLETION_OK;
}

int ntasi_agx_event_completion_abort(
    struct ntasi_agx_event_completion_transaction *transaction)
{
    if (transaction == NULL ||
        transaction->state != NTASI_AGX_EVENT_COMPLETION_PREPARED)
        return NTASI_AGX_EVENT_COMPLETION_ERR_STATE;
    memset(transaction, 0,
           offsetof(struct ntasi_agx_event_completion_transaction, actions));
    transaction->ledger_digest = 0;
    transaction->plan_digest = 0;
    transaction->state = 0;
    memset(transaction->reserved, 0, sizeof(transaction->reserved));
    return NTASI_AGX_EVENT_COMPLETION_OK;
}
