/* SPDX-License-Identifier: MIT */
/*
 * AppleAve.sys - Apple M5 (T8142 / Hibiscus) Hardware Video Encoder Driver.
 *
 * Non-PnP WDM ARM64 kernel driver exposing \\.\AppleAve:
 *   - Powers on the T8142 VENC PMGR domain tree (venc_sys -> venc_dma ->
 *     pipe4, pipe5, me0 -> me1)
 *   - Initializes dual T8110/T8142 AVE DARTs (ave_dart0 @ 0x281080000 and
 *     ave_dart1 @ 0x2810a0000), attaching SIDs 0 and 12 on both DARTs to a
 *     shared 3-level 42-bit translating root table (16 KiB pages, never bypass)
 *   - Maps iBoot-preloaded AppleAVE2FW __TEXT (0x100_0000_0000) and __DATA
 *     (0x100_0014_c000), snapshotting pristine __DATA for clean cold restarts
 *   - Boots the Gen-16 AVE ASC coprocessor (clearing SVE idle @ mbox+0x118),
 *     negotiates the 20 MiB IPC window and IO/IO_T2H 64-byte rings, and
 *     sends global CONFIG
 *   - Runs hardware H.264 (Baseline/Main/High) and HEVC (Main) encoding
 *     sessions via the 9003.78.0 wire layout with zero-copy user-mapped NV12
 *     input and assembled Annex-B output (SPS/PPS/VPS + HEVC slice hdr + coded)
 */

#include <ntifs.h>
#include <wdmsec.h>
#include <intrin.h>

#include "ApplePmgrCore.h"
#include "AppleDartCore.h"
#include "AppleAdtCore.h"
#include "AppleAveIoctl.h"
#include "AppleAveImage.h"

#define AVE_POOL_TAG                   'evAA'
#define AVE_MAX_ENGINES                2u
#define AVE_MAX_FABRIC_PARENTS         4u
#define AVE_MAX_CAND_PAIRS             6u
#ifndef PO_CB_SYSTEM_STATE_LOCK
#define PO_CB_SYSTEM_STATE_LOCK        3
#endif

typedef struct _AVE_COPROC_REGS {
    uint32_t Vcbar;
    uint32_t TimebaseFreq;
    uint32_t Timebase;
    uint32_t Ctrl;
    uint32_t Status;
    uint32_t BootArg;
    uint32_t KeepMappings;
} AVE_COPROC_REGS;

static const AVE_COPROC_REGS g_AveCoprocV40 = {
    .Vcbar = 0x050000u,
    .TimebaseFreq = 0x360020u,
    .Timebase = 0x378000u,
    .Ctrl = 0x600044u,
    .Status = 0x600048u,
    .BootArg = 0x600400u,
    .KeepMappings = 0x600808u,
};

static const AVE_COPROC_REGS g_AveCoproc6070 = {
    .Vcbar = 0x050000u,
    .TimebaseFreq = 0x160020u,
    .Timebase = 0x178000u,
    .Ctrl = 0x400044u,
    .Status = 0x400048u,
    .BootArg = 0x400400u,
    .KeepMappings = 0x400808u,
};

typedef struct _AVE_ENGINE_PROFILE {
    uint32_t SocId;
    uint32_t EngineIndex;
    const char *AdtNodeName;
    uint64_t PmgrBase;
    uint32_t PmgrSize;
    uint32_t FabricParentCount;
    uint32_t FabricParents[AVE_MAX_FABRIC_PARENTS];
    uint32_t PmgrDomains[6];
    uint64_t Dart0Base;
    uint64_t Dart1Base;
    uint32_t DartSize;
    uint64_t MboxBase;
    uint32_t MboxSize;
    uint32_t MboxIdleOff;
    uint64_t CoprocBase;
    uint32_t CoprocSize;
    const AVE_COPROC_REGS *Regs;
    uint64_t VcbarMask;
    BOOLEAN RestoreDataFirst;
    uint32_t LfsRefScale;
    uint64_t FallbackTextPhys;
    uint32_t FallbackTextSize;
    uint64_t FallbackDataPhys;
    uint32_t FallbackDataSize;
    uint32_t CandPairCount;
    uint32_t CandPairs[AVE_MAX_CAND_PAIRS][2];
    BOOLEAN UsePmgr2Psd;
    uint32_t PsdOffset;
} AVE_ENGINE_PROFILE;

/* T8152 (J804 / M6): single encoder, single Gen3 DART, PMGR2 PSD #51 */
static const AVE_ENGINE_PROFILE g_AveProfT8152 = {
    .SocId = 0x8152u,
    .EngineIndex = 0u,
    .AdtNodeName = "ave",
    .PmgrBase = 0x303A10000ULL,
    .PmgrSize = 0x4000u,
    .FabricParentCount = 0u,
    .FabricParents = { 0u, 0u, 0u, 0u },
    .PmgrDomains = { 0u, 0u, 0u, 0u, 0u, 0u },
    .Dart0Base = 0x283020000ULL,
    .Dart1Base = 0ULL,
    .DartSize = 0xC000u,
    .MboxBase = 0x283050000ULL,
    .MboxSize = 0x4000u,
    .MboxIdleOff = 0x118u,
    .CoprocBase = 0x281000000ULL,
    .CoprocSize = 0x7F4000u,
    .Regs = &g_AveCoprocV40,
    .VcbarMask = ~0ULL,
    .RestoreDataFirst = TRUE,
    .LfsRefScale = 2u,
    .FallbackTextPhys = 0ULL,
    .FallbackTextSize = 0u,
    .FallbackDataPhys = 0ULL,
    .FallbackDataSize = 0u,
    .CandPairCount = 6u,
    .CandPairs = {
        { 27u, 27u }, { 28u, 28u }, { 29u, 29u },
        { 30u, 30u }, { 31u, 31u }, { 29u, 27u },
    },
    .UsePmgr2Psd = TRUE,
    .PsdOffset = 0x3300u,
};

/* T8142 (J813 / M5): single encoder, ave_coproc_v40, 9003.78.0 / 26A428 */
static const AVE_ENGINE_PROFILE g_AveProfT8142 = {
    .SocId = 0x8142u,
    .EngineIndex = 0u,
    .AdtNodeName = "ave",
    .PmgrBase = 0x380700000ULL,
    .PmgrSize = 0x10000u,
    .FabricParentCount = 0u,
    .FabricParents = { 0u, 0u, 0u, 0u },
    .PmgrDomains = { 0x0298u, 0x8000u, 0x8008u, 0x8010u, 0x8018u, 0x8020u },
    .Dart0Base = 0x281080000ULL,
    .Dart1Base = 0x2810A0000ULL,
    .DartSize = 0xC000u,
    .MboxBase = 0x281050000ULL,
    .MboxSize = 0x4000u,
    .MboxIdleOff = 0x118u,
    .CoprocBase = 0x281800000ULL,
    .CoprocSize = 0x800000u,
    .Regs = &g_AveCoprocV40,
    .VcbarMask = ~0ULL,
    .RestoreDataFirst = TRUE,
    .LfsRefScale = 2u,
    .FallbackTextPhys = 0x10000C8C000ULL,
    .FallbackTextSize = 0x14C000u,
    .FallbackDataPhys = 0x10002370000ULL,
    .FallbackDataSize = 0x12C000u,
    .CandPairCount = 3u,
    .CandPairs = { { 27u, 27u }, { 27u, 25u }, { 29u, 27u } },
};

/* T6031 (J516c / M3 Max): dual encoders ave0 + ave1, ave_coproc_6070, 26B123 */
static const AVE_ENGINE_PROFILE g_AveProfT6031[2] = {
    {
        .SocId = 0x6031u,
        .EngineIndex = 0u,
        .AdtNodeName = "ave0",
        .PmgrBase = 0x292800000ULL,
        .PmgrSize = 0x1000u,
        .FabricParentCount = 4u,
        /* AFI -> AFNC0_IOA -> AFNC0_LS -> AFNC0_LW0 (enable-only) */
        .FabricParents = { 0x2b0u, 0x340u, 0x380u, 0x3d0u },
        /* VENC0_SYS -> VENC0_DMA -> PIPE4, PIPE5, ME0 -> ME1 */
        .PmgrDomains = { 0x430u, 0x498u, 0x538u, 0x540u, 0x548u, 0x638u },
        .Dart0Base = 0x285030000ULL,
        .Dart1Base = 0x285040000ULL,
        .DartSize = 0x4000u,
        .MboxBase = 0x285050000ULL,
        .MboxSize = 0x4000u,
        .MboxIdleOff = 0x38u,
        .CoprocBase = 0x285800000ULL,
        .CoprocSize = 0x800000u,
        .Regs = &g_AveCoproc6070,
        .VcbarMask = 0x000003fffffff800ULL,
        .RestoreDataFirst = TRUE,
        .LfsRefScale = 2u,
        .FallbackTextPhys = 0ULL,
        .FallbackTextSize = 0u,
        .FallbackDataPhys = 0ULL,
        .FallbackDataSize = 0u,
        .CandPairCount = 6u,
        .CandPairs = {
            { 19u, 19u }, { 18u, 18u }, { 17u, 17u },
            { 20u, 20u }, { 19u, 17u }, { 18u, 17u },
        },
    },
    {
        .SocId = 0x6031u,
        .EngineIndex = 1u,
        .AdtNodeName = "ave1",
        .PmgrBase = 0x292280000ULL,
        .PmgrSize = 0x10000u,
        .FabricParentCount = 3u,
        /* AFNC5_IOA -> AFNC5_LS -> AFNC5_LW0 (enable-only) */
        .FabricParents = { 0x198u, 0x1a8u, 0x1b8u, 0u },
        /* VENC1_SYS -> VENC1_DMA -> PIPE4, PIPE5, ME0 -> ME1 */
        .PmgrDomains = { 0x510u, 0x8000u, 0x8008u, 0x8010u, 0x8018u, 0x8020u },
        .Dart0Base = 0x3C5030000ULL,
        .Dart1Base = 0x3C5040000ULL,
        .DartSize = 0x4000u,
        .MboxBase = 0x3C5050000ULL,
        .MboxSize = 0x4000u,
        .MboxIdleOff = 0x38u,
        .CoprocBase = 0x3C5800000ULL,
        .CoprocSize = 0x800000u,
        .Regs = &g_AveCoproc6070,
        .VcbarMask = 0x000003fffffff800ULL,
        .RestoreDataFirst = TRUE,
        .LfsRefScale = 2u,
        .FallbackTextPhys = 0ULL,
        .FallbackTextSize = 0u,
        .FallbackDataPhys = 0ULL,
        .FallbackDataSize = 0u,
        .CandPairCount = 6u,
        .CandPairs = {
            { 19u, 19u }, { 18u, 18u }, { 17u, 17u },
            { 20u, 20u }, { 19u, 17u }, { 18u, 17u },
        },
    },
};

/* T6030 (J514s / M3 Pro): single encoder /arm-io/ave, ave_coproc_6070, 26B123.
 * Live ADT: PMGR 0x350700000 (IOA1=0x3a0 -> LS1=0x3a8 -> LW10=0x3b0 ->
 * VENC_SYS=0x3d0 -> VENC_DMA=0x8000 -> PIPE4/PIPE5/ME0/ME1=0x8008..0x8020),
 * dart-ave reg[0]=0x2CD030000 reg[1]=0x2CD040000, ave reg[1]=0x2CD800000 reg[2]=0x2CD050000. */
static const AVE_ENGINE_PROFILE g_AveProfT6030 = {
    .SocId = 0x6030u,
    .EngineIndex = 0u,
    .AdtNodeName = "ave",
    .PmgrBase = 0x350700000ULL,
    .PmgrSize = 0x10000u,
    .FabricParentCount = 3u,
    /* IOA1 -> LS1 -> LW10 (enable-only; always-on fabric parents) */
    .FabricParents = { 0x3a0u, 0x3a8u, 0x3b0u, 0u },
    /* VENC_SYS -> VENC_DMA -> VENC_PIPE4, VENC_PIPE5, VENC_ME0 -> VENC_ME1 */
    .PmgrDomains = { 0x3d0u, 0x8000u, 0x8008u, 0x8010u, 0x8018u, 0x8020u },
    .Dart0Base = 0x2CD030000ULL,
    .Dart1Base = 0x2CD040000ULL,
    .DartSize = 0x4000u,
    .MboxBase = 0x2CD050000ULL,
    .MboxSize = 0x4000u,
    .MboxIdleOff = 0x38u,
    .CoprocBase = 0x2CD800000ULL,
    .CoprocSize = 0x800000u,
    .Regs = &g_AveCoproc6070,
    .VcbarMask = 0x000003fffffff800ULL,
    .RestoreDataFirst = TRUE,
    .LfsRefScale = 2u,
    .FallbackTextPhys = 0ULL,
    .FallbackTextSize = 0u,
    .FallbackDataPhys = 0ULL,
    .FallbackDataSize = 0u,
    .CandPairCount = 6u,
    .CandPairs = {
        { 19u, 19u }, { 18u, 18u }, { 17u, 17u },
        { 20u, 20u }, { 19u, 17u }, { 18u, 17u },
    },
};

#define AVE_DART_SID0                  0u
#define AVE_DART_SID12                 12u
#define AVE_DART_SID_MASK              ((1u << AVE_DART_SID0) | (1u << AVE_DART_SID12))
#define AVE_TEXT_IOVA                  0x10000000000ULL

/* Dynamic IOVA arena inside the 4 GiB DART window (0x100_0040_0000..0x100_FFFF_0000) */
#define AVE_IOVA_BASE                  0x10000400000ULL
#define AVE_IOVA_SIZE                  0x000FFBF0000ULL
#define AVE_MAX_IOVA_SPANS             1024u

/* T8110/T8142 DART registers */
#define AVE_DART_PARAMS1               0x0000u
#define AVE_DART_PARAMS2               0x0004u
#define AVE_DART_PARAMS3               0x0008u
#define AVE_DART_PARAMS4               0x000cu
#define AVE_DART_TLB_CMD               0x0080u
#define AVE_DART_TLB_CMD_BUSY          (1u << 31)
#define AVE_DART_TLB_CMD_V2            (1u << 15)
#define AVE_DART_TLB_CMD_FLUSH_SID     (1u << 8)
#define AVE_DART_ERROR                 0x0100u
#define AVE_DART_ERROR_FLAG            (1u << 31)
#define AVE_DART_ERROR_ADDR_LO         0x0170u
#define AVE_DART_ERROR_ADDR_HI         0x0174u
#define AVE_DART_STREAM_ENABLE         0x0c00u
#define AVE_DART_STREAM_DISABLE        0x0c20u
#define AVE_DART_TCR_BASE              0x1000u
#define AVE_DART_TCR_TRANSLATE         (1u << 0)
#define AVE_DART_TCR_FOUR_LEVEL        (1u << 3)
#define AVE_DART_TCR_REMAP_EN          (1u << 7)
#define AVE_DART_TTBR_BASE             0x1400u
#define AVE_DART_TTBR_VALID            (1u << 0)
#define AVE_DART_V2_EXCEPTION0         0x4000u
#define AVE_DART_V2_ERR_SID_STATUS(s)  (0x4100u + 4u * (s))
#define AVE_DART_V2_ERR_ADDR_LO(s)     (0x4500u + 8u * (s))
#define AVE_DART_V2_ERR_ADDR_HI(s)     (0x4504u + 8u * (s))
#define AVE_DART_GEN3_ERR_SID_STATUS(s) (0x8000u + 0x40u * (s))
#define AVE_DART_GEN3_ERR_ADDR_LO(s)    (0x8008u + 0x40u * (s))
#define AVE_DART_GEN3_ERR_ADDR_HI(s)    (0x800cu + 0x40u * (s))

#define AVE_PAGE_SHIFT                 14u
#define AVE_PAGE_SIZE                  16384u
#define AVE_DART2_PADDR_MASK           0x0000003ffffffc00ULL
#define AVE_DART2_PADDR_SHIFT          4u

/* AVE mailbox registers */
#define AVE_MBOX_DOORBELL              0x0cu
#define AVE_MBOX_STATUS                0x10u
#define AVE_MBOX_STATUS_PENDING        (1u << 0)
#define AVE_MBOX_SCRATCH(n)            (0x18u + (n) * 4u)
#define AVE_MBOX_READY                 AVE_MBOX_SCRATCH(3u)
#define AVE_MBOX_TIME_LO               AVE_MBOX_SCRATCH(4u)
#define AVE_MBOX_TIME_HI               AVE_MBOX_SCRATCH(5u)
#define AVE_MBOX_SVE_IDLE              0x118u

/* AVE coprocessor flag/value constants */
#define AVE_COPROC_VCBAR_VALID         1ULL
#define AVE_COPROC_CTRL_RUN            (1u << 4)
#define AVE_COPROC_BOOT_ARG_VALUE      0x10000u

/* Boot & IPC constants */
#define AVE_BOOT_MAGIC                 0x08042006u
#define AVE_LOG_BYTES                  0x24000u
#define AVE_LOG_HDR_USED               0x20200u
#define AVE_LOG_HDR_BYTES              0x200u
#define AVE_LOG_RING_BYTES             0x20000u
#define AVE_IPC_BYTES                  (20u * 1024u * 1024u)
#define AVE_IPC_CHANNEL_OFF            0x4000u
#define AVE_IPC_HANDSHAKE_OFF          0x24000u
#define AVE_IPC_SHARED_OFF             0x28000u
#define AVE_IPC_SHARED_BYTES           0x10000u
#define AVE_IPC_CMD_OFF                0x40000u
#define AVE_IPC_CMD_BYTES              0x1c000u
#define AVE_IPC_SCALAR_OFF             0x5c000u
#define AVE_IPC_SCALAR_BYTES           0x100u
#define AVE_IPC_SCALAR_BUFS            16u
#define AVE_IPC_PROC_OFF               0x60000u
#define AVE_IPC_PROC_BYTES             0x10000u
#define AVE_IPC_PROC_BUFS              14u

#define AVE_BUF_CMD                    0u
#define AVE_BUF_SCALAR(i)              (1u + (i))
#define AVE_BUF_PROC(s)                (1u + AVE_IPC_SCALAR_BUFS + (s))
#define AVE_BUF_COUNT                  AVE_BUF_PROC(AVE_IPC_PROC_BUFS)

#define AVE_RING_SLOT_BYTES            64u
#define AVE_CHAN_DESC_STRIDE           0x100u

/* 9003 command opcodes */
#define AVE_OP_CONFIG                  1u
#define AVE_OP_HALT                    2u
#define AVE_OP_OPEN                    3u
#define AVE_OP_CLOSE                   4u
#define AVE_OP_START                   6u
#define AVE_OP_STOP                    7u
#define AVE_OP_PROCESS                 8u
#define AVE_OP_COMPLETE                9u
#define AVE_OP_PRIORITY                10u
#define AVE_OP_MAX                     12u

#define AVE_SESSION_UNIT               1u
#define AVE_SESSION_ARG0               0xc8u
#define AVE_SESSION_ARG1               0x36u
#define AVE_SESSION_ARG2_SETUP         0x1e0u
#define AVE_SESSION_ARG2_SETUP_SHARED  0x140u
#define AVE_SESSION_ARG2_H264          0x40u
#define AVE_SESSION_ARG2_HEVC          0x20u

#define AVE_CMD_GLOBAL_TIMEOUT_US      3000000ULL
#define AVE_CMD_SESSION_TIMEOUT_US     94400000ULL

#define AVE_META_PARAMS                0xb2a4u
#define AVE_META_SCAN_FROM             0x200u
#define AVE_SHDR_BYTES                 (256u * 0x400u)
#define AVE_SHDR_ENTRY_BYTES           0x400u
#define AVE_CODED_MIN                  0x3c000u
#define AVE_PROC_TIMESCALE             14400000ULL
#define AVE_MAX_SESSIONS               2u
#define AVE_MAX_REFS                   5u
#define AVE_TILE_BUFS                  8u

typedef struct _AVE_IOVA_SPAN {
    uint64_t Base;
    uint64_t Size;
} AVE_IOVA_SPAN;

typedef struct _AVE_PT_NODE {
    struct _AVE_PT_NODE *Next;
    uint32_t Level;
    uint32_t Key;
    volatile uint64_t *Table;
    uint64_t Phys;
} AVE_PT_NODE;

typedef struct _AVE_DMA_BUF {
    uint64_t Iova;
    uint64_t Size;      /* Logical size passed to firmware */
    uint64_t AllocSize; /* 16 KiB-rounded mapped size */
    PUCHAR Cpu;         /* Contiguous kernel VA (when mapped) */
    PVOID ContigRaw;
    SIZE_T ContigRawSize;
    PVOID *Chunks;
    ULONG ChunkCount;
    PMDL Mdl;
    PVOID UserVa;       /* Optional user-mode mapping */
} AVE_DMA_BUF;

typedef struct _AVE_RING {
    uint32_t Mode;      /* 1 = host->fw (IO), 0 = fw->host (IO_T2H) */
    uint32_t Doorbell;
    uint32_t Slots;
    uint32_t Offset;
    int32_t Consumer;
    int32_t Producer;
} AVE_RING;

typedef struct _AVE_SLOT {
    AVE_DMA_BUF Coded;
    AVE_DMA_BUF Meta;
    AVE_DMA_BUF Aux;
    AVE_DMA_BUF Extra; /* 16 KiB slot buffer for 26A428/26B123 counted layout (HEVC shdr) */
    BOOLEAN Busy;
    BOOLEAN Done;
    uint32_t FwStatus;
} AVE_SLOT;

typedef struct _AVE_SESSION {
    BOOLEAN Active;
    BOOLEAN FwOpen;
    BOOLEAN Handed;
    uint32_t Index;
    uint32_t Client;
    uint64_t Token;

    uint32_t Codec;
    uint32_t Width;
    uint32_t Height;
    uint32_t CodedW;
    uint32_t CodedH;
    uint32_t Stride;
    uint32_t InputSize;
    uint32_t Mbs;
    uint32_t FpsNum;
    uint32_t FpsDen;
    uint32_t FpsInt;
    uint32_t RcMode;
    uint32_t Bitrate;
    uint32_t LimitBytes;
    uint32_t InitialQp;
    int32_t MinQp;
    uint32_t MaxQp;
    uint32_t Profile;
    uint32_t Level;
    BOOLEAN High;
    BOOLEAN IntraOnly;
    BOOLEAN PrioritizeSpeed;
    uint32_t Gop;
    uint32_t Refs;
    uint32_t Slots;
    uint32_t CodedCap;

    uint32_t Frames;
    uint32_t NextSlot;
    int64_t CbrSurplus;
    BOOLEAN FwFills;

    /* Firmware working buffers */
    AVE_DMA_BUF Hdr;
    AVE_DMA_BUF RefA[AVE_MAX_REFS];
    AVE_DMA_BUF RefB[AVE_MAX_REFS];
    AVE_DMA_BUF RefC[AVE_MAX_REFS];
    AVE_DMA_BUF RefD[AVE_MAX_REFS];
    AVE_DMA_BUF RefE[AVE_MAX_REFS];
    AVE_DMA_BUF RefF[AVE_MAX_REFS];
    AVE_DMA_BUF Mb;
    AVE_DMA_BUF MbExtra[2];
    AVE_DMA_BUF RowA;
    AVE_DMA_BUF RowB;
    AVE_DMA_BUF Fixed;
    AVE_DMA_BUF Tile[AVE_TILE_BUFS];
    AVE_DMA_BUF TileAux[AVE_TILE_BUFS];
    AVE_DMA_BUF HevcExtra[2];
    AVE_SLOT Slot[AVE_MAX_SLOTS_ALL];

    /* Caller-mapped zero-copy NV12 input & Annex-B output */
    AVE_DMA_BUF InputBuf;
    AVE_DMA_BUF OutputBuf;
} AVE_SESSION;

typedef struct _AVE_DEVICE_STATE AVE_DEVICE_STATE;

typedef struct _AVE_HANDLE_CTX {
    FAST_MUTEX Lock;
    AVE_DEVICE_STATE *Eng;
    AVE_SESSION *Sess;
} AVE_HANDLE_CTX;

typedef struct _AVE_DEV_EXT {
    BOOLEAN Pinned;
    uint32_t EngineIdx;
} AVE_DEV_EXT;

struct _AVE_DEVICE_STATE {
    const AVE_ENGINE_PROFILE *Prof;
    FAST_MUTEX HwLock;
    FAST_MUTEX DartLock;

    /* Mapped MMIO apertures */
    PUCHAR Pmgr;
    PUCHAR Pmgr0;
    PUCHAR PmgrSub;
    PUCHAR Dart0;
    PUCHAR Dart1;
    PUCHAR Mbox;
    PUCHAR Coproc;

    /* Preloaded firmware segments */
    uint64_t TextPhys;
    uint32_t TextSize;
    uint64_t DataPhys;
    uint32_t DataSize;
    uint32_t TextCrc32;
    uint32_t DataCrc32;
    PUCHAR DataPristine;
    BOOLEAN DataDirty;

    /* DART geometry & page tables */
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
    AVE_PT_NODE *PtNodes;

    /* IOVA arena */
    AVE_IOVA_SPAN FreeSpans[AVE_MAX_IOVA_SPANS];
    uint32_t FreeSpanCount;

    /* Firmware persistent DMA allocations */
    AVE_DMA_BUF Ipc;
    AVE_DMA_BUF BootCfg;
    AVE_DMA_BUF Log;
    AVE_DMA_BUF Heap;

    /* Firmware runtime state */
    BOOLEAN Powered;
    BOOLEAN Ready;
    BOOLEAN Verified;
    BOOLEAN Suspended;
    BOOLEAN ColdSuspended;
    uint32_t FwState;
    uint32_t LayoutId;
    uint32_t BootStage;
    uint32_t BootDeviceId;
    uint32_t DeviceType;
    uint32_t Hello[4];
    uint32_t BootArgAfter;
    uint64_t Vcbar;
    uint64_t IpcFwBase;
    uint32_t ChannelBytes;
    AVE_RING RingIo;
    AVE_RING RingT2h;

    uint32_t NextClient;
    uint32_t Unacked;
    uint32_t Want[AVE_OP_MAX];
    uint32_t ScalarNext;
    NTSTATUS ReplyErr;
    uint32_t LastReplyOp;
    uint32_t LastReplyStatus;

    AVE_SESSION *Sessions[AVE_MAX_SESSIONS];
    uint32_t ActiveSessions;

    uint32_t LastError;
    uint32_t LastDartError;
    uint64_t LastDartFaultAddr;
    uint64_t FramesEncoded;
    uint64_t EncodeErrors;
    uint64_t ColdBoots;
    uint8_t MsgBuf[4096];
};

typedef struct _AVE_ADT_SEG_INFO {
    BOOLEAN Preloaded;
    uint64_t TextPhys;
    uint32_t TextSize;
    uint64_t DataPhys;
    uint32_t DataSize;
} AVE_ADT_SEG_INFO;

typedef struct _AVE_MANAGER {
    uint32_t SocId;
    uint32_t EngineCount;
    AVE_DEVICE_STATE *Engines[AVE_MAX_ENGINES];
    PDEVICE_OBJECT DevAuto;
    PDEVICE_OBJECT DevEngine[AVE_MAX_ENGINES];
    BOOLEAN SymAutoCreated;
    BOOLEAN SymEngineCreated[AVE_MAX_ENGINES];
    PCALLBACK_OBJECT PowerCallbackObj;
    PVOID PowerCallbackReg;
} AVE_MANAGER;

static AVE_MANAGER g_AveMgr;

/* --------------------------------------------------------- Low-Level Helpers */

static __forceinline uint32_t
AveRead32(_In_ PUCHAR Base, _In_ uint32_t Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __forceinline void
AveWrite32(_In_ PUCHAR Base, _In_ uint32_t Off, _In_ uint32_t Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

static __forceinline uint64_t
AveRead64(_In_ PUCHAR Base, _In_ uint32_t Off)
{
    uint32_t lo = READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
    uint32_t hi = READ_REGISTER_ULONG((volatile ULONG *)(Base + Off + 4u));
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

static __forceinline void
AvePut32(_Out_writes_bytes_(4) uint8_t *P, _In_ uint32_t V)
{
    P[0] = (uint8_t)(V & 0xffu);
    P[1] = (uint8_t)((V >> 8) & 0xffu);
    P[2] = (uint8_t)((V >> 16) & 0xffu);
    P[3] = (uint8_t)((V >> 24) & 0xffu);
}

static __forceinline void
AvePut64(_Out_writes_bytes_(8) uint8_t *P, _In_ uint64_t V)
{
    AvePut32(P, (uint32_t)(V & 0xffffffffULL));
    AvePut32(P + 4, (uint32_t)(V >> 32));
}

static __forceinline uint16_t
AveGet16(_In_reads_bytes_(2) const uint8_t *P)
{
    return (uint16_t)P[0] | ((uint16_t)P[1] << 8);
}

static __forceinline uint32_t
AveGet32(_In_reads_bytes_(4) const uint8_t *P)
{
    return (uint32_t)P[0] | ((uint32_t)P[1] << 8) |
           ((uint32_t)P[2] << 16) | ((uint32_t)P[3] << 24);
}

static __forceinline uint64_t
AveGet64(_In_reads_bytes_(8) const uint8_t *P)
{
    return (uint64_t)AveGet32(P) | ((uint64_t)AveGet32(P + 4) << 32);
}

static __forceinline uint32_t
AveAlignUp32(_In_ uint32_t V, _In_ uint32_t A)
{
    return (V + A - 1u) & ~(A - 1u);
}

static __forceinline uint64_t
AveAlignUp64(_In_ uint64_t V, _In_ uint64_t A)
{
    return (V + A - 1ULL) & ~(A - 1ULL);
}

static __forceinline uint32_t
AveDivUp32(_In_ uint32_t V, _In_ uint32_t D)
{
    return (V + D - 1u) / D;
}

static __forceinline uint32_t
AveRoundUpPow2(_In_ uint32_t V)
{
    if (V <= 1u)
        return 1u;
    V--;
    V |= V >> 1;
    V |= V >> 2;
    V |= V >> 4;
    V |= V >> 8;
    V |= V >> 16;
    return V + 1u;
}

static void
AveDelayMs(_In_ uint32_t Ms)
{
    LARGE_INTEGER interval;
    interval.QuadPart = -(LONGLONG)Ms * 10000LL;
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static uint64_t
AveNowUs(void)
{
    LARGE_INTEGER freq;
    LARGE_INTEGER cnt = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart <= 0)
        return 0ULL;
    uint64_t c = (uint64_t)cnt.QuadPart;
    uint64_t f = (uint64_t)freq.QuadPart;
    return (c / f) * 1000000ULL + ((c % f) * 1000000ULL) / f;
}

static uint32_t
AveCrc32(_In_reads_bytes_(Len) const uint8_t *Data, _In_ size_t Len)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < Len; ++i) {
        crc ^= (uint32_t)Data[i];
        for (uint32_t b = 0; b < 8u; ++b)
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xedb88320u) : (crc >> 1);
    }
    return crc ^ 0xffffffffu;
}

/* Pure integer IEEE-754 double encoder for positive num/den (no FP regs). */
static uint64_t
AveF64(_In_ uint64_t Num, _In_ uint64_t Den)
{
    if (Num == 0ULL || Den == 0ULL)
        return 0ULL;
    int32_t exp = 0;
    while (Num >= (Den << 1)) {
        Den <<= 1;
        exp++;
    }
    while (Num < Den) {
        Num <<= 1;
        exp--;
    }
    uint64_t mant = 0ULL;
    uint64_t rem = Num;
    for (uint32_t i = 0; i < 53u; ++i) {
        mant <<= 1;
        if (rem >= Den) {
            mant |= 1ULL;
            rem -= Den;
        }
        rem <<= 1;
    }
    return ((uint64_t)(exp + 1023) << 52) | (mant & ((1ULL << 52) - 1ULL));
}

#define AVE_F64_NEG (1ULL << 63)

/* --------------------------------------------------------- Live EL2 ADT Parser */

#define AVE_J804_MEDIA_CAPS_CALL 0x4A384D4544434150ULL /* "J8MEDCAP" */
#define AVE_J804_MEDIA_CAPS_ACK  0x4A384D45444F4BULL   /* "J8MEDOK\0" */
#define AVE_J804_MEDIA_CAP_AVE   (1ULL << 6)
#define AVE_J804_HANDOFF_PA      0xF7003C000ULL
#define AVE_J804_HANDOFF_SIZE    0x4000u
#define AVE_J804_HANDOFF_MAGIC   0x4556384Au /* "J8VE" */
#define AVE_J804_TLBI_CALL       0x415645544C420001ULL /* "AVETLB\0\1" */
#define AVE_J804_TLBI_ACK        0x415645544C424F4BULL /* "AVETLBOK" */

#pragma pack(push, 1)
typedef struct _AVE_J804_HANDOFF {
    uint32_t Magic;
    uint32_t Version;
    uint32_t ChipId;
    uint32_t Flags;
    uint64_t TextPhys;
    uint64_t TextIova;
    uint32_t TextSize;
    uint32_t TextCrc32;
    uint64_t DataPhys;
    uint64_t DataIova;
    uint32_t DataSize;
    uint32_t Reserved0;
    uint64_t PsdPa;
    uint64_t DartPa;
    uint64_t MboxPa;
    uint64_t CoprocPa;
    uint32_t CoprocSize;
    uint32_t Reserved1;
    uint64_t CodecPa;
    uint64_t TlbiHvcCall;
} AVE_J804_HANDOFF;
#pragma pack(pop)

static BOOLEAN
AveQueryJ804MediaCap(VOID)
{
#if defined(_M_ARM64) && defined(__clang__)
    register ULONGLONG x0 __asm__("x0") = AVE_J804_MEDIA_CAPS_CALL;
    register ULONGLONG x1 __asm__("x1") = 0ULL;
    __asm__ __volatile__("hvc #0" : "+r"(x0), "+r"(x1) : : "x2", "x3", "memory");
    return (x0 == AVE_J804_MEDIA_CAPS_ACK && (x1 & AVE_J804_MEDIA_CAP_AVE) != 0ULL)
               ? TRUE : FALSE;
#else
    return FALSE;
#endif
}

static void
AveInvokeGen3TlbiHvc(_In_ uint32_t Sid)
{
#if defined(_M_ARM64) && defined(__clang__)
    register ULONGLONG x0 __asm__("x0") = AVE_J804_TLBI_CALL;
    register ULONGLONG x1 __asm__("x1") = (ULONGLONG)Sid;
    __asm__ __volatile__("hvc #0" : "+r"(x0), "+r"(x1) : : "x2", "x3", "memory");
    (void)x0;
    (void)x1;
#else
    UNREFERENCED_PARAMETER(Sid);
#endif
}

static BOOLEAN
AveReadJ804Handoff(_Out_ AVE_J804_HANDOFF *Out)
{
    RtlZeroMemory(Out, sizeof(*Out));
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)AVE_J804_HANDOFF_PA;
    PVOID va = MmMapIoSpaceEx(pa, AVE_J804_HANDOFF_SIZE, PAGE_READONLY);
    if (!va)
        return FALSE;
    RtlCopyMemory(Out, va, sizeof(*Out));
    MmUnmapIoSpace(va, AVE_J804_HANDOFF_SIZE);
    return (Out->Magic == AVE_J804_HANDOFF_MAGIC && Out->Version >= 1u &&
            Out->TextPhys != 0ULL && Out->TextSize != 0u &&
            Out->DataPhys != 0ULL && Out->DataSize != 0u)
               ? TRUE : FALSE;
}

static uint32_t
AveDetectSocFromAdt(VOID)
{
    if (AveQueryJ804MediaCap())
        return 0x8152u;

    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;
    const uint8_t *adt = (const uint8_t *)MmMapIoSpace(pa, APPLE_ADT_PROBE_BYTES, MmCached);
    if (!adt)
        return 0u;

    uint32_t soc = AppleAdtDetectChipId(adt, APPLE_ADT_PROBE_BYTES);
    MmUnmapIoSpace((PVOID)adt, APPLE_ADT_PROBE_BYTES);
    if (soc == 0x6034u)
        soc = 0x6031u;
    if (soc != 0x6030u && soc != 0x6031u && soc != 0x8142u)
        return 0u;
    return soc;
}

static BOOLEAN
AveLookupAdtSegments(_In_ uint32_t SocId,
                     _In_z_ const char *NodeName,
                     _Out_ AVE_ADT_SEG_INFO *OutInfo)
{
    RtlZeroMemory(OutInfo, sizeof(*OutInfo));
    uint32_t mapBytes = AppleAdtMapBytesForChip(SocId);
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;
    const uint8_t *adt = (const uint8_t *)MmMapIoSpace(pa, mapBytes, MmCached);
    if (!adt)
        return FALSE;

    APPLE_ADT_SEG textSeg, dataSeg;
    int found = AppleAdtFindArmIoSegments(adt, mapBytes, NodeName, 1, &textSeg, &dataSeg);
    MmUnmapIoSpace((PVOID)adt, mapBytes);
    if (!found)
        return FALSE;

    OutInfo->Preloaded = TRUE;
    OutInfo->TextPhys = textSeg.Phys;
    OutInfo->TextSize = textSeg.Size;
    OutInfo->DataPhys = dataSeg.Phys;
    OutInfo->DataSize = dataSeg.Size;
    return TRUE;
}

/* --------------------------------------------------------- PMGR (VENC Tree) */

static NTSTATUS
AvePmgrSetMode(_Inout_ AVE_DEVICE_STATE *Dev, _In_ uint32_t Off, _In_ uint8_t Mode)
{
    uint32_t old = AveRead32(Dev->Pmgr, Off);
    uint32_t next = apple_pmgr_set_mode_value(old, Mode);
    AveWrite32(Dev->Pmgr, Off, next);
    for (uint32_t t = 0; t < APPLE_PMGR_POLL_TIMEOUT; ++t) {
        if (apple_pmgr_mode_reached(AveRead32(Dev->Pmgr, Off), Mode))
            return STATUS_SUCCESS;
        KeStallExecutionProcessor(1);
    }
    return STATUS_DEVICE_POWER_FAILURE;
}

static NTSTATUS
AvePmgr2PsdSetState(_Inout_ AVE_DEVICE_STATE *Dev, _In_ uint32_t TargetState)
{
    uint32_t base = Dev->Prof->PsdOffset;
    if (AveRead32(Dev->Pmgr, base + 0x80u) == TargetState)
        return STATUS_SUCCESS;
    AveWrite32(Dev->Pmgr, base + 0x90u, TargetState);
    for (uint32_t ms = 0; ms < 1000u; ++ms) {
        if ((AveRead32(Dev->Pmgr, base + 0xBCu) & 1u) != 0u &&
            AveRead32(Dev->Pmgr, base + 0x80u) == TargetState)
            return STATUS_SUCCESS;
        if (ms < 5u)
            KeStallExecutionProcessor(200);
        else
            AveDelayMs(1u);
    }
    return STATUS_DEVICE_POWER_FAILURE;
}

static NTSTATUS
AvePmgrSetModeAt(_In_ PUCHAR Base, _In_ uint32_t Off, _In_ uint8_t Mode)
{
    uint32_t old = AveRead32(Base, Off);
    uint32_t next = apple_pmgr_set_mode_value(old, Mode);
    AveWrite32(Base, Off, next);
    for (uint32_t t = 0; t < APPLE_PMGR_POLL_TIMEOUT; ++t) {
        if (apple_pmgr_mode_reached(AveRead32(Base, Off), Mode))
            return STATUS_SUCCESS;
        KeStallExecutionProcessor(1);
    }
    return STATUS_DEVICE_POWER_FAILURE;
}

static NTSTATUS
AvePmgrPowerOn(_Inout_ AVE_DEVICE_STATE *Dev)
{
    if (Dev->Prof->UsePmgr2Psd) {
        NTSTATUS st = AvePmgr2PsdSetState(Dev, 2u);
        if (!NT_SUCCESS(st))
            return st;
        /* T8152 VENC domains under PSD #51: VENC_SYS (0x300700760), VENC_HME (0x300700a20),
         * and VENC_FE/ME/MD_INTRA/MD_INTER (0x300708000+0x00/20/40/60). */
        if (Dev->Pmgr0) {
            st = AvePmgrSetModeAt(Dev->Pmgr0, 0x0A20u, APPLE_PMGR_PS_ACTIVE);
            if (!NT_SUCCESS(st))
                return st;
        }
        if (Dev->PmgrSub) {
            static const uint32_t kSubOffs[4] = { 0x00u, 0x20u, 0x40u, 0x60u };
            for (uint32_t i = 0; i < 4u; ++i) {
                st = AvePmgrSetModeAt(Dev->PmgrSub, kSubOffs[i], APPLE_PMGR_PS_ACTIVE);
                if (!NT_SUCCESS(st))
                    return st;
            }
        }
        KeStallExecutionProcessor(100);
        Dev->Powered = TRUE;
        return STATUS_SUCCESS;
    }
    for (uint32_t i = 0; i < Dev->Prof->FabricParentCount; ++i) {
        NTSTATUS st = AvePmgrSetMode(Dev, Dev->Prof->FabricParents[i], APPLE_PMGR_PS_ACTIVE);
        if (!NT_SUCCESS(st))
            return st;
    }
    for (uint32_t i = 0; i < 6u; ++i) {
        NTSTATUS st = AvePmgrSetMode(Dev, Dev->Prof->PmgrDomains[i], APPLE_PMGR_PS_ACTIVE);
        if (!NT_SUCCESS(st))
            return st;
    }
    KeStallExecutionProcessor(100);
    Dev->Powered = TRUE;
    return STATUS_SUCCESS;
}

static void
AvePmgrPowerOff(_Inout_ AVE_DEVICE_STATE *Dev)
{
    if (Dev->Prof->UsePmgr2Psd) {
        if (Dev->PmgrSub) {
            static const uint32_t kSubOffs[4] = { 0x60u, 0x40u, 0x20u, 0x00u };
            for (uint32_t i = 0; i < 4u; ++i)
                (void)AvePmgrSetModeAt(Dev->PmgrSub, kSubOffs[i], APPLE_PMGR_PS_PWRGATE);
        }
        if (Dev->Pmgr0)
            (void)AvePmgrSetModeAt(Dev->Pmgr0, 0x0A20u, APPLE_PMGR_PS_PWRGATE);
        /* Cycle PSD #51 off for a clean ASC cold reset, rolling back to 2u on timeout
         * so an off request is never left latched. */
        if (!NT_SUCCESS(AvePmgr2PsdSetState(Dev, 6u))) {
            (void)AvePmgr2PsdSetState(Dev, 2u);
        } else {
            Dev->Powered = FALSE;
        }
        KeStallExecutionProcessor(2000);
        return;
    }
    Dev->Powered = FALSE;
    /* Never power-gate shared fabric parents; only power-cycle dedicated VENC domains. */
    for (int i = 5; i >= 0; --i) {
        (void)AvePmgrSetMode(Dev, Dev->Prof->PmgrDomains[i], APPLE_PMGR_PS_PWRGATE);
    }
    KeStallExecutionProcessor(2000);
}

/* --------------------------------------------------------- IOVA Allocator */

static void
AveIovaInit(_Inout_ AVE_DEVICE_STATE *Dev)
{
    Dev->FreeSpans[0].Base = AVE_IOVA_BASE;
    Dev->FreeSpans[0].Size = AVE_IOVA_SIZE;
    Dev->FreeSpanCount = 1u;
}

static NTSTATUS
AveIovaAllocLocked(_Inout_ AVE_DEVICE_STATE *Dev, _In_ uint64_t Size, _Out_ uint64_t *OutIova)
{
    *OutIova = 0ULL;
    if (Size == 0ULL || (Size & (AVE_PAGE_SIZE - 1ULL)) != 0ULL)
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

static void
AveIovaFreeLocked(_Inout_ AVE_DEVICE_STATE *Dev, _In_ uint64_t Iova, _In_ uint64_t Size)
{
    if (Size == 0ULL || Iova < AVE_IOVA_BASE)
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
    } else if (Dev->FreeSpanCount < AVE_MAX_IOVA_SPANS) {
        for (uint32_t j = Dev->FreeSpanCount; j > pos; --j)
            Dev->FreeSpans[j] = Dev->FreeSpans[j - 1u];
        Dev->FreeSpans[pos].Base = Iova;
        Dev->FreeSpans[pos].Size = Size;
        Dev->FreeSpanCount++;
    }
}

/* --------------------------------------------------------- Dual T8110/T8142 DARTs */

static __forceinline uint64_t
AveDartTableDesc(_In_ uint64_t Phys)
{
    return ((Phys >> AVE_DART2_PADDR_SHIFT) & AVE_DART2_PADDR_MASK) | 1ULL;
}

static void
AveDartFlushOne(_In_ PUCHAR Dart, _In_ uint32_t Version)
{
    static const uint32_t sids[2] = { AVE_DART_SID0, AVE_DART_SID12 };
    uint32_t v2Flag = (Version >= 0x0202u) ? AVE_DART_TLB_CMD_V2 : 0u;
    for (uint32_t k = 0; k < 2u; ++k) {
        for (uint32_t t = 0; t < 2000u; ++t) {
            if ((AveRead32(Dart, AVE_DART_TLB_CMD) & AVE_DART_TLB_CMD_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
        AveWrite32(Dart, AVE_DART_TLB_CMD, AVE_DART_TLB_CMD_FLUSH_SID | v2Flag | sids[k]);
        for (uint32_t t = 0; t < 2000u; ++t) {
            if ((AveRead32(Dart, AVE_DART_TLB_CMD) & AVE_DART_TLB_CMD_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
    }
}

static void
AveDartFlushAllLocked(_Inout_ AVE_DEVICE_STATE *Dev)
{
    if (!Dev->Powered)
        return;
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    if (Dev->DartVersion >= 0x0300u) {
        /* Gen3 DART (T8152): +0x80 is translation query, not TLBI; use EL2 TLBI HVC for all 16 SIDs. */
        AveInvokeGen3TlbiHvc(0xFFFFu);
        return;
    }
    if (Dev->Dart0)
        AveDartFlushOne(Dev->Dart0, Dev->DartVersion);
    if (Dev->Dart1)
        AveDartFlushOne(Dev->Dart1, Dev->DartVersion);
}

static void
AveDartCaptureOne(_In_ PUCHAR Dart, _In_ uint32_t Version, _In_ uint32_t DartIdx,
                  _Inout_ AVE_DEVICE_STATE *Dev,
                  _Out_ uint32_t *OutErr, _Out_ uint64_t *OutAddr)
{
    uint32_t err = AveRead32(Dart, AVE_DART_ERROR);
    if ((err & AVE_DART_ERROR_FLAG) != 0u) {
        uint64_t lo = AveRead32(Dart, AVE_DART_ERROR_ADDR_LO);
        uint64_t hi = AveRead32(Dart, AVE_DART_ERROR_ADDR_HI);
        *OutErr = err | (DartIdx << 28);
        *OutAddr = lo | (hi << 32);
        AveWrite32(Dart, AVE_DART_ERROR, err);
        Dev->LastDartError = *OutErr;
        Dev->LastDartFaultAddr = *OutAddr;
        return;
    }
    if (Version >= 0x0202u) {
        uint32_t pending = AveRead32(Dart, AVE_DART_V2_EXCEPTION0);
        if (pending != 0u) {
            uint32_t maxSid = (Version >= 0x0300u) ? 16u : 32u;
            for (uint32_t sid = 0; sid < maxSid; ++sid) {
                if ((pending & (1u << sid)) == 0u)
                    continue;
                uint32_t st = 0u;
                uint64_t lo = 0ULL;
                uint64_t hi = 0ULL;
                uint32_t stOff = 0u;
                if (Version >= 0x0300u) {
                    /* Probe Gen3 per-SID exception banks in order of known strides. */
                    static const uint32_t kStrides[3] = { 0x40u, 0x100u, 0x400u };
                    uint32_t v2Off = AVE_DART_V2_ERR_SID_STATUS(sid);
                    uint32_t v2St = AveRead32(Dart, v2Off);
                    if (v2St != 0u) {
                        st = v2St;
                        stOff = v2Off;
                        lo = AveRead32(Dart, AVE_DART_V2_ERR_ADDR_LO(sid));
                        hi = AveRead32(Dart, AVE_DART_V2_ERR_ADDR_HI(sid));
                    } else {
                        for (uint32_t k = 0; k < 3u; ++k) {
                            uint32_t base = 0x8000u + kStrides[k] * sid;
                            if (base + 0x10u > 0xC000u)
                                continue;
                            uint32_t g3St = AveRead32(Dart, base);
                            if (g3St != 0u) {
                                st = g3St;
                                stOff = base;
                                lo = AveRead32(Dart, base + 0x08u);
                                hi = AveRead32(Dart, base + 0x0cu);
                                break;
                            }
                        }
                    }
                    if (st == 0u)
                        continue;
                } else {
                    stOff = AVE_DART_V2_ERR_SID_STATUS(sid);
                    st = AveRead32(Dart, stOff);
                    lo = AveRead32(Dart, AVE_DART_V2_ERR_ADDR_LO(sid));
                    hi = AveRead32(Dart, AVE_DART_V2_ERR_ADDR_HI(sid));
                }
                *OutErr = (st & 0x00ffffffu) | (sid << 24) | (DartIdx << 30) | 0x80000000u;
                *OutAddr = lo | (hi << 32);
                AveWrite32(Dart, stOff, st);
                Dev->LastDartError = *OutErr;
                Dev->LastDartFaultAddr = *OutAddr;
                return;
            }
            /* Fallback: report raw +0x4000 pending mask and clear it */
            *OutErr = (pending & 0x00ffffffu) | (DartIdx << 30) | 0x80000000u;
            *OutAddr = AveRead32(Dart, 0x4060u);
            AveWrite32(Dart, AVE_DART_V2_EXCEPTION0, pending);
            Dev->LastDartError = *OutErr;
            Dev->LastDartFaultAddr = *OutAddr;
            return;
        }
    }
}

static void
AveDartCaptureFault(_Inout_ AVE_DEVICE_STATE *Dev, _Out_ uint32_t *OutErr, _Out_ uint64_t *OutAddr)
{
    *OutErr = 0u;
    *OutAddr = 0ULL;
    if (!Dev->Powered)
        return;
    if (Dev->Dart0)
        AveDartCaptureOne(Dev->Dart0, Dev->DartVersion, 0u, Dev, OutErr, OutAddr);
    if (*OutErr == 0u && Dev->Dart1)
        AveDartCaptureOne(Dev->Dart1, Dev->DartVersion, 1u, Dev, OutErr, OutAddr);
}

static NTSTATUS
AveDartAllocTableLocked(_Inout_ AVE_DEVICE_STATE *Dev,
                        _In_ uint32_t Level,
                        _In_ uint32_t Key,
                        _Out_ volatile uint64_t **OutTable,
                        _Out_ uint64_t *OutPhys)
{
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = AVE_PAGE_SIZE;

    PVOID mem = MmAllocateContiguousMemorySpecifyCache(
        AVE_PAGE_SIZE, low, high, boundary, MmNonCached);
    if (!mem)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(mem, AVE_PAGE_SIZE);
    PHYSICAL_ADDRESS phys = MmGetPhysicalAddress(mem);

    AVE_PT_NODE *node = (AVE_PT_NODE *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(AVE_PT_NODE), AVE_POOL_TAG);
    if (!node) {
        MmFreeContiguousMemorySpecifyCache(mem, AVE_PAGE_SIZE, MmNonCached);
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
AveDartFindNodeLocked(_In_ AVE_DEVICE_STATE *Dev, _In_ uint32_t Level, _In_ uint32_t Key)
{
    for (AVE_PT_NODE *n = Dev->PtNodes; n != NULL; n = n->Next) {
        if (n->Level == Level && n->Key == Key)
            return n->Table;
    }
    return NULL;
}

static NTSTATUS
AveDartGetLeafTableLocked(_Inout_ AVE_DEVICE_STATE *Dev,
                          _In_ uint64_t Iova,
                          _In_ BOOLEAN Create,
                          _Out_ volatile uint64_t **OutL2)
{
    *OutL2 = NULL;
    uint32_t l0Idx = (uint32_t)((Iova >> 36) & 0x7ffu);
    uint32_t l1Idx = (uint32_t)((Iova >> 25) & 0x7ffu);
    volatile uint64_t *l1Table = Dev->DartRoot;

    if (Dev->DartFourLevel) {
        l1Table = AveDartFindNodeLocked(Dev, 1u, l0Idx);
        if (!l1Table) {
            if (!Create)
                return STATUS_NOT_FOUND;
            uint64_t l1Phys = 0;
            NTSTATUS st = AveDartAllocTableLocked(Dev, 1u, l0Idx, &l1Table, &l1Phys);
            if (!NT_SUCCESS(st))
                return st;
            KeMemoryBarrier();
            Dev->DartRoot[l0Idx] = AveDartTableDesc(l1Phys);
            KeMemoryBarrier();
        }
    } else if (l0Idx != 0u) {
        return STATUS_INVALID_ADDRESS;
    }

    uint32_t l2Key = (l0Idx << 11) | l1Idx;
    volatile uint64_t *l2Table = AveDartFindNodeLocked(Dev, 2u, l2Key);
    if (!l2Table) {
        if (!Create)
            return STATUS_NOT_FOUND;
        uint64_t l2Phys = 0;
        NTSTATUS st = AveDartAllocTableLocked(Dev, 2u, l2Key, &l2Table, &l2Phys);
        if (!NT_SUCCESS(st))
            return st;
        KeMemoryBarrier();
        l1Table[l1Idx] = AveDartTableDesc(l2Phys);
        KeMemoryBarrier();
    }

    *OutL2 = l2Table;
    return STATUS_SUCCESS;
}

static NTSTATUS
AveDartMapContigLocked(_Inout_ AVE_DEVICE_STATE *Dev,
                       _In_ uint64_t Iova,
                       _In_ uint64_t Phys,
                       _In_ uint64_t Size)
{
    if ((Iova & (AVE_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Phys & (AVE_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Size & (AVE_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_INVALID_PARAMETER;

    uint32_t pageCount = (uint32_t)(Size >> AVE_PAGE_SHIFT);
    for (uint32_t i = 0; i < pageCount; ++i) {
        uint64_t curIova = Iova + ((uint64_t)i << AVE_PAGE_SHIFT);
        uint64_t curPhys = Phys + ((uint64_t)i << AVE_PAGE_SHIFT);
        volatile uint64_t *l2 = NULL;
        NTSTATUS st = AveDartGetLeafTableLocked(Dev, curIova, TRUE, &l2);
        if (!NT_SUCCESS(st))
            return st;
        uint64_t pte = 0ULL;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, curPhys, 0ULL, &pte) != NTASI_DART_OK)
            return STATUS_INVALID_ADDRESS;
        l2[(curIova >> AVE_PAGE_SHIFT) & 0x7ffu] = pte;
    }
    AveDartFlushAllLocked(Dev);
    return STATUS_SUCCESS;
}

static NTSTATUS
AveDartMapPagesLocked(_Inout_ AVE_DEVICE_STATE *Dev,
                      _In_ uint64_t Iova,
                      _In_reads_(PageCount) const uint64_t *PhysArr,
                      _In_ uint32_t PageCount)
{
    for (uint32_t i = 0; i < PageCount; ++i) {
        uint64_t curIova = Iova + ((uint64_t)i << AVE_PAGE_SHIFT);
        volatile uint64_t *l2 = NULL;
        NTSTATUS st = AveDartGetLeafTableLocked(Dev, curIova, TRUE, &l2);
        if (!NT_SUCCESS(st))
            return st;
        uint64_t pte = 0ULL;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, PhysArr[i], 0ULL, &pte) != NTASI_DART_OK)
            return STATUS_INVALID_ADDRESS;
        l2[(curIova >> AVE_PAGE_SHIFT) & 0x7ffu] = pte;
    }
    AveDartFlushAllLocked(Dev);
    return STATUS_SUCCESS;
}

static void
AveDartUnmapLocked(_Inout_ AVE_DEVICE_STATE *Dev, _In_ uint64_t Iova, _In_ uint64_t Size)
{
    if (!Dev->DartRoot || Size == 0ULL)
        return;
    uint32_t pageCount = (uint32_t)(Size >> AVE_PAGE_SHIFT);
    for (uint32_t i = 0; i < pageCount; ++i) {
        uint64_t curIova = Iova + ((uint64_t)i << AVE_PAGE_SHIFT);
        volatile uint64_t *l2 = NULL;
        if (NT_SUCCESS(AveDartGetLeafTableLocked(Dev, curIova, FALSE, &l2)))
            l2[(curIova >> AVE_PAGE_SHIFT) & 0x7ffu] = 0ULL;
    }
    AveDartFlushAllLocked(Dev);
}

static void
AveDartProgramOne(_In_ PUCHAR Dart, _In_ uint32_t NumSids,
                  _In_ uint64_t RootPhys, _In_ BOOLEAN FourLevel,
                  _In_ BOOLEAN DisableFirst, _In_ BOOLEAN AllSids)
{
    static const uint32_t sids[2] = { AVE_DART_SID0, AVE_DART_SID12 };
    uint32_t ttbr = (uint32_t)((RootPhys >> AVE_PAGE_SHIFT) << 2) | AVE_DART_TTBR_VALID;
    uint32_t tcr = AVE_DART_TCR_TRANSLATE | (FourLevel ? AVE_DART_TCR_FOUR_LEVEL : 0u);

    if (DisableFirst) {
        /* Disable ALL streams (including iBoot bypass SIDs such as 12 & 15) and clear TCR/TTBR. */
        uint32_t banks = (NumSids + 31u) / 32u;
        if (banks == 0u) banks = 1u;
        if (banks > 8u) banks = 8u;
        for (uint32_t b = 0; b < banks; ++b)
            AveWrite32(Dart, AVE_DART_STREAM_DISABLE + b * 4u, 0xffffffffu);
        KeMemoryBarrier();
        for (uint32_t sid = 0; sid < NumSids; ++sid) {
            AveWrite32(Dart, AVE_DART_TCR_BASE + sid * 4u, 0u);
            AveWrite32(Dart, AVE_DART_TTBR_BASE + sid * 4u, 0u);
        }
        KeMemoryBarrier();
    }
    if (AllSids) {
        /* Gen3 dart-ave (remap = 1 in ADT): SID 0 holds TTBR + TCR=TRANSLATE|FOUR_LEVEL,
         * and SIDs 1..15 remap to SID 0 via TCR_REMAP_EN (BIT 7), TTBR = 0. */
        uint32_t count = (NumSids <= 16u) ? NumSids : 16u;
        uint32_t mask = (count == 32u) ? 0xffffffffu : ((1u << count) - 1u);
        AveWrite32(Dart, AVE_DART_TTBR_BASE + 0u, ttbr);
        AveWrite32(Dart, AVE_DART_TCR_BASE + 0u, tcr);
        for (uint32_t sid = 1u; sid < count; ++sid) {
            AveWrite32(Dart, AVE_DART_TTBR_BASE + sid * 4u, 0u);
            AveWrite32(Dart, AVE_DART_TCR_BASE + sid * 4u, AVE_DART_TCR_REMAP_EN);
        }
        KeMemoryBarrier();
        AveWrite32(Dart, AVE_DART_STREAM_ENABLE, mask);
    } else {
        for (uint32_t k = 0; k < 2u; ++k) {
            uint32_t sid = sids[k];
            AveWrite32(Dart, AVE_DART_TTBR_BASE + sid * 4u, ttbr);
            AveWrite32(Dart, AVE_DART_TCR_BASE + sid * 4u, tcr);
        }
        KeMemoryBarrier();
        AveWrite32(Dart, AVE_DART_STREAM_ENABLE, AVE_DART_SID_MASK);
    }
}

static NTSTATUS
AveDartAuditOne(_In_ PUCHAR Dart, _In_ uint32_t NumSids,
                _In_ uint64_t ExpectedRootPhys, _In_ BOOLEAN FourLevel,
                _In_ BOOLEAN AllSids)
{
    uint32_t expectTtbr = (uint32_t)((ExpectedRootPhys >> AVE_PAGE_SHIFT) << 2) | AVE_DART_TTBR_VALID;
    uint32_t expectTcr = AVE_DART_TCR_TRANSLATE | (FourLevel ? AVE_DART_TCR_FOUR_LEVEL : 0u);

    for (uint32_t sid = 0; sid < NumSids; ++sid) {
        uint32_t tcr = AveRead32(Dart, AVE_DART_TCR_BASE + sid * 4u);
        uint32_t ttbr = AveRead32(Dart, AVE_DART_TTBR_BASE + sid * 4u);
        BOOLEAN isOurs = AllSids ? (sid < 16u) : (sid == AVE_DART_SID0 || sid == AVE_DART_SID12);
        if (isOurs) {
            if (AllSids && sid > 0u) {
                if (tcr != AVE_DART_TCR_REMAP_EN || ttbr != 0u)
                    return STATUS_ACCESS_DENIED;
            } else {
                if (tcr != expectTcr || ttbr != expectTtbr)
                    return STATUS_ACCESS_DENIED;
            }
        } else {
            /* Any bypass or foreign translation on another stream is strictly forbidden. */
            if (tcr != 0u)
                return STATUS_ACCESS_DENIED;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AveDartAuditLocked(_In_ AVE_DEVICE_STATE *Dev)
{
    BOOLEAN allSids = (Dev->DartVersion >= 0x0300u);
    if (!Dev->Dart0 || (Dev->Prof->Dart1Base != 0ULL && !Dev->Dart1) ||
        !Dev->DartRootPhys || Dev->DartNumSids == 0u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    NTSTATUS st = AveDartAuditOne(Dev->Dart0, Dev->DartNumSids, Dev->DartRootPhys, Dev->DartFourLevel, allSids);
    if (!NT_SUCCESS(st))
        return st;
    if (Dev->Dart1)
        return AveDartAuditOne(Dev->Dart1, Dev->DartNumSids, Dev->DartRootPhys, Dev->DartFourLevel, allSids);
    return STATUS_SUCCESS;
}

static void
AveDartAttachTableLocked(_Inout_ AVE_DEVICE_STATE *Dev, _In_ uint64_t RootPhys, _In_ BOOLEAN DisableFirst)
{
    BOOLEAN allSids = (Dev->DartVersion >= 0x0300u);
    if (Dev->Dart0)
        AveDartProgramOne(Dev->Dart0, Dev->DartNumSids, RootPhys, Dev->DartFourLevel, DisableFirst, allSids);
    if (Dev->Dart1)
        AveDartProgramOne(Dev->Dart1, Dev->DartNumSids, RootPhys, Dev->DartFourLevel, DisableFirst, allSids);
    AveDartFlushAllLocked(Dev);
}

static NTSTATUS
AveDartInit(_Inout_ AVE_DEVICE_STATE *Dev)
{
    uint32_t p1 = AveRead32(Dev->Dart0, AVE_DART_PARAMS1);
    uint32_t p3 = AveRead32(Dev->Dart0, AVE_DART_PARAMS3);
    uint32_t p4 = AveRead32(Dev->Dart0, AVE_DART_PARAMS4);

    uint32_t pageShift = (p1 >> 24) & 0xfu;
    uint32_t paWidth = (p3 >> 24) & 0x3fu;
    uint32_t vaWidth = (p3 >> 16) & 0x3fu;
    uint32_t version = p3 & 0xffffu;
    uint32_t numSids = p4 & 0x1ffu;

    if (pageShift != AVE_PAGE_SHIFT || paWidth < 36u || paWidth > 42u ||
        vaWidth < 41u || vaWidth > 42u || numSids <= AVE_DART_SID12)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (numSids > 256u)
        numSids = 256u;

    Dev->DartPageSize = 1u << pageShift;
    Dev->DartPaWidth = paWidth;
    Dev->DartVaWidth = vaWidth;
    Dev->DartVersion = version;
    Dev->DartNumSids = numSids;
    Dev->DartFourLevel = TRUE;
    Dev->DartPaLimit = 1ULL << paWidth;

    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = AVE_PAGE_SIZE;

    PVOID rootMem = MmAllocateContiguousMemorySpecifyCache(
        AVE_PAGE_SIZE, low, high, boundary, MmNonCached);
    if (!rootMem)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(rootMem, AVE_PAGE_SIZE);
    Dev->DartRoot = (volatile uint64_t *)rootMem;
    Dev->DartRootPhys = (uint64_t)MmGetPhysicalAddress(rootMem).QuadPart;

    PVOID emptyMem = MmAllocateContiguousMemorySpecifyCache(
        AVE_PAGE_SIZE, low, high, boundary, MmNonCached);
    if (!emptyMem) {
        MmFreeContiguousMemorySpecifyCache(rootMem, AVE_PAGE_SIZE, MmNonCached);
        Dev->DartRoot = NULL;
        Dev->DartRootPhys = 0;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(emptyMem, AVE_PAGE_SIZE);
    Dev->DartEmptyRoot = (volatile uint64_t *)emptyMem;
    Dev->DartEmptyRootPhys = (uint64_t)MmGetPhysicalAddress(emptyMem).QuadPart;

    AveIovaInit(Dev);

    /* Map preloaded __TEXT at 0x100_0000_0000 and __DATA right after it. */
    NTSTATUS st = AveDartMapContigLocked(Dev, AVE_TEXT_IOVA, Dev->TextPhys, Dev->TextSize);
    if (NT_SUCCESS(st)) {
        st = AveDartMapContigLocked(Dev, AVE_TEXT_IOVA + Dev->TextSize,
                                    Dev->DataPhys, Dev->DataSize);
    }
    if (!NT_SUCCESS(st))
        return st;

    AveDartAttachTableLocked(Dev, Dev->DartRootPhys, TRUE);
    return STATUS_SUCCESS;
}

static void
AveDartTeardown(_Inout_ AVE_DEVICE_STATE *Dev)
{
    if (Dev->Powered && Dev->Dart0 && Dev->DartEmptyRootPhys)
        AveDartAttachTableLocked(Dev, Dev->DartEmptyRootPhys, FALSE);
    AVE_PT_NODE *n = Dev->PtNodes;
    while (n) {
        AVE_PT_NODE *next = n->Next;
        if (n->Table)
            MmFreeContiguousMemorySpecifyCache((PVOID)(ULONG_PTR)n->Table, AVE_PAGE_SIZE, MmNonCached);
        ExFreePoolWithTag(n, AVE_POOL_TAG);
        n = next;
    }
    Dev->PtNodes = NULL;
    if (Dev->DartEmptyRoot) {
        MmFreeContiguousMemorySpecifyCache((PVOID)(ULONG_PTR)Dev->DartEmptyRoot, AVE_PAGE_SIZE, MmNonCached);
        Dev->DartEmptyRoot = NULL;
        Dev->DartEmptyRootPhys = 0;
    }
    if (Dev->DartRoot) {
        MmFreeContiguousMemorySpecifyCache((PVOID)(ULONG_PTR)Dev->DartRoot, AVE_PAGE_SIZE, MmNonCached);
        Dev->DartRoot = NULL;
        Dev->DartRootPhys = 0;
    }
}

/* --------------------------------------------------------- DMA Buffer Alloc */

static void
AveDmaFree(_Inout_ AVE_DEVICE_STATE *Dev, _Inout_ AVE_DMA_BUF *Buf, _In_ BOOLEAN InProcessCtx)
{
    if (Buf->UserVa && Buf->Mdl && InProcessCtx) {
        MmUnmapLockedPages(Buf->UserVa, Buf->Mdl);
        Buf->UserVa = NULL;
    }
    if (Buf->Mdl) {
        if (!Buf->ContigRaw && Buf->Cpu) {
            MmUnmapLockedPages(Buf->Cpu, Buf->Mdl);
            Buf->Cpu = NULL;
        }
        IoFreeMdl(Buf->Mdl);
        Buf->Mdl = NULL;
    }
    if (Buf->Iova != 0ULL) {
        ExAcquireFastMutex(&Dev->DartLock);
        AveDartUnmapLocked(Dev, Buf->Iova, Buf->AllocSize);
        AveIovaFreeLocked(Dev, Buf->Iova, Buf->AllocSize);
        ExReleaseFastMutex(&Dev->DartLock);
        Buf->Iova = 0ULL;
    }
    if (Buf->ContigRaw) {
        MmFreeContiguousMemorySpecifyCache(Buf->ContigRaw, Buf->ContigRawSize, MmCached);
        Buf->ContigRaw = NULL;
        Buf->ContigRawSize = 0;
        Buf->Cpu = NULL;
    }
    if (Buf->Chunks) {
        for (ULONG i = 0; i < Buf->ChunkCount; ++i) {
            if (Buf->Chunks[i])
                MmFreeContiguousMemorySpecifyCache(Buf->Chunks[i], AVE_PAGE_SIZE, MmCached);
        }
        ExFreePoolWithTag(Buf->Chunks, AVE_POOL_TAG);
        Buf->Chunks = NULL;
        Buf->ChunkCount = 0;
    }
    RtlZeroMemory(Buf, sizeof(*Buf));
}

static NTSTATUS
AveDmaAlloc(_Inout_ AVE_DEVICE_STATE *Dev,
            _Out_ AVE_DMA_BUF *Buf,
            _In_ uint64_t LogicalSize,
            _In_ uint64_t MinAllocSize,
            _In_ BOOLEAN NeedCpuMap,
            _In_ BOOLEAN MapToUser)
{
    RtlZeroMemory(Buf, sizeof(*Buf));
    uint64_t want = (MinAllocSize > LogicalSize) ? MinAllocSize : LogicalSize;
    uint64_t rounded = AveAlignUp64(want, AVE_PAGE_SIZE);
    if (rounded == 0ULL || rounded > (64ULL * 1024ULL * 1024ULL))
        return STATUS_INVALID_PARAMETER;

    Buf->Size = LogicalSize;
    Buf->AllocSize = rounded;

    ExAcquireFastMutex(&Dev->DartLock);
    NTSTATUS st = AveIovaAllocLocked(Dev, rounded, &Buf->Iova);
    ExReleaseFastMutex(&Dev->DartLock);
    if (!NT_SUCCESS(st))
        return st;

    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = 0;

    /* Try contiguous allocation first (over-allocated by 16 KiB for 16 KiB phys alignment). */
    SIZE_T rawBytes = (SIZE_T)(rounded + AVE_PAGE_SIZE);
    PVOID raw = MmAllocateContiguousMemorySpecifyCache(rawBytes, low, high, boundary, MmCached);
    if (raw) {
        RtlZeroMemory(raw, rawBytes);
        uint64_t rawPhys = (uint64_t)MmGetPhysicalAddress(raw).QuadPart;
        uint64_t alignedPhys = AveAlignUp64(rawPhys, AVE_PAGE_SIZE);
        uint64_t delta = alignedPhys - rawPhys;
        PUCHAR alignedVa = (PUCHAR)raw + delta;

        Buf->ContigRaw = raw;
        Buf->ContigRawSize = rawBytes;
        Buf->Cpu = alignedVa;

        ExAcquireFastMutex(&Dev->DartLock);
        st = AveDartMapContigLocked(Dev, Buf->Iova, alignedPhys, rounded);
        ExReleaseFastMutex(&Dev->DartLock);
        if (!NT_SUCCESS(st)) {
            AveDmaFree(Dev, Buf, MapToUser);
            return st;
        }
        if (MapToUser) {
            Buf->Mdl = IoAllocateMdl(alignedVa, (ULONG)rounded, FALSE, FALSE, NULL);
            if (!Buf->Mdl) {
                AveDmaFree(Dev, Buf, TRUE);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            MmBuildMdlForNonPagedPool(Buf->Mdl);
        }
    } else {
        /* Fragmentation-proof 16 KiB chunked allocation */
        uint32_t pages16k = (uint32_t)(rounded >> AVE_PAGE_SHIFT);
        boundary.QuadPart = AVE_PAGE_SIZE;
        Buf->Chunks = (PVOID *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(PVOID) * pages16k, AVE_POOL_TAG);
        uint64_t *physArr = (uint64_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(uint64_t) * pages16k, AVE_POOL_TAG);
        if (!Buf->Chunks || !physArr) {
            if (physArr) ExFreePoolWithTag(physArr, AVE_POOL_TAG);
            AveDmaFree(Dev, Buf, MapToUser);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        for (uint32_t i = 0; i < pages16k; ++i) {
            PVOID ch = MmAllocateContiguousMemorySpecifyCache(
                AVE_PAGE_SIZE, low, high, boundary, MmCached);
            if (!ch) {
                ExFreePoolWithTag(physArr, AVE_POOL_TAG);
                AveDmaFree(Dev, Buf, MapToUser);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            RtlZeroMemory(ch, AVE_PAGE_SIZE);
            Buf->Chunks[i] = ch;
            Buf->ChunkCount = i + 1u;
            physArr[i] = (uint64_t)MmGetPhysicalAddress(ch).QuadPart;
        }
        ExAcquireFastMutex(&Dev->DartLock);
        st = AveDartMapPagesLocked(Dev, Buf->Iova, physArr, pages16k);
        ExReleaseFastMutex(&Dev->DartLock);
        if (!NT_SUCCESS(st)) {
            ExFreePoolWithTag(physArr, AVE_POOL_TAG);
            AveDmaFree(Dev, Buf, MapToUser);
            return st;
        }
        if (NeedCpuMap || MapToUser) {
            Buf->Mdl = IoAllocateMdl(NULL, (ULONG)rounded, FALSE, FALSE, NULL);
            if (!Buf->Mdl) {
                ExFreePoolWithTag(physArr, AVE_POOL_TAG);
                AveDmaFree(Dev, Buf, MapToUser);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            Buf->Mdl->MdlFlags |= MDL_PAGES_LOCKED;
            PPFN_NUMBER pfn = MmGetMdlPfnArray(Buf->Mdl);
            uint32_t pfnIdx = 0;
            for (uint32_t i = 0; i < pages16k; ++i) {
                PFN_NUMBER basePfn = (PFN_NUMBER)(physArr[i] >> PAGE_SHIFT);
                for (uint32_t sub = 0; sub < (AVE_PAGE_SIZE / PAGE_SIZE); ++sub)
                    pfn[pfnIdx++] = basePfn + sub;
            }
            if (NeedCpuMap) {
                Buf->Cpu = (PUCHAR)MmMapLockedPagesSpecifyCache(
                    Buf->Mdl, KernelMode, MmCached, NULL, FALSE, NormalPagePriority);
                if (!Buf->Cpu) {
                    ExFreePoolWithTag(physArr, AVE_POOL_TAG);
                    AveDmaFree(Dev, Buf, MapToUser);
                    return STATUS_INSUFFICIENT_RESOURCES;
                }
            }
        }
        ExFreePoolWithTag(physArr, AVE_POOL_TAG);
    }

    if (MapToUser) {
        __try {
            Buf->UserVa = MmMapLockedPagesSpecifyCache(
                Buf->Mdl, UserMode, MmCached, NULL, FALSE, NormalPagePriority);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Buf->UserVa = NULL;
            st = GetExceptionCode();
        }
        if (!Buf->UserVa) {
            AveDmaFree(Dev, Buf, TRUE);
            return NT_SUCCESS(st) ? STATUS_INSUFFICIENT_RESOURCES : st;
        }
    }

    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- Mailbox & Ring IPC */

static BOOLEAN
AveFwOffset(_In_ AVE_DEVICE_STATE *Dev, _In_ uint64_t Addr, _In_ size_t Len, _Out_ uint32_t *OutOff)
{
    if (Addr < Dev->IpcFwBase)
        return FALSE;
    uint64_t delta = Addr - Dev->IpcFwBase;
    if (delta > Dev->Ipc.Size || Len > (size_t)(Dev->Ipc.Size - delta))
        return FALSE;
    *OutOff = (uint32_t)delta;
    return TRUE;
}

static void
AveMboxSend(_In_ AVE_DEVICE_STATE *Dev, _In_ uint32_t A, _In_ uint32_t B,
            _In_ uint32_t C, _In_ uint32_t D)
{
    AveWrite32(Dev->Mbox, AVE_MBOX_SCRATCH(0u), A);
    AveWrite32(Dev->Mbox, AVE_MBOX_SCRATCH(1u), B);
    AveWrite32(Dev->Mbox, AVE_MBOX_SCRATCH(2u), C);
    AveWrite32(Dev->Mbox, AVE_MBOX_SCRATCH(3u), D);
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    AveWrite32(Dev->Mbox, AVE_MBOX_DOORBELL, 1u);
}

static NTSTATUS
AveMboxRecv(_In_ AVE_DEVICE_STATE *Dev, _Out_writes_(4) uint32_t Reply[4], _In_ uint32_t TimeoutMs)
{
    uint64_t deadline = AveNowUs() + (uint64_t)TimeoutMs * 1000ULL;
    for (;;) {
        uint32_t st = AveRead32(Dev->Mbox, AVE_MBOX_STATUS);
        if ((st & AVE_MBOX_STATUS_PENDING) != 0u) {
            AveWrite32(Dev->Mbox, AVE_MBOX_STATUS, AVE_MBOX_STATUS_PENDING);
            for (uint32_t i = 0; i < 4u; ++i)
                Reply[i] = AveRead32(Dev->Mbox, AVE_MBOX_SCRATCH(i));
            KeMemoryBarrier();
            __dsb(_ARM64_BARRIER_SY);
            return STATUS_SUCCESS;
        }
        if (AveNowUs() >= deadline)
            return STATUS_IO_TIMEOUT;
        KeStallExecutionProcessor(50);
    }
}

static __forceinline BOOLEAN
AveIsCounted(_In_ const AVE_DEVICE_STATE *Dev)
{
    return (Dev->LayoutId == APPLE_AVE_LAYOUT_26B123 ||
            Dev->LayoutId == APPLE_AVE_LAYOUT_26A428);
}

static __forceinline uint32_t
AveProcSubtype(_In_ const AVE_DEVICE_STATE *Dev)
{
    return AveIsCounted(Dev) ? AVE_26B123_PROC_SUBTYPE : AVE_9003_PROC_SUBTYPE;
}

static uint64_t
AveIopTimeUs(_In_ AVE_DEVICE_STATE *Dev)
{
    uint64_t ticks = AveRead64(Dev->Coproc, Dev->Prof->Regs->Timebase);
    uint64_t freq = AveRead32(Dev->Coproc, Dev->Prof->Regs->TimebaseFreq);
    uint64_t mhz = (freq >= 1000000ULL) ? (freq / 1000000ULL) : 24ULL;
    return ticks / mhz;
}

static NTSTATUS
AveRingSend(_In_ AVE_DEVICE_STATE *Dev, _Inout_ AVE_RING *R, _In_ uint64_t Addr, _In_ uint32_t Len)
{
    if (R->Producer < 0)
        return STATUS_INSUFFICIENT_RESOURCES;

    volatile uint64_t *slot = (volatile uint64_t *)(Dev->Ipc.Cpu + R->Offset +
                                                    (uint32_t)R->Producer * AVE_RING_SLOT_BYTES);
    slot[1] = (uint64_t)Len;
    slot[2] = 0ULL;
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    slot[0] = Addr | (uint64_t)(R->Mode ^ 1u);
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

    if (R->Consumer < 0)
        R->Consumer = R->Producer;
    int32_t next = (R->Producer + 1) % (int32_t)R->Slots;
    R->Producer = (next == R->Consumer) ? -1 : next;
    AveWrite32(Dev->Mbox, AVE_MBOX_DOORBELL, 1u << R->Doorbell);
    return STATUS_SUCCESS;
}

static NTSTATUS
AveRingRecv(_In_ AVE_DEVICE_STATE *Dev, _Inout_ AVE_RING *R,
            _Out_ uint64_t *OutAddr, _Out_ uint32_t *OutLen)
{
    if (R->Consumer < 0)
        return STATUS_RETRY;

    volatile uint64_t *slot = (volatile uint64_t *)(Dev->Ipc.Cpu + R->Offset +
                                                    (uint32_t)R->Consumer * AVE_RING_SLOT_BYTES);
    uint64_t word = slot[0];
    if ((uint32_t)(word & 1ULL) != R->Mode)
        return STATUS_RETRY;
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    *OutAddr = word & ~3ULL;
    *OutLen = (uint32_t)slot[1];

    if (R->Producer < 0)
        R->Producer = R->Consumer;
    int32_t next = (R->Consumer + 1) % (int32_t)R->Slots;
    R->Consumer = (next == R->Producer) ? -1 : next;
    return STATUS_SUCCESS;
}

static uint32_t
AveIpcBufOffset(_In_ uint32_t Buf, _Out_ uint32_t *OutMax)
{
    if (Buf == AVE_BUF_CMD) {
        *OutMax = AVE_IPC_CMD_BYTES;
        return AVE_IPC_CMD_OFF;
    }
    if (Buf < AVE_BUF_PROC(0u)) {
        *OutMax = AVE_IPC_SCALAR_BYTES;
        return AVE_IPC_SCALAR_OFF + (Buf - AVE_BUF_SCALAR(0u)) * AVE_IPC_SCALAR_BYTES;
    }
    *OutMax = AVE_IPC_PROC_BYTES;
    return AVE_IPC_PROC_OFF + (Buf - AVE_BUF_PROC(0u)) * AVE_IPC_PROC_BYTES;
}

static int32_t
AveIpcBufOf(_In_ AVE_DEVICE_STATE *Dev, _In_ uint64_t Addr)
{
    if (Addr < Dev->IpcFwBase)
        return -1;
    uint64_t off = Addr - Dev->IpcFwBase;
    for (uint32_t b = 0; b < AVE_BUF_COUNT; ++b) {
        uint32_t maxLen = 0;
        if (AveIpcBufOffset(b, &maxLen) == off)
            return (int32_t)b;
    }
    return -1;
}

static int32_t
AveIpcPollOnce(_Inout_ AVE_DEVICE_STATE *Dev)
{
    uint32_t pending = AveRead32(Dev->Mbox, AVE_MBOX_STATUS);
    if (pending != 0u)
        AveWrite32(Dev->Mbox, AVE_MBOX_STATUS, pending);

    uint64_t addr = 0;
    uint32_t len = 0;
    NTSTATUS st = AveRingRecv(Dev, &Dev->RingIo, &addr, &len);
    if (NT_SUCCESS(st)) {
        int32_t buf = AveIpcBufOf(Dev, addr);
        if (len != 0u || buf < 0 || (Dev->Unacked & (1u << buf)) == 0u)
            return -1;
        Dev->Unacked &= ~(1u << buf);
        return 1;
    }

    st = AveRingRecv(Dev, &Dev->RingT2h, &addr, &len);
    if (st == STATUS_RETRY)
        return 0;
    if (!NT_SUCCESS(st))
        return -1;

    uint32_t off = 0;
    if (len < 0x48u || len > sizeof(Dev->MsgBuf) || !AveFwOffset(Dev, addr, len, &off))
        return -1;

    RtlCopyMemory(Dev->MsgBuf, Dev->Ipc.Cpu + off, len);
    st = AveRingSend(Dev, &Dev->RingT2h, addr, len);
    if (!NT_SUCCESS(st))
        return -1;

    uint32_t op = AveGet16(Dev->MsgBuf);
    uint64_t client = AveGet64(Dev->MsgBuf + 0x10u);
    uint32_t subtype = AveGet32(Dev->MsgBuf + 0x20u);
    uint32_t status = AveGet32(Dev->MsgBuf + 0x40u);
    Dev->LastReplyOp = op;
    Dev->LastReplyStatus = status;

    if (op == AVE_OP_PROCESS) {
        if (len >= 0x50u) {
            uint32_t procSub = AveProcSubtype(Dev);
            for (uint32_t i = 0; i < AVE_MAX_SESSIONS; ++i) {
                AVE_SESSION *s = Dev->Sessions[i];
                if (!s || !s->Active || (uint64_t)s->Client != client)
                    continue;
                if (subtype >= procSub) {
                    uint32_t slot = subtype - procSub;
                    if (slot < s->Slots && s->Slot[slot].Busy) {
                        s->Slot[slot].FwStatus = status;
                        s->Slot[slot].Busy = FALSE;
                        s->Slot[slot].Done = TRUE;
                    }
                }
                break;
            }
        }
        return 1;
    }

    if (op > 0u && op < AVE_OP_MAX && Dev->Want[op] > 0u) {
        Dev->Want[op]--;
        if (status != 0u)
            Dev->ReplyErr = STATUS_IO_DEVICE_ERROR;
    }
    return 1;
}

static NTSTATUS
AveIpcPumpUntil(_Inout_ AVE_DEVICE_STATE *Dev,
                _In_ uint32_t TimeoutMs,
                _In_ BOOLEAN (*Cond)(_In_ AVE_DEVICE_STATE *, _In_opt_ void *),
                _In_opt_ void *Arg)
{
    uint64_t deadline = AveNowUs() + (uint64_t)TimeoutMs * 1000ULL;
    uint32_t spinUs = 0;

    for (;;) {
        if (Cond && Cond(Dev, Arg))
            return STATUS_SUCCESS;
        if (Dev->FwState != APPLE_AVE_FW_RUNNING)
            return STATUS_DEVICE_NOT_READY;

        int32_t ev = AveIpcPollOnce(Dev);
        if (ev < 0) {
            Dev->FwState = APPLE_AVE_FW_BROKEN;
            return STATUS_DATA_ERROR;
        }
        if (ev > 0) {
            spinUs = 0;
            continue;
        }
        if (!Cond)
            return STATUS_SUCCESS;
        if (AveNowUs() >= deadline) {
            Dev->FwState = APPLE_AVE_FW_BROKEN;
            return STATUS_IO_TIMEOUT;
        }
        if (spinUs < 5000u) {
            KeStallExecutionProcessor(5);
            spinUs += 5u;
        } else {
            AveDelayMs(1u);
        }
    }
}

static BOOLEAN
AveCondAcked(_In_ AVE_DEVICE_STATE *Dev, _In_opt_ void *Arg)
{
    uint32_t buf = *(uint32_t *)Arg;
    return (Dev->Unacked & (1u << buf)) == 0u;
}

static BOOLEAN
AveCondScalarFree(_In_ AVE_DEVICE_STATE *Dev, _In_opt_ void *Arg)
{
    UNREFERENCED_PARAMETER(Arg);
    uint32_t mask = ((1u << AVE_IPC_SCALAR_BUFS) - 1u) << AVE_BUF_SCALAR(0u);
    return (Dev->Unacked & mask) != mask;
}

static BOOLEAN
AveCondSettled(_In_ AVE_DEVICE_STATE *Dev, _In_opt_ void *Arg)
{
    UNREFERENCED_PARAMETER(Arg);
    uint32_t mask = (1u << AVE_BUF_PROC(0u)) - 1u;
    if ((Dev->Unacked & mask) != 0u)
        return FALSE;
    for (uint32_t op = 1u; op < AVE_OP_MAX; ++op) {
        if (op != AVE_OP_HALT && Dev->Want[op] != 0u)
            return FALSE;
    }
    return TRUE;
}

static BOOLEAN
AveCondSlotDone(_In_ AVE_DEVICE_STATE *Dev, _In_opt_ void *Arg)
{
    UNREFERENCED_PARAMETER(Dev);
    AVE_SLOT *slot = (AVE_SLOT *)Arg;
    return slot->Done;
}

static NTSTATUS
AveIpcSettle(_Inout_ AVE_DEVICE_STATE *Dev, _In_ uint32_t TimeoutMs)
{
    NTSTATUS st = AveIpcPumpUntil(Dev, TimeoutMs, AveCondSettled, NULL);
    if (NT_SUCCESS(st))
        st = Dev->ReplyErr;
    Dev->ReplyErr = STATUS_SUCCESS;
    return st;
}

static int32_t
AveIpcAllocScalarBuf(_Inout_ AVE_DEVICE_STATE *Dev)
{
    if (!NT_SUCCESS(AveIpcPumpUntil(Dev, 5000u, AveCondScalarFree, NULL)))
        return -1;
    for (uint32_t i = 0; i < AVE_IPC_SCALAR_BUFS; ++i) {
        uint32_t idx = (Dev->ScalarNext + i) % AVE_IPC_SCALAR_BUFS;
        uint32_t buf = AVE_BUF_SCALAR(idx);
        if ((Dev->Unacked & (1u << buf)) == 0u) {
            Dev->ScalarNext = (idx + 1u) % AVE_IPC_SCALAR_BUFS;
            return (int32_t)buf;
        }
    }
    return -1;
}

static uint8_t *
AveIpcGetCmd(_Inout_ AVE_DEVICE_STATE *Dev, _In_ uint32_t Buf, _In_ uint32_t Len)
{
    uint32_t maxLen = 0;
    if (Buf >= AVE_BUF_COUNT || (Dev->Unacked & (1u << Buf)) != 0u)
        return NULL;
    uint32_t off = AveIpcBufOffset(Buf, &maxLen);
    if (Len > maxLen || off + Len > Dev->Ipc.Size)
        return NULL;
    RtlZeroMemory(Dev->Ipc.Cpu + off, Len);
    return Dev->Ipc.Cpu + off;
}

static NTSTATUS
AveIpcSubmit(_Inout_ AVE_DEVICE_STATE *Dev, _In_ uint32_t Buf, _In_ uint32_t Len,
             _In_ uint64_t TimeoutUs, _In_ BOOLEAN ExpectReply)
{
    uint32_t maxLen = 0;
    if (Dev->FwState != APPLE_AVE_FW_RUNNING || Buf >= AVE_BUF_COUNT)
        return STATUS_DEVICE_NOT_READY;
    uint32_t off = AveIpcBufOffset(Buf, &maxLen);
    if (Len < 0x48u || Len > maxLen || (Dev->Unacked & (1u << Buf)) != 0u)
        return STATUS_INVALID_PARAMETER;

    uint8_t *cmd = Dev->Ipc.Cpu + off;
    uint32_t op = AveGet16(cmd);
    if (op == 0u || op >= AVE_OP_MAX)
        return STATUS_INVALID_PARAMETER;

    AvePut64(cmd + 0x30u, TimeoutUs);
    AvePut64(cmd + 0x38u, AveNowUs());

    NTSTATUS st = AveRingSend(Dev, &Dev->RingIo, Dev->IpcFwBase + off, Len);
    if (!NT_SUCCESS(st)) {
        Dev->FwState = APPLE_AVE_FW_BROKEN;
        return st;
    }
    Dev->Unacked |= (1u << Buf);
    if (ExpectReply)
        Dev->Want[op]++;
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- Firmware Commands */

static void
AveWriteHeader9003(_Out_writes_bytes_(0x48) uint8_t *Cmd,
                   _In_ uint32_t Op, _In_ uint32_t Codec, _In_ uint64_t Token,
                   _In_ uint64_t Client, _In_ uint32_t Subtype,
                   _In_ uint32_t Arg0, _In_ uint32_t Arg2)
{
    AvePut32(Cmd + 0x00u, Op);
    AvePut64(Cmd + 0x08u, Token);
    AvePut64(Cmd + 0x10u, Client);
    if (Op != AVE_OP_CONFIG && Op != AVE_OP_HALT) {
        AvePut32(Cmd + 0x18u, AVE_SESSION_UNIT);
        AvePut32(Cmd + 0x1cu, Codec);
        AvePut32(Cmd + 0x24u, Arg0);
        AvePut32(Cmd + 0x28u, AVE_SESSION_ARG1);
        AvePut32(Cmd + 0x2cu, Arg2);
    }
    AvePut32(Cmd + 0x20u, Subtype);
}

static NTSTATUS
AveCmdConfig(_Inout_ AVE_DEVICE_STATE *Dev)
{
    int32_t buf = AveIpcAllocScalarBuf(Dev);
    if (buf < 0)
        return STATUS_DEVICE_BUSY;
    uint8_t *cmd = AveIpcGetCmd(Dev, (uint32_t)buf, 0x78u);
    if (!cmd)
        return STATUS_DEVICE_BUSY;
    AveWriteHeader9003(cmd, AVE_OP_CONFIG, APPLE_AVE_CODEC_H264, 0ULL, 0ULL, 0xffffffffu, 0u, 0u);
    cmd[0x49u] = 1u;
    cmd[0x4au] = 1u;
    AvePut32(cmd + 0x60u, AVE_9003_MCC_DSID);
    NTSTATUS st = AveIpcSubmit(Dev, (uint32_t)buf, 0x78u, AVE_CMD_GLOBAL_TIMEOUT_US, TRUE);
    if (!NT_SUCCESS(st))
        return st;
    return AveIpcSettle(Dev, 5000u);
}

static NTSTATUS
AveCmdHalt(_Inout_ AVE_DEVICE_STATE *Dev)
{
    int32_t buf = AveIpcAllocScalarBuf(Dev);
    if (buf < 0)
        return STATUS_DEVICE_BUSY;
    uint8_t *cmd = AveIpcGetCmd(Dev, (uint32_t)buf, 0x48u);
    if (!cmd)
        return STATUS_DEVICE_BUSY;
    AveWriteHeader9003(cmd, AVE_OP_HALT, APPLE_AVE_CODEC_H264, 0ULL, 0ULL, 0xffffffffu, 0u, 0u);
    return AveIpcSubmit(Dev, (uint32_t)buf, 0x48u, AVE_CMD_GLOBAL_TIMEOUT_US, FALSE);
}

static BOOLEAN
AveOtherSessionOpen(_In_ AVE_DEVICE_STATE *Dev, _In_ AVE_SESSION *Self)
{
    for (uint32_t i = 0; i < AVE_MAX_SESSIONS; ++i) {
        if (Dev->Sessions[i] && Dev->Sessions[i] != Self && Dev->Sessions[i]->FwOpen)
            return TRUE;
    }
    return FALSE;
}

static uint32_t
AveSessionSetupArg2(_In_ AVE_DEVICE_STATE *Dev, _In_ AVE_SESSION *S)
{
    return AveOtherSessionOpen(Dev, S) ? AVE_SESSION_ARG2_SETUP_SHARED : AVE_SESSION_ARG2_SETUP;
}

static uint32_t
AveSessionArg2(_In_ AVE_DEVICE_STATE *Dev, _In_ AVE_SESSION *S)
{
    if (AveIsCounted(Dev) && S->Codec == APPLE_AVE_CODEC_H264)
        return 0x140u; /* low-delay counted layout H.264 uses 0x140 */
    if (AveOtherSessionOpen(Dev, S))
        return 0u;
    return (S->Codec == APPLE_AVE_CODEC_HEVC) ? AVE_SESSION_ARG2_HEVC : AVE_SESSION_ARG2_H264;
}

static NTSTATUS
AveCmdSessionScalar(_Inout_ AVE_DEVICE_STATE *Dev, _Inout_ AVE_SESSION *S,
                    _In_ uint32_t Op, _In_ uint32_t Arg0, _In_ uint32_t Arg2)
{
    int32_t buf = AveIpcAllocScalarBuf(Dev);
    if (buf < 0)
        return STATUS_DEVICE_BUSY;
    uint8_t *cmd = AveIpcGetCmd(Dev, (uint32_t)buf, 0x48u);
    if (!cmd)
        return STATUS_DEVICE_BUSY;
    S->Token += 100ULL;
    AveWriteHeader9003(cmd, Op, S->Codec, S->Token, (uint64_t)S->Client, Op, Arg0, Arg2);
    return AveIpcSubmit(Dev, (uint32_t)buf, 0x48u, AVE_CMD_SESSION_TIMEOUT_US, TRUE);
}

/* --------------------------------------------------------- Firmware Boot / Halt */

static void
AveCaptureFwLogTail(_In_ AVE_DEVICE_STATE *Dev, _Out_writes_(256) char OutTail[256])
{
    RtlZeroMemory(OutTail, 256);
    if (!Dev->Log.Cpu || Dev->Log.Size < AVE_LOG_HDR_BYTES + 256u)
        return;

    const char *ring = (const char *)(Dev->Log.Cpu + AVE_LOG_HDR_BYTES);
    size_t ringLen = AVE_LOG_RING_BYTES;
    size_t lastNonZero = 0;
    for (size_t i = ringLen; i > 0; --i) {
        if (ring[i - 1] != 0) {
            lastNonZero = i;
            break;
        }
    }
    if (lastNonZero == 0)
        return;
    size_t start = (lastNonZero > 255u) ? (lastNonZero - 255u) : 0u;
    size_t outIdx = 0;
    for (size_t i = start; i < lastNonZero && outIdx < 255u; ++i) {
        char c = ring[i];
        if (c == '\r' || c == '\n')
            c = ' ';
        else if (c < 0x20 || c > 0x7e)
            c = '.';
        OutTail[outIdx++] = c;
    }
    OutTail[outIdx] = '\0';
}

static NTSTATUS
AveRestorePristineData(_Inout_ AVE_DEVICE_STATE *Dev)
{
    if (!Dev->DataDirty || !Dev->DataPristine)
        return STATUS_SUCCESS;
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)Dev->DataPhys;
    PVOID va = MmMapIoSpaceEx(pa, Dev->DataSize, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!va)
        va = MmMapIoSpace(pa, Dev->DataSize, MmNonCached);
    if (!va)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(va, Dev->DataPristine, Dev->DataSize);
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    MmUnmapIoSpace(va, Dev->DataSize);
    Dev->DataDirty = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AveParseChannels(_Inout_ AVE_DEVICE_STATE *Dev)
{
    RtlZeroMemory(&Dev->RingIo, sizeof(Dev->RingIo));
    RtlZeroMemory(&Dev->RingT2h, sizeof(Dev->RingT2h));
    BOOLEAN gotIo = FALSE, gotT2h = FALSE;

    for (uint32_t i = 0; i < 2u; ++i) {
        const uint8_t *desc = Dev->Ipc.Cpu + AVE_IPC_CHANNEL_OFF + i * AVE_CHAN_DESC_STRIDE;
        uint32_t dir = AveGet32(desc + 0x40u);
        uint32_t db = AveGet32(desc + 0x44u);
        uint32_t slots = AveGet32(desc + 0x48u);
        uint64_t addr = AveGet64(desc + 0x4cu);
        uint32_t off = 0;

        if (slots == 0u || slots > Dev->ChannelBytes / AVE_RING_SLOT_BYTES ||
            (addr & (AVE_RING_SLOT_BYTES - 1ULL)) != 0ULL || db == 0u || db >= 32u ||
            !AveFwOffset(Dev, addr, (size_t)slots * AVE_RING_SLOT_BYTES, &off))
            return STATUS_DATA_ERROR;

        if (strcmp((const char *)desc, "IO") == 0 && dir == 0u && !gotIo) {
            Dev->RingIo.Mode = 1u;
            Dev->RingIo.Doorbell = db;
            Dev->RingIo.Slots = slots;
            Dev->RingIo.Offset = off;
            Dev->RingIo.Consumer = -1;
            Dev->RingIo.Producer = 0;
            gotIo = TRUE;

            /* Mark all host->fw ring slots host-owned (bit 0 = 1). */
            for (uint32_t n = 0; n < slots; ++n) {
                volatile uint64_t *sl = (volatile uint64_t *)(Dev->Ipc.Cpu + off + n * AVE_RING_SLOT_BYTES);
                sl[0] = 1ULL;
                sl[1] = 0ULL;
                sl[2] = 0ULL;
            }
        } else if (strcmp((const char *)desc, "IO_T2H") == 0 && dir == 1u && !gotT2h) {
            Dev->RingT2h.Mode = 0u;
            Dev->RingT2h.Doorbell = db;
            Dev->RingT2h.Slots = slots;
            Dev->RingT2h.Offset = off;
            Dev->RingT2h.Consumer = 0;
            Dev->RingT2h.Producer = -1;
            gotT2h = TRUE;
        }
    }
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    return (gotIo && gotT2h) ? STATUS_SUCCESS : STATUS_DATA_ERROR;
}

static NTSTATUS
AveFwBootOnceLocked(_Inout_ AVE_DEVICE_STATE *Dev,
                    _In_ uint32_t BootDevId,
                    _In_ uint32_t DevType)
{
    if (!Dev->Powered)
        return STATUS_DEVICE_POWER_FAILURE;
    Dev->BootStage = 1u;
    Dev->BootDeviceId = BootDevId;
    Dev->DeviceType = DevType;
    Dev->Ready = FALSE;

    if (!Dev->Ipc.Cpu) {
        NTSTATUS st = AveDmaAlloc(Dev, &Dev->Ipc, AVE_IPC_BYTES, AVE_IPC_BYTES, TRUE, FALSE);
        if (!NT_SUCCESS(st))
            return st;
    }
    if (!Dev->BootCfg.Cpu) {
        NTSTATUS st = AveDmaAlloc(Dev, &Dev->BootCfg, AVE_PAGE_SIZE, AVE_PAGE_SIZE, TRUE, FALSE);
        if (!NT_SUCCESS(st))
            return st;
    }
    if (!Dev->Log.Cpu) {
        NTSTATUS st = AveDmaAlloc(Dev, &Dev->Log, AVE_LOG_BYTES, AVE_LOG_BYTES, TRUE, FALSE);
        if (!NT_SUCCESS(st))
            return st;
    }

    Dev->BootStage = 2u;
    Dev->Vcbar = AveRead64(Dev->Coproc, Dev->Prof->Regs->Vcbar);
    {
        uint64_t mask = Dev->Prof->VcbarMask | AVE_COPROC_VCBAR_VALID;
        uint64_t want = (AVE_TEXT_IOVA & Dev->Prof->VcbarMask) | AVE_COPROC_VCBAR_VALID;
        if ((Dev->Vcbar & mask) != want)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Clear any stale mailbox state */
    uint32_t mboxSt = AveRead32(Dev->Mbox, AVE_MBOX_STATUS);
    if (mboxSt != 0u)
        AveWrite32(Dev->Mbox, AVE_MBOX_STATUS, mboxSt);
    for (uint32_t i = 0; i < 8u; ++i)
        AveWrite32(Dev->Mbox, AVE_MBOX_SCRATCH(i), 0u);

    /* Clear SVE idle register (clock gating: +0x118 on T8142, +0x38 on T6031) */
    Dev->BootStage = 3u;
    AveWrite32(Dev->Mbox, Dev->Prof->MboxIdleOff, 0u);
    if (AveRead32(Dev->Mbox, Dev->Prof->MboxIdleOff) != 0u)
        return STATUS_IO_DEVICE_ERROR;
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

    /* Restore pristine __DATA if dirty (or always on platforms with RestoreDataFirst) */
    if (Dev->Prof->RestoreDataFirst)
        Dev->DataDirty = TRUE;
    NTSTATUS st = AveRestorePristineData(Dev);
    if (!NT_SUCCESS(st))
        return st;
    RtlZeroMemory(Dev->Ipc.Cpu, (size_t)Dev->Ipc.AllocSize);
    if (Dev->Heap.Cpu)
        RtlZeroMemory(Dev->Heap.Cpu, (size_t)Dev->Heap.AllocSize);
    RtlZeroMemory(Dev->BootCfg.Cpu, 0x40u);
    RtlZeroMemory(Dev->Log.Cpu, AVE_LOG_BYTES);

    Dev->Unacked = 0u;
    RtlZeroMemory(Dev->Want, sizeof(Dev->Want));
    Dev->ReplyErr = STATUS_SUCCESS;
    Dev->ScalarNext = 0u;

    /* Fill boot_cfg (64 bytes) and log header */
    AvePut32(Dev->BootCfg.Cpu + 0x04u, BootDevId);
    AvePut32(Dev->BootCfg.Cpu + 0x08u, 1u);
    AvePut32(Dev->BootCfg.Cpu + 0x0cu, 1u);
    AvePut32(Dev->BootCfg.Cpu + 0x10u, 1u);
    AvePut32(Dev->BootCfg.Cpu + 0x20u, (uint32_t)(Dev->Log.Iova & 0xffffffffULL));
    AvePut32(Dev->BootCfg.Cpu + 0x24u, (uint32_t)(Dev->Log.Iova >> 32));
    AvePut32(Dev->BootCfg.Cpu + 0x28u, AVE_LOG_BYTES);
    AvePut32(Dev->BootCfg.Cpu + 0x30u, 0x77u);

    AvePut32(Dev->Log.Cpu + 0x00u, AVE_LOG_HDR_USED);
    AvePut32(Dev->Log.Cpu + 0x04u, AVE_LOG_HDR_BYTES);
    AvePut32(Dev->Log.Cpu + 0x08u, AVE_LOG_RING_BYTES);
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

    /* Write boot request to mailbox scratch (no doorbell) */
    AveWrite32(Dev->Mbox, AVE_MBOX_SCRATCH(0u), AVE_BOOT_MAGIC);
    AveWrite32(Dev->Mbox, AVE_MBOX_SCRATCH(1u), (uint32_t)(Dev->BootCfg.Iova & 0xffffffffULL));
    AveWrite32(Dev->Mbox, AVE_MBOX_SCRATCH(2u), (uint32_t)(Dev->BootCfg.Iova >> 32));

    /* Mandatory DART stream safety audit before ever releasing the coprocessor! */
    ExAcquireFastMutex(&Dev->DartLock);
    st = AveDartAuditLocked(Dev);
    if (NT_SUCCESS(st))
        AveDartFlushAllLocked(Dev);
    ExReleaseFastMutex(&Dev->DartLock);
    if (!NT_SUCCESS(st))
        return st;

    /* Start ASC coprocessor */
    Dev->BootStage = 4u;
    Dev->DataDirty = TRUE;
    Dev->ColdBoots++;
    AveWrite32(Dev->Coproc, Dev->Prof->Regs->KeepMappings, 1u);
    AveWrite32(Dev->Coproc, Dev->Prof->Regs->Ctrl, 0u);
    AveWrite32(Dev->Coproc, Dev->Prof->Regs->BootArg, AVE_COPROC_BOOT_ARG_VALUE);
    AveWrite32(Dev->Coproc, Dev->Prof->Regs->Ctrl, AVE_COPROC_CTRL_RUN);

    /* Poll MBOX_STATUS bit 0 (do NOT W1C yet — matches Linux ave-fw.c:838-848) */
    Dev->BootStage = 5u;
    uint64_t deadline = AveNowUs() + 5000000ULL;
    BOOLEAN gotHello = FALSE;
    for (;;) {
        if ((AveRead32(Dev->Mbox, AVE_MBOX_STATUS) & AVE_MBOX_STATUS_PENDING) != 0u) {
            gotHello = TRUE;
            break;
        }
        if (AveNowUs() >= deadline)
            break;
        KeStallExecutionProcessor(50);
    }
    if (!gotHello)
        return STATUS_IO_TIMEOUT;

    for (uint32_t i = 0; i < 4u; ++i)
        Dev->Hello[i] = AveRead32(Dev->Mbox, AVE_MBOX_SCRATCH(i));
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    Dev->BootArgAfter = AveRead32(Dev->Coproc, Dev->Prof->Regs->BootArg);

    /* Validate hello[0..3] */
    Dev->BootStage = 6u;
    if (Dev->Hello[0] != 2u || Dev->Hello[2] != 0x100u ||
        Dev->Hello[1] < 0x200u || Dev->Hello[1] > (AVE_IPC_HANDSHAKE_OFF - AVE_IPC_CHANNEL_OFF) ||
        Dev->Hello[3] == 0u || Dev->Hello[3] > (4u * 1024u * 1024u))
        return STATUS_REVISION_MISMATCH;

    Dev->ChannelBytes = Dev->Hello[1];
    uint64_t heapNeed = AveAlignUp64(Dev->Hello[3], AVE_PAGE_SIZE);
    if (!Dev->Heap.Cpu || Dev->Heap.AllocSize != heapNeed) {
        if (Dev->Heap.Cpu)
            AveDmaFree(Dev, &Dev->Heap, FALSE);
        st = AveDmaAlloc(Dev, &Dev->Heap, heapNeed, heapNeed, TRUE, FALSE);
        if (!NT_SUCCESS(st))
            return st;
    } else {
        RtlZeroMemory(Dev->Heap.Cpu, (size_t)Dev->Heap.AllocSize);
    }

    /* Ack hello + sync host clock offset */
    Dev->BootStage = 7u;
    AveWrite32(Dev->Mbox, AVE_MBOX_STATUS, AVE_MBOX_STATUS_PENDING);
    uint64_t iopUs = AveIopTimeUs(Dev);
    uint64_t offUs = AveNowUs() - iopUs;
    AveWrite32(Dev->Mbox, AVE_MBOX_TIME_LO, (uint32_t)(offUs & 0xffffffffULL));
    AveWrite32(Dev->Mbox, AVE_MBOX_TIME_HI, (uint32_t)(offUs >> 32));

    /* Register 20 MiB IPC window */
    uint32_t reply[4] = {0};
    AveMboxSend(Dev,
                (uint32_t)(Dev->Ipc.Iova & 0xffffffffULL),
                (uint32_t)(Dev->Ipc.Iova >> 32),
                (uint32_t)Dev->Ipc.Size,
                0u);
    st = AveMboxRecv(Dev, reply, 5000u);
    if (!NT_SUCCESS(st))
        return st;

    Dev->IpcFwBase = (uint64_t)reply[0] | ((uint64_t)reply[1] << 32);
    if (Dev->IpcFwBase == 0ULL || (Dev->IpcFwBase & (AVE_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_DATA_ERROR;

    /* Populate handshake block at ipc + 0x24000 */
    Dev->BootStage = 8u;
    uint8_t *hs = Dev->Ipc.Cpu + AVE_IPC_HANDSHAKE_OFF;
    RtlZeroMemory(Dev->Ipc.Cpu + AVE_IPC_CHANNEL_OFF, Dev->ChannelBytes);
    RtlZeroMemory(hs, 0x50u);
    RtlZeroMemory(Dev->Ipc.Cpu + AVE_IPC_SHARED_OFF, AVE_IPC_SHARED_BYTES);

    AvePut64(hs + 0x08u, Dev->IpcFwBase + AVE_IPC_CHANNEL_OFF);
    AvePut64(hs + 0x10u, Dev->IpcFwBase + AVE_IPC_SHARED_OFF);
    AvePut32(hs + 0x18u, AVE_IPC_SHARED_BYTES);
    AvePut64(hs + 0x1cu, Dev->Heap.Iova);
    AvePut32(hs + 0x24u, Dev->Hello[3]);
    AvePut32(hs + 0x28u, DevType);
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

    uint64_t hsFw = Dev->IpcFwBase + AVE_IPC_HANDSHAKE_OFF;
    AveMboxSend(Dev, (uint32_t)(hsFw & 0xffffffffULL), (uint32_t)(hsFw >> 32), 0u, 0u);
    st = AveMboxRecv(Dev, reply, 5000u);
    if (!NT_SUCCESS(st))
        return st;

    uint32_t chOff = 0;
    uint64_t chAddr = (uint64_t)reply[0] | ((uint64_t)reply[1] << 32);
    if (!AveFwOffset(Dev, chAddr, Dev->ChannelBytes, &chOff) || chOff != AVE_IPC_CHANNEL_OFF)
        return STATUS_DATA_ERROR;

    /* Parse IO & IO_T2H ring descriptors */
    Dev->BootStage = 9u;
    st = AveParseChannels(Dev);
    if (!NT_SUCCESS(st))
        return st;

    /* Signal host ready and wait for firmware to clear AVE_MBOX_READY */
    Dev->BootStage = 10u;
    AveWrite32(Dev->Mbox, AVE_MBOX_READY, AVE_BOOT_MAGIC);
    deadline = AveNowUs() + 5000000ULL;
    while (AveRead32(Dev->Mbox, AVE_MBOX_READY) != 0u) {
        if (AveNowUs() >= deadline)
            return STATUS_IO_TIMEOUT;
        KeStallExecutionProcessor(50);
    }

    Dev->FwState = APPLE_AVE_FW_RUNNING;

    /* Global CONFIG command */
    Dev->BootStage = 11u;
    st = AveCmdConfig(Dev);
    if (!NT_SUCCESS(st)) {
        Dev->FwState = APPLE_AVE_FW_BROKEN;
        return st;
    }

    Dev->BootStage = 12u;
    Dev->Ready = TRUE;
    Dev->Verified = TRUE;
    return STATUS_SUCCESS;
}

static void
AveFwQuiesceAndPowerOffLocked(_Inout_ AVE_DEVICE_STATE *Dev)
{
    if (Dev->Powered && Dev->FwState == APPLE_AVE_FW_RUNNING &&
        Dev->IpcFwBase != 0ULL && Dev->RingIo.Slots != 0u) {
        (void)AveCmdHalt(Dev);
        AveDelayMs(25u);
    }
    if (Dev->Powered && Dev->Coproc) {
        AveWrite32(Dev->Coproc, Dev->Prof->Regs->Ctrl, 0u);
        KeMemoryBarrier();
    }
    /* Park DART0/1 (or disable all streams on Gen3/PSD #51) while draining, then power-gate VENC */
    ExAcquireFastMutex(&Dev->DartLock);
    if (Dev->Powered) {
        if (Dev->Prof->UsePmgr2Psd && Dev->Dart0) {
            AveWrite32(Dev->Dart0, AVE_DART_STREAM_DISABLE, 0xffffffffu);
            KeMemoryBarrier();
            for (uint32_t sid = 0; sid < Dev->DartNumSids; ++sid) {
                AveWrite32(Dev->Dart0, AVE_DART_TCR_BASE + sid * 4u, 0u);
                AveWrite32(Dev->Dart0, AVE_DART_TTBR_BASE + sid * 4u, 0u);
            }
            KeMemoryBarrier();
            AveDartFlushAllLocked(Dev);
        } else if (Dev->DartEmptyRootPhys) {
            AveDartAttachTableLocked(Dev, Dev->DartEmptyRootPhys, FALSE);
        }
        Dev->Powered = FALSE;
    }
    ExReleaseFastMutex(&Dev->DartLock);
    AveDelayMs(5u);

    AvePmgrPowerOff(Dev);
    /* Restore pristine __DATA while VENC is powered off so resume/reload always sees clean FW data */
    (void)AveRestorePristineData(Dev);

    Dev->FwState = APPLE_AVE_FW_OFF;
    Dev->Ready = FALSE;
    Dev->IpcFwBase = 0ULL;
    RtlZeroMemory(&Dev->RingIo, sizeof(Dev->RingIo));
    RtlZeroMemory(&Dev->RingT2h, sizeof(Dev->RingT2h));

    /* Invalidate firmware-side state of any open sessions across quiesce/suspend */
    for (uint32_t i = 0; i < AVE_MAX_SESSIONS; ++i) {
        if (Dev->Sessions[i])
            Dev->Sessions[i]->FwOpen = FALSE;
    }
}

static void
AveFwColdResetLocked(_Inout_ AVE_DEVICE_STATE *Dev)
{
    AveFwQuiesceAndPowerOffLocked(Dev);
    if (NT_SUCCESS(AvePmgrPowerOn(Dev))) {
        /* Re-attach normal DART tables after VENC power cycle */
        ExAcquireFastMutex(&Dev->DartLock);
        Dev->Powered = TRUE;
        if (Dev->DartRootPhys)
            AveDartAttachTableLocked(Dev, Dev->DartRootPhys, TRUE);
        ExReleaseFastMutex(&Dev->DartLock);
    }
}

static NTSTATUS
AveResumeEngineLocked(_Inout_ AVE_DEVICE_STATE *Dev)
{
    if (Dev->Suspended)
        return STATUS_DEVICE_NOT_READY;
    if (!Dev->ColdSuspended && Dev->Powered)
        return STATUS_SUCCESS;

    NTSTATUS st = AvePmgrPowerOn(Dev);
    if (!NT_SUCCESS(st)) {
        Dev->LastError = (uint32_t)st;
        return st;
    }

    ExAcquireFastMutex(&Dev->DartLock);
    Dev->Powered = TRUE;
    if (Dev->DartRootPhys)
        AveDartAttachTableLocked(Dev, Dev->DartRootPhys, TRUE);
    ExReleaseFastMutex(&Dev->DartLock);

    Dev->DataDirty = TRUE;
    Dev->ColdSuspended = FALSE;
    return STATUS_SUCCESS;
}

static VOID
AvePowerStateCallback(_In_opt_ PVOID CallbackContext,
                      _In_opt_ PVOID Argument1,
                      _In_opt_ PVOID Argument2)
{
    UNREFERENCED_PARAMETER(CallbackContext);
    if ((ULONG_PTR)Argument1 != PO_CB_SYSTEM_STATE_LOCK)
        return;

    for (uint32_t i = 0; i < g_AveMgr.EngineCount; ++i) {
        AVE_DEVICE_STATE *eng = g_AveMgr.Engines[i];
        if (!eng)
            continue;
        ExAcquireFastMutex(&eng->HwLock);
        if (Argument2 == NULL) {
            eng->Suspended = TRUE;
            eng->ColdSuspended = TRUE;
            if (eng->Powered) {
                AveFwQuiesceAndPowerOffLocked(eng);
            }
        } else {
            eng->Suspended = FALSE;
        }
        ExReleaseFastMutex(&eng->HwLock);
    }

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleAve: %s\n",
               (Argument2 == NULL)
                   ? "quiesced and powered off all engines for system suspend"
                   : "system resumed to S0 (lazy re-init armed)");
}

static NTSTATUS
AveFwBootWithFallbackLocked(_Inout_ AVE_DEVICE_STATE *Dev,
                            _In_ uint32_t OverrideDevId,
                            _In_ uint32_t OverrideDevType)
{
    if (OverrideDevId != 0u && OverrideDevType != 0u) {
        NTSTATUS st = AveFwBootOnceLocked(Dev, OverrideDevId, OverrideDevType);
        Dev->LastError = (uint32_t)st;
        return st;
    }

    NTSTATUS lastSt = STATUS_UNSUCCESSFUL;
    for (uint32_t i = 0; i < Dev->Prof->CandPairCount; ++i) {
        if (i > 0u)
            AveFwColdResetLocked(Dev);
        lastSt = AveFwBootOnceLocked(Dev, Dev->Prof->CandPairs[i][0], Dev->Prof->CandPairs[i][1]);
        if (NT_SUCCESS(lastSt)) {
            Dev->LastError = 0u;
            return STATUS_SUCCESS;
        }
        Dev->LastError = (uint32_t)lastSt;
    }
    return lastSt;
}

/* --------------------------------------------------------- 9003 Command Builders */

static void
AvePutWordRuns(_Out_writes_bytes_(Len) uint8_t *Cmd, _In_ uint32_t Len,
               _In_reads_(Count) const AVE_WORD_RUN *Runs, _In_ size_t Count)
{
    for (size_t i = 0; i < Count; ++i) {
        for (uint32_t j = 0; j < Runs[i].Count; ++j) {
            uint32_t off = Runs[i].Off + 4u * j;
            if (off + 4u <= Len)
                AvePut32(Cmd + off, Runs[i].Val);
        }
    }
}

static void
AvePutSurf(_Out_ uint8_t *Cmd, _In_ uint32_t BaseOff, _In_ uint32_t Stride,
           _In_ uint32_t Index, _In_ uint64_t Addr, _In_ uint32_t Size)
{
    uint32_t off = BaseOff + Stride * Index;
    AvePut64(Cmd + off, Addr);
    AvePut32(Cmd + off + 8u, Size);
    AvePut32(Cmd + off + 12u, 0u);
}

static int32_t
AvePickLevel(_In_ uint32_t Codec, _In_ uint32_t Cw, _In_ uint32_t Ch,
             _In_ uint32_t FpsNum, _In_ uint32_t FpsDen, _In_ uint32_t Bitrate,
             _In_ BOOLEAN High)
{
    BOOLEAN hevc = (Codec == APPLE_AVE_CODEC_HEVC);
    const AVE_LEVEL_LIMIT *tbl = hevc ? g_AveHevcLevels : g_AveH264Levels;
    uint32_t count = hevc ? 9u : 17u;
    uint64_t size = hevc ? ((uint64_t)Cw * Ch) : ((uint64_t)(Cw / 16u) * (Ch / 16u));
    uint64_t side = hevc ? ((Cw > Ch) ? Cw : Ch) : (Cw / 16u);
    uint64_t rate = (size * FpsNum + FpsDen - 1ULL) / FpsDen;
    uint32_t kbps = (Bitrate + 999u) / 1000u;

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t maxKbps = tbl[i].MaxKbps;
        if (High)
            maxKbps += maxKbps / 4u;
        if (size <= tbl[i].MaxFs && side * side <= 8ULL * tbl[i].MaxFs &&
            rate <= tbl[i].MaxRate && kbps <= maxKbps)
            return (int32_t)(i + 1u);
    }
    return (int32_t)count;
}

static void
AveBuildStart9003(_In_ AVE_DEVICE_STATE *Dev, _Inout_ AVE_SESSION *S,
                  _Out_writes_bytes_(Len) uint8_t *Cmd, _In_ uint32_t Len)
{
    BOOLEAN hevc = (S->Codec == APPLE_AVE_CODEC_HEVC);
    BOOLEAN cq = (S->RcMode == APPLE_AVE_RC_CQ);
    uint32_t cropR = (S->CodedW - S->Width) / 2u;
    uint32_t cropB = (S->CodedH - S->Height) / 2u;
    BOOLEAN crop = (cropR != 0u || cropB != 0u);
    uint32_t tiles = hevc ? 4u : AVE_TILE_BUFS;

    /* 1. Invariant constant words (ave-image.c) */
    AvePutWordRuns(Cmd, Len, g_AveStartCommon, ARRAYSIZE(g_AveStartCommon));
    if (hevc) {
        AvePutWordRuns(Cmd, Len, g_AveHevcStart, ARRAYSIZE(g_AveHevcStart));
        AvePutWordRuns(Cmd, Len, g_AveHevcStartLowDelay, ARRAYSIZE(g_AveHevcStartLowDelay));
    } else {
        AvePutWordRuns(Cmd, Len, g_AveH264Start, ARRAYSIZE(g_AveH264Start));
    }
    /* ave_start_codec_bytes (low-delay reorder_off = TRUE) */
    Cmd[0x2580u] = hevc ? 4u : 0u;
    Cmd[0x2583u] = 1u;
    Cmd[0x2585u] = hevc ? 1u : 0u;

    /* 2. Command header */
    S->Token += 100ULL;
    AveWriteHeader9003(Cmd, AVE_OP_START, S->Codec, S->Token, (uint64_t)S->Client,
                       AVE_OP_START, AVE_SESSION_ARG0, AveSessionSetupArg2(Dev, S));

    /* 3. Working surface descriptors */
    AvePutSurf(Cmd, 0x48u, 0x10u, 0u, S->Hdr.Iova, (uint32_t)S->Hdr.Size);
    AvePutSurf(Cmd, 0x58u, 0x10u, 0u, 0ULL, 0u);
    for (uint32_t i = 0; i < S->Refs; ++i) {
        AvePutSurf(Cmd, 0x390u, 0x20u, i, S->RefA[i].Iova, (uint32_t)S->RefA[i].Size);
        AvePutSurf(Cmd, 0x3a0u, 0x20u, i, S->RefB[i].Iova, (uint32_t)S->RefB[i].Size);
        AvePutSurf(Cmd, 0x7d0u, 0x20u, i, S->RefC[i].Iova, (uint32_t)S->RefC[i].Size);
        AvePutSurf(Cmd, 0x7e0u, 0x20u, i, S->RefC[i].Iova, 0u);
        AvePutSurf(Cmd, 0x1130u, 0x10u, i, S->RefD[i].Iova, (uint32_t)S->RefD[i].Size);
    }
    AvePutSurf(Cmd, 0xc10u, 0x10u, 0u, S->Mb.Iova, (uint32_t)S->Mb.Size);
    for (uint32_t s = 0; s < S->Slots; ++s) {
        AvePutSurf(Cmd, 0xd50u, 0x10u, s, S->Slot[s].Coded.Iova, S->CodedCap);
        AvePutSurf(Cmd, 0xf50u, 0x10u, s, S->Slot[s].Meta.Iova, (uint32_t)S->Slot[s].Meta.Size);
    }
    AvePutSurf(Cmd, 0x1350u, 0x10u, 0u, S->RowA.Iova, (uint32_t)S->RowA.Size);
    AvePutSurf(Cmd, 0x1390u, 0x10u, 0u, S->RowB.Iova, (uint32_t)S->RowB.Size);
    AvePutSurf(Cmd, 0x13d0u, 0x10u, 0u, S->Fixed.Iova, AVE_PAGE_SIZE);
    for (uint32_t i = 0; i < AVE_TILE_BUFS; ++i) {
        if (i < tiles) {
            AvePutSurf(Cmd, g_Ave9003TileOffs[i], 0x10u, 0u, S->Tile[i].Iova, (uint32_t)S->Tile[i].Size);
            AvePutSurf(Cmd, g_Ave9003TileOffs[i], 0x10u, 1u, S->TileAux[i].Iova, (uint32_t)S->TileAux[i].Size);
        } else {
            AvePutSurf(Cmd, g_Ave9003TileOffs[i], 0x10u, 0u, 0ULL, 0u);
            AvePutSurf(Cmd, g_Ave9003TileOffs[i], 0x10u, 1u, 0ULL, 0u);
        }
    }
    if (hevc) {
        for (uint32_t i = 0; i < 2u; ++i)
            AvePutSurf(Cmd, 0x2520u, 0x10u, i, S->HevcExtra[i].Iova, (uint32_t)S->HevcExtra[i].Size);
    }

    /* 4. Session config & rate control */
    AvePut32(Cmd + 0xc0u, S->Codec);
    AvePut32(Cmd + 0x208u, hevc ? 1u : 0u);
    AvePut32(Cmd + 0x214u, 0x39du);
    AvePut32(Cmd + 0x218u, 0x18u);
    AvePut32(Cmd + 0x220u, S->FpsInt);

    AvePut32(Cmd + 0x234u, S->RcMode);
    AvePut32(Cmd + 0x238u, S->Bitrate);
    for (uint32_t i = 0; i < 3u; ++i)
        AvePut32(Cmd + 0x240u + 4u * i, cq ? S->InitialQp : 26u);
    AvePut32(Cmd + 0x250u, S->LimitBytes ? 1u : 0u);
    if (S->LimitBytes) {
        AvePut64(Cmd + 0x258u, AveF64(S->LimitBytes, 1ULL));
        AvePut64(Cmd + 0x260u, AveF64(1ULL, 1ULL));
    }
    AvePut64(Cmd + 0x288u, AveF64(1ULL, 1ULL));
    AvePut64(Cmd + 0x290u, AveF64(1ULL, 2ULL));
    AvePut64(Cmd + 0x2c0u, AVE_F64_NEG | AveF64(1ULL, 1ULL));
    AvePut64(Cmd + 0x2c8u, AVE_F64_NEG | AveF64(1ULL, 1ULL));
    AvePut32(Cmd + 0x298u, (uint32_t)S->MinQp);
    AvePut32(Cmd + 0x29cu, S->MaxQp);
    AvePut32(Cmd + 0x308u, (uint32_t)S->MinQp);
    AvePut32(Cmd + 0x30cu, S->MaxQp);
    AvePut32(Cmd + 0x300u, cq ? 0u : (hevc ? 0x736u : 0x8202u));
    AvePut32(Cmd + 0x310u, cq ? 0u : 30u);

    /* Low-delay IPPP GOP structure */
    AvePut32(Cmd + 0x2a0u, 0x200u);
    AvePut32(Cmd + 0x2acu, S->IntraOnly ? 0u : 1u);
    AvePut32(Cmd + 0x2b0u, 0u); /* max_b = 0 */
    AvePut32(Cmd + 0x2b4u, 1u); /* ref_depth = 1 */
    AvePut32(Cmd + 0x2b8u, S->Gop);

    uint32_t sizeClass = S->PrioritizeSpeed ? 5u :
                         ((S->Width * S->Height > 1280u * 720u) ? 3u : 1u);
    AvePut32(Cmd + 0x320u, sizeClass);
    AvePut32(Cmd + 0x368u, S->CodedW);
    AvePut32(Cmd + 0x36cu, S->CodedH);
    AvePut32(Cmd + 0x25dcu, S->CodedH);
    AvePut32(Cmd + 0x370u, hevc ? 0x2000002u : 2u);
    AvePut32(Cmd + 0x2598u, 8u);

    if (!hevc) {
        AvePut32(Cmd + 0x380u, 1u);
        AvePut32(Cmd + 0x384u, (S->Width * S->Height <= 320u * 240u) ? 0x40u : 0x10u);
        AvePut32(Cmd + 0x2588u, S->High ? 2u : 0u);
        AvePut32(Cmd + 0x291cu, S->Profile);
        AvePut32(Cmd + 0x2938u, S->Level);
        AvePut32(Cmd + 0x2d44u, S->Refs - 1u);
        AvePut32(Cmd + 0x2d4cu, S->CodedW / 16u - 1u);
        AvePut32(Cmd + 0x2d50u, S->CodedH / 16u - 1u);
        Cmd[0x2db4u] = crop ? 1u : 0u;
        AvePut32(Cmd + 0x2db8u, 0u);
        AvePut32(Cmd + 0x2dbcu, cropR);
        AvePut32(Cmd + 0x2dc0u, 0u);
        AvePut32(Cmd + 0x2dc4u, cropB);
        AvePut32(Cmd + 0x2fd8u, (S->Profile != APPLE_AVE_H264_BASELINE) ? 1u : 0u);
        Cmd[0x3023u] = S->High ? 1u : 0u;
    } else {
        uint32_t pad = 1u |
            ((S->CodedW > S->Width) ? ((1u << 16) | (1u << 18)) : 0u) |
            ((S->CodedH > S->Height) ? ((1u << 17) | (1u << 19)) : 0u);
        AvePut32(Cmd + 0x26e0u, pad);
        AvePut32(Cmd + 0x2938u, S->Profile);
        AvePut32(Cmd + 0x5904u, S->Profile);
        Cmd[0x293du] = 1u; Cmd[0x293eu] = 1u;
        Cmd[0x5909u] = 1u; Cmd[0x590au] = 1u;
        Cmd[0x2962u] = 1u;
        Cmd[0x592eu] = 1u;
        AvePut32(Cmd + 0x270cu, 2u);
        AvePut32(Cmd + 0x9604u, cq ? 2u : 0u);
        AvePut32(Cmd + 0x9608u, cq ? 0u : 0x10000u);
        AvePut32(Cmd + 0x296cu, S->Level);
        AvePut32(Cmd + 0x5938u, S->Level);
        AvePut32(Cmd + 0x5ab4u, S->CodedW);
        AvePut32(Cmd + 0x5ab8u, S->CodedH);
        AvePut32(Cmd + 0x5abcu, AveDivUp32(S->CodedW, 32u));
        AvePut32(Cmd + 0x5ac0u, AveDivUp32(S->CodedH, 32u));
        AvePut32(Cmd + 0x5ac4u, crop ? 1u : 0u);
        AvePut32(Cmd + 0x5ac8u, 0u);
        AvePut32(Cmd + 0x5accu, cropR);
        AvePut32(Cmd + 0x5ad0u, 0u);
        AvePut32(Cmd + 0x5ad4u, cropB);
        AvePut32(Cmd + 0x5ad8u, 0u);
        AvePut32(Cmd + 0x5adcu, 0u);
        AvePut32(Cmd + 0x259cu, 1u); /* hevc_refs = 1 (low-delay P) */
        AvePut32(Cmd + 0x5b00u, 4u); /* hevc_dpb_minus1 = 4 */
        AvePut32(Cmd + 0x5b04u, 0u); /* hevc_reorder = 0 */
        AvePut32(Cmd + 0x2e54u, 0u); /* hevc_reorder_copy = 0 */
        AvePut32(Cmd + 0x95fcu, 0u); /* hevc_reorder_on = 0 */
    }
}

static void
AveBuildProcess9003(_In_ AVE_DEVICE_STATE *Dev, _Inout_ AVE_SESSION *S,
                    _Out_writes_bytes_(Len) uint8_t *Cmd, _In_ uint32_t Len,
                    _In_ uint32_t SlotIdx, _In_ uint32_t Bitrate, _In_ BOOLEAN ForceKey)
{
    BOOLEAN hevc = (S->Codec == APPLE_AVE_CODEC_HEVC);
    AVE_SLOT *sl = &S->Slot[SlotIdx];

    if (hevc)
        AvePutWordRuns(Cmd, Len, g_AveHevcProcess, ARRAYSIZE(g_AveHevcProcess));
    else
        AvePutWordRuns(Cmd, Len, g_AveH264Process, ARRAYSIZE(g_AveH264Process));

    S->Token += 100ULL;
    AveWriteHeader9003(Cmd, AVE_OP_PROCESS, S->Codec, S->Token, (uint64_t)S->Client,
                       AVE_9003_PROC_SUBTYPE + SlotIdx, 0u, AveSessionArg2(Dev, S));

    uint64_t yIova = S->InputBuf.Iova;
    uint32_t yBytes = S->Stride * S->Height;
    uint32_t uvBytes = S->Stride * (S->Height / 2u);
    uint64_t pts = ((uint64_t)S->Frames * S->FpsDen * AVE_PROC_TIMESCALE) / S->FpsNum;

    if (!hevc) {
        AvePut64(Cmd + 0x5830u, yIova);
        AvePut32(Cmd + 0x5838u, yBytes);
        AvePut32(Cmd + 0x583cu, S->Stride);
        AvePut64(Cmd + 0x5850u, yIova + yBytes);
        AvePut32(Cmd + 0x5858u, uvBytes);
        AvePut32(Cmd + 0x585cu, S->Stride);
        AvePut32(Cmd + 0x58e8u, S->Width);
        AvePut32(Cmd + 0x58ecu, S->Height);

        AvePut32(Cmd + 0x61c8u, S->CodedCap);
        AvePut32(Cmd + 0x1610u, S->FpsInt);
        AvePut32(Cmd + 0x1620u, Bitrate);
        AvePut32(Cmd + 0x1628u, S->LimitBytes ? 1u : 0u);
        if (S->LimitBytes) {
            AvePut64(Cmd + 0x1630u, AveF64(S->LimitBytes, 1ULL));
            AvePut64(Cmd + 0x1638u, AveF64(1ULL, 1ULL));
        }
        AvePut32(Cmd + 0x6238u, 5u);
        AvePut64(Cmd + 0x6268u, AveF64(S->FpsNum, S->FpsDen));
        AvePut64(Cmd + 0x6278u, AVE_PROC_TIMESCALE);

        AvePut32(Cmd + 0x12c0u, (S->Frames == 0u) ? 1u : 0u);
        AvePut32(Cmd + 0x61b4u, SlotIdx);
        AvePut64(Cmd + 0x61b8u, sl->Coded.Iova);
        AvePut64(Cmd + 0x61c0u, sl->Meta.Iova);
        AvePut64(Cmd + 0x58c8u, sl->Aux.Iova);
        AvePut32(Cmd + 0x6228u, S->Frames);
        AvePut64(Cmd + 0x6270u, pts);
        AvePut32(Cmd + 0x1658u, ForceKey ? 1u : 0u);
        AvePut32(Cmd + 0x29f8u, ForceKey ? 2u : 0u);
    } else {
        AvePut64(Cmd + 0xa300u, yIova);
        AvePut32(Cmd + 0xa308u, yBytes);
        AvePut32(Cmd + 0xa30cu, S->Stride);
        AvePut64(Cmd + 0xa320u, yIova + yBytes);
        AvePut32(Cmd + 0xa328u, uvBytes);
        AvePut32(Cmd + 0xa32cu, S->Stride);
        AvePut32(Cmd + 0xa3b8u, S->Width);
        AvePut32(Cmd + 0xa3bcu, S->Height);

        AvePut32(Cmd + 0xac98u, S->CodedCap);
        AvePut32(Cmd + 0x60e0u, S->FpsInt);
        AvePut32(Cmd + 0x60f0u, Bitrate);
        AvePut32(Cmd + 0x60f8u, S->LimitBytes ? 1u : 0u);
        if (S->LimitBytes) {
            AvePut64(Cmd + 0x6100u, AveF64(S->LimitBytes, 1ULL));
            AvePut64(Cmd + 0x6108u, AveF64(1ULL, 1ULL));
        }
        AvePut32(Cmd + 0xad08u, 5u);
        AvePut64(Cmd + 0xad38u, AveF64(S->FpsNum, S->FpsDen));
        AvePut64(Cmd + 0xad48u, AVE_PROC_TIMESCALE);
        AvePut32(Cmd + 0x74dcu, (S->CodedW != S->Width || S->CodedH != S->Height) ? 1u : 0u);

        AvePut32(Cmd + 0x5d90u, (S->Frames == 0u) ? 1u : 0u);
        AvePut32(Cmd + 0xac84u, SlotIdx);
        AvePut64(Cmd + 0xac88u, sl->Coded.Iova);
        AvePut64(Cmd + 0xac90u, sl->Meta.Iova);
        for (uint32_t i = 0; i < 256u; ++i)
            AvePut64(Cmd + 0xd88u + 8u * i, sl->Aux.Iova + (uint64_t)i * AVE_SHDR_ENTRY_BYTES);
        AvePut32(Cmd + 0xacf8u, S->Frames);
        AvePut64(Cmd + 0xad40u, pts);
        AvePut32(Cmd + 0x6128u, ForceKey ? 1u : 0u);
        AvePut32(Cmd + 0x74c8u, ForceKey ? 2u : 0u);
        AvePut32(Cmd + 0xcf8u, 3u); /* low-delay IPPP */
    }
}

static __forceinline void
AvePut16(_Out_writes_bytes_(2) uint8_t *P, _In_ uint16_t V)
{
    P[0] = (uint8_t)(V & 0xffu);
    P[1] = (uint8_t)((V >> 8) & 0xffu);
}

static void
AveBuildStart26B123(_In_ AVE_DEVICE_STATE *Dev, _Inout_ AVE_SESSION *S,
                    _Out_writes_bytes_(Len) uint8_t *Cmd, _In_ uint32_t Len)
{
    BOOLEAN hevc = (S->Codec == APPLE_AVE_CODEC_HEVC);
    BOOLEAN cq = (S->RcMode == APPLE_AVE_RC_CQ);
    uint32_t cropR = (S->CodedW - S->Width) / 2u;
    uint32_t cropB = (S->CodedH - S->Height) / 2u;
    BOOLEAN crop = (cropR != 0u || cropB != 0u);
    uint32_t tiles = hevc ? 4u : AVE_TILE_BUFS;

    /* 1. Invariant constant words (ave-image.c 26A428 / 26B123) */
    if (hevc)
        AvePutWordRuns(Cmd, Len, g_Ave26b123HevcStart, ARRAYSIZE(g_Ave26b123HevcStart));
    else
        AvePutWordRuns(Cmd, Len, g_Ave26b123H264Start, ARRAYSIZE(g_Ave26b123H264Start));

    /* 2. Command header */
    S->Token += 100ULL;
    AveWriteHeader9003(Cmd, AVE_OP_START, S->Codec, S->Token, (uint64_t)S->Client,
                       AVE_OP_START, AVE_SESSION_ARG0, AveSessionSetupArg2(Dev, S));

    /* 3. Counted working surface descriptors */
    AvePutSurf(Cmd, 0x48u, 0x10u, 0u, S->Hdr.Iova, (uint32_t)S->Hdr.Size);
    AvePutSurf(Cmd, 0x58u, 0x10u, 0u, 0ULL, 0u);
    for (uint32_t i = 0; i < AVE_MAX_REFS; ++i) {
        AvePutSurf(Cmd, 0x98u, 0x40u, i, 0ULL, 0u);
        AvePutSurf(Cmd, 0xa8u, 0x40u, i, 0ULL, 0u);
        AvePutSurf(Cmd, 0xfe8u, 0x40u, i, 0ULL, 0u);
        AvePutSurf(Cmd, 0xff8u, 0x40u, i, 0ULL, 0u);
        AvePutSurf(Cmd, 0xdc0u, 0x10u, i, 0ULL, 0u);
    }
    for (uint32_t s = 0; s < 30u; ++s) {
        AvePutSurf(Cmd, 0x920u, 0x10u, s, 0ULL, 0u);
        AvePutSurf(Cmd, 0xb08u, 0x10u, s, 0ULL, 0u);
    }
    for (uint32_t i = 0; i < S->Refs; ++i) {
        AvePutSurf(Cmd, 0x98u, 0x40u, i, S->RefA[i].Iova, (uint32_t)S->RefA[i].Size);
        AvePutSurf(Cmd, 0xa8u, 0x40u, i, S->RefB[i].Iova, (uint32_t)S->RefB[i].Size);
        AvePutSurf(Cmd, 0xb8u, 0x40u, i, S->RefE[i].Iova, (uint32_t)S->RefE[i].Size);
        AvePutSurf(Cmd, 0xc8u, 0x40u, i, S->RefF[i].Iova, (uint32_t)S->RefF[i].Size);
        AvePutSurf(Cmd, 0xfe8u, 0x40u, i, S->RefC[i].Iova, (uint32_t)S->RefC[i].Size);
        AvePutSurf(Cmd, 0xff8u, 0x40u, i, S->RefC[i].Iova, 0u);
        AvePutSurf(Cmd, 0xdc0u, 0x10u, i, S->RefD[i].Iova, (uint32_t)S->RefD[i].Size);
    }
    AvePut32(Cmd + 0x94u, S->Refs);
    AvePut32(Cmd + 0xdbcu, S->Refs);
    AvePut32(Cmd + 0xfe4u, S->Refs);
    AvePut32(Cmd + 0x918u, S->Slots);
    AvePut32(Cmd + 0xb00u, S->Slots);
    AvePut32(Cmd + 0x1868u, cq ? 3u : 1u);
    AvePutSurf(Cmd, 0x1870u, 0x10u, 0u, S->Mb.Iova, (uint32_t)S->Mb.Size);
    if (cq) {
        for (uint32_t i = 0; i < 2u; ++i)
            AvePutSurf(Cmd, 0x1870u, 0x10u, i + 1u, S->MbExtra[i].Iova, (uint32_t)S->MbExtra[i].Size);
    }
    for (uint32_t s = 0; s < S->Slots; ++s) {
        AvePutSurf(Cmd, 0x920u, 0x10u, s, S->Slot[s].Coded.Iova, S->CodedCap);
        AvePutSurf(Cmd, 0xb08u, 0x10u, s, S->Slot[s].Meta.Iova, (uint32_t)S->Slot[s].Meta.Size);
    }
    AvePutSurf(Cmd, 0x19c0u, 0x10u, 0u, S->RowA.Iova, (uint32_t)S->RowA.Size);
    AvePutSurf(Cmd, 0x1a08u, 0x10u, 0u, S->RowB.Iova, (uint32_t)S->RowB.Size);
    AvePutSurf(Cmd, 0x1a50u, 0x10u, 0u, S->Fixed.Iova, AVE_PAGE_SIZE);
    AvePut32(Cmd + 0x1bb4u, tiles);
    for (uint32_t i = 0; i < AVE_TILE_BUFS; ++i) {
        if (i < tiles) {
            AvePutSurf(Cmd, g_Ave26b123TileOffs[i], 0x10u, 0u, S->Tile[i].Iova, (uint32_t)S->Tile[i].Size);
            AvePutSurf(Cmd, g_Ave26b123TileOffs[i], 0x10u, 1u, S->TileAux[i].Iova, (uint32_t)S->TileAux[i].Size);
        } else {
            AvePutSurf(Cmd, g_Ave26b123TileOffs[i], 0x10u, 0u, 0ULL, 0u);
            AvePutSurf(Cmd, g_Ave26b123TileOffs[i], 0x10u, 1u, 0ULL, 0u);
        }
    }
    if (hevc) {
        for (uint32_t i = 0; i < 2u; ++i)
            AvePutSurf(Cmd, 0x70u, 0x10u, i, S->HevcExtra[i].Iova, (uint32_t)S->HevcExtra[i].Size);
    }

    /* 4. Session config & rate control (ave-writer.c counted layout) */
    AvePut32(Cmd + 0x3248u, S->Codec);
    AvePut32(Cmd + 0x35e8u, 0x10000u | (hevc ? 0x41u : 0u) | (cq ? 0x10u : 0u));
    AvePut32(Cmd + 0x31f8u, (hevc ? 0x40u : 0u) | (cq ? 0u : 2u));
    AvePut32(Cmd + 0x3234u, 8u);
    AvePut32(Cmd + 0x35f4u, 0x39du);
    AvePut32(Cmd + 0x35f8u, 0x18u);
    AvePut32(Cmd + 0x3600u, S->FpsInt);

    AvePut32(Cmd + 0x3614u, S->RcMode);
    AvePut32(Cmd + 0x3618u, S->Bitrate);
    for (uint32_t i = 0; i < 3u; ++i)
        AvePut32(Cmd + 0x3620u + 4u * i, cq ? S->InitialQp : 26u);
    AvePut32(Cmd + 0x3630u, S->LimitBytes ? 1u : 0u);
    if (S->LimitBytes) {
        /* Counted layouts express limit_bytes in bits/sec (LimitBytes * 8) */
        AvePut64(Cmd + 0x3638u, AveF64((uint64_t)S->LimitBytes * 8ULL, 1ULL));
        AvePut64(Cmd + 0x3640u, AveF64(1ULL, 1ULL));
    }
    AvePut64(Cmd + 0x3668u, AveF64(1ULL, 1ULL));
    AvePut64(Cmd + 0x3670u, AveF64(1ULL, 2ULL));
    AvePut64(Cmd + 0x36f0u, AVE_F64_NEG | AveF64(1ULL, 1ULL));
    AvePut64(Cmd + 0x36f8u, AVE_F64_NEG | AveF64(1ULL, 1ULL));
    AvePut32(Cmd + 0x3678u, (uint32_t)S->MinQp);
    AvePut32(Cmd + 0x367cu, S->MaxQp);
    AvePut32(Cmd + 0x3740u, (uint32_t)S->MinQp);
    AvePut32(Cmd + 0x3744u, S->MaxQp);
    AvePut32(Cmd + 0x3734u, cq ? 0u : (hevc ? 0x736u : 0x8202u));
    AvePut32(Cmd + 0x3748u, cq ? 0u : 30u);

    /* Low-delay IPPP GOP structure */
    AvePut32(Cmd + 0x36d0u, 0x200u | (cq ? (0x10000u | (hevc ? 0x100u : 0u)) : 0u));
    AvePut32(Cmd + 0x36dcu, S->IntraOnly ? 0u : 1u);
    AvePut32(Cmd + 0x36e0u, 0u); /* max_b = 0 */
    AvePut32(Cmd + 0x36e4u, 1u); /* ref_depth = 1 */
    AvePut32(Cmd + 0x36e8u, S->Gop);

    uint32_t sizeClass = (S->Width * S->Height > 1280u * 720u) ? 3u : 1u;
    AvePut32(Cmd + 0x3760u, sizeClass);
    AvePut32(Cmd + 0x322cu, S->CodedW);
    AvePut32(Cmd + 0x3230u, S->CodedH);
    AvePut32(Cmd + 0x32a0u, S->CodedH);

    if (!hevc) {
        uint32_t profileIdc = S->High ? 100u : ((S->Profile == APPLE_AVE_H264_BASELINE) ? 66u : 77u);
        uint32_t levelIdc = (S->Level >= 1u && S->Level <= 17u) ? g_AveH264LevelIdc[S->Level - 1u] : 40u;

        AvePut32(Cmd + 0x383cu, 8u);
        AvePut32(Cmd + 0x37b0u, S->Profile);
        AvePut32(Cmd + 0x37b8u, S->Level);
        AvePut32(Cmd + 0x37d0u, (S->Refs - 1u) | ((S->CodedW / 16u) << 16));
        AvePut32(Cmd + 0x3a98u, profileIdc);
        AvePut32(Cmd + 0x3aa0u, levelIdc);
        AvePut16(Cmd + 0x3abeu, (uint16_t)(S->Refs - 1u));
        AvePut32(Cmd + 0x3ac0u, (((S->CodedH / 16u) - 1u) << 16) | ((S->CodedW / 16u) - 1u));
        Cmd[0x37d4u] = (uint8_t)(S->CodedH / 16u);
        Cmd[0x37d6u] = 1u;
        Cmd[0x37d7u] = 1u;
        Cmd[0x3ac7u] = crop ? 1u : 0u;
        AvePut16(Cmd + 0x3acau, (uint16_t)cropR);
        AvePut16(Cmd + 0x3aceu, (uint16_t)cropB);
        Cmd[0x3830u] = cq ? 0u : 1u;
        Cmd[0x3af9u] = (S->Profile != APPLE_AVE_H264_BASELINE) ? 1u : 0u;
        Cmd[0x3b0du] = S->High ? 1u : 0u;
        Cmd[0x3800u] = crop ? 1u : 0u;
        AvePut32(Cmd + 0x3804u, cropR);
        AvePut32(Cmd + 0x3808u, cropB);
        AvePut32(Cmd + 0x380cu, (S->Profile != APPLE_AVE_H264_BASELINE) ? 1u : 0u);
        Cmd[0x3823u] = S->High ? 1u : 0u;
    } else {
        uint32_t pad = 1u |
            ((S->CodedW > S->Width) ? ((1u << 16) | (1u << 18)) : 0u) |
            ((S->CodedH > S->Height) ? ((1u << 17) | (1u << 19)) : 0u);
        AvePut32(Cmd + 0x37c0u, 8u);
        AvePut32(Cmd + 0x37ecu, pad);
        AvePut32(Cmd + 0x3a38u, S->Profile);
        AvePut32(Cmd + 0x6508u, S->Profile);
        Cmd[0x3a3du] = 1u; Cmd[0x3a3eu] = 1u;
        Cmd[0x650du] = 1u; Cmd[0x650eu] = 1u;
        Cmd[0x3a62u] = 1u;
        Cmd[0x6532u] = 1u;
        AvePut32(Cmd + 0x3708u, cq ? 1u : 0u);
        AvePut32(Cmd + 0xbefcu, cq ? 1u : 0u);
        AvePut32(Cmd + 0x37c8u, cq ? 1u : 0u);
        AvePut32(Cmd + 0x9e38u, cq ? 0x100u : 0u);
        AvePut32(Cmd + 0x9decu, cq ? 2u : 0u);
        AvePut32(Cmd + 0x9df0u, cq ? 0u : 0x10000u);
        AvePut32(Cmd + 0x3a6cu, S->Level);
        AvePut32(Cmd + 0x653cu, S->Level);
        AvePut32(Cmd + 0x66b8u, S->CodedW);
        AvePut32(Cmd + 0x66bcu, S->CodedH);
        AvePut32(Cmd + 0x66c0u, AveDivUp32(S->CodedW, 32u));
        AvePut32(Cmd + 0x66c4u, AveDivUp32(S->CodedH, 32u));
        AvePut32(Cmd + 0x66c8u, crop ? 1u : 0u);
        AvePut32(Cmd + 0x66ccu, 0u);
        AvePut32(Cmd + 0x66d0u, cropR);
        AvePut32(Cmd + 0x66d4u, 0u);
        AvePut32(Cmd + 0x66d8u, cropB);
        AvePut32(Cmd + 0x66dcu, 0u);
        AvePut32(Cmd + 0x66e0u, 0u);
        AvePut32(Cmd + 0x37c4u, 1u); /* hevc_refs = 1 (low-delay P) */
        AvePut32(Cmd + 0x6704u, 4u); /* hevc_dpb_minus1 = 4 */
        AvePut32(Cmd + 0x6708u, 0u); /* hevc_reorder = 0 */
        AvePut32(Cmd + 0x495cu, 0u); /* hevc_reorder_copy = 0 */
    }
}

static void
AveBuildProcess26B123(_In_ AVE_DEVICE_STATE *Dev, _Inout_ AVE_SESSION *S,
                      _Out_writes_bytes_(Len) uint8_t *Cmd, _In_ uint32_t Len,
                      _In_ uint32_t SlotIdx)
{
    BOOLEAN hevc = (S->Codec == APPLE_AVE_CODEC_HEVC);
    BOOLEAN cq = (S->RcMode == APPLE_AVE_RC_CQ);
    AVE_SLOT *sl = &S->Slot[SlotIdx];

    if (hevc)
        AvePutWordRuns(Cmd, Len, g_Ave26b123HevcProcess, ARRAYSIZE(g_Ave26b123HevcProcess));
    else
        AvePutWordRuns(Cmd, Len, g_Ave26b123H264Process, ARRAYSIZE(g_Ave26b123H264Process));

    S->Token += 100ULL;
    AveWriteHeader9003(Cmd, AVE_OP_PROCESS, S->Codec, S->Token, (uint64_t)S->Client,
                       AVE_26B123_PROC_SUBTYPE + SlotIdx, 0u, AveSessionArg2(Dev, S));

    uint64_t yIova = S->InputBuf.Iova;
    uint32_t yBytes = S->Stride * S->Height;
    uint32_t uvBytes = S->Stride * (S->Height / 2u);
    uint64_t pts = ((uint64_t)S->Frames * S->FpsDen * AVE_PROC_TIMESCALE) / S->FpsNum;

    if (!hevc) {
        AvePut32(Cmd + 0xdc0u, (S->Frames == 0u) ? 1u : 0u);
        AvePut32(Cmd + 0x1328u, S->FpsInt);
        AvePut32(Cmd + 0x5648u, S->Width);
        AvePut32(Cmd + 0x564cu, S->Height);
        AvePut32(Cmd + 0x5650u, S->Frames);
        AvePut32(Cmd + 0x5660u, 5u);
        AvePut64(Cmd + 0x5758u, AveF64(S->FpsNum, S->FpsDen));
        AvePut64(Cmd + 0x5760u, pts);
        AvePut64(Cmd + 0x5768u, AVE_PROC_TIMESCALE);
        AvePut32(Cmd + 0x57b8u, SlotIdx);
        AvePut64(Cmd + 0x57c0u, yIova);
        AvePut32(Cmd + 0x57c8u, yBytes);
        AvePut32(Cmd + 0x57ccu, S->Stride);
        AvePut64(Cmd + 0x57e0u, yIova + yBytes);
        AvePut32(Cmd + 0x57e8u, uvBytes);
        AvePut32(Cmd + 0x57ecu, S->Stride);
        AvePut64(Cmd + 0x58a0u, sl->Coded.Iova);
        AvePut32(Cmd + 0x58a8u, S->CodedCap);
        AvePut64(Cmd + 0x58b0u, sl->Meta.Iova);
        AvePut32(Cmd + 0x58b8u, (uint32_t)sl->Meta.Size);
        AvePutSurf(Cmd, 0x58c0u, 0x10u, 0u, sl->Extra.Iova, AVE_PAGE_SIZE);
        AvePut64(Cmd + 0x58d8u, cq ? 0ULL : sl->Aux.Iova);
        AvePut32(Cmd + 0x58e0u, cq ? 0u : (uint32_t)sl->Aux.Size);
    } else {
        AvePut32(Cmd + 0x1568u, (S->Frames == 0u) ? 1u : 0u);
        AvePut32(Cmd + 0x1ad0u, S->FpsInt);
        AvePut32(Cmd + 0x3190u, (S->CodedW != S->Width || S->CodedH != S->Height) ? 1u : 0u);
        AvePut32(Cmd + 0x5df0u, S->Width);
        AvePut32(Cmd + 0x5df4u, S->Height);
        AvePut32(Cmd + 0x5df8u, S->Frames);
        AvePut32(Cmd + 0x5e08u, 5u);
        AvePut64(Cmd + 0x5f00u, AveF64(S->FpsNum, S->FpsDen));
        AvePut64(Cmd + 0x5f08u, pts);
        AvePut64(Cmd + 0x5f10u, AVE_PROC_TIMESCALE);
        AvePut32(Cmd + 0x5f60u, SlotIdx);
        AvePut64(Cmd + 0x5f68u, yIova);
        AvePut32(Cmd + 0x5f70u, yBytes);
        AvePut32(Cmd + 0x5f74u, S->Stride);
        AvePut64(Cmd + 0x5f88u, yIova + yBytes);
        AvePut32(Cmd + 0x5f90u, uvBytes);
        AvePut32(Cmd + 0x5f94u, S->Stride);
        AvePut64(Cmd + 0x6048u, sl->Coded.Iova);
        AvePut32(Cmd + 0x6050u, S->CodedCap);
        AvePut64(Cmd + 0x6058u, sl->Meta.Iova);
        AvePut32(Cmd + 0x6060u, (uint32_t)sl->Meta.Size);
        AvePutSurf(Cmd, 0x6068u, 0x10u, 0u, sl->Extra.Iova, AVE_PAGE_SIZE);
    }
}

/* --------------------------------------------------------- Annex-B Assembly */

static BOOLEAN
AveStartsAnnexB(_In_reads_bytes_(Len) const uint8_t *P, _In_ size_t Len)
{
    return (Len >= 3u && P[0] == 0u && P[1] == 0u && P[2] == 1u) ||
           (Len >= 4u && P[0] == 0u && P[1] == 0u && P[2] == 0u && P[3] == 1u);
}

static int32_t
AveFindMetaParams(_In_reads_bytes_(MetaLen) const uint8_t *Meta, _In_ size_t MetaLen, _In_ BOOLEAN Hevc)
{
    if (MetaLen > AVE_META_PARAMS &&
        AveStartsAnnexB(Meta + AVE_META_PARAMS, MetaLen - AVE_META_PARAMS))
        return (int32_t)AVE_META_PARAMS;

    for (size_t i = AVE_META_SCAN_FROM; i + 4u < MetaLen; ++i) {
        if (Meta[i] != 0u || Meta[i + 1u] != 0u || Meta[i + 2u] != 1u)
            continue;
        uint8_t type = Hevc ? ((Meta[i + 3u] >> 1) & 0x3fu) : (Meta[i + 3u] & 0x1fu);
        if (type == (Hevc ? 32u : 7u))
            return (int32_t)((i > AVE_META_SCAN_FROM && Meta[i - 1u] == 0u) ? (i - 1u) : i);
    }
    return -1;
}

static size_t
AveCopyAnnexB(_Out_writes_bytes_(Room) uint8_t *Dst, _In_ size_t Room,
              _In_reads_bytes_(Cap) const uint8_t *Src, _In_ size_t Cap, _In_ uint32_t ZeroRun)
{
    size_t maxCopy = (Cap < Room) ? Cap : Room;
    size_t end = 0;
    uint32_t zeros = 0;
    for (size_t i = 0; i < maxCopy; ++i) {
        uint8_t b = Src[i];
        Dst[i] = b;
        if (b != 0u) {
            end = i + 1u;
            zeros = 0u;
        } else if (end != 0u && ++zeros >= ZeroRun) {
            return end;
        }
    }
    return end;
}

static void
AveScanNals(_In_reads_bytes_(Len) const uint8_t *P, _In_ size_t Len, _In_ BOOLEAN Hevc,
            _Out_ BOOLEAN *OutKey, _Out_ BOOLEAN *OutParams, _Out_ BOOLEAN *OutFiller)
{
    *OutKey = FALSE;
    *OutParams = FALSE;
    *OutFiller = FALSE;
    for (size_t i = 0; i + 3u < Len; ++i) {
        if (P[i] != 0u || P[i + 1u] != 0u || P[i + 2u] != 1u)
            continue;
        uint8_t type = Hevc ? ((P[i + 3u] >> 1) & 0x3fu) : (P[i + 3u] & 0x1fu);
        if (Hevc) {
            if (type >= 16u && type <= 21u) *OutKey = TRUE;
            if (type >= 32u && type <= 34u) *OutParams = TRUE;
            if (type == 38u) *OutFiller = TRUE;
        } else {
            if (type == 5u) *OutKey = TRUE;
            if (type == 7u) *OutParams = TRUE;
            if (type == 12u) *OutFiller = TRUE;
        }
        i += 2u;
    }
}

/* --------------------------------------------------------- Session Lifecycle */

static void
AveSessionFreeAllBufs(_Inout_ AVE_DEVICE_STATE *Dev, _Inout_ AVE_SESSION *S, _In_ BOOLEAN InProcessCtx)
{
    AveDmaFree(Dev, &S->InputBuf, InProcessCtx);
    AveDmaFree(Dev, &S->OutputBuf, InProcessCtx);
    AveDmaFree(Dev, &S->Hdr, FALSE);
    for (uint32_t i = 0; i < AVE_MAX_REFS; ++i) {
        AveDmaFree(Dev, &S->RefA[i], FALSE);
        AveDmaFree(Dev, &S->RefB[i], FALSE);
        AveDmaFree(Dev, &S->RefC[i], FALSE);
        AveDmaFree(Dev, &S->RefD[i], FALSE);
        AveDmaFree(Dev, &S->RefE[i], FALSE);
        AveDmaFree(Dev, &S->RefF[i], FALSE);
    }
    AveDmaFree(Dev, &S->Mb, FALSE);
    AveDmaFree(Dev, &S->MbExtra[0], FALSE);
    AveDmaFree(Dev, &S->MbExtra[1], FALSE);
    AveDmaFree(Dev, &S->RowA, FALSE);
    AveDmaFree(Dev, &S->RowB, FALSE);
    AveDmaFree(Dev, &S->Fixed, FALSE);
    for (uint32_t i = 0; i < AVE_TILE_BUFS; ++i) {
        AveDmaFree(Dev, &S->Tile[i], FALSE);
        AveDmaFree(Dev, &S->TileAux[i], FALSE);
    }
    AveDmaFree(Dev, &S->HevcExtra[0], FALSE);
    AveDmaFree(Dev, &S->HevcExtra[1], FALSE);
    for (uint32_t s = 0; s < AVE_MAX_SLOTS_ALL; ++s) {
        AveDmaFree(Dev, &S->Slot[s].Coded, FALSE);
        AveDmaFree(Dev, &S->Slot[s].Meta, FALSE);
        AveDmaFree(Dev, &S->Slot[s].Aux, FALSE);
        AveDmaFree(Dev, &S->Slot[s].Extra, FALSE);
    }
}

static void
AveCloseSessionLocked(_Inout_ AVE_DEVICE_STATE *Dev, _Inout_ AVE_SESSION *S, _In_ BOOLEAN InProcessCtx)
{
    if (!S)
        return;

    /* Unmap user-mode views first while in caller process context. */
    if (InProcessCtx) {
        if (S->InputBuf.UserVa && S->InputBuf.Mdl) {
            MmUnmapLockedPages(S->InputBuf.UserVa, S->InputBuf.Mdl);
            S->InputBuf.UserVa = NULL;
        }
        if (S->OutputBuf.UserVa && S->OutputBuf.Mdl) {
            MmUnmapLockedPages(S->OutputBuf.UserVa, S->OutputBuf.Mdl);
            S->OutputBuf.UserVa = NULL;
        }
    }

    if (S->FwOpen && Dev->FwState == APPLE_AVE_FW_RUNNING) {
        uint32_t arg2 = AveSessionArg2(Dev, S);
        for (uint32_t i = 0; i < 4u; ++i)
            (void)AveCmdSessionScalar(Dev, S, AVE_OP_COMPLETE, 0u, arg2);
        (void)AveIpcSettle(Dev, 2000u);
        (void)AveCmdSessionScalar(Dev, S, AVE_OP_PRIORITY, AVE_SESSION_ARG0, arg2);
        (void)AveCmdSessionScalar(Dev, S, AVE_OP_STOP, AVE_SESSION_ARG0, arg2);
        (void)AveIpcSettle(Dev, 2000u);
        if (Dev->FwState == APPLE_AVE_FW_RUNNING) {
            (void)AveCmdSessionScalar(Dev, S, AVE_OP_CLOSE, AVE_SESSION_ARG0, arg2);
            (void)AveIpcSettle(Dev, 2000u);
        }
        S->FwOpen = FALSE;
    }

    if (S->Index < AVE_MAX_SESSIONS && Dev->Sessions[S->Index] == S)
        Dev->Sessions[S->Index] = NULL;
    if (Dev->ActiveSessions > 0u)
        Dev->ActiveSessions--;

    /*
     * When the last session ends, cold-reset the AVE coprocessor (Halt + VENC
     * PMGR power-cycle) BEFORE unmapping session DMA buffers, matching macOS
     * and Linux ave-sess.c guarantees against post-teardown DMA.
     */
    if (Dev->ActiveSessions == 0u && S->Handed) {
        if (Dev->Suspended || Dev->ColdSuspended) {
            if (Dev->Powered)
                AveFwQuiesceAndPowerOffLocked(Dev);
        } else {
            AveFwColdResetLocked(Dev);
        }
    }

    AveSessionFreeAllBufs(Dev, S, FALSE);
    ExFreePoolWithTag(S, AVE_POOL_TAG);
}

static NTSTATUS
AveOpenSessionLocked(_Inout_ AVE_DEVICE_STATE *Dev,
                     _In_ const AVE_OPEN_SESSION_IN *In,
                     _Out_ AVE_SESSION **OutSess,
                     _Out_ AVE_OPEN_SESSION_OUT *Out)
{
    *OutSess = NULL;
    RtlZeroMemory(Out, sizeof(*Out));

    if ((In->Codec != APPLE_AVE_CODEC_H264 && In->Codec != APPLE_AVE_CODEC_HEVC) ||
        In->Width < 128u || In->Width > 4096u || (In->Width & 1u) != 0u ||
        In->Height < 128u || In->Height > 2160u || (In->Height & 1u) != 0u)
        return STATUS_INVALID_PARAMETER;

    uint32_t freeIdx = AVE_MAX_SESSIONS;
    for (uint32_t i = 0; i < AVE_MAX_SESSIONS; ++i) {
        if (!Dev->Sessions[i]) {
            freeIdx = i;
            break;
        }
    }
    if (freeIdx >= AVE_MAX_SESSIONS)
        return STATUS_INSUFFICIENT_RESOURCES;

    /* Ensure VENC PMGR/DART are resumed after S4/Fast Startup, then boot firmware */
    NTSTATUS rst = AveResumeEngineLocked(Dev);
    if (!NT_SUCCESS(rst))
        return rst;

    if (Dev->FwState != APPLE_AVE_FW_RUNNING) {
        if (Dev->FwState == APPLE_AVE_FW_BROKEN || Dev->FwState == APPLE_AVE_FW_HALTED)
            AveFwColdResetLocked(Dev);
        NTSTATUS bst = AveFwBootWithFallbackLocked(Dev, Dev->BootDeviceId, Dev->DeviceType);
        if (!NT_SUCCESS(bst))
            return bst;
    }

    AVE_SESSION *s = (AVE_SESSION *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(AVE_SESSION), AVE_POOL_TAG);
    if (!s)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(s, sizeof(*s));

    BOOLEAN hevc = (In->Codec == APPLE_AVE_CODEC_HEVC);
    s->Active = TRUE;
    s->Index = freeIdx;
    s->Codec = In->Codec;
    s->Width = In->Width;
    s->Height = In->Height;
    s->CodedW = AveAlignUp32(In->Width, 16u);
    s->CodedH = AveAlignUp32(In->Height, 16u);
    s->Stride = AveAlignUp32(In->Width, 64u);
    s->InputSize = s->Stride * (s->Height + (s->Height + 1u) / 2u);
    s->Mbs = (s->CodedW / 16u) * (s->CodedH / 16u);
    s->FpsNum = (In->FpsNum != 0u) ? In->FpsNum : 30u;
    s->FpsDen = (In->FpsDen != 0u) ? In->FpsDen : 1u;
    s->FpsInt = (s->FpsNum + s->FpsDen / 2u) / s->FpsDen;
    if (s->FpsInt == 0u) s->FpsInt = 1u;

    s->Gop = (In->GopSize != 0u) ? In->GopSize : 120u;
    s->IntraOnly = (!hevc && In->GopSize == 1u);
    s->Refs = s->IntraOnly ? 1u : 2u;
    s->Slots = 3u;
    s->Bitrate = (In->Bitrate != 0u) ? In->Bitrate : 8000000u;
    s->RcMode = (In->RcMode == APPLE_AVE_RC_CBR || In->RcMode == APPLE_AVE_RC_CQ ||
                 In->RcMode == APPLE_AVE_RC_VBR) ? In->RcMode : APPLE_AVE_RC_VBR;
    s->MinQp = 10;
    s->MaxQp = 51u;
    if (s->RcMode == APPLE_AVE_RC_CQ) {
        uint32_t q = (In->Quality <= 100u) ? In->Quality : 70u;
        s->InitialQp = g_AveCqQp[q];
        s->MaxQp = 48u;
        s->LimitBytes = 0u;
    } else if (s->RcMode == APPLE_AVE_RC_CBR) {
        s->InitialQp = 26u;
        s->LimitBytes = 0u;
    } else {
        s->InitialQp = 26u;
        uint64_t peak = (In->MaxBitrate > s->Bitrate) ? (uint64_t)In->MaxBitrate : (2ULL * s->Bitrate);
        s->LimitBytes = (uint32_t)(peak / 8ULL);
    }

    if (!hevc) {
        if (In->Profile == APPLE_AVE_H264_BASELINE) {
            s->Profile = APPLE_AVE_H264_BASELINE;
        } else if (In->Profile == APPLE_AVE_H264_MAIN) {
            s->Profile = APPLE_AVE_H264_MAIN;
        } else {
            s->Profile = APPLE_AVE_H264_HIGH;
            s->High = TRUE;
        }
    } else {
        s->Profile = APPLE_AVE_HEVC_MAIN;
    }
    BOOLEAN counted = AveIsCounted(Dev);
    s->PrioritizeSpeed = (In->PrioritizeSpeed != 0u && hevc && !counted && (s->Width * s->Height > 1280u * 720u));
    s->Level = (uint32_t)AvePickLevel(s->Codec, s->CodedW, s->CodedH,
                                      s->FpsNum, s->FpsDen, s->Bitrate, s->High);

    uint32_t capW = hevc ? AveAlignUp32(s->Width, 32u) : AveAlignUp32(s->Width, 16u);
    uint32_t capH = AveAlignUp32(s->Height, 16u);
    s->CodedCap = AveAlignUp32((3u * capW * capH) / 2u, AVE_PAGE_SIZE);
    if (s->RcMode == APPLE_AVE_RC_CQ)
        s->CodedCap = AveAlignUp32(s->CodedCap * 2u, AVE_PAGE_SIZE);
    if (s->CodedCap < AVE_CODED_MIN)
        s->CodedCap = AVE_CODED_MIN;

    /* Allocate working buffers (9003.78.0 and 26B123 counted layouts) */
    uint32_t w = s->Width, h = s->Height;
    uint32_t w16 = AveDivUp32(w, 16u), w32 = AveDivUp32(w, 32u);
    uint32_t h32 = AveDivUp32(h, 32u), h64 = AveDivUp32(h, 64u);
    uint32_t refA = AveAlignUp32(w, 32u) * AveAlignUp32(h + 16u, 32u);
    uint32_t refB = (AveRoundUpPow2(w) * AveRoundUpPow2(h)) / 32u;
    uint32_t refC = (hevc ? (256u * AveDivUp32(w, 64u) * h64)
                          : (AveAlignUp32(w, 64u) * (AveAlignUp32(h, 16u) / 4u + 12u))) * Dev->Prof->LfsRefScale;
    uint32_t refD = AveAlignUp32(hevc ? (64u * w32 * h32) : (128u * s->Mbs), AVE_PAGE_SIZE);
    uint32_t tileSz = hevc ? (2304u * w32 * h64) : (AveAlignUp32(w, 16u) * AveAlignUp32(h, 64u));
    uint32_t tileAuxSz = AveAlignUp32(h, 128u);
    uint32_t rowASz = hevc
        ? AveAlignUp32((0x180u * AveDivUp32(w, 64u) > AVE_PAGE_SIZE) ? (0x180u * AveDivUp32(w, 64u)) : AVE_PAGE_SIZE, AVE_PAGE_SIZE)
        : AveAlignUp32(256u * w16, AVE_PAGE_SIZE);
    uint32_t rowBSz = AveAlignUp32(hevc ? (768u * w32) : (1024u * w16), AVE_PAGE_SIZE);
    uint32_t tiles = hevc ? 4u : AVE_TILE_BUFS;
    uint32_t hdrBytes = counted ? AVE_26B123_HDR_BYTES : AVE_9003_HDR_BYTES;
    uint32_t metaBytes = counted ? AVE_26B123_META_BYTES : AVE_9003_META_BYTES;

    NTSTATUS st = AveDmaAlloc(Dev, &s->Hdr, hdrBytes, hdrBytes, FALSE, FALSE);
    for (uint32_t i = 0; i < s->Refs && NT_SUCCESS(st); ++i) {
        st = AveDmaAlloc(Dev, &s->RefA[i], refA, (uint64_t)refA * 3u / 2u, FALSE, FALSE);
        if (NT_SUCCESS(st))
            st = AveDmaAlloc(Dev, &s->RefB[i], refB, (uint64_t)refB * 5u / 4u, FALSE, FALSE);
        if (NT_SUCCESS(st))
            st = AveDmaAlloc(Dev, &s->RefC[i], refC, refC, FALSE, FALSE);
        if (NT_SUCCESS(st))
            st = AveDmaAlloc(Dev, &s->RefD[i], refD, refD, FALSE, FALSE);
        if (counted) {
            if (NT_SUCCESS(st))
                st = AveDmaAlloc(Dev, &s->RefE[i], refA / 2u, 0, FALSE, FALSE);
            if (NT_SUCCESS(st))
                st = AveDmaAlloc(Dev, &s->RefF[i], refB / 4u, 0, FALSE, FALSE);
        }
    }
    if (NT_SUCCESS(st))
        st = AveDmaAlloc(Dev, &s->Mb, AveAlignUp32(82u * s->Mbs, AVE_PAGE_SIZE), 0, FALSE, FALSE);
    if (counted && s->RcMode == APPLE_AVE_RC_CQ) {
        for (uint32_t i = 0; i < 2u && NT_SUCCESS(st); ++i)
            st = AveDmaAlloc(Dev, &s->MbExtra[i], AveAlignUp32(82u * s->Mbs, AVE_PAGE_SIZE), 0, FALSE, FALSE);
    }
    if (NT_SUCCESS(st))
        st = AveDmaAlloc(Dev, &s->RowA, rowASz, 0, FALSE, FALSE);
    if (NT_SUCCESS(st))
        st = AveDmaAlloc(Dev, &s->RowB, rowBSz, 0, FALSE, FALSE);
    if (NT_SUCCESS(st))
        st = AveDmaAlloc(Dev, &s->Fixed, AVE_PAGE_SIZE, 0, FALSE, FALSE);
    for (uint32_t i = 0; i < tiles && NT_SUCCESS(st); ++i) {
        st = AveDmaAlloc(Dev, &s->Tile[i], tileSz, 0, FALSE, FALSE);
        if (NT_SUCCESS(st))
            st = AveDmaAlloc(Dev, &s->TileAux[i], tileAuxSz, 0, FALSE, FALSE);
    }
    if (hevc) {
        for (uint32_t i = 0; i < 2u && NT_SUCCESS(st); ++i)
            st = AveDmaAlloc(Dev, &s->HevcExtra[i], AveAlignUp32(w * h32, AVE_PAGE_SIZE), 0, FALSE, FALSE);
    }
    for (uint32_t sl = 0; sl < s->Slots && NT_SUCCESS(st); ++sl) {
        st = AveDmaAlloc(Dev, &s->Slot[sl].Coded, s->CodedCap, 0, TRUE, FALSE);
        if (NT_SUCCESS(st))
            st = AveDmaAlloc(Dev, &s->Slot[sl].Meta, metaBytes, 0, TRUE, FALSE);
        if (NT_SUCCESS(st)) {
            if (counted) {
                st = AveDmaAlloc(Dev, &s->Slot[sl].Extra, AVE_PAGE_SIZE, 0, TRUE, FALSE);
                if (NT_SUCCESS(st) && !hevc && s->RcMode != APPLE_AVE_RC_CQ) {
                    st = AveDmaAlloc(Dev, &s->Slot[sl].Aux, AveAlignUp32(432u * s->Mbs, AVE_PAGE_SIZE), 0, FALSE, FALSE);
                }
            } else {
                uint32_t auxSz = hevc ? AVE_SHDR_BYTES : AveAlignUp32(432u * s->Mbs, AVE_PAGE_SIZE);
                st = AveDmaAlloc(Dev, &s->Slot[sl].Aux, auxSz, 0, hevc, FALSE);
            }
        }
    }
    if (NT_SUCCESS(st))
        st = AveDmaAlloc(Dev, &s->InputBuf, s->InputSize, 0, TRUE, TRUE);
    if (NT_SUCCESS(st)) {
        uint32_t outCap = AveAlignUp32(s->CodedCap + AVE_PAGE_SIZE, AVE_PAGE_SIZE);
        st = AveDmaAlloc(Dev, &s->OutputBuf, outCap, 0, TRUE, TRUE);
    }
    if (!NT_SUCCESS(st)) {
        AveSessionFreeAllBufs(Dev, s, TRUE);
        ExFreePoolWithTag(s, AVE_POOL_TAG);
        return st;
    }

    /* Send OPEN + START to firmware */
    Dev->Sessions[freeIdx] = s;
    Dev->ActiveSessions++;
    Dev->NextClient += 10u;
    s->Client = Dev->NextClient;
    s->Token = 300ULL;

    st = AveCmdSessionScalar(Dev, s, AVE_OP_OPEN, AVE_SESSION_ARG0, AveSessionSetupArg2(Dev, s));
    if (NT_SUCCESS(st)) {
        s->FwOpen = TRUE;
        st = AveIpcSettle(Dev, 5000u);
    }
    if (NT_SUCCESS(st)) {
        uint32_t startLen = counted
            ? (hevc ? AVE_26B123_HEVC_START_BYTES : AVE_26B123_H264_START_BYTES)
            : (hevc ? AVE_9003_HEVC_START_BYTES : AVE_9003_H264_START_BYTES);
        uint8_t *cmd = AveIpcGetCmd(Dev, AVE_BUF_CMD, startLen);
        if (!cmd) {
            st = STATUS_DEVICE_BUSY;
        } else {
            if (counted)
                AveBuildStart26B123(Dev, s, cmd, startLen);
            else
                AveBuildStart9003(Dev, s, cmd, startLen);
            s->Handed = TRUE;
            st = AveIpcSubmit(Dev, AVE_BUF_CMD, startLen, AVE_CMD_SESSION_TIMEOUT_US, TRUE);
            if (NT_SUCCESS(st))
                st = AveIpcSettle(Dev, 10000u);
        }
    }

    if (!NT_SUCCESS(st)) {
        Dev->LastError = (uint32_t)st;
        AveCloseSessionLocked(Dev, s, TRUE);
        return st;
    }

    Out->Status = 0u;
    Out->Stride = s->Stride;
    Out->InputSize = s->InputSize;
    Out->MaxCodedSize = (uint32_t)s->OutputBuf.Size;
    Out->ActiveSlots = s->Slots;
    Out->Level = s->Level;
    Out->InputUserVa = (uint64_t)(ULONG_PTR)s->InputBuf.UserVa;
    Out->OutputUserVa = (uint64_t)(ULONG_PTR)s->OutputBuf.UserVa;
    *OutSess = s;
    return STATUS_SUCCESS;
}

static NTSTATUS
AveEncodeFrameLocked(_Inout_ AVE_DEVICE_STATE *Dev,
                     _Inout_ AVE_SESSION *S,
                     _In_ const AVE_ENCODE_FRAME_IN *In,
                     _Out_ AVE_ENCODE_FRAME_OUT *Out)
{
    RtlZeroMemory(Out, sizeof(*Out));
    Out->Pts = In->Pts;

    if (!S || !S->Active || !S->FwOpen || Dev->Suspended || Dev->ColdSuspended ||
        Dev->FwState != APPLE_AVE_FW_RUNNING)
        return STATUS_DEVICE_NOT_READY;

    uint64_t t0 = AveNowUs();
    BOOLEAN hevc = (S->Codec == APPLE_AVE_CODEC_HEVC);
    uint32_t slotIdx = S->NextSlot % S->Slots;
    S->NextSlot++;
    AVE_SLOT *sl = &S->Slot[slotIdx];
    uint32_t procBuf = AVE_BUF_PROC(S->Index * 7u + slotIdx);
    uint32_t timeoutMs = (In->TimeoutMs != 0u) ? In->TimeoutMs : 5000u;

    /* Wait until this Process command buffer has been acked */
    NTSTATUS st = AveIpcPumpUntil(Dev, timeoutMs, AveCondAcked, &procBuf);
    if (!NT_SUCCESS(st)) {
        Dev->EncodeErrors++;
        Out->Status = (uint32_t)st;
        return STATUS_SUCCESS;
    }

    BOOLEAN counted = AveIsCounted(Dev);
    AVE_DMA_BUF *shdrBuf = (counted && sl->Extra.Cpu) ? &sl->Extra : &sl->Aux;

    /* Clear metadata and HEVC first slice header entry */
    RtlZeroMemory(sl->Meta.Cpu, (size_t)sl->Meta.Size);
    if (hevc && shdrBuf->Cpu)
        RtlZeroMemory(shdrBuf->Cpu, (shdrBuf->Size < AVE_SHDR_ENTRY_BYTES) ? (size_t)shdrBuf->Size : AVE_SHDR_ENTRY_BYTES);

    uint32_t procLen = counted
        ? (hevc ? AVE_26B123_HEVC_PROC_BYTES : AVE_26B123_H264_PROC_BYTES)
        : (hevc ? AVE_9003_HEVC_PROC_BYTES : AVE_9003_H264_PROC_BYTES);
    uint8_t *cmd = AveIpcGetCmd(Dev, procBuf, procLen);
    if (!cmd) {
        Dev->EncodeErrors++;
        Out->Status = (uint32_t)STATUS_DEVICE_BUSY;
        return STATUS_SUCCESS;
    }

    if (In->Bitrate != 0u)
        S->Bitrate = In->Bitrate;
    BOOLEAN forceKey = (In->Flags & APPLE_AVE_ENC_FORCE_KEY) != 0u;
    if (counted)
        AveBuildProcess26B123(Dev, S, cmd, procLen, slotIdx);
    else
        AveBuildProcess9003(Dev, S, cmd, procLen, slotIdx, S->Bitrate, forceKey);

    sl->Busy = TRUE;
    sl->Done = FALSE;
    sl->FwStatus = 0u;

    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

    st = AveIpcSubmit(Dev, procBuf, procLen, AVE_9003_PROC_TIMEOUT_US, FALSE);
    if (!NT_SUCCESS(st)) {
        sl->Busy = FALSE;
        Dev->EncodeErrors++;
        Out->Status = (uint32_t)st;
        return STATUS_SUCCESS;
    }

    uint32_t ord = S->Frames;
    S->Frames++;

    /* Wait for frame completion reply */
    st = AveIpcPumpUntil(Dev, timeoutMs, AveCondSlotDone, sl);
    if (NT_SUCCESS(st) && S->Frames == 1u) {
        /* macOS & Linux protocol: send 1x COMPLETE right after frame 0 completes */
        st = AveCmdSessionScalar(Dev, S, AVE_OP_COMPLETE, 0u, AveSessionArg2(Dev, S));
        if (NT_SUCCESS(st))
            st = AveIpcSettle(Dev, timeoutMs);
    }

    Out->ElapsedUs = (uint32_t)(AveNowUs() - t0);
    AveDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);

    if (!NT_SUCCESS(st)) {
        Dev->EncodeErrors++;
        Out->Status = (uint32_t)st;
        return STATUS_SUCCESS;
    }

    Out->FwStatus = sl->FwStatus;
    if (sl->FwStatus != 0u) {
        Dev->EncodeErrors++;
        Out->Status = (uint32_t)STATUS_IO_DEVICE_ERROR;
        return STATUS_SUCCESS;
    }

    /* Assemble Annex-B output: [meta SPS/PPS/VPS] + [HEVC aux slice hdr] + [coded] */
    uint8_t *dst = S->OutputBuf.Cpu;
    size_t room = (size_t)S->OutputBuf.Size;
    const uint8_t *meta = sl->Meta.Cpu;
    uint32_t codedBytes = AveGet32(meta + 0x120u);
    uint32_t shdrBytes = hevc ? AveGet32(meta + 0x128u) : 0u;
    size_t psBytes = 0;

    int32_t psOff = AveFindMetaParams(meta, (size_t)sl->Meta.Size, hevc);
    if (psOff >= 0) {
        psBytes = AveCopyAnnexB(dst, room, meta + psOff, (size_t)sl->Meta.Size - (size_t)psOff, 16u);
    }

    if (codedBytes == 0u || codedBytes > S->CodedCap ||
        shdrBytes > AVE_SHDR_ENTRY_BYTES ||
        psBytes + shdrBytes + codedBytes > room) {
        Dev->EncodeErrors++;
        Out->Status = (uint32_t)STATUS_DATA_ERROR;
        return STATUS_SUCCESS;
    }

    if (hevc && shdrBytes > 0u && shdrBuf->Cpu)
        RtlCopyMemory(dst + psBytes, shdrBuf->Cpu, shdrBytes);
    RtlCopyMemory(dst + psBytes + shdrBytes, sl->Coded.Cpu, codedBytes);
    size_t totalLen = psBytes + shdrBytes + codedBytes;

    BOOLEAN isKey = FALSE, hasParams = FALSE, hasFiller = FALSE;
    AveScanNals(dst, totalLen, hevc, &isKey, &hasParams, &hasFiller);

    /* CBR filler NAL if firmware didn't emit filler */
    if (S->RcMode == APPLE_AVE_RC_CBR) {
        if (hasFiller)
            S->FwFills = TRUE;
        int64_t budget = (int64_t)(((uint64_t)S->Bitrate * S->FpsDen) / (8ULL * S->FpsNum));
        int64_t vbv = (int64_t)(S->Bitrate / 16u);
        int64_t excess = S->CbrSurplus + budget - (int64_t)totalLen - vbv;
        if (!S->FwFills && excess > 7) {
            int64_t maxPad = (int64_t)(room - totalLen);
            int64_t pad = (excess < maxPad) ? excess : maxPad;
            if (pad > 7) {
                uint8_t *f = dst + totalLen;
                f[0] = 0u; f[1] = 0u; f[2] = 0u; f[3] = 1u;
                if (hevc) {
                    f[4] = (38u << 1);
                    f[5] = 1u;
                    RtlFillMemory(f + 6, (size_t)(pad - 7), 0xffu);
                } else {
                    f[4] = 12u;
                    RtlFillMemory(f + 5, (size_t)(pad - 6), 0xffu);
                }
                f[pad - 1] = 0x80u;
                totalLen += (size_t)pad;
            }
        }
        S->CbrSurplus += budget - (int64_t)totalLen;
    }

    sl->Done = FALSE;
    Dev->FramesEncoded++;

    Out->Status = 0u;
    Out->CodedBytes = (uint32_t)totalLen;
    Out->ParamSetBytes = (uint32_t)psBytes;
    Out->SliceHdrBytes = shdrBytes;
    Out->IsKeyframe = isKey ? 1u : 0u;
    Out->FrameOrdinal = ord;
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- Engine Selection */

static AVE_DEVICE_STATE *
AveSelectEngineForDevObj(_In_ PDEVICE_OBJECT DeviceObject, _In_ BOOLEAN ForNewSession)
{
    AVE_DEV_EXT *ext = (AVE_DEV_EXT *)DeviceObject->DeviceExtension;
    if (ext && ext->Pinned) {
        if (ext->EngineIdx < g_AveMgr.EngineCount)
            return g_AveMgr.Engines[ext->EngineIdx];
        return NULL;
    }

    if (g_AveMgr.EngineCount == 0u)
        return NULL;

    if (!ForNewSession) {
        for (uint32_t i = 0; i < g_AveMgr.EngineCount; ++i) {
            AVE_DEVICE_STATE *e = g_AveMgr.Engines[i];
            if (e && (e->Ready || e->Verified) && e->FwState != APPLE_AVE_FW_BROKEN)
                return e;
        }
        return g_AveMgr.Engines[0];
    }

    /* Load-balance new sessions across ready engines with the fewest active sessions. */
    AVE_DEVICE_STATE *best = NULL;
    uint32_t bestActive = 0xffffffffu;
    for (uint32_t i = 0; i < g_AveMgr.EngineCount; ++i) {
        AVE_DEVICE_STATE *e = g_AveMgr.Engines[i];
        if (!e)
            continue;
        BOOLEAN ok = (e->Ready || e->Verified) && (e->FwState != APPLE_AVE_FW_BROKEN);
        if (!ok)
            continue;
        if (e->ActiveSessions < AVE_MAX_SESSIONS && e->ActiveSessions < bestActive) {
            best = e;
            bestActive = e->ActiveSessions;
        }
    }
    return best ? best : g_AveMgr.Engines[0];
}

/* --------------------------------------------------------- IRP Dispatch */

static NTSTATUS
AveCreate(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    AVE_HANDLE_CTX *ctx = (AVE_HANDLE_CTX *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(AVE_HANDLE_CTX), AVE_POOL_TAG);
    if (!ctx) {
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(ctx, sizeof(*ctx));
    ExInitializeFastMutex(&ctx->Lock);
    irpSp->FileObject->FsContext = ctx;

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS
AveCleanup(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    AVE_HANDLE_CTX *ctx = (AVE_HANDLE_CTX *)irpSp->FileObject->FsContext;
    if (ctx) {
        ExAcquireFastMutex(&ctx->Lock);
        AVE_DEVICE_STATE *eng = ctx->Eng;
        AVE_SESSION *s = ctx->Sess;
        ctx->Sess = NULL;
        ctx->Eng = NULL;
        ExReleaseFastMutex(&ctx->Lock);
        if (s && eng) {
            ExAcquireFastMutex(&eng->HwLock);
            AveCloseSessionLocked(eng, s, TRUE);
            ExReleaseFastMutex(&eng->HwLock);
        }
    }
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS
AveClose(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    AVE_HANDLE_CTX *ctx = (AVE_HANDLE_CTX *)irpSp->FileObject->FsContext;
    if (ctx) {
        if (ctx->Sess && ctx->Eng) {
            ExAcquireFastMutex(&ctx->Eng->HwLock);
            AveCloseSessionLocked(ctx->Eng, ctx->Sess, FALSE);
            ExReleaseFastMutex(&ctx->Eng->HwLock);
            ctx->Sess = NULL;
            ctx->Eng = NULL;
        }
        ExFreePoolWithTag(ctx, AVE_POOL_TAG);
        irpSp->FileObject->FsContext = NULL;
    }
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS
AveDeviceControl(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = irpSp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = irpSp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = irpSp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf = Irp->AssociatedIrp.SystemBuffer;
    AVE_HANDLE_CTX *ctx = (AVE_HANDLE_CTX *)irpSp->FileObject->FsContext;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (!ctx || g_AveMgr.EngineCount == 0u) {
        status = STATUS_DEVICE_NOT_READY;
        goto done;
    }

    switch (code) {
    case IOCTL_AVE_GET_CAPS:
        if (outLen < sizeof(AVE_CAPS_OUT)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        {
            AVE_DEVICE_STATE *eng = AveSelectEngineForDevObj(DeviceObject, FALSE);
            if (!eng) {
                status = STATUS_DEVICE_NOT_READY;
                break;
            }
            ExAcquireFastMutex(&eng->HwLock);
            AVE_CAPS_OUT *out = (AVE_CAPS_OUT *)buf;
            RtlZeroMemory(out, sizeof(*out));
            BOOLEAN avail = !eng->Suspended && (eng->Ready || eng->Verified) &&
                            (eng->FwState != APPLE_AVE_FW_BROKEN);
            out->AbiVersion = APPLE_AVE_ABI_VERSION;
            out->Ready = avail ? 1u : 0u;
            out->FwState = eng->FwState;
            out->Capabilities = avail ? (APPLE_AVE_CAP_H264 | APPLE_AVE_CAP_HEVC) : 0u;
            out->LayoutId = eng->LayoutId;
            out->BootStage = eng->BootStage;
            out->BootDeviceId = eng->BootDeviceId;
            out->DeviceType = eng->DeviceType;
            out->TextSize = eng->TextSize;
            out->DataSize = eng->DataSize;
            out->TextCrc32 = eng->TextCrc32;
            out->DataCrc32 = eng->DataCrc32;
            for (uint32_t i = 0; i < 4u; ++i)
                out->Hello[i] = eng->Hello[i];
            if (eng->Powered && eng->Coproc) {
                out->CoprocCtrl = AveRead32(eng->Coproc, eng->Prof->Regs->Ctrl);
                out->CoprocStatus = AveRead32(eng->Coproc, eng->Prof->Regs->Status);
            }
            out->BootArgAfter = eng->BootArgAfter;
            if (eng->Powered && eng->Mbox)
                out->MboxStatus = AveRead32(eng->Mbox, AVE_MBOX_STATUS);
            out->DartVersion = eng->DartVersion;
            out->DartVaWidth = eng->DartVaWidth;
            out->DartPaWidth = eng->DartPaWidth;
            out->DartPageSize = eng->DartPageSize;
            out->IoSlots = eng->RingIo.Slots;
            out->T2hSlots = eng->RingT2h.Slots;
            out->LastError = eng->LastError;
            uint32_t derr = 0;
            uint64_t daddr = 0;
            if (eng->Powered)
                AveDartCaptureFault(eng, &derr, &daddr);
            out->LastDartError = eng->LastDartError;
            out->LastDartFaultAddr = eng->LastDartFaultAddr;
            out->Vcbar = eng->Vcbar;
            out->IpcFwBase = eng->IpcFwBase;
            out->FramesEncoded = eng->FramesEncoded;
            out->EncodeErrors = eng->EncodeErrors;
            out->ColdBoots = eng->ColdBoots;
            out->ActiveSessions = eng->ActiveSessions;
            AveCaptureFwLogTail(eng, out->FwLogTail);
            if (eng->LastReplyStatus != 0u) {
                static const char kHex[] = "0123456789abcdef";
                char tag[48];
                size_t k = 0;
                const char *p = " [REP op=";
                while (*p) tag[k++] = *p++;
                tag[k++] = kHex[(eng->LastReplyOp >> 4) & 0xfu];
                tag[k++] = kHex[eng->LastReplyOp & 0xfu];
                p = " st=0x";
                while (*p) tag[k++] = *p++;
                for (int sh = 28; sh >= 0; sh -= 4)
                    tag[k++] = kHex[(eng->LastReplyStatus >> sh) & 0xfu];
                tag[k++] = ']';
                tag[k] = '\0';
                size_t cur = 0;
                while (cur < sizeof(out->FwLogTail) - 1u && out->FwLogTail[cur] != '\0')
                    cur++;
                for (size_t i = 0; i < k && cur + 1u < sizeof(out->FwLogTail); ++i)
                    out->FwLogTail[cur++] = tag[i];
                out->FwLogTail[cur] = '\0';
            }
            ExReleaseFastMutex(&eng->HwLock);
            status = STATUS_SUCCESS;
            info = sizeof(AVE_CAPS_OUT);
        }
        break;

    case IOCTL_AVE_OPEN_SESSION:
        if (inLen < sizeof(AVE_OPEN_SESSION_IN) || outLen < sizeof(AVE_OPEN_SESSION_OUT)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        ExAcquireFastMutex(&ctx->Lock);
        if (ctx->Sess != NULL) {
            ExReleaseFastMutex(&ctx->Lock);
            status = STATUS_ALREADY_COMMITTED;
            break;
        }
        {
            AVE_DEVICE_STATE *eng = AveSelectEngineForDevObj(DeviceObject, TRUE);
            if (!eng) {
                ExReleaseFastMutex(&ctx->Lock);
                status = STATUS_DEVICE_NOT_READY;
                break;
            }
            AVE_OPEN_SESSION_IN req;
            AVE_OPEN_SESSION_OUT resp;
            RtlCopyMemory(&req, buf, sizeof(req));
            ExAcquireFastMutex(&eng->HwLock);
            status = AveOpenSessionLocked(eng, &req, &ctx->Sess, &resp);
            ExReleaseFastMutex(&eng->HwLock);
            if (NT_SUCCESS(status)) {
                ctx->Eng = eng;
                RtlCopyMemory(buf, &resp, sizeof(resp));
                info = sizeof(resp);
            }
        }
        ExReleaseFastMutex(&ctx->Lock);
        break;

    case IOCTL_AVE_ENCODE_FRAME:
        if (inLen < sizeof(AVE_ENCODE_FRAME_IN) || outLen < sizeof(AVE_ENCODE_FRAME_OUT)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        ExAcquireFastMutex(&ctx->Lock);
        if (!ctx->Sess || !ctx->Eng) {
            ExReleaseFastMutex(&ctx->Lock);
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        {
            AVE_DEVICE_STATE *eng = ctx->Eng;
            AVE_ENCODE_FRAME_IN req;
            AVE_ENCODE_FRAME_OUT resp;
            RtlCopyMemory(&req, buf, sizeof(req));
            ExAcquireFastMutex(&eng->HwLock);
            status = AveEncodeFrameLocked(eng, ctx->Sess, &req, &resp);
            ExReleaseFastMutex(&eng->HwLock);
            if (NT_SUCCESS(status)) {
                RtlCopyMemory(buf, &resp, sizeof(resp));
                info = sizeof(resp);
            }
        }
        ExReleaseFastMutex(&ctx->Lock);
        break;

    case IOCTL_AVE_CLOSE_SESSION:
        ExAcquireFastMutex(&ctx->Lock);
        {
            AVE_DEVICE_STATE *eng = ctx->Eng;
            AVE_SESSION *s = ctx->Sess;
            ctx->Sess = NULL;
            ctx->Eng = NULL;
            if (s && eng) {
                ExAcquireFastMutex(&eng->HwLock);
                AveCloseSessionLocked(eng, s, TRUE);
                ExReleaseFastMutex(&eng->HwLock);
            }
        }
        ExReleaseFastMutex(&ctx->Lock);
        status = STATUS_SUCCESS;
        info = 0;
        break;

    case IOCTL_AVE_RESET:
        {
            AVE_DEVICE_STATE *eng = AveSelectEngineForDevObj(DeviceObject, FALSE);
            if (!eng) {
                status = STATUS_DEVICE_NOT_READY;
                break;
            }
            uint32_t devId = 0u, devType = 0u;
            if (inLen >= sizeof(AVE_RESET_IN)) {
                const AVE_RESET_IN *rin = (const AVE_RESET_IN *)buf;
                devId = rin->BootDeviceId;
                devType = rin->DeviceType;
            }
            ExAcquireFastMutex(&eng->HwLock);
            if (eng->Suspended) {
                status = STATUS_DEVICE_NOT_READY;
            } else if (eng->ActiveSessions != 0u) {
                status = STATUS_DEVICE_BUSY;
            } else {
                AveFwColdResetLocked(eng);
                eng->ColdSuspended = FALSE;
                eng->DataDirty = TRUE;
                status = AveFwBootWithFallbackLocked(eng, devId, devType);
            }
            ExReleaseFastMutex(&eng->HwLock);
            info = 0;
        }
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

done:
    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

/* --------------------------------------------------------- DriverEntry / Unload */

static void
AveCleanupHardware(_Inout_ AVE_DEVICE_STATE *Dev)
{
    const AVE_ENGINE_PROFILE *p = Dev->Prof;
    AveFwQuiesceAndPowerOffLocked(Dev);
    AveDmaFree(Dev, &Dev->Heap, FALSE);
    AveDmaFree(Dev, &Dev->Log, FALSE);
    AveDmaFree(Dev, &Dev->BootCfg, FALSE);
    AveDmaFree(Dev, &Dev->Ipc, FALSE);
    AveDartTeardown(Dev);
    if (Dev->DataPristine) {
        ExFreePoolWithTag(Dev->DataPristine, AVE_POOL_TAG);
        Dev->DataPristine = NULL;
    }
    if (p) {
        if (Dev->Coproc) { MmUnmapIoSpace(Dev->Coproc, p->CoprocSize); Dev->Coproc = NULL; }
        if (Dev->Mbox) { MmUnmapIoSpace(Dev->Mbox, p->MboxSize); Dev->Mbox = NULL; }
        if (Dev->Dart1) { MmUnmapIoSpace(Dev->Dart1, p->DartSize); Dev->Dart1 = NULL; }
        if (Dev->Dart0) { MmUnmapIoSpace(Dev->Dart0, p->DartSize); Dev->Dart0 = NULL; }
        if (Dev->PmgrSub) { MmUnmapIoSpace(Dev->PmgrSub, 0x4000u); Dev->PmgrSub = NULL; }
        if (Dev->Pmgr0) { MmUnmapIoSpace(Dev->Pmgr0, 0x4000u); Dev->Pmgr0 = NULL; }
        if (Dev->Pmgr) { MmUnmapIoSpace(Dev->Pmgr, p->PmgrSize); Dev->Pmgr = NULL; }
    }
}

static void
AveUnload(_In_ PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    static const PCWSTR engSyms[AVE_MAX_ENGINES] = {
        APPLE_AVE_DOS0_NAME, APPLE_AVE_DOS1_NAME
    };

    if (g_AveMgr.PowerCallbackReg) {
        ExUnregisterCallback(g_AveMgr.PowerCallbackReg);
        g_AveMgr.PowerCallbackReg = NULL;
    }
    if (g_AveMgr.PowerCallbackObj) {
        ObDereferenceObject(g_AveMgr.PowerCallbackObj);
        g_AveMgr.PowerCallbackObj = NULL;
    }

    if (g_AveMgr.SymAutoCreated) {
        UNICODE_STRING symLink;
        RtlInitUnicodeString(&symLink, APPLE_AVE_DOS_DEVICE_NAME);
        (void)IoDeleteSymbolicLink(&symLink);
        g_AveMgr.SymAutoCreated = FALSE;
    }
    for (uint32_t i = 0; i < AVE_MAX_ENGINES; ++i) {
        if (g_AveMgr.SymEngineCreated[i]) {
            UNICODE_STRING symLink;
            RtlInitUnicodeString(&symLink, engSyms[i]);
            (void)IoDeleteSymbolicLink(&symLink);
            g_AveMgr.SymEngineCreated[i] = FALSE;
        }
        if (g_AveMgr.DevEngine[i]) {
            IoDeleteDevice(g_AveMgr.DevEngine[i]);
            g_AveMgr.DevEngine[i] = NULL;
        }
    }
    if (g_AveMgr.DevAuto) {
        IoDeleteDevice(g_AveMgr.DevAuto);
        g_AveMgr.DevAuto = NULL;
    }
    for (uint32_t i = 0; i < g_AveMgr.EngineCount; ++i) {
        if (g_AveMgr.Engines[i]) {
            AveCleanupHardware(g_AveMgr.Engines[i]);
            ExFreePoolWithTag(g_AveMgr.Engines[i], AVE_POOL_TAG);
            g_AveMgr.Engines[i] = NULL;
        }
    }
    g_AveMgr.EngineCount = 0u;
}

static NTSTATUS
AveSnapshotPreloadedFw(_Inout_ AVE_DEVICE_STATE *Dev)
{
    PHYSICAL_ADDRESS pa;
    BOOLEAN crcFromHandoff = FALSE;

    if (Dev->Prof->SocId == 0x8152u) {
        AVE_J804_HANDOFF ho;
        if (!AveReadJ804Handoff(&ho))
            return STATUS_DEVICE_DOES_NOT_EXIST;
        Dev->TextPhys = ho.TextPhys;
        Dev->TextSize = ho.TextSize;
        Dev->DataPhys = ho.DataPhys;
        Dev->DataSize = ho.DataSize;
        Dev->TextCrc32 = ho.TextCrc32;
        crcFromHandoff = TRUE;
    } else {
        AVE_ADT_SEG_INFO seg;
        if (AveLookupAdtSegments(Dev->Prof->SocId, Dev->Prof->AdtNodeName, &seg)) {
            Dev->TextPhys = seg.TextPhys;
            Dev->TextSize = seg.TextSize;
            Dev->DataPhys = seg.DataPhys;
            Dev->DataSize = seg.DataSize;
        } else if (Dev->Prof->FallbackTextPhys != 0ULL && Dev->Prof->FallbackTextSize != 0u) {
            Dev->TextPhys = Dev->Prof->FallbackTextPhys;
            Dev->TextSize = Dev->Prof->FallbackTextSize;
            Dev->DataPhys = Dev->Prof->FallbackDataPhys;
            Dev->DataSize = Dev->Prof->FallbackDataSize;
        } else {
            return STATUS_DEVICE_DOES_NOT_EXIST;
        }
    }

    if (!crcFromHandoff) {
        /* Compute __TEXT CRC32 (and check known 26B123 vs 9003.78.0 builds) */
        pa.QuadPart = (LONGLONG)Dev->TextPhys;
        PVOID tva = MmMapIoSpace(pa, Dev->TextSize, MmCached);
        if (!tva)
            return STATUS_INSUFFICIENT_RESOURCES;
        Dev->TextCrc32 = AveCrc32((const uint8_t *)tva, Dev->TextSize);
        MmUnmapIoSpace(tva, Dev->TextSize);
    }

    if (Dev->TextCrc32 == AVE_FW_TEXT_CRC_T6031_26B123 ||
        Dev->TextCrc32 == AVE_FW_TEXT_CRC_T8122_26B123 ||
        Dev->TextCrc32 == AVE_FW_TEXT_CRC_T8132_26B123 ||
        Dev->Prof->SocId == 0x8152u) {
        Dev->LayoutId = APPLE_AVE_LAYOUT_26B123;
    } else if ((Dev->Prof->SocId == 0x6030u || Dev->Prof->SocId == 0x6031u) &&
               (Dev->TextSize == 0x154000u || Dev->TextSize == 0x134000u)) {
        Dev->LayoutId = APPLE_AVE_LAYOUT_26B123;
    } else if (Dev->TextSize == 0x14C000u) {
        Dev->LayoutId = APPLE_AVE_LAYOUT_9003_78_0;
    } else {
        Dev->LayoutId = APPLE_AVE_LAYOUT_UNKNOWN;
    }

    /* Snapshot pristine __DATA before first boot */
    Dev->DataPristine = (PUCHAR)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, Dev->DataSize, AVE_POOL_TAG);
    if (!Dev->DataPristine)
        return STATUS_INSUFFICIENT_RESOURCES;

    pa.QuadPart = (LONGLONG)Dev->DataPhys;
    PVOID dva = MmMapIoSpace(pa, Dev->DataSize, MmCached);
    if (!dva)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(Dev->DataPristine, dva, Dev->DataSize);
    Dev->DataCrc32 = AveCrc32(Dev->DataPristine, Dev->DataSize);
    MmUnmapIoSpace(dva, Dev->DataSize);
    return STATUS_SUCCESS;
}

static NTSTATUS
AveInitHardware(_Inout_ AVE_DEVICE_STATE *Dev)
{
    const AVE_ENGINE_PROFILE *p = Dev->Prof;
    PHYSICAL_ADDRESS pa;

    NTSTATUS st = AveSnapshotPreloadedFw(Dev);
    if (!NT_SUCCESS(st)) {
        Dev->LastError = (uint32_t)st;
        return st;
    }

    pa.QuadPart = (LONGLONG)p->PmgrBase;
    Dev->Pmgr = (PUCHAR)MmMapIoSpace(pa, p->PmgrSize, MmNonCached);
    if (p->UsePmgr2Psd) {
        pa.QuadPart = (LONGLONG)0x300700000ULL;
        Dev->Pmgr0 = (PUCHAR)MmMapIoSpace(pa, 0x4000u, MmNonCached);
        pa.QuadPart = (LONGLONG)0x300708000ULL;
        Dev->PmgrSub = (PUCHAR)MmMapIoSpace(pa, 0x4000u, MmNonCached);
    }
    pa.QuadPart = (LONGLONG)p->Dart0Base;
    Dev->Dart0 = (PUCHAR)MmMapIoSpace(pa, p->DartSize, MmNonCached);
    if (p->Dart1Base != 0ULL) {
        pa.QuadPart = (LONGLONG)p->Dart1Base;
        Dev->Dart1 = (PUCHAR)MmMapIoSpace(pa, p->DartSize, MmNonCached);
    } else {
        Dev->Dart1 = NULL;
    }
    pa.QuadPart = (LONGLONG)p->MboxBase;
    Dev->Mbox = (PUCHAR)MmMapIoSpace(pa, p->MboxSize, MmNonCached);
    pa.QuadPart = (LONGLONG)p->CoprocBase;
    Dev->Coproc = (PUCHAR)MmMapIoSpace(pa, p->CoprocSize, MmNonCached);

    if (!Dev->Pmgr || !Dev->Dart0 || (p->Dart1Base != 0ULL && !Dev->Dart1) ||
        !Dev->Mbox || !Dev->Coproc) {
        Dev->LastError = (uint32_t)STATUS_INSUFFICIENT_RESOURCES;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    st = AvePmgrPowerOn(Dev);
    if (!NT_SUCCESS(st)) {
        Dev->LastError = (uint32_t)st;
        return st;
    }

    st = AveDartInit(Dev);
    if (!NT_SUCCESS(st)) {
        Dev->LastError = (uint32_t)st;
        return st;
    }

    /* Boot firmware on driver startup (leaves diagnostics in Caps if anything rejects) */
    st = AveFwBootWithFallbackLocked(Dev, 0u, 0u);
    return st;
}

static VOID AveApplyLpacDeviceDacl(PDEVICE_OBJECT DevObj)
{
    /* Apply a protected DACL granting SY/BA full access and AU/AC/LPAC
     * (S-1-15-2-2, ALL RESTRICTED APPLICATION PACKAGES) RW access so Chromium
     * and Edge LPAC GPU sandboxes can open \\.\AppleAve directly without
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

    PACL dacl = (PACL)ExAllocatePool2(POOL_FLAG_PAGED, aclLen, AVE_POOL_TAG);
    if (!dacl) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleAve: LPAC DACL allocation failed (aclLen=%lu)\n", aclLen);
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
                   "AppleAve: failed to apply LPAC device DACL (st=0x%08x)\n", (unsigned)st);
    }
    ExFreePoolWithTag(dacl, AVE_POOL_TAG);
}

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    UNREFERENCED_PARAMETER(RegistryPath);
    RtlZeroMemory(&g_AveMgr, sizeof(g_AveMgr));

    g_AveMgr.SocId = AveDetectSocFromAdt();
    if (g_AveMgr.SocId == 0u)
        return STATUS_NOT_SUPPORTED;
    uint32_t numProfiles = (g_AveMgr.SocId == 0x6031u) ? 2u : 1u;

    for (uint32_t i = 0; i < numProfiles; ++i) {
        const AVE_ENGINE_PROFILE *prof = (g_AveMgr.SocId == 0x8152u)
            ? &g_AveProfT8152
            : ((g_AveMgr.SocId == 0x6030u)
                ? &g_AveProfT6030
                : ((g_AveMgr.SocId == 0x6031u) ? &g_AveProfT6031[i] : &g_AveProfT8142));

        /* On T6031, skip ave1 cleanly if iBoot did not preload it. */
        if (i > 0u) {
            AVE_ADT_SEG_INFO probe;
            if (!AveLookupAdtSegments(prof->SocId, prof->AdtNodeName, &probe))
                continue;
        }

        AVE_DEVICE_STATE *eng = (AVE_DEVICE_STATE *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(AVE_DEVICE_STATE), AVE_POOL_TAG);
        if (!eng) {
            AveUnload(DriverObject);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(eng, sizeof(*eng));
        eng->Prof = prof;
        ExInitializeFastMutex(&eng->HwLock);
        ExInitializeFastMutex(&eng->DartLock);
        g_AveMgr.Engines[g_AveMgr.EngineCount++] = eng;
    }

    if (g_AveMgr.EngineCount == 0u)
        return STATUS_DEVICE_DOES_NOT_EXIST;

    UNICODE_STRING devName, symLink, sddl;
    RtlInitUnicodeString(&devName, APPLE_AVE_DEVICE_NAME);
    RtlInitUnicodeString(&symLink, APPLE_AVE_DOS_DEVICE_NAME);
    /* Allow Authenticated Users and AppContainer (UWP/Store/sandboxed media apps) RW access. */
    RtlInitUnicodeString(&sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)(A;;GRGW;;;AC)");

    NTSTATUS st = IoCreateDeviceSecure(
        DriverObject, sizeof(AVE_DEV_EXT), &devName, FILE_DEVICE_APPLE_AVE,
        FILE_DEVICE_SECURE_OPEN, FALSE, &sddl, NULL, &g_AveMgr.DevAuto);
    if (!NT_SUCCESS(st)) {
        AveUnload(DriverObject);
        return st;
    }
    AveApplyLpacDeviceDacl(g_AveMgr.DevAuto);
    {
        AVE_DEV_EXT *ext = (AVE_DEV_EXT *)g_AveMgr.DevAuto->DeviceExtension;
        ext->Pinned = FALSE;
        ext->EngineIdx = 0u;
    }

    st = IoCreateSymbolicLink(&symLink, &devName);
    if (!NT_SUCCESS(st)) {
        AveUnload(DriverObject);
        return st;
    }
    g_AveMgr.SymAutoCreated = TRUE;

    /* Create per-engine pinned symlinks \\.\AppleAve0 and \\.\AppleAve1 when multi-engine. */
    if (g_AveMgr.EngineCount > 1u) {
        static const PCWSTR engDevs[AVE_MAX_ENGINES] = {
            APPLE_AVE_DEV0_NAME, APPLE_AVE_DEV1_NAME
        };
        static const PCWSTR engSyms[AVE_MAX_ENGINES] = {
            APPLE_AVE_DOS0_NAME, APPLE_AVE_DOS1_NAME
        };
        for (uint32_t i = 0; i < g_AveMgr.EngineCount; ++i) {
            UNICODE_STRING edev, esym;
            RtlInitUnicodeString(&edev, engDevs[i]);
            RtlInitUnicodeString(&esym, engSyms[i]);
            st = IoCreateDeviceSecure(
                DriverObject, sizeof(AVE_DEV_EXT), &edev, FILE_DEVICE_APPLE_AVE,
                FILE_DEVICE_SECURE_OPEN, FALSE, &sddl, NULL, &g_AveMgr.DevEngine[i]);
            if (NT_SUCCESS(st)) {
                AveApplyLpacDeviceDacl(g_AveMgr.DevEngine[i]);
                AVE_DEV_EXT *ext = (AVE_DEV_EXT *)g_AveMgr.DevEngine[i]->DeviceExtension;
                ext->Pinned = TRUE;
                ext->EngineIdx = i;
                if (NT_SUCCESS(IoCreateSymbolicLink(&esym, &edev)))
                    g_AveMgr.SymEngineCreated[i] = TRUE;
                g_AveMgr.DevEngine[i]->Flags &= ~DO_DEVICE_INITIALIZING;
            }
        }
    }

    DriverObject->DriverUnload = AveUnload;
    DriverObject->MajorFunction[IRP_MJ_CREATE] = AveCreate;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP] = AveCleanup;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = AveClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = AveDeviceControl;

    /* Initialize hardware + boot AVE firmware on each discovered engine */
    for (uint32_t i = 0; i < g_AveMgr.EngineCount; ++i)
        (void)AveInitHardware(g_AveMgr.Engines[i]);

    /* Register \Callback\PowerState so AVE engines quiesce cleanly before S4/Fast Startup. */
    {
        UNICODE_STRING cbName;
        OBJECT_ATTRIBUTES cbOa;
        RtlInitUnicodeString(&cbName, L"\\Callback\\PowerState");
        InitializeObjectAttributes(&cbOa, &cbName, OBJ_CASE_INSENSITIVE, NULL, NULL);
        NTSTATUS cbSt = ExCreateCallback(&g_AveMgr.PowerCallbackObj, &cbOa, FALSE, TRUE);
        if (NT_SUCCESS(cbSt) && g_AveMgr.PowerCallbackObj) {
            g_AveMgr.PowerCallbackReg = ExRegisterCallback(
                g_AveMgr.PowerCallbackObj, AvePowerStateCallback, NULL);
            if (!g_AveMgr.PowerCallbackReg) {
                ObDereferenceObject(g_AveMgr.PowerCallbackObj);
                g_AveMgr.PowerCallbackObj = NULL;
            }
        } else {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleAve: \\Callback\\PowerState unavailable (st=0x%08x)\n",
                       (unsigned)cbSt);
        }
    }

    g_AveMgr.DevAuto->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}
