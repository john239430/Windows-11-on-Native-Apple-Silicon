/* SPDX-License-Identifier: MIT */
#ifndef AGXW_TDR_POLICY_H
#define AGXW_TDR_POLICY_H

#include <stddef.h>
#include <stdint.h>

struct agxw_tdr_idle_snapshot {
    uint32_t submit_in_flight;
    uint32_t accepted_submissions;
    uint32_t submission_publications;
    uint32_t fence_dependencies;
    uint32_t preempt_held_submissions;
    uint32_t transient_owners;
    uint32_t queue_records;
    uint32_t submission_owners;
    uint32_t completion_fences;
    uint32_t pending_backings;
    uint32_t firmware_pending_submissions;
    uint32_t legacy_notifications;
    uint32_t preempt_notifications;
    uint32_t application_ring_head;
    uint32_t application_ring_tail;
    uint32_t mailbox_ring_head;
    uint32_t mailbox_ring_tail;
    uint32_t scheduler_dpc_requested;
    uint32_t scheduler_dpc_acknowledged;
    uint32_t scheduler_notify_requested;
    uint32_t scheduler_notify_acknowledged;
    uint32_t preempt_transaction_busy;
    uint32_t producer_poisoned;
    uint32_t firmware_halted;
    uint32_t devctrl_in_flight;
};

enum agxw_tdr_idle_blocker {
    AGXW_TDR_IDLE_BLOCK_SUBMIT = 1u << 0,
    AGXW_TDR_IDLE_BLOCK_ACCEPTED = 1u << 1,
    AGXW_TDR_IDLE_BLOCK_PUBLICATION = 1u << 2,
    AGXW_TDR_IDLE_BLOCK_DEPENDENCY = 1u << 3,
    AGXW_TDR_IDLE_BLOCK_TRANSIENT_OWNER = 1u << 4,
    AGXW_TDR_IDLE_BLOCK_QUEUE_LEDGER = 1u << 5,
    AGXW_TDR_IDLE_BLOCK_FIRMWARE_PENDING = 1u << 6,
    AGXW_TDR_IDLE_BLOCK_LEGACY = 1u << 7,
    AGXW_TDR_IDLE_BLOCK_PREEMPT = 1u << 8,
    AGXW_TDR_IDLE_BLOCK_APPLICATION_RING = 1u << 9,
    AGXW_TDR_IDLE_BLOCK_MAILBOX_RING = 1u << 10,
    AGXW_TDR_IDLE_BLOCK_DPC = 1u << 11,
    AGXW_TDR_IDLE_BLOCK_NOTIFY = 1u << 12,
    AGXW_TDR_IDLE_BLOCK_POISON = 1u << 13,
    AGXW_TDR_IDLE_BLOCK_FIRMWARE_HALTED = 1u << 14,
    AGXW_TDR_IDLE_BLOCK_DEVCTRL = 1u << 15,
};

uint32_t agxw_tdr_idle_blocker_mask(
    const struct agxw_tdr_idle_snapshot *snapshot);

enum agxw_tdr_reset_disposition {
    AGXW_TDR_RESET_CONTINUE_READY = 0,
    AGXW_TDR_RESET_PHYSICAL_STOP = 1,
};

enum agxw_tdr_restart_disposition {
    AGXW_TDR_RESTART_PUBLISH_READY = 0,
    AGXW_TDR_RESTART_RETRY_HALT = 1,
    /* CPU_CONTROL.RUN was cleared.  That is a no-DMA boundary, not a
     * firmware reset: the retained firmware PC, UAT handoff and RTKit state
     * cannot be republished as a fresh epoch. */
    AGXW_TDR_RESTART_FAIL_STOPPED = 2,
};

/* Host-side owners that can outlive the producer gate which admitted them.
 * Keep this mask portable so the kernel's bounded drain and its tests use one
 * definition; a physical ASC stop is not permission to free or republish any
 * of these owners while their host callback is still running. */
enum agxw_tdr_transient_owner {
    AGXW_TDR_OWNER_MAILBOX_WORK = 1u << 0,
    AGXW_TDR_OWNER_SUBMISSION_PUBLICATION = 1u << 1,
    AGXW_TDR_OWNER_COMPLETION_NOTIFICATION = 1u << 2,
    AGXW_TDR_OWNER_APPLICATION_COMPLETION = 1u << 3,
    AGXW_TDR_OWNER_LEGACY_SCHEDULER = 1u << 4,
    AGXW_TDR_OWNER_PREEMPT_NOTIFICATION = 1u << 5,
    AGXW_TDR_OWNER_COMPLETION_POLL_WORK = 1u << 6,
};

enum agxw_tdr_reset_disposition agxw_tdr_reset_disposition_make(
    uint32_t in_place_succeeded,
    uint32_t status_is_busy,
    uint32_t recovery_stage,
    uint32_t deferred_owners_stage);

enum agxw_tdr_restart_disposition agxw_tdr_restart_disposition_make(
    uint32_t in_place_ready,
    uint32_t physical_dma_stopped);

uint32_t agxw_tdr_transient_owner_mask_make(
    uint32_t mailbox_work,
    uint32_t completion_poll_work,
    uint32_t submission_publication,
    uint32_t completion_notification,
    uint32_t application_completion,
    uint32_t legacy_scheduler,
    uint32_t preempt_notification);

uint8_t agxw_pmgr_gfx_is_clocked_active(uint32_t pmgr_reg);

uint8_t agxw_pmgr_gfx_restart_ready(uint32_t reg);

#endif /* AGXW_TDR_POLICY_H */
