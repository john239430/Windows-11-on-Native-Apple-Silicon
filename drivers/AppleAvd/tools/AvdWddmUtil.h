/* SPDX-License-Identifier: MIT */
/*
 * AvdWddmUtil.h - Best-effort, non-fatal WDDM video engine utilization
 * bracket helper for AppleAgxWddm (Task Manager Video Decode Node 1 %).
 *
 * Dynamically loads gdi32.dll D3DKMT entry points so avd-test.exe requires no
 * WDK import libraries and degrades silently if WDDM or Node 1 is unavailable.
 *
 * Maps a single 64 KiB resident dummy GPU allocation so D3DKMTSubmitCommand
 * passes a valid non-zero GPU VA + CommandLength=16 (preventing dxgkrnl VidSch
 * from short-circuiting CommandLength==0 packets as sync-only no-ops).
 */
#ifndef AVD_WDDM_UTIL_H_
#define AVD_WDDM_UTIL_H_

#include <windows.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__cplusplus)
#define AVD_WDDM_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define AVD_WDDM_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

/* ---------------- AppleAgxWddm Video DMA, Alloc & Escape Wire ABI --------- */

#define AGXW_ADAPTER_IDENTITY_MAGIC 0x57584741u /* 'AGXW' */

#define AGXW_ALLOC_PRIVATE_VERSION  1u
#define AGXW_ALLOC_WRITEBACK        (1u << 0)
#define AGXW_WDDM_PAGE_SIZE         UINT64_C(4096)
#define AGXW_DUMMY_ALLOC_BYTES      UINT64_C(0x10000) /* 64 KiB (Use64KBPages) */
#define AGXW_DUMMY_ALLOC_ALIGN_LOG2 16u
#define AGXW_DUMMY_CMD_LEN          16u

struct agxw_alloc_private_blob {
    uint32_t version;     /* AGXW_ALLOC_PRIVATE_VERSION (1) */
    uint32_t struct_size; /* 32 */
    uint64_t size;        /* AGXW_DUMMY_ALLOC_BYTES (0x10000) */
    uint32_t flags;       /* AGXW_ALLOC_WRITEBACK (1) */
    uint32_t align_log2;  /* 16 (64 KiB) */
    uint64_t reserved;    /* 0 */
}; /* 32 bytes */

AVD_WDDM_STATIC_ASSERT(sizeof(struct agxw_alloc_private_blob) == 32u,
                       "agxw_alloc_private_blob size");
AVD_WDDM_STATIC_ASSERT(offsetof(struct agxw_alloc_private_blob, size) == 8u,
                       "agxw_alloc_private_blob.size offset");
AVD_WDDM_STATIC_ASSERT(offsetof(struct agxw_alloc_private_blob, flags) == 16u,
                       "agxw_alloc_private_blob.flags offset");
AVD_WDDM_STATIC_ASSERT(offsetof(struct agxw_alloc_private_blob, align_log2) == 20u,
                       "agxw_alloc_private_blob.align_log2 offset");
AVD_WDDM_STATIC_ASSERT(offsetof(struct agxw_alloc_private_blob, reserved) == 24u,
                       "agxw_alloc_private_blob.reserved offset");

#define AGXW_VIDEO_DMA_MAGIC        0x56444D41u /* 'AMDV' */
#define AGXW_VIDEO_DMA_VERSION      1u
#define AGXW_VIDEO_DMA_OP_BEGIN     1u

struct agxw_video_dma_private {
    uint32_t magic;
    uint32_t version;
    uint32_t op;
    uint32_t timeout_ms; /* e.g. 1500 */
    uint64_t tag;
}; /* 24 bytes */

AVD_WDDM_STATIC_ASSERT(sizeof(struct agxw_video_dma_private) == 24u,
                       "agxw_video_dma_private size");
AVD_WDDM_STATIC_ASSERT(offsetof(struct agxw_video_dma_private, tag) == 16u,
                       "agxw_video_dma_private.tag offset");

#define AGXW_ESCAPE_MAGIC           0x45584741u /* 'AGXE' */
#define AGXW_ESCAPE_VERSION         1u
#define AGXW_ESC_VIDEO_COMPLETE     7u

struct agxw_video_complete_escape {
    uint32_t magic;        /* AGXW_ESCAPE_MAGIC */
    uint32_t version;      /* AGXW_ESCAPE_VERSION */
    uint32_t op;           /* AGXW_ESC_VIDEO_COMPLETE (7) */
    uint32_t payload_size; /* 16 */
    int32_t  status;       /* 0 */
    uint32_t reserved;     /* 0 */
    uint32_t node_ordinal; /* 1 (Video Decode) */
    uint32_t flags;        /* 0 */
    uint64_t tag;          /* matches dma private tag */
}; /* 40 bytes */

AVD_WDDM_STATIC_ASSERT(sizeof(struct agxw_video_complete_escape) == 40u,
                       "agxw_video_complete_escape size");
AVD_WDDM_STATIC_ASSERT(offsetof(struct agxw_video_complete_escape, node_ordinal) == 24u,
                       "agxw_video_complete_escape.node_ordinal offset");
AVD_WDDM_STATIC_ASSERT(offsetof(struct agxw_video_complete_escape, tag) == 32u,
                       "agxw_video_complete_escape.tag offset");

struct agxw_adapter_identity_probe {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    uint32_t chip_id;
    uint32_t gpu_generation;
    uint32_t gpu_variant;
    uint32_t gpu_revision;
    uint32_t contract_version;
    uint64_t features;
    uint32_t params_blob_size;
    uint32_t submit_private_max_version;
}; /* 48 bytes */

AVD_WDDM_STATIC_ASSERT(sizeof(struct agxw_adapter_identity_probe) == 48u,
                       "agxw_adapter_identity_probe size");

/* ---------------- Minimal ARM64/x64 D3DKMT Structs (SDK 26100) ------------ */

typedef uint32_t AVD_D3DKMT_HANDLE;
typedef int32_t  AVD_NTSTATUS;

typedef struct _AVD_D3DKMT_ADAPTERINFO {
    AVD_D3DKMT_HANDLE hAdapter;
    LUID              AdapterLuid;
    UINT              NumOfSources;
    BOOL              bPrecisePresentRegionsPreferred;
} AVD_D3DKMT_ADAPTERINFO;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_ADAPTERINFO) == 20u, "D3DKMT_ADAPTERINFO size");

typedef struct _AVD_D3DKMT_ENUMADAPTERS2 {
    ULONG                   NumAdapters;
    ULONG                   _pad0;
    AVD_D3DKMT_ADAPTERINFO *pAdapters;
} AVD_D3DKMT_ENUMADAPTERS2;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_ENUMADAPTERS2) == 16u, "D3DKMT_ENUMADAPTERS2 size");

typedef struct _AVD_D3DKMT_CLOSEADAPTER {
    AVD_D3DKMT_HANDLE hAdapter;
} AVD_D3DKMT_CLOSEADAPTER;

#define AVD_KMTQAITYPE_UMDRIVERPRIVATE 0u
#define AVD_KMTQAITYPE_ADAPTERTYPE     15u
#define AVD_KMTQAITYPE_NODEMETADATA    25u

#define AVD_ADAPTERTYPE_RENDER_SUPPORTED (1u << 0)
#define AVD_ADAPTERTYPE_SOFTWARE_DEVICE  (1u << 2)

typedef struct _AVD_D3DKMT_QUERYADAPTERINFO {
    AVD_D3DKMT_HANDLE hAdapter;
    UINT              Type;
    VOID             *pPrivateDriverData;
    UINT              PrivateDriverDataSize;
    UINT              _pad0;
} AVD_D3DKMT_QUERYADAPTERINFO;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_QUERYADAPTERINFO) == 24u, "D3DKMT_QUERYADAPTERINFO size");

typedef struct _AVD_D3DKMT_CREATEDEVICE {
    union {
        AVD_D3DKMT_HANDLE hAdapter;
        VOID             *pAdapter;
    };
    UINT              Flags;
    AVD_D3DKMT_HANDLE hDevice;
    VOID             *pCommandBuffer;
    UINT              CommandBufferSize;
    UINT              _pad0;
    VOID             *pAllocationList;
    UINT              AllocationListSize;
    UINT              _pad1;
    VOID             *pPatchLocationList;
    UINT              PatchLocationListSize;
    UINT              _pad2;
} AVD_D3DKMT_CREATEDEVICE;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_CREATEDEVICE) == 64u, "D3DKMT_CREATEDEVICE size");

typedef struct _AVD_D3DKMT_DESTROYDEVICE {
    AVD_D3DKMT_HANDLE hDevice;
} AVD_D3DKMT_DESTROYDEVICE;

typedef struct _AVD_D3DKMT_CREATEPAGINGQUEUE {
    AVD_D3DKMT_HANDLE hDevice;
    INT               Priority;
    AVD_D3DKMT_HANDLE hPagingQueue;
    AVD_D3DKMT_HANDLE hSyncObject;
    VOID             *FenceValueCPUVirtualAddress;
    UINT              PhysicalAdapterIndex;
    UINT              _pad0;
} AVD_D3DKMT_CREATEPAGINGQUEUE;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_CREATEPAGINGQUEUE) == 32u, "D3DKMT_CREATEPAGINGQUEUE size");

typedef struct _AVD_D3DDDI_DESTROYPAGINGQUEUE {
    AVD_D3DKMT_HANDLE hPagingQueue;
} AVD_D3DDDI_DESTROYPAGINGQUEUE;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DDDI_DESTROYPAGINGQUEUE) == 4u, "D3DDDI_DESTROYPAGINGQUEUE size");

typedef struct _AVD_D3DDDI_ALLOCATIONINFO2 {
    AVD_D3DKMT_HANDLE hAllocation;
    UINT              _pad0;
    union {
        VOID       *hSection;
        const VOID *pSystemMem;
    };
    VOID             *pPrivateDriverData;
    UINT              PrivateDriverDataSize;
    UINT              VidPnSourceId;
    UINT              Flags;
    UINT              _pad1;
    uint64_t          GpuVirtualAddress;
    union {
        UINT     Priority;
        uint64_t Unused;
    };
    uint64_t          Reserved[5];
} AVD_D3DDDI_ALLOCATIONINFO2;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DDDI_ALLOCATIONINFO2) == 96u, "D3DDDI_ALLOCATIONINFO2 size");

typedef struct _AVD_D3DKMT_CREATEALLOCATION {
    AVD_D3DKMT_HANDLE           hDevice;
    AVD_D3DKMT_HANDLE           hResource;
    AVD_D3DKMT_HANDLE           hGlobalShare;
    UINT                        _pad0;
    const VOID                 *pPrivateRuntimeData;
    UINT                        PrivateRuntimeDataSize;
    UINT                        _pad1;
    const VOID                 *pPrivateDriverData;
    UINT                        PrivateDriverDataSize;
    UINT                        NumAllocations;
    AVD_D3DDDI_ALLOCATIONINFO2 *pAllocationInfo2;
    UINT                        Flags;
    UINT                        _pad2;
    VOID                       *hPrivateRuntimeResourceHandle;
} AVD_D3DKMT_CREATEALLOCATION;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_CREATEALLOCATION) == 72u, "D3DKMT_CREATEALLOCATION size");

typedef struct _AVD_D3DKMT_DESTROYALLOCATION2 {
    AVD_D3DKMT_HANDLE        hDevice;
    AVD_D3DKMT_HANDLE        hResource;
    const AVD_D3DKMT_HANDLE *phAllocationList;
    UINT                     AllocationCount;
    UINT                     Flags;
} AVD_D3DKMT_DESTROYALLOCATION2;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_DESTROYALLOCATION2) == 24u, "D3DKMT_DESTROYALLOCATION2 size");

typedef struct _AVD_D3DDDI_MAKERESIDENT {
    AVD_D3DKMT_HANDLE        hPagingQueue;
    UINT                     NumAllocations;
    const AVD_D3DKMT_HANDLE *AllocationList;
    const UINT              *PriorityList;
    UINT                     Flags;
    UINT                     _pad0;
    uint64_t                 PagingFenceValue;
    uint64_t                 NumBytesToTrim;
} AVD_D3DDDI_MAKERESIDENT;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DDDI_MAKERESIDENT) == 48u, "D3DDDI_MAKERESIDENT size");

typedef struct _AVD_D3DDDI_RESERVEGPUVIRTUALADDRESS {
    union {
        AVD_D3DKMT_HANDLE hPagingQueue;
        AVD_D3DKMT_HANDLE hAdapter;
    };
    UINT     _pad0;
    uint64_t BaseAddress;
    uint64_t MinimumAddress;
    uint64_t MaximumAddress;
    uint64_t Size;
    INT      ReservationType;
    UINT     _pad1;
    uint64_t DriverProtection;
    uint64_t VirtualAddress;
    uint64_t PagingFenceValue;
} AVD_D3DDDI_RESERVEGPUVIRTUALADDRESS;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DDDI_RESERVEGPUVIRTUALADDRESS) == 72u, "D3DDDI_RESERVEGPUVIRTUALADDRESS size");

typedef struct _AVD_D3DDDI_MAPGPUVIRTUALADDRESS {
    AVD_D3DKMT_HANDLE hPagingQueue;
    UINT              _pad0;
    uint64_t          BaseAddress;
    uint64_t          MinimumAddress;
    uint64_t          MaximumAddress;
    AVD_D3DKMT_HANDLE hAllocation;
    UINT              _pad1;
    uint64_t          OffsetInPages;
    uint64_t          SizeInPages;
    uint64_t          Protection;
    uint64_t          DriverProtection;
    UINT              Reserved0;
    UINT              _pad2;
    uint64_t          Reserved1;
    uint64_t          VirtualAddress;
    uint64_t          PagingFenceValue;
} AVD_D3DDDI_MAPGPUVIRTUALADDRESS;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DDDI_MAPGPUVIRTUALADDRESS) == 104u, "D3DDDI_MAPGPUVIRTUALADDRESS size");

typedef struct _AVD_D3DKMT_FREEGPUVIRTUALADDRESS {
    AVD_D3DKMT_HANDLE hAdapter;
    UINT              _pad0;
    uint64_t          BaseAddress;
    uint64_t          Size;
} AVD_D3DKMT_FREEGPUVIRTUALADDRESS;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_FREEGPUVIRTUALADDRESS) == 24u, "D3DKMT_FREEGPUVIRTUALADDRESS size");

typedef struct _AVD_D3DKMT_CREATECONTEXTVIRTUAL {
    AVD_D3DKMT_HANDLE hDevice;
    UINT              NodeOrdinal;
    UINT              EngineAffinity;
    UINT              Flags;
    VOID             *pPrivateDriverData;
    UINT              PrivateDriverDataSize;
    UINT              ClientHint;
    AVD_D3DKMT_HANDLE hContext;
    UINT              _pad0;
} AVD_D3DKMT_CREATECONTEXTVIRTUAL;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_CREATECONTEXTVIRTUAL) == 40u, "D3DKMT_CREATECONTEXTVIRTUAL size");

typedef struct _AVD_D3DKMT_DESTROYCONTEXT {
    AVD_D3DKMT_HANDLE hContext;
} AVD_D3DKMT_DESTROYCONTEXT;

typedef struct _AVD_D3DKMT_SUBMITCOMMAND {
    uint64_t           Commands;
    UINT               CommandLength;
    UINT               Flags;
    uint64_t           PresentHistoryToken;
    UINT               BroadcastContextCount;
    AVD_D3DKMT_HANDLE  BroadcastContext[64];
    UINT               _pad0;
    VOID              *pPrivateDriverData;
    UINT               PrivateDriverDataSize;
    UINT               NumPrimaries;
    AVD_D3DKMT_HANDLE  WrittenPrimaries[16];
    UINT               NumHistoryBuffers;
    UINT               _pad1;
    AVD_D3DKMT_HANDLE *HistoryBufferArray;
} AVD_D3DKMT_SUBMITCOMMAND;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_SUBMITCOMMAND) == 384u, "D3DKMT_SUBMITCOMMAND size");

#define AVD_D3DKMT_ESCAPE_DRIVERPRIVATE 0u

typedef struct _AVD_D3DKMT_ESCAPE {
    AVD_D3DKMT_HANDLE hAdapter;
    AVD_D3DKMT_HANDLE hDevice;
    UINT              Type;
    UINT              Flags;
    VOID             *pPrivateDriverData;
    UINT              PrivateDriverDataSize;
    AVD_D3DKMT_HANDLE hContext;
} AVD_D3DKMT_ESCAPE;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_ESCAPE) == 32u, "D3DKMT_ESCAPE size");

#pragma pack(push, 1)
typedef struct _AVD_D3DKMT_NODEMETADATA {
    UINT  NodeOrdinalAndAdapterIndex;
    UINT  EngineType;
    WCHAR FriendlyName[32];
    UINT  Flags;
    BYTE  GpuMmuSupported;
    BYTE  IoMmuSupported;
} AVD_D3DKMT_NODEMETADATA;
#pragma pack(pop)

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_NODEMETADATA) == 78u, "D3DKMT_NODEMETADATA size");

#define AVD_D3DKMT_QS_ADAPTER 0u
#define AVD_D3DKMT_QS_NODE    5u

typedef struct _AVD_D3DKMT_QS_DMA_PKT_INFO {
    ULONG PacketSubmited;
    ULONG PacketCompleted;
    ULONG PacketPreempted;
    ULONG PacketFaulted;
} AVD_D3DKMT_QS_DMA_PKT_INFO;

typedef struct _AVD_D3DKMT_QUERYSTATISTICS {
    UINT   Type;
    LUID   AdapterLuid;
    UINT   _pad0;
    HANDLE hProcess;
    union {
        uint8_t Raw[776];
        struct {
            ULONG NbSegments;
            ULONG NodeCount;
        } AdapterInfo;
        struct {
            uint8_t GlobalRaw[272];
            uint8_t SystemRaw[272];
        } NodeInfo;
    } QueryResult;
    union {
        struct {
            ULONG NodeId;
        } QueryNode;
        uint64_t RawArg;
    };
} AVD_D3DKMT_QUERYSTATISTICS;

AVD_WDDM_STATIC_ASSERT(sizeof(AVD_D3DKMT_QUERYSTATISTICS) == 808u, "D3DKMT_QUERYSTATISTICS size");

typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTEnumAdapters2)(AVD_D3DKMT_ENUMADAPTERS2 *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTCloseAdapter)(const AVD_D3DKMT_CLOSEADAPTER *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTQueryAdapterInfo)(const AVD_D3DKMT_QUERYADAPTERINFO *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTCreateDevice)(AVD_D3DKMT_CREATEDEVICE *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTDestroyDevice)(const AVD_D3DKMT_DESTROYDEVICE *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTCreatePagingQueue)(AVD_D3DKMT_CREATEPAGINGQUEUE *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTDestroyPagingQueue)(AVD_D3DDDI_DESTROYPAGINGQUEUE *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTCreateAllocation2)(AVD_D3DKMT_CREATEALLOCATION *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTDestroyAllocation2)(const AVD_D3DKMT_DESTROYALLOCATION2 *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTMakeResident)(AVD_D3DDDI_MAKERESIDENT *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTReserveGpuVirtualAddress)(AVD_D3DDDI_RESERVEGPUVIRTUALADDRESS *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTMapGpuVirtualAddress)(AVD_D3DDDI_MAPGPUVIRTUALADDRESS *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTFreeGpuVirtualAddress)(const AVD_D3DKMT_FREEGPUVIRTUALADDRESS *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTCreateContextVirtual)(AVD_D3DKMT_CREATECONTEXTVIRTUAL *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTDestroyContext)(const AVD_D3DKMT_DESTROYCONTEXT *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTSubmitCommand)(const AVD_D3DKMT_SUBMITCOMMAND *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTEscape)(const AVD_D3DKMT_ESCAPE *);
typedef AVD_NTSTATUS (WINAPI *PFN_AVD_D3DKMTQueryStatistics)(AVD_D3DKMT_QUERYSTATISTICS *);

typedef struct _AVD_WDDM_NODE_STATS {
    int64_t  globalRunningTime;
    int64_t  systemRunningTime;
    uint32_t globalContextSwitch;
    uint32_t systemContextSwitch;
    uint64_t globalPacketsSubmitted;
    uint64_t globalPacketsCompleted;
    uint64_t systemPacketsSubmitted;
    uint64_t systemPacketsCompleted;
} AVD_WDDM_NODE_STATS;

typedef struct _AVD_WDDM_VIDEO_CTX {
    HMODULE gdi32;
    int     gdi32Owned;

    PFN_AVD_D3DKMTEnumAdapters2           fnEnumAdapters2;
    PFN_AVD_D3DKMTCloseAdapter            fnCloseAdapter;
    PFN_AVD_D3DKMTQueryAdapterInfo        fnQueryAdapterInfo;
    PFN_AVD_D3DKMTCreateDevice            fnCreateDevice;
    PFN_AVD_D3DKMTDestroyDevice           fnDestroyDevice;
    PFN_AVD_D3DKMTCreatePagingQueue       fnCreatePagingQueue;
    PFN_AVD_D3DKMTDestroyPagingQueue      fnDestroyPagingQueue;
    PFN_AVD_D3DKMTCreateAllocation2       fnCreateAllocation2;
    PFN_AVD_D3DKMTDestroyAllocation2      fnDestroyAllocation2;
    PFN_AVD_D3DKMTMakeResident            fnMakeResident;
    PFN_AVD_D3DKMTReserveGpuVirtualAddress fnReserveGpuVa;
    PFN_AVD_D3DKMTMapGpuVirtualAddress    fnMapGpuVa;
    PFN_AVD_D3DKMTFreeGpuVirtualAddress   fnFreeGpuVa;
    PFN_AVD_D3DKMTCreateContextVirtual    fnCreateContextVirtual;
    PFN_AVD_D3DKMTDestroyContext          fnDestroyContext;
    PFN_AVD_D3DKMTSubmitCommand           fnSubmitCommand;
    PFN_AVD_D3DKMTEscape                  fnEscape;
    PFN_AVD_D3DKMTQueryStatistics         fnQueryStatistics;

    AVD_D3DKMT_HANDLE  hAdapter;
    AVD_D3DKMT_HANDLE  hDevice;
    AVD_D3DKMT_HANDLE  hPagingQueue;
    volatile uint64_t *pagingFenceCpu;
    AVD_D3DKMT_HANDLE  hDummyAlloc;
    uint64_t           dummyGpuVa;
    uint64_t           dummyAllocSize;
    AVD_D3DKMT_HANDLE  hContext;
    LUID               adapterLuid;
    uint32_t           nodeOrdinal;
    uint32_t           isAgxwAdapter;
    int                active;

    uint64_t           submittedCount;
    uint64_t           completedCount;
    uint64_t           submitErrors;
    uint64_t           escapeErrors;
    AVD_NTSTATUS       lastInitStatus;
    AVD_NTSTATUS       lastSubmitStatus;
    AVD_NTSTATUS       lastEscapeStatus;
    int32_t            lastEscapeHeaderStatus;
    int                loggedSubmitError;
    int                loggedEscapeError;
    const char        *initFailStage;
} AVD_WDDM_VIDEO_CTX;

static volatile LONG64 g_avdWddmTagSeq = 0;

static inline uint64_t AvdWddmNextTag(void)
{
    LONG64 seq = InterlockedIncrement64(&g_avdWddmTagSeq);
    uint32_t lo = (uint32_t)((uint64_t)seq & 0xffffffffu);
    if (lo == 0u) {
        seq = InterlockedIncrement64(&g_avdWddmTagSeq);
        lo = (uint32_t)((uint64_t)seq & 0xffffffffu);
        if (lo == 0u)
            lo = 1u;
    }
    uint64_t tag = (((uint64_t)GetCurrentProcessId()) << 32) | (uint64_t)lo;
    return tag ? tag : 1ULL;
}

static inline int AvdWddmWaitPagingFence(const volatile uint64_t *cpuFence, uint64_t value)
{
    if (value == 0ULL)
        return 1;
    if (!cpuFence)
        return 0;
    ULONGLONG deadline = GetTickCount64() + 2000ULL;
    while (*cpuFence < value) {
        if (GetTickCount64() >= deadline)
            return 0;
        Sleep(1);
    }
    return 1;
}

static inline void AvdWddmVideoClose(AVD_WDDM_VIDEO_CTX *ctx)
{
    if (!ctx)
        return;
    ctx->active = 0;
    if (ctx->hContext && ctx->fnDestroyContext) {
        AVD_D3DKMT_DESTROYCONTEXT dc;
        dc.hContext = ctx->hContext;
        (void)ctx->fnDestroyContext(&dc);
        ctx->hContext = 0;
    }
    if (ctx->dummyGpuVa && ctx->hAdapter && ctx->fnFreeGpuVa) {
        AVD_D3DKMT_FREEGPUVIRTUALADDRESS fva;
        memset(&fva, 0, sizeof(fva));
        fva.hAdapter = ctx->hAdapter;
        fva.BaseAddress = ctx->dummyGpuVa;
        fva.Size = ctx->dummyAllocSize ? ctx->dummyAllocSize : AGXW_DUMMY_ALLOC_BYTES;
        (void)ctx->fnFreeGpuVa(&fva);
        ctx->dummyGpuVa = 0ULL;
    }
    if (ctx->hDummyAlloc && ctx->hDevice && ctx->fnDestroyAllocation2) {
        AVD_D3DKMT_DESTROYALLOCATION2 da;
        memset(&da, 0, sizeof(da));
        da.hDevice = ctx->hDevice;
        da.phAllocationList = &ctx->hDummyAlloc;
        da.AllocationCount = 1u;
        (void)ctx->fnDestroyAllocation2(&da);
        ctx->hDummyAlloc = 0;
    }
    if (ctx->hPagingQueue && ctx->fnDestroyPagingQueue) {
        AVD_D3DDDI_DESTROYPAGINGQUEUE dpq;
        dpq.hPagingQueue = ctx->hPagingQueue;
        (void)ctx->fnDestroyPagingQueue(&dpq);
        ctx->hPagingQueue = 0;
        ctx->pagingFenceCpu = NULL;
    }
    if (ctx->hDevice && ctx->fnDestroyDevice) {
        AVD_D3DKMT_DESTROYDEVICE dd;
        dd.hDevice = ctx->hDevice;
        (void)ctx->fnDestroyDevice(&dd);
        ctx->hDevice = 0;
    }
    if (ctx->hAdapter && ctx->fnCloseAdapter) {
        AVD_D3DKMT_CLOSEADAPTER ca;
        ca.hAdapter = ctx->hAdapter;
        (void)ctx->fnCloseAdapter(&ca);
        ctx->hAdapter = 0;
    }
    ctx->dummyAllocSize = 0ULL;
    if (ctx->gdi32 && ctx->gdi32Owned) {
        FreeLibrary(ctx->gdi32);
    }
    ctx->gdi32 = NULL;
    ctx->gdi32Owned = 0;
}

static inline int AvdWddmSetupDummyCmdBuf(AVD_WDDM_VIDEO_CTX *ctx,
                                          AVD_D3DKMT_HANDLE hAdapter,
                                          AVD_D3DKMT_HANDLE hDevice)
{
    if (!ctx->fnCreatePagingQueue || !ctx->fnDestroyPagingQueue ||
        !ctx->fnCreateAllocation2 || !ctx->fnDestroyAllocation2 ||
        !ctx->fnMakeResident || !ctx->fnMapGpuVa || !ctx->fnFreeGpuVa) {
        ctx->initFailStage = "GetProcAddress(D3DKMTAlloc/Map)";
        return 0;
    }

    AVD_D3DKMT_CREATEPAGINGQUEUE cpq;
    memset(&cpq, 0, sizeof(cpq));
    cpq.hDevice = hDevice;
    cpq.Priority = 0;
    cpq.PhysicalAdapterIndex = 0u;
    AVD_NTSTATUS st = ctx->fnCreatePagingQueue(&cpq);
    if (st < 0 || cpq.hPagingQueue == 0) {
        ctx->lastInitStatus = st;
        ctx->initFailStage = "D3DKMTCreatePagingQueue";
        return 0;
    }
    ctx->hPagingQueue = cpq.hPagingQueue;
    ctx->pagingFenceCpu = (volatile uint64_t *)cpq.FenceValueCPUVirtualAddress;

    struct agxw_alloc_private_blob priv;
    memset(&priv, 0, sizeof(priv));
    priv.version = AGXW_ALLOC_PRIVATE_VERSION;
    priv.struct_size = (uint32_t)sizeof(priv);
    priv.size = AGXW_DUMMY_ALLOC_BYTES;
    priv.flags = AGXW_ALLOC_WRITEBACK;
    priv.align_log2 = AGXW_DUMMY_ALLOC_ALIGN_LOG2;
    priv.reserved = 0ULL;

    AVD_D3DDDI_ALLOCATIONINFO2 ai2;
    memset(&ai2, 0, sizeof(ai2));
    ai2.pPrivateDriverData = &priv;
    ai2.PrivateDriverDataSize = (UINT)sizeof(priv);

    AVD_D3DKMT_CREATEALLOCATION ca;
    memset(&ca, 0, sizeof(ca));
    ca.hDevice = hDevice;
    ca.NumAllocations = 1u;
    ca.pAllocationInfo2 = &ai2;
    st = ctx->fnCreateAllocation2(&ca);
    if (st < 0 || ai2.hAllocation == 0) {
        ctx->lastInitStatus = st;
        ctx->initFailStage = "D3DKMTCreateAllocation2";
        goto fail;
    }
    ctx->hDummyAlloc = ai2.hAllocation;
    ctx->dummyAllocSize = AGXW_DUMMY_ALLOC_BYTES;

    {
        AVD_D3DDDI_MAKERESIDENT mr;
        memset(&mr, 0, sizeof(mr));
        mr.hPagingQueue = ctx->hPagingQueue;
        mr.NumAllocations = 1u;
        mr.AllocationList = &ctx->hDummyAlloc;
        st = ctx->fnMakeResident(&mr);
        if (st < 0) {
            ctx->lastInitStatus = st;
            ctx->initFailStage = "D3DKMTMakeResident";
            goto fail;
        }
        if (!AvdWddmWaitPagingFence(ctx->pagingFenceCpu, mr.PagingFenceValue)) {
            ctx->lastInitStatus = (AVD_NTSTATUS)0xC00000B5u;
            ctx->initFailStage = "MakeResident(fence)";
            goto fail;
        }
    }

    {
        AVD_D3DDDI_MAPGPUVIRTUALADDRESS map;
        memset(&map, 0, sizeof(map));
        map.hPagingQueue = ctx->hPagingQueue;
        map.BaseAddress = 0ULL;
        map.MinimumAddress = 0ULL;
        map.MaximumAddress = 0ULL;
        map.hAllocation = ctx->hDummyAlloc;
        map.OffsetInPages = 0ULL;
        map.SizeInPages = AGXW_DUMMY_ALLOC_BYTES / AGXW_WDDM_PAGE_SIZE;
        map.Protection = 1ULL; /* Write */
        st = ctx->fnMapGpuVa(&map);
        if (st >= 0 && map.VirtualAddress != 0ULL) {
            if (!AvdWddmWaitPagingFence(ctx->pagingFenceCpu, map.PagingFenceValue)) {
                ctx->dummyGpuVa = map.VirtualAddress;
                ctx->lastInitStatus = (AVD_NTSTATUS)0xC00000B5u;
                ctx->initFailStage = "MapGpuVirtualAddress(fence)";
                goto fail;
            }
            ctx->dummyGpuVa = map.VirtualAddress;
            return 1;
        }
    }

    if (ctx->fnReserveGpuVa) {
        AVD_D3DDDI_RESERVEGPUVIRTUALADDRESS res;
        memset(&res, 0, sizeof(res));
        res.hPagingQueue = ctx->hPagingQueue;
        res.BaseAddress = 0ULL;
        res.MinimumAddress = 0ULL;
        res.MaximumAddress = 0ULL;
        res.Size = AGXW_DUMMY_ALLOC_BYTES;
        res.ReservationType = 0;
        st = ctx->fnReserveGpuVa(&res);
        if (st < 0 || res.VirtualAddress == 0ULL) {
            ctx->lastInitStatus = st;
            ctx->initFailStage = "D3DKMTReserveGpuVirtualAddress";
            goto fail;
        }
        ctx->dummyGpuVa = res.VirtualAddress;
        if (!AvdWddmWaitPagingFence(ctx->pagingFenceCpu, res.PagingFenceValue)) {
            ctx->lastInitStatus = (AVD_NTSTATUS)0xC00000B5u;
            ctx->initFailStage = "ReserveGpuVirtualAddress(fence)";
            goto fail;
        }

        AVD_D3DDDI_MAPGPUVIRTUALADDRESS map;
        memset(&map, 0, sizeof(map));
        map.hPagingQueue = ctx->hPagingQueue;
        map.BaseAddress = res.VirtualAddress;
        map.MinimumAddress = res.VirtualAddress;
        map.MaximumAddress = res.VirtualAddress + AGXW_DUMMY_ALLOC_BYTES;
        map.hAllocation = ctx->hDummyAlloc;
        map.OffsetInPages = 0ULL;
        map.SizeInPages = AGXW_DUMMY_ALLOC_BYTES / AGXW_WDDM_PAGE_SIZE;
        map.Protection = 1ULL; /* Write */
        st = ctx->fnMapGpuVa(&map);
        if (st < 0 || map.VirtualAddress == 0ULL) {
            ctx->lastInitStatus = st;
            ctx->initFailStage = "D3DKMTMapGpuVirtualAddress(reserved)";
            goto fail;
        }
        if (!AvdWddmWaitPagingFence(ctx->pagingFenceCpu, map.PagingFenceValue)) {
            ctx->lastInitStatus = (AVD_NTSTATUS)0xC00000B5u;
            ctx->initFailStage = "MapGpuVirtualAddress(reserved_fence)";
            goto fail;
        }
        ctx->dummyGpuVa = map.VirtualAddress;
        return 1;
    }

    ctx->lastInitStatus = st;
    ctx->initFailStage = "D3DKMTMapGpuVirtualAddress";

fail:
    if (ctx->dummyGpuVa && ctx->fnFreeGpuVa) {
        AVD_D3DKMT_FREEGPUVIRTUALADDRESS fva;
        memset(&fva, 0, sizeof(fva));
        fva.hAdapter = hAdapter;
        fva.BaseAddress = ctx->dummyGpuVa;
        fva.Size = AGXW_DUMMY_ALLOC_BYTES;
        (void)ctx->fnFreeGpuVa(&fva);
        ctx->dummyGpuVa = 0ULL;
    }
    if (ctx->hDummyAlloc && ctx->fnDestroyAllocation2) {
        AVD_D3DKMT_DESTROYALLOCATION2 da;
        memset(&da, 0, sizeof(da));
        da.hDevice = hDevice;
        da.phAllocationList = &ctx->hDummyAlloc;
        da.AllocationCount = 1u;
        (void)ctx->fnDestroyAllocation2(&da);
        ctx->hDummyAlloc = 0;
    }
    if (ctx->hPagingQueue && ctx->fnDestroyPagingQueue) {
        AVD_D3DDDI_DESTROYPAGINGQUEUE dpq;
        dpq.hPagingQueue = ctx->hPagingQueue;
        (void)ctx->fnDestroyPagingQueue(&dpq);
        ctx->hPagingQueue = 0;
        ctx->pagingFenceCpu = NULL;
    }
    ctx->dummyAllocSize = 0ULL;
    return 0;
}

static inline int AvdWddmTryBindAdapter(AVD_WDDM_VIDEO_CTX *ctx,
                                        AVD_D3DKMT_HANDLE hAdapter,
                                        LUID luid,
                                        uint32_t nodeOrdinal,
                                        uint32_t isAgxw)
{
    AVD_D3DKMT_CREATEDEVICE cd;
    memset(&cd, 0, sizeof(cd));
    cd.hAdapter = hAdapter;
    AVD_NTSTATUS st = ctx->fnCreateDevice(&cd);
    if (st < 0 || cd.hDevice == 0) {
        ctx->lastInitStatus = st;
        ctx->initFailStage = "D3DKMTCreateDevice";
        return 0;
    }

    AVD_D3DKMT_CREATECONTEXTVIRTUAL ccv;
    memset(&ccv, 0, sizeof(ccv));
    ccv.hDevice = cd.hDevice;
    ccv.NodeOrdinal = nodeOrdinal;
    ccv.EngineAffinity = 1u;
    ccv.Flags = 0u;
    ccv.pPrivateDriverData = NULL;
    ccv.PrivateDriverDataSize = 0u;
    ccv.ClientHint = 0u;

    st = ctx->fnCreateContextVirtual(&ccv);
    if (st < 0 || ccv.hContext == 0) {
        AVD_D3DKMT_DESTROYDEVICE dd;
        dd.hDevice = cd.hDevice;
        (void)ctx->fnDestroyDevice(&dd);
        ctx->lastInitStatus = st;
        ctx->initFailStage = "D3DKMTCreateContextVirtual";
        return 0;
    }

    if (!AvdWddmSetupDummyCmdBuf(ctx, hAdapter, cd.hDevice)) {
        AVD_D3DKMT_DESTROYCONTEXT dc;
        dc.hContext = ccv.hContext;
        (void)ctx->fnDestroyContext(&dc);
        AVD_D3DKMT_DESTROYDEVICE dd;
        dd.hDevice = cd.hDevice;
        (void)ctx->fnDestroyDevice(&dd);
        return 0;
    }

    ctx->hAdapter = hAdapter;
    ctx->hDevice = cd.hDevice;
    ctx->hContext = ccv.hContext;
    ctx->adapterLuid = luid;
    ctx->nodeOrdinal = nodeOrdinal;
    ctx->isAgxwAdapter = isAgxw;
    ctx->active = 1;
    ctx->lastInitStatus = 0;
    ctx->initFailStage = NULL;
    return 1;
}

static inline int AvdWddmVideoInit(AVD_WDDM_VIDEO_CTX *ctx, uint32_t nodeOrdinal)
{
    if (!ctx)
        return 0;
    memset(ctx, 0, sizeof(*ctx));
    ctx->nodeOrdinal = nodeOrdinal;

    HMODULE gdi = GetModuleHandleA("gdi32.dll");
    if (gdi) {
        ctx->gdi32 = gdi;
        ctx->gdi32Owned = 0;
    } else {
        gdi = LoadLibraryA("gdi32.dll");
        if (!gdi) {
            ctx->initFailStage = "LoadLibrary(gdi32.dll)";
            return 0;
        }
        ctx->gdi32 = gdi;
        ctx->gdi32Owned = 1;
    }

    ctx->fnEnumAdapters2 = (PFN_AVD_D3DKMTEnumAdapters2)(void *)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
    ctx->fnCloseAdapter = (PFN_AVD_D3DKMTCloseAdapter)(void *)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    ctx->fnQueryAdapterInfo = (PFN_AVD_D3DKMTQueryAdapterInfo)(void *)GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
    ctx->fnCreateDevice = (PFN_AVD_D3DKMTCreateDevice)(void *)GetProcAddress(gdi, "D3DKMTCreateDevice");
    ctx->fnDestroyDevice = (PFN_AVD_D3DKMTDestroyDevice)(void *)GetProcAddress(gdi, "D3DKMTDestroyDevice");
    ctx->fnCreatePagingQueue = (PFN_AVD_D3DKMTCreatePagingQueue)(void *)GetProcAddress(gdi, "D3DKMTCreatePagingQueue");
    ctx->fnDestroyPagingQueue = (PFN_AVD_D3DKMTDestroyPagingQueue)(void *)GetProcAddress(gdi, "D3DKMTDestroyPagingQueue");
    ctx->fnCreateAllocation2 = (PFN_AVD_D3DKMTCreateAllocation2)(void *)GetProcAddress(gdi, "D3DKMTCreateAllocation2");
    ctx->fnDestroyAllocation2 = (PFN_AVD_D3DKMTDestroyAllocation2)(void *)GetProcAddress(gdi, "D3DKMTDestroyAllocation2");
    ctx->fnMakeResident = (PFN_AVD_D3DKMTMakeResident)(void *)GetProcAddress(gdi, "D3DKMTMakeResident");
    ctx->fnReserveGpuVa = (PFN_AVD_D3DKMTReserveGpuVirtualAddress)(void *)GetProcAddress(gdi, "D3DKMTReserveGpuVirtualAddress");
    ctx->fnMapGpuVa = (PFN_AVD_D3DKMTMapGpuVirtualAddress)(void *)GetProcAddress(gdi, "D3DKMTMapGpuVirtualAddress");
    ctx->fnFreeGpuVa = (PFN_AVD_D3DKMTFreeGpuVirtualAddress)(void *)GetProcAddress(gdi, "D3DKMTFreeGpuVirtualAddress");
    ctx->fnCreateContextVirtual = (PFN_AVD_D3DKMTCreateContextVirtual)(void *)GetProcAddress(gdi, "D3DKMTCreateContextVirtual");
    ctx->fnDestroyContext = (PFN_AVD_D3DKMTDestroyContext)(void *)GetProcAddress(gdi, "D3DKMTDestroyContext");
    ctx->fnSubmitCommand = (PFN_AVD_D3DKMTSubmitCommand)(void *)GetProcAddress(gdi, "D3DKMTSubmitCommand");
    ctx->fnEscape = (PFN_AVD_D3DKMTEscape)(void *)GetProcAddress(gdi, "D3DKMTEscape");
    ctx->fnQueryStatistics = (PFN_AVD_D3DKMTQueryStatistics)(void *)GetProcAddress(gdi, "D3DKMTQueryStatistics");

    if (!ctx->fnEnumAdapters2 || !ctx->fnCloseAdapter ||
        !ctx->fnCreateDevice || !ctx->fnDestroyDevice ||
        !ctx->fnCreateContextVirtual || !ctx->fnDestroyContext ||
        !ctx->fnSubmitCommand || !ctx->fnEscape) {
        ctx->initFailStage = "GetProcAddress(D3DKMT*)";
        AvdWddmVideoClose(ctx);
        return 0;
    }

    AVD_D3DKMT_ENUMADAPTERS2 ea;
    memset(&ea, 0, sizeof(ea));
    AVD_NTSTATUS st = ctx->fnEnumAdapters2(&ea);
    if (st < 0 || ea.NumAdapters == 0 || ea.NumAdapters > 64u) {
        ctx->lastInitStatus = st;
        ctx->initFailStage = "D3DKMTEnumAdapters2(count)";
        AvdWddmVideoClose(ctx);
        return 0;
    }

    AVD_D3DKMT_ADAPTERINFO *infos = (AVD_D3DKMT_ADAPTERINFO *)calloc(ea.NumAdapters, sizeof(*infos));
    uint8_t *rank = (uint8_t *)calloc(ea.NumAdapters, sizeof(*rank));
    if (!infos || !rank) {
        free(infos);
        free(rank);
        ctx->initFailStage = "calloc";
        AvdWddmVideoClose(ctx);
        return 0;
    }

    ea.pAdapters = infos;
    st = ctx->fnEnumAdapters2(&ea);
    if (st < 0 || ea.NumAdapters == 0) {
        free(infos);
        free(rank);
        ctx->lastInitStatus = st;
        ctx->initFailStage = "D3DKMTEnumAdapters2(fill)";
        AvdWddmVideoClose(ctx);
        return 0;
    }

    for (ULONG i = 0; i < ea.NumAdapters; ++i) {
        if (!ctx->fnQueryAdapterInfo)
            continue;

        struct agxw_adapter_identity_probe id;
        memset(&id, 0, sizeof(id));
        AVD_D3DKMT_QUERYADAPTERINFO qai;
        memset(&qai, 0, sizeof(qai));
        qai.hAdapter = infos[i].hAdapter;
        qai.Type = AVD_KMTQAITYPE_UMDRIVERPRIVATE;
        qai.pPrivateDriverData = &id;
        qai.PrivateDriverDataSize = (UINT)sizeof(id);
        if (ctx->fnQueryAdapterInfo(&qai) >= 0 && id.magic == AGXW_ADAPTER_IDENTITY_MAGIC) {
            rank[i] = 3u;
            continue;
        }

        uint32_t atype = 0u;
        memset(&qai, 0, sizeof(qai));
        qai.hAdapter = infos[i].hAdapter;
        qai.Type = AVD_KMTQAITYPE_ADAPTERTYPE;
        qai.pPrivateDriverData = &atype;
        qai.PrivateDriverDataSize = (UINT)sizeof(atype);
        if (ctx->fnQueryAdapterInfo(&qai) >= 0) {
            if ((atype & AVD_ADAPTERTYPE_SOFTWARE_DEVICE) == 0u) {
                rank[i] = (atype & AVD_ADAPTERTYPE_RENDER_SUPPORTED) ? 2u : 1u;
            }
        }
    }

    ULONG chosen = ea.NumAdapters;
    for (int wantRank = 3; wantRank >= 0 && chosen == ea.NumAdapters; --wantRank) {
        for (ULONG i = 0; i < ea.NumAdapters; ++i) {
            if ((int)rank[i] != wantRank)
                continue;
            if (wantRank == 0 && i != 0)
                continue;
            if (AvdWddmTryBindAdapter(ctx, infos[i].hAdapter, infos[i].AdapterLuid,
                                      nodeOrdinal, (rank[i] == 3u) ? 1u : 0u)) {
                chosen = i;
                break;
            }
        }
    }

    for (ULONG i = 0; i < ea.NumAdapters; ++i) {
        if (i != chosen && infos[i].hAdapter != 0) {
            AVD_D3DKMT_CLOSEADAPTER ca;
            ca.hAdapter = infos[i].hAdapter;
            (void)ctx->fnCloseAdapter(&ca);
        }
    }

    free(infos);
    free(rank);

    if (chosen == ea.NumAdapters) {
        AVD_NTSTATUS savedSt = ctx->lastInitStatus;
        const char *savedStage = ctx->initFailStage;
        AvdWddmVideoClose(ctx);
        ctx->lastInitStatus = savedSt;
        ctx->initFailStage = savedStage;
        return 0;
    }
    return 1;
}

static inline uint64_t AvdWddmVideoBegin(AVD_WDDM_VIDEO_CTX *ctx, uint32_t timeoutMs)
{
    if (!ctx || !ctx->active || !ctx->fnSubmitCommand || !ctx->hContext || !ctx->dummyGpuVa)
        return 0ULL;

    uint64_t tag = AvdWddmNextTag();
    struct agxw_video_dma_private priv;
    priv.magic = AGXW_VIDEO_DMA_MAGIC;
    priv.version = AGXW_VIDEO_DMA_VERSION;
    priv.op = AGXW_VIDEO_DMA_OP_BEGIN;
    priv.timeout_ms = (timeoutMs > 0u && timeoutMs <= 1500u) ? timeoutMs : 1500u;
    priv.tag = tag;

    AVD_D3DKMT_SUBMITCOMMAND sub;
    memset(&sub, 0, sizeof(sub));
    sub.Commands = ctx->dummyGpuVa;
    sub.CommandLength = AGXW_DUMMY_CMD_LEN;
    sub.BroadcastContextCount = 1u;
    sub.BroadcastContext[0] = ctx->hContext;
    sub.pPrivateDriverData = &priv;
    sub.PrivateDriverDataSize = (UINT)sizeof(priv);

    AVD_NTSTATUS st = ctx->fnSubmitCommand(&sub);
    if (st < 0) {
        ctx->lastSubmitStatus = st;
        ctx->submitErrors++;
        if (!ctx->loggedSubmitError) {
            ctx->loggedSubmitError = 1;
            printf("WDDM_NODE%u: D3DKMTSubmitCommand failed st=0x%08lx; disabling WDDM util tracking\n",
                   ctx->nodeOrdinal, (unsigned long)(uint32_t)st);
        }
        ctx->active = 0;
        return 0ULL;
    }

    ctx->submittedCount++;
    return tag;
}

static inline void AvdWddmVideoEnd(AVD_WDDM_VIDEO_CTX *ctx, uint64_t tag)
{
    if (!ctx || tag == 0ULL || !ctx->fnEscape || !ctx->hAdapter || !ctx->hDevice)
        return;

    struct agxw_video_complete_escape esc;
    memset(&esc, 0, sizeof(esc));
    esc.magic = AGXW_ESCAPE_MAGIC;
    esc.version = AGXW_ESCAPE_VERSION;
    esc.op = AGXW_ESC_VIDEO_COMPLETE;
    esc.payload_size = 16u;
    esc.status = 0;
    esc.reserved = 0u;
    esc.node_ordinal = ctx->nodeOrdinal;
    esc.flags = 0u;
    esc.tag = tag;

    AVD_D3DKMT_ESCAPE d3dEsc;
    memset(&d3dEsc, 0, sizeof(d3dEsc));
    d3dEsc.hAdapter = ctx->hAdapter;
    d3dEsc.hDevice = ctx->hDevice;
    d3dEsc.Type = AVD_D3DKMT_ESCAPE_DRIVERPRIVATE;
    d3dEsc.pPrivateDriverData = &esc;
    d3dEsc.PrivateDriverDataSize = (UINT)sizeof(esc);

    AVD_NTSTATUS st = ctx->fnEscape(&d3dEsc);
    if (st >= 0 && esc.status == 0) {
        ctx->completedCount++;
        return;
    }

    ctx->lastEscapeStatus = st;
    ctx->lastEscapeHeaderStatus = esc.status;
    ctx->escapeErrors++;
    if (!ctx->loggedEscapeError) {
        ctx->loggedEscapeError = 1;
        printf("WDDM_NODE%u: D3DKMTEscape(VIDEO_COMPLETE) failed st=0x%08lx hdr=%ld; disabling WDDM util tracking\n",
               ctx->nodeOrdinal, (unsigned long)(uint32_t)st, (long)esc.status);
    }
    ctx->active = 0;
}

static inline int AvdWddmQueryAdapterNodeCount(const AVD_WDDM_VIDEO_CTX *ctx, uint32_t *outNodeCount)
{
    if (!ctx || !ctx->fnQueryStatistics || !ctx->hAdapter || !outNodeCount)
        return 0;
    AVD_D3DKMT_QUERYSTATISTICS qs;
    memset(&qs, 0, sizeof(qs));
    qs.Type = AVD_D3DKMT_QS_ADAPTER;
    qs.AdapterLuid = ctx->adapterLuid;
    if (ctx->fnQueryStatistics(&qs) < 0)
        return 0;
    *outNodeCount = qs.QueryResult.AdapterInfo.NodeCount;
    return 1;
}

static inline int AvdWddmQueryNodeMetadata(const AVD_WDDM_VIDEO_CTX *ctx,
                                           uint32_t nodeOrdinal,
                                           uint32_t *outEngineType,
                                           WCHAR outName[32])
{
    if (!ctx || !ctx->fnQueryAdapterInfo || !ctx->hAdapter)
        return 0;
    AVD_D3DKMT_NODEMETADATA meta;
    memset(&meta, 0, sizeof(meta));
    meta.NodeOrdinalAndAdapterIndex = nodeOrdinal & 0xffffu;

    AVD_D3DKMT_QUERYADAPTERINFO qai;
    memset(&qai, 0, sizeof(qai));
    qai.hAdapter = ctx->hAdapter;
    qai.Type = AVD_KMTQAITYPE_NODEMETADATA;
    qai.pPrivateDriverData = &meta;
    qai.PrivateDriverDataSize = (UINT)sizeof(meta);
    if (ctx->fnQueryAdapterInfo(&qai) < 0)
        return 0;
    if (outEngineType)
        *outEngineType = meta.EngineType;
    if (outName) {
        memcpy(outName, meta.FriendlyName, sizeof(meta.FriendlyName));
        outName[31] = L'\0';
    }
    return 1;
}

static inline int AvdWddmQueryNodeStats(const AVD_WDDM_VIDEO_CTX *ctx,
                                        uint32_t nodeOrdinal,
                                        AVD_WDDM_NODE_STATS *out)
{
    if (!ctx || !ctx->fnQueryStatistics || !ctx->hAdapter || !out)
        return 0;
    memset(out, 0, sizeof(*out));

    AVD_D3DKMT_QUERYSTATISTICS qs;
    memset(&qs, 0, sizeof(qs));
    qs.Type = AVD_D3DKMT_QS_NODE;
    qs.AdapterLuid = ctx->adapterLuid;
    qs.QueryNode.NodeId = nodeOrdinal;
    if (ctx->fnQueryStatistics(&qs) < 0)
        return 0;

    const uint8_t *g = qs.QueryResult.NodeInfo.GlobalRaw;
    const uint8_t *s = qs.QueryResult.NodeInfo.SystemRaw;

    memcpy(&out->globalRunningTime, g + 0u, sizeof(out->globalRunningTime));
    memcpy(&out->globalContextSwitch, g + 8u, sizeof(out->globalContextSwitch));
    memcpy(&out->systemRunningTime, s + 0u, sizeof(out->systemRunningTime));
    memcpy(&out->systemContextSwitch, s + 8u, sizeof(out->systemContextSwitch));

    for (uint32_t p = 0; p < 4u; ++p) {
        AVD_D3DKMT_QS_DMA_PKT_INFO gp, sp;
        memcpy(&gp, g + 140u + p * sizeof(gp), sizeof(gp));
        memcpy(&sp, s + 140u + p * sizeof(sp), sizeof(sp));
        out->globalPacketsSubmitted += gp.PacketSubmited;
        out->globalPacketsCompleted += gp.PacketCompleted;
        out->systemPacketsSubmitted += sp.PacketSubmited;
        out->systemPacketsCompleted += sp.PacketCompleted;
    }
    return 1;
}

#endif /* AVD_WDDM_UTIL_H_ */
