/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ATSP_CORE_H
#define NTASI_APPLE_ATSP_CORE_H

/*
 * `atsp` (Audio-only Thermal Speaker Protection) fixed-point core for J313
 * (MacBook Air M1 / T8103), ported from Aurora Silicon's speakerguardd v2
 * (crates/sgv2-core/src/atsp.rs, SPEC-ATSP) into pure Q31.32 integer
 * fixed-point so it can run safely at DISPATCH_LEVEL in the Windows kernel
 * without floating-point/NEON state.
 *
 * No speaker tuning values are compiled into this repository.  Callers must
 * supply the per-channel thermal parameters at run time (for example from
 * owner-provisioned device registry values); without a valid configuration
 * the limiter stays uninitialised and playback is refused.
 *
 * No MMIO, no WDK dependency, zero float/double.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleSpeakerSafetyCore.h"

#define NTASI_ATSP_MAX_CHANNELS 2u
#define NTASI_ATSP_TICK_HZ      200u /* 5 ms controller tick */
#define NTASI_ATSP_WINDOW_48K   240u /* 48000 / 200 */

/* Panic linear gain: 0.1 (-20 dB) in Q31.32. */
#define NTASI_ATSP_PANIC_GAIN_MILLI 100

struct ntasi_atsp_slot_cfg {
    int32_t v_fs_mv;                /* full-scale peak output voltage [mV] */
    int32_t rdc_mohm;               /* nominal voice-coil DC resistance [mohm] */
    int32_t rth_vc_mdeg_per_w;      /* voice-coil thermal resistance [mdegC/W] */
    int32_t tau_vc_ms;              /* voice-coil thermal time constant [ms] */
    int32_t rth_mg_mdeg_per_w;      /* magnet thermal resistance [mdegC/W] */
    int32_t tau_mg_ms;              /* magnet thermal time constant [ms] */
    int32_t ambient_mdeg;           /* assumed ambient temperature [mdegC] */
    int32_t temp_limit_mdeg;        /* soft thermal limit [mdegC] */
    int32_t hard_headroom_mdeg;     /* hard-limit headroom above temp_limit [mdegC] */
    int32_t attack_ms;              /* gain attack time constant [ms] */
    int32_t release_ms;             /* gain release time constant [ms] */
};

struct ntasi_atsp_config {
    uint32_t channels;
    uint32_t sample_rate;
    bool     gain_link_all;
    struct ntasi_atsp_slot_cfg slot[NTASI_ATSP_MAX_CHANNELS];
};

struct ntasi_atsp_nodes {
    ntasi_fx_t vc; /* coil rise over magnet [degC] */
    ntasi_fx_t mg; /* magnet rise over ambient [degC] */
};

struct ntasi_atsp_chan_state {
    /* Precomputed Q31.32 coefficients */
    ntasi_fx_t power_scale; /* V_fs^2 / R_dc [W at full-scale RMS=1] */
    ntasi_fx_t rvc;         /* degC/W */
    ntasi_fx_t rmg;         /* degC/W */
    ntasi_fx_t ambient;     /* degC */
    ntasi_fx_t span;        /* T_limit - T_ambient [degC] */
    ntasi_fx_t hard_limit;  /* T_limit + headroom [degC] */
    ntasi_fx_t bvc;         /* exp(-1 / (tau_vc * 200)) */
    ntasi_fx_t avc;         /* 1 - bvc */
    ntasi_fx_t bmg;         /* exp(-1 / (tau_mg * 200)) */
    ntasi_fx_t amg;         /* 1 - bmg */
    ntasi_fx_t ka;          /* 1 - exp(ln(0.01) / (attack_ms * 0.2)) */
    ntasi_fx_t kr;          /* 1 - exp(ln(0.01) / (release_ms * 0.2)) */

    /* Thermal states (input-referred + post-gain) */
    struct ntasi_atsp_nodes input;
    struct ntasi_atsp_nodes post;

    /* Per-window squared-sample accumulators (Q31.32 sum of x^2) */
    ntasi_fx_t win_in_sum_sq;
    ntasi_fx_t win_out_sum_sq;

    /* Gain control & 20 Hz dezipper */
    ntasi_fx_t request;
    ntasi_fx_t target;
    ntasi_fx_t linked;
    ntasi_fx_t dezipper;
    ntasi_fx_t last_power_w;
    bool       panic_active;
};

struct ntasi_atsp_state {
    uint32_t channels;
    uint32_t sample_rate;
    uint32_t window_frames;
    uint32_t win_pos;
    bool     gain_link_all;
    bool     started;       /* false during the initial 5 ms startup mute */
    bool     initialised;
    ntasi_fx_t dez_alpha;   /* 1 - exp(-2*pi*20 / sample_rate) */
    uint64_t frames_processed;
    uint64_t ticks_completed;
    uint32_t panic_ticks;
    struct ntasi_atsp_chan_state ch[NTASI_ATSP_MAX_CHANNELS];
};

enum ntasi_atsp_status {
    NTASI_ATSP_OK = 0,
    NTASI_ATSP_ERR_ARGUMENT = -1,
    NTASI_ATSP_ERR_CONFIG = -2,
};

/*
 * Initialise an ATSP instance.
 *
 * `assume_hot == true` starts both thermal models at T_limit (coil rise =
 * T_limit - T_ambient) and the gain target at 0.1 (-20 dB), matching Windows'
 * cold-boot-unprovable policy.  `assume_hot == false` starts cold at ambient
 * (for unit tests comparing directly against speakerguardd's atsp.rs).
 */
int ntasi_atsp_init(struct ntasi_atsp_state *st, const struct ntasi_atsp_config *cfg,
                    bool assume_hot);

/*
 * Process `frame_count` interleaved stereo int32_t frames in-place (or from
 * `in` to `out`, which may alias).  Samples are 32-bit signed containers
 * (full scale = 2^31).
 */
int ntasi_atsp_process_i32(struct ntasi_atsp_state *st, const int32_t *in,
                           int32_t *out, size_t frame_count);

/*
 * Advance thermal cooling across an idle gap of `elapsed_us` microseconds
 * with zero input power (conservative exponential decay).
 */
void ntasi_atsp_idle(struct ntasi_atsp_state *st, uint64_t elapsed_us);

/* Telemetry helpers (integer millidegrees C / milli-linear gain). */
int32_t ntasi_atsp_coil_temp_mdeg(const struct ntasi_atsp_state *st, uint32_t ch);
int32_t ntasi_atsp_magnet_temp_mdeg(const struct ntasi_atsp_state *st, uint32_t ch);
int32_t ntasi_atsp_gain_milli(const struct ntasi_atsp_state *st, uint32_t ch);

#endif /* NTASI_APPLE_ATSP_CORE_H */
