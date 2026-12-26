/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_T8142_CORE_H
#define NTASI_APPLE_AOP_T8142_CORE_H

/*
 * Apple T8142 / J813 (13-inch MacBook Air, M5) AOP audio: the pure-C
 * differences from the T8152 / J804 core it is layered on. No MMIO, no WDK,
 * no floating point.
 *
 * What is the same as J804 (and therefore lives in AppleAopT8152Core): the
 * RTKit / setup-port / AFK / EPIC protocol, the AOPAudioService calls
 * (attach, pw0/pwrd, output mute), the CS42L84 scripts (DSP_A + IB_NF,
 * 64 BCLKs, DAC hard-capped at 0 dB), the 16 MiB arena layout and the
 * SN012776 init script body.
 *
 * What differs, from Aurora Linux t8142-j813-audio.dtsi, t8142-peripherals.dtsi,
 * sound/soc/apple/t8152_aop_audio.rs (HW_CFG_T8142), drivers/dma/apple-admac.c
 * (t8140 "evolved" layout), sound/soc/codecs/tas2764.c (ti,bclk-ratio = 250)
 * and the J813 ADT:
 *   - the AOP's mailboxes are ASC v4 (A2I/I2A control words, FULL/EMPTY bits),
 *     both the RTKit one (ASC + 0x8000) and the setup port (0x3d067c000);
 *   - the setup port's EPMAP names the service endpoints (0x04, 0x20, 0x23,
 *     0x32 on J813) instead of J804's fixed five;
 *   - admac-base-ns (0x393800000) and admac-leap-s (proxy 0x3d3200000) use
 *     the t8140 channel blocks: TX at 0x8000, RX at 0xc000, 0x200 apart,
 *     carveouts in 2 KiB blocks of the SRAM the controller reports;
 *   - jack cout/cin on base-ns TX2/RX2, speakers on TX0 with their V/I sense
 *     on RX0 (8 x 16-bit), the microphone array on leap-s RX0;
 *   - the serializer (MCA0..5) and LEAP leaves are the AP's to power after
 *     the service's pw0;
 *   - four SN012776 (0x38 LW, 0x3b RW, 0x39 LT, 0x3c RT) on a 250-BCLK frame;
 *   - the jack codec's reset is NUB GPIO 18, amp shutdown AP GPIO 151.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleAopT8152Core.h"

/* ======================================================================== */
/*  _CRS ABI (Mu J813BoardPkg AUDIO.asl, ACPI\AURA8157)                     */
/* ======================================================================== */

#define NTASI_T8142_ASC_PHYS_BASE        0x390600000ULL
/* Indices 0..11 keep J804's meaning; J813 adds the NUB GPIO window. */
#define NTASI_T8142_RES_NUB_GPIO         12u /* 0x3881f0048 (4): jack reset pin 18 */
#define NTASI_T8142_RES_COUNT            13u

/* ======================================================================== */
/*  Handoff extension (struct j804_audio_handoff ext_* fields)              */
/* ======================================================================== */

#define J813_AUDIO_EXT_MAGIC             0x5458334Au /* "J3XT" */
#define J704_AUDIO_BOARD_ID              0x22u
#define J813_AUDIO_BOARD_ID              0x24u
#define J815_AUDIO_BOARD_ID              0x26u
#define J813_AUDIO_FLAG_DCBLK_VALID      (1u << 8) /* ext_amp_dcblk from the ADT */

/* Base validation plus: T8142 extension (J813 4-amp, J815/J704 6-amp), page-aligned leap DVA. */
int ntasi_t8142_handoff_validate(const struct j804_audio_handoff *h,
                                 uint64_t mapped_arena_size);

/* The DVA admac-leap-s rings are addressed at (dva_sid0_base when unset). */
uint64_t ntasi_t8142_handoff_leap_dva(const struct j804_audio_handoff *h);

/* ======================================================================== */
/*  ASC v4 mailboxes                                                        */
/* ======================================================================== */

/* RTKit mailbox, offsets from its _CRS window (AOP ASC + 0x8000). */
#define NTASI_T8142_MBOX_A2I_CTRL        0x110u
#define NTASI_T8142_MBOX_I2A_CTRL        0x114u
#define NTASI_T8142_MBOX_SEND0           0x800u
#define NTASI_T8142_MBOX_SEND1           0x808u
#define NTASI_T8142_MBOX_RECV0           0x830u
#define NTASI_T8142_MBOX_RECV1           0x838u

/* Setup port (ADT aop-exclave-mailbox, 0x3d067c000, not arm-io translated). */
#define NTASI_T8142_SETUP_A2I_CTRL       0x000u
#define NTASI_T8142_SETUP_I2A_CTRL       0x004u
#define NTASI_T8142_SETUP_SEND0          0x180u
#define NTASI_T8142_SETUP_SEND1          0x188u
#define NTASI_T8142_SETUP_RECV0          0x1B0u
#define NTASI_T8142_SETUP_RECV1          0x1B8u

#define NTASI_T8142_MBOX_CTRL_FULL       (1u << 16)
#define NTASI_T8142_MBOX_CTRL_EMPTY      (1u << 17)

static inline bool ntasi_t8142_mbox_rx_ready(uint32_t i2a_ctrl)
{
    return (i2a_ctrl & NTASI_T8142_MBOX_CTRL_EMPTY) == 0u;
}

static inline bool ntasi_t8142_mbox_tx_ready(uint32_t a2i_ctrl)
{
    return (a2i_ctrl & NTASI_T8142_MBOX_CTRL_FULL) == 0u;
}

/* RTKit wake: SET_IOP_PWR_STATE(INIT) on endpoint 0, as Linux rtkit_wake. */
#define NTASI_T8142_RTKIT_WAKE           ((6ULL << 52) | 0x220ULL)

/* ======================================================================== */
/*  Setup-port endpoint map (Linux aop.rs setup_epmap_endpoints)            */
/* ======================================================================== */

#define NTASI_T8142_SETUP_MAX_EPS        16u

struct ntasi_t8142_setup_eps {
    uint8_t  ep[NTASI_T8142_SETUP_MAX_EPS];
    uint32_t count;
    uint32_t ready_mask;  /* bit k: ep[k] got its ring pages */
    bool     map_done;    /* the fragment with bit 51 arrived */
};

void ntasi_t8142_setup_init(struct ntasi_t8142_setup_eps *s);
/* Record one EPMAP fragment (management endpoint 0 never counted). */
int  ntasi_t8142_setup_epmap(struct ntasi_t8142_setup_eps *s, uint64_t word);
void ntasi_t8142_setup_mark_ready(struct ntasi_t8142_setup_eps *s, uint8_t ep);
/* Map complete and every announced endpoint (system ones too) has rings. */
bool ntasi_t8142_setup_all_ready(const struct ntasi_t8142_setup_eps *s);

/* ======================================================================== */
/*  PMGR and GPIO                                                           */
/* ======================================================================== */

/* Main PMGR page 0x380700000; the _CRS window starts at +0x350. */
#define NTASI_T8142_PMGR_G0_PS_I2C1      0x350u
#define NTASI_T8142_PMGR_G0_PS_I2C3      0x360u

/* AOP PMGR page 0x388284000 (_CRS window 5). */
#define NTASI_T8142_PMGR_AOP_BASE_NS_A   0x0F8u /* RO: the firmware raises it with pw0 */
#define NTASI_T8142_PMGR_AOP_LEAP_MCA    0x100u
#define NTASI_T8142_PMGR_AOP_MCA0_M      0x108u
#define NTASI_T8142_PMGR_AOP_LEAP_S_A    0x140u
#define NTASI_T8142_PMGR_AOP_LEAP_RX0    0x150u
#define NTASI_T8142_MCA_COUNT            6u

/* Offset of AUDIO_MCAn_M, 0 for n out of range. */
uint32_t ntasi_t8142_pmgr_mca_offset(uint32_t n);

/* pinctrl_ap 0x39a000000 (window +0x190..+0x25f) */
#define NTASI_T8142_GPIO_JACK_IRQ        100u /* RO */
#define NTASI_T8142_GPIO_AMP_IRQ         150u /* RO */
#define NTASI_T8142_GPIO_AMP_SDZ         151u /* RW: shared SN012776 shutdown */
/* pinctrl_nub 0x3881f0000 (window +0x48) */
#define NTASI_T8142_NUB_GPIO_JACK_RESET  18u  /* RW: CS42L84 reset */

bool ntasi_t8142_ap_gpio_can_read(uint32_t pin);
bool ntasi_t8142_ap_gpio_can_write(uint32_t pin);
bool ntasi_t8142_nub_gpio_can_write(uint32_t pin);

/* ======================================================================== */
/*  t8140 "evolved" ADMAC                                                   */
/* ======================================================================== */

#define NTASI_T8142_CH_SPKR_TX           0u /* base-ns TX0 */
#define NTASI_T8142_CH_SENSE_RX          1u /* base-ns RX0 */
#define NTASI_T8142_CH_COUT_TX           4u /* base-ns TX2 */
#define NTASI_T8142_CH_CIN_RX            5u /* base-ns RX2 */
#define NTASI_T8142_CH_HPAI_RX           1u /* leap-s RX0 */

/* SRAM carveout block per channel (2 KiB blocks, per direction). */
#define NTASI_T8142_BLOCK_SPKR           0u
#define NTASI_T8142_BLOCK_COUT           1u
#define NTASI_T8142_BLOCK_SENSE          0u
#define NTASI_T8142_BLOCK_CIN            1u
#define NTASI_T8142_BLOCK_HPAI           0u

#define NTASI_T8142_ADMAC_UNK28          0x0028u
#define NTASI_T8142_ADMAC_UNK2C          0x002Cu
#define NTASI_T8142_ADMAC_UNK28_VAL      0x00200000u
#define NTASI_T8142_ADMAC_SRAM_BLOCK     0x800u
#define NTASI_T8142_ADMAC_BAD_WORD       0xFFFFFFFFu

/* Frame geometry of the firmware's streams. */
#define NTASI_T8142_SPKR_SLOTS           4u
#define NTASI_T8142_SPKR_FRAME_BYTES     16u /* 4 x s32 */
#define NTASI_T8142_SENSE_CHANNELS       8u
#define NTASI_T8142_SENSE_FRAME_BYTES    16u /* 8 x s16 */

#define NTASI_T8142_J815_AMP_COUNT       6u
#define NTASI_T8142_J815_SPKR_SLOTS      6u
#define NTASI_T8142_J815_SPKR_FRAME_BYTES 24u /* 6 x s32 */
#define NTASI_T8142_J815_SENSE_CHANNELS  12u
#define NTASI_T8142_J815_SENSE_FRAME_BYTES 24u /* 12 x s16 */

uint32_t ntasi_t8142_admac_chan_base(uint32_t ch);
/* CHAN_SRAM_CARVEOUT word for 2 KiB block @block of an SRAM of @sram_size_word. */
int      ntasi_t8142_admac_carveout_word(uint32_t block, uint32_t sram_size_word,
                                         uint32_t *out_word);
/* BUS_WIDTH low byte: word size 1/2/4 bytes, frame window 0/1, 2 or 4 words. */
uint32_t ntasi_t8142_admac_bus_width(uint32_t word_bytes, uint32_t frame_words);
/* FIFOCTL: limit 0x30 words, threshold 0x18 words (Linux admac_program_config). */
uint32_t ntasi_t8142_admac_fifoctl_word(uint32_t word_bytes);

/* ======================================================================== */
/*  J813 four SN012776                                                      */
/* ======================================================================== */

#define NTASI_T8142_AMP_COUNT            4u
#define NTASI_T8142_TAS2764_REG_CLK_CFG  NTASI_T8152_TAS2764_REG_CLK_CFG
#define NTASI_T8142_AMP_CLK_CFG_250      0x30u /* 250 BCLKs per frame */
#define NTASI_T8142_TDM_CFG0_FIXED_RATIO NTASI_T8152_TDM_CFG0_FIXED_RATIO

/* ADT speaker-config order: 0x38 left woofer, 0x3b right woofer, 0x39 left
 * tweeter, 0x3c right tweeter; playback slots 0..3, V/I in 8-bit slots. */
extern const struct ntasi_tas2764_amp_desc
    ntasi_t8142_j813_amps[NTASI_T8142_AMP_COUNT];

/* J815 ADT speaker-config order (Linux t8142-j815.dts / macaudio_j815_cfg):
 * 0x38 LW1, 0x3b RW1, 0x39 LT, 0x3c RT, 0x3a LW2, 0x3d RW2; slots 0..5. */
extern const struct ntasi_tas2764_amp_desc
    ntasi_t8142_j815_amps[NTASI_T8142_J815_AMP_COUNT];

/* J704 (MacBook Pro 14" M5, T8142) ADT speaker-config order (MBP layout):
 * 0x38 LW1, 0x3b RW1, 0x39 LW2, 0x3c RW2, 0x3a LT, 0x3d RT; slots 0..5. */
extern const struct ntasi_tas2764_amp_desc
    ntasi_t8142_j704_amps[NTASI_T8142_J815_AMP_COUNT];

struct ntasi_t8142_amp_init_params {
    uint32_t amp_index;       /* 0..(amp_count-1) in ADT speaker-config order */
    uint32_t amp_count;       /* 0 or 4 = J813, 6 = J815/J704 */
    unsigned int amp_gain;    /* clamped <= 15 */
    unsigned int dvc;         /* always emitted as the 0xc8 resting value */
    const uint8_t *bop_config;/* 24 bytes, or NULL for the preset */
    const uint8_t *tx_zd;     /* 8 bytes, or NULL (idle slots left hi-Z) */
    bool    dc_blk_valid;     /* ADT amp-dcblocker-config present */
    uint8_t dc_blk[2];
    uint32_t board_id;        /* optional: J704_AUDIO_BOARD_ID selects MBP 6-amp map */
};

/* J804's script body with J813's amp, DC blockers and fixed 250-BCLK ratio.
 * The DVC is always the locked resting value; audited before return. */
int ntasi_t8142_build_amp_init_script(const struct ntasi_t8142_amp_init_params *params,
                                      struct ntasi_tas2764_write *out,
                                      size_t capacity, size_t *out_count);

/*
 * The J813 speaker authorisation gate: SpeakerAudible must be exactly 1 and
 * the ADT's bop-config must have reached the amps. This is only the opt-in
 * half; hardware output additionally requires an active, non-lapsed audible
 * speakerguardd v2 lease (AppleMcaSgv2Core) and untripped amp watchdog.
 */
bool ntasi_t8142_speaker_output_permitted(uint32_t speaker_audible_reg, bool bop_valid);

/*
 * Convert a speakerguardd v2 ceiling (centi-dB, <= 0, 50 cdB/step on SN012776)
 * into a raw DVC register value clamped to [max(dvc_floor, DVC_FLOOR), DVC_LOCKED].
 * Rounds toward quieter attenuation when not an exact 0.5 dB step.
 */
uint8_t ntasi_t8142_dvc_for_ceiling(int32_t ceiling_cdb, uint32_t dvc_floor);

/* Host 4-channel PCM (LW, RW, LT, RT; 16/24/32-bit) -> 4 x s32 S24_LE TDM words. */
void ntasi_t8142_convert_4ch_to_spkr_frames(const uint8_t *src, int32_t *dst_4ch_s32,
                                            size_t frames, uint32_t src_bits);

/* Host 6-channel PCM (LW1, RW1, LT, RT, LW2, RW2; 16/24/32-bit) -> 6 x s32 S24_LE TDM words. */
void ntasi_t8142_convert_6ch_to_spkr_frames(const uint8_t *src, int32_t *dst_6ch_s32,
                                            size_t frames, uint32_t src_bits);

/* Host stereo PCM (16/24/32-bit) -> 4 x s32 slots L, R, L, R (fallback). */
void ntasi_t8142_convert_to_spkr_frames(const uint8_t *src, int32_t *dst_4ch_s32,
                                        size_t frames, uint32_t src_bits);

#endif /* NTASI_APPLE_AOP_T8142_CORE_H */
