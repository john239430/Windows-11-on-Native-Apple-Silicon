/* SPDX-License-Identifier: MIT */
#include "AppleSmcGpioCore.h"

#include <string.h>

/* Linux hex_asc: lowercase hex digits (include/linux/hex.h), the exact
 * table macsmc_gpio_key()'s hex_asc_hi/hex_asc_lo index. */
static const char hex_digits[16] = {
    '0', '1', '2', '3', '4', '5', '6', '7',
    '8', '9', 'a', 'b', 'c', 'd', 'e', 'f',
};

bool ntasi_smcgpio_pin_valid(uint32_t pin)
{
    return pin < NTASI_SMCGPIO_TOTAL_PINS;
}

bool ntasi_smcgpio_pin_allowed_in_mask(uint32_t pin, uint64_t allowed_mask)
{
    if (!ntasi_smcgpio_pin_valid(pin))
        return false;
    return (allowed_mask & (UINT64_C(1) << pin)) != 0;
}

bool ntasi_smcgpio_pin_allowed(uint32_t pin)
{
    return ntasi_smcgpio_pin_allowed_in_mask(pin, NTASI_SMCGPIO_ALLOWED_MASK);
}

int ntasi_smcgpio_key_for_pin_format(uint32_t pin, uint32_t format,
                                     uint32_t *key)
{
    uint32_t base;

    if (key == NULL)
        return NTASI_SMCGPIO_ERR_ARGUMENT;
    *key = 0;
    if (!ntasi_smcgpio_pin_valid(pin))
        return NTASI_SMCGPIO_ERR_ARGUMENT;
    if (format == NTASI_SMCGPIO_KEY_FORMAT_GPIO)
        base = (uint32_t)'P';
    else if (format == NTASI_SMCGPIO_KEY_FORMAT_LOW_GPIO)
        base = (uint32_t)'p';
    else
        return NTASI_SMCGPIO_ERR_ARGUMENT;

    /* macsmc_gpio_key (gpio-macsmc.c:92-95):
     * base_key | hex_asc_hi(offset) << 8 | hex_asc_lo(offset), with
     * base_key = _SMC_KEY("gP\0\0") (:254, :287) for apple,smc-gpio or
     * _SMC_KEY("gp\0\0") (:291) for apple,smc-low-gpio. */
    *key = ((uint32_t)'g' << 24) | (base << 16) |
           ((uint32_t)(uint8_t)hex_digits[(pin >> 4) & 0xFu] << 8) |
           (uint32_t)(uint8_t)hex_digits[pin & 0xFu];
    return NTASI_SMCGPIO_OK;
}

int ntasi_smcgpio_key_for_pin(uint32_t pin, uint32_t *key)
{
    return ntasi_smcgpio_key_for_pin_format(
        pin, NTASI_SMCGPIO_KEY_FORMAT_GPIO, key);
}

int ntasi_smcgpio_key_format_parse(const char *text, uint32_t *format)
{
    if (format == NULL)
        return NTASI_SMCGPIO_ERR_ARGUMENT;
    *format = NTASI_SMCGPIO_KEY_FORMAT_GPIO;
    if (text == NULL)
        return NTASI_SMCGPIO_ERR_ARGUMENT;
    if (strcmp(text, "gP%02x") == 0)
        return NTASI_SMCGPIO_OK;
    if (strcmp(text, "gp%02x") == 0) {
        *format = NTASI_SMCGPIO_KEY_FORMAT_LOW_GPIO;
        return NTASI_SMCGPIO_OK;
    }
    return NTASI_SMCGPIO_ERR_REFUSED;
}

int ntasi_smcgpio_mtp_reset_mask(uint32_t pin, uint32_t *mask)
{
    if (mask == NULL)
        return NTASI_SMCGPIO_ERR_ARGUMENT;
    *mask = 0;
    if (pin >= 32u || !ntasi_smcgpio_pin_allowed(pin))
        return NTASI_SMCGPIO_ERR_REFUSED;
    *mask = UINT32_C(1) << pin;
    return NTASI_SMCGPIO_OK;
}

int ntasi_smcgpio_mtp_reset_mask_any(uint32_t pin, uint32_t *mask)
{
    if (mask == NULL)
        return NTASI_SMCGPIO_ERR_ARGUMENT;
    *mask = 0;
    if (pin >= 32u)
        return NTASI_SMCGPIO_ERR_REFUSED;
    *mask = UINT32_C(1) << pin;
    return NTASI_SMCGPIO_OK;
}

uint32_t ntasi_smcgpio_output_command(bool level)
{
    return NTASI_SMCGPIO_CMD_OUTPUT | (level ? UINT32_C(1) : UINT32_C(0));
}

bool ntasi_smcgpio_key_crosscheck(uint32_t pin, uint32_t independent_key)
{
    uint32_t algorithmic;

    if (ntasi_smcgpio_key_for_pin(pin, &algorithmic) != NTASI_SMCGPIO_OK)
        return false;
    return algorithmic == independent_key;
}

bool ntasi_smcgpio_diag_preprocess_owns(uint32_t ioctl_code,
                                        bool has_file_object,
                                        size_t file_name_bytes)
{
    /*
     * Own exactly the case GpioClx refuses by construction (see the header
     * for the measured routing): the diagnostic IOCTL on a plain
     * device-interface open, recognizable by its empty remaining file name.
     * A resource-hub connection open always carries the 16-hex-digit
     * connection id as its file name, so it never matches, and GpioClx's
     * working connection-handle dispatch stays untouched.
     */
    if (ioctl_code != NTASI_SMCGPIO_DIAG_IOCTL)
        return false;
    if (!has_file_object)
        return false;
    return file_name_bytes == 0;
}

int ntasi_smcgpio_plan_mask_write_allowed(uint64_t set_mask,
                                          uint64_t clear_mask,
                                          uint64_t connected_mask,
                                          uint64_t allowed_mask,
                                          struct ntasi_smcgpio_op *ops,
                                          size_t capacity,
                                          size_t *count)
{
    uint64_t touched = set_mask | clear_mask;
    size_t emitted = 0;
    uint32_t pin;

    if (ops == NULL || count == NULL)
        return NTASI_SMCGPIO_ERR_ARGUMENT;
    *count = 0;
    if (touched == 0)
        return NTASI_SMCGPIO_ERR_ARGUMENT;

    /* Refuse before planning anything: a request that names one bad pin
     * must not drive its good pins either. */
    if ((set_mask & clear_mask) != 0)
        return NTASI_SMCGPIO_ERR_REFUSED;
    if ((touched & ~connected_mask) != 0)
        return NTASI_SMCGPIO_ERR_REFUSED;
    if ((touched & ~allowed_mask) != 0)
        return NTASI_SMCGPIO_ERR_REFUSED;
    if ((connected_mask & ~allowed_mask) != 0)
        return NTASI_SMCGPIO_ERR_REFUSED;

    for (pin = 0; pin < NTASI_SMCGPIO_TOTAL_PINS; ++pin) {
        uint64_t bit = UINT64_C(1) << pin;

        if ((touched & bit) == 0)
            continue;
        if (emitted == capacity)
            return NTASI_SMCGPIO_ERR_ARGUMENT;
        ops[emitted].pin = (uint8_t)pin;
        ops[emitted].level = (set_mask & bit) != 0;
        emitted++;
    }
    *count = emitted;
    return NTASI_SMCGPIO_OK;
}

int ntasi_smcgpio_plan_mask_write(uint64_t set_mask,
                                  uint64_t clear_mask,
                                  uint64_t connected_mask,
                                  struct ntasi_smcgpio_op *ops,
                                  size_t capacity,
                                  size_t *count)
{
    return ntasi_smcgpio_plan_mask_write_allowed(
        set_mask, clear_mask, connected_mask, NTASI_SMCGPIO_ALLOWED_MASK,
        ops, capacity, count);
}

int ntasi_smc_plan_charge_limit(uint32_t percent,
                                bool chwa_present, uint8_t chwa_size,
                                bool chls_present, uint8_t chls_size,
                                struct ntasi_smc_charge_plan *out)
{
    if (out == NULL)
        return NTASI_SMC_CHARGE_ERR_ARGUMENT;

    out->method = NTASI_SMC_CHARGE_METHOD_NONE;
    out->chwa_value = 0;
    out->chls_value = 0;
    out->write_size = 0;
    out->applied_percent = NTASI_SMC_CHARGE_NO_LIMIT_PERCENT;

    /* The app-facing contract is a percent in [0,100]. */
    if (percent > NTASI_SMC_CHARGE_NO_LIMIT_PERCENT)
        return NTASI_SMC_CHARGE_ERR_ARGUMENT;

    /*
     * Prefer CHWA when present, exactly like macsmc-power.c's detection order
     * (macsmc-power.c:956-960).  A present key of an unexpected width is a key
     * whose meaning changed: refuse rather than write a mis-sized value the
     * SMC would reject -- or, worse, silently misinterpret.
     */
    if (chwa_present) {
        bool enable;

        if (chwa_size != NTASI_SMC_CHWA_KEY_SIZE)
            return NTASI_SMC_CHARGE_ERR_WIDTH;

        /*
         * CHWA is a boolean: enabled caps at a fixed 80% end threshold,
         * disabled charges to 100%.  macsmc-power.c enables it when the
         * requested end threshold is <= 95 (CHWA_PROP_WRITE_THRESHOLD).  The
         * app contract additionally reserves 0 (and 100) for "no limit", so
         * the enable window is [1, 95]; 0 and 96..100 disable.
         */
        enable = (percent >= 1u &&
                  percent <= NTASI_SMC_CHWA_PROP_WRITE_THRESHOLD);
        out->method = NTASI_SMC_CHARGE_METHOD_CHWA;
        out->chwa_value = (uint8_t)(enable ? 1u : 0u);
        out->write_size = NTASI_SMC_CHWA_KEY_SIZE;
        out->applied_percent = enable ? NTASI_SMC_CHWA_FIXED_END_THRESHOLD
                                      : NTASI_SMC_CHARGE_NO_LIMIT_PERCENT;
        return NTASI_SMC_CHARGE_OK;
    }

    if (chls_present) {
        uint32_t effective;
        uint16_t value;

        if (chls_size != NTASI_SMC_CHLS_KEY_SIZE)
            return NTASI_SMC_CHARGE_ERR_WIDTH;

        /*
         * CHLS carries the end-threshold percent in its low byte with the
         * 0x100 CHLS_FORCE_DISCHARGE bit set (macsmc-power.c:617-624).  0 (or
         * >= 100) is "no limit" -> write 0; 1..9 clamps up to the firmware
         * minimum of 10; 10..99 pass through.
         */
        if (percent == 0u || percent >= NTASI_SMC_CHARGE_NO_LIMIT_PERCENT) {
            value = 0u;
            effective = NTASI_SMC_CHARGE_NO_LIMIT_PERCENT;
        } else {
            effective = percent;
            if (effective < NTASI_SMC_CHLS_MIN_END_THRESHOLD)
                effective = NTASI_SMC_CHLS_MIN_END_THRESHOLD;
            value = (uint16_t)(NTASI_SMC_CHLS_FORCE_DISCHARGE |
                               (effective & 0xFFu));
        }
        out->method = NTASI_SMC_CHARGE_METHOD_CHLS;
        out->chls_value = value;
        out->write_size = NTASI_SMC_CHLS_KEY_SIZE;
        out->applied_percent = effective;
        return NTASI_SMC_CHARGE_OK;
    }

    return NTASI_SMC_CHARGE_ERR_UNSUPPORTED;
}

bool ntasi_smc_fan_target_bits_valid(uint32_t bits)
{
    /* Reject negative values (sign bit) as well as +Inf and NaN. */
    if ((bits & UINT32_C(0x80000000)) != 0u)
        return false;
    if ((bits & UINT32_C(0x7F800000)) == UINT32_C(0x7F800000))
        return false;
    return true;
}

void ntasi_smc_fan_curve_init(struct ntasi_smc_fan_curve_state *state)
{
    if (state == NULL)
        return;
    state->initialized = false;
    state->active = false;
    state->smoothed_decic = 0;
    state->cool_hold_ms = 0u;
}

uint32_t ntasi_smc_fan_curve_permille(int32_t temp_decic)
{
    static const struct {
        int32_t temp_decic;
        uint32_t permille;
    } points[] = {
        { 680,    0u }, /* 68.0 C ->   0% (Mn: quiet floor) */
        { 720,   60u }, /* 72.0 C ->   6% (whisper-quiet desktop) */
        { 780,  180u }, /* 78.0 C ->  18% (quiet breeze) */
        { 840,  380u }, /* 84.0 C ->  38% (moderate cooling) */
        { 900,  650u }, /* 90.0 C ->  65% (strong sustained cooling) */
        { 950,  880u }, /* 95.0 C ->  88% (high cooling before throttle) */
        { 980, 1000u }, /* 98.0 C -> 100% (full blast) */
    };
    size_t i;

    if (temp_decic <= points[0].temp_decic)
        return points[0].permille;
    for (i = 1u; i < sizeof(points) / sizeof(points[0]); i++) {
        if (temp_decic <= points[i].temp_decic) {
            uint32_t span_t =
                (uint32_t)(points[i].temp_decic - points[i - 1u].temp_decic);
            uint32_t span_p = points[i].permille - points[i - 1u].permille;
            uint32_t dt = (uint32_t)(temp_decic - points[i - 1u].temp_decic);
            return points[i - 1u].permille +
                   (dt * span_p + (span_t / 2u)) / span_t;
        }
    }
    return 1000u;
}

void ntasi_smc_fan_curve_update(struct ntasi_smc_fan_curve_state *state,
                                int32_t raw_decic,
                                uint32_t dt_ms,
                                struct ntasi_smc_fan_curve_output *out)
{
    bool emergency;
    bool override_user;
    int32_t control_decic;

    if (state == NULL || out == NULL)
        return;

    if (!state->initialized) {
        state->smoothed_decic = raw_decic;
        state->initialized = true;
    } else if (raw_decic > state->smoothed_decic) {
        int32_t diff = raw_decic - state->smoothed_decic;
        int32_t step;

        if (raw_decic >= NTASI_SMC_FAN_EMERGENCY_DECIC)
            step = (diff + 1) / 2; /* fast 1/2 EMA when >= 95 C */
        else
            step = (diff + 3) / 4; /* smooth 1/4 EMA filters short bursts */
        state->smoothed_decic += step;
    } else if (raw_decic < state->smoothed_decic) {
        int32_t diff = state->smoothed_decic - raw_decic;
        int32_t step = (diff + 5) / 6; /* calm 1/6 EMA on cooldown */
        state->smoothed_decic -= step;
    }

    emergency = (raw_decic >= NTASI_SMC_FAN_EMERGENCY_DECIC) ||
                (state->smoothed_decic >= NTASI_SMC_FAN_EMERGENCY_DECIC);
    override_user =
        (raw_decic >= NTASI_SMC_FAN_OVERRIDE_DECIC) ||
        (state->smoothed_decic >= NTASI_SMC_FAN_OVERRIDE_SMOOTH_DECIC);

    if (!state->active) {
        if (state->smoothed_decic >= NTASI_SMC_FAN_START_DECIC || emergency) {
            state->active = true;
            state->cool_hold_ms = 0u;
        }
    } else {
        if (state->smoothed_decic <= NTASI_SMC_FAN_RELEASE_DECIC &&
            !emergency) {
            if (dt_ms >= NTASI_SMC_FAN_RELEASE_HOLD_MS ||
                state->cool_hold_ms >=
                    NTASI_SMC_FAN_RELEASE_HOLD_MS - dt_ms) {
                state->active = false;
                state->cool_hold_ms = 0u;
            } else {
                state->cool_hold_ms += dt_ms;
            }
        } else {
            state->cool_hold_ms = 0u;
        }
    }

    out->active = state->active;
    out->emergency = emergency;
    out->override_user = override_user;
    out->smoothed_decic = state->smoothed_decic;
    if (!state->active) {
        out->permille = 0u;
        return;
    }

    control_decic = state->smoothed_decic;
    if (emergency && raw_decic > control_decic)
        control_decic = raw_decic;
    out->permille = ntasi_smc_fan_curve_permille(control_decic);
}

uint32_t ntasi_smc_fan_slew_rpm(uint32_t current_rpm,
                                uint32_t target_rpm,
                                uint32_t min_rpm,
                                uint32_t max_rpm,
                                uint32_t dt_ms,
                                bool emergency)
{
    uint32_t rate_up;
    uint64_t max_step;

    if (max_rpm < min_rpm)
        max_rpm = min_rpm;
    if (target_rpm < min_rpm)
        target_rpm = min_rpm;
    else if (target_rpm > max_rpm)
        target_rpm = max_rpm;
    if (current_rpm < min_rpm)
        current_rpm = min_rpm;
    else if (current_rpm > max_rpm)
        current_rpm = max_rpm;

    if (dt_ms == 0u || target_rpm == current_rpm)
        return target_rpm;

    if (target_rpm > current_rpm) {
        uint32_t delta = target_rpm - current_rpm;

        rate_up = emergency ? NTASI_SMC_FAN_SLEW_UP_EMERG_RPM_PER_SEC
                            : NTASI_SMC_FAN_SLEW_UP_RPM_PER_SEC;
        max_step = ((uint64_t)rate_up * (uint64_t)dt_ms + 999u) / 1000u;
        if (max_step == 0u)
            max_step = 1u;
        if ((uint64_t)delta <= max_step)
            return target_rpm;
        return current_rpm + (uint32_t)max_step;
    } else {
        uint32_t delta = current_rpm - target_rpm;

        max_step = ((uint64_t)NTASI_SMC_FAN_SLEW_DOWN_RPM_PER_SEC *
                        (uint64_t)dt_ms +
                    999u) /
                   1000u;
        if (max_step == 0u)
            max_step = 1u;
        if ((uint64_t)delta <= max_step)
            return target_rpm;
        return current_rpm - (uint32_t)max_step;
    }
}
