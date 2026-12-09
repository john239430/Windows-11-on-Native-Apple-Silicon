/* SPDX-License-Identifier: MIT */
#ifndef APPLE_SMC_BATTERY_TELEMETRY_H
#define APPLE_SMC_BATTERY_TELEMETRY_H

#include <stddef.h>
#include <stdint.h>

/*
 * Structured start telemetry for AppleSmcBattery, in the shape established by
 * drivers/AppleBcmWifi/AppleBcmWifiTelemetry.h and
 * drivers/AppleDart/AppleDartTelemetry.h: a fixed-width REG_BINARY record with
 * a stable magic, an append-only field list, and a _Static_assert on the size
 * AND on every offset a decoder reads.
 *
 * WHERE IT IS WRITTEN.  Under PLUGPLAY_REGKEY_DRIVER -- the driver's own
 * software key -- never PLUGPLAY_REGKEY_DEVICE.  A real defect was found in
 * this tree's AppleDisplay implementation, where a device-key open failure hit
 * a bare `return;` and the telemetry silently never landed; every failure path
 * in AppleSmcBatteryPublishTelemetry() is logged instead of swallowed.
 *
 * On a running desktop the record is at
 *
 *   HKLM\SYSTEM\CurrentControlSet\Control\Class
 *       \{72631E54-78A4-11D0-BCF7-00AA00B7B32A}\<NNNN>
 *       \AppleSmcBatteryStartTelemetryV1      (REG_BINARY)
 *
 * ({72631E54-...} is the Battery setup class, from AppleSmcBattery.inx.)
 *
 * WHAT IT IS FOR.  This driver's whole visible behaviour is binary: either
 * Windows shows a battery or it shows nothing at all.  QueryTag returns
 * STATUS_NO_SUCH_DEVICE for as long as
 * ntasi_smc_battery_report_is_publishable() is false, and Windows renders that
 * as "no battery present" -- indistinguishable, from the desktop, from a
 * driver that never loaded, a devnode that never started, an SMC transport
 * that never came up, and a decoder that read every key correctly but found
 * one required value missing.  The gate's own inputs are therefore the most
 * valuable thing in the record and are recorded verbatim:
 *
 *   gate_warnings / gate_fatal_warnings   report->warnings, and the subset in
 *                                         NTASI_SMC_BATTERY_FATAL_MASK
 *   gate_capacity_mwh                     BATTERY_UNKNOWN_CAPACITY here is a
 *                                         refusal
 *   gate_full_charged_capacity_mwh        BATTERY_UNKNOWN_CAPACITY or 0 here
 *                                         is a refusal
 *   poll_required_missing                 how many of BNCB/B0FC/B0RM the last
 *                                         poll failed to decode
 *   last_failed_key*                      which one, and the width mismatch if
 *                                         that is why
 *
 * Read together those four say which of the four indistinguishable failures
 * actually happened, without a kernel debugger and without the device being
 * started.
 *
 * THE SUCCESS MARKER.  success_marker is written ONLY when the report first
 * passes the publication gate. Its absence is evidence -- a record whose
 * success_marker is zero is a positive statement that Windows was never told a
 * battery exists, which is otherwise unobservable after the fact.
 *
 * REAL STATUS, NOT THE FRAMEWORK'S.  Every NTSTATUS below is stored at the
 * site that produced it, before KMDF/PnP collapses it. A battery devnode that
 * fails PrepareHardware shows problem=10/0xC0000182 no matter which of the
 * resource checks refused it, and a D0Entry failure is reported by the
 * framework, not by the callee; prepare_hardware_status, class_register_status
 * and poll_thread_status keep the original.
 *
 * NOTHING HERE WRITES TO THE SMC.  The record is assembled from state the
 * driver already holds; publishing it issues no mailbox traffic.
 *
 * WHAT VERSION 2 ADDED, AND WHY.  Version 1 could say whether a battery was
 * ever published.  It could not say whether the driver was still ALIVE: every
 * field in it is a level, not a rate, so a poll loop that stopped (link gone,
 * or blocked forever inside the owning devnode's IOCTL) leaves a record that
 * is indistinguishable from a healthy one, while Windows keeps rendering the
 * last state it was told.  That is exactly the shape of "the charger was
 * unplugged and nothing updated".  Version 2 appends absolute timestamps and
 * the notification path's own counters so ONE read answers it:
 *
 *   last_poll_complete_time   compare against the reader's own clock.  Older
 *                             than a couple of poll intervals means the loop
 *                             is not completing passes at all.
 *   last_good_poll_time       the last pass that produced a publishable
 *                             report; what staleness is measured from.
 *   last_notify_time /        did this driver ever tell battc anything, when,
 *   notify_count              and how many times.
 *   last_query_status_time /  is the OTHER end still asking?  A driver that
 *   query_status_count        notifies into a stack that stopped querying is a
 *                             different defect from one that never notifies.
 *   notify_power_state, ...   the thresholds battc armed, verbatim.
 *   driver_version            which build wrote this record.  A reinstall
 *                             leaves the previous build's instance key behind
 *                             with a frozen record in it, and reading the
 *                             wrong one has already cost a diagnosis here.
 */

#define APPLE_SMC_BATTERY_TELEMETRY_SIGNATURE UINT32_C(0x54425341) /* "ASBT" */
/*
 * Version 2. Any future version APPENDS fields; it never moves or removes one,
 * and the registry value name stays put so an existing decoder keeps finding
 * the record. `size` (not the value name) is what says how much is there --
 * which is also why the value name and the struct name still say "V1": they
 * name the record FAMILY, and `version` is the revision within it.
 */
#define APPLE_SMC_BATTERY_TELEMETRY_VERSION 2u
#define APPLE_SMC_BATTERY_TELEMETRY_VALUE L"AppleSmcBatteryStartTelemetryV1"

/*
 * This driver's DriverVer, packed as (major << 24) | (minor << 16) |
 * (build << 8) | revision, so a record identifies the build that wrote it
 * without anyone having to correlate timestamps.  Must track
 * AppleSmcBattery.inx; tests/test_ntasi_driver_telemetry.py asserts it does.
 */
#define APPLE_SMC_BATTERY_TELEMETRY_DRIVER_VERSION UINT32_C(0x00050200)

/*
 * Written into success_marker at the moment the report first passes
 * ntasi_smc_battery_report_is_publishable(). Zero means it never did.
 */
#define APPLE_SMC_BATTERY_TELEMETRY_SUCCESS_MARKER UINT32_C(0x4C425550) /* "PUBL" */

/*
 * Bring-up stage, monotonically increasing along the driver's own sequence.
 * A record that never gets past APPLE_SMC_BATTERY_STAGE_LINK_OPEN never
 * reached the SMC-owning devnode at all, which is a completely different
 * problem from a decode that came up short.
 */
enum apple_smc_battery_stage {
    APPLE_SMC_BATTERY_STAGE_NONE = 0,
    /* EvtDeviceAdd ran: the devnode exists and this driver is bound. */
    APPLE_SMC_BATTERY_STAGE_DEVICE_ADD = 1,
    /* EvtPrepareHardware accepted the empty _CRS. */
    APPLE_SMC_BATTERY_STAGE_PREPARE_HARDWARE = 2,
    /* BatteryClassInitializeDevice succeeded; battc knows about us. */
    APPLE_SMC_BATTERY_STAGE_CLASS_REGISTERED = 3,
    /* The polling thread is running. */
    APPLE_SMC_BATTERY_STAGE_POLL_RUNNING = 4,
    /* GUID_DEVINTERFACE_APPLE_SMC opened: AppleSmcGpio.sys is present. */
    APPLE_SMC_BATTERY_STAGE_LINK_OPEN = 5,
    /* GET_STATUS answered and reported the SMC session up. */
    APPLE_SMC_BATTERY_STAGE_SESSION_UP = 6,
    /* At least one SMC key was read and decoded. */
    APPLE_SMC_BATTERY_STAGE_KEY_DECODED = 7,
    /* A full poll pass completed and a report was derived. */
    APPLE_SMC_BATTERY_STAGE_REPORT_DERIVED = 8,
    /* The report passed the publication gate: Windows can see a battery. */
    APPLE_SMC_BATTERY_STAGE_PUBLISHABLE = 9,
    /* battc asked for and was handed a live tag. */
    APPLE_SMC_BATTERY_STAGE_COMPLETE = 10,
};

/* Boolean state, kept in one word so no field below duplicates another. */
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_CLASS_REGISTERED UINT32_C(0x00000001)
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_POLL_RUNNING     UINT32_C(0x00000002)
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_LINK_OPEN        UINT32_C(0x00000004)
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_SESSION_UP       UINT32_C(0x00000008)
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_SESSION_CRASHED  UINT32_C(0x00000010)
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_PUBLISHABLE      UINT32_C(0x00000020)
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_EVER_PUBLISHABLE UINT32_C(0x00000040)
/* QueryTag actually handed battc a live tag -- Windows saw a battery. */
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_TAG_SERVED       UINT32_C(0x00000080)
/* QueryTag was asked and refused with STATUS_NO_SUCH_DEVICE. */
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_TAG_REFUSED      UINT32_C(0x00000100)
/* B0RM had to be read big-endian (macsmc-power.c:563 swab16). */
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_REMAINING_SWAPPED UINT32_C(0x00000200)
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_TEMPERATURE_VALID UINT32_C(0x00000400)
/* The _CRS carried at least one resource, which the contract forbids. */
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_UNEXPECTED_CRS   UINT32_C(0x00000800)
/*
 * A class callback refused a report that had passed the publication gate,
 * because no poll pass had refreshed it inside
 * NTASI_SMC_BATTERY_STALE_LIMIT_MS.  This is the one flag that says "the
 * numbers are fine and the driver is not": the report is publishable and is
 * being declined anyway, because it is no longer an observation.
 */
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_STALE            UINT32_C(0x00001000)
/*
 * GET_STATUS came back STATUS_INVALID_DEVICE_REQUEST: GpioClx refused to
 * route the diagnostic IOCTL and AppleSmcGpio never saw it.  This is the one
 * flag that says the transport can NEVER come up as currently wired --
 * msgpioclx dispatches controller-specific functions only for resource-hub
 * connection handles, and a device-interface handle is not one -- so no
 * amount of polling, reopening or reinstalling this driver changes it.  The
 * fix lives on the AppleSmcGpio side (serve the surface before GpioClx's
 * queues) or in firmware (a devnode GpioClx does not own).  Distinguishes
 * "the owner is missing" (link_open_status) and "the owner is too old"
 * (STATUS_REVISION_MISMATCH in link_query_status) from "the owner is fine
 * and unreachable by construction", which are three different fixes.
 */
#define APPLE_SMC_BATTERY_TELEMETRY_FLAG_TRANSPORT_UNROUTABLE \
    UINT32_C(0x00002000)

/*
 * Fixed-width REG_BINARY record.
 *
 * The 64-bit field leads so natural alignment inserts no compiler padding
 * anywhere; every offset asserted below is load-bearing for the decoder and is
 * exercised by tests/AppleSmcBatteryTelemetryTests.c, which round-trips the
 * struct through a byte buffer.
 */
struct apple_smc_battery_start_telemetry_v1 {
    /* The SMC's shared-memory address, as reported by the owning miniport.
     * Non-zero here is proof the RTKit handshake completed on the other
     * devnode, which nothing else in this driver can establish. */
    uint64_t shmem_address;

    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t stage;
    uint32_t flags;
    uint32_t success_marker;

    /* -- real statuses, stored where they were produced ------------------- */
    /* The last status this driver returned from a PnP/power callback. */
    int32_t terminal_status;
    int32_t prepare_hardware_status;
    int32_t class_register_status;
    int32_t poll_thread_status;
    /* STATUS_DEVICE_DOES_NOT_EXIST here means AppleSmcGpio.sys never
     * published GUID_DEVINTERFACE_APPLE_SMC -- the battery driver is fine and
     * the transport owner is missing. */
    int32_t link_open_status;
    int32_t link_query_status;
    int32_t last_key_info_status;
    int32_t last_read_key_status;

    /* -- the publication gate's inputs ------------------------------------ *
     * ntasi_smc_battery_report_is_publishable() is false when any of:
     *   (gate_warnings & gate_fatal_warnings) != 0
     *   gate_capacity_mwh == 0xFFFFFFFF
     *   gate_full_charged_capacity_mwh == 0xFFFFFFFF or == 0
     * so these four fields fully explain a refusal. */
    uint32_t gate_warnings;
    uint32_t gate_fatal_warnings;
    uint32_t gate_capacity_mwh;
    uint32_t gate_full_charged_capacity_mwh;
    uint32_t gate_designed_capacity_mwh;
    uint32_t gate_remaining_mah;
    uint32_t gate_charge_state;
    uint32_t gate_power_state;
    uint32_t gate_nominal_pack_voltage_mv;

    /* -- last poll pass, from struct ntasi_smc_battery_poll_stats --------- */
    uint32_t poll_attempted;
    uint32_t poll_decoded;
    uint32_t poll_unreadable;
    uint32_t poll_width_refused;
    uint32_t poll_required_missing;
    uint32_t poll_count;
    uint32_t publish_count;
    uint32_t battery_tag;

    /* -- transport ------------------------------------------------------- */
    uint32_t last_result_code;
    uint32_t consecutive_failures;
    uint32_t link_open_count;

    /* The last required key that did not decode, as four ASCII characters
     * (not NUL-terminated), plus the two widths that disagreed.  A firmware
     * width of 0 means GET_KEY_INFO itself failed. */
    char last_failed_key[4];
    uint32_t last_failed_key_firmware_size;
    uint32_t last_failed_key_expected_size;

    /* Explicit, so the struct's 8-byte alignment inserts no IMPLICIT tail
     * padding that a decoder would have to guess at. */
    uint32_t reserved0;

    /* -- version 2: the notification path -------------------------------- *
     *
     * Everything above is a level.  Everything here is a rate or a clock,
     * because "the battery is right but never changes" cannot be diagnosed
     * from levels alone.  All six timestamps are KeQuerySystemTime units --
     * 100 ns since 1601-01-01 UTC, i.e. exactly what
     * [DateTime]::UtcNow.ToFileTimeUtc() returns -- so a single read plus the
     * reader's own clock gives an age in seconds.  Zero means "never".
     */
    uint64_t last_poll_start_time;
    uint64_t last_poll_complete_time;
    /* The last pass whose report PASSED the publication gate.  The staleness
     * rule is measured from this, not from last_poll_complete_time: a pass
     * that ran and decoded nothing refreshes the loop's liveness but not the
     * report's, and it has already made the report unpublishable anyway. */
    uint64_t last_good_poll_time;
    uint64_t last_notify_time;
    /* When the derived PowerState last actually differed -- the AC/charging
     * transition itself, independent of whether anyone was told. */
    uint64_t last_power_state_change_time;
    /* When battc last asked.  A driver that notifies into a stack which
     * stopped querying is a different defect from one that never notifies. */
    uint64_t last_query_status_time;
    uint64_t last_query_tag_time;

    uint32_t driver_version;
    /* BatteryClassStatusNotify's own return, which the poll loop otherwise
     * discards. */
    int32_t last_notify_status;
    uint32_t notify_count;
    /* Poll passes that produced a report battc did not need to hear about. */
    uint32_t notify_skipped_count;
    uint32_t query_status_count;
    uint32_t query_tag_count;
    uint32_t set_status_notify_count;
    uint32_t disable_status_notify_count;
    /* Passes where the SMC link was not open, so nothing could be sampled.
     * Since 0.4.0.0 these degrade the report rather than leaving the previous
     * one in place. */
    uint32_t missed_pass_count;
    /* Class callbacks that refused a publishable-but-stale report. */
    uint32_t stale_refusal_count;
    /* The PowerState before the last change, so one read shows the
     * transition and not just its result. */
    uint32_t previous_power_state;
    /* The criteria battc armed through SetStatusNotify, verbatim. */
    uint32_t notify_power_state;
    uint32_t notify_low_capacity_mwh;
    uint32_t notify_high_capacity_mwh;
    /* NTASI_SMC_BATTERY_STALE_LIMIT_MS as this build was compiled with, so a
     * decoder can apply the rule without knowing the constant. */
    uint32_t stale_limit_ms;

    /* Explicit tail padding again, for the same reason as reserved0. */
    uint32_t reserved1;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
/*
 * Size AND offsets. This repository has repeatedly been burned by struct
 * offsets that were believed rather than verified, so the decoder's view of
 * this record is pinned field by field: a reordered or resized field breaks
 * the build here instead of silently relabelling every value after it.
 * AppleSmcBatteryTelemetry.layout.json carries the same numbers and
 * tests/test_ntasi_driver_telemetry.py asserts the two agree.
 */
#define APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(_field, _offset)           \
    _Static_assert(offsetof(struct apple_smc_battery_start_telemetry_v1,     \
                            _field) == (_offset),                            \
                   "ASBT offset moved: " #_field)

_Static_assert(sizeof(struct apple_smc_battery_start_telemetry_v1) == 280u,
               "ASBT ABI size changed without a version bump");

APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(shmem_address, 0u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(signature, 8u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(version, 12u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(size, 16u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(stage, 20u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(flags, 24u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(success_marker, 28u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(terminal_status, 32u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(prepare_hardware_status, 36u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(class_register_status, 40u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(poll_thread_status, 44u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(link_open_status, 48u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(link_query_status, 52u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_key_info_status, 56u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_read_key_status, 60u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(gate_warnings, 64u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(gate_fatal_warnings, 68u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(gate_capacity_mwh, 72u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(gate_full_charged_capacity_mwh, 76u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(gate_designed_capacity_mwh, 80u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(gate_remaining_mah, 84u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(gate_charge_state, 88u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(gate_power_state, 92u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(gate_nominal_pack_voltage_mv, 96u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(poll_attempted, 100u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(poll_decoded, 104u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(poll_unreadable, 108u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(poll_width_refused, 112u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(poll_required_missing, 116u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(poll_count, 120u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(publish_count, 124u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(battery_tag, 128u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_result_code, 132u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(consecutive_failures, 136u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(link_open_count, 140u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_failed_key, 144u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_failed_key_firmware_size, 148u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_failed_key_expected_size, 152u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(reserved0, 156u);
/* Version 2 appends from here; nothing above may move. */
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_poll_start_time, 160u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_poll_complete_time, 168u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_good_poll_time, 176u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_notify_time, 184u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_power_state_change_time, 192u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_query_status_time, 200u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_query_tag_time, 208u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(driver_version, 216u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(last_notify_status, 220u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(notify_count, 224u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(notify_skipped_count, 228u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(query_status_count, 232u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(query_tag_count, 236u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(set_status_notify_count, 240u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(disable_status_notify_count, 244u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(missed_pass_count, 248u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(stale_refusal_count, 252u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(previous_power_state, 256u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(notify_power_state, 260u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(notify_low_capacity_mwh, 264u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(notify_high_capacity_mwh, 268u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(stale_limit_ms, 272u);
APPLE_SMC_BATTERY_TELEMETRY_ASSERT_OFFSET(reserved1, 276u);
#endif

#endif
