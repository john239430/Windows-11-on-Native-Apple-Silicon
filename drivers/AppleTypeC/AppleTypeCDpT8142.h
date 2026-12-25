/* SPDX-License-Identifier: MIT */
/*
 * T8142 (Apple M5) DisplayPort Alt Mode PHY + Crossbar helpers for AppleTypeC.
 * Ported from aurora-silicon/linux drivers/phy/apple/atc-t8122-dp.h, atc.c,
 * and drivers/mux/apple-display-crossbar.c (T8142 layout).
 */
#pragma once

#include <ntddk.h>
#include <stdint.h>

/* Offset of atcN-dpxbar inside Port->Core (0x58000 window: core 0..0x4bfff, dpxbar 0x4c000..0x4ffff) */
#define ATC_T8142_DPXBAR_OFFSET             0x4C000u

/* AUSPLL + DP TX_DP_CTRL0 registers in Port->Core */
#define ATC_T8122_AUSPLL_APB_CMD            0x02000u
#define ATC_T8122_AUSPLL_FREQ_DESC_A        0x02080u
#define ATC_T8122_AUSPLL_FREQ_DESC_B        0x02084u
#define ATC_T8122_AUSPLL_FREQ_DESC_C        0x02088u
#define ATC_T8122_AUSPLL_CLKOUT_MASTER      0x02200u
#define ATC_T8122_AUSPLL_CLKOUT_DIV         0x02208u
#define ATC_T8122_AUSPLL_BGR                0x02218u
#define ATC_T8122_AUSPLL_FREQ_CFG           0x02234u
#define ATC_T8122_AUSPLL_PCLK_DRIVER        (1u << 3)
#define ATC_T8122_AUSPLL_BGR_CTRL_AVAIL     (1u << 0)
#define ATC_T8122_AUSPLL_FREQ_REFCLK_MASK   0x3u
#define ATC_T8122_APB_PRESERVE              0xE0000006u

#define ATC_T8122_TX_DP_CTRL0               0x07000u
#define ATC_T8122_DP_PMA_BYTECLK_RESET      (1u << 0)
#define ATC_T8122_DPTXPHY_PMA_LANE_RESET_N  (1u << 2)
#define ATC_T8122_DPTXPHY_PMA_LANE_RESET_OV (1u << 3)
#define ATC_T8122_DPTX_PCLK_SEL_MASK        ((7u << 4) | (7u << 7) | (7u << 10))
#define ATC_T8122_DPTX_PCLK_SEL_1           ((1u << 4) | (1u << 7) | (1u << 10))
#define ATC_T8122_DP_PCLK_STATUS            0x07034u
#define ATC_T8122_AUSPLL_LOCK               (1u << 3)

/* AUX channel block */
#define ATC_T8122_AUX_CTRL                  0x16000u
#define ATC_T8122_AUX_PWRDN                 (1u << 0)
#define ATC_T8122_AUX_PWR                   0x16400u
#define ATC_T8122_AUX_SLEEP_SMALL_OV        (1u << 0)
#define ATC_T8122_AUX_SLEEP_SMALL           (1u << 1)
#define ATC_T8122_AUX_SLEEP_BIG_OV          (1u << 2)
#define ATC_T8122_AUX_SLEEP_BIG             (1u << 3)
#define ATC_T8122_AUX_CLAMP_OV              (1u << 8)
#define ATC_T8122_AUX_CLAMP                 (1u << 9)
#define ATC_T8122_AUX_PWR_ON_MASK           0x0000030Fu
#define ATC_T8122_AUX_PWR_ON                0x0000010Fu

/* Per lane pair sleep/clamp overrides */
#define ATC_T8122_RX_PWR                    0x00008u
#define ATC_T8122_RXTX_PWR                  0x0000Cu
#define ATC_T8122_TX_PWR                    0x0010Cu

#define ATC_T8122_LANE_STRIDE               0x07000u
#define ATC_T8122_RX_TOP                    0x09000u
#define ATC_T8122_RX_SHM                    0x0B000u
#define ATC_T8122_TX_TOP                    0x0C000u
#define ATC_T8122_TX_SHM                    0x0D000u

/* Equalizer offsets */
#define ATC_T8122_TX_EQ1                    0x0050u
#define ATC_T8122_TX_EQ17                   0x00D0u
#define ATC_T8122_TX_EQ18                   0x00D4u
#define ATC_T8122_RX_EQ1                    0x0210u
#define ATC_T8122_RX_EQ17                   0x0244u
#define ATC_T8122_RX_EQ18                   0x0248u
#define ATC_T8122_EQ1_SWING_MASK            (0xFu | (0x3u << 14))
#define ATC_T8122_EQ17_DEEMPH_MASK          0x7FFFFu
#define ATC_T8122_EQ17_AUTO_CTRL_DP         (1u << 20)
#define ATC_T8122_EQ18_SWING_OV             (1u << 28)

/* TX_SHM */
#define ATC_T8122_TX_MAIN2                  0x0004u
#define ATC_T8122_TX_MAIN4                  0x000Cu
#define ATC_T8122_TX_MAIN5                  0x0010u
#define ATC_T8122_TX_CLKMON1                0x001Cu
#define ATC_T8122_TX_LDOCLK1                0x0044u
#define ATC_T8122_LDOCLK1_INIT              0x0AAFB800u

/* RX_TOP & RX_SHM */
#define ATC_T8122_RX_TXMODE                 0x0160u
#define ATC_T8122_RX_AFE1                   0x01D4u
#define ATC_T8122_RX_DCO1                   0x01DCu
#define ATC_T8122_RX_CTLE2                  0x0030u
#define ATC_T8122_RX_DFE10                  0x0064u
#define ATC_T8122_RX_DFE11                  0x0068u
#define ATC_T8122_RX_DFE12                  0x006Cu
#define ATC_T8122_RX_SAVOS16                0x00A4u
#define ATC_T8122_RX_TERM19                 0x00A8u
#define ATC_T8122_RX_VREF22                 0x00D4u
#define ATC_T8122_RX_VREF23                 0x00D8u
#define ATC_T8122_RX_VREG1                  0x00DCu

typedef struct _ATC_T8122_DP_RATE_DESC {
    uint32_t LinkRateMbps;
    uint32_t FreqDesc[3];
    BOOLEAN  Div2;
} ATC_T8122_DP_RATE_DESC;

static const ATC_T8122_DP_RATE_DESC kAtcT8122DpRates[] = {
    { 1620u, { 0x1E0E021Cu, 0x00000000u, 0x00156600u }, TRUE  },
    { 2700u, { 0x1E0E01C2u, 0x07FFFFFEu, 0x00155200u }, FALSE },
    { 5400u, { 0x1E0E01C2u, 0x07FFFFFEu, 0x00554800u }, FALSE },
    { 8100u, { 0x1E0E02A3u, 0x0BFF7FFCu, 0x00564800u }, FALSE },
};

static const uint32_t kAtcT8122DpPresets[4][4] = {
    { 0x03F024u, 0x237013u, 0x37200Bu, 0x46E004u },
    { 0x03F01Cu, 0x23700Bu, 0x372004u, 0u        },
    { 0x03F013u, 0x237004u, 0u,        0u        },
    { 0x03F004u, 0u,        0u,        0u        },
};

static inline uint32_t DpRegRd(volatile uint8_t *Base, uint32_t Off) {
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}
static inline void DpRegWr(volatile uint8_t *Base, uint32_t Off, uint32_t Val) {
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}
static inline void DpRegMask(volatile uint8_t *Base, uint32_t Off, uint32_t Mask, uint32_t Set) {
    uint32_t v = DpRegRd(Base, Off);
    DpRegWr(Base, Off, (v & ~Mask) | (Set & Mask));
}
static inline void DpRegSet(volatile uint8_t *Base, uint32_t Off, uint32_t Bits) {
    DpRegWr(Base, Off, DpRegRd(Base, Off) | Bits);
}
static inline void DpRegClr(volatile uint8_t *Base, uint32_t Off, uint32_t Bits) {
    DpRegWr(Base, Off, DpRegRd(Base, Off) & ~Bits);
}
static inline void DpDelayUs(ULONG Us) {
    KeStallExecutionProcessor(Us ? Us : 1u);
}

static inline BOOLEAN AtcT8122DpAuxIsOn(volatile uint8_t *Core) {
    return ((DpRegRd(Core, ATC_T8122_AUX_PWR) & ATC_T8122_AUX_PWR_ON_MASK) == ATC_T8122_AUX_PWR_ON) &&
           ((DpRegRd(Core, ATC_T8122_AUX_CTRL) & ATC_T8122_AUX_PWRDN) == 0u);
}

static inline BOOLEAN AtcT8122DpAuxOn(volatile uint8_t *Core) {
    DpRegSet(Core, ATC_T8122_AUX_PWR, ATC_T8122_AUX_SLEEP_SMALL_OV | ATC_T8122_AUX_SLEEP_SMALL);
    DpDelayUs(1);
    DpRegSet(Core, ATC_T8122_AUX_PWR, ATC_T8122_AUX_SLEEP_BIG_OV | ATC_T8122_AUX_SLEEP_BIG);
    DpDelayUs(1);
    DpRegMask(Core, ATC_T8122_AUX_PWR, ATC_T8122_AUX_CLAMP_OV | ATC_T8122_AUX_CLAMP, ATC_T8122_AUX_CLAMP_OV);
    DpDelayUs(1);
    DpRegClr(Core, ATC_T8122_AUX_CTRL, ATC_T8122_AUX_PWRDN);
    DpDelayUs(1);
    return AtcT8122DpAuxIsOn(Core);
}

static inline void AtcT8122DpAuxOff(volatile uint8_t *Core) {
    DpRegSet(Core, ATC_T8122_AUX_CTRL, ATC_T8122_AUX_PWRDN);
    DpDelayUs(1);
    DpRegSet(Core, ATC_T8122_AUX_PWR, ATC_T8122_AUX_CLAMP);
    DpDelayUs(1);
    DpRegClr(Core, ATC_T8122_AUX_PWR, ATC_T8122_AUX_SLEEP_BIG);
    DpDelayUs(1);
    DpRegClr(Core, ATC_T8122_AUX_PWR, ATC_T8122_AUX_SLEEP_SMALL);
    DpDelayUs(1);
}

static inline void AtcT8122DpTxPower(volatile uint8_t *Core, uint32_t Pair, BOOLEAN On) {
    uint32_t sBig = (1u << Pair), sBigOv = (1u << (2u + Pair));
    uint32_t sSml = (1u << (4u + Pair)), sSmlOv = (1u << (6u + Pair));
    uint32_t clmp = (1u << (8u + Pair)), clmpOv = (1u << (10u + Pair));
    if (On) {
        DpRegSet(Core, ATC_T8122_TX_PWR, sSml | sSmlOv);
        DpDelayUs(1);
        DpRegSet(Core, ATC_T8122_TX_PWR, sBig | sBigOv);
        DpDelayUs(1);
        DpRegMask(Core, ATC_T8122_TX_PWR, clmp | clmpOv, clmpOv);
        DpDelayUs(1);
    } else {
        DpRegSet(Core, ATC_T8122_TX_PWR, clmp);
        DpDelayUs(1);
        DpRegClr(Core, ATC_T8122_TX_PWR, sBig);
        DpDelayUs(1);
        DpRegClr(Core, ATC_T8122_TX_PWR, sSml);
        DpDelayUs(1);
    }
}

static inline void AtcT8122DpRxTxPower(volatile uint8_t *Core, uint32_t Pair, BOOLEAN On) {
    uint32_t rtBig = (1u << Pair), rtBigOv = (1u << (2u + Pair));
    uint32_t rtSml = (1u << (4u + Pair)), rtSmlOv = (1u << (6u + Pair));
    uint32_t rSml  = (1u << (6u + Pair)), rSmlOv  = (1u << (8u + Pair));
    uint32_t rBig  = (1u << (10u + Pair)), rBigOv = (1u << (12u + Pair));
    uint32_t rClmp = (1u << (14u + Pair)), rClmpOv = (1u << (16u + Pair));
    if (On) {
        DpRegSet(Core, ATC_T8122_RXTX_PWR, rtSml | rtSmlOv);
        DpDelayUs(1);
        DpRegSet(Core, ATC_T8122_RXTX_PWR, rtBig | rtBigOv);
        DpDelayUs(1);
        DpRegSet(Core, ATC_T8122_RX_PWR, rBig | rBigOv);
        DpDelayUs(1);
        DpRegSet(Core, ATC_T8122_RX_PWR, rSml | rSmlOv);
        DpDelayUs(1);
        DpRegMask(Core, ATC_T8122_RX_PWR, rClmp | rClmpOv, rClmpOv);
        DpDelayUs(1);
    } else {
        DpRegSet(Core, ATC_T8122_RX_PWR, rClmp);
        DpDelayUs(1);
        DpRegClr(Core, ATC_T8122_RX_PWR, rSml);
        DpDelayUs(1);
        DpRegClr(Core, ATC_T8122_RX_PWR, rBig);
        DpDelayUs(1);
        DpRegClr(Core, ATC_T8122_RXTX_PWR, rtBig);
        DpDelayUs(1);
        DpRegClr(Core, ATC_T8122_RXTX_PWR, rtSml);
        DpDelayUs(1);
    }
}

static inline void AtcT8122DpLanePreReset(volatile uint8_t *Core, uint32_t Pair) {
    volatile uint8_t *rxShm = Core + ATC_T8122_RX_SHM + Pair * ATC_T8122_LANE_STRIDE;
    DpRegMask(rxShm, ATC_T8122_RX_DFE10, (1u << 2) | (1u << 3), (1u << 3));
}

static inline void AtcT8122DpLaneStart(volatile uint8_t *Core, uint32_t Pair, BOOLEAN Div2) {
    volatile uint8_t *txTop = Core + ATC_T8122_TX_TOP + Pair * ATC_T8122_LANE_STRIDE;
    volatile uint8_t *txShm = Core + ATC_T8122_TX_SHM + Pair * ATC_T8122_LANE_STRIDE;
    volatile uint8_t *rxTop = Core + ATC_T8122_RX_TOP + Pair * ATC_T8122_LANE_STRIDE;
    volatile uint8_t *rxShm = Core + ATC_T8122_RX_SHM + Pair * ATC_T8122_LANE_STRIDE;
    uint32_t divVal = Div2 ? 1u : 0u;

    /* TX block start */
    AtcT8122DpTxPower(Core, Pair, TRUE);
    DpRegWr(txShm, ATC_T8122_TX_LDOCLK1, ATC_T8122_LDOCLK1_INIT);
    DpDelayUs(1);
    DpRegSet(txShm, ATC_T8122_TX_LDOCLK1, (1u << 24));
    DpDelayUs(1);
    DpRegSet(txShm, ATC_T8122_TX_LDOCLK1, (1u << 26));
    DpDelayUs(1);
    DpRegMask(txShm, ATC_T8122_TX_LDOCLK1, (0x1Fu << 6), (12u << 6));
    DpDelayUs(1);
    DpRegClr(txShm, ATC_T8122_TX_LDOCLK1, (0x3u << 17) | (0x3u << 14));
    DpDelayUs(1);

    DpRegSet(txTop, ATC_T8122_TX_EQ17, ATC_T8122_EQ17_AUTO_CTRL_DP);
    DpRegClr(txTop, ATC_T8122_TX_EQ1, ATC_T8122_EQ1_SWING_MASK);
    DpRegSet(txTop, ATC_T8122_TX_EQ18, ATC_T8122_EQ18_SWING_OV);
    DpRegMask(txTop, ATC_T8122_TX_EQ17, ATC_T8122_EQ17_DEEMPH_MASK, 0x00001u);

    DpRegSet(txShm, ATC_T8122_TX_LDOCLK1, (1u << 20));
    DpDelayUs(1);
    DpRegSet(txShm, ATC_T8122_TX_LDOCLK1, (1u << 22));
    DpDelayUs(1);

    DpRegMask(txShm, ATC_T8122_TX_MAIN2, (1u << 24) | (1u << 25), (1u << 25));
    DpRegSet(txShm, ATC_T8122_TX_MAIN2, (1u << 28) | (1u << 29));
    DpRegMask(txShm, ATC_T8122_TX_MAIN4, (0x3u << 24) | (1u << 26), (divVal << 24) | (1u << 26));
    DpRegSet(txShm, ATC_T8122_TX_MAIN5, (1u << 9) | (1u << 10));
    DpRegMask(txShm, ATC_T8122_TX_CLKMON1, (1u << 22) | (1u << 23), (1u << 23));

    /* RXTX block start */
    DpRegSet(rxTop, ATC_T8122_RX_TXMODE, (1u << 0));
    DpRegSet(rxTop, ATC_T8122_RX_DCO1, (0x3u << 15));
    DpRegMask(rxShm, ATC_T8122_RX_SAVOS16, (1u << 0) | (1u << 1), (1u << 1));
    DpRegMask(rxShm, ATC_T8122_RX_TERM19, (1u << 15) | (1u << 16), (1u << 16));
    DpRegMask(rxShm, ATC_T8122_RX_DFE12, (1u << 15) | (1u << 16), (1u << 16));
    DpRegMask(rxShm, ATC_T8122_RX_VREF22, (0x1Fu << 16) | (0x3Fu << 7), 0x121180u);
    DpRegMask(rxShm, ATC_T8122_RX_DFE10, (0x3Fu << 10), (0x2Eu << 10));
    DpRegMask(rxShm, ATC_T8122_RX_VREF23, 0x3u | (1u << 2), (1u << 2));
    DpRegClr(rxShm, ATC_T8122_RX_VREG1, (0x3u << 3));
    DpRegMask(rxShm, ATC_T8122_RX_VREF22, (0x7u << 13), (6u << 13));
    DpDelayUs(1);

    AtcT8122DpRxTxPower(Core, Pair, TRUE);
    DpRegSet(rxShm, ATC_T8122_RX_DFE12, (1u << 11));
    DpRegMask(rxTop, ATC_T8122_RX_AFE1, (1u << 0) | (1u << 1), (1u << 0));
    DpDelayUs(1);
    DpRegSet(rxTop, ATC_T8122_RX_AFE1, (1u << 1));
    DpRegMask(rxShm, ATC_T8122_RX_DFE12, (1u << 9) | (1u << 10), (1u << 10));
    DpDelayUs(1);

    DpRegMask(rxShm, ATC_T8122_RX_VREF22, (1u << 16) | (0x3u << 18), (1u << 16) | (1u << 18));
    DpRegMask(rxShm, ATC_T8122_RX_VREF23, 0x3u, 1u);
    DpDelayUs(1);
    DpRegClr(rxShm, ATC_T8122_RX_VREF22, (0x3u << 18));
    DpDelayUs(1);
    DpRegSet(rxShm, ATC_T8122_RX_DFE11, (1u << 7) | (1u << 8));
    DpDelayUs(1);
    DpRegSet(rxShm, ATC_T8122_RX_DFE11, (1u << 5) | (1u << 6));
    DpDelayUs(1);
    DpRegMask(rxShm, ATC_T8122_RX_VREF23, 0x3u, 3u);
    DpDelayUs(1);
    DpRegMask(rxShm, ATC_T8122_RX_VREF23, 0x3u, 2u);
    DpDelayUs(1);
    DpRegClr(rxShm, ATC_T8122_RX_VREF23, 0x3u);
    DpDelayUs(1);
    DpRegSet(rxShm, ATC_T8122_RX_TERM19, (1u << 17) | (1u << 18));
    DpDelayUs(1);
    DpRegMask(rxShm, ATC_T8122_RX_DFE12, (1u << 13) | (1u << 14), (1u << 14));

    DpRegClr(rxTop, ATC_T8122_RX_EQ1, ATC_T8122_EQ1_SWING_MASK);
    DpRegSet(rxTop, ATC_T8122_RX_EQ18, ATC_T8122_EQ18_SWING_OV);
    DpRegMask(rxTop, ATC_T8122_RX_EQ17, ATC_T8122_EQ17_DEEMPH_MASK, 0x01F81u);

    DpRegMask(rxShm, ATC_T8122_RX_TERM19, (0x3u << 19) | (1u << 21), (divVal << 19) | (1u << 21));
    DpRegMask(rxShm, ATC_T8122_RX_TERM19, (1u << 22) | (1u << 23), (1u << 23));
    DpDelayUs(1);
    DpRegSet(rxShm, ATC_T8122_RX_CTLE2, (1u << 10) | (1u << 11));
    DpDelayUs(1);
}

static inline void AtcT8122DpLaneStop(volatile uint8_t *Core, uint32_t Pair) {
    volatile uint8_t *txShm = Core + ATC_T8122_TX_SHM + Pair * ATC_T8122_LANE_STRIDE;
    volatile uint8_t *rxTop = Core + ATC_T8122_RX_TOP + Pair * ATC_T8122_LANE_STRIDE;
    volatile uint8_t *rxShm = Core + ATC_T8122_RX_SHM + Pair * ATC_T8122_LANE_STRIDE;

    DpRegSet(txShm, ATC_T8122_TX_CLKMON1, (1u << 22) | (1u << 23));
    DpRegMask(txShm, ATC_T8122_TX_MAIN5, (1u << 9) | (1u << 10), (1u << 10));
    DpRegMask(txShm, ATC_T8122_TX_MAIN2, (1u << 28) | (1u << 29), (1u << 29));
    DpDelayUs(1);
    DpRegClr(txShm, ATC_T8122_TX_LDOCLK1, (1u << 20));
    DpDelayUs(1);
    DpRegClr(txShm, ATC_T8122_TX_LDOCLK1, (1u << 22));
    DpDelayUs(1);
    DpRegClr(txShm, ATC_T8122_TX_LDOCLK1, (1u << 26));
    DpDelayUs(1);
    DpRegClr(txShm, ATC_T8122_TX_LDOCLK1, (1u << 24));
    DpDelayUs(1);
    DpRegClr(txShm, ATC_T8122_TX_LDOCLK1, (1u << 12));
    AtcT8122DpTxPower(Core, Pair, FALSE);

    DpRegMask(rxShm, ATC_T8122_RX_CTLE2, (1u << 10) | (1u << 11), (1u << 11));
    DpDelayUs(1);
    DpRegSet(rxShm, ATC_T8122_RX_TERM19, (1u << 22) | (1u << 23));
    DpDelayUs(1);
    DpRegMask(rxShm, ATC_T8122_RX_TERM19, (1u << 17) | (1u << 18), (1u << 18));
    DpRegMask(rxShm, ATC_T8122_RX_DFE11, (1u << 5) | (1u << 6), (1u << 6));
    DpDelayUs(1);
    DpRegMask(rxShm, ATC_T8122_RX_DFE11, (1u << 7) | (1u << 8), (1u << 8));
    DpDelayUs(1);
    DpRegClr(rxShm, ATC_T8122_RX_VREF22, (1u << 16));
    DpDelayUs(1);
    DpRegSet(rxShm, ATC_T8122_RX_DFE12, (1u << 9) | (1u << 10));
    DpRegMask(rxTop, ATC_T8122_RX_AFE1, (1u << 0) | (1u << 1), (1u << 0));
    DpRegClr(rxShm, ATC_T8122_RX_DFE12, (1u << 11));
    AtcT8122DpRxTxPower(Core, Pair, FALSE);
}

static inline void AtcT8122DpLaneDrive(volatile uint8_t *Core, uint32_t Pair, BOOLEAN IsTx, uint32_t Preset) {
    uint32_t swing = ((Preset & 0x3u) << 14) | ((Preset >> 2) & 0xFu);
    uint32_t deemph = (((Preset >> 6) << 1) | 1u) & ATC_T8122_EQ17_DEEMPH_MASK;
    if (IsTx) {
        volatile uint8_t *top = Core + ATC_T8122_TX_TOP + Pair * ATC_T8122_LANE_STRIDE;
        DpRegSet(top, ATC_T8122_TX_EQ17, ATC_T8122_EQ17_AUTO_CTRL_DP);
        DpRegMask(top, ATC_T8122_TX_EQ1, ATC_T8122_EQ1_SWING_MASK, swing);
        DpRegSet(top, ATC_T8122_TX_EQ18, ATC_T8122_EQ18_SWING_OV);
        DpRegMask(top, ATC_T8122_TX_EQ17, ATC_T8122_EQ17_DEEMPH_MASK, deemph);
    } else {
        volatile uint8_t *top = Core + ATC_T8122_RX_TOP + Pair * ATC_T8122_LANE_STRIDE;
        DpRegMask(top, ATC_T8122_RX_EQ1, ATC_T8122_EQ1_SWING_MASK, swing);
        DpRegSet(top, ATC_T8122_RX_EQ18, ATC_T8122_EQ18_SWING_OV);
        DpRegMask(top, ATC_T8122_RX_EQ17, ATC_T8122_EQ17_DEEMPH_MASK, deemph);
    }
}

static inline BOOLEAN AtcT8122ApbCmd(volatile uint8_t *Core, uint32_t Cmd, BOOLEAN Req, BOOLEAN ExpectAck) {
    uint32_t val = (1u << 28) | ((Cmd & 0x1FFFFFFu) << 3) | (Req ? 1u : 0u);
    DpRegMask(Core, ATC_T8122_AUSPLL_APB_CMD, ~ATC_T8122_APB_PRESERVE, val);
    for (uint32_t i = 0; i < 10000u; i++) {
        uint32_t r = DpRegRd(Core, ATC_T8122_AUSPLL_APB_CMD);
        if ((((r >> 1) & 1u) != 0u) == (ExpectAck ? TRUE : FALSE)) {
            return TRUE;
        }
        DpDelayUs(1);
    }
    return FALSE;
}

static inline BOOLEAN AtcT8122DpLinkStop(volatile uint8_t *Core, uint8_t ActivePairs) {
    DpRegSet(Core, ATC_T8122_TX_DP_CTRL0, ATC_T8122_DP_PMA_BYTECLK_RESET);
    for (uint32_t pair = 0; pair < 2u; pair++) {
        if ((ActivePairs & (1u << pair)) != 0u) {
            AtcT8122DpLaneStop(Core, pair);
        }
    }
    DpRegMask(Core, ATC_T8122_TX_DP_CTRL0,
              ATC_T8122_DPTXPHY_PMA_LANE_RESET_N | ATC_T8122_DPTXPHY_PMA_LANE_RESET_OV,
              ATC_T8122_DPTXPHY_PMA_LANE_RESET_OV);
    BOOLEAN ok1 = AtcT8122ApbCmd(Core, 0u, TRUE, TRUE);
    BOOLEAN ok2 = AtcT8122ApbCmd(Core, 3u, FALSE, FALSE);
    BOOLEAN unlocked = FALSE;
    for (uint32_t i = 0; i < 10000u; i++) {
        if ((DpRegRd(Core, ATC_T8122_DP_PCLK_STATUS) & ATC_T8122_AUSPLL_LOCK) == 0u) {
            unlocked = TRUE;
            break;
        }
        DpDelayUs(1);
    }
    DpRegClr(Core, ATC_T8122_AUSPLL_CLKOUT_MASTER, ATC_T8122_AUSPLL_PCLK_DRIVER);
    return ok1 && ok2 && unlocked;
}

static inline BOOLEAN AtcT8122DpLinkStart(volatile uint8_t *Core, uint32_t LinkRateMbps, uint8_t Pairs) {
    const ATC_T8122_DP_RATE_DESC *rate = NULL;
    for (uint32_t i = 0; i < 4u; i++) {
        if (kAtcT8122DpRates[i].LinkRateMbps == LinkRateMbps) {
            rate = &kAtcT8122DpRates[i];
            break;
        }
    }
    if (rate == NULL || Pairs == 0u || Pairs > 3u) {
        return FALSE;
    }

    DpRegClr(Core, ATC_T8122_AUSPLL_FREQ_CFG, ATC_T8122_AUSPLL_FREQ_REFCLK_MASK);
    DpRegMask(Core, ATC_T8122_TX_DP_CTRL0, ATC_T8122_DPTX_PCLK_SEL_MASK, ATC_T8122_DPTX_PCLK_SEL_1);
    DpRegWr(Core, ATC_T8122_AUSPLL_FREQ_DESC_A, rate->FreqDesc[0]);
    DpRegWr(Core, ATC_T8122_AUSPLL_FREQ_DESC_B, rate->FreqDesc[1]);
    DpRegWr(Core, ATC_T8122_AUSPLL_FREQ_DESC_C, rate->FreqDesc[2]);
    DpRegMask(Core, ATC_T8122_AUSPLL_CLKOUT_DIV, (0x1Fu << 16), (7u << 16));
    DpRegSet(Core, ATC_T8122_AUSPLL_BGR, ATC_T8122_AUSPLL_BGR_CTRL_AVAIL);
    DpRegSet(Core, ATC_T8122_AUSPLL_CLKOUT_MASTER, ATC_T8122_AUSPLL_PCLK_DRIVER);

    if (!AtcT8122ApbCmd(Core, 0u, TRUE, TRUE)) {
        return FALSE;
    }
    BOOLEAN locked = FALSE;
    for (uint32_t i = 0; i < 10000u; i++) {
        if ((DpRegRd(Core, ATC_T8122_DP_PCLK_STATUS) & ATC_T8122_AUSPLL_LOCK) != 0u) {
            locked = TRUE;
            break;
        }
        DpDelayUs(1);
    }
    if (!locked) {
        return FALSE;
    }
    if (!AtcT8122ApbCmd(Core, 0x2800u, FALSE, FALSE)) {
        return FALSE;
    }

    for (uint32_t pair = 0; pair < 2u; pair++) {
        if ((Pairs & (1u << pair)) != 0u) {
            AtcT8122DpLanePreReset(Core, pair);
        }
    }
    DpRegSet(Core, ATC_T8122_TX_DP_CTRL0,
             ATC_T8122_DPTXPHY_PMA_LANE_RESET_N | ATC_T8122_DPTXPHY_PMA_LANE_RESET_OV);
    DpDelayUs(1);

    for (uint32_t pair = 0; pair < 2u; pair++) {
        if ((Pairs & (1u << pair)) != 0u) {
            AtcT8122DpLaneStart(Core, pair, rate->Div2);
        }
    }
    DpRegClr(Core, ATC_T8122_TX_DP_CTRL0, ATC_T8122_DP_PMA_BYTECLK_RESET);
    return TRUE;
}

/* T8142 Display Crossbar (atcN-dpxbar at Core + 0x4C000, MUX_DPPHY = index 0) */
static inline BOOLEAN AtcT8142DpxbarSettle(volatile uint8_t *Xbar, uint32_t Reg, uint32_t Mask) {
    for (uint32_t i = 0; i < 1000u; i++) {
        if ((DpRegRd(Xbar, Reg) & Mask) == 0u) {
            return TRUE;
        }
        DpDelayUs(1);
    }
    return FALSE;
}

static inline void AtcT8142DpxbarRoute(volatile uint8_t *Xbar, uint32_t State) {
    /* index 0 (MUX_DPPHY): select_shift=8, select_shift2=20, reg=0x44 */
    uint32_t mask = (0xFu << 8) | (0xFu << 20);
    uint32_t val  = ((State & 0xFu) << 8) | ((State & 0xFu) << 20);
    DpRegMask(Xbar, 0x44u, mask, val);
}

static inline BOOLEAN AtcT8142DpxbarLinkUp(volatile uint8_t *Xbar, uint32_t State, uint32_t Pclk, BOOLEAN Uhbr) {
    if (State >= 8u || Pclk == 0u || Pclk > 4u) {
        return FALSE;
    }
    uint32_t clock = Pclk - 1u;
    uint32_t select = 2u * clock + 1u;
    uint32_t src = (1u << State);
    uint32_t dst = (1u << 8); /* index 0 dest_shift = 8 */

    DpRegClr(Xbar, 0x04u, src);
    DpRegClr(Xbar, 0x1Cu, src);
    DpRegClr(Xbar, 0x34u, dst);
    DpDelayUs(1);
    if (!AtcT8142DpxbarSettle(Xbar, 0x804u, src) ||
        !AtcT8142DpxbarSettle(Xbar, 0x818u, src) ||
        !AtcT8142DpxbarSettle(Xbar, 0x82Cu, dst)) {
        return FALSE;
    }
    DpRegSet(Xbar, 0x08u, src);
    DpRegMask(Xbar, 0x20u, (7u << (3u * State)), (select << (3u * State)));
    DpRegMask(Xbar, 0x38u, (7u << 8), (select << 8));
    DpRegMask(Xbar, 0x48u, (1u << clock), Uhbr ? (1u << clock) : 0u);
    DpRegSet(Xbar, 0x00u, src);
    DpRegSet(Xbar, 0x0Cu + 4u * clock, src);
    DpRegSet(Xbar, 0x24u + 4u * clock, dst);
    DpRegSet(Xbar, 0x4Cu, dst);
    DpRegSet(Xbar, 0x3Cu, src);
    return TRUE;
}

static inline BOOLEAN AtcT8142DpxbarLinkDown(volatile uint8_t *Xbar, uint32_t State, uint32_t Pclk) {
    if (State >= 8u || Pclk == 0u || Pclk > 4u) {
        return FALSE;
    }
    uint32_t clock = Pclk - 1u;
    uint32_t src = (1u << State);
    uint32_t dst = (1u << 8);

    DpRegClr(Xbar, 0x3Cu, src);
    DpRegClr(Xbar, 0x00u, src);
    DpRegClr(Xbar, 0x0Cu + 4u * clock, src);
    DpRegClr(Xbar, 0x24u + 4u * clock, dst);
    DpDelayUs(1);
    if (!AtcT8142DpxbarSettle(Xbar, 0x800u, src) ||
        !AtcT8142DpxbarSettle(Xbar, 0x808u + 4u * clock, src) ||
        !AtcT8142DpxbarSettle(Xbar, 0x81Cu + 4u * clock, dst)) {
        return FALSE;
    }
    DpRegClr(Xbar, 0x08u, src);
    DpRegClr(Xbar, 0x20u, (7u << (3u * State)));
    DpRegClr(Xbar, 0x38u, (7u << 8));
    DpRegSet(Xbar, 0x04u, src);
    DpRegSet(Xbar, 0x1Cu, src);
    DpRegSet(Xbar, 0x34u, dst);
    return TRUE;
}

/*
 * T602X/T6030 compact Display Crossbar (T6030, T6031/T6034, T8132, T604x)
 * Ported from aurora-silicon/linux drivers/mux/apple-display-crossbar.c
 * (apple_dpxbar_t6030_dpin_set / apple_dpxbar_t6030_link, MUX_DPPHY shift=8).
 */
#define ATC_T6030_XBAR_FIFO_WR_DPTX_CLK_EN  0x000u
#define ATC_T6030_XBAR_FIFO_WR_N_CLK_EN     0x004u
#define ATC_T6030_XBAR_FIFO_WR_UNK_EN       0x008u
#define ATC_T6030_XBAR_RD_PCLK1             0x00Cu
#define ATC_T6030_XBAR_RD_PCLK2             0x010u
#define ATC_T6030_XBAR_RD_GATE              0x014u
#define ATC_T6030_XBAR_RD_SELECT            0x018u
#define ATC_T6030_XBAR_OUT_PCLK1            0x01Cu
#define ATC_T6030_XBAR_OUT_PCLK2            0x020u
#define ATC_T6030_XBAR_OUT_GATE             0x024u
#define ATC_T6030_XBAR_OUT_SELECT           0x028u
#define ATC_T6030_XBAR_DISPEXT_ENABLE       0x02Cu
#define ATC_T6030_XBAR_MUX_SELECT           0x030u
#define ATC_T6030_XBAR_ATC_ENABLE           0x034u

static inline void AtcT6030DpxbarRoute(volatile uint8_t *Xbar, uint32_t State) {
    /* MUX_DPPHY: shift=8, secondary shift=20, reg=0x30 */
    uint32_t mask = (0xFu << 8) | (0xFu << 20);
    uint32_t val  = ((State & 0xFu) << 8) | ((State & 0xFu) << 20);
    DpRegMask(Xbar, ATC_T6030_XBAR_MUX_SELECT, mask, val);
}

static inline BOOLEAN AtcT6030DpxbarLinkUp(volatile uint8_t *Xbar, uint32_t State) {
    if (State >= 9u) {
        return FALSE;
    }
    uint32_t u = (1u << State);
    uint32_t d = (1u << 8); /* MUX_DPPHY shift = 8 */
    BOOLEAN pclk2 = ((State & 1u) != 0u) ? TRUE : FALSE;
    uint32_t ps  = pclk2 ? 3u : 1u;
    uint32_t rd  = pclk2 ? ATC_T6030_XBAR_RD_PCLK2 : ATC_T6030_XBAR_RD_PCLK1;
    uint32_t out = pclk2 ? ATC_T6030_XBAR_OUT_PCLK2 : ATC_T6030_XBAR_OUT_PCLK1;

    DpRegClr(Xbar, ATC_T6030_XBAR_FIFO_WR_N_CLK_EN, u);
    DpRegClr(Xbar, ATC_T6030_XBAR_RD_GATE, u);
    DpRegClr(Xbar, ATC_T6030_XBAR_OUT_GATE, d);
    DpDelayUs(1);
    if (!AtcT8142DpxbarSettle(Xbar, 0x804u, u) ||
        !AtcT8142DpxbarSettle(Xbar, 0x810u, u) ||
        !AtcT8142DpxbarSettle(Xbar, 0x81Cu, d)) {
        return FALSE;
    }
    DpRegSet(Xbar, ATC_T6030_XBAR_FIFO_WR_UNK_EN, u);
    DpRegMask(Xbar, ATC_T6030_XBAR_RD_SELECT, (3u << (2u * State)), (ps << (2u * State)));
    DpRegMask(Xbar, ATC_T6030_XBAR_OUT_SELECT, (3u << 8), (ps << 8));
    DpRegSet(Xbar, ATC_T6030_XBAR_FIFO_WR_DPTX_CLK_EN, u);
    DpRegSet(Xbar, rd, u);
    DpRegSet(Xbar, out, d);
    DpRegSet(Xbar, ATC_T6030_XBAR_ATC_ENABLE, d);
    DpRegSet(Xbar, ATC_T6030_XBAR_DISPEXT_ENABLE, u);
    return TRUE;
}

static inline BOOLEAN AtcT6030DpxbarLinkDown(volatile uint8_t *Xbar, uint32_t State) {
    if (State >= 9u) {
        return FALSE;
    }
    uint32_t u = (1u << State);
    uint32_t d = (1u << 8);
    BOOLEAN pclk2 = ((State & 1u) != 0u) ? TRUE : FALSE;
    uint32_t rd  = pclk2 ? ATC_T6030_XBAR_RD_PCLK2 : ATC_T6030_XBAR_RD_PCLK1;
    uint32_t out = pclk2 ? ATC_T6030_XBAR_OUT_PCLK2 : ATC_T6030_XBAR_OUT_PCLK1;

    DpRegClr(Xbar, ATC_T6030_XBAR_DISPEXT_ENABLE, u);
    DpRegClr(Xbar, ATC_T6030_XBAR_FIFO_WR_DPTX_CLK_EN, u);
    DpRegClr(Xbar, rd, u);
    DpRegClr(Xbar, out, d);
    DpDelayUs(1);
    if (!AtcT8142DpxbarSettle(Xbar, 0x800u, u) ||
        !AtcT8142DpxbarSettle(Xbar, pclk2 ? 0x80Cu : 0x808u, u) ||
        !AtcT8142DpxbarSettle(Xbar, pclk2 ? 0x818u : 0x814u, d)) {
        return FALSE;
    }
    DpRegClr(Xbar, ATC_T6030_XBAR_FIFO_WR_UNK_EN, u);
    DpRegMask(Xbar, ATC_T6030_XBAR_RD_SELECT, (3u << (2u * State)), 0u);
    DpRegMask(Xbar, ATC_T6030_XBAR_OUT_SELECT, (3u << 8), 0u);
    DpRegSet(Xbar, ATC_T6030_XBAR_FIFO_WR_N_CLK_EN, u);
    DpRegSet(Xbar, ATC_T6030_XBAR_RD_GATE, u);
    DpRegSet(Xbar, ATC_T6030_XBAR_OUT_GATE, d);
    return TRUE;
}
