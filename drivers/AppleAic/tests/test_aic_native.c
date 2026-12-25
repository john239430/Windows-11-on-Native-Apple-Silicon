/* SPDX-License-Identifier: MIT */
#include "../aic_native.h"
#include "../aic1_platform.h"
#include "../aic2_platform.h"
#include "../aic3_platform.h"

#include <assert.h>
#include <stdio.h>

static void check_payload(const void *payload, uint32_t generation,
                          uint32_t cpu_count, uint32_t config_offset,
                          bool explicit_target)
{
    struct ntasi_aic_native_firmware firmware;
    struct ntasi_aic_native_layout layout;

    assert(ntasi_aic_native_from_payload(payload, 144, &firmware, &layout) ==
           NTASI_AIC_NATIVE_OK);
    assert((uint32_t)firmware.generation == generation);
    assert(layout.main_cpu_count == cpu_count);
    assert(layout.config_offset == config_offset);
    assert(layout.has_explicit_target == explicit_target);
}

static void put_tail_u32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put_tail_u16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static size_t build_tail(uint8_t *tail, uint32_t signature, uint16_t version,
                         uint32_t declared_count,
                         const struct ntasi_aic_native_alias *entries,
                         size_t real_count)
{
    size_t i;

    put_tail_u32(tail + 0, signature);
    put_tail_u16(tail + 4, version);
    put_tail_u16(tail + 6, 0);
    put_tail_u32(tail + 8, declared_count);
    put_tail_u32(tail + 12, 0);
    for (i = 0; i < real_count; ++i) {
        uint8_t *entry = tail + 16 + i * 8;

        put_tail_u32(entry + 0, entries[i].published_gsiv);
        put_tail_u32(entry + 4, entries[i].physical_irq);
    }
    return 16 + real_count * 8;
}

static void test_alias_empty_tail_is_identity(void)
{
    struct ntasi_aic_native_alias_table aliases;
    struct ntasi_aic_native_layout layout = {0};

    /* Absent tail (NULL/0) parses as zero aliases: the backward-compat case. */
    assert(ntasi_aic_native_parse_alias_tail(NULL, 0, &aliases) ==
           NTASI_AIC_NATIVE_OK);
    assert(aliases.count == 0);

    layout.aliases = aliases;
    assert(ntasi_aic_native_translate_published_to_physical(&layout, 37) ==
           37);
    assert(ntasi_aic_native_translate_physical_to_published(&layout, 1274) ==
           1274);
    /* Every line, including a would-be-aliased one, round-trips untouched. */
    assert(ntasi_aic_native_translate_published_to_physical(&layout, 5) == 5);
    assert(ntasi_aic_native_translate_physical_to_published(
               &layout, NTASI_AIC_LINE_FAST_IPI) == NTASI_AIC_LINE_FAST_IPI);
}

static void test_alias_both_way_mapping(void)
{
    struct ntasi_aic_native_alias entries[1] = {{37, 1274}};
    uint8_t tail[16 + 8];
    size_t tail_length = build_tail(
        tail, NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE,
        NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION, 1, entries, 1);
    struct ntasi_aic_native_alias_table aliases;
    struct ntasi_aic_native_layout layout = {0};

    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_OK);
    assert(aliases.count == 1);
    assert(aliases.entries[0].published_gsiv == 37);
    assert(aliases.entries[0].physical_irq == 1274);

    layout.aliases = aliases;
    assert(ntasi_aic_native_translate_published_to_physical(&layout, 37) ==
           1274);
    assert(ntasi_aic_native_translate_physical_to_published(&layout, 1274) ==
           37);
    /* An unrelated line is untouched -- the table is not a blanket offset. */
    assert(ntasi_aic_native_translate_published_to_physical(&layout, 38) ==
           38);
    assert(ntasi_aic_native_translate_physical_to_published(&layout, 1275) ==
           1275);
}

static void test_active_event_matches_raw_or_published_token(void)
{
    struct ntasi_aic_native_alias entries[1] = {{37, 1274}};
    uint8_t tail[16 + 8];
    size_t tail_length = build_tail(
        tail, NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE,
        NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION, 1, entries, 1);
    struct ntasi_aic_native_alias_table aliases;
    struct ntasi_aic_native_layout layout = {0};
    struct ntasi_aic_native_active_event active = {
        .raw_event = UINT32_C(0x000104fa),
        .flat_irq = 1274,
        .valid = true,
    };

    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_OK);
    layout.aliases = aliases;

    assert(ntasi_aic_native_active_event_matches_token(
        &layout, &active, active.raw_event));
    assert(ntasi_aic_native_active_event_matches_token(
        &layout, &active, 37));
    assert(!ntasi_aic_native_active_event_matches_token(
        &layout, &active, 1274));
    active.valid = false;
    assert(!ntasi_aic_native_active_event_matches_token(
        &layout, &active, 37));
}

static void test_alias_never_touches_sentinels(void)
{
    struct ntasi_aic_native_alias entries[1] = {{37, 1274}};
    uint8_t tail[16 + 8];
    size_t tail_length = build_tail(
        tail, NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE,
        NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION, 1, entries, 1);
    struct ntasi_aic_native_alias_table aliases;
    struct ntasi_aic_native_layout layout = {0};
    uint32_t sentinel;

    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_OK);
    layout.aliases = aliases;

    /* Every processor-local sentinel and Fast-IPI line, both directions. */
    for (sentinel = NTASI_AIC_LINE_TIMER_PHYS;
         sentinel <= NTASI_AIC_LINE_FAST_IPI + 7; ++sentinel) {
        assert(ntasi_aic_native_translate_published_to_physical(
                   &layout, sentinel) == sentinel);
        assert(ntasi_aic_native_translate_physical_to_published(
                   &layout, sentinel) == sentinel);
    }
}

static void test_alias_rejects_malformed_or_over_long(void)
{
    struct ntasi_aic_native_alias_table aliases;
    struct ntasi_aic_native_alias one[1] = {{37, 1274}};
    struct ntasi_aic_native_alias two_dup_published[2] = {
        {37, 1274}, {37, 1275}};
    struct ntasi_aic_native_alias two_dup_physical[2] = {
        {37, 1274}, {38, 1274}};
    struct ntasi_aic_native_alias sentinel_published[1] = {
        {NTASI_AIC_LINE_TIMER_PHYS, 1274}};
    struct ntasi_aic_native_alias sentinel_physical[1] = {
        {37, NTASI_AIC_LINE_FAST_IPI}};
    struct ntasi_aic_native_alias zero_published[1] = {{0, 1274}};
    uint8_t tail[16 + 65 * 8] = {0};
    size_t tail_length;

    /* Too short to even hold the header. */
    assert(ntasi_aic_native_parse_alias_tail(tail, 15, &aliases) ==
           NTASI_AIC_NATIVE_ERR_ALIAS);

    /* Bad signature. */
    tail_length = build_tail(tail, UINT32_C(0xdeadbeef),
                             NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION, 1, one, 1);
    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_ERR_ALIAS);

    /* Bad version. */
    tail_length = build_tail(tail, NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE, 99,
                             1, one, 1);
    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_ERR_ALIAS);

    /* Declared count does not match the actual tail length. */
    tail_length = build_tail(tail, NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE,
                             NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION, 2, one, 1);
    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_ERR_ALIAS);

    /*
     * Over-long: declares one more alias than the table can ever hold. The
     * count-bound check must reject this before ever reading an entry, so
     * build_tail()'s real_count == 0 (leaving the entry bytes untouched) is
     * safe -- pair it with the tail_length a genuine MAX_COUNT+1-entry tail
     * would have.
     */
    build_tail(tail, NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE,
               NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION,
               NTASI_AIC_NATIVE_ALIAS_MAX_COUNT + 1, NULL, 0);
    tail_length = 16 + (size_t)(NTASI_AIC_NATIVE_ALIAS_MAX_COUNT + 1) * 8;
    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_ERR_ALIAS);

    /* Duplicate published_gsiv / duplicate physical_irq across entries. */
    tail_length = build_tail(tail, NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE,
                             NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION, 2,
                             two_dup_published, 2);
    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_ERR_ALIAS);
    tail_length = build_tail(tail, NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE,
                             NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION, 2,
                             two_dup_physical, 2);
    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_ERR_ALIAS);

    /* Either side of an entry landing in the sentinel namespace. */
    tail_length = build_tail(tail, NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE,
                             NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION, 1,
                             sentinel_published, 1);
    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_ERR_ALIAS);
    tail_length = build_tail(tail, NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE,
                             NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION, 1,
                             sentinel_physical, 1);
    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_ERR_ALIAS);

    /* Line 0 is never a legitimate published/physical GSIV. */
    tail_length = build_tail(tail, NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE,
                             NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION, 1,
                             zero_published, 1);
    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_ERR_ALIAS);

    /* A single well-formed entry still round-trips after all the above. */
    tail_length = build_tail(tail, NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE,
                             NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION, 1, one, 1);
    assert(ntasi_aic_native_parse_alias_tail(tail, tail_length, &aliases) ==
           NTASI_AIC_NATIVE_OK);
    assert(aliases.count == 1);
}

static void test_transactional_ipi_active_lifetime(void)
{
    const uint32_t raw_ipi = (NTASI_AIC_EVENT_TYPE_IPI << 16) |
                             NTASI_AIC_IPI_REASON_OTHER;
    const uint32_t carrier_ipi = raw_ipi | NTASI_AIC_IPI_TRANSPORT_CARRIER;
    const uint32_t stale_generation = raw_ipi | (UINT32_C(2) << 24);
    struct ntasi_aic_native_layout layout = {0};
    struct ntasi_aic_native_active_event active = {0};
    struct ntasi_aic_native_active_event nested = {0};
    struct ntasi_aic_native_begin_result result = {0};
    uint32_t ipi_class = UINT32_MAX;

    assert(ntasi_aic_native_begin_event(&layout, carrier_ipi, &active,
                                         &result) == NTASI_AIC_NATIVE_OK);
    assert(result.kind == NTASI_AIC_NATIVE_BEGIN_IPI);
    assert(result.ipi_reason == NTASI_AIC_IPI_REASON_OTHER);
    assert(result.ipi_carrier);
    assert(!active.valid);

    /* First accept owns the Windows token until its matching EOI. */
    assert(ntasi_aic_native_begin_ipi_event(&active, raw_ipi, 2) ==
           NTASI_AIC_NATIVE_OK);
    assert(active.valid);
    assert(ntasi_aic_native_active_ipi_class(&active, raw_ipi,
                                              &ipi_class) ==
           NTASI_AIC_NATIVE_OK);
    assert(ipi_class == 2);

    /*
     * Releasing the Fast-IPI wake at accept permits a distinct generation to
     * carry a higher class while the first Windows token remains active.
     */
    assert(ntasi_aic_native_begin_ipi_event(&nested, stale_generation, 5) ==
           NTASI_AIC_NATIVE_OK);
    assert(ntasi_aic_native_active_ipi_class(&nested, stale_generation,
                                              &ipi_class) ==
           NTASI_AIC_NATIVE_OK);
    assert(ipi_class == 5);
    assert(ntasi_aic_native_active_ipi_class(&active, raw_ipi, &ipi_class) ==
           NTASI_AIC_NATIVE_OK);

    /* A transport retry is an observation of the same active class, not a pop. */
    assert(ntasi_aic_native_begin_ipi_event(&active, raw_ipi, 2) ==
           NTASI_AIC_NATIVE_ERR_ACTIVE);
    assert(ntasi_aic_native_active_ipi_class(&active, raw_ipi,
                                              &ipi_class) ==
           NTASI_AIC_NATIVE_OK);
    assert(ipi_class == 2);

    /* Only the exact raw token can commit the active IPI. */
    assert(ntasi_aic_native_complete_ipi_event(&active, raw_ipi + 1) ==
           NTASI_AIC_NATIVE_ERR_ACTIVE);
    assert(ntasi_aic_native_active_ipi_class(&active, stale_generation,
                                              &ipi_class) ==
           NTASI_AIC_NATIVE_ERR_ACTIVE);
    assert(ntasi_aic_native_complete_ipi_event(&active, stale_generation) ==
           NTASI_AIC_NATIVE_ERR_ACTIVE);
    assert(active.valid);
    assert(ntasi_aic_native_complete_ipi_event(&nested, stale_generation) ==
           NTASI_AIC_NATIVE_OK);
    assert(!nested.valid);
    assert(ntasi_aic_native_complete_ipi_event(&active, raw_ipi) ==
           NTASI_AIC_NATIVE_OK);
    assert(!active.valid);

    /* The next queued same-class IPI can now become a new transaction. */
    assert(ntasi_aic_native_begin_ipi_event(&active, raw_ipi, 2) ==
           NTASI_AIC_NATIVE_OK);
    assert(ntasi_aic_native_complete_ipi_event(&active, raw_ipi) ==
           NTASI_AIC_NATIVE_OK);
}

static void test_nested_timer_active_lifetime(void)
{
    struct ntasi_aic2_csrt_v1 aic2 = ntasi_aic2_t6000_j316s_fixture();
    struct ntasi_aic_native_firmware firmware;
    struct ntasi_aic_native_layout layout;
    struct ntasi_aic_native_active_event outer = {0};
    struct ntasi_aic_native_active_event inner = {0};
    struct ntasi_aic_native_begin_result result;
    struct ntasi_aic_native_eoi_operation eoi;
    const uint32_t raw_hardware = UINT32_C(0x000102a5);

    assert(ntasi_aic_native_from_payload(&aic2, 144, &firmware, &layout) ==
           NTASI_AIC_NATIVE_OK);

    /* A timer accepted inside a HID/peripheral transaction does not claim the
     * hardware active slot. */
    assert(ntasi_aic_native_begin_event(&layout, raw_hardware, &outer,
                                        &result) == NTASI_AIC_NATIVE_OK);
    assert(outer.valid);
    assert(ntasi_aic_native_begin_event(&layout, NTASI_AIC_FIQ_GUEST_VIRT,
                                        &inner, &result) ==
           NTASI_AIC_NATIVE_OK);
    assert(!inner.valid && result.flat_irq == NTASI_AIC_LINE_TIMER_VIRT);
    inner.raw_event = NTASI_AIC_FIQ_GUEST_VIRT;
    inner.flat_irq = NTASI_AIC_LINE_TIMER_VIRT;
    inner.valid = true;
    assert(ntasi_aic_native_complete_event(
               &layout, &inner, NTASI_AIC_FIQ_GUEST_VIRT, false, &eoi) ==
           NTASI_AIC_NATIVE_ERR_ACTIVE);

    /* The outer hardware token remains independently completable. */
    assert(ntasi_aic_native_complete_event(&layout, &outer, raw_hardware,
                                           true, &eoi) ==
           NTASI_AIC_NATIVE_OK);
    assert(!outer.valid && eoi.write_mask_clear);
}

int main(void)
{
    struct ntasi_aic1_csrt_v1 aic1 = ntasi_aic1_t8103_m1_fixture();
    struct ntasi_aic2_csrt_v1 aic2 = ntasi_aic2_t6020_m2_pro_fixture();
    struct ntasi_aic3_csrt_v1 aic3 = ntasi_aic3_t6050_fixture();
    struct ntasi_aic_native_firmware firmware;
    struct ntasi_aic_native_layout layout;
    struct ntasi_aic_native_active_event active = {0};
    struct ntasi_aic_native_begin_result begin;
    struct ntasi_aic_native_eoi_operation eoi;
    uint64_t address;

    check_payload(&aic1, 1, 8, 0, true);
    check_payload(&aic2, 2, 12, UINT32_C(0x2000), false);
    check_payload(&aic3, 3, 18, UINT32_C(0x10000), false);

    assert(ntasi_aic_native_from_payload(&aic2, 144, &firmware, &layout) ==
           NTASI_AIC_NATIVE_OK);
    assert(ntasi_aic_native_validate_capabilities(
               &firmware, UINT32_C(0x000807a9), UINT32_C(0x08001000)) ==
           NTASI_AIC_NATIVE_OK);

    assert(ntasi_aic_native_from_payload(&aic1, 144, &firmware, &layout) ==
           NTASI_AIC_NATIVE_OK);
    assert(ntasi_aic_native_target_address(&layout, 702, &address) ==
           NTASI_AIC_NATIVE_OK);
    assert(address == UINT64_C(0x23b103af8));
    assert(ntasi_aic_native_begin_event(&layout, UINT32_C(0x000102be),
                                        &active, &begin) ==
           NTASI_AIC_NATIVE_OK);
    assert(begin.kind == NTASI_AIC_NATIVE_BEGIN_LINE &&
           begin.flat_irq == 702);
    assert(ntasi_aic_native_complete_event(&layout, &active,
                                           UINT32_C(0x000102be), true,
                                           &eoi) == NTASI_AIC_NATIVE_OK);
    assert(eoi.write_mask_clear && eoi.address == UINT64_C(0x23b1041d4));

    assert(ntasi_aic_native_from_payload(&aic3, 144, &firmware, &layout) ==
           NTASI_AIC_NATIVE_OK);
    assert(ntasi_aic_native_validate_capabilities(
               &firmware, UINT32_C(3104), UINT32_C(0x04001000)) ==
           NTASI_AIC_NATIVE_OK);
    assert(ntasi_aic_native_enable_value(&layout, UINT32_C(0xe0000000)) ==
           UINT32_C(0xe0000001));
    assert(ntasi_aic_native_begin_event(&layout, NTASI_AIC_FIQ_GUEST_VIRT,
                                        &active, &begin) ==
           NTASI_AIC_NATIVE_OK);
    assert(begin.flat_irq == NTASI_AIC_LINE_TIMER_VIRT);

    aic3.reserved[0] = 0;
    assert(ntasi_aic_native_from_payload(&aic3, 144, &firmware, &layout) ==
           NTASI_AIC_NATIVE_ERR_ABI);
    assert(ntasi_aic_native_from_payload(&aic1, 143, &firmware, &layout) ==
           NTASI_AIC_NATIVE_ERR_ABI);

    test_alias_empty_tail_is_identity();
    test_alias_both_way_mapping();
    test_active_event_matches_raw_or_published_token();
    test_alias_never_touches_sentinels();
    test_alias_rejects_malformed_or_over_long();
    test_transactional_ipi_active_lifetime();
    test_nested_timer_active_lifetime();

    puts("aic-native: AIC1/AIC2/AIC3 normalized HAL contract passed");
    puts("aic-native: published-GSIV/physical-AIC-line alias translation passed");
    puts("aic-native: transactional Fast-IPI active lifetime passed");
    puts("aic-native: nested timer/peripheral active lifetime passed");
    return 0;
}
