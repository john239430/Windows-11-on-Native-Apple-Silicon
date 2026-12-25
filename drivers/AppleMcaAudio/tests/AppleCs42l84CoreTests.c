/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleCs42l84Core.
 *
 * The most important tests here are the ones that fail if somebody adds an
 * output path: this codec drives the headphone jack, the whole driver is
 * capture-only, and a DAC that can be unmuted is a DAC that will be.
 */

#include <stdio.h>
#include <string.h>

#include "../AppleCs42l84Core.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                    \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            failures++;                                                                   \
        }                                                                                 \
    } while (0)

static const struct ntasi_cs42l84_write *find_write(
    const struct ntasi_cs42l84_write *script, size_t count, uint16_t reg)
{
    size_t i;

    for (i = 0; i < count; i++) {
        if (script[i].reg == reg) {
            return &script[i];
        }
    }
    return NULL;
}

static size_t index_of(const struct ntasi_cs42l84_write *script, size_t count,
                       uint16_t reg)
{
    size_t i;

    for (i = 0; i < count; i++) {
        if (script[i].reg == reg) {
            return i;
        }
    }
    return (size_t)-1;
}

/* ------------------------------------------------------------- identity -- */

static void test_devid_decode(void)
{
    /* Cirrus packs the id as (b0 << 12) | (b1 << 4) | (b2 >> 4). */
    const uint8_t good[3] = { 0x42u, 0xA8u, 0x40u };
    const uint8_t wrong[3] = { 0x42u, 0xA8u, 0x50u };

    check(ntasi_cs42l84_decode_devid(good) == NTASI_CS42L84_CHIP_ID);
    check(ntasi_cs42l84_decode_devid(good) == 0x42a84u);
    /* The low nibble of the third byte is revision, not identity, but the
     * high nibble is: a different high nibble is a different part. */
    check(ntasi_cs42l84_decode_devid(wrong) != NTASI_CS42L84_CHIP_ID);
    check(ntasi_cs42l84_decode_devid(NULL) == 0u);
}

static void test_i2c_address_is_the_adt_value(void)
{
    /* Live ADT: 0x4b on i2c2, "audio-control,cs42l84". */
    check(NTASI_CS42L84_I2C_ADDRESS == 0x4bu);
}

/* ------------------------------------------------------------- clocking -- */

static void test_pll_table_covers_the_jack_bclks(void)
{
    const struct ntasi_cs42l84_pll_params *p = NULL;
    uint32_t rates[4] = { 44100u, 48000u, 88200u, 96000u };
    size_t i;

    /*
     * The jack frontend runs at bclk_ratio 64 (macaudio's "Primary" FE), so
     * every rate the ADT advertises must have a row at rate * 64.
     */
    for (i = 0; i < 4; i++) {
        check(ntasi_cs42l84_pll_lookup(rates[i] * 64u, &p) == NTASI_CS42L84_OK);
        check(p != NULL && p->bclk == rates[i] * 64u);
    }

    check(ntasi_cs42l84_pll_lookup(48000u * 64u, &p) == NTASI_CS42L84_OK);
    check(p->use_pll == 1u);
    check(p->mclk_int == 12288000u);
    check(p->div_int == 0x40u);
    check(p->divout == 0x10u);

    /* 11.2896 and 12.288 MHz are usable as MCLK directly. */
    check(ntasi_cs42l84_pll_lookup(12288000u, &p) == NTASI_CS42L84_OK);
    check(p->use_pll == 0u);

    check(ntasi_cs42l84_pll_lookup(1234567u, &p) == NTASI_CS42L84_ERR_BCLK);
}

static void test_mclk_and_rate_codes(void)
{
    uint8_t v = 0xFF;

    check(ntasi_cs42l84_mclk_freq_bits(12288000u, &v) == NTASI_CS42L84_OK);
    check(v == NTASI_CS42L84_CCM_MCLK_F_12_288MHZ);
    check(ntasi_cs42l84_mclk_freq_bits(24576000u, &v) == NTASI_CS42L84_OK);
    check(v == NTASI_CS42L84_CCM_MCLK_F_24_576MHZ);
    check(ntasi_cs42l84_mclk_freq_bits(1u, &v) == NTASI_CS42L84_ERR_BCLK);

    check(ntasi_cs42l84_samp_rate_code(48000u, &v) == NTASI_CS42L84_OK && v == 4u);
    check(ntasi_cs42l84_samp_rate_code(44100u, &v) == NTASI_CS42L84_OK && v == 12u);
    check(ntasi_cs42l84_samp_rate_code(96000u, &v) == NTASI_CS42L84_OK && v == 5u);
    check(ntasi_cs42l84_samp_rate_code(88200u, &v) == NTASI_CS42L84_OK && v == 13u);
    check(ntasi_cs42l84_samp_rate_code(32000u, &v) == NTASI_CS42L84_ERR_RATE);
}

static void test_fsync_split(void)
{
    uint8_t lo = 0;
    uint8_t hi = 0;

    /* bclk_ratio 64: the twelve-bit period splits 7 + 5 with the low half
     * shifted up by one inside CTL2. */
    check(ntasi_cs42l84_fsync_regs(48000u * 64u, 48000u, &lo, &hi) ==
          NTASI_CS42L84_OK);
    check(lo == (64u << 1));
    check(hi == 0u);

    check(ntasi_cs42l84_fsync_regs(48000u * 256u, 48000u, &lo, &hi) ==
          NTASI_CS42L84_OK);
    check(lo == (uint8_t)((256u & 0x7Fu) << 1));
    check(hi == (256u >> 7));

    /* An odd or inexact ratio is refused rather than rounded. */
    check(ntasi_cs42l84_fsync_regs(48000u * 63u, 48000u, &lo, &hi) ==
          NTASI_CS42L84_ERR_BCLK);
    check(ntasi_cs42l84_fsync_regs(3072001u, 48000u, &lo, &hi) ==
          NTASI_CS42L84_ERR_BCLK);
    check(ntasi_cs42l84_fsync_regs(3072000u, 0u, &lo, &hi) ==
          NTASI_CS42L84_ERR_ARGUMENT);
}

/* -------------------------------------------------------------- safety --- */

static void test_auditor_refuses_every_output_path(void)
{
    struct ntasi_cs42l84_write w;

    w.reg = NTASI_CS42L84_REG_DAC_CTL1;
    w.mask = 0xFFu;
    w.value = NTASI_CS42L84_DAC_CTL1_UNMUTE;
    check(ntasi_cs42l84_audit_script(&w, 1) == NTASI_CS42L84_ERR_SAFETY);

    w.reg = NTASI_CS42L84_REG_MSM_BLOCK_EN2;
    w.mask = 0xFFu;
    w.value = NTASI_CS42L84_MSM_BLOCK_EN2_DAC;
    check(ntasi_cs42l84_audit_script(&w, 1) == NTASI_CS42L84_ERR_SAFETY);

    w.reg = NTASI_CS42L84_REG_ASP_RX_EN;
    w.mask = 0xFFu;
    w.value = 0x01u;
    check(ntasi_cs42l84_audit_script(&w, 1) == NTASI_CS42L84_ERR_SAFETY);

    w.reg = NTASI_CS42L84_REG_BUS_DAC_SRC;
    w.mask = 0xFFu;
    w.value = NTASI_CS42L84_SRC_ASP_RX_CH1;
    check(ntasi_cs42l84_audit_script(&w, 1) == NTASI_CS42L84_ERR_SAFETY);

    w.reg = NTASI_CS42L84_REG_DAC_CTL2;
    w.mask = 0xFFu;
    w.value = 0x00u;
    check(ntasi_cs42l84_audit_script(&w, 1) == NTASI_CS42L84_ERR_SAFETY);

    /* The capture-side equivalents must still pass. */
    w.reg = NTASI_CS42L84_REG_MSM_BLOCK_EN2;
    w.mask = NTASI_CS42L84_MSM_BLOCK_EN2_ADC;
    w.value = NTASI_CS42L84_MSM_BLOCK_EN2_ADC;
    check(ntasi_cs42l84_audit_script(&w, 1) == NTASI_CS42L84_OK);

    w.reg = NTASI_CS42L84_REG_ASP_TX_EN;
    w.mask = 0xFFu;
    w.value = NTASI_CS42L84_ASP_TX_EN_CH1;
    check(ntasi_cs42l84_audit_script(&w, 1) == NTASI_CS42L84_OK);
}

/* ------------------------------------------------------ script builders --- */

static void test_init_script(void)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    const struct ntasi_cs42l84_write *w;
    size_t count = 0;

    check(ntasi_cs42l84_build_init_script(script, NTASI_CS42L84_MAX_SCRIPT, &count) ==
          NTASI_CS42L84_OK);
    check(count > 10 && count <= NTASI_CS42L84_MAX_SCRIPT);
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);

    /* The clock tree is parked before anything else is touched. */
    check(script[0].reg == NTASI_CS42L84_REG_CCM_CTL1);
    check(script[0].value == NTASI_CS42L84_CCM_CTL1_RCO);

    /* I2S mode, not TDM. */
    w = find_write(script, count, NTASI_CS42L84_REG_ASP_CTL);
    check(w != NULL && (w->value & NTASI_CS42L84_ASP_CTL_TDM_MODE) == 0u);

    /* SDOUT1 takes the ADC; both DAC inputs are blanked. */
    w = find_write(script, count, NTASI_CS42L84_REG_BUS_ASP_TX_SRC);
    check(w != NULL && w->value == NTASI_CS42L84_SRC_ADC);
    w = find_write(script, count, NTASI_CS42L84_REG_BUS_DAC_SRC);
    check(w != NULL && w->value == 0u);

    /* Tip/ring sense is enabled and the mic threshold is programmed. */
    w = find_write(script, count, NTASI_CS42L84_REG_MSM_BLOCK_EN3);
    check(w != NULL && (w->value & NTASI_CS42L84_MSM_BLOCK_EN3_TR_SENSE) != 0u);
    w = find_write(script, count, NTASI_CS42L84_REG_MIC_DET_CTL1);
    check(w != NULL && w->value == NTASI_CS42L84_HS_DET_LEVEL);

    /* Tip rise is debounced at 500 ms and fall at 125 ms: a plug being
     * inserted bounces, a plug being removed does not. */
    w = find_write(script, count, NTASI_CS42L84_REG_TIP_SENSE_CTL);
    check(w != NULL);
    check((w->value & NTASI_CS42L84_TIP_SENSE_CTL_RISETIME_MASK) ==
          NTASI_CS42L84_DEBOUNCE_500MS);
    check(((w->value & NTASI_CS42L84_TIP_SENSE_CTL_FALLTIME_MASK) >>
           NTASI_CS42L84_TIP_SENSE_CTL_FALLTIME_SHIFT) == NTASI_CS42L84_DEBOUNCE_125MS);

    /* Ring-sense interrupts start masked. */
    w = find_write(script, count, NTASI_CS42L84_REG_TSRS_PLUG_INT_MASK);
    check(w != NULL &&
          w->value == (NTASI_CS42L84_RS_PLUG | NTASI_CS42L84_RS_UNPLUG));

    /* A too-small buffer is refused rather than overrun. */
    check(ntasi_cs42l84_build_init_script(script, 3, &count) ==
          NTASI_CS42L84_ERR_CAPACITY);
}

static void test_headset_detection(void)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    const struct ntasi_cs42l84_write *w;
    size_t count = 0;
    bool drop = false;

    check(ntasi_cs42l84_build_hs_detect_phase1(script, NTASI_CS42L84_MAX_SCRIPT,
                                               &count) == NTASI_CS42L84_OK);
    check(count == 2);
    /* HSBIAS at 2.7 V, detect mode 0. */
    check(script[0].reg == NTASI_CS42L84_REG_MISC_DET_CTL);
    check(((script[0].value & NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_MASK) >>
           NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_SHIFT) == NTASI_CS42L84_HSBIAS_2V7);
    check((script[0].value & NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_MASK) == 0u);
    /* Level detector powered up == the power-down bit cleared. */
    check((script[1].value & NTASI_CS42L84_MISC_DET_CTL_PDN_MIC_LVL_DET) == 0u);

    check(ntasi_cs42l84_build_hs_detect_phase2(script, NTASI_CS42L84_MAX_SCRIPT,
                                               &count) == NTASI_CS42L84_OK);
    w = find_write(script, count, NTASI_CS42L84_REG_HS_SWITCH_CTL);
    check(w != NULL);
    /* CTIA: HSBIAS filtered onto HS3 and the raw bias onto HS4. */
    check((w->value & NTASI_CS42L84_HS_SWITCH_HSB_HS4) != 0u);
    check((w->value & NTASI_CS42L84_HS_SWITCH_HSB_FILT_HS3) != 0u);
    check((w->value & NTASI_CS42L84_HS_SWITCH_REF_HS4) == 0u);
    w = find_write(script, count, NTASI_CS42L84_REG_MISC_DET_CTL);
    check(w != NULL);
    check(((w->value & NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_MASK) >>
           NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_SHIFT) == 3u);

    /* Only "load" (0b10) is a microphone.  Open and shorted are a bare
     * headphone AND require the bias to be dropped again. */
    check(ntasi_cs42l84_hs_type_from_status(0x2u, &drop) == NTASI_CS42L84_HS_HEADSET);
    check(!drop);
    check(ntasi_cs42l84_hs_type_from_status(0x0u, &drop) ==
          NTASI_CS42L84_HS_HEADPHONE);
    check(drop);
    check(ntasi_cs42l84_hs_type_from_status(0x3u, &drop) ==
          NTASI_CS42L84_HS_HEADPHONE);
    check(drop);
    check(ntasi_cs42l84_hs_type_from_status(0x1u, &drop) ==
          NTASI_CS42L84_HS_HEADPHONE);
    /* High bits are not part of the answer. */
    check(ntasi_cs42l84_hs_type_from_status(0xFAu, &drop) ==
          NTASI_CS42L84_HS_HEADSET);

    check(ntasi_cs42l84_build_hs_revert(script, NTASI_CS42L84_MAX_SCRIPT, &count) ==
          NTASI_CS42L84_OK);
    w = find_write(script, count, NTASI_CS42L84_REG_MISC_DET_CTL);
    check(w != NULL);
    check(((w->value & NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_MASK) >>
           NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_SHIFT) == NTASI_CS42L84_HSBIAS_0V0);
}

static void test_plug_state_decode(void)
{
    /* TSRS_PLUG_STATUS: ring in bits [1:0], tip in bits [3:2]. */
    check(ntasi_cs42l84_tip_state(0x0Cu) == NTASI_CS42L84_PLUG);
    check(ntasi_cs42l84_tip_state(0x00u) == NTASI_CS42L84_UNPLUG);
    check(ntasi_cs42l84_tip_state(0x04u) == 1u);
    check(ntasi_cs42l84_ring_state(0x03u) == NTASI_CS42L84_PLUG);
    check(ntasi_cs42l84_ring_state(0x0Cu) == NTASI_CS42L84_UNPLUG);

    check(ntasi_cs42l84_int_mask_value(true) ==
          (NTASI_CS42L84_RS_PLUG | NTASI_CS42L84_RS_UNPLUG));
    check(ntasi_cs42l84_int_mask_value(false) == 0u);
}

static void test_capture_start_script(void)
{
    struct ntasi_cs42l84_capture_params p;
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    const struct ntasi_cs42l84_write *w;
    size_t count = 0;
    size_t split = 0;
    size_t pll_en;
    size_t ccm_switch;

    memset(&p, 0, sizeof(p));
    p.sample_rate = 48000u;
    p.sample_width = 32u;
    p.bclk = 48000u * 64u;
    p.pga_gain = 12u;
    p.preamp_gain = 1u;
    p.hpf_enable = true;

    check(ntasi_cs42l84_build_capture_start(&p, script, NTASI_CS42L84_MAX_SCRIPT,
                                            &count, &split) == NTASI_CS42L84_OK);
    check(count > 10 && count <= NTASI_CS42L84_MAX_SCRIPT);
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);

    /* Width registers hold bits - 1. */
    w = find_write(script, count, NTASI_CS42L84_REG_ASP_TX_CH1_WIDTH);
    check(w != NULL && w->value == 31u);

    /* ADC gains are clamped, not truncated. */
    w = find_write(script, count, NTASI_CS42L84_REG_ADC_CTL1);
    check(w != NULL);
    check((w->value & NTASI_CS42L84_ADC_CTL1_PGA_GAIN_MASK) == 12u);
    check(((w->value & NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_MASK) >>
           NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_SHIFT) == 1u);

    /* Blocks: ADC, BUS and ASP, and specifically NOT the DAC. */
    w = find_write(script, count, NTASI_CS42L84_REG_MSM_BLOCK_EN2);
    check(w != NULL);
    check((w->value & NTASI_CS42L84_MSM_BLOCK_EN2_ADC) != 0u);
    check((w->value & NTASI_CS42L84_MSM_BLOCK_EN2_DAC) == 0u);

    /*
     * THE ordering rule: the PLL is enabled before the split, and MCLK is only
     * switched onto it after.  The caller polls PLL_LOCK_STATUS in between.
     */
    pll_en = (size_t)-1;
    {
        size_t i;

        for (i = 0; i < count; i++) {
            if (script[i].reg == NTASI_CS42L84_REG_PLL_CTL1 &&
                (script[i].value & NTASI_CS42L84_PLL_CTL1_EN) != 0u) {
                pll_en = i;
            }
        }
    }
    ccm_switch = index_of(script, count, NTASI_CS42L84_REG_CCM_CTL1);
    check(pll_en != (size_t)-1);
    check(ccm_switch != (size_t)-1);
    check(pll_en < split);
    check(split <= ccm_switch);
    check(((script[ccm_switch].value & NTASI_CS42L84_CCM_CTL1_MCLK_SRC_MASK) ==
           NTASI_CS42L84_CCM_CTL1_MCLK_SRC_PLL));

    /* Gains above the control range are clamped down, never wrapped. */
    p.pga_gain = 200u;
    p.preamp_gain = 200u;
    check(ntasi_cs42l84_build_capture_start(&p, script, NTASI_CS42L84_MAX_SCRIPT,
                                            &count, &split) == NTASI_CS42L84_OK);
    w = find_write(script, count, NTASI_CS42L84_REG_ADC_CTL1);
    check(w != NULL);
    check((w->value & NTASI_CS42L84_ADC_CTL1_PGA_GAIN_MASK) ==
          NTASI_CS42L84_ADC_PGA_GAIN_MAX);
    check(((w->value & NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_MASK) >>
           NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_SHIFT) ==
          NTASI_CS42L84_ADC_PREAMP_GAIN_MAX);

    /* Unusable geometry is refused. */
    p.sample_width = 20u;
    check(ntasi_cs42l84_build_capture_start(&p, script, NTASI_CS42L84_MAX_SCRIPT,
                                            &count, &split) == NTASI_CS42L84_ERR_WIDTH);
    p.sample_width = 32u;
    p.sample_rate = 32000u;
    check(ntasi_cs42l84_build_capture_start(&p, script, NTASI_CS42L84_MAX_SCRIPT,
                                            &count, &split) == NTASI_CS42L84_ERR_RATE);
    p.sample_rate = 48000u;
    p.bclk = 999u;
    check(ntasi_cs42l84_build_capture_start(&p, script, NTASI_CS42L84_MAX_SCRIPT,
                                            &count, &split) == NTASI_CS42L84_ERR_BCLK);
}

static void test_capture_stop_script(void)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    size_t count = 0;
    size_t ccm;
    size_t pll_off;

    check(ntasi_cs42l84_build_capture_stop(script, NTASI_CS42L84_MAX_SCRIPT,
                                           &count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);

    /* MCLK must be moved off the PLL before the PLL is stopped. */
    ccm = index_of(script, count, NTASI_CS42L84_REG_CCM_CTL1);
    pll_off = index_of(script, count, NTASI_CS42L84_REG_PLL_CTL1);
    check(ccm != (size_t)-1 && pll_off != (size_t)-1);
    check(ccm < pll_off);
    check(script[ccm].value == NTASI_CS42L84_CCM_CTL1_RCO);
}

/* Every builder in this file must survive its own auditor.  If a new builder
 * is added and not listed here, that is the bug this test is for. */
static void test_every_builder_is_audited(void)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    struct ntasi_cs42l84_capture_params p;
    size_t count = 0;
    size_t split = 0;

    memset(&p, 0, sizeof(p));
    p.sample_rate = 96000u;
    p.sample_width = 32u;
    p.bclk = 96000u * 64u;

    check(ntasi_cs42l84_build_init_script(script, NTASI_CS42L84_MAX_SCRIPT,
                                          &count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_build_hs_detect_phase1(script, NTASI_CS42L84_MAX_SCRIPT,
                                               &count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_build_hs_detect_phase2(script, NTASI_CS42L84_MAX_SCRIPT,
                                               &count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_build_hs_revert(script, NTASI_CS42L84_MAX_SCRIPT, &count) ==
          NTASI_CS42L84_OK);
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_build_capture_start(&p, script, NTASI_CS42L84_MAX_SCRIPT,
                                            &count, &split) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_build_capture_stop(script, NTASI_CS42L84_MAX_SCRIPT,
                                           &count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);
}

static void test_headphone_scripts_and_auditor(void)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    struct ntasi_cs42l84_write bad = { NTASI_CS42L84_REG_DAC_A_VOL_LOW, 0xFFu, 0x18u };
    struct ntasi_cs42l84_capture_params p;
    const struct ntasi_cs42l84_write *w;
    size_t count = 0;
    size_t split = 0;
    size_t i;

    check(ntasi_cs42l84_build_headphone_start(script, NTASI_CS42L84_MAX_SCRIPT,
                                              &count, &split) == NTASI_CS42L84_OK);
    check(count > split && split > 0u);
    check(index_of(script, count, NTASI_CS42L84_REG_ASP_TX_EN) == (size_t)-1);
    check(index_of(script, count, NTASI_CS42L84_REG_CCM_CTL1) == split);
    /* Headphone start MUST be rejected by capture auditor, accepted by headphone auditor. */
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_ERR_SAFETY);
    check(ntasi_cs42l84_audit_headphone_script(script, count) == NTASI_CS42L84_OK);
    /* DAC starts muted and volume is latched under FRZ_CTL. */
    w = find_write(script, count, NTASI_CS42L84_REG_DAC_CTL1);
    check(w != NULL && w->value == 0u);
    w = find_write(script, count, NTASI_CS42L84_REG_FRZ_CTL);
    check(w != NULL && w->value == NTASI_CS42L84_FRZ_CTL_ENGAGE);
    /* Positive digital boost (+12 dB) is rejected even by headphone auditor. */
    check(ntasi_cs42l84_audit_headphone_script(&bad, 1u) == NTASI_CS42L84_ERR_SAFETY);
    /* ADC feedback to DAC channels is rejected by headphone auditor. */
    i = index_of(script, count, NTASI_CS42L84_REG_BUS_DAC_SRC);
    check(i != (size_t)-1);
    if (i != (size_t)-1) {
        script[i].value = 0x77u;
        check(ntasi_cs42l84_audit_headphone_script(script, count) ==
              NTASI_CS42L84_ERR_SAFETY);
    }

    /* Incremental full-duplex enable/stop scripts. */
    check(ntasi_cs42l84_build_headphone_enable(script, NTASI_CS42L84_MAX_SCRIPT,
                                               &count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_audit_headphone_script(script, count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_build_headphone_stop(script, NTASI_CS42L84_MAX_SCRIPT,
                                             &count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);
    w = find_write(script, count, NTASI_CS42L84_REG_FRZ_CTL);
    check(w != NULL && w->mask == NTASI_CS42L84_FRZ_CTL_ENGAGE && w->value == 0u);

    memset(&p, 0, sizeof(p));
    p.sample_rate = 48000u;
    p.sample_width = 32u;
    p.bclk = 3072000u;
    check(ntasi_cs42l84_build_capture_enable(&p, script, NTASI_CS42L84_MAX_SCRIPT,
                                             &count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_build_capture_disable(script, NTASI_CS42L84_MAX_SCRIPT,
                                              &count) == NTASI_CS42L84_OK);
    check(ntasi_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);
}

int main(void)
{
    test_devid_decode();
    test_i2c_address_is_the_adt_value();
    test_pll_table_covers_the_jack_bclks();
    test_mclk_and_rate_codes();
    test_fsync_split();
    test_auditor_refuses_every_output_path();
    test_init_script();
    test_headset_detection();
    test_plug_state_decode();
    test_capture_start_script();
    test_capture_stop_script();
    test_every_builder_is_audited();
    test_headphone_scripts_and_auditor();

    if (failures != 0) {
        printf("AppleCs42l84Core: %d failure(s)\n", failures);
        return 1;
    }
    printf("AppleCs42l84Core: all tests passed\n");
    return 0;
}
