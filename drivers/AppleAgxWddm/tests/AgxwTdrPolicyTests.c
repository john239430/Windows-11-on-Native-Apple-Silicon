/* SPDX-License-Identifier: MIT */
#include "agxw_tdr_policy.h"

#include <stdbool.h>
#include <stdio.h>

static unsigned checks;
static unsigned failures;

static void check(bool condition, const char *message)
{
    checks++;
    if (!condition) {
        failures++;
        fprintf(stderr, "FAIL: %s\n", message);
    }
}

int main(void)
{
    struct agxw_tdr_idle_snapshot idle = {0};
    const uint32_t deferred = 13u;
    const uint32_t all_owners =
        AGXW_TDR_OWNER_MAILBOX_WORK |
        AGXW_TDR_OWNER_SUBMISSION_PUBLICATION |
        AGXW_TDR_OWNER_COMPLETION_NOTIFICATION |
        AGXW_TDR_OWNER_APPLICATION_COMPLETION |
        AGXW_TDR_OWNER_LEGACY_SCHEDULER |
        AGXW_TDR_OWNER_PREEMPT_NOTIFICATION |
        AGXW_TDR_OWNER_COMPLETION_POLL_WORK;

    check(agxw_tdr_reset_disposition_make(1u, 0u, 6u, deferred) ==
              AGXW_TDR_RESET_CONTINUE_READY,
          "successful halt/resume remains ready for Restart publication");
    check(agxw_tdr_reset_disposition_make(0u, 1u, deferred, deferred) ==
              AGXW_TDR_RESET_PHYSICAL_STOP,
          "owner-held busy reset still establishes physical no-DMA");
    check(agxw_tdr_reset_disposition_make(0u, 1u, 1u, deferred) ==
              AGXW_TDR_RESET_PHYSICAL_STOP,
          "unrelated busy status cannot bypass the no-DMA fallback");
    check(agxw_tdr_reset_disposition_make(0u, 0u, deferred, deferred) ==
              AGXW_TDR_RESET_PHYSICAL_STOP,
          "deferred stage without the exact busy status fails closed");
    check(agxw_tdr_reset_disposition_make(0u, 0u, 2u, deferred) ==
              AGXW_TDR_RESET_PHYSICAL_STOP,
          "firmware that never halts requires the proven ASC stop");
    check(agxw_tdr_restart_disposition_make(0u, 0u) ==
              AGXW_TDR_RESTART_RETRY_HALT,
          "Restart retries the halt boundary after owners unwind");
    check(agxw_tdr_restart_disposition_make(1u, 0u) ==
              AGXW_TDR_RESTART_PUBLISH_READY,
          "Restart does not repeat an already-published halt handshake");
    check(agxw_tdr_restart_disposition_make(0u, 1u) ==
              AGXW_TDR_RESTART_FAIL_STOPPED,
          "Restart fails closed after physical ASC stop");
    check(agxw_tdr_restart_disposition_make(1u, 1u) ==
              AGXW_TDR_RESTART_FAIL_STOPPED,
          "physical stop takes priority over stale halt/resume telemetry");
    check(agxw_tdr_transient_owner_mask_make(
              0u, 0u, 0u, 0u, 0u, 0u, 0u) == 0u,
          "an owner-free boundary has an empty mask");
    check(agxw_tdr_transient_owner_mask_make(
              1u, 2u, 3u, 4u, 5u, 6u, 7u) == all_owners,
          "every nonzero owner is represented in the drain mask");
    check(agxw_tdr_transient_owner_mask_make(
              1u, 0u, 0u, 0u, 0u, 0u, 0u) ==
              AGXW_TDR_OWNER_MAILBOX_WORK,
          "mailbox worker ownership cannot disappear from the mask");
    check(agxw_tdr_transient_owner_mask_make(
              0u, 0u, 1u, 0u, 0u, 0u, 0u) ==
              AGXW_TDR_OWNER_SUBMISSION_PUBLICATION,
          "submission publication ownership cannot disappear from the mask");
    check(agxw_tdr_transient_owner_mask_make(
              0u, 0u, 0u, 1u, 1u, 1u, 1u) ==
              (AGXW_TDR_OWNER_COMPLETION_NOTIFICATION |
               AGXW_TDR_OWNER_APPLICATION_COMPLETION |
               AGXW_TDR_OWNER_LEGACY_SCHEDULER |
               AGXW_TDR_OWNER_PREEMPT_NOTIFICATION),
          "all scheduler notification owners share the drain boundary");
    check(agxw_tdr_transient_owner_mask_make(
              0u, 1u, 0u, 0u, 0u, 0u, 0u) ==
              AGXW_TDR_OWNER_COMPLETION_POLL_WORK,
          "independent completion-poll worker cannot escape TDR drain proof");
    check(agxw_tdr_idle_blocker_mask(&idle) == 0u,
          "a fully drained scheduler snapshot proves idle");
    idle.submit_in_flight = 1u;
    idle.accepted_submissions = 1u;
    idle.submission_publications = 1u;
    idle.fence_dependencies = 1u;
    idle.preempt_held_submissions = 1u;
    idle.transient_owners = 1u;
    idle.queue_records = 1u;
    idle.submission_owners = 1u;
    idle.completion_fences = 1u;
    idle.pending_backings = 1u;
    idle.firmware_pending_submissions = 1u;
    idle.legacy_notifications = 1u;
    idle.preempt_notifications = 1u;
    idle.application_ring_tail = 1u;
    idle.mailbox_ring_tail = 1u;
    idle.scheduler_dpc_requested = 1u;
    idle.scheduler_notify_requested = 1u;
    idle.preempt_transaction_busy = 1u;
    idle.producer_poisoned = 1u;
    check(agxw_tdr_idle_blocker_mask(&idle) ==
              (AGXW_TDR_IDLE_BLOCK_SUBMIT |
               AGXW_TDR_IDLE_BLOCK_ACCEPTED |
               AGXW_TDR_IDLE_BLOCK_PUBLICATION |
               AGXW_TDR_IDLE_BLOCK_DEPENDENCY |
               AGXW_TDR_IDLE_BLOCK_TRANSIENT_OWNER |
               AGXW_TDR_IDLE_BLOCK_QUEUE_LEDGER |
               AGXW_TDR_IDLE_BLOCK_FIRMWARE_PENDING |
               AGXW_TDR_IDLE_BLOCK_LEGACY |
               AGXW_TDR_IDLE_BLOCK_PREEMPT |
               AGXW_TDR_IDLE_BLOCK_APPLICATION_RING |
               AGXW_TDR_IDLE_BLOCK_MAILBOX_RING |
               AGXW_TDR_IDLE_BLOCK_DPC |
               AGXW_TDR_IDLE_BLOCK_NOTIFY |
               AGXW_TDR_IDLE_BLOCK_POISON),
          "every live producer or ledger blocks an idle reset");
    check(agxw_tdr_idle_blocker_mask(NULL) == UINT32_MAX,
          "a missing snapshot cannot prove idle");
    {
        struct agxw_tdr_idle_snapshot halted_only = {0};
        struct agxw_tdr_idle_snapshot devctrl_only = {0};

        halted_only.firmware_halted = 1u;
        check(agxw_tdr_idle_blocker_mask(&halted_only) ==
                  AGXW_TDR_IDLE_BLOCK_FIRMWARE_HALTED,
              "halted firmware blocks benign idle TDR even when ledgers are empty");
        devctrl_only.devctrl_in_flight = 1u;
        check(agxw_tdr_idle_blocker_mask(&devctrl_only) ==
                  AGXW_TDR_IDLE_BLOCK_DEVCTRL,
              "in-flight DevCtrl blocks benign idle TDR");
    }
    check(agxw_pmgr_gfx_restart_ready(0x0f0003ffu) &&
          agxw_pmgr_gfx_restart_ready(0x0f000bffu) &&
          agxw_pmgr_gfx_restart_ready(0x0f0013ffu) &&
          !agxw_pmgr_gfx_restart_ready(0x0f0003f0u) &&
          !agxw_pmgr_gfx_restart_ready(0x1f0003ffu) &&
          !agxw_pmgr_gfx_restart_ready(0x0f0007ffu) &&
          !agxw_pmgr_gfx_restart_ready(0x0f00084fu) &&
          !agxw_pmgr_gfx_restart_ready(UINT32_MAX),
          "restart requires manual ACTIVE without AUTO_ENABLE, DEV_DISABLE, or RESET");
    check(agxw_pmgr_gfx_is_clocked_active(UINT32_C(0x100f00ff)) == 1u,
          "PMGR PS_ACTUAL=ACTIVE without disable/reset allows MMIO");
    check(agxw_pmgr_gfx_is_clocked_active(UINT32_C(0x1f00084f)) == 0u,
          "PMGR PS_ACTUAL=CLKGATE blocks SGX/ASC MMIO");
    check(agxw_pmgr_gfx_is_clocked_active(UINT32_C(0x0000000f)) == 0u,
          "PMGR PS_ACTUAL=PWRGATE blocks SGX/ASC MMIO even when target=ACTIVE");
    check(agxw_pmgr_gfx_is_clocked_active(UINT32_C(0x000004ff)) == 0u,
          "PMGR DEV_DISABLE blocks SGX/ASC MMIO");
    check(agxw_pmgr_gfx_is_clocked_active(UINT32_C(0x800000ff)) == 0u,
          "PMGR RESET blocks SGX/ASC MMIO");

    if (failures != 0u) {
        fprintf(stderr, "AgxwTdrPolicyTests: %u/%u failed\n",
                failures, checks);
        return 1;
    }
    printf("AgxwTdrPolicyTests: OK (%u checks)\n", checks);
    return 0;
}
