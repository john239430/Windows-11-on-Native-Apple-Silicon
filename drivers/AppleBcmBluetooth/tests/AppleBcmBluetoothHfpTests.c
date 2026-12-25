/* SPDX-License-Identifier: MIT */
#include "../AppleBcmBtHfpCore.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            exit(1);                                                           \
        }                                                                      \
    } while (0)

static void
TestWriteScoPcmCommand(void)
{
    uint8_t cmd[16];
    size_t len = AppleBcmBtBuildWriteScoPcmIntParamCommand(
        cmd, sizeof(cmd), APPLE_BCM_BT_SCO_ROUTING_HCI);

    CHECK(len == 8u);
    CHECK(cmd[0] == 0x1cu && cmd[1] == 0xfcu && cmd[2] == 0x05u);
    CHECK(cmd[3] == 0x01u);
    CHECK(AppleBcmBtBuildWriteScoPcmIntParamCommand(cmd, 7u, 1u) == 0u);
}

static void
TestHciScoSnoopAndFraming(void)
{
    APPLE_BCM_BT_SCO_LINK_STATE state;
    /* HCI_Synchronous_Connection_Complete (0x2C): mSBC transparent 60/60 */
    uint8_t evMsbc[19] = {
        0x2cu, 17u,
        0x00u,             /* status OK */
        0x0bu, 0x00u,      /* handle = 0x000B */
        0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u,
        0x02u,             /* eSCO */
        12u, 2u,           /* tx interval, retrans window */
        60u, 0u,           /* rx pkt len = 60 */
        60u, 0u,           /* tx pkt len = 60 */
        0x03u              /* AirMode = Transparent (mSBC) */
    };
    uint8_t evDiscOther[6] = { 0x05u, 4u, 0x00u, 0x0cu, 0x00u, 0x13u };
    uint8_t evDiscSco[6] = { 0x05u, 4u, 0x00u, 0x0bu, 0x00u, 0x13u };
    uint8_t pkt[80];
    uint8_t payload[60];
    uint16_t handle = 0u;
    uint8_t psf = 0u;
    const uint8_t *parsed = NULL;
    uint8_t parsedLen = 0u;

    memset(&state, 0, sizeof(state));
    CHECK(AppleBcmBtHciSnoopScoEvent(evMsbc, sizeof(evMsbc), &state) == 1);
    CHECK(state.Active == 1u);
    CHECK(state.Handle == 0x000bu);
    CHECK(state.AirMode == APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT);
    CHECK(state.RxPacketLen == 60u && state.TxPacketLen == 60u);
    CHECK(state.LinkRateHz == 16000u);

    /* Unrelated ACL disconnect must NOT clear SCO link */
    CHECK(AppleBcmBtHciSnoopScoEvent(evDiscOther, sizeof(evDiscOther), &state) == 0);
    CHECK(state.Active == 1u);

    /* Matching handle disconnect closes SCO link */
    CHECK(AppleBcmBtHciSnoopScoEvent(evDiscSco, sizeof(evDiscSco), &state) == -1);
    CHECK(state.Active == 0u);

    /* SCO 3-byte packet build & parse */
    memset(payload, 0x5au, sizeof(payload));
    CHECK(AppleBcmBtScoBuildPacket(pkt, sizeof(pkt), 0x0123u, payload, 60u) == 63u);
    pkt[1] |= (2u << 4); /* simulate PSF = 2 (NO_DATA) */
    CHECK(AppleBcmBtScoParsePacket(pkt, 63u, &handle, &psf, &parsed, &parsedLen) == 1);
    CHECK(handle == 0x0123u);
    CHECK(psf == APPLE_BCM_BT_SCO_PSF_NO_DATA);
    CHECK(parsedLen == 60u);
    CHECK(parsed == pkt + 3);
    /* Truncated packet rejected */
    CHECK(AppleBcmBtScoParsePacket(pkt, 62u, &handle, &psf, &parsed, &parsedLen) == 0);
}

static void
TestMsbcCrcBitAllocAndSilence(void)
{
    APPLE_BCM_BT_MSBC_ENCODER enc;
    APPLE_BCM_BT_MSBC_DECODER dec;
    int16_t zeros[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME];
    int16_t decoded[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME];
    uint8_t frame[APPLE_BCM_BT_MSBC_FRAME_BYTES];
    uint8_t h2[APPLE_BCM_BT_MSBC_H2_PACKET_BYTES];
    uint8_t sf[8] = { 10u, 8u, 7u, 6u, 5u, 4u, 3u, 2u };
    uint8_t bits[8];
    unsigned sum = 0u;
    unsigned i;

    memset(zeros, 0, sizeof(zeros));
    AppleBcmBtMsbcEncoderInit(&enc);
    AppleBcmBtMsbcDecoderInit(&dec);

    CHECK(AppleBcmBtMsbcEncodeFrame(&enc, zeros, frame) == 1);
    CHECK(frame[0] == 0xadu && frame[1] == 0x00u && frame[2] == 0x00u);
    /* Official HFP 1.6 mSBC silence CRC-8 = 0xC5 */
    CHECK(frame[3] == 0xc5u);
    CHECK(AppleBcmBtMsbcDecodeFrame(&dec, frame, decoded) == 1);
    for (i = 0u; i < APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME; i++)
        CHECK(decoded[i] == 0);

    /* Bitpool must sum to exactly 26 */
    AppleBcmBtMsbcBitAlloc(sf, bits);
    for (i = 0u; i < 8u; i++)
        sum += bits[i];
    CHECK(sum == APPLE_BCM_BT_MSBC_BITPOOL);

    /* H2 sequence rotation */
    CHECK(AppleBcmBtMsbcEncodeH2Packet(&enc, zeros, h2) == 1);
    CHECK(h2[0] == 0x01u && h2[1] == 0x08u && h2[2] == 0xadu && h2[59] == 0x00u);
    CHECK(AppleBcmBtMsbcEncodeH2Packet(&enc, zeros, h2) == 1);
    CHECK(h2[1] == 0x38u);
    CHECK(AppleBcmBtMsbcEncodeH2Packet(&enc, zeros, h2) == 1);
    CHECK(h2[1] == 0xc8u);
    CHECK(AppleBcmBtMsbcEncodeH2Packet(&enc, zeros, h2) == 1);
    CHECK(h2[1] == 0xf8u);
    CHECK(AppleBcmBtMsbcEncodeH2Packet(&enc, zeros, h2) == 1);
    CHECK(h2[1] == 0x08u);
}

static void
TestMsbcRoundTripSnr(void)
{
    APPLE_BCM_BT_MSBC_ENCODER enc;
    APPLE_BCM_BT_MSBC_DECODER dec;
    const unsigned frames = 12u;
    const unsigned total = frames * APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME;
    int16_t inp[12 * APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME];
    int16_t out[12 * APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME];
    uint8_t h2[APPLE_BCM_BT_MSBC_H2_PACKET_BYTES];
    unsigned f, n;
    double sig = 0.0, err = 0.0, snr;

    for (n = 0u; n < total; n++) {
        double t = (double)n / 16000.0;
        double s = 14000.0 * sin(2.0 * 3.14159265358979323846 * 1000.0 * t) +
                   6000.0 * sin(2.0 * 3.14159265358979323846 * 2700.0 * t);
        inp[n] = (int16_t)llround(s);
    }

    AppleBcmBtMsbcEncoderInit(&enc);
    AppleBcmBtMsbcDecoderInit(&dec);

    for (f = 0u; f < frames; f++) {
        size_t got;
        CHECK(AppleBcmBtMsbcEncodeH2Packet(
                  &enc, &inp[f * APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME], h2) == 1);
        got = AppleBcmBtMsbcDecoderFeed(
            &dec, h2, sizeof(h2), APPLE_BCM_BT_SCO_PSF_OK,
            &out[f * APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME],
            APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME);
        CHECK(got == APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME);
    }
    CHECK(dec.FramesDecoded == frames);
    CHECK(dec.CrcErrors == 0u);

    /* Exact A2DP 8-subband polyphase delay is 73 samples */
    for (n = 240u; n < total - 73u; n++) {
        double d = (double)inp[n] - (double)out[n + 73u];
        sig += (double)inp[n] * (double)inp[n];
        err += d * d;
    }
    snr = 10.0 * log10(sig / (err + 1e-12));
    printf("mSBC 1kHz+2.7kHz round-trip SNR = %.2f dB\n", snr);
    CHECK(snr > 24.0);
}

static void
TestMsbcSegmentedResyncAndPlc(void)
{
    APPLE_BCM_BT_HFP_PIPELINE txPipe;
    APPLE_BCM_BT_HFP_PIPELINE rxPipe;
    int16_t tone[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME * 6];
    int16_t cap[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME * 6];
    uint8_t scoPayload[48];
    unsigned i;

    for (i = 0u; i < sizeof(tone) / sizeof(tone[0]); i++)
        tone[i] = (int16_t)(12000.0 * sin(2.0 * 3.14159265358979323846 * 800.0 * (double)i / 16000.0));

    /* Test 48-byte SCO segmentation (non-multiple of 60-byte mSBC H2 frame!) */
    AppleBcmBtHfpPipelineReset(&txPipe, APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT, 48u, 48u);
    AppleBcmBtHfpPipelineReset(&rxPipe, APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT, 48u, 48u);

    /* Feed leading garbage bytes to verify resynchronization */
    {
        uint8_t junk[7] = { 0xffu, 0x01u, 0x99u, 0x00u, 0x55u, 0xadu, 0x11u };
        (void)AppleBcmBtHfpPipelineOnScoRx(&rxPipe, APPLE_BCM_BT_SCO_PSF_OK, junk, sizeof(junk));
    }

    CHECK(AppleBcmBtHfpPipelineWriteRender(&txPipe, tone, 600u, 16000u) == 600u);
    for (i = 0u; i < 6u; i++) {
        CHECK(AppleBcmBtHfpPipelinePullScoTx(&txPipe, scoPayload, 48u) == 48u);
        (void)AppleBcmBtHfpPipelineOnScoRx(&rxPipe, APPLE_BCM_BT_SCO_PSF_OK, scoPayload, 48u);
    }
    /* 6 * 48 = 288 bytes -> 4 complete 60-byte mSBC frames = 480 samples */
    CHECK(rxPipe.Decoder.FramesDecoded == 4u);
    CHECK(AppleBcmBtPcmRingAvailable(&rxPipe.RxPcm) == 480u);

    /* Inject a lost SCO packet (PSF = NO_DATA) -> emits 120 PLC samples */
    CHECK(AppleBcmBtHfpPipelineOnScoRx(&rxPipe, APPLE_BCM_BT_SCO_PSF_NO_DATA, NULL, 0u) == 120u);
    CHECK(rxPipe.Decoder.PlcFrames == 1u);
    CHECK(AppleBcmBtHfpPipelineReadCapture(&rxPipe, cap, 600u, 16000u) == 600u);

    /* Verify non-zero audio came through */
    {
        int64_t energy = 0;
        for (i = 120u; i < 480u; i++)
            energy += (int64_t)cap[i] * (int64_t)cap[i];
        CHECK(energy > 100000000LL);
    }
}

static void
TestCvsdAndRateAdaptation(void)
{
    APPLE_BCM_BT_HFP_PIPELINE pipe;
    int16_t render16k[320];
    int16_t cap16k[320];
    uint8_t sco60[60];
    unsigned i;

    for (i = 0u; i < 320u; i++)
        render16k[i] = (int16_t)(10000.0 * sin(2.0 * 3.14159265358979323846 * 500.0 * (double)i / 16000.0));

    /* CVSD 8 kHz link while Windows client runs at 16 kHz */
    AppleBcmBtHfpPipelineReset(&pipe, APPLE_BCM_BT_SCO_AIR_MODE_CVSD, 60u, 60u);
    CHECK(pipe.LinkRateHz == 8000u);

    CHECK(AppleBcmBtHfpPipelineWriteRender(&pipe, render16k, 320u, 16000u) == 160u);
    /* Pull 5 packets of 60 bytes (30 samples each = 150 samples) and loop into RX */
    for (i = 0u; i < 5u; i++) {
        CHECK(AppleBcmBtHfpPipelinePullScoTx(&pipe, sco60, 60u) == 60u);
        CHECK(AppleBcmBtHfpPipelineOnScoRx(&pipe, APPLE_BCM_BT_SCO_PSF_OK, sco60, 60u) == 30u);
    }
    CHECK(AppleBcmBtPcmRingAvailable(&pipe.RxPcm) == 150u);
    CHECK(AppleBcmBtHfpPipelineReadCapture(&pipe, cap16k, 300u, 16000u) == 300u);

    /* Check correlation between render16k and looped-back cap16k */
    {
        int64_t energy = 0;
        for (i = 20u; i < 280u; i++)
            energy += (int64_t)cap16k[i] * (int64_t)cap16k[i];
        CHECK(energy > 100000000LL);
    }
}

static void
TestPcmRingWrapAndBounds(void)
{
    APPLE_BCM_BT_PCM_RING ring;
    int16_t buf[512];
    int16_t out[512];
    unsigned r, i;

    AppleBcmBtPcmRingInit(&ring);
    /* Wrap around the 4096-sample ring multiple times */
    for (r = 0u; r < 20u; r++) {
        for (i = 0u; i < 512u; i++)
            buf[i] = (int16_t)((r * 512u + i) & 0x7fffu);
        CHECK(AppleBcmBtPcmRingWrite(&ring, buf, 512u) == 512u);
        CHECK(AppleBcmBtPcmRingRead(&ring, out, 512u) == 512u);
        CHECK(memcmp(buf, out, sizeof(buf)) == 0);
    }
    CHECK(ring.Overruns == 0u && ring.Underruns == 0u);

    /* Underrun zero-fills tail cleanly */
    memset(out, 0x7f, sizeof(out));
    CHECK(AppleBcmBtPcmRingRead(&ring, out, 64u) == 0u);
    for (i = 0u; i < 64u; i++)
        CHECK(out[i] == 0);
    CHECK(ring.Underruns == 1u);
}

static void
TestEnhancedSetupHostPcm16k(void)
{
    /* Exact 62-byte HCI_Enhanced_Setup_Synchronous_Connection (0x043D) captured
     * live on J514s/BCM4388 with AirPods Pro: mSBC over the air (0x05) with
     * controller-transcoded 16 kHz 16-bit 2's complement Linear PCM (0x04, 32 kB/s)
     * on the host SCO rings (240 B every 7.5 ms = 120 samples). */
    static const uint8_t kCmd043D[62] = {
        0x3d, 0x04, 0x3b, 0x0d, 0x00, 0x40, 0x1f, 0x00, 0x00, 0x40, 0x1f, 0x00, 0x00,
        0x05, 0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x3c, 0x00, 0x3c,
        0x00, 0x00, 0x7d, 0x00, 0x00, 0x00, 0x7d, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,
        0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x10, 0x00, 0x02, 0x02, 0x00,
        0x00, 0x01, 0x01, 0x10, 0x10, 0x0d, 0x00, 0x80, 0x03, 0x02
    };
    uint8_t evOpen[19] = {
        0x2c, 17, 0x00, 0x06, 0x00,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66,
        0x02, 12, 4,
        60, 0, 60, 0,
        0x03
    };
    APPLE_BCM_BT_SCO_HOST_CONFIG cfg;
    APPLE_BCM_BT_SCO_LINK_STATE st;
    APPLE_BCM_BT_HFP_PIPELINE pipe;
    uint8_t rxPayload[240];
    uint8_t txPayload[240];
    int16_t cap[120];
    int16_t ren[120];
    unsigned i;

    memset(&cfg, 0, sizeof(cfg));
    memset(&st, 0, sizeof(st));
    CHECK(AppleBcmBtHciSnoopScoSetupCommand(kCmd043D, sizeof(kCmd043D), &cfg) == 1);
    CHECK(cfg.Valid == 1u);
    CHECK(cfg.HostPcm == 1u);
    CHECK(cfg.HostRateHz == 16000u);

    CHECK(AppleBcmBtHciSnoopScoEvent(evOpen, sizeof(evOpen), &st) == 1);
    AppleBcmBtScoApplyHostConfig(&st, &cfg);
    CHECK(st.Active == 1u);
    CHECK(st.HostPcm == 1u);
    CHECK(st.LinkRateHz == 16000u);
    CHECK(st.RxPacketLen == 240u);
    CHECK(st.TxPacketLen == 240u);

    AppleBcmBtHfpPipelineResetEx(&pipe, st.AirMode, st.HostPcm, st.LinkRateHz,
                                 st.TxPacketLen, st.RxPacketLen);
    for (i = 0u; i < 120u; i++) {
        int16_t v = (int16_t)(-3000 + (int)i * 50);
        rxPayload[i * 2u] = (uint8_t)((uint16_t)v & 0xffu);
        rxPayload[i * 2u + 1u] = (uint8_t)(((uint16_t)v >> 8) & 0xffu);
        ren[i] = (int16_t)(4000 - (int)i * 40);
    }
    CHECK(AppleBcmBtHfpPipelineOnScoRx(&pipe, APPLE_BCM_BT_SCO_PSF_OK, rxPayload,
                                       sizeof(rxPayload)) == 120u);
    CHECK(AppleBcmBtHfpPipelineReadCapture(&pipe, cap, 120u, 16000u) == 120u);
    for (i = 0u; i < 120u; i++)
        CHECK(cap[i] == (int16_t)(-3000 + (int)i * 50));

    CHECK(AppleBcmBtHfpPipelineWriteRender(&pipe, ren, 120u, 16000u) == 120u);
    CHECK(AppleBcmBtHfpPipelinePullScoTx(&pipe, txPayload, sizeof(txPayload)) == 240u);
    for (i = 0u; i < 120u; i++) {
        int16_t got = (int16_t)((uint16_t)txPayload[i * 2u] |
                                ((uint16_t)txPayload[i * 2u + 1u] << 8));
        CHECK(got == ren[i]);
    }

    /* Transparent host-coding variant must still select software mSBC (HostPcm=0). */
    {
        uint8_t cmdTrans[62];
        memcpy(cmdTrans, kCmd043D, sizeof(cmdTrans));
        cmdTrans[35] = APPLE_BCM_BT_CODING_FMT_TRANSPARENT;
        cmdTrans[40] = APPLE_BCM_BT_CODING_FMT_TRANSPARENT;
        CHECK(AppleBcmBtHciSnoopScoSetupCommand(cmdTrans, sizeof(cmdTrans), &cfg) == 1);
        CHECK(cfg.Valid == 1u && cfg.HostPcm == 0u && cfg.HostRateHz == 16000u);
    }
}

static void
TestPatchScoSetupDataPath(void)
{
    /* 62-byte HCI_Enhanced_Setup_Synchronous_Connection (0x043D) with
     * Input_Data_Path = 0x01, Output_Data_Path = 0x01 at offsets 53..54. */
    uint8_t cmd043d[62] = {
        0x3d, 0x04, 0x3b, 0x0d, 0x00, 0x40, 0x1f, 0x00, 0x00, 0x40, 0x1f, 0x00, 0x00,
        0x05, 0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x3c, 0x00, 0x3c,
        0x00, 0x00, 0x7d, 0x00, 0x00, 0x00, 0x7d, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,
        0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x10, 0x00, 0x02, 0x02, 0x00,
        0x00, 0x01, 0x01, 0x10, 0x10, 0x0d, 0x00, 0x80, 0x03, 0x02
    };
    /* 66-byte HCI_Enhanced_Accept_Synchronous_Connection_Request (0x043E):
     * 6-byte BD_ADDR instead of 2-byte handle -> data paths at offsets 57..58. */
    uint8_t cmd043e[66];
    uint8_t otherCmd[66];

    CHECK(AppleBcmBtHciPatchScoSetupDataPath(cmd043d, sizeof(cmd043d)) == 1);
    CHECK(cmd043d[53] == 0x00u && cmd043d[54] == 0x00u);
    /* Second call must be a no-op (already HCI data path). */
    CHECK(AppleBcmBtHciPatchScoSetupDataPath(cmd043d, sizeof(cmd043d)) == 0);

    memset(cmd043e, 0, sizeof(cmd043e));
    cmd043e[0] = 0x3eu;
    cmd043e[1] = 0x04u;
    cmd043e[2] = 63u;
    cmd043e[57] = 0x01u;
    cmd043e[58] = 0x02u;
    CHECK(AppleBcmBtHciPatchScoSetupDataPath(cmd043e, sizeof(cmd043e)) == 1);
    CHECK(cmd043e[57] == 0x00u && cmd043e[58] == 0x00u);
    CHECK(AppleBcmBtHciPatchScoSetupDataPath(cmd043e, sizeof(cmd043e)) == 0);

    /* Truncated buffers and unrelated opcodes must be rejected untouched. */
    cmd043e[57] = 0x01u;
    CHECK(AppleBcmBtHciPatchScoSetupDataPath(cmd043e, 65u) == 0);
    CHECK(cmd043e[57] == 0x01u);

    memset(otherCmd, 0x01, sizeof(otherCmd));
    otherCmd[0] = 0x03u;
    otherCmd[1] = 0x0cu;
    CHECK(AppleBcmBtHciPatchScoSetupDataPath(otherCmd, sizeof(otherCmd)) == 0);
    CHECK(otherCmd[53] == 0x01u && otherCmd[54] == 0x01u);
}

static void
TestLegacySyncConnVoiceSetting(void)
{
    APPLE_BCM_BT_SCO_HOST_CONFIG cfg;
    uint8_t cmd0428[20];
    uint8_t cmd0429[24];

    /* 0x0428 CVSD S1/S2: Max_Latency = 0x0007 (at 13..14), Voice_Setting = 0x0060 (at 15..16) */
    memset(cmd0428, 0, sizeof(cmd0428));
    cmd0428[0] = 0x28u;
    cmd0428[1] = 0x04u;
    cmd0428[2] = 17u;
    cmd0428[13] = 0x07u;
    cmd0428[14] = 0x00u;
    cmd0428[15] = 0x60u;
    cmd0428[16] = 0x00u;
    CHECK(AppleBcmBtHciSnoopScoSetupCommand(cmd0428, sizeof(cmd0428), &cfg) == 1);
    CHECK(cfg.Valid == 1u && cfg.HostPcm == 1u && cfg.HostRateHz == 8000u);

    /* 0x0428 CVSD with Max_Latency = 0xFFFF must still decode Voice_Setting = 0x0060 */
    cmd0428[13] = 0xffu;
    cmd0428[14] = 0xffu;
    CHECK(AppleBcmBtHciSnoopScoSetupCommand(cmd0428, sizeof(cmd0428), &cfg) == 1);
    CHECK(cfg.Valid == 1u && cfg.HostPcm == 1u && cfg.HostRateHz == 8000u);

    /* 0x0428 mSBC T2: Max_Latency = 0x000D (at 13..14), Voice_Setting = 0x0003 (at 15..16) */
    cmd0428[13] = 0x0du;
    cmd0428[14] = 0x00u;
    cmd0428[15] = 0x03u;
    cmd0428[16] = 0x00u;
    CHECK(AppleBcmBtHciSnoopScoSetupCommand(cmd0428, sizeof(cmd0428), &cfg) == 1);
    CHECK(cfg.Valid == 1u && cfg.HostPcm == 0u && cfg.HostRateHz == 16000u);

    /* Truncated 0x0428 (< 17 bytes) must be rejected */
    CHECK(AppleBcmBtHciSnoopScoSetupCommand(cmd0428, 16u, &cfg) == 0);

    /* 0x0429 CVSD: Max_Latency = 0x0007 (at 17..18), Voice_Setting = 0x0060 (at 19..20) */
    memset(cmd0429, 0, sizeof(cmd0429));
    cmd0429[0] = 0x29u;
    cmd0429[1] = 0x04u;
    cmd0429[2] = 21u;
    cmd0429[17] = 0x07u;
    cmd0429[18] = 0x00u;
    cmd0429[19] = 0x60u;
    cmd0429[20] = 0x00u;
    CHECK(AppleBcmBtHciSnoopScoSetupCommand(cmd0429, sizeof(cmd0429), &cfg) == 1);
    CHECK(cfg.Valid == 1u && cfg.HostPcm == 1u && cfg.HostRateHz == 8000u);

    /* 0x0429 mSBC: Max_Latency = 0x000D (at 17..18), Voice_Setting = 0x0003 (at 19..20) */
    cmd0429[17] = 0x0du;
    cmd0429[18] = 0x00u;
    cmd0429[19] = 0x03u;
    cmd0429[20] = 0x00u;
    CHECK(AppleBcmBtHciSnoopScoSetupCommand(cmd0429, sizeof(cmd0429), &cfg) == 1);
    CHECK(cfg.Valid == 1u && cfg.HostPcm == 0u && cfg.HostRateHz == 16000u);

    /* Truncated 0x0429 (< 21 bytes) must be rejected */
    CHECK(AppleBcmBtHciSnoopScoSetupCommand(cmd0429, 20u, &cfg) == 0);
}

int
main(void)
{
    TestWriteScoPcmCommand();
    TestHciScoSnoopAndFraming();
    TestLegacySyncConnVoiceSetting();
    TestMsbcCrcBitAllocAndSilence();
    TestMsbcRoundTripSnr();
    TestMsbcSegmentedResyncAndPlc();
    TestCvsdAndRateAdaptation();
    TestPcmRingWrapAndBounds();
    TestEnhancedSetupHostPcm16k();
    TestPatchScoSetupDataPath();
    printf("AppleBcmBluetoothHfpTests: all tests passed\n");
    return 0;
}
