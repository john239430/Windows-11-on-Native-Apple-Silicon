/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_TAS2764_CORE_H
#define NTASI_APPLE_TAS2764_CORE_H

/*
 * TAS2764 / SN012776 speaker amplifier register contract and *safety clamp*,
 * host-testable seam.
 *
 * Ported from the GPL-2.0 Linux driver sound/soc/codecs/tas2764.{c,h} and
 * sound/soc/codecs/tas2764-quirks.h, plus the machine policy in
 * sound/soc/apple/macaudio.c, all at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd.  Only register numbers, field
 * positions and the ordering of writes are reproduced -- see LICENSES.md.
 *
 * ==========================================================================
 *                         READ THIS BEFORE EDITING
 * ==========================================================================
 * The six amplifiers in a J414s are driven close to their mechanical and
 * thermal limits by design.  Both gain stages come out of reset at MAXIMUM:
 *
 *   TAS2764_CHNL_0 (0x03) bits[5:1]  power-on 0x14 = +21.0 dBV (chip maximum)
 *   TAS2764_DVC    (0x1a)            power-on 0x00 =   0 dB attenuation
 *
 * i.e. a part that has been reset and then handed audio is at full scale with
 * the analog span set past this chassis's calibration.  Asahi's machine driver
 * refuses to enable speakers on unrecognised models, gates every relaxation
 * behind a module parameter named `please_blow_up_my_speakers`, and keeps the
 * digital volume clamped to ALSA max 1 (register 0xc8, about -100 dB) unless a
 * userspace thermal daemon (speakersafetyd) holds a lease it must renew every
 * 250 ms.  Windows has no such daemon.
 *
 * This seam therefore enforces four invariants, and the host tests fail if any
 * bound is widened:
 *
 *   1. DVC boot/resting value is NTASI_TAS2764_DVC_LOCKED (0xc8).
 *   2. DVC is never emitted below NTASI_TAS2764_DVC_FLOOR (40 = -20 dB),
 *      whatever the caller asks for.
 *   3. CHNL_0 analog gain field is never emitted above
 *      NTASI_TAS2764_AMP_GAIN_MAX (15 = +18.5 dBV), the J314/J414 value.
 *   4. The clamp writes are emitted *before* any TDM/BOP/quirk configuration,
 *      so a transfer that fails part-way through init cannot leave a part at
 *      reset gain.
 *
 * Two Asahi quirk sequences are deliberately NOT reproduced, because Asahi
 * ships them disabled (ENABLED_APPLE_QUIRKS == 0x3f, i.e. bits 0..5 only):
 * TAS2764_THERMAL_TH1_DISABLE (page 1 reg 0x47 = 0x02) would switch off a
 * hardware thermal backstop, and TAS2764_SHUTDOWN_DANCE is an unexplained
 * page-0xfd sequence.  Do not add them.
 *
 * No MMIO, no I2C transport, no WDK dependency: this builds a flat list of
 * (page, register, value) writes that a caller pushes over I2C.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- paged addressing, tas2764.h:14-16 ---------------------------------- */

#define NTASI_TAS2764_PAGE_SELECT_REG 0x00u /* register 0 of every page */
#define NTASI_TAS2764_BOOK_SELECT_REG 0x7Fu /* register 127 of page 0 */
#define NTASI_TAS2764_PAGE_SIZE       128u

/* -- page 0 registers, tas2764.h ---------------------------------------- */

#define NTASI_TAS2764_REG_PAGE         0x00u
#define NTASI_TAS2764_REG_SW_RST       0x01u
#define NTASI_TAS2764_REG_PWR_CTRL     0x02u
#define NTASI_TAS2764_REG_CHNL_0       0x03u
#define NTASI_TAS2764_REG_DC_BLK0      0x04u
#define NTASI_TAS2764_REG_MISC_CFG1    0x06u
#define NTASI_TAS2764_REG_TDM_CFG0     0x08u
#define NTASI_TAS2764_REG_TDM_CFG1     0x09u
#define NTASI_TAS2764_REG_TDM_CFG2     0x0Au
#define NTASI_TAS2764_REG_TDM_CFG3     0x0Cu
#define NTASI_TAS2764_REG_TDM_CFG4     0x0Du
#define NTASI_TAS2764_REG_TDM_CFG5     0x0Eu
#define NTASI_TAS2764_REG_TDM_CFG6     0x0Fu
#define NTASI_TAS2764_REG_DVC          0x1Au
#define NTASI_TAS2764_REG_BOP_CFG0     0x1Du
#define NTASI_TAS2764_REG_INT_MASK0    0x3Bu
#define NTASI_TAS2764_REG_INT_MASK1    0x3Cu
#define NTASI_TAS2764_REG_INT_MASK4    0x3Du
#define NTASI_TAS2764_REG_INT_MASK2    0x40u
#define NTASI_TAS2764_REG_INT_MASK3    0x41u
#define NTASI_TAS2764_REG_INT_LTCH0    0x49u
#define NTASI_TAS2764_REG_INT_LTCH1    0x4Au
#define NTASI_TAS2764_REG_INT_LTCH1_0  0x4Bu
#define NTASI_TAS2764_REG_INT_LTCH2    0x4Fu
#define NTASI_TAS2764_REG_INT_LTCH3    0x50u
#define NTASI_TAS2764_REG_INT_LTCH4    0x51u
#define NTASI_TAS2764_REG_TEMP         0x56u
#define NTASI_TAS2764_REG_INT_CLK_CFG  0x5Cu

/* page 1 */
#define NTASI_TAS2764_REG_SDOUT_HIZ_1  0x3Du /* .. 0x45 == HIZ_9 */
#define NTASI_TAS2764_REG_SDOUT_HIZ_9  0x45u
#define NTASI_TAS2764_SDOUT_HIZ_9_FORCE_0_EN 0x80u

/* -- field definitions -------------------------------------------------- */

#define NTASI_TAS2764_RST                 0x01u /* SW_RST bit 0 */

#define NTASI_TAS2764_PWR_CTRL_MASK       0x07u
#define NTASI_TAS2764_PWR_CTRL_ACTIVE     0x00u
#define NTASI_TAS2764_PWR_CTRL_MUTE       0x01u
#define NTASI_TAS2764_PWR_CTRL_SHUTDOWN   0x02u
#define NTASI_TAS2764_PWR_CTRL_VSENSE_PD  0x08u /* bit 3: 1 == sense powered down */
#define NTASI_TAS2764_PWR_CTRL_ISENSE_PD  0x10u /* bit 4 */
#define NTASI_TAS2764_PWR_CTRL_BOP_SRC    0x80u /* bit 7 */

/* CHNL_0: analog output level, bits[5:1]; field 0 == +11.0 dBV, 0.5 dB/step */
#define NTASI_TAS2764_CHNL_0_GAIN_MASK    0x3Eu
#define NTASI_TAS2764_CHNL_0_GAIN_SHIFT   1u
#define NTASI_TAS2764_AMP_GAIN_CHIP_MAX   0x14u /* 20 -> +21.0 dBV */

/* TDM_CFG0 */
#define NTASI_TAS2764_TDM_CFG0_FRAME_START 0x01u
#define NTASI_TAS2764_TDM_CFG0_RATE_MASK    0x0Eu /* bits[3:1] */
#define NTASI_TAS2764_TDM_CFG0_44_1_48KHZ   0x08u
#define NTASI_TAS2764_TDM_CFG0_88_2_96KHZ   0x0Au
#define NTASI_TAS2764_TDM_CFG0_SMP_MASK     0x20u /* bit 5 */
#define NTASI_TAS2764_TDM_CFG0_SMP_48KHZ    0x00u
#define NTASI_TAS2764_TDM_CFG0_SMP_44_1KHZ  0x20u

/* TDM_CFG1: bit0 RX edge, bits[5:1] rx start slot */
#define NTASI_TAS2764_TDM_CFG1_RX_MASK      0x01u
#define NTASI_TAS2764_TDM_CFG1_RX_RISING    0x00u
#define NTASI_TAS2764_TDM_CFG1_RX_FALLING   0x01u
#define NTASI_TAS2764_TDM_CFG1_51_MASK      0x3Eu
#define NTASI_TAS2764_TDM_CFG1_51_SHIFT     1u

/* TDM_CFG2 */
#define NTASI_TAS2764_TDM_CFG2_RXS_MASK     0x03u /* slot size */
#define NTASI_TAS2764_TDM_CFG2_RXS_16BITS   0x00u
#define NTASI_TAS2764_TDM_CFG2_RXS_24BITS   0x01u
#define NTASI_TAS2764_TDM_CFG2_RXS_32BITS   0x02u
#define NTASI_TAS2764_TDM_CFG2_RXW_MASK     0x0Cu /* word width */
#define NTASI_TAS2764_TDM_CFG2_RXW_16BITS   0x00u
#define NTASI_TAS2764_TDM_CFG2_RXW_24BITS   0x08u
#define NTASI_TAS2764_TDM_CFG2_RXW_32BITS   0x0Cu
#define NTASI_TAS2764_TDM_CFG2_SCFG_MASK    0x30u /* bits[5:4] ASI1 Sel */
#define NTASI_TAS2764_TDM_CFG2_SCFG_SHIFT   4u
#define NTASI_TAS2764_ASI1_SEL_LEFT         1u

/* TDM_CFG3: bits[3:0] left slot, bits[7:4] right slot */
#define NTASI_TAS2764_TDM_CFG3_LEFT_MASK    0x0Fu
#define NTASI_TAS2764_TDM_CFG3_RIGHT_SHIFT  4u

/* TDM_CFG4: bit0 TX edge */
#define NTASI_TAS2764_TDM_CFG4_TX_MASK      0x01u
#define NTASI_TAS2764_TDM_CFG4_TX_RISING    0x00u
#define NTASI_TAS2764_TDM_CFG4_TX_FALLING   0x01u

/* TDM_CFG5/6: bit6 enable, bits[5:0] slot */
#define NTASI_TAS2764_TDM_CFG5_VSNS_ENABLE  0x40u
#define NTASI_TAS2764_TDM_CFG6_ISNS_ENABLE  0x40u
#define NTASI_TAS2764_SENSE_SLOT_MASK       0x3Fu

/* DC_BLK0: playback HPF corner, bits[2:0] */
#define NTASI_TAS2764_DC_BLK0_HPF_MASK      0x07u
#define NTASI_TAS2764_HPF_DISABLED  0u
#define NTASI_TAS2764_HPF_2HZ       1u
#define NTASI_TAS2764_HPF_50HZ      2u
#define NTASI_TAS2764_HPF_100HZ     3u
#define NTASI_TAS2764_HPF_200HZ     4u
#define NTASI_TAS2764_HPF_400HZ     5u
#define NTASI_TAS2764_HPF_800HZ     6u

/* MISC_CFG1: bit5 OCE retry */
#define NTASI_TAS2764_MISC_CFG1_OCE_RETRY   0x20u

/* INT_CLK_CFG: bit2 clears the latched IRQ */
#define NTASI_TAS2764_INT_CLK_CFG_IRQZ_CLR  0x04u

/* -- SAFETY BOUNDS ------------------------------------------------------- */

/*
 * DVC (0x1a) is an *attenuation*: 0x00 == 0 dB == loudest, each step is
 * -0.5 dB, 0xc9 (201) is the maximum representable attenuation.
 *
 *   register = 201 - alsa_value                (tas2764.c:845-846, invert=1)
 *   0 dB   -> 0x00       Asahi "unlocked", needs a live thermal daemon
 *   -20 dB -> 0x28 (40)  Asahi's documented safe-level standard
 *   -100dB -> 0xc8 (200) Asahi's *locked* default (macaudio.c:249, max = 1)
 */
#define NTASI_TAS2764_DVC_CHIP_MAX  0xC9u /* 201, tas2764.h TAS2764_DVC_MAX */
#define NTASI_TAS2764_DVC_LOCKED    0xC8u /* 200, ~-100 dB: the resting value */
#define NTASI_TAS2764_DVC_FLOOR     40u   /* 0x28, -20 dB: never go below this */

/* CHNL_0 analog gain field ceiling for J314/J416/J414: macaudio_j314_cfg
 * .amp_gain == 15 (macaudio.c:1507-1509), i.e. +18.5 dBV. */
#define NTASI_TAS2764_AMP_GAIN_MAX  15u

/* Convenience: dB <-> DVC register value. */
#define NTASI_TAS2764_DVC_FROM_HALF_DB(atten_half_db) ((uint8_t)(atten_half_db))

/* -- J414s per-amp inventory (t600x-j314-j316.dtsi:261-346, GPIO overrides
 *    from t602x-j414-j416.dtsi:58-90) ----------------------------------- */

enum ntasi_tas2764_amp_kind {
    NTASI_TAS2764_WOOFER = 0,
    NTASI_TAS2764_TWEETER = 1,
};

struct ntasi_tas2764_amp_desc {
    const char *name;
    uint8_t i2c_addr;    /* 7-bit */
    uint8_t bus_index;   /* 1 == i2c1 (left), 3 == i2c3 (right) */
    uint8_t tdm_slot;    /* derived in drivers/AppleMcaAudio/README.md section 7 */
    uint8_t imon_slot;
    uint8_t vmon_slot;
    enum ntasi_tas2764_amp_kind kind;
    uint32_t sdout_zero_mask; /* 0 == property absent */
};

#define NTASI_TAS2764_J414S_AMP_COUNT 6u
#define NTASI_TAS2764_J413_AMP_COUNT  4u
#define NTASI_TAS2764_J415_AMP_COUNT  6u
#define NTASI_TAS2764_J493_AMP_COUNT  4u
#define NTASI_TAS2764_J713_AMP_COUNT  4u
#define NTASI_TAS2764_J715_AMP_COUNT  6u
#define NTASI_TAS2764_J604_AMP_COUNT  6u
#define NTASI_TAS2764_J614_J616_AMP_COUNT 6u
#define NTASI_TAS2764_J773_AMP_COUNT  1u

extern const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j414s_amps[NTASI_TAS2764_J414S_AMP_COUNT];
extern const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j413_amps[NTASI_TAS2764_J413_AMP_COUNT];
extern const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j415_amps[NTASI_TAS2764_J415_AMP_COUNT];
extern const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j493_amps[NTASI_TAS2764_J493_AMP_COUNT];
extern const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j713_amps[NTASI_TAS2764_J713_AMP_COUNT];
extern const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j715_amps[NTASI_TAS2764_J715_AMP_COUNT];
extern const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j604_amps[NTASI_TAS2764_J604_AMP_COUNT];
extern const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j614_j616_amps[NTASI_TAS2764_J614_J616_AMP_COUNT];
extern const struct ntasi_tas2764_amp_desc
    ntasi_tas2764_j773_amps[NTASI_TAS2764_J773_AMP_COUNT];

/* Lookup verified TAS2764/SN012776 amp table by lowercase board codename
 * across M1-M4 MacBook siblings (j314s/c, j316s/c, j413, j415, j493, j414s/c,
 * j416s/c, j504, j613, j615, j514s/c/m, j516s/c/m, j713, j715, j604, j614s/c,
 * j616s/c, j773g/s). Returns NULL for unknown boards. */
const struct ntasi_tas2764_amp_desc *
ntasi_tas2764_amps_for_board(const char *board, size_t *count_out);

/* -- write-script representation ---------------------------------------- */

struct ntasi_tas2764_write {
    uint8_t page;
    uint8_t reg;
    uint8_t value;
};

/*
 * Upper bound on the number of writes ntasi_tas2764_build_init_script() can
 * emit.  Sized generously; the builder still refuses to overflow a caller
 * buffer and returns NTASI_TAS2764_ERR_CAPACITY instead.
 */
#define NTASI_TAS2764_MAX_INIT_WRITES 96u

enum ntasi_tas2764_status {
    NTASI_TAS2764_OK = 0,
    NTASI_TAS2764_ERR_ARGUMENT = -1,
    NTASI_TAS2764_ERR_CAPACITY = -2,
    NTASI_TAS2764_ERR_RATE = -3,       /* unsupported sample rate */
    NTASI_TAS2764_ERR_WIDTH = -4,      /* unsupported sample/slot width */
    NTASI_TAS2764_ERR_SLOT = -5,       /* TDM slot out of range */
    NTASI_TAS2764_ERR_SAFETY = -6,     /* a clamp would have been violated */
};

/* -- clamps (the whole point of this file) ------------------------------ */

/*
 * Clamp a requested DVC register value into [DVC_FLOOR, DVC_CHIP_MAX].
 * Louder-than-floor requests are raised to the floor (i.e. made quieter);
 * values above the chip maximum are lowered to it.  Cannot fail: there is no
 * input for which this returns something unsafe.
 */
uint8_t ntasi_tas2764_clamp_dvc(unsigned int requested);

/*
 * Clamp a requested analog gain *field* value (not a register value) into
 * [0, NTASI_TAS2764_AMP_GAIN_MAX].
 */
uint8_t ntasi_tas2764_clamp_amp_gain(unsigned int requested);

/*
 * Build the CHNL_0 register value for a gain field, preserving bits outside
 * [5:1] of `current`.  The gain is clamped first.
 */
uint8_t ntasi_tas2764_chnl0_value(uint8_t current, unsigned int gain_field);

/*
 * Audit a caller-built write script: returns NTASI_TAS2764_ERR_SAFETY if any
 * entry would write page 0 register 0x1a below the floor, or page 0 register
 * 0x03 with a gain field above the ceiling, or would apply either of the two
 * quirk sequences Asahi ships disabled (page 1 reg 0x47, and page 0 reg 0x07).
 * This is the belt-and-braces check the driver runs on every script before it
 * touches I2C, so a future edit cannot smuggle an unsafe write past the
 * builder.
 */
int ntasi_tas2764_audit_script(const struct ntasi_tas2764_write *writes, size_t count);

/*
 * Variant of ntasi_tas2764_audit_script() for speaker-protection supervised
 * paths (live speakerguardd v2 lease + voicing/ATSP protection), enforcing
 * `dvc_floor` (0..NTASI_TAS2764_DVC_CHIP_MAX) alongside all gain/quirk rules.
 */
int ntasi_tas2764_audit_script_floor(const struct ntasi_tas2764_write *writes, size_t count,
                                     unsigned int dvc_floor);

/* -- encoders ----------------------------------------------------------- */

/* TDM_CFG0 rate bits for 44100/48000/88200/96000 (tas2764.c:312-347). */
int ntasi_tas2764_rate_bits(uint32_t sample_rate, uint8_t *out);

/* TDM_CFG2 RXW (word width) for 16/24/32 (tas2764.c:272-300). */
int ntasi_tas2764_word_width_bits(uint32_t bits, uint8_t *out);

/* TDM_CFG2 RXS (slot size) for 16/24/32 (tas2764.c:502-514). */
int ntasi_tas2764_slot_width_bits(uint32_t bits, uint8_t *out);

/* TDM_CFG3 = (right << 4) | left (tas2764.c:496). Rejects slots >= slots or
 * >= 16, mirroring tas2764_set_dai_tdm_slot()'s own range checks. */
int ntasi_tas2764_tdm_cfg3(uint8_t left_slot, uint8_t right_slot, uint32_t slots,
                           uint8_t *out);

/*
 * SDOUT idle-slot zero-fill bytes.  Mirrors tas2764_write_sdout_zero_mask()
 * (tas2764.c:364-392): the 24-bit mask is cropped to `bclk_ratio / 8` slots
 * and emitted LSB-byte-first into SDOUT_HIZ_1..4.
 */
void ntasi_tas2764_sdout_zero_bytes(uint32_t mask, uint32_t bclk_ratio, uint8_t out[4]);

/* -- brown-out protection presets (tas2764.c:586-590) ------------------- */

#define NTASI_TAS2764_BOP_PRESET_COUNT 24u
extern const uint8_t ntasi_tas2764_bop_presets[NTASI_TAS2764_BOP_PRESET_COUNT];

/* -- Apple quirk sequences Asahi *enables* (ENABLED_APPLE_QUIRKS 0x3f) --- */

#define NTASI_TAS2764_ENABLED_QUIRKS 0x3Fu
#define NTASI_TAS2764_QUIRK_WRITE_COUNT 22u
extern const struct ntasi_tas2764_write
    ntasi_tas2764_quirk_writes[NTASI_TAS2764_QUIRK_WRITE_COUNT];

/* -- the init script builder -------------------------------------------- */

struct ntasi_tas2764_init_params {
    const struct ntasi_tas2764_amp_desc *amp;
    uint32_t sample_rate;   /* 44100 / 48000 / 88200 / 96000 */
    uint32_t sample_width;  /* 16 / 24 / 32 */
    uint32_t slot_width;    /* 16 / 24 / 32 -- 32 on this machine */
    uint32_t slots;         /* frame slot count */
    uint32_t bclk_ratio;    /* 256 for the speaker array frontend */
    unsigned int amp_gain;  /* requested; clamped to AMP_GAIN_MAX */
    unsigned int dvc;       /* requested; clamped to >= DVC_FLOOR */
    bool enable_sense;      /* program TDM_CFG5/6 from the amp descriptor */
    bool apply_quirks;      /* SN012776 quirk set (indices 0..5) */
};

/*
 * Emit the complete post-reset initialisation sequence for one amplifier.
 *
 * Ordering is fixed and safety-relevant (see the header comment):
 *   1. page 0 select
 *   2. SW_RST
 *   3. *** CLAMPS: CHNL_0 gain, then DVC ***
 *   4. PWR_CTRL = SHUTDOWN (with I/V sense powered down)
 *   5. interrupt masks
 *   6. I/V sense slots
 *   7. BOP_SRC + 24 BOP preset bytes
 *   8. quirks 0..5
 *   9. ASI1 Sel, HPF corner (800 Hz tweeters / 2 Hz woofers), OCE retry
 *  10. TDM format/rate/width/slot registers
 *  11. SDOUT zero-fill mask, if the amp has one
 *
 * The part is left in SHUTDOWN.  Nothing here unmutes and nothing here starts
 * audio; that is deliberate.
 *
 * `*out_count` receives the number of writes emitted.  Returns
 * NTASI_TAS2764_ERR_CAPACITY without touching `out` if `capacity` is too
 * small, and never emits a write that ntasi_tas2764_audit_script() would
 * reject.
 */
int ntasi_tas2764_build_init_script(const struct ntasi_tas2764_init_params *params,
                                    struct ntasi_tas2764_write *out, size_t capacity,
                                    size_t *out_count);

/*
 * Bring one amplifier out of SHUTDOWN, in the two separable steps the hardware
 * actually has.
 *
 * ==========================================================================
 * WHY THESE ARE TWO FUNCTIONS AND NOT ONE
 * ==========================================================================
 * `SHUTDOWN`, `MUTE` and `ACTIVE` differ in two independent ways, and the
 * thing this driver needs most is the combination that sits between them:
 * powered and clocked, I/V sense running, output silent.
 *
 *   ntasi_tas2764_build_sense_arm_script()   -> MUTE,   sense powered UP
 *   ntasi_tas2764_build_output_enable_script() -> ACTIVE, sense powered UP
 *
 * Until an amplifier leaves SHUTDOWN its I/V sense ADCs are off and the
 * twelve-channel sense stream is exactly zero, so the thermal model runs on
 * nothing. The first function is what changes that, and it makes no sound: it
 * is the state in which the sense path, the DART mapping, the ring accounting
 * and the channel map can all be checked against real hardware before anything
 * is ever driven.
 *
 * The second function is the only one in this file that can produce an audible
 * result, which is why the driver gates it on a render authorisation token and
 * this one on nothing but the amplifier being initialised.
 *
 * Both re-emit the DVC clamp before touching PWR_CTRL. Whatever attenuation
 * the caller asks for, it is clamped to the floor first, so a part cannot
 * enter MUTE or ACTIVE louder than the supervisor's current verdict even if
 * the caller's arithmetic is wrong. Both preserve BOP_SRC, which the init
 * script sets and which selects the brown-out protection source.
 *
 * Ordering, and the delays the caller must insert:
 *
 *   sense arm:      DVC, then SHUTDOWN -> MUTE.  Sleep 2-3 ms afterwards for
 *                   the sense ADCs to settle.
 *   output enable:  DVC, then MUTE -> ACTIVE.  Sleep 6-7 ms afterwards for the
 *                   output ramp, mirroring the shutdown script's own ramp.
 *
 * Going straight from SHUTDOWN to ACTIVE is not offered. The output stage
 * ramps between MUTE and ACTIVE and skipping MUTE puts a step into the voice
 * coil, which is exactly the excursion event the rest of this file exists to
 * avoid.
 */
int ntasi_tas2764_build_sense_arm_script(unsigned int dvc,
                                         struct ntasi_tas2764_write *out,
                                         size_t capacity, size_t *out_count);

int ntasi_tas2764_build_output_enable_script(unsigned int dvc,
                                             struct ntasi_tas2764_write *out,
                                             size_t capacity, size_t *out_count);

/*
 * Protected output-enable script for speakerguardd v2 supervised paths where
 * an active thermal/excursion lease allows a lower attenuation floor than the
 * unprotected -20 dB bring-up ceiling.
 */
int ntasi_tas2764_build_output_enable_script_floor(unsigned int dvc,
                                                   unsigned int dvc_floor,
                                                   struct ntasi_tas2764_write *out,
                                                   size_t capacity, size_t *out_count);

/*
 * Build the mute/shutdown transition script.  tas2764 requires ordered steps
 * with delays between them; this returns the register writes and the caller
 * inserts the delays named in the comments:
 *   ACTIVE -> MUTE, sleep 6-7 ms (output ramp), MUTE -> SHUTDOWN, sleep 2-3 ms.
 */
int ntasi_tas2764_build_shutdown_script(struct ntasi_tas2764_write *out, size_t capacity,
                                        size_t *out_count);

/* Decode INT_LTCH0 (page 0, 0x49) into a human-readable fault name, or NULL
 * if `bit` is not a defined fault. tas2764.c's own strings. */
const char *ntasi_tas2764_latched_fault_name(unsigned int bit);

/*
 * Die temperature from the TEMP register (page 0, 0x56).  tas2764.c reads it
 * as `raw - 93` degrees Celsius, with raw == 0 meaning "no reading yet".
 * Returns false when raw == 0.
 */
bool ntasi_tas2764_temp_celsius(uint8_t raw, int *out_celsius);

#endif /* NTASI_APPLE_TAS2764_CORE_H */
