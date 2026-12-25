/* SPDX-License-Identifier: MIT */
#define CEN_FILE_ID 3
#include "CentauriWifi.h"
#include "../AppleWifiCommon/WifiCountryWin.h"

/* The WiFiCx owner is C++ and cannot use this macro (it expands to
 * `extern "C" extern const ...`, which clang rejects there), so the context
 * accessor it needs is exported from this C translation unit. */
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WIFI_DEVICE, WifiGet)
WIFI_DEVICE *WifiGetContext(WDFOBJECT Object) { return WifiGet(Object); }

/* NetAdapterCx packet queues for the WiFiCx station (CentauriWifiCx.cpp) over
 * the N1 WLAN datapath, plus administrator status, scan and disconnect IOCTLs.
 * Connects come only from WiFiCx and carry no key material. */

/* No radio interrupt reaches Windows, so the passive one-shot poll timer is the
 * datapath's only completion source. A high-resolution timer holds it at 1 ms;
 * a default KMDF timer rounds every request up to the 15.6 ms clock tick
 * (N1-17: 36 ms average LAN ping, 12-18 Mbps down, 6% RX dropped). */
#define WIFI_POLL_MS 1
#define WIFI_DISPLAY_OFF_POLL_MS 25
/* Data-timer defaults; WIFI_TUNE (WifiDataPollUs/IdleUs/HoldMs) overrides. */
#define WIFI_DATA_ACTIVE_US 250
#define WIFI_DATA_IDLE_US 1000
#define WIFI_DATA_HOLD_MS 20
/* Link-layer ceiling: 2 spatial streams, EHT 320 MHz MCS13 (5764.7 Mbit/s). */
#define WIFI_LINK_MAX_BPS 5764700000ULL
typedef struct _WIFI_QUEUE {
    WIFI_DEVICE *Device;
    BOOLEAN Receive, Cancelled;
    CEN_PACKET Packet;
    UCHAR Raw[CEN_MAX_PACKET];
} WIFI_QUEUE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WIFI_QUEUE, WifiQueueGet)
typedef struct _WIFI_ADAPTER { WIFI_DEVICE *Device; } WIFI_ADAPTER;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WIFI_ADAPTER, WifiAdapterGet)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD WifiAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE WifiPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE WifiRelease;
EVT_WDF_DEVICE_D0_ENTRY WifiEnter;
EVT_WDF_DEVICE_D0_EXIT WifiExit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL WifiIoctl;
EVT_WDF_TIMER WifiTimer;
EVT_WDF_TIMER WifiDataTimer;
static VOID WifiRecord(WDFDEVICE Device, PCUNICODE_STRING Name, ULONG *Values, ULONG Count);
static EVT_WDF_DEVICE_FILTER_RESOURCE_REQUIREMENTS WifiFilterResources;
static EVT_NET_ADAPTER_SET_RECEIVE_FILTER WifiSetReceiveFilter;
EVT_NET_ADAPTER_CREATE_TXQUEUE WifiCreateTx;
EVT_NET_ADAPTER_CREATE_RXQUEUE WifiCreateRx;
EVT_PACKET_QUEUE_ADVANCE WifiAdvanceTx;
EVT_PACKET_QUEUE_ADVANCE WifiAdvanceRx;
EVT_PACKET_QUEUE_CANCEL WifiCancel;
EVT_PACKET_QUEUE_START WifiQueueStart;
EVT_PACKET_QUEUE_STOP WifiQueueStop;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED WifiNotify;

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kWifiGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static NTSTATUS WifiDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context)
{
    WIFI_DEVICE *w = (WIFI_DEVICE *)Context;
    LONG off, prev;
    if (w == NULL || SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kWifiGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;
    off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    prev = InterlockedExchange(&w->DisplayOff, off);
    if (InterlockedCompareExchange(&w->Stopping, 0, 0) != 0 || w->Bus.Faulted)
        return STATUS_SUCCESS;
    if (off != 0) {
        InterlockedExchange(&w->DataTimerFast, 0);
        if (w->DataTimer) WdfTimerStop(w->DataTimer, FALSE);
        if (w->Timer && w->Ready)
            WdfTimerStart(w->Timer, WDF_REL_TIMEOUT_IN_MS(WIFI_DISPLAY_OFF_POLL_MS));
    } else if (prev != 0 && w->Ready) {
        if (w->Timer) WdfTimerStart(w->Timer, WDF_REL_TIMEOUT_IN_MS(WIFI_POLL_MS));
        if (w->DataTimer)
            WdfTimerStart(w->DataTimer, WDF_REL_TIMEOUT_IN_US(w->Tune.DataIdleUs));
    }
    return STATUS_SUCCESS;
}

VOID WifiDataLockAcquire(WIFI_DEVICE *W, PKIRQL Irql) { KeAcquireSpinLock(&W->DataLock, Irql); }
VOID WifiDataLockRelease(WIFI_DEVICE *W, KIRQL Irql) { KeReleaseSpinLock(&W->DataLock, Irql); }
static VOID WifiKickDataTimer(WIFI_DEVICE *W) {
    InterlockedExchange64(&W->LastDataActivity, (LONG64)CenNow());
    if (W->DataTimer && !InterlockedCompareExchange(&W->Stopping, 0, 0) && !W->Bus.Faulted &&
        InterlockedCompareExchange(&W->DisplayOff, 0, 0) == 0 &&
        InterlockedCompareExchange(&W->DataTimerFast, 1, 0) == 0)
        WdfTimerStart(W->DataTimer, WDF_REL_TIMEOUT_IN_US(W->Tune.DataPollUs));
}

/* The link speed reported to NetAdapterCx: the firmware's measured station
 * rates once WifiLinkStatsQuery has them, else the previous static estimate. */
static VOID WifiLinkSpeeds(const WIFI_DEVICE *W, ULONG64 *Tx, ULONG64 *Rx) {
    ULONG64 guess = W->Cx.Band ? 866700000ULL : 144400000ULL;
    *Tx = W->LinkStatsValid && W->LinkTxKbps ? (ULONG64)W->LinkTxKbps * 1000u : guess;
    *Rx = W->LinkStatsValid && W->LinkRxKbps ? (ULONG64)W->LinkRxKbps * 1000u : *Tx;
}
VOID WifiLink(WIFI_DEVICE *W, BOOLEAN Connected) {
    NET_ADAPTER_LINK_STATE state; NETADAPTER adapter;
    W->Connected = Connected;
    if (!Connected) { W->LinkStatsValid = FALSE; W->LinkTxKbps = W->LinkRxKbps = 0; }
    adapter = (NETADAPTER)InterlockedCompareExchangePointer((PVOID volatile *)&W->Adapter, NULL, NULL);
    if (!adapter) return;
    /* Once teardown has begun, the adapter may already be leaving WiFiCx and
     * NetAdapterCx: record the late call instead of touching the adapter. */
    if (InterlockedCompareExchange(&W->Stopping, 0, 0)) {
        InterlockedIncrement(&W->LateLinks); WifiStopNote(W, 0x60u | (Connected ? 1u : 0u));
        return;
    }
    if (Connected) {
        ULONG64 tx, rx;
        WifiLinkSpeeds(W, &tx, &rx);
        NET_ADAPTER_LINK_STATE_INIT(&state, tx,
            MediaConnectStateConnected, MediaDuplexStateFull,
            NetAdapterPauseFunctionTypeUnsupported,
            NetAdapterAutoNegotiationFlagNone);
        state.RxLinkSpeed = rx;
    }
    else NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&state);
    if (WifiCxGuard(W, 0x62u | (Connected ? 1u : 0u))) { InterlockedIncrement(&W->Suppressed); return; }
    NetAdapterSetLinkState(adapter, &state);
}
VOID WifiLinkRefresh(WIFI_DEVICE *W) {
    if (W->Connected) WifiLink(W, TRUE);
}

static VOID WifiWakeQueue(WIFI_DEVICE *W, BOOLEAN Receive) {
    KIRQL irql; NETPACKETQUEUE queue;
    volatile LONG *enabled = Receive ? &W->RxNotify : &W->TxNotify;
    KeAcquireSpinLock(&W->QueueLock, &irql);
    queue = Receive ? W->RxQueue : W->TxQueue;
    if (queue && InterlockedCompareExchange(enabled, 0, 1) == 1) WdfObjectReference(queue);
    else queue = NULL;
    KeReleaseSpinLock(&W->QueueLock, irql);
    if (queue) {
        if (Receive) NetRxQueueNotifyMoreReceivedPacketsAvailable(queue);
        else NetTxQueueNotifyMoreCompletedPacketsAvailable(queue);
        WdfObjectDereference(queue);
    }
}
static ULONG WifiAge(UINT64 Base, UINT64 Then) { return Then && Base >= Then ? (ULONG)(Base - Then) : MAXULONG; }
static ULONG WifiPair(CEN_DEVICE *C, ULONG A1, USHORT R1, ULONG A2, USHORT R2) {
    return (ULONG)CenRawIndex(C, A1, R1) | ((ULONG)CenRawIndex(C, A2, R2) << 16);
}
/* AppleCentauriWifiFaultV1 (ULONG[], once, at the first fault, from the passive
 * timer, or from WifiEnter when D0 entry faulted and the timer never starts): CWX1, fault site (file id << 16 | line), fault status, LastError, exec
 * and IPC at the fault, exec and IPC now, fault count; ms before the fault of the
 * connect event, TR25 open, link up, first TX, first TX done, first RX, last RX
 * (~0 = never); TX submitted/completed/failed, first TX status, RX completions,
 * delivered, dropped, bad, dropped at link up, exec at link up; index pairs
 * (low | high << 16): main head|TR0 tail, CR0 head|tail, CR207 head|tail,
 * TR12 tail|head, CR192 head|tail, TR25 tail|head, TR24 tail|head, CR1..4
 * head|tail; setup statuses 7, 6, 43, 52, 9; association events | connect
 * status << 16; Connected | Ready << 8 | DataReady << 16 | NormalTxOpened << 24;
 * event count; then up to 8 control events oldest first: command, status | size
 * << 16, age ms. No addresses, keys or payload bytes. */
static ULONG WifiFaultSnapshot(WIFI_DEVICE *W, ULONG *R) {
    CEN_DEVICE *C = &W->Bus; UINT64 t = C->FaultTime; ULONG n = 0, i, count, first, now = (ULONG)CenNow();
    R[n++] = 0x31585743u; R[n++] = C->FaultSite; R[n++] = (ULONG)C->FaultStatus; R[n++] = (ULONG)C->LastError;
    R[n++] = C->FaultExec; R[n++] = C->FaultIpc; R[n++] = CenRaw(C, C->ExecRegister); R[n++] = CenRaw(C, C->IpcRegister);
    R[n++] = C->FaultCount;
    R[n++] = WifiAge(t, W->ConnectEventTime); R[n++] = WifiAge(t, W->Tr25OpenTime); R[n++] = WifiAge(t, W->LinkUpTime);
    R[n++] = WifiAge(t, W->FirstTxTime); R[n++] = WifiAge(t, W->FirstTxDoneTime);
    R[n++] = WifiAge(t, W->FirstRxTime); R[n++] = WifiAge(t, W->LastRxTime);
    R[n++] = W->TxSubmitted; R[n++] = W->TxCompleted; R[n++] = W->TxFailed; R[n++] = W->FirstTxStatus;
    R[n++] = W->RxCompletions; R[n++] = W->RxDelivered; R[n++] = W->RxDropped; R[n++] = W->RxBad;
    R[n++] = W->SettleDropped; R[n++] = W->SettleExec;
    R[n++] = (ULONG)C->MainHead | ((ULONG)CenRawIndex(C, 1, 0) << 16);
    R[n++] = WifiPair(C, 0, 0, 2, 0); R[n++] = WifiPair(C, 0, 207, 2, 207); R[n++] = WifiPair(C, 1, 12, 3, 12);
    R[n++] = WifiPair(C, 0, 192, 2, 192); R[n++] = WifiPair(C, 1, 25, 3, 25); R[n++] = WifiPair(C, 1, 24, 3, 24);
    for (i = 1; i <= 4; ++i) R[n++] = WifiPair(C, 0, (USHORT)i, 2, (USHORT)i);
    R[n++] = (ULONG)W->PowerStatus; R[n++] = (ULONG)W->HostStatus; R[n++] = (ULONG)W->LifetimeStatus;
    R[n++] = (ULONG)W->ProfileStatus; R[n++] = (ULONG)W->CountryStatus;
    R[n++] = W->AssociationEvents | ((ULONG)W->ConnectStatus << 16);
    R[n++] = (ULONG)W->Connected | ((ULONG)W->Ready << 8) | ((ULONG)W->DataReady << 16) | ((ULONG)W->NormalTxOpened << 24);
    R[n++] = W->EventNext;
    count = W->EventNext < RTL_NUMBER_OF(W->Events) ? W->EventNext : (ULONG)RTL_NUMBER_OF(W->Events);
    first = W->EventNext - count;
    for (i = 0; i < count; ++i) {
        ULONG e = (first + i) % RTL_NUMBER_OF(W->Events);
        R[n++] = W->Events[e].Command; R[n++] = (ULONG)W->Events[e].Status | ((ULONG)W->Events[e].Size << 16);
        R[n++] = now - W->Events[e].Time;
    }
    return n;
}
/* AppleCentauriWifiFaultLateV1, about 1 s after the first fault: CWL1, ms since
 * the fault, exec and IPC now, CR207, TR12, CR192 and TR25 pairs, TR0 tail|CR0
 * head, RX completions, TX completed: did the firmware move after the fault? */
static ULONG WifiFaultLate(WIFI_DEVICE *W, ULONG *R) {
    CEN_DEVICE *C = &W->Bus; ULONG n = 0;
    R[n++] = 0x314c5743u; R[n++] = WifiAge(CenNow(), C->FaultTime);
    R[n++] = CenRaw(C, C->ExecRegister); R[n++] = CenRaw(C, C->IpcRegister);
    R[n++] = WifiPair(C, 0, 207, 2, 207); R[n++] = WifiPair(C, 1, 12, 3, 12);
    R[n++] = WifiPair(C, 0, 192, 2, 192); R[n++] = WifiPair(C, 1, 25, 3, 25);
    R[n++] = WifiPair(C, 1, 0, 0, 0); R[n++] = W->RxCompletions; R[n++] = W->TxCompleted;
    return n;
}
VOID WifiTimer(WDFTIMER Timer) {
    DECLARE_CONST_UNICODE_STRING(faultName, L"AppleCentauriWifiFaultV1");
    DECLARE_CONST_UNICODE_STRING(lateName, L"AppleCentauriWifiFaultLateV1");
    DECLARE_CONST_UNICODE_STRING(portName, L"AppleCentauriWifiPortV1");
    DECLARE_CONST_UNICODE_STRING(perfName, L"AppleCentauriWifiPerfV1");
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    WIFI_DEVICE *w = WifiGet(device);
    BOOLEAN fault, capture = FALSE, late = FALSE;
    ULONG record[72], count = 0, port[WIFI_PORT_RECORD], portCount = 0, perf[WIFI_PERF_RECORD], perfCount = 0;
    if (InterlockedCompareExchange(&w->Stopping, 0, 0)) return;
    WdfWaitLockAcquire(w->Bus.Lock, NULL);
    if (w->Bus.Running && !NT_SUCCESS(WifiPoll(w))) {
        w->Ready = FALSE; WifiLink(w, FALSE);
    }
    {
        UINT64 now = CenNow();
        if (now - w->TrafficWindow >= 500) {
            ULONG frames = w->TxSubmitted + w->RxDelivered;
            if (frames - w->TrafficSeen >= WIFI_BUSY_FRAMES) w->BusyTime = now;
            w->TrafficSeen = frames; w->TrafficWindow = now;
        }
    }
    /* Admin-armed one-shot test: fault the session exactly as a firmware abort
     * would be seen, so the whole recovery path runs on demand. */
    if (w->TestFaultAt && CenNow() >= w->TestFaultAt && !w->Bus.Faulted) {
        w->TestFaultAt = 0; w->TestFault = TRUE;
        (void)CenFault(&w->Bus, STATUS_DEVICE_HARDWARE_ERROR);
        w->Ready = FALSE; WifiLink(w, FALSE);
    }
    /* A faulted or failed session closes the gate; WifiCxTick then tells Windows. */
    if ((w->Bus.Faulted || !w->Ready) && (w->Port != CenPortClosed || w->Connected)) {
        if (w->Connected) WifiLink(w, FALSE);
        WifiPortClose(w);
    }
    /* Advance a Windows scan under the same lock that owns the scan engine. */
    WifiCxTick(w);
    fault = w->Bus.Faulted;
    if (fault && !w->FaultRecorded) { w->FaultRecorded = capture = TRUE; count = WifiFaultSnapshot(w, record); }
    else if (fault && !w->FaultLateRecorded) { w->FaultLateRecorded = late = TRUE; count = WifiFaultLate(w, record); }
    /* The gate closed in a drain (firmware disconnect or failing connect-complete). */
    if (w->PortDirty) portCount = WifiPortSnapshot(w, port);
    /* Data-path and link counters, every 10 s while connected. */
    if (w->Connected && !fault && CenNow() >= w->PerfRecordNext) {
        w->PerfRecordNext = CenNow() + 10000;
        perfCount = WifiPerfSnapshot(w, perf);
    }
    WdfWaitLockRelease(w->Bus.Lock);
    if (perfCount) WifiRecord(device, &perfName, perf, perfCount);
    if (capture) WifiRecord(device, &faultName, record, count);
    if (late) WifiRecord(device, &lateName, record, count);
    if (portCount) WifiRecord(device, &portName, port, portCount);
    /* With both fault snapshots recorded the session cannot continue: ask the
     * bus to reload the firmware (one request per start; the bus rate-limits).
     * Firmware memory may be recorded only if no key ever reached the device. */
    if (late && !w->RecoveryRequested) {
        w->RecoveryRequested = TRUE;
        CenRequestRecovery(&w->Bus, w->TestFault ? CEN_RECOVERY_TEST : CEN_RECOVERY_FAULT, !w->KeyEverInstalled);
    }
    WifiWakeQueue(w, FALSE); WifiWakeQueue(w, TRUE);
    /* After the first fault, poll once more 1 s later for the late snapshot.
     * While DisplayOff, keep the slow control/keepalive poll so Wi-Fi stays
     * associated while DataTimer remains paused until display-on. */
    if ((!fault || capture) && !InterlockedCompareExchange(&w->Stopping, 0, 0)) {
        ULONG pollMs = capture ? 1000u
            : (InterlockedCompareExchange(&w->DisplayOff, 0, 0) != 0 ? WIFI_DISPLAY_OFF_POLL_MS : WIFI_POLL_MS);
        WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(pollMs));
    }
}
/* High-resolution DISPATCH_LEVEL timer for low-latency RX/TX completion wakes
 * without system worker-thread scheduling jitter. Runs at WifiDataPollUs (250
 * us) while traffic is active and backs off to WifiDataIdleUs (1 ms) when idle. */
VOID WifiDataTimer(WDFTIMER Timer) {
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    WIFI_DEVICE *w = WifiGet(device);
    BOOLEAN txDone = FALSE, hasRx = FALSE, active;
    UINT64 now, last;
    if (InterlockedCompareExchange(&w->Stopping, 0, 0) || w->Bus.Faulted ||
        InterlockedCompareExchange(&w->DisplayOff, 0, 0) != 0) return;
    if (w->DataReady) {
        /* Deferred (coalesced) data doorbells are rung here at the latest. */
        if (w->DoorbellPending[0] || w->DoorbellPending[1]) {
            KIRQL irql;
            WifiDataLockAcquire(w, &irql);
            if (w->DataReady && !w->Bus.Faulted) WifiDataDoorbellFlush(w);
            WifiDataLockRelease(w, irql);
        }
        if (WifiDataHasTxDone(w)) txDone = WifiDataTxComplete(w);
        hasRx = WifiDataHasRx(w);
        if (txDone) WifiWakeQueue(w, FALSE);
        if (hasRx && !InterlockedCompareExchange(&w->RxHold, 0, 0) &&
            InterlockedCompareExchange(&w->RxActive, 0, 0))
            WifiWakeQueue(w, TRUE);
    }
    now = CenNow();
    if (txDone || hasRx) InterlockedExchange64(&w->LastDataActivity, (LONG64)now);
    last = (UINT64)InterlockedCompareExchange64(&w->LastDataActivity, 0, 0);
    active = txDone || hasRx || (last && now >= last && now - last < w->Tune.DataHoldMs);
    InterlockedExchange(&w->DataTimerFast, active ? 1 : 0);
    if (!InterlockedCompareExchange(&w->Stopping, 0, 0) && !w->Bus.Faulted &&
        InterlockedCompareExchange(&w->DisplayOff, 0, 0) == 0) {
        if (active)
            WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_US(w->Tune.DataPollUs));
        else
            WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_US(w->Tune.DataIdleUs));
    }
}

VOID WifiQueueStart(NETPACKETQUEUE Queue) {
    WIFI_QUEUE *q = WifiQueueGet(Queue); WIFI_DEVICE *w = q->Device; KIRQL irql;
    q->Cancelled = FALSE;
    KeAcquireSpinLock(&w->QueueLock, &irql);
    if (q->Receive) { w->RxQueue = Queue; InterlockedExchange(&w->RxActive, 1); }
    else { w->TxQueue = Queue; InterlockedExchange(&w->TxActive, 1); }
    InterlockedExchange(&w->DatapathDown, 0);
    KeReleaseSpinLock(&w->QueueLock, irql);
}
VOID WifiQueueStop(NETPACKETQUEUE Queue) {
    WIFI_QUEUE *q = WifiQueueGet(Queue); WIFI_DEVICE *w = q->Device; KIRQL irql;
    KeAcquireSpinLock(&w->QueueLock, &irql);
    if (q->Receive) { w->RxQueue = NULL; InterlockedExchange(&w->RxActive, 0); InterlockedExchange(&w->RxNotify, 0); }
    else { w->TxQueue = NULL; InterlockedExchange(&w->TxActive, 0); InterlockedExchange(&w->TxNotify, 0); }
    if (!w->RxQueue && !w->TxQueue) InterlockedExchange(&w->DatapathDown, 1);
    KeReleaseSpinLock(&w->QueueLock, irql);
    WifiStopMark(w, q->Receive ? 0x31 : 0x32); /* EvtPacketQueueStop runs at PASSIVE_LEVEL. */
}
VOID WifiNotify(NETPACKETQUEUE Queue, BOOLEAN Enabled) {
    WIFI_QUEUE *q = WifiQueueGet(Queue);
    InterlockedExchange(q->Receive ? &q->Device->RxNotify : &q->Device->TxNotify, Enabled);
    /* The passive poll is the interrupt source for this untested version.
     * Its next tick rechecks after arming and notifies at most once. */
}
VOID WifiCancel(NETPACKETQUEUE Queue) {
    WIFI_QUEUE *q = WifiQueueGet(Queue);
    const NET_RING_COLLECTION *rings = q->Receive ? NetRxQueueGetRingCollection(Queue) : NetTxQueueGetRingCollection(Queue);
    NET_RING *packets = NetRingCollectionGetPacketRing(rings);
    NET_RING *fragments = NetRingCollectionGetFragmentRing(rings);
    ULONG i;
    q->Cancelled = TRUE;
    for (i = packets->BeginIndex; i != packets->EndIndex; i = NetRingIncrementIndex(packets, i))
        NetRingGetPacketAtIndex(packets, i)->Ignore = 1;
    packets->BeginIndex = packets->NextIndex = packets->EndIndex;
    fragments->BeginIndex = fragments->NextIndex = fragments->EndIndex;
}
/* Native 802.11 (NdisMediumNative802_11) <-> 802.3 Ethernet framing bridge.
 * In WiFiCx, nwifi.sys (ms_medium_converter_top) sits directly above the
 * NetAdapterCx miniport and exchanges 802.11 Data frames + RFC 1042 LLC/SNAP
 * headers on NetRxQueue/NetTxQueue, while the N1 firmware data rings
 * (CR207/TR24/TR25) carry 802.3 Ethernet frames and handle HW CCMP crypto. */
static BOOLEAN WifiEthToDot11(const UCHAR *Eth, ULONG EthLen, const UCHAR Bssid[6],
                              USHORT Seq, UCHAR *Out, ULONG OutCap, ULONG *OutLen) {
    USHORT ethType;
    BOOLEAN snap;
    ULONG hdrLen, payLen, total;
    if (EthLen < 14) return FALSE;
    ethType = (USHORT)(((USHORT)Eth[12] << 8) | Eth[13]);
    snap = ethType >= 0x0600u;
    hdrLen = snap ? 32u : 24u;
    payLen = EthLen - 14u;
    total = hdrLen + payLen;
    if (total > OutCap) return FALSE;
    Out[0] = 0x08u; /* Version 0, Type Data (2), Subtype Data (0) */
    Out[1] = 0x02u; /* FromDS = 1, ToDS = 0, Protected = 0 (already decrypted by HW) */
    Out[2] = 0; Out[3] = 0;
    RtlCopyMemory(Out + 4, Eth + 0, 6);   /* Addr1 = DA */
    RtlCopyMemory(Out + 10, Bssid, 6);    /* Addr2 = BSSID */
    RtlCopyMemory(Out + 16, Eth + 6, 6);  /* Addr3 = SA */
    Out[22] = (UCHAR)((Seq & 0x0fu) << 4);
    Out[23] = (UCHAR)((Seq >> 4) & 0xffu);
    if (snap) {
        Out[24] = 0xAAu; Out[25] = 0xAAu; Out[26] = 0x03u;
        Out[27] = 0x00u; Out[28] = 0x00u;
        Out[29] = (ethType == 0x8137u || ethType == 0x80F3u) ? 0xF8u : 0x00u;
        Out[30] = Eth[12]; Out[31] = Eth[13];
    }
    if (payLen) RtlCopyMemory(Out + hdrLen, Eth + 14, payLen);
    *OutLen = total;
    return TRUE;
}
static BOOLEAN WifiDot11ToEth(const UCHAR *Dot11, ULONG Dot11Len,
                              UCHAR *Out, ULONG OutCap, ULONG *OutLen) {
    UCHAR subtype;
    BOOLEAN tods, fromds;
    ULONG hdrLen, payLen, total;
    const UCHAR *da, *sa, *pay;
    if (Dot11Len < 24) return FALSE;
    if ((Dot11[0] & 0x0fu) != 0x08u) return FALSE; /* Version 0, Type Data (2) */
    subtype = (UCHAR)((Dot11[0] >> 4) & 0x0fu);
    if (subtype & 0x04u) return FALSE; /* Null Data / CF-Ack / CF-Poll: no data body */
    tods = (Dot11[1] & 0x01u) != 0;
    fromds = (Dot11[1] & 0x02u) != 0;
    hdrLen = 24u;
    if (tods && fromds) hdrLen += 6u;
    if (subtype & 0x08u) {
        hdrLen += 2u; /* QoS Control */
        if (Dot11[1] & 0x80u) hdrLen += 4u; /* HT Control */
    }
    if (Dot11Len <= hdrLen) return FALSE;
    if (tods && !fromds) { da = Dot11 + 16; sa = Dot11 + 10; }
    else if (!tods && !fromds) { da = Dot11 + 4; sa = Dot11 + 10; }
    else if (!tods && fromds) { da = Dot11 + 4; sa = Dot11 + 16; }
    else { da = Dot11 + 16; sa = Dot11 + 24; }
    pay = Dot11 + hdrLen;
    payLen = Dot11Len - hdrLen;
    if (payLen >= 8 && pay[0] == 0xAAu && pay[1] == 0xAAu && pay[2] == 0x03u &&
        pay[3] == 0x00u && pay[4] == 0x00u && (pay[5] == 0x00u || pay[5] == 0xF8u)) {
        ULONG ethPayLen = payLen - 8u;
        total = 14u + ethPayLen;
        if (total > OutCap) return FALSE;
        RtlCopyMemory(Out + 0, da, 6);
        RtlCopyMemory(Out + 6, sa, 6);
        Out[12] = pay[6]; Out[13] = pay[7];
        if (ethPayLen) RtlCopyMemory(Out + 14, pay + 8, ethPayLen);
        *OutLen = total;
        return TRUE;
    }
    if (payLen > 1500u) return FALSE;
    total = 14u + payLen;
    if (total > OutCap) return FALSE;
    RtlCopyMemory(Out + 0, da, 6);
    RtlCopyMemory(Out + 6, sa, 6);
    Out[12] = (UCHAR)(payLen >> 8);
    Out[13] = (UCHAR)(payLen & 0xffu);
    RtlCopyMemory(Out + 14, pay, payLen);
    *OutLen = total;
    return TRUE;
}
VOID WifiAdvanceTx(NETPACKETQUEUE Queue) {
    WIFI_QUEUE *q = WifiQueueGet(Queue); WIFI_DEVICE *w = q->Device;
    const NET_RING_COLLECTION *rings = NetTxQueueGetRingCollection(Queue);
    NET_RING *packets = NetRingCollectionGetPacketRing(rings);
    NET_RING *fragments = NetRingCollectionGetFragmentRing(rings);
    ULONG index = packets->BeginIndex, fragmentEnd = fragments->BeginIndex;
    BOOLEAN pushed = FALSE, directPosted = FALSE;
    if (q->Cancelled) { WifiCancel(Queue); return; }
    /* Steady-state Open fast path: post 802.11->802.3 directly into TR25 under
     * DataLock in a single copy and ring doorbell 0x1030 immediately, avoiding
     * the intermediate FIFO copy and passive worker-thread wakeup latency. */
    if (index != packets->EndIndex && !InterlockedCompareExchange(&w->Stopping, 0, 0) &&
        InterlockedCompareExchange(&w->Port, 0, 0) == CenPortOpen &&
        w->NormalTxOpened && w->DataReady && !w->Bus.Faulted) {
        KIRQL irql;
        BOOLEAN txDoorbell = FALSE;
        WifiDataLockAcquire(w, &irql);
        if (w->Port == CenPortOpen && w->NormalTxOpened && w->DataReady &&
            !w->Stopping && !w->Bus.Faulted && w->Bus.Window.Va && w->Bus.Context.Va) {
            if (NT_SUCCESS(WifiDataTxCompleteLocked(w, &txDoorbell))) {
                USHORT post25 = CenIndex(&w->Bus, 3, 25), consumed25 = CenIndex(&w->Bus, 1, 25);
                if (post25 < WIFI_TX_SLOTS && consumed25 < WIFI_TX_SLOTS) {
                    while (index != packets->EndIndex) {
                        NET_PACKET *packet = NetRingGetPacketAtIndex(packets, index);
                        ULONG fi = packet->FragmentIndex, count = packet->FragmentCount, rawLen = 0, length = 0;
                        const UCHAR *src = q->Raw;
                        BOOLEAN valid = !packet->Ignore && count > 0;
                        if (valid && count == 1) {
                            NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fragments, fi);
                            NET_FRAGMENT_VIRTUAL_ADDRESS *va = NetExtensionGetFragmentVirtualAddress(&w->TxVa, fi);
                            if (!va || !va->VirtualAddress || f->Offset > f->Capacity ||
                                f->ValidLength > f->Capacity - f->Offset || f->ValidLength > sizeof(q->Raw))
                                valid = FALSE;
                            else {
                                src = (const UCHAR *)va->VirtualAddress + f->Offset;
                                rawLen = (ULONG)f->ValidLength;
                            }
                            fi = NetRingIncrementIndex(fragments, fi);
                        } else {
                            while (count--) {
                                NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fragments, fi);
                                NET_FRAGMENT_VIRTUAL_ADDRESS *va = NetExtensionGetFragmentVirtualAddress(&w->TxVa, fi);
                                if (!va || !va->VirtualAddress || f->Offset > f->Capacity ||
                                    f->ValidLength > f->Capacity - f->Offset || f->ValidLength > sizeof(q->Raw) - rawLen)
                                    valid = FALSE;
                                if (valid) {
                                    RtlCopyMemory(q->Raw + rawLen, (PUCHAR)va->VirtualAddress + f->Offset, (SIZE_T)f->ValidLength);
                                    rawLen += (ULONG)f->ValidLength;
                                }
                                fi = NetRingIncrementIndex(fragments, fi);
                            }
                        }
                        if (valid && rawLen >= 24) {
                            USHORT next = (USHORT)((post25 + 1u) % WIFI_TX_SLOTS);
                            /* Optional in-flight cap (Linux DATA_TX_INFLIGHT_MAX): the
                             * packet stays in the OS ring; a TX completion wakes the queue. */
                            if (w->Tune.TxInflightMax && w->TxSubmitted - w->TxCompleted >= w->Tune.TxInflightMax) {
                                ++w->TxCapped;
                                break;
                            }
                            if (w->TxBusy[post25] || next == consumed25) {
                                consumed25 = CenIndex(&w->Bus, 1, 25);
                                if (consumed25 >= WIFI_TX_SLOTS) {
                                    (VOID)CenFault(&w->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
                                    break;
                                }
                                if (w->TxBusy[post25] || next == consumed25) break;
                            }
                            {
                                ULONG offset = WIFI_TX_DATA + (ULONG)post25 * 2048u;
                                UCHAR *dst = w->Bus.Window.Va + offset;
                                if (WifiDot11ToEth(src, rawLen, dst, 2048u, &length) && length >= 14) {
                                    UCHAR *d = w->Bus.Window.Va + WIFI_TR25 + (ULONG)post25 * 32u;
                                    RtlZeroMemory(d, 32); CenPut32(d, 3u | (length << 8));
                                    CenPut64(d + 4, w->Bus.Window.DeviceAddress + offset);
                                    CenPut16(d + 12, (USHORT)(post25 + 1u));
                                    CenPut64(d + 16, (6ULL << 27) | (4ULL << 15)); CenPut64(d + 24, 2000000);
                                    w->TxBusy[post25] = TRUE; w->TxLength[post25] = (USHORT)length;
                                    if (!w->FirstTxTime) w->FirstTxTime = CenNow();
                                    ++w->TxSubmitted;
                                    if (WifiIsEapol(dst, length)) {
                                        InterlockedIncrement(&w->Gate.EapolTxAccepted);
                                        (void)InterlockedCompareExchange64(&w->Gate.FirstEapolTxAcceptTime, (LONG64)CenNow(), 0);
                                    }
                                    post25 = next; directPosted = TRUE;
                                } else packet->Ignore = 1;
                            }
                        } else packet->Ignore = 1;
                        fragmentEnd = fi; index = NetRingIncrementIndex(packets, index);
                    }
                    if (directPosted) { CenPublish(&w->Bus, 3, 25, post25); txDoorbell = TRUE; }
                } else (VOID)CenFault(&w->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
            }
            if (txDoorbell) WifiDataDoorbell(w, 0, FALSE);
            WifiDataLockRelease(w, irql);
            packets->BeginIndex = packets->NextIndex = index;
            fragments->BeginIndex = fragments->NextIndex = fragmentEnd;
            if (directPosted) WifiKickDataTimer(w);
            return;
        }
        WifiDataLockRelease(w, irql);
    }
    while (index != packets->EndIndex) {
        NET_PACKET *packet = NetRingGetPacketAtIndex(packets, index);
        ULONG fi = packet->FragmentIndex, count = packet->FragmentCount, rawLen = 0, length = 0;
        BOOLEAN valid = !packet->Ignore && count > 0;
        while (count--) {
            NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fragments, fi);
            NET_FRAGMENT_VIRTUAL_ADDRESS *va = NetExtensionGetFragmentVirtualAddress(&w->TxVa, fi);
            if (!va || !va->VirtualAddress || f->Offset > f->Capacity ||
                f->ValidLength > f->Capacity - f->Offset || f->ValidLength > sizeof(q->Raw) - rawLen) valid = FALSE;
            if (valid) {
                RtlCopyMemory(q->Raw + rawLen, (PUCHAR)va->VirtualAddress + f->Offset, (SIZE_T)f->ValidLength);
                rawLen += (ULONG)f->ValidLength;
            }
            fi = NetRingIncrementIndex(fragments, fi);
        }
        if (valid && rawLen >= 24 && !w->Stopping &&
            WifiDot11ToEth(q->Raw, rawLen, q->Packet.Bytes, 2048u, &length) && length >= 14) {
            /* Port gate: unauthorized (EapolOnly) takes EAPOL only; accepted
             * EAPOL goes out on TR24 at the next poll pass. */
            LONG port = InterlockedCompareExchange(&w->Port, 0, 0);
            BOOLEAN eapol = WifiIsEapol(q->Packet.Bytes, length);
            if (port == CenPortOpen || (port == CenPortEapolOnly && eapol)) {
                if (!CenFifoPush(&w->Tx, q->Packet.Bytes, length)) break;
                pushed = TRUE;
                if (eapol) {
                    InterlockedIncrement(&w->Gate.EapolTxAccepted);
                    (void)InterlockedCompareExchange64(&w->Gate.FirstEapolTxAcceptTime, (LONG64)CenNow(), 0);
                }
            } else {
                packet->Ignore = 1;
                if (port == CenPortEapolOnly) InterlockedIncrement(&w->Gate.GateTxDropped);
            }
        } else packet->Ignore = 1;
        /* Ownership transfers after copying into bounded driver storage.
         * Firmware completion statistics are recorded separately. */
        fragmentEnd = fi; index = NetRingIncrementIndex(packets, index);
    }
    packets->BeginIndex = packets->NextIndex = index;
    fragments->BeginIndex = fragments->NextIndex = fragmentEnd;
    /* Post new frames now rather than at the next tick. KMDF clears a passive
     * timer's queued state before its callback runs, so a kick during a poll
     * queues at most one more pass; Bus.Lock serializes the passes, and a pass
     * after WifiExit/WifiRelease returns at its Stopping check. */
    if (pushed && !InterlockedCompareExchange(&w->Stopping, 0, 0))
        WdfTimerStart(w->Timer, WDF_REL_TIMEOUT_IN_US(1));
}
VOID WifiAdvanceRx(NETPACKETQUEUE Queue) {
    WIFI_QUEUE *q = WifiQueueGet(Queue); WIFI_DEVICE *w = q->Device;
    const NET_RING_COLLECTION *rings = NetRxQueueGetRingCollection(Queue);
    NET_RING *packets = NetRingCollectionGetPacketRing(rings);
    NET_RING *fragments = NetRingCollectionGetFragmentRing(rings);
    ULONG pi = packets->BeginIndex, fi = fragments->BeginIndex, directProcessed = 0;
    if (q->Cancelled) { WifiCancel(Queue); return; }
    /* Nothing reaches Windows between association and the association result
     * indication; queued frames (message 1) wait in the FIFO. */
    if (InterlockedCompareExchange(&w->RxHold, 0, 0)) return;
    while (pi != packets->EndIndex && fi != fragments->EndIndex && CenFifoPeek(&w->Rx, &q->Packet)) {
        NET_PACKET *p = NetRingGetPacketAtIndex(packets, pi);
        NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fragments, fi);
        NET_FRAGMENT_VIRTUAL_ADDRESS *va = NetExtensionGetFragmentVirtualAddress(&w->RxVa, fi);
        ULONG outLen = 0;
        USHORT seq = (USHORT)InterlockedIncrement(&w->RxSeq);
        RtlZeroMemory(p, sizeof(*p));
        p->FragmentIndex = fi; p->FragmentCount = 1;
        if (!va || !va->VirtualAddress ||
            !WifiEthToDot11(q->Packet.Bytes, q->Packet.Length, w->JoinBssid, seq,
                            (PUCHAR)va->VirtualAddress, (ULONG)f->Capacity, &outLen)) {
            p->Ignore = 1; f->ValidLength = 0;
            InterlockedIncrement((volatile LONG *)&w->RxDropped);
        } else {
            f->Offset = 0; f->ValidLength = outLen;
            p->Layout.Layer2Type = NetPacketLayer2TypeIeee80211;
            p->Layout.Layer2HeaderLength = 24;
            InterlockedIncrement((volatile LONG *)&w->RxDelivered);
        }
        CenFifoPop(&w->Rx); pi = NetRingIncrementIndex(packets, pi); fi = NetRingIncrementIndex(fragments, fi);
    }
    /* Steady-state Open fast path: drain CR207 directly into NetRxQueue in a
     * single copy (bypassing the 64-slot software FIFO) and repost TR12 slots. */
    if (pi != packets->EndIndex && fi != fragments->EndIndex &&
        w->DataReady && !InterlockedCompareExchange(&w->Stopping, 0, 0) &&
        !w->Bus.Faulted && InterlockedCompareExchange(&w->Port, 0, 0) == CenPortOpen) {
        KIRQL irql;
        WifiDataLockAcquire(w, &irql);
        if (w->DataReady && !w->Stopping && !w->Bus.Faulted && w->Port == CenPortOpen &&
            !w->RxHold && w->Bus.Window.Va && w->Bus.Context.Va) {
            USHORT head = CenIndex(&w->Bus, 0, 207), tail = CenIndex(&w->Bus, 2, 207);
            USHORT post = CenIndex(&w->Bus, 3, 12), consumed = CenIndex(&w->Bus, 1, 12);
            if (head < WIFI_RX_SLOTS && tail < WIFI_RX_SLOTS && post < WIFI_RX_SLOTS && consumed < WIFI_RX_SLOTS) {
                ULONG budget = WIFI_RX_SLOTS - 1u;
                while (pi != packets->EndIndex && fi != fragments->EndIndex && tail != head && budget--) {
                    UCHAR *d = w->Bus.Window.Va + WIFI_CR207 + (ULONG)tail * 32u;
                    USHORT cookie = CenGet16(d + 4), length = CenGet16(d + 6);
                    USHORT next = (USHORT)((post + 1u) % WIFI_RX_SLOTS);
                    ULONG footer = CenGet32(d + 12), padding = (footer >> 12) & 15u, offset = 0, size = 0;
                    UCHAR *packet;
                    if ((CenGet32(d) >> 16) != 12 || !cookie || cookie >= WIFI_RX_SLOTS ||
                        length > 4096 || CenGet32(d + 8)) {
                        InterlockedIncrement((volatile LONG *)&w->RxDropped); ++w->RxBad;
                        /* Without RxBadSkip one malformed completion stalls CR207 for
                         * good. Linux reposts a known buffer and moves past it. */
                        if (!w->Tune.RxBadSkip) break;
                        if ((CenGet32(d) >> 16) == 12 && cookie && cookie < WIFI_RX_SLOTS) {
                            if (next == consumed) {
                                consumed = CenIndex(&w->Bus, 1, 12);
                                if (consumed >= WIFI_RX_SLOTS) { (VOID)CenFault(&w->Bus, STATUS_DEVICE_PROTOCOL_ERROR); break; }
                                if (next == consumed) break;
                            }
                            WifiDataPostRxSlot(w, post, cookie); post = next;
                        }
                        ++w->RxBadSkipped; tail = (USHORT)((tail + 1u) % WIFI_RX_SLOTS); ++directProcessed;
                        continue;
                    }
                    if (next == consumed) {
                        consumed = CenIndex(&w->Bus, 1, 12);
                        if (consumed >= WIFI_RX_SLOTS) {
                            (VOID)CenFault(&w->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
                            break;
                        }
                        if (next == consumed) break;
                    }
                    if (!w->RxCompletions++) w->FirstRxTime = CenNow();
                    w->LastRxTime = CenNow();
                    packet = w->Bus.Window.Va + WIFI_RX_DATA + (ULONG)(cookie - 1u) * 4096u;
                    if (length >= padding + 14u) {
                        BOOLEAN located = WifiRxLocate(w, packet, length, footer, &offset, &size);
                        BOOLEAN eapol = located ? WifiIsEapol(packet + offset, size)
                                                : WifiIsEapol(packet + padding, length - padding);
                        if (!located) {
                            /* Footer bit 24 with WifiRxExtendedPrefix=0, or a prefix
                             * offset outside the buffer: dropped with a reason. */
                            if (footer & (1u << 24)) { if (eapol) ++w->Gate.EapolRxFooter; else ++w->Gate.OtherRxFooter; }
                            InterlockedIncrement((volatile LONG *)&w->RxDropped);
                        } else {
                            NET_PACKET *p = NetRingGetPacketAtIndex(packets, pi);
                            NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fragments, fi);
                            NET_FRAGMENT_VIRTUAL_ADDRESS *va = NetExtensionGetFragmentVirtualAddress(&w->RxVa, fi);
                            ULONG outLen = 0;
                            USHORT seq = (USHORT)InterlockedIncrement(&w->RxSeq);
                            if (footer & (1u << 24)) ++w->RxPrefixFrames;
                            RtlZeroMemory(p, sizeof(*p));
                            p->FragmentIndex = fi; p->FragmentCount = 1;
                            if (!va || !va->VirtualAddress ||
                                !WifiEthToDot11(packet + offset, size, w->JoinBssid, seq,
                                                (PUCHAR)va->VirtualAddress, (ULONG)f->Capacity, &outLen)) {
                                p->Ignore = 1; f->ValidLength = 0;
                                InterlockedIncrement((volatile LONG *)&w->RxDropped);
                            } else {
                                f->Offset = 0; f->ValidLength = outLen;
                                p->Layout.Layer2Type = NetPacketLayer2TypeIeee80211;
                                p->Layout.Layer2HeaderLength = 24;
                                InterlockedIncrement((volatile LONG *)&w->RxDelivered);
                                if (eapol) {
                                    if (!w->Gate.EapolRx++) w->Gate.FirstEapolRxTime = CenNow();
                                    w->Gate.EapolRxLength = size;
                                }
                            }
                            pi = NetRingIncrementIndex(packets, pi);
                            fi = NetRingIncrementIndex(fragments, fi);
                        }
                    } else InterlockedIncrement((volatile LONG *)&w->RxDropped);
                    WifiDataPostRxSlot(w, post, cookie);
                    post = next; tail = (USHORT)((tail + 1u) % WIFI_RX_SLOTS); ++directProcessed;
                }
                if (directProcessed) {
                    CenPublish(&w->Bus, 2, 207, tail); CenPublish(&w->Bus, 3, 12, post);
                    WifiDataDoorbell(w, 1, FALSE);
                }
            } else (VOID)CenFault(&w->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
        }
        WifiDataLockRelease(w, irql);
        if (directProcessed) WifiKickDataTimer(w);
    }
    /* Bounce buffers are already complete; both indices move together. The
     * OS receives ownership through BeginIndex, not merely NextIndex. */
    packets->NextIndex = packets->BeginIndex = pi;
    fragments->NextIndex = fragments->BeginIndex = fi;
}
static NTSTATUS WifiCreateQueue(WIFI_DEVICE *W, PVOID Init, BOOLEAN Receive) {
    WDF_OBJECT_ATTRIBUTES attributes; NET_PACKET_QUEUE_CONFIG config;
    NET_EXTENSION_QUERY query; NETPACKETQUEUE queue; NTSTATUS status;
    NET_PACKET_QUEUE_CONFIG_INIT(&config, Receive ? WifiAdvanceRx : WifiAdvanceTx, WifiNotify, WifiCancel);
    config.EvtStart = WifiQueueStart; config.EvtStop = WifiQueueStop;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WIFI_QUEUE);
    status = Receive ? NetRxQueueCreate((NETRXQUEUE_INIT *)Init, &attributes, &config, &queue) :
        NetTxQueueCreate((NETTXQUEUE_INIT *)Init, &attributes, &config, &queue);
    if (!NT_SUCCESS(status)) return status;
    WifiQueueGet(queue)->Device = W; WifiQueueGet(queue)->Receive = Receive;
    NET_EXTENSION_QUERY_INIT(&query, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
    if (Receive) NetRxQueueGetExtension(queue, &query, &W->RxVa);
    else NetTxQueueGetExtension(queue, &query, &W->TxVa);
    return STATUS_SUCCESS;
}
NTSTATUS WifiCreateTx(NETADAPTER Adapter, NETTXQUEUE_INIT *Init) {
    return WifiCreateQueue(WifiAdapterGet(Adapter)->Device, Init, FALSE);
}
NTSTATUS WifiCreateRx(NETADAPTER Adapter, NETRXQUEUE_INIT *Init) {
    return WifiCreateQueue(WifiAdapterGet(Adapter)->Device, Init, TRUE);
}

/* AppleCentauriWifiConnectV2, after every WiFiCx connect attempt (filled under
 * Bus.Lock by WifiConnectSnapshot, written after it is released), ULONG[17]:
 *  0 CWC2
 *  1 final status (NTSTATUS)
 *  2 reply status to connect command 131072 (~0 = no reply)
 *  3 association events since the command
 *  4-7 first four association event statuses (~0 = none)
 *  8 connect-complete (0x80000000) seen (0/1)
 *  9 connect-complete status (~0 = not seen)
 * 10 disconnect events (0x80000003/4) since the command
 * 11 ms from command to association (~0 = not associated)
 * 12 last TR25 open status (~0 = never attempted this start)
 * 13 ms from this association to the TR25 open (~0 = not opened after it)
 * 14 gate state after the attempt (CEN_WIFI_PORT)
 * 15 country resend status after association (~0 = not sent)
 * 16 Faulted
 * Counts, statuses and times only. */
ULONG WifiConnectSnapshot(WIFI_DEVICE *W, ULONG *R) {
    WIFI_JOIN_DIAG *j = &W->Join; ULONG n = 0, i, assoc = W->AssociationEvents - j->AssocBase;
    R[n++] = 0x32435743u; R[n++] = (ULONG)j->Status; R[n++] = j->ReplyStatus; R[n++] = assoc;
    for (i = 0; i < RTL_NUMBER_OF(j->AssocStatus); ++i) R[n++] = i < assoc ? j->AssocStatus[i] : MAXULONG;
    R[n++] = W->ConnectDone; R[n++] = W->ConnectDone ? W->ConnectStatus : MAXULONG;
    R[n++] = W->DisconnectEvents - j->DisconnectBase;
    R[n++] = j->AssocTime ? (ULONG)(j->AssocTime - j->CommandTime) : MAXULONG;
    R[n++] = W->Tr25Tried ? (ULONG)W->Tr25Status : MAXULONG;
    R[n++] = j->AssocTime && W->Tr25OpenTime >= j->AssocTime ? (ULONG)(W->Tr25OpenTime - j->AssocTime) : MAXULONG;
    R[n++] = (ULONG)W->Port;
    R[n++] = j->CountrySent ? (ULONG)j->CountryStatus : MAXULONG;
    R[n++] = W->Bus.Faulted;
    return n;
}
C_ASSERT(WIFI_CONNECT_RECORD == 17);
static ULONG WifiSince(UINT64 Base, UINT64 Then) { return Base && Then >= Base ? (ULONG)(Then - Base) : MAXULONG; }
/* AppleCentauriWifiPortV1, ULONG[41], rewritten when a key, delete-key,
 * default-key or privacy-exemption message is handled, when the gate closes
 * and on a Windows disconnect task (snapshot under Bus.Lock, written after it
 * is released, PASSIVE_LEVEL). Slots 4-29, 33-36 and 39-40 restart at every
 * association; 2-3, 30-32 and 37-38 (written once per device start) do not.
 *  0 CWG1
 *  1 gate state (CEN_WIFI_PORT) | RxHold << 8
 *  2 associations (gate openings to EapolOnly) since start
 *  3 gate closes since start
 *  4 EAPOL frames received and queued for Windows
 *  5 length of the last EAPOL frame queued
 *  6 EAPOL frames received but dropped for footer bit 24
 *  7 other frames received but dropped for footer bit 24
 *  8 EAPOL frames lost to a full receive FIFO
 *  9 EAPOL frames received while the gate was Closed (dropped)
 * 10 non-EAPOL frames dropped by the gate on receive
 * 11 non-EAPOL frames dropped by the gate on transmit
 * 12 EAPOL transmit accepted from Windows
 * 13 EAPOL transmit posted to TR24
 * 14 EAPOL transmit completed (CR192, ring 24)
 * 15 EAPOL transmit failed (completion status not 0 or 0x83)
 * 16 last EAPOL completion status byte (0 before any)
 * 17 length of the last EAPOL frame posted
 * 18 malformed TR24 completions
 * 19 non-EAPOL frames found queued while the port was not Open (discarded)
 * 20 WDI_SET_ADD_CIPHER_KEYS messages
 * 21 keys seen in those messages
 * 22 last key's cipher (WDI_CIPHER_ALGORITHM)
 * 23 last key's type (WDI_CIPHER_KEY_TYPE)
 * 24 last key's index (~0 = absent)
 * 25 last key's data length in bytes
 * 26 last key-add result (NTSTATUS)
 * 27 WDI_SET_DELETE_CIPHER_KEYS messages
 * 28 WDI_SET_DEFAULT_KEY_ID messages
 * 29 last default key id
 * 30 privacy-exemption entries in the last list
 * 31 0x888e entry's action (WDI_EXEMPTION_ACTION_TYPE; ~0 = no entry)
 * 32 0x888e entry's packet type (WDI_EXEMPTION_PACKET_TYPE; ~0 = no entry)
 * 33 ms association -> first EAPOL received
 * 34 ms association -> first EAPOL transmit accepted
 * 35 ms association -> first EAPOL transmit completion
 * 36 ms association -> first key message
 * 37 AciGetPrivacyConfig opcode this firmware answered (0x31 or 0x70031;
 *    0 when neither did)
 * 38 that probe's NTSTATUS
 * 39 AciHostAuthorization NTSTATUS
 * 40 successful AciSetMasterKey installs
 * (~0 = not reached). Counts, lengths, indices, cipher ids and statuses only. */
ULONG WifiPortSnapshot(WIFI_DEVICE *W, ULONG *R) {
    WIFI_PORT_DIAG *g = &W->Gate; ULONG n = 0;
    R[n++] = 0x31475743u; R[n++] = (ULONG)W->Port | ((ULONG)W->RxHold << 8);
    R[n++] = g->Associations; R[n++] = g->Closes;
    R[n++] = g->EapolRx; R[n++] = g->EapolRxLength; R[n++] = g->EapolRxFooter; R[n++] = g->OtherRxFooter;
    R[n++] = g->EapolRxFull; R[n++] = g->EapolRxClosed; R[n++] = g->GateRxDropped; R[n++] = (ULONG)g->GateTxDropped;
    R[n++] = (ULONG)g->EapolTxAccepted; R[n++] = g->EapolTxPosted; R[n++] = g->EapolTxCompleted;
    R[n++] = g->EapolTxFailed; R[n++] = g->EapolTxStatus; R[n++] = g->EapolTxLength; R[n++] = g->EapolTxBad;
    R[n++] = g->TxStale;
    R[n++] = g->KeyMessages; R[n++] = g->KeysSeen; R[n++] = g->KeyCipher; R[n++] = g->KeyType;
    R[n++] = g->KeyIndex; R[n++] = g->KeyLength; R[n++] = (ULONG)g->KeyStatus;
    R[n++] = g->DeleteMessages; R[n++] = g->DefaultMessages; R[n++] = g->DefaultKeyId;
    R[n++] = g->ExemptionEntries; R[n++] = g->EapolExemptAction; R[n++] = g->EapolExemptPacketType;
    R[n++] = WifiSince(g->AssocTime, g->FirstEapolRxTime);
    R[n++] = WifiSince(g->AssocTime, (UINT64)g->FirstEapolTxAcceptTime);
    R[n++] = WifiSince(g->AssocTime, g->FirstEapolTxDoneTime);
    R[n++] = WifiSince(g->AssocTime, g->FirstKeyTime);
    R[n++] = g->PrivacyCommand; R[n++] = (ULONG)g->PrivacyStatus;
    R[n++] = (ULONG)g->HostAuthStatus; R[n++] = g->KeyInstalled;
    W->PortDirty = FALSE;
    return n;
}
C_ASSERT(WIFI_PORT_RECORD == 41);
VOID WifiPortRecord(WIFI_DEVICE *W) {
    DECLARE_CONST_UNICODE_STRING(portName, L"AppleCentauriWifiPortV1");
    ULONG record[WIFI_PORT_RECORD], count;
    PAGED_CODE();
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    count = WifiPortSnapshot(W, record);
    WdfWaitLockRelease(W->Bus.Lock);
    WifiRecord(W->Bus.Device, &portName, record, count);
}
VOID WifiRxRelease(WIFI_DEVICE *W) {
    InterlockedExchange(&W->RxHold, 0);
    WifiWakeQueue(W, TRUE);
}
VOID WifiIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputLength, size_t InputLength, ULONG Code) {
    WIFI_DEVICE *w = WifiGet(WdfIoQueueGetDevice(Queue));
    PVOID output = NULL; SIZE_T size = 0; ULONG_PTR info = 0;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    UNREFERENCED_PARAMETER(InputLength); UNREFERENCED_PARAMETER(OutputLength);
    WdfWaitLockAcquire(w->Bus.Lock, NULL);
    switch (Code) {
    case IOCTL_CEN_WIFI_STATUS: {
        CEN_WIFI_STATUS *s;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*s), (PVOID *)&s, &size);
        if (!NT_SUCCESS(status)) break;
        RtlZeroMemory(s, sizeof(*s)); s->Version = CEN_WIFI_ABI;
        s->Ready = w->Ready; s->Connected = w->Connected; s->Faulted = w->Bus.Faulted;
        s->LastStatus = w->Bus.LastError; s->TxSubmitted = w->TxSubmitted; s->TxCompleted = w->TxCompleted;
        s->TxFailed = w->TxFailed; s->RxDelivered = w->RxDelivered; s->RxDropped = w->RxDropped;
        info = sizeof(*s); break;
    }
    case IOCTL_CEN_WIFI_SCAN:
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(w->Scan), &output, &size);
        if (NT_SUCCESS(status)) status = WifiScan(w, Request);
        if (NT_SUCCESS(status)) { RtlCopyMemory(output, &w->Scan, sizeof(w->Scan)); info = sizeof(w->Scan); }
        break;
    case IOCTL_CEN_WIFI_DISCONNECT:
        status = w->Ready ? WifiDisconnect(w) : STATUS_DEVICE_NOT_READY; break;
    /* The retired connect (0xa12) and key-staging (0xa14) codes land here. */
    default: status = STATUS_INVALID_DEVICE_REQUEST; break;
    }
    /* Keep the first fault's status; only report request failures otherwise. */
    if (!NT_SUCCESS(status) && !w->Bus.Faulted) w->Bus.LastError = status;
    WdfWaitLockRelease(w->Bus.Lock);
    if (Code == IOCTL_CEN_WIFI_DISCONNECT && w->PortDirty) WifiPortRecord(w);
    WdfRequestCompleteWithInformation(Request, status, info);
}

static VOID WifiSetReceiveFilter(NETADAPTER Adapter, NETRECEIVEFILTER Handle) {
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(Handle);
}
/* Creates the WiFiCx station adapter on the NETADAPTER_INIT that WifiCx hands
 * to EvtWifiDeviceCreateAdapter. WifiCx owns the init object; this function
 * must not free it. The link/MTU/address/datapath/receive-filter settings are
 * the ones the Ethernet-mode adapter used, so the firmware data path and the
 * packet queues are unchanged. */
/* WiFiCx owns the station adapter: on device removal it halts and deletes the
 * adapter before EvtDeviceReleaseHardware. Forget the handle when that happens
 * so no later path (link state, release) touches a deleted adapter. */
static VOID WifiAdapterCleanup(WDFOBJECT Object) {
    WIFI_DEVICE *w = WifiAdapterGet((NETADAPTER)Object)->Device;
    if (!w) return;
    InterlockedCompareExchangePointer((PVOID volatile *)&w->Adapter, NULL, Object);
    w->AdapterStarted = FALSE;
    WifiStopNote(w, 0x70);
}
NTSTATUS WifiAdapterCreate(WIFI_DEVICE *W, NETADAPTER_INIT *init, NETADAPTER *Adapter) {
    WDF_OBJECT_ATTRIBUTES attributes; NET_ADAPTER_DATAPATH_CALLBACKS callbacks;
    NTSTATUS status;
    if (!W || !init || !Adapter) return STATUS_INVALID_PARAMETER;
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&callbacks, WifiCreateTx, WifiCreateRx);
    NetAdapterInitSetDatapathCallbacks(init, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WIFI_ADAPTER);
    attributes.EvtCleanupCallback = WifiAdapterCleanup;
    status = NetAdapterCreate(init, &attributes, Adapter);
    if (!NT_SUCCESS(status)) return status;
    WifiAdapterGet(*Adapter)->Device = W;
    return STATUS_SUCCESS;
}
NTSTATUS WifiAdapterConfigure(WIFI_DEVICE *W, NETADAPTER Adapter) {
    NET_ADAPTER_LINK_LAYER_CAPABILITIES link; NET_ADAPTER_LINK_LAYER_ADDRESS address;
    NET_ADAPTER_TX_CAPABILITIES tx; NET_ADAPTER_RX_CAPABILITIES rx;
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES filter;
    if (!W || !Adapter) return STATUS_INVALID_PARAMETER;
    /* The ceiling must cover the measured link rate WifiLink reports. */
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&link, WIFI_LINK_MAX_BPS, WIFI_LINK_MAX_BPS);
    NetAdapterSetLinkLayerCapabilities(Adapter, &link); NetAdapterSetLinkLayerMtuSize(Adapter, 1500);
    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&address, sizeof(W->Address), W->Address);
    NetAdapterSetPermanentLinkLayerAddress(Adapter, &address);
    NetAdapterSetCurrentLinkLayerAddress(Adapter, &address);
    NET_ADAPTER_TX_CAPABILITIES_INIT(&tx, 1);
    tx.FragmentRingNumberOfElementsHint = 512;
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&rx, CEN_MAX_PACKET, 1);
    rx.FragmentRingNumberOfElementsHint = 512;
    NetAdapterSetDataPathCapabilities(Adapter, &tx, &rx);
    /* Without receive-filter capabilities NetAdapterCx fails every
     * OID_GEN_CURRENT_PACKET_FILTER, so TCP/IP keeps a zero filter and sees no
     * frames. The firmware delivers every frame; NDIS filters per binding. */
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(&filter, WifiSetReceiveFilter);
    filter.SupportedPacketFilters = NetPacketFilterFlagDirected | NetPacketFilterFlagMulticast |
        NetPacketFilterFlagAllMulticast | NetPacketFilterFlagBroadcast | NetPacketFilterFlagPromiscuous;
    filter.MaximumMulticastAddresses = 32;
    NetAdapterSetReceiveFilterCapabilities(Adapter, &filter);
    WifiLink(W, FALSE); return STATUS_SUCCESS;
}
/* AURORA\N1ALPHA's BAR lies inside AppleCentauriBus's exclusive ACPI BAR-window
 * grant, so the PnP arbiter rejected it (N1-11: Code 12, 0xC0000018). The bus
 * sub-allocates that window: take its single fixed, page-aligned memory
 * requirement as this function's BAR and replace it in place with a
 * device-private descriptor carrying the same range, which PnP passes through
 * without arbitration. (Removing the only configuration left an empty list
 * that the filter could not hand back: N1-12 still Code 12.) Any other
 * requirement shape is left unchanged and arbitrated as before.
 * AppleCentauriWifiFilterV1 = {CWF1, outcome, lists, descriptors, start lo/hi, length}:
 * outcome 1 replaced, 2 not one list, 3 no or several memory, 4 shape. */
static VOID WifiFilterRecord(WDFDEVICE Device, ULONG Outcome, ULONG Lists, ULONG Count, const PIO_RESOURCE_DESCRIPTOR R) {
    DECLARE_CONST_UNICODE_STRING(name, L"AppleCentauriWifiFilterV1");
    ULONG record[7] = { 0x31465743u, Outcome, Lists, Count, 0, 0, 0 }; WDFKEY key;
    if (R) { record[4] = R->u.Memory.MinimumAddress.LowPart; record[5] = (ULONG)R->u.Memory.MinimumAddress.HighPart;
             record[6] = R->u.Memory.Length; }
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ | KEY_WRITE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        (void)WdfRegistryAssignValue(key, &name, REG_BINARY, sizeof(record), record);
        WdfRegistryClose(key);
    }
}
static NTSTATUS WifiFilterResources(WDFDEVICE Device, WDFIORESREQLIST Requirements) {
    WIFI_DEVICE *w = WifiGet(Device); WDFIORESLIST list; PIO_RESOURCE_DESCRIPTOR r;
    IO_RESOURCE_DESCRIPTOR placeholder;
    ULONG i, count, lists, found = MAXULONG;
    PAGED_CODE();
    w->BarFromBus = FALSE;
    lists = WdfIoResourceRequirementsListGetCount(Requirements);
    if (lists != 1) { WifiFilterRecord(Device, 2, lists, 0, NULL); return STATUS_SUCCESS; }
    list = WdfIoResourceRequirementsListGetIoResList(Requirements, 0);
    count = WdfIoResourceListGetCount(list);
    for (i = 0; i < count; ++i) {
        r = WdfIoResourceListGetDescriptor(list, i);
        if (r->Type != CmResourceTypeMemory) continue;
        if (found != MAXULONG) { WifiFilterRecord(Device, 3, lists, count, NULL); return STATUS_SUCCESS; }
        found = i;
    }
    if (found == MAXULONG) { WifiFilterRecord(Device, 3, lists, count, NULL); return STATUS_SUCCESS; }
    r = WdfIoResourceListGetDescriptor(list, found);
    if (r->Option || r->u.Memory.Length < 0x1080 || (r->u.Memory.MinimumAddress.QuadPart & (PAGE_SIZE - 1)) ||
        r->u.Memory.MinimumAddress.QuadPart + r->u.Memory.Length - 1 != r->u.Memory.MaximumAddress.QuadPart) {
        WifiFilterRecord(Device, 4, lists, count, r); return STATUS_SUCCESS;
    }
    w->BarStart = r->u.Memory.MinimumAddress; w->BarLength = r->u.Memory.Length;
    RtlZeroMemory(&placeholder, sizeof(placeholder));
    placeholder.Type = CmResourceTypeDevicePrivate; placeholder.ShareDisposition = CmResourceShareDeviceExclusive;
    placeholder.u.DevicePrivate.Data[0] = r->u.Memory.MinimumAddress.LowPart;
    placeholder.u.DevicePrivate.Data[1] = (ULONG)r->u.Memory.MinimumAddress.HighPart;
    placeholder.u.DevicePrivate.Data[2] = r->u.Memory.Length;
    WifiFilterRecord(Device, 1, lists, count, r);
    WdfIoResourceListUpdateDescriptor(list, &placeholder, found);
    w->BarFromBus = TRUE;
    return STATUS_SUCCESS;
}
/* Start diagnostics, written to the device key on every attempt:
 * AppleCentauriWifiPrepareV1 = {CWP1, CenPrepare step (0 ok, see Centauri.c), status,
 *   identity (vendor | device << 16), NetAdapterStart status, firmware "Rev" (a << 16 | b << 8 | c)};
 * AppleCentauriWifiD0V1 = {CWD1, stage (1 CenStart, 2 WifiRadioStart, 0 ok), status, LastError,
 *   radio step (11-14 control pair, 30-32 command 0-2, 40-44 data rings, 49 power save off,
 *   50 country, 51 host awake, 52 TX lifetimes, 53 TX profile, 0 ok),
 *   main head, main TR tail index[1][0], main CR head index[0][0], country status}. */
static VOID WifiRecord(WDFDEVICE Device, PCUNICODE_STRING Name, ULONG *Values, ULONG Count) {
    WDFKEY key;
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ | KEY_WRITE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        (void)WdfRegistryAssignValue(key, Name, REG_BINARY, Count * sizeof(ULONG), Values);
        (void)ZwFlushKey(WdfRegistryWdmGetHandle(key)); /* survive a later crash */
        WdfRegistryClose(key);
    }
}
/* Exported for the C++ WiFiCx owner, which cannot use the static recorder. */
VOID WifiRecordValues(WDFDEVICE Device, PCUNICODE_STRING Name, ULONG *Values, ULONG Count) {
    WifiRecord(Device, Name, Values, Count);
}
/* RTL_CONSTANT_STRING's type check trips clang's -Wsizeof-array-div on wide literals. */
#define WIFI_TUNE_NAME(S) { (USHORT)(sizeof(S) - sizeof(WCHAR)), (USHORT)sizeof(S), (PWCH)(S) }
C_ASSERT(sizeof(WIFI_TUNE) == 13u * sizeof(ULONG));
C_ASSERT(WIFI_TUNE_RECORD == 15u);
/* Registry tunables (see WIFI_TUNE). A value that is absent, not a DWORD or
 * outside its range keeps the default. AppleCentauriWifiTuneV1 = {CWU1,
 * then the 13 effective values in WIFI_TUNE order, then a bit mask of the
 * values that came from the registry}. */
VOID WifiTuneLoad(WIFI_DEVICE *W) {
    static const struct { UNICODE_STRING Name; ULONG Default, Min, Max; } table[] = {
        { WIFI_TUNE_NAME(L"WifiRoamScanOff"), 1, 0, 1 },
        { WIFI_TUNE_NAME(L"WifiBusyScanDeferMs"), 2000, 0, 60000 },
        { WIFI_TUNE_NAME(L"WifiRxExtendedPrefix"), 1, 0, 1 },
        { WIFI_TUNE_NAME(L"WifiRxBadSkip"), 1, 0, 1 },
        { WIFI_TUNE_NAME(L"WifiDataPollUs"), WIFI_DATA_ACTIVE_US, 50, 2000 },
        { WIFI_TUNE_NAME(L"WifiDataIdleUs"), WIFI_DATA_IDLE_US, 100, 20000 },
        { WIFI_TUNE_NAME(L"WifiDataHoldMs"), WIFI_DATA_HOLD_MS, 1, 1000 },
        { WIFI_TUNE_NAME(L"WifiDoorbellMinUs"), 0, 0, 2000 },
        { WIFI_TUNE_NAME(L"WifiTxInflightMax"), 0, 0, WIFI_TX_SLOTS - 2u },
        { WIFI_TUNE_NAME(L"WifiLinkStatsMs"), 2000, 0, 60000 },
        { WIFI_TUNE_NAME(L"WifiEnterprise"), 1, 0, 1 },
        { WIFI_TUNE_NAME(L"WifiEnterpriseFwAkm"), 3, 1, 255 },
        { WIFI_TUNE_NAME(L"WifiPhyExtended"), 1, 0, 1 },
    };
    DECLARE_CONST_UNICODE_STRING(tuneName, L"AppleCentauriWifiTuneV1");
    ULONG values[RTL_NUMBER_OF(table)], record[WIFI_TUNE_RECORD], i, fromRegistry = 0;
    WDFKEY key = NULL;
    PAGED_CODE();
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(W->Bus.Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key)))
        key = NULL;
    for (i = 0; i < RTL_NUMBER_OF(table); ++i) {
        ULONG value = 0;
        values[i] = table[i].Default;
        if (key && NT_SUCCESS(WdfRegistryQueryULong(key, &table[i].Name, &value)) &&
            value >= table[i].Min && value <= table[i].Max) {
            values[i] = value; fromRegistry |= 1u << i;
        }
    }
    if (key) WdfRegistryClose(key);
    RtlCopyMemory(&W->Tune, values, sizeof(values));
    record[0] = 0x31555743u;
    RtlCopyMemory(record + 1, values, sizeof(values));
    record[WIFI_TUNE_RECORD - 1] = fromRegistry;
    WifiRecord(W->Bus.Device, &tuneName, record, WIFI_TUNE_RECORD);
}
/* AppleCentauriWifiPerfV1, ULONG[24], every 10 s while connected (Bus.Lock for
 * the snapshot): CWP2; RX delivered, dropped, bad, bad skipped, footer-24
 * frames delivered, footer-24 dropped (EAPOL + other); TX submitted,
 * completed, failed, in-flight-cap stops; doorbells rung, deferred; roam-scan
 * off status (~0 = not sent); link status / rate query status (~0 = none),
 * queries, failures | off << 31; TX kbps, RX kbps, bandwidth MHz | channel <<
 * 16 | band << 24, RSSI (signed); WDI scans answered from cache; WDI auth
 * algorithm of the association. Counts and rates only. */
ULONG WifiPerfSnapshot(WIFI_DEVICE *W, ULONG *R) {
    ULONG n = 0;
    R[n++] = 0x32505743u;
    R[n++] = W->RxDelivered; R[n++] = W->RxDropped; R[n++] = W->RxBad; R[n++] = W->RxBadSkipped;
    R[n++] = W->RxPrefixFrames; R[n++] = W->Gate.EapolRxFooter + W->Gate.OtherRxFooter;
    R[n++] = W->TxSubmitted; R[n++] = W->TxCompleted; R[n++] = W->TxFailed; R[n++] = W->TxCapped;
    R[n++] = W->DoorbellsRung; R[n++] = W->DoorbellsDeferred;
    R[n++] = (ULONG)W->RoamScanStatus;
    R[n++] = W->LinkStatsQueries ? (ULONG)W->LinkStatusStatus : MAXULONG;
    R[n++] = W->LinkStatsQueries ? (ULONG)W->LinkRateStatus : MAXULONG;
    R[n++] = W->LinkStatsQueries;
    R[n++] = (W->LinkStatsFailures & 0x7fffffffu) | ((ULONG)W->LinkStatsOff << 31);
    R[n++] = W->LinkTxKbps; R[n++] = W->LinkRxKbps;
    R[n++] = W->LinkBandwidthMhz | ((ULONG)W->LinkChannel << 16) | ((ULONG)W->LinkBand << 24);
    R[n++] = (ULONG)(LONG)W->LinkRssi;
    R[n++] = W->Cx.BusyScansDeferred;
    R[n++] = W->Cx.AuthAlgorithm;
    return n;
}
C_ASSERT(WIFI_PERF_RECORD == 24);
/* AppleCentauriWifiStopV1 = {CWT1, steps noted, Stopping | DatapathDown << 8, late
 * WiFiCx commands, late worker passes, late indications, late link changes |
 * suppressed calls << 16, then the last 16
 * step codes oldest first}. Steps: 0x11-0x16 D0 exit, 0x21-0x25 release,
 * 0x23/0x26 release with the adapter still known / already deleted, 0x70
 * adapter cleanup (deleted by WiFiCx), 0x31/0x32 RX/TX queue stop, 0x40|id command received, 0x46|id worker about
 * to process a queued command, 0x48|id request completion, 0x50 late worker,
 * 0x51/0x52 worker past scan/disassociation indications, 0x58|id indication, 0x60|up late link, 0x62|up link change
 * (id = WDI message id << 8; the guarded steps are recorded only while the
 * datapath is down or teardown has begun, before the WiFiCx call is made). Flushed per passive step so the
 * last step before a bugcheck survives it. */
VOID WifiStopNote(WIFI_DEVICE *W, ULONG Step) {
    LONG n = InterlockedIncrement(&W->StopCount);
    W->StopTrail[(ULONG)(n - 1) % RTL_NUMBER_OF(W->StopTrail)] = Step;
}
VOID WifiStopMark(WIFI_DEVICE *W, ULONG Step) {
    DECLARE_CONST_UNICODE_STRING(name, L"AppleCentauriWifiStopV1");
    ULONG r[7 + RTL_NUMBER_OF(W->StopTrail)], i, n, count;
    WifiStopNote(W, Step);
    n = (ULONG)InterlockedCompareExchange(&W->StopCount, 0, 0);
    r[0] = 0x31545743u; r[1] = n;
    r[2] = (ULONG)InterlockedCompareExchange(&W->Stopping, 0, 0) | ((ULONG)InterlockedCompareExchange(&W->DatapathDown, 0, 0) << 8);
    r[3] = (ULONG)W->LateCommands; r[4] = (ULONG)W->LateWork; r[5] = (ULONG)W->LateIndications;
    r[6] = ((ULONG)W->LateLinks & 0xffffu) | ((ULONG)W->Suppressed << 16);
    count = n < RTL_NUMBER_OF(W->StopTrail) ? n : RTL_NUMBER_OF(W->StopTrail);
    for (i = 0; i < RTL_NUMBER_OF(W->StopTrail); ++i)
        r[7 + i] = i < count ? W->StopTrail[(n - count + i) % RTL_NUMBER_OF(W->StopTrail)] : 0;
    WifiRecord(W->Bus.Device, &name, r, RTL_NUMBER_OF(r));
}
BOOLEAN WifiCxGuard(WIFI_DEVICE *W, ULONG Step) {
    BOOLEAN down = InterlockedCompareExchange(&W->DatapathDown, 0, 0) != 0;
    if (down || InterlockedCompareExchange(&W->Stopping, 0, 0)) {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) WifiStopMark(W, Step);
        else WifiStopNote(W, Step);
    }
    return down;
}
NTSTATUS WifiPrepare(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated) {
    DECLARE_CONST_UNICODE_STRING(name, L"AppleCentauriWifiPrepareV1");
    WIFI_DEVICE *w = WifiGet(Device); NTSTATUS status; ULONG record[6];
    UNREFERENCED_PARAMETER(Raw);
    status = w->BarFromBus ? CenPrepareWindow(&w->Bus, Device, w->BarStart, w->BarLength, CEN_ALPHA)
                           : CenPrepare(&w->Bus, Device, Translated, CEN_ALPHA);
    record[0] = 0x31505743u; record[1] = w->Bus.Step; record[2] = (ULONG)status; record[3] = w->Bus.Identity; record[4] = 0;
    record[5] = NT_SUCCESS(status) ? CEN_PLATFORM_FIRMWARE_REVISION(&w->Bus.Platform) : 0;
    /* Tunables first: the capabilities below depend on them. */
    WifiTuneLoad(w);
    if (NT_SUCCESS(status)) {
        /* The station capabilities must be published before WifiCx calls
         * EvtWifiDeviceCreateAdapter, which happens after this callback returns. */
        status = WifiCxSetCapabilities(w); record[4] = (ULONG)status;
    }
    if (NT_SUCCESS(status) && w->DisplayStateHandle == NULL) {
        if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
                WdfDeviceWdmGetDeviceObject(Device),
                &kWifiGuidConsoleDisplayState,
                WifiDisplayStateCallback,
                w,
                &w->DisplayStateHandle))) {
            w->DisplayStateHandle = NULL;
        }
    }
    WifiRecord(Device, &name, record, 6);
    return status;
}
NTSTATUS WifiEnter(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous) {
    DECLARE_CONST_UNICODE_STRING(name, L"AppleCentauriWifiD0V1");
    DECLARE_CONST_UNICODE_STRING(faultName, L"AppleCentauriWifiFaultV1");
    WIFI_DEVICE *w = WifiGet(Device); NTSTATUS status; ULONG record[9], stage, fault[72], count = 0;
    if (w->WarmSuspended && Previous == WdfPowerDeviceD3) {
        BOOLEAN alive;
        w->WarmSuspended = FALSE;
        WdfWaitLockAcquire(w->Bus.Lock, NULL);
        alive = w->Ready && !w->Bus.Faulted && CenHealthy(&w->Bus);
        WdfWaitLockRelease(w->Bus.Lock);
        if (alive) {
            InterlockedExchange(&w->Stopping, 0);
            InterlockedExchange(&w->DataTimerFast, 0);
            WdfTimerStart(w->Timer, WDF_REL_TIMEOUT_IN_MS(
                InterlockedCompareExchange(&w->DisplayOff, 0, 0) != 0 ? WIFI_DISPLAY_OFF_POLL_MS : WIFI_POLL_MS));
            if (w->DataTimer && InterlockedCompareExchange(&w->DisplayOff, 0, 0) == 0)
                WdfTimerStart(w->DataTimer, WDF_REL_TIMEOUT_IN_US(w->Tune.DataIdleUs));
            return STATUS_SUCCESS;
        }
        CenRequestRecovery(&w->Bus, CEN_RECOVERY_RESUME, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }
    if (w->DataReady) {
        /* D0 after D3 (sleep, hibernation): this firmware load cannot start
         * the function again and the bus has clamped the N1, so touch nothing
         * (AppleCentauriCommon/BUS.md S2, S3). The bus restart reloads the
         * firmware and enumerates this radio again; ask for it in case only
         * this radio was powered down (a no-op once the bus has queued it). */
        if (Previous == WdfPowerDeviceD3) CenRequestRecovery(&w->Bus, CEN_RECOVERY_RESUME, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }
    WdfWaitLockAcquire(w->Bus.Lock, NULL);
    stage = 1; status = CenStart(&w->Bus);
    if (NT_SUCCESS(status)) { stage = 2; status = WifiRadioStart(w); }
    if (NT_SUCCESS(status)) stage = 0;
    record[0] = 0x31445743u; record[1] = stage; record[2] = (ULONG)status; record[3] = (ULONG)w->Bus.LastError;
    record[4] = w->StartStep; record[5] = w->Bus.MainHead;
    record[6] = w->Bus.Context.Va && w->Bus.TrCount ? CenIndex(&w->Bus, 1, 0) : MAXULONG;
    record[7] = w->Bus.Context.Va && w->Bus.CrCount ? CenIndex(&w->Bus, 0, 0) : MAXULONG;
    record[8] = (ULONG)w->CountryStatus;
    w->Ready = NT_SUCCESS(status);
    /* The timer never starts on D0 failure; record the first fault here. */
    if (!NT_SUCCESS(status) && w->Bus.FaultCount && !w->FaultRecorded) {
        w->FaultRecorded = TRUE; count = WifiFaultSnapshot(w, fault);
    }
    WdfWaitLockRelease(w->Bus.Lock);
    WifiRecord(Device, &name, record, 9);
    if (count) WifiRecord(Device, &faultName, fault, count);
    /* A start that faulted the session (e.g. a firmware command timeout) is
     * retried by reloading the firmware rather than left at Code 10. */
    if (!NT_SUCCESS(status) && w->Bus.FaultCount && !w->RecoveryRequested) {
        w->RecoveryRequested = TRUE;
        CenRequestRecovery(&w->Bus, CEN_RECOVERY_START, !w->KeyEverInstalled);
    }
    if (NT_SUCCESS(status)) {
        DECLARE_CONST_UNICODE_STRING(testName, L"AppleCentauriWifiTestFaultV1");
        WDFKEY key; ULONG seconds = 0;
        /* One-shot test fault: an administrator writes the delay in seconds
         * (5-600) to the device key; it is consumed here so it fires once. */
        if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ | KEY_WRITE,
                                                WDF_NO_OBJECT_ATTRIBUTES, &key))) {
            if (NT_SUCCESS(WdfRegistryQueryULong(key, &testName, &seconds))) {
                (void)WdfRegistryRemoveValue(key, &testName);
                (void)ZwFlushKey(WdfRegistryWdmGetHandle(key));
                if (seconds >= 5 && seconds <= 600) w->TestFaultAt = CenNow() + (UINT64)seconds * 1000;
            }
            WdfRegistryClose(key);
        }
        InterlockedExchange(&w->Stopping, 0);
        InterlockedExchange(&w->DataTimerFast, 0);
        WdfTimerStart(w->Timer, WDF_REL_TIMEOUT_IN_MS(
            InterlockedCompareExchange(&w->DisplayOff, 0, 0) != 0 ? WIFI_DISPLAY_OFF_POLL_MS : WIFI_POLL_MS));
        if (w->DataTimer && InterlockedCompareExchange(&w->DisplayOff, 0, 0) == 0)
            WdfTimerStart(w->DataTimer, WDF_REL_TIMEOUT_IN_US(w->Tune.DataIdleUs));
    }
    return status;
}
NTSTATUS WifiExit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target) {
    DECLARE_CONST_UNICODE_STRING(portName, L"AppleCentauriWifiPortV1");
    WIFI_DEVICE *w = WifiGet(Device); NTSTATUS status; ULONG port[WIFI_PORT_RECORD], portCount = 0;
    InterlockedExchange(&w->Stopping, 1); WifiStopMark(w, 0x11);
    if (w->DataTimer) WdfTimerStop(w->DataTimer, TRUE);
    WdfTimerStop(w->Timer, TRUE); WifiStopMark(w, 0x12);
    /* Let a queued WiFiCx pass finish before the session stops underneath it;
     * the worker takes Bus.Lock itself, so this runs without it held. */
    if (w->Cx.Worker) WdfWorkItemFlush(w->Cx.Worker);
    WifiStopMark(w, 0x13);
    if (Target == WdfPowerDeviceD3 &&
        WdfDeviceGetSystemPowerAction(Device) != PowerActionHibernate &&
        WdfDeviceGetSystemPowerAction(Device) != PowerActionShutdownOff &&
        w->Ready && !w->Bus.Faulted) {
        /* Warm S0ix: timers are stopped so DRIPS is clean, while N1 stays live. */
        w->WarmSuspended = TRUE;
        WifiStopMark(w, 0x16);
        return STATUS_SUCCESS;
    }
    w->WarmSuspended = FALSE;
    WdfWaitLockAcquire(w->Bus.Lock, NULL); w->Ready = FALSE; WifiLink(w, FALSE); WifiPortClose(w);
    if (w->PortDirty) portCount = WifiPortSnapshot(w, port);
    status = CenStop(&w->Bus); WdfWaitLockRelease(w->Bus.Lock);
    if (portCount) WifiRecord(Device, &portName, port, portCount);
    WifiStopMark(w, NT_SUCCESS(status) ? 0x14 : 0x15);
    return status;
}
NTSTATUS WifiRelease(WDFDEVICE Device, WDFCMRESLIST Resources) {
    DECLARE_CONST_UNICODE_STRING(portName, L"AppleCentauriWifiPortV1");
    WIFI_DEVICE *w = WifiGet(Device); NTSTATUS status; ULONG port[WIFI_PORT_RECORD], portCount = 0;
    UNREFERENCED_PARAMETER(Resources);
    InterlockedExchange(&w->Stopping, 1); WifiStopMark(w, 0x21);
    if (w->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(w->DisplayStateHandle);
        w->DisplayStateHandle = NULL;
    }
    if (w->DataTimer) WdfTimerStop(w->DataTimer, TRUE);
    WdfTimerStop(w->Timer, TRUE);
    WifiCxStop(w); WifiStopMark(w, 0x22);
    /* No NetAdapterStop: WiFiCx has already halted (and may have deleted) its
     * station adapter by the time release runs on removal. Stopping it here
     * dereferenced the deleted adapter inside NetAdapterCx: bugcheck 0xA
     * (spinlock at NULL+0x3e8) or 0x7E (Wdf01000 read of 0x21), stack
     * WifiRelease -> netadaptercx -> Wdf01000 (boot 44, HV bugstack). */
    WifiStopMark(w, w->Adapter ? 0x23 : 0x26); w->AdapterStarted = FALSE;
    /* Timer stopped and worker flushed: nothing else touches the gate now. */
    WifiPortClose(w);
    if (w->PortDirty) portCount = WifiPortSnapshot(w, port);
    if (portCount) WifiRecord(Device, &portName, port, portCount);
    status = CenRelease(&w->Bus);
    WifiStopMark(w, NT_SUCCESS(status) ? 0x24 : 0x25);
    return status;
}
static NTSTATUS WifiReadInitBinary(PWDFDEVICE_INIT Init, PCUNICODE_STRING Name, PVOID Value, ULONG Length) {
    WDFKEY key; ULONG length, type; NTSTATUS status;
    status = WdfFdoInitOpenRegistryKey(Init, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status)) return status;
    status = WdfRegistryQueryValue(key, Name, Length, Value, &length, &type);
    WdfRegistryClose(key);
    if (!NT_SUCCESS(status)) return status;
    return type == REG_BINARY && length == Length ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}
static NTSTATUS WifiAddSteps(WDFDRIVER Driver, PWDFDEVICE_INIT Init, ULONG *Step, WDFDEVICE *Created) {
    static const GUID control = CEN_WIFI_INTERFACE_GUID;
    DECLARE_CONST_UNICODE_STRING(addressName, L"WifiAddress");
    DECLARE_CONST_UNICODE_STRING(countryName, L"WifiCountry");
    WDFDEVICE device; WDF_PNPPOWER_EVENT_CALLBACKS callbacks; WDF_FDO_EVENT_CALLBACKS fdo;
    WDF_OBJECT_ATTRIBUTES attributes; WDF_TIMER_CONFIG timer;
    WDF_IO_QUEUE_CONFIG queue; WIFI_DEVICE *w; NTSTATUS status;
    UCHAR address[6];
    char country[2] = { 0, 0 };
    BOOLEAN countryValid = FALSE, countryPinned = FALSE;
    enum apple_wifi_country_source countrySource = APPLE_WIFI_COUNTRY_SRC_NONE;
    UNREFERENCED_PARAMETER(Driver);
    /* Validate provisioned WifiAddress BEFORE attaching NetAdapterCx/WifiCx so a
     * missing address on first enumeration fails AddDevice cleanly instead of
     * tearing down a WDFDEVICE with WifiCx attached prior to
     * WifiDeviceInitialize (which faults WifiCx.sys on cleanup). */
    *Step = 1; status = WifiReadInitBinary(Init, &addressName, address, sizeof(address));
    if (!NT_SUCCESS(status)) return status;
    if (!(address[0] | address[1] | address[2] | address[3] | address[4] | address[5]) ||
        (address[0] & address[1] & address[2] & address[3] & address[4] & address[5]) == 0xff ||
        (address[0] & 1))
        return STATUS_INVALID_PARAMETER;
    /* Step 2: resolve regulatory country.
     *   1. Explicit WifiCountry (REG_BINARY 2/3B or REG_SZ 2 chars) -> pinned.
     *      An explicitly present but malformed/placeholder value is refused.
     *   2. Windows system Geo (Name / Nation) or LocaleName -> unpinned.
     *   3. Absent -> world/auto mode (firmware cmd 10 + 802.11d beacons). */
    *Step = 2;
    {
        WDFKEY devKey = NULL;
        BOOLEAN present = FALSE;
        if (NT_SUCCESS(WdfFdoInitOpenRegistryKey(Init, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                                 WDF_NO_OBJECT_ATTRIBUTES, &devKey))) {
            countryValid = AppleWifiWinQueryCountryValue(devKey, &countryName, country, &present);
            WdfRegistryClose(devKey);
            if (present && !countryValid)
                return STATUS_INVALID_PARAMETER;
            if (countryValid) {
                countryPinned = TRUE;
                countrySource = APPLE_WIFI_COUNTRY_SRC_REGISTRY;
            }
        }
        if (!countryValid && AppleWifiWinReadSystemCountry(country, &countrySource)) {
            countryValid = TRUE;
        }
    }
    /* Steps 2-3 were the FDO name and SDDL. The N1-11 build failed NDIS miniport
     * creation inside NetAdapterCreate (step 9, 0xC000000D) with them; the NDIS
     * FDO name is NetAdapterCx/NDIS state, so the driver no longer assigns one. */
    *Step = 3; status = NetDeviceInitConfig(Init); if (!NT_SUCCESS(status)) return status;
    /* WifiCx must be attached to the same device init, before the device exists;
     * it then owns the default station adapter's creation (see WifiCxInitialize). */
    status = WifiCxDeviceInitConfig(Init); if (!NT_SUCCESS(status)) return status;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = WifiPrepare; callbacks.EvtDeviceReleaseHardware = WifiRelease;
    callbacks.EvtDeviceD0Entry = WifiEnter; callbacks.EvtDeviceD0Exit = WifiExit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &callbacks);
    WDF_FDO_EVENT_CALLBACKS_INIT(&fdo); fdo.EvtDeviceFilterRemoveResourceRequirements = WifiFilterResources;
    WdfFdoInitSetEventCallbacks(Init, &fdo);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WIFI_DEVICE);
    *Step = 4; status = WdfDeviceCreate(&Init, &attributes, &device); if (!NT_SUCCESS(status)) return status;
    *Created = device;
    w = WifiGet(device); w->Bus.Device = device; w->Stopping = 1;
    KeInitializeSpinLock(&w->QueueLock); KeInitializeSpinLock(&w->DataLock);
    /* Timer defaults until WifiTuneLoad (prepare-hardware) reads the registry. */
    w->Tune.DataPollUs = WIFI_DATA_ACTIVE_US; w->Tune.DataIdleUs = WIFI_DATA_IDLE_US; w->Tune.DataHoldMs = WIFI_DATA_HOLD_MS;
    w->RoamScanStatus = (NTSTATUS)MAXULONG;
    CenFifoInitialize(&w->Tx); CenFifoInitialize(&w->Rx);
    RtlCopyMemory(w->Address, address, sizeof(address));
    w->CountryValid = countryValid;
    w->CountryPinned = countryPinned;
    w->CountrySource = countrySource;
    if (countryValid) {
        w->Country[0] = (UCHAR)country[0];
        w->Country[1] = (UCHAR)country[1];
        w->Country[2] = 1;
    } else {
        RtlZeroMemory(w->Country, sizeof(w->Country));
    }
    WifiScanRefreshChannels(w);
    /* Step 9 used to create the NetAdapter here. The station adapter is now
     * created by WifiCx's EvtWifiDeviceCreateAdapter after prepare-hardware. */
    *Step = 9; status = WifiCxInitialize(w, device); if (!NT_SUCCESS(status)) return status;
    *Step = 10; status = WdfDeviceCreateDeviceInterface(device, &control, NULL); if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchSequential);
    queue.EvtIoDeviceControl = WifiIoctl;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes); attributes.ExecutionLevel = WdfExecutionLevelPassive;
    *Step = 11; status = WdfIoQueueCreate(device, &queue, &attributes, &w->ControlQueue);
    if (!NT_SUCCESS(status)) return status;
    /* One-shot and passive, so KMDF accepts a high-resolution timer here
     * (TolerableDelay stays 0; only periodic passive timers are refused). */
    WDF_TIMER_CONFIG_INIT(&timer, WifiTimer); timer.AutomaticSerialization = FALSE;
    timer.UseHighResolutionTimer = TRUE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes); attributes.ParentObject = device;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    *Step = 12; status = WdfTimerCreate(&timer, &attributes, &w->Timer);
    if (!NT_SUCCESS(status)) return status;
    /* High-resolution DISPATCH_LEVEL timer for sub-ms RX/TX completion wakes. */
    WDF_TIMER_CONFIG_INIT(&timer, WifiDataTimer); timer.AutomaticSerialization = FALSE;
    timer.UseHighResolutionTimer = TRUE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes); attributes.ParentObject = device;
    attributes.ExecutionLevel = WdfExecutionLevelDispatch;
    *Step = 13; return WdfTimerCreate(&timer, &attributes, &w->DataTimer);
}
/* Start diagnostics (N1-11 Code31 / 0xC000000D): AppleCentauriWifiAddV1 =
 * {magic CWA1, failed step (WifiAddSteps), NTSTATUS}. Before WdfDeviceCreate
 * the record goes through the init's hardware key; afterwards the device's. */
NTSTATUS WifiAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init) {
    DECLARE_CONST_UNICODE_STRING(recordName, L"AppleCentauriWifiAddV1");
    ULONG step = 0, record[3]; WDFDEVICE device = NULL; WDFKEY key = NULL; NTSTATUS status, opened;
    status = WifiAddSteps(Driver, Init, &step, &device);
    record[0] = 0x31415743u; record[1] = NT_SUCCESS(status) ? 0 : step; record[2] = (ULONG)status;
    /* WdfDeviceCreate (step 4) consumes Init whether or not it succeeds. */
    opened = device ? WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE, KEY_READ | KEY_WRITE,
                                               WDF_NO_OBJECT_ATTRIBUTES, &key)
           : step < 4 ? WdfFdoInitOpenRegistryKey(Init, PLUGPLAY_REGKEY_DEVICE, KEY_READ | KEY_WRITE,
                                                  WDF_NO_OBJECT_ATTRIBUTES, &key)
                      : STATUS_UNSUCCESSFUL;
    if (NT_SUCCESS(opened)) {
        (void)WdfRegistryAssignValue(key, &recordName, REG_BINARY, sizeof(record), record);
        WdfRegistryClose(key);
    }
    return status;
}
NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Registry) {
    WDF_DRIVER_CONFIG config; WDF_DRIVER_CONFIG_INIT(&config, WifiAdd);
    return WdfDriverCreate(Driver, Registry, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
