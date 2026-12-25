/* SPDX-License-Identifier: MIT */
#pragma once
/* Include after ntddk.h (kernel) so the basic types are defined. */
#ifdef __cplusplus
extern "C" {
#endif

/* WDI TLV boundary (CentauriWifiWdi.cpp). Band values are ACI 0 = 2.4 GHz, 1 = 5 GHz. */
#define CEN_WDI_CONNECT_BSS_LIMIT 16u
typedef struct _CEN_WDI_CONNECT {
    UCHAR SsidLength;
    UCHAR Ssid[32];
    ULONG BssCount;
    struct { UCHAR Bssid[6]; UCHAR Channel, Band; } Bss[CEN_WDI_CONNECT_BSS_LIMIT];
    BOOLEAN RsnaPsk, Ccmp, HiddenNetwork, Roam, MfpEnabled;
    BOOLEAN Rsna; /* WDI_AUTH_ALGO_RSNA (WPA2-Enterprise, 802.1X) offered */
    BOOLEAN Open; /* 80211_OPEN authentication with cipher NONE (so not WEP) */
} CEN_WDI_CONNECT;
typedef struct _CEN_WDI_ASSOCIATION {
    UCHAR Bssid[6];
    UCHAR Band;
    BOOLEAN Success, PortAuthorized, Pmf, ProbeResponse;
    ULONG Status, StatusCode;
    const UCHAR *Frame;
    ULONG FrameLength;
    /* Association request frame body (no 802.11 MAC header); optional. */
    const UCHAR *Request;
    ULONG RequestLength;
    /* WDI_AUTH_ALGORITHM of the association (0 = RSNA_PSK, the only one
     * before) and the active WDI_PHY_TYPE (0 = HT on 2.4 GHz, VHT on 5 GHz). */
    ULONG AuthAlgorithm, Phy;
} CEN_WDI_ASSOCIATION;
/* One key of a WDI_SET_ADD_CIPHER_KEYS message. For ciphers this driver can
 * install (CCMP, 16 bytes) the key data is copied into Key[] so it can reach
 * the firmware; every other cipher leaves KeyPresent FALSE and no key byte is
 * copied. The copy lives only on the caller's stack: CxAddCipherKeys zeroes it
 * with RtlSecureZeroMemory once the install attempt returns, whatever the
 * result. Nothing here is logged, recorded or persisted. */
#define CEN_WDI_KEY_LIMIT 4u
#define CEN_WDI_KEY_MAX 32u
typedef struct _CEN_WDI_KEY_DESC {
    ULONG Cipher;  /* WDI_CIPHER_ALGORITHM */
    ULONG Type;    /* WDI_CIPHER_KEY_TYPE */
    ULONG Index;   /* CipherKeyID; ~0 when absent */
    ULONG Length;  /* byte length of the key data for Cipher; 0 when absent */
    BOOLEAN Ccmp, Pairwise, Group, PeerPresent;
    UCHAR Peer[6];
    BOOLEAN KeyPresent;              /* Key[] holds Length bytes */
    UCHAR Key[CEN_WDI_KEY_MAX];      /* scrubbed by the caller after install */
} CEN_WDI_KEY_DESC;
typedef struct _CEN_WDI_LINK_STATE {
    UCHAR LocalAddress[6];
    UCHAR Peer[6];
    UCHAR Channel, Band, Quality;
    CHAR Rssi;
    ULONG TxKbps, RxKbps, BandwidthMhz, TxMcs, RxMcs;
} CEN_WDI_LINK_STATE;
typedef struct _CEN_WDI_STATISTICS {
    UCHAR Peer[6];
    UINT64 TxFrames, RxFrames, TxFailed;
    ULONG Phy; /* WDI_PHY_TYPE, 0 = VHT */
} CEN_WDI_STATISTICS;
typedef struct _CEN_WDI_SCAN_DIAG {
    ULONG ModeWords;       /* AllowedScanType | (ScanRepeatCount << 8) | (ScanTrigger << 16) | (LiveUpdatesNeeded << 24) */
    ULONG SsidWords;       /* SSIDList.ElementCount | (nonEmptyCount << 16) */
    ULONG FlagsWords;      /* VendorIEs_IsPresent | (VendorIEs.ElementCount << 8) | (nonWildcardBssid << 24) */
    ULONG MaximumScanTime;
    ULONG DwellWords;      /* (ActiveChannelDwellTime & 0xffff) | ((PassiveChannelDwellTime & 0xffff) << 16) */
} CEN_WDI_SCAN_DIAG;
NTSTATUS WifiWdiParseConnect(const UCHAR *Message, ULONG Length, ULONG PeerVersion, CEN_WDI_CONNECT *Out);
NTSTATUS WifiWdiInspectScan(const UCHAR *Message, ULONG Length, ULONG PeerVersion, CEN_WDI_SCAN_DIAG *Out);
NTSTATUS WifiWdiParseRadioState(const UCHAR *Message, ULONG Length, ULONG PeerVersion, BOOLEAN *On);
/* WDI_SET_ADD_CIPHER_KEYS: describes up to Capacity keys and sets *Count to
 * the number of keys in the message (0 if it did not parse). Zero keys or more
 * than Capacity is STATUS_INVALID_PARAMETER. Every key buffer the parser
 * filled, including any inside Message, is zeroed before return. */
NTSTATUS WifiWdiInspectAddCipherKeys(UCHAR *Message, ULONG Length, ULONG PeerVersion,
                                     CEN_WDI_KEY_DESC *Keys, ULONG Capacity, ULONG *Count);
NTSTATUS WifiWdiInspectDeleteCipherKeys(const UCHAR *Message, ULONG Length, ULONG PeerVersion, ULONG *Count);
NTSTATUS WifiWdiParseDefaultKeyId(const UCHAR *Message, ULONG Length, ULONG PeerVersion, ULONG *KeyId);
/* WDI_SET_PRIVACY_EXEMPTION_LIST: entry count and the 0x888e entry, if any
 * (*Action and *PacketType are ~0 when there is none). */
NTSTATUS WifiWdiInspectPrivacyExemption(const UCHAR *Message, ULONG Length, ULONG PeerVersion,
                                        ULONG *Entries, ULONG *Action, ULONG *PacketType);
NTSTATUS WifiWdiEncodeAssociation(const CEN_WDI_ASSOCIATION *A, USHORT PortId, ULONG PeerVersion,
                                  UCHAR **Message, ULONG *Length);
NTSTATUS WifiWdiEncodeLinkState(const CEN_WDI_LINK_STATE *L, USHORT PortId, ULONG PeerVersion,
                                UCHAR **Message, ULONG *Length);
NTSTATUS WifiWdiEncodeDisassociation(const UCHAR Peer[6], ULONG Reason, USHORT PortId, ULONG PeerVersion,
                                     UCHAR **Message, ULONG *Length);
NTSTATUS WifiWdiEncodeStatistics(const CEN_WDI_STATISTICS *S, ULONG PeerVersion, UCHAR **Message, ULONG *Length);
NTSTATUS WifiWdiEncodeAutoPowerSave(ULONG PeerVersion, UCHAR **Message, ULONG *Length);
NTSTATUS WifiWdiEncodeRadioStatus(BOOLEAN On, ULONG PeerVersion, UCHAR **Message, ULONG *Length);
/* Generates a task-completion indication with no parameters (radio state,
 * connect, disconnect and dot11 reset completions) and stamps the M1's
 * identity and final NDIS_STATUS into the WDI header. */
NTSTATUS WifiWdiEncodeCompletion(USHORT MessageId, USHORT PortId, ULONG TransactionId, ULONG Status,
                                 ULONG PeerVersion, UCHAR **Message, ULONG *Length);
VOID WifiWdiFree(UCHAR *Message);

#ifdef __cplusplus
}
#endif
