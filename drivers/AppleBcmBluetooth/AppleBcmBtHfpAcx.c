/* SPDX-License-Identifier: MIT */
/*
 * AppleBcmBluetooth HFP / SCO-bypass ACX 1.1 audio layer.
 *
 * Bridges Microsoft's inbox Bluetooth Hands-Free Profile class driver
 * (bthhfenum.sys, GUID_DEVINTERFACE_BLUETOOTH_HFP_SCO_HCIBYPASS) to
 * AppleBcmBluetooth's BCM4388 PCIe SCO_H2D / SCO_D2H rings via dynamic
 * ACX 1.1 raw circuit child devices (Capture mic + Render call speaker).
 *
 * Supports both 16 kHz Wideband Speech (mSBC) and 8 kHz Narrowband Speech
 * (CVSD), full-duplex concurrent mic + call speaker, dynamic jack presence
 * tied to HFP Service Level Connection state, and clean teardown on device
 * disconnect, D0Exit / S4 hibernate, and driver unload.
 */

#include "AppleBcmBtHfpAcx.h"

#include <initguid.h>

/* Clang-CL ARM64 compatibility shims required before SDK <ks.h>/<ksmedia.h>. */
#ifndef CDECL
#define CDECL
#endif
#ifndef BOOL
typedef int BOOL;
#endif
#ifndef FLOAT
typedef float FLOAT;
#endif
typedef unsigned long DWORD;
typedef unsigned short WORD;
typedef unsigned char BYTE;
#ifndef WINAPI
#define WINAPI __stdcall
#endif
#ifndef CALLBACK
#define CALLBACK __stdcall
#endif
#ifndef APIENTRY
#define APIENTRY WINAPI
#endif
#ifndef MAX_PATH
#define MAX_PATH 260
#endif
typedef struct tagRECT { LONG left; LONG top; LONG right; LONG bottom; } RECT;
typedef struct tagSIZE { LONG cx; LONG cy; } SIZE;
typedef struct tagPOINT { LONG x; LONG y; } POINT;
typedef DWORD COLORREF;
typedef unsigned int UINT;
typedef int INT;
#ifndef NEAR
#define NEAR
#endif
#ifndef FAR
#define FAR
#endif
typedef struct tagBITMAPINFOHEADER {
    DWORD biSize;
    LONG  biWidth;
    LONG  biHeight;
    WORD  biPlanes;
    WORD  biBitCount;
    DWORD biCompression;
    DWORD biSizeImage;
    LONG  biXPelsPerMeter;
    LONG  biYPelsPerMeter;
    DWORD biClrUsed;
    DWORD biClrImportant;
} BITMAPINFOHEADER;

#include <ks.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <acx.h>
#include <bthhfpddi.h>

#define HFP_LOG(_level, _format, ...)                                       \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level), "AppleBcmBtHfp: " _format,    \
               __VA_ARGS__))

#define APPLE_BCM_HFP_POOL_TAG          'pfhB' /* "Bhfp" */
#define APPLE_BCM_HFP_MAX_DEVICES       8u
#define APPLE_BCM_HFP_WORK_QUEUE_DEPTH  32u
#define APPLE_BCM_HFP_MAX_RT_PACKETS    64u
#define APPLE_BCM_HFP_MAX_PENDING_NOTIF 16u
#define APPLE_BCM_HFP_TIMER_PERIOD_MS   5u
#define APPLE_BCM_HFP_FRAME_BYTES       2u /* 16-bit mono PCM */
#define APPLE_BCM_HFP_PIN_HOST          0u
#define APPLE_BCM_HFP_PIN_BRIDGE        1u
#define APPLE_BCM_HFP_PIN_COUNT         2u

/* Exact GUID_DEVICE_INTERFACE_ARRIVAL / REMOVAL from SDK shared/wdmguid.h
 * (kept local so we never double-define symbols exported by AppleBcmDartClient). */
static const GUID kHfpGuidInterfaceArrival = {
    0xcb3a4004u, 0x46f0u, 0x11d0u,
    { 0xb0u, 0x8fu, 0x00u, 0x60u, 0x97u, 0x13u, 0x05u, 0x3fu }
};
static const GUID kHfpGuidInterfaceRemoval = {
    0xcb3a4005u, 0x46f0u, 0x11d0u,
    { 0xb0u, 0x8fu, 0x00u, 0x60u, 0x97u, 0x13u, 0x05u, 0x3fu }
};
static const GUID kHfpGuidNull = {
    0u, 0u, 0u, { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u }
};
static const DEVPROPKEY kHfpDevPkeyFriendlyName = {
    { 0xa45c254eu, 0xdf1cu, 0x4efdu,
      { 0x80u, 0x20u, 0x67u, 0xd1u, 0x46u, 0xa8u, 0x50u, 0xe0u } },
    14u
};

/* Base component GUIDs for HFP Capture and Render ACX circuits (low byte of
 * Data4 is salted with slot index so multiple headsets get distinct IDs). */
static const GUID kHfpCaptureCircuitBaseGuid = {
    0x7c1e4a10u, 0x9b52u, 0x4d31u,
    { 0xa4u, 0x81u, 0x50u, 0x2du, 0x18u, 0xc3u, 0x9eu, 0x00u }
};
static const GUID kHfpRenderCircuitBaseGuid = {
    0x7c1e4a11u, 0x9b52u, 0x4d31u,
    { 0xa4u, 0x81u, 0x50u, 0x2du, 0x18u, 0xc3u, 0x9eu, 0x00u }
};

/* ------------------------------------------------------------------ *
 * Structures & WDF context types
 * ------------------------------------------------------------------ */

typedef struct _APPLE_BCM_BT_HFP_MANAGER APPLE_BCM_BT_HFP_MANAGER;
typedef struct _APPLE_BCM_BT_HFP_DEVICE APPLE_BCM_BT_HFP_DEVICE;

typedef enum _APPLE_BCM_BT_HFP_WORK_OP {
    HfpWorkOpArrival = 1,
    HfpWorkOpRemoval = 2,
    HfpWorkOpJackChanged = 3,
    HfpWorkOpResume = 4,
} APPLE_BCM_BT_HFP_WORK_OP;

typedef struct _APPLE_BCM_BT_HFP_WORK_ITEM {
    APPLE_BCM_BT_HFP_WORK_OP Op;
    ULONG SlotIndex;
    ULONG Generation;
    PWSTR LinkBuffer;
    USHORT LinkBytes;
} APPLE_BCM_BT_HFP_WORK_ITEM;

typedef struct _APPLE_BCM_BT_HFP_PACKET_NOTIFY {
    ACXSTREAM Stream;
    ULONGLONG Packet;
    ULONGLONG Qpc;
} APPLE_BCM_BT_HFP_PACKET_NOTIFY;

typedef struct _APPLE_BCM_BT_HFP_CAPTURE_STREAM {
    APPLE_BCM_BT_HFP_MANAGER *Manager;
    APPLE_BCM_BT_HFP_DEVICE *HfpDev;
    ACXSTREAM Stream;
    PACX_RTPACKET Packets;
    PMDL *PacketMdls;
    PUCHAR *PacketBuffers;
    ULONG PacketCount;
    ULONG PacketSize;
    ULONG WriteOffset;
    ULONGLONG PacketsCompleted;
    ULONGLONG FramesCaptured;
    ULONGLONG LastPacketQpc;
    ULONGLONG LastTickQpc;
    ULONGLONG QpcRemainder;
    ULONG SampleRate;
    BOOLEAN Prepared;
    BOOLEAN Running;
} APPLE_BCM_BT_HFP_CAPTURE_STREAM;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BCM_BT_HFP_CAPTURE_STREAM,
                                   AppleBcmHfpGetCaptureStream)

typedef struct _APPLE_BCM_BT_HFP_RENDER_STREAM {
    APPLE_BCM_BT_HFP_MANAGER *Manager;
    APPLE_BCM_BT_HFP_DEVICE *HfpDev;
    ACXSTREAM Stream;
    PACX_RTPACKET Packets;
    PMDL *PacketMdls;
    PUCHAR *PacketBuffers;
    ULONG PacketCount;
    ULONG PacketSize;
    ULONG ReadOffset;
    ULONG CurrentPacket;
    ULONG LastClientPacket;
    BOOLEAN ClientPacketValid;
    BOOLEAN EosSeen;
    ULONG EosPacket;
    ULONG EosLength;
    ULONGLONG FramesRendered;
    ULONGLONG LastPacketQpc;
    ULONGLONG LastTickQpc;
    ULONGLONG QpcRemainder;
    ULONG SampleRate;
    BOOLEAN Prepared;
    BOOLEAN Running;
} APPLE_BCM_BT_HFP_RENDER_STREAM;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BCM_BT_HFP_RENDER_STREAM,
                                   AppleBcmHfpGetRenderStream)

typedef struct _APPLE_BCM_BT_HFP_CHILD_CTX {
    APPLE_BCM_BT_HFP_DEVICE *HfpDev;
} APPLE_BCM_BT_HFP_CHILD_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BCM_BT_HFP_CHILD_CTX,
                                   AppleBcmHfpGetChildCtx)

typedef struct _APPLE_BCM_BT_HFP_CIRCUIT_CTX {
    APPLE_BCM_BT_HFP_DEVICE *HfpDev;
} APPLE_BCM_BT_HFP_CIRCUIT_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BCM_BT_HFP_CIRCUIT_CTX,
                                   AppleBcmHfpGetCircuitCtx)

typedef struct _APPLE_BCM_BT_HFP_JACK_CTX {
    APPLE_BCM_BT_HFP_DEVICE *HfpDev;
} APPLE_BCM_BT_HFP_JACK_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BCM_BT_HFP_JACK_CTX,
                                   AppleBcmHfpGetJackCtx)

typedef struct _APPLE_BCM_BT_HFP_TARGET_CTX {
    APPLE_BCM_BT_HFP_DEVICE *HfpDev;
} APPLE_BCM_BT_HFP_TARGET_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BCM_BT_HFP_TARGET_CTX,
                                   AppleBcmHfpGetTargetCtx)

struct _APPLE_BCM_BT_HFP_DEVICE {
    APPLE_BCM_BT_HFP_MANAGER *Manager;
    volatile LONG RefCount;
    volatile LONG TornDown;
    ULONG SlotIndex;
    ULONG Generation;
    BOOLEAN InUse;
    volatile LONG Removing;

    UNICODE_STRING SymbolicLink;
    WDFIOTARGET IoTarget;

    /* Async connection status update (IOCTL_BTHHFP_DEVICE_GET_CONNECTION_STATUS_UPDATE). */
    WDFREQUEST ConnRequest;
    WDFMEMORY ConnInMem;
    WDFMEMORY ConnOutMem;
    volatile LONG ConnPending;

    /* Async stream status update (IOCTL_BTHHFP_STREAM_GET_STATUS_UPDATE). */
    WDFREQUEST StreamStatusRequest;
    WDFMEMORY StreamStatusInMem;
    WDFMEMORY StreamStatusOutMem;
    volatile LONG StreamStatusPending;
    NTSTATUS LastStreamStatus;

    /* HFP device descriptor & capabilities. */
    BTHHFP_DESCRIPTOR2 Descriptor;
    WCHAR FriendlyNameBuf[128];
    UNICODE_STRING FriendlyName;

    /* Dynamic ACX raw child PDO + Capture & Render circuits. */
    WDFDEVICE ChildDevice;
    BOOLEAN ChildAdded;
    ACXCIRCUIT CaptureCircuit;
    ACXJACK CaptureJack;
    ACXCIRCUIT RenderCircuit;
    ACXJACK RenderJack;

    volatile LONG Connected;
    volatile LONG CodecId;
    LONG StreamOpenRefCount;
};

struct _APPLE_BCM_BT_HFP_MANAGER {
    PAPPLE_BCM_BT_DEVICE_CONTEXT BtContext;
    WDFDEVICE ParentDevice;
    WDFSPINLOCK HfpLock;
    WDFSPINLOCK WorkLock;
    WDFWORKITEM PnpWorkItem;
    WDFTIMER AudioTimer;
    PVOID PnpNotifyEntry;
    ULONGLONG QpcFrequency;
    volatile LONG Stopping;
    volatile LONG TimerRunning;
    ULONG NextGeneration;

    /* Deferred PnP & jack work queue (protected by WorkLock). */
    APPLE_BCM_BT_HFP_WORK_ITEM WorkQueue[APPLE_BCM_HFP_WORK_QUEUE_DEPTH];
    ULONG WorkHead;
    ULONG WorkTail;

    /* Active HFP bypass headset slots (dynamically allocated & refcounted so
     * lingering child PDOs, circuits, jacks, IoTargets, and open ACXSTREAMs
     * never alias a reconnecting headset on the same slot). */
    APPLE_BCM_BT_HFP_DEVICE *Devices[APPLE_BCM_HFP_MAX_DEVICES];
    /* Per-slot stream control locks (parented to ParentDevice, never deleted
     * during per-headset teardown so concurrent Acquire/ReleaseScoChannel or
     * BtAudio property calls can never observe a NULL/deleted WDFWAITLOCK). */
    WDFWAITLOCK SlotStreamLocks[APPLE_BCM_HFP_MAX_DEVICES];

    /* Active full-duplex SCO audio pipeline & streams (protected by HfpLock). */
    APPLE_BCM_BT_SCO_LINK_STATE ScoLink;
    APPLE_BCM_BT_HFP_PIPELINE Pipeline;
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ActiveCapture;
    APPLE_BCM_BT_HFP_RENDER_STREAM *ActiveRender;
    ULONGLONG LastScoRxQpc;
    ULONGLONG LastScoTxQpc;
    ULONG FallbackTxStreak;

    /* Live diagnostics persisted to PLUGPLAY_REGKEY_DRIVER for field inspection. */
    volatile LONG DiagStep;
    volatile LONG DiagStatus;
    volatile LONG DiagArrivals;
    volatile LONG DiagChildren;
    volatile LONG DiagScoOpens;
    volatile LONG DiagScoOpenStatus;
    volatile LONG DiagLastConnected;
    volatile LONG DiagTotalCapFrames;
    volatile LONG DiagTotalRenFrames;
    volatile LONG DiagJackCidHits;
    volatile LONG DiagBtAudioHits;
    volatile LONG DiagLastCodecId;
    volatile LONG DiagStreamStCount;
    volatile LONG DiagStreamStIoSt;
    volatile LONG DiagLastStreamSt;
};

static VOID AppleBcmHfpRecordDiag(_In_ APPLE_BCM_BT_HFP_MANAGER *Mgr,
                                  _In_ LONG Step, _In_ NTSTATUS Status)
{
    if (Mgr == NULL)
        return;
    InterlockedExchange(&Mgr->DiagStep, Step);
    InterlockedExchange(&Mgr->DiagStatus, (LONG)Status);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL)
        AppleBcmBtHfpAcxPersistDiag(Mgr->BtContext);
}

static VOID
AppleBcmHfpClearActiveScoLink(_In_ APPLE_BCM_BT_HFP_MANAGER *Mgr)
{
    if (Mgr == NULL)
        return;

    if (Mgr->HfpLock != NULL) {
        WdfSpinLockAcquire(Mgr->HfpLock);
        RtlZeroMemory(&Mgr->ScoLink, sizeof(Mgr->ScoLink));
        Mgr->LastScoRxQpc = 0ull;
        Mgr->LastScoTxQpc = 0ull;
        Mgr->FallbackTxStreak = 0u;
        WdfSpinLockRelease(Mgr->HfpLock);
    }
    AppleBcmBtClearScoLink(Mgr->BtContext);
}

/* Refcount helpers for dynamically allocated per-headset state. */
static VOID
AppleBcmHfpDevAddRef(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev)
{
    if (Dev != NULL)
        (VOID)InterlockedIncrement(&Dev->RefCount);
}

static VOID
AppleBcmHfpDevRelease(_In_opt_ APPLE_BCM_BT_HFP_DEVICE *Dev)
{
    if (Dev == NULL)
        return;
    if (InterlockedDecrement(&Dev->RefCount) == 0) {
        if (Dev->SymbolicLink.Buffer != NULL) {
            ExFreePoolWithTag(Dev->SymbolicLink.Buffer, APPLE_BCM_HFP_POOL_TAG);
            Dev->SymbolicLink.Buffer = NULL;
        }
        ExFreePoolWithTag(Dev, APPLE_BCM_HFP_POOL_TAG);
    }
}

/* Forward declarations. */
static VOID AppleBcmHfpArmConnStatusAsync(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev);
static VOID AppleBcmHfpArmStreamStatusAsync(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev);
static VOID AppleBcmHfpTeardownDevice(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev);

/* ------------------------------------------------------------------ *
 * Deferred PnP / jack work queue
 * ------------------------------------------------------------------ */

static VOID
AppleBcmHfpQueueWork(_In_ APPLE_BCM_BT_HFP_MANAGER *Mgr,
                     _In_ APPLE_BCM_BT_HFP_WORK_OP Op,
                     _In_ ULONG SlotIndex,
                     _In_ ULONG Generation,
                     _In_opt_ PCUNICODE_STRING SymLink)
{
    PWSTR copy = NULL;
    USHORT bytes = 0u;
    ULONG nextHead;
    BOOLEAN enqueued = FALSE;

    if (Mgr == NULL || Mgr->PnpWorkItem == NULL)
        return;

    if (SymLink != NULL && SymLink->Buffer != NULL && SymLink->Length > 0u) {
        bytes = SymLink->Length;
        copy = (PWSTR)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                      (SIZE_T)bytes + sizeof(WCHAR),
                                      APPLE_BCM_HFP_POOL_TAG);
        if (copy == NULL)
            return;
        RtlCopyMemory(copy, SymLink->Buffer, bytes);
        copy[bytes / sizeof(WCHAR)] = L'\0';
    }

    WdfSpinLockAcquire(Mgr->WorkLock);
    nextHead = (Mgr->WorkHead + 1u) & (APPLE_BCM_HFP_WORK_QUEUE_DEPTH - 1u);
    if (nextHead != Mgr->WorkTail) {
        APPLE_BCM_BT_HFP_WORK_ITEM *item = &Mgr->WorkQueue[Mgr->WorkHead];
        item->Op = Op;
        item->SlotIndex = SlotIndex;
        item->Generation = Generation;
        item->LinkBuffer = copy;
        item->LinkBytes = bytes;
        Mgr->WorkHead = nextHead;
        enqueued = TRUE;
    }
    WdfSpinLockRelease(Mgr->WorkLock);

    if (enqueued) {
        WdfWorkItemEnqueue(Mgr->PnpWorkItem);
    } else if (copy != NULL) {
        ExFreePoolWithTag(copy, APPLE_BCM_HFP_POOL_TAG);
    }
}

/* ------------------------------------------------------------------ *
 * bthhfenum.sys IOCTL helpers (METHOD_NEITHER over remote WDFIOTARGET)
 * ------------------------------------------------------------------ */

static NTSTATUS
AppleBcmHfpSendIoctlSync(_In_ WDFIOTARGET Target,
                         _In_ ULONG IoControlCode,
                         _In_reads_bytes_opt_(InLen) PVOID InBuf,
                         _In_ ULONG InLen,
                         _Out_writes_bytes_opt_(OutLen) PVOID OutBuf,
                         _In_ ULONG OutLen,
                         _In_ ULONG TimeoutMs,
                         _Out_opt_ PULONG_PTR BytesReturned)
{
    WDF_MEMORY_DESCRIPTOR inDesc;
    WDF_MEMORY_DESCRIPTOR outDesc;
    PWDF_MEMORY_DESCRIPTOR pIn = NULL;
    PWDF_MEMORY_DESCRIPTOR pOut = NULL;
    WDF_REQUEST_SEND_OPTIONS opts;
    ULONG_PTR returned = 0;
    NTSTATUS status;

    if (InBuf != NULL && InLen > 0u) {
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, InBuf, InLen);
        pIn = &inDesc;
    }
    if (OutBuf != NULL && OutLen > 0u) {
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, OutBuf, OutLen);
        pOut = &outDesc;
    }

    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opts, WDF_REL_TIMEOUT_IN_MS(TimeoutMs));

    status = WdfIoTargetSendIoctlSynchronously(Target, NULL, IoControlCode,
                                               pIn, pOut, &opts, &returned);
    if (BytesReturned != NULL)
        *BytesReturned = returned;
    return status;
}

static NTSTATUS
AppleBcmHfpQueryDescriptor(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev)
{
    ULONG bufSize = 1024u;
    PVOID buf = NULL;
    ULONG_PTR returned = 0;
    BOOLEAN isV2 = TRUE;
    NTSTATUS status;
    ULONG attempt;

    RtlZeroMemory(&Dev->Descriptor, sizeof(Dev->Descriptor));
    RtlZeroMemory(Dev->FriendlyNameBuf, sizeof(Dev->FriendlyNameBuf));
    Dev->FriendlyName.Buffer = Dev->FriendlyNameBuf;
    Dev->FriendlyName.Length = 0u;
    Dev->FriendlyName.MaximumLength = sizeof(Dev->FriendlyNameBuf);

    for (attempt = 0u; attempt < 2u; attempt++) {
        buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, bufSize,
                              APPLE_BCM_HFP_POOL_TAG);
        if (buf == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;

        status = AppleBcmHfpSendIoctlSync(
            Dev->IoTarget, IOCTL_BTHHFP_DEVICE_GET_DESCRIPTOR2,
            NULL, 0u, buf, bufSize, 2000u, &returned);
        if (status == STATUS_INVALID_DEVICE_REQUEST ||
            status == STATUS_NOT_SUPPORTED) {
            isV2 = FALSE;
            status = AppleBcmHfpSendIoctlSync(
                Dev->IoTarget, IOCTL_BTHHFP_DEVICE_GET_DESCRIPTOR,
                NULL, 0u, buf, bufSize, 2000u, &returned);
        }

        if (status == STATUS_BUFFER_TOO_SMALL && returned > bufSize &&
            returned <= 16384u) {
            ExFreePoolWithTag(buf, APPLE_BCM_HFP_POOL_TAG);
            buf = NULL;
            bufSize = (ULONG)returned;
            continue;
        }
        break;
    }

    if (!NT_SUCCESS(status)) {
        if (buf != NULL)
            ExFreePoolWithTag(buf, APPLE_BCM_HFP_POOL_TAG);
        return status;
    }

    if (isV2 && returned >= sizeof(BTHHFP_DESCRIPTOR2)) {
        PBTHHFP_DESCRIPTOR2 d2 = (PBTHHFP_DESCRIPTOR2)buf;
        Dev->Descriptor = *d2;
        if (d2->FriendlyName.Buffer != NULL && d2->FriendlyName.Length > 0u) {
            USHORT copyLen = d2->FriendlyName.Length;
            USHORT maxLen = sizeof(Dev->FriendlyNameBuf) - sizeof(WCHAR);
            if (copyLen > maxLen)
                copyLen = maxLen;
            RtlCopyMemory(Dev->FriendlyNameBuf, d2->FriendlyName.Buffer, copyLen);
            while (copyLen >= sizeof(WCHAR) &&
                   Dev->FriendlyNameBuf[(copyLen / sizeof(WCHAR)) - 1u] == L'\0') {
                copyLen -= sizeof(WCHAR);
            }
            Dev->FriendlyNameBuf[copyLen / sizeof(WCHAR)] = L'\0';
            Dev->FriendlyName.Length = copyLen;
        }
    } else if (returned >= sizeof(BTHHFP_DESCRIPTOR)) {
        PBTHHFP_DESCRIPTOR d1 = (PBTHHFP_DESCRIPTOR)buf;
        Dev->Descriptor.InputPinCategory = d1->InputPinCategory;
        Dev->Descriptor.OutputPinCategory = d1->OutputPinCategory;
        Dev->Descriptor.ContainerId = d1->ContainerId;
        Dev->Descriptor.SupportsVolume = d1->SupportsVolume;
        Dev->Descriptor.VolumePropertyValuesSize = d1->VolumePropertyValuesSize;
        if (d1->FriendlyName.Buffer != NULL && d1->FriendlyName.Length > 0u) {
            USHORT copyLen = d1->FriendlyName.Length;
            USHORT maxLen = sizeof(Dev->FriendlyNameBuf) - sizeof(WCHAR);
            if (copyLen > maxLen)
                copyLen = maxLen;
            RtlCopyMemory(Dev->FriendlyNameBuf, d1->FriendlyName.Buffer, copyLen);
            while (copyLen >= sizeof(WCHAR) &&
                   Dev->FriendlyNameBuf[(copyLen / sizeof(WCHAR)) - 1u] == L'\0') {
                copyLen -= sizeof(WCHAR);
            }
            Dev->FriendlyNameBuf[copyLen / sizeof(WCHAR)] = L'\0';
            Dev->FriendlyName.Length = copyLen;
        }
    } else {
        ExFreePoolWithTag(buf, APPLE_BCM_HFP_POOL_TAG);
        return STATUS_INFO_LENGTH_MISMATCH;
    }

    ExFreePoolWithTag(buf, APPLE_BCM_HFP_POOL_TAG);
    Dev->Descriptor.FriendlyName = Dev->FriendlyName;
    return STATUS_SUCCESS;
}

static VOID
AppleBcmHfpIndicateCapabilities(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev)
{
    BTHHFP_AUDIO_DEVICE_CAPABILTIES caps;
    NTSTATUS status;

    BTHHFP_AUDIO_DEVICE_CAPABILTIES_INIT(&caps);
    caps.Supports16kHzSampling = TRUE;

    status = AppleBcmHfpSendIoctlSync(
        Dev->IoTarget, IOCTL_BTHHFP_DEVICE_INDICATE_AUDIO_DEVICE_CAPABILITIES,
        &caps, sizeof(caps), NULL, 0u, 2000u, NULL);
    HFP_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_WARNING_LEVEL,
            "slot=%lu INDICATE_AUDIO_DEVICE_CAPABILITIES(16kHz=1) status=0x%x\n",
            Dev->SlotIndex, status);
}

static VOID
AppleBcmHfpQueryCodecId(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev)
{
    HFP_BYPASS_CODEC_ID_VERSION ver = REQ_HFP_BYPASS_CODEC_ID_V1;
    HFP_BYPASS_CODEC_ID_V1 codec;
    ULONG_PTR returned = 0;
    NTSTATUS status;

    RtlZeroMemory(&codec, sizeof(codec));
    status = AppleBcmHfpSendIoctlSync(
        Dev->IoTarget, IOCTL_BTHHFP_DEVICE_GET_CODEC_ID,
        &ver, sizeof(ver), &codec, sizeof(codec), 1000u, &returned);
    if (NT_SUCCESS(status) && returned >= sizeof(codec) &&
        (codec.CodecId == APPLE_BCM_BT_HFP_CODEC_CVSD ||
         codec.CodecId == APPLE_BCM_BT_HFP_CODEC_MSBC)) {
        InterlockedExchange(&Dev->CodecId, (LONG)codec.CodecId);
        InterlockedExchange(&Dev->Manager->DiagLastCodecId, (LONG)codec.CodecId);
        HFP_LOG(DPFLTR_INFO_LEVEL, "slot=%lu GET_CODEC_ID=%u (%s)\n",
                Dev->SlotIndex, (ULONG)codec.CodecId,
                codec.CodecId == APPLE_BCM_BT_HFP_CODEC_MSBC ? "mSBC 16kHz"
                                                             : "CVSD 8kHz");
    }
}

/* Async completion routine for IOCTL_BTHHFP_DEVICE_GET_CONNECTION_STATUS_UPDATE. */
static VOID
AppleBcmHfpConnStatusCompletion(_In_ WDFREQUEST Request,
                                _In_ WDFIOTARGET Target,
                                _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
                                _In_ WDFCONTEXT Context)
{
    APPLE_BCM_BT_HFP_DEVICE *dev = (APPLE_BCM_BT_HFP_DEVICE *)Context;
    NTSTATUS status = Params->IoStatus.Status;

    UNREFERENCED_PARAMETER(Request);
    UNREFERENCED_PARAMETER(Target);

    if (dev == NULL)
        return;

    InterlockedExchange(&dev->ConnPending, 0);

    if (InterlockedCompareExchange(&dev->Removing, 0, 0) != 0 ||
        InterlockedCompareExchange(&dev->Manager->Stopping, 0, 0) != 0)
        return;

    if (NT_SUCCESS(status)) {
        BOOL *pConn = (BOOL *)WdfMemoryGetBuffer(dev->ConnOutMem, NULL);
        LONG nowConn = (pConn != NULL && *pConn != FALSE) ? 1 : 0;
        LONG prevConn = InterlockedExchange(&dev->Connected, nowConn);
        InterlockedExchange(&dev->Manager->DiagLastConnected, nowConn);

        HFP_LOG(DPFLTR_INFO_LEVEL,
                "slot=%lu connection status update: %ld -> %ld\n",
                dev->SlotIndex, prevConn, nowConn);
        if (prevConn != nowConn) {
            if (nowConn == 0)
                AppleBcmHfpClearActiveScoLink(dev->Manager);
            AppleBcmHfpQueueWork(dev->Manager, HfpWorkOpJackChanged,
                                 dev->SlotIndex, dev->Generation, NULL);
        }
        AppleBcmHfpArmConnStatusAsync(dev);
    } else if (status != STATUS_CANCELLED &&
               status != STATUS_DEVICE_REMOVED &&
               status != STATUS_NO_SUCH_DEVICE) {
        HFP_LOG(DPFLTR_WARNING_LEVEL,
                "slot=%lu connection status update ended: 0x%x\n",
                dev->SlotIndex, status);
    }
}

static VOID
AppleBcmHfpArmConnStatusAsync(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev)
{
    WDF_REQUEST_REUSE_PARAMS reuse;
    BOOL *pImmediate;
    NTSTATUS status;

    if (Dev == NULL || Dev->IoTarget == NULL || Dev->ConnRequest == NULL)
        return;
    if (InterlockedCompareExchange(&Dev->Removing, 0, 0) != 0 ||
        InterlockedCompareExchange(&Dev->Manager->Stopping, 0, 0) != 0)
        return;
    if (InterlockedCompareExchange(&Dev->ConnPending, 1, 0) != 0)
        return;

    WDF_REQUEST_REUSE_PARAMS_INIT(&reuse, WDF_REQUEST_REUSE_NO_FLAGS,
                                  STATUS_SUCCESS);
    status = WdfRequestReuse(Dev->ConnRequest, &reuse);
    if (!NT_SUCCESS(status)) {
        InterlockedExchange(&Dev->ConnPending, 0);
        return;
    }

    pImmediate = (BOOL *)WdfMemoryGetBuffer(Dev->ConnInMem, NULL);
    if (pImmediate != NULL)
        *pImmediate = FALSE;

    status = WdfIoTargetFormatRequestForIoctl(
        Dev->IoTarget, Dev->ConnRequest,
        IOCTL_BTHHFP_DEVICE_GET_CONNECTION_STATUS_UPDATE,
        Dev->ConnInMem, NULL, Dev->ConnOutMem, NULL);
    if (!NT_SUCCESS(status)) {
        InterlockedExchange(&Dev->ConnPending, 0);
        return;
    }

    WdfRequestSetCompletionRoutine(Dev->ConnRequest,
                                   AppleBcmHfpConnStatusCompletion, Dev);
    if (!WdfRequestSend(Dev->ConnRequest, Dev->IoTarget, WDF_NO_SEND_OPTIONS)) {
        InterlockedExchange(&Dev->ConnPending, 0);
    }
}

/* Async completion routine for IOCTL_BTHHFP_STREAM_GET_STATUS_UPDATE. */
static VOID
AppleBcmHfpStreamStatusCompletion(_In_ WDFREQUEST Request,
                                  _In_ WDFIOTARGET Target,
                                  _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
                                  _In_ WDFCONTEXT Context)
{
    APPLE_BCM_BT_HFP_DEVICE *dev = (APPLE_BCM_BT_HFP_DEVICE *)Context;
    NTSTATUS status = Params->IoStatus.Status;

    UNREFERENCED_PARAMETER(Request);
    UNREFERENCED_PARAMETER(Target);

    if (dev == NULL)
        return;

    InterlockedExchange(&dev->StreamStatusPending, 0);
    InterlockedIncrement(&dev->Manager->DiagStreamStCount);
    InterlockedExchange(&dev->Manager->DiagStreamStIoSt, (LONG)status);

    if (InterlockedCompareExchange(&dev->Removing, 0, 0) != 0 ||
        InterlockedCompareExchange(&dev->Manager->Stopping, 0, 0) != 0)
        return;

    if (NT_SUCCESS(status)) {
        NTSTATUS *pStreamSt =
            (NTSTATUS *)WdfMemoryGetBuffer(dev->StreamStatusOutMem, NULL);
        if (pStreamSt != NULL) {
            dev->LastStreamStatus = *pStreamSt;
            InterlockedExchange(&dev->Manager->DiagLastStreamSt,
                                (LONG)dev->LastStreamStatus);
            HFP_LOG(DPFLTR_INFO_LEVEL,
                    "slot=%lu STREAM_GET_STATUS_UPDATE -> 0x%x\n",
                    dev->SlotIndex, dev->LastStreamStatus);
            if (!NT_SUCCESS(dev->LastStreamStatus))
                AppleBcmHfpClearActiveScoLink(dev->Manager);
        }
        /* Match Microsoft Sysvad BthhfpDevice.cpp: only re-arm while stream
         * status remains successful; once bthhfenum reports a stream drop,
         * stop re-arming until the next STREAM_OPEN. */
        if (dev->StreamOpenRefCount > 0 && NT_SUCCESS(dev->LastStreamStatus))
            AppleBcmHfpArmStreamStatusAsync(dev);
    }
}

static VOID
AppleBcmHfpArmStreamStatusAsync(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev)
{
    WDF_REQUEST_REUSE_PARAMS reuse;
    BOOL *pImmediate;
    NTSTATUS status;

    if (Dev == NULL || Dev->IoTarget == NULL ||
        Dev->StreamStatusRequest == NULL)
        return;
    if (InterlockedCompareExchange(&Dev->Removing, 0, 0) != 0)
        return;
    if (InterlockedCompareExchange(&Dev->StreamStatusPending, 1, 0) != 0)
        return;

    WDF_REQUEST_REUSE_PARAMS_INIT(&reuse, WDF_REQUEST_REUSE_NO_FLAGS,
                                  STATUS_SUCCESS);
    status = WdfRequestReuse(Dev->StreamStatusRequest, &reuse);
    if (!NT_SUCCESS(status)) {
        InterlockedExchange(&Dev->StreamStatusPending, 0);
        return;
    }

    /* Per bthhfpddi.h / Sysvad BthhfpDevice.cpp, IOCTL_BTHHFP_STREAM_GET_STATUS_UPDATE
     * input buffer is BOOL Immediate (FALSE = pend until status changes). */
    pImmediate = (BOOL *)WdfMemoryGetBuffer(Dev->StreamStatusInMem, NULL);
    if (pImmediate != NULL)
        *pImmediate = FALSE;

    status = WdfIoTargetFormatRequestForIoctl(
        Dev->IoTarget, Dev->StreamStatusRequest,
        IOCTL_BTHHFP_STREAM_GET_STATUS_UPDATE,
        Dev->StreamStatusInMem, NULL, Dev->StreamStatusOutMem, NULL);
    if (!NT_SUCCESS(status)) {
        InterlockedExchange(&Dev->StreamStatusPending, 0);
        return;
    }

    WdfRequestSetCompletionRoutine(Dev->StreamStatusRequest,
                                   AppleBcmHfpStreamStatusCompletion, Dev);
    if (!WdfRequestSend(Dev->StreamStatusRequest, Dev->IoTarget,
                        WDF_NO_SEND_OPTIONS)) {
        InterlockedExchange(&Dev->StreamStatusPending, 0);
    }
}

/* Refcounted SCO stream open / close on bthhfenum.sys (PASSIVE_LEVEL). */
static NTSTATUS
AppleBcmHfpAcquireScoChannel(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev)
{
    WDFWAITLOCK lock;
    NTSTATUS status = STATUS_SUCCESS;

    if (Dev == NULL || Dev->Manager == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    lock = Dev->Manager->SlotStreamLocks[Dev->SlotIndex];
    if (lock == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfWaitLockAcquire(lock, NULL);
    if (InterlockedCompareExchange(&Dev->Removing, 0, 0) != 0 ||
        Dev->IoTarget == NULL) {
        WdfWaitLockRelease(lock);
        return STATUS_DEVICE_REMOVED;
    }
    if (Dev->StreamOpenRefCount == 0) {
        /* Make sure BCM4388 routes SCO over PCIe HCI rings before opening. */
        (VOID)AppleBcmBtEnsureScoRoutingHci(Dev->Manager->BtContext);

        status = AppleBcmHfpSendIoctlSync(
            Dev->IoTarget, IOCTL_BTHHFP_STREAM_OPEN,
            NULL, 0u, NULL, 0u, 5000u, NULL);
        if (status == STATUS_DEVICE_BUSY)
            status = STATUS_SUCCESS;
        if (status == STATUS_INVALID_DEVICE_STATE &&
            InterlockedCompareExchange(&Dev->Connected, 0, 0) != 0 &&
            InterlockedCompareExchange(&Dev->Removing, 0, 0) == 0) {
            /* bthhfenum can return STATUS_INVALID_DEVICE_STATE briefly right
             * after RFCOMM SLC connect while AT+BCS codec selection settles. */
            LARGE_INTEGER delay;
            delay.QuadPart = -250ll * 10000ll;
            KeDelayExecutionThread(KernelMode, FALSE, &delay);
            if (InterlockedCompareExchange(&Dev->Removing, 0, 0) == 0 &&
                Dev->IoTarget != NULL) {
                status = AppleBcmHfpSendIoctlSync(
                    Dev->IoTarget, IOCTL_BTHHFP_STREAM_OPEN,
                    NULL, 0u, NULL, 0u, 5000u, NULL);
                if (status == STATUS_DEVICE_BUSY)
                    status = STATUS_SUCCESS;
            }
        }
        HFP_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_WARNING_LEVEL,
                "slot=%lu IOCTL_BTHHFP_STREAM_OPEN status=0x%x\n",
                Dev->SlotIndex, status);
        InterlockedIncrement(&Dev->Manager->DiagScoOpens);
        InterlockedExchange(&Dev->Manager->DiagScoOpenStatus, (LONG)status);
        AppleBcmHfpRecordDiag(Dev->Manager, 12, status);
        if (NT_SUCCESS(status)) {
            Dev->StreamOpenRefCount = 1;
            Dev->LastStreamStatus = STATUS_SUCCESS;
            AppleBcmHfpQueryCodecId(Dev);
            AppleBcmHfpArmStreamStatusAsync(Dev);
        }
    } else {
        Dev->StreamOpenRefCount++;
    }
    WdfWaitLockRelease(lock);
    return status;
}

static VOID
AppleBcmHfpReleaseScoChannel(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev)
{
    WDFWAITLOCK lock;

    if (Dev == NULL || Dev->Manager == NULL)
        return;
    lock = Dev->Manager->SlotStreamLocks[Dev->SlotIndex];
    if (lock == NULL)
        return;

    WdfWaitLockAcquire(lock, NULL);
    if (Dev->StreamOpenRefCount > 0) {
        Dev->StreamOpenRefCount--;
        if (Dev->StreamOpenRefCount == 0) {
            /* Snapshot live SCO/mSBC/PCM counters before tearing down the link. */
            AppleBcmBtHfpAcxPersistDiag(Dev->Manager->BtContext);
            if (Dev->StreamStatusRequest != NULL &&
                InterlockedCompareExchange(&Dev->StreamStatusPending, 0, 0) != 0) {
                (VOID)WdfRequestCancelSentRequest(Dev->StreamStatusRequest);
            }
            if (Dev->IoTarget != NULL &&
                InterlockedCompareExchange(&Dev->Removing, 0, 0) == 0) {
                NTSTATUS status = AppleBcmHfpSendIoctlSync(
                    Dev->IoTarget, IOCTL_BTHHFP_STREAM_CLOSE,
                    NULL, 0u, NULL, 0u, 3000u, NULL);
                HFP_LOG(DPFLTR_INFO_LEVEL,
                        "slot=%lu IOCTL_BTHHFP_STREAM_CLOSE status=0x%x\n",
                        Dev->SlotIndex, status);
            }
            AppleBcmHfpClearActiveScoLink(Dev->Manager);
        }
    }
    WdfWaitLockRelease(lock);
}

/* ------------------------------------------------------------------ *
 * Audio timer & SCO TX/RX real-time data pump
 * ------------------------------------------------------------------ */

static VOID
AppleBcmHfpUpdateAudioTimerLocked(_In_ APPLE_BCM_BT_HFP_MANAGER *Mgr)
{
    BOOLEAN needTimer =
        ((Mgr->ActiveCapture != NULL && Mgr->ActiveCapture->Running) ||
         (Mgr->ActiveRender != NULL && Mgr->ActiveRender->Running));

    if (Mgr->AudioTimer == NULL)
        return;

    if (needTimer && InterlockedCompareExchange(&Mgr->Stopping, 0, 0) == 0) {
        if (InterlockedCompareExchange(&Mgr->TimerRunning, 1, 0) == 0) {
            (VOID)WdfTimerStart(
                Mgr->AudioTimer,
                WDF_REL_TIMEOUT_IN_MS(APPLE_BCM_HFP_TIMER_PERIOD_MS));
        }
    } else {
        if (InterlockedExchange(&Mgr->TimerRunning, 0) != 0) {
            (VOID)WdfTimerStop(Mgr->AudioTimer, FALSE);
        }
    }
}

static VOID
AppleBcmHfpFlushPendingNotifies(
    _In_reads_(Count) APPLE_BCM_BT_HFP_PACKET_NOTIFY *Notifies,
    _In_ ULONG Count)
{
    ULONG i;

    for (i = 0u; i < Count; i++) {
        (VOID)AcxRtStreamNotifyPacketComplete(Notifies[i].Stream,
                                              Notifies[i].Packet,
                                              Notifies[i].Qpc);
        WdfObjectDereference(Notifies[i].Stream);
    }
}

static VOID
AppleBcmHfpBuildAndSendScoTx(_In_ APPLE_BCM_BT_HFP_MANAGER *Mgr,
                             _In_ ULONGLONG NowQpc)
{
    uint8_t scoPacket[APPLE_BCM_BT_SCO_MAX_PACKET_SIZE];
    size_t pktLen = 0u;

    WdfSpinLockAcquire(Mgr->HfpLock);
    if (Mgr->ScoLink.Active && Mgr->ScoLink.TxPacketLen > 0u) {
        uint8_t payload[APPLE_BCM_BT_SCO_MAX_PAYLOAD];
        size_t payloadLen = AppleBcmBtHfpPipelinePullScoTx(
            &Mgr->Pipeline, payload, Mgr->ScoLink.TxPacketLen);
        if (payloadLen > 0u && payloadLen <= APPLE_BCM_BT_SCO_MAX_PAYLOAD) {
            pktLen = AppleBcmBtScoBuildPacket(
                scoPacket, sizeof(scoPacket), Mgr->ScoLink.Handle,
                payload, (uint8_t)payloadLen);
            Mgr->LastScoTxQpc = NowQpc;
        }
    }
    WdfSpinLockRelease(Mgr->HfpLock);

    if (pktLen > 0u) {
        (VOID)AppleBcmBtEnqueueScoFrame(Mgr->BtContext, scoPacket,
                                        (ULONG)pktLen);
    }
}

static VOID
AppleBcmHfpEvtAudioTimer(_In_ WDFTIMER Timer)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT bt =
        AppleBcmBtGetContext(WdfTimerGetParentObject(Timer));
    APPLE_BCM_BT_HFP_MANAGER *mgr;
    APPLE_BCM_BT_HFP_PACKET_NOTIFY notifies[APPLE_BCM_HFP_MAX_PENDING_NOTIF];
    ULONG notifyCount = 0u;
    ULONGLONG nowQpc;
    ULONGLONG freq;
    BOOLEAN sendFallbackTx = FALSE;

    if (bt == NULL || bt->HfpState == NULL)
        return;
    mgr = (APPLE_BCM_BT_HFP_MANAGER *)bt->HfpState;
    if (InterlockedCompareExchange(&mgr->Stopping, 0, 0) != 0)
        return;

    /* Drain BCM4388 completion rings first so SCO_D2H frames arrive promptly
     * even on platforms without MSI delivery. */
    AppleBcmBtDrainRingsForSco(bt);

    nowQpc = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
    freq = mgr->QpcFrequency != 0u ? mgr->QpcFrequency : 24000000ull;

    WdfSpinLockAcquire(mgr->HfpLock);

    /* ---- Capture stream (Bluetooth mic -> Windows WaveRT) ---- */
    if (mgr->ActiveCapture != NULL && mgr->ActiveCapture->Running &&
        mgr->ActiveCapture->PacketBuffers != NULL &&
        mgr->ActiveCapture->PacketSize > 0u &&
        mgr->ActiveCapture->PacketCount > 0u) {
        APPLE_BCM_BT_HFP_CAPTURE_STREAM *cap = mgr->ActiveCapture;
        ULONGLONG delta = (cap->LastTickQpc != 0u && nowQpc > cap->LastTickQpc)
                              ? (nowQpc - cap->LastTickQpc)
                              : (freq * APPLE_BCM_HFP_TIMER_PERIOD_MS / 1000ull);
        ULONGLONG num;
        ULONG dueFrames;

        cap->LastTickQpc = nowQpc;
        /* Cap elapsed step to 40 ms so scheduling hiccups never burst-flood. */
        if (delta > freq / 25ull)
            delta = freq / 25ull;
        num = delta * (ULONGLONG)cap->SampleRate + cap->QpcRemainder;
        dueFrames = (ULONG)(num / freq);
        cap->QpcRemainder = num % freq;

        while (dueFrames > 0u) {
            int16_t pcm[256];
            ULONG chunkFrames = (dueFrames > 256u) ? 256u : dueFrames;
            ULONG remainingBytes = chunkFrames * APPLE_BCM_HFP_FRAME_BYTES;
            const UCHAR *src = (const UCHAR *)pcm;

            (void)AppleBcmBtHfpPipelineReadCapture(&mgr->Pipeline, pcm,
                                                   chunkFrames, cap->SampleRate);
            dueFrames -= chunkFrames;

            while (remainingBytes > 0u) {
                ULONG pktIdx = cap->WriteOffset / cap->PacketSize;
                ULONG inPkt = cap->WriteOffset % cap->PacketSize;
                ULONG space = cap->PacketSize - inPkt;
                ULONG copyBytes = (remainingBytes < space) ? remainingBytes : space;

                if (pktIdx >= cap->PacketCount || cap->PacketBuffers[pktIdx] == NULL) {
                    cap->WriteOffset = 0u;
                    break;
                }
                RtlCopyMemory(cap->PacketBuffers[pktIdx] + inPkt, src, copyBytes);
                src += copyBytes;
                remainingBytes -= copyBytes;
                cap->WriteOffset += copyBytes;
                cap->FramesCaptured += copyBytes / APPLE_BCM_HFP_FRAME_BYTES;
                InterlockedExchangeAdd(&mgr->DiagTotalCapFrames,
                                       (LONG)(copyBytes / APPLE_BCM_HFP_FRAME_BYTES));

                if (cap->WriteOffset % cap->PacketSize == 0u) {
                    ULONGLONG completed = cap->PacketsCompleted;
                    cap->LastPacketQpc = nowQpc;
                    cap->PacketsCompleted++;
                    if (cap->WriteOffset >= cap->PacketSize * cap->PacketCount)
                        cap->WriteOffset = 0u;
                    if (notifyCount < APPLE_BCM_HFP_MAX_PENDING_NOTIF) {
                        WdfObjectReference(cap->Stream);
                        notifies[notifyCount].Stream = cap->Stream;
                        notifies[notifyCount].Packet = completed;
                        notifies[notifyCount].Qpc = nowQpc;
                        notifyCount++;
                    }
                }
            }
        }
    }

    /* ---- Render stream (Windows WaveRT -> Bluetooth call speaker) ---- */
    if (mgr->ActiveRender != NULL && mgr->ActiveRender->Running &&
        mgr->ActiveRender->PacketBuffers != NULL &&
        mgr->ActiveRender->PacketSize > 0u &&
        mgr->ActiveRender->PacketCount > 0u) {
        APPLE_BCM_BT_HFP_RENDER_STREAM *ren = mgr->ActiveRender;
        ULONGLONG delta = (ren->LastTickQpc != 0u && nowQpc > ren->LastTickQpc)
                              ? (nowQpc - ren->LastTickQpc)
                              : (freq * APPLE_BCM_HFP_TIMER_PERIOD_MS / 1000ull);
        ULONGLONG num;
        ULONG dueFrames;

        ren->LastTickQpc = nowQpc;
        if (delta > freq / 25ull)
            delta = freq / 25ull;
        num = delta * (ULONGLONG)ren->SampleRate + ren->QpcRemainder;
        dueFrames = (ULONG)(num / freq);
        ren->QpcRemainder = num % freq;

        while (dueFrames > 0u) {
            int16_t pcm[256];
            ULONG chunkFrames = (dueFrames > 256u) ? 256u : dueFrames;
            ULONG remainingBytes = chunkFrames * APPLE_BCM_HFP_FRAME_BYTES;
            UCHAR *dst = (UCHAR *)pcm;

            while (remainingBytes > 0u) {
                ULONG pktIdx = ren->ReadOffset / ren->PacketSize;
                ULONG inPkt = ren->ReadOffset % ren->PacketSize;
                ULONG avail = ren->PacketSize - inPkt;
                ULONG chunk = (remainingBytes < avail) ? remainingBytes : avail;
                BOOLEAN haveData = FALSE;
                ULONG copyBytes = 0u;

                if (pktIdx >= ren->PacketCount || ren->PacketBuffers[pktIdx] == NULL) {
                    ren->ReadOffset = 0u;
                    RtlZeroMemory(dst, remainingBytes);
                    break;
                }

                if (!ren->ClientPacketValid ||
                    (ren->LastClientPacket - ren->CurrentPacket) < ren->PacketCount) {
                    haveData = TRUE;
                }

                if (haveData) {
                    copyBytes = chunk;
                    if (ren->EosSeen) {
                        ULONG pastEos = ren->CurrentPacket - ren->EosPacket;
                        if (ren->CurrentPacket == ren->EosPacket) {
                            if (inPkt >= ren->EosLength)
                                copyBytes = 0u;
                            else if (inPkt + copyBytes > ren->EosLength) {
                                copyBytes = ren->EosLength - inPkt;
                                copyBytes -= copyBytes % APPLE_BCM_HFP_FRAME_BYTES;
                            }
                        } else if (pastEos < 0x80000000u) {
                            copyBytes = 0u;
                        }
                    }
                }

                if (copyBytes > 0u)
                    RtlCopyMemory(dst, ren->PacketBuffers[pktIdx] + inPkt, copyBytes);
                if (copyBytes < chunk)
                    RtlZeroMemory(dst + copyBytes, chunk - copyBytes);

                dst += chunk;
                remainingBytes -= chunk;
                ren->ReadOffset += chunk;
                ren->FramesRendered += chunk / APPLE_BCM_HFP_FRAME_BYTES;
                InterlockedExchangeAdd(&mgr->DiagTotalRenFrames,
                                       (LONG)(chunk / APPLE_BCM_HFP_FRAME_BYTES));

                if (ren->ReadOffset % ren->PacketSize == 0u) {
                    ULONG completed = ren->CurrentPacket;
                    ren->LastPacketQpc = nowQpc;
                    ren->CurrentPacket++;
                    if (ren->ReadOffset >= ren->PacketSize * ren->PacketCount)
                        ren->ReadOffset = 0u;
                    if (notifyCount < APPLE_BCM_HFP_MAX_PENDING_NOTIF) {
                        WdfObjectReference(ren->Stream);
                        notifies[notifyCount].Stream = ren->Stream;
                        notifies[notifyCount].Packet = completed;
                        notifies[notifyCount].Qpc = nowQpc;
                        notifyCount++;
                    }
                }
            }

            (void)AppleBcmBtHfpPipelineWriteRender(&mgr->Pipeline, pcm,
                                                   chunkFrames, ren->SampleRate);
            dueFrames -= chunkFrames;
        }
    }

    /* Bounded fallback SCO TX pacing for initial link startup / brief air
     * dropouts only. Never flood a dead or disconnected SCO handle: once
     * 16 consecutive fallback packets (~120 ms) go out without inbound RX,
     * pause TX until RX resumes on an active link. */
    if (mgr->ScoLink.Active && mgr->ScoLink.TxPacketLen > 0u &&
        mgr->FallbackTxStreak < 16u &&
        ((mgr->ActiveCapture != NULL && mgr->ActiveCapture->Running) ||
         (mgr->ActiveRender != NULL && mgr->ActiveRender->Running))) {
        ULONGLONG nominalIntervalQpc;
        ULONGLONG sinceRx = (nowQpc > mgr->LastScoRxQpc)
                                ? (nowQpc - mgr->LastScoRxQpc)
                                : 0ull;
        ULONGLONG sinceTx = (nowQpc > mgr->LastScoTxQpc)
                                ? (nowQpc - mgr->LastScoTxQpc)
                                : freq;
        if (mgr->ScoLink.HostPcm) {
            ULONGLONG bytesPerSec =
                (mgr->ScoLink.LinkRateHz != 0u ? (ULONGLONG)mgr->ScoLink.LinkRateHz : 16000ull) * 2ull;
            nominalIntervalQpc = (freq * (ULONGLONG)mgr->ScoLink.TxPacketLen) / bytesPerSec;
        } else if (mgr->ScoLink.AirMode == APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT) {
            /* 60 bytes = 7.5 ms -> interval = TxPacketLen * 7.5ms / 60 */
            nominalIntervalQpc = (freq * (ULONGLONG)mgr->ScoLink.TxPacketLen) / 8000ull;
        } else {
            /* CVSD 8 kHz 16-bit = 16000 B/s */
            nominalIntervalQpc = (freq * (ULONGLONG)mgr->ScoLink.TxPacketLen) / 16000ull;
        }
        if (nominalIntervalQpc < freq / 500ull)
            nominalIntervalQpc = freq / 500ull;
        if ((mgr->LastScoRxQpc == 0u || sinceRx > (freq * 15ull / 1000ull)) &&
            sinceTx >= nominalIntervalQpc) {
            mgr->FallbackTxStreak++;
            sendFallbackTx = TRUE;
        }
    }

    WdfSpinLockRelease(mgr->HfpLock);

    AppleBcmHfpFlushPendingNotifies(notifies, notifyCount);

    if (sendFallbackTx)
        AppleBcmHfpBuildAndSendScoTx(mgr, nowQpc);
}

/* ------------------------------------------------------------------ *
 * ACX 1.1 format helpers (16 kHz default + 8 kHz, 16-bit mono PCM)
 * ------------------------------------------------------------------ */

static VOID
AppleBcmHfpFillPcmFormat(_Out_ PKSDATAFORMAT_WAVEFORMATEXTENSIBLE Format,
                         _In_ ULONG SampleRate)
{
    const WORD blockAlign = (WORD)APPLE_BCM_HFP_FRAME_BYTES;

    RtlZeroMemory(Format, sizeof(*Format));
    Format->DataFormat.FormatSize = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    Format->DataFormat.SampleSize = blockAlign;
    Format->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    Format->DataFormat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    Format->DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;

    Format->WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    Format->WaveFormatExt.Format.nChannels = 1u;
    Format->WaveFormatExt.Format.nSamplesPerSec = SampleRate;
    Format->WaveFormatExt.Format.wBitsPerSample = 16u;
    Format->WaveFormatExt.Format.nBlockAlign = blockAlign;
    Format->WaveFormatExt.Format.nAvgBytesPerSec = SampleRate * blockAlign;
    Format->WaveFormatExt.Format.cbSize =
        sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    Format->WaveFormatExt.Samples.wValidBitsPerSample = 16u;
    Format->WaveFormatExt.dwChannelMask = SPEAKER_FRONT_CENTER;
    Format->WaveFormatExt.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
}

static NTSTATUS
AppleBcmHfpPopulateFormatList(_In_ WDFDEVICE Device,
                              _In_ ACXDATAFORMATLIST List)
{
    static const ULONG kRates[2] = {
        APPLE_BCM_BT_MSBC_SAMPLE_RATE, /* 16 kHz default (WBS) */
        APPLE_BCM_BT_CVSD_SAMPLE_RATE, /* 8 kHz narrowband fallback */
    };
    WDF_OBJECT_ATTRIBUTES attrs;
    ACXDATAFORMAT defaultFmt = NULL;
    NTSTATUS status;
    ULONG i;

    for (i = 0u; i < RTL_NUMBER_OF(kRates); i++) {
        KSDATAFORMAT_WAVEFORMATEXTENSIBLE fmt;
        ACX_DATAFORMAT_CONFIG fmtCfg;
        ACXDATAFORMAT dataFmt = NULL;

        AppleBcmHfpFillPcmFormat(&fmt, kRates[i]);
        WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
        attrs.ParentObject = Device;
        ACX_DATAFORMAT_CONFIG_INIT_KS(&fmtCfg, &fmt);
        status = AcxDataFormatCreate(Device, &attrs, &fmtCfg, &dataFmt);
        if (!NT_SUCCESS(status))
            return status;
        status = AcxDataFormatListAddDataFormat(List, dataFmt);
        if (!NT_SUCCESS(status))
            return status;
        if (i == 0u)
            defaultFmt = dataFmt;
    }

    return AcxDataFormatListAssignDefaultDataFormat(List, defaultFmt);
}

static NTSTATUS
AppleBcmHfpCreateFormatList(_In_ WDFDEVICE Device,
                            _Out_ ACXDATAFORMATLIST *OutList)
{
    ACX_DATAFORMAT_LIST_CONFIG listConfig;
    WDF_OBJECT_ATTRIBUTES attrs;
    ACXDATAFORMATLIST list = NULL;
    NTSTATUS status;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Device;
    ACX_DATAFORMAT_LIST_CONFIG_INIT(&listConfig);
    status = AcxDataFormatListCreate(Device, &attrs, &listConfig, &list);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleBcmHfpPopulateFormatList(Device, list);
    if (!NT_SUCCESS(status))
        return status;

    *OutList = list;
    return STATUS_SUCCESS;
}

static BOOLEAN
AppleBcmHfpFormatValid(_In_ ACXDATAFORMAT Format, _Out_ PULONG OutRate)
{
    ULONG rate = AcxDataFormatGetSampleRate(Format);
    ULONG ch = AcxDataFormatGetChannelsCount(Format);
    ULONG bits = AcxDataFormatGetBitsPerSample(Format);

    if (ch != 1u || bits != 16u)
        return FALSE;
    if (rate != APPLE_BCM_BT_MSBC_SAMPLE_RATE &&
        rate != APPLE_BCM_BT_CVSD_SAMPLE_RATE)
        return FALSE;
    *OutRate = rate;
    return TRUE;
}

/* Shared WaveRT packet array allocation / teardown helper. */
static VOID
AppleBcmHfpFreeRtPacketArrays(_Inout_ PACX_RTPACKET *Packets,
                              _Inout_ PMDL **Mdls,
                              _Inout_ PUCHAR **Buffers,
                              _In_ ULONG PacketCount)
{
    ULONG i;

    if (*Mdls != NULL) {
        for (i = 0u; i < PacketCount; i++) {
            if ((*Mdls)[i] != NULL) {
                PVOID raw = MmGetMdlVirtualAddress((*Mdls)[i]);
                IoFreeMdl((*Mdls)[i]);
                if (raw != NULL)
                    ExFreePoolWithTag(raw, APPLE_BCM_HFP_POOL_TAG);
            }
        }
        ExFreePoolWithTag(*Mdls, APPLE_BCM_HFP_POOL_TAG);
        *Mdls = NULL;
    }
    if (*Buffers != NULL) {
        ExFreePoolWithTag(*Buffers, APPLE_BCM_HFP_POOL_TAG);
        *Buffers = NULL;
    }
    if (*Packets != NULL) {
        ExFreePoolWithTag(*Packets, APPLE_BCM_HFP_POOL_TAG);
        *Packets = NULL;
    }
}

static NTSTATUS
AppleBcmHfpAllocRtPacketArrays(_In_ ULONG PacketCount,
                               _In_ ULONG PacketSize,
                               _Out_ PACX_RTPACKET *OutPackets,
                               _Out_ PMDL **OutMdls,
                               _Out_ PUCHAR **OutBuffers)
{
    PACX_RTPACKET packets = NULL;
    PMDL *mdls = NULL;
    PUCHAR *buffers = NULL;
    ULONG allocBytes;
    ULONG firstOffset;
    ULONG i;
    NTSTATUS status;

    if (PacketCount == 0u || PacketSize == 0u ||
        PacketCount > APPLE_BCM_HFP_MAX_RT_PACKETS ||
        PacketSize > (1u << 20) ||
        (PacketSize % APPLE_BCM_HFP_FRAME_BYTES) != 0u)
        return STATUS_INVALID_PARAMETER;

    packets = (PACX_RTPACKET)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(ACX_RTPACKET) * PacketCount,
        APPLE_BCM_HFP_POOL_TAG);
    mdls = (PMDL *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(PMDL) * PacketCount,
        APPLE_BCM_HFP_POOL_TAG);
    buffers = (PUCHAR *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(PUCHAR) * PacketCount,
        APPLE_BCM_HFP_POOL_TAG);
    if (packets == NULL || mdls == NULL || buffers == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Fail;
    }

    allocBytes = (ULONG)ROUND_TO_PAGES((SIZE_T)PacketSize);
    firstOffset = allocBytes - PacketSize;

    for (i = 0u; i < PacketCount; i++) {
        PUCHAR raw = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, allocBytes,
                                             APPLE_BCM_HFP_POOL_TAG);
        ULONG offset = (i == 0u) ? firstOffset : 0u;
        PMDL mdl;

        if (raw == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto Fail;
        }
        mdl = IoAllocateMdl(raw, allocBytes, FALSE, FALSE, NULL);
        if (mdl == NULL) {
            ExFreePoolWithTag(raw, APPLE_BCM_HFP_POOL_TAG);
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto Fail;
        }
        MmBuildMdlForNonPagedPool(mdl);
        mdls[i] = mdl;
        buffers[i] = raw + offset;

        ACX_RTPACKET_INIT(&packets[i]);
        WDF_MEMORY_DESCRIPTOR_INIT_MDL(&packets[i].RtPacketBuffer, mdl,
                                       allocBytes);
        packets[i].RtPacketOffset = offset;
        packets[i].RtPacketSize = PacketSize;
    }

    *OutPackets = packets;
    *OutMdls = mdls;
    *OutBuffers = buffers;
    return STATUS_SUCCESS;

Fail:
    AppleBcmHfpFreeRtPacketArrays(&packets, &mdls, &buffers, PacketCount);
    return status;
}

/* ------------------------------------------------------------------ *
 * ACX Jack callback
 * ------------------------------------------------------------------ */

static NTSTATUS
AppleBcmHfpEvtJackRetrievePresence(_In_ ACXJACK Jack,
                                   _Out_ PBOOLEAN IsConnected)
{
    APPLE_BCM_BT_HFP_JACK_CTX *ctx = AppleBcmHfpGetJackCtx(Jack);

    if (ctx == NULL || ctx->HfpDev == NULL) {
        *IsConnected = FALSE;
        return STATUS_SUCCESS;
    }
    *IsConnected =
        (InterlockedCompareExchange(&ctx->HfpDev->Connected, 0, 0) != 0)
            ? TRUE
            : FALSE;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ *
 * ACX Capture Stream callbacks (Bluetooth Hands-Free Microphone)
 * ------------------------------------------------------------------ */

static NTSTATUS
AppleBcmHfpEvtCapPrepareHardware(_In_ ACXSTREAM Stream)
{
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx = AppleBcmHfpGetCaptureStream(Stream);
    NTSTATUS status;

    if (ctx == NULL || ctx->HfpDev == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (ctx->Prepared)
        return STATUS_SUCCESS;

    status = AppleBcmHfpAcquireScoChannel(ctx->HfpDev);
    if (NT_SUCCESS(status))
        ctx->Prepared = TRUE;
    return status;
}

static NTSTATUS
AppleBcmHfpEvtCapReleaseHardware(_In_ ACXSTREAM Stream)
{
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx = AppleBcmHfpGetCaptureStream(Stream);

    if (ctx == NULL || ctx->HfpDev == NULL)
        return STATUS_SUCCESS;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    ctx->Running = FALSE;
    AppleBcmHfpUpdateAudioTimerLocked(ctx->Manager);
    WdfSpinLockRelease(ctx->Manager->HfpLock);

    if (ctx->Prepared) {
        ctx->Prepared = FALSE;
        AppleBcmHfpReleaseScoChannel(ctx->HfpDev);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmHfpEvtCapRun(_In_ ACXSTREAM Stream)
{
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx = AppleBcmHfpGetCaptureStream(Stream);

    if (ctx == NULL || ctx->Manager == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    ctx->LastTickQpc = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
    ctx->QpcRemainder = 0ull;
    ctx->Running = TRUE;
    AppleBcmHfpUpdateAudioTimerLocked(ctx->Manager);
    WdfSpinLockRelease(ctx->Manager->HfpLock);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmHfpEvtCapPause(_In_ ACXSTREAM Stream)
{
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx = AppleBcmHfpGetCaptureStream(Stream);

    if (ctx == NULL || ctx->Manager == NULL)
        return STATUS_SUCCESS;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    ctx->Running = FALSE;
    AppleBcmHfpUpdateAudioTimerLocked(ctx->Manager);
    WdfSpinLockRelease(ctx->Manager->HfpLock);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmHfpEvtCapGetHwLatency(_In_ ACXSTREAM Stream,
                              _Out_ PULONG FifoSize,
                              _Out_ PULONG Delay)
{
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx = AppleBcmHfpGetCaptureStream(Stream);
    ULONG rate = (ctx != NULL && ctx->SampleRate != 0u)
                     ? ctx->SampleRate
                     : APPLE_BCM_BT_MSBC_SAMPLE_RATE;

    *FifoSize = (rate / 100u) * APPLE_BCM_HFP_FRAME_BYTES; /* 10 ms */
    *Delay = rate / 100u;                                  /* 10 ms in frames */
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmHfpEvtCapAllocPackets(_In_ ACXSTREAM Stream,
                              _In_ ULONG PacketCount,
                              _In_ ULONG PacketSize,
                              _Out_ PACX_RTPACKET *Packets)
{
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx = AppleBcmHfpGetCaptureStream(Stream);
    PACX_RTPACKET pkts = NULL;
    PMDL *mdls = NULL;
    PUCHAR *bufs = NULL;
    NTSTATUS status;

    if (ctx == NULL || ctx->Manager == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    AppleBcmHfpFreeRtPacketArrays(&ctx->Packets, &ctx->PacketMdls,
                                  &ctx->PacketBuffers, ctx->PacketCount);
    ctx->PacketCount = 0u;
    ctx->PacketSize = 0u;

    status = AppleBcmHfpAllocRtPacketArrays(PacketCount, PacketSize,
                                            &pkts, &mdls, &bufs);
    if (!NT_SUCCESS(status))
        return status;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    ctx->Packets = pkts;
    ctx->PacketMdls = mdls;
    ctx->PacketBuffers = bufs;
    ctx->PacketCount = PacketCount;
    ctx->PacketSize = PacketSize;
    ctx->WriteOffset = 0u;
    ctx->PacketsCompleted = 0ull;
    ctx->FramesCaptured = 0ull;
    WdfSpinLockRelease(ctx->Manager->HfpLock);

    *Packets = pkts;
    return STATUS_SUCCESS;
}

static VOID
AppleBcmHfpEvtCapFreePackets(_In_ ACXSTREAM Stream,
                             _In_ PACX_RTPACKET Packets,
                             _In_ ULONG PacketCount)
{
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx = AppleBcmHfpGetCaptureStream(Stream);
    PACX_RTPACKET oldPkts;
    PMDL *oldMdls;
    PUCHAR *oldBufs;
    ULONG oldCount;

    UNREFERENCED_PARAMETER(Packets);
    UNREFERENCED_PARAMETER(PacketCount);

    if (ctx == NULL || ctx->Manager == NULL)
        return;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    ctx->Running = FALSE;
    oldPkts = ctx->Packets;
    oldMdls = ctx->PacketMdls;
    oldBufs = ctx->PacketBuffers;
    oldCount = ctx->PacketCount;
    ctx->Packets = NULL;
    ctx->PacketMdls = NULL;
    ctx->PacketBuffers = NULL;
    ctx->PacketCount = 0u;
    ctx->PacketSize = 0u;
    AppleBcmHfpUpdateAudioTimerLocked(ctx->Manager);
    WdfSpinLockRelease(ctx->Manager->HfpLock);

    AppleBcmHfpFreeRtPacketArrays(&oldPkts, &oldMdls, &oldBufs, oldCount);
}

static NTSTATUS
AppleBcmHfpEvtCapGetCapturePacket(_In_ ACXSTREAM Stream,
                                  _Out_ PULONG LastCapturePacket,
                                  _Out_ PULONGLONG QPCPacketStart,
                                  _Out_ PBOOLEAN MoreData)
{
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx = AppleBcmHfpGetCaptureStream(Stream);

    if (ctx == NULL || ctx->Manager == NULL || ctx->PacketCount == 0u)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    if (ctx->PacketsCompleted == 0ull) {
        WdfSpinLockRelease(ctx->Manager->HfpLock);
        *LastCapturePacket = 0u;
        *QPCPacketStart = 0ull;
        *MoreData = FALSE;
        return STATUS_DEVICE_NOT_READY;
    }
    *LastCapturePacket = (ULONG)(ctx->PacketsCompleted - 1ull);
    *QPCPacketStart = ctx->LastPacketQpc;
    WdfSpinLockRelease(ctx->Manager->HfpLock);
    *MoreData = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmHfpEvtCapGetCurrentPacket(_In_ ACXSTREAM Stream,
                                  _Out_ PULONG CurrentPacket)
{
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx = AppleBcmHfpGetCaptureStream(Stream);

    if (ctx == NULL || ctx->Manager == NULL || ctx->PacketCount == 0u)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    *CurrentPacket = (ULONG)ctx->PacketsCompleted;
    WdfSpinLockRelease(ctx->Manager->HfpLock);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmHfpEvtCapGetPresentationPosition(_In_ ACXSTREAM Stream,
                                         _Out_ PULONGLONG PositionInBlocks,
                                         _Out_ PULONGLONG QPCPosition)
{
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx = AppleBcmHfpGetCaptureStream(Stream);
    LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);

    if (ctx == NULL || ctx->Manager == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    *PositionInBlocks = ctx->FramesCaptured;
    WdfSpinLockRelease(ctx->Manager->HfpLock);
    *QPCPosition = (ULONGLONG)qpc.QuadPart;
    return STATUS_SUCCESS;
}

static VOID
AppleBcmHfpEvtCapStreamCleanup(_In_ WDFOBJECT Object)
{
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx =
        AppleBcmHfpGetCaptureStream((ACXSTREAM)Object);
    PACX_RTPACKET oldPkts = NULL;
    PMDL *oldMdls = NULL;
    PUCHAR *oldBufs = NULL;
    ULONG oldCount = 0u;

    if (ctx == NULL || ctx->Manager == NULL)
        return;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    ctx->Running = FALSE;
    if (ctx->Manager->ActiveCapture == ctx)
        ctx->Manager->ActiveCapture = NULL;
    oldPkts = ctx->Packets;
    oldMdls = ctx->PacketMdls;
    oldBufs = ctx->PacketBuffers;
    oldCount = ctx->PacketCount;
    ctx->Packets = NULL;
    ctx->PacketMdls = NULL;
    ctx->PacketBuffers = NULL;
    ctx->PacketCount = 0u;
    AppleBcmHfpUpdateAudioTimerLocked(ctx->Manager);
    WdfSpinLockRelease(ctx->Manager->HfpLock);

    if (ctx->Prepared && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        ctx->Prepared = FALSE;
        AppleBcmHfpReleaseScoChannel(ctx->HfpDev);
    }
    AppleBcmHfpFreeRtPacketArrays(&oldPkts, &oldMdls, &oldBufs, oldCount);
}

static VOID
AppleBcmHfpEvtCapStreamDestroy(_In_ WDFOBJECT Object)
{
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx =
        AppleBcmHfpGetCaptureStream((ACXSTREAM)Object);

    if (ctx != NULL && ctx->HfpDev != NULL) {
        APPLE_BCM_BT_HFP_DEVICE *dev = ctx->HfpDev;
        ctx->HfpDev = NULL;
        AppleBcmHfpDevRelease(dev);
    }
}

static NTSTATUS
AppleBcmHfpEvtCapCreateStream(_In_ WDFDEVICE Device,
                              _In_ ACXCIRCUIT Circuit,
                              _In_ ACXPIN Pin,
                              _In_ PACXSTREAM_INIT StreamInit,
                              _In_ ACXDATAFORMAT StreamFormat,
                              _In_ const GUID *SignalProcessingMode,
                              _In_ ACXOBJECTBAG VarArguments)
{
    APPLE_BCM_BT_HFP_CHILD_CTX *childCtx = AppleBcmHfpGetChildCtx(Device);
    APPLE_BCM_BT_HFP_DEVICE *dev;
    APPLE_BCM_BT_HFP_MANAGER *mgr;
    ACX_STREAM_CALLBACKS streamCbs;
    ACX_RT_STREAM_CALLBACKS rtCbs;
    WDF_OBJECT_ATTRIBUTES attrs;
    APPLE_BCM_BT_HFP_CAPTURE_STREAM *ctx;
    ACXSTREAM stream = NULL;
    ULONG rate = 0u;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(SignalProcessingMode);
    UNREFERENCED_PARAMETER(VarArguments);

    if (childCtx == NULL || childCtx->HfpDev == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    dev = childCtx->HfpDev;
    mgr = dev->Manager;

    if (InterlockedCompareExchange(&dev->Removing, 0, 0) != 0 ||
        InterlockedCompareExchange(&mgr->Stopping, 0, 0) != 0)
        return STATUS_DEVICE_NOT_READY;
    if (AcxPinGetId(Pin) != APPLE_BCM_HFP_PIN_HOST)
        return STATUS_NOT_SUPPORTED;
    if (!AppleBcmHfpFormatValid(StreamFormat, &rate))
        return STATUS_NOT_SUPPORTED;

    ACX_STREAM_CALLBACKS_INIT(&streamCbs);
    streamCbs.EvtAcxStreamPrepareHardware = AppleBcmHfpEvtCapPrepareHardware;
    streamCbs.EvtAcxStreamReleaseHardware = AppleBcmHfpEvtCapReleaseHardware;
    streamCbs.EvtAcxStreamRun = AppleBcmHfpEvtCapRun;
    streamCbs.EvtAcxStreamPause = AppleBcmHfpEvtCapPause;
    status = AcxStreamInitAssignAcxStreamCallbacks(StreamInit, &streamCbs);
    if (!NT_SUCCESS(status))
        return status;

    ACX_RT_STREAM_CALLBACKS_INIT(&rtCbs);
    rtCbs.EvtAcxStreamGetHwLatency = AppleBcmHfpEvtCapGetHwLatency;
    rtCbs.EvtAcxStreamAllocateRtPackets = AppleBcmHfpEvtCapAllocPackets;
    rtCbs.EvtAcxStreamFreeRtPackets = AppleBcmHfpEvtCapFreePackets;
    rtCbs.EvtAcxStreamGetCapturePacket = AppleBcmHfpEvtCapGetCapturePacket;
    rtCbs.EvtAcxStreamGetCurrentPacket = AppleBcmHfpEvtCapGetCurrentPacket;
    rtCbs.EvtAcxStreamGetPresentationPosition =
        AppleBcmHfpEvtCapGetPresentationPosition;
    status = AcxStreamInitAssignAcxRtStreamCallbacks(StreamInit, &rtCbs);
    if (!NT_SUCCESS(status))
        return status;

    AcxStreamInitSetAcxRtStreamSupportsNotifications(StreamInit);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs,
                                            APPLE_BCM_BT_HFP_CAPTURE_STREAM);
    attrs.EvtCleanupCallback = AppleBcmHfpEvtCapStreamCleanup;
    attrs.EvtDestroyCallback = AppleBcmHfpEvtCapStreamDestroy;
    status = AcxRtStreamCreate(Device, Circuit, &attrs, &StreamInit, &stream);
    if (!NT_SUCCESS(status))
        return status;

    ctx = AppleBcmHfpGetCaptureStream(stream);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Manager = mgr;
    AppleBcmHfpDevAddRef(dev);
    ctx->HfpDev = dev;
    ctx->Stream = stream;
    ctx->SampleRate = rate;

    WdfSpinLockAcquire(mgr->HfpLock);
    if (mgr->ActiveCapture != NULL) {
        WdfSpinLockRelease(mgr->HfpLock);
        ctx->Manager = NULL;
        return STATUS_DEVICE_BUSY;
    }
    mgr->ActiveCapture = ctx;
    WdfSpinLockRelease(mgr->HfpLock);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ *
 * ACX Render Stream callbacks (Bluetooth Hands-Free Speaker)
 * ------------------------------------------------------------------ */

static NTSTATUS
AppleBcmHfpEvtRenPrepareHardware(_In_ ACXSTREAM Stream)
{
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx = AppleBcmHfpGetRenderStream(Stream);
    NTSTATUS status;

    if (ctx == NULL || ctx->HfpDev == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (ctx->Prepared)
        return STATUS_SUCCESS;

    status = AppleBcmHfpAcquireScoChannel(ctx->HfpDev);
    if (NT_SUCCESS(status))
        ctx->Prepared = TRUE;
    return status;
}

static NTSTATUS
AppleBcmHfpEvtRenReleaseHardware(_In_ ACXSTREAM Stream)
{
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx = AppleBcmHfpGetRenderStream(Stream);

    if (ctx == NULL || ctx->HfpDev == NULL)
        return STATUS_SUCCESS;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    ctx->Running = FALSE;
    AppleBcmHfpUpdateAudioTimerLocked(ctx->Manager);
    WdfSpinLockRelease(ctx->Manager->HfpLock);

    if (ctx->Prepared) {
        ctx->Prepared = FALSE;
        AppleBcmHfpReleaseScoChannel(ctx->HfpDev);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmHfpEvtRenRun(_In_ ACXSTREAM Stream)
{
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx = AppleBcmHfpGetRenderStream(Stream);

    if (ctx == NULL || ctx->Manager == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    ctx->LastTickQpc = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
    ctx->QpcRemainder = 0ull;
    ctx->Running = TRUE;
    AppleBcmHfpUpdateAudioTimerLocked(ctx->Manager);
    WdfSpinLockRelease(ctx->Manager->HfpLock);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmHfpEvtRenPause(_In_ ACXSTREAM Stream)
{
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx = AppleBcmHfpGetRenderStream(Stream);

    if (ctx == NULL || ctx->Manager == NULL)
        return STATUS_SUCCESS;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    ctx->Running = FALSE;
    AppleBcmHfpUpdateAudioTimerLocked(ctx->Manager);
    WdfSpinLockRelease(ctx->Manager->HfpLock);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmHfpEvtRenGetHwLatency(_In_ ACXSTREAM Stream,
                              _Out_ PULONG FifoSize,
                              _Out_ PULONG Delay)
{
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx = AppleBcmHfpGetRenderStream(Stream);
    ULONG rate = (ctx != NULL && ctx->SampleRate != 0u)
                     ? ctx->SampleRate
                     : APPLE_BCM_BT_MSBC_SAMPLE_RATE;

    *FifoSize = (rate / 100u) * APPLE_BCM_HFP_FRAME_BYTES;
    *Delay = rate / 100u;
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmHfpEvtRenAllocPackets(_In_ ACXSTREAM Stream,
                              _In_ ULONG PacketCount,
                              _In_ ULONG PacketSize,
                              _Out_ PACX_RTPACKET *Packets)
{
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx = AppleBcmHfpGetRenderStream(Stream);
    PACX_RTPACKET pkts = NULL;
    PMDL *mdls = NULL;
    PUCHAR *bufs = NULL;
    NTSTATUS status;

    if (ctx == NULL || ctx->Manager == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    AppleBcmHfpFreeRtPacketArrays(&ctx->Packets, &ctx->PacketMdls,
                                  &ctx->PacketBuffers, ctx->PacketCount);
    ctx->PacketCount = 0u;
    ctx->PacketSize = 0u;

    status = AppleBcmHfpAllocRtPacketArrays(PacketCount, PacketSize,
                                            &pkts, &mdls, &bufs);
    if (!NT_SUCCESS(status))
        return status;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    ctx->Packets = pkts;
    ctx->PacketMdls = mdls;
    ctx->PacketBuffers = bufs;
    ctx->PacketCount = PacketCount;
    ctx->PacketSize = PacketSize;
    ctx->ReadOffset = 0u;
    ctx->CurrentPacket = 0u;
    ctx->LastClientPacket = 0u;
    ctx->ClientPacketValid = FALSE;
    ctx->EosSeen = FALSE;
    ctx->FramesRendered = 0ull;
    WdfSpinLockRelease(ctx->Manager->HfpLock);

    *Packets = pkts;
    return STATUS_SUCCESS;
}

static VOID
AppleBcmHfpEvtRenFreePackets(_In_ ACXSTREAM Stream,
                             _In_ PACX_RTPACKET Packets,
                             _In_ ULONG PacketCount)
{
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx = AppleBcmHfpGetRenderStream(Stream);
    PACX_RTPACKET oldPkts;
    PMDL *oldMdls;
    PUCHAR *oldBufs;
    ULONG oldCount;

    UNREFERENCED_PARAMETER(Packets);
    UNREFERENCED_PARAMETER(PacketCount);

    if (ctx == NULL || ctx->Manager == NULL)
        return;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    ctx->Running = FALSE;
    oldPkts = ctx->Packets;
    oldMdls = ctx->PacketMdls;
    oldBufs = ctx->PacketBuffers;
    oldCount = ctx->PacketCount;
    ctx->Packets = NULL;
    ctx->PacketMdls = NULL;
    ctx->PacketBuffers = NULL;
    ctx->PacketCount = 0u;
    ctx->PacketSize = 0u;
    AppleBcmHfpUpdateAudioTimerLocked(ctx->Manager);
    WdfSpinLockRelease(ctx->Manager->HfpLock);

    AppleBcmHfpFreeRtPacketArrays(&oldPkts, &oldMdls, &oldBufs, oldCount);
}

static NTSTATUS
AppleBcmHfpEvtRenSetRenderPacket(_In_ ACXSTREAM Stream,
                                 _In_ ULONG Packet,
                                 _In_ ULONG Flags,
                                 _In_ ULONG EosPacketLength)
{
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx = AppleBcmHfpGetRenderStream(Stream);
    NTSTATUS status = STATUS_SUCCESS;

    if (ctx == NULL || ctx->Manager == NULL || ctx->PacketCount == 0u)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    if (ctx->EosSeen) {
        status = STATUS_INVALID_DEVICE_STATE;
    } else {
        ULONG ahead = Packet - ctx->CurrentPacket;
        if (ahead >= 0x80000000u) {
            status = STATUS_DATA_LATE_ERROR;
        } else if (ahead >= ctx->PacketCount) {
            status = STATUS_DATA_OVERRUN;
        } else {
            ctx->LastClientPacket = Packet;
            ctx->ClientPacketValid = TRUE;
            if ((Flags & (ULONG)KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) != 0u) {
                ctx->EosSeen = TRUE;
                ctx->EosPacket = Packet;
                ctx->EosLength = (EosPacketLength < ctx->PacketSize)
                                     ? EosPacketLength
                                     : ctx->PacketSize;
            }
        }
    }
    WdfSpinLockRelease(ctx->Manager->HfpLock);
    return status;
}

static NTSTATUS
AppleBcmHfpEvtRenGetCurrentPacket(_In_ ACXSTREAM Stream,
                                  _Out_ PULONG CurrentPacket)
{
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx = AppleBcmHfpGetRenderStream(Stream);

    if (ctx == NULL || ctx->Manager == NULL || ctx->PacketCount == 0u)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    *CurrentPacket = ctx->CurrentPacket;
    WdfSpinLockRelease(ctx->Manager->HfpLock);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmHfpEvtRenGetPresentationPosition(_In_ ACXSTREAM Stream,
                                         _Out_ PULONGLONG PositionInBlocks,
                                         _Out_ PULONGLONG QPCPosition)
{
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx = AppleBcmHfpGetRenderStream(Stream);
    LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);

    if (ctx == NULL || ctx->Manager == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    *PositionInBlocks = ctx->FramesRendered;
    WdfSpinLockRelease(ctx->Manager->HfpLock);
    *QPCPosition = (ULONGLONG)qpc.QuadPart;
    return STATUS_SUCCESS;
}

static VOID
AppleBcmHfpEvtRenStreamCleanup(_In_ WDFOBJECT Object)
{
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx =
        AppleBcmHfpGetRenderStream((ACXSTREAM)Object);
    PACX_RTPACKET oldPkts = NULL;
    PMDL *oldMdls = NULL;
    PUCHAR *oldBufs = NULL;
    ULONG oldCount = 0u;

    if (ctx == NULL || ctx->Manager == NULL)
        return;

    WdfSpinLockAcquire(ctx->Manager->HfpLock);
    ctx->Running = FALSE;
    if (ctx->Manager->ActiveRender == ctx)
        ctx->Manager->ActiveRender = NULL;
    oldPkts = ctx->Packets;
    oldMdls = ctx->PacketMdls;
    oldBufs = ctx->PacketBuffers;
    oldCount = ctx->PacketCount;
    ctx->Packets = NULL;
    ctx->PacketMdls = NULL;
    ctx->PacketBuffers = NULL;
    ctx->PacketCount = 0u;
    AppleBcmHfpUpdateAudioTimerLocked(ctx->Manager);
    WdfSpinLockRelease(ctx->Manager->HfpLock);

    if (ctx->Prepared && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        ctx->Prepared = FALSE;
        AppleBcmHfpReleaseScoChannel(ctx->HfpDev);
    }
    AppleBcmHfpFreeRtPacketArrays(&oldPkts, &oldMdls, &oldBufs, oldCount);
}

static VOID
AppleBcmHfpEvtRenStreamDestroy(_In_ WDFOBJECT Object)
{
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx =
        AppleBcmHfpGetRenderStream((ACXSTREAM)Object);

    if (ctx != NULL && ctx->HfpDev != NULL) {
        APPLE_BCM_BT_HFP_DEVICE *dev = ctx->HfpDev;
        ctx->HfpDev = NULL;
        AppleBcmHfpDevRelease(dev);
    }
}

static NTSTATUS
AppleBcmHfpEvtRenCreateStream(_In_ WDFDEVICE Device,
                              _In_ ACXCIRCUIT Circuit,
                              _In_ ACXPIN Pin,
                              _In_ PACXSTREAM_INIT StreamInit,
                              _In_ ACXDATAFORMAT StreamFormat,
                              _In_ const GUID *SignalProcessingMode,
                              _In_ ACXOBJECTBAG VarArguments)
{
    APPLE_BCM_BT_HFP_CHILD_CTX *childCtx = AppleBcmHfpGetChildCtx(Device);
    APPLE_BCM_BT_HFP_DEVICE *dev;
    APPLE_BCM_BT_HFP_MANAGER *mgr;
    ACX_STREAM_CALLBACKS streamCbs;
    ACX_RT_STREAM_CALLBACKS rtCbs;
    WDF_OBJECT_ATTRIBUTES attrs;
    APPLE_BCM_BT_HFP_RENDER_STREAM *ctx;
    ACXSTREAM stream = NULL;
    ULONG rate = 0u;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(SignalProcessingMode);
    UNREFERENCED_PARAMETER(VarArguments);

    if (childCtx == NULL || childCtx->HfpDev == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    dev = childCtx->HfpDev;
    mgr = dev->Manager;

    if (InterlockedCompareExchange(&dev->Removing, 0, 0) != 0 ||
        InterlockedCompareExchange(&mgr->Stopping, 0, 0) != 0)
        return STATUS_DEVICE_NOT_READY;
    if (AcxPinGetId(Pin) != APPLE_BCM_HFP_PIN_HOST)
        return STATUS_NOT_SUPPORTED;
    if (!AppleBcmHfpFormatValid(StreamFormat, &rate))
        return STATUS_NOT_SUPPORTED;

    ACX_STREAM_CALLBACKS_INIT(&streamCbs);
    streamCbs.EvtAcxStreamPrepareHardware = AppleBcmHfpEvtRenPrepareHardware;
    streamCbs.EvtAcxStreamReleaseHardware = AppleBcmHfpEvtRenReleaseHardware;
    streamCbs.EvtAcxStreamRun = AppleBcmHfpEvtRenRun;
    streamCbs.EvtAcxStreamPause = AppleBcmHfpEvtRenPause;
    status = AcxStreamInitAssignAcxStreamCallbacks(StreamInit, &streamCbs);
    if (!NT_SUCCESS(status))
        return status;

    ACX_RT_STREAM_CALLBACKS_INIT(&rtCbs);
    rtCbs.EvtAcxStreamGetHwLatency = AppleBcmHfpEvtRenGetHwLatency;
    rtCbs.EvtAcxStreamAllocateRtPackets = AppleBcmHfpEvtRenAllocPackets;
    rtCbs.EvtAcxStreamFreeRtPackets = AppleBcmHfpEvtRenFreePackets;
    rtCbs.EvtAcxStreamSetRenderPacket = AppleBcmHfpEvtRenSetRenderPacket;
    rtCbs.EvtAcxStreamGetCurrentPacket = AppleBcmHfpEvtRenGetCurrentPacket;
    rtCbs.EvtAcxStreamGetPresentationPosition =
        AppleBcmHfpEvtRenGetPresentationPosition;
    status = AcxStreamInitAssignAcxRtStreamCallbacks(StreamInit, &rtCbs);
    if (!NT_SUCCESS(status))
        return status;

    AcxStreamInitSetAcxRtStreamSupportsNotifications(StreamInit);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs,
                                            APPLE_BCM_BT_HFP_RENDER_STREAM);
    attrs.EvtCleanupCallback = AppleBcmHfpEvtRenStreamCleanup;
    attrs.EvtDestroyCallback = AppleBcmHfpEvtRenStreamDestroy;
    status = AcxRtStreamCreate(Device, Circuit, &attrs, &StreamInit, &stream);
    if (!NT_SUCCESS(status))
        return status;

    ctx = AppleBcmHfpGetRenderStream(stream);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Manager = mgr;
    AppleBcmHfpDevAddRef(dev);
    ctx->HfpDev = dev;
    ctx->Stream = stream;
    ctx->SampleRate = rate;

    WdfSpinLockAcquire(mgr->HfpLock);
    if (mgr->ActiveRender != NULL) {
        WdfSpinLockRelease(mgr->HfpLock);
        ctx->Manager = NULL;
        return STATUS_DEVICE_BUSY;
    }
    mgr->ActiveRender = ctx;
    WdfSpinLockRelease(mgr->HfpLock);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ *
 * Dynamic raw ACX child PDO + Capture & Render circuit creation
 * ------------------------------------------------------------------ */

static VOID
AppleBcmHfpEvtBtAudioProperty(_In_ ACXOBJECT Object,
                              _In_ WDFREQUEST Request)
{
    APPLE_BCM_BT_HFP_CIRCUIT_CTX *cctx = AppleBcmHfpGetCircuitCtx(Object);
    APPLE_BCM_BT_HFP_DEVICE *dev = (cctx != NULL) ? cctx->HfpDev : NULL;
    ACX_REQUEST_PARAMETERS params;
    NTSTATUS status = STATUS_INVALID_DEVICE_STATE;

    ACX_REQUEST_PARAMETERS_INIT(&params);
    AcxRequestGetParameters(Request, &params);

    if (dev != NULL && dev->Manager != NULL &&
        InterlockedCompareExchange(&dev->Removing, 0, 0) == 0 &&
        InterlockedCompareExchange(&dev->Manager->Stopping, 0, 0) == 0) {
        WDFWAITLOCK lock = dev->Manager->SlotStreamLocks[dev->SlotIndex];
        if (params.Parameters.Property.Verb == AcxPropertyVerbGet &&
            (params.Parameters.Property.Id == KSPROPERTY_ONESHOT_RECONNECT ||
             params.Parameters.Property.Id == KSPROPERTY_ONESHOT_DISCONNECT) &&
            lock != NULL) {
            ULONG ioctl =
                (params.Parameters.Property.Id == KSPROPERTY_ONESHOT_DISCONNECT)
                    ? IOCTL_BTHHFP_DEVICE_REQUEST_DISCONNECT
                    : IOCTL_BTHHFP_DEVICE_REQUEST_CONNECT;
            WdfWaitLockAcquire(lock, NULL);
            if (InterlockedCompareExchange(&dev->Removing, 0, 0) == 0 &&
                dev->IoTarget != NULL) {
                InterlockedIncrement(&dev->Manager->DiagBtAudioHits);
                status = AppleBcmHfpSendIoctlSync(dev->IoTarget, ioctl,
                                                  NULL, 0u, NULL, 0u, 2000u,
                                                  NULL);
            } else {
                status = STATUS_DEVICE_REMOVED;
            }
            WdfWaitLockRelease(lock);
            HFP_LOG(DPFLTR_INFO_LEVEL,
                    "slot=%lu KSPROPSETID_BtAudio id=%lu -> ioctl=0x%x status=0x%x\n",
                    dev->SlotIndex, params.Parameters.Property.Id, ioctl, status);
            AppleBcmHfpRecordDiag(
                dev->Manager,
                (ioctl == IOCTL_BTHHFP_DEVICE_REQUEST_CONNECT) ? 13 : 14,
                status);
            AppleBcmBtHfpAcxPersistDiag(dev->Manager->BtContext);
        } else {
            status = STATUS_NOT_SUPPORTED;
        }
    }

    WdfRequestCompleteWithInformation(Request, status, 0);
}

static const ACX_PROPERTY_ITEM kHfpBtAudioProps[] = {
    {
        &KSPROPSETID_BtAudio,
        KSPROPERTY_ONESHOT_RECONNECT,
        ACX_PROPERTY_ITEM_FLAG_GET,
        AppleBcmHfpEvtBtAudioProperty,
        NULL,
        0u,
        0u,
        0u,
    },
    {
        &KSPROPSETID_BtAudio,
        KSPROPERTY_ONESHOT_DISCONNECT,
        ACX_PROPERTY_ITEM_FLAG_GET,
        AppleBcmHfpEvtBtAudioProperty,
        NULL,
        0u,
        0u,
        0u,
    },
};

/* Return the Bluetooth headset's ContainerId on KSPROPERTY_JACK_CONTAINERID so
 * AudioEndpointBuilder places the SWD\MMDEVAPI Hands-Free Capture and Render
 * endpoints inside the same device container as BthA2dp and BthHFEnum. */
static VOID
AppleBcmHfpEvtJackContainerId(_In_ ACXOBJECT Object, _In_ WDFREQUEST Request)
{
    ACXPIN pin = (ACXPIN)Object;
    ACXCIRCUIT circuit = AcxPinGetCircuit(pin);
    APPLE_BCM_BT_HFP_CIRCUIT_CTX *cctx =
        (circuit != NULL) ? AppleBcmHfpGetCircuitCtx(circuit) : NULL;
    APPLE_BCM_BT_HFP_DEVICE *dev = (cctx != NULL) ? cctx->HfpDev : NULL;
    ACX_REQUEST_PARAMETERS params;
    NTSTATUS status = STATUS_INVALID_DEVICE_STATE;
    ULONG_PTR info = 0;

    ACX_REQUEST_PARAMETERS_INIT(&params);
    AcxRequestGetParameters(Request, &params);

    if (dev != NULL &&
        params.Parameters.Property.Verb == AcxPropertyVerbGet &&
        params.Parameters.Property.Id == KSPROPERTY_JACK_CONTAINERID) {
        InterlockedIncrement(&dev->Manager->DiagJackCidHits);
        if (params.Parameters.Property.ValueCb == 0u) {
            status = STATUS_BUFFER_OVERFLOW;
            info = sizeof(GUID);
        } else if (params.Parameters.Property.ValueCb < sizeof(GUID) ||
                   params.Parameters.Property.Value == NULL) {
            status = STATUS_BUFFER_TOO_SMALL;
            info = sizeof(GUID);
        } else {
            RtlCopyMemory(params.Parameters.Property.Value,
                          &dev->Descriptor.ContainerId, sizeof(GUID));
            status = STATUS_SUCCESS;
            info = sizeof(GUID);
        }
    } else {
        status = STATUS_NOT_SUPPORTED;
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

static const ACX_PROPERTY_ITEM kHfpJackProps[] = {
    {
        &KSPROPSETID_Jack,
        KSPROPERTY_JACK_CONTAINERID,
        ACX_PROPERTY_ITEM_FLAG_GET,
        AppleBcmHfpEvtJackContainerId,
        NULL,
        0u,
        sizeof(GUID),
        0u,
    },
};

/* Parse bthhfenum's indirect FriendlyName resource string
 * (e.g. "@System32\drivers\bthhfenum.sys,#2;%1 Hands-Free%0;(AirPods)")
 * into a clean display string ("AirPods Hands-Free") for DEVPKEY_Device_FriendlyName. */
static ULONG
AppleBcmHfpBuildDisplayName(_In_ PCUNICODE_STRING Src,
                            _Out_writes_(OutCap) WCHAR *OutBuf,
                            _In_ ULONG OutCap)
{
    ULONG n = (Src != NULL && Src->Buffer != NULL)
                  ? (ULONG)(Src->Length / sizeof(WCHAR))
                  : 0u;
    ULONG pos = 0u;
    ULONG i;

    if (OutCap < 2u)
        return 0u;
    RtlZeroMemory(OutBuf, OutCap * sizeof(WCHAR));

    if (n > 0u && Src->Buffer[0] == L'@') {
        ULONG openIdx = n;
        ULONG closeIdx = n;
        for (i = 0u; i + 1u < n; i++) {
            if (Src->Buffer[i] == L';' && Src->Buffer[i + 1u] == L'(') {
                openIdx = i + 2u;
                break;
            }
        }
        if (openIdx < n) {
            for (i = n; i > openIdx; i--) {
                if (Src->Buffer[i - 1u] == L')') {
                    closeIdx = i - 1u;
                    break;
                }
            }
        }
        if (openIdx < closeIdx) {
            static const WCHAR kSuffix[] = L" Hands-Free";
            ULONG nameLen = closeIdx - openIdx;
            if (nameLen > OutCap - 13u)
                nameLen = OutCap - 13u;
            for (i = 0u; i < nameLen; i++)
                OutBuf[pos++] = Src->Buffer[openIdx + i];
            for (i = 0u; kSuffix[i] != L'\0' && pos + 1u < OutCap; i++)
                OutBuf[pos++] = kSuffix[i];
            OutBuf[pos] = L'\0';
            return pos;
        }
    }

    if (n > 0u) {
        if (n >= OutCap)
            n = OutCap - 1u;
        for (i = 0u; i < n; i++)
            OutBuf[pos++] = Src->Buffer[i];
        OutBuf[pos] = L'\0';
        return pos;
    }

    {
        static const WCHAR kFallback[] = L"Bluetooth Hands-Free";
        for (i = 0u; kFallback[i] != L'\0' && pos + 1u < OutCap; i++)
            OutBuf[pos++] = kFallback[i];
        OutBuf[pos] = L'\0';
        return pos;
    }
}

static NTSTATUS
AppleBcmHfpAddOneCircuit(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev,
                         _In_ BOOLEAN IsCapture,
                         _Out_ ACXCIRCUIT *OutCircuit,
                         _Out_ ACXJACK *OutJack)
{
    WDFDEVICE child = Dev->ChildDevice;
    PACXCIRCUIT_INIT circuitInit = NULL;
    ACXCIRCUIT circuit = NULL;
    APPLE_BCM_BT_HFP_CIRCUIT_CTX *circuitCtx;
    ACXDATAFORMATLIST fmtList = NULL;
    ACXPIN pins[APPLE_BCM_HFP_PIN_COUNT];
    ACX_PIN_CONFIG pinCfg;
    ACX_JACK_CONFIG jackCfg;
    ACX_JACK_CALLBACKS jackCbs;
    ACXJACK jack = NULL;
    APPLE_BCM_BT_HFP_JACK_CTX *jackCtx;
    WDF_OBJECT_ATTRIBUTES attrs;
    GUID compId = IsCapture ? kHfpCaptureCircuitBaseGuid : kHfpRenderCircuitBaseGuid;
    GUID bridgeCategory;
    WCHAR nameBuf[160];
    UNICODE_STRING circuitName;
    NTSTATUS status;

    compId.Data4[7] = (UCHAR)(Dev->SlotIndex & 0xffu);

    if (IsCapture) {
        bridgeCategory = Dev->Descriptor.InputPinCategory;
        if (RtlEqualMemory(&bridgeCategory, &kHfpGuidNull, sizeof(GUID)) ||
            RtlEqualMemory(&bridgeCategory, &KSCATEGORY_AUDIO, sizeof(GUID)))
            bridgeCategory = KSNODETYPE_HEADSET_MICROPHONE;
    } else {
        bridgeCategory = Dev->Descriptor.OutputPinCategory;
        if (RtlEqualMemory(&bridgeCategory, &kHfpGuidNull, sizeof(GUID)) ||
            RtlEqualMemory(&bridgeCategory, &KSCATEGORY_AUDIO, sizeof(GUID)))
            bridgeCategory = KSNODETYPE_HEADSET_SPEAKERS;
    }

    /* ACX passes the circuit name as the WdfDeviceCreateDeviceInterface
     * ReferenceString. ntoskrnl!IoRegisterDeviceInterface rejects non-ASCII
     * characters (such as Apple's U+2019 curly apostrophe in AirPods names)
     * with STATUS_INVALID_DEVICE_REQUEST (0xC0000010), and Capture/Render
     * circuits on the same child PDO must use distinct ReferenceStrings.
     * The user-facing headset name comes from the child PDO's DeviceText. */
    RtlZeroMemory(nameBuf, sizeof(nameBuf));
    circuitName.Buffer = nameBuf;
    circuitName.Length = 0u;
    circuitName.MaximumLength = sizeof(nameBuf);
    (VOID)RtlAppendUnicodeToString(&circuitName,
                                   IsCapture ? L"BthHfpMic" : L"BthHfpSpk");
    {
        WCHAR slotCh[2];
        slotCh[0] = (WCHAR)(L'0' + (Dev->SlotIndex % 10u));
        slotCh[1] = L'\0';
        (VOID)RtlAppendUnicodeToString(&circuitName, slotCh);
    }

    circuitInit = AcxCircuitInitAllocate(child);
    if (circuitInit == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    AcxCircuitInitSetComponentId(circuitInit, &compId);
    status = AcxCircuitInitAssignName(circuitInit, &circuitName);
    if (!NT_SUCCESS(status))
        goto Fail;

    AcxCircuitInitSetCircuitType(
        circuitInit, IsCapture ? AcxCircuitTypeCapture : AcxCircuitTypeRender);
    status = AcxCircuitInitAssignAcxCreateStreamCallback(
        circuitInit,
        IsCapture ? AppleBcmHfpEvtCapCreateStream : AppleBcmHfpEvtRenCreateStream);
    if (!NT_SUCCESS(status))
        goto Fail;

    status = AcxCircuitInitAssignProperties(
        circuitInit, (PACX_PROPERTY_ITEM)kHfpBtAudioProps,
        RTL_NUMBER_OF(kHfpBtAudioProps));
    if (!NT_SUCCESS(status))
        goto Fail;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_BCM_BT_HFP_CIRCUIT_CTX);
    attrs.ParentObject = child;
    status = AcxCircuitCreate(child, &attrs, &circuitInit, &circuit);
    if (!NT_SUCCESS(status)) {
        AppleBcmHfpRecordDiag(Dev->Manager, IsCapture ? 81 : 91, status);
        goto Fail;
    }
    circuitInit = NULL; /* consumed */
    circuitCtx = AppleBcmHfpGetCircuitCtx(circuit);
    circuitCtx->HfpDev = Dev;

    status = AppleBcmHfpCreateFormatList(child, &fmtList);
    if (!NT_SUCCESS(status)) {
        AppleBcmHfpRecordDiag(Dev->Manager, IsCapture ? 82 : 92, status);
        return status;
    }

    /* Host pin (Pin 0). */
    ACX_PIN_CONFIG_INIT_ID(&pinCfg, APPLE_BCM_HFP_PIN_HOST);
    pinCfg.Type = IsCapture ? AcxPinTypeSource : AcxPinTypeSink;
    pinCfg.Communication = AcxPinCommunicationSink;
    pinCfg.Category = &KSCATEGORY_AUDIO;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attrs, &pinCfg, &pins[0]);
    if (!NT_SUCCESS(status)) {
        AppleBcmHfpRecordDiag(Dev->Manager, IsCapture ? 83 : 93, status);
        return status;
    }

    /* Populate RAW (pre-created by AcxPinCreate) and assign DEFAULT +
     * COMMUNICATIONS signal-processing modes on the host pin. Windows 11
     * AudioEndpointBuilder requires the HFP render endpoint to expose
     * AUDIO_SIGNALPROCESSINGMODE_COMMUNICATIONS or AUDIO_SIGNALPROCESSINGMODE_RAW
     * before unifying it with BthA2dp into a single seamless A2DP+HFP endpoint. */
    {
        ACXDATAFORMATLIST rawList = AcxPinGetRawDataFormatList(pins[0]);
        static const GUID *const kModes[2] = {
            &AUDIO_SIGNALPROCESSINGMODE_DEFAULT,
            &AUDIO_SIGNALPROCESSINGMODE_COMMUNICATIONS,
        };
        ULONG m;

        if (rawList != NULL) {
            status = AppleBcmHfpPopulateFormatList(child, rawList);
            if (!NT_SUCCESS(status)) {
                AppleBcmHfpRecordDiag(Dev->Manager, IsCapture ? 82 : 92,
                                      status);
                return status;
            }
        }

        for (m = 0u; m < RTL_NUMBER_OF(kModes); m++) {
            ACXDATAFORMATLIST modeList = (m == 0u) ? fmtList : NULL;
            if (modeList == NULL) {
                status = AppleBcmHfpCreateFormatList(child, &modeList);
                if (!NT_SUCCESS(status)) {
                    AppleBcmHfpRecordDiag(Dev->Manager, IsCapture ? 82 : 92,
                                          status);
                    return status;
                }
            }
            status = AcxPinAssignModeDataFormatList(pins[0], kModes[m],
                                                    modeList);
            if (!NT_SUCCESS(status)) {
                AppleBcmHfpRecordDiag(Dev->Manager, IsCapture ? 84 : 94,
                                      status);
                return status;
            }
        }
    }

    /* Bridge pin (Pin 1) + dynamic ACXJACK tied to HFP connection status. */
    ACX_PIN_CONFIG_INIT_ID(&pinCfg, APPLE_BCM_HFP_PIN_BRIDGE);
    pinCfg.Type = IsCapture ? AcxPinTypeSink : AcxPinTypeSource;
    pinCfg.Communication = AcxPinCommunicationNone;
    pinCfg.Category = &bridgeCategory;
    if (!RtlEqualMemory(&Dev->Descriptor.ContainerId, &kHfpGuidNull,
                        sizeof(GUID))) {
        pinCfg.Properties = (PACX_PROPERTY_ITEM)kHfpJackProps;
        pinCfg.PropertiesCount = RTL_NUMBER_OF(kHfpJackProps);
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attrs, &pinCfg, &pins[1]);
    if (!NT_SUCCESS(status)) {
        AppleBcmHfpRecordDiag(Dev->Manager, IsCapture ? 85 : 95, status);
        return status;
    }

    ACX_JACK_CALLBACKS_INIT(&jackCbs);
    jackCbs.EvtAcxJackRetrievePresenceState = AppleBcmHfpEvtJackRetrievePresence;
    ACX_JACK_CONFIG_INIT(&jackCfg);
    jackCfg.Callbacks = &jackCbs;
    jackCfg.Flags = AcxJackConfigJackDetection;
    jackCfg.Description.ChannelMapping = SPEAKER_FRONT_CENTER;
    jackCfg.Description.Color = 0u;
    jackCfg.Description.ConnectionType = AcxConnTypeOtherDigital;
    jackCfg.Description.GeoLocation = AcxGeoLocNotApplicable;
    jackCfg.Description.GenLocation = AcxGenLocOther;
    jackCfg.Description.PortConnection = AcxPortConnUnknown;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_BCM_BT_HFP_JACK_CTX);
    attrs.ParentObject = pins[1];
    status = AcxJackCreate(pins[1], &attrs, &jackCfg, &jack);
    if (!NT_SUCCESS(status)) {
        AppleBcmHfpRecordDiag(Dev->Manager, IsCapture ? 86 : 96, status);
        return status;
    }
    jackCtx = AppleBcmHfpGetJackCtx(jack);
    jackCtx->HfpDev = Dev;

    status = AcxPinAddJacks(pins[1], &jack, 1u);
    if (!NT_SUCCESS(status)) {
        AppleBcmHfpRecordDiag(Dev->Manager, IsCapture ? 87 : 97, status);
        return status;
    }

    status = AcxCircuitAddPins(circuit, pins, APPLE_BCM_HFP_PIN_COUNT);
    if (!NT_SUCCESS(status)) {
        AppleBcmHfpRecordDiag(Dev->Manager, IsCapture ? 88 : 98, status);
        return status;
    }

    status = AcxDeviceAddCircuit(child, circuit);
    if (!NT_SUCCESS(status)) {
        AppleBcmHfpRecordDiag(Dev->Manager, IsCapture ? 89 : 99, status);
        return status;
    }

    *OutCircuit = circuit;
    *OutJack = jack;
    return STATUS_SUCCESS;

Fail:
    if (circuitInit != NULL)
        AcxCircuitInitFree(circuitInit);
    return status;
}

static NTSTATUS
AppleBcmHfpEvtChildPrepareHardware(_In_ WDFDEVICE Device,
                                   _In_ WDFCMRESLIST ResourcesRaw,
                                   _In_ WDFCMRESLIST ResourcesTranslated)
{
    APPLE_BCM_BT_HFP_CHILD_CTX *childCtx = AppleBcmHfpGetChildCtx(Device);
    APPLE_BCM_BT_HFP_DEVICE *dev;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (childCtx == NULL || childCtx->HfpDev == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    dev = childCtx->HfpDev;

    /* Expose the headset's real name (e.g. "Khoi's AirPods Pro - Find My Hands-Free")
     * as DEVPKEY_Device_FriendlyName so AudioEndpointBuilder names the endpoints
     * cleanly even when matched by our MEDIA-class INF. */
    {
        WCHAR dispBuf[160];
        ULONG dispChars = AppleBcmHfpBuildDisplayName(
            &dev->FriendlyName, dispBuf, RTL_NUMBER_OF(dispBuf));
        if (dispChars > 0u) {
            WDF_DEVICE_PROPERTY_DATA propData;
            WDF_DEVICE_PROPERTY_DATA_INIT(&propData, &kHfpDevPkeyFriendlyName);
            propData.Lcid = LOCALE_NEUTRAL;
            propData.Flags = PLUGPLAY_PROPERTY_PERSISTENT;
            (VOID)WdfDeviceAssignProperty(
                Device, &propData, DEVPROP_TYPE_STRING,
                (dispChars + 1u) * sizeof(WCHAR), dispBuf);
        }
    }

    if (dev->CaptureCircuit == NULL) {
        status = AppleBcmHfpAddOneCircuit(dev, TRUE, &dev->CaptureCircuit,
                                          &dev->CaptureJack);
        if (!NT_SUCCESS(status))
            return status;
    }

    if (dev->RenderCircuit == NULL) {
        status = AppleBcmHfpAddOneCircuit(dev, FALSE, &dev->RenderCircuit,
                                          &dev->RenderJack);
        if (!NT_SUCCESS(status))
            return status;
    }

    AppleBcmHfpRecordDiag(dev->Manager, 11, STATUS_SUCCESS);
    HFP_LOG(DPFLTR_INFO_LEVEL,
            "slot=%lu EvtChildPrepareHardware added Capture+Render ACX circuits "
            "(connected=%ld)\n",
            dev->SlotIndex, InterlockedCompareExchange(&dev->Connected, 0, 0));
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmHfpEvtChildReleaseHardware(_In_ WDFDEVICE Device,
                                   _In_ WDFCMRESLIST ResourcesTranslated)
{
    APPLE_BCM_BT_HFP_CHILD_CTX *childCtx = AppleBcmHfpGetChildCtx(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (childCtx != NULL && childCtx->HfpDev != NULL) {
        APPLE_BCM_BT_HFP_DEVICE *dev = childCtx->HfpDev;
        dev->CaptureCircuit = NULL;
        dev->CaptureJack = NULL;
        dev->RenderCircuit = NULL;
        dev->RenderJack = NULL;
    }
    return STATUS_SUCCESS;
}

static VOID
AppleBcmHfpEvtChildDestroy(_In_ WDFOBJECT Object)
{
    APPLE_BCM_BT_HFP_CHILD_CTX *childCtx =
        AppleBcmHfpGetChildCtx((WDFDEVICE)Object);

    if (childCtx != NULL && childCtx->HfpDev != NULL) {
        APPLE_BCM_BT_HFP_DEVICE *dev = childCtx->HfpDev;
        childCtx->HfpDev = NULL;
        AppleBcmHfpDevRelease(dev);
    }
}

static NTSTATUS
AppleBcmHfpCreateChildAudioDevice(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev)
{
    DECLARE_CONST_UNICODE_STRING(deviceId, L"APPLEBCM\\BCM4388_HFP_AUDIO");
    DECLARE_CONST_UNICODE_STRING(location, L"Apple BCM4388 Bluetooth HFP Audio");
    WCHAR instBuf[32];
    UNICODE_STRING instanceId;
    UNICODE_STRING descText;
    PWDFDEVICE_INIT pdoInit = NULL;
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCbs;
    ACX_DEVICEINIT_CONFIG acxDevInitCfg;
    ACX_DEVICE_CONFIG acxDevCfg;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_DEVICE_PNP_CAPABILITIES pnpCaps;
    WDFDEVICE child = NULL;
    APPLE_BCM_BT_HFP_CHILD_CTX *childCtx;
    NTSTATUS status;

    pdoInit = WdfPdoInitAllocate(Dev->Manager->ParentDevice);
    if (pdoInit == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    status = WdfPdoInitAssignDeviceID(pdoInit, &deviceId);
    if (!NT_SUCCESS(status))
        goto Fail;
    status = WdfPdoInitAddHardwareID(pdoInit, &deviceId);
    if (!NT_SUCCESS(status))
        goto Fail;

    /* Unique instance ID per arrival generation so re-pairing never collides. */
    {
        WCHAR digits[16];
        ULONG val = Dev->Generation;
        ULONG d = 0u;
        ULONG pos = 0u;

        instBuf[pos++] = L'H';
        instBuf[pos++] = L'F';
        instBuf[pos++] = L'P';
        instBuf[pos++] = (WCHAR)(L'0' + (Dev->SlotIndex % 10u));
        instBuf[pos++] = L'_';
        do {
            digits[d++] = (WCHAR)(L'0' + (val % 10u));
            val /= 10u;
        } while (val != 0u && d < 12u);
        while (d > 0u)
            instBuf[pos++] = digits[--d];
        instBuf[pos] = L'\0';
        RtlInitUnicodeString(&instanceId, instBuf);
    }

    status = WdfPdoInitAssignInstanceID(pdoInit, &instanceId);
    if (!NT_SUCCESS(status))
        goto Fail;

    /* Assign the headset's ContainerId via BusQueryContainerID so Windows groups
     * this MEDIA audio child into the exact same container as BthA2dp & BthHFEnum. */
    if (!RtlEqualMemory(&Dev->Descriptor.ContainerId, &kHfpGuidNull,
                        sizeof(GUID))) {
        UNICODE_STRING containerStr;
        if (NT_SUCCESS(RtlStringFromGUID(&Dev->Descriptor.ContainerId,
                                         &containerStr))) {
            (VOID)WdfPdoInitAssignContainerID(pdoInit, &containerStr);
            RtlFreeUnicodeString(&containerStr);
        }
    }

    if (Dev->FriendlyName.Length > 0u) {
        descText = Dev->FriendlyName;
    } else {
        RtlInitUnicodeString(&descText, L"Bluetooth Hands-Free Audio");
    }
    status = WdfPdoInitAddDeviceText(pdoInit, &descText, &location, 0x0409u);
    if (!NT_SUCCESS(status))
        goto Fail;
    WdfPdoInitSetDefaultLocale(pdoInit, 0x0409u);

    /* ACX requires AcxDeviceAddCircuit() to run inside the child device's
     * EvtDevicePrepareHardware callback, after AcxDeviceAddCircuitDevice(). */
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCbs);
    pnpCbs.EvtDevicePrepareHardware = AppleBcmHfpEvtChildPrepareHardware;
    pnpCbs.EvtDeviceReleaseHardware = AppleBcmHfpEvtChildReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(pdoInit, &pnpCbs);

    ACX_DEVICEINIT_CONFIG_INIT(&acxDevInitCfg);
    acxDevInitCfg.Flags |= AcxDeviceInitConfigRawDevice;
    status = AcxDeviceInitInitialize(pdoInit, &acxDevInitCfg);
    if (!NT_SUCCESS(status))
        goto Fail;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_BCM_BT_HFP_CHILD_CTX);
    attrs.EvtDestroyCallback = AppleBcmHfpEvtChildDestroy;
    status = WdfDeviceCreate(&pdoInit, &attrs, &child);
    if (!NT_SUCCESS(status))
        goto Fail;
    pdoInit = NULL; /* consumed */

    childCtx = AppleBcmHfpGetChildCtx(child);
    AppleBcmHfpDevAddRef(Dev);
    childCtx->HfpDev = Dev;
    Dev->ChildDevice = child;

    WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnpCaps);
    pnpCaps.Removable = WdfTrue;
    pnpCaps.SurpriseRemovalOK = WdfTrue;
    pnpCaps.NoDisplayInUI = WdfFalse;
    WdfDeviceSetPnpCapabilities(child, &pnpCaps);

    ACX_DEVICE_CONFIG_INIT(&acxDevCfg);
    status = AcxDeviceInitialize(child, &acxDevCfg);
    if (!NT_SUCCESS(status))
        goto Fail;

    status = AcxDeviceAddCircuitDevice(Dev->Manager->ParentDevice, child);
    if (!NT_SUCCESS(status)) {
        AppleBcmHfpRecordDiag(Dev->Manager, 10, status);
        goto Fail;
    }

    Dev->ChildAdded = TRUE;
    InterlockedIncrement(&Dev->Manager->DiagChildren);
    AppleBcmHfpRecordDiag(Dev->Manager, 10, STATUS_SUCCESS);
    HFP_LOG(DPFLTR_INFO_LEVEL,
            "slot=%lu added dynamic raw ACX child PDO for '%wZ' (connected=%ld)\n",
            Dev->SlotIndex, &descText,
            InterlockedCompareExchange(&Dev->Connected, 0, 0));
    return STATUS_SUCCESS;

Fail:
    Dev->ChildDevice = NULL;
    Dev->CaptureCircuit = NULL;
    Dev->CaptureJack = NULL;
    Dev->RenderCircuit = NULL;
    Dev->RenderJack = NULL;
    if (pdoInit != NULL)
        WdfDeviceInitFree(pdoInit);
    if (child != NULL)
        WdfObjectDelete(child);
    return status;
}

/* ------------------------------------------------------------------ *
 * Remote WDFIOTARGET query-remove / remove callbacks
 * ------------------------------------------------------------------ */

static VOID
AppleBcmHfpEvtTargetDestroy(_In_ WDFOBJECT Object)
{
    APPLE_BCM_BT_HFP_TARGET_CTX *ctx =
        AppleBcmHfpGetTargetCtx((WDFIOTARGET)Object);

    if (ctx != NULL && ctx->HfpDev != NULL) {
        APPLE_BCM_BT_HFP_DEVICE *dev = ctx->HfpDev;
        ctx->HfpDev = NULL;
        AppleBcmHfpDevRelease(dev);
    }
}

static NTSTATUS
AppleBcmHfpEvtTargetQueryRemove(_In_ WDFIOTARGET IoTarget)
{
    APPLE_BCM_BT_HFP_TARGET_CTX *ctx = AppleBcmHfpGetTargetCtx(IoTarget);

    if (ctx != NULL && ctx->HfpDev != NULL) {
        APPLE_BCM_BT_HFP_DEVICE *dev = ctx->HfpDev;
        InterlockedExchange(&dev->Removing, 1);
        if (dev->ConnRequest != NULL)
            (VOID)WdfRequestCancelSentRequest(dev->ConnRequest);
        if (dev->StreamStatusRequest != NULL)
            (VOID)WdfRequestCancelSentRequest(dev->StreamStatusRequest);
        WdfIoTargetCloseForQueryRemove(IoTarget);
        AppleBcmHfpQueueWork(dev->Manager, HfpWorkOpRemoval, dev->SlotIndex,
                             dev->Generation, NULL);
    }
    return STATUS_SUCCESS;
}

static VOID
AppleBcmHfpEvtTargetRemoveComplete(_In_ WDFIOTARGET IoTarget)
{
    APPLE_BCM_BT_HFP_TARGET_CTX *ctx = AppleBcmHfpGetTargetCtx(IoTarget);

    WdfIoTargetClose(IoTarget);
    if (ctx != NULL && ctx->HfpDev != NULL) {
        APPLE_BCM_BT_HFP_DEVICE *dev = ctx->HfpDev;
        InterlockedExchange(&dev->Removing, 1);
        AppleBcmHfpQueueWork(dev->Manager, HfpWorkOpRemoval, dev->SlotIndex,
                             dev->Generation, NULL);
    }
}

/* ------------------------------------------------------------------ *
 * Per-headset arrival / teardown (runs on PASSIVE_LEVEL PnpWorkItem)
 * ------------------------------------------------------------------ */

static VOID
AppleBcmHfpTeardownDevice(_In_ APPLE_BCM_BT_HFP_DEVICE *Dev)
{
    APPLE_BCM_BT_HFP_MANAGER *mgr;

    if (Dev == NULL)
        return;
    if (InterlockedExchange(&Dev->TornDown, 1) != 0)
        return;
    mgr = Dev->Manager;

    InterlockedExchange(&Dev->Removing, 1);
    InterlockedExchange(&Dev->Connected, 0);
    Dev->InUse = FALSE;

    if (mgr != NULL && Dev->SlotIndex < APPLE_BCM_HFP_MAX_DEVICES &&
        mgr->Devices[Dev->SlotIndex] == Dev) {
        mgr->Devices[Dev->SlotIndex] = NULL;
    }

    WdfSpinLockAcquire(mgr->HfpLock);
    if (mgr->ActiveCapture != NULL && mgr->ActiveCapture->HfpDev == Dev) {
        mgr->ActiveCapture->Running = FALSE;
        mgr->ActiveCapture = NULL;
    }
    if (mgr->ActiveRender != NULL && mgr->ActiveRender->HfpDev == Dev) {
        mgr->ActiveRender->Running = FALSE;
        mgr->ActiveRender = NULL;
    }
    AppleBcmHfpUpdateAudioTimerLocked(mgr);
    WdfSpinLockRelease(mgr->HfpLock);

    /* Close the remote IoTarget FIRST (synchronously cancels and waits for
     * every in-flight sync IOCTL and async ConnRequest/StreamStatusRequest to
     * finish). Then serialize with SlotStreamLocks so any thread woken from
     * AcquireScoChannel / ReleaseScoChannel / BtAudioProperty has exited
     * before we delete IoTarget (which automatically deletes its child
     * requests and memories). */
    {
        WDFIOTARGET oldTarget = Dev->IoTarget;
        WDFWAITLOCK lock = mgr->SlotStreamLocks[Dev->SlotIndex];

        if (oldTarget != NULL)
            WdfIoTargetClose(oldTarget);

        if (lock != NULL)
            WdfWaitLockAcquire(lock, NULL);
        Dev->IoTarget = NULL;
        Dev->ConnRequest = NULL;
        Dev->ConnInMem = NULL;
        Dev->ConnOutMem = NULL;
        Dev->StreamStatusRequest = NULL;
        Dev->StreamStatusInMem = NULL;
        Dev->StreamStatusOutMem = NULL;
        Dev->StreamOpenRefCount = 0;
        if (lock != NULL)
            WdfWaitLockRelease(lock);

        if (Dev->ChildDevice != NULL) {
            if (Dev->ChildAdded) {
                (VOID)AcxDeviceRemoveCircuitDevice(mgr->ParentDevice,
                                                   Dev->ChildDevice);
                Dev->ChildAdded = FALSE;
            }
            Dev->ChildDevice = NULL;
        }
        Dev->CaptureCircuit = NULL;
        Dev->CaptureJack = NULL;
        Dev->RenderCircuit = NULL;
        Dev->RenderJack = NULL;

        if (oldTarget != NULL)
            WdfObjectDelete(oldTarget);
    }

    Dev->ConnPending = 0;
    Dev->StreamStatusPending = 0;
    HFP_LOG(DPFLTR_INFO_LEVEL, "slot=%lu gen=%lu torn down cleanly\n",
            Dev->SlotIndex, Dev->Generation);
    /* Drop the slot table's reference; Dev stays alive until its IoTarget,
     * child PDO, and any open ACXSTREAMs finish destroying. */
    AppleBcmHfpDevRelease(Dev);
}

static VOID
AppleBcmHfpHandleArrival(_In_ APPLE_BCM_BT_HFP_MANAGER *Mgr,
                         _In_ PCUNICODE_STRING SymLink)
{
    APPLE_BCM_BT_HFP_DEVICE *dev = NULL;
    ULONG freeSlot = APPLE_BCM_HFP_MAX_DEVICES;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_TARGET_OPEN_PARAMS openParams;
    APPLE_BCM_BT_HFP_TARGET_CTX *targetCtx;
    BOOL immediate = TRUE;
    BOOL initialConn = FALSE;
    ULONG_PTR returned = 0;
    ULONG i;
    NTSTATUS status;

    if (InterlockedCompareExchange(&Mgr->Stopping, 0, 0) != 0)
        return;

    /* Ignore duplicate arrival notifications for an already-tracked interface. */
    for (i = 0u; i < APPLE_BCM_HFP_MAX_DEVICES; i++) {
        APPLE_BCM_BT_HFP_DEVICE *cur = Mgr->Devices[i];
        if (cur != NULL && cur->InUse &&
            cur->SymbolicLink.Buffer != NULL &&
            RtlEqualUnicodeString(&cur->SymbolicLink, SymLink, TRUE)) {
            return;
        }
        if (cur == NULL && freeSlot == APPLE_BCM_HFP_MAX_DEVICES)
            freeSlot = i;
    }

    if (freeSlot == APPLE_BCM_HFP_MAX_DEVICES) {
        HFP_LOG(DPFLTR_WARNING_LEVEL, "%s",
                "HFP arrival ignored: all device slots in use\n");
        return;
    }

    dev = (APPLE_BCM_BT_HFP_DEVICE *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*dev), APPLE_BCM_HFP_POOL_TAG);
    if (dev == NULL)
        return;

    dev->Manager = Mgr;
    dev->RefCount = 1; /* slot table reference */
    dev->SlotIndex = freeSlot;
    dev->Generation = ++Mgr->NextGeneration;
    dev->InUse = TRUE;
    dev->CodecId = APPLE_BCM_BT_HFP_CODEC_MSBC;
    Mgr->Devices[freeSlot] = dev;

    dev->SymbolicLink.Buffer = (PWSTR)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, (SIZE_T)SymLink->Length + sizeof(WCHAR),
        APPLE_BCM_HFP_POOL_TAG);
    if (dev->SymbolicLink.Buffer == NULL)
        goto Fail;
    RtlCopyMemory(dev->SymbolicLink.Buffer, SymLink->Buffer, SymLink->Length);
    dev->SymbolicLink.Buffer[SymLink->Length / sizeof(WCHAR)] = L'\0';
    dev->SymbolicLink.Length = SymLink->Length;
    dev->SymbolicLink.MaximumLength = (USHORT)(SymLink->Length + sizeof(WCHAR));

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_BCM_BT_HFP_TARGET_CTX);
    attrs.ParentObject = Mgr->ParentDevice;
    attrs.EvtDestroyCallback = AppleBcmHfpEvtTargetDestroy;
    status = WdfIoTargetCreate(Mgr->ParentDevice, &attrs, &dev->IoTarget);
    if (!NT_SUCCESS(status))
        goto Fail;
    targetCtx = AppleBcmHfpGetTargetCtx(dev->IoTarget);
    AppleBcmHfpDevAddRef(dev);
    targetCtx->HfpDev = dev;

    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(
        &openParams, &dev->SymbolicLink,
        GENERIC_READ | GENERIC_WRITE);
    openParams.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
    openParams.EvtIoTargetQueryRemove = AppleBcmHfpEvtTargetQueryRemove;
    openParams.EvtIoTargetRemoveComplete = AppleBcmHfpEvtTargetRemoveComplete;
    status = WdfIoTargetOpen(dev->IoTarget, &openParams);
    if (!NT_SUCCESS(status)) {
        HFP_LOG(DPFLTR_WARNING_LEVEL,
                "slot=%lu WdfIoTargetOpen(%wZ) failed: 0x%x\n",
                dev->SlotIndex, &dev->SymbolicLink, status);
        AppleBcmHfpRecordDiag(Mgr, 3, status);
        goto Fail;
    }

    /* Pre-allocate reusable async requests + non-paged memory buffers. */
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = dev->IoTarget;
    status = WdfRequestCreate(&attrs, dev->IoTarget, &dev->ConnRequest);
    if (!NT_SUCCESS(status))
        goto Fail;
    status = WdfMemoryCreate(&attrs, NonPagedPoolNx, APPLE_BCM_HFP_POOL_TAG,
                             sizeof(BOOL), &dev->ConnInMem, NULL);
    if (!NT_SUCCESS(status))
        goto Fail;
    status = WdfMemoryCreate(&attrs, NonPagedPoolNx, APPLE_BCM_HFP_POOL_TAG,
                             sizeof(BOOL), &dev->ConnOutMem, NULL);
    if (!NT_SUCCESS(status))
        goto Fail;

    status = WdfRequestCreate(&attrs, dev->IoTarget, &dev->StreamStatusRequest);
    if (!NT_SUCCESS(status))
        goto Fail;
    status = WdfMemoryCreate(&attrs, NonPagedPoolNx, APPLE_BCM_HFP_POOL_TAG,
                             sizeof(BOOL), &dev->StreamStatusInMem, NULL);
    if (!NT_SUCCESS(status))
        goto Fail;
    status = WdfMemoryCreate(&attrs, NonPagedPoolNx, APPLE_BCM_HFP_POOL_TAG,
                             sizeof(NTSTATUS), &dev->StreamStatusOutMem, NULL);
    if (!NT_SUCCESS(status))
        goto Fail;

    /* 1. Query HFP descriptor (ContainerId, FriendlyName, Pin categories). */
    status = AppleBcmHfpQueryDescriptor(dev);
    if (!NT_SUCCESS(status)) {
        HFP_LOG(DPFLTR_WARNING_LEVEL,
                "slot=%lu GET_DESCRIPTOR2 failed: 0x%x\n",
                dev->SlotIndex, status);
        AppleBcmHfpRecordDiag(Mgr, 4, status);
        goto Fail;
    }
    AppleBcmHfpRecordDiag(Mgr, 5, STATUS_SUCCESS);

    /* 2. Advertise 16 kHz Wideband Speech (mSBC) capability to bthhfenum. */
    AppleBcmHfpIndicateCapabilities(dev);

    /* 3. Query initial Service Level Connection status immediately. */
    status = AppleBcmHfpSendIoctlSync(
        dev->IoTarget, IOCTL_BTHHFP_DEVICE_GET_CONNECTION_STATUS_UPDATE,
        &immediate, sizeof(immediate), &initialConn, sizeof(initialConn),
        2000u, &returned);
    if (NT_SUCCESS(status) && returned >= sizeof(BOOL)) {
        InterlockedExchange(&dev->Connected, initialConn ? 1 : 0);
        InterlockedExchange(&Mgr->DiagLastConnected, initialConn ? 1 : 0);
    }
    AppleBcmHfpRecordDiag(Mgr, 6, status);

    /* 4. Publish dynamic raw ACX child PDO with Capture + Render circuits. */
    status = AppleBcmHfpCreateChildAudioDevice(dev);
    if (!NT_SUCCESS(status)) {
        HFP_LOG(DPFLTR_ERROR_LEVEL,
                "slot=%lu CreateChildAudioDevice failed: 0x%x\n",
                dev->SlotIndex, status);
        if (InterlockedCompareExchange(&Mgr->DiagStep, 0, 0) < 7)
            AppleBcmHfpRecordDiag(Mgr, 7, status);
        goto Fail;
    }

    /* 5. Arm continuous async connection status monitoring. */
    AppleBcmHfpArmConnStatusAsync(dev);
    return;

Fail:
    AppleBcmHfpTeardownDevice(dev);
}

static VOID
AppleBcmHfpEvtPnpWorkItem(_In_ WDFWORKITEM WorkItem)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT bt =
        AppleBcmBtGetContext(WdfWorkItemGetParentObject(WorkItem));
    APPLE_BCM_BT_HFP_MANAGER *mgr;

    if (bt == NULL || bt->HfpState == NULL)
        return;
    mgr = (APPLE_BCM_BT_HFP_MANAGER *)bt->HfpState;

    for (;;) {
        APPLE_BCM_BT_HFP_WORK_ITEM item;
        BOOLEAN haveItem = FALSE;

        WdfSpinLockAcquire(mgr->WorkLock);
        if (mgr->WorkTail != mgr->WorkHead) {
            item = mgr->WorkQueue[mgr->WorkTail];
            mgr->WorkTail =
                (mgr->WorkTail + 1u) & (APPLE_BCM_HFP_WORK_QUEUE_DEPTH - 1u);
            haveItem = TRUE;
        }
        WdfSpinLockRelease(mgr->WorkLock);

        if (!haveItem)
            break;

        if (InterlockedCompareExchange(&mgr->Stopping, 0, 0) == 0) {
            switch (item.Op) {
            case HfpWorkOpArrival:
                if (item.LinkBuffer != NULL && item.LinkBytes > 0u) {
                    UNICODE_STRING link;
                    link.Buffer = item.LinkBuffer;
                    link.Length = item.LinkBytes;
                    link.MaximumLength = (USHORT)(item.LinkBytes + sizeof(WCHAR));
                    AppleBcmHfpHandleArrival(mgr, &link);
                }
                break;

            case HfpWorkOpRemoval:
                if (item.LinkBuffer != NULL && item.LinkBytes > 0u) {
                    UNICODE_STRING link;
                    ULONG i;
                    link.Buffer = item.LinkBuffer;
                    link.Length = item.LinkBytes;
                    link.MaximumLength = (USHORT)(item.LinkBytes + sizeof(WCHAR));
                    for (i = 0u; i < APPLE_BCM_HFP_MAX_DEVICES; i++) {
                        APPLE_BCM_BT_HFP_DEVICE *cur = mgr->Devices[i];
                        if (cur != NULL && cur->InUse &&
                            cur->SymbolicLink.Buffer != NULL &&
                            RtlEqualUnicodeString(&cur->SymbolicLink,
                                                  &link, TRUE)) {
                            AppleBcmHfpTeardownDevice(cur);
                            break;
                        }
                    }
                } else if (item.SlotIndex < APPLE_BCM_HFP_MAX_DEVICES) {
                    APPLE_BCM_BT_HFP_DEVICE *cur = mgr->Devices[item.SlotIndex];
                    if (cur != NULL && cur->Generation == item.Generation)
                        AppleBcmHfpTeardownDevice(cur);
                }
                break;

            case HfpWorkOpJackChanged:
                if (item.SlotIndex < APPLE_BCM_HFP_MAX_DEVICES) {
                    APPLE_BCM_BT_HFP_DEVICE *dev = mgr->Devices[item.SlotIndex];
                    if (dev != NULL && dev->InUse &&
                        dev->Generation == item.Generation &&
                        InterlockedCompareExchange(&dev->Removing, 0, 0) == 0) {
                        if (dev->CaptureJack != NULL)
                            AcxJackChangeStateNotification(dev->CaptureJack);
                        if (dev->RenderJack != NULL)
                            AcxJackChangeStateNotification(dev->RenderJack);
                        AppleBcmBtHfpAcxPersistDiag(mgr->BtContext);
                    }
                }
                break;

            case HfpWorkOpResume: {
                ULONG i;
                for (i = 0u; i < APPLE_BCM_HFP_MAX_DEVICES; i++) {
                    APPLE_BCM_BT_HFP_DEVICE *dev = mgr->Devices[i];
                    WDFWAITLOCK lock = mgr->SlotStreamLocks[i];
                    BOOLEAN jackChanged = FALSE;
                    if (dev == NULL || !dev->InUse || lock == NULL)
                        continue;

                    WdfWaitLockAcquire(lock, NULL);
                    if (InterlockedCompareExchange(&dev->Removing, 0, 0) == 0 &&
                        dev->IoTarget != NULL &&
                        InterlockedCompareExchange(&dev->ConnPending, 0, 0) == 0) {
                        BOOL immediate = TRUE;
                        BOOL nowConn = FALSE;
                        ULONG_PTR returned = 0;
                        NTSTATUS qst = AppleBcmHfpSendIoctlSync(
                            dev->IoTarget,
                            IOCTL_BTHHFP_DEVICE_GET_CONNECTION_STATUS_UPDATE,
                            &immediate, sizeof(immediate), &nowConn,
                            sizeof(nowConn), 2000u, &returned);
                        if (NT_SUCCESS(qst) && returned >= sizeof(BOOL)) {
                            LONG c = nowConn ? 1 : 0;
                            LONG prev = InterlockedExchange(&dev->Connected, c);
                            InterlockedExchange(&mgr->DiagLastConnected, c);
                            if (prev != c)
                                jackChanged = TRUE;
                        }
                        AppleBcmHfpArmConnStatusAsync(dev);
                    }
                    WdfWaitLockRelease(lock);

                    if (jackChanged &&
                        InterlockedCompareExchange(&dev->Removing, 0, 0) == 0) {
                        if (dev->CaptureJack != NULL)
                            AcxJackChangeStateNotification(dev->CaptureJack);
                        if (dev->RenderJack != NULL)
                            AcxJackChangeStateNotification(dev->RenderJack);
                        AppleBcmBtHfpAcxPersistDiag(mgr->BtContext);
                    }
                }
                break;
            }

            default:
                break;
            }
        }

        if (item.LinkBuffer != NULL)
            ExFreePoolWithTag(item.LinkBuffer, APPLE_BCM_HFP_POOL_TAG);
    }
}

static NTSTATUS
AppleBcmHfpPnpNotifyCallback(_In_ PVOID NotificationStructure,
                             _Inout_opt_ PVOID Context)
{
    PDEVICE_INTERFACE_CHANGE_NOTIFICATION note =
        (PDEVICE_INTERFACE_CHANGE_NOTIFICATION)NotificationStructure;
    APPLE_BCM_BT_HFP_MANAGER *mgr = (APPLE_BCM_BT_HFP_MANAGER *)Context;

    if (note == NULL || mgr == NULL || note->SymbolicLinkName == NULL)
        return STATUS_SUCCESS;
    if (InterlockedCompareExchange(&mgr->Stopping, 0, 0) != 0)
        return STATUS_SUCCESS;

    if (RtlEqualMemory(&note->Event, &kHfpGuidInterfaceArrival, sizeof(GUID))) {
        InterlockedIncrement(&mgr->DiagArrivals);
        InterlockedExchange(&mgr->DiagStep, 2);
        AppleBcmHfpQueueWork(mgr, HfpWorkOpArrival, 0u, 0u,
                             note->SymbolicLinkName);
    } else if (RtlEqualMemory(&note->Event, &kHfpGuidInterfaceRemoval,
                              sizeof(GUID))) {
        AppleBcmHfpQueueWork(mgr, HfpWorkOpRemoval, 0u, 0u,
                             note->SymbolicLinkName);
    }
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ *
 * Public bridge API called from AppleBcmBluetooth.c
 * ------------------------------------------------------------------ */

NTSTATUS
AppleBcmBtHfpAcxDriverInit(_In_ WDFDRIVER Driver)
{
    ACX_DRIVER_CONFIG acxCfg;

    ACX_DRIVER_CONFIG_INIT(&acxCfg);
    return AcxDriverInitialize(Driver, &acxCfg);
}

NTSTATUS
AppleBcmBtHfpAcxDeviceInit(_In_ PWDFDEVICE_INIT DeviceInit)
{
    ACX_DEVICEINIT_CONFIG devInitCfg;

    ACX_DEVICEINIT_CONFIG_INIT(&devInitCfg);
    return AcxDeviceInitInitialize(DeviceInit, &devInitCfg);
}

NTSTATUS
AppleBcmBtHfpAcxDeviceCreate(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    ACX_DEVICE_CONFIG acxDevCfg;
    APPLE_BCM_BT_HFP_MANAGER *mgr;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_WORKITEM_CONFIG workCfg;
    WDF_TIMER_CONFIG timerCfg;
    LARGE_INTEGER freq;
    NTSTATUS status;

    if (Context == NULL || Context->Device == NULL)
        return STATUS_INVALID_PARAMETER;

    ACX_DEVICE_CONFIG_INIT(&acxDevCfg);
    status = AcxDeviceInitialize(Context->Device, &acxDevCfg);
    if (!NT_SUCCESS(status))
        return status;

    mgr = (APPLE_BCM_BT_HFP_MANAGER *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*mgr), APPLE_BCM_HFP_POOL_TAG);
    if (mgr == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    mgr->BtContext = Context;
    mgr->ParentDevice = Context->Device;
    (VOID)KeQueryPerformanceCounter(&freq);
    mgr->QpcFrequency = (ULONGLONG)freq.QuadPart;
    AppleBcmBtHfpPipelineReset(&mgr->Pipeline,
                               APPLE_BCM_BT_SCO_AIR_MODE_TRANSPARENT, 60u, 60u);

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Context->Device;
    status = WdfSpinLockCreate(&attrs, &mgr->HfpLock);
    if (!NT_SUCCESS(status))
        goto Fail;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Context->Device;
    status = WdfSpinLockCreate(&attrs, &mgr->WorkLock);
    if (!NT_SUCCESS(status))
        goto Fail;

    {
        ULONG i;
        for (i = 0u; i < APPLE_BCM_HFP_MAX_DEVICES; i++) {
            WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
            attrs.ParentObject = Context->Device;
            status = WdfWaitLockCreate(&attrs, &mgr->SlotStreamLocks[i]);
            if (!NT_SUCCESS(status))
                goto Fail;
        }
    }

    WDF_WORKITEM_CONFIG_INIT(&workCfg, AppleBcmHfpEvtPnpWorkItem);
    workCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Context->Device;
    status = WdfWorkItemCreate(&workCfg, &attrs, &mgr->PnpWorkItem);
    if (!NT_SUCCESS(status))
        goto Fail;

    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerCfg, AppleBcmHfpEvtAudioTimer,
                                   APPLE_BCM_HFP_TIMER_PERIOD_MS);
    timerCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Context->Device;
    attrs.ExecutionLevel = WdfExecutionLevelDispatch;
    status = WdfTimerCreate(&timerCfg, &attrs, &mgr->AudioTimer);
    if (!NT_SUCCESS(status))
        goto Fail;

    Context->HfpState = mgr;
    return STATUS_SUCCESS;

Fail:
    ExFreePoolWithTag(mgr, APPLE_BCM_HFP_POOL_TAG);
    return status;
}

VOID
AppleBcmBtHfpAcxStart(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    APPLE_BCM_BT_HFP_MANAGER *mgr;
    PDRIVER_OBJECT driverObject;
    NTSTATUS status;

    if (Context == NULL || Context->HfpState == NULL || !Context->PhysicalDevice)
        return;
    mgr = (APPLE_BCM_BT_HFP_MANAGER *)Context->HfpState;

    InterlockedExchange(&mgr->Stopping, 0);
    if (mgr->PnpNotifyEntry != NULL) {
        /* Resuming from S4/D3: serialize connection-status refresh and async
         * re-arm onto PnpWorkItem (and under SlotStreamLocks[i]) so it cannot
         * race with concurrent headset teardown or IoTarget deletion. */
        AppleBcmHfpQueueWork(mgr, HfpWorkOpResume, 0u, 0u, NULL);
        return;
    }

    driverObject = WdfDriverWdmGetDriverObject(WdfGetDriver());
    if (driverObject == NULL)
        return;

    status = IoRegisterPlugPlayNotification(
        EventCategoryDeviceInterfaceChange,
        PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
        (PVOID)&GUID_DEVINTERFACE_BLUETOOTH_HFP_SCO_HCIBYPASS,
        driverObject,
        AppleBcmHfpPnpNotifyCallback,
        mgr,
        &mgr->PnpNotifyEntry);
    if (NT_SUCCESS(status)) {
        AppleBcmHfpRecordDiag(mgr, 1, STATUS_SUCCESS);
        HFP_LOG(DPFLTR_INFO_LEVEL, "%s",
                "registered GUID_DEVINTERFACE_BLUETOOTH_HFP_SCO_HCIBYPASS "
                "notification (mSBC 16kHz + CVSD 8kHz ready)\n");
    } else {
        mgr->PnpNotifyEntry = NULL;
        AppleBcmHfpRecordDiag(mgr, 1, status);
        HFP_LOG(DPFLTR_WARNING_LEVEL,
                "IoRegisterPlugPlayNotification failed: 0x%x\n", status);
    }
}

VOID
AppleBcmBtHfpAcxPersistDiag(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    APPLE_BCM_BT_HFP_MANAGER *mgr;
    WDFKEY key;
    ULONG scoRx = 0u, scoTx = 0u, msbcDec = 0u, msbcCrc = 0u, airMode = 0u;
    ULONG scoActive = 0u, hostPcm = 0u, linkRate = 0u;
    DECLARE_CONST_UNICODE_STRING(nStep, L"HfpDiagStep");
    DECLARE_CONST_UNICODE_STRING(nStatus, L"HfpDiagStatus");
    DECLARE_CONST_UNICODE_STRING(nArrivals, L"HfpDiagArrivals");
    DECLARE_CONST_UNICODE_STRING(nChildren, L"HfpDiagChildren");
    DECLARE_CONST_UNICODE_STRING(nConnected, L"HfpDiagConnected");
    DECLARE_CONST_UNICODE_STRING(nScoOpens, L"HfpDiagScoOpens");
    DECLARE_CONST_UNICODE_STRING(nScoOpenSt, L"HfpDiagScoOpenStatus");
    DECLARE_CONST_UNICODE_STRING(nScoActive, L"HfpDiagScoActive");
    DECLARE_CONST_UNICODE_STRING(nAirMode, L"HfpDiagAirMode");
    DECLARE_CONST_UNICODE_STRING(nHostPcm, L"HfpDiagHostPcm");
    DECLARE_CONST_UNICODE_STRING(nLinkRate, L"HfpDiagLinkRateHz");
    DECLARE_CONST_UNICODE_STRING(nScoRx, L"HfpDiagScoRx");
    DECLARE_CONST_UNICODE_STRING(nScoTx, L"HfpDiagScoTx");
    DECLARE_CONST_UNICODE_STRING(nMsbcDec, L"HfpDiagMsbcDec");
    DECLARE_CONST_UNICODE_STRING(nMsbcCrc, L"HfpDiagMsbcCrc");
    DECLARE_CONST_UNICODE_STRING(nCapFrames, L"HfpDiagCapFrames");
    DECLARE_CONST_UNICODE_STRING(nRenFrames, L"HfpDiagRenFrames");
    DECLARE_CONST_UNICODE_STRING(nJackCid, L"HfpDiagJackCidHits");
    DECLARE_CONST_UNICODE_STRING(nBtAudio, L"HfpDiagBtAudioHits");
    DECLARE_CONST_UNICODE_STRING(nCodecId, L"HfpDiagCodecId");
    DECLARE_CONST_UNICODE_STRING(nScoTxErr, L"HfpDiagScoTxErr");
    DECLARE_CONST_UNICODE_STRING(nScoTxRing, L"HfpDiagScoTxRing");
    DECLARE_CONST_UNICODE_STRING(nScoRxRing, L"HfpDiagScoRxRing");
    DECLARE_CONST_UNICODE_STRING(n043dCnt, L"HfpDiag043dCount");
    DECLARE_CONST_UNICODE_STRING(nLast043d, L"HfpDiagLast043d");
    DECLARE_CONST_UNICODE_STRING(n2cCnt, L"HfpDiag2cCount");
    DECLARE_CONST_UNICODE_STRING(nLast2c, L"HfpDiagLast2c");
    DECLARE_CONST_UNICODE_STRING(nScoDiscCnt, L"HfpDiagScoDiscCount");
    DECLARE_CONST_UNICODE_STRING(nScoDiscHdl, L"HfpDiagScoDiscHandle");
    DECLARE_CONST_UNICODE_STRING(nScoDiscRsn, L"HfpDiagScoDiscReason");
    DECLARE_CONST_UNICODE_STRING(nAnyDiscCnt, L"HfpDiagAnyDiscCount");
    DECLARE_CONST_UNICODE_STRING(nAnyDiscHdl, L"HfpDiagAnyDiscHandle");
    DECLARE_CONST_UNICODE_STRING(nAnyDiscRsn, L"HfpDiagAnyDiscReason");
    DECLARE_CONST_UNICODE_STRING(nHostDiscCnt, L"HfpDiagHostDiscCount");
    DECLARE_CONST_UNICODE_STRING(nHostDiscHdl, L"HfpDiagHostDiscHandle");
    DECLARE_CONST_UNICODE_STRING(nHostDiscRsn, L"HfpDiagHostDiscReason");
    DECLARE_CONST_UNICODE_STRING(nVendCnt, L"HfpDiagVendorEvtCount");
    DECLARE_CONST_UNICODE_STRING(nLastVend, L"HfpDiagLastVendorEvt");
    DECLARE_CONST_UNICODE_STRING(nNocpCnt, L"HfpDiagNocpCount");
    DECLARE_CONST_UNICODE_STRING(nLastNocp, L"HfpDiagLastNocp");
    DECLARE_CONST_UNICODE_STRING(nScoRxLen, L"HfpDiagScoRxLen");
    DECLARE_CONST_UNICODE_STRING(nScoRxSmp, L"HfpDiagScoRxSample");
    DECLARE_CONST_UNICODE_STRING(nStrmStCnt, L"HfpDiagStreamStCount");
    DECLARE_CONST_UNICODE_STRING(nStrmStIo, L"HfpDiagStreamStIoSt");
    DECLARE_CONST_UNICODE_STRING(nLastStrmSt, L"HfpDiagLastStreamSt");
    UCHAR snap043d[64];
    ULONG len043d = 0u;
    UCHAR snap2c[24];
    ULONG len2c = 0u;
    UCHAR snapVend[32];
    ULONG lenVend = 0u;
    UCHAR snapNocp[16];
    ULONG lenNocp = 0u;
    UCHAR snapRx[20];
    ULONG lenRx = 0u;

    if (Context == NULL || Context->Device == NULL || Context->HfpState == NULL)
        return;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    mgr = (APPLE_BCM_BT_HFP_MANAGER *)Context->HfpState;

    WdfSpinLockAcquire(mgr->HfpLock);
    scoActive = mgr->ScoLink.Active;
    airMode = mgr->Pipeline.AirMode;
    hostPcm = mgr->Pipeline.HostPcm;
    linkRate = mgr->Pipeline.LinkRateHz;
    scoRx = mgr->Pipeline.ScoRxPackets;
    scoTx = mgr->Pipeline.ScoTxPackets;
    msbcDec = mgr->Pipeline.Decoder.FramesDecoded;
    msbcCrc = mgr->Pipeline.Decoder.CrcErrors;
    WdfSpinLockRelease(mgr->HfpLock);

    if (Context->InterruptLock != NULL) {
        WdfSpinLockAcquire(Context->InterruptLock);
        len043d = Context->ScoLast043dLen;
        if (len043d > sizeof(snap043d))
            len043d = sizeof(snap043d);
        if (len043d > 0u)
            RtlCopyMemory(snap043d, Context->ScoLast043d, len043d);
        len2c = Context->ScoLast2cLen;
        if (len2c > sizeof(snap2c))
            len2c = sizeof(snap2c);
        if (len2c > 0u)
            RtlCopyMemory(snap2c, Context->ScoLast2c, len2c);
        lenVend = Context->LastVendorEvtLen;
        if (lenVend > sizeof(snapVend))
            lenVend = sizeof(snapVend);
        if (lenVend > 0u)
            RtlCopyMemory(snapVend, Context->LastVendorEvt, lenVend);
        lenNocp = Context->LastNocpLen;
        if (lenNocp > sizeof(snapNocp))
            lenNocp = sizeof(snapNocp);
        if (lenNocp > 0u)
            RtlCopyMemory(snapNocp, Context->LastNocp, lenNocp);
        lenRx = Context->ScoLastRxSampleLen;
        if (lenRx > sizeof(snapRx))
            lenRx = sizeof(snapRx);
        if (lenRx > 0u)
            RtlCopyMemory(snapRx, Context->ScoLastRxSample, lenRx);
        WdfSpinLockRelease(Context->InterruptLock);
    }

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Context->Device,
                                             PLUGPLAY_REGKEY_DRIVER,
                                             KEY_SET_VALUE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;

    (VOID)WdfRegistryAssignULong(
        key, &nStep, (ULONG)InterlockedCompareExchange(&mgr->DiagStep, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nStatus,
        (ULONG)InterlockedCompareExchange(&mgr->DiagStatus, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nArrivals,
        (ULONG)InterlockedCompareExchange(&mgr->DiagArrivals, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nChildren,
        (ULONG)InterlockedCompareExchange(&mgr->DiagChildren, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nConnected,
        (ULONG)InterlockedCompareExchange(&mgr->DiagLastConnected, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nScoOpens,
        (ULONG)InterlockedCompareExchange(&mgr->DiagScoOpens, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nScoOpenSt,
        (ULONG)InterlockedCompareExchange(&mgr->DiagScoOpenStatus, 0, 0));
    (VOID)WdfRegistryAssignULong(key, &nScoActive, scoActive);
    (VOID)WdfRegistryAssignULong(key, &nAirMode, airMode);
    (VOID)WdfRegistryAssignULong(key, &nHostPcm, hostPcm);
    (VOID)WdfRegistryAssignULong(key, &nLinkRate, linkRate);
    (VOID)WdfRegistryAssignULong(key, &nScoRx, scoRx);
    (VOID)WdfRegistryAssignULong(key, &nScoTx, scoTx);
    (VOID)WdfRegistryAssignULong(key, &nMsbcDec, msbcDec);
    (VOID)WdfRegistryAssignULong(key, &nMsbcCrc, msbcCrc);
    (VOID)WdfRegistryAssignULong(
        key, &nCapFrames,
        (ULONG)InterlockedCompareExchange(&mgr->DiagTotalCapFrames, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nRenFrames,
        (ULONG)InterlockedCompareExchange(&mgr->DiagTotalRenFrames, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nJackCid,
        (ULONG)InterlockedCompareExchange(&mgr->DiagJackCidHits, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nBtAudio,
        (ULONG)InterlockedCompareExchange(&mgr->DiagBtAudioHits, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nCodecId,
        (ULONG)InterlockedCompareExchange(&mgr->DiagLastCodecId, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nScoTxErr,
        (ULONG)InterlockedCompareExchange(&Context->ScoOutboundErrors, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nScoTxRing, AppleBcmBtQueryScoTxRingState(Context));
    (VOID)WdfRegistryAssignULong(
        key, &nScoRxRing, AppleBcmBtQueryScoRxRingState(Context));
    (VOID)WdfRegistryAssignULong(
        key, &n043dCnt,
        (ULONG)InterlockedCompareExchange(&Context->Sco043dCount, 0, 0));
    if (len043d > 0u)
        (VOID)WdfRegistryAssignValue(key, &nLast043d, REG_BINARY, len043d, snap043d);
    (VOID)WdfRegistryAssignULong(
        key, &n2cCnt,
        (ULONG)InterlockedCompareExchange(&Context->Sco2cCount, 0, 0));
    if (len2c > 0u)
        (VOID)WdfRegistryAssignValue(key, &nLast2c, REG_BINARY, len2c, snap2c);
    (VOID)WdfRegistryAssignULong(
        key, &nScoDiscCnt,
        (ULONG)InterlockedCompareExchange(&Context->ScoDiscCount, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nScoDiscHdl,
        (ULONG)InterlockedCompareExchange(&Context->ScoLastDiscHandle, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nScoDiscRsn,
        (ULONG)InterlockedCompareExchange(&Context->ScoLastDiscReason, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nAnyDiscCnt,
        (ULONG)InterlockedCompareExchange(&Context->AnyDiscCount, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nAnyDiscHdl,
        (ULONG)InterlockedCompareExchange(&Context->AnyLastDiscHandle, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nAnyDiscRsn,
        (ULONG)InterlockedCompareExchange(&Context->AnyLastDiscReason, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nHostDiscCnt,
        (ULONG)InterlockedCompareExchange(&Context->HostDiscCount, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nHostDiscHdl,
        (ULONG)InterlockedCompareExchange(&Context->HostLastDiscHandle, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nHostDiscRsn,
        (ULONG)InterlockedCompareExchange(&Context->HostLastDiscReason, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nVendCnt,
        (ULONG)InterlockedCompareExchange(&Context->VendorEvtCount, 0, 0));
    if (lenVend > 0u)
        (VOID)WdfRegistryAssignValue(key, &nLastVend, REG_BINARY, lenVend, snapVend);
    (VOID)WdfRegistryAssignULong(
        key, &nNocpCnt,
        (ULONG)InterlockedCompareExchange(&Context->NocpCount, 0, 0));
    if (lenNocp > 0u)
        (VOID)WdfRegistryAssignValue(key, &nLastNocp, REG_BINARY, lenNocp, snapNocp);
    (VOID)WdfRegistryAssignULong(
        key, &nScoRxLen,
        (ULONG)InterlockedCompareExchange(&Context->ScoLastRxLen, 0, 0));
    if (lenRx > 0u)
        (VOID)WdfRegistryAssignValue(key, &nScoRxSmp, REG_BINARY, lenRx, snapRx);
    (VOID)WdfRegistryAssignULong(
        key, &nStrmStCnt,
        (ULONG)InterlockedCompareExchange(&mgr->DiagStreamStCount, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nStrmStIo,
        (ULONG)InterlockedCompareExchange(&mgr->DiagStreamStIoSt, 0, 0));
    (VOID)WdfRegistryAssignULong(
        key, &nLastStrmSt,
        (ULONG)InterlockedCompareExchange(&mgr->DiagLastStreamSt, 0, 0));
    WdfRegistryClose(key);
}

VOID
AppleBcmBtHfpAcxSuspend(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    APPLE_BCM_BT_HFP_MANAGER *mgr;

    if (Context == NULL || Context->HfpState == NULL)
        return;
    mgr = (APPLE_BCM_BT_HFP_MANAGER *)Context->HfpState;

    /* Synchronize with AppleBcmHfpUpdateAudioTimerLocked() under HfpLock after
     * setting Stopping = 1 so no concurrent stream callback can start AudioTimer
     * after WdfTimerStop(TRUE) returns. */
    WdfSpinLockAcquire(mgr->HfpLock);
    if (mgr->ActiveCapture != NULL)
        mgr->ActiveCapture->Running = FALSE;
    if (mgr->ActiveRender != NULL)
        mgr->ActiveRender->Running = FALSE;
    InterlockedExchange(&mgr->TimerRunning, 0);
    WdfSpinLockRelease(mgr->HfpLock);

    if (mgr->AudioTimer != NULL)
        (VOID)WdfTimerStop(mgr->AudioTimer, TRUE);

    /* Clear active SCO link state on both manager and transport contexts
     * without tearing down HFP child audio PDOs across D3/S4 transitions. */
    WdfSpinLockAcquire(mgr->HfpLock);
    RtlZeroMemory(&mgr->ScoLink, sizeof(mgr->ScoLink));
    mgr->LastScoRxQpc = 0ull;
    mgr->LastScoTxQpc = 0ull;
    WdfSpinLockRelease(mgr->HfpLock);
    AppleBcmBtClearScoLink(Context);
}

VOID
AppleBcmBtHfpAcxStop(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    APPLE_BCM_BT_HFP_MANAGER *mgr;
    ULONG i;

    if (Context == NULL || Context->HfpState == NULL)
        return;
    mgr = (APPLE_BCM_BT_HFP_MANAGER *)Context->HfpState;

    InterlockedExchange(&mgr->Stopping, 1);

    if (mgr->PnpNotifyEntry != NULL) {
        (VOID)IoUnregisterPlugPlayNotificationEx(mgr->PnpNotifyEntry);
        mgr->PnpNotifyEntry = NULL;
    }

    /* Synchronize with AppleBcmHfpUpdateAudioTimerLocked() under HfpLock after
     * setting Stopping = 1 so no concurrent stream callback can start AudioTimer
     * after WdfTimerStop(TRUE) returns. */
    WdfSpinLockAcquire(mgr->HfpLock);
    if (mgr->ActiveCapture != NULL)
        mgr->ActiveCapture->Running = FALSE;
    if (mgr->ActiveRender != NULL)
        mgr->ActiveRender->Running = FALSE;
    InterlockedExchange(&mgr->TimerRunning, 0);
    WdfSpinLockRelease(mgr->HfpLock);

    if (mgr->AudioTimer != NULL)
        (VOID)WdfTimerStop(mgr->AudioTimer, TRUE);

    if (mgr->PnpWorkItem != NULL)
        WdfWorkItemFlush(mgr->PnpWorkItem);

    /* Free any unconsumed queued work items. */
    WdfSpinLockAcquire(mgr->WorkLock);
    while (mgr->WorkTail != mgr->WorkHead) {
        PWSTR buf = mgr->WorkQueue[mgr->WorkTail].LinkBuffer;
        mgr->WorkQueue[mgr->WorkTail].LinkBuffer = NULL;
        mgr->WorkTail =
            (mgr->WorkTail + 1u) & (APPLE_BCM_HFP_WORK_QUEUE_DEPTH - 1u);
        if (buf != NULL)
            ExFreePoolWithTag(buf, APPLE_BCM_HFP_POOL_TAG);
    }
    WdfSpinLockRelease(mgr->WorkLock);

    WdfSpinLockAcquire(mgr->HfpLock);
    RtlZeroMemory(&mgr->ScoLink, sizeof(mgr->ScoLink));
    mgr->LastScoRxQpc = 0ull;
    mgr->LastScoTxQpc = 0ull;
    WdfSpinLockRelease(mgr->HfpLock);
    AppleBcmBtClearScoLink(Context);

    for (i = 0u; i < APPLE_BCM_HFP_MAX_DEVICES; i++) {
        if (mgr->Devices[i] != NULL)
            AppleBcmHfpTeardownDevice(mgr->Devices[i]);
    }
}

VOID
AppleBcmBtHfpAcxCleanup(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    APPLE_BCM_BT_HFP_MANAGER *mgr;

    if (Context == NULL || Context->HfpState == NULL)
        return;

    AppleBcmBtHfpAcxStop(Context);
    mgr = (APPLE_BCM_BT_HFP_MANAGER *)Context->HfpState;
    Context->HfpState = NULL;
    ExFreePoolWithTag(mgr, APPLE_BCM_HFP_POOL_TAG);
}

VOID
AppleBcmBtHfpAcxOnScoLinkEvent(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                               _In_ const APPLE_BCM_BT_SCO_LINK_STATE *Link,
                               _In_ int EventKind)
{
    APPLE_BCM_BT_HFP_MANAGER *mgr;

    if (Context == NULL || Context->HfpState == NULL || Link == NULL)
        return;
    mgr = (APPLE_BCM_BT_HFP_MANAGER *)Context->HfpState;

    WdfSpinLockAcquire(mgr->HfpLock);
    if (EventKind > 0 && Link->Active) {
        mgr->ScoLink = *Link;
        AppleBcmBtHfpPipelineResetEx(&mgr->Pipeline, Link->AirMode,
                                     Link->HostPcm, Link->LinkRateHz,
                                     Link->TxPacketLen, Link->RxPacketLen);
        mgr->LastScoRxQpc = 0ull;
        mgr->LastScoTxQpc = 0ull;
        mgr->FallbackTxStreak = 0u;
        HFP_LOG(DPFLTR_INFO_LEVEL,
                "SCO link OPEN handle=0x%04x airMode=0x%02x hostPcm=%u rate=%lu "
                "txLen=%u rxLen=%u\n",
                (ULONG)Link->Handle, (ULONG)Link->AirMode, (ULONG)Link->HostPcm,
                (ULONG)Link->LinkRateHz,
                (ULONG)Link->TxPacketLen, (ULONG)Link->RxPacketLen);
    } else if (EventKind < 0) {
        HFP_LOG(DPFLTR_INFO_LEVEL,
                "SCO link CLOSED (rx=%lu bad=%lu tx=%lu msbcDec=%lu crcErr=%lu plc=%lu)\n",
                (ULONG)mgr->Pipeline.ScoRxPackets,
                (ULONG)mgr->Pipeline.ScoRxBadPackets,
                (ULONG)mgr->Pipeline.ScoTxPackets,
                (ULONG)mgr->Pipeline.Decoder.FramesDecoded,
                (ULONG)mgr->Pipeline.Decoder.CrcErrors,
                (ULONG)mgr->Pipeline.Decoder.PlcFrames);
        RtlZeroMemory(&mgr->ScoLink, sizeof(mgr->ScoLink));
        mgr->LastScoRxQpc = 0ull;
        mgr->LastScoTxQpc = 0ull;
        mgr->FallbackTxStreak = 0u;
    }
    WdfSpinLockRelease(mgr->HfpLock);
}

VOID
AppleBcmBtHfpAcxOnScoRx(_In_ PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                        _In_reads_bytes_(Length) const UCHAR *Packet,
                        _In_ ULONG Length)
{
    APPLE_BCM_BT_HFP_MANAGER *mgr;
    uint16_t handle = 0u;
    uint8_t psf = 0u;
    const uint8_t *payload = NULL;
    uint8_t payloadLen = 0u;
    ULONGLONG nowQpc;
    BOOLEAN sendReplyTx = FALSE;

    if (Context == NULL || Context->HfpState == NULL || Packet == NULL)
        return;
    mgr = (APPLE_BCM_BT_HFP_MANAGER *)Context->HfpState;
    if (InterlockedCompareExchange(&mgr->Stopping, 0, 0) != 0)
        return;

    if (!AppleBcmBtScoParsePacket(Packet, Length, &handle, &psf, &payload,
                                  &payloadLen))
        return;

    nowQpc = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;

    WdfSpinLockAcquire(mgr->HfpLock);
    /* Only accept SCO_D2H frames for an active link opened via HCI 0x2C.
     * Never resurrect ScoLink.Active from a stray/post-disconnect packet,
     * which would pin a dead handle and flood SCO_H2D indefinitely. */
    if (mgr->ScoLink.Active && handle == mgr->ScoLink.Handle) {
        if (mgr->ScoLink.HostPcm && payloadLen >= 2u && (payloadLen & 1u) == 0u &&
            payloadLen != mgr->ScoLink.TxPacketLen) {
            mgr->ScoLink.RxPacketLen = payloadLen;
            mgr->ScoLink.TxPacketLen = payloadLen;
            mgr->Pipeline.RxPacketLen = payloadLen;
            mgr->Pipeline.TxPacketLen = payloadLen;
        }
        (void)AppleBcmBtHfpPipelineOnScoRx(&mgr->Pipeline, psf, payload,
                                           payloadLen);
        mgr->LastScoRxQpc = nowQpc;
        mgr->FallbackTxStreak = 0u;
        sendReplyTx = TRUE;
    }
    WdfSpinLockRelease(mgr->HfpLock);

    /* Pace 1 TX SCO packet per inbound RX SCO packet (locks host TX clock to
     * the controller's hardware eSCO anchor point with zero drift). */
    if (sendReplyTx)
        AppleBcmHfpBuildAndSendScoTx(mgr, nowQpc);
}
