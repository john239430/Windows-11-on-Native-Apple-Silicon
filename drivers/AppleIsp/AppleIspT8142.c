/* SPDX-License-Identifier: MIT */
/*
 * AppleIspT8142.c -- Apple M5 (T8142 / J813) ISP17a + Sony IMX958 backend.
 *
 * Register layouts, power sequence, 3-level DART v2.4 + DAPF setup, H17
 * 0x290-byte boot handshake, H17 CISP commands, and 33.3 ms capture watchdog
 * follow Linux origin/main drivers/media/platform/apple/isp/ and
 * arch/arm64/boot/dts/apple/t8142-j813-isp.dtsi.
 */

#include "AppleIsp.h"

static VOID AppleIspT8142UnmapResources(_Inout_ PNTASI_ISP_DEVICE Device);
static VOID AppleIspT8142Teardown(_Inout_ PNTASI_ISP_DEVICE Device);

#define NTASI_ISP_T8142_COPROC_PA     0x4a0000000ULL
#define NTASI_ISP_T8142_COPROC_LEN    0x1801000u /* MUST NOT touch >= +0x1804000 */
#define NTASI_ISP_T8142_MBOX_PA       0x4a2920000ULL
#define NTASI_ISP_T8142_MBOX_LEN      0x1000u
#define NTASI_ISP_T8142_MBOX2_OFF     0x410u
#define NTASI_ISP_T8142_GPIO_PA       0x4a2921000ULL
#define NTASI_ISP_T8142_GPIO_LEN      0x100u
#define NTASI_ISP_T8142_WDT_PA        0x4e3b10000ULL
#define NTASI_ISP_T8142_WDT_LEN       0x8000u
#define NTASI_ISP_T8142_PMGR_PA       0x380700000ULL
#define NTASI_ISP_T8142_PMGR_LEN      0x5000u
#define NTASI_ISP_T8142_DART0_PA      0x4a28c0000ULL
#define NTASI_ISP_T8142_DART1_PA      0x4a28e0000ULL
#define NTASI_ISP_T8142_DART2_PA      0x4a2900000ULL
#define NTASI_ISP_T8142_DART_LEN      0xc000u
#define NTASI_ISP_T8142_DAPF_PA       0x4a28d0000ULL
#define NTASI_ISP_T8142_DAPF_LEN      0x4000u
#define NTASI_ISP_T8142_DART_VM_SIZE      0xe0000000ULL
#define NTASI_ISP_T8142_FW_IOVA_MASK      0xfffffffffULL /* 36-bit */
#define NTASI_ISP_T8142_SEG_END           0x16ec000ULL
#define NTASI_ISP_T8142_HEAP_TOP          0x1800000ULL
#define NTASI_ISP_T8142_SHARED_SIZE       0xee000000ULL
#define NTASI_ISP_T8142_PLATFORM_ID       0x71u
#define NTASI_ISP_T8142_META_SIZE         0x4d00u
#define NTASI_ISP_T8142_META_STRIDE       0x8000u
#define NTASI_ISP_T8142_CAPMETA_BUFFERS   8u
#define NTASI_ISP_T8142_CAPMETA_SIZE      0x29fc0u
#define NTASI_ISP_T8142_CAPMETA_STRIDE    0x2c000u
#define NTASI_ISP_T8142_SENSOR_IMX958     0x958u
#define NTASI_ISP_T8142_CONFIG_INDEX      8u
#define NTASI_ISP_T8142_MLVNR_CONFIG_INDEX 7u
#define NTASI_ISP_T8142_BASE_INPUT_W      1520u
#define NTASI_ISP_T8142_BASE_INPUT_H      1440u
#define T8142_PEER_DOORBELL_PA            0x4a1668000ULL
#define T8142_PEER_DOORBELL_VAL           0x10u

static __forceinline ULONGLONG T8142FwIova(_In_ ULONGLONG Raw)
{
    return Raw & NTASI_ISP_T8142_FW_IOVA_MASK;
}

static BOOLEAN T8142SetfileValidate(_In_reads_bytes_(Len) const uint8_t *Buf, _In_ ULONG Len)
{
    return ntasi_isp_setfile_is_imx958(Buf, Len) ? TRUE : FALSE;
}

static VOID T8142SetfileFixup(_Inout_updates_bytes_(Len) uint8_t *Buf, _In_ ULONG Len)
{
    (VOID)ntasi_isp_setfile_fixup_h17(Buf, Len);
}


/*
 * IMX958 module tuning (setfile) from the user's own macOS installation (not
 * redistributed in source control). Search order prefers the active board's
 * native setfile (determined from live ADT target-type) before falling back:
 *   - j813: isp_2224_01XX.dat -> isp_2226_02XX.dat
 *   - j815: isp_2226_02XX.dat -> isp_2224_01XX.dat
 *   - j704: isp_2226_01XX.dat -> isp_2226_02XX.dat -> isp_2224_01XX.dat
 *
 * Raw 2224 files (magic 0x22240106 BE) receive the idempotent clean-room H17
 * lens-shading stride fixup in-driver before CH_SET_FILE_LOAD; 2226 files are
 * already in H17 form and pass through unchanged.
 */
static const PCWSTR g_T8142J813SetfilePaths[5] = {
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2224_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2226_02XX.dat",
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2226_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple\\isp_2224_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple-isp-imx958-setfile.bin",
};

static const PCWSTR g_T8142J815SetfilePaths[5] = {
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2226_02XX.dat",
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2224_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2226_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple\\isp_2224_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple-isp-imx958-setfile.bin",
};

static const PCWSTR g_T8142J704SetfilePaths[5] = {
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2226_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2226_02XX.dat",
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2224_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple\\isp_2224_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple-isp-imx958-setfile.bin",
};

static BOOLEAN T8142TargetStartsWith(_In_z_ const char *Target, _In_z_ const char *Prefix)
{
    ULONG i = 0u;
    if (Target == NULL || Prefix == NULL)
        return FALSE;
    while (Prefix[i] != '\0') {
        if (Target[i] != Prefix[i])
            return FALSE;
        ++i;
    }
    return TRUE;
}

/*
 * Image circle of the J813/J815 ultra-wide lens, per mille of the binned input
 * width about its centre (matching Linux t8142-j813-isp.dtsi apple,lens-circle = <470>).
 */
#define NTASI_ISP_T8142_LENS_CIRCLE 470u


/* ----------------------------------------------------- Hardware Definitions */

/* PMGR offsets within 0x380700000 */
#define T8142_PS_ISP_SYS       0x2f8u
#define T8142_PS_ISP_CPU       0x4000u
#define T8142_PS_ISP_CPU_CORE0 0x4008u
#define T8142_PS_ISP_FE        0x4018u
#define T8142_PS_ISP_DPRX      0x4020u
#define T8142_PS_ISP_STS0      0x4030u
#define T8142_PS_ISP_BE        0x4048u
#define T8142_PS_ISP_CLR       0x4050u

static const ULONG g_T8142SubDomains[] = {
    T8142_PS_ISP_CPU,
    T8142_PS_ISP_CPU_CORE0,
    T8142_PS_ISP_FE,
    T8142_PS_ISP_DPRX,
    T8142_PS_ISP_STS0,
    T8142_PS_ISP_BE,
    T8142_PS_ISP_CLR,
};

/* Coprocessor registers within 0x4a0000000 (size 0x1801000) */
#define T8142_COPROC_FABRIC_0      0x748u
#define T8142_COPROC_FABRIC_1      0x848u
#define T8142_COPROC_FABRIC_2      0x948u
#define T8142_COPROC_FABRIC_3      0xa50u
#define T8142_COPROC_EDPRCR        0x1010310u
#define T8142_COPROC_RVBAR         0x1050000u
#define T8142_COPROC_QUIESCE       0x1600040u
#define T8142_COPROC_CONTROL       0x1600044u
#define T8142_COPROC_STATUS        0x1600048u
#define T8142_COPROC_RESET_ACK_0   0x1600818u
#define T8142_COPROC_RESET_ACK_1   0x160081cu
#define T8142_COPROC_IRQ_MASK_0    0x1600a00u
#define T8142_COPROC_IRQ_MASK_1    0x1600a04u
#define T8142_COPROC_IRQ_MASK_2    0x1600a08u
#define T8142_COPROC_IRQ_MASK_3    0x1600a0cu
#define T8142_COPROC_QUIESCED      (1u << 25)
#define T8142_COPROC_START         0x10u
#define T8142_COPROC_IN_WFI        0x3u

/* Mbox registers within 0x4a2920000 */
#define T8142_MBOX_IRQ_INT         0x00u
#define T8142_MBOX_IRQ_ENABLE      0x08u
#define T8142_MBOX_IRQ_ENABLE1     0x18u
#define T8142_MBOX_IRQ_ENABLE2     0x38u
#define T8142_MBOX_IRQ_ROUTE       0x73cu
#define T8142_MBOX_IRQ_ENABLE1_VAL 0x70000000u
#define T8142_MBOX_IRQ_ENABLE2_VAL 0x00700000u
#define T8142_MBOX_IRQ_ROUTE_VAL   0x8u
#define T8142_MBOX2_DOORBELL       0x00u
#define T8142_MBOX2_ACK            0x0cu

/* Capture watchdog within 0x4e3b10000 */
#define T8142_WDT_KICK             0x00u
#define T8142_WDT_RELOAD           0x08u
#define T8142_WDT_CLEAR            0x0cu
#define T8142_WDT_RELOAD_VAL       0x244140u

/* DART v2.4 (T8110 layout) registers */
#define T8142_DART_PARAMS2         0x04u
#define T8142_DART_PARAMS2_CTC     (1u << 4)
#define T8142_DART_TLB_CMD         0x80u
#define T8142_DART_TLB_CMD_BUSY    (1u << 31)
#define T8142_DART_TLB_CMD_V2_SID  ((1u << 31) | (1u << 2))
#define T8142_DART_CTC_FLUSH       0x600u
#define T8142_DART_ENABLE_STREAMS  0xc00u
#define T8142_DART_DISABLE_STREAMS 0xc20u
#define T8142_DART_TCR_BASE        0x1000u
#define T8142_DART_TTBR_BASE       0x1400u
#define T8142_DART_ERR_SID_BASE    0x8000u
#define T8142_DART_TCR_TRANSLATE   (1u << 0)
#define T8142_DART_TCR_REMAP_EN    (1u << 7)
#define T8142_DART_TTBR_VALID      (1u << 0)

/* Host-owned streams on dart-isp: SID 0 + remapped {1,2,3,6,7,10,11} -> 0 */
static const ULONG g_T8142RemapSids[] = { 1u, 2u, 3u, 6u, 7u, 10u, 11u };
#define T8142_DART_HOST_SID_MASK   0x0ccfu

/* DAPF slice layout at 0x4a28d0000 */
#define T8142_DAPF_STRIDE          0x40u
#define T8142_DAPF_CTRL0           0x00u
#define T8142_DAPF_CTRL1           0x04u
#define T8142_DAPF_START           0x08u
#define T8142_DAPF_END             0x10u
#define T8142_DAPF_CTRL2           0x20u
#define T8142_DAPF_CTRL0_ISP       0x31u
#define T8142_DAPF_CTRL2_DEFAULT   0xcc3u

/* Fallback T8142 fw_mmio windows (16 KiB aligned, cacheable 1:1) */
typedef struct _T8142_MMIO_WIN {
    ULONGLONG Base;
    ULONGLONG Size;
} T8142_MMIO_WIN;

static const T8142_MMIO_WIN g_T8142FwMmio[] = {
    { 0x220104000ULL, 0x14000ULL },
    { 0x3803c0000ULL, 0x28000ULL },
    { 0x380704000ULL, 0x4000ULL  },
    { 0x380730000ULL, 0x4000ULL  },
    { 0x380e3c000ULL, 0x4000ULL  },
    { 0x382724000ULL, 0x4000ULL  },
    { 0x39062c000ULL, 0x30000ULL },
    { 0x3a1340000ULL, 0x4000ULL  },
    { 0x3a1358000ULL, 0xc000ULL  },
    { 0x421660000ULL, 0x4000ULL  },
};

/* H17 CISP payload constants */
#define T8142_DSID_CLR_BASE0       0x220116000ULL
#define T8142_DSID_CLR_RANGE0      0x2fcu
#define T8142_CLOCK_SCRATCH        0x3803d0ca0ULL
#define T8142_BANDWIDTH_SCRATCH    0x382724000ULL

/* H17 CISP opcodes */
#define H17_CMD_SET_DSID_MULTI_BC  0x3206u
#define H17_CMD_LOCAL_RAW_ENABLE   0x0125u
#define H17_CMD_MASTER_SLAVE_SYNC  0x0138u
#define H17_CMD_AE_FLICKER_FREQ    0x8212u
#define H17_CMD_TNR_BAND0_MOD      0xc11cu
#define H17_CMD_TNR_BAND0_THRESH   0xc11du
#define H17_CMD_TNR_HIGH_STRENGTH  0xc120u

#define H17_POOL_META              0x0u
#define H17_POOL_META_CAPTURE      0x8u
#define H17_POOL_RENDERED_SCL1     0x9u
#define H17_BUFLIST_POOL_CAPMETA   0x2u

#define H17_BOOTARGS_SIZE          0x290u
#define H17_CH_INFO_SIZE           0x190u

/* ----------------------------------------------------- Little-endian helpers */


static BOOLEAN AppleIspT8142Detect(_In_opt_ PCM_RESOURCE_LIST Translated)
{
    if (Translated == NULL || Translated->Count == 0u)
        return TRUE; /* ROOT\AURORA_ISP self-maps T8142 MMIO */

    PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
    ULONG memCount = 0;
    for (ULONG i = 0; i < partial->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
        if (d->Type == CmResourceTypeMemory || d->Type == CmResourceTypeMemoryLarge) {
            if (memCount == 0u &&
                (ULONGLONG)d->u.Memory.Start.QuadPart == NTASI_ISP_T8142_COPROC_PA) {
                return TRUE;
            }
            memCount++;
        }
    }
    return (memCount == 0u) ? TRUE : FALSE;
}


static NTSTATUS AppleIspT8142MapResources(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _In_opt_ PCM_RESOURCE_LIST Translated)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    if (Translated != NULL && Translated->Count > 0u) {
        PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
        for (ULONG i = 0; i < partial->Count; ++i) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
            if (d->Type == CmResourceTypeInterrupt && Device->Gsiv == 0u) {
                Device->Gsiv = d->u.Interrupt.Vector;
                Device->InterruptLevel = (KIRQL)d->u.Interrupt.Level;
                Device->InterruptAffinity = d->u.Interrupt.Affinity;
                Device->InterruptLatched = (d->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0;
                Device->Telemetry.Gsiv = Device->Gsiv;
            }
        }
    }

    s->Coproc  = AppleIspDirectMapPhys(NTASI_ISP_T8142_COPROC_PA, NTASI_ISP_T8142_COPROC_LEN);
    s->Mbox    = AppleIspDirectMapPhys(NTASI_ISP_T8142_MBOX_PA,   NTASI_ISP_T8142_MBOX_LEN);
    s->Gpio    = AppleIspDirectMapPhys(NTASI_ISP_T8142_GPIO_PA,   NTASI_ISP_T8142_GPIO_LEN);
    s->Wdt     = AppleIspDirectMapPhys(NTASI_ISP_T8142_WDT_PA,    NTASI_ISP_T8142_WDT_LEN);
    s->Pmgr    = AppleIspDirectMapPhys(NTASI_ISP_T8142_PMGR_PA,   NTASI_ISP_T8142_PMGR_LEN);
    s->Dart[0] = AppleIspDirectMapPhys(NTASI_ISP_T8142_DART0_PA,  NTASI_ISP_T8142_DART_LEN);
    s->Dart[1] = AppleIspDirectMapPhys(NTASI_ISP_T8142_DART1_PA,  NTASI_ISP_T8142_DART_LEN);
    s->Dart[2] = AppleIspDirectMapPhys(NTASI_ISP_T8142_DART2_PA,  NTASI_ISP_T8142_DART_LEN);
    s->Dapf    = AppleIspDirectMapPhys(NTASI_ISP_T8142_DAPF_PA,   NTASI_ISP_T8142_DAPF_LEN);

    if (!s->Coproc || !s->Mbox || !s->Gpio || !s->Wdt || !s->Pmgr ||
        !s->Dart[0] || !s->Dart[1] || !s->Dart[2] || !s->Dapf) {
        AppleIspT8142UnmapResources(Device);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    s->Mbox2 = s->Mbox + NTASI_ISP_T8142_MBOX2_OFF;
    s->ResourcesMapped = TRUE;
    return STATUS_SUCCESS;
}

static VOID AppleIspT8142UnmapResources(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    if (s->Coproc)  { MmUnmapIoSpace(s->Coproc,  NTASI_ISP_T8142_COPROC_LEN); s->Coproc = NULL; }
    if (s->Mbox)    { MmUnmapIoSpace(s->Mbox,    NTASI_ISP_T8142_MBOX_LEN);   s->Mbox = NULL; s->Mbox2 = NULL; }
    if (s->Gpio)    { MmUnmapIoSpace(s->Gpio,    NTASI_ISP_T8142_GPIO_LEN);   s->Gpio = NULL; }
    if (s->Wdt)     { MmUnmapIoSpace(s->Wdt,     NTASI_ISP_T8142_WDT_LEN);    s->Wdt = NULL; }
    if (s->Pmgr)    { MmUnmapIoSpace(s->Pmgr,    NTASI_ISP_T8142_PMGR_LEN);   s->Pmgr = NULL; }
    if (s->Dart[0]) { MmUnmapIoSpace(s->Dart[0], NTASI_ISP_T8142_DART_LEN);   s->Dart[0] = NULL; }
    if (s->Dart[1]) { MmUnmapIoSpace(s->Dart[1], NTASI_ISP_T8142_DART_LEN);   s->Dart[1] = NULL; }
    if (s->Dart[2]) { MmUnmapIoSpace(s->Dart[2], NTASI_ISP_T8142_DART_LEN);   s->Dart[2] = NULL; }
    if (s->Dapf)    { MmUnmapIoSpace(s->Dapf,    NTASI_ISP_T8142_DAPF_LEN);   s->Dapf = NULL; }
    if (s->FwDataMap) {
        MmUnmapIoSpace(s->FwDataMap, s->FwDataMapSize);
        s->FwDataMap = NULL;
        s->FwDataMapSize = 0;
    }
    if (s->PristineData) {
        ExFreePoolWithTag(s->PristineData, NTASI_ISP_POOL_TAG);
        s->PristineData = NULL;
        s->PristineDataSize = 0;
    }
    s->ResourcesMapped = FALSE;
}

/* ----------------------------------------------------- WDT & ISR Helpers */

static VOID AppleIspT8142WdtKick(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PUCHAR wdt = Device->Direct.Wdt;
    if (wdt == NULL)
        return;
    AppleIspWr32(wdt, T8142_WDT_CLEAR, 0u);
    AppleIspWr32(wdt, T8142_WDT_RELOAD, T8142_WDT_RELOAD_VAL);
    AppleIspWr32(wdt, T8142_WDT_KICK, 1u);
}

static BOOLEAN AppleIspT8142IsrAck(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    if (!s->Mbox || !s->Mbox2 || !s->PmgrSubUp)
        return FALSE;
    ULONG pending = AppleIspRd32(s->Mbox, T8142_MBOX_IRQ_INT);
    if (pending == 0u)
        return FALSE;
    AppleIspWr32(s->Mbox2, T8142_MBOX2_ACK, pending);
    KeInsertQueueDpc(&Device->Dpc, NULL, NULL);
    return TRUE;
}

/* ----------------------------------------------------- PMGR Power Helpers */


static VOID T8142DartFlushSid0(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

    for (ULONG d = 0; d < 3u; ++d) {
        PUCHAR dart = S->Dart[d];
        if (!dart)
            continue;
        AppleIspWr32(dart, T8142_DART_TLB_CMD, T8142_DART_TLB_CMD_V2_SID);
        for (ULONG tries = 0; tries < 2000u; ++tries) {
            if ((AppleIspRd32(dart, T8142_DART_TLB_CMD) & T8142_DART_TLB_CMD_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(5);
        }
        if (S->DartHasCtc[d])
            AppleIspWr32(dart, T8142_DART_CTC_FLUSH, 0u);
    }
    __dsb(_ARM64_BARRIER_SY);
}

static VOID T8142DartCaptureErrors(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    for (ULONG d = 0; d < 3u; ++d) {
        if (!S->Dart[d])
            continue;
        ULONG err = AppleIspRd32(S->Dart[d], T8142_DART_ERR_SID_BASE);
        S->DartErr[d] = err;
        if (err != 0u) {
            ULONG lo = AppleIspRd32(S->Dart[d], T8142_DART_ERR_SID_BASE + 8u);
            ULONG hi = AppleIspRd32(S->Dart[d], T8142_DART_ERR_SID_BASE + 12u);
            NTASI_ISP_ERR("T8142 DART%lu FAULT sid0 status=0x%08lx addr=0x%08lx%08lx",
                          d, err, hi, lo);
        }
    }
}


static NTSTATUS T8142DartGetL2(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                               _In_ ULONG L1Idx,
                               _In_ BOOLEAN Create,
                               _Out_ volatile ULONGLONG **OutL2)
{
    *OutL2 = NULL;
    if (L1Idx >= 2048u)
        return STATUS_INVALID_PARAMETER;

    for (ULONG i = 0; i < S->L2Count; ++i) {
        if (S->L2[i].L1Index == L1Idx) {
            *OutL2 = S->L2[i].Table;
            return STATUS_SUCCESS;
        }
    }
    if (!Create)
        return STATUS_NOT_FOUND;
    if (S->L2Count >= NTASI_ISP_DIRECT_L2_MAX)
        return STATUS_INSUFFICIENT_RESOURCES;

    PVOID alloc = NULL;
    volatile ULONGLONG *tbl = NULL;
    ULONGLONG phys = 0;
    NTSTATUS st = AppleIspDirectDartAllocTable(&alloc, &tbl, &phys);
    if (!NT_SUCCESS(st))
        return st;

    uint64_t desc = 0;
    if (!ntasi_isp_dart_table_descriptor_encode(phys, &desc)) {
        MmFreeContiguousMemorySpecifyCache(alloc, NTASI_ISP_DART_PAGE_SIZE, MmNonCached);
        return STATUS_INVALID_ADDRESS;
    }

    S->L2[S->L2Count].Allocation = alloc;
    S->L2[S->L2Count].Table = tbl;
    S->L2[S->L2Count].L1Index = L1Idx;
    S->L2Count++;

    KeMemoryBarrier();
    S->L1[L1Idx] = desc;
    KeMemoryBarrier();
    *OutL2 = tbl;
    return STATUS_SUCCESS;
}

static NTSTATUS T8142DartMapRange(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                                  _In_ ULONGLONG Iova,
                                  _In_ ULONGLONG Phys,
                                  _In_ ULONGLONG Size,
                                  _In_ uint64_t ExtraFlags)
{
    Iova = T8142FwIova(Iova);
    if ((Iova & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Phys & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Size & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_INVALID_PARAMETER;

    ULONGLONG pages = Size >> 14;
    for (ULONGLONG i = 0; i < pages; ++i) {
        ULONGLONG curIova = Iova + (i << 14);
        ULONGLONG curPhys = Phys + (i << 14);
        ULONG l1Idx = (ULONG)((curIova >> 25) & 0x7ffu);
        ULONG l2Idx = (ULONG)((curIova >> 14) & 0x7ffu);
        volatile ULONGLONG *l2 = NULL;

        NTSTATUS st = T8142DartGetL2(S, l1Idx, TRUE, &l2);
        if (!NT_SUCCESS(st))
            return st;

        uint64_t pte = 0;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, curPhys, ExtraFlags, &pte) !=
            NTASI_DART_OK)
            return STATUS_INVALID_ADDRESS;
        l2[l2Idx] = pte;
    }

    if (S->DartActive)
        T8142DartFlushSid0(S);
    return STATUS_SUCCESS;
}

static VOID T8142DartUnmapRange(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                                _In_ ULONGLONG Iova,
                                _In_ ULONGLONG Size)
{
    if (!S->L1 || Size == 0ULL)
        return;
    Iova = T8142FwIova(Iova);
    ULONGLONG pages = Size >> 14;
    for (ULONGLONG i = 0; i < pages; ++i) {
        ULONGLONG curIova = Iova + (i << 14);
        ULONG l1Idx = (ULONG)((curIova >> 25) & 0x7ffu);
        ULONG l2Idx = (ULONG)((curIova >> 14) & 0x7ffu);
        volatile ULONGLONG *l2 = NULL;
        if (NT_SUCCESS(T8142DartGetL2(S, l1Idx, FALSE, &l2)))
            l2[l2Idx] = 0ULL;
    }
    if (S->DartActive)
        T8142DartFlushSid0(S);
}

static VOID T8142ProgramDapf(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    if (!S->Dapf)
        return;

    if (S->Adt.IspDapfCount > 0u) {
        for (ULONG i = 0; i < S->Adt.IspDapfCount && i < 16u; ++i) {
            ULONG off = i * T8142_DAPF_STRIDE;
            ULONG r20 = S->Adt.IspDapf[i].R20 ? S->Adt.IspDapf[i].R20 : T8142_DAPF_CTRL2_DEFAULT;
            AppleIspWr32(S->Dapf, off + T8142_DAPF_CTRL0, T8142_DAPF_CTRL0_ISP);
            AppleIspWr32(S->Dapf, off + T8142_DAPF_CTRL1, 0u);
            AppleIspWr64(S->Dapf, off + T8142_DAPF_START, S->Adt.IspDapf[i].Start);
            AppleIspWr64(S->Dapf, off + T8142_DAPF_END,   S->Adt.IspDapf[i].End);
            AppleIspWr32(S->Dapf, off + T8142_DAPF_CTRL2, r20);
        }
    } else {
        for (ULONG i = 0; i < RTL_NUMBER_OF(g_T8142FwMmio); ++i) {
            ULONG off = i * T8142_DAPF_STRIDE;
            AppleIspWr32(S->Dapf, off + T8142_DAPF_CTRL0, T8142_DAPF_CTRL0_ISP);
            AppleIspWr32(S->Dapf, off + T8142_DAPF_CTRL1, 0u);
            AppleIspWr64(S->Dapf, off + T8142_DAPF_START, g_T8142FwMmio[i].Base);
            AppleIspWr64(S->Dapf, off + T8142_DAPF_END,
                      g_T8142FwMmio[i].Base + g_T8142FwMmio[i].Size - 1ULL);
            AppleIspWr32(S->Dapf, off + T8142_DAPF_CTRL2, T8142_DAPF_CTRL2_DEFAULT);
        }
    }
    __dsb(_ARM64_BARRIER_SY);
}

static NTSTATUS T8142DartInitAndMap(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    NTSTATUS st;

    if (!s->L1) {
        st = AppleIspDirectDartAllocTable(&s->L1Alloc, &s->L1, &s->L1Phys);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Restore pristine __DATA before mapping & booting */
    if (s->FwDataMap && s->PristineData) {
        RtlCopyMemory(s->FwDataMap, s->PristineData, s->PristineDataSize);
        __dsb(_ARM64_BARRIER_SY);
    }

    /* Map preloaded __TEXT (RO) and __DATA (RW) at their 36-bit IOVAs (0x0 / 0xe50000) */
    st = T8142DartMapRange(s, s->Adt.IspText.Iova, s->Adt.IspText.Phys,
                           AppleIspAlignUp(s->Adt.IspText.Size, NTASI_ISP_DART_PAGE_SIZE),
                           0ULL);
    if (!NT_SUCCESS(st))
        return st;

    st = T8142DartMapRange(s, s->Adt.IspData.Iova, s->Adt.IspData.Phys,
                           AppleIspAlignUp(s->Adt.IspData.Size, NTASI_ISP_DART_PAGE_SIZE),
                           0ULL);
    if (!NT_SUCCESS(st))
        return st;

    /* Allocate & map isp-heap tail [data_top, HEAP_TOP) = [0x16ec000, 0x1800000) */
    ULONGLONG dataTop = AppleIspAlignUp(s->Adt.IspData.Iova + s->Adt.IspData.Size,
                                     NTASI_ISP_DART_PAGE_SIZE);
    if (dataTop < NTASI_ISP_T8142_HEAP_TOP) {
        ULONGLONG tailSize = NTASI_ISP_T8142_HEAP_TOP - dataTop;
        if (!s->MainTailAlloc) {
            PHYSICAL_ADDRESS low, high, bound;
            low.QuadPart = 0;
            high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
            bound.QuadPart = 0;
            SIZE_T allocSz = (SIZE_T)tailSize + NTASI_ISP_DART_PAGE_SIZE;
            PVOID raw = MmAllocateContiguousMemorySpecifyCache(
                allocSz, low, high, bound, MmCached);
            if (!raw)
                return STATUS_INSUFFICIENT_RESOURCES;
            PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
            ULONGLONG alignedPa = AppleIspAlignUp((ULONGLONG)rawPa.QuadPart, NTASI_ISP_DART_PAGE_SIZE);
            SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)rawPa.QuadPart);
            s->MainTailAlloc = raw;
            s->MainTailVirt = (PUCHAR)raw + delta;
            s->MainTailPhys.QuadPart = (LONGLONG)alignedPa;
            s->MainTailIova = dataTop;
            s->MainTailSize = tailSize;
        }
        RtlZeroMemory(s->MainTailVirt, (SIZE_T)s->MainTailSize);
        __dsb(_ARM64_BARRIER_SY);
        st = T8142DartMapRange(s, s->MainTailIova, (ULONGLONG)s->MainTailPhys.QuadPart,
                               s->MainTailSize, 0ULL);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Map all 10 fw_mmio windows 1:1 CACHEABLE (NO_CACHE=0 avoids PMP SError!) */
    for (ULONG i = 0; i < RTL_NUMBER_OF(g_T8142FwMmio); ++i) {
        st = T8142DartMapRange(s, g_T8142FwMmio[i].Base, g_T8142FwMmio[i].Base,
                               g_T8142FwMmio[i].Size, 0ULL);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Program all three isp_dart instances (SID 0 + remaps 1,2,3,6,7,10,11 -> 0) */
    ULONG ttbrVal = (ULONG)(((s->L1Phys >> 14) << 2) | T8142_DART_TTBR_VALID);
    for (ULONG d = 0; d < 3u; ++d) {
        PUCHAR dart = s->Dart[d];
        s->DartHasCtc[d] = (AppleIspRd32(dart, T8142_DART_PARAMS2) & T8142_DART_PARAMS2_CTC) != 0u;

        /* Disable SID 0 before rewriting TTBR/TCR */
        AppleIspWr32(dart, T8142_DART_TCR_BASE + 0u, 0u);
        AppleIspWr32(dart, T8142_DART_TTBR_BASE + 0u, 0u);

        /* Remap secondary ISP streams {1,2,3,6,7,10,11} -> SID 0 */
        for (ULONG r = 0; r < RTL_NUMBER_OF(g_T8142RemapSids); ++r) {
            ULONG sid = g_T8142RemapSids[r];
            AppleIspWr32(dart, T8142_DART_TTBR_BASE + sid * 4u, 0u);
            AppleIspWr32(dart, T8142_DART_TCR_BASE + sid * 4u, T8142_DART_TCR_REMAP_EN);
        }

        /* Install SID 0 3-level L1 root table and enable translation */
        AppleIspWr32(dart, T8142_DART_TTBR_BASE + 0u, ttbrVal);
        AppleIspWr32(dart, T8142_DART_TCR_BASE + 0u, T8142_DART_TCR_TRANSLATE);

        /* RMW ENABLE_STREAMS so exclave SIDs 4/5/8/9 and bypass SID 15 stay intact */
        ULONG en = AppleIspRd32(dart, T8142_DART_ENABLE_STREAMS);
        AppleIspWr32(dart, T8142_DART_ENABLE_STREAMS, en | T8142_DART_HOST_SID_MASK);
    }

    s->DartActive = TRUE;
    T8142DartFlushSid0(s);
    T8142ProgramDapf(s);

    AppleIspAdvancePhase(Device, NtasiIspPhaseDartAdopted);
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareMappingVerified);
    return STATUS_SUCCESS;
}

static VOID T8142DartDeactivateAndFree(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    if (S->DartActive && S->PmgrSysUp) {
        for (ULONG d = 0; d < 3u; ++d) {
            PUCHAR dart = S->Dart[d];
            if (!dart)
                continue;
            AppleIspWr32(dart, T8142_DART_DISABLE_STREAMS, T8142_DART_HOST_SID_MASK);
            AppleIspWr32(dart, T8142_DART_TCR_BASE, 0u);
            AppleIspWr32(dart, T8142_DART_TTBR_BASE, 0u);
            for (ULONG r = 0; r < RTL_NUMBER_OF(g_T8142RemapSids); ++r) {
                ULONG sid = g_T8142RemapSids[r];
                AppleIspWr32(dart, T8142_DART_TCR_BASE + sid * 4u, 0u);
            }
        }
        T8142DartFlushSid0(S);
        S->DartActive = FALSE;
    }

    for (ULONG i = 0; i < S->L2Count; ++i) {
        if (S->L2[i].Allocation) {
            MmFreeContiguousMemorySpecifyCache(S->L2[i].Allocation,
                                               NTASI_ISP_DART_PAGE_SIZE,
                                               MmNonCached);
        }
    }
    RtlZeroMemory(S->L2, sizeof(S->L2));
    S->L2Count = 0;

    if (S->L1Alloc) {
        MmFreeContiguousMemorySpecifyCache(S->L1Alloc, NTASI_ISP_DART_PAGE_SIZE, MmNonCached);
        S->L1Alloc = NULL;
        S->L1 = NULL;
        S->L1Phys = 0;
    }

    if (S->MainTailAlloc) {
        MmFreeContiguousMemorySpecifyCache(
            S->MainTailAlloc, (SIZE_T)S->MainTailSize + NTASI_ISP_DART_PAGE_SIZE, MmCached);
        S->MainTailAlloc = NULL;
        S->MainTailVirt = NULL;
        S->MainTailSize = 0;
    }
}

/* ----------------------------------------------------- Surface Allocation */


static NTSTATUS T8142ResetAndStage1(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    NTSTATUS st;

    /* 1. Raise isp_sys first (DART lives inside isp_sys) */
    st = AppleIspDirectPmgrSet("T8142", s->Pmgr, T8142_PS_ISP_SYS, NTASI_ISP_PMGR_PS_ACTIVE);
    if (!NT_SUCCESS(st))
        return st;
    s->PmgrSysUp = TRUE;

    /* 2. Init 3-level DART + map firmware/heap/10 cacheable fw_mmio + DAPF */
    st = T8142DartInitAndMap(Device);
    if (!NT_SUCCESS(st))
        return st;

    /* 3. Raise remaining 7 T8142 ISP PMGR domains in parent-first order */
    st = AppleIspDirectSubDomainsUp(Device, "T8142", s->Pmgr, g_T8142SubDomains,
                                    RTL_NUMBER_OF(g_T8142SubDomains));
    if (!NT_SUCCESS(st))
        return st;
    AppleIspAdvancePhase(Device, NtasiIspPhasePowerDomainsUp);

    /* Re-apply DAPF after power-up (t8142 apple,restore-on-power-up) */
    T8142ProgramDapf(s);

    /* 4. ISP17a coprocessor reset (Linux isp_reset_coproc_t8140) */
    AppleIspWr32(s->Coproc, T8142_COPROC_EDPRCR, 2u);
    BOOLEAN cleared = FALSE;
    for (ULONG i = 0; i < 100u; ++i) {
        if ((AppleIspRd32(s->Coproc, T8142_COPROC_EDPRCR) & 2u) == 0u) {
            cleared = TRUE;
            break;
        }
        AppleIspDelayMs(1);
    }
    if (!cleared) {
        NTASI_ISP_ERR("T8142 EDPRCR did not clear");
        return STATUS_IO_TIMEOUT;
    }
    AppleIspDelayMs(50);

    AppleIspWr32(s->Coproc, T8142_COPROC_FABRIC_0, 0xffffffffu);
    AppleIspWr32(s->Coproc, T8142_COPROC_FABRIC_1, 0xffffffffu);
    AppleIspWr32(s->Coproc, T8142_COPROC_FABRIC_2, 0xffffffffu);
    AppleIspWr32(s->Coproc, T8142_COPROC_FABRIC_3, 0xffffffffu);

    AppleIspWr32(s->Coproc, T8142_COPROC_IRQ_MASK_0, 0xffffffffu);
    AppleIspWr32(s->Coproc, T8142_COPROC_IRQ_MASK_1, 0xffffffffu);
    AppleIspWr32(s->Coproc, T8142_COPROC_IRQ_MASK_2, 0xffffffffu);
    AppleIspWr32(s->Coproc, T8142_COPROC_IRQ_MASK_3, 0xffffffffu);

    for (ULONG i = 0; i < 8u; ++i) {
        (VOID)AppleIspRd32(s->Coproc, T8142_COPROC_RESET_ACK_0);
        (VOID)AppleIspRd32(s->Coproc, T8142_COPROC_RESET_ACK_1);
    }
    AppleIspDelayMs(50);
    AppleIspAdvancePhase(Device, NtasiIspPhaseCoprocReset);

    /* Preserve/restore RVBAR across cold restarts */
    ULONGLONG rvbar = AppleIspRd64(s->Coproc, T8142_COPROC_RVBAR);
    if (s->SavedRvbar == 0ULL) {
        s->SavedRvbar = rvbar & ~1ULL;
        if (s->SavedRvbar == 0ULL)
            s->SavedRvbar = s->Adt.IspText.Remap;
    }
    if ((rvbar & 1ULL) == 0ULL && s->SavedRvbar != 0ULL) {
        AppleIspWr64(s->Coproc, T8142_COPROC_RVBAR, s->SavedRvbar | 1ULL);
    }

    /* 5. Scratch handshake (boot_mode = 1 in GPIO[6], mbox[0x08] = 0, CONTROL = 0 -> 0x10) */
    for (ULONG i = 0; i < 8u; ++i)
        AppleIspWr32(s->Gpio, i * 4u, (i == 6u) ? 1u : 0u);
    AppleIspWr32(s->Mbox, T8142_MBOX_IRQ_ENABLE, 0u);

    AppleIspWr32(s->Coproc, T8142_COPROC_CONTROL, 0u);
    __dsb(_ARM64_BARRIER_SY);
    AppleIspWr32(s->Coproc, T8142_COPROC_CONTROL, T8142_COPROC_START);
    s->CoprocStarted = TRUE;

    st = AppleIspDirectPollGpio("T8142", s->Gpio, 7u, NTASI_ISP_FW_MAGIC_ALIVE, 1000u);
    if (!NT_SUCCESS(st)) {
        T8142DartCaptureErrors(s);
        return st;
    }

    Device->Telemetry.Stage1Magic = NTASI_ISP_FW_MAGIC_ALIVE;
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareAlive);
    return STATUS_SUCCESS;
}

static NTSTATUS T8142Stage2(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    NTSTATUS st;

    ULONG numChans   = AppleIspRd32(s->Gpio, 0u * 4u);
    ULONG argsOffset = AppleIspRd32(s->Gpio, 1u * 4u);
    ULONG descFlags  = AppleIspRd32(s->Gpio, 2u * 4u);
    ULONG extraSize  = AppleIspRd32(s->Gpio, 3u * 4u);

    Device->Telemetry.ChannelCount = numChans;
    Device->Telemetry.ChannelCountExpected = (numChans == 7u) ? 1u : 0u;
    Device->Telemetry.ExtraHeapSize = extraSize;

    if (numChans == 0u || numChans > NTASI_ISP_IPC_MAX_CHANNELS ||
        (descFlags & 2u) == 0u || extraSize == 0u || extraSize > (512u * 1024u * 1024u)) {
        NTASI_ISP_ERR("T8142 Stage2 invalid: chans=%lu argsOff=0x%lx flags=0x%lx extra=0x%lx",
                      numChans, argsOffset, descFlags, extraSize);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    st = AppleIspDirectSurfaceCreate(Device, NTASI_ISP_FIRMWARE_IPC_SIZE, &Device->IpcSurface);
    if (!NT_SUCCESS(st))
        return st;
    st = AppleIspDirectSurfaceCreate(Device, NTASI_ISP_FIRMWARE_DATA_SIZE, &Device->DataSurface);
    if (!NT_SUCCESS(st))
        return st;
    st = AppleIspDirectSurfaceCreateChunked(Device, extraSize, &Device->ExtraSurface, &s->ExtraChunks);
    if (!NT_SUCCESS(st))
        return st;

    AppleIspAdvancePhase(Device, NtasiIspPhaseSurfacesMapped);

    /* Layout inside IPC surface for H17 0x290-byte bootargs */
    ULONGLONG argsOffInSurf = (ULONGLONG)argsOffset + 0x40ULL;
    ULONGLONG cmdOffInSurf  = argsOffInSurf + H17_BOOTARGS_SIZE + 0x40ULL;
    /* Command area needs room for 16 META + 8 CAPMETA + 16 RENDER = 40 * 0x40 + 0x10 = 0xa10 */
    if (cmdOffInSurf + 0xb00ULL > Device->IpcSurface.Size) {
        NTASI_ISP_ERR("T8142 Stage2 argsOffset=0x%lx does not fit IPC surface", argsOffset);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    Device->Layout.args_offset_in_surface = argsOffInSurf;
    Device->Layout.args_iova = Device->IpcSurface.Iova + argsOffInSurf;
    Device->Layout.cmd_offset_in_surface = cmdOffInSurf;
    Device->Layout.cmd_iova = Device->IpcSurface.Iova + cmdOffInSurf;
    Device->Layout.cmd_space = Device->IpcSurface.Size - cmdOffInSurf;
    Device->CommandIova = Device->Layout.cmd_iova;
    Device->CommandBlock = (PUCHAR)Device->IpcSurface.Virtual + cmdOffInSurf;

    /* Populate struct isp_firmware_bootargs_h16 (0x290 bytes, Linux isp-fw.c:663) */
    PUCHAR ba = (PUCHAR)Device->IpcSurface.Virtual + argsOffInSurf;
    RtlZeroMemory(ba, H17_BOOTARGS_SIZE);
    AppleIspPut64(ba + 0x08u, Device->IpcSurface.Iova);
    AppleIspPut64(ba + 0x10u, NTASI_ISP_T8142_HEAP_TOP & 0xffffffffULL);
    AppleIspPut64(ba + 0x18u, NTASI_ISP_T8142_SHARED_SIZE);
    AppleIspPut64(ba + 0x20u, Device->ExtraSurface.Iova);
    AppleIspPut64(ba + 0x28u, Device->ExtraSurface.Size);
    AppleIspPut32(ba + 0x30u, s->Adt.IspPlatformId);
    AppleIspPut64(ba + 0x50u, (ULONGLONG)argsOffset + 1ULL); /* ipc_queue_size */
    AppleIspPut32(ba + 0x68u, 0x40u);                        /* unk_68 */
    ba[0x70u + 0xb0u] = 1u;                               /* no_optical_card_id */
    __dsb(_ARM64_BARRIER_SY);

    AppleIspWr32(s->Gpio, 0u * 4u, (ULONG)(Device->Layout.args_iova & 0xffffffffULL));
    AppleIspWr32(s->Gpio, 1u * 4u, (ULONG)(Device->Layout.args_iova >> 32));
    __dsb(_ARM64_BARRIER_SY);
    AppleIspWr32(s->Gpio, 7u * 4u, NTASI_ISP_FW_MAGIC_REQUEST);

    st = AppleIspDirectPollGpio("T8142", s->Gpio, 7u, NTASI_ISP_FW_MAGIC_ALIVE, 1000u);
    if (!NT_SUCCESS(st)) {
        T8142DartCaptureErrors(s);
        return st;
    }

    AppleIspAdvancePhase(Device, NtasiIspPhaseStage2Complete);
    return STATUS_SUCCESS;
}

static NTSTATUS T8142Stage3(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    ULONGLONG rawTable = (ULONGLONG)AppleIspRd32(s->Gpio, 0u * 4u) |
                         ((ULONGLONG)AppleIspRd32(s->Gpio, 1u * 4u) << 32);
    ULONGLONG tableIova = T8142FwIova(rawTable);
    ULONGLONG tableSize = (ULONGLONG)Device->Telemetry.ChannelCount * NTASI_ISP_CHAN_DESC_SIZE;

    if (tableIova < Device->IpcSurface.Iova ||
        tableIova - Device->IpcSurface.Iova + tableSize > Device->IpcSurface.Size) {
        NTASI_ISP_ERR("T8142 Stage3 channel table 0x%I64x outside IPC", tableIova);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    /* Mask firmware's 36-bit IOVAs in a local copy before parsing */
    ULONGLONG tableOff = tableIova - Device->IpcSurface.Iova;
    UCHAR localTable[NTASI_ISP_IPC_MAX_CHANNELS * NTASI_ISP_CHAN_DESC_SIZE];
    if (tableSize > sizeof(localTable))
        return STATUS_DEVICE_PROTOCOL_ERROR;
    RtlCopyMemory(localTable, (PUCHAR)Device->IpcSurface.Virtual + tableOff, (SIZE_T)tableSize);

    for (ULONG i = 0; i < Device->Telemetry.ChannelCount; ++i) {
        PUCHAR desc = localTable + i * NTASI_ISP_CHAN_DESC_SIZE;
        ULONGLONG ciova = (ULONGLONG)desc[0x50] | ((ULONGLONG)desc[0x51] << 8) |
                          ((ULONGLONG)desc[0x52] << 16) | ((ULONGLONG)desc[0x53] << 24) |
                          ((ULONGLONG)desc[0x54] << 32) | ((ULONGLONG)desc[0x55] << 40) |
                          ((ULONGLONG)desc[0x56] << 48) | ((ULONGLONG)desc[0x57] << 56);
        AppleIspPut64(desc + 0x50u, T8142FwIova(ciova));
    }

    int parsed = ntasi_isp_channel_table_parse(
        localTable, (size_t)tableSize,
        Device->Telemetry.ChannelCount,
        Device->IpcSurface.Iova, Device->IpcSurface.Size,
        &Device->Channels);
    if (parsed != NTASI_ISP_IPC_OK) {
        NTASI_ISP_ERR("T8142 Stage3 channel table parse failed (%d)", parsed);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    /* Log resolved channels for diagnostics */
    for (ULONG i = 0; i < Device->Channels.count; ++i) {
        const struct ntasi_isp_channel *ch = &Device->Channels.channels[i];
        AppleIspDirectLogStr(s, "CH "); AppleIspDirectLogStr(s, ch->name);
        AppleIspDirectLogStr(s, " t="); AppleIspDirectLogHex(s, ch->type);
        AppleIspDirectLogStr(s, " s="); AppleIspDirectLogHex(s, ch->src);
        AppleIspDirectLogStr(s, " n="); AppleIspDirectLogHex(s, ch->num);
        AppleIspDirectLogStr(s, " iova=0x"); AppleIspDirectLogHex(s, ch->iova);
        AppleIspDirectLogStr(s, "\n");
    }

    /* Pre-ACK every slot of every COMMAND ring */
    for (ULONG i = 0; i < Device->Channels.count; ++i) {
        struct ntasi_isp_channel *ch = &Device->Channels.channels[i];
        if (ch->type != NTASI_ISP_IPC_CHAN_TYPE_COMMAND)
            continue;
        for (ULONG j = 0; j < ch->num; ++j) {
            PUCHAR slot = AppleIspDirectRingSlot(Device, ch, j);
            RtlZeroMemory(slot, NTASI_ISP_IPC_MESSAGE_SIZE);
            ntasi_isp_message_encode_arg0(slot, NTASI_ISP_IPC_FLAG_ACK);
        }
    }
    __dsb(_ARM64_BARRIER_SY);

    AppleIspWr32(s->Gpio, 3u * 4u, NTASI_ISP_FW_MAGIC_ALIVE);
    NTSTATUS st = AppleIspDirectPollGpio("T8142", s->Gpio, 3u, 0u, 2000u);
    if (!NT_SUCCESS(st)) {
        T8142DartCaptureErrors(s);
        AppleIspDirectLogAppend(s, "STAGE3_TIMEOUT\n", 15u);
        return st;
    }

    /* Enable T8142 mailbox IRQ routing */
    AppleIspWr32(s->Mbox, T8142_MBOX_IRQ_ENABLE,  0xfu);
    AppleIspWr32(s->Mbox, T8142_MBOX_IRQ_ENABLE1, T8142_MBOX_IRQ_ENABLE1_VAL);
    AppleIspWr32(s->Mbox, T8142_MBOX_IRQ_ENABLE2, T8142_MBOX_IRQ_ENABLE2_VAL);
    AppleIspWr32(s->Mbox, T8142_MBOX_IRQ_ROUTE,   T8142_MBOX_IRQ_ROUTE_VAL);

    AppleIspAdvancePhase(Device, NtasiIspPhaseChannelsResolved);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- H17 CISP Startup & Sensor ID */

static NTSTATUS T8142StartAndIdentify(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PUCHAR blk = Device->CommandBlock;
    size_t spc = (size_t)Device->Layout.cmd_space;
    NTSTATUS st;
    size_t len;

    /* 1. PRINT_ENABLE(1) (INOUT 0xc) */
    len = ntasi_isp_cmd_print_enable(blk, spc, 1u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    /* 2. SET_DSID_CLR_MULTI_BC (0x3206): count=1, range=0x2fc, base=0x220116000 */
    RtlZeroMemory(blk, 0x18u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_SET_DSID_MULTI_BC));
    blk[0x08u] = 1u;
    AppleIspPut32(blk + 0x0cu, T8142_DSID_CLR_RANGE0);
    AppleIspPut64(blk + 0x10u, T8142_DSID_CLR_BASE0);
    st = AppleIspDirectCommandSend(Device, 0x18u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 3. PMP_CTRL_SET */
    len = ntasi_isp_cmd_pmp_ctrl_set(blk, spc,
                                     T8142_CLOCK_SCRATCH, 0ULL, 0u, 8u,
                                     T8142_BANDWIDTH_SCRATCH, 0ULL, 0u, 8u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 4. START(0) */
    len = ntasi_isp_cmd_start(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    AppleIspAdvancePhase(Device, NtasiIspPhaseCommandChannelLive);

    /* 4b. Attach ANE peer endpoint (MLVNR) after START, before channel commands. */
    AppleIspAneAttach(Device);

    /* 5. CONFIG_GET */
    len = ntasi_isp_cmd_config_get(blk, spc);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;
    struct ntasi_isp_config_get_result cfg;
    if (ntasi_isp_cmd_config_get_decode(blk, spc, &cfg)) {
        Device->Telemetry.TimestampFrequency = cfg.timestamp_freq;
    }

    /* 6. CH_INFO_GET (H17 0x190-byte form) */
    RtlZeroMemory(blk, H17_CH_INFO_SIZE);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_INFO_GET));
    AppleIspPut32(blk + 0x08u, 0u);
    st = AppleIspDirectCommandSend(Device, H17_CH_INFO_SIZE, H17_CH_INFO_SIZE);
    if (!NT_SUCCESS(st))
        return st;

    struct ntasi_isp_ch_info_result info;
    if (!ntasi_isp_cmd_ch_info_decode(blk, NTASI_ISP_CMD_SIZE_CH_INFO, &info))
        return STATUS_DEVICE_PROTOCOL_ERROR;

    Device->Telemetry.SensorVersion = info.version;
    Device->Telemetry.PresetCount = info.num_presets;

    /* 7. Cache MLVNR full-resolution sensor config (preset 7) geometry if present. */
    Device->Direct.MlvnrInputW = 0u;
    Device->Direct.MlvnrInputH = 0u;
    if (info.num_presets > NTASI_ISP_T8142_MLVNR_CONFIG_INDEX) {
        len = ntasi_isp_cmd_ch_camera_config_get_h17(
            blk, spc, 0u, NTASI_ISP_T8142_MLVNR_CONFIG_INDEX);
        if (len != 0u &&
            NT_SUCCESS(AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len))) {
            struct ntasi_isp_camera_config_result mlCfg;
            if (ntasi_isp_cmd_ch_camera_config_decode_h17(
                    blk, len, 0u, NTASI_ISP_T8142_MLVNR_CONFIG_INDEX, &mlCfg)) {
                Device->Direct.MlvnrInputW = mlCfg.out_width;
                Device->Direct.MlvnrInputH = mlCfg.out_height;
                NTASI_ISP_INFO("T8142 MLVNR config %u geometry %ux%u",
                               NTASI_ISP_T8142_MLVNR_CONFIG_INDEX,
                               mlCfg.out_width, mlCfg.out_height);
            }
        }
    }

    NTASI_ISP_INFO("T8142 sensor version=0x%04lx presets=%lu sn='%s'",
                   info.version, info.num_presets, info.module_sn);

    AppleIspAdvancePhase(Device, NtasiIspPhaseSensorIdentified);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleIspT8142Bring(_Inout_ PNTASI_ISP_DEVICE Device)
{
    NTSTATUS st;

    st = AppleIspDirectLoadAdtAndSnapshot(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    if (ntasi_isp_iova_init(&Device->Iova, NTASI_ISP_T8142_HEAP_TOP,
                            NTASI_ISP_T8142_DART_VM_SIZE) != NTASI_ISP_IOVA_OK) {
        st = STATUS_INVALID_PARAMETER;
        goto fail;
    }

    st = T8142ResetAndStage1(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T8142Stage2(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T8142Stage3(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T8142StartAndIdentify(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    return STATUS_SUCCESS;

fail:
    AppleIspRecordFailure(Device, st);
    return st;
}

/* ----------------------------------------------------- H17 IMX958 Capture Config */

static NTSTATUS AppleIspT8142ConfigureCapture(_Inout_ PNTASI_ISP_DEVICE Device,
                                       _In_ ULONG ModeIndex)
{
    const struct ntasi_isp_mode *mode = &ntasi_isp_j414s_modes[ModeIndex];
    struct ntasi_isp_frame_geometry geo;
    PUCHAR blk;
    size_t spc;
    NTSTATUS st;
    size_t len;

    if (!ntasi_isp_mode_geometry(ModeIndex, &geo))
        return STATUS_INVALID_PARAMETER;

    /*
     * H17 ISP firmware accumulates SHAREDMALLOC buffers across streams without
     * releasing them until cold shutdown (matching Linux fw_restart = true).
     * Cleanly cold-restart the coprocessor when shared allocations grow high or
     * after any command timeout so repeated open/close cycles never exhaust the
     * pool or hit CImageFlowH17.cpp hithOutputBuffer != 0.
     */
    if (Device->Direct.NeedColdRestart ||
        Device->SharedSurfaceCount > 180u ||
        Device->Telemetry.CommandTimeouts > 0u) {
        st = AppleIspDirectColdRestart(Device);
        if (!NT_SUCCESS(st))
            return st;
    } else if (!Device->Direct.AneSet && !Device->Direct.AneFailed &&
               !Device->Direct.MlvnrDisabled && !Device->Direct.ChannelConfigured &&
               Device->Telemetry.Phase >= (ULONG)NtasiIspPhaseCommandChannelLive) {
        /*
         * Windows PnP may start AppleIsp before AppleAne registers its peer
         * callback. Retry attaching once before the first channel configure.
         */
        AppleIspAneAttach(Device);
    }

    blk = Device->CommandBlock;
    spc = (size_t)Device->Layout.cmd_space;

    /* Select IMX958 config 8 (1520x1440) or config 7 (MLVNR 3040x2880) crop. */
    ULONG cropX, cropY, cropW, cropH;
    ULONG cfgIndex = NTASI_ISP_T8142_CONFIG_INDEX;
    BOOLEAN useMlvnr = AppleIspAneMlvnrUsable(Device);
    if ((ULONGLONG)mode->output_width * 9ULL == (ULONGLONG)mode->output_height * 16ULL) {
        /* 16:9 (1280x720, 1920x1080) -> preset0 / preset3 */
        cropX = 0u;  cropY = 292u; cropW = 1520u; cropH = 856u;
    } else {
        /* 4:3 (1920x1440, 1280x960, 640x480) -> preset1 */
        cropX = 40u; cropY = 180u; cropW = 1440u; cropH = 1080u;
    }
    {
        uint32_t fx = cropX, fy = cropY, fw = cropW, fh = cropH;
        if (ntasi_isp_crop_fit_circle(NTASI_ISP_T8142_BASE_INPUT_W,
                                      NTASI_ISP_T8142_BASE_INPUT_H,
                                      NTASI_ISP_T8142_LENS_CIRCLE,
                                      &fx, &fy, &fw, &fh)) {
            cropX = fx; cropY = fy; cropW = fw; cropH = fh;
        }
    }
    if (useMlvnr) {
        uint32_t mlX = 0u, mlY = 0u, mlW = 0u, mlH = 0u;
        if (ntasi_isp_mlvnr_scale_crop(NTASI_ISP_T8142_BASE_INPUT_W,
                                       NTASI_ISP_T8142_BASE_INPUT_H,
                                       Device->Direct.MlvnrInputW,
                                       Device->Direct.MlvnrInputH,
                                       cropX, cropY, cropW, cropH,
                                       &mlX, &mlY, &mlW, &mlH)) {
            cfgIndex = NTASI_ISP_T8142_MLVNR_CONFIG_INDEX;
            cropX = mlX;
            cropY = mlY;
            cropW = mlW;
            cropH = mlH;
        } else {
            useMlvnr = FALSE;
        }
    }

    /* 1. FLICKER_SENSOR_SET(0) (INOUT 0xc on H17 NV12) */
    len = ntasi_isp_cmd_flicker_sensor_set(blk, spc, 0u);
    (VOID)AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);

    /* 2. Load optional user-extracted IMX958 setfile from disk (INOUT on H17) */
    if (Device->Telemetry.SensorVersion == NTASI_ISP_T8142_SENSOR_IMX958 &&
        Device->DataSurface.Virtual &&
        Device->DataSurface.Size >= NTASI_ISP_SETFILE_MIN_SIZE) {
        ULONG setfileSize = 0u;
        const PCWSTR *setfilePaths = g_T8142J813SetfilePaths;
        ULONG setfilePathCount = RTL_NUMBER_OF(g_T8142J813SetfilePaths);
        if (T8142TargetStartsWith(Device->Direct.Adt.TargetType, "j704")) {
            setfilePaths = g_T8142J704SetfilePaths;
            setfilePathCount = RTL_NUMBER_OF(g_T8142J704SetfilePaths);
        } else if (T8142TargetStartsWith(Device->Direct.Adt.TargetType, "j815")) {
            setfilePaths = g_T8142J815SetfilePaths;
            setfilePathCount = RTL_NUMBER_OF(g_T8142J815SetfilePaths);
        }
        st = AppleIspDirectReadSetfileFromDisk(Device, setfilePaths, setfilePathCount, T8142SetfileValidate, T8142SetfileFixup, &setfileSize);
        if (NT_SUCCESS(st) && setfileSize >= NTASI_ISP_SETFILE_MIN_SIZE) {
            /* Load the section chain, not the page padding after it (as Linux). */
            uint32_t chainEnd = ntasi_isp_setfile_chain_end(
                (const uint8_t *)Device->DataSurface.Virtual, setfileSize);
            if (chainEnd >= NTASI_ISP_SETFILE_MIN_SIZE && chainEnd < setfileSize)
                setfileSize = chainEnd;
            __dsb(_ARM64_BARRIER_SY);
            RtlZeroMemory(blk, 0x18u);
            AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_SET_FILE_LOAD));
            AppleIspPut32(blk + 0x08u, 0u);
            AppleIspPut64(blk + 0x0cu, Device->DataSurface.Iova);
            AppleIspPut32(blk + 0x14u, setfileSize);
            st = AppleIspDirectCommandSend(Device, 0x18u, 0x18u);
            if (NT_SUCCESS(st))
                Device->Telemetry.CalibrationLoaded = 1u;
            else
                NTASI_ISP_ERR("T8142 setfile load failed 0x%08lx (continuing)", st);
        } else {
            NTASI_ISP_ERR("T8142 optional setfile not loaded (0x%08lx); run tools\\stage-aurora-vendorfw.ps1 to stage aurora-firmware\\apple\\isp_2224_01XX.dat for full color calibration", st);
        }
    }

    /* 3. LPDP HS receiver tuning (1, 15) */
    len = ntasi_isp_cmd_ch_lpdp_hs_receiver_tuning_set(blk, spc, 0u, 1u, 15u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 4. Power-line flicker frequency (60 Hz in 16.16 fixed point) */
    RtlZeroMemory(blk, 0x10u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_AE_FLICKER_FREQ));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, 60u << 16);
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 5. SBS_ENABLE(1) */
    len = ntasi_isp_cmd_ch_sbs_enable(blk, spc, 0u, 1u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 6. CAMERA_CONFIG_SELECT (config 7 with MLVNR, config 8 without) */
    RtlZeroMemory(blk, 0x10u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_CAMERA_CONFIG_SELECT));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, cfgIndex);
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;
    AppleIspAdvancePhase(Device, NtasiIspPhaseConfigSelected);

    /* 7. Buffer recycle mode + start */
    len = ntasi_isp_cmd_ch_buffer_recycle_mode_set(blk, spc, 0u,
                                                   NTASI_ISP_BUFFER_RECYCLE_MODE_EMPTY_ONLY);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_buffer_recycle_start(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 8. CH_CROP_SCL1_SET (x, y, width, height — NOT x+w, y+h!) */
    len = ntasi_isp_cmd_ch_crop_set(blk, spc, true, 0u, cropX, cropY, cropW, cropH);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 9. CH_OUTPUT_CONFIG_SCL1_SET (NV12 2-plane Rec709) */
    uint32_t strides[3] = { geo.stride[0], geo.stride[1], 0u };
    len = ntasi_isp_cmd_ch_output_config_set(blk, spc, true, 0u,
                                             mode->output_width, mode->output_height,
                                             strides,
                                             NTASI_ISP_COLORSPACE_REC709,
                                             NTASI_ISP_OUTPUT_FORMAT_YUV_2PLANE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 10. H17 BEFORE PREVIEW_STREAM_SET: frame rates, 3 buffer pools, LOCAL_RAW_BUFFER_ENABLE */
    len = ntasi_isp_cmd_ch_ae_frame_rate_max_set(blk, spc, 0u, NTASI_ISP_FRAME_RATE_DEN_MAX);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_frame_rate_min_set(blk, spc, 0u, NTASI_ISP_FRAME_RATE_DEN_MIN);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* Pool 0: META (16 x 0x4d00, INOUT 0x9c) */
    len = ntasi_isp_cmd_ch_buffer_pool_config_set(blk, spc, 0u, H17_POOL_META,
                                                  (USHORT)NTASI_ISP_META_BUFFERS,
                                                  NTASI_ISP_T8142_META_SIZE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    /* Pool 1: META_CAPTURE (8 x 0x29fc0, INOUT 0x9c) */
    /* Note: Linux passes count = isp_num_meta(isp) (16) or 8; use 16 matching isp-cmd.c:579 */
    len = ntasi_isp_cmd_ch_buffer_pool_config_set(blk, spc, 0u, H17_POOL_META_CAPTURE,
                                                  (USHORT)NTASI_ISP_META_BUFFERS,
                                                  NTASI_ISP_T8142_CAPMETA_SIZE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    /* Pool 2: RENDERED_SCL1 (H17 plane geometry form, 0x9c INOUT) */
    RtlZeroMemory(blk, 0x9cu);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_BUFFER_POOL_CONFIG_SET));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut16(blk + 0x0cu, H17_POOL_RENDERED_SCL1);
    AppleIspPut16(blk + 0x0eu, (USHORT)NTASI_ISP_FRAME_BUFFERS);
    AppleIspPut32(blk + 0x10u, geo.plane_size[0]);
    AppleIspPut32(blk + 0x14u, geo.stride[0]);
    AppleIspPut32(blk + 0x30u, geo.plane_size[1]);
    AppleIspPut32(blk + 0x34u, geo.stride[1]);
    AppleIspPut32(blk + 0x94u, 2u); /* data_blocks = 2 */
    AppleIspPut32(blk + 0x98u, 0u); /* compress = 0 */
    st = AppleIspDirectCommandSend(Device, 0x9cu, 0x9cu);
    if (!NT_SUCCESS(st))
        return st;

    /* LOCAL_RAW_BUFFER_ENABLE(1) */
    RtlZeroMemory(blk, 0x10u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_LOCAL_RAW_ENABLE));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut16(blk + 0x0cu, 1u);
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 11. PREVIEW_STREAM_SET(1), CNR, MBNR, AE (skip AE_FD_SCENE_METERING on H17!) */
    len = ntasi_isp_cmd_ch_preview_stream_set(blk, spc, 0u, 1u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_cnr_start(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_mbnr_enable(blk, spc, 0u, 0u, NTASI_ISP_MBNR_MODE_ENABLE, 1u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_ae_metering_mode_set(blk, spc, 0u, NTASI_ISP_AE_METERING_MODE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_stability_set(blk, spc, 0u, NTASI_ISP_AE_STABILITY);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_stability_to_stable_set(blk, spc, 0u,
                                                      NTASI_ISP_AE_STABILITY_TO_STABLE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_sif_pixel_format_set(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 12. H17 Band0 TNR (IMX958) */
    RtlZeroMemory(blk, 0x18u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_APPLE_CH_TEMPORAL_FILTER_START));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, 1u);
    st = AppleIspDirectCommandSend(Device, 0x18u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x10u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_TNR_HIGH_STRENGTH));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, 0u);
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x10u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_TNR_BAND0_MOD));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, 0u);
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x14u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_TNR_BAND0_THRESH));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, 120u << 8);
    AppleIspPut32(blk + 0x10u, 100u << 8);
    st = AppleIspDirectCommandSend(Device, 0x14u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_motion_history_start(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_temporal_filter_enable(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 13. MASTER_SLAVE_SYNC_MODE_SET(0) */
    RtlZeroMemory(blk, 0x10u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_MASTER_SLAVE_SYNC));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, 0u);
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 14. MLVNR mode + sharpness (Linux isp_ch_configure_mlvnr) */
    if (useMlvnr) {
        len = ntasi_isp_cmd_apple_ch_mlvnr_mode_config_set(
            blk, spc, 0u, 2u, 0u, 0u, NTASI_ISP_FRAME_RATE_FPS_MAX, 0u);
        st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
        if (!NT_SUCCESS(st))
            return st;
        len = ntasi_isp_cmd_ch_sharpness_set(blk, spc, 0u, NTASI_ISP_MLVNR_SHARPNESS);
        st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
        if (!NT_SUCCESS(st))
            return st;
    } else if (AppleIspAneMlvnrUsable(Device)) {
        len = ntasi_isp_cmd_apple_ch_mlvnr_mode_config_set(
            blk, spc, 0u, 0u, 0u, 0u, 0u, 0u);
        st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
        if (!NT_SUCCESS(st))
            return st;
        len = ntasi_isp_cmd_ch_sharpness_set(blk, spc, 0u, NTASI_ISP_DEFAULT_SHARPNESS);
        st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
        if (!NT_SUCCESS(st))
            return st;
    } else if (Device->Direct.AneFailed) {
        len = ntasi_isp_cmd_ch_sharpness_set(blk, spc, 0u, NTASI_ISP_DEFAULT_SHARPNESS);
        (VOID)AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    }

    Device->ActiveModeIndex = ModeIndex;
    AppleIspAdvancePhase(Device, NtasiIspPhaseCaptureConfigured);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Stream Pools & Submit */


static VOID AppleIspT8142Teardown(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    if (Device->Telemetry.CommandTimeouts > 0u)
        AppleIspAneFirmwareFailed(Device);

    if (Device->Telemetry.Phase >= (ULONG)NtasiIspPhaseCommandChannelLive &&
        Device->Telemetry.CommandTimeouts == 0u &&
        Device->CommandBlock && s->Gpio && s->PmgrSubUp) {
        /* Guard #1: unset ISP's ANE endpoint while firmware is still alive. */
        AppleIspAneUnset(Device);

        size_t len = ntasi_isp_cmd_stop(Device->CommandBlock, (size_t)Device->Layout.cmd_space, 0u);
        if (len)
            (VOID)AppleIspDirectCommandSend(Device, (ULONG)len, 0u);

        /* POWER_DOWN is posted (CISP_POST_INOUT) and answered in GPIO[0] == 0x8042006 */
        AppleIspWr32(s->Gpio, 0u, NTASI_ISP_FW_MAGIC_REQUEST);
        len = ntasi_isp_cmd_power_down(Device->CommandBlock, (size_t)Device->Layout.cmd_space);
        if (len && ntasi_isp_channel_for_role(&Device->Channels, NTASI_ISP_CHAN_IO)) {
            struct ntasi_isp_channel *mut =
                &Device->Channels.channels[Device->Channels.role_index[NTASI_ISP_CHAN_IO]];
            struct ntasi_isp_message req;
            ntasi_isp_cisp_request(&req, Device->CommandIova, (ULONG)len, (ULONG)len);
            AppleIspDirectWriteMsg(Device, mut, mut->cursor, &req);
            AppleIspDirectRingDoorbell(Device, mut);
        }
        (VOID)AppleIspDirectPollGpio("T8142", s->Gpio, 0u, NTASI_ISP_FW_MAGIC_ALIVE, 500u);
    }

    /*
     * The mailbox, GPIO and coprocessor sit in the sub-domains.  Bring-up can
     * stop before it raised them, and then there is no firmware to quiet.
     */
    if (s->PmgrSubUp) {
        AppleIspWr32(s->Mbox, T8142_MBOX_IRQ_ENABLE,  0u);
        AppleIspWr32(s->Mbox, T8142_MBOX_IRQ_ENABLE1, 0u);
        AppleIspWr32(s->Mbox, T8142_MBOX_IRQ_ENABLE2, 0u);
        AppleIspWr32(s->Mbox, T8142_MBOX_IRQ_ROUTE,   0u);
        AppleIspWr32(s->Gpio, 4u, NTASI_ISP_FW_MARKER_IRQ_TEARDOWN);
    }

    if (s->CoprocStarted && s->PmgrSubUp) {
        for (ULONG i = 0; i < 200u; ++i) {
            if ((AppleIspRd32(s->Coproc, T8142_COPROC_STATUS) & T8142_COPROC_IN_WFI) != 0u)
                break;
            AppleIspDelayMs(1);
        }
        /* Quiesce coprocessor before powering off domains (ISP17a requirement) */
        AppleIspWr32(s->Coproc, T8142_COPROC_QUIESCE, T8142_COPROC_QUIESCED);
        for (ULONG i = 0; i < 50u; ++i) {
            if ((AppleIspRd32(s->Coproc, T8142_COPROC_QUIESCE) & T8142_COPROC_QUIESCED) != 0u)
                break;
            AppleIspDelayMs(1);
        }
    }
    s->CoprocStarted = FALSE;

    /*
     * Guard #1: detach ANE peer endpoint after ISP STOP/POWER_DOWN/quiesce and
     * BEFORE gating ISP power domains or freeing SharedSurface[] so ANE never
     * rings a gated doorbell and PutSurface drops every refcount before free.
     */
    AppleIspAneDetach(Device);

    AppleIspDirectSubDomainsDown(Device, "T8142", s->Pmgr, g_T8142SubDomains,
                                 RTL_NUMBER_OF(g_T8142SubDomains));

    /* Release stream, shared, and boot surfaces while DART/isp_sys still valid */
    AppleIspDirectStreamRelease(Device);
    for (ULONG i = 0; i < Device->SharedSurfaceCount; ++i) {
        AppleIspDirectSurfaceDestroy(Device, &Device->SharedSurface[i]);
        AppleIspDirectFreeChunkList(&s->SharedChunks[i]);
    }
    Device->SharedSurfaceCount = 0;
    AppleIspDirectSurfaceDestroy(Device, &Device->ExtraSurface);
    AppleIspDirectFreeChunkList(&s->ExtraChunks);
    AppleIspDirectSurfaceDestroy(Device, &Device->DataSurface);
    AppleIspDirectSurfaceDestroy(Device, &Device->IpcSurface);
    Device->CommandBlock = NULL;
    Device->CommandIova = 0;

    T8142DartDeactivateAndFree(s);

    if (s->PmgrSysUp && s->Pmgr) {
        (VOID)AppleIspDirectPmgrSet("T8142", s->Pmgr, T8142_PS_ISP_SYS, NTASI_ISP_PMGR_PS_PWRGATE);
        s->PmgrSysUp = FALSE;
    }

    /* Restore pristine __DATA so a subsequent reload/reboot finds clean firmware */
    if (s->FwDataMap && s->PristineData) {
        RtlCopyMemory(s->FwDataMap, s->PristineData, s->PristineDataSize);
        __dsb(_ARM64_BARRIER_SY);
    }
}

/* ----------------------------------------------------- Backend Descriptor */

const NTASI_ISP_DIRECT_BACKEND g_AppleIspBackendT8142 = {
    .Name                    = "T8142",
    .ChipId                  = 0x8142u,
    .DefaultPlatformId       = NTASI_ISP_T8142_PLATFORM_ID,
    .FwIovaMask              = NTASI_ISP_T8142_FW_IOVA_MASK,
    .CoprocStatusOff         = T8142_COPROC_STATUS,
    .MboxIrqIntOff           = T8142_MBOX_IRQ_INT,
    .Mbox2DoorbellOff        = T8142_MBOX2_DOORBELL,
    .Mbox2AckOff             = T8142_MBOX2_ACK,
    .MetaPoolType            = H17_POOL_META,
    .CapMetaPoolType         = H17_BUFLIST_POOL_CAPMETA,
    .RenderedPoolType        = H17_POOL_RENDERED_SCL1,
    .MetaStride              = NTASI_ISP_T8142_META_STRIDE,
    .CapMetaBuffers          = NTASI_ISP_T8142_CAPMETA_BUFFERS,
    .CapMetaStride           = NTASI_ISP_T8142_CAPMETA_STRIDE,
    .HasCapMeta              = TRUE,
    .DeferFramesUntilStart   = TRUE,
    .PeerDoorbell            = T8142_PEER_DOORBELL_PA,
    .PeerDoorbellValue       = T8142_PEER_DOORBELL_VAL,
    .Detect                  = AppleIspT8142Detect,
    .MapResources            = AppleIspT8142MapResources,
    .UnmapResources          = AppleIspT8142UnmapResources,
    .IsrAck                  = AppleIspT8142IsrAck,
    .WdtKick                 = AppleIspT8142WdtKick,
    .DartMapRange            = T8142DartMapRange,
    .DartUnmapRange          = T8142DartUnmapRange,
    .DartFlushSid0           = T8142DartFlushSid0,
    .DartCaptureErrors       = T8142DartCaptureErrors,
    .Bring                   = AppleIspT8142Bring,
    .Teardown                = AppleIspT8142Teardown,
    .ConfigureCapture        = AppleIspT8142ConfigureCapture,
};
