/* SPDX-License-Identifier: MIT */
/*
 * Portable Bluetooth HFP / SCO / mSBC / CVSD core for AppleBcmBluetooth.
 *
 * Pure integer C (zero floating point, zero Windows-only dependencies) so the
 * exact same translation unit compiles into AppleBcmBluetooth.sys (ARM64
 * /kernel) and into macOS host unit tests under ASan/UBSan.
 */
#ifndef APPLE_BCM_BT_HFP_CORE_H
#define APPLE_BCM_BT_HFP_CORE_H

#include <stddef.h>
#include <stdint.h>

/* ------------------------------------------------------------------ *
 * HCI opcodes, events, air modes, and SCO packet framing
 * ------------------------------------------------------------------ */

/* Broadcom vendor-specific Write_SCO_PCM_Int_Param: byte 0 = SCO_Routing
 * (0x00 PCM, 0x01 HCI transport, 0x02 codec, 0x03 I2S). */
#define APPLE_BCM_BT_HCI_OP_WRITE_SCO_PCM_INT_PARAM     0xfc1cu
#define APPLE_BCM_BT_SCO_ROUTING_PCM                    0x00u
#define APPLE_BCM_BT_SCO_ROUTING_HCI                    0x01u

#define APPLE_BCM_BT_HCI_OP_SETUP_SYNC_CONN             0x0428u
#define APPLE_BCM_BT_HCI_OP_ACCEPT_SYNC_CONN            0x0429u
#define APPLE_BCM_BT_HCI_OP_ENHANCED_SETUP_SYNC_CONN    0x043du
#define APPLE_BCM_BT_HCI_OP_ENHANCED_ACCEPT_SYNC_CONN   0x043eu

#define APPLE_BCM_BT_HCI_EVT_DISCONN_COMPLETE           0x05u
#define APPLE_BCM_BT_HCI_EVT_SYNC_CONN_COMPLETE         0x2cu
#define APPLE_BCM_BT_HCI_EVT_SYNC_CONN_CHANGED          0x2du

/* Air_Mode values from Bluetooth Core Spec HCI_Synchronous_Connection_Complete */
#define APPLE_BCM_BT_SCO_AIR_MODE_ULAW                  0x00u
#define APPLE_BCM_BT_SCO_AIR_MODE_ALAW                  0x01u
#define APPLE_BCM_BT_SCO_AIR_MODE_CVSD                  0x02u
#define APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT           0x03u

/* Coding format IDs from HCI_Enhanced_Setup_Synchronous_Connection (0x043D) */
#define APPLE_BCM_BT_CODING_FMT_ULAW                    0x00u
#define APPLE_BCM_BT_CODING_FMT_ALAW                    0x01u
#define APPLE_BCM_BT_CODING_FMT_CVSD                    0x02u
#define APPLE_BCM_BT_CODING_FMT_TRANSPARENT             0x03u
#define APPLE_BCM_BT_CODING_FMT_LINEAR_PCM              0x04u
#define APPLE_BCM_BT_CODING_FMT_MSBC                    0x05u

/* HFP Codec IDs (HFP 1.6+ / bthhfpddi.h HFP_BYPASS_CODEC_ID_V1) */
#define APPLE_BCM_BT_HFP_CODEC_CVSD                     1u
#define APPLE_BCM_BT_HFP_CODEC_MSBC                     2u

/* HCI SCO packet header: 2-byte handle+PSF + 1-byte payload length */
#define APPLE_BCM_BT_SCO_HDR_SIZE                       3u
#define APPLE_BCM_BT_SCO_MAX_PAYLOAD                    255u
#define APPLE_BCM_BT_SCO_MAX_PACKET_SIZE \
    (APPLE_BCM_BT_SCO_HDR_SIZE + APPLE_BCM_BT_SCO_MAX_PAYLOAD)

/* Packet Status Flag (bits 12..13 of SCO handle word on D2H) */
#define APPLE_BCM_BT_SCO_PSF_OK                         0u
#define APPLE_BCM_BT_SCO_PSF_POSSIBLY_INVALID           1u
#define APPLE_BCM_BT_SCO_PSF_NO_DATA                    2u
#define APPLE_BCM_BT_SCO_PSF_PARTIALLY_LOST             3u

/* ------------------------------------------------------------------ *
 * mSBC (Bluetooth HFP 1.6+ Wideband Speech) constants
 * ------------------------------------------------------------------ */

#define APPLE_BCM_BT_MSBC_SAMPLE_RATE                   16000u
#define APPLE_BCM_BT_CVSD_SAMPLE_RATE                   8000u
#define APPLE_BCM_BT_MSBC_BLOCKS                        15u
#define APPLE_BCM_BT_MSBC_SUBBANDS                      8u
#define APPLE_BCM_BT_MSBC_BITPOOL                       26u
#define APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME             120u
#define APPLE_BCM_BT_MSBC_FRAME_BYTES                   57u
#define APPLE_BCM_BT_MSBC_H2_PACKET_BYTES               60u
#define APPLE_BCM_BT_MSBC_SYNCWORD                      0xadu
#define APPLE_BCM_BT_MSBC_H2_SYNC0                      0x01u

/* ------------------------------------------------------------------ *
 * PCM ring buffer (power-of-two sample count)
 * ------------------------------------------------------------------ */

#define APPLE_BCM_BT_PCM_RING_CAPACITY                  4096u
#define APPLE_BCM_BT_PCM_RING_MASK \
    (APPLE_BCM_BT_PCM_RING_CAPACITY - 1u)

typedef struct _APPLE_BCM_BT_PCM_RING {
    uint32_t ReadPos;
    uint32_t WritePos;
    uint32_t Overruns;
    uint32_t Underruns;
    int16_t Samples[APPLE_BCM_BT_PCM_RING_CAPACITY];
} APPLE_BCM_BT_PCM_RING;

/* ------------------------------------------------------------------ *
 * Active HCI SCO/eSCO link state (tracked from HCI events)
 * ------------------------------------------------------------------ */

typedef struct _APPLE_BCM_BT_SCO_HOST_CONFIG {
    uint8_t Valid;
    uint8_t HostPcm;        /* 1 = controller transcodes on-chip (Linear PCM on HCI SCO),
                             * 0 = transparent bitstream (host runs software mSBC). */
    uint32_t HostRateHz;    /* 16000 (WBS Linear PCM / mSBC) or 8000 (CVSD Linear PCM) */
} APPLE_BCM_BT_SCO_HOST_CONFIG;

typedef struct _APPLE_BCM_BT_SCO_LINK_STATE {
    uint8_t Active;
    uint8_t LinkType;       /* 0 = SCO, 2 = eSCO */
    uint8_t AirMode;        /* 0x02 = CVSD, 0x03 = Transparent/mSBC */
    uint8_t HostPcm;        /* 1 = 16-bit LE linear PCM on HCI SCO ring; 0 = mSBC H2 */
    uint8_t TxInterval;
    uint8_t RetransWindow;
    uint8_t BdAddr[6];
    uint16_t Handle;        /* 12-bit HCI connection handle */
    uint16_t RxPacketLen;   /* bytes per host SCO RX payload (e.g. 240 or 60) */
    uint16_t TxPacketLen;   /* bytes per host SCO TX payload (e.g. 240 or 60) */
    uint32_t LinkRateHz;    /* 8000 (CVSD) or 16000 (mSBC / WBS PCM) */
} APPLE_BCM_BT_SCO_LINK_STATE;

/* ------------------------------------------------------------------ *
 * Fixed-point mSBC encoder & decoder state
 * ------------------------------------------------------------------ */

typedef struct _APPLE_BCM_BT_MSBC_ENCODER {
    int32_t X[80];
    uint8_t H2Seq;          /* 0..3 -> {0x08, 0x38, 0xC8, 0xF8} */
    uint32_t FramesEncoded;
} APPLE_BCM_BT_MSBC_ENCODER;

#define APPLE_BCM_BT_MSBC_RX_STREAM_CAP                 256u

typedef struct _APPLE_BCM_BT_MSBC_DECODER {
    int32_t V[160];
    int16_t LastGoodPcm[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME];
    uint8_t HasLastGood;
    uint8_t PlcConsecutive;
    uint8_t StreamBuf[APPLE_BCM_BT_MSBC_RX_STREAM_CAP];
    uint32_t StreamLen;
    uint32_t FramesDecoded;
    uint32_t CrcErrors;
    uint32_t SyncDrops;
    uint32_t PlcFrames;
} APPLE_BCM_BT_MSBC_DECODER;

/* ------------------------------------------------------------------ *
 * Full-duplex HFP SCO <-> PCM pipeline (mSBC 16 kHz + CVSD 8 kHz)
 * ------------------------------------------------------------------ */

typedef struct _APPLE_BCM_BT_HFP_PIPELINE {
    uint8_t AirMode;        /* APPLE_BCM_BT_SCO_AIR_MODE_* */
    uint8_t HostPcm;        /* 1 = 16-bit LE linear PCM on HCI SCO; 0 = software mSBC */
    uint16_t TxPacketLen;   /* SCO payload bytes per TX packet */
    uint16_t RxPacketLen;   /* SCO payload bytes per RX packet */
    uint32_t LinkRateHz;    /* 16000 for mSBC/WBS PCM, 8000 for CVSD */

    APPLE_BCM_BT_MSBC_ENCODER Encoder;
    APPLE_BCM_BT_MSBC_DECODER Decoder;

    /* Native-rate PCM rings (LinkRateHz, 16-bit signed mono) */
    APPLE_BCM_BT_PCM_RING RxPcm;
    APPLE_BCM_BT_PCM_RING TxPcm;

    /* Staging buffer for segmenting 60-byte H2 mSBC frames across arbitrary
     * SCO TxPacketLen (e.g. 24, 30, 48, 60, 120 bytes). */
    uint8_t TxEncodedBuf[128];
    uint32_t TxEncodedPos;
    uint32_t TxEncodedLen;

    /* 1-sample boundary state for click-free 8<->16 kHz rate adaptation */
    int16_t CapturePrevSample;
    int16_t RenderPrevSample;

    uint32_t ScoRxPackets;
    uint32_t ScoRxBadPackets;
    uint32_t ScoTxPackets;
} APPLE_BCM_BT_HFP_PIPELINE;

/* ------------------------------------------------------------------ *
 * API declarations
 * ------------------------------------------------------------------ */

/* Build 8-byte Broadcom VSC 0xFC1C (Write_SCO_PCM_Int_Param). */
size_t AppleBcmBtBuildWriteScoPcmIntParamCommand(uint8_t *Out, size_t OutSize,
                                                 uint8_t ScoRouting);

/* Rewrite Input_Data_Path / Output_Data_Path to 0x00 (HCI transport) in
 * Enhanced_Setup_Synchronous_Connection (0x043D) and
 * Enhanced_Accept_Synchronous_Connection_Request (0x043E).
 * Windows BthPort sets 0x01 (external PCM/I2S bus) whenever the transport
 * advertises ScoSupportHCIBypass, which causes BCM4388 to leave the PCIe
 * SCO_H2D TX path misrouted and emit vendor error events until the remote
 * headset drops eSCO (~2.9 s, reason 0x13).
 * Returns 1 if either data-path byte was rewritten to 0x00, 0 otherwise. */
int AppleBcmBtHciPatchScoSetupDataPath(uint8_t *Command, size_t Length);

/* Snoop HCI Setup/Accept Synchronous Connection commands (0x0428/0x0429/0x043D/0x043E)
 * to learn whether the host data path carries controller-transcoded Linear PCM
 * (e.g. 16 kHz 16-bit PCM = 240 B/7.5 ms on BCM4388) or transparent mSBC frames. */
int AppleBcmBtHciSnoopScoSetupCommand(const uint8_t *Command, size_t Length,
                                      APPLE_BCM_BT_SCO_HOST_CONFIG *OutCfg);

/* Apply snooped host-data-path config to an open SCO link state. */
void AppleBcmBtScoApplyHostConfig(APPLE_BCM_BT_SCO_LINK_STATE *State,
                                  const APPLE_BCM_BT_SCO_HOST_CONFIG *HostCfg);

/* Parse HCI events (0x2C, 0x2D, 0x05) into link state.
 * Returns: 0 = unrelated event, 1 = SCO link opened/updated, -1 = SCO link closed. */
int AppleBcmBtHciSnoopScoEvent(const uint8_t *Event, size_t Length,
                               APPLE_BCM_BT_SCO_LINK_STATE *State);

/* Parse/build 3-byte HCI SCO header. */
size_t AppleBcmBtScoBuildPacket(uint8_t *Out, size_t OutSize,
                                uint16_t Handle, const uint8_t *Payload,
                                uint8_t PayloadLen);
int AppleBcmBtScoParsePacket(const uint8_t *Packet, size_t PacketLen,
                             uint16_t *Handle, uint8_t *Psf,
                             const uint8_t **Payload, uint8_t *PayloadLen);

/* mSBC low-level codec primitives. */
uint8_t AppleBcmBtMsbcCrc8(const uint8_t *Frame57);
uint8_t AppleBcmBtMsbcH2SeqByte(uint8_t SeqIndex);
int AppleBcmBtMsbcIsValidH2SeqByte(uint8_t Byte);
void AppleBcmBtMsbcBitAlloc(const uint8_t ScaleFactors[8], uint8_t BitsOut[8]);

void AppleBcmBtMsbcEncoderInit(APPLE_BCM_BT_MSBC_ENCODER *Enc);
int AppleBcmBtMsbcEncodeFrame(APPLE_BCM_BT_MSBC_ENCODER *Enc,
                              const int16_t Pcm[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME],
                              uint8_t OutFrame[APPLE_BCM_BT_MSBC_FRAME_BYTES]);
int AppleBcmBtMsbcEncodeH2Packet(APPLE_BCM_BT_MSBC_ENCODER *Enc,
                                 const int16_t Pcm[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME],
                                 uint8_t OutPacket[APPLE_BCM_BT_MSBC_H2_PACKET_BYTES]);

void AppleBcmBtMsbcDecoderInit(APPLE_BCM_BT_MSBC_DECODER *Dec);
int AppleBcmBtMsbcDecodeFrame(APPLE_BCM_BT_MSBC_DECODER *Dec,
                              const uint8_t Frame[APPLE_BCM_BT_MSBC_FRAME_BYTES],
                              int16_t OutPcm[APPLE_BCM_BT_MSBC_SAMPLES_PER_FRAME]);
size_t AppleBcmBtMsbcDecoderFeed(APPLE_BCM_BT_MSBC_DECODER *Dec,
                                 const uint8_t *Data, size_t Length,
                                 uint8_t Psf, int16_t *OutPcm,
                                 size_t MaxOutSamples);

/* PCM ring buffer primitives. */
void AppleBcmBtPcmRingInit(APPLE_BCM_BT_PCM_RING *Ring);
uint32_t AppleBcmBtPcmRingAvailable(const APPLE_BCM_BT_PCM_RING *Ring);
uint32_t AppleBcmBtPcmRingFree(const APPLE_BCM_BT_PCM_RING *Ring);
uint32_t AppleBcmBtPcmRingWrite(APPLE_BCM_BT_PCM_RING *Ring,
                                const int16_t *Samples, uint32_t Count);
uint32_t AppleBcmBtPcmRingRead(APPLE_BCM_BT_PCM_RING *Ring,
                               int16_t *OutSamples, uint32_t Count);

/* Full-duplex HFP pipeline (handles hardware-transcoded 16/8 kHz Linear PCM,
 * software mSBC 16 kHz, CVSD 8 kHz, and 8<->16 kHz rate adaptation). */
void AppleBcmBtHfpPipelineResetEx(APPLE_BCM_BT_HFP_PIPELINE *Pipe,
                                  uint8_t AirMode, uint8_t HostPcm,
                                  uint32_t LinkRateHz,
                                  uint16_t TxPacketLen,
                                  uint16_t RxPacketLen);
void AppleBcmBtHfpPipelineReset(APPLE_BCM_BT_HFP_PIPELINE *Pipe,
                                uint8_t AirMode, uint16_t TxPacketLen,
                                uint16_t RxPacketLen);
uint32_t AppleBcmBtHfpPipelineOnScoRx(APPLE_BCM_BT_HFP_PIPELINE *Pipe,
                                      uint8_t Psf, const uint8_t *Payload,
                                      size_t Length);
size_t AppleBcmBtHfpPipelinePullScoTx(APPLE_BCM_BT_HFP_PIPELINE *Pipe,
                                      uint8_t *OutPayload, size_t PacketLen);
uint32_t AppleBcmBtHfpPipelineReadCapture(APPLE_BCM_BT_HFP_PIPELINE *Pipe,
                                          int16_t *OutPcm, uint32_t OutSamples,
                                          uint32_t ClientRateHz);
uint32_t AppleBcmBtHfpPipelineWriteRender(APPLE_BCM_BT_HFP_PIPELINE *Pipe,
                                          const int16_t *InPcm,
                                          uint32_t InSamples,
                                          uint32_t ClientRateHz);

#endif /* APPLE_BCM_BT_HFP_CORE_H */
