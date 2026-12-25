/* SPDX-License-Identifier: MIT */
#include <ntddk.h>
#define NDIS_MINIPORT_DRIVER 1
#define NDIS680_MINIPORT 1
#define NDIS_WDM 1
// WDK dependency order is significant.
#include <ndis.h>

#include <dot11wificxintf.h>
#include <dot11wificxtypes.hpp>

#include <TlvGeneratorParser.hpp>

#include "../../../drivers/AppleCentauriWifi/CentauriWifiIoctl.h"
#include "../../../drivers/AppleCentauriWifi/CentauriWifiScan.h"
#include "../../../drivers/AppleCentauriWifi/CentauriWifiWdi.h"
#include "replay.h"
extern "C" ULONGLONG ReplaySemihost(ULONGLONG, const void *);
static ULONG Failures;
extern "C" void *memset(void *P, int V, size_t N) {
    volatile UCHAR *p = (volatile UCHAR *)P;
    while (N--)
        *p++ = (UCHAR)V;
    return P;
}
extern "C" void *memcpy(void *D, const void *S, size_t N) {
    UCHAR *d = (UCHAR *)D;
    const UCHAR *s = (const UCHAR *)S;
    while (N--)
        *d++ = *s++;
    return D;
}
extern "C" int memcmp(const void *A, const void *B, size_t N) {
    const UCHAR *a = (const UCHAR *)A, *b = (const UCHAR *)B;
    while (N--) {
        if (*a != *b)
            return *a - *b;
        ++a;
        ++b;
    }
    return 0;
}
static UCHAR Pool[0x100000];
static SIZE_T PoolUsed;
static PVOID Allocations[2048];
static ULONG AllocCount, LiveAlloc, BadFree;
static LONG FailAfter = -1;
static PVOID NTAPI Alloc(POOL_FLAGS F, SIZE_T N, ULONG T) {
    (void)F;
    (void)T;
    N = (N + 15) & ~(SIZE_T)15;
    if (FailAfter == 0)
        return NULL;
    if (FailAfter > 0)
        --FailAfter;
    if (N > sizeof(Pool) - PoolUsed)
        return NULL;
    PVOID p = Pool + PoolUsed;
    PoolUsed += N;
    memset(p, 0, N);
    if (AllocCount >= 2048)
        return NULL;
    Allocations[AllocCount++] = p;
    ++LiveAlloc;
    return p;
}
static VOID NTAPI Free(PVOID P, ULONG T) {
    (void)T;
    for (ULONG i = 0; i < AllocCount; ++i)
        if (Allocations[i] == P) {
            Allocations[i] = NULL;
            --LiveAlloc;
            return;
        }
    ++BadFree;
}
extern "C" {
PVOID(NTAPI *__imp_ExAllocatePool2)(POOL_FLAGS, SIZE_T, ULONG) = Alloc;
VOID(NTAPI *__imp_ExFreePoolWithTag)(PVOID, ULONG) = Free;
ULONGLONG __security_cookie = 0xfeedface12345678ULL;
}
extern "C" VOID ReplayPrint(const char *Text) { ReplaySemihost(4, Text); }
extern "C" VOID ReplayCheck(BOOLEAN Yes, const char *Name) {
    ReplayPrint(Yes ? "PASS " : "FAIL ");
    ReplayPrint(Name);
    ReplayPrint("\n");
    if (!Yes)
        ++Failures;
}
extern "C" VOID ReplayHex(const char *Name, const UCHAR *Data, ULONG Size) {
    static const char digits[] = "0123456789abcdef";
    ReplayPrint("WIRE ");
    ReplayPrint(Name);
    ReplayPrint(" ");
    for (ULONG i = 0; i < Size; ++i) {
        char s[3] = {digits[Data[i] >> 4], digits[Data[i] & 15], 0};
        ReplayPrint(s);
    }
    ReplayPrint("\n");
}
extern "C" VOID ReplayExit(void) {
    ULONGLONG value[2] = {0x20026, Failures ? 1ULL : 0ULL};
    ReplayPrint(Failures ? "RESULT FAIL\n" : "RESULT PASS\n");
    ReplaySemihost(0x20, value);
}
extern "C" void ReplayUnexpectedRuntime(void) {
    ReplayCheck(FALSE, "unexpected runtime exception or cookie failure");
    ReplayExit();
}
enum ScanVariant {
    Wildcard, DirectedSsid, DwellHint, ActiveOnly, VendorIe, PassiveOnly,
    RepeatUntilCancelled, SpecificBssid, ChannelHint, ShortDeadline, ZeroDeadline
};
static UCHAR *Request(ULONG *Size, ULONG Variant = Wildcard) {
    WDI_SCAN_PARAMETERS p;
    TLV_CONTEXT c = {0, WDI_VERSION_LATEST};
    memset(p.BSSID.Address, 0xff, 6);
    p.ScanModeParameters.ScanRepeatCount = 1;
    p.ScanModeParameters.AllowedScanType = WDI_SCAN_TYPE_AUTO;
    p.ScanModeParameters.LiveUpdatesNeeded = 1;
    p.DwellTime.MaximumScanTime = 30000;
    WDI_SSID ssid;
    UCHAR name[] = {'N', '1'};
    p.SSIDList.ElementCount = 1;
    p.SSIDList.pElements = &ssid;
    p.SSIDList.MemoryInternallyAllocated = FALSE;
    if (Variant == DirectedSsid) {
        ssid.ElementCount = 2;
        ssid.pElements = name;
        ssid.MemoryInternallyAllocated = FALSE;
        p.SSIDList.ElementCount = 1;
        p.SSIDList.pElements = &ssid;
        p.SSIDList.MemoryInternallyAllocated = FALSE;
    }
    if (Variant == DwellHint)
        p.DwellTime.ActiveChannelDwellTime = 110;
    if (Variant == ActiveOnly)
        p.ScanModeParameters.AllowedScanType = WDI_SCAN_TYPE_ACTIVE_ONLY;
    if (Variant == VendorIe) {
        p.Optional.VendorIEs_IsPresent = TRUE;
        p.VendorIEs.pElements = name;
        p.VendorIEs.ElementCount = 2;
        p.VendorIEs.MemoryInternallyAllocated = FALSE;
    }
    if (Variant == PassiveOnly)
        p.ScanModeParameters.AllowedScanType = WDI_SCAN_TYPE_PASSIVE_ONLY;
    if (Variant == RepeatUntilCancelled)
        p.ScanModeParameters.ScanRepeatCount = 0;
    if (Variant == SpecificBssid)
        p.BSSID.Address[0] = 2;
    WDI_SCAN_BAND_CHANNEL_LIST_CONTAINER band;
    WDI_CHANNEL_NUMBER channel = 6;
    if (Variant == ChannelHint) {
        band.BandID = WDI_BAND_ID_2400;
        band.ChannelList.ElementCount = 1;
        band.ChannelList.pElements = &channel;
        band.ChannelList.MemoryInternallyAllocated = FALSE;
        p.Optional.BandChannelList_IsPresent = TRUE;
        p.BandChannelList.ElementCount = 1;
        p.BandChannelList.pElements = &band;
        p.BandChannelList.MemoryInternallyAllocated = FALSE;
    }
    if (Variant == ShortDeadline)
        p.DwellTime.MaximumScanTime = 1000;
    if (Variant == ZeroDeadline)
        p.DwellTime.MaximumScanTime = 0;
    UCHAR *data = NULL;
    NDIS_STATUS s = GenerateWdiTaskScanToIhv(&p, sizeof(WDI_MESSAGE_HEADER), &c, Size, &data);
    ReplayCheck(s == NDIS_STATUS_SUCCESS, "real WDK generated scan request");
    if (s != NDIS_STATUS_SUCCESS) {
        ReplayHex("wdk-error", (UCHAR *)&s, 4);
        ReplayExit();
    }
    if (s == NDIS_STATUS_SUCCESS) {
        WDI_MESSAGE_HEADER h = {3, 0, 0, 0x12345678, 0};
        memcpy(data, &h, sizeof(h));
    }
    return data;
}
static NTSTATUS Begin(struct _WIFI_DEVICE *W, ULONG Variant = 0) {
    ULONG size = 0;
    UCHAR *request = Request(&size, Variant);
    if (!request)
        return STATUS_UNSUCCESSFUL;
    ReplayHex("windows-scan-request", request, size);
    NTSTATUS s = WifiScanBeginWindows(W, request, size, WDI_VERSION_LATEST);
    FreeGenerated(request);
    return s;
}
static NTSTATUS Ack(struct _WIFI_DEVICE *W) {
    ReplayReply(0, 0);
    ReplayPoll();
    return WifiScanStep(W);
}
static NTSTATUS Event(struct _WIFI_DEVICE *W, ULONG Id, USHORT S = 0) {
    ReplayEvent(Id, S);
    ReplayPoll();
    return WifiScanStep(W);
}
static NTSTATUS CompleteChunk(struct _WIFI_DEVICE *W) {
    Ack(W);
    for (ULONG i = 0; i < 8; ++i)
        Event(W, 0x80000030);
    Ack(W);
    return Event(W, 0x80000005);
}
static ULONG Frame(UCHAR *p, UCHAR Id, BOOLEAN Probe) {
    memset(p, 0, 128);
    p[0] = Probe ? 0x50 : 0x80;
    p[16] = 2;
    p[21] = Id;
    p[24] = 0xef;
    p[25] = 0xbe;
    p[26] = 0xad;
    p[27] = 0xde;
    p[32] = 100;
    p[34] = 0x11;
    const UCHAR ies[] = {0, 4, 'T', 'e', 's', 't', 3, 1, 6, 48, 20, 1,   0, 0, 15, 172,
                         4, 1, 0,   0,   15,  172, 4, 1, 0, 0,  15, 172, 2, 0, 0};
    memcpy(p + 36, ies, sizeof(ies));
    return 36 + sizeof(ies);
}
static void CheckBss(const CEN_SCAN_BSS *Bss, BOOLEAN Probe) {
    UCHAR *wire = NULL;
    ULONG size = 0;
    TLV_CONTEXT context = {0, WDI_VERSION_LATEST};
    NTSTATUS s = WifiScanEncodeWindowsBss(Bss, 3, FALSE, WDI_VERSION_LATEST, &wire, &size);
    ReplayCheck(NT_SUCCESS(s), "encode BSS with actual WDK generator");
    if (!NT_SUCCESS(s))
        return;
    ReplayHex(Probe ? "probe-indication" : "beacon-indication", wire, size);
    WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS p;
    NDIS_STATUS ns = ParseWdiIndicationBssEntryListFromIhv(size - 16, wire + 16, &context, &p);
    WDI_MESSAGE_HEADER h;
    memcpy(&h, wire, 16);
    BOOLEAN good = ns == NDIS_STATUS_SUCCESS && h.PortId == 3 && h.TransactionId == 0 &&
                   p.DeviceDescriptor.ElementCount == 1;
    if (good) {
        auto &e = p.DeviceDescriptor.pElements[0];
        auto &f = Probe ? e.ProbeResponseFrame : e.BeaconFrame;
        good = Bss->FrameLength >= 36 && f.ElementCount == Bss->FrameLength - 24 &&
               f.ElementCount >= 18 &&
               !memcmp(f.pElements, Bss->Frame + 24, f.ElementCount) &&
               f.pElements[0] == 0xef && f.pElements[1] == 0xbe &&
               f.pElements[2] == 0xad && f.pElements[3] == 0xde &&
               f.pElements[8] == 100 && f.pElements[10] == 0x11 &&
               f.pElements[12] == 0 && f.pElements[13] == 4 &&
               !memcmp(f.pElements + 14, "Test", 4) && e.SignalInfo.RSSI == -60 &&
               e.EntryAgeInfo.HostTimeStamp == 130000000001000000ULL &&
               e.ChannelInfo.ChannelNumber == 6 &&
                e.ChannelInfo.BandId ==
                    (Bss->Bss.Band ? WDI_BAND_ID_5000 : WDI_BAND_ID_2400) &&
               e.Optional.ProbeResponseFrame_IsPresent == Probe &&
               e.Optional.BeaconFrame_IsPresent == !Probe;
    }
    ReplayCheck(good, "WDK decoded BSS preserves 802.11 body, SSID IE, timestamp, RSSI and identities");
    CleanupParsedWdiIndicationBssEntryListFromIhv(&p);
    WifiScanFreeWindowsMessage(wire);
}
static void CheckBssBounds(const CEN_SCAN_BSS *Valid) {
    CEN_SCAN_BSS bad = *Valid;
    UCHAR *wire = NULL;
    ULONG size = 0;
    bad.FrameLength = 35;
    ReplayCheck(WifiScanEncodeWindowsBss(&bad, 3, FALSE, WDI_VERSION_LATEST, &wire, &size) ==
                    STATUS_INVALID_PARAMETER && !wire && !size,
                "short BSS frame rejected before body slice");
    bad = *Valid;
    bad.ProbeResponse = !bad.ProbeResponse;
    ReplayCheck(WifiScanEncodeWindowsBss(&bad, 3, FALSE, WDI_VERSION_LATEST, &wire, &size) ==
                    STATUS_INVALID_PARAMETER && !wire && !size,
                "subtype/flag mismatch rejected before body slice");
    bad = *Valid;
    bad.Frame[1] = 0x80; /* +HTC Order bit alters MAC header length */
    ReplayCheck(WifiScanEncodeWindowsBss(&bad, 3, FALSE, WDI_VERSION_LATEST, &wire, &size) ==
                    STATUS_INVALID_PARAMETER && !wire && !size,
                "non-24-byte MAC header flags rejected before body slice");
}
static void CheckCompletion(NDIS_STATUS Expected) {
    UCHAR *wire = NULL;
    ULONG size = 0;
    NTSTATUS s = WifiScanEncodeWindowsComplete(ReplayScan(), WDI_VERSION_LATEST, &wire, &size);
    ReplayCheck(NT_SUCCESS(s), "actual WDK completion generated");
    if (!NT_SUCCESS(s))
        return;
    WDI_MESSAGE_HEADER h;
    memcpy(&h, wire, 16);
    ReplayCheck(h.PortId == 3 && h.TransactionId == 0x12345678 && h.Status == Expected,
                "completion identity and true final status");
    ReplayHex("scan-completion", wire, size);
    WifiScanFreeWindowsMessage(wire);
}
extern "C" void CenScanReplayMain(void) {
    struct _WIFI_DEVICE *w = ReplayReset(TRUE);
    UCHAR frame[128];
    ULONG len = Frame(frame, 1, FALSE);
    ReplayCheck(ReplayLegacyScan() == STATUS_INVALID_DEVICE_STATE && !ReplayCommandCount() &&
                    ReplayConnected(),
                "blocking legacy IOCTL refuses connected scan without mutation");
    NTSTATUS first = Begin(w);
    ReplayCheck(first == STATUS_PENDING, "Windows request starts asynchronously while connected");
    if (first != STATUS_PENDING) {
        ReplayHex("begin-error", (UCHAR *)&first, 4);
        ReplayExit();
    }
    ReplayCheck(Begin(w) == STATUS_DEVICE_BUSY && ReplayCommandCount() == 1,
                "second task publishes no command");
    ReplayFrame(frame, len);
    ReplayPoll();
    ReplayEraseRx();
    ReplayCheck(ReplayCount() == 1 && !memcmp(ReplayScan()->Entries[0].Frame, frame, len),
                "frame owned after receive slot reuse");
    CheckBss(&ReplayScan()->Entries[0], FALSE);
    CheckBssBounds(&ReplayScan()->Entries[0]);
    len = Frame(frame, 1, TRUE);
    ReplayFrame(frame, len);
    ReplayPoll();
    CheckBss(&ReplayScan()->Entries[0], TRUE);
    ReplayCheck(ReplayData(), "actual radio data drain continues during scan (EAPOL through the associated gate)");
    for (ULONG chunk = 0; chunk < 3; ++chunk) {
        NTSTATUS s = CompleteChunk(w);
        ReplayCheck(s == (chunk == 2 ? STATUS_SUCCESS : STATUS_PENDING),
                    "three-chunk scan progresses only after stop and event");
    }
    ReplayCheck(ReplayConnected() && ReplayLinks() == 0 && ReplayDelays() == 0,
                "scan retains connection and never sleeps in step");
    ReplayCheck(ReplayCommandCount() == 6, "exactly three start and three stop commands");
    for (ULONG i = 0; i < 6; ++i) {
        const UCHAR *p = ReplayCommand(i);
        UCHAR expected[] = {1, 0, 0, 0x80, 0, 2, 0, 0x10, 40, 0, 40, 0, 110, 0};
        expected[0] = (UCHAR)(i / 2 + 1);
        ReplayCheck(p && p[20] == (i % 2 ? 1 : 15) && p[22] == 1 &&
                        (i % 2 || !memcmp(p + 24, expected, 14)),
                    "wire command follows pinned Linux recipe");
        ReplayHex("aci-command", p, i % 2 ? 24 : 38);
    }
    CheckCompletion(NDIS_STATUS_SUCCESS);
    const ULONG unsupported[] = {DirectedSsid, VendorIe, PassiveOnly, RepeatUntilCancelled, ZeroDeadline};
    for (ULONG variant : unsupported) {
        w = ReplayReset(FALSE);
        ReplayCheck(Begin(w, variant) == STATUS_NOT_SUPPORTED && !ReplayCommandCount(),
                    "unsupported scan obligation rejected before ACI");
    }
    /* Rev 92 firmware: a name Windows asks for goes out as a directed probe,
     * a passive request marks every channel passive, and the stop names the scan. */
    const ULONG rev92[] = {DirectedSsid, PassiveOnly, Wildcard};
    for (ULONG variant : rev92) {
        w = ReplayReset(FALSE);
        ReplayNamedFirmware();
        NTSTATUS status = Begin(w, variant);
        const UCHAR *p = ReplayCommand(0);
        static const UCHAR name[] = {2, 1, 4, 0, 5, 2, 'N', '1'};
        ULONG size = p ? (ULONG)(p[16] | p[17] << 8) : 0;
        ReplayCheck(status == STATUS_PENDING && p && p[20] == 15 && p[22] == 1,
                    "Rev 92 scan starts with the channel-list command");
        if (!p || size > 128) continue;
        ReplayHex("aci-named-scan", p, size);
        BOOLEAN named = size == 24 + 14 + 9 + 9 + sizeof(name) && p[26] == 1 && !memcmp(p + size - sizeof(name), name, sizeof(name));
        ReplayCheck(named == (variant == DirectedSsid), "only a named request carries a directed probe for that name");
        ReplayCheck(p[43] == 6 && ((p[44] & 0x10) != 0) == (variant == PassiveOnly), "passive request marks the channel passive");
        Ack(w);
        Event(w, 0x80000030);
        Ack(w);
        const UCHAR *q = ReplayCommand(1);
        ReplayCheck(q && q[20] == 1 && q[22] == 1 && q[16] == 25 && q[24] == p[24], "stop names the scan it ends");
    }
    const ULONG hints[] = {DwellHint, ChannelHint};
    for (ULONG variant : hints) {
        w = ReplayReset(FALSE);
        NTSTATUS status = Begin(w, variant);
        ReplayCheck(status == STATUS_PENDING && ReplayCommandCount() == 1,
                    "Windows scan hints start the wildcard firmware fallback");
        if (status != STATUS_PENDING)
            continue;
        for (ULONG chunk = 0; chunk < 3; ++chunk)
            status = CompleteChunk(w);
        ReplayCheck(status == STATUS_SUCCESS && ReplayCommandCount() == 6 &&
                        !ReplayConnected() && !ReplayLinks() && !ReplayDelays(),
                    "hinted scan completes all chunks without link changes or sleeps");
        for (ULONG i = 0; i < 6; ++i) {
            const UCHAR *p = ReplayCommand(i);
            UCHAR expected[] = {1, 0, 0, 0x80, 0, 2, 0, 0x10, 40, 0, 40, 0, 110, 0};
            expected[0] = (UCHAR)(i / 2 + 1);
            ReplayCheck(p && p[20] == (i % 2 ? 1 : 15) && p[22] == 1 &&
                            (i % 2 || !memcmp(p + 24, expected, 14)),
                        "scan hints preserve the pinned wildcard wire recipe");
            ReplayHex("aci-policy-command", p, i % 2 ? 24 : 38);
        }
        CheckCompletion(NDIS_STATUS_SUCCESS);
    }
    w = ReplayReset(FALSE);
    ReplayCheck(Begin(w, ShortDeadline) == STATUS_PENDING,
                "short OS deadline starts a bounded scan");
    Ack(w);
    ReplayTime(1100);
    ReplayCheck(WifiScanStep(w) == STATUS_PENDING &&
                    ReplayScan()->Phase == CenScanStopAck && ReplayCommandCount() == 2,
                "OS deadline initiates stop without extending to four seconds");
    Ack(w);
    ReplayCheck(Event(w, 0x80000005) == STATUS_IO_TIMEOUT && !ReplayFaulted(),
                "OS deadline completes with a proven stop and timeout");
    CheckCompletion(NDIS_STATUS_FAILURE);
    w = ReplayReset(FALSE);
    ULONG size;
    UCHAR *r = Request(&size);
    ReplayCheck(WifiScanBeginWindows(w, r, size - 1, WDI_VERSION_LATEST) ==
                        STATUS_INVALID_PARAMETER &&
                    !ReplayCommandCount(),
                "truncated actual TLV rejected without command");
    FreeGenerated(r);
    w = ReplayReset(FALSE);
    r = Request(&size);
    FailAfter = 0;
    ReplayCheck(WifiScanBeginWindows(w, r, size, WDI_VERSION_LATEST) == STATUS_INVALID_PARAMETER &&
                    !ReplayCommandCount(),
                "WDK parser allocation failure has no ACI side effect");
    FailAfter = -1;
    FreeGenerated(r);
    w = ReplayReset(FALSE);
    Begin(w);
    ReplayReply(0, 1);
    ReplayPoll();
    ReplayCheck(WifiScanStep(w) == STATUS_PENDING && ReplayScan()->Phase == CenScanStartAck,
                "stale sequence cannot acknowledge command");
    Ack(w);
    ReplayCheck(ReplayScan()->Phase == CenScanRunning, "correct sequence advances command");
    w = ReplayReset(FALSE);
    Begin(w);
    ReplayReplyThenStale();
    ReplayPoll();
    WifiScanStep(w);
    ReplayCheck(ReplayScan()->Phase == CenScanRunning,
                "expected ack survives following stale reply in same drain");
    w = ReplayReset(FALSE);
    Begin(w);
    ReplayTime(1600);
    ReplayCheck(WifiScanStep(w) == STATUS_IO_TIMEOUT && ReplayFaulted(),
                "missing start ack quarantines session");
    ReplayCheck(ReplayDiagnosticReads() == 0,
                "scan timeout reporting preserves failure without diagnostic MMIO");
    ULONG count = ReplayCommandCount();
    ReplayCheck(Begin(w) != STATUS_PENDING && ReplayCommandCount() == count,
                "faulted session cannot publish a fresh scan");
    w = ReplayReset(FALSE);
    Begin(w);
    Ack(w);
    ReplayCheck(Event(w, 0x80000005, 17) == STATUS_DEVICE_PROTOCOL_ERROR && ReplayFaulted(),
                "failed terminal event never advances or succeeds");
    w = ReplayReset(FALSE);
    Begin(w);
    ReplayReply(7, 0);
    ReplayPoll();
    ReplayCheck(WifiScanStep(w) == STATUS_DEVICE_PROTOCOL_ERROR && ReplayFaulted(),
                "failed start command quarantines without scan success");
    w = ReplayReset(FALSE);
    Begin(w);
    Ack(w);
    ReplayTime(8100);
    WifiScanStep(w);
    Ack(w);
    ReplayCheck(Event(w, 0x80000005) == STATUS_IO_TIMEOUT && !ReplayFaulted(),
                "deadline with proven stop returns clean timeout, never success");
    ReplayCheck(Begin(w) == STATUS_PENDING, "proven stopped timeout may admit next scan");
    w = ReplayReset(FALSE);
    ReplayLoseLease();
    ReplayCheck(Begin(w) == STATUS_DEVICE_NOT_READY && !ReplayCommandCount(),
                "missing lease cannot report a successful scan admission");
    w = ReplayReset(FALSE);
    Begin(w);
    ReplayLoseLease();
    ReplayCheck(WifiScanStep(w) == STATUS_DEVICE_NOT_READY,
                "lost lease with no prior error cannot complete successfully");
    w = ReplayReset(TRUE);
    Begin(w);
    WifiScanCancel(w);
    ReplayCheck(WifiScanStep(w) == STATUS_PENDING && ReplayCommandCount() == 1,
                "cancel waits for command acknowledgement");
    Ack(w);
    ReplayCheck(ReplayScan()->Phase == CenScanStopAck && ReplayCommandCount() == 2,
                "cancel publishes stop after acknowledgement");
    Event(w, 0x80000005);
    ReplayCheck(ReplayScan()->Phase == CenScanStopAck,
                "early terminal event still requires stop ack");
    ReplayCheck(Ack(w) == STATUS_CANCELLED && ReplayConnected() && !ReplayFaulted(),
                "acknowledged cancellation preserves connected session");
    CheckCompletion(NDIS_STATUS_REQUEST_ABORTED);
    w = ReplayReset(FALSE);
    Begin(w);
    Ack(w);
    WifiScanCancel(w);
    WifiScanStep(w);
    Event(w, 0x80000005);
    ReplayTime(1600);
    ReplayCheck(WifiScanStep(w) == STATUS_IO_TIMEOUT && ReplayFaulted(),
                "terminal event without stop acknowledgement quarantines");
    w = ReplayReset(FALSE);
    Begin(w);
    Ack(w);
    WifiScanCancel(w);
    WifiScanStep(w);
    Ack(w);
    ReplayTime(1600);
    ReplayCheck(WifiScanStep(w) == STATUS_IO_TIMEOUT && ReplayFaulted(),
                "stop acknowledgement without terminal event quarantines");
    w = ReplayReset(TRUE);
    Begin(w);
    Ack(w);
    ReplayStopping();
    WifiScanStep(w);
    Ack(w);
    ReplayCheck(Event(w, 0x80000005) == STATUS_CANCELLED && ReplayConnected(),
                "D0 stopping uses bounded scan cancellation");
    ReplayQuiesceFailure(FALSE);
    w = ReplayReset(TRUE);
    Begin(w);
    Ack(w);
    WifiScanCancel(w);
    WifiScanStep(w);
    Ack(w);
    Event(w, 0x80000005);
    ReplayQuiesceFailure(3);
    w = ReplayReset(TRUE);
    Begin(w);
    Ack(w);
    WifiScanCancel(w);
    WifiScanStep(w);
    Ack(w);
    Event(w, 0x80000005);
    ReplayQuiesceFailure(MAXULONG);
    w = ReplayReset(TRUE);
    Begin(w);
    Ack(w);
    Event(w, 0x80000003);
    ReplayCheck(!ReplayConnected() && ReplayLinks() == 1,
                "real disconnect during scan remains authoritative");
    w = ReplayReset(FALSE);
    Begin(w);
    Ack(w);
    len = Frame(frame, 1, FALSE);
    frame[len++] = 0;
    ReplayFrame(frame, len);
    ReplayPoll();
    ReplayCheck(!ReplayCount() && ReplayScan()->InvalidFrames == 1,
                "truncated IE rejected without fabricated BSS");
    for (ULONG i = 0; i < 65; ++i) {
        len = Frame(frame, (UCHAR)i, FALSE);
        ReplayFrame(frame, len);
        ReplayPoll();
    }
    ReplayCheck(ReplayCount() == 64 && ReplayScan()->DroppedEntries == 1,
                "BSS cache bounded with explicit overflow");
    CompleteChunk(w);
    CompleteChunk(w);
    ReplayCheck(CompleteChunk(w) == STATUS_BUFFER_OVERFLOW,
                "cache exhaustion cannot yield complete success");
    w = ReplayReset(FALSE);
    ReplayCheck(ReplayLegacyRun(FALSE) == STATUS_SUCCESS && ReplayCommandCount() == 6,
                "legacy blocking scan executes same three-chunk engine");
    w = ReplayReset(FALSE);
    ReplayCheck(ReplayLegacyRun(TRUE) == STATUS_CANCELLED && ReplayCommandCount() == 2 &&
                    !ReplayFaulted(),
                "actual WDF request cancellation waits for stop acknowledgement and event");
    w = ReplayReset(TRUE);
    Begin(w);
    ReplayCheck(ReplayDisconnect() == STATUS_DEVICE_BUSY && ReplayCommandCount() == 1 &&
                    ReplayLinks() == 0 && ReplayConnected(),
                "disconnect cannot overwrite active scan or mutate link state");
    {
        WDI_TASK_CONNECT_PARAMETERS cp;
        WDI_SSID ssid;
        UCHAR ssidBytes[] = {'T', 'e', 's', 't'};
        WDI_AUTH_ALGORITHM auths[] = {WDI_AUTH_ALGO_RSNA_PSK};
        WDI_CIPHER_ALGORITHM ciphers[] = {WDI_CIPHER_ALGO_CCMP};
        WDI_CONNECT_BSS_ENTRY_CONTAINER preferred[3];
        WDI_MAC_ADDRESS disallowed[1];
        TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
        UCHAR *connectWire = NULL;
        ULONG connectSize = 0;
        ssid.pElements = ssidBytes;
        ssid.ElementCount = sizeof(ssidBytes);
        ssid.MemoryInternallyAllocated = FALSE;
        cp.ConnectParameters.SSIDList.pElements = &ssid;
        cp.ConnectParameters.SSIDList.ElementCount = 1;
        cp.ConnectParameters.SSIDList.MemoryInternallyAllocated = FALSE;
        cp.ConnectParameters.AuthenticationAlgorithms.pElements = auths;
        cp.ConnectParameters.AuthenticationAlgorithms.ElementCount = 1;
        cp.ConnectParameters.AuthenticationAlgorithms.MemoryInternallyAllocated = FALSE;
        cp.ConnectParameters.UnicastCipherAlgorithms.pElements = ciphers;
        cp.ConnectParameters.UnicastCipherAlgorithms.ElementCount = 1;
        cp.ConnectParameters.UnicastCipherAlgorithms.MemoryInternallyAllocated = FALSE;
        cp.ConnectParameters.MulticastCipherAlgorithms.pElements = ciphers;
        cp.ConnectParameters.MulticastCipherAlgorithms.ElementCount = 1;
        cp.ConnectParameters.MulticastCipherAlgorithms.MemoryInternallyAllocated = FALSE;
        cp.ConnectParameters.ConnectionSettings.HiddenNetwork = 0;
        cp.ConnectParameters.ConnectionSettings.RoamRequest = 0;
        cp.ConnectParameters.ConnectionSettings.MFPEnabled = 0;
        for (ULONG i = 0; i < 3; ++i) {
            preferred[i].BSSID.Address[0] = 2;
            preferred[i].BSSID.Address[5] = (UCHAR)(i + 1);
            preferred[i].SignalInfo.RSSI = -55 - (INT32)i * 5;
            preferred[i].ChannelInfo.ChannelNumber = i == 0 ? 6 : (i == 1 ? 36 : 149);
            preferred[i].ChannelInfo.BandId = i == 0 ? WDI_BAND_ID_2400 : WDI_BAND_ID_5000;
        }
        memset(&disallowed[0], 0, sizeof(disallowed[0]));
        disallowed[0].Address[0] = 2;
        disallowed[0].Address[5] = 2;
        cp.ConnectParameters.Optional.DisallowedBSSIDs_IsPresent = TRUE;
        cp.ConnectParameters.DisallowedBSSIDs.pElements = disallowed;
        cp.ConnectParameters.DisallowedBSSIDs.ElementCount = 1;
        cp.ConnectParameters.DisallowedBSSIDs.MemoryInternallyAllocated = FALSE;
        cp.PreferredBSSEntryList.pElements = preferred;
        cp.PreferredBSSEntryList.ElementCount = 3;
        cp.PreferredBSSEntryList.MemoryInternallyAllocated = FALSE;
        NDIS_STATUS gs = GenerateWdiTaskConnectToIhv(&cp, sizeof(WDI_MESSAGE_HEADER), &ctx,
                                                     &connectSize, &connectWire);
        cp.ConnectParameters.SSIDList.pElements = NULL;
        cp.ConnectParameters.SSIDList.ElementCount = 0;
        cp.ConnectParameters.AuthenticationAlgorithms.pElements = NULL;
        cp.ConnectParameters.AuthenticationAlgorithms.ElementCount = 0;
        cp.ConnectParameters.UnicastCipherAlgorithms.pElements = NULL;
        cp.ConnectParameters.UnicastCipherAlgorithms.ElementCount = 0;
        cp.ConnectParameters.MulticastCipherAlgorithms.pElements = NULL;
        cp.ConnectParameters.MulticastCipherAlgorithms.ElementCount = 0;
        cp.ConnectParameters.DisallowedBSSIDs.pElements = NULL;
        cp.ConnectParameters.DisallowedBSSIDs.ElementCount = 0;
        cp.PreferredBSSEntryList.pElements = NULL;
        cp.PreferredBSSEntryList.ElementCount = 0;
        ReplayCheck(gs == NDIS_STATUS_SUCCESS && connectWire != NULL,
                    "real WDK generated multi-BSS connect request");
        if (gs == NDIS_STATUS_SUCCESS && connectWire) {
            WDI_MESSAGE_HEADER ch = {3, 0, 0, 0x22223333, 0};
            CEN_WDI_CONNECT parsedConnect;
            memcpy(connectWire, &ch, sizeof(ch));
            ReplayHex("windows-connect-request", connectWire, connectSize);
            ReplayCheck(WifiWdiParseConnect(connectWire, connectSize, WDI_VERSION_LATEST,
                                            &parsedConnect) == STATUS_SUCCESS &&
                            parsedConnect.SsidLength == 4 &&
                            !memcmp(parsedConnect.Ssid, "Test", 4) &&
                            parsedConnect.RsnaPsk && parsedConnect.Ccmp &&
                            parsedConnect.BssCount == 2 &&
                            parsedConnect.Bss[0].Bssid[5] == 1 &&
                            parsedConnect.Bss[0].Channel == 6 &&
                            parsedConnect.Bss[0].Band == 0 &&
                            parsedConnect.Bss[1].Bssid[5] == 3 &&
                            parsedConnect.Bss[1].Channel == 149 &&
                            parsedConnect.Bss[1].Band == 1,
                        "connect parser preserves multi-BSSID order and filters DisallowedBSSIDs");
            ch.PortId = WDI_PORT_ID_ADAPTER;
            memcpy(connectWire, &ch, sizeof(ch));
            ReplayCheck(WifiWdiParseConnect(connectWire, connectSize, WDI_VERSION_LATEST,
                                            &parsedConnect) == STATUS_INVALID_PARAMETER,
                        "connect parser rejects adapter port header");
            ch.PortId = 3;
            ch.TransactionId = 0;
            memcpy(connectWire, &ch, sizeof(ch));
            ReplayCheck(WifiWdiParseConnect(connectWire, connectSize, WDI_VERSION_LATEST,
                                            &parsedConnect) == STATUS_INVALID_PARAMETER &&
                            WifiWdiParseConnect(connectWire, connectSize - 1, WDI_VERSION_LATEST,
                                                &parsedConnect) == STATUS_INVALID_PARAMETER,
                        "connect parser rejects zero transaction id and truncated TLV");
            FreeGenerated(connectWire);
        }

        w = ReplayReset(FALSE);
        Begin(w);
        len = Frame(frame, 1, FALSE);
        ReplayFrame(frame, len);
        ReplayPoll();
        const CEN_SCAN_BSS &bss = ReplayScan()->Entries[0];
        CEN_WDI_ASSOCIATION assoc = {};
        memcpy(assoc.Bssid, bss.Bss.Bssid, 6);
        assoc.Band = 1;
        assoc.Success = TRUE;
        assoc.PortAuthorized = TRUE;
        assoc.Pmf = FALSE;
        assoc.ProbeResponse = bss.ProbeResponse;
        assoc.Frame = bss.Frame;
        assoc.FrameLength = bss.FrameLength;
        UCHAR *assocWire = NULL;
        ULONG assocSize = 0;
        ReplayCheck(NT_SUCCESS(WifiWdiEncodeAssociation(&assoc, 3, WDI_VERSION_LATEST,
                                                        &assocWire, &assocSize)),
                    "encode association result with actual WDK generator");
        if (assocWire) {
            WDI_INDICATION_ASSOCIATION_RESULT_LIST ap;
            WDI_MESSAGE_HEADER ah;
            memcpy(&ah, assocWire, sizeof(ah));
            ReplayHex("association-indication", assocWire, assocSize);
            NDIS_STATUS as = ParseWdiIndicationAssociationResultFromIhv(
                assocSize - 16, assocWire + 16, &ctx, &ap);
            BOOLEAN ok = as == NDIS_STATUS_SUCCESS && ah.PortId == 3 &&
                         ah.TransactionId == WDI_TRANSACTION_ID_UNSOLICIT &&
                         ap.AssociationResults.ElementCount == 1;
            if (ok) {
                auto &ae = ap.AssociationResults.pElements[0];
                auto &ar = ae.AssociationResultParameters;
                ok = ar.AssociationStatus == WDI_ASSOC_STATUS_SUCCESS &&
                     ar.PortAuthorized == 1 &&
                     ar.AuthAlgorithm == WDI_AUTH_ALGO_RSNA_PSK &&
                     ar.UnicastCipherAlgorithm == WDI_CIPHER_ALGO_CCMP &&
                     ar.MulticastDataCipherAlgorithm == WDI_CIPHER_ALGO_CCMP &&
                     ar.MulticastMgmtCipherAlgorithm == WDI_CIPHER_ALGO_NONE &&
                     ar.BandID == WDI_BAND_ID_5000 &&
                     ae.Optional.BeaconProbeResponse_IsPresent &&
                     ae.BeaconProbeResponse.ElementCount == bss.FrameLength - 24 &&
                     !memcmp(ae.BeaconProbeResponse.pElements, bss.Frame + 24,
                             bss.FrameLength - 24);
            }
            ReplayCheck(ok, "WDK decoded association result carries PortAuthorized and 802.11 body");
            if (as == NDIS_STATUS_SUCCESS)
                CleanupParsedWdiIndicationAssociationResultFromIhv(&ap);
            WifiWdiFree(assocWire);
        }
        CEN_WDI_ASSOCIATION badAssoc = assoc;
        badAssoc.FrameLength = 35;
        ReplayCheck(WifiWdiEncodeAssociation(&badAssoc, 3, WDI_VERSION_LATEST, &assocWire,
                                             &assocSize) == STATUS_INVALID_PARAMETER &&
                        WifiWdiEncodeAssociation(&assoc, WDI_PORT_ID_ADAPTER, WDI_VERSION_LATEST,
                                                 &assocWire, &assocSize) == STATUS_INVALID_PARAMETER,
                    "association encoder rejects short frame and adapter port");

        CEN_WDI_LINK_STATE link = {};
        link.LocalAddress[0] = 2;
        link.LocalAddress[5] = 0x99;
        memcpy(link.Peer, bss.Bss.Bssid, 6);
        link.Channel = 36;
        link.Band = 1;
        link.Quality = 82;
        link.Rssi = -54;
        link.TxKbps = 866700;
        link.RxKbps = 866700;
        link.BandwidthMhz = 80;
        link.TxMcs = 9;
        link.RxMcs = 9;
        UCHAR *linkWire = NULL;
        ULONG linkSize = 0;
        ReplayCheck(NT_SUCCESS(WifiWdiEncodeLinkState(&link, 3, WDI_VERSION_LATEST,
                                                      &linkWire, &linkSize)),
                    "encode link state with mandatory LinkInfo container");
        if (linkWire) {
            WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS lp;
            WDI_MESSAGE_HEADER lh;
            memcpy(&lh, linkWire, sizeof(lh));
            ReplayHex("link-state-indication", linkWire, linkSize);
            NDIS_STATUS ls = ParseWdiIndicationLinkStateChangeFromIhv(
                linkSize - 16, linkWire + 16, &ctx, &lp);
            BOOLEAN ok = ls == NDIS_STATUS_SUCCESS && lh.PortId == 3 &&
                         lh.TransactionId == WDI_TRANSACTION_ID_UNSOLICIT &&
                         lp.LinkStateChangeParameters.TxLinkSpeed == 866700 &&
                         lp.LinkStateChangeParameters.LinkQuality == 82 &&
                         lp.LinkInfo.ElementCount == 1;
            if (ok) {
                auto &li = lp.LinkInfo.pElements[0];
                ok = li.LinkID == 0 && li.ChannelNumber == 36 &&
                     li.BandId == WDI_BAND_ID_5000 && li.RSSI == -54 &&
                     li.Bandwidth == 80 && li.TxMCS == 9 && li.RxMCS == 9 &&
                     !memcmp(li.LocalLinkMACAddress.Address, link.LocalAddress, 6) &&
                     !memcmp(li.PeerLinkMACAddress.Address, link.Peer, 6);
            }
            ReplayCheck(ok, "WDK decoded link state preserves LinkInfo, band, channel, RSSI and MCS");
            if (ls == NDIS_STATUS_SUCCESS)
                CleanupParsedWdiIndicationLinkStateChangeFromIhv(&lp);
            WifiWdiFree(linkWire);
        }
        CEN_WDI_LINK_STATE badLink = link;
        badLink.BandwidthMhz = 0;
        ReplayCheck(WifiWdiEncodeLinkState(&badLink, 3, WDI_VERSION_LATEST, &linkWire,
                                           &linkSize) == STATUS_INVALID_PARAMETER,
                    "link state encoder rejects zero bandwidth");

        UCHAR *disWire = NULL, *doneWire = NULL;
        ULONG disSize = 0, doneSize = 0;
        ReplayCheck(NT_SUCCESS(WifiWdiEncodeDisassociation(
                        link.Peer, WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED, 3,
                        WDI_VERSION_LATEST, &disWire, &disSize)),
                    "encode disassociation indication with NeedPeerStateCleanup");
        if (disWire) {
            WDI_INDICATION_DISASSOCIATION_PARAMETERS dp;
            NDIS_STATUS ds = ParseWdiIndicationDisassociationFromIhv(
                disSize - 16, disWire + 16, &ctx, &dp);
            ReplayCheck(ds == NDIS_STATUS_SUCCESS &&
                            !memcmp(dp.DisconnectIndicationParameters.MacAddress.Address,
                                    link.Peer, 6) &&
                            dp.DisconnectIndicationParameters.DisassociationWABIReason ==
                                WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED &&
                            dp.Optional.NeedPeerStateCleanup_IsPresent &&
                            dp.NeedPeerStateCleanup == 0,
                        "WDK decoded disassociation preserves peer MAC, reason and cleanup flag");
            if (ds == NDIS_STATUS_SUCCESS)
                CleanupParsedWdiIndicationDisassociationFromIhv(&dp);
            WifiWdiFree(disWire);
        }
        ReplayCheck(NT_SUCCESS(WifiWdiEncodeCompletion(
                        WDI_INDICATION_CONNECT_COMPLETE, 3, 0x22223333,
                        NDIS_STATUS_SUCCESS, WDI_VERSION_LATEST, &doneWire, &doneSize)) &&
                        WifiWdiEncodeCompletion(
                            WDI_INDICATION_CONNECT_COMPLETE, WDI_PORT_ID_ADAPTER, 0x22223333,
                            NDIS_STATUS_SUCCESS, WDI_VERSION_LATEST, &assocWire, &assocSize) ==
                            STATUS_INVALID_PARAMETER,
                    "connect completion stamps M1 identity and rejects adapter port");
        if (doneWire) {
            WDI_MESSAGE_HEADER dh;
            memcpy(&dh, doneWire, sizeof(dh));
            ReplayCheck(dh.PortId == 3 && dh.TransactionId == 0x22223333 &&
                            dh.Status == NDIS_STATUS_SUCCESS,
                        "connect completion header preserves port, transaction id and status");
            WifiWdiFree(doneWire);
        }

        /* Radio keyless-join lifecycle: finish scan 1, abort scan 2 (wiping
         * W->Scan.Count), survive a rejected join attempt, join via W->Known,
         * disconnect cleanly, and rejoin. The join carries BSSID and SSID only;
         * association opens the gate to EAPOL and never opens TR25 (that waits
         * for WifiPortOpen). */
        for (ULONG chunk = 0; chunk < 3; ++chunk)
            CompleteChunk(w);
        ReplayCheck(Begin(w) == STATUS_PENDING && ReplayCount() == 0 && ReplayKnownCount() == 1,
                    "new scan resets active scan list while preserving Known BSS table");
        WifiScanCancel(w);
        Ack(w);
        Event(w, 0x80000005);
        Ack(w);
        const UCHAR joinSsid[4] = {'T', 'e', 's', 't'};
        ReplayCheck(ReplayConnect(link.Peer, 4, joinSsid, 16) == STATUS_NETWORK_UNREACHABLE &&
                        !ReplayConnected() && !ReplayFaulted() && !ReplayUsedSession() &&
                        ReplayTr25Messages() == 0 && ReplayPortClosed(),
                    "rejected 131072 join preserves clean session and closed port for next BSSID retry");
        ReplayCheck(ReplayConnect(link.Peer, 4, joinSsid, 0) == STATUS_SUCCESS && ReplayConnected() &&
                        ReplayReady() && ReplayTr25Messages() == 0 && ReplayPortEapolOnly(),
                    "keyless join falls back to Known BSS after aborted scan, opens only the EAPOL gate and leaves TR25 closed");
        ReplayCheck(ReplayDisconnectAuto(0) == STATUS_SUCCESS && !ReplayConnected() &&
                        ReplayReady() && !ReplayUsedSession() && !ReplayFaulted() &&
                        ReplayPortClosed(),
                    "clean 131073 disconnect closes the port and resets UsedSession while keeping radio Ready");
        ReplayCheck(ReplayConnect(link.Peer, 4, joinSsid, 0) == STATUS_SUCCESS && ReplayConnected() &&
                        ReplayTr25Messages() == 0 && ReplayPortEapolOnly(),
                    "rejoin after clean disconnect reuses the session without a TR25 bootstrap message");
        ReplayCheck(ReplayDisconnectAuto(326) == STATUS_SUCCESS && !ReplayConnected() &&
                        ReplayReady() && !ReplayUsedSession() && !ReplayFaulted() &&
                        ReplayPortClosed(),
                    "disconnect reply 326 (already disconnected) remains reusable without fault");
    }
    ReplayCheck(!LiveAlloc && !BadFree,
                "WDK request and indication allocations released exactly once");
    ReplayExit();
}
