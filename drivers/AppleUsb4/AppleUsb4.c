/* SPDX-License-Identifier: MIT */
/*
 * AppleUsb4.sys - Multi-SoC Apple Silicon USB4 / Thunderbolt 4
 * ACIO Host Router, ASC v4 RTKit, DART v2.x, and Connection Manager Driver.
 *
 * Binds \_SB.USB4 (ACPI\AURA8159, ACPI\AURA6039, etc.) published dynamically by Mu.
 * Zero proprietary tunables or blobs are compiled in: every ACIO, NHI, DART,
 * PCIe-adapter, router-AP-FW, and router DROM payload is loaded at runtime from
 * Mu's CRC32-verified 'AUCT' EfiReservedMemoryType handoff table extracted from
 * live iBoot ADT.
 *
 * Cooperates with AppleTypeC.sys (\Device\AppleTypeC) for Ace3 USB4/TBT cable
 * detection and PIPEHANDLER routing for tunneled USB3.
 */

#include "AppleUsb4.h"

#define USB4_LOG(_lvl, _fmt, ...) \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, (_lvl), "AppleUsb4: " _fmt, ##__VA_ARGS__)

/* -------------------------------------------------------------------------
 * T8142 Hardware Register Definitions
 * ------------------------------------------------------------------------- */

/* PMGR power state register bits */
#define PMGR_PS_TARGET_MASK         0x0Fu
#define PMGR_PS_ACTUAL_SHIFT        4u
#define PMGR_PS_ACTUAL_MASK         0xF0u
#define PMGR_PS_ACTIVE              0x0Fu
#define PMGR_PS_OFF                 0x00u

/* T8142 CIO Reset (0x380780000) & T6031 CIO Reset (0x292818000, t6000-cio-reset) */
#define T8142_CIO_RESET_CTRL        0x30u
#define T8142_CIO_INIT_REQ(p)       (1u << (2u * (p)))
#define T8142_CIO_INIT_BUSY(p)      (1u << (2u * (p) + 1u))
#define T8142_CIO_BUSY_MASK         0xAAu

#define T6031_CIO_RESET_CTRL        0x2028u
#define T6031_CIO_INIT_REQ(p)       (1u << (p))
#define T6031_CIO_INIT_BUSY(p)      (1u << (16u + (p)))

/* ACIO RC & MxWrap CPU wrapper */
#define ACIO_M3_CTRL                0x0Cu
#define ACIO_M3_CTRL_START          (1u << 1)
#define ACIO_LSTX_CTRL_LEVEL        (1u << 0)
#define ACIO_LSTX_CTRL_ENABLE       (1u << 1)
#define ACIO_M3_STAT                0xA8u
#define ACIO_M3_STAT_STATE_MASK     0x7F000000u
#define ACIO_M3_STAT_READY          0x01000000u
#define ACIO_M3_STAT_CODE_VALID     (1u << 31)
#define ACIO_M3_STAT_CODE_MASK      0x00FFFFFFu

#define APPLE_MXWRAP_CPU_CTRL       0x28u
#define APPLE_MXWRAP_CPU_CTRL_RUN   (1u << 4)
#define APPLE_MXWRAP_CPU_STATUS     0x44u

#define APCIEC_INTR2AXI_CTRL        0x00u
#define APCIEC_INTR2AXI_ENABLE      (1u << 0)

/* Declarative SoC profiles (selected at runtime from AUCT handoff ChipId). */
static const APPLE_USB4_SOC_PROFILE kUsb4ProfileT8142 = {
    .ChipId              = 0x8142u,
    .Name                = "T8142 (Apple M5)",
    .PmgrCioSubOff       = 0x08u,
    .PmgrPcieSubOff      = 0x00u,
    .CioResetReg         = T8142_CIO_RESET_CTRL,
    .CioReqStride        = 2u,
    .CioBusyBaseBit      = 1u,
    .CioBusyStride       = 2u,
    .CioPreBusyMask      = T8142_CIO_BUSY_MASK,
    .HasAopGpioInCrs     = FALSE,
    .FallbackAopGpioPa   = 0x0000000390824000ULL,
    .FallbackAopGpioSize = 0x4000u,
    .LstxPins            = { 0x13u, 0x15u, 0x13u, 0x13u },
    .LstxBeforeRtkit     = FALSE,
    .HoldLstxOnStop      = TRUE,
    .StrictFwReadyCheck  = FALSE,
    .HasAcioV1Layout     = FALSE,
};

static const APPLE_USB4_SOC_PROFILE kUsb4ProfileT6031 = {
    .ChipId              = 0x6031u,
    .Name                = "T6031 (Apple M3 Max)",
    .PmgrCioSubOff       = 0x00u,
    .PmgrPcieSubOff      = 0x08u,
    .CioResetReg         = T6031_CIO_RESET_CTRL,
    .CioReqStride        = 1u,
    .CioBusyBaseBit      = 16u,
    .CioBusyStride       = 1u,
    .CioPreBusyMask      = 0u,
    .HasAopGpioInCrs     = TRUE,
    .FallbackAopGpioPa   = 0ULL,
    .FallbackAopGpioSize = 0u,
    .LstxPins            = { 0x37u, 0x39u, 0x3Bu, 0x37u },
    .LstxBeforeRtkit     = TRUE,
    .HoldLstxOnStop      = FALSE,
    .StrictFwReadyCheck  = TRUE,
    .HasAcioV1Layout     = TRUE,
};

static const APPLE_USB4_SOC_PROFILE *
AppleUsb4SelectProfile(uint32_t ChipId)
{
    switch (ChipId) {
    case 0x8142u:
        return &kUsb4ProfileT8142;
    case 0x6031u:
    case 0x6034u:
        return &kUsb4ProfileT6031;
    default:
        return NULL;
    }
}

#define APPLE_GPIO_DATA             (1u << 0)
#define APPLE_GPIO_MODE_MASK        (0xFu << 1)
#define APPLE_GPIO_MODE_OUT         (1u << 1)
#define APPLE_GPIO_PERIPH_MASK      (3u << 5)
#define APPLE_GPIO_PERIPH_FUNC1     (1u << 5)
#define APPLE_GPIO_INPUT_ENABLE     (1u << 9)

/* ASC v4 Mailbox (0x401108000) & ACIO SRAM IOVA */
#define ASC_MBOX_A2I_CONTROL        0x110u
#define ASC_MBOX_I2A_CONTROL        0x114u
#define ASC_MBOX_A2I_SEND0          0x800u
#define ASC_MBOX_A2I_SEND1          0x808u
#define ASC_MBOX_I2A_RECV0          0x830u
#define ASC_MBOX_I2A_RECV1          0x838u
#define ASC_MBOX_CTRL_ENABLE        (1u << 0)
#define ASC_MBOX_CTRL_FULL          (1u << 16)
#define ASC_MBOX_CTRL_EMPTY         (1u << 17)

#define ACIO_SRAM_IOVA_BASE         0x10000000ULL

/* RTKit protocol */
#define RTKIT_EP_MGMT               0u
#define RTKIT_EP_CRASHLOG           1u
#define RTKIT_EP_SYSLOG             2u
#define RTKIT_EP_DEBUG              3u
#define RTKIT_EP_IOREPORT           4u
#define RTKIT_EP_OSLOG              8u

#define RTKIT_MGMT_TYPE(m0)         ((uint32_t)(((m0) >> 52) & 0xFFu))
#define RTKIT_MGMT_PREP(t)          (((uint64_t)(t) & 0xFFULL) << 52)
#define RTKIT_MSG_HELLO             1u
#define RTKIT_MSG_HELLO_ACK         2u
#define RTKIT_MSG_START_EP          5u
#define RTKIT_MSG_IOP_PWR_STATE     6u
#define RTKIT_MSG_IOP_PWR_ACK       7u
#define RTKIT_MSG_EPMAP             8u
#define RTKIT_MSG_AP_PWR_STATE      0xBu
#define RTKIT_EPMAP_DONE            (1ULL << 51)
#define RTKIT_EPMAP_REPLY_MORE      (1ULL << 0)
#define RTKIT_START_EP_FLAG         (1ULL << 1)
#define RTKIT_PWR_OFF               0x000u
#define RTKIT_PWR_ON                0x020u
#define RTKIT_PWR_INIT              0x220u

#define RTKIT_BUF_REQ               1u
#define RTKIT_SYSLOG_LOG            5u
#define RTKIT_SYSLOG_INIT           8u
#define RTKIT_OSLOG_INIT            0x10u
#define RTKIT_OSLOG_ACK             0x30u

/* Apple T8110 / T8142 DART v2.4 (0x401A80000) */
#define DART_PARAMS1                0x000u
#define DART_PARAMS2                0x004u
#define DART_PARAMS2_CTC            (1u << 4)
#define DART_PARAMS3                0x008u
#define DART_PARAMS4                0x00Cu
#define DART_TLB_CMD                0x080u
#define DART_TLB_CMD_BUSY           (1u << 31)
#define DART_TLB_CMD_V2             (1u << 15)
#define DART_TLB_CMD_STT            (1u << 13)
#define DART_TLB_CMD_FLUSH_ALL      0u
#define DART_T8110_ERROR            0x100u
#define DART_T8110_ERROR_FLAG       (1u << 31)
#define DART_PROTECT                0x200u
#define DART_UNPROTECT              0x204u
#define DART_CTC_FLUSH              0x600u
#define DART_TLB_BUSY2              0x604u
#define DART_ENABLE_STREAMS         0xC00u
#define DART_DISABLE_STREAMS        0xC20u
#define DART_TCR(sid)               (0x1000u + 4u * (sid))
#define DART_TCR_TRANSLATE          (1u << 0)
#define DART_TCR_BYPASS_DART        (1u << 1)
#define DART_TCR_BYPASS_DAPF        (1u << 2)
#define DART_TCR_FOUR_LEVEL         (1u << 3)
#define DART_TTBR(sid)              (0x1400u + 4u * (sid))
#define DART_TTBR_VALID             (1u << 0)
#define DART_V24_ERR_IRQ_ENABLE     0x4200u
#define DART_V24_ERR_IRQ_STATUS     0x4204u
#define DART_V24_ERR_SID_ENABLE(i)  (0x4220u + 4u * (i))
#define DART_V2_ERROR_MASK          0x4060u

#define DART2_PTE_VALID             1ULL
#define DART2_PTE_PADDR_MASK        0x0000003FFFFFFC00ULL
#define DART2_PTE_SUBPAGE_END       (0xFFFULL << 40)

/* Type-7 NHI (0x401F00000, NO separate PDF window) */
#define NHI_HOP_COUNT               0x00000u
#define NHI_TX_RING_BASE            0x10000u
#define NHI_RX_RING_BASE            0x80000u
#define NHI_RING_STRIDE             0x04000u
#define NHI_IRQ_STATUS              0xD0000u
#define NHI_IRQ_ENABLE              0xD0010u

#define NHI_RING_DESC_LO            0x00u
#define NHI_RING_DESC_HI            0x04u
#define NHI_RING_PROD_CONS          0x08u
#define NHI_RING_SIZE_REG           0x0Cu
#define NHI_RING_OPTIONS            0x10u
#define NHI_RING_PARAM              0x14u /* TX: credits; RX: SOF[31:16]|EOF[15:0] PDF mask */

#define NHI_OPT_VALID               (1u << 31)
#define NHI_OPT_RAW                 (1u << 30)

#define NHI_DESC_IRQ_EN             (1u << 23) /* RING_DESC_INTERRUPT (0x8 << 20) */
#define NHI_DESC_REQ_STS            (1u << 22) /* RING_DESC_POSTED    (0x4 << 20) */
#define NHI_DESC_COMPLETED          (1u << 21) /* RING_DESC_COMPLETED (0x2 << 20) */
#define NHI_DESC_SOF_SHIFT          16u        /* [19:16] SOF PDF */
#define NHI_DESC_EOF_SHIFT          12u        /* [15:12] EOF PDF */

#define USB4_PDF_READ               1u
#define USB4_PDF_WRITE              2u
#define USB4_PDF_ERROR              3u
#define USB4_PDF_NOTIFY             4u
#define USB4_PDF_EVENT              5u
#define USB4_PDF_XDOMAIN_REQ        6u
#define USB4_PDF_XDOMAIN_RESP       7u

/* Apple VSE cable info bits (common/linux/drivers/thunderbolt/apple.c) */
#define APPLE_CABLE_PRESENT         (1u << 0)
#define APPLE_CABLE_FLIPPED         (1u << 1)
#define APPLE_CABLE_ACTIVE          (1u << 2)
#define APPLE_CABLE_BIDIR_LSRX      (1u << 3)
#define APPLE_CABLE_20_GBPS         (1u << 4)
#define APPLE_CABLE_LEGACY          (1u << 9)
#define APPLE_CABLE_TBT2_3          (1u << 10)

/* USB4 Config Space Registers */
#define ADP_CS_1                    0x01u
#define ADP_CS_2                    0x02u
#define ADP_CS_4                    0x04u
#define ADP_CS_4_LCK                (1u << 31)
#define ADP_CAP_LANE                0x01u
#define ADP_CAP_PCIE                0x04u
#define ADP_CAP_USB3                0x04u

#define TB_TYPE_INACTIVE            0x000000u
#define TB_TYPE_PORT                0x000001u
#define TB_TYPE_NHI                 0x000002u
#define TB_TYPE_PCIE_DOWN           0x100101u
#define TB_TYPE_PCIE_UP             0x100102u
#define TB_TYPE_USB3_DOWN           0x200101u
#define TB_TYPE_USB3_UP             0x200102u

#define LANE_ADP_CS_0               0x00u
#define LANE_ADP_CS_1               0x01u
#define LANE_CS1_TARGET_WIDTH_DUAL  (3u << 4)
#define LANE_CS1_TARGET_WIDTH_MASK  (3u << 4)
#define LANE_CS1_LB                 (1u << 15)
#define LANE_CS1_CUR_SPEED_SHIFT    16u
#define LANE_CS1_CUR_SPEED_MASK     0xFu
#define LANE_CS1_CUR_WIDTH_SHIFT    20u
#define LANE_CS1_CUR_WIDTH_MASK     0x3Fu
#define LANE_CS1_STATE_SHIFT        26u
#define LANE_CS1_STATE_MASK         0xFu /* 2 = CL0 */

/* -------------------------------------------------------------------------
 * MMIO & Timing Helpers
 * ------------------------------------------------------------------------- */

static __inline uint32_t RegRead32(volatile uint8_t *Base, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __inline void RegWrite32(volatile uint8_t *Base, ULONG Off, uint32_t Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

static __inline uint64_t RegRead64(volatile uint8_t *Base, ULONG Off)
{
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(Base + Off));
}

static __inline void RegWrite64(volatile uint8_t *Base, ULONG Off, uint64_t Val)
{
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Base + Off), Val);
}

static void DelayUs(ULONG Us)
{
    if (Us >= 1000 && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER interval;
        interval.QuadPart = -((LONGLONG)Us * 10LL);
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    } else {
        KeStallExecutionProcessor(Us);
    }
}

static uint64_t NowUs(void)
{
    LARGE_INTEGER freq, cnt;
    cnt = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart == 0) {
        return 0;
    }
    return (uint64_t)((cnt.QuadPart * 1000000ULL) / (uint64_t)freq.QuadPart);
}

static BOOLEAN PollReg32(volatile uint8_t *Base, ULONG Off, uint32_t Mask, uint32_t Expect, ULONG TimeoutUs)
{
    ULONG elapsed = 0;
    while (elapsed <= TimeoutUs) {
        if ((RegRead32(Base, Off) & Mask) == Expect) {
            return TRUE;
        }
        ULONG step = (TimeoutUs > 2000 && elapsed >= 500) ? 1000u : 50u;
        DelayUs(step);
        elapsed += step;
    }
    return (RegRead32(Base, Off) & Mask) == Expect;
}

static uint32_t ComputeCrc32(const uint8_t *Data, uint32_t Len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < Len; i++) {
        crc ^= Data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
        }
    }
    return ~crc;
}

/* -------------------------------------------------------------------------
 * 'AUCT' Handoff Validation & Dynamic Tunable Application
 * ------------------------------------------------------------------------- */

static BOOLEAN ValidateHandoff(PAPPLE_USB4_DEVICE_CONTEXT Ctx)
{
    if (!Ctx->HandoffBase || Ctx->HandoffLen < sizeof(AURA_USBC_HANDOFF_HEADER)) {
        return FALSE;
    }
    const AURA_USBC_HANDOFF_HEADER *hdr = (const AURA_USBC_HANDOFF_HEADER *)Ctx->HandoffBase;
    if (hdr->Magic != AURA_USBC_HANDOFF_MAGIC || hdr->Version != AURA_USBC_HANDOFF_VERSION) {
        return FALSE;
    }
    if (hdr->UsedBytes < sizeof(AURA_USBC_HANDOFF_HEADER) || hdr->UsedBytes > Ctx->HandoffLen) {
        return FALSE;
    }
    ULONG secTableEnd = sizeof(AURA_USBC_HANDOFF_HEADER) +
                        hdr->SectionCount * sizeof(AURA_USBC_HANDOFF_SECTION);
    if (secTableEnd > hdr->UsedBytes) {
        return FALSE;
    }

    uint32_t savedCrc = hdr->Crc32;
    uint32_t crc = 0xFFFFFFFFu;
    const uint8_t *bytes = Ctx->HandoffBase;
    const ULONG crcOff = FIELD_OFFSET(AURA_USBC_HANDOFF_HEADER, Crc32);
    for (uint32_t i = 0; i < hdr->UsedBytes; i++) {
        uint8_t byteVal = (i >= crcOff && i < crcOff + 4u) ? 0u : bytes[i];
        crc ^= byteVal;
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
        }
    }
    crc = ~crc;
    if (crc != savedCrc) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "AUCT CRC32 mismatch: got 0x%08x expected 0x%08x\n", crc, savedCrc);
        return FALSE;
    }

    Ctx->Profile = AppleUsb4SelectProfile(hdr->ChipId);
    if (Ctx->Profile == NULL) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "AUCT handoff has unsupported chip=0x%x\n", hdr->ChipId);
        return FALSE;
    }

    Ctx->ChipId = hdr->ChipId;
    Ctx->BoardId = hdr->BoardId;
    Ctx->GuestPortMask = hdr->GuestPortMask;
    Ctx->HandoffSections = hdr->SectionCount;
    Ctx->HandoffValid = TRUE;

    (void)apple_usb4_extract_pcie_policy(Ctx->HandoffBase, (uint32_t)Ctx->HandoffLen,
                                         Ctx->ChipId, &Ctx->PciePolicy,
                                         &Ctx->PciePolicyFromHandoff);
    USB4_LOG(DPFLTR_INFO_LEVEL,
             "PCIe/eGPU policy (%s): iommu=%u rebar=%u dram=0x%llx+0x%llx p0_mmio64=0x%llx+0x%llx\n",
             Ctx->PciePolicyFromHandoff ? "AUCT" : "default",
             (unsigned)Ctx->PciePolicy.IommuMode,
             (unsigned)Ctx->PciePolicy.ResizableBarEnable,
             (unsigned long long)Ctx->PciePolicy.DramBase,
             (unsigned long long)Ctx->PciePolicy.DramSize,
             (unsigned long long)Ctx->PciePolicy.Ports[0].Mmio64Base,
             (unsigned long long)Ctx->PciePolicy.Ports[0].Mmio64Size);
    return TRUE;
}

static ULONG ApplyHandoffSection(
    PAPPLE_USB4_DEVICE_CONTEXT Ctx,
    uint16_t SectionId,
    uint16_t PortIndex,
    volatile uint8_t *TargetBase,
    ULONG TargetLen
)
{
    if (!Ctx->HandoffValid || !TargetBase) {
        return 0;
    }
    const AURA_USBC_HANDOFF_HEADER *hdr = (const AURA_USBC_HANDOFF_HEADER *)Ctx->HandoffBase;
    const AURA_USBC_HANDOFF_SECTION *secs =
        (const AURA_USBC_HANDOFF_SECTION *)(Ctx->HandoffBase + sizeof(AURA_USBC_HANDOFF_HEADER));

    ULONG applied = 0;
    for (uint32_t i = 0; i < hdr->SectionCount; i++) {
        if (secs[i].SectionId != SectionId || secs[i].PortIndex != PortIndex) {
            continue;
        }
        if ((secs[i].Flags & AURA_USBC_SEC_FLAG_RAW) != 0) {
            continue;
        }
        if (secs[i].DataOffset + secs[i].DataSize > hdr->UsedBytes) {
            continue;
        }
        const AURA_USBC_TUNABLE_TRIPLE *triples =
            (const AURA_USBC_TUNABLE_TRIPLE *)(Ctx->HandoffBase + secs[i].DataOffset);
        uint32_t count = secs[i].DataSize / sizeof(AURA_USBC_TUNABLE_TRIPLE);
        for (uint32_t j = 0; j < count; j++) {
            uint32_t off = triples[j].Offset;
            if ((off & 3u) != 0 || off + 4u > TargetLen) {
                continue;
            }
            uint32_t v = RegRead32(TargetBase, off);
            v = (v & ~triples[j].Mask) | (triples[j].Value & triples[j].Mask);
            RegWrite32(TargetBase, off, v);
            applied++;
        }
    }
    return applied;
}

static uint32_t GetHandoffRawSectionSize(
    PAPPLE_USB4_DEVICE_CONTEXT Ctx,
    uint16_t SectionId,
    uint16_t PortIndex
)
{
    if (!Ctx->HandoffValid) {
        return 0;
    }
    const AURA_USBC_HANDOFF_HEADER *hdr = (const AURA_USBC_HANDOFF_HEADER *)Ctx->HandoffBase;
    const AURA_USBC_HANDOFF_SECTION *secs =
        (const AURA_USBC_HANDOFF_SECTION *)(Ctx->HandoffBase + sizeof(AURA_USBC_HANDOFF_HEADER));
    for (uint32_t i = 0; i < hdr->SectionCount; i++) {
        if (secs[i].SectionId == SectionId && secs[i].PortIndex == PortIndex) {
            return secs[i].DataSize;
        }
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Kernel-mode IPC with AppleTypeC.sys (\Device\AppleTypeC)
 * ------------------------------------------------------------------------- */

static NTSTATUS QueryTypecStatus(APPLE_TYPEC_STATUS_RESPONSE *OutStatus)
{
    UNICODE_STRING devName;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hFile = NULL;

    RtlInitUnicodeString(&devName, APPLE_TYPEC_NT_DEVICE_NAME);
    InitializeObjectAttributes(&oa, &devName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = ZwCreateFile(&hFile, GENERIC_READ | GENERIC_WRITE, &oa, &iosb, NULL,
                               FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    RtlZeroMemory(OutStatus, sizeof(*OutStatus));
    st = ZwDeviceIoControlFile(hFile, NULL, NULL, NULL, &iosb,
                               IOCTL_APPLE_TYPEC_GET_STATUS,
                               NULL, 0, OutStatus, sizeof(*OutStatus));
    ZwClose(hFile);
    return st;
}

static NTSTATUS SetTypecPipeTarget(uint32_t PortIndex, uint32_t PipeTarget)
{
    UNICODE_STRING devName;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hFile = NULL;

    RtlInitUnicodeString(&devName, APPLE_TYPEC_NT_DEVICE_NAME);
    InitializeObjectAttributes(&oa, &devName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = ZwCreateFile(&hFile, GENERIC_READ | GENERIC_WRITE, &oa, &iosb, NULL,
                               FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    APPLE_TYPEC_PIPE_REQUEST req;
    req.PortIndex = PortIndex;
    req.PipeTarget = PipeTarget;
    st = ZwDeviceIoControlFile(hFile, NULL, NULL, NULL, &iosb,
                               IOCTL_APPLE_TYPEC_SET_PIPE,
                               &req, sizeof(req), NULL, 0);
    ZwClose(hFile);
    return st;
}

/* -------------------------------------------------------------------------
 * PMGR & T8142 CIO Reset Control
 * ------------------------------------------------------------------------- */

static BOOLEAN PmgrSetState(volatile uint8_t *Base, ULONG Off, uint32_t Target)
{
    uint32_t v = RegRead32(Base, Off);
    /* Clear AUTO_PM_EN (BIT28) and sticky gate bits (BIT8|BIT9) like Aura pmgr.c */
    v = (v & ~(PMGR_PS_TARGET_MASK | (1u << 28) | (1u << 8) | (1u << 9))) |
        (Target & PMGR_PS_TARGET_MASK);
    RegWrite32(Base, Off, v);
    return PollReg32(Base, Off, PMGR_PS_ACTUAL_MASK, (Target << PMGR_PS_ACTUAL_SHIFT) & PMGR_PS_ACTUAL_MASK, 20000);
}

static NTSTATUS AcioPowerUp(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    const APPLE_USB4_SOC_PROFILE *prof = Ctx->Profile;
    uint32_t p = Port->PortIndex;
    ULONG cioOff     = p * 0x10u + prof->PmgrCioSubOff;  /* ATC{p}_CIO */
    ULONG pcieOff    = p * 0x10u + prof->PmgrPcieSubOff; /* ATC{p}_PCIE */
    ULONG cioPcieOff = p * 0x10u + 0x00u;                /* ATC{p}_CIO_PCIE */
    ULONG cioUsbOff  = p * 0x10u + 0x08u;                /* ATC{p}_CIO_USB */

    if (!PmgrSetState(Ctx->PmgrCioBase, cioOff, PMGR_PS_ACTIVE)) {
        return STATUS_IO_TIMEOUT;
    }
    if (!PmgrSetState(Ctx->PmgrCioSubBase, cioPcieOff, PMGR_PS_ACTIVE)) {
        return STATUS_IO_TIMEOUT;
    }
    if (!PmgrSetState(Ctx->PmgrCioSubBase, cioUsbOff, PMGR_PS_ACTIVE)) {
        return STATUS_IO_TIMEOUT;
    }
    (void)PmgrSetState(Ctx->PmgrCioBase, pcieOff, PMGR_PS_ACTIVE);
    Port->Powered = TRUE;
    return STATUS_SUCCESS;
}

static void AcioPowerDown(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->Powered) {
        return;
    }
    const APPLE_USB4_SOC_PROFILE *prof = Ctx->Profile;
    uint32_t p = Port->PortIndex;
    ULONG cioOff     = p * 0x10u + prof->PmgrCioSubOff;
    ULONG cioPcieOff = p * 0x10u + 0x00u;
    ULONG cioUsbOff  = p * 0x10u + 0x08u;

    (void)PmgrSetState(Ctx->PmgrCioSubBase, cioUsbOff, PMGR_PS_OFF);
    (void)PmgrSetState(Ctx->PmgrCioSubBase, cioPcieOff, PMGR_PS_OFF);
    (void)PmgrSetState(Ctx->PmgrCioBase, cioOff, PMGR_PS_OFF);
    Port->CioResetDone = FALSE;
    Port->Powered = FALSE;
}

static NTSTATUS AcioCioResetDeassert(PAPPLE_USB4_DEVICE_CONTEXT Ctx, uint32_t PortIndex)
{
    const APPLE_USB4_SOC_PROFILE *prof = Ctx->Profile;
    uint32_t reqBit  = 1u << (prof->CioReqStride * PortIndex);
    uint32_t busyBit = 1u << (prof->CioBusyBaseBit + prof->CioBusyStride * PortIndex);
    uint32_t preMask = (prof->CioPreBusyMask != 0u) ? prof->CioPreBusyMask : busyBit;

    if (!PollReg32(Ctx->CioResetBase, prof->CioResetReg, preMask, 0, 100000)) {
        if (prof->CioPreBusyMask != 0u) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: CIO reset busy before request (0x%08x)\n",
                     PortIndex, RegRead32(Ctx->CioResetBase, prof->CioResetReg));
            return STATUS_IO_TIMEOUT;
        }
        USB4_LOG(DPFLTR_WARNING_LEVEL, "port%u: CIO reset busy before request (0x%08x)\n",
                 PortIndex, RegRead32(Ctx->CioResetBase, prof->CioResetReg));
    }
    RegWrite32(Ctx->CioResetBase, prof->CioResetReg, reqBit);
    if (!PollReg32(Ctx->CioResetBase, prof->CioResetReg, busyBit, 0, 100000)) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: CIO reset busy timeout (0x%08x)\n",
                 PortIndex, RegRead32(Ctx->CioResetBase, prof->CioResetReg));
        return STATUS_IO_TIMEOUT;
    }
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * ASC v4 Mailbox & RTKit Boot (acio-cpuN)
 * ------------------------------------------------------------------------- */

static BOOLEAN AscSend(PAPPLE_USB4_PORT_STATE Port, uint64_t Msg0, uint32_t Ep)
{
    if (!PollReg32(Port->Mbox, ASC_MBOX_A2I_CONTROL, ASC_MBOX_CTRL_FULL, 0, 200000)) {
        return FALSE;
    }
    RegWrite64(Port->Mbox, ASC_MBOX_A2I_SEND0, Msg0);
    RegWrite64(Port->Mbox, ASC_MBOX_A2I_SEND1, (uint64_t)Ep);
    return TRUE;
}

static BOOLEAN AscRecvNow(PAPPLE_USB4_PORT_STATE Port, uint64_t *OutMsg0, uint32_t *OutEp)
{
    if ((RegRead32(Port->Mbox, ASC_MBOX_I2A_CONTROL) & ASC_MBOX_CTRL_EMPTY) != 0) {
        return FALSE;
    }
    *OutMsg0 = RegRead64(Port->Mbox, ASC_MBOX_I2A_RECV0);
    *OutEp = (uint32_t)(RegRead64(Port->Mbox, ASC_MBOX_I2A_RECV1) & 0xFFu);
    return TRUE;
}

static BOOLEAN AscRecvTimeout(PAPPLE_USB4_PORT_STATE Port, uint64_t *OutMsg0, uint32_t *OutEp, ULONG TimeoutUs)
{
    ULONG elapsed = 0;
    while (elapsed <= TimeoutUs) {
        if (AscRecvNow(Port, OutMsg0, OutEp)) {
            return TRUE;
        }
        ULONG step = (elapsed >= 2000) ? 1000u : 50u;
        DelayUs(step);
        elapsed += step;
    }
    return AscRecvNow(Port, OutMsg0, OutEp);
}

static void RtkitHandleSystemMessage(PAPPLE_USB4_PORT_STATE Port, uint32_t Ep, uint64_t Msg0)
{
    uint32_t mtype = RTKIT_MGMT_TYPE(Msg0);

    if (Ep == RTKIT_EP_SYSLOG) {
        if (mtype == RTKIT_BUF_REQ) {
            uint64_t iova = Msg0 & 0x3FFFFFFFFFFULL;
            if (iova >= ACIO_SRAM_IOVA_BASE && iova < ACIO_SRAM_IOVA_BASE + Port->SramLen) {
                (void)AscSend(Port, Msg0, Ep);
            } else {
                USB4_LOG(DPFLTR_WARNING_LEVEL, "port%u: syslog buf req outside SRAM iova=0x%llx\n",
                         Port->PortIndex, iova);
            }
        } else if (mtype == RTKIT_SYSLOG_INIT || mtype == RTKIT_SYSLOG_LOG) {
            (void)AscSend(Port, Msg0, Ep);
        }
    } else if (Ep == RTKIT_EP_CRASHLOG || Ep == RTKIT_EP_IOREPORT) {
        if (mtype == RTKIT_BUF_REQ) {
            (void)AscSend(Port, Msg0, Ep);
        } else if (Ep == RTKIT_EP_IOREPORT && mtype == 8u) {
            (void)AscSend(Port, Msg0, Ep);
        }
    } else if (Ep == RTKIT_EP_OSLOG) {
        uint32_t osType = (uint32_t)((Msg0 >> 56) & 0xFFu);
        if (osType == 1u) { /* OSLOG_TYPE_BUFFER_REQUEST */
            (void)AscSend(Port, Msg0, Ep);
        } else if (mtype == RTKIT_OSLOG_INIT) {
            uint64_t ack = (Msg0 & ~(0xFFULL << 52)) | RTKIT_MGMT_PREP(RTKIT_OSLOG_ACK);
            (void)AscSend(Port, ack, Ep);
        }
    }
}

static void RtkitDrainMailbox(PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->RtkitActive || !Port->Mbox) {
        return;
    }
    uint64_t m0;
    uint32_t ep;
    for (int i = 0; i < 64 && AscRecvNow(Port, &m0, &ep); i++) {
        if (ep != RTKIT_EP_MGMT) {
            RtkitHandleSystemMessage(Port, ep, m0);
        }
    }
}

static NTSTATUS AcioRtkitBoot(PAPPLE_USB4_PORT_STATE Port)
{
    uint32_t ctrl = RegRead32(Port->Mbox, ASC_MBOX_I2A_CONTROL);
    RegWrite32(Port->Mbox, ASC_MBOX_I2A_CONTROL, ctrl | ASC_MBOX_CTRL_ENABLE);
    ctrl = RegRead32(Port->Mbox, ASC_MBOX_A2I_CONTROL);
    RegWrite32(Port->Mbox, ASC_MBOX_A2I_CONTROL, ctrl | ASC_MBOX_CTRL_ENABLE);

    /* Kick IOP with RTKIT_PWR_INIT (0x220) */
    if (!AscSend(Port, RTKIT_MGMT_PREP(RTKIT_MSG_IOP_PWR_STATE) | RTKIT_PWR_INIT, RTKIT_EP_MGMT)) {
        return STATUS_IO_TIMEOUT;
    }

    /* Wait for HELLO */
    uint64_t m0 = 0;
    uint32_t ep = 0;
    uint32_t gotHello = 0;
    for (int tries = 0; tries < 32; tries++) {
        if (!AscRecvTimeout(Port, &m0, &ep, 1000000)) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: RTKit HELLO timeout\n", Port->PortIndex);
            return STATUS_IO_TIMEOUT;
        }
        if (ep == RTKIT_EP_MGMT && RTKIT_MGMT_TYPE(m0) == RTKIT_MSG_HELLO) {
            gotHello = 1;
            break;
        }
    }
    if (!gotHello) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    uint32_t minVer = (uint32_t)(m0 & 0xFFFFu);
    uint32_t maxVer = (uint32_t)((m0 >> 16) & 0xFFFFu);
    uint32_t wantVer = (maxVer < 12u) ? maxVer : 12u;
    if (wantVer < 11u || minVer > 12u) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: unsupported RTKit versions [%u,%u]\n",
                 Port->PortIndex, minVer, maxVer);
        return STATUS_NOT_SUPPORTED;
    }
    Port->RtkitVersion = wantVer;

    uint64_t ack = RTKIT_MGMT_PREP(RTKIT_MSG_HELLO_ACK) |
                   ((uint64_t)wantVer << 16) | (uint64_t)wantVer;
    if (!AscSend(Port, ack, RTKIT_EP_MGMT)) {
        return STATUS_IO_TIMEOUT;
    }

    /* Receive EPMAP */
    uint32_t sysMask = 0;
    BOOLEAN gotEpmap = FALSE;
    for (int tries = 0; tries < 16 && !gotEpmap; tries++) {
        if (!AscRecvTimeout(Port, &m0, &ep, 1000000)) {
            return STATUS_IO_TIMEOUT;
        }
        if (ep != RTKIT_EP_MGMT || RTKIT_MGMT_TYPE(m0) != RTKIT_MSG_EPMAP) {
            continue;
        }
        uint32_t base = (uint32_t)((m0 >> 32) & 0x7u);
        uint32_t bitmap = (uint32_t)(m0 & 0xFFFFFFFFu);
        if (base == 0) {
            sysMask |= bitmap;
        }
        if ((m0 & RTKIT_EPMAP_DONE) != 0) {
            gotEpmap = TRUE;
        }
        uint64_t reply = RTKIT_MGMT_PREP(RTKIT_MSG_EPMAP) |
                         ((uint64_t)base << 32) |
                         (gotEpmap ? RTKIT_EPMAP_DONE : RTKIT_EPMAP_REPLY_MORE);
        if (!AscSend(Port, reply, RTKIT_EP_MGMT)) {
            return STATUS_IO_TIMEOUT;
        }
    }
    if (!gotEpmap) {
        return STATUS_IO_TIMEOUT;
    }

    /* Start system endpoints advertised in EPMAP */
    static const uint32_t sysEps[] = {
        RTKIT_EP_DEBUG, RTKIT_EP_CRASHLOG, RTKIT_EP_SYSLOG, RTKIT_EP_IOREPORT, RTKIT_EP_OSLOG
    };
    for (ULONG i = 0; i < ARRAYSIZE(sysEps); i++) {
        if ((sysMask & (1u << sysEps[i])) != 0) {
            uint64_t startMsg = RTKIT_MGMT_PREP(RTKIT_MSG_START_EP) |
                                ((uint64_t)sysEps[i] << 32) | RTKIT_START_EP_FLAG;
            if (!AscSend(Port, startMsg, RTKIT_EP_MGMT)) {
                return STATUS_IO_TIMEOUT;
            }
        }
    }

    /* Wait for IOP_PWR_ACK == RTKIT_PWR_ON (0x20), servicing system buffer requests */
    BOOLEAN iopReady = FALSE;
    uint64_t deadline = NowUs() + 2000000ULL;
    while (NowUs() < deadline) {
        if (!AscRecvTimeout(Port, &m0, &ep, 50000)) {
            continue;
        }
        if (ep == RTKIT_EP_MGMT) {
            uint32_t mt = RTKIT_MGMT_TYPE(m0);
            if (mt == RTKIT_MSG_IOP_PWR_ACK && (m0 & 0xFFFFu) == RTKIT_PWR_ON) {
                iopReady = TRUE;
                break;
            }
        } else {
            RtkitHandleSystemMessage(Port, ep, m0);
        }
    }
    if (!iopReady) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: RTKit IOP power-on timeout\n", Port->PortIndex);
        return STATUS_IO_TIMEOUT;
    }

    /* Send AP_PWR_STATE = ON (enables firmware syslog & completes boot) */
    (void)AscSend(Port, RTKIT_MGMT_PREP(RTKIT_MSG_AP_PWR_STATE) | RTKIT_PWR_ON, RTKIT_EP_MGMT);
    deadline = NowUs() + 200000ULL;
    while (NowUs() < deadline) {
        if (!AscRecvTimeout(Port, &m0, &ep, 20000)) {
            break;
        }
        if (ep == RTKIT_EP_MGMT && RTKIT_MGMT_TYPE(m0) == RTKIT_MSG_AP_PWR_STATE) {
            break;
        }
        if (ep != RTKIT_EP_MGMT) {
            RtkitHandleSystemMessage(Port, ep, m0);
        }
    }

    Port->RtkitActive = TRUE;
    USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: RTKit v%u booted cleanly (sysMask=0x%x)\n",
             Port->PortIndex, Port->RtkitVersion, sysMask);
    return STATUS_SUCCESS;
}

static void AcioRtkitShutdown(PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->RtkitActive || !Port->Mbox) {
        return;
    }
    (void)AscSend(Port, RTKIT_MGMT_PREP(RTKIT_MSG_IOP_PWR_STATE) | RTKIT_PWR_OFF, RTKIT_EP_MGMT);
    DelayUs(5000);
    Port->RtkitActive = FALSE;
}

/* -------------------------------------------------------------------------
 * Apple DART v2.4 (dart,t8110) IOMMU for NHI Ring DMA
 * ------------------------------------------------------------------------- */

static NTSTATUS AcioDartAllocate(PAPPLE_USB4_PORT_STATE Port)
{
    if (Port->Dart.Allocated) {
        return STATUS_SUCCESS;
    }

    /* Windows ARM64 PAGE_SIZE is 4 KiB, whereas Apple DART requires strict 16 KiB (0x4000)
     * physical alignment for TTBR, L1/L2/L3 tables, and mapped DMA pages. Allocate one
     * contiguous block with 16 KiB padding and align UP to 0x4000. */
    const SIZE_T totalPages = 3u + USB4_DMA_POOL_PAGES;
    const SIZE_T allocBytes = (totalPages + 1u) * USB4_DART_PAGE_SIZE;
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = 0x3FFFFFFFFFFLL; /* 42-bit PA limit */
    boundary.QuadPart = 0;

    void *raw = MmAllocateContiguousMemorySpecifyCache(allocBytes, low, high, boundary, MmCached);
    if (!raw) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(raw, allocBytes);

    PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
    uint64_t alignedPa = ((uint64_t)rawPa.QuadPart + (USB4_DART_PAGE_SIZE - 1ULL)) &
                         ~((uint64_t)USB4_DART_PAGE_SIZE - 1ULL);
    SIZE_T delta = (SIZE_T)(alignedPa - (uint64_t)rawPa.QuadPart);
    uint8_t *baseVa = (uint8_t *)raw + delta;

    Port->Dart.RawAlloc = raw;
    Port->Dart.L1Virt = (uint64_t *)(baseVa + 0u * USB4_DART_PAGE_SIZE);
    Port->Dart.L1Phys.QuadPart = (LONGLONG)(alignedPa + 0ULL * USB4_DART_PAGE_SIZE);
    Port->Dart.L2Virt = (uint64_t *)(baseVa + 1u * USB4_DART_PAGE_SIZE);
    Port->Dart.L2Phys.QuadPart = (LONGLONG)(alignedPa + 1ULL * USB4_DART_PAGE_SIZE);
    Port->Dart.L3Virt = (uint64_t *)(baseVa + 2u * USB4_DART_PAGE_SIZE);
    Port->Dart.L3Phys.QuadPart = (LONGLONG)(alignedPa + 2ULL * USB4_DART_PAGE_SIZE);
    Port->Dart.DmaPoolVirt = baseVa + 3u * USB4_DART_PAGE_SIZE;
    Port->Dart.DmaPoolPhys.QuadPart = (LONGLONG)(alignedPa + 3ULL * USB4_DART_PAGE_SIZE);

    /* Partition 64 KiB DMA pool:
     *   +0x0000: TX ring descriptors (16 * 16B = 256B)
     *   +0x1000: RX ring descriptors (17 * 16B = 272B)
     *   +0x4000: TX frame buffers (16 * 256B = 4 KiB)
     *   +0x8000: RX frame buffers (17 * 256B = 4.25 KiB)
     */
    Port->TxRing     = (USB4_NHI_DESC *)(Port->Dart.DmaPoolVirt + 0x0000u);
    Port->TxRingIova = USB4_DMA_IOVA_BASE + 0x0000ULL;
    Port->RxRing     = (USB4_NHI_DESC *)(Port->Dart.DmaPoolVirt + 0x1000u);
    Port->RxRingIova = USB4_DMA_IOVA_BASE + 0x1000ULL;
    Port->TxBufs     = Port->Dart.DmaPoolVirt + 0x4000u;
    Port->TxBufsIova = USB4_DMA_IOVA_BASE + 0x4000ULL;
    Port->RxBufs     = Port->Dart.DmaPoolVirt + 0x8000u;
    Port->RxBufsIova = USB4_DMA_IOVA_BASE + 0x8000ULL;

    Port->Dart.Allocated = TRUE;
    return STATUS_SUCCESS;
}

static void AcioDartFree(PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->Dart.Allocated) {
        return;
    }
    if (Port->Dart.RawAlloc) {
        MmFreeContiguousMemory(Port->Dart.RawAlloc);
        Port->Dart.RawAlloc = NULL;
    }
    Port->Dart.L1Virt = NULL;
    Port->Dart.L2Virt = NULL;
    Port->Dart.L3Virt = NULL;
    Port->Dart.DmaPoolVirt = NULL;
    Port->Dart.Allocated = FALSE;
}

/* -------------------------------------------------------------------------
 * Thunderbolt PCIe IOMMU (dart-apciec) Slab Pool & eGPU ReBAR Bring-Up
 * ------------------------------------------------------------------------- */

typedef struct _USB4_MMIO_WINDOW_CTX {
    volatile uint8_t *Base;
    ULONG             Len;
} USB4_MMIO_WINDOW_CTX;

static uint32_t KernelMmioRead32(void *Ctx, uint32_t Offset)
{
    const USB4_MMIO_WINDOW_CTX *w = (const USB4_MMIO_WINDOW_CTX *)Ctx;
    if (!w || !w->Base || Offset + 4u > w->Len) {
        return 0xFFFFFFFFu;
    }
    return RegRead32(w->Base, Offset);
}

static void KernelMmioWrite32(void *Ctx, uint32_t Offset, uint32_t Value)
{
    const USB4_MMIO_WINDOW_CTX *w = (const USB4_MMIO_WINDOW_CTX *)Ctx;
    if (!w || !w->Base || Offset + 4u > w->Len) {
        return;
    }
    RegWrite32(w->Base, Offset, Value);
}

static int DartPoolAllocTable(void *Ctx, uint64_t **OutVa, uint64_t *OutPa)
{
    APPLE_USB4_DART_SLAB_POOL *pool = (APPLE_USB4_DART_SLAB_POOL *)Ctx;
    if (!pool || !OutVa || !OutPa) {
        return -1;
    }

    APPLE_USB4_DART_SLAB *slab = NULL;
    if (pool->SlabCount > 0u) {
        APPLE_USB4_DART_SLAB *tail = &pool->Slabs[pool->SlabCount - 1u];
        if (tail->UsedTables < tail->TotalTables) {
            slab = tail;
        }
    }

    if (!slab) {
        if (pool->SlabCount >= APPLE_USB4_DART_MAX_SLABS) {
            return -1;
        }
        static const uint32_t kTryCounts[] = { APPLE_USB4_DART_SLAB_TABLES, 16u, 1u };
        PHYSICAL_ADDRESS low, high, boundary;
        low.QuadPart = 0;
        high.QuadPart = 0x3FFFFFFFFFFLL; /* 42-bit Apple DART2 PA limit */
        boundary.QuadPart = 0;

        void    *raw = NULL;
        uint32_t numTables = 0u;
        for (ULONG k = 0; k < ARRAYSIZE(kTryCounts); k++) {
            SIZE_T bytes = ((SIZE_T)kTryCounts[k] + 1u) * (SIZE_T)USB4_DART_APCIEC_PAGE_SIZE;
            /* Normal Non-Cacheable (MmWriteCombined) guarantees hardware DART table
             * walks immediately observe every PTE without CPU cache-clean races. */
            raw = MmAllocateContiguousMemorySpecifyCache(bytes, low, high, boundary, MmWriteCombined);
            if (raw) {
                numTables = kTryCounts[k];
                RtlZeroMemory(raw, bytes);
                break;
            }
        }
        if (!raw || numTables == 0u) {
            return -1;
        }

        PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
        uint64_t alignedPa = ((uint64_t)rawPa.QuadPart + USB4_DART_APCIEC_PAGE_MASK) &
                             ~USB4_DART_APCIEC_PAGE_MASK;
        SIZE_T delta = (SIZE_T)(alignedPa - (uint64_t)rawPa.QuadPart);

        slab = &pool->Slabs[pool->SlabCount++];
        slab->RawAlloc    = raw;
        slab->AlignedVa   = (uint8_t *)raw + delta;
        slab->AlignedPa   = alignedPa;
        slab->TotalTables = numTables;
        slab->UsedTables  = 0u;
    }

    uint32_t idx = slab->UsedTables++;
    *OutVa = (uint64_t *)(slab->AlignedVa + (SIZE_T)idx * (SIZE_T)USB4_DART_APCIEC_PAGE_SIZE);
    *OutPa = slab->AlignedPa + (uint64_t)idx * USB4_DART_APCIEC_PAGE_SIZE;
    return 0;
}

static uint64_t *DartPoolPaToVa(void *Ctx, uint64_t Pa)
{
    APPLE_USB4_DART_SLAB_POOL *pool = (APPLE_USB4_DART_SLAB_POOL *)Ctx;
    if (!pool) {
        return NULL;
    }
    for (uint32_t i = 0; i < pool->SlabCount; i++) {
        APPLE_USB4_DART_SLAB *s = &pool->Slabs[i];
        uint64_t span = (uint64_t)s->TotalTables * USB4_DART_APCIEC_PAGE_SIZE;
        if (Pa >= s->AlignedPa && Pa < s->AlignedPa + span) {
            return (uint64_t *)(s->AlignedVa + (SIZE_T)(Pa - s->AlignedPa));
        }
    }
    return NULL;
}

static void DartPoolFlushCache(void *Ctx, void *Va, size_t Size)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(Va);
    UNREFERENCED_PARAMETER(Size);
    KeMemoryBarrier();
}

static void DartSlabPoolFreeAll(APPLE_USB4_DART_SLAB_POOL *Pool)
{
    if (!Pool) {
        return;
    }
    for (uint32_t i = 0; i < Pool->SlabCount; i++) {
        if (Pool->Slabs[i].RawAlloc) {
            MmFreeContiguousMemory(Pool->Slabs[i].RawAlloc);
            Pool->Slabs[i].RawAlloc = NULL;
        }
    }
    RtlZeroMemory(Pool, sizeof(*Pool));
}

static void AcioPcieBringUp(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    if (Port->ApciecIntr2Axi != NULL) {
        /* T6031 PCIe-C requires pulsing Intr2AXI bridge open before accessing DART/ECAM */
        RegWrite32(Port->ApciecIntr2Axi, APCIEC_INTR2AXI_CTRL, APCIEC_INTR2AXI_ENABLE);
        KeMemoryBarrier();
    }

    /* Apply live iBoot ADT tunables for APCIEC fabric & dart-apciec */
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_RC, (uint16_t)Port->PortIndex,
                              Port->ApciecRc, Port->ApciecRcLen);
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_FABRIC, (uint16_t)Port->PortIndex,
                              Port->ApciecFabric, Port->ApciecFabricLen);
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_DEBUG, (uint16_t)Port->PortIndex,
                              Port->ApciecDebug, Port->ApciecDebugLen);
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_PORT0_CFG, (uint16_t)Port->PortIndex,
                              Port->ApciecPort0, Port->ApciecPort0Len);
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_DART_APCIEC, (uint16_t)Port->PortIndex,
                              Port->DartApciec, Port->DartApciecLen);

    /* Configure dart-apciec Thunderbolt PCIe IOMMU per UEFI TbtIommuMode policy */
    if (Port->DartApciec != NULL && Port->DartApciecLen >= 0x1800u) {
        static const APPLE_USB4_DART_TABLE_OPS kTableOps = {
            DartPoolAllocTable,
            DartPoolPaToVa,
            DartPoolFlushCache,
        };
        static const APPLE_USB4_MMIO_OPS kMmioOps = {
            KernelMmioRead32,
            KernelMmioWrite32,
        };

        uint8_t reqMode = Ctx->PciePolicy.IommuMode;
        uint32_t p3 = RegRead32(Port->DartApciec, USB4_DART_REG_PARAMS3);
        uint8_t vaWidth = (uint8_t)((p3 >> 16) & 0x3Fu);
        uint8_t paWidth = (uint8_t)((p3 >> 24) & 0x3Fu);
        if (vaWidth == 0u) vaWidth = 42u;
        if (paWidth == 0u) paWidth = 42u;

        if ((reqMode == AURA_USB4_IOMMU_IDENTITY || reqMode == AURA_USB4_IOMMU_BYPASS) &&
            !Ctx->SharedIdentityReady) {
            uint64_t dramBase = Ctx->PciePolicy.DramBase;
            uint64_t dramSize = Ctx->PciePolicy.DramSize;
            if (dramBase == 0ULL) dramBase = 0x0000010000000000ULL;
            if (dramSize == 0ULL) dramSize = 0x0000000400000000ULL; /* 16 GiB safe fallback */
            if (apple_usb4_dart_build_identity_domain(&kTableOps, &Ctx->DartPool,
                                                      dramBase, dramSize, paWidth, vaWidth,
                                                      &Ctx->SharedIdentityDomain) == USB4_PCIE_OK) {
                Ctx->SharedIdentityReady = TRUE;
                USB4_LOG(DPFLTR_INFO_LEVEL,
                         "dart-apciec shared %u-level identity map built (root=0x%llx tables=%u pages=%llu)\n",
                         Ctx->SharedIdentityDomain.FourLevel ? 4u : 3u,
                         (unsigned long long)Ctx->SharedIdentityDomain.RootPa,
                         Ctx->SharedIdentityDomain.TablesAllocated,
                         (unsigned long long)Ctx->SharedIdentityDomain.MappedPages);
            } else {
                USB4_LOG(DPFLTR_ERROR_LEVEL, "dart-apciec identity map allocation failed!\n");
            }
        }

        if (reqMode == AURA_USB4_IOMMU_STRICT && !Port->DartApciecStrictReady) {
            uint8_t fourLevel = (vaWidth > 36u) ? 1u : 0u;
            if (apple_usb4_dart_init_strict_domain(&kTableOps, &Ctx->DartPool,
                                                   fourLevel, paWidth, vaWidth,
                                                   &Port->DartApciecStrictDomain) == USB4_PCIE_OK) {
                Port->DartApciecStrictReady = TRUE;
            }
        }

        USB4_MMIO_WINDOW_CTX dartCtx = { Port->DartApciec, Port->DartApciecLen };
        int drc = apple_usb4_dart_apciec_configure(
                      &kMmioOps, &dartCtx, (uint32_t)Port->DartApciecLen, reqMode,
                      Ctx->SharedIdentityReady ? &Ctx->SharedIdentityDomain : NULL,
                      Port->DartApciecStrictReady ? &Port->DartApciecStrictDomain : NULL,
                      &Port->DartApciecState);
        USB4_LOG(DPFLTR_INFO_LEVEL,
                 "port%u: dart-apciec IOMMU rc=%d req=%u active=%u on=%u fb=%u %uL sids=%u mapped=%lluMiB\n",
                 Port->PortIndex, drc,
                 (unsigned)Port->DartApciecState.RequestedMode,
                 (unsigned)Port->DartApciecState.ActiveMode,
                 (unsigned)Port->DartApciecState.Active,
                 (unsigned)Port->DartApciecState.BypassFallback,
                 Port->DartApciecState.FourLevel ? 4u : 3u,
                 Port->DartApciecState.NumSids,
                 (unsigned long long)Port->DartApciecState.MappedMiB);
    }

    /* Enumerate PCIe ECAM, identify Thunderbolt eGPUs (Class 0x03), and negotiate ReBAR (Cap 0x0015) */
    if (Port->ApciecEcam != NULL && Port->ApciecEcamLen >= 0x100000u) {
        static const APPLE_USB4_MMIO_OPS kEcamOps = {
            KernelMmioRead32,
            KernelMmioWrite32,
        };
        USB4_MMIO_WINDOW_CTX ecamCtx = { Port->ApciecEcam, Port->ApciecEcamLen };
        const AURA_USB4_PORT_PCI_WINDOWS *pwin =
            (Port->PortIndex < AURA_USB4_MAX_POLICY_PORTS)
                ? &Ctx->PciePolicy.Ports[Port->PortIndex]
                : NULL;

        (void)apple_usb4_pcie_enumerate_and_configure(
                  &kEcamOps, &ecamCtx, (uint32_t)Port->ApciecEcamLen,
                  pwin, Ctx->PciePolicy.ResizableBarEnable, &Port->PcieEnum);
        Port->PcieRootId       = Port->PcieEnum.RootId;
        Port->PcieDownstreamId = Port->PcieEnum.DownstreamId;
        Port->PcieLinkUp       = Port->PcieEnum.LinkUp;

        if (Port->PcieEnum.EgpuPresent) {
            USB4_LOG(DPFLTR_INFO_LEVEL,
                     "port%u: Thunderbolt eGPU %04x:%04x (bdf=%02x:%02x.%u class=0x%06x) ReBAR(pol=%u cap=%u active=%u BAR%u=%uMiB/max=%uMiB @0x%llx)\n",
                     Port->PortIndex,
                     (unsigned)Port->PcieEnum.EgpuVendorId,
                     (unsigned)Port->PcieEnum.EgpuDeviceId,
                     (unsigned)((Port->PcieEnum.EgpuBdf >> 8) & 0xFFu),
                     (unsigned)((Port->PcieEnum.EgpuBdf >> 3) & 0x1Fu),
                     (unsigned)(Port->PcieEnum.EgpuBdf & 0x7u),
                     Port->PcieEnum.EgpuClassCode,
                     (unsigned)Port->PcieEnum.RebarPolicyEnabled,
                     (unsigned)Port->PcieEnum.EgpuRebarSupported,
                     (unsigned)Port->PcieEnum.EgpuRebarActive,
                     (unsigned)Port->PcieEnum.EgpuRebarBarIndex,
                     Port->PcieEnum.EgpuRebarBarSizeMiB,
                     Port->PcieEnum.EgpuRebarMaxSupportedMiB,
                     (unsigned long long)Port->PcieEnum.EgpuVramBarBase);
        }
    }
}

static void AcioDartFlushAll(volatile uint8_t *DartBase, uint32_t VerMaj, uint32_t VerMin)
{
    BOOLEAN isV22 = (VerMaj > 2u || (VerMaj == 2u && VerMin >= 2u)) ? TRUE : FALSE;
    uint32_t params2 = RegRead32(DartBase, DART_PARAMS2);
    if (isV22 && (params2 & DART_PARAMS2_CTC) != 0) {
        RegWrite32(DartBase, DART_CTC_FLUSH, 1u);
    }
    uint32_t cmd = isV22 ? (DART_TLB_CMD_V2 | DART_TLB_CMD_STT | DART_TLB_CMD_FLUSH_ALL)
                         : DART_TLB_CMD_FLUSH_ALL;
    RegWrite32(DartBase, DART_TLB_CMD, cmd);
    (void)PollReg32(DartBase, DART_TLB_CMD, DART_TLB_CMD_BUSY, 0, 50000);
    if (isV22) {
        (void)PollReg32(DartBase, DART_TLB_BUSY2, 1u, 0, 50000);
    }
}

static NTSTATUS AcioDartStart(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    NTSTATUS st = AcioDartAllocate(Port);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_DART_ACIO, (uint16_t)Port->PortIndex,
                              Port->DartAcio, Port->DartAcioLen);

    uint32_t p3 = RegRead32(Port->DartAcio, DART_PARAMS3);
    uint32_t p4 = RegRead32(Port->DartAcio, DART_PARAMS4);
    uint32_t vaWidth = (p3 >> 16) & 0x3Fu;
    uint32_t numSids = p4 & 0x1FFu;
    if (numSids == 0 || numSids > 64u) {
        numSids = 28u;
    }

    BOOLEAN fourLevel = (vaWidth > 36u) ? TRUE : FALSE;
    Port->Dart.FourLevel = fourLevel;

    /* Build APPLE_DART2 16 KiB page tables mapping USB4_DMA_IOVA_BASE .. +64 KiB */
    RtlZeroMemory(Port->Dart.L1Virt, USB4_DART_PAGE_SIZE);
    RtlZeroMemory(Port->Dart.L2Virt, USB4_DART_PAGE_SIZE);
    RtlZeroMemory(Port->Dart.L3Virt, USB4_DART_PAGE_SIZE);

    uint64_t l2Pte = (((uint64_t)Port->Dart.L2Phys.QuadPart >> 4) & DART2_PTE_PADDR_MASK) | DART2_PTE_VALID;
    uint64_t l3Pte = (((uint64_t)Port->Dart.L3Phys.QuadPart >> 4) & DART2_PTE_PADDR_MASK) | DART2_PTE_VALID;

    uint32_t l1Idx = (uint32_t)((USB4_DMA_IOVA_BASE >> 36) & 0x7FFu);
    uint32_t l2Idx = (uint32_t)((USB4_DMA_IOVA_BASE >> 25) & 0x7FFu);
    uint32_t l3Base = (uint32_t)((USB4_DMA_IOVA_BASE >> 14) & 0x7FFu);

    Port->Dart.L1Virt[l1Idx] = l2Pte;
    Port->Dart.L2Virt[l2Idx] = l3Pte;
    for (uint32_t pg = 0; pg < USB4_DMA_POOL_PAGES; pg++) {
        uint64_t pa = (uint64_t)Port->Dart.DmaPoolPhys.QuadPart + (uint64_t)pg * USB4_DART_PAGE_SIZE;
        Port->Dart.L3Virt[l3Base + pg] =
            ((pa >> 4) & DART2_PTE_PADDR_MASK) | DART2_PTE_SUBPAGE_END | DART2_PTE_VALID;
    }
    KeMemoryBarrier();

    uint64_t rootPa = fourLevel ? (uint64_t)Port->Dart.L1Phys.QuadPart : (uint64_t)Port->Dart.L2Phys.QuadPart;
    uint32_t ttbrVal = (uint32_t)(((rootPa >> 14) << 2) | DART_TTBR_VALID);
    uint32_t tcrTrans = DART_TCR_TRANSLATE | (fourLevel ? DART_TCR_FOUR_LEVEL : 0u);

    /* Unprotect TTBR/TCR, disable all streams first, program SIDs 0..11, 16..27 & bypass 15 */
    RegWrite32(Port->DartAcio, DART_UNPROTECT, 1u);
    RegWrite32(Port->DartAcio, DART_DISABLE_STREAMS, 0xFFFFFFFFu);

    uint32_t sidMask = (1u << 15);
    for (uint32_t sid = 0; sid < numSids; sid++) {
        if (sid == 15u) {
            RegWrite32(Port->DartAcio, DART_TTBR(sid), 0u);
            RegWrite32(Port->DartAcio, DART_TCR(sid), DART_TCR_BYPASS_DART | DART_TCR_BYPASS_DAPF);
        } else if (sid < 12u || (sid >= 16u && sid < 28u)) {
            RegWrite32(Port->DartAcio, DART_TTBR(sid), ttbrVal);
            RegWrite32(Port->DartAcio, DART_TCR(sid), tcrTrans);
            sidMask |= (1u << sid);
        } else {
            RegWrite32(Port->DartAcio, DART_TTBR(sid), 0u);
            RegWrite32(Port->DartAcio, DART_TCR(sid), 0u);
        }
    }

    uint32_t verMaj = (p3 >> 8) & 0xFFu;
    uint32_t verMin = p3 & 0xFFu;
    Port->DartIsV24 = ((verMaj > 2u || (verMaj == 2u && verMin >= 4u)) &&
                       Port->DartAcioLen >= 0x4300u) ? TRUE : FALSE;

    RegWrite32(Port->DartAcio, DART_ENABLE_STREAMS, sidMask);
    AcioDartFlushAll(Port->DartAcio, verMaj, verMin);

    /* Clear any stale error status (keep IRQs masked while polled; faults are read in PollAllPorts).
     * Never touch +0x4200/+0x4204 on DART v2.0 (0x4000 MMIO aperture). */
    if (Port->DartIsV24) {
        RegWrite32(Port->DartAcio, DART_V24_ERR_IRQ_ENABLE, 0u);
        RegWrite32(Port->DartAcio, DART_V24_ERR_IRQ_STATUS, 0xFFFFFFFFu);
    } else {
        uint32_t err0 = RegRead32(Port->DartAcio, DART_T8110_ERROR);
        if ((err0 & DART_T8110_ERROR_FLAG) != 0) {
            RegWrite32(Port->DartAcio, DART_T8110_ERROR, err0);
        }
    }

    Port->LastDartP1 = RegRead32(Port->DartAcio, DART_PARAMS1);
    Port->LastDartP2 = RegRead32(Port->DartAcio, DART_PARAMS2);
    Port->LastDartP3 = p3;
    Port->DartActive = TRUE;
    USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: DART v%u.%u ready (va=%u levels=%u sids=%u mask=0x%08x ttbr=0x%08x)\n",
             Port->PortIndex, verMaj, verMin, vaWidth, fourLevel ? 4u : 3u, numSids, sidMask, ttbrVal);
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * Type-7 NHI Control Ring 0 Transport
 * ------------------------------------------------------------------------- */

static NTSTATUS AcioNhiStart(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_ACIO_NHI, (uint16_t)Port->PortIndex,
                              Port->Nhi, Port->NhiLen);

    uint32_t hopCount = RegRead32(Port->Nhi, NHI_HOP_COUNT) & 0x3FFu;
    if (hopCount == 0 || hopCount > 16u) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: invalid NHI hop_count=%u\n", Port->PortIndex, hopCount);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Port->HopCount = hopCount;

    RtlZeroMemory(Port->TxRing, USB4_TX_RING_ENTRIES * sizeof(USB4_NHI_DESC));
    RtlZeroMemory(Port->RxRing, USB4_RX_RING_ENTRIES * sizeof(USB4_NHI_DESC));
    Port->TxProd = 0;
    Port->RxCons = 0;
    Port->RxProd = USB4_RX_RING_ENTRIES - 1u;

    /* Pre-post all RX descriptors (leaving 1 slot gap between prod & cons) */
    for (uint32_t i = 0; i < USB4_RX_RING_ENTRIES; i++) {
        Port->RxRing[i].Address = Port->RxBufsIova + (uint64_t)i * USB4_FRAME_STRIDE;
        Port->RxRing[i].Metadata = NHI_DESC_REQ_STS | NHI_DESC_IRQ_EN;
        Port->RxRing[i].Reserved = 0;
    }
    KeMemoryBarrier();

    /* Configure TX Ring 0 */
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_OPTIONS, 0u);
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_DESC_LO, (uint32_t)(Port->TxRingIova & 0xFFFFFFFFULL));
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_DESC_HI, (uint32_t)(Port->TxRingIova >> 32));
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_SIZE_REG, USB4_TX_RING_ENTRIES);
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_PROD_CONS, 0u);
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_PARAM, 2u); /* Control ring 0 credits = 2 */
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_OPTIONS, NHI_OPT_VALID | NHI_OPT_RAW);

    /* Configure RX Ring 0 (Type 7 keeps SOF/EOF PDF masks inside RX ring +0x14 only;
     * ACIO v1 on T6031 also requires writing sof_eof_mask to pdf_base + hop * 0x4000). */
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_OPTIONS, 0u);
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_DESC_LO, (uint32_t)(Port->RxRingIova & 0xFFFFFFFFULL));
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_DESC_HI, (uint32_t)(Port->RxRingIova >> 32));
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_SIZE_REG,
               ((uint32_t)USB4_FRAME_STRIDE << 16) | USB4_RX_RING_ENTRIES);
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_PARAM, 0xFFFFFFFFu);
    if (Port->Pdf != NULL && Port->PdfLen >= 4u) {
        RegWrite32(Port->Pdf, 0u, 0xFFFFFFFFu);
    }
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_OPTIONS, NHI_OPT_VALID | NHI_OPT_RAW);
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_PROD_CONS, Port->RxProd & 0xFFFFu);

    /* Clear any pending NHI IRQ status; keep IRQs masked while control ring 0 runs polled */
    RegWrite32(Port->Nhi, NHI_IRQ_STATUS, 0xFFFFFFFFu);
    RegWrite32(Port->Nhi, NHI_IRQ_ENABLE, 0u);

    Port->NhiActive = TRUE;
    USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: Type-7 NHI ring 0 started (hops=%u)\n", Port->PortIndex, hopCount);
    return STATUS_SUCCESS;
}

static void AcioNhiStop(PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->NhiActive || !Port->Nhi) {
        return;
    }
    RegWrite32(Port->Nhi, NHI_IRQ_ENABLE, 0u);
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_OPTIONS, 0u);
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_OPTIONS, 0u);
    Port->NhiActive = FALSE;
}

static NTSTATUS NhiTxSubmit(PAPPLE_USB4_PORT_STATE Port, uint8_t Pdf, const uint8_t *Data, uint32_t Len)
{
    if (!Port->NhiActive || Len == 0 || Len > USB4_FRAME_STRIDE) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t idx = Port->TxProd;
    uint8_t *buf = Port->TxBufs + idx * USB4_FRAME_STRIDE;
    RtlCopyMemory(buf, Data, Len);

    Port->TxRing[idx].Address = Port->TxBufsIova + (uint64_t)idx * USB4_FRAME_STRIDE;
    Port->TxRing[idx].Metadata = (Len & 0xFFFu) |
                                 (((uint32_t)Pdf & 0xFu) << NHI_DESC_EOF_SHIFT) |
                                 (((uint32_t)Pdf & 0xFu) << NHI_DESC_SOF_SHIFT) |
                                 NHI_DESC_REQ_STS | NHI_DESC_IRQ_EN;
    Port->TxRing[idx].Reserved = 0;
    KeMemoryBarrier();

    Port->TxProd = (idx + 1u) % USB4_TX_RING_ENTRIES;
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_PROD_CONS, Port->TxProd << 16);
    Port->TxPackets++;

    /* Wait for TX descriptor completion */
    for (ULONG t = 0; t < 2000; t++) {
        if ((Port->TxRing[idx].Metadata & NHI_DESC_COMPLETED) != 0) {
            return STATUS_SUCCESS;
        }
        DelayUs(50);
    }
    return STATUS_IO_TIMEOUT;
}

static BOOLEAN NhiRxPop(PAPPLE_USB4_PORT_STATE Port, uint8_t *OutPdf, uint8_t *OutData, uint32_t *OutLen)
{
    if (!Port->NhiActive) {
        return FALSE;
    }
    uint32_t idx = Port->RxCons;
    uint32_t meta = Port->RxRing[idx].Metadata;
    if ((meta & NHI_DESC_COMPLETED) == 0) {
        return FALSE;
    }
    KeMemoryBarrier();

    uint32_t len = meta & 0xFFFu;
    if (len == 0) len = USB4_FRAME_STRIDE;
    if (len > USB4_FRAME_STRIDE) len = USB4_FRAME_STRIDE;
    *OutPdf = (uint8_t)((meta >> NHI_DESC_EOF_SHIFT) & 0xFu);
    *OutLen = len;
    RtlCopyMemory(OutData, Port->RxBufs + idx * USB4_FRAME_STRIDE, len);
    Port->RxPackets++;

    /* Re-post descriptor */
    Port->RxRing[idx].Address = Port->RxBufsIova + (uint64_t)idx * USB4_FRAME_STRIDE;
    Port->RxRing[idx].Metadata = NHI_DESC_REQ_STS | NHI_DESC_IRQ_EN;
    Port->RxRing[idx].Reserved = 0;
    KeMemoryBarrier();

    Port->RxCons = (idx + 1u) % USB4_RX_RING_ENTRIES;
    Port->RxProd = idx;
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_PROD_CONS, Port->RxProd & 0xFFFFu);
    return TRUE;
}

static void Usb4AckPlugEvent(PAPPLE_USB4_PORT_STATE Port, const uint8_t *EvtWire, uint32_t EvtLen)
{
    if (EvtLen < 12u) {
        return;
    }
    /* Event header: [0..3] route_hi (with bit 31), [4..7] route_lo, [8..11] bit[31]=unplug, bits[5:0]=port */
    uint32_t w0 = (((uint32_t)EvtWire[0] << 24) | ((uint32_t)EvtWire[1] << 16) |
                   ((uint32_t)EvtWire[2] << 8) | EvtWire[3]) & 0x3FFFFFu;
    uint32_t w1 = ((uint32_t)EvtWire[4] << 24) | ((uint32_t)EvtWire[5] << 16) |
                  ((uint32_t)EvtWire[6] << 8) | EvtWire[7];
    uint32_t w2 = ((uint32_t)EvtWire[8] << 24) | ((uint32_t)EvtWire[9] << 16) |
                  ((uint32_t)EvtWire[10] << 8) | EvtWire[11];
    uint32_t evtPort = w2 & 0x3Fu;
    uint32_t unplug = (w2 >> 31) & 1u;
    uint32_t pg = unplug ? 3u : 2u; /* TB_CFG_ERROR_PG_HOT_UNPLUG : HOT_PLUG */
    uint32_t errWord = 7u | ((evtPort & 0x3Fu) << 8) | (pg << 30); /* error=7 ACK_PLUG_EVENT */

    uint8_t ack[16];
    ack[0] = (uint8_t)(w0 >> 24); ack[1] = (uint8_t)(w0 >> 16); ack[2] = (uint8_t)(w0 >> 8); ack[3] = (uint8_t)w0;
    ack[4] = (uint8_t)(w1 >> 24); ack[5] = (uint8_t)(w1 >> 16); ack[6] = (uint8_t)(w1 >> 8); ack[7] = (uint8_t)w1;
    ack[8] = (uint8_t)(errWord >> 24); ack[9] = (uint8_t)(errWord >> 16); ack[10] = (uint8_t)(errWord >> 8); ack[11] = (uint8_t)errWord;
    uint32_t crc = ntasi_usb4_crc32c(ack, 12u);
    ack[12] = (uint8_t)(crc >> 24); ack[13] = (uint8_t)(crc >> 16); ack[14] = (uint8_t)(crc >> 8); ack[15] = (uint8_t)crc;
    (void)NhiTxSubmit(Port, USB4_PDF_ERROR, ack, 16u);
}

static uint32_t ReadBe32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void WriteBe32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void Usb4SendWords(PAPPLE_USB4_PORT_STATE Port, uint8_t Pdf, const uint32_t *Words, uint32_t WordCount)
{
    if (WordCount == 0 || (WordCount + 1u) * 4u > USB4_FRAME_STRIDE) {
        return;
    }
    uint8_t wire[USB4_FRAME_STRIDE];
    for (uint32_t i = 0; i < WordCount; i++) {
        WriteBe32(wire + 4u * i, Words[i]);
    }
    uint32_t crc = ntasi_usb4_crc32c(wire, 4u * WordCount);
    WriteBe32(wire + 4u * WordCount, crc);
    (void)NhiTxSubmit(Port, Pdf, wire, 4u * (WordCount + 1u));
}

/* XDomain Discovery Protocol (XDP) UUID: b638d70e-42ff-40bb-97c2-90e2c0b2ff07 (LE u32 words) */
static const uint32_t gXdpProtoUuid[4] = { 0x0ed738b6u, 0xbb40ff42u, 0xe290c297u, 0x07ffb2c0u };
/* Local Aurora Windows 11 Domain UUID (intentionally high in both byte/word orders so peer drives bonding) */
static const uint32_t gLocalDomainUuid[4] = { 0xf8f8f8f8u, 0xf8134e55u, 0x90a1b2c3u, 0xd4e5f607u };

static void Usb4SendXDomainUuidReq(PAPPLE_USB4_PORT_STATE Port)
{
    uint32_t w[8];
    w[0] = 0u;
    w[1] = (uint32_t)Port->HostLanePort;
    w[2] = 5u; /* 5 payload dwords after xd_hdr, seq=0 */
    w[3] = gXdpProtoUuid[0];
    w[4] = gXdpProtoUuid[1];
    w[5] = gXdpProtoUuid[2];
    w[6] = gXdpProtoUuid[3];
    w[7] = 12u; /* UUID_REQUEST */
    Usb4SendWords(Port, USB4_PDF_XDOMAIN_REQ, w, 8u);
}

static void Usb4HandleXDomainReq(PAPPLE_USB4_PORT_STATE Port, const uint8_t *Wire, uint32_t Len)
{
    if (Len < 36u) { /* 8 header/type dwords + CRC */
        return;
    }
    uint32_t routeHi = ReadBe32(Wire + 0u) & 0x7FFFFFFFu;
    uint32_t routeLo = ReadBe32(Wire + 4u);
    uint32_t lenSn   = ReadBe32(Wire + 8u);
    uint32_t seq     = (lenSn >> 27) & 0x3u;
    uint32_t pUuid0  = ReadBe32(Wire + 12u);
    uint32_t pUuid1  = ReadBe32(Wire + 16u);
    uint32_t pUuid2  = ReadBe32(Wire + 20u);
    uint32_t pUuid3  = ReadBe32(Wire + 24u);
    uint32_t xdpType = ReadBe32(Wire + 28u);

    uint32_t rsp[16];
    RtlZeroMemory(rsp, sizeof(rsp));
    rsp[0] = routeHi;
    rsp[1] = routeLo;
    rsp[3] = pUuid0;
    rsp[4] = pUuid1;
    rsp[5] = pUuid2;
    rsp[6] = pUuid3;

    if (xdpType == 1u || xdpType == 12u) { /* UUID_REQUEST_OLD / UUID_REQUEST */
        rsp[2] = (seq << 27) | 11u;
        rsp[7] = 2u; /* UUID_RESPONSE */
        rsp[8]  = gLocalDomainUuid[0];
        rsp[9]  = gLocalDomainUuid[1];
        rsp[10] = gLocalDomainUuid[2];
        rsp[11] = gLocalDomainUuid[3];
        rsp[12] = routeHi;
        rsp[13] = routeLo;
        Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 14u);
    } else if (xdpType == 15u) { /* LINK_STATE_STATUS_REQUEST */
        uint8_t slw = (uint8_t)((Port->LaneCs0 >> 20) & 0x3Fu);
        uint8_t sls = (uint8_t)((Port->LaneCs0 >> 16) & 0xFu);
        uint8_t tls = (uint8_t)(Port->LaneCs1 & 0xFu);
        uint8_t tlw = (uint8_t)((Port->LaneCs1 >> 4) & 0x3Fu);
        if (Port->PendingXDomainTlw != 0 && tlw != Port->PendingXDomainTlw) {
            /* Return ERROR_NOT_READY (4) until PollAllPorts finishes writing LANE_ADP_CS_1 */
            rsp[2] = (seq << 27) | 6u;
            rsp[7] = 7u; /* ERROR_RESPONSE */
            rsp[8] = 4u; /* ERROR_NOT_READY */
            Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 9u);
        } else {
            rsp[2] = (seq << 27) | 7u;
            rsp[7] = 16u; /* LINK_STATE_STATUS_RESPONSE */
            rsp[8] = 0u;  /* status = OK */
            rsp[9] = ((uint32_t)tls << 24) | ((uint32_t)sls << 16) | ((uint32_t)tlw << 8) | slw;
            Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 10u);
        }
    } else if (xdpType == 17u && Len >= 40u) { /* LINK_STATE_CHANGE_REQUEST */
        uint32_t w8 = ReadBe32(Wire + 32u);
        Port->PendingXDomainTlw = (uint8_t)(w8 & 0xFFu);
        Port->PendingXDomainTls = (uint8_t)((w8 >> 8) & 0xFFu);
        rsp[2] = (seq << 27) | 6u;
        rsp[7] = 18u; /* LINK_STATE_CHANGE_RESPONSE */
        rsp[8] = 0u;  /* status = OK */
        Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 9u);
    } else if (xdpType == 5u) { /* PROPERTIES_CHANGED_REQUEST */
        rsp[2] = (seq << 27) | 5u;
        rsp[7] = 6u; /* PROPERTIES_CHANGED_RESPONSE */
        Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 8u);
    } else {
        rsp[2] = (seq << 27) | 6u;
        rsp[7] = 7u; /* ERROR_RESPONSE */
        rsp[8] = 3u; /* ERROR_NOT_SUPPORTED */
        Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 9u);
    }
}

static void Usb4HandleUnsolicitedRx(PAPPLE_USB4_PORT_STATE Port, uint8_t Pdf, const uint8_t *Wire, uint32_t Len)
{
    if (Pdf == USB4_PDF_EVENT) {
        Usb4AckPlugEvent(Port, Wire, Len);
    } else if (Pdf == USB4_PDF_XDOMAIN_REQ) {
        Port->PeerIsXDomain = 1u;
        Port->PeerPresent = 1u;
        Usb4HandleXDomainReq(Port, Wire, Len);
    } else if (Pdf == USB4_PDF_XDOMAIN_RESP && Len >= 52u) {
        uint32_t xdpType = ReadBe32(Wire + 28u);
        if (xdpType == 2u) { /* UUID_RESPONSE: capture peer domain UUID */
            Port->PeerIsXDomain = 1u;
            Port->PeerPresent = 1u;
            Port->PeerUuid[0] = ReadBe32(Wire + 32u);
            Port->PeerUuid[1] = ReadBe32(Wire + 36u);
            Port->PeerUuid[2] = ReadBe32(Wire + 40u);
            Port->PeerUuid[3] = ReadBe32(Wire + 44u);
        }
    }
}

/* -------------------------------------------------------------------------
 * USB4 Configuration Channel Transactions (using AppleUsb4RouterCore.c)
 * ------------------------------------------------------------------------- */

static NTSTATUS Usb4CfgRead(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t Route,
    uint8_t Space,
    uint8_t AdapterPort,
    uint16_t Offset,
    uint8_t WordCount,
    uint32_t *OutWords
)
{
    if (!Port->NhiActive || WordCount == 0 || WordCount > 16u) {
        return STATUS_INVALID_PARAMETER;
    }
    struct ntasi_usb4_cfg_address addr;
    addr.offset = Offset;
    addr.length = WordCount;
    addr.port = AdapterPort;
    addr.space = Space;
    addr.sequence = (uint8_t)(Port->CfgSeq++ & 0x3u);

    uint8_t txWire[USB4_FRAME_STRIDE];
    size_t txLen = 0;
    if (ntasi_usb4_cfg_encode_read(txWire, sizeof(txWire), Route, &addr, &txLen) != NTASI_USB4_CFG_OK) {
        return STATUS_INVALID_PARAMETER;
    }

    NTSTATUS st = NhiTxSubmit(Port, USB4_PDF_READ, txWire, (uint32_t)txLen);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    uint64_t deadline = NowUs() + 250000ULL;
    uint8_t rxPdf = 0;
    uint8_t rxWire[USB4_FRAME_STRIDE];
    uint32_t rxLen = 0;
    while (NowUs() < deadline) {
        RtkitDrainMailbox(Port);
        if (!NhiRxPop(Port, &rxPdf, rxWire, &rxLen)) {
            DelayUs(100);
            continue;
        }
        if (rxPdf == USB4_PDF_EVENT || rxPdf == USB4_PDF_XDOMAIN_REQ || rxPdf == USB4_PDF_NOTIFY) {
            Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
            continue;
        }
        if (rxPdf == USB4_PDF_ERROR) {
            Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
            return STATUS_IO_DEVICE_ERROR;
        }
        if (rxPdf != USB4_PDF_READ) {
            Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
            continue;
        }
        uint64_t rspRoute = 0;
        struct ntasi_usb4_cfg_address rspAddr;
        size_t gotWords = 0;
        int rc = ntasi_usb4_cfg_decode(OutWords, WordCount, rxWire, rxLen, 1,
                                       &rspRoute, &rspAddr, &gotWords);
        if (rc == NTASI_USB4_CFG_OK &&
            rspRoute == Route &&
            rspAddr.offset == addr.offset &&
            rspAddr.length == addr.length &&
            rspAddr.space == addr.space &&
            rspAddr.sequence == addr.sequence &&
            gotWords == WordCount) {
            return STATUS_SUCCESS;
        }
        /* Record rejected packet diagnostics in HostUuid when host router not yet identified */
        if (Port->HostVendorId == 0) {
            Port->HostUuid[0] = ((uint32_t)rxPdf << 24) | ((uint32_t)(rc & 0xFF) << 16) | (rxLen & 0xFFFFu);
            Port->HostUuid[1] = (rxLen >= 4)  ? (((uint32_t)rxWire[0] << 24) | ((uint32_t)rxWire[1] << 16) | ((uint32_t)rxWire[2] << 8) | rxWire[3]) : 0;
            Port->HostUuid[2] = (rxLen >= 8)  ? (((uint32_t)rxWire[4] << 24) | ((uint32_t)rxWire[5] << 16) | ((uint32_t)rxWire[6] << 8) | rxWire[7]) : 0;
            Port->HostUuid[3] = (rxLen >= 12) ? (((uint32_t)rxWire[8] << 24) | ((uint32_t)rxWire[9] << 16) | ((uint32_t)rxWire[10] << 8) | rxWire[11]) : 0;
        }
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS Usb4CfgWrite(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t Route,
    uint8_t Space,
    uint8_t AdapterPort,
    uint16_t Offset,
    uint8_t WordCount,
    const uint32_t *Words
)
{
    if (!Port->NhiActive || WordCount == 0 || WordCount > 16u) {
        return STATUS_INVALID_PARAMETER;
    }
    struct ntasi_usb4_cfg_address addr;
    addr.offset = Offset;
    addr.length = WordCount;
    addr.port = AdapterPort;
    addr.space = Space;
    addr.sequence = (uint8_t)(Port->CfgSeq++ & 0x3u);

    uint8_t txWire[USB4_FRAME_STRIDE];
    size_t txLen = 0;
    if (ntasi_usb4_cfg_encode_write(txWire, sizeof(txWire), Route, &addr, Words, &txLen) != NTASI_USB4_CFG_OK) {
        return STATUS_INVALID_PARAMETER;
    }

    NTSTATUS st = NhiTxSubmit(Port, USB4_PDF_WRITE, txWire, (uint32_t)txLen);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    uint64_t deadline = NowUs() + 250000ULL;
    uint8_t rxPdf = 0;
    uint8_t rxWire[USB4_FRAME_STRIDE];
    uint32_t rxLen = 0;
    while (NowUs() < deadline) {
        RtkitDrainMailbox(Port);
        if (!NhiRxPop(Port, &rxPdf, rxWire, &rxLen)) {
            DelayUs(100);
            continue;
        }
        if (rxPdf == USB4_PDF_EVENT || rxPdf == USB4_PDF_XDOMAIN_REQ || rxPdf == USB4_PDF_NOTIFY) {
            Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
            continue;
        }
        if (rxPdf == USB4_PDF_ERROR) {
            Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
            return STATUS_IO_DEVICE_ERROR;
        }
        if (rxPdf != USB4_PDF_WRITE) {
            Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
            continue;
        }
        uint32_t dummy[1];
        uint64_t rspRoute = 0;
        struct ntasi_usb4_cfg_address rspAddr;
        size_t gotWords = 0;
        int rc = ntasi_usb4_cfg_decode(dummy, 0, rxWire, rxLen, 1,
                                       &rspRoute, &rspAddr, &gotWords);
        if (rc == NTASI_USB4_CFG_OK &&
            rspRoute == Route &&
            rspAddr.offset == addr.offset &&
            rspAddr.length == addr.length &&
            rspAddr.space == addr.space &&
            rspAddr.sequence == addr.sequence &&
            gotWords == 0) {
            return STATUS_SUCCESS;
        }
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS Usb4CfgRead32(PAPPLE_USB4_PORT_STATE Port, uint64_t Route, uint8_t Space,
                              uint8_t AdapterPort, uint16_t Offset, uint32_t *OutVal)
{
    return Usb4CfgRead(Port, Route, Space, AdapterPort, Offset, 1u, OutVal);
}

static NTSTATUS Usb4CfgWrite32(PAPPLE_USB4_PORT_STATE Port, uint64_t Route, uint8_t Space,
                               uint8_t AdapterPort, uint16_t Offset, uint32_t Val)
{
    return Usb4CfgWrite(Port, Route, Space, AdapterPort, Offset, 1u, &Val);
}

/* Adapter capability walker (PORT space) */
static NTSTATUS Usb4FindPortCap(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t Route,
    uint8_t AdapterPort,
    uint8_t WantCapId,
    uint16_t *OutOffset
)
{
    uint32_t cs1 = 0;
    NTSTATUS st = Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_PORT, AdapterPort, ADP_CS_1, &cs1);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    uint16_t cap = (uint16_t)(cs1 & 0xFFu);
    for (int hop = 0; hop < 32 && cap != 0; hop++) {
        uint32_t hdr = 0;
        st = Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_PORT, AdapterPort, cap, &hdr);
        if (!NT_SUCCESS(st)) {
            return st;
        }
        uint8_t capId = (uint8_t)((hdr >> 8) & 0xFFu);
        if (capId == WantCapId) {
            *OutOffset = cap;
            return STATUS_SUCCESS;
        }
        cap = (uint16_t)(hdr & 0xFFu);
    }
    return STATUS_NOT_FOUND;
}

/* RouterCore callback glue */
static int RouterCoreSwitchRead(void *Context, uint64_t Route, uint8_t Space,
                                uint16_t Offset, uint8_t Length, uint32_t *Words)
{
    PAPPLE_USB4_PORT_STATE port = (PAPPLE_USB4_PORT_STATE)Context;
    return NT_SUCCESS(Usb4CfgRead(port, Route, Space, 0, Offset, Length, Words)) ? 0 : -1;
}

static int RouterCoreRead32(void *Context, uint64_t Route, uint8_t AdapterPort,
                            uint8_t Space, uint16_t Offset, uint32_t *Value)
{
    PAPPLE_USB4_PORT_STATE port = (PAPPLE_USB4_PORT_STATE)Context;
    return NT_SUCCESS(Usb4CfgRead32(port, Route, Space, AdapterPort, Offset, Value)) ? 0 : -1;
}

static int RouterCoreWrite32(void *Context, uint64_t Route, uint8_t AdapterPort,
                             uint8_t Space, uint16_t Offset, uint32_t Value)
{
    PAPPLE_USB4_PORT_STATE port = (PAPPLE_USB4_PORT_STATE)Context;
    return NT_SUCCESS(Usb4CfgWrite32(port, Route, Space, AdapterPort, Offset, Value)) ? 0 : -1;
}

static int RouterCorePoll32(void *Context, uint64_t Route, uint8_t AdapterPort,
                            uint8_t Space, uint16_t Offset, uint32_t Value, uint32_t Mask)
{
    PAPPLE_USB4_PORT_STATE port = (PAPPLE_USB4_PORT_STATE)Context;
    uint32_t cur = 0;
    for (int i = 0; i < 100; i++) {
        if (NT_SUCCESS(Usb4CfgRead32(port, Route, Space, AdapterPort, Offset, &cur))) {
            if ((cur & Mask) == (Value & Mask)) {
                return 0;
            }
        }
        DelayUs(5000);
    }
    return -1;
}

/* -------------------------------------------------------------------------
 * Connection Manager: Link Training, Lane Bonding, Router Enum & Tunnels
 * ------------------------------------------------------------------------- */

static void DecodeLaneStatus(PAPPLE_USB4_PORT_STATE Port, uint32_t Cs1)
{
    Port->LaneCs1 = Cs1;
    uint32_t state = (Cs1 >> LANE_CS1_STATE_SHIFT) & LANE_CS1_STATE_MASK;
    uint32_t spdCode = (Cs1 >> LANE_CS1_CUR_SPEED_SHIFT) & LANE_CS1_CUR_SPEED_MASK;
    uint32_t widthCode = (Cs1 >> LANE_CS1_CUR_WIDTH_SHIFT) & LANE_CS1_CUR_WIDTH_MASK;

    Port->LinkUp = (state == 2u) ? 1u : 0u; /* CL0 = 2 */
    uint32_t perLaneGbps = 0;
    if (spdCode == 0x8u) perLaneGbps = 10u;      /* Gen 2: 10 Gbps/lane */
    else if (spdCode == 0x4u) perLaneGbps = 20u; /* Gen 3: 20 Gbps/lane */
    else if (spdCode == 0x2u) perLaneGbps = 40u; /* Gen 4: 40 Gbps/lane */

    uint32_t lanes = (widthCode >= 2u) ? 2u : (widthCode == 1u ? 1u : 0u);
    Port->LinkWidth = lanes;
    Port->LinkBonded = (lanes >= 2u) ? 1u : 0u;
    Port->LinkSpeedGbps = perLaneGbps * lanes;
}

static NTSTATUS WriteHopEntry(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t Route,
    uint8_t InPort,
    uint16_t InHop,
    uint8_t OutPort,
    uint16_t OutHop,
    uint8_t Credits,
    BOOLEAN Valid
)
{
    struct ntasi_usb4_hop_fields f;
    RtlZeroMemory(&f, sizeof(f));
    f.out_hop = OutHop;
    f.out_port = OutPort;
    f.initial_credits = Credits;
    f.priority = 3u;
    f.weight = 1u;
    f.valid = Valid ? 1u : 0u;
    f.ingress_flow_control = 1u;
    f.egress_flow_control = 1u;
    f.ingress_shared_buffering = 1u;
    f.egress_shared_buffering = 1u;

    uint8_t wire[8];
    if (ntasi_usb4_hop_encode(wire, &f) != NTASI_USB4_TUNNEL_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t words[2];
    words[0] = ((uint32_t)wire[0] << 24) | ((uint32_t)wire[1] << 16) |
               ((uint32_t)wire[2] << 8) | (uint32_t)wire[3];
    words[1] = ((uint32_t)wire[4] << 24) | ((uint32_t)wire[5] << 16) |
               ((uint32_t)wire[6] << 8) | (uint32_t)wire[7];
    return Usb4CfgWrite(Port, Route, NTASI_USB4_CFG_HOPS, InPort, (uint16_t)(InHop * 2u), 2u, words);
}

static NTSTATUS EnableProtocolAdapter(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t Route,
    uint8_t AdapterPort,
    uint8_t CapId,
    BOOLEAN IsUsb3
)
{
    uint16_t cap = 0;
    NTSTATUS st = Usb4FindPortCap(Port, Route, AdapterPort, CapId, &cap);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    uint32_t v = 0;
    st = Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_PORT, AdapterPort, cap, &v);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    if (IsUsb3) {
        /* USB3 ADP_USB_CS_0: Valid (BIT31) | PathEnable (BIT30) */
        v |= 0xC0000000u;
    } else {
        /* PCIe ADP_PCIE_CS_0: PathEnable (BIT31) */
        v |= 0x80000000u;
    }
    return Usb4CfgWrite32(Port, Route, NTASI_USB4_CFG_PORT, AdapterPort, cap, v);
}

static void Usb4ProbeLinkAndTunnels(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->NhiActive || Port->HostLanePort == 0 || Port->HostLaneCap == 0) {
        return;
    }

    uint32_t cs0 = 0, cs1 = 0;
    if (!NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort,
                                  (uint16_t)(Port->HostLaneCap + LANE_ADP_CS_0), &cs0)) ||
        !NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort,
                                  (uint16_t)(Port->HostLaneCap + LANE_ADP_CS_1), &cs1))) {
        return;
    }
    Port->LaneCs0 = cs0;
    DecodeLaneStatus(Port, cs1);
    if (!Port->LinkUp) {
        return;
    }
    if (Port->State < APPLE_USB4_STATE_LINK_UP) {
        Port->State = APPLE_USB4_STATE_LINK_UP;
    }

    /* Apply deferred XDomain LINK_STATE_CHANGE target width/speed for dual-lane bonding (40 Gbps) */
    if (Port->PendingXDomainTlw != 0) {
        uint32_t newCs1 = (cs1 & ~LANE_CS1_TARGET_WIDTH_MASK) |
                          (((uint32_t)Port->PendingXDomainTlw << 4) & LANE_CS1_TARGET_WIDTH_MASK);
        if (Port->PendingXDomainTls != 0) {
            newCs1 = (newCs1 & ~0xFu) | (Port->PendingXDomainTls & 0xFu);
        }
        if (NT_SUCCESS(Usb4CfgWrite32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort,
                                      (uint16_t)(Port->HostLaneCap + LANE_ADP_CS_1), newCs1))) {
            Port->LaneCs1 = newCs1;
            Port->PendingXDomainTlw = 0;
            Port->PendingXDomainTls = 0;
            USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: applied XDomain target width/speed CS1=0x%08x\n",
                     Port->PortIndex, newCs1);
        }
    }

    if (Port->PeerIsXDomain) {
        Port->State = APPLE_USB4_STATE_XDOMAIN;
        if (!Port->XDomainProbeSent) {
            Port->XDomainProbeSent = TRUE;
            Usb4SendXDomainUuidReq(Port);
        }
        return;
    }

    /* Probe downstream router at route = HostLanePort */
    uint64_t peerRoute = (uint64_t)Port->HostLanePort;
    uint32_t peerCs[7];
    RtlZeroMemory(peerCs, sizeof(peerCs));
    NTSTATUS st = Usb4CfgRead(Port, peerRoute, NTASI_USB4_CFG_SWITCH, 0, 0, 7u, peerCs);
    if (!NT_SUCCESS(st)) {
        /* Link is up at CL0, but downstream did not answer router config reads -> XDomain peer (another host) */
        Port->PeerPresent = 1u;
        Port->PeerIsXDomain = 1u;
        Port->State = APPLE_USB4_STATE_XDOMAIN;
        if (!Port->XDomainProbeSent) {
            Port->XDomainProbeSent = TRUE;
            Usb4SendXDomainUuidReq(Port);
        }
        USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: USB4 CL0 link UP (%u Gbps, x%u) -> XDomain peer!\n",
                 Port->PortIndex, Port->LinkSpeedGbps, Port->LinkWidth);
        return;
    }

    Port->PeerPresent = 1u;
    Port->PeerIsXDomain = 0u;
    Port->PeerVendorId = (uint16_t)(peerCs[0] & 0xFFFFu);
    Port->PeerDeviceId = (uint16_t)(peerCs[0] >> 16);
    Port->PeerUpLanePort = (uint8_t)((peerCs[1] >> 8) & 0x3Fu);
    Port->PeerMaxPort = (uint8_t)((peerCs[1] >> 14) & 0x3Fu);
    Port->PeerUsb4Version = (uint8_t)((peerCs[4] >> 24) & 0xFFu);
    (void)Usb4CfgRead(Port, peerRoute, NTASI_USB4_CFG_SWITCH, 0, 7u, 4u, Port->PeerUuid);

    /* Enumerate downstream router (ROUTER_CS_1..CS_4: route, depth=1, enabled=1, cmuv, delay) */
    uint32_t peerEnum[4];
    peerEnum[0] = (peerCs[1] & ~(0x7u << 20)) | (1u << 20); /* depth = 1 */
    peerEnum[1] = (uint32_t)(peerRoute & 0xFFFFFFFFULL);
    peerEnum[2] = (uint32_t)((peerRoute >> 32) & 0x7FFFFFFFULL) | 0x80000000u;
    uint32_t peerCmuv = ((Port->PeerUsb4Version >> 5) >= 2u) ? 0x20u : 0x10u;
    peerEnum[3] = (peerCs[4] & 0xFFFF0000u) | (peerCmuv << 8) | 0xFFu;
    (void)Usb4CfgWrite(Port, peerRoute, NTASI_USB4_CFG_SWITCH, 0, 1u, 4u, peerEnum);

    USB4_LOG(DPFLTR_INFO_LEVEL,
             "port%u: downstream USB4 router %04x:%04x v0x%02x maxPort=%u upPort=%u (%u Gbps x%u)\n",
             Port->PortIndex, Port->PeerVendorId, Port->PeerDeviceId, Port->PeerUsb4Version,
             Port->PeerMaxPort, Port->PeerUpLanePort, Port->LinkSpeedGbps, Port->LinkWidth);

    /* Attempt dual-lane bonding (20G -> 40G) if supported and currently single-lane */
    if (!Port->LinkBonded && ((cs0 >> 20) & 0x3Fu) >= 2u) {
        uint16_t peerLaneCap = 0;
        if (NT_SUCCESS(Usb4FindPortCap(Port, peerRoute, Port->PeerUpLanePort, ADP_CAP_LANE, &peerLaneCap))) {
            uint32_t peerLcs1 = 0;
            if (NT_SUCCESS(Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerUpLanePort,
                                         (uint16_t)(peerLaneCap + LANE_ADP_CS_1), &peerLcs1))) {
                peerLcs1 = (peerLcs1 & ~LANE_CS1_TARGET_WIDTH_MASK) | LANE_CS1_TARGET_WIDTH_DUAL;
                (void)Usb4CfgWrite32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerUpLanePort,
                                     (uint16_t)(peerLaneCap + LANE_ADP_CS_1), peerLcs1);
                uint32_t hostLcs1 = (cs1 & ~LANE_CS1_TARGET_WIDTH_MASK) | LANE_CS1_TARGET_WIDTH_DUAL | LANE_CS1_LB;
                (void)Usb4CfgWrite32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort,
                                     (uint16_t)(Port->HostLaneCap + LANE_ADP_CS_1), hostLcs1);
                for (int w = 0; w < 40; w++) {
                    DelayUs(5000);
                    if (NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort,
                                                 (uint16_t)(Port->HostLaneCap + LANE_ADP_CS_1), &cs1))) {
                        DecodeLaneStatus(Port, cs1);
                        if (Port->LinkBonded) {
                            USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: dual-lane bonding succeeded -> %u Gbps!\n",
                                     Port->PortIndex, Port->LinkSpeedGbps);
                            break;
                        }
                    }
                }
            }
        }
    }

    /* Configure downstream router (CM_UV / CV / RR) */
    struct ntasi_usb4_router_ops rops;
    rops.read32 = RouterCoreRead32;
    rops.write32 = RouterCoreWrite32;
    rops.poll32 = RouterCorePoll32;
    (void)ntasi_usb4_router_configure(&rops, Port, peerRoute, 1);

    /* Scan downstream router adapters for USB3 Upstream and PCIe Upstream */
    Port->PeerUsb3UpPort = 0;
    Port->PeerPcieUpPort = 0;
    for (uint8_t ap = 1; ap <= Port->PeerMaxPort && ap < 64u; ap++) {
        uint32_t adpType = 0;
        if (!NT_SUCCESS(Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_PORT, ap, ADP_CS_2, &adpType))) {
            continue;
        }
        adpType &= 0xFFFFFFu;
        if (adpType == TB_TYPE_USB3_UP && Port->PeerUsb3UpPort == 0) {
            Port->PeerUsb3UpPort = ap;
        } else if (adpType == TB_TYPE_PCIE_UP && Port->PeerPcieUpPort == 0) {
            Port->PeerPcieUpPort = ap;
        }
    }

    /* Establish USB3 Tunnel (Hop 8) if both host & downstream USB3 adapters exist */
    if (Port->HostUsb3Port != 0 && Port->PeerUsb3UpPort != 0 && !Port->Usb3TunnelActive) {
        NTSTATUS s1 = WriteHopEntry(Port, 0, Port->HostUsb3Port, 8u, Port->HostLanePort, 8u, 7u, TRUE);
        NTSTATUS s2 = WriteHopEntry(Port, peerRoute, Port->PeerUpLanePort, 8u, Port->PeerUsb3UpPort, 8u, 7u, TRUE);
        NTSTATUS s3 = WriteHopEntry(Port, peerRoute, Port->PeerUsb3UpPort, 8u, Port->PeerUpLanePort, 8u, 7u, TRUE);
        NTSTATUS s4 = WriteHopEntry(Port, 0, Port->HostLanePort, 8u, Port->HostUsb3Port, 8u, 7u, TRUE);
        if (NT_SUCCESS(s1) && NT_SUCCESS(s2) && NT_SUCCESS(s3) && NT_SUCCESS(s4)) {
            NTSTATUS e1 = EnableProtocolAdapter(Port, 0, Port->HostUsb3Port, ADP_CAP_USB3, TRUE);
            NTSTATUS e2 = EnableProtocolAdapter(Port, peerRoute, Port->PeerUsb3UpPort, ADP_CAP_USB3, TRUE);
            if (NT_SUCCESS(e1) && NT_SUCCESS(e2)) {
                Port->Usb3TunnelActive = 1u;
                Port->State = APPLE_USB4_STATE_TUNNELS_UP;
                /* Notify AppleTypeC to switch PIPEHANDLER MUX_CTRL -> 0x21 (routed USB4) */
                if (NT_SUCCESS(SetTypecPipeTarget(Port->PortIndex, APPLE_TYPEC_PIPE_USB4))) {
                    Port->PipeRoutedUsb4 = 1u;
                }
                USB4_LOG(DPFLTR_INFO_LEVEL,
                         "port%u: USB3 tunnel ACTIVE (host adp=%u <-> peer adp=%u, pipe_usb4=%u)\n",
                         Port->PortIndex, Port->HostUsb3Port, Port->PeerUsb3UpPort, Port->PipeRoutedUsb4);
            }
        }
    }

    /* Establish PCIe Tunnel (Hop 9) if both host & downstream PCIe adapters exist */
    if (Port->HostPciePort != 0 && Port->PeerPcieUpPort != 0 && !Port->PcieTunnelActive) {
        NTSTATUS s1 = WriteHopEntry(Port, 0, Port->HostPciePort, 8u, Port->HostLanePort, 9u, 7u, TRUE);
        NTSTATUS s2 = WriteHopEntry(Port, peerRoute, Port->PeerUpLanePort, 9u, Port->PeerPcieUpPort, 8u, 7u, TRUE);
        NTSTATUS s3 = WriteHopEntry(Port, peerRoute, Port->PeerPcieUpPort, 8u, Port->PeerUpLanePort, 9u, 7u, TRUE);
        NTSTATUS s4 = WriteHopEntry(Port, 0, Port->HostLanePort, 9u, Port->HostPciePort, 8u, 7u, TRUE);
        if (NT_SUCCESS(s1) && NT_SUCCESS(s2) && NT_SUCCESS(s3) && NT_SUCCESS(s4)) {
            NTSTATUS e1 = EnableProtocolAdapter(Port, 0, Port->HostPciePort, ADP_CAP_PCIE, FALSE);
            NTSTATUS e2 = EnableProtocolAdapter(Port, peerRoute, Port->PeerPcieUpPort, ADP_CAP_PCIE, FALSE);
            if (NT_SUCCESS(e1) && NT_SUCCESS(e2)) {
                Port->PcieTunnelActive = 1u;
                Port->State = APPLE_USB4_STATE_TUNNELS_UP;
                AcioPcieBringUp(Ctx, Port);
                USB4_LOG(DPFLTR_INFO_LEVEL,
                         "port%u: PCIe tunnel ACTIVE (host adp=%u <-> peer adp=%u, ecam=%08x/%08x, iommu=%u, egpu=%u)\n",
                         Port->PortIndex, Port->HostPciePort, Port->PeerPcieUpPort,
                         Port->PcieRootId, Port->PcieDownstreamId,
                         (unsigned)Port->DartApciecState.ActiveMode,
                         (unsigned)Port->PcieEnum.EgpuPresent);
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * Full ACIO Bring-Up & Teardown
 * ------------------------------------------------------------------------- */

static void AcioLstxSetMux(PAPPLE_USB4_DEVICE_CONTEXT Ctx, uint32_t PortIndex,
                           BOOLEAN ToRouter, BOOLEAN HoldHigh,
                           uint32_t *OutBefore, uint32_t *OutAfter)
{
    const APPLE_USB4_SOC_PROFILE *prof = Ctx->Profile;
    volatile uint8_t *gpio = Ctx->AopGpioBase;
    BOOLEAN mappedLocally = FALSE;
    if (!gpio) {
        if (prof->HasAopGpioInCrs || prof->FallbackAopGpioPa == 0ULL) {
            return;
        }
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = (LONGLONG)prof->FallbackAopGpioPa;
        gpio = (volatile uint8_t *)MmMapIoSpaceEx(pa, prof->FallbackAopGpioSize, PAGE_READWRITE | PAGE_NOCACHE);
        if (!gpio) {
            return;
        }
        mappedLocally = TRUE;
    }
    uint32_t pin = prof->LstxPins[PortIndex < APPLE_USB4_MAX_PORTS ? PortIndex : 0u];
    uint32_t off = 4u * pin;
    uint32_t cur = RegRead32(gpio, off);
    if (OutBefore) *OutBefore = cur;
    uint32_t next;
    if (ToRouter) {
        /* Switch AOP LSTX pin to peripheral function 1 (matches pinctrl-apple-gpio.c:205) */
        next = (cur & ~(APPLE_GPIO_PERIPH_MASK | APPLE_GPIO_INPUT_ENABLE)) |
               APPLE_GPIO_PERIPH_FUNC1 | APPLE_GPIO_INPUT_ENABLE;
    } else {
        /* Hold LSTX as GPIO output while router is off (matches apple_cio_lstx_hold) */
        next = (cur & ~(APPLE_GPIO_PERIPH_MASK | APPLE_GPIO_MODE_MASK | APPLE_GPIO_DATA)) |
               APPLE_GPIO_MODE_OUT | (HoldHigh ? APPLE_GPIO_DATA : 0u);
    }
    RegWrite32(gpio, off, next);
    uint32_t rb = RegRead32(gpio, off);
    if (OutAfter) *OutAfter = rb;
    if (mappedLocally) {
        MmUnmapIoSpace((PVOID)gpio, prof->FallbackAopGpioSize);
    }
}

static void AcioStopPort(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    if (Port->PipeRoutedUsb4) {
        (void)SetTypecPipeTarget(Port->PortIndex, APPLE_TYPEC_PIPE_DUMMY);
        Port->PipeRoutedUsb4 = 0;
    }
    if (Port->DartApciec && Port->DartApciecState.Active && Port->Powered && Port->CioResetDone) {
        static const APPLE_USB4_MMIO_OPS kMmioOps = {
            KernelMmioRead32,
            KernelMmioWrite32,
        };
        USB4_MMIO_WINDOW_CTX dartCtx = { Port->DartApciec, Port->DartApciecLen };
        apple_usb4_dart_apciec_disable(&kMmioOps, &dartCtx, (uint32_t)Port->DartApciecLen,
                                       &Port->DartApciecState);
    }
    RtlZeroMemory(&Port->PcieEnum, sizeof(Port->PcieEnum));
    AcioNhiStop(Port);
    Port->DartActive = FALSE;
    BOOLEAN lstxHigh = (Port->Powered && Port->CioResetDone && Port->Rc != NULL &&
                        (RegRead32(Port->Rc, ACIO_M3_CTRL) & ACIO_LSTX_CTRL_LEVEL) != 0);
    AcioRtkitShutdown(Port);
    if (Ctx->Profile->HoldLstxOnStop && Port->Powered && Port->CioResetDone) {
        AcioLstxSetMux(Ctx, Port->PortIndex, FALSE, lstxHigh, NULL, NULL);
    }
    AcioPowerDown(Ctx, Port);

    Port->State = APPLE_USB4_STATE_OFF;
    Port->CableInfo = 0;
    Port->LinkUp = 0;
    Port->LinkSpeedGbps = 0;
    Port->LinkWidth = 0;
    Port->LinkBonded = 0;
    Port->PeerPresent = 0;
    Port->PeerIsXDomain = 0;
    Port->PendingXDomainTlw = 0;
    Port->PendingXDomainTls = 0;
    Port->XDomainProbeSent = FALSE;
    Port->Usb3TunnelActive = 0;
    Port->PcieTunnelActive = 0;
    Port->PcieLinkUp = 0;
}

static NTSTATUS AcioStartPort(
    PAPPLE_USB4_DEVICE_CONTEXT Ctx,
    PAPPLE_USB4_PORT_STATE Port,
    uint32_t CableInfo
)
{
    if (!Port->Present || CableInfo == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Port->State != APPLE_USB4_STATE_OFF) {
        AcioStopPort(Ctx, Port);
    }

    Port->State = APPLE_USB4_STATE_STARTING;
    Port->LastError = 0;
    Port->FailStage = 0;
    Port->CableInfo = CableInfo;
    Port->StartCount++;

    /* 1. Power up ATC{p}_CIO, ATC{p}_CIO_PCIE, ATC{p}_CIO_USB */
    NTSTATUS st = AcioPowerUp(Ctx, Port);
    if (!NT_SUCCESS(st)) {
        Port->FailStage = 1;
        goto fail;
    }

    /* 2. Deassert CIO reset (on T6031, CIO_RESET starts the M3 coprocessor directly
     *    and brings RC/MBOX/NHI/DART onto the fabric; touching RC before CIO_RESET
     *    triggers a Synchronous External Abort). */
    st = AcioCioResetDeassert(Ctx, Port->PortIndex);
    if (!NT_SUCCESS(st)) {
        Port->FailStage = 2;
        goto fail;
    }
    Port->CioResetDone = TRUE;

    /* 3. Record M3_CTRL before RTKit boot:
     *    - T6031 (t6031-dieX.dtsi -> apple,t8103-usb4-acio): CIO reset already starts
     *      the M3 coprocessor with MxWrap CPU_CTRL=0 (do NOT write MxWrap RUN!); preserve
     *      existing M3_CTRL bits while ensuring LSTX_CTRL_ENABLE (BIT 1) and route the
     *      AOP GPIO LSTX pin to peripheral function 1.
     *    - T8142 (type7): CIO reset starts the CPU; LSTX handoff happens right after RTKit boot. */
    const APPLE_USB4_SOC_PROFILE *prof = Ctx->Profile;
    uint32_t m3CtrlBefore = RegRead32(Port->Rc, ACIO_M3_CTRL);
    uint32_t m3CtrlAfter = m3CtrlBefore;
    uint32_t gpioBefore = 0, gpioAfter = 0;

    if (prof->LstxBeforeRtkit) {
        RegWrite32(Port->Rc, ACIO_M3_CTRL, m3CtrlBefore | ACIO_LSTX_CTRL_ENABLE);
        AcioLstxSetMux(Ctx, Port->PortIndex, TRUE, FALSE, &gpioBefore, &gpioAfter);
        m3CtrlAfter = RegRead32(Port->Rc, ACIO_M3_CTRL);
        USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: ACIO started via CIO_RESET (m3ctrl=0x%x->0x%x gpio=0x%x->0x%x)\n",
                 Port->PortIndex, m3CtrlBefore, m3CtrlAfter, gpioBefore, gpioAfter);
    }

    /* 4. Boot M3 RTKit over ASC v4 mailbox */
    st = AcioRtkitBoot(Port);
    if (!NT_SUCCESS(st)) {
        Port->FailStage = 4;
        goto fail;
    }
    Port->State = APPLE_USB4_STATE_RTKIT_UP;

    /* 4b. Hand LSTX sideband pin from AOP GPIO over to the router after RTKit boot when required */
    if (!prof->LstxBeforeRtkit) {
        RegWrite32(Port->Rc, ACIO_M3_CTRL, ACIO_LSTX_CTRL_ENABLE);
        AcioLstxSetMux(Ctx, Port->PortIndex, TRUE, FALSE, &gpioBefore, &gpioAfter);
        m3CtrlAfter = RegRead32(Port->Rc, ACIO_M3_CTRL);
        USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: LSTX release m3ctrl=0x%x->0x%x aop_gpio=0x%x->0x%x\n",
                 Port->PortIndex, m3CtrlBefore, m3CtrlAfter, gpioBefore, gpioAfter);
    }

    /* 5. Wait for M3_STAT ready (strict_fw_ready fails immediately on BIT(31) assert) */
    if (prof->StrictFwReadyCheck) {
        BOOLEAN ready = FALSE;
        uint32_t m3Stat = 0;
        ULONG elapsed = 0;
        while (elapsed <= 500000u) {
            m3Stat = RegRead32(Port->Rc, ACIO_M3_STAT);
            if ((m3Stat & ACIO_M3_STAT_CODE_VALID) != 0) {
                USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: M3 firmware assert code=0x%06x (M3_STAT=0x%08x)\n",
                         Port->PortIndex, m3Stat & ACIO_M3_STAT_CODE_MASK, m3Stat);
                st = STATUS_DEVICE_HARDWARE_ERROR;
                Port->FailStage = 5;
                goto fail;
            }
            if ((m3Stat & ACIO_M3_STAT_STATE_MASK) == ACIO_M3_STAT_READY) {
                ready = TRUE;
                break;
            }
            DelayUs(100);
            elapsed += 100;
        }
        if (!ready) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: M3_STAT ready timeout (0x%08x)\n",
                     Port->PortIndex, RegRead32(Port->Rc, ACIO_M3_STAT));
            st = STATUS_IO_TIMEOUT;
            Port->FailStage = 5;
            goto fail;
        }
    } else if (!PollReg32(Port->Rc, ACIO_M3_STAT, ACIO_M3_STAT_STATE_MASK, ACIO_M3_STAT_READY, 500000)) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: M3_STAT ready timeout (0x%08x)\n",
                 Port->PortIndex, RegRead32(Port->Rc, ACIO_M3_STAT));
        st = STATUS_IO_TIMEOUT;
        Port->FailStage = 5;
        goto fail;
    }

    /* 6. Apply live iBoot ADT tunables from 'AUCT' handoff */
    ULONG nRc = ApplyHandoffSection(Ctx, AURA_USBC_SEC_ACIO_RC, (uint16_t)Port->PortIndex,
                                    Port->Rc, Port->RcLen);
    ULONG nPa = ApplyHandoffSection(Ctx, AURA_USBC_SEC_ACIO_PCIE_ADAPTER, (uint16_t)Port->PortIndex,
                                    Port->PcieAdapter, Port->PcieAdapterLen);
    ULONG nFw = ApplyHandoffSection(Ctx, AURA_USBC_SEC_ACIO_ROUTER_AP_FW, (uint16_t)Port->PortIndex,
                                    Port->RouterApFw, Port->RouterApFwLen);
    Port->DromLength = GetHandoffRawSectionSize(Ctx, AURA_USBC_SEC_ACIO_DROM, (uint16_t)Port->PortIndex);
    USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: applied ACIO tunables (rc=%lu pcie_adp=%lu ap_fw=%lu drom=%uB)\n",
             Port->PortIndex, nRc, nPa, nFw, Port->DromLength);

    /* 7. Start dart-acio IOMMU */
    st = AcioDartStart(Ctx, Port);
    if (!NT_SUCCESS(st)) {
        Port->FailStage = 7;
        goto fail;
    }

    /* 8. Start NHI control ring 0 */
    st = AcioNhiStart(Ctx, Port);
    if (!NT_SUCCESS(st)) {
        Port->FailStage = 8;
        goto fail;
    }
    Port->State = APPLE_USB4_STATE_NHI_UP;

    /* 9. Read host router config space (route 0), unlock ports, find Apple VSE & write cable_info */
    uint32_t hostCs[7];
    RtlZeroMemory(hostCs, sizeof(hostCs));
    st = Usb4CfgRead(Port, 0, NTASI_USB4_CFG_SWITCH, 0, 0, 7u, hostCs);
    if (!NT_SUCCESS(st)) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: host router CS read failed 0x%08x\n", Port->PortIndex, st);
        Port->FailStage = 9;
        goto fail;
    }
    Port->HostVendorId = (uint16_t)(hostCs[0] & 0xFFFFu);
    Port->HostDeviceId = (uint16_t)(hostCs[0] >> 16);
    Port->HostMaxPort = (uint8_t)((hostCs[1] >> 14) & 0x3Fu);
    Port->HostUsb4Version = (uint8_t)((hostCs[4] >> 24) & 0xFFu);

    /* Enumerate host router (tb_switch_configure: ROUTER_CS_1..CS_4 with V=1, CMUV, plug delay) */
    uint32_t hostEnum[4];
    hostEnum[0] = hostCs[1] & ~(0x7u << 20); /* depth = 0 */
    hostEnum[1] = 0u;                        /* route_lo = 0 */
    hostEnum[2] = 0x80000000u;               /* route_hi = 0 | ROUTER_CS_3_V (enabled=1) */
    uint32_t hostCmuv = ((Port->HostUsb4Version >> 5) >= 2u) ? 0x20u : 0x10u;
    hostEnum[3] = (hostCs[4] & 0xFFFF0000u) | (hostCmuv << 8) | 0xFFu;
    (void)Usb4CfgWrite(Port, 0, NTASI_USB4_CFG_SWITCH, 0, 1u, 4u, hostEnum);
    (void)Usb4CfgRead(Port, 0, NTASI_USB4_CFG_SWITCH, 0, 7u, 4u, Port->HostUuid);
    if (Port->HostUuid[0] == 0 && Port->HostUuid[1] == 0) {
        /* Stash LSTX bring-up diagnostics when host router UUID is uninitialized (all zeros) */
        Port->HostUuid[0] = m3CtrlBefore;
        Port->HostUuid[1] = m3CtrlAfter;
        Port->HostUuid[2] = gpioBefore;
        Port->HostUuid[3] = gpioAfter;
    }

    uint16_t firstCap = (uint16_t)(hostCs[1] & 0xFFu);
    uint16_t vseApple = 0;
    if (ntasi_usb4_find_switch_vse(RouterCoreSwitchRead, Port, 0, firstCap,
                                   NTASI_USB4_APPLE_VSE, &vseApple) != NTASI_USB4_CFG_OK) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: Apple VSE capability not found\n", Port->PortIndex);
        st = STATUS_NOT_FOUND;
        Port->FailStage = 10;
        goto fail;
    }
    Port->HostVseAppleCap = vseApple;

    /* Scan host router adapters & unlock lane ports (apple.c:2786) */
    Port->HostLanePort = 0;
    Port->HostLaneSecPort = 0;
    Port->HostUsb3Port = 0;
    Port->HostPciePort = 0;
    for (uint8_t ap = 1; ap <= Port->HostMaxPort && ap < 32u; ap++) {
        uint32_t adpType = 0;
        if (!NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, ap, ADP_CS_2, &adpType))) {
            continue;
        }
        adpType &= 0xFFFFFFu;
        if (adpType == TB_TYPE_PORT) {
            uint32_t cs4 = 0;
            if (NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, ap, ADP_CS_4, &cs4))) {
                if ((cs4 & ADP_CS_4_LCK) != 0) {
                    (void)Usb4CfgWrite32(Port, 0, NTASI_USB4_CFG_PORT, ap, ADP_CS_4, cs4 & ~ADP_CS_4_LCK);
                }
            }
            if (Port->HostLanePort == 0) {
                Port->HostLanePort = ap;
                (void)Usb4FindPortCap(Port, 0, ap, ADP_CAP_LANE, &Port->HostLaneCap);
            } else if (Port->HostLaneSecPort == 0) {
                Port->HostLaneSecPort = ap;
            }
        } else if (adpType == TB_TYPE_USB3_DOWN && Port->HostUsb3Port == 0) {
            Port->HostUsb3Port = ap;
        } else if (adpType == TB_TYPE_PCIE_DOWN && Port->HostPciePort == 0) {
            Port->HostPciePort = ap;
        }
    }

    /* Write Apple VSE cable_info to initiate USB4/TBT link training! */
    st = Usb4CfgWrite32(Port, 0, NTASI_USB4_CFG_SWITCH, 0,
                        (uint16_t)(vseApple + NTASI_USB4_APPLE_VSE_CABLE_INFO), CableInfo);
    if (!NT_SUCCESS(st)) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: VSE cable_info write failed 0x%08x\n", Port->PortIndex, st);
        Port->FailStage = 11;
        goto fail;
    }

    USB4_LOG(DPFLTR_INFO_LEVEL,
             "port%u: host router %04x:%04x v0x%02x (maxPort=%u lane=%u usb3=%u pcie=%u vse=0x%x cable=0x%x)\n",
             Port->PortIndex, Port->HostVendorId, Port->HostDeviceId, Port->HostUsb4Version,
             Port->HostMaxPort, Port->HostLanePort, Port->HostUsb3Port, Port->HostPciePort,
             vseApple, CableInfo);

    /* Poll up to 1.5s for CL0 link training */
    for (int w = 0; w < 30; w++) {
        DelayUs(50000);
        RtkitDrainMailbox(Port);
        Usb4ProbeLinkAndTunnels(Ctx, Port);
        if (Port->LinkUp) {
            break;
        }
    }
    return STATUS_SUCCESS;

fail:
    if (Port->RtkitActive && Port->Rc) {
        Port->LastM3Stat = RegRead32(Port->Rc, ACIO_M3_STAT);
    }
    if (Port->DartActive && Port->DartAcio) {
        if (Port->DartIsV24) {
            uint32_t derr = RegRead32(Port->DartAcio, DART_V24_ERR_IRQ_STATUS);
            if (derr != 0) Port->DartFaultCount++;
        } else {
            uint32_t derr = RegRead32(Port->DartAcio, DART_T8110_ERROR);
            if ((derr & DART_T8110_ERROR_FLAG) != 0) Port->DartFaultCount++;
        }
    }
    Port->LastError = (uint32_t)st;
    AcioStopPort(Ctx, Port);
    Port->State = APPLE_USB4_STATE_ERROR;
    Port->LastError = (uint32_t)st;
    return st;
}

/* -------------------------------------------------------------------------
 * Periodic Poll: Sync with AppleTypeC & Service Link/RTKit
 * ------------------------------------------------------------------------- */

static uint32_t BuildCableInfoFromTypec(const APPLE_TYPEC_PORT_STATUS *Tp)
{
    if (!Tp->PlugPresent || (!Tp->Usb4Conn && !Tp->TbtConn)) {
        return 0;
    }
    uint32_t info = APPLE_CABLE_PRESENT;
    if (Tp->Flipped) {
        info |= APPLE_CABLE_FLIPPED;
    }
    if (Tp->TbtConn && !Tp->Usb4Conn) {
        info |= APPLE_CABLE_TBT2_3;
    }
    if (Tp->CableSpeed >= 3u) {
        info |= APPLE_CABLE_20_GBPS;
    }
    return info;
}

static void PollAllPorts(PAPPLE_USB4_DEVICE_CONTEXT Ctx)
{
    APPLE_TYPEC_STATUS_RESPONSE typec;
    BOOLEAN haveTypec = NT_SUCCESS(QueryTypecStatus(&typec));

    WdfWaitLockAcquire(Ctx->Lock, NULL);
    Ctx->PollTicks++;

    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        PAPPLE_USB4_PORT_STATE port = &Ctx->Ports[p];
        if (!port->Present) {
            continue;
        }

        if (port->RtkitActive) {
            RtkitDrainMailbox(port);
        }

        if (haveTypec && !port->ManualOverride && typec.Ports[p].Present) {
            const APPLE_TYPEC_PORT_STATUS *tp = &typec.Ports[p];
            uint32_t wantCable = 0;
            if (tp->ActivePhyMode == APPLE_TYPEC_MODE_USB4) {
                wantCable = BuildCableInfoFromTypec(tp);
            }

            if (wantCable != 0 && port->State == APPLE_USB4_STATE_OFF) {
                (void)AcioStartPort(Ctx, port, wantCable);
            } else if (wantCable == 0 && port->State != APPLE_USB4_STATE_OFF &&
                       port->State != APPLE_USB4_STATE_ERROR) {
                AcioStopPort(Ctx, port);
            }
        }

        if (port->NhiActive) {
            uint8_t rxPdf = 0;
            uint8_t rxWire[USB4_FRAME_STRIDE];
            uint32_t rxLen = 0;
            for (int k = 0; k < 16 && NhiRxPop(port, &rxPdf, rxWire, &rxLen); k++) {
                Usb4HandleUnsolicitedRx(port, rxPdf, rxWire, rxLen);
            }
            Usb4ProbeLinkAndTunnels(Ctx, port);
        }
        if (port->DartApciec && port->DartApciecState.Active && port->Powered && port->CioResetDone) {
            static const APPLE_USB4_MMIO_OPS kMmioOps = {
                KernelMmioRead32,
                KernelMmioWrite32,
            };
            USB4_MMIO_WINDOW_CTX dartCtx = { port->DartApciec, port->DartApciecLen };
            (void)apple_usb4_dart_apciec_poll_faults(&kMmioOps, &dartCtx,
                                                     (uint32_t)port->DartApciecLen,
                                                     &port->DartApciecState);
        }
    }

    WdfWaitLockRelease(Ctx->Lock);
}

VOID AppleUsb4EvtPollWorkItem(WDFWORKITEM WorkItem)
{
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(WdfWorkItemGetParentObject(WorkItem));
    if (!ctx->Stopping) {
        PollAllPorts(ctx);
    }
}

VOID AppleUsb4EvtPollTimer(WDFTIMER Timer)
{
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(WdfTimerGetParentObject(Timer));
    if (!ctx->Stopping && ctx->PollWorkItem) {
        WdfWorkItemEnqueue(ctx->PollWorkItem);
    }
}

/* -------------------------------------------------------------------------
 * Interrupt Handling
 * ------------------------------------------------------------------------- */

BOOLEAN AppleUsb4EvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(WdfInterruptGetDevice(Interrupt));

    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        PAPPLE_USB4_PORT_STATE port = &ctx->Ports[p];
        if (!port->Present) continue;

        if (port->NhiActive && port->Nhi) {
            uint32_t isr = RegRead32(port->Nhi, NHI_IRQ_STATUS);
            if (isr != 0) {
                RegWrite32(port->Nhi, NHI_IRQ_STATUS, isr);
                InterlockedIncrement(&port->IrqCount);
            }
        }
        if (port->DartActive && port->DartAcio) {
            if (port->DartIsV24) {
                uint32_t derr = RegRead32(port->DartAcio, DART_V24_ERR_IRQ_STATUS);
                if (derr != 0) {
                    RegWrite32(port->DartAcio, DART_V24_ERR_IRQ_STATUS, derr);
                    port->DartFaultCount++;
                    InterlockedIncrement(&port->IrqCount);
                }
            } else {
                uint32_t derr = RegRead32(port->DartAcio, DART_T8110_ERROR);
                if ((derr & DART_T8110_ERROR_FLAG) != 0) {
                    RegWrite32(port->DartAcio, DART_T8110_ERROR, derr);
                    port->DartFaultCount++;
                    InterlockedIncrement(&port->IrqCount);
                }
            }
        }
    }
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID AppleUsb4EvtInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(AssociatedObject);
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(WdfInterruptGetDevice(Interrupt));
    if (!ctx->Stopping && ctx->PollWorkItem) {
        WdfWorkItemEnqueue(ctx->PollWorkItem);
    }
}

/* -------------------------------------------------------------------------
 * IOCTL Handler (\DosDevices\AppleUsb4)
 * ------------------------------------------------------------------------- */

static void FillStatusResponse(PAPPLE_USB4_DEVICE_CONTEXT Ctx, APPLE_USB4_STATUS_RESPONSE *Resp)
{
    RtlZeroMemory(Resp, sizeof(*Resp));
    Resp->Version = 2u;
    Resp->ChipId = Ctx->ChipId;
    Resp->BoardId = Ctx->BoardId;
    Resp->GuestPortMask = Ctx->GuestPortMask;
    Resp->HandoffValid = Ctx->HandoffValid ? 1u : 0u;
    Resp->HandoffSections = Ctx->HandoffSections;
    Resp->PollTicks = Ctx->PollTicks;
    Resp->PolicyFromHandoff = Ctx->PciePolicyFromHandoff ? 1u : 0u;
    Resp->PolicyIommuMode = Ctx->PciePolicy.IommuMode;
    Resp->PolicyRebarEnable = Ctx->PciePolicy.ResizableBarEnable;
    Resp->PolicyDramBase = Ctx->PciePolicy.DramBase;
    Resp->PolicyDramSize = Ctx->PciePolicy.DramSize;

    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        PAPPLE_USB4_PORT_STATE src = &Ctx->Ports[p];
        APPLE_USB4_PORT_STATUS *dst = &Resp->Ports[p];
        dst->Present = src->Present ? 1u : 0u;
        dst->PortIndex = p;
        if (!src->Present) {
            continue;
        }
        dst->State = src->State;
        dst->LastError = src->LastError;
        dst->FailStage = src->FailStage;
        dst->CableInfo = src->CableInfo;
        dst->HopCount = src->HopCount;
        dst->RtkitVersion = src->RtkitVersion;
        if (src->RtkitActive && src->Rc) {
            dst->M3Stat = RegRead32(src->Rc, ACIO_M3_STAT);
        } else {
            dst->M3Stat = src->LastM3Stat;
        }
        if (src->DartActive && src->DartAcio) {
            dst->DartParams1 = RegRead32(src->DartAcio, DART_PARAMS1);
            dst->DartParams2 = RegRead32(src->DartAcio, DART_PARAMS2);
            dst->DartParams3 = RegRead32(src->DartAcio, DART_PARAMS3);
        } else {
            dst->DartParams1 = src->LastDartP1;
            dst->DartParams2 = src->LastDartP2;
            dst->DartParams3 = src->LastDartP3;
        }
        dst->DartFaultCount = src->DartFaultCount;

        dst->HostVendorId = src->HostVendorId;
        dst->HostDeviceId = src->HostDeviceId;
        dst->HostMaxPort = src->HostMaxPort;
        dst->HostUsb4Version = src->HostUsb4Version;
        dst->HostLanePort = src->HostLanePort;
        dst->HostUsb3Port = src->HostUsb3Port;
        dst->HostPciePort = src->HostPciePort;
        RtlCopyMemory(dst->HostUuid, src->HostUuid, sizeof(dst->HostUuid));

        dst->LaneCapOffset = src->HostLaneCap;
        dst->LaneCs0 = src->LaneCs0;
        dst->LaneCs1 = src->LaneCs1;
        dst->LinkSpeedGbps = src->LinkSpeedGbps;
        dst->LinkWidth = src->LinkWidth;
        dst->LinkBonded = src->LinkBonded;
        dst->LinkUp = src->LinkUp;

        dst->PeerPresent = src->PeerPresent;
        dst->PeerIsXDomain = src->PeerIsXDomain;
        dst->PeerVendorId = src->PeerVendorId;
        dst->PeerDeviceId = src->PeerDeviceId;
        dst->PeerMaxPort = src->PeerMaxPort;
        dst->PeerUsb4Version = src->PeerUsb4Version;
        dst->PeerUsb3UpPort = src->PeerUsb3UpPort;
        dst->PeerPcieUpPort = src->PeerPcieUpPort;
        RtlCopyMemory(dst->PeerUuid, src->PeerUuid, sizeof(dst->PeerUuid));

        dst->Usb3TunnelActive = src->Usb3TunnelActive;
        dst->PcieTunnelActive = src->PcieTunnelActive;
        dst->PipeRoutedUsb4 = src->PipeRoutedUsb4;
        dst->PcieLinkUp = src->PcieLinkUp;
        dst->PcieRootId = src->PcieRootId;
        dst->PcieDownstreamId = src->PcieDownstreamId;

        dst->TxPackets = src->TxPackets;
        dst->RxPackets = src->RxPackets;
        dst->IrqCount = (uint32_t)src->IrqCount;
        dst->StartCount = src->StartCount;
        dst->DromLength = src->DromLength;

        dst->IommuRequestedMode      = src->DartApciecState.Active
                                           ? src->DartApciecState.RequestedMode
                                           : Ctx->PciePolicy.IommuMode;
        dst->IommuActiveMode         = src->DartApciecState.ActiveMode;
        dst->IommuActive             = src->DartApciecState.Active;
        dst->IommuBypassFallback     = src->DartApciecState.BypassFallback;
        dst->IommuFourLevel          = src->DartApciecState.FourLevel;
        dst->RebarPolicyEnabled      = Ctx->PciePolicy.ResizableBarEnable;
        dst->EgpuPresent             = src->PcieEnum.EgpuPresent;
        dst->EgpuRebarSupported      = src->PcieEnum.EgpuRebarSupported;
        dst->EgpuRebarActive         = src->PcieEnum.EgpuRebarActive;
        dst->EgpuRebarBarIndex       = src->PcieEnum.EgpuRebarBarIndex;
        dst->EgpuBdf                 = src->PcieEnum.EgpuBdf;
        dst->EgpuVendorId            = src->PcieEnum.EgpuVendorId;
        dst->EgpuDeviceId            = src->PcieEnum.EgpuDeviceId;
        dst->EgpuClassCode           = src->PcieEnum.EgpuClassCode;
        dst->EgpuRebarBarSizeMiB     = src->PcieEnum.EgpuRebarBarSizeMiB;
        dst->EgpuRebarMaxSupportedMiB = src->PcieEnum.EgpuRebarMaxSupportedMiB;
        dst->IommuFaultCount         = src->DartApciecState.FaultCount;
        dst->IommuMappedMiB          = src->DartApciecState.MappedMiB;
        dst->EgpuVramBarBase         = src->PcieEnum.EgpuVramBarBase;
        if (p < AURA_USB4_MAX_POLICY_PORTS) {
            dst->PortMmio64Base = Ctx->PciePolicy.Ports[p].Mmio64Base;
            dst->PortMmio64Size = Ctx->PciePolicy.Ports[p].Mmio64Size;
        }
    }
}

VOID AppleUsb4EvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    size_t info = 0;

    switch (IoControlCode) {
    case IOCTL_APPLE_USB4_GET_STATUS: {
        APPLE_USB4_STATUS_RESPONSE *resp = NULL;
        st = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
        if (NT_SUCCESS(st)) {
            WdfWaitLockAcquire(ctx->Lock, NULL);
            FillStatusResponse(ctx, resp);
            WdfWaitLockRelease(ctx->Lock);
            info = sizeof(*resp);
        }
        break;
    }

    case IOCTL_APPLE_USB4_START: {
        APPLE_USB4_PORT_REQUEST *req = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            if (req->PortIndex >= APPLE_USB4_MAX_PORTS || !ctx->Ports[req->PortIndex].Present) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                uint32_t cable = req->CableInfoOverride;
                if (cable == 0) {
                    APPLE_TYPEC_STATUS_RESPONSE tc;
                    if (NT_SUCCESS(QueryTypecStatus(&tc))) {
                        cable = BuildCableInfoFromTypec(&tc.Ports[req->PortIndex]);
                    }
                    if (cable == 0) {
                        cable = APPLE_CABLE_PRESENT | APPLE_CABLE_20_GBPS;
                    }
                }
                WdfWaitLockAcquire(ctx->Lock, NULL);
                ctx->Ports[req->PortIndex].ManualOverride = TRUE;
                st = AcioStartPort(ctx, &ctx->Ports[req->PortIndex], cable);
                WdfWaitLockRelease(ctx->Lock);
            }
        }
        break;
    }

    case IOCTL_APPLE_USB4_STOP: {
        APPLE_USB4_PORT_REQUEST *req = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            if (req->PortIndex >= APPLE_USB4_MAX_PORTS || !ctx->Ports[req->PortIndex].Present) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                WdfWaitLockAcquire(ctx->Lock, NULL);
                ctx->Ports[req->PortIndex].ManualOverride = TRUE;
                AcioStopPort(ctx, &ctx->Ports[req->PortIndex]);
                WdfWaitLockRelease(ctx->Lock);
                st = STATUS_SUCCESS;
            }
        }
        break;
    }

    case IOCTL_APPLE_USB4_QUIESCE: {
        /* Synchronous pre-PHY-poweroff teardown requested by AppleTypeC.sys (does not set ManualOverride) */
        APPLE_USB4_PORT_REQUEST *req = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            if (req->PortIndex >= APPLE_USB4_MAX_PORTS || !ctx->Ports[req->PortIndex].Present) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                WdfWaitLockAcquire(ctx->Lock, NULL);
                if (ctx->Ports[req->PortIndex].State != APPLE_USB4_STATE_OFF) {
                    AcioStopPort(ctx, &ctx->Ports[req->PortIndex]);
                }
                WdfWaitLockRelease(ctx->Lock);
                st = STATUS_SUCCESS;
            }
        }
        break;
    }

    case IOCTL_APPLE_USB4_PROBE_LINK: {
        APPLE_USB4_PORT_REQUEST *req = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            if (req->PortIndex >= APPLE_USB4_MAX_PORTS || !ctx->Ports[req->PortIndex].Present) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                WdfWaitLockAcquire(ctx->Lock, NULL);
                Usb4ProbeLinkAndTunnels(ctx, &ctx->Ports[req->PortIndex]);
                WdfWaitLockRelease(ctx->Lock);
                st = STATUS_SUCCESS;
            }
        }
        break;
    }

    case IOCTL_APPLE_USB4_CFG_READ:
    case IOCTL_APPLE_USB4_CFG_WRITE: {
        APPLE_USB4_CFG_REQUEST *req = NULL;
        APPLE_USB4_CFG_RESPONSE *resp = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            st = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
        }
        if (NT_SUCCESS(st)) {
            if (req->PortIndex >= APPLE_USB4_MAX_PORTS || !ctx->Ports[req->PortIndex].Present) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                RtlZeroMemory(resp, sizeof(*resp));
                WdfWaitLockAcquire(ctx->Lock, NULL);
                if (IoControlCode == IOCTL_APPLE_USB4_CFG_READ) {
                    st = Usb4CfgRead32(&ctx->Ports[req->PortIndex], req->Route,
                                       req->Space, req->AdapterPort, req->Offset, &resp->Value);
                } else {
                    st = Usb4CfgWrite32(&ctx->Ports[req->PortIndex], req->Route,
                                        req->Space, req->AdapterPort, req->Offset, req->Value);
                    resp->Value = req->Value;
                }
                WdfWaitLockRelease(ctx->Lock);
                resp->Status = (uint32_t)st;
                info = sizeof(*resp);
                st = STATUS_SUCCESS;
            }
        }
        break;
    }

    default:
        break;
    }

    WdfRequestCompleteWithInformation(Request, st, info);
}

/* -------------------------------------------------------------------------
 * PnP Hardware Resource Mapping & Lifecycle
 * ------------------------------------------------------------------------- */

static volatile uint8_t *MapMmio(PCM_PARTIAL_RESOURCE_DESCRIPTOR Desc, MEMORY_CACHING_TYPE Cache, ULONG *OutLen)
{
    ULONG len = Desc->u.Memory.Length;
    PVOID va = MmMapIoSpaceEx(Desc->u.Memory.Start, len,
                              (Cache == MmCached) ? PAGE_READWRITE : (PAGE_READWRITE | PAGE_NOCACHE));
    if (va && OutLen) {
        *OutLen = len;
    }
    return (volatile uint8_t *)va;
}

static void UnmapWindow(volatile uint8_t **Ptr, ULONG *Len)
{
    if (*Ptr) {
        MmUnmapIoSpace((PVOID)*Ptr, *Len);
        *Ptr = NULL;
        *Len = 0;
    }
}

NTSTATUS AppleUsb4EvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(Device);

    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    CM_PARTIAL_RESOURCE_DESCRIPTOR memList[5 + APPLE_USB4_MAX_PORTS * 16];
    ULONG memCount = 0;

    for (ULONG i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (d->Type == CmResourceTypeMemory && memCount < ARRAYSIZE(memList)) {
            memList[memCount++] = *d;
        }
    }

    if (memCount < 4u) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "insufficient MMIO resources (%lu)\n", memCount);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    ctx->CioResetBase   = MapMmio(&memList[0], MmNonCached, &ctx->CioResetLen);
    ctx->PmgrCioBase    = MapMmio(&memList[1], MmNonCached, &ctx->PmgrCioLen);
    ctx->PmgrCioSubBase = MapMmio(&memList[2], MmNonCached, &ctx->PmgrCioSubLen);
    ctx->HandoffBase    = (uint8_t *)MapMmio(&memList[3], MmCached, &ctx->HandoffLen);

    if (!ctx->CioResetBase || !ctx->PmgrCioBase || !ctx->PmgrCioSubBase || !ctx->HandoffBase) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (!ValidateHandoff(ctx)) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "AUCT handoff invalid!\n");
        return STATUS_DEVICE_DATA_ERROR;
    }

    const APPLE_USB4_SOC_PROFILE *prof = ctx->Profile;
    ULONG idx = 4u;
    if (prof->HasAopGpioInCrs) {
        if (memCount < 5u) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "%s insufficient shared MMIO resources (%lu)\n",
                     prof->Name, memCount);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        ctx->AopGpioBase = MapMmio(&memList[4], MmNonCached, &ctx->AopGpioLen);
        if (!ctx->AopGpioBase) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        idx = 5u;
    }
    ULONG perPortMems = prof->HasAcioV1Layout ? 16u : 14u;

    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        PAPPLE_USB4_PORT_STATE port = &ctx->Ports[p];
        RtlZeroMemory(port, sizeof(*port));
        port->PortIndex = p;
        if ((ctx->GuestPortMask & (1u << p)) == 0) {
            continue;
        }
        if (idx + perPortMems > memCount) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u missing MMIO windows (idx=%lu need=%lu count=%lu)\n",
                     p, idx, perPortMems, memCount);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (prof->HasAcioV1Layout) {
            port->Nhi            = MapMmio(&memList[idx++], MmNonCached, &port->NhiLen);
            port->Pdf            = MapMmio(&memList[idx++], MmNonCached, &port->PdfLen);
            port->Rc             = MapMmio(&memList[idx++], MmNonCached, &port->RcLen);
            port->PcieAdapter    = MapMmio(&memList[idx++], MmNonCached, &port->PcieAdapterLen);
            port->Cpu            = MapMmio(&memList[idx++], MmNonCached, &port->CpuLen);
            port->Mbox           = MapMmio(&memList[idx++], MmNonCached, &port->MboxLen);
            port->Sram           = MapMmio(&memList[idx++], MmNonCached, &port->SramLen);
            port->DartAcio       = MapMmio(&memList[idx++], MmNonCached, &port->DartAcioLen);
            port->ApciecRc       = MapMmio(&memList[idx++], MmNonCached, &port->ApciecRcLen);
            port->ApciecPort0    = MapMmio(&memList[idx++], MmNonCached, &port->ApciecPort0Len);
            port->ApciecFabric   = MapMmio(&memList[idx++], MmNonCached, &port->ApciecFabricLen);
            port->ApciecDebug    = MapMmio(&memList[idx++], MmNonCached, &port->ApciecDebugLen);
            port->ApciecLtssm    = MapMmio(&memList[idx++], MmNonCached, &port->ApciecLtssmLen);
            port->ApciecIntr2Axi = MapMmio(&memList[idx++], MmNonCached, &port->ApciecIntr2AxiLen);
            port->DartApciec     = MapMmio(&memList[idx++], MmNonCached, &port->DartApciecLen);
            port->ApciecEcam     = MapMmio(&memList[idx++], MmNonCached, &port->ApciecEcamLen);
            if (!port->Nhi || !port->Pdf || !port->Rc || !port->Cpu || !port->Mbox ||
                !port->Sram || !port->DartAcio) {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        } else {
            port->Nhi          = MapMmio(&memList[idx++], MmNonCached, &port->NhiLen);
            port->Rc           = MapMmio(&memList[idx++], MmNonCached, &port->RcLen);
            port->PcieAdapter  = MapMmio(&memList[idx++], MmNonCached, &port->PcieAdapterLen);
            port->RouterApFw   = MapMmio(&memList[idx++], MmNonCached, &port->RouterApFwLen);
            port->Cpu          = MapMmio(&memList[idx++], MmNonCached, &port->CpuLen);
            port->Mbox         = MapMmio(&memList[idx++], MmNonCached, &port->MboxLen);
            port->Sram         = MapMmio(&memList[idx++], MmNonCached, &port->SramLen);
            port->DartAcio     = MapMmio(&memList[idx++], MmNonCached, &port->DartAcioLen);
            port->ApciecRc     = MapMmio(&memList[idx++], MmNonCached, &port->ApciecRcLen);
            port->ApciecPort0  = MapMmio(&memList[idx++], MmNonCached, &port->ApciecPort0Len);
            port->ApciecFabric = MapMmio(&memList[idx++], MmNonCached, &port->ApciecFabricLen);
            port->ApciecLtssm  = MapMmio(&memList[idx++], MmNonCached, &port->ApciecLtssmLen);
            port->DartApciec   = MapMmio(&memList[idx++], MmNonCached, &port->DartApciecLen);
            port->ApciecEcam   = MapMmio(&memList[idx++], MmNonCached, &port->ApciecEcamLen);
            if (!port->Nhi || !port->Rc || !port->Mbox || !port->Sram || !port->DartAcio) {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }
        port->Present = TRUE;
        port->State = APPLE_USB4_STATE_OFF;
    }

    USB4_LOG(DPFLTR_INFO_LEVEL, "PrepareHardware OK: chip=0x%x board=0x%x guest_mask=0x%x secs=%u\n",
             ctx->ChipId, ctx->BoardId, ctx->GuestPortMask, ctx->HandoffSections);
    return STATUS_SUCCESS;
}

NTSTATUS AppleUsb4EvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(Device);

    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        PAPPLE_USB4_PORT_STATE port = &ctx->Ports[p];
        if (port->Present) {
            AcioStopPort(ctx, port);
            AcioDartFree(port);
            port->DartApciecStrictReady = FALSE;
            RtlZeroMemory(&port->DartApciecStrictDomain, sizeof(port->DartApciecStrictDomain));
        }
        UnmapWindow(&port->Nhi, &port->NhiLen);
        UnmapWindow(&port->Pdf, &port->PdfLen);
        UnmapWindow(&port->Rc, &port->RcLen);
        UnmapWindow(&port->PcieAdapter, &port->PcieAdapterLen);
        UnmapWindow(&port->RouterApFw, &port->RouterApFwLen);
        UnmapWindow(&port->Cpu, &port->CpuLen);
        UnmapWindow(&port->Mbox, &port->MboxLen);
        UnmapWindow(&port->Sram, &port->SramLen);
        UnmapWindow(&port->DartAcio, &port->DartAcioLen);
        UnmapWindow(&port->ApciecRc, &port->ApciecRcLen);
        UnmapWindow(&port->ApciecPort0, &port->ApciecPort0Len);
        UnmapWindow(&port->ApciecFabric, &port->ApciecFabricLen);
        UnmapWindow(&port->ApciecDebug, &port->ApciecDebugLen);
        UnmapWindow(&port->ApciecLtssm, &port->ApciecLtssmLen);
        UnmapWindow(&port->ApciecIntr2Axi, &port->ApciecIntr2AxiLen);
        UnmapWindow(&port->DartApciec, &port->DartApciecLen);
        UnmapWindow(&port->ApciecEcam, &port->ApciecEcamLen);
        port->Present = FALSE;
    }

    UnmapWindow(&ctx->CioResetBase, &ctx->CioResetLen);
    UnmapWindow(&ctx->PmgrCioBase, &ctx->PmgrCioLen);
    UnmapWindow(&ctx->PmgrCioSubBase, &ctx->PmgrCioSubLen);
    UnmapWindow(&ctx->AopGpioBase, &ctx->AopGpioLen);
    DartSlabPoolFreeAll(&ctx->DartPool);
    ctx->SharedIdentityReady = FALSE;
    RtlZeroMemory(&ctx->SharedIdentityDomain, sizeof(ctx->SharedIdentityDomain));
    if (ctx->HandoffBase) {
        MmUnmapIoSpace(ctx->HandoffBase, ctx->HandoffLen);
        ctx->HandoffBase = NULL;
        ctx->HandoffLen = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleUsb4EvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(PreviousState);
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(Device);
    ctx->Stopping = FALSE;
    if (ctx->PollWorkItem) {
        WdfWorkItemEnqueue(ctx->PollWorkItem);
    }
    if (ctx->PollTimer) {
        WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(500));
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleUsb4EvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    UNREFERENCED_PARAMETER(TargetState);
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(Device);
    ctx->Stopping = TRUE;
    if (ctx->PollTimer) {
        WdfTimerStop(ctx->PollTimer, TRUE);
    }
    if (ctx->PollWorkItem) {
        WdfWorkItemFlush(ctx->PollWorkItem);
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleUsb4EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AppleUsb4EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = AppleUsb4EvtReleaseHardware;
    pnp.EvtDeviceD0Entry = AppleUsb4EvtD0Entry;
    pnp.EvtDeviceD0Exit = AppleUsb4EvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    UNICODE_STRING devName;
    RtlInitUnicodeString(&devName, APPLE_USB4_DEVICE_NAME);
    NTSTATUS st = WdfDeviceInitAssignName(DeviceInit, &devName);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_USB4_DEVICE_CONTEXT);
    WDFDEVICE device = NULL;
    st = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;

    UNICODE_STRING dosName;
    RtlInitUnicodeString(&dosName, APPLE_USB4_DOS_DEVICE_NAME);
    st = WdfDeviceCreateSymbolicLink(device, &dosName);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = device;
    st = WdfWaitLockCreate(&lockAttrs, &ctx->Lock);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_WORKITEM_CONFIG wiCfg;
    WDF_WORKITEM_CONFIG_INIT(&wiCfg, AppleUsb4EvtPollWorkItem);
    WDF_OBJECT_ATTRIBUTES wiAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&wiAttrs);
    wiAttrs.ParentObject = device;
    st = WdfWorkItemCreate(&wiCfg, &wiAttrs, &ctx->PollWorkItem);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_TIMER_CONFIG tmrCfg;
    WDF_TIMER_CONFIG_INIT_PERIODIC(&tmrCfg, AppleUsb4EvtPollTimer, 500);
    WDF_OBJECT_ATTRIBUTES tmrAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&tmrAttrs);
    tmrAttrs.ParentObject = device;
    st = WdfTimerCreate(&tmrCfg, &tmrAttrs, &ctx->PollTimer);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    /* Polled RTKit/NHI/DART bring-up: leave ACPI interrupts masked to prevent level-high
     * IRQ storms on acio-cpu0 mailbox during RTKit boot or before dart-acio0 is clocked. */

    WDF_IO_QUEUE_CONFIG qCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchSequential);
    qCfg.EvtIoDeviceControl = AppleUsb4EvtIoDeviceControl;
    st = WdfIoQueueCreate(device, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    return st;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, AppleUsb4EvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
