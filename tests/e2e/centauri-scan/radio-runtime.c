/* SPDX-License-Identifier: MIT */
/* Actual radio code. Only OS time, transport MMIO and queues are modeled. */
#define CEN_FILE_ID 2
#include "../../../drivers/AppleCentauriWifi/CentauriWifi.h"
#include "replay.h"
static ULONGLONG Clock;
static VOID ReplaySystemTime(PLARGE_INTEGER Time) {
    Time->QuadPart = 130000000000000000ULL + Clock * 10000;
}
#undef KeQuerySystemTime
#define KeQuerySystemTime ReplaySystemTime
#include "../../../drivers/AppleCentauriWifi/CentauriWifiRadio.c"
static WDFFUNC WdfTable[512];
const WDFFUNC *WdfFunctions_01033 = WdfTable;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
static WIFI_DEVICE Device;
static UCHAR Window[0x1000000];
static USHORT Indices[4][1024];
static UCHAR Commands[128][128];
static ULONG CommandCount, Links, Delays;
static USHORT LastCommandHead;
static BOOLEAN AutoFirmware, AutoCancel;
static BOOLEAN AutoConnect, AllowTr25Message, PendingConnectEvent, PendingDisconnectEvent;
static USHORT AutoReplyStatus, AutoConnectEventStatus;
static ULONG AutoAcked, Tr25Messages;
static ULONG DiagnosticReads, CleanupWrites, ReadExec = 2, ReadIpc = 2;
BOOLEAN CommonCenHealthy(CEN_DEVICE *C);
ULONG CommonCenRaw(CEN_DEVICE *C, ULONG Offset);
ULONGLONG ReplayInterruptTime(void) { return Clock * 10000; }
ULONG ReplayRegisterRead(volatile ULONG *Register) {
    ++DiagnosticReads;
    return (PUCHAR)Register == Device.Bus.Bar + Device.Bus.ExecRegister ? ReadExec : ReadIpc;
}
VOID ReplayUnmapIoSpace(PVOID Base, SIZE_T Length) {
    UNREFERENCED_PARAMETER(Base);
    UNREFERENCED_PARAMETER(Length);
    ++CleanupWrites;
}

USHORT CenGet16(const VOID *P) {
    const UCHAR *p = P;
    return p[0] | (p[1] << 8);
}
ULONG CenGet32(const VOID *P) {
    const UCHAR *p = P;
    return CenGet16(p) | ((ULONG)CenGet16(p + 2) << 16);
}
VOID CenPut16(VOID *P, USHORT V) {
    UCHAR *p = P;
    p[0] = (UCHAR)V;
    p[1] = (UCHAR)(V >> 8);
}
VOID CenPut32(VOID *P, ULONG V) {
    CenPut16(P, (USHORT)V);
    CenPut16((UCHAR *)P + 2, (USHORT)(V >> 16));
}
VOID CenPut64(VOID *P, UINT64 V) {
    CenPut32(P, (ULONG)V);
    CenPut32((UCHAR *)P + 4, (ULONG)(V >> 32));
}
UINT64 CenNow(VOID) { return Clock; }
VOID CenDelay(ULONG Ms) {
    ++Delays;
    Clock += Ms;
    if (AutoFirmware) {
        if ((Device.ScanState.Phase == CenScanStartAck ||
             Device.ScanState.Phase == CenScanStopAck) &&
            AutoAcked != CommandCount) {
            ReplayReply(0, 0);
            AutoAcked = CommandCount;
        } else if (Device.ScanState.Phase == CenScanRunning) {
            ReplayEvent(0x80000030, 0);
        } else if (Device.ScanState.Phase == CenScanStopping) {
            ReplayEvent(0x80000005, 0);
        }
    } else if (AutoConnect) {
        if (AutoAcked != CommandCount) {
            ULONG cmd = CenGet32(Commands[CommandCount - 1] + 20);
            ReplayReply(AutoReplyStatus, 0);
            AutoAcked = CommandCount;
            if (!AutoReplyStatus && cmd == 131072)
                PendingConnectEvent = TRUE;
            else if (!AutoReplyStatus && cmd == 131073)
                PendingDisconnectEvent = TRUE;
        } else if (PendingConnectEvent) {
            PendingConnectEvent = FALSE;
            ReplayEvent(0x80000000, AutoConnectEventStatus);
        } else if (PendingDisconnectEvent) {
            PendingDisconnectEvent = FALSE;
            ReplayEvent(0x80000003, 0);
        }
    }
}
BOOLEAN CenHealthy(CEN_DEVICE *C) { return C->Lease && C->Running && !C->Faulted; }
ULONG CenRaw(CEN_DEVICE *C, ULONG Offset) {
    UNREFERENCED_PARAMETER(C);
    UNREFERENCED_PARAMETER(Offset);
    return 2;
}
USHORT CenRawIndex(CEN_DEVICE *C, ULONG A, USHORT R) {
    UNREFERENCED_PARAMETER(C);
    return Indices[A][R];
}
USHORT CenIndex(CEN_DEVICE *C, ULONG A, USHORT R) {
    UNREFERENCED_PARAMETER(C);
    return Indices[A][R];
}
VOID CenPublish(CEN_DEVICE *C, ULONG A, USHORT R, USHORT V) {
    UNREFERENCED_PARAMETER(C);
    Indices[A][R] = V;
}
VOID CenDoorbell(CEN_DEVICE *C, ULONG R, ULONG V) {
    UNREFERENCED_PARAMETER(C);
    UNREFERENCED_PARAMETER(R);
    UNREFERENCED_PARAMETER(V);
    if (Indices[3][1] != LastCommandHead) {
        ReplayCheck(CommandCount < 128, "bounded command transcript");
        if (CommandCount < 128)
            RtlCopyMemory(Commands[CommandCount++], Window + 0x600000 + LastCommandHead * 2048, 128);
        LastCommandHead = Indices[3][1];
    }
}
NTSTATUS CenMessage(CEN_DEVICE *C, const VOID *M, USHORT L) {
    const UCHAR *m = M;
    UNREFERENCED_PARAMETER(C);
    if (AllowTr25Message && m && L == 0x3e && m[0] == 1 && CenGet16(m + 4) == 25) {
        ++Tr25Messages;
        return STATUS_SUCCESS;
    }
    ReplayCheck(FALSE, "scan must not issue bootstrap messages");
    return STATUS_NOT_SUPPORTED;
}
VOID WifiLink(WIFI_DEVICE *W, BOOLEAN Connected) {
    ++Links;
    W->Connected = Connected;
}
VOID WifiDataLockAcquire(WIFI_DEVICE *W, PKIRQL Irql) { UNREFERENCED_PARAMETER(W); *Irql = 0; }
VOID WifiDataLockRelease(WIFI_DEVICE *W, KIRQL Irql) { UNREFERENCED_PARAMETER(W); UNREFERENCED_PARAMETER(Irql); }
VOID CenFifoClear(CEN_FIFO *Q) { Q->Read = Q->Write = 0; }
BOOLEAN CenFifoPush(CEN_FIFO *Q, const VOID *P, ULONG L) {
    ULONG next = (Q->Write + 1) % CEN_FIFO_COUNT;
    if (next == Q->Read || L > CEN_MAX_PACKET)
        return FALSE;
    Q->Packets[Q->Write].Length = L;
    RtlCopyMemory(Q->Packets[Q->Write].Bytes, P, L);
    Q->Write = next;
    return TRUE;
}
BOOLEAN CenFifoPeek(CEN_FIFO *Q, CEN_PACKET *P) {
    if (Q->Read == Q->Write)
        return FALSE;
    *P = Q->Packets[Q->Read];
    return TRUE;
}
VOID CenFifoPop(CEN_FIFO *Q) {
    if (Q->Read != Q->Write)
        Q->Read = (Q->Read + 1) % CEN_FIFO_COUNT;
}
static SIZE_T NTAPI Compare(const VOID *A, const VOID *B, SIZE_T N) {
    SIZE_T i;
    for (i = 0; i < N && ((const UCHAR *)A)[i] == ((const UCHAR *)B)[i]; ++i) {
    }
    return i;
}
SIZE_T(NTAPI *__imp_RtlCompareMemory)(const VOID *, const VOID *, SIZE_T) = Compare;
WIFI_DEVICE *ReplayReset(BOOLEAN Connected) {
    RtlZeroMemory(&Device, sizeof(Device));
    RtlZeroMemory(Window, sizeof(Window));
    RtlZeroMemory(Indices, sizeof(Indices));
    RtlZeroMemory(Commands, sizeof(Commands));
    Clock = 100;
    Links = Delays = CommandCount = LastCommandHead = Tr25Messages = 0;
    AutoConnect = AllowTr25Message = PendingConnectEvent = PendingDisconnectEvent = FALSE;
    AutoReplyStatus = AutoConnectEventStatus = 0;
    DiagnosticReads = CleanupWrites = 0;
    ReadExec = ReadIpc = 2;
    Device.Ready = Device.Bus.Running = TRUE;
    Device.Connected = Device.UsedSession = Connected;
    /* A connected station has been through WifiPortAssociated: the gate passes
     * EAPOL only until the port is authorized. Windows already holds the
     * association result, so RxHold has been released. */
    Device.Port = Connected ? CenPortEapolOnly : CenPortClosed;
    Device.Bus.Lease = &Device;
    Device.Bus.Function = CEN_ALPHA;
    Device.Bus.Bar = (PUCHAR)(ULONG_PTR)0xb80200000ULL;
    Device.Bus.BarLength = 0x4000;
    Device.Bus.ExecRegister = 8;
    Device.Bus.IpcRegister = 12;
    Device.Bus.Window.Va = Window;
    Device.Bus.Window.DeviceAddress = 0x10000000;
    Device.Bus.Window.Length = sizeof(Window);
    Device.RxPost[2] = 191;
    Device.RxPost[3] = 95;
    Device.RxPost[4] = 191;
    return &Device;
}
/* Firmware that takes a channel list and names (Rev 92 and later). */
VOID ReplayNamedFirmware(VOID) {
    Device.Bus.Platform.Header.Size = sizeof(Device.Bus.Platform);
    Device.Bus.Platform.FirmwareRevision = WIFI_JOIN_V2_MIN_REVISION;
    Device.ScanChannelCount = 1;
    Device.ScanChannels[0].channel = 6;
}
CEN_SCAN_STATE *ReplayScan(VOID) { return &Device.ScanState; }
ULONG ReplayCount(VOID) { return Device.Scan.Count; }
ULONG ReplayLinks(VOID) { return Links; }
ULONG ReplayDelays(VOID) { return Delays; }
BOOLEAN ReplayConnected(VOID) { return Device.Connected; }
BOOLEAN ReplayFaulted(VOID) { return Device.Bus.Faulted; }
ULONG ReplayDiagnosticReads(VOID) { return DiagnosticReads; }
static BOOLEAN FailedQuiesce(PVOID Lease) {
    UNREFERENCED_PARAMETER(Lease);
    return FALSE;
}
static VOID UnexpectedFree(PVOID Lease, CEN_DMA *Buffer) {
    UNREFERENCED_PARAMETER(Lease);
    UNREFERENCED_PARAMETER(Buffer);
    ++CleanupWrites;
}
static VOID UnexpectedRelease(PVOID Lease) {
    UNREFERENCED_PARAMETER(Lease);
    ++CleanupWrites;
}
VOID ReplayQuiesceFailure(ULONG CachedExec) {
    CEN_DEVICE *c = &Device.Bus;
    ULONG record[8], reads, firstSite;
    if (CachedExec) {
        ReadExec = CachedExec;
        ReplayCheck(!CommonCenHealthy(c) && c->FaultRegsValid && c->FaultExec == CachedExec &&
                        c->FaultIpc == 0xBADC0DE2u && DiagnosticReads == 1,
                    "unhealthy exec is retained without reading IPC on the failed link");
    }
    reads = DiagnosticReads;
    firstSite = c->FaultSite;
    c->Platform.Quiesce = FailedQuiesce;
    c->Platform.Free = UnexpectedFree;
    c->Platform.Release = UnexpectedRelease;
    c->Context.Token = c->Window.Token = &Device;
    c->Published = TRUE;
    ReplayCheck(CenRelease(c) == STATUS_DEVICE_HARDWARE_ERROR && c->Faulted && !c->Running,
                "production release reports platform quiesce failure without successful teardown");
    ReplayCheck(DiagnosticReads == reads,
                "quiesce failure reporting performs no fresh diagnostic MMIO");
    ReplayCheck(!CleanupWrites && c->Lease == &Device && c->Context.Token == &Device &&
                    c->Window.Token == &Device && c->Bar == (PUCHAR)(ULONG_PTR)0xb80200000ULL && c->Published,
                "failed quiesce quarantines lease allocations and mapping");
    ReplayCheck(CachedExec ? (c->FaultRegsValid && c->FaultExec == CachedExec &&
                             c->FaultIpc == 0xBADC0DE2u && c->FaultSite == firstSite)
                       : (!c->FaultRegsValid && c->FaultExec == 0xBADC0DE2u && c->FaultIpc == 0xBADC0DE2u),
                "first-fault registers preserve a valid cache or explicitly remain unavailable");
    ReplayCheck(CommonCenRaw(c, c->ExecRegister) == 0xBADC0DE2u &&
                    CommonCenRaw(c, c->IpcRegister) == 0xBADC0DE2u && DiagnosticReads == reads,
                "later fault telemetry does not retry unsafe MMIO");
    firstSite = c->FaultSite;
    CenFaultAt(c, STATUS_IO_TIMEOUT, 0xfeed);
    ReplayCheck(c->FaultSite == firstSite && c->FaultStatus == STATUS_DEVICE_HARDWARE_ERROR &&
                    c->LastError == STATUS_DEVICE_HARDWARE_ERROR && DiagnosticReads == reads,
                "subsequent errors preserve the original fault without MMIO");
    record[0] = c->FaultSite; record[1] = (ULONG)c->FaultStatus; record[2] = c->FaultCount;
    record[3] = c->FaultRegsValid; record[4] = c->FaultExec; record[5] = c->FaultIpc;
    record[6] = DiagnosticReads; record[7] = CleanupWrites;
    ReplayHex("fault-diagnostics", (const UCHAR *)record, sizeof(record));
}
VOID ReplayStopping(VOID) { Device.Stopping = 1; }
VOID ReplayLoseLease(VOID) {
    Device.Bus.Lease = NULL;
    Device.Bus.LastError = STATUS_SUCCESS;
}
VOID ReplayTime(ULONGLONG Now) { Clock = Now; }
ULONG ReplayCommandCount(VOID) { return CommandCount; }
const UCHAR *ReplayCommand(ULONG I) { return I < CommandCount ? Commands[I] : NULL; }
static VOID Packet(USHORT Ring, ULONG Id, USHORT Sequence, USHORT Status, const UCHAR *Payload,
                   USHORT Size) {
    USHORT slot = Device.RxNext[Ring];
    UCHAR *p = Window + ControlBuffers[Ring] + slot * 2048;
    RtlZeroMemory(p, 2048);
    CenPut16(p + 14, Status);
    CenPut16(p + 16, Size + 24);
    CenPut16(p + 18, Sequence);
    CenPut32(p + 20, Id);
    if (Size)
        RtlCopyMemory(p + 24, Payload, Size);
    Window[ControlTr(Ring) + slot * 16 + 15] |= 4;
}
VOID ReplayReply(USHORT Status, LONG Delta) {
    const UCHAR *p = Commands[CommandCount - 1];
    Packet(2, CenGet32(p + 20), (USHORT)(CenGet16(p + 18) + Delta), Status, NULL, 0);
    Indices[1][1] = Indices[3][1];
}
VOID ReplayReplyThenStale(VOID) {
    USHORT slot = Device.RxNext[2];
    ReplayReply(0, 0);
    Device.RxNext[2] = (USHORT)((slot + 1) % 192);
    ReplayReply(0, 1);
    Device.RxNext[2] = slot;
}
NTSTATUS ReplayLegacyScan(VOID) { return WifiScan(&Device, NULL); }
/* The join is built here with the production CEN_WIFI_JOIN (BSSID and SSID
 * only). TR25 bootstrap messages stay countable so a keyless join that opens
 * TR25 is reported by ReplayTr25Messages() rather than as a scan error. */
NTSTATUS ReplayConnect(const UCHAR *Bssid, UCHAR SsidLength, const UCHAR *Ssid,
                       USHORT ConnectEventStatus) {
    CEN_WIFI_JOIN join;
    NTSTATUS status;
    RtlZeroMemory(&join, sizeof(join));
    RtlCopyMemory(join.Bssid, Bssid, sizeof(join.Bssid));
    join.SsidLength = SsidLength;
    RtlCopyMemory(join.Ssid, Ssid, SsidLength <= sizeof(join.Ssid) ? SsidLength : sizeof(join.Ssid));
    Device.DataReady = TRUE;
    AutoConnect = AllowTr25Message = TRUE;
    AutoReplyStatus = 0;
    AutoConnectEventStatus = ConnectEventStatus;
    PendingConnectEvent = PendingDisconnectEvent = FALSE;
    AutoAcked = CommandCount;
    status = WifiConnect(&Device, &join);
    AutoConnect = AllowTr25Message = FALSE;
    return status;
}
BOOLEAN ReplayPortClosed(VOID) { return Device.Port == CenPortClosed && !Device.RxHold; }
BOOLEAN ReplayPortEapolOnly(VOID) { return Device.Port == CenPortEapolOnly; }
NTSTATUS ReplayDisconnect(VOID) { return WifiDisconnect(&Device); }
NTSTATUS ReplayDisconnectAuto(USHORT ReplyStatus) {
    NTSTATUS status;
    AutoConnect = TRUE;
    AutoReplyStatus = ReplyStatus;
    PendingConnectEvent = PendingDisconnectEvent = FALSE;
    AutoAcked = CommandCount;
    status = WifiDisconnect(&Device);
    AutoConnect = FALSE;
    return status;
}
ULONG ReplayTr25Messages(VOID) { return Tr25Messages; }
ULONG ReplayKnownCount(VOID) { return Device.KnownCount; }
BOOLEAN ReplayReady(VOID) { return Device.Ready; }
BOOLEAN ReplayUsedSession(VOID) { return Device.UsedSession; }
static BOOLEAN NTAPI IsCanceled(PWDF_DRIVER_GLOBALS Globals, WDFREQUEST Request) {
    UNREFERENCED_PARAMETER(Globals);
    ReplayCheck(Request == (WDFREQUEST)1, "actual WDF cancellation dispatch preserves request");
    return AutoCancel && Clock >= 102;
}
NTSTATUS ReplayLegacyRun(BOOLEAN Cancel) {
    WdfTable[WdfRequestIsCanceledTableIndex] = (WDFFUNC)IsCanceled;
    AutoFirmware = TRUE;
    AutoCancel = Cancel;
    AutoAcked = 0;
    NTSTATUS status = WifiScan(&Device, (WDFREQUEST)1);
    AutoFirmware = FALSE;
    return status;
}
VOID ReplayEvent(ULONG Id, USHORT Status) {
    Packet(3, Id, 0, Status, NULL, 0);
    ReplayHex("aci-event", Window + ControlBuffers[3] + Device.RxNext[3] * 2048, 24);
}
VOID ReplayFrame(const UCHAR *Frame, ULONG Size) {
    UCHAR payload[2024];
    RtlZeroMemory(payload, sizeof(payload));
    payload[0x16] = (UCHAR)-60;
    payload[0x17] = (UCHAR)-72;
    if (Size > 1928)
        Size = 1928;
    RtlCopyMemory(payload + 96, Frame, Size);
    Packet(4, 0, 0, 0, payload, (USHORT)(Size + 96));
}
VOID ReplayEraseRx(VOID) { RtlZeroMemory(Window + 0x700000, 192 * 2048); }
NTSTATUS ReplayPoll(VOID) { return WifiPoll(&Device); }
BOOLEAN ReplayData(VOID) {
    UCHAR *d = Window + 0x240000;
    CEN_PACKET p;
    Device.DataReady = TRUE;
    Indices[3][12] = 127;
    Indices[1][12] = 127;
    Indices[0][207] = 1;
    CenPut32(d, 12u << 16);
    CenPut16(d + 4, 1);
    CenPut16(d + 6, 64);
    for (ULONG i = 0; i < 64; ++i)
        Window[0xe00000 + i] = (UCHAR)i;
    /* Ethertype 0x888e: the frame a connected, not yet authorized port passes. */
    Window[0xe00000 + 12] = 0x88;
    Window[0xe00000 + 13] = 0x8e;
    return NT_SUCCESS(WifiPoll(&Device)) && CenFifoPeek(&Device.Rx, &p) && p.Length == 64 &&
           p.Bytes[12] == 0x88 && p.Bytes[13] == 0x8e && p.Bytes[63] == 63;
}
