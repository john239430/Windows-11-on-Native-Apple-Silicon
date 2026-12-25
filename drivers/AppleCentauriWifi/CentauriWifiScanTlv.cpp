/* SPDX-License-Identifier: MIT */
/* Native message boundary only. This file does not register a WifiCx device. */
#include <ntddk.h>
#define NDIS_MINIPORT_DRIVER 1
#define NDIS680_MINIPORT 1
#define NDIS_WDM 1
// WDK dependency order is significant.
#include <ndis.h>

#include <dot11wificxintf.h>
#include <dot11wificxtypes.hpp>

#include <TlvGeneratorParser.hpp>

#include "CentauriWifiIoctl.h"
#include "CentauriWifiScan.h"

/* Required by the WDK parser, including its internally owned arrays. The
 * caller-supplied AllocationContext is not an address or allocator function. */
void *__cdecl operator new(size_t Size, ULONG_PTR Context) noexcept {
    UNREFERENCED_PARAMETER(Context);
    if (!Size || Size > 0x10000)
        return nullptr;
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, Size, 'sneC');
}
void __cdecl operator delete(void *Pointer) noexcept {
    if (Pointer)
        ExFreePoolWithTag(Pointer, 'sneC');
}
void __cdecl operator delete[](void *Pointer) noexcept { operator delete(Pointer); }
void __cdecl operator delete[](void *Pointer, size_t) noexcept { operator delete(Pointer); }

extern "C" NTSTATUS WifiScanBeginWindows(struct _WIFI_DEVICE *W, const UCHAR *Message, ULONG Length,
                                         ULONG PeerVersion) {
    WDI_MESSAGE_HEADER header;
    WDI_SCAN_PARAMETERS parsed;
    TLV_CONTEXT context = {0, PeerVersion};
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    if (!W || !Message || Length < sizeof(header) || Length > 8192 ||
        PeerVersion < WDI_VERSION_MIN_SUPPORTED || PeerVersion > WDI_VERSION_LATEST)
        return STATUS_INVALID_PARAMETER;
    RtlCopyMemory(&header, Message, sizeof(header));
    if (header.Reserved || !header.TransactionId || header.PortId == WDI_PORT_ID_ADAPTER)
        return STATUS_INVALID_PARAMETER;
    NDIS_STATUS result =
        ParseWdiTaskScanToIhv(Length - sizeof(header), Message + sizeof(header), &context, &parsed);
    /* WDK ArrayOfElements destructors release partially parsed allocations
     * on this return as well as the explicit Cleanup success path below. */
    if (result != NDIS_STATUS_SUCCESS)
        return STATUS_INVALID_PARAMETER;
    /* Named SSIDs are probed for by name (hidden networks answer only that).
     * A specific BSSID is served by the same scan: every BSS found is reported,
     * so the wanted one is included. Repetition and more names than one request
     * holds are obligations this recipe cannot meet and are refused. Vendor IEs
     * (WPS/P2P discovery) are refused for the same reason: the firmware request
     * has no field for them. */
    CEN_SCAN_SSID names[CEN_SCAN_SSID_MAX];
    ULONG count = 0;
    bool fits = true;
    for (unsigned i = 0; i < parsed.SSIDList.ElementCount; ++i) {
        const auto &ssid = parsed.SSIDList.pElements[i];
        if (!ssid.ElementCount)
            continue;
        if (ssid.ElementCount > sizeof(names[0].Ssid) || count >= CEN_SCAN_SSID_MAX) {
            fits = false;
            break;
        }
        names[count].Length = (UCHAR)ssid.ElementCount;
        RtlCopyMemory(names[count].Ssid, ssid.pElements, ssid.ElementCount);
        ++count;
    }
    const auto type = parsed.ScanModeParameters.AllowedScanType;
    const BOOLEAN passive = type == WDI_SCAN_TYPE_PASSIVE_ONLY;
    if (passive)
        count = 0;
    if (fits && !(parsed.Optional.VendorIEs_IsPresent && parsed.VendorIEs.ElementCount) &&
        parsed.ScanModeParameters.ScanRepeatCount == 1 &&
        (type == WDI_SCAN_TYPE_AUTO || type == WDI_SCAN_TYPE_ACTIVE_ONLY || passive) &&
        parsed.ScanModeParameters.LiveUpdatesNeeded <= 1 && parsed.DwellTime.MaximumScanTime) {
        /* WDI permits channel supersets and overridden dwell hints, provided
         * the maximum scan time is respected. Never extend the OS deadline;
         * the scan engine stops and reports timeout if it cannot finish. */
        ULONG budget = parsed.DwellTime.MaximumScanTime;
        if (budget > CEN_SCAN_BUDGET_MS)
            budget = CEN_SCAN_BUDGET_MS;
        status = WifiScanConfigure(W, names, count, passive);
        if (NT_SUCCESS(status))
            status = WifiScanBegin(W, budget);
        if (status == STATUS_PENDING)
            WifiScanBindWindows(W, header.PortId, header.TransactionId);
    }
    CleanupParsedWdiTaskScanToIhv(&parsed);
    return status;
}

extern "C" NTSTATUS WifiScanEncodeWindowsBss(const CEN_SCAN_BSS *Bss, USHORT PortId, BOOLEAN Cached,
                                             ULONG PeerVersion, UCHAR **Message, ULONG *Length) {
    const ULONG macHeader = 24;
    if (!Message || !Length)
        return STATUS_INVALID_PARAMETER;
    *Message = nullptr;
    *Length = 0;
    if (!Bss || Bss->FrameLength < macHeader + 12 || Bss->FrameLength > CEN_SCAN_FRAME_MAX ||
        Bss->Bss.Band > 1 || PortId == WDI_PORT_ID_ADAPTER || Cached > 1 ||
        PeerVersion < WDI_VERSION_MIN_SUPPORTED || PeerVersion > WDI_VERSION_LATEST)
        return STATUS_INVALID_PARAMETER;
    /* WDI_TLV_BEACON_FRAME and WDI_TLV_PROBE_RESPONSE_FRAME carry the 802.11
     * management frame body starting at the 8-byte Timestamp (fixed parameters
     * plus tagged IEs), without the 24-byte 802.11 MAC header. Verify the
     * retained MAC header is an unencrypted 3-address non-+HTC beacon/probe. */
    USHORT fc = (USHORT)Bss->Frame[0] | ((USHORT)Bss->Frame[1] << 8);
    BOOLEAN isProbe = (fc & 0xff) == 0x50;
    if (((fc & 0xff) != 0x80 && !isProbe) || (fc & 0xc700) || (!!Bss->ProbeResponse != isProbe))
        return STATUS_INVALID_PARAMETER;
    WDI_BSS_ENTRY_CONTAINER entry;
    WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS entries;
    TLV_CONTEXT context = {0, PeerVersion};
    RtlCopyMemory(entry.BSSID.Address, Bss->Bss.Bssid, 6);
    WDI_BYTE_BLOB *frame = isProbe ? &entry.ProbeResponseFrame : &entry.BeaconFrame;
    frame->ElementCount = Bss->FrameLength - macHeader;
    frame->pElements = const_cast<UCHAR *>(Bss->Frame + macHeader);
    frame->MemoryInternallyAllocated = FALSE;
    entry.Optional.ProbeResponseFrame_IsPresent = isProbe;
    entry.Optional.BeaconFrame_IsPresent = !isProbe;
    entry.SignalInfo.RSSI = Bss->Bss.Rssi;
    /* Conventional RSSI-derived quality estimate; RSSI itself remains exact. */
    entry.SignalInfo.LinkQuality = Bss->Bss.Rssi <= -100 ? 0
                                   : Bss->Bss.Rssi >= -50
                                       ? 100
                                       : (ULONG)(2 * ((LONG)Bss->Bss.Rssi + 100));
    entry.ChannelInfo.ChannelNumber = Bss->Bss.Channel;
    /* ACI band 0/1 is not the WDI numbering (0 is WDI_BAND_ID_UNKNOWN). */
    entry.ChannelInfo.BandId = Bss->Bss.Band ? WDI_BAND_ID_5000 : WDI_BAND_ID_2400;
    entry.Optional.EntryAgeInfo_IsPresent = TRUE;
    entry.EntryAgeInfo.HostTimeStamp = Bss->SystemTime;
    entry.EntryAgeInfo.CachedInformation = Cached;
    entries.Optional.DeviceDescriptor_IsPresent = TRUE;
    entries.DeviceDescriptor.ElementCount = 1;
    entries.DeviceDescriptor.pElements = &entry;
    entries.DeviceDescriptor.MemoryInternallyAllocated = FALSE;
    NDIS_STATUS status = GenerateWdiIndicationBssEntryListFromIhv(
        &entries, sizeof(WDI_MESSAGE_HEADER), &context, Length, Message);
    if (status != NDIS_STATUS_SUCCESS)
        return STATUS_INSUFFICIENT_RESOURCES;
    WDI_MESSAGE_HEADER header = {PortId, 0, NDIS_STATUS_SUCCESS, WDI_TRANSACTION_ID_UNSOLICIT, 0};
    RtlCopyMemory(*Message, &header, sizeof(header));
    return STATUS_SUCCESS;
}

extern "C" NTSTATUS WifiScanEncodeWindowsComplete(const CEN_SCAN_STATE *Scan, ULONG PeerVersion,
                                                  UCHAR **Message, ULONG *Length) {
    if (!Message || !Length)
        return STATUS_INVALID_PARAMETER;
    *Message = nullptr;
    *Length = 0;
    if (!Scan || Scan->Phase != CenScanDone || !Scan->TransactionId ||
        Scan->PortId == WDI_PORT_ID_ADAPTER || PeerVersion < WDI_VERSION_MIN_SUPPORTED ||
        PeerVersion > WDI_VERSION_LATEST)
        return STATUS_INVALID_PARAMETER;
    TLV_CONTEXT context = {0, PeerVersion};
    NDIS_STATUS status = GenerateWdiIndicationScanCompleteFromIhv(
        nullptr, sizeof(WDI_MESSAGE_HEADER), &context, Length, Message);
    if (status != NDIS_STATUS_SUCCESS)
        return STATUS_INSUFFICIENT_RESOURCES;
    NDIS_STATUS wifiStatus = NT_SUCCESS(Scan->Status)           ? NDIS_STATUS_SUCCESS
                             : Scan->Status == STATUS_CANCELLED ? NDIS_STATUS_REQUEST_ABORTED
                                                                : NDIS_STATUS_FAILURE;
    WDI_MESSAGE_HEADER header = {Scan->PortId, 0, wifiStatus, Scan->TransactionId, 0};
    RtlCopyMemory(*Message, &header, sizeof(header));
    return STATUS_SUCCESS;
}
extern "C" VOID WifiScanFreeWindowsMessage(UCHAR *Message) { FreeGenerated(Message); }
