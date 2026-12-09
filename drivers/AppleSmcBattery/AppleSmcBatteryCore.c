/* SPDX-License-Identifier: MIT */

#include "AppleSmcBatteryCore.h"

#include <string.h>

/* Big-endian 4CC packing, identical to ntasi_smc_key_encode() in
 * ../AppleSmc/AppleSmcCore.h.  Duplicated as a compile-time constant builder
 * so the switch below can be a jump table and this file stays free of any
 * dependency the host tests would have to link. */
#define SMC_KEY4(a, b, c, d)                              \
    (((uint32_t)(unsigned char)(a) << 24) |               \
     ((uint32_t)(unsigned char)(b) << 16) |               \
     ((uint32_t)(unsigned char)(c) << 8) |                \
     ((uint32_t)(unsigned char)(d)))

#define KEY_BNCB SMC_KEY4('B', 'N', 'C', 'B')
#define KEY_B0CT SMC_KEY4('B', '0', 'C', 'T')
#define KEY_BBAD SMC_KEY4('B', 'B', 'A', 'D')
#define KEY_B0DC SMC_KEY4('B', '0', 'D', 'C')
#define KEY_B0FC SMC_KEY4('B', '0', 'F', 'C')
#define KEY_B0RM SMC_KEY4('B', '0', 'R', 'M')
#define KEY_B0AV SMC_KEY4('B', '0', 'A', 'V')
#define KEY_B0AC SMC_KEY4('B', '0', 'A', 'C')
#define KEY_B0AP SMC_KEY4('B', '0', 'A', 'P')
#define KEY_B0AT SMC_KEY4('B', '0', 'A', 'T')
#define KEY_BITV SMC_KEY4('B', 'I', 'T', 'V')
#define KEY_B0TE SMC_KEY4('B', '0', 'T', 'E')
#define KEY_B0TF SMC_KEY4('B', '0', 'T', 'F')
#define KEY_BSFC SMC_KEY4('B', 'S', 'F', 'C')
#define KEY_CHCE SMC_KEY4('C', 'H', 'C', 'E')
#define KEY_CHCC SMC_KEY4('C', 'H', 'C', 'C')
#define KEY_CHSC SMC_KEY4('C', 'H', 'S', 'C')
#define KEY_CHNC SMC_KEY4('C', 'H', 'N', 'C')
#define KEY_CH0R SMC_KEY4('C', 'H', '0', 'R')
#define KEY_CHIS SMC_KEY4('C', 'H', 'I', 'S')
#define KEY_ACST SMC_KEY4('A', 'C', 'S', 't')
#define KEY_AC_I SMC_KEY4('A', 'C', '-', 'i')

/* macsmc.c:157-168: values of four bytes or fewer ride inline in the result
 * message's little-endian VALUE field, larger ones come out of shared memory
 * verbatim.  Either way the caller hands us the bytes in SMC order, which is
 * little-endian for every key here except B0RM. */
static uint16_t load_le16(const uint8_t *raw)
{
    return (uint16_t)((uint16_t)raw[0] | ((uint16_t)raw[1] << 8));
}

static uint16_t load_be16(const uint8_t *raw)
{
    return (uint16_t)(((uint16_t)raw[0] << 8) | (uint16_t)raw[1]);
}

static uint32_t load_le32(const uint8_t *raw)
{
    return (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
           ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
}

static uint64_t load_le64(const uint8_t *raw)
{
    uint64_t value = 0;
    for (int i = 7; i >= 0; i--)
        value = (value << 8) | (uint64_t)raw[i];
    return value;
}

void ntasi_smc_battery_sample_init(struct ntasi_smc_battery_sample *sample)
{
    if (sample == NULL)
        return;
    memset(sample, 0, sizeof(*sample));
}

bool ntasi_smc_battery_ingest(struct ntasi_smc_battery_sample *sample,
                              uint32_t key,
                              const uint8_t *raw,
                              uint8_t size)
{
    if (sample == NULL || raw == NULL)
        return false;

    switch (key) {
    case KEY_BNCB:
        if (size != 1)
            return false;
        sample->cell_count.present = true;
        sample->cell_count.value = raw[0];
        return true;
    case KEY_BBAD:
        if (size != 1)
            return false;
        sample->bad.present = true;
        sample->bad.value = raw[0] != 0;
        return true;
    case KEY_BSFC:
        if (size != 1)
            return false;
        sample->fully_charged.present = true;
        sample->fully_charged.value = raw[0] != 0;
        return true;
    case KEY_CHCE:
        if (size != 1)
            return false;
        sample->charger_present.present = true;
        sample->charger_present.value = raw[0] != 0;
        return true;
    case KEY_CHCC:
        if (size != 1)
            return false;
        sample->charge_capable.present = true;
        sample->charge_capable.value = raw[0] != 0;
        return true;
    case KEY_CHSC:
        if (size != 1)
            return false;
        sample->system_charging.present = true;
        sample->system_charging.value = raw[0] != 0;
        return true;

    case KEY_B0CT:
        if (size != 2)
            return false;
        sample->cycle_count.present = true;
        sample->cycle_count.value = load_le16(raw);
        return true;
    case KEY_B0DC:
        if (size != 2)
            return false;
        sample->design_mah.present = true;
        sample->design_mah.value = load_le16(raw);
        return true;
    case KEY_B0FC:
        if (size != 2)
            return false;
        sample->full_mah.present = true;
        sample->full_mah.value = load_le16(raw);
        return true;
    case KEY_B0RM:
        if (size != 2)
            return false;
        sample->remaining_mah.present = true;
        sample->remaining_mah.little_endian = load_le16(raw);
        sample->remaining_mah.big_endian = load_be16(raw);
        return true;
    case KEY_B0AV:
        if (size != 2)
            return false;
        sample->voltage_mv.present = true;
        sample->voltage_mv.value = load_le16(raw);
        return true;
    case KEY_B0AC:
        if (size != 2)
            return false;
        sample->current_ma.present = true;
        sample->current_ma.value = (int16_t)load_le16(raw);
        return true;
    case KEY_B0AT:
        if (size != 2)
            return false;
        sample->temperature_dk.present = true;
        sample->temperature_dk.value = load_le16(raw);
        return true;
    case KEY_BITV:
        if (size != 2)
            return false;
        sample->terminal_mv.present = true;
        sample->terminal_mv.value = load_le16(raw);
        return true;
    case KEY_B0TE:
        if (size != 2)
            return false;
        sample->minutes_to_empty.present = true;
        sample->minutes_to_empty.value = load_le16(raw);
        return true;
    case KEY_B0TF:
        if (size != 2)
            return false;
        sample->minutes_to_full.present = true;
        sample->minutes_to_full.value = load_le16(raw);
        return true;
    case KEY_AC_I:
        if (size != 2)
            return false;
        sample->ac_current_ma.present = true;
        sample->ac_current_ma.value = load_le16(raw);
        return true;

    case KEY_B0AP:
        if (size != 4)
            return false;
        sample->power_mw.present = true;
        sample->power_mw.value = (int32_t)load_le32(raw);
        return true;
    case KEY_CH0R:
        if (size != 4)
            return false;
        sample->no_power_flags.present = true;
        sample->no_power_flags.value = load_le32(raw);
        return true;
    case KEY_CHIS:
        if (size != 4)
            return false;
        sample->ac_online.present = true;
        sample->ac_online.value = load_le32(raw);
        return true;
    case KEY_ACST:
        if (size != 4)
            return false;
        sample->ac_status.present = true;
        sample->ac_status.value = load_le32(raw);
        return true;

    case KEY_CHNC:
        if (size != 8)
            return false;
        sample->no_charge_flags.present = true;
        sample->no_charge_flags.value = load_le64(raw);
        return true;

    default:
        return false;
    }
}

enum ntasi_smc_charge_state
ntasi_smc_battery_charge_state(const struct ntasi_smc_battery_sample *sample)
{
    if (sample == NULL)
        return NTASI_SMC_CHARGE_UNKNOWN;

    /*
     * macsmc-power.c:206-213. If power input is inhibited we are definitely
     * discharging -- except when the only reason is a BMS balancing cycle,
     * which Asahi deliberately ignores "to avoid spooking users".
     */
    if (sample->no_power_flags.present) {
        uint64_t flags = (uint64_t)sample->no_power_flags.value;
        if (flags & NTASI_SMC_CH0R_LOWER_FLAGS & ~NTASI_SMC_CH0R_BMS_BUSY)
            return NTASI_SMC_CHARGE_DISCHARGING;
    }

    /* :215-227. CHCE/CHCC absence is treated as fatal upstream, exactly as
     * Linux does: these are "quite fundamental and simple booleans". */
    if (!sample->charger_present.present)
        return NTASI_SMC_CHARGE_UNKNOWN;
    if (!sample->charger_present.value)
        return NTASI_SMC_CHARGE_DISCHARGING;

    if (!sample->charge_capable.present)
        return NTASI_SMC_CHARGE_UNKNOWN;
    if (!sample->charge_capable.value)
        return NTASI_SMC_CHARGE_DISCHARGING;

    /* :229-235 */
    if (sample->ac_current_ma.present &&
        sample->ac_current_ma.value < NTASI_SMC_AC_CURRENT_DISCHARGE_THRESHOLD)
        return NTASI_SMC_CHARGE_DISCHARGING;

    /* :237-242 */
    if (!sample->fully_charged.present)
        return NTASI_SMC_CHARGE_UNKNOWN;
    if (sample->fully_charged.value)
        return NTASI_SMC_CHARGE_FULL;

    /*
     * :269-287.  The CHWA/CHLS charge-limit refinement Linux applies here is
     * deliberately omitted: it exists only to explain *why* a user-configured
     * limit stopped charging, and this driver neither reads nor writes the
     * limit keys.  Its absence can only turn a "not charging" into a
     * "charging" for a machine whose limit is engaged, which is the same
     * answer macOS gives, and never fabricates a charge level.
     */
    if (sample->no_charge_flags.present) {
        uint64_t flags = sample->no_charge_flags.value;
        if (flags & NTASI_SMC_CHNC_BATTERY_FULL)
            return NTASI_SMC_CHARGE_FULL;
        if (flags == NTASI_SMC_CHNC_BMS_BUSY)
            return NTASI_SMC_CHARGE_CHARGING;
        if (flags != 0)
            return NTASI_SMC_CHARGE_NOT_CHARGING;
        return NTASI_SMC_CHARGE_CHARGING;
    }

    /* :289-296 */
    if (!sample->system_charging.present)
        return NTASI_SMC_CHARGE_UNKNOWN;
    return sample->system_charging.value ? NTASI_SMC_CHARGE_CHARGING
                                         : NTASI_SMC_CHARGE_NOT_CHARGING;
}

uint32_t ntasi_smc_battery_mah_to_mwh(uint32_t mah, uint32_t nominal_mv)
{
    uint64_t mwh = ((uint64_t)mah * (uint64_t)nominal_mv) / 1000u;

    /* Stop one short of BATTERY_UNKNOWN_CAPACITY so a saturated real value
     * can never be mistaken for "unknown". */
    if (mwh >= NTASI_BATTERY_UNKNOWN_CAPACITY)
        return NTASI_BATTERY_UNKNOWN_CAPACITY - 1u;
    return (uint32_t)mwh;
}

/*
 * Decide B0RM's byte order against the full-charge capacity.
 *
 * The reference says big-endian (macsmc-power.c:563 swab16(); smc.md:79),
 * and that is what is used whenever both readings are equally plausible.
 * But when exactly one reading is physically possible, that one wins and the
 * disagreement is recorded -- an SMC firmware that changed byte order would
 * otherwise silently halve or decuple the reported charge.
 */
static void resolve_remaining(const struct ntasi_smc_battery_sample *sample,
                              struct ntasi_smc_battery_report *report)
{
    uint32_t ceiling;
    bool be_ok;
    bool le_ok;

    report->remaining_mah = 0;
    report->remaining_used_big_endian = true;

    if (!sample->remaining_mah.present) {
        report->warnings |= NTASI_SMC_BATTERY_WARN_NO_REMAINING;
        return;
    }
    if (!sample->full_mah.present || sample->full_mah.value == 0) {
        /* Without a full-charge capacity there is nothing to arbitrate
         * against and nothing to divide by; take the reference order and let
         * the fatal warning stop publication. */
        report->remaining_mah = sample->remaining_mah.big_endian;
        return;
    }

    /* A 10% headroom over B0FC: a freshly calibrated pack can read slightly
     * above its own full-charge estimate, but never by an order of
     * magnitude, which is what a byte-order error always produces. */
    ceiling = ((uint32_t)sample->full_mah.value * 11u) / 10u;
    be_ok = (uint32_t)sample->remaining_mah.big_endian <= ceiling;
    le_ok = (uint32_t)sample->remaining_mah.little_endian <= ceiling;

    /*
     * The firmware's own statement wins whenever its reading is possible.
     * Plausibility alone cannot decide a charge whose two readings both fit
     * under B0FC: J815 (macOS 27 SMC, native B0RM) at 4865 mAh reads 01 13,
     * big-endian 275 mAh = 5%, and Windows' critical-battery action powered
     * the machine off at 88% (boot 22).
     */
    if (sample->b0rm_native.present) {
        if (sample->b0rm_native.value && le_ok) {
            report->remaining_mah = sample->remaining_mah.little_endian;
            report->remaining_used_big_endian = false;
            return;
        }
        if (!sample->b0rm_native.value && be_ok) {
            report->remaining_mah = sample->remaining_mah.big_endian;
            return;
        }
    }

    if (be_ok && le_ok) {
        report->remaining_mah = sample->remaining_mah.big_endian;
        if (sample->remaining_mah.big_endian !=
            sample->remaining_mah.little_endian)
            report->warnings |= NTASI_SMC_BATTERY_WARN_REMAINING_AMBIGUOUS;
        return;
    }
    if (be_ok) {
        report->remaining_mah = sample->remaining_mah.big_endian;
        return;
    }
    if (le_ok) {
        report->remaining_mah = sample->remaining_mah.little_endian;
        report->remaining_used_big_endian = false;
        report->warnings |= NTASI_SMC_BATTERY_WARN_REMAINING_SWAPPED;
        return;
    }

    report->warnings |= NTASI_SMC_BATTERY_WARN_NO_REMAINING;
}

/*
 * BATTERY_STATUS.Rate is milliwatts, positive while charging and negative
 * while discharging (poclass.h:332 plus the battery-class contract).
 *
 * Two SMC sources exist: B0AP directly in mW (macsmc-power.c:511) and
 * B0AC x B0AV (:507, :503).  Neither one's sign convention has been observed
 * on this machine yet.  So: use B0AP when present, cross-check it against
 * the current-derived value, and cross-check the winner against the
 * independently derived charge state.  Any contradiction yields
 * BATTERY_UNKNOWN_RATE, which Windows handles gracefully, instead of a
 * confidently wrong "time remaining".
 */
static void resolve_rate(const struct ntasi_smc_battery_sample *sample,
                         enum ntasi_smc_charge_state state,
                         struct ntasi_smc_battery_report *report)
{
    int64_t from_power = 0;
    int64_t from_current = 0;
    bool have_power = false;
    bool have_current = false;
    int64_t chosen;

    if (sample->power_mw.present) {
        from_power = (int64_t)sample->power_mw.value;
        have_power = true;
    }
    if (sample->current_ma.present && sample->voltage_mv.present) {
        from_current = ((int64_t)sample->current_ma.value *
                        (int64_t)sample->voltage_mv.value) / 1000;
        have_current = true;
    }

    if (!have_power && !have_current) {
        report->rate_mw = (int32_t)NTASI_BATTERY_UNKNOWN_RATE;
        report->warnings |= NTASI_SMC_BATTERY_WARN_NO_RATE;
        return;
    }

    if (have_power && have_current && from_power != 0 && from_current != 0 &&
        ((from_power > 0) != (from_current > 0))) {
        report->rate_mw = (int32_t)NTASI_BATTERY_UNKNOWN_RATE;
        report->warnings |= NTASI_SMC_BATTERY_WARN_RATE_SIGN_CONFLICT;
        return;
    }

    chosen = have_power ? from_power : from_current;

    if (chosen != 0 &&
        (state == NTASI_SMC_CHARGE_CHARGING ||
         state == NTASI_SMC_CHARGE_DISCHARGING)) {
        bool should_be_positive = (state == NTASI_SMC_CHARGE_CHARGING);
        if (should_be_positive != (chosen > 0)) {
            report->rate_mw = (int32_t)NTASI_BATTERY_UNKNOWN_RATE;
            report->warnings |= NTASI_SMC_BATTERY_WARN_RATE_SIGN_CONFLICT;
            return;
        }
    }

    /* Clamp well inside int32 and away from the UNKNOWN sentinel. */
    if (chosen > 2000000)
        chosen = 2000000;
    if (chosen < -2000000)
        chosen = -2000000;
    report->rate_mw = (int32_t)chosen;
}

void ntasi_smc_battery_derive(const struct ntasi_smc_battery_sample *sample,
                              struct ntasi_smc_battery_report *report)
{
    enum ntasi_smc_charge_state state;
    uint32_t nominal_mv = 0;

    if (report == NULL)
        return;
    memset(report, 0, sizeof(*report));

    report->capabilities = NTASI_BATTERY_SYSTEM_BATTERY | NTASI_BATTERY_SEALED;
    report->technology = 1; /* secondary (rechargeable) */
    memcpy(report->chemistry, "LION", 4);
    report->designed_capacity_mwh = NTASI_BATTERY_UNKNOWN_CAPACITY;
    report->full_charged_capacity_mwh = NTASI_BATTERY_UNKNOWN_CAPACITY;
    report->capacity_mwh = NTASI_BATTERY_UNKNOWN_CAPACITY;
    report->voltage_mv = NTASI_BATTERY_UNKNOWN_VOLTAGE;
    report->rate_mw = (int32_t)NTASI_BATTERY_UNKNOWN_RATE;
    report->estimated_time_s = NTASI_BATTERY_UNKNOWN_TIME;

    if (sample == NULL) {
        report->warnings |= NTASI_SMC_BATTERY_WARN_NO_CELL_COUNT |
                            NTASI_SMC_BATTERY_WARN_NO_REMAINING |
                            NTASI_SMC_BATTERY_WARN_NO_FULL_CAPACITY |
                            NTASI_SMC_BATTERY_WARN_STATE_UNKNOWN;
        return;
    }

    state = ntasi_smc_battery_charge_state(sample);
    report->charge_state = state;
    if (state == NTASI_SMC_CHARGE_UNKNOWN)
        report->warnings |= NTASI_SMC_BATTERY_WARN_STATE_UNKNOWN;

    /* macsmc-power.c:1017-1018.  A cell count outside 1..8 is not a J414s
     * pack; refuse to invent an energy scale from it. */
    if (sample->cell_count.present && sample->cell_count.value >= 1u &&
        sample->cell_count.value <= 8u) {
        nominal_mv = NTASI_SMC_NOMINAL_CELL_VOLTAGE_MV *
                     (uint32_t)sample->cell_count.value;
    } else {
        report->warnings |= NTASI_SMC_BATTERY_WARN_NO_CELL_COUNT;
    }
    report->nominal_pack_voltage_mv = nominal_mv;

    if (!sample->full_mah.present || sample->full_mah.value == 0)
        report->warnings |= NTASI_SMC_BATTERY_WARN_NO_FULL_CAPACITY;

    resolve_remaining(sample, report);

    if (nominal_mv != 0) {
        if (sample->design_mah.present) {
            report->designed_capacity_mwh = ntasi_smc_battery_mah_to_mwh(
                sample->design_mah.value, nominal_mv);
        }
        if (sample->full_mah.present && sample->full_mah.value != 0) {
            report->full_charged_capacity_mwh = ntasi_smc_battery_mah_to_mwh(
                sample->full_mah.value, nominal_mv);
        }
        if ((report->warnings & NTASI_SMC_BATTERY_WARN_NO_REMAINING) == 0) {
            report->capacity_mwh = ntasi_smc_battery_mah_to_mwh(
                report->remaining_mah, nominal_mv);
        }
    }

    /*
     * Windows compares Capacity against FullChargedCapacity for the taskbar
     * percentage; a Capacity above it would render as >100%.  Clamp instead,
     * which is what a pack reading slightly above its own full-charge
     * estimate genuinely means.
     */
    if (report->capacity_mwh != NTASI_BATTERY_UNKNOWN_CAPACITY &&
        report->full_charged_capacity_mwh != NTASI_BATTERY_UNKNOWN_CAPACITY &&
        report->capacity_mwh > report->full_charged_capacity_mwh) {
        report->capacity_mwh = report->full_charged_capacity_mwh;
    }

    if (report->full_charged_capacity_mwh != NTASI_BATTERY_UNKNOWN_CAPACITY) {
        report->default_alert1_mwh = report->full_charged_capacity_mwh / 10u;
        report->default_alert2_mwh = report->full_charged_capacity_mwh / 20u;
    }
    report->critical_bias = 0;
    report->cycle_count =
        sample->cycle_count.present ? sample->cycle_count.value : 0u;

    if (sample->voltage_mv.present)
        report->voltage_mv = sample->voltage_mv.value;

    resolve_rate(sample, state, report);

    /* PowerState.  AC presence prefers CHIS (macsmc-power.c:752); CHCE is
     * the documented fallback, and using it is recorded because CHCE means
     * "a charger is attached", which is close to but not identical to
     * "the system is running on external power". */
    if (sample->ac_online.present) {
        if (sample->ac_online.value != 0)
            report->power_state |= NTASI_BATTERY_POWER_ON_LINE;
    } else if (sample->charger_present.present) {
        if (sample->charger_present.value)
            report->power_state |= NTASI_BATTERY_POWER_ON_LINE;
        report->warnings |= NTASI_SMC_BATTERY_WARN_AC_DERIVED;
    }

    if (state == NTASI_SMC_CHARGE_CHARGING)
        report->power_state |= NTASI_BATTERY_CHARGING;
    else if (state == NTASI_SMC_CHARGE_DISCHARGING)
        report->power_state |= NTASI_BATTERY_DISCHARGING;

    /* macsmc-power.c:442-448: iBoot's own "can this machine boot" bit is the
     * platform's definition of critically low. */
    if (sample->ac_status.present &&
        (sample->ac_status.value & NTASI_SMC_ACST_CAN_BOOT_IBOOT) == 0)
        report->power_state |= NTASI_BATTERY_CRITICAL;

    /* BatteryEstimatedTime, seconds.  macsmc-power.c:487-492 treats 0xffff
     * as "unknown"; Windows spells that BATTERY_UNKNOWN_TIME. */
    if (state == NTASI_SMC_CHARGE_DISCHARGING &&
        sample->minutes_to_empty.present &&
        sample->minutes_to_empty.value != 0xFFFFu) {
        report->estimated_time_s =
            (uint32_t)sample->minutes_to_empty.value * 60u;
    }

    /* BatteryTemperature is tenths of a degree Kelvin, which is exactly what
     * B0AT already holds: macsmc-power.c:578-579 converts it to deci-Celsius
     * by subtracting 2732, so the raw value is deci-Kelvin. */
    if (sample->temperature_dk.present) {
        report->temperature_dk = sample->temperature_dk.value;
        report->temperature_valid = true;
    }
}

bool ntasi_smc_battery_report_is_publishable(
    const struct ntasi_smc_battery_report *report)
{
    if (report == NULL)
        return false;
    if ((report->warnings & NTASI_SMC_BATTERY_FATAL_MASK) != 0)
        return false;
    if (report->capacity_mwh == NTASI_BATTERY_UNKNOWN_CAPACITY)
        return false;
    if (report->full_charged_capacity_mwh == NTASI_BATTERY_UNKNOWN_CAPACITY ||
        report->full_charged_capacity_mwh == 0u)
        return false;
    return true;
}
