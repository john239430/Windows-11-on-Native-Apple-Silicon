/* SPDX-License-Identifier: MIT */
/*
 * CS42L84 jack-codec register contract.  See AppleCs42l84Core.h for the
 * provenance statement and the reason the output half is deliberately absent.
 */

#include "AppleCs42l84Core.h"

/* ------------------------------------------------------------- helpers -- */

static int cs42l84_emit(struct ntasi_cs42l84_write *out, size_t capacity,
                        size_t *count, uint16_t reg, uint8_t mask, uint8_t value)
{
    if (out == NULL || count == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }
    if (*count >= capacity) {
        return NTASI_CS42L84_ERR_CAPACITY;
    }
    out[*count].reg = reg;
    out[*count].mask = mask;
    out[*count].value = (uint8_t)(value & mask);
    (*count)++;
    return NTASI_CS42L84_OK;
}

#define EMIT(reg, mask, value)                                                    \
    do {                                                                          \
        int rc_ = cs42l84_emit(out, capacity, &n, (uint16_t)(reg),                \
                               (uint8_t)(mask), (uint8_t)(value));                \
        if (rc_ != NTASI_CS42L84_OK) {                                            \
            return rc_;                                                           \
        }                                                                         \
    } while (0)

static uint8_t cs42l84_field(uint8_t value, uint8_t mask, uint8_t shift)
{
    return (uint8_t)((uint8_t)(value << shift) & mask);
}

static uint8_t cs42l84_clamp(uint8_t value, uint8_t maximum)
{
    return (value > maximum) ? maximum : value;
}

/* ------------------------------------------------------------ identity -- */

uint32_t ntasi_cs42l84_decode_devid(const uint8_t bytes[3])
{
    if (bytes == NULL) {
        return 0u;
    }
    return ((uint32_t)bytes[0] << 12) | ((uint32_t)bytes[1] << 4) |
           ((uint32_t)bytes[2] >> 4);
}

/* ------------------------------------------------------------ clocking -- */

/*
 * The per-BCLK PLL settings.  These are chip programming facts, reproduced as
 * data: for every bit clock the part can be fed, what MCLK it should synthesise
 * and how.  The two "use_pll == 0" rows are the cases where BCLK already is a
 * usable MCLK and the PLL is bypassed entirely.
 */
const struct ntasi_cs42l84_pll_params
    ntasi_cs42l84_pll_table[NTASI_CS42L84_PLL_TABLE_LEN] = {
    {  2822400u, 1u, 0u, 0x40u, 0x000000u, 0x03u, 0x10u, 11289600u },
    {  3072000u, 1u, 0u, 0x40u, 0x000000u, 0x03u, 0x10u, 12288000u },
    {  5644800u, 1u, 0u, 0x40u, 0x000000u, 0x03u, 0x10u, 11289600u },
    {  6144000u, 1u, 1u, 0x40u, 0x000000u, 0x03u, 0x10u, 12288000u },
    { 11289600u, 0u, 0u, 0x00u, 0x000000u, 0x00u, 0x00u, 11289600u },
    { 12288000u, 0u, 0u, 0x00u, 0x000000u, 0x00u, 0x00u, 12288000u },
    { 24576000u, 1u, 3u, 0x40u, 0x000000u, 0x03u, 0x10u, 12288000u },
};

int ntasi_cs42l84_pll_lookup(uint32_t bclk,
                             const struct ntasi_cs42l84_pll_params **out)
{
    size_t i;

    if (out == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }
    for (i = 0; i < NTASI_CS42L84_PLL_TABLE_LEN; i++) {
        if (ntasi_cs42l84_pll_table[i].bclk == bclk) {
            *out = &ntasi_cs42l84_pll_table[i];
            return NTASI_CS42L84_OK;
        }
    }
    return NTASI_CS42L84_ERR_BCLK;
}

int ntasi_cs42l84_mclk_freq_bits(uint32_t mclk_int, uint8_t *out)
{
    if (out == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }
    switch (mclk_int) {
    case 12000000u: *out = NTASI_CS42L84_CCM_MCLK_F_12MHZ; return NTASI_CS42L84_OK;
    case 24000000u: *out = NTASI_CS42L84_CCM_MCLK_F_24MHZ; return NTASI_CS42L84_OK;
    case 12288000u: *out = NTASI_CS42L84_CCM_MCLK_F_12_288MHZ; return NTASI_CS42L84_OK;
    case 24576000u: *out = NTASI_CS42L84_CCM_MCLK_F_24_576MHZ; return NTASI_CS42L84_OK;
    default: return NTASI_CS42L84_ERR_BCLK;
    }
}

int ntasi_cs42l84_samp_rate_code(uint32_t sample_rate, uint8_t *out)
{
    if (out == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }
    switch (sample_rate) {
    case 44100u:  *out = NTASI_CS42L84_SAMP_RATE_44K1; return NTASI_CS42L84_OK;
    case 48000u:  *out = NTASI_CS42L84_SAMP_RATE_48K; return NTASI_CS42L84_OK;
    case 88200u:  *out = NTASI_CS42L84_SAMP_RATE_88K2; return NTASI_CS42L84_OK;
    case 96000u:  *out = NTASI_CS42L84_SAMP_RATE_96K; return NTASI_CS42L84_OK;
    case 176400u: *out = NTASI_CS42L84_SAMP_RATE_176K4; return NTASI_CS42L84_OK;
    case 192000u: *out = NTASI_CS42L84_SAMP_RATE_192K; return NTASI_CS42L84_OK;
    default: return NTASI_CS42L84_ERR_RATE;
    }
}

int ntasi_cs42l84_fsync_regs(uint32_t bclk, uint32_t sample_rate,
                             uint8_t *out_ctl2, uint8_t *out_ctl3)
{
    uint32_t fsync;

    if (out_ctl2 == NULL || out_ctl3 == NULL || sample_rate == 0u) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }

    fsync = bclk / sample_rate;
    if (fsync * sample_rate != bclk || (fsync % 2u) != 0u || fsync == 0u) {
        return NTASI_CS42L84_ERR_BCLK;
    }
    /* 7 bits in CTL2 (shifted up by one) plus 5 bits in CTL3 == 12 bits. */
    if (fsync >= (1u << 12)) {
        return NTASI_CS42L84_ERR_BCLK;
    }

    *out_ctl2 = cs42l84_field((uint8_t)(fsync & 0x7Fu),
                              NTASI_CS42L84_ASP_FSYNC_CTL2_PERIOD_LO_MASK,
                              NTASI_CS42L84_ASP_FSYNC_CTL2_PERIOD_LO_SHIFT);
    *out_ctl3 = (uint8_t)((fsync >> 7) & NTASI_CS42L84_ASP_FSYNC_CTL3_PERIOD_HI_MASK);
    return NTASI_CS42L84_OK;
}

/* ------------------------------------------------------------- auditor -- */

int ntasi_cs42l84_audit_script(const struct ntasi_cs42l84_write *writes,
                               size_t count)
{
    size_t i;

    if (writes == NULL && count != 0u) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }

    for (i = 0; i < count; i++) {
        const struct ntasi_cs42l84_write *w = &writes[i];
        uint8_t effective = (uint8_t)(w->value & w->mask);

        switch (w->reg) {
        case NTASI_CS42L84_REG_DAC_CTL1:
            if ((effective & NTASI_CS42L84_DAC_CTL1_UNMUTE) != 0u) {
                return NTASI_CS42L84_ERR_SAFETY;
            }
            break;
        case NTASI_CS42L84_REG_MSM_BLOCK_EN2:
            /* Powering the DAC block is only ever a step towards output. */
            if ((w->mask & NTASI_CS42L84_MSM_BLOCK_EN2_DAC) != 0u &&
                (effective & NTASI_CS42L84_MSM_BLOCK_EN2_DAC) != 0u) {
                return NTASI_CS42L84_ERR_SAFETY;
            }
            break;
        case NTASI_CS42L84_REG_ASP_RX_EN:
            if (effective != 0u) {
                return NTASI_CS42L84_ERR_SAFETY;
            }
            break;
        case NTASI_CS42L84_REG_BUS_DAC_SRC:
            /* Anything but "both DAC inputs blank" feeds the output stage. */
            if (effective != 0u) {
                return NTASI_CS42L84_ERR_SAFETY;
            }
            break;
        case NTASI_CS42L84_REG_DAC_CTL2:
        case NTASI_CS42L84_REG_DAC_A_VOL_LOW:
        case NTASI_CS42L84_REG_DAC_A_VOL_HIGH:
        case NTASI_CS42L84_REG_DAC_B_VOL_LOW:
        case NTASI_CS42L84_REG_DAC_B_VOL_HIGH:
            return NTASI_CS42L84_ERR_SAFETY;
        default:
            break;
        }
    }

    return NTASI_CS42L84_OK;
}

#define CS42L84_HEADPHONE_DAC_ROUTE \
    ((uint8_t)((NTASI_CS42L84_SRC_ASP_RX_CH2 << 4u) | NTASI_CS42L84_SRC_ASP_RX_CH1))
#define CS42L84_HEADPHONE_POWER \
    ((uint8_t)(NTASI_CS42L84_MSM_BLOCK_EN2_ASP | NTASI_CS42L84_MSM_BLOCK_EN2_BUS | \
               NTASI_CS42L84_MSM_BLOCK_EN2_DAC))
/* Signed 9-bit 0.5 dB/step DAC volume: 0x000 = 0.0 dB unity gain (no digital boost). */
#define CS42L84_HEADPHONE_VOLUME_LOW  0x00u
#define CS42L84_HEADPHONE_VOLUME_HIGH 0x00u

int ntasi_cs42l84_audit_headphone_script(const struct ntasi_cs42l84_write *writes,
                                         size_t count)
{
    size_t i;

    if (writes == NULL && count != 0u) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }

    for (i = 0; i < count; i++) {
        const struct ntasi_cs42l84_write *w = &writes[i];

        if (ntasi_cs42l84_audit_script(w, 1u) == NTASI_CS42L84_OK) {
            continue;
        }
        switch (w->reg) {
        case NTASI_CS42L84_REG_DAC_CTL1:
            if (w->mask == NTASI_CS42L84_DAC_CTL1_UNMUTE &&
                w->value == NTASI_CS42L84_DAC_CTL1_UNMUTE) {
                continue;
            }
            break;
        case NTASI_CS42L84_REG_MSM_BLOCK_EN2:
            if ((w->mask == CS42L84_HEADPHONE_POWER ||
                 w->mask == NTASI_CS42L84_MSM_BLOCK_EN2_DAC) &&
                w->value == w->mask) {
                continue;
            }
            break;
        case NTASI_CS42L84_REG_ASP_RX_EN:
            if (w->mask == NTASI_CS42L84_ASP_RX_STEREO && w->value == w->mask) {
                continue;
            }
            break;
        case NTASI_CS42L84_REG_BUS_DAC_SRC:
            if (w->mask == 0xFFu && w->value == CS42L84_HEADPHONE_DAC_ROUTE) {
                continue;
            }
            break;
        case NTASI_CS42L84_REG_DAC_A_VOL_LOW:
        case NTASI_CS42L84_REG_DAC_B_VOL_LOW:
            if (w->mask == 0xFFu && w->value == CS42L84_HEADPHONE_VOLUME_LOW) {
                continue;
            }
            break;
        case NTASI_CS42L84_REG_DAC_A_VOL_HIGH:
        case NTASI_CS42L84_REG_DAC_B_VOL_HIGH:
            if (w->mask == 0x01u && w->value == CS42L84_HEADPHONE_VOLUME_HIGH) {
                continue;
            }
            break;
        default:
            break;
        }
        return NTASI_CS42L84_ERR_SAFETY;
    }

    return NTASI_CS42L84_OK;
}

/* ------------------------------------------------------ script builders -- */

int ntasi_cs42l84_build_init_script(struct ntasi_cs42l84_write *out,
                                    size_t capacity, size_t *out_count)
{
    size_t n = 0;

    if (out == NULL || out_count == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }

    /*
     * Park the clock tree first.  Whatever iBoot or macOS left running, this
     * makes the starting state knowable: internal RC oscillator, PLL off,
     * reference clock off.
     */
    EMIT(NTASI_CS42L84_REG_CCM_CTL1, 0xFFu, NTASI_CS42L84_CCM_CTL1_RCO);
    EMIT(NTASI_CS42L84_REG_PLL_CTL1, NTASI_CS42L84_PLL_CTL1_EN, 0x00u);
    EMIT(NTASI_CS42L84_REG_CCM_CTL4, NTASI_CS42L84_CCM_CTL4_REFCLK_EN, 0x00u);

    /* I2S, not TDM, and a soft/zero-cross headphone volume ramp policy.  The
     * HP volume control itself is never touched by this driver. */
    EMIT(NTASI_CS42L84_REG_ASP_CTL, NTASI_CS42L84_ASP_CTL_TDM_MODE, 0x00u);
    EMIT(NTASI_CS42L84_REG_HP_VOL_CTL,
         NTASI_CS42L84_HP_VOL_CTL_SOFT | NTASI_CS42L84_HP_VOL_CTL_ZERO_CROSS,
         NTASI_CS42L84_HP_VOL_CTL_ZERO_CROSS);

    /*
     * Slot starts.  Channel 1 begins at slot 0 on the leading edge; channel 2
     * begins at slot 0 on the trailing edge, which is how this part expresses
     * "the second half of an I2S frame".  Both RX and TX channels are given the
     * same geometry even though only TX CH1 is ever enabled here.
     */
    EMIT(NTASI_CS42L84_REG_ASP_RX_CH1_CTL1,
         NTASI_CS42L84_ASP_CHx_CTL1_EDGE | NTASI_CS42L84_ASP_CHx_CTL1_SLOT_START_MASK,
         0x00u);
    EMIT(NTASI_CS42L84_REG_ASP_RX_CH1_CTL2,
         NTASI_CS42L84_ASP_CHx_CTL2_SLOT_START_MASK, 0x00u);
    EMIT(NTASI_CS42L84_REG_ASP_RX_CH2_CTL1,
         NTASI_CS42L84_ASP_CHx_CTL1_EDGE | NTASI_CS42L84_ASP_CHx_CTL1_SLOT_START_MASK,
         NTASI_CS42L84_ASP_CHx_CTL1_EDGE);
    EMIT(NTASI_CS42L84_REG_ASP_RX_CH2_CTL2,
         NTASI_CS42L84_ASP_CHx_CTL2_SLOT_START_MASK, 0x00u);
    EMIT(NTASI_CS42L84_REG_ASP_TX_CH1_CTL1,
         NTASI_CS42L84_ASP_CHx_CTL1_EDGE | NTASI_CS42L84_ASP_CHx_CTL1_SLOT_START_MASK,
         0x00u);
    EMIT(NTASI_CS42L84_REG_ASP_TX_CH1_CTL2,
         NTASI_CS42L84_ASP_CHx_CTL2_SLOT_START_MASK, 0x00u);
    EMIT(NTASI_CS42L84_REG_ASP_TX_CH2_CTL1,
         NTASI_CS42L84_ASP_CHx_CTL1_EDGE | NTASI_CS42L84_ASP_CHx_CTL1_SLOT_START_MASK,
         NTASI_CS42L84_ASP_CHx_CTL1_EDGE);
    EMIT(NTASI_CS42L84_REG_ASP_TX_CH2_CTL2,
         NTASI_CS42L84_ASP_CHx_CTL2_SLOT_START_MASK, 0x00u);

    /*
     * Routing.  Asahi's defaults wire the DAC to the two ASP receive channels;
     * we blank both instead, so even a stray ASP_RX_EN could not reach the
     * headphone amplifier.  SDOUT1 takes the ADC, which is the capture path.
     */
    EMIT(NTASI_CS42L84_REG_BUS_DAC_SRC, 0xFFu, 0x00u);
    EMIT(NTASI_CS42L84_REG_BUS_ASP_TX_SRC, 0xFFu,
         (uint8_t)(NTASI_CS42L84_SRC_ADC << NTASI_CS42L84_BUS_ASP_TX_SRC_CH1_SHIFT));
    EMIT(NTASI_CS42L84_REG_ASP_RX_EN, 0xFFu, 0x00u);
    EMIT(NTASI_CS42L84_REG_ASP_TX_EN, 0xFFu, 0x00u);
    EMIT(NTASI_CS42L84_REG_MSM_BLOCK_EN2, 0xFFu, 0x00u);

    /* --- plug detection -------------------------------------------------- */

    EMIT(NTASI_CS42L84_REG_MIC_DET_CTL4, NTASI_CS42L84_MIC_DET_CTL4_LATCH_TO_VP,
         NTASI_CS42L84_MIC_DET_CTL4_LATCH_TO_VP);
    EMIT(NTASI_CS42L84_REG_TIP_SENSE_CTL2, NTASI_CS42L84_TIP_SENSE_CTL2_MODE_MASK,
         cs42l84_field(NTASI_CS42L84_TIP_SENSE_MODE_SHORT_DET,
                       NTASI_CS42L84_TIP_SENSE_CTL2_MODE_MASK,
                       NTASI_CS42L84_TIP_SENSE_CTL2_MODE_SHIFT));
    EMIT(NTASI_CS42L84_REG_RING_SENSE_CTL,
         NTASI_CS42L84_RING_SENSE_CTL_INV | NTASI_CS42L84_RING_SENSE_CTL_UNK1 |
             NTASI_CS42L84_RING_SENSE_CTL_RISETIME_MASK |
             NTASI_CS42L84_RING_SENSE_CTL_FALLTIME_MASK,
         (uint8_t)(NTASI_CS42L84_RING_SENSE_CTL_INV |
                   NTASI_CS42L84_RING_SENSE_CTL_UNK1 |
                   NTASI_CS42L84_DEBOUNCE_125MS |
                   cs42l84_field(NTASI_CS42L84_DEBOUNCE_125MS,
                                 NTASI_CS42L84_RING_SENSE_CTL_FALLTIME_MASK,
                                 NTASI_CS42L84_RING_SENSE_CTL_FALLTIME_SHIFT)));
    /* Tip rise is debounced far harder than fall: a plug being pushed in
     * bounces, a plug being pulled out does not. */
    EMIT(NTASI_CS42L84_REG_TIP_SENSE_CTL,
         NTASI_CS42L84_TIP_SENSE_CTL_INV |
             NTASI_CS42L84_TIP_SENSE_CTL_RISETIME_MASK |
             NTASI_CS42L84_TIP_SENSE_CTL_FALLTIME_MASK,
         (uint8_t)(NTASI_CS42L84_TIP_SENSE_CTL_INV |
                   NTASI_CS42L84_DEBOUNCE_500MS |
                   cs42l84_field(NTASI_CS42L84_DEBOUNCE_125MS,
                                 NTASI_CS42L84_TIP_SENSE_CTL_FALLTIME_MASK,
                                 NTASI_CS42L84_TIP_SENSE_CTL_FALLTIME_SHIFT)));
    EMIT(NTASI_CS42L84_REG_MSM_BLOCK_EN3, NTASI_CS42L84_MSM_BLOCK_EN3_TR_SENSE,
         NTASI_CS42L84_MSM_BLOCK_EN3_TR_SENSE);

    EMIT(NTASI_CS42L84_REG_MIC_DET_CTL1,
         NTASI_CS42L84_MIC_DET_CTL1_HS_DET_LEVEL_MASK, NTASI_CS42L84_HS_DET_LEVEL);

    /* HSBIAS starts disconnected from both HS3 and HS4. */
    EMIT(NTASI_CS42L84_REG_HS_SWITCH_CTL, 0xFFu,
         NTASI_CS42L84_HS_SWITCH_REF_HS3 | NTASI_CS42L84_HS_SWITCH_REF_HS4 |
             NTASI_CS42L84_HS_SWITCH_HSB_FILT_HS3 |
             NTASI_CS42L84_HS_SWITCH_HSB_FILT_HS4 |
             NTASI_CS42L84_HS_SWITCH_GNDHS_HS3 | NTASI_CS42L84_HS_SWITCH_GNDHS_HS4);
    EMIT(NTASI_CS42L84_REG_HS_DET_CTL2,
         NTASI_CS42L84_HS_DET_CTL2_SET_MASK | NTASI_CS42L84_HS_DET_CTL2_CTL_MASK,
         cs42l84_field(2u, NTASI_CS42L84_HS_DET_CTL2_SET_MASK,
                       NTASI_CS42L84_HS_DET_CTL2_SET_SHIFT));
    EMIT(NTASI_CS42L84_REG_HS_CLAMP_DISABLE, 0x01u, 0x01u);

    /* Ring-sense interrupts stay masked until a tip plug is seen. */
    EMIT(NTASI_CS42L84_REG_TSRS_PLUG_INT_MASK, NTASI_CS42L84_TSRS_PLUG_VAL_MASK,
         ntasi_cs42l84_int_mask_value(true));

    *out_count = n;
    return ntasi_cs42l84_audit_script(out, n);
}

int ntasi_cs42l84_build_hs_detect_phase1(struct ntasi_cs42l84_write *out,
                                         size_t capacity, size_t *out_count)
{
    size_t n = 0;

    if (out == NULL || out_count == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }

    /* HSBIAS to 2.7 V, detect mode 0, and power the mic level detector. */
    EMIT(NTASI_CS42L84_REG_MISC_DET_CTL,
         NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_MASK |
             NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_MASK,
         cs42l84_field(NTASI_CS42L84_HSBIAS_2V7,
                       NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_MASK,
                       NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_SHIFT));
    EMIT(NTASI_CS42L84_REG_MISC_DET_CTL,
         NTASI_CS42L84_MISC_DET_CTL_PDN_MIC_LVL_DET, 0x00u);

    *out_count = n;
    return ntasi_cs42l84_audit_script(out, n);
}

int ntasi_cs42l84_build_hs_detect_phase2(struct ntasi_cs42l84_write *out,
                                         size_t capacity, size_t *out_count)
{
    size_t n = 0;

    if (out == NULL || out_count == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }

    /*
     * Connect HSBIAS in the CTIA wiring (the common one; OMTP would need the
     * HS3/HS4 roles swapped, which this driver does not attempt to detect --
     * an OMTP headset will read as a bare headphone, which is the safe answer).
     */
    EMIT(NTASI_CS42L84_REG_HS_SWITCH_CTL, 0xFFu,
         NTASI_CS42L84_HS_SWITCH_REF_HS3 | NTASI_CS42L84_HS_SWITCH_HSB_FILT_HS3 |
             NTASI_CS42L84_HS_SWITCH_GNDHS_HS3 | NTASI_CS42L84_HS_SWITCH_HSB_HS4);
    EMIT(NTASI_CS42L84_REG_HS_DET_CTL2, NTASI_CS42L84_HS_DET_CTL2_SET_MASK, 0x00u);
    EMIT(NTASI_CS42L84_REG_MISC_DET_CTL,
         NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_MASK,
         cs42l84_field(3u, NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_MASK,
                       NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_SHIFT));

    *out_count = n;
    return ntasi_cs42l84_audit_script(out, n);
}

enum ntasi_cs42l84_hs_type ntasi_cs42l84_hs_type_from_status(uint8_t status,
                                                             bool *out_drop_bias)
{
    uint8_t code = (uint8_t)(status & NTASI_CS42L84_HS_DET_STATUS2_MASK);
    bool drop = (code == 0u || code == 3u);

    if (out_drop_bias != NULL) {
        *out_drop_bias = drop;
    }
    /* 0b10 == "load": something is drawing the bias, i.e. a microphone. */
    return (code == 2u) ? NTASI_CS42L84_HS_HEADSET : NTASI_CS42L84_HS_HEADPHONE;
}

int ntasi_cs42l84_build_hs_revert(struct ntasi_cs42l84_write *out,
                                  size_t capacity, size_t *out_count)
{
    size_t n = 0;

    if (out == NULL || out_count == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }

    EMIT(NTASI_CS42L84_REG_MISC_DET_CTL,
         NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_MASK |
             NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_MASK |
             NTASI_CS42L84_MISC_DET_CTL_PDN_MIC_LVL_DET,
         (uint8_t)(cs42l84_field(NTASI_CS42L84_HSBIAS_0V0,
                                 NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_MASK,
                                 NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_SHIFT) |
                   NTASI_CS42L84_MISC_DET_CTL_PDN_MIC_LVL_DET));
    EMIT(NTASI_CS42L84_REG_HS_SWITCH_CTL, 0xFFu,
         NTASI_CS42L84_HS_SWITCH_REF_HS3 | NTASI_CS42L84_HS_SWITCH_REF_HS4 |
             NTASI_CS42L84_HS_SWITCH_HSB_FILT_HS3 |
             NTASI_CS42L84_HS_SWITCH_HSB_FILT_HS4 |
             NTASI_CS42L84_HS_SWITCH_GNDHS_HS3 | NTASI_CS42L84_HS_SWITCH_GNDHS_HS4);
    EMIT(NTASI_CS42L84_REG_HS_DET_CTL2, NTASI_CS42L84_HS_DET_CTL2_SET_MASK,
         cs42l84_field(2u, NTASI_CS42L84_HS_DET_CTL2_SET_MASK,
                       NTASI_CS42L84_HS_DET_CTL2_SET_SHIFT));

    *out_count = n;
    return ntasi_cs42l84_audit_script(out, n);
}

uint8_t ntasi_cs42l84_tip_state(uint8_t plug_status)
{
    return (uint8_t)((plug_status &
                      (NTASI_CS42L84_TS_PLUG | NTASI_CS42L84_TS_UNPLUG)) >>
                     NTASI_CS42L84_TS_PLUG_SHIFT);
}

uint8_t ntasi_cs42l84_ring_state(uint8_t plug_status)
{
    return (uint8_t)((plug_status &
                      (NTASI_CS42L84_RS_PLUG | NTASI_CS42L84_RS_UNPLUG)) >>
                     NTASI_CS42L84_RS_PLUG_SHIFT);
}

uint8_t ntasi_cs42l84_int_mask_value(bool mask_ring_sense)
{
    return mask_ring_sense
               ? (uint8_t)(NTASI_CS42L84_RS_PLUG | NTASI_CS42L84_RS_UNPLUG)
               : 0u;
}

static int cs42l84_build_stream_start(const struct ntasi_cs42l84_capture_params *p,
                                      bool headphones, struct ntasi_cs42l84_write *out,
                                      size_t capacity, size_t *out_count,
                                      size_t *out_split)
{
    const struct ntasi_cs42l84_pll_params *pll = NULL;
    uint8_t rate_code = 0;
    uint8_t mclk_f = 0;
    uint8_t fsync_lo = 0;
    uint8_t fsync_hi = 0;
    size_t n = 0;
    int rc;

    if (p == NULL || out == NULL || out_count == NULL || out_split == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }
    if (p->sample_width != 16u && p->sample_width != 24u && p->sample_width != 32u) {
        return NTASI_CS42L84_ERR_WIDTH;
    }

    rc = ntasi_cs42l84_samp_rate_code(p->sample_rate, &rate_code);
    if (rc != NTASI_CS42L84_OK) {
        return rc;
    }
    rc = ntasi_cs42l84_pll_lookup(p->bclk, &pll);
    if (rc != NTASI_CS42L84_OK) {
        return rc;
    }
    rc = ntasi_cs42l84_mclk_freq_bits(pll->mclk_int, &mclk_f);
    if (rc != NTASI_CS42L84_OK) {
        return rc;
    }
    rc = ntasi_cs42l84_fsync_regs(p->bclk, p->sample_rate, &fsync_lo, &fsync_hi);
    if (rc != NTASI_CS42L84_OK) {
        return rc;
    }

    /* --- frame geometry -------------------------------------------------- */

    EMIT(NTASI_CS42L84_REG_ASP_FSYNC_CTL2,
         NTASI_CS42L84_ASP_FSYNC_CTL2_PERIOD_LO_MASK, fsync_lo);
    EMIT(NTASI_CS42L84_REG_ASP_FSYNC_CTL3,
         NTASI_CS42L84_ASP_FSYNC_CTL3_PERIOD_HI_MASK, fsync_hi);
    EMIT(NTASI_CS42L84_REG_CCM_SAMP_RATE, 0xFFu, rate_code);
    if (headphones) {
        /* Keep muted while latching stereo DAC volume atomically under FRZ_CTL. */
        EMIT(NTASI_CS42L84_REG_DAC_CTL1, NTASI_CS42L84_DAC_CTL1_UNMUTE, 0x00u);
        EMIT(NTASI_CS42L84_REG_FRZ_CTL, NTASI_CS42L84_FRZ_CTL_ENGAGE,
             NTASI_CS42L84_FRZ_CTL_ENGAGE);
        EMIT(NTASI_CS42L84_REG_DAC_A_VOL_LOW, 0xFFu, CS42L84_HEADPHONE_VOLUME_LOW);
        EMIT(NTASI_CS42L84_REG_DAC_A_VOL_HIGH, 0x01u, CS42L84_HEADPHONE_VOLUME_HIGH);
        EMIT(NTASI_CS42L84_REG_DAC_B_VOL_LOW, 0xFFu, CS42L84_HEADPHONE_VOLUME_LOW);
        EMIT(NTASI_CS42L84_REG_DAC_B_VOL_HIGH, 0x01u, CS42L84_HEADPHONE_VOLUME_HIGH);
        EMIT(NTASI_CS42L84_REG_FRZ_CTL, NTASI_CS42L84_FRZ_CTL_ENGAGE, 0x00u);

        EMIT(NTASI_CS42L84_REG_ASP_RX_CH1_WIDTH, 0xFFu, (uint8_t)(p->sample_width - 1u));
        EMIT(NTASI_CS42L84_REG_ASP_RX_CH2_WIDTH, 0xFFu, (uint8_t)(p->sample_width - 1u));
        EMIT(NTASI_CS42L84_REG_BUS_DAC_SRC, 0xFFu, CS42L84_HEADPHONE_DAC_ROUTE);
        EMIT(NTASI_CS42L84_REG_MSM_BLOCK_EN2, CS42L84_HEADPHONE_POWER,
             CS42L84_HEADPHONE_POWER);
        EMIT(NTASI_CS42L84_REG_ASP_CTL, NTASI_CS42L84_ASP_CTL_BCLK_EN,
             NTASI_CS42L84_ASP_CTL_BCLK_EN);
        EMIT(NTASI_CS42L84_REG_ASP_RX_EN, NTASI_CS42L84_ASP_RX_STEREO,
             NTASI_CS42L84_ASP_RX_STEREO);
    } else {
        /* The width registers hold "bits - 1". */
        EMIT(NTASI_CS42L84_REG_ASP_TX_CH1_WIDTH, 0xFFu, (uint8_t)(p->sample_width - 1u));
        EMIT(NTASI_CS42L84_REG_ASP_TX_CH2_WIDTH, 0xFFu, (uint8_t)(p->sample_width - 1u));

        /* --- the analogue capture chain ---------------------------------- */

        EMIT(NTASI_CS42L84_REG_ADC_CTL1,
             NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_MASK | NTASI_CS42L84_ADC_CTL1_PGA_GAIN_MASK,
             (uint8_t)(cs42l84_field(cs42l84_clamp(p->preamp_gain,
                                                   NTASI_CS42L84_ADC_PREAMP_GAIN_MAX),
                                     NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_MASK,
                                     NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_SHIFT) |
                       cs42l84_clamp(p->pga_gain, NTASI_CS42L84_ADC_PGA_GAIN_MAX)));
        EMIT(NTASI_CS42L84_REG_ADC_CTL4, NTASI_CS42L84_ADC_CTL4_HPF_EN,
             p->hpf_enable ? NTASI_CS42L84_ADC_CTL4_HPF_EN : 0u);

        EMIT(NTASI_CS42L84_REG_BUS_ASP_TX_SRC, 0xFFu,
             (uint8_t)(NTASI_CS42L84_SRC_ADC << NTASI_CS42L84_BUS_ASP_TX_SRC_CH1_SHIFT));
        /*
         * Block enables.  ADC + BUS + ASP only: the DAC bit is never set, which
         * ntasi_cs42l84_audit_script() enforces independently of this line.
         */
        EMIT(NTASI_CS42L84_REG_MSM_BLOCK_EN2,
             NTASI_CS42L84_MSM_BLOCK_EN2_ASP | NTASI_CS42L84_MSM_BLOCK_EN2_BUS |
                 NTASI_CS42L84_MSM_BLOCK_EN2_ADC,
             NTASI_CS42L84_MSM_BLOCK_EN2_ASP | NTASI_CS42L84_MSM_BLOCK_EN2_BUS |
                 NTASI_CS42L84_MSM_BLOCK_EN2_ADC);
        EMIT(NTASI_CS42L84_REG_ASP_CTL, NTASI_CS42L84_ASP_CTL_BCLK_EN,
             NTASI_CS42L84_ASP_CTL_BCLK_EN);
        EMIT(NTASI_CS42L84_REG_ASP_TX_EN, NTASI_CS42L84_ASP_TX_EN_CH1,
             NTASI_CS42L84_ASP_TX_EN_CH1);
    }

    /* --- clocking, part one: reference clock and the PLL ----------------- */

    EMIT(NTASI_CS42L84_REG_CCM_CTL4, NTASI_CS42L84_CCM_CTL4_REFCLK_EN,
         NTASI_CS42L84_CCM_CTL4_REFCLK_EN);

    if (pll->use_pll != 0u) {
        EMIT(NTASI_CS42L84_REG_CCM_CTL3, NTASI_CS42L84_CCM_CTL3_REFCLK_DIV_MASK,
             cs42l84_field(pll->bclk_prediv, NTASI_CS42L84_CCM_CTL3_REFCLK_DIV_MASK,
                           NTASI_CS42L84_CCM_CTL3_REFCLK_DIV_SHIFT));
        EMIT(NTASI_CS42L84_REG_PLL_DIV_INT, 0xFFu, pll->div_int);
        EMIT(NTASI_CS42L84_REG_PLL_DIV_FRAC0, 0xFFu, (uint8_t)(pll->div_frac & 0xFFu));
        EMIT(NTASI_CS42L84_REG_PLL_DIV_FRAC1, 0xFFu,
             (uint8_t)((pll->div_frac >> 8) & 0xFFu));
        EMIT(NTASI_CS42L84_REG_PLL_DIV_FRAC2, 0xFFu,
             (uint8_t)((pll->div_frac >> 16) & 0xFFu));
        EMIT(NTASI_CS42L84_REG_PLL_CTL1, NTASI_CS42L84_PLL_CTL1_MODE_MASK,
             cs42l84_field(pll->mode, NTASI_CS42L84_PLL_CTL1_MODE_MASK,
                           NTASI_CS42L84_PLL_CTL1_MODE_SHIFT));
        EMIT(NTASI_CS42L84_REG_PLL_DIVOUT, 0xFFu, pll->divout);
        EMIT(NTASI_CS42L84_REG_PLL_CTL1, NTASI_CS42L84_PLL_CTL1_EN,
             NTASI_CS42L84_PLL_CTL1_EN);
    }

    /*
     * SPLIT.  The caller must poll PLL_LOCK_STATUS here when use_pll is set;
     * switching MCLK_SRC before the PLL is locked is what the glitchless
     * switch logic cannot survive.
     */
    *out_split = n;

    /* --- clocking, part two: the glitchless MCLK switch ------------------ */

    EMIT(NTASI_CS42L84_REG_CCM_CTL1,
         NTASI_CS42L84_CCM_CTL1_MCLK_SRC_MASK | NTASI_CS42L84_CCM_CTL1_MCLK_FREQ_MASK,
         (uint8_t)((pll->use_pll != 0u ? NTASI_CS42L84_CCM_CTL1_MCLK_SRC_PLL
                                       : NTASI_CS42L84_CCM_CTL1_MCLK_SRC_BCLK) |
                   cs42l84_field(mclk_f, NTASI_CS42L84_CCM_CTL1_MCLK_FREQ_MASK,
                                 NTASI_CS42L84_CCM_CTL1_MCLK_FREQ_SHIFT)));

    *out_count = n;
    return headphones ? ntasi_cs42l84_audit_headphone_script(out, n)
                      : ntasi_cs42l84_audit_script(out, n);
}

int ntasi_cs42l84_build_capture_start(const struct ntasi_cs42l84_capture_params *p,
                                      struct ntasi_cs42l84_write *out,
                                      size_t capacity, size_t *out_count,
                                      size_t *out_split)
{
    return cs42l84_build_stream_start(p, false, out, capacity, out_count, out_split);
}

int ntasi_cs42l84_build_headphone_start(struct ntasi_cs42l84_write *out,
                                        size_t capacity, size_t *out_count,
                                        size_t *out_split)
{
    const struct ntasi_cs42l84_capture_params p = {
        .sample_rate = 48000u,
        .sample_width = 32u,
        .bclk = 3072000u,
    };

    return cs42l84_build_stream_start(&p, true, out, capacity, out_count, out_split);
}

int ntasi_cs42l84_build_headphone_enable(struct ntasi_cs42l84_write *out,
                                         size_t capacity, size_t *out_count)
{
    size_t n = 0;

    if (out == NULL || out_count == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }

    EMIT(NTASI_CS42L84_REG_DAC_CTL1, NTASI_CS42L84_DAC_CTL1_UNMUTE, 0x00u);
    EMIT(NTASI_CS42L84_REG_FRZ_CTL, NTASI_CS42L84_FRZ_CTL_ENGAGE,
         NTASI_CS42L84_FRZ_CTL_ENGAGE);
    EMIT(NTASI_CS42L84_REG_DAC_A_VOL_LOW, 0xFFu, CS42L84_HEADPHONE_VOLUME_LOW);
    EMIT(NTASI_CS42L84_REG_DAC_A_VOL_HIGH, 0x01u, CS42L84_HEADPHONE_VOLUME_HIGH);
    EMIT(NTASI_CS42L84_REG_DAC_B_VOL_LOW, 0xFFu, CS42L84_HEADPHONE_VOLUME_LOW);
    EMIT(NTASI_CS42L84_REG_DAC_B_VOL_HIGH, 0x01u, CS42L84_HEADPHONE_VOLUME_HIGH);
    EMIT(NTASI_CS42L84_REG_FRZ_CTL, NTASI_CS42L84_FRZ_CTL_ENGAGE, 0x00u);

    EMIT(NTASI_CS42L84_REG_ASP_RX_CH1_WIDTH, 0xFFu, 31u);
    EMIT(NTASI_CS42L84_REG_ASP_RX_CH2_WIDTH, 0xFFu, 31u);
    EMIT(NTASI_CS42L84_REG_BUS_DAC_SRC, 0xFFu, CS42L84_HEADPHONE_DAC_ROUTE);
    EMIT(NTASI_CS42L84_REG_MSM_BLOCK_EN2, NTASI_CS42L84_MSM_BLOCK_EN2_DAC,
         NTASI_CS42L84_MSM_BLOCK_EN2_DAC);
    EMIT(NTASI_CS42L84_REG_ASP_RX_EN, NTASI_CS42L84_ASP_RX_STEREO,
         NTASI_CS42L84_ASP_RX_STEREO);

    *out_count = n;
    return ntasi_cs42l84_audit_headphone_script(out, n);
}

int ntasi_cs42l84_build_headphone_stop(struct ntasi_cs42l84_write *out,
                                       size_t capacity, size_t *out_count)
{
    size_t n = 0;

    if (out == NULL || out_count == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }

    /* Always release FRZ_CTL first in case an earlier volume script failed mid-transfer. */
    EMIT(NTASI_CS42L84_REG_FRZ_CTL, NTASI_CS42L84_FRZ_CTL_ENGAGE, 0x00u);
    EMIT(NTASI_CS42L84_REG_DAC_CTL1, NTASI_CS42L84_DAC_CTL1_UNMUTE, 0x00u);
    EMIT(NTASI_CS42L84_REG_ASP_RX_EN, NTASI_CS42L84_ASP_RX_STEREO, 0x00u);
    EMIT(NTASI_CS42L84_REG_MSM_BLOCK_EN2, NTASI_CS42L84_MSM_BLOCK_EN2_DAC, 0x00u);
    EMIT(NTASI_CS42L84_REG_BUS_DAC_SRC, 0xFFu, 0x00u);

    *out_count = n;
    return ntasi_cs42l84_audit_script(out, n);
}

int ntasi_cs42l84_build_capture_enable(const struct ntasi_cs42l84_capture_params *p,
                                       struct ntasi_cs42l84_write *out,
                                       size_t capacity, size_t *out_count)
{
    size_t n = 0;

    if (p == NULL || out == NULL || out_count == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }
    if (p->sample_width != 16u && p->sample_width != 24u && p->sample_width != 32u) {
        return NTASI_CS42L84_ERR_WIDTH;
    }

    EMIT(NTASI_CS42L84_REG_ASP_TX_CH1_WIDTH, 0xFFu, (uint8_t)(p->sample_width - 1u));
    EMIT(NTASI_CS42L84_REG_ASP_TX_CH2_WIDTH, 0xFFu, (uint8_t)(p->sample_width - 1u));
    EMIT(NTASI_CS42L84_REG_ADC_CTL1,
         NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_MASK | NTASI_CS42L84_ADC_CTL1_PGA_GAIN_MASK,
         (uint8_t)(cs42l84_field(cs42l84_clamp(p->preamp_gain,
                                               NTASI_CS42L84_ADC_PREAMP_GAIN_MAX),
                                 NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_MASK,
                                 NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_SHIFT) |
                   cs42l84_clamp(p->pga_gain, NTASI_CS42L84_ADC_PGA_GAIN_MAX)));
    EMIT(NTASI_CS42L84_REG_ADC_CTL4, NTASI_CS42L84_ADC_CTL4_HPF_EN,
         p->hpf_enable ? NTASI_CS42L84_ADC_CTL4_HPF_EN : 0u);
    EMIT(NTASI_CS42L84_REG_BUS_ASP_TX_SRC, 0xFFu,
         (uint8_t)(NTASI_CS42L84_SRC_ADC << NTASI_CS42L84_BUS_ASP_TX_SRC_CH1_SHIFT));
    EMIT(NTASI_CS42L84_REG_MSM_BLOCK_EN2, NTASI_CS42L84_MSM_BLOCK_EN2_ADC,
         NTASI_CS42L84_MSM_BLOCK_EN2_ADC);
    EMIT(NTASI_CS42L84_REG_ASP_TX_EN, NTASI_CS42L84_ASP_TX_EN_CH1,
         NTASI_CS42L84_ASP_TX_EN_CH1);

    *out_count = n;
    return ntasi_cs42l84_audit_script(out, n);
}

int ntasi_cs42l84_build_capture_disable(struct ntasi_cs42l84_write *out,
                                        size_t capacity, size_t *out_count)
{
    size_t n = 0;

    if (out == NULL || out_count == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }

    EMIT(NTASI_CS42L84_REG_ASP_TX_EN, NTASI_CS42L84_ASP_TX_EN_CH1, 0x00u);
    EMIT(NTASI_CS42L84_REG_MSM_BLOCK_EN2, NTASI_CS42L84_MSM_BLOCK_EN2_ADC, 0x00u);

    *out_count = n;
    return ntasi_cs42l84_audit_script(out, n);
}

int ntasi_cs42l84_build_capture_stop(struct ntasi_cs42l84_write *out,
                                     size_t capacity, size_t *out_count)
{
    size_t n = 0;

    if (out == NULL || out_count == NULL) {
        return NTASI_CS42L84_ERR_ARGUMENT;
    }

    EMIT(NTASI_CS42L84_REG_ASP_TX_EN, NTASI_CS42L84_ASP_TX_EN_CH1, 0x00u);
    EMIT(NTASI_CS42L84_REG_MSM_BLOCK_EN2,
         NTASI_CS42L84_MSM_BLOCK_EN2_ASP | NTASI_CS42L84_MSM_BLOCK_EN2_BUS |
             NTASI_CS42L84_MSM_BLOCK_EN2_ADC,
         0x00u);
    EMIT(NTASI_CS42L84_REG_ASP_CTL, NTASI_CS42L84_ASP_CTL_BCLK_EN, 0x00u);

    /* Disconnect the PLL before stopping it: the same ordering rule as the
     * start path, in reverse. */
    EMIT(NTASI_CS42L84_REG_CCM_CTL1, 0xFFu, NTASI_CS42L84_CCM_CTL1_RCO);
    EMIT(NTASI_CS42L84_REG_PLL_CTL1, NTASI_CS42L84_PLL_CTL1_EN, 0x00u);
    EMIT(NTASI_CS42L84_REG_CCM_CTL4, NTASI_CS42L84_CCM_CTL4_REFCLK_EN, 0x00u);

    *out_count = n;
    return ntasi_cs42l84_audit_script(out, n);
}
