/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SMC_BATTERY_CORE_H
#define NTASI_APPLE_SMC_BATTERY_CORE_H

/*
 * SMC battery/charger telemetry -> Windows battery-class values.
 *
 * This is the host-testable seam of the battery miniport: it takes raw SMC
 * key payloads exactly as `ntasi_smc_session_read()` returns them and
 * produces the numbers a `battc.sys` miniport hands back from
 * BCLASS_QUERY_STATUS / BCLASS_QUERY_INFORMATION.  It has no WDK, MMIO or
 * RTKit dependency so every conversion can be pinned by a host test.
 *
 * WHY A MINIPORT AND NOT AN ACPI CONTROL-METHOD BATTERY
 * -----------------------------------------------------
 * Windows can source a battery two ways: the inbox `CmBatt.sys` reading
 * ACPI `PNP0C0A` `_BST`/`_BIX`/`_STA` control methods, or a `battc.sys`
 * miniport.  CmBatt is itself a battc miniport whose backend happens to be
 * AML, so the two differ only in where the numbers come from.
 *
 * On this platform the ACPI route is not merely inconvenient, it is not
 * implementable:
 *
 *  - The SMC is not a register file.  Reading a key means an RTKit
 *    HELLO/EPMAP/power-state handshake, an endpoint-0x20 command with a
 *    4-bit rotating message id, a mailbox poll with a timeout, and a
 *    shared-memory window handed back by the coprocessor at run time.  AML
 *    has `OperationRegion`/`Field` for flat MMIO and nothing for any of
 *    that.
 *  - No ASL in this firmware contains a single `OperationRegion`.  Every
 *    published method is a constant (`_STA` returns 0x0F; the DRT0/ANS0
 *    SSDTs bake PEI-derived values into `AmlCodeGenMethodRetInteger` at DXE
 *    time).  There is no live-read precedent to extend.
 *  - The SMC mailbox has exactly one owner.  `\_SB.SMCG` (`NTAS0052`) is
 *    published unconditionally and `AppleSmcGpio.sys` drives it for the MTP
 *    trackpad reset lines.  AML touching the same mailbox concurrently, from
 *    arbitrary ACPI thread context, would corrupt both.
 *  - Control-method batteries refresh on `Notify(BAT0, 0x80)` from a GPE.
 *    This platform has no ACPI GPE block and no SCI; AIC lines are consumed
 *    by the HAL extension.  A CmBatt battery here could never announce a
 *    change.
 *
 * A miniport needs none of that: no ACPI method, no GPE, no interrupt, and
 * no new GSIV (which matters -- AIC2 GSIVs above 1019 need a CSRT ALI2
 * alias, and a published-GSIV collision is already a suspect in an
 * unrelated boot failure).  Status changes are announced with
 * `BatteryClassStatusNotify` from a timer, which is all the polled SMC
 * transport can support anyway.
 *
 * PROVENANCE
 * ----------
 * Key meanings and unit conversions come from Linux
 * `drivers/power/supply/macsmc-power.c` at linux-asahi commit
 * 030248d39b401c94695c9f7df2fed630d35120cd -- the same commit
 * ../AppleSmc is already pinned against -- cross-checked against the Asahi
 * hardware notes (AsahiLinux/docs `docs/hw/soc/smc.md`).  Cited line numbers
 * are macsmc-power.c unless marked "smc.md".
 *
 * Windows-side structure layouts and constants are transcribed from the
 * Windows SDK headers actually used by this tree's cross-build,
 * `Include/10.0.26100.0/shared/poclass.h` and `.../batclass.h`; the miniport
 * static-asserts the duplicated constants below against the real headers so
 * a transcription error cannot survive a compile.
 *
 * NOTHING HERE WRITES.  Battery reporting is read-only by construction: the
 * only SMC command this module's data ever comes from is READ_KEY.  Charge
 * control (CH0I/CH0C/CHTE/CH0B/CH0K), charge limits (CHWA/CHLS) and
 * notification arming (NTAP) are deliberately absent.
 */

#include <stdbool.h>
#include <stdint.h>

/* -- Windows constants (poclass.h) ---------------------------------------- */

#define NTASI_BATTERY_POWER_ON_LINE 0x00000001u /* poclass.h:392 */
#define NTASI_BATTERY_DISCHARGING   0x00000002u /* poclass.h:393 */
#define NTASI_BATTERY_CHARGING      0x00000004u /* poclass.h:394 */
#define NTASI_BATTERY_CRITICAL      0x00000008u /* poclass.h:395 */

#define NTASI_BATTERY_UNKNOWN_CAPACITY 0xFFFFFFFFu /* poclass.h:124 */
#define NTASI_BATTERY_UNKNOWN_VOLTAGE  0xFFFFFFFFu /* poclass.h:386 */
#define NTASI_BATTERY_UNKNOWN_RATE     0x80000000u /* poclass.h:387 */
#define NTASI_BATTERY_UNKNOWN_TIME     0xFFFFFFFFu /* poclass.h:140 */

#define NTASI_BATTERY_SYSTEM_BATTERY 0x80000000u /* poclass.h:128 */
#define NTASI_BATTERY_SEALED         0x10000000u /* poclass.h:131 */

/*
 * macsmc-power.c:30. Not reported by the SMC; Asahi describes it as "a good
 * conversion factor for charge to energy across machines" and multiplies it
 * by the cell count from BNCB (:1018). Sanity anchor for J414s: BNCB = 3
 * gives 11400 mV, and a ~6100 mAh B0DC then yields ~69.5 Wh against the
 * published 70 Wh pack -- which is what makes the mAh->mWh direction
 * checkable rather than merely asserted.
 */
#define NTASI_SMC_NOMINAL_CELL_VOLTAGE_MV 3800u

/* macsmc-power.c:88-94 (CH0R) and :78-86 (CHNC). */
#define NTASI_SMC_CH0R_LOWER_FLAGS 0x0000FFFFull
#define NTASI_SMC_CH0R_BMS_BUSY    (1ull << 8)
#define NTASI_SMC_CHNC_BATTERY_FULL (1ull << 0)
#define NTASI_SMC_CHNC_BMS_BUSY     (1ull << 23)

/* macsmc-power.c:99-100. */
#define NTASI_SMC_ACST_CAN_BOOT_IBOOT (1u << 1)
#define NTASI_SMC_ACST_CAN_BOOT_AP    (1u << 2)

/* macsmc-power.c:233-235: an input current limit this low means the adapter
 * is not actually supplying the system. */
#define NTASI_SMC_AC_CURRENT_DISCHARGE_THRESHOLD 100u

/* -- decoded sample ------------------------------------------------------- */

/*
 * One decoded reading.  `present` distinguishes "key absent or unreadable"
 * from "value happens to be zero" -- a distinction macsmc-power.c relies on
 * throughout, and one that silently collapsing to 0 would destroy.
 */
struct ntasi_smc_u16 {
    bool present;
    uint16_t value;
};

struct ntasi_smc_s16 {
    bool present;
    int16_t value;
};

struct ntasi_smc_u32 {
    bool present;
    uint32_t value;
};

struct ntasi_smc_s32 {
    bool present;
    int32_t value;
};

struct ntasi_smc_u64 {
    bool present;
    uint64_t value;
};

struct ntasi_smc_u8 {
    bool present;
    uint8_t value;
};

struct ntasi_smc_flag {
    bool present;
    bool value;
};

/*
 * B0RM is stored in the opposite byte order from every other ui16 key
 * (macsmc-power.c:563 applies swab16(); smc.md:79 says "in reverse byte
 * order").  Rather than hardcode that, both readings are carried and
 * arbitrated at derive time, because a plausible-but-wrong remaining
 * capacity is precisely the failure that cannot be spotted afterwards.
 */
struct ntasi_smc_u16_pair {
    bool present;
    uint16_t little_endian;
    uint16_t big_endian;
};

struct ntasi_smc_battery_sample {
    /* identity / static */
    struct ntasi_smc_u8 cell_count;      /* BNCB, :1017 */
    struct ntasi_smc_u16 cycle_count;    /* B0CT, :586; smc.md:74 */
    struct ntasi_smc_flag bad;           /* BBAD, :594 */

    /* capacity */
    struct ntasi_smc_u16 design_mah;     /* B0DC, :554; smc.md:77 */
    struct ntasi_smc_u16 full_mah;       /* B0FC, :558; smc.md:78 */
    struct ntasi_smc_u16_pair remaining_mah; /* B0RM, :562-563; smc.md:79 */
    /*
     * B0RM's byte order as the firmware states it: present once BCF0's
     * width is known (GET_KEY_INFO).  A 1-byte BCF0 is the macOS 27 SMC
     * firmware, whose B0RM is in native (little-endian) order rather than
     * the gas gauge's big-endian pass-through (macsmc-power.c b0rm_native,
     * fw_ge_27).  Absent: decide by plausibility against B0FC only.
     */
    struct ntasi_smc_flag b0rm_native;

    /* instantaneous */
    struct ntasi_smc_u16 voltage_mv;     /* B0AV, :503; smc.md:75 */
    struct ntasi_smc_s16 current_ma;     /* B0AC, :507 */
    struct ntasi_smc_s32 power_mw;       /* B0AP, :511 */
    struct ntasi_smc_u16 temperature_dk; /* B0AT, :578 (0.1 K) */
    struct ntasi_smc_u16 terminal_mv;    /* BITV, :515 */

    /* time */
    struct ntasi_smc_u16 minutes_to_empty; /* B0TE, :487; smc.md:80 */
    struct ntasi_smc_u16 minutes_to_full;  /* B0TF, :491; smc.md:81 */

    /* state */
    struct ntasi_smc_flag fully_charged;   /* BSFC, :238 */
    struct ntasi_smc_flag charger_present; /* CHCE, :216 */
    struct ntasi_smc_flag charge_capable;  /* CHCC, :223 */
    struct ntasi_smc_flag system_charging; /* CHSC, :290 */
    struct ntasi_smc_u64 no_charge_flags;  /* CHNC, :270 */
    struct ntasi_smc_u32 no_power_flags;   /* CH0R, :211 */

    /* adapter */
    struct ntasi_smc_u32 ac_online;        /* CHIS, :752 */
    struct ntasi_smc_u32 ac_status;        /* ACSt, :443 */
    struct ntasi_smc_u16 ac_current_ma;    /* AC-i, :760, :233 */
};

/* -- derived, Windows-facing result --------------------------------------- */

enum ntasi_smc_charge_state {
    NTASI_SMC_CHARGE_UNKNOWN = 0,
    NTASI_SMC_CHARGE_DISCHARGING,
    NTASI_SMC_CHARGE_CHARGING,
    NTASI_SMC_CHARGE_NOT_CHARGING,
    NTASI_SMC_CHARGE_FULL,
};

/*
 * Every reason the derivation had to fall back or could not decide.  The
 * miniport refuses to publish a battery at all while
 * NTASI_SMC_BATTERY_FATAL_MASK is nonzero: reporting a fabricated charge
 * level is worse than reporting no battery.
 */
#define NTASI_SMC_BATTERY_WARN_NO_CELL_COUNT       0x0001u
#define NTASI_SMC_BATTERY_WARN_NO_REMAINING        0x0002u
#define NTASI_SMC_BATTERY_WARN_REMAINING_AMBIGUOUS 0x0004u
#define NTASI_SMC_BATTERY_WARN_REMAINING_SWAPPED   0x0008u
#define NTASI_SMC_BATTERY_WARN_NO_FULL_CAPACITY    0x0010u
#define NTASI_SMC_BATTERY_WARN_NO_RATE             0x0020u
#define NTASI_SMC_BATTERY_WARN_RATE_SIGN_CONFLICT  0x0040u
#define NTASI_SMC_BATTERY_WARN_STATE_UNKNOWN       0x0080u
#define NTASI_SMC_BATTERY_WARN_AC_DERIVED          0x0100u

/*
 * A missing cell count means no mAh->mWh conversion; a missing or
 * unresolvable B0RM means no charge level. Either one makes the report
 * unusable as a battery.
 */
#define NTASI_SMC_BATTERY_FATAL_MASK                    \
    (NTASI_SMC_BATTERY_WARN_NO_CELL_COUNT |             \
     NTASI_SMC_BATTERY_WARN_NO_REMAINING |              \
     NTASI_SMC_BATTERY_WARN_NO_FULL_CAPACITY)

struct ntasi_smc_battery_report {
    /* BATTERY_INFORMATION (poclass.h:110-121) */
    uint32_t capabilities;
    uint8_t technology;
    char chemistry[4];
    uint32_t designed_capacity_mwh;
    uint32_t full_charged_capacity_mwh;
    uint32_t default_alert1_mwh;
    uint32_t default_alert2_mwh;
    uint32_t critical_bias;
    uint32_t cycle_count;

    /* BATTERY_STATUS (poclass.h:328-333) */
    uint32_t power_state;
    uint32_t capacity_mwh;
    uint32_t voltage_mv;
    int32_t rate_mw;

    /* BatteryEstimatedTime, in seconds (poclass.h:96, :140) */
    uint32_t estimated_time_s;
    /* BatteryTemperature, in tenths of a degree Kelvin (poclass.h:95) */
    uint32_t temperature_dk;
    bool temperature_valid;

    /* Derivation detail, for logging and for the capture cross-check. */
    enum ntasi_smc_charge_state charge_state;
    uint32_t nominal_pack_voltage_mv;
    uint16_t remaining_mah;
    bool remaining_used_big_endian;
    uint16_t warnings;
};

/* Clear a sample to "nothing observed". */
void ntasi_smc_battery_sample_init(struct ntasi_smc_battery_sample *sample);

/*
 * Feed one key's raw payload into the sample.
 *
 * `key` is the big-endian u32 encoding produced by ntasi_smc_key_encode();
 * `raw`/`size` are exactly what ntasi_smc_session_read() returned.  Returns
 * true if the key was recognised AND its payload size matched what this
 * module expects for it.  A size mismatch is refused rather than truncated:
 * every one of these keys has been observed at a fixed width, and a firmware
 * that changed one is a firmware whose meaning we no longer know.
 *
 * `size` should come from GET_KEY_INFO so the caller never invents a width.
 */
bool ntasi_smc_battery_ingest(struct ntasi_smc_battery_sample *sample,
                              uint32_t key,
                              const uint8_t *raw,
                              uint8_t size);

/* Port of macsmc_battery_get_status (macsmc-power.c:190-297). */
enum ntasi_smc_charge_state
ntasi_smc_battery_charge_state(const struct ntasi_smc_battery_sample *sample);

/*
 * mAh x mV / 1000 -> mWh, saturating rather than wrapping.  Windows treats
 * 0xFFFFFFFF as "unknown", so the saturation ceiling stops one short of it.
 */
uint32_t ntasi_smc_battery_mah_to_mwh(uint32_t mah, uint32_t nominal_mv);

/*
 * Produce the Windows-facing report.  Never fails: unavailable values are
 * reported as the documented BATTERY_UNKNOWN_* sentinels and recorded in
 * `warnings`, so the caller can decide whether the result is publishable.
 */
void ntasi_smc_battery_derive(const struct ntasi_smc_battery_sample *sample,
                              struct ntasi_smc_battery_report *report);

/* True when the report is complete enough to present to Windows. */
bool ntasi_smc_battery_report_is_publishable(
    const struct ntasi_smc_battery_report *report);

#endif
