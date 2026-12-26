/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleTas2764Core.
 *
 * The clamp tests are the point of this file.  If a future change widens
 * NTASI_TAS2764_DVC_FLOOR or NTASI_TAS2764_AMP_GAIN_MAX, or reorders the init
 * script so the clamps are not the first writes after reset, these tests fail.
 * That is deliberate: see drivers/AppleMcaAudio/README.md section 8.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../AppleTas2764Core.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

/* ---------------------------------------------------------------- clamps */

static void test_dvc_clamp(void)
{
    /* 0 dB (register 0) is the reset value and the loudest possible setting.
     * It must never be emitted. */
    check(ntasi_tas2764_clamp_dvc(0) == NTASI_TAS2764_DVC_FLOOR);
    check(ntasi_tas2764_clamp_dvc(1) == NTASI_TAS2764_DVC_FLOOR);
    check(ntasi_tas2764_clamp_dvc(39) == NTASI_TAS2764_DVC_FLOOR);

    /* The floor itself and anything quieter passes through. */
    check(ntasi_tas2764_clamp_dvc(40) == 40);
    check(ntasi_tas2764_clamp_dvc(100) == 100);
    check(ntasi_tas2764_clamp_dvc(NTASI_TAS2764_DVC_LOCKED) == NTASI_TAS2764_DVC_LOCKED);
    check(ntasi_tas2764_clamp_dvc(NTASI_TAS2764_DVC_CHIP_MAX) ==
          NTASI_TAS2764_DVC_CHIP_MAX);

    /* Above the chip maximum saturates rather than wrapping to something loud. */
    check(ntasi_tas2764_clamp_dvc(0x200) == NTASI_TAS2764_DVC_CHIP_MAX);
    check(ntasi_tas2764_clamp_dvc(0xffffffffu) == NTASI_TAS2764_DVC_CHIP_MAX);

    /* Pin the arithmetic: -20 dB at 0.5 dB per step is 40 steps. */
    check(NTASI_TAS2764_DVC_FLOOR == 40);
    /* Asahi's locked state is ALSA max 1 on a 0..201 inverted scale. */
    check(NTASI_TAS2764_DVC_LOCKED == NTASI_TAS2764_DVC_CHIP_MAX - 1);
}

static void test_amp_gain_clamp(void)
{
    check(ntasi_tas2764_clamp_amp_gain(0) == 0);
    check(ntasi_tas2764_clamp_amp_gain(15) == 15);
    /* The chip maximum (0x14 == 21.0 dBV) must be refused: it is above this
     * chassis's calibration. */
    check(ntasi_tas2764_clamp_amp_gain(NTASI_TAS2764_AMP_GAIN_CHIP_MAX) ==
          NTASI_TAS2764_AMP_GAIN_MAX);
    check(ntasi_tas2764_clamp_amp_gain(0xffffffffu) == NTASI_TAS2764_AMP_GAIN_MAX);

    /* macaudio_j314_cfg .amp_gain */
    check(NTASI_TAS2764_AMP_GAIN_MAX == 15);
    check(NTASI_TAS2764_AMP_GAIN_MAX < NTASI_TAS2764_AMP_GAIN_CHIP_MAX);
}

static void test_chnl0_value(void)
{
    /* Reset value 0x28 has gain field 0x14; rebuilding it with a clamped gain
     * must reduce the field and leave other bits alone. */
    uint8_t v = ntasi_tas2764_chnl0_value(0x28u, 20u);

    check((v & NTASI_TAS2764_CHNL_0_GAIN_MASK) >> NTASI_TAS2764_CHNL_0_GAIN_SHIFT == 15u);
    /* bit 0 and bits 6..7 of the original are preserved */
    check((v & (uint8_t)~NTASI_TAS2764_CHNL_0_GAIN_MASK) ==
          (0x28u & (uint8_t)~NTASI_TAS2764_CHNL_0_GAIN_MASK));

    v = ntasi_tas2764_chnl0_value(0x00u, 15u);
    check(v == (15u << 1));

    v = ntasi_tas2764_chnl0_value(0xffu, 0u);
    check((v & NTASI_TAS2764_CHNL_0_GAIN_MASK) == 0u);
    check((v & 0xc1u) == 0xc1u);
}

static void test_audit_rejects_unsafe(void)
{
    struct ntasi_tas2764_write w[1];

    /* DVC below the floor */
    w[0].page = 0x00; w[0].reg = NTASI_TAS2764_REG_DVC; w[0].value = 0x00;
    check(ntasi_tas2764_audit_script(w, 1) == NTASI_TAS2764_ERR_SAFETY);
    w[0].value = 39;
    check(ntasi_tas2764_audit_script(w, 1) == NTASI_TAS2764_ERR_SAFETY);
    w[0].value = 40;
    check(ntasi_tas2764_audit_script(w, 1) == NTASI_TAS2764_OK);

    /* CHNL_0 gain above the ceiling */
    w[0].page = 0x00; w[0].reg = NTASI_TAS2764_REG_CHNL_0; w[0].value = 0x28; /* 0x14 */
    check(ntasi_tas2764_audit_script(w, 1) == NTASI_TAS2764_ERR_SAFETY);
    w[0].value = (uint8_t)(16u << 1);
    check(ntasi_tas2764_audit_script(w, 1) == NTASI_TAS2764_ERR_SAFETY);
    w[0].value = (uint8_t)(15u << 1);
    check(ntasi_tas2764_audit_script(w, 1) == NTASI_TAS2764_OK);

    /* The two quirk sequences Asahi ships disabled must stay rejected. */
    w[0].page = 0x01; w[0].reg = 0x47; w[0].value = 0x02; /* thermal TH1 disable */
    check(ntasi_tas2764_audit_script(w, 1) == NTASI_TAS2764_ERR_SAFETY);
    w[0].page = 0x00; w[0].reg = 0x07; w[0].value = 0x60; /* shutdown dance */
    check(ntasi_tas2764_audit_script(w, 1) == NTASI_TAS2764_ERR_SAFETY);

    check(ntasi_tas2764_audit_script(NULL, 1) == NTASI_TAS2764_ERR_ARGUMENT);
    check(ntasi_tas2764_audit_script(NULL, 0) == NTASI_TAS2764_OK);
}

/* ------------------------------------------------------------- encoders */

static void test_rate_bits(void)
{
    uint8_t v;

    check(ntasi_tas2764_rate_bits(48000, &v) == NTASI_TAS2764_OK);
    check(v == (NTASI_TAS2764_TDM_CFG0_SMP_48KHZ | NTASI_TAS2764_TDM_CFG0_44_1_48KHZ));
    check(ntasi_tas2764_rate_bits(44100, &v) == NTASI_TAS2764_OK);
    check(v == (NTASI_TAS2764_TDM_CFG0_SMP_44_1KHZ | NTASI_TAS2764_TDM_CFG0_44_1_48KHZ));
    check(ntasi_tas2764_rate_bits(96000, &v) == NTASI_TAS2764_OK);
    check(v == (NTASI_TAS2764_TDM_CFG0_SMP_48KHZ | NTASI_TAS2764_TDM_CFG0_88_2_96KHZ));
    check(ntasi_tas2764_rate_bits(88200, &v) == NTASI_TAS2764_OK);
    check(v == (NTASI_TAS2764_TDM_CFG0_SMP_44_1KHZ | NTASI_TAS2764_TDM_CFG0_88_2_96KHZ));

    /* The amp supports only those four rates. */
    check(ntasi_tas2764_rate_bits(32000, &v) == NTASI_TAS2764_ERR_RATE);
    check(ntasi_tas2764_rate_bits(192000, &v) == NTASI_TAS2764_ERR_RATE);
    check(ntasi_tas2764_rate_bits(0, &v) == NTASI_TAS2764_ERR_RATE);
    check(ntasi_tas2764_rate_bits(48000, NULL) == NTASI_TAS2764_ERR_ARGUMENT);
}

static void test_width_bits(void)
{
    uint8_t v;

    check(ntasi_tas2764_word_width_bits(16, &v) == NTASI_TAS2764_OK && v == 0x00);
    check(ntasi_tas2764_word_width_bits(24, &v) == NTASI_TAS2764_OK && v == 0x08);
    check(ntasi_tas2764_word_width_bits(32, &v) == NTASI_TAS2764_OK && v == 0x0c);
    check(ntasi_tas2764_word_width_bits(20, &v) == NTASI_TAS2764_ERR_WIDTH);

    check(ntasi_tas2764_slot_width_bits(16, &v) == NTASI_TAS2764_OK && v == 0x00);
    check(ntasi_tas2764_slot_width_bits(24, &v) == NTASI_TAS2764_OK && v == 0x01);
    check(ntasi_tas2764_slot_width_bits(32, &v) == NTASI_TAS2764_OK && v == 0x02);
    check(ntasi_tas2764_slot_width_bits(8, &v) == NTASI_TAS2764_ERR_WIDTH);
}

static void test_tdm_cfg3(void)
{
    uint8_t v;

    /* The six J414s amps are mono: left slot == right slot.  Expected register
     * values derived in drivers/AppleMcaAudio/README.md section 7. */
    check(ntasi_tas2764_tdm_cfg3(0, 0, 8, &v) == NTASI_TAS2764_OK && v == 0x00);
    check(ntasi_tas2764_tdm_cfg3(1, 1, 8, &v) == NTASI_TAS2764_OK && v == 0x11);
    check(ntasi_tas2764_tdm_cfg3(2, 2, 8, &v) == NTASI_TAS2764_OK && v == 0x22);
    check(ntasi_tas2764_tdm_cfg3(3, 3, 8, &v) == NTASI_TAS2764_OK && v == 0x33);
    check(ntasi_tas2764_tdm_cfg3(4, 4, 8, &v) == NTASI_TAS2764_OK && v == 0x44);
    check(ntasi_tas2764_tdm_cfg3(5, 5, 8, &v) == NTASI_TAS2764_OK && v == 0x55);

    /* Distinct left/right still encodes correctly. */
    check(ntasi_tas2764_tdm_cfg3(1, 2, 8, &v) == NTASI_TAS2764_OK && v == 0x21);

    /* Out-of-frame slots are rejected, not truncated. */
    check(ntasi_tas2764_tdm_cfg3(8, 8, 8, &v) == NTASI_TAS2764_ERR_SLOT);
    check(ntasi_tas2764_tdm_cfg3(0, 0, 0, &v) == NTASI_TAS2764_ERR_SLOT);
    check(ntasi_tas2764_tdm_cfg3(16, 0, 32, &v) == NTASI_TAS2764_ERR_SLOT);
}

static void test_sdout_zero_bytes(void)
{
    uint8_t b[4];

    /* bclk_ratio 256 -> 32 sense slots -> no cropping of a 24-bit mask. */
    ntasi_tas2764_sdout_zero_bytes(0xf0f0f0u, 256, b);
    check(b[0] == 0xf0 && b[1] == 0xf0 && b[2] == 0xf0 && b[3] == 0x00);

    ntasi_tas2764_sdout_zero_bytes(0x0f0f0fu, 256, b);
    check(b[0] == 0x0f && b[1] == 0x0f && b[2] == 0x0f && b[3] == 0x00);

    /* bclk_ratio 64 -> 8 slots -> only the low byte survives. */
    ntasi_tas2764_sdout_zero_bytes(0xf0f0f0u, 64, b);
    check(b[0] == 0xf0 && b[1] == 0x00 && b[2] == 0x00 && b[3] == 0x00);

    /* Degenerate ratio must not produce a shift by 32 or a wild mask. */
    ntasi_tas2764_sdout_zero_bytes(0xffffffffu, 0, b);
    check(b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 0);

    ntasi_tas2764_sdout_zero_bytes(0xffffffffu, 4096, b);
    check(b[0] == 0xff && b[1] == 0xff && b[2] == 0xff && b[3] == 0xff);
}

/* ------------------------------------------------------- script builder */

static size_t find_write(const struct ntasi_tas2764_write *w, size_t n, uint8_t page,
                         uint8_t reg)
{
    size_t i;

    for (i = 0; i < n; i++)
        if (w[i].page == page && w[i].reg == reg)
            return i;
    return (size_t)-1;
}

static void test_init_script_clamp_ordering(void)
{
    struct ntasi_tas2764_write w[NTASI_TAS2764_MAX_INIT_WRITES];
    struct ntasi_tas2764_init_params p;
    size_t n = 0;
    size_t i_rst, i_gain, i_dvc, i_cfg3;

    memset(&p, 0, sizeof(p));
    p.amp = &ntasi_tas2764_j414s_amps[0]; /* Left Woofer 1, slot 0, has a zero mask */
    p.sample_rate = 48000;
    p.sample_width = 32;
    p.slot_width = 32;
    p.slots = 8;
    p.bclk_ratio = 256;
    p.amp_gain = 15;
    p.dvc = NTASI_TAS2764_DVC_LOCKED;
    p.enable_sense = true;
    p.apply_quirks = true;

    check(ntasi_tas2764_build_init_script(&p, w, sizeof(w) / sizeof(w[0]), &n) ==
          NTASI_TAS2764_OK);
    check(n > 30); /* reset + clamps + masks + sense + BOP(24) + quirks + TDM */

    i_rst = find_write(w, n, 0x00, NTASI_TAS2764_REG_SW_RST);
    i_gain = find_write(w, n, 0x00, NTASI_TAS2764_REG_CHNL_0);
    i_dvc = find_write(w, n, 0x00, NTASI_TAS2764_REG_DVC);
    i_cfg3 = find_write(w, n, 0x00, NTASI_TAS2764_REG_TDM_CFG3);

    check(i_rst != (size_t)-1);
    check(i_gain != (size_t)-1);
    check(i_dvc != (size_t)-1);
    check(i_cfg3 != (size_t)-1);

    /* THE ORDERING INVARIANT: reset, then both clamps, then everything else. */
    check(i_rst < i_gain);
    check(i_gain < i_dvc);
    check(i_dvc < i_cfg3);

    /* No other write may touch CHNL_0 or DVC later in the script. */
    check(find_write(w + i_gain + 1, n - i_gain - 1, 0x00, NTASI_TAS2764_REG_CHNL_0) ==
          (size_t)-1);
    check(find_write(w + i_dvc + 1, n - i_dvc - 1, 0x00, NTASI_TAS2764_REG_DVC) ==
          (size_t)-1);

    /* And the whole script must survive the audit. */
    check(ntasi_tas2764_audit_script(w, n) == NTASI_TAS2764_OK);
}

static void test_init_script_clamps_a_hostile_request(void)
{
    struct ntasi_tas2764_write w[NTASI_TAS2764_MAX_INIT_WRITES];
    struct ntasi_tas2764_init_params p;
    size_t n = 0;
    size_t i;

    memset(&p, 0, sizeof(p));
    p.amp = &ntasi_tas2764_j414s_amps[1];
    p.sample_rate = 48000;
    p.sample_width = 32;
    p.slot_width = 32;
    p.slots = 8;
    p.bclk_ratio = 256;
    /* A caller asking for maximum loudness must be silently made safe. */
    p.amp_gain = 0xffffffffu;
    p.dvc = 0;
    p.enable_sense = true;
    p.apply_quirks = true;

    check(ntasi_tas2764_build_init_script(&p, w, sizeof(w) / sizeof(w[0]), &n) ==
          NTASI_TAS2764_OK);
    check(ntasi_tas2764_audit_script(w, n) == NTASI_TAS2764_OK);

    i = find_write(w, n, 0x00, NTASI_TAS2764_REG_DVC);
    check(i != (size_t)-1 && w[i].value == NTASI_TAS2764_DVC_FLOOR);

    i = find_write(w, n, 0x00, NTASI_TAS2764_REG_CHNL_0);
    check(i != (size_t)-1);
    check(((w[i].value & NTASI_TAS2764_CHNL_0_GAIN_MASK) >>
           NTASI_TAS2764_CHNL_0_GAIN_SHIFT) == NTASI_TAS2764_AMP_GAIN_MAX);
}

static void test_init_script_hpf_by_speaker_kind(void)
{
    struct ntasi_tas2764_write w[NTASI_TAS2764_MAX_INIT_WRITES];
    struct ntasi_tas2764_init_params p;
    size_t n = 0;
    size_t i;
    unsigned int a;

    memset(&p, 0, sizeof(p));
    p.sample_rate = 48000;
    p.sample_width = 32;
    p.slot_width = 32;
    p.slots = 8;
    p.bclk_ratio = 256;
    p.amp_gain = 15;
    p.dvc = NTASI_TAS2764_DVC_LOCKED;
    p.enable_sense = true;
    p.apply_quirks = true;

    for (a = 0; a < NTASI_TAS2764_J414S_AMP_COUNT; a++) {
        p.amp = &ntasi_tas2764_j414s_amps[a];
        check(ntasi_tas2764_build_init_script(&p, w, sizeof(w) / sizeof(w[0]), &n) ==
              NTASI_TAS2764_OK);

        i = find_write(w, n, 0x00, NTASI_TAS2764_REG_DC_BLK0);
        check(i != (size_t)-1);
        if (ntasi_tas2764_j414s_amps[a].kind == NTASI_TAS2764_TWEETER)
            check(w[i].value == NTASI_TAS2764_HPF_800HZ);
        else
            check(w[i].value == NTASI_TAS2764_HPF_2HZ);

        /* Sense slots must match the DT for every amp. */
        i = find_write(w, n, 0x00, NTASI_TAS2764_REG_TDM_CFG5);
        check(i != (size_t)-1);
        check(w[i].value == (NTASI_TAS2764_TDM_CFG5_VSNS_ENABLE |
                             ntasi_tas2764_j414s_amps[a].vmon_slot));
        i = find_write(w, n, 0x00, NTASI_TAS2764_REG_TDM_CFG6);
        check(i != (size_t)-1);
        check(w[i].value == (NTASI_TAS2764_TDM_CFG6_ISNS_ENABLE |
                             ntasi_tas2764_j414s_amps[a].imon_slot));
    }
}

static void test_init_script_capacity_and_args(void)
{
    struct ntasi_tas2764_write w[8];
    struct ntasi_tas2764_init_params p;
    size_t n = 0;

    memset(&p, 0, sizeof(p));
    p.amp = &ntasi_tas2764_j414s_amps[0];
    p.sample_rate = 48000;
    p.sample_width = 32;
    p.slot_width = 32;
    p.slots = 8;
    p.bclk_ratio = 256;
    p.amp_gain = 15;
    p.dvc = NTASI_TAS2764_DVC_LOCKED;

    check(ntasi_tas2764_build_init_script(&p, w, 8, &n) == NTASI_TAS2764_ERR_CAPACITY);
    check(ntasi_tas2764_build_init_script(NULL, w, 8, &n) == NTASI_TAS2764_ERR_ARGUMENT);
    check(ntasi_tas2764_build_init_script(&p, NULL, 8, &n) == NTASI_TAS2764_ERR_ARGUMENT);
    check(ntasi_tas2764_build_init_script(&p, w, 8, NULL) == NTASI_TAS2764_ERR_ARGUMENT);

    /* A bad rate must be rejected before any write is planned. */
    p.sample_rate = 192000;
    {
        struct ntasi_tas2764_write big[NTASI_TAS2764_MAX_INIT_WRITES];
        check(ntasi_tas2764_build_init_script(&p, big, sizeof(big) / sizeof(big[0]), &n) ==
              NTASI_TAS2764_ERR_RATE);
    }
}

static void test_shutdown_script(void)
{
    struct ntasi_tas2764_write w[8];
    size_t n = 0;

    check(ntasi_tas2764_build_shutdown_script(w, 8, &n) == NTASI_TAS2764_OK);
    check(n == 4);
    /* The clamp is re-asserted before the power-state change. */
    check(w[1].reg == NTASI_TAS2764_REG_DVC && w[1].value == NTASI_TAS2764_DVC_LOCKED);
    check(w[2].reg == NTASI_TAS2764_REG_PWR_CTRL &&
          (w[2].value & NTASI_TAS2764_PWR_CTRL_MASK) == NTASI_TAS2764_PWR_CTRL_MUTE);
    check(w[3].reg == NTASI_TAS2764_REG_PWR_CTRL &&
          (w[3].value & NTASI_TAS2764_PWR_CTRL_MASK) == NTASI_TAS2764_PWR_CTRL_SHUTDOWN);
    check(ntasi_tas2764_audit_script(w, n) == NTASI_TAS2764_OK);

    check(ntasi_tas2764_build_shutdown_script(w, 2, &n) == NTASI_TAS2764_ERR_CAPACITY);
}

/* ---------------------------------------------------------- inventory */

static void test_j414s_inventory(void)
{
    unsigned int i, j;
    unsigned int left = 0, right = 0, tweeters = 0, woofers = 0;
    uint32_t slot_bitmap = 0;

    for (i = 0; i < NTASI_TAS2764_J414S_AMP_COUNT; i++) {
        const struct ntasi_tas2764_amp_desc *a = &ntasi_tas2764_j414s_amps[i];

        /* Addresses must be unique per bus. */
        for (j = i + 1; j < NTASI_TAS2764_J414S_AMP_COUNT; j++) {
            const struct ntasi_tas2764_amp_desc *b = &ntasi_tas2764_j414s_amps[j];
            check(!(a->bus_index == b->bus_index && a->i2c_addr == b->i2c_addr));
            /* TDM slots must be globally unique: they share one frame. */
            check(a->tdm_slot != b->tdm_slot);
            /* Sense slots must be globally unique too. */
            check(a->imon_slot != b->imon_slot);
            check(a->vmon_slot != b->vmon_slot);
            check(a->imon_slot != b->vmon_slot);
        }

        check(a->i2c_addr >= 0x38 && a->i2c_addr <= 0x3d);
        check(a->bus_index == 1 || a->bus_index == 3);
        if (a->bus_index == 1) left++; else right++;
        if (a->kind == NTASI_TAS2764_TWEETER) tweeters++; else woofers++;
        slot_bitmap |= (1u << a->tdm_slot);
    }

    /* 2 woofers + 1 tweeter per channel, stereo: SPKR_2W1T. */
    check(left == 3 && right == 3);
    check(tweeters == 2 && woofers == 4);
    /* Slots 0..5 exactly, matching left_mask 0x15 | right_mask 0x2a == 0x3f. */
    check(slot_bitmap == 0x3fu);

    /* Left bus amps take the even slots (mask 0x15), right the odd (0x2a). */
    for (i = 0; i < NTASI_TAS2764_J414S_AMP_COUNT; i++) {
        const struct ntasi_tas2764_amp_desc *a = &ntasi_tas2764_j414s_amps[i];
        if (a->bus_index == 1)
            check((0x15u >> a->tdm_slot) & 1u);
        else
            check((0x2au >> a->tdm_slot) & 1u);
    }

    /* Exactly two amps are SDOUT bus keepers, one per side. */
    {
        unsigned int keepers = 0;
        for (i = 0; i < NTASI_TAS2764_J414S_AMP_COUNT; i++)
            if (ntasi_tas2764_j414s_amps[i].sdout_zero_mask != 0)
                keepers++;
        check(keepers == 2);
    }

    /* is_chan/vs_chan cross-check against speakersafetyd j314.conf: the conf
     * channel index is the DT slot / 2 (docs section 8). */
    for (i = 0; i < NTASI_TAS2764_J414S_AMP_COUNT; i++) {
        const struct ntasi_tas2764_amp_desc *a = &ntasi_tas2764_j414s_amps[i];
        check(a->imon_slot % 2 == 0);
        check(a->vmon_slot == a->imon_slot + 2);
    }
}

static void test_quirks_exclude_the_disabled_two(void)
{
    unsigned int i;

    /* ENABLED_APPLE_QUIRKS == 0x3f: bits 0..5 only.  Bit 6 (thermal TH1
     * disable, page 1 reg 0x47) and bit 7 (shutdown dance, page 0 reg 0x07)
     * must not appear in the table. */
    check(NTASI_TAS2764_ENABLED_QUIRKS == 0x3f);
    for (i = 0; i < NTASI_TAS2764_QUIRK_WRITE_COUNT; i++) {
        check(!(ntasi_tas2764_quirk_writes[i].page == 0x01 &&
                ntasi_tas2764_quirk_writes[i].reg == 0x47));
        check(!(ntasi_tas2764_quirk_writes[i].page == 0x00 &&
                ntasi_tas2764_quirk_writes[i].reg == 0x07));
    }
    check(ntasi_tas2764_audit_script(ntasi_tas2764_quirk_writes,
                                    NTASI_TAS2764_QUIRK_WRITE_COUNT) == NTASI_TAS2764_OK);

    /* The hidden page 0xfd sub-page must be closed again at the end. */
    {
        int open = 0;
        for (i = 0; i < NTASI_TAS2764_QUIRK_WRITE_COUNT; i++)
            if (ntasi_tas2764_quirk_writes[i].page == 0xfd &&
                ntasi_tas2764_quirk_writes[i].reg == 0x0d)
                open = (ntasi_tas2764_quirk_writes[i].value != 0x00);
        check(open == 0);
    }
}

static void test_bop_presets(void)
{
    static const uint8_t expected[NTASI_TAS2764_BOP_PRESET_COUNT] = {
        0x01, 0x32, 0x02, 0x22, 0x83, 0x2d, 0x80, 0x02, 0x06,
        0x32, 0x46, 0x30, 0x02, 0x06, 0x38, 0x40, 0x30, 0x02,
        0x06, 0x3e, 0x37, 0x30, 0xff, 0xe6,
    };

    check(memcmp(ntasi_tas2764_bop_presets, expected, sizeof(expected)) == 0);
    /* The last preset register must stay inside page 0. */
    check(NTASI_TAS2764_REG_BOP_CFG0 + NTASI_TAS2764_BOP_PRESET_COUNT - 1 < 128);
}

static void test_fault_and_temp_decode(void)
{
    int c = 0;

    check(ntasi_tas2764_latched_fault_name(0) != NULL);
    check(strcmp(ntasi_tas2764_latched_fault_name(0), "over temperature") == 0);
    check(strcmp(ntasi_tas2764_latched_fault_name(1), "over current") == 0);
    check(strcmp(ntasi_tas2764_latched_fault_name(7), "BOP mute") == 0);
    check(ntasi_tas2764_latched_fault_name(8) == NULL);

    check(!ntasi_tas2764_temp_celsius(0, &c));
    check(ntasi_tas2764_temp_celsius(93, &c) && c == 0);
    check(ntasi_tas2764_temp_celsius(143, &c) && c == 50);
    check(ntasi_tas2764_temp_celsius(255, &c) && c == 162);
    /* NULL out-pointer is tolerated as a pure presence test. */
    check(ntasi_tas2764_temp_celsius(100, NULL));
}

/* ------------------------------------------------- power-up transitions */

static void test_sense_arm_script(void)
{
    struct ntasi_tas2764_write w[8];
    size_t count = 0;

    check(ntasi_tas2764_build_sense_arm_script(NTASI_TAS2764_DVC_LOCKED, w,
                                               sizeof(w) / sizeof(w[0]), &count) ==
          NTASI_TAS2764_OK);
    check(count == 3);

    check(w[0].page == 0x00 && w[0].reg == NTASI_TAS2764_REG_PAGE);
    /* Clamp before power state, in that order and no other. */
    check(w[1].page == 0x00 && w[1].reg == NTASI_TAS2764_REG_DVC);
    check(w[1].value == NTASI_TAS2764_DVC_LOCKED);
    check(w[2].page == 0x00 && w[2].reg == NTASI_TAS2764_REG_PWR_CTRL);

    /* MUTE, both sense power-down bits CLEAR (this is the whole point: the
     * thermal model gets an input), BOP_SRC preserved. */
    check((w[2].value & NTASI_TAS2764_PWR_CTRL_MASK) ==
          NTASI_TAS2764_PWR_CTRL_MUTE);
    check((w[2].value & NTASI_TAS2764_PWR_CTRL_VSENSE_PD) == 0);
    check((w[2].value & NTASI_TAS2764_PWR_CTRL_ISENSE_PD) == 0);
    check((w[2].value & NTASI_TAS2764_PWR_CTRL_BOP_SRC) != 0);

    check(ntasi_tas2764_audit_script(w, count) == NTASI_TAS2764_OK);
}

static void test_output_enable_script(void)
{
    struct ntasi_tas2764_write w[8];
    size_t count = 0;

    check(ntasi_tas2764_build_output_enable_script(NTASI_TAS2764_DVC_LOCKED, w,
                                                   sizeof(w) / sizeof(w[0]), &count) ==
          NTASI_TAS2764_OK);
    check(count == 3);
    check((w[2].value & NTASI_TAS2764_PWR_CTRL_MASK) ==
          NTASI_TAS2764_PWR_CTRL_ACTIVE);
    check((w[2].value & NTASI_TAS2764_PWR_CTRL_VSENSE_PD) == 0);
    check((w[2].value & NTASI_TAS2764_PWR_CTRL_ISENSE_PD) == 0);
    check((w[2].value & NTASI_TAS2764_PWR_CTRL_BOP_SRC) != 0);
}

static void test_power_scripts_clamp_a_hostile_request(void)
{
    struct ntasi_tas2764_write w[8];
    size_t count = 0;

    /* 0 is the reset DVC and the loudest setting the chip has.  Asking for it
     * on the way to ACTIVE is the single most dangerous call in this API, and
     * it must come back at the floor. */
    check(ntasi_tas2764_build_output_enable_script(0, w, sizeof(w) / sizeof(w[0]), &count) ==
          NTASI_TAS2764_OK);
    check(w[1].reg == NTASI_TAS2764_REG_DVC);
    check(w[1].value == NTASI_TAS2764_DVC_FLOOR);
    check(ntasi_tas2764_audit_script(w, count) == NTASI_TAS2764_OK);

    check(ntasi_tas2764_build_sense_arm_script(0, w, sizeof(w) / sizeof(w[0]), &count) ==
          NTASI_TAS2764_OK);
    check(w[1].value == NTASI_TAS2764_DVC_FLOOR);
}

static void test_power_scripts_capacity_and_args(void)
{
    struct ntasi_tas2764_write w[8];
    size_t count = 0;

    check(ntasi_tas2764_build_sense_arm_script(60, NULL, 8, &count) ==
          NTASI_TAS2764_ERR_ARGUMENT);
    check(ntasi_tas2764_build_sense_arm_script(60, w, 8, NULL) ==
          NTASI_TAS2764_ERR_ARGUMENT);
    check(ntasi_tas2764_build_sense_arm_script(60, w, 2, &count) ==
          NTASI_TAS2764_ERR_CAPACITY);
    check(ntasi_tas2764_build_output_enable_script(60, w, 2, &count) ==
          NTASI_TAS2764_ERR_CAPACITY);
}

static void test_m4_board_inventories(void)
{
    size_t count = 0;
    const struct ntasi_tas2764_amp_desc *amps;

    amps = ntasi_tas2764_amps_for_board("j713", &count);
    check(amps == ntasi_tas2764_j713_amps && count == 4u);
    amps = ntasi_tas2764_amps_for_board("j715", &count);
    check(amps == ntasi_tas2764_j715_amps && count == 6u);
    amps = ntasi_tas2764_amps_for_board("j604", &count);
    check(amps == ntasi_tas2764_j604_amps && count == 6u);
    amps = ntasi_tas2764_amps_for_board("j616s", &count);
    check(amps == ntasi_tas2764_j614_j616_amps && count == 6u);
    amps = ntasi_tas2764_amps_for_board("j616c", &count);
    check(amps == ntasi_tas2764_j614_j616_amps && count == 6u);
    amps = ntasi_tas2764_amps_for_board("j773g", &count);
    check(amps == ntasi_tas2764_j773_amps && count == 1u);
    check(ntasi_tas2764_amps_for_board("unknown", &count) == NULL);
}

int main(void)
{
    test_dvc_clamp();
    test_amp_gain_clamp();
    test_chnl0_value();
    test_audit_rejects_unsafe();
    test_rate_bits();
    test_width_bits();
    test_tdm_cfg3();
    test_sdout_zero_bytes();
    test_init_script_clamp_ordering();
    test_init_script_clamps_a_hostile_request();
    test_init_script_hpf_by_speaker_kind();
    test_init_script_capacity_and_args();
    test_shutdown_script();
    test_sense_arm_script();
    test_output_enable_script();
    test_power_scripts_clamp_a_hostile_request();
    test_power_scripts_capacity_and_args();
    test_j414s_inventory();
    test_m4_board_inventories();
    test_quirks_exclude_the_disabled_two();
    test_bop_presets();
    test_fault_and_temp_decode();

    if (failures != 0) {
        printf("apple-tas2764: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("apple-tas2764: TAS2764/SN012776 contract and safety clamps passed\n");
    return 0;
}
