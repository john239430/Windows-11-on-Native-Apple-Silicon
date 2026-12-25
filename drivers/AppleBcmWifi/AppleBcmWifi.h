/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_WIFI_H
#define APPLE_BCM_WIFI_H

#include <ntddk.h>
#include <wdf.h>
#include <netadaptercx.h>
/* netadaptercx.h pulls in net/fragment.h but NOT the fragment
 * virtual-address extension, which is where
 * NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME/_VERSION_1 and
 * NetExtensionGetFragmentVirtualAddress() live. */
#include <net/virtualaddress.h>
#include <wificx.h>

#include "AppleBcmWifiCore.h"
#include "AppleBcmWifiTelemetry.h"
#include "../AppleWifiCommon/WifiCountry.h"
#include "../AppleBcmCommon/AppleBcmDartClient.h"
#include "../AppleBcmCommon/AppleBcmInterruptDiag.h"
/* Defines APPLE_BCM_WIFI_HARDWARE and only forward-declares the device
 * context, so this include direction is the acyclic one. */
#include "AppleBcmWifiHardware.h"
/* Same acyclic rule as AppleBcmWifiHardware.h: AppleBcmWifiWdi.h only ever
 * refers to the device context by its struct tag, so it can be included here
 * and its state block embedded below. */
#include "AppleBcmWifiWdi.h"

#define APPLE_BCM_WIFI_POOL_TAG 'fWmB' /* "BmWf" */

/*
 * Poll-fallback intervals, value-for-value the measured Bluetooth pair
 * (APPLE_BCM_BT_POLL_INTERVAL_DEFAULT_MS / _IDLE_): 32 ms while MSI is
 * unproven, 512 ms as the missed-interrupt safety net once it proves itself.
 * Floor and cap bound what the registry can ask for; an EXPLICIT 0 is
 * refused at the read site, not here -- see AppleBcmWifiCreatePollTimer.
 */
#define APPLE_BCM_WIFI_POLL_INTERVAL_DEFAULT_MS 8u
#define APPLE_BCM_WIFI_POLL_IDLE_DEFAULT_MS 512u
#define APPLE_BCM_WIFI_POLL_INTERVAL_FLOOR_MS 4u
#define APPLE_BCM_WIFI_POLL_INTERVAL_CAP_MS 1000u

/*
 * Deferred WiFiCx peer-registration op codes (0.104.0.0). WifiAdapterAddPeer /
 * WifiAdapterRemovePeer are PASSIVE_LEVEL-only, but the link-state edge that
 * decides which to apply is taken on the firmware-event path that can run at
 * DISPATCH_LEVEL, so the edge records one of these and the passive poll timer
 * applies it. See PendingPeerOp in the device context.
 */
#define APPLE_BCM_WIFI_PEER_OP_NONE 0
#define APPLE_BCM_WIFI_PEER_OP_ADD 1
#define APPLE_BCM_WIFI_PEER_OP_REMOVE 2

/*
 * Staging FIFO between the completion DPC and the NetAdapterCx RX queue.
 *
 * The DPC cannot write into a NET_RING directly: NetAdapterCx owns the ring's
 * producer/consumer indices and only the EvtPacketQueueAdvance callback may
 * move them. So the DPC copies each completed frame into this FIFO and asks
 * NetAdapterCx for an advance; AppleBcmWifiEvtAdvanceRxQueue then drains it
 * into whatever OS-provided buffers the ring is offering.
 *
 * Depth is generous relative to the number of RX buffers posted to the device
 * (APPLE_BCM_WIFI_RX_BUFFER_COUNT), so a burst cannot overrun it before the
 * advance callback runs. An overrun drops the oldest frame and is counted, not
 * silently ignored -- a drop counter that never moves is evidence, and one
 * that does move is a tuning signal.
 */
#define APPLE_BCM_WIFI_RX_STAGE_DEPTH 2048u
#define APPLE_BCM_WIFI_RX_STAGE_FRAME_SIZE 2048u
#define APPLE_BCM_WIFI_PENDING_EAPOL_DEPTH 8u

typedef struct _APPLE_BCM_WIFI_RX_STAGE_ENTRY {
    ULONG Length;
    UCHAR Frame[APPLE_BCM_WIFI_RX_STAGE_FRAME_SIZE];
} APPLE_BCM_WIFI_RX_STAGE_ENTRY, *PAPPLE_BCM_WIFI_RX_STAGE_ENTRY;

typedef struct _APPLE_BCM_WIFI_PENDING_EAPOL_FRAME {
    ULONG Length;
    UCHAR Frame[APPLE_BCM_WIFI_RX_STAGE_FRAME_SIZE];
} APPLE_BCM_WIFI_PENDING_EAPOL_FRAME,
  *PAPPLE_BCM_WIFI_PENDING_EAPOL_FRAME;

#define APPLE_BCM_WIFI_TEST_DOORBELL_OFFSET 0x7f04u
#define APPLE_BCM_WIFI_TEST_REQUEST_LO      0x7f08u
#define APPLE_BCM_WIFI_TEST_REQUEST_HI      0x7f0cu
#define APPLE_BCM_WIFI_TEST_STATUS          0x7f10u
#define APPLE_BCM_WIFI_TEST_COMPLETE        1u
#define APPLE_BCM_WIFI_TEST_COMMAND_ID      2u
#define APPLE_BCM_WIFI_DMA_SIZE             PAGE_SIZE
#define APPLE_BCM_WIFI_COMPLETION_OFFSET    0x40u
#define APPLE_BCM_WIFI_PAYLOAD_OFFSET       0x100u
#define APPLE_BCM_WIFI_TEST_IDENTITY_SIZE   13u

/* Physical BAR0/ChipCommon/PCIe2 offsets, cited from
 * drivers/AppleBcmWifi/README.md and
 * the m1n1 OTP capture path. */
#define APPLE_BCM_WIFI_PHYS_BAR0_BACKPLANE_WINDOW 0x80u
#define APPLE_BCM_WIFI_PHYS_BAR0_PCIE2_OFFSET     0x2000u
#define APPLE_BCM_WIFI_PHYS_BAR0_CHIPCOMMON_OFFSET 0x3000u
/* ChipCommon "chipid" and "eromptr" registers, cited from
 * linux/include/linux/bcma/bcma_driver_chipcommon.h (BCMA_CC_ID==0x0,
 * BCMA_CC_EROM==0xfc); this project has not independently confirmed these
 * two offsets against live BCM4388 hardware. */
#define APPLE_BCM_WIFI_CHIPCOMMON_ID_OFFSET   0x0000u
#define APPLE_BCM_WIFI_CHIPCOMMON_EROM_OFFSET 0x00fcu
/*
 * How much of the EROM to snapshot before walking it.
 *
 * brcmfmac has no equivalent: brcmf_chip_dmp_erom_scan() reads the live
 * device one descriptor at a time until it hits an end-of-table descriptor
 * (chip.c:905-967), so it is bounded by the table, not by a buffer. This
 * driver snapshots instead, because every windowed read costs a PCI config
 * write and reading the table twice (once to size it, once to walk it) would
 * double that.
 *
 * 256 words (1 KiB) was too tight to be comfortable: m1n1 observed NINETEEN
 * components on this part (trace_wlan.py:462-482) and a component costs 2
 * identifier words plus its port, address and wrapper descriptors, so a
 * long table could genuinely have run off the end -- silently, because the
 * old walk treated running out of words as success. 1024 words is one full
 * backplane page, comfortably more than any bcma EROM, and
 * apple_bcm_wifi_erom_result::words_exhausted now reports the case rather
 * than hiding it.
 *
 * WHY 1024 IS SAFE, RE-EXAMINED 2026-07-31.
 *
 * This value bounds a HOST BUFFER, not a hardware access. It decides how many
 * separate, individually window-bounded reads AppleBcmWifiReadBackplaneWords()
 * issues -- it can never widen one of them, because every access is planned by
 * AppleBcmWifiPlanWindowedAccess(), which refuses anything that would straddle
 * the 4 KiB window regardless of what the caller asked for. Raising it further
 * would move the window forward more times; it would not reach further within
 * a window. The address bound is therefore enforced independently of this
 * number, which is exactly the condition under which relaxing the old 256-word
 * limit is defensible.
 */
#define APPLE_BCM_WIFI_EROM_MAX_WORDS 1024u

/*
 * REMOVED, and left as a tombstone so it cannot come back by accident:
 *
 *   #define APPLE_BCM_WIFI_GCI_CORE_BASE       0x18010000u
 *   #define APPLE_BCM_WIFI_GCI_OTP_PAGE_OFFSET 0x1000u
 *   #define APPLE_BCM_WIFI_GCI_PAGE_SIZE       0x1000u
 *
 * A hard-coded backplane address plus an invented 4 KiB length. Reading it
 * froze the guest on 2026-07-31 (backplane 0x18011800 was an Unsupported
 * Request -> synchronous external abort -> trapped by m1n1) and had already
 * cost two physical reboots at the m1n1 proxy. Its own source
 * (the m1n1 OTP capture path) calls it "a documented hypothesis
 * set, not settled fact".
 *
 * The OTP region is now decided by AppleBcmWifiOtpPlanForChip() -- a port of
 * brcmf_pcie_read_otp()'s per-chip table, in which BCM4388 has no entry --
 * and resolved against the EROM-enumerated core base, never a constant. See
 * AppleBcmWifiReadWifiOtp() in AppleBcmWifi.c.
 */

/* Registry configuration under the device hardware key. */
#define APPLE_BCM_WIFI_REG_SYNTHETIC_TRANSPORT L"SyntheticTransport"
#define APPLE_BCM_WIFI_REG_MANIFEST_PATH L"ManifestPath"
#define APPLE_BCM_WIFI_REG_COUNTRY L"WifiCountry"
/*
 * Written by the driver, not the operator: a monotonic count of
 * EvtDevicePrepareHardware entries that survives device removal. Lives under
 * the service Parameters key, alongside the aperture-quirk breadcrumb, for
 * the same reason -- the device context is zeroed at every AddDevice, and a
 * devnode restart makes a new device object, so nothing in the context can
 * tell the first start from the fifteenth. Reported as start_generation.
 */
#define APPLE_BCM_WIFI_REG_START_GENERATION L"StartGeneration"
#define APPLE_BCM_WIFI_MANIFEST_MAX_FILE_SIZE (1u * 1024u * 1024u)
#define APPLE_BCM_WIFI_BLOB_MAX_FILE_SIZE (16u * 1024u * 1024u)

typedef struct _APPLE_BCM_WIFI_DEVICE_CONTEXT {
    WDFDEVICE Device;
    PUCHAR Bar0;
    ULONG Bar0Length;
    PHYSICAL_ADDRESS Bar0Physical;
    PUCHAR Bar2;
    ULONG Bar2Length;
    PHYSICAL_ADDRESS Bar2Physical;
    WDFDMAENABLER DmaEnabler;
    WDFCOMMONBUFFER ControlBuffer;
    NETADAPTER Adapter;
    WDFINTERRUPT Interrupt;
    BUS_INTERFACE_STANDARD BusInterface;
    BOOLEAN BusInterfaceAcquired;
    BOOLEAN SyntheticDevice;
    BOOLEAN FirmwareReady;
    BOOLEAN DartClientActive;
    BOOLEAN ManifestLoaded;
    struct apple_bcm_wifi_manifest Manifest;
    struct apple_bcm_wifi_erom_result Erom;
    struct apple_bcm_wifi_otp_identity OtpIdentity;
    char ChipRevisionLetter;
    ULONG ChipCommonId;
    struct apple_bcm_wifi_start_telemetry_v1 StartTelemetry;

    /* DART provider client + the single DMA arena every device-visible buffer
     * is carved out of. See AppleBcmDartClient.h. */
    APPLE_BCM_DART_CLIENT DartClient;
    APPLE_BCM_DART_ARENA Arena;

    /* Physical bring-up state (AppleBcmWifiHardware.h). */
    APPLE_BCM_WIFI_HARDWARE Hardware;

    /*
     * The five-gate MSI diagnosis (AppleBcmInterruptDiag.h). Filled in across
     * PrepareHardware (gates 1-2) and D0EntryPostInterruptsEnabled (gates 3-4),
     * summarized once with the delivery count at the end of bring-up.
     */
    APPLE_BCM_INTERRUPT_FACTS InterruptFacts;

    /*
     * Phase 2 -- everything that can only be correct once the framework has
     * connected this device's interrupt -- runs exactly once per
     * PrepareHardware. A D0 exit/entry cycle without an intervening
     * ReleaseHardware would otherwise re-run a firmware boot on a device that
     * is already up, which is worse than declining.
     */
    BOOLEAN InterruptPhaseEligible;
    BOOLEAN InterruptPhaseComplete;

    /*
     * The PASSIVE-LEVEL completion-ring poll fallback, mirrored from the
     * MEASURED AppleBcmBluetooth design (AppleBcmBtCreatePollTimer /
     * AppleBcmBtEvtPollTimer): on this platform MSI has never delivered --
     * Bluetooth's live record reads InterruptCount=0, DrainFromTimer=4514 --
     * so without a timer every unsolicited completion (scan results, events,
     * RX) sits in the ring until an IOCTL wait happens to poll it.
     *
     * Differences from Bluetooth, both forced by the backplane TCM backend:
     * the callback runs at PASSIVE_LEVEL (ring-index access is a config-space
     * window move there), and KMDF refuses periodic passive timers, so the
     * timer is one-shot and re-arms itself; PollStopping closes the
     * stop-vs-re-arm race that a periodic timer never has.
     *
     * Bluetooth's two hard-won registry lessons are carried over verbatim in
     * AppleBcmWifiCreatePollTimer: an EXPLICIT PollIntervalMs=0 is refused
     * (measured 2026-08-03 killing the BT radio post-start), and the idle
     * default is NOT routed through the active clamp (which silently demoted
     * 512 to 32 in the BT record).
     */
    WDFTIMER PollTimer;
    PEX_TIMER HighResPollTimer;
    WDFWORKITEM PollWorkItem;
    EX_RUNDOWN_REF PollTimerRundown;
    BOOLEAN PollTimerRundownWaited;
    ULONG PollIntervalMs;
    ULONG PollIdleIntervalMs;
    BOOLEAN PollTimerBackedOff;
    BOOLEAN PollStopping;
    volatile LONG DisplayOff;
    PVOID DisplayStateHandle;
    volatile LONG PollWorkItemOwnsRearm;
    volatile LONG PollIdleStreak;
    volatile LONG PollTicks;
    LONG PollLastInterruptsClaimed;
    ULONG PollNoMsiMsgStreak;

    /*
     * The BAR access gate (0.149.0.0). KMDF takes a started device out of D0
     * as D0Exit -> Dx IRP (pci.sys: D3hot) -> ReleaseHardware, and in D3hot a
     * BAR read is an Unsupported Request that this root complex turns into a
     * guest-killing synchronous external abort. Before 0.149 no D0Exit was
     * registered, so nothing stopped the BAR readers in time.
     *
     *   HwBarGateClosed  non-zero once D0Exit (or a failed D0 entry) has run
     *                    its device steps: every BAR0/BAR2 accessor refuses,
     *                    with no bus access, until PrepareHardware or D0Entry
     *                    reopens it. Read without a lock: it only ever closes
     *                    after HwRundown has drained every holder.
     *   HwClosing        set first in D0Exit: IOCTL waits and the console
     *                    dump stop early instead of holding D0Exit up.
     *   HwRundown        held across every runtime path that reaches the BARs
     *                    (an IOCTL, a poll tick, the ring service). D0Exit
     *                    waits for it before its own device steps, so no
     *                    accessor is mid-flight when the gate closes.
     *   HwRundownWaited  the rundown has been waited for and must be
     *                    re-initialized, not waited for again, on reopen.
     *   HwBarGateRefusals  BAR accesses refused with the gate closed (copied
     *                    into hw_gate_refusals in the start telemetry).
     *   QuiesceSiteThisStart  APPLE_BCM_WIFI_QUIESCE_SITE_* of the last
     *                    quiesce attempt since PrepareHardware; zero if none.
     *                    ReleaseHardware keeps a D0-side receipt instead of
     *                    overwriting it with its own refusal.
     *   FirmwareStoppedByD0Exit  a sleep/hibernate D0Exit quiesced the
     *                    firmware; if D0 comes back without ReleaseHardware,
     *                    the device is restarted rather than driven.
     */
    volatile LONG HwBarGateClosed;
    volatile LONG HwClosing;
    EX_RUNDOWN_REF HwRundown;
    BOOLEAN HwRundownWaited;
    BOOLEAN FirmwareStoppedByD0Exit;
    BOOLEAN InPlaceReattachPending;
    BOOLEAN SuppressGetVerSetFailed;
    ULONG ReattachAttempt;
    WDFWORKITEM RuntimeRecoveryWorkItem;
    volatile LONG RuntimeRecoveryScheduled;
    volatile LONG RuntimeRecoveryInProgress;
    volatile LONG D0ExitInProgress;
    volatile LONG ConsecutiveIoctlTimeouts;
    ULONG RuntimeRecoveryCount;
    PVOID RuntimeRecoveryThread;
    volatile LONG HwBarGateRefusals;
    ULONG QuiesceSiteThisStart;

    /*
     * Three distinct MAC identities (0.139.0.0) -- do NOT collapse them:
     *
     *   PermanentMac       the firmware/OTP link address read once at adapter
     *                      create (cur_etheraddr). It is the NetAdapterCx
     *                      PERMANENT address and is NEVER rewritten by a reset.
     *   AdapterConfiguredMac  the optional MAC from SET_ADAPTER_CONFIGURATION.
     *                      That OID normally arrives before any port exists, so
     *                      it is cached here and consumed at EvtCreateAdapter.
     *   MacAddress         Port.CurrentMac -- the authoritative ACTIVE address
     *                      used for firmware traffic (cur_etheraddr), the
     *                      NetAdapterCx CURRENT address, and LINK_INFO's
     *                      LocalLinkMAC. Precedence when choosing it:
     *                      permanent < SET_ADAPTER_CONFIGURATION < DOT11_RESET.
     *
     * Never invented for the physical path.
     */
    UCHAR MacAddress[6];
    BOOLEAN MacAddressValid;
    UCHAR PermanentMac[6];
    BOOLEAN PermanentMacValid;
    /*
     * Exact-machine address provisioned from Apple's ADT by the deployment
     * tooling. The Apple BCM4388 NVRAM board file intentionally carries no
     * macaddr= record; without this value firmware invents a new locally
     * administered address on each load.
     */
    UCHAR ProvisionedMac[6];
    BOOLEAN ProvisionedMacValid;
    UCHAR AdapterConfiguredMac[6];
    BOOLEAN AdapterConfiguredMacValid;

    /* NDIS datapath. */
    NETPACKETQUEUE RxQueue;
    NETPACKETQUEUE TxQueue;
    /* Current NDIS receive packet filter (OID_GEN_CURRENT_PACKET_FILTER),
     * stored from EvtSetReceiveFilter. Declaring the receive-filter capability
     * is mandatory for RX to flow -- see AppleBcmWifiEvtSetReceiveFilter. */
    volatile LONG PacketFilter;
    BOOLEAN LinkUp;

    /*
     * Deferred WiFiCx peer registration (0.104.0.0). The WiFiCx station data
     * path stays STOPPED -- no RX buffers posted, no TX polling -- until the
     * driver registers the associated AP as a peer via WifiAdapterAddPeer; that
     * call is what installs the active per-peer TX handler and signals the port
     * monitor to start the NET queues. WifiAdapterRemovePeer tears it down on
     * link loss. Both are PASSIVE_LEVEL-only, but the link-state edge that
     * decides add/remove is taken on the firmware-event/completion path, which
     * can run at DISPATCH_LEVEL. The edge records the desired op here and the
     * passive poll timer applies it. PeerActive is touched only by that timer
     * (single consumer), so add/remove are idempotent without a lock; the
     * 6-byte address is published under WdiLock. PendingPeerOp is one of
     * APPLE_BCM_WIFI_PEER_OP_*.
     */
    volatile LONG PendingPeerOp;
    UCHAR PendingPeerAddr[6];
    BOOLEAN PeerActive;

    /*
     * NetAdapterCx notification gates. The framework calls
     * EvtSetNotificationEnabled(queue, TRUE) when it wants to be woken by
     * NetRx/TxQueueNotifyMore...Available, and (FALSE) around running the
     * advance callback. The producer side (AppleBcmWifiIndicateReceive) must
     * wake the framework only while RX notifications are enabled, or it breaks
     * the edge-triggered contract. TX completes synchronously inside the
     * advance callback (no deferred completion), so its flag is informational.
     */
    volatile LONG TxNotificationEnabled;
    volatile LONG RxNotificationEnabled;
    volatile LONG TxBackpressured;

    /* Set by the WDI dispatch (any IRQL) when the v52 WDI trace fields change;
     * the passive poll timer persists them to the registry and clears this. */
    volatile LONG WdiTraceDirty;

    /*
     * The fragment virtual-address extension. NetAdapterCx does not put buffer
     * pointers in NET_FRAGMENT itself; the VA is carried in a named extension
     * that each queue must query once and then index per fragment. Cached per
     * queue because NetTxQueueGetExtension/NetRxQueueGetExtension are
     * queue-scoped and must not be called from the advance callback.
     */
    NET_EXTENSION TxVirtualAddressExtension;
    NET_EXTENSION RxVirtualAddressExtension;

    PAPPLE_BCM_WIFI_RX_STAGE_ENTRY RxStage;
    volatile LONG RxStageHead;   /* producer: the DPC */
    volatile LONG RxStageTail;   /* consumer: EvtAdvanceRxQueue */
    volatile LONG RxStageDropped;
    volatile LONG RxIndicated;
    volatile LONG TxSubmitted;
    volatile LONG TxDropped;
    volatile LONG RxDot11Sequence;
    KSPIN_LOCK RxStageLock;

    /*
     * Bounded pre-authorization EAPOL queue (0.142.0.0). The firmware can
     * deliver M1 immediately after association, before the NetAdapter media
     * transition and CONNECT_COMPLETE have made NDIS ready to accept it. All
     * fields are protected by RxStageLock, shared with the normal RX FIFO so
     * release into that FIFO is atomic with respect to firmware RX.
     */
    APPLE_BCM_WIFI_PENDING_EAPOL_FRAME
        PendingEapol[APPLE_BCM_WIFI_PENDING_EAPOL_DEPTH];
    ULONG PendingEapolHead;
    ULONG PendingEapolTail;
    ULONG PendingEapolCount;
    BOOLEAN EapolBufferingActive;
    BOOLEAN EapolReleaseReady;

    /* Client-owned NetAdapter media state. */
    ULONG OperationalMediaState; /* NET_IF_MEDIA_CONNECT_STATE value */
    volatile LONG64 DatapathEventSequence;

    /*
     * WDI command surface (AppleBcmWifiWdi.c). WdiLock guards the task slots,
     * which are touched both by EvtWifiDeviceSendCommand (<= DISPATCH_LEVEL)
     * and by firmware event delivery in the completion DPC.
     */
    APPLE_BCM_WIFI_WDI_STATE Wdi;
    KSPIN_LOCK WdiLock;

    /*
     * Backing store for the band/PHY capability publication
     * (AppleBcmWifiWdiPublishRadioCapabilities, 0.74.0.0). WiFiCx's
     * WifiDeviceSet*Capabilities calls STORE the embedded pointers rather
     * than deep-copying the lists -- the same property the station
     * capabilities' static algorithm arrays already work around -- so these
     * arrays must live exactly as long as the device does: here, not on a
     * stack and not in a pool block anyone frees. Indices 0/1/2 are the
     * 2.4/5/6 GHz bands. Sixty-four channel slots cover the largest real
     * band list (6 GHz defines 59 20-MHz channels); entries beyond the
     * measured count are simply never referenced.
     */
    WDI_CHANNEL_MAPPING_ENTRY BandChannels[3][64];
    UINT32 BandChannelWidths[3][8];
    WDI_PHY_TYPE BandPhyTypes[3][8];
    WIFI_BAND_INFO BandInfo[3];
    WIFI_PHY_INFO PhyInfo[8];

    /* Regulatory country state: active ISO-3166 alpha-2 programmed via the
     * Broadcom "country" iovar, provenance, pinned flag (explicit WifiCountry
     * registry override), and per-scan 802.11d Country IE vote accumulator
     * (guarded by WdiLock). */
    char ActiveCountry[2];
    BOOLEAN ActiveCountryValid;
    BOOLEAN CountryPinned;
    enum apple_wifi_country_source ActiveCountrySource;
    int32_t ActiveCountryRev;
    struct apple_wifi_country_votes ScanCountryVotes;
    BOOLEAN CountryUpdateQueued;
} APPLE_BCM_WIFI_DEVICE_CONTEXT, *PAPPLE_BCM_WIFI_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BCM_WIFI_DEVICE_CONTEXT,
                                   AppleBcmWifiGetContext)

/*
 * Live-diagnostics root (0.115.0.0). The m1n1 hypervisor can read arbitrary
 * guest kernel VAs but cannot trap EL1 breakpoints, so to SEE inside WiFiCx's
 * per-port state we hand the reader a rooted pointer chain from a fixed
 * AppleBcmWifi.sys .data location. Magic marks the block once populated (scan
 * AppleBcmWifi's .data for it, or resolve g_AppleBcmWifiDiag from the PDB).
 * NetAdapter is our NETADAPTER handle; NetAdapterObjCtx is a real kernel
 * pointer INTO that adapter object (our WDF typed context), which the WiFiCx
 * port context neighbours. LastLinkSpeed is the exact, distinctive value we
 * last placed in WDI_INDICATION_LINK_STATE_CHANGE (2400000 + nonce) -- finding
 * it in the WiFiCx port's speed cache PROVES the LSC handler ran; not finding
 * it proves the indication was never routed to the handler. PeerBssid is the
 * AP MAC we AddPeer'd (also stored in WiFiCx's peer collection at PORT+0x420).
 */
typedef struct _APPLE_BCM_WIFI_DIAG {
    volatile ULONG64 Magic;          /* APPLE_BCM_WIFI_DIAG_MAGIC when valid    */
    PVOID   DeviceContext;           /* PAPPLE_BCM_WIFI_DEVICE_CONTEXT          */
    PVOID   NetAdapter;              /* Context->Adapter (WDFOBJECT handle)     */
    PVOID   NetAdapterObjCtx;        /* AppleBcmWifiGetObjectContext(Adapter)   */
    PVOID   WdfDevice;               /* Context->Device                         */
    volatile ULONG LastLinkSpeed;    /* exact Tx/RxLinkSpeed last put in LSC    */
    volatile ULONG LinkStateIndSent; /* LSC indications generated + sent        */
    UCHAR   LocalMac[6];             /* our adapter MAC                         */
    UCHAR   PeerBssid[6];            /* AP BSSID last AddPeer'd / reported       */
    volatile ULONG ConnectPortId;    /* task.PortId used for the connect LSC     */
    volatile ULONG LastLinkSpeedPort0; /* speed of the PortId-0 probe LSC (0.116) */
    volatile ULONG WifiCxAdapterType;  /* WifiAdapterGetType() (0.117 diag)        */
    volatile ULONG WifiCxPortId;       /* WifiAdapterGetPortId() (0.117 diag)      */
    volatile ULONG ApReqLen;           /* generated id-55 wire length (0.120 diag)  */
    UCHAR   ApReqRaw[80];              /* generated id-55 wire bytes (0.120 diag)   */
} APPLE_BCM_WIFI_DIAG, *PAPPLE_BCM_WIFI_DIAG;

/* "ABWDIAG1" as a little-endian 64-bit tag. */
#define APPLE_BCM_WIFI_DIAG_MAGIC 0x3147414944574241ULL

extern APPLE_BCM_WIFI_DIAG g_AppleBcmWifiDiag;

/*
 * This WDK's NetAdapterCx exposes no NetAdapterGetDevice() and no
 * NetTxQueueGetDevice()/NetRxQueueGetDevice() -- checked against
 * netadapter.h / nettxqueue.h / netrxqueue.h in
 * Include/10.0.26100.0/km/netcx/kmdf/adapter/2.5, which between them declare
 * only Create, Start, Stop, the Set-capability family,
 * GetRingCollection, GetExtension and GetNetLuid.
 * So the datapath callbacks cannot walk back to the WDFDEVICE, and the device
 * context pointer is instead stashed in a small object context attached to the
 * NETADAPTER and to each NETPACKETQUEUE at creation time. This is the
 * documented NetAdapterCx pattern, not a workaround.
 */
typedef struct _APPLE_BCM_WIFI_OBJECT_CONTEXT {
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT DeviceContext;
} APPLE_BCM_WIFI_OBJECT_CONTEXT, *PAPPLE_BCM_WIFI_OBJECT_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BCM_WIFI_OBJECT_CONTEXT,
                                   AppleBcmWifiGetObjectContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleBcmWifiEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleBcmWifiEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleBcmWifiEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleBcmWifiEvtD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED
    AppleBcmWifiEvtD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT AppleBcmWifiEvtD0Exit;
EVT_WIFI_DEVICE_SEND_COMMAND AppleBcmWifiEvtSendCommand;
EVT_WIFI_DEVICE_CREATE_ADAPTER AppleBcmWifiEvtCreateAdapter;
EVT_NET_ADAPTER_CREATE_TXQUEUE AppleBcmWifiEvtCreateTxQueue;
EVT_NET_ADAPTER_CREATE_RXQUEUE AppleBcmWifiEvtCreateRxQueue;
EVT_NET_ADAPTER_SET_RECEIVE_FILTER AppleBcmWifiEvtSetReceiveFilter;
EVT_PACKET_QUEUE_ADVANCE AppleBcmWifiEvtAdvanceTxQueue;
EVT_PACKET_QUEUE_ADVANCE AppleBcmWifiEvtAdvanceRxQueue;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED AppleBcmWifiEvtSetTxQueueNotification;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED AppleBcmWifiEvtSetRxQueueNotification;
EVT_PACKET_QUEUE_START AppleBcmWifiEvtStartTxQueue;
EVT_PACKET_QUEUE_START AppleBcmWifiEvtStartRxQueue;
EVT_PACKET_QUEUE_STOP AppleBcmWifiEvtStopTxQueue;
EVT_PACKET_QUEUE_STOP AppleBcmWifiEvtStopRxQueue;
EVT_PACKET_QUEUE_CANCEL AppleBcmWifiEvtCancelTxQueue;
EVT_PACKET_QUEUE_CANCEL AppleBcmWifiEvtCancelRxQueue;
EVT_WDF_INTERRUPT_ISR AppleBcmWifiEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC AppleBcmWifiEvtInterruptDpc;
EVT_WDF_TIMER AppleBcmWifiEvtPollTimer;
EVT_WDF_WORKITEM AppleBcmWifiEvtRuntimeRecoveryWorkItem;

VOID AppleBcmWifiSetOperationalMedia(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
    NET_IF_MEDIA_CONNECT_STATE MediaState,
    enum apple_bcm_wifi_media_set_stage Stage,
    BOOLEAN Force);
VOID AppleBcmWifiBeginEapolBuffering(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context);
VOID AppleBcmWifiReleaseBufferedEapol(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context);
VOID AppleBcmWifiClearBufferedEapol(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
    BOOLEAN CountAsEpochChange);
VOID AppleBcmWifiPublishCountryState(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context);
VOID AppleBcmWifiScheduleRuntimeRecovery(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
    ULONG TrapAddress);

#endif
