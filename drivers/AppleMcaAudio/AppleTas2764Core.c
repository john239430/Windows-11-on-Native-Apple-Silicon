/* SPDX-License-Identifier: MIT */
/*
 * TAS2764 / SN012776 register contract, safety clamps and init-script builder.
 * See AppleTas2764Core.h for provenance and for why the clamps exist.
 */

#include "AppleTas2764Core.h"

/* -- J414s amp inventory ------------------------------------------------- *
 * Addresses and sense slots: t600x-j314-j316.dtsi:261-346.
 * TDM slots: derived in drivers/AppleMcaAudio/README.md section 7 from
 * macaudio_be_assign_tdm() + macaudio_parse_of().  Bus indices reflect
 * i2c1 (left) / i2c3 (right).  The list order matters: it is the codec order
 * of the "Speakers" dai-link, which is what assigns the slots.
 */
const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j414s_amps[NTASI_TAS2764_J414S_AMP_COUNT] = {
        /* backend 0 (MCA cluster 0), mask 0x15 -> slots 0, 2, 4 */
        { "Left Woofer 1",  0x38, 1, 0,  0,  2, NTASI_TAS2764_WOOFER,  0xf0f0f0u },
        { "Left Tweeter",   0x3a, 1, 2,  8, 10, NTASI_TAS2764_TWEETER, 0u },
        { "Left Woofer 2",  0x39, 1, 4, 16, 18, NTASI_TAS2764_WOOFER,  0u },
        /* backend 1 (MCA cluster 1), mask 0x2a -> slots 1, 3, 5 */
        { "Right Woofer 1", 0x3b, 3, 1,  4,  6, NTASI_TAS2764_WOOFER,  0x0f0f0fu },
        { "Right Tweeter",  0x3d, 3, 3, 12, 14, NTASI_TAS2764_TWEETER, 0u },
        { "Right Woofer 2", 0x3c, 3, 5, 20, 22, NTASI_TAS2764_WOOFER,  0u },
};

/* -- M2/M3 MacBook Air 13" (J413, J613) 4-amp inventory ------------------ *
 * Verified from Linux DTS (t8112-j413.dts, t8122-j613.dts). Dual I2C buses
 * (i2c1 left, i2c3 right), 4 SN012776 amps.
 */
const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j413_amps[NTASI_TAS2764_J413_AMP_COUNT] = {
        { "Left Woofer",    0x38, 1, 0,  0,  2, NTASI_TAS2764_WOOFER,  0xf0f0u },
        { "Left Tweeter",   0x39, 1, 2,  8, 10, NTASI_TAS2764_TWEETER, 0u },
        { "Right Woofer",   0x3b, 3, 1,  4,  6, NTASI_TAS2764_WOOFER,  0x0f0fu },
        { "Right Tweeter",  0x3c, 3, 3, 12, 14, NTASI_TAS2764_TWEETER, 0u },
};

/* -- M2/M3 MacBook Air 15" (J415, J615) 6-amp inventory ------------------ *
 * Verified from Linux DTS (t8112-j415.dts, t8122-j615.dts). Note that MBA 15"
 * places Tweeter at 0x39/0x3c and Woofer 2 at 0x3a/0x3d (swapped relative to
 * 14"/16" MacBook Pro).
 */
const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j415_amps[NTASI_TAS2764_J415_AMP_COUNT] = {
        { "Left Woofer 1",  0x38, 1, 0,  0,  2, NTASI_TAS2764_WOOFER,  0xf0f0f0u },
        { "Left Tweeter",   0x39, 1, 2,  8, 10, NTASI_TAS2764_TWEETER, 0u },
        { "Left Woofer 2",  0x3a, 1, 4, 16, 18, NTASI_TAS2764_WOOFER,  0u },
        { "Right Woofer 1", 0x3b, 3, 1,  4,  6, NTASI_TAS2764_WOOFER,  0x0f0f0fu },
        { "Right Tweeter",  0x3c, 3, 3, 12, 14, NTASI_TAS2764_TWEETER, 0u },
        { "Right Woofer 2", 0x3d, 3, 5, 20, 22, NTASI_TAS2764_WOOFER,  0u },
};

/* -- M2 MacBook Pro 13" (J493) 4-amp inventory --------------------------- *
 * Verified from Linux DTS (t8112-j493.dts): front (0x39/0x3c) + rear (0x38/0x3b).
 */
const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j493_amps[NTASI_TAS2764_J493_AMP_COUNT] = {
        { "Left Front",     0x39, 1, 0,  0,  2, NTASI_TAS2764_WOOFER,  0xf0f0u },
        { "Left Rear",      0x38, 1, 2,  8, 10, NTASI_TAS2764_WOOFER,  0u },
        { "Right Front",    0x3c, 3, 1,  4,  6, NTASI_TAS2764_WOOFER,  0x0f0fu },
        { "Right Rear",     0x3b, 3, 3, 12, 14, NTASI_TAS2764_WOOFER,  0u },
};

/* -- M4 family SN012776/TAS2764 amp inventories --------------------------- *
 * Verified from live ADTs and Linux DTS (t8132-j713.dts, t8132-j715.dts,
 * t8132-j604.dts, t8132-j773g.dts, t604x-j614-j616.dtsi).
 * Note: M4 SoCs drive the audio I2S/TDM fabric from AOP + ADMAC rather than
 * AP MCA clusters, while the amps live on AP i2c3 (T8132) or i2c1+i2c3 (T604x).
 */
const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j713_amps[NTASI_TAS2764_J713_AMP_COUNT] = {
        { "Left Woofer",    0x38, 3, 0,  0,  2, NTASI_TAS2764_WOOFER,  0xf0f0f0u },
        { "Right Woofer",   0x3b, 3, 1,  4,  6, NTASI_TAS2764_WOOFER,  0x0f0f0fu },
        { "Left Tweeter",   0x39, 3, 2,  8, 10, NTASI_TAS2764_TWEETER, 0u },
        { "Right Tweeter",  0x3c, 3, 3, 12, 14, NTASI_TAS2764_TWEETER, 0u },
};

const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j715_amps[NTASI_TAS2764_J715_AMP_COUNT] = {
        { "Left Woofer 1",  0x38, 3, 0,  0,  2, NTASI_TAS2764_WOOFER,  0xf0f0f0u },
        { "Right Woofer 1", 0x3b, 3, 1,  4,  6, NTASI_TAS2764_WOOFER,  0x0f0f0fu },
        { "Left Tweeter",   0x39, 3, 2,  8, 10, NTASI_TAS2764_TWEETER, 0u },
        { "Right Tweeter",  0x3c, 3, 3, 12, 14, NTASI_TAS2764_TWEETER, 0u },
        { "Left Woofer 2",  0x3a, 3, 4, 16, 18, NTASI_TAS2764_WOOFER,  0u },
        { "Right Woofer 2", 0x3d, 3, 5, 20, 22, NTASI_TAS2764_WOOFER,  0u },
};

const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j604_amps[NTASI_TAS2764_J604_AMP_COUNT] = {
        { "Left Woofer 1",  0x38, 3, 0,  0,  2, NTASI_TAS2764_WOOFER,  0xf0f0f0u },
        { "Right Woofer 1", 0x3b, 3, 1,  4,  6, NTASI_TAS2764_WOOFER,  0x0f0f0fu },
        { "Left Woofer 2",  0x39, 3, 2,  8, 10, NTASI_TAS2764_WOOFER,  0u },
        { "Right Woofer 2", 0x3c, 3, 3, 12, 14, NTASI_TAS2764_WOOFER,  0u },
        { "Left Tweeter",   0x3a, 3, 4, 16, 18, NTASI_TAS2764_TWEETER, 0u },
        { "Right Tweeter",  0x3d, 3, 5, 20, 22, NTASI_TAS2764_TWEETER, 0u },
};

const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j614_j616_amps[NTASI_TAS2764_J614_J616_AMP_COUNT] = {
        { "Left Woofer 1",  0x38, 1, 0,  0,  2, NTASI_TAS2764_WOOFER,  0xf0f0f0u },
        { "Right Woofer 1", 0x3b, 3, 1,  4,  6, NTASI_TAS2764_WOOFER,  0x0f0f0fu },
        { "Left Woofer 2",  0x39, 1, 2,  8, 10, NTASI_TAS2764_WOOFER,  0u },
        { "Right Woofer 2", 0x3c, 3, 3, 12, 14, NTASI_TAS2764_WOOFER,  0u },
        { "Left Tweeter",   0x3a, 1, 4, 16, 18, NTASI_TAS2764_TWEETER, 0u },
        { "Right Tweeter",  0x3d, 3, 5, 20, 22, NTASI_TAS2764_TWEETER, 0u },
};

const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j773_amps[NTASI_TAS2764_J773_AMP_COUNT] = {
        { "Speaker",        0x38, 3, 0,  0,  2, NTASI_TAS2764_WOOFER,  0u },
};

static int tas2764_streq(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (*a != *b)
            return 0;
        a++;
        b++;
    }
    return *a == *b;
}

const struct ntasi_tas2764_amp_desc *
ntasi_tas2764_amps_for_board(const char *board, size_t *count_out)
{
    if (board == NULL)
        return NULL;
    if (tas2764_streq(board, "j314s") || tas2764_streq(board, "j314c") ||
        tas2764_streq(board, "j316s") || tas2764_streq(board, "j316c") ||
        tas2764_streq(board, "j414s") || tas2764_streq(board, "j414c") ||
        tas2764_streq(board, "j416s") || tas2764_streq(board, "j416c") ||
        tas2764_streq(board, "j504")  ||
        tas2764_streq(board, "j514s") || tas2764_streq(board, "j514c") ||
        tas2764_streq(board, "j514m") || tas2764_streq(board, "j516s") ||
        tas2764_streq(board, "j516c") || tas2764_streq(board, "j516m")) {
        if (count_out != NULL)
            *count_out = NTASI_TAS2764_J414S_AMP_COUNT;
        return ntasi_tas2764_j414s_amps;
    }
    if (tas2764_streq(board, "j413") || tas2764_streq(board, "j613")) {
        if (count_out != NULL)
            *count_out = NTASI_TAS2764_J413_AMP_COUNT;
        return ntasi_tas2764_j413_amps;
    }
    if (tas2764_streq(board, "j415") || tas2764_streq(board, "j615")) {
        if (count_out != NULL)
            *count_out = NTASI_TAS2764_J415_AMP_COUNT;
        return ntasi_tas2764_j415_amps;
    }
    if (tas2764_streq(board, "j493")) {
        if (count_out != NULL)
            *count_out = NTASI_TAS2764_J493_AMP_COUNT;
        return ntasi_tas2764_j493_amps;
    }
    if (tas2764_streq(board, "j713")) {
        if (count_out != NULL)
            *count_out = NTASI_TAS2764_J713_AMP_COUNT;
        return ntasi_tas2764_j713_amps;
    }
    if (tas2764_streq(board, "j715")) {
        if (count_out != NULL)
            *count_out = NTASI_TAS2764_J715_AMP_COUNT;
        return ntasi_tas2764_j715_amps;
    }
    if (tas2764_streq(board, "j604")) {
        if (count_out != NULL)
            *count_out = NTASI_TAS2764_J604_AMP_COUNT;
        return ntasi_tas2764_j604_amps;
    }
    if (tas2764_streq(board, "j614s") || tas2764_streq(board, "j616s") ||
        tas2764_streq(board, "j614c") || tas2764_streq(board, "j616c")) {
        if (count_out != NULL)
            *count_out = NTASI_TAS2764_J614_J616_AMP_COUNT;
        return ntasi_tas2764_j614_j616_amps;
    }
    if (tas2764_streq(board, "j773g") || tas2764_streq(board, "j773s")) {
        if (count_out != NULL)
            *count_out = NTASI_TAS2764_J773_AMP_COUNT;
        return ntasi_tas2764_j773_amps;
    }
    return NULL;
}

/* tas2764.c:586-590, sn012776_bop_presets[] */
const uint8_t ntasi_tas2764_bop_presets[NTASI_TAS2764_BOP_PRESET_COUNT] = {
    0x01, 0x32, 0x02, 0x22, 0x83, 0x2d, 0x80, 0x02, 0x06,
    0x32, 0x46, 0x30, 0x02, 0x06, 0x38, 0x40, 0x30, 0x02,
    0x06, 0x3e, 0x37, 0x30, 0xff, 0xe6,
};

/*
 * tas2764-quirks.h, the six sequences ENABLED_APPLE_QUIRKS == 0x3f selects,
 * in tas2764_quirk_init_sequences[] order (indices 0..5):
 *   0 noise_gate_dis, 1 dmod_rst, 2 conv_vbat_pvdd_mode,
 *   3 unk_seq0, 4 unk_seq1, 5 unk_seq2
 * Bit 6 (thermal_th1_dis, page 1 reg 0x47) and bit 7 (shutdown_dance,
 * page 0 reg 0x07) are NOT selected and must not be added: see the header.
 */
const struct ntasi_tas2764_write
    ntasi_tas2764_quirk_writes[NTASI_TAS2764_QUIRK_WRITE_COUNT] = {
        { 0x00, 0x35, 0xb0 }, /* noise gate disable */
        { 0x00, 0x76, 0x00 }, /* DAC modulator reset when DSP off */
        { 0x00, 0x6b, 0x41 }, /* CONV_VBAT_PVDD_MODE = 1 */
        { 0x01, 0x33, 0x80 }, /* unk_seq0 */
        { 0x01, 0x37, 0x3a },
        { 0x06, 0x14, 0x00 }, /* unk_seq1 */
        { 0x06, 0x15, 0x13 },
        { 0x06, 0x16, 0x52 },
        { 0x06, 0x17, 0x00 },
        { 0x06, 0x18, 0xe4 },
        { 0x06, 0x19, 0x0c },
        { 0x06, 0x16, 0xaa }, /* yes, 0x16 twice: verbatim from the sequence */
        { 0x06, 0x1b, 0x00 },
        { 0x06, 0x1c, 0x12 },
        { 0x06, 0x1d, 0xa0 },
        { 0x06, 0x1e, 0xd8 },
        { 0x06, 0x1f, 0x00 },
        { 0xfd, 0x0d, 0x0d }, /* unk_seq2: open hidden sub-page */
        { 0xfd, 0x6c, 0x02 },
        { 0xfd, 0x6d, 0x0f },
        { 0xfd, 0x0d, 0x00 }, /* close hidden sub-page */
        /* one spare slot keeps NTASI_TAS2764_QUIRK_WRITE_COUNT a round 22 and
         * is a no-op page-0 select, harmless and idempotent */
        { 0x00, 0x00, 0x00 },
};

/* -- clamps ------------------------------------------------------------- */

uint8_t ntasi_tas2764_clamp_dvc(unsigned int requested)
{
    if (requested > NTASI_TAS2764_DVC_CHIP_MAX)
        return NTASI_TAS2764_DVC_CHIP_MAX;
    if (requested < NTASI_TAS2764_DVC_FLOOR)
        return (uint8_t)NTASI_TAS2764_DVC_FLOOR;
    return (uint8_t)requested;
}

uint8_t ntasi_tas2764_clamp_amp_gain(unsigned int requested)
{
    if (requested > NTASI_TAS2764_AMP_GAIN_MAX)
        return (uint8_t)NTASI_TAS2764_AMP_GAIN_MAX;
    return (uint8_t)requested;
}

uint8_t ntasi_tas2764_chnl0_value(uint8_t current, unsigned int gain_field)
{
    unsigned int clamped = ntasi_tas2764_clamp_amp_gain(gain_field);
    unsigned int kept = current & (unsigned int)~NTASI_TAS2764_CHNL_0_GAIN_MASK;
    unsigned int field =
        (clamped << NTASI_TAS2764_CHNL_0_GAIN_SHIFT) & NTASI_TAS2764_CHNL_0_GAIN_MASK;

    return (uint8_t)((kept | field) & 0xffu);
}

int ntasi_tas2764_audit_script_floor(const struct ntasi_tas2764_write *writes, size_t count,
                                     unsigned int dvc_floor)
{
    size_t i;

    if (writes == NULL && count != 0)
        return NTASI_TAS2764_ERR_ARGUMENT;
    if (dvc_floor > NTASI_TAS2764_DVC_CHIP_MAX)
        dvc_floor = NTASI_TAS2764_DVC_CHIP_MAX;

    for (i = 0; i < count; i++) {
        const struct ntasi_tas2764_write *w = &writes[i];

        if (w->page == 0x00 && w->reg == NTASI_TAS2764_REG_DVC) {
            if (w->value < dvc_floor)
                return NTASI_TAS2764_ERR_SAFETY;
        }

        if (w->page == 0x00 && w->reg == NTASI_TAS2764_REG_CHNL_0) {
            unsigned int gain = (unsigned int)((w->value & NTASI_TAS2764_CHNL_0_GAIN_MASK) >>
                                              NTASI_TAS2764_CHNL_0_GAIN_SHIFT);
            if (gain > NTASI_TAS2764_AMP_GAIN_MAX)
                return NTASI_TAS2764_ERR_SAFETY;
        }

        /* The two quirk sequences Asahi deliberately ships disabled. */
        if (w->page == 0x01 && w->reg == 0x47)
            return NTASI_TAS2764_ERR_SAFETY; /* would disable Thermal Threshold 1 */
        if (w->page == 0x00 && w->reg == 0x07)
            return NTASI_TAS2764_ERR_SAFETY; /* SDZ_MODE "shutdown dance" */
    }

    return NTASI_TAS2764_OK;
}

int ntasi_tas2764_audit_script(const struct ntasi_tas2764_write *writes, size_t count)
{
    return ntasi_tas2764_audit_script_floor(writes, count, NTASI_TAS2764_DVC_FLOOR);
}

/* -- encoders ----------------------------------------------------------- */

int ntasi_tas2764_rate_bits(uint32_t sample_rate, uint8_t *out)
{
    uint8_t v;

    if (out == NULL)
        return NTASI_TAS2764_ERR_ARGUMENT;

    switch (sample_rate) {
    case 48000u:
        v = NTASI_TAS2764_TDM_CFG0_SMP_48KHZ | NTASI_TAS2764_TDM_CFG0_44_1_48KHZ;
        break;
    case 44100u:
        v = NTASI_TAS2764_TDM_CFG0_SMP_44_1KHZ | NTASI_TAS2764_TDM_CFG0_44_1_48KHZ;
        break;
    case 96000u:
        v = NTASI_TAS2764_TDM_CFG0_SMP_48KHZ | NTASI_TAS2764_TDM_CFG0_88_2_96KHZ;
        break;
    case 88200u:
        v = NTASI_TAS2764_TDM_CFG0_SMP_44_1KHZ | NTASI_TAS2764_TDM_CFG0_88_2_96KHZ;
        break;
    default:
        return NTASI_TAS2764_ERR_RATE;
    }

    *out = v;
    return NTASI_TAS2764_OK;
}

int ntasi_tas2764_word_width_bits(uint32_t bits, uint8_t *out)
{
    if (out == NULL)
        return NTASI_TAS2764_ERR_ARGUMENT;

    switch (bits) {
    case 16u: *out = NTASI_TAS2764_TDM_CFG2_RXW_16BITS; break;
    case 24u: *out = NTASI_TAS2764_TDM_CFG2_RXW_24BITS; break;
    case 32u: *out = NTASI_TAS2764_TDM_CFG2_RXW_32BITS; break;
    default: return NTASI_TAS2764_ERR_WIDTH;
    }

    return NTASI_TAS2764_OK;
}

int ntasi_tas2764_slot_width_bits(uint32_t bits, uint8_t *out)
{
    if (out == NULL)
        return NTASI_TAS2764_ERR_ARGUMENT;

    switch (bits) {
    case 16u: *out = NTASI_TAS2764_TDM_CFG2_RXS_16BITS; break;
    case 24u: *out = NTASI_TAS2764_TDM_CFG2_RXS_24BITS; break;
    case 32u: *out = NTASI_TAS2764_TDM_CFG2_RXS_32BITS; break;
    default: return NTASI_TAS2764_ERR_WIDTH;
    }

    return NTASI_TAS2764_OK;
}

int ntasi_tas2764_tdm_cfg3(uint8_t left_slot, uint8_t right_slot, uint32_t slots,
                           uint8_t *out)
{
    if (out == NULL)
        return NTASI_TAS2764_ERR_ARGUMENT;

    /* tas2764_set_dai_tdm_slot() rejects slots outside the frame, and the
     * register fields are 4 bits each. */
    if (left_slot > 0x0fu || right_slot > 0x0fu)
        return NTASI_TAS2764_ERR_SLOT;
    if (slots == 0u || left_slot >= slots || right_slot >= slots)
        return NTASI_TAS2764_ERR_SLOT;

    *out = (uint8_t)((uint8_t)(right_slot << NTASI_TAS2764_TDM_CFG3_RIGHT_SHIFT) |
                     (uint8_t)(left_slot & NTASI_TAS2764_TDM_CFG3_LEFT_MASK));
    return NTASI_TAS2764_OK;
}

void ntasi_tas2764_sdout_zero_bytes(uint32_t mask, uint32_t bclk_ratio, uint8_t out[4])
{
    uint32_t nsense_slots = bclk_ratio / 8u;
    uint32_t cropped;
    unsigned int i;

    /* tas2764.c:369-372: cropped = mask & GENMASK(nsense_slots - 1, 0).
     * nsense_slots == 0 would make GENMASK(-1, 0) undefined in C; Linux never
     * reaches that because a zero bclk_ratio never gets here. Be explicit. */
    if (nsense_slots == 0u)
        cropped = 0u;
    else if (nsense_slots >= 32u)
        cropped = mask;
    else
        cropped = mask & ((1u << nsense_slots) - 1u);

    for (i = 0; i < 4u; i++)
        out[i] = (uint8_t)((cropped >> (i * 8u)) & 0xffu);
}

/* -- init script builder ------------------------------------------------ */

struct emit_ctx {
    struct ntasi_tas2764_write *out;
    size_t capacity;
    size_t count;
    bool overflow;
};

static void emit(struct emit_ctx *ctx, uint8_t page, uint8_t reg, uint8_t value)
{
    if (ctx->count >= ctx->capacity) {
        ctx->overflow = true;
        return;
    }
    ctx->out[ctx->count].page = page;
    ctx->out[ctx->count].reg = reg;
    ctx->out[ctx->count].value = value;
    ctx->count++;
}

int ntasi_tas2764_build_init_script(const struct ntasi_tas2764_init_params *params,
                                   struct ntasi_tas2764_write *out, size_t capacity,
                                   size_t *out_count)
{
    struct emit_ctx ctx;
    const struct ntasi_tas2764_amp_desc *amp;
    uint8_t rate_bits = 0, word_bits = 0, slot_bits = 0, cfg3 = 0;
    uint8_t dvc, gain;
    unsigned int i;
    int rc;

    if (params == NULL || out == NULL || out_count == NULL || params->amp == NULL)
        return NTASI_TAS2764_ERR_ARGUMENT;

    amp = params->amp;

    rc = ntasi_tas2764_rate_bits(params->sample_rate, &rate_bits);
    if (rc != NTASI_TAS2764_OK)
        return rc;
    rc = ntasi_tas2764_word_width_bits(params->sample_width, &word_bits);
    if (rc != NTASI_TAS2764_OK)
        return rc;
    rc = ntasi_tas2764_slot_width_bits(params->slot_width, &slot_bits);
    if (rc != NTASI_TAS2764_OK)
        return rc;
    /* Mono amps take the same slot for left and right. */
    rc = ntasi_tas2764_tdm_cfg3(amp->tdm_slot, amp->tdm_slot, params->slots, &cfg3);
    if (rc != NTASI_TAS2764_OK)
        return rc;

    dvc = ntasi_tas2764_clamp_dvc(params->dvc);
    gain = ntasi_tas2764_clamp_amp_gain(params->amp_gain);

    ctx.out = out;
    ctx.capacity = capacity;
    ctx.count = 0;
    ctx.overflow = false;

    /* 1. select page 0 explicitly: we cannot know what page a warm part is on */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_PAGE, 0x00);

    /* 2. software reset */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_SW_RST, NTASI_TAS2764_RST);

    /*
     * 3. CLAMPS FIRST.  Reset leaves CHNL_0 at 0x28 (gain field 0x14, +21 dBV)
     * and DVC at 0x00 (0 dB).  Both are brought inside the safe envelope before
     * anything else is touched, so that an I2C failure part-way through the rest
     * of this script cannot leave the part at reset gain.  Do not move these.
     */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_CHNL_0,
         ntasi_tas2764_chnl0_value(0x00u, gain));
    emit(&ctx, 0x00, NTASI_TAS2764_REG_DVC, dvc);

    /* 4. hold the output stage down, with I/V sense powered down for now */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_PWR_CTRL,
         (uint8_t)(NTASI_TAS2764_PWR_CTRL_SHUTDOWN | NTASI_TAS2764_PWR_CTRL_VSENSE_PD |
                   NTASI_TAS2764_PWR_CTRL_ISENSE_PD));

    /* 5. interrupt masks: unmask group 0 (the fault group), mask the rest.
     *    tas2764.c:733-751 */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_INT_MASK0, 0x00);
    emit(&ctx, 0x00, NTASI_TAS2764_REG_INT_MASK1, 0xff);
    emit(&ctx, 0x00, NTASI_TAS2764_REG_INT_MASK2, 0xff);
    emit(&ctx, 0x00, NTASI_TAS2764_REG_INT_MASK3, 0xff);
    emit(&ctx, 0x00, NTASI_TAS2764_REG_INT_MASK4, 0xff);

    /* 6. I/V sense transmit slots (tas2764_set_ivsense_transmit) */
    if (params->enable_sense) {
        emit(&ctx, 0x00, NTASI_TAS2764_REG_TDM_CFG5,
             (uint8_t)(NTASI_TAS2764_TDM_CFG5_VSNS_ENABLE |
                       (amp->vmon_slot & NTASI_TAS2764_SENSE_SLOT_MASK)));
        emit(&ctx, 0x00, NTASI_TAS2764_REG_TDM_CFG6,
             (uint8_t)(NTASI_TAS2764_TDM_CFG6_ISNS_ENABLE |
                       (amp->imon_slot & NTASI_TAS2764_SENSE_SLOT_MASK)));
    }

    /* 7. SN012776: brown-out protection source and presets */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_PWR_CTRL,
         (uint8_t)(NTASI_TAS2764_PWR_CTRL_SHUTDOWN | NTASI_TAS2764_PWR_CTRL_VSENSE_PD |
                   NTASI_TAS2764_PWR_CTRL_ISENSE_PD | NTASI_TAS2764_PWR_CTRL_BOP_SRC));
    for (i = 0; i < NTASI_TAS2764_BOP_PRESET_COUNT; i++)
        emit(&ctx, 0x00, (uint8_t)(NTASI_TAS2764_REG_BOP_CFG0 + i),
             ntasi_tas2764_bop_presets[i]);

    /* 8. Apple quirks 0..5 */
    if (params->apply_quirks) {
        for (i = 0; i < NTASI_TAS2764_QUIRK_WRITE_COUNT; i++)
            emit(&ctx, ntasi_tas2764_quirk_writes[i].page,
                 ntasi_tas2764_quirk_writes[i].reg,
                 ntasi_tas2764_quirk_writes[i].value);
    }

    /* 9. machine policy: ASI1 Sel = Left, HPF corner, OCE retry.
     *    macaudio_set_speaker(): tweeters get 800 Hz, woofers 2 Hz.  Letting a
     *    tweeter see low frequency content at speaker levels is a mechanical
     *    failure mode, so this is part of the safety envelope, not tuning. */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_TDM_CFG2,
         (uint8_t)(word_bits | slot_bits |
                   (uint8_t)((NTASI_TAS2764_ASI1_SEL_LEFT
                              << NTASI_TAS2764_TDM_CFG2_SCFG_SHIFT) &
                             NTASI_TAS2764_TDM_CFG2_SCFG_MASK)));
    emit(&ctx, 0x00, NTASI_TAS2764_REG_DC_BLK0,
         (amp->kind == NTASI_TAS2764_TWEETER) ? NTASI_TAS2764_HPF_800HZ
                                             : NTASI_TAS2764_HPF_2HZ);
    emit(&ctx, 0x00, NTASI_TAS2764_REG_MISC_CFG1, NTASI_TAS2764_MISC_CFG1_OCE_RETRY);

    /*
     * 10. TDM format.  The machine link format is
     * I2S | CBC_CFC | GATED | IB_IF (macaudio.c:42-45): inverted bit clock and
     * inverted frame clock, CPU is both clock provider.  For the amp
     * (tas2764_set_fmt with IB_IF, then I2S) that yields:
     *   TDM_CFG1.RX edge   = falling
     *   TDM_CFG4.TX edge   = rising
     *   TDM_CFG0.FRAME_START toggled twice (IB_IF then I2S) -> back to 0
     *   rx start slot      = 1  (I2S)
     */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_TDM_CFG1,
         (uint8_t)(NTASI_TAS2764_TDM_CFG1_RX_FALLING |
                   (uint8_t)((1u << NTASI_TAS2764_TDM_CFG1_51_SHIFT) &
                             NTASI_TAS2764_TDM_CFG1_51_MASK)));
    emit(&ctx, 0x00, NTASI_TAS2764_REG_TDM_CFG4, NTASI_TAS2764_TDM_CFG4_TX_RISING);
    emit(&ctx, 0x00, NTASI_TAS2764_REG_TDM_CFG0, rate_bits);
    emit(&ctx, 0x00, NTASI_TAS2764_REG_TDM_CFG3, cfg3);

    /* 11. SDOUT idle-slot zero fill, only on the two bus-keeper amps */
    if (amp->sdout_zero_mask != 0u) {
        uint8_t bytes[4];

        ntasi_tas2764_sdout_zero_bytes(amp->sdout_zero_mask, params->bclk_ratio, bytes);
        for (i = 0; i < 4u; i++)
            emit(&ctx, 0x01, (uint8_t)(NTASI_TAS2764_REG_SDOUT_HIZ_1 + i), bytes[i]);
        emit(&ctx, 0x01, NTASI_TAS2764_REG_SDOUT_HIZ_9,
             NTASI_TAS2764_SDOUT_HIZ_9_FORCE_0_EN);
    }

    /* 12. leave page 0 selected so a subsequent read does not need a hop */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_PAGE, 0x00);

    if (ctx.overflow)
        return NTASI_TAS2764_ERR_CAPACITY;

    /* Belt and braces: the builder must never emit something the audit
     * rejects.  If this ever fires it is a bug in this function, not in the
     * caller, and failing closed is correct. */
    rc = ntasi_tas2764_audit_script(out, ctx.count);
    if (rc != NTASI_TAS2764_OK)
        return rc;

    *out_count = ctx.count;
    return NTASI_TAS2764_OK;
}

/*
 * The resting PWR_CTRL byte with the power-state field replaced and both sense
 * power-down bits cleared.  BOP_SRC is kept because the init script set it and
 * clearing it would silently change which source drives brown-out protection.
 */
static uint8_t tas2764_pwr_ctrl_sense_on(uint8_t state)
{
    return (uint8_t)((state & NTASI_TAS2764_PWR_CTRL_MASK) |
                     NTASI_TAS2764_PWR_CTRL_BOP_SRC);
}

static int tas2764_build_power_script(unsigned int dvc, unsigned int dvc_floor, uint8_t state,
                                      struct ntasi_tas2764_write *out,
                                      size_t capacity, size_t *out_count)
{
    struct emit_ctx ctx;
    unsigned int clamped;
    int rc;

    if (out == NULL || out_count == NULL)
        return NTASI_TAS2764_ERR_ARGUMENT;

    if (dvc_floor > NTASI_TAS2764_DVC_CHIP_MAX)
        dvc_floor = NTASI_TAS2764_DVC_CHIP_MAX;
    clamped = dvc;
    if (clamped > NTASI_TAS2764_DVC_CHIP_MAX)
        clamped = NTASI_TAS2764_DVC_CHIP_MAX;
    if (clamped < dvc_floor)
        clamped = dvc_floor;

    ctx.out = out;
    ctx.capacity = capacity;
    ctx.count = 0;
    ctx.overflow = false;

    emit(&ctx, 0x00, NTASI_TAS2764_REG_PAGE, 0x00);
    /* Clamp first, always.  This is the same ordering rule as the init script:
     * the attenuation is in place before the part can make a sound, not after. */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_DVC, (uint8_t)clamped);
    emit(&ctx, 0x00, NTASI_TAS2764_REG_PWR_CTRL, tas2764_pwr_ctrl_sense_on(state));

    if (ctx.overflow)
        return NTASI_TAS2764_ERR_CAPACITY;

    rc = ntasi_tas2764_audit_script_floor(out, ctx.count, dvc_floor);
    if (rc != NTASI_TAS2764_OK)
        return rc;

    *out_count = ctx.count;
    return NTASI_TAS2764_OK;
}

int ntasi_tas2764_build_sense_arm_script(unsigned int dvc,
                                         struct ntasi_tas2764_write *out,
                                         size_t capacity, size_t *out_count)
{
    return tas2764_build_power_script(dvc, NTASI_TAS2764_DVC_FLOOR,
                                      NTASI_TAS2764_PWR_CTRL_MUTE, out,
                                      capacity, out_count);
}

int ntasi_tas2764_build_output_enable_script(unsigned int dvc,
                                             struct ntasi_tas2764_write *out,
                                             size_t capacity, size_t *out_count)
{
    return ntasi_tas2764_build_output_enable_script_floor(dvc, NTASI_TAS2764_DVC_FLOOR,
                                                          out, capacity, out_count);
}

int ntasi_tas2764_build_output_enable_script_floor(unsigned int dvc,
                                                   unsigned int dvc_floor,
                                                   struct ntasi_tas2764_write *out,
                                                   size_t capacity, size_t *out_count)
{
    return tas2764_build_power_script(dvc, dvc_floor, NTASI_TAS2764_PWR_CTRL_ACTIVE,
                                      out, capacity, out_count);
}

int ntasi_tas2764_build_shutdown_script(struct ntasi_tas2764_write *out, size_t capacity,
                                        size_t *out_count)
{
    struct emit_ctx ctx;

    if (out == NULL || out_count == NULL)
        return NTASI_TAS2764_ERR_ARGUMENT;

    ctx.out = out;
    ctx.capacity = capacity;
    ctx.count = 0;
    ctx.overflow = false;

    emit(&ctx, 0x00, NTASI_TAS2764_REG_PAGE, 0x00);
    /* Re-assert the digital clamp before changing power state, so the part can
     * never be brought up loud by a subsequent partial sequence. */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_DVC, NTASI_TAS2764_DVC_LOCKED);
    /* ACTIVE -> MUTE; caller sleeps 6-7 ms here for the output ramp */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_PWR_CTRL, NTASI_TAS2764_PWR_CTRL_MUTE);
    /* MUTE -> SHUTDOWN; caller sleeps 2-3 ms afterwards */
    emit(&ctx, 0x00, NTASI_TAS2764_REG_PWR_CTRL,
         (uint8_t)(NTASI_TAS2764_PWR_CTRL_SHUTDOWN | NTASI_TAS2764_PWR_CTRL_VSENSE_PD |
                   NTASI_TAS2764_PWR_CTRL_ISENSE_PD));

    if (ctx.overflow)
        return NTASI_TAS2764_ERR_CAPACITY;

    *out_count = ctx.count;
    return NTASI_TAS2764_OK;
}

const char *ntasi_tas2764_latched_fault_name(unsigned int bit)
{
    /* tas2764.c's own INT_LTCH0 strings. */
    switch (bit) {
    case 0: return "over temperature";
    case 1: return "over current";
    case 2: return "bad TDM clock";
    case 3: return "limiter active";
    case 4: return "PVDD below limiter inflection point";
    case 5: return "limiter max attenuation";
    case 6: return "BOP infinite hold";
    case 7: return "BOP mute";
    default: return NULL;
    }
}

bool ntasi_tas2764_temp_celsius(uint8_t raw, int *out_celsius)
{
    if (raw == 0u)
        return false; /* no reading yet */
    if (out_celsius != NULL)
        *out_celsius = (int)raw - 93;
    return true;
}
