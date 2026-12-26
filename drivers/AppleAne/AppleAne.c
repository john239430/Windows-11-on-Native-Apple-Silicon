/* SPDX-License-Identifier: MIT */
/*
 * AppleAne.sys - Apple M5 (T8142 / J813) H17 Neural Engine Kernel Driver.
 *
 * Non-PnP WDM ARM64 kernel driver exposing \\.\AppleAne:
 *   - Discovers iBoot-preloaded H17 ANE __TEXT/__DATA (and ISP/AVE/BT metadata)
 *     from Aura's identity-mapped live ADT in RAM-LOW
 *   - Powers on T8142 ANE cold state (PMGR ANE_SYS +0x2e8, ANE_CPU +0xc000,
 *     PWGATE +0xc/+0x30, ANE_TDBASE +0xc008)
 *   - Initializes Coherency Engine (+0x18a4000) BEFORE any scratch access and
 *     applies all 25 T8142 engine bus-bridge register updates
 *   - Initializes SID 0 ONLY across all three T8142 ANE DARTs (rev 0x204,
 *     3-level 42-bit VA, 16 KiB pages), leaving SIDs 1..15 untouched
 *   - Maps private copies of preloaded __TEXT/__DATA (preserving pristine
 *     snapshots for clean cold restarts), heap tail, 256 KiB pool, 64 KiB IPC,
 *     15 MiB heap, and 4 DAPF MMIO pages; programs and verifies 4 DAPF records
 *   - Runs scratch-cell handshake (+0x1880028), parses/arms 8-channel ring
 *     IPC with SHAREDMALLOC allocation/reuse/free, and executes startup
 *     commands (0x04, START, SET_SNE_PMU_BASE2, CONFIG_GET, RESOURCE_INFO)
 *   - Exposes LOAD_PROGRAM, EXECUTE (POWER_GATE + EXECUTE + EVENT_REPORT),
 *     UNLOAD_PROGRAM, and clean cold POWER_CYCLE via \\.\AppleAne IOCTLs
 */

#include <ntifs.h>
#ifndef APPLE_ANE_MCDM
#include <wdmsec.h>
#endif
#include <intrin.h>

#include "AppleDartCore.h"
#include "AppleAdtCore.h"
#include "AppleAneIoctl.h"
#include "AppleAneHw.h"
#include "AppleAnePeer.h"

#define ANE_POOL_TAG                  'enAA'

/* T8142 (J813 / M5) hardware physical addresses (t8142-peripherals.dtsi) */
#define ANE_ENGINE_BASE_PHYS          0x420000000ULL
#define ANE_ENGINE_MAP_SIZE           0x2000000u
#define ANE_PMGR_BASE_PHYS            0x380700000ULL
#define ANE_PMGR_MAP_SIZE             0x18000u
#define ANE_PWGATE_BASE_PHYS          0x380727640ULL
#define ANE_PWGATE_MAP_SIZE           0x1000u
#define ANE_PWGATE_PAGE_OFF           0x640u /* 0x380727640 page-aligned offset */

#define ANE_DART0_BASE_PHYS           0x421800000ULL
#define ANE_DART1_BASE_PHYS           0x421820000ULL
#define ANE_DART2_BASE_PHYS           0x421840000ULL
#define ANE_DART_MAP_SIZE             0xC000u
#define ANE_DART_COUNT                3u
#define ANE_DART_MAX_COUNT            4u

/* J804 (T8152 / M6) H18 ANE handoff + HVC constants */
#define ANE_T8152_ENGINE_BASE_PHYS    0x418000000ULL
#define ANE_T8152_ENGINE_MAP_SIZE     0x1970000u
#define ANE_T8152_PMGR0_BASE_PHYS     0x300700000ULL
#define ANE_T8152_PMGR_SUB_PHYS       0x30070C000ULL
#define ANE_T8152_PSD_BASE_PHYS       0x303A10000ULL
#define ANE_T8152_HANDOFF_PA          0xF7002C000ULL
#define ANE_T8152_HANDOFF_SIZE        0x4000u
#define ANE_T8152_HANDOFF_MAGIC       0x454E384Au /* "J8NE" */
#define ANE_T8152_MBOX_ALIAS_PA       0xF70034000ULL
#define ANE_T8152_MBOX_ALIAS_SIZE     0x4000u
#define ANE_T8152_MEDIA_CAPS_CALL     0x4A384D4544434150ULL /* "J8MEDCAP" */
#define ANE_T8152_MEDIA_CAPS_ACK      0x4A384D45444F4BULL   /* "J8MEDOK\0" */
#define ANE_T8152_MEDIA_CAP_ANE       (1ULL << 4)
#define ANE_T8152_TLBI_CALL           0x414E45544C420001ULL /* "ANETLB\0\1" */

#pragma pack(push, 1)
typedef struct _ANE_J804_DAPF_ENTRY {
    uint64_t Start;
    uint64_t End;
} ANE_J804_DAPF_ENTRY;

typedef struct _ANE_J804_HANDOFF {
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
    uint32_t AneType;
    uint64_t EnginePa;
    uint64_t MboxAliasPa;
    uint64_t PsdPa;
    uint64_t Pmgr0Pa;
    uint64_t PmgrSubPa;
    uint64_t TlbiHvcCall;
    uint32_t DapfCount;
    uint32_t Reserved;
    ANE_J804_DAPF_ENTRY Dapf[5];
} ANE_J804_HANDOFF;
#pragma pack(pop)

/* PMGR offsets */
#define ANE_PMGR_SYS_OFF              0x02e8u
#define ANE_PMGR_CPU_OFF              0xc000u
#define ANE_PMGR_SUBBLOCK_OFF         0xc008u
#define ANE_PMGR_PS_OFF               0x300u
#define ANE_PMGR_PS_OFF_MASK          0x8ffu
#define ANE_PMGR_PS_BUSY              (1u << 11)
#define ANE_PMGR_PS_UNLATCH           (1u << 12)

/* PWGATE offsets relative to 0x380727640 */
#define ANE_PWGATE_REQ_OFF            0x0cu
#define ANE_PWGATE_ACK_OFF            0x30u

/* Engine register offsets */
#define ANE_RVBAR_OFF                 0x1050000u
#define ANE_WRAPPER_CTRL_OFF          0x1600044u
#define ANE_WRAPPER_STATUS_OFF        0x1600048u
#define ANE_DAPF_BASE_OFF             0x1810000u
#define ANE_SCRATCH_OFF               0x1880028u
#define ANE_DOORBELL_OFF              0x1884000u
#define ANE_IRQ_STATUS_OFF            0x188c000u
#define ANE_IRQ_ACK_OFF               0x1890000u
#define ANE_CE_BASE_OFF               0x18a4000u
#define ANE_TELEMETRY_OFF             0x196c000u

/* T8110/T8142 DART registers (SID 0 ONLY) */
#define ANE_DART_PARAMS1              0x0000u
#define ANE_DART_PARAMS2              0x0004u
#define ANE_DART_PARAMS3              0x0008u
#define ANE_DART_PARAMS4              0x000cu
#define ANE_DART_TLB_CMD              0x0080u
#define ANE_DART_TLB_CMD_BUSY         (1u << 31)
#define ANE_DART_TLB_CMD_V2           (1u << 15)
#define ANE_DART_TLB_CMD_FLUSH_SID    (1u << 8)
#define ANE_DART_ERROR                0x0100u
#define ANE_DART_ERROR_FLAG           (1u << 31)
#define ANE_DART_ERROR_ADDR_LO        0x0170u
#define ANE_DART_ERROR_ADDR_HI        0x0174u
#define ANE_DART_PROTECT              0x0200u
#define ANE_DART_UNPROTECT            0x0208u
#define ANE_DART_PORT_BUSY_BASE       0x0230u
#define ANE_DART_CTC_FLUSH            0x0600u
#define ANE_DART_STREAM_ENABLE        0x0c00u
#define ANE_DART_STREAM_DISABLE       0x0c20u
#define ANE_DART_TCR_BASE             0x1000u
#define ANE_DART_TCR_TRANSLATE        (1u << 0)
#define ANE_DART_TCR_FOUR_LEVEL       (1u << 3)
#define ANE_DART_TTBR_BASE            0x1400u
#define ANE_DART_TTBR_VALID           (1u << 0)
#define ANE_DART_V2_EXCEPTION0        0x4000u
#define ANE_DART_V2_ERR_SID_STATUS(s) (0x8000u + 0x40u * (s))
#define ANE_DART_V2_ERR_ADDR_LO(s)    (0x8008u + 0x40u * (s))
#define ANE_DART_V2_ERR_ADDR_HI(s)    (0x800cu + 0x40u * (s))

#define ANE_DART2_PTE_NO_CACHE        (1ULL << 1)
#define ANE_DART2_PTE_NO_WRITE        (1ULL << 2)
#define ANE_DART2_PADDR_MASK          0x0000003ffffffc00ULL
#define ANE_DART2_PADDR_SHIFT         4u

#define ANE_PAGE_SHIFT                14u
#define ANE_PAGE_SIZE                 16384u

/* Fixed firmware DVAs (Linux ane_fw_cold.c) */
#define ANE_FW_SPAN                   0x00000380000ULL
#define ANE_FW_POOL_DVA               0x10000384000ULL
#define ANE_FW_POOL_SIZE              (256u * 1024u)
#define ANE_FW_IPC_DVA                0x100003d0000ULL
#define ANE_FW_IPC_SIZE               (64u * 1024u)
#define ANE_FW_HEAP_DVA               0x100003e4000ULL
#define ANE_FW_HEAP_SIZE              (15u * 1024u * 1024u)
#define ANE_FW_ALLOC_DVA              0x10001300000ULL
#define ANE_FW_ALLOC_WINDOW           (2ULL * 1024ULL * 1024ULL * 1024ULL)

/* Boot & ring protocol constants */
#define ANE_BOOT_READY_TOKEN          0x08042006u
#define ANE_BOOT_HOST_TOKEN           0xf7fbdff9u
#define ANE_FW_CHANNELS               8u
#define ANE_FW_DESC_SIZE              0x100u
#define ANE_FW_TABLE_SIZE             (ANE_FW_CHANNELS * ANE_FW_DESC_SIZE)
#define ANE_FW_SLOT_SIZE              64u
#define ANE_FW_POOL_RESERVED          0x4000u
#define ANE_FW_TIMEOUT_US             3000000ULL
#define ANE_FW_SHARED_MAX             64u
#define ANE_FW_SHARED_TOTAL           (128ULL * 1024ULL * 1024ULL)

/* Logical channel indices */
#define ANE_CH_TERMINAL               0u
#define ANE_CH_IO                     1u
#define ANE_CH_DEBUG                  2u
#define ANE_CH_BUF_H2T                3u
#define ANE_CH_BUF_T2H                4u
#define ANE_CH_SHAREDMALLOC           5u
#define ANE_CH_IO_T2H                 6u
#define ANE_CH_DATA_CHAIN_H2T         7u

/* Command IDs */
#define ANE_CMD_START                 0x0000u
#define ANE_CMD_STOP                  0x0001u
#define ANE_CMD_CONFIG_GET            0x0003u
#define ANE_CMD_INIT4                 0x0004u
#define ANE_CMD_POWER_DOWN            0x000bu
#define ANE_CMD_RESOURCE_INFO         0x0022u
#define ANE_CMD_MCACHE_SIZE_GET       0x0026u
#define ANE_CMD_SET_PMU_BASE          0x0029u
#define ANE_CMD_IPC_ENDPOINT_SET2     0x002au
#define ANE_CMD_IPC_ENDPOINT_UNSET2   0x002bu
#define ANE_CMD_POWER_GATE            0x002du
#define ANE_CMD_MCACHE_DSID_SET       0x002eu
#define ANE_CMD_LOAD_AFPP             0x0205u
#define ANE_CMD_UNLOAD_AFPP           0x0206u
#define ANE_CMD_LOAD_PROGRAM          0x0200u
#define ANE_CMD_UNLOAD_PROGRAM        0x0201u
#define ANE_CMD_CREATE_PROCESS        0x0202u
#define ANE_CMD_TERMINATE_PROCESS     0x0203u
#define ANE_CMD_EXECUTE               0x020cu
#define ANE_CMD_EVENT_REPORT          0x0300u

/* Peer endpoint command sizes (Linux ane_h16_program.h) */
#define ANE_MCACHE_SIZE_GET_SIZE      0x0cu
#define ANE_MCACHE_DSID_SET_SIZE      0x20u
#define ANE_AFPP_CMD_SIZE             0x38u
#define ANE_ENDPOINT_CMD_SIZE         0x30u
#define ANE_PEER_SETTLE_QUIET_US      10000ULL
#define ANE_PEER_SETTLE_LIMIT_US      100000ULL
#define ANE_PEER_POLL_100NS           (-20000LL)     /* 2 ms */
#define ANE_PEER_IDLE_100NS           (-1000000LL)   /* 100 ms */
#define ANE_PEER_REF_WAIT_100NS       (-300000000LL) /* 30 s */

/* H16/H17 command sizes & offsets */
#define ANE_LOAD_SIZE                 0x1c0u
#define ANE_LOAD_SLOTS                9u
#define ANE_LOAD_SLOT_OFF             0x08u
#define ANE_LOAD_SLOT_STRIDE          0x30u
#define ANE_LOAD_ID_OFF               0x1b8u
#define ANE_LOAD_ID_REQ               0xffffffffu
#define ANE_CREATE_SIZE               0x258u
#define ANE_TERMINATE_SIZE            0x10u
#define ANE_UNLOAD_SIZE               0x0cu
#define ANE_GATE_SIZE                 0x0cu
#define ANE_EXECUTE_BASE_SIZE         0xca8u
#define ANE_EXECUTE_FLAGS_OFF         0x30u
#define ANE_EXECUTE_FLAG_QUEUED       0x1u
#define ANE_EXECUTE_BUF_OFF           0x60u
#define ANE_EXECUTE_BUF_STRIDE        0x30u
#define ANE_EVENT_REPORT_SIZE         0x60u

#define ANE_RESOURCE_GENERIC          1002u
#define ANE_RESOURCE_OPERATION        1003u
#define ANE_RESOURCE_PROCEDURE        1004u
#define ANE_RESOURCE_TEXT_PROPERTIES  1005u
#define ANE_RESOURCE_TEXT             1006u
#define ANE_RESOURCE_KERNEL           1007u

#define ANE_MAX_PROGRAMS              16u
#define ANE_MAX_IOVA_SPANS            256u

typedef struct _ANE_BRIDGE_OP {
    uint32_t Offset;
    uint32_t Clear;
    uint32_t Set;
} ANE_BRIDGE_OP;

/* Exact 25 T8142 bus-bridge register ops from Linux ane_fw_platform.c */
static const ANE_BRIDGE_OP g_T8142BridgeOps[] = {
    { 0x0000u, 0x00000000u, 0x8000001au },
    { 0x0004u, 0x00000002u, 0x800c000cu },
    { 0x0008u, 0x00000002u, 0x800c000cu },
    { 0x000cu, 0x00000002u, 0x800c000cu },
    { 0x0010u, 0x00000000u, 0x80000001u },
    { 0x0014u, 0x00000000u, 0x80000001u },
    { 0x0018u, 0x00000008u, 0x80000012u },
    { 0x001cu, 0x00000000u, 0x80000010u },
    { 0x0020u, 0x00000002u, 0x8010000cu },
    { 0x0024u, 0x00000002u, 0x80000004u },
    { 0x0028u, 0x00000002u, 0x80000004u },
    { 0x002cu, 0x00000000u, 0x80000004u },
    { 0x0030u, 0x00000008u, 0x80000010u },
    { 0x0034u, 0x00000008u, 0x80000010u },
    { 0x0100u, 0x00000000u, 0x000000ffu },
    { 0x0104u, 0x00000000u, 0x00000003u },
    { 0x0108u, 0x00000006u, 0x00000001u },
    { 0x0300u, 0x00000000u, 0x1c000001u },
    { 0x0304u, 0x00000000u, 0x02020000u },
    { 0x0314u, 0x00000000u, 0x80000000u },
    { 0x031cu, 0x00000000u, 0x80000000u },
    { 0x0324u, 0x00000000u, 0x80000000u },
    { 0x0404u, 0xffee0000u, 0x00000041u },
    { 0x0b00u, 0x00000000u, 0x7fffffffu },
    { 0x400cu, 0x00000001u, 0x00000000u },
};

/* Default T8142 DAPF ranges from t8142-peripherals.dtsi (overridden by live ADT if present) */
#define ANE_T6030_ENGINE_BASE_PHYS    0x308000000ULL
#define ANE_T6030_PMGR_BASE_PHYS      0x350700000ULL
#define ANE_T6030_PMGR_MAP_SIZE       0x10000u
#define ANE_T6031_ENGINE_BASE_PHYS    0x3C8000000ULL
#define ANE_T6031_PMGR_BASE_PHYS      0x292280000ULL
#define ANE_T6031_PMGR_MAP_SIZE       0x10000u
#define ANE_CUSTOM_BAR_STRIDE         24u

typedef struct _ANE_SOC_PROFILE {
    uint32_t SocId;
    uint32_t ChipFamily;
    uint32_t AneType;
    uint32_t HwxSubtype;

    uint64_t EnginePhys;
    uint32_t EngineMapSize;
    uint64_t PmgrPhys;
    uint32_t PmgrMapSize;
    BOOLEAN  HasPwgate;
    uint64_t PwgatePhys;
    uint32_t PwgatePageOff;

    uint32_t DartCount;
    uint32_t DartOff[ANE_DART_MAX_COUNT];
    uint32_t DapfOff;
    uint64_t DapfEndMask;
    uint32_t WrapperCtrlOff;
    uint32_t WrapperStatusOff;
    uint32_t MailboxOff;
    uint32_t ScratchOff;
    uint32_t DoorbellOff;
    uint32_t IrqStatusOff;
    uint32_t IrqAckOff;

    BOOLEAN  HasCe;
    BOOLEAN  HasBridgeOps;
    BOOLEAN  HasH17Telemetry;
    BOOLEAN  SendPmuBase;
    BOOLEAN  NativeFree;
    BOOLEAN  UseHandoff;
    BOOLEAN  UsePmgr2Psd;
    BOOLEAN  UsePostOfficeMbox;

    uint32_t PmgrSysOff;
    uint32_t PmgrCpuOff;
    uint32_t PmgrMpmOff;
    uint32_t PmgrTdOff;
    uint32_t PmgrSubOff;

    uint32_t DefaultDapfCount;
    uint64_t DefaultDapf[5][2];

    const WCHAR *BiosStr;
    const WCHAR *ArchStr;

    /* The ISP peer endpoint (MLVNR): the engine's doorbell for the peer, 0 for none. */
    uint32_t PeerDoorbellOff;
    uint32_t PeerDoorbellValue;
    uint32_t PeerSpillDsid;
} ANE_SOC_PROFILE;

static const ANE_SOC_PROFILE g_ProfileT8142 = {
    0x8142u, 17u, 0x210u, 9u,
    ANE_ENGINE_BASE_PHYS, ANE_ENGINE_MAP_SIZE, ANE_PMGR_BASE_PHYS, ANE_PMGR_MAP_SIZE,
    TRUE, ANE_PWGATE_BASE_PHYS, ANE_PWGATE_PAGE_OFF,
    3u, { 0x1800000u, 0x1820000u, 0x1840000u, 0u },
    ANE_DAPF_BASE_OFF, ~0ULL,
    ANE_WRAPPER_CTRL_OFF, ANE_WRAPPER_STATUS_OFF, 0x1608000u,
    ANE_SCRATCH_OFF, ANE_DOORBELL_OFF, ANE_IRQ_STATUS_OFF, ANE_IRQ_ACK_OFF,
    TRUE, TRUE, TRUE, TRUE, FALSE, FALSE, FALSE, FALSE,
    ANE_PMGR_SYS_OFF, ANE_PMGR_CPU_OFF, 0u, 0u, ANE_PMGR_SUBBLOCK_OFF,
    4u,
    {
        { 0x4a1668000ULL, 0x4a1668003ULL },
        { 0x3807002e8ULL, 0x3807002ebULL },
        { 0x38070c008ULL, 0x38070c00bULL },
        { 0x582668000ULL, 0x582668003ULL },
        { 0ULL, 0ULL },
    },
    L"Apple H17 RTKit",
    L"Apple M5 ANE (T8142 H17)",
    0x1660000u, 1u, 0x0eu,
};

static const ANE_SOC_PROFILE g_ProfileT6030 = {
    0x6030u, 15u, 0xc0u, 6u,
    ANE_T6030_ENGINE_BASE_PHYS, ANE_ENGINE_MAP_SIZE, ANE_T6030_PMGR_BASE_PHYS, ANE_T6030_PMGR_MAP_SIZE,
    FALSE, 0ULL, 0u,
    3u, { 0x1800000u, 0x1810000u, 0x1820000u, 0u },
    0x1804000u, ~3ULL,
    0x1400044u, 0x1400048u, 0x1408000u,
    0x1840050u, 0x1844000u, 0x184c000u, 0x1850000u,
    FALSE, FALSE, FALSE, FALSE, TRUE, FALSE, FALSE, FALSE,
    0x0498u, 0xc008u, 0xc000u, 0xc010u, 0xc018u,
    5u,
    {
        { 0x350700498ULL, 0x35070049bULL },
        { 0x35070c000ULL, 0x35070c01bULL },
        { 0x350726c6cULL, 0x350726c6fULL },
        { 0x2c9468000ULL, 0x2c9468003ULL },
        { 0x292468000ULL, 0x292468003ULL },
    },
    L"Apple H15 RTKit",
    L"Apple M3 Pro ANE (T6030 H15)",
    0u, 0u, 0u,
};

static const ANE_SOC_PROFILE g_ProfileT6031 = {
    0x6031u, 15u, 0xe0u, 6u,
    ANE_T6031_ENGINE_BASE_PHYS, ANE_ENGINE_MAP_SIZE, ANE_T6031_PMGR_BASE_PHYS, ANE_T6031_PMGR_MAP_SIZE,
    FALSE, 0ULL, 0u,
    3u, { 0x1800000u, 0x1810000u, 0x1820000u, 0u },
    0x1804000u, ~3ULL,
    0x1400044u, 0x1400048u, 0x1408000u,
    0x1840050u, 0x1844000u, 0x184c000u, 0x1850000u,
    FALSE, FALSE, FALSE, FALSE, TRUE, FALSE, FALSE, FALSE,
    0x0520u, 0x05a8u, 0x05a0u, 0x05b8u, 0x05c0u,
    5u,
    {
        { 0x292280520ULL, 0x292280523ULL },
        { 0x2922805a0ULL, 0x2922805c3ULL },
        { 0x292829a9cULL, 0x292829a9fULL },
        { 0x38d468000ULL, 0x38d468003ULL },
        { 0x40a468000ULL, 0x40a468003ULL },
    },
    L"Apple H15 RTKit",
    L"Apple M3 Max ANE (T6031 H15)",
    0u, 0u, 0u,
};

static const ANE_SOC_PROFILE g_ProfileT6034 = {
    0x6034u, 15u, 0xe0u, 6u,
    ANE_T6031_ENGINE_BASE_PHYS, ANE_ENGINE_MAP_SIZE, ANE_T6031_PMGR_BASE_PHYS, ANE_T6031_PMGR_MAP_SIZE,
    FALSE, 0ULL, 0u,
    3u, { 0x1800000u, 0x1810000u, 0x1820000u, 0u },
    0x1804000u, ~3ULL,
    0x1400044u, 0x1400048u, 0x1408000u,
    0x1840050u, 0x1844000u, 0x184c000u, 0x1850000u,
    FALSE, FALSE, FALSE, FALSE, TRUE, FALSE, FALSE, FALSE,
    0x0520u, 0x05a8u, 0x05a0u, 0x05b8u, 0x05c0u,
    5u,
    {
        { 0x292280520ULL, 0x292280523ULL },
        { 0x2922805a0ULL, 0x2922805c3ULL },
        { 0x292829a9cULL, 0x292829a9fULL },
        { 0x38d468000ULL, 0x38d468003ULL },
        { 0x40a468000ULL, 0x40a468003ULL },
    },
    L"Apple H15 RTKit",
    L"Apple M3 Max ANE (T6034 H15)",
    0u, 0u, 0u,
};

static const ANE_SOC_PROFILE g_ProfileT8152 = {
    0x8152u, 18u, 0x310u, 10u,
    ANE_T8152_ENGINE_BASE_PHYS, ANE_T8152_ENGINE_MAP_SIZE, ANE_T8152_PMGR0_BASE_PHYS, 0x4000u,
    FALSE, 0ULL, 0u,
    4u, { 0x1800000u, 0x1820000u, 0x1840000u, 0x1860000u },
    ANE_DAPF_BASE_OFF, ~0ULL,
    ANE_WRAPPER_CTRL_OFF, ANE_WRAPPER_STATUS_OFF, 0u,
    ANE_SCRATCH_OFF, ANE_DOORBELL_OFF, ANE_IRQ_STATUS_OFF, ANE_IRQ_ACK_OFF,
    FALSE, FALSE, TRUE, TRUE, FALSE, TRUE, TRUE, TRUE,
    0x09e0u, 0x0000u, 0x0040u, 0x0020u, 0x0020u,
    3u,
    {
        { 0x32d618000ULL, 0x32d618003ULL },
        { 0x3007009e0ULL, 0x3007009e3ULL },
        { 0x30070c020ULL, 0x30070c043ULL },
        { 0ULL, 0ULL },
        { 0ULL, 0ULL },
    },
    L"Apple H18 RTKit",
    L"Apple M6 ANE (T8152 H18)",
    0u, 0u, 0u,
};

typedef struct _ANE_RTK_TX {
    uint64_t Word0;
    uint64_t Word1;
} ANE_RTK_TX;

typedef struct _ANE_RTK_STATE {
    uint32_t Endpoints[8];
    uint8_t  Fragments;
    uint8_t  Phase;      /* 0=HELLO, 1=EPMAP, 2=IOP_ACK, 3=AP_ACK, 4=READY */
    BOOLEAN  Failed;
    BOOLEAN  CrashlogAcked;
    ANE_RTK_TX Tx[32];
    uint32_t TxRead;
    uint32_t TxWrite;
} ANE_RTK_STATE;

typedef struct _ANE_PT_NODE {
    struct _ANE_PT_NODE *Next;
    uint32_t Level;
    uint32_t Key;
    volatile uint64_t *Table;
    uint64_t Phys;
} ANE_PT_NODE;

typedef struct _ANE_IOVA_SPAN {
    uint64_t Base;
    uint64_t Size;
} ANE_IOVA_SPAN;

typedef struct _ANE_DMA_BUF {
    uint64_t Iova;
    uint64_t Size;       /* Logical size */
    uint64_t AllocSize;  /* 16 KiB rounded */
    PUCHAR Cpu;
    PVOID ContigRaw;
    SIZE_T ContigRawSize;
    PVOID *Chunks;
    ULONG ChunkCount;
    PMDL Mdl;
    BOOLEAN FixedIova;
} ANE_DMA_BUF;

typedef struct _ANE_CHANNEL {
    uint64_t Offset;
    uint32_t Slots;
    uint32_t Type;
    uint32_t Bit;
    uint32_t Index;
    uint32_t Head;
} ANE_CHANNEL;

typedef struct _ANE_SHARED_ALLOC {
    ANE_DMA_BUF Buf;
    uint64_t Tag;
    BOOLEAN Retired;
} ANE_SHARED_ALLOC;

/* A peer ring, networks file or surface mapped into the firmware's window. */
#define ANE_PEER_MAPS_MAX             128u

typedef struct _ANE_PEER_MAP {
    BOOLEAN Used;
    uint32_t Id;          /* the peer's surface ID; 0 for its rings and networks */
    uint64_t Dva;
    uint64_t Size;
} ANE_PEER_MAP;

typedef struct _ANE_PROGRAM {
    BOOLEAN Active;
    uint32_t Handle;
    uint32_t FwProgramId;
    uint32_t FwProcessId;
    uint32_t RegionCount;
    uint32_t SurfaceCount;
    uint32_t CustomBarCount;
    ANE_CUSTOM_BAR CustomBars[ANE_MAX_CUSTOM_BARS];
    ANE_DMA_BUF Regions[ANE_MAX_REGIONS];
    ANE_DMA_BUF Aux[ANE_AUX_COUNT];
    ANE_SURFACE_DESC Surfaces[ANE_MAX_SURFACES];
    /* What a newly booted firmware needs to take the program again. */
    BOOLEAN OnFirmware;                       /* the running firmware knows the IDs above */
    PUCHAR RegionImage[ANE_MAX_REGIONS];      /* file content of the writable regions */
    uint32_t RegionImageSize[ANE_MAX_REGIONS];
    uint8_t LoadCmd[ANE_LOAD_SIZE];
} ANE_PROGRAM;

typedef struct _ANE_DEVICE_STATE {
    PDEVICE_OBJECT DeviceObject;
    FAST_MUTEX Lock;
    const ANE_SOC_PROFILE *Profile;
    BOOLEAN ProfilePinned;

    /* Mapped MMIO apertures */
    PUCHAR Engine;
    PUCHAR Pmgr;
    PUCHAR PmgrSub;
    PUCHAR Psd;
    PUCHAR PostMbox;
    PUCHAR PwgatePage;
    PUCHAR Pwgate;
    PUCHAR Dart[ANE_DART_MAX_COUNT];

    /* Live ADT info & preloaded firmware snapshots */
    APPLE_ADT_INFO Adt;
    uint64_t DapfRanges[APPLE_ADT_MAX_DAPF_RANGES][2];
    uint32_t DapfCount;
    PUCHAR PristineText;
    uint32_t PristineTextSize;
    PUCHAR PristineData;
    uint32_t PristineDataSize;

    /* Nonblocking ASC mailbox RTKit ep0 state */
    ANE_RTK_STATE Rtk;

    /* State & telemetry */
    uint32_t Stage;
    uint32_t LastError;
    uint32_t FailStep;
    BOOLEAN Powered;
    BOOLEAN DartReady;
    BOOLEAN Booted;
    BOOLEAN PmuBaseSet;
    uint32_t ColdBoots;
    uint32_t ConfigTick;
    uint8_t ResourceInfo[100];
    uint64_t ExecCount;
    uint64_t ExecErrors;
    uint64_t NextUuid;
    BOOLEAN BarKnown;
    uint32_t BarProgram;
    uint32_t BarProcess;

    /* DART page tables (SID 0 only) */
    uint32_t DartVer[ANE_DART_MAX_COUNT];
    uint32_t DartErr[ANE_DART_MAX_COUNT];
    uint64_t DartErrAddr[ANE_DART_MAX_COUNT];
    uint64_t DartPaLimit;
    volatile uint64_t *DartRoot;
    uint64_t DartRootPhys;
    ANE_PT_NODE *PtNodes;
    ANE_IOVA_SPAN FreeSpans[ANE_MAX_IOVA_SPANS];
    uint32_t FreeSpanCount;

    /* Fixed firmware DMA surfaces */
    ANE_DMA_BUF FwText;
    ANE_DMA_BUF FwData;
    ANE_DMA_BUF FwHeapTail;
    ANE_DMA_BUF Pool;
    ANE_DMA_BUF Ipc;
    ANE_DMA_BUF Heap;

    /* Ring transport state */
    ANE_CHANNEL Channels[ANE_FW_CHANNELS];
    uint32_t PoolUsed;
    uint32_t SharedReady;
    uint32_t SharedCount;
    uint64_t SharedBytes;
    ANE_SHARED_ALLOC Shared[ANE_FW_SHARED_MAX];

    /* Loaded programs */
    ANE_PROGRAM Programs[ANE_MAX_PROGRAMS];

    /* Latched hardware IRQ status bits ACKed by DIRQL ISR */
    volatile LONG LatchedIrqPending;

    /* mcache spill DSID set at this firmware boot (needed by the peer's networks) */
    BOOLEAN McacheReady;
    uint32_t McacheSize;

    /*
     * The ISP peer endpoint (MLVNR, Linux ane_fw_cold_peer_attach). PeerOn and
     * the map table change under Lock; PeerOn is also read unlocked by the
     * ISR/DPC and the service thread as a hint.
     */
    volatile BOOLEAN PeerOn;
    BOOLEAN GateHeld;
    APPLE_ANE_PEER Peer;            /* page lists are not kept: NULL after attach */
    /*
     * The attached peer's Revoke, kept until the peer detaches itself. A detach
     * on the engine side (power-down, reset) clears Peer but not the peer's hold.
     */
    PAPPLE_ANE_PEER_REVOKE PeerRevoke;
    PVOID PeerRevokeContext;
    uint64_t PeerTxDva;
    uint64_t PeerRxDva;
    uint64_t PeerAfppDva;
    uint64_t PeerAfppSize;
    ANE_PEER_MAP PeerMaps[ANE_PEER_MAPS_MAX];
    uint64_t PeerReports;
    uint64_t PeerMapped;
    uint64_t PeerUnmapped;
    uint32_t PeerErrors;
    uint32_t PeerLastError;

    /* Peer interface plumbing: callback object, references, service thread */
    PCALLBACK_OBJECT PeerCallbackObject;
    PVOID PeerCallbackRegistration;
    KSPIN_LOCK PeerRefLock;
    LONG PeerRefs;
    BOOLEAN PeerStopping;
    BOOLEAN PeerPlumbed;
    KEVENT PeerRefsZero;
    KEVENT PeerWake;
    KEVENT PeerExit;
    PKTHREAD PeerThread;

    /* 0 while the engine may be without power: the ISR must not read it. */
    volatile LONG IrqLive;

    /* D3: stopped and powered off, nothing may start it before D0. */
    BOOLEAN Suspended;
    BOOLEAN ResumeToReady;
} ANE_DEVICE_STATE;

#ifndef APPLE_ANE_MCDM
static ANE_DEVICE_STATE *g_AneDev = NULL;
#endif

/* --------------------------------------------------------- Register & Time Helpers */

static __forceinline uint32_t
AneRd32(_In_ PUCHAR Base, _In_ uint32_t Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __forceinline void
AneWr32(_In_ PUCHAR Base, _In_ uint32_t Off, _In_ uint32_t Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

static __forceinline uint64_t
AneRd64(_In_ PUCHAR Base, _In_ uint32_t Off)
{
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(Base + Off));
}

static __forceinline void
AneWr64(_In_ PUCHAR Base, _In_ uint32_t Off, _In_ uint64_t Val)
{
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Base + Off), Val);
}

static __forceinline uint16_t
AneGet16(_In_ const void *P)
{
    const uint8_t *b = (const uint8_t *)P;
    return (uint16_t)b[0] | ((uint16_t)b[1] << 8);
}

static __forceinline uint32_t
AneGet32(_In_ const void *P)
{
    const uint8_t *b = (const uint8_t *)P;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static __forceinline uint64_t
AneGet64(_In_ const void *P)
{
    const uint8_t *b = (const uint8_t *)P;
    return (uint64_t)AneGet32(b) | ((uint64_t)AneGet32(b + 4) << 32);
}

static __forceinline void
AnePut16(_Out_ void *P, _In_ uint16_t V)
{
    uint8_t *b = (uint8_t *)P;
    b[0] = (uint8_t)V;
    b[1] = (uint8_t)(V >> 8);
}

static __forceinline void
AnePut32(_Out_ void *P, _In_ uint32_t V)
{
    uint8_t *b = (uint8_t *)P;
    b[0] = (uint8_t)V;
    b[1] = (uint8_t)(V >> 8);
    b[2] = (uint8_t)(V >> 16);
    b[3] = (uint8_t)(V >> 24);
}

static __forceinline void
AnePut64(_Out_ void *P, _In_ uint64_t V)
{
    uint8_t *b = (uint8_t *)P;
    AnePut32(b, (uint32_t)V);
    AnePut32(b + 4, (uint32_t)(V >> 32));
}

static __forceinline uint64_t
AneAlignUp64(_In_ uint64_t V, _In_ uint64_t Align)
{
    return (V + Align - 1ULL) & ~(Align - 1ULL);
}

static uint64_t
AneNowUs(void)
{
    LARGE_INTEGER freq;
    LARGE_INTEGER cnt = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart <= 0)
        return 0ULL;
    return (uint64_t)((cnt.QuadPart * 1000000ULL) / (uint64_t)freq.QuadPart);
}

static void
AneSleepUs(_In_ uint32_t Us)
{
    if (Us < 1000u) {
        KeStallExecutionProcessor(Us);
    } else {
        LARGE_INTEGER interval;
        interval.QuadPart = -(LONGLONG)Us * 10LL;
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }
}

static BOOLEAN
AnePoll32(_In_ PUCHAR Base, _In_ uint32_t Off, _In_ uint32_t Mask,
          _In_ uint32_t Want, _In_ uint32_t StepUs, _In_ uint64_t TimeoutUs)
{
    uint64_t deadline = AneNowUs() + TimeoutUs;
    for (;;) {
        if ((AneRd32(Base, Off) & Mask) == Want)
            return TRUE;
        if (AneNowUs() >= deadline)
            return FALSE;
        AneSleepUs(StepUs);
    }
}

static BOOLEAN
AnePoll64(_In_ PUCHAR Base, _In_ uint32_t Off, _In_ uint64_t Mask,
          _In_ uint64_t Want, _In_ uint32_t StepUs, _In_ uint64_t TimeoutUs)
{
    uint64_t deadline = AneNowUs() + TimeoutUs;
    for (;;) {
        if ((AneRd64(Base, Off) & Mask) == Want)
            return TRUE;
        if (AneNowUs() >= deadline)
            return FALSE;
        AneSleepUs(StepUs);
    }
}

/* --------------------------------------------------------- IOVA Allocator */

static void
AneIovaInit(_Inout_ ANE_DEVICE_STATE *Dev)
{
    Dev->FreeSpans[0].Base = ANE_FW_ALLOC_DVA;
    Dev->FreeSpans[0].Size = ANE_FW_ALLOC_WINDOW;
    Dev->FreeSpanCount = 1u;
}

static NTSTATUS
AneIovaAlloc(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint64_t Size, _Out_ uint64_t *OutIova)
{
    uint64_t aligned = AneAlignUp64(Size, ANE_PAGE_SIZE);
    for (uint32_t i = 0; i < Dev->FreeSpanCount; ++i) {
        if (Dev->FreeSpans[i].Size >= aligned) {
            *OutIova = Dev->FreeSpans[i].Base;
            Dev->FreeSpans[i].Base += aligned;
            Dev->FreeSpans[i].Size -= aligned;
            if (Dev->FreeSpans[i].Size == 0ULL) {
                for (uint32_t j = i + 1u; j < Dev->FreeSpanCount; ++j)
                    Dev->FreeSpans[j - 1u] = Dev->FreeSpans[j];
                Dev->FreeSpanCount--;
            }
            return STATUS_SUCCESS;
        }
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}

static void
AneIovaFree(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint64_t Iova, _In_ uint64_t Size)
{
    uint64_t aligned = AneAlignUp64(Size, ANE_PAGE_SIZE);
    if (aligned == 0ULL)
        return;
    uint32_t pos = 0;
    while (pos < Dev->FreeSpanCount && Dev->FreeSpans[pos].Base < Iova)
        pos++;
    BOOLEAN mergedPrev = (pos > 0u &&
        Dev->FreeSpans[pos - 1u].Base + Dev->FreeSpans[pos - 1u].Size == Iova);
    BOOLEAN mergedNext = (pos < Dev->FreeSpanCount &&
        Iova + aligned == Dev->FreeSpans[pos].Base);
    if (mergedPrev && mergedNext) {
        Dev->FreeSpans[pos - 1u].Size += aligned + Dev->FreeSpans[pos].Size;
        for (uint32_t j = pos + 1u; j < Dev->FreeSpanCount; ++j)
            Dev->FreeSpans[j - 1u] = Dev->FreeSpans[j];
        Dev->FreeSpanCount--;
    } else if (mergedPrev) {
        Dev->FreeSpans[pos - 1u].Size += aligned;
    } else if (mergedNext) {
        Dev->FreeSpans[pos].Base = Iova;
        Dev->FreeSpans[pos].Size += aligned;
    } else if (Dev->FreeSpanCount < ANE_MAX_IOVA_SPANS) {
        for (uint32_t j = Dev->FreeSpanCount; j > pos; --j)
            Dev->FreeSpans[j] = Dev->FreeSpans[j - 1u];
        Dev->FreeSpans[pos].Base = Iova;
        Dev->FreeSpans[pos].Size = aligned;
        Dev->FreeSpanCount++;
    }
}

/* --------------------------------------------------------- Triple Cold DART (SID 0 Only) */

static __forceinline uint64_t
AneDartTableDesc(_In_ uint64_t Phys)
{
    return ((Phys >> ANE_DART2_PADDR_SHIFT) & ANE_DART2_PADDR_MASK) | 1ULL;
}

static __forceinline const ANE_SOC_PROFILE *
AneProf(_In_ const ANE_DEVICE_STATE *Dev)
{
    return (Dev && Dev->Profile) ? Dev->Profile : &g_ProfileT8142;
}

static void
AneRtkEnqueue(_Inout_ ANE_RTK_STATE *Rtk, _In_ uint64_t Word0, _In_ uint64_t Word1)
{
    if ((Rtk->TxWrite - Rtk->TxRead) >= RTL_NUMBER_OF(Rtk->Tx)) {
        Rtk->Failed = TRUE;
        return;
    }
    uint32_t idx = Rtk->TxWrite % RTL_NUMBER_OF(Rtk->Tx);
    Rtk->Tx[idx].Word0 = Word0;
    Rtk->Tx[idx].Word1 = Word1;
    Rtk->TxWrite++;
}

static void
AneRtkReceive(_Inout_ ANE_RTK_STATE *Rtk, _In_ uint64_t Word0, _In_ uint64_t Word1)
{
    static const uint8_t kSysEps[] = { 1u, 2u, 3u, 4u, 8u, 10u };
    uint32_t ep = (uint32_t)(Word1 & 0xffULL);
    uint32_t ty = (uint32_t)((Word0 >> 52) & 0xffu);
    if (ep != 0u) {
        if (ep == 1u && ty == 1u && !Rtk->CrashlogAcked &&
            (Word0 & ((1ULL << 44) - 1ULL)) != 0ULL) {
            Rtk->CrashlogAcked = TRUE;
            AneRtkEnqueue(Rtk, Word0, Word1);
        }
        return;
    }
    switch (ty) {
    case 1u:
        if (Rtk->Phase != 0u || (Word0 & 0xffffULL) > 12ULL || ((Word0 >> 16) & 0xffffULL) < 12ULL) {
            Rtk->Failed = TRUE;
            return;
        }
        AneRtkEnqueue(Rtk, (2ULL << 52) | (12ULL << 16) | 12ULL, 0ULL);
        Rtk->Phase = 1u;
        break;
    case 8u: {
        if (Rtk->Phase != 1u) { Rtk->Failed = TRUE; return; }
        uint32_t base = (uint32_t)((Word0 >> 32) & 7u);
        if ((Rtk->Fragments & (uint8_t)(1u << base)) != 0u) { Rtk->Failed = TRUE; return; }
        Rtk->Fragments |= (uint8_t)(1u << base);
        Rtk->Endpoints[base] = (uint32_t)Word0;
        BOOLEAN isLast = ((Word0 & (1ULL << 51)) != 0ULL);
        AneRtkEnqueue(Rtk, (8ULL << 52) | ((uint64_t)base << 32) | (isLast ? (1ULL << 51) : 1ULL), 0ULL);
        if (isLast) {
            for (uint32_t i = 0; i < RTL_NUMBER_OF(kSysEps); ++i) {
                uint32_t ep = kSysEps[i];
                if ((Rtk->Endpoints[0] & (1u << ep)) != 0u)
                    AneRtkEnqueue(Rtk, (5ULL << 52) | ((uint64_t)ep << 32) | 2ULL, 0ULL);
            }
            AneRtkEnqueue(Rtk, (6ULL << 52) | 0x20ULL, 0ULL);
            Rtk->Phase = 2u;
        }
        break;
    }
    case 7u:
        if (Rtk->Phase != 2u || (Word0 & 0xffffULL) != 0x20ULL) { Rtk->Failed = TRUE; return; }
        AneRtkEnqueue(Rtk, (0xbULL << 52) | 0x20ULL, 0ULL);
        Rtk->Phase = 3u;
        break;
    case 0xbu:
        if (Rtk->Phase != 3u || (Word0 & 0xffffULL) != 0x20ULL) { Rtk->Failed = TRUE; return; }
        for (uint32_t ep = 0x20u; ep < 0x100u; ++ep) {
            if ((Rtk->Endpoints[ep / 32u] & (1u << (ep % 32u))) != 0u)
                AneRtkEnqueue(Rtk, (5ULL << 52) | ((uint64_t)ep << 32) | 2ULL, 0ULL);
        }
        Rtk->Phase = 4u;
        break;
    case 0xcu:
        break;
    default:
        break;
    }
}

static BOOLEAN
AneQueryJ804MediaCap(VOID)
{
#if defined(_M_ARM64) && defined(__clang__)
    register ULONGLONG x0 __asm__("x0") = ANE_T8152_MEDIA_CAPS_CALL;
    register ULONGLONG x1 __asm__("x1") = 0ULL;
    __asm__ __volatile__("hvc #0" : "+r"(x0), "+r"(x1) : : "x2", "x3", "memory");
    return (x0 == ANE_T8152_MEDIA_CAPS_ACK && (x1 & ANE_T8152_MEDIA_CAP_ANE) != 0ULL)
               ? TRUE : FALSE;
#else
    return FALSE;
#endif
}

static void
AneInvokeGen3TlbiHvc(VOID)
{
#if defined(_M_ARM64) && defined(__clang__)
    register ULONGLONG x0 __asm__("x0") = ANE_T8152_TLBI_CALL;
    register ULONGLONG x1 __asm__("x1") = 0ULL;
    __asm__ __volatile__("hvc #0" : "+r"(x0), "+r"(x1) : : "x2", "x3", "memory");
    (void)x0;
    (void)x1;
#endif
}

/* Nonblocking ASC mailbox drain + RTKit ep0 responder (mirrors Linux ane_h16_mailbox). */
static void
AnePumpMailbox(_Inout_ ANE_DEVICE_STATE *Dev)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    if (!Dev->Powered)
        return;

    if (prof->UsePostOfficeMbox) {
        PUCHAR mb = Dev->PostMbox;
        if (!mb)
            return;
        for (uint32_t i = 0; i < 16u; ++i) {
            if ((AneRd32(mb, 0x20u) & 0x0fu) == 0u)
                break;
            uint64_t w0 = AneRd64(mb, 0x00u);
            __dsb(_ARM64_BARRIER_SY);
            uint64_t w1 = AneRd64(mb, 0x08u);
            if (!Dev->Rtk.Failed)
                AneRtkReceive(&Dev->Rtk, w0, w1);
        }
        for (uint32_t i = 0; i < 16u && Dev->Rtk.TxRead != Dev->Rtk.TxWrite; ++i) {
            if (((AneRd32(mb, 0x20u) >> 8) & 0x0fu) == 0u)
                break;
            uint32_t idx = Dev->Rtk.TxRead % RTL_NUMBER_OF(Dev->Rtk.Tx);
            AneWr64(mb, 0x10u, Dev->Rtk.Tx[idx].Word0);
            __dsb(_ARM64_BARRIER_SY);
            AneWr64(mb, 0x18u, Dev->Rtk.Tx[idx].Word1);
            __dsb(_ARM64_BARRIER_SY);
            Dev->Rtk.TxRead++;
        }
        return;
    }

    if (!Dev->Engine || prof->MailboxOff == 0u)
        return;
    PUCHAR mb = Dev->Engine + prof->MailboxOff;

    for (uint32_t i = 0; i < 16u; ++i) {
        if ((AneRd32(mb, 0x114u) & (1u << 17)) != 0u)
            break;
        uint64_t w0 = AneRd64(mb, 0x830u);
        uint64_t w1 = AneRd64(mb, 0x838u);
        if (!Dev->Rtk.Failed)
            AneRtkReceive(&Dev->Rtk, w0, w1);
    }
    for (uint32_t i = 0; i < 16u && Dev->Rtk.TxRead != Dev->Rtk.TxWrite; ++i) {
        if ((AneRd32(mb, 0x110u) & (1u << 16)) != 0u)
            break;
        uint32_t idx = Dev->Rtk.TxRead % RTL_NUMBER_OF(Dev->Rtk.Tx);
        AneWr64(mb, 0x800u, Dev->Rtk.Tx[idx].Word0);
        __dsb(_ARM64_BARRIER_SY);
        AneWr64(mb, 0x808u, Dev->Rtk.Tx[idx].Word1);
        Dev->Rtk.TxRead++;
    }
}

static BOOLEAN
AnePollScratch(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Index, _In_ uint32_t Want,
               _In_ uint32_t StepUs, _In_ uint64_t TimeoutUs)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    uint64_t deadline = AneNowUs() + TimeoutUs;
    for (;;) {
        AnePumpMailbox(Dev);
        if (AneRd32(Dev->Engine, prof->ScratchOff + Index * 4u) == Want)
            return TRUE;
        if (AneNowUs() >= deadline)
            return FALSE;
        AneSleepUs(StepUs);
    }
}

static void
AneDartFlushSid0(_Inout_ ANE_DEVICE_STATE *Dev)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    if (Dev->DartVer[0] >= 0x0300u) {
        AneInvokeGen3TlbiHvc();
        return;
    }
    for (uint32_t d = 0; d < prof->DartCount; ++d) {
        PUCHAR dart = Dev->Dart[d];
        if (!dart)
            continue;
        BOOLEAN isV2 = (Dev->DartVer[d] >= 0x0202u);
        uint32_t cmd = isV2 ? (ANE_DART_TLB_CMD_FLUSH_SID | ANE_DART_TLB_CMD_V2 | 0u)
                            : (ANE_DART_TLB_CMD_FLUSH_SID | 0u);
        for (uint32_t t = 0; t < 2000u; ++t) {
            if ((AneRd32(dart, ANE_DART_TLB_CMD) & ANE_DART_TLB_CMD_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
        AneWr32(dart, ANE_DART_TLB_CMD, cmd);
        for (uint32_t t = 0; t < 2000u; ++t) {
            if ((AneRd32(dart, ANE_DART_TLB_CMD) & ANE_DART_TLB_CMD_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
        /* DART rev >= 0x202 with PARAMS2.CTC (bit 4): V2 SID flush leaves CTC stale. */
        if (isV2 && (AneRd32(dart, ANE_DART_PARAMS2) & (1u << 4)) != 0u)
            AneWr32(dart, ANE_DART_CTC_FLUSH, 0u);
    }
}

static void
AneDartCaptureErrors(_Inout_ ANE_DEVICE_STATE *Dev)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    if (!Dev->Powered)
        return;
    for (uint32_t d = 0; d < prof->DartCount; ++d) {
        PUCHAR dart = Dev->Dart[d];
        if (!dart)
            continue;
        uint32_t err = AneRd32(dart, ANE_DART_ERROR);
        if ((err & ANE_DART_ERROR_FLAG) != 0u) {
            uint64_t lo = AneRd32(dart, ANE_DART_ERROR_ADDR_LO);
            uint64_t hi = AneRd32(dart, ANE_DART_ERROR_ADDR_HI);
            Dev->DartErr[d] = err;
            Dev->DartErrAddr[d] = lo | (hi << 32);
            AneWr32(dart, ANE_DART_ERROR, err);
        }
        /* CRITICAL: NEVER touch 0x4000/0x8000 on rev < 0x202 (T6031 DART0+0x4000 is DAPF!). */
        if (Dev->DartVer[d] >= 0x0202u) {
            uint32_t exc = AneRd32(dart, ANE_DART_V2_EXCEPTION0);
            if ((exc & 1u) != 0u) {
                uint32_t st = AneRd32(dart, ANE_DART_V2_ERR_SID_STATUS(0u));
                uint64_t lo = AneRd32(dart, ANE_DART_V2_ERR_ADDR_LO(0u));
                uint64_t hi = AneRd32(dart, ANE_DART_V2_ERR_ADDR_HI(0u));
                Dev->DartErr[d] = st | 0x80000000u;
                Dev->DartErrAddr[d] = lo | (hi << 32);
                AneWr32(dart, ANE_DART_V2_ERR_SID_STATUS(0u), st);
            }
        }
    }
}

static NTSTATUS
AneDartAllocTable(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Level, _In_ uint32_t Key,
                  _Out_ volatile uint64_t **OutTable, _Out_ uint64_t *OutPhys)
{
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = ANE_PAGE_SIZE;

    PVOID mem = MmAllocateContiguousMemorySpecifyCache(
        ANE_PAGE_SIZE, low, high, boundary, MmNonCached);
    if (!mem)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(mem, ANE_PAGE_SIZE);
    PHYSICAL_ADDRESS phys = MmGetPhysicalAddress(mem);
    if (((uint64_t)phys.QuadPart & (ANE_PAGE_SIZE - 1ULL)) != 0ULL) {
        MmFreeContiguousMemorySpecifyCache(mem, ANE_PAGE_SIZE, MmNonCached);
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    ANE_PT_NODE *node = (ANE_PT_NODE *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(ANE_PT_NODE), ANE_POOL_TAG);
    if (!node) {
        MmFreeContiguousMemorySpecifyCache(mem, ANE_PAGE_SIZE, MmNonCached);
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
AneDartFindNode(_In_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Level, _In_ uint32_t Key)
{
    for (ANE_PT_NODE *n = Dev->PtNodes; n != NULL; n = n->Next) {
        if (n->Level == Level && n->Key == Key)
            return n->Table;
    }
    return NULL;
}

static NTSTATUS
AneDartGetLeafTable(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint64_t Iova,
                    _In_ BOOLEAN Create, _Out_ volatile uint64_t **OutL2)
{
    *OutL2 = NULL;
    uint32_t l0Idx = (uint32_t)((Iova >> 36) & 0x7ffu);
    uint32_t l1Idx = (uint32_t)((Iova >> 25) & 0x7ffu);

    volatile uint64_t *l1Table = AneDartFindNode(Dev, 1u, l0Idx);
    if (!l1Table) {
        if (!Create)
            return STATUS_NOT_FOUND;
        uint64_t l1Phys = 0;
        NTSTATUS st = AneDartAllocTable(Dev, 1u, l0Idx, &l1Table, &l1Phys);
        if (!NT_SUCCESS(st))
            return st;
        KeMemoryBarrier();
        Dev->DartRoot[l0Idx] = AneDartTableDesc(l1Phys);
        KeMemoryBarrier();
    }

    uint32_t l2Key = (l0Idx << 11) | l1Idx;
    volatile uint64_t *l2Table = AneDartFindNode(Dev, 2u, l2Key);
    if (!l2Table) {
        if (!Create)
            return STATUS_NOT_FOUND;
        uint64_t l2Phys = 0;
        NTSTATUS st = AneDartAllocTable(Dev, 2u, l2Key, &l2Table, &l2Phys);
        if (!NT_SUCCESS(st))
            return st;
        KeMemoryBarrier();
        l1Table[l1Idx] = AneDartTableDesc(l2Phys);
        KeMemoryBarrier();
    }

    *OutL2 = l2Table;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDartMapRange(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint64_t Iova, _In_ uint64_t Phys,
                _In_ uint64_t Size, _In_ uint64_t ExtraFlags)
{
    if ((Iova & (ANE_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Phys & (ANE_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Size & (ANE_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_INVALID_PARAMETER;

    uint32_t pages = (uint32_t)(Size >> ANE_PAGE_SHIFT);
    for (uint32_t i = 0; i < pages; ++i) {
        uint64_t curIova = Iova + ((uint64_t)i << ANE_PAGE_SHIFT);
        uint64_t curPhys = Phys + ((uint64_t)i << ANE_PAGE_SHIFT);
        volatile uint64_t *l2 = NULL;
        NTSTATUS st = AneDartGetLeafTable(Dev, curIova, TRUE, &l2);
        if (!NT_SUCCESS(st))
            return st;
        uint64_t pte = 0ULL;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, curPhys, ExtraFlags, &pte) != NTASI_DART_OK)
            return STATUS_INVALID_ADDRESS;
        l2[(curIova >> ANE_PAGE_SHIFT) & 0x7ffu] = pte;
    }
    if (Dev->DartReady)
        AneDartFlushSid0(Dev);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDartMapPages(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint64_t Iova,
                _In_reads_(PageCount) const uint64_t *PhysArr, _In_ uint32_t PageCount,
                _In_ uint64_t ExtraFlags)
{
    for (uint32_t i = 0; i < PageCount; ++i) {
        uint64_t curIova = Iova + ((uint64_t)i << ANE_PAGE_SHIFT);
        volatile uint64_t *l2 = NULL;
        NTSTATUS st = AneDartGetLeafTable(Dev, curIova, TRUE, &l2);
        if (!NT_SUCCESS(st))
            return st;
        uint64_t pte = 0ULL;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, PhysArr[i], ExtraFlags, &pte) != NTASI_DART_OK)
            return STATUS_INVALID_ADDRESS;
        l2[(curIova >> ANE_PAGE_SHIFT) & 0x7ffu] = pte;
    }
    if (Dev->DartReady)
        AneDartFlushSid0(Dev);
    return STATUS_SUCCESS;
}

static void
AneDartUnmapRange(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint64_t Iova, _In_ uint64_t Size)
{
    if (!Dev->DartRoot || Size == 0ULL)
        return;
    uint32_t pages = (uint32_t)(Size >> ANE_PAGE_SHIFT);
    for (uint32_t i = 0; i < pages; ++i) {
        uint64_t curIova = Iova + ((uint64_t)i << ANE_PAGE_SHIFT);
        volatile uint64_t *l2 = NULL;
        if (NT_SUCCESS(AneDartGetLeafTable(Dev, curIova, FALSE, &l2)))
            l2[(curIova >> ANE_PAGE_SHIFT) & 0x7ffu] = 0ULL;
    }
    if (Dev->DartReady)
        AneDartFlushSid0(Dev);
}

static NTSTATUS
AneDartAttachSid0(_Inout_ ANE_DEVICE_STATE *Dev)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    uint32_t ttbr = (uint32_t)((Dev->DartRootPhys >> ANE_PAGE_SHIFT) << 2) | ANE_DART_TTBR_VALID;
    uint32_t tcr = ANE_DART_TCR_TRANSLATE | ANE_DART_TCR_FOUR_LEVEL;

    for (uint32_t d = 0; d < prof->DartCount; ++d) {
        PUCHAR dart = Dev->Dart[d];
        uint32_t p3 = AneRd32(dart, ANE_DART_PARAMS3);
        uint32_t unprot = AneRd32(dart, ANE_DART_UNPROTECT);
        Dev->DartVer[d] = p3 & 0xffffu;
        if ((unprot & (1u << 2)) != 0u) {
            Dev->FailStep = 30u + d;
            return STATUS_ACCESS_DENIED;
        }
        /* SID 0 ONLY: never modify SIDs 1..15 (Exclave / bypass streams). */
        AneWr32(dart, ANE_DART_STREAM_DISABLE, 1u);
        KeMemoryBarrier();
        AneWr32(dart, ANE_DART_TTBR_BASE + 0u, ttbr);
        AneWr32(dart, ANE_DART_TCR_BASE + 0u, tcr);
        KeMemoryBarrier();
        AneWr32(dart, ANE_DART_STREAM_ENABLE, AneRd32(dart, ANE_DART_STREAM_ENABLE) | 1u);
    }
    Dev->DartReady = TRUE;
    AneDartFlushSid0(Dev);
    return STATUS_SUCCESS;
}

static void
AneDartDeactivate(_Inout_ ANE_DEVICE_STATE *Dev)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    if (!Dev->Powered)
        return;
    /* Wait for DART ports idle, then deactivate SID 0 cleanly (Linux ane_fw_dart_deactivate). */
    for (uint32_t d = 0; d < prof->DartCount; ++d) {
        PUCHAR dart = Dev->Dart[d];
        if (!dart)
            continue;
        uint32_t params2 = AneRd32(dart, ANE_DART_PARAMS2);
        uint32_t portsA = (params2 >> 16) & 7u;
        uint32_t portsB = (params2 >> 20) & 7u;
        uint32_t ports = (portsA > portsB) ? portsA : portsB;
        if (ports > 4u)
            ports = 4u;
        for (uint32_t p = 0; p < ports; ++p)
            (void)AnePoll32(dart, ANE_DART_PORT_BUSY_BASE + 4u * p, 0xffffffffu, 0u, 1u, 10000ULL);
    }
    for (uint32_t d = 0; d < prof->DartCount; ++d) {
        PUCHAR dart = Dev->Dart[d];
        if (!dart)
            continue;
        if (Dev->DartVer[d] >= 0x0202u) {
            AneWr32(dart, 0x4060u, 0xffffffffu);
            (void)AneRd32(dart, 0x4060u);
            (void)AneRd32(dart, 0x4000u);
            AneWr32(dart, 0x4000u, 0u);
            AneWr32(dart, 0x704u, 0xffffffffu);
            (void)AneRd32(dart, 0x704u);
        } else {
            AneWr32(dart, ANE_DART_ERROR, 0xffffffffu);
            (void)AneRd32(dart, ANE_DART_ERROR);
        }
        AneWr32(dart, ANE_DART_STREAM_DISABLE, 1u);
        (void)AneRd32(dart, ANE_DART_STREAM_DISABLE);
    }
    if (Dev->DartVer[0] >= 0x0300u) {
        AneInvokeGen3TlbiHvc();
    } else {
        for (uint32_t d = 0; d < prof->DartCount; ++d) {
            if (Dev->Dart[d]) {
                uint32_t cmd = (Dev->DartVer[d] >= 0x0202u) ? 0xa000u : ANE_DART_TLB_CMD_FLUSH_SID;
                AneWr32(Dev->Dart[d], ANE_DART_TLB_CMD, cmd);
                (void)AneRd32(Dev->Dart[d], ANE_DART_TLB_CMD);
            }
        }
    }
    Dev->DartReady = FALSE;
}

/* --------------------------------------------------------- DMA Surface Allocator */

static void
AneDmaFree(_Inout_ ANE_DEVICE_STATE *Dev, _Inout_ ANE_DMA_BUF *Buf)
{
    if (Buf->Iova != 0ULL && Buf->AllocSize != 0ULL) {
        AneDartUnmapRange(Dev, Buf->Iova, Buf->AllocSize);
        if (!Buf->FixedIova)
            AneIovaFree(Dev, Buf->Iova, Buf->AllocSize);
    }
    if (Buf->Mdl) {
        if (Buf->Cpu && Buf->Chunks)
            MmUnmapLockedPages(Buf->Cpu, Buf->Mdl);
        IoFreeMdl(Buf->Mdl);
    }
    if (Buf->ContigRaw) {
        MmFreeContiguousMemorySpecifyCache(Buf->ContigRaw, Buf->ContigRawSize, MmWriteCombined);
    }
    if (Buf->Chunks) {
        for (ULONG i = 0; i < Buf->ChunkCount; ++i) {
            if (Buf->Chunks[i])
                MmFreeContiguousMemorySpecifyCache(Buf->Chunks[i], ANE_PAGE_SIZE, MmWriteCombined);
        }
        ExFreePoolWithTag(Buf->Chunks, ANE_POOL_TAG);
    }
    RtlZeroMemory(Buf, sizeof(*Buf));
}

static NTSTATUS
AneDmaAlloc(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint64_t FixedIova, _In_ uint64_t LogicalSize,
            _In_ BOOLEAN Writable, _Out_ ANE_DMA_BUF *Buf)
{
    RtlZeroMemory(Buf, sizeof(*Buf));
    uint64_t rounded = AneAlignUp64(LogicalSize, ANE_PAGE_SIZE);
    if (rounded == 0ULL || rounded > (64ULL * 1024ULL * 1024ULL))
        return STATUS_INVALID_PARAMETER;

    Buf->Size = LogicalSize;
    Buf->AllocSize = rounded;

    if (FixedIova != 0ULL) {
        Buf->Iova = FixedIova;
        Buf->FixedIova = TRUE;
    } else {
        NTSTATUS st = AneIovaAlloc(Dev, rounded, &Buf->Iova);
        if (!NT_SUCCESS(st))
            return st;
        Buf->FixedIova = FALSE;
    }

    uint64_t pteFlags = ANE_DART2_PTE_NO_CACHE | (Writable ? 0ULL : ANE_DART2_PTE_NO_WRITE);
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = 0;

    /* Try contiguous Normal Non-Cacheable (MmWriteCombined) first for small/medium buffers. */
    PVOID raw = NULL;
    SIZE_T rawBytes = (SIZE_T)(rounded + ANE_PAGE_SIZE);
    if (rounded <= (1024ULL * 1024ULL)) {
        raw = MmAllocateContiguousMemorySpecifyCache(
            rawBytes, low, high, boundary, MmWriteCombined);
    }
    if (raw) {
        RtlZeroMemory(raw, rawBytes);
        uint64_t rawPhys = (uint64_t)MmGetPhysicalAddress(raw).QuadPart;
        uint64_t alignedPhys = AneAlignUp64(rawPhys, ANE_PAGE_SIZE);
        uint64_t delta = alignedPhys - rawPhys;
        Buf->ContigRaw = raw;
        Buf->ContigRawSize = rawBytes;
        Buf->Cpu = (PUCHAR)raw + delta;

        NTSTATUS st = AneDartMapRange(Dev, Buf->Iova, alignedPhys, rounded, pteFlags);
        if (!NT_SUCCESS(st)) {
            AneDmaFree(Dev, Buf);
            return st;
        }
        __dsb(_ARM64_BARRIER_SY);
        return STATUS_SUCCESS;
    }

    /* Fragmentation-proof 16 KiB chunked allocation */
    uint32_t pages16k = (uint32_t)(rounded >> ANE_PAGE_SHIFT);
    boundary.QuadPart = ANE_PAGE_SIZE;
    Buf->Chunks = (PVOID *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(PVOID) * pages16k, ANE_POOL_TAG);
    uint64_t *physArr = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(uint64_t) * pages16k, ANE_POOL_TAG);
    if (!Buf->Chunks || !physArr) {
        if (physArr) ExFreePoolWithTag(physArr, ANE_POOL_TAG);
        AneDmaFree(Dev, Buf);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    for (uint32_t i = 0; i < pages16k; ++i) {
        PVOID ch = MmAllocateContiguousMemorySpecifyCache(
            ANE_PAGE_SIZE, low, high, boundary, MmWriteCombined);
        if (!ch) {
            ExFreePoolWithTag(physArr, ANE_POOL_TAG);
            AneDmaFree(Dev, Buf);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(ch, ANE_PAGE_SIZE);
        Buf->Chunks[i] = ch;
        Buf->ChunkCount = i + 1u;
        physArr[i] = (uint64_t)MmGetPhysicalAddress(ch).QuadPart;
    }

    NTSTATUS st = AneDartMapPages(Dev, Buf->Iova, physArr, pages16k, pteFlags);
    if (!NT_SUCCESS(st)) {
        ExFreePoolWithTag(physArr, ANE_POOL_TAG);
        AneDmaFree(Dev, Buf);
        return st;
    }

    Buf->Mdl = IoAllocateMdl(NULL, (ULONG)rounded, FALSE, FALSE, NULL);
    if (!Buf->Mdl) {
        ExFreePoolWithTag(physArr, ANE_POOL_TAG);
        AneDmaFree(Dev, Buf);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Buf->Mdl->MdlFlags |= MDL_PAGES_LOCKED;
    PPFN_NUMBER pfn = MmGetMdlPfnArray(Buf->Mdl);
    uint32_t pfnIdx = 0;
    for (uint32_t i = 0; i < pages16k; ++i) {
        PFN_NUMBER basePfn = (PFN_NUMBER)(physArr[i] >> PAGE_SHIFT);
        for (uint32_t sub = 0; sub < (ANE_PAGE_SIZE / PAGE_SIZE); ++sub)
            pfn[pfnIdx++] = basePfn + sub;
    }
    ExFreePoolWithTag(physArr, ANE_POOL_TAG);

    Buf->Cpu = (PUCHAR)MmMapLockedPagesSpecifyCache(
        Buf->Mdl, KernelMode, MmWriteCombined, NULL, FALSE, NormalPagePriority);
    if (!Buf->Cpu) {
        AneDmaFree(Dev, Buf);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    __dsb(_ARM64_BARRIER_SY);
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- Power, CE, Bridge, DAPF */

static BOOLEAN
AnePmgrOn(_In_ PUCHAR Pmgr, _In_ uint32_t Off)
{
    uint32_t v = AneRd32(Pmgr, Off);
    if ((v & 0xffu) == 0xffu)
        return TRUE;
    AneWr32(Pmgr, Off, (v & ~0xfu) | 0xfu);
    return AnePoll32(Pmgr, Off, 0xffu, 0xffu, 1u, 100000ULL);
}

static void
AnePmgrOff(_In_ PUCHAR Pmgr, _In_ uint32_t Off)
{
    AneWr32(Pmgr, Off, ANE_PMGR_PS_OFF);
    if (!AnePoll32(Pmgr, Off, ANE_PMGR_PS_OFF_MASK, 0u, 1u, 100000ULL)) {
        if ((AneRd32(Pmgr, Off) & 0xffu) == 0u) {
            AneWr32(Pmgr, Off, ANE_PMGR_PS_OFF | ANE_PMGR_PS_UNLATCH);
            (void)AnePoll32(Pmgr, Off, ANE_PMGR_PS_BUSY, 0u, 1u, 1000ULL);
            AneWr32(Pmgr, Off, ANE_PMGR_PS_OFF);
            (void)AnePoll32(Pmgr, Off, ANE_PMGR_PS_OFF_MASK, 0u, 1u, 1000ULL);
        }
    }
}

static BOOLEAN
AnePmgr2PsdSetState(_In_ PUCHAR PsdBase, _In_ uint32_t ServiceIdx, _In_ uint32_t TargetState)
{
    uint32_t off = ServiceIdx * 0x100u;
    if (AneRd32(PsdBase, off + 0x80u) == TargetState)
        return TRUE;
    AneWr32(PsdBase, off + 0x90u, TargetState);
    uint64_t deadline = AneNowUs() + 1000000ULL;
    for (;;) {
        if ((AneRd32(PsdBase, off + 0xBCu) & 1u) != 0u &&
            AneRd32(PsdBase, off + 0x80u) == TargetState)
            return TRUE;
        if (AneNowUs() >= deadline)
            return FALSE;
        AneSleepUs(10u);
    }
}

static NTSTATUS
AnePowerUp(_Inout_ ANE_DEVICE_STATE *Dev)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);

    if (prof->UsePmgr2Psd) {
        /* T8152 (J804): PMGR2 PSD services 30 & 31, then ANE0_SYS (+0x9e0),
         * then ANE0_CPU (+0x00), ANE0_MPM (+0x40), ANE0_TDBASE (+0x20) on 0x30070c000. */
        if (!Dev->Psd || !Dev->PmgrSub) {
            Dev->FailStep = 17u;
            return STATUS_IO_TIMEOUT;
        }
        if (!AnePmgr2PsdSetState(Dev->Psd, 30u, 2u)) {
            Dev->FailStep = 18u;
            return STATUS_IO_TIMEOUT;
        }
        if (!AnePmgr2PsdSetState(Dev->Psd, 31u, 2u)) {
            Dev->FailStep = 19u;
            return STATUS_IO_TIMEOUT;
        }
        if (!AnePmgrOn(Dev->Pmgr, prof->PmgrSysOff)) {
            Dev->FailStep = 20u;
            return STATUS_IO_TIMEOUT;
        }
        if (!AnePmgrOn(Dev->PmgrSub, prof->PmgrCpuOff)) {
            Dev->FailStep = 21u;
            return STATUS_IO_TIMEOUT;
        }
        if (!AnePmgrOn(Dev->PmgrSub, prof->PmgrMpmOff)) {
            Dev->FailStep = 22u;
            return STATUS_IO_TIMEOUT;
        }
        if (!AnePmgrOn(Dev->PmgrSub, prof->PmgrSubOff)) {
            Dev->FailStep = 24u;
            return STATUS_IO_TIMEOUT;
        }
    } else {
        /* Step 1: Power on ANE_SYS before touching sub-domains / engine / DARTs. */
        if (!AnePmgrOn(Dev->Pmgr, prof->PmgrSysOff)) {
            Dev->FailStep = 20u;
            return STATUS_IO_TIMEOUT;
        }

        /* Step 2: Power on ANE_CPU. */
        if (!AnePmgrOn(Dev->Pmgr, prof->PmgrCpuOff)) {
            Dev->FailStep = 21u;
            return STATUS_IO_TIMEOUT;
        }

        if (prof->HasPwgate) {
            /* T8142: Release PWGATE (+0xc = 0), power ANE_TDBASE, wait PWGATE ack. */
            AneWr32(Dev->Pwgate, ANE_PWGATE_REQ_OFF, 0u);
            if (!AnePoll32(Dev->Pwgate, ANE_PWGATE_REQ_OFF, 3u, 0u, 1u, 100000ULL)) {
                Dev->FailStep = 22u;
                return STATUS_IO_TIMEOUT;
            }
            if (!AnePmgrOn(Dev->Pmgr, prof->PmgrSubOff)) {
                Dev->FailStep = 23u;
                return STATUS_IO_TIMEOUT;
            }
            if (!AnePoll32(Dev->Pwgate, ANE_PWGATE_ACK_OFF, 0xffffffffu, 0u, 1u, 100000ULL)) {
                Dev->FailStep = 24u;
                return STATUS_IO_TIMEOUT;
            }
        } else {
            /* T6031: power on MPM, TD, then BASE (child of TD). No PWGATE. */
            if (prof->PmgrMpmOff != 0u && !AnePmgrOn(Dev->Pmgr, prof->PmgrMpmOff)) {
                Dev->FailStep = 22u;
                return STATUS_IO_TIMEOUT;
            }
            if (prof->PmgrTdOff != 0u && !AnePmgrOn(Dev->Pmgr, prof->PmgrTdOff)) {
                Dev->FailStep = 23u;
                return STATUS_IO_TIMEOUT;
            }
            if (!AnePmgrOn(Dev->Pmgr, prof->PmgrSubOff)) {
                Dev->FailStep = 24u;
                return STATUS_IO_TIMEOUT;
            }
        }
    }

    Dev->Powered = TRUE;

    if (prof->HasCe) {
        /* T8142: CE bring-up (+0x18a4000) — MANDATORY before any scratch access! */
        AneWr64(Dev->Engine, ANE_CE_BASE_OFF + 0x00u, 3ULL);
        if (!AnePoll64(Dev->Engine, ANE_CE_BASE_OFF + 0x08u, 3ULL, 3ULL, 1u, 100000ULL)) {
            Dev->FailStep = 25u;
            return STATUS_IO_TIMEOUT;
        }
        AneWr64(Dev->Engine, ANE_CE_BASE_OFF + 0x08u, 3ULL);
        uint64_t ceState = AneRd64(Dev->Engine, ANE_CE_BASE_OFF + 0x10u);
        uint64_t ceErr = AneRd64(Dev->Engine, ANE_CE_BASE_OFF + 0x18u);
        if ((ceState & 3ULL) != 3ULL || ceErr != 0ULL) {
            Dev->FailStep = 26u;
            return STATUS_IO_DEVICE_ERROR;
        }
    }

    if (prof->HasBridgeOps) {
        /* T8142: Apply all 25 bus-bridge register updates. */
        for (uint32_t i = 0; i < RTL_NUMBER_OF(g_T8142BridgeOps); ++i) {
            uint32_t off = g_T8142BridgeOps[i].Offset;
            uint32_t v = AneRd32(Dev->Engine, off);
            v = (v & ~g_T8142BridgeOps[i].Clear) | g_T8142BridgeOps[i].Set;
            AneWr32(Dev->Engine, off, v);
        }
    }

    InterlockedExchange(&Dev->IrqLive, 1);
    Dev->Stage = ANE_STAGE_POWERED;
    return STATUS_SUCCESS;
}

static NTSTATUS
AnePowerDown(_Inout_ ANE_DEVICE_STATE *Dev)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    if (!Dev->Powered)
        return STATUS_SUCCESS;

    /* The firmware is stopped. Let an ISR that is already running leave the engine. */
    InterlockedExchange(&Dev->IrqLive, 0);
    KeMemoryBarrier();
    AneSleepUs(100u);

    if (prof->UsePmgr2Psd) {
        if (Dev->PmgrSub) {
            AnePmgrOff(Dev->PmgrSub, prof->PmgrSubOff);
            AnePmgrOff(Dev->PmgrSub, prof->PmgrMpmOff);
            AnePmgrOff(Dev->PmgrSub, prof->PmgrCpuOff);
        }
        if (Dev->Pmgr)
            AnePmgrOff(Dev->Pmgr, prof->PmgrSysOff);
    } else if (prof->HasPwgate) {
        /* T8142 reverse of power-up: sub-block, PWGATE=3, CPU off, ANE_SYS off */
        uint32_t sub = AneRd32(Dev->Pmgr, prof->PmgrSubOff);
        AneWr32(Dev->Pmgr, prof->PmgrSubOff, sub & ~0xfu);
        (void)AnePoll32(Dev->Pmgr, prof->PmgrSubOff, 0xf0u, 0u, 1u, 100000ULL);

        AneWr32(Dev->Pwgate, ANE_PWGATE_REQ_OFF, 3u);
        (void)AnePoll32(Dev->Pwgate, ANE_PWGATE_REQ_OFF, 3u, 3u, 1u, 100000ULL);
        AneWr32(Dev->Pwgate, ANE_PWGATE_ACK_OFF, 0u);
        (void)AnePoll32(Dev->Pwgate, ANE_PWGATE_ACK_OFF, 1u, 0u, 1u, 100000ULL);

        AnePmgrOff(Dev->Pmgr, prof->PmgrCpuOff);
        AnePmgrOff(Dev->Pmgr, prof->PmgrSysOff);
    } else {
        /* T6031: child domains + DARTs already off; drop ANE_SYS last. */
        AnePmgrOff(Dev->Pmgr, prof->PmgrSysOff);
    }

    Dev->Powered = FALSE;
    Dev->Booted = FALSE;
    Dev->PmuBaseSet = FALSE;
    Dev->BarKnown = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneProgramDapf(_Inout_ ANE_DEVICE_STATE *Dev)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    for (uint32_t i = 0; i < Dev->DapfCount; ++i) {
        uint32_t off = prof->DapfOff + i * 0x40u;
        uint64_t start = Dev->DapfRanges[i][0];
        uint64_t end = Dev->DapfRanges[i][1];

        if ((AneRd32(Dev->Dart[0], ANE_DART_UNPROTECT) & (1u << 2)) != 0u) {
            Dev->FailStep = 40u;
            return STATUS_ACCESS_DENIED;
        }
        AneWr32(Dev->Engine, off + 0x04u, 0u);
        AneWr32(Dev->Engine, off + 0x08u, (uint32_t)start);
        AneWr32(Dev->Engine, off + 0x0cu, (uint32_t)(start >> 32));
        AneWr32(Dev->Engine, off + 0x10u, (uint32_t)end);
        AneWr32(Dev->Engine, off + 0x14u, (uint32_t)(end >> 32));
        AneWr32(Dev->Engine, off + 0x00u, 0x31u);
        AneWr32(Dev->Engine, off + 0x20u, 1u);

        uint32_t r0 = AneRd32(Dev->Engine, off + 0x00u);
        uint64_t rs = AneRd64(Dev->Engine, off + 0x08u);
        uint64_t re = AneRd64(Dev->Engine, off + 0x10u);
        uint32_t r20 = AneRd32(Dev->Engine, off + 0x20u);
        if ((r0 & 0x333u) != 0x31u || rs != start ||
            (re & prof->DapfEndMask) != (end & prof->DapfEndMask) ||
            (r20 & 0xffffu) != 1u) {
            Dev->FailStep = 41u + i;
            return STATUS_IO_DEVICE_ERROR;
        }
    }
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- 8-Channel Ring Transport */

static PUCHAR
AneRingSlot(_In_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Ch)
{
    return Dev->Ipc.Cpu + Dev->Channels[Ch].Offset +
           (size_t)Dev->Channels[Ch].Head * ANE_FW_SLOT_SIZE;
}

static void
AneRingDoorbell(_In_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Ch)
{
    __dsb(_ARM64_BARRIER_SY);
    AneWr32(Dev->Engine, AneProf(Dev)->DoorbellOff, 1u << Dev->Channels[Ch].Bit);
}

static void
AneRingAdvance(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Ch)
{
    Dev->Channels[Ch].Head = (Dev->Channels[Ch].Head + 1u) % Dev->Channels[Ch].Slots;
    if (Ch == ANE_CH_SHAREDMALLOC && Dev->SharedReady > 0u)
        Dev->SharedReady--;
}

static NTSTATUS
AneParseChannelTable(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint64_t TableDva)
{
    static const char *const kNames[ANE_FW_CHANNELS] = {
        "TERMINAL", "IO", "DEBUG", "BUF_H2T", "BUF_T2H",
        "SHAREDMALLOC", "IO_T2H", "DATA_CHAIN_H2T"
    };
    if (TableDva != Dev->Ipc.Iova)
        return STATUS_DEVICE_PROTOCOL_ERROR;

    __dsb(_ARM64_BARRIER_SY);
    uint8_t snap[ANE_FW_TABLE_SIZE];
    RtlCopyMemory(snap, Dev->Ipc.Cpu, sizeof(snap));

    uint32_t seen = 0;
    RtlZeroMemory(Dev->Channels, sizeof(Dev->Channels));

    for (uint32_t i = 0; i < ANE_FW_CHANNELS; ++i) {
        const uint8_t *desc = snap + i * ANE_FW_DESC_SIZE;
        uint32_t match = ANE_FW_CHANNELS;
        for (uint32_t j = 0; j < ANE_FW_CHANNELS; ++j) {
            if (AppleAdtStrEq((const char *)desc, 64u, kNames[j])) {
                match = j;
                break;
            }
        }
        if (match == ANE_FW_CHANNELS || (seen & (1u << match)) != 0u)
            return STATUS_DEVICE_PROTOCOL_ERROR;
        seen |= (1u << match);

        uint32_t type = AneGet32(desc + 0x40u);
        uint32_t bit = AneGet32(desc + 0x44u);
        uint64_t slots = AneGet64(desc + 0x48u);
        uint64_t ring = AneGet64(desc + 0x50u);
        if (type > 2u || bit >= 32u || slots == 0ULL || slots > 0x400ULL ||
            (ring & (ANE_FW_SLOT_SIZE - 1ULL)) != 0ULL ||
            ring < Dev->Ipc.Iova ||
            ring + slots * ANE_FW_SLOT_SIZE > Dev->Ipc.Iova + Dev->Ipc.Size)
            return STATUS_DEVICE_PROTOCOL_ERROR;

        Dev->Channels[match].Index = i;
        Dev->Channels[match].Type = type;
        Dev->Channels[match].Bit = bit;
        Dev->Channels[match].Slots = (uint32_t)slots;
        Dev->Channels[match].Offset = ring - Dev->Ipc.Iova;
        Dev->Channels[match].Head = 0u;
    }

    if (seen != 0xffu)
        return STATUS_DEVICE_PROTOCOL_ERROR;

    /* Arm all H2T (type == 0) slots with word0 = 1. */
    for (uint32_t ch = 0; ch < ANE_FW_CHANNELS; ++ch) {
        if (Dev->Channels[ch].Type != 0u)
            continue;
        for (uint32_t s = 0; s < Dev->Channels[ch].Slots; ++s) {
            PUCHAR p = Dev->Ipc.Cpu + Dev->Channels[ch].Offset + (size_t)s * ANE_FW_SLOT_SIZE;
            AnePut64(p + 8u, 0ULL);
            AnePut64(p + 16u, 0ULL);
            __dsb(_ARM64_BARRIER_SY);
            AnePut64(p, 1ULL);
        }
    }
    __dsb(_ARM64_BARRIER_SY);
    Dev->PoolUsed = ANE_FW_POOL_RESERVED;
    Dev->SharedReady = 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS
AnePollIrq(_Inout_ ANE_DEVICE_STATE *Dev, _Out_opt_ uint32_t *OutPending)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    AnePumpMailbox(Dev);
    uint32_t pending = AneRd32(Dev->Engine, prof->IrqStatusOff);
    if ((pending & ~0xffu) != 0u)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    if (pending != 0u)
        AneWr32(Dev->Engine, prof->IrqAckOff, pending);
    pending |= (uint32_t)InterlockedExchange(&Dev->LatchedIrqPending, 0);
    if (OutPending)
        *OutPending = pending;

    /* Capture notified SHAREDMALLOC batch before replying to any entry (Linux ane_fw_transport_irq). */
    uint32_t shmBit = 1u << Dev->Channels[ANE_CH_SHAREDMALLOC].Bit;
    if ((pending & shmBit) != 0u) {
        const ANE_CHANNEL *c = &Dev->Channels[ANE_CH_SHAREDMALLOC];
        __dsb(_ARM64_BARRIER_SY);
        uint32_t ready = 0u;
        for (uint32_t n = 0; n < c->Slots; ++n) {
            uint32_t slot = (c->Head + n) % c->Slots;
            PUCHAR p = Dev->Ipc.Cpu + c->Offset + (size_t)slot * ANE_FW_SLOT_SIZE;
            uint64_t w0 = AneGet64(p);
            __dsb(_ARM64_BARRIER_SY);
            uint64_t w1 = AneGet64(p + 8u);
            uint64_t w2 = AneGet64(p + 16u);
            if ((w0 & 1ULL) != 0ULL)
                break;
            if (w0 == 0ULL && w1 == 0ULL && w2 == 0ULL)
                break;
            ready++;
        }
        if (ready > Dev->SharedReady)
            Dev->SharedReady = ready;
    }
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- ISP Peer Surface Maps */

/*
 * Map a peer's pages (its rings, its networks file, or a surface its firmware
 * named by ID) into the firmware's window. Cacheable like Linux IOMMU_CACHE:
 * the ISP's surfaces are cached memory its own DART maps coherently.
 */
static NTSTATUS
AnePeerMapPages(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Id,
                _In_reads_(PageCount) const uint64_t *Phys, _In_ uint32_t PageCount,
                _Out_ uint64_t *OutDva)
{
    *OutDva = 0ULL;
    if (!Phys || PageCount == 0u || PageCount > (512u * 1024u * 1024u / ANE_PAGE_SIZE))
        return STATUS_INVALID_PARAMETER;
    for (uint32_t i = 0; i < PageCount; ++i) {
        if ((Phys[i] & (ANE_PAGE_SIZE - 1ULL)) != 0ULL || Phys[i] == 0ULL ||
            Phys[i] >= Dev->DartPaLimit)
            return STATUS_INVALID_ADDRESS;
    }

    uint32_t slot = ANE_PEER_MAPS_MAX;
    for (uint32_t i = 0; i < ANE_PEER_MAPS_MAX; ++i) {
        if (!Dev->PeerMaps[i].Used) {
            slot = i;
            break;
        }
    }
    if (slot == ANE_PEER_MAPS_MAX)
        return STATUS_INSUFFICIENT_RESOURCES;

    uint64_t size = (uint64_t)PageCount << ANE_PAGE_SHIFT;
    uint64_t dva = 0ULL;
    NTSTATUS st = AneIovaAlloc(Dev, size, &dva);
    if (!NT_SUCCESS(st))
        return st;
    st = AneDartMapPages(Dev, dva, Phys, PageCount, 0ULL);
    if (!NT_SUCCESS(st)) {
        AneDartUnmapRange(Dev, dva, size);
        AneIovaFree(Dev, dva, size);
        return st;
    }
    __dsb(_ARM64_BARRIER_SY);
    Dev->PeerMaps[slot].Used = TRUE;
    Dev->PeerMaps[slot].Id = Id;
    Dev->PeerMaps[slot].Dva = dva;
    Dev->PeerMaps[slot].Size = size;
    *OutDva = dva;
    return STATUS_SUCCESS;
}

/* Unmap one peer map; the surface reference goes back to the peer (PutSurface). */
static void
AnePeerUnmapOne(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Slot)
{
    ANE_PEER_MAP *m = &Dev->PeerMaps[Slot];
    if (!m->Used)
        return;
    AneDartUnmapRange(Dev, m->Dva, m->Size);
    AneIovaFree(Dev, m->Dva, m->Size);
    if (m->Id != 0u && Dev->Peer.PutSurface)
        Dev->Peer.PutSurface(Dev->Peer.Context, m->Id);
    RtlZeroMemory(m, sizeof(*m));
}

static void
AnePeerUnmapAll(_Inout_ ANE_DEVICE_STATE *Dev)
{
    for (uint32_t i = 0; i < ANE_PEER_MAPS_MAX; ++i)
        AnePeerUnmapOne(Dev, i);
}

/* SHAREDMALLOC asks for the peer's surface Id (w0 = 0, w1 = 0, w2 = Id). */
static NTSTATUS
AnePeerMapSurface(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Id,
                  _Out_ uint64_t *OutDva, _Out_ uint64_t *OutSize)
{
    *OutDva = 0ULL;
    *OutSize = 0ULL;
    if (!Dev->PeerOn || Id == 0u || !Dev->Peer.GetSurface)
        return STATUS_DEVICE_NOT_CONNECTED;

    ULONGLONG *phys = NULL;
    ULONG pages = 0u;
    ULONGLONG bytes = 0ULL;
    NTSTATUS st = Dev->Peer.GetSurface(Dev->Peer.Context, Id, &phys, &pages, &bytes);
    if (!NT_SUCCESS(st))
        return st;
    if (!phys || pages == 0u || bytes == 0ULL ||
        bytes != ((uint64_t)pages << ANE_PAGE_SHIFT)) {
        st = STATUS_DEVICE_PROTOCOL_ERROR;
    } else {
        st = AnePeerMapPages(Dev, Id, (const uint64_t *)phys, (uint32_t)pages, OutDva);
    }
    if (phys)
        ExFreePoolWithTag(phys, APPLE_ANE_PEER_POOL_TAG);
    if (!NT_SUCCESS(st)) {
        if (Dev->Peer.PutSurface)
            Dev->Peer.PutSurface(Dev->Peer.Context, Id);
        return st;
    }
    *OutSize = bytes;
    Dev->PeerMapped++;
    return STATUS_SUCCESS;
}

/* A FREE of a DVA AnePeerMapSurface returned; STATUS_NOT_FOUND for any other. */
static NTSTATUS
AnePeerUnmapSurface(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint64_t Dva)
{
    for (uint32_t i = 0; i < ANE_PEER_MAPS_MAX; ++i) {
        if (Dev->PeerMaps[i].Used && Dev->PeerMaps[i].Id != 0u && Dev->PeerMaps[i].Dva == Dva) {
            AnePeerUnmapOne(Dev, i);
            Dev->PeerUnmapped++;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_NOT_FOUND;
}

/* Answer a peer SHAREDMALLOC entry in place (Linux ane_fw_transport_peer_reply). */
static void
AnePeerSharedReply(_Inout_ ANE_DEVICE_STATE *Dev, _In_ PUCHAR Slot,
                   _In_ uint64_t W0, _In_ uint64_t W1, _In_ uint64_t W2)
{
    AnePut64(Slot + 8u, W1);
    AnePut64(Slot + 16u, W2);
    __dsb(_ARM64_BARRIER_SY);
    AnePut64(Slot, W0);
    __dsb(_ARM64_BARRIER_SY);
    AneRingDoorbell(Dev, ANE_CH_SHAREDMALLOC);
    AneRingAdvance(Dev, ANE_CH_SHAREDMALLOC);
}

static NTSTATUS
AneServiceSharedMalloc(_Inout_ ANE_DEVICE_STATE *Dev)
{
    if (Dev->SharedReady == 0u) {
        NTSTATUS st = AnePollIrq(Dev, NULL);
        if (!NT_SUCCESS(st))
            return st;
        if (Dev->SharedReady == 0u)
            return STATUS_PENDING;
    }

    PUCHAR p = AneRingSlot(Dev, ANE_CH_SHAREDMALLOC);
    __dsb(_ARM64_BARRIER_SY);
    uint64_t w0 = AneGet64(p);
    __dsb(_ARM64_BARRIER_SY);
    uint64_t w1 = AneGet64(p + 8u);
    uint64_t w2 = AneGet64(p + 16u);
    if ((w0 & 1ULL) != 0ULL || (w0 == 0ULL && w1 == 0ULL && w2 == 0ULL))
        return STATUS_PENDING;

    if (w0 != 0ULL && w1 == 0ULL && w2 == 0ULL) {
        /* FREE of a peer surface: answered (1, 0, 0), as macOS does. */
        NTSTATUS pst = AnePeerUnmapSurface(Dev, w0);
        if (NT_SUCCESS(pst)) {
            AnePeerSharedReply(Dev, p, 1ULL, 0ULL, 0ULL);
            return STATUS_SUCCESS;
        }
    }

    if (w0 == 0ULL && w1 == 0ULL && Dev->PeerOn) {
        /* The peer's firmware named one of its surfaces: map it (w2 = its ID). */
        uint64_t dva = 0ULL, bytes = 0ULL;
        NTSTATUS pst = (w2 > 0xffffffffULL) ? STATUS_INVALID_PARAMETER :
                       AnePeerMapSurface(Dev, (uint32_t)w2, &dva, &bytes);
        if (NT_SUCCESS(pst) && (dva == 0ULL || (dva & 1ULL) != 0ULL || bytes == 0ULL))
            pst = STATUS_DEVICE_PROTOCOL_ERROR;
        if (!NT_SUCCESS(pst)) {
            Dev->PeerErrors++;
            Dev->PeerLastError = (uint32_t)pst;
            return pst;
        }
        AnePeerSharedReply(Dev, p, dva | 1ULL, bytes, w2);
        return STATUS_SUCCESS;
    }

    if (w0 != 0ULL) {
        /* SHAREDMALLOC FREE: retire matching surface and reply dva|1. */
        uint32_t idx = Dev->SharedCount;
        for (uint32_t i = 0; i < Dev->SharedCount; ++i) {
            if (!Dev->Shared[i].Retired && Dev->Shared[i].Buf.Iova == w0) {
                idx = i;
                break;
            }
        }
        if (idx == Dev->SharedCount)
            return STATUS_NOT_FOUND;
        AnePut64(p + 8u, 0ULL);
        AnePut64(p + 16u, 0ULL);
        __dsb(_ARM64_BARRIER_SY);
        AnePut64(p, AneProf(Dev)->NativeFree ? 1ULL : (w0 | 1ULL));
        AneRingDoorbell(Dev, ANE_CH_SHAREDMALLOC);
        Dev->Shared[idx].Retired = TRUE;
        AneRingAdvance(Dev, ANE_CH_SHAREDMALLOC);
        return STATUS_SUCCESS;
    }

    /* SHAREDMALLOC ALLOC: w1 = bytes, w2 = tag */
    if (w1 == 0ULL || w1 > (16ULL * 1024ULL * 1024ULL))
        return STATUS_INVALID_BUFFER_SIZE;
    uint64_t size = AneAlignUp64(w1, ANE_PAGE_SIZE);

    /* Reuse retired allocation with same tag and size if available. */
    for (uint32_t i = 0; i < Dev->SharedCount; ++i) {
        if (Dev->Shared[i].Retired && Dev->Shared[i].Tag == w2 &&
            Dev->Shared[i].Buf.AllocSize == size) {
            RtlZeroMemory(Dev->Shared[i].Buf.Cpu, (SIZE_T)size);
            __dsb(_ARM64_BARRIER_SY);
            Dev->Shared[i].Retired = FALSE;
            AnePut64(p + 8u, 0ULL);
            AnePut64(p + 16u, (uint64_t)(i + 1u));
            __dsb(_ARM64_BARRIER_SY);
            AnePut64(p, Dev->Shared[i].Buf.Iova | 1ULL);
            AneRingDoorbell(Dev, ANE_CH_SHAREDMALLOC);
            AneRingAdvance(Dev, ANE_CH_SHAREDMALLOC);
            return STATUS_SUCCESS;
        }
    }

    if (Dev->SharedCount >= ANE_FW_SHARED_MAX ||
        Dev->SharedBytes + size > ANE_FW_SHARED_TOTAL)
        return STATUS_INSUFFICIENT_RESOURCES;

    uint32_t idx = Dev->SharedCount;
    NTSTATUS st = AneDmaAlloc(Dev, 0ULL, size, TRUE, &Dev->Shared[idx].Buf);
    if (!NT_SUCCESS(st))
        return st;
    Dev->Shared[idx].Tag = w2;
    Dev->Shared[idx].Retired = FALSE;
    Dev->SharedCount++;
    Dev->SharedBytes += size;

    AnePut64(p + 8u, 0ULL);
    AnePut64(p + 16u, (uint64_t)(idx + 1u));
    __dsb(_ARM64_BARRIER_SY);
    AnePut64(p, Dev->Shared[idx].Buf.Iova | 1ULL);
    AneRingDoorbell(Dev, ANE_CH_SHAREDMALLOC);
    AneRingAdvance(Dev, ANE_CH_SHAREDMALLOC);
    return STATUS_SUCCESS;
}

static PUCHAR
AneResolveFwDva(_In_ ANE_DEVICE_STATE *Dev, _In_ uint64_t Dva, _In_ uint64_t Size)
{
    if (Dva >= Dev->Ipc.Iova && Dva + Size <= Dev->Ipc.Iova + Dev->Ipc.Size)
        return Dev->Ipc.Cpu + (Dva - Dev->Ipc.Iova);
    if (Dva >= Dev->Pool.Iova && Dva + Size <= Dev->Pool.Iova + Dev->Pool.Size)
        return Dev->Pool.Cpu + (Dva - Dev->Pool.Iova);
    for (uint32_t i = 0; i < Dev->SharedCount; ++i) {
        if (!Dev->Shared[i].Retired &&
            Dva >= Dev->Shared[i].Buf.Iova &&
            Dva + Size <= Dev->Shared[i].Buf.Iova + Dev->Shared[i].Buf.AllocSize)
            return Dev->Shared[i].Buf.Cpu + (Dva - Dev->Shared[i].Buf.Iova);
    }
    return NULL;
}

static void
AneDrainTerminal(_Inout_ ANE_DEVICE_STATE *Dev)
{
    const ANE_CHANNEL *c = &Dev->Channels[ANE_CH_TERMINAL];
    if (c->Type != 2u || c->Slots == 0u)
        return;
    for (uint32_t i = 0; i < c->Slots; ++i) {
        PUCHAR slot = AneRingSlot(Dev, ANE_CH_TERMINAL);
        __dsb(_ARM64_BARRIER_SY);
        uint64_t hdr = AneGet64(slot);
        if ((hdr & 1ULL) != 0ULL)
            break;
        __dsb(_ARM64_BARRIER_SY);
        AnePut64(slot, 1ULL);
        __dsb(_ARM64_BARRIER_SY);
        AneRingAdvance(Dev, ANE_CH_TERMINAL);
    }
}

static NTSTATUS
AneConsumeT2H(_Inout_ ANE_DEVICE_STATE *Dev, _Out_writes_bytes_(Cap) uint8_t *Report,
              _In_ uint32_t Cap, _Out_ uint32_t *OutSize)
{
    PUCHAR p = AneRingSlot(Dev, ANE_CH_IO_T2H);
    __dsb(_ARM64_BARRIER_SY);
    uint64_t w0 = AneGet64(p);
    __dsb(_ARM64_BARRIER_SY);
    uint64_t w1 = AneGet64(p + 8u);
    if ((w0 & 1ULL) != 0ULL || (w0 == 0ULL && w1 == 0ULL))
        return STATUS_PENDING;
    uint64_t w2 = AneGet64(p + 16u);
    if ((w0 & 3ULL) != 0ULL || w1 < 8ULL || w2 != 0ULL || w1 > Cap)
        return STATUS_DEVICE_PROTOCOL_ERROR;

    PUCHAR src = AneResolveFwDva(Dev, w0, w1);
    if (!src)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    RtlCopyMemory(Report, src, (SIZE_T)w1);
    *OutSize = (uint32_t)w1;

    __dsb(_ARM64_BARRIER_SY);
    AnePut64(p, w0 | 1ULL);
    AneRingDoorbell(Dev, ANE_CH_IO_T2H);
    AneRingAdvance(Dev, ANE_CH_IO_T2H);
    return STATUS_SUCCESS;
}

/*
 * Publish a command on Ch (ANE_CH_IO or ANE_CH_DATA_CHAIN_H2T) and wait for
 * its ring completion, servicing SHAREDMALLOC and optional T2H events meanwhile.
 * If KeepInPool is FALSE, rewinds PoolUsed after completion (safe for transient
 * commands like EXECUTE / POWER_GATE / STOP).
 */
static NTSTATUS
AneSendCommand(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Ch,
               _Inout_updates_bytes_(Size) uint8_t *Cmd, _In_ uint32_t Size,
               _In_ BOOLEAN KeepInPool, _In_ uint64_t TimeoutUs)
{
    uint32_t savedPoolUsed = Dev->PoolUsed;
    uint32_t off = (uint32_t)AneAlignUp64(Dev->PoolUsed, ANE_FW_SLOT_SIZE);
    if (off + Size > ANE_FW_POOL_SIZE)
        return STATUS_INSUFFICIENT_RESOURCES;

    PUCHAR slot = AneRingSlot(Dev, Ch);
    __dsb(_ARM64_BARRIER_SY);
    uint64_t hdr = AneGet64(slot);
    if ((hdr & 2ULL) != 0ULL)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    if ((hdr & 1ULL) == 0ULL)
        return STATUS_DEVICE_BUSY;

    PUCHAR dst = Dev->Pool.Cpu + off;
    uint64_t cmdDva = Dev->Pool.Iova + off;
    RtlCopyMemory(dst, Cmd, Size);
    Dev->PoolUsed = off + Size;

    AnePut64(slot + 8u, Size);
    AnePut64(slot + 16u, Size);
    __dsb(_ARM64_BARRIER_SY);
    AnePut64(slot, cmdDva);
    AneRingDoorbell(Dev, Ch);

    uint64_t deadline = AneNowUs() + TimeoutUs;
    for (;;) {
        __dsb(_ARM64_BARRIER_SY);
        uint64_t cur = AneGet64(slot);
        if ((cur & 2ULL) != 0ULL) {
            if (!KeepInPool) Dev->PoolUsed = savedPoolUsed;
            Dev->LastError = 0xE0010000u | (uint32_t)(cur & 0xffffu);
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if ((cur & 1ULL) != 0ULL) {
            __dsb(_ARM64_BARRIER_SY);
            uint64_t rLen = AneGet64(slot + 8u);
            uint64_t rRes = AneGet64(slot + 16u);
            if ((cur & ~1ULL) != cmdDva || rLen != Size || rRes != 0ULL) {
                if (!KeepInPool) Dev->PoolUsed = savedPoolUsed;
                Dev->LastError = 0xE0020000u | ((uint32_t)(rRes & 0xffu) << 8) | ((rLen != Size) ? 1u : 0u);
                return STATUS_DEVICE_PROTOCOL_ERROR;
            }
            RtlCopyMemory(Cmd, dst, Size);
            AneRingAdvance(Dev, Ch);
            if (!KeepInPool)
                Dev->PoolUsed = savedPoolUsed;
            uint16_t ack = AneGet16(Cmd + 6u);
            if (ack != 0u) {
                Dev->LastError = 0xE0030000u | ack;
                return STATUS_UNSUCCESSFUL;
            }
            return STATUS_SUCCESS;
        }

        /* Service any SHAREDMALLOC request and drain TERMINAL while firmware processes the command. */
        NTSTATUS shmSt = AneServiceSharedMalloc(Dev);
        if (!NT_SUCCESS(shmSt) && shmSt != STATUS_PENDING) {
            if (!KeepInPool) Dev->PoolUsed = savedPoolUsed;
            return shmSt;
        }
        AneDrainTerminal(Dev);

        if (AneNowUs() >= deadline) {
            AneDartCaptureErrors(Dev);
            if (!KeepInPool) Dev->PoolUsed = savedPoolUsed;
            return STATUS_IO_TIMEOUT;
        }
        AneSleepUs(50u);
    }
}

/* --------------------------------------------------------- ISP Peer Endpoint (MLVNR) */

/*
 * One command the firmware answers in place with a reply of the same length:
 * the u32 at +0 stays 0, the u16 at +4 echoes the command, the u16 at +6 is
 * its status (Linux h16_reply_header).
 */
static NTSTATUS
AnePeerCall(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Ch,
            _Inout_updates_bytes_(Size) uint8_t *Cmd, _In_ uint32_t Size)
{
    uint16_t id = AneGet16(Cmd + 4u);
    NTSTATUS st = AneSendCommand(Dev, Ch, Cmd, Size, FALSE, ANE_FW_TIMEOUT_US);
    if (!NT_SUCCESS(st))
        return st;
    if (AneGet32(Cmd) != 0u || AneGet16(Cmd + 4u) != id) {
        Dev->LastError = 0xE0040000u | id;
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AnePeerGate(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Value)
{
    uint8_t cmd[ANE_GATE_SIZE] = {0};
    AnePut16(cmd + 4u, ANE_CMD_POWER_GATE);
    AnePut32(cmd + 8u, Value);
    return AnePeerCall(Dev, ANE_CH_DATA_CHAIN_H2T, cmd, sizeof(cmd));
}

/* LOAD_AFPP / UNLOAD_AFPP: two words macOS sets to 1, then the buffer (Linux ane_h16_afpp_encode). */
static NTSTATUS
AnePeerAfpp(_Inout_ ANE_DEVICE_STATE *Dev, _In_ BOOLEAN Load)
{
    uint8_t cmd[ANE_AFPP_CMD_SIZE] = {0};
    AnePut16(cmd + 4u, Load ? ANE_CMD_LOAD_AFPP : ANE_CMD_UNLOAD_AFPP);
    AnePut32(cmd + 0x08u, 1u);
    AnePut32(cmd + 0x18u, 1u);
    AnePut64(cmd + 0x20u, Dev->PeerAfppDva);
    AnePut64(cmd + 0x28u, Dev->PeerAfppSize);
    return AnePeerCall(Dev, ANE_CH_IO, cmd, sizeof(cmd));
}

/*
 * IPC_ENDPOINT_SET2 / UNSET2, packed: index, the ring the engine reads (the
 * peer writes it: rx) and the ring it writes (tx), then the peer's doorbell
 * and value. The u64 at +0x0c and +0x24 are only 4-byte aligned (Linux
 * ane_h16_endpoint_encode).
 */
static NTSTATUS
AnePeerEndpoint(_Inout_ ANE_DEVICE_STATE *Dev, _In_ BOOLEAN Set)
{
    uint8_t cmd[ANE_ENDPOINT_CMD_SIZE] = {0};
    AnePut16(cmd + 4u, Set ? ANE_CMD_IPC_ENDPOINT_SET2 : ANE_CMD_IPC_ENDPOINT_UNSET2);
    AnePut32(cmd + 0x08u, 0u);
    AnePut64(cmd + 0x0cu, Dev->PeerRxDva);
    AnePut32(cmd + 0x14u, Dev->Peer.RingSize);
    AnePut64(cmd + 0x18u, Dev->PeerTxDva);
    AnePut32(cmd + 0x20u, Dev->Peer.RingSize);
    AnePut64(cmd + 0x24u, Dev->Peer.Doorbell);
    AnePut32(cmd + 0x2cu, Dev->Peer.DoorbellValue);
    return AnePeerCall(Dev, ANE_CH_IO, cmd, sizeof(cmd));
}

/*
 * Take one IO_T2H report and drop it. With the endpoint set the firmware posts
 * reports for the peer's work while nothing waits; an unread report holds one
 * of its command slots, and once all of them are held the firmware stops a few
 * seconds into an MLVNR stream.
 */
static NTSTATUS
AnePeerDropT2H(_Inout_ ANE_DEVICE_STATE *Dev)
{
    PUCHAR p = AneRingSlot(Dev, ANE_CH_IO_T2H);
    __dsb(_ARM64_BARRIER_SY);
    uint64_t w0 = AneGet64(p);
    __dsb(_ARM64_BARRIER_SY);
    uint64_t w1 = AneGet64(p + 8u);
    if ((w0 & 1ULL) != 0ULL || (w0 == 0ULL && w1 == 0ULL))
        return STATUS_PENDING;
    __dsb(_ARM64_BARRIER_SY);
    AnePut64(p, w0 | 1ULL);
    AneRingDoorbell(Dev, ANE_CH_IO_T2H);
    AneRingAdvance(Dev, ANE_CH_IO_T2H);
    Dev->PeerReports++;
    return STATUS_SUCCESS;
}

/*
 * Serve the firmware outside any request (Linux ane_h16_session_service):
 * SHAREDMALLOC until empty, then every IO_T2H report, then TERMINAL.
 */
static NTSTATUS
AnePeerServiceLocked(_Inout_ ANE_DEVICE_STATE *Dev)
{
    if (!Dev->Booted || Dev->Stage != ANE_STAGE_READY)
        return STATUS_SUCCESS;
    NTSTATUS st = AnePollIrq(Dev, NULL);
    if (!NT_SUCCESS(st))
        return st;
    for (uint32_t n = 0; n < 256u; ++n) {
        st = AneServiceSharedMalloc(Dev);
        if (st == STATUS_PENDING)
            break;
        if (!NT_SUCCESS(st))
            return st;
    }
    for (uint32_t n = 0; n < 256u; ++n) {
        st = AnePeerDropT2H(Dev);
        if (st == STATUS_PENDING)
            break;
    }
    AneDrainTerminal(Dev);
    return STATUS_SUCCESS;
}

/*
 * After UNSET2 the firmware asks to unmap the peer's surfaces and waits for
 * the answers: serve SHAREDMALLOC until it has been quiet for 10 ms, at most
 * 100 ms (Linux ane_fw_transport_settle).
 */
static void
AnePeerSettleLocked(_Inout_ ANE_DEVICE_STATE *Dev)
{
    uint64_t start = AneNowUs(), last = start;
    for (;;) {
        if (!NT_SUCCESS(AnePollIrq(Dev, NULL)))
            return;
        NTSTATUS st = AneServiceSharedMalloc(Dev);
        uint64_t now = AneNowUs();
        if (NT_SUCCESS(st))
            last = now;
        else if (st != STATUS_PENDING)
            return;
        while (AnePeerDropT2H(Dev) == STATUS_SUCCESS)
            ;
        AneDrainTerminal(Dev);
        if (now - last >= ANE_PEER_SETTLE_QUIET_US || now - start >= ANE_PEER_SETTLE_LIMIT_US)
            return;
        AneSleepUs(200u);
    }
}

static BOOLEAN
AnePeerPagesValid(_In_ const APPLE_ANE_PEER_PAGES *Pages, _In_ uint64_t Bytes)
{
    return Pages->Phys != NULL && Pages->PageCount != 0u &&
           (uint64_t)Pages->PageCount * ANE_PAGE_SIZE >= Bytes;
}

/*
 * Give the firmware the peer's endpoint, as macOS does when the camera starts
 * (Linux ane_fw_cold_peer_attach + ane_h16_session_peer_set): map the rings
 * and the networks, hold the power gate open, mcache if this boot has none,
 * LOAD_AFPP (the firmware takes no networks once the endpoint is set), SET2.
 */
static NTSTATUS
AnePeerAttachLocked(_Inout_ ANE_DEVICE_STATE *Dev, _In_ const APPLE_ANE_PEER *Peer,
                    _Out_ uint64_t *Doorbell, _Out_ uint32_t *DoorbellValue,
                    _Out_opt_ APPLE_ANE_PEER_ATTACH_INFO *Info)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    NTSTATUS st;

    *Doorbell = 0ULL;
    *DoorbellValue = 0u;
    if (Info)
        RtlZeroMemory(Info, sizeof(*Info));
    if (!Peer || Peer->Size < sizeof(APPLE_ANE_PEER) || !Peer->GetSurface ||
        !Peer->PutSurface || Peer->RingSize == 0u ||
        (Peer->RingSize & (ANE_PAGE_SIZE - 1u)) != 0u || Peer->Doorbell == 0ULL ||
        !AnePeerPagesValid(&Peer->Tx, Peer->RingSize) ||
        !AnePeerPagesValid(&Peer->Rx, Peer->RingSize) ||
        (Peer->Networks.PageCount != 0u &&
         (Peer->NetworksSize == 0ULL || Peer->NetworksSize > (64ULL << 20) ||
          !AnePeerPagesValid(&Peer->Networks, Peer->NetworksSize))))
        return STATUS_INVALID_PARAMETER;
    if (prof->PeerDoorbellOff == 0u)
        return STATUS_NOT_SUPPORTED;
    if (Dev->Stage != ANE_STAGE_READY || !Dev->Booted || !Dev->Powered)
        return STATUS_DEVICE_NOT_READY;
    if (Dev->PeerOn)
        return STATUS_DEVICE_BUSY;

    /* Leftovers of a detach that could not reach the firmware. */
    AnePeerUnmapAll(Dev);

    Dev->Peer = *Peer;
    Dev->Peer.Tx.Phys = NULL;
    Dev->Peer.Rx.Phys = NULL;
    Dev->Peer.Networks.Phys = NULL;
    Dev->PeerTxDva = Dev->PeerRxDva = Dev->PeerAfppDva = 0ULL;
    Dev->PeerAfppSize = 0ULL;

    st = AnePeerMapPages(Dev, 0u, Peer->Tx.Phys, Peer->RingSize / ANE_PAGE_SIZE, &Dev->PeerTxDva);
    if (NT_SUCCESS(st))
        st = AnePeerMapPages(Dev, 0u, Peer->Rx.Phys, Peer->RingSize / ANE_PAGE_SIZE,
                             &Dev->PeerRxDva);
    if (NT_SUCCESS(st) && Peer->Networks.PageCount != 0u) {
        uint32_t pages = (uint32_t)(AneAlignUp64(Peer->NetworksSize, ANE_PAGE_SIZE) >> ANE_PAGE_SHIFT);
        st = AnePeerMapPages(Dev, 0u, Peer->Networks.Phys, pages, &Dev->PeerAfppDva);
        if (NT_SUCCESS(st))
            Dev->PeerAfppSize = Peer->NetworksSize;
    }
    if (!NT_SUCCESS(st))
        goto unmap;

    /* Map requests may follow SET2 at once. */
    Dev->PeerOn = TRUE;
    if (!Dev->GateHeld) {
        st = AnePeerGate(Dev, 0u);
        if (!NT_SUCCESS(st))
            goto off;
        Dev->GateHeld = TRUE;
    }
    if (!Dev->McacheReady && prof->PeerSpillDsid != 0u) {
        uint8_t cmd[ANE_MCACHE_DSID_SET_SIZE] = {0};
        AnePut16(cmd + 4u, ANE_CMD_MCACHE_SIZE_GET);
        st = AnePeerCall(Dev, ANE_CH_IO, cmd, ANE_MCACHE_SIZE_GET_SIZE);
        if (!NT_SUCCESS(st))
            goto off;
        Dev->McacheSize = AneGet32(cmd + 8u);
        RtlZeroMemory(cmd, sizeof(cmd));
        AnePut16(cmd + 4u, ANE_CMD_MCACHE_DSID_SET);
        AnePut32(cmd + 0x08u, 2u);
        AnePut32(cmd + 0x10u, 3u);
        AnePut32(cmd + 0x14u, 0u);
        AnePut32(cmd + 0x18u, 4u);
        AnePut32(cmd + 0x1cu, prof->PeerSpillDsid);
        st = AnePeerCall(Dev, ANE_CH_IO, cmd, ANE_MCACHE_DSID_SET_SIZE);
        if (!NT_SUCCESS(st))
            goto off;
        Dev->McacheReady = TRUE;
    }
    if (Dev->PeerAfppSize != 0ULL) {
        st = AnePeerAfpp(Dev, TRUE);
        if (!NT_SUCCESS(st))
            goto off;
    }
    st = AnePeerEndpoint(Dev, TRUE);
    if (!NT_SUCCESS(st))
        goto off;

    *Doorbell = prof->EnginePhys + prof->PeerDoorbellOff;
    *DoorbellValue = prof->PeerDoorbellValue;
    if (Info) {
        Info->TxDva = Dev->PeerTxDva;
        Info->RxDva = Dev->PeerRxDva;
        Info->NetworksDva = Dev->PeerAfppDva;
        Info->McacheSize = Dev->McacheSize;
    }
    return STATUS_SUCCESS;

off:
    Dev->PeerOn = FALSE;
    if (Info)
        Info->FwStatus = Dev->LastError;
    if (Dev->GateHeld) {
        (void)AnePeerGate(Dev, 1u);
        Dev->GateHeld = FALSE;
    }
unmap:
    AnePeerUnmapAll(Dev);
    RtlZeroMemory(&Dev->Peer, sizeof(Dev->Peer));
    Dev->PeerErrors++;
    Dev->PeerLastError = (uint32_t)st;
    return st;
}

/*
 * UNSET2, serve the unmaps the firmware asks for right after, UNLOAD_AFPP (as
 * macOS unloads them, after the endpoint), unmap whatever is left and let
 * the gate close again (Linux ane_fw_cold_peer_detach).
 */
static void
AnePeerDetachLocked(_Inout_ ANE_DEVICE_STATE *Dev)
{
    if (!Dev->PeerOn) {
        AnePeerUnmapAll(Dev);
        return;
    }
    BOOLEAN hwOn = Dev->Powered && Dev->Booted && Dev->Stage == ANE_STAGE_READY;
    if (hwOn) {
        NTSTATUS st = AnePeerEndpoint(Dev, FALSE);
        if (NT_SUCCESS(st))
            AnePeerSettleLocked(Dev);
        else {
            Dev->PeerErrors++;
            Dev->PeerLastError = (uint32_t)st;
        }
        if (NT_SUCCESS(st) && Dev->PeerAfppSize != 0ULL) {
            st = AnePeerAfpp(Dev, FALSE);
            if (!NT_SUCCESS(st)) {
                Dev->PeerErrors++;
                Dev->PeerLastError = (uint32_t)st;
            }
        }
    }
    Dev->PeerOn = FALSE;
    AnePeerUnmapAll(Dev);
    if (Dev->GateHeld) {
        if (hwOn)
            (void)AnePeerGate(Dev, 1u);
        Dev->GateHeld = FALSE;
    }
    RtlZeroMemory(&Dev->Peer, sizeof(Dev->Peer));
    Dev->PeerTxDva = Dev->PeerRxDva = Dev->PeerAfppDva = 0ULL;
    Dev->PeerAfppSize = 0ULL;
}

/* --------------------------------------------------------- Firmware Boot & Startup */

static NTSTATUS
AneAllocOrReuseFixed(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint64_t Dva,
                     _In_ uint64_t LogicalSize, _Inout_ ANE_DMA_BUF *Buf)
{
    uint64_t aligned = AneAlignUp64(LogicalSize, ANE_PAGE_SIZE);
    if (Buf->Cpu && Buf->Iova == Dva && Buf->AllocSize == aligned) {
        Buf->Size = LogicalSize;
        RtlZeroMemory(Buf->Cpu, (SIZE_T)Buf->AllocSize);
        __dsb(_ARM64_BARRIER_SY);
        return STATUS_SUCCESS;
    }
    if (Buf->Iova != 0ULL)
        AneDmaFree(Dev, Buf);
    return AneDmaAlloc(Dev, Dva, LogicalSize, TRUE, Buf);
}

static NTSTATUS
AneBootAndStartup(_Inout_ ANE_DEVICE_STATE *Dev)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);

    /* Restore pristine __DATA, zero heap_tail/pool and reset RTKit ep0 state. */
    if (!prof->UseHandoff && Dev->FwText.Cpu && Dev->PristineText)
        RtlCopyMemory(Dev->FwText.Cpu, Dev->PristineText, Dev->PristineTextSize);
    RtlCopyMemory(Dev->FwData.Cpu, Dev->PristineData, Dev->PristineDataSize);
    if (Dev->FwHeapTail.Cpu)
        RtlZeroMemory(Dev->FwHeapTail.Cpu, (SIZE_T)Dev->FwHeapTail.AllocSize);
    RtlZeroMemory(Dev->Pool.Cpu, (SIZE_T)Dev->Pool.AllocSize);
    if (Dev->Ipc.Cpu)
        RtlZeroMemory(Dev->Ipc.Cpu, (SIZE_T)Dev->Ipc.AllocSize);
    if (Dev->Heap.Cpu)
        RtlZeroMemory(Dev->Heap.Cpu, (SIZE_T)Dev->Heap.AllocSize);
    RtlZeroMemory(&Dev->Rtk, sizeof(Dev->Rtk));

    /* Mark any existing SHAREDMALLOC allocations retired so new boot reuses them. */
    for (uint32_t i = 0; i < Dev->SharedCount; ++i)
        Dev->Shared[i].Retired = TRUE;
    __dsb(_ARM64_BARRIER_SY);

    /* Ensure RVBAR (+0x1050000) names __TEXT DVA before releasing ANE CPU (Linux ane_fw_rvbar_ready). */
    uint64_t textDva = Dev->FwText.Iova;
    uint64_t rvbar = AneRd64(Dev->Engine, ANE_RVBAR_OFF);
    if ((rvbar & 1ULL) != 0ULL) {
        if ((rvbar & ~1ULL) != textDva) {
            Dev->FailStep = 49u;
            return STATUS_IO_DEVICE_ERROR;
        }
    } else {
        AneWr64(Dev->Engine, ANE_RVBAR_OFF, textDva);
        rvbar = AneRd64(Dev->Engine, ANE_RVBAR_OFF);
        if (rvbar != textDva && rvbar != (textDva | 1ULL)) {
            Dev->FailStep = 49u;
            return STATUS_IO_DEVICE_ERROR;
        }
    }

    /* Scratch handshake: clear scratch[0..7], set scratch[6]=1, release CPU via wrapper ctrl. */
    for (uint32_t i = 0; i < 8u; ++i)
        AneWr32(Dev->Engine, prof->ScratchOff + i * 4u, 0u);
    AnePumpMailbox(Dev);
    AneWr32(Dev->Engine, prof->ScratchOff + 6u * 4u, 1u);
    AneWr32(Dev->Engine, prof->WrapperCtrlOff, 0u);
    __dsb(_ARM64_BARRIER_SY);
    AneWr32(Dev->Engine, prof->WrapperCtrlOff, 0x10u);

    if (!AnePollScratch(Dev, 7u, ANE_BOOT_READY_TOKEN, 100u, ANE_FW_TIMEOUT_US)) {
        AneDartCaptureErrors(Dev);
        Dev->FailStep = 50u;
        return STATUS_IO_TIMEOUT;
    }

    uint32_t s0 = AneRd32(Dev->Engine, prof->ScratchOff + 0u);
    uint32_t s1 = AneRd32(Dev->Engine, prof->ScratchOff + 4u);
    uint32_t s3 = AneRd32(Dev->Engine, prof->ScratchOff + 12u);
    uint32_t s4 = AneRd32(Dev->Engine, prof->ScratchOff + 16u);
    uint64_t ipcBytes = (uint64_t)s1 + 1ULL;
    uint64_t heapBytes = (uint64_t)s3;
    if (s0 == 0u || s0 >= 0x21u ||
        ipcBytes < ANE_FW_TABLE_SIZE || ipcBytes > (ANE_FW_HEAP_DVA - ANE_FW_IPC_DVA) ||
        heapBytes > (16ULL * 1024ULL * 1024ULL) ||
        AneAlignUp64(heapBytes, ANE_PAGE_SIZE) > (ANE_FW_ALLOC_DVA - ANE_FW_HEAP_DVA) ||
        s4 > 1u) {
        Dev->FailStep = 51u;
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    NTSTATUS st = AneAllocOrReuseFixed(Dev, ANE_FW_IPC_DVA, ipcBytes, &Dev->Ipc);
    if (!NT_SUCCESS(st)) {
        Dev->FailStep = 46u;
        return st;
    }
    if (heapBytes > 0ULL) {
        st = AneAllocOrReuseFixed(Dev, ANE_FW_HEAP_DVA, heapBytes, &Dev->Heap);
        if (!NT_SUCCESS(st)) {
            Dev->FailStep = 47u;
            return st;
        }
    }

    /* Populate init record at pool + 0x180 (Linux ane_h16_scratch_boot). */
    PUCHAR init = Dev->Pool.Cpu + 0x180u;
    RtlZeroMemory(init, 0x174u);
    AnePut64(init + 0x08u, Dev->Ipc.Iova);
    AnePut64(init + 0x10u, ANE_FW_SPAN);
    AnePut64(init + 0x18u, 0xfc80000ULL);
    AnePut64(init + 0x20u, heapBytes ? Dev->Heap.Iova : 0ULL);
    AnePut64(init + 0x28u, heapBytes);
    AnePut64(init + 0x50u, ipcBytes);
    AnePut64(init + 0x58u, Dev->Pool.Iova);
    AnePut64(init + 0x60u, Dev->Pool.Size);
    AnePut32(init + 0x68u, 64u);
    AnePut32(init + 0x12cu, 4u);
    __dsb(_ARM64_BARRIER_SY);

    uint64_t initDva = Dev->Pool.Iova + 0x180u;
    AneWr32(Dev->Engine, prof->ScratchOff + 0u, (uint32_t)initDva);
    AneWr32(Dev->Engine, prof->ScratchOff + 4u, (uint32_t)(initDva >> 32));
    AneWr32(Dev->Engine, prof->ScratchOff + 7u * 4u, ANE_BOOT_HOST_TOKEN);

    if (!AnePollScratch(Dev, 7u, ANE_BOOT_READY_TOKEN, 100u, ANE_FW_TIMEOUT_US)) {
        AneDartCaptureErrors(Dev);
        Dev->FailStep = 52u;
        return STATUS_IO_TIMEOUT;
    }

    uint64_t tableDva = (uint64_t)AneRd32(Dev->Engine, prof->ScratchOff + 0u) |
                        ((uint64_t)AneRd32(Dev->Engine, prof->ScratchOff + 4u) << 32);
    st = AneParseChannelTable(Dev, tableDva);
    if (!NT_SUCCESS(st)) {
        Dev->FailStep = 53u;
        return st;
    }

    AneWr32(Dev->Engine, prof->ScratchOff + 3u * 4u, ANE_BOOT_READY_TOKEN);
    if (!AnePollScratch(Dev, 3u, 0u, 100u, ANE_FW_TIMEOUT_US)) {
        AneDartCaptureErrors(Dev);
        Dev->FailStep = 54u;
        return STATUS_IO_TIMEOUT;
    }

    Dev->Booted = TRUE;
    Dev->Stage = ANE_STAGE_BOOTED;

    /* Startup commands on IO ring: 0x04, 0x00 START, [0x29 SET_SNE_PMU_BASE2 on H17], 0x03 CONFIG_GET, 0x22 RESOURCE_INFO */
    uint8_t cmd[100];

    RtlZeroMemory(cmd, sizeof(cmd));
    AnePut16(cmd + 4u, ANE_CMD_INIT4);
    st = AneSendCommand(Dev, ANE_CH_IO, cmd, 12u, FALSE, ANE_FW_TIMEOUT_US);
    if (!NT_SUCCESS(st) || AneGet32(cmd + 8u) != 0u) {
        Dev->FailStep = 60u;
        return NT_SUCCESS(st) ? STATUS_DEVICE_PROTOCOL_ERROR : st;
    }

    RtlZeroMemory(cmd, sizeof(cmd));
    AnePut16(cmd + 4u, ANE_CMD_START);
    st = AneSendCommand(Dev, ANE_CH_IO, cmd, 12u, FALSE, ANE_FW_TIMEOUT_US);
    if (!NT_SUCCESS(st)) {
        Dev->FailStep = 61u;
        return st;
    }

    if (prof->SendPmuBase) {
        RtlZeroMemory(cmd, sizeof(cmd));
        AnePut16(cmd + 4u, ANE_CMD_SET_PMU_BASE);
        AnePut64(cmd + 8u, prof->PmgrPhys);
        st = AneSendCommand(Dev, ANE_CH_IO, cmd, 16u, FALSE, ANE_FW_TIMEOUT_US);
        if (!NT_SUCCESS(st)) {
            Dev->FailStep = 62u;
            return st;
        }
        Dev->PmuBaseSet = TRUE;
    }

    RtlZeroMemory(cmd, sizeof(cmd));
    AnePut16(cmd + 4u, ANE_CMD_CONFIG_GET);
    st = AneSendCommand(Dev, ANE_CH_IO, cmd, 16u, FALSE, ANE_FW_TIMEOUT_US);
    if (!NT_SUCCESS(st)) {
        Dev->FailStep = 63u;
        return st;
    }
    Dev->ConfigTick = AneGet32(cmd + 8u);

    RtlZeroMemory(cmd, sizeof(cmd));
    AnePut16(cmd + 4u, ANE_CMD_RESOURCE_INFO);
    st = AneSendCommand(Dev, ANE_CH_IO, cmd, 100u, FALSE, ANE_FW_TIMEOUT_US);
    if (!NT_SUCCESS(st)) {
        Dev->FailStep = 64u;
        return st;
    }
    RtlCopyMemory(Dev->ResourceInfo, cmd, 100u);

    /*
     * Configure mcache spill DSID once at cold boot before any user process
     * exists (matches Linux ane_fw_startup() for H17/T8142 ISP MLVNR readiness).
     */
    Dev->McacheReady = FALSE;
    Dev->McacheSize = 0u;
    if (prof->HasH17Telemetry && prof->PeerSpillDsid != 0u) {
        RtlZeroMemory(cmd, sizeof(cmd));
        AnePut16(cmd + 4u, ANE_CMD_MCACHE_SIZE_GET);
        if (NT_SUCCESS(AneSendCommand(Dev, ANE_CH_IO, cmd, ANE_MCACHE_SIZE_GET_SIZE, FALSE,
                                      ANE_FW_TIMEOUT_US))) {
            Dev->McacheSize = AneGet32(cmd + 8u);
            RtlZeroMemory(cmd, sizeof(cmd));
            AnePut16(cmd + 4u, ANE_CMD_MCACHE_DSID_SET);
            AnePut32(cmd + 0x08u, 2u);
            AnePut32(cmd + 0x10u, 3u);
            AnePut32(cmd + 0x14u, 0u);     /* prefetch DSID = 0 */
            AnePut32(cmd + 0x18u, 4u);
            AnePut32(cmd + 0x1cu, prof->PeerSpillDsid);
            if (NT_SUCCESS(AneSendCommand(Dev, ANE_CH_IO, cmd, ANE_MCACHE_DSID_SET_SIZE, FALSE,
                                          ANE_FW_TIMEOUT_US)))
                Dev->McacheReady = TRUE;
        }
    }

    if (prof->HasH17Telemetry) {
        /* Host sleep flags macOS sets once H17 firmware is up */
        AneWr32(Dev->Engine, prof->ScratchOff + 0x38u, 1u);
        AneWr32(Dev->Engine, prof->ScratchOff + 0x40u, 0u);
    }

    Dev->ColdBoots++;
    Dev->BarKnown = FALSE;
    Dev->Stage = ANE_STAGE_READY;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneCleanStop(_Inout_ ANE_DEVICE_STATE *Dev)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    if (!Dev->Powered)
        return STATUS_SUCCESS;

    if (prof->HasH17Telemetry) {
        if (Dev->Booted && Dev->PmuBaseSet) {
            /* Drain any pending SHAREDMALLOC requests first. */
            uint64_t settleEnd = AneNowUs() + 5000ULL;
            while (AneNowUs() < settleEnd) {
                NTSTATUS s = AneServiceSharedMalloc(Dev);
                if (s == STATUS_SUCCESS)
                    settleEnd = AneNowUs() + 2000ULL;
                else
                    AneSleepUs(100u);
            }

            /* H17 telemetry & scratch stop handshake (Linux ane_fw_stop_handshake) */
            (void)AnePoll32(Dev->Engine, ANE_TELEMETRY_OFF, (1u << 4), 0u, 10u, 50000ULL);
            uint32_t tel = AneRd32(Dev->Engine, ANE_TELEMETRY_OFF);
            AneWr32(Dev->Engine, ANE_TELEMETRY_OFF, tel & ~1u);
            AneWr32(Dev->Engine, prof->ScratchOff + 0x38u, 0u);
            (void)AnePoll32(Dev->Engine, prof->ScratchOff + 0x3cu, 1u, 1u, 10u, 50000ULL);
            AneWr32(Dev->Engine, prof->ScratchOff + 0x40u, 1u);
            (void)AnePoll32(Dev->Engine, prof->ScratchOff + 0x44u, 1u, 1u, 10u, 50000ULL);

            uint8_t stopCmd[12] = {0};
            AnePut16(stopCmd + 4u, ANE_CMD_STOP);
            (void)AneSendCommand(Dev, ANE_CH_IO, stopCmd, sizeof(stopCmd), FALSE, ANE_FW_TIMEOUT_US);

            /* POWER_DOWN (0x0b) answered in SCRATCH0 == 0x08042006 (not on the ring). */
            uint32_t off = (uint32_t)AneAlignUp64(Dev->PoolUsed, ANE_FW_SLOT_SIZE);
            if (off + 8u <= ANE_FW_POOL_SIZE) {
                uint8_t downCmd[8] = {0};
                AnePut16(downCmd + 4u, ANE_CMD_POWER_DOWN);
                PUCHAR dst = Dev->Pool.Cpu + off;
                uint64_t cmdDva = Dev->Pool.Iova + off;
                RtlCopyMemory(dst, downCmd, 8u);
                AneWr32(Dev->Engine, prof->ScratchOff + 0u, ANE_BOOT_HOST_TOKEN);
                PUCHAR slot = AneRingSlot(Dev, ANE_CH_IO);
                AnePut64(slot + 8u, 8u);
                AnePut64(slot + 16u, 8u);
                __dsb(_ARM64_BARRIER_SY);
                AnePut64(slot, cmdDva);
                AneRingDoorbell(Dev, ANE_CH_IO);

                uint64_t deadline = AneNowUs() + 1000000ULL;
                while (AneRd32(Dev->Engine, prof->ScratchOff + 0u) != ANE_BOOT_READY_TOKEN) {
                    uint8_t rep[256];
                    uint32_t repLen = 0;
                    (void)AneConsumeT2H(Dev, rep, sizeof(rep), &repLen);
                    (void)AneServiceSharedMalloc(Dev);
                    if (AneNowUs() >= deadline)
                        break;
                    AneSleepUs(100u);
                }
            }
            (void)AnePoll32(Dev->Engine, prof->WrapperStatusOff, 3u, 3u, 1000u, 200000ULL);
            AneWr32(Dev->Engine, prof->ScratchOff + 4u, 0xfeedbabeu);
        }
        AneDartDeactivate(Dev);
        return AnePowerDown(Dev);
    }

    /* T6031 (H15): halt wrapper CPU, drop child PMGR domains, deactivate DARTs, drop ANE_SYS. */
    if (Dev->Booted) {
        uint64_t settleEnd = AneNowUs() + 5000ULL;
        while (AneNowUs() < settleEnd) {
            NTSTATUS s = AneServiceSharedMalloc(Dev);
            if (s == STATUS_SUCCESS)
                settleEnd = AneNowUs() + 2000ULL;
            else
                AneSleepUs(100u);
        }
    }
    AneWr32(Dev->Engine, prof->WrapperCtrlOff, 0u);
    (void)AneRd32(Dev->Engine, prof->WrapperCtrlOff);
    AneSleepUs(100u);

    AnePmgrOff(Dev->Pmgr, prof->PmgrSubOff);
    if (prof->PmgrTdOff != 0u)
        AnePmgrOff(Dev->Pmgr, prof->PmgrTdOff);
    if (prof->PmgrMpmOff != 0u)
        AnePmgrOff(Dev->Pmgr, prof->PmgrMpmOff);
    AnePmgrOff(Dev->Pmgr, prof->PmgrCpuOff);

    AneDartDeactivate(Dev);
    return AnePowerDown(Dev);
}

/* --------------------------------------------------------- Program Lifecycle */

static void
AneFreeProgramResources(_Inout_ ANE_DEVICE_STATE *Dev, _Inout_ ANE_PROGRAM *Prog)
{
    for (uint32_t i = 0; i < ANE_MAX_REGIONS; ++i) {
        AneDmaFree(Dev, &Prog->Regions[i]);
        if (Prog->RegionImage[i])
            ExFreePoolWithTag(Prog->RegionImage[i], ANE_POOL_TAG);
    }
    for (uint32_t i = 0; i < ANE_AUX_COUNT; ++i)
        AneDmaFree(Dev, &Prog->Aux[i]);
    RtlZeroMemory(Prog, sizeof(*Prog));
}

static NTSTATUS
AneUnloadProgramLocked(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint32_t Handle)
{
    if (Handle == 0u || Handle > ANE_MAX_PROGRAMS)
        return STATUS_INVALID_PARAMETER;
    ANE_PROGRAM *p = &Dev->Programs[Handle - 1u];
    if (!p->Active)
        return STATUS_NOT_FOUND;

    if (Dev->Booted && p->OnFirmware) {
        uint8_t termCmd[ANE_TERMINATE_SIZE] = {0};
        AnePut16(termCmd + 4u, ANE_CMD_TERMINATE_PROCESS);
        AnePut32(termCmd + 8u, p->FwProgramId);
        AnePut32(termCmd + 12u, p->FwProcessId);
        (void)AneSendCommand(Dev, ANE_CH_IO, termCmd, sizeof(termCmd), FALSE, ANE_FW_TIMEOUT_US);

        uint8_t unlCmd[ANE_UNLOAD_SIZE] = {0};
        AnePut16(unlCmd + 4u, ANE_CMD_UNLOAD_PROGRAM);
        AnePut32(unlCmd + 8u, p->FwProgramId);
        (void)AneSendCommand(Dev, ANE_CH_IO, unlCmd, sizeof(unlCmd), FALSE, ANE_FW_TIMEOUT_US);
        Dev->BarKnown = FALSE;
    }

    AneFreeProgramResources(Dev, p);
    return STATUS_SUCCESS;
}

/* LOAD_PROGRAM and CREATE_PROCESS: hand the program's mapped sections to the running firmware. */
static NTSTATUS
AneStartProgramLocked(_Inout_ ANE_DEVICE_STATE *Dev, _Inout_ ANE_PROGRAM *Prog,
                      _Out_ uint32_t *FailStep)
{
    uint8_t loadCmd[ANE_LOAD_SIZE];
    RtlCopyMemory(loadCmd, Prog->LoadCmd, sizeof(loadCmd));
    *FailStep = 0u;
    Prog->OnFirmware = FALSE;

    /* Keep LOAD_PROGRAM and CREATE_PROCESS in the command pool for program lifetime. */
    NTSTATUS st = AneSendCommand(Dev, ANE_CH_IO, loadCmd, sizeof(loadCmd), TRUE, ANE_FW_TIMEOUT_US);
    if (!NT_SUCCESS(st)) {
        *FailStep = 110u;
        return st;
    }

    uint32_t fwProgId = AneGet32(loadCmd + ANE_LOAD_ID_OFF);
    if (fwProgId == ANE_LOAD_ID_REQ) {
        *FailStep = 111u;
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    /* CREATE_PROCESS (0x0202, 0x258 bytes) */
    uint8_t createCmd[ANE_CREATE_SIZE];
    RtlZeroMemory(createCmd, sizeof(createCmd));
    AnePut16(createCmd + 4u, ANE_CMD_CREATE_PROCESS);
    AnePut32(createCmd + 8u, fwProgId);

    st = AneSendCommand(Dev, ANE_CH_IO, createCmd, sizeof(createCmd), TRUE, ANE_FW_TIMEOUT_US);
    if (!NT_SUCCESS(st)) {
        uint8_t unlCmd[ANE_UNLOAD_SIZE] = {0};
        AnePut16(unlCmd + 4u, ANE_CMD_UNLOAD_PROGRAM);
        AnePut32(unlCmd + 8u, fwProgId);
        (void)AneSendCommand(Dev, ANE_CH_IO, unlCmd, sizeof(unlCmd), FALSE, ANE_FW_TIMEOUT_US);
        *FailStep = 112u;
        return st;
    }

    Prog->FwProgramId = fwProgId;
    Prog->FwProcessId = AneGet32(createCmd + 12u);
    Prog->OnFirmware = TRUE;
    Dev->BarKnown = FALSE;
    return STATUS_SUCCESS;
}

/*
 * Put the writable regions back to what the first LOAD saw. The read-only ones
 * cannot have changed: the DART refuses the engine's writes. A region without
 * file content that holds an input or an output keeps the client's data.
 */
static void
AneResetProgramRegions(_Inout_ ANE_PROGRAM *Prog)
{
    for (uint32_t i = 0; i < Prog->RegionCount; ++i) {
        ANE_DMA_BUF *buf = &Prog->Regions[i];
        if (!buf->Cpu)
            continue;
        if (Prog->RegionImage[i]) {
            RtlZeroMemory(buf->Cpu, (SIZE_T)buf->AllocSize);
            RtlCopyMemory(buf->Cpu, Prog->RegionImage[i], Prog->RegionImageSize[i]);
            continue;
        }
        for (uint32_t s = 0; s < Prog->SurfaceCount; ++s) {
            if (Prog->Surfaces[s].RegionIndex == i &&
                Prog->Surfaces[s].Direction == ANE_DIR_SCRATCH) {
                RtlZeroMemory(buf->Cpu, (SIZE_T)buf->AllocSize);
                break;
            }
        }
    }
    __dsb(_ARM64_BARRIER_SY);
}

static NTSTATUS
AneLoadProgramLocked(_Inout_ ANE_DEVICE_STATE *Dev,
                     _In_ const ANE_LOAD_PROGRAM_IN *In,
                     _In_ uint32_t TotalInBytes,
                     _Out_ ANE_LOAD_PROGRAM_OUT *Out)
{
    RtlZeroMemory(Out, sizeof(*Out));
    uint64_t t0 = AneNowUs();

    if (Dev->Stage != ANE_STAGE_READY || !Dev->Booted) {
        Out->FailStep = 100u;
        return STATUS_DEVICE_NOT_READY;
    }
    if (In->RegionCount == 0u || In->RegionCount > ANE_MAX_REGIONS ||
        In->SurfaceCount == 0u || In->SurfaceCount > ANE_MAX_SURFACES ||
        In->TextRegionIdx >= In->RegionCount || In->KernelRegionIdx >= In->RegionCount ||
        TotalInBytes < sizeof(ANE_LOAD_PROGRAM_IN) ||
        In->PayloadBytes > TotalInBytes - sizeof(ANE_LOAD_PROGRAM_IN)) {
        Out->FailStep = 101u;
        return STATUS_INVALID_PARAMETER;
    }

    /* Find free program slot */
    uint32_t slotIdx = ANE_MAX_PROGRAMS;
    for (uint32_t i = 0; i < ANE_MAX_PROGRAMS; ++i) {
        if (!Dev->Programs[i].Active) {
            slotIdx = i;
            break;
        }
    }
    if (slotIdx == ANE_MAX_PROGRAMS) {
        Out->FailStep = 102u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    const uint8_t *payload = (const uint8_t *)(In + 1);
    ANE_PROGRAM *prog = &Dev->Programs[slotIdx];
    RtlZeroMemory(prog, sizeof(*prog));

    /* Allocate & map HWX regions */
    for (uint32_t i = 0; i < In->RegionCount; ++i) {
        const ANE_REGION_DESC *r = &In->Regions[i];
        if (r->Size == 0ULL || r->FileSize > r->Size ||
            r->FileOffset > In->PayloadBytes ||
            r->FileSize > In->PayloadBytes - r->FileOffset) {
            AneFreeProgramResources(Dev, prog);
            Out->FailStep = 103u;
            return STATUS_INVALID_PARAMETER;
        }
        NTSTATUS st = AneDmaAlloc(Dev, 0ULL, r->Size, r->Writable != 0u, &prog->Regions[i]);
        if (!NT_SUCCESS(st)) {
            AneFreeProgramResources(Dev, prog);
            Out->FailStep = 104u;
            return st;
        }
        if (r->FileSize > 0ULL) {
            RtlCopyMemory(prog->Regions[i].Cpu, payload + r->FileOffset, (SIZE_T)r->FileSize);
            __dsb(_ARM64_BARRIER_SY);
        }
        if (r->FileSize > 0ULL && r->Writable != 0u) {
            /* The engine can change this region; a replay needs the original. */
            prog->RegionImage[i] = (PUCHAR)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, (SIZE_T)r->FileSize, ANE_POOL_TAG);
            if (!prog->RegionImage[i]) {
                AneFreeProgramResources(Dev, prog);
                Out->FailStep = 104u;
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            RtlCopyMemory(prog->RegionImage[i], payload + r->FileOffset, (SIZE_T)r->FileSize);
            prog->RegionImageSize[i] = (uint32_t)r->FileSize;
        }
    }

    /* Allocate & map 4 auxiliary LOAD sections */
    for (uint32_t i = 0; i < ANE_AUX_COUNT; ++i) {
        if (In->AuxSize[i] < 0x28u || In->AuxSize[i] > 65536u ||
            In->AuxOffset[i] > In->PayloadBytes ||
            In->AuxSize[i] > In->PayloadBytes - In->AuxOffset[i]) {
            AneFreeProgramResources(Dev, prog);
            Out->FailStep = 105u;
            return STATUS_INVALID_PARAMETER;
        }
        NTSTATUS st = AneDmaAlloc(Dev, 0ULL, In->AuxSize[i], FALSE, &prog->Aux[i]);
        if (!NT_SUCCESS(st)) {
            AneFreeProgramResources(Dev, prog);
            Out->FailStep = 106u;
            return st;
        }
        RtlCopyMemory(prog->Aux[i].Cpu, payload + In->AuxOffset[i], In->AuxSize[i]);
        __dsb(_ARM64_BARRIER_SY);
    }

    /* Validate surfaces */
    for (uint32_t i = 0; i < In->SurfaceCount; ++i) {
        if (In->Surfaces[i].RegionIndex >= In->RegionCount) {
            AneFreeProgramResources(Dev, prog);
            Out->FailStep = 107u;
            return STATUS_INVALID_PARAMETER;
        }
        prog->Surfaces[i] = In->Surfaces[i];
    }

    /* Build LOAD_PROGRAM (0x0200, 0x1c0 bytes) following Linux ane_h16_slot_rules[] */
    uint8_t loadCmd[ANE_LOAD_SIZE];
    RtlZeroMemory(loadCmd, sizeof(loadCmd));
    AnePut16(loadCmd + 4u, ANE_CMD_LOAD_PROGRAM);

    typedef struct _SLOT_SPEC {
        uint32_t SlotIdx;
        uint32_t Resource;
        uint32_t Class;
        uint64_t Dva;
        uint64_t Size;
    } SLOT_SPEC;

    uint64_t kernDva = prog->Regions[In->KernelRegionIdx].Iova + In->KernelSecOffset;
    uint64_t kernSize = In->KernelSecSize;
    if (In->HasKernelSeg) {
        uint64_t endAligned = AneAlignUp64(In->KernelSecOffset + In->KernelSecSize, ANE_PAGE_SIZE);
        if (endAligned > prog->Regions[In->KernelRegionIdx].AllocSize)
            endAligned = prog->Regions[In->KernelRegionIdx].AllocSize;
        kernSize = endAligned - In->KernelSecOffset;
    }

    SLOT_SPEC specs[6] = {
        { 0u, ANE_RESOURCE_GENERIC,         4u, prog->Aux[0].Iova, In->AuxSize[0] },
        { 1u, ANE_RESOURCE_KERNEL,          3u, kernDva,           kernSize },
        { 2u, ANE_RESOURCE_TEXT,            4u, prog->Regions[In->TextRegionIdx].Iova + In->TextSecOffset, In->TextSecSize },
        { 3u, ANE_RESOURCE_OPERATION,       4u, prog->Aux[1].Iova, In->AuxSize[1] },
        { 4u, ANE_RESOURCE_PROCEDURE,       4u, prog->Aux[2].Iova, In->AuxSize[2] },
        { 6u, ANE_RESOURCE_TEXT_PROPERTIES, 4u, prog->Aux[3].Iova, In->AuxSize[3] },
    };

    for (uint32_t i = 0; i < RTL_NUMBER_OF(specs); ++i) {
        uint8_t *d = loadCmd + ANE_LOAD_SLOT_OFF + specs[i].SlotIdx * ANE_LOAD_SLOT_STRIDE;
        AnePut32(d + 0x00u, 1u);
        AnePut32(d + 0x04u, specs[i].Resource);
        AnePut32(d + 0x08u, specs[i].Class);
        AnePut32(d + 0x10u, 1u);
        AnePut64(d + 0x18u, specs[i].Dva);
        AnePut64(d + 0x20u, specs[i].Size);
    }
    AnePut32(loadCmd + ANE_LOAD_ID_OFF, ANE_LOAD_ID_REQ);

    RtlCopyMemory(prog->LoadCmd, loadCmd, sizeof(prog->LoadCmd));

    NTSTATUS st = AneStartProgramLocked(Dev, prog, &Out->FailStep);
    if (!NT_SUCCESS(st)) {
        AneFreeProgramResources(Dev, prog);
        if (Out->FailStep != 111u)
            Out->LastError = (uint32_t)st;
        return st;
    }

    prog->Active = TRUE;
    prog->Handle = slotIdx + 1u;
    prog->RegionCount = In->RegionCount;
    prog->SurfaceCount = In->SurfaceCount;
    prog->CustomBarCount = (In->CustomBarCount <= ANE_MAX_CUSTOM_BARS) ? In->CustomBarCount : 0u;
    for (uint32_t i = 0; i < prog->CustomBarCount; ++i)
        prog->CustomBars[i] = In->CustomBars[i];
    Dev->BarKnown = FALSE;

    Out->ProgramHandle = prog->Handle;
    Out->FwProgramId = prog->FwProgramId;
    Out->FwProcessId = prog->FwProcessId;
    Out->SharedAllocCount = Dev->SharedCount;
    Out->LoadElapsedUs = AneNowUs() - t0;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneExecuteLocked(_Inout_ ANE_DEVICE_STATE *Dev,
                 _In_ const ANE_EXECUTE_IN *In,
                 _In_ uint32_t TotalInBytes,
                 _Out_ ANE_EXECUTE_OUT *Out,
                 _In_ uint32_t TotalOutBytes,
                 _Out_ uint32_t *OutWritten)
{
    RtlZeroMemory(Out, sizeof(*Out));
    *OutWritten = sizeof(ANE_EXECUTE_OUT);

    if (Dev->Stage != ANE_STAGE_READY || !Dev->Booted) {
        Out->FailStep = 200u;
        return STATUS_DEVICE_NOT_READY;
    }
    if (In->ProgramHandle == 0u || In->ProgramHandle > ANE_MAX_PROGRAMS ||
        TotalInBytes < sizeof(ANE_EXECUTE_IN) ||
        In->InputBytes > TotalInBytes - sizeof(ANE_EXECUTE_IN)) {
        Out->FailStep = 201u;
        return STATUS_INVALID_PARAMETER;
    }

    ANE_PROGRAM *prog = &Dev->Programs[In->ProgramHandle - 1u];
    if (!prog->Active) {
        Out->FailStep = 202u;
        return STATUS_NOT_FOUND;
    }

    /* Copy input surfaces into DART-mapped DMA buffers and optionally poison outputs. */
    BOOLEAN reuseBuffers = ((In->Flags & 0x80000000u) != 0u);
    const uint8_t *inData = (const uint8_t *)(In + 1);
    uint32_t inOff = 0u;
    uint32_t totalOutNeeded = 0u;
    for (uint32_t i = 0; i < prog->SurfaceCount; ++i) {
        const ANE_SURFACE_DESC *s = &prog->Surfaces[i];
        ANE_DMA_BUF *buf = &prog->Regions[s->RegionIndex];
        if (s->Direction == ANE_DIR_INPUT) {
            if (!reuseBuffers) {
                if (inOff + s->Size > In->InputBytes) {
                    Out->FailStep = 203u;
                    return STATUS_INVALID_BUFFER_SIZE;
                }
                RtlCopyMemory(buf->Cpu, inData + inOff, (SIZE_T)s->Size);
                if (buf->AllocSize > s->Size)
                    RtlZeroMemory(buf->Cpu + s->Size, (SIZE_T)(buf->AllocSize - s->Size));
                inOff += (uint32_t)s->Size;
            }
        } else if (s->Direction == ANE_DIR_OUTPUT) {
            if (In->PoisonOutput)
                RtlFillMemory(buf->Cpu, (SIZE_T)buf->AllocSize, 0xff);
            if (!reuseBuffers)
                totalOutNeeded += (uint32_t)s->Size;
        } else if (s->Direction == ANE_DIR_SCRATCH) {
            /* Scratch stays zeroed/owned by ANE */
        }
    }
    if (!reuseBuffers && TotalOutBytes < sizeof(ANE_EXECUTE_OUT) + totalOutNeeded) {
        Out->FailStep = 204u;
        return STATUS_BUFFER_TOO_SMALL;
    }
    __dsb(_ARM64_BARRIER_SY);

    uint64_t t0 = AneNowUs();

    /*
     * Step 1: POWER_GATE(0) on DATA_CHAIN_H2T to open the engine gate. With
     * the ISP peer attached the gate is already held open (AnePeerAttachLocked)
     * and stays so until the peer detaches.
     */
    uint8_t gateCmd[ANE_GATE_SIZE] = {0};
    AnePut16(gateCmd + 4u, ANE_CMD_POWER_GATE);
    AnePut32(gateCmd + 8u, 0u);
    NTSTATUS st = STATUS_SUCCESS;
    if (!Dev->GateHeld)
        st = AneSendCommand(Dev, ANE_CH_DATA_CHAIN_H2T, gateCmd, sizeof(gateCmd),
                            FALSE, ANE_FW_TIMEOUT_US);
    if (!NT_SUCCESS(st)) {
        Out->FailStep = 210u;
        Out->LastError = Dev->LastError ? Dev->LastError : (uint32_t)st;
        Dev->FailStep = Out->FailStep;
        Dev->LastError = Out->LastError;
        Dev->ExecErrors++;
        return STATUS_SUCCESS; /* Return structured failure diagnostics in Out */
    }

    /* Step 2: Build EXECUTE (0x020c, 0xca8 + barCount*24 bytes) on DATA_CHAIN_H2T. */
    uint32_t barCount = (AneProf(Dev)->ChipFamily < 17u && prog->CustomBarCount <= ANE_MAX_CUSTOM_BARS)
                            ? prog->CustomBarCount
                            : 0u;
    uint32_t execSize = ANE_EXECUTE_BASE_SIZE + barCount * ANE_CUSTOM_BAR_STRIDE;
    uint8_t *execCmd = (uint8_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, execSize, ANE_POOL_TAG);
    if (!execCmd) {
        Out->FailStep = 211u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(execCmd, execSize);

    uint64_t uuid = ++Dev->NextUuid;
    uint32_t flags = In->Flags & ANE_EXECUTE_FLAG_QUEUED;
    if (!Dev->BarKnown || Dev->BarProgram != prog->FwProgramId ||
        Dev->BarProcess != prog->FwProcessId) {
        flags |= ANE_EXECUTE_FLAG_QUEUED;
    }
    Dev->BarKnown = TRUE;
    Dev->BarProgram = prog->FwProgramId;
    Dev->BarProcess = prog->FwProcessId;

    AnePut16(execCmd + 4u, ANE_CMD_EXECUTE);
    AnePut32(execCmd + 8u, prog->FwProgramId);
    AnePut32(execCmd + 12u, prog->FwProcessId);
    AnePut32(execCmd + 16u, In->ProcedureId);
    AnePut32(execCmd + 24u, 5u);
    AnePut64(execCmd + 32u, uuid);
    AnePut32(execCmd + 40u, prog->SurfaceCount);
    AnePut32(execCmd + ANE_EXECUTE_FLAGS_OFF, flags);

    for (uint32_t i = 0; i < prog->SurfaceCount; ++i) {
        const ANE_SURFACE_DESC *s = &prog->Surfaces[i];
        ANE_DMA_BUF *buf = &prog->Regions[s->RegionIndex];
        uint8_t *d = execCmd + ANE_EXECUTE_BUF_OFF + i * ANE_EXECUTE_BUF_STRIDE;
        uint64_t wireSize = (s->WireSize != 0ULL) ? s->WireSize : buf->AllocSize;
        AnePut32(d + 0x00u, 1u);
        AnePut32(d + 0x04u, s->BufferIndex);
        AnePut32(d + 0x08u, s->WireClass);
        AnePut32(d + 0x10u, 3u);
        AnePut64(d + 0x18u, buf->Iova);
        AnePut64(d + 0x20u, wireSize);
    }
    AnePut32(execCmd + 0xca0u, barCount);
    for (uint32_t i = 0; i < barCount; ++i) {
        const ANE_CUSTOM_BAR *b = &prog->CustomBars[i];
        uint8_t *d = execCmd + ANE_EXECUTE_BASE_SIZE + i * ANE_CUSTOM_BAR_STRIDE;
        AnePut32(d + 0x00u, b->Configuration);
        AnePut32(d + 0x04u, b->ValueType);
        AnePut32(d + 0x08u, b->Bar);
        d[0x0cu] = b->BitOffset;
        d[0x0du] = b->BitWidth;
        AnePut16(d + 0x0eu, b->Flags);
        AnePut64(d + 0x10u, b->Value);
    }

    /* Keep EXECUTE in pool until EVENT_REPORT completes, then release pool space. */
    uint32_t savedPoolUsed = Dev->PoolUsed;
    st = AneSendCommand(Dev, ANE_CH_DATA_CHAIN_H2T, execCmd, execSize,
                        TRUE, ANE_FW_TIMEOUT_US);
    ExFreePoolWithTag(execCmd, ANE_POOL_TAG);
    if (!NT_SUCCESS(st)) {
        Dev->PoolUsed = savedPoolUsed;
        Out->FailStep = 212u;
        Out->LastError = Dev->LastError ? Dev->LastError : (uint32_t)st;
        Dev->FailStep = Out->FailStep;
        Dev->LastError = Out->LastError;
        Dev->ExecErrors++;
        return STATUS_SUCCESS;
    }

    /* Step 3: Pump IO_T2H (and SHAREDMALLOC) until terminal EVENT_REPORT (0x0300) arrives. */
    uint64_t deadline = AneNowUs() + ANE_FW_TIMEOUT_US;
    BOOLEAN done = FALSE;
    uint32_t eventState = 0u;
    uint64_t hwTs = 0ULL;

    while (!done) {
        uint8_t report[256];
        uint32_t repLen = 0;
        NTSTATUS cst = AneConsumeT2H(Dev, report, sizeof(report), &repLen);
        if (cst == STATUS_SUCCESS) {
            if (repLen == ANE_EVENT_REPORT_SIZE &&
                AneGet16(report + 4u) == ANE_CMD_EVENT_REPORT &&
                AneGet16(report + 6u) == 0u &&
                report[0x30u] == 0u &&
                AneGet64(report + 8u) == uuid) {
                uint32_t state = AneGet32(report + 0x1cu);
                hwTs = AneGet64(report + 0x28u);
                if (state == 1u || state == 2u) { /* SUCCESS or FAILURE */
                    eventState = state;
                    done = TRUE;
                }
            }
            continue;
        }
        if (cst != STATUS_PENDING) {
            Dev->PoolUsed = savedPoolUsed;
            Out->FailStep = 213u;
            Out->LastError = (uint32_t)cst;
            Dev->FailStep = Out->FailStep;
            Dev->LastError = Out->LastError;
            Dev->ExecErrors++;
            return STATUS_SUCCESS;
        }
        NTSTATUS sst = AneServiceSharedMalloc(Dev);
        if (!NT_SUCCESS(sst) && sst != STATUS_PENDING) {
            Dev->PoolUsed = savedPoolUsed;
            Out->FailStep = 214u;
            Out->LastError = (uint32_t)sst;
            Dev->FailStep = Out->FailStep;
            Dev->LastError = Out->LastError;
            Dev->ExecErrors++;
            return STATUS_SUCCESS;
        }
        AneDrainTerminal(Dev);
        if (AneNowUs() >= deadline) {
            AneDartCaptureErrors(Dev);
            Dev->PoolUsed = savedPoolUsed;
            Out->FailStep = 215u;
            Out->LastError = (uint32_t)STATUS_IO_TIMEOUT;
            Dev->FailStep = Out->FailStep;
            Dev->LastError = Out->LastError;
            Dev->ExecErrors++;
            return STATUS_SUCCESS;
        }
        AneSleepUs(20u);
    }

    Dev->PoolUsed = savedPoolUsed;
    uint64_t hostUs = AneNowUs() - t0;

    /* Step 4: POWER_GATE(1) on DATA_CHAIN_H2T to re-enable idle power gating. */
    if (!Dev->GateHeld) {
        RtlZeroMemory(gateCmd, sizeof(gateCmd));
        AnePut16(gateCmd + 4u, ANE_CMD_POWER_GATE);
        AnePut32(gateCmd + 8u, 1u);
        (void)AneSendCommand(Dev, ANE_CH_DATA_CHAIN_H2T, gateCmd, sizeof(gateCmd),
                             FALSE, ANE_FW_TIMEOUT_US);
    }

    AneDartCaptureErrors(Dev);
    __dsb(_ARM64_BARRIER_SY);

    /* Copy output surfaces back to caller (skipped in internal reuse-buffer bursts). */
    uint8_t *outData = (uint8_t *)(Out + 1);
    uint32_t outOff = 0u;
    if (!reuseBuffers) {
        for (uint32_t i = 0; i < prog->SurfaceCount; ++i) {
            const ANE_SURFACE_DESC *s = &prog->Surfaces[i];
            if (s->Direction == ANE_DIR_OUTPUT) {
                ANE_DMA_BUF *buf = &prog->Regions[s->RegionIndex];
                RtlCopyMemory(outData + outOff, buf->Cpu, (SIZE_T)s->Size);
                outOff += (uint32_t)s->Size;
            }
        }
    }

    Out->EventState = eventState;
    Out->OutputBytes = outOff;
    Out->HwTimestamp = hwTs;
    Out->HostElapsedUs = hostUs;
    for (uint32_t d = 0; d < ANE_DART_COUNT; ++d)
        Out->DartErr[d] = Dev->DartErr[d];
    *OutWritten = sizeof(ANE_EXECUTE_OUT) + outOff;

    if (eventState == 1u) {
        Dev->ExecCount++;
        return STATUS_SUCCESS;
    } else {
        Dev->ExecErrors++;
        Out->FailStep = 216u;
        Out->LastError = 0xE0040000u | eventState;
        Dev->FailStep = Out->FailStep;
        Dev->LastError = Out->LastError;
        return STATUS_SUCCESS;
    }
}

/* --------------------------------------------------------- Hardware Init & Cleanup */

static NTSTATUS
AneDiscoverAdt(_Inout_ ANE_DEVICE_STATE *Dev)
{
    if ((!Dev->ProfilePinned && AneQueryJ804MediaCap()) || AneProf(Dev)->UseHandoff) {
        PHYSICAL_ADDRESS hpa;
        hpa.QuadPart = (LONGLONG)ANE_T8152_HANDOFF_PA;
        PVOID hva = MmMapIoSpace(hpa, ANE_T8152_HANDOFF_SIZE, MmCached);
        if (!hva) {
            Dev->FailStep = 9u;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        ANE_J804_HANDOFF ho;
        RtlCopyMemory(&ho, hva, sizeof(ho));
        MmUnmapIoSpace(hva, ANE_T8152_HANDOFF_SIZE);
        if (ho.Magic == ANE_T8152_HANDOFF_MAGIC && ho.Version == 1u &&
            ho.TextPhys != 0ULL && ho.TextSize != 0u &&
            ho.DataPhys != 0ULL && ho.DataSize != 0u) {
            Dev->Profile = &g_ProfileT8152;
            Dev->ProfilePinned = TRUE;
            RtlZeroMemory(&Dev->Adt, sizeof(Dev->Adt));
            Dev->Adt.Valid = 1u;
            Dev->Adt.AdtPhys = ANE_T8152_HANDOFF_PA;
            Dev->Adt.AneFound = 1u;
            Dev->Adt.AneType = ho.AneType ? ho.AneType : 0x310u;
            Dev->Adt.AneText.Phys = ho.TextPhys;
            Dev->Adt.AneText.Remap = ho.TextIova;
            Dev->Adt.AneText.Iova = ho.TextIova;
            Dev->Adt.AneText.Size = ho.TextSize;
            Dev->Adt.AneData.Phys = ho.DataPhys;
            Dev->Adt.AneData.Remap = ho.DataIova;
            Dev->Adt.AneData.Iova = ho.DataIova;
            Dev->Adt.AneData.Size = ho.DataSize;
            uint32_t nd = (ho.DapfCount <= APPLE_ADT_MAX_DAPF_RANGES) ? ho.DapfCount : APPLE_ADT_MAX_DAPF_RANGES;
            Dev->Adt.AneDapfCount = nd;
            for (uint32_t i = 0; i < nd; ++i) {
                Dev->Adt.AneDapf[i].Start = ho.Dapf[i].Start;
                Dev->Adt.AneDapf[i].End = ho.Dapf[i].End;
            }
            return STATUS_SUCCESS;
        }
        if (AneProf(Dev)->UseHandoff) {
            Dev->FailStep = 10u;
            return STATUS_NOT_FOUND;
        }
    }

    uint32_t mapBytes = AppleAdtMapBytesForChip(AneProf(Dev)->SocId);
    uint64_t adtPa;
    PHYSICAL_ADDRESS pa;
#if defined(_M_ARM64)
    adtPa = AppleAdtAuraEl2PaFromMmfr0((uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 7, 0)));
#else
    adtPa = APPLE_ADT_AURA_EL2_PA_42BIT;
#endif
    pa.QuadPart = (LONGLONG)adtPa;
    PVOID va = MmMapIoSpaceEx(pa, mapBytes, PAGE_READONLY);
    if (!va) {
        Dev->FailStep = 9u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    uint32_t detectedChip = AppleAdtDetectChipId((const uint8_t *)va, mapBytes);
    int ok = AppleAdtParseBuffer((const uint8_t *)va, mapBytes,
                                 adtPa, &Dev->Adt);
    MmUnmapIoSpace(va, mapBytes);
    if (ok && Dev->Adt.AneFound) {
        if (!Dev->ProfilePinned) {
            if (Dev->Adt.AneType == 0xc0u)
                Dev->Profile = &g_ProfileT6030;
            else if (Dev->Adt.AneType == 0xe0u)
                Dev->Profile = (detectedChip == 0x6034u) ? &g_ProfileT6034 : &g_ProfileT6031;
        } else if (Dev->Profile == &g_ProfileT6031 && detectedChip == 0x6034u) {
            Dev->Profile = &g_ProfileT6034;
        }
        return STATUS_SUCCESS;
    }
    Dev->FailStep = 10u;
    return STATUS_NOT_FOUND;
}

static NTSTATUS
AneSnapshotPreloadedFw(_Inout_ ANE_DEVICE_STATE *Dev)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    uint64_t textPa = Dev->Adt.AneText.Phys;
    uint32_t textSz = Dev->Adt.AneText.Size;
    uint64_t dataPa = Dev->Adt.AneData.Phys;
    uint32_t dataSz = Dev->Adt.AneData.Size;

    if (textPa == 0ULL || textSz == 0u || textSz > (4u * 1024u * 1024u) ||
        dataPa == 0ULL || dataSz == 0u || dataSz > (8u * 1024u * 1024u)) {
        Dev->FailStep = 11u;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    PHYSICAL_ADDRESS pa;
    if (!prof->UseHandoff) {
        Dev->PristineText = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, textSz, ANE_POOL_TAG);
        if (!Dev->PristineText) {
            Dev->FailStep = 12u;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        pa.QuadPart = (LONGLONG)textPa;
        PVOID tva = MmMapIoSpace(pa, textSz, MmCached);
        if (!tva) {
            Dev->FailStep = 13u;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory(Dev->PristineText, tva, textSz);
        MmUnmapIoSpace(tva, textSz);
    }
    Dev->PristineTextSize = textSz;

    Dev->PristineData = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, dataSz, ANE_POOL_TAG);
    if (!Dev->PristineData) {
        Dev->FailStep = 12u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pa.QuadPart = (LONGLONG)dataPa;
    PVOID dva = MmMapIoSpace(pa, dataSz, MmCached);
    if (!dva) {
        Dev->FailStep = 14u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlCopyMemory(Dev->PristineData, dva, dataSz);
    MmUnmapIoSpace(dva, dataSz);
    Dev->PristineDataSize = dataSz;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneInitDartAndMappings(_Inout_ ANE_DEVICE_STATE *Dev)
{
    uint32_t p1 = AneRd32(Dev->Dart[0], ANE_DART_PARAMS1);
    uint32_t p3 = AneRd32(Dev->Dart[0], ANE_DART_PARAMS3);
    uint32_t pageShift = (p1 >> 24) & 0xfu;
    uint32_t paWidth = (p3 >> 24) & 0x3fu;
    if (pageShift != ANE_PAGE_SHIFT || paWidth < 36u || paWidth > 42u) {
        Dev->FailStep = 34u;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Dev->DartPaLimit = 1ULL << paWidth;

    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = ANE_PAGE_SIZE;

    PVOID rootMem = MmAllocateContiguousMemorySpecifyCache(
        ANE_PAGE_SIZE, low, high, boundary, MmNonCached);
    if (!rootMem) {
        Dev->FailStep = 35u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(rootMem, ANE_PAGE_SIZE);
    Dev->DartRoot = (volatile uint64_t *)rootMem;
    Dev->DartRootPhys = (uint64_t)MmGetPhysicalAddress(rootMem).QuadPart;
    AneIovaInit(Dev);

    /* Allocate private copies of __TEXT (RO) and __DATA (RW) at their ADT remap DVAs. */
    uint64_t textIova = Dev->Adt.AneText.Remap ? Dev->Adt.AneText.Remap : Dev->Adt.AneText.Iova;
    uint64_t dataIova = Dev->Adt.AneData.Remap ? Dev->Adt.AneData.Remap : Dev->Adt.AneData.Iova;
    if (textIova == 0ULL || dataIova == 0ULL) {
        Dev->FailStep = 35u;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    NTSTATUS st;
    if (prof->UseHandoff) {
        /* __TEXT is denied from Stage-2 on T8152; map iBoot's physical __TEXT directly RO in DART. */
        uint64_t textAligned = AneAlignUp64(Dev->PristineTextSize, ANE_PAGE_SIZE);
        RtlZeroMemory(&Dev->FwText, sizeof(Dev->FwText));
        st = AneDartMapRange(Dev, textIova, Dev->Adt.AneText.Phys, textAligned,
                             ANE_DART2_PTE_NO_CACHE | ANE_DART2_PTE_NO_WRITE);
        if (!NT_SUCCESS(st)) { Dev->FailStep = 36u; return st; }
        Dev->FwText.Iova = textIova;
        Dev->FwText.Size = Dev->PristineTextSize;
        Dev->FwText.AllocSize = textAligned;
        Dev->FwText.FixedIova = TRUE;
    } else {
        st = AneDmaAlloc(Dev, textIova, Dev->PristineTextSize, FALSE, &Dev->FwText);
        if (!NT_SUCCESS(st)) { Dev->FailStep = 36u; return st; }
    }
    st = AneDmaAlloc(Dev, dataIova, Dev->PristineDataSize, TRUE, &Dev->FwData);
    if (!NT_SUCCESS(st)) { Dev->FailStep = 37u; return st; }

    /* Map heap tail between end of __DATA and textIova + ANE_FW_SPAN (0x380000). */
    uint64_t tailStart = dataIova + Dev->PristineDataSize;
    uint64_t tailEnd = textIova + ANE_FW_SPAN;
    if (tailStart < tailEnd && tailEnd <= ANE_FW_POOL_DVA) {
        st = AneDmaAlloc(Dev, tailStart, tailEnd - tailStart, TRUE, &Dev->FwHeapTail);
        if (!NT_SUCCESS(st)) { Dev->FailStep = 38u; return st; }
    }

    /* Map 4 DAPF 1:1 MMIO pages (non-cached). */
    for (uint32_t i = 0; i < Dev->DapfCount; ++i) {
        uint64_t page = Dev->DapfRanges[i][0] & ~((uint64_t)ANE_PAGE_SIZE - 1ULL);
        BOOLEAN dup = FALSE;
        for (uint32_t j = 0; j < i; ++j) {
            if ((Dev->DapfRanges[j][0] & ~((uint64_t)ANE_PAGE_SIZE - 1ULL)) == page) {
                dup = TRUE;
                break;
            }
        }
        if (dup)
            continue;
        st = AneDartMapRange(Dev, page, page, ANE_PAGE_SIZE, ANE_DART2_PTE_NO_CACHE);
        if (!NT_SUCCESS(st)) { Dev->FailStep = 39u; return st; }
    }

    /* Fixed command pool (IPC and Heap are sized dynamically from SCRATCH during boot). */
    st = AneDmaAlloc(Dev, ANE_FW_POOL_DVA, ANE_FW_POOL_SIZE, TRUE, &Dev->Pool);
    if (!NT_SUCCESS(st)) { Dev->FailStep = 45u; return st; }

    /* Attach SID 0 across all 3 DARTs and program DAPF. */
    st = AneDartAttachSid0(Dev);
    if (!NT_SUCCESS(st))
        return st;
    st = AneProgramDapf(Dev);
    if (!NT_SUCCESS(st))
        return st;

    Dev->Stage = ANE_STAGE_DART;
    return STATUS_SUCCESS;
}

/*
 * Stop the engine if it has power, then boot it again on the mappings it already
 * has and give it back every loaded program. The engine may have lost all its
 * registers since it was stopped (hibernation): power, DART, DAPF, RVBAR and the
 * firmware's data are written as at the first start. Handles stay valid, the
 * firmware's program and process IDs behind them change.
 */
static NTSTATUS
AneRestartLocked(_Inout_ ANE_DEVICE_STATE *Dev)
{
    uint32_t failStep = 0u;
    NTSTATUS st = STATUS_SUCCESS;

    if (Dev->Powered) {
        st = AneCleanStop(Dev);
        if (!NT_SUCCESS(st))
            goto fail;
        AneSleepUs(5000u);
    }

    for (uint32_t i = 0; i < ANE_MAX_PROGRAMS; ++i)
        Dev->Programs[i].OnFirmware = FALSE;
    Dev->SharedReady = 0u;
    (void)InterlockedExchange(&Dev->LatchedIrqPending, 0);

    st = AnePowerUp(Dev);
    if (NT_SUCCESS(st))
        st = AneDartAttachSid0(Dev);
    if (NT_SUCCESS(st))
        st = AneProgramDapf(Dev);
    if (NT_SUCCESS(st))
        st = AneBootAndStartup(Dev);
    if (!NT_SUCCESS(st))
        goto fail;

    for (uint32_t i = 0; i < ANE_MAX_PROGRAMS; ++i) {
        ANE_PROGRAM *prog = &Dev->Programs[i];
        if (!prog->Active)
            continue;
        AneResetProgramRegions(prog);
        st = AneStartProgramLocked(Dev, prog, &failStep);
        if (!NT_SUCCESS(st)) {
            /* It loaded before, so the firmware is not in the state we think it is. */
            Dev->FailStep = failStep;
            goto fail;
        }
    }
    return STATUS_SUCCESS;

fail:
    Dev->LastError = (uint32_t)st;
    Dev->Stage = ANE_STAGE_ERROR;
    return st;
}

static NTSTATUS
AneInitHardwareStaged(_Inout_ ANE_DEVICE_STATE *Dev, _In_ uint32_t TargetStage)
{
    if (TargetStage == 0u || TargetStage > ANE_STAGE_READY)
        TargetStage = ANE_STAGE_READY;

    if (Dev->Suspended)
        return STATUS_DEVICE_NOT_READY;
    if (Dev->Stage == ANE_STAGE_READY)
        return STATUS_SUCCESS;

    NTSTATUS st = STATUS_SUCCESS;
    Dev->FailStep = 0u;
    Dev->LastError = 0u;

    /* The mappings of an earlier start are still there: boot on them, do not make them again. */
    if (Dev->Stage == ANE_STAGE_ERROR && Dev->Pool.Cpu)
        return AneRestartLocked(Dev);

    /* Stage 1: ADT discovery at Aura's fixed ADT_EL2_42_BIT IPA (0x5300000000). */
    if (Dev->Stage < ANE_STAGE_ADT || Dev->Stage == ANE_STAGE_ERROR) {
        if (!Dev->Adt.Valid) {
            st = AneDiscoverAdt(Dev);
            if (!NT_SUCCESS(st)) {
                Dev->LastError = (uint32_t)st;
                Dev->Stage = ANE_STAGE_ERROR;
                return st;
            }
            const ANE_SOC_PROFILE *prof = AneProf(Dev);
            if (Dev->Adt.AneDapfCount == prof->DefaultDapfCount &&
                Dev->Adt.AneDapfCount <= APPLE_ADT_MAX_DAPF_RANGES) {
                Dev->DapfCount = Dev->Adt.AneDapfCount;
                for (uint32_t i = 0; i < Dev->DapfCount; ++i) {
                    Dev->DapfRanges[i][0] = Dev->Adt.AneDapf[i].Start;
                    Dev->DapfRanges[i][1] = Dev->Adt.AneDapf[i].End;
                }
            } else {
                Dev->DapfCount = prof->DefaultDapfCount;
                for (uint32_t i = 0; i < Dev->DapfCount; ++i) {
                    Dev->DapfRanges[i][0] = prof->DefaultDapf[i][0];
                    Dev->DapfRanges[i][1] = prof->DefaultDapf[i][1];
                }
            }
        }
        Dev->Stage = ANE_STAGE_ADT;
    }
    if (TargetStage <= ANE_STAGE_ADT)
        return STATUS_SUCCESS;

    /* Stage 2: Snapshot preloaded firmware, map MMIO apertures, power on. */
    if (Dev->Stage < ANE_STAGE_POWERED) {
        const ANE_SOC_PROFILE *prof = AneProf(Dev);
        if ((!prof->UseHandoff && !Dev->PristineText) || !Dev->PristineData) {
            st = AneSnapshotPreloadedFw(Dev);
            if (!NT_SUCCESS(st)) {
                Dev->LastError = (uint32_t)st;
                Dev->Stage = ANE_STAGE_ERROR;
                return st;
            }
        }

        PHYSICAL_ADDRESS pa;
        if (!Dev->Pmgr) {
            pa.QuadPart = (LONGLONG)prof->PmgrPhys;
            Dev->Pmgr = (PUCHAR)MmMapIoSpace(pa, prof->PmgrMapSize, MmNonCached);
        }
        if (prof->UsePmgr2Psd) {
            if (!Dev->Psd) {
                pa.QuadPart = (LONGLONG)ANE_T8152_PSD_BASE_PHYS;
                Dev->Psd = (PUCHAR)MmMapIoSpace(pa, 0x4000u, MmNonCached);
            }
            if (!Dev->PmgrSub) {
                pa.QuadPart = (LONGLONG)ANE_T8152_PMGR_SUB_PHYS;
                Dev->PmgrSub = (PUCHAR)MmMapIoSpace(pa, 0x4000u, MmNonCached);
            }
        }
        if (prof->UsePostOfficeMbox && !Dev->PostMbox) {
            pa.QuadPart = (LONGLONG)ANE_T8152_MBOX_ALIAS_PA;
            Dev->PostMbox = (PUCHAR)MmMapIoSpace(pa, ANE_T8152_MBOX_ALIAS_SIZE, MmNonCached);
        }
        if (prof->HasPwgate && !Dev->PwgatePage) {
            pa.QuadPart = (LONGLONG)(prof->PwgatePhys & ~0xfffULL);
            Dev->PwgatePage = (PUCHAR)MmMapIoSpace(pa, ANE_PWGATE_MAP_SIZE, MmNonCached);
            if (Dev->PwgatePage)
                Dev->Pwgate = Dev->PwgatePage + prof->PwgatePageOff;
        }
        if (!Dev->Engine) {
            pa.QuadPart = (LONGLONG)prof->EnginePhys;
            Dev->Engine = (PUCHAR)MmMapIoSpace(pa, prof->EngineMapSize, MmNonCached);
            if (Dev->Engine) {
                for (uint32_t d = 0; d < prof->DartCount; ++d)
                    Dev->Dart[d] = Dev->Engine + prof->DartOff[d];
            }
        }

        BOOLEAN dartsOk = TRUE;
        for (uint32_t d = 0; d < prof->DartCount; ++d) {
            if (!Dev->Dart[d])
                dartsOk = FALSE;
        }
        if (!Dev->Pmgr || (prof->UsePmgr2Psd && (!Dev->Psd || !Dev->PmgrSub)) ||
            (prof->UsePostOfficeMbox && !Dev->PostMbox) ||
            (prof->HasPwgate && !Dev->Pwgate) || !Dev->Engine || !dartsOk) {
            Dev->FailStep = 15u;
            Dev->LastError = (uint32_t)STATUS_INSUFFICIENT_RESOURCES;
            Dev->Stage = ANE_STAGE_ERROR;
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        if (!Dev->Powered) {
            st = AnePowerUp(Dev);
            if (!NT_SUCCESS(st)) {
                Dev->LastError = (uint32_t)st;
                Dev->Stage = ANE_STAGE_ERROR;
                return st;
            }
        }
        Dev->Stage = ANE_STAGE_POWERED;
    }
    if (TargetStage <= ANE_STAGE_POWERED)
        return STATUS_SUCCESS;

    /* Stage 3: Triple DART SID 0 + firmware DMA surfaces + 4 DAPF records. */
    if (Dev->Stage < ANE_STAGE_DART) {
        st = AneInitDartAndMappings(Dev);
        if (!NT_SUCCESS(st)) {
            Dev->LastError = (uint32_t)st;
            Dev->Stage = ANE_STAGE_ERROR;
            return st;
        }
        Dev->Stage = ANE_STAGE_DART;
    }
    if (TargetStage <= ANE_STAGE_DART)
        return STATUS_SUCCESS;

    /* Stage 5: RVBAR + scratch handshake + 8-channel transport + startup commands. */
    if (Dev->Stage < ANE_STAGE_READY) {
        st = AneBootAndStartup(Dev);
        if (!NT_SUCCESS(st)) {
            Dev->LastError = (uint32_t)st;
            Dev->Stage = ANE_STAGE_ERROR;
            return st;
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS
AnePowerCycleLocked(_Inout_ ANE_DEVICE_STATE *Dev)
{
    if (Dev->Suspended || !Dev->Pool.Cpu)
        return STATUS_DEVICE_NOT_READY;

    /*
     * The ISP's firmware rings this engine's doorbell while its endpoint is
     * set: a write to the powered-down block hangs the fabric. The peer has
     * to detach first.
     */
    if (Dev->PeerOn)
        return STATUS_DEVICE_BUSY;

    /* Unload any active programs first */
    for (uint32_t i = 0; i < ANE_MAX_PROGRAMS; ++i) {
        if (Dev->Programs[i].Active)
            (void)AneUnloadProgramLocked(Dev, i + 1u);
    }
    return AneRestartLocked(Dev);
}

static void
AneCleanupHardware(_Inout_ ANE_DEVICE_STATE *Dev)
{
    AnePeerDetachLocked(Dev);
    for (uint32_t i = 0; i < ANE_MAX_PROGRAMS; ++i) {
        if (Dev->Programs[i].Active)
            (void)AneUnloadProgramLocked(Dev, i + 1u);
    }
    (void)AneCleanStop(Dev);

    for (uint32_t i = 0; i < Dev->SharedCount; ++i)
        AneDmaFree(Dev, &Dev->Shared[i].Buf);
    Dev->SharedCount = 0u;
    Dev->SharedBytes = 0ULL;

    AneDmaFree(Dev, &Dev->Heap);
    AneDmaFree(Dev, &Dev->Ipc);
    AneDmaFree(Dev, &Dev->Pool);
    AneDmaFree(Dev, &Dev->FwHeapTail);
    AneDmaFree(Dev, &Dev->FwData);
    AneDmaFree(Dev, &Dev->FwText);

    ANE_PT_NODE *n = Dev->PtNodes;
    while (n) {
        ANE_PT_NODE *next = n->Next;
        if (n->Table)
            MmFreeContiguousMemorySpecifyCache((PVOID)(ULONG_PTR)n->Table, ANE_PAGE_SIZE, MmNonCached);
        ExFreePoolWithTag(n, ANE_POOL_TAG);
        n = next;
    }
    Dev->PtNodes = NULL;
    if (Dev->DartRoot) {
        MmFreeContiguousMemorySpecifyCache((PVOID)(ULONG_PTR)Dev->DartRoot, ANE_PAGE_SIZE, MmNonCached);
        Dev->DartRoot = NULL;
    }
    if (Dev->PristineText) { ExFreePoolWithTag(Dev->PristineText, ANE_POOL_TAG); Dev->PristineText = NULL; }
    if (Dev->PristineData) { ExFreePoolWithTag(Dev->PristineData, ANE_POOL_TAG); Dev->PristineData = NULL; }

    for (uint32_t d = 0; d < ANE_DART_MAX_COUNT; ++d)
        Dev->Dart[d] = NULL;
    if (Dev->Engine) { MmUnmapIoSpace(Dev->Engine, AneProf(Dev)->EngineMapSize); Dev->Engine = NULL; }
    if (Dev->PostMbox) { MmUnmapIoSpace(Dev->PostMbox, ANE_T8152_MBOX_ALIAS_SIZE); Dev->PostMbox = NULL; }
    if (Dev->PmgrSub) { MmUnmapIoSpace(Dev->PmgrSub, 0x4000u); Dev->PmgrSub = NULL; }
    if (Dev->Psd) { MmUnmapIoSpace(Dev->Psd, 0x4000u); Dev->Psd = NULL; }
    if (Dev->PwgatePage) { MmUnmapIoSpace(Dev->PwgatePage, ANE_PWGATE_MAP_SIZE); Dev->PwgatePage = NULL; Dev->Pwgate = NULL; }
    if (Dev->Pmgr) { MmUnmapIoSpace(Dev->Pmgr, AneProf(Dev)->PmgrMapSize); Dev->Pmgr = NULL; }
}

static void
AneFillCapsLocked(_Inout_ ANE_DEVICE_STATE *Dev, _Out_ ANE_CAPS_OUT *Out)
{
    const ANE_SOC_PROFILE *prof = AneProf(Dev);
    RtlZeroMemory(Out, sizeof(*Out));
    Out->Version = ANE_IOCTL_VERSION;
    Out->Stage = Dev->Stage;
    Out->LastError = Dev->LastError;
    Out->FailStep = Dev->FailStep;

    Out->SocId = prof->SocId;
    Out->ChipFamily = prof->ChipFamily;
    Out->AneType = Dev->Adt.AneType ? Dev->Adt.AneType : prof->AneType;
    Out->HwxSubtype = prof->HwxSubtype;

    Out->ConfigTick = Dev->ConfigTick;
    Out->SharedAllocCount = Dev->SharedCount;
    Out->SharedAllocBytes = Dev->SharedBytes;
    Out->ColdBoots = Dev->ColdBoots;
    Out->ExecCount = Dev->ExecCount;
    Out->ExecErrors = Dev->ExecErrors;
    for (uint32_t i = 0; i < ANE_MAX_PROGRAMS; ++i)
        if (Dev->Programs[i].Active)
            Out->ActivePrograms++;

    if (Dev->Pmgr) {
        Out->PmgrSys = AneRd32(Dev->Pmgr, prof->PmgrSysOff);
        PUCHAR sub = prof->UsePmgr2Psd ? Dev->PmgrSub : Dev->Pmgr;
        if (sub) {
            Out->PmgrCpu = AneRd32(sub, prof->PmgrCpuOff);
            Out->PmgrSub = AneRd32(sub, prof->PmgrSubOff);
        }
    }
    if (prof->HasPwgate && Dev->Pwgate && Dev->Pmgr && (Out->PmgrSys & 0xffu) == 0xffu) {
        Out->PwgateReq = AneRd32(Dev->Pwgate, ANE_PWGATE_REQ_OFF);
        Out->PwgateAck = AneRd32(Dev->Pwgate, ANE_PWGATE_ACK_OFF);
    }
    if (Dev->Engine && Dev->Powered) {
        Out->WrapperStatus = AneRd32(Dev->Engine, prof->WrapperStatusOff);
        Out->Rvbar = AneRd64(Dev->Engine, ANE_RVBAR_OFF);
        if (prof->HasCe) {
            Out->CeState = AneRd64(Dev->Engine, ANE_CE_BASE_OFF + 0x10u);
            Out->CeError = AneRd64(Dev->Engine, ANE_CE_BASE_OFF + 0x18u);
        }
        for (uint32_t i = 0; i < 8u; ++i)
            Out->Scratch[i] = AneRd32(Dev->Engine, prof->ScratchOff + i * 4u);
    }
    AneDartCaptureErrors(Dev);
    for (uint32_t d = 0; d < ANE_DART_COUNT; ++d) {
        Out->DartVer[d] = Dev->DartVer[d];
        Out->DartErr[d] = Dev->DartErr[d];
        Out->DartErrAddr[d] = Dev->DartErrAddr[d];
    }

    Out->AdtValid = Dev->Adt.Valid;
    Out->AneAdtFound = Dev->Adt.AneFound;
    Out->AdtPhys = Dev->Adt.AdtPhys;
    Out->AneTextPhys = Dev->Adt.AneText.Phys;
    Out->AneTextIova = Dev->Adt.AneText.Remap ? Dev->Adt.AneText.Remap : Dev->Adt.AneText.Iova;
    Out->AneTextSize = Dev->Adt.AneText.Size;
    Out->AneDataPhys = Dev->Adt.AneData.Phys;
    Out->AneDataIova = Dev->Adt.AneData.Remap ? Dev->Adt.AneData.Remap : Dev->Adt.AneData.Iova;
    Out->AneDataSize = Dev->Adt.AneData.Size;

    Out->IspAdtFound = Dev->Adt.IspFound;
    Out->IspPlatformId = Dev->Adt.IspPlatformId;
    Out->IspTextPhys = Dev->Adt.IspText.Phys;
    Out->IspTextIova = Dev->Adt.IspText.Remap ? Dev->Adt.IspText.Remap : Dev->Adt.IspText.Iova;
    Out->IspTextSize = Dev->Adt.IspText.Size;
    Out->IspDataPhys = Dev->Adt.IspData.Phys;
    Out->IspDataIova = Dev->Adt.IspData.Remap ? Dev->Adt.IspData.Remap : Dev->Adt.IspData.Iova;
    Out->IspDataSize = Dev->Adt.IspData.Size;

    Out->AveAdtFound = Dev->Adt.AveFound;
    Out->AveTextPhys = Dev->Adt.AveText.Phys;
    Out->AveTextSize = Dev->Adt.AveText.Size;
    Out->AveDataPhys = Dev->Adt.AveData.Phys;

    Out->BtMacValid = Dev->Adt.BtMacValid;
    RtlCopyMemory(Out->BtMac, Dev->Adt.BtMac, 6u);
    Out->WifiMacValid = Dev->Adt.WifiMacValid;
    RtlCopyMemory(Out->WifiMac, Dev->Adt.WifiMac, 6u);

    RtlCopyMemory(Out->ResourceInfo, Dev->ResourceInfo, sizeof(Out->ResourceInfo));
}

/* --------------------------------------------------------- MCDM Backend API */

#ifdef APPLE_ANE_MCDM

NTSTATUS
AneHwCreate(_Out_ ANE_HW_HANDLE *OutHandle)
{
    if (!OutHandle)
        return STATUS_INVALID_PARAMETER;
    *OutHandle = NULL;

    ANE_DEVICE_STATE *dev = (ANE_DEVICE_STATE *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(ANE_DEVICE_STATE), ANE_POOL_TAG);
    if (!dev)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(dev, sizeof(*dev));
    ExInitializeFastMutex(&dev->Lock);
    dev->Profile = &g_ProfileT8142;
    *OutHandle = dev;
    return STATUS_SUCCESS;
}

VOID
AneHwConfigureFromResources(_In_ ANE_HW_HANDLE Handle, _In_ uint64_t EnginePhysBase)
{
    ANE_DEVICE_STATE *dev = Handle;
    if (!dev)
        return;
    ExAcquireFastMutex(&dev->Lock);
    if (EnginePhysBase == ANE_T6030_ENGINE_BASE_PHYS) {
        dev->Profile = &g_ProfileT6030;
        dev->ProfilePinned = TRUE;
    } else if (EnginePhysBase == ANE_T6031_ENGINE_BASE_PHYS) {
        dev->Profile = &g_ProfileT6031;
        dev->ProfilePinned = TRUE;
    } else if (EnginePhysBase == ANE_ENGINE_BASE_PHYS) {
        dev->Profile = &g_ProfileT8142;
        dev->ProfilePinned = TRUE;
    } else if (EnginePhysBase == ANE_T8152_ENGINE_BASE_PHYS) {
        dev->Profile = &g_ProfileT8152;
        dev->ProfilePinned = TRUE;
    }
    ExReleaseFastMutex(&dev->Lock);
}

VOID
AneHwGetVersionStrings(
    _In_opt_ ANE_HW_HANDLE Handle,
    _Out_ const WCHAR **OutBios,
    _Out_ const WCHAR **OutArch)
{
    const ANE_SOC_PROFILE *prof = AneProf(Handle);
    *OutBios = prof->BiosStr;
    *OutArch = prof->ArchStr;
}

VOID
AneHwDestroy(_In_opt_ ANE_HW_HANDLE Handle)
{
    ANE_DEVICE_STATE *dev = Handle;
    if (!dev)
        return;
    ExAcquireFastMutex(&dev->Lock);
    AneCleanupHardware(dev);
    ExReleaseFastMutex(&dev->Lock);
    ExFreePoolWithTag(dev, ANE_POOL_TAG);
}

NTSTATUS
AneHwInit(_In_ ANE_HW_HANDLE Handle, _In_ uint32_t TargetStage)
{
    ANE_DEVICE_STATE *dev = Handle;
    if (!dev)
        return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&dev->Lock);
    NTSTATUS st = AneInitHardwareStaged(dev, TargetStage);
    ExReleaseFastMutex(&dev->Lock);
    return st;
}

/*
 * D3: stop the firmware and power the engine off. Mappings and programs stay.
 * The ISP has to let go of its endpoint first, while the engine still answers:
 * its firmware rings this engine's doorbell as long as the endpoint is set, and
 * a write to the powered-down block hangs the fabric. It attaches again at the
 * next stream start after D0.
 */
VOID
AneHwSuspend(_In_ ANE_HW_HANDLE Handle)
{
    ANE_DEVICE_STATE *dev = Handle;
    PAPPLE_ANE_PEER_REVOKE revoke;
    PVOID ctx;

    if (!dev)
        return;
    ExAcquireFastMutex(&dev->Lock);
    if (dev->Suspended) {
        ExReleaseFastMutex(&dev->Lock);
        return;
    }
    dev->Suspended = TRUE;      /* refuses a new attach from here on */
    revoke = dev->PeerRevoke;
    ctx = dev->PeerRevokeContext;
    ExReleaseFastMutex(&dev->Lock);

    /* PASSIVE_LEVEL, no lock held: the peer detaches from inside this call. */
    if (revoke)
        revoke(ctx);

    ExAcquireFastMutex(&dev->Lock);
    AnePeerDetachLocked(dev);
    dev->ResumeToReady = (dev->Stage == ANE_STAGE_READY);
    if (dev->Powered) {
        (void)AneCleanStop(dev);
        /* Not READY, so nothing is loaded or executed; a later start boots again. */
        dev->Stage = ANE_STAGE_ERROR;
    }
    ExReleaseFastMutex(&dev->Lock);
}

/* D0 after AneHwSuspend(). An engine that was not running before stays off. */
NTSTATUS
AneHwResume(_In_ ANE_HW_HANDLE Handle)
{
    ANE_DEVICE_STATE *dev = Handle;
    NTSTATUS st = STATUS_SUCCESS;
    if (!dev)
        return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&dev->Lock);
    if (dev->Suspended) {
        dev->Suspended = FALSE;
        if (dev->ResumeToReady) {
            dev->FailStep = 0u;
            dev->LastError = 0u;
            st = AneRestartLocked(dev);
        }
    }
    ExReleaseFastMutex(&dev->Lock);
    return st;
}

NTSTATUS
AneHwDispatch(
    _In_ ANE_HW_HANDLE Handle,
    _In_ uint32_t IoControlCode,
    _In_reads_bytes_opt_(InLen) const void *InBuf,
    _In_ uint32_t InLen,
    _Out_writes_bytes_opt_(OutLen) void *OutBuf,
    _In_ uint32_t OutLen,
    _Out_ uint32_t *OutWritten)
{
    ANE_DEVICE_STATE *dev = Handle;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    uint32_t written = 0u;

    if (OutWritten)
        *OutWritten = 0u;
    if (!dev)
        return STATUS_DEVICE_NOT_READY;

    ExAcquireFastMutex(&dev->Lock);

    switch (IoControlCode) {
    case IOCTL_ANE_GET_CAPS:
        if (!OutBuf || OutLen < sizeof(ANE_CAPS_OUT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            AneFillCapsLocked(dev, (ANE_CAPS_OUT *)OutBuf);
            written = sizeof(ANE_CAPS_OUT);
            status = STATUS_SUCCESS;
        }
        break;

    case IOCTL_ANE_LOAD_PROGRAM:
        if (!InBuf || !OutBuf ||
            InLen < sizeof(ANE_LOAD_PROGRAM_IN) ||
            OutLen < sizeof(ANE_LOAD_PROGRAM_OUT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            ANE_LOAD_PROGRAM_OUT outRes;
            status = AneLoadProgramLocked(dev, (const ANE_LOAD_PROGRAM_IN *)InBuf, InLen, &outRes);
            RtlCopyMemory(OutBuf, &outRes, sizeof(outRes));
            written = sizeof(outRes);
        }
        break;

    case IOCTL_ANE_EXECUTE:
        if (!InBuf || !OutBuf ||
            InLen < sizeof(ANE_EXECUTE_IN) ||
            OutLen < sizeof(ANE_EXECUTE_OUT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            status = AneExecuteLocked(dev, (const ANE_EXECUTE_IN *)InBuf, InLen,
                                      (ANE_EXECUTE_OUT *)OutBuf, OutLen, &written);
        }
        break;

    case IOCTL_ANE_UNLOAD_PROGRAM:
        if (!InBuf || InLen < sizeof(ANE_UNLOAD_PROGRAM_IN)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            const ANE_UNLOAD_PROGRAM_IN *in = (const ANE_UNLOAD_PROGRAM_IN *)InBuf;
            status = AneUnloadProgramLocked(dev, in->ProgramHandle);
        }
        break;

    case IOCTL_ANE_POWER_CYCLE:
        status = AnePowerCycleLocked(dev);
        if (OutBuf && OutLen >= sizeof(ANE_CAPS_OUT)) {
            AneFillCapsLocked(dev, (ANE_CAPS_OUT *)OutBuf);
            written = sizeof(ANE_CAPS_OUT);
        }
        break;

    case IOCTL_ANE_INIT: {
        uint32_t target = ANE_STAGE_READY;
        if (InBuf && InLen >= sizeof(ANE_INIT_IN))
            target = ((const ANE_INIT_IN *)InBuf)->TargetStage;
        status = AneInitHardwareStaged(dev, target);
        if (OutBuf && OutLen >= sizeof(ANE_CAPS_OUT)) {
            AneFillCapsLocked(dev, (ANE_CAPS_OUT *)OutBuf);
            written = sizeof(ANE_CAPS_OUT);
        }
        break;
    }

    case IOCTL_ANE_READ_FWLOG: {
        status = STATUS_NOT_FOUND;
        if (OutBuf && OutLen > 0u) {
            for (uint32_t i = 0; i < dev->SharedCount; ++i) {
                if (!dev->Shared[i].Retired && dev->Shared[i].Tag == 0x004c4f47u && dev->Shared[i].Buf.Cpu) {
                    uint32_t copyLen = (uint32_t)dev->Shared[i].Buf.AllocSize;
                    if (copyLen > OutLen)
                        copyLen = OutLen;
                    __dsb(_ARM64_BARRIER_SY);
                    RtlCopyMemory(OutBuf, dev->Shared[i].Buf.Cpu, copyLen);
                    written = copyLen;
                    status = STATUS_SUCCESS;
                    break;
                }
            }
        }
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    ExReleaseFastMutex(&dev->Lock);
    if (OutWritten)
        *OutWritten = written;
    return status;
}

NTSTATUS
AneHwExecuteExisting(
    _In_ ANE_HW_HANDLE Handle,
    _In_ uint32_t ProgramHandle,
    _In_ uint32_t ProcedureId,
    _In_ uint32_t RepeatCount)
{
    ANE_DEVICE_STATE *dev = Handle;
    if (!dev)
        return STATUS_DEVICE_NOT_READY;
    if (RepeatCount == 0u)
        RepeatCount = 1u;
    if (RepeatCount > 256u)
        RepeatCount = 256u;

    ANE_EXECUTE_IN in;
    RtlZeroMemory(&in, sizeof(in));
    in.ProgramHandle = ProgramHandle;
    in.ProcedureId = ProcedureId;
    in.Flags = 0x80000000u; /* internal reuse-buffer fast burst */
    in.PoisonOutput = 0u;
    in.InputBytes = 0u;

    NTSTATUS st = STATUS_SUCCESS;
    ExAcquireFastMutex(&dev->Lock);
    for (uint32_t i = 0; i < RepeatCount; ++i) {
        ANE_EXECUTE_OUT out;
        uint32_t written = 0u;
        st = AneExecuteLocked(dev, &in, sizeof(in), &out, sizeof(out), &written);
        if (!NT_SUCCESS(st) || out.EventState != 1u)
            break;
    }
    ExReleaseFastMutex(&dev->Lock);
    return st;
}

VOID
AneHwQueryStats(
    _In_ ANE_HW_HANDLE Handle,
    _Out_ uint32_t *Stage,
    _Out_ uint64_t *ExecCount,
    _Out_ uint64_t *SharedBytes)
{
    ANE_DEVICE_STATE *dev = Handle;
    if (!dev) {
        if (Stage) *Stage = 0u;
        if (ExecCount) *ExecCount = 0u;
        if (SharedBytes) *SharedBytes = 0u;
        return;
    }
    if (Stage) *Stage = dev->Stage;
    if (ExecCount) *ExecCount = dev->ExecCount;
    if (SharedBytes) *SharedBytes = dev->SharedBytes;
}

/* --------------------------------------------------------- ISP Peer Interface (MCDM) */

static NTSTATUS
AnePeerIfAttach(_In_ PVOID EngineContext, _In_ const APPLE_ANE_PEER *Peer,
                _Out_ ULONGLONG *Doorbell, _Out_ ULONG *DoorbellValue,
                _Out_opt_ APPLE_ANE_PEER_ATTACH_INFO *Info)
{
    ANE_DEVICE_STATE *dev = (ANE_DEVICE_STATE *)EngineContext;
    uint64_t db = 0ULL;
    uint32_t dbv = 0u;

    PAGED_CODE();
    *Doorbell = 0ULL;
    *DoorbellValue = 0u;
    if (!dev)
        return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&dev->Lock);
    NTSTATUS st = dev->PeerStopping ? STATUS_DEVICE_REMOVED :
                  dev->Suspended ? STATUS_DEVICE_NOT_READY :
                  AnePeerAttachLocked(dev, Peer, &db, &dbv, Info);
    if (NT_SUCCESS(st)) {
        dev->PeerRevoke = Peer->Revoke;
        dev->PeerRevokeContext = Peer->Context;
    }
    ExReleaseFastMutex(&dev->Lock);
    if (NT_SUCCESS(st)) {
        *Doorbell = db;
        *DoorbellValue = dbv;
        KeSetEvent(&dev->PeerWake, IO_NO_INCREMENT, FALSE);
    }
    return st;
}

static VOID
AnePeerIfDetach(_In_ PVOID EngineContext)
{
    ANE_DEVICE_STATE *dev = (ANE_DEVICE_STATE *)EngineContext;

    PAGED_CODE();
    if (!dev)
        return;
    ExAcquireFastMutex(&dev->Lock);
    dev->PeerRevoke = NULL;
    dev->PeerRevokeContext = NULL;
    AnePeerDetachLocked(dev);
    ExReleaseFastMutex(&dev->Lock);
}

static VOID
AnePeerIfDereference(_In_ PVOID EngineContext)
{
    ANE_DEVICE_STATE *dev = (ANE_DEVICE_STATE *)EngineContext;
    KIRQL irql;

    if (!dev)
        return;
    KeAcquireSpinLock(&dev->PeerRefLock, &irql);
    if (dev->PeerRefs > 0 && --dev->PeerRefs == 0)
        KeSetEvent(&dev->PeerRefsZero, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&dev->PeerRefLock, irql);
}

/* \Callback\AuroraAnePeerV1: Argument1 = APPLE_ANE_PEER_QUERY_CODE, Argument2 = the query. */
static VOID
AnePeerCallback(_In_opt_ PVOID CallbackContext, _In_opt_ PVOID Argument1,
                _In_opt_ PVOID Argument2)
{
    ANE_DEVICE_STATE *dev = (ANE_DEVICE_STATE *)CallbackContext;
    APPLE_ANE_PEER_QUERY *q = (APPLE_ANE_PEER_QUERY *)Argument2;
    KIRQL irql;

    if (!dev || Argument1 != APPLE_ANE_PEER_QUERY_CODE || !q ||
        q->Size < sizeof(*q) || q->Version != APPLE_ANE_PEER_VERSION ||
        q->Interface.Size != 0u)
        return;
    /* One engine answers; the first to take the reference wins. */
    KeAcquireSpinLock(&dev->PeerRefLock, &irql);
    if (!dev->PeerStopping && dev->Stage == ANE_STAGE_READY) {
        if (dev->PeerRefs++ == 0)
            KeClearEvent(&dev->PeerRefsZero);
        q->Interface.Version = APPLE_ANE_PEER_VERSION;
        q->Interface.EngineContext = dev;
        q->Interface.Attach = AnePeerIfAttach;
        q->Interface.Detach = AnePeerIfDetach;
        q->Interface.Dereference = AnePeerIfDereference;
        q->Interface.Size = sizeof(q->Interface);
    }
    KeReleaseSpinLock(&dev->PeerRefLock, irql);
}

/*
 * Serve the firmware while the peer is attached: the ISP's work comes while
 * no request of ours waits. Woken by the IRQ (DPC) and every 2 ms, since the
 * IRQ line is not guaranteed to be connected.
 */
static VOID
AnePeerThread(_In_ PVOID StartContext)
{
    ANE_DEVICE_STATE *dev = (ANE_DEVICE_STATE *)StartContext;
    PVOID objs[2] = { &dev->PeerExit, &dev->PeerWake };

    for (;;) {
        LARGE_INTEGER timeout;
        timeout.QuadPart = dev->PeerOn ? ANE_PEER_POLL_100NS : ANE_PEER_IDLE_100NS;
        NTSTATUS wt = KeWaitForMultipleObjects(2u, objs, WaitAny, Executive, KernelMode,
                                               FALSE, &timeout, NULL);
        if (wt == STATUS_WAIT_0)
            break;
        if (!dev->PeerOn)
            continue;
        ExAcquireFastMutex(&dev->Lock);
        if (dev->PeerOn) {
            NTSTATUS st = AnePeerServiceLocked(dev);
            if (!NT_SUCCESS(st)) {
                dev->PeerErrors++;
                dev->PeerLastError = (uint32_t)st;
            }
        }
        ExReleaseFastMutex(&dev->Lock);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS
AneHwPeerStart(_In_ ANE_HW_HANDLE Handle)
{
    ANE_DEVICE_STATE *dev = Handle;
    if (!dev)
        return STATUS_INVALID_PARAMETER;
    if (dev->PeerPlumbed)
        return STATUS_SUCCESS;
    if (AneProf(dev)->PeerDoorbellOff == 0u)
        return STATUS_NOT_SUPPORTED;

    KeInitializeSpinLock(&dev->PeerRefLock);
    KeInitializeEvent(&dev->PeerRefsZero, NotificationEvent, TRUE);
    KeInitializeEvent(&dev->PeerWake, SynchronizationEvent, FALSE);
    KeInitializeEvent(&dev->PeerExit, NotificationEvent, FALSE);
    dev->PeerRefs = 0;
    dev->PeerStopping = FALSE;

    HANDLE th = NULL;
    NTSTATUS st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL, NULL, NULL, AnePeerThread, dev);
    if (!NT_SUCCESS(st))
        return st;
    st = ObReferenceObjectByHandle(th, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                   (PVOID *)&dev->PeerThread, NULL);
    ZwClose(th);
    if (!NT_SUCCESS(st)) {
        KeSetEvent(&dev->PeerExit, IO_NO_INCREMENT, FALSE);
        return st;
    }

    UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    RtlInitUnicodeString(&name, APPLE_ANE_PEER_CALLBACK_NAME);
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT | OBJ_KERNEL_HANDLE,
                               NULL, NULL);
    st = ExCreateCallback(&dev->PeerCallbackObject, &oa, TRUE, TRUE);
    if (NT_SUCCESS(st)) {
        dev->PeerCallbackRegistration = ExRegisterCallback(dev->PeerCallbackObject,
                                                           AnePeerCallback, dev);
        if (!dev->PeerCallbackRegistration) {
            ObDereferenceObject(dev->PeerCallbackObject);
            dev->PeerCallbackObject = NULL;
            st = STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    if (!NT_SUCCESS(st)) {
        KeSetEvent(&dev->PeerExit, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(dev->PeerThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(dev->PeerThread);
        dev->PeerThread = NULL;
        return st;
    }
    dev->PeerPlumbed = TRUE;
    return STATUS_SUCCESS;
}

/*
 * Before the engine stops: no new peers, ask an attached one to let go
 * (Revoke: it unsets its own endpoint first, then detaches), wait for every
 * reference, then detach whatever is still attached ourselves. A peer that
 * the engine already dropped on its side is still asked: it holds a reference
 * until it detaches.
 */
VOID
AneHwPeerStop(_In_ ANE_HW_HANDLE Handle)
{
    ANE_DEVICE_STATE *dev = Handle;
    KIRQL irql;

    PAGED_CODE();
    if (!dev || !dev->PeerPlumbed)
        return;

    KeAcquireSpinLock(&dev->PeerRefLock, &irql);
    dev->PeerStopping = TRUE;
    KeReleaseSpinLock(&dev->PeerRefLock, irql);
    if (dev->PeerCallbackRegistration) {
        ExUnregisterCallback(dev->PeerCallbackRegistration);
        dev->PeerCallbackRegistration = NULL;
    }

    PAPPLE_ANE_PEER_REVOKE revoke = NULL;
    PVOID ctx = NULL;
    ExAcquireFastMutex(&dev->Lock);
    revoke = dev->PeerRevoke;
    ctx = dev->PeerRevokeContext;
    ExReleaseFastMutex(&dev->Lock);
    if (revoke)
        revoke(ctx);

    /*
     * The state must outlive every reference: a peer that still holds one may
     * call in. Past the grace period this is counted and the wait goes on;
     * a stop that never ends is recoverable, a freed engine in use is not.
     */
    LARGE_INTEGER timeout;
    timeout.QuadPart = ANE_PEER_REF_WAIT_100NS;
    if (KeWaitForSingleObject(&dev->PeerRefsZero, Executive, KernelMode, FALSE, &timeout) ==
        STATUS_TIMEOUT) {
        ExAcquireFastMutex(&dev->Lock);
        dev->PeerErrors++;
        dev->PeerLastError = (uint32_t)STATUS_TIMEOUT;
        ExReleaseFastMutex(&dev->Lock);
        (VOID)KeWaitForSingleObject(&dev->PeerRefsZero, Executive, KernelMode, FALSE, NULL);
    }

    ExAcquireFastMutex(&dev->Lock);
    AnePeerDetachLocked(dev);
    ExReleaseFastMutex(&dev->Lock);

    KeSetEvent(&dev->PeerExit, IO_NO_INCREMENT, FALSE);
    if (dev->PeerThread) {
        KeWaitForSingleObject(dev->PeerThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(dev->PeerThread);
        dev->PeerThread = NULL;
    }
    if (dev->PeerCallbackObject) {
        ObDereferenceObject(dev->PeerCallbackObject);
        dev->PeerCallbackObject = NULL;
    }
    dev->PeerPlumbed = FALSE;
}

/* DIRQL: whether the DPC should wake the peer service thread. */
BOOLEAN
AneHwPeerActive(_In_opt_ ANE_HW_HANDLE Handle)
{
    ANE_DEVICE_STATE *dev = Handle;
    return dev && dev->PeerPlumbed && dev->PeerOn;
}

/* <= DISPATCH_LEVEL */
VOID
AneHwPeerKick(_In_opt_ ANE_HW_HANDLE Handle)
{
    ANE_DEVICE_STATE *dev = Handle;
    if (dev && dev->PeerPlumbed && dev->PeerOn)
        KeSetEvent(&dev->PeerWake, IO_NO_INCREMENT, FALSE);
}

VOID
AneHwPeerStats(_In_ ANE_HW_HANDLE Handle, _Out_ ANE_HW_PEER_STATS *Out)
{
    ANE_DEVICE_STATE *dev = Handle;
    RtlZeroMemory(Out, sizeof(*Out));
    if (!dev)
        return;
    ExAcquireFastMutex(&dev->Lock);
    Out->PeerOn = dev->PeerOn ? 1u : 0u;
    Out->McacheReady = dev->McacheReady ? 1u : 0u;
    Out->McacheSize = dev->McacheSize;
    Out->Errors = dev->PeerErrors;
    Out->LastError = dev->PeerLastError;
    Out->Mapped = (uint32_t)dev->PeerMapped;
    Out->Unmapped = (uint32_t)dev->PeerUnmapped;
    Out->Reports = (uint32_t)dev->PeerReports;
    ExReleaseFastMutex(&dev->Lock);
}

BOOLEAN
AneHwIsrAck(_In_opt_ ANE_HW_HANDLE Handle)
{
    ANE_DEVICE_STATE *dev = Handle;
    if (!dev || !dev->Engine || InterlockedCompareExchange(&dev->IrqLive, 0, 0) == 0)
        return FALSE;
    const ANE_SOC_PROFILE *prof = AneProf(dev);
    uint32_t pending = AneRd32(dev->Engine, prof->IrqStatusOff);
    if (pending == 0u || (pending & ~0xffu) != 0u)
        return FALSE;
    AneWr32(dev->Engine, prof->IrqAckOff, pending);
    InterlockedOr(&dev->LatchedIrqPending, (LONG)pending);
    return TRUE;
}

#else /* !APPLE_ANE_MCDM: standalone non-PnP \\.\AppleAne driver */

/* --------------------------------------------------------- IRP Dispatch */

static NTSTATUS
AneCreate(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneClose(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDeviceControl(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    ANE_DEVICE_STATE *dev = g_AneDev;
    if (!dev) {
        status = STATUS_DEVICE_NOT_READY;
        goto done;
    }

    ExAcquireFastMutex(&dev->Lock);

    switch (code) {
    case IOCTL_ANE_GET_CAPS:
        if (outLen < sizeof(ANE_CAPS_OUT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            AneFillCapsLocked(dev, (ANE_CAPS_OUT *)buf);
            info = sizeof(ANE_CAPS_OUT);
            status = STATUS_SUCCESS;
        }
        break;

    case IOCTL_ANE_LOAD_PROGRAM:
        if (inLen < sizeof(ANE_LOAD_PROGRAM_IN) || outLen < sizeof(ANE_LOAD_PROGRAM_OUT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            /* Copy input buffer before writing output into shared METHOD_BUFFERED SystemBuffer. */
            PVOID inCopy = ExAllocatePool2(POOL_FLAG_NON_PAGED, inLen, ANE_POOL_TAG);
            if (!inCopy) {
                status = STATUS_INSUFFICIENT_RESOURCES;
            } else {
                RtlCopyMemory(inCopy, buf, inLen);
                ANE_LOAD_PROGRAM_OUT outRes;
                status = AneLoadProgramLocked(dev, (const ANE_LOAD_PROGRAM_IN *)inCopy, inLen, &outRes);
                ExFreePoolWithTag(inCopy, ANE_POOL_TAG);
                RtlCopyMemory(buf, &outRes, sizeof(outRes));
                info = sizeof(outRes);
            }
        }
        break;

    case IOCTL_ANE_EXECUTE:
        if (inLen < sizeof(ANE_EXECUTE_IN) || outLen < sizeof(ANE_EXECUTE_OUT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            PVOID inCopy = ExAllocatePool2(POOL_FLAG_NON_PAGED, inLen, ANE_POOL_TAG);
            if (!inCopy) {
                status = STATUS_INSUFFICIENT_RESOURCES;
            } else {
                RtlCopyMemory(inCopy, buf, inLen);
                uint32_t written = 0u;
                status = AneExecuteLocked(dev, (const ANE_EXECUTE_IN *)inCopy, inLen,
                                          (ANE_EXECUTE_OUT *)buf, outLen, &written);
                ExFreePoolWithTag(inCopy, ANE_POOL_TAG);
                info = written;
            }
        }
        break;

    case IOCTL_ANE_UNLOAD_PROGRAM:
        if (inLen < sizeof(ANE_UNLOAD_PROGRAM_IN)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            const ANE_UNLOAD_PROGRAM_IN *in = (const ANE_UNLOAD_PROGRAM_IN *)buf;
            status = AneUnloadProgramLocked(dev, in->ProgramHandle);
        }
        break;

    case IOCTL_ANE_POWER_CYCLE:
        status = AnePowerCycleLocked(dev);
        if (outLen >= sizeof(ANE_CAPS_OUT)) {
            AneFillCapsLocked(dev, (ANE_CAPS_OUT *)buf);
            info = sizeof(ANE_CAPS_OUT);
        }
        break;

    case IOCTL_ANE_INIT: {
        uint32_t target = ANE_STAGE_READY;
        if (inLen >= sizeof(ANE_INIT_IN) && buf)
            target = ((const ANE_INIT_IN *)buf)->TargetStage;
        status = AneInitHardwareStaged(dev, target);
        if (outLen >= sizeof(ANE_CAPS_OUT)) {
            AneFillCapsLocked(dev, (ANE_CAPS_OUT *)buf);
            info = sizeof(ANE_CAPS_OUT);
        }
        break;
    }

    case IOCTL_ANE_READ_FWLOG: {
        status = STATUS_NOT_FOUND;
        for (uint32_t i = 0; i < dev->SharedCount; ++i) {
            if (!dev->Shared[i].Retired && dev->Shared[i].Tag == 0x004c4f47u && dev->Shared[i].Buf.Cpu) {
                uint32_t copyLen = (uint32_t)dev->Shared[i].Buf.AllocSize;
                if (copyLen > outLen)
                    copyLen = outLen;
                __dsb(_ARM64_BARRIER_SY);
                RtlCopyMemory(buf, dev->Shared[i].Buf.Cpu, copyLen);
                info = copyLen;
                status = STATUS_SUCCESS;
                break;
            }
        }
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    ExReleaseFastMutex(&dev->Lock);

done:
    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

static void
AneUnload(_In_ PDRIVER_OBJECT DriverObject)
{
    UNICODE_STRING symLink;
    RtlInitUnicodeString(&symLink, APPLE_ANE_DOS_DEVICE_NAME);
    (void)IoDeleteSymbolicLink(&symLink);

    if (g_AneDev) {
        AneCleanupHardware(g_AneDev);
        if (g_AneDev->DeviceObject)
            IoDeleteDevice(g_AneDev->DeviceObject);
        ExFreePoolWithTag(g_AneDev, ANE_POOL_TAG);
        g_AneDev = NULL;
    } else if (DriverObject->DeviceObject) {
        IoDeleteDevice(DriverObject->DeviceObject);
    }
}

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    UNREFERENCED_PARAMETER(RegistryPath);

    ANE_DEVICE_STATE *dev = (ANE_DEVICE_STATE *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(ANE_DEVICE_STATE), ANE_POOL_TAG);
    if (!dev)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(dev, sizeof(*dev));
    ExInitializeFastMutex(&dev->Lock);

    UNICODE_STRING devName, symLink, sddl;
    RtlInitUnicodeString(&devName, APPLE_ANE_DEVICE_NAME);
    RtlInitUnicodeString(&symLink, APPLE_ANE_DOS_DEVICE_NAME);
    RtlInitUnicodeString(&sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)");

    PDEVICE_OBJECT devObj = NULL;
    NTSTATUS st = IoCreateDeviceSecure(
        DriverObject, 0, &devName, FILE_DEVICE_APPLE_ANE,
        FILE_DEVICE_SECURE_OPEN, FALSE, &sddl, NULL, &devObj);
    if (!NT_SUCCESS(st)) {
        ExFreePoolWithTag(dev, ANE_POOL_TAG);
        return st;
    }

    st = IoCreateSymbolicLink(&symLink, &devName);
    if (!NT_SUCCESS(st)) {
        IoDeleteDevice(devObj);
        ExFreePoolWithTag(dev, ANE_POOL_TAG);
        return st;
    }

    dev->DeviceObject = devObj;
    g_AneDev = dev;

    DriverObject->DriverUnload = AneUnload;
    DriverObject->MajorFunction[IRP_MJ_CREATE] = AneCreate;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = AneClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = AneDeviceControl;

    /* Leave hardware untouched during DriverEntry; client triggers staged bring-up via IOCTL_ANE_INIT. */
    devObj->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

#endif /* APPLE_ANE_MCDM */
