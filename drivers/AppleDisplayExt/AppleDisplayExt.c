/* SPDX-License-Identifier: MIT */
/* Jackson Sparks was here.. */
/*
 * AppleDisplayExt.c -- External DisplayPort (dcpext) KMDF driver for Apple Silicon.
 *
 * Drives external Display Coprocessors (dcpext / dcpext0..3) over RTKit + AFK/EPIC
 * (EP 0x23 disp0-service + EP 0x2a dcpdptx-port-epic:0 + firmware 27.x auxiliary
 * AFK endpoints), coordinating DP Alt Mode PHY/AUX/AUSPLL/DPXBAR state with
 * \Device\AppleTypeC and exposing scanout/mode IOCTLs for the IddCx indirect
 * display driver. Supports dynamic multi-port hot-swap across multiple dcpext
 * instances (e.g. T6030 dcpext0 on Ports 0/2 and dcpext1 on Port 1) while
 * sharing a single triple-buffered scanout backing pool.
 */

#include <ntddk.h>
#include <wdf.h>
#include <intrin.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <ntstrsafe.h>

#include "AppleAdtCore.h"
#include "AppleDisplayExtIoctl.h"
#include "../AppleTypeC/AppleTypeCIoctl.h"
#include "../AppleDisplay/AppleDisplayDartPlatform.h"
#include "../AppleRtkit/AppleAscCore.h"
#include "../AppleRtkit/AppleRtkitCore.h"
#include "../AppleRtkit/AppleRtkitRuntimeCore.h"
#include "../AppleRtkit/AppleAfkCore.h"
#include "../AppleRtkit/AppleAfkRuntimeCore.h"
#include "../AppleDcp/AppleDcpRtkitTransportCore.h"
#include "../AppleDcp/AppleDcpAfkTransportCore.h"
#include "../AppleDcp/AppleDcpServiceCore.h"
#include "../AppleDcp/AppleDcpIbootCore.h"
#include "../AppleDcp/AppleDcpIbootRuntimeCore.h"
#include "../AppleDcp/AppleDcpDptxCore.h"
#include "../AppleDcp/AppleDcpAvAudioCore.h"
#include "../../common/dcp/AppleDcpExtBridge.h"

#define DISPEXT_TAG 'txED'

#define DISPEXT_DEFAULT_MBOX_OFF    0x08000u
#define DISPEXT_HW_SOURCE_NONE      0u
#define DISPEXT_HW_SOURCE_PNP       1u
#define DISPEXT_HW_SOURCE_ADT       2u
#define DISPEXT_HW_SOURCE_FALLBACK  3u

/* T8142 (J813) fallback physical addresses when neither PnP _CRS nor live ADT resolves hardware */
#define T8142_DCPEXT0_COPROC_PA     UINT64_C(0x506e00000)
#define T8142_DCPEXT0_COPROC_SIZE   0x10000u
#define T8142_DCPEXT0_MBOX_OFF      DISPEXT_DEFAULT_MBOX_OFF
#define T8142_DART_DCPEXT0_PA       UINT64_C(0x506340000)
#define T8142_DART_DCPEXT0_SIZE     0x20000u
#define T8142_DART_DCPEXT0_SID      23u
#define T8142_DART_DISPEXT0_PA      UINT64_C(0x506300000)
#define T8142_DART_DISPEXT0_SIZE    0x0c000u
#define T8142_DART_DISPEXT0_SID     0u

#define T8142_DCPEXT1_COPROC_PA     UINT64_C(0x3aae00000)
#define T8142_DCPEXT1_COPROC_SIZE   0x10000u
#define T8142_DCPEXT1_MBOX_OFF      DISPEXT_DEFAULT_MBOX_OFF
#define T8142_DART_DCPEXT1_PA       UINT64_C(0x3aa340000)
#define T8142_DART_DCPEXT1_SIZE     0x20000u
#define T8142_DART_DCPEXT1_SID      23u
#define T8142_DART_DISPEXT1_PA      UINT64_C(0x3aa300000)
#define T8142_DART_DISPEXT1_SIZE    0x0c000u
#define T8142_DART_DISPEXT1_SID     0u

#define DISPEXT_EP_SYSTEM           0x20u
#define DISPEXT_EP_IBOOT            0x23u
#define DISPEXT_EP_DPTX_CTRL        0x24u
#define DISPEXT_EP_AV_LEGACY        0x29u
#define DISPEXT_EP_DPTX             0x2au
#define DISPEXT_EP_AV_AUDIO_V27     0x2bu
#define DISPEXT_EP_REMOTE_ALLOC     0x2du
#define DISPEXT_MAX_AUX_AFK         10u

#define DISPEXT_DART_PAGE_SIZE      0x4000u
#define DISPEXT_OOL_BUF_SIZE        0x4000u
/* The sink's audio formats come in one up-to-32 KiB reply. */
#define DISPEXT_AV_BUF_SIZE         0x10000u
#define DISPEXT_AV_MSG_SIZE         0x11000u
#define DISPEXT_AV_ELEMENTS_MAX     0x8000u
#define DISPEXT_AV_QUEUE_LEN        8u
#define DISPEXT_AV_REPLY_MAX        (ASI_DCP_AV_FRAG_BODY_MAX - 16u)
#define DISPEXT_AV_CALL_TIMEOUT_MS  3000ULL
#define DISPEXT_AV_SPACE_TIMEOUT_MS 5000ULL
#define DISPEXT_AV_REPLACE_MS       1000ULL
#define DISPEXT_AV_PROBE_TRIES      6u
#define DISPEXT_RBEP_SPACE_AVAILABLE 0xa7u
#define DISPEXT_RBEP_WAIT_FOR_SPACE  0xa8u
/* Triple-buffered scanout so a rapid animation burst never overwrites a live scanning buffer */
#define DISPEXT_FB_SIZE             (36u * 1024u * 1024u)
#define DISPEXT_FB_COUNT            3u

#define DISPEXT_ADT_MAX_SLOTS       4u
#define DISPEXT_ADT_MAX_RANGES      16u

/* Bringup step markers for telemetry */
#define STEP_NONE                   0u
#define STEP_MAP_MMIO               1u
#define STEP_ATTACH_DARTS           2u
#define STEP_RTKIT_BOOT             3u
#define STEP_START_AFK              4u
#define STEP_DISCOVER_SERVICES      5u
#define STEP_DPTX_CONNECT           6u
#define STEP_DPTX_REQUEST_DISP      7u
#define STEP_DPTX_SET_HPD           8u
#define STEP_IBOOT_SET_POWER        9u
#define STEP_IBOOT_WAIT_HPD         10u
#define STEP_IBOOT_GET_MODES        11u
#define STEP_IBOOT_SET_MODE         12u
#define STEP_ALLOC_FB               13u
#define STEP_INITIAL_SWAP           14u
#define STEP_STREAMING              15u

typedef struct _DISPEXT_DMA_BUF {
    uint8_t  *CpuVa;
    uint64_t *PhysPages;
    size_t    PageCount;
    size_t    Size;
    uint64_t  Iova;
    uint64_t  MappedLength;
    BOOLEAN   Mapped;
} DISPEXT_DMA_BUF;

typedef struct _DISPEXT_ADT_RANGE {
    uint64_t BusAddr;
    uint64_t ParentAddr;
    uint64_t Size;
} DISPEXT_ADT_RANGE;

typedef struct _DISPEXT_ADT_SLOT {
    BOOLEAN  HasCoproc;
    uint64_t CoprocBus;
    uint64_t CoprocSize;
    BOOLEAN  HasDcpDart;
    uint64_t DcpDartBus;
    uint64_t DcpDartSize;
    BOOLEAN  DcpDartIsT6000;
    BOOLEAN  DcpDartIsT8020;
    BOOLEAN  HasDcpSid;
    uint32_t DcpDartSid;
    BOOLEAN  HasDispDart;
    uint64_t DispDartBus;
    uint64_t DispDartSize;
    BOOLEAN  DispDartIsT6000;
    BOOLEAN  DispDartIsT8020;
    BOOLEAN  HasDispSid;
    uint32_t DispDartSid;
    uint32_t PowerGateId;
} DISPEXT_ADT_SLOT;

typedef struct _DISPEXT_ADT_SCAN {
    uint32_t          RangeCount;
    DISPEXT_ADT_RANGE Ranges[DISPEXT_ADT_MAX_RANGES];
    DISPEXT_ADT_SLOT  Slots[DISPEXT_ADT_MAX_SLOTS];
} DISPEXT_ADT_SCAN;

typedef struct _DISPEXT_RESOLVED_SLOT {
    BOOLEAN  Valid;
    uint64_t CoprocPa;
    uint64_t CoprocSize;
    uint64_t DcpDartPa;
    uint64_t DcpDartSize;
    uint64_t DispDartPa;
    uint64_t DispDartSize;
    BOOLEAN  DcpDartIsT6000;
    BOOLEAN  DispDartIsT6000;
    BOOLEAN  DcpDartIsT8020;
    BOOLEAN  DispDartIsT8020;
    BOOLEAN  HasDcpSid;
    uint32_t DcpDartSid;
    BOOLEAN  HasDispSid;
    uint32_t DispDartSid;
    uint32_t PmgrPsCount;
    uint64_t PmgrPsPas[APPLE_ADT_PMGR_MAX_CHAIN];
} DISPEXT_RESOLVED_SLOT;

struct _DISPEXT_CONTEXT;

typedef struct _DISPEXT_HEAD {
    struct _DISPEXT_CONTEXT *Ctx;
    uint32_t SlotIndex;
    uint32_t PortIndex;
    uint32_t State;

    /* Resolved hardware aperture & DART parameters */
    uint64_t CoprocPa;
    uint64_t DcpDartPa;
    uint64_t DispDartPa;
    uint32_t MboxOffset;
    uint32_t DcpDartSid;
    uint32_t DispDartSid;
    BOOLEAN  DcpDartIsT6000;
    BOOLEAN  DispDartIsT6000;
    BOOLEAN  DcpDartIsT8020;
    BOOLEAN  DispDartIsT8020;
    uint32_t HwSource;
    uint32_t PmgrPsCount;
    uint64_t PmgrPsPas[APPLE_ADT_PMGR_MAX_CHAIN];

    /* Mapped MMIO regions */
    PUCHAR CoprocBase;
    SIZE_T CoprocSize;
    PUCHAR DcpDartBase;
    SIZE_T DcpDartSize;
    PUCHAR DispDartBase;
    SIZE_T DispDartSize;

    /* DART platforms */
    APPLE_DISPLAY_DART_PLATFORM DcpDart;
    APPLE_DISPLAY_DART_PLATFORM DispDart;

    /* RTKit + AFK + iBoot runtimes */
    struct ntasi_asc_transport Asc;
    struct asi_dcp_rtkit_transport Rtkit;
    struct asi_dcp_afk_transport AfkSystem;
    struct asi_dcp_afk_transport AfkIboot;
    struct asi_dcp_afk_transport AfkDptxCtrl;
    struct asi_dcp_afk_transport AfkAvAudio;
    struct asi_dcp_afk_transport AfkDptx;
    struct asi_dcp_iboot_runtime Iboot;

    /* Auxiliary AFK service endpoints (firmware 27.x: 0x21..0x2b) */
    struct {
        uint8_t  Endpoint;
        BOOLEAN  Active;
        BOOLEAN  Started;
        uint16_t Seq;
        uint32_t RxCount;
        struct asi_dcp_afk_transport Afk;
    } AuxAfk[DISPEXT_MAX_AUX_AFK];
    uint32_t AuxAfkCount;
    uint16_t SysSeq;

    /* Diagnostic RX counters & headers */
    uint32_t SysRxCount;
    uint32_t CtrlRxCount;
    uint32_t DptxRxCount;
    uint64_t FirstDptxHdr;
    uint64_t FirstCtrlHdr;
    uint64_t RtkitEndpointsMask;

    /* EP 0x23 iBoot AFKV2 state */
    BOOLEAN  IbootAnnounced;
    BOOLEAN  IbootWireV2;
    uint32_t IbootChannel;
    uint16_t IbootSeq;
    uint8_t  IbootCmdId;
    DISPEXT_DMA_BUF IbootTxBuf;
    DISPEXT_DMA_BUF IbootRxBuf;
    BOOLEAN  IbootReplyReceived;
    uint32_t IbootReplyRetcode;
    uint32_t IbootReplyLen;

    /* EP 0x2a / 0x2c DPTX state */
    uint8_t  DptxEp;
    BOOLEAN  IsDp2Hdmi;
    BOOLEAN  DptxAnnounced;
    BOOLEAN  DptxWireV2;
    uint32_t DptxChannel;
    uint16_t DptxSeq;
    uint16_t CtrlSeq;
    uint8_t  DptxCmdId;
    DISPEXT_DMA_BUF DptxTxBuf;
    DISPEXT_DMA_BUF DptxRxBuf;
    BOOLEAN  DptxReplyReceived;
    uint32_t DptxReplyRetcode;
    uint32_t DptxReplyLen;
    uint8_t  DptxReplyData[256];

    /* Per-head DP link settings */
    uint32_t LinkRateEnum;    /* ASI_DCPDPTX_LINK_RATE_* */
    uint32_t LinkRateMbps;
    uint32_t ActiveLanes;
    uint32_t MaxLanes;
    uint8_t  DriveVolt[4];
    uint8_t  DrivePre[4];
    BOOLEAN  DownSpread;

    /* Per-head DART IOVA mappings of the shared Ctx->Fb[] backing pages */
    uint64_t FbIova[DISPEXT_FB_COUNT];
    BOOLEAN  FbMapped[DISPEXT_FB_COUNT];

    /* EP 0x29 (legacy / T6030 / T8142) or EP 0x2b (v27 desktop) AV Audio + AppleDpAudio bridge */
    uint8_t  AvAudioEp;
    uint32_t AvAudioRxCount;
    uint32_t AvAudioPlugCount;
    BOOLEAN  AvAudioEpStarted;
    BOOLEAN  AvAudioAnnounced;
    BOOLEAN  AvAudioWireV2;
    BOOLEAN  AvAudioNeedsProbe;
    BOOLEAN  AvAudioNeedsNotifyPlug;
    BOOLEAN  AvAudioNeedsNotifyUnplug;
    BOOLEAN  AvAudioOpen;
    BOOLEAN  AvAudioPrepared;
    BOOLEAN  AvAudioLinkRunning;
    BOOLEAN  AvAudioTerminating;
    uint32_t AvAudioProbeTries;
    ULONGLONG AvAudioNextProbeMs;
    uint32_t AvAudioChannel;
    uint16_t AvAudioSeq;
    uint8_t  AvAudioCmdId;
    DISPEXT_DMA_BUF AvAudioTxBuf;
    DISPEXT_DMA_BUF AvAudioRxBuf;
    BOOLEAN  AvAudioReplyReceived;
    uint32_t AvAudioReplyRetcode;
    uint32_t AvAudioReplyLen;

    /* Compact fragmented AV messages */
    uint8_t *AvMsgTx;
    uint8_t *AvMsgRx;
    struct asi_dcp_av_rx_msg AvRxMsg;
    BOOLEAN  AvAudioInline;
    BOOLEAN  AvAudioTxBusy;
    BOOLEAN  AvAudioTxBroken;
    BOOLEAN  AvAudioCallPending;
    uint16_t AvAudioCallIface;
    uint16_t AvAudioCallGroup;
    uint32_t AvAudioCallCommand;
    uint32_t AvAudioCallTag;
    uint32_t AvAudioTagCounter;
    uint32_t AvAudioAnnounceCount;
    uint16_t AvOpenQueue[DISPEXT_AV_QUEUE_LEN];
    uint32_t AvOpenQueued;
    uint16_t AvReplyIface;
    uint32_t AvReplyLen;
    uint8_t  AvReply[DISPEXT_AV_REPLY_MAX];

    /* AV Audio telemetry & link format */
    BOOLEAN  AvAudioTelemetryDirty;
    ULONGLONG AvAudioNextTelemetryMs;
    char     AvAudioWireName[ASI_DCP_AV_WIRE_NAME_LEN + 1u];
    uint32_t AvAudioBadFrames;
    uint32_t AvAudioLastCall;
    uint32_t AvAudioLastStatus;
    uint32_t AvAudioLastIoReturn;
    uint32_t AvAudioFwCalls;
    uint32_t AvAudioLastFwCall;
    uint32_t AvAudioElementsLen;
    uint32_t AvAudioElementsResult;
    struct asi_dcp_av_element_table AvElements;
    struct asi_dcp_av_sink_caps     AvCaps;
    uint32_t AvLinkChannels;
    uint32_t AvLinkBits;
    uint32_t AvLinkRate;
    uint32_t AvAudioLastLinkOp;
    uint32_t AvAudioLastLinkReply;
    uint32_t AvAudioQueryState;
    BOOLEAN  AvAudioUseCookie;
    uint8_t  AvLinkCookie[ASI_DCP_AV_COOKIE_SIZE_V27];
    uint8_t  AvLinkCookieLen;
} DISPEXT_HEAD, *PDISPEXT_HEAD;

typedef struct _DISPEXT_CONTEXT {
    WDFDEVICE Device;
    KMUTEX Lock;

    /* PnP _CRS memory descriptors captured in PrepareHardware (optional) */
    PHYSICAL_ADDRESS PnpMemPa[4];
    ULONG            PnpMemLen[4];
    ULONG            PnpMemCount;

    /* One-time live Aura EL2 ADT discovery cache */
    BOOLEAN               AdtScanned;
    uint32_t              ChipId;
    DISPEXT_RESOLVED_SLOT AdtSlots[DISPEXT_ADT_MAX_SLOTS];
    uint32_t              AdtValidSlotCount;

    /* Lazily-allocated per-dcpext hardware heads (indexed by dcpext slot 0..3) */
    PDISPEXT_HEAD Heads[DISPEXT_ADT_MAX_SLOTS];
    PDISPEXT_HEAD ActiveHead;
    uint32_t      PortIndex;

    /* Raw timing/color modes from active head's disp0-service */
    uint8_t  RawTimingModes[APPLE_DISPEXT_MAX_MODES][ASI_DCP_TIMING_MODE_SIZE];
    uint32_t TimingModeCount;
    uint8_t  RawColorModes[16][ASI_DCP_COLOR_MODE_SIZE];
    uint32_t ColorModeCount;
    uint32_t ActiveTimingIdx;
    uint32_t ActiveColorIdx;
    uint32_t LayerFmt;
    uint32_t LayerColorspace;
    uint32_t LayerEotf;
    uint32_t UseSetSurface;

    /* Shared triple-buffered linear BGRA scanout backing pages */
    DISPEXT_DMA_BUF Fb[DISPEXT_FB_COUNT];
    ULONGLONG FbSupersededUs[DISPEXT_FB_COUNT];
    uint32_t FrontFb;

    /* Background worker thread */
    PKTHREAD WorkerThread;
    KEVENT   StopEvent;
    KEVENT   ReconnectEvent;
    KEVENT   DisplayWakeEvent;
    volatile LONG Stopping;
    volatile LONG DisplayOff;
    PVOID    DisplayStateHandle;
    BOOLEAN  ParkedForSleep;      /* D0Exit to D3 stopped the worker; D0Entry restarts it */
    BOOLEAN  ParkedForHibernate;  /* D0Exit observed a hibernate or a Fast Startup shutdown */

    /* Public telemetry snapshot */
    APPLE_DISPEXT_STATUS Status;

    /* AppleDpAudio kernel-mode callback bridge (\Callback\AuroraDcpAvAudioV1) */
    PCALLBACK_OBJECT AvCallbackObj;
    PVOID            AvCallbackReg;
} DISPEXT_CONTEXT, *PDISPEXT_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DISPEXT_CONTEXT, DispExtGetContext)

/* -------------------------------------------------------------------------
 * Helpers: delays, cache maintenance, contiguous 16 KiB DMA allocation
 * ------------------------------------------------------------------------- */

static VOID DispExtSleepMs(_In_ ULONG Milliseconds)
{
    LARGE_INTEGER Interval;
    Interval.QuadPart = -((LONGLONG)Milliseconds * 10000LL);
    KeDelayExecutionThread(KernelMode, FALSE, &Interval);
}

static ULONGLONG DispExtNowMs(VOID)
{
    return (ULONGLONG)KeQueryInterruptTime() / 10000ULL;
}

static ULONGLONG DispExtNowUs(VOID)
{
    ULONG64 Qpc = 0ULL;
    return (ULONGLONG)KeQueryInterruptTimePrecise(&Qpc) / 10ULL;
}

static __forceinline VOID DispExtDrainWriteCombine(VOID)
{
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

/* Wait (without holding Ctx->Lock) until Fb[Back] has been off active scanout
 * for at least one full display refresh period after being superseded. Under
 * triple buffering, steady 60/120 Hz pacing incurs zero wait; only bursts that
 * queue 3+ frames inside a single VSync wait briefly to avoid mid-scanout tear. */
static NTSTATUS DispExtWaitBackBufferRetiredLocked(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _Out_ uint32_t *OutBack)
{
    for (;;) {
        uint32_t Back;
        ULONGLONG SupersededUs;
        ULONGLONG NowUs;
        ULONGLONG FrameUs;
        ULONGLONG SafeRetireUs;

        if (Ctx->Status.State != APPLE_DISPEXT_STATE_STREAMING || Ctx->ActiveHead == NULL) {
            return STATUS_DEVICE_NOT_READY;
        }
        Back = (Ctx->FrontFb + 1u) % DISPEXT_FB_COUNT;
        SupersededUs = Ctx->FbSupersededUs[Back];
        if (SupersededUs == 0ULL) {
            *OutBack = Back;
            return STATUS_SUCCESS;
        }
        FrameUs = (Ctx->Status.ActiveFps >= 24u && Ctx->Status.ActiveFps <= 240u)
                      ? (1000000ULL / (ULONGLONG)Ctx->Status.ActiveFps)
                      : 16667ULL;
        SafeRetireUs = FrameUs + 1000ULL;
        NowUs = DispExtNowUs();
        if (NowUs >= SupersededUs && (NowUs - SupersededUs) >= SafeRetireUs) {
            *OutBack = Back;
            return STATUS_SUCCESS;
        }
        {
            ULONGLONG RemUs = (NowUs >= SupersededUs) ? (SafeRetireUs - (NowUs - SupersededUs)) : SafeRetireUs;
            LARGE_INTEGER WaitInt;
            LARGE_INTEGER LockTmo;
            if (RemUs > 25000ULL) RemUs = 25000ULL;
            if (RemUs < 250ULL)   RemUs = 250ULL;
            KeReleaseMutex(&Ctx->Lock, FALSE);
            WaitInt.QuadPart = -((LONGLONG)RemUs * 10LL);
            KeDelayExecutionThread(KernelMode, FALSE, &WaitInt);
            LockTmo.QuadPart = -(5000LL * 10000LL);
            if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
                return STATUS_DEVICE_BUSY;
            }
        }
    }
}

static uint32_t DispExtRateEnumToMbps(uint32_t RateEnum)
{
    switch (RateEnum) {
    case ASI_DCPDPTX_LINK_RATE_RBR:  return 1620u;
    case ASI_DCPDPTX_LINK_RATE_HBR:  return 2700u;
    case ASI_DCPDPTX_LINK_RATE_HBR2: return 5400u;
    case ASI_DCPDPTX_LINK_RATE_HBR3: return 8100u;
    default:                         return 0u;
    }
}

static uint32_t DispExtMbpsToRateEnum(uint32_t Mbps)
{
    if (Mbps >= 8100u) return ASI_DCPDPTX_LINK_RATE_HBR3;
    if (Mbps >= 5400u) return ASI_DCPDPTX_LINK_RATE_HBR2;
    if (Mbps >= 2700u) return ASI_DCPDPTX_LINK_RATE_HBR;
    if (Mbps >= 1620u) return ASI_DCPDPTX_LINK_RATE_RBR;
    return ASI_DCPDPTX_LINK_RATE_HBR2;
}

static int DispExtAllocContigPages(
    _In_ size_t Size,
    _In_ MEMORY_CACHING_TYPE CacheType,
    _Out_ uint8_t **OutCpuVa,
    _Out_ uint64_t **OutPhysPages,
    _Out_ size_t *OutPageCount,
    _Out_ size_t *OutRoundedSize)
{
    PHYSICAL_ADDRESS Low = { 0 };
    PHYSICAL_ADDRESS High;
    PHYSICAL_ADDRESS Boundary = { 0 };
    size_t Rounded;
    size_t AllocSize;
    size_t Pages;
    uint8_t *RawVa;
    uint8_t *AlignedVa;
    uint64_t *PhysArr;
    uint64_t RawPa;
    uint64_t AlignedPa;
    size_t Offset;
    size_t i;

    High.QuadPart = -1LL;
    Rounded = (Size + DISPEXT_DART_PAGE_SIZE - 1u) & ~((size_t)DISPEXT_DART_PAGE_SIZE - 1u);
    if (Rounded == 0) {
        Rounded = DISPEXT_DART_PAGE_SIZE;
    }
    Pages = Rounded / DISPEXT_DART_PAGE_SIZE;
    /* Over-allocate by 16 KiB so we can always align physical address to 16 KiB DART page boundary */
    AllocSize = Rounded + DISPEXT_DART_PAGE_SIZE;

    RawVa = (uint8_t *)MmAllocateContiguousMemorySpecifyCache(
        AllocSize, Low, High, Boundary, CacheType);
    if (RawVa == NULL) {
        return -1;
    }
    RtlZeroMemory(RawVa, AllocSize);

    RawPa = (uint64_t)MmGetPhysicalAddress(RawVa).QuadPart;
    AlignedPa = (RawPa + DISPEXT_DART_PAGE_SIZE - 1u) & ~((uint64_t)DISPEXT_DART_PAGE_SIZE - 1u);
    Offset = (size_t)(AlignedPa - RawPa);
    AlignedVa = RawVa + Offset;

    /* Store RawVa at PhysArr[Pages] so Free can recover it if needed */
    PhysArr = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, (Pages + 1u) * sizeof(uint64_t), DISPEXT_TAG);
    if (PhysArr == NULL) {
        MmFreeContiguousMemory(RawVa);
        return -1;
    }

    for (i = 0; i < Pages; i++) {
        PhysArr[i] = AlignedPa + (uint64_t)i * DISPEXT_DART_PAGE_SIZE;
    }
    PhysArr[Pages] = (uint64_t)(uintptr_t)RawVa;

    *OutCpuVa = AlignedVa;
    *OutPhysPages = PhysArr;
    *OutPageCount = Pages;
    *OutRoundedSize = Rounded;
    return 0;
}

static VOID DispExtFreeContigPages(
    _In_opt_ uint8_t *CpuVa,
    _In_opt_ uint64_t *PhysPages,
    _In_ size_t PageCount)
{
    uint8_t *RawVa = CpuVa;
    if (PhysPages != NULL) {
        if (PageCount > 0 && PhysPages[PageCount] != 0) {
            RawVa = (uint8_t *)(uintptr_t)PhysPages[PageCount];
        }
        ExFreePoolWithTag(PhysPages, DISPEXT_TAG);
    }
    if (RawVa != NULL) {
        MmFreeContiguousMemory(RawVa);
    }
}

static NTSTATUS DispExtAllocAndMapDmaBuf(
    _Inout_ struct ntasi_dart_handoff_runtime *Dart,
    _In_ size_t Size,
    _In_ MEMORY_CACHING_TYPE CacheType,
    _Inout_ DISPEXT_DMA_BUF *Buf)
{
    int rc;
    if (Buf->CpuVa != NULL && Buf->PhysPages != NULL && Buf->Size >= Size) {
        /* Reuse backing pages kept across cold S4 sleep instead of leaking them. */
        if (Buf->Mapped)
            return STATUS_SUCCESS;
        RtlZeroMemory(Buf->CpuVa, Buf->Size);
        rc = ntasi_dart_handoff_map_pages(
            Dart, Buf->PhysPages, Buf->PageCount, &Buf->Iova);
        if (rc != 0) {
            Buf->Iova = 0u;
            Buf->MappedLength = 0u;
            return STATUS_UNSUCCESSFUL;
        }
        Buf->MappedLength = Buf->Size;
        Buf->Mapped = TRUE;
        return STATUS_SUCCESS;
    }
    RtlZeroMemory(Buf, sizeof(*Buf));
    if (DispExtAllocContigPages(Size, CacheType, &Buf->CpuVa, &Buf->PhysPages,
                                &Buf->PageCount, &Buf->Size) != 0) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    rc = ntasi_dart_handoff_map_pages(
        Dart, Buf->PhysPages, Buf->PageCount, &Buf->Iova);
    Buf->MappedLength = Buf->Size;
    if (rc != 0) {
        DispExtFreeContigPages(Buf->CpuVa, Buf->PhysPages, Buf->PageCount);
        RtlZeroMemory(Buf, sizeof(*Buf));
        return STATUS_UNSUCCESSFUL;
    }
    Buf->Mapped = TRUE;
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * Kernel-to-kernel IOCTL client for \Device\AppleTypeC
 * ------------------------------------------------------------------------- */

static NTSTATUS DispExtCallTypeCIoctl(
    _In_ ULONG IoControlCode,
    _In_reads_bytes_opt_(InLen) PVOID InBuf,
    _In_ ULONG InLen,
    _Out_writes_bytes_opt_(OutLen) PVOID OutBuf,
    _In_ ULONG OutLen)
{
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Attr;
    IO_STATUS_BLOCK Iosb;
    HANDLE Handle = NULL;
    NTSTATUS Status;

    RtlInitUnicodeString(&Name, APPLE_TYPEC_NT_DEVICE_NAME);
    InitializeObjectAttributes(&Attr, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    Status = ZwCreateFile(
        &Handle,
        GENERIC_READ | GENERIC_WRITE,
        &Attr,
        &Iosb,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_OPEN,
        FILE_SYNCHRONOUS_IO_NONALERT,
        NULL,
        0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    RtlZeroMemory(&Iosb, sizeof(Iosb));
    Status = ZwDeviceIoControlFile(
        Handle,
        NULL,
        NULL,
        NULL,
        &Iosb,
        IoControlCode,
        InBuf,
        InLen,
        OutBuf,
        OutLen);

    ZwClose(Handle);
    return Status;
}

/* -------------------------------------------------------------------------
 * ASC / RTKit / AFK / iBoot callbacks (Opaque = PDISPEXT_HEAD)
 * ------------------------------------------------------------------------- */

static uint32_t DispExtAscCpuRead32(void *Opaque, uint32_t Offset)
{
    PDISPEXT_HEAD Head = (PDISPEXT_HEAD)Opaque;
    return READ_REGISTER_ULONG((volatile ULONG *)(Head->CoprocBase + Offset));
}

static void DispExtAscCpuWrite32(void *Opaque, uint32_t Offset, uint32_t Value)
{
    PDISPEXT_HEAD Head = (PDISPEXT_HEAD)Opaque;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Head->CoprocBase + Offset), Value);
}

static uint32_t DispExtAscMboxRead32(void *Opaque, uint32_t Offset)
{
    PDISPEXT_HEAD Head = (PDISPEXT_HEAD)Opaque;
    uint32_t Val = READ_REGISTER_ULONG((volatile ULONG *)(Head->CoprocBase + Head->MboxOffset + Offset));
    if (Offset == NTASI_ASC_MBOX_I2A_CONTROL && (Val & NTASI_ASC_MBOX_CONTROL_EMPTY) != 0u) {
        KeStallExecutionProcessor(5u);
    }
    return Val;
}

static uint64_t DispExtAscMboxRead64(void *Opaque, uint32_t Offset)
{
    PDISPEXT_HEAD Head = (PDISPEXT_HEAD)Opaque;
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(Head->CoprocBase + Head->MboxOffset + Offset));
}

static void DispExtAscMboxWrite64(void *Opaque, uint32_t Offset, uint64_t Value)
{
    PDISPEXT_HEAD Head = (PDISPEXT_HEAD)Opaque;
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Head->CoprocBase + Head->MboxOffset + Offset), Value);
}

static void DispExtAscMboxWritePair(void *Opaque, uint32_t Offset, uint64_t Lo, uint64_t Hi)
{
    PDISPEXT_HEAD Head = (PDISPEXT_HEAD)Opaque;
    PUCHAR Base = Head->CoprocBase + Head->MboxOffset + Offset;
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)Base, Lo);
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Base + 8u), Hi);
}

static void DispExtAscService(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(10u);
}

static int DispExtRtkitAllocPages(
    void *Opaque, uint8_t Endpoint, size_t Size, size_t Alignment,
    struct asi_dcp_rtkit_page_allocation *Alloc)
{
    uint8_t *Va = NULL;
    uint64_t *Phys = NULL;
    size_t Pages = 0, Rounded = 0;
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Endpoint);
    UNREFERENCED_PARAMETER(Alignment);

    if (DispExtAllocContigPages(Size, MmNonCached, &Va, &Phys, &Pages, &Rounded) != 0) {
        return -1;
    }
    Alloc->cpu_address = Va;
    Alloc->size = Rounded;
    Alloc->physical_pages = Phys;
    Alloc->page_count = Pages;
    Alloc->cookie = Phys;
    return 0;
}

static void DispExtRtkitReleasePages(
    void *Opaque, uint8_t Endpoint,
    struct asi_dcp_rtkit_page_allocation *Alloc)
{
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Endpoint);
    DispExtFreeContigPages(Alloc->cpu_address, (uint64_t *)Alloc->cookie, Alloc->page_count);
    RtlZeroMemory(Alloc, sizeof(*Alloc));
}

static void DispExtRtkitCrashed(
    void *Opaque, const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    PDISPEXT_HEAD Head = (PDISPEXT_HEAD)Opaque;
    UNREFERENCED_PARAMETER(Crashlog);
    Head->State = APPLE_DISPEXT_STATE_ERROR;
    Head->AvAudioAnnounced = FALSE;
    Head->AvAudioNeedsNotifyUnplug = TRUE;
    if (Head->Ctx != NULL && Head->Ctx->ActiveHead == Head) {
        Head->Ctx->Status.State = APPLE_DISPEXT_STATE_ERROR;
        Head->Ctx->Status.LastError = -999;
    }
    KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "AppleDisplayExt: dcpext%u CRASHED!\n", Head->SlotIndex));
}

static int DispExtAfkAllocPages(
    void *Opaque, size_t Size, size_t Alignment,
    struct asi_dcp_afk_page_allocation *Alloc)
{
    uint8_t *Va = NULL;
    uint64_t *Phys = NULL;
    size_t Pages = 0, Rounded = 0;
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Alignment);

    if (DispExtAllocContigPages(Size, MmNonCached, &Va, &Phys, &Pages, &Rounded) != 0) {
        return -1;
    }
    Alloc->cpu_address = Va;
    Alloc->size = Rounded;
    Alloc->physical_pages = Phys;
    Alloc->page_count = Pages;
    Alloc->cookie = Phys;
    return 0;
}

static void DispExtAfkReleasePages(
    void *Opaque, struct asi_dcp_afk_page_allocation *Alloc)
{
    UNREFERENCED_PARAMETER(Opaque);
    DispExtFreeContigPages(Alloc->cpu_address, (uint64_t *)Alloc->cookie, Alloc->page_count);
    RtlZeroMemory(Alloc, sizeof(*Alloc));
}

static int DispExtAfkSend(void *Opaque, uint8_t Endpoint, uint64_t Payload)
{
    PDISPEXT_HEAD Head = (PDISPEXT_HEAD)Opaque;
    return ntasi_rtkit_runtime_send_application(&Head->Rtkit.rtkit, Endpoint, Payload);
}

static void DispExtMemoryBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

static int DispExtIbootAllocPages(
    void *Opaque, size_t Size, size_t Alignment,
    struct asi_dcp_iboot_page_allocation *Alloc)
{
    uint8_t *Va = NULL;
    uint64_t *Phys = NULL;
    size_t Pages = 0, Rounded = 0;
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Alignment);

    if (DispExtAllocContigPages(Size, MmNonCached, &Va, &Phys, &Pages, &Rounded) != 0) {
        return -1;
    }
    Alloc->cpu_address = Va;
    Alloc->size = Rounded;
    Alloc->physical_pages = Phys;
    Alloc->page_count = Pages;
    Alloc->cookie = Phys;
    return 0;
}

static void DispExtIbootReleasePages(
    void *Opaque, struct asi_dcp_iboot_page_allocation *Alloc)
{
    UNREFERENCED_PARAMETER(Opaque);
    DispExtFreeContigPages(Alloc->cpu_address, (uint64_t *)Alloc->cookie, Alloc->page_count);
    RtlZeroMemory(Alloc, sizeof(*Alloc));
}

/* Forward declaration for pump */
static int DispExtPumpOnce(void *Opaque);

/* -------------------------------------------------------------------------
 * AFKV2 (Firmware 27.x) minimal wire codec (MIT)
 * ------------------------------------------------------------------------- */

#define DISPEXT_AFKV2_HDR_SIZE      24u
#define DISPEXT_AFKV2_CMD_SIZE      8u
#define DISPEXT_AFKV2_OOB_SIZE      24u
#define DISPEXT_AFKV2_CAT_REPORT    0u
#define DISPEXT_AFKV2_CAT_COMMAND   1u
#define DISPEXT_AFKV2_CAT_RESPONSE  2u
#define DISPEXT_AFKV2_TYPE_ANNOUNCE 0x11u
#define DISPEXT_AFKV2_TYPE_OPEN     0x12u
#define DISPEXT_AFKV2_TYPE_STD_SVC  0xc0u

typedef struct _DISPEXT_AFKV2_FRAME {
    uint8_t  Seq;
    uint16_t Iface;
    uint64_t Token;
    uint8_t  Type;
    uint8_t  Category;
    uint16_t Flags;
    const uint8_t *Payload;
    size_t   PayloadSize;
} DISPEXT_AFKV2_FRAME;

static uint16_t DispExtGet16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t DispExtGet32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t DispExtGet64(const uint8_t *p) { return (uint64_t)DispExtGet32(p) | ((uint64_t)DispExtGet32(p + 4) << 32); }
static void DispExtPut16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void DispExtPut32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void DispExtPut64(uint8_t *p, uint64_t v) { DispExtPut32(p, (uint32_t)v); DispExtPut32(p + 4, (uint32_t)(v >> 32)); }

static BOOLEAN DispExtAfkV2DecodeFrame(const uint8_t *Buf, size_t Size, DISPEXT_AFKV2_FRAME *Out)
{
    uint32_t Len;
    if (Buf == NULL || Out == NULL || Size < DISPEXT_AFKV2_HDR_SIZE) return FALSE;
    Len = DispExtGet32(Buf + 4u);
    if (Len < 16u || Len > Size - 8u || Buf[17] > DISPEXT_AFKV2_CAT_RESPONSE) return FALSE;
    Out->Seq = Buf[0];
    Out->Iface = DispExtGet16(Buf + 2u);
    Out->Token = DispExtGet64(Buf + 8u);
    Out->Type = Buf[16];
    Out->Category = Buf[17];
    Out->Flags = DispExtGet16(Buf + 18u);
    Out->Payload = Buf + DISPEXT_AFKV2_HDR_SIZE;
    Out->PayloadSize = (size_t)(Len - 16u);
    return TRUE;
}

static size_t DispExtAfkV2EncodeFrame(
    uint8_t *Out, size_t Cap, uint8_t Seq, uint16_t Iface, uint64_t Token,
    uint8_t Type, uint8_t Category, uint16_t Flags,
    const void *Payload, size_t PayloadSize)
{
    if (Cap < DISPEXT_AFKV2_HDR_SIZE + PayloadSize) return 0;
    if (PayloadSize > 0 && Payload != NULL) {
        RtlMoveMemory(Out + DISPEXT_AFKV2_HDR_SIZE, Payload, PayloadSize);
    }
    RtlZeroMemory(Out, DISPEXT_AFKV2_HDR_SIZE);
    Out[0] = Seq;
    DispExtPut16(Out + 2u, Iface);
    DispExtPut32(Out + 4u, (uint32_t)(PayloadSize + 16u));
    DispExtPut64(Out + 8u, Token);
    Out[16] = Type;
    Out[17] = Category;
    DispExtPut16(Out + 18u, Flags);
    return DISPEXT_AFKV2_HDR_SIZE + PayloadSize;
}

static VOID DispExtAfkV2SendOpen(
    struct asi_dcp_afk_transport *Afk, uint16_t *SeqPtr, uint16_t Iface)
{
    uint8_t Buf[DISPEXT_AFKV2_HDR_SIZE];
    size_t Len = DispExtAfkV2EncodeFrame(
        Buf, sizeof(Buf), (uint8_t)((*SeqPtr)++), Iface, 0ULL,
        DISPEXT_AFKV2_TYPE_OPEN, DISPEXT_AFKV2_CAT_REPORT, 1u, NULL, 0u);
    if (Len > 0) {
        (void)asi_dcp_afk_transport_tx(Afk, 0u, 0u, Buf, (uint32_t)Len);
    }
}

/* Reject unsupported firmware->AP AFKv2 peer commands with kIOReturnUnsupported
 * so firmware service threads never deadlock waiting for a reply. */
static BOOLEAN DispExtAfkV2RejectCmd(
    struct asi_dcp_afk_transport *Afk,
    uint16_t *SeqPtr,
    const DISPEXT_AFKV2_FRAME *Frame)
{
    uint8_t RejPay[DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE];
    uint8_t RejBuf[DISPEXT_AFKV2_HDR_SIZE + sizeof(RejPay)];
    uint8_t Flags;
    uint8_t CmdId;
    size_t PayLen;
    size_t RejLen;

    if (Frame->Category != DISPEXT_AFKV2_CAT_COMMAND ||
        Frame->Iface == 0u ||
        Frame->Payload == NULL ||
        Frame->PayloadSize < DISPEXT_AFKV2_CMD_SIZE) {
        return FALSE;
    }
    Flags = Frame->Payload[0];
    CmdId = Frame->Payload[1];
    if ((Flags & ~1u) != 0u) {
        return FALSE;
    }
    if ((Flags & 1u) != 0u &&
        Frame->PayloadSize < DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE) {
        return FALSE;
    }
    RtlZeroMemory(RejPay, sizeof(RejPay));
    RejPay[0] = Flags;
    RejPay[1] = CmdId;
    DispExtPut32(RejPay + 4u, 0xE00002C7u); /* kIOReturnUnsupported */
    PayLen = DISPEXT_AFKV2_CMD_SIZE;
    if ((Flags & 1u) != 0u) {
        RtlCopyMemory(RejPay + 8u, Frame->Payload + 8u, 16u);
        PayLen += DISPEXT_AFKV2_OOB_SIZE;
    }
    RejLen = DispExtAfkV2EncodeFrame(
        RejBuf, sizeof(RejBuf), (uint8_t)((*SeqPtr)++), Frame->Iface,
        Frame->Token, Frame->Type, DISPEXT_AFKV2_CAT_RESPONSE, 0u,
        RejPay, PayLen);
    if (RejLen > 0u) {
        (void)asi_dcp_afk_transport_tx(Afk, 0u, 0u, RejBuf, (uint32_t)RejLen);
        return TRUE;
    }
    return FALSE;
}

/* -------------------------------------------------------------------------
 * EP 0x2a (dcpdptx-port-epic:0) AP callback handler + service call client
 * ------------------------------------------------------------------------- */

static VOID DispExtHandleDptxApCall(
    _Inout_ PDISPEXT_HEAD Head,
    _In_ uint32_t Channel,
    _In_ uint16_t SubSeq,
    _In_ BOOLEAN IsV2,
    _In_ uint64_t V2Token,
    _In_ uint8_t V2CmdId,
    _In_reads_bytes_(PayloadLen) const uint8_t *Payload,
    _In_ size_t PayloadLen)
{
    PDISPEXT_CONTEXT Ctx = Head->Ctx;
    uint32_t Unk0 = 0, Unk1 = 0, CallType = 0, CallLen = 0, CallMagic = 0;
    uint16_t Group = 0;
    const uint8_t *CallBody;
    size_t CallBodyLen;
    uint8_t ReplyBody[256];
    size_t ReplyBodyLen;
    uint8_t ReplyPayload[384];
    size_t ReplyPayloadLen = 0;
    uint8_t AckBuf[512];
    size_t AckLen = 0;
    uint32_t RateEnum = 0;
    APPLE_TYPEC_DP_STATE_REQUEST StateReq;
    APPLE_TYPEC_DP_STATE_RESPONSE StateResp;
    APPLE_TYPEC_DP_RATE_REQUEST RateReq;
    APPLE_TYPEC_DP_DRIVE_REQUEST DriveReq;
    APPLE_TYPEC_DP_XBAR_REQUEST XbarReq;
    NTSTATUS St;

    if (IsV2) {
        if (PayloadLen < 64u) {
            return;
        }
        Group = DispExtGet16(Payload + 2u);
        CallType = DispExtGet32(Payload + 4u);
        CallLen = DispExtGet32(Payload + 8u);
        CallMagic = DispExtGet32(Payload + 12u);
        if (CallMagic != ASI_DCPDPTX_SVC_CALL_MAGIC) {
            return;
        }
        CallBody = Payload + 64u;
        CallBodyLen = PayloadLen - 64u;
    } else {
        if (PayloadLen < ASI_DCPDPTX_APCALL_HDR_SIZE) {
            return;
        }
        if (asi_dcpdptx_apcall_hdr_parse(Payload, &Unk0, &Unk1, &CallType, &CallLen, &CallMagic) != ASI_DCPDPTX_OK) {
            return;
        }
        CallBody = Payload + ASI_DCPDPTX_APCALL_HDR_SIZE;
        CallBodyLen = PayloadLen - ASI_DCPDPTX_APCALL_HDR_SIZE;
    }

    if (Ctx != NULL) {
        Ctx->Status.DptxApCallCount++;
    }
    if (CallLen > sizeof(ReplyBody)) {
        CallLen = sizeof(ReplyBody);
    }

    /* Default: echo request body with retcode=0 */
    RtlZeroMemory(ReplyBody, sizeof(ReplyBody));
    ReplyBodyLen = (CallLen > 0) ? CallLen : CallBodyLen;
    if (ReplyBodyLen > sizeof(ReplyBody)) {
        ReplyBodyLen = sizeof(ReplyBody);
    }
    if (CallBodyLen > 0 && ReplyBodyLen > 0) {
        size_t CopyLen = (CallBodyLen < ReplyBodyLen) ? CallBodyLen : ReplyBodyLen;
        RtlCopyMemory(ReplyBody, CallBody, CopyLen);
    }
    if (ReplyBodyLen >= 4u) {
        RtlZeroMemory(ReplyBody, 4u);
    }

    KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplayExt: dcpext%u port%u DPTX AP call type=%u len=%u bodyLen=%Iu\n",
               Head->SlotIndex, Head->PortIndex, CallType, CallLen, CallBodyLen));

    /* Firmware 27 on EP 0x2c (desktop v27) group 1, commands 3 and 4: link records carrying
     * firmware pointers, not drive settings (Aura dptx_port_ep.c dptxport_call_v27).
     * On EP 0x2a (T6030/T8142/AFKv2), group 1 commands 3 and 4 ARE SET/GET_DRIVE_SETTINGS
     * and must fall through to the drive-settings handlers below. */
    if (IsV2 && Head->DptxEp == 0x2cu && Group == 1u && (CallType == 3u || CallType == 4u)) {
        size_t ResultOff = (CallType == 3u) ? 0u : 16u;
        if (CallBodyLen > 0u && ReplyBodyLen > 0u) {
            size_t CopyLen = (CallBodyLen < ReplyBodyLen) ? CallBodyLen : ReplyBodyLen;
            RtlCopyMemory(ReplyBody, CallBody, CopyLen);
        }
        if (ReplyBodyLen >= ResultOff + 4u) {
            RtlZeroMemory(ReplyBody + ResultOff, 4u);
        }
        if (ReplyBodyLen > 32u) {
            RtlZeroMemory(ReplyBody + 32u, ReplyBodyLen - 32u);
        }
        goto SendReply;
    }

    /* Firmware 27 (AFKv2): bit 0 of Group flags variable-length payload on the same call table. */
    uint16_t EffGroup = IsV2 ? (uint16_t)(Group & ~1u) : Group;

    if (EffGroup == 0u) switch (CallType) {
    case ASI_DCPDPTX_APCALL_ACTIVATE:
        RtlZeroMemory(Head->DriveVolt, sizeof(Head->DriveVolt));
        RtlZeroMemory(Head->DrivePre, sizeof(Head->DrivePre));
        RtlZeroMemory(&StateReq, sizeof(StateReq));
        RtlZeroMemory(&StateResp, sizeof(StateResp));
        StateReq.PortIndex = Head->PortIndex;
        St = DispExtCallTypeCIoctl(
            IOCTL_APPLE_TYPEC_DP_GET_STATE,
            &StateReq, sizeof(StateReq),
            &StateResp, sizeof(StateResp));
        if (NT_SUCCESS(St)) {
            Head->MaxLanes = (StateResp.MaxLanes >= 2u && StateResp.MaxLanes <= 4u) ? StateResp.MaxLanes : 2u;
            Head->ActiveLanes = Head->MaxLanes;
            if (StateResp.LinkRateMbps != 0u) {
                Head->LinkRateMbps = StateResp.LinkRateMbps;
                Head->LinkRateEnum = DispExtMbpsToRateEnum(StateResp.LinkRateMbps);
            }
        }
        /* Bring up DPXBAR + AUX + AUSPLL at initial rate */
        RtlZeroMemory(&RateReq, sizeof(RateReq));
        RateReq.PortIndex = Head->PortIndex;
        RateReq.LinkRateMbps = (Head->LinkRateMbps != 0u) ? Head->LinkRateMbps : 5400u;
        RateReq.BringXbarUp = 1u;
        if (Ctx != NULL && Ctx->ActiveHead == Head) {
            Ctx->Status.LinkRateMbps = RateReq.LinkRateMbps;
            Ctx->Status.ActiveLanes  = Head->ActiveLanes ? Head->ActiveLanes : (Head->MaxLanes ? Head->MaxLanes : 2u);
        }
        (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_SET_RATE, &RateReq, sizeof(RateReq), NULL, 0);
        break;

    case ASI_DCPDPTX_APCALL_DEACTIVATE:
        RtlZeroMemory(Head->DriveVolt, sizeof(Head->DriveVolt));
        RtlZeroMemory(Head->DrivePre, sizeof(Head->DrivePre));
        RtlZeroMemory(&XbarReq, sizeof(XbarReq));
        XbarReq.PortIndex = Head->PortIndex;
        XbarReq.Up = 0u;
        (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_XBAR_LINK, &XbarReq, sizeof(XbarReq), NULL, 0);
        break;

    case ASI_DCPDPTX_APCALL_GET_MAX_DRIVE_SETTINGS:
        if (IsV2 && ReplyBodyLen >= 28u) {
            /* Firmware 27: {retcode=0 at +0, type=0 at +16, max_voltage=3 at +20, max_pre=3 at +24} */
            uint32_t Zero = 0u, MaxLvl = 3u;
            RtlZeroMemory(ReplyBody, ReplyBodyLen);
            RtlCopyMemory(ReplyBody + 16u, &Zero, 4u);
            RtlCopyMemory(ReplyBody + 20u, &MaxLvl, 4u);
            RtlCopyMemory(ReplyBody + 24u, &MaxLvl, 4u);
        } else if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_MAX_DRIVE_SETTINGS_SIZE) {
            asi_dcpdptx_apcall_max_drive_settings_pack(0u, 3u, 3u, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_MAX_DRIVE_SETTINGS_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_SET_DRIVE_SETTINGS:
        /* Firmware 27: count at +16, 12-byte {type, volt, pre} entries at +32; status=0 at +0 */
        if (CallBodyLen >= 32u) {
            uint32_t LaneCnt = 0;
            uint32_t i;
            RtlCopyMemory(&LaneCnt, CallBody + 16u, 4u);
            if (!IsV2 && LaneCnt == 0u) {
                LaneCnt = Head->ActiveLanes ? Head->ActiveLanes : 2u;
            }
            if (LaneCnt > 4u) LaneCnt = 4u;
            if (LaneCnt > 0u && CallBodyLen >= 32u + LaneCnt * 12u) {
                RtlZeroMemory(&DriveReq, sizeof(DriveReq));
                DriveReq.PortIndex = Head->PortIndex;
                DriveReq.LaneCount = LaneCnt;
                for (i = 0; i < LaneCnt; i++) {
                    uint32_t Volt = 0, Pre = 0;
                    RtlCopyMemory(&Volt, CallBody + 32u + i * 12u + 4u, 4u);
                    RtlCopyMemory(&Pre,  CallBody + 32u + i * 12u + 8u, 4u);
                    if (Volt > 3u) Volt = 3u;
                    if (Pre > 3u) Pre = 3u;
                    if (Volt + Pre > 3u) Pre = 3u - Volt;
                    Head->DriveVolt[i] = (uint8_t)Volt;
                    Head->DrivePre[i]  = (uint8_t)Pre;
                    DriveReq.Voltage[i] = (uint8_t)Volt;
                    DriveReq.PreEmph[i] = (uint8_t)Pre;
                }
                (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_SET_DRIVE, &DriveReq, sizeof(DriveReq), NULL, 0);
            }
            if (IsV2 && ReplyBodyLen >= 32u + LaneCnt * 12u) {
                RtlZeroMemory(ReplyBody, ReplyBodyLen);
                RtlCopyMemory(ReplyBody + 16u, &LaneCnt, 4u);
                for (i = 0; i < LaneCnt; i++) {
                    uint32_t Type = 0u;
                    uint32_t Volt = Head->DriveVolt[i];
                    uint32_t Pre  = Head->DrivePre[i];
                    RtlCopyMemory(ReplyBody + 32u + i * 12u + 0u, &Type, 4u);
                    RtlCopyMemory(ReplyBody + 32u + i * 12u + 4u, &Volt, 4u);
                    RtlCopyMemory(ReplyBody + 32u + i * 12u + 8u, &Pre,  4u);
                }
            }
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_DRIVE_SETTINGS:
        /* Firmware 27: count at +0 (preserved!), status=0 at +16, 12-byte entries at +32 */
        if (ReplyBodyLen >= 32u) {
            uint32_t LaneCnt = Head->ActiveLanes ? Head->ActiveLanes : 2u;
            uint32_t i;
            if (IsV2 && CallBodyLen >= 4u) {
                RtlCopyMemory(&LaneCnt, CallBody + 0u, 4u);
            }
            if (LaneCnt > 4u) LaneCnt = 4u;
            RtlZeroMemory(ReplyBody, ReplyBodyLen);
            RtlCopyMemory(ReplyBody + 0u, &LaneCnt, 4u);
            for (i = 0; i < LaneCnt && (32u + (i + 1u) * 12u) <= ReplyBodyLen; i++) {
                uint32_t Type = 0u;
                uint32_t Volt = Head->DriveVolt[i];
                uint32_t Pre  = Head->DrivePre[i];
                RtlCopyMemory(ReplyBody + 32u + i * 12u + 0u, &Type, 4u);
                RtlCopyMemory(ReplyBody + 32u + i * 12u + 4u, &Volt, 4u);
                RtlCopyMemory(ReplyBody + 32u + i * 12u + 8u, &Pre,  4u);
            }
        }
        break;

    case ASI_DCPDPTX_APCALL_WILL_CHANGE_LINK_CONFIG:
        RtlZeroMemory(&XbarReq, sizeof(XbarReq));
        XbarReq.PortIndex = Head->PortIndex;
        XbarReq.Up = 0u;
        (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_XBAR_LINK, &XbarReq, sizeof(XbarReq), NULL, 0);
        break;

    case ASI_DCPDPTX_APCALL_DID_CHANGE_LINK_CONFIG:
        DispExtSleepMs(10u);
        if (Head->LinkRateMbps != 0u) {
            RtlZeroMemory(&XbarReq, sizeof(XbarReq));
            XbarReq.PortIndex = Head->PortIndex;
            XbarReq.Up = 1u;
            (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_XBAR_LINK, &XbarReq, sizeof(XbarReq), NULL, 0);
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_MAX_LINK_RATE:
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_LINK_RATE_SIZE) {
            asi_dcpdptx_apcall_link_rate_pack(0u, ASI_DCPDPTX_LINK_RATE_HBR3, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_LINK_RATE_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_LINK_RATE:
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_LINK_RATE_SIZE) {
            asi_dcpdptx_apcall_link_rate_pack(0u, Head->LinkRateEnum, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_LINK_RATE_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_SET_LINK_RATE:
        if (CallBodyLen >= 17u) {
            RateEnum = (uint32_t)CallBody[16u];
            uint32_t Mbps = DispExtRateEnumToMbps(RateEnum);
            if (RateEnum == 0u || Mbps != 0u) {
                Head->LinkRateEnum = RateEnum;
                Head->LinkRateMbps = Mbps;
                if (Ctx != NULL && Ctx->ActiveHead == Head) {
                    Ctx->Status.LinkRateMbps = Mbps;
                }
                if (Mbps == 0u) {
                    RtlZeroMemory(&XbarReq, sizeof(XbarReq));
                    XbarReq.PortIndex = Head->PortIndex;
                    XbarReq.Up = 0u;
                    (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_XBAR_LINK, &XbarReq, sizeof(XbarReq), NULL, 0);
                }
                RtlZeroMemory(&RateReq, sizeof(RateReq));
                RateReq.PortIndex = Head->PortIndex;
                RateReq.LinkRateMbps = Mbps;
                RateReq.BringXbarUp = (Mbps != 0u) ? 1u : 0u;
                (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_SET_RATE, &RateReq, sizeof(RateReq), NULL, 0);
            }
        }
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_LINK_RATE_SIZE) {
            asi_dcpdptx_apcall_link_rate_pack(0u, Head->LinkRateEnum, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_LINK_RATE_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_MAX_LANE_COUNT:
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE) {
            asi_dcpdptx_apcall_lane_count_pack(0u, (uint64_t)(Head->MaxLanes ? Head->MaxLanes : 2u), ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_ACTIVE_LANE_COUNT:
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE) {
            asi_dcpdptx_apcall_lane_count_pack(0u, (uint64_t)Head->ActiveLanes, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_SET_ACTIVE_LANE_COUNT:
        if (CallBodyLen >= 20u) {
            uint32_t LaneCnt = 0u;
            RtlCopyMemory(&LaneCnt, CallBody + 16u, 4u);
            if (LaneCnt <= 4u && LaneCnt != 3u) {
                Head->ActiveLanes = LaneCnt;
                if (Ctx != NULL && Ctx->ActiveHead == Head) {
                    Ctx->Status.ActiveLanes = LaneCnt;
                }
            }
        }
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE) {
            asi_dcpdptx_apcall_lane_count_pack(0u, (uint64_t)Head->ActiveLanes, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_SUPPORTS_DOWN_SPREAD:
    case ASI_DCPDPTX_APCALL_GET_DOWN_SPREAD:
    case 26u: /* GetVirtualDeviceMode: physical display path */
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_SUPPORT_SIZE) {
            asi_dcpdptx_apcall_support_pack(0u, 0u, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_SUPPORT_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_SUPPORTS_LANE_MAPPING:
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_SUPPORT_SIZE) {
            asi_dcpdptx_apcall_support_pack(0u, 0u, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_SUPPORT_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_SUPPORTS_HPD:
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_SUPPORT_SIZE) {
            /* Behind a DP-to-HDMI converter, the AP reports HPD explicitly (Aura dptx_port_ep.c). */
            asi_dcpdptx_apcall_support_pack(0u, Head->IsDp2Hdmi ? 0u : 1u, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_SUPPORT_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_SET_TILED_DISPLAY_HINTS:
        if (IsV2 && CallBodyLen == 160u && ReplyBodyLen >= 160u) {
            /* Firmware 27 160-byte hints record: preserve hints[0] at +0, clear completion status at +0x90. */
            RtlCopyMemory(ReplyBody, CallBody, 160u);
            RtlZeroMemory(ReplyBody + 0x90u, 4u);
            ReplyBodyLen = 160u;
        } else if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_TILED_SIZE) {
            asi_dcpdptx_apcall_tiled_reply_pack(ASI_DCPDPTX_TILED_RETCODE_UNSUPPORTED, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_TILED_SIZE;
        }
        break;

    default:
        break;
    }

SendReply:
    if (IsV2) {
        uint8_t CmdReply[DISPEXT_AFKV2_CMD_SIZE + 64u + sizeof(ReplyBody)];
        size_t OutBodyLen = (CallLen > 0 && CallLen <= sizeof(ReplyBody)) ? CallLen : ReplyBodyLen;
        RtlZeroMemory(CmdReply, DISPEXT_AFKV2_CMD_SIZE + 64u + OutBodyLen);
        CmdReply[0] = 0u;
        CmdReply[1] = V2CmdId;
        DispExtPut32(CmdReply + 4u, 0u);
        RtlCopyMemory(CmdReply + DISPEXT_AFKV2_CMD_SIZE, Payload, 64u);
        DispExtPut32(CmdReply + DISPEXT_AFKV2_CMD_SIZE + 8u, (uint32_t)OutBodyLen);
        if (ReplyBodyLen > 0) {
            size_t CopyLen = (ReplyBodyLen < OutBodyLen) ? ReplyBodyLen : OutBodyLen;
            RtlCopyMemory(CmdReply + DISPEXT_AFKV2_CMD_SIZE + 64u, ReplyBody, CopyLen);
        }
        AckLen = DispExtAfkV2EncodeFrame(
            AckBuf, sizeof(AckBuf), (uint8_t)(Head->DptxSeq++), (uint16_t)Channel,
            V2Token, DISPEXT_AFKV2_TYPE_STD_SVC, DISPEXT_AFKV2_CAT_RESPONSE, 0u,
            CmdReply, DISPEXT_AFKV2_CMD_SIZE + 64u + OutBodyLen);
        if (AckLen > 0) {
            (void)asi_dcp_afk_transport_tx(&Head->AfkDptx, 0u, 0u, AckBuf, (uint32_t)AckLen);
        }
        return;
    }

    if (asi_dcpdptx_apcall_reply_payload_pack(
            Payload, ReplyBody, ReplyBodyLen,
            ReplyPayload, sizeof(ReplyPayload), &ReplyPayloadLen) != ASI_DCPDPTX_OK) {
        return;
    }

    if (asi_dcpdptx_notify_ack_pack(
            Head->DptxSeq++, SubSeq, ReplyPayload, ReplyPayloadLen,
            AckBuf, sizeof(AckBuf), &AckLen) != ASI_DCPDPTX_OK) {
        return;
    }

    (void)asi_dcp_afk_transport_tx(
        &Head->AfkDptx, Channel, NTASI_EPIC_TYPE_NOTIFY_ACK, AckBuf, (uint32_t)AckLen);
}

static VOID DispExtDrainSystemRx(_Inout_ PDISPEXT_HEAD Head)
{
    struct ntasi_afk_runtime_entry Entry;

    while (asi_dcp_afk_transport_rx_peek(&Head->AfkSystem, &Entry) == NTASI_AFK_RUNTIME_DATA_READY) {
        DISPEXT_AFKV2_FRAME Frame;
        Head->SysRxCount++;
        if (Entry.channel == 0u && Entry.type == 0u &&
            DispExtAfkV2DecodeFrame(Entry.payload, Entry.size, &Frame)) {
            if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
                Frame.Type == DISPEXT_AFKV2_TYPE_ANNOUNCE &&
                Frame.Iface != 0u) {
                DispExtAfkV2SendOpen(&Head->AfkSystem, &Head->SysSeq, Frame.Iface);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND) {
                (VOID)DispExtAfkV2RejectCmd(&Head->AfkSystem, &Head->SysSeq, &Frame);
            }
        }
        (void)asi_dcp_afk_transport_rx_ack(&Head->AfkSystem);
    }
}

static VOID DispExtDrainDptxCtrlRx(_Inout_ PDISPEXT_HEAD Head)
{
    struct ntasi_afk_runtime_entry Entry;

    while (asi_dcp_afk_transport_rx_peek(&Head->AfkDptxCtrl, &Entry) == NTASI_AFK_RUNTIME_DATA_READY) {
        DISPEXT_AFKV2_FRAME Frame;
        Head->CtrlRxCount++;
        if (DispExtAfkV2DecodeFrame(Entry.payload, Entry.size, &Frame)) {
            if (Head->FirstCtrlHdr == 0u) {
                Head->FirstCtrlHdr =
                    ((uint64_t)Frame.Iface << 48) |
                    ((uint64_t)Frame.Type << 40) |
                    ((uint64_t)Frame.Category << 32) |
                    (uint32_t)Frame.PayloadSize;
            }
            if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
                Frame.Type == DISPEXT_AFKV2_TYPE_ANNOUNCE &&
                Frame.Iface != 0u) {
                DispExtAfkV2SendOpen(&Head->AfkDptxCtrl, &Head->CtrlSeq, Frame.Iface);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND) {
                (VOID)DispExtAfkV2RejectCmd(&Head->AfkDptxCtrl, &Head->CtrlSeq, &Frame);
            }
        }
        (void)asi_dcp_afk_transport_rx_ack(&Head->AfkDptxCtrl);
    }
}

static VOID DispExtDrainAuxRx(_Inout_ PDISPEXT_HEAD Head, _In_ uint32_t Index)
{
    struct ntasi_afk_runtime_entry Entry;

    if (Index >= Head->AuxAfkCount || !Head->AuxAfk[Index].Active) {
        return;
    }
    while (asi_dcp_afk_transport_rx_peek(&Head->AuxAfk[Index].Afk, &Entry) == NTASI_AFK_RUNTIME_DATA_READY) {
        DISPEXT_AFKV2_FRAME Frame;
        Head->AuxAfk[Index].RxCount++;
        if (Entry.channel == 0u && Entry.type == 0u &&
            DispExtAfkV2DecodeFrame(Entry.payload, Entry.size, &Frame)) {
            if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
                Frame.Type == DISPEXT_AFKV2_TYPE_ANNOUNCE &&
                Frame.Iface != 0u) {
                DispExtAfkV2SendOpen(&Head->AuxAfk[Index].Afk, &Head->AuxAfk[Index].Seq, Frame.Iface);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND) {
                (VOID)DispExtAfkV2RejectCmd(&Head->AuxAfk[Index].Afk, &Head->AuxAfk[Index].Seq, &Frame);
            }
        }
        (void)asi_dcp_afk_transport_rx_ack(&Head->AuxAfk[Index].Afk);
    }
}

static VOID DispExtDrainAllAuxRx(_Inout_ PDISPEXT_HEAD Head)
{
    uint32_t k;
    for (k = 0u; k < Head->AuxAfkCount; k++) {
        if (Head->AuxAfk[k].Active) {
            DispExtDrainAuxRx(Head, k);
        }
    }
}

static VOID DispExtDrainDptxRx(_Inout_ PDISPEXT_HEAD Head)
{
    struct ntasi_afk_runtime_entry Entry;

    while (asi_dcp_afk_transport_rx_peek(&Head->AfkDptx, &Entry) == NTASI_AFK_RUNTIME_DATA_READY) {
        DISPEXT_AFKV2_FRAME Frame;
        Head->DptxRxCount++;
        if (Entry.channel == 0u && Entry.type == 0u &&
            DispExtAfkV2DecodeFrame(Entry.payload, Entry.size, &Frame)) {
            if (Head->FirstDptxHdr == 0u) {
                Head->FirstDptxHdr =
                    ((uint64_t)Frame.Iface << 48) |
                    ((uint64_t)Frame.Type << 40) |
                    ((uint64_t)Frame.Category << 32) |
                    (uint32_t)Frame.PayloadSize;
            }
            if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
                Frame.Type == DISPEXT_AFKV2_TYPE_ANNOUNCE &&
                Frame.Iface != 0u) {
                /* Open every announced DPTX port interface on firmware 27.x */
                DispExtAfkV2SendOpen(&Head->AfkDptx, &Head->DptxSeq, Frame.Iface);
                if (!Head->DptxAnnounced) {
                    Head->DptxAnnounced = TRUE;
                    Head->DptxWireV2 = TRUE;
                    Head->DptxChannel = Frame.Iface;
                    if (Frame.PayloadSize >= 8u && Head->Ctx != NULL && Head->Ctx->ActiveHead == Head) {
                        uint64_t Tag = 0;
                        RtlCopyMemory(&Tag, Frame.Payload, sizeof(Tag));
                        Head->Ctx->Status.FbIova[1] = Tag;
                    }
                }
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND &&
                       Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC &&
                       Frame.PayloadSize > DISPEXT_AFKV2_CMD_SIZE &&
                       (Frame.Payload[0] & 1u) == 0u) {
                uint8_t CmdId = Frame.Payload[1];
                DispExtHandleDptxApCall(
                    Head, Frame.Iface, Frame.Seq, TRUE, Frame.Token, CmdId,
                    Frame.Payload + DISPEXT_AFKV2_CMD_SIZE,
                    Frame.PayloadSize - DISPEXT_AFKV2_CMD_SIZE);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND) {
                (VOID)DispExtAfkV2RejectCmd(&Head->AfkDptx, &Head->DptxSeq, &Frame);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_RESPONSE &&
                       Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC &&
                       Frame.PayloadSize >= DISPEXT_AFKV2_CMD_SIZE) {
                uint8_t Oob = Frame.Payload[0] & 1u;
                uint32_t Ret = DispExtGet32(Frame.Payload + 4u);
                uint32_t RxSz = 0;
                if (Oob && Frame.PayloadSize >= DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE) {
                    RxSz = DispExtGet32(Frame.Payload + 24u);
                }
                Head->DptxReplyRetcode = Ret;
                Head->DptxReplyLen = (RxSz < sizeof(Head->DptxReplyData)) ? RxSz : (uint32_t)sizeof(Head->DptxReplyData);
                KeMemoryBarrier();
                if (Head->DptxReplyLen > 0 && Head->DptxRxBuf.CpuVa != NULL) {
                    RtlCopyMemory(Head->DptxReplyData, Head->DptxRxBuf.CpuVa, Head->DptxReplyLen);
                }
                Head->DptxReplyReceived = TRUE;
            }
        } else if (Entry.size >= NTASI_EPIC_HDR_SIZE + NTASI_EPIC_SUB_HDR_SIZE) {
            const struct ntasi_epic_sub_hdr *Sub =
                (const struct ntasi_epic_sub_hdr *)(Entry.payload + NTASI_EPIC_HDR_SIZE);
            const uint8_t *Body = Entry.payload + NTASI_EPIC_HDR_SIZE + NTASI_EPIC_SUB_HDR_SIZE;
            size_t BodyLen = Entry.size - (NTASI_EPIC_HDR_SIZE + NTASI_EPIC_SUB_HDR_SIZE);

            if (Entry.type == NTASI_EPIC_TYPE_NOTIFY &&
                Sub->category == NTASI_EPIC_CAT_REPORT &&
                Sub->type == ASI_DCP_EPIC_SUBTYPE_ANNOUNCE) {
                struct asi_dcp_service_announcement Ann;
                if (asi_dcp_service_announcement_parse(Entry.payload, Entry.size, &Ann) == ASI_DCP_SERVICE_OK) {
                    if (Head->Ctx != NULL && Head->Ctx->ActiveHead == Head) {
                        uint64_t Tag = 0;
                        RtlCopyMemory(&Tag, Ann.name, sizeof(Tag));
                        Head->Ctx->Status.FbIova[1] = Tag;
                    }
                    if (!Head->DptxAnnounced && Ann.unit == 0) {
                        Head->DptxAnnounced = TRUE;
                        Head->DptxWireV2 = FALSE;
                        Head->DptxChannel = Entry.channel;
                    }
                }
            } else if (Entry.type == NTASI_EPIC_TYPE_NOTIFY &&
                       Sub->category == NTASI_EPIC_CAT_NOTIFY &&
                       Sub->type == ASI_DCPDPTX_EPIC_SUBTYPE_STD_SERVICE) {
                DispExtHandleDptxApCall(Head, Entry.channel, Sub->seq, FALSE, 0ULL, 0u, Body, BodyLen);
            } else if (Entry.type == NTASI_EPIC_TYPE_REPLY &&
                       Sub->category == NTASI_EPIC_CAT_REPLY &&
                       BodyLen >= NTASI_EPIC_CMD_SIZE) {
                struct ntasi_epic_cmd Cmd;
                RtlCopyMemory(&Cmd, Body, sizeof(Cmd));
                Head->DptxReplyRetcode = Cmd.retcode;
                Head->DptxReplyLen = (Cmd.rxlen < sizeof(Head->DptxReplyData)) ? Cmd.rxlen : (uint32_t)sizeof(Head->DptxReplyData);
                KeMemoryBarrier();
                if (Head->DptxReplyLen > 0 && Head->DptxRxBuf.CpuVa != NULL) {
                    RtlCopyMemory(Head->DptxReplyData, Head->DptxRxBuf.CpuVa, Head->DptxReplyLen);
                }
                Head->DptxReplyReceived = TRUE;
            }
        }
        (void)asi_dcp_afk_transport_rx_ack(&Head->AfkDptx);
    }
}

static VOID DispExtDrainIbootRx(_Inout_ PDISPEXT_HEAD Head)
{
    struct ntasi_afk_runtime_entry Entry;

    while (asi_dcp_afk_transport_rx_peek(&Head->AfkIboot, &Entry) == NTASI_AFK_RUNTIME_DATA_READY) {
        DISPEXT_AFKV2_FRAME Frame;
        if (Entry.channel == 0u && Entry.type == 0u &&
            DispExtAfkV2DecodeFrame(Entry.payload, Entry.size, &Frame)) {
            if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
                Frame.Type == DISPEXT_AFKV2_TYPE_ANNOUNCE &&
                Frame.Iface != 0u) {
                DispExtAfkV2SendOpen(&Head->AfkIboot, &Head->IbootSeq, Frame.Iface);
                if (!Head->IbootAnnounced) {
                    Head->IbootAnnounced = TRUE;
                    Head->IbootWireV2 = TRUE;
                    Head->IbootChannel = Frame.Iface;
                }
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND) {
                (VOID)DispExtAfkV2RejectCmd(&Head->AfkIboot, &Head->IbootSeq, &Frame);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_RESPONSE &&
                       Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC &&
                       Frame.PayloadSize >= DISPEXT_AFKV2_CMD_SIZE) {
                uint8_t Oob = Frame.Payload[0] & 1u;
                uint32_t Ret = DispExtGet32(Frame.Payload + 4u);
                uint32_t RxSz = 0;
                if (Oob && Frame.PayloadSize >= DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE) {
                    RxSz = DispExtGet32(Frame.Payload + 24u);
                }
                Head->IbootReplyRetcode = Ret;
                Head->IbootReplyLen = RxSz;
                Head->IbootReplyReceived = TRUE;
            }
            (void)asi_dcp_afk_transport_rx_ack(&Head->AfkIboot);
        } else {
            /* Legacy AFKv1 EPIC frame: leave queued for asi_dcp_iboot_runtime */
            break;
        }
    }
}

/* -------------------------------------------------------------------------
 * EP 0x29 / 0x2b AV Audio (dcpav-audio-interface-epic) compact framing & RX
 * ------------------------------------------------------------------------- */

static int DispExtAvTxEntry(
    _Inout_ PDISPEXT_HEAD Head,
    _In_reads_bytes_(ASI_DCP_AV_FRAG_HDR_SIZE) const uint8_t *Hdr,
    _In_reads_bytes_(Len) const uint8_t *Body,
    _In_ size_t Len)
{
    uint8_t Entry[ASI_DCP_AV_FRAG_HDR_SIZE + ASI_DCP_AV_FRAG_BODY_MAX];
    int rc;

    RtlCopyMemory(Entry, Hdr, ASI_DCP_AV_FRAG_HDR_SIZE);
    Entry[0] = (uint8_t)Head->AvAudioSeq;
    RtlCopyMemory(Entry + ASI_DCP_AV_FRAG_HDR_SIZE, Body, Len);
    rc = asi_dcp_afk_transport_tx(&Head->AfkAvAudio, 0u, 0u, Entry,
                                  (uint32_t)(ASI_DCP_AV_FRAG_HDR_SIZE + Len));
    if (rc == NTASI_AFK_RUNTIME_OK) {
        Head->AvAudioSeq++;
    }
    return rc;
}

static VOID DispExtAvFlushQueued(_Inout_ PDISPEXT_HEAD Head)
{
    uint8_t Msg[DISPEXT_AFKV2_HDR_SIZE + DISPEXT_AV_REPLY_MAX];
    size_t Len;

    if (Head->AvAudioTxBusy || Head->AvAudioTxBroken) {
        return;
    }
    while (Head->AvOpenQueued != 0u) {
        Len = DispExtAfkV2EncodeFrame(
            Msg, sizeof(Msg), 0u, Head->AvOpenQueue[0], 0ULL,
            DISPEXT_AFKV2_TYPE_OPEN, DISPEXT_AFKV2_CAT_REPORT, 1u, NULL, 0u);
        if (DispExtAvTxEntry(Head, Msg, Msg + ASI_DCP_AV_FRAG_HDR_SIZE,
                             Len - ASI_DCP_AV_FRAG_HDR_SIZE) == NTASI_AFK_RUNTIME_ERR_FULL) {
            return;
        }
        Head->AvOpenQueued--;
        RtlMoveMemory(Head->AvOpenQueue, Head->AvOpenQueue + 1,
                      Head->AvOpenQueued * sizeof(Head->AvOpenQueue[0]));
    }
    if (Head->AvReplyLen != 0u) {
        Len = DispExtAfkV2EncodeFrame(
            Msg, sizeof(Msg), 0u, Head->AvReplyIface, 0ULL,
            DISPEXT_AFKV2_TYPE_STD_SVC, DISPEXT_AFKV2_CAT_RESPONSE, 0u,
            Head->AvReply, Head->AvReplyLen);
        if (DispExtAvTxEntry(Head, Msg, Msg + ASI_DCP_AV_FRAG_HDR_SIZE,
                             Len - ASI_DCP_AV_FRAG_HDR_SIZE) == NTASI_AFK_RUNTIME_ERR_FULL) {
            return;
        }
        Head->AvReplyLen = 0u;
    }
}

static VOID DispExtAvQueueOpen(_Inout_ PDISPEXT_HEAD Head, _In_ uint16_t Iface)
{
    if (Head->AvOpenQueued < ARRAYSIZE(Head->AvOpenQueue)) {
        Head->AvOpenQueue[Head->AvOpenQueued++] = Iface;
    } else {
        Head->AvAudioBadFrames++;
    }
}

static VOID DispExtAvHandleAnnounce(
    _Inout_ PDISPEXT_HEAD Head,
    _In_ const DISPEXT_AFKV2_FRAME *Frame)
{
    char WireName[ASI_DCP_AV_WIRE_NAME_LEN + 1u];

    RtlZeroMemory(WireName, sizeof(WireName));
    RtlCopyMemory(WireName, Frame->Payload,
                  (Frame->PayloadSize < ASI_DCP_AV_WIRE_NAME_LEN) ? Frame->PayloadSize
                                                                  : ASI_DCP_AV_WIRE_NAME_LEN);
    if (asi_dcp_av_name_is_audio(WireName)) {
        DispExtAvQueueOpen(Head, Frame->Iface);
        RtlCopyMemory(Head->AvAudioWireName, WireName, sizeof(WireName));
        Head->AvAudioAnnounceCount++;
        Head->AvAudioAnnounced = TRUE;
        Head->AvAudioWireV2 = TRUE;
        Head->AvAudioChannel = Frame->Iface;
        Head->AvAudioTagCounter = 0u;
        Head->AvAudioOpen = FALSE;
        Head->AvAudioPrepared = FALSE;
        Head->AvAudioLinkRunning = FALSE;
        Head->AvAudioTerminating = FALSE;
        Head->AvAudioNeedsProbe = TRUE;
        Head->AvAudioProbeTries = 0u;
        Head->AvAudioNextProbeMs = 0ULL;
        Head->AvAudioTelemetryDirty = TRUE;
        KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplayExt: slot %u EP 0x%02x audio announced iface=%u name='%s'\n",
                   Head->SlotIndex, Head->AvAudioEp, Frame->Iface, WireName));
    } else if (asi_dcp_av_name_is_cec(WireName) || asi_dcp_av_name_is_video(WireName)) {
        DispExtAvQueueOpen(Head, Frame->Iface);
    } else if (!Head->AvAudioAnnounced) {
        RtlCopyMemory(Head->AvAudioWireName, WireName, sizeof(WireName));
        Head->AvAudioTelemetryDirty = TRUE;
    }
}

static VOID DispExtAvHandleReply(
    _Inout_ PDISPEXT_HEAD Head,
    _In_ const DISPEXT_AFKV2_FRAME *Frame)
{
    if (!Head->AvAudioCallPending || Head->AvAudioReplyReceived ||
        Frame->Iface != Head->AvAudioCallIface) {
        return;
    }

    if (Head->AvAudioInline) {
        const uint8_t *Data = NULL;
        size_t Len = 0;
        uint32_t IoReturn = 0;
        int rc = asi_dcp_av_parse_inline_reply(
            Frame->Payload, Frame->PayloadSize, Head->AvAudioCallTag,
            Head->AvAudioCallGroup, Head->AvAudioCallCommand, &Data, &Len, &IoReturn);

        if (rc == ASI_DCP_AV_ERR_NOT_FOUND) {
            return;
        }
        if (rc == ASI_DCP_AV_OK) {
            if (Len > DISPEXT_AV_BUF_SIZE - ASI_DCPDPTX_SVC_CALL_HDR_SIZE) {
                Len = DISPEXT_AV_BUF_SIZE - ASI_DCPDPTX_SVC_CALL_HDR_SIZE;
            }
            RtlCopyMemory(Head->AvAudioRxBuf.CpuVa + ASI_DCPDPTX_SVC_CALL_HDR_SIZE, Data, Len);
            Head->AvAudioReplyRetcode = 0u;
            Head->AvAudioReplyLen = (uint32_t)(ASI_DCPDPTX_SVC_CALL_HDR_SIZE + Len);
        } else {
            Head->AvAudioReplyRetcode = (rc == ASI_DCP_AV_ERR_FIRMWARE && IoReturn != 0u)
                                            ? IoReturn : 0xFFFFFFFFu;
            Head->AvAudioReplyLen = 0u;
        }
        Head->AvAudioReplyReceived = TRUE;
        return;
    }

    if (Frame->PayloadSize >= DISPEXT_AFKV2_CMD_SIZE) {
        uint32_t RxSz = 0;
        if ((Frame->Payload[0] & 1u) != 0u &&
            Frame->PayloadSize >= DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE) {
            RxSz = DispExtGet32(Frame->Payload + 24u);
        }
        Head->AvAudioReplyRetcode = DispExtGet32(Frame->Payload + 4u);
        Head->AvAudioReplyLen = RxSz;
        Head->AvAudioReplyReceived = TRUE;
    }
}

static VOID DispExtAvHandleFirmwareCall(
    _Inout_ PDISPEXT_HEAD Head,
    _In_ const DISPEXT_AFKV2_FRAME *Frame)
{
    const size_t HdrLen = ASI_DCP_AV_INLINE_DESC_SIZE + ASI_DCP_AV_CALL_HDR_SIZE;

    Head->AvAudioFwCalls++;
    Head->AvAudioTelemetryDirty = TRUE;
    if (Frame->PayloadSize < HdrLen) {
        Head->AvAudioBadFrames++;
        return;
    }
    Head->AvAudioLastFwCall =
        ((uint32_t)DispExtGet16(Frame->Payload + ASI_DCP_AV_INLINE_DESC_SIZE + 2u) << 16) |
        (DispExtGet32(Frame->Payload + ASI_DCP_AV_INLINE_DESC_SIZE + 4u) & 0xFFFFu);
    if (Frame->PayloadSize > sizeof(Head->AvReply) || Head->AvReplyLen != 0u) {
        Head->AvAudioBadFrames++;
        return;
    }
    RtlZeroMemory(Head->AvReply, sizeof(Head->AvReply));
    RtlCopyMemory(Head->AvReply, Frame->Payload, HdrLen);
    DispExtPut32(Head->AvReply, 0xe00002c7u); /* kIOReturnUnsupported */
    DispExtPut32(Head->AvReply + 4u, 0u);
    Head->AvReplyIface = Frame->Iface;
    Head->AvReplyLen = (uint32_t)Frame->PayloadSize;
}

static VOID DispExtAvHandleMessage(
    _Inout_ PDISPEXT_HEAD Head,
    _In_reads_bytes_(Size) const uint8_t *Buf,
    _In_ size_t Size)
{
    DISPEXT_AFKV2_FRAME Frame;

    if (!DispExtAfkV2DecodeFrame(Buf, Size, &Frame)) {
        Head->AvAudioBadFrames++;
        Head->AvAudioTelemetryDirty = TRUE;
        return;
    }
    if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
        Frame.Type == DISPEXT_AFKV2_TYPE_ANNOUNCE && Frame.Iface != 0u) {
        DispExtAvHandleAnnounce(Head, &Frame);
    } else if (Frame.Category == DISPEXT_AFKV2_CAT_RESPONSE &&
               Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC) {
        DispExtAvHandleReply(Head, &Frame);
    } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND &&
               Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC) {
        DispExtAvHandleFirmwareCall(Head, &Frame);
    } else if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
               Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC &&
               Head->AvAudioAnnounced &&
               Frame.Iface == (uint16_t)Head->AvAudioChannel) {
        BOOLEAN IsTerm = asi_dcp_av_is_terminate_report(Frame.Payload, Frame.PayloadSize);
        if (!IsTerm && Frame.PayloadSize > 8u) {
            IsTerm = asi_dcp_av_is_terminate_report(Frame.Payload + 8u, Frame.PayloadSize - 8u);
        }
        if (IsTerm) {
            KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                       "AppleDisplayExt: slot %u EP 0x%02x audio Terminate report on iface=%u\n",
                       Head->SlotIndex, Head->AvAudioEp, Frame.Iface));
            Head->AvAudioTerminating = TRUE;
        }
    }
}

static VOID DispExtDrainAvAudioRx(_Inout_ PDISPEXT_HEAD Head)
{
    struct ntasi_afk_runtime_entry Entry;

    if (!Head->AvAudioEpStarted) {
        return;
    }

    while (asi_dcp_afk_transport_rx_peek(&Head->AfkAvAudio, &Entry) == NTASI_AFK_RUNTIME_DATA_READY) {
        int rc = ASI_DCP_AV_RX_EMPTY;

        Head->AvAudioRxCount++;
        if (Entry.channel == 0u && Entry.type == 0u) {
            rc = asi_dcp_av_rx_fragment(&Head->AvRxMsg, Entry.payload, Entry.size);
        } else if (Entry.type == NTASI_EPIC_TYPE_REPLY && Entry.size >= 4u) {
            Head->AvAudioReplyRetcode = 0u;
            Head->AvAudioReplyLen = (uint32_t)Entry.size;
            Head->AvAudioReplyReceived = TRUE;
        }
        (void)asi_dcp_afk_transport_rx_ack(&Head->AfkAvAudio);

        if (rc == ASI_DCP_AV_RX_COMPLETE) {
            DispExtAvHandleMessage(
                Head, Head->AvMsgRx,
                ASI_DCP_AV_FRAG_HDR_SIZE + (size_t)DispExtGet32(Head->AvMsgRx + 4u));
        } else if (rc < 0) {
            Head->AvAudioBadFrames++;
            Head->AvAudioTelemetryDirty = TRUE;
        }
    }
    DispExtAvFlushQueued(Head);
}

static NTSTATUS DispExtAvSendMessage(_Inout_ PDISPEXT_HEAD Head, _In_ size_t Size)
{
    size_t Total = Size - ASI_DCP_AV_FRAG_HDR_SIZE;
    size_t Offset = 0;
    ULONGLONG DeadlineMs = DispExtNowMs() + DISPEXT_AV_SPACE_TIMEOUT_MS;
    BOOLEAN Asked = FALSE;
    NTSTATUS St = STATUS_SUCCESS;

    if (Head->AvAudioTxBusy || Head->AvAudioTxBroken) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    Head->AvAudioTxBusy = TRUE;
    while (Offset < Total) {
        size_t Chunk = Total - Offset;
        int rc;

        if (Chunk > ASI_DCP_AV_FRAG_BODY_MAX) {
            Chunk = ASI_DCP_AV_FRAG_BODY_MAX;
        }
        rc = DispExtAvTxEntry(Head, Head->AvMsgTx,
                              Head->AvMsgTx + ASI_DCP_AV_FRAG_HDR_SIZE + Offset, Chunk);
        if (rc == NTASI_AFK_RUNTIME_OK) {
            Offset += Chunk;
            Asked = FALSE;
            continue;
        }
        if (rc != NTASI_AFK_RUNTIME_ERR_FULL) {
            St = STATUS_IO_DEVICE_ERROR;
            break;
        }
        if (!Asked) {
            (void)DispExtAfkSend(Head, Head->AvAudioEp,
                                 ((uint64_t)DISPEXT_RBEP_WAIT_FOR_SPACE << 48) |
                                     (ASI_DCP_AV_FRAG_HDR_SIZE + Chunk));
            Asked = TRUE;
        }
        if (DispExtNowMs() >= DeadlineMs || Head->State == APPLE_DISPEXT_STATE_ERROR ||
            (Head->Ctx != NULL && InterlockedCompareExchange(&Head->Ctx->Stopping, 0, 0) != 0)) {
            St = STATUS_IO_TIMEOUT;
            break;
        }
        DispExtPumpOnce(Head);
        DispExtDrainAvAudioRx(Head);
        DispExtSleepMs(1u);
    }
    Head->AvAudioTxBusy = FALSE;
    if (!NT_SUCCESS(St) && Offset != 0u) {
        Head->AvAudioTxBroken = TRUE;
    }
    DispExtAvFlushQueued(Head);
    return St;
}

static VOID DispExtDrainAllRx(_Inout_ PDISPEXT_HEAD Head)
{
    DispExtDrainSystemRx(Head);
    DispExtDrainIbootRx(Head);
    DispExtDrainDptxCtrlRx(Head);
    DispExtDrainAvAudioRx(Head);
    DispExtDrainDptxRx(Head);
    DispExtDrainAllAuxRx(Head);
}

static int DispExtPumpOnce(void *Opaque)
{
    PDISPEXT_HEAD Head = (PDISPEXT_HEAD)Opaque;
    struct ntasi_asc_message Msg;
    int rc;

    RtlZeroMemory(&Msg, sizeof(Msg));
    rc = asi_dcp_rtkit_transport_service(&Head->Rtkit, &Msg);
    if (rc == NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
        if (Msg.endpoint == DISPEXT_EP_SYSTEM) {
            (void)asi_dcp_afk_transport_handle(&Head->AfkSystem, Msg.payload);
            DispExtDrainSystemRx(Head);
        } else if (Msg.endpoint == DISPEXT_EP_IBOOT) {
            (void)asi_dcp_afk_transport_handle(&Head->AfkIboot, Msg.payload);
            DispExtDrainIbootRx(Head);
        } else if (Msg.endpoint == DISPEXT_EP_DPTX_CTRL) {
            (void)asi_dcp_afk_transport_handle(&Head->AfkDptxCtrl, Msg.payload);
            DispExtDrainDptxCtrlRx(Head);
        } else if (Head->AvAudioEpStarted && Msg.endpoint == Head->AvAudioEp) {
            uint8_t RbType = ntasi_afk_rbep_type(Msg.payload);

            if (RbType == DISPEXT_RBEP_WAIT_FOR_SPACE) {
                DispExtDrainAvAudioRx(Head);
                (void)DispExtAfkSend(Head, Head->AvAudioEp,
                                     (uint64_t)DISPEXT_RBEP_SPACE_AVAILABLE << 48);
            } else if (RbType != DISPEXT_RBEP_SPACE_AVAILABLE) {
                (void)asi_dcp_afk_transport_handle(&Head->AfkAvAudio, Msg.payload);
                DispExtDrainAvAudioRx(Head);
            }
        } else if (Msg.endpoint == (Head->DptxEp ? Head->DptxEp : DISPEXT_EP_DPTX)) {
            (void)asi_dcp_afk_transport_handle(&Head->AfkDptx, Msg.payload);
            DispExtDrainDptxRx(Head);
        } else {
            uint32_t k;
            for (k = 0u; k < Head->AuxAfkCount; k++) {
                if (Head->AuxAfk[k].Active && Head->AuxAfk[k].Endpoint == Msg.endpoint) {
                    (void)asi_dcp_afk_transport_handle(&Head->AuxAfk[k].Afk, Msg.payload);
                    DispExtDrainAuxRx(Head, k);
                    break;
                }
            }
        }
        return 0;
    }
    return (rc >= 0) ? 0 : rc;
}

static int DispExtIbootCmd(
    _Inout_ PDISPEXT_HEAD Head,
    _In_ uint32_t ExpectedOp,
    _In_reads_bytes_(ReqLen) const uint8_t *Req,
    _In_ size_t ReqLen,
    _Out_writes_bytes_opt_(RespCap) uint8_t *Resp,
    _In_ size_t RespCap,
    _Out_opt_ size_t *OutRespLen,
    _In_ BOOLEAN NoResponse)
{
    PDISPEXT_CONTEXT Ctx = Head->Ctx;
    uint8_t Oob[DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE];
    uint8_t FrameBuf[DISPEXT_AFKV2_HDR_SIZE + sizeof(Oob)];
    size_t FrameLen;
    uint8_t CmdId;
    ULONG Polls;

    if (!Head->IbootWireV2) {
        if (NoResponse) {
            return asi_dcp_iboot_runtime_command_no_response(&Head->Iboot, ExpectedOp, Req, ReqLen);
        }
        return asi_dcp_iboot_runtime_command(&Head->Iboot, ExpectedOp, Req, ReqLen, Resp, RespCap, OutRespLen);
    }

    if (!Head->IbootAnnounced || Head->IbootTxBuf.CpuVa == NULL || Head->IbootRxBuf.CpuVa == NULL ||
        Req == NULL || ReqLen == 0 || ReqLen > DISPEXT_OOL_BUF_SIZE) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_STATE;
    }
    if (!NoResponse && (Resp == NULL || OutRespLen == NULL)) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_ARGUMENT;
    }
    if (OutRespLen != NULL) {
        *OutRespLen = 0;
    }

    RtlCopyMemory(Head->IbootTxBuf.CpuVa, Req, ReqLen);
    RtlZeroMemory(Head->IbootRxBuf.CpuVa, DISPEXT_OOL_BUF_SIZE);
    KeMemoryBarrier();

    Head->IbootReplyReceived = FALSE;
    Head->IbootReplyRetcode = 0xFFFFFFFFu;
    Head->IbootReplyLen = 0;

    CmdId = (uint8_t)((++Head->IbootCmdId) & 0xFFu);
    RtlZeroMemory(Oob, sizeof(Oob));
    {
        uint64_t RxIova = NoResponse ? 0ULL : Head->IbootRxBuf.Iova;
        uint32_t RxCap  = NoResponse ? 0u   : DISPEXT_OOL_BUF_SIZE;
        Oob[0] = 1u;
        Oob[1] = CmdId;
        DispExtPut32(Oob + 4u, RxCap);
        DispExtPut64(Oob + 8u, RxIova);
        DispExtPut64(Oob + 16u, Head->IbootTxBuf.Iova);
        DispExtPut32(Oob + 24u, RxCap);
        DispExtPut32(Oob + 28u, (uint32_t)ReqLen);
    }

    FrameLen = DispExtAfkV2EncodeFrame(
        FrameBuf, sizeof(FrameBuf), (uint8_t)(Head->IbootSeq++), (uint16_t)Head->IbootChannel,
        0ULL, DISPEXT_AFKV2_TYPE_STD_SVC, DISPEXT_AFKV2_CAT_COMMAND, 0u,
        Oob, sizeof(Oob));
    if (FrameLen == 0 ||
        asi_dcp_afk_transport_tx(&Head->AfkIboot, 0u, 0u, FrameBuf, (uint32_t)FrameLen) != NTASI_AFK_OK) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_TRANSPORT;
    }

    {
        ULONGLONG DeadlineMs = DispExtNowMs() + ((ExpectedOp == ASI_DCP_IB_OP_SET_MODE) ? 5000ULL : 2500ULL);
        for (Polls = 0; !Head->IbootReplyReceived; Polls++) {
            DispExtPumpOnce(Head);
            DispExtDrainAllRx(Head);
            if (Head->IbootReplyReceived || InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
                break;
            }
            if (Polls < 200u) {
                KeStallExecutionProcessor(10u);
            } else if (DispExtNowMs() >= DeadlineMs) {
                break;
            } else {
                DispExtSleepMs(1u);
            }
        }
    }

    if (!Head->IbootReplyReceived) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT;
    }
    if (Head->IbootReplyRetcode != 0u) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_FIRMWARE;
    }
    if (NoResponse) {
        return ASI_DCP_IBOOT_RUNTIME_OK;
    }
    if (Head->IbootReplyLen < ASI_DCP_IB_RXHDR_SIZE ||
        Head->IbootReplyLen > DISPEXT_OOL_BUF_SIZE ||
        Head->IbootReplyLen > RespCap) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_RANGE;
    }
    KeMemoryBarrier();
    RtlCopyMemory(Resp, Head->IbootRxBuf.CpuVa, Head->IbootReplyLen);
    *OutRespLen = Head->IbootReplyLen;
    return ASI_DCP_IBOOT_RUNTIME_OK;
}

static NTSTATUS DispExtDptxSvcCall(
    _Inout_ PDISPEXT_HEAD Head,
    _In_ uint16_t Group,
    _In_ uint32_t Command,
    _In_reads_bytes_opt_(DataLen) const void *Data,
    _In_ size_t DataLen,
    _In_ size_t DataPad,
    _In_ size_t OutLen,
    _In_ size_t OutPad)
{
    PDISPEXT_CONTEXT Ctx = Head->Ctx;
    size_t TotalTx = 0;
    size_t BufLen;
    struct ntasi_epic_cmd_msg CmdMsg;
    ULONG Polls;

    if (!Head->DptxAnnounced || Head->DptxTxBuf.CpuVa == NULL || Head->DptxRxBuf.CpuVa == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    BufLen = asi_dcpdptx_svc_call_buf_len(DataLen, DataPad, OutLen, OutPad);
    if (BufLen > DISPEXT_OOL_BUF_SIZE) {
        return STATUS_BUFFER_OVERFLOW;
    }

    RtlZeroMemory(Head->DptxTxBuf.CpuVa, BufLen);
    RtlZeroMemory(Head->DptxRxBuf.CpuVa, BufLen);

    if (asi_dcpdptx_svc_call_pack(Group, Command, Data, DataLen, DataPad,
                                  Head->DptxTxBuf.CpuVa, DISPEXT_OOL_BUF_SIZE, &TotalTx) != ASI_DCPDPTX_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    KeMemoryBarrier();

    Head->DptxReplyReceived = FALSE;
    Head->DptxReplyRetcode = 0xFFFFFFFFu;
    Head->DptxReplyLen = 0;

    if (Head->DptxWireV2) {
        uint8_t Oob[DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE];
        uint8_t FrameBuf[DISPEXT_AFKV2_HDR_SIZE + sizeof(Oob)];
        size_t FrameLen;
        uint8_t CmdId = (uint8_t)((++Head->DptxCmdId) & 0xFFu);

        RtlZeroMemory(Oob, sizeof(Oob));
        Oob[0] = 1u;
        Oob[1] = CmdId;
        DispExtPut32(Oob + 4u, (uint32_t)BufLen);
        DispExtPut64(Oob + 8u, Head->DptxRxBuf.Iova);
        DispExtPut64(Oob + 16u, Head->DptxTxBuf.Iova);
        DispExtPut32(Oob + 24u, (uint32_t)BufLen);
        DispExtPut32(Oob + 28u, (uint32_t)BufLen);

        FrameLen = DispExtAfkV2EncodeFrame(
            FrameBuf, sizeof(FrameBuf), (uint8_t)(Head->DptxSeq++), (uint16_t)Head->DptxChannel,
            0ULL, DISPEXT_AFKV2_TYPE_STD_SVC, DISPEXT_AFKV2_CAT_COMMAND, 0u,
            Oob, sizeof(Oob));
        if (FrameLen == 0 ||
            asi_dcp_afk_transport_tx(&Head->AfkDptx, 0u, 0u, FrameBuf, (uint32_t)FrameLen) != NTASI_AFK_OK) {
            return STATUS_IO_DEVICE_ERROR;
        }
    } else {
        RtlZeroMemory(&CmdMsg, sizeof(CmdMsg));
        CmdMsg.hdr.version = 2u;
        CmdMsg.hdr.seq = Head->DptxSeq++;
        CmdMsg.sub.length = NTASI_EPIC_CMD_SIZE;
        CmdMsg.sub.version = 4u;
        CmdMsg.sub.category = NTASI_EPIC_CAT_COMMAND;
        CmdMsg.sub.type = ASI_DCPDPTX_EPIC_SUBTYPE_STD_SERVICE;
        CmdMsg.cmd.rxbuf = Head->DptxRxBuf.Iova;
        CmdMsg.cmd.txbuf = Head->DptxTxBuf.Iova;
        CmdMsg.cmd.rxlen = (uint32_t)BufLen;
        CmdMsg.cmd.txlen = (uint32_t)BufLen;

        if (asi_dcp_afk_transport_tx(
                &Head->AfkDptx, Head->DptxChannel, NTASI_EPIC_TYPE_COMMAND,
                &CmdMsg, sizeof(CmdMsg)) != NTASI_AFK_OK) {
            return STATUS_IO_DEVICE_ERROR;
        }
    }

    {
        ULONGLONG DeadlineMs = DispExtNowMs() + 2500ULL;
        for (Polls = 0; !Head->DptxReplyReceived; Polls++) {
            DispExtPumpOnce(Head);
            DispExtDrainAllRx(Head);
            if (Head->DptxReplyReceived || InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
                break;
            }
            if (Polls < 200u) {
                KeStallExecutionProcessor(10u);
            } else if (DispExtNowMs() >= DeadlineMs) {
                break;
            } else {
                DispExtSleepMs(1u);
            }
        }
    }

    if (!Head->DptxReplyReceived) {
        return STATUS_IO_TIMEOUT;
    }
    return (Head->DptxReplyRetcode == 0u) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

/* -------------------------------------------------------------------------
 * EP 0x29 / 0x2b AV Audio service calls, element probing, and bridge
 * ------------------------------------------------------------------------- */

static VOID DispExtFreeAvMessages(_Inout_ PDISPEXT_HEAD Head)
{
    Head->AvAudioEpStarted = FALSE;
    Head->AvAudioAnnounced = FALSE;
    RtlZeroMemory(&Head->AvRxMsg, sizeof(Head->AvRxMsg));
    if (Head->AvMsgTx != NULL) {
        ExFreePoolWithTag(Head->AvMsgTx, DISPEXT_TAG);
        Head->AvMsgTx = NULL;
    }
    if (Head->AvMsgRx != NULL) {
        ExFreePoolWithTag(Head->AvMsgRx, DISPEXT_TAG);
        Head->AvMsgRx = NULL;
    }
}

static NTSTATUS DispExtAvAudioSvcCallOnce(
    _Inout_ PDISPEXT_HEAD Head,
    _In_ uint16_t Group,
    _In_ uint32_t Command,
    _In_reads_bytes_opt_(DataLen) const void *Data,
    _In_ size_t DataLen,
    _In_ size_t DataPad,
    _Out_writes_bytes_opt_(OutCap) void *OutBuf,
    _In_ size_t OutCap,
    _Out_opt_ size_t *OutLen)
{
    size_t TotalTx = 0;
    size_t BufLen;
    ULONGLONG DeadlineMs;

    if (OutLen != NULL) {
        *OutLen = 0;
    }
    if (!Head->AvAudioEpStarted || !Head->AvAudioAnnounced ||
        Head->AvAudioTxBuf.CpuVa == NULL || Head->AvAudioRxBuf.CpuVa == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    BufLen = asi_dcpdptx_svc_call_buf_len(DataLen, DataPad, OutCap, 0u);
    if (BufLen > DISPEXT_AV_BUF_SIZE) {
        return STATUS_BUFFER_OVERFLOW;
    }

    RtlZeroMemory(Head->AvAudioTxBuf.CpuVa, BufLen);
    RtlZeroMemory(Head->AvAudioRxBuf.CpuVa, BufLen);

    if (asi_dcpdptx_svc_call_pack(Group, Command, Data, DataLen, DataPad,
                                  Head->AvAudioTxBuf.CpuVa, DISPEXT_AV_BUF_SIZE, &TotalTx) != ASI_DCPDPTX_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    KeMemoryBarrier();

    Head->AvAudioReplyReceived = FALSE;
    Head->AvAudioReplyRetcode = 0xFFFFFFFFu;
    Head->AvAudioReplyLen = 0;
    Head->AvAudioCallIface = (uint16_t)Head->AvAudioChannel;
    Head->AvAudioCallGroup = Group;
    Head->AvAudioCallCommand = Command;
    Head->AvAudioCallPending = TRUE;

    if (Head->AvAudioWireV2 && Head->AvAudioInline) {
        size_t PayloadLen = 0;
        NTSTATUS St;

        Head->AvAudioCallTag = (Head->AvAudioTagCounter++) << 8;
        if (asi_dcp_av_pack_inline_call(
                Head->AvAudioCallTag, Group, Command, Data, DataLen, DataLen + DataPad,
                BufLen - ASI_DCPDPTX_SVC_CALL_HDR_SIZE, Head->AvMsgTx + DISPEXT_AFKV2_HDR_SIZE,
                DISPEXT_AV_MSG_SIZE - DISPEXT_AFKV2_HDR_SIZE, &PayloadLen) != ASI_DCP_AV_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        St = DispExtAvSendMessage(Head, DispExtAfkV2EncodeFrame(
            Head->AvMsgTx, DISPEXT_AV_MSG_SIZE, 0u, Head->AvAudioCallIface, 0ULL,
            DISPEXT_AFKV2_TYPE_STD_SVC, DISPEXT_AFKV2_CAT_COMMAND, 0u, NULL, PayloadLen));
        if (!NT_SUCCESS(St)) {
            return St;
        }
    } else if (Head->AvAudioWireV2) {
        uint8_t Oob[DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE];
        uint8_t FrameBuf[DISPEXT_AFKV2_HDR_SIZE + sizeof(Oob)];
        size_t FrameLen;
        uint8_t CmdId = (uint8_t)((++Head->AvAudioCmdId) & 0xFFu);

        RtlZeroMemory(Oob, sizeof(Oob));
        Oob[0] = 1u;
        Oob[1] = CmdId;
        DispExtPut32(Oob + 4u, (uint32_t)BufLen);
        DispExtPut64(Oob + 8u, Head->AvAudioRxBuf.Iova);
        DispExtPut64(Oob + 16u, Head->AvAudioTxBuf.Iova);
        DispExtPut32(Oob + 24u, (uint32_t)BufLen);
        DispExtPut32(Oob + 28u, (uint32_t)BufLen);

        FrameLen = DispExtAfkV2EncodeFrame(
            FrameBuf, sizeof(FrameBuf), (uint8_t)(Head->AvAudioSeq++), (uint16_t)Head->AvAudioChannel,
            0ULL, DISPEXT_AFKV2_TYPE_STD_SVC, DISPEXT_AFKV2_CAT_COMMAND, 0u,
            Oob, sizeof(Oob));
        if (FrameLen == 0 ||
            asi_dcp_afk_transport_tx(&Head->AfkAvAudio, 0u, 0u, FrameBuf, (uint32_t)FrameLen) != NTASI_AFK_OK) {
            return STATUS_IO_DEVICE_ERROR;
        }
    } else {
        struct ntasi_epic_cmd_msg CmdMsg;
        RtlZeroMemory(&CmdMsg, sizeof(CmdMsg));
        CmdMsg.hdr.version = 2u;
        CmdMsg.hdr.seq = Head->AvAudioSeq++;
        CmdMsg.sub.length = NTASI_EPIC_CMD_SIZE;
        CmdMsg.sub.version = 4u;
        CmdMsg.sub.category = NTASI_EPIC_CAT_COMMAND;
        CmdMsg.sub.type = ASI_DCPDPTX_EPIC_SUBTYPE_STD_SERVICE;
        CmdMsg.cmd.rxbuf = Head->AvAudioRxBuf.Iova;
        CmdMsg.cmd.txbuf = Head->AvAudioTxBuf.Iova;
        CmdMsg.cmd.rxlen = (uint32_t)BufLen;
        CmdMsg.cmd.txlen = (uint32_t)BufLen;

        if (asi_dcp_afk_transport_tx(
                &Head->AfkAvAudio, Head->AvAudioChannel, NTASI_EPIC_TYPE_COMMAND,
                &CmdMsg, sizeof(CmdMsg)) != NTASI_AFK_OK) {
            return STATUS_IO_DEVICE_ERROR;
        }
    }

    DeadlineMs = DispExtNowMs() + DISPEXT_AV_CALL_TIMEOUT_MS;
    while (!Head->AvAudioReplyReceived && DispExtNowMs() < DeadlineMs &&
           Head->State != APPLE_DISPEXT_STATE_ERROR &&
           (Head->Ctx == NULL || InterlockedCompareExchange(&Head->Ctx->Stopping, 0, 0) == 0)) {
        DispExtPumpOnce(Head);
        DispExtDrainAvAudioRx(Head);
        if (!Head->AvAudioReplyReceived) {
            DispExtSleepMs(1u);
        }
    }

    if (!Head->AvAudioReplyReceived) {
        return STATUS_IO_TIMEOUT;
    }
    if (Head->AvAudioReplyRetcode != 0u) {
        Head->AvAudioLastIoReturn = Head->AvAudioReplyRetcode;
        return STATUS_UNSUCCESSFUL;
    }

    KeMemoryBarrier();
    if (OutBuf != NULL && OutCap > 0u) {
        size_t CopyLen = OutCap;
        if (Head->AvAudioReplyLen > ASI_DCPDPTX_SVC_CALL_HDR_SIZE &&
            (size_t)(Head->AvAudioReplyLen - ASI_DCPDPTX_SVC_CALL_HDR_SIZE) < CopyLen) {
            CopyLen = (size_t)(Head->AvAudioReplyLen - ASI_DCPDPTX_SVC_CALL_HDR_SIZE);
        }
        RtlCopyMemory(OutBuf, Head->AvAudioRxBuf.CpuVa + ASI_DCPDPTX_SVC_CALL_HDR_SIZE, CopyLen);
        if (OutLen != NULL) {
            *OutLen = CopyLen;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DispExtAvAudioSvcCall(
    _Inout_ PDISPEXT_HEAD Head,
    _In_ uint16_t Group,
    _In_ uint32_t Command,
    _In_reads_bytes_opt_(DataLen) const void *Data,
    _In_ size_t DataLen,
    _In_ size_t DataPad,
    _Out_writes_bytes_opt_(OutCap) void *OutBuf,
    _In_ size_t OutCap,
    _Out_opt_ size_t *OutLen)
{
    NTSTATUS St = DispExtAvAudioSvcCallOnce(Head, Group, Command, Data, DataLen, DataPad,
                                            OutBuf, OutCap, OutLen);

    Head->AvAudioCallPending = FALSE;
    Head->AvAudioLastCall = ((uint32_t)Group << 16) | (Command & 0xFFFFu);
    Head->AvAudioLastStatus = (uint32_t)St;
    Head->AvAudioTelemetryDirty = TRUE;
    return St;
}

static VOID DispExtPublishAvBlob(
    _In_ PDISPEXT_HEAD Head,
    _In_reads_bytes_(Len) const uint8_t *Blob,
    _In_ size_t Len)
{
    DECLARE_UNICODE_STRING_SIZE(Name, 48);
    WDFKEY Key = NULL;

    if (Head->Ctx == NULL ||
        !NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Head->Ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &Key)) ||
        Key == NULL) {
        return;
    }
    if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Slot%uAvAudioUnreadElements", Head->SlotIndex))) {
        (VOID)WdfRegistryAssignValue(Key, &Name, REG_BINARY, (ULONG)Len, (PVOID)Blob);
    }
    WdfRegistryClose(Key);
}

static VOID DispExtPublishAvAudioTelemetry(_In_ PDISPEXT_HEAD Head)
{
    const struct { PCWSTR Name; ULONG Value; } Values[] = {
        { L"AvAudioEp",             (ULONG)Head->AvAudioEp },
        { L"AvAudioRxCount",        Head->AvAudioRxCount },
        { L"AvAudioAnnounced",      Head->AvAudioAnnounced ? 1u : 0u },
        { L"AvAudioPlugCount",      Head->AvAudioPlugCount },
        { L"AvAudioElements",       Head->AvElements.count },
        { L"AvAudioLinkOp",         Head->AvAudioLastLinkOp },
        { L"AvAudioLinkReply",      Head->AvAudioLastLinkReply },
        { L"AvAudioLinkQuery",      Head->AvAudioQueryState },
        { L"AvAudioAnnounces",      Head->AvAudioAnnounceCount },
        { L"AvAudioBadFrames",      Head->AvAudioBadFrames },
        { L"AvAudioDropped",        Head->AvRxMsg.dropped },
        { L"AvAudioTxBroken",       Head->AvAudioTxBroken ? 1u : 0u },
        { L"AvAudioLastCall",       Head->AvAudioLastCall },
        { L"AvAudioLastStatus",     Head->AvAudioLastStatus },
        { L"AvAudioLastIoReturn",   Head->AvAudioLastIoReturn },
        { L"AvAudioFwCalls",        Head->AvAudioFwCalls },
        { L"AvAudioLastFwCall",     Head->AvAudioLastFwCall },
        { L"AvAudioElementsLen",    Head->AvAudioElementsLen },
        { L"AvAudioElementsResult", Head->AvAudioElementsResult },
        { L"AvAudioChannels",       Head->AvCaps.max_channels },
        { L"AvAudioRates",          Head->AvCaps.rate_mask },
        { L"AvAudioBits",           Head->AvCaps.bitdepth_mask },
        { L"AvAudioUseCookie",      Head->AvAudioUseCookie ? 1u : 0u },
    };
    WDFKEY Key = NULL;
    ULONG i;

    if (Head->Ctx == NULL ||
        !NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Head->Ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &Key)) ||
        Key == NULL) {
        return;
    }
    for (i = 0; i < ARRAYSIZE(Values); i++) {
        DECLARE_UNICODE_STRING_SIZE(Name, 48);
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Slot%u%ws", Head->SlotIndex, Values[i].Name))) {
            (VOID)WdfRegistryAssignULong(Key, &Name, Values[i].Value);
        }
    }
    if (Head->AvAudioWireName[0] != '\0') {
        DECLARE_UNICODE_STRING_SIZE(Name, 48);
        DECLARE_UNICODE_STRING_SIZE(Service, 48);
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Slot%uAvAudioService", Head->SlotIndex)) &&
            NT_SUCCESS(RtlUnicodeStringPrintf(&Service, L"%hs", Head->AvAudioWireName))) {
            (VOID)WdfRegistryAssignUnicodeString(Key, &Name, &Service);
        }
    }
    WdfRegistryClose(Key);
}

static VOID DispExtAvAudioProbeElementsLocked(_Inout_ PDISPEXT_HEAD Head)
{
    uint8_t ReqHdr[ASI_DCP_AV_OSOBJ_HDR_SIZE];
    uint8_t *ReplyBuf;
    const size_t MaxOut = DISPEXT_AV_ELEMENTS_MAX;
    const size_t ReplyCap = ASI_DCP_AV_OSOBJ_HDR_SIZE + MaxOut;
    size_t GotLen = 0;
    NTSTATUS St;

    Head->AvAudioNeedsProbe = FALSE;
    RtlZeroMemory(&Head->AvElements, sizeof(Head->AvElements));
    asi_dcp_av_default_sink_caps(&Head->AvCaps);

    if (!Head->AvAudioAnnounced) {
        return;
    }

    ReplyBuf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, ReplyCap, DISPEXT_TAG);
    if (ReplyBuf != NULL) {
        if (asi_dcp_av_pack_osobj_req((uint64_t)MaxOut, ReqHdr) == ASI_DCP_AV_OK) {
            St = DispExtAvAudioSvcCall(Head, ASI_DCP_AV_GROUP_INFO, ASI_DCP_AV_V27_CMD_GET_ELEMENTS,
                                       ReqHdr, sizeof(ReqHdr), MaxOut, ReplyBuf, ReplyCap, &GotLen);
            if (NT_SUCCESS(St) && GotLen >= ASI_DCP_AV_OSOBJ_HDR_SIZE) {
                const uint8_t *Blob = NULL;
                size_t BlobLen = 0;
                int rc = asi_dcp_av_parse_osobj_reply(ReplyBuf, GotLen, &Blob, &BlobLen);

                if (rc == ASI_DCP_AV_OK) {
                    struct asi_dcp_av_sink_caps ParsedCaps;

                    Head->AvAudioElementsLen = (uint32_t)BlobLen;
                    rc = asi_dcp_av_parse_elements_blob(Blob, BlobLen, &Head->AvElements, &ParsedCaps);
                    if (rc == ASI_DCP_AV_OK) {
                        Head->AvCaps = ParsedCaps;
                        KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                                   "AppleDisplayExt: slot %u: %u audio elements (maxCh=%u rates=0x%x bits=0x%x)\n",
                                   Head->SlotIndex, Head->AvElements.count, Head->AvCaps.max_channels,
                                   Head->AvCaps.rate_mask, Head->AvCaps.bitdepth_mask));
                    } else {
                        DispExtPublishAvBlob(Head, Blob, BlobLen);
                    }
                }
                Head->AvAudioElementsResult = (uint32_t)rc;
            }
        }
        ExFreePoolWithTag(ReplyBuf, DISPEXT_TAG);
    }

    if (Head->AvElements.count != 0u) {
        Head->AvAudioNeedsNotifyPlug = TRUE;
    } else if (++Head->AvAudioProbeTries < DISPEXT_AV_PROBE_TRIES) {
        Head->AvAudioNeedsProbe = TRUE;
        Head->AvAudioNextProbeMs = DispExtNowMs() + 500ULL;
    }
}

static VOID DispExtAvAudioSendNotification(
    _In_ PDISPEXT_CONTEXT Ctx,
    _In_ BOOLEAN Connected,
    _In_ uint32_t SlotIndex,
    _In_opt_ const struct asi_dcp_av_sink_caps *Caps,
    _Inout_opt_ PDISPEXT_HEAD Head)
{
    AURORA_DCP_AV_AUDIO_CALLBACK_MSG Msg;

    if (Ctx == NULL || Ctx->AvCallbackObj == NULL || SlotIndex >= AURORA_DCP_EXT_MAX_PORTS) {
        return;
    }

    RtlZeroMemory(&Msg, sizeof(Msg));
    Msg.Magic = AURORA_DCP_AV_AUDIO_MAGIC;
    Msg.Version = AURORA_DCP_EXT_VERSION;
    Msg.Kind = Connected ? AURORA_DCP_AV_MSG_SINK_PLUG : AURORA_DCP_AV_MSG_SINK_UNPLUG;
    Msg.PortIndex = SlotIndex;
    Msg.Connected = Connected ? 1u : 0u;
    if (Connected && Caps != NULL) {
        Msg.MaxChannels = Caps->max_channels;
        Msg.RateMask = Caps->rate_mask;
        Msg.BitDepthMask = Caps->bitdepth_mask;
    }
    ExNotifyCallback(Ctx->AvCallbackObj, &Msg, NULL);
    if (Connected && Head != NULL) {
        Head->AvAudioPlugCount++;
    }
}

static int32_t DispExtAvAudioExecLinkOpLocked(
    _Inout_ PDISPEXT_HEAD Head,
    _Inout_ AURORA_DCP_AV_AUDIO_CALLBACK_MSG *Msg)
{
    uint32_t Cmd = asi_dcp_av_v27_command((enum asi_dcp_av_link_op)Msg->LinkOp);
    NTSTATUS St;

    if (!Head->AvAudioAnnounced || Msg->PortIndex != Head->SlotIndex ||
        Head->State < APPLE_DISPEXT_STATE_DPTX_READY ||
        Head->State == APPLE_DISPEXT_STATE_ERROR) {
        return ASI_DCP_AV_ERR_NOT_FOUND;
    }

    if (Msg->LinkOp == ASI_DCP_AV_OP_QUERY) {
        uint8_t Body[ASI_DCP_AV_LINK_BODY_SIZE];
        uint8_t Rep[ASI_DCP_AV_LINK_BODY_SIZE];
        size_t Got = 0;
        uint32_t FwSt = 0;

        Msg->LinkRunning = Head->AvAudioLinkRunning ? 1u : 0u;
        if (!Head->AvAudioOpen || !Head->AvAudioPrepared || Head->AvAudioUseCookie) {
            return ASI_DCP_AV_OK;
        }
        RtlZeroMemory(Rep, sizeof(Rep));
        if (asi_dcp_av_v27_pack_link_query(Body) == ASI_DCP_AV_OK &&
            NT_SUCCESS(DispExtAvAudioSvcCall(Head, ASI_DCP_AV_GROUP_LINK, Cmd, Body, sizeof(Body),
                                             0u, Rep, sizeof(Rep), &Got))) {
            (VOID)asi_dcp_av_v27_check_link_reply(Rep, Got, &FwSt);
            Head->AvAudioQueryState = FwSt;
        }
        return ASI_DCP_AV_OK;
    }
    if (Cmd == 0u) {
        return ASI_DCP_AV_ERR_ARGUMENT;
    }

    if (Msg->LinkOp == ASI_DCP_AV_OP_OPEN) {
        uint8_t OpenRep[ASI_DCP_AV_OPEN_SIZE];
        size_t Got = 0;
        BOOLEAN Retried = FALSE;
        if (Head->AvAudioOpen) {
            return ASI_DCP_AV_OK;
        }
        for (;;) {
            uint32_t Announced = Head->AvAudioAnnounceCount;
            ULONGLONG DeadlineMs = DispExtNowMs() + DISPEXT_AV_REPLACE_MS;

            RtlZeroMemory(OpenRep, sizeof(OpenRep));
            St = DispExtAvAudioSvcCall(Head, ASI_DCP_AV_GROUP_LINK, Cmd,
                                       NULL, 0u, ASI_DCP_AV_OPEN_SIZE,
                                       OpenRep, sizeof(OpenRep), &Got);
            if (St != STATUS_UNSUCCESSFUL || Retried ||
                !asi_dcp_av_ioreturn_is_replacing(Head->AvAudioReplyRetcode)) {
                break;
            }
            while (Head->AvAudioAnnounceCount == Announced && DispExtNowMs() < DeadlineMs) {
                DispExtPumpOnce(Head);
                DispExtDrainAvAudioRx(Head);
                DispExtSleepMs(1u);
            }
            if (Head->AvAudioAnnounceCount == Announced) {
                break;
            }
            Retried = TRUE;
        }
        if (!NT_SUCCESS(St)) {
            return ASI_DCP_AV_ERR_FIRMWARE;
        }
        if (asi_dcp_av_check_open_reply(OpenRep, Got) != ASI_DCP_AV_OK) {
            return ASI_DCP_AV_ERR_FIRMWARE;
        }
        Head->AvAudioOpen = TRUE;
        return ASI_DCP_AV_OK;
    }

    if (Msg->LinkOp == ASI_DCP_AV_OP_CLOSE) {
        uint8_t CloseRep[ASI_DCP_AV_CLOSE_SIZE];
        size_t Got = 0;
        if (!Head->AvAudioOpen) {
            return ASI_DCP_AV_OK;
        }
        RtlZeroMemory(CloseRep, sizeof(CloseRep));
        St = DispExtAvAudioSvcCall(Head, ASI_DCP_AV_GROUP_LINK, Cmd,
                                   NULL, 0u, ASI_DCP_AV_CLOSE_SIZE,
                                   CloseRep, sizeof(CloseRep), &Got);
        Head->AvAudioOpen = FALSE;
        Head->AvAudioPrepared = FALSE;
        Head->AvAudioLinkRunning = FALSE;
        if (!NT_SUCCESS(St)) {
            return ASI_DCP_AV_ERR_FIRMWARE;
        }
        return asi_dcp_av_check_close_reply(CloseRep, Got);
    }

    if ((Msg->LinkOp == ASI_DCP_AV_OP_STOP && !Head->AvAudioLinkRunning) ||
        (Msg->LinkOp == ASI_DCP_AV_OP_UNPREPARE && !Head->AvAudioPrepared)) {
        return ASI_DCP_AV_OK;
    }
    if (!Head->AvAudioOpen ||
        (Msg->LinkOp == ASI_DCP_AV_OP_START && !Head->AvAudioPrepared)) {
        return ASI_DCP_AV_ERR_NOT_FOUND;
    }

    {
        uint8_t Body[ASI_DCP_AV_LINK_BODY_SIZE];
        uint8_t Rep[ASI_DCP_AV_LINK_BODY_SIZE];
        size_t Got = 0;
        int CheckRc;

        if (Msg->LinkOp == ASI_DCP_AV_OP_PREPARE) {
            if (Head->AvElements.count == 0u) {
                DispExtAvAudioProbeElementsLocked(Head);
                Head->AvAudioNeedsNotifyPlug = FALSE;
            }
            if (asi_dcp_av_select_cookie(&Head->AvElements,
                                         Msg->SampleRate ? Msg->SampleRate : 48000u,
                                         Msg->SampleBits ? Msg->SampleBits : 24u,
                                         Msg->Channels ? Msg->Channels : 2u,
                                         Head->AvLinkCookie, &Head->AvLinkCookieLen) != ASI_DCP_AV_OK) {
                return ASI_DCP_AV_ERR_NOT_FOUND;
            }
            Head->AvLinkChannels = Msg->Channels ? Msg->Channels : 2u;
            Head->AvLinkBits = Msg->SampleBits ? Msg->SampleBits : 24u;
            Head->AvLinkRate = Msg->SampleRate ? Msg->SampleRate : 48000u;
            Head->AvAudioUseCookie = !Head->AvAudioWireV2;
        }

        if (Head->AvAudioUseCookie) {
            if (asi_dcp_av_pack_link_body(Head->AvLinkCookie, Head->AvLinkCookieLen, Body) != ASI_DCP_AV_OK) {
                return ASI_DCP_AV_ERR_RANGE;
            }
        } else {
            if (asi_dcp_av_v27_pack_link_format(Head->AvLinkChannels, Head->AvLinkBits,
                                                Head->AvLinkRate, Body) != ASI_DCP_AV_OK) {
                return ASI_DCP_AV_ERR_RANGE;
            }
        }

        RtlZeroMemory(Rep, sizeof(Rep));
        St = DispExtAvAudioSvcCall(Head, ASI_DCP_AV_GROUP_LINK, Cmd,
                                   Body, sizeof(Body), 0u,
                                   Rep, sizeof(Rep), &Got);
        Head->AvAudioLastLinkOp = Msg->LinkOp;
        Head->AvAudioLastLinkReply = 0xFFFFFFFFu;
        if (NT_SUCCESS(St)) {
            CheckRc = Head->AvAudioUseCookie
                ? asi_dcp_av_check_link_reply(Rep, Got, &Head->AvAudioLastLinkReply)
                : asi_dcp_av_v27_check_link_reply(Rep, Got, &Head->AvAudioLastLinkReply);
        } else {
            CheckRc = ASI_DCP_AV_ERR_FIRMWARE;
        }

        /* Automatic fallback on PREPARE if firmware expects 14.7 cookie body instead of v27 format body. */
        if (CheckRc != ASI_DCP_AV_OK && Msg->LinkOp == ASI_DCP_AV_OP_PREPARE &&
            !Head->AvAudioUseCookie && Head->AvLinkCookieLen != 0u &&
            asi_dcp_av_pack_link_body(Head->AvLinkCookie, Head->AvLinkCookieLen, Body) == ASI_DCP_AV_OK) {
            uint32_t CookieFwSt = 0xFFFFFFFFu;
            RtlZeroMemory(Rep, sizeof(Rep));
            Got = 0;
            St = DispExtAvAudioSvcCall(Head, ASI_DCP_AV_GROUP_LINK, Cmd,
                                       Body, sizeof(Body), 0u,
                                       Rep, sizeof(Rep), &Got);
            if (NT_SUCCESS(St) &&
                asi_dcp_av_check_link_reply(Rep, Got, &CookieFwSt) == ASI_DCP_AV_OK) {
                Head->AvAudioUseCookie = TRUE;
                Head->AvAudioLastLinkReply = CookieFwSt;
                CheckRc = ASI_DCP_AV_OK;
            }
        }

        if (CheckRc != ASI_DCP_AV_OK) {
            KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleDisplayExt: slot %u EP 0x%02x link cmd %u failed fw_status=0x%x\n",
                       Head->SlotIndex, Head->AvAudioEp, Cmd, Head->AvAudioLastLinkReply));
            return ASI_DCP_AV_ERR_FIRMWARE;
        }
        if (Msg->LinkOp == ASI_DCP_AV_OP_PREPARE) {
            Head->AvAudioPrepared = TRUE;
        } else if (Msg->LinkOp == ASI_DCP_AV_OP_START) {
            Head->AvAudioLinkRunning = TRUE;
        } else if (Msg->LinkOp == ASI_DCP_AV_OP_STOP) {
            Head->AvAudioLinkRunning = FALSE;
        } else if (Msg->LinkOp == ASI_DCP_AV_OP_UNPREPARE) {
            Head->AvAudioPrepared = FALSE;
            Head->AvAudioLinkRunning = FALSE;
        }
        return ASI_DCP_AV_OK;
    }
}

static VOID DispExtAvAudioShutdownLocked(_Inout_ PDISPEXT_HEAD Head)
{
    static const uint32_t Ops[] = {
        ASI_DCP_AV_OP_STOP, ASI_DCP_AV_OP_UNPREPARE, ASI_DCP_AV_OP_CLOSE
    };
    uint32_t i;

    if (Head->AvAudioAnnounced && Head->AvAudioOpen) {
        for (i = 0; i < ARRAYSIZE(Ops); i++) {
            AURORA_DCP_AV_AUDIO_CALLBACK_MSG Msg;
            RtlZeroMemory(&Msg, sizeof(Msg));
            Msg.PortIndex = Head->SlotIndex;
            Msg.LinkOp = Ops[i];
            (VOID)DispExtAvAudioExecLinkOpLocked(Head, &Msg);
        }
    }
    Head->AvAudioOpen = FALSE;
    Head->AvAudioPrepared = FALSE;
    Head->AvAudioLinkRunning = FALSE;
    Head->AvAudioNeedsNotifyPlug = FALSE;
    Head->AvAudioNeedsNotifyUnplug = TRUE;
}

static VOID DispExtAvAudioCallback(
    _In_opt_ PVOID CallbackContext,
    _In_opt_ PVOID Argument1,
    _In_opt_ PVOID Argument2)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)CallbackContext;
    AURORA_DCP_AV_AUDIO_CALLBACK_MSG *Msg = (AURORA_DCP_AV_AUDIO_CALLBACK_MSG *)Argument1;
    uint32_t i;

    UNREFERENCED_PARAMETER(Argument2);

    if (Ctx == NULL || Msg == NULL ||
        Msg->Magic != AURORA_DCP_AV_AUDIO_MAGIC ||
        Msg->Version != AURORA_DCP_EXT_VERSION) {
        return;
    }

    if (Msg->Kind == AURORA_DCP_AV_MSG_QUERY_SINKS) {
        if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
            return;
        }
        KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
        for (i = 0; i < DISPEXT_ADT_MAX_SLOTS && i < AURORA_DCP_EXT_MAX_PORTS; i++) {
            PDISPEXT_HEAD Head = Ctx->Heads[i];
            if (Head != NULL && Head->AvAudioAnnounced && !Head->AvAudioTerminating &&
                Head->State == APPLE_DISPEXT_STATE_STREAMING &&
                Head->AvElements.count != 0u) {
                Head->AvAudioNeedsNotifyPlug = TRUE;
            }
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
        return;
    }

    if (Msg->Kind == AURORA_DCP_AV_MSG_POWER_HOLD) {
        Msg->Status = ASI_DCP_AV_OK;
        return;
    }

    if (Msg->Kind == AURORA_DCP_AV_MSG_LINK_OP) {
        if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
            Msg->Status = ASI_DCP_AV_ERR_RANGE;
            return;
        }
        if (Msg->PortIndex >= DISPEXT_ADT_MAX_SLOTS) {
            Msg->Status = ASI_DCP_AV_ERR_NOT_FOUND;
            return;
        }
        KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
        if (Ctx->Heads[Msg->PortIndex] != NULL) {
            Msg->Status = DispExtAvAudioExecLinkOpLocked(Ctx->Heads[Msg->PortIndex], Msg);
        } else {
            Msg->Status = ASI_DCP_AV_ERR_NOT_FOUND;
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
    }
}

/* -------------------------------------------------------------------------
 * Scanout drawing + iBoot swap helpers
 * ------------------------------------------------------------------------- */

static VOID DispExtDrawTestPattern(
    _Out_writes_bytes_(Stride * Height) uint8_t *Buf,
    _In_ uint32_t Width,
    _In_ uint32_t Height,
    _In_ uint32_t Stride,
    _In_ uint32_t Variant)
{
    /* Classic 8-bar SMPTE BGRA (0xAARRGGBB in LE memory: B, G, R, A) */
    static const uint32_t Bars[8] = {
        0xFFEBEBEBu, /* White   */
        0xFFEBEB10u, /* Yellow  */
        0xFF10EBEBu, /* Cyan    */
        0xFF10EB10u, /* Green   */
        0xFFEB10EBu, /* Magenta */
        0xFFEB1010u, /* Red     */
        0xFF1010EBu, /* Blue    */
        0xFF101010u, /* Black   */
    };
    uint32_t y, x;
    uint32_t BarHeight = (Height * 3u) / 4u;

    for (y = 0; y < Height; y++) {
        uint32_t *Row = (uint32_t *)(Buf + (size_t)y * Stride);
        for (x = 0; x < Width; x++) {
            uint32_t Px;
            if (y < BarHeight) {
                uint32_t idx = ((x * 8u) / Width + Variant) & 7u;
                Px = Bars[idx];
            } else {
                uint8_t r = (uint8_t)((x * 255u) / (Width ? Width : 1u));
                uint8_t g = (uint8_t)(((y - BarHeight) * 255u) / ((Height - BarHeight) ? (Height - BarHeight) : 1u));
                uint8_t b = (uint8_t)(255u - r);
                Px = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            }
            Row[x] = Px;
        }
    }
    DispExtDrainWriteCombine();
}

static NTSTATUS DispExtSwapBuffer(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _Inout_ PDISPEXT_HEAD Head,
    _In_ uint32_t FbIndex)
{
    uint8_t Req[256];
    uint8_t Resp[128];
    size_t ReqLen = 0, RespLen = 0;
    uint8_t Layer[ASI_DCP_LAYER_SIZE];
    uint8_t Src[ASI_DCP_RECT_SIZE];
    uint8_t Dst[ASI_DCP_RECT_SIZE];
    uint32_t SwapId = 0;
    uint32_t PrevFront = Ctx->FrontFb;
    int rc;

    if (Head == NULL || FbIndex >= DISPEXT_FB_COUNT || !Head->FbMapped[FbIndex]) {
        return STATUS_INVALID_PARAMETER;
    }

    uint32_t Fmt = Ctx->LayerFmt ? Ctx->LayerFmt : ASI_DCP_FMT_BGRA;
    uint32_t Cs  = Ctx->LayerFmt ? Ctx->LayerColorspace : 2u;
    uint32_t Eotf = Ctx->LayerEotf ? Ctx->LayerEotf : ASI_DCP_EOTF_GAMMA_SDR;

    if (Ctx->UseSetSurface || Head->IbootWireV2) {
        ReqLen = asi_dcp_ib_set_surface_pack(
            Head->FbIova[FbIndex],
            Ctx->Status.ActiveStride,
            ASI_DCP_ADDR_PLANAR,
            Ctx->Status.ActiveWidth,
            Ctx->Status.ActiveHeight,
            Fmt,
            Cs,
            Eotf,
            ASI_DCP_XFRM_NONE,
            Req);
        rc = DispExtIbootCmd(
            Head, ASI_DCP_IB_OP_SET_SURFACE, Req, ReqLen, NULL, 0u, NULL, TRUE);
        if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
            Ctx->Status.LastError = rc;
            return STATUS_IO_DEVICE_ERROR;
        }
        if (PrevFront < DISPEXT_FB_COUNT && PrevFront != FbIndex) {
            Ctx->FbSupersededUs[PrevFront] = DispExtNowUs();
        }
        Ctx->FbSupersededUs[FbIndex] = 0ULL;
        Ctx->FrontFb = FbIndex;
        Ctx->Status.SwapCount++;
        return STATUS_SUCCESS;
    }

    /* 1. SWAP_BEGIN */
    ReqLen = asi_dcp_ib_swap_begin_pack(Req);
    rc = DispExtIbootCmd(
        Head, ASI_DCP_IB_OP_SWAP_BEGIN, Req, ReqLen, Resp, sizeof(Resp), &RespLen, FALSE);
    if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
        Ctx->Status.LastError = rc;
        return STATUS_IO_DEVICE_ERROR;
    }
    if (RespLen >= ASI_DCP_IB_RXHDR_SIZE + ASI_DCP_SWAP_START_RESP_SIZE) {
        (void)asi_dcp_ib_swap_begin_parse(
            Resp + ASI_DCP_IB_RXHDR_SIZE, RespLen - ASI_DCP_IB_RXHDR_SIZE, &SwapId);
    }

    /* 2. SWAP_SET_LAYER (v13.3+ 216-byte layout) */
    asi_dcp_layer_pack(
        Head->FbIova[FbIndex],
        Ctx->Status.ActiveStride,
        ASI_DCP_ADDR_PLANAR,
        Ctx->Status.ActiveWidth,
        Ctx->Status.ActiveHeight,
        Fmt,
        Cs,
        Eotf,
        ASI_DCP_XFRM_NONE,
        Layer);
    asi_dcp_rect_pack(Ctx->Status.ActiveWidth, Ctx->Status.ActiveHeight, 0u, 0u, Src);
    asi_dcp_rect_pack(Ctx->Status.ActiveWidth, Ctx->Status.ActiveHeight, 0u, 0u, Dst);

    rc = asi_dcp_ib_swap_set_layer_pack(TRUE, 0u, Layer, Src, Dst, Req, sizeof(Req), &ReqLen);
    if (rc != ASI_DCP_OK) {
        Ctx->Status.LastError = rc;
        return STATUS_INVALID_PARAMETER;
    }
    RespLen = 0;
    rc = DispExtIbootCmd(
        Head, ASI_DCP_IB_OP_SWAP_SET_LAYER, Req, ReqLen, Resp, sizeof(Resp), &RespLen, FALSE);
    if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
        Ctx->Status.LastError = rc;
        return STATUS_IO_DEVICE_ERROR;
    }

    /* 3. SWAP_END */
    ReqLen = asi_dcp_ib_swap_end_pack(Req);
    RespLen = 0;
    rc = DispExtIbootCmd(
        Head, ASI_DCP_IB_OP_SWAP_END, Req, ReqLen, Resp, sizeof(Resp), &RespLen, FALSE);
    if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
        Ctx->Status.LastError = rc;
        return STATUS_IO_DEVICE_ERROR;
    }

    if (PrevFront < DISPEXT_FB_COUNT && PrevFront != FbIndex) {
        Ctx->FbSupersededUs[PrevFront] = DispExtNowUs();
    }
    Ctx->FbSupersededUs[FbIndex] = 0ULL;
    Ctx->FrontFb = FbIndex;
    Ctx->Status.SwapCount++;
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * Multi-SoC hardware discovery (PnP _CRS -> live Aura EL2 ADT -> T8142 fallback)
 * ------------------------------------------------------------------------- */

static BOOLEAN DispExtMatchIndexedNode(
    const char *Name,
    uint32_t NameLen,
    const char *Prefix,
    uint32_t *OutIndex)
{
    size_t pLen = strlen(Prefix);
    uint32_t actualLen = 0;

    while (actualLen < NameLen && Name[actualLen] != '\0') {
        actualLen++;
    }
    if (actualLen < pLen) {
        return FALSE;
    }
    if (memcmp(Name, Prefix, pLen) != 0) {
        return FALSE;
    }
    if (actualLen == pLen) {
        /* Unindexed node (e.g. /arm-io/dcpext, /arm-io/dart-dcpext on M1/M2/M3) -> slot 0 */
        *OutIndex = 0u;
        return TRUE;
    }
    if (actualLen == pLen + 1u && Name[pLen] >= '0' && Name[pLen] < (char)('0' + DISPEXT_ADT_MAX_SLOTS)) {
        *OutIndex = (uint32_t)(Name[pLen] - '0');
        return TRUE;
    }
    return FALSE;
}

static uint64_t DispExtTranslateArmIoBus(const DISPEXT_ADT_SCAN *Scan, uint64_t BusAddr)
{
    uint32_t i;
    for (i = 0; i < Scan->RangeCount; i++) {
        uint64_t start = Scan->Ranges[i].BusAddr;
        uint64_t size  = Scan->Ranges[i].Size;
        if (BusAddr >= start && (BusAddr - start) < size) {
            return Scan->Ranges[i].ParentAddr + (BusAddr - start);
        }
    }
    return BusAddr;
}

static int DispExtAdtScanCallback(
    const char *const *Path,
    const uint32_t *PathLen,
    uint32_t Depth,
    const char *PropName,
    const uint8_t *PropVal,
    uint32_t PropSize,
    uint32_t PropRawSize,
    void *UserCtx)
{
    DISPEXT_ADT_SCAN *Scan = (DISPEXT_ADT_SCAN *)UserCtx;
    uint32_t slot = 0;
    (void)PropRawSize;

    if (Depth == 1u && AppleAdtStrEq(Path[1], PathLen[1], "arm-io")) {
        if (AppleAdtStrEq(PropName, 32u, "ranges") && PropSize >= 24u) {
            uint32_t n = PropSize / 24u;
            uint32_t i;
            if (n > DISPEXT_ADT_MAX_RANGES) n = DISPEXT_ADT_MAX_RANGES;
            Scan->RangeCount = n;
            for (i = 0; i < n; i++) {
                const uint8_t *e = PropVal + (size_t)i * 24u;
                Scan->Ranges[i].BusAddr    = AppleAdtRd64(e + 0u);
                Scan->Ranges[i].ParentAddr = AppleAdtRd64(e + 8u);
                Scan->Ranges[i].Size       = AppleAdtRd64(e + 16u);
            }
        }
        return 1;
    }

    if (Depth < 2u || !AppleAdtStrEq(Path[1], PathLen[1], "arm-io")) {
        return 1;
    }

    if (Depth == 2u) {
        if (DispExtMatchIndexedNode(Path[2], PathLen[2], "dcpext", &slot)) {
            if (AppleAdtStrEq(PropName, 32u, "reg") && PropSize >= 16u) {
                Scan->Slots[slot].CoprocBus  = AppleAdtRd64(PropVal + 0u);
                Scan->Slots[slot].CoprocSize = AppleAdtRd64(PropVal + 8u);
                Scan->Slots[slot].HasCoproc  = TRUE;
            } else if ((AppleAdtStrEq(PropName, 32u, "power-gates") ||
                        AppleAdtStrEq(PropName, 32u, "clock-gates")) &&
                       PropSize >= 4u && Scan->Slots[slot].PowerGateId == 0u) {
                Scan->Slots[slot].PowerGateId = AppleAdtRd32(PropVal);
            }
        } else if (DispExtMatchIndexedNode(Path[2], PathLen[2], "dart-dcpext", &slot)) {
            if (AppleAdtStrEq(PropName, 32u, "reg") && PropSize >= 16u) {
                Scan->Slots[slot].DcpDartBus  = AppleAdtRd64(PropVal + 0u);
                Scan->Slots[slot].DcpDartSize = AppleAdtRd64(PropVal + 8u);
                Scan->Slots[slot].HasDcpDart  = TRUE;
            } else if (AppleAdtStrEq(PropName, 32u, "compatible")) {
                if (AppleAdtCompatListContains(PropVal, PropSize, "dart,t8020")) {
                    Scan->Slots[slot].DcpDartIsT8020 = TRUE;
                } else if (AppleAdtCompatListContains(PropVal, PropSize, "dart,t6000")) {
                    Scan->Slots[slot].DcpDartIsT6000 = TRUE;
                }
            }
        } else if (DispExtMatchIndexedNode(Path[2], PathLen[2], "dart-dispext", &slot)) {
            if (AppleAdtStrEq(PropName, 32u, "reg") && PropSize >= 16u) {
                Scan->Slots[slot].DispDartBus  = AppleAdtRd64(PropVal + 0u);
                Scan->Slots[slot].DispDartSize = AppleAdtRd64(PropVal + 8u);
                Scan->Slots[slot].HasDispDart  = TRUE;
            } else if (AppleAdtStrEq(PropName, 32u, "compatible")) {
                if (AppleAdtCompatListContains(PropVal, PropSize, "dart,t8020")) {
                    Scan->Slots[slot].DispDartIsT8020 = TRUE;
                } else if (AppleAdtCompatListContains(PropVal, PropSize, "dart,t6000")) {
                    Scan->Slots[slot].DispDartIsT6000 = TRUE;
                }
            }
        }
        return 1;
    }

    if (Depth == 3u) {
        uint32_t childSlot = 0;
        if (DispExtMatchIndexedNode(Path[2], PathLen[2], "dart-dcpext", &slot)) {
            if (DispExtMatchIndexedNode(Path[3], PathLen[3], "mapper-dcpext", &childSlot) &&
                AppleAdtStrEq(PropName, 32u, "reg") && PropSize >= 4u) {
                Scan->Slots[slot].DcpDartSid = AppleAdtRd32(PropVal);
                Scan->Slots[slot].HasDcpSid  = TRUE;
            }
        } else if (DispExtMatchIndexedNode(Path[2], PathLen[2], "dart-dispext", &slot)) {
            if (DispExtMatchIndexedNode(Path[3], PathLen[3], "mapper-dispext", &childSlot) &&
                AppleAdtStrEq(PropName, 32u, "reg") && PropSize >= 4u) {
                Scan->Slots[slot].DispDartSid = AppleAdtRd32(PropVal);
                Scan->Slots[slot].HasDispSid  = TRUE;
            }
        }
    }
    return 1;
}

static VOID DispExtEnsureAdtScanned(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    PHYSICAL_ADDRESS AdtPa;
    const uint8_t *AdtProbe = NULL;
    uint32_t ChipId = 0u;
    uint32_t s;

    if (Ctx->AdtScanned) {
        return;
    }
    Ctx->AdtScanned = TRUE;
    Ctx->AdtValidSlotCount = 0u;
    RtlZeroMemory(Ctx->AdtSlots, sizeof(Ctx->AdtSlots));

#if defined(_M_ARM64)
    {
        uint64_t Mmfr0 = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 7, 0));
        AdtPa.QuadPart = (LONGLONG)AppleAdtAuraEl2PaFromMmfr0(Mmfr0);
    }
#else
    AdtPa.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;
#endif
    AdtProbe = (const uint8_t *)MmMapIoSpaceEx(AdtPa, APPLE_ADT_PROBE_BYTES, PAGE_READONLY);
    if (AdtProbe != NULL) {
        ChipId = AppleAdtDetectChipId(AdtProbe, APPLE_ADT_PROBE_BYTES);
        MmUnmapIoSpace((PVOID)AdtProbe, APPLE_ADT_PROBE_BYTES);
    }
    if (ChipId == 0u) {
        return;
    }
    Ctx->ChipId = ChipId;

    {
        uint32_t FullSize = AppleAdtMapBytesForChip(ChipId);
        const uint8_t *AdtFull = (const uint8_t *)MmMapIoSpaceEx(AdtPa, FullSize, PAGE_READONLY);
        if (AdtFull != NULL) {
            DISPEXT_ADT_SCAN *Scan = (DISPEXT_ADT_SCAN *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, sizeof(*Scan), DISPEXT_TAG);
            if (Scan != NULL) {
                RtlZeroMemory(Scan, sizeof(*Scan));
                if (AppleAdtWalkProps(AdtFull, FullSize, DispExtAdtScanCallback, Scan)) {
                    for (s = 0u; s < DISPEXT_ADT_MAX_SLOTS; s++) {
                        const DISPEXT_ADT_SLOT *Src = &Scan->Slots[s];
                        if (Src->HasCoproc && Src->HasDcpDart && Src->HasDispDart &&
                            Src->CoprocSize >= (DISPEXT_DEFAULT_MBOX_OFF + 0x4000u)) {
                            DISPEXT_RESOLVED_SLOT *Dst = &Ctx->AdtSlots[s];
                            Dst->Valid          = TRUE;
                            Dst->CoprocPa       = DispExtTranslateArmIoBus(Scan, Src->CoprocBus);
                            Dst->CoprocSize     = (Src->CoprocSize >= 0x10000u) ? 0x10000u : Src->CoprocSize;
                            Dst->DcpDartPa      = DispExtTranslateArmIoBus(Scan, Src->DcpDartBus);
                            Dst->DcpDartSize    = (Src->DcpDartSize >= 0x4000u && Src->DcpDartSize <= 0x40000u)
                                                      ? Src->DcpDartSize : 0x4000u;
                            Dst->DispDartPa     = DispExtTranslateArmIoBus(Scan, Src->DispDartBus);
                            Dst->DispDartSize   = (Src->DispDartSize >= 0x4000u && Src->DispDartSize <= 0x40000u)
                                                      ? Src->DispDartSize : 0x4000u;
                            Dst->DcpDartIsT6000  = Src->DcpDartIsT6000;
                            Dst->DispDartIsT6000 = Src->DispDartIsT6000;
                            Dst->DcpDartIsT8020  = Src->DcpDartIsT8020;
                            Dst->DispDartIsT8020 = Src->DispDartIsT8020;
                            Dst->HasDcpSid       = Src->HasDcpSid;
                            Dst->DcpDartSid      = Src->DcpDartSid;
                            Dst->HasDispSid      = Src->HasDispSid;
                            Dst->DispDartSid     = Src->DispDartSid;
                            if (Src->PowerGateId != 0u) {
                                Dst->PmgrPsCount = AppleAdtResolvePmgrPsChain(
                                    AdtFull, FullSize, Src->PowerGateId,
                                    Dst->PmgrPsPas, APPLE_ADT_PMGR_MAX_CHAIN);
                            }
                            Ctx->AdtValidSlotCount++;
                        }
                    }
                }
                ExFreePoolWithTag(Scan, DISPEXT_TAG);
            }
            MmUnmapIoSpace((PVOID)AdtFull, FullSize);
        }
    }
}

/* Map USB-C port index to the matching dcpext slot (matching AppleTypeC / Mu crossbar routing). */
static uint32_t DispExtSelectSlotForPort(_Inout_ PDISPEXT_CONTEXT Ctx, _In_ uint32_t PortIndex)
{
    uint32_t Slot;
    if (Ctx->PnpMemCount >= 3u) {
        return 0u;
    }
    DispExtEnsureAdtScanned(Ctx);
    if (Ctx->AdtValidSlotCount > 0u) {
        if (PortIndex < DISPEXT_ADT_MAX_SLOTS && Ctx->AdtSlots[PortIndex].Valid) {
            return PortIndex;
        }
        Slot = PortIndex % Ctx->AdtValidSlotCount;
        if (Slot < DISPEXT_ADT_MAX_SLOTS && Ctx->AdtSlots[Slot].Valid) {
            return Slot;
        }
        for (Slot = 0u; Slot < DISPEXT_ADT_MAX_SLOTS; Slot++) {
            if (Ctx->AdtSlots[Slot].Valid) {
                return Slot;
            }
        }
        return 0u;
    }
    /* T8142 fallback when ADT is unavailable */
    return (PortIndex == 0u) ? 0u : 1u;
}

static VOID DispExtPublishHwTelemetry(_In_ PDISPEXT_CONTEXT Ctx, _In_ PDISPEXT_HEAD Head)
{
    WDFKEY Key = NULL;
    NTSTATUS St;
    DECLARE_CONST_UNICODE_STRING(vHwSource,   L"HwSource");
    DECLARE_CONST_UNICODE_STRING(vChipId,     L"ChipId");
    DECLARE_CONST_UNICODE_STRING(vPortIndex,  L"PortIndex");
    DECLARE_CONST_UNICODE_STRING(vSlotIndex,  L"SlotIndex");
    DECLARE_CONST_UNICODE_STRING(vCoprocPaLo, L"CoprocPaLo");
    DECLARE_CONST_UNICODE_STRING(vCoprocPaHi, L"CoprocPaHi");
    DECLARE_CONST_UNICODE_STRING(vDcpDartSid, L"DcpDartSid");
    DECLARE_CONST_UNICODE_STRING(vDispDartSid, L"DispDartSid");

    St = WdfDeviceOpenRegistryKey(
        Ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &Key);
    if (!NT_SUCCESS(St) || Key == NULL) {
        return;
    }
    (VOID)WdfRegistryAssignULong(Key, &vHwSource, Head->HwSource);
    (VOID)WdfRegistryAssignULong(Key, &vChipId, Ctx->ChipId);
    (VOID)WdfRegistryAssignULong(Key, &vPortIndex, Head->PortIndex);
    (VOID)WdfRegistryAssignULong(Key, &vSlotIndex, Head->SlotIndex);
    (VOID)WdfRegistryAssignULong(Key, &vCoprocPaLo, (ULONG)(Head->CoprocPa & 0xFFFFFFFFULL));
    (VOID)WdfRegistryAssignULong(Key, &vCoprocPaHi, (ULONG)(Head->CoprocPa >> 32));
    (VOID)WdfRegistryAssignULong(Key, &vDcpDartSid, Head->DcpDartSid);
    (VOID)WdfRegistryAssignULong(Key, &vDispDartSid, Head->DispDartSid);
    WdfRegistryClose(Key);
}

static NTSTATUS DispExtResolveHeadHardware(_Inout_ PDISPEXT_CONTEXT Ctx, _Inout_ PDISPEXT_HEAD Head)
{
    uint32_t SlotIdx = Head->SlotIndex;
    const DISPEXT_RESOLVED_SLOT *AdtSlot = NULL;

    Head->MboxOffset = DISPEXT_DEFAULT_MBOX_OFF;
    DispExtEnsureAdtScanned(Ctx);
    if (SlotIdx < DISPEXT_ADT_MAX_SLOTS && Ctx->AdtSlots[SlotIdx].Valid) {
        AdtSlot = &Ctx->AdtSlots[SlotIdx];
    } else if (Ctx->AdtSlots[0].Valid) {
        AdtSlot = &Ctx->AdtSlots[0];
    }

    /* Tier 1: PnP _CRS memory descriptors (Coproc, DcpDart, DispDart) */
    if (Ctx->PnpMemCount >= 3u && Ctx->PnpMemLen[0] >= (DISPEXT_DEFAULT_MBOX_OFF + 0x4000u)) {
        Head->CoprocPa        = (uint64_t)Ctx->PnpMemPa[0].QuadPart;
        Head->CoprocSize      = (Ctx->PnpMemLen[0] >= 0x10000u) ? 0x10000u : Ctx->PnpMemLen[0];
        Head->DcpDartPa       = (uint64_t)Ctx->PnpMemPa[1].QuadPart;
        Head->DcpDartSize     = Ctx->PnpMemLen[1];
        Head->DispDartPa      = (uint64_t)Ctx->PnpMemPa[2].QuadPart;
        Head->DispDartSize    = Ctx->PnpMemLen[2];
        Head->DcpDartIsT6000  = (AdtSlot != NULL) ? AdtSlot->DcpDartIsT6000 : FALSE;
        Head->DispDartIsT6000 = (AdtSlot != NULL) ? AdtSlot->DispDartIsT6000 : FALSE;
        Head->DcpDartIsT8020  = (AdtSlot != NULL) ? AdtSlot->DcpDartIsT8020 : FALSE;
        Head->DispDartIsT8020 = (AdtSlot != NULL) ? AdtSlot->DispDartIsT8020 : FALSE;
        Head->DcpDartSid      = (AdtSlot != NULL && AdtSlot->HasDcpSid) ? AdtSlot->DcpDartSid : T8142_DART_DCPEXT0_SID;
        Head->DispDartSid     = (AdtSlot != NULL && AdtSlot->HasDispSid) ? AdtSlot->DispDartSid : T8142_DART_DISPEXT0_SID;
        Head->HwSource        = DISPEXT_HW_SOURCE_PNP;
    } else if (AdtSlot != NULL) {
        /* Tier 2: Dynamic live ADT discovery across all Apple Silicon SoCs */
        Head->CoprocPa        = AdtSlot->CoprocPa;
        Head->CoprocSize      = (SIZE_T)AdtSlot->CoprocSize;
        Head->DcpDartPa       = AdtSlot->DcpDartPa;
        Head->DcpDartSize     = (SIZE_T)AdtSlot->DcpDartSize;
        Head->DispDartPa      = AdtSlot->DispDartPa;
        Head->DispDartSize    = (SIZE_T)AdtSlot->DispDartSize;
        Head->DcpDartIsT6000  = AdtSlot->DcpDartIsT6000;
        Head->DispDartIsT6000 = AdtSlot->DispDartIsT6000;
        Head->DcpDartIsT8020  = AdtSlot->DcpDartIsT8020;
        Head->DispDartIsT8020 = AdtSlot->DispDartIsT8020;
        Head->DcpDartSid      = AdtSlot->HasDcpSid ? AdtSlot->DcpDartSid
                                                   : (AdtSlot->DcpDartIsT6000 ? 0u : T8142_DART_DCPEXT0_SID);
        Head->DispDartSid     = AdtSlot->HasDispSid ? AdtSlot->DispDartSid : 0u;
        Head->PmgrPsCount     = AdtSlot->PmgrPsCount;
        RtlCopyMemory(Head->PmgrPsPas, AdtSlot->PmgrPsPas, sizeof(Head->PmgrPsPas));
        Head->HwSource        = DISPEXT_HW_SOURCE_ADT;
    } else if (Ctx->ChipId == 0u || Ctx->ChipId == 0x8142u) {
        /* Tier 3: T8142 fallback when ADT is unavailable */
        BOOLEAN IsSlot0 = (SlotIdx == 0u);
        Head->CoprocPa        = IsSlot0 ? T8142_DCPEXT0_COPROC_PA : T8142_DCPEXT1_COPROC_PA;
        Head->CoprocSize      = IsSlot0 ? T8142_DCPEXT0_COPROC_SIZE : T8142_DCPEXT1_COPROC_SIZE;
        Head->DcpDartPa       = IsSlot0 ? T8142_DART_DCPEXT0_PA : T8142_DART_DCPEXT1_PA;
        Head->DcpDartSize     = IsSlot0 ? T8142_DART_DCPEXT0_SIZE : T8142_DART_DCPEXT1_SIZE;
        Head->DispDartPa      = IsSlot0 ? T8142_DART_DISPEXT0_PA : T8142_DART_DISPEXT1_PA;
        Head->DispDartSize    = IsSlot0 ? T8142_DART_DISPEXT0_SIZE : T8142_DART_DISPEXT1_SIZE;
        Head->DcpDartIsT6000  = FALSE;
        Head->DispDartIsT6000 = FALSE;
        Head->DcpDartIsT8020  = FALSE;
        Head->DispDartIsT8020 = FALSE;
        Head->DcpDartSid      = IsSlot0 ? T8142_DART_DCPEXT0_SID : T8142_DART_DCPEXT1_SID;
        Head->DispDartSid     = IsSlot0 ? T8142_DART_DISPEXT0_SID : T8142_DART_DISPEXT1_SID;
        Head->HwSource        = DISPEXT_HW_SOURCE_FALLBACK;
    } else {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* dart,t8020 (36-bit M1 / T8103) uses shift-14 PTEs, DISABLE_SP, and < 4 GiB IOVA;
     * fail closed until T8020 handoff support is wired into AppleDisplayDartPlatform. */
    if (Head->DcpDartIsT8020 || Head->DispDartIsT8020) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleDisplayExt: chip=0x%04x uses dart,t8020 (36-bit M1) which is not yet supported; failing closed\n",
                   Ctx->ChipId);
        return STATUS_NOT_SUPPORTED;
    }

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplayExt: hw src=%u chip=0x%04x slot=%u port=%u coproc=0x%llx+0x%Ix "
               "dcpDart=0x%llx(sid=%u,t6k=%u) dispDart=0x%llx(sid=%u,t6k=%u)\n",
               Head->HwSource, Ctx->ChipId, Head->SlotIndex, Head->PortIndex,
               (unsigned long long)Head->CoprocPa, Head->CoprocSize,
               (unsigned long long)Head->DcpDartPa, Head->DcpDartSid, Head->DcpDartIsT6000 ? 1u : 0u,
               (unsigned long long)Head->DispDartPa, Head->DispDartSid, Head->DispDartIsT6000 ? 1u : 0u);
    DispExtPublishHwTelemetry(Ctx, Head);
    return STATUS_SUCCESS;
}

static VOID DispExtTeardownLink(_Inout_ PDISPEXT_CONTEXT Ctx, _Inout_opt_ PDISPEXT_HEAD Head);

static NTSTATUS DispExtFindConnectedPort(
    _In_ PDISPEXT_CONTEXT Ctx,
    _Out_ uint32_t *OutPort,
    _Out_opt_ BOOLEAN *OutIsDp2Hdmi)
{
    APPLE_TYPEC_STATUS_RESPONSE TcSt;
    uint32_t i;

    *OutPort = 0xFFFFFFFFu;
    if (OutIsDp2Hdmi != NULL) {
        *OutIsDp2Hdmi = FALSE;
    }
    RtlZeroMemory(&TcSt, sizeof(TcSt));
    if (!NT_SUCCESS(DispExtCallTypeCIoctl(
            IOCTL_APPLE_TYPEC_GET_STATUS, NULL, 0, &TcSt, sizeof(TcSt)))) {
        return STATUS_DEVICE_NOT_READY;
    }
    /* Prefer the currently selected port if it still has DP connected (e.g. reconnect). */
    if (Ctx->PortIndex < APPLE_TYPEC_MAX_PORTS &&
        TcSt.Ports[Ctx->PortIndex].Present == 1u &&
        TcSt.Ports[Ctx->PortIndex].DpConn != 0u) {
        *OutPort = Ctx->PortIndex;
        if (OutIsDp2Hdmi != NULL) {
            *OutIsDp2Hdmi = (TcSt.Ports[Ctx->PortIndex].ModeFourCc == 0x494D4448u) ? TRUE : FALSE;
        }
        return STATUS_SUCCESS;
    }
    for (i = 0u; i < APPLE_TYPEC_MAX_PORTS; i++) {
        if (TcSt.Ports[i].Present == 1u && TcSt.Ports[i].DpConn != 0u) {
            *OutPort = i;
            if (OutIsDp2Hdmi != NULL) {
                *OutIsDp2Hdmi = (TcSt.Ports[i].ModeFourCc == 0x494D4448u) ? TRUE : FALSE;
            }
            return STATUS_SUCCESS;
        }
    }
    return STATUS_DEVICE_NOT_CONNECTED;
}

/* -------------------------------------------------------------------------
 * Full dcpext bringup pipeline (runs on worker thread under Ctx->Lock)
 * ------------------------------------------------------------------------- */

static VOID DispExtEnsureHeadPmgrOn(_In_ PDISPEXT_HEAD Head)
{
    uint32_t i;
    for (i = 0u; i < Head->PmgrPsCount && i < APPLE_ADT_PMGR_MAX_CHAIN; i++) {
        uint64_t PsPa = Head->PmgrPsPas[i];
        uint64_t PagePa;
        uint32_t Off;
        PHYSICAL_ADDRESS Pa;
        volatile ULONG *Reg;
        ULONG Val;
        ULONG Spin;

        if (PsPa == 0ULL) {
            continue;
        }
        PagePa = PsPa & ~0xFFFULL;
        Off    = (uint32_t)(PsPa & 0xFFFULL);
        Pa.QuadPart = (LONGLONG)PagePa;
        Reg = (volatile ULONG *)MmMapIoSpaceEx(Pa, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
        if (Reg == NULL) {
            continue;
        }
        Val = READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Reg + Off));
        if ((Val & 0xF0u) != 0xF0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Reg + Off), (Val & ~0xFu) | 0xFu);
            for (Spin = 0u; Spin < 5000u; Spin++) {
                if ((READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Reg + Off)) & 0xF0u) == 0xF0u) {
                    break;
                }
                KeStallExecutionProcessor(1);
            }
        }
        MmUnmapIoSpace((PVOID)Reg, 0x1000u);
    }
}

static NTSTATUS DispExtBringupPipeline(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    PDISPEXT_HEAD Head = NULL;
    NTSTATUS Status;
    int rc;
    ULONG Polls;
    uint8_t Req[128];
    uint8_t Resp[4096];
    size_t ReqLen, RespLen;
    uint8_t ConnCmd[ASI_DCPDPTX_CONNECTION_CMD_SIZE];
    uint8_t HpdCmd[ASI_DCPDPTX_HOTPLUG_CMD_SIZE];
    bool Hpd = false;
    uint32_t TimingCnt = 0, ColorCnt = 0;
    uint32_t BestIdx = 0;
    uint32_t BestScore = 0;
    uint32_t SelectedPort = 0xFFFFFFFFu;
    BOOLEAN SelectedIsDp2Hdmi = FALSE;
    uint32_t TargetSlot = 0u;
    uint32_t i;

    /* Step 0: Find an active DP Alt-Mode USB-C port and select its dcpext head slot */
    Status = DispExtFindConnectedPort(Ctx, &SelectedPort, &SelectedIsDp2Hdmi);
    if (!NT_SUCCESS(Status)) {
        /*
         * No USB-C port currently has DP Alt-Mode active. Leave unbooted dcpext /
         * dart-dcpext unmapped until a DP sink connects so SoCs whose DISPEXT
         * PMGR domains stay unpowered on unplugged boots do not fault on MMIO.
         */
        if (Ctx->ActiveHead == NULL) {
            Ctx->Status.State = APPLE_DISPEXT_STATE_INIT;
            Ctx->Status.LastError = 0;
            return STATUS_SUCCESS;
        }
        Ctx->Status.DpConnected = 0u;
        Ctx->Status.State = (Ctx->ActiveHead->State >= APPLE_DISPEXT_STATE_DPTX_READY)
                                ? APPLE_DISPEXT_STATE_DPTX_READY
                                : Ctx->ActiveHead->State;
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    TargetSlot = DispExtSelectSlotForPort(Ctx, SelectedPort);
    if (TargetSlot >= DISPEXT_ADT_MAX_SLOTS) {
        Ctx->Status.LastError = (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Head = Ctx->Heads[TargetSlot];
    if (Head == NULL) {
        Head = (PDISPEXT_HEAD)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Head), DISPEXT_TAG);
        if (Head == NULL) {
            Ctx->Status.LastError = (int32_t)STATUS_INSUFFICIENT_RESOURCES;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(Head, sizeof(*Head));
        Head->Ctx = Ctx;
        Head->SlotIndex = TargetSlot;
        Head->State = APPLE_DISPEXT_STATE_INIT;
        Head->LinkRateEnum = ASI_DCPDPTX_LINK_RATE_HBR2;
        Head->LinkRateMbps = 5400u;
        Head->MaxLanes = 2u;
        Head->ActiveLanes = 2u;
        Ctx->Heads[TargetSlot] = Head;
    }

    if (Ctx->ActiveHead != NULL && Ctx->ActiveHead != Head &&
        Ctx->ActiveHead->State == APPLE_DISPEXT_STATE_STREAMING) {
        DispExtTeardownLink(Ctx, Ctx->ActiveHead);
    }

    Ctx->ActiveHead = Head;
    Head->PortIndex = SelectedPort;
    Head->IsDp2Hdmi = SelectedIsDp2Hdmi;
    Ctx->PortIndex = SelectedPort;
    Ctx->Status.PortIndex = SelectedPort;

    if (Head->State == APPLE_DISPEXT_STATE_ERROR) {
        Ctx->Status.State = APPLE_DISPEXT_STATE_ERROR;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    /* Step 1: Resolve MMIO via PnP/ADT and map registers for this head */
    if (Head->CoprocBase == NULL) {
        PHYSICAL_ADDRESS Pa;

        Ctx->Status.LastStep = STEP_MAP_MMIO;
        Status = DispExtResolveHeadHardware(Ctx, Head);
        if (!NT_SUCCESS(Status)) {
            Ctx->Status.LastError = (int32_t)Status;
            return Status;
        }

        if (Head->PmgrPsCount > 0u) {
            DispExtEnsureHeadPmgrOn(Head);
        }

        Pa.QuadPart = (LONGLONG)Head->CoprocPa;
        Head->CoprocBase = (PUCHAR)MmMapIoSpaceEx(Pa, Head->CoprocSize, PAGE_READWRITE | PAGE_NOCACHE);

        Pa.QuadPart = (LONGLONG)Head->DcpDartPa;
        Head->DcpDartBase = (PUCHAR)MmMapIoSpaceEx(Pa, Head->DcpDartSize, PAGE_READWRITE | PAGE_NOCACHE);

        Pa.QuadPart = (LONGLONG)Head->DispDartPa;
        Head->DispDartBase = (PUCHAR)MmMapIoSpaceEx(Pa, Head->DispDartSize, PAGE_READWRITE | PAGE_NOCACHE);

        if (!Head->CoprocBase || !Head->DcpDartBase || !Head->DispDartBase) {
            if (Head->CoprocBase != NULL) {
                MmUnmapIoSpace(Head->CoprocBase, Head->CoprocSize);
                Head->CoprocBase = NULL;
            }
            if (Head->DcpDartBase != NULL) {
                MmUnmapIoSpace(Head->DcpDartBase, Head->DcpDartSize);
                Head->DcpDartBase = NULL;
            }
            if (Head->DispDartBase != NULL) {
                MmUnmapIoSpace(Head->DispDartBase, Head->DispDartSize);
                Head->DispDartBase = NULL;
            }
            Ctx->Status.LastError = (int32_t)STATUS_INSUFFICIENT_RESOURCES;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    /* Step 2: Attach DARTs (non-destructive handoff, supporting T8110 and T6000) */
    if (!Head->DcpDart.Attached || !Head->DispDart.Attached ||
        (Head->DcpDartIsT6000 && Head->DcpDart.Runtime.window_count == 0u) ||
        (Head->DispDartIsT6000 && Head->DispDart.Runtime.window_count == 0u)) {
        BOOLEAN RunDcpProbe = !Head->DcpDart.Attached ||
                              (Head->DcpDartIsT6000 && Head->DcpDart.Runtime.window_count == 0u);
        Ctx->Status.LastStep = STEP_ATTACH_DARTS;

        if (!Head->DcpDart.Attached) {
            Status = Head->DcpDartIsT6000
                ? AppleDisplayDartPlatformAttachT6000Mmio(&Head->DcpDart, Head->DcpDartBase, Head->DcpDartSize, Head->DcpDartSid)
                : AppleDisplayDartPlatformAttach(&Head->DcpDart, Head->DcpDartBase, Head->DcpDartSize, Head->DcpDartSid);
            if (!NT_SUCCESS(Status)) {
                Ctx->Status.LastError = (int32_t)Status;
                return Status;
            }
        }
        if (!Head->DispDart.Attached) {
            Status = Head->DispDartIsT6000
                ? AppleDisplayDartPlatformAttachT6000Mmio(&Head->DispDart, Head->DispDartBase, Head->DispDartSize, Head->DispDartSid)
                : AppleDisplayDartPlatformAttach(&Head->DispDart, Head->DispDartBase, Head->DispDartSize, Head->DispDartSid);
            if (!NT_SUCCESS(Status)) {
                Ctx->Status.LastError = (int32_t)Status;
                return Status;
            }
        }
        /*
         * AppleDisplayDartPlatformAttachT6000Mmio() maps RootVa without initializing
         * Platform->Runtime; select a mutually free L1 IOVA window across both T6000
         * DART roots and initialize handoff.
         */
        if ((Head->DcpDartIsT6000 && Head->DcpDart.Runtime.window_count == 0u) ||
            (Head->DispDartIsT6000 && Head->DispDart.Runtime.window_count == 0u)) {
            uint64_t ChosenIovaBase = 0u;
            uint32_t Slot;
            const uint64_t *DcpRoot  = (const uint64_t *)Head->DcpDart.RootVa;
            const uint64_t *DispRoot = (const uint64_t *)Head->DispDart.RootVa;

            if (DcpRoot == NULL || DispRoot == NULL) {
                Ctx->Status.LastError = (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            for (Slot = 8u; Slot <= 118u; Slot++) {
                uint32_t Run;
                BOOLEAN FreeRun = TRUE;
                for (Run = 0u; Run < NTASI_DART_HANDOFF_MAX_WINDOWS; Run++) {
                    if (DcpRoot[Slot + Run] != 0u || DispRoot[Slot + Run] != 0u) {
                        FreeRun = FALSE;
                        break;
                    }
                }
                if (FreeRun) {
                    ChosenIovaBase = (uint64_t)Slot * NTASI_DART_HANDOFF_WINDOW_SIZE;
                    break;
                }
            }
            if (ChosenIovaBase == 0u) {
                Ctx->Status.LastError = (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            if (Head->DcpDartIsT6000 && Head->DcpDart.Runtime.window_count == 0u) {
                Status = AppleDisplayDartPlatformInitHandoff(
                    &Head->DcpDart, ChosenIovaBase, APPLE_DISPLAY_DART_IOVA_LENGTH);
                if (!NT_SUCCESS(Status)) {
                    Ctx->Status.LastError = (int32_t)Status;
                    return Status;
                }
            }
            if (Head->DispDartIsT6000 && Head->DispDart.Runtime.window_count == 0u) {
                Status = AppleDisplayDartPlatformInitHandoff(
                    &Head->DispDart, ChosenIovaBase, APPLE_DISPLAY_DART_IOVA_LENGTH);
                if (!NT_SUCCESS(Status)) {
                    Ctx->Status.LastError = (int32_t)Status;
                    return Status;
                }
            }
        }
        if (RunDcpProbe) {
            /* Verify DART handoff map works on dart-dcpext before booting RTKit */
            uint8_t *Va = NULL;
            uint64_t *Phys = NULL;
            size_t Pages = 0, Rounded = 0;
            uint64_t TestIova = 0;
            int MapRc;
            if (DispExtAllocContigPages(16384u, MmNonCached, &Va, &Phys, &Pages, &Rounded) != 0) {
                Ctx->Status.LastError = -901;
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            MapRc = ntasi_dart_handoff_map_pages(&Head->DcpDart.Runtime, Phys, Pages, &TestIova);
            Ctx->Status.FbIova[1] = TestIova;
            if (MapRc != 0) {
                Ctx->Status.LastError = -900 - MapRc;
                Ctx->Status.ActiveStride = (uint32_t)MapRc;
                Ctx->Status.FbIova[0] = Phys[0];
                DispExtFreeContigPages(Va, Phys, Pages);
                return STATUS_UNSUCCESSFUL;
            }
            (void)ntasi_dart_handoff_unmap(&Head->DcpDart.Runtime, TestIova, Rounded);
            DispExtFreeContigPages(Va, Phys, Pages);
        }
    }

    /* Step 3-5: Boot RTKit, start core + auxiliary AFK endpoints, discover services */
    if (Head->State < APPLE_DISPEXT_STATE_RTKIT_UP) {
        struct ntasi_asc_ops AscOps;
        struct asi_dcp_rtkit_transport_ops RtkitOps;
        struct asi_dcp_afk_transport_ops AfkOps;
        struct asi_dcp_iboot_runtime_ops IbootOps;

        Ctx->Status.LastStep = STEP_RTKIT_BOOT;
        RtlZeroMemory(&AscOps, sizeof(AscOps));
        AscOps.cpu_read32 = DispExtAscCpuRead32;
        AscOps.cpu_write32 = DispExtAscCpuWrite32;
        AscOps.mailbox_read32 = DispExtAscMboxRead32;
        AscOps.mailbox_read64 = DispExtAscMboxRead64;
        AscOps.mailbox_write64 = DispExtAscMboxWrite64;
        AscOps.mailbox_write_pair = DispExtAscMboxWritePair;
        AscOps.service = DispExtAscService;

        rc = ntasi_asc_init_variant(&Head->Asc, &AscOps, &ntasi_asc_hw_v4, Head, 200000u);
        if (rc != 0) {
            Ctx->Status.LastError = rc;
            return STATUS_UNSUCCESSFUL;
        }

        RtlZeroMemory(&RtkitOps, sizeof(RtkitOps));
        RtkitOps.allocate_pages = DispExtRtkitAllocPages;
        RtkitOps.release_pages = DispExtRtkitReleasePages;
        RtkitOps.crashed = DispExtRtkitCrashed;

        rc = asi_dcp_rtkit_transport_init(&Head->Rtkit, &Head->DcpDart.Runtime, &Head->Asc, &RtkitOps, Head, 200000u);
        if (rc != 0) {
            Ctx->Status.LastError = rc;
            return STATUS_UNSUCCESSFUL;
        }
        Head->Rtkit.rtkit.boot_mode =
            ((DispExtAscCpuRead32(Head, NTASI_ASC_CPU_CONTROL) & NTASI_ASC_CPU_CONTROL_START) != 0u)
                ? NTASI_RTKIT_BOOT_MODE_WAKE
                : NTASI_RTKIT_BOOT_MODE_COLD;
        Head->Rtkit.rtkit.compat_flags = NTASI_RTKIT_COMPAT_LINUX_DCP_T8142;

        rc = asi_dcp_rtkit_transport_boot(&Head->Rtkit);
        if (rc != 0) {
            Ctx->Status.ActiveStride = ((uint32_t)Head->Rtkit.rtkit.boot_step << 16) |
                                       (Head->Rtkit.rtkit.cpu_control_before_start & 0xFFFFu);
            Ctx->Status.FbIova[0] = ((uint64_t)Head->Rtkit.rtkit.cpu_status_before_start << 32) |
                                    Head->Rtkit.rtkit.last_rx_endpoint;
            Ctx->Status.FbIova[1] = Head->Rtkit.rtkit.last_rx_payload;
            Ctx->Status.LastError = rc;
            return STATUS_UNSUCCESSFUL;
        }
        Head->RtkitEndpointsMask =
            ((uint64_t)Head->Rtkit.rtkit.advertised_endpoints[1] << 32) |
            (uint64_t)Head->Rtkit.rtkit.advertised_endpoints[0];
        Ctx->Status.RtkitEndpointsMask = Head->RtkitEndpointsMask;
        Head->State = APPLE_DISPEXT_STATE_RTKIT_UP;
        Ctx->Status.State = APPLE_DISPEXT_STATE_RTKIT_UP;

        /* Step 4: Start AFK on EP 0x20 (System), 0x23 (iBoot), 0x24 (DPTX Ctrl), 0x2a (DPTX) */
        Ctx->Status.LastStep = STEP_START_AFK;
        RtlZeroMemory(&AfkOps, sizeof(AfkOps));
        AfkOps.allocate_pages = DispExtAfkAllocPages;
        AfkOps.release_pages = DispExtAfkReleasePages;
        AfkOps.send = DispExtAfkSend;
        AfkOps.read_barrier = DispExtMemoryBarrier;
        AfkOps.write_barrier = DispExtMemoryBarrier;

        Head->DptxEp = ((Head->RtkitEndpointsMask & (UINT64_C(1) << DISPEXT_EP_DPTX)) != 0u)
                           ? DISPEXT_EP_DPTX
                           : (((Head->RtkitEndpointsMask & (UINT64_C(1) << 0x2cu)) != 0u)
                                  ? 0x2cu
                                  : DISPEXT_EP_DPTX);
        /* On SoCs where DPTX stays at 0x2a (T6030/T8142/legacy), AV Audio is on EP 0x29
         * (with inline compact calls) and EP 0x2b is HDCP. On newer desktop firmware where
         * DPTX moved to 0x2c, AV Audio moved to EP 0x2b. */
        if (Head->DptxEp == 0x2cu &&
            (Head->RtkitEndpointsMask & (UINT64_C(1) << DISPEXT_EP_AV_AUDIO_V27)) != 0u) {
            Head->AvAudioEp = DISPEXT_EP_AV_AUDIO_V27;
        } else if ((Head->RtkitEndpointsMask & (UINT64_C(1) << DISPEXT_EP_AV_LEGACY)) != 0u) {
            Head->AvAudioEp = DISPEXT_EP_AV_LEGACY;
        } else {
            Head->AvAudioEp = 0u;
        }
        if (Head->AvAudioEp != 0u) {
            Head->AvMsgTx = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, DISPEXT_AV_MSG_SIZE, DISPEXT_TAG);
            Head->AvMsgRx = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, DISPEXT_AV_MSG_SIZE, DISPEXT_TAG);
            if (Head->AvMsgTx == NULL || Head->AvMsgRx == NULL) {
                DispExtFreeAvMessages(Head);
                Head->AvAudioEp = 0u;
            }
        }
        if (Head->AvAudioEp != 0u) {
            Head->AvRxMsg.buf = Head->AvMsgRx;
            Head->AvRxMsg.cap = DISPEXT_AV_MSG_SIZE;
            Head->AvAudioInline = (Head->AvAudioEp == DISPEXT_EP_AV_LEGACY);
            if (asi_dcp_afk_transport_init(&Head->AfkAvAudio, &Head->DcpDart.Runtime, Head->AvAudioEp, &AfkOps, Head) == ASI_DCP_AFK_TRANSPORT_OK) {
                Head->AvAudioEpStarted = TRUE;
            } else {
                DispExtFreeAvMessages(Head);
                Head->AvAudioEp = 0u;
            }
        }
        (void)asi_dcp_afk_transport_init(&Head->AfkSystem, &Head->DcpDart.Runtime, DISPEXT_EP_SYSTEM, &AfkOps, Head);
        (void)asi_dcp_afk_transport_init(&Head->AfkIboot, &Head->DcpDart.Runtime, DISPEXT_EP_IBOOT, &AfkOps, Head);
        (void)asi_dcp_afk_transport_init(&Head->AfkDptxCtrl, &Head->DcpDart.Runtime, DISPEXT_EP_DPTX_CTRL, &AfkOps, Head);
        (void)asi_dcp_afk_transport_init(&Head->AfkDptx, &Head->DcpDart.Runtime, Head->DptxEp, &AfkOps, Head);

        /* Start 0x2d remote allocator first if advertised (prevents DART faults on T8142) */
        if ((Head->RtkitEndpointsMask & (UINT64_C(1) << DISPEXT_EP_REMOTE_ALLOC)) != 0u) {
            (void)ntasi_rtkit_runtime_start_endpoint(&Head->Rtkit.rtkit, DISPEXT_EP_REMOTE_ALLOC);
        }
        (void)ntasi_rtkit_runtime_start_endpoint(&Head->Rtkit.rtkit, DISPEXT_EP_SYSTEM);
        (void)ntasi_rtkit_runtime_start_endpoint(&Head->Rtkit.rtkit, DISPEXT_EP_IBOOT);
        (void)ntasi_rtkit_runtime_start_endpoint(&Head->Rtkit.rtkit, DISPEXT_EP_DPTX_CTRL);
        if (Head->AvAudioEpStarted) {
            (void)ntasi_rtkit_runtime_start_endpoint(&Head->Rtkit.rtkit, Head->AvAudioEp);
        }
        (void)ntasi_rtkit_runtime_start_endpoint(&Head->Rtkit.rtkit, Head->DptxEp);

        (void)asi_dcp_afk_transport_start(&Head->AfkSystem);
        (void)asi_dcp_afk_transport_start(&Head->AfkIboot);
        (void)asi_dcp_afk_transport_start(&Head->AfkDptxCtrl);
        if (Head->AvAudioEpStarted) {
            (void)asi_dcp_afk_transport_start(&Head->AfkAvAudio);
        }
        (void)asi_dcp_afk_transport_start(&Head->AfkDptx);

        /* Also start advertised firmware 27.x auxiliary service endpoints in 0x20..0x2f
         * (excluding the dedicated AV Audio endpoint already owned by AfkAvAudio). */
        {
            static const uint8_t AuxEps[] = {
                0x21u, 0x22u, 0x25u, 0x26u, 0x27u, 0x28u, 0x29u, 0x2bu
            };
            uint32_t a;
            Head->AuxAfkCount = 0u;
            for (a = 0u; a < ARRAYSIZE(AuxEps) && Head->AuxAfkCount < DISPEXT_MAX_AUX_AFK; a++) {
                uint8_t ep = AuxEps[a];
                if (Head->AvAudioEpStarted && ep == Head->AvAudioEp) {
                    continue;
                }
                if ((Head->RtkitEndpointsMask & (UINT64_C(1) << ep)) != 0u) {
                    uint32_t idx = Head->AuxAfkCount;
                    RtlZeroMemory(&Head->AuxAfk[idx], sizeof(Head->AuxAfk[idx]));
                    if (asi_dcp_afk_transport_init(&Head->AuxAfk[idx].Afk, &Head->DcpDart.Runtime, ep, &AfkOps, Head) == ASI_DCP_AFK_TRANSPORT_OK) {
                        Head->AuxAfk[idx].Endpoint = ep;
                        Head->AuxAfk[idx].Active = TRUE;
                        Head->AuxAfkCount++;
                        if (ntasi_rtkit_runtime_start_endpoint(&Head->Rtkit.rtkit, ep) == NTASI_RTKIT_RUNTIME_OK) {
                            (void)asi_dcp_afk_transport_start(&Head->AuxAfk[idx].Afk);
                        }
                        for (Polls = 0; Polls < 4u; Polls++) {
                            DispExtPumpOnce(Head);
                            DispExtDrainAllRx(Head);
                        }
                    }
                }
            }
        }

        /* Wait for all 4 core AFK endpoints (0x20, 0x23, 0x24, 0x2a) to reach STARTED */
        for (Polls = 0; Polls < 3000u; Polls++) {
            DispExtPumpOnce(Head);
            DispExtDrainAllRx(Head);
            if (Head->AfkSystem.afk.state == NTASI_AFK_STATE_STARTED &&
                Head->AfkIboot.afk.state == NTASI_AFK_STATE_STARTED &&
                Head->AfkDptxCtrl.afk.state == NTASI_AFK_STATE_STARTED &&
                Head->AfkDptx.afk.state == NTASI_AFK_STATE_STARTED &&
                (!Head->AvAudioEpStarted || Head->AfkAvAudio.afk.state == NTASI_AFK_STATE_STARTED || Polls >= 500u)) {
                break;
            }
            DispExtSleepMs(1u);
        }
        /* Give auxiliary AFK endpoints up to 500 ms to reach STARTED */
        for (Polls = 0; Polls < 500u; Polls++) {
            BOOLEAN AllAuxStarted = TRUE;
            uint32_t k;
            DispExtPumpOnce(Head);
            DispExtDrainAllRx(Head);
            for (k = 0u; k < Head->AuxAfkCount; k++) {
                if (Head->AuxAfk[k].Active) {
                    if (Head->AuxAfk[k].Afk.afk.state == NTASI_AFK_STATE_STARTED) {
                        Head->AuxAfk[k].Started = TRUE;
                    } else {
                        AllAuxStarted = FALSE;
                    }
                }
            }
            if (AllAuxStarted) {
                break;
            }
            DispExtSleepMs(1u);
        }
        if (Head->AfkSystem.afk.state != NTASI_AFK_STATE_STARTED ||
            Head->AfkIboot.afk.state != NTASI_AFK_STATE_STARTED ||
            Head->AfkDptxCtrl.afk.state != NTASI_AFK_STATE_STARTED ||
            Head->AfkDptx.afk.state != NTASI_AFK_STATE_STARTED) {
            Ctx->Status.ActiveStride =
                ((uint32_t)(Head->AfkSystem.afk.state & 0xFFu) << 24) |
                ((uint32_t)(Head->AfkIboot.afk.state & 0xFFu) << 16) |
                ((uint32_t)(Head->AfkDptxCtrl.afk.state & 0xFFu) << 8) |
                (uint32_t)(Head->AfkDptx.afk.state & 0xFFu);
            Ctx->Status.LastError = -152;
            return STATUS_IO_TIMEOUT;
        }

        /* Allocate OOL TX/RX buffers for EP 0x2a (DPTX) and EP 0x23 (iBoot AFKV2) */
        Status = DispExtAllocAndMapDmaBuf(&Head->DcpDart.Runtime, DISPEXT_OOL_BUF_SIZE, MmNonCached, &Head->DptxTxBuf);
        if (!NT_SUCCESS(Status)) {
            Ctx->Status.LastError = (int32_t)Status;
            return Status;
        }
        Status = DispExtAllocAndMapDmaBuf(&Head->DcpDart.Runtime, DISPEXT_OOL_BUF_SIZE, MmNonCached, &Head->DptxRxBuf);
        if (!NT_SUCCESS(Status)) {
            Ctx->Status.LastError = (int32_t)Status;
            return Status;
        }
        Status = DispExtAllocAndMapDmaBuf(&Head->DcpDart.Runtime, DISPEXT_OOL_BUF_SIZE, MmNonCached, &Head->IbootTxBuf);
        if (!NT_SUCCESS(Status)) {
            Ctx->Status.LastError = (int32_t)Status;
            return Status;
        }
        Status = DispExtAllocAndMapDmaBuf(&Head->DcpDart.Runtime, DISPEXT_OOL_BUF_SIZE, MmNonCached, &Head->IbootRxBuf);
        if (!NT_SUCCESS(Status)) {
            Ctx->Status.LastError = (int32_t)Status;
            return Status;
        }
        if (Head->AvAudioEpStarted) {
            if (!Head->AvAudioTxBuf.Mapped) {
                if (Head->AvAudioTxBuf.CpuVa != NULL) {
                    DispExtFreeContigPages(Head->AvAudioTxBuf.CpuVa, Head->AvAudioTxBuf.PhysPages, Head->AvAudioTxBuf.PageCount);
                    RtlZeroMemory(&Head->AvAudioTxBuf, sizeof(Head->AvAudioTxBuf));
                }
                if (!NT_SUCCESS(DispExtAllocAndMapDmaBuf(&Head->DcpDart.Runtime, DISPEXT_AV_BUF_SIZE, MmNonCached, &Head->AvAudioTxBuf))) {
                    DispExtFreeAvMessages(Head);
                    Head->AvAudioEp = 0u;
                }
            }
            if (Head->AvAudioEpStarted && !Head->AvAudioRxBuf.Mapped) {
                if (Head->AvAudioRxBuf.CpuVa != NULL) {
                    DispExtFreeContigPages(Head->AvAudioRxBuf.CpuVa, Head->AvAudioRxBuf.PhysPages, Head->AvAudioRxBuf.PageCount);
                    RtlZeroMemory(&Head->AvAudioRxBuf, sizeof(Head->AvAudioRxBuf));
                }
                if (!NT_SUCCESS(DispExtAllocAndMapDmaBuf(&Head->DcpDart.Runtime, DISPEXT_AV_BUF_SIZE, MmNonCached, &Head->AvAudioRxBuf))) {
                    DispExtFreeAvMessages(Head);
                    Head->AvAudioEp = 0u;
                }
            }
        }

        /* Init legacy v1 iBoot runtime */
        RtlZeroMemory(&IbootOps, sizeof(IbootOps));
        IbootOps.allocate_pages = DispExtIbootAllocPages;
        IbootOps.release_pages = DispExtIbootReleasePages;
        IbootOps.pump = DispExtPumpOnce;
        IbootOps.read_barrier = DispExtMemoryBarrier;
        IbootOps.write_barrier = DispExtMemoryBarrier;

        rc = asi_dcp_iboot_runtime_init(&Head->Iboot, &Head->AfkIboot, &Head->DcpDart.Runtime, &IbootOps, Head, 200000u);
        if (rc != 0) {
            Ctx->Status.LastError = rc;
            return STATUS_UNSUCCESSFUL;
        }

        /* Step 5: Discover dcpdptx-port-epic:0 (0x2a) and disp0/dispext-service (0x23) */
        Ctx->Status.LastStep = STEP_DISCOVER_SERVICES;
        for (Polls = 0; Polls < 2000u && !Head->DptxAnnounced; Polls++) {
            DispExtPumpOnce(Head);
            DispExtDrainAllRx(Head);
            if (!Head->DptxAnnounced) {
                DispExtSleepMs(1u);
            }
        }
        Ctx->Status.ActiveStride =
            ((Head->SysRxCount & 0xFFu) << 24) |
            ((Head->CtrlRxCount & 0xFFu) << 16) |
            ((Head->DptxRxCount & 0xFFu) << 8) |
            (Head->DptxAnnounced ? 0x80u : 0u) |
            (Head->DptxChannel & 0x7Fu);
        if (!Head->DptxAnnounced) {
            Ctx->Status.FbIova[0] = Head->FirstDptxHdr ? Head->FirstDptxHdr : Head->FirstCtrlHdr;
            Ctx->Status.LastError = -201;
            return STATUS_IO_TIMEOUT;
        }
        /* Settle 300 ms so all core + auxiliary AFK service OPEN handshakes complete */
        for (Polls = 0; Polls < 300u; Polls++) {
            DispExtPumpOnce(Head);
            DispExtDrainAllRx(Head);
            DispExtSleepMs(1u);
        }
        /* Match Linux iomfb_iboot.c: power off fresh iBoot session right after discovery
         * so the pipe does not scan out a null surface before boot SET_SURFACE. */
        if (Head->IbootAnnounced) {
            ReqLen = asi_dcp_ib_set_power_pack(false, Req);
            (VOID)DispExtIbootCmd(
                Head, ASI_DCP_IB_OP_SET_POWER, Req, ReqLen, NULL, 0u, NULL, TRUE);
            for (Polls = 0; Polls < 50u; Polls++) {
                DispExtPumpOnce(Head);
                DispExtDrainAllRx(Head);
                DispExtSleepMs(1u);
            }
        }
        Head->State = APPLE_DISPEXT_STATE_DPTX_READY;
        Ctx->Status.State = APPLE_DISPEXT_STATE_DPTX_READY;
    } else {
        Ctx->Status.RtkitEndpointsMask = Head->RtkitEndpointsMask;
    }

    /* Step 6: Verify DP cable is connected, then DPTX validate_connection + connect */
    {
        APPLE_TYPEC_DP_STATE_REQUEST SReq;
        APPLE_TYPEC_DP_STATE_RESPONSE SResp;
        RtlZeroMemory(&SReq, sizeof(SReq));
        RtlZeroMemory(&SResp, sizeof(SResp));
        SReq.PortIndex = Head->PortIndex;
        if (NT_SUCCESS(DispExtCallTypeCIoctl(
                IOCTL_APPLE_TYPEC_DP_GET_STATE, &SReq, sizeof(SReq), &SResp, sizeof(SResp))) &&
            SResp.DpConn == 0u) {
            Ctx->Status.DpConnected = 0u;
            return STATUS_DEVICE_NOT_CONNECTED;
        }
        Head->IsDp2Hdmi = (SResp.IsDp2Hdmi != 0u) ? TRUE : FALSE;
        /* Ensure ATCPHY AUX + DPXBAR are active before asserting HPD to dcpext */
        {
            APPLE_TYPEC_DP_RATE_REQUEST RReq;
            RtlZeroMemory(&RReq, sizeof(RReq));
            RReq.PortIndex = Head->PortIndex;
            RReq.LinkRateMbps = (SResp.LinkRateMbps != 0u) ? SResp.LinkRateMbps : 5400u;
            RReq.BringXbarUp = 1u;
            (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_SET_RATE, &RReq, sizeof(RReq), NULL, 0);
            Head->LinkRateMbps = RReq.LinkRateMbps;
            Head->LinkRateEnum = DispExtMbpsToRateEnum(RReq.LinkRateMbps);
            Head->MaxLanes = (SResp.MaxLanes >= 2u && SResp.MaxLanes <= 4u) ? SResp.MaxLanes : 2u;
            Head->ActiveLanes = Head->MaxLanes;
            Ctx->Status.LinkRateMbps = RReq.LinkRateMbps;
            Ctx->Status.ActiveLanes = Head->ActiveLanes;
        }
    }
    Ctx->Status.LastStep = STEP_DPTX_CONNECT;
    {
        uint32_t ConnUnk = (Head->DptxWireV2 && Head->IsDp2Hdmi) ? 0u : 0x100u;
        uint32_t Target  = asi_dcpdptx_target(0u, (uint8_t)Head->PortIndex, 0u, true);
        asi_dcpdptx_connection_cmd_pack(0x100u, Target, ConnCmd);
        (VOID)DispExtDptxSvcCall(Head, 0u, 12u, ConnCmd, sizeof(ConnCmd), 40u, sizeof(ConnCmd), 40u);
        asi_dcpdptx_connection_cmd_pack(ConnUnk, Target, ConnCmd);
        Status = DispExtDptxSvcCall(Head, 0u, 11u, ConnCmd, sizeof(ConnCmd), 24u, sizeof(ConnCmd), 24u);
    }
    if (NT_SUCCESS(Status)) {
        Ctx->Status.DpConnected = 1u;
    }

    /* Step 7: DPTX request_display */
    Ctx->Status.LastStep = STEP_DPTX_REQUEST_DISP;
    (VOID)DispExtDptxSvcCall(Head, 0u, 6u, NULL, 0u, 16u, 0u, 16u);

    /* Step 8: DPTX set_hpd(true) + brief pump for initial DP link training callbacks */
    Ctx->Status.LastStep = STEP_DPTX_SET_HPD;
    asi_dcpdptx_hotplug_cmd_pack(true, HpdCmd);
    (VOID)DispExtDptxSvcCall(Head, 8u, 8u, HpdCmd, sizeof(HpdCmd), 12u, sizeof(HpdCmd), 12u);
    for (Polls = 0; Polls < 12u; Polls++) {
        DispExtPumpOnce(Head);
        DispExtDrainAllRx(Head);
        DispExtSleepMs(1u);
    }

    /* Step 9a: Discover 0x23 iBoot (AFKV2 or legacy v1) BEFORE waiting for HPD */
    Ctx->Status.LastStep = STEP_IBOOT_WAIT_HPD;
    if (!Head->IbootAnnounced) {
        for (Polls = 0; Polls < 500u && !Head->IbootAnnounced; Polls++) {
            DispExtPumpOnce(Head);
            DispExtDrainAllRx(Head);
            if (!Head->IbootAnnounced) {
                DispExtSleepMs(1u);
            }
        }
    }
    if (!Head->IbootWireV2 && !Head->Iboot.service_ready) {
        rc = asi_dcp_iboot_runtime_discover(&Head->Iboot);
        if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
            Ctx->Status.LastError = rc;
            DispExtTeardownLink(Ctx, Head);
            return STATUS_IO_TIMEOUT;
        }
    }

    /* Step 10: Wait for HPD + modes FIRST (pumping EP 0x2a callbacks while DP link trains) */
    for (Polls = 0; Polls < 200u; Polls++) {
        ULONG Sub;
        if (InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
            return STATUS_CANCELLED;
        }
        for (Sub = 0; Sub < 4u; Sub++) {
            DispExtPumpOnce(Head);
            DispExtDrainAllRx(Head);
            DispExtSleepMs(1u);
        }

        ReqLen = asi_dcp_ib_get_hpd_pack(Req);
        RespLen = 0;
        rc = DispExtIbootCmd(
            Head, ASI_DCP_IB_OP_GET_HPD, Req, ReqLen, Resp, sizeof(Resp), &RespLen, FALSE);
        if (rc == ASI_DCP_IBOOT_RUNTIME_OK && RespLen >= ASI_DCP_IB_RXHDR_SIZE + ASI_DCP_GET_HPD_RESP_SIZE) {
            if (asi_dcp_ib_get_hpd_parse(
                    Resp + ASI_DCP_IB_RXHDR_SIZE, RespLen - ASI_DCP_IB_RXHDR_SIZE,
                    &Hpd, &TimingCnt, &ColorCnt) == ASI_DCP_OK) {
                Ctx->Status.Hpd = Hpd ? 1u : 0u;
                Ctx->Status.TimingModeCount = TimingCnt;
                Ctx->Status.ColorModeCount = ColorCnt;
                if (Hpd && TimingCnt > 0u && ColorCnt > 0u) {
                    break;
                }
            }
        }
    }

    if (!Hpd || TimingCnt == 0u) {
        Ctx->Status.LastError = -202;
        DispExtTeardownLink(Ctx, Head);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    Head->State = APPLE_DISPEXT_STATE_HPD_HIGH;
    Ctx->Status.State = APPLE_DISPEXT_STATE_HPD_HIGH;

    /* Step 11: Query timing & color modes while display is powered off (matching iomfb_iboot.c) */
    Ctx->Status.LastStep = STEP_IBOOT_GET_MODES;
    ReqLen = asi_dcp_ib_get_timing_modes_pack(Req);
    RespLen = 0;
    rc = DispExtIbootCmd(
        Head, ASI_DCP_IB_OP_GET_TIMING_MODES, Req, ReqLen, Resp, sizeof(Resp), &RespLen, FALSE);
    if (rc != ASI_DCP_IBOOT_RUNTIME_OK || RespLen <= ASI_DCP_IB_RXHDR_SIZE) {
        Ctx->Status.LastError = rc;
        DispExtTeardownLink(Ctx, Head);
        return STATUS_IO_DEVICE_ERROR;
    }
    {
        const uint8_t *Body = Resp + ASI_DCP_IB_RXHDR_SIZE;
        size_t BodyLen = RespLen - ASI_DCP_IB_RXHDR_SIZE;
        uint32_t Count = 0;
        (void)asi_dcp_ib_timing_modes_count_parse(Body, BodyLen, &Count);
        if (Count > APPLE_DISPEXT_MAX_MODES) Count = APPLE_DISPEXT_MAX_MODES;
        Ctx->TimingModeCount = Count;
        Ctx->Status.TimingModeCount = Count;

        for (i = 0; i < Count; i++) {
            uint32_t Valid = 0, W = 0, H = 0, Fps = 0;
            if (asi_dcp_timing_mode_at_parse(Body, BodyLen, i, &Valid, &W, &H, &Fps) == ASI_DCP_OK) {
                uint32_t FpsInt = Fps >> 16;
                uint32_t Score = 0;
                BOOLEAN IsSynthetic;
                Ctx->Status.Modes[i].Valid = Valid;
                Ctx->Status.Modes[i].Width = W;
                Ctx->Status.Modes[i].Height = H;
                Ctx->Status.Modes[i].FpsFrac = (uint16_t)(Fps & 0xFFFFu);
                Ctx->Status.Modes[i].FpsInt = (uint16_t)FpsInt;
                /* Preserve exact 24-byte record including firmware-owned padding */
                RtlCopyMemory(Ctx->RawTimingModes[i], Body + 4u + (size_t)i * ASI_DCP_TIMING_MODE_SIZE, ASI_DCP_TIMING_MODE_SIZE);
                /* Match Linux iboot_drm.c / aura display.c: prefer native EDID modes over
                 * synthetic converter modes (pad[0] bit 0x40 set). */
                IsSynthetic = ((Ctx->RawTimingModes[i][16u] & 0x40u) != 0u);

                uint32_t CandStride = ((W * 4u) + 63u) & ~63u;
                if (Valid && W > 0u && H > 0u && ((uint64_t)CandStride * (uint64_t)H) <= DISPEXT_FB_SIZE) {
                    if (W == 1920u && H == 1080u && FpsInt == 60u) {
                        Score = 10000000u;
                    } else if (W == 1920u && H == 1080u) {
                        Score = 5000000u + FpsInt;
                    } else {
                        Score = W * H + FpsInt;
                    }
                    if (!IsSynthetic) {
                        Score += 100000000u;
                    }
                    if (Score > BestScore) {
                        BestScore = Score;
                        BestIdx = i;
                    }
                }
            }
        }
    }

    ReqLen = asi_dcp_ib_get_color_modes_pack(Req);
    RespLen = 0;
    rc = DispExtIbootCmd(
        Head, ASI_DCP_IB_OP_GET_COLOR_MODES, Req, ReqLen, Resp, sizeof(Resp), &RespLen, FALSE);
    if (rc != ASI_DCP_IBOOT_RUNTIME_OK || RespLen <= ASI_DCP_IB_RXHDR_SIZE) {
        Ctx->Status.LastError = rc;
        DispExtTeardownLink(Ctx, Head);
        return STATUS_IO_DEVICE_ERROR;
    }
    {
        const uint8_t *Body = Resp + ASI_DCP_IB_RXHDR_SIZE;
        size_t BodyLen = RespLen - ASI_DCP_IB_RXHDR_SIZE;
        uint32_t Count = 0;
        uint32_t BestColor = 0;
        uint32_t BestColorScore = 0;
        (void)asi_dcp_ib_color_modes_count_parse(Body, BodyLen, &Count);
        if (Count > 16u) Count = 16u;
        Ctx->ColorModeCount = Count;
        Ctx->Status.ColorModeCount = Count;

        for (i = 0; i < Count; i++) {
            uint32_t Valid = 0, Col = 0, Eotf = 0, Enc = 0, Bpp = 0;
            if (asi_dcp_color_mode_at_parse(Body, BodyLen, i, &Valid, &Col, &Eotf, &Enc, &Bpp) == ASI_DCP_OK) {
                uint32_t CScore = 0;
                RtlCopyMemory(Ctx->RawColorModes[i], Body + 4u + (size_t)i * ASI_DCP_COLOR_MODE_SIZE, ASI_DCP_COLOR_MODE_SIZE);
                if (Valid) {
                    /*
                     * Prefer 8-bit SDR RGB (Enc=1, BT601_709, Bpp=32) for native
                     * DisplayPort sinks, falling back to SDR YCbCr 4:4:4 (Enc=3, Bpp=32).
                     */
                    if (Enc == ASI_DCP_ENC_RGB) {
                        if (Col == ASI_DCP_CLR_BT601_709 && Eotf == ASI_DCP_EOTF_GAMMA_SDR && Bpp == 32u) {
                            CScore = 120u;
                        } else if (Bpp == 32u) {
                            CScore = 90u;
                        } else if (Bpp == 24u) {
                            CScore = 60u;
                        } else {
                            CScore = 20u;
                        }
                    } else if (Enc == ASI_DCP_ENC_YCBCR_444 && Col == ASI_DCP_CLR_BT601_709 &&
                               Eotf == ASI_DCP_EOTF_GAMMA_SDR && Bpp == 32u) {
                        CScore = 100u;
                    }
                    if (CScore > BestColorScore) {
                        BestColorScore = CScore;
                        BestColor = i;
                    }
                }
            }
        }
        Ctx->ActiveColorIdx = BestColor;
    }

    Ctx->ActiveTimingIdx = BestIdx;
    Ctx->Status.ActiveWidth  = Ctx->Status.Modes[BestIdx].Width;
    Ctx->Status.ActiveHeight = Ctx->Status.Modes[BestIdx].Height;
    Ctx->Status.ActiveFps    = Ctx->Status.Modes[BestIdx].FpsInt +
                               ((Ctx->Status.Modes[BestIdx].FpsFrac >= 32768u) ? 1u : 0u);
    /* Align stride to 64 bytes */
    Ctx->Status.ActiveStride = ((Ctx->Status.ActiveWidth * 4u) + 63u) & ~63u;

    /* Step 11b (matching iomfb_iboot.c): Allocate shared triple-buffered scanout backing
     * pages once, map them into this head's dart-dispext SID 0, and submit boot SET_SURFACE
     * BEFORE SET_POWER(true) and SET_MODE so the pipe never fetches from a null surface base. */
    Ctx->Status.LastStep = STEP_ALLOC_FB;
    for (i = 0; i < DISPEXT_FB_COUNT; i++) {
        if (Ctx->Fb[i].CpuVa == NULL) {
            RtlZeroMemory(&Ctx->Fb[i], sizeof(Ctx->Fb[i]));
            if (DispExtAllocContigPages(
                    DISPEXT_FB_SIZE, MmWriteCombined,
                    &Ctx->Fb[i].CpuVa, &Ctx->Fb[i].PhysPages,
                    &Ctx->Fb[i].PageCount, &Ctx->Fb[i].Size) != 0) {
                Ctx->Status.LastError = (int32_t)STATUS_INSUFFICIENT_RESOURCES;
                DispExtTeardownLink(Ctx, Head);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }
        if (!Head->FbMapped[i]) {
            if (ntasi_dart_handoff_map_pages(
                    &Head->DispDart.Runtime, Ctx->Fb[i].PhysPages,
                    Ctx->Fb[i].PageCount, &Head->FbIova[i]) != 0) {
                Ctx->Status.LastError = (int32_t)STATUS_UNSUCCESSFUL;
                DispExtTeardownLink(Ctx, Head);
                return STATUS_UNSUCCESSFUL;
            }
            Head->FbMapped[i] = TRUE;
        }
        Ctx->FbSupersededUs[i] = 0ULL;
        if (i < ARRAYSIZE(Ctx->Status.FbIova)) {
            Ctx->Status.FbIova[i] = Head->FbIova[i];
        }
    }
    if (Ctx->Fb[0].CpuVa != NULL &&
        Ctx->Status.ActiveWidth > 0u &&
        Ctx->Status.ActiveHeight > 0u &&
        Ctx->Status.ActiveStride >= Ctx->Status.ActiveWidth * 4u &&
        (uint64_t)Ctx->Status.ActiveStride * (uint64_t)Ctx->Status.ActiveHeight <= Ctx->Fb[0].Size) {
        DispExtDrawTestPattern(
            Ctx->Fb[0].CpuVa, Ctx->Status.ActiveWidth, Ctx->Status.ActiveHeight, Ctx->Status.ActiveStride, 0u);
    }
    (VOID)DispExtSwapBuffer(Ctx, Head, 0u);
    for (Polls = 0; Polls < 50u; Polls++) {
        DispExtPumpOnce(Head);
        DispExtDrainAllRx(Head);
        DispExtSleepMs(1u);
    }

    /* Step 9b: SET_POWER(true) AFTER boot surface is installed + 150 ms settle pump */
    Ctx->Status.LastStep = STEP_IBOOT_SET_POWER;
    ReqLen = asi_dcp_ib_set_power_pack(true, Req);
    rc = DispExtIbootCmd(Head, ASI_DCP_IB_OP_SET_POWER, Req, ReqLen, NULL, 0u, NULL, TRUE);
    if (rc == ASI_DCP_IBOOT_RUNTIME_OK) {
        Ctx->Status.PowerOn = 1u;
    } else {
        Ctx->Status.FbIova[1] = ((uint64_t)(uint32_t)rc << 32) | (uint64_t)Head->IbootReplyRetcode;
    }
    for (Polls = 0; Polls < 150u; Polls++) {
        DispExtPumpOnce(Head);
        DispExtDrainAllRx(Head);
        DispExtSleepMs(1u);
    }

    /* Step 12: SET_MODE */
    Ctx->Status.LastStep = STEP_IBOOT_SET_MODE;
    ReqLen = asi_dcp_ib_set_mode_pack(
        Ctx->RawTimingModes[Ctx->ActiveTimingIdx],
        Ctx->RawColorModes[Ctx->ActiveColorIdx],
        Req);
    rc = DispExtIbootCmd(Head, ASI_DCP_IB_OP_SET_MODE, Req, ReqLen, NULL, 0u, NULL, TRUE);
    if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
        Ctx->Status.LastError = rc;
        DispExtTeardownLink(Ctx, Head);
        return STATUS_IO_DEVICE_ERROR;
    }

    /* Pump EP callbacks triggered by SET_MODE so link/xbar settles before post-modeset swap */
    for (Polls = 0; Polls < 10u; Polls++) {
        DispExtPumpOnce(Head);
        DispExtDrainAllRx(Head);
        DispExtSleepMs(2u);
    }

    /* Step 14: Post-modeset scanout swap with SMPTE pattern */
    Ctx->Status.LastStep = STEP_INITIAL_SWAP;
    Status = DispExtSwapBuffer(Ctx, Head, 0u);
    if (!NT_SUCCESS(Status)) {
        DispExtTeardownLink(Ctx, Head);
        return Status;
    }

    Ctx->Status.LastStep = STEP_STREAMING;
    Head->State = APPLE_DISPEXT_STATE_STREAMING;
    Ctx->Status.State = APPLE_DISPEXT_STATE_STREAMING;
    Ctx->Status.LastError = 0;
    /* Probe audio elements once streaming (service may already have announced at step 10). */
    Head->AvAudioNeedsProbe = Head->AvAudioAnnounced;
    Head->AvAudioProbeTries = 0u;
    Head->AvAudioNextProbeMs = 0ULL;
    Head->AvAudioTelemetryDirty = TRUE;
    DispExtPublishAvAudioTelemetry(Head);
    return STATUS_SUCCESS;
}

static VOID DispExtTeardownLink(_Inout_ PDISPEXT_CONTEXT Ctx, _Inout_opt_ PDISPEXT_HEAD Head)
{
    uint8_t ConnCmd[ASI_DCPDPTX_CONNECTION_CMD_SIZE];
    uint8_t HpdCmd[ASI_DCPDPTX_HOTPLUG_CMD_SIZE];
    uint8_t PwrReq[ASI_DCP_IB_SET_POWER_MSG_SIZE];
    APPLE_TYPEC_DP_RATE_REQUEST RateReq;
    uint32_t Polls;

    if (Head == NULL || Head->State < APPLE_DISPEXT_STATE_DPTX_READY) {
        return;
    }

    DispExtAvAudioShutdownLocked(Head);

    /* Power down iBoot display pipeline cleanly before dropping HPD */
    if (Head->IbootWireV2 || Head->Iboot.service_ready) {
        size_t PwrLen = asi_dcp_ib_set_power_pack(false, PwrReq);
        (VOID)DispExtIbootCmd(Head, ASI_DCP_IB_OP_SET_POWER, PwrReq, PwrLen, NULL, 0u, NULL, TRUE);
    }

    /* Release display (fixed HDMI PCON heads), drop HPD, and inform dcpext that the DP sink detached */
    if (Head->IsDp2Hdmi) {
        (VOID)DispExtDptxSvcCall(Head, Head->DptxWireV2 ? 8u : 0u, 7u, NULL, 0u, 16u, 0u, 16u);
    }
    asi_dcpdptx_hotplug_cmd_pack(false, HpdCmd);
    (VOID)DispExtDptxSvcCall(Head, 8u, 8u, HpdCmd, sizeof(HpdCmd), 12u, sizeof(HpdCmd), 12u);

    {
        uint32_t ConnUnk = (Head->DptxWireV2 && Head->IsDp2Hdmi) ? 0u : 0x100u;
        asi_dcpdptx_connection_cmd_pack(ConnUnk, asi_dcpdptx_target(0u, (uint8_t)Head->PortIndex, 0u, false), ConnCmd);
        (VOID)DispExtDptxSvcCall(Head, 0u, 11u, ConnCmd, sizeof(ConnCmd), 24u, sizeof(ConnCmd), 24u);
    }

    for (Polls = 0; Polls < 10u; Polls++) {
        DispExtPumpOnce(Head);
        DispExtDrainAllRx(Head);
        DispExtSleepMs(2u);
    }

    /* Release DPXBAR + DP link in AppleTypeC so replug starts clean */
    RtlZeroMemory(&RateReq, sizeof(RateReq));
    RateReq.PortIndex = Head->PortIndex;
    RateReq.LinkRateMbps = 0u;
    RateReq.BringXbarUp = 1u;
    (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_SET_RATE, &RateReq, sizeof(RateReq), NULL, 0);

    Head->AvAudioNeedsProbe = FALSE;
    Head->State = APPLE_DISPEXT_STATE_DPTX_READY;
    if (Ctx->ActiveHead == Head) {
        Ctx->Status.DpConnected = 0u;
        Ctx->Status.Hpd = 0u;
        Ctx->Status.PowerOn = 0u;
        Ctx->Status.LinkRateMbps = 0u;
        Ctx->Status.ActiveLanes = 0u;
        Ctx->Status.TimingModeCount = 0u;
        Ctx->Status.ColorModeCount = 0u;
        Ctx->TimingModeCount = 0u;
        Ctx->ColorModeCount = 0u;
        Ctx->Status.State = APPLE_DISPEXT_STATE_DPTX_READY;
    }
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kDispExtGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static NTSTATUS DispExtDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)Context;
    LONG Off;
    LONG Prev;

    if (Ctx == NULL || SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kDispExtGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    Off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    Prev = InterlockedExchange(&Ctx->DisplayOff, Off);
    if (Off == 0 && Prev != 0 && InterlockedCompareExchange(&Ctx->Stopping, 0, 0) == 0) {
        KeSetEvent(&Ctx->DisplayWakeEvent, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_SUCCESS;
}

static VOID DispExtWorkerThreadRoutine(_In_ PVOID StartContext)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)StartContext;
    uint32_t HotplugTick = 0;

    /* Short initial delay so AppleTypeC is up first */
    DispExtSleepMs(250u);

    KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    (VOID)DispExtBringupPipeline(Ctx);
    KeReleaseMutex(&Ctx->Lock, FALSE);

    while (!InterlockedCompareExchange(&Ctx->Stopping, 0, 0)) {
        LARGE_INTEGER Timeout;
        PLARGE_INTEGER TimeoutPtr;
        NTSTATUS WaitSt;
        PVOID Events[3] = { &Ctx->StopEvent, &Ctx->ReconnectEvent, &Ctx->DisplayWakeEvent };
        BOOLEAN DispOff = (InterlockedCompareExchange(&Ctx->DisplayOff, 0, 0) != 0);
        uint32_t h;

        if (DispOff) {
            /* Zero timer wakeups during Modern Standby; wake on DisplayOn, Reconnect, or Stop. */
            TimeoutPtr = NULL;
        } else {
            Timeout.QuadPart = -(10LL * 10000LL); /* 10 ms poll */
            TimeoutPtr = &Timeout;
        }
        WaitSt = KeWaitForMultipleObjects(3, Events, WaitAny, Executive, KernelMode, FALSE, TimeoutPtr, NULL);
        if (WaitSt == STATUS_WAIT_0) {
            break;
        }
        if (WaitSt == STATUS_WAIT_2) {
            HotplugTick = 25u; /* immediate hotplug re-check on DisplayOn */
            continue;
        }

        KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);

        /* Keep every booted dcpext head's RTKit/AFK RX rings drained so idle heads never stall */
        BOOLEAN NotifyPlug[DISPEXT_ADT_MAX_SLOTS];
        BOOLEAN NotifyUnplug[DISPEXT_ADT_MAX_SLOTS];
        BOOLEAN PublishAv[DISPEXT_ADT_MAX_SLOTS];
        struct asi_dcp_av_sink_caps NotifyCaps[DISPEXT_ADT_MAX_SLOTS];
        RtlZeroMemory(NotifyPlug, sizeof(NotifyPlug));
        RtlZeroMemory(NotifyUnplug, sizeof(NotifyUnplug));
        RtlZeroMemory(PublishAv, sizeof(PublishAv));
        RtlZeroMemory(NotifyCaps, sizeof(NotifyCaps));

        for (h = 0u; h < DISPEXT_ADT_MAX_SLOTS; h++) {
            PDISPEXT_HEAD Head = Ctx->Heads[h];
            if (Head != NULL &&
                Head->State >= APPLE_DISPEXT_STATE_RTKIT_UP &&
                Head->State != APPLE_DISPEXT_STATE_ERROR) {
                DispExtPumpOnce(Head);
                DispExtDrainAllRx(Head);
                if (Head->AvAudioTerminating) {
                    uint32_t Announced = Head->AvAudioAnnounceCount;
                    Head->AvAudioTerminating = FALSE;
                    DispExtAvAudioShutdownLocked(Head);
                    if (Head->AvAudioAnnounceCount == Announced) {
                        Head->AvAudioAnnounced = FALSE;
                        Head->AvAudioNeedsProbe = FALSE;
                    }
                    Head->AvAudioTelemetryDirty = TRUE;
                }
                if (Head->AvAudioNeedsProbe &&
                    Head->State == APPLE_DISPEXT_STATE_STREAMING &&
                    DispExtNowMs() >= Head->AvAudioNextProbeMs) {
                    DispExtAvAudioProbeElementsLocked(Head);
                }
            }
        }

        if (WaitSt == STATUS_WAIT_1) {
            KeClearEvent(&Ctx->ReconnectEvent);
            if (Ctx->Status.State == APPLE_DISPEXT_STATE_STREAMING && Ctx->ActiveHead != NULL) {
                DispExtTeardownLink(Ctx, Ctx->ActiveHead);
                DispExtSleepMs(100u);
            }
            (VOID)DispExtBringupPipeline(Ctx);
        } else if (Ctx->Status.State == APPLE_DISPEXT_STATE_STREAMING && Ctx->ActiveHead != NULL) {
            /* While streaming, poll the active port every 50 ms for unplug */
            HotplugTick++;
            if (HotplugTick >= 5u) {
                APPLE_TYPEC_DP_STATE_REQUEST StateReq;
                APPLE_TYPEC_DP_STATE_RESPONSE StateResp;
                HotplugTick = 0;
                RtlZeroMemory(&StateReq, sizeof(StateReq));
                RtlZeroMemory(&StateResp, sizeof(StateResp));
                StateReq.PortIndex = Ctx->PortIndex;
                if (NT_SUCCESS(DispExtCallTypeCIoctl(
                        IOCTL_APPLE_TYPEC_DP_GET_STATE,
                        &StateReq, sizeof(StateReq),
                        &StateResp, sizeof(StateResp))) &&
                    StateResp.DpConn == 0u) {
                    DispExtTeardownLink(Ctx, Ctx->ActiveHead);
                }
            }
        } else {
            /* While idle/unplugged, scan ALL USB-C ports so plugging into any port works */
            uint32_t ScanPeriod = (Ctx->ActiveHead != NULL) ? 10u : 25u;
            HotplugTick++;
            if (HotplugTick >= ScanPeriod) {
                uint32_t ConnectedPort = 0xFFFFFFFFu;
                HotplugTick = 0;
                if (NT_SUCCESS(DispExtFindConnectedPort(Ctx, &ConnectedPort, NULL))) {
                    DispExtSleepMs(5u);
                    if (!NT_SUCCESS(DispExtBringupPipeline(Ctx))) {
                        DispExtSleepMs(150u);
                    }
                }
            }
        }

        for (h = 0u; h < DISPEXT_ADT_MAX_SLOTS; h++) {
            PDISPEXT_HEAD Head = Ctx->Heads[h];
            if (Head == NULL) {
                continue;
            }
            if (Head->AvAudioNeedsNotifyUnplug) {
                Head->AvAudioNeedsNotifyUnplug = FALSE;
                NotifyUnplug[h] = TRUE;
            }
            if (Head->AvAudioNeedsNotifyPlug) {
                Head->AvAudioNeedsNotifyPlug = FALSE;
                NotifyPlug[h] = TRUE;
                NotifyCaps[h] = Head->AvCaps;
            }
            if (Head->AvAudioTelemetryDirty && DispExtNowMs() >= Head->AvAudioNextTelemetryMs) {
                Head->AvAudioTelemetryDirty = FALSE;
                Head->AvAudioNextTelemetryMs = DispExtNowMs() + 1000ULL;
                PublishAv[h] = TRUE;
            }
        }

        KeReleaseMutex(&Ctx->Lock, FALSE);

        /* Always fire AV audio callbacks outside Ctx->Lock to avoid lock inversion. */
        for (h = 0u; h < DISPEXT_ADT_MAX_SLOTS; h++) {
            if (NotifyUnplug[h]) {
                DispExtAvAudioSendNotification(Ctx, FALSE, h, NULL, Ctx->Heads[h]);
            }
            if (NotifyPlug[h]) {
                DispExtAvAudioSendNotification(Ctx, TRUE, h, &NotifyCaps[h], Ctx->Heads[h]);
                PublishAv[h] = TRUE;
            }
            if (PublishAv[h] && Ctx->Heads[h] != NULL) {
                DispExtPublishAvAudioTelemetry(Ctx->Heads[h]);
            }
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* -------------------------------------------------------------------------
 * IOCTL Dispatch
 * ------------------------------------------------------------------------- */

static VOID DispExtEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    WDFDEVICE Device = WdfIoQueueGetDevice(Queue);
    PDISPEXT_CONTEXT Ctx = DispExtGetContext(Device);
    NTSTATUS Status = STATUS_SUCCESS;
    size_t BytesReturned = 0;

    if (IoControlCode != IOCTL_APPLE_DISPEXT_GET_STATUS &&
        InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_POWERED_OFF, 0);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_APPLE_DISPEXT_GET_STATUS: {
        APPLE_DISPEXT_STATUS *OutStatus = NULL;
        if (OutputBufferLength < sizeof(APPLE_DISPEXT_STATUS)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(APPLE_DISPEXT_STATUS), (PVOID *)&OutStatus, NULL);
        if (!NT_SUCCESS(Status)) break;

        /* Lock-free snapshot so telemetry never blocks on bringup */
        RtlCopyMemory(OutStatus, &Ctx->Status, sizeof(APPLE_DISPEXT_STATUS));
        BytesReturned = sizeof(APPLE_DISPEXT_STATUS);
        break;
    }

    case IOCTL_APPLE_DISPEXT_TEST_PATTERN: {
        uint32_t Variant = 0;
        uint32_t *InVar = NULL;
        if (InputBufferLength >= sizeof(uint32_t) &&
            NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(uint32_t), (PVOID *)&InVar, NULL))) {
            Variant = *InVar;
        }
        {
            LARGE_INTEGER LockTmo;
            LockTmo.QuadPart = -(5000LL * 10000LL);
            if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
                Status = STATUS_DEVICE_BUSY;
                break;
            }
        }
        if (Ctx->Status.State != APPLE_DISPEXT_STATE_STREAMING || Ctx->ActiveHead == NULL) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            uint32_t Back = (Ctx->FrontFb + 1u) % DISPEXT_FB_COUNT;
            DispExtDrawTestPattern(
                Ctx->Fb[Back].CpuVa, Ctx->Status.ActiveWidth, Ctx->Status.ActiveHeight,
                Ctx->Status.ActiveStride, Variant);
            Status = DispExtSwapBuffer(Ctx, Ctx->ActiveHead, Back);
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
        break;
    }

    case IOCTL_APPLE_DISPEXT_PRESENT_FRAME: {
        APPLE_DISPEXT_PRESENT_REQ *ReqHdr = NULL;
        uint8_t *PixelBuf = NULL;
        size_t PixelLen = 0;

        if (InputBufferLength < sizeof(APPLE_DISPEXT_PRESENT_REQ)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(APPLE_DISPEXT_PRESENT_REQ), (PVOID *)&ReqHdr, NULL);
        if (!NT_SUCCESS(Status)) break;

        if ((ReqHdr->Flags & APPLE_DISPEXT_PRESENT_FLAG_BLANK) != 0u) {
            {
                LARGE_INTEGER LockTmo;
                LockTmo.QuadPart = -(5000LL * 10000LL);
                if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
                    Status = STATUS_DEVICE_BUSY;
                    break;
                }
            }
            if (Ctx->Status.State != APPLE_DISPEXT_STATE_STREAMING || Ctx->ActiveHead == NULL) {
                Status = STATUS_DEVICE_NOT_READY;
            } else {
                uint32_t Back = 0u;
                Status = DispExtWaitBackBufferRetiredLocked(Ctx, &Back);
                if (Status == STATUS_DEVICE_BUSY) {
                    break; /* Lock already released on busy timeout */
                }
                if (NT_SUCCESS(Status)) {
                    PDISPEXT_HEAD Head = Ctx->ActiveHead;
                    uint32_t y, x;
                    uint32_t W = Ctx->Status.ActiveWidth;
                    uint32_t H = Ctx->Status.ActiveHeight;
                    uint32_t Stride = Ctx->Status.ActiveStride;
                    if (Head == NULL || !Head->FbMapped[Back] || Ctx->Fb[Back].CpuVa == NULL ||
                        W == 0u || H == 0u || (uint64_t)W * 4u > (uint64_t)Stride ||
                        (uint64_t)H * (uint64_t)Stride > (uint64_t)Ctx->Fb[Back].Size) {
                        Status = STATUS_DEVICE_NOT_READY;
                    } else {
                        for (y = 0; y < H; y++) {
                            uint32_t *Row = (uint32_t *)(Ctx->Fb[Back].CpuVa + (size_t)y * Stride);
                            for (x = 0; x < W; x++) Row[x] = 0xFF000000u;
                        }
                        DispExtDrainWriteCombine();
                        Status = DispExtSwapBuffer(Ctx, Head, Back);
                    }
                }
            }
            KeReleaseMutex(&Ctx->Lock, FALSE);
            break;
        }

        Status = WdfRequestRetrieveOutputBuffer(Request, 4u, (PVOID *)&PixelBuf, &PixelLen);
        if (!NT_SUCCESS(Status)) break;

        {
            LARGE_INTEGER LockTmo;
            LockTmo.QuadPart = -(5000LL * 10000LL);
            if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
                Status = STATUS_DEVICE_BUSY;
                break;
            }
        }
        if (Ctx->Status.State != APPLE_DISPEXT_STATE_STREAMING || Ctx->ActiveHead == NULL) {
            Status = STATUS_DEVICE_NOT_READY;
        } else if (ReqHdr->Width == 0u || ReqHdr->Height == 0u ||
                   Ctx->Status.ActiveWidth == 0u || Ctx->Status.ActiveHeight == 0u) {
            Status = STATUS_INVALID_PARAMETER;
        } else {
            uint32_t Back = 0u;
            Status = DispExtWaitBackBufferRetiredLocked(Ctx, &Back);
            if (Status == STATUS_DEVICE_BUSY) {
                break; /* Lock already released on busy timeout */
            }
            if (NT_SUCCESS(Status)) {
                PDISPEXT_HEAD Head = Ctx->ActiveHead;
                uint32_t ActiveW = Ctx->Status.ActiveWidth;
                uint32_t ActiveH = Ctx->Status.ActiveHeight;
                uint32_t CopyW = (ReqHdr->Width < ActiveW) ? ReqHdr->Width : ActiveW;
                uint32_t CopyH = (ReqHdr->Height < ActiveH) ? ReqHdr->Height : ActiveH;
                uint64_t SrcPitch64 = ReqHdr->Pitch ? (uint64_t)ReqHdr->Pitch : ((uint64_t)ReqHdr->Width * 4ull);
                uint32_t DstStride = Ctx->Status.ActiveStride;
                uint64_t RowBytes64 = (uint64_t)CopyW * 4ull;
                uint64_t ActiveRowBytes64 = (uint64_t)ActiveW * 4ull;
                uint64_t NeededSrc = (uint64_t)(CopyH - 1u) * SrcPitch64 + RowBytes64;
                uint64_t NeededDst = (uint64_t)ActiveH * (uint64_t)DstStride;
                uint8_t *Dst = Ctx->Fb[Back].CpuVa;
                uint32_t y;

                if (Head == NULL || Dst == NULL || !Head->FbMapped[Back] ||
                    SrcPitch64 < RowBytes64 || ActiveRowBytes64 > (uint64_t)DstStride ||
                    NeededDst > (uint64_t)Ctx->Fb[Back].Size ||
                    NeededSrc > (uint64_t)PixelLen) {
                    Status = STATUS_INVALID_BUFFER_SIZE;
                } else {
                    size_t SrcPitch = (size_t)SrcPitch64;
                    size_t RowBytes = (size_t)RowBytes64;
                    if (CopyW == ActiveW && CopyH == ActiveH &&
                        SrcPitch == (size_t)DstStride && RowBytes == (size_t)DstStride) {
                        RtlCopyMemory(Dst, PixelBuf, (size_t)NeededDst);
                    } else {
                        for (y = 0; y < CopyH; y++) {
                            uint8_t *DstRow = Dst + (size_t)y * DstStride;
                            RtlCopyMemory(DstRow, PixelBuf + (size_t)y * SrcPitch, RowBytes);
                            if (CopyW < ActiveW) {
                                RtlZeroMemory(DstRow + RowBytes, (size_t)(ActiveW - CopyW) * 4u);
                            }
                        }
                        for (y = CopyH; y < ActiveH; y++) {
                            RtlZeroMemory(Dst + (size_t)y * DstStride, (size_t)ActiveW * 4u);
                        }
                    }
                    DispExtDrainWriteCombine();
                    Status = DispExtSwapBuffer(Ctx, Head, Back);
                }
            }
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
        break;
    }

    case IOCTL_APPLE_DISPEXT_SET_MODE: {
        APPLE_DISPEXT_SET_MODE_REQ *ModeReq = NULL;
        if (InputBufferLength < sizeof(APPLE_DISPEXT_SET_MODE_REQ)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(APPLE_DISPEXT_SET_MODE_REQ), (PVOID *)&ModeReq, NULL);
        if (!NT_SUCCESS(Status)) break;

        {
            LARGE_INTEGER LockTmo;
            LockTmo.QuadPart = -(5000LL * 10000LL);
            if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
                Status = STATUS_DEVICE_BUSY;
                break;
            }
        }
        if (Ctx->Status.State != APPLE_DISPEXT_STATE_STREAMING || Ctx->ActiveHead == NULL) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            PDISPEXT_HEAD Head = Ctx->ActiveHead;
            uint32_t i, BestIdx = 0xFFFFFFFFu, BestDiff = 0xFFFFFFFFu;
            BOOLEAN BestSynthetic = TRUE;
            for (i = 0; i < Ctx->TimingModeCount && i < APPLE_DISPEXT_MAX_MODES; i++) {
                uint32_t mw = Ctx->Status.Modes[i].Width;
                uint32_t mh = Ctx->Status.Modes[i].Height;
                uint32_t mf = Ctx->Status.Modes[i].FpsInt +
                              ((Ctx->Status.Modes[i].FpsFrac >= 32768u) ? 1u : 0u);
                uint32_t stride = ((mw * 4u) + 63u) & ~63u;
                BOOLEAN IsSynthetic = ((Ctx->RawTimingModes[i][16u] & 0x40u) != 0u);
                uint32_t diff;
                if (!Ctx->Status.Modes[i].Valid) continue;
                if (mw != ModeReq->Width || mh != ModeReq->Height) continue;
                if ((uint64_t)stride * (uint64_t)mh > DISPEXT_FB_SIZE) continue;
                diff = (mf >= ModeReq->FpsInt) ? (mf - ModeReq->FpsInt) : (ModeReq->FpsInt - mf);
                if (BestIdx == 0xFFFFFFFFu ||
                    (!IsSynthetic && BestSynthetic) ||
                    (IsSynthetic == BestSynthetic && diff < BestDiff)) {
                    BestSynthetic = IsSynthetic;
                    BestDiff = diff;
                    BestIdx = i;
                }
            }
            if (BestIdx == 0xFFFFFFFFu) {
                Status = STATUS_NOT_SUPPORTED;
            } else if (BestIdx != Ctx->ActiveTimingIdx) {
                uint8_t Req[128];
                size_t ReqLen = asi_dcp_ib_set_mode_pack(
                    Ctx->RawTimingModes[BestIdx],
                    Ctx->RawColorModes[Ctx->ActiveColorIdx],
                    Req);
                int rc = DispExtIbootCmd(Head, ASI_DCP_IB_OP_SET_MODE, Req, ReqLen, NULL, 0u, NULL, TRUE);
                if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
                    Ctx->Status.LastError = rc;
                    Status = STATUS_IO_DEVICE_ERROR;
                } else {
                    ULONG Polls;
                    APPLE_TYPEC_DP_STATE_REQUEST SReq;
                    APPLE_TYPEC_DP_STATE_RESPONSE SResp;
                    uint32_t Back = (Ctx->FrontFb + 1u) % DISPEXT_FB_COUNT;
                    Ctx->ActiveTimingIdx     = BestIdx;
                    Ctx->Status.ActiveWidth  = Ctx->Status.Modes[BestIdx].Width;
                    Ctx->Status.ActiveHeight = Ctx->Status.Modes[BestIdx].Height;
                    Ctx->Status.ActiveFps    = Ctx->Status.Modes[BestIdx].FpsInt +
                                               ((Ctx->Status.Modes[BestIdx].FpsFrac >= 32768u) ? 1u : 0u);
                    Ctx->Status.ActiveStride = ((Ctx->Status.ActiveWidth * 4u) + 63u) & ~63u;
                    /* Pump EP callbacks triggered by SET_MODE so link/xbar settles before swap */
                    for (Polls = 0; Polls < 15u; Polls++) {
                        DispExtPumpOnce(Head);
                        DispExtDrainAllRx(Head);
                        DispExtSleepMs(2u);
                    }
                    RtlZeroMemory(&SReq, sizeof(SReq));
                    RtlZeroMemory(&SResp, sizeof(SResp));
                    SReq.PortIndex = Head->PortIndex;
                    if (NT_SUCCESS(DispExtCallTypeCIoctl(
                            IOCTL_APPLE_TYPEC_DP_GET_STATE, &SReq, sizeof(SReq), &SResp, sizeof(SResp))) &&
                        SResp.DpConn != 0u && (SResp.LinkRateMbps == 0u || SResp.XbarLinkUp == 0u)) {
                        APPLE_TYPEC_DP_RATE_REQUEST RReq;
                        RtlZeroMemory(&RReq, sizeof(RReq));
                        RReq.PortIndex = Head->PortIndex;
                        RReq.LinkRateMbps = Head->LinkRateMbps ? Head->LinkRateMbps : 5400u;
                        RReq.BringXbarUp = 1u;
                        (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_SET_RATE, &RReq, sizeof(RReq), NULL, 0);
                    }
                    /* Clear backbuffer to opaque black at the new stride before swapping
                     * so the monitor never flashes a mis-strided previous-resolution frame. */
                    if (Ctx->Fb[Back].CpuVa != NULL &&
                        (uint64_t)Ctx->Status.ActiveHeight * (uint64_t)Ctx->Status.ActiveStride <= Ctx->Fb[Back].Size) {
                        uint32_t y, x;
                        uint32_t W = Ctx->Status.ActiveWidth;
                        uint32_t H = Ctx->Status.ActiveHeight;
                        uint32_t Stride = Ctx->Status.ActiveStride;
                        for (y = 0; y < H; y++) {
                            uint32_t *Row = (uint32_t *)(Ctx->Fb[Back].CpuVa + (size_t)y * Stride);
                            for (x = 0; x < W; x++) Row[x] = 0xFF000000u;
                        }
                        DispExtDrainWriteCombine();
                        Status = DispExtSwapBuffer(Ctx, Head, Back);
                    } else {
                        Status = DispExtSwapBuffer(Ctx, Head, Ctx->FrontFb);
                    }
                }
            }
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
        break;
    }

    case IOCTL_APPLE_DISPEXT_RECONNECT:
        KeSetEvent(&Ctx->ReconnectEvent, IO_NO_INCREMENT, FALSE);
        Status = STATUS_SUCCESS;
        break;

    case IOCTL_APPLE_DISPEXT_GET_COLOR_INFO: {
        APPLE_DISPEXT_COLOR_INFO *OutInfo = NULL;
        uint32_t i;
        if (OutputBufferLength < sizeof(APPLE_DISPEXT_COLOR_INFO)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(APPLE_DISPEXT_COLOR_INFO), (PVOID *)&OutInfo, NULL);
        if (!NT_SUCCESS(Status)) break;
        RtlZeroMemory(OutInfo, sizeof(*OutInfo));
        OutInfo->ActiveColorIdx  = Ctx->ActiveColorIdx;
        OutInfo->ColorModeCount  = Ctx->ColorModeCount;
        OutInfo->LayerFmt        = Ctx->LayerFmt ? Ctx->LayerFmt : ASI_DCP_FMT_BGRA;
        OutInfo->LayerColorspace = Ctx->LayerFmt ? Ctx->LayerColorspace : 2u;
        OutInfo->LayerEotf       = Ctx->LayerEotf ? Ctx->LayerEotf : ASI_DCP_EOTF_GAMMA_SDR;
        OutInfo->UseSetSurface   = Ctx->UseSetSurface;
        for (i = 0; i < Ctx->ColorModeCount && i < 16u; i++) {
            const uint8_t *m = Ctx->RawColorModes[i];
            OutInfo->Modes[i].Valid       = *(const uint32_t *)(m + 0);
            OutInfo->Modes[i].Colorimetry = *(const uint32_t *)(m + 4);
            OutInfo->Modes[i].Eotf        = *(const uint32_t *)(m + 8);
            OutInfo->Modes[i].Encoding    = *(const uint32_t *)(m + 12);
            OutInfo->Modes[i].Bpp         = *(const uint32_t *)(m + 16);
            OutInfo->Modes[i].Pad         = *(const uint32_t *)(m + 20);
        }
        BytesReturned = sizeof(APPLE_DISPEXT_COLOR_INFO);
        break;
    }

    case IOCTL_APPLE_DISPEXT_SET_COLOR_CFG: {
        APPLE_DISPEXT_COLOR_CFG *Cfg = NULL;
        if (InputBufferLength < sizeof(APPLE_DISPEXT_COLOR_CFG)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(APPLE_DISPEXT_COLOR_CFG), (PVOID *)&Cfg, NULL);
        if (!NT_SUCCESS(Status)) break;

        {
            LARGE_INTEGER LockTmo;
            LockTmo.QuadPart = -(5000LL * 10000LL);
            if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
                Status = STATUS_DEVICE_BUSY;
                break;
            }
        }
        if (Ctx->Status.State != APPLE_DISPEXT_STATE_STREAMING || Ctx->ActiveHead == NULL) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            PDISPEXT_HEAD Head = Ctx->ActiveHead;
            if (Cfg->LayerFmt != 0u)        Ctx->LayerFmt = Cfg->LayerFmt;
            if (Cfg->LayerColorspace != 0xFFFFFFFFu) {
                if (!Ctx->LayerFmt) Ctx->LayerFmt = ASI_DCP_FMT_BGRA;
                Ctx->LayerColorspace = Cfg->LayerColorspace;
            }
            if (Cfg->LayerEotf != 0u)       Ctx->LayerEotf = Cfg->LayerEotf;
            Ctx->UseSetSurface = Cfg->UseSetSurface;

            if (Cfg->ColorIdx != 0xFFFFFFFFu && Cfg->ColorIdx < Ctx->ColorModeCount) {
                uint8_t Req[128];
                size_t ReqLen = asi_dcp_ib_set_mode_pack(
                    Ctx->RawTimingModes[Ctx->ActiveTimingIdx],
                    Ctx->RawColorModes[Cfg->ColorIdx],
                    Req);
                int rc = DispExtIbootCmd(Head, ASI_DCP_IB_OP_SET_MODE, Req, ReqLen, NULL, 0u, NULL, TRUE);
                if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
                    Ctx->Status.LastError = rc;
                    Status = STATUS_IO_DEVICE_ERROR;
                } else {
                    Ctx->ActiveColorIdx = Cfg->ColorIdx;
                }
            }
            if (NT_SUCCESS(Status)) {
                Status = DispExtSwapBuffer(Ctx, Head, Ctx->FrontFb);
            }
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
        break;
    }

    default:
        Status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, Status, BytesReturned);
}

/* -------------------------------------------------------------------------
 * WDF Driver / Device Lifecycle
 * ------------------------------------------------------------------------- */

static NTSTATUS DispExtStartWorker(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    HANDLE ThreadHandle = NULL;
    NTSTATUS Status;

    InterlockedExchange(&Ctx->Stopping, 0);
    KeClearEvent(&Ctx->StopEvent);
    KeClearEvent(&Ctx->ReconnectEvent);

    Status = PsCreateSystemThread(
        &ThreadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        NULL,
        NULL,
        DispExtWorkerThreadRoutine,
        Ctx);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    ObReferenceObjectByHandle(ThreadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&Ctx->WorkerThread, NULL);
    ZwClose(ThreadHandle);
    return STATUS_SUCCESS;
}

static VOID DispExtStopWorker(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    InterlockedExchange(&Ctx->Stopping, 1);
    KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
    if (Ctx->WorkerThread != NULL) {
        KeWaitForSingleObject(Ctx->WorkerThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Ctx->WorkerThread);
        Ctx->WorkerThread = NULL;
    }
}

static VOID DispExtUnmapHeadHardware(_Inout_ PDISPEXT_HEAD Head)
{
    /* Do not sleep dcpext RTKit on unload (keeps live session intact), but unmap all CPU MMIO windows
     * including the 16 KiB DART RootVa mappings from AppleDisplayDartPlatformAttach*. */
    if (Head->DcpDart.RootVa != NULL) {
        MmUnmapIoSpace(Head->DcpDart.RootVa, NTASI_DART_PAGE_SIZE);
    }
    RtlZeroMemory(&Head->DcpDart, sizeof(Head->DcpDart));
    if (Head->DispDart.RootVa != NULL) {
        MmUnmapIoSpace(Head->DispDart.RootVa, NTASI_DART_PAGE_SIZE);
    }
    RtlZeroMemory(&Head->DispDart, sizeof(Head->DispDart));
    if (Head->CoprocBase != NULL) {
        MmUnmapIoSpace(Head->CoprocBase, Head->CoprocSize);
        Head->CoprocBase = NULL;
        Head->CoprocSize = 0;
    }
    if (Head->DcpDartBase != NULL) {
        MmUnmapIoSpace(Head->DcpDartBase, Head->DcpDartSize);
        Head->DcpDartBase = NULL;
        Head->DcpDartSize = 0;
    }
    if (Head->DispDartBase != NULL) {
        MmUnmapIoSpace(Head->DispDartBase, Head->DispDartSize);
        Head->DispDartBase = NULL;
        Head->DispDartSize = 0;
    }
}

static BOOLEAN DispExtDartMatchesHardware(_In_ const APPLE_DISPLAY_DART_PLATFORM *Dart)
{
    uint32_t Tcr;
    uint32_t Ttbr;
    uint32_t ExpectedTtbr;
    uint64_t RootPa;

    if (Dart == NULL || !Dart->Attached || Dart->Registers == NULL ||
        Dart->RootPhysical.QuadPart == 0)
        return FALSE;

    RootPa = (uint64_t)Dart->RootPhysical.QuadPart;
    if (Dart->IsT6000) {
        ULONG TcrOff = 0x100u + Dart->Sid * 4u;
        ULONG TtbrOff = 0x200u + Dart->Sid * 16u;
        if (TtbrOff + sizeof(ULONG) > Dart->RegisterLength)
            return FALSE;
        Tcr = READ_REGISTER_ULONG((volatile ULONG *)(Dart->Registers + TcrOff));
        if ((Tcr & 0x80u) == 0u)
            return FALSE;
        Ttbr = READ_REGISTER_ULONG((volatile ULONG *)(Dart->Registers + TtbrOff));
        ExpectedTtbr = (uint32_t)(RootPa >> 12) | 0x80000000u;
        return Ttbr == ExpectedTtbr;
    } else {
        ULONG TcrOff = 0x1000u + Dart->Sid * 4u;
        ULONG TtbrOff = 0x1400u + Dart->Sid * 4u;
        if (TtbrOff + sizeof(ULONG) > Dart->RegisterLength)
            return FALSE;
        Tcr = READ_REGISTER_ULONG((volatile ULONG *)(Dart->Registers + TcrOff));
        if ((Tcr & 0x1u) == 0u)
            return FALSE;
        Ttbr = READ_REGISTER_ULONG((volatile ULONG *)(Dart->Registers + TtbrOff));
        ExpectedTtbr = ((uint32_t)(RootPa >> 12) & 0x3ffffffcu) | 0x1u;
        return Ttbr == ExpectedTtbr;
    }
}

/*
 * Check whether a dcpext head lost power across D3 (S4 / hybrid sleep) vs
 * stayed live across warm Modern Standby (S0ix).
 */
static BOOLEAN DispExtHeadIsColdResetLocked(_In_ const DISPEXT_CONTEXT *Ctx, _In_ const DISPEXT_HEAD *Head)
{
    uint32_t AscCtl;

    if (Ctx->ParkedForHibernate)
        return TRUE;
    if (Head->CoprocBase == NULL || !Head->DcpDart.Attached || !Head->DispDart.Attached)
        return TRUE;
    AscCtl = READ_REGISTER_ULONG((volatile ULONG *)(Head->CoprocBase + NTASI_ASC_CPU_CONTROL));
    if ((AscCtl & NTASI_ASC_CPU_CONTROL_START) == 0u)
        return TRUE;
    if (!DispExtDartMatchesHardware(&Head->DcpDart) ||
        !DispExtDartMatchesHardware(&Head->DispDart))
        return TRUE;
    return FALSE;
}

static VOID DispExtFreeAfkPagesCold(_Inout_ struct asi_dcp_afk_transport *T)
{
    if (T != NULL && T->allocation_active && T->allocation.cpu_address != NULL) {
        DispExtFreeContigPages(
            T->allocation.cpu_address,
            (uint64_t *)T->allocation.cookie,
            T->allocation.page_count);
        RtlZeroMemory(&T->allocation, sizeof(T->allocation));
        T->allocation_active = 0u;
    }
}

/*
 * Tear down one head's session state ONLY after cold S4 power loss (firmware is
 * dead, so freeing RTKit/AFK/iBoot backing pages cannot cause DMA UAF, and we
 * do NOT touch the fresh DART L1 table). Keeps OOL & shared Fb backing pages.
 */
static VOID DispExtResetColdHeadLocked(_Inout_ PDISPEXT_CONTEXT Ctx, _Inout_ PDISPEXT_HEAD Head)
{
    uint32_t i;

    if (Head->Iboot.tx.allocation_active && Head->Iboot.tx.allocation.cpu_address != NULL) {
        DispExtFreeContigPages(
            Head->Iboot.tx.allocation.cpu_address,
            (uint64_t *)Head->Iboot.tx.allocation.cookie,
            Head->Iboot.tx.allocation.page_count);
    }
    if (Head->Iboot.rx.allocation_active && Head->Iboot.rx.allocation.cpu_address != NULL) {
        DispExtFreeContigPages(
            Head->Iboot.rx.allocation.cpu_address,
            (uint64_t *)Head->Iboot.rx.allocation.cookie,
            Head->Iboot.rx.allocation.page_count);
    }
    for (i = 0u; i < Head->AuxAfkCount; i++) {
        if (Head->AuxAfk[i].Active) {
            DispExtFreeAfkPagesCold(&Head->AuxAfk[i].Afk);
        }
    }
    DispExtFreeAfkPagesCold(&Head->AfkDptx);
    DispExtFreeAfkPagesCold(&Head->AfkAvAudio);
    DispExtFreeAfkPagesCold(&Head->AfkDptxCtrl);
    DispExtFreeAfkPagesCold(&Head->AfkIboot);
    DispExtFreeAfkPagesCold(&Head->AfkSystem);
    DispExtFreeAvMessages(Head);

    for (i = 0; i < ASI_DCP_RTKIT_BUFFER_COUNT; i++) {
        if (Head->Rtkit.buffers[i].allocation_active &&
            Head->Rtkit.buffers[i].allocation.cpu_address != NULL) {
            DispExtFreeContigPages(
                Head->Rtkit.buffers[i].allocation.cpu_address,
                (uint64_t *)Head->Rtkit.buffers[i].allocation.cookie,
                Head->Rtkit.buffers[i].allocation.page_count);
        }
    }
    if (Head->Rtkit.application.allocation_active &&
        Head->Rtkit.application.allocation.cpu_address != NULL) {
        DispExtFreeContigPages(
            Head->Rtkit.application.allocation.cpu_address,
            (uint64_t *)Head->Rtkit.application.allocation.cookie,
            Head->Rtkit.application.allocation.page_count);
    }

    DispExtUnmapHeadHardware(Head);

    RtlZeroMemory(&Head->Asc, sizeof(Head->Asc));
    RtlZeroMemory(&Head->Rtkit, sizeof(Head->Rtkit));
    RtlZeroMemory(&Head->AfkSystem, sizeof(Head->AfkSystem));
    RtlZeroMemory(&Head->AfkIboot, sizeof(Head->AfkIboot));
    RtlZeroMemory(&Head->AfkDptxCtrl, sizeof(Head->AfkDptxCtrl));
    RtlZeroMemory(&Head->AfkAvAudio, sizeof(Head->AfkAvAudio));
    RtlZeroMemory(&Head->AfkDptx, sizeof(Head->AfkDptx));
    RtlZeroMemory(&Head->AuxAfk, sizeof(Head->AuxAfk));
    Head->AuxAfkCount = 0u;
    Head->SysSeq = 0u;
    RtlZeroMemory(&Head->Iboot, sizeof(Head->Iboot));

    Head->SysRxCount = 0u;
    Head->CtrlRxCount = 0u;
    Head->DptxRxCount = 0u;
    Head->FirstDptxHdr = 0u;
    Head->FirstCtrlHdr = 0u;
    Head->RtkitEndpointsMask = 0u;

    Head->IbootAnnounced = FALSE;
    Head->IbootWireV2 = FALSE;
    Head->IbootChannel = 0u;
    Head->IbootSeq = 0u;
    Head->IbootCmdId = 0u;
    Head->IbootReplyReceived = FALSE;
    Head->IbootReplyRetcode = 0u;
    Head->IbootReplyLen = 0u;

    Head->DptxAnnounced = FALSE;
    Head->DptxWireV2 = FALSE;
    Head->DptxChannel = 0u;
    Head->DptxSeq = 0u;
    Head->CtrlSeq = 0u;
    Head->DptxCmdId = 0u;
    Head->DptxReplyReceived = FALSE;
    Head->DptxReplyRetcode = 0u;
    Head->DptxReplyLen = 0u;
    RtlZeroMemory(Head->DptxReplyData, sizeof(Head->DptxReplyData));

    /* Keep OOL backing pages (CpuVa/PhysPages) and clear only DART mapping state. */
    Head->IbootTxBuf.Mapped = FALSE;
    Head->IbootTxBuf.Iova = 0u;
    Head->IbootTxBuf.MappedLength = 0u;
    Head->IbootRxBuf.Mapped = FALSE;
    Head->IbootRxBuf.Iova = 0u;
    Head->IbootRxBuf.MappedLength = 0u;
    Head->DptxTxBuf.Mapped = FALSE;
    Head->DptxTxBuf.Iova = 0u;
    Head->DptxTxBuf.MappedLength = 0u;
    Head->DptxRxBuf.Mapped = FALSE;
    Head->DptxRxBuf.Iova = 0u;
    Head->DptxRxBuf.MappedLength = 0u;
    Head->AvAudioTxBuf.Mapped = FALSE;
    Head->AvAudioTxBuf.Iova = 0u;
    Head->AvAudioTxBuf.MappedLength = 0u;
    Head->AvAudioRxBuf.Mapped = FALSE;
    Head->AvAudioRxBuf.Iova = 0u;
    Head->AvAudioRxBuf.MappedLength = 0u;
    Head->AvAudioEp = 0u;
    Head->AvAudioOpen = FALSE;
    Head->AvAudioPrepared = FALSE;
    Head->AvAudioLinkRunning = FALSE;
    Head->AvAudioTerminating = FALSE;
    Head->AvAudioNeedsProbe = FALSE;
    Head->AvAudioNeedsNotifyPlug = FALSE;
    Head->AvAudioNeedsNotifyUnplug = TRUE;
    Head->AvAudioTxBusy = FALSE;
    Head->AvAudioTxBroken = FALSE;
    Head->AvAudioCallPending = FALSE;
    Head->AvOpenQueued = 0u;
    Head->AvReplyLen = 0u;
    RtlZeroMemory(&Head->AvElements, sizeof(Head->AvElements));

    for (i = 0; i < DISPEXT_FB_COUNT; i++) {
        Head->FbMapped[i] = FALSE;
        Head->FbIova[i] = 0u;
    }
    Head->State = APPLE_DISPEXT_STATE_INIT;

    if (Ctx->ActiveHead == Head) {
        RtlZeroMemory(Ctx->RawTimingModes, sizeof(Ctx->RawTimingModes));
        Ctx->TimingModeCount = 0u;
        RtlZeroMemory(Ctx->RawColorModes, sizeof(Ctx->RawColorModes));
        Ctx->ColorModeCount = 0u;
        Ctx->ActiveTimingIdx = 0u;
        Ctx->ActiveColorIdx = 0u;
        for (i = 0; i < DISPEXT_FB_COUNT; i++) {
            Ctx->FbSupersededUs[i] = 0ULL;
        }
        Ctx->FrontFb = 0u;
        Ctx->Status.State = APPLE_DISPEXT_STATE_INIT;
    }
}

static NTSTATUS DispExtEvtDeviceD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PDISPEXT_CONTEXT Ctx = DispExtGetContext(Device);

    /* D3Final is followed by ReleaseHardware, which stops the worker itself. */
    if (TargetState == WdfPowerDeviceD3 && Ctx->WorkerThread != NULL) {
        DispExtStopWorker(Ctx);
        Ctx->ParkedForHibernate =
            (WdfDeviceGetSystemPowerAction(Device) == PowerActionHibernate ||
             WdfDeviceGetSystemPowerAction(Device) == PowerActionShutdownOff);
        Ctx->ParkedForSleep = TRUE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DispExtEvtDeviceD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PDISPEXT_CONTEXT Ctx = DispExtGetContext(Device);
    uint32_t h;

    UNREFERENCED_PARAMETER(PreviousState);
    if (!Ctx->ParkedForSleep) {
        return STATUS_SUCCESS;  /* first start: PrepareHardware started the worker */
    }
    KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    for (h = 0u; h < DISPEXT_ADT_MAX_SLOTS; h++) {
        if (Ctx->Heads[h] != NULL && DispExtHeadIsColdResetLocked(Ctx, Ctx->Heads[h])) {
            DispExtResetColdHeadLocked(Ctx, Ctx->Heads[h]);
        }
    }
    Ctx->ParkedForSleep = FALSE;
    Ctx->ParkedForHibernate = FALSE;
    KeReleaseMutex(&Ctx->Lock, FALSE);
    return DispExtStartWorker(Ctx);
}

static NTSTATUS DispExtEvtDevicePrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PDISPEXT_CONTEXT Ctx = DispExtGetContext(Device);
    ULONG ResCount;
    ULONG i;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    Ctx->PnpMemCount = 0u;
    ResCount = (ResourcesTranslated != NULL) ? WdfCmResourceListGetCount(ResourcesTranslated) : 0u;
    for (i = 0; i < ResCount && Ctx->PnpMemCount < ARRAYSIZE(Ctx->PnpMemPa); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (Desc != NULL && Desc->Type == CmResourceTypeMemory && Desc->u.Memory.Length != 0u) {
            Ctx->PnpMemPa[Ctx->PnpMemCount]  = Desc->u.Memory.Start;
            Ctx->PnpMemLen[Ctx->PnpMemCount] = Desc->u.Memory.Length;
            Ctx->PnpMemCount++;
        }
    }

    if (Ctx->DisplayStateHandle == NULL) {
        if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
                WdfDeviceWdmGetDeviceObject(Device),
                &kDispExtGuidConsoleDisplayState,
                DispExtDisplayStateCallback,
                Ctx,
                &Ctx->DisplayStateHandle))) {
            Ctx->DisplayStateHandle = NULL;
        }
    }

    return DispExtStartWorker(Ctx);
}

static NTSTATUS DispExtEvtDeviceReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PDISPEXT_CONTEXT Ctx = DispExtGetContext(Device);
    uint32_t h;
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (Ctx->AvCallbackReg != NULL) {
        ExUnregisterCallback(Ctx->AvCallbackReg);
        Ctx->AvCallbackReg = NULL;
    }
    if (Ctx->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(Ctx->DisplayStateHandle);
        Ctx->DisplayStateHandle = NULL;
    }
    DispExtStopWorker(Ctx);
    for (h = 0u; h < DISPEXT_ADT_MAX_SLOTS; h++) {
        if (Ctx->Heads[h] != NULL) {
            DispExtFreeAvMessages(Ctx->Heads[h]);
            DispExtUnmapHeadHardware(Ctx->Heads[h]);
            Ctx->Heads[h]->State = APPLE_DISPEXT_STATE_INIT;
        }
    }
    if (Ctx->AvCallbackObj != NULL) {
        ObDereferenceObject(Ctx->AvCallbackObj);
        Ctx->AvCallbackObj = NULL;
    }
    Ctx->ActiveHead = NULL;
    Ctx->ParkedForSleep = FALSE;
    Ctx->Status.State = APPLE_DISPEXT_STATE_INIT;
    return STATUS_SUCCESS;
}

static VOID DispExtEvtDeviceCleanup(_In_ WDFOBJECT DeviceObject)
{
    PDISPEXT_CONTEXT Ctx = DispExtGetContext((WDFDEVICE)DeviceObject);
    uint32_t h;

    if (Ctx == NULL) {
        return;
    }
    for (h = 0u; h < DISPEXT_ADT_MAX_SLOTS; h++) {
        if (Ctx->Heads[h] != NULL) {
            ExFreePoolWithTag(Ctx->Heads[h], DISPEXT_TAG);
            Ctx->Heads[h] = NULL;
        }
    }
    Ctx->ActiveHead = NULL;
}

static NTSTATUS DispExtEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_PNPPOWER_EVENT_CALLBACKS PnpCallbacks;
    WDF_IO_QUEUE_CONFIG QueueConfig;
    WDFDEVICE Device;
    PDISPEXT_CONTEXT Ctx;
    DECLARE_CONST_UNICODE_STRING(NtName, APPLE_DISPEXT_NT_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(DosName, APPLE_DISPEXT_DOS_DEVICE_NAME);
    /* Allow SYSTEM, Administrators, and LOCAL SERVICE (UMDF WUDFHost / AppleDisplayExtIdd). */
    DECLARE_CONST_UNICODE_STRING(Sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;LS)");
    static const GUID kSystemClassGuid = {
        0x4d36e97du, 0xe325u, 0x11ceu, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 }
    };
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);

    Status = WdfDeviceInitAssignName(DeviceInit, &NtName);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    WdfDeviceInitSetDeviceClass(DeviceInit, &kSystemClassGuid);
    WdfDeviceInitSetCharacteristics(DeviceInit, FILE_DEVICE_SECURE_OPEN, TRUE);
    Status = WdfDeviceInitAssignSDDLString(DeviceInit, &Sddl);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpCallbacks);
    PnpCallbacks.EvtDevicePrepareHardware = DispExtEvtDevicePrepareHardware;
    PnpCallbacks.EvtDeviceReleaseHardware = DispExtEvtDeviceReleaseHardware;
    PnpCallbacks.EvtDeviceD0Entry = DispExtEvtDeviceD0Entry;
    PnpCallbacks.EvtDeviceD0Exit = DispExtEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &PnpCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, DISPEXT_CONTEXT);
    Attr.EvtCleanupCallback = DispExtEvtDeviceCleanup;
    Status = WdfDeviceCreate(&DeviceInit, &Attr, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Status = WdfDeviceCreateSymbolicLink(Device, &DosName);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Ctx = DispExtGetContext(Device);
    RtlZeroMemory(Ctx, sizeof(*Ctx));
    Ctx->Device = Device;
    KeInitializeMutex(&Ctx->Lock, 0u);
    KeInitializeEvent(&Ctx->StopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Ctx->ReconnectEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Ctx->DisplayWakeEvent, SynchronizationEvent, FALSE);

    Ctx->PortIndex = 0u;
    Ctx->Status.Version = 1u;
    Ctx->Status.PortIndex = 0u;
    Ctx->Status.LinkRateMbps = 5400u;
    Ctx->Status.ActiveLanes = 2u;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&QueueConfig, WdfIoQueueDispatchParallel);
    /* Non-power-managed so IddCx / clients never hang D0Exit (bugcheck 0x9F). */
    QueueConfig.PowerManaged = WdfFalse;
    QueueConfig.EvtIoDeviceControl = DispExtEvtIoDeviceControl;
    Status = WdfIoQueueCreate(Device, &QueueConfig, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (NT_SUCCESS(Status)) {
        UNICODE_STRING CbName;
        OBJECT_ATTRIBUTES Oa;
        RtlInitUnicodeString(&CbName, AURORA_DCP_AV_AUDIO_CALLBACK_NAME);
        InitializeObjectAttributes(&Oa, &CbName, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
        if (NT_SUCCESS(ExCreateCallback(&Ctx->AvCallbackObj, &Oa, TRUE, TRUE))) {
            Ctx->AvCallbackReg = ExRegisterCallback(Ctx->AvCallbackObj, DispExtAvAudioCallback, Ctx);
        }
    }
    return Status;
}

NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    WDF_DRIVER_CONFIG_INIT(&Config, DispExtEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE);
}
