/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DP_ADMAC_CORE_H
#define ASI_APPLE_DP_ADMAC_CORE_H

/*
 * T8142 evolved display ADMAC ("self-actuated") core for external DP/HDMI audio
 * (admac-dispext0 / admac-dispext1) + CED/SSW tunable applier.
 *
 * Matches Linux drivers/dma/apple-admac.c (display=true, evolved_layout=true):
 *   - TX channel 0 base at 0x8000
 *   - REG_CTL = 0x18080001, REG_CHAN_CONFIG = 0x029b0000, REG_CHAN_BURST = 0x302
 *   - DISPLAY_CARVEOUT = 0x1000 << 16, DISPLAY_FIFOCTL = (0x1000 << 16) | 0x800
 *   - 8-slot report ring at ch_base + 0xb0, 2-word reports at 0x10200
 *   - Descriptor flags = 0xc0000 | seq (seq in 1..255)
 *   - Status report bit = BIT(12), err bits = BIT(1)|BIT(5)|BIT(6)|BIT(16),
 *     running err = BIT(10) unmasked only after first report
 *   - SSW + 0x8 = ~0U after applying ADT ced/ssw tunables
 *
 * Pure C11, host-testable, zero WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleDcpExtBridge.h"

/* Controller-level registers */
#define DP_ADMAC_REG_TX_START             0x0000u
#define DP_ADMAC_REG_TX_STOP              0x0004u
#define DP_ADMAC_REG_CTL                  0x0010u
#define DP_ADMAC_REG_TX_INTSTATE(idx)     (0x0030u + (idx) * 4u)
#define DP_ADMAC_REG_GLOBAL_INTSTATE(idx) (0x0050u + (idx) * 4u)
#define DP_ADMAC_REG_UNK_60               0x0060u
#define DP_ADMAC_REG_UNK_104              0x0104u

/* Evolved TX channel 0 block at 0x8000 */
#define DP_ADMAC_TX0_BASE                 0x8000u
#define DP_ADMAC_REG_CH_CTL               (DP_ADMAC_TX0_BASE + 0x00u)
#define DP_ADMAC_REG_CH_CONFIG            (DP_ADMAC_TX0_BASE + 0x04u)
#define DP_ADMAC_REG_CH_INTSTATUS(idx)    (DP_ADMAC_TX0_BASE + 0x10u + (idx) * 4u)
#define DP_ADMAC_REG_CH_INTMASK(idx)      (DP_ADMAC_TX0_BASE + 0x20u + (idx) * 4u)
#define DP_ADMAC_REG_CH_BURST             (DP_ADMAC_TX0_BASE + 0x30u)
#define DP_ADMAC_REG_CH_UNK_34            (DP_ADMAC_TX0_BASE + 0x34u)
#define DP_ADMAC_REG_CH_BUS_WIDTH         (DP_ADMAC_TX0_BASE + 0x40u)
#define DP_ADMAC_REG_CH_CARVEOUT          (DP_ADMAC_TX0_BASE + 0x50u)
#define DP_ADMAC_REG_CH_FIFOCTL           (DP_ADMAC_TX0_BASE + 0x54u)
#define DP_ADMAC_REG_CH_RESIDUE           (DP_ADMAC_TX0_BASE + 0x64u)
#define DP_ADMAC_REG_CH_DESC_RING         (DP_ADMAC_TX0_BASE + 0x70u)
#define DP_ADMAC_REG_CH_REPORT_RING_LEG   (DP_ADMAC_TX0_BASE + 0x74u)
#define DP_ADMAC_REG_CH_ENABLE            (DP_ADMAC_TX0_BASE + 0xa0u)
#define DP_ADMAC_REG_CH_UNK_A4            (DP_ADMAC_TX0_BASE + 0xa4u)
#define DP_ADMAC_REG_CH_REPORT_RING       (DP_ADMAC_TX0_BASE + 0xb0u)

/* Descriptor / display report FIFO ports for TX ch 0 */
#define DP_ADMAC_REG_DESC_WRITE           0x10000u
#define DP_ADMAC_REG_DISPLAY_REPORT_READ  0x10200u

/* Values & masks */
#define DP_ADMAC_CTL_VAL                  UINT32_C(0x18080001)
#define DP_ADMAC_CH_CONFIG_VAL            UINT32_C(0x029b0000)
#define DP_ADMAC_CH_BURST_VAL             UINT32_C(0x00000302)
#define DP_ADMAC_CH_CTL_RST_RINGS         UINT32_C(0x00000001)
#define DP_ADMAC_RING_EMPTY               (UINT32_C(1) << 8)
#define DP_ADMAC_RING_FULL                (UINT32_C(1) << 9)
#define DP_ADMAC_RING_ERR                 (UINT32_C(1) << 10)
#define DP_ADMAC_CH_ENABLE_MEM            UINT32_C(0x1)
#define DP_ADMAC_CH_ENABLE_PERIPH         UINT32_C(0x2)
#define DP_ADMAC_DISPLAY_CARVEOUT         (UINT32_C(0x1000) << 16)
#define DP_ADMAC_DISPLAY_FIFOCTL          ((UINT32_C(0x1000) << 16) | UINT32_C(0x0800))
#define DP_ADMAC_FLAG_DESC_REPORT         UINT32_C(0x000c0000)
#define DP_ADMAC_STATUS_REPORT            (UINT32_C(1) << 12)
#define DP_ADMAC_STATUS_ERR               ((UINT32_C(1) << 1) | (UINT32_C(1) << 5) | \
                                           (UINT32_C(1) << 6) | (UINT32_C(1) << 16))
#define DP_ADMAC_STATUS_RUNNING_ERR       (UINT32_C(1) << 10)
#define DP_ADMAC_BUS_WIDTH_32BIT_1W       UINT32_C(0x02) /* 32-bit word, 1-word frame (Linux audio.c) */
#define DP_ADMAC_BUS_WIDTH_32BIT_2W       UINT32_C(0x12) /* 32-bit word, 2-word frame */
#define DP_ADMAC_BUS_WIDTH_16BIT_2W       UINT32_C(0x11) /* 16-bit word, 2-word frame */
#define DP_ADMAC_IRQ_OUTPUTS              4u
#define DP_ADMAC_REPORT_SLOTS             8u
#define DP_ADMAC_SSW_ENABLE_OFF           0x0008u

struct dp_admac_mmio_ops {
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void (*write32)(void *ctx, uint32_t offset, uint32_t value);
};

struct dp_admac_state {
    uint32_t irq_index;
    uint64_t ring_iova;
    uint32_t ring_bytes;
    uint32_t period_bytes;
    uint32_t period_count;
    uint32_t submitted_periods;
    uint32_t completed_periods;
    uint32_t outstanding_periods;
    uint8_t  seq;
    bool     reported;
    bool     running;
    bool     error;        /* the channel reported a fault and was stopped */
    uint32_t error_cause;
};

void dp_admac_init(struct dp_admac_state *st, uint32_t irq_index);

/* Apply ADT ced-tunables / ssw-tunables and set ssw+0x8 = ~0U. */
void dp_admac_apply_control_tunables(const struct dp_admac_mmio_ops *ced_ops, void *ced_ctx,
                                     const struct dp_admac_mmio_ops *ssw_ops, void *ssw_ctx,
                                     const AURORA_DPAU_PORT_TUNABLES *tunables);

/* Configure controller & TX ch 0 (carveout, FIFO, bus width). */
void dp_admac_configure_tx0(const struct dp_admac_mmio_ops *ops, void *ctx,
                            uint32_t word_bits);

/* Reset TX ch 0 rings cleanly (matches Linux admac_display_reset_rings). */
void dp_admac_reset_rings(const struct dp_admac_mmio_ops *ops, void *ctx,
                          struct dp_admac_state *st);

/* Start cyclic TX ch 0 DMA over [ring_iova, ring_iova + ring_bytes) in period_bytes chunks.
 * Returns 0 on success, negative error on invalid geometry. */
int dp_admac_start_cyclic(const struct dp_admac_mmio_ops *ops, void *ctx,
                          struct dp_admac_state *st,
                          uint64_t ring_iova, uint32_t ring_bytes,
                          uint32_t period_bytes);

/* Stop TX ch 0 DMA and mask interrupts. */
void dp_admac_stop(const struct dp_admac_mmio_ops *ops, void *ctx,
                   struct dp_admac_state *st);

/* Acknowledge the interrupt line. Safe in an ISR: it touches registers only, and
 * clears everything that can hold the level-high line up. Returns false when the
 * interrupt is not this controller's. *cause gets the channel's unmasked status. */
bool dp_admac_ack_irq(const struct dp_admac_mmio_ops *ops, void *ctx,
                      uint32_t irq_index, uint32_t *cause);

/* Act on an acknowledged cause: drains reports, refills the descriptor ring, updates
 * the position; on a fault stops the channel and sets st->error.
 * Returns the number of newly completed periods. */
uint32_t dp_admac_handle_cause(const struct dp_admac_mmio_ops *ops, void *ctx,
                               struct dp_admac_state *st, uint32_t cause);

/* dp_admac_ack_irq() and dp_admac_handle_cause() in one call. */
uint32_t dp_admac_handle_irq(const struct dp_admac_mmio_ops *ops, void *ctx,
                             struct dp_admac_state *st);

/* Compute current byte offset inside the cyclic ring (0..ring_bytes-1). */
uint32_t dp_admac_current_pos(const struct dp_admac_state *st);

/* Parse 8-slot report ring occupancy value (ch_base + 0xb0). */
uint32_t dp_admac_report_count(uint32_t ring_val);

#endif
