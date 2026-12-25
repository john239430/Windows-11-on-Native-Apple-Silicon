/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_CS42L84_CORE_H
#define NTASI_APPLE_CS42L84_CORE_H

/*
 * Cirrus Logic CS42L84 headphone-jack codec: register contract, clocking, the
 * ADC (headset microphone) capture path, and tip/ring jack detection.
 *
 * Clean reimplementation of the register numbers, field positions, magic values
 * and documented behaviour of the GPL-2.0 Linux driver
 * sound/soc/codecs/cs42l84.{c,h} at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd.  No code is copied; see LICENSES.md.
 * The idiom follows AppleTas2764Core: a flat list of (register, value) writes a
 * caller pushes over I2C, with no transport, no MMIO and no WDK dependency.
 *
 * ==========================================================================
 *                       WHAT IS ON THIS PART, ON J414s
 * ==========================================================================
 * VERIFIED from the pinned live ADT capture (sha256 93d96b4a...), asserted by
 * tools/verify-j414s-av-adt.py --section audio:
 *
 *   i2c2 = 0x39b048000, 7-bit address 0x4b, "audio-control,cs42l84"
 *   /arm-io/mca2/mca2a/audio-codec-output  2 TX ch (mask 0x3), 0 RX
 *   /arm-io/mca2/mca2b/audio-codec-input   0 TX,  1 RX ch (mask 0x1), 32-bit
 *   mca2b carries `internal-bclk-loopback` and ADMAC RX channel 11
 *   reset line  = pinctrl_nub pin 8      (J414s override; J314 used nub 4)
 *   interrupt   = pinctrl_ap  pin 59, level-low
 *
 * THE HEADSET MICROPHONE IS MONO.  One receive channel on ASP TX CH1.  This
 * contradicts the "stereo jack" intuition and it is first-hand ADT evidence,
 * not inference.
 *
 * ==========================================================================
 *                         SEPARATE OUTPUT AUDIT
 * ==========================================================================
 * The capture and jack-detection auditor rejects DAC and ASP output
 * programming. The separate headphone auditor accepts only the fixed stereo
 * RX route and attenuated output used by J316s.
 *
 * ==========================================================================
 *                       ADDRESSING (easy to get wrong)
 * ==========================================================================
 * Unlike the TAS2764, this part is NOT paged: it has a flat 16-bit register
 * address space with 8-bit values.  An I2C write is three bytes
 * (addr_hi, addr_lo, value) and a register read is a two-byte address write
 * followed by a one-byte read.  Do not reuse the TAS2764 page-select idiom.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- identity ----------------------------------------------------------- */

#define NTASI_CS42L84_I2C_ADDRESS 0x4Bu /* 7-bit, on i2c2 */
#define NTASI_CS42L84_CHIP_ID     0x42A84u

#define NTASI_CS42L84_REG_DEVID   0x0000u /* 3 bytes: 0x0000..0x0002 */
#define NTASI_CS42L84_REG_REVID   0x73FEu
#define NTASI_CS42L84_REG_FRZ_CTL 0x0006u
#define NTASI_CS42L84_FRZ_CTL_ENGAGE 0x01u

/* -- interrupt / status ------------------------------------------------- */

#define NTASI_CS42L84_REG_TSRS_PLUG_INT_STATUS 0x0400u
#define NTASI_CS42L84_REG_TSRS_PLUG_INT_MASK   0x0418u
#define NTASI_CS42L84_RS_PLUG_SHIFT   0u
#define NTASI_CS42L84_RS_PLUG         0x01u
#define NTASI_CS42L84_RS_UNPLUG       0x02u
#define NTASI_CS42L84_TS_PLUG_SHIFT   2u
#define NTASI_CS42L84_TS_PLUG         0x04u
#define NTASI_CS42L84_TS_UNPLUG       0x08u
#define NTASI_CS42L84_TSRS_PLUG_VAL_MASK 0x0Fu

#define NTASI_CS42L84_REG_PLL_LOCK_STATUS 0x040Eu
#define NTASI_CS42L84_PLL_LOCK_LOCKED     0x10u
#define NTASI_CS42L84_PLL_LOCK_ERROR      0x20u

/* Two-bit plug states, shared by tip and ring. */
#define NTASI_CS42L84_PLUG   3u
#define NTASI_CS42L84_TRANS  1u
#define NTASI_CS42L84_UNPLUG 0u

/* -- clocking ----------------------------------------------------------- */

#define NTASI_CS42L84_REG_CCM_CTL1        0x0600u
#define NTASI_CS42L84_CCM_CTL1_MCLK_SRC_MASK  0x03u
#define NTASI_CS42L84_CCM_CTL1_MCLK_SRC_RCO   0u
#define NTASI_CS42L84_CCM_CTL1_MCLK_SRC_MCLK  1u
#define NTASI_CS42L84_CCM_CTL1_MCLK_SRC_BCLK  2u
#define NTASI_CS42L84_CCM_CTL1_MCLK_SRC_PLL   3u
#define NTASI_CS42L84_CCM_CTL1_MCLK_FREQ_MASK  0x0Cu
#define NTASI_CS42L84_CCM_CTL1_MCLK_FREQ_SHIFT 2u
#define NTASI_CS42L84_CCM_MCLK_F_12MHZ     0u
#define NTASI_CS42L84_CCM_MCLK_F_24MHZ     1u
#define NTASI_CS42L84_CCM_MCLK_F_12_288MHZ 2u
#define NTASI_CS42L84_CCM_MCLK_F_24_576MHZ 3u
/* The reset/parked value: internal RC oscillator, 12 MHz bucket. */
#define NTASI_CS42L84_CCM_CTL1_RCO 0x00u

#define NTASI_CS42L84_REG_CCM_SAMP_RATE   0x0601u
#define NTASI_CS42L84_SAMP_RATE_48K       4u
#define NTASI_CS42L84_SAMP_RATE_96K       5u
#define NTASI_CS42L84_SAMP_RATE_192K      6u
#define NTASI_CS42L84_SAMP_RATE_44K1      12u
#define NTASI_CS42L84_SAMP_RATE_88K2      13u
#define NTASI_CS42L84_SAMP_RATE_176K4     14u

#define NTASI_CS42L84_REG_CCM_CTL3        0x0602u
#define NTASI_CS42L84_CCM_CTL3_REFCLK_DIV_MASK  0x06u
#define NTASI_CS42L84_CCM_CTL3_REFCLK_DIV_SHIFT 1u
#define NTASI_CS42L84_REG_CCM_CTL4        0x0603u
#define NTASI_CS42L84_CCM_CTL4_REFCLK_EN  0x01u

#define NTASI_CS42L84_REG_PLL_CTL1        0x0800u
#define NTASI_CS42L84_PLL_CTL1_EN         0x01u
#define NTASI_CS42L84_PLL_CTL1_MODE_MASK  0x06u
#define NTASI_CS42L84_PLL_CTL1_MODE_SHIFT 1u
#define NTASI_CS42L84_REG_PLL_DIV_FRAC0   0x0804u
#define NTASI_CS42L84_REG_PLL_DIV_FRAC1   0x0805u
#define NTASI_CS42L84_REG_PLL_DIV_FRAC2   0x0806u
#define NTASI_CS42L84_REG_PLL_DIV_INT     0x0807u
#define NTASI_CS42L84_REG_PLL_DIVOUT      0x0808u

/* -- tip/ring sense ----------------------------------------------------- */

#define NTASI_CS42L84_REG_RING_SENSE_CTL  0x1282u
#define NTASI_CS42L84_RING_SENSE_CTL_INV  0x80u
#define NTASI_CS42L84_RING_SENSE_CTL_UNK1 0x40u
#define NTASI_CS42L84_RING_SENSE_CTL_FALLTIME_MASK  0x38u
#define NTASI_CS42L84_RING_SENSE_CTL_FALLTIME_SHIFT 3u
#define NTASI_CS42L84_RING_SENSE_CTL_RISETIME_MASK  0x07u

#define NTASI_CS42L84_REG_TIP_SENSE_CTL   0x1283u
#define NTASI_CS42L84_TIP_SENSE_CTL_INV   0x80u
#define NTASI_CS42L84_TIP_SENSE_CTL_FALLTIME_MASK  0x38u
#define NTASI_CS42L84_TIP_SENSE_CTL_FALLTIME_SHIFT 3u
#define NTASI_CS42L84_TIP_SENSE_CTL_RISETIME_MASK  0x07u

#define NTASI_CS42L84_REG_TSRS_PLUG_STATUS 0x1288u

#define NTASI_CS42L84_REG_TIP_SENSE_CTL2   0x1473u
#define NTASI_CS42L84_TIP_SENSE_CTL2_MODE_MASK  0xC0u
#define NTASI_CS42L84_TIP_SENSE_CTL2_MODE_SHIFT 6u
#define NTASI_CS42L84_TIP_SENSE_MODE_DISABLED  0u
#define NTASI_CS42L84_TIP_SENSE_MODE_DIG_INPUT 1u
#define NTASI_CS42L84_TIP_SENSE_MODE_SHORT_DET 3u

#define NTASI_CS42L84_REG_MISC_DET_CTL     0x1474u
#define NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_MASK  0x18u
#define NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_SHIFT 3u
#define NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_MASK   0x06u
#define NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_SHIFT  1u
#define NTASI_CS42L84_MISC_DET_CTL_PDN_MIC_LVL_DET   0x01u
/* HSBIAS_CTL codes used by the detection dance: 1 == 0.0 V, 3 == 2.7 V. */
#define NTASI_CS42L84_HSBIAS_0V0 1u
#define NTASI_CS42L84_HSBIAS_2V7 3u

#define NTASI_CS42L84_REG_MIC_DET_CTL1     0x1475u
#define NTASI_CS42L84_MIC_DET_CTL1_HS_DET_LEVEL_MASK 0x3Fu
/* ~1.9 V threshold: the value Asahi settled on for this family. */
#define NTASI_CS42L84_HS_DET_LEVEL 0x2Cu

#define NTASI_CS42L84_REG_MIC_DET_CTL4     0x1477u
#define NTASI_CS42L84_MIC_DET_CTL4_LATCH_TO_VP 0x02u

#define NTASI_CS42L84_REG_HS_DET_STATUS2   0x147Du
#define NTASI_CS42L84_HS_DET_STATUS2_MASK  0x03u

#define NTASI_CS42L84_REG_MSM_BLOCK_EN1    0x1800u
#define NTASI_CS42L84_REG_MSM_BLOCK_EN2    0x1801u
#define NTASI_CS42L84_MSM_BLOCK_EN2_ASP    0x40u /* bit 6 */
#define NTASI_CS42L84_MSM_BLOCK_EN2_BUS    0x20u /* bit 5 */
#define NTASI_CS42L84_MSM_BLOCK_EN2_DAC    0x10u /* bit 4 -- NEVER SET HERE */
#define NTASI_CS42L84_MSM_BLOCK_EN2_ADC    0x08u /* bit 3 */
#define NTASI_CS42L84_REG_MSM_BLOCK_EN3    0x1802u
#define NTASI_CS42L84_MSM_BLOCK_EN3_TR_SENSE 0x08u

#define NTASI_CS42L84_REG_HS_DET_CTL2      0x1811u
#define NTASI_CS42L84_HS_DET_CTL2_CTL_MASK  0xC0u
#define NTASI_CS42L84_HS_DET_CTL2_CTL_SHIFT 6u
#define NTASI_CS42L84_HS_DET_CTL2_SET_MASK  0x30u
#define NTASI_CS42L84_HS_DET_CTL2_SET_SHIFT 4u
#define NTASI_CS42L84_HS_DET_CTL2_REF       0x08u
#define NTASI_CS42L84_HS_DET_CTL2_AUTO_TIME_MASK 0x03u

#define NTASI_CS42L84_REG_HS_SWITCH_CTL    0x1812u
#define NTASI_CS42L84_HS_SWITCH_REF_HS3       0x80u
#define NTASI_CS42L84_HS_SWITCH_REF_HS4       0x40u
#define NTASI_CS42L84_HS_SWITCH_HSB_FILT_HS3  0x20u
#define NTASI_CS42L84_HS_SWITCH_HSB_FILT_HS4  0x10u
#define NTASI_CS42L84_HS_SWITCH_HSB_HS3       0x08u
#define NTASI_CS42L84_HS_SWITCH_HSB_HS4       0x04u
#define NTASI_CS42L84_HS_SWITCH_GNDHS_HS3     0x02u
#define NTASI_CS42L84_HS_SWITCH_GNDHS_HS4     0x01u

#define NTASI_CS42L84_REG_HS_CLAMP_DISABLE 0x1813u

/* -- ADC (the headset microphone) --------------------------------------- */

#define NTASI_CS42L84_REG_ADC_CTL1         0x2000u
#define NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_SHIFT 6u
#define NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_MASK  0xC0u
#define NTASI_CS42L84_ADC_CTL1_PGA_GAIN_MASK     0x1Fu
/* The PGA control tops out at 24 (0.5 dB steps from -12 dB). */
#define NTASI_CS42L84_ADC_PGA_GAIN_MAX 24u
/* Preamp is 0/10/20 dB in three steps. */
#define NTASI_CS42L84_ADC_PREAMP_GAIN_MAX 2u
#define NTASI_CS42L84_REG_ADC_CTL4         0x2003u
#define NTASI_CS42L84_ADC_CTL4_WNF_CF_SHIFT 4u
#define NTASI_CS42L84_ADC_CTL4_WNF_EN       0x08u
#define NTASI_CS42L84_ADC_CTL4_HPF_CF_SHIFT 1u
#define NTASI_CS42L84_ADC_CTL4_HPF_EN       0x01u

/* -- DAC / headphone output (present so the auditor can refuse them) ----- */

#define NTASI_CS42L84_REG_DAC_CTL1         0x3000u
#define NTASI_CS42L84_DAC_CTL1_UNMUTE      0x01u
#define NTASI_CS42L84_REG_DAC_CTL2         0x3001u
#define NTASI_CS42L84_REG_DAC_A_VOL_LOW    0x3004u
#define NTASI_CS42L84_REG_DAC_A_VOL_HIGH   0x3005u
#define NTASI_CS42L84_REG_DAC_B_VOL_LOW    0x3006u
#define NTASI_CS42L84_REG_DAC_B_VOL_HIGH   0x3007u
#define NTASI_CS42L84_REG_HP_VOL_CTL       0x3020u
#define NTASI_CS42L84_HP_VOL_CTL_ZERO_CROSS 0x02u
#define NTASI_CS42L84_HP_VOL_CTL_SOFT       0x01u

/* -- routing bus -------------------------------------------------------- */

#define NTASI_CS42L84_REG_BUS_ASP_TX_SRC   0x4000u
#define NTASI_CS42L84_BUS_ASP_TX_SRC_CH1_SHIFT 0u
#define NTASI_CS42L84_REG_BUS_DAC_SRC      0x4001u
/* Source selectors: 0 blank, 0b0111 ADC, 0b1101 ASP RX CH1, 0b1110 CH2. */
#define NTASI_CS42L84_SRC_BLANK      0x0u
#define NTASI_CS42L84_SRC_ADC        0x7u
#define NTASI_CS42L84_SRC_ASP_RX_CH1 0xDu
#define NTASI_CS42L84_SRC_ASP_RX_CH2 0xEu

/* -- ASP (the I2S/TDM port that faces MCA cluster 2) -------------------- */

#define NTASI_CS42L84_REG_ASP_CTL          0x5000u
#define NTASI_CS42L84_ASP_CTL_BCLK_EN      0x02u /* bit 1 */
#define NTASI_CS42L84_ASP_CTL_TDM_MODE     0x04u
#define NTASI_CS42L84_REG_ASP_FSYNC_CTL2   0x5010u
#define NTASI_CS42L84_ASP_FSYNC_CTL2_PERIOD_LO_MASK  0xFEu
#define NTASI_CS42L84_ASP_FSYNC_CTL2_PERIOD_LO_SHIFT 1u
#define NTASI_CS42L84_REG_ASP_FSYNC_CTL3   0x5011u
#define NTASI_CS42L84_ASP_FSYNC_CTL3_PERIOD_HI_MASK  0x1Fu
#define NTASI_CS42L84_REG_ASP_DATA_CTL     0x5018u

#define NTASI_CS42L84_REG_ASP_RX_EN        0x5020u
#define NTASI_CS42L84_ASP_RX_STEREO        0x03u
#define NTASI_CS42L84_REG_ASP_TX_EN        0x5024u
#define NTASI_CS42L84_ASP_TX_EN_CH1        0x01u

#define NTASI_CS42L84_REG_ASP_RX_CH1_CTL1  0x5028u
#define NTASI_CS42L84_REG_ASP_RX_CH1_CTL2  0x5029u
#define NTASI_CS42L84_REG_ASP_RX_CH1_WIDTH 0x502Au
#define NTASI_CS42L84_REG_ASP_RX_CH2_CTL1  0x502Cu
#define NTASI_CS42L84_REG_ASP_RX_CH2_CTL2  0x502Du
#define NTASI_CS42L84_REG_ASP_RX_CH2_WIDTH 0x502Eu

#define NTASI_CS42L84_ASP_CHx_CTL1_EDGE            0x01u
#define NTASI_CS42L84_ASP_CHx_CTL1_SLOT_START_MASK 0xFEu
#define NTASI_CS42L84_ASP_CHx_CTL2_SLOT_START_MASK 0x07u

#define NTASI_CS42L84_REG_ASP_TX_CH1_CTL1  0x5068u
#define NTASI_CS42L84_REG_ASP_TX_CH1_CTL2  0x5069u
#define NTASI_CS42L84_REG_ASP_TX_CH1_WIDTH 0x506Au
#define NTASI_CS42L84_REG_ASP_TX_CH2_CTL1  0x506Cu
#define NTASI_CS42L84_REG_ASP_TX_CH2_CTL2  0x506Du
#define NTASI_CS42L84_REG_ASP_TX_CH2_WIDTH 0x506Eu

/* -- debounce presets and documented delays ----------------------------- */

#define NTASI_CS42L84_DEBOUNCE_125MS 1u
#define NTASI_CS42L84_DEBOUNCE_500MS 3u

#define NTASI_CS42L84_BOOT_TIME_US          3000u
#define NTASI_CS42L84_CLOCK_SWITCH_DELAY_US 150u
#define NTASI_CS42L84_PLL_LOCK_POLL_US      250u
#define NTASI_CS42L84_PLL_LOCK_TIMEOUT_US   1250u
/* The two settle points in the headset-type detection dance. */
#define NTASI_CS42L84_HS_DETECT_SETTLE_US   50000u

/* -- write-script representation ---------------------------------------- */

struct ntasi_cs42l84_write {
    uint16_t reg;
    uint8_t  mask;  /* 0xff for a plain write; otherwise read-modify-write */
    uint8_t  value;
};

#define NTASI_CS42L84_MAX_SCRIPT 40u

enum ntasi_cs42l84_status {
    NTASI_CS42L84_OK = 0,
    NTASI_CS42L84_ERR_ARGUMENT = -1,
    NTASI_CS42L84_ERR_CAPACITY = -2,
    NTASI_CS42L84_ERR_RATE = -3,
    NTASI_CS42L84_ERR_WIDTH = -4,
    NTASI_CS42L84_ERR_BCLK = -5,
    NTASI_CS42L84_ERR_SAFETY = -6, /* the script would open an output path */
};

/* -- identity ----------------------------------------------------------- */

/*
 * Cirrus packs the device id across three consecutive bytes with the low
 * nibble of the third byte discarded:
 *   id = (b0 << 12) | (b1 << 4) | (b2 >> 4)
 * A CS42L84 answers 0x42a84.
 */
uint32_t ntasi_cs42l84_decode_devid(const uint8_t bytes[3]);

/* -- clocking ----------------------------------------------------------- */

struct ntasi_cs42l84_pll_params {
    uint32_t bclk;         /* the bit clock MCA will drive */
    uint8_t  use_pll;      /* 0 == take MCLK straight from BCLK */
    uint8_t  bclk_prediv;  /* CCM_CTL3.REFCLK_DIV */
    uint8_t  div_int;      /* PLL_DIV_INT */
    uint32_t div_frac;     /* PLL_DIV_FRAC0..2, 24-bit */
    uint8_t  mode;         /* PLL_CTL1.MODE */
    uint8_t  divout;       /* PLL_DIVOUT */
    uint32_t mclk_int;     /* the resulting internal MCLK */
};

#define NTASI_CS42L84_PLL_TABLE_LEN 7u
extern const struct ntasi_cs42l84_pll_params
    ntasi_cs42l84_pll_table[NTASI_CS42L84_PLL_TABLE_LEN];

/* Find the row for a bit clock, or NTASI_CS42L84_ERR_BCLK. */
int ntasi_cs42l84_pll_lookup(uint32_t bclk,
                             const struct ntasi_cs42l84_pll_params **out);

/* CCM_CTL1.MCLK_FREQ bucket for a row's internal MCLK. */
int ntasi_cs42l84_mclk_freq_bits(uint32_t mclk_int, uint8_t *out);

/* CCM_SAMP_RATE code for 44100/48000/88200/96000/176400/192000. */
int ntasi_cs42l84_samp_rate_code(uint32_t sample_rate, uint8_t *out);

/*
 * The FSYNC period registers.  fsync = bclk / sample_rate must be exact and
 * even; the value is split 7 bits (CTL2, shifted left by one) + 5 bits (CTL3).
 */
int ntasi_cs42l84_fsync_regs(uint32_t bclk, uint32_t sample_rate,
                             uint8_t *out_ctl2, uint8_t *out_ctl3);

/* -- the safety auditor ------------------------------------------------- */

/*
 * Refuse any script that would power, unmute or feed the headphone output.
 * Specifically: DAC_CTL1 with UNMUTE set, MSM_BLOCK_EN2 with the DAC bit set,
 * a non-zero ASP_RX_EN, a BUS_DAC_SRC that selects anything but blank, and any
 * write to DAC_CTL2 / the DAC channel volumes / HP volume other than the
 * zero-cross default this file's init emits.
 *
 * This is the same belt-and-braces idea as ntasi_tas2764_audit_script(): the
 * builders below cannot emit such a write, and the driver runs every script
 * through this anyway so a future edit cannot smuggle one past them.
 */
int ntasi_cs42l84_audit_script(const struct ntasi_cs42l84_write *writes,
                               size_t count);

/* Separate output auditor: accepts only the fixed stereo headphone RX route,
 * atomic FRZ_CTL-latched 0 dB unity-gain DAC volume, and DAC unmute. */
int ntasi_cs42l84_audit_headphone_script(const struct ntasi_cs42l84_write *writes,
                                         size_t count);

/* Full headphone playback start (framing + 0 dB DAC + ASP RX + PLL). */
int ntasi_cs42l84_build_headphone_start(struct ntasi_cs42l84_write *out,
                                        size_t capacity, size_t *out_count,
                                        size_t *out_split);

/* Incremental headphone enable when the 48 kHz / 3.072 MHz PLL is already active. */
int ntasi_cs42l84_build_headphone_enable(struct ntasi_cs42l84_write *out,
                                         size_t capacity, size_t *out_count);

/* Silence and tear down the headphone DAC/ASP RX path (leaves ADC/PLL untouched). */
int ntasi_cs42l84_build_headphone_stop(struct ntasi_cs42l84_write *out,
                                       size_t capacity, size_t *out_count);

/* -- script builders ---------------------------------------------------- */

/*
 * Post-reset initialisation: park the clocking, put the ASP in I2S (not TDM)
 * mode, zero every channel's slot start, route SDOUT1 from the ADC, blank the
 * DAC sources, and set up tip/ring plug detection with the ring-sense
 * interrupts masked (they are only useful once a tip plug has been seen).
 *
 * Leaves the part with: no ADC, no DAC, no ASP, no BCLK, MCLK parked on the
 * internal RC oscillator.  Nothing is streaming and nothing is audible.
 */
int ntasi_cs42l84_build_init_script(struct ntasi_cs42l84_write *out,
                                    size_t capacity, size_t *out_count);

/*
 * Headset-type detection, phase 1: power HSBIAS to 2.7 V and the mic level
 * detector, then connect HSBIAS in the CTIA wiring and arm detect mode 3.
 * The caller must wait NTASI_CS42L84_HS_DETECT_SETTLE_US after the first
 * script and again after the second before reading HS_DET_STATUS2.
 */
int ntasi_cs42l84_build_hs_detect_phase1(struct ntasi_cs42l84_write *out,
                                         size_t capacity, size_t *out_count);
int ntasi_cs42l84_build_hs_detect_phase2(struct ntasi_cs42l84_write *out,
                                         size_t capacity, size_t *out_count);

enum ntasi_cs42l84_hs_type {
    NTASI_CS42L84_HS_NONE = 0,       /* nothing plugged in */
    NTASI_CS42L84_HS_HEADPHONE = 1,  /* three-pole plug: no microphone */
    NTASI_CS42L84_HS_HEADSET = 2,    /* four-pole plug: microphone present */
};

/*
 * Decode HS_DET_STATUS2[1:0] after phase 2.  0b10 ("load") is a microphone;
 * 0b00 (open) and 0b11 (shorted) are a bare headphone.  Returns whether the
 * caller must also drop HSBIAS back to 0 V, which is exactly the open/shorted
 * case.
 */
enum ntasi_cs42l84_hs_type ntasi_cs42l84_hs_type_from_status(uint8_t status,
                                                             bool *out_drop_bias);

/* Undo the detection dance: HSBIAS to 0 V, detect mode 0, HSBIAS disconnected. */
int ntasi_cs42l84_build_hs_revert(struct ntasi_cs42l84_write *out,
                                  size_t capacity, size_t *out_count);

/* Tip and ring plug state out of TSRS_PLUG_STATUS. */
uint8_t ntasi_cs42l84_tip_state(uint8_t plug_status);
uint8_t ntasi_cs42l84_ring_state(uint8_t plug_status);

/* Value for TSRS_PLUG_INT_MASK: true masks the ring-sense interrupts. */
uint8_t ntasi_cs42l84_int_mask_value(bool mask_ring_sense);

struct ntasi_cs42l84_capture_params {
    uint32_t sample_rate;  /* 44100 / 48000 / 88200 / 96000 */
    uint32_t sample_width; /* bits per sample in the TDM slot: 16 / 24 / 32 */
    uint32_t bclk;         /* the bit clock MCA drives, e.g. 64 * rate */
    uint8_t  pga_gain;     /* 0..24, clamped */
    uint8_t  preamp_gain;  /* 0..2, clamped */
    bool     hpf_enable;   /* ADC high-pass, on by default */
};

/*
 * Everything needed to make the microphone stream, in one script:
 *   sample rate, ASP TX CH1 width and slot start, ADC gains and HPF,
 *   SDOUT1 <- ADC routing, ADC + BUS + ASP block enables, BCLK enable,
 *   ASP TX CH1 enable, and the PLL/CCM sequence for `bclk`.
 *
 * NOTE the ordering constraint the part documents and this builder honours:
 * REFCLK must be enabled and the PLL locked BEFORE MCLK_SRC is switched to it,
 * and the caller must poll PLL_LOCK_STATUS between the two halves.  The script
 * is therefore returned in two parts; see ntasi_cs42l84_capture_split_index().
 */
int ntasi_cs42l84_build_capture_start(const struct ntasi_cs42l84_capture_params *p,
                                      struct ntasi_cs42l84_write *out,
                                      size_t capacity, size_t *out_count,
                                      size_t *out_split);

/* Stop: disable ASP TX, the ADC and the blocks, park MCLK on the RCO, and
 * stop the PLL.  Safe to run at any time. */
int ntasi_cs42l84_build_capture_stop(struct ntasi_cs42l84_write *out,
                                     size_t capacity, size_t *out_count);

/* Incremental capture enable/disable when the 48 kHz / 3.072 MHz PLL is shared
 * with active headphone playback. */
int ntasi_cs42l84_build_capture_enable(const struct ntasi_cs42l84_capture_params *p,
                                       struct ntasi_cs42l84_write *out,
                                       size_t capacity, size_t *out_count);
int ntasi_cs42l84_build_capture_disable(struct ntasi_cs42l84_write *out,
                                        size_t capacity, size_t *out_count);

#endif /* NTASI_APPLE_CS42L84_CORE_H */
