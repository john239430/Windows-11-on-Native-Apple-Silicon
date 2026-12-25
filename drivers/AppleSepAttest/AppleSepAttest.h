/* SPDX-License-Identifier: MIT */
#ifndef APPLE_SEP_ATTEST_H_
#define APPLE_SEP_ATTEST_H_

#include <ntddk.h>
#include <wdf.h>
#include <wdmsec.h>
#include <acpiioct.h>
#include <initguid.h>

#include "AppleSepAttestHandoff.h"
#include "AppleSepAttestIoctl.h"

#define SEP_ATTEST_POOL_TAG 'tSeA'

/* Physically contiguous 4 KiB-aligned EL1<->EL2 bounce buffer */
typedef struct _APPLE_SEP_ATTEST_BOUNCE {
    PVOID  AllocBase;
    SIZE_T AllocSize;
    PVOID  Va;
    UINT64 Pa;
    ULONG  Size;
} APPLE_SEP_ATTEST_BOUNCE;

typedef struct _APPLE_SEP_ATTEST_DEVICE_CONTEXT {
    WDFDEVICE   Device;
    WDFWAITLOCK Lock;

    /* Validated ACPI\AURASEC0 handoff copied into NonPagedPoolNx */
    UINT64                               HandoffPhys;
    UINT32                               HandoffSize;
    BOOLEAN                              HandoffValid;
    struct aura_windows_secboot_handoff *Handoff;

    /* Live EL2 OP_INFO snapshot */
    BOOLEAN HvcAvailable;
    UINT64  LiveFlags;
    UINT32  LiveMblSize;
    UINT32  LiveMblEvents;
    UINT64  LastInfoOut2;
    UINT64  LastInfoOut3;

    /* Reusable 4 KiB-aligned MmCached contiguous bounce buffers (serialized by Lock) */
    APPLE_SEP_ATTEST_BOUNCE ReqBuf;
    APPLE_SEP_ATTEST_BOUNCE PayloadBuf;

    /* Atomic shutdown guard (1 while stopped / exiting D0 / releasing HW) */
    volatile LONG Stopping;
} APPLE_SEP_ATTEST_DEVICE_CONTEXT, *PAPPLE_SEP_ATTEST_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_SEP_ATTEST_DEVICE_CONTEXT, AppleSepAttestGetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleSepAttestEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleSepAttestEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleSepAttestEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleSepAttestEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleSepAttestEvtD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleSepAttestEvtIoDeviceControl;

#endif /* APPLE_SEP_ATTEST_H_ */
