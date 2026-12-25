/* SPDX-License-Identifier: MIT */
/*
 * J313 (T8103, Apple M1 G13G, macOS 27.2.1 / 26B131 / RTKit v12)
 * single-ASC GPU firmware startup and runtime transport, polled and WDK-free.
 *
 * Ported from Linux's hardware-verified g14_v27_2 backend
 * (GPL-2.0-only OR MIT, MIT option used):
 *   - drivers/gpu/drm/asahi/gpu/v27_2.rs
 *   - drivers/gpu/drm/asahi/g14_v27_2.rs
 *   - drivers/gpu/drm/asahi/g14_v27_2_abi.rs
 *   - drivers/gpu/drm/asahi/hw/t8103.rs
 *   - drivers/gpu/drm/asahi/mmu.rs (FirmwareWindow)
 */
#include "agxw_g14_v27_2_boot.h"
#include "agxw_g14_v27_2_abi.h"

#include <string.h>

/* ---- Constants & Wait Budgets ------------------------------------------------------ */

#define PAGE_SIZE UINT64_C(0x4000)
#define PAGE_MASK UINT64_C(0x3fff)
#define TTB_VALID UINT64_C(1)
#define CONTEXT_MIN 1u
#define CONTEXT_MAX 63u

#define WAIT_POWER_US UINT32_C(5000)
#define WAIT_HANDOFF_US UINT32_C(20000)
#define WAIT_TX_BOOT_US UINT32_C(12000000)
#define WAIT_TX_RUN_US UINT32_C(1500000)
#define WAIT_RTKIT_US UINT32_C(25000000)
#define WAIT_INITDATA_US UINT32_C(5000000)
#define WAIT_IDLE_POLICY_US UINT32_C(5000000)
#define WAIT_INSTALL_US UINT32_C(5000000)
#define WAIT_BOOT_JOB_US UINT32_C(5000000)
#define WAIT_RETAINED_US UINT32_C(2500000)
#define WAIT_RECOVERY_PHASE1_US UINT32_C(500000)
#define WAIT_RECOVERY_PHASE3_US UINT32_C(2000000)
#define WAIT_SLEEP_ACK_US UINT32_C(500000)

/* UAT protection tables (Linux pgtable.rs mod prot, verified vs agx_uat.h):
 * struct ntasi_agx_uat_prot { os, ap, uxn, pxn, attridx, sh, ng }. */
static const struct ntasi_agx_uat_prot g14v27_prot_table[7] = {
    /* 0: PROT_FW_PRIV_RW       */ {.os = 1u, .ap = 1u, .uxn = 1u, .pxn = 0u, .attridx = 0u, .sh = 0u, .ng = 0u},
    /* 1: PROT_FW_SHARED_RW     */ {.os = 1u, .ap = 1u, .uxn = 1u, .pxn = 0u, .attridx = 2u, .sh = 0u, .ng = 0u},
    /* 2: PROT_FW_SHARED_RO     */ {.os = 1u, .ap = 1u, .uxn = 0u, .pxn = 0u, .attridx = 2u, .sh = 0u, .ng = 0u},
    /* 3: PROT_GPU_FW_SHARED_RW */ {.os = 1u, .ap = 0u, .uxn = 1u, .pxn = 1u, .attridx = 2u, .sh = 0u, .ng = 0u},
    /* 4: PROT_GPU_SHARED_RW    */ {.os = 1u, .ap = 2u, .uxn = 1u, .pxn = 0u, .attridx = 2u, .sh = 0u, .ng = 1u},
    /* 5: PROT_FW_MMIO_RW       */ {.os = 1u, .ap = 1u, .uxn = 1u, .pxn = 0u, .attridx = 1u, .sh = 0u, .ng = 0u},
    /* 6: PROT_FW_MMIO_RO       */ {.os = 1u, .ap = 1u, .uxn = 0u, .pxn = 0u, .attridx = 1u, .sh = 0u, .ng = 0u},
};

/* ---- Unaligned LE helpers (strict-alignment safe) ---------------------------------- */

static uint32_t ld32(const uint8_t *p, size_t off)
{
    uint32_t v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static uint64_t ld64(const uint8_t *p, size_t off)
{
    uint64_t v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static void st16(uint8_t *p, size_t off, uint16_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

static void st32(uint8_t *p, size_t off, uint32_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

static void st8(uint8_t *p, size_t off, uint8_t v)
{
    p[off] = v;
}

static void st64(uint8_t *p, size_t off, uint64_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

static uint32_t popcount32(uint32_t v)
{
    uint32_t n = 0u;
    for (; v != 0u; v &= v - 1u)
        n++;
    return n;
}

/* ---- Platform callback wrappers ---------------------------------------------------- */

static void barrier(struct agxw_g17_boot *b)
{
    if (b->ops.barrier != NULL)
        b->ops.barrier(b->ops.context);
}

static void clean_poc(struct agxw_g17_boot *b, const void *ptr, size_t len)
{
    if (b->ops.clean_poc != NULL && ptr != NULL && len != 0u)
        b->ops.clean_poc(b->ops.context, ptr, len);
}

static void hw_tlbi_all(struct agxw_g17_boot *b)
{
    if (b->powered_off)
    {
        b->refused_after_off++;
        return;
    }
    if (b->ops.tlbi_all != NULL)
        b->ops.tlbi_all(b->ops.context);
}

static void hw_tlbi_asid(struct agxw_g17_boot *b, uint32_t asid)
{
    if (b->powered_off)
    {
        b->refused_after_off++;
        return;
    }
    if (b->ops.tlbi_asid != NULL)
        b->ops.tlbi_asid(b->ops.context, asid);
    else if (b->ops.tlbi_all != NULL)
        b->ops.tlbi_all(b->ops.context);
}

static uint32_t reg32(struct agxw_g17_boot *b, uint32_t win, uint32_t off)
{
    if (b->powered_off)
    {
        b->refused_after_off++;
        return 0u;
    }
    return b->ops.read32(b->ops.context, win, off);
}

static void wreg32(struct agxw_g17_boot *b, uint32_t win, uint32_t off, uint32_t val)
{
    if (b->powered_off)
    {
        b->refused_after_off++;
        return;
    }
    b->ops.write32(b->ops.context, win, off, val);
}

static uint64_t reg64(struct agxw_g17_boot *b, uint32_t win, uint32_t off)
{
    if (b->powered_off)
    {
        b->refused_after_off++;
        return 0u;
    }
    return b->ops.read64(b->ops.context, win, off);
}

static void wreg64(struct agxw_g17_boot *b, uint32_t win, uint32_t off, uint64_t val)
{
    if (b->powered_off)
    {
        b->refused_after_off++;
        return;
    }
    b->ops.write64(b->ops.context, win, off, val);
}

static uint64_t now_ticks(struct agxw_g17_boot *b)
{
    return (b->ops.counter != NULL) ? b->ops.counter(b->ops.context) : 0u;
}

static uint64_t elapsed_us(struct agxw_g17_boot *b, uint64_t start)
{
    uint64_t cur = now_ticks(b);
    uint64_t tpu = b->ticks_per_us != 0u ? (uint64_t)b->ticks_per_us : 24u;
    return cur > start ? (cur - start) / tpu : 0u;
}

static void sleep_step(struct agxw_g17_boot *b, uint32_t us)
{
    if (b->ops.sleep_us != NULL)
        b->ops.sleep_us(b->ops.context, us);
}

static void stall_step(struct agxw_g17_boot *b, uint32_t us)
{
    if (b->ops.stall_us != NULL)
        b->ops.stall_us(b->ops.context, us);
    else if (b->ops.sleep_us != NULL)
        b->ops.sleep_us(b->ops.context, us);
}

/* ---- Handoff Dekker Lock (ctx 1..63 TTBAT synchronization) ------------------------- */

static int handoff_lock(struct agxw_g17_boot *b)
{
    uint8_t *h = b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    uint64_t t0;
    uint32_t iter;

    if (h == NULL)
        return AGXW_G17_BOOT_ERR_STATE;

    *(volatile uint8_t *)(h + G14V27_HANDOFF_LOCK_AP_OFF) = 1u;
    *(volatile uint32_t *)(h + G14V27_HANDOFF_TURN_OFF) = 1u;
    clean_poc(b, h + G14V27_HANDOFF_LOCK_AP_OFF, 16u);
    barrier(b);

    t0 = now_ticks(b);
    for (iter = 0u; iter < 50000u; iter++)
    {
        uint8_t fw_lock = *(volatile uint8_t *)(h + G14V27_HANDOFF_LOCK_FW_OFF);
        uint32_t turn = *(volatile uint32_t *)(h + G14V27_HANDOFF_TURN_OFF);
        if (fw_lock == 0u || turn != 1u)
            return 0;
        if (elapsed_us(b, t0) >= WAIT_HANDOFF_US)
            break;
        stall_step(b, 1u);
    }

    *(volatile uint8_t *)(h + G14V27_HANDOFF_LOCK_AP_OFF) = 0u;
    clean_poc(b, h + G14V27_HANDOFF_LOCK_AP_OFF, 16u);
    barrier(b);
    return AGXW_G17_BOOT_ERR_TIMEOUT;
}

static void handoff_unlock(struct agxw_g17_boot *b)
{
    uint8_t *h = b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    if (h == NULL)
        return;
    barrier(b);
    h[G14V27_HANDOFF_LOCK_AP_OFF] = 0u;
    clean_poc(b, h + G14V27_HANDOFF_LOCK_AP_OFF, 16u);
    barrier(b);
}

/* ---- Single-ASC Mailbox & RTKit v12 Transport -------------------------------------- */

static int rx_pop_hw(struct agxw_g17_boot *b, uint8_t *ep_out, uint64_t *payload_out)
{
    uint64_t low = 0u, high = 0u;
    if (b->powered_off)
        return 0;
    if (b->ops.rx_pop != NULL)
    {
        if (!b->ops.rx_pop(b->ops.context, AGXW_G17_ROLE_GFX, &low, &high))
            return 0;
    }
    else
    {
        uint32_t ctrl = reg32(b, AGXW_G17_WINDOW_GFX, G14V27_MBOX_I2A_CONTROL);
        if ((ctrl & G14V27_MBOX_EMPTY) != 0u)
            return 0;
        low = reg64(b, AGXW_G17_WINDOW_GFX, G14V27_MBOX_I2A_RECV0);
        high = reg64(b, AGXW_G17_WINDOW_GFX, G14V27_MBOX_I2A_RECV1);
    }
    *ep_out = (uint8_t)(high & 0xffu);
    *payload_out = low;
    return 1;
}

static int rx_push_ring(struct agxw_g17_role *r, uint8_t ep, uint64_t payload)
{
    if (r->rx.count >= AGXW_G17_RX_RING)
        return -1;
    {
        uint32_t idx = (r->rx.head + r->rx.count) % AGXW_G17_RX_RING;
        r->rx.endpoint[idx] = ep;
        r->rx.payload[idx] = payload;
        r->rx.count++;
    }
    return 0;
}

static int rx_fill(struct agxw_g17_boot *b)
{
    struct agxw_g17_role *r = &b->roles[AGXW_G17_ROLE_GFX];
    uint8_t ep = 0u;
    uint64_t payload = 0u;
    uint32_t guard;

    for (guard = 0u; guard < 128u && r->rx.count < AGXW_G17_RX_RING; guard++)
    {
        if (!rx_pop_hw(b, &ep, &payload))
            break;
        if (rx_push_ring(r, ep, payload) != 0)
            return AGXW_G17_BOOT_ERR_TRANSPORT;
    }
    return 0;
}

static int tx_send(struct agxw_g17_boot *b, uint8_t ep, uint64_t payload, uint32_t budget_us)
{
    uint64_t t0 = now_ticks(b);
    uint32_t iter;

    if (b->powered_off)
    {
        b->refused_after_off++;
        return AGXW_G17_BOOT_ERR_STATE;
    }

    for (iter = 0u; iter < 500000u; iter++)
    {
        uint32_t ctrl = reg32(b, AGXW_G17_WINDOW_GFX, G14V27_MBOX_A2I_CONTROL);
        if ((ctrl & G14V27_MBOX_FULL) == 0u)
        {
            barrier(b);
            wreg64(b, AGXW_G17_WINDOW_GFX, G14V27_MBOX_A2I_SEND0, payload);
            wreg64(b, AGXW_G17_WINDOW_GFX, G14V27_MBOX_A2I_SEND1, (uint64_t)ep);
            b->trace.role[AGXW_G17_ROLE_GFX].sent++;
            return 0;
        }
        (void)rx_fill(b);
        if (elapsed_us(b, t0) >= budget_us)
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        stall_step(b, 10u);
    }
    return AGXW_G17_BOOT_ERR_TIMEOUT;
}

static int handle_rtkit_buffer_req(struct agxw_g17_boot *b, uint8_t ep, uint64_t msg,
                                   struct agxw_g17_buffer_state *st)
{
    uint64_t n_pages = (msg >> 44) & 0xffu;
    uint64_t dva = msg & ((UINT64_C(1) << 44) - 1u);
    uint64_t reply = msg;

    if (dva == 0u)
    {
        /* Coprocessor asks AP to allocate coherent DMA buffer (size in 16 KiB pages). */
        uint64_t size = (n_pages != 0u ? n_pages : 1u) * PAGE_SIZE;
        uint64_t pa = 0u;
        if (b->ops.alloc_dma == NULL ||
            b->ops.alloc_dma(b->ops.context, AGXW_G17_ROLE_GFX, ep, size, &pa) != 0 ||
            pa == 0u)
            return AGXW_G17_BOOT_ERR_DMA;
        st->physical = pa;
        st->size = size;
        st->request = msg;
        st->set = 1u;
        reply = (msg & ~((UINT64_C(1) << 44) - 1u)) | (pa & ((UINT64_C(1) << 44) - 1u));
        return tx_send(b, ep, reply, WAIT_TX_BOOT_US);
    }
    /* COPROC_PLACES_BUFFERS (dva != 0): firmware placed the buffer itself — echo back. */
    st->physical = dva;
    st->size = (n_pages != 0u ? n_pages : 1u) * PAGE_SIZE;
    st->request = msg;
    st->set = 1u;
    return tx_send(b, ep, reply, WAIT_TX_BOOT_US);
}

static int process_rx_message(struct agxw_g17_boot *b, uint8_t ep, uint64_t msg)
{
    struct agxw_g17_role *r = &b->roles[AGXW_G17_ROLE_GFX];
    struct agxw_g17_role_trace *rt = &b->trace.role[AGXW_G17_ROLE_GFX];
    uint32_t mtype = (uint32_t)((msg >> 52) & 0xffu);

    rt->received++;

    if (ep == G14V27_EP_MGMT)
    {
        if (mtype == G14V27_MGMT_HELLO)
        {
            uint32_t min_v = (uint32_t)(msg & 0xffffu);
            uint32_t max_v = (uint32_t)((msg >> 16) & 0xffffu);
            uint32_t want = max_v < G14V27_RTKIT_MAX_VER ? max_v : G14V27_RTKIT_MAX_VER;
            uint64_t reply;
            if (max_v < G14V27_RTKIT_MIN_VER || min_v > G14V27_RTKIT_MAX_VER)
                return AGXW_G17_BOOT_ERR_PROTOCOL;
            rt->hello = msg;
            rt->version = want;
            r->hello_done = 1u;
            reply = ((uint64_t)G14V27_MGMT_HELLO_REPLY << 52) | ((uint64_t)want << 16) | want;
            return tx_send(b, G14V27_EP_MGMT, reply, WAIT_TX_BOOT_US);
        }
        if (mtype == G14V27_MGMT_EPMAP)
        {
            uint32_t base = (uint32_t)((msg >> 32) & 0x7u);
            uint32_t bitmap = (uint32_t)(msg & 0xffffffffu);
            int last = ((msg >> 51) & 1u) != 0u;
            uint64_t reply;
            r->endpoints[base] |= bitmap;
            rt->endpoint_bitmap[base] |= bitmap;
            rt->epmap_messages++;
            reply = ((uint64_t)G14V27_MGMT_EPMAP_REPLY << 52) | ((uint64_t)base << 32) |
                    (last ? (UINT64_C(1) << 51) : UINT64_C(1));
            if (tx_send(b, G14V27_EP_MGMT, reply, WAIT_TX_BOOT_US) != 0)
                return AGXW_G17_BOOT_ERR_TRANSPORT;
            if (last)
                r->epmap_done = 1u;
            return 0;
        }
        if (mtype == G14V27_MGMT_SET_IOP_PWR_ACK)
        {
            r->iop_ack = 1u;
            rt->iop_power = (uint32_t)(msg & 0xffffu);
            return 0;
        }
        if (mtype == G14V27_MGMT_SET_AP_PWR_ACK)
        {
            r->ap_ack = 1u;
            rt->ap_power = (uint32_t)(msg & 0xffffu);
            return 0;
        }
        return 0;
    }

    if (ep == G14V27_EP_CRASHLOG)
    {
        if (mtype == G14V27_RTKIT_BUF_REQUEST)
        {
            r->crashlog_set = 1u;
            rt->crashlog_request = msg;
            rt->crashlog_matches_view = 1u;
            /* COPROC_PLACES_BUFFERS: echo buffer request if dva != 0, else allocate */
            return handle_rtkit_buffer_req(b, ep, msg, &r->ioreport);
        }
        r->crashed = 1u;
        rt->crashed = 1u;
        return AGXW_G17_BOOT_ERR_CRASHED;
    }

    if (ep == G14V27_EP_DEBUG || ep == 0x0au)
    {
        if (mtype == G14V27_RTKIT_BUF_REQUEST)
            return handle_rtkit_buffer_req(b, ep, msg, &r->ioreport);
        return tx_send(b, ep, msg, WAIT_TX_RUN_US);
    }

    if (ep == G14V27_EP_SYSLOG)
    {
        if (mtype == G14V27_RTKIT_BUF_REQUEST)
            return handle_rtkit_buffer_req(b, ep, msg, &r->syslog);
        rt->syslog_logs++;
        return tx_send(b, ep, msg, WAIT_TX_RUN_US);
    }

    if (ep == G14V27_EP_IOREPORT)
    {
        if (mtype == G14V27_RTKIT_BUF_REQUEST)
            return handle_rtkit_buffer_req(b, ep, msg, &r->ioreport);
        return tx_send(b, ep, msg, WAIT_TX_RUN_US);
    }

    if (ep == G14V27_EP_OSLOG)
    {
        if (mtype == G14V27_RTKIT_BUF_REQUEST)
            return handle_rtkit_buffer_req(b, ep, msg, &r->oslog);
        rt->oslog_logs++;
        return tx_send(b, ep, msg, WAIT_TX_RUN_US);
    }

    if (ep == G14V27_EP_FIRMWARE || ep == G14V27_EP_DOORBELL)
    {
        if (rt->app_count < AGXW_G17_TRACE_APP_MESSAGES)
        {
            rt->app[rt->app_count] = msg;
            rt->app_endpoint[rt->app_count] = ep;
            rt->app_count++;
        }
        return 0;
    }

    rt->unexpected++;
    rt->last_unexpected = msg;
    rt->last_unexpected_endpoint = ep;
    return 0;
}

static int drain_mailbox(struct agxw_g17_boot *b)
{
    struct agxw_g17_role *r = &b->roles[AGXW_G17_ROLE_GFX];
    int st;

    st = rx_fill(b);
    if (st != 0)
        return st;
    while (r->rx.count > 0u)
    {
        uint8_t ep = r->rx.endpoint[r->rx.head];
        uint64_t payload = r->rx.payload[r->rx.head];
        r->rx.head = (r->rx.head + 1u) % AGXW_G17_RX_RING;
        r->rx.count--;
        st = process_rx_message(b, ep, payload);
        if (st != 0)
            return st;
        (void)rx_fill(b);
    }
    return 0;
}

static int start_rtkit_ep(struct agxw_g17_boot *b, uint8_t ep)
{
    uint64_t msg = ((uint64_t)G14V27_MGMT_STARTEP << 52) | ((uint64_t)ep << 32) |
                   (UINT64_C(2) << 0);
    return tx_send(b, G14V27_EP_MGMT, msg, WAIT_TX_BOOT_US);
}

static int has_ep(const struct agxw_g17_role *r, uint8_t ep)
{
    return (r->endpoints[ep / 32u] & (UINT32_C(1) << (ep % 32u))) != 0u;
}

/* ---- UAT 39/40 Helpers & L2 Mirroring into shared_l2 ------------------------------- */

int agxw_g14_v27_2_boot_mirror_l2(struct agxw_g17_boot *b)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    uint8_t *upper_root;
    uint8_t *shared_l2;
    uint8_t *l2_cpu;
    uint64_t l1_ent;
    uint64_t l2_pa;
    struct agxw_kernel_uat_page l2_page;
    uint64_t pa_mask;
    uint32_t i;
    int copied = 0;

    if (b == NULL || s == NULL || s->shadow_upper.cpu_cookie == 0u ||
        b->config.regions[AGXW_G17_REGION_SHARED_L2].cpu == NULL)
        return AGXW_G17_BOOT_ERR_STATE;

    pa_mask = (s->chip != NULL) ? agxw_g14v27_pa_mask(s->chip->uat_oas) : G14V27_UAT_PHYS_MASK;
    upper_root = (uint8_t *)(uintptr_t)s->shadow_upper.cpu_cookie;
    shared_l2 = b->config.regions[AGXW_G17_REGION_SHARED_L2].cpu;

    /* Index 2 of 39-bit upper root covers 0xffffffa0_0000_0000 .. 0xffffffaf_ffff_ffff. */
    l1_ent = ld64(upper_root, 2u * 8u);
    if ((l1_ent & 3u) != 3u)
        return 0;

    l2_pa = l1_ent & pa_mask;
    memset(&l2_page, 0, sizeof(l2_page));
    if (b->config.uat_ops.resolve_page == NULL ||
        b->config.uat_ops.resolve_page(b->config.uat_ops.context, l2_pa, &l2_page) != 0 ||
        l2_page.cpu_cookie == 0u)
        return AGXW_G17_BOOT_ERR_UAT;

    l2_cpu = (uint8_t *)(uintptr_t)l2_page.cpu_cookie;
    clean_poc(b, l2_cpu, (size_t)PAGE_SIZE);
    for (i = 0u; i < 2048u; i++)
    {
        uint64_t ent = ld64(l2_cpu, (size_t)i * 8u);
        if (ent != 0u)
        {
            uint64_t leaf_pa = ent & pa_mask;
            struct agxw_kernel_uat_page leaf;
            memset(&leaf, 0, sizeof(leaf));
            if (b->config.uat_ops.resolve_page(b->config.uat_ops.context, leaf_pa, &leaf) == 0 &&
                leaf.cpu_cookie != 0u)
                clean_poc(b, (const void *)(uintptr_t)leaf.cpu_cookie, (size_t)PAGE_SIZE);

            if (ld64(shared_l2, (size_t)i * 8u) != ent)
            {
                st64(shared_l2, (size_t)i * 8u, ent);
                copied = 1;
            }
        }
    }
    clean_poc(b, shared_l2, (size_t)PAGE_SIZE);
    barrier(b);
    if (copied && b->running && !b->powered_off)
        hw_tlbi_all(b);
    return 0;
}

static int clean_lower_root_tables(struct agxw_g17_boot *b)
{
    const struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (const struct agxw_g14v27_boot_state *)b->g14 : NULL;
    uint64_t pa_mask =
        (s != NULL && s->chip != NULL) ? agxw_g14v27_pa_mask(s->chip->uat_oas) : G14V27_UAT_PHYS_MASK;
    uint8_t *root = (uint8_t *)(uintptr_t)b->config.lower_root.cpu_cookie;
    uint32_t i, j;

    if (root == NULL)
        return 0;

    for (i = 0u; i < 8u; i++)
    {
        uint64_t e1 = ld64(root, (size_t)i * 8u);
        if ((e1 & 3u) == 3u)
        {
            struct agxw_kernel_uat_page l2;
            memset(&l2, 0, sizeof(l2));
            if (b->config.uat_ops.resolve_page(b->config.uat_ops.context,
                                               e1 & pa_mask, &l2) == 0 &&
                l2.cpu_cookie != 0u)
            {
                uint8_t *l2_cpu = (uint8_t *)(uintptr_t)l2.cpu_cookie;
                for (j = 0u; j < 2048u; j++)
                {
                    uint64_t e2 = ld64(l2_cpu, (size_t)j * 8u);
                    if ((e2 & 3u) == 3u)
                    {
                        struct agxw_kernel_uat_page l3;
                        memset(&l3, 0, sizeof(l3));
                        if (b->config.uat_ops.resolve_page(b->config.uat_ops.context,
                                                           e2 & pa_mask, &l3) == 0 &&
                            l3.cpu_cookie != 0u)
                            clean_poc(b, (const void *)(uintptr_t)l3.cpu_cookie,
                                      (size_t)PAGE_SIZE);
                    }
                }
                clean_poc(b, l2_cpu, (size_t)PAGE_SIZE);
            }
        }
    }
    clean_poc(b, root, (size_t)PAGE_SIZE);
    barrier(b);
    return 0;
}

static int map_fw_pages(struct agxw_g17_boot *b, uint64_t va, const uint64_t *pa_list,
                        uint32_t pages, uint32_t prot_class, int lower_half)
{
    uint32_t done = 0u;
    if (prot_class >= 7u || pages == 0u || pa_list == NULL || (va & PAGE_MASK) != 0u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    while (done < pages)
    {
        uint32_t chunk = pages - done;
        int32_t rc;
        if (chunk > AGXW_G17_MAX_OBJECT_PAGES)
            chunk = AGXW_G17_MAX_OBJECT_PAGES;
        rc = agxw_kernel_uat_map_pages(&b->mapper, va + (uint64_t)done * PAGE_SIZE,
                                       pa_list + done, chunk, &g14v27_prot_table[prot_class],
                                       b->journal, AGXW_G17_MAX_OBJECT_PAGES);
        if (rc != AGXW_KERNEL_UAT_OK)
        {
            b->trace.uat_status = rc;
            return AGXW_G17_BOOT_ERR_UAT;
        }
        done += chunk;
    }
    if (!lower_half)
        return agxw_g14_v27_2_boot_mirror_l2(b);
    return clean_lower_root_tables(b);
}

static int map_fw_range(struct agxw_g17_boot *b, uint64_t va, uint64_t pa, uint32_t pages,
                        uint32_t prot_class, int lower_half)
{
    uint64_t pa_chunk[AGXW_G17_MAX_OBJECT_PAGES];
    uint32_t done = 0u;
    if (prot_class >= 7u || pages == 0u || (va & PAGE_MASK) != 0u || (pa & PAGE_MASK) != 0u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    while (done < pages)
    {
        uint32_t chunk = pages - done;
        uint32_t i;
        int32_t rc;
        if (chunk > AGXW_G17_MAX_OBJECT_PAGES)
            chunk = AGXW_G17_MAX_OBJECT_PAGES;
        for (i = 0u; i < chunk; i++)
            pa_chunk[i] = pa + (uint64_t)(done + i) * PAGE_SIZE;
        rc = agxw_kernel_uat_map_pages(&b->mapper, va + (uint64_t)done * PAGE_SIZE,
                                       pa_chunk, chunk, &g14v27_prot_table[prot_class],
                                       b->journal, AGXW_G17_MAX_OBJECT_PAGES);
        if (rc != AGXW_KERNEL_UAT_OK)
        {
            b->trace.uat_status = rc;
            return AGXW_G17_BOOT_ERR_UAT;
        }
        done += chunk;
    }
    if (!lower_half)
        return agxw_g14_v27_2_boot_mirror_l2(b);
    return clean_lower_root_tables(b);
}

static uint64_t reserve_arena_va(struct agxw_g14v27_boot_state *s, uint32_t arena, uint64_t span)
{
    uint64_t *cursor;
    uint64_t limit;
    uint64_t va;

    switch (arena)
    {
    case G14V27_ARENA_PRIV:
        cursor = &s->va_priv;
        limit = G14V27_IOVA_PRIV_END;
        break;
    case G14V27_ARENA_SHARED:
        cursor = &s->va_shared;
        limit = G14V27_IOVA_SHARED_END;
        break;
    case G14V27_ARENA_SHARED_RO:
        cursor = &s->va_shared_ro;
        limit = G14V27_IOVA_SHARED_RO_END;
        break;
    case G14V27_ARENA_GPU:
        cursor = &s->va_gpu;
        limit = G14V27_IOVA_GPU_END;
        break;
    case G14V27_ARENA_TIMESTAMP:
        cursor = &s->va_ts;
        limit = G14V27_IOVA_TIMESTAMP_END;
        break;
    default:
        return 0u;
    }

    if (*cursor == 0u || span > limit - *cursor)
        return 0u;
    va = *cursor;
    *cursor += span;
    return va;
}

int agxw_g14_v27_2_boot_alloc_fw(struct agxw_g17_boot *b, uint32_t arena, uint32_t bytes,
                                 uint32_t prot_class, struct agxw_g14v27_fw_obj *out)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    uint64_t aligned;
    uint32_t pages;
    uint64_t va;
    int st;

    if (b == NULL || s == NULL || out == NULL || bytes == 0u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    memset(out, 0, sizeof(*out));
    aligned = ((uint64_t)bytes + PAGE_MASK) & ~PAGE_MASK;
    pages = (uint32_t)(aligned >> 14);
    va = reserve_arena_va(s, arena, aligned);
    if (va == 0u)
        return AGXW_G17_BOOT_ERR_UAT;

    if (pages == 0u || pages > AGXW_G17_MAX_OBJECT_PAGES)
        return AGXW_G17_BOOT_ERR_DMA;
    if (b->config.graph_ops.allocate(b->config.graph_ops.context, arena, pages, &out->buf) != 0 ||
        out->buf.cpu == NULL || out->buf.pages == NULL || out->buf.page_count != pages)
        return AGXW_G17_BOOT_ERR_DMA;

    memset(out->buf.cpu, 0, (size_t)aligned);
    clean_poc(b, out->buf.cpu, (size_t)aligned);
    barrier(b);

    st = map_fw_pages(b, va, out->buf.pages, pages, prot_class, 0);
    if (st != 0)
        return st;

    out->va = va;
    out->size = bytes;
    out->prot_class = prot_class;
    return 0;
}

/* ---- LAYOUT_G14G / LAYOUT_G14X offset relocation helpers --------------------------- */

static inline int g14_is_x(const struct agxw_g14v27_boot_state *s)
{
    return (s != NULL && s->chip != NULL && s->chip->is_g14x != 0u) ? 1 : 0;
}

static inline size_t g14_hw_at(int is_x, size_t off)
{
    if (!is_x)
        return off;
    return (off >= 0x2684u) ? (off + 8u) : off;
}

static inline size_t g14_ctrl_at(int is_x, size_t off)
{
    if (!is_x)
        return off;
    if (off < 0x2280u)
        return off;
    if (off < 0x2320u)
        return off + 8u;
    if (off < 0x2f30u)
        return off + 0x408u;
    if (off < 0x2f38u)
        return off + 0x410u;
    if (off < 0x3ba8u)
        return off + 0x1018u;
    if (off < 0x3bacu)
        return off + 0x1020u;
    return off + 0x3020u;
}

static inline size_t g14_glb_at(int is_x, size_t off)
{
    if (!is_x)
        return off;
    if (off < 0x78u)
        return off;
    if (off < 0xa14u)
        return off + 4u;
    return off + 0x40cu;
}

static inline size_t g14_ctl_flush_off(const struct agxw_g14v27_boot_state *s)
{
    return g14_is_x(s) ? G14V27_CTL_FLUSH_RING_G14X : G14V27_CTL_FLUSH_RING;
}

static inline size_t g14_ctl_recov_gen_off(const struct agxw_g14v27_boot_state *s)
{
    return g14_is_x(s) ? G14V27_CTL_RECOVERY_GEN_G14X : G14V27_CTL_RECOVERY_GEN;
}

static inline size_t g14_ctl_recov_phase_off(const struct agxw_g14v27_boot_state *s)
{
    return g14_is_x(s) ? G14V27_CTL_RECOVERY_PHASE_G14X : G14V27_CTL_RECOVERY_PHASE;
}

static inline size_t g14_ctl_install_req_off(const struct agxw_g14v27_boot_state *s)
{
    return g14_is_x(s) ? G14V27_CTL_INSTALL_REQ_G14X : G14V27_CTL_INSTALL_REQ;
}

static inline size_t g14_ctl_idle_ack_off(const struct agxw_g14v27_boot_state *s)
{
    return g14_is_x(s) ? G14V27_CTL_IDLE_ACK_G14X : G14V27_CTL_IDLE_ACK;
}

static inline size_t g14_glb_idle_gen_off(const struct agxw_g14v27_boot_state *s)
{
    return g14_is_x(s) ? G14V27_GLB_IDLE_GEN_G14X : G14V27_GLB_IDLE_GEN;
}

/* ---- Compute Command Encoder (COMPUTE_G14G & COMPUTE_G14X) ------------------------- */

int agxw_g14_v27_2_encode_compute(uint8_t *cmd, size_t cmd_len, uint8_t *stream, size_t stream_len,
                                  const struct agxw_g14v27_compute_desc *c)
{
    int is_x = (c != NULL && c->is_g14x != 0u) ? 1 : 0;
    size_t cmd_bytes = is_x ? G14V27_CP_CMD_BYTES_G14X : G14V27_CP_CMD_BYTES;
    size_t tsh = is_x ? G14V27_CP_TAIL_SHIFT_G14X : 0u;
    size_t ssh = is_x ? 8u : 0u;
    uint64_t p2;
    uint64_t user_ts = 0u;
    const uint32_t first_ts = (uint32_t)(G14V27_CP_START_BYTES + ssh);
    const uint32_t wait_op = first_ts + G14V27_CP_TS_BYTES;
    const uint32_t second_ts = wait_op + 4u;
    const uint32_t finish_op = second_ts + G14V27_CP_TS_BYTES;
    const uint32_t end_op = finish_op + G14V27_CP_FINISH_BYTES;
    const uint32_t stream_sz = (end_op + 4u + 0x3fu) & ~0x3fu;

    if (cmd == NULL || stream == NULL || c == NULL ||
        cmd_len < cmd_bytes || stream_len < stream_sz)
        return -1;
    if (is_x && c->slot >= 128u)
        return -1;

    memset(cmd, 0, cmd_bytes);
    memset(stream, 0, stream_sz);

    /* Command header */
    st32(cmd, 0x00u, G14V27_CMD_RUN_COMPUTE);
    st64(cmd, 0x04u, c->sequence);
    st32(cmd, 0x0cu, c->context);
    st64(cmd, 0x10u, c->tracking_va);

    p2 = c->preempt_va +
         (c->preempt1_size != 0u ? (uint64_t)c->preempt1_size : G14V27_COMPUTE_PREEMPT1_SIZE);
    if (is_x)
    {
        /* COMPUTE_G14X: 14-entry CDM register list at +0x20 (g14_v27_2_abi.rs:749) */
        static const uint32_t cdm_sel[14] = {
            0x1a510u, 0x1a420u, 0x1a4d0u, 0x1a4d8u, 0x1a4e0u, 0x1a4e8u, 0x10071u,
            0x11841u, 0x11849u, 0x11f81u, 0x1a440u, 0x12091u, 0x1a540u, 0x014a9u,
        };
        const uint64_t cdm_val[14] = {
            c->preempt_va,           c->cdm_base,
            p2,                      p2 + 8u,
            p2 + 16u,                p2 + 24u,
            c->usc_base,             (uint64_t)c->helper_binary,
            c->helper_data,          (uint64_t)c->helper_config,
            G14V27_CP_CDM_CONFIG_G14X, 0u,
            0u,                      0u,
        };
        uint32_t ri;
        for (ri = 0u; ri < 14u; ri++)
        {
            st32(cmd, G14V27_CP_REGS_OFF_G14X + (size_t)ri * 12u, cdm_sel[ri]);
            st64(cmd, G14V27_CP_REGS_OFF_G14X + (size_t)ri * 12u + 4u, cdm_val[ri]);
        }
        st64(cmd, G14V27_CP_REGS_OFF_G14X + G14V27_REG_LIST_SELF_OFF,
             c->cmd_va + G14V27_CP_REGS_OFF_G14X);
        st16(cmd, G14V27_CP_REGS_OFF_G14X + G14V27_REG_LIST_COUNT_OFF, 14u);
        st64(cmd, G14V27_CP_HELPER_CFG_G14X, (uint64_t)c->helper_config);
        st64(cmd, G14V27_CP_JP2_OFF + tsh + 0x5cu, G14V27_CP_CDM_CONFIG_G14X);
    }
    else
    {
        /* COMPUTE_G14G: 13.5 JobParameters1 at +0x68 */
        st64(cmd, G14V27_CP_JP1_OFF + 0x00u, c->preempt_va);
        st64(cmd, G14V27_CP_JP1_OFF + 0x08u, c->cdm_base);
        st64(cmd, G14V27_CP_JP1_OFF + 0x10u, p2);
        st64(cmd, G14V27_CP_JP1_OFF + 0x18u, p2 + 8u);
        st64(cmd, G14V27_CP_JP1_OFF + 0x20u, p2 + 16u);
        st64(cmd, G14V27_CP_JP1_OFF + 0x28u, p2 + 24u);
        st64(cmd, G14V27_CP_JP1_OFF + 0x30u, c->usc_base);
        st64(cmd, G14V27_CP_JP1_OFF + 0x38u, UINT64_C(0x8c60));
        st32(cmd, G14V27_CP_JP1_OFF + 0x40u, c->helper_binary);
        st64(cmd, G14V27_CP_JP1_OFF + 0x48u, c->helper_data);
        st32(cmd, G14V27_CP_JP1_OFF + 0x50u, c->helper_config);
        st64(cmd, G14V27_CP_JP1_OFF + 0x58u, UINT64_C(1));
    }

    /* Microsequence pointer & size */
    st64(cmd, G14V27_CP_STREAM_OFF + tsh, c->stream_va);
    st32(cmd, G14V27_CP_STREAM_OFF + tsh + 8u, stream_sz);

    /* JobParameters2 preempt + cdm_end, EncoderParams mask & samplers */
    st64(cmd, G14V27_CP_PREEMPT_OFF + tsh, c->preempt_va);
    st64(cmd, G14V27_CP_PREEMPT_OFF + tsh + 8u, c->cdm_end);
    st32(cmd, G14V27_CP_ENC_MASK_OFF + tsh, UINT32_MAX);
    st64(cmd, G14V27_CP_SAMPLER_HEAP_OFF + tsh, c->sampler_heap);
    st32(cmd, G14V27_CP_SAMPLER_COUNT_OFF + tsh, c->sampler_count);
    st32(cmd, G14V27_CP_SAMPLER_MAX_OFF + tsh,
         c->sampler_count != 0u ? (c->sampler_count + 1u) : 0u);

    /* JobMeta (G14G Combined slot at +0x18; G14X Split slot at +0x14, queue_idx=0 at +0x18) */
    st64(cmd, G14V27_CP_META_OFF + tsh + 0x00u, c->stamp_va);
    st64(cmd, G14V27_CP_META_OFF + tsh + 0x08u, c->fw_stamp_va);
    st32(cmd, G14V27_CP_META_OFF + tsh + 0x10u, c->stamp_value);
    if (is_x)
    {
        st32(cmd, G14V27_CP_META_OFF + tsh + 0x14u, c->slot);
        st32(cmd, G14V27_CP_META_OFF + tsh + 0x18u, 0u);
    }
    else
    {
        st32(cmd, G14V27_CP_META_OFF + tsh + 0x18u, c->slot);
    }
    st32(cmd, G14V27_CP_FLUSH_STAMPS_OFF + tsh, 1u);

    /* Internal & user timestamp pointers + dependency latch */
    st64(cmd, G14V27_CP_TIMESTAMPS_OFF + tsh, c->timestamps_va);
    st64(cmd, G14V27_CP_TIMESTAMPS_OFF + tsh + 8u, c->timestamps_va + 8u);
    st64(cmd, G14V27_CP_USER_TS_OFF + tsh, c->user_timestamps[0]);
    st64(cmd, G14V27_CP_USER_TS_OFF + tsh + 8u, c->user_timestamps[1]);
    if (c->user_timestamps[0] != 0u || c->user_timestamps[1] != 0u)
        user_ts = c->cmd_va + G14V27_CP_USER_TS_OFF + tsh;
    st64(cmd, G14V27_CP_LATCH_OFF + tsh, c->timestamps_va + 0x20u);
    st32(cmd, G14V27_CP_LATCH_OFF + tsh + 8u, 1u);

    /* Microsequence: StartCompute (0x16c on G14G, 0x174 on G14X) */
    st32(stream, 0x00u, G14V27_OP_START_COMPUTE);
    if (is_x)
    {
        st64(stream, 0x14u, c->cmd_va + G14V27_CP_REGS_OFF_G14X);
    }
    else
    {
        st64(stream, 0x04u, c->cmd_va + G14V27_CP_POINTEE_OFF);
        st64(stream, 0x0cu, c->cmd_va + G14V27_CP_JP1_OFF);
    }
    st64(stream, 0x14u + ssh, c->compute_state_va);
    st64(stream, 0x1cu + ssh, c->queue_va);
    st32(stream, 0x24u + ssh, c->context);
    st32(stream, 0x28u + ssh, 1u);
    st32(stream, 0x34u + ssh, is_x ? 0u : c->slot);
    if (is_x)
        st32(stream, G14V27_CP_START_EVENT_SLOT_G14X, c->slot);
    st64(stream, 0x3cu + ssh, c->cmd_va + G14V27_CP_JP2_OFF + tsh);
    st64(stream, 0x158u + ssh, c->cmd_va + G14V27_CP_START_FLAG_OFF + tsh);
    st64(stream, 0x160u + ssh, c->sequence);

    /* Timestamp (start) */
    st32(stream, first_ts + 0x00u, G14V27_OP_TIMESTAMP | G14V27_OP_TIMESTAMP_START);
    st64(stream, first_ts + 0x04u, c->cmd_va + G14V27_CP_CMD_TIME_OFF + tsh);
    st64(stream, first_ts + 0x0cu, c->cmd_va + G14V27_CP_TIMESTAMPS_OFF + tsh);
    st64(stream, first_ts + 0x14u, c->cmd_va + G14V27_CP_TIMESTAMPS_OFF + tsh);
    st64(stream, first_ts + 0x1cu, c->queue_va);
    st64(stream, first_ts + 0x24u, user_ts);
    st64(stream, first_ts + 0x2cu, c->cmd_va + G14V27_CP_TS_WORD0_OFF + tsh);
    st64(stream, first_ts + 0x34u, c->cmd_va + G14V27_CP_TS_WORD1_OFF + tsh);

    /* WaitForIdle (G14G pipe bit 0x800000; G14X op 1) */
    st32(stream, wait_op, is_x ? 1u : G14V27_WAIT_COMPUTE);

    /* Timestamp (end) */
    st32(stream, second_ts + 0x00u, G14V27_OP_TIMESTAMP);
    st64(stream, second_ts + 0x04u, c->cmd_va + G14V27_CP_CMD_TIME_OFF + tsh);
    st64(stream, second_ts + 0x0cu, c->cmd_va + G14V27_CP_TIMESTAMPS_OFF + tsh);
    st64(stream, second_ts + 0x14u, c->cmd_va + G14V27_CP_TIMESTAMPS_OFF + tsh + 8u);
    st64(stream, second_ts + 0x1cu, c->queue_va);
    st64(stream, second_ts + 0x24u, user_ts);
    st64(stream, second_ts + 0x2cu, c->cmd_va + G14V27_CP_TS_WORD0_OFF + tsh);
    st64(stream, second_ts + 0x34u, c->cmd_va + G14V27_CP_TS_WORD1_OFF + tsh);

    /* FinishCompute (0x84) */
    st32(stream, finish_op + 0x00u, G14V27_OP_FINISH_COMPUTE);
    st64(stream, finish_op + 0x04u, c->compute_state_va);
    st64(stream, finish_op + 0x0cu, c->queue_va);
    st32(stream, finish_op + 0x14u, c->context);
    st64(stream, finish_op + 0x18u, c->cmd_va + G14V27_CP_JP2_OFF + tsh);
    st64(stream, finish_op + 0x2cu, c->fw_stamp_va);
    st32(stream, finish_op + 0x34u, c->stamp_value);
    st32(stream, finish_op + 0x5cu, (uint32_t)(-(int32_t)finish_op));
    st64(stream, finish_op + 0x71u, c->cmd_va + G14V27_CP_START_FLAG_OFF + tsh);
    st64(stream, finish_op + 0x79u, c->cmd_va + G14V27_CP_FINISH_WORD_OFF + tsh);

    /* StreamEnd */
    st32(stream, end_op, G14V27_OP_STREAM_END);
    return 0;
}

/* ---- 27.2 Record Builders (T8103 G13G / LAYOUT_G14G) ------------------------------- */

static void write_io_record(uint8_t *dst, uint64_t phys, uint64_t va, uint32_t bytes,
                            uint32_t req, uint64_t rel, uint64_t mode)
{
    memset(dst, 0, G14V27_IO_RECORD_BYTES);
    st64(dst, 0u, phys);
    st64(dst, 8u, va);
    st32(dst, 16u, bytes);
    st32(dst, 20u, req);
    st64(dst, 24u, rel);
    st64(dst, 32u, mode);
}

static uint32_t g14v27_engine_mask(uint32_t count)
{
    if (count >= 32u)
        return UINT32_MAX;
    return (UINT32_C(1) << count) - 1u;
}

static void g14v27_g13_kick_masks(uint32_t id_unk18, uint32_t id_clusters, uint32_t out[3])
{
    uint32_t m0 = g14v27_engine_mask(((id_unk18 >> 16) & 0xfu) * (id_clusters & 0xfu));
    uint32_t m1 = g14v27_engine_mask(((id_unk18 >> 20) & 0xfu) * ((id_clusters >> 4) & 0xfu));
    uint32_t m2 = g14v27_engine_mask(((id_unk18 >> 24) & 0xfu) * ((id_clusters >> 8) & 0xfu));
    if (m0 == 0u || m1 == 0u || m2 == 0u)
    {
        out[0] = 3u;
        out[1] = 7u;
        out[2] = 7u;
        return;
    }
    out[0] = m0;
    out[1] = m1;
    out[2] = m2;
}

static void g14v27_g14x_kick_masks(uint32_t id_unk18, uint32_t clusters, uint32_t active,
                                   uint32_t out[3])
{
    uint32_t m0 = g14v27_engine_mask(((id_unk18 >> 16) & 0xfu) * (id_unk18 & 0xfu));
    uint32_t m1 = g14v27_engine_mask(((id_unk18 >> 20) & 0xfu) * ((id_unk18 >> 4) & 0xfu));
    uint32_t m2 = g14v27_engine_mask(((id_unk18 >> 24) & 0xfu) * ((id_unk18 >> 8) & 0xfu));
    if (m0 == 0u || m1 == 0u || m2 == 0u)
    {
        out[0] = g14v27_engine_mask(clusters);
        out[1] = g14v27_engine_mask(active);
        out[2] = g14v27_engine_mask(active);
        return;
    }
    out[0] = m0;
    out[1] = m1;
    out[2] = m2;
}

static void put_aux_pstates(uint8_t *hw, size_t at)
{
    uint32_t i, lane;
    /* top = 6, cap = 6, 7 frequencies + 2 voltage lanes + 2 SRAM voltage lanes (g14_v27_2_abi.rs) */
    st32(hw, at + 0x00u, G14V27_T8103_MAX_PSTATE);
    st32(hw, at + 0x04u, G14V27_T8103_MAX_PSTATE);
    for (i = 0u; i < G14V27_T8103_OPP_COUNT; i++)
    {
        st32(hw, at + 0x08u + (size_t)i * 4u, g14v27_t8103_freq_mhz[i]);
        for (lane = 0u; lane < 2u; lane++)
        {
            size_t cell = (size_t)(2u * i + lane) * 4u;
            st32(hw, at + 0x48u + cell, g14v27_t8103_volt_mv[i]);
            st32(hw, at + 0xc8u + cell, g14v27_t8103_sram_mv[i]);
        }
    }
}

static int build_hardware(struct agxw_g17_boot *b, struct agxw_g14v27_boot_state *s)
{
    const struct agxw_g14v27_chip_spec *chip = s->chip;
    int is_x = g14_is_x(s);
    uint32_t is_27_3 = (b->config.fw_v27_3 != 0u) ||
                       (agxw_g17_fw_text_is_v27_3(b->config.g15c_text.cpu,
                                                  b->config.g15c_text.size) != 0u);
    size_t s273 = is_27_3 != 0u ? 4u : 0u;
    uint32_t hw_bytes = (is_x ? G14V27_HARDWARE_BYTES_G14X : G14V27_HARDWARE_BYTES) +
                        (uint32_t)s273;
    uint8_t *hw;
    uint32_t slot, i, lane;
    uint32_t sram_lanes;
    uint32_t rev_id;
    int st;

    st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_PRIV, hw_bytes,
                                      G14V27_PROT_FW_PRIV_RW, &s->hardware);
    if (st != 0)
        return st;
    hw = s->hardware.buf.cpu;

    /* 60 register-table records at +0x640 (each 40 bytes) */
    for (slot = 0u; slot < G14V27_IO_SLOTS; slot++)
    {
        uint64_t mode = ((chip->writable_mask >> slot) & 1u) != 0u ? 2u : 0u;
        write_io_record(hw + G14V27_IO_TABLE_OFF + (size_t)slot * G14V27_IO_RECORD_BYTES,
                        0u, 0u, 0u, 0u, 0u, mode);
    }

    for (i = 0u; i < chip->reg_count; i++)
    {
        const struct agxw_g14v27_reg_entry *r = &chip->regs[i];
        uint64_t phys;
        uint64_t subpage;
        uint64_t page_start;
        uint64_t range_span;
        uint64_t total_span;
        uint32_t range_pages;
        uint32_t total_size;
        uint32_t range_size;
        uint32_t prot;
        uint64_t mode;
        uint64_t map_va;

        if (r->install == 0u)
            continue;
        phys = r->is_sgx ? (chip->sgx_base + r->base_or_off) : r->base_or_off;
        subpage = phys & PAGE_MASK;
        page_start = phys - subpage;
        if (r->die_stride != 0u)
        {
            if (subpage != 0u || (r->size & PAGE_MASK) != 0u || (r->die_stride & PAGE_MASK) != 0u)
                return AGXW_G17_BOOT_ERR_ARGUMENT;
            range_span = (uint64_t)r->size;
            total_span = range_span * 2u;
            total_size = r->size * 2u;
            range_size = r->size;
        }
        else
        {
            range_span = (subpage + (uint64_t)r->size + PAGE_MASK) & ~PAGE_MASK;
            total_span = range_span;
            total_size = r->size;
            range_size = r->size;
        }
        range_pages = (uint32_t)(range_span >> 14);
        mode = ((chip->writable_mask >> r->slot) & 1u) != 0u ? 2u : 0u;
        prot = (mode == 2u) ? G14V27_PROT_FW_MMIO_RW : G14V27_PROT_FW_MMIO_RO;

        if (r->install_va_off != 0u)
        {
            map_va = G14V27_IOVA_MMIO_BASE + r->install_va_off;
            if (map_va > G14V27_IOVA_MMIO_END || total_span > G14V27_IOVA_MMIO_END - map_va)
                return AGXW_G17_BOOT_ERR_UAT;
        }
        else
        {
            if (total_span > G14V27_IOVA_MMIO_END - s->va_mmio)
                return AGXW_G17_BOOT_ERR_UAT;
            map_va = s->va_mmio;
            s->va_mmio += total_span;
        }

        st = map_fw_range(b, map_va, page_start, range_pages, prot, 0);
        if (st != 0)
            return st;
        if (r->die_stride != 0u)
        {
            st = map_fw_range(b, map_va + range_span, page_start + r->die_stride, range_pages,
                              prot, 0);
            if (st != 0)
                return st;
        }

        write_io_record(hw + G14V27_IO_TABLE_OFF + (size_t)r->slot * G14V27_IO_RECORD_BYTES,
                        phys, map_va + subpage, total_size, range_size, r->relative, mode);
    }

    /* G14X Fender scratch SRAM mapping at hw+0xfa0 (sgx_sram_ptr; 0xd60000, 0x20000 B) */
    if (chip->sram_size != 0u)
    {
        uint64_t sram_phys = chip->sgx_base + chip->sram_offset;
        uint64_t sram_span = ((uint64_t)chip->sram_size + PAGE_MASK) & ~PAGE_MASK;
        uint32_t sram_pages = (uint32_t)(sram_span >> 14);
        uint64_t sram_va;
        if (sram_span > G14V27_IOVA_MMIO_END - s->va_mmio)
            return AGXW_G17_BOOT_ERR_UAT;
        sram_va = s->va_mmio;
        s->va_mmio += sram_span;
        st = map_fw_range(b, sram_va, sram_phys, sram_pages, G14V27_PROT_FW_MMIO_RW, 0);
        if (st != 0)
            return st;
        s->sram_va = sram_va;
        st64(hw, G14V27_HW_SRAM_PTR_OFF, sram_va);
    }

    /* Header VAs & coredump size */
    st64(hw, 0x00u, UINT64_C(0x1400000000));
    st64(hw, 0x08u, UINT64_C(0xffc00000));
    st64(hw, 0x10u, G14V27_DEFAULT_USC_BASE);
    st64(hw, 0x18u, G14V27_DEFAULT_USC_BASE);
    st64(hw, 0x20u, UINT64_C(0x6fffff8000));
    st64(hw, 0x28u, G14V27_IOVA_TIMESTAMP_BASE);
    st64(hw, G14V27_HW_COREDUMP_SIZE_OFF, (uint64_t)G14V27_COREDUMP_COPY_BYTES);

    /* Chip identity & TTB base (T602x B1 runs B0 firmware configuration per v27_2.rs:1685) */
    rev_id = (is_x && s->gpu_rev_id == 4u) ? 3u : s->gpu_rev_id;
    st32(hw, G14V27_HW_CHIP_ID_OFF + 0u, chip->chip_id);
    st32(hw, G14V27_HW_CHIP_ID_OFF + 4u, chip->db_unk_454); /* db.unk_454 */
    st32(hw, G14V27_HW_CHIP_ID_OFF + 8u, 1u);               /* unk_458 */
    st32(hw, G14V27_HW_CHIP_ID_OFF + 12u, 0u);
    st64(hw, G14V27_HW_UAT_TTB_BASE_OFF, b->config.regions[AGXW_G17_REGION_TTBS].physical);
    st32(hw, G14V27_HW_GPU_CORE_ID_OFF, chip->gpu_core);
    st32(hw, G14V27_HW_GPU_REV_ID_OFF, rev_id);
    st32(hw, G14V27_HW_NUM_CORES_OFF, s->total_active_cores);
    st32(hw, G14V27_HW_MAX_PSTATE_OFF, G14V27_T8103_MAX_PSTATE);

    if (chip->hw_family == 4u)
    {
        /* G13 (T8103 / T6000 / T6001 / T6002) 26B131 inline words (Linux v27_2.rs:1723-1753) */
        uint32_t masks[3];
        uint64_t g13_cm =
            (s->num_clusters > 1u) ? (((uint64_t)s->core_mask_1 << 32) | s->core_mask_0) : 0u;
        g14v27_g13_kick_masks(s->id_unk18, s->id_clusters, masks);
        st32(hw, 0x0fc0u, 1u);
        st32(hw, 0x0fc4u, 1u);
        st32(hw, 0x0fd8u, 1u);
        st32(hw, 0x0fdcu, 1u);
        st32(hw, 0x0fe4u, 1u);
        st32(hw, 0x0fecu, 24000u);
        st32(hw, 0x0ff0u, 1u);
        st32(hw, 0x0ff4u, G14V27_T8103_PWR_SAMPLE_MS);
        st32(hw, 0x0ffcu, 1u);
        st32(hw, 0x1000u, 1u);
        st32(hw, 0x1004u, 1u);
        st32(hw, 0x1020u, 0x1fu);
        st32(hw, 0x1050u, 1u);
        st32(hw, 0x1054u, 1u);
        st32(hw, 0x1068u, 0x31u);
        st32(hw, 0x1088u, 1u);
        st32(hw, 0x10a4u, s->num_cores * s->num_clusters);
        st64(hw, 0x10a8u, chip->active_mccs);
        st32(hw, 0x2664u, 4u); /* max_num_gps */
        st32(hw, 0x2668u, masks[0]);
        st32(hw, 0x266cu, masks[1]);
        st32(hw, 0x2670u, masks[2]);
        st64(hw, 0x267cu, g13_cm);
        st32(hw, 0x2684u, s->total_active_cores);
        st32(hw, 0x268cu, 1u);
        st32(hw, 0x26a8u, 0xe0000u);
        st32(hw, 0x26b0u, 1u);
        st32(hw, 0x26b4u, 1u);
        st32(hw, 0x26b8u, 0u);
        st32(hw, 0x26c0u, 1u);
        st32(hw, 0x26c4u, 1u);
        st32(hw, 0x277cu + s273, 0x10000u);
        st32(hw, 0x2780u + s273, 0x10000u);
        memset(hw + 0x26d0u, 0xff, 0x30u);
        sram_lanes = 1u;
    }
    else
    {
        /* G14G (T8112) & G14X (T6020/T6021/T6022) 27.2 inline words (v27_2.rs:1755-1815) */
        uint32_t masks[3];
        st32(hw, 0x0fc0u, 1u);
        st32(hw, 0x0fc4u, is_x ? 0u : 1u);
        st32(hw, 0x0fc8u, 0u);
        st32(hw, 0x0fd8u, 1u);
        st32(hw, 0x0fdcu, 1u);
        st32(hw, 0x0fe0u, 0u);
        if (is_x)
            st32(hw, 0x0fe4u, 1u);
        st32(hw, 0x0fecu, 24000u);
        st32(hw, 0x0ff0u, 1u);
        st32(hw, 0x0ff4u, G14V27_T8103_PWR_SAMPLE_MS);
        st32(hw, 0x0ffcu, 1u);
        st32(hw, 0x1028u, 0u);
        st32(hw, 0x1054u, is_x ? 0u : 1u); /* assisted_completion: G14G=1, G14X=0 */
        st32(hw, 0x1064u, 0u);
        st32(hw, 0x109cu, 0u);
        st32(hw, 0x10a4u, s->num_cores * s->num_clusters);
        st64(hw, 0x10a8u, chip->active_mccs);
        if (is_x)
        {
            g14v27_g14x_kick_masks(s->id_unk18, s->num_clusters, s->total_active_cores, masks);
            put_aux_pstates(hw, G14V27_HW_AUX_PSTATES_CS_OFF);
            put_aux_pstates(hw, G14V27_HW_AUX_PSTATES_AFR_OFF);
        }
        else
        {
            masks[0] = g14v27_engine_mask(s->num_clusters);
            masks[1] = g14v27_engine_mask(s->total_active_cores);
            masks[2] = g14v27_engine_mask(s->total_active_cores);
        }
        st32(hw, 0x2668u, masks[0]);
        st32(hw, 0x266cu, masks[1]);
        st32(hw, 0x2670u, masks[2]);
        if (is_x)
        {
            st64(hw, 0x267cu, ((uint64_t)s->core_mask_1 << 32) | (uint64_t)s->core_mask_0);
            st64(hw, 0x2684u, (uint64_t)s->core_mask_2);
        }
        else
        {
            st64(hw, 0x267cu, (uint64_t)s->core_mask_0);
        }
        st32(hw, g14_hw_at(is_x, 0x2684u), s->total_active_cores);
        st32(hw, g14_hw_at(is_x, 0x26b8u), 1u); /* CRE enabled */
        st32(hw, g14_hw_at(is_x, 0x2724u) + s273, 1u);
        st32(hw, g14_hw_at(is_x, 0x2728u) + s273, 0u);
        st32(hw, g14_hw_at(is_x, 0x2754u) + s273, 1u);
        st32(hw, g14_hw_at(is_x, 0x277eu) + s273, 1u);
        sram_lanes = G14V27_HW_PERF_LANES;
    }

    /* 7-state OPP table (COMMON26_HW_PERF_*, v27_2.rs:1820-1876) */
    for (i = 0u; i < G14V27_T8103_OPP_COUNT; i++)
    {
        size_t row = (size_t)i * G14V27_HW_PERF_ROW_STRIDE;
        st32(hw, G14V27_HW_PERF_FREQ_OFF + (size_t)i * 4u, g14v27_t8103_freq_mhz[i]);
        st32(hw, G14V27_HW_PERF_SCALE_OFF + (size_t)i * 4u, G14V27_SRAM_K_1_02);
        st32(hw, G14V27_HW_PERF_REL_A_OFF + (size_t)i * 4u, g14v27_t8103_rel_a_f32[i]);
        if (i > G14V27_T8103_BASE_PSTATE)
            st32(hw, G14V27_HW_PERF_REL_B_OFF + (size_t)i * 4u, g14v27_t8103_rel_b_f32[i]);
        for (lane = 0u; lane < G14V27_HW_PERF_LANES; lane++)
        {
            st32(hw, G14V27_HW_PERF_CORE_VOLT_OFF + row + (size_t)lane * 4u,
                 g14v27_t8103_volt_mv[i]);
            if (lane < sram_lanes)
                st32(hw, G14V27_HW_PERF_SRAM_VOLT_OFF + row + (size_t)lane * 4u,
                     g14v27_t8103_sram_mv[i]);
        }
    }
    for (i = 0u; i < G14V27_HW_PERF_ROWS; i++)
        st32(hw, G14V27_HW_PERF_INDEX_MAP_OFF + (size_t)i * 4u, i);

    clean_poc(b, hw, hw_bytes);
    return 0;
}

static int build_controller(struct agxw_g17_boot *b, struct agxw_g14v27_boot_state *s)
{
    int is_x = g14_is_x(s);
    uint32_t ctrl_bytes = is_x ? G14V27_CONTROLLER_BYTES_G14X : G14V27_CONTROLLER_BYTES;
    uint8_t *p;
    const uint32_t max_state = G14V27_T8103_MAX_PSTATE * 100u; /* 600 */
    const uint32_t base_state = G14V27_T8103_BASE_PSTATE * 100u; /* 100 */
    const uint32_t ppm_samples = 100u / G14V27_T8103_PWR_SAMPLE_MS; /* 12 */
    int st;

    st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_PRIV, ctrl_bytes,
                                      G14V27_PROT_FW_PRIV_RW, &s->controller);
    if (st != 0)
        return st;
    p = s->controller.buf.cpu;

    /* Controller layout (G14G offsets relocated via g14_ctrl_at for G14X) */
    st32(p, g14_ctrl_at(is_x, 0x0004u), G14V27_T8103_PWR_SAMPLE_AIC_CLKS);
    st32(p, g14_ctrl_at(is_x, 0x0008u), G14V27_T8103_PWR_SAMPLE_AIC_CLKS);
    st32(p, g14_ctrl_at(is_x, 0x002cu), G14V27_T8103_BASE_PSTATE);
    st32(p, g14_ctrl_at(is_x, 0x0030u), G14V27_T8103_BASE_PSTATE);
    st32(p, g14_ctrl_at(is_x, 0x0050u), 100u);
    st32(p, g14_ctrl_at(is_x, 0x009cu), 1u);
    st32(p, g14_ctrl_at(is_x, 0x00a0u), 1u);
    st32(p, g14_ctrl_at(is_x, 0x00a4u), G14V27_T8103_BASE_PSTATE);
    st32(p, g14_ctrl_at(is_x, 0x00a8u), 1u);

    /* Power controller */
    st32(p, g14_ctrl_at(is_x, 0x09c8u), 625u);
    st32(p, g14_ctrl_at(is_x, 0x09d4u), G14V27_PWR_FILTER_A_NEG);
    st32(p, g14_ctrl_at(is_x, 0x09dcu), G14V27_PWR_FILTER_A);
    st32(p, g14_ctrl_at(is_x, 0x09e4u), G14V27_PWR_KI);
    st32(p, g14_ctrl_at(is_x, 0x09ecu), 0u);
    st32(p, g14_ctrl_at(is_x, 0x09f0u), G14V27_PWR_MAX_POWER_F32);
    st32(p, g14_ctrl_at(is_x, 0x09f4u), G14V27_PWR_KP);
    st32(p, g14_ctrl_at(is_x, 0x09fcu), G14V27_PWR_PSTATE_RELATED_K);
    st32(p, g14_ctrl_at(is_x, 0x0a00u), 40u);
    st32(p, g14_ctrl_at(is_x, 0x0a04u), max_state);
    st32(p, g14_ctrl_at(is_x, 0x0a08u), max_state);
    st32(p, g14_ctrl_at(is_x, 0x0a14u), G14V27_T8103_MAX_POWER_MW);
    st32(p, g14_ctrl_at(is_x, 0x0a48u), max_state);

    /* PPM limiter */
    st32(p, g14_ctrl_at(is_x, 0x0a80u), ppm_samples * 4u);
    st32(p, g14_ctrl_at(is_x, 0x0a8cu), G14V27_PPM_FILTER_A_NEG);
    st32(p, g14_ctrl_at(is_x, 0x0a94u), G14V27_PPM_FILTER_A);
    st32(p, g14_ctrl_at(is_x, 0x0a9cu), G14V27_PPM_KI_DT);
    st32(p, g14_ctrl_at(is_x, 0x0aa8u), G14V27_F32_65536_0);
    st32(p, g14_ctrl_at(is_x, 0x0aacu), G14V27_PPM_KP);
    st32(p, g14_ctrl_at(is_x, 0x0ab8u), 40u);
    st32(p, g14_ctrl_at(is_x, 0x0abcu), max_state);
    st32(p, g14_ctrl_at(is_x, 0x0accu), G14V27_T8103_MAX_POWER_MW);
    st32(p, g14_ctrl_at(is_x, 0x0ad8u), ppm_samples);
    st64(p, g14_ctrl_at(is_x, 0x0ae0u),
         (uint64_t)ppm_samples * (uint64_t)G14V27_T8103_PWR_SAMPLE_AIC_CLKS);

    /* Performance utilization governor */
    st32(p, g14_ctrl_at(is_x, 0x0b38u), 85u);
    st32(p, g14_ctrl_at(is_x, 0x0b40u), 100u);
    st32(p, g14_ctrl_at(is_x, 0x0b44u), 25u);
    st32(p, g14_ctrl_at(is_x, 0x0b48u), 6u);
    st32(p, g14_ctrl_at(is_x, 0x0b4cu), 1u);
    st32(p, g14_ctrl_at(is_x, 0x0b50u), 6u);
    st32(p, g14_ctrl_at(is_x, 0x0b54u), 1u);
    st32(p, g14_ctrl_at(is_x, 0x0b58u), 0u);
    st32(p, g14_ctrl_at(is_x, 0x0b5cu), G14V27_PERF_FILTER_A_NEG);
    st32(p, g14_ctrl_at(is_x, 0x0b60u), G14V27_PERF_FILTER_A2_NEG);
    st32(p, g14_ctrl_at(is_x, 0x0b64u), G14V27_PERF_FILTER_A);
    st32(p, g14_ctrl_at(is_x, 0x0b68u), G14V27_PERF_FILTER_A2);
    st32(p, g14_ctrl_at(is_x, 0x0b6cu), G14V27_PERF_KI);
    st32(p, g14_ctrl_at(is_x, 0x0b70u), G14V27_PERF_KI2);
    st32(p, g14_ctrl_at(is_x, 0x0b74u), 0u);
    st32(p, g14_ctrl_at(is_x, 0x0b78u), G14V27_F32_95_0);
    st32(p, g14_ctrl_at(is_x, 0x0b7cu), G14V27_PERF_KP);
    st32(p, g14_ctrl_at(is_x, 0x0b80u), G14V27_PERF_KP2);
    st32(p, g14_ctrl_at(is_x, 0x0b84u), G14V27_BOOST_STATE_UNK_K);
    st32(p, g14_ctrl_at(is_x, 0x0b88u), base_state);
    st32(p, g14_ctrl_at(is_x, 0x0b8cu), max_state);
    st32(p, g14_ctrl_at(is_x, 0x0b90u), base_state);
    st32(p, g14_ctrl_at(is_x, 0x0b9cu), 85u);
    st32(p, g14_ctrl_at(is_x, 0x0bd0u), base_state);

    /* Fast-die thermal loop & limits */
    st32(p, g14_ctrl_at(is_x, 0x2200u), G14V27_F32_65536_0);
    st32(p, g14_ctrl_at(is_x, 0x2204u), G14V27_PWR_MIN_DC_F32);
    st32(p, g14_ctrl_at(is_x, 0x2208u), G14V27_MAX_PSTATE_SCALED_F32);
    st32(p, g14_ctrl_at(is_x, 0x220cu), s->chip->max_freq_mhz);
    st32(p, g14_ctrl_at(is_x, 0x222cu), max_state);
    st64(p, g14_ctrl_at(is_x, 0x2278u), s->chip->fast_sensor_mask[0]);
    st32(p, g14_ctrl_at(is_x, 0x2280u), 8000u);
    st32(p, g14_ctrl_at(is_x, 0x2284u), (uint32_t)(int32_t)-220);
    st32(p, g14_ctrl_at(is_x, 0x2288u), 4u);
    st32(p, g14_ctrl_at(is_x, 0x229cu), G14V27_F32_1_0);
    st32(p, g14_ctrl_at(is_x, 0x22a4u), G14V27_FAST_DIE0_KI_DT);
    st32(p, g14_ctrl_at(is_x, 0x22b0u), G14V27_F32_65536_0);
    st32(p, g14_ctrl_at(is_x, 0x22b4u), G14V27_FAST_DIE0_KP);
    st32(p, g14_ctrl_at(is_x, 0x22c0u), 40u);
    st32(p, g14_ctrl_at(is_x, 0x22c4u), max_state);
    st32(p, g14_ctrl_at(is_x, 0x22c8u), max_state);
    st32(p, g14_ctrl_at(is_x, 0x22d4u), 9880u);
    st32(p, g14_ctrl_at(is_x, 0x2308u), max_state);

    /* Average power loop */
    st32(p, g14_ctrl_at(is_x, 0x2880u), max_state);
    st32(p, g14_ctrl_at(is_x, 0x28e8u), 0u);
    st32(p, g14_ctrl_at(is_x, 0x28f0u), G14V27_T8103_MAX_POWER_MW);
    st32(p, g14_ctrl_at(is_x, 0x28f4u), G14V27_T8103_MAX_POWER_MW);
    st32(p, g14_ctrl_at(is_x, 0x28f8u), G14V27_T8103_MAX_POWER_MW);
    st32(p, g14_ctrl_at(is_x, 0x2904u), G14V27_AVG_TGT_FILTER_A_NEG);
    st32(p, g14_ctrl_at(is_x, 0x2908u), G14V27_AVG_TGT_FILTER_A);
    st32(p, g14_ctrl_at(is_x, 0x29f0u), G14V27_AVG_PWR_FILTER_A_NEG);
    st32(p, g14_ctrl_at(is_x, 0x29f8u), G14V27_AVG_PWR_FILTER_A);
    st32(p, g14_ctrl_at(is_x, 0x2a00u), G14V27_AVG_PWR_KI_DT);
    st32(p, g14_ctrl_at(is_x, 0x2a0cu), G14V27_F32_65536_0);
    st32(p, g14_ctrl_at(is_x, 0x2a10u), G14V27_AVG_PWR_KP);
    st32(p, g14_ctrl_at(is_x, 0x2a1cu), 40u);
    st32(p, g14_ctrl_at(is_x, 0x2a20u), max_state);
    st32(p, g14_ctrl_at(is_x, 0x2a2cu), G14V27_PWR_MAX_POWER_F32);
    st32(p, g14_ctrl_at(is_x, 0x2a30u), G14V27_T8103_MAX_POWER_MW);

    /* SE controller */
    st32(p, g14_ctrl_at(is_x, 0x2b80u), G14V27_SE_FILTER_A_NEG);
    st32(p, g14_ctrl_at(is_x, 0x2b84u), G14V27_SE_FILTER_A1_NEG);
    st32(p, g14_ctrl_at(is_x, 0x2b88u), G14V27_SE_FILTER_A);
    st32(p, g14_ctrl_at(is_x, 0x2b8cu), G14V27_SE_FILTER_A1);
    st32(p, g14_ctrl_at(is_x, 0x2b90u), G14V27_SE_KI_DT);
    st32(p, g14_ctrl_at(is_x, 0x2b94u), G14V27_SE_KI1_DT);
    st32(p, g14_ctrl_at(is_x, 0x2b9cu), G14V27_F32_65536_0);
    st32(p, g14_ctrl_at(is_x, 0x2ba0u), G14V27_SE_KP);
    st32(p, g14_ctrl_at(is_x, 0x2ba4u), G14V27_SE_KP1);
    st32(p, g14_ctrl_at(is_x, 0x2bacu), 100u);
    st32(p, g14_ctrl_at(is_x, 0x2bb0u), max_state);
    st32(p, g14_ctrl_at(is_x, 0x2c10u), 8000u);
    st32(p, g14_ctrl_at(is_x, 0x2c14u), 4u);
    st32(p, g14_ctrl_at(is_x, 0x2c28u), 50u);

    /* SoC-hot sensors & generation pointer */
    st64(p, g14_ctrl_at(is_x, 0x2f28u), s->chip->fast_sensor_mask[0]);
    st32(p, g14_ctrl_at(is_x, 0x2f30u), 112u);
    st32(p, g14_ctrl_at(is_x, 0x2f34u), 1u);
    st64(p, g14_ctrl_at(is_x, 0x3b98u), s->extra.va + 0x80u);
    st64(p, g14_ctrl_at(is_x, 0x3ba0u), s->chip->fast_sensor_mask_alt[0]);
    st32(p, g14_ctrl_at(is_x, 0x3ba8u), 1u);
    st32(p, g14_ctrl_at(is_x, 0x6ac8u), 1u);

    if (is_x)
    {
        /* G14X die-1 sensor words (fast-die mask, alarm mask, sensor inventory) */
        st64(p, 0x2280u, s->chip->fast_sensor_mask[1]);
        st64(p, 0x3338u, s->chip->fast_sensor_mask[1]);
        st64(p, 0x4bc0u, s->chip->fast_sensor_mask_alt[1]);
        /* DPE PPT configuration at controller +0x8be8 (g14_v27_2_abi.rs:1510) */
        memset(p + 0x8be8u + 0x04u, 0xff, 0x3cu);
        st32(p, 0x8be8u + 0x40u, UINT32_MAX);
        st32(p, 0x8be8u + 0xa4u, 0xffffu);
        st32(p, 0x8be8u + 0xccu, 0x800u);
        st32(p, 0x8be8u + 0xd0u, 0x1555u);
        memset(p + 0x8be8u + 0xd4u, 0xff, 0x18u);
        st32(p, 0x8be8u + 0xecu, 0xaaaaau);
        st32(p, 0x8be8u + 0x5d4u, 0xc00007u);
    }

    clean_poc(b, p, ctrl_bytes);
    return 0;
}

static int build_globals_and_power(struct agxw_g17_boot *b, struct agxw_g14v27_boot_state *s)
{
    int is_x = g14_is_x(s);
    uint32_t glb_bytes = is_x ? G14V27_GLOBALS_BYTES_G14X : G14V27_GLOBALS_BYTES;
    uint8_t *g;
    uint8_t *pw;
    const uint32_t ceiling = G14V27_T8103_MAX_PSTATE * 100u;
    int st;

    st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED_RO, glb_bytes,
                                      G14V27_PROT_FW_SHARED_RO, &s->globals);
    if (st != 0)
        return st;
    g = s->globals.buf.cpu;

    /* Globals words (relocated via g14_glb_at for LAYOUT_G14X) */
    st16(g, g14_glb_at(is_x, 0x58u), 0xffffu);
    st16(g, g14_glb_at(is_x, 0x5au), 0x0028u);
    st16(g, g14_glb_at(is_x, 0x5cu), 0xffffu);
    st32(g, g14_glb_at(is_x, 0x6eu), 1u);

    st32(g, g14_glb_at(is_x, 0x0030u), 1u);
    st32(g, g14_glb_at(is_x, 0x0038u), 1u);
    st32(g, g14_glb_at(is_x, 0x0040u), 120u);
    st32(g, g14_glb_at(is_x, 0x0060u), 0x10000u);
    st32(g, g14_glb_at(is_x, 0x0064u), 0x10000u);
    st32(g, g14_glb_at(is_x, 0x0068u), 0x30000u);
    st32(g, g14_glb_at(is_x, 0x0084u), G14V27_T8103_MAX_POWER_MW);
    st32(g, g14_glb_at(is_x, 0x0088u), ceiling);
    st32(g, g14_glb_at(is_x, 0x008cu), ceiling);
    st32(g, g14_glb_at(is_x, 0x0098u), ceiling);
    if (is_x)
    {
        /* Mirror DPE PPT bytes 4..0x6dc from controller+0x8bec to Globals+0xf0 */
        memcpy(g + 0x00f0u, (const uint8_t *)s->controller.buf.cpu + 0x8becu, 0x6d8u);
    }
    else
    {
        st32(g, 0x0128u, UINT32_MAX);
        st32(g, 0x018cu, 0xffffu);
        st32(g, 0x01b4u, 0x800u);
        st32(g, 0x01b8u, 0x1555u);
        st32(g, 0x01d0u, UINT32_MAX);
        st32(g, 0x01e8u, UINT32_MAX);
        st32(g, 0x06bcu, 0xc00007u);
        memset(g + 0x0ecu, 0xff, 0x128u - 0x0ecu);
        memset(g + 0x1bcu, 0xff, 0x1d0u - 0x1bcu);
        memset(g + 0x1dcu, 0xff, 0x1e8u - 0x1dcu);
    }
    st32(g, g14_glb_at(is_x, 0x07ecu), 1u);
    st32(g, g14_glb_at(is_x, 0x07f0u), 1u);
    st32(g, g14_glb_at(is_x, 0x07f4u), 100u);
    st32(g, g14_glb_at(is_x, 0x07f8u), 100u);
    st32(g, g14_glb_at(is_x, 0x0990u), 400000u);
    st32(g, g14_glb_at(is_x, 0x09a4u), 1u);
    st32(g, g14_glb_at(is_x, 0x09d0u), 1u);
    st32(g, g14_glb_at(is_x, 0x09d8u), 50u);
    st32(g, g14_glb_at(is_x, 0x0e08u), 250u);
    st32(g, g14_glb_at(is_x, 0x0e2cu), 1u);

    /* GLOBALS_PROGRESS (g14_v27_2_abi.rs:356-368) */
    st32(g, g14_glb_at(is_x, 0x0024u), 3000u);
    st32(g, g14_glb_at(is_x, 0x0078u), 1u);
    st32(g, g14_glb_at(is_x, 0x0998u), 40u);
    st32(g, g14_glb_at(is_x, 0x099cu), 100u);
    st32(g, g14_glb_at(is_x, 0x09a0u), 250u);
    st32(g, g14_glb_at(is_x, 0x09b8u), 2u);
    st32(g, g14_glb_at(is_x, 0x09bcu), 40u);
    st32(g, g14_glb_at(is_x, 0x09c0u), 5u);
    st32(g, g14_glb_at(is_x, 0x09c8u), 750u);
    st32(g, g14_glb_at(is_x, 0x09ccu), 800u);
    st32(g, g14_glb_at(is_x, 0x0e28u), 3u);
    clean_poc(b, g, glb_bytes);
    s->pstate_ceiling = ceiling;

    /* Power record (0x6a0 bytes, G13 branch in v27_2.rs:1978-2008) */
    st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED, G14V27_POWER_BYTES,
                                      G14V27_PROT_FW_SHARED_RW, &s->power);
    if (st != 0)
        return st;
    pw = s->power.buf.cpu;

    st32(pw, 0x00cu, 0u);
    st32(pw, 0x010u, 1000u / G14V27_T8103_PWR_SAMPLE_MS); /* 125 */
    st32(pw, 0x014u, G14V27_AVG_PWR_KI_DT);
    st32(pw, 0x018u, G14V27_AVG_PWR_KP);
    st32(pw, 0x01cu, 40u);
    st32(pw, 0x020u, 125u);
    /* T8103 power zone 0 from t8103.dtsi: <30000 100 6875> */
    st32(pw, 0x024u, 30000u);
    st32(pw, 0x028u, 29900u);
    st32(pw, 0x02cu, 6875u);
    st32(pw, 0x0c8u, 9880u);
    st32(pw, 0x0ccu, 8000u);
    st32(pw, 0x0d0u, (uint32_t)(int32_t)-220);
    st32(pw, 0x0d8u, G14V27_FAST_DIE0_KP);
    st32(pw, 0x0dcu, G14V27_FAST_DIE0_KI_DT);
    st32(pw, 0x0f0u, 9900u);
    st32(pw, 0x0f4u, 200u);
    st32(pw, 0x108u, G14V27_F32_100_0);
    st32(pw, 0x10cu, G14V27_F32_400_0);
    st32(pw, 0x110u, 200u);
    st32(pw, 0x12cu, G14V27_T8103_MAX_POWER_MW);
    st32(pw, 0x130u, G14V27_PPM_KP);
    st32(pw, 0x134u, G14V27_PPM_KI_DT);
    st32(pw, 0x5e0u, 1u);
    st32(pw, 0x5e4u, 0x1bu);
    st32(pw, 0x624u, G14V27_F32_15_0);
    st32(pw, 0x628u, G14V27_F32_5_0);
    st32(pw, 0x62cu, 32u);
    st32(pw, 0x630u, ceiling);
    st32(pw, 0x640u, 500u);
    st32(pw, 0x68cu, 1u);
    clean_poc(b, pw, G14V27_POWER_BYTES);
    return 0;
}

static uint32_t channel_alloc_size(uint32_t idx)
{
    if (idx < 24u)
        return (idx % 2u == 0u) ? 0x30u : (G14V27_RING_RECORDS * G14V27_SUBMISSION_BYTES);
    switch (idx)
    {
    case 24u:
    case 26u:
    case 30u:
    case 32u:
        return 0x30u;
    case 25u:
        return 0x4000u; /* 256 * 0x40 DevCtl */
    case 27u:
    case 33u:
        return 0x4800u; /* 256 * 0x48 Event / Stats */
    case 28u:
        return G14V27_LOG_THREADS * 0x30u;
    case 29u:
        return G14V27_LOG_THREADS * G14V27_RING_RECORDS * G14V27_RX_MSG_BYTES;
    case 31u:
        return G14V27_TRACE_RECORDS * G14V27_RX_MSG_BYTES;
    default:
        return 0u;
    }
}

static int init_dm_queue(struct agxw_g17_boot *b, struct agxw_g14v27_dm_queue *q,
                         uint32_t event_slot, uint32_t submit_ring, uint32_t priority,
                         uint64_t engine_state_va)
{
    static const uint32_t prio_w0[4] = {0u, 1u, 2u, 3u};
    static const uint64_t prio_w2[4] = {
        UINT64_C(0xffffffffffff0000), UINT64_C(0xffffffff00000000),
        UINT64_C(0xffff000000000000), UINT64_C(0x0000000000000000),
    };
    static const uint32_t prio_w3[4] = {1u, 0u, 0u, 0u};
    static const uint32_t sentinels[4] = {0x2cu, 0x48u, 0x4cu, 0x50u};
    int is_x = g14_is_x((const struct agxw_g14v27_boot_state *)b->g14);
    uint32_t n_sentinels = is_x ? 3u : 4u;
    uint8_t *qh;
    uint32_t i;
    int st;

    memset(q, 0, sizeof(*q));
    if ((st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_PRIV, G14V27_QUEUE_BYTES,
                                           G14V27_PROT_FW_PRIV_RW, &q->queue)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED, G14V27_POSITIONS_BYTES,
                                           G14V27_PROT_FW_SHARED_RW, &q->positions)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED, G14V27_POINTERS_BYTES,
                                           G14V27_PROT_FW_SHARED_RW, &q->pointers)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_PRIV, G14V27_SCHEDULER_BYTES,
                                           G14V27_PROT_FW_PRIV_RW, &q->scheduler)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED, G14V27_QSTAMPS_BYTES,
                                           G14V27_PROT_FW_SHARED_RW, &q->qstamps)) != 0)
        return st;

    /* queue_stamps +8 = self VA */
    st64(q->qstamps.buf.cpu, 8u, q->qstamps.va);
    clean_poc(b, q->qstamps.buf.cpu, G14V27_QSTAMPS_BYTES);

    /* Scheduler context (init_scheduler_context: v27_2.rs:220) */
    st16(q->scheduler.buf.cpu, 0u, UINT16_MAX);
    st8(q->scheduler.buf.cpu, 5u, 1u);
    st8(q->scheduler.buf.cpu,
        is_x ? G14V27_SCHEDULER_MARKER_OFF_G14X : G14V27_SCHEDULER_MARKER_OFF, 0xffu);
    clean_poc(b, q->scheduler.buf.cpu, G14V27_SCHEDULER_BYTES);

    /* Queue header (put_queue_header: v27_2.rs:229) */
    qh = q->queue.buf.cpu;
    st64(qh, 0x00u, q->positions.va);
    st64(qh, 0x08u, q->pointers.va);
    st64(qh, 0x10u, q->qstamps.va);
    st64(qh, 0x18u, q->queue.va + G14V27_QUEUE_RECORDS_OFF);
    st64(qh, is_x ? G14V27_QUEUE_SCHEDULER_OFF_G14X : G14V27_QUEUE_SCHEDULER_OFF, q->scheduler.va);
    for (i = 0u; i < n_sentinels; i++)
        st32(qh, sentinels[i], UINT32_MAX);
    st32(qh, 0x30u, prio_w0[priority & 3u]);
    st32(qh, 0x34u, prio_w0[priority & 3u]);
    st64(qh, 0x38u, prio_w2[priority & 3u]);
    st32(qh, 0x40u, prio_w3[priority & 3u]);
    st32(qh, 0x44u, 0u);
    clean_poc(b, qh, G14V27_QUEUE_BYTES);

    /* Positions capacity at +0x50 */
    st32(q->positions.buf.cpu, 0x50u, G14V27_QUEUE_CAPACITY);
    clean_poc(b, q->positions.buf.cpu, 0x60u);

    q->engine_state_va = engine_state_va;
    q->event_slot = event_slot;
    q->submit_ring = submit_ring;
    q->priority = priority;
    q->head = 0u;
    q->stamp_cur = 0u;
    q->announced = 0u;
    return 0;
}

static int init_command_pool(struct agxw_g17_boot *b, struct agxw_g14v27_boot_state *s)
{
    struct agxw_g14v27_cmd_pool *p = &s->pool;
    int is_x = g14_is_x(s);
    uint32_t cmd_arena = is_x ? G14V27_ARENA_GPU : G14V27_ARENA_SHARED;
    uint32_t cmd_prot = is_x ? G14V27_PROT_GPU_FW_SHARED_RW : G14V27_PROT_FW_SHARED_RW;
    uint32_t i;
    int st;

    memset(p, 0, sizeof(*p));
    if ((st = agxw_g14_v27_2_boot_alloc_fw(
             b, cmd_arena, 2u * G14V27_POOL_SLOTS * G14V27_CMD_STRIDE,
             cmd_prot, &p->commands)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(
             b, G14V27_ARENA_PRIV, G14V27_POOL_SLOTS * G14V27_STREAM_STRIDE,
             G14V27_PROT_FW_PRIV_RW, &p->streams)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(
             b, G14V27_ARENA_PRIV, G14V27_POOL_SLOTS * G14V27_TRACKING_STRIDE,
             G14V27_PROT_FW_PRIV_RW, &p->tracking)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(
             b, G14V27_ARENA_SHARED, G14V27_POOL_SLOTS * G14V27_CURSOR_STRIDE,
             G14V27_PROT_FW_SHARED_RW, &p->cursors)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(
             b, G14V27_ARENA_SHARED, G14V27_POOL_SLOTS * G14V27_STAMP_STRIDE,
             G14V27_PROT_FW_SHARED_RW, &p->stamps)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(
             b, G14V27_ARENA_TIMESTAMP, (uint32_t)PAGE_SIZE,
             G14V27_PROT_FW_SHARED_RW, &p->render_ts)) != 0)
        return st;

    for (i = 0u; i < G14V27_POOL_SLOTS; i++)
    {
        st64(p->tracking.buf.cpu, (size_t)i * G14V27_TRACKING_STRIDE,
             p->cursors.va + (uint64_t)i * G14V27_CURSOR_STRIDE);
    }
    clean_poc(b, p->tracking.buf.cpu, G14V27_POOL_SLOTS * G14V27_TRACKING_STRIDE);
    return 0;
}

static void write_uat_level_info(uint8_t *dst, uint8_t shift, uint16_t entries, uint32_t uat_oas)
{
    uint64_t pa_mask = agxw_g14v27_pa_mask(uat_oas);
    uint64_t idx_mask = ((uint64_t)(entries - 1u)) << shift;
    dst[0] = 8u;  /* unk_3 */
    dst[1] = 14u; /* unk_1 */
    dst[2] = 14u; /* unk_2 */
    dst[3] = shift;
    st16(dst, 4u, entries);
    st16(dst, 6u, 0x4000u);
    st64(dst, 8u, UINT64_C(1));
    st64(dst, 16u, pa_mask);
    st64(dst, 24u, idx_mask);
}

static int build_root_graph(struct agxw_g17_boot *b, struct agxw_g14v27_boot_state *s)
{
    static const uint32_t rec_offs[5] = {
        G14V27_REC0_OFF, G14V27_REC_TA_OFF, G14V27_REC_FS_OFF, G14V27_REC_CP_OFF,
        G14V27_REC_RECOV_OFF,
    };
    static const uint32_t rec_sizes_g14g[5] = {
        G14V27_REC0_BYTES, G14V27_REC_TA_BYTES, G14V27_REC_FS_BYTES, G14V27_REC_CP_BYTES,
        G14V27_REC_RECOV_BYTES,
    };
    static const uint32_t rec_sizes_g14x[5] = {
        G14V27_REC0_BYTES, G14V27_REC_TA_BYTES_G14X, G14V27_REC_FS_BYTES_G14X,
        G14V27_REC_CP_BYTES_G14X, G14V27_REC_RECOV_BYTES,
    };
    int is_x = g14_is_x(s);
    const uint32_t *rec_sizes = is_x ? rec_sizes_g14x : rec_sizes_g14g;
    uint32_t ctl_bytes = is_x ? G14V27_CONTROL_BYTES_G14X : G14V27_CONTROL_BYTES;
    uint32_t ids_bytes = is_x ? G14V27_IDS_BYTES_G14X : G14V27_IDS_BYTES;
    uint32_t dir_bytes = is_x ? G14V27_DIRECTORY_BYTES_G14X : G14V27_DIRECTORY_BYTES;
    uint8_t *dir;
    uint8_t *r;
    uint32_t i;
    int st;

    /* 1. Extra (0x88 B), Status (0x20 B), Boot page (16 KiB) */
    if ((st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED, G14V27_EXTRA_BYTES,
                                           G14V27_PROT_FW_SHARED_RW, &s->extra)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED, G14V27_STATUS_BYTES,
                                           G14V27_PROT_FW_SHARED_RW, &s->status)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED_RO, (uint32_t)PAGE_SIZE,
                                           G14V27_PROT_FW_SHARED_RO, &s->boot_page)) != 0)
        return st;

    /* 2. Stamp arrays (128 slots x G14V27_EVENT_STAMP_STRIDE = 8 KiB each) */
    if ((st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED,
                                           128u * G14V27_EVENT_STAMP_STRIDE,
                                           G14V27_PROT_FW_SHARED_RW, &s->stamps)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_PRIV,
                                           128u * G14V27_EVENT_STAMP_STRIDE,
                                           G14V27_PROT_FW_PRIV_RW, &s->fw_stamps)) != 0)
        return st;

    /* 3. Buffer manager control page: mapped in BOTH ctx 0 low (0x20_0000_0000) and high */
    if (b->config.graph_ops.allocate(b->config.graph_ops.context, 0x100u, 1u,
                                     &s->bufmgr_ctl.buf) != 0 ||
        s->bufmgr_ctl.buf.cpu == NULL || s->bufmgr_ctl.buf.pages == NULL ||
        s->bufmgr_ctl.buf.page_count != 1u)
        return AGXW_G17_BOOT_ERR_DMA;
    memset(s->bufmgr_ctl.buf.cpu, 0, (size_t)PAGE_SIZE);
    clean_poc(b, s->bufmgr_ctl.buf.cpu, (size_t)PAGE_SIZE);
    s->bufmgr_ctl.va = G14V27_IOVA_BUFMGR_HIGH;
    s->bufmgr_ctl.size = (uint32_t)PAGE_SIZE;
    if ((st = map_fw_pages(b, G14V27_IOVA_BUFMGR_LOW, s->bufmgr_ctl.buf.pages, 1u,
                           G14V27_PROT_GPU_SHARED_RW, 1)) != 0 ||
        (st = map_fw_pages(b, G14V27_IOVA_BUFMGR_HIGH, s->bufmgr_ctl.buf.pages, 1u,
                           G14V27_PROT_FW_SHARED_RW, 0)) != 0)
        return st;

    /* 4. GPU read-write range anchor page so L2 entry exists before boot mirror */
    if ((st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_GPU, (uint32_t)PAGE_SIZE,
                                           G14V27_PROT_GPU_FW_SHARED_RW, &s->gpu_anchor)) != 0)
        return st;

    /* 5. 34 channel allocations (13 TX state/ring pairs + 4 RX state/ring pairs) */
    for (i = 0u; i < G14V27_CHANNEL_COUNT; i++)
    {
        uint32_t sz = channel_alloc_size(i);
        int is_tx_ring = (i < 26u && (i % 2u) == 1u);
        uint32_t arena = is_tx_ring ? G14V27_ARENA_PRIV : G14V27_ARENA_SHARED;
        uint32_t prot = is_tx_ring ? G14V27_PROT_FW_PRIV_RW : G14V27_PROT_FW_SHARED_RW;
        st = agxw_g14_v27_2_boot_alloc_fw(b, arena, sz, prot, &s->channels[i]);
        if (st != 0)
            return st;
    }

    /* 6. Hardware, Controller, Globals, Power, Control, Flush ring, Engine records, IDs, Logs */
    if ((st = build_hardware(b, s)) != 0 || (st = build_controller(b, s)) != 0 ||
        (st = build_globals_and_power(b, s)) != 0)
        return st;

    if ((st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED, ctl_bytes,
                                           G14V27_PROT_FW_SHARED_RW, &s->control)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED, 0x40u + 256u * 0x18u,
                                           G14V27_PROT_FW_SHARED_RW, &s->flush_ring)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_PRIV, ids_bytes,
                                           G14V27_PROT_FW_PRIV_RW, &s->ids)) != 0 ||
        (st = agxw_g14_v27_2_boot_alloc_fw(
             b, G14V27_ARENA_SHARED,
             G14V27_LOG_THREADS * G14V27_RING_RECORDS * G14V27_LOG_PAYLOAD_BYTES,
             G14V27_PROT_FW_SHARED_RW, &s->log_payloads)) != 0)
        return st;
    if (is_x)
    {
        /* G14X GPU-accessible parameter-buffer descriptor page (dir+0x2d0/+0x2d8). */
        st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_GPU, (uint32_t)PAGE_SIZE,
                                          G14V27_PROT_GPU_FW_SHARED_RW, &s->pb_desc);
        if (st != 0)
            return st;
    }

    /* Control flush ring + install_request = 1 */
    st64(s->control.buf.cpu, g14_ctl_flush_off(s), s->flush_ring.va);
    st64(s->control.buf.cpu, g14_ctl_flush_off(s) + 8u, s->flush_ring.va + 0x40u);
    st32(s->control.buf.cpu, g14_ctl_install_req_off(s), 1u);
    clean_poc(b, s->control.buf.cpu, ctl_bytes);

    /* 5 directory engine records */
    for (i = 0u; i < 5u; i++)
    {
        st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_PRIV, rec_sizes[i],
                                          G14V27_PROT_FW_PRIV_RW, &s->dir_records[i]);
        if (st != 0)
            return st;
    }

    /* 7. Directory (0x4c8 bytes on G14G, 0x4b8 bytes on G14X) */
    st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_PRIV, dir_bytes,
                                      G14V27_PROT_FW_PRIV_RW, &s->directory);
    if (st != 0)
        return st;
    dir = s->directory.buf.cpu;

    /* 13 TX channel descriptors at +0x20 (stride 0x20) + 8 RX pointers at +0x1c0 */
    for (i = 0u; i < 13u; i++)
    {
        size_t off = 0x20u + (size_t)i * 0x20u;
        uint64_t state_va = s->channels[i * 2u].va;
        st64(dir, off + 0u, state_va);
        st64(dir, off + 8u, state_va + 0x10u);
        st64(dir, off + 16u, state_va + 0x20u);
        st64(dir, off + 24u, s->channels[i * 2u + 1u].va);
    }
    for (i = 0u; i < 8u; i++)
        st64(dir, 0x1c0u + (size_t)i * 8u, s->channels[26u + i].va);

    st64(dir, 0x000u, s->hardware.va);
    st64(dir, 0x008u, s->dir_records[0].va);
    for (i = 0u; i < 5u; i++)
        st64(dir, rec_offs[i], s->dir_records[i].va);
    st64(dir, is_x ? G14V27_DIR_CONTROLLER_OFF_G14X : G14V27_DIR_CONTROLLER_OFF, s->controller.va);
    st64(dir, 0x200u, s->log_payloads.va);
    if (is_x)
        st32(dir, 0x250u, 1u); /* Layout::firmware_log = true on G14X */
    st64(dir, 0x2c8u, s->ids.va);
    if (is_x)
    {
        st64(dir, 0x2d0u, s->pb_desc.va);
        st64(dir, 0x2d8u, s->pb_desc.va);
    }
    else
    {
        st64(dir, 0x2d0u, s->ids.va + 0x1000u);
        st64(dir, 0x2d8u, s->ids.va + 0x1300u);
    }
    st64(dir, 0x2e0u, G14V27_IOVA_BUFMGR_LOW);
    st64(dir, 0x2e8u, G14V27_IOVA_BUFMGR_HIGH);
    dir[is_x ? G14V27_DIR_MARKER_OFF_G14X : G14V27_DIR_MARKER_OFF] = 0xffu;
    clean_poc(b, dir, dir_bytes);

    /* 8. Persistent queues: TA (slot 1, ring 0), FS (slot 2, ring 1), CP (slot 0, ring 8) */
    if ((st = init_dm_queue(b, &s->queues[G14V27_DM_TILER], 1u, G14V27_SUBMIT_RING_TA,
                            G14V27_RENDER_GROUP, s->dir_records[1].va)) != 0 ||
        (st = init_dm_queue(b, &s->queues[G14V27_DM_FRAGMENT], 2u, G14V27_SUBMIT_RING_FS,
                            G14V27_RENDER_GROUP, s->dir_records[2].va)) != 0 ||
        (st = init_dm_queue(b, &s->queues[G14V27_DM_COMPUTE], 0u, G14V27_SUBMIT_RING_CP,
                            G14V27_COMPUTE_GROUP, s->dir_records[3].va)) != 0)
        return st;

    /* 9. 48-slot command pool */
    if ((st = init_command_pool(b, s)) != 0)
        return st;

    /* 10. Boot compute job (ctx 0 client buffer + boot cmd/stream/tracking/cursor/ts) */
    {
        uint32_t preempt1 = s->chip->compute_preempt1_size;
        uint64_t client_span = ((uint64_t)preempt1 + 0x4000u + PAGE_MASK) & ~PAGE_MASK;
        uint32_t client_pages = (uint32_t)(client_span >> 14);
        struct agxw_g14v27_compute_desc cdesc;
        uint8_t *ring_cpu;

        if (b->config.graph_ops.allocate(b->config.graph_ops.context, 0x101u, client_pages,
                                         &s->boot_client.buf) != 0 ||
            s->boot_client.buf.cpu == NULL || s->boot_client.buf.pages == NULL ||
            s->boot_client.buf.page_count != client_pages)
            return AGXW_G17_BOOT_ERR_DMA;
        memset(s->boot_client.buf.cpu, 0, (size_t)client_span);
        /* CDM Stream Terminate block (type 2 in bits 31:29 = 0x40000000) */
        st32(s->boot_client.buf.cpu, (size_t)preempt1 + 0x2000u, UINT32_C(0x40000000));
        clean_poc(b, s->boot_client.buf.cpu, (size_t)client_span);
        s->boot_client.va = G14V27_IOVA_BOOT_CLIENT;
        s->boot_client.size = (uint32_t)client_span;
        if ((st = map_fw_pages(b, G14V27_IOVA_BOOT_CLIENT, s->boot_client.buf.pages,
                               client_pages, G14V27_PROT_GPU_SHARED_RW, 1)) != 0)
            return st;

        uint32_t boot_cmd_bytes = is_x ? 0xc00u : 0x400u;
        uint32_t boot_cmd_arena = is_x ? G14V27_ARENA_GPU : G14V27_ARENA_SHARED;
        uint32_t boot_cmd_prot = is_x ? G14V27_PROT_GPU_FW_SHARED_RW : G14V27_PROT_FW_SHARED_RW;
        if ((st = agxw_g14_v27_2_boot_alloc_fw(b, boot_cmd_arena, boot_cmd_bytes,
                                               boot_cmd_prot, &s->boot_cmd)) != 0 ||
            (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_PRIV, G14V27_STREAM_STRIDE,
                                               G14V27_PROT_FW_PRIV_RW, &s->boot_stream)) != 0 ||
            (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_PRIV, G14V27_TRACKING_STRIDE,
                                               G14V27_PROT_FW_PRIV_RW, &s->boot_tracking)) != 0 ||
            (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED, 0x90u,
                                               G14V27_PROT_FW_SHARED_RW, &s->boot_cursor)) != 0 ||
            (st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED, 0x80u,
                                               G14V27_PROT_FW_SHARED_RW, &s->boot_ts)) != 0)
            return st;

        st64(s->boot_tracking.buf.cpu, 0u, s->boot_cursor.va);
        clean_poc(b, s->boot_tracking.buf.cpu, G14V27_TRACKING_STRIDE);

        s->queues[G14V27_DM_COMPUTE].stamp_cur = 0x100u;
        memset(&cdesc, 0, sizeof(cdesc));
        cdesc.cmd_va = s->boot_cmd.va;
        cdesc.stream_va = s->boot_stream.va;
        cdesc.tracking_va = s->boot_tracking.va;
        cdesc.timestamps_va = s->boot_ts.va;
        cdesc.queue_va = s->queues[G14V27_DM_COMPUTE].queue.va;
        cdesc.slot = s->queues[G14V27_DM_COMPUTE].event_slot;
        cdesc.stamp_va = agxw_g14_v27_2_boot_stamp_va(s, cdesc.slot);
        cdesc.fw_stamp_va = agxw_g14_v27_2_boot_fw_stamp_va(s, cdesc.slot);
        cdesc.compute_state_va = s->queues[G14V27_DM_COMPUTE].engine_state_va;
        cdesc.stamp_value = 0x100u;
        cdesc.context = 0u;
        cdesc.sequence = 0u;
        cdesc.cdm_base = s->boot_client.va + (uint64_t)preempt1 + 0x2000u;
        cdesc.cdm_end = cdesc.cdm_base + 8u;
        cdesc.usc_base = G14V27_DEFAULT_USC_BASE;
        cdesc.preempt_va = s->boot_client.va;
        cdesc.preempt1_size = preempt1;
        cdesc.is_g14x = s->chip->is_g14x;

        if (agxw_g14_v27_2_encode_compute(s->boot_cmd.buf.cpu, boot_cmd_bytes,
                                          s->boot_stream.buf.cpu, G14V27_STREAM_STRIDE,
                                          &cdesc) != 0)
            return AGXW_G17_BOOT_ERR_GRAPH;
        clean_poc(b, s->boot_stream.buf.cpu, G14V27_STREAM_STRIDE);
        clean_poc(b, s->boot_cmd.buf.cpu, boot_cmd_bytes);

        /* Place boot command pointer at compute queue position 0 & ring index 0 */
        st64(s->queues[G14V27_DM_COMPUTE].pointers.buf.cpu, 0u, s->boot_cmd.va);
        clean_poc(b, s->queues[G14V27_DM_COMPUTE].pointers.buf.cpu, 8u);

        ring_cpu = s->channels[2u * G14V27_SUBMIT_RING_CP + 1u].buf.cpu;
        memset(ring_cpu, 0, G14V27_SUBMISSION_BYTES);
        st64(ring_cpu, 8u, s->queues[G14V27_DM_COMPUTE].queue.va);
        st32(ring_cpu, 16u, G14V27_DM_COMPUTE);
        st16(ring_cpu, 20u, 1u);
        ring_cpu[22] = (uint8_t)s->queues[G14V27_DM_COMPUTE].event_slot;
        ring_cpu[23] = 1u; /* first = true */
        clean_poc(b, ring_cpu, G14V27_SUBMISSION_BYTES);
    }

    /* 11. InitDataG14V27_2 root (0xc8 bytes, shared_ro) */
    st = agxw_g14_v27_2_boot_alloc_fw(b, G14V27_ARENA_SHARED_RO, G14V27_INITDATA_BYTES,
                                      G14V27_PROT_FW_SHARED_RO, &s->root);
    if (st != 0)
        return st;
    r = s->root.buf.cpu;

    {
        uint32_t is_27_3 = (b->config.fw_v27_3 != 0u) ||
                           (agxw_g17_fw_text_is_v27_3(b->config.g15c_text.cpu,
                                                      b->config.g15c_text.size) != 0u);
        uint64_t fw_word = is_27_3 != 0u
                               ? (is_x ? G14V27_FIRMWARE_WORD_G14X_27_3 : G14V27_FIRMWARE_WORD_27_3)
                               : (is_x ? G14V27_FIRMWARE_WORD_G14X : G14V27_FIRMWARE_WORD);
        st64(r, 0x00u, fw_word);
    }
    st64(r, 0x08u, s->boot_page.va);
    st64(r, 0x18u, s->directory.va);
    st64(r, 0x20u, s->globals.va);
    st32(r, 0x28u, 0u); /* role */
    st32(r, 0x2cu, 1u); /* host_mapped_fw_allocations */
    st16(r, 0x30u, 0x4000u);
    r[0x32] = 14u; /* uat_page_bits */
    r[0x33] = 3u;  /* uat_num_levels */
    write_uat_level_info(r + 0x34u, 36u, 8u, s->chip->uat_oas);
    write_uat_level_info(r + 0x54u, 25u, 2048u, s->chip->uat_oas);
    write_uat_level_info(r + 0x74u, 14u, 2048u, s->chip->uat_oas);
    st64(r, 0xa8u, s->status.va);
    st64(r, 0xb0u, s->control.va);
    st64(r, 0xb8u, s->power.va);
    st64(r, 0xc0u, s->extra.va);
    clean_poc(b, r, G14V27_INITDATA_BYTES);
    barrier(b);

    return agxw_g14_v27_2_boot_mirror_l2(b);
}

/* ---- RX Ring Drain, GrowTVB Replies & Idle Policy ---------------------------------- */

static int devctl_send_grow_reply(struct agxw_g17_boot *b, struct agxw_g14v27_boot_state *s,
                                  uint32_t vm, uint32_t buf_slot, uint32_t counter,
                                  uint32_t subpipe, uint64_t halt_count, int granted)
{
    uint8_t *state = s->channels[2u * G14V27_DEVCTL_RING].buf.cpu;
    uint8_t *ring = s->channels[2u * G14V27_DEVCTL_RING + 1u].buf.cpu;
    uint32_t c0, c1, w, next;
    size_t at;

    c0 = ld32(state, 0x00u);
    c1 = ld32(state, 0x10u);
    w = ld32(state, 0x20u);
    if (c0 >= G14V27_RING_RECORDS || c1 >= G14V27_RING_RECORDS || w >= G14V27_RING_RECORDS)
        return AGXW_G17_BOOT_ERR_PROTOCOL;
    next = (w + 1u) % G14V27_RING_RECORDS;
    if (next == c0 || next == c1)
        return AGXW_G17_BOOT_ERR_BUSY;

    at = (size_t)w * G14V27_CONTROL_MSG_BYTES;
    memset(ring + at, 0, G14V27_CONTROL_MSG_BYTES);
    st32(ring, at + 0u, G14V27_DEVCTL_GROW_REPLY);
    st32(ring, at + 4u, granted ? 1u : 0u);
    st32(ring, at + 8u, buf_slot);
    st32(ring, at + 12u, vm);
    st32(ring, at + 16u, counter);
    st32(ring, at + 20u, subpipe);
    st32(ring, at + 24u, (uint32_t)halt_count);
    st32(ring, at + 28u, (uint32_t)(halt_count >> 32));
    clean_poc(b, ring + at, G14V27_CONTROL_MSG_BYTES);
    barrier(b);

    st32(state, 0x20u, next);
    clean_poc(b, state, 0x30u);
    barrier(b);

    b->tvb_grow_replies++;
    return tx_send(b, G14V27_EP_DOORBELL, G14V27_DEVICE_CONTROL_KICK, WAIT_TX_RUN_US);
}

static void drain_aux_rx_rings(struct agxw_g17_boot *b, struct agxw_g14v27_boot_state *s)
{
    uint32_t th;

    /* 1. Log rings (9 threads, state stride 0x30) */
    {
        uint8_t *lstate = s->channels[2u * G14V27_LOG_RINGS].buf.cpu;
        for (th = 0u; th < G14V27_LOG_THREADS; th++)
        {
            size_t off = (size_t)th * 0x30u;
            uint32_t rd = ld32(lstate, off);
            uint32_t wr = ld32(lstate, off + 0x20u);
            if (rd != wr && wr < G14V27_RING_RECORDS)
            {
                st32(lstate, off, wr);
                clean_poc(b, lstate + off, 0x30u);
            }
        }
    }

    /* 2. Trace ring (512 records) */
    {
        uint8_t *tstate = s->channels[2u * G14V27_TRACE_RING].buf.cpu;
        uint32_t rd = ld32(tstate, 0u);
        uint32_t wr = ld32(tstate, 0x20u);
        if (rd != wr && wr < G14V27_TRACE_RECORDS)
        {
            uint32_t n = (wr + G14V27_TRACE_RECORDS - rd) % G14V27_TRACE_RECORDS;
            b->trace.trace_records += n;
            st32(tstate, 0u, wr);
            clean_poc(b, tstate, 0x30u);
        }
    }

    /* 3. Statistics ring (256 records) */
    {
        uint8_t *sstate = s->channels[2u * G14V27_STATS_RING].buf.cpu;
        uint32_t rd = ld32(sstate, 0u);
        uint32_t wr = ld32(sstate, 0x20u);
        if (rd != wr && wr < G14V27_RING_RECORDS)
        {
            st32(sstate, 0u, wr);
            clean_poc(b, sstate, 0x30u);
        }
    }
    barrier(b);
}

static int drain_event_ring(struct agxw_g17_boot *b, struct agxw_g14v27_boot_state *s,
                            int allow_recovery_flag)
{
    uint8_t *estate = s->channels[2u * G14V27_EVENT_RING].buf.cpu;
    uint8_t *ering = s->channels[2u * G14V27_EVENT_RING + 1u].buf.cpu;
    uint32_t guard;
    int saw_error = 0;

    for (guard = 0u; guard < G14V27_RING_RECORDS; guard++)
    {
        uint32_t rd = ld32(estate, 0x00u);
        uint32_t wr = ld32(estate, 0x20u);
        size_t at;
        uint32_t kind;

        if (rd >= G14V27_RING_RECORDS || wr >= G14V27_RING_RECORDS)
            return AGXW_G17_BOOT_ERR_PROTOCOL;
        if (rd == wr)
            break;

        at = (size_t)rd * G14V27_RX_MSG_BYTES;
        kind = ld32(ering, at);
        b->trace.reports_drained++;

        if (kind == G14V27_EVENT_GROW)
        {
            uint32_t vm = ld32(ering, at + 4u);
            uint32_t buf_slot = ld32(ering, at + 8u);
            uint32_t counter = ld32(ering, at + 12u);
            uint32_t subpipe = ld32(ering, at + 16u);
            uint64_t halt_cnt =
                (uint64_t)ld32(ering, at + 20u) | ((uint64_t)ld32(ering, at + 24u) << 32);
            uint64_t cur_halt = ld64(s->control.buf.cpu, g14_ctl_recov_gen_off(s));
            s->grow_events++;
            if (halt_cnt == cur_halt)
            {
                int granted = (s->grow_fn != NULL) ? s->grow_fn(s->grow_ctx, vm, buf_slot) : 0;
                int rst = devctl_send_grow_reply(b, s, vm, buf_slot, counter, subpipe, halt_cnt,
                                                 granted);
                if (rst == AGXW_G17_BOOT_ERR_BUSY)
                    break; /* leave GrowTVB at head until DevCtl ring has space */
                if (rst != 0)
                    return rst;
            }
        }
        else if (kind == G14V27_EVENT_CHANNEL_ERR)
        {
            uint32_t w;
            s->error_events++;
            for (w = 0u; w < 18u; w++)
                s->last_error_words[w] = ld32(ering, at + (size_t)w * 4u);
            st32(estate, 0x00u, (rd + 1u) % G14V27_RING_RECORDS);
            clean_poc(b, estate, 0x30u);
            barrier(b);
            return AGXW_G17_BOOT_ERR_REPORT;
        }
        else if (kind == G14V27_EVENT_FAULT || kind == G14V27_EVENT_TIMEOUT)
        {
            uint32_t w;
            s->recovery_events++;
            s->error_events++;
            b->trace.recovery_events++;
            s->recover_diag.error_events++;
            s->recover_diag.last_error_word0 = kind;
            for (w = 0u; w < 18u; w++)
                s->last_error_words[w] = ld32(ering, at + (size_t)w * 4u);
            if (allow_recovery_flag)
            {
                s->halted = 1u;
                agxw_g14_v27_2_boot_capture_fault_snapshot(b);
                saw_error = 1;
            }
        }
        else
        {
            s->stage_events++;
        }

        st32(estate, 0x00u, (rd + 1u) % G14V27_RING_RECORDS);
        clean_poc(b, estate, 0x30u);
        barrier(b);
    }

    drain_aux_rx_rings(b, s);
    return saw_error ? AGXW_G17_BOOT_ERR_REPORT : 0;
}

static int publish_idle_policy(struct agxw_g17_boot *b, struct agxw_g14v27_boot_state *s,
                               int allow_off, uint32_t *out_next, uint32_t *out_gen)
{
    uint8_t *state = s->channels[2u * G14V27_DEVCTL_RING].buf.cpu;
    uint8_t *ring = s->channels[2u * G14V27_DEVCTL_RING + 1u].buf.cpu;
    uint32_t c0 = ld32(state, 0x00u);
    uint32_t c1 = ld32(state, 0x10u);
    uint32_t w = ld32(state, 0x20u);
    size_t glb_idle_off = g14_glb_idle_gen_off(s);
    size_t ctl_ack_off = g14_ctl_idle_ack_off(s);
    uint32_t host_gen = ld32(s->globals.buf.cpu, glb_idle_off);
    uint32_t fw_gen = ld32(s->control.buf.cpu, ctl_ack_off);
    uint32_t gen = (host_gen > fw_gen ? host_gen : fw_gen) + 1u;
    uint32_t next;
    size_t at;

    if (c0 >= G14V27_RING_RECORDS || c1 >= G14V27_RING_RECORDS || w >= G14V27_RING_RECORDS ||
        c0 != w || c1 != w)
        return AGXW_G17_BOOT_ERR_BUSY;

    at = (size_t)w * G14V27_CONTROL_MSG_BYTES;
    memset(ring + at, 0, G14V27_CONTROL_MSG_BYTES);
    st32(ring, at + 0u, G14V27_DEVCTL_IDLE);
    st32(ring, at + 4u, allow_off ? 1u : 0u);
    clean_poc(b, ring + at, G14V27_CONTROL_MSG_BYTES);

    st32(s->globals.buf.cpu, glb_idle_off, gen);
    clean_poc(b, (const uint8_t *)s->globals.buf.cpu + glb_idle_off, 4u);
    barrier(b);

    next = (w + 1u) % G14V27_RING_RECORDS;
    st32(state, 0x20u, next);
    clean_poc(b, state + 0x20u, 4u);
    barrier(b);

    *out_next = next;
    *out_gen = gen;
    return tx_send(b, G14V27_EP_DOORBELL, G14V27_DEVICE_CONTROL_KICK, WAIT_TX_BOOT_US);
}

/* ---- PMGR ps_pmp / ps_gfx Power Control -------------------------------------------- */

static int pmgr_set_domain(struct agxw_g17_boot *b, uint32_t offset, uint32_t target,
                           int clear_auto, uint32_t *before_out, uint32_t *after_out)
{
    uint32_t v = reg32(b, AGXW_G17_WINDOW_GFX1, offset);
    uint64_t t0 = now_ticks(b);
    uint32_t iter;

    if (before_out != NULL)
        *before_out = v;
    if (clear_auto)
        v &= ~G14V27_PMGR_PS_AUTO_ENABLE;
    v = (v & ~G14V27_PMGR_PS_TARGET_MASK) | (target & G14V27_PMGR_PS_TARGET_MASK);
    wreg32(b, AGXW_G17_WINDOW_GFX1, offset, v);

    for (iter = 0u; iter < 10000u; iter++)
    {
        uint32_t cur = reg32(b, AGXW_G17_WINDOW_GFX1, offset);
        if (((cur >> G14V27_PMGR_PS_ACTUAL_SHIFT) & G14V27_PMGR_PS_ACTUAL_MASK) == target)
        {
            if (after_out != NULL)
                *after_out = cur;
            return 0;
        }
        if (elapsed_us(b, t0) >= WAIT_POWER_US)
        {
            if (after_out != NULL)
                *after_out = cur;
            return AGXW_G17_BOOT_ERR_POWER;
        }
        stall_step(b, 1u);
    }
    return AGXW_G17_BOOT_ERR_POWER;
}

/* ---- Boot Sequence (agxw_g14_v27_2_boot_run) --------------------------------------- */

static int admit_clock(struct agxw_g17_boot *b, const struct agxw_g17_boot_config *config)
{
    uint64_t hz = config->counter_hz;
    if (hz == 0u || hz % 1000000u != 0u || hz / 1000000u > AGXW_G17_COUNTER_MAX_TICKS_PER_US)
    {
        b->clock.check = AGXW_G17_CLOCK_UNSUPPORTED;
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    }
    b->ticks_per_us = (uint32_t)(hz / 1000000u);
    b->clock.magic = AGXW_G17_CLOCK_MAGIC;
    b->clock.version = AGXW_G17_CLOCK_VERSION;
    b->clock.bytes = (uint32_t)sizeof(b->clock);
    b->clock.check = AGXW_G17_CLOCK_OK;
    b->clock.counter_hz = hz;
    b->clock.measured_hz = hz;
    b->clock.ticks_per_us = b->ticks_per_us;
    b->clock.best_window = 0u;
    b->clock.qpc_hz = config->qpc_hz;
    memcpy(b->clock.windows, config->counter_windows, sizeof(b->clock.windows));
    return 0;
}

static int fail_boot(struct agxw_g17_boot *b, uint32_t stage, int status, uint64_t detail)
{
    b->trace.stage = stage;
    if (b->trace.failed_stage == 0u)
    {
        b->trace.failed_stage = stage;
        b->trace.status = status;
        b->trace.detail = detail;
    }
    if (b->roles[AGXW_G17_ROLE_GFX].cpu_started)
    {
        agxw_g14_v27_2_boot_fault(b, status, detail);
    }
    return status;
}

int agxw_g14_v27_2_boot_run(struct agxw_g17_boot *b, const struct agxw_g17_boot_ops *ops,
                            const struct agxw_g17_boot_config *config)
{
    struct agxw_g17_buffer state_buf;
    struct agxw_g14v27_boot_state *s;
    struct agxw_kernel_uat_page shadow_upper;
    uint64_t t0;
    uint32_t iter;
    int st;

    if (b == NULL || ops == NULL || config == NULL || ops->read32 == NULL ||
        ops->write32 == NULL || ops->read64 == NULL || ops->write64 == NULL ||
        config->graph_ops.allocate == NULL || config->uat_ops.allocate_page == NULL ||
        config->uat_ops.resolve_page == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    memset(b, 0, sizeof(*b));
    b->ops = *ops;
    b->config = *config;
    b->attempted = 1u;
    b->trace.magic = AGXW_G17_TRACE_MAGIC;
    b->trace.version = AGXW_G17_TRACE_VERSION;
    b->trace.size = (uint32_t)sizeof(b->trace);
    b->trace.stage = AGXW_G17_STAGE_ADMIT;
    b->roles[AGXW_G17_ROLE_GFX].window = AGXW_G17_WINDOW_GFX;

    /* 1. Admit regions and clock */
    if (admit_clock(b, config) != 0)
        return fail_boot(b, AGXW_G17_STAGE_ADMIT, AGXW_G17_BOOT_ERR_ARGUMENT, config->counter_hz);
    if (config->regions[AGXW_G17_REGION_HANDOFF].cpu == NULL ||
        config->regions[AGXW_G17_REGION_HANDOFF].size < G14V27_HANDOFF_MIN ||
        config->regions[AGXW_G17_REGION_TTBS].cpu == NULL ||
        config->regions[AGXW_G17_REGION_TTBS].size < G14V27_TTBS_MIN ||
        config->regions[AGXW_G17_REGION_PAGETABLES].cpu == NULL ||
        config->regions[AGXW_G17_REGION_PAGETABLES].size < G14V27_PAGETABLES_MIN ||
        config->regions[AGXW_G17_REGION_SHARED_L2].cpu == NULL ||
        config->regions[AGXW_G17_REGION_SHARED_L2].size < G14V27_SHARED_L2_MIN ||
        config->lower_root.cpu_cookie == 0u || config->lower_root.physical_address == 0u)
        return fail_boot(b, AGXW_G17_STAGE_ADMIT, AGXW_G17_BOOT_ERR_REGION, 0u);

    /* Allocate boot state struct via graph_ops */
    memset(&state_buf, 0, sizeof(state_buf));
    {
        uint32_t spages = (uint32_t)(((uint64_t)sizeof(*s) + PAGE_MASK) >> 14);
        if (spages == 0u || spages > AGXW_G17_MAX_OBJECT_PAGES ||
            config->graph_ops.allocate(config->graph_ops.context, 0x102u, spages, &state_buf) !=
                0 ||
            state_buf.cpu == NULL)
            return fail_boot(b, AGXW_G17_STAGE_ADMIT, AGXW_G17_BOOT_ERR_DMA, spages);
    }
    s = (struct agxw_g14v27_boot_state *)state_buf.cpu;
    memset(s, 0, sizeof(*s));
    s->self_buf = state_buf;
    s->chip = agxw_g14v27_chip_lookup(config->chip_id);
    s->va_priv = G14V27_IOVA_PRIV_BASE;
    s->va_shared = G14V27_IOVA_SHARED_BASE;
    s->va_shared_ro = G14V27_IOVA_SHARED_RO_BASE;
    s->va_gpu = G14V27_IOVA_GPU_BASE;
    s->va_ts = G14V27_IOVA_TIMESTAMP_BASE;
    s->va_mmio = G14V27_IOVA_MMIO_BASE;
    s->recover_diag.magic = AGXW_G15_RECOVER_DIAG_MAGIC;
    s->recover_diag.version = AGXW_G15_RECOVER_DIAG_VERSION;
    s->recover_diag.size = (uint32_t)sizeof(s->recover_diag);
    b->g14 = s;

    /* 2. Power: ensure PMGR ps_pmp & ps_gfx active with AUTO_ENABLE cleared */
    b->trace.stage = AGXW_G17_STAGE_POWER;
    {
        /* Window 2 is mapped to T8103 PMGR (0x23b700000) when available. */
        uint32_t probe = reg32(b, AGXW_G17_WINDOW_GFX1, G14V27_PMGR_PS_GFX_OFF);
        if (probe != 0u && probe != UINT32_MAX)
        {
            s->has_pmgr_window = 1u;
            st = pmgr_set_domain(b, G14V27_PMGR_PS_PMP_OFF, G14V27_PMGR_PS_ACTIVE, 0,
                                 &b->trace.power_before[0], &b->trace.power_after[0]);
            if (st != 0)
                return fail_boot(b, AGXW_G17_STAGE_POWER, st, b->trace.power_after[0]);
            st = pmgr_set_domain(b, G14V27_PMGR_PS_GFX_OFF, G14V27_PMGR_PS_ACTIVE, 1,
                                 &b->trace.power_before[1], &b->trace.power_after[1]);
            if (st != 0)
                return fail_boot(b, AGXW_G17_STAGE_POWER, st, b->trace.power_after[1]);
        }
    }

    /* 3. Identity: read G13/G14 SGX ID registers dynamically */
    b->trace.stage = AGXW_G17_STAGE_IDENTITY;
    {
        const struct agxw_g14v27_chip_spec *chip = s->chip;
        uint32_t id_ver = reg32(b, AGXW_G17_WINDOW_SGX, G14V27_SGX_ID_VERSION);
        uint32_t id_cnt1 = reg32(b, AGXW_G17_WINDOW_SGX, G14V27_SGX_ID_COUNTS_1);
        uint32_t id_unk18 = reg32(b, AGXW_G17_WINDOW_SGX, UINT32_C(0xd04018));
        uint32_t id_cl = reg32(b, AGXW_G17_WINDOW_SGX, G14V27_SGX_ID_CLUSTERS);
        uint32_t cm0 = 0u, cm1 = 0u, cm2 = 0u;
        uint32_t gen = (id_ver >> 24) & 0xffu;
        uint32_t var = (id_ver >> 16) & 0xffu;
        uint32_t rev = (id_ver >> 8) & 0xffu;
        uint32_t cores = id_cnt1 & 0xffu;
        uint32_t clusters;
        uint32_t dies;
        uint32_t total_slots;
        uint32_t active;

        if (gen != chip->hw_family || var != chip->hw_variant || cores == 0u ||
            cores > chip->max_cores)
            return fail_boot(b, AGXW_G17_STAGE_IDENTITY, AGXW_G17_BOOT_ERR_IDENTITY,
                             ((uint64_t)id_ver << 32) | id_cnt1);
        switch (rev)
        {
        case 0x00u: s->gpu_rev_id = 1u; break; /* A0 */
        case 0x01u: s->gpu_rev_id = 2u; break; /* A1 */
        case 0x10u: s->gpu_rev_id = 3u; break; /* B0 */
        case 0x11u: s->gpu_rev_id = 4u; break; /* B1 */
        case 0x20u: s->gpu_rev_id = 5u; break; /* C0 */
        case 0x21u: s->gpu_rev_id = 6u; break; /* C1 */
        default:
            return fail_boot(b, AGXW_G17_STAGE_IDENTITY, AGXW_G17_BOOT_ERR_IDENTITY, id_ver);
        }

        if (gen == 4u || gen == 5u)
        {
            uint64_t full_mask;
            uint64_t valid_bits;
            cm0 = reg32(b, AGXW_G17_WINDOW_SGX, G14V27_SGX_CORE_MASK_0);
            cm1 = reg32(b, AGXW_G17_WINDOW_SGX, G14V27_SGX_CORE_MASK_1);
            clusters = (id_cl >> 12) & 0xffu;
            dies = chip->num_dies;
            if (clusters == 0u || clusters > chip->max_clusters || (clusters % dies) != 0u)
                return fail_boot(b, AGXW_G17_STAGE_IDENTITY, AGXW_G17_BOOT_ERR_IDENTITY, id_cl);
            total_slots = cores * clusters;
            if (total_slots > 64u)
                return fail_boot(b, AGXW_G17_STAGE_IDENTITY, AGXW_G17_BOOT_ERR_IDENTITY,
                                 total_slots);
            full_mask = ((uint64_t)cm1 << 32) | (uint64_t)cm0;
            valid_bits = (total_slots == 64u) ? UINT64_MAX : ((UINT64_C(1) << total_slots) - 1u);
            full_mask &= valid_bits;
            active = popcount32((uint32_t)full_mask) + popcount32((uint32_t)(full_mask >> 32));
        }
        else
        {
            uint32_t cpd = (id_cnt1 >> 8) & 0xffu;
            uint32_t rem;
            cm0 = reg32(b, AGXW_G17_WINDOW_SGX, G14V27_SGX_CORE_MASKS_G14X);
            cm1 = reg32(b, AGXW_G17_WINDOW_SGX, G14V27_SGX_CORE_MASKS_G14X + 4u);
            cm2 = reg32(b, AGXW_G17_WINDOW_SGX, G14V27_SGX_CORE_MASKS_G14X + 8u);
            dies = (id_cnt1 >> 16) & 0xfu;
            if (dies == 0u || dies != chip->num_dies || cpd == 0u)
                return fail_boot(b, AGXW_G17_STAGE_IDENTITY, AGXW_G17_BOOT_ERR_IDENTITY, id_cnt1);
            clusters = cpd * dies;
            if (clusters > chip->max_clusters)
                return fail_boot(b, AGXW_G17_STAGE_IDENTITY, AGXW_G17_BOOT_ERR_IDENTITY, id_cnt1);
            total_slots = cores * clusters;
            if (total_slots > 96u)
                return fail_boot(b, AGXW_G17_STAGE_IDENTITY, AGXW_G17_BOOT_ERR_IDENTITY,
                                 total_slots);
            rem = total_slots;
            active = popcount32(rem >= 32u ? cm0 : (cm0 & ((UINT32_C(1) << rem) - 1u)));
            rem = (rem > 32u) ? (rem - 32u) : 0u;
            active += popcount32(rem >= 32u ? cm1 : (cm1 & ((UINT32_C(1) << rem) - 1u)));
            rem = (rem > 32u) ? (rem - 32u) : 0u;
            active += popcount32(rem >= 32u ? cm2 : (cm2 & ((UINT32_C(1) << rem) - 1u)));
        }

        if (active == 0u || active > total_slots)
            return fail_boot(b, AGXW_G17_STAGE_IDENTITY, AGXW_G17_BOOT_ERR_IDENTITY, cm0);

        s->num_dies = dies;
        s->num_clusters = clusters;
        s->num_cores = cores;
        s->total_active_cores = active;
        s->core_mask_0 = cm0;
        s->core_mask_1 = cm1;
        s->core_mask_2 = cm2;
        s->id_unk18 = id_unk18;
        s->id_clusters = id_cl;

        /* Normalize trace.id_counts_1 so agxw_g17_params_build sees dies, clusters_per_die, cores */
        b->trace.id_version = id_ver;
        b->trace.id_counts_1 =
            ((dies & 0xfu) << 16) | (((clusters / dies) & 0xffu) << 8) | (cores & 0xffu);
        b->trace.core_masks[0] = cm0;
        b->trace.core_masks[1] = cm1;
        b->trace.core_masks[2] = cm2;
        b->trace.total_cores = active;
    }

    /* Confirm ASC is not already running */
    if ((reg32(b, AGXW_G17_WINDOW_GFX, G14V27_ASC_CPU_CONTROL) & G14V27_ASC_CPU_RUN) != 0u)
        return fail_boot(b, AGXW_G17_STAGE_UAT_PREPARE, AGXW_G17_BOOT_ERR_BUSY, 0u);

    /* 4. UAT prepare: 39/40 shadow upper root + lower root + build 27.2 Root graph */
    b->trace.stage = AGXW_G17_STAGE_UAT_PREPARE;
    memset(&shadow_upper, 0, sizeof(shadow_upper));
    if (config->uat_ops.allocate_page(config->uat_ops.context, 0u, &shadow_upper) != 0 ||
        shadow_upper.cpu_cookie == 0u || shadow_upper.physical_address == 0u)
        return fail_boot(b, AGXW_G17_STAGE_UAT_PREPARE, AGXW_G17_BOOT_ERR_UAT, 0u);
    memset((void *)(uintptr_t)shadow_upper.cpu_cookie, 0, (size_t)PAGE_SIZE);
    memset((void *)(uintptr_t)config->lower_root.cpu_cookie, 0, (size_t)PAGE_SIZE);
    s->shadow_upper = shadow_upper;

    {
        const struct ntasi_agx_uat_params geom = {G14V27_UAT_IAS, (uint8_t)s->chip->uat_oas};
        int32_t urc;
        agxw_kernel_uat_init(&b->mapper, &config->uat_ops);
        urc = agxw_kernel_uat_configure_geometry(&b->mapper, &config->lower_root, &shadow_upper,
                                                 0u, UINT64_MAX - PAGE_MASK, &geom);
        if (urc != AGXW_KERNEL_UAT_OK)
        {
            b->trace.uat_status = urc;
            return fail_boot(b, AGXW_G17_STAGE_UAT_PREPARE, AGXW_G17_BOOT_ERR_UAT,
                             (uint64_t)(int64_t)urc);
        }
    }

    b->trace.lower_root = config->lower_root.physical_address;
    b->trace.upper_root = config->regions[AGXW_G17_REGION_PAGETABLES].physical;

    b->trace.stage = AGXW_G17_STAGE_GRAPH_BUILD;
    st = build_root_graph(b, s);
    if (st != 0)
        return fail_boot(b, AGXW_G17_STAGE_GRAPH_BUILD, st, 0u);

    /* Install TTBAT[0] and announce AP handoff magic before starting ASC */
    {
        uint8_t *ttbs = config->regions[AGXW_G17_REGION_TTBS].cpu;
        uint8_t *handoff = config->regions[AGXW_G17_REGION_HANDOFF].cpu;
        st64(ttbs, 0u, config->lower_root.physical_address | TTB_VALID);
        st64(ttbs, 8u, config->regions[AGXW_G17_REGION_PAGETABLES].physical | TTB_VALID);
        clean_poc(b, ttbs, 16u);
        st64(handoff, G14V27_HANDOFF_MAGIC_AP_OFF, G14V27_HANDOFF_MAGIC_VALUE);
        clean_poc(b, handoff, 64u);
        barrier(b);
    }

    /* Enable DIRQL ISR gating before starting ASC */
    if (b->ops.on_power_state != NULL)
        b->ops.on_power_state(b->ops.context, 1u);

    /* 5. Start GFX ASC CPU */
    b->trace.stage = AGXW_G17_STAGE_CPU_START_GFX;
    {
        uint32_t ctl = reg32(b, AGXW_G17_WINDOW_GFX, G14V27_ASC_CPU_CONTROL);
        wreg32(b, AGXW_G17_WINDOW_GFX, G14V27_ASC_CPU_CONTROL, ctl | G14V27_ASC_CPU_RUN);
        b->roles[AGXW_G17_ROLE_GFX].cpu_started = 1u;
        b->trace.cpu_started_mask |= 1u;
    }

    /* 6. RTKit v12 boot (Linux rtkit.c + g14_v27_2.rs order):
     *    HELLO -> EPMAP(last) -> start system EPs -> wait spontaneous IOP PWR ACK ->
     *    send AP PWR ON (0x20) -> wait AP PWR ACK & handoff_seen -> start EP 0x20/0x21. */
    b->trace.stage = AGXW_G17_STAGE_RTKIT_GFX;
    t0 = now_ticks(b);
    {
        int sys_eps_started = 0;
        int ap_pwr_sent = 0;
        int handoff_seen = 0;
        volatile uint64_t *magic_fw =
            (volatile uint64_t *)(config->regions[AGXW_G17_REGION_HANDOFF].cpu +
                                  G14V27_HANDOFF_MAGIC_FW_OFF);
        struct agxw_g17_role *r = &b->roles[AGXW_G17_ROLE_GFX];
        struct agxw_g17_role_trace *rt = &b->trace.role[AGXW_G17_ROLE_GFX];

        for (iter = 0u; iter < 5000000u; iter++)
        {
            st = drain_mailbox(b);
            if (st != 0)
                return fail_boot(b, AGXW_G17_STAGE_RTKIT_GFX, st, 0u);
            if (!handoff_seen && *magic_fw == G14V27_HANDOFF_MAGIC_VALUE)
                handoff_seen = 1;

            if (r->epmap_done && !sys_eps_started)
            {
                static const uint8_t sys_eps[] = {
                    G14V27_EP_CRASHLOG, G14V27_EP_SYSLOG, G14V27_EP_DEBUG,
                    G14V27_EP_IOREPORT, G14V27_EP_OSLOG,  0x0au,
                };
                uint32_t si;
                for (si = 0u; si < (uint32_t)(sizeof(sys_eps) / sizeof(sys_eps[0])); si++)
                {
                    uint8_t sep = sys_eps[si];
                    if (has_ep(r, sep))
                    {
                        if ((st = start_rtkit_ep(b, sep)) != 0)
                            return fail_boot(b, AGXW_G17_STAGE_RTKIT_GFX, st, sep);
                        rt->started_system_endpoints |= (UINT32_C(1) << sep);
                    }
                }
                sys_eps_started = 1;
            }
            if (sys_eps_started && r->iop_ack && !ap_pwr_sent)
            {
                uint64_t ap_msg =
                    ((uint64_t)G14V27_MGMT_SET_AP_PWR << 52) | UINT64_C(0x20);
                st = tx_send(b, G14V27_EP_MGMT, ap_msg, WAIT_TX_BOOT_US);
                if (st != 0)
                    return fail_boot(b, AGXW_G17_STAGE_RTKIT_GFX, st, 0u);
                ap_pwr_sent = 1;
            }
            if (r->ap_ack && handoff_seen)
                break;
            if (elapsed_us(b, t0) >= WAIT_RTKIT_US)
                return fail_boot(b, AGXW_G17_STAGE_RTKIT_GFX, AGXW_G17_BOOT_ERR_TIMEOUT,
                                 ((uint64_t)r->hello_done << 0) | ((uint64_t)r->epmap_done << 1) |
                                     ((uint64_t)r->iop_ack << 2) | ((uint64_t)r->ap_ack << 3) |
                                     ((uint64_t)handoff_seen << 4));
            sleep_step(b, 50u);
        }

        /* Start application endpoints after RTKit boot completes (g14_v27_2.rs:752-753) */
        if (!has_ep(r, G14V27_EP_FIRMWARE) || !has_ep(r, G14V27_EP_DOORBELL))
            return fail_boot(b, AGXW_G17_STAGE_RTKIT_GFX, AGXW_G17_BOOT_ERR_PROTOCOL,
                             r->endpoints[1]);
        if ((st = start_rtkit_ep(b, G14V27_EP_FIRMWARE)) != 0 ||
            (st = start_rtkit_ep(b, G14V27_EP_DOORBELL)) != 0)
            return fail_boot(b, AGXW_G17_STAGE_RTKIT_GFX, st, 0u);
    }

    /* Confirm firmware linked PAGETABLES L1[2] -> shared_l2 */
    b->trace.stage = AGXW_G17_STAGE_CONFIRM_ROOTS;
    {
        uint64_t pa_mask = agxw_g14v27_pa_mask(s->chip->uat_oas);
        uint64_t l1_2 = ld64(config->regions[AGXW_G17_REGION_PAGETABLES].cpu, 2u * 8u);
        if ((l1_2 & 3u) != 3u ||
            (l1_2 & pa_mask) != config->regions[AGXW_G17_REGION_SHARED_L2].physical)
            return fail_boot(b, AGXW_G17_STAGE_CONFIRM_ROOTS, AGXW_G17_BOOT_ERR_ROOTS, l1_2);
        b->trace.root_adopted[0] = ld64(config->regions[AGXW_G17_REGION_PAGETABLES].cpu, 0u);
        b->trace.root_adopted[1] = ld64(config->regions[AGXW_G17_REGION_PAGETABLES].cpu, 8u);
        b->trace.root_adopted[2] = l1_2;
    }

    /* 7. Send InitData message on EP_FIRMWARE and wait status + 0x14 == 1 */
    b->trace.stage = AGXW_G17_STAGE_INITDATA_GFX;
    b->trace.initdata_root[0] = s->root.va;
    {
        uint64_t init_msg = G14V27_MSG_INIT | (s->root.va & G14V27_INIT_DATA_MASK);
        st = tx_send(b, G14V27_EP_FIRMWARE, init_msg, WAIT_TX_BOOT_US);
        if (st != 0)
            return fail_boot(b, AGXW_G17_STAGE_INITDATA_GFX, st, s->root.va);

        t0 = now_ticks(b);
        for (iter = 0u; iter < 500000u; iter++)
        {
            st = drain_mailbox(b);
            if (st != 0)
                return fail_boot(b, AGXW_G17_STAGE_INITDATA_GFX, st, 0u);
            if (ld32(s->status.buf.cpu, 0x14u) == 1u)
                break;
            if (elapsed_us(b, t0) >= WAIT_INITDATA_US)
                return fail_boot(b, AGXW_G17_STAGE_INITDATA_GFX, AGXW_G17_BOOT_ERR_TIMEOUT,
                                 ld32(s->status.buf.cpu, 0x14u));
            sleep_step(b, 50u);
        }
    }

    /* 8. Publish keep-powered idle policy (Action::Idle { enabled: false }) & wait ack */
    b->trace.stage = AGXW_G17_STAGE_IDLE_POLICY;
    {
        uint32_t want_next = 0u, want_gen = 0u;
        uint8_t *dstate = s->channels[2u * G14V27_DEVCTL_RING].buf.cpu;

        st = publish_idle_policy(b, s, 0, &want_next, &want_gen);
        if (st != 0)
            return fail_boot(b, AGXW_G17_STAGE_IDLE_POLICY, st, 0u);

        t0 = now_ticks(b);
        for (iter = 0u; iter < 500000u; iter++)
        {
            st = drain_mailbox(b);
            if (st != 0)
                return fail_boot(b, AGXW_G17_STAGE_IDLE_POLICY, st, 0u);
            (void)drain_event_ring(b, s, 0);
            if (ld32(dstate, 0x00u) == want_next && ld32(dstate, 0x10u) == want_next &&
                ld32(s->control.buf.cpu, g14_ctl_idle_ack_off(s)) == want_gen)
                break;
            if (elapsed_us(b, t0) >= WAIT_IDLE_POLICY_US)
                return fail_boot(b, AGXW_G17_STAGE_IDLE_POLICY, AGXW_G17_BOOT_ERR_TIMEOUT,
                                 ((uint64_t)ld32(dstate, 0x00u) << 32) |
                                     ld32(s->control.buf.cpu, g14_ctl_idle_ack_off(s)));
            sleep_step(b, 50u);
        }

        /* Wait for firmware command-handler installation */
        t0 = now_ticks(b);
        for (iter = 0u; iter < 500000u; iter++)
        {
            st = drain_mailbox(b);
            if (st != 0)
                return fail_boot(b, AGXW_G17_STAGE_IDLE_POLICY, st, 1u);
            (void)drain_event_ring(b, s, 0);
            if (ld32(s->control.buf.cpu, g14_ctl_install_req_off(s)) == 0u)
                break;
            if (elapsed_us(b, t0) >= WAIT_INSTALL_US)
                return fail_boot(b, AGXW_G17_STAGE_IDLE_POLICY, AGXW_G17_BOOT_ERR_TIMEOUT,
                                 ld32(s->control.buf.cpu, g14_ctl_install_req_off(s)));
            sleep_step(b, 50u);
        }
    }

    /* 9. Publish & retire boot compute job (CDM Stream Terminate in ctx 0) */
    b->trace.stage = AGXW_G17_STAGE_OPENINGS;
    {
        struct agxw_g14v27_dm_queue *cpq = &s->queues[G14V27_DM_COMPUTE];
        uint8_t *sstate = s->channels[2u * G14V27_SUBMIT_RING_CP].buf.cpu;

        cpq->head = 1u;
        st32(cpq->positions.buf.cpu, 0x40u, 1u);
        clean_poc(b, cpq->positions.buf.cpu, 0x60u);
        barrier(b);

        st32(sstate, 0x20u, 1u);
        clean_poc(b, sstate, 0x30u);
        barrier(b);
        cpq->announced = 1u;

        st = tx_send(b, G14V27_EP_DOORBELL, G14V27_KICK_CP, WAIT_TX_BOOT_US);
        if (st != 0)
            return fail_boot(b, AGXW_G17_STAGE_OPENINGS, st, 0u);

        t0 = now_ticks(b);
        for (iter = 0u; iter < 500000u; iter++)
        {
            uint32_t retired, stamp;
            st = drain_mailbox(b);
            if (st != 0)
                return fail_boot(b, AGXW_G17_STAGE_OPENINGS, st, 1u);
            st = drain_event_ring(b, s, 0);
            if (st != 0)
                return fail_boot(b, AGXW_G17_STAGE_OPENINGS, st, 2u);
            retired = ld32(cpq->positions.buf.cpu, 0x00u);
            stamp = agxw_g14_v27_2_boot_read_stamp(b, cpq->event_slot);
            if (retired >= 1u && stamp >= 0x100u)
                break;
            if (elapsed_us(b, t0) >= WAIT_BOOT_JOB_US)
                return fail_boot(b, AGXW_G17_STAGE_OPENINGS, AGXW_G17_BOOT_ERR_TIMEOUT,
                                 ((uint64_t)retired << 32) | stamp);
            sleep_step(b, 50u);
        }

        /* Advance boot job tracking cursor so firmware unlinks it cleanly */
        {
            uint32_t expected = ld32(s->boot_tracking.buf.cpu, 0x0cu);
            if (expected != 0u)
            {
                st32(s->boot_cursor.buf.cpu, 0x00u, expected);
                clean_poc(b, s->boot_cursor.buf.cpu, 0x40u);
                barrier(b);
            }
        }
    }

    s->boot_ready = 1u;
    b->running = 1u;
    b->trace.stage = AGXW_G17_STAGE_RUNNING;
    return 0;
}

/* ---- Runtime Transport, Queues, Pool, Recovery, Power & Diagnostics ---------------- */

uint64_t agxw_g14_v27_2_boot_stamp_va(const struct agxw_g14v27_boot_state *s, uint32_t slot)
{
    return s->stamps.va + (uint64_t)(slot & 127u) * G14V27_EVENT_STAMP_STRIDE;
}

uint64_t agxw_g14_v27_2_boot_fw_stamp_va(const struct agxw_g14v27_boot_state *s, uint32_t slot)
{
    return s->fw_stamps.va + (uint64_t)(slot & 127u) * G14V27_EVENT_STAMP_STRIDE;
}

uint32_t agxw_g14_v27_2_boot_read_stamp(const struct agxw_g17_boot *b, uint32_t slot)
{
    const struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (const struct agxw_g14v27_boot_state *)b->g14 : NULL;
    if (s == NULL || s->stamps.buf.cpu == NULL)
        return 0u;
    return ld32(s->stamps.buf.cpu, (size_t)(slot & 127u) * G14V27_EVENT_STAMP_STRIDE);
}

uint32_t agxw_g14_v27_2_boot_read_fw_stamp(const struct agxw_g17_boot *b, uint32_t slot)
{
    const struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (const struct agxw_g14v27_boot_state *)b->g14 : NULL;
    if (s == NULL || s->fw_stamps.buf.cpu == NULL)
        return 0u;
    return ld32(s->fw_stamps.buf.cpu, (size_t)(slot & 127u) * G14V27_EVENT_STAMP_STRIDE);
}

void agxw_g14_v27_2_boot_set_grow_cb(struct agxw_g17_boot *b, agxw_g14v27_grow_fn fn, void *ctx)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    if (s == NULL)
        return;
    s->grow_fn = fn;
    s->grow_ctx = ctx;
}

int agxw_g14_v27_2_boot_poll(struct agxw_g17_boot *b)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    int st;

    if (b == NULL || s == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;

    st = drain_mailbox(b);
    if (st != 0)
        return st;
    st = drain_event_ring(b, s, 1);
    if (st != 0)
        return st;
    if (ld32(s->control.buf.cpu, g14_ctl_recov_phase_off(s)) != 0u)
    {
        s->halted = 1u;
        agxw_g14_v27_2_boot_capture_fault_snapshot(b);
        return AGXW_G17_BOOT_ERR_REPORT;
    }
    return 0;
}

int agxw_g14_v27_2_boot_reports_pending(struct agxw_g17_boot *b)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    uint8_t *estate;
    if (b == NULL || s == NULL || !b->running || b->faulted)
        return 0;
    estate = s->channels[2u * G14V27_EVENT_RING].buf.cpu;
    if (ld32(estate, 0u) != ld32(estate, 0x20u))
        return 1;
    if (ld32(s->control.buf.cpu, g14_ctl_recov_phase_off(s)) != 0u)
        return 1;
    return 0;
}

int agxw_g14_v27_2_boot_reports_need_wake(struct agxw_g17_boot *b)
{
    return agxw_g14_v27_2_boot_reports_pending(b);
}

int agxw_g14_v27_2_boot_send_control(struct agxw_g17_boot *b, uint32_t role, uint64_t payload)
{
    (void)role;
    if (b == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    return tx_send(b, G14V27_EP_DOORBELL, payload, WAIT_TX_RUN_US);
}

/* ---- Queue Stage/Publish & Kick ---------------------------------------------------- */

int agxw_g14_v27_2_boot_kick_dm(struct agxw_g17_boot *b, uint32_t dm)
{
    uint64_t msg;
    if (b == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    switch (dm)
    {
    case G14V27_DM_TILER: msg = G14V27_KICK_TA; break;
    case G14V27_DM_FRAGMENT: msg = G14V27_KICK_FS; break;
    case G14V27_DM_COMPUTE: msg = G14V27_KICK_CP; break;
    default: return AGXW_G17_BOOT_ERR_ARGUMENT;
    }
    return tx_send(b, G14V27_EP_DOORBELL, msg, WAIT_TX_RUN_US);
}

int agxw_g14_v27_2_boot_stage_and_publish(struct agxw_g17_boot *b, uint32_t dm,
                                          const uint64_t *cmd_vas, uint32_t count,
                                          uint32_t *out_target)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    struct agxw_g14v27_dm_queue *q;
    uint8_t *sstate, *sring;
    uint32_t cap, retired, old_head, used, target;
    uint32_t c0, c1, w, next_w, i;
    size_t entry_off;

    if (b == NULL || s == NULL || !b->running || b->faulted || dm >= 3u ||
        cmd_vas == NULL || count == 0u || count > 4u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    q = &s->queues[dm];
    cap = ld32(q->positions.buf.cpu, 0x50u);
    retired = ld32(q->positions.buf.cpu, 0x00u);
    old_head = q->head;
    if (cap == 0u || cap > G14V27_QUEUE_CAPACITY || retired >= cap || old_head >= cap)
        return AGXW_G17_BOOT_ERR_PROTOCOL;

    used = (old_head + cap - retired) % cap;
    if (used + count >= cap)
        return AGXW_G17_BOOT_ERR_BUSY;

    sstate = s->channels[2u * q->submit_ring].buf.cpu;
    sring = s->channels[2u * q->submit_ring + 1u].buf.cpu;
    c0 = ld32(sstate, 0x00u);
    c1 = ld32(sstate, 0x10u);
    w = ld32(sstate, 0x20u);
    if (c0 >= G14V27_RING_RECORDS || c1 >= G14V27_RING_RECORDS || w >= G14V27_RING_RECORDS)
        return AGXW_G17_BOOT_ERR_PROTOCOL;
    next_w = (w + 1u) % G14V27_RING_RECORDS;
    if (next_w == c0 || next_w == c1)
        return AGXW_G17_BOOT_ERR_BUSY;

    for (i = 0u; i < count; i++)
    {
        uint32_t pos = (old_head + i) % cap;
        st64(q->pointers.buf.cpu, (size_t)pos * 8u, cmd_vas[i]);
        clean_poc(b, (const uint8_t *)q->pointers.buf.cpu + (size_t)pos * 8u, 8u);
    }
    target = (old_head + count) % cap;

    entry_off = (size_t)w * G14V27_SUBMISSION_BYTES;
    memset(sring + entry_off, 0, G14V27_SUBMISSION_BYTES);
    st64(sring, entry_off + 8u, q->queue.va);
    st32(sring, entry_off + 16u, dm);
    st16(sring, entry_off + 20u, (uint16_t)target);
    sring[entry_off + 22u] = (uint8_t)q->event_slot;
    sring[entry_off + 23u] = (uint8_t)(q->announced ? 0u : 1u);
    clean_poc(b, sring + entry_off, G14V27_SUBMISSION_BYTES);
    barrier(b);

    /* Publish head cursor, then submission ring producer */
    q->head = target;
    st32(q->positions.buf.cpu, 0x40u, target);
    clean_poc(b, q->positions.buf.cpu, 0x60u);
    barrier(b);

    st32(sstate, 0x20u, next_w);
    clean_poc(b, sstate, 0x30u);
    barrier(b);
    q->announced = 1u;

    if (out_target != NULL)
        *out_target = target;
    return 0;
}

int agxw_g14_v27_2_boot_dm_retired(const struct agxw_g17_boot *b, uint32_t dm, uint32_t target)
{
    const struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (const struct agxw_g14v27_boot_state *)b->g14 : NULL;
    const struct agxw_g14v27_dm_queue *q;
    uint32_t cap, head, retired, dist_ret, dist_tgt;

    if (s == NULL || dm >= 3u)
        return 0;
    q = &s->queues[dm];
    cap = ld32(q->positions.buf.cpu, 0x50u);
    head = ld32(q->positions.buf.cpu, 0x40u);
    retired = ld32(q->positions.buf.cpu, 0x00u);
    if (cap == 0u || head >= cap || retired >= cap || target >= cap)
        return 0;
    /* render_cursor_reached: distance from retired to head <= distance from target to head */
    dist_ret = (head + cap - retired) % cap;
    dist_tgt = (head + cap - target) % cap;
    return dist_ret <= dist_tgt;
}

void agxw_g14_v27_2_boot_dm_cursors(const struct agxw_g17_boot *b, uint32_t dm, uint32_t *retired,
                                    uint32_t *fetched, uint32_t *head)
{
    const struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (const struct agxw_g14v27_boot_state *)b->g14 : NULL;
    if (s == NULL || dm >= 3u)
    {
        if (retired) *retired = 0u;
        if (fetched) *fetched = 0u;
        if (head) *head = 0u;
        return;
    }
    if (retired) *retired = ld32(s->queues[dm].positions.buf.cpu, 0x00u);
    if (fetched) *fetched = ld32(s->queues[dm].positions.buf.cpu, 0x30u);
    if (head) *head = ld32(s->queues[dm].positions.buf.cpu, 0x40u);
}

/* ---- 48-Slot Double-Buffered Command Pool ------------------------------------------ */

static int pool_try_retire_slot(struct agxw_g17_boot *b, struct agxw_g14v27_cmd_pool *p,
                                uint32_t slot)
{
    uint32_t expected = ld32(p->tracking.buf.cpu, (size_t)slot * G14V27_TRACKING_STRIDE + 0x0cu);
    if (expected == 0u)
        return 0;
    st32(p->cursors.buf.cpu, (size_t)slot * G14V27_CURSOR_STRIDE, expected);
    clean_poc(b, (const uint8_t *)p->cursors.buf.cpu + (size_t)slot * G14V27_CURSOR_STRIDE,
              G14V27_CURSOR_STRIDE);
    barrier(b);
    return 1;
}

void agxw_g14_v27_2_pool_acknowledge(struct agxw_g17_boot *b)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    uint32_t slot;
    if (s == NULL || s->pool.unacked_mask == 0u)
        return;
    for (slot = 0u; slot < G14V27_POOL_SLOTS; slot++)
    {
        if ((s->pool.unacked_mask & (UINT64_C(1) << slot)) != 0u)
        {
            if (pool_try_retire_slot(b, &s->pool, slot))
                s->pool.unacked_mask &= ~(UINT64_C(1) << slot);
        }
    }
}

int agxw_g14_v27_2_pool_alloc_slots(struct agxw_g17_boot *b, uint32_t count, uint32_t out_slots[2])
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    struct agxw_g14v27_cmd_pool *p;
    uint32_t found = 0u, k;

    if (s == NULL || count == 0u || count > 2u || out_slots == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    p = &s->pool;
    agxw_g14_v27_2_pool_acknowledge(b);

    for (k = 0u; k < G14V27_POOL_SLOTS; k++)
    {
        uint32_t slot = (p->next_slot + k) % G14V27_POOL_SLOTS;
        uint32_t linked;
        if ((p->busy_mask & (UINT64_C(1) << slot)) != 0u)
            continue;
        linked = ld32(p->tracking.buf.cpu, (size_t)slot * G14V27_TRACKING_STRIDE + 0x94u);
        if (linked != 0u)
        {
            (void)pool_try_retire_slot(b, p, slot);
            p->skipped++;
            continue;
        }
        out_slots[found++] = slot;
        if (found == count)
            return 0;
    }
    return AGXW_G17_BOOT_ERR_BUSY;
}

void agxw_g14_v27_2_pool_slot_views(struct agxw_g17_boot *b, uint32_t slot, uint8_t **cmd_cpu,
                                    uint64_t *cmd_va, uint8_t **stream_cpu, uint64_t *stream_va,
                                    uint64_t *tracking_va, uint64_t *ts_va)
{
    struct agxw_g14v27_boot_state *s = (struct agxw_g14v27_boot_state *)b->g14;
    struct agxw_g14v27_cmd_pool *p = &s->pool;
    uint32_t second = ((p->published_mask & (UINT64_C(1) << slot)) == 0u) ? 1u : 0u;
    uint32_t cidx = 2u * slot + second;
    uint8_t *tr = (uint8_t *)p->tracking.buf.cpu + (size_t)slot * G14V27_TRACKING_STRIDE;
    uint8_t *ts = (uint8_t *)p->stamps.buf.cpu + (size_t)slot * G14V27_STAMP_STRIDE;

    /* Clear tracking payload (+8..+0x100, preserving cursor ptr at +0) and timestamps */
    memset(tr + 8u, 0, G14V27_TRACKING_STRIDE - 8u);
    clean_poc(b, tr, G14V27_TRACKING_STRIDE);
    memset(ts, 0, G14V27_STAMP_STRIDE);
    clean_poc(b, ts, G14V27_STAMP_STRIDE);

    *cmd_cpu = (uint8_t *)p->commands.buf.cpu + (size_t)cidx * G14V27_CMD_STRIDE;
    *cmd_va = p->commands.va + (uint64_t)cidx * G14V27_CMD_STRIDE;
    *stream_cpu = (uint8_t *)p->streams.buf.cpu + (size_t)slot * G14V27_STREAM_STRIDE;
    *stream_va = p->streams.va + (uint64_t)slot * G14V27_STREAM_STRIDE;
    *tracking_va = p->tracking.va + (uint64_t)slot * G14V27_TRACKING_STRIDE;
    *ts_va = p->stamps.va + (uint64_t)slot * G14V27_STAMP_STRIDE;
    memset(*cmd_cpu, 0, G14V27_CMD_STRIDE);
    memset(*stream_cpu, 0, G14V27_STREAM_STRIDE);
}

void agxw_g14_v27_2_pool_flush_slot(struct agxw_g17_boot *b, uint32_t slot)
{
    struct agxw_g14v27_boot_state *s = (struct agxw_g14v27_boot_state *)b->g14;
    struct agxw_g14v27_cmd_pool *p = &s->pool;
    uint32_t second = ((p->published_mask & (UINT64_C(1) << slot)) == 0u) ? 1u : 0u;
    uint32_t cidx = 2u * slot + second;
    clean_poc(b, (const uint8_t *)p->streams.buf.cpu + (size_t)slot * G14V27_STREAM_STRIDE,
              G14V27_STREAM_STRIDE);
    clean_poc(b, (const uint8_t *)p->commands.buf.cpu + (size_t)cidx * G14V27_CMD_STRIDE,
              G14V27_CMD_STRIDE);
    barrier(b);
}

void agxw_g14_v27_2_pool_mark_published(struct agxw_g17_boot *b, uint32_t slot)
{
    struct agxw_g14v27_boot_state *s = (struct agxw_g14v27_boot_state *)b->g14;
    if (slot < G14V27_POOL_SLOTS)
    {
        s->pool.published_mask ^= (UINT64_C(1) << slot);
        s->pool.busy_mask |= (UINT64_C(1) << slot);
        s->pool.unacked_mask &= ~(UINT64_C(1) << slot);
        s->pool.next_slot = (slot + 1u) % G14V27_POOL_SLOTS;
    }
}

void agxw_g14_v27_2_pool_retire_slot(struct agxw_g17_boot *b, uint32_t slot)
{
    struct agxw_g14v27_boot_state *s = (struct agxw_g14v27_boot_state *)b->g14;
    if (slot >= G14V27_POOL_SLOTS)
        return;
    if (!pool_try_retire_slot(b, &s->pool, slot))
        s->pool.unacked_mask |= (UINT64_C(1) << slot);
    s->pool.busy_mask &= ~(UINT64_C(1) << slot);
}

void agxw_g14_v27_2_pool_read_ts(const struct agxw_g17_boot *b, uint32_t slot, uint64_t *start_out,
                                 uint64_t *end_out)
{
    const struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (const struct agxw_g14v27_boot_state *)b->g14 : NULL;
    if (s == NULL || slot >= G14V27_POOL_SLOTS)
    {
        if (start_out) *start_out = 0u;
        if (end_out) *end_out = 0u;
        return;
    }
    if (start_out)
        *start_out = ld64(s->pool.stamps.buf.cpu, (size_t)slot * G14V27_STAMP_STRIDE);
    if (end_out)
        *end_out = ld64(s->pool.stamps.buf.cpu, (size_t)slot * G14V27_STAMP_STRIDE + 8u);
}

/* ---- TTBAT Context Management ------------------------------------------------------ */

static int valid_context_ttbs(uint32_t ctx, uint64_t ttb0, uint64_t ttb1, int allow_zero)
{
    if (ctx < CONTEXT_MIN || ctx > CONTEXT_MAX)
        return 0;
    if (allow_zero && ttb0 == 0u && ttb1 == 0u)
        return 1;
    if ((ttb0 & TTB_VALID) == 0u || (ttb1 & TTB_VALID) == 0u)
        return 0;
    if ((ttb0 >> 48) != ctx || (ttb1 >> 48) != ctx)
        return 0;
    return 1;
}

static int write_context_locked(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                uint64_t ttb1, int require_empty, int use_lock)
{
    uint8_t *ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    size_t off = (size_t)ctx * 16u;
    int st;

    if (ttbs == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    if (ttb0 == 0u && ttb1 == 0u && (b->job_contexts & (UINT64_C(1) << ctx)) != 0u)
        return AGXW_G17_BOOT_ERR_BUSY;

    if (use_lock)
    {
        st = handoff_lock(b);
        if (st != 0)
            return st;
    }
    if (require_empty && (ld64(ttbs, off) != 0u || ld64(ttbs, off + 8u) != 0u))
    {
        if (use_lock)
            handoff_unlock(b);
        return AGXW_G17_BOOT_ERR_BUSY;
    }
    st64(ttbs, off, ttb0);
    st64(ttbs, off + 8u, ttb1);
    clean_poc(b, ttbs + off, 16u);
    barrier(b);
    if (use_lock)
        handoff_unlock(b);
    hw_tlbi_asid(b, ctx);
    return 0;
}

int agxw_g14_v27_2_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                        uint64_t ttb1)
{
    if (b == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    if (!valid_context_ttbs(ctx, ttb0, ttb1, 0))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    return write_context_locked(b, ctx, ttb0, ttb1, 1, 1);
}

int agxw_g14_v27_2_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                        uint64_t ttb1)
{
    if (b == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    if (!valid_context_ttbs(ctx, ttb0, ttb1, 1))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    return write_context_locked(b, ctx, ttb0, ttb1, 0, 1);
}

int agxw_g14_v27_2_boot_redirect_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                         uint64_t ttb1)
{
    int live;
    if (b == NULL || b->config.regions[AGXW_G17_REGION_TTBS].cpu == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    if (!valid_context_ttbs(ctx, ttb0, ttb1, 1))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    live = (b->running && !b->faulted && !b->powered_off);
    return write_context_locked(b, ctx, ttb0, ttb1, 0, live);
}

/* ---- 4-Phase Same-Boot Recovery Handshake (1 -> 2 -> 3 -> 0) ----------------------- */

int agxw_g14_v27_2_boot_halted(struct agxw_g17_boot *b)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    if (s == NULL || s->control.buf.cpu == NULL)
        return 0;
    return s->halted != 0u || ld32(s->control.buf.cpu, g14_ctl_recov_phase_off(s)) != 0u;
}

uint32_t agxw_g14_v27_2_boot_phase(const struct agxw_g17_boot *b)
{
    const struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (const struct agxw_g14v27_boot_state *)b->g14 : NULL;
    if (s == NULL || s->control.buf.cpu == NULL)
        return 0u;
    return ld32(s->control.buf.cpu, g14_ctl_recov_phase_off(s));
}

int agxw_g14_v27_2_boot_has_fault_snapshot(const struct agxw_g17_boot *b)
{
    const struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (const struct agxw_g14v27_boot_state *)b->g14 : NULL;
    return s != NULL && s->has_fault_snapshot != 0u;
}

uint64_t agxw_g14_v27_2_boot_fault_va(const struct agxw_g17_boot *b)
{
    const struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (const struct agxw_g14v27_boot_state *)b->g14 : NULL;
    return (s != NULL && (s->fault_info_reg & 1u) != 0u) ? s->fault_addr : 0u;
}

void agxw_g14_v27_2_boot_clear_fault_capture(struct agxw_g17_boot *b)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    if (s == NULL)
        return;
    s->has_fault_snapshot = 0u;
    s->fault_info_reg = 0u;
    s->fault_addr = 0u;
}

void agxw_g14_v27_2_boot_capture_fault_snapshot(struct agxw_g17_boot *b)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    int is_x = g14_is_x(s);
    uint32_t fender;
    if (b == NULL || s == NULL || b->powered_off)
        return;
    fender = reg32(b, AGXW_G17_WINDOW_SGX,
                   is_x ? G14V27_SGX_FENDER_STATE_G14X : G14V27_SGX_FENDER_STATE);
    s->fender_state = fender;
    /* Only read SGX FAULT_INFO when Fender reports GPU powered (low nibble != 0) */
    if ((fender & 0xfu) != 0u)
    {
        if (is_x)
        {
            uint64_t fi = reg64(b, AGXW_G17_WINDOW_SGX, G14V27_SGX_FAULT_INFO_G14X);
            s->fault_info_reg = fi;
            s->fault_addr = (fi & 1u) != 0u
                                ? reg64(b, AGXW_G17_WINDOW_SGX, G14V27_SGX_FAULT_ADDR_G14X)
                                : 0u;
        }
        else
        {
            uint64_t fi = reg64(b, AGXW_G17_WINDOW_SGX, G14V27_SGX_FAULT_INFO);
            s->fault_info_reg = fi;
            s->fault_addr = (fi & 1u) != 0u ? ((fi >> 30) << 6) : 0u;
        }
    }
    s->has_fault_snapshot = 1u;
}

int agxw_g14_v27_2_boot_drain_recovery_rings(struct agxw_g17_boot *b)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    int st;
    if (b == NULL || s == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    st = drain_mailbox(b);
    if (st != 0)
        return st;
    (void)drain_event_ring(b, s, 0);
    return 0;
}

struct agxw_g15_recover_diag *agxw_g14_v27_2_boot_recover_diag(struct agxw_g17_boot *b)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    return s != NULL ? &s->recover_diag : NULL;
}

int agxw_g14_v27_2_boot_recover(struct agxw_g17_boot *b, int has_inflight,
                                void (*on_phase1)(void *ctx, int stopped_tiler), void *ctx)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    uint8_t *ctl;
    uint64_t t0, gen;
    uint32_t phase, iter, i;
    int stopped_tiler = 0;
    int kicked_devctl = 0;

    (void)has_inflight;
    if (b == NULL || s == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    ctl = s->control.buf.cpu;

    size_t phase_off = g14_ctl_recov_phase_off(s);
    size_t gen_off = g14_ctl_recov_gen_off(s);

    /* 1. Wait for Phase 1 */
    t0 = now_ticks(b);
    for (iter = 0u; iter < 500000u; iter++)
    {
        int mst = drain_mailbox(b);
        if (mst != 0)
        {
            s->recoveries_failed++;
            s->recover_diag.boot_recoveries_failed++;
            return mst;
        }
        (void)drain_event_ring(b, s, 0);
        phase = ld32(ctl, phase_off);
        if (phase == 1u)
            break;
        if (phase != 0u)
        {
            s->recoveries_failed++;
            s->recover_diag.boot_recoveries_failed++;
            return AGXW_G17_BOOT_ERR_PROTOCOL;
        }
        if (elapsed_us(b, t0) >= WAIT_RECOVERY_PHASE1_US)
        {
            /* No phase 1 open: clear halted latch if idle */
            s->halted = 0u;
            return 0;
        }
        sleep_step(b, 200u);
    }

    gen = ld64(ctl, gen_off);
    if (s->last_recovery_gen != 0u && gen == s->last_recovery_gen)
    {
        s->recoveries_failed++;
        s->recover_diag.boot_recoveries_failed++;
        return AGXW_G17_BOOT_ERR_PROTOCOL;
    }

    /* Inspect recovery snapshot for stopped tiler ((flags & 9) == 9) */
    for (i = 0u; i < G14V27_CTL_RECOVERY_SNAPSHOT_ENTRIES; i++)
    {
        size_t off = G14V27_CTL_RECOVERY_SNAPSHOT + (size_t)i * 8u;
        uint32_t flags = ld32(ctl, off);
        uint32_t target = ld32(ctl, off + 4u);
        if (flags == 0u && target == 0u)
            break;
        if ((flags & G14V27_SNAP_STOPPED_TILER_MASK) == G14V27_SNAP_STOPPED_TILER_MASK)
            stopped_tiler = 1;
    }

    if (on_phase1 != NULL)
        on_phase1(ctx, stopped_tiler);

    /* 2. Answer Phase 2 */
    st32(ctl, phase_off, 2u);
    clean_poc(b, ctl + phase_off, 4u);
    barrier(b);

    /* 3. Wait for Phase 3 with identical generation */
    t0 = now_ticks(b);
    for (iter = 0u; iter < 500000u; iter++)
    {
        int mst = drain_mailbox(b);
        uint64_t cur_gen;
        if (mst != 0)
        {
            s->recoveries_failed++;
            s->recover_diag.boot_recoveries_failed++;
            return mst;
        }
        (void)drain_event_ring(b, s, 0);
        phase = ld32(ctl, phase_off);
        cur_gen = ld64(ctl, gen_off);
        if (phase == 3u && cur_gen == gen)
            break;
        if ((phase != 2u && phase != 3u) || cur_gen != gen)
        {
            s->recoveries_failed++;
            s->recover_diag.boot_recoveries_failed++;
            return AGXW_G17_BOOT_ERR_PROTOCOL;
        }
        if (!kicked_devctl && elapsed_us(b, t0) >= WAIT_RECOVERY_PHASE3_US / 2u)
        {
            kicked_devctl = 1;
            (void)tx_send(b, G14V27_EP_DOORBELL, G14V27_DEVICE_CONTROL_KICK, WAIT_TX_RUN_US);
        }
        if (elapsed_us(b, t0) >= WAIT_RECOVERY_PHASE3_US)
        {
            s->recoveries_failed++;
            s->recover_diag.boot_recoveries_failed++;
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        }
        sleep_step(b, 200u);
    }

    /* 4. Answer Phase 0 to resume firmware */
    st32(ctl, phase_off, 0u);
    clean_poc(b, ctl + phase_off, 4u);
    barrier(b);

    s->last_recovery_gen = gen;
    s->halted = 0u;
    s->recoveries_succeeded++;
    s->recover_diag.boot_recoveries_ok++;
    return 0;
}

/* ---- Stop / Fault / Power-Off / DVFS / Telemetry ----------------------------------- */

static void stop_asc_retained(struct agxw_g17_boot *b)
{
    uint64_t t0;
    uint32_t iter;

    if (!b->roles[AGXW_G17_ROLE_GFX].cpu_started || b->powered_off)
        return;

    b->retained_stop = 1u;
    b->trace.cpu_stop_requested_mask |= 1u;
    b->trace.retained = 1u;
    {
        uint32_t ctl = reg32(b, AGXW_G17_WINDOW_GFX, G14V27_ASC_CPU_CONTROL);
        wreg32(b, AGXW_G17_WINDOW_GFX, G14V27_ASC_CPU_CONTROL, ctl & ~G14V27_ASC_CPU_RUN);
    }

    t0 = now_ticks(b);
    for (iter = 0u; iter < 50000u; iter++)
    {
        uint32_t ctl = reg32(b, AGXW_G17_WINDOW_GFX, G14V27_ASC_CPU_CONTROL);
        uint32_t sts = reg32(b, AGXW_G17_WINDOW_GFX, G14V27_ASC_CPU_STATUS);
        b->stop_last[AGXW_G17_ROLE_GFX][0] = ctl;
        b->stop_last[AGXW_G17_ROLE_GFX][1] = sts;
        if ((ctl & G14V27_ASC_CPU_RUN) == 0u)
        {
            b->retained_stop = 2u;
            break;
        }
        if (elapsed_us(b, t0) >= WAIT_RETAINED_US)
            break;
        sleep_step(b, 50u);
    }
}

void agxw_g14_v27_2_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    struct agxw_g14v27_boot_state *s;
    if (b == NULL)
        return;
    s = (struct agxw_g14v27_boot_state *)b->g14;
    if (s != NULL && !s->has_fault_snapshot)
        agxw_g14_v27_2_boot_capture_fault_snapshot(b);
    if (s != NULL && (s->fault_info_reg & 1u) != 0u && s->fault_addr != 0u)
        detail = s->fault_addr;

    if (!b->faulted)
    {
        b->faulted = 1u;
        b->running = 0u;
        if (b->trace.failed_stage == 0u)
        {
            b->trace.failed_stage = b->trace.stage;
            b->trace.status = status;
            b->trace.detail = detail;
        }
    }
    stop_asc_retained(b);
}

int agxw_g14_v27_2_boot_stop_retained(struct agxw_g17_boot *b)
{
    if (b == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    b->running = 0u;
    stop_asc_retained(b);
    return 0;
}

int agxw_g14_v27_2_boot_gpu_off(struct agxw_g17_boot *b, struct agxw_g17_gpu_off_result *out)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    uint32_t before = 0u, after = 0u;

    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (b == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (b->powered_off)
        return 0;

    if (b->running && !b->faulted)
    {
        /* Request graceful RTKit IOP sleep before halting ASC */
        uint64_t sleep_msg = ((uint64_t)G14V27_MGMT_SET_IOP_PWR << 52) | G14V27_RTKIT_PWR_SLEEP;
        b->roles[AGXW_G17_ROLE_GFX].iop_ack = 0u;
        if (tx_send(b, G14V27_EP_MGMT, sleep_msg, WAIT_TX_RUN_US) == 0)
        {
            uint64_t t0 = now_ticks(b);
            uint32_t iter;
            for (iter = 0u; iter < 50000u; iter++)
            {
                if (drain_mailbox(b) != 0 || b->roles[AGXW_G17_ROLE_GFX].iop_ack)
                    break;
                if (elapsed_us(b, t0) >= WAIT_SLEEP_ACK_US)
                    break;
                sleep_step(b, 50u);
            }
        }
    }

    b->running = 0u;
    stop_asc_retained(b);

    if (b->ops.on_power_state != NULL)
        b->ops.on_power_state(b->ops.context, 0u);

    if (s != NULL && s->has_pmgr_window)
    {
        (void)pmgr_set_domain(b, G14V27_PMGR_PS_GFX_OFF, G14V27_PMGR_PS_OFF, 1, &before, &after);
        if (out != NULL)
            out->power_gfx = after;
    }
    b->powered_off = 1u;
    return 0;
}

int agxw_g14_v27_2_boot_set_effort(struct agxw_g17_boot *b, uint32_t effort)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    uint32_t ceiling;

    if (b == NULL || s == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    if (effort > AGXW_G17_EFFORT_MAX)
        effort = AGXW_G17_EFFORT_MAX;
    b->current_effort = effort;

    /* Map effort [0..0x10000] to Globals ceiling [100..600]; 0 restores full top ceiling
     * so firmware utilization governor scales freely across P1..P6. */
    if (effort == 0u || effort >= AGXW_G17_EFFORT_MAX)
        ceiling = G14V27_T8103_MAX_PSTATE * 100u;
    else
    {
        uint32_t span = (G14V27_T8103_MAX_PSTATE - G14V27_T8103_BASE_PSTATE) * 100u;
        ceiling = G14V27_T8103_BASE_PSTATE * 100u + (uint32_t)(((uint64_t)effort * span) >> 16);
    }

    if (ceiling != s->pstate_ceiling)
    {
        int is_x = g14_is_x(s);
        uint8_t *g = s->globals.buf.cpu;
        size_t o0 = g14_glb_at(is_x, 0x0088u);
        size_t o1 = g14_glb_at(is_x, 0x008cu);
        size_t o2 = g14_glb_at(is_x, 0x0098u);
        st32(g, o0, ceiling);
        st32(g, o1, ceiling);
        st32(g, o2, ceiling);
        clean_poc(b, g + o0, 0x18u);
        barrier(b);
        s->pstate_ceiling = ceiling;
    }
    return 0;
}

int agxw_g14_v27_2_boot_read_perf(const struct agxw_g17_boot *b, struct agxw_g17_perf_snapshot *out)
{
    const struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (const struct agxw_g14v27_boot_state *)b->g14 : NULL;
    uint32_t ps, tgt;

    if (out == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    if (b == NULL || s == NULL || !b->running || b->faulted || s->controller.buf.cpu == NULL)
        return AGXW_G17_BOOT_ERR_STATE;

    ps = ld32(s->controller.buf.cpu, G14V27_CTRL_STATE_OFF);
    tgt = ld32(s->controller.buf.cpu, G14V27_CTRL_TARGET_OFF);
    if (ps >= G14V27_T8103_OPP_COUNT)
        ps = G14V27_T8103_BASE_PSTATE;
    out->actual_pstate = ps;
    out->tgt_pstate = tgt;
    out->max_pstate = G14V27_T8103_MAX_PSTATE;
    out->freq_mhz = g14v27_t8103_freq_mhz[ps];
    out->max_freq_mhz = (s->chip != NULL) ? s->chip->max_freq_mhz : G14V27_T8103_MAX_FREQ_MHZ;
    out->voltage_mv = g14v27_t8103_volt_mv[ps];
    out->max_voltage_mv = g14v27_t8103_volt_mv[G14V27_T8103_MAX_PSTATE];
    out->gpu_power_mw = ld32(s->controller.buf.cpu, G14V27_CTRL_POWER_MW_OFF);
    out->temp_c_raw = ld32(s->controller.buf.cpu, G14V27_CTRL_TEMP_C_OFF);
    out->effort = b->current_effort;
    return 0;
}

void agxw_g14_v27_2_boot_read_stopped(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (struct agxw_g14v27_boot_state *)b->g14 : NULL;
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    out->magic = AGXW_G17_STOPPED_MAGIC;
    out->version = AGXW_G17_STOPPED_VERSION;
    out->size = (uint32_t)sizeof(*out);
    if (b == NULL || s == NULL || b->powered_off)
    {
        out->flags = AGXW_G17_STOPPED_POWER_OFF;
        return;
    }
    if (!s->has_fault_snapshot)
        agxw_g14_v27_2_boot_capture_fault_snapshot(b);
    out->slot[AGXW_G17_STOPPED_FAULT_MASK0] = s->fault_info_reg;
    out->slot[AGXW_G17_STOPPED_FAULT_MASK1] = s->fault_addr;
    out->slot[AGXW_G17_STOPPED_ACTIVE_STATE] = s->fender_state;
    out->gmmu_fault_info = s->fault_info_reg;
    out->gmmu_fault_addr = s->fault_addr;
}

void agxw_g14_v27_2_boot_read_live(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    agxw_g14_v27_2_boot_read_stopped(b, out);
    if (out != NULL)
        out->flags |= AGXW_G17_STOPPED_LIVE;
}

void agxw_g14_v27_2_boot_copy_xray(const struct agxw_g17_boot *b, uint8_t *dst, size_t dst_cap)
{
    const struct agxw_g14v27_boot_state *s =
        (b != NULL) ? (const struct agxw_g14v27_boot_state *)b->g14 : NULL;
    uint32_t i;

    if (dst == NULL || dst_cap < 128u)
        return;
    memset(dst, 0, dst_cap);
    if (s == NULL)
        return;
    st32(dst, 0u, UINT32_C(0x37323447)); /* 'G427' */
    st32(dst, 4u, s->fender_state);
    st64(dst, 8u, s->fault_info_reg);
    st64(dst, 16u, s->fault_addr);
    st32(dst, 24u, s->error_events);
    st32(dst, 28u, s->recovery_events);
    st32(dst, 32u, s->grow_events);
    st32(dst, 36u, agxw_g14_v27_2_boot_phase(b));
    st64(dst, 40u, s->last_recovery_gen);
    for (i = 0u; i < 8u && 48u + (size_t)i * 8u + 8u <= dst_cap; i++)
        st64(dst, 48u + (size_t)i * 8u, s->diag_words[i]);
}
