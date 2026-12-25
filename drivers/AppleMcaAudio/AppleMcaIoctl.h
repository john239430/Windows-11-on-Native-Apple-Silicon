/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_MCA_IOCTL_H
#define NTASI_APPLE_MCA_IOCTL_H

/*
 * AppleMcaAudio private IOCTL surface.
 *
 * The whole point of this surface is evidence: it lets the hardware test order
 * in drivers/AppleMcaAudio/README.md be executed and recorded without making a
 * sound.  There is deliberately no IOCTL that unmutes an amplifier, connects
 * the pin path, or starts DMA.
 *
 * The render snapshot below is the one that closes bring-up phase 1.  It
 * returns the six-channel amplifier-slot data the driver would have sent, so
 * the mapping, the scaling and the channel order can be verified byte for byte
 * against a known input -- on a machine whose pin path is not connected and
 * whose amplifiers are muted.
 */

#ifndef CTL_CODE
#include <devioctl.h>
#endif

#define NTASI_MCA_DEVICE_TYPE 0x8A11u

/* Read the whole per-boot telemetry block (NTASI_MCA_TELEMETRY_REPORT). */
#define IOCTL_NTASI_MCA_GET_TELEMETRY                                                    \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Re-read the volatile per-amplifier registers (die temperature and latched
 * faults) and return a fresh telemetry block.  Read-only on the hardware side.
 */
#define IOCTL_NTASI_MCA_REFRESH_AMP_STATE                                                \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Report the safety posture: which gates are open, and what the clamp bounds
 * compiled into this binary are.  A verifier can compare these against the
 * values in drivers/AppleMcaAudio/README.md section 8 without trusting the INF.
 */
#define IOCTL_NTASI_MCA_GET_SAFETY_POSTURE                                               \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Report the state of the two capture paths: the SIO DART domain, the I/V sense
 * ring that arms the thermal supervisor, the CS42L84, and the ACX endpoint.
 * Read-only, like everything else here.
 */
#define IOCTL_NTASI_MCA_GET_CAPTURE_STATE                                                \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Arm a one-shot capture of the next mixed render period.  No input; the reply
 * is a NTASI_MCA_RENDER_SNAPSHOT whose Valid field is 0 until the refill has
 * filled it.  Arming does not start, stop or change anything on the hardware.
 */
#define IOCTL_NTASI_MCA_ARM_RENDER_SNAPSHOT                                              \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS)

/* Read the most recently captured render period. */
#define IOCTL_NTASI_MCA_GET_RENDER_SNAPSHOT                                              \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x805, METHOD_BUFFERED, FILE_READ_ACCESS)

/* ------------------------------------------- speakerguardd v2 interlock -- */

/*
 * speakerguardd v2 Windows kernel interlock surface (0x810..0x815).
 *
 * Mirrors Linux macaudio's "Speaker Protection" contract:
 *   - GET_INFO (read-only): live board/unit-id hash (never raw serial), amp
 *     gain/DVC/fault/temp readbacks, render stream demand, and lease state.
 *   - ACQUIRE: exclusive single-owner lock on this WDFFILEOBJECT; closing the
 *     handle withdraws ownership and mutes amplifiers immediately.
 *   - PROVISION_ATSP: supplies verified per-slot ATSP thermal parameters from
 *     the owner's compiled SGV2PRM parameter blob (no manual registry keys).
 *   - SET_CROSSOVER: declares whether the userspace sgv2 engine runs the Mac's
 *     voicing/crossover ahead of the amps (refused while granted).
 *   - RENEW_LEASE / RELEASE_LEASE: bounded monotonic lease (10..500 ms).
 *     Hardware output remains muted unless BOTH the lease requests audible
 *     output AND the device's SpeakerAudible registry opt-in is 1.
 */
#define IOCTL_NTASI_MCA_SGV2_GET_INFO                                                    \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x810, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_NTASI_MCA_SGV2_PROVISION_ATSP                                              \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x811, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_NTASI_MCA_SGV2_ACQUIRE                                                     \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x812, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_NTASI_MCA_SGV2_SET_CROSSOVER                                               \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x813, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_NTASI_MCA_SGV2_RENEW_LEASE                                                 \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x814, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_NTASI_MCA_SGV2_RELEASE_LEASE                                               \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x815, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/*
 * Register a verified non-ATSP protection profile (e.g. LSM2 or SPP3 running
 * in userspace sgv2_apo.dll on J813 AppleAopAudio) with the kernel interlock.
 * Binds Board, ParamsCrc, UnitKind, Channels, and SampleRate; refused while
 * a lease is active or amplifiers are unmuted.
 */
#define IOCTL_NTASI_MCA_SGV2_PROVISION_PROFILE                                           \
    CTL_CODE(NTASI_MCA_DEVICE_TYPE, 0x816, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define NTASI_MCA_SGV2_UNIT_ATSP          1u
#define NTASI_MCA_SGV2_UNIT_SPP3          2u
#define NTASI_MCA_SGV2_UNIT_LSM2          3u

#define NTASI_MCA_SGV2_VERSION            1u
#define NTASI_MCA_SGV2_MAX_AMPS           6u
#define NTASI_MCA_SGV2_BOARD_LEN          8u
#define NTASI_MCA_SGV2_UNIT_ID_LEN        32u

#define NTASI_MCA_SGV2_AMP_UNKNOWN        0u
#define NTASI_MCA_SGV2_AMP_SN012776       1u
#define NTASI_MCA_SGV2_AMP_TAS2770        2u

#define NTASI_MCA_SGV2_LEASE_FLAG_AUDIBLE (1u << 0)

#define NTASI_MCA_SGV2_DVC_MUTED_CDB      (-2147483647 - 1) /* INT32_MIN: locked/muted */

typedef struct _NTASI_MCA_SGV2_AMP_STATUS {
    ULONG Index;
    ULONG Probed;
    ULONG GainRaw;
    LONG  GainCentiDb;       /* e.g. +1600 (+16.0 dBV) on J313 TAS5770L */
    LONG  GainStepCentiDb;   /* 50 (0.5 dB/step) */
    ULONG DvcRaw;            /* 0xC8 (~-100 dB locked), 0x28 (-20.0 dB floor) */
    LONG  DvcCentiDb;        /* current DVC in cdB, or NTASI_MCA_SGV2_DVC_MUTED_CDB */
    LONG  DvcCeilingCentiDb; /* active operating ceiling in cdB (e.g. -2000) */
    LONG  DvcStepCentiDb;    /* 50 (0.5 dB/step) */
    ULONG LatchedFaultBits;  /* INT_LTCH0 raw bits */
    ULONG TempRaw;           /* raw die temp register */
    ULONG GroupOff;          /* 1 if shared reset/SDZ line dropped */
} NTASI_MCA_SGV2_AMP_STATUS, *PNTASI_MCA_SGV2_AMP_STATUS;

typedef struct _NTASI_MCA_SGV2_INFO {
    ULONG   Version;
    ULONG   Size;
    UCHAR   Board[NTASI_MCA_SGV2_BOARD_LEN];
    UCHAR   UnitIdSha256[NTASI_MCA_SGV2_UNIT_ID_LEN];
    ULONG   BoardValid;
    ULONG   UnitIdValid;
    ULONG   SpeakerId;
    ULONG   SpeakerIdValid;
    ULONG   AmpFamily;
    ULONG   AmpCount;
    ULONG   AmpProbeMask;
    ULONG   Channels;
    ULONG   SampleRate;
    ULONG   HardwareReady;
    ULONG   AmpsInitialised;
    ULONG   AmpsOutputActive;
    ULONG   RenderPortConnected;
    ULONG   RenderPermitted;
    ULONG   SpeakerAudibleOptIn;
    ULONG   StreamDemand;
    ULONG   OwnerConnected;
    ULONG   LeaseActive;
    ULONG   LeaseAudible;
    ULONG   LeaseLapsed;
    ULONG   LeaseRemainingMs;
    ULONG   CrossoverDeclared;
    ULONG   AtspProvisioned;
    ULONG   HardFaultLatched;
    ULONG   ProvisionedCrc;
    LONG    GrantedCeilingCdb;
    ULONG   DvcFloorRaw;
    ULONG   DvcLockedRaw;
    ULONG   AmpGainCeilingRaw;
    ULONG   Reserved0;
    ULONG64 RenewCount;
    ULONG64 ReleaseCount;
    ULONG64 LapseCount;
    ULONG64 RenderFramesWritten;
    ULONG   RenderAuthDenied;
    ULONG   RenderUnderruns;
    NTASI_MCA_SGV2_AMP_STATUS Amps[NTASI_MCA_SGV2_MAX_AMPS];
} NTASI_MCA_SGV2_INFO, *PNTASI_MCA_SGV2_INFO;

typedef struct _NTASI_MCA_SGV2_ATSP_SLOT {
    LONG VfsMv;
    LONG RdcMohm;
    LONG RthVcMdegPerW;
    LONG TauVcMs;
    LONG RthMgMdegPerW;
    LONG TauMgMs;
    LONG AmbientMdeg;
    LONG TempLimitMdeg;
    LONG HardHeadroomMdeg;
    LONG AttackMs;
    LONG ReleaseMs;
    LONG Reserved;
} NTASI_MCA_SGV2_ATSP_SLOT, *PNTASI_MCA_SGV2_ATSP_SLOT;

typedef struct _NTASI_MCA_SGV2_ATSP_PROVISION {
    ULONG Version;
    ULONG Size;
    UCHAR Board[NTASI_MCA_SGV2_BOARD_LEN];
    ULONG ParamsCrc;
    ULONG Channels;
    ULONG SampleRate;
    ULONG GainLinkAll;
    NTASI_MCA_SGV2_ATSP_SLOT Slots[2];
} NTASI_MCA_SGV2_ATSP_PROVISION, *PNTASI_MCA_SGV2_ATSP_PROVISION;

typedef struct _NTASI_MCA_SGV2_PROFILE_PROVISION {
    ULONG Version;
    ULONG Size;
    UCHAR Board[NTASI_MCA_SGV2_BOARD_LEN];
    ULONG ParamsCrc;
    ULONG UnitKind;
    ULONG Channels;
    ULONG SampleRate;
} NTASI_MCA_SGV2_PROFILE_PROVISION, *PNTASI_MCA_SGV2_PROFILE_PROVISION;

typedef struct _NTASI_MCA_SGV2_CROSSOVER_REQ {
    ULONG Version;
    ULONG Size;
    ULONG Declared;
    ULONG Reserved;
} NTASI_MCA_SGV2_CROSSOVER_REQ, *PNTASI_MCA_SGV2_CROSSOVER_REQ;

typedef struct _NTASI_MCA_SGV2_LEASE_REQ {
    ULONG Version;
    ULONG Size;
    ULONG LeaseMs;
    ULONG Flags;
    ULONG ParamsCrc;
    LONG  CeilingCentiDb;
} NTASI_MCA_SGV2_LEASE_REQ, *PNTASI_MCA_SGV2_LEASE_REQ;

typedef struct _NTASI_MCA_SGV2_LEASE_RESP {
    ULONG Version;
    ULONG Size;
    ULONG LeaseActive;
    ULONG LeaseAudible;
    ULONG LeaseRemainingMs;
    LONG  ActiveCeilingCentiDb;
} NTASI_MCA_SGV2_LEASE_RESP, *PNTASI_MCA_SGV2_LEASE_RESP;

#define NTASI_MCA_TELEMETRY_VERSION 1u
#define NTASI_MCA_AMP_COUNT 6u

typedef struct _NTASI_MCA_TELEMETRY_REPORT {
    ULONG Version;              /* NTASI_MCA_TELEMETRY_VERSION */
    ULONG Size;                 /* sizeof(NTASI_MCA_TELEMETRY_REPORT) */

    ULONG ClusterCount;
    ULONG AdmacImprint;
    ULONG AdmacTxSramSize;
    ULONG AdmacRxSramSize;

    ULONG PmgrBefore[10];
    ULONG PmgrAfter[10];
    ULONG PmgrFailedOffset;

    ULONG ClusterStatus[6];
    ULONG SyncgenStatus[6];
    ULONG NcoCtrl[6];

    ULONG AmpProbeMask;
    UCHAR AmpTemp[NTASI_MCA_AMP_COUNT];
    UCHAR AmpLatchedFault[NTASI_MCA_AMP_COUNT];
    UCHAR AmpDvcReadback[NTASI_MCA_AMP_COUNT];
    UCHAR AmpGainReadback[NTASI_MCA_AMP_COUNT];

    UCHAR ClkMuxWindowPresent;
    UCHAR RenderPermitted;
    UCHAR AmpsInitialised;
    UCHAR HardwareReady;

    LONG  LastError;            /* NTSTATUS as a signed 32-bit value */
} NTASI_MCA_TELEMETRY_REPORT, *PNTASI_MCA_TELEMETRY_REPORT;

typedef struct _NTASI_MCA_SAFETY_POSTURE {
    ULONG Version;
    ULONG Size;

    /* The compiled-in clamp bounds. */
    ULONG DvcFloor;             /* must be 40  (-20 dB) */
    ULONG DvcResting;           /* must be 200 (~-100 dB) */
    ULONG DvcChipMax;           /* 201 */
    ULONG AmpGainCeiling;       /* must be 15  (+18.5 dBV) */
    ULONG AmpGainChipMax;       /* 20 (+21.0 dBV) -- what we refuse to use */

    /* Which gates are open.  Render requires both to be 1. */
    UCHAR AcpiRenderOptIn;
    UCHAR RegistryRenderOptIn;
    UCHAR RenderPermitted;
    UCHAR ThermalProtectionPresent; /* 1 once the in-driver supervisor is armed */
} NTASI_MCA_SAFETY_POSTURE, *PNTASI_MCA_SAFETY_POSTURE;

/*
 * The capture report.  This is the evidence a single boot needs to answer, in
 * order: did the SSDT publish the capture windows; was the SIO DART takeable;
 * did the I/V sense ring run; did enough blocks arrive to arm the thermal
 * supervisor; did the CS42L84 answer; is there a microphone endpoint.
 */
#define NTASI_MCA_CAPTURE_VERSION 1u

typedef struct _NTASI_MCA_CAPTURE_REPORT {
    ULONG Version;
    ULONG Size;

    /* SIO DART, stream 2 (the audio ADMAC's IOMMU stream). */
    ULONG DartParams[4];        /* PARAMS1..4 as found */
    ULONG DartProtect;          /* bit 0 set == TCR/TTBR locked by firmware */
    ULONG DartTcrBefore;
    ULONG DartTtbrBefore;
    ULONG DartTcrAfter;
    ULONG DartTtbrAfter;
    LONG  DartStatus;           /* NTSTATUS */
    LONG  DmaStatus;            /* NTSTATUS: the contiguous arena */
    ULONG64 DmaArenaPhysical;
    ULONG   DmaArenaLength;

    /* I/V sense: MCA cluster 0 RXA, ADMAC channel 1, 12 x int16. */
    ULONG64 SenseIova;
    ULONG64 SensePeriodsDone;
    ULONG   SenseBlocksSubmitted;
    LONG    SenseStatus;

    /* Headset microphone: MCA cluster 2 RXB, ADMAC channel 11, 1 x int32. */
    ULONG64 MicIova;
    ULONG64 MicPeriodsDone;
    LONG    JackStatus;
    ULONG   JackDeviceId;       /* 0x42a84 when a CS42L84 answered on i2c2 */
    UCHAR   JackRevision;
    UCHAR   JackPlugStatus;     /* raw TSRS_PLUG_STATUS */
    UCHAR   JackHeadsetType;    /* 0 none, 1 headphone, 2 headset (mic present) */

    UCHAR   CaptureResourcesPresent;
    UCHAR   DartInstalled;
    UCHAR   SenseRunning;
    UCHAR   MicRunning;
    UCHAR   SafetyArmed;
    UCHAR   AcxCircuitCreated;
} NTASI_MCA_CAPTURE_REPORT, *PNTASI_MCA_CAPTURE_REPORT;

/* ---------------------------------------------------------- render evidence */

/*
 * One period of the six-channel data the driver mapped onto the amplifier
 * slots, exactly as it was written into the DMA ring.
 *
 * 512 frames is one DMA period, which is 10.67 ms at 48 kHz.  The whole
 * structure is a little over 12 KiB, which is small enough for METHOD_BUFFERED
 * and large enough to hold a complete period -- a partial one would leave the
 * verifier unable to tell a mapping bug from a capture that started mid-frame.
 *
 * Slot order is the amplifier order the live ADT pins:
 *
 *   0 left woofer 1   1 right woofer 1
 *   2 left tweeter    3 right tweeter
 *   4 left woofer 2   5 right woofer 2
 *
 * so a left-only stereo input must produce non-zero samples in slots 0, 2 and 4
 * and exact zeros in 1, 3 and 5.  That single check settles the channel order,
 * the mapping and the container packing at once.
 */
#define NTASI_MCA_RENDER_SNAPSHOT_VERSION 1u
#define NTASI_MCA_RENDER_SNAPSHOT_CHANNELS 6u
#define NTASI_MCA_RENDER_SNAPSHOT_FRAMES 480u

typedef struct _NTASI_MCA_RENDER_SNAPSHOT {
    ULONG Version;              /* NTASI_MCA_RENDER_SNAPSHOT_VERSION */
    ULONG Size;                 /* sizeof(NTASI_MCA_RENDER_SNAPSHOT) */

    /*
     * The compiled bring-up phase: 1 dry run, 2 audible.  A verifier that sees
     * anything other than 1 here is looking at a machine whose transmit SERDES
     * is connected to its amplifier pins.
     */
    ULONG Phase;
    ULONG PortConnected;        /* PORT_ENABLES_TX_DATA; 0 in phase 1 */
    ULONG AmpsOutputActive;     /* PWR_CTRL ACTIVE; 0 in phase 1 */

    ULONG Valid;                /* 0 until a period has been captured */
    ULONG FrameCount;           /* frames in Samples[]; 0 when !Valid */
    ULONG Channels;             /* always NTASI_MCA_RENDER_SNAPSHOT_CHANNELS */
    ULONG SampleRate;
    ULONG ValidBitsPerSample;   /* 24, left-justified in a 32-bit container */

    ULONG64 SequenceNumber;     /* which mixed period this was, from stream start */

    /* Running totals for the whole stream, so "nothing is arriving" and "the
     * mapping is wrong" are distinguishable without reading Samples[]. */
    ULONG64 FramesWritten;
    ULONG   Underruns;          /* refills that found no client data */
    ULONG   AuthDenied;         /* refills the thermal supervisor refused */

    /*
     * Per-slot peak and summed magnitude over the captured period.  Enough on
     * their own to see the left/right split without reading Samples[].
     *
     * Unsigned: these are magnitudes, and INT32_MIN's magnitude is 2^31, which
     * does not fit in a LONG.  A signed peak would report the loudest possible
     * sample as the quietest.
     */
    ULONG   ChannelPeak[NTASI_MCA_RENDER_SNAPSHOT_CHANNELS];
    ULONG64 ChannelEnergy[NTASI_MCA_RENDER_SNAPSHOT_CHANNELS];

    /* Interleaved, FrameCount frames of Channels samples. */
    LONG Samples[NTASI_MCA_RENDER_SNAPSHOT_FRAMES *
                 NTASI_MCA_RENDER_SNAPSHOT_CHANNELS];
} NTASI_MCA_RENDER_SNAPSHOT, *PNTASI_MCA_RENDER_SNAPSHOT;

#endif /* NTASI_APPLE_MCA_IOCTL_H */
