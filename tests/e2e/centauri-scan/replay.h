/* SPDX-License-Identifier: MIT */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
struct _WIFI_DEVICE *ReplayReset(BOOLEAN Connected);
void ReplayNamedFirmware(void);
CEN_SCAN_STATE *ReplayScan(void);
ULONG ReplayCount(void);
ULONG ReplayLinks(void);
ULONG ReplayDelays(void);
BOOLEAN ReplayConnected(void);
BOOLEAN ReplayFaulted(void);
ULONG ReplayDiagnosticReads(void);
VOID ReplayQuiesceFailure(ULONG CachedExec);
VOID ReplayStopping(void);
VOID ReplayLoseLease(void);
VOID ReplayTime(ULONGLONG Now);
VOID ReplayReply(USHORT Status, LONG SequenceDelta);
VOID ReplayReplyThenStale(void);
NTSTATUS ReplayLegacyScan(void);
NTSTATUS ReplayLegacyRun(BOOLEAN Cancel);
NTSTATUS ReplayConnect(const UCHAR *Bssid, UCHAR SsidLength, const UCHAR *Ssid,
                       USHORT ConnectEventStatus);
BOOLEAN ReplayPortClosed(void);
BOOLEAN ReplayPortEapolOnly(void);
NTSTATUS ReplayDisconnect(void);
NTSTATUS ReplayDisconnectAuto(USHORT ReplyStatus);
ULONG ReplayTr25Messages(void);
ULONG ReplayKnownCount(void);
BOOLEAN ReplayReady(void);
BOOLEAN ReplayUsedSession(void);
VOID ReplayEvent(ULONG Id, USHORT Status);
VOID ReplayFrame(const UCHAR *Frame, ULONG Length);
NTSTATUS ReplayPoll(void);
VOID ReplayEraseRx(void);
ULONG ReplayBssCount(void);
BOOLEAN ReplayData(void);
ULONG ReplayCommandCount(void);
const UCHAR *ReplayCommand(ULONG Index);
VOID ReplayPrint(const char *Text);
VOID ReplayHex(const char *Name, const UCHAR *Data, ULONG Size);
VOID ReplayCheck(BOOLEAN Condition, const char *Name);
VOID ReplayExit(void);
#ifdef __cplusplus
}
#endif
