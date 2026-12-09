/* SPDX-License-Identifier: MIT */
/*
 * Host tests for G17 Region C per-profile offsets in agxw_agx3_boot.c:
 * - effort / effort_override write locations and strict write/barrier order
 *   on both 25G76 (0xe4/0xe8) and common26/26B123 (0xe8/0xec),
 * - clamping, idempotency, and state guards,
 * - TVB-grow reply power_assert_tally increment on both 25G76 (0xe71) and
 *   common26/26B123 (0xe75).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_agx3_boot.h"

static void fail_check(const char *msg, int line)
{
    fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, line, msg);
    exit(1);
}

#define CHECK(cond)                  \
    do                               \
    {                                \
        if (!(cond))                 \
            fail_check(#cond, __LINE__); \
    } while (0)

struct barrier_snap
{
    uint32_t w_e4;
    uint32_t w_e8;
    uint32_t w_ec;
};

struct harness
{
    uint8_t *region_c;
    struct barrier_snap snaps[8];
    uint32_t barrier_count;
    uint32_t control_sends;
};

static uint32_t rd32_le(const uint8_t *buf, size_t off)
{
    return (uint32_t)buf[off] | ((uint32_t)buf[off + 1u] << 8) |
           ((uint32_t)buf[off + 2u] << 16) | ((uint32_t)buf[off + 3u] << 24);
}

static void wr32_le(uint8_t *buf, size_t off, uint32_t v)
{
    buf[off] = (uint8_t)v;
    buf[off + 1u] = (uint8_t)(v >> 8);
    buf[off + 2u] = (uint8_t)(v >> 16);
    buf[off + 3u] = (uint8_t)(v >> 24);
}

static void mock_barrier(void *ctx)
{
    struct harness *h = (struct harness *)ctx;
    if (h->region_c != NULL && h->barrier_count < 8u)
    {
        h->snaps[h->barrier_count].w_e4 = rd32_le(h->region_c, 0xe4u);
        h->snaps[h->barrier_count].w_e8 = rd32_le(h->region_c, 0xe8u);
        h->snaps[h->barrier_count].w_ec = rd32_le(h->region_c, 0xecu);
    }
    h->barrier_count++;
}

static uint32_t mock_read32(void *ctx, uint32_t window, uint32_t off)
{
    (void)ctx;
    (void)window;
    if (off == 0x8114u) /* I2A_CONTROL: EMPTY */
        return 1u << 17;
    if (off == 0x8110u) /* A2I_CONTROL: not FULL */
        return 0u;
    return 0u;
}

static void mock_write32(void *ctx, uint32_t window, uint32_t off, uint32_t v)
{
    (void)ctx;
    (void)window;
    (void)off;
    (void)v;
}

static uint64_t mock_read64(void *ctx, uint32_t window, uint32_t off)
{
    (void)ctx;
    (void)window;
    (void)off;
    return 0u;
}

static void mock_write64(void *ctx, uint32_t window, uint32_t off, uint64_t v)
{
    struct harness *h = (struct harness *)ctx;
    (void)window;
    if (off == 0x8808u && (v & 0xffu) == 0x21u)
        h->control_sends++;
}

static void test_effort_profile(uint32_t profile)
{
    static uint8_t region_c[0x4000];
    struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
    struct harness h;
    int rc;

    CHECK(b != NULL);
    memset(region_c, 0, sizeof(region_c));
    memset(&h, 0, sizeof(h));
    h.region_c = region_c;

    b->profile = profile;
    b->running = 1;
    b->current_effort = 0u;
    b->ops.context = &h;
    b->ops.barrier = mock_barrier;
    b->graph.buffers[AGXW_G17_REGION_C].cpu = region_c;

    if (profile == AGXW_G17_PROFILE_25G76)
    {
        wr32_le(region_c, 0xe4u, 0x11111111u);
        wr32_le(region_c, 0xe8u, 0x22222222u);
        wr32_le(region_c, 0xecu, 0xdeadbeefu);

        rc = agxw_g17_boot_set_effort(b, 85u);
        CHECK(rc == AGXW_G17_BOOT_OK);
        CHECK(h.barrier_count == 2u);
        /* First barrier: override at 0xe8 zeroed, effort at 0xe4 still old, 0xec untouched. */
        CHECK(h.snaps[0].w_e8 == 0u);
        CHECK(h.snaps[0].w_e4 == 0x11111111u);
        CHECK(h.snaps[0].w_ec == 0xdeadbeefu);
        /* Second barrier: effort written at 0xe4, override stays 0, 0xec untouched. */
        CHECK(h.snaps[1].w_e8 == 0u);
        CHECK(h.snaps[1].w_e4 == 85u);
        CHECK(h.snaps[1].w_ec == 0xdeadbeefu);
        CHECK(b->current_effort == 85u);
    }
    else
    {
        wr32_le(region_c, 0xe4u, 0xdeadbeefu);
        wr32_le(region_c, 0xe8u, 0x11111111u);
        wr32_le(region_c, 0xecu, 0x22222222u);

        rc = agxw_g17_boot_set_effort(b, 85u);
        CHECK(rc == AGXW_G17_BOOT_OK);
        CHECK(h.barrier_count == 2u);
        /* First barrier: override at 0xec zeroed, effort at 0xe8 still old, 0xe4 untouched. */
        CHECK(h.snaps[0].w_ec == 0u);
        CHECK(h.snaps[0].w_e8 == 0x11111111u);
        CHECK(h.snaps[0].w_e4 == 0xdeadbeefu);
        /* Second barrier: effort written at 0xe8, override stays 0, 0xe4 untouched. */
        CHECK(h.snaps[1].w_ec == 0u);
        CHECK(h.snaps[1].w_e8 == 85u);
        CHECK(h.snaps[1].w_e4 == 0xdeadbeefu);
        CHECK(b->current_effort == 85u);
    }

    /* Idempotency: same effort does zero barriers. */
    h.barrier_count = 0u;
    CHECK(agxw_g17_boot_set_effort(b, 85u) == AGXW_G17_BOOT_OK);
    CHECK(h.barrier_count == 0u);

    /* Clamping above AGXW_G17_EFFORT_MAX. */
    CHECK(agxw_g17_boot_set_effort(b, AGXW_G17_EFFORT_MAX + 50u) == AGXW_G17_BOOT_OK);
    CHECK(b->current_effort == AGXW_G17_EFFORT_MAX);
    CHECK(rd32_le(region_c, profile == AGXW_G17_PROFILE_26B123 ? 0xe8u : 0xe4u) ==
          AGXW_G17_EFFORT_MAX);

    /* State guards. */
    b->running = 0;
    CHECK(agxw_g17_boot_set_effort(b, 10u) == AGXW_G17_BOOT_ERR_STATE);
    b->running = 1;
    b->faulted = 1;
    CHECK(agxw_g17_boot_set_effort(b, 10u) == AGXW_G17_BOOT_ERR_STATE);
    b->faulted = 0;
    b->powered_off = 1;
    CHECK(agxw_g17_boot_set_effort(b, 10u) == AGXW_G17_BOOT_ERR_STATE);
    b->powered_off = 0;
    b->graph.buffers[AGXW_G17_REGION_C].cpu = NULL;
    CHECK(agxw_g17_boot_set_effort(b, 10u) == AGXW_G17_BOOT_ERR_STATE);

    free(b);
}

static void test_tvb_grow_tally_profile(uint32_t profile)
{
    uint8_t *region_c = (uint8_t *)calloc(1u, 0x4000u);
    uint8_t *shared = (uint8_t *)calloc(1u, 0x30000u);
    uint8_t *priv = (uint8_t *)calloc(1u, 0x180000u);
    struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
    struct harness h;
    const size_t status_base = (profile == AGXW_G17_PROFILE_26B123) ? 0xf180u : 0xee40u;
    const size_t cursor = status_base + 0x40u;
    const size_t records = status_base + 0x2c0u;

    CHECK(region_c != NULL && shared != NULL && priv != NULL && b != NULL);
    memset(&h, 0, sizeof(h));

    b->profile = profile;
    b->running = 1;
    b->ops.context = &h;
    b->ops.read32 = mock_read32;
    b->ops.write32 = mock_write32;
    b->ops.read64 = mock_read64;
    b->ops.write64 = mock_write64;
    b->ops.barrier = mock_barrier;
    b->graph.buffers[AGXW_G17_REGION_C].cpu = region_c;
    b->graph.buffers[AGXW_G17_SHARED_CLUSTER].cpu = shared;
    b->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu = priv;

    /* Seed distinct sentinels at 0xe71 (25G76 tally) and 0xe75 (26B123 tally). */
    wr32_le(region_c, 0xe71u, 0x10u);
    wr32_le(region_c, 0xe75u, 0x20u);

    /* Enqueue one Event::TvbGrow (type 6) on primary report channel 0. */
    wr32_le(priv, cursor, 0u);
    wr32_le(priv, cursor + 0x20u, 1u);
    wr32_le(priv, records + 0x00u, 6u);
    wr32_le(priv, records + 0x04u, 3u); /* vm_slot */
    wr32_le(priv, records + 0x08u, 7u); /* buffer_slot */

    CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK);
    CHECK(b->tvb_grow_replies == 1u);
    CHECK(h.control_sends == 1u);
    if (profile == AGXW_G17_PROFILE_25G76)
    {
        CHECK(rd32_le(region_c, 0xe71u) == 0x11u);
        CHECK(rd32_le(region_c, 0xe75u) == 0x20u);
    }
    else
    {
        CHECK(rd32_le(region_c, 0xe71u) == 0x10u);
        CHECK(rd32_le(region_c, 0xe75u) == 0x21u);
    }

    free(b);
    free(priv);
    free(shared);
    free(region_c);
}

int main(void)
{
    test_effort_profile(AGXW_G17_PROFILE_25G76);
    test_effort_profile(AGXW_G17_PROFILE_26B123);
    test_tvb_grow_tally_profile(AGXW_G17_PROFILE_25G76);
    test_tvb_grow_tally_profile(AGXW_G17_PROFILE_26B123);
    puts("agxw-agx3-boot-regionc: PASS (25G76 + 26B123 effort order & power_assert_tally)");
    return 0;
}
