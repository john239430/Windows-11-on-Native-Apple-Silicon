/* SPDX-License-Identifier: MIT */
#include "aic3_csrt_table.h"

#include <string.h>

enum {
    ACPI_LENGTH_OFFSET = 4,
    ACPI_REVISION_OFFSET = 8,
    ACPI_CHECKSUM_OFFSET = 9,
    ACPI_OEM_ID_OFFSET = 10,
    ACPI_OEM_TABLE_ID_OFFSET = 16,
    ACPI_OEM_REVISION_OFFSET = 24,
    ACPI_CREATOR_ID_OFFSET = 28,
    ACPI_CREATOR_REVISION_OFFSET = 32,
};

static void put_u16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put_u32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put_u64(uint8_t *p, uint64_t value)
{
    put_u32(p, (uint32_t)value);
    put_u32(p + 4, (uint32_t)(value >> 32));
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8);
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t get_u64(const uint8_t *p)
{
    return (uint64_t)get_u32(p) | (uint64_t)get_u32(p + 4) << 32;
}

static void encode_payload(uint8_t *p,
                           const struct ntasi_aic3_csrt_v1 *v)
{
    size_t i;

    put_u32(p + 0, v->signature);
    put_u32(p + 4, v->length);
    put_u16(p + 8, v->abi_major);
    put_u16(p + 10, v->abi_minor);
    put_u32(p + 12, v->aic_version);
    put_u32(p + 16, v->flags);
    put_u32(p + 20, v->chip_id);
    put_u32(p + 24, v->board_id);
    put_u32(p + 28, v->reserved0);
    put_u64(p + 32, v->controller_base);
    put_u64(p + 40, v->controller_size);
    put_u64(p + 48, v->event_base);
    put_u64(p + 56, v->event_size);
    put_u32(p + 64, v->event_offset);
    put_u32(p + 68, v->cap0_offset);
    put_u32(p + 72, v->maxnumirq_offset);
    put_u32(p + 76, v->config_offset);
    put_u32(p + 80, v->nr_irq);
    put_u32(p + 84, v->max_irq);
    put_u32(p + 88, v->nr_die);
    put_u32(p + 92, v->max_die);
    put_u32(p + 96, v->extintrcfg_stride);
    put_u32(p + 100, v->intmaskset_stride);
    put_u32(p + 104, v->intmaskclear_stride);
    put_u32(p + 108, v->hwstate_stride);
    put_u64(p + 112, v->aic_die_offset_stride);
    put_u64(p + 120, v->aic_soc_offset_stride);
    for (i = 0; i < 4; ++i)
        put_u32(p + 128 + i * 4, v->reserved[i]);
}

static void decode_payload(const uint8_t *p,
                           struct ntasi_aic3_csrt_v1 *v)
{
    size_t i;

    *v = (struct ntasi_aic3_csrt_v1){0};
    v->signature = get_u32(p + 0);
    v->length = get_u32(p + 4);
    v->abi_major = get_u16(p + 8);
    v->abi_minor = get_u16(p + 10);
    v->aic_version = get_u32(p + 12);
    v->flags = get_u32(p + 16);
    v->chip_id = get_u32(p + 20);
    v->board_id = get_u32(p + 24);
    v->reserved0 = get_u32(p + 28);
    v->controller_base = get_u64(p + 32);
    v->controller_size = get_u64(p + 40);
    v->event_base = get_u64(p + 48);
    v->event_size = get_u64(p + 56);
    v->event_offset = get_u32(p + 64);
    v->cap0_offset = get_u32(p + 68);
    v->maxnumirq_offset = get_u32(p + 72);
    v->config_offset = get_u32(p + 76);
    v->nr_irq = get_u32(p + 80);
    v->max_irq = get_u32(p + 84);
    v->nr_die = get_u32(p + 88);
    v->max_die = get_u32(p + 92);
    v->extintrcfg_stride = get_u32(p + 96);
    v->intmaskset_stride = get_u32(p + 100);
    v->intmaskclear_stride = get_u32(p + 104);
    v->hwstate_stride = get_u32(p + 108);
    v->aic_die_offset_stride = get_u64(p + 112);
    v->aic_soc_offset_stride = get_u64(p + 120);
    for (i = 0; i < 4; ++i)
        v->reserved[i] = get_u32(p + 128 + i * 4);
}

/*
 * The OEM Table ID is eight bytes and identifies WHICH SoC's geometry the
 * table carries. It is not decorative: an AIC3 table is otherwise chip-neutral
 * on the wire, so this is the only field a human dumping the table can read to
 * tell a T6050 description from a T8142 one. Getting it wrong would produce a
 * table that boots the wrong machine's register map.
 */
static void put_oem_table_id(uint8_t *table, uint32_t chip_id)
{
    const char *id;

    switch (chip_id) {
    case UINT32_C(0x6030):
    case UINT32_C(0x6031):
    case UINT32_C(0x6034):
        id = "T603AIC3";
        break;
    case UINT32_C(0x8122):
        id = "T812AIC3";
        break;
    case UINT32_C(0x8142):
        id = "T814AIC3";
        break;
    case UINT32_C(0x8152):
        id = "T815AIC3";
        break;
    default:
        id = "T605AIC3";
        break;
    }
    memcpy(table + ACPI_OEM_TABLE_ID_OFFSET, id, 8);
}

int ntasi_aic3_csrt_build_with_aliases(
    uint8_t *table, size_t capacity, const struct ntasi_aic3_csrt_v1 *payload,
    const struct ntasi_csrt_alias_entry_v1 *aliases, size_t alias_count,
    size_t *table_length)
{
    uint8_t *group;
    uint8_t *descriptor;
    uint8_t *vendor_data;
    size_t tail_length;
    uint32_t descriptor_length;
    uint32_t group_length;
    uint32_t total_length;
    size_t i;

    if (table == NULL || payload == NULL || table_length == NULL)
        return NTASI_CSRT_ERR_ARGUMENT;
    if (alias_count > NTASI_CSRT_ALIAS_MAX_COUNT ||
        (alias_count > 0 && aliases == NULL))
        return NTASI_CSRT_ERR_ARGUMENT;
    tail_length = alias_count == 0
        ? (size_t)0
        : (size_t)NTASI_CSRT_ALIAS_HEADER_SIZE +
              alias_count * NTASI_CSRT_ALIAS_ENTRY_SIZE;
    descriptor_length = NTASI_CSRT_DESCRIPTOR_HEADER_SIZE +
                        (uint32_t)sizeof(*payload) + (uint32_t)tail_length;
    group_length = NTASI_CSRT_GROUP_HEADER_SIZE + descriptor_length;
    total_length = NTASI_CSRT_HEADER_SIZE + group_length;

    if (capacity < total_length)
        return NTASI_CSRT_ERR_SIZE;
    if (payload->signature != NTASI_AIC3_CSRT_SIGNATURE ||
        payload->length != sizeof(*payload) ||
        payload->abi_major != NTASI_AIC3_CSRT_ABI_MAJOR ||
        payload->aic_version != 3)
        return NTASI_CSRT_ERR_PAYLOAD;

    memset(table, 0, total_length);
    memcpy(table, "CSRT", 4);
    put_u32(table + ACPI_LENGTH_OFFSET, total_length);
    table[ACPI_REVISION_OFFSET] = 0;
    memcpy(table + ACPI_OEM_ID_OFFSET, "NTASI ", 6);
    put_oem_table_id(table, payload->chip_id);
    put_u32(table + ACPI_OEM_REVISION_OFFSET, 1);
    memcpy(table + ACPI_CREATOR_ID_OFFSET, "NTAS", 4);
    put_u32(table + ACPI_CREATOR_REVISION_OFFSET, 1);

    group = table + NTASI_CSRT_HEADER_SIZE;
    put_u32(group + 0, group_length);
    put_u32(group + 4, NTASI_CSRT_VENDOR_ID);
    put_u32(group + 8, NTASI_CSRT_SUBVENDOR_ID);
    put_u16(group + 12, NTASI_CSRT_DEVICE_ID);
    put_u16(group + 14, NTASI_CSRT_SUBDEVICE_ID);
    put_u16(group + 16, NTASI_CSRT_GROUP_REVISION);
    put_u16(group + 18, 0);
    put_u32(group + 20, 0);

    descriptor = group + NTASI_CSRT_GROUP_HEADER_SIZE;
    put_u32(descriptor + 0, descriptor_length);
    put_u16(descriptor + 4, NTASI_CSRT_RESOURCE_TYPE_INTERRUPT);
    put_u16(descriptor + 6, NTASI_CSRT_RESOURCE_SUBTYPE_CONTROLLER);
    put_u32(descriptor + 8, NTASI_CSRT_CONTROLLER_UID);
    vendor_data = descriptor + NTASI_CSRT_DESCRIPTOR_HEADER_SIZE;
    encode_payload(vendor_data, payload);

    if (alias_count > 0) {
        uint8_t *tail = vendor_data + sizeof(*payload);

        put_u32(tail + 0, NTASI_CSRT_ALIAS_SIGNATURE);
        put_u16(tail + 4, NTASI_CSRT_ALIAS_VERSION);
        put_u16(tail + 6, 0);
        put_u32(tail + 8, (uint32_t)alias_count);
        put_u32(tail + 12, 0);
        for (i = 0; i < alias_count; ++i) {
            uint8_t *entry = tail + NTASI_CSRT_ALIAS_HEADER_SIZE +
                             i * NTASI_CSRT_ALIAS_ENTRY_SIZE;

            put_u32(entry + 0, aliases[i].published_gsiv);
            put_u32(entry + 4, aliases[i].physical_irq);
        }
    }

    table[ACPI_CHECKSUM_OFFSET] =
        (uint8_t)(0u - ntasi_acpi_checksum(table, total_length));
    *table_length = total_length;
    return NTASI_CSRT_OK;
}

int ntasi_aic3_csrt_build(uint8_t *table, size_t capacity,
                          const struct ntasi_aic3_csrt_v1 *payload,
                          size_t *table_length)
{
    return ntasi_aic3_csrt_build_with_aliases(table, capacity, payload, NULL,
                                              0, table_length);
}

int ntasi_aic3_csrt_parse_with_aliases(
    const uint8_t *table, size_t table_length,
    struct ntasi_aic3_csrt_v1 *payload,
    struct ntasi_csrt_alias_entry_v1 *aliases, size_t max_aliases,
    size_t *alias_count)
{
    const uint8_t *group;
    const uint8_t *descriptor;
    const uint8_t *tail;
    uint32_t group_length;
    uint32_t descriptor_length;
    size_t tail_length;
    uint32_t count;
    size_t i;

    if (table == NULL || payload == NULL || alias_count == NULL)
        return NTASI_CSRT_ERR_ARGUMENT;
    *alias_count = 0;
    if (table_length < NTASI_AIC3_CSRT_TABLE_SIZE ||
        table_length > NTASI_AIC3_CSRT_TABLE_MAX_SIZE)
        return NTASI_CSRT_ERR_SIZE;
    if (memcmp(table, "CSRT", 4) != 0 ||
        get_u32(table + ACPI_LENGTH_OFFSET) != table_length ||
        table[ACPI_REVISION_OFFSET] != 0)
        return NTASI_CSRT_ERR_HEADER;
    if (ntasi_acpi_checksum(table, table_length) != 0)
        return NTASI_CSRT_ERR_CHECKSUM;

    group = table + NTASI_CSRT_HEADER_SIZE;
    group_length = (uint32_t)(table_length - NTASI_CSRT_HEADER_SIZE);
    if (get_u32(group + 0) != group_length ||
        get_u32(group + 4) != NTASI_CSRT_VENDOR_ID ||
        get_u32(group + 8) != NTASI_CSRT_SUBVENDOR_ID ||
        get_u16(group + 12) != NTASI_CSRT_DEVICE_ID ||
        get_u16(group + 14) != NTASI_CSRT_SUBDEVICE_ID ||
        get_u16(group + 16) != NTASI_CSRT_GROUP_REVISION ||
        get_u16(group + 18) != 0 || get_u32(group + 20) != 0)
        return NTASI_CSRT_ERR_ID;

    descriptor = group + NTASI_CSRT_GROUP_HEADER_SIZE;
    descriptor_length = group_length - NTASI_CSRT_GROUP_HEADER_SIZE;
    if (get_u32(descriptor + 0) != descriptor_length ||
        get_u16(descriptor + 4) != NTASI_CSRT_RESOURCE_TYPE_INTERRUPT ||
        get_u16(descriptor + 6) !=
            NTASI_CSRT_RESOURCE_SUBTYPE_CONTROLLER ||
        get_u32(descriptor + 8) != NTASI_CSRT_CONTROLLER_UID ||
        descriptor_length <
            NTASI_CSRT_DESCRIPTOR_HEADER_SIZE + sizeof(*payload))
        return NTASI_CSRT_ERR_DESCRIPTOR;

    decode_payload(descriptor + NTASI_CSRT_DESCRIPTOR_HEADER_SIZE, payload);
    if (payload->signature != NTASI_AIC3_CSRT_SIGNATURE ||
        payload->length != sizeof(*payload) ||
        payload->abi_major != NTASI_AIC3_CSRT_ABI_MAJOR ||
        payload->aic_version != 3)
        return NTASI_CSRT_ERR_PAYLOAD;

    tail_length = descriptor_length - NTASI_CSRT_DESCRIPTOR_HEADER_SIZE -
                  sizeof(*payload);
    if (tail_length == 0)
        return NTASI_CSRT_OK; /* no alias section: fully backward compatible */

    if (tail_length < NTASI_CSRT_ALIAS_HEADER_SIZE)
        return NTASI_CSRT_ERR_ALIAS;
    tail = descriptor + NTASI_CSRT_DESCRIPTOR_HEADER_SIZE + sizeof(*payload);
    if (get_u32(tail + 0) != NTASI_CSRT_ALIAS_SIGNATURE ||
        get_u16(tail + 4) != NTASI_CSRT_ALIAS_VERSION)
        return NTASI_CSRT_ERR_ALIAS;
    count = get_u32(tail + 8);
    if (count > NTASI_CSRT_ALIAS_MAX_COUNT ||
        tail_length != (size_t)NTASI_CSRT_ALIAS_HEADER_SIZE +
                           (size_t)count * NTASI_CSRT_ALIAS_ENTRY_SIZE)
        return NTASI_CSRT_ERR_ALIAS;
    if (count > max_aliases)
        return NTASI_CSRT_ERR_SIZE;
    for (i = 0; i < count; ++i) {
        const uint8_t *entry = tail + NTASI_CSRT_ALIAS_HEADER_SIZE +
                               i * NTASI_CSRT_ALIAS_ENTRY_SIZE;

        if (aliases != NULL) {
            aliases[i].published_gsiv = get_u32(entry + 0);
            aliases[i].physical_irq = get_u32(entry + 4);
        }
    }
    *alias_count = count;
    return NTASI_CSRT_OK;
}

int ntasi_aic3_csrt_parse(const uint8_t *table, size_t table_length,
                          struct ntasi_aic3_csrt_v1 *payload)
{
    size_t alias_count = 0;

    return ntasi_aic3_csrt_parse_with_aliases(table, table_length, payload,
                                              NULL, 0, &alias_count);
}
