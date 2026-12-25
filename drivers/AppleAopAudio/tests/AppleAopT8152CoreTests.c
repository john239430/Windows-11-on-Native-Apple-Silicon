/* SPDX-License-Identifier: MIT */
/*
 * Host unit tests for AppleAopT8152Core (T8152 / J804 M6 audio core).
 * Runs under -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror and ASan/UBSan.
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../AppleAopT8152Core.h"

static void test_handoff_and_arena(void)
{
    struct j804_audio_handoff h;
    struct ntasi_t8152_bump_alloc a;
    uint32_t off1 = 0u, off2 = 0u;
    uint64_t dva1 = 0u, dva2 = 0u;

    memset(&h, 0, sizeof(h));
    assert(ntasi_t8152_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) == NTASI_AOP_ERR_MISMATCH);

    h.magic = J804_AUDIO_HANDOFF_MAGIC;
    h.version = 99u;
    assert(ntasi_t8152_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) == NTASI_AOP_ERR_UNSUPPORTED);

    h.version = J804_AUDIO_HANDOFF_VERSION;
    h.flags = J804_AUDIO_FLAG_MIC_READY | J804_AUDIO_FLAG_JACK_READY |
              J804_AUDIO_FLAG_SPKR_READY | J804_AUDIO_FLAG_BOP_VALID;
    h.arena_size = NTASI_T8152_ARENA_MIN_SIZE;
    h.dva_sid0_base = 0x11000000000ULL;
    h.dva_sid1_base = 0x20000000000ULL;
    h.amp_gain_max = 15u;
    h.dvc_floor = 40u;
    assert(ntasi_t8152_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) == NTASI_AOP_OK);
    assert(ntasi_t8152_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE - 1u) ==
           NTASI_AOP_ERR_MALFORMED);

    /* Unaligned DVA rejected. */
    h.dva_sid0_base += 0x1000ULL;
    assert(ntasi_t8152_handoff_validate(&h, NTASI_T8152_ARENA_MIN_SIZE) == NTASI_AOP_ERR_MALFORMED);
    h.dva_sid0_base -= 0x1000ULL;

    /* Bump allocator with 16 KiB alignment and guard pages. */
    ntasi_t8152_bump_init(&a, NTASI_T8152_ARENA_RTKIT_OFF, 0x10000u, h.dva_sid0_base);
    assert(ntasi_t8152_bump_alloc(&a, 100u, NTASI_T8152_PAGE_SIZE, &off1, &dva1) == NTASI_AOP_OK);
    assert(off1 == NTASI_T8152_ARENA_RTKIT_OFF);
    assert(dva1 == h.dva_sid0_base + NTASI_T8152_ARENA_RTKIT_OFF);
    assert(ntasi_t8152_bump_alloc(&a, NTASI_T8152_PAGE_SIZE, NTASI_T8152_PAGE_SIZE, &off2, &dva2) ==
           NTASI_AOP_OK);
    assert(off2 == NTASI_T8152_ARENA_RTKIT_OFF + 2u * NTASI_T8152_PAGE_SIZE);
    /* Exhausted */
    assert(ntasi_t8152_bump_alloc(&a, NTASI_T8152_PAGE_SIZE, 0u, &off2, &dva2) ==
           NTASI_AOP_ERR_CAPACITY);
}

static void test_mailbox_setup_and_epic(void)
{
    uint64_t msgs[3] = { 0 };
    uint64_t ticks = 0u;
    uint8_t buf[128];
    size_t len = 0u;
    struct ntasi_aop_epic_header hdr;
    uint8_t replyPayload[12] = {
        0, 0, 0, 0,          /* retcode = 0 */
        4, 0, 0, 0,          /* value length = 4 */
        0x20, 0x30, 0x77, 0x70 /* val = 'pw0 ' */
    };
    uint32_t retcode = 99u, val = 0u;

    assert(ntasi_t8152_mbox_rx_count(0x00000F05u) == 5u);
    assert(ntasi_t8152_mbox_tx_free(0x00000F05u) == 15u);

    assert(ntasi_t8152_setup_rx_pages(0u) == 1u);
    assert(ntasi_t8152_setup_rx_pages(1024u) == 1u);
    assert(ntasi_t8152_setup_rx_pages(1025u) == 2u);

    assert(ntasi_t8152_setup_build_ring_reply(0x20000000000ULL, 0x20000004000ULL, 2u, msgs) ==
           NTASI_AOP_OK);
    assert(msgs[0] == (0x12ULL << 56));
    assert(msgs[1] == ((5ULL << 60) | (1ULL << 54) | (1ULL << 48) | (0x20000000000ULL >> 4)));
    assert(msgs[2] == ((5ULL << 60) | (0ULL << 54) | (2ULL << 48) | (0x20000004000ULL >> 4)));

    /* 24 MHz timestamp scaling */
    assert(ntasi_t8152_aop_counter_ticks(24000000ULL, 24000000ULL, &ticks) == NTASI_AOP_OK);
    assert(ticks == 24000000ULL);
    assert(ntasi_t8152_aop_counter_ticks(10000000ULL, 10000000ULL, &ticks) == NTASI_AOP_OK);
    assert(ticks == 24000000ULL);
    assert(ntasi_t8152_aop_counter_ticks(5u, 0u, &ticks) == NTASI_AOP_ERR_ARGUMENT);

    /* AudioGetDeviceProp + reply parse */
    assert(ntasi_t8152_build_get_prop(NTASI_AOP_DEV_HPAI, NTASI_AOP_PROP_POWER_STATE,
                                      buf, sizeof(buf), &len) == NTASI_AOP_OK);
    assert(len == NTASI_T8152_GET_PROP_LEN);

    memset(&hdr, 0, sizeof(hdr));
    hdr.category = NTASI_AOP_EPIC_CATEGORY_REPLY;
    hdr.subtype = NTASI_AOP_EPIC_SUBTYPE_RETCODE_PAYLOAD;
    hdr.tag = 1u;
    assert(ntasi_t8152_parse_get_prop_u32(&hdr, replyPayload, sizeof(replyPayload),
                                          &retcode, &val) == NTASI_AOP_OK);
    assert(retcode == 0u);
    assert(val == NTASI_AOP_POWER_STATE_PW0);

    /* PowerRequest & OutputMute */
    assert(ntasi_t8152_build_power_message(NTASI_AOP_DEV_SPKR, 1u, 0x123456789ULL,
                                           NTASI_AOP_POWER_STATE_ON, 0u,
                                           buf, sizeof(buf), &len) == NTASI_AOP_OK);
    assert(len == NTASI_T8152_POWER_REQ_MSG_LEN);

    assert(ntasi_t8152_build_output_mute_message(NTASI_AOP_DEV_COUT, false,
                                                 buf, sizeof(buf), &len) == NTASI_AOP_OK);
    assert(len == NTASI_T8152_MUTE_MSG_LEN);

    /* EPIC v2 and v4 accepted, v3 rejected */
    assert(ntasi_t8152_epic_build_notify(2u, 1u, 0x20u, 1u, 52u, buf, sizeof(buf)) == NTASI_AOP_OK);
    assert(ntasi_t8152_epic_build_notify(4u, 1u, 0x20u, 1u, 52u, buf, sizeof(buf)) == NTASI_AOP_OK);
    assert(ntasi_t8152_epic_build_notify(3u, 1u, 0x20u, 1u, 52u, buf, sizeof(buf)) ==
           NTASI_AOP_ERR_UNSUPPORTED);
}

static void test_pmgr_gpio_and_admac(void)
{
    uint32_t word = 0u;
    struct ntasi_t8152_base_ns_arbiter arb;
    uint32_t pin;

    /* PMGR active & auto-PM */
    assert(!ntasi_t8152_pmgr_is_on(0x00000000u));
    assert(ntasi_t8152_pmgr_is_on(0x000000FFu));
    assert(ntasi_t8152_pmgr_is_on(NTASI_T8152_PMGR_AUTO_PM | 0x0Fu));
    assert(!ntasi_t8152_pmgr_is_on(0x0000000Fu));
    assert(ntasi_t8152_pmgr_set_target(0x12340000u, true) == 0x1234000Fu);
    assert(ntasi_t8152_pmgr_set_target(0x1234000Fu, false) == 0x12340000u);

    /* Strict GPIO allowlist */
    for (pin = 0u; pin < 300u; pin++) {
        bool expectRead = (pin == 166u || pin == 192u || pin == 193u ||
                           pin == 202u || pin == 203u || pin == 204u);
        bool expectWrite = (pin == 202u || pin == 204u);
        assert(ntasi_t8152_gpio_can_read(pin) == expectRead);
        assert(ntasi_t8152_gpio_can_write(pin) == expectWrite);
    }
    assert(ntasi_t8152_gpio_offset(202u) == 808u);
    assert(ntasi_t8152_gpio_output_word(0xFFFF006Fu, true) == 0xFFFF0003u);
    assert(ntasi_t8152_gpio_output_word(0xFFFF006Fu, false) == 0xFFFF0002u);

    /* Paged ADMAC register offsets */
    assert(ntasi_t8152_admac_chan_base(NTASI_T8152_CH_HPAI_RX) == 0x88000u);
    assert(ntasi_t8152_admac_desc_write_reg(NTASI_T8152_CH_HPAI_RX) == 0x14008u);
    assert(ntasi_t8152_admac_report_read_reg(NTASI_T8152_CH_HPAI_RX) == 0x14108u);
    assert(ntasi_t8152_admac_chan_base(NTASI_T8152_CH_SPKR_TX) == 0x44000u);
    assert(ntasi_t8152_admac_chan_base(NTASI_T8152_CH_SENSE_RX) == 0x84000u);
    assert(ntasi_t8152_admac_chan_base(NTASI_T8152_CH_COUT_TX) == 0x54000u);
    assert(ntasi_t8152_admac_chan_base(NTASI_T8152_CH_CIN_RX) == 0x94000u);

    /* Carveouts & FIFOCTL */
    assert(ntasi_t8152_admac_ns_carveout_size_word() == 0x04800000u);
    assert(ntasi_t8152_admac_ns_carveout_word(NTASI_T8152_NS_SLICE_SPKR, &word) == NTASI_AOP_OK);
    assert(word == 0x04800100u);
    assert(ntasi_t8152_admac_ns_carveout_word(NTASI_T8152_NS_SLICE_JACK, &word) == NTASI_AOP_OK);
    assert(word == 0x04801300u);
    assert(ntasi_t8152_admac_ns_carveout_word(6u, &word) == NTASI_AOP_ERR_UNSUPPORTED);
    assert(ntasi_t8152_admac_ns_fifoctl_word(true) == 0x04800240u);
    assert(ntasi_t8152_admac_ns_fifoctl_word(false) == 0x00000240u);
    assert(ntasi_t8152_admac_leap_carveout_keep(0x04000200u, 0x1000u) == 0x04000200u);
    assert(ntasi_t8152_admac_leap_carveout_keep(0x00000000u, 0x1000u) == 0x08000000u);

    /* Mutual exclusion on admac_base_ns */
    ntasi_t8152_arbiter_init(&arb);
    assert(ntasi_t8152_arbiter_acquire(&arb, NTASI_T8152_CH_SPKR_TX));
    assert(!ntasi_t8152_arbiter_acquire(&arb, NTASI_T8152_CH_COUT_TX));
    assert(ntasi_t8152_arbiter_acquire(&arb, NTASI_T8152_CH_SENSE_RX));
    assert(!ntasi_t8152_arbiter_acquire(&arb, NTASI_T8152_CH_CIN_RX));
    ntasi_t8152_arbiter_release(&arb, NTASI_T8152_CH_SPKR_TX);
    assert(ntasi_t8152_arbiter_acquire(&arb, NTASI_T8152_CH_COUT_TX));
}

static void test_j804_amps_and_speaker_safety(void)
{
    static const uint8_t expectAddrs[6] = { 0x38u, 0x3Bu, 0x39u, 0x3Cu, 0x3Au, 0x3Du };
    uint8_t bop[24];
    uint32_t i;
    struct ntasi_spksafe_supervisor sup;
    int16_t frames[4096 * 12];

    for (i = 0u; i < 24u; i++)
        bop[i] = (uint8_t)(0x10u + i);

    /* DVC hard floor >= 40 (-20 dB) ALWAYS, even if handoff asks for 0! */
    assert(ntasi_t8152_clamp_dvc(0u, 0u) == 40u);
    assert(ntasi_t8152_clamp_dvc(10u, 40u) == 40u);
    assert(ntasi_t8152_clamp_dvc(40u, 50u) == 50u);
    assert(ntasi_t8152_clamp_dvc(250u, 40u) == NTASI_TAS2764_DVC_CHIP_MAX);

    for (i = 0u; i < NTASI_T8152_AMP_COUNT; i++) {
        struct ntasi_t8152_amp_init_params p;
        struct ntasi_tas2764_write script[NTASI_T8152_AMP_MAX_INIT_WRITES];
        size_t count = 0u;
        size_t j;
        bool sawDcBlk1 = false;
        bool sawNbIfCfg1 = false;
        bool sawNbIfCfg4 = false;
        bool sawHpf = false;

        assert(ntasi_t8152_j804_amps[i].i2c_addr == expectAddrs[i]);
        assert(ntasi_t8152_j804_amps[i].tdm_slot == i);
        assert(ntasi_t8152_j804_amps[i].vmon_slot == i * 4u);
        assert(ntasi_t8152_j804_amps[i].imon_slot == i * 4u + 2u);
        assert(ntasi_t8152_j804_speakers[i].vs_chan == i * 2u);
        assert(ntasi_t8152_j804_speakers[i].is_chan == i * 2u + 1u);

        memset(&p, 0, sizeof(p));
        p.amp_index = i;
        p.amp_gain = 31u; /* intentionally excessive: must clamp to 15! */
        p.dvc = 0u;       /* intentionally 0 dB: must clamp to >= 40! */
        p.bop_config = bop;

        assert(ntasi_t8152_build_amp_init_script(&p, script,
                                                 NTASI_T8152_AMP_MAX_INIT_WRITES,
                                                 &count) == NTASI_TAS2764_OK);
        assert(ntasi_tas2764_audit_script(script, count) == NTASI_TAS2764_OK);

        /* Clamps MUST come right after PAGE 0 + SW_RST (indices 2 and 3)! */
        assert(script[1].reg == NTASI_TAS2764_REG_SW_RST);
        assert(script[2].reg == NTASI_TAS2764_REG_CHNL_0);
        assert(((script[2].value & NTASI_TAS2764_CHNL_0_GAIN_MASK) >> 1) == 15u);
        assert(script[3].reg == NTASI_TAS2764_REG_DVC);
        assert(script[3].value >= 40u);

        for (j = 0u; j < count; j++) {
            /* NEVER disable Thermal TH1 (page 1 reg 0x47) or write page 0 reg 0x07! */
            assert(!(script[j].page == 1u && script[j].reg == 0x47u));
            assert(!(script[j].page == 0u && script[j].reg == 0x07u));
            if (script[j].page == 0u && script[j].reg == NTASI_TAS2764_REG_DC_BLK1 &&
                script[j].value == NTASI_T8152_DC_BLK1_VALUE)
                sawDcBlk1 = true;
            if (script[j].page == 0u && script[j].reg == NTASI_TAS2764_REG_TDM_CFG1 &&
                script[j].value == 0x02u)
                sawNbIfCfg1 = true;
            if (script[j].page == 0u && script[j].reg == NTASI_TAS2764_REG_TDM_CFG4 &&
                script[j].value == NTASI_T8152_TDM_CFG4_VALUE)
                sawNbIfCfg4 = true;
            if (script[j].page == 0u && script[j].reg == NTASI_TAS2764_REG_DC_BLK0) {
                uint8_t expectHpf = (i >= 4u) ? NTASI_TAS2764_HPF_800HZ : NTASI_TAS2764_HPF_2HZ;
                assert(script[j].value == expectHpf);
                sawHpf = true;
            }
        }
        assert(sawDcBlk1 && sawNbIfCfg1 && sawNbIfCfg4 && sawHpf);
    }

    /* AppleSpeakerSafetyCore integration with J804 speaker configs */
    ntasi_spksafe_supervisor_init(&sup, &ntasi_spksafe_j414s_globals,
                                  ntasi_t8152_j804_speakers, 40u, true, 1000000ULL);
    assert(!sup.armed && !sup.tripped);
    assert(ntasi_spksafe_supervisor_verdict(&sup) == NTASI_SPKSAFE_VERDICT_MUTED);
    assert(ntasi_spksafe_supervisor_dvc(&sup, 0u) == NTASI_TAS2764_DVC_CHIP_MAX);

    /* Feed 4 quiet blocks -> arm cleanly */
    memset(frames, 0, sizeof(frames));
    for (i = 0u; i < NTASI_SPKSAFE_ARM_MIN_BLOCKS; i++) {
        (void)ntasi_spksafe_supervisor_on_sense_block(&sup, 1000000ULL + (i + 1u) * 850000ULL,
                                                      frames, 4096u, 48000u);
    }
    assert(ntasi_spksafe_supervisor_arm(&sup, 5000000ULL));
    assert(sup.armed && !sup.tripped);
    assert(ntasi_spksafe_supervisor_dvc(&sup, 0u) >= 40u);

    /* Die temp >= 100 C trips immediately (raw = 100 + 93 = 193) */
    ntasi_spksafe_supervisor_on_die_temp(&sup, 4u, 193u);
    assert(sup.tripped);
    assert((sup.trip_mask & NTASI_SPKSAFE_TRIP_DIE_TEMP) != 0u);
    assert(ntasi_spksafe_supervisor_dvc(&sup, 4u) == NTASI_TAS2764_DVC_CHIP_MAX);
}

static void test_cs42l84_jack(void)
{
    uint8_t lsb = 0u, msb = 0u;
    struct ntasi_cs42l84_write script[NTASI_T8152_CS42L84_MAX_SCRIPT];
    size_t count = 0u, split = 0u;
    struct ntasi_cs42l84_write bad[2] = {
        { NTASI_CS42L84_REG_DACA_VOL_LSB, 0xFFu, 0x02u },
        { NTASI_CS42L84_REG_DACA_VOL_MSB, 0xFFu, 0x00u }, /* +1.0 dB -> MUST FAIL */
    };

    /* DAC volume hard-capped <= 0.0 dB */
    ntasi_t8152_cs42l84_dac_vol_regs(20, &lsb, &msb);
    assert(lsb == 0x00u && msb == 0x00u);
    ntasi_t8152_cs42l84_dac_vol_regs(-12, &lsb, &msb);
    assert(lsb == 0xF4u && msb == 0x01u);

    assert(ntasi_t8152_cs42l84_audit_script(bad, 2u) == NTASI_CS42L84_ERR_SAFETY);

    assert(ntasi_t8152_cs42l84_build_init(script, NTASI_T8152_CS42L84_MAX_SCRIPT, &count) ==
           NTASI_CS42L84_OK);
    assert(count > 10u);
    assert(ntasi_t8152_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);

    assert(ntasi_t8152_cs42l84_build_clock_start(48000u, 3072000u,
                                                 script, NTASI_T8152_CS42L84_MAX_SCRIPT,
                                                 &count, &split) == NTASI_CS42L84_OK);
    assert(split > 0u && split < count);

    /* Playback start clamps positive volume to 0 dB and passes audit */
    assert(ntasi_t8152_cs42l84_build_playback_start(+50, script,
                                                    NTASI_T8152_CS42L84_MAX_SCRIPT,
                                                    &count) == NTASI_CS42L84_OK);
    assert(ntasi_t8152_cs42l84_audit_script(script, count) == NTASI_CS42L84_OK);

    assert(ntasi_t8152_cs42l84_build_capture_start(16u, 1u, true, script,
                                                   NTASI_T8152_CS42L84_MAX_SCRIPT,
                                                   &count) == NTASI_CS42L84_OK);
}

static void test_converters_and_render_verdict(void)
{
    uint32_t hpaiSrc[3] = { 0x3F000000u, 0xBF000000u, 0x3F800000u }; /* +0.5, -0.5, +1.0 */
    int16_t hpaiOut16[2] = { 0 };
    int32_t cinSrc[1] = { 0x12345600 };
    uint8_t cinOut24[3] = { 0 };
    int16_t stereo16[2] = { 0x1234, (int16_t)0xF000 };
    int32_t spkrOut[6] = { 0 };
    int32_t coutOut[2] = { 0 };

    /* Pure-integer IEEE-754 f32 bits -> s32 */
    assert(ntasi_t8152_f32bits_to_s32(0x00000000u) == 0);
    assert(ntasi_t8152_f32bits_to_s32(0x3F000000u) == 0x40000000);
    assert(ntasi_t8152_f32bits_to_s32(0xBF000000u) == -0x40000000);
    assert(ntasi_t8152_f32bits_to_s32(0x3F800000u) == INT32_MAX);
    assert(ntasi_t8152_f32bits_to_s32(0xBF800000u) == INT32_MIN);
    assert(ntasi_t8152_f32bits_to_s32(0x7FC00000u) == 0); /* NaN -> 0 */
    assert(ntasi_t8152_f32bits_to_s32(0x7F800000u) == INT32_MAX);
    assert(ntasi_t8152_f32bits_to_s32(0xFF800000u) == INT32_MIN);

    ntasi_t8152_convert_hpai_frames(hpaiSrc, (uint8_t *)hpaiOut16, 1u, 2u, 16u, false);
    assert(hpaiOut16[0] == 0x4000);
    assert(hpaiOut16[1] == -0x4000);

    ntasi_t8152_convert_cin_frames(cinSrc, cinOut24, 1u, 24u);
    assert(cinOut24[0] == 0x56u && cinOut24[1] == 0x34u && cinOut24[2] == 0x12u);

    /* S24_LE words: the serializer sends the low 24 bits. An MSB-aligned
     * word (0x12340000) would put 0x340000 on the wire: noise. */
    ntasi_t8152_convert_to_cout_frames((const uint8_t *)stereo16, coutOut, 1u, 16u);
    assert(coutOut[0] == 0x00123400);
    assert((uint32_t)coutOut[1] == 0xFFF00000u);
    assert(ntasi_t8152_s24_word_value(coutOut[0]) == 0x123400);
    assert(ntasi_t8152_s24_word_value(coutOut[1]) == -0x100000);
    assert(ntasi_t8152_s24_word_value(0x12340000) == 0x340000); /* the old bug */

    ntasi_t8152_convert_to_spkr_frames((const uint8_t *)stereo16, spkrOut, 1u, 16u);
    assert(spkrOut[0] == 0x00123400 && spkrOut[2] == 0x00123400 && spkrOut[4] == 0x00123400);
    assert((uint32_t)spkrOut[1] == 0xFFF00000u && (uint32_t)spkrOut[3] == 0xFFF00000u &&
           (uint32_t)spkrOut[5] == 0xFFF00000u);

    /* 32-bit and 24-bit sources: the top 24 bits, sign-extended. */
    {
        int32_t s32src[2] = { 0x7FFFFFFF, (int32_t)0x80000000u };
        uint8_t s24src[6] = { 0x56u, 0x34u, 0x12u, 0x00u, 0x00u, 0x80u };
        int32_t o[2];
        ntasi_t8152_convert_to_cout_frames((const uint8_t *)s32src, o, 1u, 32u);
        assert(o[0] == 0x007FFFFF && (uint32_t)o[1] == 0xFF800000u);
        ntasi_t8152_convert_to_cout_frames(s24src, o, 1u, 24u);
        assert(o[0] == 0x00123456 && (uint32_t)o[1] == 0xFF800000u);
    }

    /* Render packet verdicts incl. 32-bit wrap */
    assert(ntasi_t8152_render_packet_verdict(10u, 4u, false, 10u, 0u) == NTASI_T8152_RPACKET_OK);
    assert(ntasi_t8152_render_packet_verdict(10u, 4u, false, 13u, 0u) == NTASI_T8152_RPACKET_OK);
    assert(ntasi_t8152_render_packet_verdict(10u, 4u, false, 9u, 0u) == NTASI_T8152_RPACKET_LATE);
    assert(ntasi_t8152_render_packet_verdict(10u, 4u, false, 14u, 0u) == NTASI_T8152_RPACKET_OVERRUN);
    assert(ntasi_t8152_render_packet_verdict(10u, 4u, true, 10u, 0u) == NTASI_T8152_RPACKET_AFTER_EOS);
    assert(ntasi_t8152_render_packet_verdict(10u, 4u, false, 10u, 1u) == NTASI_T8152_RPACKET_BAD_FLAGS);
    assert(ntasi_t8152_render_packet_verdict(0xFFFFFFFFu, 4u, false, 1u, 0u) == NTASI_T8152_RPACKET_OK);
    assert(ntasi_t8152_render_packet_verdict(0u, 4u, false, 0xFFFFFFFFu, 0u) == NTASI_T8152_RPACKET_LATE);
}

/* The render cursor must free-run before the first SetRenderPacket (the
 * engine pre-fills and waits for a completion: gating there deadlocks), must
 * play silence rather than stale data for unreleased packets once in packet
 * mode, and must honour EOS. */
static void test_render_cursor(void)
{
    struct ntasi_t8152_render_cursor c;
    bool silence = true;

    memset(&c, 0, sizeof(c));
    c.packet_count = 2u;
    c.packet_size = 480u * 4u;   /* 480 stereo S16 frames */
    c.frame_bytes = 4u;

    /* Run, no SetRenderPacket yet: the pre-filled packet 0 is consumed. */
    assert(ntasi_t8152_render_next_chunk(&c, 480u, &silence) == 480u && !silence);
    c.byte_offset = 100u * 4u;
    assert(ntasi_t8152_render_next_chunk(&c, 480u, &silence) == 380u && !silence);
    assert(ntasi_t8152_render_next_chunk(&c, 50u, &silence) == 50u);

    /* Packet mode: released packet plays, unreleased plays silence but moves. */
    c.byte_offset = 0u;
    c.current_packet = 7u;
    c.client_packet_valid = true;
    c.last_client_packet = 7u;
    assert(ntasi_t8152_render_next_chunk(&c, 480u, &silence) == 480u && !silence);
    c.last_client_packet = 8u;
    assert(ntasi_t8152_render_next_chunk(&c, 480u, &silence) == 480u && !silence);
    c.last_client_packet = 6u;
    assert(ntasi_t8152_render_next_chunk(&c, 480u, &silence) == 480u && silence);
    /* 32-bit wrap. */
    c.current_packet = 0u;
    c.last_client_packet = 0xFFFFFFFFu;
    assert(ntasi_t8152_render_next_chunk(&c, 480u, &silence) == 480u && silence);
    c.last_client_packet = 0u;
    assert(ntasi_t8152_render_next_chunk(&c, 480u, &silence) == 480u && !silence);

    /* EOS: only the valid bytes of the EOS packet, then stop. */
    c.current_packet = 9u;
    c.last_client_packet = 9u;
    c.eos_seen = true;
    c.eos_packet = 9u;
    c.eos_length = 100u * 4u;
    assert(ntasi_t8152_render_next_chunk(&c, 480u, &silence) == 100u);
    c.byte_offset = 100u * 4u;
    assert(ntasi_t8152_render_next_chunk(&c, 480u, &silence) == 0u);
    c.current_packet = 10u;
    c.byte_offset = 0u;
    assert(ntasi_t8152_render_next_chunk(&c, 480u, &silence) == 0u);

    /* Malformed rings render nothing. */
    c.eos_seen = false;
    c.frame_bytes = 7u; /* 1920 is not a whole number of 7-byte frames */
    assert(ntasi_t8152_render_next_chunk(&c, 480u, &silence) == 0u);
    assert(ntasi_t8152_render_next_chunk(NULL, 480u, &silence) == 0u);
}

int main(void)
{
    test_handoff_and_arena();
    test_mailbox_setup_and_epic();
    test_pmgr_gpio_and_admac();
    test_j804_amps_and_speaker_safety();
    test_cs42l84_jack();
    test_converters_and_render_verdict();
    test_render_cursor();
    printf("apple-aop-t8152: all tests passed\n");
    return 0;
}
