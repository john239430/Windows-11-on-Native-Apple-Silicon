/* SPDX-License-Identifier: MIT */
/*
 * Apple T6030 / J514s AOP internal microphone pure-integer DSP & converter.
 *
 * Host-testable seam: no WDK headers, no floating-point or NEON instructions.
 */

#include "AppleAopT6030Core.h"
#include "AppleAopT8152Core.h"

#include <string.h>

/* Exact round(65536 * 10^(db / 20)) for 0..36 dB in 1 dB steps. */
static const uint32_t g_t6030_gain_q16_table[NTASI_T6030_MAX_MIC_GAIN_DB + 1u] = {
    65536u,   73533u,   82505u,   92572u,   103868u,  116541u,
    130762u,  146717u,  164619u,  184706u,  207243u,  232531u,
    260904u,  292739u,  328458u,  368536u,  413504u,  463959u,
    520571u,  584090u,  655360u,  735326u,  825049u,  925721u,
    1038676u, 1165413u, 1307615u, 1467168u, 1646190u, 1847055u,
    2072430u, 2325305u, 2609035u, 2927386u, 3284581u, 3685360u,
    4135042u,
};

uint32_t ntasi_t6030_gain_db_to_q16(uint32_t gain_db)
{
    if (gain_db > NTASI_T6030_MAX_MIC_GAIN_DB)
        gain_db = NTASI_T6030_MAX_MIC_GAIN_DB;
    return g_t6030_gain_q16_table[gain_db];
}

void ntasi_t6030_mic_dsp_init(struct ntasi_t6030_mic_dsp *dsp, uint32_t gain_db)
{
    if (dsp == NULL)
        return;
    if (gain_db > NTASI_T6030_MAX_MIC_GAIN_DB)
        gain_db = NTASI_T6030_MAX_MIC_GAIN_DB;
    dsp->gain_db = gain_db;
    dsp->gain_q16 = g_t6030_gain_q16_table[gain_db];
    dsp->dc_acc = 0;
    dsp->dc_init = false;
    dsp->dc_block = (gain_db > 0u);
}

uint32_t ntasi_t6030_s32_to_f32bits(int32_t sample)
{
    uint32_t sign;
    uint32_t mag;
    uint32_t tmp;
    uint32_t msb;
    uint32_t exp;
    uint32_t mant;

    if (sample == 0)
        return 0u;
    if (sample == INT32_MIN)
        return 0xBF800000u; /* -1.0f exact */

    if (sample < 0) {
        sign = 0x80000000u;
        mag = (uint32_t)(-sample);
    } else {
        sign = 0u;
        mag = (uint32_t)sample;
    }

    /* Locate MSB of mag (1 <= mag <= 0x7FFFFFFF -> msb in 0..30). */
    msb = 0u;
    tmp = mag;
    if ((tmp & 0xFFFF0000u) != 0u) { tmp >>= 16; msb += 16u; }
    if ((tmp & 0x0000FF00u) != 0u) { tmp >>= 8;  msb += 8u;  }
    if ((tmp & 0x000000F0u) != 0u) { tmp >>= 4;  msb += 4u;  }
    if ((tmp & 0x0000000Cu) != 0u) { tmp >>= 2;  msb += 2u;  }
    if ((tmp & 0x00000002u) != 0u) { msb += 1u; }

    /* Value = mag * 2^-31 = (mag / 2^msb) * 2^(msb - 31). */
    exp = 96u + msb;
    if (msb > 23u) {
        uint32_t sh = msb - 23u;
        mant = (mag + (1u << (sh - 1u))) >> sh;
        if (mant >= 0x01000000u) {
            mant >>= 1;
            exp++;
        }
        if (exp >= 127u)
            return sign | 0x3F800000u; /* clamp to +-1.0f */
    } else {
        mant = mag << (23u - msb);
    }

    return sign | (exp << 23) | (mant & 0x7FFFFFu);
}

uint32_t ntasi_t6030_scale_f32bits(uint32_t f32_bits, uint32_t gain_q16)
{
    uint32_t sign = f32_bits & 0x80000000u;
    uint32_t exp_raw = (f32_bits >> 23) & 0xFFu;
    uint32_t frac = f32_bits & 0x7FFFFFu;
    uint64_t mant;
    uint64_t tmp;
    int32_t exp;
    uint32_t msb;

    if (gain_q16 == NTASI_T6030_GAIN_Q16_UNITY)
        return f32_bits;
    if (exp_raw == 0u || gain_q16 == 0u)
        return 0u;
    if (exp_raw == 0xFFu)
        return (frac != 0u) ? 0u : (sign | 0x3F800000u);

    /* mant is in [2^23 .. (2^24 - 1) * gain_q16]; clamp gain_q16 <= 2^23 so
     * product stays well within uint64_t. */
    if (gain_q16 > 0x00800000u)
        gain_q16 = 0x00800000u;

    mant = (uint64_t)(0x00800000u | frac) * (uint64_t)gain_q16;
    exp = (int32_t)exp_raw - 16;

    /* Find MSB of mant (always >= 23). */
    msb = 23u;
    tmp = mant >> 23;
    if ((tmp & 0xFFFFFFFF00000000ULL) != 0ULL) { tmp >>= 32; msb += 32u; }
    if ((tmp & 0x00000000FFFF0000ULL) != 0ULL) { tmp >>= 16; msb += 16u; }
    if ((tmp & 0x000000000000FF00ULL) != 0ULL) { tmp >>= 8;  msb += 8u;  }
    if ((tmp & 0x00000000000000F0ULL) != 0ULL) { tmp >>= 4;  msb += 4u;  }
    if ((tmp & 0x000000000000000CULL) != 0ULL) { tmp >>= 2;  msb += 2u;  }
    if ((tmp & 0x0000000000000002ULL) != 0ULL) { msb += 1u; }

    if (msb > 23u) {
        uint32_t sh = msb - 23u;
        mant = (mant + (1ULL << (sh - 1u))) >> sh;
        exp += (int32_t)sh;
        if (mant >= (1ULL << 24)) {
            mant >>= 1;
            exp++;
        }
    }

    if (exp >= 127)
        return sign | 0x3F800000u; /* saturate to +-1.0f */
    if (exp <= 0)
        return 0u;

    return sign | ((uint32_t)exp << 23) | ((uint32_t)mant & 0x7FFFFFu);
}

int32_t ntasi_t6030_soft_limit_s32(int64_t scaled)
{
    /* Linear below 0.75 FS (-2.5 dBFS); C1-smooth hyperbolic knee
     *   y = T + (H * excess) / (H + excess)
     * asymptotically approaching INT32_MAX above 0.75 FS. */
    const uint64_t thresh = 0x60000000ULL;
    const uint64_t head   = 0x1FFFFFFFULL; /* 0x7FFFFFFF - 0x60000000 */
    bool neg = (scaled < 0);
    uint64_t mag;
    uint64_t excess;
    uint64_t out_mag;

    if (scaled <= -(int64_t)0x0000010000000000LL)
        return INT32_MIN;
    if (scaled >= (int64_t)0x0000010000000000LL)
        return INT32_MAX;

    mag = neg ? (uint64_t)(-scaled) : (uint64_t)scaled;
    if (mag <= thresh)
        return (int32_t)scaled;

    excess = mag - thresh;
    if (excess >= (1ULL << 34))
        return neg ? INT32_MIN : INT32_MAX;

    out_mag = thresh + (excess * head) / (excess + head);
    return neg ? -(int32_t)out_mag : (int32_t)out_mag;
}

static int32_t t6030_process_mono_frame(struct ntasi_t6030_mic_dsp *dsp,
                                        const uint32_t src_frame[3])
{
    int64_t s0 = (int64_t)ntasi_t8152_f32bits_to_s32(src_frame[0]);
    int64_t s1 = (int64_t)ntasi_t8152_f32bits_to_s32(src_frame[1]);
    int64_t s2 = (int64_t)ntasi_t8152_f32bits_to_s32(src_frame[2]);
    int64_t mono = (s0 + s1 + s2) / 3;
    int64_t scaled;

    if (dsp->dc_block) {
        int64_t dc;
        if (!dsp->dc_init) {
            dsp->dc_acc = mono * 256;
            dsp->dc_init = true;
        }
        dc = dsp->dc_acc / 256;
        dsp->dc_acc += mono - dc;
        mono -= dsp->dc_acc / 256;
    }

    if (dsp->gain_q16 == NTASI_T6030_GAIN_Q16_UNITY) {
        if (mono > (int64_t)INT32_MAX)
            return INT32_MAX;
        if (mono < (int64_t)INT32_MIN)
            return INT32_MIN;
        return (int32_t)mono;
    }

    scaled = (mono * (int64_t)dsp->gain_q16) / 65536;
    return ntasi_t6030_soft_limit_s32(scaled);
}

void ntasi_t6030_convert_hpai_frames(struct ntasi_t6030_mic_dsp *dsp,
                                     const uint32_t *src_3ch_f32,
                                     uint8_t *dst,
                                     size_t frames,
                                     uint32_t dst_channels,
                                     uint32_t dst_bits,
                                     bool dst_is_float)
{
    struct ntasi_t6030_mic_dsp fallback;
    size_t f;

    if (src_3ch_f32 == NULL || dst == NULL || frames == 0u)
        return;

    if (dsp == NULL) {
        ntasi_t6030_mic_dsp_init(&fallback, NTASI_T6030_DEFAULT_MIC_GAIN_DB);
        dsp = &fallback;
    }

    if (dst_channels == 3u && dst_bits == 32u && dst_is_float) {
        uint32_t *out = (uint32_t *)dst;
        if (dsp->gain_q16 == NTASI_T6030_GAIN_Q16_UNITY) {
            memcpy(dst, src_3ch_f32, frames * 3u * sizeof(uint32_t));
            return;
        }
        for (f = 0u; f < frames; f++) {
            out[f * 3u + 0u] = ntasi_t6030_scale_f32bits(src_3ch_f32[f * 3u + 0u], dsp->gain_q16);
            out[f * 3u + 1u] = ntasi_t6030_scale_f32bits(src_3ch_f32[f * 3u + 1u], dsp->gain_q16);
            out[f * 3u + 2u] = ntasi_t6030_scale_f32bits(src_3ch_f32[f * 3u + 2u], dsp->gain_q16);
        }
        return;
    }

    if (dst_channels == 2u && dst_bits == 32u && dst_is_float) {
        uint32_t *out = (uint32_t *)dst;
        for (f = 0u; f < frames; f++) {
            int32_t s32 = t6030_process_mono_frame(dsp, &src_3ch_f32[f * 3u]);
            uint32_t bits = ntasi_t6030_s32_to_f32bits(s32);
            out[f * 2u + 0u] = bits;
            out[f * 2u + 1u] = bits;
        }
        return;
    }

    if (dst_channels == 2u && dst_bits == 32u && !dst_is_float) {
        int32_t *out = (int32_t *)dst;
        for (f = 0u; f < frames; f++) {
            int32_t s32 = t6030_process_mono_frame(dsp, &src_3ch_f32[f * 3u]);
            out[f * 2u + 0u] = s32;
            out[f * 2u + 1u] = s32;
        }
        return;
    }

    if (dst_channels == 2u && dst_bits == 16u && !dst_is_float) {
        int16_t *out = (int16_t *)dst;
        for (f = 0u; f < frames; f++) {
            int32_t s32 = t6030_process_mono_frame(dsp, &src_3ch_f32[f * 3u]);
            int32_t rounded = (s32 <= (INT32_MAX - 0x8000)) ? (s32 + 0x8000) : INT32_MAX;
            int16_t s16 = (int16_t)(rounded >> 16);
            out[f * 2u + 0u] = s16;
            out[f * 2u + 1u] = s16;
        }
    }
}
