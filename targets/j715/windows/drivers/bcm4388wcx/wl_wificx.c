/* SPDX-License-Identifier: ISC */
/*
 * bcm4388wcx.sys: the BCM4388 Wi-Fi function as a native Windows Wi-Fi adapter (WiFiCx + NetAdapterCx), so the
 * system's Wi-Fi UI, profiles and WPA2 supplicant (wlansvc) drive it. Same chip layer as bcm4388wl
 * (wl_chip.c, brcmfmac facts under ISC, see wl.h); this file is the Windows-facing half:
 *   WDI commands (OID_WDI_*) arrive through EvtWifiDeviceSendCommand and are run in order on a PASSIVE
 *   worker; tasks answer M2 at once and their completions (M4) are indicated when the firmware reports.
 *   Scan = firmware escan -> WDI BSS entry list. Connect = firmware join by BSSID/SSID with the host doing
 *   the 4-way handshake (EAPOL through the data path, keys back through WDI_SET_ADD_CIPHER_KEYS ->
 *   "wsec_key"). WPA2-PSK/CCMP and open networks; SAE is not advertised.
 *   Data path: Windows' side is native 802.11 (the adapter's medium is NdisMediumNative802_11: NetAdapterCx
 *   hands received frames to the Native Wi-Fi stack, and Microsoft's WiFiCx sample feeds the handshake's M1 as an
 *   802.11 data frame + LLC/SNAP), the firmware's msgbuf side is 802.3, so frames are converted both ways.
 */
#include "wl.h"
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include <wificx.h>
#include <wlan/2.0/TlvGeneratorParser.hpp>

#define MAX_BSS     64
#define MAX_IES     1400
#define MAX_PENDING 32
#define E_STATUS_SUCCESS 0
#define E_STATUS_PARTIAL 8

typedef struct _BSS {
    UCHAR Bssid[6];
    UCHAR Channel, Band; /* Band: WDI_BAND_ID */
    SHORT Rssi;
    USHORT Capability, BeaconPeriod;
    UCHAR Ssid[32];
    UCHAR SsidLen;
    USHORT IeLen;
    UCHAR Ies[MAX_IES];
} BSS;

typedef struct _RXF {
    USHORT Len;
    UCHAR Data[1600];
} RXF;
/* Frames between the completion ring (DPC) and NetAdapterCx (RxAdvance). One DPC can complete as many frames as there
 * are RX buffers posted, so it holds that many (128 before 1.0.0.24); a full FIFO drops the frame (Stats[5]). */
#define RXFIFO N_RX_BUFS

typedef struct _WCX {
    WL_DEV Dev;
    WDFDEVICE Device;
    NETADAPTER Adapter;
    WDFINTERRUPT Interrupt;
    WDFWORKITEM Work;
    WDFTIMER Timer;
    WDFTIMER PollTimer;  /* 10 ms, DISPATCH: the DPC's work if MSIs do not arrive */
    WDFTIMER OkTimer;    /* one-shot, PASSIVE: 2 minutes after start, clears the boot-loop guard */
    NETPACKETQUEUE TxQueue, RxQueue;
    NET_EXTENSION TxVa, RxVa;
    KSPIN_LOCK RxLock, PendLock;
    RXF *Rx;
    ULONG RxHead, RxTail;
    volatile LONG RxNotify, TxNotify;
    WIFIREQUEST Pending[MAX_PENDING];
    ULONG PendHead, PendTail;
    volatile LONG FwReady;
    volatile LONG FwIniting; /* FirmwareInit ran (or runs) for this firmware boot */
    LONG BssSeen, BssDropped;
    volatile LONG TxWaitFlow;  /* frames held until the flowring is up (EAPOL right after association) */
    LONG EapolRx, EapolTx, EapolHeld; /* 802.1X frames seen each way, and held while the flowring came up */
    LONG TxSeen, TxBad, RxBad;        /* frames from Windows (logged in hex at first), ones not 802.11 data, too big */
    LONG RxToOs, RxLogged;            /* frames given to Windows; ones logged in hex */
    LONG EapolSaFixed;                /* EAPOL frames whose source was another address of the AP */
    LONG Scans;                       /* escans started: scan lines are logged for the first few and every 25th */
    UCHAR CmdLogged[512];             /* WDI commands logged per message id (the first 16 of each) */
    LONG FlushSeq;                    /* Dev.LogSeq at the last registry copy of the log */
    volatile LONG FlushQueued;
    ULONG64 LastFlush;                /* interrupt time of the last copy */
    LONG StatsAt[4];                  /* counters at the last datapath line */
    ULONG WdiVersion;
    ULONG ScanVer, JoinVer;
    /* scan */
    BSS *Bss;
    ULONG NBss;
    volatile LONG Scanning;
    ULONG ScanTid;
    WDI_PORT_ID ScanPort;
    volatile LONG ScanDone;
    /* connect */
    volatile LONG Connecting, Connected;
    ULONG ConnTid;
    WDI_PORT_ID ConnPort;
    UCHAR ConnBssid[6];
    UCHAR ConnSsid[32];
    ULONG ConnSsidLen;
    LONG JoinMode;    /* 0: the BSSID on its channel; 1: the BSSID on any channel; 2: any BSS of the SSID */
    BOOLEAN JoinFail; /* the failure came from the join itself (SET_SSID status / no link in time) */
    UCHAR ConnChannel, ConnBand;
    WDI_AUTH_ALGORITHM Auth;
    WDI_CIPHER_ALGORITHM Ucast, Mcast;
    volatile LONG LinkEvent, FailEvent;
    ULONG FailReason;
    UCHAR Mac[6];
} WCX, *PWCX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WCX, Wcx)

typedef struct _QCTX {
    PWCX C;
} QCTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(QCTX, QCtx)
typedef struct _ACTX {
    PWCX C;
} ACTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(ACTX, ACtx)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD DevAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE PrepHw;
static EVT_WDF_DEVICE_RELEASE_HARDWARE RelHw;
static EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED D0Post;
static EVT_WDF_INTERRUPT_ISR Isr;
static EVT_WDF_INTERRUPT_DPC Dpc;
static EVT_WDF_WORKITEM Worker;
static EVT_WDF_TIMER TaskTimer;
static EVT_WIFI_DEVICE_SEND_COMMAND SendCommand;
static EVT_WIFI_DEVICE_CREATE_ADAPTER CreateAdapter;
static EVT_WIFI_DEVICE_CREATE_WIFIDIRECTDEVICE CreateWfd;
static EVT_NET_ADAPTER_CREATE_TXQUEUE CreateTxQ;
static EVT_NET_ADAPTER_CREATE_RXQUEUE CreateRxQ;
static EVT_NET_ADAPTER_SET_RECEIVE_FILTER SetRxFilter;
static EVT_PACKET_QUEUE_ADVANCE TxAdvance, RxAdvance;
static EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED TxNotify, RxNotify;
static EVT_PACKET_QUEUE_CANCEL TxCancel, RxCancel;


/* ------------------------------------------------------------------ indications */

static TLV_CONTEXT Ctx(PWCX c)
{
    TLV_CONTEXT t;
    t.AllocationContext = 0;
    t.PeerVersion = c->WdiVersion;
    return t;
}

/* Indicate msgId with the header in front of TLVs a generator produced (buf from Generate*, reserved header). */
static VOID Indicate(PWCX c, UINT16 msgId, WDI_PORT_ID port, ULONG tid, NDIS_STATUS status, PUCHAR buf, ULONG len)
{
    UCHAR local[sizeof(WDI_MESSAGE_HEADER)];
    if (!buf) {
        buf = local;
        len = sizeof(local);
    }
    WDI_MESSAGE_HEADER *h = (WDI_MESSAGE_HEADER *)buf;
    RtlZeroMemory(h, sizeof(*h));
    h->PortId = port;
    h->Status = status;
    h->TransactionId = tid;
    WDFMEMORY mem;
    WDF_OBJECT_ATTRIBUTES a;
    WDF_OBJECT_ATTRIBUTES_INIT(&a);
    PVOID p;
    if (NT_SUCCESS(WdfMemoryCreate(&a, NonPagedPoolNx, WL_TAG, len, &mem, &p))) {
        RtlCopyMemory(p, buf, len);
        WifiDeviceReceiveIndication(c->Device, msgId, mem);
        WdfObjectDelete(mem);
    }
}

/* M2 for a command: the header (already in the buffer) with a status, optionally followed by generated TLVs. */
static VOID Complete(WIFIREQUEST r, NDIS_STATUS status, PUCHAR tlvs, ULONG tlvLen)
{
    UINT in = 0, out = 0;
    PUCHAR b = (PUCHAR)WifiRequestGetInOutBuffer(r, &in, &out);
    ULONG n = sizeof(WDI_MESSAGE_HEADER);
    if (b && out >= n) {
        ((WDI_MESSAGE_HEADER *)b)->Status = status;
        if (tlvs && tlvLen) {
            if (out >= n + tlvLen) {
                RtlCopyMemory(b + n, tlvs, tlvLen);
                n += tlvLen;
            } else {
                WifiRequestSetBytesNeeded(r, n + tlvLen);
                WifiRequestComplete(r, STATUS_BUFFER_TOO_SMALL, 0);
                return;
            }
        }
    }
    WifiRequestComplete(r, (NTSTATUS)status, n); /* NDIS_STATUS values are NTSTATUS values */
}

/* Scan lines: the first three scans and every 25th (Windows scans every minute or so; they filled the log). */
static BOOLEAN Chatty(PWCX c) { return c->Scans <= 3 || c->Scans % 25 == 0; }

/* The data path's counters, when they moved since the last time. */
static VOID LogStats(PWCX c, PCSTR why)
{
    LONG now[4] = {c->RxToOs, c->TxSeen, c->EapolRx, c->EapolTx};
    if (RtlEqualMemory(now, c->StatsAt, sizeof(now)) && why[0] == '.')
        return;
    RtlCopyMemory(c->StatsAt, now, sizeof(now));
    WlLog(&c->Dev, "datapath %s: %ld frames to Windows (%ld EAPOL), %ld from Windows (%ld EAPOL, %ld not data, %ld held), "
                   "rx dropped %ld + %ld FIFO full, flowring %s", why[0] == '.' ? "now" : why, c->RxToOs, c->EapolRx,
          c->TxSeen, c->EapolTx, c->TxBad, c->EapolHeld, c->RxBad, c->Dev.Stats[5], c->Dev.FlowUp ? "up" : "down");
}

/* PASSIVE: copy the log to the registry if lines were added (the worker calls this; PollCb queues it every 3 s). */
static VOID FlushLog(PWCX c)
{
    InterlockedExchange(&c->FlushQueued, 0);
    if (c->Dev.LogSeq == c->FlushSeq)
        return;
    LogStats(c, ".");
    c->FlushSeq = c->Dev.LogSeq;
    c->LastFlush = KeQueryInterruptTime();
    WlLogFlush(&c->Dev);
}

/* ------------------------------------------------------------------ chip callbacks (DISPATCH) */

static VOID OnRx(PWL_DEV d, PUCHAR frame, ULONG len)
{
    PWCX c = CONTAINING_RECORD(d, WCX, Dev);
    if (!c->Rx || len > sizeof(c->Rx[0].Data))
        return;
    if (len >= 14 + 4 && frame[12] == 0x88 && frame[13] == 0x8e) { /* EAPOL (Windows' 4-way handshake) */
        LONG n = InterlockedIncrement(&c->EapolRx);
        if (n <= 8)
            WlLog(d, "EAPOL rx #%ld: %lu bytes, type %u, key info %02x%02x", n, len, frame[15], len > 20 ? frame[19] : 0,
                  len > 20 ? frame[20] : 0);
    }
    KeAcquireSpinLockAtDpcLevel(&c->RxLock);
    ULONG nh = (c->RxHead + 1) % RXFIFO;
    if (nh != c->RxTail) {
        c->Rx[c->RxHead].Len = (USHORT)len;
        RtlCopyMemory(c->Rx[c->RxHead].Data, frame, len);
        c->RxHead = nh;
    } else {
        InterlockedIncrement(&d->Stats[5]); /* NetAdapterCx has not taken the earlier frames yet: dropped */
    }
    KeReleaseSpinLockFromDpcLevel(&c->RxLock);
}

static UCHAR ChannelOf(USHORT chspec, UCHAR *band)
{
    UCHAR ch = (UCHAR)(chspec & 0xff);
    switch (chspec & 0x3800) { /* d11ac bandwidth: control channel from the sideband */
    case 0x1800:
        ch = (chspec & 0x0700) == 0 ? ch - 2 : ch + 2;
        break;
    case 0x2000: {
        static const SCHAR off[4] = {-6, -2, 2, 6};
        ch = (UCHAR)(ch + off[(chspec >> 8) & 3]);
        break;
    }
    case 0x2800: {
        static const SCHAR off[8] = {-14, -10, -6, -2, 2, 6, 10, 14};
        ch = (UCHAR)(ch + off[(chspec >> 8) & 7]);
        break;
    }
    }
    switch (chspec & 0xc000) {
    case 0xc000:
        *band = WDI_BAND_ID_5000;
        break;
    case 0x0000:
        *band = WDI_BAND_ID_2400;
        break;
    default:
        *band = 0; /* 6 GHz and others: not advertised */
        break;
    }
    return ch;
}

/*
 * brcmf_bss_info_le (natural alignment): version @0, length @4, BSSID @8, beacon_period @14, capability @16,
 * SSID_len @18, SSID @19, rateset {count @52, rates @56}, chanspec @72, atim_window @74, dtim_period @76, RSSI @78,
 * phy_noise @80, n_cap @81, nbss_cap @84, ctl_ch @88, reserved32 @92, flags @96, basic_mcs @100, ie_offset @116
 * (u16), ie_length @120 (u32), SNR @124; 128 bytes before the IEs. Sessions 107c-107f read ctl_ch at 100 and the
 * IE offset/length at 120/124, which threw every network away ("scan done: 0 networks").
 */
static VOID AddBss(PWCX c, PUCHAR bi, ULONG len)
{
    ULONG ver = len >= 8 ? *(ULONG UNALIGNED *)bi : 0;
    USHORT chspec = len >= 74 ? *(USHORT UNALIGNED *)(bi + 72) : 0;
    USHORT ieOff = len >= 118 ? *(USHORT UNALIGNED *)(bi + 116) : 0;
    ULONG ieLen = len >= 124 ? *(ULONG UNALIGNED *)(bi + 120) : 0;
    if (InterlockedIncrement(&c->BssSeen) <= 3)
        WlLog(&c->Dev, "bss_info v%lu length %lu chanspec %#x ctl_ch %u IEs %u+%lu", ver, len, chspec,
              len > 88 ? bi[88] : 0, ieOff, ieLen);
    if (len < 128 || ver < 108 || !c->Bss) {
        InterlockedIncrement(&c->BssDropped);
        return;
    }
    UCHAR band, ctl = bi[88];
    UCHAR ch = ChannelOf(chspec, &band);
    if (ctl)
        ch = ctl;
    if (!band || ieOff < 128 || ieOff > len || ieLen > len - ieOff) {
        InterlockedIncrement(&c->BssDropped);
        return;
    }
    if (!(*(USHORT UNALIGNED *)(bi + 16) & 1)) { /* not an ESS (an AP): Windows joins APs only, and the firmware's
                                                  * infrastructure join never finds these (1.0.0.17/18: SET_SSID 3) */
        InterlockedIncrement(&c->BssDropped);
        return;
    }
    BSS *b = NULL;
    for (ULONG i = 0; i < c->NBss; i++)
        if (RtlEqualMemory(c->Bss[i].Bssid, bi + 8, 6) && c->Bss[i].Band == band) {
            b = &c->Bss[i];
            break;
        }
    if (!b) {
        if (c->NBss >= MAX_BSS)
            return;
        b = &c->Bss[c->NBss++];
    }
    RtlCopyMemory(b->Bssid, bi + 8, 6);
    b->BeaconPeriod = *(USHORT UNALIGNED *)(bi + 14);
    b->Capability = *(USHORT UNALIGNED *)(bi + 16);
    b->SsidLen = min(bi[18], (UCHAR)32);
    RtlCopyMemory(b->Ssid, bi + 19, b->SsidLen);
    b->Rssi = *(SHORT UNALIGNED *)(bi + 78);
    b->Channel = ch;
    b->Band = band;
    b->IeLen = (USHORT)min(ieLen, (ULONG)MAX_IES);
    RtlCopyMemory(b->Ies, bi + ieOff, b->IeLen);
}

static VOID OnEvent(PWL_DEV d, ULONG type, ULONG status, ULONG reason, ULONG flags, PUCHAR data, ULONG len)
{
    PWCX c = CONTAINING_RECORD(d, WCX, Dev);
    switch (type) {
    case E_ESCAN_RESULT:
        if (status == E_STATUS_PARTIAL) {
            /* brcmf_escan_result_le: buflen, version, sync_id, bss_count, one bss_info */
            if (len >= 12 + 128 && *(USHORT UNALIGNED *)(data + 10) == 1) {
                ULONG bl = *(ULONG UNALIGNED *)(data + 12 + 4);
                if (bl <= len - 12)
                    AddBss(c, data + 12, bl);
            }
        } else if (c->Scanning) {
            InterlockedExchange(&c->ScanDone, 1);
            WdfWorkItemEnqueue(c->Work);
        }
        break;
    case E_LINK:
        WlLog(d, "event LINK %s status %u reason %u", (flags & 1) ? "up" : "down", status, reason);
        if (!(flags & 1) && c->Connecting && !RtlEqualMemory(d->EvAddr, c->ConnBssid, 6)) {
            WlLog(d, "(a link-down of the previous BSS: ignored while joining the new one)");
            break;
        }
        if ((flags & 1) && c->Connected && !c->Connecting && !RtlEqualMemory(d->EvAddr, c->ConnBssid, 6)) {
            WlLog(d, "(the firmware moved to another BSS: reported to Windows as a lost link)");
            InterlockedExchange(&c->FailEvent, 1);
            c->FailReason = 0;
            WdfWorkItemEnqueue(c->Work);
            break;
        }
        if (flags & 1)
            InterlockedExchange(&c->LinkEvent, 1);
        else {
            InterlockedExchange(&c->FailEvent, 1);
            c->FailReason = reason;
        }
        WdfWorkItemEnqueue(c->Work);
        break;
    case E_SET_SSID:
        WlLog(d, "event SET_SSID status %u", status);
        if (status == 4) /* ABORT: an earlier join, superseded by the next one, not the current attempt failing */
            break;
        if (status) {
            c->JoinFail = TRUE;
            InterlockedExchange(&c->FailEvent, 1);
            c->FailReason = status;
            WdfWorkItemEnqueue(c->Work);
        }
        break;
    case E_DEAUTH:
    case E_DEAUTH_IND:
    case E_DISASSOC:
    case E_DISASSOC_IND:
        WlLog(d, "event %u reason %u", type, reason);
        if (c->Connecting && !RtlEqualMemory(d->EvAddr, c->ConnBssid, 6)) {
            WlLog(d, "(from the previous BSS: ignored while joining the new one)");
            break;
        }
        InterlockedExchange(&c->FailEvent, 1);
        c->FailReason = reason;
        WdfWorkItemEnqueue(c->Work);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ interrupt */

static BOOLEAN Isr(WDFINTERRUPT irq, ULONG msg)
{
    UNREFERENCED_PARAMETER(msg);
    PWCX c = Wcx(WdfInterruptGetDevice(irq));
    if (!WlIsr(&c->Dev))
        return FALSE;
    WdfInterruptQueueDpcForIsr(irq);
    return TRUE;
}

static VOID Notify(PWCX c)
{
    if (c->RxQueue && c->RxHead != c->RxTail && InterlockedExchange(&c->RxNotify, 0))
        NetRxQueueNotifyMoreReceivedPacketsAvailable(c->RxQueue);
    if (c->TxQueue && InterlockedExchange(&c->TxNotify, 0))
        NetTxQueueNotifyMoreCompletedPacketsAvailable(c->TxQueue);
}

static VOID Dpc(WDFINTERRUPT irq, WDFOBJECT o)
{
    UNREFERENCED_PARAMETER(o);
    PWCX c = Wcx(WdfInterruptGetDevice(irq));
    if (WlService(&c->Dev))
        Notify(c);
}

static VOID PollCb(WDFTIMER t)
{
    PWCX c = Wcx(WdfTimerGetParentObject(t));
    if (c->Dev.Up && WlService(&c->Dev)) {
        InterlockedIncrement(&c->Dev.PollHits);
        Notify(c);
    }
    if (c->TxQueue && c->Dev.FlowUp && InterlockedExchange(&c->TxWaitFlow, 0))
        NetTxQueueNotifyMoreCompletedPacketsAvailable(c->TxQueue); /* Advance again: send what was held */
    if (c->Dev.LogSeq != c->FlushSeq && KeQueryInterruptTime() - c->LastFlush > 30000000ull && !c->FlushQueued) {
        InterlockedExchange(&c->FlushQueued, 1);
        WdfWorkItemEnqueue(c->Work);
    }
}

/* ------------------------------------------------------------------ 802.3 <-> native 802.11 */

static const UCHAR Rfc1042[6] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00};
static const UCHAR Tunnel[6] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0xf8}; /* 802.1H, for IPX and AARP */

/* An 802.3 frame from the firmware -> the data frame the AP sent: QoS data, FromDS (Addr1 DA, Addr2 BSSID,
 * Addr3 SA), then LLC/SNAP + ethertype: the form Microsoft's WiFiCx sample indicates M1 in (its association result
 * says WMM off, as ours does). Returns the length; 0 if it does not fit. */
static ULONG EthTo80211(PWCX c, const UCHAR *e, ULONG len, PUCHAR out, ULONG cap)
{
    if (len < 14)
        return 0;
    USHORT type = (USHORT)((e[12] << 8) | e[13]);
    ULONG h = 26, snap = type >= 0x600 ? 8 : 0, body = len - 14;
    if (h + snap + body > cap)
        return 0;
    out[0] = 0x88; /* QoS data */
    out[1] = 0x02; /* FromDS */
    out[2] = out[3] = 0;
    RtlCopyMemory(out + 4, e, 6);
    RtlCopyMemory(out + 10, c->ConnBssid, 6);
    RtlCopyMemory(out + 16, e + 6, 6);
    if (type == 0x888e && !RtlEqualMemory(e + 6, c->ConnBssid, 6)) {
        /* Some APs (a UniFi here) send the 4-way handshake from another of their addresses than the BSSID. The
         * authenticator is the AP: wpa_supplicant takes EAPOL from any source and answers the BSSID; Windows
         * ignored M1 from an address it had not associated with. So it comes from the BSSID. */
        RtlCopyMemory(out + 16, c->ConnBssid, 6);
        if (InterlockedIncrement(&c->EapolSaFixed) <= 2) /* addresses are logged by their last byte only */
            WlLog(&c->Dev, "EAPOL from xx:xx:xx:xx:xx:%02x, not the BSSID: given to Windows as from the BSSID", e[11]);
    }
    out[22] = out[23] = 0;                       /* sequence control */
    out[24] = type == 0x888e ? 7 : 0;            /* QoS control: TID (EAPOL at 7, as the sample's M1) */
    out[25] = 0;
    if (snap) {
        RtlCopyMemory(out + h, (type == 0x8137 || type == 0x80f3) ? Tunnel : Rfc1042, 6);
        out[h + 6] = e[12];
        out[h + 7] = e[13];
    }
    RtlCopyMemory(out + h + snap, e + 14, body);
    return h + snap + body;
}

/* A data frame from Windows -> 802.3 for the firmware, in place (the 802.3 frame is shorter). Returns the new
 * length; 0 = not a data frame with a payload (dropped). */
static ULONG W80211ToEth(PUCHAR f, ULONG len)
{
    if (len < 24 || (f[0] & 0x0f) != 0x08 || (f[0] & 0x40)) /* version 0, type data; subtypes with bit 2 carry no payload */
        return 0;
    UCHAR ds = f[1] & 3;
    ULONG h = ds == 3 ? 30 : 24;
    if (f[0] & 0x80) { /* QoS data: QoS control, and HT control when Order is set */
        h += 2;
        if (f[1] & 0x80)
            h += 4;
    }
    if (len <= h)
        return 0;
    UCHAR da[6], sa[6], t0, t1;
    RtlCopyMemory(da, (ds & 1) ? f + 16 : f + 4, 6);                          /* ToDS: Addr3, else Addr1 */
    RtlCopyMemory(sa, ds == 3 ? f + 24 : ds == 2 ? f + 16 : f + 10, 6);       /* FromDS: Addr3, else Addr2 */
    PUCHAR b = f + h;
    ULONG body = len - h;
    if (body >= 8 && b[0] == 0xaa && b[1] == 0xaa && b[2] == 0x03 && b[3] == 0 && b[4] == 0 && (b[5] == 0 || b[5] == 0xf8)) {
        t0 = b[6];
        t1 = b[7];
        body -= 8;
        RtlMoveMemory(f + 14, b + 8, body);
    } else { /* plain LLC: an 802.3 length field */
        t0 = (UCHAR)(body >> 8);
        t1 = (UCHAR)body;
        RtlMoveMemory(f + 14, b, body);
    }
    RtlCopyMemory(f, da, 6);
    RtlCopyMemory(f + 6, sa, 6);
    f[12] = t0;
    f[13] = t1;
    return 14 + body;
}

/* A byte of an 802.11 frame's addresses that the log leaves out (as "xx"): all but the last byte of Addr1-3 (at 4,
 * 10, 16) and of Addr4 (at 24, when ToDS and FromDS are both set), so no full MAC address or BSSID is logged. */
static BOOLEAN AddrByte(const UCHAR *f, ULONG len, ULONG i)
{
    if (i >= 4 && i < 22)
        return (i - 4) % 6 != 5;
    return i >= 24 && i < 29 && len >= 2 && (f[1] & 3) == 3;
}

static VOID LogHex(PWL_DEV d, PCSTR what, LONG n, const UCHAR *b, ULONG len)
{
    CHAR hx[3 * 40 + 1];
    ULONG k = min(len, 40UL);
    for (ULONG i = 0; i < k; i++) {
        static const CHAR dg[] = "0123456789abcdef";
        BOOLEAN x = AddrByte(b, len, i);
        hx[3 * i] = x ? 'x' : dg[b[i] >> 4];
        hx[3 * i + 1] = x ? 'x' : dg[b[i] & 15];
        hx[3 * i + 2] = ' ';
    }
    hx[k ? 3 * k - 1 : 0] = 0;
    WlLog(d, "%s #%ld (%lu bytes): %s", what, n, len, hx);
}

/* ------------------------------------------------------------------ datapath (same as bcm4388wl) */

static VOID TxAdvance(NETPACKETQUEUE q)
{
    PWCX c = QCtx(q)->C;
    NET_RING_COLLECTION const *rings = NetTxQueueGetRingCollection(q);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings), *fr = NetRingCollectionGetFragmentRing(rings);
    UCHAR frame[1600];
    UINT32 i = pr->NextIndex, fragEnd = fr->NextIndex;
    BOOLEAN stalled = FALSE;
    while (i != pr->EndIndex) {
        NET_PACKET *p = NetRingGetPacketAtIndex(pr, i);
        if (!p->Ignore) {
            ULONG len = 0;
            BOOLEAN ok = TRUE;
            UINT32 fi = p->FragmentIndex;
            for (UINT16 k = 0; k < p->FragmentCount; k++) {
                NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fr, fi);
                NET_FRAGMENT_VIRTUAL_ADDRESS *va = NetExtensionGetFragmentVirtualAddress(&c->TxVa, fi);
                if (len + f->ValidLength > sizeof(frame)) {
                    ok = FALSE;
                    break;
                }
                RtlCopyMemory(frame + len, (PUCHAR)va->VirtualAddress + f->Offset, (SIZE_T)f->ValidLength);
                len += (ULONG)f->ValidLength;
                fi = NetRingIncrementIndex(fr, fi);
            }
            if (ok) {
                LONG n = InterlockedIncrement(&c->TxSeen);
                if (n <= 6)
                    LogHex(&c->Dev, "frame from Windows", n, frame, len);
                ULONG e = W80211ToEth(frame, len);
                if (!e) {
                    if (InterlockedIncrement(&c->TxBad) <= 4)
                        LogHex(&c->Dev, "not an 802.11 data frame, dropped", n, frame, len);
                    ok = FALSE;
                } else
                    len = e;
            }
            BOOLEAN eapol = ok && len >= 14 + 4 && frame[12] == 0x88 && frame[13] == 0x8e;
            if (ok && !c->Dev.FlowUp && (c->Connected || c->Connecting)) {
                /* held, not dropped: the flowring comes up within ~100 ms of association, and Windows' first
                 * EAPOL reply (message 2) must not be lost (session 107h: AP gave up, reason 15) */
                if (eapol)
                    InterlockedIncrement(&c->EapolHeld);
                InterlockedExchange(&c->TxWaitFlow, 1);
                stalled = TRUE;
                break;
            }
            if (eapol) {
                LONG n = InterlockedIncrement(&c->EapolTx);
                if (n <= 8)
                    WlLog(&c->Dev, "EAPOL tx #%ld: %lu bytes, type %u, key info %02x%02x, flowring %s", n, len, frame[15],
                          len > 20 ? frame[19] : 0, len > 20 ? frame[20] : 0, c->Dev.FlowUp ? "up" : "DOWN (dropped)");
            }
            if (ok && c->Dev.FlowUp && WlTx(&c->Dev, frame, len, 0) == STATUS_DEVICE_BUSY) {
                stalled = TRUE;
                break;
            }
        }
        if (p->FragmentCount)
            fragEnd = NetRingAdvanceIndex(fr, p->FragmentIndex, p->FragmentCount);
        i = NetRingIncrementIndex(pr, i);
    }
    pr->NextIndex = pr->BeginIndex = i;
    fr->NextIndex = fr->BeginIndex = fragEnd;
    if (stalled)
        InterlockedExchange(&c->TxNotify, 1);
}

static VOID TxNotify(NETPACKETQUEUE q, BOOLEAN on) { InterlockedExchange(&QCtx(q)->C->TxNotify, on ? 1 : 0); }

static VOID TxCancel(NETPACKETQUEUE q)
{
    NET_RING_COLLECTION const *rings = NetTxQueueGetRingCollection(q);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings), *fr = NetRingCollectionGetFragmentRing(rings);
    for (UINT32 i = pr->BeginIndex; i != pr->EndIndex; i = NetRingIncrementIndex(pr, i))
        NetRingGetPacketAtIndex(pr, i)->Ignore = 1;
    pr->BeginIndex = pr->NextIndex = pr->EndIndex;
    fr->BeginIndex = fr->NextIndex = fr->EndIndex;
}

static VOID RxAdvance(NETPACKETQUEUE q)
{
    PWCX c = QCtx(q)->C;
    NET_RING_COLLECTION const *rings = NetRxQueueGetRingCollection(q);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings), *fr = NetRingCollectionGetFragmentRing(rings);
    UINT32 pi = pr->BeginIndex, fi = fr->BeginIndex;
    KIRQL irql;
    fr->NextIndex = fr->EndIndex;
    KeAcquireSpinLock(&c->RxLock, &irql);
    while (c->RxTail != c->RxHead && pi != pr->EndIndex && fi != fr->EndIndex) {
        RXF *rx = &c->Rx[c->RxTail];
        NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fr, fi);
        NET_FRAGMENT_VIRTUAL_ADDRESS *va = NetExtensionGetFragmentVirtualAddress(&c->RxVa, fi);
        ULONG len = EthTo80211(c, rx->Data, rx->Len, (PUCHAR)va->VirtualAddress, (ULONG)f->Capacity);
        if (!len) { /* runt or too big: skip it, the packet slot stays free */
            InterlockedIncrement(&c->RxBad);
            c->RxTail = (c->RxTail + 1) % RXFIFO;
            continue;
        }
        f->ValidLength = len;
        f->Offset = 0;
        {
            LONG k = InterlockedIncrement(&c->RxToOs);
            PUCHAR o = (PUCHAR)va->VirtualAddress;
            BOOLEAN ea = len > 34 && o[32] == 0x88 && o[33] == 0x8e;
            if ((k <= 3 || ea) && InterlockedIncrement(&c->RxLogged) <= 10)
                LogHex(&c->Dev, ea ? "EAPOL to Windows" : "frame to Windows", k, o, len);
        }
        NET_PACKET *p = NetRingGetPacketAtIndex(pr, pi);
        RtlZeroMemory(&p->Layout, sizeof(p->Layout));
        p->Layout.Layer2Type = NetPacketLayer2TypeIeee80211; /* native 802.11 (NetAdapterCx re-parses the layout anyway) */
        p->FragmentIndex = fi;
        p->FragmentCount = 1;
        p->Ignore = 0;
        pi = NetRingIncrementIndex(pr, pi);
        fi = NetRingIncrementIndex(fr, fi);
        c->RxTail = (c->RxTail + 1) % RXFIFO;
    }
    KeReleaseSpinLock(&c->RxLock, irql);
    pr->BeginIndex = pi;
    fr->BeginIndex = fi;
}

static VOID RxNotify(NETPACKETQUEUE q, BOOLEAN on)
{
    PWCX c = QCtx(q)->C;
    InterlockedExchange(&c->RxNotify, on ? 1 : 0);
    if (on && c->RxHead != c->RxTail && InterlockedExchange(&c->RxNotify, 0))
        NetRxQueueNotifyMoreReceivedPacketsAvailable(q);
}

static VOID RxCancel(NETPACKETQUEUE q)
{
    NET_RING_COLLECTION const *rings = NetRxQueueGetRingCollection(q);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings), *fr = NetRingCollectionGetFragmentRing(rings);
    for (UINT32 i = pr->BeginIndex; i != pr->EndIndex; i = NetRingIncrementIndex(pr, i))
        NetRingGetPacketAtIndex(pr, i)->Ignore = 1;
    pr->BeginIndex = pr->EndIndex;
    fr->BeginIndex = fr->NextIndex = fr->EndIndex;
}

static NTSTATUS CreateTxQ(NETADAPTER a, NETTXQUEUE_INIT *init)
{
    PWCX c = ACtx(a)->C;
    NET_PACKET_QUEUE_CONFIG cfg;
    NET_PACKET_QUEUE_CONFIG_INIT(&cfg, TxAdvance, TxNotify, TxCancel);
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, QCTX);
    NETPACKETQUEUE q;
    NTSTATUS st = NetTxQueueCreate(init, &attr, &cfg, &q);
    if (!NT_SUCCESS(st))
        return st;
    QCtx(q)->C = c;
    NET_EXTENSION_QUERY e;
    NET_EXTENSION_QUERY_INIT(&e, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
                             NetExtensionTypeFragment);
    NetTxQueueGetExtension(q, &e, &c->TxVa);
    c->TxQueue = q;
    return STATUS_SUCCESS;
}

static NTSTATUS CreateRxQ(NETADAPTER a, NETRXQUEUE_INIT *init)
{
    PWCX c = ACtx(a)->C;
    NET_PACKET_QUEUE_CONFIG cfg;
    NET_PACKET_QUEUE_CONFIG_INIT(&cfg, RxAdvance, RxNotify, RxCancel);
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, QCTX);
    NETPACKETQUEUE q;
    NTSTATUS st = NetRxQueueCreate(init, &attr, &cfg, &q);
    if (!NT_SUCCESS(st))
        return st;
    QCtx(q)->C = c;
    NET_EXTENSION_QUERY e;
    NET_EXTENSION_QUERY_INIT(&e, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
                             NetExtensionTypeFragment);
    NetRxQueueGetExtension(q, &e, &c->RxVa);
    c->RxQueue = q;
    return STATUS_SUCCESS;
}

static VOID SetRxFilter(NETADAPTER a, NETRECEIVEFILTER f)
{
    UNREFERENCED_PARAMETER(a);
    UNREFERENCED_PARAMETER(f);
}

/* ------------------------------------------------------------------ firmware side of the tasks (PASSIVE) */

/*
 * The regulatory database (CLM), the transmit-power caps and the module's calibration, as the Ethernet-mode driver
 * loads them (brcmf_c_process_clm_blob: "clmload" etc. in 1400-byte chunks, DL_TYPE_CLM). Without the CLM the
 * firmware has no country, so WLC_GET_RADIO reads WL_RADIO_COUNTRY_DISABLE (0x8) and every escan fails with
 * BCME_NOCHAN (-70): sessions 107c-107e, 2026-12-06. Must run before the interface goes up.
 */
static VOID LoadBlob(PWCX c, PCSTR var, const UCHAR *data, ULONG len)
{
    PWL_DEV d = &c->Dev;
    const ULONG chunk = 1400;
    PUCHAR buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, 12 + chunk, WL_TAG);
    if (!buf)
        return;
    NTSTATUS st = STATUS_SUCCESS;
    LONG fe = 0;
    for (ULONG off = 0; off < len && NT_SUCCESS(st); off += chunk) {
        ULONG n = min(chunk, len - off);
        USHORT flag = (USHORT)((1 << 12) | (off == 0 ? 2 : 0) | (off + n >= len ? 4 : 0));
        *(USHORT *)buf = flag;
        *(USHORT *)(buf + 2) = 2; /* DL_TYPE_CLM */
        *(ULONG *)(buf + 4) = n;
        *(ULONG *)(buf + 8) = 0;
        RtlCopyMemory(buf + 12, data + off, n);
        st = WlIovarSetErr(d, var, buf, 12 + n, &fe);
    }
    ExFreePoolWithTag(buf, WL_TAG);
    WlLog(d, "%s: %u bytes, %#x (firmware %ld)", var, len, st, fe);
}

/* `file`, else `legacy` (the J715's name in packages before 1.0.0.23), from the driver's own folder. */
static VOID LoadFileBlob(PWCX c, PCSTR var, PCWSTR file, PCWSTR legacy)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE dir, h;
    if (!NT_SUCCESS(IoGetDriverDirectory(WdfDriverWdmGetDriverObject(WdfGetDriver()), DriverDirectoryImage, 0, &dir))) {
        WlLog(&c->Dev, "%s: no driver directory", var);
        return;
    }
    NTSTATUS st = STATUS_OBJECT_NAME_NOT_FOUND;
    for (int k = 0; k < 2 && !NT_SUCCESS(st); k++) {
        PCWSTR f = k ? legacy : file;
        if (!f)
            break;
        RtlInitUnicodeString(&us, f);
        InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, dir, NULL);
        st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                          FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    }
    ZwClose(dir);
    if (!NT_SUCCESS(st)) {
        WlLog(&c->Dev, "%s: cannot open its file (%#x)", var, st);
        return;
    }
    PUCHAR buf = ExAllocatePool2(POOL_FLAG_PAGED, 256 * 1024, WL_TAG);
    if (buf) {
        st = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, 256 * 1024, NULL, NULL);
        if (NT_SUCCESS(st))
            LoadBlob(c, var, buf, (ULONG)iosb.Information);
        ExFreePoolWithTag(buf, WL_TAG);
    }
    ZwClose(h);
}

/*
 * Throughput (1.0.0.24, after upstream Glass PR #84 and f708366d; download 18.7 -> 354 Mbps on a J516c's BCM4388):
 * A-MSDU, TX beamforming (brcmfmac sets "txbf" in brcmf_c_preinit_dcmds), a block-ack window of 64 frames or more,
 * 20/40/80 MHz on 5 GHz and 20/40 MHz on 2.4 GHz ("bw_cap", brcmf_enable_bw40_2g, then "obss_coex" auto), frame
 * bursting (BRCMF_C_SET_FAKEFRAG, which brcmf_config_dongle sets after C_UP). The firmware takes some settings only
 * while the interface is down (BCME_NOTDOWN, -5: upstream sets bw_cap before C_UP for that reason) and some only while
 * it is up, so they are sent before C_UP and again after it. Each is read first, and its answer is logged; a refusal is
 * never fatal (the firmware keeps its own). raiseOnly: a value the firmware already has at v or above is kept, not set
 * (the block-ack window: a firmware that allows a larger one, as HE does up to 256, is not cut back to 64).
 */
static VOID TuneVar(PWCX c, PCSTR when, PCSTR name, ULONG v, BOOLEAN raiseOnly)
{
    PWL_DEV d = &c->Dev;
    ULONG was = 0;
    NTSTATUS gs = WlIovarGet(d, name, &was, sizeof(was));
    if (raiseOnly && NT_SUCCESS(gs) && was >= v) {
        WlLog(d, "%s: %s kept %lu (%lu or more is not lowered)", when, name, was, v);
        return;
    }
    LONG fe = 0;
    NTSTATUS st = WlIovarSetErr(d, name, &v, sizeof(v), &fe);
    if (NT_SUCCESS(gs))
        WlLog(d, "%s: %s = %lu: %#x (firmware %ld); it was %lu", when, name, v, st, fe, was);
    else
        WlLog(d, "%s: %s = %lu: %#x (firmware %ld); unreadable (%#x)", when, name, v, st, fe, gs);
}

/* "bw_cap" {u32 band (1: 5 GHz, 2: 2.4 GHz), u32 widths (0x1 20, 0x3 +40, 0x7 +80, 0xf +160 MHz)}, read with the band
 * as input. Widths are only added: a firmware that already allows 160 MHz keeps it. TRUE: this call raised them (the
 * firmware took the set). */
static BOOLEAN TuneBw(PWCX c, PCSTR when, ULONG band, ULONG want)
{
    PWL_DEV d = &c->Dev;
    PCSTR b = band == 1 ? "5 GHz" : "2.4 GHz";
    ULONG cur = band;
    NTSTATUS gs = WlIovarGet(d, "bw_cap", &cur, sizeof(cur));
    if (NT_SUCCESS(gs) && (cur & want) == want) {
        WlLog(d, "%s: bw_cap %s is %#lx already", when, b, cur);
        return FALSE;
    }
    ULONG set[2] = {band, NT_SUCCESS(gs) ? cur | want : want};
    LONG fe = 0;
    NTSTATUS st = WlIovarSetErr(d, "bw_cap", set, sizeof(set), &fe);
    WlLog(d, "%s: bw_cap %s = %#lx: %#x (firmware %ld); it was %#lx (read %#x)", when, b, set[1], st, fe,
          NT_SUCCESS(gs) ? cur : 0, gs);
    return NT_SUCCESS(st);
}

/*
 * obssDue: 20/40 MHz coexistence ("obss_coex" -1, BRCMF_OBSS_COEX_AUTO) is owed: a 2.4 GHz bw_cap raise succeeded and
 * the firmware has not taken it yet. brcmfmac's brcmf_cfg80211_attach sets it right after brcmf_enable_bw40_2g raised
 * 2.4 GHz to 40 MHz, so a 40 MHz link there falls back to 20 MHz next to 20 MHz neighbors (802.11n 20/40 BSS
 * coexistence). Logged; a refusal before C_UP is tried again after it, and is never fatal.
 */
static VOID TuneThroughput(PWCX c, BOOLEAN up, PBOOLEAN obssDue)
{
    PWL_DEV d = &c->Dev;
    PCSTR when = up ? "after C_UP" : "before C_UP";
    TuneBw(c, when, 1, 0x7);
    if (TuneBw(c, when, 2, 0x3))
        *obssDue = TRUE;
    if (*obssDue) {
        LONG coex = -1, fe = 0;
        NTSTATUS st = WlIovarSetErr(d, "obss_coex", &coex, sizeof(coex), &fe);
        WlLog(d, "%s: obss_coex = -1 (auto, after the 2.4 GHz 40 MHz raise): %#x (firmware %ld)", when, st, fe);
        if (NT_SUCCESS(st))
            *obssDue = FALSE;
    }
    TuneVar(c, when, "amsdu", 1, FALSE);
    TuneVar(c, when, "txbf", 1, FALSE);
    TuneVar(c, when, "ampdu_ba_wsize", 64, TRUE);
    if (up) {
        ULONG was = 0, one = 1;
        LONG ge = 0, fe = 0;
        NTSTATUS gs = WlIoctl(d, C_GET_FAKEFRAG, &was, sizeof(was), FALSE, &ge);
        NTSTATUS st = WlIoctl(d, C_SET_FAKEFRAG, &one, sizeof(one), TRUE, &fe);
        WlLog(d, "%s: C_SET_FAKEFRAG (frame bursting) = 1: %#x (firmware %ld); it was %lu (read %#x, firmware %ld)", when,
              st, fe, NT_SUCCESS(gs) ? was : 0, gs, ge);
    }
}

static VOID FirmwareInit(PWCX c)
{
    PWL_DEV d = &c->Dev;
    if (InterlockedCompareExchange(&c->FwIniting, 1, 0) != 0)
        return; /* one init per firmware boot (two Worker runs used to do it twice) */
    CHAR ver[256] = {0};
    if (NT_SUCCESS(WlIovarGet(d, "ver", ver, sizeof(ver) - 1)))
        WlLog(d, "firmware: %s", ver);
    LoadFileBlob(c, "clmload", L"wlan.clmb", L"kos.clmb");
    LoadFileBlob(c, "txcapload", L"wlan.txcb", L"kos.txcb");
    HV_WLAN_INFO *in = d->Info;
    if (in && in->blob_len[HV_WLAN_BLOB_WIFI_CAL] &&
        in->blob_off[HV_WLAN_BLOB_WIFI_CAL] + in->blob_len[HV_WLAN_BLOB_WIFI_CAL] <= d->InfoLen)
        LoadBlob(c, "calload", d->InfoVa + in->blob_off[HV_WLAN_BLOB_WIFI_CAL], in->blob_len[HV_WLAN_BLOB_WIFI_CAL]);
    UCHAR mask[18] = {0};
    static const UCHAR ev[] = {E_SET_SSID, E_AUTH, E_DEAUTH, E_DEAUTH_IND, E_ASSOC, E_DISASSOC, E_DISASSOC_IND, E_LINK,
                               E_PSK_SUP, E_IF, E_ESCAN_RESULT};
    for (ULONG i = 0; i < sizeof(ev); i++)
        mask[ev[i] / 8] |= (UCHAR)(1 << (ev[i] % 8));
    if (!NT_SUCCESS(WlIovarSet(d, "event_msgs", mask, sizeof(mask)))) {
        UCHAR ext[4 + 18] = {1, 3, 18, 0};
        RtlCopyMemory(ext + 4, mask, sizeof(mask));
        WlIovarSet(d, "event_msgs_ext", ext, sizeof(ext));
    }
    USHORT sv[3] = {0}, jv[4] = {0}, wv[8] = {0};
    c->ScanVer = NT_SUCCESS(WlIovarGet(d, "scan_ver", sv, sizeof(sv))) ? sv[2] : 1;
    /* join params version (brcmfmac feature.c): the "join_ver" iovar, else from the WLC version: v1 from WLC 17 on
     * (and 16.1+, 14.2, 14.4). This firmware (23.x) has no join_ver; 1.0.0.12 assumed v0, the firmware answered
     * BCME_BUFTOOSHORT and the C_SET_SSID fallback joined whichever BSS of the SSID it liked. */
    BOOLEAN haveJv = NT_SUCCESS(WlIovarGet(d, "join_ver", jv, sizeof(jv)));
    BOOLEAN haveWv = NT_SUCCESS(WlIovarGet(d, "wlc_ver", wv, sizeof(wv)));
    if (haveJv)
        c->JoinVer = jv[2];
    else if (haveWv)
        c->JoinVer = (wv[6] == 14 && (wv[7] == 2 || wv[7] == 4)) || (wv[6] == 16 && wv[7] >= 1) || wv[6] >= 17 ? 1 : 0;
    else
        c->JoinVer = 0;
    if (c->JoinVer > 1)
        c->JoinVer = 1;
    if (c->ScanVer < 1 || c->ScanVer > 4)
        c->ScanVer = 1;
    WlLog(d, "scan params v%u, join params v%u (join_ver %s, wlc_ver %u.%u)", c->ScanVer, c->JoinVer,
          haveJv ? "answered" : "absent", wv[6], wv[7]);
    /* no roaming by the firmware: it moved to another AP of the SSID on its own (1.0.0.21, ~1 min after connecting),
     * the new AP's 4-way handshake then failed because Windows did not know, and Windows dropped the connection.
     * Windows decides when to roam. */
    WlIovarSetInt(d, "roam_off", 1);
    WlIoctlInt(d, C_SET_INFRA, 1);
    BOOLEAN obssDue = FALSE;
    TuneThroughput(c, FALSE, &obssDue);
    WlIoctlInt(d, C_UP, 1);
    WlIoctlInt(d, C_SET_PM, 0);
    WlIovarSetInt(d, "mpc", 0);
    WlIovarSetInt(d, "sup_wpa", 0); /* the host supplicant does the 4-way handshake */
    WlIovarSetInt(d, "allmulti", 1); /* every multicast frame up (IPv6 neighbor discovery, mDNS): Windows' multicast
                                      * list (WDI_SET_MULTICAST_LIST) is not programmed into the firmware */
    TuneThroughput(c, TRUE, &obssDue);
    InterlockedExchange(&c->FwReady, 1);
}

static VOID Sleep(ULONG ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)ms * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static NTSTATUS StartEscan(PWCX c)
{
    UCHAR buf[8 + 80] = {0};
    ULONG n;
    PUCHAR p = buf + 8;
    *(ULONG *)buf = c->ScanVer;     /* escan request version = scan params version */
    *(USHORT *)(buf + 4) = 1;       /* WL_ESCAN_ACTION_START */
    *(USHORT *)(buf + 6) = 0x1234;
    if (c->ScanVer == 1) {
        /* ssid(36) bssid(6) bss_type scan_type nprobes active passive home channel_num */
        RtlFillMemory(p + 36, 6, 0xff);
        p[42] = 2;                   /* DOT11_BSSTYPE_ANY */
        p[43] = 1;                   /* passive: no SSID given */
        for (int i = 0; i < 4; i++)
            *(LONG *)(p + 44 + 4 * i) = -1;
        n = 64;
    } else {
        ULONG ext = c->ScanVer >= 4 ? 4 : 0;
        *(USHORT *)p = (USHORT)c->ScanVer;
        RtlFillMemory(p + 40, 6, 0xff);
        p[46] = 2;
        *(ULONG *)(p + 48) = 1;      /* scan_type: passive */
        for (int i = 0; i < 4; i++)
            *(LONG *)(p + 52 + ext + 4 * i) = -1;
        n = 72 + ext;                /* through channel_num */
        *(USHORT *)(p + 2) = (USHORT)n;
    }
    c->NBss = 0;
    PWL_DEV d = &c->Dev;
    LONG fe = 0;
    NTSTATUS st = WlIovarSetErr(d, "escan", buf, 8 + n, &fe);
    InterlockedIncrement(&c->Scans);
    if (st || fe || Chatty(c))
        WlLog(d, "escan v%u: %#x (firmware %ld)", c->ScanVer, st, fe);
    if (!NT_SUCCESS(st) && c->ScanVer == 4) { /* v4 params have been seen with request version 3 */
        *(ULONG *)buf = 3;
        st = WlIovarSetErr(d, "escan", buf, 8 + n, &fe);
        WlLog(d, "escan v4 params, request v3: %#x (firmware %ld)", st, fe);
    }
    /* session 107c: every escan failed (0xc0000001) under WiFiCx while the Ethernet-mode driver's identical request
     * works; say why, and try the remedies its code points to: interface down (-4) or radio off (-9) -> radio on +
     * C_UP; busy (-16) -> abort the firmware's scan first; anything else -> C_UP once */
    for (int attempt = 0; attempt < 2 && !NT_SUCCESS(st); attempt++) {
        ULONG radio = 0xffffffff, one = 1;
        LONG e1 = 0, e2 = 0, e3 = 0;
        WlIoctl(d, 37 /* WLC_GET_RADIO */, &radio, sizeof(radio), FALSE, &e1);
        if (fe == -16) {
            UCHAR ab[8 + 80];
            RtlCopyMemory(ab, buf, sizeof(ab));
            *(USHORT *)(ab + 4) = 3; /* WL_ESCAN_ACTION_ABORT */
            WlIovarSetErr(d, "escan", ab, 8 + n, &e2);
            Sleep(100);
        } else {
            ULONG on = 0x10000; /* WL_RADIO_SW_DISABLE in the mask, 0 in the value: software radio on */
            WlIoctl(d, 38 /* WLC_SET_RADIO */, &on, sizeof(on), TRUE, &e2);
            WlIoctl(d, C_UP, &one, sizeof(one), TRUE, &e3);
            Sleep(50);
        }
        st = WlIovarSetErr(d, "escan", buf, 8 + n, &fe);
        WlLog(d, "escan retry %d: %#x (firmware %ld); radio was %#x (%ld), remedy %ld/%ld", attempt + 1, st, fe, radio, e1,
              e2, e3);
    }
    WlLogFlush(d);
    return st;
}

static VOID FinishScan(PWCX c, NDIS_STATUS status)
{
    TLV_CONTEXT t = Ctx(c);
    if (!InterlockedExchange(&c->Scanning, 0))
        return;
    InterlockedExchange(&c->ScanDone, 0);
    ULONG n = c->NBss;
    LARGE_INTEGER now;
    KeQuerySystemTimePrecise(&now);
    if (Chatty(c))
        WlLog(&c->Dev, "scan done: %u networks (%ld results seen, %ld dropped)", n, c->BssSeen, c->BssDropped);
    if (n) {
        WDI_BSS_ENTRY_CONTAINER *e = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*e) * n, WL_TAG);
        PUCHAR *frames = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(PUCHAR) * n, WL_TAG);
        if (e && frames) {
            for (ULONG i = 0; i < n; i++) {
                BSS *b = &c->Bss[i];
                /* probe-response body: timestamp, beacon interval, capability, IEs */
                ULONG fl = 12 + b->IeLen;
                frames[i] = ExAllocatePool2(POOL_FLAG_NON_PAGED, fl, WL_TAG);
                if (!frames[i])
                    continue;
                *(USHORT *)(frames[i] + 8) = b->BeaconPeriod;
                *(USHORT *)(frames[i] + 10) = b->Capability;
                RtlCopyMemory(frames[i] + 12, b->Ies, b->IeLen);
                RtlCopyMemory(&e[i].BSSID, b->Bssid, 6);
                e[i].Optional.ProbeResponseFrame_IsPresent = 1;
                e[i].ProbeResponseFrame.ElementCount = fl;
                e[i].ProbeResponseFrame.pElements = frames[i];
                /* when it was seen (system time, 100 ns): without it Windows' network list stayed empty although
                 * 34 entries were indicated (session 107g) */
                e[i].Optional.EntryAgeInfo_IsPresent = 1;
                e[i].EntryAgeInfo.HostTimeStamp = (UINT64)now.QuadPart;
                e[i].EntryAgeInfo.CachedInformation = FALSE;
                e[i].SignalInfo.RSSI = b->Rssi;
                e[i].SignalInfo.LinkQuality = (UINT32)(b->Rssi >= -40 ? 100 : b->Rssi <= -90 ? 0 : (b->Rssi + 90) * 2);
                e[i].ChannelInfo.ChannelNumber = b->Channel;
                e[i].ChannelInfo.BandId = b->Band;
            }
            WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS ind;
            RtlZeroMemory(&ind, sizeof(ind));
            ind.Optional.DeviceDescriptor_IsPresent = 1;
            ind.DeviceDescriptor.ElementCount = n;
            ind.DeviceDescriptor.pElements = e;
            ULONG len = 0;
            UINT8 *out = NULL;
            NDIS_STATUS gs = GenerateWdiIndicationBssEntryList(&ind, sizeof(WDI_MESSAGE_HEADER), &t, &len, &out);
            if (Chatty(c) || gs != NDIS_STATUS_SUCCESS)
                WlLog(&c->Dev, "BSS list for Windows: %u entries, %lu bytes, generator %#x (port %u, transaction %lu)", n,
                      len, gs, c->ScanPort, c->ScanTid);
            if (gs == NDIS_STATUS_SUCCESS) {
                Indicate(c, WDI_INDICATION_BSS_ENTRY_LIST, c->ScanPort, c->ScanTid, NDIS_STATUS_SUCCESS, out, len);
                /* and once more unsolicited (transaction 0), which WDI also accepts outside a task: the BSS cache
                 * merges duplicates by BSSID */
                Indicate(c, WDI_INDICATION_BSS_ENTRY_LIST, c->ScanPort, 0, NDIS_STATUS_SUCCESS, out, len);
                FreeGenerated(out);
            }
            for (ULONG i = 0; i < n; i++)
                if (frames[i])
                    ExFreePoolWithTag(frames[i], WL_TAG);
        }
        if (e)
            ExFreePoolWithTag(e, WL_TAG);
        if (frames)
            ExFreePoolWithTag(frames, WL_TAG);
    }
    Indicate(c, WDI_INDICATION_SCAN_COMPLETE, c->ScanPort, c->ScanTid, status, NULL, 0);
}

static NTSTATUS JoinBss(PWCX c, const UCHAR *ssid, ULONG ssidLen)
{
    PWL_DEV d = &c->Dev;
    if (c->Auth == WDI_AUTH_ALGO_RSNA_PSK) {
        WlIovarSetInt(d, "wsec", 4);        /* AES */
        WlIovarSetInt(d, "wpa_auth", 0x80); /* WPA2-PSK; the host supplicant keys it */
    } else {
        WlIovarSetInt(d, "wsec", 0);
        WlIovarSetInt(d, "wpa_auth", 0);
    }
    WlIovarSetInt(d, "sup_wpa", 0);
    WlIovarSetInt(d, "auth", 0);
    /* brcmf_ext_join_params_le (v0) / brcmf_ext_join_params_v1_le (v1), one chanspec (brcmfmac join_param.c):
     *   [v1: u16 version 1, u16 pad] ssid {u32 len, 32 bytes} scan {u8 type 0, 3 pad, nprobes, active, passive,
     *   home = -1} assoc {[v1: u16 version 1, u16 flags 0] bssid[6], u16 bssid_cnt 0 (= "the single bssid"),
     *   u32 chanspec_num 1, u16 chanspec}. */
    UCHAR jp[96] = {0};
    ULONG n = 0, ver = c->JoinVer;
    USHORT cs = (USHORT)(c->ConnChannel | 0x1000 /* 20 MHz */ |
                         (c->ConnBand == WDI_BAND_ID_5000 ? 0xc000 : c->ConnBand == WDI_BAND_ID_6000 ? 0x8000 : 0));
    if (ver) {
        *(USHORT *)jp = 1;
        n = 4;
    }
    *(ULONG *)(jp + n) = ssidLen;
    RtlCopyMemory(jp + n + 4, ssid, ssidLen);
    n += 36;
    jp[n] = 0;                    /* scan type: default */
    *(LONG *)(jp + n + 4) = 16;   /* nprobes: brcmfmac's 320 ms active dwell / 20 ms probe interval */
    *(LONG *)(jp + n + 8) = 320;  /* active dwell (ms): a known channel, so wait for the AP's answer */
    *(LONG *)(jp + n + 12) = 400; /* passive dwell (ms) */
    *(LONG *)(jp + n + 16) = -1;  /* home time: default */
    n += 20;
    ULONG assoc = n; /* the assoc params start here (the C_SET_SSID form reuses them) */
    if (ver) {
        *(USHORT *)(jp + n) = 1;
        n += 4;
    }
    if (c->JoinMode >= 2)
        RtlFillMemory(jp + n, 6, 0xff); /* any BSS of the SSID */
    else
        RtlCopyMemory(jp + n, c->ConnBssid, 6);
    n += 8; /* bssid, bssid_cnt 0 */
    if (c->JoinMode == 0) {
        *(ULONG *)(jp + n) = 1; /* chanspec_num */
        *(USHORT *)(jp + n + 4) = cs;
        n += 6;
    } else {
        *(ULONG *)(jp + n) = 0; /* chanspec_num 0: every channel */
        n += 4;
    }
    LONG jfe = 0;
    NTSTATUS st = WlIovarSetErr(d, "join", jp, n, &jfe);
    WlLog(d, "join mode %ld (params v%lu, %lu bytes) ch %u chanspec %#x: %#x (firmware %ld)%s", c->JoinMode, ver, n,
          c->ConnChannel, cs, st, jfe,
          NT_SUCCESS(st) ? "" : "; falling back to C_SET_SSID");
    if (!NT_SUCCESS(st)) {
        /* brcmf_join_params[_v1]: ssid + the same assoc params (with the BSSID and the chanspec, so the firmware
         * joins that BSS and not another one of the SSID) */
        UCHAR sp[96] = {0};
        RtlCopyMemory(sp, jp + (ver ? 4 : 0), 36);
        RtlCopyMemory(sp + 36, jp + assoc, n - assoc);
        ULONG sl = 36 + (n - assoc);
        LONG sfe = 0;
        st = WlIoctl(d, C_SET_SSID, sp, sl, TRUE, &sfe);
        WlLog(d, "C_SET_SSID (%lu bytes): %#x (firmware %ld)", sl, st, sfe);
    }
    return st;
}

/* The NetAdapter's own media state (NDIS link state): connected from the association on, so that the 4-way
 * handshake's EAPOL frames are passed up; disconnected when the link goes. */
static VOID SetMedia(PWCX c, BOOLEAN up, ULONG kbps)
{
    if (!c->Adapter)
        return;
    NET_ADAPTER_LINK_STATE ls;
    NET_ADAPTER_LINK_STATE_INIT(&ls, up ? (ULONG64)kbps * 1000 : NET_ADAPTER_LINK_SPEED_UNKNOWN,
                                up ? MediaConnectStateConnected : MediaConnectStateDisconnected, MediaDuplexStateFull,
                                NetAdapterPauseFunctionTypeUnsupported, NetAdapterAutoNegotiationFlagNone);
    NetAdapterSetLinkState(c->Adapter, &ls);
    WlLog(&c->Dev, "NetAdapter media state: %s", up ? "connected" : "disconnected");
}

/* After a successful association the link is up: Microsoft's WiFiCx sample indicates this right after the association
 * result. Speeds in kbps (the firmware's WLC_GET_RATE is in 500 kbps units). */
static VOID IndicateLinkUp(PWCX c)
{
    TLV_CONTEXT t = Ctx(c);
    ULONG rate = 0;
    LONG fe = 0;
    WlIoctl(&c->Dev, 12 /* WLC_GET_RATE */, &rate, sizeof(rate), FALSE, &fe);
    ULONG kbps = rate && rate < 20000 ? rate * 500 : 433300;
    INT32 rssi = -60;
    for (ULONG i = 0; i < c->NBss; i++)
        if (RtlEqualMemory(c->Bss[i].Bssid, c->ConnBssid, 6)) {
            rssi = c->Bss[i].Rssi;
            break;
        }
    LONG q = 2 * (rssi + 100);
    WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS p;
    WDI_LINK_INFO_CONTAINER li;
    RtlZeroMemory(&p, sizeof(p));
    RtlZeroMemory(&li, sizeof(li));
    RtlCopyMemory(&p.LinkStateChangeParameters.PeerMACAddress, c->ConnBssid, 6);
    p.LinkStateChangeParameters.TxLinkSpeed = kbps;
    p.LinkStateChangeParameters.RxLinkSpeed = kbps;
    p.LinkStateChangeParameters.LinkQuality = (UINT8)(q < 0 ? 0 : q > 100 ? 100 : q);
    RtlCopyMemory(&li.LocalLinkMACAddress, c->Mac, 6);
    RtlCopyMemory(&li.PeerLinkMACAddress, c->ConnBssid, 6);
    li.ChannelNumber = c->ConnChannel;
    li.BandId = c->ConnBand;
    li.RSSI = rssi;
    li.Bandwidth = c->ConnBand == WDI_BAND_ID_2400 ? 20 : 80;
    p.LinkInfo.ElementCount = 1;
    p.LinkInfo.pElements = &li;
    ULONG len = 0;
    UINT8 *out = NULL;
    NDIS_STATUS st = GenerateWdiIndicationLinkStateChange(&p, sizeof(WDI_MESSAGE_HEADER), &t, &len, &out);
    if (st == NDIS_STATUS_SUCCESS) {
        Indicate(c, WDI_INDICATION_LINK_STATE_CHANGE, c->ConnPort, 0, NDIS_STATUS_SUCCESS, out, len);
        FreeGenerated(out);
    }
    WlLog(&c->Dev, "link up: %lu kbps (rate %lu, fw %ld), RSSI %ld, quality %ld: %#x", kbps, rate, fe, (LONG)rssi, q, st);
    SetMedia(c, TRUE, kbps);
}

/* The PHY the association runs on, from the AP's IEs (association response, else beacon): HE (extension 35),
 * VHT (191), HT (45), else the band's legacy PHY. */
static WDI_PHY_TYPE PhyOf(const UCHAR *ie, ULONG len, UCHAR band)
{
    BOOLEAN ht = FALSE, vht = FALSE, he = FALSE;
    for (ULONG o = 0; ie && o + 2 <= len && o + 2 + ie[o + 1] <= len; o += 2 + ie[o + 1]) {
        if (ie[o] == 45)
            ht = TRUE;
        else if (ie[o] == 191)
            vht = TRUE;
        else if (ie[o] == 255 && ie[o + 1] >= 1 && ie[o + 2] == 35)
            he = TRUE;
    }
    return he ? WDI_PHY_TYPE_HE : vht ? WDI_PHY_TYPE_VHT : ht ? WDI_PHY_TYPE_HT
           : band == WDI_BAND_ID_2400 ? WDI_PHY_TYPE_ERP : WDI_PHY_TYPE_OFDM;
}

/*
 * Authorize the AP's station entry (SCB) and turn power save off again (1.0.0.24, upstream Glass PR #84): once the
 * pairwise key is in (AddKeys), or on an open network once the association is up (FinishConnect). wpa_supplicant asks
 * for the same when it opens the port, after its 4-way handshake or right after an open association
 * (NL80211_STA_FLAG_AUTHORIZED, which brcmfmac's brcmf_cfg80211_change_station sends as BRCMF_C_SET_SCB_AUTHORIZE with
 * the peer's address). Without it the BCM4388 firmware withholds A-MPDU block-ack both ways: upstream measured
 * 18.7 Mbps download without, 354 Mbps with. `peer` is the address the pairwise key was set for (Windows'
 * PeerMacAddress, else the BSSID joined; the BSSID joined on an open network); an all-zero one is not sent, as
 * upstream. Neither call is fatal: the connection works as before if the firmware refuses. Addresses are logged by
 * their last byte only.
 */
static VOID AuthorizePeer(PWCX c, const UCHAR *peer, PCSTR why)
{
    PWL_DEV d = &c->Dev;
    UCHAR a[6];
    ULONG pm = 0;
    LONG fe = 0, pfe = 0;
    RtlCopyMemory(a, peer, 6);
    BOOLEAN zero = !(a[0] | a[1] | a[2] | a[3] | a[4] | a[5]);
    NTSTATUS st = zero ? STATUS_INVALID_ADDRESS : WlIoctl(d, C_SET_SCB_AUTHORIZE, a, sizeof(a), TRUE, &fe);
    NTSTATUS ps = WlIoctl(d, C_SET_PM, &pm, sizeof(pm), TRUE, &pfe);
    if (zero)
        WlLog(d, "%s: C_SET_SCB_AUTHORIZE not sent: the peer address is all zero; PM 0 again: %#x (firmware %ld)",
              why, ps, pfe);
    else
        WlLog(d, "%s: C_SET_SCB_AUTHORIZE for xx:xx:xx:xx:xx:%02x: %#x (firmware %ld); PM 0 again: %#x (firmware %ld)",
              why, a[5], st, fe, ps, pfe);
}

static VOID FinishConnect(PWCX c, BOOLEAN ok)
{
    TLV_CONTEXT t = Ctx(c);
    PWL_DEV d = &c->Dev;
    if (!InterlockedExchange(&c->Connecting, 0))
        return;
    WdfTimerStop(c->Timer, FALSE);
    if (ok) { /* the BSS the firmware joined: its address is the authenticator's in the 4-way handshake */
        UCHAR bssid[6] = {0};
        LONG bfe = 0;
        if (NT_SUCCESS(WlIoctl(d, 23 /* WLC_GET_BSSID */, bssid, sizeof(bssid), FALSE, &bfe)) &&
            !RtlEqualMemory(bssid, c->ConnBssid, 6) && (bssid[0] | bssid[1] | bssid[2] | bssid[3] | bssid[4] | bssid[5])) {
            WlLog(d, "the firmware joined xx:xx:xx:xx:xx:%02x, not the BSS Windows chose: reporting that one", bssid[5]);
            RtlCopyMemory(c->ConnBssid, bssid, 6);
            for (ULONG i = 0; i < c->NBss; i++)
                if (RtlEqualMemory(c->Bss[i].Bssid, bssid, 6)) {
                    c->ConnChannel = c->Bss[i].Channel;
                    c->ConnBand = c->Bss[i].Band;
                    break;
                }
        }
    }
    WDI_ASSOCIATION_RESULT_CONTAINER r;
    RtlZeroMemory(&r, sizeof(r));
    RtlCopyMemory(&r.BSSID, c->ConnBssid, 6);
    r.AssociationResultParameters.AssociationStatus = ok ? WDI_ASSOC_STATUS_SUCCESS : WDI_ASSOC_STATUS_FAILURE;
    r.AssociationResultParameters.StatusCode = ok ? 0 : c->FailReason;
    r.AssociationResultParameters.AuthAlgorithm = c->Auth;
    r.AssociationResultParameters.UnicastCipherAlgorithm = c->Ucast;
    r.AssociationResultParameters.MulticastDataCipherAlgorithm = c->Mcast;
    r.AssociationResultParameters.MulticastMgmtCipherAlgorithm = WDI_CIPHER_ALGO_NONE;
    r.AssociationResultParameters.PortAuthorized = FALSE;
    r.AssociationResultParameters.WMMQoSEnabled = FALSE;
    r.AssociationResultParameters.DSInfo = WDI_DS_UNKNOWN;
    r.AssociationResultParameters.BandID = c->ConnBand;
    PUCHAR req = NULL, resp = NULL, bcn = NULL;
    WDI_PHY_TYPE phy = c->ConnBand == WDI_BAND_ID_2400 ? WDI_PHY_TYPE_ERP : WDI_PHY_TYPE_OFDM;
    USHORT cap = 0x0011; /* ESS, privacy: replaced by the BSS's own capability below */
    for (ULONG i = 0; i < c->NBss; i++)
        if (RtlEqualMemory(c->Bss[i].Bssid, c->ConnBssid, 6)) {
            cap = c->Bss[i].Capability;
            phy = PhyOf(c->Bss[i].Ies, c->Bss[i].IeLen, c->ConnBand);
            break;
        }
    if (ok) {
        /* the frames' bodies: our request's and the AP's response IEs, and the AP's beacon */
        /* "assoc_info" (wl_assoc_info_t: req_len, resp_len, flags, req {capability, listen}, reassoc bssid,
         * resp {capability, status, AID}): the firmware refuses a buffer shorter than the whole record (brcmfmac asks
         * with WL_ASSOC_INFO_MAX = 512). 1.0.0.15 asked with 8 bytes, so the request/response frames (and with them
         * our RSN IE, which Windows puts into M2) never reached Windows. */
        UCHAR ai[512];
        RtlZeroMemory(ai, sizeof(ai));
        NTSTATUS ais = WlIovarGet(d, "assoc_info", ai, sizeof(ai));
        ULONG il[2] = {*(ULONG *)ai, *(ULONG *)(ai + 4)};
        USHORT rqCap = *(USHORT *)(ai + 12), rqListen = *(USHORT *)(ai + 14);
        USHORT rsCap = *(USHORT *)(ai + 22), rsStatus = *(USHORT *)(ai + 24), rsAid = *(USHORT *)(ai + 26);
        WlLog(d, "assoc_info: %#x, request IEs %lu, response IEs %lu; capability %#x/%#x, listen %u, status %u, AID %#x",
              ais, il[0], il[1], rqCap, rsCap, rqListen, rsStatus, rsAid);
        if (NT_SUCCESS(ais)) {
            if (il[0] && il[0] <= 1024 && (req = ExAllocatePool2(POOL_FLAG_NON_PAGED, 4 + 1024, WL_TAG))) {
                RtlZeroMemory(req, 4);
                *(USHORT *)req = rqCap ? rqCap : cap;              /* capability */
                *(USHORT *)(req + 2) = rqListen ? rqListen : 10;   /* listen interval */
                NTSTATUS qs = WlIovarGet(d, "assoc_req_ies", req + 4, 1024);
                if (!NT_SUCCESS(qs))
                    WlLog(d, "assoc_req_ies: %#x", qs);
                if (NT_SUCCESS(qs)) {
                    r.Optional.AssociationRequestFrame_IsPresent = 1;
                    r.AssociationRequestFrame.ElementCount = 4 + il[0]; /* capability, listen interval, IEs */
                    r.AssociationRequestFrame.pElements = req;
                }
            }
            if (il[1] && il[1] <= 1024 && (resp = ExAllocatePool2(POOL_FLAG_NON_PAGED, 6 + 1024, WL_TAG))) {
                RtlZeroMemory(resp, 6);
                *(USHORT *)resp = rsCap ? rsCap : cap;              /* capability */
                *(USHORT *)(resp + 2) = rsStatus;                   /* status */
                *(USHORT *)(resp + 4) = rsAid ? rsAid : 0xc001;     /* AID */
                NTSTATUS ps = WlIovarGet(d, "assoc_resp_ies", resp + 6, 1024);
                if (!NT_SUCCESS(ps))
                    WlLog(d, "assoc_resp_ies: %#x", ps);
                if (NT_SUCCESS(ps)) {
                    phy = PhyOf(resp + 6, il[1], c->ConnBand);
                    r.Optional.AssociationResponseFrame_IsPresent = 1;
                    r.AssociationResponseFrame.ElementCount = 6 + il[1]; /* capability, status, AID, IEs */
                    r.AssociationResponseFrame.pElements = resp;
                }
            }
        }
        for (ULONG i = 0; i < c->NBss; i++) {
            BSS *b = &c->Bss[i];
            if (RtlEqualMemory(b->Bssid, c->ConnBssid, 6) && (bcn = ExAllocatePool2(POOL_FLAG_NON_PAGED, 12 + b->IeLen, WL_TAG))) {
                *(USHORT *)(bcn + 8) = b->BeaconPeriod;
                *(USHORT *)(bcn + 10) = b->Capability;
                RtlCopyMemory(bcn + 12, b->Ies, b->IeLen);
                r.Optional.BeaconProbeResponse_IsPresent = 1;
                r.BeaconProbeResponse.ElementCount = 12 + b->IeLen;
                r.BeaconProbeResponse.pElements = bcn;
                break;
            }
        }
        WlFlowCreate(d, c->ConnBssid); /* EAPOL goes out through the data path before the port opens */
        /* an open network has no pairwise key to wait for: its port opens with the association, so the AP's station
         * entry is authorized now that the flowring is created (wpa_supplicant authorizes an open network's port
         * too) */
        if (c->Auth == WDI_AUTH_ALGO_80211_OPEN)
            AuthorizePeer(c, c->ConnBssid, d->FlowUp ? "open network, flowring up" : "open network, flowring not up");
    }
    /* ActivePhyTypeList is not optional in the association result (Microsoft's sample sends it): with none, Windows
     * never logged "association succeeded" (event 11001) and so never ran the 4-way handshake. */
    r.ActivePhyTypeList.ElementCount = 1;
    r.ActivePhyTypeList.pElements = &phy;
    WlLog(d, "association result: PHY %u, capability %#x, request %lu + response %lu + beacon %lu bytes",
          (ULONG)phy, cap, r.AssociationRequestFrame.ElementCount, r.AssociationResponseFrame.ElementCount,
          r.BeaconProbeResponse.ElementCount);
    WDI_INDICATION_ASSOCIATION_RESULT_LIST list;
    RtlZeroMemory(&list, sizeof(list));
    list.AssociationResults.ElementCount = 1;
    list.AssociationResults.pElements = &r;
    ULONG len = 0;
    UINT8 *out = NULL;
    NDIS_STATUS ags = GenerateWdiIndicationAssociationResult(&list, sizeof(WDI_MESSAGE_HEADER), &t, &len, &out);
    WlLog(d, "association result to Windows: generator %#x, %lu bytes (port %u, unsolicited; connect task %lu)", ags, len,
          c->ConnPort, c->ConnTid);
    if (ags == NDIS_STATUS_SUCCESS) {
        /* unsolicited (OID_WDI_TASK_CONNECT lists it so): TransactionId 0, as for every unsolicited indication. With
         * the connect task's id Windows never logged "association succeeded" and never ran the 4-way handshake. */
        Indicate(c, WDI_INDICATION_ASSOCIATION_RESULT, c->ConnPort, 0, NDIS_STATUS_SUCCESS, out, len);
        FreeGenerated(out);
    }
    if (ok)
        IndicateLinkUp(c);
    if (req)
        ExFreePoolWithTag(req, WL_TAG);
    if (resp)
        ExFreePoolWithTag(resp, WL_TAG);
    if (bcn)
        ExFreePoolWithTag(bcn, WL_TAG);
    InterlockedExchange(&c->Connected, ok ? 1 : 0);
    Indicate(c, WDI_INDICATION_CONNECT_COMPLETE, c->ConnPort, c->ConnTid, ok ? NDIS_STATUS_SUCCESS : NDIS_STATUS_FAILURE,
             NULL, 0);
    WlLog(d, "connect %s", ok ? "done" : "failed");
    LogStats(c, "at connect");
    FlushLog(c);
}

static VOID LinkLost(PWCX c)
{
    TLV_CONTEXT t = Ctx(c);
    if (!InterlockedExchange(&c->Connected, 0))
        return;
    LogStats(c, "at link loss");
    SetMedia(c, FALSE, 0);
    WlFlowDelete(&c->Dev);
    WDI_INDICATION_DISASSOCIATION_PARAMETERS p;
    RtlZeroMemory(&p, sizeof(p));
    RtlCopyMemory(&p.DisconnectIndicationParameters.MacAddress, c->ConnBssid, 6);
    p.DisconnectIndicationParameters.DisassociationWABIReason = WDI_ASSOC_STATUS_FAILURE;
    ULONG len = 0;
    UINT8 *out = NULL;
    if (GenerateWdiIndicationDisassociation(&p, sizeof(WDI_MESSAGE_HEADER), &t, &len, &out) == NDIS_STATUS_SUCCESS) {
        Indicate(c, WDI_INDICATION_DISASSOCIATION, c->ConnPort, 0, NDIS_STATUS_SUCCESS, out, len);
        FreeGenerated(out);
    }
}

static NDIS_STATUS AddKeys(PWCX c, PUCHAR tlv, ULONG tlvLen)
{
    TLV_CONTEXT t = Ctx(c);
    WDI_SET_ADD_CIPHER_KEYS_PARAMETERS p;
    RtlZeroMemory(&p, sizeof(p));
    NDIS_STATUS st = ParseWdiSetAddCipherKeys(tlvLen, tlv, &t, &p);
    if (st != NDIS_STATUS_SUCCESS)
        return st;
    BOOLEAN pairwiseIn = FALSE;
    UCHAR peer[6] = {0}; /* the address the pairwise key was set for: the station entry to authorize */
    for (ULONG i = 0; i < p.SetCipherKey.ElementCount; i++) {
        WDI_SET_ADD_CIPHER_KEYS_CONTAINER *k = &p.SetCipherKey.pElements[i];
        if (!k->Optional.CCMPKey_IsPresent || k->CCMPKey.ElementCount != 16)
            continue;
        UCHAR key[164] = {0};
        BOOLEAN pairwise = k->CipherKeyTypeInfo.KeyType == WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY;
        if (pairwise) { /* M4 must leave unencrypted: let the firmware send what is queued first (brcmfmac waits too) */
            ULONG w = 0;
            while (*(volatile ULONG *)&c->Dev.TxInFlight && w < 500) {
                Sleep(5);
                w += 5;
            }
            WlLog(&c->Dev, "pairwise key after %lu ms (%lu frames still queued)", w, *(volatile ULONG *)&c->Dev.TxInFlight);
        }
        *(ULONG *)(key + 0) = pairwise ? 0 : (k->Optional.CipherKeyID_IsPresent ? k->CipherKeyID.CipherKeyID : 1);
        *(ULONG *)(key + 4) = 16;
        RtlCopyMemory(key + 8, k->CCMPKey.pElements, 16);
        *(ULONG *)(key + 112) = 4;                          /* CRYPTO_ALGO_AES_CCM */
        *(ULONG *)(key + 116) = pairwise ? 0 : 2;           /* group: BRCMF_PRIMARY_KEY */
        if (k->Optional.ReceiveSequenceCount_IsPresent) {
            const UINT8 *s = k->ReceiveSequenceCount.ReceiveSequenceCount;
            *(ULONG *)(key + 132) = 1;                      /* iv_initialized */
            *(ULONG *)(key + 140) = ((ULONG)s[5] << 24) | ((ULONG)s[4] << 16) | ((ULONG)s[3] << 8) | s[2];
            *(USHORT *)(key + 144) = (USHORT)((s[1] << 8) | s[0]);
        }
        if (pairwise)
            RtlCopyMemory(key + 156, k->Optional.PeerMacAddress_IsPresent ? (PUCHAR)&k->PeerMacAddress : c->ConnBssid, 6);
        NTSTATUS s2 = WlIovarSet(&c->Dev, "wsec_key", key, sizeof(key)); /* brcmf_wsec_key_le: 164 bytes */
        WlLog(&c->Dev, "%s key %u: %#x", pairwise ? "pairwise" : "group", *(ULONG *)key, s2);
        if (pairwise && NT_SUCCESS(s2)) {
            pairwiseIn = TRUE;
            RtlCopyMemory(peer, key + 156, 6);
        }
    }
    CleanupParsedWdiSetAddCipherKeys(&p);
    if (pairwiseIn) /* after every key of this request (a group key that came with it is in too) */
        AuthorizePeer(c, peer, "pairwise key in");
    return NDIS_STATUS_SUCCESS;
}

static VOID HandleCommand(PWCX c, WIFIREQUEST r)
{
    UINT in = 0, out = 0;
    PUCHAR b = (PUCHAR)WifiRequestGetInOutBuffer(r, &in, &out);
    UINT16 id = WifiRequestGetMessageId(r);
    WDI_MESSAGE_HEADER *h = (WDI_MESSAGE_HEADER *)b;
    PUCHAR tlv = b + sizeof(*h);
    ULONG tlvLen = in > sizeof(*h) ? in - sizeof(*h) : 0;
    TLV_CONTEXT t = Ctx(c);
    PWL_DEV d = &c->Dev;
    if (id < sizeof(c->CmdLogged) && c->CmdLogged[id] < 16 && (id != WDI_TASK_SCAN || Chatty(c))) {
        c->CmdLogged[id]++;
        WlLog(d, "WDI %u: port %u, transaction %llu, %lu bytes", id, h ? h->PortId : 0, h ? (ULONG64)h->TransactionId : 0,
              (ULONG)in);
    }

    switch (id) {
    case WDI_TASK_OPEN:
        Complete(r, NDIS_STATUS_SUCCESS, NULL, 0);
        Indicate(c, WDI_INDICATION_OPEN_COMPLETE, h->PortId, h->TransactionId, NDIS_STATUS_SUCCESS, NULL, 0);
        break;
    case WDI_TASK_CLOSE:
        Complete(r, NDIS_STATUS_SUCCESS, NULL, 0);
        Indicate(c, WDI_INDICATION_CLOSE_COMPLETE, h->PortId, h->TransactionId, NDIS_STATUS_SUCCESS, NULL, 0);
        break;
    case WDI_TASK_SCAN: {
        if (!c->FwReady || c->Scanning || c->Connecting) {
            Complete(r, NDIS_STATUS_REQUEST_ABORTED, NULL, 0);
            break;
        }
        c->ScanTid = h->TransactionId;
        c->ScanPort = h->PortId;
        InterlockedExchange(&c->Scanning, 1);
        Complete(r, NDIS_STATUS_SUCCESS, NULL, 0);
        if (!NT_SUCCESS(StartEscan(c)))
            FinishScan(c, NDIS_STATUS_FAILURE);
        else
            WdfTimerStart(c->Timer, WDF_REL_TIMEOUT_IN_SEC(12));
        break;
    }
    case WDI_TASK_CONNECT: {
        WDI_TASK_CONNECT_PARAMETERS p;
        RtlZeroMemory(&p, sizeof(p));
        if (ParseWdiTaskConnect(tlvLen, tlv, &t, &p) != NDIS_STATUS_SUCCESS || !p.ConnectParameters.SSIDList.ElementCount ||
            !p.PreferredBSSEntryList.ElementCount) {
            Complete(r, NDIS_STATUS_INVALID_DATA, NULL, 0);
            break;
        }
        WDI_CONNECT_BSS_ENTRY_CONTAINER *e = &p.PreferredBSSEntryList.pElements[0];
        RtlCopyMemory(c->ConnBssid, &e->BSSID, 6);
        c->ConnChannel = (UCHAR)e->ChannelInfo.ChannelNumber;
        c->ConnBand = (UCHAR)e->ChannelInfo.BandId;
        c->Auth = p.ConnectParameters.AuthenticationAlgorithms.ElementCount
                      ? p.ConnectParameters.AuthenticationAlgorithms.pElements[0]
                      : WDI_AUTH_ALGO_80211_OPEN;
        c->Ucast = p.ConnectParameters.UnicastCipherAlgorithms.ElementCount ? p.ConnectParameters.UnicastCipherAlgorithms.pElements[0]
                                                                            : WDI_CIPHER_ALGO_NONE;
        c->Mcast = p.ConnectParameters.MulticastCipherAlgorithms.ElementCount
                       ? p.ConnectParameters.MulticastCipherAlgorithms.pElements[0]
                       : WDI_CIPHER_ALGO_NONE;
        c->ConnTid = h->TransactionId;
        c->ConnPort = h->PortId;
        WDI_SSID *s = &p.ConnectParameters.SSIDList.pElements[0];
        UCHAR ssid[32];
        ULONG sl = min(s->ElementCount, 32u);
        RtlCopyMemory(ssid, s->pElements, sl);
        RtlCopyMemory(c->ConnSsid, ssid, sl);
        c->ConnSsidLen = sl;
        c->JoinMode = 0;
        WlLog(d, "connect: auth %u ucast %u mcast %u", c->Auth, c->Ucast, c->Mcast);
        CleanupParsedWdiTaskConnect(&p);
        /* the previous association's late events (a LINK down after the AP's deauth) must not fail this one */
        WlIoctl(d, C_DISASSOC, NULL, 0, TRUE, NULL);
        Sleep(150);
        InterlockedExchange(&c->LinkEvent, 0);
        InterlockedExchange(&c->FailEvent, 0);
        c->JoinFail = FALSE;
        InterlockedExchange(&c->Connecting, 1);
        Complete(r, NDIS_STATUS_SUCCESS, NULL, 0);
        if (!NT_SUCCESS(JoinBss(c, ssid, sl))) {
            c->FailReason = 1;
            FinishConnect(c, FALSE);
        } else {
            WdfTimerStart(c->Timer, WDF_REL_TIMEOUT_IN_SEC(10));
        }
        break;
    }
    case WDI_TASK_DISCONNECT:
    case WDI_TASK_DOT11_RESET:
        WlIoctl(d, C_DISASSOC, NULL, 0, TRUE, NULL);
        if (InterlockedExchange(&c->Connected, 0))
            SetMedia(c, FALSE, 0);
        WlFlowDelete(d);
        Complete(r, NDIS_STATUS_SUCCESS, NULL, 0);
        Indicate(c, id == WDI_TASK_DISCONNECT ? WDI_INDICATION_DISCONNECT_COMPLETE : WDI_INDICATION_DOT11_RESET_COMPLETE,
                 h->PortId, h->TransactionId, NDIS_STATUS_SUCCESS, NULL, 0);
        break;
    case WDI_TASK_SET_RADIO_STATE:
        Complete(r, NDIS_STATUS_SUCCESS, NULL, 0);
        Indicate(c, WDI_INDICATION_SET_RADIO_STATE_COMPLETE, h->PortId, h->TransactionId, NDIS_STATUS_SUCCESS, NULL, 0);
        break;
    case WDI_SET_ADD_CIPHER_KEYS:
        Complete(r, AddKeys(c, tlv, tlvLen), NULL, 0);
        break;
    case WDI_GET_STATISTICS: {
        WDI_GET_STATISTICS_PARAMETERS sp;
        RtlZeroMemory(&sp, sizeof(sp));
        ULONG len = 0;
        UINT8 *o = NULL;
        if (GenerateWdiGetStatistics(&sp, 0, &t, &len, &o) == NDIS_STATUS_SUCCESS) {
            Complete(r, NDIS_STATUS_SUCCESS, o, len);
            FreeGenerated(o);
        } else {
            Complete(r, NDIS_STATUS_SUCCESS, NULL, 0);
        }
        break;
    }
    case WDI_ABORT_TASK: /* Windows gives up on a task (a scan): stop the firmware's scan, finish ours */
        Complete(r, NDIS_STATUS_SUCCESS, NULL, 0);
        if (c->Scanning) {
            UCHAR ab[8 + 80] = {0};
            *(ULONG *)ab = c->ScanVer;
            *(USHORT *)(ab + 4) = 3; /* WL_ESCAN_ACTION_ABORT */
            *(USHORT *)(ab + 6) = 0x1234;
            WlIovarSet(d, "escan", ab, 8 + (c->ScanVer == 1 ? 64 : 72 + (c->ScanVer >= 4 ? 4 : 0)));
            FinishScan(c, NDIS_STATUS_REQUEST_ABORTED);
        }
        break;
    case WDI_SET_LOCATION_PRIVACY:
    case WDI_SET_ADAPTER_CONFIGURATION:
    case WDI_SET_RECEIVE_PACKET_FILTER:
    case WDI_SET_MULTICAST_LIST:
    case WDI_SET_PRIVACY_EXEMPTION_LIST:
    case WDI_SET_CONNECTION_QUALITY:
    case WDI_SET_DEFAULT_KEY_ID:
    case WDI_SET_DELETE_CIPHER_KEYS:
    case WDI_SET_POWER_STATE:
    case WDI_SET_NETWORK_LIST_OFFLOAD:
        Complete(r, NDIS_STATUS_SUCCESS, NULL, 0);
        break;
    default:
        WlLog(d, "WDI message %u not supported", id);
        Complete(r, NDIS_STATUS_NOT_SUPPORTED, NULL, 0);
        break;
    }
}

static VOID Worker(WDFWORKITEM w)
{
    PWCX c = Wcx(WdfWorkItemGetParentObject(w));
    if (!c->FwReady)
        FirmwareInit(c);
    for (;;) {
        WIFIREQUEST r = NULL;
        KIRQL irql;
        KeAcquireSpinLock(&c->PendLock, &irql);
        if (c->PendTail != c->PendHead) {
            r = c->Pending[c->PendTail];
            c->PendTail = (c->PendTail + 1) % MAX_PENDING;
        }
        KeReleaseSpinLock(&c->PendLock, irql);
        if (!r)
            break;
        HandleCommand(c, r);
    }
    if (c->ScanDone)
        FinishScan(c, NDIS_STATUS_SUCCESS);
    if (c->Connecting && InterlockedExchange(&c->LinkEvent, 0))
        FinishConnect(c, TRUE);
    if (InterlockedExchange(&c->FailEvent, 0)) {
        if (c->Connecting && c->JoinFail && c->JoinMode < 2) {
            /* the BSS was not found where Windows saw it (SET_SSID 3 = no networks, 2 = timeout): look for the same
             * BSSID on every channel, then for any BSS of the SSID (FinishConnect reports the BSSID joined) */
            c->JoinFail = FALSE;
            c->JoinMode = 2; /* the same BSSID on other channels found nothing either (1.0.0.18): any BSS of the SSID */
            WdfTimerStop(c->Timer, FALSE);
            InterlockedExchange(&c->LinkEvent, 0);
            if (NT_SUCCESS(JoinBss(c, c->ConnSsid, c->ConnSsidLen)))
                WdfTimerStart(c->Timer, WDF_REL_TIMEOUT_IN_SEC(10));
            else
                FinishConnect(c, FALSE);
        } else if (c->Connecting) {
            c->JoinFail = FALSE;
            FinishConnect(c, FALSE);
        } else
            LinkLost(c);
    }
    FlushLog(c);
}

static VOID TaskTimer(WDFTIMER t)
{
    PWCX c = Wcx(WdfTimerGetParentObject(t));
    if (c->Scanning) {
        InterlockedExchange(&c->ScanDone, 1);
        WdfWorkItemEnqueue(c->Work);
    }
    if (c->Connecting) {
        c->FailReason = 2;
        c->JoinFail = TRUE;
        InterlockedExchange(&c->FailEvent, 1);
        WdfWorkItemEnqueue(c->Work);
    }
}

static VOID SendCommand(WDFDEVICE dev, WIFIREQUEST r)
{
    PWCX c = Wcx(dev);
    KIRQL irql;
    BOOLEAN full;
    KeAcquireSpinLock(&c->PendLock, &irql);
    ULONG nh = (c->PendHead + 1) % MAX_PENDING;
    full = nh == c->PendTail;
    if (!full) {
        c->Pending[c->PendHead] = r;
        c->PendHead = nh;
    }
    KeReleaseSpinLock(&c->PendLock, irql);
    if (full)
        Complete(r, NDIS_STATUS_RESOURCES, NULL, 0);
    else
        WdfWorkItemEnqueue(c->Work);
}

/* ------------------------------------------------------------------ adapter */

static NTSTATUS CreateAdapter(WDFDEVICE dev, NETADAPTER_INIT *init)
{
    PWCX c = Wcx(dev);
    NET_ADAPTER_DATAPATH_CALLBACKS dp;
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&dp, CreateTxQ, CreateRxQ);
    NetAdapterInitSetDatapathCallbacks(init, &dp);
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, ACTX);
    NETADAPTER a;
    NTSTATUS st = NetAdapterCreate(init, &attr, &a);
    if (!NT_SUCCESS(st))
        return st;
    ACtx(a)->C = c;
    if (!NT_SUCCESS(st = WifiAdapterInitialize(a)))
        return st;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES ll;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&ll, 1200000000ULL, 1200000000ULL);
    NetAdapterSetLinkLayerCapabilities(a, &ll);
    NetAdapterSetLinkLayerMtuSize(a, 1500);
    NET_ADAPTER_TX_CAPABILITIES tx;
    NET_ADAPTER_TX_CAPABILITIES_INIT(&tx, 1);
    NET_ADAPTER_RX_CAPABILITIES rx;
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&rx, 1600, 1);
    NetAdapterSetDataPathCapabilities(a, &tx, &rx);
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES rf;
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(&rf, SetRxFilter);
    rf.SupportedPacketFilters = NetPacketFilterFlagDirected | NetPacketFilterFlagMulticast | NetPacketFilterFlagBroadcast |
                                NetPacketFilterFlagAllMulticast;
    rf.MaximumMulticastAddresses = 32;
    NetAdapterSetReceiveFilterCapabilities(a, &rf);
    NET_ADAPTER_LINK_LAYER_ADDRESS addr;
    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&addr, 6, c->Mac);
    NetAdapterSetPermanentLinkLayerAddress(a, &addr);
    NetAdapterSetCurrentLinkLayerAddress(a, &addr);
    c->Adapter = a;
    return NetAdapterStart(a);
}

static NTSTATUS CreateWfd(WDFDEVICE dev, WIFIDIRECT_DEVICE_INIT *init)
{
    UNREFERENCED_PARAMETER(dev);
    UNREFERENCED_PARAMETER(init);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS SetCapabilities(PWCX c)
{
    NTSTATUS st;
    WIFI_DEVICE_CAPABILITIES dc;
    WIFI_DEVICE_CAPABILITIES_INIT(&dc);
    dc.HardwareRadioState = TRUE;
    dc.SoftwareRadioState = TRUE;
    RtlStringCbPrintfA((PCHAR)dc.FirmwareVersion, sizeof(dc.FirmwareVersion), "BCM4388 %s",
                       c->Dev.Instance[0] ? c->Dev.Instance : "(module unknown)");
    dc.NumRxStreams = 2;
    dc.NumTxStreams = 2;
    dc.NumRadios = 1;
    if (!NT_SUCCESS(st = WifiDeviceSetDeviceCapabilities(c->Device, &dc)))
        return st;

    static DOT11_AUTH_CIPHER_PAIR uni[] = {{DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP},
                                           {DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE}};
    static DOT11_AUTH_CIPHER_PAIR multi[] = {{DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP},
                                             {DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE}};
    WIFI_STATION_CAPABILITIES sc;
    WIFI_STATION_CAPABILITIES_INIT(&sc);
    sc.ScanSSIDListSize = 4;
    sc.DesiredSSIDListSize = 1;
    sc.PrivacyExemptionListSize = 32;
    sc.KeyMappingTableSize = 32;
    sc.DefaultKeyTableSize = 4;
    sc.WEPKeyValueMaxLength = 0;
    sc.MaxNumPerSTA = 4;
    sc.NumSupportedUnicastAlgorithms = ARRAYSIZE(uni);
    sc.UnicastAlgorithmsList = uni;
    sc.NumSupportedMulticastDataAlgorithms = ARRAYSIZE(multi);
    sc.MulticastDataAlgorithmsList = multi;
    if (!NT_SUCCESS(st = WifiDeviceSetStationCapabilities(c->Device, &sc)))
        return st;

    static WDI_PHY_TYPE phy24[] = {WDI_PHY_TYPE_ERP, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_HE};
    static WDI_PHY_TYPE phy5[] = {WDI_PHY_TYPE_OFDM, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_VHT, WDI_PHY_TYPE_HE};
    static WDI_CHANNEL_MAPPING_ENTRY ch24[13], ch5[25];
    static const UCHAR c5[25] = {36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
                                 149, 153, 157, 161, 165};
    for (int i = 0; i < 13; i++) {
        ch24[i].ChannelNumber = i + 1;
        ch24[i].ChannelCenterFrequency = 2412 + 5 * i;
    }
    for (int i = 0; i < 25; i++) {
        ch5[i].ChannelNumber = c5[i];
        ch5[i].ChannelCenterFrequency = 5000 + 5 * c5[i];
    }
    static UINT32 w24[] = {20, 40}, w5[] = {20, 40, 80};
    static WIFI_BAND_INFO bands[2];
    bands[0].BandID = WDI_BAND_ID_2400;
    bands[0].BandState = TRUE;
    bands[0].NumValidPhyTypes = ARRAYSIZE(phy24);
    bands[0].ValidPhyTypeList = phy24;
    bands[0].NumValidChannelTypes = ARRAYSIZE(ch24);
    bands[0].ValidChannelTypes = ch24;
    bands[0].NumChannelWidths = ARRAYSIZE(w24);
    bands[0].ChannelWidthList = w24;
    bands[1].BandID = WDI_BAND_ID_5000;
    bands[1].BandState = TRUE;
    bands[1].NumValidPhyTypes = ARRAYSIZE(phy5);
    bands[1].ValidPhyTypeList = phy5;
    bands[1].NumValidChannelTypes = ARRAYSIZE(ch5);
    bands[1].ValidChannelTypes = ch5;
    bands[1].NumChannelWidths = ARRAYSIZE(w5);
    bands[1].ChannelWidthList = w5;
    WIFI_BAND_CAPABILITIES bc;
    WIFI_BAND_CAPABILITIES_INIT(&bc);
    bc.NumBands = 2;
    bc.BandInfoList = bands;
    if (!NT_SUCCESS(st = WifiDeviceSetBandCapabilities(c->Device, &bc)))
        return st;

    static WIFI_PHY_INFO phys[5];
    static const WDI_PHY_TYPE pt[5] = {WDI_PHY_TYPE_OFDM, WDI_PHY_TYPE_ERP, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_VHT, WDI_PHY_TYPE_HE};
    static const USHORT legacy[8] = {12, 18, 24, 36, 48, 72, 96, 108}; /* 500 kb/s units */
    for (int i = 0; i < 5; i++) {
        phys[i].PhyType = pt[i];
        phys[i].NumberDataRateEntries = 8;
        for (int k = 0; k < 8; k++) {
            phys[i].DataRateList[k].DataRateFlag = 0;
            phys[i].DataRateList[k].DataRateValue = legacy[k];
        }
    }
    WIFI_PHY_CAPABILITIES pc;
    WIFI_PHY_CAPABILITIES_INIT(&pc);
    pc.NumPhyTypes = 5;
    pc.PhyInfoList = phys;
    return WifiDeviceSetPhyCapabilities(c->Device, &pc);
}

/* ------------------------------------------------------------------ PnP */

static NTSTATUS PrepHw(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST xlat)
{
    PWCX c = Wcx(dev);
    PWL_DEV d = &c->Dev;
    PHYSICAL_ADDRESS mem[2] = {0};
    SIZE_T memLen[2] = {0};
    ULONG nmem = 0;
    UNREFERENCED_PARAMETER(raw);
    for (ULONG i = 0; i < WdfCmResourceListGetCount(xlat); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(xlat, i);
        if (r && (r->Type == CmResourceTypeMemory || r->Type == CmResourceTypeMemoryLarge) && nmem < 2) {
            ULONGLONG start;
            memLen[nmem] = (SIZE_T)RtlCmDecodeMemIoResource(r, &start);
            mem[nmem++].QuadPart = (LONGLONG)start;
        }
    }
    if (nmem < 2 || memLen[0] < sizeof(HV_WLAN_INFO))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    d->InfoLen = memLen[0];
    d->InfoVa = MmMapIoSpaceEx(mem[0], memLen[0], PAGE_READONLY | PAGE_WRITECOMBINE);
    if (!d->InfoVa)
        return STATUS_INSUFFICIENT_RESOURCES;
    d->Info = (HV_WLAN_INFO *)d->InfoVa;
    HV_WLAN_FN *fn = &d->Info->fn[HV_WLAN_FN_WIFI];
    if (d->Info->magic != HV_WLAN_INFO_MAGIC || !(d->Info->flags & HV_WLAN_WIFI_OK) || !fn->bar[0] || !fn->bar[2] ||
        fn->dma_ipa != (ULONG64)mem[1].QuadPart || fn->dma_size != memLen[1] || (fn->dma_iova >> 32))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)fn->bar[0];
    d->Bar0Len = (SIZE_T)min(fn->bar_size[0], 0x8000ULL);
    d->Bar0 = MmMapIoSpaceEx(pa, d->Bar0Len, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)fn->bar[2];
    d->Bar2Len = (SIZE_T)fn->bar_size[2];
    d->Bar2 = MmMapIoSpaceEx(pa, d->Bar2Len, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)fn->cfg;
    d->Cfg = MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    d->DmaLen = memLen[1];
    d->DmaIova = (ULONG)fn->dma_iova;
    d->Dma = MmMapIoSpaceEx(mem[1], memLen[1], PAGE_READWRITE | PAGE_WRITECOMBINE);
    c->Rx = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(RXF) * RXFIFO, WL_TAG);
    c->Bss = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(BSS) * MAX_BSS, WL_TAG);
    if (!d->Bar0 || !d->Bar2 || !d->Cfg || !d->Dma || !c->Rx || !c->Bss)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(d->Mac, d->Info->wifi_mac, 6);
    RtlCopyMemory(c->Mac, d->Info->wifi_mac, 6);
    d->OnRx = OnRx;
    d->OnEvent = OnEvent;
    NTSTATUS st = WlChipBoot(d);
    WlLogFlush(d);
    if (!NT_SUCCESS(st))
        return st;
    c->WdiVersion = WifiDeviceGetOsWdiVersion(dev);
    st = SetCapabilities(c);
    WlLog(d, "WiFiCx: OS WDI version %#x, capabilities %#x", c->WdiVersion, st);
    WlLogFlush(d);
    return st;
}

static NTSTATUS RelHw(WDFDEVICE dev, WDFCMRESLIST xlat)
{
    PWCX c = Wcx(dev);
    PWL_DEV d = &c->Dev;
    UNREFERENCED_PARAMETER(xlat);
    d->Up = FALSE;
    d->NoFileLog = TRUE;
    WlChipStop(d);
    WlLogFlush(d);
    if (d->Dma)
        MmUnmapIoSpace(d->Dma, d->DmaLen);
    if (d->Cfg)
        MmUnmapIoSpace(d->Cfg, PAGE_SIZE);
    if (d->Bar2)
        MmUnmapIoSpace(d->Bar2, d->Bar2Len);
    if (d->Bar0)
        MmUnmapIoSpace(d->Bar0, d->Bar0Len);
    if (d->InfoVa)
        MmUnmapIoSpace(d->InfoVa, d->InfoLen);
    if (c->Rx)
        ExFreePoolWithTag(c->Rx, WL_TAG);
    if (c->Bss)
        ExFreePoolWithTag(c->Bss, WL_TAG);
    d->Dma = d->Cfg = d->Bar2 = d->Bar0 = d->InfoVa = NULL;
    c->Rx = NULL;
    c->Bss = NULL;
    return STATUS_SUCCESS;
}

/*
 * Boot-loop guard: a driver that crashed Windows while starting would do it again at every boot. "Starts" in the
 * service key counts starts that have not yet run 2 minutes (flushed to disk at once); from the third the device is
 * left off (Device Manager: code 10) instead of loaded. Two minutes of running clears it; deleting the value re-arms.
 */
static ULONG RegGetDword(PCWSTR name, ULONG def)
{
    ULONG v = def, dflt = def;
    RTL_QUERY_REGISTRY_TABLE q[2];
    RtlZeroMemory(q, sizeof(q));
    q[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
    q[0].Name = (PWSTR)name;
    q[0].EntryContext = &v;
    q[0].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_DWORD;
    q[0].DefaultData = &dflt;
    q[0].DefaultLength = sizeof(ULONG);
    if (!g_WlRegPath[0] || !NT_SUCCESS(RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, g_WlRegPath, q, NULL, NULL)))
        return def;
    return v;
}

static VOID RegSetStarts(ULONG n)
{
    if (!g_WlRegPath[0])
        return;
    RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, g_WlRegPath, L"Starts", REG_DWORD, &n, sizeof(n));
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    HANDLE h;
    RtlInitUnicodeString(&us, g_WlRegPath);
    InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (NT_SUCCESS(ZwOpenKey(&h, KEY_WRITE, &oa))) {
        ZwFlushKey(h); /* on disk before anything this start does can crash */
        ZwClose(h);
    }
}

static VOID OkTimerFn(WDFTIMER t)
{
    PWCX c = Wcx(WdfTimerGetParentObject(t));
    RegSetStarts(0);
    WlLog(&c->Dev, "ran 2 minutes: boot-loop guard cleared");
    WlLogFlush(&c->Dev);
}

static NTSTATUS D0Post(WDFDEVICE dev, WDF_POWER_DEVICE_STATE prev)
{
    Wcx(dev)->Dev.NoFileLog = FALSE;
    UNREFERENCED_PARAMETER(prev);
    WdfTimerStart(Wcx(dev)->OkTimer, WDF_REL_TIMEOUT_IN_SEC(120));
    WdfTimerStart(Wcx(dev)->PollTimer, WDF_REL_TIMEOUT_IN_MS(10));
    WdfWorkItemEnqueue(Wcx(dev)->Work); /* firmware init needs the interrupt (or the fallback poll) */
    return STATUS_SUCCESS;
}

static NTSTATUS D0Exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE target)
{
    PWCX c = Wcx(dev);
    UNREFERENCED_PARAMETER(target);
    WdfTimerStop(c->PollTimer, TRUE);
    c->Dev.NoFileLog = TRUE; /* no file I/O while the system may be shutting down */
    WlLog(&c->Dev, "D0 exit: %ld MSIs, %ld polls", c->Dev.Isrs, c->Dev.PollHits);
    WlLogFlush(&c->Dev);
    return STATUS_SUCCESS;
}

static NTSTATUS DevAdd(WDFDRIVER drv, PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(drv);
    NTSTATUS st;
    ULONG starts = RegGetDword(L"Starts", 0);
    if (starts >= 2) {
        static const WCHAR msg[] = L"bcm4388wcx: NOT started: the last 2 starts did not run 2 minutes (boot-loop guard); "
                                   L"delete the Starts value under the service key to try again";
        if (g_WlRegPath[0])
            RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, g_WlRegPath, L"WlLog", REG_SZ, (PVOID)msg, sizeof(msg));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RegSetStarts(starts + 1);
    if (!NT_SUCCESS(st = NetDeviceInitConfig(init)) || !NT_SUCCESS(st = WifiDeviceInitConfig(init)))
        return st;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = PrepHw;
    pnp.EvtDeviceReleaseHardware = RelHw;
    pnp.EvtDeviceD0EntryPostInterruptsEnabled = D0Post;
    pnp.EvtDeviceD0Exit = D0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, WCX);
    WDFDEVICE dev;
    if (!NT_SUCCESS(st = WdfDeviceCreate(&init, &attr, &dev)))
        return st;
    PWCX c = Wcx(dev);
    c->Device = dev;
    KeInitializeSpinLock(&c->RxLock);
    KeInitializeSpinLock(&c->PendLock);
    WDF_INTERRUPT_CONFIG ic;
    WDF_INTERRUPT_CONFIG_INIT(&ic, Isr, Dpc);
    if (!NT_SUCCESS(st = WdfInterruptCreate(dev, &ic, WDF_NO_OBJECT_ATTRIBUTES, &c->Interrupt)))
        return st;
    WDF_WORKITEM_CONFIG wc;
    WDF_WORKITEM_CONFIG_INIT(&wc, Worker);
    wc.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = dev;
    if (!NT_SUCCESS(st = WdfWorkItemCreate(&wc, &attr, &c->Work)))
        return st;
    WDF_TIMER_CONFIG tc;
    WDF_TIMER_CONFIG_INIT(&tc, TaskTimer);
    tc.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = dev;
    if (!NT_SUCCESS(st = WdfTimerCreate(&tc, &attr, &c->Timer)))
        return st;
    WDF_TIMER_CONFIG_INIT(&tc, OkTimerFn);
    tc.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = dev;
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    if (!NT_SUCCESS(st = WdfTimerCreate(&tc, &attr, &c->OkTimer)))
        return st;
    WDF_TIMER_CONFIG_INIT_PERIODIC(&tc, PollCb, 10);
    tc.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = dev;
    if (!NT_SUCCESS(st = WdfTimerCreate(&tc, &attr, &c->PollTimer)))
        return st;
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS idle;
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&idle, IdleCannotWakeFromS0);
    idle.Enabled = WdfFalse;
    WdfDeviceAssignS0IdleSettings(dev, &idle);
    WIFI_DEVICE_CONFIG cfg;
    WIFI_DEVICE_CONFIG_INIT(&cfg, WDI_VERSION_LATEST, SendCommand, CreateAdapter, CreateWfd);
    return WifiDeviceInitialize(dev, &cfg);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    WlSetRegPath(reg);
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, DevAdd);
    cfg.DriverPoolTag = WL_TAG;
    return WdfDriverCreate(drv, reg, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
