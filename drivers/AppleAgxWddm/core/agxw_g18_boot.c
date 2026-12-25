/* SPDX-License-Identifier: MIT */
/*
 * T8152 / G18G (J804 / J873, 26A428 & 26B123) dual-ASC GPU firmware startup,
 * PMGR2 PSD power sequencing, ASCWrap-v8 post-office RTKit client, generated
 * InitData materialization, report-ring draining, TVB grow replies, and
 * same-boot recovery handshake.
 *
 * Clean-room C11 port of public aurora-silicon/linux
 * drivers/gpu/drm/asahi/g18/{boot/mod.rs,boot/recovery.rs,initdata/mod.rs,regs.rs}
 * (GPL-2.0-only OR MIT, MIT option used).
 */
#include "agxw_g18_boot.h"

#include <string.h>

#define PAGE_BYTES UINT64_C(0x4000)
#define TTB_VALID UINT64_C(1)
#define TTBAT_SLOTS 64u
#define RX_RING AGXW_G17_RX_RING

/* PMGR2 PSD registers (each service has its own 0x100 window). */
#define PSD_STATE 0x80u
#define PSD_REQUEST 0x90u
#define PSD_ACK 0xbcu
#define PSD_STATE_MASK 0x7u
#define PSD_STATE_SGX_ACTIVE 0u
#define PSD_STATE_ASC_ACTIVE 2u
#define PSD_STATE_IDLE 6u

/* SGX identity & boot control (touched ONLY before root publication). */
#define SGX_ID_VERSION 0xd04000u
#define SGX_ID_COUNTS_1 0xd04010u
#define SGX_ID_COUNTS_2 0xd04014u
#define SGX_CORE_MASK_0 0xe01500u
#define SGX_BOOT_CONTROL 0xe90000u

/* ASCWrap v8 wrapper & post-office mailbox registers. */
#define ASC_CPU_CONTROL 0x44u
#define ASC_CPU_STATUS 0x48u
#define ASC_CPU_RUN (1u << 4)
#define MBOX_I2A_RECV0 0x00u
#define MBOX_A2I_SEND0 0x10u
#define MBOX_STATUS 0x20u

/* Handoff magic & offsets. */
#define HANDOFF_MAGIC_AP UINT64_C(0x4b1d000000000002)
#define HANDOFF_MAGIC_FW_V3 UINT64_C(0x4b1d000000000003)
#define HANDOFF_LOCK_AP 0x00u
#define HANDOFF_LOCK_FW 0x04u
#define HANDOFF_TURN 0x08u
#define HANDOFF_MAGIC_FW_OFF 0x20u
#define HANDOFF_MAGIC_AP_OFF 0x28u
#define HANDOFF_ROOT0_OFF 0x30u
#define HANDOFF_ROOT1_OFF 0x38u
#define HANDOFF_ROOT2_OFF 0x40u

/* RTKit protocol constants. */
#define EP_MGMT 0x00u
#define EP_CRASHLOG 0x01u
#define EP_SYSLOG 0x02u
#define EP_DEBUG 0x03u
#define EP_IOREPORT 0x04u
#define EP_OSLOG 0x08u
#define EP_TRACEKIT 0x0au
#define EP_COREANALYTICS 0x07u
#define EP_INITDATA 0x20u
#define EP_CONTROL 0x21u

#define MGMT_HELLO 1u
#define MGMT_HELLO_REPLY 2u
#define MGMT_IOP_PWR_ACK 7u
#define MGMT_EPMAP 8u
#define MGMT_AP_PWR 11u
#define BUFFER_REQUEST 1u
#define SYSLOG_LOG 5u
#define SYSLOG_INIT 8u
#define IOREPORT_ECHO_A 8u
#define IOREPORT_ECHO_B 12u
#define OSLOG_LOG 2u
#define POWER_ON 0x20u
#define RTKIT_MIN_VERSION 11u
#define RTKIT_MAX_VERSION 12u
#define INITDATA_ACK UINT64_C(0x0009000000000000)
#define MSG_EVENTS UINT64_C(0x0042000000000000)

#define MGMT_TYPE(m) ((uint32_t)(((m) >> 52) & 0xffu))
#define OSLOG_TYPE(m) ((uint32_t)(((m) >> 56) & 0xffu))
#define IOVA44 ((UINT64_C(1) << 44) - 1u)
#define IOVA36 ((UINT64_C(1) << 36) - 1u)

/* Report & status_b offsets (g18/fw/initdata.rs). */
#define REPORT_RECORD_SIZE 0x48u
#define REPORT_PRODUCER_OFF 0x20u
#define REPORT_DRAIN_BUDGET 128u
#define EVENT_TYPE_STAMP 1u
#define EVENT_TYPE_RECOVERY 4u
#define EVENT_TYPE_TVB_GROW 6u

#define CONTROL_RECORD_SIZE 0x40u
#define CONTROL_RING_MASK 0xffu
#define DEVCTL_OP_TVB_GROW_REPLY 0x08u
#define DEVCTL_OP_IDLE_POWER_OFF 0x0au

#define STATUS_B_RECOVERY_INFO 0x4298u
#define STATUS_B_RECOVERY_EMITTED 0x4a98u
#define STATUS_B_RECOVERY_SOURCE_COUNT 0x4aa0u
#define STATUS_B_RECOVERY_COMMAND 0x4aa8u
#define STATUS_B_RECOVERY_REASON 0x4aacu
#define STATUS_B_RECOVERY_DETAIL 0x4ab0u
#define STATUS_B_RECOVERY_SLOT_MASK 0x4ab8u
#define STATUS_B_RECOVERY_EPOCH 0x4ad0u
#define STATUS_B_RECOVERY_STATE 0x4ae0u
#define STATUS_B_RECOVERY_HOST 0x4af0u

/* Live DVFS patch offsets inside SHARED (0x10e0..0x1564). */
#define SHARED_DVFS_COUNT 0x10e0u
#define SHARED_DVFS_FREQ 0x10e4u
#define SHARED_DVFS_CORE_MV 0x1124u
#define SHARED_DVFS_SRAM_MV 0x1524u

/* Timeouts (microseconds). */
#define PSD_WAIT_US 1000000u
#define PSD_STEP_US 1000u
#define TX_BOOT_US 12000000u
#define TX_RUN_US 1500000u
#define TX_STEP_US 100u
#define RTKIT_WAIT_US 25000000u
#define RTKIT_STEP_US 500u
#define ACK_WAIT_US 5000000u
#define ACK_STEP_US 1000u
#define CTRL_WAIT_US 10000000u
#define CTRL_STEP_US 1000u
#define HANDOFF_WAIT_US 20000u
#define STOP_WAIT_US 2500000u
#define STOP_STEP_US 1000u
#define RECOVER_HALT_US 2000000u
#define RECOVER_RESET_US 5000000u

static uint32_t ld32(const uint8_t *p, size_t off)
{
    return *(const volatile uint32_t *)(p + off);
}

static uint64_t ld64(const uint8_t *p, size_t off)
{
    return *(const volatile uint64_t *)(p + off);
}

static void st32(uint8_t *p, size_t off, uint32_t v)
{
    *(volatile uint32_t *)(p + off) = v;
}

static void st64(uint8_t *p, size_t off, uint64_t v)
{
    *(volatile uint64_t *)(p + off) = v;
}

static void barrier(const struct agxw_g17_boot *b)
{
    if (b->ops.barrier)
        b->ops.barrier(b->ops.context);
}

static void tlbi_all(const struct agxw_g17_boot *b)
{
    if (b->ops.tlbi_all)
        b->ops.tlbi_all(b->ops.context);
}

static void tlbi_asid(const struct agxw_g17_boot *b, uint32_t asid)
{
    if (b->ops.tlbi_asid)
        b->ops.tlbi_asid(b->ops.context, asid);
    else if (b->ops.tlbi_all)
        b->ops.tlbi_all(b->ops.context);
}

static uint64_t now_ticks(const struct agxw_g17_boot *b)
{
    return b->ops.counter ? b->ops.counter(b->ops.context) : 0u;
}

static int expired(const struct agxw_g17_boot *b, uint64_t start, uint32_t us, uint64_t iter,
                   uint64_t max_iter)
{
    uint64_t tpu = b->ticks_per_us ? b->ticks_per_us : 24u;
    if (iter >= max_iter)
        return 2;
    if ((now_ticks(b) - start) >= (uint64_t)us * tpu)
        return 1;
    return 0;
}

static int fail(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    if (b->trace.status == 0) {
        b->trace.status = status;
        b->trace.failed_stage = b->trace.stage;
        b->trace.detail = detail;
    }
    return status;
}

static uint32_t mbox_window(uint32_t role)
{
    return role == AGXW_G17_ROLE_GFX ? AGXW_G18_WINDOW_MBOX_GFX : AGXW_G18_WINDOW_MBOX_GFX1;
}

static uint32_t wrapper_window(uint32_t role)
{
    return role == AGXW_G17_ROLE_GFX ? AGXW_G17_WINDOW_GFX : AGXW_G17_WINDOW_GFX1;
}

struct agxw_g18_boot_state *agxw_g18_state(struct agxw_g17_boot *b)
{
    return (b != NULL && b->config.is_g18g != 0u) ? (struct agxw_g18_boot_state *)b->g18 : NULL;
}

const struct agxw_g18_boot_state *agxw_g18_state_const(const struct agxw_g17_boot *b)
{
    return (b != NULL && b->config.is_g18g != 0u) ? (const struct agxw_g18_boot_state *)b->g18
                                                  : NULL;
}

uint8_t *agxw_g18_pb_table_cpu(struct agxw_g17_boot *b)
{
    struct agxw_g18_boot_state *s = agxw_g18_state(b);
    return s ? (uint8_t *)s->objects[AGXW_G18_OBJ_PB].cpu : NULL;
}

uint8_t *agxw_g18_uma_table_cpu(struct agxw_g17_boot *b)
{
    struct agxw_g18_boot_state *s = agxw_g18_state(b);
    return s ? (uint8_t *)s->objects[AGXW_G18_OBJ_UMA].cpu : NULL;
}

/* ---- PMGR2 PSD power control (ACK-before-STATE invariant!) ---- */

static int psd_set_state(struct agxw_g17_boot *b, uint32_t window, uint32_t target,
                         uint32_t *out_before, uint32_t *out_after)
{
    uint32_t before = b->ops.read32(b->ops.context, window, PSD_STATE);
    uint64_t start;
    uint32_t after;

    if (out_before)
        *out_before = before;
    if ((before & PSD_STATE_MASK) == target) {
        if (out_after)
            *out_after = before;
        return 0;
    }

    /* Request transition; DO NOT read PSD_STATE (+0x80) during wait because
     * reading +0x80 consumes PSD_ACK (+0xbc) on T8152 PMGR2 hardware! */
    b->ops.write32(b->ops.context, window, PSD_REQUEST, target);
    barrier(b);
    start = now_ticks(b);
    for (uint64_t i = 0;; i++) {
        uint32_t ack = b->ops.read32(b->ops.context, window, PSD_ACK);
        if ((ack & 1u) != 0u)
            break;
        if (expired(b, start, PSD_WAIT_US, i, 200000u)) {
            after = b->ops.read32(b->ops.context, window, PSD_STATE);
            if (out_after)
                *out_after = after;
            return fail(b, AGXW_G17_BOOT_ERR_POWER,
                        ((uint64_t)window << 48) | ((uint64_t)target << 32) | after);
        }
        b->ops.sleep_us(b->ops.context, PSD_STEP_US);
    }
    after = b->ops.read32(b->ops.context, window, PSD_STATE);
    if (out_after)
        *out_after = after;
    if ((after & PSD_STATE_MASK) != target)
        return fail(b, AGXW_G17_BOOT_ERR_POWER,
                    ((uint64_t)window << 48) | ((uint64_t)target << 32) | after);
    return 0;
}

/* ---- Post-office 128-bit mailbox transport ---- */

static void rx_fill(struct agxw_g17_boot *b, uint32_t role)
{
    struct agxw_g17_rx_ring *ring = &b->roles[role].rx;
    uint32_t mw = mbox_window(role);

    if (b->powered_off)
        return;
    while (ring->count < RX_RING) {
        uint64_t lo = 0, hi = 0;
        if (b->ops.rx_pop != NULL) {
            if (!b->ops.rx_pop(b->ops.context, role, &lo, &hi))
                break;
        } else {
            uint32_t st = b->ops.read32(b->ops.context, mw, MBOX_STATUS);
            if ((st & 0xfu) == 0u)
                break;
            b->ops.read128(b->ops.context, mw, MBOX_I2A_RECV0, &lo, &hi);
        }
        {
            uint32_t tail = (ring->head + ring->count) % RX_RING;
            ring->payload[tail] = lo;
            ring->endpoint[tail] = (uint8_t)(hi & 0xffu);
            ring->count++;
        }
    }
}

static void rx_fill_started(struct agxw_g17_boot *b)
{
    for (uint32_t r = 0; r < AGXW_G17_ROLES; r++) {
        if (b->roles[r].cpu_started)
            rx_fill(b, r);
    }
}

static int mbox_send(struct agxw_g17_boot *b, uint32_t role, uint8_t ep, uint64_t payload)
{
    uint32_t mw = mbox_window(role);
    const uint32_t deadline = b->running ? TX_RUN_US : TX_BOOT_US;
    uint64_t start = 0, waited = 0;

    if (b->powered_off)
        return AGXW_G17_BOOT_ERR_STATE;

    while (((b->ops.read32(b->ops.context, mw, MBOX_STATUS) >> 8) & 0xfu) == 0u) {
        if (waited == 0u)
            start = now_ticks(b);
        else if (expired(b, start, deadline, waited, 200000u))
            return fail(b, AGXW_G17_BOOT_ERR_TRANSPORT,
                        ((uint64_t)role << 56) | ((uint64_t)ep << 48) | 0xf011u);
        waited++;
        rx_fill_started(b);
        b->ops.sleep_us(b->ops.context, TX_STEP_US);
    }
    barrier(b);
    b->ops.write128(b->ops.context, mw, MBOX_A2I_SEND0, payload, (uint64_t)ep);
    b->trace.role[role].sent++;
    return 0;
}

/* ---- RTKit protocol (identical endpoints to M5 over v8 post-office) ---- */

static int start_endpoint(struct agxw_g17_boot *b, uint32_t role, uint8_t ep)
{
    b->trace.role[role].started_system_endpoints |= ep < 32u ? (UINT32_C(1) << ep) : 0u;
    return mbox_send(b, role, EP_MGMT,
                     UINT64_C(0x0050000000000000) | ((uint64_t)ep << 32) | 2u);
}

static int buffer_request(struct agxw_g17_boot *b, uint32_t role, uint8_t ep, uint64_t m,
                          struct agxw_g17_buffer_state *state)
{
    struct agxw_g17_role_trace *t = &b->trace.role[role];
    uint64_t size, iova, physical = 0, reply;

    if (ep == EP_OSLOG) {
        size = (m >> 36) & UINT64_C(0xfffff);
        iova = (m & IOVA36) << 12;
    } else {
        size = ((m >> 44) & 0xffu) << 12;
        iova = m & IOVA44;
    }
    t->last_dma_request = m;
    if (size == 0u) {
        t->refused_requests++;
        return 0;
    }
    if (state != NULL && state->set) {
        if (state->request != m) {
            t->refused_requests++;
            return 0;
        }
        physical = state->physical;
    } else {
        if (iova != 0u || state == NULL) {
            t->refused_requests++;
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
    return mbox_send(b, role, ep, reply);
}

static int handle_mgmt(struct agxw_g17_boot *b, uint32_t role, uint64_t m)
{
    struct agxw_g17_role *r = &b->roles[role];
    struct agxw_g17_role_trace *t = &b->trace.role[role];
    int status;

    switch (MGMT_TYPE(m)) {
    case MGMT_HELLO: {
        uint32_t minver = (uint32_t)(m & 0xffffu);
        uint32_t maxver = (uint32_t)((m >> 16) & 0xffffu);
        uint32_t v = maxver < RTKIT_MAX_VERSION ? maxver : RTKIT_MAX_VERSION;
        t->hello = m;
        if (minver > RTKIT_MAX_VERSION || maxver < RTKIT_MIN_VERSION)
            return fail(b, AGXW_G17_BOOT_ERR_PROTOCOL, m);
        t->version = v;
        r->hello_done = 1;
        return mbox_send(b, role, EP_MGMT,
                         ((uint64_t)MGMT_HELLO_REPLY << 52) | ((uint64_t)v << 16) | v);
    }
    case MGMT_EPMAP: {
        uint32_t bitmap = (uint32_t)m;
        uint32_t base = (uint32_t)((m >> 32) & 7u);
        int last = (m & (UINT64_C(1) << 51)) != 0u;
        t->epmap_messages++;
        r->endpoints[base] |= bitmap;
        t->endpoint_bitmap[base] = r->endpoints[base];
        status = mbox_send(b, role, EP_MGMT,
                           UINT64_C(0x0080000000000000) | ((uint64_t)base << 32) |
                               (last ? (UINT64_C(1) << 51) : UINT64_C(1)));
        if (status || !last)
            return status;
        for (uint8_t ep = 1; ep < 0x20u; ep++) {
            if ((r->endpoints[0] & (UINT32_C(1) << ep)) == 0u || ep == EP_COREANALYTICS)
                continue;
            if (ep == EP_CRASHLOG || ep == EP_SYSLOG || ep == EP_DEBUG || ep == EP_IOREPORT ||
                ep == EP_OSLOG || ep == EP_TRACEKIT) {
                if ((status = start_endpoint(b, role, ep)) != 0)
                    return status;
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
        t->unexpected++;
        t->last_unexpected = m;
        t->last_unexpected_endpoint = EP_MGMT;
        return 0;
    }
}

static int handle_msg(struct agxw_g17_boot *b, uint32_t role, uint8_t ep, uint64_t m)
{
    struct agxw_g17_role *r = &b->roles[role];
    struct agxw_g17_role_trace *t = &b->trace.role[role];

    t->received++;
    if (ep >= EP_INITDATA) {
        if (ep == EP_INITDATA && m == INITDATA_ACK) {
            r->acked = 1;
            t->initdata_acked = 1;
            return 0;
        }
        if (ep == EP_INITDATA && m == MSG_EVENTS)
            return 0;
        if (t->app_count < AGXW_G17_TRACE_APP_MESSAGES) {
            t->app[t->app_count] = m;
            t->app_endpoint[t->app_count] = ep;
        }
        t->app_count++;
        return 0;
    }
    switch (ep) {
    case EP_MGMT:
        return handle_mgmt(b, role, m);
    case EP_CRASHLOG:
        if (MGMT_TYPE(m) != BUFFER_REQUEST)
            return 0;
        if (r->crashlog_set) {
            r->crashed = 1;
            t->crashed = 1;
            return fail(b, AGXW_G17_BOOT_ERR_CRASHED, ((uint64_t)role << 63) | (m & IOVA44));
        }
        if ((m & IOVA44) == 0u) {
            struct agxw_g17_buffer_state crash = {0};
            r->crashlog_set = 1;
            return buffer_request(b, role, ep, m, &crash);
        }
        r->crashlog_set = 1;
        t->crashlog_request = m;
        return mbox_send(b, role, ep, m);
    case EP_SYSLOG:
        if (MGMT_TYPE(m) == BUFFER_REQUEST)
            return buffer_request(b, role, ep, m, &r->syslog);
        if (MGMT_TYPE(m) == SYSLOG_LOG) {
            t->syslog_logs++;
            return mbox_send(b, role, ep, m);
        }
        return 0;
    case EP_IOREPORT:
        if (MGMT_TYPE(m) == BUFFER_REQUEST)
            return buffer_request(b, role, ep, m, &r->ioreport);
        if (MGMT_TYPE(m) == IOREPORT_ECHO_A || MGMT_TYPE(m) == IOREPORT_ECHO_B)
            return mbox_send(b, role, ep, m);
        return 0;
    case EP_OSLOG:
        if (OSLOG_TYPE(m) == BUFFER_REQUEST)
            return buffer_request(b, role, ep, m, &r->oslog);
        if (OSLOG_TYPE(m) == OSLOG_LOG)
            t->oslog_logs++;
        return 0;
    default:
        return 0;
    }
}

static int service_mailboxes(struct agxw_g17_boot *b)
{
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++) {
        struct agxw_g17_rx_ring *ring = &b->roles[role].rx;
        if (!b->roles[role].cpu_started)
            continue;
        rx_fill(b, role);
        while (ring->count) {
            uint64_t m = ring->payload[ring->head];
            uint8_t ep = ring->endpoint[ring->head];
            int st;
            ring->head = (ring->head + 1u) % RX_RING;
            ring->count--;
            st = handle_msg(b, role, ep, m);
            if (st != 0)
                return st;
            if (ring->count == 0u)
                rx_fill(b, role);
        }
    }
    return 0;
}

static int rtkit_boot_role(struct agxw_g17_boot *b, uint32_t role)
{
    struct agxw_g17_role *r = &b->roles[role];
    uint64_t start;
    int st;

    start = now_ticks(b);
    for (uint64_t i = 0; !r->epmap_done; i++) {
        if ((st = service_mailboxes(b)) != 0)
            return st;
        if (r->epmap_done)
            break;
        if (expired(b, start, RTKIT_WAIT_US, i, 200000u))
            return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT, 0x100u | role);
        b->ops.sleep_us(b->ops.context, RTKIT_STEP_US);
    }
    start = now_ticks(b);
    for (uint64_t i = 0; !r->iop_ack; i++) {
        if ((st = service_mailboxes(b)) != 0)
            return st;
        if (r->iop_ack)
            break;
        if (expired(b, start, RTKIT_WAIT_US, i, 200000u))
            return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT, 0x200u | role);
        b->ops.sleep_us(b->ops.context, RTKIT_STEP_US);
    }
    r->ap_ack = 0;
    if ((st = mbox_send(b, role, EP_MGMT, ((uint64_t)MGMT_AP_PWR << 52) | POWER_ON)) != 0)
        return st;
    start = now_ticks(b);
    for (uint64_t i = 0; !r->ap_ack; i++) {
        if ((st = service_mailboxes(b)) != 0)
            return st;
        if (r->ap_ack)
            break;
        if (expired(b, start, RTKIT_WAIT_US, i, 200000u))
            return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT, 0x300u | role);
        b->ops.sleep_us(b->ops.context, RTKIT_STEP_US);
    }
    if ((b->trace.role[role].ap_power & 0xffu) != POWER_ON)
        return fail(b, AGXW_G17_BOOT_ERR_PROTOCOL, b->trace.role[role].ap_power);
    return 0;
}

/* ---- ASCWrap v8 CPU start / adopt / stop ---- */

static void cpu_start_or_adopt(struct agxw_g17_boot *b, uint32_t role)
{
    uint32_t w = wrapper_window(role);
    uint32_t v = b->ops.read32(b->ops.context, w, ASC_CPU_CONTROL);
    /* Adopt already-running CPUs without toggling RUN (FAILURE-MODES-g18 F4). */
    if ((v & ASC_CPU_RUN) == 0u)
        b->ops.write32(b->ops.context, w, ASC_CPU_CONTROL, v | ASC_CPU_RUN);
    b->roles[role].cpu_started = 1;
    b->trace.cpu_started_mask |= 1u << role;
}

static void cpu_stop_all(struct agxw_g17_boot *b)
{
    if (b->powered_off)
        return;
    /* Stop GFX (role 0) first, then GFX1 (role 1); clear ONLY BIT(4). */
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++) {
        uint32_t w = wrapper_window(role);
        uint32_t v;
        if (!b->roles[role].cpu_started)
            continue;
        v = b->ops.read32(b->ops.context, w, ASC_CPU_CONTROL);
        b->ops.write32(b->ops.context, w, ASC_CPU_CONTROL, v & ~ASC_CPU_RUN);
        b->trace.cpu_stop_requested_mask |= 1u << role;
    }
}

/* ---- Peterson handoff lock ---- */

static int handoff_lock(struct agxw_g17_boot *b, uint8_t *handoff)
{
    uint64_t start = now_ticks(b);
    st32(handoff, HANDOFF_LOCK_AP, 1u);
    barrier(b);
    st32(handoff, HANDOFF_TURN, 1u);
    barrier(b);
    for (uint64_t i = 0; ld32(handoff, HANDOFF_LOCK_FW) && ld32(handoff, HANDOFF_TURN) == 1u; i++) {
        if (expired(b, start, HANDOFF_WAIT_US, i, 50000u)) {
            st32(handoff, HANDOFF_LOCK_AP, 0u);
            barrier(b);
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        }
        b->ops.stall_us(b->ops.context, 1u);
    }
    return 0;
}

static void handoff_unlock(struct agxw_g17_boot *b, uint8_t *handoff)
{
    barrier(b);
    st32(handoff, HANDOFF_LOCK_AP, 0u);
    barrier(b);
}

/* ---- UAT kernel mapping helper ---- */

static struct ntasi_agx_uat_prot g18_prot_for_class(uint32_t mem_class)
{
    switch (mem_class) {
    case 0u: /* FW_SHARED_RO */
        return (struct ntasi_agx_uat_prot){1, 1, 0, 0, 2, 0, 0};
    case 1u: /* FW_SHARED_RW */
        return (struct ntasi_agx_uat_prot){1, 1, 1, 0, 2, 0, 0};
    case 2u: /* FW_PRIV_RW (cached firmware-private) */
        return (struct ntasi_agx_uat_prot){1, 1, 1, 0, 0, 0, 0};
    case 3u: /* GPU_SHARED_RW (non-global low alias) */
        return (struct ntasi_agx_uat_prot){1, 2, 1, 0, 2, 0, 1};
    case 4u: /* FW_MMIO_RO */
        return (struct ntasi_agx_uat_prot){1, 1, 0, 0, 1, 0, 0};
    default: /* 5u: FW_MMIO_RW */
        return (struct ntasi_agx_uat_prot){1, 1, 1, 0, 1, 0, 0};
    }
}

static int map_contiguous_pages(struct agxw_g17_boot *b, uint64_t va, uint64_t phys, uint32_t pages,
                                uint32_t mem_class)
{
    struct ntasi_agx_uat_prot prot = g18_prot_for_class(mem_class);
    uint64_t chunk_phys[64];
    uint32_t done = 0;

    while (done < pages) {
        uint32_t n = pages - done;
        if (n > 64u)
            n = 64u;
        for (uint32_t i = 0; i < n; i++)
            chunk_phys[i] = phys + (uint64_t)(done + i) * PAGE_BYTES;
        int rc = agxw_kernel_uat_map_pages(&b->mapper, va + (uint64_t)done * PAGE_BYTES,
                                           chunk_phys, n, &prot, b->journal,
                                           AGXW_G17_MAX_OBJECT_PAGES);
        if (rc != 0)
            return fail(b, AGXW_G17_BOOT_ERR_UAT, (uint64_t)(uint32_t)rc);
        done += n;
    }
    return 0;
}

/* ---- Build G18G InitData graph (agxw_g18_generated.h) ---- */

static int build_and_map_graph(struct agxw_g17_boot *b, struct agxw_g18_boot_state *s)
{
    const struct agxw_g18_word_run *runs;
    size_t run_count;
    const size_t map_count = sizeof(g18_mappings) / sizeof(g18_mappings[0]);
    uint8_t *shared_cpu, *priv_cpu, *rc_cpu;

    s->is_26a428 = b->config.g18_26a428 ? 1u : 0u;
    s->is_26c62 =
        (!s->is_26a428 &&
         (b->config.fw_v27_3 != 0u ||
          b->config.regions[AGXW_G17_REGION_DATA_GFX].size == AGXW_G18_DATA_SIZE_GFX_26C62))
            ? 1u
            : 0u;
    s->layout = s->is_26a428 ? &g18_layout_26a428 : &g18_layout_26b123;
    runs = s->is_26a428 ? g18_26a428_words : g18_26b123_words;
    run_count = s->is_26a428 ? (sizeof(g18_26a428_words) / sizeof(g18_26a428_words[0]))
                             : (sizeof(g18_26b123_words) / sizeof(g18_26b123_words[0]));

    for (uint32_t i = 0; i < AGXW_G18_OBJECT_COUNT; i++) {
        uint32_t pages = (uint32_t)((g18_objects[i].size + PAGE_BYTES - 1u) / PAGE_BYTES);
        int rc = b->config.graph_ops.allocate(b->config.graph_ops.context, i, pages,
                                              &s->objects[i]);
        if (rc != 0 || s->objects[i].cpu == NULL || s->objects[i].pages == NULL ||
            s->objects[i].page_count < pages)
            return fail(b, AGXW_G17_BOOT_ERR_GRAPH, i);
        memset(s->objects[i].cpu, 0, (size_t)pages * PAGE_BYTES);
    }

    /* Apply generated InitData word runs. For macOS 27.3 (26C60/26C62,
     * RTKit-3514.60.8), bump ROOT ver_info (+0x40000: 0x83a004c0 -> 0x83a404c0)
     * and shift HwDataA fields >= 0x2718 by +4 bytes for the forced-idle timeout slot. */
    for (size_t i = 0; i < run_count; i++) {
        uint32_t obj = runs[i].object;
        uint32_t off = runs[i].offset;
        uint32_t cnt = runs[i].count;
        uint32_t val = runs[i].value;
        uint8_t *dst;
        if (s->is_26c62 != 0u) {
            if (obj <= 1u && off == 0u)
                val += UINT32_C(0x00040000);
            else if (obj == AGXW_G18_OBJ_SHARED && off >= 0x2718u && off < 0x2880u)
                off += 4u;
        }
        if (obj >= AGXW_G18_OBJECT_COUNT ||
            (uint64_t)off + (uint64_t)cnt * 4u > g18_objects[obj].size)
            return fail(b, AGXW_G17_BOOT_ERR_GRAPH, 0x10000u | (uint64_t)i);
        dst = (uint8_t *)s->objects[obj].cpu;
        for (uint32_t k = 0; k < cnt; k++)
            st32(dst, (size_t)off + (size_t)k * 4u, val);
    }

    shared_cpu = (uint8_t *)s->objects[AGXW_G18_OBJ_SHARED].cpu;
    priv_cpu = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    rc_cpu = (uint8_t *)s->objects[AGXW_G18_OBJ_REGION_C].cpu;

    /* Dynamic live patches required BEFORE root publication: */
    /* 1. Live boot timestamp into SHARED policy block. */
    b->trace.timestamp = now_ticks(b);
    st64(shared_cpu, s->layout->shared_boot_ts, b->trace.timestamp);

    /* 2. Firmware owns KSMFE queue setup (hwdata +0x2724 on 27.2, +0x2728 on 27.3: 1 -> 0). */
    {
        const size_t ksmfe_off = s->is_26c62 != 0u ? 0x2728u : 0x2724u;
        if (ld32(shared_cpu, ksmfe_off) != 1u)
            return fail(b, AGXW_G17_BOOT_ERR_GRAPH, ksmfe_off);
        st32(shared_cpu, ksmfe_off, 0u);
    }

    /* 3. GFX status_a[0] trace mask: 3 (or 0x203 with recovery stall trace). */
    st32(priv_cpu, s->layout->priv_status_a[0],
         (b->config.trace_flags & AGXW_G17_TRACE_RECOVERY) ? 0x203u : 3u);

    /* 4. RegionC +0x9ac progress sampler policy: 0x333 -> 0x232. */
    if (ld32(rc_cpu, 0x9acu) != 0x333u)
        return fail(b, AGXW_G17_BOOT_ERR_GRAPH, 0x9acu);
    st32(rc_cpu, 0x9acu, 0x232u);
    st32(rc_cpu, 0x30u, 0u);
    if (b->config.idle_off_us != 0u)
        st32(rc_cpu, s->is_26a428 ? 0x7c4u : 0x7c8u, b->config.idle_off_us);

    /* 5. Optional live ADT DVFS OPP table patch (J804 MBP vs J873 Mac mini). */
    if (b->config.g18_opp_count > 0u && b->config.g18_opp_count <= 16u) {
        st32(shared_cpu, SHARED_DVFS_COUNT, b->config.g18_opp_count);
        for (uint32_t p = 0; p < b->config.g18_opp_count; p++) {
            st32(shared_cpu, SHARED_DVFS_FREQ + p * 4u, b->config.g18_opp_freq_mhz[p]);
            st32(shared_cpu, SHARED_DVFS_CORE_MV + p * 4u, b->config.g18_opp_core_mv[p]);
            st32(shared_cpu, SHARED_DVFS_SRAM_MV + p * 4u, b->config.g18_opp_sram_mv[p]);
        }
    }

    barrier(b);

    /* Map all 15 objects, 6 low aliases, and 21 MMIO windows into kernel UAT. */
    for (size_t i = 0; i < map_count; i++) {
        const struct agxw_g18_mapping_desc *m = &g18_mappings[i];
        int rc;
        if (m->object == UINT32_MAX) {
            rc = map_contiguous_pages(b, m->va, m->phys, m->pages, m->mem_class);
        } else {
            struct ntasi_agx_uat_prot prot = g18_prot_for_class(m->mem_class);
            rc = agxw_kernel_uat_map_pages(&b->mapper, m->va, s->objects[m->object].pages,
                                           m->pages, &prot, b->journal, AGXW_G17_MAX_OBJECT_PAGES);
            if (rc != 0)
                rc = fail(b, AGXW_G17_BOOT_ERR_UAT, (uint64_t)(uint32_t)rc);
        }
        if (rc != 0)
            return rc;
    }

    b->trace.initdata_root[0] = g18_objects[AGXW_G18_OBJ_PRIMARY_ROOT].va;
    b->trace.initdata_root[1] = g18_objects[AGXW_G18_OBJ_SECONDARY_ROOT].va;
    return 0;
}

/* ---- Report & stats ring draining ---- */

static void drain_stats_rings(struct agxw_g17_boot *b, struct agxw_g18_boot_state *s)
{
    uint8_t *priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    if (priv == NULL)
        return;
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++) {
        size_t sa = s->layout->priv_status_a[role];
        size_t cursor_off = sa + s->layout->stats_cursor;
        size_t ring_off = sa + s->layout->stats_ring;
        for (uint32_t n = 0; n < 64u; n++) {
            uint32_t cons = ld32(priv, cursor_off);
            uint32_t prod = ld32(priv, cursor_off + REPORT_PRODUCER_OFF);
            if (cons >= 256u || prod >= 256u || cons == prod)
                break;
            barrier(b);
            {
                size_t rec = ring_off + (size_t)cons * REPORT_RECORD_SIZE;
                uint32_t tag = ld32(priv, rec);
                if (role == AGXW_G17_ROLE_GFX1) {
                    if (tag == 0x0bu) {
                        s->stats_pstate = ld32(priv, rec + 0x10u);
                        s->stats_samples++;
                    } else if (tag == 0x0cu || tag == 0x11u) {
                        uint32_t mw = ld32(priv, rec + 0x10u);
                        uint32_t temp = ld32(priv, rec + 0x14u);
                        if (mw != 0u)
                            s->stats_power_mw = mw;
                        if (temp != 0u)
                            s->stats_temp_raw = temp;
                        s->stats_samples++;
                    }
                }
            }
            barrier(b);
            st32(priv, cursor_off, (cons + 1u) % 256u);
        }
    }
}

static int drain_reports(struct agxw_g17_boot *b, int *out_recovery)
{
    static const uint32_t capacities[2] = {256u, 512u};
    struct agxw_g18_boot_state *s = agxw_g18_state(b);
    uint8_t *priv;
    int recovery = 0;

    if (out_recovery)
        *out_recovery = 0;
    if (s == NULL)
        return 0;
    priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    if (priv == NULL)
        return 0;

    drain_stats_rings(b, s);

    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++) {
        size_t sa = s->layout->priv_status_a[role];
        for (uint32_t ch = 0; ch < 2u; ch++) {
            size_t cursor_off = sa + s->layout->report_cursor[ch];
            size_t ring_off = sa + s->layout->report_ring[ch];
            uint32_t cap = capacities[ch];

            for (uint32_t n = 0; n < REPORT_DRAIN_BUDGET; n++) {
                uint32_t cons = ld32(priv, cursor_off);
                uint32_t prod = ld32(priv, cursor_off + REPORT_PRODUCER_OFF);
                if (cons >= cap || prod >= cap)
                    return fail(b, AGXW_G17_BOOT_ERR_REPORT,
                                ((uint64_t)role << 48) | ((uint64_t)ch << 40) |
                                    ((uint64_t)prod << 16) | cons);
                if (cons == prod)
                    break;
                barrier(b);
                {
                    size_t rec = ring_off + (size_t)cons * REPORT_RECORD_SIZE;
                    uint32_t type = ld32(priv, rec);
                    if (ch == 0u) {
                        if (role == AGXW_G17_ROLE_GFX && type == EVENT_TYPE_STAMP) {
                            b->signalled[0] |= ld64(priv, rec + 4u);
                            b->signalled[1] |= ld64(priv, rec + 12u);
                        } else if (type == EVENT_TYPE_RECOVERY) {
                            recovery = 1;
                            s->recovery_events++;
                            b->trace.recovery_events++;
                        } else if (type == EVENT_TYPE_TVB_GROW) {
                            struct agxw_g18_tvb_grow_request req;
                            int dup = 0;
                            req.vm_slot = ld32(priv, rec + 4u);
                            req.buffer_slot = ld32(priv, rec + 8u);
                            req.counter = ld32(priv, rec + 0xcu);
                            req.subpipe = ld32(priv, rec + 0x10u);
                            req.halt_count = (uint64_t)ld32(priv, rec + 0x14u) |
                                             ((uint64_t)ld32(priv, rec + 0x18u) << 32);
                            for (uint32_t q = 0; q < s->tvb_count; q++) {
                                if (memcmp(&s->tvb_queue[q], &req, sizeof(req)) == 0)
                                    dup = 1;
                            }
                            if (!dup) {
                                if (s->tvb_count >= AGXW_G18_TVB_GROW_QUEUE)
                                    break; /* leave in ring until caller drains */
                                s->tvb_queue[s->tvb_count++] = req;
                            }
                        }
                    } else {
                        b->trace.trace_records++;
                    }
                    s->report_counts[role][ch]++;
                    b->trace.reports_drained++;
                }
                barrier(b);
                st32(priv, cursor_off, (cons + 1u) % cap);
            }
        }
    }
    if (out_recovery)
        *out_recovery = recovery;
    return 0;
}

static void read_control_counters(const struct agxw_g17_boot *b,
                                  const struct agxw_g18_boot_state *s, uint32_t out[6])
{
    const uint8_t *priv = (const uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    barrier(b);
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++) {
        size_t base = s->layout->priv_grid[role] + s->layout->grid_control;
        out[role * 3u + 0u] = ld32(priv, base + 0x00u);
        out[role * 3u + 1u] = ld32(priv, base + 0x10u);
        out[role * 3u + 2u] = ld32(priv, base + 0x20u);
    }
}

/* ---- Main startup sequence ---- */

static int run_g18_boot(struct agxw_g17_boot *b, struct agxw_g18_boot_state *s)
{
    uint8_t *handoff = b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    uint8_t *ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    uint64_t magic_fw, upper_root, secondary_root;
    uint32_t id_ver, id_cnt1, core_mask, bc_before, bc_after;
    uint32_t counters[6];
    int st, rec = 0;

    /* 1. Power on PMGR2 PSDs in native order: sgx (3) -> gfx1-asc (82) -> gfx-asc (81). */
    b->trace.stage = AGXW_G17_STAGE_POWER;
    if ((st = psd_set_state(b, AGXW_G18_WINDOW_PSD_SGX, PSD_STATE_SGX_ACTIVE,
                            &s->psd_before[0], &s->psd_after[0])) != 0 ||
        (st = psd_set_state(b, AGXW_G18_WINDOW_PSD_GFX1, PSD_STATE_ASC_ACTIVE,
                            &s->psd_before[2], &s->psd_after[2])) != 0 ||
        (st = psd_set_state(b, AGXW_G18_WINDOW_PSD_GFX, PSD_STATE_ASC_ACTIVE,
                            &s->psd_before[1], &s->psd_after[1])) != 0)
        return st;
    b->trace.power_before[0] = s->psd_before[0];
    b->trace.power_before[1] = s->psd_before[1];
    b->trace.power_after[0] = s->psd_after[0];
    b->trace.power_after[1] = s->psd_after[1];
    if (b->ops.on_power_state)
        b->ops.on_power_state(b->ops.context, 1u);

    /* 2. Identity & SGX boot control (ONLY while SGX PSD is proven active,
     *    NEVER touched again after root publication). Read ONLY core_mask word 0! */
    b->trace.stage = AGXW_G17_STAGE_IDENTITY;
    id_ver = b->ops.read32(b->ops.context, AGXW_G17_WINDOW_SGX, SGX_ID_VERSION);
    id_cnt1 = b->ops.read32(b->ops.context, AGXW_G17_WINDOW_SGX, SGX_ID_COUNTS_1);
    core_mask = b->ops.read32(b->ops.context, AGXW_G17_WINDOW_SGX, SGX_CORE_MASK_0);
    b->trace.id_version = id_ver;
    b->trace.id_counts_1 = id_cnt1;
    b->trace.core_masks[0] = core_mask;
    {
        uint32_t active = 0, m = core_mask;
        while (m) {
            active += m & 1u;
            m >>= 1;
        }
        b->trace.total_cores = active ? active : 12u;
    }

    b->trace.stage = AGXW_G17_STAGE_PMGR_BOOT_CONTROL;
    bc_before = b->ops.read32(b->ops.context, AGXW_G17_WINDOW_SGX, SGX_BOOT_CONTROL);
    b->trace.boot_control_before = bc_before;
    if (bc_before != 0x30000u && bc_before != 0x30001u)
        return fail(b, AGXW_G17_BOOT_ERR_BOOT_CONTROL, bc_before);
    b->ops.write32(b->ops.context, AGXW_G17_WINDOW_SGX, SGX_BOOT_CONTROL, bc_before | 1u);
    bc_after = b->ops.read32(b->ops.context, AGXW_G17_WINDOW_SGX, SGX_BOOT_CONTROL);
    b->trace.boot_control_after = bc_after;
    if (bc_after != 0x30001u)
        return fail(b, AGXW_G17_BOOT_ERR_BOOT_CONTROL, bc_after);

    /* 3. Handoff & initial UAT prepare (accept magic_fw 0 or FW_BOOT_MAGIC_V3). */
    b->trace.stage = AGXW_G17_STAGE_UAT_PREPARE;
    magic_fw = ld64(handoff, HANDOFF_MAGIC_FW_OFF);
    if (magic_fw != 0u && magic_fw != HANDOFF_MAGIC_FW_V3)
        return fail(b, AGXW_G17_BOOT_ERR_UAT, magic_fw);
    st64(handoff, HANDOFF_MAGIC_AP_OFF, HANDOFF_MAGIC_AP);
    barrier(b);
    b->trace.root_before_start[0] = ld64(handoff, HANDOFF_ROOT0_OFF);
    b->trace.root_before_start[1] = ld64(handoff, HANDOFF_ROOT1_OFF);
    b->trace.root_before_start[2] = ld64(handoff, HANDOFF_ROOT2_OFF);
    b->trace.lower_root = b->config.lower_root.physical_address;
    st64(ttbs, 0u, b->config.lower_root.physical_address | TTB_VALID);
    barrier(b);

    /* 4. Start (or adopt) GFX1 first, boot RTKit; then GFX, boot RTKit. */
    b->trace.stage = AGXW_G17_STAGE_CPU_START_GFX1;
    cpu_start_or_adopt(b, AGXW_G17_ROLE_GFX1);
    b->trace.stage = AGXW_G17_STAGE_RTKIT_GFX1;
    if ((st = rtkit_boot_role(b, AGXW_G17_ROLE_GFX1)) != 0)
        return st;

    b->trace.stage = AGXW_G17_STAGE_CPU_START_GFX;
    cpu_start_or_adopt(b, AGXW_G17_ROLE_GFX);
    b->trace.stage = AGXW_G17_STAGE_RTKIT_GFX;
    if ((st = rtkit_boot_role(b, AGXW_G17_ROLE_GFX)) != 0)
        return st;

    /* 5. Adopt upper root (NoPeerRoots: fall back to PAGETABLES base if handoff roots == 0). */
    b->trace.stage = AGXW_G17_STAGE_ADOPT_ROOTS;
    barrier(b);
    b->trace.root_adopted[0] = ld64(handoff, HANDOFF_ROOT0_OFF);
    b->trace.root_adopted[1] = ld64(handoff, HANDOFF_ROOT1_OFF);
    b->trace.root_adopted[2] = ld64(handoff, HANDOFF_ROOT2_OFF);
    upper_root = b->config.regions[AGXW_G17_REGION_PAGETABLES].physical;
    if (b->trace.root_adopted[0] != 0u)
        upper_root = b->trace.root_adopted[0] & ~UINT64_C(0x3fff);
    b->trace.upper_root = upper_root;
    st64(ttbs, 8u, upper_root | TTB_VALID);
    barrier(b);

    /* Initialize kernel UAT mapper over lower_root (TTB0) + upper_root (TTB1). */
    {
        struct agxw_kernel_uat_page upper_page;
        struct ntasi_agx_uat_params geometry = {42u, 42u};
        uint8_t *upper_cpu = b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu;
        if (upper_root > b->config.regions[AGXW_G17_REGION_PAGETABLES].physical &&
            upper_root - b->config.regions[AGXW_G17_REGION_PAGETABLES].physical <
                b->config.regions[AGXW_G17_REGION_PAGETABLES].size)
            upper_cpu += (upper_root - b->config.regions[AGXW_G17_REGION_PAGETABLES].physical);
        upper_page.physical_address = upper_root;
        upper_page.cpu_cookie = (uint64_t)(uintptr_t)upper_cpu;
        upper_page.platform_cookie = upper_root;
        agxw_kernel_uat_init(&b->mapper, &b->config.uat_ops);
        if (agxw_kernel_uat_configure_geometry(&b->mapper, &b->config.lower_root, &upper_page,
                                               0, UINT64_MAX - (PAGE_BYTES - 1u), &geometry) != 0)
            return fail(b, AGXW_G17_BOOT_ERR_UAT, upper_root);
    }

    /* 6. Materialize and map G18G InitData graph (15 objects, 6 aliases, 21 MMIO windows). */
    b->trace.stage = AGXW_G17_STAGE_GRAPH_BUILD;
    if ((st = build_and_map_graph(b, s)) != 0)
        return st;

    /* 7. Mirror secondary upper root at PAGETABLES + 0x40000 and TLBI. */
    b->trace.stage = AGXW_G17_STAGE_MIRROR_ROOT;
    secondary_root = b->config.regions[AGXW_G17_REGION_PAGETABLES].physical +
                     AGXW_G17_SECONDARY_ROOT_OFFSET;
    if (b->config.regions[AGXW_G17_REGION_PAGETABLES].size >=
        AGXW_G17_SECONDARY_ROOT_OFFSET + PAGE_BYTES) {
        uint8_t *pt = b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu;
        memcpy(pt + AGXW_G17_SECONDARY_ROOT_OFFSET,
               pt + (upper_root - b->config.regions[AGXW_G17_REGION_PAGETABLES].physical),
               PAGE_BYTES);
        b->trace.secondary_mirrored = 1u;
    }
    (void)secondary_root;
    barrier(b);
    tlbi_all(b);

    /* 8. Publish InitData roots: CRITICAL G18G ORDER = GFX (role 0) FIRST, THEN GFX1 (role 1)! */
    for (uint32_t step = 0; step < 2u; step++) {
        uint32_t role = (step == 0u) ? AGXW_G17_ROLE_GFX : AGXW_G17_ROLE_GFX1;
        uint64_t root_va = b->trace.initdata_root[role];
        int valid = 0;
        uint64_t doorbell = agxw_g17_initdata_doorbell(root_va, &valid);
        uint64_t start;

        b->trace.stage = (role == AGXW_G17_ROLE_GFX) ? AGXW_G17_STAGE_INITDATA_GFX
                                                     : AGXW_G17_STAGE_INITDATA_GFX1;
        if (!valid)
            return fail(b, AGXW_G17_BOOT_ERR_ROOTS, root_va);
        if ((st = start_endpoint(b, role, EP_INITDATA)) != 0 ||
            (st = start_endpoint(b, role, EP_CONTROL)) != 0 ||
            (st = mbox_send(b, role, EP_INITDATA, doorbell)) != 0)
            return st;

        start = now_ticks(b);
        for (uint64_t i = 0; !b->roles[role].acked; i++) {
            if ((st = service_mailboxes(b)) != 0 || (st = drain_reports(b, &rec)) != 0)
                return st;
            if (rec)
                return fail(b, AGXW_G17_BOOT_ERR_REPORT, 0x400u | role);
            if (b->roles[role].acked)
                break;
            b->trace.role[role].ack_polls++;
            if (expired(b, start, ACK_WAIT_US, i, 200000u))
                return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT, 0x400u | role);
            b->ops.sleep_us(b->ops.context, ACK_STEP_US);
        }
    }

    /* 9. Power-transition-end (0x89) to GFX then GFX1; wait for opening records [[1,1,1],[1,1,1]]. */
    b->trace.stage = AGXW_G17_STAGE_OPENINGS;
    read_control_counters(b, s, b->trace.counters_before_openings);
    if ((st = mbox_send(b, AGXW_G17_ROLE_GFX, EP_CONTROL, AGXW_G18_DOORBELL_POWER_END)) != 0 ||
        (st = mbox_send(b, AGXW_G17_ROLE_GFX1, EP_CONTROL, AGXW_G18_DOORBELL_POWER_END)) != 0)
        return st;
    {
        uint64_t start = now_ticks(b);
        for (uint64_t i = 0;; i++) {
            if ((st = service_mailboxes(b)) != 0 || (st = drain_reports(b, &rec)) != 0)
                return st;
            if (rec)
                return fail(b, AGXW_G17_BOOT_ERR_REPORT, 0x500u);
            read_control_counters(b, s, counters);
            if (counters[0] == 1u && counters[1] == 1u && counters[2] == 1u &&
                counters[3] == 1u && counters[4] == 1u && counters[5] == 1u)
                break;
            if (expired(b, start, CTRL_WAIT_US, i, 200000u))
                return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT, 0x500u);
            b->ops.sleep_us(b->ops.context, CTRL_STEP_US);
        }
        memcpy(b->trace.counters_after_openings, counters, sizeof(counters));
    }

    /* 10. Publish IdlePowerOff(0) in primary control ring slot 1 + IDLE_POLICY_WAKE. */
    b->trace.stage = AGXW_G17_STAGE_IDLE_POLICY;
    {
        uint8_t *sh = (uint8_t *)s->objects[AGXW_G18_OBJ_SHARED].cpu;
        uint8_t *priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
        size_t rec_off = s->layout->shared_control[0] + CONTROL_RECORD_SIZE;
        size_t prod_off = s->layout->priv_grid[0] + s->layout->grid_control + 0x20u;
        uint64_t start;

        memset(sh + rec_off, 0, CONTROL_RECORD_SIZE);
        st32(sh, rec_off + 0u, DEVCTL_OP_IDLE_POWER_OFF);
        st32(sh, rec_off + 4u, 0u);
        barrier(b);
        st32(priv, prod_off, 2u);
        barrier(b);
        if ((st = mbox_send(b, AGXW_G17_ROLE_GFX, EP_CONTROL, AGXW_G18_DOORBELL_IDLE_WAKE)) != 0)
            return st;

        start = now_ticks(b);
        for (uint64_t i = 0;; i++) {
            if ((st = service_mailboxes(b)) != 0 || (st = drain_reports(b, &rec)) != 0)
                return st;
            if (rec)
                return fail(b, AGXW_G17_BOOT_ERR_REPORT, 0x600u);
            read_control_counters(b, s, counters);
            if (counters[0] == 2u && counters[1] == 2u && counters[2] == 2u &&
                counters[3] == 1u && counters[4] == 1u && counters[5] == 1u)
                break;
            if (expired(b, start, CTRL_WAIT_US, i, 200000u))
                return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT, 0x600u);
            b->ops.sleep_us(b->ops.context, CTRL_STEP_US);
        }
        memcpy(b->trace.counters_after_idle, counters, sizeof(counters));
    }

    b->trace.stage = AGXW_G17_STAGE_RUNNING;
    return 0;
}

/* ---- Exported boot interface ---- */

int agxw_g18_boot_run(struct agxw_g17_boot *b, const struct agxw_g17_boot_ops *ops,
                      const struct agxw_g17_boot_config *config)
{
    struct agxw_g17_buffer state_buf;
    struct agxw_g18_boot_state *s;
    int st;

    if (b == NULL || ops == NULL || config == NULL || ops->read32 == NULL ||
        ops->write32 == NULL || ops->read128 == NULL || ops->write128 == NULL ||
        ops->sleep_us == NULL || ops->stall_us == NULL || ops->counter == NULL ||
        ops->barrier == NULL || ops->tlbi_all == NULL || config->graph_ops.allocate == NULL ||
        config->regions[AGXW_G17_REGION_HANDOFF].cpu == NULL ||
        config->regions[AGXW_G17_REGION_TTBS].cpu == NULL ||
        config->regions[AGXW_G17_REGION_PAGETABLES].cpu == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (b->attempted)
        return AGXW_G17_BOOT_ERR_STATE;

    memset(b, 0, sizeof(*b));
    b->attempted = 1;
    b->ops = *ops;
    b->config = *config;
    b->roles[AGXW_G17_ROLE_GFX].window = AGXW_G17_WINDOW_GFX;
    b->roles[AGXW_G17_ROLE_GFX1].window = AGXW_G17_WINDOW_GFX1;
    b->trace.magic = AGXW_G17_TRACE_MAGIC;
    b->trace.version = AGXW_G17_TRACE_VERSION;
    b->trace.size = (uint32_t)sizeof(b->trace);
    b->ticks_per_us =
        (config->counter_hz >= 1000000u && config->counter_hz <= 1000000000u)
            ? (uint32_t)(config->counter_hz / 1000000u)
            : 24u;

    memset(&state_buf, 0, sizeof(state_buf));
    {
        uint32_t alloc_pages = (uint32_t)((sizeof(*s) + PAGE_BYTES - 1u) / PAGE_BYTES);
        if (config->graph_ops.allocate(config->graph_ops.context, 99u, alloc_pages, &state_buf) != 0 ||
            state_buf.cpu == NULL || state_buf.page_count < alloc_pages)
            return fail(b, AGXW_G17_BOOT_ERR_GRAPH, 0x99u);
    }
    s = (struct agxw_g18_boot_state *)state_buf.cpu;
    memset(s, 0, sizeof(*s));
    s->self_buf = state_buf;
    s->dynamic_next = AGXW_G18_DYNAMIC_HIGH_START;
    b->g18 = s;

    st = run_g18_boot(b, s);
    if (st == 0) {
        b->running = 1;
        return 0;
    }
    if (b->trace.cpu_started_mask) {
        cpu_stop_all(b);
        b->trace.retained = 1;
    }
    return st;
}

int agxw_g18_boot_poll(struct agxw_g17_boot *b)
{
    int st, rec = 0;
    if (b == NULL || !b->running || b->faulted || b->powered_off)
        return AGXW_G17_BOOT_ERR_STATE;
    if ((st = service_mailboxes(b)) != 0)
        return st;
    if (b->roles[0].crashed || b->roles[1].crashed)
        return AGXW_G17_BOOT_ERR_CRASHED;
    if ((st = drain_reports(b, &rec)) != 0)
        return st;
    return rec ? AGXW_G17_BOOT_ERR_REPORT : 0;
}

int agxw_g18_boot_reports_pending(struct agxw_g17_boot *b)
{
    static const uint32_t caps[2] = {256u, 512u};
    struct agxw_g18_boot_state *s = agxw_g18_state(b);
    uint8_t *priv;
    if (s == NULL || !b->running || b->faulted || b->powered_off)
        return 0;
    priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    if (priv == NULL)
        return 0;
    for (uint32_t role = 0; role < AGXW_G17_ROLES; role++) {
        size_t sa = s->layout->priv_status_a[role];
        for (uint32_t ch = 0; ch < 2u; ch++) {
            size_t cur = sa + s->layout->report_cursor[ch];
            uint32_t cons = ld32(priv, cur);
            uint32_t prod = ld32(priv, cur + REPORT_PRODUCER_OFF);
            if (cons < caps[ch] && prod < caps[ch] && cons != prod)
                return 1;
        }
    }
    return 0;
}

int agxw_g18_boot_reports_need_wake(struct agxw_g17_boot *b)
{
    return agxw_g18_boot_reports_pending(b);
}

int agxw_g18_boot_send_control(struct agxw_g17_boot *b, uint32_t role, uint64_t payload)
{
    if (b == NULL || !b->running || b->faulted || b->powered_off || role >= AGXW_G17_ROLES)
        return AGXW_G17_BOOT_ERR_STATE;
    return mbox_send(b, role, EP_CONTROL, payload);
}

int agxw_g18_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1)
{
    uint8_t *handoff, *ttbs;
    int st;
    if (b == NULL || !b->running || b->faulted || ctx < 5u || ctx >= TTBAT_SLOTS - 1u ||
        ((ttb0 | ttb1) & TTB_VALID) == 0u || (ttb0 >> 48) != ctx || (ttb1 >> 48) != ctx)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    handoff = b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    if ((st = handoff_lock(b, handoff)) != 0)
        return st;
    if (ld64(ttbs, (size_t)ctx * 16u) != 0u || ld64(ttbs, (size_t)ctx * 16u + 8u) != 0u) {
        handoff_unlock(b, handoff);
        return AGXW_G17_BOOT_ERR_BUSY;
    }
    st64(ttbs, (size_t)ctx * 16u, ttb0);
    barrier(b);
    st64(ttbs, (size_t)ctx * 16u + 8u, ttb1);
    barrier(b);
    handoff_unlock(b, handoff);
    tlbi_asid(b, ctx);
    return 0;
}

int agxw_g18_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1)
{
    uint8_t *handoff, *ttbs;
    int st, clear = (ttb0 == 0u && ttb1 == 0u);
    if (b == NULL || !b->running || b->faulted || ctx < 5u || ctx >= TTBAT_SLOTS - 1u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (!clear && ((ttb0 & ttb1 & TTB_VALID) == 0u || (ttb0 >> 48) != ctx || (ttb1 >> 48) != ctx))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (clear && (b->job_contexts & (UINT64_C(1) << ctx)) != 0u)
        return AGXW_G17_BOOT_ERR_BUSY;
    handoff = b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    if ((st = handoff_lock(b, handoff)) != 0)
        return st;
    st64(ttbs, (size_t)ctx * 16u, ttb0);
    barrier(b);
    st64(ttbs, (size_t)ctx * 16u + 8u, ttb1);
    barrier(b);
    handoff_unlock(b, handoff);
    tlbi_asid(b, ctx);
    return 0;
}

int agxw_g18_boot_redirect_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                   uint64_t ttb1)
{
    uint8_t *ttbs;
    int clear = (ttb0 == 0u && ttb1 == 0u);
    if (b == NULL || ctx < 5u || ctx >= TTBAT_SLOTS - 1u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (b->running && !b->faulted)
        return agxw_g18_boot_replace_context(b, ctx, ttb0, ttb1);
    if (!clear && ((ttb0 & ttb1 & TTB_VALID) == 0u || (ttb0 >> 48) != ctx || (ttb1 >> 48) != ctx))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (clear && (b->job_contexts & (UINT64_C(1) << ctx)) != 0u)
        return AGXW_G17_BOOT_ERR_BUSY;
    ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    if (!b->attempted || ttbs == NULL || !(b->faulted || b->trace.retained))
        return AGXW_G17_BOOT_ERR_STATE;
    st64(ttbs, (size_t)ctx * 16u, ttb0);
    barrier(b);
    st64(ttbs, (size_t)ctx * 16u + 8u, ttb1);
    barrier(b);
    tlbi_all(b);
    return 0;
}

void agxw_g18_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    if (b == NULL)
        return;
    (void)fail(b, status, detail);
    b->faulted = 1;
    cpu_stop_all(b);
    b->trace.retained = 1;
}

static int stop_confirm_g18(struct agxw_g17_boot *b, int accept_faulted)
{
    uint64_t start;
    if (b == NULL || !b->attempted || (b->faulted && !accept_faulted) ||
        (!b->running && !b->faulted && b->retained_stop == 0u))
        return AGXW_G17_BOOT_ERR_STATE;
    if (b->retained_stop == 2u)
        return 0;
    b->running = 0;
    b->trace.retained = 1;
    if (b->retained_stop == 0u) {
        b->retained_stop = 1u;
        if (!b->faulted)
            cpu_stop_all(b);
    }
    start = now_ticks(b);
    for (uint64_t i = 0;; i++) {
        uint32_t stopped = 0;
        for (uint32_t r = 0; r < AGXW_G17_ROLES; r++) {
            uint32_t w = wrapper_window(r);
            uint32_t ctl = b->ops.read32(b->ops.context, w, ASC_CPU_CONTROL);
            uint32_t sts = b->ops.read32(b->ops.context, w, ASC_CPU_STATUS);
            b->stop_last[r][0] = ctl;
            b->stop_last[r][1] = sts;
            if ((ctl & ASC_CPU_RUN) == 0u && (sts & 0x01u) == 0u)
                stopped++;
        }
        if (stopped == AGXW_G17_ROLES) {
            b->retained_stop = 2u;
            return 0;
        }
        if (expired(b, start, STOP_WAIT_US, i, 200000u))
            return AGXW_G17_BOOT_ERR_STATE;
        b->ops.sleep_us(b->ops.context, STOP_STEP_US);
    }
}

int agxw_g18_boot_stop_retained(struct agxw_g17_boot *b)
{
    return stop_confirm_g18(b, 0);
}

int agxw_g18_boot_gpu_off(struct agxw_g17_boot *b, struct agxw_g17_gpu_off_result *out)
{
    int st;
    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (b == NULL || out == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (b->powered_off)
        return 0;
    st = stop_confirm_g18(b, 1);
    for (uint32_t r = 0; r < AGXW_G17_ROLES; r++) {
        out->control[r] = b->stop_last[r][0];
        out->status[r] = b->stop_last[r][1];
    }
    if (st != 0) {
        out->step = AGXW_G17_GPU_OFF_STEP_FW_STOP;
        return st;
    }
    if (b->ops.on_power_state)
        b->ops.on_power_state(b->ops.context, 0u);
    /* Reverse native PSD order: gfx-asc (81) -> gfx1-asc (82) -> sgx (3). */
    if ((st = psd_set_state(b, AGXW_G18_WINDOW_PSD_GFX, PSD_STATE_IDLE, NULL, &out->power_gfx)) !=
            0 ||
        (st = psd_set_state(b, AGXW_G18_WINDOW_PSD_GFX1, PSD_STATE_IDLE, NULL, NULL)) != 0 ||
        (st = psd_set_state(b, AGXW_G18_WINDOW_PSD_SGX, PSD_STATE_IDLE, NULL, &out->power_gpx)) !=
            0) {
        out->step = AGXW_G17_GPU_OFF_STEP_POWER;
        return st;
    }
    b->running = 0;
    b->powered_off = 1;
    return 0;
}

int agxw_g18_boot_set_effort(struct agxw_g17_boot *b, uint32_t effort)
{
    struct agxw_g18_boot_state *s = agxw_g18_state(b);
    uint8_t *rc;
    if (s == NULL || !b->running || b->faulted || b->powered_off)
        return AGXW_G17_BOOT_ERR_STATE;
    if (effort > AGXW_G17_EFFORT_MAX)
        effort = AGXW_G17_EFFORT_MAX;
    if (b->current_effort == effort)
        return 0;
    rc = (uint8_t *)s->objects[AGXW_G18_OBJ_REGION_C].cpu;
    if (rc == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    st32(rc, 0xe0u, 0u);
    barrier(b);
    st32(rc, 0xe4u, effort);
    barrier(b);
    b->current_effort = effort;
    return 0;
}

int agxw_g18_boot_read_perf(const struct agxw_g17_boot *b, struct agxw_g17_perf_snapshot *out)
{
    const struct agxw_g18_boot_state *s = agxw_g18_state_const(b);
    const uint8_t *sh;
    uint32_t max_ps, act_ps;
    if (out == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    if (s == NULL || !b->running || b->faulted || b->powered_off)
        return AGXW_G17_BOOT_ERR_STATE;
    sh = (const uint8_t *)s->objects[AGXW_G18_OBJ_SHARED].cpu;
    if (sh == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    barrier(b);
    max_ps = ld32(sh, SHARED_DVFS_COUNT);
    if (max_ps == 0u || max_ps > 16u)
        max_ps = 12u;
    act_ps = s->stats_pstate;
    if (act_ps >= max_ps)
        act_ps = max_ps - 1u;
    out->max_pstate = max_ps;
    out->actual_pstate = act_ps;
    out->tgt_pstate = act_ps;
    out->freq_mhz = ld32(sh, SHARED_DVFS_FREQ + act_ps * 4u);
    out->max_freq_mhz = ld32(sh, SHARED_DVFS_FREQ + (max_ps - 1u) * 4u);
    out->voltage_mv = ld32(sh, SHARED_DVFS_CORE_MV + act_ps * 4u);
    out->max_voltage_mv = ld32(sh, SHARED_DVFS_CORE_MV + (max_ps - 1u) * 4u);
    out->gpu_power_mw = s->stats_power_mw;
    out->temp_c_raw = s->stats_temp_raw;
    out->effort = b->current_effort;
    return 0;
}

/* ZERO host SGX MMIO reads after root publication (FAILURE-MODES-g18 F6)! */
void agxw_g18_boot_read_stopped(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    out->magic = AGXW_G17_STOPPED_MAGIC;
    out->version = AGXW_G17_STOPPED_VERSION;
    out->size = (uint32_t)sizeof(*out);
    if (b == NULL || !b->faulted) {
        out->flags = AGXW_G17_STOPPED_NOT_FAULTED;
        return;
    }
    if (b->powered_off) {
        out->flags = AGXW_G17_STOPPED_POWER_OFF;
        return;
    }
    for (uint32_t r = 0; r < AGXW_G17_ROLES; r++) {
        out->cpu_control[r] = b->ops.read32(b->ops.context, wrapper_window(r), ASC_CPU_CONTROL);
        out->cpu_status[r] = b->ops.read32(b->ops.context, wrapper_window(r), ASC_CPU_STATUS);
    }
    out->flags = AGXW_G17_STOPPED_POWER_OFF; /* Deliberately skip SGX MMIO */
}

void agxw_g18_boot_read_live(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    out->magic = AGXW_G17_STOPPED_MAGIC;
    out->version = AGXW_G17_STOPPED_VERSION;
    out->size = (uint32_t)sizeof(*out);
    out->flags = AGXW_G17_STOPPED_LIVE | AGXW_G17_STOPPED_POWER_OFF;
    if (b == NULL || !b->running || b->faulted || b->powered_off) {
        out->flags |= AGXW_G17_STOPPED_NOT_RUNNING;
        return;
    }
    for (uint32_t r = 0; r < AGXW_G17_ROLES; r++) {
        out->cpu_control[r] = b->ops.read32(b->ops.context, wrapper_window(r), ASC_CPU_CONTROL);
        out->cpu_status[r] = b->ops.read32(b->ops.context, wrapper_window(r), ASC_CPU_STATUS);
    }
}

/* ---- Helpers for agxw_g18_job.c ---- */

int agxw_g18_boot_cl2_counters(struct agxw_g17_boot *b, uint32_t out[3])
{
    struct agxw_g18_boot_state *s = agxw_g18_state(b);
    uint8_t *priv;
    size_t base;
    if (s == NULL || out == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    base = s->layout->priv_grid[0] + s->layout->grid_cl2;
    barrier(b);
    out[0] = ld32(priv, base + 0x00u);
    out[1] = ld32(priv, base + 0x10u);
    out[2] = ld32(priv, base + 0x20u);
    return 0;
}

int agxw_g18_boot_publish_cl2_records(struct agxw_g17_boot *b, const uint8_t records[][24],
                                      uint32_t count, uint32_t *out_producer)
{
    struct agxw_g18_boot_state *s = agxw_g18_state(b);
    uint8_t *sh, *priv;
    uint32_t c[3], head, next;
    size_t prod_off;

    if (s == NULL || records == NULL || count == 0u || count > 4u || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    (void)agxw_g18_boot_cl2_counters(b, c);
    head = c[2] & 0xffu;
    sh = (uint8_t *)s->objects[AGXW_G18_OBJ_SHARED].cpu;
    priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t slot = (head + i) & 0xffu;
        size_t off = s->layout->shared_work_cl2 + (size_t)slot * 24u;
        memcpy(sh + off, records[i], 24u);
    }
    barrier(b);
    next = (head + count) & 0xffu;
    prod_off = s->layout->priv_grid[0] + s->layout->grid_cl2 + 0x20u;
    st32(priv, prod_off, next);
    barrier(b);
    s->cl2_producer = next;
    if (out_producer)
        *out_producer = next;
    return mbox_send(b, AGXW_G17_ROLE_GFX, EP_CONTROL, AGXW_G18_DOORBELL_WORK_CL2);
}

int agxw_g18_boot_take_tvb_grow(struct agxw_g17_boot *b, struct agxw_g18_tvb_grow_request *out)
{
    struct agxw_g18_boot_state *s = agxw_g18_state(b);
    if (s == NULL || out == NULL || s->tvb_count == 0u)
        return 0;
    *out = s->tvb_queue[0];
    for (uint32_t i = 1u; i < s->tvb_count; i++)
        s->tvb_queue[i - 1u] = s->tvb_queue[i];
    s->tvb_count--;
    return 1;
}

int agxw_g18_boot_reply_tvb_grow(struct agxw_g17_boot *b,
                                 const struct agxw_g18_tvb_grow_request *req, int grew)
{
    struct agxw_g18_boot_state *s = agxw_g18_state(b);
    uint32_t c[6], cons, prod, next;
    uint8_t *sh, *priv;
    size_t rec_off, prod_off;

    if (s == NULL || req == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    read_control_counters(b, s, c);
    cons = c[0];
    prod = c[2];
    if (cons > CONTROL_RING_MASK || prod > CONTROL_RING_MASK)
        return AGXW_G17_BOOT_ERR_REPORT;
    next = (prod + 1u) & CONTROL_RING_MASK;
    if (next == cons)
        return AGXW_G17_BOOT_ERR_BUSY;
    sh = (uint8_t *)s->objects[AGXW_G18_OBJ_SHARED].cpu;
    priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    rec_off = s->layout->shared_control[0] + (size_t)prod * CONTROL_RECORD_SIZE;
    memset(sh + rec_off, 0, CONTROL_RECORD_SIZE);
    st32(sh, rec_off + 0x00u, DEVCTL_OP_TVB_GROW_REPLY);
    st32(sh, rec_off + 0x04u, grew ? 1u : 0u);
    st32(sh, rec_off + 0x08u, req->buffer_slot);
    st32(sh, rec_off + 0x0cu, req->vm_slot);
    st32(sh, rec_off + 0x10u, req->counter);
    st32(sh, rec_off + 0x14u, req->subpipe);
    st32(sh, rec_off + 0x18u, (uint32_t)req->halt_count);
    st32(sh, rec_off + 0x1cu, (uint32_t)(req->halt_count >> 32));
    barrier(b);
    prod_off = s->layout->priv_grid[0] + s->layout->grid_control + 0x20u;
    st32(priv, prod_off, next);
    barrier(b);
    s->control_published++;
    b->tvb_grow_replies++;
    return mbox_send(b, AGXW_G17_ROLE_GFX, EP_CONTROL, AGXW_G18_DOORBELL_IDLE_WAKE);
}

int agxw_g18_boot_recovery_word(struct agxw_g17_boot *b, struct agxw_g18_recovery_word *out)
{
    struct agxw_g18_boot_state *s = agxw_g18_state(b);
    uint8_t *priv;
    size_t sb;
    if (s == NULL || out == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    sb = s->layout->priv_status_b;
    barrier(b);
    out->epoch = ld64(priv, sb + STATUS_B_RECOVERY_EPOCH);
    out->state = ld32(priv, sb + STATUS_B_RECOVERY_STATE);
    out->host = ld32(priv, sb + STATUS_B_RECOVERY_HOST);
    return 0;
}

int agxw_g18_boot_publish_queue_progress(struct agxw_g17_boot *b, uint32_t qid, uint32_t valid,
                                         uint64_t stamp)
{
    struct agxw_g18_boot_state *s = agxw_g18_state(b);
    uint8_t *sh;
    size_t off;
    if (s == NULL || qid >= 128u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    sh = (uint8_t *)s->objects[AGXW_G18_OBJ_SHARED].cpu;
    off = s->layout->shared_block_800 + (size_t)qid * 0x10u;
    st32(sh, off + 0u, valid);
    st32(sh, off + 4u, 0u);
    st32(sh, off + 8u, (uint32_t)stamp);
    st32(sh, off + 12u, (uint32_t)(stamp >> 32));
    barrier(b);
    return 0;
}

static void capture_recovery_cause(struct agxw_g17_boot *b, struct agxw_g18_boot_state *s)
{
    uint8_t *priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    uint8_t *sh = (uint8_t *)s->objects[AGXW_G18_OBJ_SHARED].cpu;
    size_t sb = s->layout->priv_status_b;
    struct agxw_g18_recovery_cause *c = &s->last_cause;

    memset(c, 0, sizeof(*c));
    barrier(b);
    c->emitted = ld32(priv, sb + STATUS_B_RECOVERY_EMITTED);
    c->source_count = ld32(priv, sb + STATUS_B_RECOVERY_SOURCE_COUNT);
    c->command = ld32(priv, sb + STATUS_B_RECOVERY_COMMAND);
    c->reason = ld32(priv, sb + STATUS_B_RECOVERY_REASON);
    c->detail = ld64(priv, sb + STATUS_B_RECOVERY_DETAIL);
    c->slot_mask = ld64(priv, sb + STATUS_B_RECOVERY_SLOT_MASK);
    for (uint32_t i = 0; i < 256u; i++) {
        if ((ld64(priv, sb + STATUS_B_RECOVERY_INFO + (size_t)i * 8u) & 1u) != 0u)
            c->valid_entries++;
    }
    for (uint32_t i = 0; i < 26u; i++)
        c->request[i] = ld32(sh, s->layout->shared_block_68 + (size_t)i * 4u);
}

int agxw_g18_boot_recover(struct agxw_g17_boot *b, int request_host,
                          void (*on_halted)(void *ctx), void *ctx)
{
    struct agxw_g18_boot_state *s = agxw_g18_state(b);
    struct agxw_g18_recovery_word w;
    uint8_t *priv;
    size_t state_off;
    uint64_t start;
    int st, rec = 0;

    if (s == NULL || !b->running || b->faulted || b->powered_off)
        return AGXW_G17_BOOT_ERR_STATE;
    priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    state_off = s->layout->priv_status_b + STATUS_B_RECOVERY_STATE;

    (void)agxw_g18_boot_recovery_word(b, &w);
    if (request_host && w.state == 0u) {
        uint64_t msg = AGXW_G18_DOORBELL_HOST_RECOVER | (w.epoch & UINT64_C(0xfffffffffff));
        if ((st = mbox_send(b, AGXW_G17_ROLE_GFX, EP_CONTROL, msg)) != 0) {
            s->recoveries_failed++;
            return st;
        }
    }
    if (w.state == 0u) {
        start = now_ticks(b);
        for (uint64_t i = 0;; i++) {
            if ((st = service_mailboxes(b)) != 0 || (st = drain_reports(b, &rec)) != 0) {
                s->recoveries_failed++;
                return st;
            }
            (void)agxw_g18_boot_recovery_word(b, &w);
            if (w.state != 0u)
                break;
            if (expired(b, start, RECOVER_HALT_US, i, 200000u)) {
                s->recoveries_failed++;
                return AGXW_G17_BOOT_ERR_TIMEOUT;
            }
            b->ops.sleep_us(b->ops.context, 1000u);
        }
    }
    if (w.state == 1u) {
        capture_recovery_cause(b, s);
        if (on_halted)
            on_halted(ctx);
        barrier(b);
        st32(priv, state_off, 2u);
        barrier(b);
        w.state = 2u;
    }
    if (w.state == 2u) {
        start = now_ticks(b);
        for (uint64_t i = 0;; i++) {
            if ((st = service_mailboxes(b)) != 0 || (st = drain_reports(b, &rec)) != 0) {
                s->recoveries_failed++;
                return st;
            }
            (void)agxw_g18_boot_recovery_word(b, &w);
            if (w.state != 2u)
                break;
            if (expired(b, start, RECOVER_RESET_US, i, 200000u)) {
                s->recoveries_failed++;
                return AGXW_G17_BOOT_ERR_TIMEOUT;
            }
            b->ops.sleep_us(b->ops.context, 1000u);
        }
    }
    if (w.state != 3u) {
        s->recoveries_failed++;
        return AGXW_G17_BOOT_ERR_REPORT;
    }
    barrier(b);
    st32(priv, state_off, 0u);
    barrier(b);
    (void)service_mailboxes(b);
    (void)drain_reports(b, &rec);
    s->last_recovery_epoch = w.epoch;
    s->recoveries_ok++;
    return 0;
}
