/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleAopT8142Core (T8142 / J813 MacBook Air M5 audio core).
 * Runs under -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror and ASan/UBSan.
 *
 * Written before the core, from the ways the J813 port can go wrong without
 * any of it being visible until the Air plays (or fails to mute) a sound:
 *
 *   1. The handoff extension is read at the wrong offset (the J804 Aura never
 *      writes it), so a J804 page is taken for a J813 one or the other way
 *      round, or a leap-s DVA of 0 is used as a real address.
 *   2. An ASC v4 mailbox status bit is decoded with the wrong polarity, so the
 *      driver reads an empty FIFO (garbage messages) or writes a full one.
 *   3. The setup port's endpoint map is mis-collected: endpoint 0 counted, a
 *      duplicate fragment counted twice, the base ignored, more than 16 kept,
 *      or boot declared done before every announced endpoint has its rings.
 *   4. The t8140 "evolved" ADMAC block arithmetic is the T8152 one (TX and RX
 *      blocks 0x4000 apart at 0x40000/0x80000) instead of 0x8000/0xc000 with
 *      0x200 per channel, so every channel register write lands elsewhere.
 *   5. A carveout block is handed out past the SRAM the controller reports.
 *   6. A bus-width or FIFO word is not what Linux programs for the stream.
 *   7. A GPIO outside the audio allow-list (pin 78 SErrors on read; 202/204
 *      are J804 pins and something else on J813) becomes reachable, or the
 *      shutdown/reset pins are not writable.
 *   8. The four-amp table has the wrong address, slot or sense slot.
 *   9. The amp script loses a safety property: clamps not first, DVC not the
 *      0xc8 resting value, gain above 15, the thermal threshold disabled, the
 *      SDZ_MODE register written, or the fixed 250-BCLK ratio not programmed
 *      (the amps then report a bad TDM clock and trip on the first stream).
 *  10. The speaker output gate opens on J813 for any registry value.
 *  11. The stereo -> 4-slot speaker frame is not L,R,L,R, or not S24_LE (the
 *      serializer sends the low 24 bits; MSB-aligned words are noise).
 */

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../AppleAopT8142Core.h"

static void make_j813_handoff(struct j804_audio_handoff *h)
{
    memset(h, 0, sizeof(*h));
    h->magic = J804_AUDIO_HANDOFF_MAGIC;
    h->version = J804_AUDIO_HANDOFF_VERSION;
    h->arena_size = NTASI_T8152_ARENA_MIN_SIZE;
    h->dva_sid0_base = 0x11000000000ULL;
    h->dva_sid1_base = 0x20000000000ULL;
    h->dvc_floor = 40u;
    h->ext_magic = J813_AUDIO_EXT_MAGIC;
    h->ext_board_id = J813_AUDIO_BOARD_ID;
    h->ext_amp_count = NTASI_T8142_AMP_COUNT;
}

/* 1 */
static void test_handoff_extension(void)
{
    struct j804_audio_handoff h;

    /* The extension sits right after the J804 layout, which J804 Aura zero-fills. */
    assert(offsetof(struct j804_audio_handoff, ext_magic) == 1008u);
    assert((offsetof(struct j804_audio_handoff, ext_dva_leap_base) & 7u) == 0u);

    make_j813_handoff(&h);
    assert(ntasi_t8142_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) == NTASI_AOP_OK);
    assert(ntasi_t8142_handoff_leap_dva(&h) == 0x11000000000ULL);
    h.ext_dva_leap_base = 0x10100000000ULL;
    assert(ntasi_t8142_handoff_leap_dva(&h) == 0x10100000000ULL);
    h.ext_dva_leap_base = 0x10100000001ULL; /* not page aligned */
    assert(ntasi_t8142_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) ==
           NTASI_AOP_ERR_MALFORMED);

    make_j813_handoff(&h);
    h.ext_magic = 0u; /* a J804 page */
    assert(ntasi_t8142_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) ==
           NTASI_AOP_ERR_MISMATCH);
    make_j813_handoff(&h);
    h.ext_board_id = 0x99u;
    assert(ntasi_t8142_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) ==
           NTASI_AOP_ERR_MISMATCH);
    make_j813_handoff(&h);
    h.ext_amp_count = 6u;
    assert(ntasi_t8142_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) ==
           NTASI_AOP_ERR_UNSUPPORTED);
    make_j813_handoff(&h);
    h.ext_board_id = J815_AUDIO_BOARD_ID;
    h.ext_amp_count = NTASI_T8142_J815_AMP_COUNT;
    assert(ntasi_t8142_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) == NTASI_AOP_OK);
    h.ext_amp_count = NTASI_T8142_AMP_COUNT;
    assert(ntasi_t8142_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) ==
           NTASI_AOP_ERR_UNSUPPORTED);
    make_j813_handoff(&h);
    h.ext_board_id = J704_AUDIO_BOARD_ID;
    h.ext_amp_count = NTASI_T8142_J815_AMP_COUNT;
    assert(ntasi_t8142_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) == NTASI_AOP_OK);
    h.ext_amp_count = NTASI_T8142_AMP_COUNT;
    assert(ntasi_t8142_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) ==
           NTASI_AOP_ERR_UNSUPPORTED);
    make_j813_handoff(&h);
    h.arena_size = 0u; /* Aura's failure page */
    assert(ntasi_t8142_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) != NTASI_AOP_OK);
}

/* 2 */
static void test_asc_v4_status(void)
{
    assert(!ntasi_t8142_mbox_rx_ready(NTASI_T8142_MBOX_CTRL_EMPTY));
    assert(ntasi_t8142_mbox_rx_ready(0u));
    assert(ntasi_t8142_mbox_rx_ready(NTASI_T8142_MBOX_CTRL_FULL));
    assert(!ntasi_t8142_mbox_tx_ready(NTASI_T8142_MBOX_CTRL_FULL));
    assert(ntasi_t8142_mbox_tx_ready(NTASI_T8142_MBOX_CTRL_EMPTY));
    assert(NTASI_T8142_MBOX_A2I_CTRL == 0x110u && NTASI_T8142_MBOX_I2A_CTRL == 0x114u);
    assert(NTASI_T8142_MBOX_SEND0 == 0x800u && NTASI_T8142_MBOX_RECV1 == 0x838u);
    assert(NTASI_T8142_SETUP_I2A_CTRL == 0x004u && NTASI_T8142_SETUP_RECV0 == 0x1B0u);
}

/* 3 */
static void test_setup_epmap(void)
{
    struct ntasi_t8142_setup_eps s;
    uint32_t i;

    ntasi_t8142_setup_init(&s);
    assert(!ntasi_t8142_setup_all_ready(&s));

    /* J813: bits 0 (management, never counted) and 4 in base 0, 0x20/0x23 in base 1. */
    assert(ntasi_t8142_setup_epmap(&s, (8ULL << 52) | (0ULL << 32) | 0x11ULL) == NTASI_AOP_OK);
    assert(s.count == 1u && s.ep[0] == 0x04u && !s.map_done);
    assert(ntasi_t8142_setup_epmap(&s, (8ULL << 52) | (1ULL << 32) | 0x9ULL) == NTASI_AOP_OK);
    /* A repeated fragment adds nothing. */
    assert(ntasi_t8142_setup_epmap(&s, (8ULL << 52) | (1ULL << 32) | 0x9ULL) == NTASI_AOP_OK);
    assert(ntasi_t8142_setup_epmap(&s, (8ULL << 52) | (1ULL << 51) | (1ULL << 32) |
                                           (1ULL << 18)) == NTASI_AOP_OK);
    assert(s.map_done);
    assert(s.count == 4u);
    assert(s.ep[1] == 0x20u && s.ep[2] == 0x23u && s.ep[3] == 0x32u);

    assert(!ntasi_t8142_setup_all_ready(&s));
    ntasi_t8142_setup_mark_ready(&s, 0x20u);
    ntasi_t8142_setup_mark_ready(&s, 0x23u);
    ntasi_t8142_setup_mark_ready(&s, 0x32u);
    assert(!ntasi_t8142_setup_all_ready(&s)); /* endpoint 4 asks for rings on T8142 too */
    ntasi_t8142_setup_mark_ready(&s, 0x77u);  /* unknown endpoint: ignored */
    assert(!ntasi_t8142_setup_all_ready(&s));
    ntasi_t8142_setup_mark_ready(&s, 0x04u);
    assert(ntasi_t8142_setup_all_ready(&s));

    /* At most 16 endpoints, then a refusal rather than an overflow. */
    ntasi_t8142_setup_init(&s);
    assert(ntasi_t8142_setup_epmap(&s, (8ULL << 52) | (1ULL << 32) | 0xFFFFFFFFULL) ==
           NTASI_AOP_ERR_CAPACITY);
    assert(s.count == 16u);
    for (i = 0u; i < s.count; i++)
        assert(s.ep[i] == 0x20u + i);
}

/* 4, 5, 6 */
static void test_evolved_admac(void)
{
    uint32_t word = 0u;

    assert(ntasi_t8142_admac_chan_base(NTASI_T8142_CH_SPKR_TX) == 0x8000u);
    assert(ntasi_t8142_admac_chan_base(NTASI_T8142_CH_SENSE_RX) == 0xC000u);
    assert(ntasi_t8142_admac_chan_base(NTASI_T8142_CH_COUT_TX) == 0x8400u); /* measured on J700 */
    assert(ntasi_t8142_admac_chan_base(NTASI_T8142_CH_CIN_RX) == 0xC400u);
    assert(ntasi_t8142_admac_chan_base(NTASI_T8142_CH_HPAI_RX) == 0xC000u);
    assert(ntasi_t8152_admac_desc_write_reg(NTASI_T8142_CH_COUT_TX) == 0x10008u);
    assert(ntasi_t8152_admac_desc_write_reg(NTASI_T8142_CH_CIN_RX) == 0x14008u);
    assert(ntasi_t8152_admac_report_read_reg(NTASI_T8142_CH_SENSE_RX) == 0x14100u);

    assert(ntasi_t8142_admac_carveout_word(0u, 0x2000u, &word) == NTASI_AOP_OK);
    assert(word == 0x08000000u);
    assert(ntasi_t8142_admac_carveout_word(1u, 0x2000u, &word) == NTASI_AOP_OK);
    assert(word == 0x08000800u);
    assert(ntasi_t8142_admac_carveout_word(1u, 0x0800u, &word) == NTASI_AOP_ERR_CAPACITY);
    assert(ntasi_t8142_admac_carveout_word(0u, 0x0u, &word) == NTASI_AOP_ERR_CAPACITY);
    /* The upper byte of the SRAM size word is not size. */
    assert(ntasi_t8142_admac_carveout_word(1u, 0x0D001000u, &word) == NTASI_AOP_OK);

    assert(ntasi_t8142_admac_bus_width(4u, 4u) == 0x22u); /* spkr: 4 x 32-bit */
    assert(ntasi_t8142_admac_bus_width(2u, 4u) == 0x21u); /* sense: 8 x 16-bit, window 4 */
    assert(ntasi_t8142_admac_bus_width(4u, 2u) == 0x12u); /* cout */
    assert(ntasi_t8142_admac_bus_width(4u, 1u) == 0x02u); /* cin */
    assert(ntasi_t8142_admac_bus_width(4u, 3u) == NTASI_T8142_ADMAC_BAD_WORD); /* hpai asks 0 */
    assert(ntasi_t8142_admac_bus_width(4u, 0u) == 0x02u);
    assert(ntasi_t8142_admac_bus_width(3u, 1u) == NTASI_T8142_ADMAC_BAD_WORD);

    assert(ntasi_t8142_admac_fifoctl_word(4u) == 0x00C00060u);
    assert(ntasi_t8142_admac_fifoctl_word(2u) == 0x00600030u);
}

/* 7 */
static void test_gpio_allowlist(void)
{
    uint32_t pin;

    for (pin = 0u; pin < 224u; pin++) {
        bool r = (pin == 100u || pin == 150u || pin == 151u);
        bool w = (pin == 151u);
        assert(ntasi_t8142_ap_gpio_can_read(pin) == r);
        assert(ntasi_t8142_ap_gpio_can_write(pin) == w);
    }
    for (pin = 0u; pin < 40u; pin++)
        assert(ntasi_t8142_nub_gpio_can_write(pin) == (pin == 18u));
    assert(ntasi_t8152_gpio_offset(NTASI_T8142_GPIO_AMP_SDZ) == 0x25Cu);
    assert(ntasi_t8152_gpio_offset(NTASI_T8142_NUB_GPIO_JACK_RESET) == 0x48u);

    assert(ntasi_t8142_pmgr_mca_offset(0u) == 0x108u);
    assert(ntasi_t8142_pmgr_mca_offset(5u) == 0x130u);
    assert(ntasi_t8142_pmgr_mca_offset(6u) == 0u);
}

/* 8, 9, 10 */
static void test_j813_amps(void)
{
    static const uint8_t addr[4] = { 0x38u, 0x3Bu, 0x39u, 0x3Cu };
    static const uint8_t vmon[4] = { 0u, 4u, 8u, 12u };
    uint8_t bop[24];
    uint32_t i;

    for (i = 0u; i < 24u; i++)
        bop[i] = (uint8_t)(0x20u + i);

    for (i = 0u; i < NTASI_T8142_AMP_COUNT; i++) {
        struct ntasi_t8142_amp_init_params p;
        struct ntasi_tas2764_write script[NTASI_T8152_AMP_MAX_INIT_WRITES];
        size_t count = 0u;
        size_t j;
        bool sawClk = false;
        bool sawFixed = false;
        bool sawDcBlk0 = false;
        bool sawDcBlk1 = false;
        bool sawSlot = false;

        assert(ntasi_t8142_j813_amps[i].i2c_addr == addr[i]);
        assert(ntasi_t8142_j813_amps[i].tdm_slot == i);
        assert(ntasi_t8142_j813_amps[i].vmon_slot == vmon[i]);
        assert(ntasi_t8142_j813_amps[i].imon_slot == vmon[i] + 2u);
        assert(ntasi_t8142_j813_amps[i].kind ==
               ((i >= 2u) ? NTASI_TAS2764_TWEETER : NTASI_TAS2764_WOOFER));

        memset(&p, 0, sizeof(p));
        p.amp_index = i;
        p.amp_gain = 31u; /* must clamp to 15 */
        p.dvc = 0u;       /* must clamp to the 0xc8 resting value */
        p.bop_config = bop;
        p.dc_blk_valid = true;
        p.dc_blk[0] = 0x01u;
        p.dc_blk[1] = 0x00u;

        assert(ntasi_t8142_build_amp_init_script(&p, script, NTASI_T8152_AMP_MAX_INIT_WRITES,
                                                 &count) == NTASI_TAS2764_OK);
        assert(ntasi_tas2764_audit_script(script, count) == NTASI_TAS2764_OK);
        assert(script[1].reg == NTASI_TAS2764_REG_SW_RST);
        assert(script[2].reg == NTASI_TAS2764_REG_CHNL_0);
        assert(((script[2].value & NTASI_TAS2764_CHNL_0_GAIN_MASK) >> 1) == 15u);
        assert(script[3].reg == NTASI_TAS2764_REG_DVC);
        assert(script[3].value == NTASI_TAS2764_DVC_LOCKED);

        for (j = 0u; j < count; j++) {
            assert(!(script[j].page == 1u && script[j].reg == 0x47u));
            assert(!(script[j].page == 0u && script[j].reg == 0x07u));
            if (script[j].page == 0u && script[j].reg == NTASI_T8142_TAS2764_REG_CLK_CFG &&
                script[j].value == NTASI_T8142_AMP_CLK_CFG_250)
                sawClk = true;
            if (script[j].page == 0u && script[j].reg == NTASI_TAS2764_REG_TDM_CFG0 &&
                (script[j].value & NTASI_T8142_TDM_CFG0_FIXED_RATIO) != 0u)
                sawFixed = true;
            if (script[j].page == 0u && script[j].reg == NTASI_TAS2764_REG_DC_BLK0 &&
                script[j].value == 0x01u)
                sawDcBlk0 = true;
            if (script[j].page == 0u && script[j].reg == NTASI_TAS2764_REG_DC_BLK1 &&
                script[j].value == 0x00u)
                sawDcBlk1 = true;
            if (script[j].page == 0u && script[j].reg == NTASI_TAS2764_REG_TDM_CFG3 &&
                script[j].value == (uint8_t)((i << 4) | i))
                sawSlot = true;
            if (script[j].page == 0u && script[j].reg == NTASI_TAS2764_REG_DVC)
                assert(script[j].value == NTASI_TAS2764_DVC_LOCKED);
        }
        assert(sawClk && sawFixed && sawDcBlk0 && sawDcBlk1 && sawSlot);
    }

    {
        struct ntasi_t8142_amp_init_params p;
        struct ntasi_tas2764_write script[NTASI_T8152_AMP_MAX_INIT_WRITES];
        size_t count = 0u;
        memset(&p, 0, sizeof(p));
        p.amp_index = NTASI_T8142_AMP_COUNT;
        assert(ntasi_t8142_build_amp_init_script(&p, script, NTASI_T8152_AMP_MAX_INIT_WRITES,
                                                 &count) == NTASI_TAS2764_ERR_ARGUMENT);
        p.amp_index = 0u;
        assert(ntasi_t8142_build_amp_init_script(&p, script, 4u, &count) ==
               NTASI_TAS2764_ERR_CAPACITY);
    }

    assert(!ntasi_t8142_speaker_output_permitted(0u, true));
    assert(ntasi_t8142_speaker_output_permitted(1u, true));
    assert(!ntasi_t8142_speaker_output_permitted(1u, false));
    assert(!ntasi_t8142_speaker_output_permitted(2u, true));
    assert(!ntasi_t8142_speaker_output_permitted(0xFFFFFFFFu, true));
}

/* 11 */
static void test_spkr_frames(void)
{
    int16_t stereo16[4] = { 0x1234, (int16_t)0xF000, 0x0001, 0x0002 };
    int32_t out[8];
    int16_t six16[12] = {
        0x1111, 0x2222, 0x3333, 0x4444, 0x5555, (int16_t)0xF000,
        0x0001, 0x0002, 0x0003, 0x0004, 0x0005, 0x0006,
    };
    int32_t out6[12];
    int32_t six32[6] = {
        0x11223300, 0x22334400, 0x33445500, 0x44556600, 0x55667700, (int32_t)0xFF102000u,
    };
    int32_t out6_32[6];

    memset(out, 0x55, sizeof(out));
    ntasi_t8142_convert_to_spkr_frames((const uint8_t *)stereo16, out, 2u, 16u);
    /* S24_LE words, L, R, L, R. */
    assert(out[0] == 0x00123400 && out[2] == 0x00123400);
    assert((uint32_t)out[1] == 0xFFF00000u && (uint32_t)out[3] == 0xFFF00000u);
    assert(out[4] == 0x00000100 && out[6] == 0x00000100);
    assert(out[5] == 0x00000200 && out[7] == 0x00000200);

    memset(out6, 0x55, sizeof(out6));
    ntasi_t8142_convert_6ch_to_spkr_frames((const uint8_t *)six16, out6, 2u, 16u);
    assert(out6[0] == 0x00111100 && out6[1] == 0x00222200 && out6[2] == 0x00333300);
    assert(out6[3] == 0x00444400 && out6[4] == 0x00555500 && (uint32_t)out6[5] == 0xFFF00000u);
    assert(out6[6] == 0x00000100 && out6[7] == 0x00000200 && out6[8] == 0x00000300);
    assert(out6[9] == 0x00000400 && out6[10] == 0x00000500 && out6[11] == 0x00000600);

    memset(out6_32, 0x55, sizeof(out6_32));
    ntasi_t8142_convert_6ch_to_spkr_frames((const uint8_t *)six32, out6_32, 1u, 32u);
    assert(out6_32[0] == 0x00112233 && out6_32[1] == 0x00223344 && out6_32[2] == 0x00334455);
    assert(out6_32[3] == 0x00445566 && out6_32[4] == 0x00556677 &&
           (uint32_t)out6_32[5] == 0xFFFF1020u);
}

static void test_j815_amps(void)
{
    static const uint8_t addr[6] = { 0x38u, 0x3Bu, 0x39u, 0x3Cu, 0x3Au, 0x3Du };
    static const uint8_t vmon[6] = { 0u, 4u, 8u, 12u, 16u, 20u };
    uint8_t bop[24];
    uint32_t i;

    for (i = 0u; i < 24u; i++)
        bop[i] = (uint8_t)(0x20u + i);

    for (i = 0u; i < NTASI_T8142_J815_AMP_COUNT; i++) {
        struct ntasi_t8142_amp_init_params p;
        struct ntasi_tas2764_write script[NTASI_T8152_AMP_MAX_INIT_WRITES];
        size_t count = 0u;
        size_t j;
        bool sawSlot = false;
        assert(ntasi_t8142_j815_amps[i].i2c_addr == addr[i]);
        assert(ntasi_t8142_j815_amps[i].tdm_slot == i);
        assert(ntasi_t8142_j815_amps[i].vmon_slot == vmon[i]);
        assert(ntasi_t8142_j815_amps[i].imon_slot == vmon[i] + 2u);
        assert(ntasi_t8142_j815_amps[i].kind ==
               ((i == 2u || i == 3u) ? NTASI_TAS2764_TWEETER : NTASI_TAS2764_WOOFER));

        memset(&p, 0, sizeof(p));
        p.amp_index = i;
        p.amp_count = NTASI_T8142_J815_AMP_COUNT;
        p.amp_gain = 15u;
        p.dvc = 0u;
        p.bop_config = bop;
        p.dc_blk_valid = true;
        p.dc_blk[0] = 0x01u;
        p.dc_blk[1] = 0x00u;

        assert(ntasi_t8142_build_amp_init_script(&p, script, NTASI_T8152_AMP_MAX_INIT_WRITES,
                                                 &count) == NTASI_TAS2764_OK);
        assert(ntasi_tas2764_audit_script(script, count) == NTASI_TAS2764_OK);
        for (j = 0u; j < count; j++) {
            if (script[j].page == 0u && script[j].reg == NTASI_TAS2764_REG_TDM_CFG3 &&
                script[j].value == (uint8_t)((i << 4) | i))
                sawSlot = true;
        }
        assert(sawSlot);
    }

    {
        struct ntasi_t8142_amp_init_params p;
        struct ntasi_tas2764_write script[NTASI_T8152_AMP_MAX_INIT_WRITES];
        size_t count = 0u;
        memset(&p, 0, sizeof(p));
        p.amp_count = NTASI_T8142_J815_AMP_COUNT;
        p.amp_index = NTASI_T8142_J815_AMP_COUNT;
        assert(ntasi_t8142_build_amp_init_script(&p, script, NTASI_T8152_AMP_MAX_INIT_WRITES,
                                                 &count) == NTASI_TAS2764_ERR_ARGUMENT);
    }
}

int main(void)
{
    test_handoff_extension();
    test_asc_v4_status();
    test_setup_epmap();
    test_evolved_admac();
    test_gpio_allowlist();
    test_j813_amps();
    test_j815_amps();
    test_spkr_frames();
    printf("apple-aop-t8142: all tests passed\n");
    return 0;
}
