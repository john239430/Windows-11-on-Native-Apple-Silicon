/* SPDX-License-Identifier: MIT */
/*
 * AppleAvd.sys - Apple Silicon (T6031 / T8142 / T8152) Hardware Video Decoder Driver.
 *
 * Non-PnP WDM kernel driver exposing \\.\AppleAvd:
 *   - T6031 (M3 Max) / T8142 (M5): PMGR AVD_SYS, v2 dart-avd, MIT CM3 queue
 *     firmware (AVQ1 ABI 2 + AVM2 multi-VP pools)
 *   - T8152 (M6 / J804 / Kopsia): PMGR2 PSD #50, Gen3 dart-avd (TLBI HVC,
 *     1 TiB IOVA window), direct host-driven Kopsia backend (no CM3 firmware)
 *     with cleanroom external tunable blob (\SystemRoot\System32\drivers\apple-avd-t8152.bin)
 *   - Provides zero-copy cached DMA buffers mapped into both DART IOVA and the
 *     caller's user-mode address space (with process-safe IRP_MJ_CLEANUP)
 *   - Executes hardware decode programs with automatic fault diagnostics and
 *     reset recovery.
 */

#include <ntifs.h>
#include <wdmsec.h>
#include <intrin.h>

#include "ApplePmgrCore.h"
#include "AppleDartCore.h"
#include "AppleAdtCore.h"
#include "AppleAvdIoctl.h"
#include "AppleAvdTunable.h"
#include "avd_fw_v5_t2.h"
#include "avd_fw_v4_t0.h"

#define AVD_POOL_TAG                  'dvAA'
#define AVD_MAX_FABRIC_PARENTS        4u
#ifndef PO_CB_SYSTEM_STATE_LOCK
#define PO_CB_SYSTEM_STATE_LOCK       3
#endif

/* J804 (T8152) Aura EL2 Borealis media handoff + Gen3 DART TLBI HVC contract. */
#define AVD_J804_MEDIA_CAPS_CALL      0x4A384D4544434150ULL /* "J8MEDCAP" */
#define AVD_J804_MEDIA_CAPS_ACK       0x4A384D45444F4BULL   /* "J8MEDOK\0" */
#define AVD_J804_MEDIA_CAP_AVD        (1ULL << 5)
#define AVD_J804_HANDOFF_PA           0xF70040000ULL
#define AVD_J804_HANDOFF_SIZE         0x4000u
#define AVD_J804_HANDOFF_MAGIC        0x4456384Au /* "J8VD" */
#define AVD_J804_TLBI_CALL            0x415644544C420001ULL /* "AVDTLB\0\1" */
#define AVD_J804_TLBI_ACK             0x415644544C424F4BULL /* "AVDTLBOK" */

#pragma pack(push, 1)
typedef struct _AVD_J804_HANDOFF {
    uint32_t Magic;
    uint32_t Version;
    uint32_t ChipId;
    uint32_t Flags;
    uint64_t PsdPa;
    uint64_t DartPa;
    uint32_t DartSize;
    uint32_t Reserved0;
    uint64_t CtrlPa;
    uint32_t CtrlSize;
    uint32_t Reserved1;
    uint64_t WrapCtrlPa;
    uint32_t WrapCtrlSize;
    uint32_t Reserved2;
    uint64_t PioDmaPa;
    uint32_t PioDmaSize;
    uint32_t Reserved3;
    uint64_t DmaBase;
    uint64_t DmaSize;
    uint64_t TlbiHvcCall;
} AVD_J804_HANDOFF;
#pragma pack(pop)

typedef struct _AVD_SOC_PROFILE {
    uint32_t SocId;
    BOOLEAN UsePmgr2Psd;
    BOOLEAN UseDirectHost;
    uint64_t PmgrBase;
    uint32_t PmgrSize;
    uint32_t PsdOffset;
    uint32_t FabricParentCount;
    uint32_t FabricParentOff[AVD_MAX_FABRIC_PARENTS];
    uint32_t AvdSysOff;
    uint64_t DartBase;
    uint32_t DartSize;
    uint64_t CodeBase;
    uint32_t CodeSize;
    uint64_t SramBase;
    uint32_t SramSize;
    uint64_t MboxBase;
    uint32_t MboxSize;
    uint64_t CtrlBase;
    uint32_t CtrlSize;
    uint64_t WrapCtrlBase;
    uint32_t WrapCtrlSize;
    uint64_t PioDmaBase;
    uint32_t PioDmaSize;
    uint64_t IovaBase;
    uint64_t IovaSize;
    uint32_t ExpectedAperture;
    uint32_t ExpectedHwVersion;
    uint32_t DirectFifoSlots;
    uint32_t DirectVpPool[4];
    const uint32_t *FwWords;
    uint32_t FwWordCount;
    uint32_t Quirks;
} AVD_SOC_PROFILE;

/* Default IOVA window on T6031/T8142: [1 MiB, 1 GiB) */
#define AVD_IOVA_BASE                 0x00100000ULL
#define AVD_IOVA_SIZE                 0x3FE00000ULL

/* T8142 (J813 / M5): v5-t2 CM3 firmware, 3 AV1 VPs, v5 quirks. */
static const AVD_SOC_PROFILE g_AvdProfileT8142 = {
    .SocId = 0x8142u,
    .UsePmgr2Psd = FALSE,
    .UseDirectHost = FALSE,
    .PmgrBase = 0x380700000ULL,
    .PmgrSize = 0x1000u,
    .FabricParentCount = 0u,
    .FabricParentOff = { 0u, 0u, 0u, 0u },
    .AvdSysOff = 0x310u,
    .DartBase = 0x501020000ULL,
    .DartSize = 0x20000u,
    .CodeBase = 0x501080000ULL,
    .CodeSize = 0x14000u,
    .SramBase = 0x501094000ULL,
    .SramSize = 0x14000u,
    .MboxBase = 0x5010A8000ULL,
    .MboxSize = 0x4000u,
    .CtrlBase = 0x501100000ULL,
    .CtrlSize = 0x10000u,
    .IovaBase = AVD_IOVA_BASE,
    .IovaSize = AVD_IOVA_SIZE,
    .ExpectedAperture = 0x01094000u,
    .FwWords = g_AppleAvdFwV5T2,
    .FwWordCount = APPLE_AVD_FW_V5_T2_WORDS,
    .Quirks = APPLE_AVD_QUIRK_HEVC_V5_HEADER | APPLE_AVD_QUIRK_H264_MV_128,
};

/* T6031 (J516c / M3 Max): v4-t0 CM3 firmware, 2 AV1 VPs, no v5 quirks.
 * Live silicon maps CM3 code at +0x80000 (0x10000) and SRAM at +0x90000 (0x12000),
 * matching T8122 hardware layout. */
static const AVD_SOC_PROFILE g_AvdProfileT6031 = {
    .SocId = 0x6031u,
    .UsePmgr2Psd = FALSE,
    .UseDirectHost = FALSE,
    .PmgrBase = 0x292800000ULL,
    .PmgrSize = 0x1000u,
    .FabricParentCount = 4u,
    /* AFI -> AFNC1_IOA -> AFNC1_LS -> AFNC1_LW0 (enable-only; never power-gate). */
    .FabricParentOff = { 0x2b0u, 0x330u, 0x370u, 0x3b0u },
    .AvdSysOff = 0x410u,
    .DartBase = 0x2CD010000ULL,
    .DartSize = 0x4000u,
    .CodeBase = 0x2CD080000ULL,
    .CodeSize = 0x10000u,
    .SramBase = 0x2CD090000ULL,
    .SramSize = 0x12000u,
    .MboxBase = 0x2CD0A4000ULL,
    .MboxSize = 0x4000u,
    .CtrlBase = 0x2CD100000ULL,
    .CtrlSize = 0x10000u,
    .IovaBase = AVD_IOVA_BASE,
    .IovaSize = AVD_IOVA_SIZE,
    .ExpectedAperture = 0x01092000u,
    .FwWords = g_AppleAvdFwV4T0,
    .FwWordCount = APPLE_AVD_FW_V4_T0_WORDS,
    .Quirks = 0u,
};

/* T6030 (J514s / M3 Pro): v4-t0 CM3 firmware, 2 AV1 VPs, no v5 quirks.
 * Live ADT (/arm-io/avd @ 0x30A000000, /arm-io/dart-avd @ 0x30B010000,
 * PMGR 0x350700000 + 0x490 AVD_SYS; IOA2/LS2/LW20 are no_ps in T6030 PMGR). */
static const AVD_SOC_PROFILE g_AvdProfileT6030 = {
    .SocId = 0x6030u,
    .UsePmgr2Psd = FALSE,
    .UseDirectHost = FALSE,
    .PmgrBase = 0x350700000ULL,
    .PmgrSize = 0x1000u,
    .FabricParentCount = 0u,
    .FabricParentOff = { 0u, 0u, 0u, 0u },
    .AvdSysOff = 0x490u,
    .DartBase = 0x30B010000ULL,
    .DartSize = 0x4000u,
    .CodeBase = 0x30B080000ULL,
    .CodeSize = 0x10000u,
    .SramBase = 0x30B090000ULL,
    .SramSize = 0x12000u,
    .MboxBase = 0x30B0A4000ULL,
    .MboxSize = 0x4000u,
    .CtrlBase = 0x30B100000ULL,
    .CtrlSize = 0x10000u,
    .IovaBase = AVD_IOVA_BASE,
    .IovaSize = AVD_IOVA_SIZE,
    .ExpectedAperture = 0x01092000u,
    .FwWords = g_AppleAvdFwV4T0,
    .FwWordCount = APPLE_AVD_FW_V4_T0_WORDS,
    .Quirks = 0u,
};

/* T8152 (J804 / M6 / Kopsia): PMGR2 PSD #50, Gen3 dart-avd (1 TiB IOVA window),
 * direct host-driven backend (no CM3 firmware), VPs: HEVC=0..1, H264=4, VP9=8, AV1=9. */
static const AVD_SOC_PROFILE g_AvdProfileT8152Template = {
    .SocId = 0x8152u,
    .UsePmgr2Psd = TRUE,
    .UseDirectHost = TRUE,
    .PmgrBase = 0x303A10000ULL,
    .PmgrSize = 0x4000u,
    .PsdOffset = 0x3200u,
    .DartBase = 0x485020000ULL,
    .DartSize = 0xC000u,
    .CtrlBase = 0x485100000ULL,
    .CtrlSize = 0x10000u,
    .WrapCtrlBase = 0x4850C0000ULL,
    .WrapCtrlSize = 0x4000u,
    .PioDmaBase = 0x485070000ULL,
    .PioDmaSize = 0x4000u,
    .IovaBase = 0x10000100000ULL,
    .IovaSize = AVD_IOVA_SIZE,
    .ExpectedHwVersion = 0x40030u,
    .DirectFifoSlots = 7u,
    .DirectVpPool = { 0x003u, 0x010u, 0x100u, 0x200u },
    .Quirks = APPLE_AVD_QUIRK_HEVC_V5_HEADER | APPLE_AVD_QUIRK_H264_MV_128 |
              APPLE_AVD_QUIRK_NO_RECOVERY_RESET | APPLE_AVD_QUIRK_DIRECT_HOST,
};

static AVD_SOC_PROFILE g_AvdProfileT8152Runtime;

#define AVD_DART_SID_COUNT_USED       3u /* SIDs 0, 1, 2 */

/* PMGR additional bits */
#define AVD_PMGR_PS_RESET             (1u << 29)
#define AVD_PMGR_BUSY                 (1u << 11)

/* T8110 / T8142 DART registers */
#define AVD_DART_PARAMS1              0x0000u
#define AVD_DART_PARAMS2              0x0004u
#define AVD_DART_PARAMS3              0x0008u
#define AVD_DART_PARAMS4              0x000cu
#define AVD_DART_TLB_CMD              0x0080u
#define AVD_DART_TLB_CMD_BUSY         (1u << 31)
#define AVD_DART_TLB_CMD_V2           (1u << 15)
#define AVD_DART_TLB_CMD_FLUSH_SID    (1u << 8)
#define AVD_DART_ERROR                0x0100u
#define AVD_DART_ERROR_FLAG           (1u << 31)
#define AVD_DART_ERROR_ADDR_LO        0x0170u
#define AVD_DART_ERROR_ADDR_HI        0x0174u
#define AVD_DART_PROTECT              0x0200u
#define AVD_DART_STREAM_ENABLE        0x0c00u
#define AVD_DART_STREAM_DISABLE       0x0c20u
#define AVD_DART_TCR_BASE             0x1000u
#define AVD_DART_TCR_TRANSLATE        (1u << 0)
#define AVD_DART_TCR_FOUR_LEVEL       (1u << 3)
#define AVD_DART_TTBR_BASE            0x1400u
#define AVD_DART_TTBR_VALID           (1u << 0)
#define AVD_DART_V2_EXCEPTION0        0x4000u
#define AVD_DART_V2_ERR_SID_STATUS(s) (0x4100u + 4u * (s))
#define AVD_DART_V2_ERR_ADDR_LO(s)    (0x4500u + 8u * (s))
#define AVD_DART_V2_ERR_ADDR_HI(s)    (0x4504u + 8u * (s))

#define AVD_DART_PAGE_SHIFT           14u
#define AVD_DART_PAGE_SIZE            16384u
#define AVD_DART_ENTRIES_PER_TABLE    2048u
#define AVD_DART2_PADDR_MASK          0x0000003ffffffc00ULL
#define AVD_DART2_PADDR_SHIFT         4u

/* Maximum tracked IOVA free spans */
#define AVD_MAX_IOVA_SPANS            512u

/* Internal hardware instruction FIFO size (12 MiB, matching Linux fifo_size()) */
#define AVD_INST_FIFO_BYTES           (12u * 1024u * 1024u)
#define AVD_INST_FIFO_CHUNK_BYTES     (64u * 1024u)
#define AVD_INST_FIFO_NUM_CHUNKS      (AVD_INST_FIFO_BYTES / AVD_INST_FIFO_CHUNK_BYTES)

/* AVD mailbox registers */
#define AVD_REG_RUN_CTRL              0x08u
#define AVD_RUN_CTRL_RUN              (1u << 0)
#define AVD_RUN_CTRL_STOP             ((1u << 1) | (1u << 2) | (1u << 3))
#define AVD_REG_MBOX_IRQ_ENABLE       0x48u
#define AVD_REG_MBOX_IRQ_CLR          0x4cu
#define AVD_MBOX1_NOT_EMPTY           (1u << 3)
#define AVD_REG_MBOX0_STATUS          0x50u
#define AVD_REG_MBOX0_SEND            0x54u
#define AVD_REG_MBOX1_STATUS          0x5cu
#define AVD_REG_MBOX1_RETRIEVE        0x64u
#define AVD_MBOX_ENABLE               (1u << 0)
#define AVD_MBOX_STATUS_EMPTY         (1u << 17)
#define AVD_REG_FLAG0_SET             0x90u
#define AVD_REG_FLAG0_CLR             0x98u

/* AVD v5 / Kopsia (T8122 / T8142 / T8152) ctrl registers */
#define AVD_KOPSIA_VP_PUSH_BASE       0x00cu
#define AVD_KOPSIA_PP_KICK            0x040u
#define AVD_KOPSIA_VP_LIMIT_BASE      0x044u
#define AVD_KOPSIA_VP_LEVEL_BASE      0x07cu
#define AVD_KOPSIA_VP_STATUS_BASE     0x194u
#define AVD_KOPSIA_PP_STATUS          0x1c8u
#define AVD_KOPSIA_STATUS_ABORT       (1u << 0)
#define AVD_KOPSIA_STATUS_ERROR       (1u << 1)
#define AVD_KOPSIA_STATUS_DONE        (1u << 2)
#define AVD_KOPSIA_STATUS_ALL         (AVD_KOPSIA_STATUS_ABORT | AVD_KOPSIA_STATUS_ERROR | AVD_KOPSIA_STATUS_DONE)
#define AVD_V5_VP_CTRL_CM3_IRQ_MASK   0x15cu
#define AVD_V5_PP_CTRL_CM3_IRQ_MASK   0x190u
#define AVD_V5_VP_INSN_FIFO_IOVA_LO   0x1d0u
#define AVD_V5_VP_INSN_FIFO_IOVA_HI   0x20cu
#define AVD_V5_VP_INSN_FIFO_MASK      0x248u
#define AVD_V5_VP_INSN_FIFO_CACH      0x284u
#define AVD_V5_VP_INSN_FIFO_XFER      0x2c0u
#define AVD_VP_CM3_MASK               ((1u << 0) | (1u << 1) | (1u << 2))
#define AVD_PP_CM3_MASK               ((1u << 0) | (1u << 2))

/* AVD queue firmware (AVQ1 ABI 2 + AVM2) */
#define AVDQ_MAGIC                    0x41565131u /* "AVQ1" */
#define AVDQ_VERSION                  2u
#define AVDQ_COUNT                    16u
#define AVDQ_DESC_BYTES               64u
#define AVDQ_RING_OFFSET              0x8000u
#define AVDQ_INFO                     0x7fc0u
#define AVDQ_RING_LIMIT               0x6000u
#define AVDQ_INFO_RP                  (AVDQ_INFO + 0x38u)
#define AVDQ_INFO_WP                  (AVDQ_INFO + 0x3cu)
#define AVDQ_FEAT_SRAM_RING           (1u << 0)
#define AVDQ_FEAT_MULTI_KICK          (1u << 1)
#define AVDQ_FEAT_VP_DONE             (1u << 2)
#define AVDQ_FEAT_MULTI_VP            (1u << 3)
#define AVDQ_POOL_OFFSET              0x7f80u
#define AVDQ_POOL_MAGIC               0x41564d32u /* "AVM2" */
#define AVDQ_POOL_VERSION             1u
#define AVDQ_MAX_VPS                  12u
#define AVDQ_FLAG_SRAM                (1u << 0)
#define AVDQ_STATE_SUBMITTED          1u
#define AVDQ_STATE_COMPLETE           2u
#define AVDQ_NOTIFY_MASK              0xffff0000u
#define AVDQ_NOTIFY                   0x54530000u
#define AVDQ_VP_NOTIFY                0x54540000u
#define AVDQ_MAX_PP_EXTRA             255u

/* Descriptor word offsets */
#define D_MAGIC                       0x00u
#define D_TAG                         0x04u
#define D_CODEC                       0x08u
#define D_VP                          0x0cu
#define D_PROG_LO                     0x10u
#define D_PROG_HI                     0x14u
#define D_WORDS                       0x18u
#define D_KICK                        0x1cu
#define D_STATE                       0x20u
#define D_STATUS                      0x24u
#define D_CTAG                        0x28u
#define D_FLAGS                       0x2cu
#define D_PP_EXTRA                    0x30u
#define D_PP_CONT                     0x34u
#define D_RSVD0                       0x38u
#define D_RSVD1                       0x3cu

/* AVD EXEC opcode constants for revision 4 (T8142) */
#define AVD_OP_EXEC                   0x2b000000u
#define AVD_OP_EXEC_FIFO_MASK(v)      ((v) & 0xfu)
#define AVD_OP_EXEC_FIFO_IDX(v)       (((v) & 0xfu) << 4)
#define AVD_OP_EXEC_FLAG_START_REV4   (1u << 9)

typedef struct _AVD_IOVA_SPAN {
    uint64_t Base;
    uint64_t Size;
} AVD_IOVA_SPAN;

typedef struct _AVD_PT_NODE {
    struct _AVD_PT_NODE *Next;
    uint32_t Level;   /* 1 = L1 (under L0), 2 = L2 (leaf table) */
    uint32_t Key;     /* (l0 << 11) | l1 for L2, l0 for L1 */
    volatile uint64_t *Table;
    uint64_t Phys;
} AVD_PT_NODE;

typedef struct _AVD_USER_BUF {
    uint64_t Handle;
    uint64_t Iova;
    uint64_t Size;
    PVOID UserVa;
    PMDL Mdl;
    /* Primary contiguous path */
    PVOID ContigAlloc;
    SIZE_T ContigAllocSize;
    /* Fallback chunked 16 KiB path */
    PVOID *Chunks;
    ULONG ChunkCount;
} AVD_USER_BUF;

typedef struct _AVD_HANDLE_CTX {
    FAST_MUTEX Lock;
    AVD_USER_BUF Bufs[APPLE_AVD_MAX_BUFS_PER_HANDLE];
} AVD_HANDLE_CTX;

typedef struct _AVD_DEVICE_STATE {
    PDEVICE_OBJECT DeviceObject;
    const AVD_SOC_PROFILE *Profile;
    FAST_MUTEX HwLock;
    FAST_MUTEX DartLock;

    /* Mapped MMIO apertures */
    PUCHAR Pmgr;
    PUCHAR Dart;
    PUCHAR Code;
    PUCHAR Sram;
    PUCHAR Mbox;
    PUCHAR Ctrl;
    PUCHAR WrapCtrl;
    PUCHAR PioDma;

    /* J804 Gen3 DART TLBI HVC + external direct-mode tunables */
    uint64_t TlbiHvcCall;
    BOOLEAN TunableLoaded;
    APPLE_AVD_INIT_ENTRY *TunableInit;
    uint32_t TunableInitCount;
    APPLE_AVD_RMW_ENTRY *TunableRmw;
    uint32_t TunableRmwCount;

    /* DART geometry and page tables */
    uint32_t DartVersion;
    uint32_t DartVaWidth;
    uint32_t DartPaWidth;
    uint32_t DartPageSize;
    uint32_t DartNumSids;
    BOOLEAN DartFourLevel;
    uint64_t DartPaLimit;
    volatile uint64_t *DartRoot;
    uint64_t DartRootPhys;
    volatile uint64_t *DartEmptyRoot;
    uint64_t DartEmptyRootPhys;
    BOOLEAN DartParked;
    AVD_PT_NODE *PtNodes;

    /* IOVA allocator */
    AVD_IOVA_SPAN FreeSpans[AVD_MAX_IOVA_SPANS];
    uint32_t FreeSpanCount;
    uint64_t NextBufHandle;

    /* Internal 12 MiB instruction FIFO */
    uint64_t InstFifoIova;
    PVOID InstFifoChunks[AVD_INST_FIFO_NUM_CHUNKS];
    uint32_t InstFifoChunkCount;

    /* Hardware + firmware negotiated state */
    BOOLEAN Ready;
    uint32_t HwVersion;
    uint32_t Capabilities;
    uint32_t QfwActive;
    uint32_t RingOff;
    uint32_t RingWords;
    uint32_t RingWp;
    uint32_t FifoSlots;
    uint32_t MultiVp;
    uint32_t VpPool[4];
    uint32_t NextVp[4];
    uint32_t TagSeq;

    /* Diagnostics & counters */
    uint32_t LastError;
    uint32_t LastDartError;
    uint64_t LastDartFaultAddr;
    uint64_t FramesDecoded;
    uint64_t FrameErrors;
    uint64_t Resets;

    /* System power-state callback & S4 suspend/resume tracking */
    PCALLBACK_OBJECT PowerCallbackObj;
    PVOID PowerCallbackReg;
    BOOLEAN Powered;
    BOOLEAN Suspended;
    BOOLEAN ColdSuspended;
} AVD_DEVICE_STATE;

static AVD_DEVICE_STATE g_Avd;

/* --------------------------------------------------------- MMIO helpers */

static __forceinline uint32_t
AvdRead32(_In_ const volatile void *Base, _In_ uint32_t Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)((const volatile UCHAR *)Base + Off));
}

static __forceinline void
AvdWrite32(_In_ volatile void *Base, _In_ uint32_t Off, _In_ uint32_t Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Base + Off), Val);
}

static void
AvdDelayMs(_In_ uint32_t Ms)
{
    LARGE_INTEGER interval;
    interval.QuadPart = -10000LL * (LONGLONG)Ms;
    (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static void
AvdDelayUs(_In_ uint32_t Us)
{
    LARGE_INTEGER interval;
    interval.QuadPart = -10LL * (LONGLONG)Us;
    (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

/* --------------------------------------------------------- SoC Detection */

static BOOLEAN
AvdQueryJ804MediaCap(VOID)
{
#if defined(_M_ARM64) && defined(__clang__)
    register ULONGLONG x0 __asm__("x0") = AVD_J804_MEDIA_CAPS_CALL;
    register ULONGLONG x1 __asm__("x1") = 0ULL;
    __asm__ __volatile__("hvc #0" : "+r"(x0), "+r"(x1) : : "x2", "x3", "memory");
    return (x0 == AVD_J804_MEDIA_CAPS_ACK && (x1 & AVD_J804_MEDIA_CAP_AVD) != 0ULL)
               ? TRUE : FALSE;
#else
    return FALSE;
#endif
}

static void
AvdInvokeGen3TlbiHvc(_In_ const AVD_DEVICE_STATE *Dev, _In_ uint32_t Sid)
{
#if defined(_M_ARM64) && defined(__clang__)
    uint64_t callId = (Dev->TlbiHvcCall != 0ULL) ? Dev->TlbiHvcCall : AVD_J804_TLBI_CALL;
    register ULONGLONG x0 __asm__("x0") = callId;
    register ULONGLONG x1 __asm__("x1") = (ULONGLONG)Sid;
    __asm__ __volatile__("hvc #0" : "+r"(x0), "+r"(x1) : : "x2", "x3", "memory");
    UNREFERENCED_PARAMETER(x0);
    UNREFERENCED_PARAMETER(x1);
#else
    UNREFERENCED_PARAMETER(Dev);
    UNREFERENCED_PARAMETER(Sid);
#endif
}

static BOOLEAN
AvdReadJ804Handoff(_Out_ AVD_J804_HANDOFF *Out)
{
    RtlZeroMemory(Out, sizeof(*Out));
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)AVD_J804_HANDOFF_PA;
    PVOID va = MmMapIoSpaceEx(pa, AVD_J804_HANDOFF_SIZE, PAGE_READONLY);
    if (!va)
        return FALSE;
    RtlCopyMemory(Out, va, sizeof(*Out));
    MmUnmapIoSpace(va, AVD_J804_HANDOFF_SIZE);
    return (Out->Magic == AVD_J804_HANDOFF_MAGIC && Out->Version >= 1u &&
            Out->ChipId == 0x8152u &&
            Out->DartPa != 0ULL && Out->DartSize >= 0xC000u &&
            Out->CtrlPa != 0ULL && Out->CtrlSize >= 0x10000u &&
            Out->WrapCtrlPa != 0ULL && Out->WrapCtrlSize >= 0x4000u &&
            Out->PioDmaPa != 0ULL && Out->PioDmaSize >= 0x4000u &&
            Out->PsdPa != 0ULL)
               ? TRUE : FALSE;
}

static const AVD_SOC_PROFILE *
AvdSelectProfileFromAdt(_Inout_ AVD_DEVICE_STATE *Dev)
{
    /*
     * Check J804 (T8152) Aura EL2 media capability HVC FIRST: J804 does not
     * map the EL2 ADT alias at APPLE_ADT_AURA_EL2_PA (0x5300000000).
     */
    if (AvdQueryJ804MediaCap()) {
        AVD_J804_HANDOFF ho;
        if (AvdReadJ804Handoff(&ho)) {
            g_AvdProfileT8152Runtime = g_AvdProfileT8152Template;
            g_AvdProfileT8152Runtime.PmgrBase = ho.PsdPa & ~0x3FFFULL;
            g_AvdProfileT8152Runtime.PmgrSize = 0x4000u;
            g_AvdProfileT8152Runtime.PsdOffset = (uint32_t)(ho.PsdPa & 0x3FFFULL);
            g_AvdProfileT8152Runtime.DartBase = ho.DartPa;
            g_AvdProfileT8152Runtime.DartSize = ho.DartSize;
            g_AvdProfileT8152Runtime.CtrlBase = ho.CtrlPa;
            g_AvdProfileT8152Runtime.CtrlSize = ho.CtrlSize;
            g_AvdProfileT8152Runtime.WrapCtrlBase = ho.WrapCtrlPa;
            g_AvdProfileT8152Runtime.WrapCtrlSize = ho.WrapCtrlSize;
            g_AvdProfileT8152Runtime.PioDmaBase = ho.PioDmaPa;
            g_AvdProfileT8152Runtime.PioDmaSize = ho.PioDmaSize;
            if (ho.DmaBase != 0ULL && ho.DmaSize > 0x200000ULL) {
                uint64_t avail = ho.DmaSize - 0x100000ULL;
                g_AvdProfileT8152Runtime.IovaBase = ho.DmaBase + 0x100000ULL;
                g_AvdProfileT8152Runtime.IovaSize =
                    (avail < AVD_IOVA_SIZE) ? (avail & ~(uint64_t)(AVD_DART_PAGE_SIZE - 1u))
                                            : AVD_IOVA_SIZE;
            }
            Dev->TlbiHvcCall = ho.TlbiHvcCall;
            return &g_AvdProfileT8152Runtime;
        }
        return NULL;
    }

    /*
     * On T6031/T8142, Aura EL2 maps the live unfiltered ADT at
     * APPLE_ADT_AURA_EL2_PA with Stage-2 Normal WB. Map with MmCached
     * (never MmNonCached, which is Device-nGnRnE and faults on unaligned accesses).
     */
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;
    const uint8_t *adt = (const uint8_t *)MmMapIoSpace(pa, APPLE_ADT_PROBE_BYTES, MmCached);
    if (!adt)
        return NULL;

    uint32_t chipId = AppleAdtDetectChipId(adt, APPLE_ADT_PROBE_BYTES);
    MmUnmapIoSpace((PVOID)adt, APPLE_ADT_PROBE_BYTES);

    if (chipId == 0x6030u)
        return &g_AvdProfileT6030;
    if (chipId == 0x6031u || chipId == 0x6034u)
        return &g_AvdProfileT6031;
    if (chipId == 0x8142u)
        return &g_AvdProfileT8142;
    return NULL;
}

/* --------------------------------------------------------- PMGR control */

static NTSTATUS
AvdPmgrEnableOne(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint32_t Off, _In_ BOOLEAN AllowResetFallback)
{
    uint32_t old = AvdRead32(Dev->Pmgr, Off);
    uint32_t req = apple_pmgr_set_mode_value(old, APPLE_PMGR_PS_ACTIVE);
    req &= ~(APPLE_PMGR_DEV_DISABLE | AVD_PMGR_PS_RESET | AVD_PMGR_BUSY);

    AvdWrite32(Dev->Pmgr, Off, req);

    for (uint32_t i = 0; i < APPLE_PMGR_POLL_TIMEOUT; ++i) {
        uint32_t cur = AvdRead32(Dev->Pmgr, Off);
        if (apple_pmgr_mode_reached(cur, APPLE_PMGR_PS_ACTIVE) &&
            (cur & AVD_PMGR_BUSY) == 0u) {
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(1);
    }

    if (!AllowResetFallback)
        return STATUS_IO_TIMEOUT;

    /* Fallback: clear BUSY latch via PS reset while off, then re-enable. */
    uint32_t cur = AvdRead32(Dev->Pmgr, Off);
    if ((cur & AVD_PMGR_BUSY) != 0u) {
        uint32_t off = (req & ~APPLE_PMGR_PS_TARGET_MASK) | APPLE_PMGR_PS_PWRGATE;
        AvdWrite32(Dev->Pmgr, Off, off);
        for (uint32_t i = 0; i < 2000u; ++i) {
            cur = AvdRead32(Dev->Pmgr, Off);
            if (apple_pmgr_ps_actual(cur) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
        AvdWrite32(Dev->Pmgr, Off, off | AVD_PMGR_PS_RESET);
        for (uint32_t i = 0; i < 2000u; ++i) {
            cur = AvdRead32(Dev->Pmgr, Off);
            if ((cur & AVD_PMGR_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
        AvdWrite32(Dev->Pmgr, Off, off);
        KeStallExecutionProcessor(10);
        AvdWrite32(Dev->Pmgr, Off, req);
        for (uint32_t i = 0; i < APPLE_PMGR_POLL_TIMEOUT; ++i) {
            cur = AvdRead32(Dev->Pmgr, Off);
            if (apple_pmgr_mode_reached(cur, APPLE_PMGR_PS_ACTIVE) &&
                (cur & AVD_PMGR_BUSY) == 0u) {
                return STATUS_SUCCESS;
            }
            KeStallExecutionProcessor(1);
        }
    }

    return STATUS_IO_TIMEOUT;
}

static NTSTATUS
AvdPmgr2PsdSetState(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint32_t TargetState, _In_ uint32_t TimeoutMs)
{
    uint32_t base = Dev->Profile->PsdOffset;
    if ((AvdRead32(Dev->Pmgr, base + 0x80u) & 0x7u) == TargetState)
        return STATUS_SUCCESS;

    AvdWrite32(Dev->Pmgr, base + 0x90u, TargetState);
    for (uint32_t ms = 0; ms < TimeoutMs; ++ms) {
        if ((AvdRead32(Dev->Pmgr, base + 0xBCu) & 1u) != 0u &&
            (AvdRead32(Dev->Pmgr, base + 0x80u) & 0x7u) == TargetState) {
            return STATUS_SUCCESS;
        }
        if (ms < 5u)
            KeStallExecutionProcessor(200);
        else
            AvdDelayMs(1u);
    }
    return STATUS_DEVICE_POWER_FAILURE;
}

static NTSTATUS
AvdPmgrPowerOn(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->Profile->UsePmgr2Psd) {
        /*
         * T8152 PMGR2 PSD #50 (avd): state 0 is active/full-perf (used by
         * Linux t8152-psd); fall back to state 2 if PMP expects state 2.
         * State 6 is OFF.
         */
        uint32_t cur = AvdRead32(Dev->Pmgr, Dev->Profile->PsdOffset + 0x80u) & 0x7u;
        if (cur == 0u || cur == 2u)
            return STATUS_SUCCESS;
        NTSTATUS st = AvdPmgr2PsdSetState(Dev, 0u, 500u);
        if (!NT_SUCCESS(st))
            st = AvdPmgr2PsdSetState(Dev, 2u, 500u);
        if (NT_SUCCESS(st))
            KeStallExecutionProcessor(100);
        return st;
    }

    for (uint32_t i = 0; i < Dev->Profile->FabricParentCount; ++i) {
        NTSTATUS st = AvdPmgrEnableOne(Dev, Dev->Profile->FabricParentOff[i], FALSE);
        if (!NT_SUCCESS(st))
            return st;
    }
    return AvdPmgrEnableOne(Dev, Dev->Profile->AvdSysOff, TRUE);
}

static void
AvdPmgrPowerOffLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (!Dev->Pmgr || !Dev->Profile)
        return;

    if (Dev->Profile->UsePmgr2Psd) {
        /* Respect AVD_QUIRK_NO_RECOVERY_RESET: do not power-cycle PSD #50. */
        return;
    }

    /* Power-gate ONLY AVD_SYS; never touch shared FabricParentOff[] domains. */
    uint32_t sysOff = Dev->Profile->AvdSysOff;
    uint32_t reg = AvdRead32(Dev->Pmgr, sysOff);
    reg &= ~(APPLE_PMGR_WAS_CLKGATED | APPLE_PMGR_WAS_PWRGATED | AVD_PMGR_BUSY);

    AvdWrite32(Dev->Pmgr, sysOff, reg | APPLE_PMGR_DEV_DISABLE);
    for (uint32_t i = 0; i < APPLE_PMGR_POLL_TIMEOUT; ++i) {
        if ((AvdRead32(Dev->Pmgr, sysOff) & AVD_PMGR_BUSY) == 0u)
            break;
        KeStallExecutionProcessor(1);
    }

    uint32_t off = (reg & ~(APPLE_PMGR_PS_TARGET_MASK | APPLE_PMGR_DEV_DISABLE | AVD_PMGR_PS_RESET)) |
                   APPLE_PMGR_PS_PWRGATE;
    AvdWrite32(Dev->Pmgr, sysOff, off);
    for (uint32_t i = 0; i < 2000u; ++i) {
        if (apple_pmgr_ps_actual(AvdRead32(Dev->Pmgr, sysOff)) == 0u)
            break;
        KeStallExecutionProcessor(1);
    }
    KeStallExecutionProcessor(100);
}

/* --------------------------------------------------------- IOVA allocator */

static void
AvdIovaInit(_Inout_ AVD_DEVICE_STATE *Dev)
{
    Dev->FreeSpans[0].Base = Dev->Profile->IovaBase;
    Dev->FreeSpans[0].Size = Dev->Profile->IovaSize;
    Dev->FreeSpanCount = 1u;
}

/* Caller holds DartLock. */
static NTSTATUS
AvdIovaAllocLocked(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint64_t Size, _Out_ uint64_t *OutIova)
{
    *OutIova = 0;
    if (Size == 0 || (Size & (AVD_DART_PAGE_SIZE - 1u)) != 0)
        return STATUS_INVALID_PARAMETER;

    for (uint32_t i = 0; i < Dev->FreeSpanCount; ++i) {
        if (Dev->FreeSpans[i].Size >= Size) {
            uint64_t addr = Dev->FreeSpans[i].Base;
            if (Dev->FreeSpans[i].Size == Size) {
                for (uint32_t j = i; j + 1u < Dev->FreeSpanCount; ++j)
                    Dev->FreeSpans[j] = Dev->FreeSpans[j + 1u];
                Dev->FreeSpanCount--;
            } else {
                Dev->FreeSpans[i].Base += Size;
                Dev->FreeSpans[i].Size -= Size;
            }
            *OutIova = addr;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}

/* Caller holds DartLock. */
static void
AvdIovaFreeLocked(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint64_t Iova, _In_ uint64_t Size)
{
    if (Size == 0 || Iova < Dev->Profile->IovaBase)
        return;

    uint32_t pos = 0;
    while (pos < Dev->FreeSpanCount && Dev->FreeSpans[pos].Base < Iova)
        pos++;

    BOOLEAN mergePrev = (pos > 0 &&
                         Dev->FreeSpans[pos - 1u].Base + Dev->FreeSpans[pos - 1u].Size == Iova);
    BOOLEAN mergeNext = (pos < Dev->FreeSpanCount &&
                         Iova + Size == Dev->FreeSpans[pos].Base);

    if (mergePrev && mergeNext) {
        Dev->FreeSpans[pos - 1u].Size += Size + Dev->FreeSpans[pos].Size;
        for (uint32_t j = pos; j + 1u < Dev->FreeSpanCount; ++j)
            Dev->FreeSpans[j] = Dev->FreeSpans[j + 1u];
        Dev->FreeSpanCount--;
    } else if (mergePrev) {
        Dev->FreeSpans[pos - 1u].Size += Size;
    } else if (mergeNext) {
        Dev->FreeSpans[pos].Base = Iova;
        Dev->FreeSpans[pos].Size += Size;
    } else if (Dev->FreeSpanCount < AVD_MAX_IOVA_SPANS) {
        for (uint32_t j = Dev->FreeSpanCount; j > pos; --j)
            Dev->FreeSpans[j] = Dev->FreeSpans[j - 1u];
        Dev->FreeSpans[pos].Base = Iova;
        Dev->FreeSpans[pos].Size = Size;
        Dev->FreeSpanCount++;
    }
}

/* --------------------------------------------------------- T8110/T8142 DART */

static __forceinline uint64_t
AvdDartTableDesc(_In_ uint64_t Phys)
{
    return ((Phys >> AVD_DART2_PADDR_SHIFT) & AVD_DART2_PADDR_MASK) | 1ULL;
}

static void
AvdDartFlushTlbLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (!Dev->Powered || !Dev->Dart)
        return;

    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

    if (Dev->DartVersion >= 0x0300u) {
        /* Gen3 DART (T8152): +0x80 is translation query, not TLBI; use EL2 TLBI HVC for SIDs 0..2. */
        AvdInvokeGen3TlbiHvc(Dev, 0xFFFFu);
        return;
    }

    uint32_t v2Flag = (Dev->DartVersion >= 0x0202u) ? AVD_DART_TLB_CMD_V2 : 0u;
    for (uint32_t sid = 0; sid < AVD_DART_SID_COUNT_USED; ++sid) {
        for (uint32_t t = 0; t < 2000u; ++t) {
            if ((AvdRead32(Dev->Dart, AVD_DART_TLB_CMD) & AVD_DART_TLB_CMD_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
        AvdWrite32(Dev->Dart, AVD_DART_TLB_CMD, AVD_DART_TLB_CMD_FLUSH_SID | v2Flag | sid);
        for (uint32_t t = 0; t < 2000u; ++t) {
            if ((AvdRead32(Dev->Dart, AVD_DART_TLB_CMD) & AVD_DART_TLB_CMD_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
    }
}

static void
AvdDartCaptureFault(_Inout_ AVD_DEVICE_STATE *Dev, _Out_ uint32_t *OutErr, _Out_ uint64_t *OutAddr)
{
    *OutErr = 0;
    *OutAddr = 0;
    if (!Dev->Dart || !Dev->Powered)
        return;

    uint32_t err = AvdRead32(Dev->Dart, AVD_DART_ERROR);
    if ((err & AVD_DART_ERROR_FLAG) != 0u) {
        uint64_t lo = AvdRead32(Dev->Dart, AVD_DART_ERROR_ADDR_LO);
        uint64_t hi = AvdRead32(Dev->Dart, AVD_DART_ERROR_ADDR_HI);
        *OutErr = err;
        *OutAddr = lo | (hi << 32);
        AvdWrite32(Dev->Dart, AVD_DART_ERROR, err);
        Dev->LastDartError = *OutErr;
        Dev->LastDartFaultAddr = *OutAddr;
        return;
    }

    if (Dev->DartVersion >= 0x0202u) {
        uint32_t pending = AvdRead32(Dev->Dart, AVD_DART_V2_EXCEPTION0);
        if (pending != 0u) {
            uint32_t maxSid = (Dev->DartVersion >= 0x0300u) ? 16u : 32u;
            for (uint32_t sid = 0; sid < maxSid; ++sid) {
                if ((pending & (1u << sid)) == 0u)
                    continue;
                uint32_t st = 0u;
                uint32_t stOff = 0u;
                uint64_t lo = 0ULL;
                uint64_t hi = 0ULL;
                if (Dev->DartVersion >= 0x0300u) {
                    static const uint32_t kStrides[3] = { 0x40u, 0x100u, 0x400u };
                    uint32_t v2Off = AVD_DART_V2_ERR_SID_STATUS(sid);
                    uint32_t v2St = AvdRead32(Dev->Dart, v2Off);
                    if (v2St != 0u) {
                        st = v2St;
                        stOff = v2Off;
                        lo = AvdRead32(Dev->Dart, AVD_DART_V2_ERR_ADDR_LO(sid));
                        hi = AvdRead32(Dev->Dart, AVD_DART_V2_ERR_ADDR_HI(sid));
                    } else {
                        for (uint32_t k = 0; k < 3u; ++k) {
                            uint32_t base = 0x8000u + kStrides[k] * sid;
                            if (base + 0x10u > Dev->Profile->DartSize)
                                continue;
                            uint32_t g3St = AvdRead32(Dev->Dart, base);
                            if (g3St != 0u) {
                                st = g3St;
                                stOff = base;
                                lo = AvdRead32(Dev->Dart, base + 0x08u);
                                hi = AvdRead32(Dev->Dart, base + 0x0cu);
                                break;
                            }
                        }
                    }
                    if (st == 0u)
                        continue;
                } else {
                    stOff = AVD_DART_V2_ERR_SID_STATUS(sid);
                    st = AvdRead32(Dev->Dart, stOff);
                    lo = AvdRead32(Dev->Dart, AVD_DART_V2_ERR_ADDR_LO(sid));
                    hi = AvdRead32(Dev->Dart, AVD_DART_V2_ERR_ADDR_HI(sid));
                }
                *OutErr = (st & 0x00ffffffu) | (sid << 24) | 0x80000000u;
                *OutAddr = lo | (hi << 32);
                AvdWrite32(Dev->Dart, stOff, st);
                Dev->LastDartError = *OutErr;
                Dev->LastDartFaultAddr = *OutAddr;
                return;
            }
            *OutErr = (pending & 0x00ffffffu) | 0x80000000u;
            *OutAddr = AvdRead32(Dev->Dart, 0x4060u);
            AvdWrite32(Dev->Dart, AVD_DART_V2_EXCEPTION0, pending);
            Dev->LastDartError = *OutErr;
            Dev->LastDartFaultAddr = *OutAddr;
        }
    }
}

static NTSTATUS
AvdDartAllocTableLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                        _In_ uint32_t Level,
                        _In_ uint32_t Key,
                        _Out_ volatile uint64_t **OutTable,
                        _Out_ uint64_t *OutPhys)
{
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = AVD_DART_PAGE_SIZE;

    PVOID mem = MmAllocateContiguousMemorySpecifyCache(
        AVD_DART_PAGE_SIZE, low, high, boundary, MmNonCached);
    if (!mem)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(mem, AVD_DART_PAGE_SIZE);
    PHYSICAL_ADDRESS phys = MmGetPhysicalAddress(mem);

    AVD_PT_NODE *node = (AVD_PT_NODE *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(AVD_PT_NODE), AVD_POOL_TAG);
    if (!node) {
        MmFreeContiguousMemorySpecifyCache(mem, AVD_DART_PAGE_SIZE, MmNonCached);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    node->Level = Level;
    node->Key = Key;
    node->Table = (volatile uint64_t *)mem;
    node->Phys = (uint64_t)phys.QuadPart;
    node->Next = Dev->PtNodes;
    Dev->PtNodes = node;

    *OutTable = node->Table;
    *OutPhys = node->Phys;
    return STATUS_SUCCESS;
}

static volatile uint64_t *
AvdDartFindNodeLocked(_In_ AVD_DEVICE_STATE *Dev, _In_ uint32_t Level, _In_ uint32_t Key)
{
    for (AVD_PT_NODE *n = Dev->PtNodes; n != NULL; n = n->Next) {
        if (n->Level == Level && n->Key == Key)
            return n->Table;
    }
    return NULL;
}

static NTSTATUS
AvdDartGetLeafTableLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                          _In_ uint64_t Iova,
                          _In_ BOOLEAN Create,
                          _Out_ volatile uint64_t **OutL2)
{
    *OutL2 = NULL;
    uint32_t l0Idx = (uint32_t)((Iova >> 36) & 0x7ffu);
    uint32_t l1Idx = (uint32_t)((Iova >> 25) & 0x7ffu);
    volatile uint64_t *l1Table = Dev->DartRoot;

    if (Dev->DartFourLevel) {
        l1Table = AvdDartFindNodeLocked(Dev, 1u, l0Idx);
        if (!l1Table) {
            if (!Create)
                return STATUS_NOT_FOUND;
            uint64_t l1Phys = 0;
            NTSTATUS st = AvdDartAllocTableLocked(Dev, 1u, l0Idx, &l1Table, &l1Phys);
            if (!NT_SUCCESS(st))
                return st;
            KeMemoryBarrier();
            Dev->DartRoot[l0Idx] = AvdDartTableDesc(l1Phys);
            KeMemoryBarrier();
        }
    } else if (l0Idx != 0u) {
        return STATUS_INVALID_ADDRESS;
    }

    uint32_t l2Key = (l0Idx << 11) | l1Idx;
    volatile uint64_t *l2Table = AvdDartFindNodeLocked(Dev, 2u, l2Key);
    if (!l2Table) {
        if (!Create)
            return STATUS_NOT_FOUND;
        uint64_t l2Phys = 0;
        NTSTATUS st = AvdDartAllocTableLocked(Dev, 2u, l2Key, &l2Table, &l2Phys);
        if (!NT_SUCCESS(st))
            return st;
        KeMemoryBarrier();
        l1Table[l1Idx] = AvdDartTableDesc(l2Phys);
        KeMemoryBarrier();
    }

    *OutL2 = l2Table;
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdDartMapPagesLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                      _In_ uint64_t Iova,
                      _In_ const uint64_t *PhysPages16k,
                      _In_ uint32_t PageCount)
{
    for (uint32_t i = 0; i < PageCount; ++i) {
        uint64_t curIova = Iova + ((uint64_t)i << AVD_DART_PAGE_SHIFT);
        volatile uint64_t *l2 = NULL;
        NTSTATUS st = AvdDartGetLeafTableLocked(Dev, curIova, TRUE, &l2);
        if (!NT_SUCCESS(st)) {
            for (uint32_t j = 0; j < i; ++j) {
                uint64_t undoIova = Iova + ((uint64_t)j << AVD_DART_PAGE_SHIFT);
                volatile uint64_t *ul2 = NULL;
                if (NT_SUCCESS(AvdDartGetLeafTableLocked(Dev, undoIova, FALSE, &ul2)))
                    ul2[(undoIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu] = 0ULL;
            }
            AvdDartFlushTlbLocked(Dev);
            return st;
        }
        uint64_t pte = 0;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, PhysPages16k[i], 0ULL, &pte) != NTASI_DART_OK) {
            for (uint32_t j = 0; j < i; ++j) {
                uint64_t undoIova = Iova + ((uint64_t)j << AVD_DART_PAGE_SHIFT);
                volatile uint64_t *ul2 = NULL;
                if (NT_SUCCESS(AvdDartGetLeafTableLocked(Dev, undoIova, FALSE, &ul2)))
                    ul2[(undoIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu] = 0ULL;
            }
            AvdDartFlushTlbLocked(Dev);
            return STATUS_INVALID_ADDRESS;
        }
        l2[(curIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu] = pte;
    }

    AvdDartFlushTlbLocked(Dev);
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdDartMapContigLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                       _In_ uint64_t Iova,
                       _In_ uint64_t PhysBase,
                       _In_ uint64_t Size)
{
    uint32_t pageCount = (uint32_t)(Size >> AVD_DART_PAGE_SHIFT);
    for (uint32_t i = 0; i < pageCount; ++i) {
        uint64_t curIova = Iova + ((uint64_t)i << AVD_DART_PAGE_SHIFT);
        uint64_t curPhys = PhysBase + ((uint64_t)i << AVD_DART_PAGE_SHIFT);
        volatile uint64_t *l2 = NULL;
        NTSTATUS st = AvdDartGetLeafTableLocked(Dev, curIova, TRUE, &l2);
        if (!NT_SUCCESS(st)) {
            for (uint32_t j = 0; j < i; ++j) {
                uint64_t undoIova = Iova + ((uint64_t)j << AVD_DART_PAGE_SHIFT);
                volatile uint64_t *ul2 = NULL;
                if (NT_SUCCESS(AvdDartGetLeafTableLocked(Dev, undoIova, FALSE, &ul2)))
                    ul2[(undoIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu] = 0ULL;
            }
            AvdDartFlushTlbLocked(Dev);
            return st;
        }
        uint64_t pte = 0;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, curPhys, 0ULL, &pte) != NTASI_DART_OK) {
            for (uint32_t j = 0; j < i; ++j) {
                uint64_t undoIova = Iova + ((uint64_t)j << AVD_DART_PAGE_SHIFT);
                volatile uint64_t *ul2 = NULL;
                if (NT_SUCCESS(AvdDartGetLeafTableLocked(Dev, undoIova, FALSE, &ul2)))
                    ul2[(undoIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu] = 0ULL;
            }
            AvdDartFlushTlbLocked(Dev);
            return STATUS_INVALID_ADDRESS;
        }
        l2[(curIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu] = pte;
    }

    AvdDartFlushTlbLocked(Dev);
    return STATUS_SUCCESS;
}

static void
AvdDartUnmapLocked(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint64_t Iova, _In_ uint64_t Size)
{
    if (!Dev->DartRoot || Size == 0)
        return;

    uint32_t pageCount = (uint32_t)(Size >> AVD_DART_PAGE_SHIFT);
    for (uint32_t i = 0; i < pageCount; ++i) {
        uint64_t curIova = Iova + ((uint64_t)i << AVD_DART_PAGE_SHIFT);
        volatile uint64_t *l2 = NULL;
        if (NT_SUCCESS(AvdDartGetLeafTableLocked(Dev, curIova, FALSE, &l2)))
            l2[(curIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu] = 0ULL;
    }
    AvdDartFlushTlbLocked(Dev);
}

static void
AvdDartProgramTableLocked(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint64_t RootPhys)
{
    uint32_t ttbr = (uint32_t)((RootPhys >> AVD_DART_PAGE_SHIFT) << 2) |
                    AVD_DART_TTBR_VALID;
    uint32_t tcr = AVD_DART_TCR_TRANSLATE |
                   (Dev->DartFourLevel ? AVD_DART_TCR_FOUR_LEVEL : 0u);

    for (uint32_t sid = 0; sid < AVD_DART_SID_COUNT_USED; ++sid) {
        AvdWrite32(Dev->Dart, AVD_DART_TTBR_BASE + sid * 4u, ttbr);
        AvdWrite32(Dev->Dart, AVD_DART_TCR_BASE + sid * 4u, tcr);
    }
    KeMemoryBarrier();
    AvdWrite32(Dev->Dart, AVD_DART_STREAM_ENABLE, 0x7u);
    AvdDartFlushTlbLocked(Dev);
}

static void
AvdDartProgramStreamsLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    /* Disable SIDs 0..2 first on initial setup, then attach active root table. */
    AvdWrite32(Dev->Dart, AVD_DART_STREAM_DISABLE, 0x7u);
    KeMemoryBarrier();
    Dev->DartParked = FALSE;
    AvdDartProgramTableLocked(Dev, Dev->DartRootPhys);
}

static void
AvdDartParkLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (!Dev->Dart || !Dev->DartEmptyRootPhys || !Dev->Powered)
        return;
    /*
     * Switch SIDs 0..2 to the empty fault-only root table without disabling
     * the streams or toggling PMGR reset, so any in-flight AVD DMA drains
     * into clean DART faults instead of hanging the SoC fabric.
     */
    AvdDartProgramTableLocked(Dev, Dev->DartEmptyRootPhys);
    Dev->DartParked = TRUE;
}

static NTSTATUS
AvdDartInit(_Inout_ AVD_DEVICE_STATE *Dev)
{
    uint32_t p1 = AvdRead32(Dev->Dart, AVD_DART_PARAMS1);
    uint32_t p3 = AvdRead32(Dev->Dart, AVD_DART_PARAMS3);
    uint32_t p4 = AvdRead32(Dev->Dart, AVD_DART_PARAMS4);

    uint32_t pageShift = (p1 >> 24) & 0xfu;
    uint32_t paWidth = (p3 >> 24) & 0x3fu;
    uint32_t vaWidth = (p3 >> 16) & 0x3fu;
    uint32_t version = p3 & 0xffffu;
    uint32_t numSids = p4 & 0x1ffu;

    if (pageShift != AVD_DART_PAGE_SHIFT || paWidth < 36u || paWidth > 42u ||
        vaWidth < 32u || vaWidth > 42u || numSids < AVD_DART_SID_COUNT_USED) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Dev->DartPageSize = 1u << pageShift;
    Dev->DartPaWidth = paWidth;
    Dev->DartVaWidth = vaWidth;
    Dev->DartVersion = version;
    Dev->DartNumSids = numSids;
    Dev->DartFourLevel = (vaWidth > 36u) ? TRUE : FALSE;
    Dev->DartPaLimit = 1ULL << paWidth;

    /* Allocate 16 KiB root table. */
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = AVD_DART_PAGE_SIZE;

    PVOID rootMem = MmAllocateContiguousMemorySpecifyCache(
        AVD_DART_PAGE_SIZE, low, high, boundary, MmNonCached);
    if (!rootMem)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(rootMem, AVD_DART_PAGE_SIZE);
    PHYSICAL_ADDRESS rootPhys = MmGetPhysicalAddress(rootMem);
    Dev->DartRoot = (volatile uint64_t *)rootMem;
    Dev->DartRootPhys = (uint64_t)rootPhys.QuadPart;

    /* Allocate a zeroed fault-only root table for safe DMA parking on timeout. */
    PVOID emptyMem = MmAllocateContiguousMemorySpecifyCache(
        AVD_DART_PAGE_SIZE, low, high, boundary, MmNonCached);
    if (!emptyMem) {
        MmFreeContiguousMemorySpecifyCache(rootMem, AVD_DART_PAGE_SIZE, MmNonCached);
        Dev->DartRoot = NULL;
        Dev->DartRootPhys = 0;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(emptyMem, AVD_DART_PAGE_SIZE);
    PHYSICAL_ADDRESS emptyPhys = MmGetPhysicalAddress(emptyMem);
    Dev->DartEmptyRoot = (volatile uint64_t *)emptyMem;
    Dev->DartEmptyRootPhys = (uint64_t)emptyPhys.QuadPart;
    Dev->DartParked = FALSE;

    AvdIovaInit(Dev);
    AvdDartProgramStreamsLocked(Dev);
    return STATUS_SUCCESS;
}

static void
AvdDartTeardown(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->Dart && Dev->Powered) {
        AvdWrite32(Dev->Dart, AVD_DART_STREAM_DISABLE, 0x7u);
        for (uint32_t sid = 0; sid < AVD_DART_SID_COUNT_USED; ++sid) {
            AvdWrite32(Dev->Dart, AVD_DART_TCR_BASE + sid * 4u, 0u);
            AvdWrite32(Dev->Dart, AVD_DART_TTBR_BASE + sid * 4u, 0u);
        }
        AvdDartFlushTlbLocked(Dev);
    }

    AVD_PT_NODE *n = Dev->PtNodes;
    while (n) {
        AVD_PT_NODE *next = n->Next;
        if (n->Table) {
            MmFreeContiguousMemorySpecifyCache((PVOID)(ULONG_PTR)n->Table,
                                                AVD_DART_PAGE_SIZE, MmNonCached);
        }
        ExFreePoolWithTag(n, AVD_POOL_TAG);
        n = next;
    }
    Dev->PtNodes = NULL;

    if (Dev->DartEmptyRoot) {
        MmFreeContiguousMemorySpecifyCache((PVOID)(ULONG_PTR)Dev->DartEmptyRoot,
                                            AVD_DART_PAGE_SIZE, MmNonCached);
        Dev->DartEmptyRoot = NULL;
        Dev->DartEmptyRootPhys = 0;
    }

    if (Dev->DartRoot) {
        MmFreeContiguousMemorySpecifyCache((PVOID)(ULONG_PTR)Dev->DartRoot,
                                            AVD_DART_PAGE_SIZE, MmNonCached);
        Dev->DartRoot = NULL;
        Dev->DartRootPhys = 0;
    }
}

/* --------------------------------------------------------- Internal 12 MiB FIFO */

static NTSTATUS
AvdAllocInstFifo(_Inout_ AVD_DEVICE_STATE *Dev)
{
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = AVD_INST_FIFO_CHUNK_BYTES; /* guarantees 64 KiB (and 16 KiB) alignment */

    uint64_t iova = 0;
    NTSTATUS st = AvdIovaAllocLocked(Dev, AVD_INST_FIFO_BYTES, &iova);
    if (!NT_SUCCESS(st))
        return st;

    for (uint32_t c = 0; c < AVD_INST_FIFO_NUM_CHUNKS; ++c) {
        PVOID chunk = MmAllocateContiguousMemorySpecifyCache(
            AVD_INST_FIFO_CHUNK_BYTES, low, high, boundary, MmCached);
        if (!chunk) {
            for (uint32_t k = 0; k < c; ++k) {
                MmFreeContiguousMemorySpecifyCache(
                    Dev->InstFifoChunks[k], AVD_INST_FIFO_CHUNK_BYTES, MmCached);
                Dev->InstFifoChunks[k] = NULL;
            }
            if (c > 0)
                AvdDartUnmapLocked(Dev, iova, (uint64_t)c * AVD_INST_FIFO_CHUNK_BYTES);
            AvdIovaFreeLocked(Dev, iova, AVD_INST_FIFO_BYTES);
            Dev->InstFifoChunkCount = 0;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(chunk, AVD_INST_FIFO_CHUNK_BYTES);
        PHYSICAL_ADDRESS phys = MmGetPhysicalAddress(chunk);
        st = AvdDartMapContigLocked(
            Dev, iova + (uint64_t)c * AVD_INST_FIFO_CHUNK_BYTES,
            (uint64_t)phys.QuadPart, AVD_INST_FIFO_CHUNK_BYTES);
        if (!NT_SUCCESS(st)) {
            MmFreeContiguousMemorySpecifyCache(chunk, AVD_INST_FIFO_CHUNK_BYTES, MmCached);
            for (uint32_t k = 0; k < c; ++k) {
                MmFreeContiguousMemorySpecifyCache(
                    Dev->InstFifoChunks[k], AVD_INST_FIFO_CHUNK_BYTES, MmCached);
                Dev->InstFifoChunks[k] = NULL;
            }
            if (c > 0)
                AvdDartUnmapLocked(Dev, iova, (uint64_t)c * AVD_INST_FIFO_CHUNK_BYTES);
            AvdIovaFreeLocked(Dev, iova, AVD_INST_FIFO_BYTES);
            Dev->InstFifoChunkCount = 0;
            return st;
        }
        Dev->InstFifoChunks[c] = chunk;
    }

    Dev->InstFifoChunkCount = AVD_INST_FIFO_NUM_CHUNKS;
    Dev->InstFifoIova = iova;
    return STATUS_SUCCESS;
}

static void
AvdFreeInstFifo(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->InstFifoIova != 0) {
        AvdDartUnmapLocked(Dev, Dev->InstFifoIova, AVD_INST_FIFO_BYTES);
        AvdIovaFreeLocked(Dev, Dev->InstFifoIova, AVD_INST_FIFO_BYTES);
        Dev->InstFifoIova = 0;
    }
    for (uint32_t c = 0; c < Dev->InstFifoChunkCount; ++c) {
        if (Dev->InstFifoChunks[c]) {
            MmFreeContiguousMemorySpecifyCache(
                Dev->InstFifoChunks[c], AVD_INST_FIFO_CHUNK_BYTES, MmCached);
            Dev->InstFifoChunks[c] = NULL;
        }
    }
    Dev->InstFifoChunkCount = 0;
}

/* --------------------------------------------------------- CM3 Firmware Boot */

static void
AvdFirmwareShutdownLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->Profile && Dev->Profile->UseDirectHost) {
        if (Dev->Ctrl) {
            for (uint32_t off = AVD_KOPSIA_VP_STATUS_BASE; off <= AVD_KOPSIA_PP_STATUS; off += 4u)
                AvdWrite32(Dev->Ctrl, off, AVD_KOPSIA_STATUS_ALL);
        }
        return;
    }
    if (!Dev->Mbox)
        return;
    AvdWrite32(Dev->Mbox, AVD_REG_RUN_CTRL, AVD_RUN_CTRL_STOP);
    AvdWrite32(Dev->Mbox, AVD_REG_FLAG0_CLR, 1u);
    AvdWrite32(Dev->Mbox, AVD_REG_MBOX_IRQ_ENABLE, 0u);
}

/* --------------------------------------------------------- T8152 Direct Host (Kopsia) */

static void
AvdFreeTunableBlob(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->TunableInit) {
        ExFreePoolWithTag(Dev->TunableInit, AVD_POOL_TAG);
        Dev->TunableInit = NULL;
    }
    if (Dev->TunableRmw) {
        ExFreePoolWithTag(Dev->TunableRmw, AVD_POOL_TAG);
        Dev->TunableRmw = NULL;
    }
    Dev->TunableInitCount = 0u;
    Dev->TunableRmwCount = 0u;
    Dev->TunableLoaded = FALSE;
}

static PUCHAR
AvdKopsiaRegionBase(_In_ const AVD_DEVICE_STATE *Dev,
                    _In_ uint32_t Region,
                    _Out_ uint32_t *OutSize)
{
    *OutSize = 0u;
    if (!Dev->Profile)
        return NULL;
    switch (Region) {
    case APPLE_AVD_REGION_CTRL:
        *OutSize = Dev->Profile->CtrlSize;
        return Dev->Ctrl;
    case APPLE_AVD_REGION_WRAPCTRL:
        *OutSize = Dev->Profile->WrapCtrlSize;
        return Dev->WrapCtrl;
    case APPLE_AVD_REGION_PIODMA:
        *OutSize = Dev->Profile->PioDmaSize;
        return Dev->PioDma;
    default:
        return NULL;
    }
}

static NTSTATUS
AvdLoadTunableBlob(_Inout_ AVD_DEVICE_STATE *Dev, _In_ PCWSTR NtPath)
{
    AvdFreeTunableBlob(Dev);

    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hFile = NULL;
    FILE_STANDARD_INFORMATION fsi;

    RtlInitUnicodeString(&path, NtPath);
    InitializeObjectAttributes(&oa, &path,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL, NULL);

    NTSTATUS st = ZwCreateFile(&hFile,
                               FILE_READ_DATA | SYNCHRONIZE,
                               &oa,
                               &iosb,
                               NULL,
                               FILE_ATTRIBUTE_NORMAL,
                               FILE_SHARE_READ,
                               FILE_OPEN,
                               FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                               NULL,
                               0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(&fsi, sizeof(fsi));
    st = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (!NT_SUCCESS(st) ||
        fsi.EndOfFile.QuadPart < (LONGLONG)sizeof(APPLE_AVD_TUNABLE_HDR) ||
        (ULONGLONG)fsi.EndOfFile.QuadPart > APPLE_AVD_TUNABLE_MAX_BYTES) {
        ZwClose(hFile);
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    SIZE_T size = (SIZE_T)fsi.EndOfFile.QuadPart;
    uint8_t *raw = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, size, AVD_POOL_TAG);
    if (!raw) {
        ZwClose(hFile);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    LARGE_INTEGER offset;
    offset.QuadPart = 0LL;
    st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb, raw, (ULONG)size, &offset, NULL);
    ZwClose(hFile);
    if (!NT_SUCCESS(st) || iosb.Information != size) {
        ExFreePoolWithTag(raw, AVD_POOL_TAG);
        return NT_SUCCESS(st) ? STATUS_END_OF_FILE : st;
    }

    APPLE_AVD_TUNABLE_HDR hdr;
    RtlCopyMemory(&hdr, raw, sizeof(hdr));
    if (hdr.Magic != APPLE_AVD_TUNABLE_MAGIC ||
        hdr.Version != APPLE_AVD_TUNABLE_VERSION ||
        hdr.SocId != Dev->Profile->SocId ||
        hdr.InitCount > APPLE_AVD_TUNABLE_MAX_INIT ||
        hdr.RmwCount > APPLE_AVD_TUNABLE_MAX_RMW) {
        ExFreePoolWithTag(raw, AVD_POOL_TAG);
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    SIZE_T initBytes = (SIZE_T)hdr.InitCount * sizeof(APPLE_AVD_INIT_ENTRY);
    SIZE_T rmwBytes = (SIZE_T)hdr.RmwCount * sizeof(APPLE_AVD_RMW_ENTRY);
    SIZE_T expectedSize = sizeof(hdr) + initBytes + rmwBytes;
    if (size != expectedSize) {
        ExFreePoolWithTag(raw, AVD_POOL_TAG);
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    uint32_t calcCrc = AppleAvdCrc32(raw + sizeof(hdr), (uint32_t)(initBytes + rmwBytes));
    if (calcCrc != hdr.PayloadCrc32) {
        ExFreePoolWithTag(raw, AVD_POOL_TAG);
        return STATUS_CRC_ERROR;
    }

    const APPLE_AVD_INIT_ENTRY *inits = (const APPLE_AVD_INIT_ENTRY *)(raw + sizeof(hdr));
    const APPLE_AVD_RMW_ENTRY *rmws = (const APPLE_AVD_RMW_ENTRY *)(raw + sizeof(hdr) + initBytes);

    /* Bounds-check every register offset before committing the table. */
    for (uint32_t i = 0; i < hdr.InitCount; ++i) {
        uint32_t rSize = 0u;
        if (!AvdKopsiaRegionBase(Dev, inits[i].Region, &rSize) ||
            (inits[i].Offset & 3u) != 0u ||
            inits[i].Offset + 4u > rSize) {
            ExFreePoolWithTag(raw, AVD_POOL_TAG);
            return STATUS_INVALID_IMAGE_FORMAT;
        }
    }
    for (uint32_t i = 0; i < hdr.RmwCount; ++i) {
        uint32_t rSize = 0u;
        if (!AvdKopsiaRegionBase(Dev, rmws[i].Region, &rSize) ||
            (rmws[i].Offset & 3u) != 0u ||
            rmws[i].Offset + 4u > rSize) {
            ExFreePoolWithTag(raw, AVD_POOL_TAG);
            return STATUS_INVALID_IMAGE_FORMAT;
        }
    }

    if (initBytes > 0u) {
        Dev->TunableInit = (APPLE_AVD_INIT_ENTRY *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, initBytes, AVD_POOL_TAG);
        if (!Dev->TunableInit) {
            ExFreePoolWithTag(raw, AVD_POOL_TAG);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory(Dev->TunableInit, inits, initBytes);
    }
    if (rmwBytes > 0u) {
        Dev->TunableRmw = (APPLE_AVD_RMW_ENTRY *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, rmwBytes, AVD_POOL_TAG);
        if (!Dev->TunableRmw) {
            AvdFreeTunableBlob(Dev);
            ExFreePoolWithTag(raw, AVD_POOL_TAG);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory(Dev->TunableRmw, rmws, rmwBytes);
    }

    Dev->TunableInitCount = hdr.InitCount;
    Dev->TunableRmwCount = hdr.RmwCount;
    Dev->TunableLoaded = TRUE;
    ExFreePoolWithTag(raw, AVD_POOL_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdKopsiaBootLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    Dev->Ready = FALSE;
    Dev->QfwActive = 0u;
    Dev->MultiVp = 0u;
    for (uint32_t i = 0; i < 4u; ++i) {
        Dev->VpPool[i] = 0u;
        Dev->NextVp[i] = 0u;
    }

    Dev->HwVersion = AvdRead32(Dev->Ctrl, 0u);
    if (Dev->Profile->ExpectedHwVersion != 0u &&
        Dev->HwVersion != Dev->Profile->ExpectedHwVersion) {
        Dev->LastError = STATUS_REVISION_MISMATCH;
        return STATUS_REVISION_MISMATCH;
    }

    if (!Dev->TunableLoaded) {
        NTSTATUS loadSt = AvdLoadTunableBlob(Dev, APPLE_AVD_TUNABLE_NT_PATH_T8152);
        if (!NT_SUCCESS(loadSt)) {
            Dev->LastError = (uint32_t)loadSt;
            return loadSt;
        }
    }

    /* Ordered unconditional bring-up writes (AVDWRAPCTRL, PIODMA, ctrl/DMAINTRATOP). */
    for (uint32_t i = 0; i < Dev->TunableInitCount; ++i) {
        uint32_t rSize = 0u;
        PUCHAR base = AvdKopsiaRegionBase(Dev, Dev->TunableInit[i].Region, &rSize);
        if (!base || Dev->TunableInit[i].Offset + 4u > rSize) {
            Dev->LastError = STATUS_INVALID_IMAGE_FORMAT;
            return STATUS_INVALID_IMAGE_FORMAT;
        }
        AvdWrite32(base, Dev->TunableInit[i].Offset, Dev->TunableInit[i].Value);
    }
    KeMemoryBarrier();

    /* Ordered masked RMW register tunables (ctrl first, then AVDWRAPCTRL & PIODMA). */
    for (uint32_t i = 0; i < Dev->TunableRmwCount; ++i) {
        uint32_t rSize = 0u;
        PUCHAR base = AvdKopsiaRegionBase(Dev, Dev->TunableRmw[i].Region, &rSize);
        if (!base || Dev->TunableRmw[i].Offset + 4u > rSize) {
            Dev->LastError = STATUS_INVALID_IMAGE_FORMAT;
            return STATUS_INVALID_IMAGE_FORMAT;
        }
        uint32_t off = Dev->TunableRmw[i].Offset;
        uint32_t mask = Dev->TunableRmw[i].Mask;
        uint32_t val = Dev->TunableRmw[i].Value;
        uint32_t cur = AvdRead32(base, off);
        AvdWrite32(base, off, (cur & ~mask) | (val & mask));
    }
    KeMemoryBarrier();

    /* W1C-clear all 14 direct VP/PP completion & error status registers (0x194..0x1C8). */
    for (uint32_t off = AVD_KOPSIA_VP_STATUS_BASE; off <= AVD_KOPSIA_PP_STATUS; off += 4u)
        AvdWrite32(Dev->Ctrl, off, AVD_KOPSIA_STATUS_ALL);
    KeMemoryBarrier();

    Dev->Capabilities = APPLE_AVD_CAP_HEVC | APPLE_AVD_CAP_H264 |
                        APPLE_AVD_CAP_VP9 | APPLE_AVD_CAP_AV1;
    Dev->FifoSlots = Dev->Profile->DirectFifoSlots;
    Dev->MultiVp = 1u;
    for (uint32_t c = 0; c < 4u; ++c)
        Dev->VpPool[c] = Dev->Profile->DirectVpPool[c];
    Dev->QfwActive = 1u; /* Keep IOCTL_AVD_GET_CAPS contract compatible with avd-test */
    Dev->Ready = TRUE;
    Dev->LastError = 0u;
    return STATUS_SUCCESS;
}

static BOOLEAN
AvdPoolValid(_In_ const uint32_t *Pool, _In_ uint32_t Limit, _In_ uint32_t Codecs)
{
    uint32_t used = 0;
    if (Pool[0] != AVDQ_POOL_MAGIC || Pool[1] != AVDQ_POOL_VERSION ||
        Limit == 0u || Limit > AVDQ_MAX_VPS || Pool[7] != 0u ||
        (Pool[6] & ~Codecs) != 0u)
        return FALSE;

    for (uint32_t c = 0; c < 4u; ++c) {
        uint32_t mask = Pool[2u + c];
        if ((mask != 0u) != ((Codecs & (1u << c)) != 0u))
            return FALSE;
        if ((mask >> Limit) != 0u || (mask & used) != 0u)
            return FALSE;
        used |= mask;
    }
    return TRUE;
}

static NTSTATUS
AvdFirmwareBootLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    AvdFirmwareShutdownLocked(Dev);
    KeStallExecutionProcessor(50);

    Dev->HwVersion = AvdRead32(Dev->Ctrl, 0u);

    /* Clear stale AVQ1 magic before reloading CM3 code. */
    AvdWrite32(Dev->Sram, AVDQ_INFO, 0u);

    /* Copy MIT CM3 queue firmware into code SRAM using 32-bit writes,
     * clamped to the mapped code aperture size. */
    uint32_t copyWords = Dev->Profile->FwWordCount;
    uint32_t maxCodeWords = Dev->Profile->CodeSize / 4u;
    if (copyWords > maxCodeWords)
        copyWords = maxCodeWords;
    for (uint32_t i = 0; i < copyWords; ++i) {
        AvdWrite32(Dev->Code, i * 4u, Dev->Profile->FwWords[i]);
    }
    KeMemoryBarrier();

    AvdWrite32(Dev->Mbox, AVD_REG_MBOX1_STATUS, AVD_MBOX_ENABLE);
    AvdWrite32(Dev->Mbox, AVD_REG_MBOX_IRQ_ENABLE, AVD_MBOX1_NOT_EMPTY);
    AvdWrite32(Dev->Mbox, AVD_REG_RUN_CTRL, AVD_RUN_CTRL_RUN);

    /* Wait up to 50 ms for CM3 to set FLAG0 == 1. */
    BOOLEAN booted = FALSE;
    for (uint32_t i = 0; i < 5000u; ++i) {
        if (AvdRead32(Dev->Mbox, AVD_REG_FLAG0_SET) == 1u) {
            booted = TRUE;
            break;
        }
        KeStallExecutionProcessor(10);
    }
    if (!booted) {
        Dev->LastError = STATUS_DEVICE_NOT_READY;
        return STATUS_DEVICE_NOT_READY;
    }

    /* Enable AP -> CM3 doorbell mailbox 0. */
    AvdWrite32(Dev->Mbox, AVD_REG_MBOX0_STATUS, AVD_MBOX_ENABLE);

    /* Drain any stale mailbox1 words. */
    for (uint32_t i = 0; i < 16u; ++i) {
        uint32_t st = AvdRead32(Dev->Mbox, AVD_REG_MBOX1_STATUS);
        if ((st & AVD_MBOX_STATUS_EMPTY) != 0u)
            break;
        (void)AvdRead32(Dev->Mbox, AVD_REG_MBOX1_RETRIEVE);
        AvdWrite32(Dev->Mbox, AVD_REG_MBOX_IRQ_CLR, AVD_MBOX1_NOT_EMPTY);
    }

    /* Negotiate AVQ1 ABI 2 info block at SRAM + 0x7fc0. */
    uint32_t info[16];
    for (uint32_t i = 0; i < 16u; ++i)
        info[i] = AvdRead32(Dev->Sram, AVDQ_INFO + i * 4u);

    Dev->QfwActive = 0u;
    Dev->MultiVp = 0u;
    for (uint32_t i = 0; i < 4u; ++i) {
        Dev->VpPool[i] = 0u;
        Dev->NextVp[i] = 0u;
    }

    if (info[0] != AVDQ_MAGIC || info[1] != AVDQ_VERSION ||
        info[2] != AVDQ_COUNT || info[3] != AVDQ_DESC_BYTES ||
        info[4] != Dev->Profile->ExpectedAperture || info[5] != AVDQ_RING_OFFSET ||
        (info[11] & AVDQ_FEAT_SRAM_RING) == 0u ||
        (info[11] & AVDQ_FEAT_MULTI_KICK) == 0u ||
        info[13] < 1024u || (info[12] & 3u) != 0u ||
        (uint64_t)info[12] + 4ULL * info[13] > AVDQ_RING_LIMIT ||
        info[10] == 0u || info[10] > AVDQ_COUNT) {
        Dev->LastError = STATUS_REVISION_MISMATCH;
        return STATUS_REVISION_MISMATCH;
    }

    Dev->RingOff = info[12];
    Dev->RingWords = info[13];
    Dev->RingWp = 0u;
    Dev->FifoSlots = (info[10] < 15u) ? info[10] : 15u;
    Dev->Capabilities = info[9] & (APPLE_AVD_CAP_HEVC | APPLE_AVD_CAP_H264 |
                                   APPLE_AVD_CAP_VP9 | APPLE_AVD_CAP_AV1);
    Dev->QfwActive = 1u;

    if ((info[11] & AVDQ_FEAT_MULTI_VP) != 0u) {
        uint32_t pool[8];
        for (uint32_t i = 0; i < 8u; ++i)
            pool[i] = AvdRead32(Dev->Sram, AVDQ_POOL_OFFSET + i * 4u);
        if (AvdPoolValid(pool, info[8], info[9])) {
            for (uint32_t c = 0; c < 4u; ++c)
                Dev->VpPool[c] = pool[2u + c];
            Dev->MultiVp = 1u;
        }
    }

    Dev->Ready = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdPmgrResetSafe(_Inout_ AVD_DEVICE_STATE *Dev)
{
    uint32_t sysOff = Dev->Profile->AvdSysOff;
    uint32_t reg = AvdRead32(Dev->Pmgr, sysOff);
    reg &= ~(APPLE_PMGR_WAS_CLKGATED | APPLE_PMGR_WAS_PWRGATED | AVD_PMGR_BUSY);

    /* Step 1: Quiesce via DEV_DISABLE alone, then wait for !BUSY (Linux pmgr-pwrstate.c). */
    AvdWrite32(Dev->Pmgr, sysOff, reg | APPLE_PMGR_DEV_DISABLE);
    BOOLEAN quiesced = FALSE;
    for (uint32_t i = 0; i < APPLE_PMGR_POLL_TIMEOUT; ++i) {
        uint32_t cur = AvdRead32(Dev->Pmgr, sysOff);
        if ((cur & AVD_PMGR_BUSY) == 0u) {
            quiesced = TRUE;
            break;
        }
        KeStallExecutionProcessor(1);
    }
    if (!quiesced) {
        /* Never assert RESET while BUSY is stuck. */
        return STATUS_IO_TIMEOUT;
    }

    /* Step 2: Assert RESET while DEV_DISABLE is held. */
    AvdWrite32(Dev->Pmgr, sysOff,
               reg | APPLE_PMGR_DEV_DISABLE | APPLE_PMGR_RESET);
    KeStallExecutionProcessor(50);

    /* Step 3: Deassert RESET, then DEV_DISABLE. */
    AvdWrite32(Dev->Pmgr, sysOff,
               (reg | APPLE_PMGR_DEV_DISABLE) & ~APPLE_PMGR_RESET);
    KeStallExecutionProcessor(20);

    AvdWrite32(Dev->Pmgr, sysOff,
               reg & ~(APPLE_PMGR_DEV_DISABLE | APPLE_PMGR_RESET));
    KeStallExecutionProcessor(20);
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdResetAndRebootLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->Profile && Dev->Profile->UseDirectHost) {
        Dev->Resets++;
        AvdFirmwareShutdownLocked(Dev);

        /* Respect AVD_QUIRK_NO_RECOVERY_RESET: do not power-cycle PSD #50.
         * Clear any latched DART faults, re-flush Gen3 TLB, and re-apply
         * the direct-host Kopsia init/tunable sequence. */
        uint32_t dErr = 0u;
        uint64_t dAddr = 0ULL;
        AvdDartCaptureFault(Dev, &dErr, &dAddr);

        ExAcquireFastMutex(&Dev->DartLock);
        Dev->DartParked = FALSE;
        AvdDartProgramTableLocked(Dev, Dev->DartRootPhys);
        ExReleaseFastMutex(&Dev->DartLock);

        NTSTATUS kst = AvdKopsiaBootLocked(Dev);
        if (!NT_SUCCESS(kst)) {
            Dev->Ready = FALSE;
            Dev->LastError = (uint32_t)kst;
        }
        return kst;
    }

    Dev->Resets++;
    AvdFirmwareShutdownLocked(Dev);
    KeStallExecutionProcessor(1000);

    /*
     * Linux avd_pm_park() + avd_pm_recover() sequence:
     * 1) Park DART SIDs 0..2 onto the empty fault-only root table so any
     *    in-flight AVD DMA drains cleanly into DART faults.
     * 2) Wait 5 ms for DMA drain, then clear DART fault latches.
     * 3) Quiesce PMGR (DEV_DISABLE -> wait !BUSY) and pulse RESET safely.
     * 4) Restore normal DART root table and cold-boot CM3 firmware.
     */
    ExAcquireFastMutex(&Dev->DartLock);
    AvdDartParkLocked(Dev);
    ExReleaseFastMutex(&Dev->DartLock);

    AvdDelayMs(5u);

    uint32_t err = AvdRead32(Dev->Dart, AVD_DART_ERROR);
    if (err != 0u)
        AvdWrite32(Dev->Dart, AVD_DART_ERROR, err);
    if (Dev->DartVersion >= 0x0202u) {
        uint32_t pending = AvdRead32(Dev->Dart, AVD_DART_V2_EXCEPTION0);
        for (uint32_t sid = 0; sid < AVD_DART_SID_COUNT_USED; ++sid) {
            if ((pending & (1u << sid)) != 0u) {
                uint32_t st = AvdRead32(Dev->Dart, AVD_DART_V2_ERR_SID_STATUS(sid));
                AvdWrite32(Dev->Dart, AVD_DART_V2_ERR_SID_STATUS(sid), st);
            }
        }
    }

    NTSTATUS st = AvdPmgrResetSafe(Dev);
    if (!NT_SUCCESS(st)) {
        Dev->Ready = FALSE;
        Dev->LastError = (uint32_t)st;
        return st;
    }

    st = AvdPmgrPowerOn(Dev);
    if (!NT_SUCCESS(st)) {
        Dev->Ready = FALSE;
        Dev->LastError = (uint32_t)st;
        return st;
    }

    ExAcquireFastMutex(&Dev->DartLock);
    Dev->DartParked = FALSE;
    AvdDartProgramTableLocked(Dev, Dev->DartRootPhys);
    ExReleaseFastMutex(&Dev->DartLock);

    st = AvdFirmwareBootLocked(Dev);
    if (!NT_SUCCESS(st)) {
        ExAcquireFastMutex(&Dev->DartLock);
        AvdDartParkLocked(Dev);
        ExReleaseFastMutex(&Dev->DartLock);
        Dev->Ready = FALSE;
        Dev->LastError = (uint32_t)st;
    }
    return st;
}

/* Caller holds Dev->HwLock. Re-powers AVD, restores DART streams, and cold-boots FW after S4. */
static NTSTATUS
AvdEnsureResumedLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->Suspended)
        return STATUS_DEVICE_NOT_READY;
    if (!Dev->ColdSuspended)
        return STATUS_SUCCESS;

    NTSTATUS st = AvdPmgrPowerOn(Dev);
    if (!NT_SUCCESS(st)) {
        Dev->LastError = (uint32_t)st;
        return st;
    }

    ExAcquireFastMutex(&Dev->DartLock);
    Dev->Powered = TRUE;
    Dev->DartParked = FALSE;
    AvdDartProgramStreamsLocked(Dev);
    ExReleaseFastMutex(&Dev->DartLock);

    /* Clear any stale DART fault latches from cold power-on. */
    uint32_t dErr = 0u;
    uint64_t dAddr = 0ULL;
    AvdDartCaptureFault(Dev, &dErr, &dAddr);

    if (Dev->Profile && Dev->Profile->UseDirectHost) {
        /* Guard ZwCreateFile against APC_LEVEL if tunable blob was not loaded at DriverEntry. */
        if (!Dev->TunableLoaded && KeGetCurrentIrql() != PASSIVE_LEVEL) {
            st = STATUS_DEVICE_NOT_READY;
        } else {
            st = AvdKopsiaBootLocked(Dev);
        }
    } else {
        st = AvdFirmwareBootLocked(Dev);
        if (!NT_SUCCESS(st)) {
            st = AvdResetAndRebootLocked(Dev);
        }
    }

    if (!NT_SUCCESS(st)) {
        Dev->Ready = FALSE;
        Dev->LastError = (uint32_t)st;
        return st;
    }

    Dev->ColdSuspended = FALSE;
    return STATUS_SUCCESS;
}

static VOID
AvdPowerStateCallback(_In_opt_ PVOID CallbackContext,
                      _In_opt_ PVOID Argument1,
                      _In_opt_ PVOID Argument2)
{
    AVD_DEVICE_STATE *dev = (AVD_DEVICE_STATE *)CallbackContext;
    if (!dev || (ULONG_PTR)Argument1 != PO_CB_SYSTEM_STATE_LOCK)
        return;

    if (Argument2 == NULL) {
        /* Leaving S0 (hibernate/Fast Startup/sleep): quiesce FW, park/disable DART, power-gate AVD. */
        ExAcquireFastMutex(&dev->HwLock);
        dev->Suspended = TRUE;
        dev->ColdSuspended = TRUE;
        dev->Ready = FALSE;
        dev->QfwActive = 0u;
        if (dev->Powered) {
            AvdFirmwareShutdownLocked(dev);
            KeStallExecutionProcessor(1000);

            ExAcquireFastMutex(&dev->DartLock);
            AvdDartParkLocked(dev);
            ExReleaseFastMutex(&dev->DartLock);

            AvdDelayMs(5u);

            ExAcquireFastMutex(&dev->DartLock);
            if (dev->Dart && dev->Powered) {
                AvdWrite32(dev->Dart, AVD_DART_STREAM_DISABLE, 0x7u);
                for (uint32_t sid = 0; sid < AVD_DART_SID_COUNT_USED; ++sid) {
                    AvdWrite32(dev->Dart, AVD_DART_TCR_BASE + sid * 4u, 0u);
                    AvdWrite32(dev->Dart, AVD_DART_TTBR_BASE + sid * 4u, 0u);
                }
                AvdDartFlushTlbLocked(dev);
            }
            dev->Powered = FALSE;
            ExReleaseFastMutex(&dev->DartLock);

            AvdPmgrPowerOffLocked(dev);
        }
        ExReleaseFastMutex(&dev->HwLock);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                   "AppleAvd: quiesced and powered off for system suspend\n");
    } else {
        /* Returning to S0: clear Suspended; next IOCTL lazily re-powers and reboots AVD. */
        ExAcquireFastMutex(&dev->HwLock);
        dev->Suspended = FALSE;
        ExReleaseFastMutex(&dev->HwLock);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                   "AppleAvd: system resumed to S0 (lazy re-init armed)\n");
    }
}

/* --------------------------------------------------------- AVD Submit */

static void
AvdConfigureStreamV5(_Inout_ AVD_DEVICE_STATE *Dev,
                     _In_ uint64_t FifoIova,
                     _In_ uint32_t FifoIdx,
                     _In_ uint32_t VpSlot)
{
    AvdWrite32(Dev->Ctrl, AVD_V5_VP_INSN_FIFO_IOVA_HI + FifoIdx * 4u,
               (uint32_t)(FifoIova >> 32));
    AvdWrite32(Dev->Ctrl, AVD_V5_VP_INSN_FIFO_IOVA_LO + FifoIdx * 4u,
               (uint32_t)(FifoIova & 0xffffffffu));
    AvdWrite32(Dev->Ctrl, AVD_V5_VP_INSN_FIFO_MASK + FifoIdx * 4u, 0u);
    AvdWrite32(Dev->Ctrl, AVD_V5_VP_INSN_FIFO_CACH + FifoIdx * 4u, 0u);
    AvdWrite32(Dev->Ctrl, AVD_V5_VP_INSN_FIFO_XFER + FifoIdx * 4u, 0u);

    uint32_t vpMask = AvdRead32(Dev->Ctrl, AVD_V5_VP_CTRL_CM3_IRQ_MASK + VpSlot * 4u);
    AvdWrite32(Dev->Ctrl, AVD_V5_VP_CTRL_CM3_IRQ_MASK + VpSlot * 4u, vpMask | AVD_VP_CM3_MASK);
    uint32_t ppMask = AvdRead32(Dev->Ctrl, AVD_V5_PP_CTRL_CM3_IRQ_MASK);
    AvdWrite32(Dev->Ctrl, AVD_V5_PP_CTRL_CM3_IRQ_MASK, ppMask | AVD_PP_CM3_MASK);
}

static uint32_t
AvdPickVpLocked(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint32_t Codec)
{
    static const uint32_t fallback[4] = { 0u, 4u, 8u, 9u };
    if (!Dev->MultiVp || Dev->VpPool[Codec] == 0u)
        return fallback[Codec];

    for (uint32_t n = 0; n < AVDQ_MAX_VPS; ++n) {
        uint32_t vp = (Dev->NextVp[Codec] + n) % AVDQ_MAX_VPS;
        if ((Dev->VpPool[Codec] & (1u << vp)) != 0u) {
            Dev->NextVp[Codec] = (vp + 1u) % AVDQ_MAX_VPS;
            return vp;
        }
    }
    return fallback[Codec];
}

static NTSTATUS
AvdQfwStreamWordsLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                        _In_ const uint32_t *Words,
                        _In_ uint32_t Count)
{
    uint32_t done = 0u;
    uint32_t waitedUs = 0u;

    while (done < Count) {
        uint32_t rp = AvdRead32(Dev->Sram, AVDQ_INFO_RP);
        uint32_t used = Dev->RingWp - rp;
        if (used > Dev->RingWords)
            return STATUS_IO_DEVICE_ERROR;

        uint32_t space = Dev->RingWords - used;
        if (rp > Dev->RingWp) {
            uint32_t skip = (Dev->RingWords - (uint32_t)((1ULL << 32) % Dev->RingWords)) %
                            Dev->RingWords;
            space = (space > skip) ? (space - skip) : 0u;
        }
        if (space == 0u) {
            if (waitedUs >= 1000000u)
                return STATUS_IO_TIMEOUT;
            KeStallExecutionProcessor(20);
            waitedUs += 20u;
            continue;
        }

        uint32_t pos = Dev->RingWp % Dev->RingWords;
        uint32_t rem = Count - done;
        uint32_t tail = Dev->RingWords - pos;
        uint32_t chunk = space;
        if (rem < chunk) chunk = rem;
        if (tail < chunk) chunk = tail;
        uint64_t toWrap = (1ULL << 32) - (uint64_t)Dev->RingWp;
        if (toWrap < (uint64_t)chunk) chunk = (uint32_t)toWrap;

        for (uint32_t i = 0; i < chunk; ++i) {
            AvdWrite32(Dev->Sram, Dev->RingOff + (pos + i) * 4u, Words[done + i]);
        }
        Dev->RingWp += chunk;
        done += chunk;
        KeMemoryBarrier();
        AvdWrite32(Dev->Sram, AVDQ_INFO_WP, Dev->RingWp);
    }

    return STATUS_SUCCESS;
}

static void
AvdReadVpStatus(_In_ AVD_DEVICE_STATE *Dev, _In_ uint32_t Vp, _Out_ uint32_t Out[8])
{
    uint32_t base = 0x1000u | (Vp << 8);
    for (uint32_t i = 0; i < 8u; ++i)
        Out[i] = AvdRead32(Dev->Ctrl, base + i * 4u);
}

static NTSTATUS
AvdKopsiaSubmitLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                      _In_ const AVD_SUBMIT_IN *In,
                      _Out_ AVD_SUBMIT_OUT *Out)
{
    RtlZeroMemory(Out, sizeof(*Out));

    if (!Dev->Ready || !Dev->QfwActive)
        return STATUS_DEVICE_NOT_READY;
    if (In->Codec > APPLE_AVD_CODEC_AV1 ||
        In->ProgWords == 0u || In->ProgWords > APPLE_AVD_MAX_PROG_WORDS)
        return STATUS_INVALID_PARAMETER;
    if ((Dev->Capabilities & (1u << In->Codec)) == 0u)
        return STATUS_NOT_SUPPORTED;

    uint32_t ppKicks = (In->PpKicks == 0u) ? 1u : In->PpKicks;
    uint32_t extra = ppKicks - 1u;
    if (extra > AVDQ_MAX_PP_EXTRA)
        return STATUS_INVALID_PARAMETER;

    uint32_t timeoutMs = (In->TimeoutMs == 0u) ? 2000u : In->TimeoutMs;
    if (timeoutMs > 10000u)
        timeoutMs = 10000u;

    const uint32_t slot = 0u;
    uint32_t vp = AvdPickVpLocked(Dev, In->Codec);
    Out->VpUsed = vp;

    uint32_t cont = AVD_OP_EXEC | AVD_OP_EXEC_FIFO_IDX(slot) |
                    AVD_OP_EXEC_FIFO_MASK(Dev->FifoSlots);
    uint32_t kick = cont | AVD_OP_EXEC_FLAG_START_REV4;

    uint32_t vpPushOff = AVD_KOPSIA_VP_PUSH_BASE + vp * 4u;
    uint32_t vpLimitOff = AVD_KOPSIA_VP_LIMIT_BASE + vp * 4u;
    uint32_t vpLevelOff = AVD_KOPSIA_VP_LEVEL_BASE + vp * 4u;
    uint32_t vpStOff = AVD_KOPSIA_VP_STATUS_BASE + vp * 4u;

    LARGE_INTEGER freq, t0, t1;
    t0 = KeQueryPerformanceCounter(&freq);
    LONGLONG deadlineTicks = (freq.QuadPart > 0)
        ? (t0.QuadPart + ((LONGLONG)timeoutMs * freq.QuadPart) / 1000LL)
        : 0LL;

    AvdConfigureStreamV5(Dev, Dev->InstFifoIova, slot, vp);

    /* Mandatory pre-clear of stale VP & PP status bits before pushing program words. */
    AvdWrite32(Dev->Ctrl, vpStOff, AVD_KOPSIA_STATUS_ALL);
    AvdWrite32(Dev->Ctrl, AVD_KOPSIA_PP_STATUS, AVD_KOPSIA_STATUS_ALL);
    KeMemoryBarrier();

    /* Push instruction words directly into the hardware VP FIFO, pacing on limit/level. */
    uint32_t fifoLimit = AvdRead32(Dev->Ctrl, vpLimitOff);
    for (uint32_t i = 0; i < In->ProgWords; ++i) {
        if (fifoLimit != 0u) {
            uint32_t spins = 0u;
            while (AvdRead32(Dev->Ctrl, vpLevelOff) >= fifoLimit) {
                KeStallExecutionProcessor(1);
                if ((++spins & 0xFFu) == 0u && deadlineTicks > 0) {
                    LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
                    if (now.QuadPart >= deadlineTicks) {
                        Dev->FrameErrors++;
                        Out->Status = 2u;
                        AvdReadVpStatus(Dev, vp, Out->VpStatus);
                        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
                        return STATUS_SUCCESS;
                    }
                }
            }
        }
        AvdWrite32(Dev->Ctrl, vpPushOff, In->Words[i]);
    }
    KeMemoryBarrier();

    /* Two-stage polled completion: VP done -> kick PP -> PP done. */
    BOOLEAN ppKicked = FALSE;
    BOOLEAN completed = FALSE;
    BOOLEAN hwError = FALSE;
    uint32_t lastVps = 0u;
    uint32_t lastPps = 0u;
    uint32_t spinUs = 0u;

    for (;;) {
        uint32_t vps = AvdRead32(Dev->Ctrl, vpStOff);
        uint32_t pps = AvdRead32(Dev->Ctrl, AVD_KOPSIA_PP_STATUS);
        lastVps = vps;
        lastPps = pps;

        if (((vps | pps) & (AVD_KOPSIA_STATUS_ABORT | AVD_KOPSIA_STATUS_ERROR)) != 0u) {
            AvdWrite32(Dev->Ctrl, vpStOff, vps & AVD_KOPSIA_STATUS_ALL);
            AvdWrite32(Dev->Ctrl, AVD_KOPSIA_PP_STATUS, pps & AVD_KOPSIA_STATUS_ALL);
            hwError = TRUE;
            break;
        }

        if (!ppKicked && (vps & AVD_KOPSIA_STATUS_DONE) != 0u) {
            AvdWrite32(Dev->Ctrl, vpStOff, AVD_KOPSIA_STATUS_DONE);
            AvdWrite32(Dev->Ctrl, AVD_KOPSIA_PP_KICK, kick);
            for (uint32_t k = 0; k < extra; ++k)
                AvdWrite32(Dev->Ctrl, AVD_KOPSIA_PP_KICK, cont);
            KeMemoryBarrier();
            ppKicked = TRUE;
            continue;
        }

        if (ppKicked && (pps & AVD_KOPSIA_STATUS_DONE) != 0u) {
            AvdWrite32(Dev->Ctrl, AVD_KOPSIA_PP_STATUS, AVD_KOPSIA_STATUS_DONE);
            completed = TRUE;
            break;
        }

        if (spinUs < 5000u) {
            KeStallExecutionProcessor(5);
            spinUs += 5u;
        } else {
            LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
            if (deadlineTicks > 0 && now.QuadPart >= deadlineTicks)
                break;
            AvdDelayUs(200u);
        }
    }

    t1 = KeQueryPerformanceCounter(NULL);
    if (freq.QuadPart > 0) {
        Out->ElapsedUs = (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / freq.QuadPart);
    }
    Out->NotifyWord = ((lastPps & 0xffffu) << 16) | (lastVps & 0xffffu);

    if (hwError) {
        Dev->FrameErrors++;
        Out->Status = 1u;
        Out->DescStatus = 1u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        return STATUS_SUCCESS;
    }

    if (!completed) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        AvdWrite32(Dev->Ctrl, vpStOff, AVD_KOPSIA_STATUS_ALL);
        AvdWrite32(Dev->Ctrl, AVD_KOPSIA_PP_STATUS, AVD_KOPSIA_STATUS_ALL);
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        return STATUS_SUCCESS;
    }

    AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
    Dev->FramesDecoded++;
    Out->Status = 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdSubmitLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                _In_ const AVD_SUBMIT_IN *In,
                _Out_ AVD_SUBMIT_OUT *Out)
{
    if (Dev->Profile && Dev->Profile->UseDirectHost)
        return AvdKopsiaSubmitLocked(Dev, In, Out);

    RtlZeroMemory(Out, sizeof(*Out));

    if (!Dev->Ready || !Dev->QfwActive)
        return STATUS_DEVICE_NOT_READY;
    if (In->Codec > APPLE_AVD_CODEC_AV1 ||
        In->ProgWords == 0u || In->ProgWords > APPLE_AVD_MAX_PROG_WORDS)
        return STATUS_INVALID_PARAMETER;
    if ((Dev->Capabilities & (1u << In->Codec)) == 0u)
        return STATUS_NOT_SUPPORTED;

    uint32_t ppKicks = (In->PpKicks == 0u) ? 1u : In->PpKicks;
    uint32_t extra = ppKicks - 1u;
    if (extra > AVDQ_MAX_PP_EXTRA)
        return STATUS_INVALID_PARAMETER;

    uint32_t timeoutMs = (In->TimeoutMs == 0u) ? 2000u : In->TimeoutMs;
    if (timeoutMs > 10000u)
        timeoutMs = 10000u;

    /* Ensure AP -> CM3 mailbox 0 has room. */
    for (uint32_t i = 0; i < 500u; ++i) {
        if ((AvdRead32(Dev->Mbox, AVD_REG_MBOX0_STATUS) & AVD_MBOX_STATUS_EMPTY) != 0u)
            break;
        KeStallExecutionProcessor(10);
    }
    if ((AvdRead32(Dev->Mbox, AVD_REG_MBOX0_STATUS) & AVD_MBOX_STATUS_EMPTY) == 0u) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        return STATUS_DEVICE_BUSY;
    }

    /* Use slot 0 / FIFO 0 (serialized under HwLock). */
    const uint32_t slot = 0u;
    uint32_t vp = AvdPickVpLocked(Dev, In->Codec);
    Dev->TagSeq++;
    if ((Dev->TagSeq & 0x0fffffffu) == 0u)
        Dev->TagSeq = 1u;
    uint32_t tag = (Dev->TagSeq << 4) | slot;

    uint32_t cont = AVD_OP_EXEC | AVD_OP_EXEC_FIFO_IDX(slot) |
                    AVD_OP_EXEC_FIFO_MASK(Dev->FifoSlots);
    uint32_t kick = cont | AVD_OP_EXEC_FLAG_START_REV4;

    LARGE_INTEGER freq, t0, t1;
    t0 = KeQueryPerformanceCounter(&freq);

    AvdConfigureStreamV5(Dev, Dev->InstFifoIova, slot, vp);

    uint32_t descOff = AVDQ_RING_OFFSET + slot * AVDQ_DESC_BYTES;
    AvdWrite32(Dev->Sram, descOff + D_MAGIC, AVDQ_MAGIC);
    AvdWrite32(Dev->Sram, descOff + D_TAG, tag);
    AvdWrite32(Dev->Sram, descOff + D_CODEC, In->Codec);
    AvdWrite32(Dev->Sram, descOff + D_VP, vp);
    AvdWrite32(Dev->Sram, descOff + D_PROG_LO, Dev->RingWp);
    AvdWrite32(Dev->Sram, descOff + D_PROG_HI, 0u);
    AvdWrite32(Dev->Sram, descOff + D_WORDS, In->ProgWords);
    AvdWrite32(Dev->Sram, descOff + D_KICK, kick);
    AvdWrite32(Dev->Sram, descOff + D_STATUS, 0u);
    AvdWrite32(Dev->Sram, descOff + D_CTAG, 0u);
    AvdWrite32(Dev->Sram, descOff + D_FLAGS, AVDQ_FLAG_SRAM);
    AvdWrite32(Dev->Sram, descOff + D_PP_EXTRA, extra);
    AvdWrite32(Dev->Sram, descOff + D_PP_CONT, extra ? cont : 0u);
    AvdWrite32(Dev->Sram, descOff + D_RSVD0, 0u);
    AvdWrite32(Dev->Sram, descOff + D_RSVD1, 0u);
    AvdWrite32(Dev->Sram, descOff + D_STATE, AVDQ_STATE_SUBMITTED);
    KeMemoryBarrier();
    (void)AvdRead32(Dev->Sram, descOff + D_STATE);

    /* Ring CM3 doorbell with descriptor aperture address. */
    AvdWrite32(Dev->Mbox, AVD_REG_MBOX0_SEND, Dev->Profile->ExpectedAperture + descOff);

    /* Stream instruction words into SRAM ring while CM3 feeds VP FIFO. */
    NTSTATUS streamSt = AvdQfwStreamWordsLocked(Dev, In->Words, In->ProgWords);

    Out->VpUsed = vp;

    if (!NT_SUCCESS(streamSt)) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        (void)AvdResetAndRebootLocked(Dev);
        return STATUS_SUCCESS; /* return rich diagnostics in Out */
    }

    /* Poll mailbox 1 for PP completion notification using wall-clock QPC deadline. */
    BOOLEAN gotFinal = FALSE;
    uint32_t notifyWord = 0u;
    uint32_t spinUs = 0u;
    LONGLONG deadlineTicks = (freq.QuadPart > 0)
        ? (t0.QuadPart + ((LONGLONG)timeoutMs * freq.QuadPart) / 1000LL)
        : 0LL;

    for (;;) {
        uint32_t mboxSt = AvdRead32(Dev->Mbox, AVD_REG_MBOX1_STATUS);
        if ((mboxSt & AVD_MBOX_STATUS_EMPTY) == 0u) {
            uint32_t w = AvdRead32(Dev->Mbox, AVD_REG_MBOX1_RETRIEVE);
            AvdWrite32(Dev->Mbox, AVD_REG_MBOX_IRQ_CLR, AVD_MBOX1_NOT_EMPTY);
            if ((w & AVDQ_NOTIFY_MASK) == AVDQ_VP_NOTIFY) {
                /* Optional VP-done notice; keep waiting for PP completion. */
                continue;
            }
            notifyWord = w;
            gotFinal = TRUE;
            break;
        }

        if (spinUs < 3000u) {
            KeStallExecutionProcessor(5);
            spinUs += 5u;
        } else {
            LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
            if (deadlineTicks > 0 && now.QuadPart >= deadlineTicks)
                break;
            AvdDelayMs(1u);
        }
    }

    t1 = KeQueryPerformanceCounter(NULL);
    if (freq.QuadPart > 0) {
        Out->ElapsedUs = (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / freq.QuadPart);
    }

    if (!gotFinal) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        (void)AvdResetAndRebootLocked(Dev);
        return STATUS_SUCCESS;
    }

    Out->NotifyWord = notifyWord;

    if ((notifyWord & AVDQ_NOTIFY_MASK) != AVDQ_NOTIFY || (notifyWord & 0xfu) != slot) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        (void)AvdResetAndRebootLocked(Dev);
        return STATUS_SUCCESS;
    }

    uint32_t dState = AvdRead32(Dev->Sram, descOff + D_STATE);
    uint32_t dStatus = AvdRead32(Dev->Sram, descOff + D_STATUS);
    uint32_t dCtag = AvdRead32(Dev->Sram, descOff + D_CTAG);
    Out->DescStatus = dStatus;

    if (dState != AVDQ_STATE_COMPLETE || dCtag != tag || ((dCtag ^ notifyWord) & 0xfff0u) != 0u) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        (void)AvdResetAndRebootLocked(Dev);
        return STATUS_SUCCESS;
    }

    AvdWrite32(Dev->Sram, descOff + D_STATE, 0u);

    if (dStatus > 1u) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        (void)AvdResetAndRebootLocked(Dev);
        return STATUS_SUCCESS;
    }

    if (dStatus == 1u) {
        Dev->FrameErrors++;
        Out->Status = 1u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        return STATUS_SUCCESS;
    }

    /* Check if any silent DART fault occurred during decode. */
    AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
    Dev->FramesDecoded++;
    Out->Status = 0u;
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- User DMA Buffers */

static void
AvdFreeUserBuf(_Inout_ AVD_DEVICE_STATE *Dev, _Inout_ AVD_USER_BUF *Buf, _In_ BOOLEAN InProcessCtx)
{
    if (Buf->Handle == 0u)
        return;

    if (Buf->UserVa && Buf->Mdl && InProcessCtx) {
        MmUnmapLockedPages(Buf->UserVa, Buf->Mdl);
        Buf->UserVa = NULL;
    }
    if (Buf->Mdl) {
        IoFreeMdl(Buf->Mdl);
        Buf->Mdl = NULL;
    }
    if (Buf->Iova != 0u) {
        ExAcquireFastMutex(&Dev->DartLock);
        AvdDartUnmapLocked(Dev, Buf->Iova, Buf->Size);
        AvdIovaFreeLocked(Dev, Buf->Iova, Buf->Size);
        ExReleaseFastMutex(&Dev->DartLock);
        Buf->Iova = 0u;
    }
    if (Buf->ContigAlloc) {
        MmFreeContiguousMemorySpecifyCache(Buf->ContigAlloc, Buf->ContigAllocSize, MmCached);
        Buf->ContigAlloc = NULL;
        Buf->ContigAllocSize = 0;
    }
    if (Buf->Chunks) {
        for (ULONG i = 0; i < Buf->ChunkCount; ++i) {
            if (Buf->Chunks[i]) {
                MmFreeContiguousMemorySpecifyCache(Buf->Chunks[i], AVD_DART_PAGE_SIZE, MmCached);
            }
        }
        ExFreePoolWithTag(Buf->Chunks, AVD_POOL_TAG);
        Buf->Chunks = NULL;
        Buf->ChunkCount = 0;
    }

    RtlZeroMemory(Buf, sizeof(*Buf));
}

static NTSTATUS
AvdAllocUserBuf(_Inout_ AVD_DEVICE_STATE *Dev,
                _Inout_ AVD_HANDLE_CTX *Ctx,
                _In_ uint64_t ReqSize,
                _Out_ AVD_ALLOC_BUF_OUT *Out)
{
    RtlZeroMemory(Out, sizeof(*Out));
    if (!Dev->Ready)
        return STATUS_DEVICE_NOT_READY;
    if (ReqSize == 0u || ReqSize > (64ULL * 1024ULL * 1024ULL))
        return STATUS_INVALID_PARAMETER;

    uint64_t rounded = (ReqSize + AVD_DART_PAGE_SIZE - 1ULL) & ~(uint64_t)(AVD_DART_PAGE_SIZE - 1ULL);
    uint32_t pages16k = (uint32_t)(rounded >> AVD_DART_PAGE_SHIFT);

    ExAcquireFastMutex(&Ctx->Lock);
    AVD_USER_BUF *slot = NULL;
    for (uint32_t i = 0; i < APPLE_AVD_MAX_BUFS_PER_HANDLE; ++i) {
        if (Ctx->Bufs[i].Handle == 0u) {
            slot = &Ctx->Bufs[i];
            break;
        }
    }
    if (!slot) {
        ExReleaseFastMutex(&Ctx->Lock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = 0;

    AVD_USER_BUF tmp;
    RtlZeroMemory(&tmp, sizeof(tmp));
    tmp.Size = rounded;

    NTSTATUS st = STATUS_SUCCESS;
    uint64_t iova = 0;

    ExAcquireFastMutex(&Dev->DartLock);
    st = AvdIovaAllocLocked(Dev, rounded, &iova);
    uint64_t handle = ++Dev->NextBufHandle;
    ExReleaseFastMutex(&Dev->DartLock);
    if (!NT_SUCCESS(st)) {
        ExReleaseFastMutex(&Ctx->Lock);
        return st;
    }
    tmp.Iova = iova;
    tmp.Handle = handle;

    /* Primary path: single contiguous allocation aligned up to 16 KiB. */
    SIZE_T allocBytes = (SIZE_T)(rounded + AVD_DART_PAGE_SIZE);
    PVOID contig = MmAllocateContiguousMemorySpecifyCache(allocBytes, low, high, boundary, MmCached);
    if (contig) {
        RtlZeroMemory(contig, allocBytes);
        PHYSICAL_ADDRESS p = MmGetPhysicalAddress(contig);
        uint64_t alignedPhys = ((uint64_t)p.QuadPart + AVD_DART_PAGE_SIZE - 1ULL) &
                               ~(uint64_t)(AVD_DART_PAGE_SIZE - 1ULL);
        uint64_t delta = alignedPhys - (uint64_t)p.QuadPart;
        PVOID alignedVa = (PUCHAR)contig + delta;

        tmp.ContigAlloc = contig;
        tmp.ContigAllocSize = allocBytes;

        ExAcquireFastMutex(&Dev->DartLock);
        st = AvdDartMapContigLocked(Dev, iova, alignedPhys, rounded);
        ExReleaseFastMutex(&Dev->DartLock);
        if (!NT_SUCCESS(st)) {
            AvdFreeUserBuf(Dev, &tmp, TRUE);
            ExReleaseFastMutex(&Ctx->Lock);
            return st;
        }

        tmp.Mdl = IoAllocateMdl(alignedVa, (ULONG)rounded, FALSE, FALSE, NULL);
        if (!tmp.Mdl) {
            AvdFreeUserBuf(Dev, &tmp, TRUE);
            ExReleaseFastMutex(&Ctx->Lock);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        MmBuildMdlForNonPagedPool(tmp.Mdl);
    } else {
        /* Fragmentation-proof fallback: individual 16 KiB aligned chunks + single PFN MDL. */
        boundary.QuadPart = AVD_DART_PAGE_SIZE;
        tmp.Chunks = (PVOID *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(PVOID) * pages16k, AVD_POOL_TAG);
        uint64_t *physArr = (uint64_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(uint64_t) * pages16k, AVD_POOL_TAG);
        if (!tmp.Chunks || !physArr) {
            if (physArr) ExFreePoolWithTag(physArr, AVD_POOL_TAG);
            AvdFreeUserBuf(Dev, &tmp, TRUE);
            ExReleaseFastMutex(&Ctx->Lock);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        for (uint32_t i = 0; i < pages16k; ++i) {
            PVOID ch = MmAllocateContiguousMemorySpecifyCache(
                AVD_DART_PAGE_SIZE, low, high, boundary, MmCached);
            if (!ch) {
                ExFreePoolWithTag(physArr, AVD_POOL_TAG);
                AvdFreeUserBuf(Dev, &tmp, TRUE);
                ExReleaseFastMutex(&Ctx->Lock);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            RtlZeroMemory(ch, AVD_DART_PAGE_SIZE);
            tmp.Chunks[i] = ch;
            tmp.ChunkCount = i + 1u;
            physArr[i] = (uint64_t)MmGetPhysicalAddress(ch).QuadPart;
        }

        ExAcquireFastMutex(&Dev->DartLock);
        st = AvdDartMapPagesLocked(Dev, iova, physArr, pages16k);
        ExReleaseFastMutex(&Dev->DartLock);
        if (!NT_SUCCESS(st)) {
            ExFreePoolWithTag(physArr, AVD_POOL_TAG);
            AvdFreeUserBuf(Dev, &tmp, TRUE);
            ExReleaseFastMutex(&Ctx->Lock);
            return st;
        }

        tmp.Mdl = IoAllocateMdl(NULL, (ULONG)rounded, FALSE, FALSE, NULL);
        if (!tmp.Mdl) {
            ExFreePoolWithTag(physArr, AVD_POOL_TAG);
            AvdFreeUserBuf(Dev, &tmp, TRUE);
            ExReleaseFastMutex(&Ctx->Lock);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        PPFN_NUMBER pfnArray = MmGetMdlPfnArray(tmp.Mdl);
        for (uint32_t i = 0; i < pages16k; ++i) {
            PFN_NUMBER basePfn = (PFN_NUMBER)(physArr[i] >> PAGE_SHIFT);
            for (uint32_t sub = 0; sub < (AVD_DART_PAGE_SIZE / PAGE_SIZE); ++sub) {
                pfnArray[i * (AVD_DART_PAGE_SIZE / PAGE_SIZE) + sub] = basePfn + sub;
            }
        }
        tmp.Mdl->MdlFlags |= MDL_PAGES_LOCKED;
        ExFreePoolWithTag(physArr, AVD_POOL_TAG);
    }

    __try {
        tmp.UserVa = MmMapLockedPagesSpecifyCache(
            tmp.Mdl, UserMode, MmCached, NULL, FALSE, NormalPagePriority);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        tmp.UserVa = NULL;
        st = GetExceptionCode();
    }

    if (!tmp.UserVa) {
        if (NT_SUCCESS(st)) st = STATUS_INSUFFICIENT_RESOURCES;
        AvdFreeUserBuf(Dev, &tmp, TRUE);
        ExReleaseFastMutex(&Ctx->Lock);
        return st;
    }

    *slot = tmp;
    Out->Handle = tmp.Handle;
    Out->Iova = tmp.Iova;
    Out->UserVa = (uint64_t)(uintptr_t)tmp.UserVa;
    Out->Size = tmp.Size;

    ExReleaseFastMutex(&Ctx->Lock);
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- IRP Dispatch */

static NTSTATUS
AvdDispatchCreate(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT fo = sp->FileObject;

    AVD_HANDLE_CTX *ctx = (AVD_HANDLE_CTX *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(AVD_HANDLE_CTX), AVD_POOL_TAG);
    if (!ctx) {
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ExInitializeFastMutex(&ctx->Lock);
    if (fo)
        fo->FsContext2 = ctx;

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdDispatchCleanup(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT fo = sp->FileObject;

    if (fo && fo->FsContext2) {
        AVD_HANDLE_CTX *ctx = (AVD_HANDLE_CTX *)fo->FsContext2;
        ExAcquireFastMutex(&ctx->Lock);
        /* Runs in the closing process context: safely unmap all user views now. */
        for (uint32_t i = 0; i < APPLE_AVD_MAX_BUFS_PER_HANDLE; ++i) {
            if (ctx->Bufs[i].Handle != 0u) {
                AvdFreeUserBuf(&g_Avd, &ctx->Bufs[i], TRUE);
            }
        }
        ExReleaseFastMutex(&ctx->Lock);
    }

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdDispatchClose(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT fo = sp->FileObject;

    if (fo && fo->FsContext2) {
        AVD_HANDLE_CTX *ctx = (AVD_HANDLE_CTX *)fo->FsContext2;
        fo->FsContext2 = NULL;
        ExFreePoolWithTag(ctx, AVD_POOL_TAG);
    }

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdDispatchDeviceControl(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf = Irp->AssociatedIrp.SystemBuffer;
    AVD_HANDLE_CTX *ctx = sp->FileObject ? (AVD_HANDLE_CTX *)sp->FileObject->FsContext2 : NULL;

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    switch (code) {
    case IOCTL_AVD_GET_CAPS: {
        if (outLen < sizeof(AVD_CAPS_OUT) || !buf) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        AVD_CAPS_OUT *out = (AVD_CAPS_OUT *)buf;
        RtlZeroMemory(out, sizeof(*out));
        ExAcquireFastMutex(&g_Avd.HwLock);
        (void)AvdEnsureResumedLocked(&g_Avd);
        out->AbiVersion = 1u;
        out->HwVersion = g_Avd.HwVersion;
        out->Capabilities = g_Avd.Capabilities;
        out->Quirks = g_Avd.Profile ? g_Avd.Profile->Quirks : 0u;
        out->QfwActive = g_Avd.QfwActive;
        out->FifoSlots = g_Avd.FifoSlots;
        out->MultiVp = g_Avd.MultiVp;
        for (uint32_t i = 0; i < 4u; ++i)
            out->VpPool[i] = g_Avd.VpPool[i];
        out->DartVersion = g_Avd.DartVersion;
        out->DartVaWidth = g_Avd.DartVaWidth;
        out->DartPaWidth = g_Avd.DartPaWidth;
        out->DartPageSize = g_Avd.DartPageSize;
        out->Ready = g_Avd.Ready ? 1u : 0u;
        out->LastError = g_Avd.LastError;
        out->LastDartError = g_Avd.LastDartError;
        out->LastDartFaultAddr = g_Avd.LastDartFaultAddr;
        out->FramesDecoded = g_Avd.FramesDecoded;
        out->FrameErrors = g_Avd.FrameErrors;
        out->Resets = g_Avd.Resets;
        ExReleaseFastMutex(&g_Avd.HwLock);
        info = sizeof(AVD_CAPS_OUT);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_AVD_ALLOC_BUF: {
        if (!ctx || inLen < sizeof(AVD_ALLOC_BUF_IN) || outLen < sizeof(AVD_ALLOC_BUF_OUT) || !buf) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        AVD_ALLOC_BUF_IN req = *(const AVD_ALLOC_BUF_IN *)buf;
        AVD_ALLOC_BUF_OUT res;
        ExAcquireFastMutex(&g_Avd.HwLock);
        status = AvdEnsureResumedLocked(&g_Avd);
        ExReleaseFastMutex(&g_Avd.HwLock);
        if (NT_SUCCESS(status)) {
            status = AvdAllocUserBuf(&g_Avd, ctx, req.Size, &res);
        }
        if (NT_SUCCESS(status)) {
            *(AVD_ALLOC_BUF_OUT *)buf = res;
            info = sizeof(AVD_ALLOC_BUF_OUT);
        }
        break;
    }

    case IOCTL_AVD_FREE_BUF: {
        if (!ctx || inLen < sizeof(AVD_FREE_BUF_IN) || !buf) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        uint64_t handle = ((const AVD_FREE_BUF_IN *)buf)->Handle;
        status = STATUS_NOT_FOUND;
        ExAcquireFastMutex(&ctx->Lock);
        for (uint32_t i = 0; i < APPLE_AVD_MAX_BUFS_PER_HANDLE; ++i) {
            if (ctx->Bufs[i].Handle == handle && handle != 0u) {
                AvdFreeUserBuf(&g_Avd, &ctx->Bufs[i], TRUE);
                status = STATUS_SUCCESS;
                break;
            }
        }
        ExReleaseFastMutex(&ctx->Lock);
        break;
    }

    case IOCTL_AVD_SUBMIT: {
        if (inLen < offsetof(AVD_SUBMIT_IN, Words) || outLen < sizeof(AVD_SUBMIT_OUT) || !buf) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        const AVD_SUBMIT_IN *in = (const AVD_SUBMIT_IN *)buf;
        if (in->ProgWords == 0u || in->ProgWords > APPLE_AVD_MAX_PROG_WORDS) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        SIZE_T expectedIn = offsetof(AVD_SUBMIT_IN, Words) + (SIZE_T)in->ProgWords * sizeof(uint32_t);
        if (inLen < expectedIn) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        /* Copy input out before writing output into the same SystemBuffer. */
        AVD_SUBMIT_IN *inCopy = (AVD_SUBMIT_IN *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, expectedIn, AVD_POOL_TAG);
        if (!inCopy) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        RtlCopyMemory(inCopy, in, expectedIn);

        AVD_SUBMIT_OUT res;
        ExAcquireFastMutex(&g_Avd.HwLock);
        status = AvdEnsureResumedLocked(&g_Avd);
        if (NT_SUCCESS(status)) {
            status = AvdSubmitLocked(&g_Avd, inCopy, &res);
        }
        ExReleaseFastMutex(&g_Avd.HwLock);

        ExFreePoolWithTag(inCopy, AVD_POOL_TAG);

        if (NT_SUCCESS(status)) {
            *(AVD_SUBMIT_OUT *)buf = res;
            info = sizeof(AVD_SUBMIT_OUT);
        }
        break;
    }

    case IOCTL_AVD_RESET: {
        ExAcquireFastMutex(&g_Avd.HwLock);
        if (g_Avd.Suspended) {
            status = STATUS_DEVICE_NOT_READY;
        } else if (g_Avd.ColdSuspended) {
            status = AvdEnsureResumedLocked(&g_Avd);
        } else {
            status = AvdResetAndRebootLocked(&g_Avd);
        }
        ExReleaseFastMutex(&g_Avd.HwLock);
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

/* --------------------------------------------------------- Lifecycle */

static PVOID
AvdMapMmio(_In_ uint64_t Phys, _In_ SIZE_T Size)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)Phys;
    return MmMapIoSpaceEx(pa, Size, PAGE_READWRITE | PAGE_NOCACHE);
}

static void
AvdUnmapAllMmio(_Inout_ AVD_DEVICE_STATE *Dev)
{
    const AVD_SOC_PROFILE *p = Dev->Profile;
    if (!p)
        return;
    if (Dev->PioDma) { MmUnmapIoSpace(Dev->PioDma, p->PioDmaSize); Dev->PioDma = NULL; }
    if (Dev->WrapCtrl) { MmUnmapIoSpace(Dev->WrapCtrl, p->WrapCtrlSize); Dev->WrapCtrl = NULL; }
    if (Dev->Ctrl) { MmUnmapIoSpace(Dev->Ctrl, p->CtrlSize); Dev->Ctrl = NULL; }
    if (Dev->Mbox) { MmUnmapIoSpace(Dev->Mbox, p->MboxSize); Dev->Mbox = NULL; }
    if (Dev->Sram) { MmUnmapIoSpace(Dev->Sram, p->SramSize); Dev->Sram = NULL; }
    if (Dev->Code) { MmUnmapIoSpace(Dev->Code, p->CodeSize); Dev->Code = NULL; }
    if (Dev->Dart) { MmUnmapIoSpace(Dev->Dart, p->DartSize); Dev->Dart = NULL; }
    if (Dev->Pmgr) { MmUnmapIoSpace(Dev->Pmgr, p->PmgrSize); Dev->Pmgr = NULL; }
}

static VOID
AvdUnload(_In_ PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);

    if (g_Avd.PowerCallbackReg) {
        ExUnregisterCallback(g_Avd.PowerCallbackReg);
        g_Avd.PowerCallbackReg = NULL;
    }
    if (g_Avd.PowerCallbackObj) {
        ObDereferenceObject(g_Avd.PowerCallbackObj);
        g_Avd.PowerCallbackObj = NULL;
    }

    ExAcquireFastMutex(&g_Avd.HwLock);
    g_Avd.Ready = FALSE;
    if (g_Avd.Powered) {
        AvdFirmwareShutdownLocked(&g_Avd);
    }
    AvdFreeTunableBlob(&g_Avd);
    ExReleaseFastMutex(&g_Avd.HwLock);

    ExAcquireFastMutex(&g_Avd.DartLock);
    AvdFreeInstFifo(&g_Avd);
    AvdDartTeardown(&g_Avd);
    ExReleaseFastMutex(&g_Avd.DartLock);

    AvdUnmapAllMmio(&g_Avd);

    UNICODE_STRING symLink;
    RtlInitUnicodeString(&symLink, APPLE_AVD_SYMLINK_NAME);
    IoDeleteSymbolicLink(&symLink);

    if (g_Avd.DeviceObject) {
        IoDeleteDevice(g_Avd.DeviceObject);
        g_Avd.DeviceObject = NULL;
    }
}

static VOID AvdApplyLpacDeviceDacl(PDEVICE_OBJECT DevObj)
{
    /* Apply a protected DACL granting SY/BA full access and AU/AC/LPAC
     * (S-1-15-2-2, ALL RESTRICTED APPLICATION PACKAGES) RW access so Chromium
     * and Edge LPAC GPU sandboxes can open \\.\AppleAvd directly without
     * relying on the limited WDM SDDL subset in IoCreateDeviceSecure. */
    SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
    SID_IDENTIFIER_AUTHORITY appPkgAuth = { { 0, 0, 0, 0, 0, 15 } };
    UCHAR sidSy[SECURITY_MAX_SID_SIZE];
    UCHAR sidBa[SECURITY_MAX_SID_SIZE];
    UCHAR sidAu[SECURITY_MAX_SID_SIZE];
    UCHAR sidAc[SECURITY_MAX_SID_SIZE];
    UCHAR sidLpac[SECURITY_MAX_SID_SIZE];
    PSID sids[5] = {
        (PSID)sidSy, (PSID)sidBa, (PSID)sidAu, (PSID)sidAc, (PSID)sidLpac
    };
    ACCESS_MASK masks[5] = {
        FILE_ALL_ACCESS,
        FILE_ALL_ACCESS,
        FILE_GENERIC_READ | FILE_GENERIC_WRITE,
        FILE_GENERIC_READ | FILE_GENERIC_WRITE,
        FILE_GENERIC_READ | FILE_GENERIC_WRITE
    };

    RtlZeroMemory(sidSy, sizeof(sidSy));
    RtlZeroMemory(sidBa, sizeof(sidBa));
    RtlZeroMemory(sidAu, sizeof(sidAu));
    RtlZeroMemory(sidAc, sizeof(sidAc));
    RtlZeroMemory(sidLpac, sizeof(sidLpac));

    if (!NT_SUCCESS(RtlInitializeSid((PSID)sidSy, &ntAuth, 1))) return;
    *RtlSubAuthoritySid((PSID)sidSy, 0) = SECURITY_LOCAL_SYSTEM_RID;

    if (!NT_SUCCESS(RtlInitializeSid((PSID)sidBa, &ntAuth, 2))) return;
    *RtlSubAuthoritySid((PSID)sidBa, 0) = SECURITY_BUILTIN_DOMAIN_RID;
    *RtlSubAuthoritySid((PSID)sidBa, 1) = DOMAIN_ALIAS_RID_ADMINS;

    if (!NT_SUCCESS(RtlInitializeSid((PSID)sidAu, &ntAuth, 1))) return;
    *RtlSubAuthoritySid((PSID)sidAu, 0) = SECURITY_AUTHENTICATED_USER_RID;

    if (!NT_SUCCESS(RtlInitializeSid((PSID)sidAc, &appPkgAuth, 2))) return;
    *RtlSubAuthoritySid((PSID)sidAc, 0) = 2u; /* SECURITY_APP_PACKAGE_BASE_RID */
    *RtlSubAuthoritySid((PSID)sidAc, 1) = 1u; /* S-1-15-2-1 (AC) */

    if (!NT_SUCCESS(RtlInitializeSid((PSID)sidLpac, &appPkgAuth, 2))) return;
    *RtlSubAuthoritySid((PSID)sidLpac, 0) = 2u; /* SECURITY_APP_PACKAGE_BASE_RID */
    *RtlSubAuthoritySid((PSID)sidLpac, 1) = 2u; /* S-1-15-2-2 (LPAC) */

    ULONG aclLen = (ULONG)sizeof(ACL);
    for (ULONG i = 0u; i < 5u; ++i) {
        aclLen += (ULONG)sizeof(ACCESS_ALLOWED_ACE) - (ULONG)sizeof(ULONG) +
                  RtlLengthSid(sids[i]);
    }
    aclLen = (aclLen + 3u) & ~3u;

    PACL dacl = (PACL)ExAllocatePool2(POOL_FLAG_PAGED, aclLen, AVD_POOL_TAG);
    if (!dacl) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleAvd: LPAC DACL allocation failed (aclLen=%lu)\n", aclLen);
        return;
    }

    SECURITY_DESCRIPTOR sd;
    NTSTATUS st = RtlCreateAcl(dacl, aclLen, ACL_REVISION);
    for (ULONG i = 0u; NT_SUCCESS(st) && i < 5u; ++i) {
        st = RtlAddAccessAllowedAce(dacl, ACL_REVISION, masks[i], sids[i]);
    }
    if (NT_SUCCESS(st))
        st = RtlCreateSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    if (NT_SUCCESS(st))
        st = RtlSetDaclSecurityDescriptor(&sd, TRUE, dacl, FALSE);
    if (NT_SUCCESS(st)) {
        sd.Control |= SE_DACL_PROTECTED;
        HANDLE hDev = NULL;
        st = ObOpenObjectByPointer(
            DevObj, OBJ_KERNEL_HANDLE, NULL, WRITE_DAC, NULL, KernelMode, &hDev);
        if (NT_SUCCESS(st)) {
            st = ZwSetSecurityObject(hDev, DACL_SECURITY_INFORMATION, &sd);
            ZwClose(hDev);
        }
    }
    if (!NT_SUCCESS(st)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleAvd: failed to apply LPAC device DACL (st=0x%08x)\n", (unsigned)st);
    }
    ExFreePoolWithTag(dacl, AVD_POOL_TAG);
}

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    UNREFERENCED_PARAMETER(RegistryPath);

    RtlZeroMemory(&g_Avd, sizeof(g_Avd));
    ExInitializeFastMutex(&g_Avd.HwLock);
    ExInitializeFastMutex(&g_Avd.DartLock);

    g_Avd.Profile = AvdSelectProfileFromAdt(&g_Avd);
    if (!g_Avd.Profile)
        return STATUS_NOT_SUPPORTED;

    /* Map MMIO apertures for the detected SoC's PMGR/PSD, dart-avd, and AVD. */
    g_Avd.Pmgr = (PUCHAR)AvdMapMmio(g_Avd.Profile->PmgrBase, g_Avd.Profile->PmgrSize);
    g_Avd.Dart = (PUCHAR)AvdMapMmio(g_Avd.Profile->DartBase, g_Avd.Profile->DartSize);
    g_Avd.Ctrl = (PUCHAR)AvdMapMmio(g_Avd.Profile->CtrlBase, g_Avd.Profile->CtrlSize);
    if (g_Avd.Profile->UseDirectHost) {
        g_Avd.WrapCtrl = (PUCHAR)AvdMapMmio(g_Avd.Profile->WrapCtrlBase, g_Avd.Profile->WrapCtrlSize);
        g_Avd.PioDma = (PUCHAR)AvdMapMmio(g_Avd.Profile->PioDmaBase, g_Avd.Profile->PioDmaSize);
        if (!g_Avd.Pmgr || !g_Avd.Dart || !g_Avd.Ctrl || !g_Avd.WrapCtrl || !g_Avd.PioDma) {
            AvdUnmapAllMmio(&g_Avd);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    } else {
        g_Avd.Code = (PUCHAR)AvdMapMmio(g_Avd.Profile->CodeBase, g_Avd.Profile->CodeSize);
        g_Avd.Sram = (PUCHAR)AvdMapMmio(g_Avd.Profile->SramBase, g_Avd.Profile->SramSize);
        g_Avd.Mbox = (PUCHAR)AvdMapMmio(g_Avd.Profile->MboxBase, g_Avd.Profile->MboxSize);
        if (!g_Avd.Pmgr || !g_Avd.Dart || !g_Avd.Code || !g_Avd.Sram || !g_Avd.Mbox || !g_Avd.Ctrl) {
            AvdUnmapAllMmio(&g_Avd);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    /* Power on AVD domain first so dart-avd and AVD registers respond. */
    NTSTATUS status = AvdPmgrPowerOn(&g_Avd);
    if (!NT_SUCCESS(status)) {
        AvdUnmapAllMmio(&g_Avd);
        return status;
    }
    g_Avd.Powered = TRUE;

    /* Initialize dart-avd and internal 12 MiB instruction FIFO. */
    status = AvdDartInit(&g_Avd);
    if (!NT_SUCCESS(status)) {
        AvdUnmapAllMmio(&g_Avd);
        return status;
    }

    status = AvdAllocInstFifo(&g_Avd);
    if (!NT_SUCCESS(status)) {
        AvdDartTeardown(&g_Avd);
        AvdUnmapAllMmio(&g_Avd);
        return status;
    }

    /* Boot AVD backend (Kopsia direct host on T8152, MIT CM3 queue FW on T6031/T8142). */
    if (g_Avd.Profile->UseDirectHost) {
        status = AvdKopsiaBootLocked(&g_Avd);
        if (!NT_SUCCESS(status)) {
            /* Keep device loaded so IOCTL_AVD_GET_CAPS can report diagnostics. */
            g_Avd.LastError = (uint32_t)status;
        }
    } else {
        status = AvdFirmwareBootLocked(&g_Avd);
        if (!NT_SUCCESS(status)) {
            status = AvdResetAndRebootLocked(&g_Avd);
            if (!NT_SUCCESS(status)) {
                /* Keep device loaded so IOCTL_AVD_GET_CAPS can report diagnostics. */
                g_Avd.LastError = (uint32_t)status;
            }
        }
    }

    UNICODE_STRING devName, symLink, sddl;
    RtlInitUnicodeString(&devName, APPLE_AVD_DEVICE_NAME);
    RtlInitUnicodeString(&symLink, APPLE_AVD_SYMLINK_NAME);
    /* Allow Authenticated Users and AppContainer (UWP/Store/sandboxed media apps) RW access. */
    RtlInitUnicodeString(&sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)(A;;GRGW;;;AC)");
    static const GUID devClassGuid = {
        0x4c9e7a21, 0x3b18, 0x4e64, { 0xa5, 0x19, 0x62, 0x84, 0x1f, 0xd0, 0x2c, 0x73 }
    };

    status = IoCreateDeviceSecure(
        DriverObject,
        0,
        &devName,
        FILE_DEVICE_APPLE_AVD,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &sddl,
        &devClassGuid,
        &g_Avd.DeviceObject);
    if (!NT_SUCCESS(status)) {
        AvdFirmwareShutdownLocked(&g_Avd);
        AvdFreeTunableBlob(&g_Avd);
        AvdFreeInstFifo(&g_Avd);
        AvdDartTeardown(&g_Avd);
        AvdUnmapAllMmio(&g_Avd);
        return status;
    }
    AvdApplyLpacDeviceDacl(g_Avd.DeviceObject);

    status = IoCreateSymbolicLink(&symLink, &devName);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(g_Avd.DeviceObject);
        g_Avd.DeviceObject = NULL;
        AvdFirmwareShutdownLocked(&g_Avd);
        AvdFreeTunableBlob(&g_Avd);
        AvdFreeInstFifo(&g_Avd);
        AvdDartTeardown(&g_Avd);
        AvdUnmapAllMmio(&g_Avd);
        return status;
    }

    DriverObject->MajorFunction[IRP_MJ_CREATE]         = AvdDispatchCreate;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP]        = AvdDispatchCleanup;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = AvdDispatchClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = AvdDispatchDeviceControl;
    DriverObject->DriverUnload                         = AvdUnload;

    /* Register \Callback\PowerState so AVD quiesces cleanly before S4/Fast Startup. */
    {
        UNICODE_STRING cbName;
        OBJECT_ATTRIBUTES cbOa;
        RtlInitUnicodeString(&cbName, L"\\Callback\\PowerState");
        InitializeObjectAttributes(&cbOa, &cbName, OBJ_CASE_INSENSITIVE, NULL, NULL);
        NTSTATUS cbSt = ExCreateCallback(&g_Avd.PowerCallbackObj, &cbOa, FALSE, TRUE);
        if (NT_SUCCESS(cbSt) && g_Avd.PowerCallbackObj) {
            g_Avd.PowerCallbackReg = ExRegisterCallback(
                g_Avd.PowerCallbackObj, AvdPowerStateCallback, &g_Avd);
            if (!g_Avd.PowerCallbackReg) {
                ObDereferenceObject(g_Avd.PowerCallbackObj);
                g_Avd.PowerCallbackObj = NULL;
            }
        } else {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleAvd: \\Callback\\PowerState unavailable (st=0x%08x)\n",
                       (unsigned)cbSt);
        }
    }

    g_Avd.DeviceObject->Flags |= DO_BUFFERED_IO;
    g_Avd.DeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

    return STATUS_SUCCESS;
}
