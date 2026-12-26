/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_T6030_H
#define NTASI_APPLE_AOP_T6030_H

/*
 * Apple T6030 / J514s (M3 Pro MacBook Pro 14") AOP Audio + Sensor Broker.
 *
 * CAPTURE ONLY: publishes a single ACX 1.1 capture circuit
 *   "Apple Internal Microphones" (48 kHz 2ch 16/32-bit PCM, 2ch/3ch float32)
 * backed by AOP EPIC v2 ('aop-audio' HFDC-2400000) and admac-aop-audio ch 1
 * (DART-AOP SID 10), while brokering all AOP sensor services (las, accel,
 * gyro, devmotion6, als, als-temp) to AppleAopSensors.sys over
 * GUID_DEVINTERFACE_APPLE_AOP_AUDIO and \Device\AppleAopBroker.
 *
 * Speakers remain exclusively owned by AppleMcaAudio (ACPI\NTAS0080).
 */

#include <ntddk.h>
#include <wdf.h>
#include <acx.h>
#include <stdint.h>

#include "AppleAopAudioCore.h"
#include "AppleAopAfkCore.h"
#include "AppleAopIoctl.h"
#include "AppleAopT8152Core.h"
#include "AppleAopT6030Core.h"

typedef struct _NTASI_AOP_ADAPTER NTASI_AOP_ADAPTER, *PNTASI_AOP_ADAPTER;

#define NTASI_T6030_POOL_TAG             '3POA' /* "AOP3" */

/* T6030 / J514s (M3 Pro) and T6031 / J516c (M3 Max) AOP ASC physical bases */
#define NTASI_T6030_ASC_PHYS_BASE        0x374400000ULL
#define NTASI_T6031_ASC_PHYS_BASE        0x2A8400000ULL

/* T8132 (M4) and T6040 / T6041 (M4 Pro / M4 Max) AOP ASC physical bases
 * (live 27.2 J713/J773g & 26.6.2 J616s/J616c ADTs; Linux t8132.dtsi &
 * t604x.dtsi). Both use unlocked dart,t8110 + admac (4-window _CRS). Note
 * T8132 shares 0x390600000ULL with 13-window T8142 and is disambiguated by
 * memory resource count (4 vs 13). */
#define NTASI_T8132_AOP_ASC_PHYS_BASE    0x390600000ULL
#define NTASI_T604X_AOP_ASC_PHYS_BASE    0x510600000ULL

/* _CRS window order for J514s / J516c / M4 AOPA.asl (ACPI\NTAS0081) */
#define NTASI_T6030_RES_ASC              0u /* T6030: 0x374400000, T6031: 0x2A8400000 */
#define NTASI_T6030_RES_SRAM             1u /* T6030: 0x374C00000, T6031: 0x2A8C00000 */
#define NTASI_T6030_RES_DART             2u /* T6030: 0x374818000, T6031: 0x2A8818000 */
#define NTASI_T6030_RES_ADMAC            3u /* T6030: 0x374980000, T6031: 0x2A8980000 */
#define NTASI_T6030_RES_COUNT            4u

#define NTASI_T6030_PAGE_SIZE            0x4000u
#define NTASI_T6030_DMA_TIMER_MS         2u
#define NTASI_T6030_HPAI_PERIOD_FRAMES   480u   /* 10 ms @ 48 kHz */
#define NTASI_T6030_HPAI_PERIOD_BYTES    (NTASI_T6030_HPAI_PERIOD_FRAMES * 12u) /* 5760 B */
#define NTASI_T6030_HPAI_PERIODS         4u     /* 23040 B -> 2 x 16 KiB DART pages */

#define NTASI_T6030_AFK_EP_FIRST         0x20u
#define NTASI_T6030_AFK_EP_COUNT         0x11u  /* 0x20..0x30 */
#define NTASI_T6030_MAX_DMA_ALLOCS       160u
#define NTASI_T6030_MAX_L1_TABLES        16u
#define NTASI_T6030_MAX_L2_TABLES        48u
#define NTASI_T6030_MAX_FW_SEGS          8u
#define NTASI_T6030_MAX_DAPF_WINS        16u

/* HFDC-2400000 constants (verified against live J514s ADT) */
#define NTASI_T6030_DEV_LILB             0x6C696C62u /* "lilb" */
#define NTASI_T6030_PROP_HFDECIMATOR     212u
#define NTASI_T6030_HFDC_COEFF_SLOTS     1023u
#define NTASI_T6030_HFDC_CONFIG_LEN      (16u + NTASI_T6030_HFDC_COEFF_SLOTS * 8u) /* 8200 B */
#define NTASI_T6030_HFDC_MAX_ADT_BYTES   4096u

/* Persisted diagnostic telemetry written to Device Parameters\AppleAopT6030Status */
#define NTASI_T6030_STATUS_SIGNATURE     0x30333036u /* "6030" */
#define NTASI_T6030_STATUS_VERSION       1u

typedef struct _NTASI_AOP_T6030_STATUS {
    ULONG     Signature;
    ULONG     Version;
    ULONG     Size;
    ULONG     Stage;
    LONG      LastError;
    ULONG     ResourceCount;
    ULONG     DartVer;
    ULONG     DartError0;
    ULONG     FwSegCount;
    ULONG     DapfWinCount;
    ULONG     AdtPdmFound;
    ULONG     AdtHfdcFound;
    ULONG     HfdcCoeffBytes;
    ULONG     SensorCalMask;
    ULONG     RtkApReady;
    ULONGLONG RtkEpBitmap;
    ULONG     TotalServices;
    ULONG     AudioServiceFound;
    UCHAR     AudioEp;
    UCHAR     Reserved0[3];
    ULONG     AudioChannel;
    ULONG     AudioTxBufSz;
    ULONG     AudioRxBufSz;
    ULONG     AttachRc[4];          /* hpai, lpai, pdm0, lilb */
    ULONG     LpaiCfgRc;
    ULONG     PdmCfgRc;
    ULONG     HfdcCfgRc;
    ULONG     HpaiInitState;        /* FourCC from GetDeviceProp('hpai', 200) */
    ULONG     HpaiFormatCode;       /* AudioPropertyFormat word 1 */
    ULONG     HpaiFormatFourcc;     /* AudioPropertyFormat word 2 */
    ULONG     HpaiSampleRate;       /* AudioPropertyFormat word 3 */
    ULONG     HpaiChannels;         /* AudioPropertyFormat word 4 */
    ULONG     HpaiBytesPerSample;   /* AudioPropertyFormat word 5 */
    ULONG     LastPowerStartRc[2];  /* idle->pw1, pw1->pwrd */
    ULONG     LastPowerStopRc[2];   /* pwrd->pw1, pw1->idle */
    ULONG     AdmacRxSramSize;
    ULONG     AdmacStartLatched;
    ULONG     AdmacRingErrCount;
    ULONG     StreamRunCount;
    ULONGLONG AdmacPeriodsCompleted;
    ULONGLONG DmaTimerTicks;
    ULONGLONG NonZeroFrames;
    ULONG     FirstRawWords[12];    /* first 4 non-zero 3ch frames captured */
    ULONG     FirstRawValid;
    ULONG     CircuitCreated;
    ULONG     BrokerCreated;
    /* AFK bring-up diagnostics */
    ULONG     AfkInitSeenMask;
    ULONG     AfkGetBufMask;
    ULONG     AfkGetBufFailMask;
    ULONG     AfkStartedMask;
    ULONG     AfkRecvMask;
    ULONG     AfkMaxGetBufSz;
    ULONG     AfkTotalRxMsgs;
    ULONG     AfkDrainEntries;
    ULONG     AfkDrainBadMagic;
    ULONG     AfkFirstBadWord;
    ULONG     MboxA2iCtrl;
    ULONG     MboxI2aCtrl;
    ULONG     DmaAllocCount;
    ULONG     ActiveMicGainDb;
} NTASI_AOP_T6030_STATUS, *PNTASI_AOP_T6030_STATUS;

/* DART-AOP allocation and 4-level page table tracking */
typedef struct _NTASI_T6030_DMA_ALLOC {
    PVOID    RawVa;
    PUCHAR   Va;
    uint64_t Phys;
    uint64_t Iova;
    size_t   Size;
} NTASI_T6030_DMA_ALLOC;

typedef struct _NTASI_T6030_DART_STREAM {
    uint32_t           Sid;
    BOOLEAN            L0Owned;
    uint64_t           L0Phys;
    volatile uint64_t *L0Va;
    uint64_t           NextIova;
    uint32_t           L1Count;
    uint32_t           L1L0Index[NTASI_T6030_MAX_L1_TABLES];
    uint64_t           L1Phys[NTASI_T6030_MAX_L1_TABLES];
    volatile uint64_t *L1Va[NTASI_T6030_MAX_L1_TABLES];
    uint32_t           L2Count;
    uint32_t           L2L0Index[NTASI_T6030_MAX_L2_TABLES];
    uint32_t           L2L1Index[NTASI_T6030_MAX_L2_TABLES];
    uint64_t           L2Phys[NTASI_T6030_MAX_L2_TABLES];
    volatile uint64_t *L2Va[NTASI_T6030_MAX_L2_TABLES];
} NTASI_T6030_DART_STREAM;

typedef struct _NTASI_T6030_FW_SEG {
    uint64_t Phys;
    uint64_t Remap;
    uint32_t Size;
} NTASI_T6030_FW_SEG;

typedef struct _NTASI_T6030_DAPF_WIN {
    uint64_t Start;
    uint64_t End;
} NTASI_T6030_DAPF_WIN;

typedef struct _NTASI_T6030_AFK_EP {
    BOOLEAN  HasTx;
    BOOLEAN  HasRx;
    BOOLEAN  Started;
    uint64_t BufIova;
    PUCHAR   BufVa;
    size_t   BufSize;
    uint32_t TxOff, TxBlk, TxBufSz;
    uint32_t RxOff, RxBlk, RxBufSz;
    uint16_t Seq;
} NTASI_T6030_AFK_EP;

typedef struct _NTASI_T6030_ACX_HOOK {
    ACXSTREAM Stream;
    PUCHAR    PacketBuffer;
    ULONG     PacketCount;
    ULONG     PacketSize;
    ULONG     FrameBytes;
    ULONG     Channels;
    ULONG     BitsPerSample;
    BOOLEAN   IsFloat;
    ULONG     ByteOffset;
    ULONG     CurrentPacket;
    ULONGLONG PacketsCompleted;
    ULONGLONG FramesTransferred;
    ULONGLONG LastPacketQpc;
    BOOLEAN   Running;
    struct ntasi_t6030_mic_dsp Dsp;
} NTASI_T6030_ACX_HOOK, *PNTASI_T6030_ACX_HOOK;

typedef struct _NTASI_AOP_T6030_STATE {
    PNTASI_AOP_ADAPTER Parent;
    WDFDEVICE          Device;

    /* Mapped _CRS MMIO apertures */
    PVOID              Mapped[NTASI_T6030_RES_COUNT];
    SIZE_T             MappedLength[NTASI_T6030_RES_COUNT];
    ULONGLONG          MappedPhys[NTASI_T6030_RES_COUNT];
    ULONG              ResourceCount;

    /* DART-AOP streams (SID 0 = AOP, SID 10 = admac-aop-audio) */
    uint32_t           DartVer;
    NTASI_T6030_DART_STREAM Dart0;
    NTASI_T6030_DART_STREAM Dart10;
    NTASI_T6030_DMA_ALLOC   DmaAllocs[NTASI_T6030_MAX_DMA_ALLOCS];
    ULONG              DmaAllocCount;
    NTASI_T6030_DMA_ALLOC   DmRing;     /* 16 KiB SID0 fastpath ring for devmotion6 */
    NTASI_T6030_DMA_ALLOC   HpaiRing;   /* 32 KiB SID10 cyclic ring for ADMAC ch 1  */

    /* ADT-extracted firmware, calibration, PDM & HFDC parameters */
    NTASI_T6030_FW_SEG   FwSegs[NTASI_T6030_MAX_FW_SEGS];
    ULONG                FwSegCount;
    NTASI_T6030_DAPF_WIN DapfWins[NTASI_T6030_MAX_DAPF_WINS];
    ULONG                DapfWinCount;
    ULONG                SensorCalMask;
    NTASI_AOP_SENSOR_CAL_ENTRY AccelCal[3];
    NTASI_AOP_SENSOR_CAL_ENTRY GyroCal[3];

    /* audio-pdm2 ADT properties */
    BOOLEAN              AdtPdmFound;
    uint32_t             PdmBytesPerSample;
    uint32_t             PdmClockSource;
    uint32_t             PdmFrequency;
    uint32_t             PdmcFrequency;
    uint32_t             PdmSlowClockSpeed;
    uint32_t             PdmFastClockSpeed;
    uint32_t             PdmChannelPolarity;
    uint32_t             PdmChannelPhase;
    uint32_t             PdmMicTurnOnMs;
    uint32_t             PdmMicSettleMs;

    /* hfdc-2400000 ADT properties */
    BOOLEAN              AdtHfdcFound;
    uint32_t             HfdcLatency;
    uint8_t              HfdcRatios[4];
    uint32_t             HfdcFilterLengths;
    uint32_t             HfdcCoeffBytes;
    uint8_t              HfdcCoeffs[NTASI_T6030_HFDC_MAX_ADT_BYTES];

    /* RTKit / AFK EPIC v2 transport (protected by CtrlLock) */
    BOOLEAN              AopBooted;
    BOOLEAN              RtkApReady;
    uint64_t             RtkEpBitmap;
    NTASI_T6030_AFK_EP   Afk[NTASI_T6030_AFK_EP_COUNT];
    BOOLEAN              AudioServiceFound;
    UCHAR                AudioEp;
    ULONG                AudioChannel;
    BOOLEAN              AudioConfigured;
    ULONG                PowerCookie;
    ULONG                HpaiPowerState; /* 0=idle, 1=pw1, 2=pwrd */

    /* Audio synchronous EPIC reply state */
    BOOLEAN              AudioReplyReceived;
    ULONG                AudioReplyRc;
    ULONG                AudioReplyExtraLen;
    UCHAR                AudioReplyExtra[128];

    /* Sensor Broker state (protected by CtrlLock) */
    WDFDEVICE                     BrokerDevice;
    NTASI_AOP_SENSOR_SVC_ENTRY    BrokerServices[NTASI_AOP_BROKER_MAX_SERVICES];
    ULONG                         BrokerServiceCount;
    NTASI_AOP_SENSOR_REPORT_ENTRY SensorReports[NTASI_AOP_BROKER_MAX_REPORTS];
    ULONG                         SensorReportHead;
    ULONG                         SensorReportCount;
    BOOLEAN                       BrokerReplyReceived;
    UCHAR                         BrokerReplyEp;
    USHORT                        BrokerReplySub;
    ULONG                         BrokerReplyChan;
    ULONG                         BrokerReplyRc;
    ULONG                         BrokerReplyExtraLen;
    UCHAR                         BrokerReplyExtra[NTASI_AOP_BROKER_EPIC_EXTRA_MAX];

    /* ADMAC-AOP-AUDIO ch 1 RX state (protected by DmaLock during Active) */
    BOOLEAN              HpaiDmaActive;
    ULONG                HpaiNextCompleteIdx;
    ULONG                HpaiDescId;
    ULONGLONG            HpaiPeriodsCompleted;
    ULONGLONG            DmaTimerTicks;
    ULONGLONG            NonZeroFrames;
    ULONG                AdmacRingErrCount;
    ULONG                FirstRawWords[12];
    BOOLEAN              FirstRawValid;

    /* Locks, timer & ACX capture circuit */
    WDFSPINLOCK          DmaLock;
    WDFWAITLOCK          CtrlLock;
    WDFTIMER             DmaTimer;
    ACXCIRCUIT           CircuitHpai;
    PNTASI_T6030_ACX_HOOK StreamHook;

    /* Telemetry snapshot */
    NTASI_AOP_T6030_STATUS Status;
} NTASI_AOP_T6030_STATE, *PNTASI_AOP_T6030_STATE;

/* ---- AppleAopT6030Hw.c ------------------------------------------------- */

BOOLEAN  AppleAopT6030DetectResources(WDFCMRESLIST ResourcesTranslated);
NTSTATUS AppleAopT6030PrepareHardware(PNTASI_AOP_ADAPTER Adapter,
                                      WDFCMRESLIST ResourcesTranslated);
VOID     AppleAopT6030ReleaseHardware(PNTASI_AOP_ADAPTER Adapter);
VOID     AppleAopT6030D0Entry(PNTASI_AOP_ADAPTER Adapter);
VOID     AppleAopT6030D0Exit(PNTASI_AOP_ADAPTER Adapter);

NTSTATUS AppleAopT6030StreamStart(PNTASI_AOP_T6030_STATE State);
VOID     AppleAopT6030StreamStop(PNTASI_AOP_T6030_STATE State);

NTSTATUS AppleAopT6030SensorGetInfo(PNTASI_AOP_T6030_STATE State,
                                    PNTASI_AOP_SENSOR_BROKER_INFO OutInfo);
NTSTATUS AppleAopT6030SensorEpicCall(PNTASI_AOP_T6030_STATE State,
                                     const NTASI_AOP_SENSOR_EPIC_REQ *Req,
                                     PNTASI_AOP_SENSOR_EPIC_RESP Resp);
NTSTATUS AppleAopT6030SensorPollReports(PNTASI_AOP_T6030_STATE State,
                                        PNTASI_AOP_SENSOR_POLL_OUT Out);

/* ---- AppleAopT6030Acx.c ------------------------------------------------ */

NTSTATUS AppleAopT6030AcxCreateCircuit(PNTASI_AOP_T6030_STATE State);
VOID     AppleAopT6030AcxDetachCircuit(PNTASI_AOP_T6030_STATE State);
VOID     AppleAopT6030AcxDeliverCaptureLocked(PNTASI_T6030_ACX_HOOK Hook,
                                              const VOID *DmaData,
                                              ULONG Frames);

#endif /* NTASI_APPLE_AOP_T6030_H */
