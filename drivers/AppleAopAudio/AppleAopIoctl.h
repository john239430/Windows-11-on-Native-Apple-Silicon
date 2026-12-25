/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_IOCTL_H
#define NTASI_APPLE_AOP_IOCTL_H

/*
 * AppleAopAudio private IOCTL surface.
 *
 * The point of this surface is evidence.  Every open question this driver
 * cannot settle offline -- above all "was the AOP already running when Windows
 * started?" and "is aop_dart translating or bypassing?" -- is answered by a
 * register read that PrepareHardware performs and publishes here, so one boot
 * produces the answer whether or not the audio endpoint ever works.
 *
 * There is deliberately no IOCTL that writes a register, starts DMA, or
 * changes the boot policy. PrepareHardware reads the device's BootPolicy
 * value, or J316sBootPolicy for the J316s resource layout.
 */

#ifndef CTL_CODE
#include <devioctl.h>
#endif

#define NTASI_AOP_DEVICE_TYPE 0x8A12u

/* Read the whole per-boot telemetry block (NTASI_AOP_TELEMETRY_REPORT). */
#define IOCTL_NTASI_AOP_GET_TELEMETRY                                                    \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Re-read the volatile hardware state (ADMAC residue/ring/interrupt status and
 * the DART's per-stream TCR) and return a fresh telemetry block.  Pure reads.
 */
#define IOCTL_NTASI_AOP_REFRESH_STATE                                                    \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Return the PDM parameter set the driver is actually using, including where
 * it came from (ACPI APDM buffer or the compiled-in J414s fallback) and the
 * tap count it validated against filterLengths.
 */
#define IOCTL_NTASI_AOP_GET_PDM_PARAMS                                                   \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Return the T8152 / J804 (M6) audio status & safety telemetry report
 * (NTASI_AOP_T8152_STATUS_REPORT). Pure read; returns STATUS_NOT_SUPPORTED
 * on J414s.
 */
#define IOCTL_NTASI_AOP_GET_T8152_STATUS                                                 \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * T8152 / J804 (M6) AOP Sensor Broker interface for AppleAopSensors.sys:
 *   - 0x804 GET_INFO:     announced AFK services, ADT IMU cal, devmotion6 ring DVA
 *   - 0x805 EPIC_CALL:    synchronous EPIC v2/v4 call on any active AFK endpoint
 *   - 0x806 POLL_REPORTS: drain cached sensor reports + devmotion6 fastpath snapshot
 */
#define IOCTL_NTASI_AOP_SENSOR_GET_INFO                                                  \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_NTASI_AOP_SENSOR_EPIC_CALL                                                 \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x805, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_NTASI_AOP_SENSOR_POLL_REPORTS                                              \
    CTL_CODE(NTASI_AOP_DEVICE_TYPE, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS)

#define NTASI_AOP_TELEMETRY_VERSION 3u

/*
 * 'AOST' as a little-endian ULONG.  The record does NOT begin with this: it
 * sits at offsetof(NTASI_AOP_TELEMETRY_REPORT, Signature), so a decoder must
 * FIND it and subtract that offset to derive the base rather than assuming the
 * blob starts at the struct.  decode-apple-agx-start-telemetry.py:24-32 records
 * why: a decode attempted at an assumed base against a truncated buffer once
 * produced field values that looked entirely plausible and meant nothing.
 */
#define NTASI_AOP_TELEMETRY_SIGNATURE 0x54534F41u

/*
 * WHICH FIELDS WERE ACTUALLY MEASURED.
 *
 * Every group below is set by the one site that performs the read it names.  A
 * field whose group bit is clear was never written, and its zero means "not
 * taken" -- NOT "measured zero".  Without this, seven of the values in this
 * struct read as measurements while unmeasured: `BootMode == 0` decodes as
 * "ATTACH -- adopted a running core", `LastError == 0` decodes as
 * STATUS_SUCCESS, and `RtkitCrashed == 0` decodes as "did not crash", all from
 * memory no code ever touched.  That class of false root cause cost this
 * project four wrong answers on 2026-08-05; AppleBcmWifi carries the same
 * remedy.
 *
 * The decoder prints NOT PRESENT for any field whose group bit is clear.
 */
#define NTASI_AOP_SAMPLED_BOOT_PROBE     (1ull << 0)  /* ASC/MBOX/SRAM one-shot read */
#define NTASI_AOP_SAMPLED_BOOT_PLAN      (1ull << 1)  /* BootMode/Reason/flags decided */
#define NTASI_AOP_SAMPLED_BOOT_POLICY    (1ull << 2)  /* BootPolicy read in AddDevice */
#define NTASI_AOP_SAMPLED_BOOTARGS_SCAN  (1ull << 3)  /* bootargs blob walked */
#define NTASI_AOP_SAMPLED_BOOTARGS_WRITE (1ull << 4)  /* the four keys written back */
#define NTASI_AOP_SAMPLED_RTKIT_HELLO    (1ull << 5)
#define NTASI_AOP_SAMPLED_RTKIT_EPMAP    (1ull << 6)
#define NTASI_AOP_SAMPLED_RTKIT_BOOTED   (1ull << 7)
#define NTASI_AOP_SAMPLED_RTKIT_CRASH    (1ull << 8)  /* crashlog endpoint observed */
#define NTASI_AOP_SAMPLED_RTKIT_ERROR    (1ull << 9)  /* RtkitLastError assigned */
#define NTASI_AOP_SAMPLED_AUDIO_SERVICE  (1ull << 10)
#define NTASI_AOP_SAMPLED_AUDIO_ATTACH   (1ull << 11)
#define NTASI_AOP_SAMPLED_AUDIO_CONFIG   (1ull << 12)
#define NTASI_AOP_SAMPLED_AUDIO_RETCODE  (1ull << 13)
#define NTASI_AOP_SAMPLED_DART_PARAMS    (1ull << 14)
#define NTASI_AOP_SAMPLED_DART_TCR       (1ull << 15)
#define NTASI_AOP_SAMPLED_DART_TTBR      (1ull << 16)
#define NTASI_AOP_SAMPLED_DATAPATH       (1ull << 17)
#define NTASI_AOP_SAMPLED_ADMAC          (1ull << 18)
#define NTASI_AOP_SAMPLED_PLAN           (1ull << 19)
#define NTASI_AOP_SAMPLED_STREAM         (1ull << 20)
#define NTASI_AOP_SAMPLED_POLL           (1ull << 21)  /* the capture DPC ran */
#define NTASI_AOP_SAMPLED_LAST_ERROR     (1ull << 22)
#define NTASI_AOP_SAMPLED_PNP_FLAGS      (1ull << 23)  /* HardwareReady & friends */

/*
 * WHERE THE DRIVER GOT TO, STAMPED AND FLUSHED TO THE REGISTRY *BEFORE* THE
 * ACCESS EACH VALUE NAMES -- NOT AFTER.
 *
 * The whole point is a boot that ends in a data abort or a hang. An in-memory
 * telemetry block read back over an IOCTL tells you nothing if the machine
 * never reaches a prompt, and this driver's first hardware boot is exactly the
 * case where that is a live possibility. AppleBcmWifi learned this on
 * 2026-08-05: it survived an unrecoverable MMIO fault with usable evidence only
 * because it had already flushed its record before the faulting access.
 *
 * So the contract is: Stage is written and ZwFlushKey'd BEFORE the operation it
 * names is attempted. If the machine dies during that operation, the persisted
 * Stage is the operation that killed it. Read it on the next boot with
 *   reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\NTAS0081\0\Device Parameters"
 * (see tools/decode-apple-aop-audio-start-telemetry.py).
 */
#define NTASI_AOP_STAGE_ENTRY            0u  /* PrepareHardware entered       */
#define NTASI_AOP_STAGE_MAP_RESOURCES    1u  /* about to map the four windows */
#define NTASI_AOP_STAGE_DART_INSPECT     2u  /* about to READ aop_dart        */
#define NTASI_AOP_STAGE_PROBE_BOOT       3u  /* about to READ the ASC/SRAM    */
#define NTASI_AOP_STAGE_BRINGUP          4u  /* about to WRITE the ASC        */
#define NTASI_AOP_STAGE_REFRESH_VOLATILE 5u  /* about to re-read ADMAC/DART   */
#define NTASI_AOP_STAGE_CREATE_CIRCUIT   6u  /* about to publish the endpoint */
#define NTASI_AOP_STAGE_COMPLETE         7u  /* PrepareHardware returned OK   */
#define NTASI_AOP_STAGE_RELEASED         8u  /* ReleaseHardware unmapped      */

/*
 * REG_BINARY value under the devnode's Device Parameters key.
 *
 * V3, not V2: the v2 layout had no signature and no sampled bitmap, so a v2
 * blob decoded with the v3 table would silently report unmeasured fields as
 * measurements.  A new value name means an old blob is never found by the new
 * decoder rather than mis-read by it.
 */
#define NTASI_AOP_TELEMETRY_VALUE L"AppleAopAudioStartTelemetryV3"

/* Mirrors enum ntasi_aop_boot_mode / _reason so a verifier needs no header. */
#define NTASI_AOP_TELEMETRY_BOOT_ATTACH 0u
#define NTASI_AOP_TELEMETRY_BOOT_COLD   1u
#define NTASI_AOP_TELEMETRY_BOOT_REFUSE 2u

/* Why the capture data path is or is not available.  Fail-closed reasons. */
typedef enum _NTASI_AOP_DATAPATH_STATE {
    NtasiAopDataPathUnknown = 0,
    NtasiAopDataPathBypass = 1,        /* aop_dart streams bypass: DVA == PA  */
    NtasiAopDataPathBlockedTranslate = 2, /* DART is translating; refused     */
    NtasiAopDataPathBlockedStreamOff = 3, /* neither translate nor bypass     */
    NtasiAopDataPathBlockedParams = 4,    /* DART geometry or bypass unsupported */
    NtasiAopDataPathBlockedNoDart = 5,    /* DART window absent                */
} NTASI_AOP_DATAPATH_STATE;

typedef struct _NTASI_AOP_TELEMETRY_REPORT {
    ULONG Version;              /* NTASI_AOP_TELEMETRY_VERSION */
    ULONG Size;                 /* sizeof(NTASI_AOP_TELEMETRY_REPORT) */
    ULONG Signature;            /* NTASI_AOP_TELEMETRY_SIGNATURE, located not assumed */
    ULONG Reserved0;            /* explicit pad: keeps Sampled 8-aligned everywhere */
    ULONGLONG Sampled;          /* bitmap of NTASI_AOP_SAMPLED_*; see above */

    /*
     * THE ONE-SHOT MEASUREMENT (AppleAopBootCore.h).  All five are pure reads
     * taken before anything is written, in this order.
     */
    ULONG CpuControl;           /* ASC  + 0x44                          */
    ULONG I2aControl;           /* MBOX + 0x114                         */
    ULONG A2iControl;           /* MBOX + 0x110                         */
    ULONG BootargsOffset;       /* SRAM + 0x22c                         */
    ULONG BootargsSize;         /* SRAM + 0x230                         */
    ULONG SramLength;           /* length of the mapped SRAM window     */

    ULONG BootMode;             /* NTASI_AOP_TELEMETRY_BOOT_*           */
    ULONG BootReason;           /* enum ntasi_aop_boot_reason           */
    ULONG BootPolicy;           /* enum ntasi_aop_boot_policy as read   */
    UCHAR CpuRunningBefore;     /* CPU_RUN was already set              */
    UCHAR MailboxDirty;         /* IOP had unread messages queued       */
    UCHAR BootargsPlausible;
    UCHAR BootargsPatched;      /* the four T6020 keys were written     */
    ULONG BootargsPatchApplied; /* how many of the four keys landed     */

    /* RTKit */
    ULONG RtkitHelloMinVersion;
    ULONG RtkitHelloMaxVersion;
    ULONG RtkitNegotiatedVersion;
    ULONG RtkitSystemEndpoints; /* bitmap, endpoints < 0x20             */
    ULONG RtkitAppEndpoints;    /* bitmap of (endpoint - 0x20), 0x20..0x3f */
    LONG  RtkitLastError;       /* enum ntasi_asc_result / our own      */
    UCHAR RtkitBooted;
    UCHAR RtkitCrashed;

    /* AFK / EPIC */
    ULONG AudioEndpoint;        /* endpoint that announced "aop-audio"  */
    ULONG AudioChannel;         /* the announce's channel field         */
    ULONG AfkEndpointsStarted;  /* bitmap of (endpoint - 0x20)          */
    UCHAR AudioServiceFound;
    UCHAR AudioAttached;        /* pdm0 + hpai + lpai all attached      */
    UCHAR AudioConfigured;      /* lpai cfg + PDM + decimator accepted  */
    UCHAR AudioLastRetcodeValid;
    ULONG AudioLastRetcode;

    /* aop_dart, all pure reads */
    ULONG DartParams1;
    ULONG DartParams2;
    ULONG DartParams3;
    ULONG DartParams4;
    ULONG DartTcrStreamAop;     /* TCR[0]  */
    ULONG DartTcrStreamAdmac;   /* TCR[10] */
    ULONG DartTtbrStreamAop;
    ULONG DartTtbrStreamAdmac;
    ULONG DataPathState;        /* NTASI_AOP_DATAPATH_STATE */

    /* aop_admac */
    ULONG AdmacImprint;
    ULONG AdmacTxSramSize;
    ULONG AdmacRxSramSize;
    ULONG AdmacChannelResidue;
    ULONG AdmacChannelDescRing;
    ULONG AdmacChannelReportRing;
    ULONG AdmacChannelIntStatus;
    /*
     * CONFIGURATION ECHO, NOT A MEASUREMENT.  Both are assigned from
     * ntasi_aop_capture_channel() / ntasi_aop_capture_irq_index(), which return
     * the compile-time constants NTASI_AOP_MIC_ADMAC_CHANNEL (1) and
     * NTASI_AOP_ADMAC_IRQ_INDEX (2) unconditionally
     * (AppleAopCaptureCore.c:134-142).  ADMAC has no register that reports
     * which channel carries the microphone, so this cannot be read back and
     * the driver is echoing its own constant.  They are deliberately covered
     * by NO sampled bit and the decoder labels them "configured"; an earlier
     * comment here said "must read back as", which invited exactly the reading
     * that the value confirms the hardware agrees.  It does not.
     */
    ULONG AdmacIrqIndex;        /* configured IRQ output index (constant 2) */
    ULONG AdmacChannel;         /* configured ADMAC channel   (constant 1) */

    /* capture plan currently programmed, zero when no stream is running */
    ULONG PlanRate;
    ULONG PlanChannels;
    ULONG PlanPeriodBytes;
    ULONG PlanPeriods;
    ULONG PlanRingBytes;
    ULONG PlanMappedBytes;
    ULONGLONG PlanRingDeviceAddress;

    ULONG StreamState;          /* ACX_STREAM_STATE as last set         */
    ULONGLONG PacketsCompleted;
    ULONG PollTicks;
    ULONG PollOverruns;         /* poll found more than one period done */

    UCHAR CircuitCreated;
    UCHAR HardwareReady;
    UCHAR CaptureAvailable;     /* the data path may actually be armed  */
    UCHAR Stage;                /* NTASI_AOP_STAGE_*, flushed BEFORE the
                                 * access it names. Was Reserved0 in v1. */

    LONG LastError;             /* NTSTATUS as a signed 32-bit value    */
} NTASI_AOP_TELEMETRY_REPORT, *PNTASI_AOP_TELEMETRY_REPORT;

#define NTASI_AOP_IOCTL_COEFF_BYTES 480u

typedef struct _NTASI_AOP_PDM_PARAM_REPORT {
    ULONG Version;
    ULONG Size;

    UCHAR FromAcpi;             /* 1 = APDM buffer, 0 = compiled fallback */
    UCHAR Validated;            /* ntasi_aop_pdm_params_validate passed   */
    UCHAR ChannelCount;
    UCHAR Reserved0;

    ULONG BytesPerSample;
    ULONG ClockSource;
    ULONG PdmFrequency;
    ULONG PdmcFrequency;
    ULONG SlowClockSpeed;
    ULONG FastClockSpeed;
    ULONG ChannelPolaritySelect;
    ULONG ChannelPhaseSelect;
    ULONG FilterLengths;
    ULONG Ratio1;
    ULONG Ratio2;
    ULONG Ratio3;
    ULONG Latency;
    ULONG MicTurnOnTimeMs;
    ULONG MicSettleTimeMs;

    /* The count the platform supplied and the count filterLengths implies. */
    ULONG CoefficientCount;
    ULONG CoefficientCountFromFilterLengths;

    UCHAR Coefficients[NTASI_AOP_IOCTL_COEFF_BYTES];
} NTASI_AOP_PDM_PARAM_REPORT, *PNTASI_AOP_PDM_PARAM_REPORT;

/* V2 appends the board fields below; V1 consumers pass the V1 size and get
 * the V1 prefix (NTASI_AOP_T8152_STATUS_V1_SIZE). V3 appends render-stream
 * diagnostics; V2 consumers pass NTASI_AOP_T8152_STATUS_V2_SIZE. */
#define NTASI_AOP_T8152_STATUS_VERSION   3u
#define NTASI_AOP_T8152_STATUS_SIGNATURE 0x38353154u /* "T158" */

/* One ACX render stream as the DMA pump sees it (status V3 RenderDiag). */
typedef struct _NTASI_AOP_RENDER_DIAG {
    UCHAR     Present;           /* an ACX stream object exists */
    UCHAR     Running;           /* between EvtAcxStreamRun and Pause */
    UCHAR     ClientPacketValid; /* the OS has called SetRenderPacket */
    UCHAR     EosSeen;
    ULONG     RunCount;
    LONG      RunStatus;         /* NTSTATUS of the newest Run */
    ULONG     PacketCount;
    ULONG     PacketSize;
    ULONG     FrameBytes;
    ULONG     CurrentPacket;     /* advances with playback */
    ULONG     LastClientPacket;
    ULONG     SetPacketCalls;
    ULONG     SetPacketLast;
    LONG      SetPacketLastStatus;
    ULONG     LastFetchFrames;   /* frames the newest DMA period took */
    ULONGLONG FetchCalls;
    ULONGLONG FramesTransferred; /* the position the OS sees */
    ULONGLONG UnderrunFrames;    /* played as silence: packet not released */
    ULONGLONG DmaPeriods;        /* hardware TX periods completed */
} NTASI_AOP_RENDER_DIAG, *PNTASI_AOP_RENDER_DIAG;

typedef struct _NTASI_AOP_T8152_STATUS_REPORT {
    ULONG Version;
    ULONG Size;
    ULONG Signature;
    ULONG Stage;
    LONG  LastError;
    ULONG ResourceCount;

    /* Handoff & AOP bring-up */
    ULONG HandoffFlags;
    ULONG HandoffSpeakerId;
    ULONG RtkitVersion;
    ULONG SystemEpMask;
    ULONG AppEpMask;
    ULONG AudioEp;
    ULONG AudioChannel;
    UCHAR HandoffValid;
    UCHAR AopBooted;
    UCHAR SetupDone;
    UCHAR AudioServiceFound;
    UCHAR EpicSubVersion;
    UCHAR SvcAttachedMask; /* bit 0=hpai, 1=spkr, 2=cout, 3=cin */
    UCHAR CircuitsMask;    /* bit 0=hpai, 1=cout, 2=cin, 3=spkr */
    UCHAR Reserved0;

    /* CS42L84 Jack */
    ULONG JackChipId;
    UCHAR JackCodecReady;
    UCHAR JackTipState;
    UCHAR JackRingState;
    UCHAR JackHsType;
    UCHAR JackHeadphonePresent;
    UCHAR JackHeadsetMicPresent;
    UCHAR Reserved1[2];

    /* 6x SN012776 Speakers & AppleSpeakerSafetyCore */
    ULONG SpeakerAudibleReg;
    ULONG EffectiveDvcFloor;
    ULONG SupervisorTripMask;
    ULONG SupervisorTripSpeaker;
    ULONG SupervisorVerdict;
    ULONGLONG SenseBlocksSeen;
    UCHAR AmpsReady;
    UCHAR AmpsSdzHigh;
    UCHAR AmpsSenseArmed;
    UCHAR AmpsOutputActive;
    UCHAR SupervisorArmed;
    UCHAR SupervisorTripped;
    UCHAR SupervisorSenseProven;
    UCHAR Reserved2;
    UCHAR AmpDvcCurrent[6];
    UCHAR AmpDieTempRaw[6];
    UCHAR AmpLastFault[6];
    UCHAR Reserved3[2];

    /* DMA period counters */
    ULONGLONG HpaiPeriods;
    ULONGLONG SpkrPeriods;
    ULONGLONG SensePeriods;
    ULONGLONG CoutPeriods;
    ULONGLONG CinPeriods;
    ULONGLONG DmaTimerTicks;
    ULONG     WatchdogTicks;
    ULONG     BaseNsTxOwner;
    ULONG     BaseNsRxOwner;
    ULONG     PmgrBaseNsWord;

    /* ---- V2 ---- */
    ULONG     Board;              /* 0 = J804 (T8152), 1 = J813 (T8142) */
    ULONG     AmpCount;
    ULONGLONG AuraMediaCaps;      /* J813: J8MEDCAP x1 (bit 0 audio); high word set = no ack */
    ULONG     MboxStatus;         /* counted FIFO status / ASC v4 I2A>>16 | A2I&0xffff0000 */
    ULONG     SetupMboxStatus;
    ULONG     SetupApState;       /* setup-port AP power (0x20 = on) */
    ULONG     SetupEpCount;       /* J813: endpoints the setup EPMAP named */
    ULONG     SetupEpReadyMask;   /* bit k: SetupEps[k] got its rings */
    UCHAR     SetupEps[16];
    ULONG     McaRefCount;
    UCHAR     LeapUp;
    UCHAR     SpeakerOutputPermitted; /* J813: always 0 */
    UCHAR     Reserved4[2];
    ULONG     HandoffExtMagic;
    ULONG     HandoffDartMappedMask;  /* J813 Aura: bit n = stream n of {0, 1, 8, 11} */
    ULONG     HandoffDartProtect;
    ULONG     HandoffDartTcr[4];
    ULONG     HandoffDartTtbr[4];
    ULONGLONG HandoffLeapDva;
    ULONG     StreamDiag[8];

    /* ---- V3 ---- */
    NTASI_AOP_RENDER_DIAG RenderDiag[2]; /* 0 speakers, 1 headphones (both boards) */
} NTASI_AOP_T8152_STATUS_REPORT, *PNTASI_AOP_T8152_STATUS_REPORT;

#define NTASI_AOP_T8152_STATUS_V1_SIZE \
    ((ULONG)FIELD_OFFSET(NTASI_AOP_T8152_STATUS_REPORT, Board))
#define NTASI_AOP_T8152_STATUS_V2_SIZE \
    ((ULONG)FIELD_OFFSET(NTASI_AOP_T8152_STATUS_REPORT, RenderDiag))

/* ---- T8152 AOP Sensor Broker payloads (0x804..0x806) -------------------- */

#define NTASI_AOP_SENSOR_BROKER_VERSION  1u
#define NTASI_AOP_BROKER_DEVICE_NAME     L"\\Device\\AppleAopBroker"
#define NTASI_AOP_BROKER_MAX_SERVICES    32u
#define NTASI_AOP_BROKER_MAX_REPORTS     16u
#define NTASI_AOP_BROKER_REPORT_MAX_BYTES 160u
#define NTASI_AOP_BROKER_CAL_MAX_BYTES   128u
#define NTASI_AOP_BROKER_EPIC_BODY_MAX   320u
#define NTASI_AOP_BROKER_EPIC_EXTRA_MAX  128u
#define NTASI_AOP_BROKER_DM_MAX_BYTES    112u

typedef struct _NTASI_AOP_SENSOR_SVC_ENTRY {
    UCHAR Ep;
    UCHAR Reserved[3];
    ULONG Chan;
    char  Name[32];
} NTASI_AOP_SENSOR_SVC_ENTRY, *PNTASI_AOP_SENSOR_SVC_ENTRY;

typedef struct _NTASI_AOP_SENSOR_CAL_ENTRY {
    ULONG Len;
    UCHAR Data[NTASI_AOP_BROKER_CAL_MAX_BYTES];
} NTASI_AOP_SENSOR_CAL_ENTRY, *PNTASI_AOP_SENSOR_CAL_ENTRY;

typedef struct _NTASI_AOP_SENSOR_BROKER_INFO {
    ULONG     Version;
    ULONG     Size;
    UCHAR     Ready;
    UCHAR     EpicSubVersion;
    UCHAR     Reserved0[2];
    ULONG     ServiceCount;
    NTASI_AOP_SENSOR_SVC_ENTRY Services[NTASI_AOP_BROKER_MAX_SERVICES];
    ULONG     SensorCalMask; /* bits 0..2 accel, bits 3..5 gyro */
    ULONG     DmRingSize;    /* 0x4000 (16 KiB) */
    ULONGLONG DmRingDva;     /* SID0 DVA for devmotion6 fastpath ring */
    NTASI_AOP_SENSOR_CAL_ENTRY AccelCal[3];
    NTASI_AOP_SENSOR_CAL_ENTRY GyroCal[3];
} NTASI_AOP_SENSOR_BROKER_INFO, *PNTASI_AOP_SENSOR_BROKER_INFO;

typedef struct _NTASI_AOP_SENSOR_EPIC_REQ {
    UCHAR  Ep;
    UCHAR  Reserved0;
    unsigned short Subtype;
    ULONG  Chan;
    ULONG  RetLen;
    ULONG  BodyLen;
    UCHAR  Body[NTASI_AOP_BROKER_EPIC_BODY_MAX];
} NTASI_AOP_SENSOR_EPIC_REQ, *PNTASI_AOP_SENSOR_EPIC_REQ;

typedef struct _NTASI_AOP_SENSOR_EPIC_RESP {
    ULONG Retcode;
    ULONG ExtraLen;
    UCHAR Extra[NTASI_AOP_BROKER_EPIC_EXTRA_MAX];
} NTASI_AOP_SENSOR_EPIC_RESP, *PNTASI_AOP_SENSOR_EPIC_RESP;

typedef struct _NTASI_AOP_SENSOR_REPORT_ENTRY {
    UCHAR  Ep;
    UCHAR  Reserved0;
    unsigned short Subtype;
    ULONG  Chan;
    ULONG  Len;
    UCHAR  Data[NTASI_AOP_BROKER_REPORT_MAX_BYTES];
} NTASI_AOP_SENSOR_REPORT_ENTRY, *PNTASI_AOP_SENSOR_REPORT_ENTRY;

typedef struct _NTASI_AOP_SENSOR_POLL_OUT {
    ULONG     ReportCount;
    ULONG     DmValid;
    ULONGLONG DmTimestamp;
    ULONG     DmLen;
    ULONG     Reserved0;
    UCHAR     DmData[NTASI_AOP_BROKER_DM_MAX_BYTES];
    NTASI_AOP_SENSOR_REPORT_ENTRY Reports[NTASI_AOP_BROKER_MAX_REPORTS];
} NTASI_AOP_SENSOR_POLL_OUT, *PNTASI_AOP_SENSOR_POLL_OUT;

#endif /* NTASI_APPLE_AOP_IOCTL_H */
