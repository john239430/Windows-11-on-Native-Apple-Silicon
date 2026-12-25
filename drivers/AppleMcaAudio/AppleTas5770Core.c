/* SPDX-License-Identifier: MIT */
#include "AppleTas5770Core.h"

const struct ntasi_tas5770_amp_desc
    ntasi_tas5770_j313_amps[NTASI_TAS5770_J313_AMP_COUNT] = {
        {
            .name = "Left",
            .i2c_addr = 0x31u,
            .bus_index = 1u,
            .tdm_slot = 0u,
            .imon_slot = 0u,
            .vmon_slot = 2u,
            .is_right = false,
        },
        {
            .name = "Right",
            .i2c_addr = 0x34u,
            .bus_index = 3u,
            .tdm_slot = 1u,
            .imon_slot = 4u,
            .vmon_slot = 6u,
            .is_right = true,
        },
};

uint8_t ntasi_tas5770_clamp_dvc(unsigned int requested)
{
    if (requested < NTASI_TAS5770_DVC_FLOOR)
        return (uint8_t)NTASI_TAS5770_DVC_FLOOR;
    if (requested > NTASI_TAS5770_DVC_CHIP_MAX)
        return (uint8_t)NTASI_TAS5770_DVC_CHIP_MAX;
    return (uint8_t)requested;
}

uint8_t ntasi_tas5770_dvc_for_ceiling(int32_t ceiling_cdb)
{
    unsigned int attenuation = ceiling_cdb < 0 ? (unsigned int)(-(int64_t)ceiling_cdb) : 0u;

    /* Round toward more attenuation so the register never exceeds the grant. */
    return ntasi_tas5770_clamp_dvc((attenuation + NTASI_TAS5770_DVC_STEP_CDB - 1u) /
                                   NTASI_TAS5770_DVC_STEP_CDB);
}

uint8_t ntasi_tas5770_clamp_amp_gain(unsigned int requested)
{
    if (requested > NTASI_TAS5770_AMP_GAIN_MAX)
        return (uint8_t)NTASI_TAS5770_AMP_GAIN_MAX;
    return (uint8_t)requested;
}

uint8_t ntasi_tas5770_play_cfg0_value(uint8_t current, unsigned int gain_field)
{
    uint8_t clamped = ntasi_tas5770_clamp_amp_gain(gain_field);

    return (uint8_t)((current & ~NTASI_TAS5770_AMP_GAIN_MASK) |
                     (clamped & NTASI_TAS5770_AMP_GAIN_MASK));
}

int ntasi_tas5770_audit_script(const struct ntasi_tas5770_write *writes, size_t count)
{
    size_t i;

    if (writes == NULL && count > 0)
        return NTASI_TAS5770_ERR_ARGUMENT;

    for (i = 0; i < count; i++) {
        const struct ntasi_tas5770_write *w = &writes[i];

        if (w->page == 0u && w->reg == NTASI_TAS5770_REG_DVC) {
            if (w->value < NTASI_TAS5770_DVC_FLOOR ||
                w->value > NTASI_TAS5770_DVC_CHIP_MAX)
                return NTASI_TAS5770_ERR_SAFETY;
        }

        if (w->page == 0u && w->reg == NTASI_TAS5770_REG_PLAY_CFG0) {
            uint8_t gain = (uint8_t)(w->value & NTASI_TAS5770_AMP_GAIN_MASK);

            if (gain > NTASI_TAS5770_AMP_GAIN_MAX)
                return NTASI_TAS5770_ERR_SAFETY;
        }
    }

    return NTASI_TAS5770_OK;
}

int ntasi_tas5770_rate_bits(uint32_t sample_rate, uint8_t *out)
{
    if (out == NULL)
        return NTASI_TAS5770_ERR_ARGUMENT;

    switch (sample_rate) {
    case 44100u:
        *out = (uint8_t)(NTASI_TAS5770_TDM_CFG0_44_1_48KHZ |
                         NTASI_TAS5770_TDM_CFG0_SMP_44_1KHZ);
        return NTASI_TAS5770_OK;
    case 48000u:
        *out = (uint8_t)(NTASI_TAS5770_TDM_CFG0_44_1_48KHZ |
                         NTASI_TAS5770_TDM_CFG0_SMP_48KHZ);
        return NTASI_TAS5770_OK;
    case 88200u:
        *out = (uint8_t)(NTASI_TAS5770_TDM_CFG0_88_2_96KHZ |
                         NTASI_TAS5770_TDM_CFG0_SMP_44_1KHZ);
        return NTASI_TAS5770_OK;
    case 96000u:
        *out = (uint8_t)(NTASI_TAS5770_TDM_CFG0_88_2_96KHZ |
                         NTASI_TAS5770_TDM_CFG0_SMP_48KHZ);
        return NTASI_TAS5770_OK;
    default:
        return NTASI_TAS5770_ERR_RATE;
    }
}

int ntasi_tas5770_word_width_bits(uint32_t bits, uint8_t *out)
{
    if (out == NULL)
        return NTASI_TAS5770_ERR_ARGUMENT;

    switch (bits) {
    case 16u:
        *out = NTASI_TAS5770_TDM_CFG2_RXW_16BITS;
        return NTASI_TAS5770_OK;
    case 24u:
        *out = NTASI_TAS5770_TDM_CFG2_RXW_24BITS;
        return NTASI_TAS5770_OK;
    case 32u:
        *out = NTASI_TAS5770_TDM_CFG2_RXW_32BITS;
        return NTASI_TAS5770_OK;
    default:
        return NTASI_TAS5770_ERR_WIDTH;
    }
}

int ntasi_tas5770_slot_width_bits(uint32_t bits, uint8_t *out)
{
    if (out == NULL)
        return NTASI_TAS5770_ERR_ARGUMENT;

    switch (bits) {
    case 16u:
        *out = NTASI_TAS5770_TDM_CFG2_RXS_16BITS;
        return NTASI_TAS5770_OK;
    case 24u:
        *out = NTASI_TAS5770_TDM_CFG2_RXS_24BITS;
        return NTASI_TAS5770_OK;
    case 32u:
        *out = NTASI_TAS5770_TDM_CFG2_RXS_32BITS;
        return NTASI_TAS5770_OK;
    default:
        return NTASI_TAS5770_ERR_WIDTH;
    }
}

int ntasi_tas5770_tdm_cfg3(uint8_t left_slot, uint8_t right_slot, uint32_t slots,
                           uint8_t *out)
{
    if (out == NULL || slots == 0u)
        return NTASI_TAS5770_ERR_ARGUMENT;
    if (left_slot >= slots || right_slot >= slots || left_slot >= 16u ||
        right_slot >= 16u)
        return NTASI_TAS5770_ERR_SLOT;

    *out = (uint8_t)(((right_slot & 0x0Fu) << 4) | (left_slot & 0x0Fu));
    return NTASI_TAS5770_OK;
}

static void emit(struct ntasi_tas5770_write *buf, size_t *n, uint8_t page,
                 uint8_t reg, uint8_t value)
{
    buf[*n].page = page;
    buf[*n].reg = reg;
    buf[*n].value = value;
    (*n)++;
}

int ntasi_tas5770_build_init_script(const struct ntasi_tas5770_init_params *params,
                                    struct ntasi_tas5770_write *out, size_t capacity,
                                    size_t *out_count)
{
    struct ntasi_tas5770_write tmp[NTASI_TAS5770_MAX_INIT_WRITES];
    size_t n = 0;
    uint8_t rate_bits = 0;
    uint8_t word_bits = 0;
    uint8_t slot_bits = 0;
    uint8_t cfg3 = 0;
    uint8_t dvc;
    uint8_t gain;
    uint8_t scfg;
    int rc;

    if (params == NULL || params->amp == NULL || out == NULL || out_count == NULL)
        return NTASI_TAS5770_ERR_ARGUMENT;

    rc = ntasi_tas5770_rate_bits(params->sample_rate, &rate_bits);
    if (rc != NTASI_TAS5770_OK)
        return rc;
    rc = ntasi_tas5770_word_width_bits(params->sample_width, &word_bits);
    if (rc != NTASI_TAS5770_OK)
        return rc;
    rc = ntasi_tas5770_slot_width_bits(params->slot_width, &slot_bits);
    if (rc != NTASI_TAS5770_OK)
        return rc;
    rc = ntasi_tas5770_tdm_cfg3(params->amp->tdm_slot, params->amp->tdm_slot,
                                params->slots, &cfg3);
    if (rc != NTASI_TAS5770_OK)
        return rc;

    dvc = ntasi_tas5770_clamp_dvc(params->dvc);
    gain = ntasi_tas5770_play_cfg0_value(0x00u, params->amp_gain);
    scfg = params->amp->is_right ? NTASI_TAS5770_TDM_CFG2_SCFG_RIGHT
                                 : NTASI_TAS5770_TDM_CFG2_SCFG_LEFT;

    /* 1. Select page 0 and software-reset. */
    emit(tmp, &n, 0u, NTASI_TAS5770_REG_PAGE, 0x00u);
    emit(tmp, &n, 0u, NTASI_TAS5770_REG_SW_RST, NTASI_TAS5770_RST);

    /* 2. CLAMPS FIRST, before any TDM or interrupt setup. */
    emit(tmp, &n, 0u, NTASI_TAS5770_REG_PLAY_CFG0, gain);
    emit(tmp, &n, 0u, NTASI_TAS5770_REG_DVC, dvc);

    /* 3. Leave in SHUTDOWN with sense ADCs powered down, and engage 200 Hz HPF
     *    in PB_CFG1 (0x04) to protect tiny J313 drivers from sub-bass excursion. */
    emit(tmp, &n, 0u, NTASI_TAS5770_REG_PWR_CTRL,
         (uint8_t)(NTASI_TAS5770_PWR_CTRL_SHUTDOWN |
                   NTASI_TAS5770_PWR_CTRL_ISENSE_PD |
                   NTASI_TAS5770_PWR_CTRL_VSENSE_PD));
    emit(tmp, &n, 0u, NTASI_TAS5770_REG_PLAY_CFG1, NTASI_TAS5770_HPF_200HZ);

    /* 4. Mask non-fatal interrupts; keep OCE/OTE latched for polling. */
    emit(tmp, &n, 0u, NTASI_TAS5770_REG_INT_MASK0, 0xFCu);
    emit(tmp, &n, 0u, NTASI_TAS5770_REG_INT_MASK1, 0xFFu);

    /* 5. TDM format: I2S rising FPOL, 1-bit RX offset, selected slot/width. */
    emit(tmp, &n, 0u, NTASI_TAS5770_REG_TDM_CFG0,
         (uint8_t)(rate_bits | NTASI_TAS5770_TDM_CFG0_FPOL));
    emit(tmp, &n, 0u, NTASI_TAS5770_REG_TDM_CFG1,
         (uint8_t)((1u << NTASI_TAS5770_TDM_CFG1_OFFSET_SHIFT) |
                   NTASI_TAS5770_TDM_CFG1_RX_RISING));
    emit(tmp, &n, 0u, NTASI_TAS5770_REG_TDM_CFG2,
         (uint8_t)(scfg | word_bits | slot_bits));
    emit(tmp, &n, 0u, NTASI_TAS5770_REG_TDM_CFG3, cfg3);

    /* 6. Optional I/V sense slot routing (left off in J313 audio-only atsp). */
    if (params->enable_sense) {
        emit(tmp, &n, 0u, NTASI_TAS5770_REG_TDM_CFG5,
             (uint8_t)(NTASI_TAS5770_TDM_CFG5_VSNS_ENABLE |
                       (params->amp->vmon_slot & NTASI_TAS5770_SENSE_SLOT_MASK)));
        emit(tmp, &n, 0u, NTASI_TAS5770_REG_TDM_CFG6,
             (uint8_t)(NTASI_TAS5770_TDM_CFG6_ISNS_ENABLE |
                       (params->amp->imon_slot & NTASI_TAS5770_SENSE_SLOT_MASK)));
    }

    if (ntasi_tas5770_audit_script(tmp, n) != NTASI_TAS5770_OK)
        return NTASI_TAS5770_ERR_SAFETY;
    if (n > capacity)
        return NTASI_TAS5770_ERR_CAPACITY;

    for (size_t i = 0; i < n; i++)
        out[i] = tmp[i];
    *out_count = n;
    return NTASI_TAS5770_OK;
}

int ntasi_tas5770_build_mute_script(unsigned int dvc, bool enable_sense,
                                    struct ntasi_tas5770_write *out, size_t capacity,
                                    size_t *out_count)
{
    uint8_t pwr = NTASI_TAS5770_PWR_CTRL_MUTE;

    if (out == NULL || out_count == NULL)
        return NTASI_TAS5770_ERR_ARGUMENT;
    if (capacity < 3u)
        return NTASI_TAS5770_ERR_CAPACITY;

    if (!enable_sense)
        pwr |= (uint8_t)(NTASI_TAS5770_PWR_CTRL_ISENSE_PD |
                         NTASI_TAS5770_PWR_CTRL_VSENSE_PD);

    out[0] = (struct ntasi_tas5770_write){0u, NTASI_TAS5770_REG_PAGE, 0x00u};
    out[1] = (struct ntasi_tas5770_write){0u, NTASI_TAS5770_REG_DVC,
                                          ntasi_tas5770_clamp_dvc(dvc)};
    out[2] = (struct ntasi_tas5770_write){0u, NTASI_TAS5770_REG_PWR_CTRL, pwr};
    *out_count = 3u;
    return NTASI_TAS5770_OK;
}

int ntasi_tas5770_build_output_enable_script(unsigned int dvc, bool enable_sense,
                                             struct ntasi_tas5770_write *out,
                                             size_t capacity, size_t *out_count)
{
    uint8_t pwr = NTASI_TAS5770_PWR_CTRL_ACTIVE;

    if (out == NULL || out_count == NULL)
        return NTASI_TAS5770_ERR_ARGUMENT;
    if (capacity < 3u)
        return NTASI_TAS5770_ERR_CAPACITY;

    if (!enable_sense)
        pwr |= (uint8_t)(NTASI_TAS5770_PWR_CTRL_ISENSE_PD |
                         NTASI_TAS5770_PWR_CTRL_VSENSE_PD);

    out[0] = (struct ntasi_tas5770_write){0u, NTASI_TAS5770_REG_PAGE, 0x00u};
    out[1] = (struct ntasi_tas5770_write){0u, NTASI_TAS5770_REG_DVC,
                                          ntasi_tas5770_clamp_dvc(dvc)};
    out[2] = (struct ntasi_tas5770_write){0u, NTASI_TAS5770_REG_PWR_CTRL, pwr};
    *out_count = 3u;
    return NTASI_TAS5770_OK;
}

int ntasi_tas5770_build_shutdown_script(struct ntasi_tas5770_write *out, size_t capacity,
                                        size_t *out_count)
{
    if (out == NULL || out_count == NULL)
        return NTASI_TAS5770_ERR_ARGUMENT;
    if (capacity < 4u)
        return NTASI_TAS5770_ERR_CAPACITY;

    out[0] = (struct ntasi_tas5770_write){0u, NTASI_TAS5770_REG_PAGE, 0x00u};
    out[1] = (struct ntasi_tas5770_write){0u, NTASI_TAS5770_REG_DVC,
                                          NTASI_TAS5770_DVC_LOCKED};
    out[2] = (struct ntasi_tas5770_write){
        0u, NTASI_TAS5770_REG_PWR_CTRL,
        (uint8_t)(NTASI_TAS5770_PWR_CTRL_MUTE | NTASI_TAS5770_PWR_CTRL_ISENSE_PD |
                  NTASI_TAS5770_PWR_CTRL_VSENSE_PD)};
    out[3] = (struct ntasi_tas5770_write){
        0u, NTASI_TAS5770_REG_PWR_CTRL,
        (uint8_t)(NTASI_TAS5770_PWR_CTRL_SHUTDOWN | NTASI_TAS5770_PWR_CTRL_ISENSE_PD |
                  NTASI_TAS5770_PWR_CTRL_VSENSE_PD)};
    *out_count = 4u;
    return NTASI_TAS5770_OK;
}

const char *ntasi_tas5770_latched_fault_name(unsigned int bit)
{
    switch (bit) {
    case 0u: return "over-temperature";
    case 1u: return "over-current";
    case 2u: return "tdm-clock-error";
    case 3u: return "limiter-active";
    case 4u: return "brownout";
    default: return NULL;
    }
}

bool ntasi_tas5770_temp_celsius(uint8_t raw_msb, int *out_celsius)
{
    if (raw_msb == 0u)
        return false;
    if (out_celsius != NULL)
        *out_celsius = (int)raw_msb - 93;
    return true;
}
