/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../AppleTas5770Core.h"

static void test_clamps(void)
{
    /* Active DVC floor is -20.0 dB (0x28); upper bound is chip max. */
    assert(NTASI_TAS5770_DVC_FLOOR == 0x28u);
    assert(ntasi_tas5770_clamp_dvc(0u) == NTASI_TAS5770_DVC_FLOOR);
    assert(ntasi_tas5770_clamp_dvc(NTASI_TAS5770_DVC_FLOOR - 1u) ==
           NTASI_TAS5770_DVC_FLOOR);
    assert(ntasi_tas5770_clamp_dvc(NTASI_TAS5770_DVC_FLOOR) == NTASI_TAS5770_DVC_FLOOR);
    assert(ntasi_tas5770_clamp_dvc(0x40u) == 0x40u);
    assert(ntasi_tas5770_clamp_dvc(NTASI_TAS5770_DVC_LOCKED) == NTASI_TAS5770_DVC_LOCKED);
    assert(ntasi_tas5770_clamp_dvc(255u) == NTASI_TAS5770_DVC_CHIP_MAX);
    assert(ntasi_tas5770_dvc_for_ceiling(0) == NTASI_TAS5770_DVC_FLOOR);
    assert(ntasi_tas5770_dvc_for_ceiling(-2000) == NTASI_TAS5770_DVC_FLOOR);
    assert(ntasi_tas5770_dvc_for_ceiling(-2001) == 41u);
    assert(ntasi_tas5770_dvc_for_ceiling(-3750) == 75u);
    assert(ntasi_tas5770_dvc_for_ceiling(-10000) == NTASI_TAS5770_DVC_LOCKED);

    /* Analog gain must never exceed the hardware ceiling (10 = +16.0 dBV). */
    assert(ntasi_tas5770_clamp_amp_gain(0u) == 0u);
    assert(ntasi_tas5770_clamp_amp_gain(10u) == 10u);
    assert(ntasi_tas5770_clamp_amp_gain(11u) == 10u);
    assert(ntasi_tas5770_clamp_amp_gain(NTASI_TAS5770_AMP_GAIN_CHIP_MAX) == 10u);
    assert(ntasi_tas5770_play_cfg0_value(0xE0u, 20u) == 0xEAu);
}

static void test_init_script_order_and_audit(void)
{
    struct ntasi_tas5770_write script[NTASI_TAS5770_MAX_INIT_WRITES];
    struct ntasi_tas5770_init_params p;
    size_t count = 0;

    memset(&p, 0, sizeof(p));
    p.amp = &ntasi_tas5770_j313_amps[0];
    p.sample_rate = 48000u;
    p.sample_width = 24u;
    p.slot_width = 32u;
    p.slots = 2u;
    p.amp_gain = 20u; /* intentionally unsafe: must clamp to 10 */
    p.dvc = 0u;       /* intentionally louder than floor: must clamp to -20 dB (0x28) */
    p.enable_sense = false;

    assert(ntasi_tas5770_build_init_script(&p, script, NTASI_TAS5770_MAX_INIT_WRITES,
                                           &count) == NTASI_TAS5770_OK);
    assert(count >= 10u);
    assert(ntasi_tas5770_audit_script(script, count) == NTASI_TAS5770_OK);

    /* Clamps must come right after page + SW_RST. */
    assert(script[0].reg == NTASI_TAS5770_REG_PAGE);
    assert(script[1].reg == NTASI_TAS5770_REG_SW_RST);
    assert(script[2].reg == NTASI_TAS5770_REG_PLAY_CFG0 && script[2].value == 10u);
    assert(script[3].reg == NTASI_TAS5770_REG_DVC &&
           script[3].value == NTASI_TAS5770_DVC_FLOOR);
    /* Must end up in SHUTDOWN, never ACTIVE. */
    assert(script[4].reg == NTASI_TAS5770_REG_PWR_CTRL &&
           (script[4].value & NTASI_TAS5770_PWR_CTRL_MODE_MASK) ==
               NTASI_TAS5770_PWR_CTRL_SHUTDOWN);

    /* Auditor must refuse any DVC louder than the -20 dB floor, out-of-range DVC, or unsafe gain. */
    struct ntasi_tas5770_write loud_dvc_zero = {0u, NTASI_TAS5770_REG_DVC, 0u};
    struct ntasi_tas5770_write loud_dvc_below_floor = {
        0u, NTASI_TAS5770_REG_DVC, (uint8_t)(NTASI_TAS5770_DVC_FLOOR - 1u)};
    struct ntasi_tas5770_write floor_dvc = {0u, NTASI_TAS5770_REG_DVC,
                                            NTASI_TAS5770_DVC_FLOOR};
    struct ntasi_tas5770_write bad_dvc = {0u, NTASI_TAS5770_REG_DVC, 250u};
    struct ntasi_tas5770_write bad_gain = {0u, NTASI_TAS5770_REG_PLAY_CFG0, 15u};
    assert(ntasi_tas5770_audit_script(&loud_dvc_zero, 1u) == NTASI_TAS5770_ERR_SAFETY);
    assert(ntasi_tas5770_audit_script(&loud_dvc_below_floor, 1u) ==
           NTASI_TAS5770_ERR_SAFETY);
    assert(ntasi_tas5770_audit_script(&floor_dvc, 1u) == NTASI_TAS5770_OK);
    assert(ntasi_tas5770_audit_script(&bad_dvc, 1u) == NTASI_TAS5770_ERR_SAFETY);
    assert(ntasi_tas5770_audit_script(&bad_gain, 1u) == NTASI_TAS5770_ERR_SAFETY);
}

static void test_power_scripts(void)
{
    struct ntasi_tas5770_write script[8];
    size_t count = 0;

    assert(ntasi_tas5770_build_mute_script(0u, false, script, 8u, &count) ==
           NTASI_TAS5770_OK);
    assert(count == 3u);
    assert(script[1].reg == NTASI_TAS5770_REG_DVC &&
           script[1].value == NTASI_TAS5770_DVC_FLOOR);
    assert((script[2].value & NTASI_TAS5770_PWR_CTRL_MODE_MASK) ==
           NTASI_TAS5770_PWR_CTRL_MUTE);

    assert(ntasi_tas5770_build_output_enable_script(NTASI_TAS5770_DVC_LOCKED, false,
                                                    script, 8u, &count) ==
           NTASI_TAS5770_OK);
    assert(count == 3u);
    assert(script[1].value == NTASI_TAS5770_DVC_LOCKED);
    assert((script[2].value & NTASI_TAS5770_PWR_CTRL_MODE_MASK) ==
           NTASI_TAS5770_PWR_CTRL_ACTIVE);

    assert(ntasi_tas5770_build_shutdown_script(script, 8u, &count) == NTASI_TAS5770_OK);
    assert(count == 4u);
    assert(script[1].value == NTASI_TAS5770_DVC_LOCKED);
    assert((script[2].value & NTASI_TAS5770_PWR_CTRL_MODE_MASK) ==
           NTASI_TAS5770_PWR_CTRL_MUTE);
    assert((script[3].value & NTASI_TAS5770_PWR_CTRL_MODE_MASK) ==
           NTASI_TAS5770_PWR_CTRL_SHUTDOWN);

    int temp = 0;
    assert(!ntasi_tas5770_temp_celsius(0u, &temp));
    assert(ntasi_tas5770_temp_celsius(133u, &temp) && temp == 40);
}

int main(void)
{
    test_clamps();
    test_init_script_order_and_audit();
    test_power_scripts();
    printf("apple-tas5770: TAS5770L contract and safety clamps passed\n");
    return 0;
}
