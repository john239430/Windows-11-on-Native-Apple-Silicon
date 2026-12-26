/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ISP_DIRECT_H
#define NTASI_APPLE_ISP_DIRECT_H

/*
 * AppleIspDirect -- Shared direct-hardware ISP backend runtime & ops table.
 *
 * Unifies the common DART table allocation, chunked DMA surface allocator,
 * mailbox/IPC ring engine (SHAREDMALLOC, TERMINAL, BUF_T2H, CISP CommandSend),
 * rolling firmware log ring, live ADT + pristine __DATA snapshotting, disk
 * setfile loading, and AVStream frame/meta buffer lifecycle across Apple
 * Silicon ISP generations (ISP15 T6031, ISP17a T8142, and future SoCs).
 *
 * Per-generation files (AppleIspT6031.c, AppleIspT8142.c) supply only an
 * NTASI_ISP_DIRECT_BACKEND descriptor with their hardware-specific DART,
 * DAPF, PMGR power sequence, 3-stage boot handshake, and CISP configuration.
 */

#include <ntddk.h>
#include <stdint.h>

#include "AppleAdtCore.h"
#include "AppleAnePeer.h"

struct _NTASI_ISP_DEVICE;
struct _NTASI_ISP_SURFACE;
struct ntasi_isp_frame_geometry;
struct ntasi_isp_channel;
struct ntasi_isp_message;

#define NTASI_ISP_DIRECT_L1_MAX           8u
#define NTASI_ISP_DIRECT_L2_MAX           128u
#define NTASI_ISP_DIRECT_SHARED_MAX       256u
#define NTASI_ISP_DIRECT_FWLOG_MAX        32768u
#define NTASI_ISP_DIRECT_MAX_CHUNKS       4096u
#define NTASI_ISP_DIRECT_CAPMETA_MAX      8u

/* Private telemetry property IDs on NTASI_ISP_PROPSETID_Telemetry */
#define NTASI_ISP_PROPERTY_FWLOG          1u

typedef struct _APPLE_ISP_DART_L1 {
    PVOID Allocation;
    volatile ULONGLONG *Table;
    ULONG L0Index;
} APPLE_ISP_DART_L1;

typedef struct _APPLE_ISP_DART_L2 {
    PVOID Allocation;
    volatile ULONGLONG *Table;
    ULONG L0Index;
    ULONG L1Index;
} APPLE_ISP_DART_L2;

typedef struct _APPLE_ISP_CHUNK_LIST {
    ULONG Count;
    PVOID *Alloc;
    SIZE_T *AllocSize;
    ULONGLONG *Phys;
    ULONGLONG *MappedSize;
} APPLE_ISP_CHUNK_LIST;

typedef struct _APPLE_ISP_DIRECT_STATE {
    PUCHAR Coproc;
    SIZE_T CoprocLen;
    PUCHAR MboxPage;
    SIZE_T MboxPageLen;
    PUCHAR Mbox;
    PUCHAR Gpio;
    PUCHAR Mbox2;
    PUCHAR Wdt;
    PUCHAR Pmgr;
    PUCHAR PmgrSys;
    SIZE_T PmgrSysLen;
    PUCHAR PmgrSub;
    SIZE_T PmgrSubLen;
    PUCHAR PmgrSens;
    SIZE_T PmgrSensLen;
    PUCHAR Dart[3];
    SIZE_T DartLen[3];
    PUCHAR Dapf;
    SIZE_T DapfLen;

    APPLE_ADT_INFO Adt;
    BOOLEAN ResourcesMapped;
    BOOLEAN PmgrSensUp;
    BOOLEAN PmgrSysUp;
    BOOLEAN PmgrSubUp;
    BOOLEAN DartActive;
    BOOLEAN CoprocStarted;
    ULONGLONG SavedRvbar;

    /* 4-level (L0 -> L1[] -> L2[]) or 3-level (L1 -> L2[]) DART tables */
    PVOID L0Alloc;
    volatile ULONGLONG *L0;
    ULONGLONG L0Phys;
    APPLE_ISP_DART_L1 L1List[NTASI_ISP_DIRECT_L1_MAX];
    ULONG L1Count;

    PVOID L1Alloc;
    volatile ULONGLONG *L1;
    ULONGLONG L1Phys;

    APPLE_ISP_DART_L2 L2[NTASI_ISP_DIRECT_L2_MAX];
    ULONG L2Count;
    BOOLEAN DartHasCtc[3];
    ULONG DartErr[3];

    /* Pristine __DATA snapshot for clean restart + main heap tail */
    PUCHAR FwDataMap;
    SIZE_T FwDataMapSize;
    PUCHAR PristineData;
    SIZE_T PristineDataSize;

    PVOID MainTailAlloc;
    PVOID MainTailVirt;
    PHYSICAL_ADDRESS MainTailPhys;
    ULONGLONG MainTailIova;
    ULONGLONG MainTailSize;
    APPLE_ISP_CHUNK_LIST MainTailChunks;

    /* Ring/log tracking */
    PVOID LogVirt;
    ULONGLONG LogIova;
    ULONGLONG LogSize;
    PVOID BtVirt;
    ULONGLONG BtIova;
    ULONGLONG BtSize;

    /* Rolling diagnostic ring buffer of recent ISPASC TERMINAL messages */
    CHAR FwLog[NTASI_ISP_DIRECT_FWLOG_MAX];
    ULONG FwLogLen;
    ULONG LastCispOpcode;
    ULONG LastCispStep;
    BOOLEAN NeedColdRestart;
    volatile LONG BgRestartPending;

    /* Chunk lists for large (>2 MiB) non-contiguous DMA surfaces */
    APPLE_ISP_CHUNK_LIST ExtraChunks;
    APPLE_ISP_CHUNK_LIST SharedChunks[NTASI_ISP_DIRECT_SHARED_MAX];

    /*
     * SHAREDMALLOC surfaces the firmware has released.  The firmware may
     * still use one until its stream stops, so it is only marked here and
     * freed after CH_STOP/BUFFER_RETURN (Linux isp_free_released_surfaces).
     */
    BOOLEAN SharedReleased[NTASI_ISP_DIRECT_SHARED_MAX];
    ULONG SharedReleasedCount;

    /* ANE peer endpoint (MLVNR) state and surface ID/refcount tables. */
    KSPIN_LOCK PeerSurfLock;
    KMUTEX AneLock;
    ULONG SharedId[NTASI_ISP_DIRECT_SHARED_MAX];
    ULONG SharedAneRef[NTASI_ISP_DIRECT_SHARED_MAX];
    ULONG NextSharedId;

    BOOLEAN MlvnrDisabled;
    BOOLEAN AneAttached;
    BOOLEAN AneSet;
    BOOLEAN AneUntested;
    BOOLEAN AneFailed;
    BOOLEAN AneNetworksMissing;
    APPLE_ANE_PEER_INTERFACE AneIf;
    ULONGLONG AneDoorbell;
    ULONG AneDoorbellValue;
    APPLE_ISP_CHUNK_LIST AneNetChunks;
    ULONGLONG *AneNetPhys;
    ULONG AneNetPageCount;
    ULONGLONG AneNetSize;
    ULONG MlvnrInputW;
    ULONG MlvnrInputH;
    ULONG AneAttachCount;
    ULONG AneMcacheSize;
    ULONG AneFwStatus;

    /* Set once the channel is configured; cleared by CH_STOP. */
    BOOLEAN ChannelConfigured;

    /* SHAREDMALLOC work done while a command waited, for the CH_START line. */
    ULONG SmAllocCount;
    ULONGLONG SmAlloc100ns;
    ULONG DartErrGlobal[3];
    ULONG DartErrAddrLo[3];
} APPLE_ISP_DIRECT_STATE;

typedef BOOLEAN (*NTASI_ISP_SETFILE_VALIDATE_FN)(
    _In_reads_bytes_(Len) const uint8_t *Buf,
    _In_ ULONG Len);

typedef VOID (*NTASI_ISP_SETFILE_FIXUP_FN)(
    _Inout_updates_bytes_(Len) uint8_t *Buf,
    _In_ ULONG Len);

typedef struct _NTASI_ISP_DIRECT_BACKEND {
    const CHAR *Name;
    ULONG ChipId;
    ULONG DefaultPlatformId;

    ULONGLONG FwIovaMask;
    ULONG CoprocStatusOff;
    ULONG MboxIrqIntOff;
    ULONG Mbox2DoorbellOff;
    ULONG Mbox2AckOff;

    ULONG MetaPoolType;
    ULONG CapMetaPoolType;
    ULONG RenderedPoolType;
    ULONG MetaStride;
    ULONG CapMetaBuffers;
    ULONG CapMetaStride;

    BOOLEAN HasCapMeta;
    BOOLEAN DeferFramesUntilStart;

    /* Optional ANE peer endpoint (MLVNR) doorbell; 0 if unsupported. */
    ULONGLONG PeerDoorbell;
    ULONG PeerDoorbellValue;

    /* Per-SoC hardware operations */
    BOOLEAN (*Detect)(_In_opt_ PCM_RESOURCE_LIST Translated);
    NTSTATUS (*MapResources)(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                             _In_opt_ PCM_RESOURCE_LIST Translated);
    VOID (*UnmapResources)(_Inout_ struct _NTASI_ISP_DEVICE *Device);
    BOOLEAN (*IsrAck)(_Inout_ struct _NTASI_ISP_DEVICE *Device);
    VOID (*WdtKick)(_Inout_ struct _NTASI_ISP_DEVICE *Device); /* optional */

    NTSTATUS (*DartMapRange)(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                             _In_ ULONGLONG Iova,
                             _In_ ULONGLONG Phys,
                             _In_ ULONGLONG Size,
                             _In_ ULONGLONG PteFlags);
    VOID (*DartUnmapRange)(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                           _In_ ULONGLONG Iova,
                           _In_ ULONGLONG Size);
    VOID (*DartFlushSid0)(_Inout_ APPLE_ISP_DIRECT_STATE *S);
    VOID (*DartCaptureErrors)(_Inout_ APPLE_ISP_DIRECT_STATE *S);

    NTSTATUS (*Bring)(_Inout_ struct _NTASI_ISP_DEVICE *Device);
    VOID (*Teardown)(_Inout_ struct _NTASI_ISP_DEVICE *Device);
    NTSTATUS (*ConfigureCapture)(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                 _In_ ULONG ModeIndex);
} NTASI_ISP_DIRECT_BACKEND;

/* Registered direct ISP hardware backends */
extern const NTASI_ISP_DIRECT_BACKEND g_AppleIspBackendT6030;
extern const NTASI_ISP_DIRECT_BACKEND g_AppleIspBackendT6034;
extern const NTASI_ISP_DIRECT_BACKEND g_AppleIspBackendT6031;
extern const NTASI_ISP_DIRECT_BACKEND g_AppleIspBackendT8142;

/* Probe all registered direct backends against the translated resource list. */
_IRQL_requires_max_(PASSIVE_LEVEL)
const NTASI_ISP_DIRECT_BACKEND *
AppleIspDirectDetectBackend(_In_opt_ PCM_RESOURCE_LIST Translated);

/* ---- Shared Little-Endian & MMIO Inline Primitives ----------------------- */

static __forceinline void AppleIspPut16(_Out_writes_bytes_(2) PUCHAR P, _In_ USHORT V)
{
    P[0] = (UCHAR)(V & 0xffu);
    P[1] = (UCHAR)((V >> 8) & 0xffu);
}

static __forceinline void AppleIspPut32(_Out_writes_bytes_(4) PUCHAR P, _In_ ULONG V)
{
    P[0] = (UCHAR)(V & 0xffu);
    P[1] = (UCHAR)((V >> 8) & 0xffu);
    P[2] = (UCHAR)((V >> 16) & 0xffu);
    P[3] = (UCHAR)((V >> 24) & 0xffu);
}

static __forceinline void AppleIspPut64(_Out_writes_bytes_(8) PUCHAR P, _In_ ULONGLONG V)
{
    AppleIspPut32(P, (ULONG)(V & 0xffffffffULL));
    AppleIspPut32(P + 4, (ULONG)(V >> 32));
}

static __forceinline ULONG AppleIspRd32(_In_ PUCHAR Base, _In_ ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __forceinline VOID AppleIspWr32(_In_ PUCHAR Base, _In_ ULONG Off, _In_ ULONG Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

static __forceinline ULONGLONG AppleIspRd64(_In_ PUCHAR Base, _In_ ULONG Off)
{
    return READ_REGISTER_ULONG64((volatile ULONGLONG *)(Base + Off));
}

static __forceinline VOID AppleIspWr64(_In_ PUCHAR Base, _In_ ULONG Off, _In_ ULONGLONG Val)
{
    WRITE_REGISTER_ULONG64((volatile ULONGLONG *)(Base + Off), Val);
}

static __forceinline ULONGLONG AppleIspAlignUp(_In_ ULONGLONG Val, _In_ ULONGLONG Align)
{
    return (Val + Align - 1ULL) & ~(Align - 1ULL);
}

/* ---- Shared Direct-ISP Runtime Functions --------------------------------- */

VOID AppleIspDirectLogAppend(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                             _In_reads_bytes_(Len) const CHAR *Text,
                             _In_ ULONG Len);
VOID AppleIspDirectLogStr(_Inout_ APPLE_ISP_DIRECT_STATE *S, _In_z_ const CHAR *Str);
VOID AppleIspDirectLogHex(_Inout_ APPLE_ISP_DIRECT_STATE *S, _In_ ULONGLONG Val);
VOID AppleIspDirectLogTagHex(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                             _In_z_ const CHAR *Tag,
                             _In_ ULONGLONG Val);

PUCHAR AppleIspDirectMapPa(_In_ PHYSICAL_ADDRESS Pa, _In_ SIZE_T Len);
PUCHAR AppleIspDirectMapPhys(_In_ ULONGLONG Phys, _In_ SIZE_T Len);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDirectPmgrSet(_In_z_ const CHAR *Tag,
                               _In_ PUCHAR Base,
                               _In_ ULONG Offset,
                               _In_ ULONG Target);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDirectPollGpio(_In_z_ const CHAR *Tag,
                                _In_ PUCHAR Gpio,
                                _In_ ULONG Idx,
                                _In_ ULONG Want,
                                _In_ ULONG Ms);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDirectLoadAdtAndSnapshot(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDirectReadSetfileFromDisk(_In_ struct _NTASI_ISP_DEVICE *Device,
                                           _In_reads_(PathCount) const PCWSTR *Paths,
                                           _In_ ULONG PathCount,
                                           _In_ NTASI_ISP_SETFILE_VALIDATE_FN Validate,
                                           _In_opt_ NTASI_ISP_SETFILE_FIXUP_FN Fixup,
                                           _Out_ ULONG *OutSize);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDirectDartAllocTable(_Out_ PVOID *OutAlloc,
                                      _Out_ volatile ULONGLONG **OutTable,
                                      _Out_ ULONGLONG *OutPhys);

VOID AppleIspDirectFreeChunkList(_Inout_ APPLE_ISP_CHUNK_LIST *List);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDirectAllocChunkedAtIova(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                          _In_ ULONGLONG BaseIova,
                                          _In_ ULONGLONG AlignedSize,
                                          _Inout_ APPLE_ISP_CHUNK_LIST *Chunks);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDirectSurfaceCreateChunked(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                            _In_ ULONGLONG Size,
                                            _Out_ struct _NTASI_ISP_SURFACE *Surface,
                                            _Inout_ APPLE_ISP_CHUNK_LIST *Chunks);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDirectSurfaceCreate(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                     _In_ ULONGLONG Size,
                                     _Out_ struct _NTASI_ISP_SURFACE *Surface);

VOID AppleIspDirectSurfaceDestroy(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                  _Inout_ struct _NTASI_ISP_SURFACE *Surface);

PUCHAR AppleIspDirectRingSlot(_In_ struct _NTASI_ISP_DEVICE *Device,
                              _In_ const struct ntasi_isp_channel *Chan,
                              _In_ ULONG Slot);

VOID AppleIspDirectRingDoorbell(_In_ struct _NTASI_ISP_DEVICE *Device,
                                _In_ const struct ntasi_isp_channel *Chan);

VOID AppleIspDirectWriteMsg(_In_ struct _NTASI_ISP_DEVICE *Device,
                            _In_ const struct ntasi_isp_channel *Chan,
                            _In_ ULONG Slot,
                            _In_ const struct ntasi_isp_message *Msg);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspDirectServiceChannels(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDirectCommandSend(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                   _In_ ULONG InSize,
                                   _In_ ULONG OutSize);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDirectStreamAllocate(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                      _In_ const struct ntasi_isp_frame_geometry *Geometry);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspDirectStreamRelease(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDirectStreamSubmit(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                    _In_ BOOLEAN PreStart);

/*
 * Raise the ISP sub-domains in order.  On failure the ones already raised are
 * gated again and PmgrSubUp stays FALSE.
 */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleIspDirectSubDomainsUp(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                    _In_z_ const CHAR *Tag,
                                    _In_ PUCHAR Pmgr,
                                    _In_reads_(Count) const ULONG *Domains,
                                    _In_ ULONG Count);
/*
 * Gate the sub-domains in reverse order, after shutting out the interrupt and
 * the service thread.  Does nothing when they are not up.
 */
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspDirectSubDomainsDown(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                                  _In_z_ const CHAR *Tag,
                                  _In_ PUCHAR Pmgr,
                                  _In_reads_(Count) const ULONG *Domains,
                                  _In_ ULONG Count);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspDirectStreamHalt(_Inout_ struct _NTASI_ISP_DEVICE *Device);
NTSTATUS AppleIspDirectColdRestart(_Inout_ struct _NTASI_ISP_DEVICE *Device);

/* ---- ANE peer endpoint (MLVNR, AppleIspAne.c) ---------------------------- */

VOID AppleIspAneInit(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspAneReadPolicy(_Inout_ struct _NTASI_ISP_DEVICE *Device,
                           _In_ PDEVICE_OBJECT PhysicalDeviceObject);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspAneAttach(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspAneUnset(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspAneDetach(_Inout_ struct _NTASI_ISP_DEVICE *Device);

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleIspAneRelease(_Inout_ struct _NTASI_ISP_DEVICE *Device);

BOOLEAN AppleIspAneMlvnrUsable(_In_ const struct _NTASI_ISP_DEVICE *Device);
VOID AppleIspAneStreamStarted(_Inout_ struct _NTASI_ISP_DEVICE *Device);
VOID AppleIspAneStreamFailed(_Inout_ struct _NTASI_ISP_DEVICE *Device);
VOID AppleIspAneFirmwareFailed(_Inout_ struct _NTASI_ISP_DEVICE *Device);

#endif /* NTASI_APPLE_ISP_DIRECT_H */
