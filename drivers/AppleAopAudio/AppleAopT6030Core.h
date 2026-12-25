/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_T6030_CORE_H
#define NTASI_APPLE_AOP_T6030_CORE_H

/*
 * Apple T6030 / J514s AOP internal microphone pure-integer DSP & format
 * converter (host-testable seam: zero WDK headers, zero FPU/NEON).
 *
 * Apple Silicon PDM studio microphones have no hardware preamplifier: the raw
 * 3-channel IEEE-754 float32 stream from AOP 'hpai' sits around -75 dBFS in a
 * quiet room and -40..-30 dBFS on normal desk speech, and the 3 colocated
 * capsules have slight per-capsule sensitivity differences (ch1 ~6 dB louder
 * than ch0).  For 2-channel host capture, this core:
 *   1. Averages all 3 in-phase capsules into a centered mono signal (balancing
 *      L=R and reducing uncorrelated PDM self-noise by ~4.8 dB);
 *   2. Applies a 1st-order ~30 Hz pure-integer DC blocker (removing PDM DC
 *      offset with zero startup pop);
 *   3. Applies configurable Q16 digital preamp gain (default +22 dB = 12.59x,
 *      range 0..36 dB);
 *   4. Applies a smooth hyperbolic soft-knee limiter above -2.5 dBFS when
 *      boosted so loud transients never harsh-clip.
 *
 * For 3-channel float32 capture, channels stay discrete and receive the same
 * pure-integer Q16 gain (bit-exact passthrough when gain_db == 0).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NTASI_T6030_DEFAULT_MIC_GAIN_DB  22u
#define NTASI_T6030_MAX_MIC_GAIN_DB      36u
#define NTASI_T6030_GAIN_Q16_UNITY       65536u

struct ntasi_t6030_mic_dsp {
    uint32_t gain_db;
    uint32_t gain_q16;
    int64_t  dc_acc;     /* Q8 exponential moving average of Q31 mono sample */
    bool     dc_init;
    bool     dc_block;   /* enabled by default when gain_db > 0 */
};

void     ntasi_t6030_mic_dsp_init(struct ntasi_t6030_mic_dsp *dsp, uint32_t gain_db);
uint32_t ntasi_t6030_gain_db_to_q16(uint32_t gain_db);
uint32_t ntasi_t6030_s32_to_f32bits(int32_t sample);
uint32_t ntasi_t6030_scale_f32bits(uint32_t f32_bits, uint32_t gain_q16);
int32_t  ntasi_t6030_soft_limit_s32(int64_t scaled);

/* Convert 3-ch float32 (hpai DMA) to requested host capture format with DSP. */
void ntasi_t6030_convert_hpai_frames(struct ntasi_t6030_mic_dsp *dsp,
                                     const uint32_t *src_3ch_f32,
                                     uint8_t *dst,
                                     size_t frames,
                                     uint32_t dst_channels,
                                     uint32_t dst_bits,
                                     bool dst_is_float);

#ifdef __cplusplus
}
#endif

#endif /* NTASI_APPLE_AOP_T6030_CORE_H */
