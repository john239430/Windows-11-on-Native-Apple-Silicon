/* SPDX-License-Identifier: MIT */
/* WiFiCx station owner for the N1 Alpha Wi-Fi device.
 *
 * This file registers the device with WifiCx, reports the station, band and PHY
 * capabilities, creates the default (extensible station) NetAdapter, and
 * dispatches WDI command messages (M1) onto the existing firmware control and
 * scan engines. The datapath itself stays in AppleCentauriWifi.c: the firmware
 * moves Ethernet frames, so NetAdapterCx queues are unchanged.
 *
 * Task messages complete their M3 as soon as the work is accepted; the matching
 * M4 indication is sent from the passive worker when the firmware reports the
 * result. Indications are built by the pinned WDK TLV generator in
 * CentauriWifiWdi.cpp and CentauriWifiScanTlv.cpp. */
#define CEN_FILE_ID 4
#include <ntddk.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <wificx.h>

extern "C" {
#include "../AppleCentauriCommon/Centauri.h"
}
#include "CentauriWifi.h"

/* The firmware associates with RSNA-PSK/CCMP and, as an open station, with no
 * security at all. With WifiEnterprise (default) RSNA (802.1X)/CCMP is added:
 * the join is the same keyless one, Windows runs EAP and the 4-way handshake
 * over the EAPOL gate and installs CCMP keys as for PSK. WEP, TKIP, WPA, SAE
 * (needs host-SAE frame exchange the firmware protocol does not expose), GCMP
 * and the PMF-only AKMs are not implemented and must not be advertised. The
 * RSNA pair is last so that the PSK-only list is a prefix of it. */
static const DOT11_AUTH_CIPHER_PAIR CxUnicastAlgorithms[] = {
    { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
    { DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP },
    { DOT11_AUTH_ALGO_RSNA, DOT11_CIPHER_ALGO_CCMP },
};
static const DOT11_AUTH_CIPHER_PAIR CxMulticastAlgorithms[] = {
    { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
    { DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP },
    { DOT11_AUTH_ALGO_RSNA, DOT11_CIPHER_ALGO_CCMP },
};

/* Country-aware 2.4 GHz (up to ch 14) and 5 GHz (up to ch 177) channel tables,
 * populated dynamically in CxSetBandCapabilities from AppleWifiCountryBuildBandPlan
 * so international channels (EU ch 12-13, JP ch 14, US UNII-4 169-177) are
 * recognized by WiFiCx while firmware command 9 + command 19 enforce active
 * over-the-air regulatory rules. */
static WDI_CHANNEL_MAPPING_ENTRY CxChannels24[APPLE_WIFI_MAX_24GHZ_CHANNELS];
static WDI_CHANNEL_MAPPING_ENTRY CxChannels5[APPLE_WIFI_MAX_5GHZ_CHANNELS];
/* Extended tables first (HE/EHT, 160 MHz: the N1 is a 2x2 Wi-Fi 7 radio and the
 * firmware builds the association request from its own capabilities); the
 * legacy HT/VHT tables are what earlier builds advertised and are the fallback
 * if WiFiCx refuses the extended ones. 320 MHz exists only in 6 GHz, which is
 * not advertised (it needs SAE). */
static WDI_PHY_TYPE CxPhys24[] = { WDI_PHY_TYPE_DSSS, WDI_PHY_TYPE_HRDSSS, WDI_PHY_TYPE_ERP, WDI_PHY_TYPE_HT,
                                   WDI_PHY_TYPE_HE, WDI_PHY_TYPE_EHT };
static WDI_PHY_TYPE CxPhys5[] = { WDI_PHY_TYPE_OFDM, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_VHT, WDI_PHY_TYPE_HE,
                                  WDI_PHY_TYPE_EHT };
static UINT32 CxWidths24[] = { 20, 40 };
static UINT32 CxWidths5[] = { 20, 40, 80, 160 };
static WIFI_BAND_INFO CxBandInfo[] = {
    { WDI_BAND_ID_2400, TRUE, RTL_NUMBER_OF(CxPhys24), CxPhys24,
      RTL_NUMBER_OF(CxChannels24), CxChannels24, RTL_NUMBER_OF(CxWidths24), CxWidths24 },
    { WDI_BAND_ID_5000, TRUE, RTL_NUMBER_OF(CxPhys5), CxPhys5,
      RTL_NUMBER_OF(CxChannels5), CxChannels5, RTL_NUMBER_OF(CxWidths5), CxWidths5 },
};
static WIFI_BAND_INFO CxBandInfoLegacy[] = {
    { WDI_BAND_ID_2400, TRUE, 4, CxPhys24, RTL_NUMBER_OF(CxChannels24), CxChannels24, 1, CxWidths24 },
    { WDI_BAND_ID_5000, TRUE, 3, CxPhys5, RTL_NUMBER_OF(CxChannels5), CxChannels5, 3, CxWidths5 },
};

#define CEN_RATE(Value) { WDI_DATA_RATE_TX_RATE | WDI_DATA_RATE_RX_RATE, (Value) }
static WDI_DATA_RATE_ENTRY CxRates24Legacy[] = {
    CEN_RATE(2), CEN_RATE(4), CEN_RATE(11), CEN_RATE(22),
    CEN_RATE(12), CEN_RATE(18), CEN_RATE(24), CEN_RATE(36), CEN_RATE(48), CEN_RATE(72), CEN_RATE(96), CEN_RATE(108),
};
static WDI_DATA_RATE_ENTRY CxRates5Legacy[] = {
    CEN_RATE(12), CEN_RATE(18), CEN_RATE(24), CEN_RATE(36), CEN_RATE(48), CEN_RATE(72), CEN_RATE(96), CEN_RATE(108),
};
/* HT 20/40 MHz and VHT 80 MHz 1x1/2x2 MCS0-9 (in 0.5 Mbps units). */
static WDI_DATA_RATE_ENTRY CxRatesHt[] = {
    CEN_RATE(13), CEN_RATE(26), CEN_RATE(39), CEN_RATE(52), CEN_RATE(78), CEN_RATE(104), CEN_RATE(117), CEN_RATE(130),
    CEN_RATE(260), CEN_RATE(289),
};
static WDI_DATA_RATE_ENTRY CxRatesVht[] = {
    CEN_RATE(65), CEN_RATE(130), CEN_RATE(195), CEN_RATE(260), CEN_RATE(390),
    CEN_RATE(520), CEN_RATE(585), CEN_RATE(650), CEN_RATE(780), CEN_RATE(867),
    CEN_RATE(1170), CEN_RATE(1300), CEN_RATE(1560), CEN_RATE(1733),
};
/* HE 2x2 0.8 us GI: 80 MHz MCS0-11, then 160 MHz MCS7/9/11. */
static WDI_DATA_RATE_ENTRY CxRatesHe[] = {
    CEN_RATE(144), CEN_RATE(288), CEN_RATE(432), CEN_RATE(576), CEN_RATE(865), CEN_RATE(1153),
    CEN_RATE(1297), CEN_RATE(1441), CEN_RATE(1729), CEN_RATE(1922), CEN_RATE(2162), CEN_RATE(2402),
    CEN_RATE(2882), CEN_RATE(3843), CEN_RATE(4804),
};
/* EHT 2x2 0.8 us GI: 160 MHz MCS12/13, 320 MHz MCS11/12/13. */
static WDI_DATA_RATE_ENTRY CxRatesEht[] = {
    CEN_RATE(5188), CEN_RATE(5765), CEN_RATE(9608), CEN_RATE(10376), CEN_RATE(11529),
};
/* The legacy tables are the first six entries (WifiCxSetCapabilities). */
static WIFI_PHY_INFO CxPhyInfo[] = {
    { WDI_PHY_TYPE_DSSS, RTL_NUMBER_OF(CxRates24Legacy), {} },
    { WDI_PHY_TYPE_HRDSSS, RTL_NUMBER_OF(CxRates24Legacy), {} },
    { WDI_PHY_TYPE_ERP, RTL_NUMBER_OF(CxRates24Legacy), {} },
    { WDI_PHY_TYPE_OFDM, RTL_NUMBER_OF(CxRates5Legacy), {} },
    { WDI_PHY_TYPE_HT, RTL_NUMBER_OF(CxRatesHt), {} },
    { WDI_PHY_TYPE_VHT, RTL_NUMBER_OF(CxRatesVht), {} },
    { WDI_PHY_TYPE_HE, RTL_NUMBER_OF(CxRatesHe), {} },
    { WDI_PHY_TYPE_EHT, RTL_NUMBER_OF(CxRatesEht), {} },
};
#define CX_PHY_LEGACY 6u

static VOID CxQueueWork(WIFI_DEVICE *W);
static NTSTATUS CxCreateAdapter(WDFDEVICE Device, NETADAPTER_INIT *AdapterInit);
static NTSTATUS CxCreateWifiDirectDevice(WDFDEVICE Device, WIFIDIRECT_DEVICE_INIT *WifiDirectDeviceInit);
static VOID CxSendCommand(WDFDEVICE Device, WIFIREQUEST Request);

static const char CxFirmwareVersion[] = "Centauri N1 Alpha";

/*------------------------------------------------------------ capabilities */

static NTSTATUS CxSetDeviceCapabilities(WDFDEVICE Device) {
    const WIFI_DEVICE *W = WifiGetContext(Device);
    /* Pad behind the WiFiCx 1.0 struct with zeroes so newer WifiCx.sys builds
     * (e.g. 26100.4202) reading trailing 1.1/1.2 fields without a Size guard
     * never read uninitialized stack / security cookie / LR. */
    union {
        WIFI_DEVICE_CAPABILITIES Caps;
        UCHAR ZeroPad[sizeof(WIFI_DEVICE_CAPABILITIES) + 64];
    } storage;
    WIFI_DEVICE_CAPABILITIES &capabilities = storage.Caps;
    NTSTATUS status;
    RtlZeroMemory(&storage, sizeof(storage));
    WIFI_DEVICE_CAPABILITIES_INIT(&capabilities);
    capabilities.HardwareRadioState = TRUE;
    capabilities.SoftwareRadioState = TRUE;
    capabilities.ActionFramesSupported = FALSE;
    capabilities.NumRxStreams = 2;
    capabilities.NumTxStreams = 2;
    capabilities.MACAddressRandomization = FALSE;
    capabilities.SupportsNonWdiOidRequests = FALSE;
    capabilities.FastTransitionSupported = FALSE;
    capabilities.MU_MIMOSupported = FALSE;
    capabilities.BSSTransitionSupported = FALSE;
    capabilities.SAEAuthenticationSupported = FALSE;
    capabilities.MBOSupported = FALSE;
    capabilities.BeaconReportsImplemented = FALSE;
    /* The command 0 reply's version text when the radio already started. */
    static_assert(sizeof(capabilities.FirmwareVersion) >= sizeof(W->FirmwareVersion) &&
                  sizeof(W->FirmwareVersion) >= sizeof(CxFirmwareVersion), "firmware version fits");
    if (W->FirmwareVersion[0])
        RtlCopyMemory(capabilities.FirmwareVersion, W->FirmwareVersion, sizeof(W->FirmwareVersion));
    else
        RtlCopyMemory(capabilities.FirmwareVersion, CxFirmwareVersion, sizeof(CxFirmwareVersion));
    status = WifiDeviceSetDeviceCapabilities(Device, &capabilities);
    return status;
}

static NTSTATUS CxSetStationCapabilities(WDFDEVICE Device, BOOLEAN Enterprise) {
    /* Windows 11 26100.4202 WifiCx.sys passes a WiFiCx 1.0 (0x88-byte)
     * WIFI_STATION_CAPABILITIES pointer straight to its internal 1.2 handler,
     * which reads +0x88..+0xb8 (NumAkmsSupported, AkmsList, etc.) without
     * checking Size. Zero-pad the backing storage to 256 bytes so trailing
     * 1.2 fields always read as zero instead of stack cookie / return address. */
    union {
        WIFI_STATION_CAPABILITIES Caps;
        UCHAR ZeroPad[256];
    } storage;
    WIFI_STATION_CAPABILITIES &capabilities = storage.Caps;
    RtlZeroMemory(&storage, sizeof(storage));
    WIFI_STATION_CAPABILITIES_INIT(&capabilities);
    /* The firmware owns the medium; Windows' supplicant owns the RSNA 4-way
     * handshake (the connect is keyless) and hands the driver its keys through
     * WDI_SET_ADD_CIPHER_KEYS, so key tables and a privacy-exemption list for
     * EAPOL are advertised. Key install is AciSetMasterKey (0x30000): the
     * pairwise key that lands opens the port and authorizes the host. MFP stays
     * off until the BIP path is proven. */
    capabilities.ScanSSIDListSize = CEN_SCAN_SSID_MAX;
    capabilities.DesiredSSIDListSize = 1;
    capabilities.PrivacyExemptionListSize = 8;
    capabilities.KeyMappingTableSize = 8;
    capabilities.DefaultKeyTableSize = 4;
    capabilities.WEPKeyValueMaxLength = 0;
    capabilities.MaxNumPerSTA = 0;
    capabilities.SupportedQOSFlags = 0;
    capabilities.HostFIPSModeImplemented = 0;
    capabilities.MFPCapable = 0;
    capabilities.AutoPowerSaveMode = FALSE;
    capabilities.BSSListCachemanagement = FALSE;
    capabilities.ConnectBSSSelectionOverride = FALSE;
    capabilities.MaxNetworkOffloadListSize = 0;
    capabilities.HESSIDConnectionSupported = FALSE;
    capabilities.FTMAsInitiatorSupport = FALSE;
    capabilities.FTMNumberOfSupportedTargets = 0;
    capabilities.NumSupportedUnicastAlgorithms = RTL_NUMBER_OF(CxUnicastAlgorithms) - (Enterprise ? 0u : 1u);
    capabilities.UnicastAlgorithmsList = const_cast<PDOT11_AUTH_CIPHER_PAIR>(CxUnicastAlgorithms);
    capabilities.NumSupportedMulticastDataAlgorithms = RTL_NUMBER_OF(CxMulticastAlgorithms) - (Enterprise ? 0u : 1u);
    capabilities.MulticastDataAlgorithmsList = const_cast<PDOT11_AUTH_CIPHER_PAIR>(CxMulticastAlgorithms);
    capabilities.NumSupportedMulticastMgmtAlgorithms = 0;
    capabilities.MulticastMgmtAlgorithmsList = NULL;
    capabilities.NumSecondaryStaBandCombinations = 0;
    capabilities.SecondaryStaBandsCombinations = NULL;
    capabilities.MaxMultiLinkConnectionsSupported = 0;
    capabilities.MultiLinkConnectionsEnabled = FALSE;
    capabilities.MultiLinkAddressesList = NULL;
    return WifiDeviceSetStationCapabilities(Device, &capabilities);
}

static NTSTATUS CxSetBandCapabilities(WIFI_DEVICE *W, BOOLEAN Extended) {
    struct apple_wifi_reg_channel plan[APPLE_WIFI_MAX_SCAN_CHANNELS];
    const char *pinnedAlpha2 = (W->CountryValid && W->CountryPinned) ? reinterpret_cast<const char *>(W->Country) : NULL;
    size_t count = AppleWifiCountryBuildBandPlan(pinnedAlpha2, 1, plan, RTL_NUMBER_OF(plan));
    ULONG n24 = 0, n5 = 0;
    size_t i;
    WIFI_BAND_CAPABILITIES capabilities;

    for (i = 0; i < count; ++i) {
        if (plan[i].band == APPLE_WIFI_REG_BAND_24GHZ && n24 < RTL_NUMBER_OF(CxChannels24)) {
            CxChannels24[n24].ChannelNumber = plan[i].channel;
            CxChannels24[n24].ChannelCenterFrequency = plan[i].center_mhz;
            ++n24;
        } else if (plan[i].band == APPLE_WIFI_REG_BAND_5GHZ && n5 < RTL_NUMBER_OF(CxChannels5)) {
            CxChannels5[n5].ChannelNumber = plan[i].channel;
            CxChannels5[n5].ChannelCenterFrequency = plan[i].center_mhz;
            ++n5;
        }
    }
    CxBandInfo[0].NumValidChannelTypes = n24;
    CxBandInfo[1].NumValidChannelTypes = n5;
    CxBandInfoLegacy[0].NumValidChannelTypes = n24;
    CxBandInfoLegacy[1].NumValidChannelTypes = n5;

    RtlZeroMemory(&capabilities, sizeof(capabilities));
    capabilities.Size = sizeof(capabilities);
    capabilities.NumBands = RTL_NUMBER_OF(CxBandInfo);
    capabilities.BandInfoList = Extended ? CxBandInfo : CxBandInfoLegacy;
    return WifiDeviceSetBandCapabilities(W->Bus.Device, &capabilities);
}

static NTSTATUS CxSetPhyCapabilities(WDFDEVICE Device, BOOLEAN Extended) {
    WIFI_PHY_CAPABILITIES capabilities;
    ULONG i;
    /* The generator hands out arrays of rates per PHY; fill each PHY entry from
     * its own rate table so no data rate is repeated across PHY types. */
    static const PWDI_DATA_RATE_ENTRY rateTables[] = {
        CxRates24Legacy, CxRates24Legacy, CxRates24Legacy,
        CxRates5Legacy, CxRatesHt, CxRatesVht, CxRatesHe, CxRatesEht,
    };
    static const SIZE_T rateCounts[] = {
        RTL_NUMBER_OF(CxRates24Legacy), RTL_NUMBER_OF(CxRates24Legacy), RTL_NUMBER_OF(CxRates24Legacy),
        RTL_NUMBER_OF(CxRates5Legacy), RTL_NUMBER_OF(CxRatesHt), RTL_NUMBER_OF(CxRatesVht),
        RTL_NUMBER_OF(CxRatesHe), RTL_NUMBER_OF(CxRatesEht),
    };
    static_assert(RTL_NUMBER_OF(rateTables) == RTL_NUMBER_OF(CxPhyInfo), "rate table count");
    static_assert(RTL_NUMBER_OF(rateCounts) == RTL_NUMBER_OF(CxPhyInfo), "rate count table");
    for (i = 0; i < RTL_NUMBER_OF(CxPhyInfo); ++i) {
        RtlCopyMemory(CxPhyInfo[i].DataRateList, rateTables[i], rateCounts[i] * sizeof(WDI_DATA_RATE_ENTRY));
        CxPhyInfo[i].NumberDataRateEntries = rateCounts[i];
    }
    RtlZeroMemory(&capabilities, sizeof(capabilities));
    capabilities.Size = sizeof(capabilities);
    capabilities.NumPhyTypes = Extended ? RTL_NUMBER_OF(CxPhyInfo) : CX_PHY_LEGACY;
    capabilities.PhyInfoList = CxPhyInfo;
    return WifiDeviceSetPhyCapabilities(Device, &capabilities);
}

extern "C" NTSTATUS WifiCxSetCapabilities(WIFI_DEVICE *W) {
    WDFDEVICE device = W->Bus.Device;
    NTSTATUS status;
    if (!device) return STATUS_INVALID_DEVICE_STATE;
    if (W->Cx.CapabilitiesSet) return STATUS_SUCCESS;
    status = CxSetDeviceCapabilities(device);
    if (NT_SUCCESS(status)) status = CxSetStationCapabilities(device, W->Tune.Enterprise ? TRUE : FALSE);
    /* HE/EHT and 160 MHz first; if this WifiCx refuses them, the HT/VHT tables
     * earlier builds published, so a refusal cannot cost the adapter. */
    W->Cx.PhyExtended = FALSE;
    if (NT_SUCCESS(status) && W->Tune.PhyExtended &&
        NT_SUCCESS(CxSetBandCapabilities(W, TRUE)) && NT_SUCCESS(CxSetPhyCapabilities(device, TRUE))) {
        W->Cx.PhyExtended = TRUE;
    } else if (NT_SUCCESS(status)) {
        status = CxSetBandCapabilities(W, FALSE);
        if (NT_SUCCESS(status)) status = CxSetPhyCapabilities(device, FALSE);
    }
    if (NT_SUCCESS(status)) W->Cx.CapabilitiesSet = TRUE;
    return status;
}

/*--------------------------------------------------------------- indications */

static NTSTATUS CxPrepareIndication(WIFI_DEVICE *W, UCHAR *Message, ULONG Length, WDFMEMORY *Memory) {
    WDF_OBJECT_ATTRIBUTES attributes;
    PVOID buffer;
    NTSTATUS status;
    *Memory = NULL;
    if (!Message || !Length) {
        ++W->Cx.IndicationFailures;
        return STATUS_INVALID_PARAMETER;
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    /* Keep backing storage owned by WDF, as in the WiFiCx sample. A framework
     * reference may outlive our WdfObjectDelete; the generated TLV need not. */
    status = WdfMemoryCreate(&attributes, NonPagedPoolNx, 'xneC', Length, Memory, &buffer);
    if (!NT_SUCCESS(status)) {
        *Memory = NULL;
        ++W->Cx.IndicationFailures;
    } else
        RtlCopyMemory(buffer, Message, Length);
    return status;
}

static VOID CxSendIndication(WIFI_DEVICE *W, USHORT MessageId, UCHAR *Message, WDFMEMORY Memory) {
    if (InterlockedCompareExchange(&W->Stopping, 0, 0)) InterlockedIncrement(&W->LateIndications);
    /* While the station port's datapath is stopped (pause or teardown), only
     * task completions go to WiFiCx; unsolicited port indications are dropped. */
    if (WifiCxGuard(W, 0x58u | ((ULONG)MessageId << 8)) &&
        (MessageId == WDI_INDICATION_BSS_ENTRY_LIST || MessageId == WDI_INDICATION_LINK_STATE_CHANGE ||
         MessageId == WDI_INDICATION_ASSOCIATION_RESULT || MessageId == WDI_INDICATION_DISASSOCIATION ||
         MessageId == WDI_INDICATION_RADIO_STATUS)) {
        InterlockedIncrement(&W->Suppressed);
        WdfObjectDelete(Memory);
        WifiWdiFree(Message);
        return;
    }
    WifiDeviceReceiveIndication(W->Bus.Device, MessageId, Memory);
    WdfObjectDelete(Memory);
    WifiWdiFree(Message);
    ++W->Cx.Indications;
}

static VOID CxIndicate(WIFI_DEVICE *W, USHORT MessageId, UCHAR *Message, ULONG Length) {
    WDFMEMORY memory;
    if (NT_SUCCESS(CxPrepareIndication(W, Message, Length, &memory)))
        CxSendIndication(W, MessageId, Message, memory);
    else if (Message)
        WifiWdiFree(Message);
}

/*-------------------------------------------------------------------- scan */

static VOID CxRecordScanDiag(WIFI_DEVICE *W) {
    DECLARE_CONST_UNICODE_STRING(scanName, L"AppleCentauriWifiScanV1");
    WIFI_CX *cx = &W->Cx;
    ULONG record[10];
    record[0] = 0x31535743u; /* CWS1 */
    record[1] = cx->ScanAttempts;
    record[2] = cx->Scans;
    record[3] = (ULONG)cx->LastScanStatus;
    record[4] = cx->LastScanDiag.ModeWords;
    record[5] = cx->LastScanDiag.SsidWords;
    record[6] = cx->LastScanDiag.FlagsWords;
    record[7] = cx->LastScanDiag.MaximumScanTime;
    record[8] = cx->LastScanDiag.DwellWords;
    record[9] = (W->Scan.Count & 0xffffu) | ((ULONG)W->ScanState.Status << 16);
    WifiRecordValues(W->Bus.Device, &scanName, record, RTL_NUMBER_OF(record));
}

static VOID CxScanIndicate(WIFI_DEVICE *W) {
    WIFI_CX *cx = &W->Cx;
    CEN_SCAN_STATE *state = &W->ScanState;
    ULONG i;
    UCHAR *message;
    ULONG length;
    UCHAR *completion = NULL;
    ULONG completionLength = 0;
    WDFMEMORY completionMemory = NULL;
    NTSTATUS status;
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    if (!cx->ScanCompletePending) {
        WdfWaitLockRelease(W->Bus.Lock);
        return;
    }
    /* Reserve M4 before publishing any BSS. On temporary allocation failure,
     * the timer retries this pending result without repeating BSS indications.
     * ScanTransaction keeps the single scan state owned until M4 is sent. */
    status = WifiScanEncodeWindowsComplete(state, cx->PeerVersion, &completion, &completionLength);
    if (NT_SUCCESS(status))
        status = CxPrepareIndication(W, completion, completionLength, &completionMemory);
    if (!NT_SUCCESS(status)) {
        if (completion) WifiWdiFree(completion);
        WdfWaitLockRelease(W->Bus.Lock);
        return;
    }
    /* Claim delivery while dropping the lock around framework callbacks. */
    cx->ScanCompletePending = FALSE;
    for (i = 0; i < W->Scan.Count && i < CEN_BSS_LIMIT; ++i) {
        message = NULL;
        length = 0;
        if (NT_SUCCESS(WifiScanEncodeWindowsBss(&state->Entries[i], state->PortId, cx->ScanDeferred,
                                                cx->PeerVersion, &message, &length))) {
            WdfWaitLockRelease(W->Bus.Lock);
            CxIndicate(W, WDI_INDICATION_BSS_ENTRY_LIST, message, length);
            WdfWaitLockAcquire(W->Bus.Lock, NULL);
        }
    }
    /* The scan's final status and M1 identity are already owned by this M4. */
    WdfWaitLockRelease(W->Bus.Lock);
    CxSendIndication(W, WDI_INDICATION_SCAN_COMPLETE, completion, completionMemory);
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    BOOLEAN wasDeferred = cx->ScanDeferred;
    cx->ScanTransaction = 0;
    cx->ScanDeferred = FALSE;
    ++cx->Scans;
    /* If country is not explicitly pinned and the adapter is idle/disconnected
     * after a real over-the-air scan, adopt an 802.11d Country IE consensus
     * and refresh firmware's regulatory channel list (cmd 9 + cmd 19). */
    if (!wasDeferred && !W->CountryPinned && W->Ready && !W->Connected &&
        !cx->ConnectPending && !WifiScanActive(W) && CenHealthy(&W->Bus)) {
        char voted[2] = { 0, 0 };
        uint32_t minVotes = W->CountryValid ? 2u : 1u;
        if (AppleWifiCountryVotesResolve(&W->CountryVotes, minVotes, voted) &&
            (!W->CountryValid || voted[0] != (char)W->Country[0] || voted[1] != (char)W->Country[1])) {
            (VOID)WifiCountryApply(W, voted, APPLE_WIFI_COUNTRY_SRC_80211D);
        }
    }
    WdfWaitLockRelease(W->Bus.Lock);
    CxRecordScanDiag(W);
}

/*---------------------------------------------------------------- commands */

static UCHAR CxRssiQuality(CHAR Rssi) {
    return Rssi <= -100 ? 0 : Rssi >= -50 ? 100 : (UCHAR)(2 * ((LONG)Rssi + 100));
}

static VOID CxRecordWdiDiag(WIFI_DEVICE *W) {
    DECLARE_CONST_UNICODE_STRING(wdiName, L"AppleCentauriWifiWdiV1");
    ULONG record[6 + 2 * RTL_NUMBER_OF(W->Cx.History)];
    ULONG i;
    record[0] = 0x32565743u; /* CWV2 */
    record[1] = W->Cx.Commands;
    record[2] = W->Cx.Unsupported;
    record[3] = W->Cx.LastUnsupported;
    record[4] = (W->Cx.Indications & 0xffffu) | ((W->Cx.IndicationFailures & 0xffffu) << 16);
    record[5] = W->Cx.PeerVersion;
    for (i = 0; i < RTL_NUMBER_OF(W->Cx.History); ++i) {
        record[6 + 2 * i] = W->Cx.History[i].IdPort;
        record[6 + 2 * i + 1] = W->Cx.History[i].Status;
    }
    WifiRecordValues(W->Bus.Device, &wdiName, record, RTL_NUMBER_OF(record));
}

static VOID CxDrainScan(WIFI_DEVICE *W) {
    UINT64 deadline;
    if (!WifiScanActive(W)) return;
    WifiScanCancel(W);
    deadline = CenNow() + 2000;
    while (WifiScanActive(W) && CenHealthy(&W->Bus) && CenNow() < deadline) {
        if (!NT_SUCCESS(WifiPoll(W))) break;
        if (WifiScanStep(W) != STATUS_PENDING) break;
        CenDelay(1);
    }
    if (W->Cx.ScanTask && !WifiScanActive(W)) {
        W->Cx.ScanTask = FALSE;
        W->Cx.ScanCompletePending = TRUE;
    }
}

/* Bus.Lock held. While associated with data moving (WIFI_BUSY_FRAMES in a
 * 500 ms window within the last WifiBusyScanDeferMs), a manual or background
 * scan would take the radio off channel for about two seconds (38 channels,
 * three chunks) and stall TCP; answer it from the last scan's results instead,
 * indicated as cached. Roam, connect and other targeted triggers always scan,
 * as does the first scan of a session (nothing cached) and any scan on a
 * quiet link. */
static BOOLEAN CxScanDeferred(WIFI_DEVICE *W, const UCHAR *Buffer, UINT Length) {
    WDI_MESSAGE_HEADER header;
    ULONG trigger = (W->Cx.LastScanDiag.ModeWords >> 16) & 0xffu;
    UINT64 now = CenNow(), last = W->BusyTime;
    if (!W->Tune.BusyScanDeferMs || !W->Cx.Associated || !W->Connected || W->Port != CenPortOpen ||
        !W->Scan.Count || W->ScanState.Phase != CenScanDone || !last || now < last ||
        now - last >= W->Tune.BusyScanDeferMs ||
        (trigger && trigger != WDI_SCAN_TRIGGER_MANUAL && trigger != WDI_SCAN_TRIGGER_BACKGROUND) ||
        !Buffer || Length < sizeof(header) ||
        (W->Cx.LastScanDiag.SsidWords >> 16)) /* a named scan wants an answer the cache may lack */
        return FALSE;
    RtlCopyMemory(&header, Buffer, sizeof(header));
    if (header.Reserved || !header.TransactionId || header.PortId == WDI_PORT_ID_ADAPTER) return FALSE;
    WifiScanBindWindows(W, header.PortId, header.TransactionId);
    W->ScanState.Status = STATUS_SUCCESS;
    W->Cx.ScanDeferred = TRUE;
    ++W->Cx.BusyScansDeferred;
    return TRUE;
}

static NTSTATUS CxScan(WIFI_DEVICE *W, UCHAR *Buffer, UINT Length) {
    NTSTATUS status;
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    if (!W->Cx.RadioOn)
        status = STATUS_INVALID_DEVICE_STATE;
    else if (W->Cx.ScanTransaction || W->Cx.ScanTask || W->Cx.ScanCompletePending || W->Cx.ConnectPending)
        status = STATUS_DEVICE_BUSY;
    else if (CxScanDeferred(W, Buffer, Length)) {
        /* The scan "completes" at the next tick, after M3, from the cache. */
        W->Cx.ScanPort = W->ScanState.PortId;
        W->Cx.ScanTransaction = W->ScanState.TransactionId;
        status = STATUS_PENDING;
    } else {
        status = WifiScanBeginWindows(W, Buffer, Length, W->Cx.PeerVersion);
        if (status == STATUS_PENDING) {
            W->Cx.ScanPort = W->ScanState.PortId;
            W->Cx.ScanTransaction = W->ScanState.TransactionId;
        }
    }
    WdfWaitLockRelease(W->Bus.Lock);
    return status;
}

static NTSTATUS CxSetRadio(WIFI_DEVICE *W, UCHAR *Buffer, UINT Length) {
    BOOLEAN on = FALSE;
    NTSTATUS status = WifiWdiParseRadioState(Buffer, Length, W->Cx.PeerVersion, &on);
    if (!NT_SUCCESS(status)) return status;
    /* A radio-off request must not leave the firmware associated; radio-on is
     * only a state flag because the platform start already enabled the radio. */
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    if (!on) {
        W->Cx.ConnectAbort = TRUE;
        CxDrainScan(W);
        if (W->Connected || W->UsedSession) status = WifiDisconnect(W);
        WifiPortClose(W);
        W->Cx.Associated = FALSE;
        W->Cx.DisconnectNotify = FALSE;
        RtlZeroMemory(W->Cx.Bssid, sizeof(W->Cx.Bssid));
    }
    if (NT_SUCCESS(status)) W->Cx.RadioOn = on;
    WdfWaitLockRelease(W->Bus.Lock);
    return status;
}

static NTSTATUS CxDisconnect(WIFI_DEVICE *W, BOOLEAN *WasAssociated, UCHAR Peer[6]) {
    NTSTATUS status = STATUS_SUCCESS;
    *WasAssociated = FALSE;
    RtlZeroMemory(Peer, 6);
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    W->Cx.ConnectAbort = TRUE;
    CxDrainScan(W);
    if (W->Cx.Associated) {
        *WasAssociated = TRUE;
        RtlCopyMemory(Peer, W->Cx.Bssid, 6);
    }
    if (W->Connected || W->UsedSession) status = WifiDisconnect(W);
    W->Cx.Associated = FALSE;
    W->Cx.DisconnectNotify = FALSE;
    RtlZeroMemory(W->Cx.Bssid, sizeof(W->Cx.Bssid));
    WdfWaitLockRelease(W->Bus.Lock);
    return status;
}

static NTSTATUS CxReset(WIFI_DEVICE *W) {
    NTSTATUS status = STATUS_SUCCESS;
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    W->Cx.ConnectAbort = TRUE;
    CxDrainScan(W);
    if (W->Connected || W->UsedSession) status = WifiDisconnect(W);
    W->Cx.Associated = FALSE;
    W->Cx.DisconnectNotify = FALSE;
    RtlZeroMemory(W->Cx.Bssid, sizeof(W->Cx.Bssid));
    WdfWaitLockRelease(W->Bus.Lock);
    if (!NT_SUCCESS(status) && status != STATUS_DEVICE_NOT_READY) return status;
    return STATUS_SUCCESS;
}

static NTSTATUS CxConnectBegin(WIFI_DEVICE *W, const WDI_MESSAGE_HEADER *Header, UCHAR *Buffer, UINT Length) {
    CEN_WDI_CONNECT req;
    UCHAR *complete = NULL;
    ULONG completeLen = 0;
    WDFMEMORY completeMem = NULL;
    NTSTATUS status = WifiWdiParseConnect(Buffer, Length, W->Cx.PeerVersion, &req);
    if (!NT_SUCCESS(status)) return status;
    status = WifiWdiEncodeCompletion(WDI_INDICATION_CONNECT_COMPLETE, Header->PortId, Header->TransactionId,
                                     NDIS_STATUS_SUCCESS, W->Cx.PeerVersion, &complete, &completeLen);
    if (NT_SUCCESS(status))
        status = CxPrepareIndication(W, complete, completeLen, &completeMem);
    if (!NT_SUCCESS(status)) {
        if (complete) WifiWdiFree(complete);
        return status;
    }
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    if (!W->Cx.RadioOn || !W->Ready || W->Stopping || !CenHealthy(&W->Bus))
        status = STATUS_INVALID_DEVICE_STATE;
    else if (W->Cx.ConnectPending)
        status = STATUS_DEVICE_BUSY;
    else {
        W->Cx.ConnectPort = Header->PortId;
        W->Cx.ConnectTransaction = Header->TransactionId;
        W->Cx.ConnectReq = req;
        W->Cx.ConnectComplete = complete;
        W->Cx.ConnectCompleteMemory = completeMem;
        W->Cx.ConnectAbort = FALSE;
        InterlockedExchange(&W->JoinCancel, 0);
        W->Cx.ConnectPending = TRUE;
        status = STATUS_PENDING;
    }
    WdfWaitLockRelease(W->Bus.Lock);
    if (status != STATUS_PENDING) {
        WdfObjectDelete(completeMem);
        WifiWdiFree(complete);
    }
    return status;
}

/* A BSS the keyless join can use with this AKM (CEN_JOIN_AKM_*). */
static BOOLEAN CxBssUsable(const WIFI_DEVICE *W, const CEN_WIFI_BSS *B, UCHAR Akm) {
    if (B->Band > 1) return FALSE;
    if (Akm == CEN_JOIN_AKM_OPEN) return (B->Flags & CEN_BSS_OPEN) != 0;
    return Akm == CEN_JOIN_AKM_8021X ? (W->Tune.Enterprise && (B->Flags & CEN_BSS_AKM_8021X)) : B->Wpa2Ccmp;
}
/* Connect preference: signal, with a usable 5 GHz radio worth 20 dB because its
 * rate at -72 dBm still beats 2.4 GHz at any signal. Below that the bonus is
 * gone, so a distant 5 GHz AP no longer wins over a near 2.4 GHz one. */
static LONG CxBssScore(const CEN_WIFI_BSS *B) {
    return (LONG)B->Rssi + (B->Band && B->Rssi >= -72 ? 20 : 0);
}
#define CX_SCORE_UNKNOWN (-1000)
static LONG CxKnownScore(const WIFI_DEVICE *W, const UCHAR Bssid[6], const CEN_WDI_CONNECT *R, UCHAR Akm) {
    for (ULONG i = 0; i < W->KnownCount && i < CEN_BSS_LIMIT; ++i) {
        const CEN_WIFI_BSS *b = &W->Known[i];
        if (RtlCompareMemory(b->Bssid, Bssid, 6) == 6 && b->SsidLength == R->SsidLength &&
            RtlCompareMemory(b->Ssid, R->Ssid, R->SsidLength) == R->SsidLength && CxBssUsable(W, b, Akm))
            return CxBssScore(b);
    }
    return CX_SCORE_UNKNOWN;
}
/* Orders Windows' candidates best first and adds the best BSS of the same
 * network that Windows did not list when it beats every listed one (Windows
 * often names a single BSSID, and not the closest). Every candidate is tried
 * in turn, so one AP that does not answer cannot starve the rest. A roam
 * request keeps Windows' own choice of targets. Bus.Lock held. */
static VOID CxRankCandidates(const WIFI_DEVICE *W, CEN_WDI_CONNECT *R, UCHAR Akm) {
    LONG score[CEN_WDI_CONNECT_BSS_LIMIT], bestScore = CX_SCORE_UNKNOWN;
    const CEN_WIFI_BSS *best = NULL;
    ULONG i, j;
    for (i = 0; i < R->BssCount; ++i) score[i] = CxKnownScore(W, R->Bss[i].Bssid, R, Akm);
    for (i = 0; i < W->KnownCount && i < CEN_BSS_LIMIT; ++i) {
        const CEN_WIFI_BSS *b = &W->Known[i];
        BOOLEAN listed = FALSE;
        if (!CxBssUsable(W, b, Akm) || (b->RsnCapabilities & 0x40u) || b->SsidLength != R->SsidLength ||
            RtlCompareMemory(b->Ssid, R->Ssid, R->SsidLength) != R->SsidLength || CxBssScore(b) <= bestScore)
            continue;
        for (j = 0; j < R->BssCount; ++j)
            if (RtlCompareMemory(R->Bss[j].Bssid, b->Bssid, 6) == 6) listed = TRUE;
        if (!listed) { best = b; bestScore = CxBssScore(b); }
    }
    for (i = 0; best && i < R->BssCount; ++i)
        if (score[i] >= bestScore || (R->Roam && score[i] != CX_SCORE_UNKNOWN)) best = NULL;
    if (best) {
        i = R->BssCount < CEN_WDI_CONNECT_BSS_LIMIT ? R->BssCount++ : CEN_WDI_CONNECT_BSS_LIMIT - 1;
        RtlCopyMemory(R->Bss[i].Bssid, best->Bssid, 6);
        R->Bss[i].Channel = best->Channel; R->Bss[i].Band = best->Band;
        score[i] = bestScore;
    }
    for (i = 1; i < R->BssCount; ++i) { /* stable insertion sort, best first */
        auto entry = R->Bss[i];
        LONG value = score[i];
        for (j = i; j > 0 && score[j - 1] < value; --j) { R->Bss[j] = R->Bss[j - 1]; score[j] = score[j - 1]; }
        R->Bss[j] = entry; score[j] = value;
    }
}
/* The active PHY indicated in the association result: the highest the BSS
 * advertises, limited to what WiFiCx accepted in the capabilities. */
static ULONG CxBssPhy(const WIFI_DEVICE *W, const CEN_WIFI_BSS *B) {
    if (W->Cx.PhyExtended && (B->Flags & CEN_BSS_PHY_EHT)) return WDI_PHY_TYPE_EHT;
    if (W->Cx.PhyExtended && (B->Flags & CEN_BSS_PHY_HE)) return WDI_PHY_TYPE_HE;
    if (B->Band && (B->Flags & CEN_BSS_PHY_VHT)) return WDI_PHY_TYPE_VHT;
    if (B->Flags & CEN_BSS_PHY_HT) return WDI_PHY_TYPE_HT;
    return 0;
}

static const CEN_WIFI_BSS *CxLookupBss(WIFI_DEVICE *W, const UCHAR Bssid[6], const UCHAR *Ssid,
                                       UCHAR SsidLength, UCHAR **FrameOut, ULONG *FrameLenOut,
                                       BOOLEAN *ProbeOut, UCHAR Akm) {
    ULONG i;
    for (i = 0; i < W->Scan.Count && i < CEN_BSS_LIMIT; ++i) {
        const CEN_WIFI_BSS *b = &W->Scan.Entries[i];
        if (RtlCompareMemory(b->Bssid, Bssid, 6) == 6 && b->SsidLength == SsidLength &&
            RtlCompareMemory(b->Ssid, Ssid, SsidLength) == SsidLength && CxBssUsable(W, b, Akm)) {
            const CEN_SCAN_BSS *sb = &W->ScanState.Entries[i];
            if (sb->FrameLength >= 36 && sb->FrameLength <= CEN_SCAN_FRAME_MAX) {
                UCHAR *copy = static_cast<UCHAR *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sb->FrameLength, 'fneC'));
                if (copy) {
                    RtlCopyMemory(copy, sb->Frame, sb->FrameLength);
                    *FrameOut = copy;
                    *FrameLenOut = sb->FrameLength;
                    *ProbeOut = sb->ProbeResponse;
                }
            }
            return b;
        }
    }
    for (i = 0; i < W->KnownCount && i < CEN_BSS_LIMIT; ++i) {
        const CEN_WIFI_BSS *b = &W->Known[i];
        if (RtlCompareMemory(b->Bssid, Bssid, 6) == 6 && b->SsidLength == SsidLength &&
            RtlCompareMemory(b->Ssid, Ssid, SsidLength) == SsidLength && CxBssUsable(W, b, Akm))
            return b;
    }
    return NULL;
}

/* Association request frame body for the association result (no 802.11 MAC
 * header): capability, listen interval, SSID element, RSN element. The
 * firmware does not report the frame it sent, so everything except the RSN
 * element is SYNTHESIZED: capability ESS | Privacy (0x0011) and listen
 * interval 1 (the value WDI_GET_AUTO_POWER_SAVE reports). The RSN element body
 * is exactly the TLV 48 body WifiConnect sent (W->JoinRsn), which is what the
 * supplicant must echo in message 2. An open join has neither the Privacy bit
 * nor an RSN element. Bus.Lock held. Returns the length, 0 if a protected join
 * recorded no RSN body. */
#define CX_ASSOC_REQUEST_MAX (4u + 2u + 32u + 2u + CEN_WIFI_RSN_MAX)
static ULONG CxAssociationRequest(WIFI_DEVICE *W, const CEN_WIFI_JOIN *Join, UCHAR *Out) {
    ULONG n = 0;
    const BOOLEAN open = Join->Akm == CEN_JOIN_AKM_OPEN;
    if ((!open && !W->JoinRsnLength) || W->JoinRsnLength > CEN_WIFI_RSN_MAX || !Join->SsidLength || Join->SsidLength > 32)
        return 0;
    Out[n++] = open ? 0x01 : 0x11; Out[n++] = 0x00;   /* capability: ESS, Privacy */
    Out[n++] = 0x01; Out[n++] = 0x00;                 /* listen interval */
    Out[n++] = 0; Out[n++] = Join->SsidLength;        /* SSID element */
    RtlCopyMemory(Out + n, Join->Ssid, Join->SsidLength); n += Join->SsidLength;
    if (open) return n;
    Out[n++] = 48; Out[n++] = (UCHAR)W->JoinRsnLength; /* RSN element */
    RtlCopyMemory(Out + n, W->JoinRsn, W->JoinRsnLength); n += W->JoinRsnLength;
    return n;
}

static ULONG CxAuthAlgorithm(UCHAR Akm) {
    return Akm == CEN_JOIN_AKM_OPEN ? WDI_AUTH_ALGO_80211_OPEN
           : Akm == CEN_JOIN_AKM_8021X ? WDI_AUTH_ALGO_RSNA : WDI_AUTH_ALGO_RSNA_PSK;
}

static BOOLEAN CxConnectRun(WIFI_DEVICE *W) {
    DECLARE_CONST_UNICODE_STRING(connectName, L"AppleCentauriWifiConnectV2");
    WIFI_CX *cx = &W->Cx;
    CEN_WDI_CONNECT req;
    CEN_WIFI_JOIN join;
    CEN_WIFI_BSS chosenBss;
    USHORT portId = 0;
    UCHAR *completeMsg = NULL;
    WDFMEMORY completeMem = NULL;
    UCHAR *frameCopy = NULL;
    ULONG frameLen = 0;
    UCHAR assocRequest[CX_ASSOC_REQUEST_MAX];
    ULONG assocRequestLength = 0;
    BOOLEAN probeResp = FALSE, attempted = FALSE;
    ULONG connectRecord[WIFI_CONNECT_RECORD], connectCount = 0;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    ULONG i;
    UCHAR akm = CEN_JOIN_AKM_PSK;
    RtlZeroMemory(&chosenBss, sizeof(chosenBss));
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    if (!cx->ConnectPending) {
        WdfWaitLockRelease(W->Bus.Lock);
        return FALSE;
    }
    req = cx->ConnectReq;
    portId = cx->ConnectPort;
    /* WPA2-Personal when offered, else WPA2-Enterprise (WifiEnterprise). */
    if (!req.RsnaPsk && req.Rsna && W->Tune.Enterprise) akm = CEN_JOIN_AKM_8021X;
    /* Open only when Windows offered nothing else for this network. */
    else if (!req.RsnaPsk && !req.Rsna && req.Open) akm = CEN_JOIN_AKM_OPEN;
    completeMsg = cx->ConnectComplete;
    completeMem = cx->ConnectCompleteMemory;
    cx->ConnectComplete = NULL;
    cx->ConnectCompleteMemory = NULL;
    CxDrainScan(W);
    if (cx->ConnectAbort || W->Stopping) {
        status = STATUS_CANCELLED;
    } else if (!cx->RadioOn || !W->Ready || !CenHealthy(&W->Bus)) {
        status = STATUS_INVALID_DEVICE_STATE;
    } else if (!req.SsidLength ||
               (akm != CEN_JOIN_AKM_OPEN && (!(req.RsnaPsk || akm == CEN_JOIN_AKM_8021X) || !req.Ccmp))) {
        status = STATUS_NOT_SUPPORTED;
    } else {
        /* Keyless join: no key lookup. Windows' supplicant runs the handshake
         * after the association result below reports the port unauthorized.
         * Accept req.MfpEnabled for WPA2/WPA3 transition APs (MFPC=1, MFPR=0)
         * and associate with MFPC=0/pmf=0; reject only APs requiring MFP
         * (RsnCapabilities bit 6 = MFPR). */
        if (W->Connected || W->UsedSession) {
            (void)WifiDisconnect(W);
            cx->Associated = FALSE;
            RtlZeroMemory(cx->Bssid, sizeof(cx->Bssid));
        }
        CxRankCandidates(W, &req, akm);
        status = STATUS_NOT_FOUND;
        for (i = 0; i < req.BssCount; ++i) {
            if (cx->ConnectAbort || W->Stopping) { status = STATUS_CANCELLED; break; }
            if (frameCopy) { ExFreePoolWithTag(frameCopy, 'fneC'); frameCopy = NULL; frameLen = 0; probeResp = FALSE; }
            const CEN_WIFI_BSS *bss = CxLookupBss(W, req.Bss[i].Bssid, req.Ssid, req.SsidLength,
                                                  &frameCopy, &frameLen, &probeResp, akm);
            if (!bss) continue;
            if (bss->RsnCapabilities & 0x40u) {
                status = STATUS_NOT_SUPPORTED;
                continue;
            }
            chosenBss = *bss;
            attempted = TRUE;
            RtlZeroMemory(&join, sizeof(join));
            RtlCopyMemory(join.Bssid, chosenBss.Bssid, 6);
            join.SsidLength = req.SsidLength;
            join.Akm = akm;
            RtlCopyMemory(join.Ssid, req.Ssid, req.SsidLength);
            status = WifiConnect(W, &join);
            /* No handshake follows an open join, so its port opens here; the
             * received frames stay held until Windows has the result below. */
            if (NT_SUCCESS(status) && akm == CEN_JOIN_AKM_OPEN) {
                status = WifiPortOpen(W);
                if (!NT_SUCCESS(status)) (void)WifiDisconnect(W);
            }
            /* Only the last attempt's record survives (one registry value). */
            connectCount = WifiConnectSnapshot(W, connectRecord);
            if (NT_SUCCESS(status)) {
                cx->Associated = TRUE;
                cx->AssociatedPort = portId;
                cx->IndicatedTxKbps = cx->IndicatedRxKbps = cx->IndicatedBandwidth = 0;
                cx->DisconnectNotify = FALSE;
                RtlCopyMemory(cx->Bssid, chosenBss.Bssid, 6);
                cx->Band = chosenBss.Band;
                cx->Channel = chosenBss.Channel;
                cx->Rssi = chosenBss.Rssi;
                assocRequestLength = CxAssociationRequest(W, &join, assocRequest);
                ++cx->Connects;
                break;
            }
            if (W->Bus.Faulted || cx->ConnectAbort || W->Stopping) break;
        }
    }
    if (!NT_SUCCESS(status)) {
        if (cx->ConnectAbort || W->Stopping) status = STATUS_CANCELLED;
        ++cx->ConnectFailures;
    }
    if (!connectCount) {
        RtlZeroMemory(connectRecord, sizeof(connectRecord));
        connectRecord[0] = 0x31435743u; /* CWC1 (pre-connect diagnostic) */
        connectRecord[1] = (ULONG)status;
        connectRecord[2] = (ULONG)req.SsidLength | ((ULONG)req.RsnaPsk << 8) |
                           ((ULONG)req.Ccmp << 16) | ((ULONG)req.MfpEnabled << 24);
        connectRecord[3] = req.BssCount | ((W->Scan.Count & 0xffu) << 16) | ((W->KnownCount & 0xffu) << 24);
        connectRecord[4] = (ULONG)cx->RadioOn | ((ULONG)W->Ready << 8) |
                           ((ULONG)W->Bus.Faulted << 16) | ((ULONG)cx->ConnectAbort << 24);
        connectCount = WIFI_CONNECT_RECORD;
    }
    cx->LastConnectStatus = status;
    cx->ConnectPending = FALSE;
    cx->ConnectTransaction = 0;
    cx->ConnectAbort = FALSE;
    WdfWaitLockRelease(W->Bus.Lock);

    if (connectCount)
        WifiRecordValues(W->Bus.Device, &connectName, connectRecord, connectCount);
    if (NT_SUCCESS(status)) {
        CEN_WDI_ASSOCIATION assoc;
        CEN_WDI_LINK_STATE link;
        UCHAR *msg = NULL;
        ULONG len = 0;
        RtlZeroMemory(&assoc, sizeof(assoc));
        RtlCopyMemory(assoc.Bssid, chosenBss.Bssid, 6);
        assoc.Band = chosenBss.Band;
        assoc.Success = TRUE;
        /* Associated, unauthorized: Windows starts its 4-way handshake. The
         * gate is already EapolOnly (set in the drain at association). */
        assoc.PortAuthorized = akm == CEN_JOIN_AKM_OPEN;
        assoc.Pmf = FALSE;
        assoc.ProbeResponse = probeResp;
        assoc.AuthAlgorithm = CxAuthAlgorithm(akm);
        assoc.Phy = CxBssPhy(W, &chosenBss);
        cx->AuthAlgorithm = assoc.AuthAlgorithm;
        cx->ActivePhy = assoc.Phy;
        assoc.Status = WDI_ASSOC_STATUS_SUCCESS;
        assoc.StatusCode = 0;
        assoc.Frame = frameCopy;
        assoc.FrameLength = frameLen;
        assoc.Request = assocRequestLength ? assocRequest : NULL;
        assoc.RequestLength = assocRequestLength;
        if (NT_SUCCESS(WifiWdiEncodeAssociation(&assoc, portId, cx->PeerVersion, &msg, &len)))
            CxIndicate(W, WDI_INDICATION_ASSOCIATION_RESULT, msg, len);
        msg = NULL; len = 0;
        RtlZeroMemory(&link, sizeof(link));
        RtlCopyMemory(link.LocalAddress, W->Address, 6);
        RtlCopyMemory(link.Peer, chosenBss.Bssid, 6);
        link.Channel = chosenBss.Channel;
        link.Band = chosenBss.Band;
        link.Rssi = chosenBss.Rssi;
        link.Quality = CxRssiQuality(chosenBss.Rssi);
        link.TxKbps = chosenBss.Band ? 866700u : 144400u;
        link.RxKbps = chosenBss.Band ? 866700u : 144400u;
        link.BandwidthMhz = chosenBss.Band ? 80u : 20u;
        link.TxMcs = chosenBss.Band ? 9u : 7u;
        link.RxMcs = chosenBss.Band ? 9u : 7u;
        if (NT_SUCCESS(WifiWdiEncodeLinkState(&link, portId, cx->PeerVersion, &msg, &len)))
            CxIndicate(W, WDI_INDICATION_LINK_STATE_CHANGE, msg, len);
    } else if (attempted || req.BssCount) {
        CEN_WDI_ASSOCIATION assoc;
        UCHAR *msg = NULL;
        ULONG len = 0;
        RtlZeroMemory(&assoc, sizeof(assoc));
        RtlCopyMemory(assoc.Bssid, attempted ? chosenBss.Bssid : req.Bss[0].Bssid, 6);
        assoc.Band = attempted ? chosenBss.Band : (req.Bss[0].Band <= 1 ? req.Bss[0].Band : 0);
        assoc.Success = FALSE;
        assoc.PortAuthorized = FALSE;
        assoc.Pmf = FALSE;
        assoc.AuthAlgorithm = CxAuthAlgorithm(akm);
        assoc.Status = status == STATUS_CANCELLED ? WDI_ASSOC_STATUS_ABORTED : WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED;
        assoc.StatusCode = 1;
        if (NT_SUCCESS(WifiWdiEncodeAssociation(&assoc, portId, cx->PeerVersion, &msg, &len)))
            CxIndicate(W, WDI_INDICATION_ASSOCIATION_RESULT, msg, len);
    }
    if (frameCopy)
        ExFreePoolWithTag(frameCopy, 'fneC');
    if (completeMem) {
        WDI_MESSAGE_HEADER *m4 = static_cast<WDI_MESSAGE_HEADER *>(WdfMemoryGetBuffer(completeMem, NULL));
        m4->Status = NT_SUCCESS(status)         ? NDIS_STATUS_SUCCESS
                   : status == STATUS_CANCELLED ? NDIS_STATUS_REQUEST_ABORTED
                                                : NDIS_STATUS_FAILURE;
        CxSendIndication(W, WDI_INDICATION_CONNECT_COMPLETE, completeMsg, completeMem);
    }
    /* Windows now has the association result and connect completion: let any
     * EAPOL already queued (message 1) reach it. */
    if (NT_SUCCESS(status))
        WifiRxRelease(W);
    else if (W->PortDirty)
        WifiPortRecord(W);
    CxRecordWdiDiag(W);
    return TRUE;
}

static VOID CxDisassocIndicate(WIFI_DEVICE *W) {
    UCHAR peer[6];
    USHORT portId = 0;
    BOOLEAN notify = FALSE;
    UCHAR *msg = NULL;
    ULONG len = 0, reason = WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED;
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    if (W->Cx.DisconnectNotify) {
        /* WDI has no field for the 802.11 reason, only these classes: the
         * firmware gave up on the AP, the AP dropped this station (4 idle,
         * 5 full, 8 leaving), or it deauthenticated it. */
        if (W->DisconnectLocal)
            reason = WDI_ASSOC_STATUS_DISASSOCIATE_UNABLE_TO_MAINTAIN;
        else if (W->DisconnectReason == 4 || W->DisconnectReason == 5 || W->DisconnectReason == 8)
            reason = WDI_ASSOC_STATUS_PEER_DISASSOCIATED;
        W->Cx.DisconnectNotify = FALSE;
        RtlCopyMemory(peer, W->Cx.DisconnectBssid, 6);
        portId = W->Cx.DisconnectPort;
        notify = TRUE;
    }
    WdfWaitLockRelease(W->Bus.Lock);
    if (notify && NT_SUCCESS(WifiWdiEncodeDisassociation(peer, reason,
                                                         portId, W->Cx.PeerVersion, &msg, &len)))
        CxIndicate(W, WDI_INDICATION_DISASSOCIATION, msg, len);
}

static NTSTATUS CxGetStatistics(WIFI_DEVICE *W, UCHAR *Buffer, UINT OutLength, UINT *Written) {
    CEN_WDI_STATISTICS statistics;
    UCHAR *message = NULL;
    ULONG length = 0;
    NTSTATUS status;
    RtlZeroMemory(&statistics, sizeof(statistics));
    RtlCopyMemory(statistics.Peer, W->Cx.Bssid, sizeof(statistics.Peer));
    statistics.TxFrames = W->TxCompleted;
    statistics.RxFrames = W->RxDelivered;
    statistics.TxFailed = W->TxFailed;
    statistics.Phy = W->Cx.ActivePhy;
    status = WifiWdiEncodeStatistics(&statistics, W->Cx.PeerVersion, &message, &length);
    if (!NT_SUCCESS(status)) return status;
    if (length > OutLength) {
        *Written = length;
        WifiWdiFree(message);
        return STATUS_BUFFER_OVERFLOW;
    }
    RtlCopyMemory(Buffer, message, length);
    *Written = length;
    WifiWdiFree(message);
    return STATUS_SUCCESS;
}

static NTSTATUS CxGetAutoPowerSave(WIFI_DEVICE *W, UCHAR *Buffer, UINT OutLength, UINT *Written) {
    UCHAR *message = NULL;
    ULONG length = 0;
    NTSTATUS status = WifiWdiEncodeAutoPowerSave(W->Cx.PeerVersion, &message, &length);
    if (!NT_SUCCESS(status)) return status;
    if (length > OutLength) {
        *Written = length;
        WifiWdiFree(message);
        return STATUS_BUFFER_OVERFLOW;
    }
    RtlCopyMemory(Buffer, message, length);
    *Written = length;
    WifiWdiFree(message);
    return STATUS_SUCCESS;
}

/*------------------------------------------------------------ key messages */

/* WDI_SET_ADD_CIPHER_KEYS. Accepted only while associated and for the
 * associated port; each key must be CCMP with 16 bytes of key data, a pairwise
 * key must name the associated BSSID and a group key must use index 1-3.
 * Other ciphers are not supported; anything else is an invalid parameter.
 * Each valid key goes to firmware as AciSetMasterKey (0x30000); once this
 * association's pairwise key has landed the port is opened and the host
 * authorized, which is what lets the data rings carry anything but EAPOL. A
 * group key alone never opens it. Key bytes exist only in this frame, in the
 * radio's message buffer and in that command's DMA slot, all scrubbed before
 * returning. */
static NTSTATUS CxAddCipherKeys(WIFI_DEVICE *W, const WDI_MESSAGE_HEADER *Header, UCHAR *Buffer, UINT Length) {
    CEN_WDI_KEY_DESC keys[CEN_WDI_KEY_LIMIT];
    ULONG count = 0, described, i;
    NTSTATUS status = WifiWdiInspectAddCipherKeys(Buffer, Length, W->Cx.PeerVersion, keys, RTL_NUMBER_OF(keys), &count);
    WIFI_PORT_DIAG *g = &W->Gate;
    described = count < RTL_NUMBER_OF(keys) ? count : RTL_NUMBER_OF(keys);
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    if (!g->KeyMessages++ && g->AssocTime) g->FirstKeyTime = CenNow();
    g->KeysSeen += count;
    if (described) {
        const CEN_WDI_KEY_DESC *k = &keys[described - 1];
        g->KeyCipher = k->Cipher; g->KeyType = k->Type; g->KeyIndex = k->Index; g->KeyLength = k->Length;
    }
    if (NT_SUCCESS(status)) {
        if (!W->Cx.Associated || W->Port == CenPortClosed)
            status = STATUS_INVALID_DEVICE_STATE;
        else if (Header->PortId != W->Cx.AssociatedPort)
            status = STATUS_INVALID_PARAMETER;
    }
    for (i = 0; NT_SUCCESS(status) && i < described; ++i) {
        const CEN_WDI_KEY_DESC *k = &keys[i];
        if (k->Cipher == WDI_CIPHER_ALGO_BIP || k->Cipher == WDI_CIPHER_ALGO_BIP_GMAC_256)
            continue; /* IGTK (PMF broadcast management) accepted as no-op */
        if (!k->Ccmp)
            status = STATUS_NOT_SUPPORTED;
        else if (k->Length != 16)
            status = STATUS_INVALID_PARAMETER;
        else if (k->Pairwise)
            status = k->PeerPresent && RtlCompareMemory(k->Peer, W->Cx.Bssid, 6) == 6 ? STATUS_SUCCESS
                                                                                       : STATUS_INVALID_PARAMETER;
        else if (k->Group)
            status = k->Index >= 1 && k->Index <= 3 ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
        else
            status = STATUS_INVALID_PARAMETER;
    }
    for (i = 0; NT_SUCCESS(status) && i < described; ++i) {
        if (keys[i].Cipher == WDI_CIPHER_ALGO_BIP || keys[i].Cipher == WDI_CIPHER_ALGO_BIP_GMAC_256)
            continue;
        status = WifiKeyInstall(W, &keys[i]);
    }
    /* Only a message that described at least one key, with this association's
     * pairwise key now in firmware, may open the port. A message that parsed to
     * zero keys, or one that installed only a group key, must not open the
     * controlled port: that would let unicast data flow with no pairwise key
     * installed. (A group key that arrives first is installed and the port
     * waits for the pairwise key.) A re-key arrives with the port already Open
     * and is skipped. */
    if (NT_SUCCESS(status) && described > 0 && W->Gate.PairwiseInstalled > 0 && W->Port == CenPortEapolOnly)
        status = WifiPortOpen(W);
    g->KeyStatus = status;
    WdfWaitLockRelease(W->Bus.Lock);
    /* No key byte outlives this call, whatever the result. */
    RtlSecureZeroMemory(keys, sizeof(keys));
    WifiPortRecord(W);
    return status;
}

/* Delete is still a counted no-op: the firmware's delete-key command number is
 * not recovered, and a stale key that stops being matched is harmless while one
 * deleted by guessing a command number is not. */
static NTSTATUS CxDeleteCipherKeys(WIFI_DEVICE *W, UCHAR *Buffer, UINT Length) {
    ULONG count = 0;
    NTSTATUS status = WifiWdiInspectDeleteCipherKeys(Buffer, Length, W->Cx.PeerVersion, &count);
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    ++W->Gate.DeleteMessages;
    WdfWaitLockRelease(W->Bus.Lock);
    WifiPortRecord(W);
    return status;
}

static NTSTATUS CxDefaultKeyId(WIFI_DEVICE *W, UCHAR *Buffer, UINT Length) {
    ULONG id = 0;
    NTSTATUS status = WifiWdiParseDefaultKeyId(Buffer, Length, W->Cx.PeerVersion, &id);
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    ++W->Gate.DefaultMessages;
    if (NT_SUCCESS(status)) W->Cx.DefaultKeyId = W->Gate.DefaultKeyId = id;
    WdfWaitLockRelease(W->Bus.Lock);
    WifiPortRecord(W);
    return status;
}

static NTSTATUS CxPrivacyExemption(WIFI_DEVICE *W, UCHAR *Buffer, UINT Length) {
    ULONG entries = 0, action = MAXULONG, packetType = MAXULONG;
    NTSTATUS status = WifiWdiInspectPrivacyExemption(Buffer, Length, W->Cx.PeerVersion, &entries, &action, &packetType);
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    if (NT_SUCCESS(status)) {
        W->Gate.ExemptionEntries = entries;
        W->Gate.EapolExemptAction = action;
        W->Gate.EapolExemptPacketType = packetType;
    }
    WdfWaitLockRelease(W->Bus.Lock);
    WifiPortRecord(W);
    return status;
}

/* Request buffers of key messages are zeroed beyond the WDI header before the
 * request is completed on every path. */
static VOID CxScrubRequest(USHORT Id, UCHAR *Buffer, UINT InLength) {
    if (Id == WDI_SET_ADD_CIPHER_KEYS && Buffer && InLength > sizeof(WDI_MESSAGE_HEADER))
        RtlSecureZeroMemory(Buffer + sizeof(WDI_MESSAGE_HEADER), InLength - sizeof(WDI_MESSAGE_HEADER));
}

static void CxCommand(WIFI_DEVICE *W, WIFIREQUEST Request) {
    UINT inLength = 0, outLength = 0, written = 0;
    UCHAR *buffer = static_cast<UCHAR *>(WifiRequestGetInOutBuffer(Request, &inLength, &outLength));
    USHORT id = WifiRequestGetMessageId(Request);
    USHORT completionId = 0;
    WDI_MESSAGE_HEADER header, m3;
    NDIS_STATUS wifiStatus;
    UCHAR *completion = NULL;
    ULONG completionLength = 0;
    WDFMEMORY completionMemory = NULL;
    UCHAR *radioStatus = NULL;
    ULONG radioStatusLength = 0;
    WDFMEMORY radioStatusMemory = NULL;
    UCHAR *disassoc = NULL;
    ULONG disassocLength = 0;
    WDFMEMORY disassocMemory = NULL;
    UCHAR disassocPeer[6] = {0};
    BOOLEAN wasAssociated = FALSE;
    BOOLEAN scanAccepted = FALSE, recordScan = FALSE;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    ULONG slot;
    ++W->Cx.Commands;
    if (!buffer || inLength < sizeof(header)) {
        WifiRequestComplete(Request, STATUS_INVALID_PARAMETER, 0);
        return;
    }
    RtlCopyMemory(&header, buffer, sizeof(header));
    if (outLength < sizeof(header) && id != WDI_GET_STATISTICS && id != WDI_GET_AUTO_POWER_SAVE) {
        CxScrubRequest(id, buffer, inLength);
        WifiRequestSetBytesNeeded(Request, sizeof(header));
        WifiRequestComplete(Request, STATUS_BUFFER_OVERFLOW, 0);
        return;
    }
    switch (id) {
    case WDI_SET_ADAPTER_CONFIGURATION:
    case WDI_SET_FLUSH_BSS_ENTRY:
    case WDI_SET_CONNECTION_QUALITY:
    case WDI_SET_RECEIVE_PACKET_FILTER:
    case WDI_SET_MULTICAST_LIST:
    case WDI_SET_POWER_STATE:
    case WDI_SET_AUTO_POWER_SAVE:
    case WDI_SET_RECEIVE_COALESCING:
    case WDI_SET_CLEAR_RECEIVE_COALESCING:
        /* The firmware delivers all associated-BSS Ethernet frames (the EAPOL
         * gate aside) while NDIS filters per binding; power save stays off. */
        status = STATUS_SUCCESS;
        break;
    case WDI_SET_PRIVACY_EXEMPTION_LIST:
        status = CxPrivacyExemption(W, buffer, inLength);
        break;
    case WDI_SET_ADD_CIPHER_KEYS:
        status = CxAddCipherKeys(W, &header, buffer, inLength);
        break;
    case WDI_SET_DELETE_CIPHER_KEYS:
        status = CxDeleteCipherKeys(W, buffer, inLength);
        break;
    case WDI_SET_DEFAULT_KEY_ID:
        status = CxDefaultKeyId(W, buffer, inLength);
        break;
    case WDI_ABORT_TASK:
        WdfWaitLockAcquire(W->Bus.Lock, NULL);
        WifiScanCancel(W);
        W->Cx.ConnectAbort = TRUE;
        WdfWaitLockRelease(W->Bus.Lock);
        status = STATUS_SUCCESS;
        break;
    case WDI_TASK_SET_RADIO_STATE:
        status = CxSetRadio(W, buffer, inLength);
        completionId = WDI_INDICATION_SET_RADIO_STATE_COMPLETE;
        break;
    case WDI_TASK_SCAN:
        ++W->Cx.ScanAttempts;
        (void)WifiWdiInspectScan(buffer, inLength, W->Cx.PeerVersion, &W->Cx.LastScanDiag);
        status = CxScan(W, buffer, inLength);
        if (status == STATUS_PENDING) {
            scanAccepted = TRUE;
            status = STATUS_SUCCESS;
        }
        W->Cx.LastScanStatus = status;
        recordScan = TRUE;
        break;
    case WDI_GET_STATISTICS:
        status = CxGetStatistics(W, buffer, outLength, &written);
        break;
    case WDI_GET_AUTO_POWER_SAVE:
        status = CxGetAutoPowerSave(W, buffer, outLength, &written);
        break;
    case WDI_TASK_DISCONNECT:
        status = CxDisconnect(W, &wasAssociated, disassocPeer);
        completionId = WDI_INDICATION_DISCONNECT_COMPLETE;
        WifiPortRecord(W);
        break;
    case WDI_TASK_DOT11_RESET:
        status = CxReset(W);
        completionId = WDI_INDICATION_DOT11_RESET_COMPLETE;
        break;
    case WDI_TASK_CONNECT:
        status = CxConnectBegin(W, &header, buffer, inLength);
        if (status == STATUS_PENDING)
            status = STATUS_SUCCESS;
        else {
            ++W->Cx.ConnectFailures;
            W->Cx.LastConnectStatus = status;
        }
        break;
    default:
        ++W->Cx.Unsupported;
        W->Cx.LastUnsupported = id;
        status = STATUS_NOT_SUPPORTED;
        break;
    }
    CxScrubRequest(id, buffer, inLength);
    if (status == STATUS_BUFFER_OVERFLOW) {
        WifiRequestSetBytesNeeded(Request, written);
        WifiRequestComplete(Request, STATUS_BUFFER_OVERFLOW, 0);
        return;
    }
    /* Prepare all M4 storage before accepting the task: an allocation failure
     * must fail M3 rather than leave an accepted task without a completion,
     * and WifiCx routes task completions using the WDI_INDICATION_*_COMPLETE ID. */
    if (NT_SUCCESS(status) && completionId) {
        status = WifiWdiEncodeCompletion(completionId, header.PortId, header.TransactionId,
                                         NDIS_STATUS_SUCCESS, W->Cx.PeerVersion, &completion, &completionLength);
        if (NT_SUCCESS(status))
            status = CxPrepareIndication(W, completion, completionLength, &completionMemory);
    }
    if (NT_SUCCESS(status) && id == WDI_TASK_DISCONNECT && wasAssociated) {
        status = WifiWdiEncodeDisassociation(disassocPeer, WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST,
                                             header.PortId, W->Cx.PeerVersion, &disassoc, &disassocLength);
        if (NT_SUCCESS(status))
            status = CxPrepareIndication(W, disassoc, disassocLength, &disassocMemory);
    }
    /* Radio state changes also require an unsolicited adapter indication.
     * Reserve it before M3 so an allocation failure cannot strand the task. */
    if (NT_SUCCESS(status) && id == WDI_TASK_SET_RADIO_STATE) {
        status = WifiWdiEncodeRadioStatus(W->Cx.RadioOn, W->Cx.PeerVersion,
                                          &radioStatus, &radioStatusLength);
        if (NT_SUCCESS(status))
            status = CxPrepareIndication(W, radioStatus, radioStatusLength, &radioStatusMemory);
    }
    if (!NT_SUCCESS(status)) {
        if (completionMemory) WdfObjectDelete(completionMemory);
        if (disassocMemory) WdfObjectDelete(disassocMemory);
        if (radioStatusMemory) WdfObjectDelete(radioStatusMemory);
        if (completion) WifiWdiFree(completion);
        if (disassoc) WifiWdiFree(disassoc);
        if (radioStatus) WifiWdiFree(radioStatus);
        completionMemory = NULL;
        disassocMemory = NULL;
        radioStatusMemory = NULL;
    }
    slot = (W->Cx.Commands - 1u) % RTL_NUMBER_OF(W->Cx.History);
    W->Cx.History[slot].IdPort = (ULONG)id | ((ULONG)header.PortId << 16);
    W->Cx.History[slot].Status = (ULONG)status;
    /* Telemetry: the first N commands, connect/disconnect tasks, and every
     * failure are recorded so a stalled WDI conversation is visible. */
    if (!NT_SUCCESS(status) || W->Cx.Commands <= 24 || id == WDI_TASK_CONNECT || id == WDI_TASK_DISCONNECT)
        CxRecordWdiDiag(W);
    if (recordScan)
        CxRecordScanDiag(W);
    /* Every M3 response begins with WDI_MESSAGE_HEADER quoting M1's PortId and
     * TransactionId, and BytesWritten includes sizeof(WDI_MESSAGE_HEADER). */
    wifiStatus = NT_SUCCESS(status)                   ? NDIS_STATUS_SUCCESS
                 : status == STATUS_NOT_SUPPORTED     ? NDIS_STATUS_NOT_SUPPORTED
                 : status == STATUS_DEVICE_BUSY       ? NDIS_STATUS_BUSY
                 : status == STATUS_INVALID_PARAMETER ? NDIS_STATUS_INVALID_PARAMETER
                                                      : NDIS_STATUS_FAILURE;
    m3.PortId = header.PortId;
    m3.Reserved = 0;
    m3.Status = wifiStatus;
    m3.TransactionId = header.TransactionId;
    m3.IhvSpecificId = header.IhvSpecificId;
    RtlCopyMemory(buffer, &m3, sizeof(m3));
    if (!written) written = sizeof(m3);
    (void)WifiCxGuard(W, 0x48u | ((ULONG)id << 8));
    WifiRequestComplete(Request, status, written);
    /* M3 must precede M4. Request and its buffer are no longer owned here. */
    if (scanAccepted) {
        WdfWaitLockAcquire(W->Bus.Lock, NULL);
        W->Cx.ScanTask = TRUE;
        WdfWaitLockRelease(W->Bus.Lock);
    }
    if (radioStatusMemory)
        CxSendIndication(W, WDI_INDICATION_RADIO_STATUS, radioStatus, radioStatusMemory);
    if (disassocMemory)
        CxSendIndication(W, WDI_INDICATION_DISASSOCIATION, disassoc, disassocMemory);
    if (completionMemory)
        CxSendIndication(W, completionId, completion, completionMemory);
}

/*--------------------------------------------------------------- link stats */

/* Worker, PASSIVE_LEVEL: query the firmware's link status and station rates
 * (WifiLinkStatsQuery), report the measured speed to NetAdapterCx, and send a
 * WDI link-state indication when the rate moved by 10% or the width changed,
 * so "netsh wlan show interfaces" shows the real receive/transmit rate. */
static VOID CxLinkStats(WIFI_DEVICE *W) {
    WIFI_CX *cx = &W->Cx;
    CEN_WDI_LINK_STATE link = {};
    UCHAR *msg = NULL;
    ULONG len = 0, tx, rx, bw;
    USHORT portId = 0;
    BOOLEAN indicate = FALSE;
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    if (!cx->LinkStatsDue) { WdfWaitLockRelease(W->Bus.Lock); return; }
    cx->LinkStatsDue = FALSE;
    if (!cx->Associated || !W->Connected || W->Port != CenPortOpen || W->Stopping || cx->ConnectPending ||
        WifiScanActive(W) || !CenHealthy(&W->Bus)) {
        WdfWaitLockRelease(W->Bus.Lock);
        return;
    }
    (VOID)WifiLinkStatsQuery(W);
    if (W->LinkStatsValid && W->Connected && cx->Associated) {
        tx = W->LinkTxKbps ? W->LinkTxKbps : W->LinkRxKbps;
        rx = W->LinkRxKbps ? W->LinkRxKbps : tx;
        bw = W->LinkBandwidthMhz ? W->LinkBandwidthMhz : (cx->Band ? 80u : 20u);
        indicate = bw != cx->IndicatedBandwidth ||
                   tx * 10u > cx->IndicatedTxKbps * 11u || tx * 11u < cx->IndicatedTxKbps * 10u ||
                   rx * 10u > cx->IndicatedRxKbps * 11u || rx * 11u < cx->IndicatedRxKbps * 10u;
        if (indicate) {
            RtlZeroMemory(&link, sizeof(link));
            RtlCopyMemory(link.LocalAddress, W->Address, 6);
            RtlCopyMemory(link.Peer, cx->Bssid, 6);
            link.Channel = W->LinkChannel && W->LinkBand == cx->Band ? W->LinkChannel : cx->Channel;
            link.Band = cx->Band;
            link.Rssi = W->LinkRssi ? W->LinkRssi : cx->Rssi;
            link.Quality = CxRssiQuality(link.Rssi);
            link.TxKbps = tx; link.RxKbps = rx; link.BandwidthMhz = bw;
            /* The firmware reports the transmit rate only. */
            link.TxMcs = W->LinkTxMode ? W->LinkTxMcs : cx->Band ? 9u : 7u; link.RxMcs = link.TxMcs;
            cx->IndicatedTxKbps = tx; cx->IndicatedRxKbps = rx; cx->IndicatedBandwidth = bw;
            portId = cx->AssociatedPort;
            /* NetAdapterCx link speed, under the lock that orders link changes. */
            WifiLinkRefresh(W);
        }
    }
    WdfWaitLockRelease(W->Bus.Lock);
    if (indicate && NT_SUCCESS(WifiWdiEncodeLinkState(&link, portId, cx->PeerVersion, &msg, &len)))
        CxIndicate(W, WDI_INDICATION_LINK_STATE_CHANGE, msg, len);
}

/*------------------------------------------------------------------- worker */

static VOID CxWorker(WDFWORKITEM Item) {
    WDFDEVICE device = static_cast<WDFDEVICE>(WdfWorkItemGetParentObject(Item));
    WIFI_DEVICE *W = WifiGetContext(device);
    WIFI_CX *cx = &W->Cx;
    InterlockedExchange(&cx->WorkerQueued, 0);
    if (InterlockedCompareExchange(&W->Stopping, 0, 0)) {
        InterlockedIncrement(&W->LateWork); WifiStopNote(W, 0x50);
    }
    for (;;) {
        for (;;) {
            WIFIREQUEST request = NULL;
            USHORT queuedId = 0;
            KIRQL irql;
            KeAcquireSpinLock(&cx->Lock, &irql);
            if (cx->Count) {
                request = static_cast<WIFIREQUEST>(cx->Pending[cx->Head]);
                queuedId = cx->PendingId[cx->Head];
                cx->Head = (cx->Head + 1) % WIFI_CX_QUEUE;
                --cx->Count;
            }
            KeReleaseSpinLock(&cx->Lock, irql);
            if (!request) break;
            /* Flushed before the first framework call on the request. */
            (void)WifiCxGuard(W, 0x46u | ((ULONG)queuedId << 8));
            CxCommand(W, request);
        }
        CxScanIndicate(W);
        (void)WifiCxGuard(W, 0x51);
        CxDisassocIndicate(W);
        (void)WifiCxGuard(W, 0x52);
        CxLinkStats(W);
        if (!CxConnectRun(W)) break;
    }
}

static VOID CxQueueWork(WIFI_DEVICE *W) {
    if (InterlockedCompareExchange(&W->Cx.WorkerQueued, 1, 0) == 0)
        WdfWorkItemEnqueue(W->Cx.Worker);
}

static VOID CxSendCommand(WDFDEVICE Device, WIFIREQUEST Request) {
    WIFI_DEVICE *W = WifiGetContext(Device);
    WIFI_CX *cx = &W->Cx;
    KIRQL irql;
    BOOLEAN queued = FALSE;
    USHORT id = WifiRequestGetMessageId(Request);
    if (InterlockedCompareExchange(&W->Stopping, 0, 0)) InterlockedIncrement(&W->LateCommands);
    (void)WifiCxGuard(W, 0x40u | ((ULONG)id << 8));
    /* A join waiting in WifiConnect holds the worker; these end it now instead
     * of after the 15 s deadline (the queued message is processed after it). */
    if (id == WDI_ABORT_TASK || id == WDI_TASK_DISCONNECT || id == WDI_TASK_DOT11_RESET)
        InterlockedExchange(&W->JoinCancel, 1);
    KeAcquireSpinLock(&cx->Lock, &irql);
    if (cx->Count < WIFI_CX_QUEUE && cx->Worker) {
        cx->PendingId[(cx->Head + cx->Count) % WIFI_CX_QUEUE] = id;
        cx->Pending[(cx->Head + cx->Count) % WIFI_CX_QUEUE] = (PVOID)Request;
        ++cx->Count;
        queued = TRUE;
    }
    KeReleaseSpinLock(&cx->Lock, irql);
    if (!queued) {
        WifiRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES, 0);
        return;
    }
    CxQueueWork(W);
}

/*------------------------------------------------------------------ adapter */

static NTSTATUS CxCreateAdapter(WDFDEVICE Device, NETADAPTER_INIT *AdapterInit) {
    WIFI_DEVICE *W = WifiGetContext(Device);
    NTSTATUS status;
    if (WifiAdapterInitGetType(AdapterInit) != WIFI_ADAPTER_EXTENSIBLE_STATION)
        return STATUS_NOT_SUPPORTED;
    status = WifiAdapterCreate(W, AdapterInit, &W->Adapter);
    if (!NT_SUCCESS(status)) return status;
    status = WifiAdapterInitialize(W->Adapter);
    if (!NT_SUCCESS(status)) return status;
    status = WifiAdapterConfigure(W, W->Adapter);
    if (!NT_SUCCESS(status)) return status;
    W->Cx.StationPort = WifiAdapterGetPortId(W->Adapter);
    status = NetAdapterStart(W->Adapter);
    if (!NT_SUCCESS(status)) return status;
    W->AdapterStarted = TRUE;
    W->Cx.AdapterCreated = TRUE;
    return STATUS_SUCCESS;
}

/* Wi-Fi Direct is not implemented (capabilities remain unadvertised). The
 * callback must still be supplied and succeed without creating a WFD device,
 * matching Microsoft's WiFiCx sample client. */
static NTSTATUS CxCreateWifiDirectDevice(WDFDEVICE Device, WIFIDIRECT_DEVICE_INIT *WifiDirectDeviceInit) {
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(WifiDirectDeviceInit);
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------------- lifecycle */

extern "C" NTSTATUS WifiCxDeviceInitConfig(PWDFDEVICE_INIT Init) {
    if (!Init) return STATUS_INVALID_PARAMETER;
    return WifiDeviceInitConfig(Init);
}

extern "C" NTSTATUS WifiCxInitialize(WIFI_DEVICE *W, WDFDEVICE Device) {
    DECLARE_CONST_UNICODE_STRING(cxName, L"AppleCentauriWifiCxV1");
    WIFI_DEVICE_CONFIG config;
    WDF_WORKITEM_CONFIG workItem;
    WDF_OBJECT_ATTRIBUTES attributes;
    ULONG record[6];
    NTSTATUS status;
    /* Build tag in word 5 so a stale record cannot be mistaken for this run. */
    const ULONG tag = 0x0217;
#define CxRecord(Stage, Status) do { \
        record[0] = 0x31585843u; record[1] = (Stage); record[2] = (ULONG)(Status); \
        record[3] = config.WdiVersion; record[4] = W->Cx.PeerVersion; record[5] = tag; \
        WifiRecordValues(Device, &cxName, record, RTL_NUMBER_OF(record)); \
    } while (0)
    WIFI_DEVICE_CONFIG_INIT(&config, WDI_VERSION_LATEST, CxSendCommand, CxCreateAdapter,
                            CxCreateWifiDirectDevice);
    CxRecord(0, STATUS_SUCCESS);
    status = WifiDeviceInitialize(Device, &config);
    CxRecord(1, status);
    if (!NT_SUCCESS(status)) return status;
    /* The OS may report a newer WDI revision than the pinned headers know; the
     * TLV library must never be asked for more than it supports. */
    W->Cx.PeerVersion = WifiDeviceGetOsWdiVersion(Device);
    if (!W->Cx.PeerVersion) W->Cx.PeerVersion = WDI_VERSION_LATEST;
    if (W->Cx.PeerVersion > WDI_VERSION_LATEST) W->Cx.PeerVersion = WDI_VERSION_LATEST;
    if (W->Cx.PeerVersion < WDI_VERSION_1_0) W->Cx.PeerVersion = WDI_VERSION_1_0;
    CxRecord(2, STATUS_SUCCESS);
    W->Cx.RadioOn = TRUE;
    KeInitializeSpinLock(&W->Cx.Lock);
    WDF_WORKITEM_CONFIG_INIT(&workItem, CxWorker);
    workItem.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    status = WdfWorkItemCreate(&workItem, &attributes, &W->Cx.Worker);
    CxRecord(3, status);
    if (!NT_SUCCESS(status)) return status;
    return STATUS_SUCCESS;
#undef CxRecord
}

extern "C" VOID WifiCxTick(WIFI_DEVICE *W) {
    WIFI_CX *cx = &W->Cx;
    if (cx->ScanTask && WifiScanStep(W) != STATUS_PENDING) {
        cx->ScanTask = FALSE;
        cx->ScanCompletePending = TRUE;
    }
    if (cx->Associated && !W->Connected && !cx->ConnectPending) {
        cx->Associated = FALSE;
        RtlCopyMemory(cx->DisconnectBssid, cx->Bssid, 6);
        RtlZeroMemory(cx->Bssid, 6);
        cx->DisconnectPort = (USHORT)cx->StationPort;
        cx->DisconnectNotify = TRUE;
    }
    /* Link status/rates every WifiLinkStatsMs while the port is open. */
    if (W->Tune.LinkStatsMs && !W->LinkStatsOff && cx->Associated && W->Connected && W->Port == CenPortOpen &&
        !cx->ConnectPending && !cx->LinkStatsDue && !WifiScanActive(W) && CenNow() >= W->LinkStatsNext) {
        W->LinkStatsNext = CenNow() + W->Tune.LinkStatsMs;
        cx->LinkStatsDue = TRUE;
    }
    if (cx->ScanCompletePending || cx->DisconnectNotify || cx->ConnectPending || cx->LinkStatsDue)
        CxQueueWork(W);
}

extern "C" VOID WifiCxStop(WIFI_DEVICE *W) {
    if (W->Cx.Worker) WdfWorkItemFlush(W->Cx.Worker);
    if (W->Cx.ConnectCompleteMemory) {
        WdfObjectDelete(W->Cx.ConnectCompleteMemory);
        W->Cx.ConnectCompleteMemory = NULL;
    }
    if (W->Cx.ConnectComplete) {
        WifiWdiFree(W->Cx.ConnectComplete);
        W->Cx.ConnectComplete = NULL;
    }
}
