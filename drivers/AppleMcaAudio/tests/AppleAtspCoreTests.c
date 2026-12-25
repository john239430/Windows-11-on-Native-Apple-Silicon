/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../AppleAtspCore.h"

/*
 * Synthetic test configuration (not taken from any hardware tuning file) used
 * to verify the Q31.32 fixed-point ATSP thermal model against a double-
 * precision reference.
 */
static const struct ntasi_atsp_config k_test_cfg = {
    .channels = 2u,
    .sample_rate = 48000u,
    .gain_link_all = true,
    .slot = {
        {
            .v_fs_mv = 10000,
            .rdc_mohm = 6000,
            .rth_vc_mdeg_per_w = 25000,
            .tau_vc_ms = 2000,
            .rth_mg_mdeg_per_w = 30000,
            .tau_mg_ms = 60000,
            .ambient_mdeg = 40000,
            .temp_limit_mdeg = 100000,
            .hard_headroom_mdeg = 10000,
            .attack_ms = 500,
            .release_ms = 10000,
        },
        {
            .v_fs_mv = 10000,
            .rdc_mohm = 6000,
            .rth_vc_mdeg_per_w = 25000,
            .tau_vc_ms = 2000,
            .rth_mg_mdeg_per_w = 30000,
            .tau_mg_ms = 60000,
            .ambient_mdeg = 40000,
            .temp_limit_mdeg = 100000,
            .hard_headroom_mdeg = 10000,
            .attack_ms = 500,
            .release_ms = 10000,
        },
    },
};

/*
 * Double-precision reference of speakerguardd v2's atsp.rs two-node thermal
 * model and target gain law, used to cross-check the Q31.32 integer core.
 */
struct ref_atsp {
    double vfs;
    double rdc;
    double rvc;
    double rmg;
    double amb;
    double span;
    double hard;
    double bvc;
    double bmg;
    double ka;
    double kr;
    double in_vc;
    double in_mg;
    double post_vc;
    double post_mg;
    double target;
    double dez;
    double dez_alpha;
};

static void ref_init(struct ref_atsp *r)
{
    r->vfs = 10.0;
    r->rdc = 6.0;
    r->rvc = 25.0;
    r->rmg = 30.0;
    r->amb = 40.0;
    r->span = 100.0 - 40.0;
    r->hard = 100.0 + 10.0;
    r->bvc = exp(-1.0 / (2.0 * 200.0));
    r->bmg = exp(-1.0 / (60.0 * 200.0));
    r->ka = 1.0 - exp(log(0.01) / (500.0 * 0.2));
    r->kr = 1.0 - exp(log(0.01) / (10000.0 * 0.2));
    r->in_vc = r->in_mg = 0.0;
    r->post_vc = r->post_mg = 0.0;
    r->target = 1.0;
    r->dez = 0.0;
    r->dez_alpha = 1.0 - exp(-2.0 * 3.14159265358979323846 * 20.0 / 48000.0);
}

static void test_startup_mute_and_hot_start(void)
{
    struct ntasi_atsp_state st;
    int32_t buf[240 * 2];
    size_t i;

    /* Always-start-hot policy for Windows. */
    assert(ntasi_atsp_init(&st, &k_test_cfg, true) == NTASI_ATSP_OK);
    assert(ntasi_atsp_coil_temp_mdeg(&st, 0u) == 100000);
    assert(ntasi_atsp_gain_milli(&st, 0u) == 100);

    for (i = 0; i < 240u * 2u; i++)
        buf[i] = INT32_MAX / 2;

    /* First 240 frames (5 ms) must be muted by the startup mute. */
    assert(ntasi_atsp_process_i32(&st, buf, buf, 240u) == NTASI_ATSP_OK);
    for (i = 0; i < 240u * 2u; i++)
        assert(buf[i] == 0);
    assert(st.ticks_completed == 1u);
}

static void test_full_scale_limiting_matches_reference(void)
{
    struct ntasi_atsp_state st;
    struct ref_atsp ref;
    int32_t in[240 * 2];
    int32_t out[240 * 2];
    int tick;

    assert(ntasi_atsp_init(&st, &k_test_cfg, false) == NTASI_ATSP_OK);
    ref_init(&ref);

    /* Full-scale 1 kHz sine on both channels (~8.33 W raw -> >100 C unattenuated). */
    for (int f = 0; f < 240; f++) {
        double s = sin(2.0 * 3.14159265358979323846 * 1000.0 * (double)f / 48000.0);
        int32_t v = (int32_t)(s * 2147483000.0);
        in[2 * f] = v;
        in[2 * f + 1] = v;
    }

    /* Run for 5 seconds (1000 ticks of 5 ms). */
    bool started = false;
    for (tick = 0; tick < 1000; tick++) {
        assert(ntasi_atsp_process_i32(&st, in, out, 240u) == NTASI_ATSP_OK);

        double sum_in = 0.0, sum_out = 0.0;
        for (int f = 0; f < 240; f++) {
            double x = (double)in[2 * f] / 2147483648.0;
            double goal = started ? ref.target : 0.0;
            ref.dez += (goal - ref.dez) * ref.dez_alpha;
            double y = x * ref.dez;
            if (y > 1.0) y = 1.0;
            if (y < -1.0) y = -1.0;
            sum_in += x * x;
            sum_out += y * y;
        }
        double p_in = (sum_in / 240.0) * (ref.vfs * ref.vfs) / ref.rdc;
        double p_out = (sum_out / 240.0) * (ref.vfs * ref.vfs) / ref.rdc;
        ref.post_vc = ref.bvc * ref.post_vc + (1.0 - ref.bvc) * (p_out * ref.rvc);
        ref.post_mg = ref.bmg * ref.post_mg + (1.0 - ref.bmg) * (p_out * ref.rmg);
        ref.in_vc = ref.bvc * ref.in_vc + (1.0 - ref.bvc) * (p_in * ref.rvc);
        ref.in_mg = ref.bmg * ref.in_mg + (1.0 - ref.bmg) * (p_in * ref.rmg);

        double ratio = (ref.span - ref.post_mg) / (ref.in_vc + 1.0);
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        double req = sqrt(ratio);
        if (req > ref.target)
            ref.target += (req - ref.target) * ref.kr;
        else if (ref.target > req)
            ref.target += (req - ref.target) * ref.ka;
        if (ref.amb + ref.post_mg + ref.post_vc > ref.hard)
            ref.target = 0.1;
        started = true;
    }

    double fx_temp_c = (double)ntasi_atsp_coil_temp_mdeg(&st, 0u) / 1000.0;
    double ref_temp_c = ref.amb + ref.post_mg + ref.post_vc;
    double fx_gain = (double)ntasi_atsp_gain_milli(&st, 0u) / 1000.0;

    /* Must have engaged significant thermal limiting (< 0.70 linear) and kept
     * the coil safely below hard limit (110 C). */
    assert(fx_gain < 0.70);
    assert(fx_temp_c < 105.0);

    /* Fixed-point must track double-precision reference closely (< 0.1 C and < 0.005 gain). */
    assert(fabs(fx_temp_c - ref_temp_c) < 0.1);
    assert(fabs(fx_gain - ref.target) < 0.005);

    /* Gain link all: Left and Right must match identically. */
    assert(ntasi_atsp_gain_milli(&st, 0u) == ntasi_atsp_gain_milli(&st, 1u));
}

static void test_channel_linking_asymmetric(void)
{
    struct ntasi_atsp_state st;
    int32_t in[240 * 2];
    int32_t out[240 * 2];

    assert(ntasi_atsp_init(&st, &k_test_cfg, false) == NTASI_ATSP_OK);
    for (int f = 0; f < 240; f++) {
        in[2 * f] = INT32_MAX; /* Left hot */
        in[2 * f + 1] = 0;     /* Right silent */
    }
    for (int tick = 0; tick < 400; tick++) {
        assert(ntasi_atsp_process_i32(&st, in, out, 240u) == NTASI_ATSP_OK);
    }

    /* With gain_link_all=true, silent Right must share Left's reduced gain. */
    assert(ntasi_atsp_gain_milli(&st, 0u) < 600);
    assert(ntasi_atsp_gain_milli(&st, 1u) == ntasi_atsp_gain_milli(&st, 0u));
}

static void test_idle_respects_thermal_model(void)
{
    struct ntasi_atsp_state st;
    int32_t in[240 * 2];
    int32_t out[240 * 2];
    int32_t gain_before_idle;
    int32_t gain_after_short_idle;

    assert(ntasi_atsp_init(&st, &k_test_cfg, false) == NTASI_ATSP_OK);
    for (int f = 0; f < 240; f++) {
        in[2 * f] = INT32_MAX;
        in[2 * f + 1] = INT32_MAX;
    }
    /* Heat up the model for 3 seconds. */
    for (int tick = 0; tick < 600; tick++) {
        assert(ntasi_atsp_process_i32(&st, in, out, 240u) == NTASI_ATSP_OK);
    }
    gain_before_idle = ntasi_atsp_gain_milli(&st, 0u);
    assert(gain_before_idle < 600);

    /* A brief 50 ms idle gap while still hot must NOT raise gain above the
     * model's requested gain. */
    ntasi_atsp_idle(&st, 50000u);
    gain_after_short_idle = ntasi_atsp_gain_milli(&st, 0u);
    assert(gain_after_short_idle <= ntasi_fx_to_milli(st.ch[0].request) + 5);
    assert(gain_after_short_idle < 650);
}

int main(void)
{
    test_startup_mute_and_hot_start();
    test_full_scale_limiting_matches_reference();
    test_channel_linking_asymmetric();
    test_idle_respects_thermal_model();
    printf("apple-atsp: ATSP thermal model and fixed-point reference parity passed\n");
    return 0;
}
