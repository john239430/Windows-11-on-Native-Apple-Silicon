/* SPDX-License-Identifier: MIT */
#include "AppleDpAdmacCore.h"

#include <string.h>

static uint32_t admac_intmask(const struct dp_admac_state *st)
{
    return DP_ADMAC_STATUS_REPORT | DP_ADMAC_STATUS_ERR |
           (st->reported ? DP_ADMAC_STATUS_RUNNING_ERR : 0u);
}

static void admac_clear_status(const struct dp_admac_mmio_ops *ops, void *ctx)
{
    for (uint32_t i = 0u; i < DP_ADMAC_IRQ_OUTPUTS; ++i)
        ops->write32(ctx, DP_ADMAC_REG_CH_INTSTATUS(i), ~UINT32_C(0));
}

static void admac_modify(const struct dp_admac_mmio_ops *ops, void *ctx,
                         uint32_t off, uint32_t clear, uint32_t set)
{
    uint32_t v = ops->read32(ctx, off);
    ops->write32(ctx, off, (v & ~clear) | set);
}

static void admac_write_one_desc(const struct dp_admac_mmio_ops *ops, void *ctx,
                                 struct dp_admac_state *st)
{
    uint32_t slot = st->submitted_periods % st->period_count;
    uint64_t addr = st->ring_iova + (uint64_t)slot * st->period_bytes;
    uint32_t flags;

    st->seq = (st->seq == 0xffu) ? 1u : (uint8_t)(st->seq + 1u);
    flags = DP_ADMAC_FLAG_DESC_REPORT | (uint32_t)st->seq;

    ops->write32(ctx, DP_ADMAC_REG_DESC_WRITE, (uint32_t)(addr & 0xffffffffu));
    ops->write32(ctx, DP_ADMAC_REG_DESC_WRITE, (uint32_t)(addr >> 32));
    ops->write32(ctx, DP_ADMAC_REG_DESC_WRITE, st->period_bytes);
    ops->write32(ctx, DP_ADMAC_REG_DESC_WRITE, flags);

    st->submitted_periods++;
    st->outstanding_periods++;
}

static void admac_refill_descs(const struct dp_admac_mmio_ops *ops, void *ctx,
                               struct dp_admac_state *st)
{
    /* Hardware descriptor ring holds up to 4 descriptors; stop when RING_FULL. */
    while (st->outstanding_periods < 4u) {
        if ((ops->read32(ctx, DP_ADMAC_REG_CH_DESC_RING) & DP_ADMAC_RING_FULL) != 0u)
            break;
        admac_write_one_desc(ops, ctx, st);
    }
}

void dp_admac_init(struct dp_admac_state *st, uint32_t irq_index)
{
    if (!st)
        return;
    memset(st, 0, sizeof(*st));
    st->irq_index = (irq_index < DP_ADMAC_IRQ_OUTPUTS) ? irq_index : 0u;
}

void dp_admac_apply_control_tunables(const struct dp_admac_mmio_ops *ced_ops, void *ced_ctx,
                                     const struct dp_admac_mmio_ops *ssw_ops, void *ssw_ctx,
                                     const AURORA_DPAU_PORT_TUNABLES *tunables)
{
    if (tunables && ced_ops && ced_ops->read32 && ced_ops->write32) {
        uint32_t n = tunables->CedCount;
        if (n > AURORA_DPAU_MAX_TUNABLES)
            n = AURORA_DPAU_MAX_TUNABLES;
        for (uint32_t i = 0u; i < n; ++i) {
            uint32_t off = tunables->Ced[i].Offset;
            uint32_t mask = tunables->Ced[i].Mask;
            uint32_t val = tunables->Ced[i].Value;
            uint32_t cur = ced_ops->read32(ced_ctx, off);
            ced_ops->write32(ced_ctx, off, (cur & ~mask) | (val & mask));
        }
    }
    if (ssw_ops && ssw_ops->read32 && ssw_ops->write32) {
        if (tunables) {
            uint32_t n = tunables->SswCount;
            if (n > AURORA_DPAU_MAX_TUNABLES)
                n = AURORA_DPAU_MAX_TUNABLES;
            for (uint32_t i = 0u; i < n; ++i) {
                uint32_t off = tunables->Ssw[i].Offset;
                uint32_t mask = tunables->Ssw[i].Mask;
                uint32_t val = tunables->Ssw[i].Value;
                uint32_t cur = ssw_ops->read32(ssw_ctx, off);
                ssw_ops->write32(ssw_ctx, off, (cur & ~mask) | (val & mask));
            }
        }
        ssw_ops->write32(ssw_ctx, DP_ADMAC_SSW_ENABLE_OFF, ~UINT32_C(0));
    }
}

void dp_admac_configure_tx0(const struct dp_admac_mmio_ops *ops, void *ctx,
                            uint32_t word_bits)
{
    /* Linux audio.c:476: the DPA peripheral entry is always 32-bit wide
     * regardless of sample bit depth (dst_addr_width = 4 bytes, window = 0). */
    (void)word_bits;
    if (!ops || !ops->write32)
        return;
    ops->write32(ctx, DP_ADMAC_REG_CTL, DP_ADMAC_CTL_VAL);
    ops->write32(ctx, DP_ADMAC_REG_CH_CARVEOUT, DP_ADMAC_DISPLAY_CARVEOUT);
    ops->write32(ctx, DP_ADMAC_REG_CH_FIFOCTL, DP_ADMAC_DISPLAY_FIFOCTL);
    ops->write32(ctx, DP_ADMAC_REG_UNK_104, 1u);
    ops->write32(ctx, DP_ADMAC_REG_CH_BUS_WIDTH, DP_ADMAC_BUS_WIDTH_32BIT_1W);
}

void dp_admac_reset_rings(const struct dp_admac_mmio_ops *ops, void *ctx,
                          struct dp_admac_state *st)
{
    if (!ops || !ops->read32 || !ops->write32 || !st)
        return;
    admac_modify(ops, ctx, DP_ADMAC_REG_CH_CTL,
                 DP_ADMAC_CH_CTL_RST_RINGS, DP_ADMAC_CH_CTL_RST_RINGS);
    admac_modify(ops, ctx, DP_ADMAC_REG_CH_CTL,
                 DP_ADMAC_CH_CTL_RST_RINGS, 0u);
    ops->write32(ctx, DP_ADMAC_REG_CH_DESC_RING,
                 DP_ADMAC_RING_EMPTY | DP_ADMAC_RING_ERR);
    ops->write32(ctx, DP_ADMAC_REG_CH_REPORT_RING_LEG,
                 DP_ADMAC_RING_EMPTY | DP_ADMAC_RING_ERR);
    admac_clear_status(ops, ctx);
    ops->write32(ctx, DP_ADMAC_REG_CH_UNK_34, ~UINT32_C(0));
    ops->write32(ctx, DP_ADMAC_REG_CH_ENABLE, 0u);
    st->seq = 0u;
    st->reported = false;
    ops->write32(ctx, DP_ADMAC_REG_CH_INTMASK(st->irq_index), admac_intmask(st));
}

int dp_admac_start_cyclic(const struct dp_admac_mmio_ops *ops, void *ctx,
                          struct dp_admac_state *st,
                          uint64_t ring_iova, uint32_t ring_bytes,
                          uint32_t period_bytes)
{
    if (!ops || !ops->read32 || !ops->write32 || !st)
        return -1;
    if (ring_iova == 0u || period_bytes == 0u || ring_bytes < period_bytes ||
        (ring_bytes % period_bytes) != 0u || (period_bytes & 3u) != 0u)
        return -2;

    st->ring_iova = ring_iova;
    st->ring_bytes = ring_bytes;
    st->period_bytes = period_bytes;
    st->period_count = ring_bytes / period_bytes;
    st->submitted_periods = 0u;
    st->completed_periods = 0u;
    st->outstanding_periods = 0u;
    st->error = false;
    st->error_cause = 0u;

    /* Exact sequence from Linux admac_display_start_current_tx(). */
    ops->write32(ctx, DP_ADMAC_REG_TX_STOP, 1u);
    dp_admac_reset_rings(ops, ctx, st);

    for (uint32_t i = 0u; i < DP_ADMAC_IRQ_OUTPUTS; ++i)
        ops->write32(ctx, DP_ADMAC_REG_GLOBAL_INTSTATE(i), ~UINT32_C(0));
    ops->write32(ctx, DP_ADMAC_REG_UNK_60, ~UINT32_C(0));

    ops->write32(ctx, DP_ADMAC_REG_CH_CONFIG, DP_ADMAC_CH_CONFIG_VAL);
    ops->write32(ctx, DP_ADMAC_REG_CH_ENABLE, DP_ADMAC_CH_ENABLE_MEM);
    ops->write32(ctx, DP_ADMAC_REG_CH_ENABLE,
                 DP_ADMAC_CH_ENABLE_MEM | DP_ADMAC_CH_ENABLE_PERIPH);
    ops->write32(ctx, DP_ADMAC_REG_CH_BURST, DP_ADMAC_CH_BURST_VAL);

    /* Prime first descriptor before TX_START, then refill remaining slots. */
    admac_write_one_desc(ops, ctx, st);
    ops->write32(ctx, DP_ADMAC_REG_CH_UNK_A4, 0u);

    admac_clear_status(ops, ctx);
    ops->write32(ctx, DP_ADMAC_REG_CH_INTMASK(st->irq_index), admac_intmask(st));
    ops->write32(ctx, DP_ADMAC_REG_TX_START, 1u);
    st->running = true;

    admac_refill_descs(ops, ctx, st);
    return 0;
}

void dp_admac_stop(const struct dp_admac_mmio_ops *ops, void *ctx,
                   struct dp_admac_state *st)
{
    if (!ops || !ops->read32 || !ops->write32 || !st)
        return;
    /* As Linux ends a stream: stop, reset the rings, stop again. */
    ops->write32(ctx, DP_ADMAC_REG_TX_STOP, 1u);
    dp_admac_reset_rings(ops, ctx, st);
    ops->write32(ctx, DP_ADMAC_REG_TX_STOP, 1u);
    ops->write32(ctx, DP_ADMAC_REG_CH_INTMASK(st->irq_index), 0u);
    admac_clear_status(ops, ctx);
    st->running = false;
    st->outstanding_periods = 0u;
}

uint32_t dp_admac_report_count(uint32_t ring_val)
{
    uint32_t wr = ring_val & 0x7u;
    uint32_t rd = (ring_val >> 4) & 0x7u;
    /* The display report ring has no empty/full flags that mean anything here. */
    return (wr - rd) & (DP_ADMAC_REPORT_SLOTS - 1u);
}

bool dp_admac_ack_irq(const struct dp_admac_mmio_ops *ops, void *ctx,
                      uint32_t irq_index, uint32_t *cause)
{
    uint32_t tx, global, status;

    if (cause)
        *cause = 0u;
    if (!ops || !ops->read32 || !ops->write32 || irq_index >= DP_ADMAC_IRQ_OUTPUTS)
        return false;

    tx = ops->read32(ctx, DP_ADMAC_REG_TX_INTSTATE(irq_index));
    global = ops->read32(ctx, DP_ADMAC_REG_GLOBAL_INTSTATE(irq_index));
    if (tx == 0u && global == 0u)
        return false;

    /* Both controller states are cleared before the channel's. */
    ops->write32(ctx, DP_ADMAC_REG_GLOBAL_INTSTATE(irq_index), ~UINT32_C(0));
    ops->write32(ctx, DP_ADMAC_REG_TX_INTSTATE(irq_index), ~UINT32_C(0));

    if ((tx & 1u) != 0u) {
        status = ops->read32(ctx, DP_ADMAC_REG_CH_INTSTATUS(irq_index)) &
                 ops->read32(ctx, DP_ADMAC_REG_CH_INTMASK(irq_index));
        admac_clear_status(ops, ctx);
        if (cause)
            *cause = status;
    }
    return true;
}

static void admac_fault(const struct dp_admac_mmio_ops *ops, void *ctx,
                        struct dp_admac_state *st, uint32_t cause)
{
    st->error = true;
    st->error_cause |= cause;
    if (st->running)
        ops->write32(ctx, DP_ADMAC_REG_TX_STOP, 1u);
    st->running = false;
    admac_modify(ops, ctx, DP_ADMAC_REG_CH_INTMASK(st->irq_index), cause, 0u);
}

uint32_t dp_admac_handle_cause(const struct dp_admac_mmio_ops *ops, void *ctx,
                               struct dp_admac_state *st, uint32_t cause)
{
    uint32_t nreports;

    if (!ops || !ops->read32 || !ops->write32 || !st || !st->running || cause == 0u)
        return 0u;

    if ((cause & ~DP_ADMAC_STATUS_REPORT) != 0u) {
        admac_fault(ops, ctx, st, cause & ~DP_ADMAC_STATUS_REPORT);
        return 0u;
    }

    /* The report ring has to be read twice. */
    (void)ops->read32(ctx, DP_ADMAC_REG_CH_REPORT_RING);
    nreports = dp_admac_report_count(ops->read32(ctx, DP_ADMAC_REG_CH_REPORT_RING));
    for (uint32_t i = 0u; i < nreports; ++i) {
        (void)ops->read32(ctx, DP_ADMAC_REG_DISPLAY_REPORT_READ);
        (void)ops->read32(ctx, DP_ADMAC_REG_DISPLAY_REPORT_READ);
    }
    if (nreports == 0u)
        return 0u;
    if (nreports > st->outstanding_periods) {
        /* More periods reported than were queued: the position is lost. */
        admac_fault(ops, ctx, st, DP_ADMAC_STATUS_REPORT);
        return 0u;
    }
    st->completed_periods += nreports;
    st->outstanding_periods -= nreports;
    if (!st->reported) {
        st->reported = true;
        ops->write32(ctx, DP_ADMAC_REG_CH_INTMASK(st->irq_index), admac_intmask(st));
    }
    admac_refill_descs(ops, ctx, st);
    return nreports;
}

uint32_t dp_admac_handle_irq(const struct dp_admac_mmio_ops *ops, void *ctx,
                             struct dp_admac_state *st)
{
    uint32_t cause;

    if (!st || !dp_admac_ack_irq(ops, ctx, st->irq_index, &cause))
        return 0u;
    return dp_admac_handle_cause(ops, ctx, st, cause);
}

uint32_t dp_admac_current_pos(const struct dp_admac_state *st)
{
    if (!st || st->ring_bytes == 0u || st->period_count == 0u)
        return 0u;
    return (st->completed_periods % st->period_count) * st->period_bytes;
}
