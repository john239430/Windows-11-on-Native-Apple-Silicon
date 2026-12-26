/* SPDX-License-Identifier: MIT */
/*
 * Apple T8142 / J813 AOP audio pure-C core. See AppleAopT8142Core.h.
 */

#include <string.h>

#include "AppleAopT8142Core.h"

/* ======================================================================== */
/*  Handoff extension                                                       */
/* ======================================================================== */

int ntasi_t8142_handoff_validate(const struct j804_audio_handoff *h,
                                 uint64_t mapped_arena_size)
{
    int rc;
    uint32_t expected_amps;

    if (h == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (h->magic != J804_AUDIO_HANDOFF_MAGIC || h->ext_magic != J813_AUDIO_EXT_MAGIC)
        return NTASI_AOP_ERR_MISMATCH;
    if (h->ext_board_id == J813_AUDIO_BOARD_ID)
        expected_amps = NTASI_T8142_AMP_COUNT;
    else if (h->ext_board_id == J815_AUDIO_BOARD_ID ||
             h->ext_board_id == J704_AUDIO_BOARD_ID)
        expected_amps = NTASI_T8142_J815_AMP_COUNT;
    else
        return NTASI_AOP_ERR_MISMATCH;
    if (h->ext_amp_count != expected_amps)
        return NTASI_AOP_ERR_UNSUPPORTED;
    if ((h->ext_dva_leap_base & (NTASI_T8152_PAGE_SIZE - 1u)) != 0u)
        return NTASI_AOP_ERR_MALFORMED;
    rc = ntasi_t8152_handoff_validate(h, mapped_arena_size);
    return rc;
}

uint64_t ntasi_t8142_handoff_leap_dva(const struct j804_audio_handoff *h)
{
    if (h == NULL)
        return 0u;
    return (h->ext_dva_leap_base != 0u) ? h->ext_dva_leap_base : h->dva_sid0_base;
}

/* ======================================================================== */
/*  Setup-port endpoint map                                                 */
/* ======================================================================== */

void ntasi_t8142_setup_init(struct ntasi_t8142_setup_eps *s)
{
    if (s != NULL)
        memset(s, 0, sizeof(*s));
}

int ntasi_t8142_setup_epmap(struct ntasi_t8142_setup_eps *s, uint64_t word)
{
    uint32_t base;
    uint32_t bit;
    int rc = NTASI_AOP_OK;

    if (s == NULL)
        return NTASI_AOP_ERR_ARGUMENT;

    /* RTKit layout: a 32-endpoint bitmap, its base (in 32s) in bits 32..34. */
    base = (uint32_t)((word >> 32) & 7u) * 32u;
    for (bit = 0u; bit < 32u; bit++) {
        uint32_t ep = base + bit;
        uint32_t k;
        bool dup = false;

        if ((word & (1ULL << bit)) == 0u || ep == 0u)
            continue;
        for (k = 0u; k < s->count; k++) {
            if (s->ep[k] == (uint8_t)ep) {
                dup = true;
                break;
            }
        }
        if (dup)
            continue;
        if (s->count >= NTASI_T8142_SETUP_MAX_EPS) {
            rc = NTASI_AOP_ERR_CAPACITY;
            break;
        }
        s->ep[s->count++] = (uint8_t)ep;
    }
    if ((word & (1ULL << 51)) != 0u)
        s->map_done = true;
    return rc;
}

void ntasi_t8142_setup_mark_ready(struct ntasi_t8142_setup_eps *s, uint8_t ep)
{
    uint32_t k;

    if (s == NULL)
        return;
    for (k = 0u; k < s->count; k++) {
        if (s->ep[k] == ep)
            s->ready_mask |= (1u << k);
    }
}

bool ntasi_t8142_setup_all_ready(const struct ntasi_t8142_setup_eps *s)
{
    uint32_t want;

    if (s == NULL || !s->map_done || s->count == 0u)
        return false;
    want = (s->count >= 32u) ? 0xFFFFFFFFu : ((1u << s->count) - 1u);
    return (s->ready_mask & want) == want;
}

/* ======================================================================== */
/*  PMGR and GPIO                                                           */
/* ======================================================================== */

uint32_t ntasi_t8142_pmgr_mca_offset(uint32_t n)
{
    if (n >= NTASI_T8142_MCA_COUNT)
        return 0u;
    return NTASI_T8142_PMGR_AOP_MCA0_M + n * 8u;
}

bool ntasi_t8142_ap_gpio_can_read(uint32_t pin)
{
    return pin == NTASI_T8142_GPIO_JACK_IRQ || pin == NTASI_T8142_GPIO_AMP_IRQ ||
           pin == NTASI_T8142_GPIO_AMP_SDZ;
}

bool ntasi_t8142_ap_gpio_can_write(uint32_t pin)
{
    return pin == NTASI_T8142_GPIO_AMP_SDZ;
}

bool ntasi_t8142_nub_gpio_can_write(uint32_t pin)
{
    return pin == NTASI_T8142_NUB_GPIO_JACK_RESET;
}

/* ======================================================================== */
/*  t8140 "evolved" ADMAC                                                   */
/* ======================================================================== */

uint32_t ntasi_t8142_admac_chan_base(uint32_t ch)
{
    return (((ch & 1u) != 0u) ? 0xC000u : 0x8000u) + (ch / 2u) * 0x200u;
}

int ntasi_t8142_admac_carveout_word(uint32_t block, uint32_t sram_size_word,
                                    uint32_t *out_word)
{
    uint32_t size = sram_size_word & 0xFFFFu; /* the fields are 16-bit */
    uint32_t base;

    if (out_word == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (block >= 16u)
        return NTASI_AOP_ERR_CAPACITY;
    base = block * NTASI_T8142_ADMAC_SRAM_BLOCK;
    if (size < NTASI_T8142_ADMAC_SRAM_BLOCK || base > size - NTASI_T8142_ADMAC_SRAM_BLOCK)
        return NTASI_AOP_ERR_CAPACITY;
    *out_word = (NTASI_T8142_ADMAC_SRAM_BLOCK << 16) | base;
    return NTASI_AOP_OK;
}

uint32_t ntasi_t8142_admac_bus_width(uint32_t word_bytes, uint32_t frame_words)
{
    uint32_t w;

    switch (word_bytes) {
    case 1u: w = 0x00u; break;
    case 2u: w = 0x01u; break;
    case 4u: w = 0x02u; break;
    default: return NTASI_T8142_ADMAC_BAD_WORD;
    }
    switch (frame_words) {
    case 0u:
    case 1u: break;
    case 2u: w |= 0x10u; break;
    case 4u: w |= 0x20u; break;
    default: return NTASI_T8142_ADMAC_BAD_WORD;
    }
    return w;
}

uint32_t ntasi_t8142_admac_fifoctl_word(uint32_t word_bytes)
{
    return ((0x30u * word_bytes) << 16) | (0x18u * word_bytes);
}

/* ======================================================================== */
/*  J813 four SN012776                                                      */
/* ======================================================================== */

const struct ntasi_tas2764_amp_desc ntasi_t8142_j813_amps[NTASI_T8142_AMP_COUNT] = {
    { "Left Woofer",   0x38u, 3u, 0u,  2u,  0u, NTASI_TAS2764_WOOFER,  0u },
    { "Right Woofer",  0x3Bu, 3u, 1u,  6u,  4u, NTASI_TAS2764_WOOFER,  0u },
    { "Left Tweeter",  0x39u, 3u, 2u, 10u,  8u, NTASI_TAS2764_TWEETER, 0u },
    { "Right Tweeter", 0x3Cu, 3u, 3u, 14u, 12u, NTASI_TAS2764_TWEETER, 0u },
};

const struct ntasi_tas2764_amp_desc ntasi_t8142_j815_amps[NTASI_T8142_J815_AMP_COUNT] = {
    { "Left Woofer 1",  0x38u, 3u, 0u,  2u,  0u, NTASI_TAS2764_WOOFER,  0u },
    { "Right Woofer 1", 0x3Bu, 3u, 1u,  6u,  4u, NTASI_TAS2764_WOOFER,  0u },
    { "Left Tweeter",   0x39u, 3u, 2u, 10u,  8u, NTASI_TAS2764_TWEETER, 0u },
    { "Right Tweeter",  0x3Cu, 3u, 3u, 14u, 12u, NTASI_TAS2764_TWEETER, 0u },
    { "Left Woofer 2",  0x3Au, 3u, 4u, 18u, 16u, NTASI_TAS2764_WOOFER,  0u },
    { "Right Woofer 2", 0x3Du, 3u, 5u, 22u, 20u, NTASI_TAS2764_WOOFER,  0u },
};

const struct ntasi_tas2764_amp_desc ntasi_t8142_j704_amps[NTASI_T8142_J815_AMP_COUNT] = {
    { "Left Woofer 1",  0x38u, 3u, 0u,  2u,  0u, NTASI_TAS2764_WOOFER,  0u },
    { "Right Woofer 1", 0x3Bu, 3u, 1u,  6u,  4u, NTASI_TAS2764_WOOFER,  0u },
    { "Left Woofer 2",  0x39u, 3u, 2u, 10u,  8u, NTASI_TAS2764_WOOFER,  0u },
    { "Right Woofer 2", 0x3Cu, 3u, 3u, 14u, 12u, NTASI_TAS2764_WOOFER,  0u },
    { "Left Tweeter",   0x3Au, 3u, 4u, 18u, 16u, NTASI_TAS2764_TWEETER, 0u },
    { "Right Tweeter",  0x3Du, 3u, 5u, 22u, 20u, NTASI_TAS2764_TWEETER, 0u },
};

static const uint8_t t8142_no_tx_zd[8] = { 0u };

int ntasi_t8142_build_amp_init_script(const struct ntasi_t8142_amp_init_params *params,
                                      struct ntasi_tas2764_write *out,
                                      size_t capacity, size_t *out_count)
{
    struct ntasi_t8152_amp_script_opts opts;
    struct ntasi_t8152_amp_init_params p;
    const struct ntasi_tas2764_amp_desc *table;
    uint32_t limit;

    if (params == NULL || out == NULL || out_count == NULL)
        return NTASI_TAS2764_ERR_ARGUMENT;
    if (params->amp_count == NTASI_T8142_J815_AMP_COUNT) {
        table = (params->board_id == J704_AUDIO_BOARD_ID)
                    ? ntasi_t8142_j704_amps
                    : ntasi_t8142_j815_amps;
        limit = NTASI_T8142_J815_AMP_COUNT;
    } else if (params->amp_count == 0u || params->amp_count == NTASI_T8142_AMP_COUNT) {
        table = ntasi_t8142_j813_amps;
        limit = NTASI_T8142_AMP_COUNT;
    } else {
        return NTASI_TAS2764_ERR_ARGUMENT;
    }
    if (params->amp_index >= limit)
        return NTASI_TAS2764_ERR_ARGUMENT;

    memset(&opts, 0, sizeof(opts));
    opts.amp = &table[params->amp_index];
    opts.default_tx_zd = t8142_no_tx_zd;
    if (params->dc_blk_valid) {
        opts.dc_blk0 = params->dc_blk[0];
        opts.dc_blk1 = params->dc_blk[1];
    } else {
        /* The SN012776's values without the ADT's (Linux tas2764.c). */
        opts.dc_blk0 = 0x01u;
        opts.dc_blk1 = 0x00u;
    }
    opts.fixed_ratio = true;
    opts.clk_cfg = NTASI_T8142_AMP_CLK_CFG_250;

    memset(&p, 0, sizeof(p));
    p.amp_index = params->amp_index;
    p.amp_gain = params->amp_gain;
    p.dvc = NTASI_TAS2764_DVC_LOCKED; /* never anything else at init */
    p.bop_config = params->bop_config;
    p.tx_zd = params->tx_zd;
    return ntasi_t8152_build_amp_init_script_ex(&opts, &p, out, capacity, out_count);
}

bool ntasi_t8142_speaker_output_permitted(uint32_t speaker_audible_reg, bool bop_valid)
{
    /* Exactly 1: a stray nonzero DWORD (0xFFFFFFFF, a typo) is not consent. */
    return speaker_audible_reg == 1u && bop_valid;
}

uint8_t ntasi_t8142_dvc_for_ceiling(int32_t ceiling_cdb, uint32_t dvc_floor)
{
    uint32_t min_dvc = (dvc_floor <= NTASI_TAS2764_DVC_CHIP_MAX)
                           ? dvc_floor
                           : NTASI_TAS2764_DVC_CHIP_MAX;
    uint32_t steps;

    if (ceiling_cdb >= 0)
        return (uint8_t)min_dvc;
    if (ceiling_cdb <= -10000)
        return (uint8_t)NTASI_TAS2764_DVC_LOCKED;

    /* Round toward quieter attenuation (ceiling division by 50 cdB/step). */
    steps = (uint32_t)((-ceiling_cdb + 49) / 50);
    if (steps < min_dvc)
        steps = min_dvc;
    if (steps > NTASI_TAS2764_DVC_LOCKED)
        steps = NTASI_TAS2764_DVC_LOCKED;
    return (uint8_t)steps;
}

void ntasi_t8142_convert_4ch_to_spkr_frames(const uint8_t *src, int32_t *dst_4ch_s32,
                                            size_t frames, uint32_t src_bits)
{
    size_t f;
    uint32_t bytes = src_bits / 8u;

    if (src == NULL || dst_4ch_s32 == NULL || (bytes != 2u && bytes != 3u && bytes != 4u))
        return;
    for (f = 0u; f < frames; f++) {
        /* Reuse the verified S24_LE conversion 2 samples at a time: (LW, RW) then (LT, RT). */
        const uint8_t *frame = src + f * 4u * bytes;
        ntasi_t8152_convert_to_cout_frames(frame, dst_4ch_s32 + f * 4u, 1u, src_bits);
        ntasi_t8152_convert_to_cout_frames(frame + 2u * bytes, dst_4ch_s32 + f * 4u + 2u, 1u,
                                           src_bits);
    }
}

void ntasi_t8142_convert_6ch_to_spkr_frames(const uint8_t *src, int32_t *dst_6ch_s32,
                                            size_t frames, uint32_t src_bits)
{
    size_t f;
    uint32_t bytes = src_bits / 8u;

    if (src == NULL || dst_6ch_s32 == NULL || (bytes != 2u && bytes != 3u && bytes != 4u))
        return;
    for (f = 0u; f < frames; f++) {
        /* Convert 2 samples at a time: (LW1, RW1), (LT, RT), (LW2, RW2). */
        const uint8_t *frame = src + f * 6u * bytes;
        ntasi_t8152_convert_to_cout_frames(frame, dst_6ch_s32 + f * 6u, 1u, src_bits);
        ntasi_t8152_convert_to_cout_frames(frame + 2u * bytes, dst_6ch_s32 + f * 6u + 2u, 1u,
                                           src_bits);
        ntasi_t8152_convert_to_cout_frames(frame + 4u * bytes, dst_6ch_s32 + f * 6u + 4u, 1u,
                                           src_bits);
    }
}

void ntasi_t8142_convert_to_spkr_frames(const uint8_t *src, int32_t *dst_4ch_s32,
                                        size_t frames, uint32_t src_bits)
{
    size_t f;
    uint32_t bytes = src_bits / 8u;

    if (src == NULL || dst_4ch_s32 == NULL || (bytes != 2u && bytes != 3u && bytes != 4u))
        return;
    for (f = 0u; f < frames; f++) {
        int32_t lr[2];
        ntasi_t8152_convert_to_cout_frames(src + f * 2u * bytes, lr, 1u, src_bits);
        dst_4ch_s32[f * 4u + 0u] = lr[0];
        dst_4ch_s32[f * 4u + 1u] = lr[1];
        dst_4ch_s32[f * 4u + 2u] = lr[0];
        dst_4ch_s32[f * 4u + 3u] = lr[1];
    }
}
