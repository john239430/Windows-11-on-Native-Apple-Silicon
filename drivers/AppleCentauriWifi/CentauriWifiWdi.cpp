/* SPDX-License-Identifier: MIT */
/* WDI TLV boundary for the WiFiCx station: parse the connect and radio-state
 * tasks and the key, default-key and privacy-exemption messages, generate
 * association, link, disassociation, statistics and radio indications. Every message is produced and consumed by the pinned WDK
 * WificxTLVGenParse.lib; nothing here hand-encodes TLVs. operator new/delete
 * for that library live in CentauriWifiScanTlv.cpp. */
#include <ntddk.h>
#define NDIS_MINIPORT_DRIVER 1
#define NDIS680_MINIPORT 1
#define NDIS_WDM 1
// WDK dependency order is significant.
#include <ndis.h>

#include <dot11wificxintf.h>
#include <dot11wificxtypes.hpp>

#include <TlvGeneratorParser.hpp>

#include "CentauriWifiWdi.h"

static bool PeerOk(ULONG PeerVersion) {
    return PeerVersion >= WDI_VERSION_MIN_SUPPORTED && PeerVersion <= WDI_VERSION_LATEST;
}
static UCHAR BandFromWdi(WDI_BAND_ID Band, UCHAR Channel) {
    if (Band == WDI_BAND_ID_2400) return 0;
    if (Band == WDI_BAND_ID_5000) return 1;
    return Channel && Channel <= 14 ? 0 : 1;
}
static WDI_BAND_ID BandToWdi(UCHAR Band) { return Band ? WDI_BAND_ID_5000 : WDI_BAND_ID_2400; }

extern "C" NTSTATUS WifiWdiParseConnect(const UCHAR *Message, ULONG Length, ULONG PeerVersion,
                                        CEN_WDI_CONNECT *Out) {
    WDI_MESSAGE_HEADER header;
    if (!Message || !Out || Length < sizeof(WDI_MESSAGE_HEADER) || Length > 65536 || !PeerOk(PeerVersion))
        return STATUS_INVALID_PARAMETER;
    RtlCopyMemory(&header, Message, sizeof(header));
    if (header.Reserved || !header.TransactionId || header.PortId == WDI_PORT_ID_ADAPTER)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Out, sizeof(*Out));
    WDI_TASK_CONNECT_PARAMETERS parsed;
    TLV_CONTEXT context = {0, PeerVersion};
    NDIS_STATUS result = ParseWdiTaskConnectToIhv(Length - sizeof(WDI_MESSAGE_HEADER),
                                                  Message + sizeof(WDI_MESSAGE_HEADER), &context, &parsed);
    if (result != NDIS_STATUS_SUCCESS)
        return STATUS_INVALID_PARAMETER;
    const WDI_CONNECT_PARAMETERS_CONTAINER &c = parsed.ConnectParameters;
    if (c.SSIDList.ElementCount && c.SSIDList.pElements[0].ElementCount <= 32) {
        Out->SsidLength = (UCHAR)c.SSIDList.pElements[0].ElementCount;
        RtlCopyMemory(Out->Ssid, c.SSIDList.pElements[0].pElements, Out->SsidLength);
    }
    Out->HiddenNetwork = c.ConnectionSettings.HiddenNetwork ? TRUE : FALSE;
    Out->Roam = c.ConnectionSettings.RoamRequest ? TRUE : FALSE;
    Out->MfpEnabled = c.ConnectionSettings.MFPEnabled ? TRUE : FALSE;
    /* WEP is also "open" authentication, so an open network needs both. */
    bool openAuth = false, noCipher = false;
    for (UINT32 i = 0; i < c.AuthenticationAlgorithms.ElementCount; ++i)
        if (c.AuthenticationAlgorithms.pElements[i] == WDI_AUTH_ALGO_RSNA_PSK) Out->RsnaPsk = TRUE;
        else if (c.AuthenticationAlgorithms.pElements[i] == WDI_AUTH_ALGO_RSNA) Out->Rsna = TRUE;
        else if (c.AuthenticationAlgorithms.pElements[i] == WDI_AUTH_ALGO_80211_OPEN) openAuth = true;
    for (UINT32 i = 0; i < c.UnicastCipherAlgorithms.ElementCount; ++i)
        if (c.UnicastCipherAlgorithms.pElements[i] == WDI_CIPHER_ALGO_CCMP) Out->Ccmp = TRUE;
        else if (c.UnicastCipherAlgorithms.pElements[i] == WDI_CIPHER_ALGO_NONE) noCipher = true;
    Out->Open = openAuth && noCipher ? TRUE : FALSE;
    for (UINT32 i = 0; i < parsed.PreferredBSSEntryList.ElementCount && Out->BssCount < CEN_WDI_CONNECT_BSS_LIMIT; ++i) {
        const WDI_CONNECT_BSS_ENTRY_CONTAINER &e = parsed.PreferredBSSEntryList.pElements[i];
        bool disallowed = false;
        if (c.Optional.DisallowedBSSIDs_IsPresent) {
            for (UINT32 j = 0; j < c.DisallowedBSSIDs.ElementCount; ++j)
                if (RtlCompareMemory(c.DisallowedBSSIDs.pElements[j].Address, e.BSSID.Address, 6) == 6)
                    disallowed = true;
        }
        if (c.Optional.AllowedBSSIDs_IsPresent && c.AllowedBSSIDs.ElementCount) {
            bool allowed = false;
            for (UINT32 j = 0; j < c.AllowedBSSIDs.ElementCount; ++j)
                if (RtlCompareMemory(c.AllowedBSSIDs.pElements[j].Address, e.BSSID.Address, 6) == 6)
                    allowed = true;
            if (!allowed) disallowed = true;
        }
        if (disallowed) continue;
        auto &b = Out->Bss[Out->BssCount++];
        RtlCopyMemory(b.Bssid, e.BSSID.Address, 6);
        b.Channel = (UCHAR)e.ChannelInfo.ChannelNumber;
        b.Band = BandFromWdi(e.ChannelInfo.BandId, b.Channel);
    }
    CleanupParsedWdiTaskConnectToIhv(&parsed);
    return STATUS_SUCCESS;
}

extern "C" NTSTATUS WifiWdiInspectScan(const UCHAR *Message, ULONG Length, ULONG PeerVersion,
                                       CEN_WDI_SCAN_DIAG *Out) {
    if (!Message || !Out || Length < sizeof(WDI_MESSAGE_HEADER) || Length > 8192 || !PeerOk(PeerVersion))
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Out, sizeof(*Out));
    WDI_SCAN_PARAMETERS parsed;
    TLV_CONTEXT context = {0, PeerVersion};
    NDIS_STATUS result = ParseWdiTaskScanToIhv(Length - sizeof(WDI_MESSAGE_HEADER),
                                               Message + sizeof(WDI_MESSAGE_HEADER), &context, &parsed);
    if (result != NDIS_STATUS_SUCCESS)
        return STATUS_INVALID_PARAMETER;
    ULONG nonEmpty = 0, nonWildcardBssid = 0;
    for (UINT32 i = 0; i < sizeof(parsed.BSSID.Address); ++i)
        if (parsed.BSSID.Address[i] != 0xff) nonWildcardBssid = 1;
    for (UINT32 i = 0; i < parsed.SSIDList.ElementCount; ++i)
        if (parsed.SSIDList.pElements[i].ElementCount) ++nonEmpty;
    Out->ModeWords = ((ULONG)parsed.ScanModeParameters.AllowedScanType & 0xffu) |
                     (((ULONG)parsed.ScanModeParameters.ScanRepeatCount & 0xffu) << 8) |
                     (((ULONG)parsed.ScanModeParameters.ScanTrigger & 0xffu) << 16) |
                     (((ULONG)parsed.ScanModeParameters.LiveUpdatesNeeded & 0xffu) << 24);
    Out->SsidWords = (parsed.SSIDList.ElementCount & 0xffffu) | ((nonEmpty & 0xffffu) << 16);
    Out->FlagsWords = (parsed.Optional.VendorIEs_IsPresent ? 1u : 0u) |
                      ((parsed.VendorIEs.ElementCount & 0xffffu) << 8) |
                      (nonWildcardBssid << 24);
    Out->MaximumScanTime = parsed.DwellTime.MaximumScanTime;
    Out->DwellWords = (parsed.DwellTime.ActiveChannelDwellTime & 0xffffu) |
                      ((parsed.DwellTime.PassiveChannelDwellTime & 0xffffu) << 16);
    CleanupParsedWdiTaskScanToIhv(&parsed);
    return STATUS_SUCCESS;
}

extern "C" NTSTATUS WifiWdiParseRadioState(const UCHAR *Message, ULONG Length, ULONG PeerVersion, BOOLEAN *On) {
    if (!Message || !On || Length < sizeof(WDI_MESSAGE_HEADER) || Length > 4096 || !PeerOk(PeerVersion))
        return STATUS_INVALID_PARAMETER;
    WDI_SET_RADIO_STATE_PARAMETERS parsed;
    TLV_CONTEXT context = {0, PeerVersion};
    NDIS_STATUS result = ParseWdiTaskSetRadioStateToIhv(Length - sizeof(WDI_MESSAGE_HEADER),
                                                        Message + sizeof(WDI_MESSAGE_HEADER), &context, &parsed);
    if (result != NDIS_STATUS_SUCCESS)
        return STATUS_INVALID_PARAMETER;
    *On = parsed.SoftwareRadioState ? TRUE : FALSE;
    CleanupParsedWdiTaskSetRadioStateToIhv(&parsed);
    return STATUS_SUCCESS;
}

/* Key messages. The parser may copy key bytes into its own allocations or
 * point into Message; either way every key blob is zeroed before cleanup. What
 * leaves this file is cipher, type, index, length, peer address, and — for a
 * 16-byte CCMP key only — the key data in CEN_WDI_KEY_DESC.Key, which the
 * caller scrubs as soon as the install attempt returns. */
static void ScrubBlob(WDI_PRIVATE_BYTE_BLOB &Blob) {
    if (Blob.pElements && Blob.ElementCount) RtlSecureZeroMemory(Blob.pElements, Blob.ElementCount);
}
static void ScrubKeys(WDI_SET_ADD_CIPHER_KEYS_PARAMETERS &Parsed) {
    for (UINT32 i = 0; Parsed.SetCipherKey.pElements && i < Parsed.SetCipherKey.ElementCount; ++i) {
        WDI_SET_ADD_CIPHER_KEYS_CONTAINER &k = Parsed.SetCipherKey.pElements[i];
        ScrubBlob(k.CCMPKey); ScrubBlob(k.GCMPKey); ScrubBlob(k.TKIPInfo.TKIPKey); ScrubBlob(k.TKIPInfo.TKIPMIC);
        ScrubBlob(k.BIPKey); ScrubBlob(k.WEPKey); ScrubBlob(k.IHVKey); ScrubBlob(k.GCMP_256Key);
        ScrubBlob(k.BIP_GMAC_256Key);
    }
}
static ULONG KeyDataLength(const WDI_SET_ADD_CIPHER_KEYS_CONTAINER &K, ULONG Cipher) {
    switch (Cipher) {
    case WDI_CIPHER_ALGO_CCMP: return K.CCMPKey.ElementCount;
    case WDI_CIPHER_ALGO_GCMP: return K.GCMPKey.ElementCount;
    case WDI_CIPHER_ALGO_GCMP_256: return K.GCMP_256Key.ElementCount;
    case WDI_CIPHER_ALGO_TKIP: return K.TKIPInfo.TKIPKey.ElementCount;
    case WDI_CIPHER_ALGO_BIP: return K.BIPKey.ElementCount;
    case WDI_CIPHER_ALGO_BIP_GMAC_256: return K.BIP_GMAC_256Key.ElementCount;
    case WDI_CIPHER_ALGO_WEP40: case WDI_CIPHER_ALGO_WEP104: case WDI_CIPHER_ALGO_WEP: return K.WEPKey.ElementCount;
    default: return 0;
    }
}

/* The one key blob that Cipher names, or NULL. Mirrors KeyDataLength so the
 * copy and the length can never disagree about which blob belongs to a key. */
static const WDI_PRIVATE_BYTE_BLOB *KeyBlobFor(const WDI_SET_ADD_CIPHER_KEYS_CONTAINER &K, ULONG Cipher) {
    switch (Cipher) {
    case WDI_CIPHER_ALGO_CCMP: return &K.CCMPKey;
    case WDI_CIPHER_ALGO_GCMP: return &K.GCMPKey;
    case WDI_CIPHER_ALGO_GCMP_256: return &K.GCMP_256Key;
    case WDI_CIPHER_ALGO_TKIP: return &K.TKIPInfo.TKIPKey;
    case WDI_CIPHER_ALGO_BIP: return &K.BIPKey;
    case WDI_CIPHER_ALGO_BIP_GMAC_256: return &K.BIP_GMAC_256Key;
    case WDI_CIPHER_ALGO_WEP40: case WDI_CIPHER_ALGO_WEP104: case WDI_CIPHER_ALGO_WEP: return &K.WEPKey;
    default: return NULL;
    }
}

extern "C" NTSTATUS WifiWdiInspectAddCipherKeys(UCHAR *Message, ULONG Length, ULONG PeerVersion,
                                                CEN_WDI_KEY_DESC *Keys, ULONG Capacity, ULONG *Count) {
    if (!Message || !Keys || !Count || !Capacity || Length < sizeof(WDI_MESSAGE_HEADER) || Length > 4096 ||
        !PeerOk(PeerVersion))
        return STATUS_INVALID_PARAMETER;
    *Count = 0;
    RtlZeroMemory(Keys, Capacity * sizeof(*Keys));
    WDI_SET_ADD_CIPHER_KEYS_PARAMETERS parsed;
    TLV_CONTEXT context = {0, PeerVersion};
    NDIS_STATUS result = ParseWdiSetAddCipherKeysToIhv(Length - sizeof(WDI_MESSAGE_HEADER),
                                                       Message + sizeof(WDI_MESSAGE_HEADER), &context, &parsed);
    NTSTATUS status = STATUS_SUCCESS;
    if (result != NDIS_STATUS_SUCCESS) {
        status = STATUS_INVALID_PARAMETER;
    } else {
        *Count = parsed.SetCipherKey.ElementCount;
        if (!parsed.SetCipherKey.ElementCount || parsed.SetCipherKey.ElementCount > Capacity)
            status = STATUS_INVALID_PARAMETER;
        for (UINT32 i = 0; i < parsed.SetCipherKey.ElementCount && i < Capacity; ++i) {
            const WDI_SET_ADD_CIPHER_KEYS_CONTAINER &k = parsed.SetCipherKey.pElements[i];
            CEN_WDI_KEY_DESC &d = Keys[i];
            d.Cipher = (ULONG)k.CipherKeyTypeInfo.CipherAlgorithm;
            d.Type = (ULONG)k.CipherKeyTypeInfo.KeyType;
            d.Index = k.Optional.CipherKeyID_IsPresent ? k.CipherKeyID.CipherKeyID : MAXULONG;
            d.Length = KeyDataLength(k, d.Cipher);
            d.Ccmp = d.Cipher == WDI_CIPHER_ALGO_CCMP;
            d.Pairwise = d.Type == WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY;
            d.Group = d.Type == WDI_CIPHER_KEY_TYPE_GROUP_KEY;
            d.PeerPresent = k.Optional.PeerMacAddress_IsPresent ? TRUE : FALSE;
            if (d.PeerPresent) RtlCopyMemory(d.Peer, k.PeerMacAddress.Address, 6);
            /* Only a 16-byte CCMP key can be installed (CxAddCipherKeys rejects
             * every other cipher and length before the seam), so only that blob
             * is copied. The parser's own storage is scrubbed below; this copy
             * is scrubbed by the caller after the install attempt. */
            if (d.Ccmp && d.Length == 16) {
                const WDI_PRIVATE_BYTE_BLOB *blob = KeyBlobFor(k, d.Cipher);
                if (blob && blob->pElements && blob->ElementCount == 16) {
                    RtlCopyMemory(d.Key, blob->pElements, 16);
                    d.KeyPresent = TRUE;
                }
            }
        }
    }
    ScrubKeys(parsed);
    CleanupParsedWdiSetAddCipherKeysToIhv(&parsed);
    return status;
}

extern "C" NTSTATUS WifiWdiInspectDeleteCipherKeys(const UCHAR *Message, ULONG Length, ULONG PeerVersion,
                                                   ULONG *Count) {
    if (!Message || !Count || Length < sizeof(WDI_MESSAGE_HEADER) || Length > 4096 || !PeerOk(PeerVersion))
        return STATUS_INVALID_PARAMETER;
    *Count = 0;
    WDI_SET_DELETE_CIPHER_KEYS_PARAMETERS parsed;
    TLV_CONTEXT context = {0, PeerVersion};
    NDIS_STATUS result = ParseWdiSetDeleteCipherKeysToIhv(Length - sizeof(WDI_MESSAGE_HEADER),
                                                          Message + sizeof(WDI_MESSAGE_HEADER), &context, &parsed);
    if (result != NDIS_STATUS_SUCCESS)
        return STATUS_INVALID_PARAMETER;
    *Count = parsed.CipherKeyInfo.ElementCount;
    CleanupParsedWdiSetDeleteCipherKeysToIhv(&parsed);
    return STATUS_SUCCESS;
}

extern "C" NTSTATUS WifiWdiParseDefaultKeyId(const UCHAR *Message, ULONG Length, ULONG PeerVersion, ULONG *KeyId) {
    if (!Message || !KeyId || Length < sizeof(WDI_MESSAGE_HEADER) || Length > 4096 || !PeerOk(PeerVersion))
        return STATUS_INVALID_PARAMETER;
    WDI_SET_DEFAULT_KEY_ID_PARAMETERS parsed;
    TLV_CONTEXT context = {0, PeerVersion};
    NDIS_STATUS result = ParseWdiSetDefaultKeyIdToIhv(Length - sizeof(WDI_MESSAGE_HEADER),
                                                      Message + sizeof(WDI_MESSAGE_HEADER), &context, &parsed);
    if (result != NDIS_STATUS_SUCCESS)
        return STATUS_INVALID_PARAMETER;
    *KeyId = parsed.DefaultKeyIdParameters.KeyID;
    CleanupParsedWdiSetDefaultKeyIdToIhv(&parsed);
    return STATUS_SUCCESS;
}

extern "C" NTSTATUS WifiWdiInspectPrivacyExemption(const UCHAR *Message, ULONG Length, ULONG PeerVersion,
                                                   ULONG *Entries, ULONG *Action, ULONG *PacketType) {
    if (!Message || !Entries || !Action || !PacketType || Length < sizeof(WDI_MESSAGE_HEADER) || Length > 4096 ||
        !PeerOk(PeerVersion))
        return STATUS_INVALID_PARAMETER;
    *Entries = 0;
    *Action = *PacketType = MAXULONG;
    WDI_SET_PRIVACY_EXEMPTION_LIST_PARAMETERS parsed;
    TLV_CONTEXT context = {0, PeerVersion};
    NDIS_STATUS result = ParseWdiSetPrivacyExemptionListToIhv(Length - sizeof(WDI_MESSAGE_HEADER),
                                                              Message + sizeof(WDI_MESSAGE_HEADER), &context, &parsed);
    if (result != NDIS_STATUS_SUCCESS)
        return STATUS_INVALID_PARAMETER;
    if (parsed.Optional.PrivacyExemptionEntry_IsPresent) {
        *Entries = parsed.PrivacyExemptionEntry.ElementCount;
        for (UINT32 i = 0; i < parsed.PrivacyExemptionEntry.ElementCount; ++i) {
            const WDI_PRIVACY_EXEMPTION_LIST_CONTAINER &e = parsed.PrivacyExemptionEntry.pElements[i];
            /* The WDK documents EtherType in big-endian order; either byte order
             * is matched because this only feeds the diagnostic record. */
            if (e.EtherType == 0x8e88 || e.EtherType == 0x888e) {
                *Action = (ULONG)e.ExemptionActionType;
                *PacketType = (ULONG)e.ExemptionPacketType;
                break;
            }
        }
    }
    CleanupParsedWdiSetPrivacyExemptionListToIhv(&parsed);
    return STATUS_SUCCESS;
}

static NTSTATUS Finish(NDIS_STATUS Status, USHORT PortId, UCHAR **Message) {
    if (Status != NDIS_STATUS_SUCCESS) {
        *Message = nullptr;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    WDI_MESSAGE_HEADER header = {PortId, 0, NDIS_STATUS_SUCCESS, WDI_TRANSACTION_ID_UNSOLICIT, 0};
    RtlCopyMemory(*Message, &header, sizeof(header));
    return STATUS_SUCCESS;
}

extern "C" NTSTATUS WifiWdiEncodeAssociation(const CEN_WDI_ASSOCIATION *A, USHORT PortId, ULONG PeerVersion,
                                             UCHAR **Message, ULONG *Length) {
    const ULONG macHeader = 24;
    if (!Message || !Length)
        return STATUS_INVALID_PARAMETER;
    *Message = nullptr;
    *Length = 0;
    if (!A || !PeerOk(PeerVersion) || PortId == WDI_PORT_ID_ADAPTER || A->Band > 1 ||
        (!A->Frame && A->FrameLength) || (A->Frame && (A->FrameLength < macHeader + 12 || A->FrameLength > 4096)) ||
        (!A->Request && A->RequestLength) || (A->Request && (A->RequestLength < 4 || A->RequestLength > 4096)))
        return STATUS_INVALID_PARAMETER;
    if (A->Frame) {
        USHORT fc = (USHORT)A->Frame[0] | ((USHORT)A->Frame[1] << 8);
        BOOLEAN isProbe = (fc & 0xff) == 0x50;
        if (((fc & 0xff) != 0x80 && !isProbe) || (fc & 0xc700) || (!!A->ProbeResponse != isProbe))
            return STATUS_INVALID_PARAMETER;
    }
    static const WDI_PHY_TYPE phy24[] = {WDI_PHY_TYPE_HT};
    static const WDI_PHY_TYPE phy5[] = {WDI_PHY_TYPE_VHT};
    WDI_ASSOCIATION_RESULT_CONTAINER entry;
    WDI_INDICATION_ASSOCIATION_RESULT_LIST list;
    TLV_CONTEXT context = {0, PeerVersion};
    RtlCopyMemory(entry.BSSID.Address, A->Bssid, 6);
    WDI_ASSOCIATION_RESULT_PARAMETERS &p = entry.AssociationResultParameters;
    p.AssociationStatus = A->Success ? WDI_ASSOC_STATUS_SUCCESS : (WDI_ASSOC_STATUS)A->Status;
    p.StatusCode = A->StatusCode;
    p.ReAssociation = FALSE;
    /* RSNA (802.1X) makes WlanSvc run EAP over EAPOL before the 4-way
     * handshake; RSNA_PSK runs the 4-way handshake alone. */
    const bool open = A->AuthAlgorithm == WDI_AUTH_ALGO_80211_OPEN;
    p.AuthAlgorithm = open ? WDI_AUTH_ALGO_80211_OPEN
                      : A->AuthAlgorithm == WDI_AUTH_ALGO_RSNA ? WDI_AUTH_ALGO_RSNA : WDI_AUTH_ALGO_RSNA_PSK;
    p.UnicastCipherAlgorithm = open ? WDI_CIPHER_ALGO_NONE : WDI_CIPHER_ALGO_CCMP;
    p.MulticastDataCipherAlgorithm = open ? WDI_CIPHER_ALGO_NONE : WDI_CIPHER_ALGO_CCMP;
    p.MulticastMgmtCipherAlgorithm = A->Pmf ? WDI_CIPHER_ALGO_BIP : WDI_CIPHER_ALGO_NONE;
    p.FourAddressSupported = FALSE;
    /* Connect command 131072 is keyless (spec 3.2): the firmware runs no
     * handshake. PortAuthorized FALSE makes WlanSvc run the RSNA 4-way handshake
     * itself over the driver's EAPOL-only gate; no key is active yet. */
    p.PortAuthorized = A->Success && A->PortAuthorized ? TRUE : FALSE;
    p.WMMQoSEnabled = A->Success ? TRUE : FALSE;
    p.DSInfo = WDI_DS_UNKNOWN;
    p.BandID = BandToWdi(A->Band);
    p.IHVAssociationStatus = A->Success ? 0 : A->StatusCode;
    if (A->Frame) {
        entry.Optional.BeaconProbeResponse_IsPresent = TRUE;
        entry.BeaconProbeResponse.ElementCount = A->FrameLength - macHeader;
        entry.BeaconProbeResponse.pElements = const_cast<UCHAR *>(A->Frame + macHeader);
        entry.BeaconProbeResponse.MemoryInternallyAllocated = FALSE;
    }
    if (A->Request) {
        entry.Optional.AssociationRequestFrame_IsPresent = TRUE;
        entry.AssociationRequestFrame.ElementCount = A->RequestLength;
        entry.AssociationRequestFrame.pElements = const_cast<UCHAR *>(A->Request);
        entry.AssociationRequestFrame.MemoryInternallyAllocated = FALSE;
    }
    WDI_PHY_TYPE active[1] = {A->Band ? phy5[0] : phy24[0]};
    if (A->Phy == WDI_PHY_TYPE_HT || A->Phy == WDI_PHY_TYPE_VHT || A->Phy == WDI_PHY_TYPE_HE ||
        A->Phy == WDI_PHY_TYPE_EHT)
        active[0] = (WDI_PHY_TYPE)A->Phy;
    entry.ActivePhyTypeList.ElementCount = 1;
    entry.ActivePhyTypeList.pElements = active;
    entry.ActivePhyTypeList.MemoryInternallyAllocated = FALSE;
    list.AssociationResults.ElementCount = 1;
    list.AssociationResults.pElements = &entry;
    list.AssociationResults.MemoryInternallyAllocated = FALSE;
    NDIS_STATUS status = GenerateWdiIndicationAssociationResultFromIhv(&list, sizeof(WDI_MESSAGE_HEADER),
                                                                       &context, Length, Message);
    /* Detach caller-owned storage before the destructors run. */
    entry.BeaconProbeResponse.pElements = nullptr; entry.BeaconProbeResponse.ElementCount = 0;
    entry.AssociationRequestFrame.pElements = nullptr; entry.AssociationRequestFrame.ElementCount = 0;
    entry.ActivePhyTypeList.pElements = nullptr; entry.ActivePhyTypeList.ElementCount = 0;
    list.AssociationResults.pElements = nullptr; list.AssociationResults.ElementCount = 0;
    return Finish(status, PortId, Message);
}

extern "C" NTSTATUS WifiWdiEncodeLinkState(const CEN_WDI_LINK_STATE *L, USHORT PortId, ULONG PeerVersion,
                                           UCHAR **Message, ULONG *Length) {
    if (!Message || !Length)
        return STATUS_INVALID_PARAMETER;
    *Message = nullptr;
    *Length = 0;
    if (!L || !PeerOk(PeerVersion) || PortId == WDI_PORT_ID_ADAPTER || L->Band > 1 || L->Quality > 100 ||
        !L->Channel || !L->BandwidthMhz)
        return STATUS_INVALID_PARAMETER;
    WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS link;
    WDI_LINK_INFO_CONTAINER info;
    TLV_CONTEXT context = {0, PeerVersion};
    RtlCopyMemory(link.LinkStateChangeParameters.PeerMACAddress.Address, L->Peer, 6);
    link.LinkStateChangeParameters.TxLinkSpeed = L->TxKbps;
    link.LinkStateChangeParameters.RxLinkSpeed = L->RxKbps;
    link.LinkStateChangeParameters.LinkQuality = L->Quality;
    info.LinkID = 0;
    RtlCopyMemory(info.LocalLinkMACAddress.Address, L->LocalAddress, 6);
    RtlCopyMemory(info.PeerLinkMACAddress.Address, L->Peer, 6);
    info.ChannelNumber = L->Channel;
    info.BandId = BandToWdi(L->Band);
    info.RSSI = L->Rssi;
    info.Bandwidth = L->BandwidthMhz;
    info.TxMCS = L->TxMcs;
    info.RxMCS = L->RxMcs;
    link.LinkInfo.ElementCount = 1;
    link.LinkInfo.pElements = &info;
    link.LinkInfo.MemoryInternallyAllocated = FALSE;
    NDIS_STATUS status = GenerateWdiIndicationLinkStateChangeFromIhv(&link, sizeof(WDI_MESSAGE_HEADER), &context,
                                                                     Length, Message);
    link.LinkInfo.pElements = nullptr; link.LinkInfo.ElementCount = 0;
    return Finish(status, PortId, Message);
}

extern "C" NTSTATUS WifiWdiEncodeDisassociation(const UCHAR Peer[6], ULONG Reason, USHORT PortId,
                                                ULONG PeerVersion, UCHAR **Message, ULONG *Length) {
    if (!Message || !Length)
        return STATUS_INVALID_PARAMETER;
    *Message = nullptr;
    *Length = 0;
    if (!Peer || !PeerOk(PeerVersion) || PortId == WDI_PORT_ID_ADAPTER)
        return STATUS_INVALID_PARAMETER;
    WDI_INDICATION_DISASSOCIATION_PARAMETERS d;
    TLV_CONTEXT context = {0, PeerVersion};
    RtlCopyMemory(d.DisconnectIndicationParameters.MacAddress.Address, Peer, 6);
    d.DisconnectIndicationParameters.DisassociationWABIReason = (WDI_ASSOC_STATUS)Reason;
    d.Optional.NeedPeerStateCleanup_IsPresent = TRUE;
    d.NeedPeerStateCleanup = 0;
    return Finish(GenerateWdiIndicationDisassociationFromIhv(&d, sizeof(WDI_MESSAGE_HEADER), &context,
                                                             Length, Message), PortId, Message);
}

extern "C" NTSTATUS WifiWdiEncodeStatistics(const CEN_WDI_STATISTICS *S, ULONG PeerVersion, UCHAR **Message,
                                            ULONG *Length) {
    if (!S || !Message || !Length || !PeerOk(PeerVersion))
        return STATUS_INVALID_PARAMETER;
    WDI_MAC_STATISTICS_PARAMETERS mac;
    WDI_PHY_STATISTICS_PARAMETERS phy;
    WDI_GET_STATISTICS_PARAMETERS stats;
    TLV_CONTEXT context = {0, PeerVersion};
    RtlZeroMemory(&mac, sizeof(mac));
    RtlZeroMemory(&phy, sizeof(phy));
    RtlCopyMemory(mac.MACAddress.Address, S->Peer, 6);
    mac.TransmittedFrameCount = S->TxFrames;
    mac.ReceivedFrameCount = S->RxFrames;
    phy.PhyType = S->Phy ? static_cast<WDI_PHY_TYPE>(S->Phy) : WDI_PHY_TYPE_VHT;
    phy.TransmittedFrameCount = S->TxFrames;
    phy.ReceivedFrameCount = S->RxFrames;
    phy.FailedCount = S->TxFailed;
    stats.PeerMACStatistics.ElementCount = 1;
    stats.PeerMACStatistics.pElements = &mac;
    stats.PeerMACStatistics.MemoryInternallyAllocated = FALSE;
    stats.PhyStatistics.ElementCount = 1;
    stats.PhyStatistics.pElements = &phy;
    stats.PhyStatistics.MemoryInternallyAllocated = FALSE;
    NDIS_STATUS status = GenerateWdiGetStatisticsFromIhv(&stats, sizeof(WDI_MESSAGE_HEADER), &context, Length, Message);
    stats.PeerMACStatistics.pElements = nullptr; stats.PeerMACStatistics.ElementCount = 0;
    stats.PhyStatistics.pElements = nullptr; stats.PhyStatistics.ElementCount = 0;
    return Finish(status, 0, Message);
}

extern "C" NTSTATUS WifiWdiEncodeAutoPowerSave(ULONG PeerVersion, UCHAR **Message, ULONG *Length) {
    if (!Message || !Length || !PeerOk(PeerVersion))
        return STATUS_INVALID_PARAMETER;
    WDI_GET_AUTO_POWER_SAVE_RESULTS r;
    TLV_CONTEXT context = {0, PeerVersion};
    RtlZeroMemory(&r.AutoPowerSaveParameters, sizeof(r.AutoPowerSaveParameters));
    r.AutoPowerSaveParameters.EnableAutoPSM = 0; /* power save is disabled at radio start (command 7 mode 3) */
    r.AutoPowerSaveParameters.BeaconInterval = 102;
    r.AutoPowerSaveParameters.ListenInterval = 1;
    r.AutoPowerSaveParameters.ListenIntervalInDx = 255;
    return Finish(GenerateWdiGetAutoPowerSaveFromIhv(&r, sizeof(WDI_MESSAGE_HEADER), &context, Length, Message),
                  0, Message);
}

extern "C" NTSTATUS WifiWdiEncodeRadioStatus(BOOLEAN On, ULONG PeerVersion, UCHAR **Message, ULONG *Length) {
    if (!Message || !Length || !PeerOk(PeerVersion))
        return STATUS_INVALID_PARAMETER;
    WDI_INDICATION_RADIO_STATUS_PARAMETERS r;
    TLV_CONTEXT context = {0, PeerVersion};
    r.RadioState.HardwareState = TRUE;
    r.RadioState.SoftwareState = On ? TRUE : FALSE;
    return Finish(GenerateWdiIndicationRadioStatusFromIhv(&r, sizeof(WDI_MESSAGE_HEADER), &context, Length, Message),
                  WDI_PORT_ID_ADAPTER, Message);
}

extern "C" NTSTATUS WifiWdiEncodeCompletion(USHORT MessageId, USHORT PortId, ULONG TransactionId, ULONG Status,
                                            ULONG PeerVersion, UCHAR **Message, ULONG *Length) {
    TLV_CONTEXT context = {0, PeerVersion};
    NDIS_STATUS status;
    if (!Message || !Length)
        return STATUS_INVALID_PARAMETER;
    *Message = nullptr;
    *Length = 0;
    if (!TransactionId || !PeerOk(PeerVersion) ||
        (PortId == WDI_PORT_ID_ADAPTER && MessageId != WDI_INDICATION_SET_RADIO_STATE_COMPLETE))
        return STATUS_INVALID_PARAMETER;
    switch (MessageId) {
    case WDI_INDICATION_SET_RADIO_STATE_COMPLETE:
        status = GenerateWdiIndicationSetRadioStateCompleteFromIhv(nullptr, sizeof(WDI_MESSAGE_HEADER),
                                                                  &context, Length, Message);
        break;
    case WDI_INDICATION_CONNECT_COMPLETE:
        status = GenerateWdiIndicationConnectCompleteFromIhv(nullptr, sizeof(WDI_MESSAGE_HEADER),
                                                            &context, Length, Message);
        break;
    case WDI_INDICATION_DISCONNECT_COMPLETE:
        status = GenerateWdiIndicationDisconnectCompleteFromIhv(nullptr, sizeof(WDI_MESSAGE_HEADER),
                                                                &context, Length, Message);
        break;
    case WDI_INDICATION_DOT11_RESET_COMPLETE:
        status = GenerateWdiIndicationDot11ResetCompleteFromIhv(nullptr, sizeof(WDI_MESSAGE_HEADER),
                                                                &context, Length, Message);
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }
    if (status != NDIS_STATUS_SUCCESS) {
        *Message = nullptr;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    /* Task completions must carry the M1's transaction id, unlike unsolicited
     * indications, whose header keeps WDI_TRANSACTION_ID_UNSOLICIT. */
    WDI_MESSAGE_HEADER header = {PortId, 0, (NDIS_STATUS)Status, TransactionId, 0};
    RtlCopyMemory(*Message, &header, sizeof(header));
    return STATUS_SUCCESS;
}

extern "C" VOID WifiWdiFree(UCHAR *Message) {
    if (Message) FreeGenerated(Message);
}
