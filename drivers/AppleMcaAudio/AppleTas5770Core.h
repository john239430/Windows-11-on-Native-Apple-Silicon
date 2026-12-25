/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_TAS5770_CORE_H
#define NTASI_APPLE_TAS5770_CORE_H

/*
 * TI TAS5770L (tas2770 family) speaker amplifier register contract and safety
 * clamps for J313 (MacBook Air M1 / T8103), host-testable seam.
 *
 * Register numbers and bitfields match Linux sound/soc/codecs/tas2770.h and
 * live J313 IODeviceTree properties:
 *   - Left:  i2c1 @ 0x31, TDM slot 0, imon=0, vmon=2
 *   - Right: i2c3 @ 0x34, TDM slot 1, imon=4, vmon=6
 *   - speaker-config = <000a0000 010a0000> -> AMP_LEVEL = 10 (+16.0 dBV, ~9.0 V)
 *
 * Four hard safety invariants enforced by both the builder and
 * ntasi_tas5770_audit_script():
 *   1. Resting/boot DVC is NTASI_TAS5770_DVC_LOCKED (0xc8, ~-100 dB).
 *   2. DVC is never emitted below NTASI_TAS5770_DVC_FLOOR (0x28 = -20.0 dB).
 *   3. PLAY_CFG_REG0 analog gain field is never emitted above
 *      NTASI_TAS5770_AMP_GAIN_MAX (10 = +16.0 dBV).
 *   4. Both clamp writes are emitted immediately after SW_RST, before any
 *      TDM/BOP/interrupt configuration.
 *
 * No MMIO, no I2C transport, no WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- paged addressing --------------------------------------------------- */

#define NTASI_TAS5770_PAGE_SELECT_REG 0x00u
#define NTASI_TAS5770_BOOK_SELECT_REG 0x7Fu

/* -- page 0 registers (sound/soc/codecs/tas2770.h) ---------------------- */

#define NTASI_TAS5770_REG_PAGE         0x00u
#define NTASI_TAS5770_REG_SW_RST       0x01u
#define NTASI_TAS5770_REG_PWR_CTRL     0x02u
#define NTASI_TAS5770_REG_PLAY_CFG0    0x03u /* AMP_LEVEL bits[4:0] */
#define NTASI_TAS5770_REG_PLAY_CFG1    0x04u
#define NTASI_TAS5770_REG_DVC          0x05u /* PLAY_CFG_REG2: digital volume */
#define NTASI_TAS5770_REG_MISC_CFG0    0x07u
#define NTASI_TAS5770_REG_TDM_CFG0     0x0Au
#define NTASI_TAS5770_REG_TDM_CFG1     0x0Bu
#define NTASI_TAS5770_REG_TDM_CFG2     0x0Cu
#define NTASI_TAS5770_REG_TDM_CFG3     0x0Du
#define NTASI_TAS5770_REG_TDM_CFG5     0x0Fu /* VSNS */
#define NTASI_TAS5770_REG_TDM_CFG6     0x10u /* ISNS */
#define NTASI_TAS5770_REG_BOP_CFG0     0x1Bu
#define NTASI_TAS5770_REG_INT_MASK0    0x20u
#define NTASI_TAS5770_REG_INT_MASK1    0x21u
#define NTASI_TAS5770_REG_INT_LTCH0    0x24u
#define NTASI_TAS5770_REG_INT_LTCH1    0x25u
#define NTASI_TAS5770_REG_VBAT_MSB     0x27u
#define NTASI_TAS5770_REG_VBAT_LSB     0x28u
#define NTASI_TAS5770_REG_TEMP_MSB     0x29u
#define NTASI_TAS5770_REG_TEMP_LSB     0x2Au
#define NTASI_TAS5770_REG_INT_CFG      0x30u
#define NTASI_TAS5770_REG_CLK_CFG      0x3Cu
#define NTASI_TAS5770_REG_TDM_CLK_DET  0x77u
#define NTASI_TAS5770_REG_REV_ID       0x7Du

/* -- field definitions -------------------------------------------------- */

#define NTASI_TAS5770_RST                  0x01u

#define NTASI_TAS5770_PWR_CTRL_MODE_MASK   0x03u
#define NTASI_TAS5770_PWR_CTRL_ACTIVE      0x00u
#define NTASI_TAS5770_PWR_CTRL_MUTE        0x01u
#define NTASI_TAS5770_PWR_CTRL_SHUTDOWN    0x02u
#define NTASI_TAS5770_PWR_CTRL_ISENSE_PD   0x04u
#define NTASI_TAS5770_PWR_CTRL_VSENSE_PD   0x08u

/* PLAY_CFG0: bits[4:0], 0 == +11.0 dBV, 0.5 dB/step */
#define NTASI_TAS5770_AMP_GAIN_MASK        0x1Fu
#define NTASI_TAS5770_AMP_GAIN_CHIP_MAX    0x14u /* 20 -> +21.0 dBV */

/* PLAY_CFG1 (0x04): bits[2:0] HPF_FREQ (100b = 200 Hz excursion protection) */
#define NTASI_TAS5770_HPF_200HZ            0x04u

/* TDM_CFG0 */
#define NTASI_TAS5770_TDM_CFG0_FPOL        0x01u
#define NTASI_TAS5770_TDM_CFG0_RATE_MASK   0x0Eu
#define NTASI_TAS5770_TDM_CFG0_44_1_48KHZ  0x06u
#define NTASI_TAS5770_TDM_CFG0_88_2_96KHZ  0x08u
#define NTASI_TAS5770_TDM_CFG0_SMP_48KHZ   0x00u
#define NTASI_TAS5770_TDM_CFG0_SMP_44_1KHZ 0x20u

/* TDM_CFG1: bit0 RX edge, bits[5:1] RX offset */
#define NTASI_TAS5770_TDM_CFG1_RX_RISING   0x00u
#define NTASI_TAS5770_TDM_CFG1_RX_FALLING  0x01u
#define NTASI_TAS5770_TDM_CFG1_OFFSET_SHIFT 1u

/* TDM_CFG2 */
#define NTASI_TAS5770_TDM_CFG2_RXS_16BITS  0x00u
#define NTASI_TAS5770_TDM_CFG2_RXS_24BITS  0x01u
#define NTASI_TAS5770_TDM_CFG2_RXS_32BITS  0x02u
#define NTASI_TAS5770_TDM_CFG2_RXW_16BITS  0x00u
#define NTASI_TAS5770_TDM_CFG2_RXW_24BITS  0x08u
#define NTASI_TAS5770_TDM_CFG2_RXW_32BITS  0x0Cu
#define NTASI_TAS5770_TDM_CFG2_SCFG_LEFT   0x10u
#define NTASI_TAS5770_TDM_CFG2_SCFG_RIGHT  0x20u

/* TDM_CFG5/6: bit6 enable, bits[5:0] slot */
#define NTASI_TAS5770_TDM_CFG5_VSNS_ENABLE 0x40u
#define NTASI_TAS5770_TDM_CFG6_ISNS_ENABLE 0x40u
#define NTASI_TAS5770_SENSE_SLOT_MASK      0x3Fu

/* -- SAFETY BOUNDS ------------------------------------------------------ */

#define NTASI_TAS5770_DVC_CHIP_MAX  0xC9u /* 201: mute / max attenuation */
#define NTASI_TAS5770_DVC_LOCKED    0xC8u /* 200: ~-100 dB resting clamp */
#define NTASI_TAS5770_DVC_FLOOR     0x28u /* 40: -20.0 dB hardware cap (0.5 dB/step) */
#define NTASI_TAS5770_DVC_STEP_CDB  50u

/* J313 factory analog ceiling: AMP_LEVEL = 10 (+16.0 dBV, ~9.0 V peak). */
#define NTASI_TAS5770_AMP_GAIN_MAX  10u

/* -- J313 amplifier inventory ------------------------------------------- */

struct ntasi_tas5770_amp_desc {
    const char *name;
    uint8_t i2c_addr;   /* 7-bit */
    uint8_t bus_index;  /* 1 == i2c1 (Left), 3 == i2c3 (Right) */
    uint8_t tdm_slot;   /* 0 == Left, 1 == Right */
    uint8_t imon_slot;
    uint8_t vmon_slot;
    bool    is_right;
};

#define NTASI_TAS5770_J313_AMP_COUNT 2u

extern const struct ntasi_tas5770_amp_desc
    ntasi_tas5770_j313_amps[NTASI_TAS5770_J313_AMP_COUNT];

/* -- write-script representation ---------------------------------------- */

struct ntasi_tas5770_write {
    uint8_t page;
    uint8_t reg;
    uint8_t value;
};

#define NTASI_TAS5770_MAX_INIT_WRITES 32u

enum ntasi_tas5770_status {
    NTASI_TAS5770_OK = 0,
    NTASI_TAS5770_ERR_ARGUMENT = -1,
    NTASI_TAS5770_ERR_CAPACITY = -2,
    NTASI_TAS5770_ERR_RATE = -3,
    NTASI_TAS5770_ERR_WIDTH = -4,
    NTASI_TAS5770_ERR_SLOT = -5,
    NTASI_TAS5770_ERR_SAFETY = -6,
};

uint8_t ntasi_tas5770_clamp_dvc(unsigned int requested);
uint8_t ntasi_tas5770_dvc_for_ceiling(int32_t ceiling_cdb);
uint8_t ntasi_tas5770_clamp_amp_gain(unsigned int requested);
uint8_t ntasi_tas5770_play_cfg0_value(uint8_t current, unsigned int gain_field);

int ntasi_tas5770_audit_script(const struct ntasi_tas5770_write *writes, size_t count);

int ntasi_tas5770_rate_bits(uint32_t sample_rate, uint8_t *out);
int ntasi_tas5770_word_width_bits(uint32_t bits, uint8_t *out);
int ntasi_tas5770_slot_width_bits(uint32_t bits, uint8_t *out);
int ntasi_tas5770_tdm_cfg3(uint8_t left_slot, uint8_t right_slot, uint32_t slots,
                           uint8_t *out);

struct ntasi_tas5770_init_params {
    const struct ntasi_tas5770_amp_desc *amp;
    uint32_t sample_rate;   /* 44100 / 48000 / 88200 / 96000 */
    uint32_t sample_width;  /* 16 / 24 / 32 */
    uint32_t slot_width;    /* 16 / 24 / 32 */
    uint32_t slots;         /* frame slot count (>= 2) */
    unsigned int amp_gain;  /* requested; clamped to <= AMP_GAIN_MAX */
    unsigned int dvc;       /* requested; clamped to >= DVC_FLOOR */
    bool enable_sense;      /* program VSNS/ISNS slot regs */
};

/*
 * Post-reset initialisation script leaving the amplifier in SHUTDOWN with
 * gain and DVC clamps emitted immediately after SW_RST.
 */
int ntasi_tas5770_build_init_script(const struct ntasi_tas5770_init_params *params,
                                    struct ntasi_tas5770_write *out, size_t capacity,
                                    size_t *out_count);

/* Two-step unmute: SHUTDOWN -> MUTE (silent), then MUTE -> ACTIVE (audible). */
int ntasi_tas5770_build_mute_script(unsigned int dvc, bool enable_sense,
                                    struct ntasi_tas5770_write *out, size_t capacity,
                                    size_t *out_count);

int ntasi_tas5770_build_output_enable_script(unsigned int dvc, bool enable_sense,
                                             struct ntasi_tas5770_write *out,
                                             size_t capacity, size_t *out_count);

/* Orderly shutdown: DVC=LOCKED -> MUTE -> SHUTDOWN. */
int ntasi_tas5770_build_shutdown_script(struct ntasi_tas5770_write *out, size_t capacity,
                                        size_t *out_count);

const char *ntasi_tas5770_latched_fault_name(unsigned int bit);
bool ntasi_tas5770_temp_celsius(uint8_t raw_msb, int *out_celsius);

#endif /* NTASI_APPLE_TAS5770_CORE_H */
