/* SPDX-License-Identifier: MIT */

/*
 * Host tests for the AppleSmcBattery REG_BINARY telemetry record.
 *
 * The record is the only channel that survives a boot and says WHY Windows
 * shows no battery, so the properties that make it decodable are pinned here
 * rather than assumed:
 *
 *   1. The header compiles standalone -- no WDK, no <ntddk.h> -- which is what
 *      lets an offline decoder be generated from it.
 *   2. The struct has NO implicit padding anywhere.  Every field is contiguous
 *      with its predecessor and the last one ends exactly at sizeof.  This is
 *      checked from offsetof/sizeof, not from transcribed numbers: a third
 *      hand-copied offset table is exactly the failure this repository keeps
 *      paying for.
 *   3. A byte-level round trip: a value written into a field is readable at
 *      that field's offset in the raw bytes a decoder sees, in little-endian
 *      order.
 *   4. The magic and the success marker decode to the four ASCII characters
 *      the layout description claims.
 *
 * tests/test_ntasi_driver_telemetry.py covers the other direction: that
 * AppleSmcBatteryTelemetry.layout.json and the header's _Static_assert lines
 * agree field for field.
 */

#include "../AppleSmcBatteryTelemetry.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

typedef struct apple_smc_battery_start_telemetry_v1 record_t;

struct field {
    const char *name;
    size_t offset;
    size_t size;
};

#define FIELD(_name) \
    { #_name, offsetof(record_t, _name), sizeof(((record_t *)0)->_name) }

static const struct field fields[] = {
    FIELD(shmem_address),
    FIELD(signature),
    FIELD(version),
    FIELD(size),
    FIELD(stage),
    FIELD(flags),
    FIELD(success_marker),
    FIELD(terminal_status),
    FIELD(prepare_hardware_status),
    FIELD(class_register_status),
    FIELD(poll_thread_status),
    FIELD(link_open_status),
    FIELD(link_query_status),
    FIELD(last_key_info_status),
    FIELD(last_read_key_status),
    FIELD(gate_warnings),
    FIELD(gate_fatal_warnings),
    FIELD(gate_capacity_mwh),
    FIELD(gate_full_charged_capacity_mwh),
    FIELD(gate_designed_capacity_mwh),
    FIELD(gate_remaining_mah),
    FIELD(gate_charge_state),
    FIELD(gate_power_state),
    FIELD(gate_nominal_pack_voltage_mv),
    FIELD(poll_attempted),
    FIELD(poll_decoded),
    FIELD(poll_unreadable),
    FIELD(poll_width_refused),
    FIELD(poll_required_missing),
    FIELD(poll_count),
    FIELD(publish_count),
    FIELD(battery_tag),
    FIELD(last_result_code),
    FIELD(consecutive_failures),
    FIELD(link_open_count),
    FIELD(last_failed_key),
    FIELD(last_failed_key_firmware_size),
    FIELD(last_failed_key_expected_size),
    FIELD(reserved0),
    /* Version 2 appends from here.  A field inserted ABOVE this line rather
     * than below it would relabel every value after it in a record an older
     * driver already wrote, which is the whole reason the list is checked. */
    FIELD(last_poll_start_time),
    FIELD(last_poll_complete_time),
    FIELD(last_good_poll_time),
    FIELD(last_notify_time),
    FIELD(last_power_state_change_time),
    FIELD(last_query_status_time),
    FIELD(last_query_tag_time),
    FIELD(driver_version),
    FIELD(last_notify_status),
    FIELD(notify_count),
    FIELD(notify_skipped_count),
    FIELD(query_status_count),
    FIELD(query_tag_count),
    FIELD(set_status_notify_count),
    FIELD(disable_status_notify_count),
    FIELD(missed_pass_count),
    FIELD(stale_refusal_count),
    FIELD(previous_power_state),
    FIELD(notify_power_state),
    FIELD(notify_low_capacity_mwh),
    FIELD(notify_high_capacity_mwh),
    FIELD(stale_limit_ms),
    FIELD(reserved1),
};

/* The version 1 record every already-deployed build wrote.  A decoder has to
 * keep reading these, so the prefix must not move. */
#define APPLE_SMC_BATTERY_TELEMETRY_V1_SIZE 160u

static void test_no_implicit_padding(void)
{
    size_t expected = 0;
    size_t index;

    for (index = 0; index < sizeof(fields) / sizeof(fields[0]); index++) {
        if (fields[index].offset != expected) {
            fprintf(stderr,
                    "field %s is at %zu, expected %zu: implicit padding a "
                    "decoder would have to guess at\n",
                    fields[index].name, fields[index].offset, expected);
            assert(fields[index].offset == expected);
        }
        expected += fields[index].size;
    }
    /* No IMPLICIT tail padding either: reserved1 exists precisely so the
     * 8-byte alignment is satisfied by a named field. */
    assert(expected == sizeof(record_t));
    assert(sizeof(record_t) == 280u);
    assert(sizeof(record_t) % 8u == 0u);
}

/*
 * Append-only, checked rather than promised.
 *
 * The registry value name is unchanged across versions on purpose, so a
 * version 1 record written by an already-deployed build is what a version 2
 * decoder will actually be handed.  That only works if every version 1 field
 * is still at its version 1 offset and the version 2 tail starts exactly where
 * version 1 ended.
 */
static void test_version_two_only_appended(void)
{
    assert(offsetof(record_t, reserved0) + sizeof(uint32_t) ==
           APPLE_SMC_BATTERY_TELEMETRY_V1_SIZE);
    assert(offsetof(record_t, last_poll_start_time) ==
           APPLE_SMC_BATTERY_TELEMETRY_V1_SIZE);
    assert(sizeof(record_t) > APPLE_SMC_BATTERY_TELEMETRY_V1_SIZE);
    assert(APPLE_SMC_BATTERY_TELEMETRY_VERSION == 2u);

    /* The version cursor a decoder actually uses is `size`, not the value
     * name -- which is why the value name still says V1. */
    assert(wcscmp(APPLE_SMC_BATTERY_TELEMETRY_VALUE,
                  L"AppleSmcBatteryStartTelemetryV1") == 0);

    /* DriverVer 0.5.2.0, packed. Version 1 records carry no such field, so a
     * zero here (or an absent one) means "older than 0.4.0.0". */
    assert(APPLE_SMC_BATTERY_TELEMETRY_DRIVER_VERSION == 0x00050200u);
    assert(((APPLE_SMC_BATTERY_TELEMETRY_DRIVER_VERSION >> 24) & 0xFFu) == 0u);
    assert(((APPLE_SMC_BATTERY_TELEMETRY_DRIVER_VERSION >> 16) & 0xFFu) == 5u);
    assert(((APPLE_SMC_BATTERY_TELEMETRY_DRIVER_VERSION >> 8) & 0xFFu) == 2u);

    /* 0.5.0.0 added only a flag BIT, which is why the record version stays 2:
     * no field moved, nothing was appended.  The bit itself is part of the
     * decoder ABI, so its value is pinned like an offset. */
    assert(APPLE_SMC_BATTERY_TELEMETRY_FLAG_TRANSPORT_UNROUTABLE == 0x2000u);
    assert((APPLE_SMC_BATTERY_TELEMETRY_FLAG_TRANSPORT_UNROUTABLE &
            (APPLE_SMC_BATTERY_TELEMETRY_FLAG_STALE |
             APPLE_SMC_BATTERY_TELEMETRY_FLAG_UNEXPECTED_CRS)) == 0u);
}

/* Read `size` little-endian bytes out of the raw record image. */
static uint64_t read_le(const unsigned char *bytes, size_t offset, size_t size)
{
    uint64_t value = 0;
    size_t index;

    for (index = 0; index < size; index++)
        value |= (uint64_t)bytes[offset + index] << (8u * index);
    return value;
}

static void test_byte_level_round_trip(void)
{
    record_t record;
    unsigned char image[sizeof(record_t)];

    memset(&record, 0, sizeof(record));
    record.shmem_address = UINT64_C(0x00000002A3E01000);
    record.signature = APPLE_SMC_BATTERY_TELEMETRY_SIGNATURE;
    record.version = APPLE_SMC_BATTERY_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.stage = (uint32_t)APPLE_SMC_BATTERY_STAGE_SESSION_UP;
    record.flags = APPLE_SMC_BATTERY_TELEMETRY_FLAG_LINK_OPEN |
                   APPLE_SMC_BATTERY_TELEMETRY_FLAG_SESSION_UP;
    record.success_marker = 0; /* not publishable */
    /* STATUS_DEVICE_DOES_NOT_EXIST, the interesting one. */
    record.link_open_status = (int32_t)0xC00000C0;
    record.gate_warnings = 0x0013u;
    record.gate_fatal_warnings = 0x0013u;
    record.gate_capacity_mwh = 0xFFFFFFFFu;
    record.gate_full_charged_capacity_mwh = 0xFFFFFFFFu;
    record.poll_required_missing = 3u;
    memcpy(record.last_failed_key, "B0RM", 4);
    record.last_failed_key_expected_size = 2u;

    memcpy(image, &record, sizeof(image));

    assert(read_le(image, offsetof(record_t, shmem_address), 8) ==
           UINT64_C(0x00000002A3E01000));
    assert(read_le(image, offsetof(record_t, signature), 4) ==
           APPLE_SMC_BATTERY_TELEMETRY_SIGNATURE);
    assert(read_le(image, offsetof(record_t, size), 4) == sizeof(record_t));
    assert(read_le(image, offsetof(record_t, stage), 4) ==
           (uint64_t)APPLE_SMC_BATTERY_STAGE_SESSION_UP);
    assert(read_le(image, offsetof(record_t, link_open_status), 4) ==
           UINT64_C(0xC00000C0));
    assert(read_le(image, offsetof(record_t, gate_capacity_mwh), 4) ==
           UINT64_C(0xFFFFFFFF));
    assert(read_le(image, offsetof(record_t, poll_required_missing), 4) == 3u);
    assert(memcmp(image + offsetof(record_t, last_failed_key), "B0RM", 4) == 0);

    /* The absence of the success marker is the evidence, so it must be
     * readable as a plain zero and not as "field missing". */
    assert(read_le(image, offsetof(record_t, success_marker), 4) == 0u);
}

/*
 * The version 2 tail, byte for byte.
 *
 * The record's whole reason for existing in version 2 is that a poll loop
 * which stopped looks, in every version 1 field, exactly like one that is
 * running.  A 64-bit timestamp read at the wrong offset or in the wrong byte
 * order would produce a confident, wrong answer to precisely that question.
 */
static void test_freshness_fields_round_trip(void)
{
    record_t record;
    unsigned char image[sizeof(record_t)];
    /* 2026-08-01T00:00:00Z as a FILETIME, i.e. what KeQuerySystemTime gives
     * and what [DateTime]::UtcNow.ToFileTimeUtc() returns. */
    const uint64_t stamp = UINT64_C(134300160000000000);

    memset(&record, 0, sizeof(record));
    record.last_poll_start_time = stamp;
    record.last_poll_complete_time = stamp + 20000000u; /* 2 s later */
    record.last_good_poll_time = stamp;
    record.last_notify_time = stamp - 300000000u;       /* 30 s earlier */
    record.last_power_state_change_time = stamp;
    record.driver_version = APPLE_SMC_BATTERY_TELEMETRY_DRIVER_VERSION;
    record.notify_count = 7u;
    record.stale_refusal_count = 2u;
    record.stale_limit_ms = 90000u;
    record.previous_power_state = 0x5u; /* ON_LINE | CHARGING */

    memcpy(image, &record, sizeof(image));

    assert(read_le(image, offsetof(record_t, last_poll_start_time), 8) ==
           stamp);
    assert(read_le(image, offsetof(record_t, last_poll_complete_time), 8) ==
           stamp + 20000000u);
    assert(read_le(image, offsetof(record_t, last_notify_time), 8) ==
           stamp - 300000000u);
    assert(read_le(image, offsetof(record_t, driver_version), 4) ==
           APPLE_SMC_BATTERY_TELEMETRY_DRIVER_VERSION);
    assert(read_le(image, offsetof(record_t, notify_count), 4) == 7u);
    assert(read_le(image, offsetof(record_t, stale_refusal_count), 4) == 2u);
    assert(read_le(image, offsetof(record_t, stale_limit_ms), 4) == 90000u);
    assert(read_le(image, offsetof(record_t, previous_power_state), 4) == 5u);

    /* The comparison the record exists to make: a PowerState transition later
     * than the last notification is a transition nobody was told about. */
    assert(record.last_power_state_change_time > record.last_notify_time);
}

static void test_constants_decode_to_their_documented_ascii(void)
{
    uint32_t signature = APPLE_SMC_BATTERY_TELEMETRY_SIGNATURE;
    uint32_t marker = APPLE_SMC_BATTERY_TELEMETRY_SUCCESS_MARKER;
    char text[5];

    text[0] = (char)(signature & 0xFFu);
    text[1] = (char)((signature >> 8) & 0xFFu);
    text[2] = (char)((signature >> 16) & 0xFFu);
    text[3] = (char)((signature >> 24) & 0xFFu);
    text[4] = '\0';
    assert(strcmp(text, "ASBT") == 0);

    text[0] = (char)(marker & 0xFFu);
    text[1] = (char)((marker >> 8) & 0xFFu);
    text[2] = (char)((marker >> 16) & 0xFFu);
    text[3] = (char)((marker >> 24) & 0xFFu);
    assert(strcmp(text, "PUBL") == 0);
}

static void test_stage_enum_is_monotonic_and_complete(void)
{
    /* The driver only ever raises the stage, so the enumerators must be
     * ordered by how far bring-up actually got.  A reordering here would make
     * a decoder report a later stage than was reached. */
    assert(APPLE_SMC_BATTERY_STAGE_NONE < APPLE_SMC_BATTERY_STAGE_DEVICE_ADD);
    assert(APPLE_SMC_BATTERY_STAGE_DEVICE_ADD <
           APPLE_SMC_BATTERY_STAGE_PREPARE_HARDWARE);
    assert(APPLE_SMC_BATTERY_STAGE_PREPARE_HARDWARE <
           APPLE_SMC_BATTERY_STAGE_CLASS_REGISTERED);
    assert(APPLE_SMC_BATTERY_STAGE_CLASS_REGISTERED <
           APPLE_SMC_BATTERY_STAGE_POLL_RUNNING);
    assert(APPLE_SMC_BATTERY_STAGE_POLL_RUNNING <
           APPLE_SMC_BATTERY_STAGE_LINK_OPEN);
    assert(APPLE_SMC_BATTERY_STAGE_LINK_OPEN <
           APPLE_SMC_BATTERY_STAGE_SESSION_UP);
    assert(APPLE_SMC_BATTERY_STAGE_SESSION_UP <
           APPLE_SMC_BATTERY_STAGE_KEY_DECODED);
    assert(APPLE_SMC_BATTERY_STAGE_KEY_DECODED <
           APPLE_SMC_BATTERY_STAGE_REPORT_DERIVED);
    assert(APPLE_SMC_BATTERY_STAGE_REPORT_DERIVED <
           APPLE_SMC_BATTERY_STAGE_PUBLISHABLE);
    assert(APPLE_SMC_BATTERY_STAGE_PUBLISHABLE <
           APPLE_SMC_BATTERY_STAGE_COMPLETE);
}

int main(void)
{
    test_no_implicit_padding();
    test_version_two_only_appended();
    test_byte_level_round_trip();
    test_freshness_fields_round_trip();
    test_constants_decode_to_their_documented_ascii();
    test_stage_enum_is_monotonic_and_complete();
    printf("AppleSmcBatteryTelemetryTests: PASS\n");
    return 0;
}
