/* SPDX-License-Identifier: MIT */
#pragma once
#include "../AppleCentauriCommon/Centauri.h"
#include "../AppleWifiCommon/WifiCountry.h"
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include "CentauriWifiIoctl.h"
#include "CentauriWifiScan.h"
#include "CentauriWifiWdi.h"
/* The WiFiCx owner (CentauriWifiCx.c, not yet written) will need <wificx.h>
 * and -imsvc km/wificx/1.0 plus wificxstub.lib in build-apple-centauri.py. */

#ifdef __cplusplus
extern "C" {
#endif

/* Data-path ring geometry inside the function-owned 16-MiB DMA window.
 * [8 MiB, 13 MiB) belongs exclusively to firmware scratch memory.
 * CentauriAlpha.plist bounds: TR12/TR25/TR24 128..2048, CR207/CR192 128..8192. */
#define WIFI_RX_SLOTS    512u
#define WIFI_TX_SLOTS    256u
#define WIFI_EAPOL_SLOTS 128u
#define WIFI_CR192       0x200000u
#define WIFI_CR207       0x240000u
#define WIFI_TR24        0x500000u
#define WIFI_TR12        0x520000u
#define WIFI_TR25        0x540000u
#define WIFI_TX_DATA     0xd00000u
#define WIFI_EAPOL_DATA  0xd80000u
#define WIFI_RX_DATA     0xe00000u

/* Pending WiFiCx command messages (M1). WiFiCx serializes tasks, but property
 * requests may arrive while a task is outstanding. */
#define WIFI_CX_QUEUE 16u

/* Internal join request (WiFiCx connect task -> WifiConnect). It carries no
 * key material: the connect is keyless (spec 3.2) and Windows' supplicant runs
 * the 4-way handshake over the EAPOL gate below. */
typedef struct _CEN_WIFI_JOIN {
    UCHAR Bssid[6];
    UCHAR SsidLength;
    UCHAR Ssid[32];
    UCHAR Akm; /* CEN_JOIN_AKM_*; the RSN AKM the association request names */
} CEN_WIFI_JOIN;
#define CEN_JOIN_AKM_PSK 0u   /* 00-0f-ac:2, firmware AKM 4 (measured) */
#define CEN_JOIN_AKM_8021X 1u /* 00-0f-ac:1, firmware AKM WIFI_TUNE.EnterpriseFwAkm */
#define CEN_JOIN_AKM_OPEN 2u  /* 802.11 open system: no AKM, no cipher, no key */

/* Registry tunables (REG_DWORD under the device's hardware key, the same
 * "Device Parameters" key that holds WifiAddress/WifiCountry), read once in
 * prepare-hardware so each change takes effect at the next device start. The
 * effective values are written back as AppleCentauriWifiTuneV1. Defaults
 * follow the Linux reference where it measured the behaviour on J813; the
 * unmeasured ones default to the previous build's behaviour. */
typedef struct _WIFI_TUNE {
    ULONG RoamScanOff;      /* WifiRoamScanOff 1: firmware roam/background scans off after each join (Linux 0x20016) */
    ULONG BusyScanDeferMs;  /* WifiBusyScanDeferMs 2000: answer manual/background WDI scans from the cache while data moved this recently; 0 = always scan */
    ULONG RxExtendedPrefix; /* WifiRxExtendedPrefix 1: deliver RX footer-bit-24 frames at their prefix offset (Linux) instead of dropping them */
    ULONG RxBadSkip;        /* WifiRxBadSkip 1: repost a malformed RX completion and continue (Linux) instead of stalling CR207 */
    ULONG DataPollUs;       /* WifiDataPollUs 250: data-timer period while traffic is active (50-2000) */
    ULONG DataIdleUs;       /* WifiDataIdleUs 1000: data-timer period when idle (100-20000) */
    ULONG DataHoldMs;       /* WifiDataHoldMs 20: how long after the last activity the active period is kept (1-1000) */
    ULONG DoorbellMinUs;    /* WifiDoorbellMinUs 0: >0 coalesces data doorbells to one per interval (Alpha plist min_interval_usec 1000) */
    ULONG TxInflightMax;    /* WifiTxInflightMax 0: >0 caps frames posted to TR25 and not yet completed (Linux uses 64) */
    ULONG LinkStatsMs;      /* WifiLinkStatsMs 2000: query link status/rates and report the real link speed; 0 = static speed */
    ULONG Enterprise;       /* WifiEnterprise 1: advertise and join WPA2-Enterprise (RSNA 802.1X / CCMP) */
    ULONG EnterpriseFwAkm;  /* WifiEnterpriseFwAkm 3: firmware AKM byte (connect +0x47) for 802.1X; unmeasured, see README */
    ULONG PhyExtended;      /* WifiPhyExtended 1: advertise HE/EHT and 160 MHz to WiFiCx (falls back to HT/VHT if refused) */
} WIFI_TUNE;
#define WIFI_TUNE_RECORD 15u
#define WIFI_BUSY_FRAMES 25u /* per 500 ms: 50 frames/s, well above idle ARP/mDNS chatter */

/* 802.1X controlled port (spec 4.3). Closed: nothing passes. EapolOnly:
 * associated, unauthorized; only ethertype 0x888e frames pass either way.
 * Open: everything passes; only WifiPortOpen sets it, called by the WiFiCx
 * layer once this association's pairwise key has reached the firmware. */
typedef enum _CEN_WIFI_PORT {
    CenPortClosed = 0,
    CenPortEapolOnly = 1,
    CenPortOpen = 2
} CEN_WIFI_PORT;

/* An Ethernet frame is EAPOL only when its ethertype at bytes 12-13 is 0x888e.
 * VLAN-tagged and LLC/SNAP-encapsulated EAPOL are deliberately not EAPOL here. */
static __inline BOOLEAN WifiIsEapol(const UCHAR *Frame, ULONG Length) {
    return Length >= 14 && Frame[12] == 0x88 && Frame[13] == 0x8e;
}

/* The RSN element body sent in connect TLV 48, kept for the association
 * request frame indicated to Windows. */
#define CEN_WIFI_RSN_MAX 32u

/* Per connect attempt (AppleCentauriWifiConnectV2); filled by WifiConnect and
 * the control drain while JoinPending is set. */
typedef struct _WIFI_JOIN_DIAG {
    NTSTATUS Status, CountryStatus;
    ULONG ReplyStatus;            /* ~0: no reply to this command */
    ULONG AssocBase, DisconnectBase;
    ULONG AssocStatus[4];         /* first four association event statuses */
    UINT64 CommandTime, AssocTime;
    BOOLEAN CountrySent;
} WIFI_JOIN_DIAG;

/* Port gate counters (AppleCentauriWifiPortV1). The block up to Associations
 * restarts at every association; fields written outside Bus.Lock (from
 * WifiAdvanceTx) use interlocked operations. Never frame or key bytes. */
typedef struct _WIFI_PORT_DIAG {
    UINT64 AssocTime, FirstEapolRxTime, FirstEapolTxDoneTime, FirstKeyTime;
    volatile LONG64 FirstEapolTxAcceptTime;
    ULONG EapolRx, EapolRxLength, EapolRxFooter, OtherRxFooter, EapolRxFull, EapolRxClosed;
    ULONG GateRxDropped;
    volatile LONG GateTxDropped, EapolTxAccepted;
    ULONG EapolTxPosted, EapolTxCompleted, EapolTxFailed, EapolTxStatus, EapolTxLength, EapolTxBad;
    ULONG TxStale;
    ULONG KeyMessages, KeysSeen, KeyCipher, KeyType, KeyIndex, KeyLength;
    NTSTATUS KeyStatus;
    /* Addendum A wiring, per association: the AciHostAuthorization result and
     * the count of AciSetMasterKey installs that succeeded. PairwiseInstalled
     * counts the pairwise ones; WifiPortOpen refuses while it is zero. It is
     * not part of the record: slots 21, 23 and 40 already tell them apart. */
    NTSTATUS HostAuthStatus;
    ULONG KeyInstalled, PairwiseInstalled;
    ULONG DeleteMessages, DefaultMessages, DefaultKeyId;
    /* Not reset per association. */
    ULONG Associations, Closes;
    ULONG ExemptionEntries, EapolExemptAction, EapolExemptPacketType;
    /* The start-time AciGetPrivacyConfig probe: which opcode this firmware
     * answered (0 = neither) and its status. Written once per device start, so
     * it must survive every association. */
    ULONG PrivacyCommand;
    NTSTATUS PrivacyStatus;
} WIFI_PORT_DIAG;

/* WiFiCx (native WLAN) owner state. Lock order: Cx.Lock (spin) may be taken
 * under Bus.Lock, never the reverse. Indications are sent with Bus.Lock held
 * only by the worker's scan loop, which no other WiFiCx path needs. */
typedef struct _WIFI_CX {
    KSPIN_LOCK Lock;
    PVOID Pending[WIFI_CX_QUEUE]; /* WIFIREQUEST */
    USHORT PendingId[WIFI_CX_QUEUE]; /* WDI message id captured when queued (trail only). */
    ULONG Head, Count;
    WDFWORKITEM Worker;
    volatile LONG WorkerQueued;
    ULONG PeerVersion;
    ULONG StationPort;
    BOOLEAN CapabilitiesSet, RadioOn, AdapterCreated;
    /* Windows scan task bound to the firmware scan engine. */
    BOOLEAN ScanTask, ScanCompletePending;
    USHORT ScanPort;
    ULONG ScanTransaction;
    /* ScanDeferred: the pending scan completion answers from the cache (BSS
     * entries indicated as cached), see WIFI_TUNE.BusyScanDeferMs. */
    BOOLEAN ScanDeferred;
    /* LinkStatsDue: the timer asked the worker for a link-status query.
     * PhyExtended: WiFiCx accepted the HE/EHT PHY and 160 MHz capabilities.
     * AuthAlgorithm: WDI_AUTH_ALGORITHM of the current association. */
    BOOLEAN LinkStatsDue, PhyExtended;
    ULONG AuthAlgorithm, ActivePhy;
    ULONG IndicatedTxKbps, IndicatedRxKbps, IndicatedBandwidth;
    UINT64 LinkRecordTime;
    ULONG BusyScansDeferred;
    /* Connection owned by Windows. */
    BOOLEAN Associated, ConnectPending, ConnectAbort, DisconnectNotify;
    USHORT ConnectPort, DisconnectPort, AssociatedPort;
    ULONG ConnectTransaction, DefaultKeyId;
    UCHAR Bssid[6], DisconnectBssid[6], Band, Channel;
    CHAR Rssi;
    CEN_WDI_CONNECT ConnectReq;
    UCHAR *ConnectComplete;
    WDFMEMORY ConnectCompleteMemory;
    /* Diagnostics (AppleCentauriWifiWdiV1 / AppleCentauriWifiScanV1). */
    ULONG Commands, Unsupported, LastUnsupported, ScanAttempts, Scans, Connects, ConnectFailures;
    NTSTATUS LastConnectStatus;
    ULONG Indications, IndicationFailures;
    struct { ULONG IdPort; ULONG Status; } History[16];
    CEN_WDI_SCAN_DIAG LastScanDiag;
    NTSTATUS LastScanStatus;
} WIFI_CX;

typedef struct _WIFI_DEVICE {
    CEN_DEVICE Bus;
    NETADAPTER Adapter;
    NETPACKETQUEUE TxQueue, RxQueue;
    NET_EXTENSION TxVa, RxVa;
    KSPIN_LOCK QueueLock;
    /* Protects data rings (CR207/TR12/CR192/TR24/TR25) and TxBusy/EapolTxBusy
     * at DISPATCH_LEVEL. Lock order: Bus.Lock -> DataLock -> QueueLock/Fifo.Lock. */
    KSPIN_LOCK DataLock;
    WDFTIMER Timer, DataTimer;
    volatile LONG64 LastDataActivity;
    volatile LONG DataTimerFast;
    WDFQUEUE ControlQueue;
    CEN_FIFO Tx, Rx;
    CEN_PACKET Scratch;
    CEN_WIFI_SCAN_RESULT Scan;
    CEN_SCAN_STATE ScanState;
    /* SSIDs the next scan probes for by name (TLV 258) and whether it must not
     * transmit at all. WifiScanConfigure sets them, WifiScanFinish clears them. */
    CEN_SCAN_SSID Directed[CEN_SCAN_SSID_MAX];
    UCHAR DirectedCount;
    BOOLEAN ScanPassive;
    CEN_WIFI_BSS Known[CEN_BSS_LIMIT];
    ULONG KnownCount;
    USHORT AssociationStatus;
    ULONG AssociationEvents, DisconnectEvents;
    /* Event 0x80000003: the peer's 802.11 reason code, or 0 when the firmware
     * itself ended the link (DisconnectLocal) or gave none. */
    USHORT DisconnectReason;
    BOOLEAN DisconnectLocal;
    ULONG TxBadSkipped; /* malformed TX completions stepped over */
    CHAR FirmwareVersion[40]; /* printable text of the command 0 reply, or empty */
    ULONGLONG AssociationTime;
    /* Port gate. Port (CEN_WIFI_PORT) and RxHold are read by the packet queue
     * callbacks without Bus.Lock; every write holds Bus.Lock. RxHold is set with
     * EapolOnly at association and cleared by the WiFiCx layer once Windows has
     * the association result and connect completion (WifiRxRelease), or by
     * WifiPortClose. JoinPending: a keyless connect is waiting for its result.
     * JoinCancel: a WiFiCx abort, disconnect or reset arrived (set at any IRQL
     * without the lock, cleared when a connect task is accepted). */
    volatile LONG Port, RxHold, JoinCancel;
    BOOLEAN JoinPending, PortDirty;
    UCHAR JoinBssid[6];
    USHORT JoinRsnLength;
    UCHAR JoinRsn[CEN_WIFI_RSN_MAX];
    WIFI_JOIN_DIAG Join;
    WIFI_PORT_DIAG Gate;
    /* TR24 (eapol) transmit slots, separate from TR25's TxBusy/TxLength. */
    BOOLEAN EapolTxBusy[WIFI_EAPOL_SLOTS];
    USHORT EapolTxLength[WIFI_EAPOL_SLOTS];
    ULONG EapolTxOutstanding;
    NTSTATUS Tr25Status; /* last TR25 open attempt (WifiPortOpen) */
    BOOLEAN Tr25Tried;
    UCHAR Address[6];
    UCHAR Country[3];
    BOOLEAN CountryValid, CountryPinned;
    enum apple_wifi_country_source CountrySource;
    /* BAR window taken from the bus's resource requirement (WifiFilterResources). */
    PHYSICAL_ADDRESS BarStart;
    SIZE_T BarLength;
    BOOLEAN BarFromBus;
    NTSTATUS CountryStatus; /* setCountryCode (9) result; non-fatal. */
    NTSTATUS CountryStatus2; /* setCountryCode (9) resent after association; non-fatal. */
    NTSTATUS CountryGetStatus; /* getCountryCode (10) probe result; non-fatal. */
    NTSTATUS ChannelListStatus; /* getChannelList (19) probe result; non-fatal. */
    /* Active regulatory scan channel list (from firmware command 19 when
     * supported, otherwise country-aware fallback band plan) and per-scan
     * 802.11d Country IE consensus tracker (Bus.Lock). */
    struct apple_wifi_reg_channel ScanChannels[APPLE_WIFI_MAX_SCAN_CHANNELS];
    ULONG ScanChannelCount;
    BOOLEAN ScanChannelsFromFw;
    struct apple_wifi_country_votes CountryVotes;
    ULONG StartStep; /* Diagnostics: last WifiRadioStart step (see AppleCentauriWifiD0V1). */
    /* Linux-matched setup command results (non-fatal) and connect/data-path
     * diagnostics for AppleCentauriWifiConnectV1/FaultV1/FaultLateV1. */
    NTSTATUS PowerStatus, HostStatus, LifetimeStatus, ProfileStatus, PowerOnStatus;
    UINT64 ConnectEventTime, Tr25OpenTime, LinkUpTime, FirstTxTime, FirstTxDoneTime, FirstRxTime, LastRxTime;
    ULONG RxCompletions, RxBad, SettleDropped, SettleExec, EventNext;
    /* Monotonic 12-bit 802.11 sequence counter for RX frames indicated to nwifi.sys. */
    volatile LONG RxSeq;
    UCHAR FirstTxStatus;
    struct { ULONG Command; USHORT Status, Size; ULONG Time; } Events[8];
    BOOLEAN FaultRecorded, FaultLateRecorded;
    USHORT RxNext[5], RxPost[5], CommandHead, Sequence;
    USHORT ReplySequence, ReplyStatus, ConnectStatus;
    ULONG ReplyCommand, ChannelsSeen, ScansDone;
    ULONG TxSubmitted, TxCompleted, TxFailed, RxDelivered, RxDropped;
    USHORT TxLength[WIFI_TX_SLOTS];
    BOOLEAN TxBusy[WIFI_TX_SLOTS];
    BOOLEAN Ready, Connected, ConnectDone, DisconnectDone, DataReady;
    BOOLEAN ReplyValid, AdapterStarted, NormalTxOpened, UsedSession, WarmSuspended;
    volatile LONG Stopping, TxNotify, RxNotify, TxActive, RxActive;
    volatile LONG DisplayOff;
    PVOID DisplayStateHandle;
    /* Teardown trail (AppleCentauriWifiStopV1): step codes in order, plus WiFiCx
     * activity seen after Stopping was set. Updated at any IRQL; flushed to the
     * registry only from passive teardown callbacks. */
    ULONG StopTrail[16];
    volatile LONG StopCount, LateCommands, LateWork, LateIndications, LateLinks;
    /* Both packet queues stopped: NetAdapterCx/WiFiCx is pausing or tearing down
     * the station port. Unsolicited indications are withheld until a queue
     * restarts, and every remaining WiFiCx call is flushed to the trail first. */
    volatile LONG DatapathDown, Suppressed;
    /* Recovery: KeyEverInstalled is sticky for this device start, so the bus
     * never records firmware memory once a key reached the device.
     * WifiKeyInstall sets it before the first key byte is written, including
     * when the command then fails — the byte was on the bus either way.
     * RecoveryRequested limits the request to one per start; TestFaultAt (ms,
     * CenNow) arms the admin-only one-shot test fault from
     * AppleCentauriWifiTestFaultV1. */
    BOOLEAN KeyEverInstalled, HostAuthorized, RecoveryRequested, TestFault;
    UINT64 TestFaultAt;
    WIFI_TUNE Tune;
    /* Data-path counters for AppleCentauriWifiPerfV1 (DataLock or Bus.Lock as
     * for the counters next to them; diagnostics only). */
    ULONG RxPrefixFrames, RxBadSkipped, TxCapped, DoorbellsRung, DoorbellsDeferred;
    /* Doorbell coalescing (DataLock): last ring time (100 ns) and a pending
     * ring per data doorbell, [0] = 0x1030 TX, [1] = 0x1050 RX. */
    ULONG64 DoorbellLast[2];
    BOOLEAN DoorbellPending[2];
    /* Join AKM in use (CEN_JOIN_AKM_*), the RoamScanOff (0x20016) result of
     * the last port open (~0 = not sent). */
    UCHAR JoinAkm;
    NTSTATUS RoamScanStatus;
    /* Link status (command 20) and station rate (0xb0001 TLV 0xf901), Bus.Lock.
     * Capture* hold the payload of the one reply being captured. */
    UCHAR Capture[2048 - 24];
    ULONG CaptureCommand, CaptureLength;
    USHORT CaptureSequence;
    BOOLEAN CaptureArmed, LinkStatsValid, LinkStatsOff;
    ULONG LinkTxKbps, LinkRxKbps, LinkBandwidthMhz, LinkStatsQueries, LinkStatsFailures;
    NTSTATUS LinkStatusStatus, LinkRateStatus;
    UCHAR LinkChannel, LinkBand;
    CHAR LinkRssi;
    /* Negotiated TX rate (0xb0001 bit 29, TLV 0xf920): mode 3 HT, 4 VHT, 5 HE,
     * 6 EHT; valid only while LinkTxMode is nonzero. LinkTxRateOff latches when
     * the firmware fetches the query and never answers it. */
    UCHAR LinkTxMode, LinkTxMcs, LinkTxNss;
    CHAR LinkTxPowerDbm;
    BOOLEAN LinkTxRateOff;
    UINT64 LinkStatsNext, PerfRecordNext;
    /* Busy-link detector (WIFI_TUNE.BusyScanDeferMs), Bus.Lock: BusyTime is the
     * last 500 ms window that carried at least WIFI_BUSY_FRAMES data frames. */
    ULONG TrafficSeen;
    UINT64 TrafficWindow, BusyTime;
    WIFI_CX Cx;
} WIFI_DEVICE;

NTSTATUS WifiRadioStart(WIFI_DEVICE *W);
NTSTATUS WifiPoll(WIFI_DEVICE *W);
/* Regulatory country & channel-list helpers (CentauriWifiRadio.c, Bus.Lock). */
VOID WifiScanRefreshChannels(WIFI_DEVICE *W);
NTSTATUS WifiCountryApply(WIFI_DEVICE *W, const char Alpha2[2],
                          enum apple_wifi_country_source Source);
/* DISPATCH_LEVEL-safe data-ring fast-path helpers (CentauriWifiRadio.c / AppleCentauriWifi.c). */
VOID WifiDataLockAcquire(WIFI_DEVICE *W, PKIRQL Irql);
VOID WifiDataLockRelease(WIFI_DEVICE *W, KIRQL Irql);
VOID WifiDataPostRxSlot(WIFI_DEVICE *W, USHORT Slot, USHORT Cookie);
NTSTATUS WifiDataTxCompleteLocked(WIFI_DEVICE *W, BOOLEAN *Doorbell);
/* DataLock held. Rings data doorbell Which (0 = TX 0x1030, 1 = RX 0x1050) now,
 * or, with WIFI_TUNE.DoorbellMinUs set and Force clear, at most once per
 * interval; the data timer and the next drain ring a deferred one. */
VOID WifiDataDoorbell(WIFI_DEVICE *W, ULONG Which, BOOLEAN Force);
VOID WifiDataDoorbellFlush(WIFI_DEVICE *W);
/* Locates the Ethernet frame inside an RX buffer of Length bytes (Linux
 * data_rx_frame): padding from footer bits 15:12, or, for footer bit 24 and
 * WIFI_TUNE.RxExtendedPrefix, the 16-bit offset at +2. FALSE = drop. */
BOOLEAN WifiRxLocate(const WIFI_DEVICE *W, const UCHAR *Packet, ULONG Length, ULONG Footer,
                     ULONG *Offset, ULONG *Size);
/* PASSIVE_LEVEL, no lock held: reads the WIFI_TUNE values (defaults for absent
 * or out-of-range ones) and records AppleCentauriWifiTuneV1. */
VOID WifiTuneLoad(WIFI_DEVICE *W);
/* Bus.Lock held: link status (20) and station rates (0xb0001) into Link*.
 * A firmware that does not answer turns the query off for this start. */
NTSTATUS WifiLinkStatsQuery(WIFI_DEVICE *W);
/* Bus.Lock held, PASSIVE_LEVEL: report the current link speed to NetAdapterCx
 * if connected (does not change Connected). */
VOID WifiLinkRefresh(WIFI_DEVICE *W);
/* AppleCentauriWifiPerfV1 snapshot (Bus.Lock held). */
#define WIFI_PERF_RECORD 24u
ULONG WifiPerfSnapshot(WIFI_DEVICE *W, ULONG *R);
BOOLEAN WifiDataTxComplete(WIFI_DEVICE *W);
BOOLEAN WifiDataHasRx(WIFI_DEVICE *W);
BOOLEAN WifiDataHasTxDone(WIFI_DEVICE *W);
NTSTATUS WifiScan(WIFI_DEVICE *W, WDFREQUEST Request);
NTSTATUS WifiConnect(WIFI_DEVICE *W, const CEN_WIFI_JOIN *Join);
NTSTATUS WifiDisconnect(WIFI_DEVICE *W);
/* Port gate (CentauriWifiRadio.c), Bus.Lock held. WifiPortClose returns the
 * gate to Closed, clears RxHold and both FIFOs and marks the port record dirty
 * when the gate was not already Closed. WifiPortOpen is the only writer of
 * CenPortOpen: it opens TR25 and then opens the gate, and fails (gate stays
 * EapolOnly) unless this association's pairwise key was installed or the join
 * itself was an explicit open-system one (CEN_JOIN_AKM_OPEN), which has none. */
VOID WifiPortClose(WIFI_DEVICE *W);
NTSTATUS WifiPortOpen(WIFI_DEVICE *W);
/* Key install (CentauriWifiRadio.c), Bus.Lock held. WifiKeyInstall sends
 * AciSetMasterKey (0x30000) carrying the BSSID, key type (1=PTK, 2=GTK), key
 * index, direct-install opcode 5, key length (16) and key bytes; it sets
 * KeyEverInstalled before the first key byte reaches the device. Firmware
 * KeyGen_SetKeyToFwDB programs hardware CCMP tables and enables TR25 TX
 * encryption when the pairwise key installs. */
NTSTATUS WifiKeyInstall(WIFI_DEVICE *W, const CEN_WDI_KEY_DESC *Key);
/* Read-only AciGetPrivacyConfig probe, sent once at device start: tries 0x31,
 * then 0x70031 when the firmware refuses or ignores the first. Records which
 * answered in PrivacyCommand / PrivacyStatus. Sends no write command, and an
 * unanswered probe is not a session fault. */
NTSTATUS WifiPrivacyProbe(WIFI_DEVICE *W);
/* Records (AppleCentauriWifi.c). Snapshots run under Bus.Lock; the values are
 * written with WifiRecordValues after the lock is released. */
#define WIFI_CONNECT_RECORD 17u
#define WIFI_PORT_RECORD 41u
ULONG WifiConnectSnapshot(WIFI_DEVICE *W, ULONG *R);
ULONG WifiPortSnapshot(WIFI_DEVICE *W, ULONG *R);
/* PASSIVE_LEVEL, Bus.Lock not held: snapshot and write AppleCentauriWifiPortV1. */
VOID WifiPortRecord(WIFI_DEVICE *W);
/* Clears RxHold and wakes the receive queue (PASSIVE_LEVEL, no lock held). */
VOID WifiRxRelease(WIFI_DEVICE *W);
VOID WifiLink(WIFI_DEVICE *W, BOOLEAN Connected);
VOID WifiRecordValues(WDFDEVICE Device, PCUNICODE_STRING Name, ULONG *Values, ULONG Count);
/* Teardown trail: WifiStopNote at any IRQL; WifiStopMark notes and flushes
 * AppleCentauriWifiStopV1 (PASSIVE_LEVEL only). */
VOID WifiStopNote(WIFI_DEVICE *W, ULONG Step);
VOID WifiStopMark(WIFI_DEVICE *W, ULONG Step);
/* Before a WiFiCx/NetAdapterCx call: when teardown or a datapath stop is in
 * progress, record Step (flushed at PASSIVE_LEVEL, noted otherwise). Returns
 * TRUE when the datapath is down. */
BOOLEAN WifiCxGuard(WIFI_DEVICE *W, ULONG Step);

/* Datapath and adapter configuration shared by the WiFiCx station adapter. */
NTSTATUS WifiAdapterCreate(WIFI_DEVICE *W, NETADAPTER_INIT *Init, NETADAPTER *Adapter);
NTSTATUS WifiAdapterConfigure(WIFI_DEVICE *W, NETADAPTER Adapter);

/* WiFiCx owner (CentauriWifiCx.cpp). WifiCxInitialize is called from device add
 * after WdfDeviceCreate; it registers the device with WifiCx. WifiCxDeviceInitConfig
 * is the C bridge to WifiDeviceInitConfig, which only exists in the C++ header. */
NTSTATUS WifiCxDeviceInitConfig(PWDFDEVICE_INIT Init);
NTSTATUS WifiCxInitialize(WIFI_DEVICE *W, WDFDEVICE Device);
NTSTATUS WifiCxSetCapabilities(WIFI_DEVICE *W);
/* Timer hook, called with Bus.Lock held after WifiPoll: advances a Windows
 * scan and requests the worker for completions and firmware disconnects. */
VOID WifiCxTick(WIFI_DEVICE *W);
VOID WifiCxStop(WIFI_DEVICE *W);


/* WDF_DECLARE_CONTEXT_TYPE_WITH_NAME emits `extern "C" extern const ...`, which
 * clang rejects in C++, so the accessor is declared here and defined in
 * AppleCentauriWifi.c, where the macro works in C. */
WIFI_DEVICE *WifiGetContext(WDFOBJECT Object);

#ifdef __cplusplus
}
#endif
