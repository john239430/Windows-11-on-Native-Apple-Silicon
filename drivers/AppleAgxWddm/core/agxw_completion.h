/* SPDX-License-Identifier: MIT */
#ifndef AGXW_COMPLETION_H
#define AGXW_COMPLETION_H

/*
 * Allocation-free WDDM completion coordinator.
 *
 * The source-pinned Event drain, queue outcome, and submission-owner cores
 * deliberately know nothing about dxgkrnl.  This layer adds the one piece of
 * platform ownership WDDM needs: the 32-bit SubmissionFenceId that must be
 * reported exactly once after firmware reaches a published queue token.
 *
 * Every function is lock-free by construction.  The platform caller must
 * serialize the queue and completion stores with the same lock across each
 * call.  `notification_begin` makes notification delivery retryable: a
 * failed DxgkCbSynchronizeExecution call is cancelled without consuming the
 * outcome, while a successful callback is followed by `notification_commit`.
 */

#include <stdbool.h>
#include <stdint.h>

#include "agx_event_completion.h"

#if defined(__cplusplus)
extern "C" {
#endif

enum agxw_completion_status {
    AGXW_COMPLETION_OK = 0,
    AGXW_COMPLETION_EMPTY = 1,
    AGXW_COMPLETION_ERR_ARGUMENT = -1,
    AGXW_COMPLETION_ERR_STATE = -2,
    AGXW_COMPLETION_ERR_OWNER = -3,
    AGXW_COMPLETION_ERR_EVENT = -4,
    AGXW_COMPLETION_ERR_QUEUE = -5,
    AGXW_COMPLETION_ERR_POISONED = -6
};

enum agxw_completion_transaction_state {
    AGXW_COMPLETION_TRANSACTION_EMPTY = 0,
    AGXW_COMPLETION_TRANSACTION_PREPARED = 1,
    AGXW_COMPLETION_TRANSACTION_POISONED = 2
};

enum agxw_rx_ring_status {
    AGXW_RX_RING_OK = 0,
    AGXW_RX_RING_EMPTY = 1,
    AGXW_RX_RING_ERR_ARGUMENT = -1,
    AGXW_RX_RING_ERR_GEOMETRY = -2,
    AGXW_RX_RING_ERR_POINTER = -3,
};

struct agxw_rx_ring_discard {
    uint32_t before_rptr;
    uint32_t observed_wptr;
    uint32_t advanced;
};

/* Firmware publishes wptr and the AP publishes rptr. Plan first, then commit
 * only after every channel in the same doorbell has validated. */
int agxw_rx_ring_plan_sampled_prefix(
    const volatile uint8_t *state, uint32_t state_size,
    uint32_t message_count, struct agxw_rx_ring_discard *discard);
int agxw_rx_ring_commit_sampled_prefix(
    volatile uint8_t *state, uint32_t state_size, uint32_t message_count,
    const struct agxw_rx_ring_discard *discard);

enum agxw_completion_timeout_decision {
    AGXW_COMPLETION_TIMEOUT_WAIT = 0,
    AGXW_COMPLETION_TIMEOUT_SUPERSEDED = 1,
    AGXW_COMPLETION_TIMEOUT_MISMATCH = 2,
    AGXW_COMPLETION_TIMEOUT_UNSCOPED = 3,
};

struct agxw_completion_timeout_identity {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint32_t target_stamp;
    uint32_t observed_stamp;
    uint32_t pipe_target_stamp[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t pipe_observed_stamp[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint8_t event_slot;
    uint8_t pipe;
    uint8_t pipe_mask;
    uint8_t reached_pipe_mask;
    uint8_t pipe_event_slot[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint8_t reserved;
};

enum agxw_completion_timeout_grace_result {
    AGXW_COMPLETION_TIMEOUT_GRACE_WAIT = 0,
    AGXW_COMPLETION_TIMEOUT_GRACE_EXPIRED = 1,
    AGXW_COMPLETION_TIMEOUT_GRACE_MISMATCH = 2,
};

struct agxw_completion_timeout_grace {
    uint64_t recovery_start_100ns;
    uint64_t last_progress_100ns;
    uint32_t poll_count;
    uint32_t idle_poll_count;
    uint32_t observed_stamp[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint8_t reached_pipe_mask;
    uint8_t reserved[3];
};

void agxw_completion_timeout_grace_init(
    struct agxw_completion_timeout_grace *grace,
    const struct agxw_completion_timeout_identity *identity);
void agxw_completion_timeout_grace_recovered(
    struct agxw_completion_timeout_grace *grace, uint64_t now_100ns);
enum agxw_completion_timeout_grace_result
agxw_completion_timeout_grace_update(
    struct agxw_completion_timeout_grace *grace,
    const struct agxw_completion_timeout_identity *identity,
    uint64_t now_100ns, uint64_t inactivity_100ns,
    uint64_t absolute_100ns,
    bool *made_progress);

struct agxw_completion_fence_owner {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint32_t submission_fence_id;
    bool published;
    bool notification_in_progress;
    bool scheduler_notified;
    uint8_t reserved;
};

struct agxw_completion_store {
    struct ntasi_agx_submission_owner_store owners;
    struct agxw_completion_fence_owner
        fences[NTASI_AGX_SUBMISSION_OWNER_MAX];
};

struct agxw_completion_transaction {
    struct ntasi_agx_event_drain_transaction drain;
    struct ntasi_agx_event_completion_transaction completion;
    enum agxw_completion_transaction_state state;
};

struct agxw_completion_notification {
    uint64_t token;
    uint32_t queue_id;
    uint32_t queue_generation;
    uint32_t submission_fence_id;
    uint32_t owner_slot;
    bool succeeded;
    bool scheduler_notified;
    enum ntasi_agx_queue_fault fault;
    /* Fault confined to one context: the GPU already recovered in place, so
     * dxgkrnl is told no engine/adapter reset is needed and removes only the
     * faulting device. fault_va is the GPU VA the MMU reported (0: unknown). */
    bool context_fault;
    uint64_t fault_va;
};

void agxw_completion_store_init(struct agxw_completion_store *store);

/* Register before queue arm. Fence ID zero is retained verbatim: the WDDM
 * scheduler owns wrap semantics and the KMD must not reinterpret the value. */
int agxw_completion_owner_register(
    struct agxw_completion_store *store,
    const struct ntasi_agx_queue_reservation *reservation,
    uint32_t submission_fence_id,
    uint32_t *out_owner_slot);

int agxw_completion_owner_arm(
    struct agxw_completion_store *store,
    uint32_t owner_slot,
    const struct ntasi_agx_queue_reservation *reservation);

/* Only legal before any firmware-visible pointer or accepted transport write. */
int agxw_completion_owner_unarm(
    struct agxw_completion_store *store,
    uint32_t owner_slot,
    uint64_t token);
int agxw_completion_owner_abort(
    struct agxw_completion_store *store,
    uint32_t owner_slot,
    uint64_t token);

/* Called only after the queue ledger and transport publication are durable. */
int agxw_completion_owner_publish(
    struct agxw_completion_store *store,
    uint32_t owner_slot,
    uint64_t token);

/* Snapshot/decode/plan without consuming the Event-channel entry. */
int agxw_completion_event_prepare(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_event_channel_live *live,
    const struct ntasi_agx_queue_store *queues,
    const struct agxw_completion_store *store,
    struct agxw_completion_transaction *transaction,
    struct agxw_completion_transaction *workspace);

/* Apply queue/owner outcomes, then advance and commit the Event rptr.  Any
 * error after mutation poisons the transaction; replay is forbidden. */
int agxw_completion_event_apply(
    const struct ntasi_agx_ver *version,
    struct ntasi_agx_event_channel_live *live,
    struct ntasi_agx_queue_store *queues,
    struct agxw_completion_store *store,
    struct agxw_completion_transaction *transaction);
int agxw_completion_event_abort(
    struct agxw_completion_transaction *transaction);

/* Validate the complete queue/slot/record identity behind an interpreted
 * TIMEOUT and probe the acquired contiguous same-record Flag sequence.  A
 * reached stamp without the exact timed-pipe Flag remains WAIT, never
 * success. */
int agxw_completion_event_timeout_probe(
    const struct ntasi_agx_ver *version,
    const struct ntasi_agx_event_channel_live *live,
    const struct ntasi_agx_queue_store *queues,
    const struct agxw_completion_transaction *transaction,
    enum agxw_completion_timeout_decision *decision,
    struct agxw_completion_timeout_identity *identity);

/* Consume only a superseded TIMEOUT head.  Queue and owner ledgers are not
 * mutated; every following Flag remains pending for the ordinary completion
 * transaction and scheduler-notification path. */
int agxw_completion_event_timeout_discard(
    const struct ntasi_agx_ver *version,
    struct ntasi_agx_event_channel_live *live,
    const struct ntasi_agx_queue_store *queues,
    struct agxw_completion_transaction *transaction);

/* Begin returns the globally oldest terminal outcome and pins it for one
 * platform notification attempt. Host-side fail-all outcomes are terminalized
 * here through the same owner ledger used by Event completion. */
int agxw_completion_notification_begin(
    struct ntasi_agx_queue_store *queues,
    struct agxw_completion_store *store,
    struct agxw_completion_notification *notification);
int agxw_completion_notification_cancel(
    struct agxw_completion_store *store,
    const struct agxw_completion_notification *notification);
/* Make an accepted platform notification durable before fallible backing
 * cleanup.  A later notification_begin resumes that exact transaction with
 * scheduler_notified set, so the platform callback is never replayed. */
int agxw_completion_notification_mark_scheduler_notified(
    struct agxw_completion_store *store,
    const struct agxw_completion_notification *notification);
int agxw_completion_notification_commit(
    struct ntasi_agx_queue_store *queues,
    struct agxw_completion_store *store,
    const struct agxw_completion_notification *notification);

bool agxw_completion_reset_owns_halt(
    bool g13, enum agxw_completion_timeout_decision decision,
    const struct agxw_completion_timeout_identity *identity);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_COMPLETION_H */
