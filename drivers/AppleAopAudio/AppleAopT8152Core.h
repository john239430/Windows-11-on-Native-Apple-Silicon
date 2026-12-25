/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_T8152_CORE_H
#define NTASI_APPLE_AOP_T8152_CORE_H

/*
 * Apple T8152 / J804 (M6 MacBook Pro) AOP audio pure-C core, host-testable seam.
 *
 * No MMIO, no WDK dependency, no floating-point instructions.
 *
 * Covers the locked Aura + Mu -> AppleAopAudio ABI contract and every pure-data
 * wire/register/safety calculation for J804:
 *   - struct j804_audio_handoff validation and 16 MiB DMA arena layout
 *     (DVA_SID0 for AOP/ADMACs, DVA_SID1 for aop_setup_mbox)
 *   - Counted-FIFO split 64-bit mailbox status decode (ntasi_asc_hw_v8)
 *   - Setup-port handshake message encoding/decoding (SID1 TX/RX rings)
 *   - EPIC v2/v4 AudioGetDeviceProp, timestamped PowerRequest (24 MHz),
 *     OutputMute (prop 700), and FourCC device IDs ('hpai', 'spkr', 'cout', 'cin ')
 *   - PMGR power-state active/auto-PM predicate
 *   - Paged ADMAC (admac_leap_s & admac_base_ns) register offsets, slice
 *     carveouts, FIFOCTL, bus width, mutual-exclusion allocator
 *   - Strict pinctrl_ap GPIO allowlist (RO: 166/192/193/203; RW: 202/204)
 *   - J804 6x SN012776 amplifier table & NB_IF init script builder (with
 *     clamps FIRST, DC_BLK1=0x41, 800 Hz tweeter HPF, 24-byte bop_config,
 *     and mandatory ntasi_tas2764_audit_script verification)
 *   - J804 AppleSpeakerSafetyCore speaker configs (vs_chan=2*i, is_chan=2*i+1)
 *   - J804 CS42L84 DSP_A + IB_NF init, playback, capture, and DAC volume
 *     (hard-capped <= 0 dB) script builders + auditor
 *   - Pure-integer sample format converters (NO FPU/NEON instructions!)
 *   - Render packet index verdict (32-bit wrap-safe)
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleAopAudioCore.h"
#include "../AppleMcaAudio/AppleTas2764Core.h"
#include "../AppleMcaAudio/AppleCs42l84Core.h"
#include "../AppleMcaAudio/AppleSpeakerSafetyCore.h"

/* ======================================================================== */
/*  Locked _CRS ABI & Handoff Page                                          */
/* ======================================================================== */

#define NTASI_T8152_ASC_PHYS_BASE        0x310600000ULL
#define NTASI_T8152_RES_ASC              0u  /* 0x310600000 (0x4000)   */
#define NTASI_T8152_RES_AOP_MBOX         1u  /* 0x310740080 (0x80)     */
#define NTASI_T8152_RES_SETUP_MBOX       2u  /* 0x350750180 (0x80)     */
#define NTASI_T8152_RES_ADMAC_LEAP_S     3u  /* 0x353100000 (0xA4000)  */
#define NTASI_T8152_RES_ADMAC_BASE_NS    4u  /* 0x313900000 (0xB4000)  */
#define NTASI_T8152_RES_PMGR_G1          5u  /* 0x308284000 (0x4000)   */
#define NTASI_T8152_RES_I2C1             6u  /* 0x331014000 (0x4000)   */
#define NTASI_T8152_RES_I2C3             7u  /* 0x33101C000 (0x4000)   */
#define NTASI_T8152_RES_PMGR_G0          8u  /* 0x300700000 (0x4000)   */
#define NTASI_T8152_RES_PINCTRL_AP       9u  /* 0x31A000000 (0x4000)   */
#define NTASI_T8152_RES_HANDOFF          10u /* 0xF70008000 (0x4000)   */
#define NTASI_T8152_RES_ARENA            11u /* 0xF80000000 (0x1000000)*/
#define NTASI_T8152_RES_COUNT            12u

/* Handoff page ABI (Aura + Mu -> AppleAopAudio). */
#define J804_AUDIO_HANDOFF_MAGIC         0x5541384Au /* "J8AU" */
#define J804_AUDIO_HANDOFF_VERSION       1u
#define J804_AUDIO_FLAG_MIC_READY        (1u << 0)
#define J804_AUDIO_FLAG_JACK_READY       (1u << 1)
#define J804_AUDIO_FLAG_SPKR_READY       (1u << 2)
#define J804_AUDIO_FLAG_BOP_VALID        (1u << 3)
#define J804_AUDIO_FLAG_SENSOR_CAL_VALID (1u << 4)

#define J804_AOP_CAL_MAX_BYTES           128u

struct j804_aop_cal_slot {
    uint32_t len;
    uint8_t  data[J804_AOP_CAL_MAX_BYTES];
};

struct j804_audio_handoff {
    uint32_t magic;
    uint32_t version;
    uint32_t flags;
    uint32_t speaker_id;
    uint64_t arena_ipa;
    uint64_t arena_pa;
    uint64_t arena_size;
    uint64_t dva_sid0_base;    /* 0x11000000000ULL */
    uint64_t dva_sid1_base;    /* 0x20000000000ULL */
    uint32_t amp_gain_max;     /* 15 (+18.5 dBV) */
    uint32_t dvc_floor;        /* 40 (-20.0 dB) */
    uint8_t  bop_config[24];
    uint8_t  amp_tx_zd[6][8];
    uint32_t speaker_config_len;
    uint32_t reserved0;
    uint8_t  speaker_config[64];
    /* Appended AOP IMU factory calibration blobs (bits 0..2 accel, 3..5 gyro). */
    uint32_t sensor_cal_mask;
    uint32_t reserved1;
    struct j804_aop_cal_slot accel_cal[3];
    struct j804_aop_cal_slot gyro_cal[3];
    /*
     * Board extension (offset 1008). J804's Aura zero-fills the page and never
     * writes it; the J813 Aura (hv_audio_j813.c) sets ext_magic to
     * J813_AUDIO_EXT_MAGIC. Layout is append-only and mirrored there.
     */
    uint32_t ext_magic;
    uint32_t ext_board_id;
    uint64_t ext_dva_leap_base;     /* admac-leap-s stream DVA; 0 = dva_sid0_base */
    uint32_t ext_amp_count;
    uint8_t  ext_amp_dcblk[4];      /* ADT amp-dcblocker-config: DC_BLK0, DC_BLK1 */
    uint32_t ext_dart_mapped_mask;  /* bit n: the n-th Aura stream got the arena */
    uint32_t ext_dart_protect;
    uint32_t ext_dart_tcr[4];
    uint32_t ext_dart_ttbr[4];
};

/* Validate the handoff block. Fails closed on bad magic/version/arena/floor. */
int ntasi_t8152_handoff_validate(const struct j804_audio_handoff *h,
                                 uint64_t mapped_arena_size);

/* ======================================================================== */
/*  16 MiB DMA Arena Partitioning (16 KiB aligned)                          */
/* ======================================================================== */

#define NTASI_T8152_PAGE_SIZE            0x4000u     /* 16 KiB */
#define NTASI_T8152_ARENA_MIN_SIZE       0x01000000u /* 16 MiB */

#define NTASI_T8152_ARENA_SETUP_OFF      0x00000000u /* 1 MiB, SID1 */
#define NTASI_T8152_ARENA_SETUP_SIZE     0x00100000u

#define NTASI_T8152_ARENA_RTKIT_OFF      0x00100000u /* 3 MiB, SID0 */
#define NTASI_T8152_ARENA_RTKIT_SIZE     0x00300000u

#define NTASI_T8152_ARENA_HPAI_OFF       0x00400000u /* 1 MiB, SID0 */
#define NTASI_T8152_ARENA_HPAI_SIZE      0x00100000u

#define NTASI_T8152_ARENA_SPKR_OFF       0x00500000u /* 2 MiB, SID0 */
#define NTASI_T8152_ARENA_SPKR_SIZE      0x00200000u

#define NTASI_T8152_ARENA_SENSE_OFF      0x00700000u /* 2 MiB, SID0 */
#define NTASI_T8152_ARENA_SENSE_SIZE     0x00200000u

#define NTASI_T8152_ARENA_COUT_OFF       0x00900000u /* 2 MiB, SID0 */
#define NTASI_T8152_ARENA_COUT_SIZE      0x00200000u

#define NTASI_T8152_ARENA_CIN_OFF        0x00B00000u /* 2 MiB, SID0 */
#define NTASI_T8152_ARENA_CIN_SIZE       0x00200000u

#define NTASI_T8152_ARENA_SENSORS_OFF    0x00D00000u /* 1 MiB, SID0 (AOP sensor rings) */
#define NTASI_T8152_ARENA_SENSORS_SIZE   0x00100000u

struct ntasi_t8152_bump_alloc {
    uint32_t base_offset;
    uint32_t capacity;
    uint32_t cursor;
    uint64_t dva_base;
};

void ntasi_t8152_bump_init(struct ntasi_t8152_bump_alloc *a, uint32_t base_offset,
                           uint32_t capacity, uint64_t dva_base);
int  ntasi_t8152_bump_alloc(struct ntasi_t8152_bump_alloc *a, uint32_t size,
                            uint32_t guard_bytes, uint32_t *out_offset,
                            uint64_t *out_dva);

/* ======================================================================== */
/*  Counted-FIFO Split 64-bit Mailbox (ntasi_asc_hw_v8)                     */
/* ======================================================================== */

#define NTASI_T8152_MBOX_RECV0           0x00u /* u64 low  */
#define NTASI_T8152_MBOX_RECV1           0x08u /* u64 high */
#define NTASI_T8152_MBOX_SEND0           0x10u /* u64 low  */
#define NTASI_T8152_MBOX_SEND1           0x18u /* u64 high */
#define NTASI_T8152_MBOX_CTRL            0x20u /* u32      */

#define NTASI_T8152_MBOX_RX_COUNT_MASK   0x0000000Fu
#define NTASI_T8152_MBOX_TX_FREE_MASK    0x00000F00u
#define NTASI_T8152_MBOX_TX_FREE_SHIFT   8u

static inline uint32_t ntasi_t8152_mbox_rx_count(uint32_t ctrl)
{
    return ctrl & NTASI_T8152_MBOX_RX_COUNT_MASK;
}

static inline uint32_t ntasi_t8152_mbox_tx_free(uint32_t ctrl)
{
    return (ctrl & NTASI_T8152_MBOX_TX_FREE_MASK) >> NTASI_T8152_MBOX_TX_FREE_SHIFT;
}

/* ======================================================================== */
/*  Setup-Port Protocol (aop_setup_mbox, SID1)                              */
/* ======================================================================== */

#define NTASI_T8152_SETUP_PWR_INIT       ((0x0BULL << 52) | 0x220ULL)
#define NTASI_T8152_SETUP_HELLO_ACK      ((0x02ULL << 52) | 0x000C000CULL)
#define NTASI_T8152_SETUP_OPC_RING_REQ   0x12u
#define NTASI_T8152_SETUP_RX_ENTRY_BYTES 16u

/* Compute RX page count for a setup-port opcode 0x12 request. */
uint32_t ntasi_t8152_setup_rx_pages(uint32_t count);

/* Encode the 3 reply words for a setup-port opcode 0x12 buffer request. */
int ntasi_t8152_setup_build_ring_reply(uint64_t tx_dva, uint64_t rx_dva,
                                       uint32_t rx_pages, uint64_t out_msgs[3]);

/* ======================================================================== */
/*  AOP Audio EPIC Extensions (T8152: 'hpai', 'spkr', 'cout', 'cin ')       */
/* ======================================================================== */

#define NTASI_T8152_AFK_AUDIO_EP_DEFAULT 0x22u

#define NTASI_AOP_CALLTYPE_AUDIO_GET_PROP 0xC3000004u

#define NTASI_AOP_PROP_POWER_STATE       200u
#define NTASI_AOP_PROP_OUTPUT_MUTE       700u

#define NTASI_AOP_DEV_SPKR               0x73706B72u /* "spkr" */
#define NTASI_AOP_DEV_COUT               0x636F7574u /* "cout" */
#define NTASI_AOP_DEV_CIN                0x63696E20u /* "cin " */

#define NTASI_AOP_POWER_STATE_PW0        0x70773020u /* "pw0 " */
#define NTASI_AOP_RET_BUSY               0xE00002D5u /* busy status */

#define NTASI_T8152_AOP_TIMEBASE_HZ      24000000ULL

#define NTASI_T8152_GET_PROP_LEN         52u
#define NTASI_T8152_POWER_REQ_LEN        48u
#define NTASI_T8152_POWER_REQ_MSG_LEN    (NTASI_AOP_SET_PROP_PROLOGUE + NTASI_T8152_POWER_REQ_LEN)
#define NTASI_T8152_MUTE_MSG_LEN         (NTASI_AOP_SET_PROP_PROLOGUE + 4u)

/* Scale a counter (e.g. QPC) running at `freq_hz` into 24 MHz AOP ticks. */
int ntasi_t8152_aop_counter_ticks(uint64_t counter, uint64_t freq_hz,
                                  uint64_t *out_ticks);

/* Build an AudioGetDeviceProp(dev_id, modifier) wrapped-call buffer (52 bytes). */
int ntasi_t8152_build_get_prop(uint32_t dev_id, uint32_t modifier,
                               uint8_t *out, size_t capacity, size_t *out_length);

/* Parse a u32 property reply payload (after EPIC header, starting at retcode). */
int ntasi_t8152_parse_get_prop_u32(const struct ntasi_aop_epic_header *hdr,
                                   const uint8_t *payload, size_t payload_length,
                                   uint32_t *out_retcode, uint32_t *out_value);

/* Build a T8152 timestamped PowerRequest (48 bytes) and full SetDeviceProp (100 bytes). */
int ntasi_t8152_build_power_request(uint32_t dev_id, uint32_t sequence,
                                    uint64_t timestamp_24mhz, uint32_t state_fourcc,
                                    uint32_t param, uint8_t *out, size_t capacity,
                                    size_t *out_length);

int ntasi_t8152_build_power_message(uint32_t dev_id, uint32_t sequence,
                                    uint64_t timestamp_24mhz, uint32_t state_fourcc,
                                    uint32_t param, uint8_t *out, size_t capacity,
                                    size_t *out_length);

/* Build SetDeviceProp(dev_id, PROP_OUTPUT_MUTE, mute ? 1 : 0) (56 bytes). */
int ntasi_t8152_build_output_mute_message(uint32_t dev_id, bool mute,
                                          uint8_t *out, size_t capacity,
                                          size_t *out_length);

/* Build EPIC notify header with configurable sub_version (2 or 4). */
int ntasi_t8152_epic_build_notify(uint8_t sub_version, uint16_t seq, uint16_t subtype,
                                  uint16_t tag, uint32_t payload_length,
                                  uint8_t *out, size_t capacity);

/* ======================================================================== */
/*  PMGR & Allowlisted pinctrl_ap GPIO                                      */
/* ======================================================================== */

/* PMGR G1 offsets (0x308284000) */
#define NTASI_T8152_PMGR_G1_AUDIO_BASE_NS_A 0x3C0u /* RO */
#define NTASI_T8152_PMGR_G1_AUDIO_LEAP_S_A  0x4E0u /* RW */
#define NTASI_T8152_PMGR_G1_AUDIO_LEAP_RX2  0x560u /* RW */

/* PMGR G0 offsets (0x300700000) */
#define NTASI_T8152_PMGR_G0_PS_SIO       0x840u /* RO */
#define NTASI_T8152_PMGR_G0_PS_I2C1      0xCC0u /* RW */
#define NTASI_T8152_PMGR_G0_PS_I2C3      0xD00u /* RW */

#define NTASI_T8152_PMGR_TARGET_MASK     0x0000000Fu
#define NTASI_T8152_PMGR_ACTUAL_MASK     0x000000F0u
#define NTASI_T8152_PMGR_ACTUAL_SHIFT    4u
#define NTASI_T8152_PMGR_AUTO_PM         (1u << 28)
#define NTASI_T8152_PMGR_STATE_OFF       0x0u
#define NTASI_T8152_PMGR_STATE_ON        0xFu

/* True when actual == 0xF, or target == 0xF under auto-PM clock gating. */
bool ntasi_t8152_pmgr_is_on(uint32_t word);

/* Return word with target state set to ON (0xF) or OFF (0x0). */
uint32_t ntasi_t8152_pmgr_set_target(uint32_t current, bool power_on);

/* pinctrl_ap pin numbers (STRICT ALLOWLIST) */
#define NTASI_T8152_GPIO_SPKR_ID0        166u /* RO */
#define NTASI_T8152_GPIO_SPKR_ID1        192u /* RO */
#define NTASI_T8152_GPIO_AMP_IRQ         193u /* RO */
#define NTASI_T8152_GPIO_AMP_SDZ         202u /* RW: shared SN012776 SDZ */
#define NTASI_T8152_GPIO_JACK_IRQ        203u /* RO: CS42L84 IRQ */
#define NTASI_T8152_GPIO_JACK_RESET      204u /* RW: CS42L84 RESET */

#define NTASI_T8152_GPIO_DATA_BIT        0x00000001u
#define NTASI_T8152_GPIO_MODE_MASK       0x0000000Eu
#define NTASI_T8152_GPIO_MODE_OUT        0x00000002u /* mode 1 = output */
#define NTASI_T8152_GPIO_PERIPH_MASK     0x00000060u

bool ntasi_t8152_gpio_can_read(uint32_t pin);
bool ntasi_t8152_gpio_can_write(uint32_t pin);
uint32_t ntasi_t8152_gpio_offset(uint32_t pin);
uint32_t ntasi_t8152_gpio_output_word(uint32_t current, bool high);

/* ======================================================================== */
/*  Paged ADMAC (admac_leap_s & admac_base_ns)                              */
/* ======================================================================== */

/* Global ADMAC register offsets (matching AppleAdmacCore.h) */
#define NTASI_T8152_ADMAC_TX_START       0x0000u
#define NTASI_T8152_ADMAC_TX_STOP        0x0004u
#define NTASI_T8152_ADMAC_RX_START       0x0008u
#define NTASI_T8152_ADMAC_RX_STOP        0x000Cu
#define NTASI_T8152_ADMAC_CTL            0x0010u
#define NTASI_T8152_ADMAC_CTL_BIT6       (1u << 6)
#define NTASI_T8152_ADMAC_GLOBAL_INT(i)  (0x0050u + 4u * (i))
#define NTASI_T8152_ADMAC_UNK60          0x0060u
#define NTASI_T8152_ADMAC_IMPRINT        0x0090u
#define NTASI_T8152_ADMAC_TX_SRAM_SIZE   0x0094u
#define NTASI_T8152_ADMAC_RX_SRAM_SIZE   0x0098u
#define NTASI_T8152_ADMAC_FIFO_COMMIT    0x0104u

/* Per-channel page register offsets */
#define NTASI_T8152_ADMAC_CH_CTL         0x00u
#define NTASI_T8152_ADMAC_CH_CTL_RST     (1u << 0)
#define NTASI_T8152_ADMAC_CH_CONFIG      0x04u
#define NTASI_T8152_ADMAC_CH_INTSTATUS(i) (0x10u + 4u * (i))
#define NTASI_T8152_ADMAC_CH_INTMASK(i)  (0x20u + 4u * (i))
#define NTASI_T8152_ADMAC_CH_BURST       0x30u
#define NTASI_T8152_ADMAC_CH_UNK34       0x34u
#define NTASI_T8152_ADMAC_CH_BUS_WIDTH   0x40u
#define NTASI_T8152_ADMAC_CH_CARVEOUT    0x50u
#define NTASI_T8152_ADMAC_CH_FIFOCTL     0x54u
#define NTASI_T8152_ADMAC_CH_RESIDUE     0x64u
#define NTASI_T8152_ADMAC_CH_DESC_RING   0x70u
#define NTASI_T8152_ADMAC_CH_REPORT_RING 0x74u
#define NTASI_T8152_ADMAC_CH_ENABLE      0xA0u
#define NTASI_T8152_ADMAC_CH_UNKA4       0xA4u

#define NTASI_T8152_ADMAC_RING_EMPTY     (1u << 8)
#define NTASI_T8152_ADMAC_RING_FULL      (1u << 9)
#define NTASI_T8152_ADMAC_RING_ERR       (1u << 10)
#define NTASI_T8152_ADMAC_RING_RESET     (NTASI_T8152_ADMAC_RING_EMPTY | NTASI_T8152_ADMAC_RING_ERR)

/* J804 channel numbers (even = TX n = ch/2, odd = RX n = ch/2) */
#define NTASI_T8152_CH_HPAI_RX           5u  /* admac_leap_s  RX2 (+0x88000) */
#define NTASI_T8152_CH_SPKR_TX           2u  /* admac_base_ns TX1 (+0x44000) */
#define NTASI_T8152_CH_SENSE_RX          3u  /* admac_base_ns RX1 (+0x84000) */
#define NTASI_T8152_CH_COUT_TX           10u /* admac_base_ns TX5 (+0x54000) */
#define NTASI_T8152_CH_CIN_RX            11u /* admac_base_ns RX5 (+0x94000) */

/* Base-NS ADMAC channel and TDM constants for T8152 audio */
#define NTASI_T8152_NS_ALLOC_BASE        0x0100u
#define NTASI_T8152_NS_ALLOC_BYTES       0x1E00u
#define NTASI_T8152_NS_SLOT_BYTES        0x0480u
#define NTASI_T8152_NS_FIFO_THRESHOLD    0x0240u
#define NTASI_T8152_NS_CONFIG_WORD       0x029B0000u
#define NTASI_T8152_NS_BURST_WORD        0x00000302u
#define NTASI_T8152_NS_SLICE_SPKR        0u /* base 0x0100 -> carveout 0x04800100 */
#define NTASI_T8152_NS_SLICE_JACK        4u /* base 0x1300 -> carveout 0x04801300 */

/* Bus-width words */
#define NTASI_T8152_BW_HPAI_RX           0x22u /* 32-bit, frame 4 words */
#define NTASI_T8152_BW_SPKR_TX           0x02u /* 32-bit, frame 1 word  */
#define NTASI_T8152_BW_SENSE_RX          0x01u /* 16-bit, frame 1 word  */
#define NTASI_T8152_BW_COUT_TX           0x02u /* 32-bit, frame 1 word  */
#define NTASI_T8152_BW_CIN_RX            0x02u /* 32-bit, frame 1 word  */

/* Leap-S RX2 FIFOCTL */
#define NTASI_T8152_LEAP_FIFOCTL         0x00C00060u

/* Descriptor flags (4-word descriptor: addr_lo, addr_hi, length, flags) */
#define NTASI_T8152_DESC_FLAG_NOTIFY     (1u << 16)
#define NTASI_T8152_DESC_RING_DEPTH      4u /* 4 in-flight descriptors */

uint32_t ntasi_t8152_admac_chan_base(uint32_t ch);
uint32_t ntasi_t8152_admac_desc_write_reg(uint32_t ch);
uint32_t ntasi_t8152_admac_report_read_reg(uint32_t ch);
uint32_t ntasi_t8152_admac_ns_carveout_size_word(void);
int      ntasi_t8152_admac_ns_carveout_word(uint32_t slice, uint32_t *out_word);
uint32_t ntasi_t8152_admac_ns_fifoctl_word(bool is_tx);
uint32_t ntasi_t8152_admac_leap_carveout_keep(uint32_t existing, uint32_t rx_sram_total);

/* Mutual exclusion tracker for admac_base_ns (max 1 TX and max 1 RX active). */
#define NTASI_T8152_OWNER_NONE           0xFFFFFFFFu

struct ntasi_t8152_base_ns_arbiter {
    uint32_t tx_owner_ch;
    uint32_t rx_owner_ch;
};

void ntasi_t8152_arbiter_init(struct ntasi_t8152_base_ns_arbiter *arb);
bool ntasi_t8152_arbiter_acquire(struct ntasi_t8152_base_ns_arbiter *arb, uint32_t ch);
void ntasi_t8152_arbiter_release(struct ntasi_t8152_base_ns_arbiter *arb, uint32_t ch);

/* ======================================================================== */
/*  J804 6x SN012776 Amplifiers & Speaker Safety Config                     */
/* ======================================================================== */

#define NTASI_T8152_AMP_COUNT            6u
#define NTASI_TAS2764_REG_DC_BLK1        0x05u
#define NTASI_T8152_DC_BLK1_VALUE        0x41u
#define NTASI_T8152_TDM_CFG4_VALUE       0x13u /* TX_KEEPEN | TX_OFFSET=1 | TX_FALLING */
#define NTASI_T8152_AMP_MAX_INIT_WRITES  112u
#define NTASI_T8152_TAS2764_REG_CLK_CFG  0x60u        /* fixed BCLK/FS ratio code */
#define NTASI_T8152_TDM_CFG0_FIXED_RATIO 0x40u        /* TDM_CFG0 bit 6 */

/* Exact J804 6-amp descriptor table (I2C3: 0x38, 0x3b, 0x39, 0x3c, 0x3a, 0x3d). */
extern const struct ntasi_tas2764_amp_desc
    ntasi_t8152_j804_amps[NTASI_T8152_AMP_COUNT];

/* Default J804 tx-zero-data (SDOUT_HIZ_1..8) if handoff amp_tx_zd is all zero. */
extern const uint8_t ntasi_t8152_j804_default_tx_zd[NTASI_T8152_AMP_COUNT][8];

/* J804 AppleSpeakerSafetyCore per-speaker configs (vs_chan=2*i, is_chan=2*i+1). */
extern const struct ntasi_spksafe_speaker_cfg
    ntasi_t8152_j804_speakers[NTASI_SPKSAFE_SPEAKER_COUNT];

struct ntasi_t8152_amp_init_params {
    uint32_t amp_index;       /* 0..5 in J804 order */
    unsigned int amp_gain;    /* clamped <= min(handoff.amp_gain_max, 15) */
    unsigned int dvc;         /* clamped >= max(handoff.dvc_floor, 40) */
    const uint8_t *bop_config;/* 24 bytes (from handoff if valid, else preset) */
    const uint8_t *tx_zd;     /* 8 bytes (SDOUT_HIZ_1..8), or NULL for default */
};

/*
 * Build the J804 SN012776 post-reset init script:
 *   - Clamps FIRST (CHNL_0 <= 15, DVC >= 40; caller passes 0xC8 resting)
 *   - NB_IF TDM format (TDM_CFG1=0x02 RX_RISING start slot 1, TDM_CFG4=0x01 TX_FALLING,
 *     TDM_CFG0=0x08 48 kHz FRAME_START=0, TDM_CFG3=(slot<<4)|slot)
 *   - DC_BLK0 (0x06 800Hz tweeters / 0x01 2Hz woofers) + DC_BLK1 = 0x41
 *   - 24-byte bop_config written to 0x1D..0x34 with PWR_CTRL BOP_SRC
 *   - Apple quirks 0..5 (NEVER Thermal TH1 disable!)
 *   - 8-byte SDOUT_HIZ_1..8 + SDOUT_HIZ_9=0x80 when any byte is non-zero
 *   - Audited by ntasi_tas2764_audit_script() before returning OK.
 */
int ntasi_t8152_build_amp_init_script(const struct ntasi_t8152_amp_init_params *params,
                                      struct ntasi_tas2764_write *out,
                                      size_t capacity, size_t *out_count);

/*
 * Board-neutral form of the builder above: the amp descriptor, its default
 * SDOUT zero mask, its DC blockers and an optional fixed BCLK ratio code
 * (TAS2764 CLK_CFG, with TDM_CFG0 FIXED_RATIO) are the caller's. The J804
 * entry point is this with J804's table, DC_BLK1 = 0x41 and no fixed ratio.
 */
struct ntasi_t8152_amp_script_opts {
    const struct ntasi_tas2764_amp_desc *amp;
    const uint8_t *default_tx_zd;   /* 8 bytes */
    uint8_t dc_blk0;
    uint8_t dc_blk1;
    bool    fixed_ratio;
    uint8_t clk_cfg;                /* written to page 0 reg 0x60 when fixed_ratio */
};

int ntasi_t8152_build_amp_init_script_ex(const struct ntasi_t8152_amp_script_opts *opts,
                                         const struct ntasi_t8152_amp_init_params *params,
                                         struct ntasi_tas2764_write *out,
                                         size_t capacity, size_t *out_count);

/* Clamp DVC enforcing BOTH the compiled floor (40) AND handoff floor. */
uint8_t ntasi_t8152_clamp_dvc(unsigned int requested, uint32_t handoff_dvc_floor);

/* ======================================================================== */
/*  J804 CS42L84 Codec (I2C1 0x4b, DSP_A | IB_NF, Playback + Capture)       */
/* ======================================================================== */

#define NTASI_T8152_CS42L84_DAC_VOL_MAX_HALF_DB   0    /* 0.0 dB hard cap */
#define NTASI_T8152_CS42L84_DAC_VOL_MIN_HALF_DB   (-255)
#define NTASI_T8152_CS42L84_DAC_VOL_DEFAULT_HALF_DB (-12) /* -6.0 dB */

#define NTASI_CS42L84_REG_DACA_VOL_LSB   0x3004u
#define NTASI_CS42L84_REG_DACA_VOL_MSB   0x3005u
#define NTASI_CS42L84_REG_DACB_VOL_LSB   0x3006u
#define NTASI_CS42L84_REG_DACB_VOL_MSB   0x3007u
#define NTASI_CS42L84_ASP_RX_EN_CH12     0x03u

#define NTASI_T8152_CS42L84_MAX_SCRIPT   48u

/* Encode a signed 0.5 dB DAC volume, strictly capped at <= 0.0 dB! */
void ntasi_t8152_cs42l84_dac_vol_regs(int32_t half_db, uint8_t *out_lsb,
                                      uint8_t *out_msb);

/* Verify a CS42L84 script never exceeds 0 dB DAC volume. */
int ntasi_t8152_cs42l84_audit_script(const struct ntasi_cs42l84_write *writes,
                                     size_t count);

/* J804 post-reset init: DSP_A TDM (64 SCLKs), RX CH1/CH2 + TX CH1 32-bit,
 * BUS_DAC_SRC=0xED, BUS_ASP_TX_SRC=0x07, DAC muted at default -6.0 dB,
 * HP_VOL_CTL=0x03, tip/ring plug detect enabled (ring IRQ masked). */
int ntasi_t8152_cs42l84_build_init(struct ntasi_cs42l84_write *out,
                                   size_t capacity, size_t *out_count);

/* PLL setup (part 1 before polling PLL_LOCK_STATUS; part 2 switches CCM_CTL1). */
int ntasi_t8152_cs42l84_build_clock_start(uint32_t sample_rate, uint32_t bclk,
                                          struct ntasi_cs42l84_write *out,
                                          size_t capacity, size_t *out_count,
                                          size_t *out_split);

int ntasi_t8152_cs42l84_build_clock_stop(struct ntasi_cs42l84_write *out,
                                         size_t capacity, size_t *out_count);

/* Enable/disable playback (DAC + ASP_RX_EN + DAC_CTL1 unmute, DAC vol capped <= 0 dB). */
int ntasi_t8152_cs42l84_build_playback_start(int32_t dac_vol_half_db,
                                             struct ntasi_cs42l84_write *out,
                                             size_t capacity, size_t *out_count);
int ntasi_t8152_cs42l84_build_playback_stop(struct ntasi_cs42l84_write *out,
                                            size_t capacity, size_t *out_count);

/* Enable/disable headset mic capture (ADC + ASP_TX_EN). */
int ntasi_t8152_cs42l84_build_capture_start(uint8_t pga_gain, uint8_t preamp_gain,
                                            bool hpf_enable,
                                            struct ntasi_cs42l84_write *out,
                                            size_t capacity, size_t *out_count);
int ntasi_t8152_cs42l84_build_capture_stop(struct ntasi_cs42l84_write *out,
                                           size_t capacity, size_t *out_count);

/* ======================================================================== */
/*  Pure-Integer Audio Sample Converters (ZERO FPU / NEON)                  */
/* ======================================================================== */

/* Convert raw IEEE-754 binary32 bits to signed 32-bit PCM (saturating).
 * Pure integer bit manipulation — safe at DISPATCH_LEVEL with no FPU! */
int32_t ntasi_t8152_f32bits_to_s32(uint32_t f32_bits);
int16_t ntasi_t8152_f32bits_to_s16(uint32_t f32_bits);

/* Convert 3-ch float32 (hpai DMA) to requested host capture format:
 *   - 3ch float32: verbatim copy
 *   - 2ch float32: takes ch0, ch1
 *   - 2ch s32 PCM: converts ch0, ch1 via integer f32->s32
 *   - 2ch s16 PCM: converts ch0, ch1 via integer f32->s16 */
void ntasi_t8152_convert_hpai_frames(const uint32_t *src_3ch_f32, uint8_t *dst,
                                     size_t frames, uint32_t dst_channels,
                                     uint32_t dst_bits, bool dst_is_float);

/* Convert 1-ch s32 (cin DMA, MSB-aligned 24-in-32) to host capture format (16/24/32 PCM). */
void ntasi_t8152_convert_cin_frames(const int32_t *src_1ch_s32, uint8_t *dst,
                                    size_t frames, uint32_t dst_bits);

/* Convert host stereo PCM (16/24/32-bit) to 2-ch S24_LE words (cout DMA):
 * the sample's top 24 bits, sign-extended, in the low 24 bits of each word,
 * which is what the AOP-run serializers send. */
void ntasi_t8152_convert_to_cout_frames(const uint8_t *src, int32_t *dst_2ch_s32,
                                        size_t frames, uint32_t src_bits);

/* The 24-bit sample a serializer sends for one DMA word (low 24 bits). */
int32_t ntasi_t8152_s24_word_value(int32_t word);

/* Convert host stereo PCM (16/24/32-bit) to J804 6-ch S24_LE words (spkr DMA):
 *   slot 0 LW1=L, slot 1 RW1=R, slot 2 LW2=L, slot 3 RW2=R, slot 4 LT=L, slot 5 RT=R. */
void ntasi_t8152_convert_to_spkr_frames(const uint8_t *src, int32_t *dst_6ch_s32,
                                        size_t frames, uint32_t src_bits);

/* ======================================================================== */
/*  Render Packet Flow-Control Verdict (32-bit wrap-safe)                   */
/* ======================================================================== */

#define NTASI_T8152_RENDER_PACKET_FLAG_EOS 0x00000200u /* KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM */

enum ntasi_t8152_render_packet_verdict {
    NTASI_T8152_RPACKET_OK = 0,
    NTASI_T8152_RPACKET_LATE = 1,
    NTASI_T8152_RPACKET_OVERRUN = 2,
    NTASI_T8152_RPACKET_AFTER_EOS = 3,
    NTASI_T8152_RPACKET_BAD_FLAGS = 4,
};

enum ntasi_t8152_render_packet_verdict
ntasi_t8152_render_packet_verdict(uint32_t current_packet, uint32_t packet_count,
                                  bool eos_seen, uint32_t client_packet, uint32_t flags);

/*
 * The render cursor: what the DMA pump may take from the ACX packet ring now.
 *
 * The ring is FREE-RUNNING, as WaveRT hardware and Microsoft's ACX sample are:
 * the OS pre-fills the first packets before Run and only writes (and calls
 * EvtAcxStreamSetRenderPacket for) the next packet after the driver signals a
 * packet complete. A cursor that waits for SetRenderPacket before consuming
 * anything therefore deadlocks the audio engine at Run: no packet completes,
 * position never moves, GetCurrentPadding never drains (J813, 0.1.342.840).
 *
 * Once the client has released a packet (packet mode), a packet it has not
 * released yet is rendered as SILENCE while the cursor keeps moving: the
 * clock and notifications never stall, and stale ring contents are never
 * replayed. EOS limits the EOS packet to its valid bytes and then stops.
 */
struct ntasi_t8152_render_cursor {
    uint32_t packet_count;
    uint32_t packet_size;      /* bytes, a multiple of frame_bytes */
    uint32_t frame_bytes;
    uint32_t byte_offset;      /* into the ring */
    uint32_t current_packet;   /* monotonic */
    uint32_t last_client_packet;
    bool     client_packet_valid;
    bool     eos_seen;
    uint32_t eos_packet;
    uint32_t eos_length;
};

/* Frames to take from the current packet now (<= max_frames), 0 = stop.
 * *silence: render them as zeros (client has not released this packet). */
uint32_t ntasi_t8152_render_next_chunk(const struct ntasi_t8152_render_cursor *c,
                                       uint32_t max_frames, bool *silence);

#endif /* NTASI_APPLE_AOP_T8152_CORE_H */
