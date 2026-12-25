/* SPDX-License-Identifier: MIT */
/*
 * End-to-End Verification Harness for Unified M6 / G18G (T8152, J804)
 * Exercises the ACTUAL C implementation across Glass (G18G Boot/Job/UMA/
 * Compute/Render/Params/Translate/Resources/Gen3-DART/AppleDisplayDirect) and
 * Mesa (agx_d3dkmt_core.h) against a strict T8152 hardware & firmware model.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_profile.h"
#include "agxw_agx3_boot.h"
#include "agxw_agx3_job.h"
#include "agxw_agx3_params.h"
#include "agxw_agx3_translate.h"
#include "agxw_unified_resources.h"
#include "agxw_g18_generated.h"
#include "agxw_g18_uma.h"
#include "agxw_g18_compute.h"
#include "agxw_g18_render.h"
#include "agxw_g18_boot.h"
#include "agxw_g18_job.h"
#include "AppleDartCore.h"
#include "AppleDartT8110HandoffMmioCore.h"
#include "AppleDisplayDirectCore.h"
#include "AppleDisplayDirectSessionCore.h"
#include "agx_d3dkmt_core.h"

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);                        \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static void st32_le(uint8_t *p, size_t off, uint32_t v)
{
    p[off + 0] = (uint8_t)(v & 0xffu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xffu);
    p[off + 2] = (uint8_t)((v >> 16) & 0xffu);
    p[off + 3] = (uint8_t)((v >> 24) & 0xffu);
}

static void st64_le(uint8_t *p, size_t off, uint64_t v)
{
    st32_le(p, off, (uint32_t)v);
    st32_le(p, off + 4u, (uint32_t)(v >> 32));
}

static uint32_t ld32_le(const uint8_t *p, size_t off)
{
    return (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) |
           ((uint32_t)p[off + 2] << 16) | ((uint32_t)p[off + 3] << 24);
}

static uint64_t ld64_le(const uint8_t *p, size_t off)
{
    return (uint64_t)ld32_le(p, off) | ((uint64_t)ld32_le(p, off + 4u) << 32);
}

/* ============================================================================
 * Simulated T8152 Hardware & Dual-ASC RTKit-3514 Firmware Model
 * ============================================================================ */

#define SIM_MBOX_DEPTH 64u
#define SIM_MAX_ALLOCS 1024u
#define SIM_PAGE 0x4000u

#define SIM_VA_GFX_QUEUE (AGXW_G18_KERNEL_BASE + UINT64_C(0xc2000000))
#define SIM_VA_GFX_SIGNALS (AGXW_G18_KERNEL_BASE + UINT64_C(0xc2180000))
#define SIM_VA_CMP_QUEUE (AGXW_G18_KERNEL_BASE + UINT64_C(0xc0000000))
#define SIM_VA_CMP_SUPPORT (AGXW_G18_KERNEL_BASE + UINT64_C(0x02020000))

struct sim_mbox_entry {
    uint64_t lo;
    uint64_t hi;
};

struct sim_role_mbox {
    struct sim_mbox_entry rx[SIM_MBOX_DEPTH];
    uint32_t rx_head;
    uint32_t rx_tail;
    uint32_t cpu_ctrl;
    uint32_t boot_started;
    uint32_t initdata_acked;
};

struct sim_alloc {
    uint64_t pa;
    uint8_t *cpu;
    size_t size;
};

struct sim_hw {
    struct sim_role_mbox roles[2];
    uint32_t role_start_order[2];
    uint32_t role_start_count;

    uint32_t psd_state[3];
    uint32_t psd_target[3];
    uint32_t psd_ack_pending[3];
    uint32_t psd_f1_violation;

    uint32_t boot_control_reg;
    uint32_t root_published;
    uint32_t sgx_mmio_before_root;
    uint32_t sgx_mmio_after_root;

    uint32_t power_end_doorbells;
    uint32_t idle_power_off_seen;
    uint32_t tvb_grow_replies;
    uint32_t cl2_doorbells;
    uint32_t recovery_doorbells;

    uint32_t inject_tvb_grow_once;
    uint32_t in_recovery_sim;
    uint32_t cl2_last_cons;
    uint32_t devctl_last_cons;

    uint64_t ticks;

    uint8_t *handoff;
    uint64_t handoff_pa;
    uint8_t *ttbs;
    uint64_t ttbs_pa;
    uint8_t *pagetables;
    uint64_t pagetables_pa;
    uint8_t *shared_l2;
    uint64_t shared_l2_pa;
    uint8_t *gfx_data;
    uint64_t gfx_data_pa;
    uint8_t *gfx1_data;
    uint64_t gfx1_data_pa;

    struct agxw_g17_boot *boot;
    struct agxw_g17_job *job;

    struct sim_alloc allocs[SIM_MAX_ALLOCS];
    uint32_t alloc_count;
    uint64_t next_pa;
    uint64_t *page_arrays[64];
    uint32_t page_array_count;
};

static void sim_rx_push(struct sim_hw *hw, uint32_t role, uint64_t lo, uint64_t hi)
{
    struct sim_role_mbox *m = &hw->roles[role];
    uint32_t next = (m->rx_tail + 1u) % SIM_MBOX_DEPTH;
    CHECK(next != m->rx_head, "sim RX FIFO overflow");
    m->rx[m->rx_tail].lo = lo;
    m->rx[m->rx_tail].hi = hi;
    m->rx_tail = next;
}

static uint32_t sim_rx_count(const struct sim_role_mbox *m)
{
    return (m->rx_tail + SIM_MBOX_DEPTH - m->rx_head) % SIM_MBOX_DEPTH;
}

static uint8_t *sim_alloc_pages(struct sim_hw *hw, size_t size, uint64_t *pa_out)
{
    uint8_t *mem;
    size = (size + SIM_PAGE - 1u) & ~(size_t)(SIM_PAGE - 1u);
    CHECK(hw->alloc_count < SIM_MAX_ALLOCS, "sim alloc table full");
    mem = (uint8_t *)calloc(1, size);
    CHECK(mem != NULL, "calloc failed");
    *pa_out = hw->next_pa;
    hw->allocs[hw->alloc_count].pa = hw->next_pa;
    hw->allocs[hw->alloc_count].cpu = mem;
    hw->allocs[hw->alloc_count].size = size;
    hw->alloc_count++;
    hw->next_pa += (uint64_t)size;
    return mem;
}

static uint8_t *sim_find_pa(struct sim_hw *hw, uint64_t pa)
{
    for (uint32_t i = 0; i < hw->alloc_count; i++) {
        if (pa >= hw->allocs[i].pa && pa < hw->allocs[i].pa + hw->allocs[i].size)
            return hw->allocs[i].cpu + (size_t)(pa - hw->allocs[i].pa);
    }
    return NULL;
}

/* Walk the real kernel UAT page tables (42-bit IAS, 16 KiB pages, L1->L2->L3)
 * to resolve any firmware VA to its backing CPU pointer! */
static uint8_t *sim_resolve_fw_va(struct sim_hw *hw, uint64_t va)
{
    if (hw->boot == NULL)
        return NULL;
    uint64_t ttb1 = ld64_le(hw->ttbs, 8u) & UINT64_C(0x0000ffffffffc000);
    uint8_t *l1 = sim_find_pa(hw, ttb1);
    if (!l1)
        return NULL;
    uint64_t i1 = (va >> 36) & 0x3fu;
    uint64_t e1 = ld64_le(l1, (size_t)i1 * 8u);
    if ((e1 & 3u) != 3u)
        return NULL;
    uint8_t *l2 = sim_find_pa(hw, e1 & UINT64_C(0x0000ffffffffc000));
    if (!l2)
        return NULL;
    uint64_t i2 = (va >> 25) & 0x7ffu;
    uint64_t e2 = ld64_le(l2, (size_t)i2 * 8u);
    if ((e2 & 3u) != 3u)
        return NULL;
    uint8_t *l3 = sim_find_pa(hw, e2 & UINT64_C(0x0000ffffffffc000));
    if (!l3)
        return NULL;
    uint64_t i3 = (va >> 14) & 0x7ffu;
    uint64_t e3 = ld64_le(l3, (size_t)i3 * 8u);
    if ((e3 & 3u) != 3u)
        return NULL;
    uint8_t *pg = sim_find_pa(hw, e3 & UINT64_C(0x0000ffffffffc000));
    if (!pg)
        return NULL;
    return pg + (size_t)(va & 0x3fffu);
}

/* Emit a report record into GFX (role 0) or GFX1 (role 1) report ring ch0/ch1. */
static void sim_emit_report(struct sim_hw *hw, uint32_t role, uint32_t ch, uint32_t type,
                            uint32_t w1, uint32_t w2, uint32_t w3, uint32_t w4)
{
    static const uint32_t caps[2] = {256u, 512u};
    struct agxw_g18_boot_state *s = agxw_g18_state(hw->boot);
    const struct agxw_g18_profile_layout *lay = s->layout;
    uint8_t *priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    size_t sa = lay->priv_status_a[role];
    size_t cur_off = sa + lay->report_cursor[ch];
    size_t rb_off = sa + lay->report_ring[ch];
    uint32_t cap = caps[ch];
    uint32_t prod = ld32_le(priv, cur_off + 0x20u);
    size_t rec = rb_off + (size_t)(prod % cap) * 0x48u;
    memset(priv + rec, 0, 0x48u);
    st32_le(priv, rec + 0x00u, type);
    st32_le(priv, rec + 0x04u, w1);
    st32_le(priv, rec + 0x08u, w2);
    st32_le(priv, rec + 0x0cu, w3);
    st32_le(priv, rec + 0x10u, w4);
    st32_le(priv, cur_off + 0x20u, (prod + 1u) % cap);
    sim_rx_push(hw, role, UINT64_C(0x0042000000000000), 0x20u);
}

/* Emit GFX1 stats ring telemetry sample (tag 0x0b pstate + tag 0x0c power/temp). */
static void sim_emit_stats_sample(struct sim_hw *hw, uint32_t pstate, uint32_t mw, uint32_t temp)
{
    struct agxw_g18_boot_state *s = agxw_g18_state(hw->boot);
    const struct agxw_g18_profile_layout *lay = s->layout;
    uint8_t *priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    size_t sa = lay->priv_status_a[1];
    size_t cur_off = sa + lay->stats_cursor;
    size_t ring = sa + lay->stats_ring;
    uint32_t prod = ld32_le(priv, cur_off + 0x20u);

    size_t r0 = ring + (size_t)(prod % 256u) * 0x48u;
    memset(priv + r0, 0, 0x48u);
    st32_le(priv, r0 + 0x00u, 0x0bu);
    st32_le(priv, r0 + 0x10u, pstate);
    prod = (prod + 1u) % 256u;

    size_t r1 = ring + (size_t)(prod % 256u) * 0x48u;
    memset(priv + r1, 0, 0x48u);
    st32_le(priv, r1 + 0x00u, 0x0cu);
    st32_le(priv, r1 + 0x10u, mw);
    st32_le(priv, r1 + 0x14u, temp);
    prod = (prod + 1u) % 256u;

    st32_le(priv, cur_off + 0x20u, prod);
}

/* Advance inner queue channel pointers when CL2 doorbell rings (simulates GFX firmware). */
static void sim_process_cl2_ring(struct sim_hw *hw)
{
    struct agxw_g18_boot_state *s = agxw_g18_state(hw->boot);
    if (s == NULL)
        return;
    uint8_t *priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
    size_t grid_cl2 = s->layout->priv_grid[0] + s->layout->grid_cl2;
    uint32_t prod = ld32_le(priv, grid_cl2 + 0x20u);
    /* Advance firmware CL2 consumers to producer. */
    st32_le(priv, grid_cl2 + 0x00u, prod);
    st32_le(priv, grid_cl2 + 0x10u, prod);
    hw->cl2_last_cons = prod;

    /* Advance graphics TA (QG_PTR_0=0x200) and 3D (QG_PTR_1=0x300) inner ring pointers. */
    uint8_t *gq = sim_resolve_fw_va(hw, SIM_VA_GFX_QUEUE);
    if (gq != NULL) {
        uint32_t ta_p = ld32_le(gq, 0x200u + 0x40u);
        uint32_t fr_p = ld32_le(gq, 0x300u + 0x40u);
        st32_le(gq, 0x200u + 0x00u, ta_p);
        st32_le(gq, 0x200u + 0x30u, ta_p);
        st32_le(gq, 0x300u + 0x00u, fr_p);
        st32_le(gq, 0x300u + 0x30u, fr_p);
    }

    /* Advance compute (0x100) inner ring pointer if mapped. */
    uint8_t *cq = sim_resolve_fw_va(hw, SIM_VA_CMP_QUEUE);
    if (cq != NULL) {
        uint32_t cp = ld32_le(cq, 0x100u + 0x40u);
        st32_le(cq, 0x100u + 0x00u, cp);
        st32_le(cq, 0x100u + 0x30u, cp);
    }
}

static uint32_t sim_read32(void *ctx, uint32_t window, uint32_t offset)
{
    struct sim_hw *hw = (struct sim_hw *)ctx;
    if (window == AGXW_G17_WINDOW_SGX) {
        if (hw->root_published)
            hw->sgx_mmio_after_root++;
        else
            hw->sgx_mmio_before_root++;
        switch (offset) {
        case 0xd04000u: return 0x0c020000u; /* SGX_ID_VERSION (G18G A0) */
        case 0xd04010u: return 0x00010206u; /* SGX_ID_COUNTS_1 (1 die, 2 clusters, 6 cores) */
        case 0xe01500u: return 0x00000fffu; /* SGX_CORE_MASK_0 (12 active cores) */
        case 0xe90000u: return hw->boot_control_reg; /* SGX_BOOT_CONTROL */
        default: return 0u;
        }
    }
    if (window == AGXW_G17_WINDOW_GFX || window == AGXW_G17_WINDOW_GFX1) {
        uint32_t role = (window == AGXW_G17_WINDOW_GFX) ? 0u : 1u;
        if (offset == 0x44u)
            return hw->roles[role].cpu_ctrl;
        if (offset == 0x48u)
            return (hw->roles[role].cpu_ctrl & 0x10u) ? 0x01u : 0x02u;
        return 0u;
    }
    if (window == AGXW_G18_WINDOW_MBOX_GFX || window == AGXW_G18_WINDOW_MBOX_GFX1) {
        uint32_t role = (window == AGXW_G18_WINDOW_MBOX_GFX) ? 0u : 1u;
        if (offset == 0x20u) {
            uint32_t rxc = sim_rx_count(&hw->roles[role]);
            if (rxc > 0xfu)
                rxc = 0xfu;
            return 0x00000400u | rxc;
        }
        return 0u;
    }
    if (window >= AGXW_G18_WINDOW_PSD_SGX && window <= AGXW_G18_WINDOW_PSD_GFX1) {
        uint32_t idx = window - AGXW_G18_WINDOW_PSD_SGX;
        if (offset == 0x80u) {
            /* F1: reading PSD_STATE while ACK pending consumes ACK on real T8152! */
            if (hw->psd_ack_pending[idx]) {
                hw->psd_f1_violation++;
                hw->psd_ack_pending[idx] = 0u;
            }
            return hw->psd_state[idx];
        }
        if (offset == 0xbcu) {
            if (hw->psd_ack_pending[idx]) {
                hw->psd_ack_pending[idx] = 0u;
                hw->psd_state[idx] = hw->psd_target[idx];
                return 1u;
            }
            return 0u;
        }
        return 0u;
    }
    return 0u;
}

static void sim_write32(void *ctx, uint32_t window, uint32_t offset, uint32_t value)
{
    struct sim_hw *hw = (struct sim_hw *)ctx;
    if (window == AGXW_G17_WINDOW_SGX) {
        if (hw->root_published)
            hw->sgx_mmio_after_root++;
        else
            hw->sgx_mmio_before_root++;
        if (offset == 0xe90000u)
            hw->boot_control_reg = value;
        return;
    }
    if (window == AGXW_G17_WINDOW_GFX || window == AGXW_G17_WINDOW_GFX1) {
        uint32_t role = (window == AGXW_G17_WINDOW_GFX) ? 0u : 1u;
        if (offset == 0x44u) {
            hw->roles[role].cpu_ctrl = value;
            if ((value & 0x10u) != 0u && !hw->roles[role].boot_started) {
                hw->roles[role].boot_started = 1u;
                if (hw->role_start_count < 2u)
                    hw->role_start_order[hw->role_start_count++] = role;
                uint64_t hello = (UINT64_C(1) << 52) | (UINT64_C(12) << 16) | 11u;
                sim_rx_push(hw, role, hello, 0u);
            }
        }
        return;
    }
    if (window >= AGXW_G18_WINDOW_PSD_SGX && window <= AGXW_G18_WINDOW_PSD_GFX1) {
        uint32_t idx = window - AGXW_G18_WINDOW_PSD_SGX;
        if (offset == 0x90u) {
            hw->psd_target[idx] = value & 0x7u;
            hw->psd_ack_pending[idx] = 1u;
        }
        return;
    }
}

static uint64_t sim_read64(void *ctx, uint32_t window, uint32_t offset)
{
    return (uint64_t)sim_read32(ctx, window, offset) |
           ((uint64_t)sim_read32(ctx, window, offset + 4u) << 32);
}

static void sim_write64(void *ctx, uint32_t window, uint32_t offset, uint64_t value)
{
    sim_write32(ctx, window, offset, (uint32_t)value);
    sim_write32(ctx, window, offset + 4u, (uint32_t)(value >> 32));
}

static void sim_read128(void *ctx, uint32_t window, uint32_t offset, uint64_t *lo, uint64_t *hi)
{
    struct sim_hw *hw = (struct sim_hw *)ctx;
    CHECK(window == AGXW_G18_WINDOW_MBOX_GFX || window == AGXW_G18_WINDOW_MBOX_GFX1,
          "read128 on non-mailbox window");
    CHECK(offset == 0x00u, "read128 on non-RECV0 offset");
    uint32_t role = (window == AGXW_G18_WINDOW_MBOX_GFX) ? 0u : 1u;
    struct sim_role_mbox *m = &hw->roles[role];
    CHECK(m->rx_head != m->rx_tail, "read128 on empty RX FIFO");
    *lo = m->rx[m->rx_head].lo;
    *hi = m->rx[m->rx_head].hi;
    m->rx_head = (m->rx_head + 1u) % SIM_MBOX_DEPTH;
}

static void sim_write128(void *ctx, uint32_t window, uint32_t offset, uint64_t lo, uint64_t hi)
{
    struct sim_hw *hw = (struct sim_hw *)ctx;
    CHECK(window == AGXW_G18_WINDOW_MBOX_GFX || window == AGXW_G18_WINDOW_MBOX_GFX1,
          "write128 on non-mailbox window");
    CHECK(offset == 0x10u, "write128 on non-SEND0 offset");
    uint32_t role = (window == AGXW_G18_WINDOW_MBOX_GFX) ? 0u : 1u;
    uint32_t ep = (uint32_t)(hi & 0xffu);

    if (ep == 0u) {
        uint32_t type = (uint32_t)((lo >> 52) & 0xffu);
        if (type == 2u) { /* HELLO_REPLY -> EPMAP with eps 1,2,4,8,0x20,0x21 */
            uint64_t mask = (UINT64_C(1) << 1) | (UINT64_C(1) << 2) | (UINT64_C(1) << 4) |
                            (UINT64_C(1) << 8) | (UINT64_C(1) << 0x20) | (UINT64_C(1) << 0x21);
            uint64_t epmap0 = (UINT64_C(8) << 52) | (mask & 0xffffffffu);
            uint64_t epmap1 = (UINT64_C(8) << 52) | (UINT64_C(1) << 51) | (UINT64_C(1) << 32) |
                              ((mask >> 32) & 0xffffffffu);
            sim_rx_push(hw, role, epmap0, 0u);
            sim_rx_push(hw, role, epmap1, 0u);
        } else if (type == 8u && (lo & (UINT64_C(1) << 51)) != 0u) {
            /* Last EPMAP reply from host -> firmware signals IOP_PWR_ACK (type 7, 0x20). */
            sim_rx_push(hw, role, (UINT64_C(7) << 52) | 0x20u, 0u);
        } else if (type == 11u) { /* AP_PWR -> firmware replies AP_PWR_ACK (type 11, state) */
            uint32_t state = (uint32_t)(lo & 0xffffu);
            sim_rx_push(hw, role, (UINT64_C(11) << 52) | state, 0u);
            if (state == 0x20u) {
                if (role == 0u) {
                    st64_le(hw->handoff, 0x20u, UINT64_C(0x4b1d000000000003));
                    st64_le(hw->handoff, 0x30u, hw->pagetables_pa);
                    st32_le(hw->handoff, 0x08u, 0u);
                }
            } else if (state == 0u) {
                hw->roles[role].cpu_ctrl &= ~0x10u;
            }
        }
        return;
    }

    if (ep == 0x20u) { /* EP_INITDATA */
        hw->roles[role].initdata_acked = 1u;
        hw->root_published = 1u;
        sim_rx_push(hw, role, UINT64_C(0x0009000000000000), 0x20u);
        return;
    }

    if (ep == 0x21u) { /* EP_CONTROL */
        uint32_t hi16 = (uint32_t)((lo >> 48) & 0xffffu);
        struct agxw_g18_boot_state *s = agxw_g18_state(hw->boot);
        if (hi16 == 0x0089u && s != NULL) {
            /* Power-transition-end: firmware publishes opening record [1,1,1]. */
            hw->power_end_doorbells++;
            uint8_t *priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
            size_t base = s->layout->priv_grid[role] + s->layout->grid_control;
            st32_le(priv, base + 0x00u, 1u);
            st32_le(priv, base + 0x10u, 1u);
            st32_le(priv, base + 0x20u, 1u);
            if (role == 0u)
                hw->devctl_last_cons = 1u;
            sim_emit_report(hw, role, 0u, 1u, 0u, 0u, 0u, 0u);
        } else if (hi16 == 0x0084u && role == 0u && s != NULL) {
            /* DevCtl wake (IdlePowerOff / TVB grow reply). */
            uint8_t *sh = (uint8_t *)s->objects[AGXW_G18_OBJ_SHARED].cpu;
            uint8_t *priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
            size_t base = s->layout->priv_grid[0] + s->layout->grid_control;
            uint32_t prod = ld32_le(priv, base + 0x20u);
            while (hw->devctl_last_cons != prod) {
                size_t rec = s->layout->shared_control[0] +
                             (size_t)(hw->devctl_last_cons & 0xffu) * 0x40u;
                uint32_t op = ld32_le(sh, rec);
                if (op == 0x0au)
                    hw->idle_power_off_seen++;
                if (op == 0x08u)
                    hw->tvb_grow_replies++;
                hw->devctl_last_cons = (hw->devctl_last_cons + 1u) & 0xffu;
            }
            st32_le(priv, base + 0x00u, prod);
            st32_le(priv, base + 0x10u, prod);
        } else if (hi16 == 0x0083u && role == 0u) {
            hw->cl2_doorbells++;
            sim_process_cl2_ring(hw);
            if (hw->inject_tvb_grow_once) {
                hw->inject_tvb_grow_once = 0u;
                /* Event 6: w1=vm_slot(0), w2=buffer_slot(0), w3=counter(1), w4=subpipe(0) */
                sim_emit_report(hw, 0u, 0u, 6u, 0u, 0u, 1u, 0u);
            }
        } else if (hi16 == 0x0086u && role == 0u && s != NULL) {
            hw->recovery_doorbells++;
            uint8_t *priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
            size_t sb = s->layout->priv_status_b;
            uint64_t ep_val = ld64_le(priv, sb + 0x4ad0u);
            st64_le(priv, sb + 0x4ad0u, ep_val + 1u);
            st32_le(priv, sb + 0x4ae0u, 1u); /* halted */
        }
    }
}

static void sim_sleep_us(void *ctx, uint32_t us)
{
    struct sim_hw *hw = (struct sim_hw *)ctx;
    hw->ticks += (uint64_t)us * 24u;
    if (hw->in_recovery_sim && hw->boot != NULL) {
        struct agxw_g18_boot_state *s = agxw_g18_state(hw->boot);
        if (s != NULL) {
            uint8_t *priv = (uint8_t *)s->objects[AGXW_G18_OBJ_PRIVATE].cpu;
            size_t sb = s->layout->priv_status_b;
            uint32_t state = ld32_le(priv, sb + 0x4ae0u);
            if (state == 2u) {
                /* Firmware finishes reset and moves state 2 -> 3. */
                st32_le(priv, sb + 0x4ae0u, 3u);
            }
        }
    }
}

static void sim_stall_us(void *ctx, uint32_t us) { sim_sleep_us(ctx, us); }
static uint64_t sim_counter(void *ctx) { return ((struct sim_hw *)ctx)->ticks++; }
static void sim_barrier(void *ctx) { (void)ctx; }
static void sim_tlbi_all(void *ctx) { (void)ctx; }
static void sim_tlbi_asid(void *ctx, uint32_t asid) { (void)ctx; (void)asid; }
static void sim_clean_poc(void *ctx, const void *p, size_t len) { (void)ctx; (void)p; (void)len; }

static int sim_alloc_dma(void *ctx, uint32_t role, uint8_t ep, uint64_t bytes, uint64_t *physical)
{
    struct sim_hw *hw = (struct sim_hw *)ctx;
    (void)role;
    (void)ep;
    (void)sim_alloc_pages(hw, (size_t)bytes, physical);
    return 0;
}

static int32_t sim_uat_alloc(void *ctx, uint32_t level, struct agxw_kernel_uat_page *out)
{
    struct sim_hw *hw = (struct sim_hw *)ctx;
    uint64_t pa = 0;
    (void)level;
    uint8_t *mem = sim_alloc_pages(hw, SIM_PAGE, &pa);
    out->physical_address = pa;
    out->cpu_cookie = (uint64_t)(uintptr_t)mem;
    out->platform_cookie = pa;
    return 0;
}

static void sim_uat_free(void *ctx, const struct agxw_kernel_uat_page *p) { (void)ctx; (void)p; }

static int32_t sim_uat_read(void *ctx, const struct agxw_kernel_uat_page *p, uint32_t off,
                            uint64_t *val)
{
    (void)ctx;
    *val = ld64_le((const uint8_t *)(uintptr_t)p->cpu_cookie, off);
    return 0;
}

static int32_t sim_uat_write(void *ctx, const struct agxw_kernel_uat_page *p, uint32_t off,
                             uint64_t val)
{
    (void)ctx;
    st64_le((uint8_t *)(uintptr_t)p->cpu_cookie, off, val);
    return 0;
}

static int32_t sim_uat_resolve(void *ctx, uint64_t pa, struct agxw_kernel_uat_page *out)
{
    struct sim_hw *hw = (struct sim_hw *)ctx;
    uint8_t *cpu = sim_find_pa(hw, pa);
    if (!cpu)
        return -1;
    out->physical_address = pa;
    out->cpu_cookie = (uint64_t)(uintptr_t)cpu;
    out->platform_cookie = pa;
    return 0;
}

static int sim_graph_alloc(void *ctx, uint32_t object, uint32_t pages,
                           struct agxw_g17_buffer *out)
{
    struct sim_hw *hw = (struct sim_hw *)ctx;
    uint64_t pa = 0;
    (void)object;
    uint8_t *mem = sim_alloc_pages(hw, (size_t)pages * SIM_PAGE, &pa);
    CHECK(hw->page_array_count < 64u, "page_arrays full");
    uint64_t *pa_arr = (uint64_t *)calloc(pages, sizeof(uint64_t));
    CHECK(pa_arr != NULL, "calloc pa_arr");
    hw->page_arrays[hw->page_array_count++] = pa_arr;
    for (uint32_t i = 0; i < pages; i++)
        pa_arr[i] = pa + (uint64_t)i * SIM_PAGE;
    out->cpu = mem;
    out->pages = pa_arr;
    out->page_count = pages;
    out->cookie = pa;
    return 0;
}

static int sim_graph_release(void *ctx, struct agxw_g17_buffer *buf)
{
    (void)ctx;
    (void)buf;
    return 0;
}

static int sim_graph_sync(void *ctx, const struct agxw_g17_buffer *buf)
{
    (void)ctx;
    (void)buf;
    return 0;
}

static int sim_job_alloc(void *ctx, uint32_t purpose, uint64_t bytes,
                         struct agxw_g17_job_memory *out)
{
    struct sim_hw *hw = (struct sim_hw *)ctx;
    uint64_t pa = 0;
    (void)purpose;
    uint8_t *mem = sim_alloc_pages(hw, (size_t)bytes, &pa);
    out->cpu = mem;
    out->physical = pa;
    out->bytes = bytes;
    return 0;
}

static int sim_job_read_phys(void *ctx, uint64_t physical, void *out, uint32_t bytes)
{
    struct sim_hw *hw = (struct sim_hw *)ctx;
    uint8_t *src = sim_find_pa(hw, physical);
    if (!src)
        return -1;
    memcpy(out, src, bytes);
    return 0;
}

/* Simulate firmware retiring an in-flight render or compute generation. */
static void sim_retire_inflight(struct sim_hw *hw, uint32_t generation, int is_compute)
{
    uint32_t expected = generation << 8;
    sim_process_cl2_ring(hw);
    if (is_compute) {
        uint8_t *cs = sim_resolve_fw_va(hw, SIM_VA_CMP_SUPPORT);
        CHECK(cs != NULL, "compute support VA must be mapped in kernel UAT");
        st32_le(cs, 0x00u, expected);
        st64_le(cs, 0x80u, 1000ULL + generation);
        st64_le(cs, 0xc0u, 2000ULL + generation);
    } else {
        uint8_t *gs = sim_resolve_fw_va(hw, SIM_VA_GFX_SIGNALS);
        CHECK(gs != NULL, "graphics signals VA must be mapped in kernel UAT");
        /* G18_QID_TA = 9, G18_QID_3D = 10 */
        st32_le(gs, 0x4000u + 9u * 4u, expected);
        st32_le(gs, 0x4000u + 10u * 4u, expected);
        st64_le(gs, 0xc000u, 1000ULL + generation);
        st64_le(gs, 0xc008u, 1500ULL + generation);
        st64_le(gs, 0xc010u, 1600ULL + generation);
        st64_le(gs, 0xc018u, 2200ULL + generation);
    }
    sim_emit_report(hw, 0u, 0u, 1u, 0u, 0u, 0u, 0u);
}

/* ============================================================================
 * Test 1: G18G Encoders (InitData, UMA, Compute, Render) + Mesa D3DKMT Bridge
 * ============================================================================ */
static void test_encoders_and_mesa_bridge(void)
{
    printf("[1/4] Verifying G18G InitData/UMA/Compute/Render encoders & Mesa D3DKMT bridge...\n");

    /* 1a. InitData generated layout invariants (both 26A428 & 26B123). */
    CHECK(g18_layout_26a428.version_word == UINT64_C(0xc8b433983a004c0), "26A428 version word");
    CHECK(g18_layout_26b123.version_word == UINT64_C(0xc8b633983a004c0), "26B123 version word");
    CHECK(sizeof(g18_objects) / sizeof(g18_objects[0]) == AGXW_G18_OBJECT_COUNT, "15 objects");
    CHECK(sizeof(g18_mappings) / sizeof(g18_mappings[0]) == 42u,
          "15 objects + 6 low aliases + 21 MMIO windows == 42 mappings");

    /* 1b. UMA pool state, SMA masks, descriptor packing, and render scratch planner. */
    struct agxw_g18_uma_pool_state pool;
    memset(&pool, 0, sizeof(pool));
    pool.directory_gpu = UINT64_C(0x7002000000);
    pool.directory_stride = AGXW_G18_DIRECTORY_STRIDE;
    pool.block_list_gpu = UINT64_C(0x7004000000);
    pool.populated_blocks = 24u;
    pool.block_units_64k = 16u;
    pool.preempt_counter_gpu = AGXW_G18_KERNEL_BASE + UINT64_C(0xc303c000);
    pool.policy_value = AGXW_G18_TGMEM_POLICY;
    uint8_t pool_words[AGXW_G18_POOL_STATE_BYTES];
    CHECK(agxw_g18_encode_pool_state(&pool, pool_words) == 0, "agxw_g18_encode_pool_state");
    CHECK(ld64_le(pool_words, 0x14u) == UINT64_C(0x7002000000), "UMA directory VA encoded");
    CHECK(ld64_le(pool_words, 0x4cu) == UINT64_C(0x7004000000), "UMA block list VA encoded");
    CHECK(ld64_le(pool_words, 0x88u) == AGXW_G18_KERNEL_BASE + UINT64_C(0xc303c000),
          "UMA preempt counter VA encoded");

    /* Reject null preempt_counter_gpu (F7 guard)! */
    pool.preempt_counter_gpu = 0u;
    CHECK(agxw_g18_encode_pool_state(&pool, pool_words) != 0,
          "F7 guard: null preempt_counter_gpu must be rejected");

    uint64_t primary_mask[2] = {0x3ffu, 0u};
    uint64_t fallback_mask[2] = {0x3ffu, 0u};
    uint64_t sma[4] = {0};
    CHECK(agxw_g18_pack_sma_masks(primary_mask, fallback_mask, 6u, sma) == 0,
          "agxw_g18_pack_sma_masks");
    CHECK((sma[0] | sma[1] | sma[2] | sma[3]) != 0u, "SMA enable masks nonzero");

    uint32_t rwords[AGXW_G18_RENDER_RESOURCE_WORDS];
    memset(rwords, 0, sizeof(rwords));
    rwords[0] = AGXW_G18_RENDER_RESOURCES_VERSION;
    rwords[1] = 3u;   /* vertex + fragment */
    rwords[2] = 64u;  /* vertex regs */
    rwords[3] = 256u; /* vertex scratch bytes */
    rwords[5] = 64u;  /* fragment regs */
    rwords[6] = 512u; /* fragment scratch bytes */
    struct agxw_g18_render_scratch_plan rplan;
    CHECK(agxw_g18_render_scratch_plan_from_uapi(rwords, 4096u,
                                                 AGXW_G18_RENDER_BLOCK_BYTES, &rplan) == 0,
          "agxw_g18_render_scratch_plan_from_uapi");

    /* 1c. Compute 0x1020-byte command encoder + topology operand sizing (2x6 -> 0x18400). */
    CHECK(agxw_g18_compute_operand_bytes(2u, 6u) == UINT64_C(0x18400),
          "compute operand bytes 2x6 == 0x18400");
    struct agxw_g18_compute_command_inputs ccmd_in;
    struct agxw_g18_compute_register_inputs creg_in;
    struct agxw_g18_compute_register_summary csum;
    memset(&ccmd_in, 0, sizeof(ccmd_in));
    memset(&creg_in, 0, sizeof(creg_in));
    memset(&csum, 0, sizeof(csum));
    ccmd_in.sequence = 1u;
    ccmd_in.completion.stamp = 0x100u;
    ccmd_in.completion.index = 0u;
    ccmd_in.completion.entries = 64u;
    ccmd_in.completion.generation = 1u;
    ccmd_in.completion.base = 0x100000000ULL;
    ccmd_in.d7b8 = AGXW_G18_KERNEL_BASE + UINT64_C(0x02138000);
    creg_in.command_gpu = UINT64_C(0x7008000000);
    creg_in.program[0] = 0x120000000ULL;
    creg_in.context_id = 5u;
    creg_in.pool_slot = 1u;
    creg_in.clusters = 1u;
    creg_in.cluster_width = 10u;
    creg_in.operands[0] = UINT64_C(0x7008020000);
    creg_in.operands[1] = UINT64_C(0x7008040000);
    creg_in.support_control = UINT64_C(0x7008060000);
    uint8_t ccmd[AGXW_G18_COMPUTE_COMMAND_BYTES];
    CHECK(agxw_g18_encode_compute_command(ccmd, &ccmd_in, &creg_in, &csum) == 0,
          "agxw_g18_encode_compute_command");
    CHECK(sizeof(ccmd) == 0x1020u && csum.main_count > 0u, "G18 compute cmd 0x1020 + main_count>0");

    /* 1d. G18G GET_PARAMS + Mesa D3DKMT agx_d3dkmt_core.h decode & feature gate! */
    const struct agxw_hardware_profile *prof = agxw_profile_lookup(AGXW_PROFILE_J804);
    CHECK(prof != NULL && prof->id == AGXW_PROFILE_J804, "J804 profile lookup");
    CHECK(agxw_profile_is_unified(prof), "J804 is unified");

    struct agxw_g17_params_identity mid;
    memset(&mid, 0, sizeof(mid));
    mid.id_version = 0x0c020000u;  /* G18 (0x0c), 'G' (0x02), A0 (0x00) */
    mid.id_counts_1 = 0x00010206u; /* 1 die, 2 clusters, 6 cores/cluster */
    mid.core_masks[0] = 0x0fffu;   /* 12 active cores (6+6) */

    struct agxw_g17_params_global parsed;
    CHECK(agxw_g17_params_build(&mid, prof, &parsed) == AGXW_G17_PARAMS_OK,
          "agxw_g17_params_build G18G");
    CHECK(parsed.chip_id == 0x8152u, "G18G chip_id == 0x8152");
    CHECK(parsed.gpu_generation == 18u, "G18G gpu_generation == 18");
    CHECK(parsed.gpu_variant == 'G', "G18G gpu_variant == 'G'");
    CHECK(parsed.gpu_hal_generation == 300u, "G18G gpu_hal_generation == 300");
    CHECK(parsed.num_clusters_total == 2u && parsed.num_cores_per_cluster == 6u,
          "G18G 2x6 topology decoded");
    CHECK(parsed.core_masks[0] == 0x3fu && parsed.core_masks[1] == 0x3fu,
          "G18G split core_masks == [0x3f, 0x3f]");
    CHECK((parsed.features & AGXW_G17_FEATURE_EXACT_PRIOR_BARRIERS) == 0u,
          "G18G must NOT advertise EXACT_PRIOR_BARRIERS");
    CHECK((parsed.features & AGXW_G17_FEATURE_G18_GRAPHICS_SCRATCH) != 0u,
          "G18_GRAPHICS_SCRATCH set");
    CHECK((parsed.features & AGXW_G17_FEATURE_G18_NATIVE_TILE_SAMPLES) != 0u,
          "G18_NATIVE_TILE_SAMPLES set");
    CHECK((parsed.features & AGXW_G17_FEATURE_G18_COMPUTE_RESOURCES) != 0u,
          "G18_COMPUTE_RESOURCES set");
    CHECK((parsed.features & AGXW_G17_FEATURE_RETIRED_RENDER_STAMPS) != 0u,
          "RETIRED_RENDER_STAMPS set");

    /* Verify Mesa's agx_d3dkmt_published_features preserves EVERY G18G feature bit! */
    uint64_t mesa_pub = agx_d3dkmt_published_features(parsed.features, true);
    CHECK(mesa_pub == parsed.features,
          "Mesa agx_d3dkmt_published_features preserves all G18G feature bits");

    struct agxw_adapter_identity aid;
    memset(&aid, 0, sizeof(aid));
    agxw_g17_params_identity_fill(&parsed, &aid);
    CHECK(aid.chip_id == 0x8152u && aid.gpu_generation == 18u && aid.gpu_variant == 'G' &&
              aid.params_blob_size == AGX_D3DKMT_PARAMS_GLOBAL_SIZE,
          "agxw_g17_params_identity_fill matches G18G + Mesa 616-byte params size");
    printf("  PASS: G18G encoders + GET_PARAMS (HAL300) + Mesa D3DKMT feature gate\n");
}

/* ============================================================================
 * Test 2: Full Simulated G18G Boot -> Job Open -> Compute -> Render ->
 *         Live TVB Grow -> Fault/Recovery -> Post-Recovery Frame -> Perf -> Off
 * ============================================================================ */
static void test_g18_full_lifecycle(void)
{
    printf("[2/4] Running full G18G lifecycle (boot->compute->render->TVB-grow->fault/recover->perf->off)...\n");
    struct sim_hw *hw = (struct sim_hw *)calloc(1, sizeof(*hw));
    CHECK(hw != NULL, "alloc sim_hw");
    hw->next_pa = 0x10100000000ULL;
    hw->psd_state[0] = 6u;
    hw->psd_state[1] = 6u;
    hw->psd_state[2] = 6u;
    hw->boot_control_reg = 0x30000u;
    hw->ticks = 24000000ULL;

    hw->handoff = sim_alloc_pages(hw, 0x4000u, &hw->handoff_pa);
    hw->ttbs = sim_alloc_pages(hw, 0x4000u, &hw->ttbs_pa);
    hw->pagetables = sim_alloc_pages(hw, 0x80000u, &hw->pagetables_pa);
    hw->shared_l2 = sim_alloc_pages(hw, 0x4000u, &hw->shared_l2_pa);
    hw->gfx_data = sim_alloc_pages(hw, 0xbc000u, &hw->gfx_data_pa);
    hw->gfx1_data = sim_alloc_pages(hw, 0xbc000u, &hw->gfx1_data_pa);

    struct agxw_g17_boot *boot = (struct agxw_g17_boot *)calloc(1, sizeof(*boot));
    CHECK(boot != NULL, "alloc boot");
    hw->boot = boot;

    struct agxw_g17_boot_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.context = hw;
    ops.read32 = sim_read32;
    ops.write32 = sim_write32;
    ops.read64 = sim_read64;
    ops.write64 = sim_write64;
    ops.read128 = sim_read128;
    ops.write128 = sim_write128;
    ops.sleep_us = sim_sleep_us;
    ops.stall_us = sim_stall_us;
    ops.counter = sim_counter;
    ops.barrier = sim_barrier;
    ops.tlbi_all = sim_tlbi_all;
    ops.tlbi_asid = sim_tlbi_asid;
    ops.alloc_dma = sim_alloc_dma;
    ops.clean_poc = sim_clean_poc;

    struct agxw_g17_boot_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.is_g18g = 1u;
    cfg.counter_hz = 24000000ULL;
    cfg.trace_flags = AGXW_G17_TRACE_RECOVERY;
    cfg.perf_policy = AGXW_G17_PERF_NATIVE;
    cfg.regions[AGXW_G17_REGION_HANDOFF].physical = hw->handoff_pa;
    cfg.regions[AGXW_G17_REGION_HANDOFF].size = 0x4000u;
    cfg.regions[AGXW_G17_REGION_HANDOFF].cpu = hw->handoff;
    cfg.regions[AGXW_G17_REGION_TTBS].physical = hw->ttbs_pa;
    cfg.regions[AGXW_G17_REGION_TTBS].size = 0x4000u;
    cfg.regions[AGXW_G17_REGION_TTBS].cpu = hw->ttbs;
    cfg.regions[AGXW_G17_REGION_PAGETABLES].physical = hw->pagetables_pa;
    cfg.regions[AGXW_G17_REGION_PAGETABLES].size = 0x80000u;
    cfg.regions[AGXW_G17_REGION_PAGETABLES].cpu = hw->pagetables;
    cfg.regions[AGXW_G17_REGION_SHARED_L2].physical = hw->shared_l2_pa;
    cfg.regions[AGXW_G17_REGION_SHARED_L2].size = 0x4000u;
    cfg.regions[AGXW_G17_REGION_SHARED_L2].cpu = hw->shared_l2;
    cfg.regions[AGXW_G17_REGION_DATA_GFX].physical = hw->gfx_data_pa;
    cfg.regions[AGXW_G17_REGION_DATA_GFX].size = 0xbc000u;
    cfg.regions[AGXW_G17_REGION_DATA_GFX1].physical = hw->gfx1_data_pa;
    cfg.regions[AGXW_G17_REGION_DATA_GFX1].size = 0xbc000u;

    uint64_t lower_pa = 0;
    uint8_t *lower_cpu = sim_alloc_pages(hw, SIM_PAGE, &lower_pa);
    cfg.lower_root.physical_address = lower_pa;
    cfg.lower_root.cpu_cookie = (uint64_t)(uintptr_t)lower_cpu;
    cfg.lower_root.platform_cookie = lower_pa;
    cfg.uat_ops.context = hw;
    cfg.uat_ops.allocate_page = sim_uat_alloc;
    cfg.uat_ops.free_page = sim_uat_free;
    cfg.uat_ops.read64 = sim_uat_read;
    cfg.uat_ops.write64 = sim_uat_write;
    cfg.uat_ops.sync_tlbi = sim_tlbi_all;
    cfg.uat_ops.resolve_page = sim_uat_resolve;
    cfg.graph_ops.context = hw;
    cfg.graph_ops.allocate = sim_graph_alloc;
    cfg.graph_ops.release = sim_graph_release;
    cfg.graph_ops.sync = sim_graph_sync;

    /* 2a. Boot via generic agxw_g17_boot_run (must dispatch to agxw_g18_boot_run!). */
    int rc = agxw_g17_boot_run(boot, &ops, &cfg);
    CHECK(rc == AGXW_G17_BOOT_OK, "agxw_g18_boot_run failed");
    CHECK(boot->running != 0 && boot->faulted == 0, "G18G boot running cleanly");
    CHECK(hw->psd_f1_violation == 0u, "F1 VIOLATION: PSD_STATE read before PSD_ACK!");
    CHECK(hw->sgx_mmio_after_root == 0u, "F2 VIOLATION: SGX MMIO touched after root publish!");
    CHECK(hw->role_start_count == 2u && hw->role_start_order[0] == 1u &&
              hw->role_start_order[1] == 0u,
          "GFX1 must boot BEFORE GFX");
    CHECK(hw->power_end_doorbells >= 2u, "0x89 power-transition-end sent to both GFX and GFX1");
    CHECK(hw->idle_power_off_seen >= 1u, "F3: IdlePowerOff(0) sent during boot");
    CHECK(boot->trace.id_version == 0x0c020000u && boot->trace.total_cores == 12u,
          "G18G identity measured cleanly");
    printf("  PASS: G18G boot (F1 PSD ACK-before-STATE, F2 zero post-root SGX MMIO, GFX1->GFX, 0x89, IdlePowerOff(0))\n");

    /* 2b. Perf telemetry read from GFX1 stats ring. */
    sim_emit_stats_sample(hw, 7u, 4200u, 3850u);
    CHECK(agxw_g17_boot_poll(boot) == AGXW_G17_BOOT_OK, "boot poll for stats");
    struct agxw_g17_perf_snapshot perf;
    memset(&perf, 0, sizeof(perf));
    CHECK(agxw_g17_boot_read_perf(boot, &perf) == AGXW_G17_BOOT_OK, "agxw_g18_boot_read_perf");
    CHECK(perf.actual_pstate == 7u && perf.gpu_power_mw == 4200u && perf.temp_c_raw == 3850u,
          "G18G stats ring telemetry matches injected sample");
    printf("  PASS: G18G telemetry (pstate=%u, power=%umW, temp_raw=%u)\n",
           perf.actual_pstate, perf.gpu_power_mw, perf.temp_c_raw);

    /* 2c. Open G18G job on user VM (staged tag-15 QID 9/10). */
    struct agxw_g17_job *job = (struct agxw_g17_job *)calloc(1, sizeof(*job));
    CHECK(job != NULL, "alloc job");
    hw->job = job;

    struct agxw_g17_job_ops jops;
    memset(&jops, 0, sizeof(jops));
    jops.context = hw;
    jops.allocate = sim_job_alloc;
    jops.read_physical = sim_job_read_phys;
    jops.flags = AGXW_G17_JOB_ZEROED | AGXW_G17_JOB_NO_LIVE_SGX_READ;
    jops.max_inflight = 4u;

    uint64_t uroot_pa = 0, uupper_pa = 0;
    uint8_t *uroot_cpu = sim_alloc_pages(hw, SIM_PAGE, &uroot_pa);
    uint8_t *uupper_cpu = sim_alloc_pages(hw, SIM_PAGE, &uupper_pa);
    struct agxw_kernel_uat_mapper user_mapper;
    struct agxw_kernel_uat_page ul = {uroot_pa, (uint64_t)(uintptr_t)uroot_cpu, uroot_pa};
    struct agxw_kernel_uat_page uu = {uupper_pa, (uint64_t)(uintptr_t)uupper_cpu, uupper_pa};
    struct ntasi_agx_uat_params ugeom = {42u, 42u};
    agxw_kernel_uat_init(&user_mapper, &cfg.uat_ops);
    CHECK(agxw_kernel_uat_configure_geometry(&user_mapper, &ul, &uu, 0,
                                             UINT64_MAX - (SIM_PAGE - 1u), &ugeom) == 0,
          "configure user UAT mapper");

    /* Map client command & shader buffers in valid 42-bit user VA space:
     *   0x11_0000_0000: VDM / scissor / dbias (above DRIVER_BASE=0x10_0000_0000)
     *   0x12_0000_0000: CDM compute stream
     *   0x100_0000_0000: USC shader executable window (AGXW_J813_USC_EXEC_BASE) */
    uint64_t cli_r_pa = 0, cli_c_pa = 0, cli_usc_pa = 0;
    (void)sim_alloc_pages(hw, SIM_PAGE, &cli_r_pa);
    uint8_t *cli_c_cpu = sim_alloc_pages(hw, SIM_PAGE, &cli_c_pa);
    (void)sim_alloc_pages(hw, SIM_PAGE, &cli_usc_pa);
    st32_le(cli_c_cpu, 0u, 0x12345678u);
    struct ntasi_agx_uat_prot uprot = {1, 2, 1, 0, 2, 0, 1};
    struct ntasi_agx_uat_path_snapshot uj[4];
    CHECK(agxw_kernel_uat_map_pages(&user_mapper, 0x1100000000ULL, &cli_r_pa, 1u, &uprot, uj, 4u) ==
              0,
          "map client render VA");
    CHECK(agxw_kernel_uat_map_pages(&user_mapper, 0x1200000000ULL, &cli_c_pa, 1u, &uprot, uj, 4u) ==
              0,
          "map client compute VA");
    CHECK(agxw_kernel_uat_map_pages(&user_mapper, 0x10000000000ULL, &cli_usc_pa, 1u, &uprot, uj,
                                    4u) == 0,
          "map client USC VA");

    struct agxw_g17_job_vm vm;
    memset(&vm, 0, sizeof(vm));
    vm.mapper = &user_mapper;
    vm.context = 5u;
    vm.ttb0 = (UINT64_C(5) << 48) | uroot_pa | 1u;
    vm.ttb1 = (UINT64_C(5) << 48) | uupper_pa | 1u;

    /* Valid 528-byte G18 render payload (with G18 suffix at +448). */
    uint8_t rcmd[528];
    memset(rcmd, 0, sizeof(rcmd));
    struct ntasi_kmd_uapi_cmd_render rc_hdr;
    memset(&rc_hdr, 0, sizeof(rc_hdr));
    rc_hdr.vdm_ctrl_stream_base = 0x1100000000ULL;
    rc_hdr.isp_scissor_base = 0x1100000100ULL;
    rc_hdr.isp_dbias_base = 0x1100000200ULL;
    rc_hdr.width_px = 1920u;
    rc_hdr.height_px = 1080u;
    rc_hdr.layers = 1u;
    rc_hdr.sample_size_B = 16u;
    rc_hdr.samples = 1u;
    rc_hdr.utile_width_px = 32u;
    rc_hdr.utile_height_px = 32u;
    rc_hdr.bg.usc = 0x40u;
    rc_hdr.bg.rsrc_spec = 0x100u;
    rc_hdr.eot.usc = 0x80u;
    rc_hdr.eot.rsrc_spec = 0x100u;
    rc_hdr.partial_bg.usc = 0xc0u;
    rc_hdr.partial_bg.rsrc_spec = 0x100u;
    rc_hdr.partial_eot.usc = 0x100u;
    rc_hdr.partial_eot.rsrc_spec = 0x100u;
    rc_hdr.isp_bgobjdepth = 0x3f800000u;
    memcpy(rcmd, &rc_hdr, sizeof(rc_hdr));

    rc = agxw_g17_job_open(job, boot, &jops, hw->gfx_data, &vm, rcmd, sizeof(rcmd));
    CHECK(rc == AGXW_G17_JOB_OK, "agxw_g18_job_open failed");
    CHECK(hw->sgx_mmio_after_root == 0u, "F2 held across job_open");

    /* 2d. Compute submit (lazy QID 11 + UMA slot 1) & retirement. */
    struct ntasi_kmd_uapi_cmd_compute cc_hdr;
    memset(&cc_hdr, 0, sizeof(cc_hdr));
    cc_hdr.cdm_ctrl_stream_base = 0x1200000000ULL;
    cc_hdr.cdm_ctrl_stream_end = 0x1200000100ULL;

    uint32_t db_before = hw->cl2_doorbells;
    rc = agxw_g17_job_submit_compute(job, &cc_hdr, sizeof(cc_hdr), 101ULL);
    if (rc != AGXW_G17_JOB_OK)
        fprintf(stderr, "submit_compute rc=%d, boot_status=%d, boot_stage=%u\n", rc,
                boot->trace.status, boot->trace.stage);
    CHECK(rc == AGXW_G17_JOB_OK, "agxw_g18_job_submit_compute failed");
    CHECK(hw->cl2_doorbells > db_before, "compute submit rang CL2 doorbell");
    sim_retire_inflight(hw, 1u, 1);
    uint64_t tag = 0u;
    rc = agxw_g18_job_service(job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 101ULL, "compute service retired tag 101");
    printf("  PASS: G18G compute submit (lazy QID 11 + UMA slot 1 + CL2 doorbell + retired)\n");

    /* 2e. Render submit + live Event 6 TVB Grow + Reply 0x08! */
    hw->inject_tvb_grow_once = 1u;
    uint32_t tvb_before = hw->tvb_grow_replies;
    rc = agxw_g17_job_submit(job, rcmd, sizeof(rcmd), 202ULL, NULL);
    if (rc != AGXW_G17_JOB_OK)
        fprintf(stderr, "submit_render rc=%d, boot_status=%d\n", rc, boot->trace.status);
    CHECK(rc == AGXW_G17_JOB_OK, "agxw_g18_job_submit render failed");
    rc = agxw_g18_job_service(job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_PENDING, "render service pending during TVB grow");
    CHECK(hw->tvb_grow_replies > tvb_before, "Event 6 TVB grow produced DevCtl Reply 0x08!");
    sim_retire_inflight(hw, 1u, 0);
    rc = agxw_g18_job_service(job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 202ULL, "render retired tag 202");
    printf("  PASS: G18G render submit + live Event 6 TVB grow + DevCtl Reply 0x08\n");

    /* 2f. Simulated fault -> same-boot recovery (status_b 0->1->2->3->0 + block_800) -> next frame! */
    hw->in_recovery_sim = 1u;
    rc = agxw_g18_job_recover(job);
    CHECK(rc == AGXW_G17_JOB_OK, "agxw_g18_job_recover failed");
    CHECK(hw->recovery_doorbells >= 1u, "recovery doorbell 0x86 sent");
    hw->in_recovery_sim = 0u;

    /* Submit post-recovery render frame on the same boot! */
    rc = agxw_g17_job_submit(job, rcmd, sizeof(rcmd), 303ULL, NULL);
    CHECK(rc == AGXW_G17_JOB_OK, "post-recovery G18G render submit failed");
    sim_retire_inflight(hw, 2u, 0);
    rc = agxw_g18_job_service(job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 303ULL, "post-recovery render retired tag 303");
    CHECK(hw->sgx_mmio_after_root == 0u, "F2 held across entire render + recovery lifecycle!");
    printf("  PASS: G18G fault->same-boot recovery->post-recovery frame\n");

    /* 2g. Clean GPU power-off. */
    struct agxw_g17_gpu_off_result off_res;
    memset(&off_res, 0, sizeof(off_res));
    rc = agxw_g17_boot_gpu_off(boot, &off_res);
    CHECK(rc == AGXW_G17_BOOT_OK, "agxw_g18_boot_gpu_off failed");
    CHECK(hw->psd_f1_violation == 0u, "F1 held through gpu_off!");
    printf("  PASS: G18G clean gpu_off\n");

    for (uint32_t i = 0; i < hw->page_array_count; i++)
        free(hw->page_arrays[i]);
    for (uint32_t i = 0; i < hw->alloc_count; i++)
        free(hw->allocs[i].cpu);
    free(job);
    free(boot);
    free(hw);
}

/* ============================================================================
 * Test 3: J804 Unified _CRS Walk & Validation (22 Memory + 3 IRQs)
 * ============================================================================ */
static int ram_overlap_mock(void *ctx, uint64_t base, uint64_t len)
{
    uint64_t os_ram_end = *(const uint64_t *)ctx;
    (void)len;
    return (base < os_ram_end) ? 1 : 0;
}

static void test_j804_unified_resources(void)
{
    printf("[3/4] Verifying J804 unified 22-entry + 3-IRQ _CRS walk and validator...\n");
    struct agxw_unified_resource mem[AGXW_J804_UNIFIED_RESOURCES];
    memset(mem, 0, sizeof(mem));
    mem[0] = (struct agxw_unified_resource){AGXW_G18_SGX_BASE, AGXW_G18_SGX_SIZE, 0u};
    mem[1] = (struct agxw_unified_resource){AGXW_G18_GFX_WRAPPER_BASE, AGXW_G18_WRAPPER_SIZE, 0u};
    mem[2] = (struct agxw_unified_resource){AGXW_G18_GFX1_WRAPPER_BASE, AGXW_G18_WRAPPER_SIZE, 0u};
    mem[3] = (struct agxw_unified_resource){0x10400000000ULL, 0x4000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    mem[4] = (struct agxw_unified_resource){0x10400010000ULL, 0x4000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    mem[5] = (struct agxw_unified_resource){0x10400100000ULL, 0x80000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    mem[6] = (struct agxw_unified_resource){0x10400200000ULL, 0x4000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    mem[7] = (struct agxw_unified_resource){0x10400300000ULL, 0xbc000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    mem[8] = (struct agxw_unified_resource){0x10400400000ULL, 0xb4000u, AGXW_UNIFIED_MEMORY_CACHEABLE};
    for (size_t i = 0; i < ASI_DIRECT_RESOURCE_COUNT; i++) {
        mem[9 + i].start = asi_dcp_board_j804.windows[i].start;
        mem[9 + i].length = asi_dcp_board_j804.windows[i].length;
        mem[9 + i].flags = 0u;
    }
    mem[16] = (struct agxw_unified_resource){AGXW_G18_MBOX_GFX_BASE, AGXW_G18_MBOX_SIZE, 0u};
    mem[17] = (struct agxw_unified_resource){AGXW_G18_MBOX_GFX1_BASE, AGXW_G18_MBOX_SIZE, 0u};
    mem[18] = (struct agxw_unified_resource){AGXW_G18_PSD_SGX_BASE, AGXW_G18_PSD_SIZE, 0u};
    mem[19] = (struct agxw_unified_resource){AGXW_G18_PSD_GFX_BASE, AGXW_G18_PSD_SIZE, 0u};
    mem[20] = (struct agxw_unified_resource){AGXW_G18_PSD_GFX1_BASE, AGXW_G18_PSD_SIZE, 0u};
    mem[21] = (struct agxw_unified_resource){ASI_J804_POSTOFFICE_MBOX_BASE,
                                             ASI_J804_POSTOFFICE_MBOX_LENGTH, 0u};

    uint8_t cm[AGXW_UNIFIED_CM_LIST_HEADER_BYTES + 47u * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES];
    memset(cm, 0, sizeof(cm));
    st32_le(cm, 0u, 1u);
    st32_le(cm, 16u, 47u);
    uint32_t pi = 0u;
    for (size_t i = 0; i < AGXW_J804_UNIFIED_RESOURCES; i++) {
        uint8_t *d = cm + AGXW_UNIFIED_CM_LIST_HEADER_BYTES + pi * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
        d[0] = AGXW_UNIFIED_CM_TYPE_MEMORY;
        d[2] = (uint8_t)(mem[i].flags & 0xffu);
        d[3] = (uint8_t)((mem[i].flags >> 8) & 0xffu);
        st32_le(d, 4u, (uint32_t)mem[i].start);
        st32_le(d, 8u, (uint32_t)(mem[i].start >> 32));
        st32_le(d, 12u, (uint32_t)mem[i].length);
        pi++;
        uint8_t *dp = cm + AGXW_UNIFIED_CM_LIST_HEADER_BYTES + pi * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
        dp[0] = AGXW_UNIFIED_CM_TYPE_DEVICE_PRIVATE;
        pi++;
    }
    for (int k = 0; k < 3; k++) {
        uint8_t *di = cm + AGXW_UNIFIED_CM_LIST_HEADER_BYTES + pi * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
        di[0] = AGXW_UNIFIED_CM_TYPE_INTERRUPT;
        pi++;
    }

    struct agxw_unified_resource walked[AGXW_J804_UNIFIED_RESOURCES];
    size_t wcount = 0, wirqs = 0;
    struct agxw_unified_walk_report rep;
    CHECK(agxw_unified_resource_walk_j804(cm, sizeof(cm), walked, &wcount, &wirqs, &rep) == 0,
          "agxw_unified_resource_walk_j804 failed");
    CHECK(wcount == 22u && wirqs == 3u && rep.private_entries == 22u, "walked counts match");

    uint64_t os_ram_end = 0x10300000000ULL;
    struct agxw_unified_inventory inv;
    struct agxw_j804_extra_resources extra;
    CHECK(agxw_j804_unified_resources(walked, wcount, wirqs, ram_overlap_mock, &os_ram_end, &inv,
                                      &extra) == 0,
          "agxw_j804_unified_resources valid case rejected");
    CHECK(extra.windows[0].start == AGXW_G18_MBOX_GFX_BASE &&
              extra.windows[5].start == ASI_J804_POSTOFFICE_MBOX_BASE,
          "extra windows preserved");

    uint64_t overlap_end = 0x10500000000ULL;
    CHECK(agxw_j804_unified_resources(walked, wcount, wirqs, ram_overlap_mock, &overlap_end, &inv,
                                      &extra) != 0,
          "OS RAM overlap must be rejected");

    walked[16].start += 0x80u;
    CHECK(agxw_j804_unified_resources(walked, wcount, wirqs, ram_overlap_mock, &os_ram_end, &inv,
                                      &extra) != 0,
          "bad mbox_gfx base must be rejected");
    printf("  PASS: J804 unified 22-entry _CRS walk + validation + negative guards\n");
}

/* ============================================================================
 * Test 4: Gen3 DART + AppleDisplay J804 Board Detection & Probe (Zero v4 Mbox)
 * ============================================================================ */
struct sim_disp_probe {
    uint64_t root_table[2048];
    uint64_t leaf_table[2048];
    uint32_t v4_mbox_reads;
};

static int disp_read32(void *ctx, enum asi_direct_role role, uint32_t offset, uint32_t *val)
{
    struct sim_disp_probe *p = (struct sim_disp_probe *)ctx;
    if (role == ASI_DIRECT_DISP_3) {
        if (offset == ASI_J804_ASC_OFFSET + 0x44u) { *val = 0x10u; return 0; }
        if (offset == ASI_J804_ASC_OFFSET + 0x48u) { *val = 0x01u; return 0; }
        p->v4_mbox_reads++;
        return -1;
    }
    if (role == ASI_DIRECT_DISP0_DART || role == ASI_DIRECT_DCP_DART) {
        if (offset == NTASI_DART_T8110_HANDOFF_PARAMS1_OFFSET) { *val = (14u << 24); return 0; }
        if (offset == NTASI_DART_T8110_HANDOFF_PARAMS3_OFFSET) { *val = (42u << 24) | 0x0300u; return 0; }
        if (offset == NTASI_DART_T8110_HANDOFF_PARAMS4_OFFSET) { *val = 64u; return 0; }
        if (offset == NTASI_DART_T8110_HANDOFF_PROTECT_OFFSET) { *val = 1u; return 0; }
        if (offset == NTASI_DART_T8110_HANDOFF_TLB_COMMAND_OFFSET) { *val = 0x80000000u; return 0; }
        if (offset >= NTASI_DART_T8110_HANDOFF_TCR_BASE_OFFSET &&
            offset < NTASI_DART_T8110_HANDOFF_TTBR_BASE_OFFSET) {
            *val = NTASI_DART_T8110_HANDOFF_TCR_TRANSLATE_ENABLE;
            return 0;
        }
        if (offset >= NTASI_DART_T8110_HANDOFF_TTBR_BASE_OFFSET) {
            uint64_t root_pa = 0x10000000000ULL;
            *val = (uint32_t)(((root_pa >> 14) << 2) | 1u);
            return 0;
        }
    }
    return -1;
}

static int disp_map_table(void *ctx, uint64_t pa, const uint64_t **cpu)
{
    struct sim_disp_probe *p = (struct sim_disp_probe *)ctx;
    if (pa == 0x10000000000ULL) { *cpu = p->root_table; return 0; }
    if (pa == 0x10000004000ULL) { *cpu = p->leaf_table; return 0; }
    return -1;
}
static void disp_unmap_table(void *ctx, const uint64_t *cpu, uint64_t pa)
{
    (void)ctx; (void)cpu; (void)pa;
}
static int disp_os_ram_overlaps(void *ctx, uint64_t pa, uint64_t len)
{
    (void)ctx; (void)pa; (void)len;
    return 0;
}

static void test_gen3_dart_and_j804_display(void)
{
    printf("[4/4] Verifying Gen3 DART PTEs & AppleDisplay J804 board probe (post-office v8)...\n");

    const uint64_t test_pas[] = {0x10000000000ULL, 0x103e1e40000ULL, 0x3ffffffc000ULL};
    for (size_t i = 0; i < 3u; i++) {
        uint64_t pte = 0, dec = 0;
        CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_gen3, test_pas[i], 0u, &pte) == NTASI_DART_OK,
              "Gen3 PTE encode");
        CHECK((pte & UINT64_C(0xfff0000000000000)) == 0u &&
                  (pte & UINT64_C(0x000fff0000000000)) == UINT64_C(0x000fff0000000000) &&
                  (pte & 1u) == 1u,
              "Gen3 PTE flags match Aura dart_gen3");
        CHECK(ntasi_dart_pte_decode(&ntasi_dart_params_gen3, pte, &dec) == NTASI_DART_OK &&
                  dec == test_pas[i],
              "Gen3 PTE decode exact match");
    }

    const struct asi_dcp_board_config *det =
        asi_dcp_board_detect_from_windows(asi_dcp_board_j804.windows, ASI_DIRECT_RESOURCE_COUNT);
    CHECK(det == &asi_dcp_board_j804, "asi_dcp_board_detect_from_windows detected J804");

    struct sim_disp_probe sp;
    memset(&sp, 0, sizeof(sp));
    uint64_t leaf_pte = 0;
    CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_gen3, 0x10000004000ULL, 0u, &leaf_pte) == 0,
          "encode leaf table PTE");
    sp.root_table[0] = leaf_pte;
    for (uint32_t i = 0; i < 1536u; i++) {
        uint64_t pte = 0;
        CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_gen3,
                                    0x10200000000ULL + (uint64_t)i * 0x4000ULL, 0u, &pte) == 0,
              "encode fb page");
        sp.leaf_table[i] = pte;
    }

    struct asi_direct_probe_io pio = {&sp, disp_read32, disp_map_table, disp_unmap_table,
                                      disp_os_ram_overlaps};
    struct asi_direct_probe_result pr;
    CHECK(asi_direct_probe_collect_ex(&asi_dcp_board_j804, &pio, &pr) == ASI_DIRECT_OK,
          "asi_direct_probe_collect_ex J804 failed");
    CHECK(sp.v4_mbox_reads == 0u, "J804 probe must NOT touch disp-3 v4 mailbox!");
    CHECK(pr.fb_status == ASI_DIRECT_OK && pr.fb_length == 1536ULL * 0x4000ULL,
          "J804 Gen3 DART walk found inherited framebuffer");

    uint64_t roots[ASI_DIRECT_STREAM_COUNT] = {0};
    CHECK(asi_direct_gate_check_probe_ex(&asi_dcp_board_j804, &pr, roots) == ASI_DIRECT_GATE_OK,
          "asi_direct_gate_check_probe_ex J804 accepted ASCWrap v8 probe");
    CHECK(roots[0] == 0x10000000000ULL && roots[1] == 0x10000000000ULL &&
              roots[2] == 0x10000000000ULL,
          "all 3 Gen3 DART stream roots attached");
    printf("  PASS: Gen3 DART PTEs + J804 AppleDisplay probe (zero v4 mbox, 24 MiB FB walked)\n");
}

int main(void)
{
    test_encoders_and_mesa_bridge();
    test_g18_full_lifecycle();
    test_j804_unified_resources();
    test_gen3_dart_and_j804_display();
    printf("ALL G18G / J804 E2E CHECKS PASSED!\n");
    return 0;
}
