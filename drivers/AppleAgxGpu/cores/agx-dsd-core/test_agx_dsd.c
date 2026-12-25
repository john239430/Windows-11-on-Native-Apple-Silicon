/* SPDX-License-Identifier: MIT */
#include "agx_dsd.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct builder {
    uint8_t bytes[1024];
    size_t length;
};

static void
put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void
put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static size_t
append_arg(struct builder *b, uint16_t type, const void *data, uint16_t length)
{
    size_t start = b->length;
    size_t payload = length < 4u ? 4u : length;

    assert(start + 4u + payload <= sizeof(b->bytes));
    put_le16(b->bytes + start, type);
    put_le16(b->bytes + start + 2u, length);
    memset(b->bytes + start + 4u, 0, payload);
    if (length != 0u)
        memcpy(b->bytes + start + 4u, data, length);
    b->length += 4u + payload;
    return start;
}

static void
append_property(struct builder *properties, const char *name,
                uint16_t value_type, uint32_t value)
{
    struct builder pair = {0};
    uint8_t encoded[4];

    append_arg(&pair, NTASI_ACPI_ARGUMENT_STRING,
               name, (uint16_t)(strlen(name) + 1u));
    put_le32(encoded, value);
    append_arg(&pair, value_type, encoded, sizeof(encoded));
    append_arg(properties, NTASI_ACPI_ARGUMENT_PACKAGE,
               pair.bytes, (uint16_t)pair.length);
}

/* A property whose value is `length` raw bytes of `value_type`. */
static void
append_raw_property(struct builder *properties, const char *name,
                    uint16_t value_type, const void *value, uint16_t length)
{
    struct builder pair = {0};

    append_arg(&pair, NTASI_ACPI_ARGUMENT_STRING,
               name, (uint16_t)(strlen(name) + 1u));
    append_arg(&pair, value_type, value, length);
    append_arg(properties, NTASI_ACPI_ARGUMENT_PACKAGE,
               pair.bytes, (uint16_t)pair.length);
}

static void
append_string_property(struct builder *properties, const char *name,
                       const char *value)
{
    append_raw_property(properties, name, NTASI_ACPI_ARGUMENT_STRING, value,
                        (uint16_t)(strlen(value) + 1u));
}

static struct builder
wrap_properties(const struct builder *properties)
{
    static const uint8_t uuid[16] = {
        0x14, 0xd8, 0xff, 0xda, 0xba, 0x6e, 0x8c, 0x4d,
        0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01,
    };
    struct builder result = {0};

    append_arg(&result, NTASI_ACPI_ARGUMENT_BUFFER, uuid, sizeof(uuid));
    append_arg(&result, NTASI_ACPI_ARGUMENT_PACKAGE,
               properties->bytes, (uint16_t)properties->length);
    return result;
}

static void
test_named_string(void)
{
    static const char key[] = "ntasp,smc-gpio-key-format";
    struct builder properties = {0};
    struct builder dsd;
    struct builder wrapped = {0};
    char text[16];
    uint32_t pin = 0;

    /* The J514s SMCG shape: integers and strings side by side. */
    append_property(&properties, "ntasp,smc-rtkit-endpoint",
                    NTASI_ACPI_ARGUMENT_INTEGER, 0x20u);
    append_string_property(&properties, key, "gp%02x");
    append_property(&properties, "ntasp,smc-gpio-pin-afe-reset",
                    NTASI_ACPI_ARGUMENT_INTEGER, 25u);
    append_string_property(&properties, "ntasp,preboot-owner", "iBoot");
    dsd = wrap_properties(&properties);
    assert(ntasi_agx_dsd_parse_named_string(dsd.bytes, dsd.length, 2u, key,
                                            text, sizeof(text)) ==
           NTASI_AGX_DSD_OK);
    assert(strcmp(text, "gp%02x") == 0);
    /* String neighbours do not disturb the integer reader. */
    assert(ntasi_agx_dsd_parse_named_u32(dsd.bytes, dsd.length, 2u,
                                         "ntasp,smc-gpio-pin-afe-reset",
                                         &pin) == NTASI_AGX_DSD_OK);
    assert(pin == 25u);
    /* An integer reader on a string property, and the reverse, fail. */
    assert(ntasi_agx_dsd_parse_named_u32(dsd.bytes, dsd.length, 2u, key,
                                         &pin) == NTASI_AGX_DSD_INVALID);
    assert(ntasi_agx_dsd_parse_named_string(
               dsd.bytes, dsd.length, 2u, "ntasp,smc-rtkit-endpoint", text,
               sizeof(text)) == NTASI_AGX_DSD_INVALID);
    assert(text[0] == '\0');

    /* The single outer-package shape. */
    append_arg(&wrapped, NTASI_ACPI_ARGUMENT_PACKAGE,
               dsd.bytes, (uint16_t)dsd.length);
    assert(ntasi_agx_dsd_parse_named_string(wrapped.bytes, wrapped.length,
                                            1u, key, text, sizeof(text)) ==
           NTASI_AGX_DSD_OK);
    assert(strcmp(text, "gp%02x") == 0);

    /* Absent, and a buffer one byte too small (the terminator counts). */
    assert(ntasi_agx_dsd_parse_named_string(dsd.bytes, dsd.length, 2u,
                                            "ntasp,absent", text,
                                            sizeof(text)) ==
           NTASI_AGX_DSD_MISSING);
    assert(ntasi_agx_dsd_parse_named_string(dsd.bytes, dsd.length, 2u, key,
                                            text, 6u) == NTASI_AGX_DSD_RANGE);
    assert(text[0] == '\0');
    assert(ntasi_agx_dsd_parse_named_string(dsd.bytes, dsd.length, 2u, key,
                                            text, 7u) == NTASI_AGX_DSD_OK);

    /* Malformed strings: empty data, embedded NUL, no terminator. */
    properties = (struct builder){0};
    append_raw_property(&properties, key, NTASI_ACPI_ARGUMENT_STRING, "", 0u);
    dsd = wrap_properties(&properties);
    assert(ntasi_agx_dsd_parse_named_string(dsd.bytes, dsd.length, 2u, key,
                                            text, sizeof(text)) ==
           NTASI_AGX_DSD_INVALID);
    properties = (struct builder){0};
    append_raw_property(&properties, key, NTASI_ACPI_ARGUMENT_STRING,
                        "gp\0%02x", 8u);
    dsd = wrap_properties(&properties);
    assert(ntasi_agx_dsd_parse_named_string(dsd.bytes, dsd.length, 2u, key,
                                            text, sizeof(text)) ==
           NTASI_AGX_DSD_INVALID);
    properties = (struct builder){0};
    append_raw_property(&properties, key, NTASI_ACPI_ARGUMENT_STRING,
                        "gp%02x", 6u);
    dsd = wrap_properties(&properties);
    assert(ntasi_agx_dsd_parse_named_string(dsd.bytes, dsd.length, 2u, key,
                                            text, sizeof(text)) ==
           NTASI_AGX_DSD_INVALID);

    /* A duplicate fails like every other reader's. */
    properties = (struct builder){0};
    append_string_property(&properties, key, "gp%02x");
    append_string_property(&properties, key, "gP%02x");
    dsd = wrap_properties(&properties);
    assert(ntasi_agx_dsd_parse_named_string(dsd.bytes, dsd.length, 2u, key,
                                            text, sizeof(text)) ==
           NTASI_AGX_DSD_DUPLICATE);
}

static struct builder
make_dsd(uint32_t frequency, uint16_t frequency_type, int duplicate,
         int wrong_uuid)
{
    static const uint8_t uuid[16] = {
        0x14, 0xd8, 0xff, 0xda, 0xba, 0x6e, 0x8c, 0x4d,
        0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01,
    };
    struct builder result = {0};
    struct builder properties = {0};
    uint8_t actual_uuid[16];

    memcpy(actual_uuid, uuid, sizeof(actual_uuid));
    if (wrong_uuid)
        actual_uuid[0] ^= 1u;
    append_property(&properties, "ntasp,gpu-chip-id",
                    NTASI_ACPI_ARGUMENT_INTEGER, 0x6020u);
    append_property(&properties, "ntasp,gpu-max-frequency-khz",
                    frequency_type, frequency);
    if (duplicate)
        append_property(&properties, "ntasp,gpu-max-frequency-khz",
                        NTASI_ACPI_ARGUMENT_INTEGER, frequency);
    append_arg(&result, NTASI_ACPI_ARGUMENT_BUFFER,
               actual_uuid, sizeof(actual_uuid));
    append_arg(&result, NTASI_ACPI_ARGUMENT_PACKAGE,
               properties.bytes, (uint16_t)properties.length);
    return result;
}

int
main(void)
{
    struct builder dsd;
    struct builder wrapped = {0};
    uint32_t frequency = 0;

    dsd = make_dsd(1398000u, NTASI_ACPI_ARGUMENT_INTEGER, 0, 0);
    assert(ntasi_agx_dsd_parse_max_frequency(dsd.bytes, dsd.length, 2u,
                                             &frequency) == NTASI_AGX_DSD_OK);
    assert(frequency == 1398000u);

    append_arg(&wrapped, NTASI_ACPI_ARGUMENT_PACKAGE,
               dsd.bytes, (uint16_t)dsd.length);
    frequency = 0;
    assert(ntasi_agx_dsd_parse_max_frequency(wrapped.bytes, wrapped.length,
                                             1u, &frequency) ==
           NTASI_AGX_DSD_OK);
    assert(frequency == 1398000u);

    dsd = make_dsd(0u, NTASI_ACPI_ARGUMENT_INTEGER, 0, 0);
    assert(ntasi_agx_dsd_parse_max_frequency(dsd.bytes, dsd.length, 2u,
                                             &frequency) ==
           NTASI_AGX_DSD_RANGE);
    dsd = make_dsd(NTASI_AGX_DSD_MAX_FREQUENCY_KHZ + 1u,
                   NTASI_ACPI_ARGUMENT_INTEGER, 0, 0);
    assert(ntasi_agx_dsd_parse_max_frequency(dsd.bytes, dsd.length, 2u,
                                             &frequency) ==
           NTASI_AGX_DSD_RANGE);
    dsd = make_dsd(1398000u, NTASI_ACPI_ARGUMENT_BUFFER, 0, 0);
    assert(ntasi_agx_dsd_parse_max_frequency(dsd.bytes, dsd.length, 2u,
                                             &frequency) ==
           NTASI_AGX_DSD_INVALID);
    dsd = make_dsd(1398000u, NTASI_ACPI_ARGUMENT_INTEGER, 1, 0);
    assert(ntasi_agx_dsd_parse_max_frequency(dsd.bytes, dsd.length, 2u,
                                             &frequency) ==
           NTASI_AGX_DSD_DUPLICATE);
    dsd = make_dsd(1398000u, NTASI_ACPI_ARGUMENT_INTEGER, 0, 1);
    assert(ntasi_agx_dsd_parse_max_frequency(dsd.bytes, dsd.length, 2u,
                                             &frequency) ==
           NTASI_AGX_DSD_INVALID);
    dsd = make_dsd(1398000u, NTASI_ACPI_ARGUMENT_INTEGER, 0, 0);
    assert(ntasi_agx_dsd_parse_max_frequency(dsd.bytes, dsd.length - 1u, 2u,
                                             &frequency) ==
           NTASI_AGX_DSD_INVALID);
    assert(ntasi_agx_dsd_parse_max_frequency(dsd.bytes, dsd.length, 3u,
                                             &frequency) ==
           NTASI_AGX_DSD_INVALID);

    /*
     * ntasp,preboot-handoff-present. Mu publishes it as an integer alongside
     * the frequency; a firmware that omits it must read as MISSING (unknown)
     * rather than as 0 (placeholders), because those mean opposite things.
     */
    {
        static const uint8_t uuid[16] = {
            0x14, 0xd8, 0xff, 0xda, 0xba, 0x6e, 0x8c, 0x4d,
            0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01,
        };
        struct builder handoff;
        struct builder properties;
        uint32_t present = 0xffffffffu;

        properties = (struct builder){0};
        append_property(&properties, "ntasp,gpu-max-frequency-khz",
                        NTASI_ACPI_ARGUMENT_INTEGER, 1398000u);
        append_property(&properties, "ntasp,preboot-handoff-present",
                        NTASI_ACPI_ARGUMENT_INTEGER, 0u);
        append_property(&properties, "ntasp,preboot-handoff-required",
                        NTASI_ACPI_ARGUMENT_INTEGER, 1u);
        handoff = (struct builder){0};
        append_arg(&handoff, NTASI_ACPI_ARGUMENT_BUFFER, uuid, sizeof(uuid));
        append_arg(&handoff, NTASI_ACPI_ARGUMENT_PACKAGE,
                   properties.bytes, (uint16_t)properties.length);
        assert(ntasi_agx_dsd_parse_preboot_handoff_present(
                   handoff.bytes, handoff.length, 2u, &present) ==
               NTASI_AGX_DSD_OK);
        assert(present == 0u);
        /* The same buffer must still yield the frequency: adding a reader
         * may not change the existing one's verdict. */
        frequency = 0;
        assert(ntasi_agx_dsd_parse_max_frequency(
                   handoff.bytes, handoff.length, 2u, &frequency) ==
               NTASI_AGX_DSD_OK);
        assert(frequency == 1398000u);

        properties = (struct builder){0};
        append_property(&properties, "ntasp,preboot-handoff-present",
                        NTASI_ACPI_ARGUMENT_INTEGER, 1u);
        handoff = (struct builder){0};
        append_arg(&handoff, NTASI_ACPI_ARGUMENT_BUFFER, uuid, sizeof(uuid));
        append_arg(&handoff, NTASI_ACPI_ARGUMENT_PACKAGE,
                   properties.bytes, (uint16_t)properties.length);
        present = 0xffffffffu;
        assert(ntasi_agx_dsd_parse_preboot_handoff_present(
                   handoff.bytes, handoff.length, 2u, &present) ==
               NTASI_AGX_DSD_OK);
        assert(present == 1u);

        /* Out of range. */
        properties = (struct builder){0};
        append_property(&properties, "ntasp,preboot-handoff-present",
                        NTASI_ACPI_ARGUMENT_INTEGER, 2u);
        handoff = (struct builder){0};
        append_arg(&handoff, NTASI_ACPI_ARGUMENT_BUFFER, uuid, sizeof(uuid));
        append_arg(&handoff, NTASI_ACPI_ARGUMENT_PACKAGE,
                   properties.bytes, (uint16_t)properties.length);
        assert(ntasi_agx_dsd_parse_preboot_handoff_present(
                   handoff.bytes, handoff.length, 2u, &present) ==
               NTASI_AGX_DSD_RANGE);

        /* Absent => MISSING, never a silent zero. */
        dsd = make_dsd(1398000u, NTASI_ACPI_ARGUMENT_INTEGER, 0, 0);
        present = 0xffffffffu;
        assert(ntasi_agx_dsd_parse_preboot_handoff_present(
                   dsd.bytes, dsd.length, 2u, &present) ==
               NTASI_AGX_DSD_MISSING);

        /* Duplicate and bad-UUID fail exactly like the frequency reader. */
        properties = (struct builder){0};
        append_property(&properties, "ntasp,preboot-handoff-present",
                        NTASI_ACPI_ARGUMENT_INTEGER, 1u);
        append_property(&properties, "ntasp,preboot-handoff-present",
                        NTASI_ACPI_ARGUMENT_INTEGER, 1u);
        handoff = (struct builder){0};
        append_arg(&handoff, NTASI_ACPI_ARGUMENT_BUFFER, uuid, sizeof(uuid));
        append_arg(&handoff, NTASI_ACPI_ARGUMENT_PACKAGE,
                   properties.bytes, (uint16_t)properties.length);
        assert(ntasi_agx_dsd_parse_preboot_handoff_present(
                   handoff.bytes, handoff.length, 2u, &present) ==
               NTASI_AGX_DSD_DUPLICATE);
    }

    test_named_string();

    puts("agx-dsd-core tests passed");
    return 0;
}
