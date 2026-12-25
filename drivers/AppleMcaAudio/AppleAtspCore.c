/* SPDX-License-Identifier: MIT */
#include "AppleAtspCore.h"

#include <limits.h>
#include <string.h>

/*
 * Tuning configurations are supplied at run time by the caller (e.g. from
 * owner-provisioned device registry values); no factory tuning numbers are
 * compiled into this module.
 */

/* Q31.32 constants: ln(2), ln(100) = -ln(0.01), 2*pi*20 */
#define NTASI_ATSP_LN2_FX          ((ntasi_fx_t)2977044472LL)  /* 0.6931471806 */
#define NTASI_ATSP_LN100_FX        ((ntasi_fx_t)19779055264LL) /* 4.6051701860 */
#define NTASI_ATSP_TWO_PI_20_FX    ((ntasi_fx_t)539733638690LL)/* 125.66370614 */

/*
 * Integer square root for non-negative Q31.32 values in [0, 1] (or any
 * non-negative Q31.32 value).  Computes floor(sqrt(x * 2^32)) via a 64-bit
 * Newton iteration on the shifted radicand.
 */
static ntasi_fx_t atsp_fx_sqrt(ntasi_fx_t x)
{
    uint64_t hi;
    uint64_t lo;
    uint64_t root = 0;
    uint64_t rem = 0;
    int i;

    if (x <= 0)
        return 0;

    /*
     * Compute floor(sqrt((uint64_t)x << 32)) using restoring bit-by-bit
     * square root on the 96-bit value (hi:lo) = x << 32:
     *   top 64 bits = (uint64_t)x >> 32 (up to 31 bits),
     *   mid/low 64 bits = (uint64_t)x << 32.
     * Exact to 1 LSB of Q31.32, zero overflow, zero compiler intrinsics.
     */
    hi = (uint64_t)x >> 32;
    lo = (uint64_t)x << 32;

    /* Process 48 bit-pairs (96 bits -> 48-bit root, fits in int64_t). */
    for (i = 47; i >= 0; i--) {
        uint64_t pair;
        uint64_t trial;

        if (i >= 32) {
            pair = (hi >> ((i - 32) * 2)) & 3u;
        } else {
            pair = (lo >> (i * 2)) & 3u;
        }
        rem = (rem << 2) | pair;
        trial = (root << 2) | 1u;
        root <<= 1;
        if (rem >= trial) {
            rem -= trial;
            root |= 1u;
        }
    }

    return (ntasi_fx_t)root;
}

/*
 * Compute exp(-x) in Q31.32 for x >= 0.
 * Range reduction: x = k * ln(2) + r, with 0 <= r < ln(2),
 * then exp(-r) via 8-term alternating Taylor series, then >> k.
 */
static ntasi_fx_t atsp_fx_exp_neg(ntasi_fx_t x)
{
    uint32_t k = 0;
    ntasi_fx_t r;
    ntasi_fx_t term;
    ntasi_fx_t sum;
    int n;

    if (x <= 0)
        return NTASI_FX_ONE;
    if (x >= (ntasi_fx_t)32 * NTASI_ATSP_LN2_FX)
        return 0;

    r = x;
    while (r >= NTASI_ATSP_LN2_FX) {
        r -= NTASI_ATSP_LN2_FX;
        k++;
    }

    sum = NTASI_FX_ONE;
    term = NTASI_FX_ONE;
    for (n = 1; n <= 10; n++) {
        term = ntasi_fx_div(ntasi_fx_mul(term, r), ntasi_fx_from_int(n));
        if ((n & 1) != 0)
            sum -= term;
        else
            sum += term;
        if (term == 0)
            break;
    }

    if (sum < 0)
        sum = 0;
    return (k >= 63u) ? 0 : (sum >> k);
}

static void atsp_nodes_step(struct ntasi_atsp_nodes *n,
                            const struct ntasi_atsp_chan_state *c,
                            ntasi_fx_t power_w)
{
    ntasi_fx_t pvc = ntasi_fx_mul(power_w, c->rvc);
    ntasi_fx_t pmg = ntasi_fx_mul(power_w, c->rmg);

    n->vc = ntasi_fx_mul(c->bvc, n->vc) + ntasi_fx_mul(c->avc, pvc);
    n->mg = ntasi_fx_mul(c->bmg, n->mg) + ntasi_fx_mul(c->amg, pmg);
}

static ntasi_fx_t atsp_chan_temp(const struct ntasi_atsp_chan_state *c,
                                 const struct ntasi_atsp_nodes *n)
{
    return c->ambient + n->mg + n->vc;
}

/* Convert a signed 32-bit PCM sample into Q31.32 in [-1.0, +1.0). */
static ntasi_fx_t atsp_sample_to_fx(int32_t s)
{
    /* s / 2^31 * 2^32 == (int64_t)s << 1 */
    return (ntasi_fx_t)s * 2;
}

/* Convert Q31.32 in [-1.0, +1.0] back to saturated int32_t. */
static int32_t atsp_fx_to_sample(ntasi_fx_t v)
{
    ntasi_fx_t scaled;

    if (v >= NTASI_FX_ONE)
        return INT32_MAX;
    if (v <= -NTASI_FX_ONE)
        return INT32_MIN;

    /* Round toward zero: v >> 1 fits strictly in int32_t. */
    scaled = v / 2;
    if (scaled > INT32_MAX)
        return INT32_MAX;
    if (scaled < INT32_MIN)
        return INT32_MIN;
    return (int32_t)scaled;
}

static void atsp_tick(struct ntasi_atsp_state *st)
{
    ntasi_fx_t panic_gain = ntasi_fx_from_milli(NTASI_ATSP_PANIC_GAIN_MILLI);
    ntasi_fx_t inv_n = ntasi_fx_div(NTASI_FX_ONE, ntasi_fx_from_int(st->window_frames));
    ntasi_fx_t min_gain = NTASI_FX_ONE;
    uint32_t c;

    for (c = 0; c < st->channels; c++) {
        struct ntasi_atsp_chan_state *ch = &st->ch[c];
        ntasi_fx_t ms_in = ntasi_fx_mul(ch->win_in_sum_sq, inv_n);
        ntasi_fx_t ms_out = ntasi_fx_mul(ch->win_out_sum_sq, inv_n);
        ntasi_fx_t p_in = ntasi_fx_mul(ms_in, ch->power_scale);
        ntasi_fx_t p_out = ntasi_fx_mul(ms_out, ch->power_scale);
        ntasi_fx_t num;
        ntasi_fx_t den;
        ntasi_fx_t ratio;
        ntasi_fx_t req;
        ntasi_fx_t g;
        ntasi_fx_t t_post;

        ch->win_in_sum_sq = 0;
        ch->win_out_sum_sq = 0;

        /* Step post-gain model on the just-completed output window, and
         * input-referred model on the just-completed input window. */
        ch->last_power_w = p_out;
        atsp_nodes_step(&ch->post, ch, p_out);
        atsp_nodes_step(&ch->input, ch, p_in);

        /*
         * SPEC-ATSP 11.2 target law:
         *   ratio = clamp(((T_lim - T_amb) - theta_mg_post) / (theta_vc_in + 1), 0, 1)
         *   g_req = sqrt(ratio)
         */
        num = ch->span - ch->post.mg;
        den = ch->input.vc + NTASI_FX_ONE;
        if (num <= 0 || den <= 0) {
            ratio = 0;
        } else {
            ratio = ntasi_fx_div(num, den);
            if (ratio > NTASI_FX_ONE)
                ratio = NTASI_FX_ONE;
            if (ratio < 0)
                ratio = 0;
        }
        req = atsp_fx_sqrt(ratio);
        ch->request = req;

        /* Attack / release smoother toward req. */
        g = ch->target;
        if (req > g) {
            g += ntasi_fx_mul(req - g, ch->kr);
        } else if (g > req) {
            g += ntasi_fx_mul(req - g, ch->ka);
        }

        /* Hard limit panic: strictly above T_lim + headroom -> 0.1 (-20 dB). */
        t_post = atsp_chan_temp(ch, &ch->post);
        if (t_post > ch->hard_limit) {
            g = panic_gain;
            ch->panic_active = true;
            st->panic_ticks++;
        } else {
            ch->panic_active = false;
        }

        if (g < 0)
            g = 0;
        if (g > NTASI_FX_ONE)
            g = NTASI_FX_ONE;

        ch->target = g;
        if (g < min_gain)
            min_gain = g;
    }

    for (c = 0; c < st->channels; c++) {
        st->ch[c].linked = st->gain_link_all ? min_gain : st->ch[c].target;
    }

    st->started = true;
    st->ticks_completed++;
}

int ntasi_atsp_init(struct ntasi_atsp_state *st, const struct ntasi_atsp_config *cfg,
                    bool assume_hot)
{
    uint32_t c;
    ntasi_fx_t dez_x;

    if (st == NULL || cfg == NULL)
        return NTASI_ATSP_ERR_ARGUMENT;
    if (cfg->channels == 0u || cfg->channels > NTASI_ATSP_MAX_CHANNELS)
        return NTASI_ATSP_ERR_CONFIG;
    if (cfg->sample_rate < 8000u || cfg->sample_rate > 384000u)
        return NTASI_ATSP_ERR_CONFIG;

    memset(st, 0, sizeof(*st));
    st->channels = cfg->channels;
    st->sample_rate = cfg->sample_rate;
    st->window_frames = (cfg->sample_rate + (NTASI_ATSP_TICK_HZ / 2u)) /
                        NTASI_ATSP_TICK_HZ;
    if (st->window_frames == 0u)
        st->window_frames = 1u;
    st->gain_link_all = cfg->gain_link_all;

    /* 20 Hz dezipper alpha = 1 - exp(-2*pi*20 / fs). */
    dez_x = ntasi_fx_div(NTASI_ATSP_TWO_PI_20_FX, ntasi_fx_from_int(cfg->sample_rate));
    st->dez_alpha = NTASI_FX_ONE - atsp_fx_exp_neg(dez_x);

    for (c = 0; c < cfg->channels; c++) {
        const struct ntasi_atsp_slot_cfg *sc = &cfg->slot[c];
        struct ntasi_atsp_chan_state *ch = &st->ch[c];
        ntasi_fx_t vfs;
        ntasi_fx_t rdc;
        ntasi_fx_t tlim;
        ntasi_fx_t headroom;
        ntasi_fx_t x_vc;
        ntasi_fx_t x_mg;
        ntasi_fx_t x_att;
        ntasi_fx_t x_rel;

        if (sc->v_fs_mv <= 0 || sc->rdc_mohm <= 0 || sc->rth_vc_mdeg_per_w <= 0 ||
            sc->tau_vc_ms <= 0 || sc->rth_mg_mdeg_per_w < 0 || sc->tau_mg_ms <= 0 ||
            sc->attack_ms <= 0 || sc->release_ms <= 0 ||
            sc->temp_limit_mdeg <= sc->ambient_mdeg) {
            return NTASI_ATSP_ERR_CONFIG;
        }

        vfs = ntasi_fx_from_milli(sc->v_fs_mv);
        rdc = ntasi_fx_from_milli(sc->rdc_mohm);
        ch->power_scale = ntasi_fx_div(ntasi_fx_mul(vfs, vfs), rdc);
        ch->rvc = ntasi_fx_from_milli(sc->rth_vc_mdeg_per_w);
        ch->rmg = ntasi_fx_from_milli(sc->rth_mg_mdeg_per_w);
        ch->ambient = ntasi_fx_from_milli(sc->ambient_mdeg);
        tlim = ntasi_fx_from_milli(sc->temp_limit_mdeg);
        headroom = ntasi_fx_from_milli(sc->hard_headroom_mdeg);
        ch->span = tlim - ch->ambient;
        ch->hard_limit = tlim + headroom;

        /*
         * b = exp(-1 / (tau_s * 200)) = exp(-5 / tau_ms)
         * k = 1 - exp(ln(0.01) / (t_ms * 0.2)) = 1 - exp(-5 * ln(100) / t_ms)
         */
        x_vc = ntasi_fx_div(ntasi_fx_from_int(5), ntasi_fx_from_int(sc->tau_vc_ms));
        x_mg = ntasi_fx_div(ntasi_fx_from_int(5), ntasi_fx_from_int(sc->tau_mg_ms));
        ch->bvc = atsp_fx_exp_neg(x_vc);
        ch->avc = NTASI_FX_ONE - ch->bvc;
        ch->bmg = atsp_fx_exp_neg(x_mg);
        ch->amg = NTASI_FX_ONE - ch->bmg;

        x_att = ntasi_fx_div(ntasi_fx_mul(ntasi_fx_from_int(5), NTASI_ATSP_LN100_FX),
                             ntasi_fx_from_int(sc->attack_ms));
        x_rel = ntasi_fx_div(ntasi_fx_mul(ntasi_fx_from_int(5), NTASI_ATSP_LN100_FX),
                             ntasi_fx_from_int(sc->release_ms));
        ch->ka = NTASI_FX_ONE - atsp_fx_exp_neg(x_att);
        ch->kr = NTASI_FX_ONE - atsp_fx_exp_neg(x_rel);

        if (assume_hot) {
            /* Conservative cold-boot-unprovable startup: assume coil is at
             * T_limit and start attenuated at -20 dB until cooled. */
            ch->input.vc = ch->span;
            ch->post.vc = ch->span;
            ch->request = ntasi_fx_from_milli(NTASI_ATSP_PANIC_GAIN_MILLI);
            ch->target = ch->request;
            ch->linked = ch->request;
            ch->dezipper = 0;
        } else {
            ch->request = NTASI_FX_ONE;
            ch->target = NTASI_FX_ONE;
            ch->linked = NTASI_FX_ONE;
            ch->dezipper = 0;
        }
    }

    st->initialised = true;
    return NTASI_ATSP_OK;
}

int ntasi_atsp_process_i32(struct ntasi_atsp_state *st, const int32_t *in,
                           int32_t *out, size_t frame_count)
{
    size_t f;
    uint32_t c;

    if (st == NULL || !st->initialised || in == NULL || out == NULL)
        return NTASI_ATSP_ERR_ARGUMENT;

    for (f = 0; f < frame_count; f++) {
        for (c = 0; c < st->channels; c++) {
            struct ntasi_atsp_chan_state *ch = &st->ch[c];
            size_t idx = f * st->channels + c;
            ntasi_fx_t x = atsp_sample_to_fx(in[idx]);
            ntasi_fx_t goal = st->started ? ch->linked : 0;
            ntasi_fx_t y;

            /* 1-pole 20 Hz dezipper: monotone, no overshoot above unity. */
            ch->dezipper += ntasi_fx_mul(goal - ch->dezipper, st->dez_alpha);
            y = ntasi_fx_mul(x, ch->dezipper);
            if (y > NTASI_FX_ONE)
                y = NTASI_FX_ONE;
            else if (y < -NTASI_FX_ONE)
                y = -NTASI_FX_ONE;

            ch->win_in_sum_sq += ntasi_fx_mul(x, x);
            ch->win_out_sum_sq += ntasi_fx_mul(y, y);
            out[idx] = atsp_fx_to_sample(y);
        }

        st->win_pos++;
        st->frames_processed++;
        if (st->win_pos >= st->window_frames) {
            st->win_pos = 0u;
            atsp_tick(st);
        }
    }

    return NTASI_ATSP_OK;
}

void ntasi_atsp_idle(struct ntasi_atsp_state *st, uint64_t elapsed_us)
{
    ntasi_fx_t panic_gain = ntasi_fx_from_milli(NTASI_ATSP_PANIC_GAIN_MILLI);
    uint64_t ticks;
    uint32_t c;

    if (st == NULL || !st->initialised || elapsed_us == 0u)
        return;

    /* Number of 5 ms ticks (5000 us each), capped to avoid long loops. */
    ticks = elapsed_us / 5000u;
    if (ticks == 0u)
        return;
    if (ticks > 60000u)
        ticks = 60000u; /* 5 minutes */

    for (uint64_t t = 0; t < ticks; t++) {
        ntasi_fx_t min_gain = NTASI_FX_ONE;

        for (c = 0; c < st->channels; c++) {
            struct ntasi_atsp_chan_state *ch = &st->ch[c];
            ntasi_fx_t num;
            ntasi_fx_t den;
            ntasi_fx_t ratio;
            ntasi_fx_t req;
            ntasi_fx_t g;
            ntasi_fx_t t_post;

            atsp_nodes_step(&ch->input, ch, 0);
            atsp_nodes_step(&ch->post, ch, 0);

            /* Recompute the requested gain from the cooled thermal state so
             * idle periods never raise gain above what the model permits. */
            num = ch->span - ch->post.mg;
            den = ch->input.vc + NTASI_FX_ONE;
            if (num <= 0 || den <= 0) {
                ratio = 0;
            } else {
                ratio = ntasi_fx_div(num, den);
                if (ratio > NTASI_FX_ONE)
                    ratio = NTASI_FX_ONE;
                if (ratio < 0)
                    ratio = 0;
            }
            req = atsp_fx_sqrt(ratio);
            ch->request = req;

            g = ch->target;
            if (req > g) {
                g += ntasi_fx_mul(req - g, ch->kr);
            } else if (g > req) {
                g += ntasi_fx_mul(req - g, ch->ka);
            }

            t_post = atsp_chan_temp(ch, &ch->post);
            if (t_post > ch->hard_limit) {
                g = panic_gain;
                ch->panic_active = true;
            } else {
                ch->panic_active = false;
            }

            if (g < 0)
                g = 0;
            if (g > NTASI_FX_ONE)
                g = NTASI_FX_ONE;

            ch->target = g;
            if (g < min_gain)
                min_gain = g;
        }

        for (c = 0; c < st->channels; c++) {
            st->ch[c].linked = st->gain_link_all ? min_gain : st->ch[c].target;
        }
    }
}

int32_t ntasi_atsp_coil_temp_mdeg(const struct ntasi_atsp_state *st, uint32_t ch)
{
    if (st == NULL || !st->initialised || ch >= st->channels)
        return 0;
    return (int32_t)ntasi_fx_to_milli(atsp_chan_temp(&st->ch[ch], &st->ch[ch].post));
}

int32_t ntasi_atsp_magnet_temp_mdeg(const struct ntasi_atsp_state *st, uint32_t ch)
{
    if (st == NULL || !st->initialised || ch >= st->channels)
        return 0;
    return (int32_t)ntasi_fx_to_milli(st->ch[ch].ambient + st->ch[ch].post.mg);
}

int32_t ntasi_atsp_gain_milli(const struct ntasi_atsp_state *st, uint32_t ch)
{
    if (st == NULL || !st->initialised || ch >= st->channels)
        return 0;
    return (int32_t)ntasi_fx_to_milli(st->ch[ch].linked);
}
