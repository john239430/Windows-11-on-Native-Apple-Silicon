/* SPDX-License-Identifier: MIT */
/*
 * Internal bridge between AppleBcmBluetooth.c (PCIe transport, HCI/SCO rings)
 * and AppleBcmBtHfpAcx.c (bthhfenum SCO-bypass DDI + ACX 1.1 audio circuits).
 */
#ifndef APPLE_BCM_BT_HFP_ACX_H
#define APPLE_BCM_BT_HFP_ACX_H

#include "AppleBcmBluetooth.h"
#include "AppleBcmBtHfpCore.h"

/* Driver & FDO ACX initialization (called from DriverEntry / EvtDeviceAdd). */
NTSTATUS AppleBcmBtHfpAcxDriverInit(_In_ WDFDRIVER Driver);
NTSTATUS AppleBcmBtHfpAcxDeviceInit(_In_ PWDFDEVICE_INIT DeviceInit);
NTSTATUS AppleBcmBtHfpAcxDeviceCreate(
    _In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context);

/* Transport lifecycle (called on D0 ready / D0Exit / ReleaseHardware / Cleanup). */
VOID AppleBcmBtHfpAcxStart(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context);
VOID AppleBcmBtHfpAcxSuspend(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context);
VOID AppleBcmBtHfpAcxStop(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context);
VOID AppleBcmBtHfpAcxCleanup(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context);
VOID AppleBcmBtHfpAcxPersistDiag(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context);

/* HCI & SCO ring callbacks (invoked by AppleBcmBluetooth.c OUTSIDE InterruptLock). */
VOID AppleBcmBtHfpAcxOnScoLinkEvent(
    _In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
    _In_ const APPLE_BCM_BT_SCO_LINK_STATE *Link,
    _In_ int EventKind);
VOID AppleBcmBtHfpAcxOnScoRx(
    _In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
    _In_reads_bytes_(Length) const UCHAR *Packet,
    _In_ ULONG Length);

/* Transport helpers implemented in AppleBcmBluetooth.c for AppleBcmBtHfpAcx.c. */
NTSTATUS AppleBcmBtEnqueueScoFrame(
    _In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
    _In_reads_bytes_(Length) const UCHAR *Data,
    _In_ ULONG Length);
VOID AppleBcmBtDrainRingsForSco(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context);
VOID AppleBcmBtClearScoLink(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context);
ULONG AppleBcmBtQueryScoTxRingState(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context);
ULONG AppleBcmBtQueryScoRxRingState(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context);
NTSTATUS AppleBcmBtEnsureScoRoutingHci(
    _In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context);

#endif /* APPLE_BCM_BT_HFP_ACX_H */
