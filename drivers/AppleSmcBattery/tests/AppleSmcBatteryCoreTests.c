/* SPDX-License-Identifier: MIT */
#include "../AppleSmcBatteryCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-smc-battery: FAIL: %s\n", what);
        exit(1);
    }
}

#define KEY4(a, b, c, d)                                  \
    (((uint32_t)(unsigned char)(a) << 24) |               \
     ((uint32_t)(unsigned char)(b) << 16) |               \
     ((uint32_t)(unsigned char)(c) << 8) |                \
     ((uint32_t)(unsigned char)(d)))

static bool put8(struct ntasi_smc_battery_sample *s, const char *k, uint8_t v)
{
    return ntasi_smc_battery_ingest(
        s, KEY4(k[0], k[1], k[2], k[3]), &v, 1);
}

static bool put16le(struct ntasi_smc_battery_sample *s, const char *k, uint16_t v)
{
    uint8_t raw[2] = { (uint8_t)(v & 0xFFu), (uint8_t)(v >> 8) };
    return ntasi_smc_battery_ingest(s, KEY4(k[0], k[1], k[2], k[3]), raw, 2);
}

/* B0RM is stored reversed (macsmc-power.c:563, smc.md:79): a helper that
 * lays down the bytes so a *big-endian* read yields `v`. */
static bool put16_swapped(struct ntasi_smc_battery_sample *s, const char *k,
                          uint16_t v)
{
    uint8_t raw[2] = { (uint8_t)(v >> 8), (uint8_t)(v & 0xFFu) };
    return ntasi_smc_battery_ingest(s, KEY4(k[0], k[1], k[2], k[3]), raw, 2);
}

static bool put32le(struct ntasi_smc_battery_sample *s, const char *k, uint32_t v)
{
    uint8_t raw[4];
    for (int i = 0; i < 4; i++)
        raw[i] = (uint8_t)((v >> (8 * i)) & 0xFFu);
    return ntasi_smc_battery_ingest(s, KEY4(k[0], k[1], k[2], k[3]), raw, 4);
}

static bool put64le(struct ntasi_smc_battery_sample *s, const char *k, uint64_t v)
{
    uint8_t raw[8];
    for (int i = 0; i < 8; i++)
        raw[i] = (uint8_t)((v >> (8 * i)) & 0xFFu);
    return ntasi_smc_battery_ingest(s, KEY4(k[0], k[1], k[2], k[3]), raw, 8);
}

/*
 * A plausible J414s pack, discharging on battery, used as the base fixture.
 * The numbers are chosen to match the published 14-inch M2 Pro 70 Wh rating
 * so the mAh->mWh direction is checkable: 3 cells x 3800 mV = 11400 mV, and
 * 6100 mAh x 11400 mV / 1000 = 69540 mWh.
 */
static void build_baseline(struct ntasi_smc_battery_sample *s)
{
    ntasi_smc_battery_sample_init(s);
    check(put8(s, "BNCB", 3), "BNCB accepted");
    check(put16le(s, "B0DC", 6100), "B0DC accepted");
    check(put16le(s, "B0FC", 6000), "B0FC accepted");
    check(put16_swapped(s, "B0RM", 3000), "B0RM accepted");
    check(put16le(s, "B0AV", 11200), "B0AV accepted");
    check(put16le(s, "B0CT", 42), "B0CT accepted");
    check(put16le(s, "B0TE", 180), "B0TE accepted");
    check(put16le(s, "B0TF", 0xFFFF), "B0TF accepted");
    check(put16le(s, "B0AT", 3031), "B0AT accepted"); /* 30.1 C */
    check(put8(s, "BSFC", 0), "BSFC accepted");
    check(put8(s, "CHCE", 0), "CHCE accepted"); /* no charger */
    check(put8(s, "CHCC", 0), "CHCC accepted");
    check(put8(s, "CHSC", 0), "CHSC accepted");
    check(put32le(s, "CHIS", 0), "CHIS accepted");
    check(put32le(s, "ACSt", 0x6), "ACSt accepted"); /* can boot AP + iBoot */
}

static void test_ingest_rejects_wrong_widths(void)
{
    struct ntasi_smc_battery_sample s;
    uint8_t raw[8] = { 0 };

    ntasi_smc_battery_sample_init(&s);
    /* B0AV is a two-byte key; a one- or four-byte payload must be refused
     * rather than silently reinterpreted. */
    check(!ntasi_smc_battery_ingest(&s, KEY4('B', '0', 'A', 'V'), raw, 1),
          "B0AV rejects a 1-byte payload");
    check(!ntasi_smc_battery_ingest(&s, KEY4('B', '0', 'A', 'V'), raw, 4),
          "B0AV rejects a 4-byte payload");
    check(ntasi_smc_battery_ingest(&s, KEY4('B', '0', 'A', 'V'), raw, 2),
          "B0AV accepts a 2-byte payload");
    check(!ntasi_smc_battery_ingest(&s, KEY4('Z', 'Z', 'Z', 'Z'), raw, 2),
          "an unknown key is refused");
    check(!ntasi_smc_battery_ingest(NULL, KEY4('B', '0', 'A', 'V'), raw, 2),
          "a NULL sample is refused");
    check(!ntasi_smc_battery_ingest(&s, KEY4('B', '0', 'A', 'V'), NULL, 2),
          "a NULL payload is refused");
}

static void test_signed_keys(void)
{
    struct ntasi_smc_battery_sample s;

    ntasi_smc_battery_sample_init(&s);
    check(put16le(&s, "B0AC", (uint16_t)(int16_t)-1500), "B0AC accepted");
    check(s.current_ma.present && s.current_ma.value == -1500,
          "B0AC decodes as signed 16-bit");

    check(put32le(&s, "B0AP", (uint32_t)(int32_t)-16800), "B0AP accepted");
    check(s.power_mw.present && s.power_mw.value == -16800,
          "B0AP decodes as signed 32-bit");

    check(put64le(&s, "CHNC", 0x0000000000800000ull), "CHNC accepted");
    check(s.no_charge_flags.present &&
              s.no_charge_flags.value == 0x800000ull,
          "CHNC decodes as 64-bit little-endian");
}

static void test_capacity_conversion(void)
{
    /* The anchor computation from the header: 6100 mAh at 11400 mV. */
    check(ntasi_smc_battery_mah_to_mwh(6100u, 11400u) == 69540u,
          "6100 mAh x 11400 mV = 69540 mWh (~70 Wh, the published pack size)");
    check(ntasi_smc_battery_mah_to_mwh(0u, 11400u) == 0u, "zero mAh is zero mWh");
    /* Saturation stops one below the UNKNOWN sentinel so a real value can
     * never be mistaken for "unknown". */
    check(ntasi_smc_battery_mah_to_mwh(0xFFFFFFFFu, 0xFFFFFFFFu) ==
              NTASI_BATTERY_UNKNOWN_CAPACITY - 1u,
          "capacity conversion saturates below BATTERY_UNKNOWN_CAPACITY");
}

static void test_discharging_baseline(void)
{
    struct ntasi_smc_battery_sample s;
    struct ntasi_smc_battery_report r;

    build_baseline(&s);
    check(put32le(&s, "B0AP", (uint32_t)(int32_t)-12000), "B0AP accepted");
    ntasi_smc_battery_derive(&s, &r);

    check(r.charge_state == NTASI_SMC_CHARGE_DISCHARGING,
          "CHCE clear yields discharging");
    check(r.nominal_pack_voltage_mv == 11400u, "3 cells x 3800 mV");
    check(r.designed_capacity_mwh == 69540u, "DesignedCapacity from B0DC");
    check(r.full_charged_capacity_mwh == 68400u, "FullChargedCapacity from B0FC");
    check(r.capacity_mwh == 34200u, "Capacity from the big-endian B0RM reading");
    check(r.remaining_mah == 3000u && r.remaining_used_big_endian,
          "B0RM resolved to the reference byte order");
    check(r.voltage_mv == 11200u, "Voltage from B0AV");
    check(r.rate_mw == -12000, "Rate from B0AP, negative while discharging");
    check(r.power_state == NTASI_BATTERY_DISCHARGING,
          "PowerState is discharging only, with no on-line bit");
    check(r.estimated_time_s == 180u * 60u, "BatteryEstimatedTime from B0TE");
    check(r.temperature_valid && r.temperature_dk == 3031u,
          "BatteryTemperature is B0AT verbatim (deci-Kelvin)");
    check(r.cycle_count == 42u, "CycleCount from B0CT");
    check(r.capabilities ==
              (NTASI_BATTERY_SYSTEM_BATTERY | NTASI_BATTERY_SEALED),
          "capabilities: system battery, sealed, absolute mWh units");
    check(memcmp(r.chemistry, "LION", 4) == 0, "chemistry is LION");
    check(r.default_alert1_mwh == 6840u && r.default_alert2_mwh == 3420u,
          "alert levels are 10% and 5% of full charge");
    check(r.warnings == 0u, "a complete sample raises no warnings");
    check(ntasi_smc_battery_report_is_publishable(&r), "baseline is publishable");
}

static void test_charging(void)
{
    struct ntasi_smc_battery_sample s;
    struct ntasi_smc_battery_report r;

    build_baseline(&s);
    check(put8(&s, "CHCE", 1), "charger present");
    check(put8(&s, "CHCC", 1), "AC charge capable");
    check(put32le(&s, "CHIS", 1), "AC online");
    check(put16le(&s, "AC-i", 3000), "AC-i above the discharge threshold");
    check(put64le(&s, "CHNC", 0), "no reasons to withhold charge");
    check(put32le(&s, "B0AP", 25000), "B0AP positive while charging");
    ntasi_smc_battery_derive(&s, &r);

    check(r.charge_state == NTASI_SMC_CHARGE_CHARGING, "state is charging");
    check(r.power_state ==
              (NTASI_BATTERY_POWER_ON_LINE | NTASI_BATTERY_CHARGING),
          "PowerState is on-line + charging");
    check(r.rate_mw == 25000, "Rate is positive while charging");
    check(r.estimated_time_s == NTASI_BATTERY_UNKNOWN_TIME,
          "no time-to-empty estimate while charging");
    check(r.warnings == 0u, "charging sample raises no warnings");
}

static void test_full_and_critical(void)
{
    struct ntasi_smc_battery_sample s;
    struct ntasi_smc_battery_report r;

    build_baseline(&s);
    check(put8(&s, "CHCE", 1), "charger present");
    check(put8(&s, "CHCC", 1), "AC charge capable");
    check(put32le(&s, "CHIS", 1), "AC online");
    check(put8(&s, "BSFC", 1), "battery reports itself full");
    ntasi_smc_battery_derive(&s, &r);
    check(r.charge_state == NTASI_SMC_CHARGE_FULL, "BSFC set means full");
    check((r.power_state & NTASI_BATTERY_CHARGING) == 0 &&
              (r.power_state & NTASI_BATTERY_DISCHARGING) == 0,
          "a full battery is neither charging nor discharging");
    check(r.power_state & NTASI_BATTERY_POWER_ON_LINE, "still on AC");

    /* ACSt losing the can-boot-iBoot bit is the platform's own definition of
     * critically low (macsmc-power.c:443-445). */
    build_baseline(&s);
    check(put32le(&s, "ACSt", 0), "ACSt without any can-boot bit");
    ntasi_smc_battery_derive(&s, &r);
    check(r.power_state & NTASI_BATTERY_CRITICAL,
          "ACSt without CAN_BOOT_IBOOT raises BATTERY_CRITICAL");
}

static void test_no_power_flags_force_discharging(void)
{
    struct ntasi_smc_battery_sample s;
    struct ntasi_smc_battery_report r;

    /* CH0R with any low flag other than BMS_BUSY means discharging, even
     * with a charger attached (macsmc-power.c:206-213). */
    build_baseline(&s);
    check(put8(&s, "CHCE", 1), "charger present");
    check(put8(&s, "CHCC", 1), "AC charge capable");
    check(put32le(&s, "CH0R", 1u << 4), "CH0R disconnected bit");
    ntasi_smc_battery_derive(&s, &r);
    check(r.charge_state == NTASI_SMC_CHARGE_DISCHARGING,
          "CH0R non-BMS flag forces discharging");

    /* BMS_BUSY alone is deliberately ignored. */
    build_baseline(&s);
    check(put8(&s, "CHCE", 1), "charger present");
    check(put8(&s, "CHCC", 1), "AC charge capable");
    check(put32le(&s, "CH0R", 1u << 8), "CH0R BMS busy only");
    check(put64le(&s, "CHNC", 0), "no reasons to withhold charge");
    ntasi_smc_battery_derive(&s, &r);
    check(r.charge_state == NTASI_SMC_CHARGE_CHARGING,
          "CH0R BMS-busy alone does not force discharging");
}

static void test_chnc_semantics(void)
{
    struct ntasi_smc_battery_sample s;
    struct ntasi_smc_battery_report r;

    build_baseline(&s);
    check(put8(&s, "CHCE", 1), "charger present");
    check(put8(&s, "CHCC", 1), "AC charge capable");

    check(put64le(&s, "CHNC", 1ull << 0), "CHNC battery-full bit");
    ntasi_smc_battery_derive(&s, &r);
    check(r.charge_state == NTASI_SMC_CHARGE_FULL, "CHNC bit 0 means full");

    check(put64le(&s, "CHNC", 1ull << 23), "CHNC BMS-busy alone");
    ntasi_smc_battery_derive(&s, &r);
    check(r.charge_state == NTASI_SMC_CHARGE_CHARGING,
          "CHNC BMS-busy alone still counts as charging");

    check(put64le(&s, "CHNC", 1ull << 7), "CHNC no-charger bit");
    ntasi_smc_battery_derive(&s, &r);
    check(r.charge_state == NTASI_SMC_CHARGE_NOT_CHARGING,
          "any other CHNC reason means not charging");
}

static void test_ac_current_threshold(void)
{
    struct ntasi_smc_battery_sample s;
    struct ntasi_smc_battery_report r;

    build_baseline(&s);
    check(put8(&s, "CHCE", 1), "charger present");
    check(put8(&s, "CHCC", 1), "AC charge capable");
    check(put32le(&s, "CHIS", 1), "AC online");
    check(put16le(&s, "AC-i", 99), "AC-i below the 100 mA threshold");
    ntasi_smc_battery_derive(&s, &r);
    check(r.charge_state == NTASI_SMC_CHARGE_DISCHARGING,
          "a sub-100 mA input limit means discharging");
    check(r.power_state & NTASI_BATTERY_POWER_ON_LINE,
          "the adapter is still reported as attached");
}

static void test_remaining_byte_order_arbitration(void)
{
    struct ntasi_smc_battery_sample s;
    struct ntasi_smc_battery_report r;

    /* Reference order: bytes laid out so the big-endian read is correct. */
    build_baseline(&s);
    ntasi_smc_battery_derive(&s, &r);
    check(r.remaining_used_big_endian && r.remaining_mah == 3000u,
          "reference byte order is used when it is the plausible one");
    check((r.warnings & NTASI_SMC_BATTERY_WARN_REMAINING_SWAPPED) == 0,
          "no swap warning for the reference order");

    /* A firmware that stored B0RM little-endian: only that reading is
     * physically possible, so it must win and be flagged. */
    build_baseline(&s);
    check(put16le(&s, "B0RM", 3000), "B0RM in the non-reference order");
    ntasi_smc_battery_derive(&s, &r);
    check(!r.remaining_used_big_endian && r.remaining_mah == 3000u,
          "the only plausible reading wins even against the reference");
    check(r.warnings & NTASI_SMC_BATTERY_WARN_REMAINING_SWAPPED,
          "a non-reference byte order is reported");
    check(ntasi_smc_battery_report_is_publishable(&r),
          "a swapped-but-resolved reading is still publishable");

    /* Both readings small enough to be plausible: ambiguous, and the
     * reference order is used rather than a coin flip. */
    build_baseline(&s);
    check(put16_swapped(&s, "B0RM", 0x0102), "B0RM with two small bytes");
    ntasi_smc_battery_derive(&s, &r);
    check(r.warnings & NTASI_SMC_BATTERY_WARN_REMAINING_AMBIGUOUS,
          "an undecidable byte order is reported as ambiguous");
    check(r.remaining_mah == 0x0102u, "ambiguity resolves to the reference order");

    /* Neither reading fits under the capacity ceiling. */
    ntasi_smc_battery_sample_init(&s);
    check(put8(&s, "BNCB", 3), "BNCB accepted");
    check(put16le(&s, "B0FC", 100), "an implausibly small B0FC");
    check(put16_swapped(&s, "B0RM", 0xF0F0), "B0RM far above capacity");
    ntasi_smc_battery_derive(&s, &r);
    check(r.warnings & NTASI_SMC_BATTERY_WARN_NO_REMAINING,
          "no plausible byte order is a hard failure");
    check(!ntasi_smc_battery_report_is_publishable(&r),
          "an unresolvable charge level is not publishable");

    /* Firmware-stated native B0RM (macOS 27+, BCF0 width 1): when both byte
     * orders fit under B0FC (e.g. 4865 mAh = 0x1301 LE vs 275 mAh = 0x0113 BE),
     * native LE must win cleanly with no swap or ambiguity warning. */
    build_baseline(&s);
    check(put16le(&s, "B0FC", 5500), "B0FC 5500 mAh");
    check(put16le(&s, "B0RM", 4865), "B0RM 4865 mAh (01 13, both fit <= 6050)");
    s.b0rm_native.present = true;
    s.b0rm_native.value = true;
    ntasi_smc_battery_derive(&s, &r);
    check(!r.remaining_used_big_endian && r.remaining_mah == 4865u,
          "b0rm_native=true selects native LE when both byte orders fit");
    check((r.warnings & (NTASI_SMC_BATTERY_WARN_REMAINING_AMBIGUOUS |
                         NTASI_SMC_BATTERY_WARN_REMAINING_SWAPPED)) == 0,
          "b0rm_native=true clears ambiguity and swap warnings");

    /* Firmware-stated native B0RM whose native reading is impossible (> ceiling):
     * falls back to plausibility arbitration (big-endian). */
    build_baseline(&s);
    check(put16_swapped(&s, "B0RM", 3000), "B0RM 3000 mAh BE (LE = 0xB80B = 47115)");
    s.b0rm_native.present = true;
    s.b0rm_native.value = true;
    ntasi_smc_battery_derive(&s, &r);
    check(r.remaining_used_big_endian && r.remaining_mah == 3000u,
          "impossible native reading falls back to plausible big-endian");

    /* Firmware-stated big-endian B0RM (BCF0 width 4): wins cleanly when both
     * byte orders fit under B0FC, with no ambiguity warning. */
    build_baseline(&s);
    check(put16_swapped(&s, "B0RM", 0x0102), "B0RM with two small bytes");
    s.b0rm_native.present = true;
    s.b0rm_native.value = false;
    ntasi_smc_battery_derive(&s, &r);
    check(r.remaining_used_big_endian && r.remaining_mah == 0x0102u,
          "b0rm_native=false selects big-endian cleanly");
    check((r.warnings & NTASI_SMC_BATTERY_WARN_REMAINING_AMBIGUOUS) == 0,
          "b0rm_native=false clears ambiguity warning");
}

static void test_missing_inputs_fail_closed(void)
{
    struct ntasi_smc_battery_sample s;
    struct ntasi_smc_battery_report r;

    /* No cell count: no energy scale exists, so nothing may be published. */
    build_baseline(&s);
    s.cell_count.present = false;
    ntasi_smc_battery_derive(&s, &r);
    check(r.warnings & NTASI_SMC_BATTERY_WARN_NO_CELL_COUNT,
          "a missing BNCB is reported");
    check(r.capacity_mwh == NTASI_BATTERY_UNKNOWN_CAPACITY &&
              r.designed_capacity_mwh == NTASI_BATTERY_UNKNOWN_CAPACITY,
          "capacities are UNKNOWN without a cell count");
    check(!ntasi_smc_battery_report_is_publishable(&r),
          "a battery with no energy scale is not publishable");

    /* An implausible cell count is treated the same as none. */
    build_baseline(&s);
    check(put8(&s, "BNCB", 99), "an implausible BNCB");
    ntasi_smc_battery_derive(&s, &r);
    check(r.warnings & NTASI_SMC_BATTERY_WARN_NO_CELL_COUNT,
          "an out-of-range BNCB is refused");

    /* No full-charge capacity: Windows would divide by an unknown. */
    build_baseline(&s);
    s.full_mah.present = false;
    ntasi_smc_battery_derive(&s, &r);
    check(r.warnings & NTASI_SMC_BATTERY_WARN_NO_FULL_CAPACITY,
          "a missing B0FC is reported");
    check(!ntasi_smc_battery_report_is_publishable(&r),
          "no full-charge capacity means not publishable");

    /* An entirely empty sample must not crash and must not publish. */
    ntasi_smc_battery_sample_init(&s);
    ntasi_smc_battery_derive(&s, &r);
    check(!ntasi_smc_battery_report_is_publishable(&r),
          "an empty sample is not publishable");
    check(r.charge_state == NTASI_SMC_CHARGE_UNKNOWN,
          "an empty sample has an unknown charge state");
    check(r.warnings & NTASI_SMC_BATTERY_WARN_STATE_UNKNOWN,
          "an unknown charge state is reported");

    /* A NULL sample is handled the same way. */
    ntasi_smc_battery_derive(NULL, &r);
    check(!ntasi_smc_battery_report_is_publishable(&r),
          "a NULL sample yields an unpublishable report");
    ntasi_smc_battery_derive(&s, NULL); /* must not crash */
}

static void test_rate_conflicts_fail_closed(void)
{
    struct ntasi_smc_battery_sample s;
    struct ntasi_smc_battery_report r;

    /* B0AP and B0AC x B0AV disagreeing in sign means one of the two
     * conventions is wrong; refuse to guess. */
    build_baseline(&s);
    check(put32le(&s, "B0AP", 12000), "B0AP positive");
    check(put16le(&s, "B0AC", (uint16_t)(int16_t)-1000), "B0AC negative");
    ntasi_smc_battery_derive(&s, &r);
    check(r.rate_mw == (int32_t)NTASI_BATTERY_UNKNOWN_RATE,
          "conflicting rate sources yield BATTERY_UNKNOWN_RATE");
    check(r.warnings & NTASI_SMC_BATTERY_WARN_RATE_SIGN_CONFLICT,
          "a rate sign conflict is reported");
    check(ntasi_smc_battery_report_is_publishable(&r),
          "an unknown rate does not block publication");

    /* A rate whose sign contradicts the independently derived state is also
     * refused: the baseline is discharging, so a positive rate is wrong. */
    build_baseline(&s);
    check(put32le(&s, "B0AP", 12000), "B0AP positive while discharging");
    ntasi_smc_battery_derive(&s, &r);
    check(r.rate_mw == (int32_t)NTASI_BATTERY_UNKNOWN_RATE,
          "a rate contradicting the charge state is refused");
    check(r.warnings & NTASI_SMC_BATTERY_WARN_RATE_SIGN_CONFLICT,
          "the contradiction is reported");

    /* With no B0AP at all, the current-derived value is used. */
    build_baseline(&s);
    check(put16le(&s, "B0AC", (uint16_t)(int16_t)-1000), "B0AC negative");
    ntasi_smc_battery_derive(&s, &r);
    check(r.rate_mw == (-1000 * 11200) / 1000, "Rate derived from B0AC x B0AV");

    /* Neither source present. */
    build_baseline(&s);
    ntasi_smc_battery_derive(&s, &r);
    check(r.rate_mw == (int32_t)NTASI_BATTERY_UNKNOWN_RATE,
          "no rate source yields BATTERY_UNKNOWN_RATE");
    check(r.warnings & NTASI_SMC_BATTERY_WARN_NO_RATE, "a missing rate is reported");
}

static void test_capacity_is_clamped_to_full(void)
{
    struct ntasi_smc_battery_sample s;
    struct ntasi_smc_battery_report r;

    /* A pack reading slightly above its own full-charge estimate must render
     * as 100%, never as more. */
    build_baseline(&s);
    check(put16_swapped(&s, "B0RM", 6050), "B0RM just above B0FC");
    ntasi_smc_battery_derive(&s, &r);
    check(r.capacity_mwh == r.full_charged_capacity_mwh,
          "Capacity is clamped to FullChargedCapacity");
    check((r.warnings & NTASI_SMC_BATTERY_WARN_NO_REMAINING) == 0,
          "a small overshoot is not treated as a byte-order failure");
}

static void test_ac_presence_fallback(void)
{
    struct ntasi_smc_battery_sample s;
    struct ntasi_smc_battery_report r;

    build_baseline(&s);
    check(put8(&s, "CHCE", 1), "charger present");
    check(put8(&s, "CHCC", 1), "AC charge capable");
    check(put64le(&s, "CHNC", 0), "no reasons to withhold charge");
    s.ac_online.present = false; /* CHIS absent */
    ntasi_smc_battery_derive(&s, &r);
    check(r.power_state & NTASI_BATTERY_POWER_ON_LINE,
          "AC presence falls back to CHCE");
    check(r.warnings & NTASI_SMC_BATTERY_WARN_AC_DERIVED,
          "the fallback is recorded rather than silent");
}

int main(void)
{
    test_ingest_rejects_wrong_widths();
    test_signed_keys();
    test_capacity_conversion();
    test_discharging_baseline();
    test_charging();
    test_full_and_critical();
    test_no_power_flags_force_discharging();
    test_chnc_semantics();
    test_ac_current_threshold();
    test_remaining_byte_order_arbitration();
    test_missing_inputs_fail_closed();
    test_rate_conflicts_fail_closed();
    test_capacity_is_clamped_to_full();
    test_ac_presence_fallback();
    printf("AppleSmcBatteryCore: SMC -> Windows battery mapping passed\n");
    return 0;
}
