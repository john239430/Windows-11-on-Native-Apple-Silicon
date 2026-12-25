/* SPDX-License-Identifier: MIT */
#include "../AppleNvmeHibernateCore.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    struct ntasi_apple_nvme_scsi_policy arg_pol, live_pol, out_pol;
    struct ntasi_apple_nvme_dump_context ctx;
    enum ntasi_apple_nvme_dump_fence_source src = NTASI_APPLE_NVME_DUMP_FENCE_NONE;
    bool opt_in = false;

    assert(ntasi_apple_nvme_dump_classify(NTASI_APPLE_NVME_DUMP_MODE_NONE) == NTASI_APPLE_NVME_DUMP_CLASS_LIVE);
    assert(ntasi_apple_nvme_dump_classify(NTASI_APPLE_NVME_DUMP_MODE_CRASH) == NTASI_APPLE_NVME_DUMP_CLASS_IO);
    assert(ntasi_apple_nvme_dump_classify(NTASI_APPLE_NVME_DUMP_MODE_HIBER) == NTASI_APPLE_NVME_DUMP_CLASS_IO);
    assert(ntasi_apple_nvme_dump_classify(NTASI_APPLE_NVME_DUMP_MODE_RESUME) == NTASI_APPLE_NVME_DUMP_CLASS_IO);
    assert(ntasi_apple_nvme_dump_classify(NTASI_APPLE_NVME_DUMP_MODE_MARK_MEMORY) == NTASI_APPLE_NVME_DUMP_CLASS_MARK_MEMORY);
    assert(ntasi_apple_nvme_dump_classify(99u) == NTASI_APPLE_NVME_DUMP_CLASS_UNSUPPORTED);

    assert(ntasi_apple_nvme_hiber_opt_in("hiber=1"));
    assert(ntasi_apple_nvme_hiber_opt_in("profile=t8142;hiber=1;write_ranges=100+200"));
    assert(!ntasi_apple_nvme_hiber_opt_in("hiber=0"));
    assert(!ntasi_apple_nvme_hiber_opt_in("myhiber=1"));

    /* Sealed dump context round-trip + corruption detection */
    memset(&live_pol, 0, sizeof(live_pol));
    live_pol.write_range_count = 1u;
    live_pol.write_ranges[0].first_lba = 1000u;
    live_pol.write_ranges[0].last_lba = 5999u;
    ntasi_apple_nvme_dump_context_seal(&ctx, &live_pol, true);
    assert(ntasi_apple_nvme_dump_context_valid(&ctx));
    ctx.policy.write_ranges[0].first_lba ^= 1u;
    assert(!ntasi_apple_nvme_dump_context_valid(&ctx));
    ctx.policy.write_ranges[0].first_lba ^= 1u;
    assert(ntasi_apple_nvme_dump_context_valid(&ctx));

    /* HIBER mode refuses without opt-in and refuses without write fence */
    memset(&arg_pol, 0, sizeof(arg_pol));
    assert(ntasi_apple_nvme_dump_policy_select(
               NTASI_APPLE_NVME_DUMP_MODE_HIBER, &arg_pol, false, NULL,
               &out_pol, &src, &opt_in) == NTASI_APPLE_NVME_DUMP_POLICY_ERR_NOT_OPTED_IN);
    assert(ntasi_apple_nvme_dump_policy_select(
               NTASI_APPLE_NVME_DUMP_MODE_HIBER, &arg_pol, true, NULL,
               &out_pol, &src, &opt_in) == NTASI_APPLE_NVME_DUMP_POLICY_ERR_NO_FENCE);

    /* HIBER mode succeeds with sealed context carrying opt-in + write_ranges */
    assert(ntasi_apple_nvme_dump_policy_select(
               NTASI_APPLE_NVME_DUMP_MODE_HIBER, &arg_pol, false, &ctx,
               &out_pol, &src, &opt_in) == NTASI_APPLE_NVME_DUMP_POLICY_OK);
    assert(opt_in && src == NTASI_APPLE_NVME_DUMP_FENCE_CONTEXT &&
           out_pol.write_range_count == 1u);

    /* Power-action preservation policy (hibernate / standby / runtime D3 vs S5) */
    assert(ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_HIBERNATE));
    assert(ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_SLEEP));
    assert(ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_NONE));
    assert(!ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_SHUTDOWN));
    assert(!ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_SHUTDOWN_RESET));
    assert(!ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_SHUTDOWN_OFF));
    assert(!ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_WARM_EJECT));

    /* Power-down / power-up decision table */
    assert(ntasi_apple_nvme_power_down_action(true, true, false, true) ==
           NTASI_APPLE_NVME_POWER_DOWN_HIBERNATE_QUIESCE);
    assert(ntasi_apple_nvme_power_down_action(false, true, false, true) ==
           NTASI_APPLE_NVME_POWER_DOWN_STOP);
    assert(ntasi_apple_nvme_power_down_action(true, false, false, true) ==
           NTASI_APPLE_NVME_POWER_DOWN_STOP);
    assert(ntasi_apple_nvme_power_up_action(true, true, true, true) ==
           NTASI_APPLE_NVME_POWER_UP_RESTART_IN_PLACE);
    assert(ntasi_apple_nvme_power_up_action(true, true, true, false) ==
           NTASI_APPLE_NVME_POWER_UP_FULL_START);

    printf("apple-nvme-hibernate: all tests passed\n");
    return 0;
}
