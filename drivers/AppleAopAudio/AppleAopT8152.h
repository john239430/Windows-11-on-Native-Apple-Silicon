/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_T8152_H
#define NTASI_APPLE_AOP_T8152_H

/*
 * Apple T8152 / J804 (M6 MacBook Pro) kernel hardware & ACX interface.
 *
 * Included by AppleAopAudio.h / AppleAopT8152Hw.c / AppleAopT8152Acx.c.
 */

#include <ntddk.h>
#include <wdf.h>
#include <acx.h>

#include "AppleAopT8152Core.h"
#include "AppleAopAfkCore.h"
#include "AppleAopIoctl.h"
#include "../AppleI2c/AppleI2cCore.h"

/* Forward declaration of parent adapter context. */
typedef struct _NTASI_AOP_ADAPTER NTASI_AOP_ADAPTER, *PNTASI_AOP_ADAPTER;

#define NTASI_T8152_POOL_TAG             '8POA' /* "AOP8" */

/* Timer cadences */
#define NTASI_T8152_DMA_TIMER_MS         2u
#define NTASI_T8152_WATCHDOG_TIMER_MS    50u
#define NTASI_T8152_JACK_POLL_DIVIDER    4u   /* 4 * 50 ms = 200 ms */

/* Default DMA ring period geometries (all 48 kHz, 4 periods per ring). */
#define NTASI_T8152_RING_PERIODS         4u
#define NTASI_T8152_HPAI_PERIOD_FRAMES   480u  /* 10 ms: 480 * 12 B = 5760 B */
#define NTASI_T8152_SPKR_PERIOD_FRAMES   480u  /* 10 ms: 480 * 24 B = 11520 B */
#define NTASI_T8152_SENSE_PERIOD_FRAMES  1024u /* 21.3 ms: 1024 * 24 B = 24576 B */
#define NTASI_T8152_COUT_PERIOD_FRAMES   480u  /* 10 ms: 480 * 8 B = 3840 B */
#define NTASI_T8152_CIN_PERIOD_FRAMES    480u  /* 10 ms: 480 * 4 B = 1920 B */
#define NTASI_T8152_SENSE_BLOCK_FRAMES   4096u /* AppleSpeakerSafetyCore period */

/* Stream identifiers for ACX callbacks */
typedef enum _NTASI_T8152_STREAM_KIND {
    NtasiT8152StreamHpai = 0,
    NtasiT8152StreamCout = 1,
    NtasiT8152StreamCin  = 2,
    NtasiT8152StreamSpkr = 3,
    NtasiT8152StreamCount = 4,
} NTASI_T8152_STREAM_KIND;

/* Generic paged-ADMAC cyclic DMA channel state */
typedef struct _NTASI_T8152_DMA_CHANNEL {
    PVOID     AdmacBase;
    BOOLEAN   IsBaseNs;
    BOOLEAN   IsTx;
    ULONG     Channel;          /* ADMAC channel index (even=TX, odd=RX) */
    ULONG     Slice;            /* base-ns slice (0=spkr, 4=jack) */
    ULONG     BusWidthWord;
    PUCHAR    RingVa;           /* MmNonCached pointer inside 16 MiB arena */
    ULONGLONG RingDva;          /* DVA_SID0 */
    ULONG     PeriodBytes;
    ULONG     Periods;
    ULONG     NextSubmitIdx;
    ULONG     NextCompleteIdx;
    ULONGLONG PeriodsCompleted;
    BOOLEAN   Active;
} NTASI_T8152_DMA_CHANNEL, *PNTASI_T8152_DMA_CHANNEL;

/* ACX stream hook (allocated in ACXSTREAM context, pointed to under DmaLock) */
typedef struct _NTASI_T8152_ACX_STREAM_HOOK {
    ACXSTREAM Stream;
    PUCHAR    PacketBuffer;
    ULONG     PacketCount;
    ULONG     PacketSize;
    ULONG     FrameBytes;       /* Host stream frame bytes */
    ULONG     Channels;
    ULONG     BitsPerSample;
    BOOLEAN   IsFloat;
    BOOLEAN   IsRender;

    /* Cursor & flow control (protected by DmaLock) */
    ULONG     ByteOffset;       /* Current read (render) or write (capture) offset */
    ULONG     CurrentPacket;    /* Monotonic 0-based packet index */
    ULONG     LastClientPacket; /* Render: newest packet released by OS */
    BOOLEAN   ClientPacketValid;
    BOOLEAN   EosSeen;
    ULONG     EosPacket;
    ULONG     EosLength;
    ULONGLONG PacketsCompleted;
    ULONGLONG FramesTransferred;
    ULONGLONG LastPacketQpc;
    BOOLEAN   Running;
} NTASI_T8152_ACX_STREAM_HOOK, *PNTASI_T8152_ACX_STREAM_HOOK;

/* Per-endpoint AOP audio service tracking */
typedef struct _NTASI_T8152_AOP_SERVICE {
    ULONG   DevId;
    ULONG   HeldState;        /* 'pw0 ' (fallback 'pw1 ') */
    ULONG   PwrdParam;        /* 0 (fallback 2 out / 1 in) */
    ULONG   Sequence;
    BOOLEAN Attached;
    BOOLEAN Running;
    BOOLEAN OutputMuteSupported;
    BOOLEAN IsOutput;
} NTASI_T8152_AOP_SERVICE, *PNTASI_T8152_AOP_SERVICE;

#define NTASI_T8152_AFK_SLOT_COUNT 17u /* endpoints 0x20..0x30 */

typedef struct _NTASI_T8152_AFK_SLOT {
    struct ntasi_aop_afk_endpoint Ep;
    PUCHAR    SharedVa;
    ULONGLONG SharedDva;
    ULONG     SharedLen;
    UCHAR     SubVersion;
    BOOLEAN   Started;
} NTASI_T8152_AFK_SLOT, *PNTASI_T8152_AFK_SLOT;

/* Main T8152 adapter state (allocated when mem[0].Start == 0x310600000ULL) */
typedef struct _NTASI_AOP_T8152_STATE {
    PNTASI_AOP_ADAPTER Parent;
    WDFDEVICE          Device;

    /* 12 mapped _CRS windows */
    PVOID              Mapped[NTASI_T8152_RES_COUNT];
    SIZE_T             MappedLength[NTASI_T8152_RES_COUNT];
    ULONGLONG          MappedPhys[NTASI_T8152_RES_COUNT];
    ULONG              ResourceCount;

    /* Validated copy of RO handoff page */
    struct j804_audio_handoff Handoff;
    BOOLEAN            HandoffValid;

    /* DMA arena bump allocators */
    PUCHAR             ArenaVa;
    struct ntasi_t8152_bump_alloc SetupAlloc; /* SID1: 0..1 MiB */
    struct ntasi_t8152_bump_alloc RtkitAlloc; /* SID0: 1..4 MiB */

    /* AOP RTKit / Setup / AFK state */
    BOOLEAN            AopBooted;
    BOOLEAN            SetupDone;
    ULONG              RtkitVersion;
    ULONG              SystemEpMask;
    ULONG              AppEpMask;
    UCHAR              AudioEp;
    ULONG              AudioChannel;
    UCHAR              EpicSubVersion;
    BOOLEAN            AudioServiceFound;
    ULONG              SetupEpMask;
    ULONG              Ep22MsgCount;
    ULONG              Ep22LastOpc;
    ULONG              Ep22GetBufBytes;
    ULONG              Ep22RxCount;
    NTASI_T8152_AFK_SLOT AfkSlots[NTASI_T8152_AFK_SLOT_COUNT];
    struct ntasi_aop_afk_endpoint AfkEp;
    PUCHAR             AfkSharedVa;
    ULONGLONG          AfkSharedDva;
    ULONG              AfkSharedLen;
    ULONG              AfkTxWptr;
    struct ntasi_aop_call_table Calls;
    UCHAR              LastReplyBuf[256];
    ULONG              LastReplyLen;
    ULONG              LastReplyRetcode;
    BOOLEAN            LastReplyValid;
    struct ntasi_aop_epic_header LastReplyHdr;

    /* AOP Sensor Broker state (protected by CtrlLock) */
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

    /* AOP audio services */
    NTASI_T8152_AOP_SERVICE SvcHpai;
    NTASI_T8152_AOP_SERVICE SvcSpkr;
    NTASI_T8152_AOP_SERVICE SvcCout;
    NTASI_T8152_AOP_SERVICE SvcCin;

    /* Paged ADMAC channels & mutual-exclusion arbiter */
    struct ntasi_t8152_base_ns_arbiter BaseNsArbiter;
    BOOLEAN            BaseNsCtlCleared;
    NTASI_T8152_DMA_CHANNEL ChHpai;
    NTASI_T8152_DMA_CHANNEL ChSpkr;
    NTASI_T8152_DMA_CHANNEL ChSense;
    NTASI_T8152_DMA_CHANNEL ChCout;
    NTASI_T8152_DMA_CHANNEL ChCin;

    /* CS42L84 Jack codec state */
    BOOLEAN            JackCodecReady;
    ULONG              JackChipId;
    ULONG              JackClockRefCount;
    UCHAR              JackTipState;
    UCHAR              JackRingState;
    enum ntasi_cs42l84_hs_type JackHsType;
    BOOLEAN            JackHeadphonePresent;
    BOOLEAN            JackHeadsetMicPresent;
    LONG               JackDacVolHalfDb;

    /* 6x SN012776 Speakers & in-kernel AppleSpeakerSafetyCore */
    BOOLEAN            AmpsReady;
    BOOLEAN            AmpsSdzHigh;
    BOOLEAN            AmpsSenseArmed;
    BOOLEAN            AmpsOutputActive;
    ULONG              SpeakerAudibleReg;   /* Registry DWORD SpeakerAudible (default 0) */
    ULONG              EffectiveDvcFloor;   /* max(handoff.dvc_floor, 40) */
    UCHAR              AmpDvcCurrent[NTASI_T8152_AMP_COUNT];
    UCHAR              AmpDieTempRaw[NTASI_T8152_AMP_COUNT];
    UCHAR              AmpLastFault[NTASI_T8152_AMP_COUNT];
    struct ntasi_spksafe_supervisor Supervisor;
    INT16             *SenseStaging;        /* 4096 * 12 int16 = 98304 B non-paged */
    ULONG              SenseStagingFrames;
    BOOLEAN            NeedEmergencyCutoff;
    BOOLEAN            SpeakerRenderRunning;

    /* Locks & timers */
    WDFSPINLOCK        DmaLock;
    WDFWAITLOCK        CtrlLock;
    WDFTIMER           DmaTimer;
    WDFTIMER           WatchdogTimer;
    BOOLEAN            WatchdogActive;
    ULONG              WatchdogTicks;
    ULONGLONG          DmaTimerTicks;

    /* ACX circuits, jacks & active stream hooks */
    ACXCIRCUIT         CircuitHpai;
    ACXCIRCUIT         CircuitCout;
    ACXCIRCUIT         CircuitCin;
    ACXCIRCUIT         CircuitSpkr;
    ACXJACK            JackCout;
    ACXJACK            JackCin;
    PNTASI_T8152_ACX_STREAM_HOOK StreamHooks[NtasiT8152StreamCount];

    /* Diagnostics */
    LONG               LastError;
    ULONG              Stage;
    ULONG              StreamDiag[8];
} NTASI_AOP_T8152_STATE, *PNTASI_AOP_T8152_STATE;

/* ---- AppleAopT8152Hw.c ------------------------------------------------- */

BOOLEAN  AppleAopT8152DetectResources(WDFCMRESLIST ResourcesTranslated);

NTSTATUS AppleAopT8152PrepareHardware(PNTASI_AOP_ADAPTER Adapter,
                                      WDFCMRESLIST ResourcesTranslated);
VOID     AppleAopT8152ReleaseHardware(PNTASI_AOP_ADAPTER Adapter);
VOID     AppleAopT8152D0Exit(PNTASI_AOP_ADAPTER Adapter);

NTSTATUS AppleAopT8152StreamStart(PNTASI_AOP_T8152_STATE State,
                                  NTASI_T8152_STREAM_KIND Kind);
VOID     AppleAopT8152StreamStop(PNTASI_AOP_T8152_STATE State,
                                 NTASI_T8152_STREAM_KIND Kind);

VOID     AppleAopT8152RecordStreamDiag(PNTASI_AOP_T8152_STATE State,
                                       ULONG Kind, ULONG Step,
                                       NTSTATUS Status, ULONG Detail);

VOID     AppleAopT8152FillStatusReport(PNTASI_AOP_T8152_STATE State,
                                       PNTASI_AOP_T8152_STATUS_REPORT Report);

NTSTATUS AppleAopT8152SensorGetInfo(PNTASI_AOP_T8152_STATE State,
                                    PNTASI_AOP_SENSOR_BROKER_INFO OutInfo);
NTSTATUS AppleAopT8152SensorEpicCall(PNTASI_AOP_T8152_STATE State,
                                     const NTASI_AOP_SENSOR_EPIC_REQ *Req,
                                     PNTASI_AOP_SENSOR_EPIC_RESP Resp);
NTSTATUS AppleAopT8152SensorPollReports(PNTASI_AOP_T8152_STATE State,
                                        PNTASI_AOP_SENSOR_POLL_OUT Out);

/* ---- AppleAopT8152Acx.c ------------------------------------------------ */

NTSTATUS AppleAopT8152AcxCreateCircuits(PNTASI_AOP_T8152_STATE State);
VOID     AppleAopT8152AcxNotifyJackState(PNTASI_AOP_T8152_STATE State,
                                         BOOLEAN HeadphonePresent,
                                         BOOLEAN HeadsetMicPresent);

/* Called from DMA timer under DmaLock to push/pull ACX packets */
VOID     AppleAopT8152AcxDeliverCaptureLocked(PNTASI_T8152_ACX_STREAM_HOOK Hook,
                                              const VOID *DmaData,
                                              ULONG Frames,
                                              NTASI_T8152_STREAM_KIND Kind);
ULONG    AppleAopT8152AcxFetchRenderLocked(PNTASI_T8152_ACX_STREAM_HOOK Hook,
                                           VOID *DmaOut,
                                           ULONG Frames,
                                           NTASI_T8152_STREAM_KIND Kind);

#endif /* NTASI_APPLE_AOP_T8152_H */
