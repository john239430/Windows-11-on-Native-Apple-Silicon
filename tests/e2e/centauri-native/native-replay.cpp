/* SPDX-License-Identifier: MIT */
/* Scenarios for the native-connect replay. Every check line carries the
 * FAILURE-MODES.md ids it shows ("infra" for rig self-checks). Windows-side
 * inputs are generated with the WDK TLV generators and outputs are decoded
 * with the WDK FromIhv parsers; firmware-side inputs come from the scripted
 * model in native-radio.c. Expected firmware bytes are built here from the
 * written layout, never by calling driver code. Record slot numbers follow the
 * documented AppleCentauriWifiConnectV2 / AppleCentauriWifiPortV1 layouts. */
#include <ntddk.h>
#define NDIS_MINIPORT_DRIVER 1
#define NDIS680_MINIPORT 1
#define NDIS_WDM 1
// WDK dependency order is significant.
#include <ndis.h>

#include <dot11wificxintf.h>
#include <dot11wificxtypes.hpp>

#include <TlvGeneratorParser.hpp>
#include "native.h"

static const UCHAR ApBssid[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0xa1};
static const UCHAR OpenBssid[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0xb2};
static const UCHAR LongBssid[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0xc3};
static const UCHAR UnknownBssid[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0xd4};
static const UCHAR StaAddress[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const char ApSsid[] = "N1Native";
static const char OpenSsid[] = "N1Open";
static const char LongSsid[] = "N1-thirty-two-byte-ssid-for-A5!!";
static const USHORT Port = 3;
/* Synthetic key patterns: invented test bytes, not derived from any network. */
static const UCHAR PairwiseKey[16] = {0xa5, 0x5a, 0xc3, 0x3c, 0x96, 0x69, 0x0f, 0xf0,
                                      0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf1};
static const UCHAR GroupKey[32] = {0x5c, 0xa7, 0x3e, 0xd1, 0x48, 0xb6, 0x2f, 0x91, 0x7d, 0xe4, 0x13, 0x8a,
                                   0x66, 0xf9, 0x21, 0xcb, 0x9e, 0x07, 0x54, 0xba, 0x3a, 0xd5, 0x71, 0xec,
                                   0x08, 0x9f, 0x46, 0xe1, 0x2c, 0xb3, 0x6a, 0xf7};

enum {
    P_GATE = 1, P_ASSOCS, P_CLOSES, P_EAPOL_RX, P_EAPOL_RX_LEN, P_EAPOL_RX_FOOTER, P_OTHER_RX_FOOTER, P_EAPOL_RX_FULL,
    P_EAPOL_RX_CLOSED, P_GATE_RX_DROP, P_GATE_TX_DROP, P_EAPOL_TX_ACCEPT, P_EAPOL_TX_POSTED, P_EAPOL_TX_DONE,
    P_EAPOL_TX_FAILED, P_EAPOL_TX_STATUS, P_EAPOL_TX_LEN, P_EAPOL_TX_BAD, P_TX_STALE, P_KEY_MSGS, P_KEYS,
    P_KEY_CIPHER, P_KEY_TYPE, P_KEY_INDEX, P_KEY_LEN, P_KEY_STATUS, P_DELETE, P_DEFAULT, P_DEFAULT_ID, P_EXEMPT_N,
    P_EXEMPT_ACTION, P_EXEMPT_TYPE,
    /* 33-36 existed in the driver but were never named here: milliseconds from
     * association to first EAPOL received, first TX accepted, first TX done and
     * first key message. Naming them keeps the key-install slots at 37-40. */
    P_FIRST_RX, P_FIRST_TX_ACCEPT, P_FIRST_TX_DONE, P_FIRST_KEY_MS,
    P_PRIVACY_CMD, P_PRIVACY_STATUS, P_HOST_AUTH, P_KEYS_INSTALLED, P_WORDS = 41
};
enum {
    C_STATUS = 1, C_REPLY, C_ASSOC_N, C_ASSOC_ST, C_DONE = 8, C_DONE_ST, C_DISC, C_ASSOC_MS, C_TR25, C_TR25_MS,
    C_GATE, C_COUNTRY, C_FAULTED, C_WORDS
};
static const char PortName[] = "AppleCentauriWifiPortV1";
static const char ConnectName[] = "AppleCentauriWifiConnectV2";
static ULONG Tid = 0x1000;

static void Scenario(const char *Name) {
    ReplayPrint("SCENARIO ");
    ReplayPrint(Name);
    ReplayPrint("\n");
}

/* ------------------------------------------------------------ frames */
static ULONG EthHeader(UCHAR *F, BOOLEAN FromAp) {
    memcpy(F, FromAp ? StaAddress : ApBssid, 6);
    memcpy(F + 6, FromAp ? ApBssid : StaAddress, 6);
    return 12;
}
static ULONG EapolBody(UCHAR *F, UCHAR Tag) {
    static const UCHAR head[] = {0x02, 0x03, 0x00, 0x5f, 0x02, 0x00, 0x8a, 0x00, 0x10};
    memcpy(F, head, sizeof(head));
    for (ULONG i = sizeof(head); i < 99; ++i) F[i] = (UCHAR)(Tag + i * 7);
    return 99;
}
static ULONG Eapol(UCHAR *F, BOOLEAN FromAp, UCHAR Tag) {
    ULONG n = EthHeader(F, FromAp);
    F[n++] = 0x88; F[n++] = 0x8e;
    return n + EapolBody(F + n, Tag);
}
static ULONG Ipv4(UCHAR *F, BOOLEAN FromAp, UCHAR Tag) {
    ULONG n = EthHeader(F, FromAp);
    F[n++] = 0x08; F[n++] = 0x00;
    for (ULONG i = 0; i < 46; ++i) F[n++] = (UCHAR)(i == 0 ? 0x45 : Tag ^ (UCHAR)i);
    return n;
}
static ULONG VlanEapol(UCHAR *F, BOOLEAN FromAp, UCHAR Tag) {
    ULONG n = EthHeader(F, FromAp);
    F[n++] = 0x81; F[n++] = 0x00; F[n++] = 0x00; F[n++] = 0x07; F[n++] = 0x88; F[n++] = 0x8e;
    return n + EapolBody(F + n, Tag);
}
static ULONG SnapEapol(UCHAR *F, BOOLEAN FromAp, UCHAR Tag) {
    ULONG n = EthHeader(F, FromAp);
    /* Non-RFC1042 OUI (00:00:01) so 802.11 LLC/SNAP unwrapping does not promote
     * it to Ethernet II EtherType 0x888e. */
    static const UCHAR snap[] = {0x00, 0x6b, 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x01, 0x88, 0x8e};
    memcpy(F + n, snap, sizeof(snap));
    n += sizeof(snap);
    return n + EapolBody(F + n, Tag);
}

/* ------------------------------------------------------------ WDI M1 */
static UCHAR *Stamp(UCHAR *Data, USHORT PortId, ULONG Transaction) {
    if (!Data) return NULL;
    WDI_MESSAGE_HEADER h = {PortId, 0, 0, Transaction, 0};
    memcpy(Data, &h, sizeof(h));
    return Data;
}
static UCHAR *ScanM1(ULONG *Size, ULONG Transaction) {
    WDI_SCAN_PARAMETERS p;
    TLV_CONTEXT c = {0, WDI_VERSION_LATEST};
    WDI_SSID ssid;
    memset(p.BSSID.Address, 0xff, 6);
    p.ScanModeParameters.ScanRepeatCount = 1;
    p.ScanModeParameters.AllowedScanType = WDI_SCAN_TYPE_AUTO;
    p.ScanModeParameters.LiveUpdatesNeeded = 1;
    p.DwellTime.MaximumScanTime = 30000;
    p.SSIDList.ElementCount = 1;
    p.SSIDList.pElements = &ssid;
    p.SSIDList.MemoryInternallyAllocated = FALSE;
    UCHAR *data = NULL;
    NDIS_STATUS s = GenerateWdiTaskScanToIhv(&p, sizeof(WDI_MESSAGE_HEADER), &c, Size, &data);
    p.SSIDList.pElements = NULL;
    p.SSIDList.ElementCount = 0;
    return s == NDIS_STATUS_SUCCESS ? Stamp(data, Port, Transaction) : NULL;
}
struct ConnectSpec {
    const UCHAR *Bssid;
    UCHAR Channel;
    WDI_BAND_ID Band;
    const char *Ssid;
    ULONG SsidLength;
    WDI_AUTH_ALGORITHM Auth;
    WDI_CIPHER_ALGORITHM Cipher;
    BOOLEAN Mfp;
};
static ConnectSpec Wpa2(void) {
    ConnectSpec s = {ApBssid, 36, WDI_BAND_ID_5000, ApSsid, sizeof(ApSsid) - 1, WDI_AUTH_ALGO_RSNA_PSK,
                     WDI_CIPHER_ALGO_CCMP, FALSE};
    return s;
}
static UCHAR *ConnectM1(ULONG *Size, const ConnectSpec &S, USHORT PortId, ULONG Transaction) {
    WDI_TASK_CONNECT_PARAMETERS cp;
    WDI_SSID ssid;
    UCHAR ssidBytes[40];
    WDI_AUTH_ALGORITHM auths[] = {S.Auth};
    WDI_CIPHER_ALGORITHM ciphers[] = {S.Cipher};
    WDI_CONNECT_BSS_ENTRY_CONTAINER preferred[1];
    TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
    UCHAR *wire = NULL;
    memcpy(ssidBytes, S.Ssid, S.SsidLength);
    ssid.pElements = ssidBytes;
    ssid.ElementCount = S.SsidLength;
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
    cp.ConnectParameters.ConnectionSettings.MFPEnabled = S.Mfp ? 1 : 0;
    memcpy(preferred[0].BSSID.Address, S.Bssid, 6);
    preferred[0].SignalInfo.RSSI = -48;
    preferred[0].ChannelInfo.ChannelNumber = S.Channel;
    preferred[0].ChannelInfo.BandId = S.Band;
    cp.PreferredBSSEntryList.pElements = preferred;
    cp.PreferredBSSEntryList.ElementCount = 1;
    cp.PreferredBSSEntryList.MemoryInternallyAllocated = FALSE;
    NDIS_STATUS gs = GenerateWdiTaskConnectToIhv(&cp, sizeof(WDI_MESSAGE_HEADER), &ctx, Size, &wire);
    cp.ConnectParameters.SSIDList.pElements = NULL;
    cp.ConnectParameters.SSIDList.ElementCount = 0;
    cp.ConnectParameters.AuthenticationAlgorithms.pElements = NULL;
    cp.ConnectParameters.AuthenticationAlgorithms.ElementCount = 0;
    cp.ConnectParameters.UnicastCipherAlgorithms.pElements = NULL;
    cp.ConnectParameters.UnicastCipherAlgorithms.ElementCount = 0;
    cp.ConnectParameters.MulticastCipherAlgorithms.pElements = NULL;
    cp.ConnectParameters.MulticastCipherAlgorithms.ElementCount = 0;
    cp.PreferredBSSEntryList.pElements = NULL;
    cp.PreferredBSSEntryList.ElementCount = 0;
    ssid.pElements = NULL;
    ssid.ElementCount = 0;
    return gs == NDIS_STATUS_SUCCESS ? Stamp(wire, PortId, Transaction) : NULL;
}
static UCHAR *DisconnectM1(ULONG *Size, ULONG Transaction) {
    WDI_TASK_DISCONNECT_PARAMETERS d;
    TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
    UCHAR *wire = NULL;
    memcpy(d.DisconnectParameters.MacAddress.Address, ApBssid, 6);
    d.DisconnectParameters.Disassociation80211Reason = 3;
    NDIS_STATUS s = GenerateWdiTaskDisconnectToIhv(&d, sizeof(WDI_MESSAGE_HEADER), &ctx, Size, &wire);
    return s == NDIS_STATUS_SUCCESS ? Stamp(wire, Port, Transaction) : NULL;
}
static UCHAR *ResetM1(ULONG *Size, ULONG Transaction) {
    WDI_TASK_DOT11_RESET_PARAMETERS r;
    TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
    UCHAR *wire = NULL;
    r.Dot11ResetParameters.SetDefaultMIB = 1;
    NDIS_STATUS s = GenerateWdiTaskDot11ResetToIhv(&r, sizeof(WDI_MESSAGE_HEADER), &ctx, Size, &wire);
    return s == NDIS_STATUS_SUCCESS ? Stamp(wire, Port, Transaction) : NULL;
}
static UCHAR *AbortM1(ULONG *Size, ULONG Transaction, ULONG Original) {
    WDI_TASK_ABORT_PARAMETERS a;
    TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
    UCHAR *wire = NULL;
    a.CancelParameters.OriginalTaskOID = OID_WDI_TASK_CONNECT;
    a.CancelParameters.OriginalTransactionId = Original;
    a.CancelParameters.OriginalPortId = Port;
    NDIS_STATUS s = GenerateWdiAbortTaskToIhv(&a, sizeof(WDI_MESSAGE_HEADER), &ctx, Size, &wire);
    return s == NDIS_STATUS_SUCCESS ? Stamp(wire, Port, Transaction) : NULL;
}
static UCHAR *RadioM1(ULONG *Size, ULONG Transaction, BOOLEAN On) {
    WDI_SET_RADIO_STATE_PARAMETERS r;
    TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
    UCHAR *wire = NULL;
    r.SoftwareRadioState = On ? 1 : 0;
    NDIS_STATUS s = GenerateWdiTaskSetRadioStateToIhv(&r, sizeof(WDI_MESSAGE_HEADER), &ctx, Size, &wire);
    return s == NDIS_STATUS_SUCCESS ? Stamp(wire, WDI_PORT_ID_ADAPTER, Transaction) : NULL;
}
static UCHAR *ExemptionM1(ULONG *Size, ULONG Transaction) {
    WDI_SET_PRIVACY_EXEMPTION_LIST_PARAMETERS e;
    WDI_PRIVACY_EXEMPTION_LIST_CONTAINER entry;
    TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
    UCHAR *wire = NULL;
    entry.EtherType = 0x8e88; /* 0x888e in network byte order */
    entry.ExemptionActionType = WDI_EXEMPT_ALWAYS;
    entry.ExemptionPacketType = WDI_EXEMPT_PACKET_TYPE_BOTH;
    e.Optional.PrivacyExemptionEntry_IsPresent = TRUE;
    e.PrivacyExemptionEntry.pElements = &entry;
    e.PrivacyExemptionEntry.ElementCount = 1;
    e.PrivacyExemptionEntry.MemoryInternallyAllocated = FALSE;
    NDIS_STATUS s = GenerateWdiSetPrivacyExemptionListToIhv(&e, sizeof(WDI_MESSAGE_HEADER), &ctx, Size, &wire);
    e.PrivacyExemptionEntry.pElements = NULL;
    e.PrivacyExemptionEntry.ElementCount = 0;
    return s == NDIS_STATUS_SUCCESS ? Stamp(wire, Port, Transaction) : NULL;
}
static UCHAR *DeleteKeysM1(ULONG *Size, ULONG Transaction) {
    WDI_SET_DELETE_CIPHER_KEYS_PARAMETERS d;
    WDI_SET_DELETE_CIPHER_KEYS_CONTAINER c;
    TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
    UCHAR *wire = NULL;
    c.Optional.PeerMacAddress_IsPresent = TRUE;
    memcpy(c.PeerMacAddress.Address, ApBssid, 6);
    c.CipherKeyTypeInfo.CipherAlgorithm = WDI_CIPHER_ALGO_CCMP;
    c.CipherKeyTypeInfo.Direction = WDI_CIPHER_KEY_DIRECTION_BOTH;
    c.CipherKeyTypeInfo.KeyType = WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY;
    d.CipherKeyInfo.pElements = &c;
    d.CipherKeyInfo.ElementCount = 1;
    d.CipherKeyInfo.MemoryInternallyAllocated = FALSE;
    NDIS_STATUS s = GenerateWdiSetDeleteCipherKeysToIhv(&d, sizeof(WDI_MESSAGE_HEADER), &ctx, Size, &wire);
    d.CipherKeyInfo.pElements = NULL;
    d.CipherKeyInfo.ElementCount = 0;
    return s == NDIS_STATUS_SUCCESS ? Stamp(wire, Port, Transaction) : NULL;
}
static UCHAR *DefaultKeyM1(ULONG *Size, ULONG Transaction, ULONG Id) {
    WDI_SET_DEFAULT_KEY_ID_PARAMETERS p;
    TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
    UCHAR *wire = NULL;
    p.DefaultKeyIdParameters.KeyID = Id;
    NDIS_STATUS s = GenerateWdiSetDefaultKeyIdToIhv(&p, sizeof(WDI_MESSAGE_HEADER), &ctx, Size, &wire);
    return s == NDIS_STATUS_SUCCESS ? Stamp(wire, Port, Transaction) : NULL;
}
struct KeySpec {
    WDI_CIPHER_ALGORITHM Cipher;
    WDI_CIPHER_KEY_TYPE Type;
    BOOLEAN Peer;
    const UCHAR *PeerAddress;
    BOOLEAN IdPresent;
    ULONG Id;
    const UCHAR *Key;
    ULONG Length;
};
static KeySpec Pairwise(void) {
    KeySpec k = {WDI_CIPHER_ALGO_CCMP, WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY, TRUE, ApBssid, TRUE, 0, PairwiseKey, 16};
    return k;
}
static KeySpec Group(ULONG Id) {
    KeySpec k = {WDI_CIPHER_ALGO_CCMP, WDI_CIPHER_KEY_TYPE_GROUP_KEY, FALSE, NULL, TRUE, Id, GroupKey, 16};
    return k;
}
static UCHAR *AddKeysM1(ULONG *Size, const KeySpec *Keys, ULONG Count, USHORT PortId, ULONG Transaction) {
    WDI_SET_ADD_CIPHER_KEYS_PARAMETERS p;
    WDI_SET_ADD_CIPHER_KEYS_CONTAINER c[2];
    TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
    UCHAR *wire = NULL;
    static const UCHAR mic[8] = {0x31, 0x42, 0x53, 0x64, 0x75, 0x86, 0x97, 0xa8};
    for (ULONG i = 0; i < Count && i < 2; ++i) {
        const KeySpec &k = Keys[i];
        c[i].Optional.PeerMacAddress_IsPresent = k.Peer;
        if (k.Peer) memcpy(c[i].PeerMacAddress.Address, k.PeerAddress, 6);
        c[i].Optional.CipherKeyID_IsPresent = k.IdPresent;
        c[i].CipherKeyID.CipherKeyID = k.Id;
        c[i].CipherKeyTypeInfo.CipherAlgorithm = k.Cipher;
        c[i].CipherKeyTypeInfo.Direction = WDI_CIPHER_KEY_DIRECTION_BOTH;
        c[i].CipherKeyTypeInfo.Static = 0;
        c[i].CipherKeyTypeInfo.KeyType = k.Type;
        WDI_PRIVATE_BYTE_BLOB *blob = NULL;
        switch (k.Cipher) {
        case WDI_CIPHER_ALGO_CCMP: c[i].Optional.CCMPKey_IsPresent = TRUE; blob = &c[i].CCMPKey; break;
        case WDI_CIPHER_ALGO_GCMP: c[i].Optional.GCMPKey_IsPresent = TRUE; blob = &c[i].GCMPKey; break;
        case WDI_CIPHER_ALGO_BIP: c[i].Optional.BIPKey_IsPresent = TRUE; blob = &c[i].BIPKey; break;
        case WDI_CIPHER_ALGO_TKIP:
            c[i].Optional.TKIPInfo_IsPresent = TRUE;
            blob = &c[i].TKIPInfo.TKIPKey;
            c[i].TKIPInfo.TKIPMIC.pElements = const_cast<UCHAR *>(mic);
            c[i].TKIPInfo.TKIPMIC.ElementCount = sizeof(mic);
            c[i].TKIPInfo.TKIPMIC.MemoryInternallyAllocated = FALSE;
            break;
        default: c[i].Optional.WEPKey_IsPresent = TRUE; blob = &c[i].WEPKey; break;
        }
        blob->pElements = const_cast<UCHAR *>(k.Key);
        blob->ElementCount = k.Length;
        blob->MemoryInternallyAllocated = FALSE;
    }
    p.SetCipherKey.pElements = c;
    p.SetCipherKey.ElementCount = Count;
    p.SetCipherKey.MemoryInternallyAllocated = FALSE;
    NDIS_STATUS s = GenerateWdiSetAddCipherKeysToIhv(&p, sizeof(WDI_MESSAGE_HEADER), &ctx, Size, &wire);
    for (ULONG i = 0; i < 2; ++i) {
        c[i].CCMPKey.pElements = c[i].GCMPKey.pElements = c[i].BIPKey.pElements = c[i].WEPKey.pElements = NULL;
        c[i].TKIPInfo.TKIPKey.pElements = c[i].TKIPInfo.TKIPMIC.pElements = NULL;
        c[i].CCMPKey.ElementCount = c[i].GCMPKey.ElementCount = c[i].BIPKey.ElementCount = 0;
        c[i].WEPKey.ElementCount = c[i].TKIPInfo.TKIPKey.ElementCount = c[i].TKIPInfo.TKIPMIC.ElementCount = 0;
    }
    p.SetCipherKey.pElements = NULL;
    p.SetCipherKey.ElementCount = 0;
    return s == NDIS_STATUS_SUCCESS ? Stamp(wire, PortId, Transaction) : NULL;
}
/* Sends a generated M1 and releases it. Key messages are zeroed first so the
 * pool holds no rig-side copy of the key pattern. */
/* Size is read through a pointer: the generator that fills it is evaluated in
 * the same argument list, in an unspecified order. */
static OS_REQUEST *Send(USHORT Id, UCHAR *M1, const ULONG *SizeOut) {
    ULONG Size = *SizeOut;
    if (!M1) {
        ReplayCheck("infra", FALSE, "WDK generator produced the request");
        return NULL;
    }
    OS_REQUEST *r = OsSend(Id, M1, Size);
    RtlSecureZeroMemory(M1, Size);
    FreeGenerated(M1);
    return r;
}
static NDIS_STATUS M3Status(const OS_REQUEST *R) {
    WDI_MESSAGE_HEADER h;
    memcpy(&h, R->M3, sizeof(h));
    return h.Status;
}

/* ------------------------------------------------------------ indications */
static WDI_MESSAGE_HEADER Header(const OS_INDICATION *I) {
    WDI_MESSAGE_HEADER h;
    memcpy(&h, I->Bytes, sizeof(h));
    return h;
}
struct Assoc {
    BOOLEAN Parsed, Success, Authorized, RequestPresent;
    UCHAR Bssid[6];
    ULONG RequestLength;
    UCHAR Request[512];
    WDI_MESSAGE_HEADER Hdr;
};
static Assoc ParseAssoc(LONG Index) {
    Assoc a = {};
    const OS_INDICATION *i = Index >= 0 ? OsIndication((ULONG)Index) : NULL;
    if (!i || i->Length < 16) return a;
    TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
    WDI_INDICATION_ASSOCIATION_RESULT_LIST list;
    a.Hdr = Header(i);
    if (ParseWdiIndicationAssociationResultFromIhv(i->Length - 16, i->Bytes + 16, &ctx, &list) != NDIS_STATUS_SUCCESS)
        return a;
    if (list.AssociationResults.ElementCount == 1) {
        auto &e = list.AssociationResults.pElements[0];
        a.Parsed = TRUE;
        a.Success = e.AssociationResultParameters.AssociationStatus == WDI_ASSOC_STATUS_SUCCESS;
        a.Authorized = e.AssociationResultParameters.PortAuthorized != 0;
        memcpy(a.Bssid, e.BSSID.Address, 6);
        a.RequestPresent = e.Optional.AssociationRequestFrame_IsPresent && e.AssociationRequestFrame.ElementCount;
        a.RequestLength = e.AssociationRequestFrame.ElementCount;
        if (a.RequestPresent && a.RequestLength <= sizeof(a.Request))
            memcpy(a.Request, e.AssociationRequestFrame.pElements, a.RequestLength);
    }
    CleanupParsedWdiIndicationAssociationResultFromIhv(&list);
    return a;
}
static BOOLEAN ParseDisassoc(LONG Index, UCHAR Peer[6]) {
    const OS_INDICATION *i = Index >= 0 ? OsIndication((ULONG)Index) : NULL;
    if (!i || i->Length < 16) return FALSE;
    TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
    WDI_INDICATION_DISASSOCIATION_PARAMETERS d;
    if (ParseWdiIndicationDisassociationFromIhv(i->Length - 16, i->Bytes + 16, &ctx, &d) != NDIS_STATUS_SUCCESS)
        return FALSE;
    memcpy(Peer, d.DisconnectIndicationParameters.MacAddress.Address, 6);
    CleanupParsedWdiIndicationDisassociationFromIhv(&d);
    return TRUE;
}
static BOOLEAN AnySuccessAssoc(ULONG From) {
    for (LONG i = OsFindIndication(WDI_INDICATION_ASSOCIATION_RESULT, From); i >= 0;
         i = OsFindIndication(WDI_INDICATION_ASSOCIATION_RESULT, (ULONG)i + 1))
        if (ParseAssoc(i).Success) return TRUE;
    return FALSE;
}

/* ------------------------------------------------------------ records */
static BOOLEAN PortWord(ULONG Slot, ULONG *Value) {
    const OS_RECORD *r = OsLastRecord(PortName);
    if (!r || r->Length != P_WORDS * 4 || Slot >= P_WORDS) return FALSE;
    *Value = r->Bytes[Slot * 4] | (r->Bytes[Slot * 4 + 1] << 8) | (r->Bytes[Slot * 4 + 2] << 16) |
             ((ULONG)r->Bytes[Slot * 4 + 3] << 24);
    return TRUE;
}
static ULONG PortSlot(ULONG Slot) {
    ULONG v = 0xdeadbeefu;
    return PortWord(Slot, &v) ? v : 0xdeadbeefu;
}
static ULONG ConnectSlot(ULONG Slot) {
    const OS_RECORD *r = OsLastRecord(ConnectName);
    if (!r || r->Length != C_WORDS * 4 || Slot >= C_WORDS) return 0xdeadbeefu;
    return r->Bytes[Slot * 4] | (r->Bytes[Slot * 4 + 1] << 8) | (r->Bytes[Slot * 4 + 2] << 16) |
           ((ULONG)r->Bytes[Slot * 4 + 3] << 24);
}
/* Windows sends privacy-exemption lists around connects; the driver rewrites
 * AppleCentauriWifiPortV1 for each, which makes the counters observable. */
static BOOLEAN ProbePort(void) {
    ULONG n = 0, size = 0;
    ULONG before = OsCountRecord(PortName);
    OS_REQUEST *r = Send(WDI_SET_PRIVACY_EXEMPTION_LIST, ExemptionM1(&size, ++Tid), &size);
    OsPump(2);
    UNREFERENCED_PARAMETER(n);
    return r && r->Completed && NT_SUCCESS(r->Status) && OsCountRecord(PortName) > before;
}

/* ------------------------------------------------------------ residue scans */
static UCHAR KeyIndex[256];
static const UCHAR *ScanKey;
static ULONG ScanRegion(const UCHAR *P, SIZE_T N) {
    ULONG hits = 0;
    for (SIZE_T i = 0; i + 8 <= N; ++i) {
        UCHAR k = KeyIndex[P[i]];
        if (k && k <= 9 && !memcmp(P + i, ScanKey + k - 1, 8)) ++hits;
    }
    return hits;
}
struct Residue {
    ULONG Window, Commands, Tx, Pool, Context, Records, Indications, Stack, Total;
};
/* Key bytes are allowed in exactly one place: the payload of the AciSetMasterKey
 * command the install writes (message +0x24, 16 bytes, per
 * N1-NATIVE-DRIVER-SPEC-ADDENDUM-A.md). Commands written before CommandFrom
 * belong to an earlier case and are deliberately not rescanned: the scan is
 * cumulative otherwise and a previous install would fail every later case. */
static const ULONG KeyCommand = 0x30000, KeyCommandKeyOffset = 0x24, KeyBytesOnWire = 16;
static Residue ScanEverything(const UCHAR *Key, ULONG CommandFrom = 0) {
    Residue r = {};
    memset(KeyIndex, 0, sizeof(KeyIndex));
    for (ULONG i = 0; i < 9; ++i) KeyIndex[Key[i]] = (UCHAR)(i + 1);
    ScanKey = Key;
    r.Window = ScanRegion(FwWindow(), FwWindowSize());
    for (ULONG i = CommandFrom; i < FwCommandCount(); ++i) {
        const FW_COMMAND *c = FwCommand(i);
        if (c->Id == KeyCommand && c->Size >= KeyCommandKeyOffset + KeyBytesOnWire)
            r.Commands += ScanRegion(c->Bytes, KeyCommandKeyOffset) +
                          ScanRegion(c->Bytes + KeyCommandKeyOffset + KeyBytesOnWire,
                                     c->Size - KeyCommandKeyOffset - KeyBytesOnWire);
        else
            r.Commands += ScanRegion(c->Bytes, c->Size);
    }
    for (ULONG i = 0; i < FwTxCount(); ++i) r.Tx += ScanRegion(FwTx(i)->Bytes, FwTx(i)->Length);
    r.Pool = ScanRegion(PoolBase(), PoolUsed());
    r.Context = ScanRegion(FwDeviceBytes(), FwDeviceSize());
    for (ULONG i = 0; i < OsRecordCount(); ++i) r.Records += ScanRegion(OsRecord(i)->Bytes, OsRecord(i)->Length);
    for (ULONG i = 0; i < OsIndicationCount(); ++i)
        r.Indications += ScanRegion(OsIndication(i)->Bytes, OsIndication(i)->Length);
    const UCHAR *sp = (const UCHAR *)(ULONG_PTR)ReplayStackPointer();
    r.Stack = ScanRegion(sp - 0x30000, 0x30000 - 0x400);
    r.Total = r.Window + r.Commands + r.Tx + r.Pool + r.Context + r.Records + r.Indications + r.Stack;
    if (r.Total) {
        static const char *names[] = {"window", "commands", "tx", "pool", "device-context", "records",
                                      "indications", "stack"};
        ULONG v[] = {r.Window, r.Commands, r.Tx, r.Pool, r.Context, r.Records, r.Indications, r.Stack};
        for (ULONG i = 0; i < 8; ++i)
            if (v[i]) {
                ReplayPrint("NOTE key pattern residue in ");
                ReplayPrint(names[i]);
                ReplayPrint(" hits ");
                ReplayPrintHex32(v[i]);
                ReplayPrint("\n");
            }
    }
    return r;
}

/* ------------------------------------------------------------ fixtures */
static BOOLEAN Teardown(void) {
    FwTickHook = NULL;
    OsIndicationHook = NULL;
    OsTeardown();
    BOOLEAN clean = PoolLive() == 0 && OsLiveMemoryObjects() == 0 && OsOpenKeys() == 0;
    ReplayCheck("infra", clean, "teardown releases every pool allocation, WDF memory object and registry key");
    return clean;
}
/* StartPolicy runs after OsBoot has reset the firmware model and before
 * FwRadioStart, the only window in which reply policies for start-time
 * commands (the privacy probe) can be installed. */
static BOOLEAN Boot(BOOLEAN WithExtraAps = FALSE, VOID (*StartPolicy)(void) = NULL) {
    OsBoot();
    if (StartPolicy) StartPolicy();
    FW_AP aps[3] = {};
    memcpy(aps[0].Bssid, ApBssid, 6);
    aps[0].Channel = 36;
    aps[0].SsidLength = sizeof(ApSsid) - 1;
    memcpy(aps[0].Ssid, ApSsid, aps[0].SsidLength);
    aps[0].Rsn = TRUE;
    memcpy(aps[1].Bssid, OpenBssid, 6);
    aps[1].Channel = 6;
    aps[1].SsidLength = sizeof(OpenSsid) - 1;
    memcpy(aps[1].Ssid, OpenSsid, aps[1].SsidLength);
    aps[1].Rsn = FALSE;
    memcpy(aps[2].Bssid, LongBssid, 6);
    aps[2].Channel = 11;
    aps[2].SsidLength = 32;
    memcpy(aps[2].Ssid, LongSsid, 32);
    aps[2].Rsn = TRUE;
    aps[2].RsnCapabilities = 0x000c;
    aps[2].Probe = TRUE;
    FwSetAps(aps, WithExtraAps ? 3 : 1);
    NTSTATUS s = OsCreateAdapterAndQueues();
    if (!NT_SUCCESS(s)) {
        ReplayCheck("infra", FALSE, "WiFiCx device, station adapter and both packet queues created");
        return FALSE;
    }
    s = FwRadioStart();
    if (!NT_SUCCESS(s)) {
        ReplayCheck("infra", FALSE, "production WifiRadioStart against the firmware model");
        return FALSE;
    }
    FwSetReady(TRUE);
    FwSetStopping(0);
    OsArmTimer();
    OsStartQueues();
    ULONG size = 0, from = OsIndicationCount();
    OS_REQUEST *scan = Send(WDI_TASK_SCAN, ScanM1(&size, ++Tid), &size);
    BOOLEAN done = OsPumpUntilIndication(WDI_INDICATION_SCAN_COMPLETE, from, 4000);
    LONG c = OsFindIndication(WDI_INDICATION_SCAN_COMPLETE, from);
    done = done && c >= 0 && Header(OsIndication((ULONG)c)).Status == NDIS_STATUS_SUCCESS &&
           OsCountIndication(WDI_INDICATION_BSS_ENTRY_LIST) >= 1 && !FwModelErrors() && !OsShimErrors();
    if (!done) {
        ReplayPrint("NOTE boot detail: complete index, status, bss, model errors, shim errors ");
        ReplayPrintHex32((ULONG)c);
        ReplayPrintHex32(c >= 0 ? Header(OsIndication((ULONG)c)).Status : 0);
        ReplayPrintHex32(OsCountIndication(WDI_INDICATION_BSS_ENTRY_LIST));
        ReplayPrintHex32(FwModelErrors());
        ReplayPrintHex32(OsShimErrors());
        ReplayPrintHex32(scan ? scan->Completed : 0xee);
        ReplayPrintHex32(scan ? (ULONG)scan->Status : 0xee);
        ReplayPrintHex32(FwCountCommand(65551));
        ReplayPrintHex32(OsWorkerRuns());
        ReplayPrintHex32(OsIndicationCount());
        ReplayPrint("\n");
        ReplayCheck("infra", FALSE, "boot: radio start and a WiFiCx scan complete with the AP indicated");
    }
    return done;
}
struct ConnectRun {
    OS_REQUEST *Request;
    ULONG Transaction, From, CommandFrom;
    LONG Assoc, Complete;
    NDIS_STATUS CompleteStatus;
};
static ConnectRun StartConnect(const ConnectSpec &S) {
    ConnectRun c = {};
    ULONG size = 0;
    c.Transaction = ++Tid;
    c.From = OsIndicationCount();
    c.CommandFrom = FwCommandCount();
    c.Request = Send(WDI_TASK_CONNECT, ConnectM1(&size, S, Port, c.Transaction), &size);
    c.Assoc = c.Complete = -1;
    return c;
}
static BOOLEAN FinishConnect(ConnectRun &C, ULONG MaxMs = 20000) {
    BOOLEAN done = OsPumpUntilIndication(WDI_INDICATION_CONNECT_COMPLETE, C.From, MaxMs);
    C.Assoc = OsFindIndication(WDI_INDICATION_ASSOCIATION_RESULT, C.From);
    C.Complete = OsFindIndication(WDI_INDICATION_CONNECT_COMPLETE, C.From);
    C.CompleteStatus = C.Complete >= 0 ? Header(OsIndication((ULONG)C.Complete)).Status : 0xffffffffu;
    return done;
}
static BOOLEAN Succeeded(const ConnectRun &C) {
    return C.Complete >= 0 && C.CompleteStatus == NDIS_STATUS_SUCCESS && C.Assoc >= 0 && ParseAssoc(C.Assoc).Success;
}
static FW_CONNECT_SCRIPT Script(LONG Reply) {
    FW_CONNECT_SCRIPT s = {};
    s.Reply = Reply;
    return s;
}
static VOID AddEvent(FW_CONNECT_SCRIPT &S, ULONG At, ULONG Id, USHORT Status, const UCHAR *Rx = NULL, ULONG Len = 0) {
    FW_EVENT &e = S.Events[S.EventCount++];
    e.AtMs = At;
    e.Id = Id;
    e.Status = Status;
    e.Rx = Rx;
    e.RxLength = Len;
}
/* Boot, scan and associate (status-0 association event only). */
static BOOLEAN Associate(const char *Ids, ConnectRun *Out = NULL) {
    if (!Boot()) return FALSE;
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 5, 0x80000001, 0);
    FwSetConnectScript(&s);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c);
    OsPump(5);
    BOOLEAN ok = Succeeded(c);
    if (!ok) ReplayCheck(Ids, FALSE, "precondition: keyless connect associated (scenario not run further)");
    if (Out) *Out = c;
    return ok;
}
static ULONG CountCommandsSince(ULONG Id, ULONG From) {
    ULONG n = 0;
    for (ULONG i = From; i < FwCommandCount(); ++i) n += FwCommand(i)->Id == Id;
    return n;
}
/* E9: the confirmed ids plus the RXC/key/privacy ids (0x31 / 0x70031 privacy
 * probe, 0x33 RX classifier management, 0x30000 master key) and the Linux link
 * status (20), roam-scan-off (0x20016) and statistics (0xb0001) ids; the same set as
 * run.py KNOWN_COMMANDS. Covers every command since the last Boot. */
static BOOLEAN OnlyKnownCommands(void) {
    BOOLEAN known = TRUE;
    for (ULONG i = 0; i < FwCommandCount(); ++i) {
        ULONG id = FwCommand(i)->Id;
        known = known && (id == 0 || id == 1 || id == 2 || id == 6 || id == 7 || id == 9 || id == 10 ||
                          id == 19 || id == 20 || id == 43 || id == 49 || id == 51 || id == 52 ||
                          id == 65551 || id == 65537 || id == 131072 || id == 131073 || id == 131094 ||
                          id == 196608 || id == 458801 || id == 720897);
    }
    return known;
}
static BOOLEAN TxOnRing(USHORT Ring, const UCHAR *Frame, ULONG Length, ULONG From = 0) {
    for (ULONG i = From; i < FwTxCount(); ++i) {
        const FW_TX *t = FwTx(i);
        if (t->Ring == Ring && t->Valid && t->Length == Length && !memcmp(t->Bytes, Frame, Length)) return TRUE;
    }
    return FALSE;
}
static ULONG RingCount(USHORT Ring, ULONG From = 0) {
    ULONG n = 0;
    for (ULONG i = From; i < FwTxCount(); ++i) n += FwTx(i)->Ring == Ring;
    return n;
}
static LONG RxDelivered(const UCHAR *Frame, ULONG Length, ULONG From = 0) {
    for (ULONG i = From; i < OsRxCount(); ++i) {
        const OS_RX *x = OsRx(i);
        if (!x->Ignore && x->Length == Length && !memcmp(x->Bytes, Frame, Length)) return (LONG)i;
    }
    return -1;
}
static BOOLEAN TxIgnored(ULONG Token) {
    for (ULONG i = 0; i < OsTxReturnCount(); ++i)
        if (OsTxReturn(i)->Token == Token) return OsTxReturn(i)->Ignore;
    return FALSE;
}
static BOOLEAN TxReturned(ULONG Token) {
    for (ULONG i = 0; i < OsTxReturnCount(); ++i)
        if (OsTxReturn(i)->Token == Token) return TRUE;
    return FALSE;
}
static ULONG RingOpens(USHORT Id) {
    ULONG n = 0;
    for (ULONG i = 0; i < FwRingOpenCount(); ++i) n += FwRingOpen(i)->Kind == 1 && FwRingOpen(i)->Id == Id;
    return n;
}

/* ------------------------------------------------------------ expected request */
static ULONG Tlv(UCHAR *P, ULONG N, USHORT Tag, const UCHAR *V, USHORT L) {
    P[N] = (UCHAR)Tag; P[N + 1] = (UCHAR)(Tag >> 8); P[N + 2] = (UCHAR)L; P[N + 3] = (UCHAR)(L >> 8);
    memcpy(P + N + 4, V, L);
    return N + 4 + L;
}
/* The measured keyed layout with only the key fields changed: u16 0x4a = 0,
 * 0x4c..0x6b zero and no TLV 313. */
static ULONG ExpectedJoin(UCHAR *P, const UCHAR Bssid[6], UCHAR Channel, UCHAR Band, const char *Ssid, UCHAR SsidLength,
                          USHORT RsnCaps) {
    memset(P, 0, 1024);
    P[0] = 1;
    memcpy(P + 1, Bssid, 6);
    P[7] = Channel;
    P[8] = Band;
    P[0x47] = 4;
    P[0x48] = 4;
    P[0x4a] = 32;
    ULONG n = 130;
    UCHAR zero = 0;
    n = Tlv(P, n, 304, &zero, 1);
    UCHAR t[20];
    static const ULONG durations[] = {260, 6000, 2000, 15000, 300};
    for (ULONG i = 0; i < 5; ++i)
        for (ULONG b = 0; b < 4; ++b) t[i * 4 + b] = (UCHAR)(durations[i] >> (8 * b));
    n = Tlv(P, n, 0xf913, t, 20);
    UCHAR ssid[35] = {1, 4, SsidLength};
    memcpy(ssid + 3, Ssid, SsidLength);
    n = Tlv(P, n, 342, ssid, (USHORT)(3 + SsidLength));
    (void)RsnCaps;
    UCHAR rsn[18] = {1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2};
    n = Tlv(P, n, 48, rsn, 18);
    UCHAR pmf = 0;
    n = Tlv(P, n, 316, &pmf, 1);
    UCHAR mld[12] = {1, 0, 1, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 3};
    n = Tlv(P, n, 376, mld, 12);
    return n;
}
/* TLV walk of a captured 131072 payload: returns the value of Tag (or NULL),
 * the tag order, and whether the walk ends exactly at the payload end. */
static const UCHAR *FindTlv(const UCHAR *Payload, ULONG Size, USHORT Tag, USHORT *Length, USHORT *Order, ULONG *Count,
                            BOOLEAN *Exact) {
    ULONG n = 130, c = 0;
    const UCHAR *found = NULL;
    while (n + 4 <= Size) {
        USHORT tag = (USHORT)(Payload[n] | (Payload[n + 1] << 8)), len = (USHORT)(Payload[n + 2] | (Payload[n + 3] << 8));
        if (n + 4 + len > Size) break;
        if (Order && c < 16) Order[c] = tag;
        ++c;
        if (tag == Tag && !found) {
            found = Payload + n + 4;
            if (Length) *Length = len;
        }
        n += 4 + len;
    }
    if (Count) *Count = c;
    if (Exact) *Exact = n == Size;
    return found;
}

/* ============================================================ scenarios */
static UCHAR M1Frame[256], M2Frame[256];
static ULONG M1Length, M2Length, ProbeToken;
static BOOLEAN ProbeAccepted, ProbeFired;
static VOID AssocProbe(USHORT Id, const UCHAR *Message, ULONG Length) {
    UNREFERENCED_PARAMETER(Message);
    UNREFERENCED_PARAMETER(Length);
    if (Id != WDI_INDICATION_ASSOCIATION_RESULT || ProbeFired) return;
    ProbeFired = TRUE;
    OsEnterThread(); /* WlanSvc answers message 1 from its own thread */
    ProbeToken = OsTxSubmit(M2Frame, M2Length);
    OsAdvanceTx();
    ProbeAccepted = TxReturned(ProbeToken) && !TxIgnored(ProbeToken);
    OsLeaveThread();
}

static void ScenarioKeylessConnect(void) {
    Scenario("keyless-connect: association event only, message 1 in the same pass, message 2 at the indication");
    if (!Boot()) { Teardown(); return; }
    M1Length = Eapol(M1Frame, TRUE, 0x11);
    M2Length = Eapol(M2Frame, FALSE, 0x22);
    ProbeFired = ProbeAccepted = FALSE;
    OsIndicationHook = AssocProbe;
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 5, 0x80000001, 0, M1Frame, M1Length);
    FwSetConnectScript(&s);
    ULONG txFrom = FwTxCount();
    ConnectRun c = StartConnect(Wpa2());
    BOOLEAN done = FinishConnect(c);
    OsPump(20);
    LONG cmd = FwFindCommand(131072, c.CommandFrom);
    const FW_COMMAND *join = cmd >= 0 ? FwCommand((ULONG)cmd) : NULL;
    UCHAR expected[1024];
    ULONG expectedSize = ExpectedJoin(expected, ApBssid, 36, 1, ApSsid, sizeof(ApSsid) - 1, 0);
    ReplayHex("expected-connect-payload", expected, expectedSize);
    ReplayCheck("A1,A2", join != NULL, "connect task sends firmware command 131072 (0x20000)");
    if (join) {
        const UCHAR *p = join->Bytes + 24;
        ULONG size = join->Size - 24;
        BOOLEAN keyZero = size >= 0x6c && p[0x4a] == 32 && p[0x4b] == 0;
        for (ULONG i = 0x4c; keyZero && i < 0x6c; ++i) keyZero = p[i] == 0;
        USHORT order[16], len = 0;
        ULONG count = 0;
        BOOLEAN exact = FALSE;
        BOOLEAN has313 = FindTlv(p, size, 313, &len, order, &count, &exact) != NULL;
        ReplayCheck("A1", keyZero, "key length u16 at 0x4a and key bytes 0x4c..0x6b are all zero");
        ReplayCheck("A1", !has313, "no TLV 313 (passphrase) in the request");
        static const USHORT want[] = {304, 0xf913, 342, 48, 316, 376};
        BOOLEAN orderOk = count == 6 && exact;
        for (ULONG i = 0; orderOk && i < 6; ++i) orderOk = order[i] == want[i];
        ReplayCheck("A2", orderOk, "TLVs are exactly 304, 0xf913, 342, 48, 316, 376 in that order and fill the payload");
        ReplayCheck("A2", join->Bytes[0x14] == 0 && join->Bytes[0x15] == 0 && join->Bytes[0x16] == 2 &&
                              join->Bytes[0x17] == 0 && join->Bytes[0x10] == (UCHAR)join->Size,
                    "ACI header carries command 0x20000 and the request length");
        ReplayCheck("A1,A2", size == expectedSize && !memcmp(p, expected, expectedSize),
                    "request is byte-for-byte the keyed layout with only the key fields cleared");
    }
    ReplayCheck("B1", done && c.CompleteStatus == NDIS_STATUS_SUCCESS,
                "association event with no connect-complete ends the task with success");
    Assoc a = ParseAssoc(c.Assoc);
    ReplayCheck("C1", a.Parsed && a.Success && !a.Authorized,
                "association result reports success with PortAuthorized = 0");
    ReplayCheck("C3", c.Assoc >= 0 && c.Complete > c.Assoc && Header(OsIndication((ULONG)c.Complete)).PortId == Port &&
                          Header(OsIndication((ULONG)c.Complete)).TransactionId == c.Transaction,
                "association result precedes connect complete, which carries the task's port and transaction");
    ReplayCheck("C2", a.RequestPresent, "association result carries an association request frame");
    if (a.RequestPresent && join) {
        USHORT rsnLen = 0;
        const UCHAR *rsn = FindTlv(join->Bytes + 24, join->Size - 24, 48, &rsnLen, NULL, NULL, NULL);
        ULONG n = 4;
        const UCHAR *ie = NULL;
        UCHAR ieLen = 0;
        while (n + 2 <= a.RequestLength) {
            if (a.Request[n] == 48 && !ie) { ie = a.Request + n + 2; ieLen = a.Request[n + 1]; }
            n += 2 + a.Request[n + 1];
        }
        ReplayHex("association-request-frame", a.Request, a.RequestLength);
        ReplayCheck("C2", n == a.RequestLength, "request frame body is capability, listen interval and complete IEs");
        ReplayCheck("C2", rsn && ie && ieLen == rsnLen && !memcmp(ie, rsn, rsnLen),
                    "RSN element body in the request frame equals the TLV 48 body sent to the firmware");
    }
    LONG rx = RxDelivered(M1Frame, M1Length);
    ReplayCheck("D3", rx >= 0, "message 1 arriving in the same firmware pass as the association event reaches Windows");
    ReplayCheck("C3,D3", rx >= 0 && c.Complete >= 0 && OsRx((ULONG)rx)->IndicationsBefore > (ULONG)c.Complete,
                "received frames are held until the association result and connect complete are indicated");
    ReplayCheck("C4,D7", ProbeFired && ProbeAccepted,
                "message 2 submitted when the association result is indicated is accepted by the gate");
    ReplayCheck("D2,D7", TxOnRing(24, M2Frame, M2Length, txFrom), "message 2 goes out on TR24 byte-for-byte");
    BOOLEAN associated = Succeeded(c);
    ReplayCheck("D2", associated && RingCount(25, txFrom) == 0, "nothing is posted to TR25");
    ULONG cmdCount = FwCommandCount();
    OsPump(30000);
    ReplayCheck("B1", associated && CountCommandsSince(131073, cmdCount) == 0 && !FwFaulted() && FwRecoveryRequests() == 0 &&
                          OsCountIndication(WDI_INDICATION_DISASSOCIATION) == 0,
                "no connect-complete for 30 s after association: no cancel, fault, recovery or disassociation");
    ReplayCheck("B1,B9", ConnectSlot(C_STATUS) == 0 && ConnectSlot(C_REPLY) == 0 && ConnectSlot(C_ASSOC_N) == 1 &&
                             ConnectSlot(C_DONE) == 0 && ConnectSlot(C_FAULTED) == 0,
                "ConnectV2 records success, reply 0, one association since the command, no connect-complete");
    ReplayCheck("D8,I2", ProbePort() && PortSlot(P_EAPOL_TX_ACCEPT) == 1 && PortSlot(P_EAPOL_TX_POSTED) == 1 &&
                             PortSlot(P_EAPOL_TX_DONE) == 1 && PortSlot(P_EAPOL_TX_FAILED) == 0 &&
                             PortSlot(P_EAPOL_RX) == 1 && PortSlot(P_EAPOL_RX_LEN) == M1Length &&
                             PortSlot(P_EAPOL_TX_LEN) == M2Length,
                "PortV1 counts one EAPOL received, one accepted, posted and completed, with their lengths");
    ReplayCheck("A2", associated && RingOpens(25) == 0, "the keyless connect opens no TR25 (nothing opens the port in this build)");
    Teardown();
}

static void ScenarioCompleteAfterAssoc(void) {
    Scenario("connect-complete status 0 after association does not open the port");
    if (!Boot()) { Teardown(); return; }
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 5, 0x80000001, 0);
    AddEvent(s, 9, 0x80000000, 0);
    FwSetConnectScript(&s);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c);
    OsPump(50);
    BOOLEAN associated = Succeeded(c);
    ReplayCheck("B4", associated && !ParseAssoc(c.Assoc).Authorized, "association then complete 0: associated, unauthorized");
    UCHAR f[256];
    ULONG n = Ipv4(f, FALSE, 0x31), txFrom = FwTxCount();
    ULONG token = OsTxSubmit(f, n);
    OsPump(5);
    UCHAR g[256];
    ULONG m = Ipv4(g, TRUE, 0x32), rxFrom = OsRxCount();
    FwQueueRx(1, g, m, 0, FALSE);
    OsPump(10);
    ReplayCheck("B4,D1", associated && TxIgnored(token) && FwTxCount() == txFrom,
                "after complete 0 a data frame is still refused on transmit");
    ReplayCheck("B4,D1", associated && RxDelivered(g, m, rxFrom) < 0, "after complete 0 a data frame is still dropped on receive");
    ReplayCheck("B4", ProbePort() && (PortSlot(P_GATE) & 0xff) == 1 && RingOpens(25) == 0,
                "gate stays EapolOnly and TR25 is never opened");
    Teardown();
}

static void ScenarioCompleteWithoutAssoc(void) {
    Scenario("connect-complete status 0 without an association event");
    if (!Boot()) { Teardown(); return; }
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 6, 0x80000000, 0);
    FwSetConnectScript(&s);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c);
    ReplayCheck("B4", Succeeded(c) && !ParseAssoc(c.Assoc).Authorized && !FwFaulted(),
                "complete 0 alone counts as associated, unauthorized, without fault");
    ReplayCheck("B4", ConnectSlot(C_ASSOC_N) == 0 && ConnectSlot(C_DONE) == 1 && ConnectSlot(C_DONE_ST) == 0,
                "ConnectV2 records no association event and a status-0 connect-complete");
    Teardown();
}

static void ScenarioInterimStatus(void) {
    Scenario("interim nonzero association status, then status 0");
    if (!Boot()) { Teardown(); return; }
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 3, 0x80000001, 5);
    AddEvent(s, 40, 0x80000001, 0);
    FwSetConnectScript(&s);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c);
    ReplayCheck("B2", Succeeded(c) && !FwFaulted(), "a nonzero association status decides nothing; the later 0 succeeds");
    ReplayCheck("B2", ConnectSlot(C_ASSOC_N) == 2 && ConnectSlot(C_ASSOC_ST) == 5 && ConnectSlot(C_ASSOC_ST + 1) == 0,
                "ConnectV2 records both association statuses in order");
    ReplayCheck("B2", Succeeded(c) && OsFindIndication(WDI_INDICATION_ASSOCIATION_RESULT, c.From) == c.Assoc &&
                          OsCountIndication(WDI_INDICATION_ASSOCIATION_RESULT) == 1,
                "Windows gets exactly one association result");
    Teardown();
}

static void ScenarioInterimThenSilence(void) {
    Scenario("interim nonzero association status, then silence until the deadline");
    if (!Boot()) { Teardown(); return; }
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 3, 0x80000001, 7);
    FwSetConnectScript(&s);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c, 40000);
    LONG join = FwFindCommand(131072, c.CommandFrom), cancel = FwFindCommand(131073, c.CommandFrom);
    ReplayCheck("B2,B5", join >= 0 && c.Complete >= 0 && c.CompleteStatus != NDIS_STATUS_SUCCESS && !AnySuccessAssoc(c.From),
                "a nonzero association status alone never becomes success");
    ReplayCheck("B5", join >= 0 && cancel > join && FwCommand((ULONG)cancel)->Time - FwCommand((ULONG)join)->Time >= 14000,
                "at the deadline the driver cancels with command 131073");
    ReplayCheck("B5", cancel > join && join >= 0 && !FwFaulted() && FwRecoveryRequests() == 0,
                "the cancelled join neither faults nor requests recovery");
    ReplayCheck("B2", ConnectSlot(C_ASSOC_N) == 1 && ConnectSlot(C_ASSOC_ST) == 7, "ConnectV2 records the interim status");
    Teardown();
}

static void ScenarioCompleteFailBeforeAssoc(void) {
    Scenario("connect-complete with nonzero status before any association");
    if (!Boot()) { Teardown(); return; }
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 5, 0x80000000, 16);
    FwSetConnectScript(&s);
    ULONG rxFrom = OsRxCount(), links = OsLinkStates(NULL);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c);
    ULONG last = 0;
    OsLinkStates(&last);
    BOOLEAN joined = FwFindCommand(131072, c.CommandFrom) >= 0;
    ReplayCheck("B3", joined && c.Complete >= 0 && c.CompleteStatus != NDIS_STATUS_SUCCESS && !FwFaulted(),
                "a failing connect-complete fails the task without fault");
    ReplayCheck("C3", joined && !AnySuccessAssoc(c.From) && OsRxCount() == rxFrom &&
                          (OsLinkStates(NULL) == links || last != (ULONG)MediaConnectStateConnected),
                "nothing after the failed result claims a link (no success result, no frames, no link up)");
    Teardown();
}

static void ScenarioCompleteFailAfterAssoc(void) {
    Scenario("connect-complete with nonzero status after Windows was told associated");
    ConnectRun c;
    if (!Associate("B3,D6", &c)) { Teardown(); return; }
    ULONG from = OsIndicationCount();
    FwQueueEvent(1, 0x80000000, 1);
    OsPump(20);
    LONG d = OsFindIndication(WDI_INDICATION_DISASSOCIATION, from);
    UCHAR peer[6] = {};
    ReplayCheck("B3", d >= 0 && ParseDisassoc(d, peer) && !memcmp(peer, ApBssid, 6),
                "a disassociation indication for the AP follows");
    UCHAR f[256];
    ULONG n = Eapol(f, FALSE, 0x41), txFrom = FwTxCount();
    ULONG token = OsTxSubmit(f, n);
    OsPump(5);
    ReplayCheck("B3,D6", TxIgnored(token) && RingCount(24, txFrom) == 0, "the port is closed: EAPOL transmit is refused");
    ReplayCheck("B3,D6", (PortSlot(P_GATE) & 0xff) == 0 && !FwFaulted(), "PortV1 written at the close shows the gate Closed");
    Teardown();
}

static void ScenarioSilentDeadline(void) {
    Scenario("reachable but silent network: deadline cancel, then reuse; repeated failures");
    if (!Boot()) { Teardown(); return; }
    FW_CONNECT_SCRIPT silent = Script(0);
    FwSetConnectScript(&silent);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c, 40000);
    LONG join = FwFindCommand(131072, c.CommandFrom), cancel = FwFindCommand(131073, c.CommandFrom);
    ReplayCheck("B5", c.Complete >= 0 && c.CompleteStatus != NDIS_STATUS_SUCCESS && join >= 0 && cancel > join,
                "silent network: the task fails and the join is cancelled with 131073");
    ReplayCheck("B5", join >= 0 && cancel > join && FwCommand((ULONG)cancel)->Time - FwCommand((ULONG)join)->Time >= 14000 &&
                          FwCommand((ULONG)cancel)->Time - FwCommand((ULONG)join)->Time <= 16000,
                "the cancel comes at the 15 s deadline");
    ReplayCheck("B5,G3", cancel > join && join >= 0 && !FwFaulted() && FwRecoveryRequests() == 0,
                "an acknowledged cancel does not fault or request recovery");
    for (ULONG i = 0; i < 2; ++i) {
        FwSetConnectScript(&silent);
        ConnectRun r = StartConnect(Wpa2());
        FinishConnect(r, 40000);
    }
    ReplayCheck("G3", !FwFaulted() && FwRecoveryRequests() == 0 && FwCountCommand(131072) == 3,
                "three silent joins in a row consume no bus restart and leave the session usable");
    FW_CONNECT_SCRIPT good = Script(0);
    AddEvent(good, 5, 0x80000001, 0);
    FwSetConnectScript(&good);
    ConnectRun ok = StartConnect(Wpa2());
    FinishConnect(ok);
    ReplayCheck("B5,G3", Succeeded(ok), "after cancelled joins the next connect succeeds");
    Teardown();
}

static void ScenarioUnackedCancel(void) {
    Scenario("deadline cancel that the firmware never acknowledges");
    if (!Boot()) { Teardown(); return; }
    FW_CONNECT_SCRIPT silent = Script(0);
    FwSetConnectScript(&silent);
    FwSetDisconnect(FW_NONE, 0);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c, 40000);
    ReplayCheck("B5", FwFindCommand(131073, c.CommandFrom) >= 0 && c.Complete >= 0 &&
                          c.CompleteStatus != NDIS_STATUS_SUCCESS && !AnySuccessAssoc(c.From),
                "an unacknowledged cancel never reports success");
    ULONG before = FwCountCommand(131072);
    FW_CONNECT_SCRIPT good = Script(0);
    AddEvent(good, 5, 0x80000001, 0);
    FwSetConnectScript(&good);
    ConnectRun r = StartConnect(Wpa2());
    FinishConnect(r);
    ReplayCheck("B5", FwFaulted() && !Succeeded(r) && FwCountCommand(131072) == before,
                "the session is quarantined (fault) and not reused for another join");
    Teardown();
}

static void ScenarioDisconnectWhileAssociating(void) {
    Scenario("firmware disconnect event while associating");
    if (!Boot()) { Teardown(); return; }
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 5, 0x80000003, 0);
    FwSetConnectScript(&s);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c);
    ReplayCheck("B6", FwFindCommand(131072, c.CommandFrom) >= 0 && c.Complete >= 0 &&
                          c.CompleteStatus != NDIS_STATUS_SUCCESS && !AnySuccessAssoc(c.From) && !FwFaulted(),
                "disconnect event while associating is a clean failure");
    ReplayCheck("B6", ConnectSlot(C_DISC) == 1 && ConnectSlot(C_GATE) == 0, "ConnectV2 records the disconnect and a Closed gate");
    Teardown();
}

static UCHAR HookFrame[256];
static ULONG HookLength, HookToken, HookTime;
static BOOLEAN HookDone;
/* Message 2 is queued and the disconnect event is on the control ring before
 * the driver's next poll pass. FwStep runs this hook after it has delivered
 * the items due now, so the event queued here would otherwise reach the ring
 * one step late and that poll would legitimately send message 2 on TR24. The
 * nested FwStep delivers only the new event: the clock does not move, items
 * already delivered are gone, TX completions are due a step later, and InHook
 * keeps this hook from running again. */
static VOID TxThenDisconnect(ULONGLONG Now) {
    if (HookDone || Now < HookTime) return;
    HookDone = TRUE;
    OsEnterThread();
    HookToken = OsTxSubmit(HookFrame, HookLength);
    OsAdvanceTx();
    OsLeaveThread();
    FwQueueEvent(0, 0x80000004, 0);
    FwStep();
}
static void ScenarioDisconnectWhileUnauthorized(void) {
    Scenario("firmware disconnect event while unauthorized: gate closes, queues clear");
    if (!Associate("B6,D6,D10")) { Teardown(); return; }
    UCHAR rxOld[256];
    ULONG rxOldLen = Eapol(rxOld, TRUE, 0x51);
    OsSetRxPosting(FALSE); /* Windows has posted no receive buffers: the frame waits in the driver */
    FwQueueRx(1, rxOld, rxOldLen, 0, FALSE);
    OsPump(10);
    HookLength = Eapol(HookFrame, FALSE, 0x52);
    HookTime = (ULONG)FwNow() + 3;
    HookDone = FALSE;
    FwTickHook = TxThenDisconnect;
    ULONG from = OsIndicationCount(), txFrom = FwTxCount();
    OsPump(30);
    FwTickHook = NULL;
    OsSetRxPosting(TRUE);
    OsPump(5);
    LONG d = OsFindIndication(WDI_INDICATION_DISASSOCIATION, from);
    ReplayCheck("B6", d >= 0, "a disassociation indication follows the firmware disconnect");
    /* Both are judged only once it is shown they were really queued: message 2
     * accepted by the gate, the old frame counted into the driver's FIFO. */
    ReplayCheck("D10", HookDone && TxReturned(HookToken) && !TxIgnored(HookToken) && RingCount(24, txFrom) == 0,
                "message 2, accepted by the gate just before the disconnect, is never transmitted");
    ReplayCheck("D10", PortSlot(P_EAPOL_RX) == 1 && RxDelivered(rxOld, rxOldLen) < 0,
                "a frame queued in the driver (PortV1 counts it received) before the disconnect never reaches Windows");
    ReplayCheck("B6,D6", (PortSlot(P_GATE) & 0xff) == 0 && PortSlot(P_CLOSES) >= 1, "PortV1 shows the gate Closed");
    UCHAR f[256];
    ULONG n = Eapol(f, FALSE, 0x53), afterFrom = FwTxCount();
    ULONG token = OsTxSubmit(f, n);
    OsPump(5);
    ReplayCheck("D6", TxIgnored(token) && RingCount(24, afterFrom) == 0, "after the disconnect EAPOL transmit is refused");
    FW_CONNECT_SCRIPT good = Script(0);
    AddEvent(good, 5, 0x80000001, 0);
    FwSetConnectScript(&good);
    ULONG rxFrom = OsRxCount();
    ConnectRun r = StartConnect(Wpa2());
    FinishConnect(r);
    OsPump(10);
    ReplayCheck("D6,D10", Succeeded(r) && RxDelivered(rxOld, rxOldLen, rxFrom) < 0 && !ParseAssoc(r.Assoc).Authorized,
                "the next association starts unauthorized with nothing carried over");
    Teardown();
}

static USHORT AbortId;
static ULONG AbortAt;
static BOOLEAN AbortSent;
static OS_REQUEST *AbortRequest;
static ULONG AbortTransaction;
static VOID AbortHook(ULONGLONG Now) {
    if (AbortSent) return;
    LONG j = FwFindCommand(131072, 0);
    if (j < 0 || Now < FwCommand((ULONG)j)->Time + AbortAt) return;
    AbortSent = TRUE;
    ULONG size = 0;
    UCHAR *m1 = AbortId == WDI_ABORT_TASK ? AbortM1(&size, ++Tid, AbortTransaction)
              : AbortId == WDI_TASK_DISCONNECT ? DisconnectM1(&size, ++Tid) : ResetM1(&size, ++Tid);
    OsEnterThread();
    AbortRequest = Send(AbortId, m1, &size);
    OsLeaveThread();
}
static void ScenarioAbortMidConnect(USHORT Id, const char *Name) {
    Scenario(Name);
    if (!Boot()) { Teardown(); return; }
    FW_CONNECT_SCRIPT silent = Script(0);
    FwSetConnectScript(&silent);
    AbortId = Id;
    AbortAt = 50;
    AbortSent = FALSE;
    AbortRequest = NULL;
    AbortTransaction = Tid + 1;
    FwTickHook = AbortHook;
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c, 40000);
    FwTickHook = NULL;
    OsPump(20);
    LONG join = FwFindCommand(131072, c.CommandFrom);
    BOOLEAN quick = c.Complete >= 0 && OsIndication((ULONG)c.Complete)->Time - (join >= 0 ? FwCommand((ULONG)join)->Time : 0) < 2000;
    ReplayCheck("B7", AbortSent && c.Complete >= 0 && c.CompleteStatus == NDIS_STATUS_REQUEST_ABORTED,
                "the connect task ends cancelled (NDIS_STATUS_REQUEST_ABORTED)");
    ReplayCheck("B7", quick, "the cancel ends the firmware wait promptly, not at the 15 s deadline");
    ReplayCheck("B7", AbortRequest && AbortRequest->Completed && join >= 0 && FwFindCommand(131073, (ULONG)join) > join,
                "the aborting request completes and the firmware join is cancelled with 131073");
    ReplayCheck("B7", AbortSent && !FwFaulted() && FwRecoveryRequests() == 0, "the abort neither faults nor requests recovery");
    FW_CONNECT_SCRIPT good = Script(0);
    AddEvent(good, 5, 0x80000001, 0);
    FwSetConnectScript(&good);
    ConnectRun r = StartConnect(Wpa2());
    FinishConnect(r);
    ReplayCheck("B7", Succeeded(r), "the next connect works");
    Teardown();
}

static void ScenarioReplyNonzero(void) {
    Scenario("nonzero reply to the connect command");
    if (!Boot()) { Teardown(); return; }
    FW_CONNECT_SCRIPT s = Script(7);
    FwSetConnectScript(&s);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c);
    ReplayCheck("B8", FwFindCommand(131072, c.CommandFrom) >= 0 && c.Complete >= 0 &&
                          c.CompleteStatus != NDIS_STATUS_SUCCESS && !FwFaulted() && FwRecoveryRequests() == 0,
                "a nonzero reply fails the task without fault");
    ReplayCheck("B8", ConnectSlot(C_REPLY) == 7, "ConnectV2 records the reply status");
    FW_CONNECT_SCRIPT good = Script(0);
    AddEvent(good, 5, 0x80000001, 0);
    FwSetConnectScript(&good);
    ConnectRun r = StartConnect(Wpa2());
    FinishConnect(r);
    ReplayCheck("B8", Succeeded(r), "the next connect works");
    Teardown();
}

static void ScenarioStaleAssociation(void) {
    Scenario("stale association event from an earlier attempt");
    if (!Boot()) { Teardown(); return; }
    FwQueueEvent(1, 0x80000001, 0); /* arrives while idle */
    OsPump(10);
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 300, 0x80000003, 0);
    FwSetConnectScript(&s);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c);
    ReplayCheck("B9", FwFindCommand(131072, c.CommandFrom) >= 0 && c.Complete >= 0 &&
                          c.CompleteStatus != NDIS_STATUS_SUCCESS && !AnySuccessAssoc(c.From),
                "an association event seen before the command is not this attempt's success");
    ReplayCheck("B9", ConnectSlot(C_ASSOC_N) == 0, "ConnectV2 counts no association since the command");
    Teardown();
}

static void ScenarioSecondConnect(void) {
    Scenario("second connect task while unauthorized");
    if (!Associate("B10")) { Teardown(); return; }
    ULONG cmdFrom = FwCommandCount();
    FW_CONNECT_SCRIPT good = Script(0);
    AddEvent(good, 5, 0x80000001, 0);
    FwSetConnectScript(&good);
    ConnectRun r = StartConnect(Wpa2());
    FinishConnect(r);
    LONG cancel = FwFindCommand(131073, cmdFrom), join = FwFindCommand(131072, cmdFrom);
    ReplayCheck("B10", cancel >= 0 && join > cancel, "the first association is torn down (131073) before the second join");
    ReplayCheck("B10", Succeeded(r) && CountCommandsSince(131072, cmdFrom) == 1 && !FwFaulted(),
                "the second connect succeeds with exactly one new join and no fault");
    Teardown();
}

static void ScenarioHandshakeTimeout(void) {
    Scenario("Windows handshake timeout: disconnect task while unauthorized");
    if (!Associate("C5,D6")) { Teardown(); return; }
    ULONG from = OsIndicationCount(), cmdFrom = FwCommandCount(), size = 0;
    OS_REQUEST *r = Send(WDI_TASK_DISCONNECT, DisconnectM1(&size, ++Tid), &size);
    OsPump(200);
    LONG done = OsFindIndication(WDI_INDICATION_DISCONNECT_COMPLETE, from);
    ReplayCheck("C5", r && r->Completed && NT_SUCCESS(r->Status) && done >= 0 &&
                          Header(OsIndication((ULONG)done)).Status == NDIS_STATUS_SUCCESS,
                "disconnect task completes successfully");
    ReplayCheck("C5", CountCommandsSince(131073, cmdFrom) == 1 && !FwFaulted() && FwRecoveryRequests() == 0,
                "the firmware is disconnected once, with no fault and no recovery");
    ReplayCheck("C5,D6", (PortSlot(P_GATE) & 0xff) == 0, "PortV1 written for the disconnect task shows the gate Closed");
    UCHAR f[256];
    ULONG n = Eapol(f, FALSE, 0x61), txFrom = FwTxCount();
    ULONG token = OsTxSubmit(f, n);
    OsPump(5);
    ReplayCheck("D6", TxIgnored(token) && RingCount(24, txFrom) == 0, "after the disconnect task EAPOL transmit is refused");
    Teardown();
}

struct GateRxCase { const char *Name; UCHAR Kind; BOOLEAN Bit24; ULONG Padding; BOOLEAN Deliver; ULONG Slot; };
static void ScenarioRxGate(void) {
    Scenario("receive gate while unauthorized");
    if (!Associate("D1,D2,D4,D5,D9")) { Teardown(); return; }
    if (!ProbePort()) { ReplayCheck("I2", FALSE, "PortV1 readable before the receive cases"); Teardown(); return; }
    static const GateRxCase cases[] = {
        {"plain EAPOL is delivered", 'e', FALSE, 0, TRUE, P_EAPOL_RX},
        {"EAPOL behind 2 padding bytes is delivered with the padding stripped", 'e', FALSE, 2, TRUE, P_EAPOL_RX},
        {"IPv4 is dropped and counted as a gate drop", 'i', FALSE, 0, FALSE, P_GATE_RX_DROP},
        {"VLAN-tagged EAPOL is not EAPOL: dropped and counted", 'v', FALSE, 0, FALSE, P_GATE_RX_DROP},
        {"LLC/SNAP EAPOL is not EAPOL: dropped and counted", 's', FALSE, 0, FALSE, P_GATE_RX_DROP},
        {"EAPOL with footer bit 24 and a prefix offset outside the buffer is dropped and counted as EAPOL",
         'e', TRUE, 0, FALSE, P_EAPOL_RX_FOOTER},
        {"IPv4 with footer bit 24 and a prefix offset outside the buffer is dropped and counted as other",
         'i', TRUE, 0, FALSE, P_OTHER_RX_FOOTER},
        {"EAPOL with footer bit 24 and a valid prefix offset is delivered from that offset", 'e', TRUE, 4, TRUE,
         P_EAPOL_RX},
    };
    static const char *ids[] = {"D2", "D2", "D1", "D5", "D5", "D9", "D9", "D9"};
    for (ULONG k = 0; k < RTL_NUMBER_OF(cases); ++k) {
        const GateRxCase &t = cases[k];
        UCHAR f[256];
        ULONG n = t.Kind == 'e' ? Eapol(f, TRUE, (UCHAR)(0x70 + k)) : t.Kind == 'i' ? Ipv4(f, TRUE, (UCHAR)(0x70 + k))
                : t.Kind == 'v' ? VlanEapol(f, TRUE, (UCHAR)(0x70 + k)) : SnapEapol(f, TRUE, (UCHAR)(0x70 + k));
        ULONG before[P_WORDS];
        for (ULONG i = 0; i < P_WORDS; ++i) before[i] = PortSlot(i);
        ULONG rxFrom = OsRxCount();
        FwQueueRx(1, f, n, t.Padding, t.Bit24);
        OsPump(5);
        BOOLEAN delivered = RxDelivered(f, n, rxFrom) >= 0;
        BOOLEAN probed = ProbePort();
        ULONG changed = 0, bad = 0;
        for (ULONG i = 4; i < 33; ++i) {
            ULONG now = PortSlot(i);
            if (i == P_EAPOL_RX_LEN || i == P_EXEMPT_N || i == P_EXEMPT_ACTION || i == P_EXEMPT_TYPE) continue;
            if (now != before[i]) {
                ++changed;
                if (i != t.Slot || now != before[i] + 1) ++bad;
            }
        }
        ReplayCheck(ids[k], delivered == t.Deliver, t.Name);
        ReplayCheck("I2", probed && changed == 1 && !bad, "exactly one PortV1 counter moves, by one, for this receive case");
    }
    UCHAR s[16];
    memset(s, 0x5a, sizeof(s));
    s[12] = 0x88; s[13] = 0x8e;
    ULONG rxFrom = OsRxCount(), noBuffer = FwRxNoBuffer(), pending = FwPendingItems();
    FwQueueRx(1, s, 13, 0, FALSE);
    FwQueueRx(2, s, 10, 0, FALSE);
    FwQueueRx(3, s, 12, 4, FALSE); /* 12-byte frame behind 4 padding bytes: completion length 16 */
    OsPump(10);
    /* All three reached the driver's RX completion ring (none waiting in the
     * model, none dropped for want of a posted buffer). */
    ReplayCheck("D4", FwRxNoBuffer() == noBuffer && FwPendingItems() <= pending && OsRxCount() == rxFrom &&
                          !FwFaulted() && !OsShimErrors(),
                "frames shorter than 14 bytes are dropped without reading past their end");
    Teardown();
}

static void ScenarioTxGate(void) {
    Scenario("transmit gate while unauthorized");
    if (!Associate("D1,D2,D4,D5,D8")) { Teardown(); return; }
    if (!ProbePort()) { ReplayCheck("I2", FALSE, "PortV1 readable before the transmit cases"); Teardown(); return; }
    struct { const char *Name; const char *Id; UCHAR Kind; BOOLEAN Out; ULONG Slot; } cases[] = {
        {"EAPOL is posted to TR24", "D2", 'e', TRUE, P_EAPOL_TX_ACCEPT},
        {"IPv4 is refused and counted as a gate drop", "D1", 'i', FALSE, P_GATE_TX_DROP},
        {"VLAN-tagged EAPOL is refused and counted", "D5", 'v', FALSE, P_GATE_TX_DROP},
        {"LLC/SNAP EAPOL is refused and counted", "D5", 's', FALSE, P_GATE_TX_DROP},
    };
    for (ULONG k = 0; k < RTL_NUMBER_OF(cases); ++k) {
        UCHAR f[256];
        ULONG n = cases[k].Kind == 'e' ? Eapol(f, FALSE, (UCHAR)(0x90 + k)) : cases[k].Kind == 'i' ? Ipv4(f, FALSE, (UCHAR)(0x90 + k))
                : cases[k].Kind == 'v' ? VlanEapol(f, FALSE, (UCHAR)(0x90 + k)) : SnapEapol(f, FALSE, (UCHAR)(0x90 + k));
        ULONG before = PortSlot(cases[k].Slot), txFrom = FwTxCount();
        ULONG token = OsTxSubmit(f, n);
        OsPump(5);
        BOOLEAN out = TxOnRing(24, f, n, txFrom);
        ReplayCheck(cases[k].Id, out == cases[k].Out && RingCount(25, txFrom) == 0 &&
                                     (cases[k].Out ? !TxIgnored(token) : TxIgnored(token) && FwTxCount() == txFrom),
                    cases[k].Name);
        ReplayCheck("I2", ProbePort() && PortSlot(cases[k].Slot) == before + 1, "the matching PortV1 counter moves by one");
    }
    UCHAR s[16];
    memset(s, 0x33, sizeof(s));
    ULONG txFrom = FwTxCount();
    ULONG token = OsTxSubmit(s, 10);
    OsPump(5);
    ReplayCheck("D4", TxIgnored(token) && FwTxCount() == txFrom && !OsShimErrors(), "a 10-byte transmit frame is refused safely");
    ULONG doneBefore = PortSlot(P_EAPOL_TX_DONE), failedBefore = PortSlot(P_EAPOL_TX_FAILED);
    FwSetTxStatus(24, 0x05);
    UCHAR f[256];
    ULONG n = Eapol(f, FALSE, 0x9f);
    OsTxSubmit(f, n);
    OsPump(10);
    FwSetTxStatus(24, 0);
    ReplayCheck("D8", ProbePort() && PortSlot(P_EAPOL_TX_DONE) == doneBefore + 1 &&
                          PortSlot(P_EAPOL_TX_FAILED) == failedBefore + 1 && PortSlot(P_EAPOL_TX_STATUS) == 5,
                "a failed TR24 completion is counted as an EAPOL failure with its status");
    ReplayCheck("D8,I2", PortSlot(P_EAPOL_TX_BAD) == 0, "well-formed TR24 completions are not counted as malformed");
    ReplayCheck("D2", RingOpens(25) == 0 && RingCount(25) == 0, "no frame of any kind reaches TR25");
    Teardown();
}

static void ScenarioIdleGate(void) {
    Scenario("gate is closed before any association");
    if (!Boot()) { Teardown(); return; }
    UCHAR f[256], g[256];
    ULONG n = Eapol(f, FALSE, 0xa1), m = Eapol(g, TRUE, 0xa2), txFrom = FwTxCount(), rxFrom = OsRxCount();
    ULONG token = OsTxSubmit(f, n);
    FwQueueRx(1, g, m, 0, FALSE);
    OsPump(10);
    ReplayCheck("D6", TxIgnored(token) && FwTxCount() == txFrom, "EAPOL transmit is refused while idle");
    ReplayCheck("D6", RxDelivered(g, m, rxFrom) < 0, "EAPOL receive is dropped while idle");
    ReplayCheck("D6", ProbePort() && (PortSlot(P_GATE) & 0xff) == 0 && PortSlot(P_EAPOL_RX_CLOSED) == 1,
                "PortV1 shows the gate Closed and counts the EAPOL received while Closed");
    Teardown();
}

static void ScenarioStoppedQueues(void) {
    Scenario("packet queues stopped while unauthorized");
    if (!Associate("D11")) { Teardown(); return; }
    UCHAR f[256];
    ULONG n = Eapol(f, TRUE, 0xb1);
    OsSetRxPosting(FALSE);
    FwQueueRx(1, f, n, 0, FALSE);
    OsPump(5);
    OsStopQueues();
    FwQueueRx(1, f, n, 0, FALSE);
    OsPump(50);
    ReplayCheck("D11", OsStoppedQueueTouches() == 0 && !OsShimErrors(),
                "no ring access or notification reaches a cancelled and stopped queue");
    Teardown();
}

static void ScenarioGateClosers(USHORT Id, const char *Name) {
    Scenario(Name);
    if (!Associate("D6")) { Teardown(); return; }
    ULONG size = 0, from = OsIndicationCount();
    UCHAR *m1 = Id == WDI_TASK_DOT11_RESET ? ResetM1(&size, ++Tid) : RadioM1(&size, ++Tid, FALSE);
    OS_REQUEST *r = Send(Id, m1, &size);
    OsPump(200);
    UCHAR f[256];
    ULONG n = Eapol(f, FALSE, 0xc1), txFrom = FwTxCount();
    ULONG token = OsTxSubmit(f, n);
    OsPump(5);
    ReplayCheck("D6", r && r->Completed && NT_SUCCESS(r->Status), "the task completes");
    ReplayCheck("D6", TxIgnored(token) && RingCount(24, txFrom) == 0, "afterwards EAPOL transmit is refused (gate closed)");
    ReplayCheck("D6", FwCountCommand(131073) >= 1, "the firmware association is ended with 131073");
    UNREFERENCED_PARAMETER(from);
    Teardown();
}

static void ScenarioStop(void) {
    Scenario("device stop while unauthorized");
    if (!Associate("G1,D6")) { Teardown(); return; }
    UCHAR f[256];
    ULONG n = Eapol(f, TRUE, 0xd1);
    OsSetRxPosting(FALSE);
    FwQueueRx(1, f, n, 0, FALSE);
    OsPump(5);
    ULONG cmdFrom = FwCommandCount(), closes = OsCountRecord(PortName);
    OsStopQueues();
    OsTeardown();
    BOOLEAN clean = PoolLive() == 0 && OsLiveMemoryObjects() == 0 && OsOpenKeys() == 0;
    ReplayCheck("G1", OsDeletedObjectTouches() == 0 && !OsShimErrors(),
                "stop and release touch no adapter or queue WiFiCx already deleted");
    ReplayCheck("G1,D6", OsCountRecord(PortName) > closes && (PortSlot(P_GATE) & 0xff) == 0 && (PortSlot(P_GATE) >> 8) == 0,
                "the gate is Closed with nothing held when the device stops");
    ReplayCheck("G1", clean, "every pool allocation, WDF memory object and registry key is released");
    if (CountCommandsSince(131073, cmdFrom) == 0)
        ReplayNote("G1: device stop while associated sends no 131073; the platform quiesce ends DMA instead");
}

static void ScenarioFault(void) {
    Scenario("session fault while unauthorized");
    if (!Associate("G2")) { Teardown(); return; }
    ULONG from = OsIndicationCount();
    FwSetExec(3);
    OsPump(1500);
    LONG d = OsFindIndication(WDI_INDICATION_DISASSOCIATION, from);
    ReplayCheck("G2", FwFaulted() && FwRecoveryRequests() == 1, "the fault requests recovery exactly once");
    ReplayCheck("G2", d >= 0, "Windows is told it is disassociated");
    ReplayCheck("G2", (PortSlot(P_GATE) & 0xff) == 0, "PortV1 written at the close shows the gate Closed");
    UCHAR f[256];
    ULONG n = Eapol(f, FALSE, 0xe1), txFrom = FwTxCount();
    ULONG token = OsTxSubmit(f, n);
    OsPump(5);
    ReplayCheck("G2", TxIgnored(token) && FwTxCount() == txFrom, "nothing is transmitted on a faulted session");
    ReplayCheck("E8", FwRecoveryCapture(), "no key reached the device, so the recovery may capture firmware memory");
    FwSetExec(2);
    Teardown();
}

/* Key messages: each is dispatched below the scan frames, then everything the
 * rig can see is scanned for the synthetic key bytes. */
static OS_REQUEST *KeyRequest;
static VOID PumpDeep(PVOID Ms) { OsPump((ULONG)(ULONG_PTR)Ms); }
struct KeyOutcome { BOOLEAN Completed, Failed, Zeroed, Clean; NTSTATUS Status; NDIS_STATUS M3; };
/* Residue of the last SendKeys, per region, for cases that judge regions
 * separately (an unanswered install leaves its DMA slot to the device). */
static Residue KeyResidue, KeyResidueGroup;
/* KeyCase Expected: the message must fail, with any status. NDIS_STATUS_SUCCESS
 * (also 0) means the install must succeed, so "any failure" needs its own
 * value; no NDIS status is all ones. */
static const NDIS_STATUS KeyAnyFailure = (NDIS_STATUS)0xffffffffu;
static const ULONG RxcCommand = 0x33;
static BOOLEAN KeyWireOk(const FW_COMMAND *C, const KeySpec *Spec) {
    if (!C || C->Id != KeyCommand || C->Size != 0x58) return FALSE;
    const UCHAR *p = C->Bytes + 24;
    UCHAR wantType = Spec->Type == WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY ? 1 : 2;
    UCHAR wantIndex = Spec->Type == WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY ? 0 : (UCHAR)Spec->Id;
    const UCHAR *wantBssid = (wantType == 1 && Spec->Peer && Spec->PeerAddress) ? Spec->PeerAddress : ApBssid;
    return !memcmp(p, wantBssid, 6) && p[6] == wantType && p[7] == wantIndex &&
           p[8] == 5 && p[9] == 0 && p[10] == 16 && p[11] == 0 &&
           !memcmp(p + 12, Spec->Key, 16);
}
static KeyOutcome SendKeys(const KeySpec *Keys, ULONG Count, USHORT PortId, LONG Truncate = 0) {
    KeyOutcome o = {};
    ULONG size = 0;
    UCHAR *m1 = AddKeysM1(&size, Keys, Count, PortId, ++Tid);
    if (!m1) { ReplayCheck("infra", FALSE, "WDK generated the add-keys request"); return o; }
    ULONG sent = (ULONG)((LONG)size - Truncate);
    ULONG cmdFrom = FwCommandCount();
    KeyRequest = OsSend(WDI_SET_ADD_CIPHER_KEYS, m1, sent);
    RtlSecureZeroMemory(m1, size);
    FreeGenerated(m1);
    ReplayStackWipe(0x30000);
    Residue before = ScanEverything(PairwiseKey, cmdFrom);
    Residue beforeG = ScanEverything(GroupKey, cmdFrom);
    ReplayCheck("infra", !before.Total && !beforeG.Total, "rig hygiene: the key pattern exists only in the request buffer before dispatch");
    ReplayCallDeep(PumpDeep, (PVOID)(ULONG_PTR)3);
    Residue after = ScanEverything(PairwiseKey, cmdFrom);
    Residue afterG = ScanEverything(GroupKey, cmdFrom);
    KeyResidue = after;
    KeyResidueGroup = afterG;
    o.Clean = !after.Total && !afterG.Total;
    o.Completed = KeyRequest && KeyRequest->Completed;
    o.Status = o.Completed ? KeyRequest->Status : STATUS_PENDING;
    o.M3 = o.Completed ? M3Status(KeyRequest) : 0;
    o.Failed = o.Completed && !NT_SUCCESS(o.Status) && o.M3 != NDIS_STATUS_SUCCESS;
    o.Zeroed = o.Completed;
    for (ULONG i = 16; o.Zeroed && i < sent; ++i) o.Zeroed = KeyRequest->Buffer[i] == 0;
    return o;
}
static void KeyCase(const char *Ids, const char *Name, const KeySpec *Keys, ULONG Count, USHORT PortId,
                    NDIS_STATUS Expected, LONG Truncate = 0) {
    ULONG before = PortSlot(P_KEY_MSGS), commands = FwCommandCount();
    KeyOutcome o = SendKeys(Keys, Count, PortId, Truncate);
    /* NDIS_STATUS_SUCCESS in Expected means the install is meant to work, which
     * is what a 16-byte CCMP key does now; KeyAnyFailure means any failure. */
    BOOLEAN Wants = Expected == NDIS_STATUS_SUCCESS;
    if (Wants)
        ReplayCheck(Ids, o.Completed && NT_SUCCESS(o.Status) && KeyRequest && M3Status(KeyRequest) == NDIS_STATUS_SUCCESS, Name);
    else
        ReplayCheck(Ids, o.Failed && (Expected == KeyAnyFailure || o.M3 == Expected), Name);
    ReplayCheck("E1", o.Clean, "no key byte anywhere except the AciSetMasterKey payload that carries it");
    ReplayCheck("E1", o.Zeroed, "request buffer beyond the WDI header is zeroed before completion");
    /* The message that completes the handshake also opens the port: after the
     * keys the driver re-applies the country (9), power save off (7) and
     * firmware roam scans off (131094), each once, as Linux does. */
    ULONG master = CountCommandsSince(KeyCommand, commands), others = 0;
    static const ULONG opened[] = {9, 7, 131094};
    ULONG step = 0;
    BOOLEAN wireOk = master == Count;
    ULONG ki = 0;
    for (ULONG i = commands; i < FwCommandCount(); ++i) {
        if (FwCommand(i)->Id != KeyCommand) {
            while (step < 3 && opened[step] != FwCommand(i)->Id) ++step;
            if (ki < Count || step++ >= 3) ++others;
        }
        else if (ki < Count) { wireOk = wireOk && KeyWireOk(FwCommand(i), &Keys[ki]); ++ki; }
    }
    if (Wants) {
        ReplayCheck("E9", master == Count && others == 0,
                    "each installed key is exactly one AciSetMasterKey; only the port-open settings may follow");
        ReplayCheck("E4", wireOk,
                    "AciSetMasterKey carries BSSID, key type (1/2), key index, direct op 5, length 16 and key bytes");
    } else
        ReplayCheck("E9", FwCommandCount() == commands, "a rejected key message writes no firmware command of any id");
    ReplayCheck("E4,I2", PortSlot(P_KEY_MSGS) == before + 1 && PortSlot(P_KEY_STATUS) == (ULONG)o.Status,
                "PortV1 counts the message once and records the returned status");
}
static void ScenarioKeysNotAssociated(void) {
    Scenario("key message while not associated");
    if (!Boot()) { Teardown(); return; }
    KeySpec k = Pairwise();
    ProbePort();
    KeyCase("E3", "add-keys while not associated fails", &k, 1, Port, KeyAnyFailure);
    Teardown();
}
static void ScenarioKeys(void) {
    Scenario("WDI key messages while unauthorized");
    if (!Associate("E1,E2,E3,E4,E5,E6,E9")) { Teardown(); return; }
    ProbePort();
    KeySpec pw = Pairwise(), g1 = Group(1), both[2] = {Pairwise(), Group(2)};
    KeyCase("E4", "valid CCMP pairwise key for the BSSID installs to firmware", &pw, 1, Port, NDIS_STATUS_SUCCESS);
    ReplayCheck("E4", PortSlot(P_KEY_CIPHER) == WDI_CIPHER_ALGO_CCMP && PortSlot(P_KEY_TYPE) == WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY &&
                          PortSlot(P_KEY_LEN) == 16 && PortSlot(P_KEYS) == 1,
                "PortV1 describes the key by cipher, type and length only");
    KeyCase("E4", "valid CCMP group key index 1 installs to firmware", &g1, 1, Port, NDIS_STATUS_SUCCESS);
    ReplayCheck("E4", PortSlot(P_KEY_INDEX) == 1 && PortSlot(P_KEY_TYPE) == WDI_CIPHER_KEY_TYPE_GROUP_KEY,
                "PortV1 records the group key index");
    KeyCase("E4", "pairwise and group keys in one message both install", both, 2, Port, NDIS_STATUS_SUCCESS);
    KeyCase("E6", "re-key: a second add for the same pairwise key installs again", &pw, 1,
            Port, NDIS_STATUS_SUCCESS);
    KeySpec bad;
    bad = Pairwise(); bad.Length = 15;
    KeyCase("E2", "CCMP key of 15 bytes is an invalid parameter", &bad, 1, Port, NDIS_STATUS_INVALID_PARAMETER);
    bad = Pairwise(); bad.Length = 32; bad.Key = GroupKey;
    KeyCase("E2", "CCMP key of 32 bytes is an invalid parameter", &bad, 1, Port, NDIS_STATUS_INVALID_PARAMETER);
    bad = Group(0);
    KeyCase("E2", "group key index 0 is an invalid parameter", &bad, 1, Port, NDIS_STATUS_INVALID_PARAMETER);
    bad = Group(4);
    KeyCase("E2", "group key index 4 is an invalid parameter", &bad, 1, Port, NDIS_STATUS_INVALID_PARAMETER);
    bad = Pairwise(); bad.Peer = FALSE;
    KeyCase("E2", "pairwise key without a peer address is an invalid parameter", &bad, 1, Port, NDIS_STATUS_INVALID_PARAMETER);
    bad = Pairwise(); bad.PeerAddress = UnknownBssid;
    KeyCase("E2", "pairwise key for another peer is an invalid parameter", &bad, 1, Port, NDIS_STATUS_INVALID_PARAMETER);
    KeyCase("E2", "truncated add-keys message is rejected", &pw, 1, Port, NDIS_STATUS_INVALID_PARAMETER, 5);
    /* The WDK TLV generator refuses a zero-key message, so the driver's own
     * zero-key guard is unreachable from this rig. Recorded, not asserted, so
     * the hole is visible instead of reading as a driver failure. */
    ReplayNote("E2: the WDK generator will not build a zero-key add-keys message, so the driver's zero-key guard is not exercised here");
    KeyCase("E3", "add-keys for another port is rejected", &pw, 1, 5, KeyAnyFailure);
    WDI_CIPHER_ALGORITHM others[] = {WDI_CIPHER_ALGO_TKIP, WDI_CIPHER_ALGO_WEP40, WDI_CIPHER_ALGO_GCMP};
    static const char *names[] = {"TKIP key is not supported", "WEP-40 key is not supported", "GCMP key is not supported"};
    for (ULONG i = 0; i < 3; ++i) {
        bad = Pairwise();
        bad.Cipher = others[i];
        bad.Length = others[i] == WDI_CIPHER_ALGO_WEP40 ? 5 : 16;
        KeyCase("E5", names[i], &bad, 1, Port, NDIS_STATUS_NOT_SUPPORTED);
    }
    ReplayCheck("E9", OnlyKnownCommands(), "every firmware command in the run is one of the confirmed ids, key and authorization included");
    /* Payoff: a 16-byte CCMP key is on the device and the port opened, which
     * enables hardware-encrypted data and post-key EAPOL on TR25. */
    ReplayCheck("E4", PortSlot(P_KEYS_INSTALLED) >= 1, "at least one key reached the firmware");
    ReplayCheck("E4", (PortSlot(P_GATE) & 0xff) == 2, "the installed pairwise key (sent first here) opens the port");
    ReplayCheck("E4", PortSlot(P_HOST_AUTH) == 0 && RingOpens(25) == 1,
                "TR25 opened once after the pairwise key reached the firmware; re-keys do not reopen it");
    ReplayCheck("E10", PortSlot(P_PRIVACY_CMD) == 0x31 && PortSlot(P_PRIVACY_STATUS) == 0,
                "slots 37-38 still show the start-time probe answered by 0x31 after association and key installs");
    ReplayCheck("E3,E4", OsCountIndication(WDI_INDICATION_DISASSOCIATION) == 0,
                "key messages, accepted and rejected, leave the association intact");
    Teardown();
}

static void ScenarioDeleteDefaultExemption(void) {
    Scenario("delete-keys, default-key-id and exemption list while unauthorized");
    if (!Associate("E7")) { Teardown(); return; }
    ProbePort();
    ULONG del = PortSlot(P_DELETE), def = PortSlot(P_DEFAULT), size = 0;
    OS_REQUEST *d = Send(WDI_SET_DELETE_CIPHER_KEYS, DeleteKeysM1(&size, ++Tid), &size);
    OsPump(3);
    OS_REQUEST *k = Send(WDI_SET_DEFAULT_KEY_ID, DefaultKeyM1(&size, ++Tid, 1), &size);
    OsPump(3);
    OS_REQUEST *e = Send(WDI_SET_PRIVACY_EXEMPTION_LIST, ExemptionM1(&size, ++Tid), &size);
    OsPump(3);
    ReplayCheck("E7", d && d->Completed && NT_SUCCESS(d->Status) && M3Status(d) == NDIS_STATUS_SUCCESS,
                "delete-keys succeeds");
    ReplayCheck("E7", k && k->Completed && NT_SUCCESS(k->Status) && M3Status(k) == NDIS_STATUS_SUCCESS,
                "default-key-id succeeds");
    ReplayCheck("E7", e && e->Completed && NT_SUCCESS(e->Status) && M3Status(e) == NDIS_STATUS_SUCCESS,
                "privacy-exemption list succeeds");
    ReplayCheck("E7,I2", PortSlot(P_DELETE) == del + 1 && PortSlot(P_DEFAULT) == def + 1 && PortSlot(P_DEFAULT_ID) == 1,
                "each is counted once and the default key id recorded");
    ReplayCheck("E7", PortSlot(P_EXEMPT_N) == 1 && PortSlot(P_EXEMPT_ACTION) == WDI_EXEMPT_ALWAYS &&
                          PortSlot(P_EXEMPT_TYPE) == WDI_EXEMPT_PACKET_TYPE_BOTH,
                "the 0x888e exemption entry is recorded by action and packet type");
    UCHAR f[256];
    ULONG n = Eapol(f, FALSE, 0xf1), txFrom = FwTxCount();
    OsTxSubmit(f, n);
    OsPump(5);
    ReplayCheck("E7", OsCountIndication(WDI_INDICATION_DISASSOCIATION) == 0 && TxOnRing(24, f, n, txFrom),
                "the link is kept: no disassociation and EAPOL still goes out on TR24");
    Teardown();
}

/* One IPv4 frame from Windows. Out = FALSE: refused at the gate, nothing on any
 * ring. Out = TRUE: accepted and sent on TR25 byte for byte. */
static BOOLEAN DataTx(UCHAR Tag, BOOLEAN Out) {
    UCHAR f[256];
    ULONG n = Ipv4(f, FALSE, Tag), txFrom = FwTxCount();
    ULONG token = OsTxSubmit(f, n);
    OsPump(5);
    if (Out) return TxReturned(token) && !TxIgnored(token) && TxOnRing(25, f, n, txFrom) && RingCount(24, txFrom) == 0;
    return TxIgnored(token) && FwTxCount() == txFrom;
}
static ULONG GateState(void) { return PortSlot(P_GATE) & 0xff; }

static void ScenarioKeyRefused(void) {
    Scenario("firmware refuses AciSetMasterKey");
    if (!Associate("E4,E9")) { Teardown(); return; }
    ProbePort();
    KeySpec pw = Pairwise();
    ULONG commands = FwCommandCount(), installed = PortSlot(P_KEYS_INSTALLED);
    FwSetReply(KeyCommand, 9);
    KeyOutcome o = SendKeys(&pw, 1, Port);
    ReplayCheck("E4", o.Failed && GateState() == 1 && PortSlot(P_KEYS_INSTALLED) == installed &&
                          PortSlot(P_KEY_STATUS) == (ULONG)o.Status,
                "a refused AciSetMasterKey fails the add; the port stays EapolOnly and slot 40 is unchanged");
    ReplayCheck("E4,E9", CountCommandsSince(KeyCommand, commands) == 1 && FwCommandCount() == commands + 1 && RingOpens(25) == 0,
                "the refused install is the only command: no host authorization and no TR25 open follow it");
    ReplayCheck("E1", o.Clean && o.Zeroed, "no key byte outside the refused command's payload; request buffer zeroed");
    ReplayCheck("E4", DataTx(0x35, FALSE), "a data frame is still refused at the gate");
    ReplayCheck("E4", !FwFaulted() && FwRecoveryRequests() == 0 && OsCountIndication(WDI_INDICATION_DISASSOCIATION) == 0,
                "the refusal neither faults the session nor drops the association");
    Teardown();
}

static void ScenarioPostKeyEapolAndM4Flush(void) {
    Scenario("RXC 0x888E bypass at start, M4 plaintext flush before PTK, and post-key EAPOL on TR25");
    if (!Associate("E4,E9")) { Teardown(); return; }
    ProbePort();
    LONG cfgIdx = FwFindCommand(1, 0), rxcIdx = FwFindCommand(RxcCommand, 0), startIdx = FwFindCommand(2, 0);
    static const UCHAR wantRxc[12] = {0x59, 0x01, 0x08, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    BOOLEAN rxcOk = cfgIdx >= 0 && rxcIdx > cfgIdx && startIdx > rxcIdx &&
                    FwCommand((ULONG)rxcIdx)->Size == 36 &&
                    !memcmp(FwCommand((ULONG)rxcIdx)->Bytes + 24, wantRxc, sizeof(wantRxc));
    ReplayCheck("E9", rxcOk,
                "AciRxClassifierManagement (0x33) TLV 345 disables STA EAPOL L2 rule before AciStartInterface");
    /* Submit M4 and pump 1 ms so WifiAdvanceTx pushes M4 into W->Tx at the end
     * of the tick (not yet posted to TR24). Pairwise key install must then
     * flush M4 onto TR24 (plaintext) before sending AciSetMasterKey. */
    UCHAR m4[256], rekey[256];
    ULONG m4Len = Eapol(m4, FALSE, 0x44), rekeyLen = Eapol(rekey, FALSE, 0x66);
    ULONG txBefore = FwTxCount(), cmdBefore = FwCommandCount();
    OsTxSubmit(m4, m4Len);
    OsPump(1);
    ReplayCheck("infra", FwTxCount() == txBefore, "M4 is queued in driver TX FIFO before add-keys runs");
    KeySpec pw = Pairwise();
    KeyOutcome o = SendKeys(&pw, 1, Port);
    LONG keyIdx = FwFindCommand(KeyCommand, cmdBefore);
    BOOLEAN m4BeforeKey = TxOnRing(24, m4, m4Len, txBefore) && keyIdx >= 0 &&
                          FwTx(txBefore)->Time <= FwCommand((ULONG)keyIdx)->Time;
    ReplayCheck("E4", o.Completed && NT_SUCCESS(o.Status) && GateState() == 2 && m4BeforeKey,
                "pre-key M4 flushes plaintext on TR24 before PTK AciSetMasterKey is sent");
    /* Once Open, post-key EAPOL (GTK rekey M2) must go to TR25 (encrypted). */
    ULONG txAfter = FwTxCount();
    OsTxSubmit(rekey, rekeyLen);
    OsPump(5);
    ReplayCheck("E4", TxOnRing(25, rekey, rekeyLen, txAfter) && RingCount(24, txAfter) == 0,
                "with the port Open, post-key EAPOL transmits on TR25 (hardware encrypted), not TR24");
    ReplayCheck("E4", DataTx(0x37, TRUE), "with the port Open a data frame goes out on TR25");
    Teardown();
}

/* The port opens on this association's pairwise key only: a group key that
 * arrives first is installed and waits, and a pairwise key installed for an
 * earlier association does not count for the next one. */
static void ScenarioGroupKeyFirst(void) {
    Scenario("group key before the pairwise key, and again after a re-association");
    if (!Associate("E4")) { Teardown(); return; }
    ProbePort();
    KeySpec g1 = Group(1), g2 = Group(2), pw = Pairwise();
    KeyCase("E4", "a group key alone installs (one AciSetMasterKey, success)", &g1, 1, Port, NDIS_STATUS_SUCCESS);
    ReplayCheck("E4", GateState() == 1 && PortSlot(P_KEYS_INSTALLED) == 1 && RingOpens(25) == 0,
                "a group key alone leaves the port EapolOnly: no TR25 open");
    ReplayCheck("E4", DataTx(0x38, FALSE), "after the group key alone a data frame is still refused at the gate");
    KeyCase("E4", "the pairwise key after it installs", &pw, 1, Port, NDIS_STATUS_SUCCESS);
    ReplayCheck("E4", GateState() == 2 && PortSlot(P_HOST_AUTH) == 0 && PortSlot(P_KEYS_INSTALLED) == 2 &&
                          RingOpens(25) == 1,
                "the pairwise key opens the port: TR25 opened once");
    ReplayCheck("E4", DataTx(0x39, TRUE), "with the port Open a data frame goes out on TR25");
    ULONG size = 0;
    OS_REQUEST *d = Send(WDI_TASK_DISCONNECT, DisconnectM1(&size, ++Tid), &size);
    OsPump(200);
    FW_CONNECT_SCRIPT good = Script(0);
    AddEvent(good, 5, 0x80000001, 0);
    FwSetConnectScript(&good);
    ConnectRun r = StartConnect(Wpa2());
    FinishConnect(r);
    OsPump(5);
    ProbePort();
    BOOLEAN again = d && d->Completed && Succeeded(r) && GateState() == 1 && PortSlot(P_KEYS_INSTALLED) == 0;
    ReplayCheck("E4", again, "after a disconnect task the next association starts EapolOnly with no key counted");
    ULONG opens = RingOpens(25);
    KeyCase("E4", "a group key on the new association installs", &g2, 1, Port, NDIS_STATUS_SUCCESS);
    ReplayCheck("E4", again && GateState() == 1 && RingOpens(25) == opens,
                "the previous association's pairwise key does not let a group key open the new association");
    ReplayCheck("E4", again && DataTx(0x3a, FALSE), "on the new association a data frame is refused until its own pairwise key");
    KeyCase("E4", "the new association's pairwise key installs", &pw, 1, Port, NDIS_STATUS_SUCCESS);
    ReplayCheck("E4", again && GateState() == 2 && PortSlot(P_HOST_AUTH) == 0 && RingOpens(25) == opens,
                "the new association's own pairwise key opens it without reopening TR25");
    Teardown();
}

/* The probe's no-fault timeout is for the read-only probe only: a key install
 * that the firmware fetches and never answers is an ambiguous completion and
 * must fault the session. A key byte did reach the device, so the recovery it
 * requests must not capture firmware memory. */
static void ScenarioKeyUnanswered(void) {
    Scenario("AciSetMasterKey fetched and never answered");
    if (!Associate("E4,E8,E10")) { Teardown(); return; }
    ProbePort();
    KeySpec pw = Pairwise();
    ULONG commands = FwCommandCount(), installed = PortSlot(P_KEYS_INSTALLED);
    FwSetReply(KeyCommand, FW_NONE);
    KeyOutcome o = SendKeys(&pw, 1, Port);
    OsPump(1500);
    ReplayCheck("E4", o.Failed && PortSlot(P_KEYS_INSTALLED) == installed && GateState() != 2 &&
                          RingOpens(25) == 0,
                "an unanswered install fails the add and opens nothing: no TR25, port not Open");
    ReplayCheck("E10", FwFaulted() && CountCommandsSince(KeyCommand, commands) == 1 &&
                           PortSlot(P_KEY_STATUS) == (ULONG)STATUS_IO_TIMEOUT,
                "a normal command fetched and never answered faults the session (the probe's timeout rule does not spread)");
    ReplayCheck("E8", FwRecoveryRequests() == 1 && !FwRecoveryCapture(),
                "a key byte reached the device, so recovery is requested once and without firmware-memory capture");
    ULONG outside = KeyResidue.Total - KeyResidue.Window + KeyResidueGroup.Total - KeyResidueGroup.Window;
    ReplayCheck("E1", outside == 0 && o.Zeroed,
                "no key byte in records, indications, pool, stack, device context or command history; request buffer zeroed");
    if (KeyResidue.Window)
        ReplayNote("E1: after the unanswered install the key stays in its DMA command slot, which the driver leaves to the "
                   "device after an ambiguous completion (KEY-INSTALL.md); the recovery reloads the firmware");
    Teardown();
}

/* Start-time AciGetPrivacyConfig probe. Reply policies are installed between
 * the firmware-model reset in OsBoot and FwRadioStart (Boot's StartPolicy). */
static LONG ProbeReply31, ProbeReply70031;
static VOID ProbePolicy(void) {
    FwSetReply(0x31, ProbeReply31);
    FwSetReply(0x70031, ProbeReply70031);
}
struct ProbeCase {
    const char *Name, *Slots;
    LONG Reply31, Reply70031;
    ULONG Sent70031, Command;
    NTSTATUS Status;
};
/* Throughput behaviour from the Linux reference, with the shipping registry
 * defaults (the fake registry holds no values): roam scans off at port open,
 * the firmware's measured link rate reported, a scan while data moves answered
 * from the cache, and a malformed RX completion skipped instead of stalling. */
static void Put32(UCHAR *P, ULONG V) { P[0] = (UCHAR)V; P[1] = (UCHAR)(V >> 8); P[2] = (UCHAR)(V >> 16); P[3] = (UCHAR)(V >> 24); }
static void ScenarioThroughput(void) {
    Scenario("throughput: roam scans off, measured link rate, busy scans from cache, RX bad completion skipped");
    if (!Associate("J1,J2,J3,J4")) { Teardown(); return; }
    ProbePort();
    /* Command 20 reply: 8 fixed bytes, then TLV 268 (115 bytes): RSSI -52,
     * center channel 42, 5 GHz, width code 6 = 80 MHz with primary 36. */
    static UCHAR status[8 + 4 + 115];
    memset(status, 0, sizeof(status));
    status[8] = 268 & 0xff; status[9] = 268 >> 8; status[10] = 115;
    status[12 + 1] = (UCHAR)-52; status[12 + 16] = 42; status[12 + 17] = 1; status[12 + 18] = 6;
    FwSetReplyPayload(20, status, sizeof(status));
    /* Statistics reply: TLV 0xf901 (0xb4 bytes), TX kbit/s at +0x24, RX at +0xb0. */
    static UCHAR stats[4 + 0xb4];
    memset(stats, 0, sizeof(stats));
    stats[0] = 0x01; stats[1] = 0xf9; stats[2] = 0xb4;
    Put32(stats + 4 + 0x24, 1200950); Put32(stats + 4 + 0xb0, 1080900);
    FwSetReplyPayload(0xb0001, stats, sizeof(stats));
    ULONG cmdFrom = FwCommandCount(), indFrom = OsIndicationCount();
    KeySpec pw = Pairwise();
    KeyOutcome o = SendKeys(&pw, 1, Port);
    ReplayCheck("J1", o.Completed && NT_SUCCESS(o.Status) && GateState() == 2 &&
                          CountCommandsSince(0x20016, cmdFrom) == 1 && !FwFaulted(),
                "opening the port turns the firmware's own roam/background scans off, once (0x20016)");
    OsPump(2500);
    ULONG64 tx = 0, rx = 0;
    OsLinkSpeeds(&tx, &rx);
    ReplayCheck("J2", CountCommandsSince(20, cmdFrom) >= 1 && CountCommandsSince(0xb0001, cmdFrom) >= 1 &&
                          tx == 1200950000ULL && rx == 1080900000ULL && !FwFaulted(),
                "the firmware's measured TX/RX rates reach NetAdapterCx as the link speed");
    LONG last = -1;
    for (LONG i = OsFindIndication(WDI_INDICATION_LINK_STATE_CHANGE, indFrom); i >= 0;
         i = OsFindIndication(WDI_INDICATION_LINK_STATE_CHANGE, (ULONG)i + 1))
        last = i;
    BOOLEAN linkOk = FALSE;
    if (last >= 0) {
        const OS_INDICATION *ind = OsIndication((ULONG)last);
        WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS parsed;
        TLV_CONTEXT ctx = {0, WDI_VERSION_LATEST};
        if (ParseWdiIndicationLinkStateChangeFromIhv(ind->Length - sizeof(WDI_MESSAGE_HEADER),
                                                     ind->Bytes + sizeof(WDI_MESSAGE_HEADER), &ctx, &parsed) ==
            NDIS_STATUS_SUCCESS) {
            linkOk = parsed.LinkStateChangeParameters.TxLinkSpeed == 1200950 &&
                     parsed.LinkStateChangeParameters.RxLinkSpeed == 1080900 && parsed.LinkInfo.ElementCount == 1 &&
                     parsed.LinkInfo.pElements[0].Bandwidth == 80 && parsed.LinkInfo.pElements[0].ChannelNumber == 36 &&
                     parsed.LinkInfo.pElements[0].RSSI == -52;
            CleanupParsedWdiIndicationLinkStateChangeFromIhv(&parsed);
        }
    }
    ReplayCheck("J2", linkOk, "WiFiCx gets a link-state indication with the measured rates, width, primary channel and RSSI");
    ULONG scansBefore = FwCountCommand(65551), from = OsIndicationCount(), size = 0;
    BOOLEAN sent = TRUE;
    for (UCHAR k = 0; k < 30; ++k) sent = sent && DataTx((UCHAR)(0x41 + k), TRUE);
    ReplayCheck("J3", sent, "precondition: 30 data frames go out on TR25 (a busy link)");
    OsPump(600); /* the timer closes the 500 ms traffic window */
    Send(WDI_TASK_SCAN, ScanM1(&size, ++Tid), &size);
    BOOLEAN done = OsPumpUntilIndication(WDI_INDICATION_SCAN_COMPLETE, from, 1000);
    LONG c = OsFindIndication(WDI_INDICATION_SCAN_COMPLETE, from);
    ReplayCheck("J3", done && c >= 0 && Header(OsIndication((ULONG)c)).Status == NDIS_STATUS_SUCCESS &&
                          FwCountCommand(65551) == scansBefore &&
                          OsFindIndication(WDI_INDICATION_BSS_ENTRY_LIST, from) >= 0,
                "a scan while data moves completes from the cache, the radio stays on channel");
    OsPump(3000);
    from = OsIndicationCount(); size = 0;
    Send(WDI_TASK_SCAN, ScanM1(&size, ++Tid), &size);
    done = OsPumpUntilIndication(WDI_INDICATION_SCAN_COMPLETE, from, 4000);
    ReplayCheck("J3", done && FwCountCommand(65551) > scansBefore && !FwFaulted(),
                "once the link has been idle the scan runs in the firmware again");
    UCHAR f[256];
    ULONG n = Ipv4(f, TRUE, 0x52), rxFrom = OsRxCount();
    FwQueueRxBad(1);
    FwQueueRx(2, f, n, 0, FALSE);
    OsPump(10);
    ReplayCheck("J4", RxDelivered(f, n, rxFrom) >= 0 && !FwFaulted(),
                "a malformed RX completion is skipped and its buffer reposted; the next frame is delivered");
    OsPump(10000);
    const OS_RECORD *perf = OsLastRecord("AppleCentauriWifiPerfV1");
    ULONG words[24] = {};
    if (perf && perf->Length == sizeof(words)) memcpy(words, perf->Bytes, sizeof(words));
    ReplayCheck("J2,I1", perf && words[0] == 0x32505743u && words[4] >= 1 && words[13] == 0 &&
                             words[18] == 1200950 && words[19] == 1080900 && (words[20] & 0xffff) == 80 &&
                             words[22] >= 1,
                "AppleCentauriWifiPerfV1 records the skipped completion, roam-scan-off status, rates and cached scans");
    Teardown();
}

static void ScenarioPrivacyProbe(void) {
    static const ProbeCase cases[] = {
        {"privacy probe: 0x31 answered", "slot 37 = 0x31, slot 38 = 0; 0x70031 is never sent",
         0, 0, 0, 0x31, STATUS_SUCCESS},
        {"privacy probe: 0x31 refused, 0x70031 answered", "slot 37 = 0x70031, slot 38 = 0",
         5, 0, 1, 0x70031, STATUS_SUCCESS},
        {"privacy probe: 0x31 fetched and never answered, 0x70031 answered", "slot 37 = 0x70031, slot 38 = 0",
         FW_NONE, 0, 1, 0x70031, STATUS_SUCCESS},
        {"privacy probe: neither opcode answered", "slot 37 = 0, slot 38 = STATUS_IO_TIMEOUT",
         FW_NONE, FW_NONE, 1, 0, STATUS_IO_TIMEOUT},
        {"privacy probe: both opcodes refused", "slot 37 = 0, slot 38 = STATUS_DEVICE_PROTOCOL_ERROR",
         5, 6, 1, 0, STATUS_DEVICE_PROTOCOL_ERROR},
    };
    for (ULONG k = 0; k < RTL_NUMBER_OF(cases); ++k) {
        const ProbeCase &c = cases[k];
        Scenario(c.Name);
        ProbeReply31 = c.Reply31;
        ProbeReply70031 = c.Reply70031;
        BOOLEAN booted = Boot(FALSE, ProbePolicy);
        ReplayCheck("E10", booted && !FwFaulted() && FwRecoveryRequests() == 0,
                    "the start completes and a WiFiCx scan works, with no fault and no recovery request");
        if (!booted) { Teardown(); continue; }
        BOOLEAN probed = ProbePort();
        ReplayCheck("E10", probed && FwCountCommand(0x31) == 1 && FwCountCommand(0x70031) == c.Sent70031 &&
                               PortSlot(P_PRIVACY_CMD) == c.Command && PortSlot(P_PRIVACY_STATUS) == (ULONG)c.Status,
                    c.Slots);
        ReplayCheck("E9", OnlyKnownCommands(), "every firmware command of this start is one of the confirmed ids");
        FW_CONNECT_SCRIPT good = Script(0);
        AddEvent(good, 5, 0x80000001, 0);
        FwSetConnectScript(&good);
        ConnectRun r = StartConnect(Wpa2());
        FinishConnect(r);
        OsPump(5);
        ProbePort();
        ReplayCheck("E10", Succeeded(r) && !FwFaulted() && PortSlot(P_ASSOCS) >= 1 &&
                               PortSlot(P_PRIVACY_CMD) == c.Command && PortSlot(P_PRIVACY_STATUS) == (ULONG)c.Status,
                    "a connect then associates, and slots 37-38 are unchanged by the association");
        Teardown();
    }
}

static ULONG Ioctl(ULONG Function) { return (0x22u << 16) | (3u << 14) | (Function << 2); }
static void ScenarioIoctls(void) {
    Scenario("legacy diagnostic IOCTLs");
    if (!Boot()) { Teardown(); return; }
    UCHAR in[256], out[sizeof(ULONG) * 2 + 64 * 48];
    ULONG_PTR info = 0;
    for (ULONG i = 0; i < sizeof(in); ++i) in[i] = (UCHAR)(0x20 + (i % 90));
    ULONG commands = FwCommandCount();
    NTSTATUS a = OsIoctl(Ioctl(0xa12), in, 140, NULL, 0, &info);
    NTSTATUS b = OsIoctl(Ioctl(0xa14), in, 136, NULL, 0, &info);
    ReplayCheck("F2", a == STATUS_INVALID_DEVICE_REQUEST && b == STATUS_INVALID_DEVICE_REQUEST,
                "the retired connect (0xa12) and key-staging (0xa14) codes complete as invalid device requests");
    ReplayCheck("F1,F2", FwCommandCount() == commands && !FwFaulted(), "neither reaches the firmware or faults the session");
    NTSTATUS st = OsIoctl((0x22u << 16) | (1u << 14) | (0xa10u << 2), NULL, 0, out, 64, &info);
    ULONG version = out[0] | (out[1] << 8);
    ReplayCheck("F3", NT_SUCCESS(st) && info == 40 && version >= 1, "the status IOCTL still answers");
    NTSTATUS sc = OsIoctl(Ioctl(0xa11), NULL, 0, out, sizeof(out), &info);
    ReplayCheck("F3", NT_SUCCESS(sc) && info >= 8 && out[4] >= 1, "the scan IOCTL still scans and returns the AP");
    Teardown();
}

static void ScenarioCapabilities(void) {
    Scenario("station and device capabilities advertised to Windows");
    if (!Boot(TRUE)) { Teardown(); return; }
    OS_CAPS caps;
    OsCaps(&caps);
    ReplayCheck("H2", caps.Station && caps.MfpCapable == 0 && caps.MulticastMgmt == 0 && caps.HostFips == 0,
                "no management frame protection or FIPS mode is advertised");
    ReplayCheck("H2", caps.Device && !caps.FastTransition && !caps.Sae, "no fast transition or SAE is advertised");
    BOOLEAN pairsOk = caps.Unicast > 0, open = FALSE;
    for (ULONG i = 0; i < caps.Unicast + caps.Multicast && i < 16; ++i) {
        BOOLEAN psk = caps.Pairs[i][0] == DOT11_AUTH_ALGO_RSNA_PSK && caps.Pairs[i][1] == DOT11_CIPHER_ALGO_CCMP;
        BOOLEAN ent = caps.Pairs[i][0] == DOT11_AUTH_ALGO_RSNA && caps.Pairs[i][1] == DOT11_CIPHER_ALGO_CCMP;
        BOOLEAN none = caps.Pairs[i][0] == DOT11_AUTH_ALGO_80211_OPEN && caps.Pairs[i][1] == DOT11_CIPHER_ALGO_NONE;
        pairsOk = pairsOk && (psk || ent || none);
        open = open || none;
    }
    ReplayCheck("H2", pairsOk, "only RSNA-PSK/CCMP, RSNA/CCMP (WifiEnterprise) and open/none pairs are advertised");
    ReplayCheck("H1", caps.ExemptionListSize >= 1, "a privacy-exemption list for EAPOL can be set (size advertised)");
    ReplayCheck("H2", open, "open/none is advertised: open joins are built (see open-connect)");
    Teardown();
}

/* Open network: the same 131072 command with no security fields. There is no
 * handshake and so no key; the port opens as part of the join. */
static void ScenarioOpenConnect(void) {
    Scenario("open-connect: join with no security, data allowed with no key");
    if (!Boot(TRUE)) { Teardown(); return; }
    ConnectSpec s = {OpenBssid, 6, WDI_BAND_ID_2400, OpenSsid, sizeof(OpenSsid) - 1, WDI_AUTH_ALGO_80211_OPEN,
                     WDI_CIPHER_ALGO_NONE, FALSE};
    FW_CONNECT_SCRIPT good = Script(0);
    AddEvent(good, 5, 0x80000001, 0);
    FwSetConnectScript(&good);
    ULONG keys = CountCommandsSince(KeyCommand, 0);
    ConnectRun c = StartConnect(s);
    FinishConnect(c);
    OsPump(20);
    LONG cmd = FwFindCommand(131072, c.CommandFrom);
    const FW_COMMAND *join = cmd >= 0 ? FwCommand((ULONG)cmd) : NULL;
    ReplayCheck("H2", join != NULL, "an open-network connect sends firmware command 131072");
    if (join) {
        const UCHAR *p = join->Bytes + 24;
        ULONG size = join->Size - 24, count = 0;
        USHORT order[16], len = 0;
        BOOLEAN exact = FALSE, clear = size >= 0x6c;
        (void)FindTlv(p, size, 304, &len, order, &count, &exact);
        for (ULONG i = 0x47; clear && i < 0x6c; ++i) clear = p[i] == 0;
        ReplayHex("open-connect-payload", p, size);
        ReplayCheck("H2", clear, "cipher, key management and key fields are all zero");
        ReplayCheck("H2", exact && count == 4 && order[0] == 304 && order[1] == 0xf913 && order[2] == 342 && order[3] == 376,
                    "TLVs are 304, 0xf913, 342, 376: no RSN element and no PMF setting");
    }
    Assoc a = ParseAssoc(c.Assoc);
    ReplayCheck("H2", Succeeded(c) && a.Parsed && a.Success && a.Authorized,
                "association result reports success with PortAuthorized = 1");
    ReplayCheck("H2", CountCommandsSince(KeyCommand, 0) == keys && CountCommandsSince(131094, c.CommandFrom) == 1 &&
                          RingOpens(25) == 1,
                "the port opens with one authorize command, one TR25 open and no key");
    UCHAR f[256], g[256];
    ULONG n = Ipv4(f, FALSE, 0x41), m = Ipv4(g, TRUE, 0x42), txFrom = FwTxCount(), rxFrom = OsRxCount();
    (void)OsTxSubmit(f, n);
    OsPump(10);
    FwQueueRx(1, g, m, 0, FALSE);
    OsPump(10);
    ReplayCheck("H2", RingCount(25, txFrom) == 1 && RxDelivered(g, m, rxFrom) >= 0, "data flows both ways after the open join");
    ReplayCheck("H2", !FwFaulted() && FwRecoveryRequests() == 0, "no fault and no recovery");
    Teardown();
    /* Same request, firmware refuses it: nothing may be left open. */
    if (!Boot(TRUE)) { Teardown(); return; }
    FW_CONNECT_SCRIPT refused = Script(0x187);
    FwSetConnectScript(&refused);
    ConnectRun r = StartConnect(s);
    FinishConnect(r);
    ReplayCheck("H2", r.Complete >= 0 && r.CompleteStatus != NDIS_STATUS_SUCCESS && !AnySuccessAssoc(r.From) &&
                          CountCommandsSince(131094, r.CommandFrom) == 0 && RingOpens(25) == 0,
                "a refused open join fails cleanly and opens no port");
    Teardown();
}

/* Positive control for refusal checks: in the same session a valid request
 * does reach the firmware and associate; it is then disconnected by Windows. */
static BOOLEAN Control(void) {
    FW_CONNECT_SCRIPT good = Script(0);
    AddEvent(good, 5, 0x80000001, 0);
    FwSetConnectScript(&good);
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c);
    BOOLEAN ok = FwFindCommand(131072, c.CommandFrom) >= 0 && Succeeded(c);
    ULONG size = 0;
    Send(WDI_TASK_DISCONNECT, DisconnectM1(&size, ++Tid), &size);
    OsPump(200);
    if (!ok) ReplayNote("positive control failed: a valid connect did not reach the firmware and associate");
    return ok;
}
static BOOLEAN ControlOk;
static void BadInput(const char *Name, const ConnectSpec &S) {
    ULONG commands = FwCommandCount(), probe = 0;
    UCHAR *m1 = ConnectM1(&probe, S, Port, 0x7fff);
    if (!m1) {
        ReplayCheck("A3", S.SsidLength > 32, "the WDK generator itself refuses a connect with an SSID over 32 bytes");
        return;
    }
    FreeGenerated(m1);
    ConnectRun c = StartConnect(S);
    FinishConnect(c);
    ReplayCheck("A3", ControlOk && CountCommandsSince(131072, commands) == 0 && !AnySuccessAssoc(c.From) &&
                          (c.Complete < 0 || c.CompleteStatus != NDIS_STATUS_SUCCESS) &&
                          (!c.Request || !c.Request->Completed || c.Complete >= 0 || !NT_SUCCESS(c.Request->Status)),
                Name);
}
static void ScenarioBadInput(void) {
    Scenario("bad connect input is refused before any command");
    if (!Boot(TRUE)) { Teardown(); return; }
    ControlOk = Control();
    ConnectSpec s = Wpa2();
    s.SsidLength = 0;
    BadInput("empty SSID is refused with no command", s);
    s = Wpa2();
    s.Ssid = "N1-thirty-three-byte-ssid-for-A3!";
    s.SsidLength = 33;
    BadInput("33-byte SSID is refused with no command", s);
    s = Wpa2();
    s.Bssid = UnknownBssid;
    s.Ssid = "N1-nowhere";
    s.SsidLength = 10;
    BadInput("network in neither the scan nor the known table is refused with no command", s);
    s = Wpa2();
    s.Bssid = OpenBssid;
    s.Channel = 6;
    s.Band = WDI_BAND_ID_2400;
    s.Ssid = OpenSsid;
    s.SsidLength = sizeof(OpenSsid) - 1;
    BadInput("network that is not WPA2-CCMP is refused with no command", s);
    s = Wpa2();
    s.Cipher = WDI_CIPHER_ALGO_TKIP;
    BadInput("TKIP connect request is refused with no command", s);
    s = Wpa2();
    s.Auth = WDI_AUTH_ALGO_80211_OPEN;
    s.Cipher = WDI_CIPHER_ALGO_NONE;
    BadInput("protected network is never joined as an open one", s);
    ReplayCheck("A3", ControlOk && !FwFaulted(), "refusals leave the session healthy");
    Teardown();
}

static void ScenarioWrongState(void) {
    Scenario("connect in the wrong state");
    if (!Boot()) { Teardown(); return; }
    ControlOk = Control();
    ULONG size = 0;
    OS_REQUEST *off = Send(WDI_TASK_SET_RADIO_STATE, RadioM1(&size, ++Tid, FALSE), &size);
    OsPump(20);
    ULONG commands = FwCommandCount();
    ConnectRun c = StartConnect(Wpa2());
    FinishConnect(c, 2000);
    ReplayCheck("A4", ControlOk && off && off->Completed && CountCommandsSince(131072, commands) == 0 &&
                          !AnySuccessAssoc(c.From),
                "radio off: connect refused, no command");
    Send(WDI_TASK_SET_RADIO_STATE, RadioM1(&size, ++Tid, TRUE), &size);
    OsPump(20);
    Send(WDI_TASK_SCAN, ScanM1(&size, ++Tid), &size);
    OsPump(1);
    FW_CONNECT_SCRIPT good = Script(0);
    AddEvent(good, 5, 0x80000001, 0);
    FwSetConnectScript(&good);
    ConnectRun d = StartConnect(Wpa2());
    FinishConnect(d);
    OsPump(4000);
    BOOLEAN clean = TRUE;
    for (ULONG i = 0; i < FwCommandCount(); ++i)
        if (FwCommand(i)->Id == 131072 && FwCommand(i)->ScanActive) clean = FALSE;
    ReplayCheck("A4", ControlOk && Succeeded(d) && clean, "no join command is written while a firmware scan is active");
    Teardown();
    if (!Boot()) { Teardown(); return; }
    FwSetReady(FALSE);
    commands = FwCommandCount();
    ConnectRun e = StartConnect(Wpa2());
    FinishConnect(e, 2000);
    ReplayCheck("A4", ControlOk && CountCommandsSince(131072, commands) == 0 && !AnySuccessAssoc(e.From),
                "device not ready: connect refused, no command");
    FwSetReady(TRUE);
    FwSetExec(3);
    OsPump(10);
    commands = FwCommandCount();
    ConnectRun f = StartConnect(Wpa2());
    FinishConnect(f, 2000);
    ReplayCheck("A4", ControlOk && FwFaulted() && CountCommandsSince(131072, commands) == 0 && !AnySuccessAssoc(f.From),
                "faulted session: connect refused, no command");
    FwSetExec(2);
    Teardown();
}

static void ScenarioMaxSsid(void) {
    Scenario("largest request: 32-byte SSID, nonzero RSN capabilities, probe-response BSS");
    if (!Boot(TRUE)) { Teardown(); return; }
    FW_CONNECT_SCRIPT s = Script(0);
    AddEvent(s, 5, 0x80000001, 0);
    FwSetConnectScript(&s);
    ConnectSpec spec = {LongBssid, 11, WDI_BAND_ID_2400, LongSsid, 32, WDI_AUTH_ALGO_RSNA_PSK, WDI_CIPHER_ALGO_CCMP, FALSE};
    ConnectRun c = StartConnect(spec);
    FinishConnect(c);
    LONG cmd = FwFindCommand(131072, c.CommandFrom);
    UCHAR expected[1024];
    ULONG n = ExpectedJoin(expected, LongBssid, 11, 0, LongSsid, 32, 0x000c);
    const FW_COMMAND *j = cmd >= 0 ? FwCommand((ULONG)cmd) : NULL;
    ReplayCheck("A2,A5", j && j->Size == 24 + n && !memcmp(j->Bytes + 24, expected, n) && n <= 1024,
                "the largest request is byte-exact and its TLV area fits the 1024-byte payload");
    ReplayCheck("A2", Succeeded(c), "the 32-byte-SSID connect associates");
    Teardown();
}

static void ScenarioRecords(void) {
    Scenario("diagnostic records across the run");
    char bad[64] = {};
    BOOLEAN fixed = OsRecordShapesFixed(bad, sizeof(bad));
    if (!fixed) {
        ReplayPrint("NOTE record with a varying or non-DWORD shape: ");
        ReplayPrint(bad);
        ReplayPrint("\n");
    }
    ReplayCheck("I1", fixed, "every registry record is REG_BINARY, a whole number of DWORDs and one fixed size");
    char first[64] = {};
    ULONG v = OsRunRecordViolations(first, sizeof(first));
    if (v) {
        ReplayPrint("NOTE first record written under a lock: ");
        ReplayPrint(first);
        ReplayPrint("\n");
    }
    ReplayCheck("I3", v == 0, "no registry record is written while a wait lock is held or above PASSIVE_LEVEL");
}

static void ScenarioRecordShapes(void) {
    Scenario("ConnectV2 and PortV1 are fixed DWORD arrays");
    if (!Associate("I1")) { Teardown(); return; }
    ProbePort();
    const OS_RECORD *c = OsLastRecord(ConnectName), *p = OsLastRecord(PortName);
    ReplayCheck("I1", c && c->Type == REG_BINARY && c->Length == C_WORDS * 4 && c->Bytes[0] == 'C' && c->Bytes[3] == '2',
                "AppleCentauriWifiConnectV2 is 17 DWORDs starting CWC2");
    ReplayCheck("I1", p && p->Type == REG_BINARY && p->Length == P_WORDS * 4 && p->Bytes[0] == 'C' && p->Bytes[3] == '1',
                "AppleCentauriWifiPortV1 is 41 DWORDs starting CWG1");
    UCHAR body[128];
    EapolBody(body, 0x11);
    memset(KeyIndex, 0, sizeof(KeyIndex));
    ULONG frameHits = 0;
    for (ULONG i = 0; i < 9; ++i) KeyIndex[body[20 + i]] = (UCHAR)(i + 1);
    ScanKey = body + 20;
    for (ULONG i = 0; i < OsRecordCount(); ++i) frameHits += ScanRegion(OsRecord(i)->Bytes, OsRecord(i)->Length);
    ReplayCheck("I1", frameHits == 0, "no record carries frame bytes");
    Teardown();
}

extern "C" void CenNativeReplayMain(void) {
    Scenario("boot");
    ReplayCheck("infra", Boot(TRUE), "boot: adapter, queues, radio start and a WiFiCx scan through the real driver");
    ReplayCheck("infra", RingOpens(24) == 1 && RingOpens(12) == 1, "radio start opens TR24 and TR12 once");
    Teardown();
    ScenarioKeylessConnect();
    ScenarioCompleteAfterAssoc();
    ScenarioCompleteWithoutAssoc();
    ScenarioInterimStatus();
    ScenarioInterimThenSilence();
    ScenarioCompleteFailBeforeAssoc();
    ScenarioCompleteFailAfterAssoc();
    ScenarioSilentDeadline();
    ScenarioUnackedCancel();
    ScenarioDisconnectWhileAssociating();
    ScenarioDisconnectWhileUnauthorized();
    ScenarioAbortMidConnect(WDI_ABORT_TASK, "Windows aborts the connect task mid-join");
    ScenarioAbortMidConnect(WDI_TASK_DISCONNECT, "Windows disconnect task mid-join");
    ScenarioAbortMidConnect(WDI_TASK_DOT11_RESET, "Windows dot11 reset mid-join");
    ScenarioReplyNonzero();
    ScenarioStaleAssociation();
    ScenarioSecondConnect();
    ScenarioHandshakeTimeout();
    ScenarioRxGate();
    ScenarioTxGate();
    ScenarioIdleGate();
    ScenarioStoppedQueues();
    ScenarioGateClosers(WDI_TASK_DOT11_RESET, "dot11 reset while unauthorized closes the gate");
    ScenarioGateClosers(WDI_TASK_SET_RADIO_STATE, "radio off while unauthorized closes the gate");
    ScenarioStop();
    ScenarioFault();
    ScenarioKeysNotAssociated();
    ScenarioKeys();
    ScenarioDeleteDefaultExemption();
    ScenarioKeyRefused();
    ScenarioPostKeyEapolAndM4Flush();
    ScenarioGroupKeyFirst();
    ScenarioKeyUnanswered();
    ScenarioPrivacyProbe();
    ScenarioThroughput();
    ScenarioIoctls();
    ScenarioCapabilities();
    ScenarioOpenConnect();
    ScenarioBadInput();
    ScenarioWrongState();
    ScenarioMaxSsid();
    ScenarioRecordShapes();
    ScenarioRecords();
    ReplayCheck("infra", !FwModelErrors() && !OsShimErrors() && !PoolBadFrees(),
                "no firmware-model, Windows-model or pool accounting error in the whole run");
    ReplayExit();
}
