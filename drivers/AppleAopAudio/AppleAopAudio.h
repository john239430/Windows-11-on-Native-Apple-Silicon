/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_AUDIO_H
#define NTASI_APPLE_AOP_AUDIO_H

/*
 * AppleAopAudio -- J316s (T6000) and J414s (T6020) PDM microphone array.
 *
 * KMDF driver for ACPI\NTAS0081 with an ACX (AudioCodec class extension)
 * CAPTURE circuit on top.  It brings up the AOP coprocessor, drives the EPIC
 * audio service that owns the PDM front end, and runs the AOP's own ADMAC
 * instance as a cyclic capture ring.
 *
 * ==========================================================================
 * CAPTURE ONLY.  There is no render path anywhere in this driver.
 * ==========================================================================
 * The circuit is created with AcxCircuitTypeCapture and one source pin.  There
 * is no ACX render circuit, no EvtAcxStreamSetRenderPacket handler, no TAS2764
 * code and no MCA code.  The speaker amplifiers are AppleMcaAudio's problem and
 * that driver deliberately cannot make sound either; nothing here can change
 * that, and nothing here should ever try.
 *
 * ==========================================================================
 * FIRST LIGHT DOES NOT DEPEND ON AN INTERRUPT
 * ==========================================================================
 * The AOP has mailbox, DART and ADMAC interrupt lines. This
 * driver connects none of them: the RTKit/AFK handshake is pumped by bounded
 * polling of the ASC mailbox, and the capture ring is advanced by a WDF timer
 * that reads the ADMAC residue.  That is the same posture AppleMcaAudio takes,
 * and it means a boot can produce evidence before any interrupt plumbing
 * exists.  See README.md for what an interrupt would buy.
 *
 * ==========================================================================
 * WHAT IS UNTESTED
 * ==========================================================================
 * ALL OF IT.  This driver has never run on the machine.  Every path below is
 * written to fail closed and to publish, through the telemetry IOCTL, the
 * register values that would let the next boot decide what actually happened.
 */

#include <ntddk.h>
#include <wdf.h>

/*
 * ACX 1.1.  The pinned WDK ships both the headers
 * (Include/10.0.26100.0/km/acx/km/1.1) and Lib/.../km/ARM64/acx/km/1.1/
 * acxstub.lib for ARM64, so this needs no out-of-tree dependency.  ACX is a
 * first for this repo -- every other audio note here reasoned about PortCls --
 * and the reason is that PortCls's COM-lite interfaces are painful from C
 * while ACX's are plain function calls and WDF object handles.  See README.md.
 */
#include <acx.h>

#include "AppleAopAudioCore.h"
#include "AppleAopAfkCore.h"
#include "AppleAopBootCore.h"
#include "AppleAopCaptureCore.h"
#include "AppleAopIoctl.h"

/*
 * Sibling cores compiled straight into this driver rather than depended on at
 * runtime, following the AppleMcaAudio/AppleI2cCore precedent:
 *   ../AppleRtkit/AppleAscCore.{c,h}   the ASC mailbox transport
 *   ../AppleRtkit/AppleRtkitCore.{c,h} the RTKit management-message codec
 *   ../AppleMcaAudio/AppleAdmacCore.{c,h} the ADMAC register model
 * None of them is modified by this driver.
 */
#include "../AppleRtkit/AppleAscCore.h"
#include "../AppleRtkit/AppleRtkitCore.h"
#include "../AppleMcaAudio/AppleAdmacCore.h"

/*
 * aop_dart is inspected, never programmed (see AppleAopHw.c).  Only the T8110
 * register offsets are taken from ../AppleDart; none of that driver's code is
 * compiled in, because its domain core is scoped to the wireless SID-1 handoff
 * and has nothing to say about this DART.
 */
#include "../AppleDart/AppleDartT8110DomainCore.h"

/* RTKit application endpoints start here; anything below is a system endpoint. */
#define NTASI_AOP_RTKIT_SYSTEM_ENDPOINT_LIMIT 0x20u

#define NTASI_AOP_POOL_TAG 'aPOA' /* "AOPa" */

/* How long the optional APDM read may take before it is treated as absent.
 * Bounded so a wedged ACPI path costs the microphone its coefficients, not the
 * whole device start. */
#define NTASI_AOP_ACPI_EVAL_TIMEOUT_SECONDS 5u

/*
 * _CRS memory window order for the T6000 and T6020 AOPA SSDTs.
 * The ASC mailbox is contained within window 0 at +0x8000.
 */
#define NTASI_AOP_RES_ASC      0u
#define NTASI_AOP_RES_SRAM     1u
#define NTASI_AOP_RES_DART     2u
#define NTASI_AOP_RES_ADMAC    3u
#define NTASI_AOP_RES_DART_AUX 4u /* T6000 auxiliary bank, reserved by _CRS */
#define NTASI_AOP_RES_REQUIRED 4u
#define NTASI_AOP_RES_MAX      5u

/* aop-mbox is ASC + 0x8000 on every SoC that has an ascwrap-v4 AOP. */
#define NTASI_AOP_MBOX_OFFSET 0x8000u

/* T8110 DART stream count we need to see before touching stream 10. */
#define NTASI_AOP_DART_MIN_STREAMS 11u

/*
 * Bounded polling.  Every wait in this driver is a count of 1 us stalls, never
 * an unbounded loop: a coprocessor that never answers must fail the start, not
 * hang the PnP thread.
 */
#define NTASI_AOP_MAILBOX_POLL_LIMIT   200000u /* 200 ms of 1 us stalls */
#define NTASI_AOP_HANDSHAKE_POLL_LIMIT 500000u /* 500 ms for AFK bring-up */
#define NTASI_AOP_CALL_POLL_LIMIT      200000u /* 200 ms per EPIC call */
#define NTASI_AOP_POLL_STALL_US        1u

/* Capture ring poll cadence.  A 10 ms period at 48 kHz wants ~2 ms ticks. */
#define NTASI_AOP_CAPTURE_POLL_MS 2u

/* The AFK endpoint window the AOP publishes (aop.rs AFK_ENDPOINT_START/COUNT). */
#define NTASI_AOP_AFK_EP_FIRST NTASI_AOP_AFK_ENDPOINT_START
#define NTASI_AOP_AFK_EP_COUNT NTASI_AOP_AFK_ENDPOINT_COUNT

/*
 * The shared AFK buffer the coprocessor asks for with GET_BUF.  It is capped so
 * a malformed doorbell cannot make the driver allocate arbitrarily; aop.rs
 * allocates exactly what the message asks for and the observed sizes are a few
 * KiB.
 */
#define NTASI_AOP_AFK_BUFFER_MAX (64u * 1024u)

/* Default capture geometry: 10 ms periods, four of them. */
#define NTASI_AOP_DEFAULT_PERIOD_BYTES 5760u /* 480 frames x 12 bytes */
#define NTASI_AOP_DEFAULT_PERIODS      4u

typedef struct _NTASI_AOP_SHARED_BUFFER {
    PVOID     Virtual;
    PHYSICAL_ADDRESS Physical;
    ULONGLONG DeviceAddress; /* what the coprocessor is told */
    ULONG     Length;
} NTASI_AOP_SHARED_BUFFER, *PNTASI_AOP_SHARED_BUFFER;

typedef struct _NTASI_AOP_AFK_ENDPOINT_STATE {
    struct ntasi_aop_afk_endpoint Core;
    NTASI_AOP_SHARED_BUFFER       Shared;
    BOOLEAN                       Present;
    BOOLEAN                       Running;
    ULONG                         TxWritePointer;
} NTASI_AOP_AFK_ENDPOINT_STATE, *PNTASI_AOP_AFK_ENDPOINT_STATE;

typedef struct _NTASI_AOP_T8152_STATE NTASI_AOP_T8152_STATE, *PNTASI_AOP_T8152_STATE;
typedef struct _NTASI_AOP_T6030_STATE NTASI_AOP_T6030_STATE, *PNTASI_AOP_T6030_STATE;

typedef struct _NTASI_AOP_ADAPTER {
    WDFDEVICE Device;
    BOOLEAN   IsT6000;
    BOOLEAN   IsT8152;
    PNTASI_AOP_T8152_STATE T8152;
    EX_RUNDOWN_REF T8152Rundown;
    BOOLEAN   T8152RundownActive;
    BOOLEAN   IsT6030;
    PNTASI_AOP_T6030_STATE T6030;

    PVOID  Mapped[NTASI_AOP_RES_MAX];
    ULONG  MappedLength[NTASI_AOP_RES_MAX];
    PVOID  Mailbox; /* Mapped[ASC] + NTASI_AOP_MBOX_OFFSET */
    ULONG  ResourceCount;

    struct ntasi_asc_transport Asc;
    BOOLEAN AscReady;

    /* Boot decision */
    enum ntasi_aop_boot_policy BootPolicy;
    struct ntasi_aop_boot_probe BootProbe;
    struct ntasi_aop_boot_plan  BootPlan;

    /* AFK / EPIC */
    NTASI_AOP_AFK_ENDPOINT_STATE Endpoints[NTASI_AOP_AFK_EP_COUNT];
    struct ntasi_aop_call_table  Calls;
    UCHAR   AudioEndpoint;
    ULONG   AudioChannel;
    BOOLEAN AudioServiceFound;
    BOOLEAN AudioAttached;
    BOOLEAN AudioConfigured;

    /* PDM parameters */
    struct ntasi_aop_pdm_params Pdm;
    BOOLEAN PdmFromAcpi;
    BOOLEAN PdmValidated;

    /* Capture */
    struct ntasi_aop_capture_plan Plan;
    NTASI_AOP_SHARED_BUFFER       Ring;
    BOOLEAN  CaptureAvailable;
    BOOLEAN  CaptureRunning;
    ULONGLONG Submitted;      /* running byte position modulo 2 * ring_bytes */
    ULONGLONG PacketsCompleted;
    ULONG     LastPeriodIndex;

    WDFTIMER    CaptureTimer;
    WDFSPINLOCK HwLock;
    WDFWAITLOCK TransportLock;

    /* ACX */
    ACXCIRCUIT Circuit;
    ACXPIN     CapturePin;
    ACXPIN     BridgePin;
    ACXSTREAM  Stream;
    ULONG      StreamPacketCount;
    ULONG      StreamPacketSize;

    BOOLEAN HardwareReady;
    BOOLEAN HibernateExit; /* the last D0 exit went into hibernation */
    NTASI_AOP_TELEMETRY_REPORT Telemetry;
} NTASI_AOP_ADAPTER, *PNTASI_AOP_ADAPTER;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NTASI_AOP_ADAPTER, AppleAopGetContext)

/* ---- AppleAopHw.c ------------------------------------------------------ */

ULONG    AppleAopRead32(PVOID Base, ULONG Offset);
VOID     AppleAopWrite32(PVOID Base, ULONG Offset, ULONG Value);

NTSTATUS AppleAopProbeBoot(PNTASI_AOP_ADAPTER Adapter);
NTSTATUS AppleAopBringUp(PNTASI_AOP_ADAPTER Adapter);
VOID     AppleAopTearDown(PNTASI_AOP_ADAPTER Adapter);
VOID     AppleAopResume(PNTASI_AOP_ADAPTER Adapter, BOOLEAN Hibernated);

NTSTATUS AppleAopReadPdmParams(PNTASI_AOP_ADAPTER Adapter);

NTSTATUS AppleAopDartInspect(PNTASI_AOP_ADAPTER Adapter);

NTSTATUS AppleAopCaptureConfigure(PNTASI_AOP_ADAPTER Adapter, ULONG PeriodBytes,
                                  ULONG Periods);
NTSTATUS AppleAopCaptureStart(PNTASI_AOP_ADAPTER Adapter);
VOID     AppleAopCaptureStop(PNTASI_AOP_ADAPTER Adapter);
VOID     AppleAopCaptureRelease(PNTASI_AOP_ADAPTER Adapter);
VOID     AppleAopCapturePoll(PNTASI_AOP_ADAPTER Adapter);
NTSTATUS AppleAopCapturePosition(PNTASI_AOP_ADAPTER Adapter, PULONG Position);

VOID     AppleAopRefreshVolatile(PNTASI_AOP_ADAPTER Adapter);

EVT_WDF_TIMER AppleAopEvtCaptureTimer;

/* ---- AppleAopAcx.c ----------------------------------------------------- */

NTSTATUS AppleAopAcxAddDevice(WDFDEVICE Device);
NTSTATUS AppleAopAcxCreateCircuit(PNTASI_AOP_ADAPTER Adapter);

EVT_ACX_CIRCUIT_CREATE_STREAM AppleAopEvtCircuitCreateStream;

/* ---- AppleAopAudio.c --------------------------------------------------- */

EVT_WDF_DRIVER_DEVICE_ADD       AppleAopEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleAopEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleAopEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY         AppleAopEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT          AppleAopEvtD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleAopEvtIoDeviceControl;

#endif /* NTASI_APPLE_AOP_AUDIO_H */
