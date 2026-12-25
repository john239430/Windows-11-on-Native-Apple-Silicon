/* SPDX-License-Identifier: MIT */
/*
 * AppleAneHw.h - Internal interface between the MCDM WDDM 2.6 NPU miniport
 * (AppleAneMcdm.c) and the verified Apple H17 (T8142) ANE hardware backend
 * (AppleAne.c).
 */
#ifndef APPLE_ANE_HW_H_
#define APPLE_ANE_HW_H_

#include "AppleAneIoctl.h"

typedef struct _ANE_DEVICE_STATE *ANE_HW_HANDLE;

NTSTATUS AneHwCreate(_Out_ ANE_HW_HANDLE *OutHandle);
VOID AneHwDestroy(_In_opt_ ANE_HW_HANDLE Handle);
VOID AneHwConfigureFromResources(_In_ ANE_HW_HANDLE Handle, _In_ uint64_t EnginePhysBase);
VOID AneHwGetVersionStrings(
    _In_opt_ ANE_HW_HANDLE Handle,
    _Out_ const WCHAR **OutBios,
    _Out_ const WCHAR **OutArch);
NTSTATUS AneHwInit(_In_ ANE_HW_HANDLE Handle, _In_ uint32_t TargetStage);
VOID AneHwSuspend(_In_ ANE_HW_HANDLE Handle);
NTSTATUS AneHwResume(_In_ ANE_HW_HANDLE Handle);
NTSTATUS AneHwDispatch(
    _In_ ANE_HW_HANDLE Handle,
    _In_ uint32_t IoControlCode,
    _In_reads_bytes_opt_(InLen) const void *InBuf,
    _In_ uint32_t InLen,
    _Out_writes_bytes_opt_(OutLen) void *OutBuf,
    _In_ uint32_t OutLen,
    _Out_ uint32_t *OutWritten);
NTSTATUS AneHwExecuteExisting(
    _In_ ANE_HW_HANDLE Handle,
    _In_ uint32_t ProgramHandle,
    _In_ uint32_t ProcedureId,
    _In_ uint32_t RepeatCount);
VOID AneHwQueryStats(
    _In_ ANE_HW_HANDLE Handle,
    _Out_ uint32_t *Stage,
    _Out_ uint64_t *ExecCount,
    _Out_ uint64_t *SharedBytes);
BOOLEAN AneHwIsrAck(_In_opt_ ANE_HW_HANDLE Handle);

/* The ISP peer endpoint (MLVNR): AppleAnePeer.h interface on \Callback\AuroraAnePeerV1. */
typedef struct _ANE_HW_PEER_STATS {
    uint32_t PeerOn;
    uint32_t McacheReady;
    uint32_t McacheSize;
    uint32_t Errors;
    uint32_t LastError;
    uint32_t Mapped;
    uint32_t Unmapped;
    uint32_t Reports;
} ANE_HW_PEER_STATS;

NTSTATUS AneHwPeerStart(_In_ ANE_HW_HANDLE Handle);
VOID AneHwPeerStop(_In_ ANE_HW_HANDLE Handle);
BOOLEAN AneHwPeerActive(_In_opt_ ANE_HW_HANDLE Handle);
VOID AneHwPeerKick(_In_opt_ ANE_HW_HANDLE Handle);
VOID AneHwPeerStats(_In_ ANE_HW_HANDLE Handle, _Out_ ANE_HW_PEER_STATS *Out);

#endif /* APPLE_ANE_HW_H_ */
