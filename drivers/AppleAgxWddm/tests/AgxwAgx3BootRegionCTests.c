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

/*
 * Failure modes for G15C (T6031 / J516c) power-loss detection & cold restart:
 *  FM-AGX-1: Warm S0ix (handoff AP/FW magic == PPL_MAGIC_27_2, TTBAT[0] intact,
 *            PMGR_GFX actual == 0xf, ASC CPU_CONTROL RUN bit set) MUST return
 *            AGXW_G17_POWER_KEPT and refuse agxw_g17_boot_run_cold().
 *  FM-AGX-2: Cold S4 loss of handoff magic, TTBAT[0] root, PMGR_GFX domain, or
 *            ASC CPU_CONTROL RUN bit MUST return the matching AGXW_G17_POWER_LOST_*
 *            without reading MMIO when memory checks already detected loss.
 *  FM-AGX-3: Power-loss detection MUST NOT dereference b->g15 (which is freed by
 *            AgxwG17HeldRelease before agxw_g17_boot_run_cold calls power_lost
 *            a second time) — derive PMGR_GFX solely from config.chip_id.
 */
struct g15_power_mock {
    uint32_t pmgr_gfx;
    uint32_t asc_ctrl;
    uint32_t mmio_reads;
};

static uint32_t g15_mock_read32(void *ctx, uint32_t win, uint32_t off)
{
    struct g15_power_mock *m = (struct g15_power_mock *)ctx;
    m->mmio_reads++;
    if (win == AGXW_G17_WINDOW_SGX && off == 0xe80110u)
        return m->pmgr_gfx;
    if (win == AGXW_G17_WINDOW_GFX && off == 0x0044u)
        return m->asc_ctrl;
    return 0u;
}

static void wr64_le(uint8_t *buf, size_t off, uint64_t v)
{
    wr32_le(buf, off, (uint32_t)v);
    wr32_le(buf, off + 4u, (uint32_t)(v >> 32));
}

static void test_g15c_power_lost(void)
{
    uint8_t *handoff = (uint8_t *)calloc(1u, 0x4000u);
    uint8_t *ttbs = (uint8_t *)calloc(1u, 0x4000u);
    struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
    struct g15_power_mock m;
    const uint64_t magic = UINT64_C(0x4b1d000000000003);
    const uint64_t lo_pa = UINT64_C(0x1002000000);
    const uint64_t up_pa = UINT64_C(0x1002004000);
    const uint64_t pa_mask = UINT64_C(0x3ffffffc000);

    CHECK(handoff != NULL && ttbs != NULL && b != NULL);
    memset(&m, 0, sizeof(m));
    m.pmgr_gfx = 0x000000ffu; /* PS_ACTUAL == 0xf */
    m.asc_ctrl = 0x00000010u; /* ASC_RUN_BIT */

    b->attempted = 1u;
    b->running = 1u;
    b->config.is_g15c = 1u;
    b->config.chip_id = 0x6031u;
    b->config.regions[AGXW_G17_REGION_HANDOFF].cpu = handoff;
    b->config.regions[AGXW_G17_REGION_HANDOFF].size = 0x4000u;
    b->config.regions[AGXW_G17_REGION_TTBS].cpu = ttbs;
    b->config.regions[AGXW_G17_REGION_TTBS].size = 0x4000u;
    b->trace.lower_root = lo_pa;
    b->trace.upper_root = up_pa;
    b->g15 = NULL; /* FM-AGX-3: must work with b->g15 == NULL! */
    b->ops.context = &m;
    b->ops.read32 = g15_mock_read32;

    /* Seed live warm-S0ix state */
    wr64_le(handoff, 0x00u, magic);
    wr64_le(handoff, 0x08u, magic);
    wr64_le(ttbs, 0x00u, (lo_pa & pa_mask) | 1u);
    wr64_le(ttbs, 0x08u, (up_pa & pa_mask) | 1u);

    /* FM-AGX-1: warm S0ix -> POWER_KEPT */
    CHECK(agxw_g17_boot_power_lost(b) == AGXW_G17_POWER_KEPT);

    /* FM-AGX-2a: handoff cleared -> POWER_LOST_HANDOFF with zero MMIO reads */
    m.mmio_reads = 0u;
    wr64_le(handoff, 0x00u, 0u);
    CHECK(agxw_g17_boot_power_lost(b) == AGXW_G17_POWER_LOST_HANDOFF);
    CHECK(m.mmio_reads == 0u);
    wr64_le(handoff, 0x00u, magic);

    /* FM-AGX-2b: TTBAT[0] cleared -> POWER_LOST_ROOT with zero MMIO reads */
    m.mmio_reads = 0u;
    wr64_le(ttbs, 0x08u, 0u);
    CHECK(agxw_g17_boot_power_lost(b) == AGXW_G17_POWER_LOST_ROOT);
    CHECK(m.mmio_reads == 0u);
    wr64_le(ttbs, 0x08u, (up_pa & pa_mask) | 1u);

    /* FM-AGX-2c: PMGR_GFX domain off -> POWER_LOST_DOMAIN without touching ASC */
    m.mmio_reads = 0u;
    m.pmgr_gfx = 0x00000000u;
    CHECK(agxw_g17_boot_power_lost(b) == AGXW_G17_POWER_LOST_DOMAIN);
    CHECK(m.mmio_reads == 1u);
    m.pmgr_gfx = 0x000000ffu;

    /* FM-AGX-2d: ASC CPU_CONTROL RUN == 0 -> POWER_LOST_CPU */
    m.mmio_reads = 0u;
    m.asc_ctrl = 0x00000000u;
    CHECK(agxw_g17_boot_power_lost(b) == AGXW_G17_POWER_LOST_CPU);
    CHECK(m.mmio_reads == 2u);

    free(b);
    free(ttbs);
    free(handoff);
}

/* ---- The firmware halts the GPU itself (agxw_g17_boot_recover) ---- */

#define RECOVERY_AT 0x340u
#define PHASE_AT (RECOVERY_AT + 0x4ae0u)

enum recovery_mode
{
    RECOVERY_WORKS,
    RECOVERY_LATE_PHASE, /* the report comes before the phase word */
    RECOVERY_NO_PHASE,   /* the report comes, the phase word never does */
    RECOVERY_NO_ANSWER,  /* the firmware never answers the go-ahead */
    RECOVERY_WRONG_ANSWER,
    RECOVERY_AGAIN,      /* a new halt right behind the reset */
};

struct recovery_harness
{
    uint8_t *priv;
    enum recovery_mode mode;
    size_t report_channel;
    uint32_t sleeps;
    uint64_t ticks;
    uint32_t callbacks;
    uint32_t phase_at_callback;
    int go_ahead_before_callback;
    uint32_t pstate; /* of the GPU: its fault registers answer while it is not 0 */
    uint32_t fault_reads;
};

#define FAULT_INFO UINT64_C(0x00000000000ba313)
#define FAULT_ADDRESS UINT64_C(0x0000000400010000)
#define BLAMED_QUEUE 12u

static uint32_t recovery_read32(void *ctx, uint32_t window, uint32_t off)
{
    if (window == AGXW_G17_WINDOW_SGX && off == 0xe01000u)
        return ((struct recovery_harness *)ctx)->pstate;
    return mock_read32(ctx, window, off);
}

static uint64_t recovery_read64(void *ctx, uint32_t window, uint32_t off)
{
    if (window == AGXW_G17_WINDOW_SGX && (off == 0xd8c0u || off == 0xd8c8u))
    {
        ((struct recovery_harness *)ctx)->fault_reads++;
        return off == 0xd8c0u ? FAULT_INFO : FAULT_ADDRESS;
    }
    return mock_read64(ctx, window, off);
}

/* One type 4 report on the first report channel. */
static void recovery_report(struct recovery_harness *h)
{
    const uint32_t producer = rd32_le(h->priv, h->report_channel + 0x60u);
    wr32_le(h->priv, h->report_channel + 0x2c0u + (size_t)producer * 0x48u, 4u);
    wr32_le(h->priv, h->report_channel + 0x2c0u + (size_t)producer * 0x48u + 12u, BLAMED_QUEUE);
    wr32_le(h->priv, h->report_channel + 0x60u, producer + 1u);
}

static uint64_t recovery_counter(void *ctx)
{
    return ((struct recovery_harness *)ctx)->ticks;
}

static void recovery_barrier(void *ctx)
{
    (void)ctx;
}

/* The firmware runs while the host sleeps. */
static void recovery_sleep(void *ctx, uint32_t us)
{
    struct recovery_harness *h = (struct recovery_harness *)ctx;
    const uint32_t phase = rd32_le(h->priv, PHASE_AT);
    h->sleeps++;
    h->ticks += (uint64_t)us * 24u;
    if (h->mode == RECOVERY_LATE_PHASE && phase == 0u && h->callbacks == 0u && h->sleeps == 3u)
        wr32_le(h->priv, PHASE_AT, 1u);
    if (phase != 2u)
        return;
    if (h->callbacks != 1u)
        h->go_ahead_before_callback = 1;
    if (h->mode == RECOVERY_NO_ANSWER)
        return;
    wr32_le(h->priv, PHASE_AT, h->mode == RECOVERY_WRONG_ANSWER ? 1u : 3u);
    if (h->mode == RECOVERY_AGAIN)
        recovery_report(h);
}

static void recovery_halted(void *ctx)
{
    struct recovery_harness *h = (struct recovery_harness *)ctx;
    h->callbacks++;
    h->phase_at_callback = rd32_le(h->priv, PHASE_AT);
}

static struct agxw_g17_boot *recovery_boot(struct recovery_harness *h, uint32_t profile,
                                           enum recovery_mode mode)
{
    struct agxw_g17_boot *b = (struct agxw_g17_boot *)calloc(1u, sizeof(*b));
    memset(h, 0, sizeof(*h));
    h->priv = (uint8_t *)calloc(1u, 0x180000u);
    h->mode = mode;
    CHECK(b != NULL && h->priv != NULL);
    h->report_channel = profile == AGXW_G17_PROFILE_25G76 ? 0xee40u : 0xf180u;
    b->profile = profile;
    b->running = 1;
    b->ticks_per_us = 24u;
    b->ops.context = h;
    b->ops.read32 = recovery_read32;
    b->ops.write32 = mock_write32;
    b->ops.read64 = recovery_read64;
    b->ops.barrier = recovery_barrier;
    b->ops.counter = recovery_counter;
    b->ops.sleep_us = recovery_sleep;
    b->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu = h->priv;
    wr32_le(h->priv, RECOVERY_AT + 0x4aa0u, 2u);
    wr32_le(h->priv, RECOVERY_AT + 0x4aa8u, 5u);
    wr32_le(h->priv, RECOVERY_AT + 0x4aacu, 0u);
    wr64_le(h->priv, RECOVERY_AT + 0x4ab0u, UINT64_C(0x1122334455667788));
    wr64_le(h->priv, RECOVERY_AT + 0x4ab8u, 2u);
    wr64_le(h->priv, RECOVERY_AT + 0x4ad0u, 7u);
    return b;
}

static void recovery_free(struct agxw_g17_boot *b, struct recovery_harness *h)
{
    free(h->priv);
    free(b);
}

/* What the log keeps of each halt. */
static void test_recovery_log(uint32_t profile)
{
    struct recovery_harness h;
    struct agxw_g17_boot *b;
    const struct agxw_g17_recovery_event *e;

    /* A wait without a halt, with the GPU on and off. */
    b = recovery_boot(&h, profile, RECOVERY_WORKS);
    CHECK(agxw_g17_boot_recovery_event(b) == NULL);
    agxw_g17_boot_recovery_no_halt(b);
    e = agxw_g17_boot_recovery_event(b);
    CHECK(e == &b->recovery_log.events[0] && e->ordinal == 1u &&
          e->kind == AGXW_G17_RECOVERY_EVENT_NO_HALT && e->blamed == AGXW_G17_RECOVERY_UNKNOWN);
    CHECK(h.fault_reads == 0u && e->pstate == 0u && e->fault_info == 0u);
    h.pstate = 0x40000004u;
    agxw_g17_boot_recovery_no_halt(b);
    e = agxw_g17_boot_recovery_event(b);
    CHECK(e->ordinal == 2u && e->pstate == h.pstate && e->fault_info == FAULT_INFO &&
          e->fault_address == FAULT_ADDRESS && h.fault_reads == 2u);
    b->powered_off = 1; /* nothing is read, and there is no recovery to describe */
    agxw_g17_boot_recovery_no_halt(b);
    CHECK(b->recovery_log.count == 2u && h.fault_reads == 2u);
    recovery_free(b, &h);

    /* The report may come before the halt is answered or after it. */
    for (uint32_t late = 0; late < 2u; late++)
    {
        b = recovery_boot(&h, profile, RECOVERY_WORKS);
        h.pstate = 4u;
        wr32_le(h.priv, PHASE_AT, 1u);
        if (late == 0u)
        {
            recovery_report(&h);
            CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
        }
        CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == 0);
        e = agxw_g17_boot_recovery_event(b);
        CHECK(e != NULL && e->kind == AGXW_G17_RECOVERY_EVENT_HALT && e->status == 0 &&
              e->generation == 7u && e->halt.slots_walked == 2u && e->halt.slot_word == 5u &&
              e->fault_info == FAULT_INFO && e->reset_us == b->recovery.reset_us);
        CHECK(e->blamed == (late == 0u ? BLAMED_QUEUE : AGXW_G17_RECOVERY_UNKNOWN));
        if (late != 0u)
        {
            recovery_report(&h);
            CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK && e->blamed == BLAMED_QUEUE);
        }
        CHECK(b->recovery_log.count == 1u && b->recovery_log.magic == AGXW_G17_RECOVERY_LOG_MAGIC &&
              b->recovery_log.size == sizeof(b->recovery_log));
        recovery_free(b, &h);
    }

    /* A handshake that does not finish says so. */
    b = recovery_boot(&h, profile, RECOVERY_NO_ANSWER);
    wr32_le(h.priv, PHASE_AT, 1u);
    CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == AGXW_G17_BOOT_ERR_TIMEOUT);
    e = agxw_g17_boot_recovery_event(b);
    CHECK(e != NULL && e->status == AGXW_G17_BOOT_ERR_TIMEOUT);
    recovery_free(b, &h);

    /* The first events stay, the others make room for the newest. */
    b = recovery_boot(&h, profile, RECOVERY_WORKS);
    for (uint32_t n = 1u; n <= 40u; n++)
    {
        uint32_t newest = 0u;
        agxw_g17_boot_recovery_no_halt(b);
        CHECK(agxw_g17_boot_recovery_event(b)->ordinal == n);
        for (uint32_t i = 0; i < AGXW_G17_RECOVERY_LOG_EVENTS; i++)
        {
            const uint32_t ordinal = b->recovery_log.events[i].ordinal;
            CHECK(i >= AGXW_G17_RECOVERY_LOG_FIRST || ordinal == (i < n ? i + 1u : 0u));
            CHECK(ordinal == 0u || ordinal <= AGXW_G17_RECOVERY_LOG_FIRST ||
                  ordinal + AGXW_G17_RECOVERY_LOG_EVENTS - AGXW_G17_RECOVERY_LOG_FIRST > n);
            newest = ordinal > newest ? ordinal : newest;
        }
        CHECK(newest == n && b->recovery_log.count == n);
    }
    recovery_free(b, &h);
}

static void test_recovery(uint32_t profile)
{
    struct recovery_harness h;
    struct agxw_g17_boot *b;

    /* Nothing halted: about a tenth of a second, and nothing is touched. */
    b = recovery_boot(&h, profile, RECOVERY_WORKS);
    CHECK(agxw_g17_boot_recoverable(b) && !agxw_g17_boot_recovery_pending(b));
    CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK);
    CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == AGXW_G17_BOOT_ERR_BUSY);
    CHECK(h.callbacks == 0u && rd32_le(h.priv, PHASE_AT) == 0u && !b->faulted);
    CHECK(h.sleeps <= 101u && b->recovery.failed == 0u);
    recovery_free(b, &h);

    for (uint32_t mode = RECOVERY_WORKS; mode <= RECOVERY_LATE_PHASE; mode++)
    {
        b = recovery_boot(&h, profile, (enum recovery_mode)mode);
        recovery_report(&h);
        if (mode == RECOVERY_WORKS)
            wr32_le(h.priv, PHASE_AT, 1u);
        /* The halt stays reported until it is answered, and is no failed boot. */
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
        CHECK(!b->faulted && b->running && agxw_g17_boot_recovery_pending(b));
        CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == 0);
        CHECK(h.callbacks == 1u && h.phase_at_callback == 1u && !h.go_ahead_before_callback);
        CHECK(rd32_le(h.priv, PHASE_AT) == 0u && !agxw_g17_boot_recovery_pending(b));
        CHECK(b->recovery.completed == 1u && b->recovery.halts == 1u && b->recovery.failed == 0u);
        CHECK(b->recovery.last.slots_walked == 2u && b->recovery.last.slot_word == 5u &&
              b->recovery.last.reason == 0u &&
              b->recovery.last.detail == UINT64_C(0x1122334455667788) &&
              b->recovery.last.slot_mask == 2u && b->recovery.generation == 7u);
        CHECK(memcmp(&b->recovery.first, &b->recovery.last, sizeof(b->recovery.first)) == 0);
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK && !b->faulted);
        recovery_free(b, &h);
    }

    /* The phase word alone is enough. Its report, when it comes, is no new halt;
     * the one after that is, and so is a halt whose predecessor never reported. */
    for (uint32_t late = 0; late < 2u; late++)
    {
        b = recovery_boot(&h, profile, RECOVERY_WORKS);
        wr32_le(h.priv, PHASE_AT, 1u);
        CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == 0 && b->recovery.completed == 1u);
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK);
        if (late != 0u)
        {
            recovery_report(&h);
            CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK && !agxw_g17_boot_recovery_pending(b));
        }
        wr32_le(h.priv, PHASE_AT, 1u);
        recovery_report(&h);
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
        h.callbacks = 0u;
        CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == 0 && b->recovery.completed == 2u);
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_OK && !b->faulted);
        recovery_free(b, &h);
    }

    /* A second halt behind the reset is the next recovery's. */
    b = recovery_boot(&h, profile, RECOVERY_AGAIN);
    recovery_report(&h);
    wr32_le(h.priv, PHASE_AT, 1u);
    CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
    CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == 0);
    CHECK(agxw_g17_boot_recovery_pending(b) && agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
    CHECK(agxw_g17_boot_reports_need_wake(b) != 0);
    recovery_free(b, &h);

    /* A handshake that does not finish is an error within its budget. */
    for (uint32_t mode = RECOVERY_NO_PHASE; mode <= RECOVERY_WRONG_ANSWER; mode++)
    {
        b = recovery_boot(&h, profile, (enum recovery_mode)mode);
        recovery_report(&h);
        if (mode != RECOVERY_NO_PHASE)
            wr32_le(h.priv, PHASE_AT, 1u);
        CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
        CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) ==
              (mode == RECOVERY_WRONG_ANSWER ? AGXW_G17_BOOT_ERR_REPORT
                                             : AGXW_G17_BOOT_ERR_TIMEOUT));
        CHECK(b->recovery.failed == 1u && b->recovery.completed == 0u);
        CHECK(agxw_g17_boot_recovery_pending(b) && h.ticks <= UINT64_C(24) * 1110000u);
        recovery_free(b, &h);
    }

    /* Not while the GPU is off, and never on a dead boot. */
    b = recovery_boot(&h, profile, RECOVERY_WORKS);
    b->powered_off = 1;
    CHECK(!agxw_g17_boot_recoverable(b));
    b->powered_off = 0;
    b->faulted = 1;
    CHECK(!agxw_g17_boot_recoverable(b));
    CHECK(agxw_g17_boot_recover(b, recovery_halted, &h) == AGXW_G17_BOOT_ERR_STATE);
    recovery_free(b, &h);
}

/* Firmware whose recovery is not ported: the report is a failure of the boot, as before. */
static void test_recovery_unsupported(uint32_t profile)
{
    struct recovery_harness h;
    struct agxw_g17_boot *b = recovery_boot(&h, profile, RECOVERY_WORKS);
    recovery_report(&h);
    CHECK(!agxw_g17_boot_recoverable(b));
    CHECK(agxw_g17_boot_poll(b) == AGXW_G17_BOOT_ERR_REPORT);
    CHECK(b->trace.status == AGXW_G17_BOOT_ERR_REPORT && b->trace.detail == 4u &&
          !agxw_g17_boot_recovery_pending(b));
    recovery_free(b, &h);
}

int main(void)
{
    test_effort_profile(AGXW_G17_PROFILE_25G76);
    test_effort_profile(AGXW_G17_PROFILE_26B123);
    test_tvb_grow_tally_profile(AGXW_G17_PROFILE_25G76);
    test_tvb_grow_tally_profile(AGXW_G17_PROFILE_26B123);
    test_g15c_power_lost();
    test_recovery(AGXW_G17_PROFILE_26B123);
    test_recovery(AGXW_G17_PROFILE_26C62);
    test_recovery(AGXW_G17_PROFILE_J704_26B123);
    test_recovery(AGXW_G17_PROFILE_J704_26C62);
    test_recovery_log(AGXW_G17_PROFILE_26B123);
    test_recovery_log(AGXW_G17_PROFILE_26C62);
    test_recovery_unsupported(AGXW_G17_PROFILE_25G76);
    puts("agxw-agx3-boot-regionc: PASS (25G76 + 26B123 effort order, power_assert_tally, G15C power_lost, "
         "GPU recovery)");
    return 0;
}
