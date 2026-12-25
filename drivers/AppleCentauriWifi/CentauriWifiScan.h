/* SPDX-License-Identifier: MIT */
#pragma once
#define CEN_SCAN_FRAME_MAX 1928u /* 2048-byte ACI slot - 24 header - 96 metadata. */
#define CEN_SCAN_BUDGET_MS 30000u
typedef struct _CEN_SCAN_BSS {
    CEN_WIFI_BSS Bss;
    ULONGLONG MonotonicMs, SystemTime;
    ULONG Revision, FrameLength;
    BOOLEAN ProbeResponse;
    UCHAR Frame[CEN_SCAN_FRAME_MAX];
} CEN_SCAN_BSS;
typedef enum _CEN_SCAN_PHASE {
    CenScanIdle,
    CenScanStartAck,
    CenScanRunning,
    CenScanStopAck,
    CenScanStopping,
    CenScanDone
} CEN_SCAN_PHASE;
/* Firmware and Linux limit: four SSIDs per scan request. */
#define CEN_SCAN_SSID_MAX 4u
typedef struct _CEN_SCAN_SSID {
    UCHAR Length;
    UCHAR Ssid[32];
} CEN_SCAN_SSID;
typedef struct _CEN_SCAN_STATE {
    CEN_SCAN_PHASE Phase;
    ULONG Chunk, ChunkCount, ChunkChannels, ChannelsBase, DoneBase, InvalidFrames, DroppedEntries, Revision;
    ULONGLONG CommandDeadline, ChunkDeadline, OverallDeadline;
    USHORT Sequence, PortId, AckStatus, TerminalStatus;
    ULONG TransactionId;
    NTSTATUS Status, CancelStatus;
    BOOLEAN Cancelled, AckValid;
    CEN_SCAN_BSS Entries[CEN_BSS_LIMIT];
} CEN_SCAN_STATE;
struct _WIFI_DEVICE;
#ifdef __cplusplus
extern "C" {
#endif
BOOLEAN WifiScanActive(const struct _WIFI_DEVICE *W);
/* Caller owns Bus.Lock for Begin/Step/Cancel and WifiPoll. An asynchronous
 * owner must release it between steps and notify packet queues outside it.
 * No pointer into Entries may outlive that owner's scan generation. */
/* Optional, immediately before WifiScanBegin: probe for these SSIDs by name
 * (hidden networks), or listen only. Refused while a scan runs, and directed
 * SSIDs need the profile-27 scan; a refused call changes nothing. */
NTSTATUS WifiScanConfigure(struct _WIFI_DEVICE *W, const CEN_SCAN_SSID *Ssids, ULONG Count,
                           BOOLEAN Passive);
NTSTATUS WifiScanBegin(struct _WIFI_DEVICE *W, ULONG BudgetMs);
NTSTATUS WifiScanStep(struct _WIFI_DEVICE *W);
VOID WifiScanCancel(struct _WIFI_DEVICE *W);
VOID WifiScanBindWindows(struct _WIFI_DEVICE *W, USHORT PortId, ULONG TransactionId);
/* Future WiFiCx command boundary. No native device or capabilities are published.
 * Buffers contain WDI_MESSAGE_HEADER followed by real WDK-generated TLVs. */
NTSTATUS WifiScanBeginWindows(struct _WIFI_DEVICE *W, const UCHAR *Message, ULONG Length,
                              ULONG PeerVersion);
NTSTATUS WifiScanEncodeWindowsBss(const CEN_SCAN_BSS *Bss, USHORT PortId, BOOLEAN Cached,
                                  ULONG PeerVersion, UCHAR **Message, ULONG *Length);
NTSTATUS WifiScanEncodeWindowsComplete(const CEN_SCAN_STATE *Scan, ULONG PeerVersion,
                                       UCHAR **Message, ULONG *Length);
VOID WifiScanFreeWindowsMessage(UCHAR *Message);
#ifdef __cplusplus
}
#endif
