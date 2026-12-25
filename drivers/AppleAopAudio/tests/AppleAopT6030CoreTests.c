/* SPDX-License-Identifier: MIT */
/* Host unit tests for AppleAopT6030Core (pure-integer microphone DSP). */

#include "../AppleAopT6030Core.h"
#include "../AppleAopT8152Core.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t float_to_bits(float v)
{
    uint32_t b = 0u;
    memcpy(&b, &v, sizeof(b));
    return b;
}

static float bits_to_float(uint32_t b)
{
    float v = 0.0f;
    memcpy(&v, &b, sizeof(v));
    return v;
}

static void test_gain_table(void)
{
    uint32_t prev = 0u;
    uint32_t db;

    assert(ntasi_t6030_gain_db_to_q16(0u) == 65536u);
    assert(ntasi_t6030_gain_db_to_q16(20u) == 655360u); /* exact 10x */
    assert(ntasi_t6030_gain_db_to_q16(22u) == 825049u); /* ~12.589x */
    assert(ntasi_t6030_gain_db_to_q16(36u) == 4135042u);
    assert(ntasi_t6030_gain_db_to_q16(99u) == 4135042u); /* clamps cleanly */

    for (db = 0u; db <= NTASI_T6030_MAX_MIC_GAIN_DB; db++) {
        uint32_t g = ntasi_t6030_gain_db_to_q16(db);
        double expected = 65536.0 * pow(10.0, (double)db / 20.0);
        double err = fabs((double)g - expected);
        assert(g > prev);
        assert(err <= 1.0);
        prev = g;
    }
}

static void test_s32_to_f32bits(void)
{
    const float probes[] = {
        0.0f, 0.5f, -0.5f, 0.25f, -0.25f, 0.1f, -0.1f,
        0.001f, -0.001f, 0.0001f, -0.0001f, 0.9999f, -0.9999f
    };
    size_t i;

    assert(ntasi_t6030_s32_to_f32bits(0) == 0u);
    assert(ntasi_t6030_s32_to_f32bits(INT32_MIN) == 0xBF800000u);
    assert(ntasi_t6030_s32_to_f32bits(INT32_MAX) == 0x3F800000u);
    assert(ntasi_t6030_s32_to_f32bits(0x40000000) == 0x3F000000u);
    assert(ntasi_t6030_s32_to_f32bits(-0x40000000) == 0xBF000000u);

    for (i = 0u; i < sizeof(probes) / sizeof(probes[0]); i++) {
        int32_t s = ntasi_t8152_f32bits_to_s32(float_to_bits(probes[i]));
        float rt = bits_to_float(ntasi_t6030_s32_to_f32bits(s));
        assert(fabsf(rt - probes[i]) < 1e-6f);
    }
}

static void test_scale_f32bits(void)
{
    uint32_t g10 = ntasi_t6030_gain_db_to_q16(20u); /* 10.0x */
    uint32_t b;

    /* Unity is bit-exact */
    b = float_to_bits(0.012345f);
    assert(ntasi_t6030_scale_f32bits(b, NTASI_T6030_GAIN_Q16_UNITY) == b);

    /* 0.05 * 10 = 0.5 */
    b = ntasi_t6030_scale_f32bits(float_to_bits(0.05f), g10);
    assert(fabsf(bits_to_float(b) - 0.5f) < 1e-6f);

    /* -0.025 * 10 = -0.25 */
    b = ntasi_t6030_scale_f32bits(float_to_bits(-0.025f), g10);
    assert(fabsf(bits_to_float(b) + 0.25f) < 1e-6f);

    /* Saturation to +-1.0f */
    assert(ntasi_t6030_scale_f32bits(float_to_bits(0.2f), g10) == 0x3F800000u);
    assert(ntasi_t6030_scale_f32bits(float_to_bits(-0.2f), g10) == 0xBF800000u);

    /* Zero, NaN, Inf */
    assert(ntasi_t6030_scale_f32bits(0u, g10) == 0u);
    assert(ntasi_t6030_scale_f32bits(0x7FC00000u, g10) == 0u);
    assert(ntasi_t6030_scale_f32bits(0x7F800000u, g10) == 0x3F800000u);
    assert(ntasi_t6030_scale_f32bits(0xFF800000u, g10) == 0xBF800000u);
}

static void test_soft_limiter(void)
{
    int64_t x;
    int32_t prev = INT32_MIN;

    /* Exact linear below 0.75 FS */
    assert(ntasi_t6030_soft_limit_s32(0) == 0);
    assert(ntasi_t6030_soft_limit_s32(0x40000000LL) == 0x40000000);
    assert(ntasi_t6030_soft_limit_s32(-0x40000000LL) == -0x40000000);
    assert(ntasi_t6030_soft_limit_s32(0x60000000LL) == 0x60000000);
    assert(ntasi_t6030_soft_limit_s32(-0x60000000LL) == -0x60000000);

    /* Smooth compression above 0.75 FS, monotonically non-decreasing, never wraps */
    for (x = -0x200000000LL; x <= 0x200000000LL; x += 0x04000000LL) {
        int32_t y = ntasi_t6030_soft_limit_s32(x);
        assert(y >= prev);
        prev = y;
    }

    /* Extreme values clamp cleanly */
    assert(ntasi_t6030_soft_limit_s32((int64_t)100 * (int64_t)INT32_MAX) == INT32_MAX);
    assert(ntasi_t6030_soft_limit_s32(-(int64_t)100 * (int64_t)INT32_MAX) == INT32_MIN);
}

static void test_convert_2ch_and_dc_block(void)
{
    struct ntasi_t6030_mic_dsp dsp;
    uint32_t src[480 * 3];
    int16_t out16[480 * 2];
    int32_t out32[480 * 2];
    uint32_t outf[480 * 2];
    size_t i;

    /* Constant DC bias across all 3 capsules -> zero output immediately (no pop) */
    ntasi_t6030_mic_dsp_init(&dsp, 22u);
    for (i = 0u; i < 480u; i++) {
        src[i * 3u + 0u] = float_to_bits(0.0002f);
        src[i * 3u + 1u] = float_to_bits(0.0002f);
        src[i * 3u + 2u] = float_to_bits(0.0002f);
    }
    ntasi_t6030_convert_hpai_frames(&dsp, src, (uint8_t *)out16, 480u, 2u, 16u, false);
    for (i = 0u; i < 480u; i++) {
        assert(out16[i * 2u + 0u] == 0);
        assert(out16[i * 2u + 1u] == 0);
    }

    /* 1 kHz sine with asymmetric mic gains (0.01, 0.02, 0.015 -> avg 0.015) + DC bias:
     * At +20 dB (10x), peak should land right at ~0.15 FS (centered L == R) in all 2ch formats. */
    for (i = 0u; i < 480u; i++) {
        float s = sinf(2.0f * 3.14159265f * 1000.0f * (float)i / 48000.0f);
        src[i * 3u + 0u] = float_to_bits(0.0001f + 0.010f * s);
        src[i * 3u + 1u] = float_to_bits(0.0002f + 0.020f * s);
        src[i * 3u + 2u] = float_to_bits(0.00015f + 0.015f * s);
    }

    /* 2ch s16 */
    ntasi_t6030_mic_dsp_init(&dsp, 20u);
    ntasi_t6030_convert_hpai_frames(&dsp, src, (uint8_t *)out16, 480u, 2u, 16u, false);
    {
        int peak = 0;
        for (i = 0u; i < 480u; i++) {
            int v = out16[i * 2u + 0u];
            assert(out16[i * 2u + 0u] == out16[i * 2u + 1u]); /* L == R centered */
            if (v < 0) v = -v;
            if (v > peak) peak = v;
        }
        /* Expected peak: 0.15 * 32768 = 4915 */
        assert(peak >= 4800 && peak <= 5050);
    }

    /* 2ch s32 */
    ntasi_t6030_mic_dsp_init(&dsp, 20u);
    ntasi_t6030_convert_hpai_frames(&dsp, src, (uint8_t *)out32, 480u, 2u, 32u, false);
    for (i = 0u; i < 480u; i++) {
        assert(out32[i * 2u + 0u] == out32[i * 2u + 1u]);
    }

    /* 2ch f32 */
    ntasi_t6030_mic_dsp_init(&dsp, 20u);
    ntasi_t6030_convert_hpai_frames(&dsp, src, (uint8_t *)outf, 480u, 2u, 32u, true);
    {
        float peak = 0.0f;
        for (i = 0u; i < 480u; i++) {
            float v = bits_to_float(outf[i * 2u + 0u]);
            assert(outf[i * 2u + 0u] == outf[i * 2u + 1u]);
            if (fabsf(v) > peak) peak = fabsf(v);
        }
        assert(peak > 0.145f && peak < 0.155f);
    }
}

static void test_convert_3ch_discrete(void)
{
    struct ntasi_t6030_mic_dsp dsp;
    uint32_t src[3] = {
        float_to_bits(0.01f),
        float_to_bits(-0.02f),
        float_to_bits(0.03f)
    };
    uint32_t out[3] = { 0u, 0u, 0u };

    /* 0 dB -> bit-exact passthrough */
    ntasi_t6030_mic_dsp_init(&dsp, 0u);
    ntasi_t6030_convert_hpai_frames(&dsp, src, (uint8_t *)out, 1u, 3u, 32u, true);
    assert(out[0] == src[0] && out[1] == src[1] && out[2] == src[2]);

    /* +20 dB -> discrete 10x per channel */
    ntasi_t6030_mic_dsp_init(&dsp, 20u);
    ntasi_t6030_convert_hpai_frames(&dsp, src, (uint8_t *)out, 1u, 3u, 32u, true);
    assert(fabsf(bits_to_float(out[0]) - 0.10f) < 1e-5f);
    assert(fabsf(bits_to_float(out[1]) + 0.20f) < 1e-5f);
    assert(fabsf(bits_to_float(out[2]) - 0.30f) < 1e-5f);
}

int main(void)
{
    test_gain_table();
    test_s32_to_f32bits();
    test_scale_f32bits();
    test_soft_limiter();
    test_convert_2ch_and_dc_block();
    test_convert_3ch_discrete();
    printf("AppleAopT6030CoreTests: all tests passed\n");
    return 0;
}
