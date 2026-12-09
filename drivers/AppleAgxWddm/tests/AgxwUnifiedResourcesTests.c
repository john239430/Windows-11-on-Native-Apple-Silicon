/* SPDX-License-Identifier: MIT */
/* Host tests for J813 unified AURA8171 16-resource (legacy) and 17-resource
 * (Option A 1 GiB reserved GPU local pool) walk and admission validation. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_unified_resources.h"
#include "agxw_agx3_boot.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-j813-resources: FAIL: %s\n", what);
        exit(1);
    }
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)(v & UINT32_MAX));
    wr32(p + 4, (uint32_t)(v >> 32));
}

/* Exact Boot 158 J813 AURA8171 16 memory descriptors + Mu GPUP 17th entry. */
static const struct agxw_unified_resource k_valid_17[17] = {
    /* 0..2: GPU MMIO */
    {UINT64_C(0x580000000), UINT64_C(0x1000000), 0u},
    {UINT64_C(0x582600000), UINT64_C(0x88000), 0u},
    {UINT64_C(0x582e00000), UINT64_C(0x88000), 0u},
    /* 3..8: GPU reserved regions (Cacheable) */
    {UINT64_C(0x103fff30000), UINT64_C(0x4000), AGXW_UNIFIED_MEMORY_CACHEABLE},
    {UINT64_C(0x103fffb8000), UINT64_C(0x4000), AGXW_UNIFIED_MEMORY_CACHEABLE},
    {UINT64_C(0x103fff38000), UINT64_C(0x80000), AGXW_UNIFIED_MEMORY_CACHEABLE},
    {UINT64_C(0x103fff34000), UINT64_C(0x4000), AGXW_UNIFIED_MEMORY_CACHEABLE},
    {UINT64_C(0x1000249c000), UINT64_C(0x134000), AGXW_UNIFIED_MEMORY_CACHEABLE},
    {UINT64_C(0x100025d0000), UINT64_C(0x130000), AGXW_UNIFIED_MEMORY_CACHEABLE},
    /* 9..15: Display MMIO */
    {UINT64_C(0x284000000), UINT64_C(0xb1c000), 0u},
    {UINT64_C(0x286240000), UINT64_C(0x10000), 0u},
    {UINT64_C(0x286300000), UINT64_C(0xc000), 0u},
    {UINT64_C(0x286340000), UINT64_C(0x20000), 0u},
    {UINT64_C(0x2863ac000), UINT64_C(0x4000), 0u},
    {UINT64_C(0x286800000), UINT64_C(0x800000), 0u},
    {UINT64_C(0x382700000), UINT64_C(0x114000), 0u},
    /* 16: Option A 1 GiB reserved GPU local pool (WriteCombining, 32 MiB aligned) */
    {UINT64_C(0x10394000000), UINT64_C(0x40000000), AGXW_UNIFIED_MEMORY_COMBINEDWRITE},
};

struct overlap_ctx {
    uint64_t ram_base;
    uint64_t ram_len;
    int force_error;
    unsigned calls;
};

static int test_ram_overlap(void *ctx_ptr, uint64_t base, uint64_t len)
{
    struct overlap_ctx *ctx = (struct overlap_ctx *)ctx_ptr;

    ctx->calls++;
    if (ctx->force_error)
        return -1;
    if (ctx->ram_len == 0u)
        return 0;
    if (base < ctx->ram_base + ctx->ram_len && ctx->ram_base < base + len)
        return 1;
    return 0;
}

static size_t build_cm_list(uint8_t *buf, size_t cap,
                            const struct agxw_unified_resource *res, size_t count,
                            int interleave_private)
{
    uint32_t partials = (uint32_t)(interleave_private ? count * 2u : count);
    size_t total = AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
                   (size_t)partials * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
    uint32_t out_idx = 0u;
    size_t i;

    check(total <= cap, "cm list buffer fits");
    memset(buf, 0, total);
    wr32(buf + 0, 1u); /* full list Count = 1 */
    wr32(buf + 16, partials);
    for (i = 0u; i < count; i++) {
        uint8_t *d = buf + AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
                     (size_t)out_idx * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
        d[0] = (uint8_t)AGXW_UNIFIED_CM_TYPE_MEMORY;
        d[1] = 1u;
        d[2] = (uint8_t)(res[i].flags & 0xffu);
        d[3] = (uint8_t)((res[i].flags >> 8) & 0xffu);
        wr64(d + 4, res[i].start);
        wr32(d + 12, (uint32_t)res[i].length);
        out_idx++;
        if (interleave_private) {
            uint8_t *p = buf + AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
                         (size_t)out_idx * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
            p[0] = (uint8_t)AGXW_UNIFIED_CM_TYPE_DEVICE_PRIVATE;
            out_idx++;
        }
    }
    return total;
}

static void test_walk_16_and_17(void)
{
    uint8_t list[AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
                 AGXW_UNIFIED_CM_MAX_PARTIALS * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES];
    struct agxw_unified_resource mem[AGXW_UNIFIED_POOL_RESOURCES];
    struct agxw_unified_resource eighteen[18];
    struct agxw_unified_walk_report report;
    size_t count = 0u;
    size_t bytes;

    /* 16 resources (legacy 094f1e5 Mu) with ACPI device-private pairs. */
    bytes = build_cm_list(list, sizeof(list), k_valid_17, 16u, 1);
    check(agxw_unified_resource_walk(list, bytes, mem, &count, &report) == 0,
          "16-resource legacy list accepted by walk");
    check(count == 16u && report.code == AGXW_UNIFIED_WALK_OK &&
              report.memory == 16u && report.private_entries == 16u,
          "16-resource walk reports exact counts");

    /* 17 resources (GPUP 5c049a3 Mu) with ACPI device-private pairs (34 partials). */
    bytes = build_cm_list(list, sizeof(list), k_valid_17, 17u, 1);
    check(agxw_unified_resource_walk(list, bytes, mem, &count, &report) == 0,
          "17-resource GPUP list accepted by walk");
    check(count == 17u && report.code == AGXW_UNIFIED_WALK_OK &&
              report.memory == 17u && report.private_entries == 17u &&
              report.partials == 34u,
          "17-resource walk reports exact counts");
    check(mem[16].start == UINT64_C(0x10394000000) &&
              mem[16].length == UINT64_C(0x40000000) &&
              mem[16].flags == AGXW_UNIFIED_MEMORY_COMBINEDWRITE,
          "17th resource preserves exact pool base, size, and WC flags");

    /* 15 resources still rejected TOO_FEW. */
    bytes = build_cm_list(list, sizeof(list), k_valid_17, 15u, 1);
    check(agxw_unified_resource_walk(list, bytes, mem, &count, &report) < 0 &&
              report.code == AGXW_UNIFIED_WALK_TOO_FEW && count == 0u,
          "15-resource list rejected TOO_FEW");

    /* 18 resources rejected TOO_MANY. */
    memcpy(eighteen, k_valid_17, sizeof(k_valid_17));
    eighteen[17] = k_valid_17[16];
    eighteen[17].start = UINT64_C(0x10200000000);
    bytes = build_cm_list(list, sizeof(list), eighteen, 18u, 1);
    check(agxw_unified_resource_walk(list, bytes, mem, &count, &report) < 0 &&
              report.code == AGXW_UNIFIED_WALK_TOO_MANY &&
              report.memory == 18u && report.first_bad_index == 34u &&
              count == 0u,
          "18-resource list rejected TOO_MANY at 18th memory entry");
}

static void test_unified_resources_16_and_17(void)
{
    struct agxw_unified_resource res[17];
    struct agxw_unified_resource local_pool;
    uint32_t has_local_pool = 99u;
    struct agxw_unified_inventory inv;
    struct overlap_ctx ctx;

    /* Legacy 16-resource validation: backwards compatible, has_local_pool == 0. */
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources_with_pool(
              k_valid_17, 16u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0,
          "16-resource unified admission succeeds");
    check(has_local_pool == 0u && local_pool.start == 0u &&
              local_pool.length == 0u && ctx.calls == 6u,
          "16-resource admission leaves local_pool absent");

    /* Valid 17-resource GPUP admission: exact 1 GiB pool. */
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources_with_pool(
              k_valid_17, 17u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0,
          "17-resource GPUP admission succeeds");
    check(has_local_pool == 1u &&
              local_pool.start == UINT64_C(0x10394000000) &&
              local_pool.length == UINT64_C(0x40000000) &&
              local_pool.flags == AGXW_UNIFIED_MEMORY_COMBINEDWRITE &&
              ctx.calls == 7u,
          "17-resource admission records pool and checks OS RAM overlap");

    /* Legacy 6-arg wrapper also accepts 17 resources cleanly. */
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources(
              k_valid_17, 17u, 0u, test_ram_overlap, &ctx, &inv) == 0 &&
              ctx.calls == 7u,
          "6-arg agxw_unified_resources accepts valid 17-resource list");

    /* 26B123 (macOS 27.2 firmware): both DATA windows at that build's exact
     * sizes are admitted; one of each layout is refused. */
    memcpy(res, k_valid_17, sizeof(res));
    res[7].length = AGXW_G17_DATA_SIZE_GFX_26B123;
    res[8].length = AGXW_G17_DATA_SIZE_GFX1_26B123;
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources_with_pool(
              res, 16u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0 &&
              inv.gpu[7].length == AGXW_G17_DATA_SIZE_GFX_26B123 &&
              inv.gpu[8].length == AGXW_G17_DATA_SIZE_GFX1_26B123,
          "26B123 DATA pair admitted");
    memcpy(res, k_valid_17, sizeof(res));
    res[7].length = AGXW_G17_DATA_SIZE_GFX_26B123;
    check(agxw_unified_resources_with_pool(
              res, 16u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == -3,
          "26B123 GFX DATA with a 25G76 GFX1 DATA refused");
    memcpy(res, k_valid_17, sizeof(res));
    res[8].length = AGXW_G17_DATA_SIZE_GFX1_26B123;
    check(agxw_unified_resources_with_pool(
              res, 16u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == -3,
          "25G76 GFX DATA with a 26B123 GFX1 DATA refused");

    /* Valid smaller aligned pool sizes (32 MiB, 256 MiB, 512 MiB). */
    memcpy(res, k_valid_17, sizeof(res));
    res[16].length = UINT64_C(0x02000000); /* 32 MiB */
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources_with_pool(
              res, 17u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0 &&
              has_local_pool == 1u && local_pool.length == UINT64_C(0x02000000),
          "32 MiB minimum aligned pool accepted");
    res[16].length = UINT64_C(0x10000000); /* 256 MiB */
    check(agxw_unified_resources_with_pool(
              res, 17u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0 &&
              local_pool.length == UINT64_C(0x10000000),
          "256 MiB aligned pool accepted");

    /* S7: RAM overlap on pool MUST fail closed. */
    memset(&ctx, 0, sizeof(ctx));
    ctx.ram_base = UINT64_C(0x103a0000000);
    ctx.ram_len = UINT64_C(0x10000);
    check(agxw_unified_resources_with_pool(
              k_valid_17, 17u, 0u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) < 0 &&
              has_local_pool == 0u,
          "S7: pool overlapping OS RAM is rejected with zeroed output");

    /* S7: unknown RAM overlap error MUST fail closed. */
    memset(&ctx, 0, sizeof(ctx));
    ctx.force_error = 1;
    check(agxw_unified_resources(k_valid_17, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "S7: RAM overlap callback error fails closed");

    /* S7: pool overlapping an earlier GPU region is rejected. */
    memcpy(res, k_valid_17, sizeof(res));
    res[16].start = UINT64_C(0x103c0000000); /* [0x103c0000000, 0x10400000000) overlaps gpu[3..6] */
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "S7: pool overlapping GPU reserved region is rejected");

    /* S8: pool with CACHEABLE (WB) or wrong flags MUST be rejected. */
    memcpy(res, k_valid_17, sizeof(res));
    res[16].flags = AGXW_UNIFIED_MEMORY_CACHEABLE;
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "S8: WB/Cacheable pool resource is rejected");
    res[16].flags = 0u;
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "S8: zero-flag pool resource is rejected");
    res[16].flags = AGXW_UNIFIED_MEMORY_COMBINEDWRITE | AGXW_UNIFIED_MEMORY_CACHEABLE;
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "S8: combined WB+WC pool resource is rejected");
    res[16].flags = AGXW_UNIFIED_MEMORY_COMBINEDWRITE | 0x01u; /* ReadOnly */
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "ReadOnly pool resource is rejected");

    /* Alignment: must be 32 MiB aligned (both start and length). */
    memcpy(res, k_valid_17, sizeof(res));
    res[16].start = UINT64_C(0x10394010000); /* 64 KiB aligned, not 32 MiB */
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "non-32-MiB-aligned pool start is rejected");
    memcpy(res, k_valid_17, sizeof(res));
    res[16].length = UINT64_C(0x3ff00000);
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "non-32-MiB-aligned pool size is rejected");

    /* Size bounds: < 32 MiB or > 1 GiB rejected. */
    memcpy(res, k_valid_17, sizeof(res));
    res[16].length = UINT64_C(0x01000000); /* 16 MiB */
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "sub-32-MiB pool is rejected");
    res[16].length = UINT64_C(0x42000000); /* > 1 GiB */
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "over-1-GiB pool is rejected");

    /* 42-bit DRAM address bounds. */
    memcpy(res, k_valid_17, sizeof(res));
    res[16].start = UINT64_C(0x08000000000); /* below 1 TiB DRAM */
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "pool below DRAM base 0x10000000000 is rejected");
    res[16].start = (UINT64_C(1) << 42) - UINT64_C(0x20000000);
    res[16].length = UINT64_C(0x40000000); /* crosses 2^42 */
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "pool crossing 42-bit physical bound is rejected");

    /* Duplicate SGX MMIO as 17th entry (like old memory-17 fixture) rejected. */
    memcpy(res, k_valid_17, sizeof(res));
    res[16] = k_valid_17[0];
    check(agxw_unified_resources(res, 17u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "duplicate MMIO as 17th entry is rejected");

    /* 18 resources rejected by unified_resources too. */
    check(agxw_unified_resources(k_valid_17, 18u, 0u, test_ram_overlap,
                                      &ctx, &inv) < 0,
          "count 18 rejected by unified_resources");

    /* 0..3 hardware interrupts accepted (GFX 998, GFX1 999, DCP 779); 4 rejected. */
    memset(&ctx, 0, sizeof(ctx));
    check(agxw_unified_resources_with_pool(
              k_valid_17, 17u, 1u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0 &&
              has_local_pool == 1u,
          "17-resource + 1 IRQ admitted");
    check(agxw_unified_resources_with_pool(
              k_valid_17, 17u, 2u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0 &&
              has_local_pool == 1u,
          "17-resource + 2 IRQs (GFX 998 + GFX1 999) admitted");
    check(agxw_unified_resources_with_pool(
              k_valid_17, 17u, 3u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) == 0 &&
              has_local_pool == 1u,
          "17-resource + 3 IRQs (GFX 998 + GFX1 999 + DCP 779) admitted");
    check(agxw_unified_resources_with_pool(
              k_valid_17, 17u, 4u, test_ram_overlap, &ctx,
              &inv, &local_pool, &has_local_pool) < 0 &&
              has_local_pool == 0u,
          "17-resource + 4 IRQs rejected");
}

static void test_walk_interrupts(void)
{
    uint8_t list[AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
                 AGXW_UNIFIED_CM_MAX_PARTIALS * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES];
    struct agxw_unified_resource mem[AGXW_UNIFIED_POOL_RESOURCES];
    struct agxw_unified_walk_report report;
    size_t count = 0u, irqs = 99u;
    size_t bytes;

    /* 17 memory + 17 private + 2 interrupts (998, 999) = 36 partials. */
    bytes = build_cm_list(list, sizeof(list), k_valid_17, 17u, 1);
    wr32(list + 16, 36u);
    memset(list + bytes, 0, 2u * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES);
    list[bytes + 0] = (uint8_t)AGXW_UNIFIED_CM_TYPE_INTERRUPT;
    list[bytes + AGXW_UNIFIED_CM_DESCRIPTOR_BYTES + 0] = (uint8_t)AGXW_UNIFIED_CM_TYPE_INTERRUPT;
    bytes += 2u * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
    check(agxw_unified_resource_walk_ex(list, bytes, mem, &count, &irqs, &report) == 0 &&
              count == 17u && irqs == 2u && report.code == AGXW_UNIFIED_WALK_OK,
          "17 memory + 2 interrupt descriptors accepted");

    /* 3rd interrupt descriptor (DCP GSIV 779) MUST be accepted. */
    wr32(list + 16, 37u);
    memset(list + bytes, 0, AGXW_UNIFIED_CM_DESCRIPTOR_BYTES);
    list[bytes + 0] = (uint8_t)AGXW_UNIFIED_CM_TYPE_INTERRUPT;
    bytes += AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
    check(agxw_unified_resource_walk_ex(list, bytes, mem, &count, &irqs, &report) == 0 &&
              count == 17u && irqs == 3u && report.code == AGXW_UNIFIED_WALK_OK,
          "17 memory + 3 interrupt descriptors accepted");

    /* 4th interrupt descriptor MUST be rejected. */
    wr32(list + 16, 38u);
    memset(list + bytes, 0, AGXW_UNIFIED_CM_DESCRIPTOR_BYTES);
    list[bytes + 0] = (uint8_t)AGXW_UNIFIED_CM_TYPE_INTERRUPT;
    bytes += AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
    check(agxw_unified_resource_walk_ex(list, bytes, mem, &count, &irqs, &report) < 0 &&
              report.code == AGXW_UNIFIED_WALK_OTHER_TYPE &&
              report.first_bad_type == AGXW_UNIFIED_CM_TYPE_INTERRUPT &&
              count == 0u && irqs == 0u,
          "4th interrupt descriptor rejected");

    /* Non-memory / non-interrupt (Port = 1) still rejected. */
    bytes = build_cm_list(list, sizeof(list), k_valid_17, 17u, 1);
    wr32(list + 16, 35u);
    memset(list + bytes, 0, AGXW_UNIFIED_CM_DESCRIPTOR_BYTES);
    list[bytes + 0] = 1u; /* CmResourceTypePort */
    bytes += AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
    check(agxw_unified_resource_walk_ex(list, bytes, mem, &count, &irqs, &report) < 0 &&
              report.code == AGXW_UNIFIED_WALK_OTHER_TYPE && report.first_bad_type == 1u,
          "CmResourceTypePort rejected");
}

int main(void)
{
    test_walk_16_and_17();
    test_unified_resources_16_and_17();
    test_walk_interrupts();
    printf("agxw-j813-resources: OK (%d checks)\n", g_checks);
    return 0;
}
