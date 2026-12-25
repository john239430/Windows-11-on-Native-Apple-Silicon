/* SPDX-License-Identifier: MIT */
#include "agxw_g18_compute.h"
#include <string.h>

static void put16(uint8_t *p, size_t off, uint16_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

static void put32(uint8_t *p, size_t off, uint32_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

static void put64(uint8_t *p, size_t off, uint64_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

static uint32_t rd32(const uint8_t *p, size_t off)
{
    uint32_t v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static void append_reg(uint8_t *out, size_t base, uint16_t *count, uint32_t number, uint64_t value)
{
    size_t off = base + (size_t)(*count) * 12u;
    uint32_t hdr = (rd32(out, off) & UINT32_C(0xfffc0006)) | (number & UINT32_C(0x3fff9));
    put32(out, off, hdr);
    put64(out, off + 4u, value);
    (*count)++;
}

int agxw_g18_compute_completion(const struct agxw_g18_compute_completion_state *p,
                                uint64_t *out)
{
    uint64_t value;
    uint32_t quotient, remainder, slot, carry, index, phase;

    if (p == NULL || out == NULL || p->entries == 0u || p->index >= 128u)
        return -1;
    value = ((uint64_t)(p->stamp >> 8) | (p->generation << 24)) - UINT64_C(1);
    quotient = (uint32_t)(value / (uint64_t)p->entries);
    remainder = (uint32_t)value - quotient * p->entries;
    slot = ((uint32_t)p->base & 0xffu) + (remainder & 0xffu);
    carry = slot / p->entries;
    index = (slot - carry * p->entries) & 0xffu;
    phase = (uint32_t)(p->base >> 8) + quotient + carry;
    *out = (uint64_t)index | ((uint64_t)phase << 8);
    return 0;
}

uint64_t agxw_g18_compute_operand_bytes(uint32_t clusters, uint32_t cluster_width)
{
    uint64_t raw;
    if (clusters == 0u || clusters > 16u || cluster_width == 0u || cluster_width > 16u)
        return 0u;
    raw = ((uint64_t)cluster_width + (uint64_t)clusters * 10u - 10u) * UINT64_C(0x1800) +
          (uint64_t)clusters * UINT64_C(64);
    return (raw + UINT64_C(0x3ff)) & ~UINT64_C(0x3ff);
}

int agxw_g18_encode_compute_registers(uint8_t out[AGXW_G18_COMPUTE_COMMAND_BYTES],
                                      const struct agxw_g18_compute_register_inputs *p,
                                      struct agxw_g18_compute_register_summary *summary)
{
    static const uint64_t mode_table[7] = {
        UINT64_C(0x154006201), UINT64_C(0x154004201), UINT64_C(0x154002201),
        UINT64_C(0x154002201), UINT64_C(0x154002201), UINT64_C(0x154002201),
        UINT64_C(0x154000201),
    };
    static const uint32_t prog_regs[6] = {
        0x1a510u, 0x1a420u, 0x1a4d0u, 0x1a4d8u, 0x1a4e0u, 0x1a4e8u
    };
    static const uint32_t alias_regs[6] = {
        0x1a079u, 0x1a081u, 0x1a049u, 0x1a051u, 0x1a0a9u, 0x1a0b1u
    };
    static const uint32_t dim_regs[4] = {0x1a4f0u, 0x1a4f8u, 0x1a500u, 0x1a508u};
    uint64_t main_gpu, secondary_gpu, control, mode, dispatch, identity, ctx_word;
    uint64_t extent, a, b, pool_slot_sext;
    uint32_t cs_mode, next_val;
    uint16_t count = 0u, main_count, secondary_count = 0u;

    if (out == NULL || p == NULL || p->clusters == 0u || p->clusters > 16u ||
        p->cluster_width == 0u || p->cluster_width > 16u)
        return -1;
    if (p->command_gpu > UINT64_MAX - UINT64_C(0x760))
        return -1;
    main_gpu = p->command_gpu + UINT64_C(0x40);
    secondary_gpu = p->command_gpu + UINT64_C(0x760);

    control = UINT64_C(0x154024200);
    if ((p->a10b04 & 1u) != 0u)
    {
        uint32_t idx = p->a10b08 - 1u;
        control = (idx < 7u) ? mode_table[idx] : UINT64_C(0x154002201);
        control = (control | ((uint64_t)p->a10b18 << 17)) & UINT64_C(0x1ffffffee6200);
    }
    cs_mode = ((p->a10af0 & 1u) == 0u) ? p->a10aec : (p->a10af4 == 0u ? 1u : 0u);
    control = (((p->a10aac >> 28) | (p->a10aac << 9)) & UINT64_C(0x1e1fffffe30)) |
              ((control | ((uint64_t)cs_mode << 20)) & UINT64_C(0xfffe1fffe6001)) |
              (uint64_t)((uint8_t)(~p->d540) & 1u) |
              ((p->a10ab4 & UINT64_C(0x87ffffff)) << 6) |
              ((p->a10ab4 >> 32) << 33);
    if (p->a6d0 == 1u)
        control |= UINT64_C(0x30);

    if ((p->d5d8 & 1u) != 0u)
        append_reg(out, 0x40, &count, 0x81e9u, 1u);
    if ((p->d5d9 & 1u) != 0u)
        append_reg(out, 0x40, &count, 0x81f9u, 1u);
    for (size_t i = 0; i < 6u; i++)
        append_reg(out, 0x40, &count, prog_regs[i], p->program[i]);
    append_reg(out, 0x40, &count, 0x1a440u, control);
    put64(out, 0xf08, control);
    append_reg(out, 0x40, &count, 0xa5e1u, p->d550 | (p->d558 << 16));
    if (p->d548 != 0u)
        append_reg(out, 0x40, &count, 0xa0f1u, p->d548 & ~UINT64_C(0xfff));

    mode = ((p->d62a & 1u) == 0u) ? UINT64_C(0x10c08860) : UINT64_C(0x14c08a60);
    if ((p->d62b & 1u) != 0u)
        mode |= UINT64_C(0x80);
    if (p->clusters > 2u || (p->a6b9 & 1u) != 0u || p->d548 != 0u)
        mode |= UINT64_C(0x1c);
    append_reg(out, 0x40, &count, 0x1a458u, mode);
    append_reg(out, 0x40, &count, 0x101d9u, (uint64_t)(p->d774 & 0x7fu));
    append_reg(out, 0x40, &count, 0xa111u, UINT64_C(0xffff00000000));
    append_reg(out, 0x40, &count, 0xa131u, UINT64_C(0x7000000000));
    append_reg(out, 0x40, &count, 0xa151u, UINT64_C(0x7100000000));
    for (size_t i = 0; i < 6u; i++)
        append_reg(out, 0x40, &count, alias_regs[i], p->aliases[i]);
    append_reg(out, 0x40, &count, 0x101d1u,
               (p->d5a8 & UINT64_C(0xffffffffc00fffff)) | (p->d5b0 << 20));
    append_reg(out, 0x40, &count, 0x1a0d9u, (uint64_t)(p->d5c4 & UINT32_C(0xfffffff8)));
    next_val = p->d5c8 + 1u;
    append_reg(out, 0x40, &count, 0x1a109u, (uint64_t)(next_val < 32u ? next_val : 0u));

    if ((p->d5d8 & 1u) == 0u)
        dispatch = UINT64_C(0xff0004);
    else
        dispatch = ((uint64_t)p->d5c0 << 16) | UINT64_C(0x1000004);
    if ((p->a6b7 & 1u) == 0u)
        dispatch = (dispatch & UINT64_C(0xfffffffb)) | ((uint64_t)p->a758 << 32);
    else
        dispatch &= UINT64_C(0xffffffff);
    dispatch |= (uint64_t)(p->d5d9 & 1u) << 25;
    append_reg(out, 0x40, &count, 0x107a1u, dispatch);
    put64(out, 0x1006, dispatch);
    put32(out, 0x100e, 0u);

    identity = (uint64_t)rd32(out, 0xf68) | ((uint64_t)p->d50c << 32);
    append_reg(out, 0x40, &count, 0x1a540u, identity);
    append_reg(out, 0x40, &count, 0x11209u, identity);
    append_reg(out, 0x40, &count, 0xa351u, identity);

    if ((p->policy54 & 1u) != 0u)
    {
        uint32_t dim_lo = p->d510 < 0x3fffu ? p->d510 : 0x3fffu;
        uint32_t dim_hi = p->d514 < 0x3fffu ? p->d514 : 0x3fffu;
        uint32_t dimensions = dim_lo | (dim_hi << 16);
        if ((p->policy2c & 8u) != 0u)
            append_reg(out, 0x40, &count, 0x1a430u, UINT64_C(0x3c0f));
        for (size_t i = 0; i < 4u; i++)
            append_reg(out, 0x40, &count, dim_regs[i], (uint64_t)dimensions);
    }

    put32(out, 0x20, 0u);
    if ((p->d420 & 1u) == 0u)
        mode = 0u;
    else if (p->d418 == 1u)
        mode = 3u;
    else
        mode = 1u;
    append_reg(out, 0x40, &count, 0xa731u, mode);

    ctx_word = (uint64_t)((p->d630 & 0x3fu) | (p->context_id << 8));
    append_reg(out, 0x40, &count, 0x10201u, ctx_word);
    append_reg(out, 0x40, &count, 0x10428u, ctx_word);

    pool_slot_sext = (uint64_t)(int64_t)(int32_t)p->pool_slot;
    append_reg(out, 0x40, &count, 0x10241u, pool_slot_sext | (p->sma_units << 16));
    append_reg(out, 0x40, &count, 0xa611u, 0u);
    append_reg(out, 0x40, &count, 0x10229u,
               (p->support_control & UINT64_C(0x7ffffffffc0)) | UINT64_C(0x1000000000000000));
    if ((p->d5d8 & 1u) != 0u)
        append_reg(out, 0x40, &count, 0x81e1u, 1u);
    if ((p->d5d9 & 1u) != 0u)
        append_reg(out, 0x40, &count, 0x81f1u, 1u);

    extent = ((uint64_t)p->cluster_width + (uint64_t)p->clusters * 10u - 10u) * UINT64_C(0x1800);
    a = p->operands[0] & UINT64_C(0x7fffffffc00);
    b = p->operands[1] & UINT64_C(0x7fffffffc00);
    append_reg(out, 0x40, &count, 0x10099u, a | 5u);
    append_reg(out, 0x40, &count, 0x10091u, a + extent);
    append_reg(out, 0x40, &count, 0xa5c1u, b | 5u);
    append_reg(out, 0x40, &count, 0xa5c9u, b + extent);

    main_count = count;
    put16(out, 0x18, main_count);
    append_reg(out, 0x40, &count, 0xa731u, 0u);
    append_reg(out, 0x40, &count, 0x1a440u, control | 8u);
    put16(out, 0x1a, count);
    put16(out, 0x1c, count);
    put64(out, 0x740, main_gpu);
    put16(out, 0x748, count);

    append_reg(out, 0x760, &secondary_count, 0x10099u, b | 5u);
    append_reg(out, 0x760, &secondary_count, 0x10091u, b + extent);
    append_reg(out, 0x760, &secondary_count, 0xa5c1u, a | 5u);
    append_reg(out, 0x760, &secondary_count, 0xa5c9u, a + extent);
    put64(out, 0xe60, secondary_gpu);
    put16(out, 0xe68, secondary_count);

    if (summary != NULL)
    {
        summary->main_gpu = main_gpu;
        summary->main_count = main_count;
        summary->total_main_count = count;
        summary->secondary_gpu = secondary_gpu;
        summary->secondary_count = secondary_count;
    }
    return 0;
}

int agxw_g18_encode_compute_command(uint8_t out[AGXW_G18_COMPUTE_COMMAND_BYTES],
                                    const struct agxw_g18_compute_command_inputs *p,
                                    const struct agxw_g18_compute_register_inputs *registers,
                                    struct agxw_g18_compute_register_summary *summary)
{
    uint64_t completion = 0u;
    int has_extra = 0;

    if (out == NULL || p == NULL || registers == NULL)
        return -1;
    if (agxw_g18_compute_completion(&p->completion, &completion) != 0)
        return -1;

    put32(out, 0x000, 3u);
    put64(out, 0x004, p->sequence);
    put32(out, 0x00c, registers->context_id);
    put64(out, 0x010, p->d198);
    put64(out, 0xfb5, p->d158);
    put64(out, 0xe80, p->d518);
    put64(out, 0xeb8, p->d488);
    put64(out, 0xec0, p->d490);
    put64(out, 0xec8, p->d498);
    put64(out, 0xed0, p->d4a0);
    put64(out, 0xed8, registers->program[0]);
    put64(out, 0xee0, p->d4e0);
    put64(out, 0xee8, p->d4a8);
    put64(out, 0xef8, p->d4b8);
    put64(out, 0xf2c, 0u);
    put64(out, 0xf34, 0u);
    put64(out, 0xf40, p->stamp_addresses[0]);
    put64(out, 0xf48, p->stamp_addresses[1]);
    put64(out, 0xf60, completion);
    put64(out, 0xf68, p->d100);
    put64(out, 0xf74, 0u);
    put64(out, 0xf7c, p->d1b0);
    put64(out, 0xf84, p->d1b8);
    put64(out, 0xf8c, p->d778);
    put64(out, 0xf94, p->d780);
    put64(out, 0xf9c, p->d788);
    put64(out, 0xfa4, p->d790);
    put64(out, 0xfac, p->d7b8);

    put32(out, 0xf70, p->d150);
    put32(out, 0xe88, p->d520);
    put32(out, 0xe90, p->d524);
    put32(out, 0xeac, 0u);
    put32(out, 0xef0, p->d4b0);
    put32(out, 0xf00, p->d4c0);
    put32(out, 0xf10, p->d4d0);
    put32(out, 0xf1c, (uint32_t)(p->d508 & 1u));
    put32(out, 0xf20, registers->d50c);
    put32(out, 0xf24, registers->d510);
    put32(out, 0xf28, registers->d514);
    put32(out, 0xf50, p->completion.stamp);
    put32(out, 0xf54, p->completion.index);
    put32(out, 0xf58, p->channel_ordinal);
    put32(out, 0xf5c, p->has_wait ? 1u : 0u);
    put32(out, 0xfdd, 0u);
    put32(out, 0xfe1, 0u);

    out[0xfb4] = p->d7d4 & 1u;
    out[0xf3c] = p->d628;
    out[0xf3d] = p->d629 & 1u;
    out[0xf3e] = p->d770 & 1u;
    out[0xf3f] = p->d8b0 & 1u;

    if (agxw_g18_encode_compute_registers(out, registers, summary) != 0)
        return -1;

    out[0x1005] &= 0xf2u;
    for (size_t i = 0; i < 4u; i++)
    {
        if (p->extra_addresses[i] != 0u)
            has_extra = 1;
    }
    if (has_extra)
    {
        out[0x1005] |= (uint8_t)(1u | ((p->extra_policy & 3u) << 2));
        for (size_t i = 0; i < 4u; i++)
            put64(out, 0xfe5u + i * 8u, p->extra_addresses[i]);
    }
    return 0;
}
