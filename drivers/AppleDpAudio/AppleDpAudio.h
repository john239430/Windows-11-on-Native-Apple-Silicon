/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DP_AUDIO_H
#define ASI_APPLE_DP_AUDIO_H

#include <ntddk.h>
#include <wdf.h>
#include <acx.h>

#include "AppleAdtCore.h"
#include "AppleAscCore.h"
#include "AppleRtkitRuntimeCore.h"
#include "AppleSioCore.h"
#include "AppleSioDmaCore.h"
#include "AppleDpAdmacCore.h"
#include "AppleDcpExtBridge.h"
#include "AppleDcpAvAudioCore.h"

#define DP_AUDIO_POOL_TAG           'uApD' /* 'DpAu' */
#define DP_AUDIO_MAX_PORTS          4u
#define DP_AUDIO_ISOC_DART_SID      30u
#define DP_AUDIO_DART_PAGE_SIZE     16384u /* 16 KiB Apple T8110 DART page */
#define DP_AUDIO_DART_MAX_PA        0x3FFFFFFFFFFLL /* 42-bit output addresses */
#define DP_AUDIO_RING_IOVA_BASE     UINT64_C(0x00100000)

/* SIO-DMA fixed IOVA layout inside dart-sio SID 0 (42-bit 3-level walk):
 *   0x00030000 .. 0x0007FFFF : SIO firmware boot tables (copy_rules_v10)
 *   0x00100000 .. 0x00103FFF : 4 KiB SIO shared memory (chan_config + 64 descs)
 *   0x00140000 .. 0x001FFFFF : RTKit crashlog/syslog/ioreport/oslog buffers
 *   0x00200000 .. 0x003FFFFF : Port 0 (dcpext0 / dp-audio1) cyclic ring (up to 2 MiB)
 *   0x00400000 .. 0x005FFFFF : Port 1 (dcpext1 / dp-audio2) cyclic ring (up to 2 MiB)
 *   0x00600000 .. 0x007FFFFF : Port 2 (dcpext2 / dp-audio3) cyclic ring (up to 2 MiB)
 *   0x00800000 .. 0x009FFFFF : Port 3 (dcpext3 / dp-audio4) cyclic ring (up to 2 MiB)
 *   0x10000000000+           : Preloaded SIO firmware segment-ranges (__TEXT/__DATA)
 */
#define DP_AUDIO_SIO_SHMEM_IOVA            UINT64_C(0x00100000)
#define DP_AUDIO_SIO_RTKIT_IOVA_BASE       UINT64_C(0x00140000)
#define DP_AUDIO_SIO_PORT_RING_IOVA_BASE   UINT64_C(0x00200000)
#define DP_AUDIO_SIO_PORT_RING_IOVA_STRIDE UINT64_C(0x00200000)
#define DP_AUDIO_SIO_PORT_RING_IOVA(idx) \
    (DP_AUDIO_SIO_PORT_RING_IOVA_BASE + (UINT64)(idx) * DP_AUDIO_SIO_PORT_RING_IOVA_STRIDE)
#define DP_AUDIO_SIO_MAX_PT_PAGES          16u
#define DP_AUDIO_SIO_MAX_RTK_BUFS          8u
#define DP_AUDIO_SIO_DESC_STRIDE           16u /* desc slices [0..15], [16..31], [32..47], [48..63] */

C_ASSERT(DP_AUDIO_MAX_PORTS * DP_AUDIO_SIO_DESC_STRIDE <= NTASI_SIO_MAX_DESC_SLOTS);

/* T8110 DART registers (16 KiB pages).
 * Matches Linux drivers/iommu/apple-dart.c and Glass AppleDartT8110DomainCore.h. */
#define DART_T8110_PARAMS1           0x0000u
#define DART_T8110_PARAMS2           0x0004u
#define DART_T8110_TLB_OP            0x0080u
#define DART_T8110_TLB_OP_FLUSH_SID  (UINT32_C(1) << 8)
#define DART_T8110_TLB_OP_BUSY       (UINT32_C(1) << 31)
#define DART_T8110_ERROR             0x0100u
#define DART_T8110_ERROR_ADDR_LO     0x0170u
#define DART_T8110_ERROR_ADDR_HI     0x0174u
#define DART_T8110_STREAM_ENABLE     0x0c00u
#define DART_T8110_STREAM_DISABLE    0x0c20u
#define DART_T8110_TCR(sid)          (0x1000u + (sid) * 4u)
#define DART_T8110_TCR_TXEN          UINT32_C(0x00000001)
#define DART_T8110_TTBR(sid)         (0x1400u + (sid) * 4u)
#define DART_T8110_TTBR_VALID        UINT32_C(0x00000001)
#define DART_T8110_TTBR_PA_SHIFT     14u
#define DART_T8110_TTBR_FIELD_SHIFT  2u
#define DART_T8110_PTE_VALID         UINT64_C(1)
#define DART_T8110_PTE_PA_SHIFT      14u
#define DART_T8110_PTE_OFFSET_SHIFT  10u
#define DART_T8110_PTE_SP_END_FULL   (UINT64_C(0xfff) << 40)

typedef enum _DP_AUDIO_BACKEND_KIND {
    DP_AUDIO_BACKEND_NONE  = 0,
    DP_AUDIO_BACKEND_ADMAC = 1, /* T8142+ evolved display ADMAC */
    DP_AUDIO_BACKEND_SIO   = 2, /* M1-M3 / T6030 SIO-DMA coprocessor */
} DP_AUDIO_BACKEND_KIND;

typedef struct _DP_AUDIO_DART_RING {
    PVOID            RingRawVa;
    PVOID            RingVa;
    PHYSICAL_ADDRESS RingPa;
    ULONG            RingBytes;
    PVOID            L1RawVa;
    PVOID            L1Va;
    PHYSICAL_ADDRESS L1Pa;
    PVOID            L2RawVa;
    PVOID            L2Va;
    PHYSICAL_ADDRESS L2Pa;
    UINT64           IovaBase;
    BOOLEAN          Mapped;
} DP_AUDIO_DART_RING, *PDP_AUDIO_DART_RING;

typedef struct _DP_AUDIO_CONTIG_ALLOC {
    PVOID            RawVa;
    PVOID            Va;
    PHYSICAL_ADDRESS Pa;
    ULONG            Bytes;
} DP_AUDIO_CONTIG_ALLOC;

/* The DMA plays its own non-cached ring; the client's packets are ordinary memory.
 * Each finished DMA period copies the client's next chunk this many periods ahead,
 * so a client that runs late is heard as silence, never as a stale period. */
#define DP_AUDIO_DMA_PERIODS        8u
#define DP_AUDIO_LEAD_PERIODS       3u
#define DP_AUDIO_CHUNK_MIN_BYTES    1920u /* 5 ms at 48 kHz */
#define DP_AUDIO_CLIENT_FRAME_BYTES 8u    /* stereo, 24 valid bits in 32 */
#define DP_AUDIO_MAX_RESTARTS       8u

/* A sink needs this long after it connects before its first link holds. */
#define DP_AUDIO_SINK_SETTLE_MS     1500u
/* The service can refuse while the display wakes; it is back within a second. */
#define DP_AUDIO_LINK_RETRIES       10u
#define DP_AUDIO_LINK_RETRY_MS      100u

/* The client's side of a stream. Guarded by the port's HwLock. */
typedef struct _DP_AUDIO_RENDER {
    PMDL      Mdl;
    PUCHAR    Va;
    ULONG     PacketCount;
    ULONG     PacketSize;
    ULONG     ChunkBytes;
    ULONGLONG CopiedBytes;    /* the client's clock; only moves forward */
    ULONGLONG LastQpc;        /* when CopiedBytes last moved */
    ULONG     LastClientPacket;
    BOOLEAN   ClientPacketValid;
    BOOLEAN   EosValid;
    ULONG     EosPacket;
    ULONG     EosLength;
    ULONG     UnderrunChunks;
} DP_AUDIO_RENDER, *PDP_AUDIO_RENDER;

typedef struct _DP_AUDIO_SIO_TAG {
    BOOLEAN  InUse;
    BOOLEAN  IsAsyncIssue;
    BOOLEAN  Done;
    BOOLEAN  Acked;
    ULONG    PortIndex;
    UINT32   ReplyData;
} DP_AUDIO_SIO_TAG;

typedef struct _DP_AUDIO_SIO {
    BOOLEAN                     Initialized;
    BOOLEAN                     Booted;
    BOOLEAN                     Crashed;
    BOOLEAN                     DartInstalled;
    APPLE_ADT_SIO_DPAUDIO_INFO  Adt;

    /* Mapped MMIO: SIO ASC (reg[0], mbox at +0x8000) and shared dart-sio */
    PUCHAR                      AscVa;
    SIZE_T                      AscLen;
    volatile UINT32            *DartVa;
    SIZE_T                      DartLen;

    /* 3-level 42-bit T8110 DART page-table pool (SID 0 ONLY!) */
    DP_AUDIO_CONTIG_ALLOC       L0Table;
    DP_AUDIO_CONTIG_ALLOC       PtPool[DP_AUDIO_SIO_MAX_PT_PAGES];
    ULONG                       PtPoolUsed;

    /* Staged SIO firmware tables (0x30000), 4 KiB shmem (0x100000), RTKit bufs */
    DP_AUDIO_CONTIG_ALLOC       FwStage;
    struct ntasi_sio_staged_fwdata StagedFw;
    DP_AUDIO_CONTIG_ALLOC       Shmem;
    DP_AUDIO_CONTIG_ALLOC       RtkBufs[DP_AUDIO_SIO_MAX_RTK_BUFS];
    ULONG                       RtkBufCount;
    UINT64                      NextRtkIova;

    /* RTKit runtime & locks */
    struct ntasi_asc_transport   Asc;
    struct ntasi_rtkit_runtime   Rtkit;
    WDFWAITLOCK                  CallLock;
    WDFSPINLOCK                  MboxLock;

    /* SIO tag allocator (1..15) */
    DP_AUDIO_SIO_TAG             Tags[NTASI_SIO_NTAGS];
    ULONG                        LastTag;

    /* Optional ACPI recv-not-empty IRQ + high-res 1 ms active-stream timer */
    WDFINTERRUPT                 Interrupt;
    PEX_TIMER                    PollTimer;
    volatile LONG                ActiveStreams;
    BOOLEAN                      TimerRunning;

    /* Diagnostics */
    ULONG                        ProtoVersion;
    ULONG                        BootStage;
    ULONG                        BootStatus;
    ULONG                        ParamsSent;
    ULONG                        Acks;
    ULONG                        Nacks;
    ULONG                        Reports;
    ULONG                        DartError;
    ULONG                        CpuStatus;
} DP_AUDIO_SIO, *PDP_AUDIO_SIO;

struct _DP_AUDIO_DEVICE;

typedef struct _DP_AUDIO_PORT {
    struct _DP_AUDIO_DEVICE *Device;
    ULONG                    PortIndex; /* 0..3 = dcpext0..3 (dp-audio1..4) */
    BOOLEAN                  Present;

    /* ADMAC backend MMIO mappings (T8142: admac, isoc-dart, ced, ssw, pmgr) */
    volatile UINT32 *AdmacVa;
    ULONG            AdmacLen;
    volatile UINT32 *DartVa;
    ULONG            DartLen;
    volatile UINT32 *CedVa;
    ULONG            CedLen;
    volatile UINT32 *SswVa;
    ULONG            SswLen;
    volatile UINT32 *PmgrVa;
    ULONG            PmgrLen;

    WDFINTERRUPT     Interrupt;
    WDFSPINLOCK      HwLock;
    WDFWAITLOCK      StreamLock;

    struct dp_admac_state AdmacState;
    DP_AUDIO_DART_RING    Ring;
    AURORA_DPAU_PORT_TUNABLES Tunables;
    BOOLEAN               HasTunables;

    /* SIO-DMA backend per-port state (guarded by Device->Sio.MboxLock + HwLock) */
    ULONG            SioChan;          /* e.g. 0x66, 0x68, 0x6A, 0x6C */
    ULONG            SioDescBase;      /* PortIndex * DP_AUDIO_SIO_DESC_STRIDE */
    BOOLEAN          SioConfigured;
    BOOLEAN          SioRunning;
    BOOLEAN          SioTerminating;
    BOOLEAN          SioIssuePending;
    ULONG            SioNextPeriod;
    ULONG            SioInflight;
    ULONG            SioCfgStatus;
    BOOLEAN          SioDpaPowered;

    /* Live sink + stream state */
    volatile LONG    SinkConnected;
    ULONG            SampleRate;
    ULONG            Channels;
    ULONG            SampleBits;
    ULONG            PeriodBytes;
    ULONGLONG        PeriodsCompleted;
    ULONGLONG        SinkConnectMs;
    DP_AUDIO_RENDER  Render;
    volatile LONG    PendingCause;  /* acknowledged in the ISR, handled in the DPC */
    BOOLEAN          Powered;
    BOOLEAN          LinkOpen;
    BOOLEAN          LinkPrepared;
    BOOLEAN          LinkStarted;

    /* Telemetry (device registry key, Port<N>...) */
    ULONG            Starts;
    ULONG            StartStatus;
    ULONG            Restarts;
    ULONG            DmaErrors;
    ULONG            LastErrorCause;

    /* ACX 1.1 objects */
    ACXCIRCUIT       Circuit;
    ACXPIN           HostPin;
    ACXPIN           BridgePin;
    ACXJACK          Jack;
    ACXSTREAM        ActiveStream;
} DP_AUDIO_PORT, *PDP_AUDIO_PORT;

typedef struct _DP_AUDIO_DEVICE {
    WDFDEVICE             WdfDevice;
    DP_AUDIO_BACKEND_KIND Backend;
    BOOLEAN               HardwareReady;
    BOOLEAN               CircuitsCreated;
    PCALLBACK_OBJECT      AvCallbackObj;
    PVOID                 AvCallbackReg;
    DP_AUDIO_SIO          Sio;
    DP_AUDIO_PORT         Ports[DP_AUDIO_MAX_PORTS];
} DP_AUDIO_DEVICE, *PDP_AUDIO_DEVICE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DP_AUDIO_DEVICE, DpAudioGetContext)

/* Shared allocation / telemetry / bridge helpers in AppleDpAudio.c */
PVOID    DpAllocAligned16K(ULONG Bytes, PVOID *RawOut, PHYSICAL_ADDRESS *PaOut);
NTSTATUS DpAudioPortConfigureRing(PDP_AUDIO_PORT Port, ULONG PeriodBytes);
VOID     DpAudioPortReleaseRing(PDP_AUDIO_PORT Port);
NTSTATUS DpAudioPortStartStream(PDP_AUDIO_PORT Port, ULONG SampleRate,
                                ULONG Channels, ULONG SampleBits);
VOID     DpAudioPortStopStream(PDP_AUDIO_PORT Port);
VOID     DpAudioPortUpdateJackState(PDP_AUDIO_PORT Port, BOOLEAN Connected);
VOID     DpAudioPublishTelemetry(PDP_AUDIO_PORT Port);

/* SIO-DMA backend implemented in AppleDpSio.c */
NTSTATUS DpSioPrepareHardware(PDP_AUDIO_DEVICE Dev, WDFCMRESLIST ResourcesRaw,
                              WDFCMRESLIST ResourcesTranslated);
VOID     DpSioReleaseHardware(PDP_AUDIO_DEVICE Dev);
NTSTATUS DpSioD0Entry(PDP_AUDIO_DEVICE Dev);
VOID     DpSioD0Exit(PDP_AUDIO_DEVICE Dev);
NTSTATUS DpSioMapPortRing(PDP_AUDIO_PORT Port);
NTSTATUS DpSioPowerUpPort(PDP_AUDIO_PORT Port);
NTSTATUS DpSioStartPortDma(PDP_AUDIO_PORT Port);
VOID     DpSioStopPortDma(PDP_AUDIO_PORT Port);
VOID     DpSioPublishTelemetry(PDP_AUDIO_DEVICE Dev);

/* ACX 1.1 helpers implemented in AppleDpAcx.c */
BOOLEAN  DpAudioRenderPeriodLocked(PDP_AUDIO_PORT Port, ULONGLONG Qpc, ULONG *CompletedPacket);
NTSTATUS DpAudioAcxInitializeDevice(WDFDEVICE Device);
NTSTATUS DpAudioAcxCreateCircuits(PDP_AUDIO_DEVICE Dev);
VOID     DpAudioAcxNotifyJackChange(PDP_AUDIO_PORT Port, BOOLEAN Connected);

#endif
