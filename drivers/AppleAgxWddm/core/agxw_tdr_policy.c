/* SPDX-License-Identifier: MIT */
#include "agxw_tdr_policy.h"

uint32_t agxw_tdr_idle_blocker_mask(
    const struct agxw_tdr_idle_snapshot *snapshot)
{
    uint32_t blockers = 0u;

    if (snapshot == NULL)
        return UINT32_MAX;
    if (snapshot->submit_in_flight != 0u)
        blockers |= AGXW_TDR_IDLE_BLOCK_SUBMIT;
    if (snapshot->accepted_submissions != 0u)
        blockers |= AGXW_TDR_IDLE_BLOCK_ACCEPTED;
    if (snapshot->submission_publications != 0u)
        blockers |= AGXW_TDR_IDLE_BLOCK_PUBLICATION;
    if (snapshot->fence_dependencies != 0u ||
        snapshot->preempt_held_submissions != 0u)
        blockers |= AGXW_TDR_IDLE_BLOCK_DEPENDENCY;
    if (snapshot->transient_owners != 0u)
        blockers |= AGXW_TDR_IDLE_BLOCK_TRANSIENT_OWNER;
    if (snapshot->queue_records != 0u ||
        snapshot->submission_owners != 0u ||
        snapshot->completion_fences != 0u ||
        snapshot->pending_backings != 0u)
        blockers |= AGXW_TDR_IDLE_BLOCK_QUEUE_LEDGER;
    if (snapshot->firmware_pending_submissions != 0u)
        blockers |= AGXW_TDR_IDLE_BLOCK_FIRMWARE_PENDING;
    if (snapshot->legacy_notifications != 0u)
        blockers |= AGXW_TDR_IDLE_BLOCK_LEGACY;
    if (snapshot->preempt_notifications != 0u ||
        snapshot->preempt_transaction_busy != 0u)
        blockers |= AGXW_TDR_IDLE_BLOCK_PREEMPT;
    if (snapshot->application_ring_head !=
        snapshot->application_ring_tail)
        blockers |= AGXW_TDR_IDLE_BLOCK_APPLICATION_RING;
    if (snapshot->mailbox_ring_head != snapshot->mailbox_ring_tail)
        blockers |= AGXW_TDR_IDLE_BLOCK_MAILBOX_RING;
    if (snapshot->scheduler_dpc_requested !=
        snapshot->scheduler_dpc_acknowledged)
        blockers |= AGXW_TDR_IDLE_BLOCK_DPC;
    if (snapshot->scheduler_notify_requested !=
        snapshot->scheduler_notify_acknowledged)
        blockers |= AGXW_TDR_IDLE_BLOCK_NOTIFY;
    if (snapshot->producer_poisoned != 0u)
        blockers |= AGXW_TDR_IDLE_BLOCK_POISON;
    if (snapshot->firmware_halted != 0u)
        blockers |= AGXW_TDR_IDLE_BLOCK_FIRMWARE_HALTED;
    if (snapshot->devctrl_in_flight != 0u)
        blockers |= AGXW_TDR_IDLE_BLOCK_DEVCTRL;
    return blockers;
}

enum agxw_tdr_reset_disposition agxw_tdr_reset_disposition_make(
    uint32_t in_place_succeeded,
    uint32_t status_is_busy,
    uint32_t recovery_stage,
    uint32_t deferred_owners_stage)
{
    if (in_place_succeeded != 0u)
        return AGXW_TDR_RESET_CONTINUE_READY;
    /* Owner-held busy still requires the proven physical ASC STOP before the
     * reset DDI may return success. DEFER_OWNERS describes only the later
     * logical abandonment, never the no-DMA disposition of Reset itself. */
    (void)status_is_busy;
    (void)recovery_stage;
    (void)deferred_owners_stage;
    return AGXW_TDR_RESET_PHYSICAL_STOP;
}

enum agxw_tdr_restart_disposition agxw_tdr_restart_disposition_make(
    uint32_t in_place_ready,
    uint32_t physical_dma_stopped)
{
    /* A physical STOP is irreversible without a real firmware reload/reset
     * contract.  Give it priority over a stale ready bit so Restart can never
     * resume or republish an epoch after CPU_CONTROL.RUN was cleared. */
    if (physical_dma_stopped != 0u)
        return AGXW_TDR_RESTART_FAIL_STOPPED;
    if (in_place_ready != 0u)
        return AGXW_TDR_RESTART_PUBLISH_READY;
    return AGXW_TDR_RESTART_RETRY_HALT;
}

uint32_t agxw_tdr_transient_owner_mask_make(
    uint32_t mailbox_work,
    uint32_t completion_poll_work,
    uint32_t submission_publication,
    uint32_t completion_notification,
    uint32_t application_completion,
    uint32_t legacy_scheduler,
    uint32_t preempt_notification)
{
    uint32_t mask = 0u;

    if (mailbox_work != 0u)
        mask |= AGXW_TDR_OWNER_MAILBOX_WORK;
    if (completion_poll_work != 0u)
        mask |= AGXW_TDR_OWNER_COMPLETION_POLL_WORK;
    if (submission_publication != 0u)
        mask |= AGXW_TDR_OWNER_SUBMISSION_PUBLICATION;
    if (completion_notification != 0u)
        mask |= AGXW_TDR_OWNER_COMPLETION_NOTIFICATION;
    if (application_completion != 0u)
        mask |= AGXW_TDR_OWNER_APPLICATION_COMPLETION;
    if (legacy_scheduler != 0u)
        mask |= AGXW_TDR_OWNER_LEGACY_SCHEDULER;
    if (preempt_notification != 0u)
        mask |= AGXW_TDR_OWNER_PREEMPT_NOTIFICATION;
    return mask;
}

uint8_t agxw_pmgr_gfx_is_clocked_active(uint32_t pmgr_reg)
{
    uint32_t ps_actual = (pmgr_reg >> 4u) & 0xfu;
    uint32_t inhibit = (UINT32_C(1) << 10u) | (UINT32_C(1) << 31u);

    return (ps_actual == 0xfu && (pmgr_reg & inhibit) == 0u) ? 1u : 0u;
}

uint8_t agxw_pmgr_gfx_restart_ready(uint32_t reg)
{
    /* Require manual ACTIVE (actual=0xf, target=0xf) without AUTO_ENABLE,
     * DEV_DISABLE, or RESET. Do not reject BUSY or PS_RESET bits. */
    const uint32_t auto_enable = UINT32_C(1) << 28u;
    return agxw_pmgr_gfx_is_clocked_active(reg) &&
           (reg & (auto_enable | 0xfu)) == 0xfu;
}
