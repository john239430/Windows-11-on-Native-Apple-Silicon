/* SPDX-License-Identifier: MIT */
#include "../aic3_csrt_table.h"
#include "../aic3_layout.h"
#include "../aic3_platform.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_t6050_round_trip(void)
{
    struct ntasi_aic3_csrt_v1 input = ntasi_aic3_t6050_fixture();
    struct ntasi_aic3_csrt_v1 output;
    struct ntasi_aic3_layout layout;
    uint8_t table[NTASI_AIC3_CSRT_TABLE_SIZE];
    size_t table_length = 0;

    assert(ntasi_aic3_csrt_build(table, sizeof(table), &input,
                                 &table_length) == NTASI_CSRT_OK);
    assert(table_length == sizeof(table));
    assert(table[8] == 0);
    assert(ntasi_acpi_checksum(table, table_length) == 0);
    assert(ntasi_aic3_csrt_parse(table, table_length, &output) ==
           NTASI_CSRT_OK);
    assert(memcmp(&input, &output, sizeof(input)) == 0);
    assert(ntasi_aic3_layout_from_csrt(&output, &layout) == NTASI_AIC3_OK);
    assert(layout.event_address == UINT64_C(0x280440000));
}

static void test_rejects_corruption(void)
{
    struct ntasi_aic3_csrt_v1 input = ntasi_aic3_t6050_fixture();
    struct ntasi_aic3_csrt_v1 output;
    uint8_t table[NTASI_AIC3_CSRT_TABLE_SIZE];
    size_t table_length;

    assert(ntasi_aic3_csrt_build(table, sizeof(table), &input,
                                 &table_length) == NTASI_CSRT_OK);
    table[100] ^= UINT8_C(0x80);
    assert(ntasi_aic3_csrt_parse(table, table_length, &output) ==
           NTASI_CSRT_ERR_CHECKSUM);

    assert(ntasi_aic3_csrt_build(table, sizeof(table), &input,
                                 &table_length) == NTASI_CSRT_OK);
    table[40] = 0;
    table[9] = 0;
    table[9] = (uint8_t)(0u - ntasi_acpi_checksum(table, table_length));
    assert(ntasi_acpi_checksum(table, table_length) == 0);
    assert(ntasi_aic3_csrt_parse(table, table_length, &output) ==
           NTASI_CSRT_ERR_ID);
}

static void test_t6050_j714s_aliased_round_trip(void)
{
    struct ntasi_aic3_csrt_v1 input = ntasi_aic3_t6050_j714s_fixture();
    struct ntasi_aic3_csrt_v1 output;
    size_t alias_count = 0;
    const struct ntasi_csrt_alias_entry_v1 *aliases =
        ntasi_aic3_t6050_aliases(&alias_count);
    uint8_t table[NTASI_AIC3_CSRT_TABLE_MAX_SIZE];
    size_t table_length = 0;

    assert(alias_count == 4u);
    assert(ntasi_aic3_csrt_build_with_aliases(table, sizeof(table), &input,
                                              aliases, alias_count,
                                              &table_length) == NTASI_CSRT_OK);
    assert(table_length == 264u);
    assert(table[9] == 0x0eu);
    assert(ntasi_acpi_checksum(table, table_length) == 0);
    struct ntasi_csrt_alias_entry_v1 parsed_aliases[4];
    size_t parsed_count = 0;

    assert(ntasi_aic3_csrt_parse_with_aliases(table, table_length, &output,
                                              parsed_aliases, 4u,
                                              &parsed_count) == NTASI_CSRT_OK);
    assert(parsed_count == 4u);
    assert(memcmp(aliases, parsed_aliases, sizeof(parsed_aliases)) == 0);
    assert(memcmp(&input, &output, sizeof(input)) == 0);
}

static void test_m4_family_aliased_round_trip(void)
{
    const struct {
        struct ntasi_aic3_csrt_v1 payload;
        const struct ntasi_csrt_alias_entry_v1 *(*aliases_fn)(size_t *);
        size_t expected_aliases;
        uint32_t expected_cores;
    } cases[] = {
        {ntasi_aic3_t8132_fixture(), ntasi_aic3_t8132_aliases,
         NTASI_AIC3_T8132_ALIAS_COUNT, 10u},
        {ntasi_aic3_t6040_fixture(), ntasi_aic3_t6040_aliases,
         NTASI_AIC3_T6040_ALIAS_COUNT, 14u},
        {ntasi_aic3_t6041_fixture(), ntasi_aic3_t6040_aliases,
         NTASI_AIC3_T6040_ALIAS_COUNT, 16u},
    };
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        struct ntasi_aic3_csrt_v1 output;
        struct ntasi_csrt_alias_entry_v1 parsed_aliases[NTASI_CSRT_ALIAS_MAX_COUNT];
        size_t alias_count = 0;
        size_t parsed_count = 0;
        const struct ntasi_csrt_alias_entry_v1 *aliases =
            cases[i].aliases_fn(&alias_count);
        uint8_t table[NTASI_AIC3_CSRT_TABLE_MAX_SIZE];
        size_t table_length = 0;

        assert(cases[i].payload.reserved[0] == cases[i].expected_cores);
        assert(alias_count == cases[i].expected_aliases);
        assert(ntasi_aic3_csrt_build_with_aliases(
                   table, sizeof(table), &cases[i].payload, aliases,
                   alias_count, &table_length) == NTASI_CSRT_OK);
        assert(ntasi_acpi_checksum(table, table_length) == 0);
        assert(ntasi_aic3_csrt_parse_with_aliases(
                   table, table_length, &output, parsed_aliases,
                   NTASI_CSRT_ALIAS_MAX_COUNT, &parsed_count) == NTASI_CSRT_OK);
        assert(parsed_count == alias_count);
        assert(memcmp(aliases, parsed_aliases,
                      alias_count * sizeof(*aliases)) == 0);
        assert(memcmp(&cases[i].payload, &output, sizeof(output)) == 0);
    }

    assert(ntasi_aic3_is_t8132_msi_profile(3, UINT32_C(0x8132),
                                           NTASI_AIC3_T8132_NR_IRQ) != 0);
    assert(ntasi_aic3_is_t8132_msi_profile(3, UINT32_C(0x8132), 1537u) == 0);
    assert(ntasi_aic3_is_t6040_msi_profile(3, UINT32_C(0x6040),
                                           NTASI_AIC3_T6040_NR_IRQ) != 0);
    assert(ntasi_aic3_is_t6040_msi_profile(3, UINT32_C(0x6041),
                                           NTASI_AIC3_T6040_NR_IRQ) != 0);
    assert(ntasi_aic3_is_t6040_msi_profile(3, UINT32_C(0x6040), 2102u) == 0);

    assert(NTASI_AIC3_T6050_MSI_FIRST == UINT32_C(1824));
    assert(NTASI_AIC3_T6050_MSI_LAST == UINT32_C(1856));
    assert(NTASI_AIC3_T6050_MSI_COUNT == UINT32_C(32));
    assert(NTASI_AIC3_T6050_MSI_ADDRESS == UINT64_C(0xfffff000));
    assert(NTASI_AIC3_T6050_MSI_DATA == UINT32_C(0));
    assert(NTASI_AIC3_T6050_NR_IRQ == UINT32_C(3104));
    assert(ntasi_aic3_is_t6050_msi_profile(3, UINT32_C(0x6050),
                                           NTASI_AIC3_T6050_NR_IRQ) != 0);
    assert(ntasi_aic3_is_t6050_msi_profile(2, UINT32_C(0x6050),
                                           NTASI_AIC3_T6050_NR_IRQ) == 0);
    assert(ntasi_aic3_is_t6050_msi_profile(3, UINT32_C(0x6051),
                                           NTASI_AIC3_T6050_NR_IRQ) == 0);
    assert(ntasi_aic3_is_t6050_msi_profile(3, UINT32_C(0x6050),
                                           NTASI_AIC3_T6050_NR_IRQ - 1u) == 0);
    assert(ntasi_aic3_is_t6050_msi_profile(3, UINT32_C(0x6050),
                                           NTASI_AIC3_T6050_NR_IRQ + 1u) == 0);
}

int main(void)
{
    test_t6050_round_trip();
    test_t6050_j714s_aliased_round_trip();
    test_m4_family_aliased_round_trip();
    test_rejects_corruption();
    puts("aic3-csrt: complete table round-trip passed");
    return 0;
}
