/* SPDX-License-Identifier: MIT */
#include "agx_dsd.h"

#include <stdbool.h>
#include <string.h>

struct argument_view {
    uint16_t type;
    const uint8_t *data;
    size_t data_length;
    size_t total_length;
};

static uint16_t
load_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t
load_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool
next_argument(const uint8_t *bytes, size_t size, struct argument_view *out)
{
    size_t payload;
    size_t total;

    if (bytes == NULL || out == NULL || size < 8u)
        return false;
    out->type = load_le16(bytes);
    out->data_length = load_le16(bytes + 2u);
    payload = out->data_length < 4u ? 4u : out->data_length;
    if (payload > SIZE_MAX - 4u)
        return false;
    total = 4u + payload;
    if (total > size)
        return false;
    out->data = bytes + 4u;
    out->total_length = total;
    return true;
}

static bool
exact_argument_vector(const uint8_t *bytes, size_t size, uint32_t count,
                      struct argument_view *first,
                      struct argument_view *second)
{
    struct argument_view current;
    uint32_t i;
    size_t offset = 0;

    if (count == 0u)
        return false;
    for (i = 0; i < count; i++) {
        if (!next_argument(bytes + offset, size - offset, &current))
            return false;
        if (i == 0u && first != NULL)
            *first = current;
        if (i == 1u && second != NULL)
            *second = current;
        offset += current.total_length;
    }
    return offset == size;
}

static bool
property_key_matches(const struct argument_view *key, const char *expected)
{
    size_t expected_length;

    if (key->type != NTASI_ACPI_ARGUMENT_STRING || key->data_length == 0u)
        return false;
    expected_length = strlen(expected) + 1u;
    return key->data_length == expected_length &&
           memcmp(key->data, expected, expected_length) == 0;
}

/*
 * Walk the standard device-properties package once and return the value of
 * exactly one named property, which must have `type` and, unless
 * `exact_length` is 0, that data length.
 *
 * The whole package is validated on every call even after the target is
 * found -- a malformed neighbour still fails the read closed, which is the
 * behaviour the max-frequency parser has always had and which callers rely
 * on to refuse a garbled _DSD outright.  A matching name with the wrong type
 * or length fails at once, as it always has for the integer readers.
 */
static int
find_property(const struct argument_view *properties, const char *target,
              uint16_t type, size_t exact_length, struct argument_view *out,
              bool *found)
{
    struct argument_view property;
    struct argument_view key;
    struct argument_view value;
    size_t offset = 0;

    *found = false;
    if (properties->type != NTASI_ACPI_ARGUMENT_PACKAGE ||
        properties->data_length == 0u)
        return NTASI_AGX_DSD_INVALID;

    while (offset < properties->data_length) {
        if (!next_argument(properties->data + offset,
                           properties->data_length - offset, &property) ||
            property.type != NTASI_ACPI_ARGUMENT_PACKAGE ||
            !exact_argument_vector(property.data, property.data_length, 2u,
                                   &key, &value))
            return NTASI_AGX_DSD_INVALID;
        offset += property.total_length;
        if (!property_key_matches(&key, target))
            continue;
        if (*found)
            return NTASI_AGX_DSD_DUPLICATE;
        if (value.type != type ||
            (exact_length != 0u && value.data_length != exact_length))
            return NTASI_AGX_DSD_INVALID;
        *out = value;
        *found = true;
    }
    if (offset != properties->data_length)
        return NTASI_AGX_DSD_INVALID;
    return NTASI_AGX_DSD_OK;
}

static int
find_property_u32(const struct argument_view *properties, const char *target,
                  uint32_t *out, bool *found)
{
    struct argument_view value;
    int rc;

    rc = find_property(properties, target, NTASI_ACPI_ARGUMENT_INTEGER,
                       sizeof(uint32_t), &value, found);
    if (rc == NTASI_AGX_DSD_OK && *found)
        *out = load_le32(value.data);
    return rc;
}

/* Unwrap _DSD's two accepted output shapes and verify the standard
 * device-properties UUID. */
static int
open_device_properties(const void *arguments, size_t arguments_size,
                       uint32_t argument_count,
                       struct argument_view *properties)
{
    static const uint8_t device_properties_uuid[16] = {
        0x14, 0xd8, 0xff, 0xda, 0xba, 0x6e, 0x8c, 0x4d,
        0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01,
    };
    struct argument_view outer;
    struct argument_view uuid;
    const uint8_t *bytes = arguments;

    if (arguments == NULL || arguments_size == 0u)
        return NTASI_AGX_DSD_INVALID;

    if (argument_count == 1u) {
        if (!exact_argument_vector(bytes, arguments_size, 1u, &outer, NULL) ||
            outer.type != NTASI_ACPI_ARGUMENT_PACKAGE ||
            !exact_argument_vector(outer.data, outer.data_length, 2u,
                                   &uuid, properties))
            return NTASI_AGX_DSD_INVALID;
    } else if (argument_count == 2u) {
        if (!exact_argument_vector(bytes, arguments_size, 2u,
                                   &uuid, properties))
            return NTASI_AGX_DSD_INVALID;
    } else {
        return NTASI_AGX_DSD_INVALID;
    }

    if (uuid.type != NTASI_ACPI_ARGUMENT_BUFFER ||
        uuid.data_length != sizeof(device_properties_uuid) ||
        memcmp(uuid.data, device_properties_uuid,
               sizeof(device_properties_uuid)) != 0)
        return NTASI_AGX_DSD_INVALID;
    return NTASI_AGX_DSD_OK;
}

int
ntasi_agx_dsd_parse_max_frequency(const void *arguments,
                                  size_t arguments_size,
                                  uint32_t argument_count,
                                  uint32_t *max_frequency_khz)
{
    struct argument_view properties;
    uint32_t frequency = 0u;
    bool found = false;
    int rc;

    if (max_frequency_khz == NULL)
        return NTASI_AGX_DSD_INVALID;
    *max_frequency_khz = 0u;

    rc = open_device_properties(arguments, arguments_size, argument_count,
                                &properties);
    if (rc != NTASI_AGX_DSD_OK)
        return rc;
    rc = find_property_u32(&properties, "ntasp,gpu-max-frequency-khz",
                           &frequency, &found);
    if (rc != NTASI_AGX_DSD_OK)
        return rc;
    if (!found)
        return NTASI_AGX_DSD_MISSING;
    if (frequency == 0u || frequency > NTASI_AGX_DSD_MAX_FREQUENCY_KHZ)
        return NTASI_AGX_DSD_RANGE;
    *max_frequency_khz = frequency;
    return NTASI_AGX_DSD_OK;
}

int
ntasi_agx_dsd_parse_preboot_handoff_present(const void *arguments,
                                            size_t arguments_size,
                                            uint32_t argument_count,
                                            uint32_t *present)
{
    struct argument_view properties;
    uint32_t value = 0u;
    bool found = false;
    int rc;

    if (present == NULL)
        return NTASI_AGX_DSD_INVALID;
    *present = 0u;

    rc = open_device_properties(arguments, arguments_size, argument_count,
                                &properties);
    if (rc != NTASI_AGX_DSD_OK)
        return rc;
    rc = find_property_u32(&properties, "ntasp,preboot-handoff-present",
                           &value, &found);
    if (rc != NTASI_AGX_DSD_OK)
        return rc;
    if (!found)
        return NTASI_AGX_DSD_MISSING;
    if (value > 1u)
        return NTASI_AGX_DSD_RANGE;
    *present = value;
    return NTASI_AGX_DSD_OK;
}

int
ntasi_agx_dsd_parse_named_u32(const void *arguments, size_t arguments_size,
                              uint32_t argument_count, const char *name,
                              uint32_t *value)
{
    struct argument_view properties;
    uint32_t found_value = 0u;
    bool found = false;
    int rc;

    if (name == NULL || value == NULL)
        return NTASI_AGX_DSD_INVALID;
    *value = 0u;

    rc = open_device_properties(arguments, arguments_size, argument_count,
                                &properties);
    if (rc != NTASI_AGX_DSD_OK)
        return rc;
    rc = find_property_u32(&properties, name, &found_value, &found);
    if (rc != NTASI_AGX_DSD_OK)
        return rc;
    if (!found)
        return NTASI_AGX_DSD_MISSING;
    *value = found_value;
    return NTASI_AGX_DSD_OK;
}

int
ntasi_agx_dsd_parse_named_string(const void *arguments, size_t arguments_size,
                                 uint32_t argument_count, const char *name,
                                 char *buffer, size_t buffer_size)
{
    struct argument_view properties;
    struct argument_view value;
    bool found = false;
    int rc;

    if (name == NULL || buffer == NULL || buffer_size == 0u)
        return NTASI_AGX_DSD_INVALID;
    buffer[0] = '\0';
    rc = open_device_properties(arguments, arguments_size, argument_count,
                                &properties);
    if (rc != NTASI_AGX_DSD_OK)
        return rc;
    rc = find_property(&properties, name, NTASI_ACPI_ARGUMENT_STRING, 0u,
                       &value, &found);
    if (rc != NTASI_AGX_DSD_OK)
        return rc;
    if (!found)
        return NTASI_AGX_DSD_MISSING;
    /* An ACPI string's data is its bytes and one terminating NUL, and
     * nothing after it: no empty data, no embedded NUL, no missing one. */
    if (value.data_length == 0u ||
        value.data[value.data_length - 1u] != 0u ||
        memchr(value.data, 0, value.data_length - 1u) != NULL)
        return NTASI_AGX_DSD_INVALID;
    if (value.data_length > buffer_size)
        return NTASI_AGX_DSD_RANGE;
    memcpy(buffer, value.data, value.data_length);
    return NTASI_AGX_DSD_OK;
}
