/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef NTASI_APPLE_LID_ANGLE_H
#define NTASI_APPLE_LID_ANGLE_H

/*
 * AppleLidAngle -- J414s (M2 Pro / T6020) lid angle sensor.
 *
 * KMDF driver for ACPI\NTAS0082 that brings up the AOP coprocessor, binds the
 * EPIC service that announces itself as "las", and republishes its samples as
 * a Windows HID hinge-angle sensor through VHF.
 *
 * ==========================================================================
 * MUTUALLY EXCLUSIVE WITH AppleAopAudio
 * ==========================================================================
 * NTAS0081 (drivers/AppleAopAudio) and NTAS0082 describe THE SAME coprocessor,
 * the same ASC mailbox and the same SRAM aperture.  Exactly one of them may be
 * published per firmware build, for the same reason AppleSmc (NTAS0032) and
 * AppleSmcGpio (NTAS0052) are mutually exclusive: two drivers each running an
 * RTKit handshake against one mailbox will corrupt each other's message
 * sequence and neither will come up.
 *
 * This is a real limitation, not a design preference, and it is the single
 * largest thing standing between this driver and a machine that has both a
 * microphone and a lid angle sensor.  The fix is a shared AOP bus driver that
 * owns the coprocessor and enumerates one PDO per EPIC service -- which is
 * exactly what aop.rs is.  Writing it means changing AppleAopAudio, which this
 * driver deliberately does not do.  See README.md, "The AOP wants a bus driver".
 *
 * ==========================================================================
 * FIRST LIGHT DOES NOT DEPEND ON AN INTERRUPT
 * ==========================================================================
 * The AOP's AIC lines are 613-616 (mailbox), 628 (DART) and 631 (ADMAC); all
 * are below 1019, so they would be legal GSIVs under the GIC carrier with no
 * CSRT alias.  None is connected here.  The RTKit/AFK handshake is pumped by
 * bounded polling of the ASC mailbox, and the RX rings are drained by a WDF
 * timer.  This is the same posture AppleAopAudio and AppleMcaAudio take, and
 * it means a boot can produce evidence before any interrupt plumbing exists.
 *
 * A lid angle is not a latency-critical signal.  A 50 ms poll is imperceptible
 * for the thing this sensor is for, so unlike an audio ring there is no real
 * cost to paying for evidence with latency here.
 *
 * ==========================================================================
 * WHAT IS UNTESTED
 * ==========================================================================
 * ALL OF THE HARDWARE PATH.  Nothing in AppleLidAngleHw.c has ever executed.
 * The AOP has never been talked to from Windows on this machine at all -- see
 * drivers/AppleAopAudio/README.md, which reached the same boundary.  Every
 * path below fails closed and publishes, through the REG_BINARY start
 * telemetry, the register values that let the next boot decide what happened.
 */

#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>

/*
 * VHF (Virtual HID Framework) is this repository's only HID exposure
 * mechanism; there is no HIDCLASS miniport anywhere in the tree.  The INF
 * installs `vhf` as a lower filter, exactly as AppleMtpHid does.
 */
#include <vhf.h>

#include "AppleLidAngleCore.h"
#include "AppleLidAngleHidCore.h"
#include "AppleLidAngleIoctl.h"
#include "AppleLidAngleTelemetry.h"

/*
 * Sibling cores compiled straight into this driver rather than duplicated,
 * following the AppleMcaAudio/AppleI2cCore and AppleSmcGpio/AppleSmc
 * precedents.  NONE of them is modified by this driver:
 *
 *   ../AppleAopAudio/AppleAopAudioCore.{c,h}  EPIC header + service announce
 *   ../AppleAopAudio/AppleAopAfkCore.{c,h}    AOP-flavour AFK ring transport
 *   ../AppleAopAudio/AppleAopBootCore.{c,h}   bootargs walk + boot decision
 *   ../AppleRtkit/AppleAscCore.{c,h}          the ASC mailbox transport
 *   ../AppleRtkit/AppleRtkitCore.{c,h}        RTKit management-message codec
 *
 * The three AppleAopAudio cores are named for the driver they were written in,
 * not for audio: AppleAopAudioCore.c is the AOP's EPIC/FourCC codec and its
 * audio-specific builders are simply not called from here.
 */
#include "../AppleAopAudio/AppleAopAudioCore.h"
#include "../AppleAopAudio/AppleAopAfkCore.h"
#include "../AppleAopAudio/AppleAopBootCore.h"
#include "../AppleRtkit/AppleAscCore.h"
#include "../AppleRtkit/AppleRtkitCore.h"

/*
 * aop_dart is inspected, never programmed -- identical reasoning to
 * AppleAopAudio.  Only the T8110 register offsets are taken from ../AppleDart;
 * none of that driver's code is compiled in.
 */
#include "../AppleDart/AppleDartT8110DomainCore.h"
#include "../AppleDart/AppleDartRuntimeCore.h"
#include "../AppleDart/AppleDartMultiCore.h"

#define NTASI_LAS_POOL_TAG 'dLPA' /* "APLd" */

/* RTKit application endpoints start here; anything below is a system endpoint. */
#define NTASI_LAS_RTKIT_SYSTEM_ENDPOINT_LIMIT 0x20u

/*
 * _CRS memory windows, in this exact order.  The order is a contract with
 * integration/hardware/m2-pro/lid-angle/LIDA.asl; a short list means the SSDT
 * and the driver disagree and the driver refuses to start rather than guess.
 *
 * The ASC mailbox is NOT a separate window: /arm-io/aop-mbox is at 0x2a6408000,
 * which is ASC + 0x8000 and already inside window 0.
 */
#define NTASI_LAS_RES_ASC      0u /* 0x2a6400000 + 0x6c000  */
#define NTASI_LAS_RES_SRAM     1u /* 0x2a6c00000 + 0x250000 */
#define NTASI_LAS_RES_DART     2u /* 0x2a6808000 + 0x4000   */
#define NTASI_LAS_RES_REQUIRED 3u
#define NTASI_LAS_RES_MAX      3u

#define NTASI_LAS_MBOX_OFFSET 0x8000u

/*
 * Bounded polling.  Every wait is a count of 1 us stalls, never an unbounded
 * loop: a coprocessor that never answers must fail the bring-up, not hang the
 * PnP thread.
 */
#define NTASI_LAS_MAILBOX_POLL_LIMIT   200000u /* 200 ms */
#define NTASI_LAS_HANDSHAKE_POLL_LIMIT 500000u /* 500 ms for AFK bring-up */
#define NTASI_LAS_POLL_STALL_US        1u

/* RX drain cadence.  A lid angle does not need better than this. */
#define NTASI_LAS_POLL_INTERVAL_MS 50u

#define NTASI_LAS_AFK_EP_FIRST NTASI_AOP_AFK_ENDPOINT_START
#define NTASI_LAS_AFK_EP_COUNT NTASI_AOP_AFK_ENDPOINT_COUNT

/*
 * The shared AFK buffer the coprocessor asks for with GET_BUF.  Capped so a
 * malformed doorbell cannot make the driver allocate arbitrarily; aop.rs
 * allocates exactly what the message asks for and observed sizes are a few KiB.
 */
#define NTASI_LAS_AFK_BUFFER_MAX (64u * 1024u)

/* The largest EPIC payload this driver will assemble out of a ring entry. */
#define NTASI_LAS_EPIC_PAYLOAD_MAX 512u

/* How the shared AFK buffer reaches the coprocessor. */
typedef enum _NTASI_LAS_DATA_PATH {
    NtasiLasDataPathUnknown = 0,
    NtasiLasDataPathBypass = 1,             /* DVA == PA; the buffer is usable */
    NtasiLasDataPathBlockedTranslate = 2,   /* the DART is translating         */
    NtasiLasDataPathBlockedStreamOff = 3,   /* neither translate nor bypass    */
    NtasiLasDataPathBlockedParams = 4,      /* page size / stream count wrong  */
    NtasiLasDataPathBlockedNoDart = 5,      /* no DART window was published    */
    NtasiLasDataPathTranslate = 6,          /* driver-installed page tables;
                                             * DVA != PA, buffers are mapped   */
} NTASI_LAS_DATA_PATH;

typedef struct _NTASI_LAS_SHARED_BUFFER {
    PVOID            Virtual;       /* 16-KiB-aligned coprocessor-visible base  */
    PVOID            AllocBase;     /* original MmAllocateContiguous pointer    */
    ULONG            AllocLength;   /* original allocation length (for free)    */
    PHYSICAL_ADDRESS Physical;      /* physical of Virtual (16-KiB aligned)     */
    ULONGLONG        DeviceAddress; /* what the coprocessor is told (DVA or PA) */
    ULONG            Length;        /* payload length rounded to a DART page    */
} NTASI_LAS_SHARED_BUFFER, *PNTASI_LAS_SHARED_BUFFER;

typedef struct _NTASI_LAS_AFK_ENDPOINT_STATE {
    struct ntasi_aop_afk_endpoint Core;
    NTASI_LAS_SHARED_BUFFER       Shared;
    BOOLEAN                       Present;
    BOOLEAN                       Running;
} NTASI_LAS_AFK_ENDPOINT_STATE, *PNTASI_LAS_AFK_ENDPOINT_STATE;

typedef struct _NTASI_LAS_ADAPTER {
    WDFDEVICE Device;

    PVOID Mapped[NTASI_LAS_RES_MAX];
    ULONG MappedLength[NTASI_LAS_RES_MAX];
    PHYSICAL_ADDRESS MappedPhysical[NTASI_LAS_RES_MAX];
    PVOID Mailbox; /* Mapped[ASC] + NTASI_LAS_MBOX_OFFSET */
    ULONG ResourceCount;

    struct ntasi_asc_transport Asc;
    BOOLEAN AscReady;

    /* Boot decision */
    enum ntasi_aop_boot_policy  BootPolicy;
    BOOLEAN                     AopBringupEnabled; /* gate: cold-boot the shared AOP? default FALSE */
    struct ntasi_aop_boot_probe BootProbe;
    struct ntasi_aop_boot_plan  BootPlan;

    /* AFK / EPIC */
    NTASI_LAS_AFK_ENDPOINT_STATE Endpoints[NTASI_LAS_AFK_EP_COUNT];
    UCHAR   LasEndpoint;
    ULONG   LasChannel;
    BOOLEAN LasServiceFound;
    ULONG   ServicesAnnounced;
    ULONG   EndpointsPresent;
    ULONG   EndpointsStarted;

    NTASI_LAS_DATA_PATH DataPath;

    /*
     * AOP DART page table, installed by the driver when stream 0 is translating
     * but iBoot left the TTBR invalid (no table).  We own an L1 + one L2 window
     * and map every AFK buffer into it, handing the AOP the DVA -- the same
     * thing Linux's aop.rs gets from dma_alloc_coherent.
     */
    /*
     * A multi-L1-window domain, not a single 32-MiB aperture: the AFK buffers
     * live around DVA 0x0200_0000 (L1 index 1) but the firmware's nub/bootargs
     * region sits at a high DVA in a different L1 window, so both must be
     * described at once (see AppleDartMultiCore.h).
     */
    struct ntasi_dart_multi AopDart;
    BOOLEAN  AopDartInstalled;
    /* Every 16-KiB table this domain owns, for teardown: [0]=L1, [1..]=L2s. */
    PVOID    AopDartAlloc[1u + NTASI_DART_MULTI_MAX_WINDOWS];
    ULONG    AopDartAllocLen[1u + NTASI_DART_MULTI_MAX_WINDOWS];
    ULONG    AopDartAllocCount;
    uint32_t AopNubVa;   /* DIAG: firmware DVA the nub was mapped at (0=none) */

    /* The sensor itself */
    struct ntasi_las_sensor Sensor;

    /*
     * Every EPIC service name this coprocessor announced.  Collected purely as
     * evidence -- nothing in the driver's behaviour depends on it.
     */
    struct ntasi_las_name_table AnnouncedNames;

    /* VHF child */
    VHFHANDLE Vhf;
    LONG      VhfCreateStarted;
    WCHAR     VhfInstanceId[16];

    WDFTIMER    PollTimer;
    WDFWAITLOCK TransportLock;
    volatile LONG DisplayOff;
    PVOID       DisplayStateHandle;

    BOOLEAN HardwareReady;

    struct apple_lid_angle_start_telemetry_v1 StartTelemetry;
    struct apple_lid_angle_start_telemetry_v1 PublishedTelemetry;
} NTASI_LAS_ADAPTER, *PNTASI_LAS_ADAPTER;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NTASI_LAS_ADAPTER, AppleLidAngleGetContext)

#if defined(APPLE_LID_ANGLE_ENABLE_DIAGNOSTICS) && APPLE_LID_ANGLE_ENABLE_DIAGNOSTICS
#define LAS_LOG(_level, ...) \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, (_level), "AppleLidAngle: " __VA_ARGS__)
#else
#define LAS_LOG(_level, ...) \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, (_level), "AppleLidAngle: " __VA_ARGS__)
#endif

/* ---- AppleLidAngleHw.c -------------------------------------------------- */

ULONG    AppleLidAngleRead32(PVOID Base, ULONG Offset);
VOID     AppleLidAngleWrite32(PVOID Base, ULONG Offset, ULONG Value);

NTSTATUS AppleLidAngleProbeBoot(PNTASI_LAS_ADAPTER Adapter);
NTSTATUS AppleLidAngleDartInspect(PNTASI_LAS_ADAPTER Adapter);
NTSTATUS AppleLidAngleBringUp(PNTASI_LAS_ADAPTER Adapter);
VOID     AppleLidAngleTearDown(PNTASI_LAS_ADAPTER Adapter);
VOID     AppleLidAnglePoll(PNTASI_LAS_ADAPTER Adapter);

EVT_WDF_TIMER AppleLidAngleEvtPollTimer;

/* ---- AppleLidAngle.c ---------------------------------------------------- */

VOID AppleLidAngleStageReached(PNTASI_LAS_ADAPTER Adapter,
                               enum apple_lid_angle_stage Stage);
VOID AppleLidAnglePublishTelemetry(PNTASI_LAS_ADAPTER Adapter, BOOLEAN Force);

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleLidAngleEvtIoDeviceControl;

EVT_WDF_DRIVER_DEVICE_ADD       AppleLidAngleEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleLidAngleEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleLidAngleEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY         AppleLidAngleEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT          AppleLidAngleEvtD0Exit;

#endif /* NTASI_APPLE_LID_ANGLE_H */
