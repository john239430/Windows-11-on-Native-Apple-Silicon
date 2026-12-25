/* SPDX-License-Identifier: MIT */
/*
 * Portable Bluetooth HFP / SCO / mSBC / CVSD core for AppleBcmBluetooth.
 *
 * Pure fixed-point integer C (no float/double anywhere). Implements:
 *   - Broadcom 0xFC1C SCO-over-HCI routing command builder;
 *   - HCI synchronous link state tracking (0x2C / 0x2D / 0x05);
 *   - HCI SCO packet header encode/decode;
 *   - Bluetooth HFP 1.6+ mSBC (16 kHz, 15 blocks, 8 subbands, bitpool 26,
 *     57-byte frame + 2-byte H2 header + 1-byte pad = 60 bytes) fixed-point
 *     encoder, decoder, CRC-8, streaming H2 resynchronizer, and basic PLC;
 *   - CVSD 8 kHz 16-bit linear PCM framing and 8<->16 kHz rate adaptation.
 */
#include "AppleBcmBtHfpCore.h"

#include <string.h>

/* ------------------------------------------------------------------ *
 * Exact Bluetooth A2DP Appendix B Table 12.22 8-subband filterbank
 * constants (Q17 prototype with alternating 16-tap polyphase sign,
 * and Q15 analysis/synthesis cosine modulation matrices).
 * ------------------------------------------------------------------ */

static const int32_t kMsbcProto8Q17[80] = {
         0,     21,     45,     73,    108,    149,    194,    234,
       264,    276,    261,    212,    118,    -23,   -216,   -458,
       742,   1052,   1371,   1671,   1921,   2085,   2126,   2008,
      1696,   1161,    383,   -644,  -1919,  -3422,  -5122,  -6971,
      8913,  10877,  12789,  14575,  16157,  17467,  18449,  19057,
     19262,  19057,  18449,  17467,  16157,  14575,  12789,  10877,
     -8913,  -6971,  -5122,  -3422,  -1919,   -644,    383,   1161,
      1696,   2008,   2126,   2085,   1921,   1671,   1371,   1052,
      -742,   -458,   -216,    -23,    118,    212,    261,    276,
       264,    234,    194,    149,    108,     73,     45,     21,
};

static const int32_t kMsbcCosAnaQ15[8][16] = {
    {  23170,  27246,  30274,  32138,  32768,  32138,  30274,  27246,
       23170,  18205,  12540,   6393,      0,  -6393, -12540, -18205 },
    { -23170,  -6393,  12540,  27246,  32768,  27246,  12540,  -6393,
      -23170, -32138, -30274, -18205,      0,  18205,  30274,  32138 },
    { -23170, -32138, -12540,  18205,  32768,  18205, -12540, -32138,
      -23170,   6393,  30274,  27246,      0, -27246, -30274,  -6393 },
    {  23170, -18205, -30274,   6393,  32768,   6393, -30274, -18205,
       23170,  27246, -12540, -32138,      0,  32138,  12540, -27246 },
    {  23170,  18205, -30274,  -6393,  32768,  -6393, -30274,  18205,
       23170, -27246, -12540,  32138,      0, -32138,  12540,  27246 },
    { -23170,  32138, -12540, -18205,  32768, -18205, -12540,  32138,
      -23170,  -6393,  30274, -27246,      0,  27246, -30274,   6393 },
    { -23170,   6393,  12540, -27246,  32768, -27246,  12540,   6393,
      -23170,  32138, -30274,  18205,      0, -18205,  30274, -32138 },
    {  23170, -27246,  30274, -32138,  32768, -32138,  30274, -27246,
       23170, -18205,  12540,  -6393,      0,   6393, -12540,  18205 },
};

static const int32_t kMsbcCosSynQ15[16][8] = {
    {  23170, -23170, -23170,  23170,  23170, -23170, -23170,  23170 },
    {  18205, -32138,   6393,  27246, -27246,  -6393,  32138, -18205 },
    {  12540, -30274,  30274, -12540, -12540,  30274, -30274,  12540 },
    {   6393, -18205,  27246, -32138,  32138, -27246,  18205,  -6393 },
    {      0,      0,      0,      0,      0,      0,      0,      0 },
    {  -6393,  18205, -27246,  32138, -32138,  27246, -18205,   6393 },
    { -12540,  30274, -30274,  12540,  12540, -30274,  30274, -12540 },
    { -18205,  32138,  -6393, -27246,  27246,   6393, -32138,  18205 },
    { -23170,  23170,  23170, -23170, -23170,  23170,  23170, -23170 },
    { -27246,   6393,  32138,  18205, -18205, -32138,  -6393,  27246 },
    { -30274, -12540,  12540,  30274,  30274,  12540, -12540, -30274 },
    { -32138, -27246, -18205,  -6393,   6393,  18205,  27246,  32138 },
    { -32768, -32768, -32768, -32768, -32768, -32768, -32768, -32768 },
    { -32138, -27246, -18205,  -6393,   6393,  18205,  27246,  32138 },
    { -30274, -12540,  12540,  30274,  30274,  12540, -12540, -30274 },
    { -27246,   6393,  32138,  18205, -18205, -32138,  -6393,  27246 },
};

/* A2DP Table 12.18 loudness offset8[0] for 16 kHz, 8 subbands. */
static const int8_t kMsbcLoudnessOffset8[8] = {
    -2, 0, 0, 0, 0, 0, 0, 1
};

/* HFP 1.6 Table 5.7 H2 synchronization sequence numbers. */
static const uint8_t kMsbcH2SeqTable[4] = {
    0x08u, 0x38u, 0xc8u, 0xf8u
};

/* ------------------------------------------------------------------ *
 * UBSan-safe fixed-point rounding helpers
 * ------------------------------------------------------------------ */

static int64_t
AppleBcmBtRoundShiftRight64(int64_t Value, unsigned Shift)
{
    uint64_t half = (uint64_t)1u << (Shift - 1u);

    if (Value >= 0)
        return (int64_t)(((uint64_t)Value + half) >> Shift);
    return -(int64_t)(((uint64_t)(-Value) + half) >> Shift);
}

static int16_t
AppleBcmBtClampInt16(int64_t Value)
{
    if (Value > 32767)
        return 32767;
    if (Value < -32768)
        return -32768;
    return (int16_t)Value;
}

/* ------------------------------------------------------------------ *
 * HCI SCO commands, event snooping, and packet framing
 * ------------------------------------------------------------------ */

size_t
AppleBcmBtBuildWriteScoPcmIntParamCommand(uint8_t *Out, size_t OutSize,
                                          uint8_t ScoRouting)
{
    if (Out == NULL || OutSize < 8u)
        return 0u;

    Out[0] = (uint8_t)(APPLE_BCM_BT_HCI_OP_WRITE_SCO_PCM_INT_PARAM & 0xffu);
    Out[1] = (uint8_t)((APPLE_BCM_BT_HCI_OP_WRITE_SCO_PCM_INT_PARAM >> 8) & 0xffu);
    Out[2] = 5u;           /* parameter length */
    Out[3] = ScoRouting;   /* 0x01 = HCI transport */
    Out[4] = 0x02u;        /* PCM_Interface_Rate = 512 kHz */
    Out[5] = 0x00u;        /* Frame_Type = short */
    Out[6] = 0x00u;        /* Sync_Mode = slave */
    Out[7] = 0x00u;        /* Clock_Mode = slave */
    return 8u;
}

int
AppleBcmBtHciPatchScoSetupDataPath(uint8_t *Command, size_t Length)
{
    uint16_t opcode;
    size_t base;
    int patched = 0;

    if (Command == NULL || Length < 3u)
        return 0;

    opcode = (uint16_t)((uint16_t)Command[0] | ((uint16_t)Command[1] << 8));
    if (opcode == APPLE_BCM_BT_HCI_OP_ENHANCED_SETUP_SYNC_CONN) {
        base = 3u;
    } else if (opcode == APPLE_BCM_BT_HCI_OP_ENHANCED_ACCEPT_SYNC_CONN) {
        base = 7u;
    } else {
        return 0;
    }

    /* Bluetooth Core Spec Vol 4 Part E 7.1.45 / 7.1.46:
     * Full command length is base + 59 (62 B for 0x043D, 66 B for 0x043E).
     * Input_Data_Path = base + 50, Output_Data_Path = base + 51.
     * 0x00 selects the HCI (PCIe SCO ring) transport. */
    if (Length < base + 59u)
        return 0;

    if (Command[base + 50u] != 0x00u) {
        Command[base + 50u] = 0x00u;
        patched = 1;
    }
    if (Command[base + 51u] != 0x00u) {
        Command[base + 51u] = 0x00u;
        patched = 1;
    }
    return patched;
}

int
AppleBcmBtHciSnoopScoSetupCommand(const uint8_t *Command, size_t Length,
                                  APPLE_BCM_BT_SCO_HOST_CONFIG *OutCfg)
{
    uint16_t opcode;

    if (Command == NULL || OutCfg == NULL || Length < 3u)
        return 0;

    opcode = (uint16_t)((uint16_t)Command[0] | ((uint16_t)Command[1] << 8));

    if (opcode == APPLE_BCM_BT_HCI_OP_ENHANCED_SETUP_SYNC_CONN ||
        opcode == APPLE_BCM_BT_HCI_OP_ENHANCED_ACCEPT_SYNC_CONN) {
        size_t base = (opcode == APPLE_BCM_BT_HCI_OP_ENHANCED_SETUP_SYNC_CONN)
                          ? 3u
                          : 7u;
        uint8_t txCoding, rxCoding, inCoding, outCoding;
        uint32_t inBw, outBw, bw;

        if (Length < base + 42u)
            return 0;

        txCoding = Command[base + 10u];
        rxCoding = Command[base + 15u];
        inBw = (uint32_t)Command[base + 24u] |
               ((uint32_t)Command[base + 25u] << 8) |
               ((uint32_t)Command[base + 26u] << 16) |
               ((uint32_t)Command[base + 27u] << 24);
        outBw = (uint32_t)Command[base + 28u] |
                ((uint32_t)Command[base + 29u] << 8) |
                ((uint32_t)Command[base + 30u] << 16) |
                ((uint32_t)Command[base + 31u] << 24);
        inCoding = Command[base + 32u];
        outCoding = Command[base + 37u];

        memset(OutCfg, 0, sizeof(*OutCfg));
        OutCfg->Valid = 1u;
        if (inCoding == APPLE_BCM_BT_CODING_FMT_LINEAR_PCM ||
            outCoding == APPLE_BCM_BT_CODING_FMT_LINEAR_PCM) {
            OutCfg->HostPcm = 1u;
            bw = outBw != 0u ? outBw : inBw;
            OutCfg->HostRateHz =
                (bw >= 24000u ||
                 txCoding == APPLE_BCM_BT_CODING_FMT_MSBC ||
                 rxCoding == APPLE_BCM_BT_CODING_FMT_MSBC)
                    ? APPLE_BCM_BT_MSBC_SAMPLE_RATE
                    : APPLE_BCM_BT_CVSD_SAMPLE_RATE;
        } else {
            OutCfg->HostPcm = 0u;
            OutCfg->HostRateHz = APPLE_BCM_BT_MSBC_SAMPLE_RATE;
        }
        return 1;
    }

    if (opcode == APPLE_BCM_BT_HCI_OP_SETUP_SYNC_CONN ||
        opcode == APPLE_BCM_BT_HCI_OP_ACCEPT_SYNC_CONN) {
        /* BT Core Spec Vol 4 Part E §7.1.26 / §7.1.27:
         * 0x0428: 3B hdr + 2B handle + 4B txBW + 4B rxBW + 2B maxLat = Voice_Setting @ 15..16
         * 0x0429: 3B hdr + 6B bdAddr + 4B txBW + 4B rxBW + 2B maxLat = Voice_Setting @ 19..20 */
        size_t voiceOff =
            (opcode == APPLE_BCM_BT_HCI_OP_SETUP_SYNC_CONN) ? 15u : 19u;
        uint16_t voice;

        if (Length < voiceOff + 2u)
            return 0;

        voice = (uint16_t)((uint16_t)Command[voiceOff] |
                           ((uint16_t)Command[voiceOff + 1u] << 8));
        memset(OutCfg, 0, sizeof(*OutCfg));
        OutCfg->Valid = 1u;
        if ((voice & 0x03u) == APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT) {
            OutCfg->HostPcm = 0u;
            OutCfg->HostRateHz = APPLE_BCM_BT_MSBC_SAMPLE_RATE;
        } else {
            OutCfg->HostPcm = 1u;
            OutCfg->HostRateHz = APPLE_BCM_BT_CVSD_SAMPLE_RATE;
        }
        return 1;
    }

    return 0;
}

void
AppleBcmBtScoApplyHostConfig(APPLE_BCM_BT_SCO_LINK_STATE *State,
                             const APPLE_BCM_BT_SCO_HOST_CONFIG *HostCfg)
{
    if (State == NULL || !State->Active)
        return;

    if (HostCfg != NULL && HostCfg->Valid) {
        State->HostPcm = HostCfg->HostPcm;
        if (HostCfg->HostRateHz != 0u)
            State->LinkRateHz = HostCfg->HostRateHz;
    } else {
        State->HostPcm =
            (State->AirMode == APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT) ? 0u : 1u;
    }

    if (State->HostPcm && State->TxInterval > 0u) {
        /* 1 BT slot = 625 us (1/1600 s); 16-bit mono PCM = LinkRateHz * 2 B/s. */
        uint32_t hostLen =
            ((uint32_t)State->TxInterval * (State->LinkRateHz * 2u)) / 1600u;
        hostLen &= ~1u;
        if (hostLen >= 2u) {
            if (hostLen > 254u)
                hostLen = 254u;
            State->RxPacketLen = (uint16_t)hostLen;
            State->TxPacketLen = (uint16_t)hostLen;
        }
    }
}

int
AppleBcmBtHciSnoopScoEvent(const uint8_t *Event, size_t Length,
                           APPLE_BCM_BT_SCO_LINK_STATE *State)
{
    if (Event == NULL || State == NULL || Length < 2u)
        return 0;

    if (Event[0] == APPLE_BCM_BT_HCI_EVT_SYNC_CONN_COMPLETE) {
        uint8_t status;
        uint16_t handle;
        uint16_t rxLen;
        uint16_t txLen;
        uint8_t airMode;

        if (Length < 19u || Event[1] < 17u)
            return 0;
        status = Event[2];
        if (status != 0x00u)
            return 0;

        handle = (uint16_t)((uint16_t)Event[3] | ((uint16_t)Event[4] << 8)) & 0x0fffu;
        rxLen = (uint16_t)((uint16_t)Event[14] | ((uint16_t)Event[15] << 8));
        txLen = (uint16_t)((uint16_t)Event[16] | ((uint16_t)Event[17] << 8));
        airMode = Event[18];

        memset(State, 0, sizeof(*State));
        State->Active = 1u;
        State->Handle = handle;
        memcpy(State->BdAddr, &Event[5], 6u);
        State->LinkType = Event[11];
        State->TxInterval = Event[12];
        State->RetransWindow = Event[13];
        State->RxPacketLen = rxLen != 0u ? rxLen : 60u;
        State->TxPacketLen = txLen != 0u ? txLen : 60u;
        if (State->RxPacketLen > APPLE_BCM_BT_SCO_MAX_PAYLOAD)
            State->RxPacketLen = APPLE_BCM_BT_SCO_MAX_PAYLOAD;
        if (State->TxPacketLen > APPLE_BCM_BT_SCO_MAX_PAYLOAD)
            State->TxPacketLen = APPLE_BCM_BT_SCO_MAX_PAYLOAD;
        State->AirMode = airMode;
        State->HostPcm =
            (airMode == APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT) ? 0u : 1u;
        State->LinkRateHz = (airMode == APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT)
                                ? APPLE_BCM_BT_MSBC_SAMPLE_RATE
                                : APPLE_BCM_BT_CVSD_SAMPLE_RATE;
        return 1;
    }

    if (Event[0] == APPLE_BCM_BT_HCI_EVT_SYNC_CONN_CHANGED) {
        uint8_t status;
        uint16_t handle;
        uint16_t rxLen;
        uint16_t txLen;

        if (Length < 11u || Event[1] < 9u || !State->Active)
            return 0;
        status = Event[2];
        handle = (uint16_t)((uint16_t)Event[3] | ((uint16_t)Event[4] << 8)) & 0x0fffu;
        if (status != 0x00u || handle != State->Handle)
            return 0;

        rxLen = (uint16_t)((uint16_t)Event[7] | ((uint16_t)Event[8] << 8));
        txLen = (uint16_t)((uint16_t)Event[9] | ((uint16_t)Event[10] << 8));
        State->TxInterval = Event[5];
        State->RetransWindow = Event[6];
        if (rxLen > 0u && rxLen <= APPLE_BCM_BT_SCO_MAX_PAYLOAD)
            State->RxPacketLen = rxLen;
        if (txLen > 0u && txLen <= APPLE_BCM_BT_SCO_MAX_PAYLOAD)
            State->TxPacketLen = txLen;
        return 1;
    }

    if (Event[0] == APPLE_BCM_BT_HCI_EVT_DISCONN_COMPLETE) {
        uint8_t status;
        uint16_t handle;

        if (Length < 6u || Event[1] < 4u || !State->Active)
            return 0;
        status = Event[2];
        handle = (uint16_t)((uint16_t)Event[3] | ((uint16_t)Event[4] << 8)) & 0x0fffu;
        if (status == 0x00u && handle == State->Handle) {
            State->Active = 0u;
            State->Handle = 0u;
            return -1;
        }
    }

    return 0;
}

size_t
AppleBcmBtScoBuildPacket(uint8_t *Out, size_t OutSize, uint16_t Handle,
                         const uint8_t *Payload, uint8_t PayloadLen)
{
    size_t total = APPLE_BCM_BT_SCO_HDR_SIZE + (size_t)PayloadLen;

    if (Out == NULL || OutSize < total)
        return 0u;
    if (PayloadLen > 0u && Payload == NULL)
        return 0u;

    Out[0] = (uint8_t)(Handle & 0xffu);
    Out[1] = (uint8_t)((Handle >> 8) & 0x0fu);
    Out[2] = PayloadLen;
    if (PayloadLen > 0u)
        memcpy(Out + APPLE_BCM_BT_SCO_HDR_SIZE, Payload, PayloadLen);
    return total;
}

int
AppleBcmBtScoParsePacket(const uint8_t *Packet, size_t PacketLen,
                         uint16_t *Handle, uint8_t *Psf,
                         const uint8_t **Payload, uint8_t *PayloadLen)
{
    uint16_t rawHandle;
    uint8_t dataLen;

    if (Packet == NULL || PacketLen < APPLE_BCM_BT_SCO_HDR_SIZE)
        return 0;

    rawHandle = (uint16_t)((uint16_t)Packet[0] | ((uint16_t)Packet[1] << 8));
    dataLen = Packet[2];
    if (APPLE_BCM_BT_SCO_HDR_SIZE + (size_t)dataLen > PacketLen)
        return 0;

    if (Handle != NULL)
        *Handle = (uint16_t)(rawHandle & 0x0fffu);
    if (Psf != NULL)
        *Psf = (uint8_t)((rawHandle >> 12) & 0x03u);
    if (Payload != NULL)
        *Payload = Packet + APPLE_BCM_BT_SCO_HDR_SIZE;
    if (PayloadLen != NULL)
        *PayloadLen = dataLen;
    return 1;
}

/* ------------------------------------------------------------------ *
 * mSBC CRC-8, H2 header helpers, and A2DP 12.6.3 bit allocation
 * ------------------------------------------------------------------ */

uint8_t
AppleBcmBtMsbcCrc8(const uint8_t *Frame57)
{
    /* CRC-8 polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x1D), init 0x0F,
     * over bytes [1], [2], and scale factors [4..7] (48 bits total). */
    static const uint8_t kIndices[6] = { 1u, 2u, 4u, 5u, 6u, 7u };
    uint8_t crc = 0x0fu;
    unsigned i;
    int bit;

    for (i = 0u; i < 6u; i++) {
        uint8_t byte = Frame57[kIndices[i]];
        for (bit = 7; bit >= 0; bit--) {
            uint8_t x = (uint8_t)(((crc >> 7) ^ ((byte >> bit) & 1u)) & 1u);
            crc = (uint8_t)((((uint32_t)crc) << 1) ^ (x ? 0x1du : 0x00u));
        }
    }
    return crc;
}

uint8_t
AppleBcmBtMsbcH2SeqByte(uint8_t SeqIndex)
{
    return kMsbcH2SeqTable[SeqIndex & 3u];
}

int
AppleBcmBtMsbcIsValidH2SeqByte(uint8_t Byte)
{
    return (Byte == 0x08u || Byte == 0x38u || Byte == 0xc8u || Byte == 0xf8u)
               ? 1
               : 0;
}

void
AppleBcmBtMsbcBitAlloc(const uint8_t ScaleFactors[8], uint8_t BitsOut[8])
{
    int bitneed[8];
    int maxBitneed = 0;
    int bitcount = 0;
    int slicecount = 0;
    int bitslice;
    unsigned sb;

    for (sb = 0u; sb < APPLE_BCM_BT_MSBC_SUBBANDS; sb++) {
        if (ScaleFactors[sb] == 0u) {
            bitneed[sb] = -5;
        } else {
            int loudness = (int)ScaleFactors[sb] - (int)kMsbcLoudnessOffset8[sb];
            if (loudness > 0)
                bitneed[sb] = loudness / 2;
            else
                bitneed[sb] = loudness;
        }
        if (bitneed[sb] > maxBitneed)
            maxBitneed = bitneed[sb];
    }

    bitslice = maxBitneed + 1;
    do {
        bitslice--;
        bitcount += slicecount;
        slicecount = 0;
        for (sb = 0u; sb < APPLE_BCM_BT_MSBC_SUBBANDS; sb++) {
            if (bitneed[sb] > bitslice + 1 && bitneed[sb] < bitslice + 16)
                slicecount++;
            else if (bitneed[sb] == bitslice + 1)
                slicecount += 2;
        }
    } while (bitcount + slicecount < (int)APPLE_BCM_BT_MSBC_BITPOOL);

    if (bitcount + slicecount == (int)APPLE_BCM_BT_MSBC_BITPOOL) {
        bitcount += slicecount;
        bitslice--;
    }

    for (sb = 0u; sb < APPLE_BCM_BT_MSBC_SUBBANDS; sb++) {
        if (bitneed[sb] < bitslice + 2) {
            BitsOut[sb] = 0u;
        } else {
            int b = bitneed[sb] - bitslice;
            BitsOut[sb] = (uint8_t)(b > 16 ? 16 : b);
        }
    }

    for (sb = 0u;
         sb < APPLE_BCM_BT_MSBC_SUBBANDS &&
         bitcount < (int)APPLE_BCM_BT_MSBC_BITPOOL;
         sb++) {
        if (BitsOut[sb] >= 2u && BitsOut[sb] < 16u) {
            BitsOut[sb]++;
            bitcount++;
        } else if (bitneed[sb] == bitslice + 1 &&
                   (int)APPLE_BCM_BT_MSBC_BITPOOL > bitcount + 1) {
            BitsOut[sb] = 2u;
            bitcount += 2;
        }
    }

    for (sb = 0u;
         sb < APPLE_BCM_BT_MSBC_SUBBANDS &&
         bitcount < (int)APPLE_BCM_BT_MSBC_BITPOOL;
         sb++) {
        if (BitsOut[sb] < 16u) {
            BitsOut[sb]++;
            bitcount++;
        }
    }
}

/* ------------------------------------------------------------------ *
 * Fixed-point mSBC encoder
 * ------------------------------------------------------------------ */

void
AppleBcmBtMsbcEncoderInit(APPLE_BCM_BT_MSBC_ENCODER *Enc)
{
    if (Enc == NULL)
        return;
    memset(Enc, 0, sizeof(*Enc));
}

int
AppleBcmBtMsbcEncodeFrame(APPLE_BCM_BT_MSBC_ENCODER *Enc,
                          const int16_t Pcm[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME],
                          uint8_t OutFrame[APPLE_BCM_BT_MSBC_FRAME_BYTES])
{
    int32_t sbQ15[APPLE_BCM_BT_MSBC_BLOCKS][APPLE_BCM_BT_MSBC_SUBBANDS];
    uint8_t sf[APPLE_BCM_BT_MSBC_SUBBANDS];
    uint8_t bits[APPLE_BCM_BT_MSBC_SUBBANDS];
    unsigned blk, sb, i, j, k;
    uint32_t bitBuf = 0u;
    unsigned bitFill = 0u;
    size_t outPos = 8u;

    if (Enc == NULL || Pcm == NULL || OutFrame == NULL)
        return 0;

    /* 1. 8-subband polyphase analysis filterbank for 15 blocks (120 samples). */
    for (blk = 0u; blk < APPLE_BCM_BT_MSBC_BLOCKS; blk++) {
        int64_t y[16];

        memmove(&Enc->X[8], &Enc->X[0], 72u * sizeof(Enc->X[0]));
        for (j = 0u; j < 8u; j++)
            Enc->X[7u - j] = (int32_t)Pcm[blk * 8u + j];

        for (k = 0u; k < 16u; k++) {
            int64_t sum = 0;
            for (j = 0u; j < 5u; j++) {
                unsigned idx = k + j * 16u;
                sum += (int64_t)kMsbcProto8Q17[idx] * (int64_t)Enc->X[idx];
            }
            y[k] = sum; /* Q17 */
        }

        for (i = 0u; i < APPLE_BCM_BT_MSBC_SUBBANDS; i++) {
            int64_t acc = 0;
            for (k = 0u; k < 16u; k++)
                acc += (int64_t)kMsbcCosAnaQ15[i][k] * y[k]; /* Q32 */
            /* Shift to Q15 (32 - 15 = 17). */
            sbQ15[blk][i] = (int32_t)AppleBcmBtRoundShiftRight64(acc, 17u);
        }
    }

    /* 2. Scale factors: smallest sf in 0..15 with 2^(sf+1) > max(|sb|). */
    for (sb = 0u; sb < APPLE_BCM_BT_MSBC_SUBBANDS; sb++) {
        int64_t maxAbs = 0;
        uint8_t s = 0u;

        for (blk = 0u; blk < APPLE_BCM_BT_MSBC_BLOCKS; blk++) {
            int64_t v = (int64_t)sbQ15[blk][sb];
            if (v < 0)
                v = -v;
            if (v > maxAbs)
                maxAbs = v;
        }
        /* In Q15, 2^(s + 1) equals (1LL << (s + 16)). */
        while (s < 15u && maxAbs >= ((int64_t)1 << (s + 16u)))
            s++;
        sf[sb] = s;
    }

    /* 3. Loudness bit allocation (bitpool = 26). */
    AppleBcmBtMsbcBitAlloc(sf, bits);

    /* 4. Header + scale factors + CRC-8. */
    memset(OutFrame, 0, APPLE_BCM_BT_MSBC_FRAME_BYTES);
    OutFrame[0] = APPLE_BCM_BT_MSBC_SYNCWORD;
    OutFrame[1] = 0x00u;
    OutFrame[2] = 0x00u;
    for (sb = 0u; sb < APPLE_BCM_BT_MSBC_SUBBANDS; sb += 2u)
        OutFrame[4u + sb / 2u] =
            (uint8_t)((((uint32_t)sf[sb]) << 4) | (uint32_t)(sf[sb + 1u] & 0x0fu));
    OutFrame[3] = AppleBcmBtMsbcCrc8(OutFrame);

    /* 5. Quantize and pack 15 blocks x 8 subbands MSB-first into bytes [8..56]. */
    for (blk = 0u; blk < APPLE_BCM_BT_MSBC_BLOCKS; blk++) {
        for (sb = 0u; sb < APPLE_BCM_BT_MSBC_SUBBANDS; sb++) {
            uint8_t b = bits[sb];
            uint32_t levels;
            int64_t scaleQ15;
            int64_t shifted;
            uint32_t q;

            if (b == 0u)
                continue;

            levels = (1u << b) - 1u;
            scaleQ15 = (int64_t)1 << (sf[sb] + 16u);
            shifted = (int64_t)sbQ15[blk][sb] + scaleQ15;
            if (shifted <= 0) {
                q = 0u;
            } else {
                uint64_t num = (uint64_t)shifted * (uint64_t)levels;
                uint64_t val = num >> (sf[sb] + 17u);
                q = (val >= (uint64_t)levels) ? (levels - 1u) : (uint32_t)val;
            }

            bitBuf = (bitBuf << b) | q;
            bitFill += b;
            while (bitFill >= 8u) {
                bitFill -= 8u;
                if (outPos < APPLE_BCM_BT_MSBC_FRAME_BYTES)
                    OutFrame[outPos++] = (uint8_t)((bitBuf >> bitFill) & 0xffu);
            }
        }
    }

    if (bitFill > 0u && outPos < APPLE_BCM_BT_MSBC_FRAME_BYTES) {
        OutFrame[outPos++] = (uint8_t)((bitBuf << (8u - bitFill)) & 0xffu);
    }

    Enc->FramesEncoded++;
    return 1;
}

int
AppleBcmBtMsbcEncodeH2Packet(APPLE_BCM_BT_MSBC_ENCODER *Enc,
                             const int16_t Pcm[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME],
                             uint8_t OutPacket[APPLE_BCM_BT_MSBC_H2_PACKET_BYTES])
{
    if (Enc == NULL || Pcm == NULL || OutPacket == NULL)
        return 0;

    OutPacket[0] = APPLE_BCM_BT_MSBC_H2_SYNC0;
    OutPacket[1] = AppleBcmBtMsbcH2SeqByte(Enc->H2Seq);
    if (!AppleBcmBtMsbcEncodeFrame(Enc, Pcm, &OutPacket[2]))
        return 0;
    OutPacket[59] = 0x00u;
    Enc->H2Seq = (uint8_t)((Enc->H2Seq + 1u) & 3u);
    return 1;
}

/* ------------------------------------------------------------------ *
 * Fixed-point mSBC decoder + streaming H2 resync + basic PLC
 * ------------------------------------------------------------------ */

void
AppleBcmBtMsbcDecoderInit(APPLE_BCM_BT_MSBC_DECODER *Dec)
{
    if (Dec == NULL)
        return;
    memset(Dec, 0, sizeof(*Dec));
}

static void
AppleBcmBtMsbcEmitPlc(APPLE_BCM_BT_MSBC_DECODER *Dec,
                      int16_t OutPcm[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME])
{
    unsigned i;

    Dec->PlcFrames++;
    if (!Dec->HasLastGood || Dec->PlcConsecutive >= 6u) {
        memset(OutPcm, 0,
               APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME * sizeof(int16_t));
        Dec->HasLastGood = 0u;
        return;
    }

    /* Smoothly decay the previous good frame by 0.75 per lost frame so packet
     * losses sound gentle instead of clicking or buzzing. */
    Dec->PlcConsecutive++;
    for (i = 0u; i < APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME; i++) {
        int32_t decayed = ((int32_t)Dec->LastGoodPcm[i] * 3) / 4;
        Dec->LastGoodPcm[i] = (int16_t)decayed;
        OutPcm[i] = (int16_t)decayed;
    }
}

int
AppleBcmBtMsbcDecodeFrame(APPLE_BCM_BT_MSBC_DECODER *Dec,
                          const uint8_t Frame[APPLE_BCM_BT_MSBC_FRAME_BYTES],
                          int16_t OutPcm[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME])
{
    uint8_t sf[APPLE_BCM_BT_MSBC_SUBBANDS];
    uint8_t bits[APPLE_BCM_BT_MSBC_SUBBANDS];
    int32_t sbQ15[APPLE_BCM_BT_MSBC_BLOCKS][APPLE_BCM_BT_MSBC_SUBBANDS];
    unsigned blk, sb, i, j, k;
    size_t inPos = 8u;
    uint32_t bitBuf = 0u;
    unsigned bitFill = 0u;

    if (Dec == NULL || Frame == NULL || OutPcm == NULL)
        return 0;

    if (Frame[0] != APPLE_BCM_BT_MSBC_SYNCWORD ||
        Frame[1] != 0x00u || Frame[2] != 0x00u) {
        Dec->SyncDrops++;
        return 0;
    }
    if (AppleBcmBtMsbcCrc8(Frame) != Frame[3]) {
        Dec->CrcErrors++;
        return 0;
    }

    for (sb = 0u; sb < APPLE_BCM_BT_MSBC_SUBBANDS; sb += 2u) {
        uint8_t packed = Frame[4u + sb / 2u];
        sf[sb] = (uint8_t)((packed >> 4) & 0x0fu);
        sf[sb + 1u] = (uint8_t)(packed & 0x0fu);
    }

    AppleBcmBtMsbcBitAlloc(sf, bits);

    /* Unpack and dequantize 15 blocks x 8 subbands to Q15. */
    for (blk = 0u; blk < APPLE_BCM_BT_MSBC_BLOCKS; blk++) {
        for (sb = 0u; sb < APPLE_BCM_BT_MSBC_SUBBANDS; sb++) {
            uint8_t b = bits[sb];
            uint32_t q;
            uint32_t levels;
            int64_t scaleQ15;
            int64_t val;

            if (b == 0u) {
                sbQ15[blk][sb] = 0;
                continue;
            }

            while (bitFill < b) {
                bitBuf = (bitBuf << 8) |
                         (inPos < APPLE_BCM_BT_MSBC_FRAME_BYTES
                              ? (uint32_t)Frame[inPos++]
                              : 0u);
                bitFill += 8u;
            }
            bitFill -= b;
            q = (bitBuf >> bitFill) & ((1u << b) - 1u);

            levels = (1u << b) - 1u;
            scaleQ15 = (int64_t)1 << (sf[sb] + 16u);
            val = (((int64_t)(2u * q + 1u) * scaleQ15) / (int64_t)levels) -
                  scaleQ15;
            sbQ15[blk][sb] = (int32_t)val;
        }
    }

    /* 8-subband polyphase synthesis filterbank (A2DP 12.6.7). */
    for (blk = 0u; blk < APPLE_BCM_BT_MSBC_BLOCKS; blk++) {
        int32_t u[80];

        memmove(&Dec->V[16], &Dec->V[0], 144u * sizeof(Dec->V[0]));
        for (k = 0u; k < 16u; k++) {
            int64_t acc = 0;
            for (i = 0u; i < APPLE_BCM_BT_MSBC_SUBBANDS; i++)
                acc += (int64_t)kMsbcCosSynQ15[k][i] * (int64_t)sbQ15[blk][i];
            Dec->V[k] = (int32_t)AppleBcmBtRoundShiftRight64(acc, 15u);
        }

        for (i = 0u; i < 5u; i++) {
            for (j = 0u; j < 8u; j++) {
                u[i * 16u + j] = Dec->V[i * 32u + j];
                u[i * 16u + 8u + j] = Dec->V[i * 32u + 24u + j];
            }
        }

        for (j = 0u; j < 8u; j++) {
            int64_t acc = 0;
            for (k = 0u; k < 10u; k++) {
                unsigned idx = j + 8u * k;
                int64_t d = -8 * (int64_t)kMsbcProto8Q17[idx];
                acc += (int64_t)u[idx] * d; /* Q15 * Q17 = Q32 */
            }
            OutPcm[blk * 8u + j] =
                AppleBcmBtClampInt16(AppleBcmBtRoundShiftRight64(acc, 32u));
        }
    }

    memcpy(Dec->LastGoodPcm, OutPcm,
           APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME * sizeof(int16_t));
    Dec->HasLastGood = 1u;
    Dec->PlcConsecutive = 0u;
    Dec->FramesDecoded++;
    return 1;
}

size_t
AppleBcmBtMsbcDecoderFeed(APPLE_BCM_BT_MSBC_DECODER *Dec, const uint8_t *Data,
                          size_t Length, uint8_t Psf, int16_t *OutPcm,
                          size_t MaxOutSamples)
{
    size_t produced = 0u;

    if (Dec == NULL || OutPcm == NULL)
        return 0u;

    /* Controller flagged complete packet loss or bad link status: emit PLC
     * for one frame if room exists, and clear stale partial stream bytes. */
    if (Psf != APPLE_BCM_BT_SCO_PSF_OK || Data == NULL || Length == 0u) {
        Dec->StreamLen = 0u;
        if (MaxOutSamples >= APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME) {
            AppleBcmBtMsbcEmitPlc(Dec, OutPcm);
            return APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME;
        }
        return 0u;
    }

    /* Append incoming bytes into resync stream buffer. */
    if (Length >= APPLE_BCM_BT_MSBC_RX_STREAM_CAP) {
        Data += Length - APPLE_BCM_BT_MSBC_RX_STREAM_CAP;
        Length = APPLE_BCM_BT_MSBC_RX_STREAM_CAP;
        Dec->StreamLen = 0u;
    } else if (Dec->StreamLen + Length > APPLE_BCM_BT_MSBC_RX_STREAM_CAP) {
        uint32_t drop = (Dec->StreamLen + (uint32_t)Length) -
                        APPLE_BCM_BT_MSBC_RX_STREAM_CAP;
        memmove(Dec->StreamBuf, Dec->StreamBuf + drop, Dec->StreamLen - drop);
        Dec->StreamLen -= drop;
    }
    memcpy(Dec->StreamBuf + Dec->StreamLen, Data, Length);
    Dec->StreamLen += (uint32_t)Length;

    /* Scan for H2+mSBC frames ([0x01, seq, 0xAD, 0x00, 0x00, ... 57 bytes, pad])
     * or bare mSBC frames ([0xAD, 0x00, 0x00, ... 57 bytes]). */
    while (Dec->StreamLen >= APPLE_BCM_BT_MSBC_FRAME_BYTES &&
           produced + APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME <= MaxOutSamples) {
        uint32_t pos = 0u;
        int foundH2 = 0;
        int foundBare = 0;

        while (pos + 5u <= Dec->StreamLen) {
            if (Dec->StreamBuf[pos] == APPLE_BCM_BT_MSBC_H2_SYNC0 &&
                AppleBcmBtMsbcIsValidH2SeqByte(Dec->StreamBuf[pos + 1u]) &&
                Dec->StreamBuf[pos + 2u] == APPLE_BCM_BT_MSBC_SYNCWORD &&
                Dec->StreamBuf[pos + 3u] == 0x00u &&
                Dec->StreamBuf[pos + 4u] == 0x00u) {
                foundH2 = 1;
                break;
            }
            if (Dec->StreamBuf[pos] == APPLE_BCM_BT_MSBC_SYNCWORD &&
                Dec->StreamBuf[pos + 1u] == 0x00u &&
                Dec->StreamBuf[pos + 2u] == 0x00u &&
                pos + APPLE_BCM_BT_MSBC_FRAME_BYTES <= Dec->StreamLen &&
                AppleBcmBtMsbcCrc8(&Dec->StreamBuf[pos]) ==
                    Dec->StreamBuf[pos + 3u]) {
                foundBare = 1;
                break;
            }
            pos++;
        }

        if (!foundH2 && !foundBare) {
            /* Keep at most the last 4 bytes in case an H2/sync header straddles
             * the end of this SCO packet. */
            if (Dec->StreamLen > 4u) {
                uint32_t keep = 4u;
                memmove(Dec->StreamBuf, Dec->StreamBuf + (Dec->StreamLen - keep),
                        keep);
                Dec->StreamLen = keep;
            }
            break;
        }

        if (pos > 0u) {
            memmove(Dec->StreamBuf, Dec->StreamBuf + pos, Dec->StreamLen - pos);
            Dec->StreamLen -= pos;
        }

        if (foundH2) {
            if (Dec->StreamLen < APPLE_BCM_BT_MSBC_H2_PACKET_BYTES)
                break;
            if (AppleBcmBtMsbcDecodeFrame(Dec, &Dec->StreamBuf[2],
                                          OutPcm + produced)) {
                produced += APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME;
                memmove(Dec->StreamBuf,
                        Dec->StreamBuf + APPLE_BCM_BT_MSBC_H2_PACKET_BYTES,
                        Dec->StreamLen - APPLE_BCM_BT_MSBC_H2_PACKET_BYTES);
                Dec->StreamLen -= APPLE_BCM_BT_MSBC_H2_PACKET_BYTES;
            } else {
                /* CRC failed: emit PLC and skip past this H2 header so we
                 * resync cleanly on the next packet. */
                AppleBcmBtMsbcEmitPlc(Dec, OutPcm + produced);
                produced += APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME;
                memmove(Dec->StreamBuf,
                        Dec->StreamBuf + APPLE_BCM_BT_MSBC_H2_PACKET_BYTES,
                        Dec->StreamLen - APPLE_BCM_BT_MSBC_H2_PACKET_BYTES);
                Dec->StreamLen -= APPLE_BCM_BT_MSBC_H2_PACKET_BYTES;
            }
        } else {
            if (Dec->StreamLen < APPLE_BCM_BT_MSBC_FRAME_BYTES)
                break;
            if (AppleBcmBtMsbcDecodeFrame(Dec, &Dec->StreamBuf[0],
                                          OutPcm + produced)) {
                produced += APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME;
            } else {
                AppleBcmBtMsbcEmitPlc(Dec, OutPcm + produced);
                produced += APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME;
            }
            memmove(Dec->StreamBuf,
                    Dec->StreamBuf + APPLE_BCM_BT_MSBC_FRAME_BYTES,
                    Dec->StreamLen - APPLE_BCM_BT_MSBC_FRAME_BYTES);
            Dec->StreamLen -= APPLE_BCM_BT_MSBC_FRAME_BYTES;
        }
    }

    return produced;
}

/* ------------------------------------------------------------------ *
 * Power-of-two PCM ring buffer
 * ------------------------------------------------------------------ */

void
AppleBcmBtPcmRingInit(APPLE_BCM_BT_PCM_RING *Ring)
{
    if (Ring == NULL)
        return;
    memset(Ring, 0, sizeof(*Ring));
}

uint32_t
AppleBcmBtPcmRingAvailable(const APPLE_BCM_BT_PCM_RING *Ring)
{
    if (Ring == NULL)
        return 0u;
    return (uint32_t)(Ring->WritePos - Ring->ReadPos);
}

uint32_t
AppleBcmBtPcmRingFree(const APPLE_BCM_BT_PCM_RING *Ring)
{
    uint32_t avail = AppleBcmBtPcmRingAvailable(Ring);

    if (avail >= APPLE_BCM_BT_PCM_RING_CAPACITY)
        return 0u;
    return APPLE_BCM_BT_PCM_RING_CAPACITY - avail;
}

uint32_t
AppleBcmBtPcmRingWrite(APPLE_BCM_BT_PCM_RING *Ring, const int16_t *Samples,
                       uint32_t Count)
{
    uint32_t freeSpace;
    uint32_t i;

    if (Ring == NULL || Samples == NULL || Count == 0u)
        return 0u;

    freeSpace = AppleBcmBtPcmRingFree(Ring);
    if (Count > freeSpace) {
        /* Drop oldest unread samples to keep live voice latency bounded. */
        uint32_t drop = Count - freeSpace;
        if (drop > APPLE_BCM_BT_PCM_RING_CAPACITY) {
            Samples += Count - APPLE_BCM_BT_PCM_RING_CAPACITY;
            Count = APPLE_BCM_BT_PCM_RING_CAPACITY;
            Ring->ReadPos = Ring->WritePos;
        } else {
            Ring->ReadPos += drop;
        }
        Ring->Overruns++;
    }

    for (i = 0u; i < Count; i++) {
        Ring->Samples[(Ring->WritePos + i) & APPLE_BCM_BT_PCM_RING_MASK] =
            Samples[i];
    }
    Ring->WritePos += Count;
    return Count;
}

uint32_t
AppleBcmBtPcmRingRead(APPLE_BCM_BT_PCM_RING *Ring, int16_t *OutSamples,
                      uint32_t Count)
{
    uint32_t avail;
    uint32_t toRead;
    uint32_t i;

    if (Ring == NULL || OutSamples == NULL || Count == 0u)
        return 0u;

    avail = AppleBcmBtPcmRingAvailable(Ring);
    toRead = (Count < avail) ? Count : avail;
    for (i = 0u; i < toRead; i++) {
        OutSamples[i] =
            Ring->Samples[(Ring->ReadPos + i) & APPLE_BCM_BT_PCM_RING_MASK];
    }
    Ring->ReadPos += toRead;
    if (toRead < Count) {
        memset(OutSamples + toRead, 0, (Count - toRead) * sizeof(int16_t));
        Ring->Underruns++;
    }
    return toRead;
}

/* ------------------------------------------------------------------ *
 * Full-duplex HFP SCO <-> PCM pipeline (mSBC + CVSD + rate adapter)
 * ------------------------------------------------------------------ */

void
AppleBcmBtHfpPipelineResetEx(APPLE_BCM_BT_HFP_PIPELINE *Pipe, uint8_t AirMode,
                             uint8_t HostPcm, uint32_t LinkRateHz,
                             uint16_t TxPacketLen, uint16_t RxPacketLen)
{
    if (Pipe == NULL)
        return;

    memset(Pipe, 0, sizeof(*Pipe));
    Pipe->AirMode = AirMode;
    Pipe->HostPcm = HostPcm;
    Pipe->TxPacketLen =
        (TxPacketLen > 0u && TxPacketLen <= APPLE_BCM_BT_SCO_MAX_PAYLOAD)
            ? TxPacketLen
            : (HostPcm ? 240u : 60u);
    Pipe->RxPacketLen =
        (RxPacketLen > 0u && RxPacketLen <= APPLE_BCM_BT_SCO_MAX_PAYLOAD)
            ? RxPacketLen
            : (HostPcm ? 240u : 60u);
    Pipe->LinkRateHz = (LinkRateHz != 0u)
                           ? LinkRateHz
                           : ((AirMode == APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT)
                                  ? APPLE_BCM_BT_MSBC_SAMPLE_RATE
                                  : APPLE_BCM_BT_CVSD_SAMPLE_RATE);

    AppleBcmBtMsbcEncoderInit(&Pipe->Encoder);
    AppleBcmBtMsbcDecoderInit(&Pipe->Decoder);
    AppleBcmBtPcmRingInit(&Pipe->RxPcm);
    AppleBcmBtPcmRingInit(&Pipe->TxPcm);
}

void
AppleBcmBtHfpPipelineReset(APPLE_BCM_BT_HFP_PIPELINE *Pipe, uint8_t AirMode,
                           uint16_t TxPacketLen, uint16_t RxPacketLen)
{
    uint8_t hostPcm =
        (AirMode == APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT) ? 0u : 1u;
    uint32_t rateHz = (AirMode == APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT)
                          ? APPLE_BCM_BT_MSBC_SAMPLE_RATE
                          : APPLE_BCM_BT_CVSD_SAMPLE_RATE;
    AppleBcmBtHfpPipelineResetEx(Pipe, AirMode, hostPcm, rateHz,
                                 TxPacketLen, RxPacketLen);
}

uint32_t
AppleBcmBtHfpPipelineOnScoRx(APPLE_BCM_BT_HFP_PIPELINE *Pipe, uint8_t Psf,
                             const uint8_t *Payload, size_t Length)
{
    if (Pipe == NULL)
        return 0u;

    Pipe->ScoRxPackets++;
    if (Psf != APPLE_BCM_BT_SCO_PSF_OK)
        Pipe->ScoRxBadPackets++;

    if (!Pipe->HostPcm &&
        Pipe->AirMode == APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT) {
        int16_t decoded[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME * 2u];
        size_t samples = AppleBcmBtMsbcDecoderFeed(
            &Pipe->Decoder, Payload, Length, Psf, decoded,
            sizeof(decoded) / sizeof(decoded[0]));
        if (samples > 0u)
            return AppleBcmBtPcmRingWrite(&Pipe->RxPcm, decoded,
                                          (uint32_t)samples);
        return 0u;
    }

    /* Controller-transcoded 16-bit LE signed linear mono PCM (both WBS 16 kHz
     * hardware mSBC and CVSD 8 kHz) on the HCI SCO ring. */
    {
        uint32_t sampleCount = (uint32_t)(Length / 2u);
        int16_t samples[APPLE_BCM_BT_SCO_MAX_PAYLOAD / 2u];
        uint32_t i;

        if (sampleCount == 0u) {
            sampleCount = Pipe->RxPacketLen / 2u;
            if (sampleCount == 0u)
                return 0u;
            if (sampleCount > sizeof(samples) / sizeof(samples[0]))
                sampleCount = (uint32_t)(sizeof(samples) / sizeof(samples[0]));
            memset(samples, 0, sampleCount * sizeof(int16_t));
            return AppleBcmBtPcmRingWrite(&Pipe->RxPcm, samples, sampleCount);
        }

        if (sampleCount > sizeof(samples) / sizeof(samples[0]))
            sampleCount = (uint32_t)(sizeof(samples) / sizeof(samples[0]));

        if (Psf != APPLE_BCM_BT_SCO_PSF_OK || Payload == NULL) {
            memset(samples, 0, sampleCount * sizeof(int16_t));
        } else {
            for (i = 0u; i < sampleCount; i++) {
                uint16_t raw = (uint16_t)((uint16_t)Payload[i * 2u] |
                                          ((uint16_t)Payload[i * 2u + 1u] << 8));
                samples[i] = (int16_t)raw;
            }
        }
        return AppleBcmBtPcmRingWrite(&Pipe->RxPcm, samples, sampleCount);
    }
}

size_t
AppleBcmBtHfpPipelinePullScoTx(APPLE_BCM_BT_HFP_PIPELINE *Pipe,
                               uint8_t *OutPayload, size_t PacketLen)
{
    size_t want;

    if (Pipe == NULL || OutPayload == NULL)
        return 0u;

    want = PacketLen != 0u ? PacketLen : Pipe->TxPacketLen;
    if (want == 0u || want > APPLE_BCM_BT_SCO_MAX_PAYLOAD)
        return 0u;

    Pipe->ScoTxPackets++;

    if (!Pipe->HostPcm &&
        Pipe->AirMode == APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT) {
        size_t written = 0u;

        while (written < want) {
            uint32_t avail;
            size_t chunk;

            if (Pipe->TxEncodedPos >= Pipe->TxEncodedLen) {
                int16_t pcm[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME];
                (void)AppleBcmBtPcmRingRead(&Pipe->TxPcm, pcm,
                                            APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME);
                (void)AppleBcmBtMsbcEncodeH2Packet(&Pipe->Encoder, pcm,
                                                   Pipe->TxEncodedBuf);
                Pipe->TxEncodedPos = 0u;
                Pipe->TxEncodedLen = APPLE_BCM_BT_MSBC_H2_PACKET_BYTES;
            }

            avail = Pipe->TxEncodedLen - Pipe->TxEncodedPos;
            chunk = (want - written < avail) ? (want - written) : (size_t)avail;
            memcpy(OutPayload + written,
                   Pipe->TxEncodedBuf + Pipe->TxEncodedPos, chunk);
            Pipe->TxEncodedPos += (uint32_t)chunk;
            written += chunk;
        }
        return written;
    }

    /* Controller-transcoded 16-bit LE linear mono PCM (16 kHz WBS or 8 kHz CVSD). */
    {
        uint32_t sampleCount = (uint32_t)(want / 2u);
        int16_t samples[APPLE_BCM_BT_SCO_MAX_PAYLOAD / 2u];
        uint32_t i;

        (void)AppleBcmBtPcmRingRead(&Pipe->TxPcm, samples, sampleCount);
        for (i = 0u; i < sampleCount; i++) {
            uint16_t raw = (uint16_t)samples[i];
            OutPayload[i * 2u] = (uint8_t)(raw & 0xffu);
            OutPayload[i * 2u + 1u] = (uint8_t)((raw >> 8) & 0xffu);
        }
        if ((want & 1u) != 0u)
            OutPayload[want - 1u] = 0u;
        return want;
    }
}

uint32_t
AppleBcmBtHfpPipelineReadCapture(APPLE_BCM_BT_HFP_PIPELINE *Pipe,
                                 int16_t *OutPcm, uint32_t OutSamples,
                                 uint32_t ClientRateHz)
{
    uint32_t i;

    if (Pipe == NULL || OutPcm == NULL || OutSamples == 0u)
        return 0u;

    if (ClientRateHz == 0u || ClientRateHz == Pipe->LinkRateHz) {
        return AppleBcmBtPcmRingRead(&Pipe->RxPcm, OutPcm, OutSamples);
    }

    /* Link 8 kHz (CVSD) -> Client 16 kHz: 2x linear interpolation. */
    if (Pipe->LinkRateHz == APPLE_BCM_BT_CVSD_SAMPLE_RATE &&
        ClientRateHz == APPLE_BCM_BT_MSBC_SAMPLE_RATE) {
        uint32_t done = 0u;
        int16_t prev = Pipe->CapturePrevSample;

        while (done < OutSamples) {
            int16_t src[128];
            uint32_t remainOut = OutSamples - done;
            uint32_t needSrc = (remainOut + 1u) / 2u;
            if (needSrc > 128u)
                needSrc = 128u;
            (void)AppleBcmBtPcmRingRead(&Pipe->RxPcm, src, needSrc);
            for (i = 0u; i < needSrc && done < OutSamples; i++) {
                int16_t cur = src[i];
                int16_t mid = (int16_t)(((int32_t)prev + (int32_t)cur) / 2);
                OutPcm[done++] = mid;
                if (done < OutSamples)
                    OutPcm[done++] = cur;
                prev = cur;
            }
        }
        Pipe->CapturePrevSample = prev;
        return OutSamples;
    }

    /* Link 16 kHz (mSBC) -> Client 8 kHz: 2x box-filter decimation. */
    if (Pipe->LinkRateHz == APPLE_BCM_BT_MSBC_SAMPLE_RATE &&
        ClientRateHz == APPLE_BCM_BT_CVSD_SAMPLE_RATE) {
        uint32_t done = 0u;

        while (done < OutSamples) {
            int16_t src[256];
            uint32_t chunkOut = OutSamples - done;
            if (chunkOut > 128u)
                chunkOut = 128u;
            (void)AppleBcmBtPcmRingRead(&Pipe->RxPcm, src, chunkOut * 2u);
            for (i = 0u; i < chunkOut; i++) {
                OutPcm[done++] = (int16_t)(((int32_t)src[i * 2u] +
                                            (int32_t)src[i * 2u + 1u]) /
                                           2);
            }
        }
        return OutSamples;
    }

    return AppleBcmBtPcmRingRead(&Pipe->RxPcm, OutPcm, OutSamples);
}

uint32_t
AppleBcmBtHfpPipelineWriteRender(APPLE_BCM_BT_HFP_PIPELINE *Pipe,
                                 const int16_t *InPcm, uint32_t InSamples,
                                 uint32_t ClientRateHz)
{
    uint32_t i;

    if (Pipe == NULL || InPcm == NULL || InSamples == 0u)
        return 0u;

    if (ClientRateHz == 0u || ClientRateHz == Pipe->LinkRateHz) {
        return AppleBcmBtPcmRingWrite(&Pipe->TxPcm, InPcm, InSamples);
    }

    /* Client 16 kHz -> Link 8 kHz (CVSD): 2x box-filter decimation. */
    if (ClientRateHz == APPLE_BCM_BT_MSBC_SAMPLE_RATE &&
        Pipe->LinkRateHz == APPLE_BCM_BT_CVSD_SAMPLE_RATE) {
        uint32_t pairs = InSamples / 2u;
        uint32_t done = 0u;

        while (done < pairs) {
            int16_t dst[128];
            uint32_t chunk = pairs - done;
            if (chunk > 128u)
                chunk = 128u;
            for (i = 0u; i < chunk; i++) {
                uint32_t idx = (done + i) * 2u;
                dst[i] = (int16_t)(((int32_t)InPcm[idx] +
                                    (int32_t)InPcm[idx + 1u]) /
                                   2);
            }
            (void)AppleBcmBtPcmRingWrite(&Pipe->TxPcm, dst, chunk);
            done += chunk;
        }
        return pairs;
    }

    /* Client 8 kHz -> Link 16 kHz (mSBC): 2x linear interpolation. */
    if (ClientRateHz == APPLE_BCM_BT_CVSD_SAMPLE_RATE &&
        Pipe->LinkRateHz == APPLE_BCM_BT_MSBC_SAMPLE_RATE) {
        uint32_t done = 0u;
        int16_t prev = Pipe->RenderPrevSample;

        while (done < InSamples) {
            int16_t dst[256];
            uint32_t chunk = InSamples - done;
            if (chunk > 128u)
                chunk = 128u;
            for (i = 0u; i < chunk; i++) {
                int16_t cur = InPcm[done + i];
                dst[i * 2u] = (int16_t)(((int32_t)prev + (int32_t)cur) / 2);
                dst[i * 2u + 1u] = cur;
                prev = cur;
            }
            (void)AppleBcmBtPcmRingWrite(&Pipe->TxPcm, dst, chunk * 2u);
            done += chunk;
        }
        Pipe->RenderPrevSample = prev;
        return InSamples * 2u;
    }

    return AppleBcmBtPcmRingWrite(&Pipe->TxPcm, InPcm, InSamples);
}
