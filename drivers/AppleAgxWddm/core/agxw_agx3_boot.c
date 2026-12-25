/* SPDX-License-Identifier: MIT */
/*
 * J813 G17 two-processor firmware startup. Original C written from the public
 * Linux M5 backend (e50ba38b24140fc0751b811ea093c8f843bcec76), MIT option of
 * its dual licence. Section references below are to that revision:
 *   live_boot.rs  M5Session::initialize / retire_openings / retire_idle_policy
 *   mailbox.c     ASCWrap v6 CPU control and FIFO registers
 *   rtkit.c       boot handshake and system endpoints
 *   mmu.rs        Handoff, TTBAT, PublishedRoots adoption and mirror
 *   regs.rs       get_g17_id, m5_match_pmgr_boot_control, enable_g17_gating
 *   resources.rs  control_counters, publish_idle_wake, drain_reports
 *   pmgr-pwrstate.c  power-state sequence
 */
#include "agxw_agx3_boot.h"
#include "agxw_g15_boot.h"
#include "agxw_g14_v27_2_boot.h"
#include "agxw_g18_boot.h"
#include "agxw_g16x_boot.h"
#include <string.h>

/* ---- ASCWrap v6 (mailbox.c) ---------------------------------------------- */
#define CPU_CONTROL 0x44u
#define CPU_RUN (1u << 4)
#define CPU_STOP_SECOND_CLEAR (1u << 5)
#define A2I_CONTROL 0x8110u
#define I2A_CONTROL 0x8114u
#define CONTROL_FULL (1u << 16)
#define CONTROL_EMPTY (1u << 17)
#define A2I_SEND0 0x8800u
#define A2I_SEND1 0x8808u
#define I2A_RECV0 0x8830u
#define I2A_RECV1 0x8838u
/* 1a: a full outbound FIFO, measured from the first full read; 1 ms steps. */
#define TX_BOOT_US 12000000u
#define TX_RUN_US 1500000u
#define TX_STEP_US 1000u
#define RX_RING AGXW_G17_RX_RING

/* ---- RTKit (rtkit.c) -------------------------------------------------------- */
#define EP_MGMT 0u
#define EP_CRASHLOG 1u
#define EP_SYSLOG 2u
#define EP_DEBUG 3u
#define EP_IOREPORT 4u
#define EP_COREANALYTICS 7u
#define EP_OSLOG 8u
#define EP_TRACEKIT 0xau
#define EP_INITDATA 0x20u
#define EP_CONTROL 0x21u
#define MGMT_TYPE(m) ((uint32_t)(((m) >> 52) & 0xffu))
#define MGMT_HELLO 1u
#define MGMT_HELLO_REPLY 2u
#define MGMT_STARTEP 5u
#define MGMT_IOP_PWR_ACK 7u
#define MGMT_EPMAP 8u
#define MGMT_AP_PWR 0xbu
#define RTKIT_MIN_VERSION 11u
#define RTKIT_MAX_VERSION 12u
#define POWER_ON 0x20u
#define BUFFER_REQUEST 1u
#define SYSLOG_LOG 5u
#define SYSLOG_INIT 8u
#define IOREPORT_ECHO_A 8u
#define IOREPORT_ECHO_B 0xcu
#define OSLOG_TYPE(m) ((uint32_t)((m) >> 56))
#define OSLOG_LOG 2u
#define IOVA44 ((UINT64_C(1) << 44) - 1u)
#define IOVA36 ((UINT64_C(1) << 36) - 1u)
/* 1b-1d: Linux allows 1 s each; the old 1000 counted 1 ms sleeps gave 8-24 s. */
#define RTKIT_WAIT_US 25000000u
#define RTKIT_STEP_US 1000u

/* ---- Firmware messages (fw_msg.rs, live_boot.rs) ------------------------------ */
#define INITDATA_TAG UINT64_C(0x0081000000000000)
#define INITDATA_MASK UINT64_C(0x00000fffffffffff)
#define INITDATA_PREFIX UINT64_C(0xfffff00000000000)
#define INITDATA_ACK UINT64_C(0x0009000000000000)
#define POWER_TRANSITION_END UINT64_C(0x0089000000000000)
#define IDLE_POLICY UINT64_C(0x0084000000000011)
/* 1e: initdata ACK, 10 ms steps; 1f: control counters, 1 ms steps. */
#define ACK_WAIT_US 5000000u
#define ACK_POLL_US 10000u
#define COUNTER_WAIT_US 25000000u
#define COUNTER_POLL_US 1000u

/* ---- SGX / PMGR (regs.rs, pmgr-pwrstate.c) ------------------------------------ */
#define PMGR_GPX 0xe80000u
#define PMGR_GFX 0xe80110u
#define PS_TARGET 0xfu
#define PS_ACTUAL(v) (((v) >> 4) & 0xfu)
#define PS_ACTIVE 0xfu
#define PS_PWRGATE 0x0u
#define PS_WAS_PWRGATED (1u << 8)
#define PS_WAS_CLKGATED (1u << 9)
#define PS_DEV_DISABLE (1u << 10)
#define PS_BUSY (1u << 11)
#define PS_RESET (1u << 12)
#define PS_AUTO_ENABLE (1u << 28)
/* 1g: busy-wait in 1 us stalls, read on the counter (never the OS tick). */
#define PS_WAIT_US 5000u
#define PS_STEP_US 1u
#define ID_VERSION 0xd04000u
#define ID_COUNTS_1 0xd04010u
#define CORE_MASKS 0xe01500u
#define BOOT_CONTROL 0xe90000u
#define GATING_CONTROL 0xd06030u
#define GATING_DISABLE 0x6u
#define GATING_HOLD (1u << 2)
#define KSM_HOST_TAG 0x4090u
#define KSM_HOST_DATA 0x4098u
#define KSM_VALID_LO 0x21068u
#define KSM_VALID_HI 0x21070u
#define KSM_INVAL_LO 0x21078u
#define KSM_INVAL_HI 0x21080u
#define KSM_TAG_BASE UINT64_C(0x0020080000021008)
#define KSM_ADDR_MASK UINT64_C(0x000007ffffffffe0)

/* ---- UAT (mmu.rs, pgtable.rs) ------------------------------------------------- */
#define PAGE UINT64_C(0x4000)
#define ROOT_ENTRIES 2048u
#define KERNEL_TOP_INDEX 2u
#define HANDOFF_MAGIC_AP UINT64_C(0x4b1d000000000002)
#define HANDOFF_LOCK_AP 0x10u
#define HANDOFF_LOCK_FW 0x11u
#define HANDOFF_TURN 0x14u
#define HANDOFF_CUR_SLOT 0x18u
#define HANDOFF_FLUSH 0x20u
#define HANDOFF_FLUSH_SLOTS 65u
#define HANDOFF_FLUSH_STRIDE 0x18u
#define HANDOFF_UNK3 0x640u
/* 1j: one 20 ms budget per lock attempt (the old 1,000,000 spins were 2 ms on
 * a P-core, 8-16 ms on a slow E-core); a pure spin, no stall or sleep. */
#define HANDOFF_WAIT_US 20000u
#define HANDOFF_BACKSTOP UINT64_C(100000000) /* 100 x the old spin count */
/* Iteration backstop: 100 x the iterations the deadline needs at its step. */
#define BACKSTOP(wait_us, step_us) (UINT64_C(100) * ((wait_us) / (step_us)))
/* 1h, 1i: ASC stop readback after a retained stop or a fault, 1 ms steps. */
#define STOP_WAIT_US 2500000u
#define STOP_STEP_US 1000u
#define TTBAT_SLOTS 64u
#define TTB_VALID UINT64_C(1)
#define KERNEL_ALIAS_CTX 1u
#define PHYS42 (UINT64_C(1) << 42)
#define VA40 ((UINT64_C(1) << 40) - 1u)

/* ---- Shared state (resources.rs, initdata.rs) --------------------------------- */
/* Layout class: 0 = 25G76, 1 = common26 (J813/J704/J700 26B123), 2 = M5_GRAPH 26B123 (T6050). */
static uint32_t layout_class(const struct agxw_g17_boot *b)
{
    if (agxw_g17_profile_is_m5_graph(b->profile))
        return 2u;
    if (agxw_g17_profile_is_common26(b->profile))
        return 1u;
    return 0u;
}
#define COMMON26(b) (agxw_g17_profile_is_common26((b)->profile))
#define M5_GRAPH(b) (agxw_g17_profile_is_m5_graph((b)->profile))
#define IS_26B123_FAMILY(b) (COMMON26(b) || M5_GRAPH(b))
#define HAS_FW_LOG(b)                                                                              \
    ((b)->profile == AGXW_G17_PROFILE_26B123 || (b)->profile == AGXW_G17_PROFILE_J704_26B123 ||    \
     (b)->profile == AGXW_G17_PROFILE_26C62 || (b)->profile == AGXW_G17_PROFILE_J704_26C62)

static const uint32_t counter_offsets_by_layout[3][AGXW_G17_ROLES][3] = {
    {{0x300u, 0x310u, 0x320u}, {0x1773c0u, 0x1773d0u, 0x1773e0u}}, /* 25G76 */
    {{0x300u, 0x310u, 0x320u}, {0x177700u, 0x177710u, 0x177720u}}, /* common26 */
    {{0x300u, 0x310u, 0x320u}, {0x1777c0u, 0x1777d0u, 0x1777e0u}}, /* M5_GRAPH 26B123 */
};
/* Host log buffer handed to each coprocessor on the crashlog endpoint before
 * its init (Linux MSG_LOG_BUFFER: type 9, size in 4 KiB pages at bit 44). */
#define LOG_BUFFER_TYPE UINT64_C(0x0090000000000000)
/* Lower-root pages whose tables a common26 / M5_GRAPH firmware samples only at start:
 * the boot link, the PB/UMA views, the four completion rings and the first
 * page of the canonical arena (Linux m5_lower_links). */
static const uint64_t lower_links_26b123[] = {
    UINT64_C(0x1000080000), UINT64_C(0x7201838000), UINT64_C(0x7201840000),
    UINT64_C(0x7201848000), UINT64_C(0x7201870000), UINT64_C(0x7201898000),
    UINT64_C(0x72018c0000), UINT64_C(0x8000000000),
};
static const uint64_t lower_links_m5[] = {
    UINT64_C(0x1000080000), UINT64_C(0x7001838000), UINT64_C(0x7001840000),
    UINT64_C(0x7001848000), UINT64_C(0x7001870000), UINT64_C(0x7001898000),
    UINT64_C(0x70018c0000), UINT64_C(0x8000000000),
};
#define GFX_CONSUMER 0x300u
#define GFX_PRODUCER 0x320u
static const uint32_t control_ring_by_layout[3] = {
    0x1ea80u, /* 25G76 */
    0x1fa00u, /* common26 (26B123) */
    0x2a8c0u, /* M5_GRAPH 26B123 */
};
#define CONTROL_SLOTS 256u
#define CONTROL_RECORD_SIZE 0x40u
#define IDLE_RECORD 0x1eac0u /* 25G76 shared: 0x1e5c0 + 0x4c0 + 0x40 */
#define IDLE_RECORD_SIZE CONTROL_RECORD_SIZE
#define IDLE_OPCODE 0x0au
#define TVB_GROW_REPLY_OPCODE 0x08u
/* Region C per-layout offsets: common26 (26B123) shifts every field from 0x38
 * upward by +4 bytes relative to 25G76 (Linux g17/fw/m5/power.rs EFFORT /
 * EFFORT_OVERRIDE, idle_off_us at 0x7c8, common26 power_assert_tally at 0xe75,
 * and M5_GRAPH power_assert_tally at 0x1c99). */
struct region_c_layout
{
    uint32_t max_power;
    uint32_t pstate_cap_a;
    uint32_t pstate_cap_b;
    uint32_t pstate_cap_c;
    uint32_t effort;
    uint32_t effort_override;
    uint32_t idle_off_us;
    uint32_t power_assert_tally;
};
static const struct region_c_layout region_c_layouts[3] = {
    {0x84u, 0x88u, 0x8cu, 0x98u, 0xe4u, 0xe8u, 0x7c4u, 0xe71u},  /* 25G76 */
    {0x88u, 0x8cu, 0x90u, 0x9cu, 0xe8u, 0xecu, 0x7c8u, 0xe75u},  /* common26 (26B123) */
    {0x88u, 0x8cu, 0x90u, 0x9cu, 0xe8u, 0xecu, 0x7c8u, 0x1c99u}, /* M5_GRAPH 26B123 (T6050) */
};
#define STATUS_A_GFX 0xee40u
#define REPORT_RECORD 0x48u
#define REPORT_LIMIT 128u
static const uint32_t status_a_by_layout[3][AGXW_G17_ROLES] = {
    {0xee40u, 0xc3100u}, /* 25G76 */
    {0xf180u, 0xc3440u}, /* common26 (26B123) */
    {0xf240u, 0xc3500u}, /* M5_GRAPH 26B123 */
};
static const struct
{
    uint32_t cursor, records, capacity;
} report_channels[2] = {{0x40u, 0x2c0u, 256u}, {0x240u, 0xa6ac0u, 512u}};

static void clean_poc_if(struct agxw_g17_boot *b, const void *ptr, size_t len)
{
    if (b->ops.clean_poc != NULL && ptr != NULL && len != 0u)
        b->ops.clean_poc(b->ops.context, ptr, len);
}

/* ------------------------------------------------------------------------------- */

static uint32_t ld32(const uint8_t *p, size_t off)
{
    return *(const volatile uint32_t *)(p + off);
}
static void st32(uint8_t *p, size_t off, uint32_t v)
{
    *(volatile uint32_t *)(p + off) = v;
}
static uint64_t ld64(const uint8_t *p, size_t off)
{
    return *(const volatile uint64_t *)(p + off);
}
static void st64(uint8_t *p, size_t off, uint64_t v)
{
    *(volatile uint64_t *)(p + off) = v;
}
static uint8_t ld8(const uint8_t *p, size_t off)
{
    return *(const volatile uint8_t *)(p + off);
}
static void st8(uint8_t *p, size_t off, uint8_t v)
{
    *(volatile uint8_t *)(p + off) = v;
}
static void add32_unaligned(uint8_t *p, size_t off, uint32_t delta)
{
    uint32_t v = (uint32_t)ld8(p, off) | ((uint32_t)ld8(p, off + 1u) << 8) |
                 ((uint32_t)ld8(p, off + 2u) << 16) | ((uint32_t)ld8(p, off + 3u) << 24);
    v += delta;
    st8(p, off, (uint8_t)v);
    st8(p, off + 1u, (uint8_t)(v >> 8));
    st8(p, off + 2u, (uint8_t)(v >> 16));
    st8(p, off + 3u, (uint8_t)(v >> 24));
}

/* Every register, mailbox and TLB access of this file goes through these:
 * once the GPU is off (powered_off) none reaches the hardware, a read of an
 * unpowered block being its own system stop; each refused one is counted. */
static int hw_off(struct agxw_g17_boot *b)
{
    if (!b->powered_off)
        return 0;
    if (b->refused_after_off != UINT32_MAX)
        b->refused_after_off++;
    return 1;
}
static uint32_t hw_read32(struct agxw_g17_boot *b, uint32_t window, uint32_t off)
{
    return hw_off(b) ? 0xffffffffu : b->ops.read32(b->ops.context, window, off);
}
static void hw_write32(struct agxw_g17_boot *b, uint32_t window, uint32_t off, uint32_t v)
{
    if (!hw_off(b))
        b->ops.write32(b->ops.context, window, off, v);
}
static uint64_t hw_read64(struct agxw_g17_boot *b, uint32_t window, uint32_t off)
{
    return hw_off(b) ? UINT64_MAX : b->ops.read64(b->ops.context, window, off);
}
static void hw_write64(struct agxw_g17_boot *b, uint32_t window, uint32_t off, uint64_t v)
{
    if (!hw_off(b))
        b->ops.write64(b->ops.context, window, off, v);
}
static void hw_tlbi(struct agxw_g17_boot *b)
{
    if (!hw_off(b))
        b->ops.tlbi_all(b->ops.context);
}
static void hw_tlbi_asid(struct agxw_g17_boot *b, uint32_t asid)
{
    if (hw_off(b))
        return;
    if (b->ops.tlbi_asid != NULL)
        b->ops.tlbi_asid(b->ops.context, asid);
    else
        b->ops.tlbi_all(b->ops.context);
}

static uint32_t sgx_read(struct agxw_g17_boot *b, uint32_t off)
{
    return hw_read32(b, AGXW_G17_WINDOW_SGX, off);
}
static void sgx_write(struct agxw_g17_boot *b, uint32_t off, uint32_t v)
{
    hw_write32(b, AGXW_G17_WINDOW_SGX, off, v);
}
static void barrier(struct agxw_g17_boot *b)
{
    b->ops.barrier(b->ops.context);
}

static void enter(struct agxw_g17_boot *b, enum agxw_g17_stage stage)
{
    b->trace.stage = (uint32_t)stage;
}
static int fail(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    if (b->trace.failed_stage == 0u)
    {
        b->trace.failed_stage = b->trace.stage;
        b->trace.status = status;
        b->trace.detail = detail;
    }
    return status;
}

/* ---- Measured waits (waits design 1a-1j) --------------------------------------------- */

/* ops.counter, or a frozen clock when a caller's ops have none (the backstop
 * then bounds the wait). */
static uint64_t ticks(const struct agxw_g17_boot *b)
{
    return b->ops.counter != NULL ? b->ops.counter(b->ops.context) : 0u;
}

/* Microseconds since `start` at the admitted rate; a counter that went
 * backwards, or no admitted rate, counts as no time. */
static uint32_t wait_elapsed_us(const struct agxw_g17_boot *b, uint64_t start)
{
    uint64_t now = ticks(b), us;
    if (now <= start || b->ticks_per_us == 0u)
        return 0;
    us = (now - start) / b->ticks_per_us;
    return us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
}

/* Checked only after the iteration's poll and condition test. 0: keep
 * waiting, 1: the deadline passed, 2: the iteration backstop was reached. */
static int wait_expired(struct agxw_g17_boot *b, uint64_t start, uint32_t deadline_us,
                        uint64_t iterations, uint64_t backstop)
{
    uint64_t now = ticks(b);
    /* One failed condition test of the current wait (waits never nest). */
    b->wait_polls++;
    /* No admitted rate: the deadline is 0 ticks, so it expires (fail closed). */
    if (now > start && now - start >= (uint64_t)deadline_us * b->ticks_per_us)
        return 1;
    return iterations >= backstop ? 2 : 0;
}

/* AgxwWaits: the last wait of the class and the most polls; resets the count. */
static void wait_record(struct agxw_g17_boot *b, uint32_t cls, uint32_t us, uint32_t end)
{
    struct agxw_g17_waits_record *r = &b->waits;
    uint32_t polls = b->wait_polls + (end == AGXW_G17_WAIT_END_CONDITION ? 1u : 0u);

    if (r->magic == 0u)
    {
        r->magic = AGXW_G17_WAITS_MAGIC;
        r->version = AGXW_G17_WAITS_VERSION;
        r->bytes = (uint32_t)sizeof(*r);
        r->slots = AGXW_G17_WAIT_SLOTS;
    }
    if (cls < AGXW_G17_WAIT_SLOTS)
    {
        r->last_us[cls] = us;
        r->last_polls[cls] = polls;
        r->last_end[cls] = end;
        if (polls > r->max_polls[cls])
            r->max_polls[cls] = polls;
    }
    b->wait_polls = 0;
}

static void wait_done(struct agxw_g17_boot *b, uint32_t cls, uint64_t start)
{
    struct agxw_g17_wait_record *w = &b->trace.waits;
    uint32_t us = wait_elapsed_us(b, start);
    wait_record(b, cls, us, AGXW_G17_WAIT_END_CONDITION);
    if (us > w->max_us[cls])
        w->max_us[cls] = us;
    if (w->waits[cls] != UINT32_MAX)
        w->waits[cls]++;
}

/* Records the expiry and returns the detail to report: the old detail at the
 * deadline, the backstop form when the counter did not advance. */
static uint64_t wait_timeout(struct agxw_g17_boot *b, uint32_t cls, uint64_t start, int why,
                             uint64_t detail)
{
    struct agxw_g17_wait_record *w = &b->trace.waits;
    w->timeout_us[cls] = wait_elapsed_us(b, start);
    wait_record(b, cls, w->timeout_us[cls], why == 2 ? AGXW_G17_WAIT_END_BACKSTOP : AGXW_G17_WAIT_END_DEADLINE);
    if (w->timeouts[cls] != UINT32_MAX)
        w->timeouts[cls]++;
    if (why == 2)
    {
        if (w->backstops[cls] != UINT32_MAX)
            w->backstops[cls]++;
        return AGXW_G17_WAIT_BACKSTOP(cls, detail);
    }
    return detail;
}

/* ---- Mailbox --------------------------------------------------------------------- */

static void rx_fill(struct agxw_g17_boot *b, uint32_t role)
{
    struct agxw_g17_rx_ring *ring = &b->roles[role].rx;
    uint32_t window = b->roles[role].window;

    if (b->powered_off)
        return;

    if (b->ops.rx_pop != NULL)
    {
        uint64_t low = 0, high = 0;
        while (ring->count < RX_RING &&
               b->ops.rx_pop(b->ops.context, role, &low, &high) != 0)
        {
            uint32_t slot = (ring->head + ring->count) % RX_RING;
            ring->payload[slot] = low;
            ring->endpoint[slot] = (uint8_t)(high & 0xffu);
            if ((high & UINT64_C(0xffffff00)) != 0u)
            {
                b->trace.role[role].unexpected++;
                b->trace.role[role].last_unexpected = high;
                b->trace.role[role].last_unexpected_endpoint = 0xffffffffu;
            }
            ring->count++;
        }
        barrier(b); /* dma_rmb before any consumer reads shared memory */
        return;
    }

    while (ring->count < RX_RING &&
           (hw_read32(b, window, I2A_CONTROL) & CONTROL_EMPTY) == 0u)
    {
        uint32_t slot = (ring->head + ring->count) % RX_RING;
        uint64_t low = hw_read64(b, window, I2A_RECV0);
        uint64_t high = hw_read64(b, window, I2A_RECV1);
        ring->payload[slot] = low;
        ring->endpoint[slot] = (uint8_t)(high & 0xffu);
        if ((high & UINT64_C(0xffffff00)) != 0u)
        {
            b->trace.role[role].unexpected++;
            b->trace.role[role].last_unexpected = high;
            b->trace.role[role].last_unexpected_endpoint = 0xffffffffu;
        }
        ring->count++;
    }
    barrier(b); /* dma_rmb before any consumer reads shared memory */
}

static void rx_fill_started(struct agxw_g17_boot *b)
{
    for (uint32_t r = 0; r < AGXW_G17_ROLES; r++)
        if (b->roles[r].cpu_started)
            rx_fill(b, r);
}

static int send(struct agxw_g17_boot *b, uint32_t role, uint8_t endpoint, uint64_t payload)
{
    uint32_t window = b->roles[role].window;
    /* 1a: 12 s while booting; 1.5 s once running (the submit DDI's TDR). */
    const uint32_t cls = b->running ? AGXW_G17_WAIT_TX_RUN : AGXW_G17_WAIT_TX_BOOT;
    const uint32_t deadline = b->running ? TX_RUN_US : TX_BOOT_US;
    uint64_t start = 0, waited = 0;
    int why;

    if (b->powered_off)
        return AGXW_G17_BOOT_ERR_STATE; /* no mailbox traffic after the GPU off */

    while (hw_read32(b, window, A2I_CONTROL) & CONTROL_FULL)
    {
        if (waited == 0u)
            start = ticks(b);
        else if ((why = wait_expired(b, start, deadline, waited, BACKSTOP(deadline, TX_STEP_US))) != 0)
            return fail(b, AGXW_G17_BOOT_ERR_TRANSPORT,
                        wait_timeout(b, cls, start, why,
                                     ((uint64_t)role << 56) | ((uint64_t)endpoint << 48) | 0xF011u));
        waited++;
        /* Never let a full outbound FIFO block inbound traffic. */
        rx_fill_started(b);
        b->ops.sleep_us(b->ops.context, TX_STEP_US);
    }
    if (waited != 0u)
        wait_done(b, cls, start);
    barrier(b); /* dma_wmb: shared memory visible before the doorbell */
    hw_write64(b, window, A2I_SEND0, payload);
    hw_write64(b, window, A2I_SEND1, (uint64_t)endpoint);
    b->trace.role[role].sent++;
    return 0;
}

/* ---- RTKit client ------------------------------------------------------------------ */

static void unexpected(struct agxw_g17_boot *b, uint32_t role, uint8_t ep, uint64_t m)
{
    b->trace.role[role].unexpected++;
    b->trace.role[role].last_unexpected = m;
    b->trace.role[role].last_unexpected_endpoint = ep;
}

/* rtkit.c apple_rtkit_is_running: not crashed, IOP and AP power both ON. */
static int role_running(const struct agxw_g17_boot *b, uint32_t role)
{
    const struct agxw_g17_role *r = &b->roles[role];
    const struct agxw_g17_role_trace *t = &b->trace.role[role];
    return !r->crashed && r->epmap_done && r->iop_ack && r->ap_ack &&
           (t->iop_power & 0xffu) == POWER_ON && (t->ap_power & 0xffu) == POWER_ON;
}

static int start_endpoint(struct agxw_g17_boot *b, uint32_t role, uint8_t ep)
{
    b->trace.role[role].started_system_endpoints |= ep < 32u ? (UINT32_C(1) << ep) : 0u;
    return send(b, role, EP_MGMT, UINT64_C(0x0050000000000000) | ((uint64_t)ep << 32) | 2u);
}

static int buffer_request(struct agxw_g17_boot *b, uint32_t role, uint8_t ep, uint64_t m,
                          struct agxw_g17_buffer_state *state)
{
    struct agxw_g17_role_trace *t = &b->trace.role[role];
    uint64_t size, iova, physical = 0, reply;

    if (ep == EP_OSLOG)
    {
        size = (m >> 36) & UINT64_C(0xfffff);
        iova = (m & IOVA36) << 12;
    }
    else
    {
        size = ((m >> 44) & 0xffu) << 12;
        iova = m & IOVA44;
    }
    t->last_dma_request = m;
    if (size == 0u)
    {
        t->refused_requests++; /* rtkit.c: EINVAL, no reply */
        return 0;
    }
    if (state != NULL && state->set)
    {
        if (state->request != m)
        {
            t->refused_requests++; /* changed geometry: EBUSY, no reply */
            return 0;
        }
        physical = state->physical; /* identical repeat: resend the reply */
    }
    else
    {
        if (iova != 0u || state == NULL)
        {
            t->refused_requests++; /* no shmem_setup: EINVAL, no reply */
            return 0;
        }
        if (b->ops.alloc_dma == NULL ||
            b->ops.alloc_dma(b->ops.context, role, ep, size, &physical) != 0 ||
            physical == 0u || (physical & 0xfffu) != 0u || physical > IOVA44 ||
            (ep == EP_OSLOG && (physical >> 12) > IOVA36))
            return fail(b, AGXW_G17_BOOT_ERR_DMA, ((uint64_t)ep << 56) | size);
        state->request = m;
        state->physical = physical;
        state->size = size;
        state->set = 1;
        t->dma_requests++;
        t->last_dma_physical = physical;
    }
    if (ep == EP_OSLOG)
        reply = (UINT64_C(1) << 56) | (size << 36) | (physical >> 12);
    else
        reply = ((uint64_t)BUFFER_REQUEST << 52) | ((size >> 12) << 44) | physical;
    return send(b, role, ep, reply);
}

static int handle_mgmt(struct agxw_g17_boot *b, uint32_t role, uint64_t m)
{
    struct agxw_g17_role *r = &b->roles[role];
    struct agxw_g17_role_trace *t = &b->trace.role[role];
    int status;

    switch (MGMT_TYPE(m))
    {
    case MGMT_HELLO:
    {
        uint32_t minver = (uint32_t)(m & 0xffffu);
        uint32_t maxver = (uint32_t)((m >> 16) & 0xffffu);
        uint32_t v = maxver < RTKIT_MAX_VERSION ? maxver : RTKIT_MAX_VERSION;
        t->hello = m;
        if (minver > RTKIT_MAX_VERSION || maxver < RTKIT_MIN_VERSION)
            return fail(b, AGXW_G17_BOOT_ERR_PROTOCOL, m);
        t->version = v;
        r->hello_done = 1;
        return send(b, role, EP_MGMT,
                    ((uint64_t)MGMT_HELLO_REPLY << 52) | ((uint64_t)v << 16) | v);
    }
    case MGMT_EPMAP:
    {
        uint32_t bitmap = (uint32_t)m;
        uint32_t base = (uint32_t)((m >> 32) & 7u);
        int last = (m & (UINT64_C(1) << 51)) != 0u;
        t->epmap_messages++;
        r->endpoints[base] |= bitmap;
        t->endpoint_bitmap[base] = r->endpoints[base];
        status = send(b, role, EP_MGMT,
                      UINT64_C(0x0080000000000000) | ((uint64_t)base << 32) |
                          (last ? (UINT64_C(1) << 51) : UINT64_C(1)));
        if (status || !last)
            return status;
        /* rtkit.c: start discovered system endpoints in ascending order. */
        for (uint8_t ep = 1; ep < 0x20u; ep++)
        {
            if ((r->endpoints[0] & (UINT32_C(1) << ep)) == 0u || ep == EP_COREANALYTICS)
                continue;
            if (ep == EP_CRASHLOG || ep == EP_SYSLOG || ep == EP_DEBUG ||
                ep == EP_IOREPORT || ep == EP_OSLOG || ep == EP_TRACEKIT)
            {
                if ((status = start_endpoint(b, role, ep)) != 0)
                    return status;
            }
            else
            {
                unexpected(b, role, ep, m); /* unknown system EP: warn only */
            }
        }
        r->epmap_done = 1;
        return 0;
    }
    case MGMT_IOP_PWR_ACK:
        r->iop_ack = 1;
        t->iop_power = (uint32_t)(m & 0xffffu);
        return 0;
    case MGMT_AP_PWR:
        r->ap_ack = 1;
        t->ap_power = (uint32_t)(m & 0xffffu);
        return 0;
    default:
        unexpected(b, role, EP_MGMT, m);
        return 0;
    }
}

static int handle(struct agxw_g17_boot *b, uint32_t role, uint8_t ep, uint64_t m)
{
    struct agxw_g17_role *r = &b->roles[role];
    struct agxw_g17_role_trace *t = &b->trace.role[role];

    t->received++;
    if (ep >= EP_INITDATA)
    {
        if (ep == EP_INITDATA && m == INITDATA_ACK)
        {
            r->acked = 1;
            t->initdata_acked = 1;
            return 0;
        }
        if (t->app_count < AGXW_G17_TRACE_APP_MESSAGES)
        {
            t->app[t->app_count] = m;
            t->app_endpoint[t->app_count] = ep;
        }
        t->app_count++;
        return 0;
    }
    switch (ep)
    {
    case EP_MGMT:
        return handle_mgmt(b, role, m);
    case EP_CRASHLOG:
        if (MGMT_TYPE(m) != BUFFER_REQUEST)
        {
            unexpected(b, role, ep, m);
            return 0;
        }
        if (r->crashlog_set)
        {
            /* rtkit.c: a second request on a set firmware-owned buffer is the
             * crash notification. */
            r->crashed = 1;
            t->crashed = 1;
            return fail(b, AGXW_G17_BOOT_ERR_CRASHED, ((uint64_t)role << 63) | (m & IOVA44));
        }
        if ((m & IOVA44) == 0u)
        {
            struct agxw_g17_buffer_state crash = {0};
            r->crashlog_set = 1;
            return buffer_request(b, role, ep, m, &crash);
        }
        /* Firmware-owned crash log: echo the request unchanged. */
        r->crashlog_set = 1;
        t->crashlog_request = m;
        /* 25G76 names DATA + 0xa0000 in full (measured on J813: 0x1000252c000);
         * the view Linux maps is that address truncated to 40 bits. */
        t->crashlog_matches_view =
            ((m & IOVA44) & VA40) == b->trace.crash_view_va[role] ? 1u : 0u;
        return send(b, role, ep, m);
    case EP_SYSLOG:
        if (MGMT_TYPE(m) == BUFFER_REQUEST)
            return buffer_request(b, role, ep, m, &r->syslog);
        if (MGMT_TYPE(m) == SYSLOG_LOG)
        {
            t->syslog_logs++;
            return send(b, role, ep, m);
        }
        if (MGMT_TYPE(m) != SYSLOG_INIT)
            unexpected(b, role, ep, m);
        return 0;
    case EP_IOREPORT:
        if (MGMT_TYPE(m) == BUFFER_REQUEST)
            return buffer_request(b, role, ep, m, &r->ioreport);
        if (MGMT_TYPE(m) == IOREPORT_ECHO_A || MGMT_TYPE(m) == IOREPORT_ECHO_B)
            return send(b, role, ep, m);
        unexpected(b, role, ep, m);
        return 0;
    case EP_OSLOG:
        if (OSLOG_TYPE(m) == BUFFER_REQUEST)
            return buffer_request(b, role, ep, m, &r->oslog);
        if (OSLOG_TYPE(m) == OSLOG_LOG)
        {
            t->oslog_logs++; /* T8142: not acknowledged */
            return 0;
        }
        if (OSLOG_TYPE(m) < 3u || OSLOG_TYPE(m) > 5u)
            unexpected(b, role, ep, m);
        return 0;
    case EP_DEBUG:
    case EP_TRACEKIT:
        return 0;
    default:
        unexpected(b, role, ep, m);
        return 0;
    }
}

/* Service every started role: fill from hardware, then handle in order. */
static int service(struct agxw_g17_boot *b)
{
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++)
    {
        struct agxw_g17_rx_ring *ring = &b->roles[role].rx;
        if (!b->roles[role].cpu_started)
            continue;
        rx_fill(b, role);
        while (ring->count)
        {
            uint64_t m = ring->payload[ring->head];
            uint8_t ep = ring->endpoint[ring->head];
            int status;
            ring->head = (ring->head + 1u) % RX_RING;
            ring->count--;
            status = handle(b, role, ep, m);
            if (status)
                return status;
            if (ring->count == 0u)
                rx_fill(b, role);
        }
    }
    return 0;
}

static int any_crashed(const struct agxw_g17_boot *b)
{
    return b->roles[0].crashed || b->roles[1].crashed;
}

/* rtkit.c apple_rtkit_boot_common: EPMAP, IOP power ACK, AP ON. Linux allows
 * 1 s each; here 25 s each on the counter (waits design 1b-1d). */
static int rtkit_boot(struct agxw_g17_boot *b, uint32_t role)
{
    struct agxw_g17_role *r = &b->roles[role];
    const uint64_t backstop = BACKSTOP(RTKIT_WAIT_US, RTKIT_STEP_US);
    uint64_t start, i;
    int status, why;

    start = ticks(b);
    for (i = 0; !r->epmap_done; i++)
    {
        if ((status = service(b)) != 0)
            return status;
        if (r->epmap_done)
            break;
        if ((why = wait_expired(b, start, RTKIT_WAIT_US, i, backstop)) != 0)
            return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT,
                        wait_timeout(b, AGXW_G17_WAIT_EPMAP, start, why,
                                     ((uint64_t)r->hello_done << 8) |
                                         b->trace.role[role].epmap_messages));
        b->ops.sleep_us(b->ops.context, RTKIT_STEP_US);
    }
    wait_done(b, AGXW_G17_WAIT_EPMAP, start);
    start = ticks(b);
    for (i = 0; !r->iop_ack; i++)
    {
        if ((status = service(b)) != 0)
            return status;
        if (r->iop_ack)
            break;
        if ((why = wait_expired(b, start, RTKIT_WAIT_US, i, backstop)) != 0)
            return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT,
                        wait_timeout(b, AGXW_G17_WAIT_IOP, start, why, 0x7u));
        b->ops.sleep_us(b->ops.context, RTKIT_STEP_US);
    }
    wait_done(b, AGXW_G17_WAIT_IOP, start);
    r->ap_ack = 0;
    if ((status = send(b, role, EP_MGMT, ((uint64_t)MGMT_AP_PWR << 52) | POWER_ON)) != 0)
        return status;
    start = ticks(b);
    for (i = 0; !r->ap_ack; i++)
    {
        if ((status = service(b)) != 0)
            return status;
        if (r->ap_ack)
            break;
        if ((why = wait_expired(b, start, RTKIT_WAIT_US, i, backstop)) != 0)
            return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT,
                        wait_timeout(b, AGXW_G17_WAIT_AP, start, why, 0xbu));
        b->ops.sleep_us(b->ops.context, RTKIT_STEP_US);
    }
    wait_done(b, AGXW_G17_WAIT_AP, start);
    if ((b->trace.role[role].ap_power & 0xffu) != POWER_ON)
        return fail(b, AGXW_G17_BOOT_ERR_PROTOCOL, b->trace.role[role].ap_power);
    return 0;
}

/* ---- CPU control (mailbox.c) ------------------------------------------------------- */

static void cpu_start(struct agxw_g17_boot *b, uint32_t role)
{
    uint32_t w = b->roles[role].window;
    uint32_t v = hw_read32(b, w, CPU_CONTROL);
    hw_write32(b, w, CPU_CONTROL, v | CPU_RUN);
    b->roles[role].cpu_started = 1;
    b->trace.cpu_started_mask |= 1u << role;
}

/* Reverse of the measured start: GFX, then GFX1. Not a quiescence proof. */
static void cpu_stop_all(struct agxw_g17_boot *b)
{
    if (b->powered_off)
        return; /* the domains are off: nothing to stop, nothing to touch */
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++)
    {
        uint32_t w = b->roles[role].window, v;
        if (!b->roles[role].cpu_started)
            continue;
        v = hw_read32(b, w, CPU_CONTROL);
        hw_write32(b, w, CPU_CONTROL, v & ~CPU_RUN);
        v = hw_read32(b, w, CPU_CONTROL);
        hw_write32(b, w, CPU_CONTROL, v & ~CPU_STOP_SECOND_CLEAR);
        b->trace.cpu_stop_requested_mask |= 1u << role;
    }
}

/* ---- Admission, power and identity ---------------------------------------------------- */

static int region_overlap(const struct agxw_g17_memory_region *a,
                          const struct agxw_g17_memory_region *c)
{
    return a->physical < c->physical + c->size && c->physical < a->physical + a->size;
}

static int admit(struct agxw_g17_boot *b)
{
    const struct agxw_g17_memory_region *g = b->config.regions;
    uint64_t minimum[AGXW_G17_REGIONS] = {
        AGXW_G17_HANDOFF_MIN, AGXW_G17_TTBS_MIN, AGXW_G17_PAGETABLES_MIN, PAGE,
        AGXW_G17_DATA_SIZE_GFX, AGXW_G17_DATA_SIZE_GFX1};

    /* Select board / firmware layout profile from config flags and DATA sizes.
     * J813 keeps exact 25G76 / 26B123 / 26C62 DATA size gating; J700 (T8140 G17P),
     * J704 (T8142 13-OPP), and T6050 (M5 Pro/Max/Ultra M5_GRAPH) admit their
     * 26B123 (27.2) and 26C62 (27.3) layouts. */
    b->profile = AGXW_G17_PROFILE_25G76;
    if (b->config.g17p_regs != 0u)
    {
        int is_27_3 = (b->config.fw_v27_3 != 0u) ||
                      (g[AGXW_G17_REGION_DATA_GFX].size == AGXW_G17_DATA_SIZE_J700_GFX_26C62);
        b->profile = is_27_3 ? AGXW_G17_PROFILE_J700_26C62 : AGXW_G17_PROFILE_J700_26B123;
        if (g[AGXW_G17_REGION_DATA_GFX].size >= PAGE &&
            g[AGXW_G17_REGION_DATA_GFX1].size >= PAGE)
        {
            minimum[AGXW_G17_REGION_DATA_GFX] = g[AGXW_G17_REGION_DATA_GFX].size;
            minimum[AGXW_G17_REGION_DATA_GFX1] = g[AGXW_G17_REGION_DATA_GFX1].size;
        }
    }
    else if (b->config.m5_graph != 0u)
    {
        int is_27_3 = b->config.fw_v27_3 != 0u;
        if (b->config.chip_variant == 'D' || b->config.chip_variant == 6u)
            b->profile = is_27_3 ? AGXW_G17_PROFILE_J775D_26C62 : AGXW_G17_PROFILE_J775D_26B123;
        else if (b->config.chip_variant == 'C' || b->config.chip_variant == 4u)
            b->profile = is_27_3 ? AGXW_G17_PROFILE_J716C_26C62 : AGXW_G17_PROFILE_J716C_26B123;
        else
            b->profile = is_27_3 ? AGXW_G17_PROFILE_J714_26C62 : AGXW_G17_PROFILE_J714_26B123;
        if (g[AGXW_G17_REGION_DATA_GFX].size >= PAGE &&
            g[AGXW_G17_REGION_DATA_GFX1].size >= PAGE)
        {
            minimum[AGXW_G17_REGION_DATA_GFX] = g[AGXW_G17_REGION_DATA_GFX].size;
            minimum[AGXW_G17_REGION_DATA_GFX1] = g[AGXW_G17_REGION_DATA_GFX1].size;
        }
    }
    else if (g[AGXW_G17_REGION_DATA_GFX].size == AGXW_G17_DATA_SIZE_GFX_26C62 &&
             g[AGXW_G17_REGION_DATA_GFX1].size == AGXW_G17_DATA_SIZE_GFX1_26C62)
    {
        b->profile = b->config.board_j704 != 0u ? AGXW_G17_PROFILE_J704_26C62
                                                : AGXW_G17_PROFILE_26C62;
        minimum[AGXW_G17_REGION_DATA_GFX] = AGXW_G17_DATA_SIZE_GFX_26C62;
        minimum[AGXW_G17_REGION_DATA_GFX1] = AGXW_G17_DATA_SIZE_GFX1_26C62;
    }
    else if (g[AGXW_G17_REGION_DATA_GFX].size == AGXW_G17_DATA_SIZE_GFX_26B123 &&
             g[AGXW_G17_REGION_DATA_GFX1].size == AGXW_G17_DATA_SIZE_GFX1_26B123)
    {
        b->profile = b->config.board_j704 != 0u
                         ? (b->config.fw_v27_3 != 0u ? AGXW_G17_PROFILE_J704_26C62
                                                     : AGXW_G17_PROFILE_J704_26B123)
                         : (b->config.fw_v27_3 != 0u ? AGXW_G17_PROFILE_26C62
                                                     : AGXW_G17_PROFILE_26B123);
        minimum[AGXW_G17_REGION_DATA_GFX] = AGXW_G17_DATA_SIZE_GFX_26B123;
        minimum[AGXW_G17_REGION_DATA_GFX1] = AGXW_G17_DATA_SIZE_GFX1_26B123;
    }

    /* COUNTER-RATE-FAILURES.md: the wait rate comes from the platform. A whole
     * number of ticks per microsecond, 1 to 1000 (24 MHz and 1 GHz alike), and
     * ops.counter measured within the tolerance of it; refused otherwise with
     * the figures in the detail and the clock record. */
    {
        const uint64_t hz = b->config.counter_hz, qhz = b->config.qpc_hz;
        struct agxw_g17_clock_record *c = &b->clock;
        uint64_t measured = 0, best_error = UINT64_MAX;

        memset(c, 0, sizeof(*c));
        c->magic = AGXW_G17_CLOCK_MAGIC;
        c->version = AGXW_G17_CLOCK_VERSION;
        c->bytes = (uint32_t)sizeof(*c);
        c->counter_hz = hz;
        c->qpc_hz = qhz;
        c->best_window = UINT32_MAX;
        memcpy(c->windows, b->config.counter_windows, sizeof(c->windows));
        b->ticks_per_us = 0;
        /* Each window's rate from deltas only, dividing first (no product of
         * an absolute counter value); the window closest to the reported rate. */
        for (uint32_t w = 0; w < AGXW_G17_CLOCK_WINDOWS; w++)
        {
            const uint64_t ct = c->windows[w].counter_ticks, qt = c->windows[w].qpc_ticks;
            uint64_t rate, error;
            if (ct == 0u || qt == 0u || qhz == 0u || qt > UINT64_MAX / qhz ||
                ct / qt > UINT64_MAX / qhz)
                continue;
            rate = ct / qt * qhz + ct % qt * qhz / qt;
            error = rate > hz ? rate - hz : hz - rate;
            if (error < best_error)
            {
                best_error = error;
                measured = rate;
                c->best_window = w;
            }
        }
        c->measured_hz = measured;
        if (hz == 0u || hz % 1000000u != 0u ||
            hz / 1000000u > AGXW_G17_COUNTER_MAX_TICKS_PER_US)
        {
            c->check = AGXW_G17_CLOCK_UNSUPPORTED;
            return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT,
                        UINT64_C(0xC0F0000000000000) | (hz & 0xffffffffu));
        }
        if (measured == 0u)
        {
            c->check = AGXW_G17_CLOCK_NOT_MEASURED;
            return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT,
                        UINT64_C(0xC0F2000000000000) | (hz & 0xffffffffu));
        }
        if (measured < hz / 2u || measured > hz * 2u)
        {
            c->check = AGXW_G17_CLOCK_MISMATCH;
            return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT,
                        UINT64_C(0xC0F1000000000000) | ((hz / 1000000u) << 32) |
                            ((measured / 1000u) & 0xffffffffu));
        }
        c->check = AGXW_G17_CLOCK_OK;
        c->ticks_per_us = (uint32_t)(hz / 1000000u);
        b->ticks_per_us = c->ticks_per_us;
    }
    for (uint32_t i = 0; i < AGXW_G17_REGIONS; i++)
    {
        int needs_cpu = i < AGXW_G17_REGION_DATA_GFX;
        int aligned = i >= AGXW_G17_REGION_PAGETABLES;
        if (g[i].size < minimum[i] || g[i].physical == 0u || g[i].physical >= PHYS42 ||
            g[i].size > PHYS42 - g[i].physical || (needs_cpu && g[i].cpu == NULL) ||
            (aligned && ((g[i].physical | g[i].size) & (PAGE - 1u))))
            return fail(b, AGXW_G17_BOOT_ERR_REGION, ((uint64_t)i << 56) | g[i].size);
        if (i >= AGXW_G17_REGION_DATA_GFX && g[i].size != minimum[i])
            return fail(b, AGXW_G17_BOOT_ERR_REGION, ((uint64_t)i << 56) | g[i].size);
        for (uint32_t j = 0; j < i; j++)
            if (region_overlap(&g[i], &g[j]))
                return fail(b, AGXW_G17_BOOT_ERR_REGION, ((uint64_t)i << 56) | (j << 8) | 0xEEu);
    }
    if ((b->config.lower_root.physical_address & (PAGE - 1u)) ||
        b->config.lower_root.physical_address == 0u ||
        b->config.lower_root.physical_address >= PHYS42 ||
        b->config.lower_root.cpu_cookie == 0u)
        return fail(b, AGXW_G17_BOOT_ERR_REGION, 0x10u);
    {
        const uint8_t *root = (const uint8_t *)(uintptr_t)b->config.lower_root.cpu_cookie;
        for (uint32_t i = 0; i < ROOT_ENTRIES; i++)
            if (ld64(root, (size_t)i * 8u) != 0u)
                return fail(b, AGXW_G17_BOOT_ERR_REGION, 0x11u);
    }
    if (b->config.trace_flags & ~AGXW_G17_TRACE_ALLOWED)
        return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT, b->config.trace_flags);
    if (b->config.perf_policy > AGXW_G17_PERF_NO_BOOST)
        return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT, 0x9e70000u | b->config.perf_policy);
    return 0;
}

static int power_domain(struct agxw_g17_boot *b, uint32_t index, uint32_t offset)
{
    uint32_t v = sgx_read(b, offset), reg;
    b->trace.power_before[index] = v;
    if (PS_ACTUAL(v) == PS_ACTIVE)
    {
        /* pmgr probe: update_bits(FLAGS | AUTO_ENABLE, AUTO_ENABLE). */
        sgx_write(b, offset, (v & ~(PS_WAS_PWRGATED | PS_WAS_CLKGATED)) | PS_AUTO_ENABLE);
    }
    else
    {
        /* apple_pmgr_ps_set(ACTIVE, auto_enable = true). */
        reg = v & ~(PS_DEV_DISABLE | PS_RESET | PS_AUTO_ENABLE | PS_WAS_CLKGATED |
                    PS_WAS_PWRGATED | PS_BUSY | PS_TARGET);
        reg |= PS_ACTIVE;
        sgx_write(b, offset, reg);
        {
            const uint64_t start = ticks(b);
            int why;
            for (uint64_t i = 0;; i++)
            {
                if (PS_ACTUAL(sgx_read(b, offset)) == PS_ACTIVE)
                    break;
                if ((why = wait_expired(b, start, PS_WAIT_US, i, BACKSTOP(PS_WAIT_US, PS_STEP_US))) != 0)
                    return fail(b, AGXW_G17_BOOT_ERR_POWER,
                                wait_timeout(b, AGXW_G17_WAIT_POWER, start, why,
                                             ((uint64_t)index << 32) | sgx_read(b, offset)));
                b->ops.stall_us(b->ops.context, PS_STEP_US);
            }
            wait_done(b, AGXW_G17_WAIT_POWER, start);
        }
        sgx_write(b, offset, reg | PS_AUTO_ENABLE);
    }
    b->trace.power_after[index] = sgx_read(b, offset);
    if (PS_ACTUAL(b->trace.power_after[index]) != PS_ACTIVE)
        return fail(b, AGXW_G17_BOOT_ERR_POWER,
                    ((uint64_t)index << 32) | b->trace.power_after[index]);
    return 0;
}

/* regs.rs get_g17_id + per-SoC identity gate:
 *   T8140 (A18 Pro, G17P): family 0xa, variant 0, 1 die, 1 cluster x 6 core slots
 *   T8142 (M5 J813/J704, G17G): family 0xb, variant 2, 1 die, 1 cluster x 10 core slots (8 or 10)
 *   T6050 (M5 Pro/Max/Ultra, G17S/C/D): family 0xb, variant 3/4/6, 1/1/2 dies, 2/4/8 x 10 */
static int identity(struct agxw_g17_boot *b)
{
    uint32_t version = sgx_read(b, ID_VERSION), counts = sgx_read(b, ID_COUNTS_1);
    uint32_t regs[3], family, variant, dies, clusters, cores, rev, total = 0, max_mask;

    for (uint32_t i = 0; i < 3; i++)
        regs[i] = b->trace.core_masks[i] = sgx_read(b, CORE_MASKS + 4u * i);
    b->trace.id_version = version;
    b->trace.id_counts_1 = counts;
    family = (version >> 24) & 0xffu;
    variant = (version >> 16) & 0xffu;
    dies = (counts >> 16) & 0xfu;
    clusters = ((counts >> 8) & 0xffu) * dies;
    cores = counts & 0xffu;
    rev = (version >> 8) & 0xffu;
    /* Explicit scope boundary: T6032 (M3 Ultra, G15D) is never admitted. */
    if (family == 0x07u && variant == 0x06u)
        return fail(b, AGXW_G17_BOOT_ERR_IDENTITY, ((uint64_t)version << 32) | counts);
    if (cores == 0u || cores > 32u || cores * clusters > 96u ||
        !(rev == 0x00u || rev == 0x01u || rev == 0x10u || rev == 0x11u || rev == 0x20u ||
          rev == 0x21u))
        return fail(b, AGXW_G17_BOOT_ERR_IDENTITY, ((uint64_t)version << 32) | counts);
    max_mask = cores >= 32u ? 0xffffffffu : ((1u << cores) - 1u);
    for (uint32_t c = 0; c < clusters; c++)
    {
        uint32_t mask = regs[0] & max_mask;
        for (uint32_t i = 0; i < 3; i++)
        {
            regs[i] = cores >= 32u ? 0u : regs[i] >> cores;
            if (i < 2u && cores < 32u)
                regs[i] |= regs[i + 1] << (32u - cores);
            else if (i < 2u)
                regs[i] = regs[i + 1];
        }
        for (; mask; mask &= mask - 1u)
            total++;
    }
    b->trace.total_cores = total;
    if (regs[0] | regs[1] | regs[2])
        return fail(b, AGXW_G17_BOOT_ERR_IDENTITY, 0xC0DEu);
    if (b->config.g17p_regs != 0u)
    {
        if (family != 0x0au || variant != 0x00u || dies != 1u || clusters != 1u ||
            cores != 6u || total == 0u || total > 6u)
            return fail(b, AGXW_G17_BOOT_ERR_IDENTITY, ((uint64_t)version << 32) | counts);
    }
    else if (b->config.m5_graph != 0u)
    {
        if (family != 0x0bu || cores != 10u)
            return fail(b, AGXW_G17_BOOT_ERR_IDENTITY, ((uint64_t)version << 32) | counts);
        int is_27_3 = agxw_g17_profile_is_26c62(b->profile);
        if (variant == 0x03u && dies == 1u && clusters == 2u && total >= 1u && total <= 20u)
            b->profile = is_27_3 ? AGXW_G17_PROFILE_J714_26C62 : AGXW_G17_PROFILE_J714_26B123;
        else if (variant == 0x04u && dies == 1u && clusters == 4u && total >= 1u && total <= 40u)
            b->profile = is_27_3 ? AGXW_G17_PROFILE_J716C_26C62 : AGXW_G17_PROFILE_J716C_26B123;
        else if (variant == 0x06u && dies == 2u && clusters == 8u && total >= 1u && total <= 80u)
            b->profile = is_27_3 ? AGXW_G17_PROFILE_J775D_26C62 : AGXW_G17_PROFILE_J775D_26B123;
        else
            return fail(b, AGXW_G17_BOOT_ERR_IDENTITY, ((uint64_t)version << 32) | counts);
    }
    else
    {
        if (family != 0x0bu || dies != 1u)
            return fail(b, AGXW_G17_BOOT_ERR_IDENTITY, ((uint64_t)version << 32) | counts);
        if (total != 8u && total != 10u)
            return fail(b, AGXW_G17_BOOT_ERR_IDENTITY, total);
    }
    return 0;
}

/* ---- UAT (mmu.rs) -------------------------------------------------------------------- */

/* 1j: one 20 ms budget on the counter for the whole attempt, shared by the
 * turn and lock spins (waits design section 6). A pure spin: it may run under
 * the device lock above PASSIVE. The counter is read only once the firmware
 * holds the lock. */
static int handoff_lock(struct agxw_g17_boot *b, uint8_t *h)
{
    uint64_t spins = 0, start = 0;
    int why;
    st8(h, HANDOFF_LOCK_AP, 1u);
    barrier(b);
    while (ld8(h, HANDOFF_LOCK_FW) != 0u)
    {
        if (spins == 0u)
            start = ticks(b);
        if (ld32(h, HANDOFF_TURN) != 0u)
        {
            st8(h, HANDOFF_LOCK_AP, 0u);
            while (ld32(h, HANDOFF_TURN) != 0u)
                if ((why = wait_expired(b, start, HANDOFF_WAIT_US, ++spins, HANDOFF_BACKSTOP)) != 0)
                    return fail(b, AGXW_G17_BOOT_ERR_UAT,
                                wait_timeout(b, AGXW_G17_WAIT_HANDOFF, start, why, 0x10CCu));
            st8(h, HANDOFF_LOCK_AP, 1u);
            barrier(b);
        }
        if ((why = wait_expired(b, start, HANDOFF_WAIT_US, ++spins, HANDOFF_BACKSTOP)) != 0)
        {
            st8(h, HANDOFF_LOCK_AP, 0u);
            return fail(b, AGXW_G17_BOOT_ERR_UAT,
                        wait_timeout(b, AGXW_G17_WAIT_HANDOFF, start, why, 0x10CDu));
        }
    }
    if (spins != 0u)
        wait_done(b, AGXW_G17_WAIT_HANDOFF, start);
    else if (b->trace.waits.waits[AGXW_G17_WAIT_HANDOFF] != UINT32_MAX)
        b->trace.waits.waits[AGXW_G17_WAIT_HANDOFF]++; /* uncontended: counted, no clock read */
    barrier(b);
    return 0;
}

static void handoff_unlock(struct agxw_g17_boot *b, uint8_t *h)
{
    st32(h, HANDOFF_TURN, 1u);
    barrier(b);
    st8(h, HANDOFF_LOCK_AP, 0u);
}

static struct ntasi_agx_uat_prot fw_shared_rw(void)
{
    /* PROT_FW_SHARED_RW in an owned (non-global) table: pa | 0x00C0_0000_0000_0C4B. */
    struct ntasi_agx_uat_prot p = {1, 1, 1, 0, 2, 0, 1};
    return p;
}

static int uat_prepare(struct agxw_g17_boot *b)
{
    struct agxw_g17_memory_region *g = b->config.regions;
    uint8_t *handoff = g[AGXW_G17_REGION_HANDOFF].cpu;
    uint8_t *ttbs = g[AGXW_G17_REGION_TTBS].cpu;
    uint8_t *root = g[AGXW_G17_REGION_PAGETABLES].cpu;
    uint64_t lower = b->config.lower_root.physical_address;
    uint64_t upper = g[AGXW_G17_REGION_PAGETABLES].physical;
    struct agxw_kernel_uat_page upper_page = {upper, (uint64_t)(uintptr_t)root, 0};
    struct ntasi_agx_uat_params geometry = {42, 42};
    struct ntasi_agx_uat_prot prot = fw_shared_rw();
    int status;

    b->trace.lower_root = lower;
    b->trace.upper_root = upper;
    for (uint32_t i = 0; i < 3; i++)
        b->trace.root_before_start[i] = ld64(root, (size_t)i * 8u);

    agxw_kernel_uat_init(&b->mapper, &b->config.uat_ops);
    status = agxw_kernel_uat_configure_geometry(&b->mapper, &b->config.lower_root, &upper_page,
                                                0, UINT64_MAX - (PAGE - 1u), &geometry);
    if (status)
    {
        b->trace.uat_status = status;
        return fail(b, AGXW_G17_BOOT_ERR_UAT, (uint64_t)(uint32_t)status);
    }

    /* Handoff::init (PublishedRoots: no firmware wait).
     * T6050 M5_GRAPH uses Linux hw/t6050.rs UatQuirks: handoff_slot=0xffff,
     * handoff_unk2=1 (at +0x640), handoff_lock=false, clean_tables=true. */
    b->trace.retained = 1; /* firmware-visible structures are written from here on */
    st64(handoff, 0, HANDOFF_MAGIC_AP);
    st32(handoff, HANDOFF_CUR_SLOT, M5_GRAPH(b) ? 0xffffu : 0u);
    st64(handoff, HANDOFF_UNK3, M5_GRAPH(b) ? 1u : 0u);
    barrier(b);
    for (uint32_t i = 0; i < HANDOFF_FLUSH_SLOTS; i++)
        for (uint32_t w = 0; w < 3u; w++)
            st64(handoff, HANDOFF_FLUSH + (size_t)i * HANDOFF_FLUSH_STRIDE + w * 8u, 0u);
    barrier(b);
    clean_poc_if(b, handoff, AGXW_G17_HANDOFF_MIN);

    if (!M5_GRAPH(b) && (status = handoff_lock(b, handoff)) != 0)
        return status;
    st64(ttbs, 0, lower | TTB_VALID);
    st64(ttbs, 8, upper | TTB_VALID);
    barrier(b);
    for (uint32_t i = 1; i < TTBAT_SLOTS; i++)
    {
        st64(ttbs, (size_t)i * 16u, 0u);
        st64(ttbs, (size_t)i * 16u + 8u, 0u);
    }
    st64(ttbs, KERNEL_ALIAS_CTX * 16u,
         lower | TTB_VALID | ((uint64_t)KERNEL_ALIAS_CTX << 48));
    st64(ttbs, KERNEL_ALIAS_CTX * 16u + 8u,
         upper | TTB_VALID | ((uint64_t)KERNEL_ALIAS_CTX << 48));
    barrier(b);
    clean_poc_if(b, ttbs, AGXW_G17_TTBS_MIN);
    if (!M5_GRAPH(b))
        handoff_unlock(b, handoff);

    if (IS_26B123_FAMILY(b))
    {
        /* common26 / M5_GRAPH: no host crash views (crash log stays firmware-owned
         * and its request is echoed); the lower root's tables must be linked
         * before the start instead (Linux prepare_lower_tables). */
        const uint64_t *links = M5_GRAPH(b) ? lower_links_m5 : lower_links_26b123;
        const uint32_t link_count = (uint32_t)(M5_GRAPH(b)
            ? (sizeof(lower_links_m5) / sizeof(lower_links_m5[0]))
            : (sizeof(lower_links_26b123) / sizeof(lower_links_26b123[0])));
        status = agxw_kernel_uat_link_tables(
            &b->mapper, links, link_count,
            b->journal, AGXW_G17_MAX_OBJECT_PAGES);
        if (status)
        {
            b->trace.uat_status = status;
            return fail(b, AGXW_G17_BOOT_ERR_UAT, UINT64_C(0x11C0000000000000));
        }
        hw_tlbi(b);
        return 0;
    }
    /* Crash-log views, before either instance starts (live_boot.rs new_uat). */
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++)
    {
        uint64_t pa = g[AGXW_G17_REGION_DATA_GFX + role].physical + AGXW_G17_CRASH_LOG_OFFSET;
        uint64_t pages[2] = {pa, pa + PAGE};
        uint64_t va = pa & VA40;
        b->trace.crash_view_va[role] = va;
        status = agxw_kernel_uat_map_pages(&b->mapper, va, pages, 2, &prot, b->journal,
                                           AGXW_G17_MAX_OBJECT_PAGES);
        if (status)
        {
            b->trace.uat_status = status;
            return fail(b, AGXW_G17_BOOT_ERR_UAT, ((uint64_t)role << 56) | va);
        }
    }
    hw_tlbi(b);
    return 0;
}

static void adopt_roots(struct agxw_g17_boot *b)
{
    uint8_t *root = b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu;
    for (uint32_t i = 0; i < 3; i++)
        b->snapshot[i] = b->trace.root_adopted[i] = ld64(root, (size_t)i * 8u);
    for (uint32_t i = KERNEL_TOP_INDEX + 1u; i < ROOT_ENTRIES; i++)
        st64(root, (size_t)i * 8u, 0u);
    clean_poc_if(b, root, PAGE);
    hw_tlbi(b);
}

static int confirm_roots(struct agxw_g17_boot *b)
{
    uint8_t *root = b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu;
    for (uint32_t i = 0; i < 3; i++)
        if (ld64(root, (size_t)i * 8u) != b->snapshot[i])
            return fail(b, AGXW_G17_BOOT_ERR_ROOTS, i);
    return 0;
}

static void mirror_root(struct agxw_g17_boot *b)
{
    uint8_t *root = b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu;
    uint8_t *secondary = root + AGXW_G17_SECONDARY_ROOT_OFFSET;
    for (uint32_t i = 0; i < 3; i++)
        b->trace.secondary_before_mirror[i] = ld64(secondary, (size_t)i * 8u);
    for (uint32_t i = KERNEL_TOP_INDEX; i < ROOT_ENTRIES; i++)
    {
        uint64_t pte = ld64(root, (size_t)i * 8u);
        if (pte != 0u && ld64(secondary, (size_t)i * 8u) != pte)
        {
            st64(secondary, (size_t)i * 8u, pte);
            b->trace.secondary_mirrored++;
        }
    }
    clean_poc_if(b, secondary, PAGE);
    hw_tlbi(b);
}

/* ---- Shared memory protocol (resources.rs) ---------------------------------------------- */

static uint8_t *private_cpu(struct agxw_g17_boot *b)
{
    return (uint8_t *)b->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu;
}

uint32_t agxw_g17_counters(const struct agxw_g17_boot *b, uint32_t out[6])
{
    const uint8_t *p;
    uint32_t lc;
    if (b == NULL || out == NULL ||
        (p = (const uint8_t *)b->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu) == NULL)
        return 0;
    lc = layout_class(b);
    for (uint32_t r = 0; r < AGXW_G17_ROLES; r++)
        for (uint32_t i = 0; i < 3; i++)
            out[r * 3 + i] = ld32(p, counter_offsets_by_layout[lc][r][i]);
    b->ops.barrier(b->ops.context); /* acquire */
    return 6;
}

static int counters_are(struct agxw_g17_boot *b, const uint32_t expected[6], uint32_t out[6])
{
    agxw_g17_counters(b, out);
    return memcmp(out, expected, 6u * sizeof(uint32_t)) == 0;
}

/* Copy one drained record into the diagnosis log (items 36-38). */
static void log_report(struct agxw_g17_boot *b, uint32_t role, uint32_t channel, uint32_t slot,
                       const uint8_t *record, uint32_t type)
{
    struct agxw_g17_report_log *log = &b->report_log;
    struct agxw_g17_report_entry *e = NULL;
    if (log->magic != AGXW_G17_REPORT_LOG_MAGIC)
    {
        memset(log, 0, sizeof(*log));
        log->magic = AGXW_G17_REPORT_LOG_MAGIC;
        log->version = AGXW_G17_REPORT_LOG_VERSION;
        log->size = (uint32_t)sizeof(*log);
        log->first_recovery = AGXW_G17_REPORT_NONE;
    }
    if (channel == 0u)
    {
        if (log->channel0_seen < AGXW_G17_REPORT_LOG_CHANNEL0)
        {
            if (type == 4u && log->first_recovery == AGXW_G17_REPORT_NONE)
                log->first_recovery = log->channel0_seen;
            e = &log->channel0[log->channel0_seen];
        }
        else if (type == 4u && log->first_recovery == AGXW_G17_REPORT_NONE)
        {
            /* Never drop the first recovery report even after long uptime. */
            log->first_recovery = AGXW_G17_REPORT_LOG_CHANNEL0 - 1u;
            e = &log->channel0[AGXW_G17_REPORT_LOG_CHANNEL0 - 1u];
        }
        else if (type != 1u)
        {
            /* Preserve non-stamp events (e.g. TvbGrow=6, ChannelError=7,
             * ContextKilled=12, FreeListGrow=13) in slots 16..22 without
             * overwriting early boot stamps [0..15] or first_recovery [23]. */
            uint32_t tail = 16u + (b->special_ch0_logged++ % (AGXW_G17_REPORT_LOG_CHANNEL0 - 17u));
            e = &log->channel0[tail];
        }
        log->channel0_seen++;
    }
    else
    {
        uint32_t point = ld32(record, 44);
        log->channel1_seen++;
        if (point == 0x105u || point == 0x106u || point == UINT32_C(0x3000247))
            log->periodic++; /* T2: counted, not kept */
        else
            e = &log->channel1[log->channel1_kept++ % AGXW_G17_REPORT_LOG_CHANNEL1];
    }
    if (e != NULL)
    {
        e->role = role;
        e->channel = channel;
        e->ordinal = log->ordinals[role & 1u][channel & 1u];
        e->slot = slot;
        /* Avoid trapped CNTPCT_EL0 VM exits for high-frequency runtime trace
         * records on channel 1 (firmware timestamps live in e->raw). Keep the
         * counter for channel 0 (capped at 24 entries, includes recovery) and
         * during boot before RUNNING. */
        e->counter = (b->ops.counter && (channel == 0u || !b->running))
                         ? b->ops.counter(b->ops.context)
                         : 0u;
        memcpy(e->raw, record, AGXW_G17_REPORT_BYTES);
    }
    log->ordinals[role & 1u][channel & 1u]++;
    if (channel == 1u && role == AGXW_G17_ROLE_GFX1)
    {
        uint32_t point = ld32(record, 44);
        if (point == UINT32_C(0x3000209))
        {
            b->perf.updates++;
            b->perf.last_state = ld32(record, 20);
        }
        else if (point == UINT32_C(0x300021d))
        {
            b->perf.events_21d++;
        }
    }
}

/* Publish DeviceControlOp::TvbGrowReply (opcode 0x08, grew=0) on the primary
 * device-control ring so M5 firmware immediately triggers a partial render to
 * reclaim parameter-buffer pages instead of stalling/faulting TA on TVB OOM. */
static int publish_tvb_grow_reply(struct agxw_g17_boot *b, uint32_t vm_slot, uint32_t buffer_slot,
                                  uint32_t counter, uint32_t subpipe, uint64_t halt_count)
{
    uint8_t *shared = (uint8_t *)b->graph.buffers[AGXW_G17_SHARED_CLUSTER].cpu;
    uint8_t *rc = (uint8_t *)b->graph.buffers[AGXW_G17_REGION_C].cpu;
    uint8_t *p = private_cpu(b);
    uint32_t consumer, producer, next;
    size_t off;

    if (shared == NULL || p == NULL)
        return fail(b, AGXW_G17_BOOT_ERR_STATE, 0x08000001u);
    barrier(b);
    consumer = ld32(p, GFX_CONSUMER);
    producer = ld32(p, GFX_PRODUCER);
    if (consumer >= CONTROL_SLOTS || producer >= CONTROL_SLOTS)
        return fail(b, AGXW_G17_BOOT_ERR_REPORT,
                    UINT64_C(0x0800000000000000) | ((uint64_t)producer << 16) | consumer);
    next = (producer + 1u) % CONTROL_SLOTS;
    if (next == consumer)
        return fail(b, AGXW_G17_BOOT_ERR_BUSY, 0x08000000u | producer);
    off = control_ring_by_layout[layout_class(b)] + (size_t)producer * CONTROL_RECORD_SIZE;
    for (uint32_t i = 0; i < CONTROL_RECORD_SIZE; i += 4u)
        st32(shared, off + i, 0u);
    st32(shared, off + 0x00u, TVB_GROW_REPLY_OPCODE);
    st32(shared, off + 0x04u, 0u); /* grew = 0 -> firmware runs partial render */
    st32(shared, off + 0x08u, buffer_slot);
    st32(shared, off + 0x0cu, vm_slot);
    st32(shared, off + 0x10u, counter);
    st32(shared, off + 0x14u, subpipe);
    st32(shared, off + 0x18u, (uint32_t)halt_count);
    st32(shared, off + 0x1cu, (uint32_t)(halt_count >> 32));
    if (rc != NULL)
        add32_unaligned(rc, region_c_layouts[layout_class(b)].power_assert_tally, 1u);
    barrier(b);
    st32(p, GFX_PRODUCER, next);
    barrier(b);
    b->tvb_grow_replies++;
    return send(b, AGXW_G17_ROLE_GFX, EP_CONTROL, IDLE_POLICY);
}

/* Returns 1 when a recovery (type 4) report was drained, 0 otherwise. */
static int drain_reports(struct agxw_g17_boot *b, int *recovery)
{
    uint8_t *p = private_cpu(b);
    *recovery = 0;
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++)
    {
        for (uint32_t c = 0; c < 2u; c++)
        {
            const uint32_t base = status_a_by_layout[layout_class(b)][role];
            size_t cursor = base + report_channels[c].cursor;
            size_t records = base + report_channels[c].records;
            uint32_t capacity = report_channels[c].capacity;
            for (uint32_t n = 0; n < REPORT_LIMIT; n++)
            {
                uint32_t consumer = ld32(p, cursor), producer = ld32(p, cursor + 0x20u);
                uint32_t type;
                if (consumer >= capacity || producer >= capacity)
                    return fail(b, AGXW_G17_BOOT_ERR_REPORT,
                                ((uint64_t)role << 60) | ((uint64_t)c << 56) |
                                    ((uint64_t)producer << 24) | consumer);
                if (consumer == producer)
                    break;
                barrier(b); /* acquire */
                type = ld32(p, records + (size_t)consumer * REPORT_RECORD);
                log_report(b, role, c, consumer, p + records + (size_t)consumer * REPORT_RECORD,
                           type);
                if (c == 0u)
                {
                    size_t record = records + (size_t)consumer * REPORT_RECORD;
                    b->trace.reports_drained++;
                    if (type == 4u)
                    {
                        *recovery = 1;
                        b->trace.recovery_events++;
                        b->recovery_log.reported = ld32(p, record + 12u);
                    }
                    else if (type == 1u && role == AGXW_G17_ROLE_GFX)
                    {
                        /* Unaligned qwords at +4 and +12 (resources.rs:326-329). */
                        b->signalled[0] |= (uint64_t)ld32(p, record + 4) |
                                           (uint64_t)ld32(p, record + 8) << 32;
                        b->signalled[1] |= (uint64_t)ld32(p, record + 12) |
                                           (uint64_t)ld32(p, record + 16) << 32;
                    }
                    else if (type == 6u && role == AGXW_G17_ROLE_GFX)
                    {
                        /* Event::TvbGrow (channels.rs:65-73): copy fields and advance
                         * the event consumer before publishing TvbGrowReply (0x08). */
                        uint32_t vm_slot = ld32(p, record + 4u);
                        uint32_t buffer_slot = ld32(p, record + 8u);
                        uint32_t counter = ld32(p, record + 12u);
                        uint32_t subpipe = ld32(p, record + 16u);
                        uint64_t halt_count = (uint64_t)ld32(p, record + 20u) |
                                              ((uint64_t)ld32(p, record + 24u) << 32);
                        int reply_status;
                        barrier(b);
                        st32(p, cursor, (consumer + 1u) % capacity);
                        reply_status = publish_tvb_grow_reply(b, vm_slot, buffer_slot, counter,
                                                              subpipe, halt_count);
                        if (reply_status != 0)
                            return reply_status;
                        continue;
                    }
                }
                else
                {
                    b->trace.trace_records++;
                }
                barrier(b);
                st32(p, cursor, (consumer + 1u) % capacity);
            }
        }
    }
    return 0;
}

/* The recovery record of the T8142 firmware (Linux fw.rs, HAL300 layouts), from
 * the second status block of the private cluster. */
#define RECOVERY_BASE 0x340u
#define RECOVERY_RECORD 0x4aa0u     /* +0 slots walked, +8 slot, +0xc reason, +0x10 detail, +0x18 mask */
#define RECOVERY_GENERATION 0x4ad0u
#define RECOVERY_PHASE 0x4ae0u
#define RECOVERY_IDLE 0u
#define RECOVERY_HALTED 1u
#define RECOVERY_HOST_DONE 2u
#define RECOVERY_RESET_DONE 3u
#define RECOVERY_HALT_US 100000u
#define RECOVERY_RESET_US 1000000u
#define RECOVERY_STEP_US 1000u

/* The profiles that share this record and whose queues need nothing else after
 * the reset. The M5 Pro/Max graphs also register host ports again, and T8140
 * keeps the record elsewhere: both stay fatal until that is there. */
static int recovery_profile(const struct agxw_g17_boot *b)
{
    switch (b->profile)
    {
    case AGXW_G17_PROFILE_26B123:
    case AGXW_G17_PROFILE_26C62:
    case AGXW_G17_PROFILE_J704_26B123:
    case AGXW_G17_PROFILE_J704_26C62:
        return 1;
    default:
        return 0;
    }
}

/* One polling step shared by every post-graph wait: service, drain, crash. */
static int poll_step(struct agxw_g17_boot *b)
{
    int status, recovery;
    if ((status = service(b)) != 0)
        return status;
    if ((status = drain_reports(b, &recovery)) != 0)
        return status;
    if (recovery)
        return fail(b, AGXW_G17_BOOT_ERR_REPORT, 0x4u);
    if (any_crashed(b))
        return fail(b, AGXW_G17_BOOT_ERR_CRASHED, 0);
    return 0;
}

uint64_t agxw_g17_initdata_doorbell(uint64_t va, int *valid)
{
    uint64_t high = va & ~INITDATA_MASK;
    int ok = high == 0u || high == INITDATA_PREFIX;
    if (valid)
        *valid = ok;
    return ok ? INITDATA_TAG | (va & INITDATA_MASK) : 0u;
}

static int initdata(struct agxw_g17_boot *b, uint32_t role)
{
    struct agxw_g17_role *r = &b->roles[role];
    uint64_t va = agxw_g17_profile_object(b->profile, role == AGXW_G17_ROLE_GFX
                                                          ? AGXW_G17_PRIMARY_INITDATA
                                                          : AGXW_G17_SECONDARY_INITDATA)->va;
    int valid, status;
    uint64_t doorbell = agxw_g17_initdata_doorbell(va, &valid);

    b->trace.initdata_root[role] = va;
    if (!valid)
        return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT, va);
    if (!role_running(b, role))
        return fail(b, AGXW_G17_BOOT_ERR_STATE, ((uint64_t)r->iop_ack << 8) | r->ap_ack);
    if ((status = start_endpoint(b, role, EP_INITDATA)) != 0 ||
        (status = start_endpoint(b, role, EP_CONTROL)) != 0 ||
        (status = send(b, role, EP_INITDATA, doorbell)) != 0)
        return status;
    {
        /* 1e: 5 s on the counter from the doorbell, 10 ms steps. */
        const uint64_t start = ticks(b);
        int why;
        for (uint64_t i = 0;; i++)
        {
            b->trace.role[role].ack_polls = i < UINT32_MAX ? (uint32_t)i + 1u : UINT32_MAX;
            if ((status = poll_step(b)) != 0)
                return status;
            if (r->acked)
            {
                wait_done(b, AGXW_G17_WAIT_INITDATA, start);
                /* J813/J704 (T8142) common26 answers INITDATA_ACK with
                 * MSG_INITDATA_DONE (0x89) on EP_CONTROL; T8140 G17P and
                 * T6050 M5_GRAPH proceed directly to POWER_ON_DONE. */
                return HAS_FW_LOG(b) ? send(b, role, EP_CONTROL, POWER_TRANSITION_END) : 0;
            }
            if ((why = wait_expired(b, start, ACK_WAIT_US, i, BACKSTOP(ACK_WAIT_US, ACK_POLL_US))) != 0)
                return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT,
                            wait_timeout(b, AGXW_G17_WAIT_INITDATA, start, why, doorbell));
            b->ops.sleep_us(b->ops.context, ACK_POLL_US);
        }
    }
}

static int wait_counters(struct agxw_g17_boot *b, const uint32_t expected[6], uint32_t out[6])
{
    /* 1f: 25 s on the counter from the control message, 1 ms steps. */
    const uint64_t start = ticks(b);
    int status, why;
    for (uint64_t i = 0;; i++)
    {
        if ((status = poll_step(b)) != 0)
            return status;
        if (counters_are(b, expected, out))
        {
            wait_done(b, AGXW_G17_WAIT_COUNTERS, start);
            return 0;
        }
        if ((why = wait_expired(b, start, COUNTER_WAIT_US, i,
                                BACKSTOP(COUNTER_WAIT_US, COUNTER_POLL_US))) != 0)
            return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT,
                        wait_timeout(b, AGXW_G17_WAIT_COUNTERS, start, why,
                                     ((uint64_t)out[0] << 48) | ((uint64_t)out[1] << 40) |
                                         ((uint64_t)out[2] << 32) | ((uint64_t)out[3] << 16) |
                                         ((uint64_t)out[4] << 8) | out[5]));
        b->ops.sleep_us(b->ops.context, COUNTER_POLL_US);
    }
}

static int retire_openings(struct agxw_g17_boot *b)
{
    static const uint32_t opened[6] = {1, 1, 1, 1, 1, 1};
    int status;
    agxw_g17_counters(b, b->trace.counters_before_openings);
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++) /* GFX, then GFX1 */
        if ((status = send(b, role, EP_CONTROL, POWER_TRANSITION_END)) != 0)
            return status;
    return wait_counters(b, opened, b->trace.counters_after_openings);
}

static int retire_idle_policy(struct agxw_g17_boot *b)
{
    static const uint32_t opened[6] = {1, 1, 1, 1, 1, 1};
    static const uint32_t idle[6] = {2, 2, 2, 1, 1, 1};
    uint32_t now[6];
    uint8_t *shared = (uint8_t *)b->graph.buffers[AGXW_G17_SHARED_CLUSTER].cpu;
    uint8_t *p = private_cpu(b);
    int status;

    /* publish_idle_wake */
    if (!counters_are(b, opened, now))
        return fail(b, AGXW_G17_BOOT_ERR_BUSY, 1);
    for (uint32_t i = 0; i < IDLE_RECORD_SIZE; i += 4u)
        if (ld32(shared, IDLE_RECORD + i) != 0u)
            return fail(b, AGXW_G17_BOOT_ERR_BUSY, 2);
    st32(shared, IDLE_RECORD, IDLE_OPCODE);
    if (b->graph.buffers[AGXW_G17_REGION_C].cpu != NULL)
        add32_unaligned((uint8_t *)b->graph.buffers[AGXW_G17_REGION_C].cpu,
                        region_c_layouts[layout_class(b)].power_assert_tally, 1u);
    barrier(b);
    st32(p, GFX_PRODUCER, 2u);
    barrier(b);
    if ((status = send(b, AGXW_G17_ROLE_GFX, EP_CONTROL, IDLE_POLICY)) != 0)
        return status;
    return wait_counters(b, idle, b->trace.counters_after_idle);
}

/* ---- Top level --------------------------------------------------------------------------- */

static int ops_complete(const struct agxw_g17_boot_ops *o)
{
    return o && o->read32 && o->write32 && o->read64 && o->write64 && o->sleep_us &&
           o->stall_us && o->counter && o->barrier && o->tlbi_all && o->alloc_dma;
}

static int run(struct agxw_g17_boot *b)
{
    int status;

    enter(b, AGXW_G17_STAGE_ADMIT);
    if ((status = admit(b)) != 0)
        return status;
    enter(b, AGXW_G17_STAGE_POWER);
    if ((status = power_domain(b, 0, PMGR_GPX)) != 0 ||
        (status = power_domain(b, 1, PMGR_GFX)) != 0)
        return status;
    if (b->ops.on_power_state != NULL)
        b->ops.on_power_state(b->ops.context, 1u);
    enter(b, AGXW_G17_STAGE_IDENTITY);
    if ((status = identity(b)) != 0)
        return status;
    enter(b, AGXW_G17_STAGE_UAT_PREPARE);
    if ((status = uat_prepare(b)) != 0)
        return status;

    const int is_t8142 = (b->config.g17p_regs == 0u && b->config.m5_graph == 0u);
    if (is_t8142)
    {
        enter(b, AGXW_G17_STAGE_PMGR_BOOT_CONTROL);
        b->trace.boot_control_before = sgx_read(b, BOOT_CONTROL);
        if (b->trace.boot_control_before != 0x30000u && b->trace.boot_control_before != 0x30001u)
            return fail(b, AGXW_G17_BOOT_ERR_BOOT_CONTROL, b->trace.boot_control_before);
        sgx_write(b, BOOT_CONTROL, b->trace.boot_control_before | 1u);
        b->trace.boot_control_after = sgx_read(b, BOOT_CONTROL);
        if (b->trace.boot_control_after != 0x30001u)
            return fail(b, AGXW_G17_BOOT_ERR_BOOT_CONTROL, b->trace.boot_control_after);

        /* T8142 (J813/J704): GFX1, then GFX (Linux g17/mod.rs boot_m5). */
        enter(b, AGXW_G17_STAGE_CPU_START_GFX1);
        cpu_start(b, AGXW_G17_ROLE_GFX1);
        enter(b, AGXW_G17_STAGE_RTKIT_GFX1);
        if ((status = rtkit_boot(b, AGXW_G17_ROLE_GFX1)) != 0)
            return status;
        enter(b, AGXW_G17_STAGE_CPU_START_GFX);
        cpu_start(b, AGXW_G17_ROLE_GFX);
        enter(b, AGXW_G17_STAGE_RTKIT_GFX);
        if ((status = rtkit_boot(b, AGXW_G17_ROLE_GFX)) != 0)
            return status;
        if (COMMON26(b))
        {
            /* common26 clears the gating once both coprocessors run (Linux
             * boot_m5: right after the boots, before the root adoption). */
            enter(b, AGXW_G17_STAGE_GATING);
            b->trace.gating_before = sgx_read(b, GATING_CONTROL);
            sgx_write(b, GATING_CONTROL, b->trace.gating_before & ~GATING_DISABLE);
            b->trace.gating_after = sgx_read(b, GATING_CONTROL);
        }
    }
    else
    {
        /* T8140 (G17P) and T6050 (M5 Pro/Max/Ultra): GFX primary first, then
         * GFX1 secondary; T8140 has no BOOT_CONTROL register at SGX+0xe90000
         * and T6050 sets BOOT_CONTROL+GATING after mirror_root(). */
        enter(b, AGXW_G17_STAGE_CPU_START_GFX);
        cpu_start(b, AGXW_G17_ROLE_GFX);
        enter(b, AGXW_G17_STAGE_RTKIT_GFX);
        if ((status = rtkit_boot(b, AGXW_G17_ROLE_GFX)) != 0)
            return status;
        enter(b, AGXW_G17_STAGE_CPU_START_GFX1);
        cpu_start(b, AGXW_G17_ROLE_GFX1);
        enter(b, AGXW_G17_STAGE_RTKIT_GFX1);
        if ((status = rtkit_boot(b, AGXW_G17_ROLE_GFX1)) != 0)
            return status;
    }

    enter(b, AGXW_G17_STAGE_ADOPT_ROOTS);
    if ((status = service(b)) != 0)
        return status;
    adopt_roots(b);

    enter(b, AGXW_G17_STAGE_GRAPH_BUILD);
    b->trace.timestamp = b->ops.counter(b->ops.context);
    agxw_g17_graph_init(&b->graph);
    status = agxw_g17_graph_build(&b->graph, &b->config.graph_ops, b->profile,
                                  b->trace.timestamp);
    if (status)
    {
        b->trace.graph_error = status;
        return fail(b, AGXW_G17_BOOT_ERR_GRAPH, (uint64_t)(uint32_t)status);
    }
    /* Patch live enabled core count into HW data (Linux set_m5_core_counts)
     * so fused-off SKU parts (e.g. 5-core J700, 8-core J813, 16-core J714,
     * 32-core J716C, 64-core J775D) match silicon. */
    if (IS_26B123_FAMILY(b) && b->trace.total_cores != 0u &&
        b->graph.buffers[AGXW_G17_SHARED_CLUSTER].cpu != NULL)
    {
        uint8_t *sh = (uint8_t *)b->graph.buffers[AGXW_G17_SHARED_CLUSTER].cpu;
        const size_t enabled_off = M5_GRAPH(b) ? 0x268cu : 0x2684u;
        st32(sh, enabled_off, b->trace.total_cores);
    }
    /* The trace, perf-policy and idle words below are 25G76 offsets; common26
     * and M5_GRAPH run with the encoder's values. */
    if (b->config.trace_flags && !IS_26B123_FAMILY(b))
    {
        uint8_t *p = private_cpu(b);
        st32(p, STATUS_A_GFX, ld32(p, STATUS_A_GFX) | b->config.trace_flags);
    }
    if (b->config.perf_policy == AGXW_G17_PERF_NO_BOOST && !IS_26B123_FAMILY(b))
    {
        /* Items P1-P2: exactly the three controller words, only if they hold
         * the generated values, before any initdata doorbell. */
        uint8_t *sh = (uint8_t *)b->graph.buffers[AGXW_G17_SHARED_CLUSTER].cpu;
        if (sh == NULL || ld32(sh, 0x5d68) != 74u || ld32(sh, 0x5d70) != 90u ||
            ld32(sh, 0x5dcc) != 74u)
            return fail(b, AGXW_G17_BOOT_ERR_GRAPH, 0x9e7f0000u);
        st32(sh, 0x5d68, 100u);
        st32(sh, 0x5d70, 100u);
        st32(sh, 0x5dcc, 100u);
    }
    b->perf_policy_applied = IS_26B123_FAMILY(b) ? AGXW_G17_PERF_NATIVE : b->config.perf_policy;
    if (b->config.idle_off_us != 0u)
    {
        uint8_t *rc = (uint8_t *)b->graph.buffers[AGXW_G17_REGION_C].cpu;
        const uint32_t idle_off_reg = region_c_layouts[layout_class(b)].idle_off_us;
        uint32_t clamped = b->config.idle_off_us;
        if (clamped < 1250u)
            clamped = 1250u;
        if (clamped > 1000000u)
            clamped = 1000000u;
        if (rc != NULL && ld32(rc, idle_off_reg) == 1250u)
            st32(rc, idle_off_reg, clamped);
    }
    if (b->ops.clean_poc != NULL)
    {
        for (uint32_t obj = 0u; obj < b->graph.object_count; obj++)
        {
            const struct agxw_g17_object_info *oi = agxw_g17_profile_object(b->profile, obj);
            if (oi != NULL && oi->bytes != 0u && b->graph.buffers[obj].cpu != NULL)
                clean_poc_if(b, b->graph.buffers[obj].cpu, oi->bytes);
        }
    }
    b->current_effort = 0u;
    {
        const uint8_t *rc = (const uint8_t *)b->graph.buffers[AGXW_G17_REGION_C].cpu;
        const struct region_c_layout *rcl = &region_c_layouts[layout_class(b)];
        if (rc != NULL)
        {
            b->default_max_power_mw = ld32(rc, rcl->max_power);
            b->default_pstate_cap_a = ld32(rc, rcl->pstate_cap_a);
            b->default_pstate_cap_c = ld32(rc, rcl->pstate_cap_c);
            b->current_max_power_mw = b->default_max_power_mw;
            b->current_pstate_cap = b->default_pstate_cap_a;
        }
    }
    if ((status = service(b)) != 0)
        return status;

    enter(b, AGXW_G17_STAGE_GRAPH_BIND);
    status = agxw_g17_graph_bind(&b->graph, &b->mapper, b->journal, AGXW_G17_MAX_OBJECT_PAGES);
    if (status)
    {
        b->trace.graph_error = status;
        b->trace.uat_status = b->mapper.platform_status;
        return fail(b, AGXW_G17_BOOT_ERR_GRAPH, (uint64_t)(uint32_t)status);
    }

    enter(b, AGXW_G17_STAGE_CONFIRM_ROOTS);
    if ((status = confirm_roots(b)) != 0)
        return status;
    enter(b, AGXW_G17_STAGE_MIRROR_ROOT);
    mirror_root(b);

    if (HAS_FW_LOG(b))
    {
        /* Host log buffers (J813/J704), GFX1's first and then GFX's, before
         * their init endpoints start. */
        static const uint32_t order[AGXW_G17_ROLES] = {AGXW_G17_ROLE_GFX1, AGXW_G17_ROLE_GFX};
        for (uint32_t i = 0; i < AGXW_G17_ROLES; i++)
        {
            const struct agxw_g17_object_info *log = agxw_g17_profile_object(
                b->profile, order[i] == AGXW_G17_ROLE_GFX ? AGXW_G17_FW_LOG_GFX
                                                         : AGXW_G17_FW_LOG_GFX1);
            uint64_t msg = LOG_BUFFER_TYPE | ((uint64_t)(log->bytes >> 12) << 44) |
                           (log->va & IOVA44);
            if ((status = send(b, order[i], EP_CRASHLOG, msg)) != 0)
                return status;
        }
    }
    else
    {
        /* T6050 M5_GRAPH sets BOOT_CONTROL here (StartControlAndGating); T8140
         * G17P skips BOOT_CONTROL (FabricBridgeGating); all three clear GATING. */
        if (M5_GRAPH(b))
        {
            enter(b, AGXW_G17_STAGE_PMGR_BOOT_CONTROL);
            b->trace.boot_control_before = sgx_read(b, BOOT_CONTROL);
            sgx_write(b, BOOT_CONTROL, b->trace.boot_control_before | 1u);
            b->trace.boot_control_after = sgx_read(b, BOOT_CONTROL);
        }
        enter(b, AGXW_G17_STAGE_GATING);
        b->trace.gating_before = sgx_read(b, GATING_CONTROL);
        sgx_write(b, GATING_CONTROL, b->trace.gating_before & ~GATING_DISABLE);
        b->trace.gating_after = sgx_read(b, GATING_CONTROL);
    }

    /* T8142 publishes GFX1 then GFX; T8140 and T6050 publish GFX then GFX1. */
    if (is_t8142)
    {
        enter(b, AGXW_G17_STAGE_INITDATA_GFX1);
        if ((status = initdata(b, AGXW_G17_ROLE_GFX1)) != 0)
            return status;
        enter(b, AGXW_G17_STAGE_INITDATA_GFX);
        if ((status = initdata(b, AGXW_G17_ROLE_GFX)) != 0)
            return status;
    }
    else
    {
        enter(b, AGXW_G17_STAGE_INITDATA_GFX);
        if ((status = initdata(b, AGXW_G17_ROLE_GFX)) != 0)
            return status;
        enter(b, AGXW_G17_STAGE_INITDATA_GFX1);
        if ((status = initdata(b, AGXW_G17_ROLE_GFX1)) != 0)
            return status;
    }
    if (any_crashed(b))
        return fail(b, AGXW_G17_BOOT_ERR_CRASHED, 0);

    enter(b, AGXW_G17_STAGE_OPENINGS);
    if ((status = retire_openings(b)) != 0)
        return status;
    if (IS_26B123_FAMILY(b))
    {
        /* The 25G76 idle-policy record offsets do not apply to common26 /
         * M5_GRAPH: the probe ends with the opening records retired. */
        enter(b, AGXW_G17_STAGE_RUNNING);
        return 0;
    }
    enter(b, AGXW_G17_STAGE_IDLE_POLICY);
    if ((status = retire_idle_policy(b)) != 0)
        return status;
    enter(b, AGXW_G17_STAGE_RUNNING);
    return 0;
}

/* ---- Services for the job runtime -------------------------------------------------------- */

static int usable(const struct agxw_g17_boot *b)
{
    return b && b->running && !b->faulted && !any_crashed(b);
}

int agxw_g17_boot_send_control(struct agxw_g17_boot *b, uint32_t role, uint64_t payload)
{
    if (b != NULL && b->config.g16 != NULL)
        return AGXW_G17_BOOT_ERR_STATE; /* no G16G control messages yet */
    if (b != NULL && b->config.is_g15c != 0u)
        return agxw_g15_boot_send_control(b, role, payload);
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_send_control(b, role, payload);
    if (b != NULL && b->config.is_g18g != 0u)
        return agxw_g18_boot_send_control(b, role, payload);
    if (b != NULL && b->config.is_g16x != 0u)
        return agxw_g16x_boot_send_control(b, role, payload);
    if (!usable(b) || role >= AGXW_G17_ROLES)
        return AGXW_G17_BOOT_ERR_STATE;
    return send(b, role, EP_CONTROL, payload);
}

static void m5_gating_hold(struct agxw_g17_boot *b)
{
    uint32_t g = sgx_read(b, GATING_CONTROL);
    sgx_write(b, GATING_CONTROL, g | GATING_HOLD);
    (void)sgx_read(b, GATING_CONTROL);
}

static void m5_gating_release(struct agxw_g17_boot *b)
{
    uint32_t g = sgx_read(b, GATING_CONTROL);
    sgx_write(b, GATING_CONTROL, g & ~GATING_HOLD);
    (void)sgx_read(b, GATING_CONTROL);
}

static uint64_t m5_ksm_payload(uint64_t engine_plus1, uint64_t va, uint8_t priority)
{
    uint64_t completion = (3u * (4u - (uint64_t)priority) + 0x3feu) << 54;
    return (engine_plus1 << 60) | va | completion;
}

int agxw_g17_boot_m5_host_port_render(struct agxw_g17_boot *b, uint8_t frag_qid,
                                      uint64_t frag_va, uint8_t ta_qid, uint64_t ta_va,
                                      uint8_t priority, int configured)
{
    uint8_t qids[2] = {frag_qid, ta_qid};
    uint64_t vas[2] = {frag_va, ta_va};
    uint64_t engines[2] = {2u, 1u}; /* Fragment (1+1), Tiling (0+1) */

    if (!usable(b))
        return AGXW_G17_BOOT_ERR_STATE;
    if (!M5_GRAPH(b))
        return 0;
    if (frag_qid == ta_qid || frag_qid > 127u || ta_qid > 127u || priority >= 4u ||
        (frag_va & ~KSM_ADDR_MASK) != 0u || (ta_va & ~KSM_ADDR_MASK) != 0u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    m5_gating_hold(b);
    for (uint32_t i = 0; i < 2u; i++)
    {
        uint64_t tag = KSM_TAG_BASE | ((uint64_t)qids[i] << 44);
        uint64_t payload = m5_ksm_payload(engines[i], vas[i], priority);
        uint64_t lo = qids[i] < 64u ? (UINT64_C(1) << qids[i]) : 0u;
        uint64_t hi = qids[i] >= 64u ? (UINT64_C(1) << (qids[i] - 64u)) : 0u;
        if (configured)
        {
            hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_INVAL_HI, hi);
            hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_INVAL_LO, lo);
        }
        hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_HOST_TAG, tag);
        hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_HOST_DATA, payload);
        hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_VALID_HI, hi);
        hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_VALID_LO, lo);
    }
    for (uint32_t i = 0; i < 2u; i++)
    {
        uint64_t tag = (KSM_TAG_BASE | ((uint64_t)qids[i] << 44)) + 0x10u;
        hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_HOST_TAG, tag);
        hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_HOST_DATA, 1u);
    }
    m5_gating_release(b);
    return 0;
}

int agxw_g17_boot_m5_host_port_compute(struct agxw_g17_boot *b, uint8_t qid, uint64_t va,
                                       uint8_t priority, int configure)
{
    uint64_t tag;

    if (!usable(b))
        return AGXW_G17_BOOT_ERR_STATE;
    if (!M5_GRAPH(b))
        return 0;
    if (qid > 127u || priority >= 4u || (va & ~KSM_ADDR_MASK) != 0u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    tag = KSM_TAG_BASE | ((uint64_t)qid << 44);
    m5_gating_hold(b);
    if (configure)
    {
        uint64_t lo = qid < 64u ? (UINT64_C(1) << qid) : 0u;
        uint64_t hi = qid >= 64u ? (UINT64_C(1) << (qid - 64u)) : 0u;
        uint64_t payload = m5_ksm_payload(3u, va, priority); /* Compute (2+1) */
        hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_INVAL_HI, hi);
        hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_INVAL_LO, lo);
        hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_HOST_TAG, tag);
        hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_HOST_DATA, payload);
        hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_VALID_HI, hi);
        hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_VALID_LO, lo);
    }
    hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_HOST_TAG, tag + 0x10u);
    hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_HOST_DATA, 1u);
    m5_gating_release(b);
    return 0;
}

int agxw_g17_boot_m5_host_port_advance(struct agxw_g17_boot *b, uint8_t qid)
{
    uint64_t tag;

    if (!usable(b))
        return AGXW_G17_BOOT_ERR_STATE;
    if (!M5_GRAPH(b))
        return 0;
    if (qid > 127u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    tag = (KSM_TAG_BASE | ((uint64_t)qid << 44)) + 0x10u;
    m5_gating_hold(b);
    hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_HOST_TAG, tag);
    hw_write64(b, AGXW_G17_WINDOW_SGX, KSM_HOST_DATA, 1u);
    m5_gating_release(b);
    return 0;
}

/* ---- What the host found at each halt ---- */

#define SGX_CORE_PSTATE 0xe01000u /* readable with the GPU off: 0 in the low nibble */
#define SGX_CORE_PSTATE_MASK 0xfu
#define SGX_FAULT_INFO 0xd8c0u
#define SGX_FAULT_ADDRESS 0xd8c8u

struct agxw_g17_recovery_event *agxw_g17_boot_recovery_event(struct agxw_g17_boot *b)
{
    const uint32_t keep = AGXW_G17_RECOVERY_LOG_FIRST;
    uint32_t n;
    if (b == NULL || b->recovery_log.count == 0u)
        return NULL;
    n = b->recovery_log.count - 1u;
    if (n >= AGXW_G17_RECOVERY_LOG_EVENTS)
        n = keep + (n - keep) % (AGXW_G17_RECOVERY_LOG_EVENTS - keep);
    return &b->recovery_log.events[n];
}

/* The fault registers answer while the GPU has power, which a halted one keeps
 * and one with work in flight as well; its performance state says so. */
static struct agxw_g17_recovery_event *recovery_event_add(struct agxw_g17_boot *b, uint32_t kind)
{
    struct agxw_g17_recovery_log *log = &b->recovery_log;
    struct agxw_g17_recovery_event *e;

    log->magic = AGXW_G17_RECOVERY_LOG_MAGIC;
    log->version = AGXW_G17_RECOVERY_LOG_VERSION;
    log->size = sizeof(*log);
    log->count++;
    e = agxw_g17_boot_recovery_event(b);
    memset(e, 0, sizeof(*e));
    e->ordinal = log->count;
    e->kind = kind;
    e->blamed = AGXW_G17_RECOVERY_UNKNOWN;
    e->counter = ticks(b);
    if (b->powered_off)
        return e;
    e->pstate = sgx_read(b, SGX_CORE_PSTATE);
    if ((e->pstate & SGX_CORE_PSTATE_MASK) != 0u)
    {
        e->fault_info = hw_read64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_INFO);
        e->fault_address = hw_read64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_ADDRESS);
    }
    return e;
}

void agxw_g17_boot_recovery_no_halt(struct agxw_g17_boot *b)
{
    if (b != NULL && agxw_g17_boot_recoverable(b))
        (void)recovery_event_add(b, AGXW_G17_RECOVERY_EVENT_NO_HALT);
}

/* Each halt comes with one report, and either may be seen first. A report that
 * trails the halt it belongs to is dropped; any other one is a new halt. */
static void recovery_note(struct agxw_g17_boot *b, int reported)
{
    struct agxw_g17_recovery *r = &b->recovery;
    if (r->report_owed != 0u &&
        ld32(private_cpu(b), RECOVERY_BASE + RECOVERY_PHASE) == RECOVERY_HALTED && !r->answering)
    {
        r->report_owed = 0u; /* halted again: the late report never came */
        r->pending = 1u;
    }
    if (!reported)
        return;
    if (r->report_owed != 0u)
    {
        struct agxw_g17_recovery_event *e = agxw_g17_boot_recovery_event(b);
        r->report_owed = 0u;
        if (e != NULL && e->kind == AGXW_G17_RECOVERY_EVENT_HALT)
            e->blamed = b->recovery_log.reported;
    }
    else
        r->pending = 1u;
}

int agxw_g17_boot_poll(struct agxw_g17_boot *b)
{
    if (b != NULL && b->config.g16 != NULL)
        return agxw_g16_boot_poll(b);
    if (b != NULL && b->config.is_g15c != 0u)
        return agxw_g15_boot_poll(b);
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_poll(b);
    if (b != NULL && b->config.is_g18g != 0u)
        return agxw_g18_boot_poll(b);
    if (b != NULL && b->config.is_g16x != 0u)
        return agxw_g16x_boot_poll(b);
    if (!usable(b))
        return AGXW_G17_BOOT_ERR_STATE;
    {
        /* A type 4 report on a profile with a recovery record is not a failed
         * boot: the firmware halted the GPU and waits for the host. It stays
         * pending until agxw_g17_boot_recover answers it or the caller faults. */
        int status, recovery;
        if ((status = service(b)) != 0)
            return status;
        if ((status = drain_reports(b, &recovery)) != 0)
            return status;
        if (any_crashed(b))
            return fail(b, AGXW_G17_BOOT_ERR_CRASHED, 0);
        if (!recovery_profile(b))
            return recovery ? fail(b, AGXW_G17_BOOT_ERR_REPORT, 0x4u) : AGXW_G17_BOOT_OK;
        recovery_note(b, recovery);
        return b->recovery.pending != 0u ? AGXW_G17_BOOT_ERR_REPORT : AGXW_G17_BOOT_OK;
    }
}

int agxw_g17_boot_recoverable(const struct agxw_g17_boot *b)
{
    return usable(b) && !b->powered_off && recovery_profile(b);
}

int agxw_g17_boot_recovery_pending(const struct agxw_g17_boot *b)
{
    return b != NULL && b->recovery.pending != 0u;
}

/* Takes mailboxes and reports while the recovery phase keeps the value it has,
 * for at most `budget_us`. `*phase` is the last value read. */
static int recovery_wait(struct agxw_g17_boot *b, uint32_t keep, uint32_t budget_us,
                         uint32_t *phase, uint32_t *elapsed_us)
{
    uint8_t *p = private_cpu(b) + RECOVERY_BASE;
    const uint64_t start = ticks(b);
    int status = 0, recovery;

    for (uint64_t i = 0;; i++)
    {
        if ((status = service(b)) != 0 || (status = drain_reports(b, &recovery)) != 0)
            break;
        recovery_note(b, recovery);
        if (any_crashed(b))
        {
            status = AGXW_G17_BOOT_ERR_CRASHED;
            break;
        }
        *phase = ld32(p, RECOVERY_PHASE);
        if (*phase != keep)
            break;
        if (wait_expired(b, start, budget_us, i, BACKSTOP(budget_us, RECOVERY_STEP_US)) != 0)
        {
            status = AGXW_G17_BOOT_ERR_TIMEOUT;
            break;
        }
        b->ops.sleep_us(b->ops.context, RECOVERY_STEP_US);
    }
    *elapsed_us = wait_elapsed_us(b, start);
    b->wait_polls = 0; /* these polls belong to no recorded wait class */
    return status;
}

/* The firmware's handshake after it halted the GPU (Linux run_classic_recovery):
 *   phase 1  halted; the record says why and the host publishes, per queue, the
 *            last command to skip (`on_halted`)
 *   phase 2  written by the host: go on
 *   phase 3  the GPU is reset and every queue stands at its target
 *   phase 0  written by the host: done
 * Bounded to about a second: a caller inside a GPU timeout has two. */
int agxw_g17_boot_recover(struct agxw_g17_boot *b, void (*on_halted)(void *ctx), void *ctx)
{
    struct agxw_g17_recovery *r;
    struct agxw_g17_recovery_event *e = NULL;
    uint8_t *p;
    uint32_t phase = RECOVERY_IDLE;
    int status;

    if (b == NULL || !usable(b))
        return AGXW_G17_BOOT_ERR_STATE;
    if (!agxw_g17_boot_recoverable(b))
        return AGXW_G17_BOOT_ERR_BUSY;
    r = &b->recovery;
    p = private_cpu(b) + RECOVERY_BASE;
    r->answering = 1u;
    status = recovery_wait(b, RECOVERY_IDLE, RECOVERY_HALT_US, &phase, &r->halt_us);
    r->phase_first = r->phase_last = phase;
    if (status == AGXW_G17_BOOT_ERR_TIMEOUT && r->pending == 0u)
    {
        r->answering = 0u;
        return AGXW_G17_BOOT_ERR_BUSY; /* the GPU was never halted */
    }
    if (status == 0 && phase != RECOVERY_HALTED)
        status = AGXW_G17_BOOT_ERR_REPORT;
    if (status != 0)
        goto out;

    barrier(b); /* acquire: the record precedes the phase */
    r->halts++;
    r->report_owed = r->pending == 0u;
    r->pending = 0u; /* a report from here on is a new halt */
    r->last.slots_walked = ld32(p, RECOVERY_RECORD + 0x0u);
    r->last.slot_word = ld32(p, RECOVERY_RECORD + 0x8u);
    r->last.reason = ld32(p, RECOVERY_RECORD + 0xcu);
    r->last.detail = ld64(p, RECOVERY_RECORD + 0x10u);
    r->last.slot_mask = ld64(p, RECOVERY_RECORD + 0x18u);
    if (r->halts == 1u)
        r->first = r->last;
    r->generation = ld64(p, RECOVERY_GENERATION);
    e = recovery_event_add(b, AGXW_G17_RECOVERY_EVENT_HALT);
    e->generation = r->generation;
    e->halt = r->last;
    e->halt_us = r->halt_us;
    if (r->report_owed == 0u)
        e->blamed = b->recovery_log.reported;
    if (on_halted != NULL)
        on_halted(ctx);
    barrier(b); /* release: the targets precede the go-ahead */
    st32(p, RECOVERY_PHASE, RECOVERY_HOST_DONE);
    barrier(b);
    status = recovery_wait(b, RECOVERY_HOST_DONE, RECOVERY_RESET_US, &phase, &r->reset_us);
    r->phase_last = phase;
    e->reset_us = r->reset_us;
    if (status == 0 && phase != RECOVERY_RESET_DONE)
        status = AGXW_G17_BOOT_ERR_REPORT;
    if (status != 0)
        goto out;
    barrier(b);
    st32(p, RECOVERY_PHASE, RECOVERY_IDLE);
    barrier(b);
    r->answering = 0u;
    r->completed++;
    r->last_error = 0;
    return 0;
out:
    r->answering = 0u;
    r->pending = 1u; /* still halted, as far as the host knows */
    r->failed++;
    r->last_error = status;
    if (e != NULL)
        e->status = status;
    return status;
}

int agxw_g17_boot_reports_pending(struct agxw_g17_boot *b)
{
    uint8_t *p;
    if (b != NULL && b->config.g16 != NULL)
        return 0; /* the agx16 session drains its rings in poll */
    if (b != NULL && b->config.is_g15c != 0u)
        return agxw_g15_boot_reports_pending(b);
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_reports_pending(b);
    if (b != NULL && b->config.is_g18g != 0u)
        return agxw_g18_boot_reports_pending(b);
    if (b != NULL && b->config.is_g16x != 0u)
        return agxw_g16x_boot_reports_pending(b);
    if (!usable(b))
        return 0;
    p = private_cpu(b);
    if (p == NULL)
        return 0;
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++)
    {
        for (uint32_t c = 0; c < 2u; c++)
        {
            size_t cursor = status_a_by_layout[layout_class(b)][role] +
                            report_channels[c].cursor;
            uint32_t capacity = report_channels[c].capacity;
            uint32_t consumer = ld32(p, cursor);
            uint32_t producer = ld32(p, cursor + 0x20u);
            if (consumer < capacity && producer < capacity && consumer != producer)
                return 1;
        }
    }
    return 0;
}

int agxw_g17_boot_reports_need_wake(struct agxw_g17_boot *b)
{
    uint8_t *p;
    if (b != NULL && b->config.g16 != NULL)
        return 0;
    if (b != NULL && b->config.is_g15c != 0u)
        return agxw_g15_boot_reports_need_wake(b);
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_reports_need_wake(b);
    if (b != NULL && b->config.is_g18g != 0u)
        return agxw_g18_boot_reports_need_wake(b);
    if (b != NULL && b->config.is_g16x != 0u)
        return agxw_g16x_boot_reports_need_wake(b);
    if (!usable(b))
        return 0;
    if (b->recovery.pending != 0u) /* its report is taken, its answer is owed */
        return 1;
    p = private_cpu(b);
    if (p == NULL)
        return 0;
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++)
    {
        for (uint32_t c = 0; c < 2u; c++)
        {
            size_t cursor = status_a_by_layout[layout_class(b)][role] +
                            report_channels[c].cursor;
            uint32_t capacity = report_channels[c].capacity;
            uint32_t consumer = ld32(p, cursor);
            uint32_t producer = ld32(p, cursor + 0x20u);
            if (consumer < capacity && producer < capacity && consumer != producer)
            {
                if (role == AGXW_G17_ROLE_GFX1 && c == 1u)
                {
                    uint32_t depth = (producer + capacity - consumer) % capacity;
                    if (depth < 256u)
                        continue;
                }
                return 1;
            }
        }
    }
    return 0;
}

void agxw_g17_boot_sleep(struct agxw_g17_boot *b, uint32_t us)
{
    if (b)
        b->ops.sleep_us(b->ops.context, us);
}

void agxw_g17_boot_invalidate(struct agxw_g17_boot *b)
{
    if (b)
        hw_tlbi(b);
}

void agxw_g17_boot_invalidate_asid(struct agxw_g17_boot *b, uint32_t asid)
{
    if (b)
        hw_tlbi_asid(b, asid);
}

int agxw_g17_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1)
{
    uint8_t *handoff, *ttbs;
    int status;
    if (b != NULL && b->config.g16 != NULL)
        return agxw_g16_boot_publish_context(b, ctx, ttb0, ttb1);
    if (b != NULL && b->config.is_g15c != 0u)
        return agxw_g15_boot_publish_context(b, ctx, ttb0, ttb1);
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_publish_context(b, ctx, ttb0, ttb1);
    if (b != NULL && b->config.is_g18g != 0u)
        return agxw_g18_boot_publish_context(b, ctx, ttb0, ttb1);
    if (b != NULL && b->config.is_g16x != 0u)
        return agxw_g16x_boot_publish_context(b, ctx, ttb0, ttb1);
    if (!usable(b) || ctx < 5u || ctx >= TTBAT_SLOTS - 1u ||
        ((ttb0 | ttb1) & TTB_VALID) == 0u || (ttb0 >> 48) != ctx || (ttb1 >> 48) != ctx)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    handoff = b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    if (!M5_GRAPH(b) && (status = handoff_lock(b, handoff)) != 0)
        return status;
    if (ld64(ttbs, (size_t)ctx * 16u) != 0u || ld64(ttbs, (size_t)ctx * 16u + 8u) != 0u)
    {
        if (!M5_GRAPH(b))
            handoff_unlock(b, handoff);
        return AGXW_G17_BOOT_ERR_BUSY;
    }
    st64(ttbs, (size_t)ctx * 16u, ttb0);
    barrier(b);
    st64(ttbs, (size_t)ctx * 16u + 8u, ttb1);
    barrier(b);
    clean_poc_if(b, ttbs + (size_t)ctx * 16u, 16u);
    if (!M5_GRAPH(b))
        handoff_unlock(b, handoff);
    hw_tlbi_asid(b, ctx);
    return 0;
}

int agxw_g17_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1)
{
    uint8_t *handoff, *ttbs;
    int status;
    int clear = ttb0 == 0u && ttb1 == 0u;

    if (b != NULL && b->config.g16 != NULL)
        return agxw_g16_boot_replace_context(b, ctx, ttb0, ttb1);
    if (b != NULL && b->config.is_g15c != 0u)
        return agxw_g15_boot_replace_context(b, ctx, ttb0, ttb1);
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_replace_context(b, ctx, ttb0, ttb1);
    if (b != NULL && b->config.is_g18g != 0u)
        return agxw_g18_boot_replace_context(b, ctx, ttb0, ttb1);
    if (b != NULL && b->config.is_g16x != 0u)
        return agxw_g16x_boot_replace_context(b, ctx, ttb0, ttb1);
    if (!usable(b) || ctx < 5u || ctx >= TTBAT_SLOTS - 1u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (!clear && ((ttb0 & ttb1 & TTB_VALID) == 0u || (ttb0 >> 48) != ctx || (ttb1 >> 48) != ctx))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (clear && (b->job_contexts & (UINT64_C(1) << ctx)) != 0u)
        return AGXW_G17_BOOT_ERR_BUSY; /* a job session's slot outlives its device */
    handoff = b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    if (!M5_GRAPH(b) && (status = handoff_lock(b, handoff)) != 0)
        return status;
    st64(ttbs, (size_t)ctx * 16u, ttb0);
    barrier(b);
    st64(ttbs, (size_t)ctx * 16u + 8u, ttb1);
    barrier(b);
    clean_poc_if(b, ttbs + (size_t)ctx * 16u, 16u);
    if (!M5_GRAPH(b))
        handoff_unlock(b, handoff);
    hw_tlbi_asid(b, ctx);
    return 0;
}

int agxw_g17_boot_redirect_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                   uint64_t ttb1)
{
    uint8_t *ttbs;
    int clear = ttb0 == 0u && ttb1 == 0u;

    if (b != NULL && b->config.g16 != NULL)
        return agxw_g16_boot_redirect_context(b, ctx, ttb0, ttb1);
    if (b != NULL && b->config.is_g15c != 0u)
        return agxw_g15_boot_redirect_context(b, ctx, ttb0, ttb1);
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_redirect_context(b, ctx, ttb0, ttb1);
    if (b != NULL && b->config.is_g18g != 0u)
        return agxw_g18_boot_redirect_context(b, ctx, ttb0, ttb1);
    if (b != NULL && b->config.is_g16x != 0u)
        return agxw_g16x_boot_redirect_context(b, ctx, ttb0, ttb1);
    if (b == NULL || ctx < 5u || ctx >= TTBAT_SLOTS - 1u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (usable(b))
        return agxw_g17_boot_replace_context(b, ctx, ttb0, ttb1);
    if (!clear && ((ttb0 & ttb1 & TTB_VALID) == 0u || (ttb0 >> 48) != ctx || (ttb1 >> 48) != ctx))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (clear && (b->job_contexts & (UINT64_C(1) << ctx)) != 0u)
        return AGXW_G17_BOOT_ERR_BUSY;
    ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    /* Only after a stop request: no firmware CPU may take the handoff lock. */
    if (!b->attempted || ttbs == NULL || b->ops.barrier == NULL || b->ops.tlbi_all == NULL ||
        !(b->faulted || b->trace.retained))
        return AGXW_G17_BOOT_ERR_STATE;
    st64(ttbs, (size_t)ctx * 16u, ttb0);
    b->ops.barrier(b->ops.context);
    st64(ttbs, (size_t)ctx * 16u + 8u, ttb1);
    b->ops.barrier(b->ops.context);
    hw_tlbi_asid(b, ctx);
    return 0;
}

int agxw_g17_vm_objects_check(struct agxw_kernel_uat_mapper *mapper,
                              const struct agxw_g17_vm_object *objects, uint32_t count,
                              const struct ntasi_agx_uat_prot *prot, uint64_t *pages,
                              struct ntasi_agx_uat_path_snapshot *journal, uint32_t scratch,
                              uint32_t flags, struct agxw_g17_vm_check *out)
{
    static const struct ntasi_agx_uat_params geometry = {42, 42};

    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (mapper == NULL || (objects == NULL && count != 0u) || prot == NULL || pages == NULL ||
        journal == NULL || out == NULL)
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    for (uint32_t i = 0; i < count; i++)
    {
        const struct agxw_g17_vm_object *o = &objects[i];
        int reasserted = 0;

        if (o->pages == 0u || o->pages > scratch || (o->va & (PAGE - 1u)) != 0u ||
            (o->physical & (PAGE - 1u)) != 0u)
            return AGXW_KERNEL_UAT_ERR_ARGUMENT;
        out->objects++;
        for (;;)
        {
            uint32_t bad = 0;
            uint64_t first_bad = 0;

            if ((flags & AGXW_G17_VM_CHECK_REASSERT_ALWAYS) != 0u && !reasserted)
                goto reassert;
            for (uint32_t n = 0; n < o->pages; n++)
            {
                uint64_t va = o->va + (uint64_t)n * PAGE, page = o->physical + (uint64_t)n * PAGE;
                uint64_t pa = 0, pte = 0, expected = 0;

                out->pages_checked++;
                if (agxw_kernel_uat_translate(mapper, va, &pa, &pte) != 0 ||
                    ntasi_agx_uat_pte_encode(&geometry, page, prot, &expected) != 0 ||
                    pa != page || pte != expected)
                {
                    if (bad++ == 0u)
                        first_bad = va;
                }
            }
            if (bad == 0u)
                break;
            if (reasserted || (flags & AGXW_G17_VM_CHECK_REASSERT_ON_MISMATCH) == 0u)
            {
                out->mismatched += bad;
                if (out->first_bad_va == 0u)
                    out->first_bad_va = first_bad;
                break;
            }
        reassert:
            {
                int status;
                for (uint32_t n = 0; n < o->pages; n++)
                    pages[n] = o->physical + (uint64_t)n * PAGE;
                status = agxw_kernel_uat_reconcile_pages(mapper, o->va, pages, o->pages, prot,
                                                         journal, scratch);
                reasserted = 1;
                out->reasserted++;
                if (status != AGXW_KERNEL_UAT_OK && out->reassert_status == 0)
                    out->reassert_status = status;
            }
        }
    }
    return out->mismatched != 0u ? 1 : 0;
}

int agxw_g17_boot_read_context(const struct agxw_g17_boot *b, uint32_t ctx, uint64_t out[2])
{
    const uint8_t *ttbs;

    if (b == NULL || out == NULL || ctx >= TTBAT_SLOTS ||
        (ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu) == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    out[0] = ld64(ttbs, (size_t)ctx * 16u);
    out[1] = ld64(ttbs, (size_t)ctx * 16u + 8u);
    return 0;
}

void agxw_g17_ddi_journal_init(struct agxw_g17_ddi_journal *j)
{
    if (j == NULL)
        return;
    memset(j, 0, sizeof(*j));
    j->magic = AGXW_G17_DDI_JOURNAL_MAGIC;
    j->version = AGXW_G17_DDI_JOURNAL_VERSION;
    j->size = (uint32_t)sizeof(*j);
    j->capacity = AGXW_G17_DDI_JOURNAL_ENTRIES;
    j->sync_first = AGXW_G17_DDI_STATUS_NONE;
    j->sync_last = AGXW_G17_DDI_STATUS_NONE;
}

void agxw_g17_ddi_journal_record(struct agxw_g17_ddi_journal *j, uint16_t ddi, uint16_t reason,
                                 int32_t status, uint32_t where, uint64_t detail)
{
    struct agxw_g17_ddi_entry *e;

    if (j == NULL || j->magic != AGXW_G17_DDI_JOURNAL_MAGIC)
        return;
    e = &j->entries[j->total % AGXW_G17_DDI_JOURNAL_ENTRIES];
    e->seq = j->total;
    e->ddi = ddi;
    e->reason = reason;
    e->status = status;
    e->where = where;
    e->detail = detail;
    j->total++;
}

static uint64_t saturate(uint64_t value, unsigned bits)
{
    uint64_t max = (UINT64_C(1) << bits) - 1u;
    return value > max ? max : value;
}

uint64_t agxw_g17_ddi_pool_detail(uint32_t hits, uint32_t misses, uint64_t live_us)
{
    return (saturate(hits, 8) << 56) | (saturate(misses, 8) << 48) | saturate(live_us, 48);
}

uint64_t agxw_g17_ddi_prewarm_detail(uint32_t pass, uint32_t blocks, uint64_t bytes,
                                     uint64_t elapsed_us)
{
    return (saturate(pass, 8) << 56) | (saturate(blocks, 8) << 48) |
           (saturate(bytes >> 14, 16) << 32) | saturate(elapsed_us, 32);
}

/* ---- FAILURE-MODES-singlepage.md: paging journal lines ---- */

uint32_t agxw_g17_ddi_single_page_where(uint32_t start_index, uint32_t count,
                                        uint32_t verdict, uint32_t flags)
{
    return (uint32_t)(saturate(start_index, 13) | (saturate(count, 14) << 13) |
                      ((uint64_t)(verdict & 3u) << 27) | ((uint64_t)((flags >> 3) & 1u) << 29) |
                      ((uint64_t)(flags & 1u) << 30) | ((uint64_t)((flags >> 1) & 1u) << 31));
}

uint64_t agxw_g17_ddi_single_page_detail(uint64_t first_pa, uint64_t leaf_base_va,
                                         uint64_t allocation_offset)
{
    return saturate(first_pa >> 12, 36) | (saturate(leaf_base_va >> 25, 17) << 36) |
           (saturate(allocation_offset >> 12, 11) << 53);
}

uint32_t agxw_g17_ddi_drop_where(uint32_t operation, uint32_t level, uint32_t flags,
                                 uint32_t detail, uint32_t process_count)
{
    return (uint32_t)(saturate(operation, 8) | (saturate(level, 2) << 8) |
                      ((uint64_t)(flags & 0xfu) << 10) | (saturate(detail, 8) << 14) |
                      (saturate(process_count, 10) << 22));
}

uint64_t agxw_g17_ddi_drop_detail(uint64_t va, uint32_t count, uint64_t driver_protection,
                                  int has_allocation, int hardware_skipped, int single_page)
{
    return (va & UINT64_C(0x3ffffffffff)) | (saturate(count, 14) << 42) |
           ((driver_protection & 0xfu) << 56) | ((uint64_t)(has_allocation != 0) << 60) |
           ((uint64_t)(hardware_skipped != 0) << 61) | ((uint64_t)(single_page != 0) << 62);
}

uint64_t agxw_g17_ddi_binds_dropped_detail(uint64_t va, uint32_t detail, uint32_t operation,
                                           uint32_t flags, uint32_t level)
{
    return (va & UINT64_C(0x3ffffffffff)) | (saturate(detail, 8) << 42) |
           (saturate(operation, 6) << 50) | ((uint64_t)(flags & 0xfu) << 56) |
           (saturate(level, 2) << 60);
}

/* ---- A9 stall probe ---- */

void agxw_g17_stall_follow(struct agxw_g17_stall_probe *p, int has_head, uint32_t fence,
                           uint32_t slot, uint64_t now)
{
    if (p == NULL)
        return;
    if (has_head && p->armed && p->fence == fence)
    {
        p->slot = slot;
        return;
    }
    memset(p, 0, sizeof(*p));
    p->last_result = AGXW_G17_STALL_UNSERVICED;
    if (!has_head)
        return;
    p->armed = 1;
    p->fence = fence;
    p->slot = slot;
    p->since = now;
}

void agxw_g17_stall_serviced(struct agxw_g17_stall_probe *p, uint32_t slot, uint32_t fence,
                             int32_t result)
{
    if (p == NULL || !p->armed || p->slot != slot || p->fence != fence)
        return;
    p->last_result = result;
    p->serviced++;
}

uint32_t agxw_g17_stall_pass(struct agxw_g17_stall_probe *p, uint64_t now, uint32_t *elapsed_ms)
{
    uint64_t ms;
    uint32_t reached = 0, crossed;

    if (elapsed_ms != NULL)
        *elapsed_ms = 0;
    if (p == NULL || !p->armed)
        return 0;
    if (p->passes != UINT32_MAX)
        p->passes++;
    ms = now > p->since ? (now - p->since) / 10000u : 0u;
    if (elapsed_ms != NULL)
        *elapsed_ms = (uint32_t)saturate(ms, 32);
    if (ms >= AGXW_G17_STALL_FIRST_MS)
        reached |= AGXW_G17_STALL_FIRST;
    if (ms >= AGXW_G17_STALL_SECOND_MS)
        reached |= AGXW_G17_STALL_SECOND;
    crossed = reached & ~p->marks;
    p->marks |= reached;
    return crossed;
}

int32_t agxw_g17_ddi_stall_status(const struct agxw_g17_stall_probe *p, uint32_t elapsed_ms)
{
    uint32_t result;

    if (p == NULL)
        return 0;
    result = p->last_result >= 0 && p->last_result <= 2 ? (uint32_t)p->last_result : 0xfu;
    return (int32_t)(uint32_t)((saturate(elapsed_ms, 16) << 16) | (result << 12) |
                               saturate(p->passes, 12));
}

uint64_t agxw_g17_ddi_stall_detail(const struct agxw_g17_stall_progress *s)
{
    uint64_t d = 0;

    if (s == NULL)
        return 0;
    for (unsigned i = 0; i < 3u; i++)
        d |= (uint64_t)(s->outer[i] & 0xffu) << (56u - 8u * i);
    for (unsigned i = 0; i < 6u; i++)
        d |= (uint64_t)(s->inner[i] & 0xfu) << (36u - 4u * i);
    d |= saturate(s->stage, 5) << 11;
    d |= saturate(s->phase, 2) << 9;
    d |= (uint64_t)(s->faulted != 0u) << 8;
    d |= (uint64_t)(s->expected_stamp != 0u && s->ta_stamp == s->expected_stamp) << 7;
    d |= (uint64_t)(s->expected_stamp != 0u && s->fragment_stamp == s->expected_stamp) << 6;
    d |= (uint64_t)(s->ta_end != 0u) << 5;
    d |= saturate(s->completed, 2) << 3;
    d |= (uint64_t)(s->linked != 0u) << 2;
    d |= (s->signalled >> 10) & 3u;
    return d;
}

void agxw_g17_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    if (b == NULL)
        return;
    if (b->config.g16 != NULL)
    {
        agxw_g16_boot_fault(b, status, detail);
        return;
    }
    if (b->config.is_g15c != 0u)
    {
        agxw_g15_boot_fault(b, status, detail);
        return;
    }
    if (b->config.is_g14_v27_2 != 0u)
    {
        agxw_g14_v27_2_boot_fault(b, status, detail);
        return;
    }
    if (b->config.is_g18g != 0u)
    {
        agxw_g18_boot_fault(b, status, detail);
        return;
    }
    if (b->config.is_g16x != 0u)
    {
        agxw_g16x_boot_fault(b, status, detail);
        return;
    }
    (void)fail(b, status, detail);
    b->faulted = 1;
    cpu_stop_all(b);
    b->trace.retained = 1;
}

/* The retained stop and its readback. With AcceptFaulted (the GPU off), a
 * session a fault already stopped (agxw_g17_boot_fault issued cpu_stop_all)
 * is read back, not stopped again; the PnP stop keeps refusing it. */
static int stop_confirm(struct agxw_g17_boot *b, int accept_faulted)
{
    if (b == NULL || !b->attempted || (b->faulted && !accept_faulted) ||
        (!b->running && !b->faulted && b->retained_stop == 0u) ||
        b->ops.read32 == NULL || b->ops.write32 == NULL || b->ops.sleep_us == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    if (b->retained_stop == 2u)
        return 0;
    /* Close runtime services before issuing STOP. No fault/queue completion is
     * manufactured, and a failed readback may only retry this same stop. */
    b->running = 0;
    b->trace.retained = 1;
    if (b->retained_stop == 0u) {
        b->retained_stop = 1u;
        if (!b->faulted)
            cpu_stop_all(b);
    }
    {
        /* 1h: 2.5 s on the counter per attempt, 1 ms steps; a retry restarts
         * its own deadline and never reissues the stop. */
        const uint64_t start = ticks(b);
        int why;
        for (uint64_t attempt = 0;; attempt++) {
            uint32_t stopped = 0;
            for (uint32_t role = 0; role < AGXW_G17_ROLES; role++) {
                uint32_t w = b->roles[role].window;
                uint32_t control = hw_read32(b, w, 0x44u);
                uint32_t status = hw_read32(b, w, 0x48u);
                b->stop_last[role][0] = control;
                b->stop_last[role][1] = status;
                /* T8140/T8142 ASCWrap v6 clears CPU_STATUS.RUNNING (bit 0) and
                 * sets IDLE (bit 5, e.g. 0x6c) on halt without asserting
                 * STOPPED (bit 1); accept either IDLE or STOPPED once RUNNING
                 * is clear. */
                if ((control & 0x30u) == 0u && (status & 0x01u) == 0u &&
                    ((status & 0x20u) != 0u || (status & 0x02u) != 0u))
                    stopped++;
            }
            if (stopped == AGXW_G17_ROLES) {
                wait_done(b, AGXW_G17_WAIT_RETAINED, start);
                b->retained_stop = 2u;
                return 0;
            }
            if ((why = wait_expired(b, start, STOP_WAIT_US, attempt,
                                    BACKSTOP(STOP_WAIT_US, STOP_STEP_US))) != 0) {
                (void)wait_timeout(b, AGXW_G17_WAIT_RETAINED, start, why, 0u);
                return AGXW_G17_BOOT_ERR_STATE;
            }
            b->ops.sleep_us(b->ops.context, STOP_STEP_US);
        }
    }
}

int agxw_g17_boot_stop_retained(struct agxw_g17_boot *b)
{
    if (b != NULL && b->config.g16 != NULL)
        return agxw_g16_boot_stop_retained(b);
    if (b != NULL && b->config.is_g15c != 0u)
        return agxw_g15_boot_stop_retained(b);
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_stop_retained(b);
    if (b != NULL && b->config.is_g18g != 0u)
        return agxw_g18_boot_stop_retained(b);
    if (b != NULL && b->config.is_g16x != 0u)
        return agxw_g16x_boot_stop_retained(b);
    return stop_confirm(b, 0);
}

/* Linux pmgr-pwrstate.c apple_pmgr_ps_set(PWRGATE, auto_enable = false):
 * TARGET to 0 with AUTO_ENABLE and the WAS flags cleared, then PS_ACTUAL
 * polled to 0, in 1 us stalls on the counter (the bound of power_domain). */
static int power_off_domain(struct agxw_g17_boot *b, uint32_t offset, uint32_t *last)
{
    uint32_t v = sgx_read(b, offset);
    const uint64_t start = ticks(b);
    int why;

    *last = v;
    if (PS_ACTUAL(v) == PS_PWRGATE)
        return 0;
    sgx_write(b, offset, (v & ~(PS_AUTO_ENABLE | PS_WAS_PWRGATED | PS_WAS_CLKGATED | PS_TARGET)) |
                             PS_PWRGATE);
    for (uint64_t i = 0;; i++) {
        *last = sgx_read(b, offset);
        if (PS_ACTUAL(*last) == PS_PWRGATE)
            break;
        if ((why = wait_expired(b, start, PS_WAIT_US, i, BACKSTOP(PS_WAIT_US, PS_STEP_US))) != 0) {
            (void)wait_timeout(b, AGXW_G17_WAIT_POWER, start, why, ((uint64_t)offset << 32) | *last);
            return AGXW_G17_BOOT_ERR_POWER;
        }
        b->ops.stall_us(b->ops.context, PS_STEP_US);
    }
    wait_done(b, AGXW_G17_WAIT_POWER, start);
    return 0;
}

int agxw_g17_boot_gpu_off(struct agxw_g17_boot *b, struct agxw_g17_gpu_off_result *out)
{
    int status;

    if (b != NULL && b->config.g16 != NULL)
        return agxw_g16_boot_gpu_off(b, out);
    if (b != NULL && b->config.is_g15c != 0u)
        return agxw_g15_boot_gpu_off(b, out);
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_gpu_off(b, out);
    if (b != NULL && b->config.is_g18g != 0u)
        return agxw_g18_boot_gpu_off(b, out);
    if (b != NULL && b->config.is_g16x != 0u)
        return agxw_g16x_boot_gpu_off(b, out);
    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (b == NULL || out == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (b->powered_off)
        return 0;
    /* 2. The firmware stopped on both roles, confirmed. */
    status = stop_confirm(b, 1);
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++) {
        out->control[role] = b->stop_last[role][0];
        out->status[role] = b->stop_last[role][1];
    }
    if (status != 0) {
        out->step = AGXW_G17_GPU_OFF_STEP_FW_STOP;
        return status;
    }
    if (b->ops.stall_us == NULL) {
        out->step = AGXW_G17_GPU_OFF_STEP_POWER;
        out->domain = PMGR_GFX;
        return AGXW_G17_BOOT_ERR_STATE;
    }
    /* Disarm DIRQL mailbox ISR before cutting PMGR_GFX power (SError safety). */
    if (b->ops.on_power_state != NULL)
        b->ops.on_power_state(b->ops.context, 0u);
    /* 3. GFX, then GPX, each confirmed OFF; GPX untouched if GFX is not. */
    if ((status = power_off_domain(b, PMGR_GFX, &out->power_gfx)) != 0) {
        out->step = AGXW_G17_GPU_OFF_STEP_POWER;
        out->domain = PMGR_GFX;
        return status;
    }
    if ((status = power_off_domain(b, PMGR_GPX, &out->power_gpx)) != 0) {
        /* On T8142 (M5), PMGR_GPX is already ACTIVE (0x1f0023ff) at cold boot
         * even while PMGR_GFX is PWRGATE (0x0f002300) and stays hardware-pinned
         * ON. Once both ASC CPUs are confirmed halted and PMGR_GFX is confirmed
         * OFF (PS_PWRGATE), treat a pre-existing always-on GPX as confirmed so
         * fault/TDR GPU-off does not bugcheck with 0x116 (G17H, step=3). */
        if (PS_ACTUAL(b->trace.power_before[0]) != PS_ACTIVE ||
            PS_ACTUAL(b->trace.power_before[1]) != PS_PWRGATE) {
            out->step = AGXW_G17_GPU_OFF_STEP_POWER;
            out->domain = PMGR_GPX;
            return status;
        }
    }
    b->running = 0;
    b->powered_off = 1;
    return 0;
}

int agxw_g17_boot_run(struct agxw_g17_boot *b, const struct agxw_g17_boot_ops *ops,
                      const struct agxw_g17_boot_config *config)
{
    int status;

    if (config != NULL && config->g16 != NULL)
        return agxw_g16_boot_run(b, ops, config);
    if (config != NULL && config->is_g15c != 0u)
        return agxw_g15_boot_run(b, ops, config);
    if (config != NULL && config->is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_run(b, ops, config);
    if (config != NULL && config->is_g18g != 0u)
        return agxw_g18_boot_run(b, ops, config);
    if (config != NULL && config->is_g16x != 0u)
        return agxw_g16x_boot_run(b, ops, config);
    if (b == NULL || !ops_complete(ops) || config == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (b->attempted)
        return AGXW_G17_BOOT_ERR_STATE; /* a second attempt needs a reboot */
    memset(b, 0, sizeof(*b));
    b->attempted = 1;
    b->ops = *ops;
    b->config = *config;
    b->roles[AGXW_G17_ROLE_GFX].window = AGXW_G17_WINDOW_GFX;
    b->roles[AGXW_G17_ROLE_GFX1].window = AGXW_G17_WINDOW_GFX1;
    b->trace.magic = AGXW_G17_TRACE_MAGIC;
    b->trace.version = AGXW_G17_TRACE_VERSION;
    b->trace.size = (uint32_t)sizeof(b->trace);

    status = run(b);
    b->trace.graph_state = (uint32_t)b->graph.state;
    if (status == 0)
    {
        b->running = 1;
        (void)agxw_g17_graph_retain(&b->graph, 1);
        return 0;
    }
    if (b->trace.cpu_started_mask)
    {
        cpu_stop_all(b);
        b->trace.retained = 1;
    }
    /* Firmware may already have seen these objects: never leave them releasable. */
    if (b->graph.state == AGXW_G17_BOUND)
        (void)agxw_g17_graph_retain(&b->graph, b->trace.cpu_started_mask != 0u);
    else if (b->graph.state == AGXW_G17_PREPARED)
        (void)agxw_g17_graph_retain(&b->graph, 0);
    b->trace.graph_state = (uint32_t)b->graph.state;
    return status;
}

/* ---- After a power loss (hibernation) ------------------------------------------------ */

uint32_t agxw_g17_boot_power_lost(struct agxw_g17_boot *b)
{
    const struct agxw_g17_memory_region *g;
    uint32_t role;

    if (b == NULL)
        return AGXW_G17_POWER_KEPT;
    /* A suspend GPU-off (hibernate, Fast Startup, sleep) lost the session on
     * every family, J715 included: this reads only a software flag, and the
     * KMD then reports a clean loss instead of submitting to stopped firmware. */
    if (b->suspended_off && !b->faulted)
        return AGXW_G17_POWER_LOST_DOMAIN;
    /* J715 (G16G) otherwise: the agx16 session boots once per power-on on the
     * KMD's own platform ops, so there is no cold restart to ask for
     * (agxw_g17_boot_run_cold refuses), and the J813 handoff/TTBAT words and
     * PMGR/CPU registers below are not this GPU's. */
    if (b->config.g16 != NULL)
        return AGXW_G17_POWER_KEPT;
    if (b->config.is_g15c != 0u)
        return agxw_g15_boot_power_lost(b);
    if (b->config.is_g14_v27_2 != 0u ||
        b->config.is_g18g != 0u || b->config.is_g16x != 0u)
        return AGXW_G17_POWER_KEPT;
    if (!b->attempted || !b->running || b->faulted || b->powered_off)
        return AGXW_G17_POWER_KEPT;
    g = b->config.regions;
    /* Memory first: these pages are the boot loader's, so a restored system
     * image does not bring this session's words back. No register is read. */
    if (ld64(g[AGXW_G17_REGION_HANDOFF].cpu, 0) != HANDOFF_MAGIC_AP)
        return AGXW_G17_POWER_LOST_HANDOFF;
    if (ld64(g[AGXW_G17_REGION_TTBS].cpu, 0) != (b->trace.lower_root | TTB_VALID) ||
        ld64(g[AGXW_G17_REGION_TTBS].cpu, 8) != (b->trace.upper_root | TTB_VALID))
        return AGXW_G17_POWER_LOST_ROOT;
    /* The PS words read in any state; the ASC ones only with GFX powered,
     * which running firmware always keeps. */
    if (PS_ACTUAL(sgx_read(b, PMGR_GFX)) != PS_ACTIVE)
        return AGXW_G17_POWER_LOST_DOMAIN;
    for (role = 0; role < AGXW_G17_ROLES; role++)
        if ((hw_read32(b, b->roles[role].window, CPU_CONTROL) & 0x30u) == 0u)
            return AGXW_G17_POWER_LOST_CPU;
    return AGXW_G17_POWER_KEPT;
}

int agxw_g17_boot_run_cold(struct agxw_g17_boot *b, const struct agxw_g17_boot_ops *ops,
                           const struct agxw_g17_boot_config *config)
{
    if (b == NULL || !ops_complete(ops) || config == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (agxw_g17_boot_power_lost(b) == AGXW_G17_POWER_KEPT)
        return AGXW_G17_BOOT_ERR_STATE; /* the firmware still runs */
    b->attempted = 0;
    return agxw_g17_boot_run(b, ops, config);
}

/* ---- Stopped-register read (items 48-50) ------------------------------------------------ */

static void read_list(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out);

void agxw_g17_boot_read_stopped(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    const struct agxw_g17_boot_ops *o;
    if (b != NULL && b->config.g16 != NULL)
    {
        agxw_g16_boot_read_stopped(b, out);
        return;
    }
    if (b != NULL && b->config.is_g15c != 0u)
    {
        agxw_g15_boot_read_stopped(b, out);
        return;
    }
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
    {
        agxw_g14_v27_2_boot_read_stopped(b, out);
        return;
    }
    if (b != NULL && b->config.is_g18g != 0u)
    {
        agxw_g18_boot_read_stopped(b, out);
        return;
    }
    if (b != NULL && b->config.is_g16x != 0u)
    {
        agxw_g16x_boot_read_stopped(b, out);
        return;
    }
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    out->magic = AGXW_G17_STOPPED_MAGIC;
    out->version = AGXW_G17_STOPPED_VERSION;
    out->size = (uint32_t)sizeof(*out);
    if (b == NULL || !b->faulted || b->ops.read32 == NULL || b->ops.read64 == NULL)
    {
        out->flags = AGXW_G17_STOPPED_NOT_FAULTED;
        return;
    }
    if (b->powered_off)
    {
        out->flags = AGXW_G17_STOPPED_POWER_OFF; /* nothing is read after the GPU off */
        return;
    }
    o = &b->ops;
    /* A stop request settles quickly; poll only the two ASC status words
     * before deciding: 1i, 2.5 s on the counter, 1 ms steps. */
    {
        const uint64_t start = ticks(b);
        int why;
        for (uint64_t attempt = 0;; attempt++)
        {
            out->flags = 0;
            for (uint32_t r = 0; r < AGXW_G17_ROLES; r++)
            {
                uint32_t w = r == 0 ? AGXW_G17_WINDOW_GFX : AGXW_G17_WINDOW_GFX1;
                out->cpu_control[r] = hw_read32(b, w, 0x44u);
                out->cpu_status[r] = hw_read32(b, w, 0x48u);
                if ((out->cpu_control[r] & 0x30u) != 0u || (out->cpu_status[r] & 0x01u) != 0u ||
                    ((out->cpu_status[r] & 0x20u) == 0u && (out->cpu_status[r] & 0x02u) == 0u))
                    out->flags |= AGXW_G17_STOPPED_NOT_QUIESCED;
            }
            if (out->flags == 0u)
            {
                wait_done(b, AGXW_G17_WAIT_READBACK, start);
                break;
            }
            if (o->sleep_us == NULL)
                break;
            if ((why = wait_expired(b, start, STOP_WAIT_US, attempt,
                                    BACKSTOP(STOP_WAIT_US, STOP_STEP_US))) != 0)
            {
                (void)wait_timeout(b, AGXW_G17_WAIT_READBACK, start, why, 0u);
                break;
            }
            o->sleep_us(o->context, STOP_STEP_US);
        }
    }
    if (out->flags)
        return;
    read_list(b, out);
}

/* Items 48-50, 62: power check, then exactly Linux's list; reads only. */
static void read_list(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    static const uint32_t slot_offsets[AGXW_G17_STOPPED_SLOT_REGS] = {
        0xc0b0u, 0xc0c8u, 0xc0d8u, 0xc128u, 0xc160u, 0xc168u,
        0xc170u, 0xc0f0u, 0xc0f8u, 0xc020u, 0xc028u, 0xc078u};
    out->power[0] = hw_read32(b, AGXW_G17_WINDOW_SGX, 0xe80000u);
    out->power[1] = hw_read32(b, AGXW_G17_WINDOW_SGX, 0xe80110u);
    if ((out->power[0] & 0xffu) != 0xffu || (out->power[1] & 0xffu) != 0xffu ||
        b->config.is_g15c == 0u)
    {
        /* On G17+, GFX1 idle power-gating can clock-gate the SGX core block
         * while PMGR 0xe80000/0xe80110 still read 0xff, turning any live CPU
         * MMIO read of SGX +0x21168 into an unrecoverable SError. */
        out->flags |= AGXW_G17_STOPPED_POWER_OFF;
        return;
    }
    for (uint32_t n = 0; n < 4u; n++)
        out->event_producer[n] = hw_read64(b, AGXW_G17_WINDOW_SGX, 0x21168u + n * 8u);
    out->selected_slot = hw_read32(b, AGXW_G17_WINDOW_SGX, 0x10398u);
    for (uint32_t n = 0; n < AGXW_G17_STOPPED_SLOT_REGS; n++)
        out->slot[n] = hw_read64(b, AGXW_G17_WINDOW_SGX, slot_offsets[n]);
    out->selected_queue = hw_read64(b, AGXW_G17_WINDOW_SGX, 0x103a8u);
    if (out->selected_queue == 11u)
    {
        out->queue_enable = hw_read64(b, AGXW_G17_WINDOW_SGX, 0x21008u);
        out->queue_stamp = hw_read64(b, AGXW_G17_WINDOW_SGX, 0x21020u);
        out->queue_completed = hw_read64(b, AGXW_G17_WINDOW_SGX, 0x21028u);
    }
    else
    {
        out->flags |= AGXW_G17_STOPPED_QUEUE_SKIPPED;
    }
    out->gmmu_bank = hw_read64(b, AGXW_G17_WINDOW_SGX, 0xd800u);
    out->gmmu_fault_info = hw_read64(b, AGXW_G17_WINDOW_SGX, 0xd8c0u);
    out->gmmu_fault_addr = hw_read64(b, AGXW_G17_WINDOW_SGX, 0xd8c8u);
}

void agxw_g17_boot_read_live(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    if (b != NULL && b->config.g16 != NULL)
    {
        if (out != NULL)
        {
            memset(out, 0, sizeof(*out));
            out->magic = AGXW_G17_STOPPED_MAGIC;
            out->version = AGXW_G17_STOPPED_VERSION;
            out->size = (uint32_t)sizeof(*out);
            out->flags = AGXW_G17_STOPPED_LIVE | AGXW_G17_STOPPED_NOT_RUNNING;
        }
        return;
    }
    if (b != NULL && b->config.is_g15c != 0u)
    {
        agxw_g15_boot_read_live(b, out);
        return;
    }
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
    {
        agxw_g14_v27_2_boot_read_live(b, out);
        return;
    }
    if (b != NULL && b->config.is_g18g != 0u)
    {
        agxw_g18_boot_read_live(b, out);
        return;
    }
    if (b != NULL && b->config.is_g16x != 0u)
    {
        agxw_g16x_boot_read_live(b, out);
        return;
    }
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    out->magic = AGXW_G17_STOPPED_MAGIC;
    out->version = AGXW_G17_STOPPED_VERSION;
    out->size = (uint32_t)sizeof(*out);
    out->flags = AGXW_G17_STOPPED_LIVE;
    if (b == NULL || !b->running || b->faulted || b->powered_off || b->ops.read32 == NULL ||
        b->ops.read64 == NULL)
    {
        out->flags |= AGXW_G17_STOPPED_NOT_RUNNING;
        return;
    }
    for (uint32_t r = 0; r < AGXW_G17_ROLES; r++)
    {
        uint32_t w = r == 0 ? AGXW_G17_WINDOW_GFX : AGXW_G17_WINDOW_GFX1;
        out->cpu_control[r] = hw_read32(b, w, 0x44u);
        out->cpu_status[r] = hw_read32(b, w, 0x48u);
    }
    read_list(b, out);
}

int agxw_g17_boot_set_effort(struct agxw_g17_boot *b, uint32_t effort)
{
    uint8_t *rc;

    if (b != NULL && b->config.g16 != NULL)
        return AGXW_G17_BOOT_ERR_STATE; /* no G16G effort control yet */
    if (b != NULL && b->config.is_g15c != 0u)
        return agxw_g15_boot_set_effort(b, effort);
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_set_effort(b, effort);
    if (b != NULL && b->config.is_g18g != 0u)
        return agxw_g18_boot_set_effort(b, effort);
    if (b != NULL && b->config.is_g16x != 0u)
        return agxw_g16x_boot_set_effort(b, effort);
    if (b == NULL || !b->running || b->faulted || b->powered_off)
        return AGXW_G17_BOOT_ERR_STATE;
    if (effort > AGXW_G17_EFFORT_MAX)
        effort = AGXW_G17_EFFORT_MAX;
    if (b->current_effort == effort)
        return AGXW_G17_BOOT_OK;
    rc = (uint8_t *)b->graph.buffers[AGXW_G17_REGION_C].cpu;
    if (rc == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    /* Write override=0 first, then effort, publishing via full system barrier. */
    {
        const struct region_c_layout *rcl = &region_c_layouts[layout_class(b)];
        st32(rc, rcl->effort_override, 0u);
        if (b->ops.barrier)
            b->ops.barrier(b->ops.context);
        st32(rc, rcl->effort, effort);
        if (b->ops.barrier)
            b->ops.barrier(b->ops.context);
    }
    b->current_effort = effort;
    return AGXW_G17_BOOT_OK;
}

int agxw_g17_boot_set_pstate_cap(struct agxw_g17_boot *b, uint32_t cap_x100,
                                 uint32_t power_cap_mw)
{
    uint8_t *rc;
    const struct region_c_layout *rcl;
    uint32_t def_a, def_c, def_pwr;
    uint32_t cap_a, cap_c, pwr_mw;

    if (b == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    if (b->config.g16 != NULL)
        return AGXW_G17_BOOT_ERR_STATE; /* no G16G P-state or power caps yet (as set_effort) */
    if (b->config.is_g15c != 0u || b->config.is_g14_v27_2 != 0u ||
        b->config.is_g18g != 0u || b->config.is_g16x != 0u)
        return AGXW_G17_BOOT_OK;
    if (!b->running || b->faulted || b->powered_off)
        return AGXW_G17_BOOT_ERR_STATE;
    rc = (uint8_t *)b->graph.buffers[AGXW_G17_REGION_C].cpu;
    if (rc == NULL)
        return AGXW_G17_BOOT_ERR_STATE;

    rcl = &region_c_layouts[layout_class(b)];
    def_a = b->default_pstate_cap_a;
    def_c = b->default_pstate_cap_c;
    def_pwr = b->default_max_power_mw;
    if (def_a == 0u)
    {
        def_a = ld32(rc, rcl->pstate_cap_a);
        def_c = ld32(rc, rcl->pstate_cap_c);
        def_pwr = ld32(rc, rcl->max_power);
        if (def_a == 0u)
            def_a = 1200u;
        if (def_c == 0u)
            def_c = def_a;
        b->default_pstate_cap_a = def_a;
        b->default_pstate_cap_c = def_c;
        b->default_max_power_mw = def_pwr;
        if (b->current_pstate_cap == 0u)
            b->current_pstate_cap = def_a;
        if (b->current_max_power_mw == 0u)
            b->current_max_power_mw = def_pwr;
    }

    if (cap_x100 == 0u || cap_x100 >= def_a)
    {
        cap_a = def_a;
        cap_c = def_c;
    }
    else
    {
        cap_a = ((cap_x100 + 50u) / 100u) * 100u;
        if (cap_a < 100u)
            cap_a = 100u;
        if (cap_a > def_a)
            cap_a = def_a;
        cap_c = cap_a < def_c ? cap_a : def_c;
    }

    if (def_pwr == 0u || power_cap_mw == 0u || power_cap_mw >= def_pwr)
    {
        pwr_mw = def_pwr;
    }
    else
    {
        pwr_mw = power_cap_mw < 3000u ? 3000u : power_cap_mw;
    }

    if (cap_a == b->current_pstate_cap && pwr_mw == b->current_max_power_mw)
        return AGXW_G17_BOOT_OK;

    st32(rc, rcl->pstate_cap_a, cap_a);
    st32(rc, rcl->pstate_cap_b, cap_a);
    st32(rc, rcl->pstate_cap_c, cap_c);
    if (def_pwr != 0u)
        st32(rc, rcl->max_power, pwr_mw);
    clean_poc_if(b, rc + (rcl->max_power & ~63u), 64u);
    if (b->ops.barrier)
        b->ops.barrier(b->ops.context);

    b->current_pstate_cap = cap_a;
    b->current_max_power_mw = pwr_mw;
    return AGXW_G17_BOOT_OK;
}

int agxw_g17_boot_read_perf(const struct agxw_g17_boot *b,
                            struct agxw_g17_perf_snapshot *out)
{
    const uint8_t *sh;
    uint32_t max_ps, act_ps;

    if (b != NULL && b->config.g16 != NULL)
    {
        if (out != NULL)
            memset(out, 0, sizeof(*out));
        return AGXW_G17_BOOT_ERR_STATE;
    }
    if (b != NULL && b->config.is_g15c != 0u)
        return agxw_g15_boot_read_perf(b, out);
    if (b != NULL && b->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_read_perf(b, out);
    if (b != NULL && b->config.is_g18g != 0u)
        return agxw_g18_boot_read_perf(b, out);
    if (b != NULL && b->config.is_g16x != 0u)
        return agxw_g16x_boot_read_perf(b, out);
    if (out == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    if (b == NULL || !b->running || b->faulted || b->powered_off)
        return AGXW_G17_BOOT_ERR_STATE;
    sh = (const uint8_t *)b->graph.buffers[AGXW_G17_SHARED_CLUSTER].cpu;
    if (sh == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    if (b->ops.barrier)
        b->ops.barrier(b->ops.context);

    max_ps = ld32(sh, 0xfc4u);
    if (max_ps > 13u)
        max_ps = 13u;
    act_ps = ld32(sh, 0x526cu);

    out->actual_pstate = act_ps;
    out->tgt_pstate = ld32(sh, 0x5270u);
    out->max_pstate = max_ps;
    out->limiter_mask = ld32(sh, 0x5284u);
    out->limiter_limit = ld32(sh, 0x5288u);
    out->freq_f32_bits = ld32(sh, 0x52dcu);
    out->gpu_power_mw = ld32(sh, 0x5d00u);
    out->temp_c_raw = ld32(sh, 0x754cu);
    out->max_freq_mhz = ld32(sh, 0x74e4u);
    out->effort = b->current_effort;

    if (max_ps >= 1u)
    {
        out->max_voltage_mv = ld32(sh, 0x1008u + max_ps * 0x40u);
        if (act_ps >= 1u && act_ps <= max_ps)
        {
            out->freq_mhz = ld32(sh, 0xfc8u + act_ps * 4u);
            out->voltage_mv = ld32(sh, 0x1008u + act_ps * 0x40u);
        }
        else if (act_ps == 0u)
        {
            out->freq_mhz = 0u;
            out->voltage_mv = ld32(sh, 0x1008u);
        }
    }
    return AGXW_G17_BOOT_OK;
}
