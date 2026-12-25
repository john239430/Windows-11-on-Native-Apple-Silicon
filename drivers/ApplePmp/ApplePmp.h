/* SPDX-License-Identifier: MIT */
#ifndef APPLE_PMP_H_
#define APPLE_PMP_H_

#include <ntddk.h>
#include <wdf.h>
#include <acpiioct.h>
#include <initguid.h>

#include "ApplePmpHandoff.h"
#include "ApplePmpIoctl.h"
#include "ApplePmpBootargs.h"
#include "ApplePmpDart.h"
#include "ApplePmpProtocol.h"
#include "ApplePmpReport.h"
#include "../AppleRtkit/AppleAscCore.h"
#include "../AppleRtkit/AppleRtkitRuntimeCore.h"

typedef struct _APPLE_PMP_MMIO {
    PVOID  Base;
    ULONG  Length;
    UINT64 Physical;
} APPLE_PMP_MMIO;

typedef struct _APPLE_PMP_DEVICE_CONTEXT {
    WDFDEVICE    Device;
    WDFTIMER     PollTimer;
    WDFWORKITEM  PollWorkItem;
    WDFWAITLOCK  Lock;

    /* Mapped UEFI 'PMPH' handoff buffer (copied into kernel pool after validation) */
    UINT64                   HandoffPhys;
    UINT32                   HandoffSize;
    PVOID                    HandoffCopy;
    AURA_PMP_HANDOFF_HEADER *Handoff;

    /* MMIO windows mapped from authenticated handoff */
    APPLE_PMP_MMIO Asc;
    APPLE_PMP_MMIO Mbox;
    APPLE_PMP_MMIO Sram;
    APPLE_PMP_MMIO Ptd;
    APPLE_PMP_MMIO DartMmio;

    /* Core subsystems */
    const struct apple_pmp_soc_profile *Profile;
    struct apple_pmp_dart               Dart;
    struct ntasi_asc_transport          AscTransport;
    struct ntasi_rtkit_runtime          Rtkit;
    struct apple_pmp_protocol           Proto;
    struct apple_pmp_report             Report;
    struct apple_pmp_bootargs_result    BootargsRes;

    /* Runtime state */
    PVOID         DisplayStateHandle;
    volatile LONG Stopping;
    volatile LONG DisplayOff;
    BOOLEAN Started;
    BOOLEAN Running;
    BOOLEAN Ready;
    BOOLEAN Crashed;
    BOOLEAN RetiredAtProbe;
    BOOLEAN Suspended;
    INT32   RtkitBootStatus;
    INT32   LastError;
    ULONG   TelemetryTickCount;
} APPLE_PMP_DEVICE_CONTEXT, *PAPPLE_PMP_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_PMP_DEVICE_CONTEXT, ApplePmpGetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ApplePmpEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ApplePmpEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ApplePmpEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY ApplePmpEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT ApplePmpEvtD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL ApplePmpEvtIoDeviceControl;
EVT_WDF_TIMER ApplePmpEvtPollTimer;
EVT_WDF_WORKITEM ApplePmpEvtPollWorkItem;

#endif /* APPLE_PMP_H_ */
