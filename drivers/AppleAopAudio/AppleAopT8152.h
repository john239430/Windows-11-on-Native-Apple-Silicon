/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_T8152_H
#define NTASI_APPLE_AOP_T8152_H

/*
 * Apple T8152 / J804 (M6 MacBook Pro) and T8142 / J813 (M5 MacBook Air 13")
 * kernel hardware & ACX interface. One state machine drives both boards; the
 * differences are data in NTASI_T8152_BOARD_PROFILE (AppleAopT8152Hw.c) and
 * AppleAopT8142Core.
 *
 * Included by AppleAopAudio.h / AppleAopT8152Hw.c / AppleAopT8152Acx.c.
 */

#include <ntddk.h>
#include <wdf.h>
#include <acx.h>

#include "AppleAopT8152Core.h"
#include "AppleAopT8142Core.h"
#include "AppleAopAfkCore.h"
#include "AppleAopIoctl.h"
#include "../AppleI2c/AppleI2cCore.h"
#include "../AppleMcaAudio/AppleMcaIoctl.h"
#include "../AppleMcaAudio/AppleMcaSgv2Core.h"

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

/* Largest _CRS any board publishes (J813: J804's 12 + the NUB GPIO window). */
#define NTASI_T8152_RES_MAX              NTASI_T8142_RES_COUNT

typedef enum _NTASI_AOP_BOARD {
    NtasiAopBoardJ804 = 0, /* T8152, ACPI\NTAS0081 */
    NtasiAopBoardJ813 = 1, /* T8142, ACPI\AURA8157 */
} NTASI_AOP_BOARD;

/*
 * One mailbox: J804's counted post-office FIFO (status word, 64-bit halves)
 * or an ASC v4 mailbox (separate A2I / I2A control words, FULL / EMPTY).
 * Messages are read low half first; the high half's access moves the FIFO.
 */
typedef struct _NTASI_T8152_MBOX {
    PVOID   Base;
    BOOLEAN AscV4;
    ULONG   TxCtrl;   /* counted FIFO: the shared status word */
    ULONG   RxCtrl;
    ULONG   Send0;
    ULONG   Send1;
    ULONG   Recv0;
    ULONG   Recv1;
} NTASI_T8152_MBOX, *PNTASI_T8152_MBOX;

/* Everything that differs between the boards and is not a pure computation. */
typedef struct _NTASI_T8152_BOARD_PROFILE {
    NTASI_AOP_BOARD Board;
    ULONG   ResCount;
    /* GPIO (pin numbers on pinctrl_ap unless noted) */
    ULONG   GpioAmpSdz;
    ULONG   GpioJackReset;
    BOOLEAN JackResetOnNub;     /* J813: NUB GPIO window (_CRS 12) */
    /* PMGR */
    ULONG   PmgrPsI2c1;         /* main PMGR page offsets */
    ULONG   PmgrPsI2c3;
    ULONG   PmgrBaseNsA;        /* AOP PMGR page (_CRS 5), read-only */
    ULONG   LeapLeaves[3];      /* raised in order after hpai pw0 */
    ULONG   LeapLeafCount;
    BOOLEAN ApMcaLeaves;        /* the AP raises MCA0..5 after cout/cin/spkr pw0 */
    /* ADMAC */
    BOOLEAN EvolvedAdmac;       /* t8140 layout (J813) vs T8152 paged layout */
    BOOLEAN BaseNsExclusive;    /* J804 base-ns: one TX and one RX at a time */
    ULONG   ChSpkr;
    ULONG   ChSense;
    ULONG   ChCout;
    ULONG   ChCin;
    ULONG   ChHpai;
    /* Speakers */
    const struct ntasi_tas2764_amp_desc *Amps;
    ULONG   AmpCount;
    ULONG   SpkrFrameBytes;
    ULONG   SpkrSlots;
    ULONG   SenseFrameBytes;
    BOOLEAN SenseFeedsSupervisor; /* J804's 12-word sense matches the supervisor */
} NTASI_T8152_BOARD_PROFILE, *PNTASI_T8152_BOARD_PROFILE;

/* Generic paged-ADMAC cyclic DMA channel state */
typedef struct _NTASI_T8152_DMA_CHANNEL {
    PVOID     AdmacBase;
    BOOLEAN   IsBaseNs;
    BOOLEAN   IsTx;
    ULONG     Channel;          /* ADMAC channel index (even=TX, odd=RX) */
    ULONG     Slice;            /* base-ns slice (0=spkr, 4=jack); J813: SRAM block */
    ULONG     BusWidthWord;
    ULONG     WordBytes;        /* J813 FIFOCTL sizing */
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
    ULONG     SpkrSlots;        /* speaker DMA slots per frame (6 J804, 4 J813) */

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

    /* Render diagnostics (status V3 RenderDiag) */
    ULONGLONG FetchCalls;       /* DMA periods that asked this stream for data */
    ULONGLONG UnderrunFrames;   /* frames played as silence: packet not released */
    ULONG     LastFetchFrames;  /* frames taken by the newest fetch */
    ULONG     SetPacketCalls;   /* EvtAcxStreamSetRenderPacket calls */
    ULONG     SetPacketLast;
    LONG      SetPacketLastStatus;
    ULONG     RunCount;
    LONG      RunStatus;        /* NTSTATUS of the newest EvtAcxStreamRun */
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

/* Main adapter state (allocated when mem[0].Start is 0x310600000 or 0x390600000) */
typedef struct _NTASI_AOP_T8152_STATE {
    PNTASI_AOP_ADAPTER Parent;
    WDFDEVICE          Device;
    NTASI_T8152_BOARD_PROFILE Prof;

    /* 12 (J804) or 13 (J813) mapped _CRS windows */
    PVOID              Mapped[NTASI_T8152_RES_MAX];
    SIZE_T             MappedLength[NTASI_T8152_RES_MAX];
    ULONGLONG          MappedPhys[NTASI_T8152_RES_MAX];
    ULONG              ResourceCount;

    /* RTKit and setup-port mailboxes */
    NTASI_T8152_MBOX   Mbox;
    NTASI_T8152_MBOX   SetupMbox;
    struct ntasi_t8142_setup_eps SetupEps; /* J813: endpoints the EPMAP named */
    ULONG              SetupApState;
    ULONGLONG          AuraMediaCaps;      /* J813: J8MEDCAP answer (bit 0 audio) */
    ULONG              McaRefCount;
    BOOLEAN            LeapUp;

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

    /* SN012776 Speakers: J804 in-kernel supervisor, J813 speakerguardd v2 interlock */
    BOOLEAN            AmpsReady;
    BOOLEAN            AmpsSdzHigh;
    BOOLEAN            AmpsSenseArmed;
    BOOLEAN            AmpsOutputActive;
    ULONG              SpeakerAudibleReg;      /* Registry DWORD SpeakerAudible (default 0) */
    ULONG              SpeakerguardRequiredReg;/* Registry DWORD SpeakerguardRequired (default 1) */
    ULONG              EffectiveDvcFloor;      /* max(handoff.dvc_floor, 40) */
    ULONG              AmpGainMax;             /* effective CHNL_0 gain ceiling (<= 15) */
    ULONG              AmpProbeMask;           /* bitmask of verified SN012776 amps */
    UCHAR              AmpDvcCurrent[NTASI_T8152_AMP_COUNT];
    UCHAR              AmpGainReadback[NTASI_T8152_AMP_COUNT];
    UCHAR              AmpDieTempRaw[NTASI_T8152_AMP_COUNT];
    UCHAR              AmpLastFault[NTASI_T8152_AMP_COUNT];
    struct ntasi_spksafe_supervisor Supervisor;
    struct ntasi_sgv2_interlock     Sgv2;
    CHAR               AdtBoard[NTASI_SGV2_BOARD_MAX];
    UCHAR              AdtUnitIdSha256[NTASI_SGV2_UNIT_ID_BYTES];
    ULONG              AdtSpeakerId;
    BOOLEAN            AdtBoardValid;
    BOOLEAN            AdtUnitIdValid;
    BOOLEAN            AdtSpeakerIdValid;
    ULONG              Sgv2ProvisionedUnit;
    ULONGLONG          SpeakerFramesWritten;
    ULONG              SpeakerAuthDenied;
    ULONG              SpeakerUnderruns;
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

    /* Power (protected by CtrlLock) */
    BOOLEAN            Suspended;       /* D0 exit .. D0 entry: no hardware access */
    BOOLEAN            HibernateExit;   /* the last D0 exit went into hibernation */
    BOOLEAN            CircuitsCreated; /* the first start completed */
    ULONG              ColdRestarts;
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
VOID     AppleAopT8152D0Entry(PNTASI_AOP_ADAPTER Adapter,
                              WDF_POWER_DEVICE_STATE PreviousState);
VOID     AppleAopT8152D0Exit(PNTASI_AOP_ADAPTER Adapter, BOOLEAN Hibernating);

/* speakerguardd v2 Windows kernel interlock (IOCTL 0x810..0x816) */
VOID     AppleAopT8152Sgv2OnFileClose(PNTASI_AOP_T8152_STATE State,
                                      uintptr_t OwnerToken);
NTSTATUS AppleAopT8152Sgv2GetInfo(PNTASI_AOP_T8152_STATE State,
                                  PNTASI_MCA_SGV2_INFO Info);
NTSTATUS AppleAopT8152Sgv2Acquire(PNTASI_AOP_T8152_STATE State,
                                  uintptr_t OwnerToken);
NTSTATUS AppleAopT8152Sgv2ProvisionProfile(PNTASI_AOP_T8152_STATE State,
                                           uintptr_t OwnerToken,
                                           const NTASI_MCA_SGV2_PROFILE_PROVISION *Prov);
NTSTATUS AppleAopT8152Sgv2SetCrossover(PNTASI_AOP_T8152_STATE State,
                                       uintptr_t OwnerToken,
                                       const NTASI_MCA_SGV2_CROSSOVER_REQ *Req);
NTSTATUS AppleAopT8152Sgv2RenewLease(PNTASI_AOP_T8152_STATE State,
                                     uintptr_t OwnerToken,
                                     const NTASI_MCA_SGV2_LEASE_REQ *Req,
                                     PNTASI_MCA_SGV2_LEASE_RESP Resp);
NTSTATUS AppleAopT8152Sgv2ReleaseLease(PNTASI_AOP_T8152_STATE State,
                                       uintptr_t OwnerToken);

NTSTATUS AppleAopT8152StreamStart(PNTASI_AOP_T8152_STATE State,
                                  NTASI_T8152_STREAM_KIND Kind);
VOID     AppleAopT8152StreamStop(PNTASI_AOP_T8152_STATE State,
                                 NTASI_T8152_STREAM_KIND Kind);

VOID     AppleAopT8152RecordStreamDiag(PNTASI_AOP_T8152_STATE State,
                                       ULONG Kind, ULONG Step,
                                       NTSTATUS Status, ULONG Detail);

VOID     AppleAopT8152FillStatusReport(PNTASI_AOP_T8152_STATE State,
                                       PNTASI_AOP_T8152_STATUS_REPORT Report);
ULONG    AppleAopT8152CopyStatusReport(PNTASI_AOP_T8152_STATE State, PVOID Out,
                                       SIZE_T OutLength);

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
