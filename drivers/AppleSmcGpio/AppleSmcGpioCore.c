/* SPDX-License-Identifier: MIT */
#include "AppleSmcGpioCore.h"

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

bool ntasi_smcgpio_pin_allowed(uint32_t pin)
{
    if (!ntasi_smcgpio_pin_valid(pin))
        return false;
    return (NTASI_SMCGPIO_ALLOWED_MASK & (UINT64_C(1) << pin)) != 0;
}

int ntasi_smcgpio_key_for_pin(uint32_t pin, uint32_t *key)
{
    if (key == NULL)
        return NTASI_SMCGPIO_ERR_ARGUMENT;
    *key = 0;
    if (!ntasi_smcgpio_pin_valid(pin))
        return NTASI_SMCGPIO_ERR_ARGUMENT;

    /* macsmc_gpio_key (gpio-macsmc.c:92-95):
     * base_key | hex_asc_hi(offset) << 8 | hex_asc_lo(offset), with
     * base_key = _SMC_KEY("gP\0\0") (:254, :287). */
    *key = ((uint32_t)'g' << 24) | ((uint32_t)'P' << 16) |
           ((uint32_t)(uint8_t)hex_digits[(pin >> 4) & 0xFu] << 8) |
           (uint32_t)(uint8_t)hex_digits[pin & 0xFu];
    return NTASI_SMCGPIO_OK;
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

int ntasi_smcgpio_plan_mask_write(uint64_t set_mask,
                                  uint64_t clear_mask,
                                  uint64_t connected_mask,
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
    if ((touched & ~NTASI_SMCGPIO_ALLOWED_MASK) != 0)
        return NTASI_SMCGPIO_ERR_REFUSED;
    if ((connected_mask & ~NTASI_SMCGPIO_ALLOWED_MASK) != 0)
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
