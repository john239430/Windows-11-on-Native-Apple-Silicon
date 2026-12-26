/* SPDX-License-Identifier: MIT */
/*
 * AppleIspT6031.c -- Apple M3 Max (T6031 / J516c) ISP15 + Sony IMX558 backend.
 *
 * Register layouts, PMGR power sequence, 4-level T8110 DART + DAPF setup,
 * legacy 0x180-byte 3-stage boot handshake, and legacy CISP command order
 * follow Linux drivers/media/platform/apple/isp/ (apple_isp_hw_t6031) and
 * arch/arm64/boot/dts/apple/t6031-die0.dtsi.
 */

#include "AppleIsp.h"

static VOID AppleIspT6031UnmapResources(_Inout_ PNTASI_ISP_DEVICE Device);
static VOID AppleIspT6031Teardown(_Inout_ PNTASI_ISP_DEVICE Device);

#define NTASI_ISP_T6030_COPROC_PA         0x2c8000000ULL
#define NTASI_ISP_T6030_PMU_BASE          0x350704000ULL
#define NTASI_ISP_T6030_CLOCK_SCRATCH     0x3503d0920ULL
#define NTASI_ISP_T6030_BANDWIDTH_SCRATCH 0x3503d0980ULL

#define NTASI_ISP_T6031_COPROC_PA         0x38c000000ULL
#define NTASI_ISP_T6031_COPROC_LEN        0x02000000u
#define NTASI_ISP_T6031_MBOX_PAGE_PA      0x38e4c4000ULL
#define NTASI_ISP_T6031_MBOX_PAGE_LEN     0x1000u
#define NTASI_ISP_T6031_GPIO_OFF          0x1d0u
#define NTASI_ISP_T6031_MBOX2_OFF         0x458u
#define NTASI_ISP_T6031_DART0_PA          0x38e4a8000ULL
#define NTASI_ISP_T6031_DART1_PA          0x38e4b4000ULL
#define NTASI_ISP_T6031_DART2_PA          0x38e4bc000ULL
#define NTASI_ISP_T6031_DART_LEN          0x4000u
#define NTASI_ISP_T6031_DAPF_PA           0x38e4ac000ULL
#define NTASI_ISP_T6031_DAPF_LEN          0x4000u
#define NTASI_ISP_T6031_PMU_BASE          0x292284008ULL
#define NTASI_ISP_T6031_DSID_CLR_BASE0    0x200f14000ULL
#define NTASI_ISP_T6031_DSID_CLR_RANGE0   0x1000u
#define NTASI_ISP_T6031_IOVA_BASE         0x10000000000ULL /* BIT(40) */
#define NTASI_ISP_T6031_DART_VM_SIZE      0x000a0000000ULL
#define NTASI_ISP_T6031_HEAP_TOP          0x00001000000ULL
#define NTASI_ISP_T6031_PLATFORM_ID       9u
#define NTASI_ISP_T6031_META_SIZE         0x4a40u
#define NTASI_ISP_T6031_META_STRIDE       0x8000u
#define NTASI_ISP_T6031_SETFILE_MAGIC_BE  0x19210106u

/*
 * Optional IMX558 ISP calibration setfile extracted from the user's own macOS
 * installation (not redistributed in source control).
 */
static const PCWSTR g_T6031Imx558SetfilePaths[3] = {
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_1921_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple\\isp_1921_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple-isp-imx558-setfile.bin",
};

/* ----------------------------------------------------- Hardware Definitions */

/* PMGR sub-domain offsets relative to PmgrSub (PA 0x292284008, length 0x4c) */
#define T6031_PS_SUB_CPU           0x00u /* +0x4008 ps_isp_cpu */
#define T6031_PS_SUB_FE            0x28u /* +0x4030 ps_isp_fe */
#define T6031_PS_SUB_DPRX          0x30u /* +0x4038 ps_dprx */
#define T6031_PS_SUB_SECURE        0x38u /* +0x4040 ps_isp_secure */
#define T6031_PS_SUB_BE            0x40u /* +0x4048 ps_isp_be */
#define T6031_PS_SUB_CLR           0x48u /* +0x4050 ps_isp_clr */

static const ULONG g_T6030SubDomains[] = {
    0x00u, /* +0x4000 ps_isp_cpu */
    0x08u, /* +0x4008 ps_isp_fe */
    0x10u, /* +0x4010 ps_dprx */
    0x18u, /* +0x4018 ps_isp_secure */
    0x20u, /* +0x4020 ps_isp_be */
    0x28u, /* +0x4028 ps_isp_clr */
};

static const ULONG g_T6031SubDomains[] = {
    T6031_PS_SUB_CPU,
    T6031_PS_SUB_FE,
    T6031_PS_SUB_DPRX,
    T6031_PS_SUB_SECURE,
    T6031_PS_SUB_BE,
    T6031_PS_SUB_CLR,
};

/* ISP15 legacy coprocessor registers within 0x38c000000 (length 0x2000000) */
#define T6031_COPROC_FABRIC_0      0x0000738u
#define T6031_COPROC_FABRIC_1      0x0000798u
#define T6031_COPROC_FABRIC_2      0x00007f8u
#define T6031_COPROC_FABRIC_3      0x0000858u
#define T6031_COPROC_DRAIN_0       0x0000818u
#define T6031_COPROC_DRAIN_1       0x000081cu
#define T6031_COPROC_EDPRCR        0x1010310u
#define T6031_COPROC_CONTROL       0x1400044u
#define T6031_COPROC_STATUS        0x1400048u
#define T6031_COPROC_IRQ_MASK_0    0x1400a00u
#define T6031_COPROC_IRQ_MASK_1    0x1400a04u
#define T6031_COPROC_IRQ_MASK_2    0x1400a08u
#define T6031_COPROC_IRQ_MASK_3    0x1400a0cu
#define T6031_COPROC_IRQ_MASK_4    0x1400a10u
#define T6031_COPROC_IRQ_MASK_5    0x1400a14u
#define T6031_COPROC_START         0x10u
#define T6031_COPROC_IN_WFI        0x3u

/* Mbox / GPIO / Mbox2 registers inside combined 4 KiB page 0x38e4c4000 */
#define T6031_MBOX_IRQ_INT         0x00u
#define T6031_MBOX_IRQ_ENABLE      0x08u /* ISP_MBOX_IRQ_ENABLE_T6031 */
#define T6031_GPIO_CLOCK_EN        0x20u
#define T6031_MBOX2_DOORBELL       0x00u
#define T6031_MBOX2_ACK            0x0cu

/* T8110 DART registers (dart,t8110, 4-level page tables) */
#define T6031_DART_PARAMS3         0x08u
#define T6031_DART_TLB_CMD         0x80u
#define T6031_DART_TLB_CMD_BUSY    (1u << 31)
#define T6031_DART_TLB_OP_SID      (1u << 8)
#define T6031_DART_ERROR           0x100u
#define T6031_DART_ERROR_ADDR_LO   0x170u
#define T6031_DART_ERROR_ADDR_HI   0x174u
#define T6031_DART_PROTECT         0x200u
#define T6031_DART_ENABLE_STREAMS  0xc00u
#define T6031_DART_DISABLE_STREAMS 0xc20u
#define T6031_DART_TCR_BASE        0x1000u
#define T6031_DART_TTBR_BASE       0x1400u
#define T6031_DART_TCR_TRANSLATE   (1u << 0)
#define T6031_DART_TCR_FOUR_LEVEL  (1u << 3)
#define T6031_DART_TTBR_VALID      (1u << 0)

/* DAPF slice layout at 0x38e4ac000 */
#define T6031_DAPF_STRIDE          0x40u
#define T6031_DAPF_CTRL0           0x00u
#define T6031_DAPF_CTRL1           0x04u
#define T6031_DAPF_START           0x08u
#define T6031_DAPF_END             0x10u
#define T6031_DAPF_CTRL2           0x20u

/* Legacy CISP opcodes not defined in AppleIspCmdCore.h */
#define T6031_CMD_TNR_STOP         0xc101u
#define T6031_CMD_MOTION_HIST_STOP 0xc103u
#define T6031_CMD_TNR_DISABLE      0xc114u

#define T6031_POOL_META            0x0u
#define T6031_POOL_META_CAPTURE    0x8u
#define T6031_POOL_RENDERED_SCL1   0x9u

#define T6031_BOOTARGS_SIZE        0x180u
#define T6031_SHARED_CEILING       0x10000000ULL


static BOOLEAN T6031SetfileIsImx558(_In_reads_bytes_(Len) const uint8_t *Buf,
                                    _In_ ULONG Len)
{
    if (!Buf || Len < NTASI_ISP_SETFILE_MIN_SIZE)
        return FALSE;
    ULONG beMagic = ((ULONG)Buf[0] << 24) |
                    ((ULONG)Buf[1] << 16) |
                    ((ULONG)Buf[2] << 8) |
                    (ULONG)Buf[3];
    return (beMagic == NTASI_ISP_T6031_SETFILE_MAGIC_BE) ? TRUE : FALSE;
}


/* ----------------------------------------------------- Detection & Mapping */

static BOOLEAN AppleIspT6030Detect(_In_opt_ PCM_RESOURCE_LIST Translated)
{
    if (Translated == NULL || Translated->Count == 0u)
        return FALSE;

    PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
    for (ULONG i = 0; i < partial->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
        if (d->Type == CmResourceTypeMemory || d->Type == CmResourceTypeMemoryLarge) {
            return ((ULONGLONG)d->u.Memory.Start.QuadPart == NTASI_ISP_T6030_COPROC_PA)
                       ? TRUE
                       : FALSE;
        }
    }
    return FALSE;
}

static BOOLEAN AppleIspT6031Detect(_In_opt_ PCM_RESOURCE_LIST Translated)
{
    if (Translated == NULL || Translated->Count == 0u)
        return FALSE;

    PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
    for (ULONG i = 0; i < partial->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
        if (d->Type == CmResourceTypeMemory || d->Type == CmResourceTypeMemoryLarge) {
            return ((ULONGLONG)d->u.Memory.Start.QuadPart == NTASI_ISP_T6031_COPROC_PA)
                       ? TRUE
                       : FALSE;
        }
    }
    return FALSE;
}


static BOOLEAN AppleIspT6034Detect(_In_opt_ PCM_RESOURCE_LIST Translated)
{
    if (!AppleIspT6031Detect(Translated))
        return FALSE;
#if defined(_M_ARM64) || defined(__aarch64__)
    {
        PHYSICAL_ADDRESS adtPa;
        uint64_t mmfr0 = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 7, 0));
        uint64_t pa = AppleAdtAuraEl2PaFromMmfr0(mmfr0);
        const uint8_t *probe;
        uint32_t chipId = 0u;

        adtPa.QuadPart = (LONGLONG)pa;
        probe = (const uint8_t *)MmMapIoSpaceEx(adtPa, APPLE_ADT_PROBE_BYTES, PAGE_READONLY);
        if (probe != NULL) {
            chipId = AppleAdtDetectChipId(probe, APPLE_ADT_PROBE_BYTES);
            MmUnmapIoSpace((PVOID)probe, APPLE_ADT_PROBE_BYTES);
        }
        return (chipId == 0x6034u) ? TRUE : FALSE;
    }
#else
    return FALSE;
#endif
}

static NTSTATUS AppleIspT6031MapResources(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _In_opt_ PCM_RESOURCE_LIST Translated)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    PHYSICAL_ADDRESS memPa[9];
    SIZE_T memLen[9];
    ULONG memCount = 0;

    if (Translated == NULL || Translated->Count == 0u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlZeroMemory(memPa, sizeof(memPa));
    RtlZeroMemory(memLen, sizeof(memLen));

    PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
    for (ULONG i = 0; i < partial->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
        if (d->Type == CmResourceTypeMemory || d->Type == CmResourceTypeMemoryLarge) {
            if (memCount < 9u) {
                memPa[memCount] = d->u.Memory.Start;
                memLen[memCount] = (SIZE_T)d->u.Memory.Length;
            }
            memCount++;
        } else if (d->Type == CmResourceTypeInterrupt && Device->Gsiv == 0u) {
            Device->Gsiv = d->u.Interrupt.Vector;
            Device->InterruptLevel = (KIRQL)d->u.Interrupt.Level;
            Device->InterruptAffinity = d->u.Interrupt.Affinity;
            Device->InterruptLatched = (d->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0;
            Device->Telemetry.Gsiv = Device->Gsiv;
        }
    }

    if (memCount < 9u) {
        NTASI_ISP_ERR("T6031: expected 9 memory windows in _CRS, got %lu", memCount);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    SIZE_T minPmgrSubLen = (Device->Backend && Device->Backend->ChipId == 0x6030u) ? 0x2cu : 0x4cu;
    if (memLen[0] < 0x1400b00u || memLen[1] < 0x500u ||
        memLen[2] < 0x2000u || memLen[3] < 0x2000u || memLen[4] < 0x2000u ||
        memLen[5] < 0x400u || memLen[6] < 4u || memLen[7] < minPmgrSubLen || memLen[8] < 4u) {
        NTASI_ISP_ERR("%s: _CRS window length too small",
                      Device->Backend ? Device->Backend->Name : "T6031");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    s->Coproc     = AppleIspDirectMapPa(memPa[0], memLen[0]); s->CoprocLen   = memLen[0];
    s->MboxPage   = AppleIspDirectMapPa(memPa[1], memLen[1]); s->MboxPageLen = memLen[1];
    s->Dart[0]    = AppleIspDirectMapPa(memPa[2], memLen[2]); s->DartLen[0]  = memLen[2];
    s->Dart[1]    = AppleIspDirectMapPa(memPa[3], memLen[3]); s->DartLen[1]  = memLen[3];
    s->Dart[2]    = AppleIspDirectMapPa(memPa[4], memLen[4]); s->DartLen[2]  = memLen[4];
    s->Dapf       = AppleIspDirectMapPa(memPa[5], memLen[5]); s->DapfLen     = memLen[5];
    s->PmgrSys    = AppleIspDirectMapPa(memPa[6], memLen[6]); s->PmgrSysLen  = memLen[6];
    s->PmgrSub    = AppleIspDirectMapPa(memPa[7], memLen[7]); s->PmgrSubLen  = memLen[7];
    s->PmgrSens   = AppleIspDirectMapPa(memPa[8], memLen[8]); s->PmgrSensLen = memLen[8];

    if (!s->Coproc || !s->MboxPage || !s->Dart[0] || !s->Dart[1] || !s->Dart[2] ||
        !s->Dapf || !s->PmgrSys || !s->PmgrSub || !s->PmgrSens) {
        AppleIspT6031UnmapResources(Device);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    s->Mbox  = s->MboxPage;
    s->Gpio  = s->MboxPage + NTASI_ISP_T6031_GPIO_OFF;
    s->Mbox2 = s->MboxPage + NTASI_ISP_T6031_MBOX2_OFF;
    s->ResourcesMapped = TRUE;
    return STATUS_SUCCESS;
}

static VOID AppleIspT6031UnmapResources(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    if (s->Coproc)   { MmUnmapIoSpace(s->Coproc,   s->CoprocLen);   s->Coproc = NULL; }
    if (s->MboxPage) { MmUnmapIoSpace(s->MboxPage, s->MboxPageLen); s->MboxPage = NULL; s->Mbox = NULL; s->Gpio = NULL; s->Mbox2 = NULL; }
    for (ULONG i = 0; i < 3u; ++i) {
        if (s->Dart[i]) { MmUnmapIoSpace(s->Dart[i], s->DartLen[i]); s->Dart[i] = NULL; }
    }
    if (s->Dapf)     { MmUnmapIoSpace(s->Dapf,     s->DapfLen);     s->Dapf = NULL; }
    if (s->PmgrSys)  { MmUnmapIoSpace(s->PmgrSys,  s->PmgrSysLen);  s->PmgrSys = NULL; }
    if (s->PmgrSub)  { MmUnmapIoSpace(s->PmgrSub,  s->PmgrSubLen);  s->PmgrSub = NULL; }
    if (s->PmgrSens) { MmUnmapIoSpace(s->PmgrSens, s->PmgrSensLen); s->PmgrSens = NULL; }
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

/* ----------------------------------------------------- ISR & PMGR Helpers */

static BOOLEAN AppleIspT6031IsrAck(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    if (!s->Mbox || !s->Mbox2 || !s->PmgrSubUp)
        return FALSE;
    ULONG pending = AppleIspRd32(s->Mbox, T6031_MBOX_IRQ_INT);
    if (pending == 0u)
        return FALSE;
    AppleIspWr32(s->Mbox2, T6031_MBOX2_ACK, pending);
    KeInsertQueueDpc(&Device->Dpc, NULL, NULL);
    return TRUE;
}


/* ----------------------------------------------------- 4-Level T8110 DART & DAPF */

static VOID T6031DartFlushSid0(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

    for (ULONG d = 0; d < 3u; ++d) {
        PUCHAR dart = S->Dart[d];
        if (!dart)
            continue;
        AppleIspWr32(dart, T6031_DART_TLB_CMD,
                  T6031_DART_TLB_CMD_BUSY | T6031_DART_TLB_OP_SID | 0u);
        for (ULONG tries = 0; tries < 2000u; ++tries) {
            if ((AppleIspRd32(dart, T6031_DART_TLB_CMD) & T6031_DART_TLB_CMD_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(5);
        }
    }
    __dsb(_ARM64_BARRIER_SY);
}

static VOID T6031DartCaptureErrors(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    for (ULONG d = 0; d < 3u; ++d) {
        if (!S->Dart[d])
            continue;
        ULONG err = AppleIspRd32(S->Dart[d], T6031_DART_ERROR);
        S->DartErr[d] = err;
        if (err != 0u) {
            ULONG lo = AppleIspRd32(S->Dart[d], T6031_DART_ERROR_ADDR_LO);
            ULONG hi = AppleIspRd32(S->Dart[d], T6031_DART_ERROR_ADDR_HI);
            AppleIspDirectLogStr(S, "DART"); AppleIspDirectLogHex(S, d);
            AppleIspDirectLogStr(S, " ERR=0x"); AppleIspDirectLogHex(S, err);
            AppleIspDirectLogStr(S, " @0x"); AppleIspDirectLogHex(S, ((ULONGLONG)hi << 32) | lo);
            AppleIspDirectLogStr(S, "\n");
            NTASI_ISP_ERR("T6031 DART%lu FAULT status=0x%08lx addr=0x%08lx%08lx",
                          d, err, hi, lo);
        }
    }
}


static NTSTATUS T6031DartGetL1(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                               _In_ ULONG L0Idx,
                               _In_ BOOLEAN Create,
                               _Out_ volatile ULONGLONG **OutL1)
{
    *OutL1 = NULL;
    if (L0Idx >= 2048u)
        return STATUS_INVALID_PARAMETER;

    for (ULONG i = 0; i < S->L1Count; ++i) {
        if (S->L1List[i].L0Index == L0Idx) {
            *OutL1 = S->L1List[i].Table;
            return STATUS_SUCCESS;
        }
    }
    if (!Create)
        return STATUS_NOT_FOUND;
    if (S->L1Count >= NTASI_ISP_DIRECT_L1_MAX)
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

    S->L1List[S->L1Count].Allocation = alloc;
    S->L1List[S->L1Count].Table = tbl;
    S->L1List[S->L1Count].L0Index = L0Idx;
    S->L1Count++;

    KeMemoryBarrier();
    S->L0[L0Idx] = desc;
    KeMemoryBarrier();
    *OutL1 = tbl;
    return STATUS_SUCCESS;
}

static NTSTATUS T6031DartGetL2(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                               _In_ ULONG L0Idx,
                               _In_ ULONG L1Idx,
                               _In_ BOOLEAN Create,
                               _Out_ volatile ULONGLONG **OutL2)
{
    *OutL2 = NULL;
    if (L0Idx >= 2048u || L1Idx >= 2048u)
        return STATUS_INVALID_PARAMETER;

    for (ULONG i = 0; i < S->L2Count; ++i) {
        if (S->L2[i].L0Index == L0Idx && S->L2[i].L1Index == L1Idx) {
            *OutL2 = S->L2[i].Table;
            return STATUS_SUCCESS;
        }
    }
    if (!Create)
        return STATUS_NOT_FOUND;
    if (S->L2Count >= NTASI_ISP_DIRECT_L2_MAX)
        return STATUS_INSUFFICIENT_RESOURCES;

    volatile ULONGLONG *l1 = NULL;
    NTSTATUS st = T6031DartGetL1(S, L0Idx, TRUE, &l1);
    if (!NT_SUCCESS(st))
        return st;

    PVOID alloc = NULL;
    volatile ULONGLONG *tbl = NULL;
    ULONGLONG phys = 0;
    st = AppleIspDirectDartAllocTable(&alloc, &tbl, &phys);
    if (!NT_SUCCESS(st))
        return st;

    uint64_t desc = 0;
    if (!ntasi_isp_dart_table_descriptor_encode(phys, &desc)) {
        MmFreeContiguousMemorySpecifyCache(alloc, NTASI_ISP_DART_PAGE_SIZE, MmNonCached);
        return STATUS_INVALID_ADDRESS;
    }

    S->L2[S->L2Count].Allocation = alloc;
    S->L2[S->L2Count].Table = tbl;
    S->L2[S->L2Count].L0Index = L0Idx;
    S->L2[S->L2Count].L1Index = L1Idx;
    S->L2Count++;

    KeMemoryBarrier();
    l1[L1Idx] = desc;
    KeMemoryBarrier();
    *OutL2 = tbl;
    return STATUS_SUCCESS;
}

static NTSTATUS T6031DartMapRange(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                                  _In_ ULONGLONG Iova,
                                  _In_ ULONGLONG Phys,
                                  _In_ ULONGLONG Size,
                                  _In_ uint64_t ExtraFlags)
{
    if ((Iova & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Phys & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Size & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_INVALID_PARAMETER;

    ULONGLONG pages = Size >> 14;
    for (ULONGLONG i = 0; i < pages; ++i) {
        ULONGLONG curIova = Iova + (i << 14);
        ULONGLONG curPhys = Phys + (i << 14);
        ULONG l0Idx = (ULONG)((curIova >> 36) & 0x7ffu);
        ULONG l1Idx = (ULONG)((curIova >> 25) & 0x7ffu);
        ULONG l2Idx = (ULONG)((curIova >> 14) & 0x7ffu);
        volatile ULONGLONG *l2 = NULL;

        NTSTATUS st = T6031DartGetL2(S, l0Idx, l1Idx, TRUE, &l2);
        if (!NT_SUCCESS(st))
            return st;

        uint64_t pte = 0;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, curPhys, ExtraFlags, &pte) !=
            NTASI_DART_OK)
            return STATUS_INVALID_ADDRESS;
        l2[l2Idx] = pte;
    }

    if (S->DartActive)
        T6031DartFlushSid0(S);
    return STATUS_SUCCESS;
}

static VOID T6031DartUnmapRange(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                                _In_ ULONGLONG Iova,
                                _In_ ULONGLONG Size)
{
    if (!S->L0 || Size == 0ULL)
        return;
    ULONGLONG pages = Size >> 14;
    for (ULONGLONG i = 0; i < pages; ++i) {
        ULONGLONG curIova = Iova + (i << 14);
        ULONG l0Idx = (ULONG)((curIova >> 36) & 0x7ffu);
        ULONG l1Idx = (ULONG)((curIova >> 25) & 0x7ffu);
        ULONG l2Idx = (ULONG)((curIova >> 14) & 0x7ffu);
        volatile ULONGLONG *l2 = NULL;
        if (NT_SUCCESS(T6031DartGetL2(S, l0Idx, l1Idx, FALSE, &l2)))
            l2[l2Idx] = 0ULL;
    }
    if (S->DartActive)
        T6031DartFlushSid0(S);
}


static VOID T6031ProgramDapf(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    if (!S->Dapf || S->Adt.IspDapfCount == 0u)
        return;

    for (ULONG i = 0; i < S->Adt.IspDapfCount && i < 16u; ++i) {
        ULONG off = i * T6031_DAPF_STRIDE;
        ULONG r0  = S->Adt.IspDapf[i].R0 ? S->Adt.IspDapf[i].R0 : 0x31u;
        ULONG r4  = S->Adt.IspDapf[i].R4;
        ULONG r20 = S->Adt.IspDapf[i].R20 ? S->Adt.IspDapf[i].R20 : 1u;
        AppleIspWr32(S->Dapf, off + T6031_DAPF_CTRL1, r4);
        AppleIspWr64(S->Dapf, off + T6031_DAPF_START, S->Adt.IspDapf[i].Start);
        AppleIspWr64(S->Dapf, off + T6031_DAPF_END,   S->Adt.IspDapf[i].End);
        AppleIspWr32(S->Dapf, off + T6031_DAPF_CTRL0, r0);
        AppleIspWr32(S->Dapf, off + T6031_DAPF_CTRL2, r20);
    }
    __dsb(_ARM64_BARRIER_SY);

    /* Log readback of slice 0 to verify DAPF is unlocked */
    ULONG rb0 = AppleIspRd32(S->Dapf, T6031_DAPF_CTRL0);
    ULONGLONG rbs = AppleIspRd64(S->Dapf, T6031_DAPF_START);
    AppleIspDirectLogStr(S, "DAPF0 c0=0x"); AppleIspDirectLogHex(S, rb0);
    AppleIspDirectLogStr(S, " s=0x"); AppleIspDirectLogHex(S, rbs);
    AppleIspDirectLogStr(S, "\n");
}

static NTSTATUS T6031DartInitAndMap(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    NTSTATUS st;

    if (!s->L0) {
        st = AppleIspDirectDartAllocTable(&s->L0Alloc, &s->L0, &s->L0Phys);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Restore pristine __DATA before mapping & booting */
    if (s->FwDataMap && s->PristineData) {
        RtlCopyMemory(s->FwDataMap, s->PristineData, s->PristineDataSize);
        __dsb(_ARM64_BARRIER_SY);
    }

    ULONGLONG textIova = (s->Adt.IspText.Iova < NTASI_ISP_T6031_IOVA_BASE)
                             ? (NTASI_ISP_T6031_IOVA_BASE + s->Adt.IspText.Iova)
                             : s->Adt.IspText.Iova;
    ULONGLONG dataIova = (s->Adt.IspData.Iova < NTASI_ISP_T6031_IOVA_BASE)
                             ? (NTASI_ISP_T6031_IOVA_BASE + s->Adt.IspData.Iova)
                             : s->Adt.IspData.Iova;

    st = T6031DartMapRange(s, textIova, s->Adt.IspText.Phys,
                           AppleIspAlignUp(s->Adt.IspText.Size, NTASI_ISP_DART_PAGE_SIZE),
                           0ULL);
    if (!NT_SUCCESS(st))
        return st;

    st = T6031DartMapRange(s, dataIova, s->Adt.IspData.Phys,
                           AppleIspAlignUp(s->Adt.IspData.Size, NTASI_ISP_DART_PAGE_SIZE),
                           0ULL);
    if (!NT_SUCCESS(st))
        return st;

    /* Allocate & map chunked heap tail [dataTop, 0x100_0100_0000) */
    ULONGLONG dataTop = AppleIspAlignUp(dataIova + s->Adt.IspData.Size,
                                     NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG heapTopIova = NTASI_ISP_T6031_IOVA_BASE + NTASI_ISP_T6031_HEAP_TOP;
    if (dataTop < heapTopIova) {
        ULONGLONG tailSize = heapTopIova - dataTop;
        if (s->MainTailChunks.Count == 0u) {
            st = AppleIspDirectAllocChunkedAtIova(Device, dataTop, tailSize, &s->MainTailChunks);
            if (!NT_SUCCESS(st))
                return st;
            s->MainTailIova = dataTop;
            s->MainTailSize = tailSize;
        }
    }

    /* Program all three T8110 DARTs in 4-level mode (SID 0) */
    ULONG ttbrVal = (ULONG)(((s->L0Phys >> 14) << 2) | T6031_DART_TTBR_VALID);
    for (ULONG d = 0; d < 3u; ++d) {
        PUCHAR dart = s->Dart[d];
        ULONG prot = AppleIspRd32(dart, T6031_DART_PROTECT);
        ULONG p3   = AppleIspRd32(dart, T6031_DART_PARAMS3);
        if (d == 0u) {
            AppleIspDirectLogStr(s, "DART0 p3=0x"); AppleIspDirectLogHex(s, p3);
            AppleIspDirectLogStr(s, " prot=0x"); AppleIspDirectLogHex(s, prot);
            AppleIspDirectLogStr(s, " l0=0x"); AppleIspDirectLogHex(s, s->L0Phys);
            AppleIspDirectLogStr(s, "\n");
        }

        AppleIspWr32(dart, T6031_DART_TCR_BASE + 0u, 0u);
        AppleIspWr32(dart, T6031_DART_TTBR_BASE + 0u, 0u);
        AppleIspWr32(dart, T6031_DART_TTBR_BASE + 0u, ttbrVal);
        AppleIspWr32(dart, T6031_DART_TCR_BASE + 0u,
                  T6031_DART_TCR_FOUR_LEVEL | T6031_DART_TCR_TRANSLATE);

        ULONG en = AppleIspRd32(dart, T6031_DART_ENABLE_STREAMS);
        AppleIspWr32(dart, T6031_DART_ENABLE_STREAMS, en | 1u);
    }

    s->DartActive = TRUE;
    T6031DartFlushSid0(s);
    T6031ProgramDapf(s);

    AppleIspAdvancePhase(Device, NtasiIspPhaseDartAdopted);
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareMappingVerified);
    return STATUS_SUCCESS;
}

static VOID T6031DartDeactivateAndFree(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    if (S->DartActive && S->PmgrSysUp) {
        for (ULONG d = 0; d < 3u; ++d) {
            PUCHAR dart = S->Dart[d];
            if (!dart)
                continue;
            AppleIspWr32(dart, T6031_DART_DISABLE_STREAMS, 1u);
            AppleIspWr32(dart, T6031_DART_TCR_BASE, 0u);
            AppleIspWr32(dart, T6031_DART_TTBR_BASE, 0u);
        }
        T6031DartFlushSid0(S);
        S->DartActive = FALSE;
    }

    if (S->MainTailChunks.Count > 0u) {
        AppleIspDirectFreeChunkList(&S->MainTailChunks);
        S->MainTailIova = 0;
        S->MainTailSize = 0;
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

    for (ULONG i = 0; i < S->L1Count; ++i) {
        if (S->L1List[i].Allocation) {
            MmFreeContiguousMemorySpecifyCache(S->L1List[i].Allocation,
                                               NTASI_ISP_DART_PAGE_SIZE,
                                               MmNonCached);
        }
    }
    RtlZeroMemory(S->L1List, sizeof(S->L1List));
    S->L1Count = 0;

    if (S->L0Alloc) {
        MmFreeContiguousMemorySpecifyCache(S->L0Alloc, NTASI_ISP_DART_PAGE_SIZE, MmNonCached);
        S->L0Alloc = NULL;
        S->L0 = NULL;
        S->L0Phys = 0;
    }
}

/* ----------------------------------------------------- Surface Allocation */


static NTSTATUS T6031ResetAndStage1(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    NTSTATUS st;

    /* 1. Power up ps_ispsens0 and ps_isp_sys first (DART lives inside isp_sys) */
    st = AppleIspDirectPmgrSet("T6031", s->PmgrSens, 0u, NTASI_ISP_PMGR_PS_ACTIVE);
    if (!NT_SUCCESS(st))
        return st;
    s->PmgrSensUp = TRUE;

    st = AppleIspDirectPmgrSet("T6031", s->PmgrSys, 0u, NTASI_ISP_PMGR_PS_ACTIVE);
    if (!NT_SUCCESS(st))
        return st;
    s->PmgrSysUp = TRUE;

    /* 2. Init 4-level DART + map firmware & heap tail + program DAPF */
    st = T6031DartInitAndMap(Device);
    if (!NT_SUCCESS(st))
        return st;

    /* 3. Raise the 6 T6030/T6031 ISP15 sub-domains in parent-first order */
    const ULONG *subDomains = (Device->Backend && Device->Backend->ChipId == 0x6030u)
                                  ? g_T6030SubDomains
                                  : g_T6031SubDomains;
    const CHAR *socTag = Device->Backend ? Device->Backend->Name : "T6031";
    st = AppleIspDirectSubDomainsUp(Device, socTag, s->PmgrSub, subDomains,
                                    RTL_NUMBER_OF(g_T6031SubDomains));
    if (!NT_SUCCESS(st))
        return st;
    AppleIspAdvancePhase(Device, NtasiIspPhasePowerDomainsUp);

    /* Re-apply DAPF after sub-domains come up */
    T6031ProgramDapf(s);

    /* ISP15 requires GPIO_CLOCK_EN = 1 before reset */
    AppleIspWr32(s->Gpio, T6031_GPIO_CLOCK_EN, 1u);

    /* 4. Legacy ISP15 coprocessor reset (Linux isp_reset_coproc) */
    AppleIspWr32(s->Coproc, T6031_COPROC_EDPRCR, 2u);

    AppleIspWr32(s->Coproc, T6031_COPROC_FABRIC_0, 0x00ff00ffu);
    AppleIspWr32(s->Coproc, T6031_COPROC_FABRIC_1, 0x00ff00ffu);
    AppleIspWr32(s->Coproc, T6031_COPROC_FABRIC_2, 0x00ff00ffu);
    AppleIspWr32(s->Coproc, T6031_COPROC_FABRIC_3, 0x00ff00ffu);

    AppleIspWr32(s->Coproc, T6031_COPROC_IRQ_MASK_0, 0xffffffffu);
    AppleIspWr32(s->Coproc, T6031_COPROC_IRQ_MASK_1, 0xffffffffu);
    AppleIspWr32(s->Coproc, T6031_COPROC_IRQ_MASK_2, 0xffffffffu);
    AppleIspWr32(s->Coproc, T6031_COPROC_IRQ_MASK_3, 0xffffffffu);
    AppleIspWr32(s->Coproc, T6031_COPROC_IRQ_MASK_4, 0xffffffffu);
    AppleIspWr32(s->Coproc, T6031_COPROC_IRQ_MASK_5, 0xffffffffu);

    /* Non-fatal drain reads matching Linux isp-fw.c:400-411 */
    for (ULONG r = 0; r < 128u; ++r) {
        if (AppleIspRd32(s->Coproc, T6031_COPROC_DRAIN_0) == 0u)
            break;
    }
    for (ULONG r = 0; r < 128u; ++r) {
        if (AppleIspRd32(s->Coproc, T6031_COPROC_DRAIN_1) == 0u)
            break;
    }

    for (ULONG w = 0; w < 200u; ++w) {
        if ((AppleIspRd32(s->Coproc, T6031_COPROC_STATUS) & T6031_COPROC_IN_WFI) != 0u)
            break;
        AppleIspDelayMs(1);
    }
    AppleIspAdvancePhase(Device, NtasiIspPhaseCoprocReset);

    /* 5. Scratch handshake (boot_mode = 0 in GPIO[6], mbox[0x08] = 0, CONTROL = 0 -> 0x10) */
    for (ULONG i = 0; i < 8u; ++i)
        AppleIspWr32(s->Gpio, i * 4u, 0u);
    AppleIspWr32(s->Mbox, T6031_MBOX_IRQ_ENABLE, 0u);

    AppleIspWr32(s->Coproc, T6031_COPROC_CONTROL, 0u);
    __dsb(_ARM64_BARRIER_SY);
    AppleIspWr32(s->Coproc, T6031_COPROC_CONTROL, T6031_COPROC_START);
    s->CoprocStarted = TRUE;

    st = AppleIspDirectPollGpio("T6031", s->Gpio, 7u, NTASI_ISP_FW_MAGIC_ALIVE, 1000u);
    if (!NT_SUCCESS(st)) {
        T6031DartCaptureErrors(s);
        AppleIspDirectLogStr(s, "STG1_TO g7=0x"); AppleIspDirectLogHex(s, AppleIspRd32(s->Gpio, 7u * 4u));
        AppleIspDirectLogStr(s, " st=0x"); AppleIspDirectLogHex(s, AppleIspRd32(s->Coproc, T6031_COPROC_STATUS));
        AppleIspDirectLogStr(s, "\n");
        return st;
    }

    Device->Telemetry.Stage1Magic = NTASI_ISP_FW_MAGIC_ALIVE;
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareAlive);
    return STATUS_SUCCESS;
}

static NTSTATUS T6031Stage2(_Inout_ PNTASI_ISP_DEVICE Device)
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

    AppleIspDirectLogStr(s, "STG2 ch="); AppleIspDirectLogHex(s, numChans);
    AppleIspDirectLogStr(s, " off=0x"); AppleIspDirectLogHex(s, argsOffset);
    AppleIspDirectLogStr(s, " flg=0x"); AppleIspDirectLogHex(s, descFlags);
    AppleIspDirectLogStr(s, " ext=0x"); AppleIspDirectLogHex(s, extraSize);
    AppleIspDirectLogStr(s, "\n");

    if (numChans == 0u || numChans > NTASI_ISP_IPC_MAX_CHANNELS ||
        extraSize == 0u || extraSize > (512u * 1024u * 1024u)) {
        NTASI_ISP_ERR("T6031 Stage2 invalid: chans=%lu argsOff=0x%lx flags=0x%lx extra=0x%lx",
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

    ULONGLONG argsOffInSurf = (ULONGLONG)argsOffset + 0x40ULL;
    ULONGLONG cmdOffInSurf  = argsOffInSurf + T6031_BOOTARGS_SIZE + 0x40ULL;
    if (cmdOffInSurf + 0xb00ULL > Device->IpcSurface.Size) {
        NTASI_ISP_ERR("T6031 Stage2 argsOffset=0x%lx does not fit IPC surface", argsOffset);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    Device->Layout.args_offset_in_surface = argsOffInSurf;
    Device->Layout.args_iova = Device->IpcSurface.Iova + argsOffInSurf;
    Device->Layout.cmd_offset_in_surface = cmdOffInSurf;
    Device->Layout.cmd_iova = Device->IpcSurface.Iova + cmdOffInSurf;
    Device->Layout.cmd_space = Device->IpcSurface.Size - cmdOffInSurf;
    Device->CommandIova = Device->Layout.cmd_iova;
    Device->CommandBlock = (PUCHAR)Device->IpcSurface.Virtual + cmdOffInSurf;

    /* Populate legacy struct isp_firmware_bootargs (0x180 bytes, Linux isp-fw.c:647) */
    PUCHAR ba = (PUCHAR)Device->IpcSurface.Virtual + argsOffInSurf;
    RtlZeroMemory(ba, T6031_BOOTARGS_SIZE);
    ULONGLONG sharedBase = NTASI_ISP_T6031_HEAP_TOP & 0xffffffffULL;
    ULONGLONG sharedSize = T6031_SHARED_CEILING - sharedBase;
    ULONGLONG unkIova1   = Device->Layout.args_iova + T6031_BOOTARGS_SIZE - 0xcULL;

    AppleIspPut64(ba + 0x008u, Device->IpcSurface.Iova);
    AppleIspPut64(ba + 0x010u, sharedBase);
    AppleIspPut64(ba + 0x018u, sharedSize);
    AppleIspPut64(ba + 0x020u, Device->ExtraSurface.Iova);
    AppleIspPut64(ba + 0x028u, Device->ExtraSurface.Size);
    AppleIspPut32(ba + 0x030u, s->Adt.IspPlatformId);
    AppleIspPut32(ba + 0x050u, (ULONG)Device->IpcSurface.Size);
    AppleIspPut32(ba + 0x068u, 0x40u);
    AppleIspPut32(ba + 0x0a4u, 0x1u);
    AppleIspPut32(ba + 0x0bcu, (ULONG)(unkIova1 & 0xffffffffULL));
    AppleIspPut32(ba + 0x17cu, 0x3u);
    __dsb(_ARM64_BARRIER_SY);

    AppleIspWr32(s->Gpio, 0u * 4u, (ULONG)(Device->Layout.args_iova & 0xffffffffULL));
    AppleIspWr32(s->Gpio, 1u * 4u, (ULONG)(Device->Layout.args_iova >> 32));
    __dsb(_ARM64_BARRIER_SY);
    AppleIspWr32(s->Gpio, 7u * 4u, NTASI_ISP_FW_MAGIC_REQUEST);

    st = AppleIspDirectPollGpio("T6031", s->Gpio, 7u, NTASI_ISP_FW_MAGIC_ALIVE, 1000u);
    if (!NT_SUCCESS(st)) {
        T6031DartCaptureErrors(s);
        AppleIspDirectLogStr(s, "STG2_TO g7=0x"); AppleIspDirectLogHex(s, AppleIspRd32(s->Gpio, 7u * 4u));
        AppleIspDirectLogStr(s, "\n");
        return st;
    }

    AppleIspAdvancePhase(Device, NtasiIspPhaseStage2Complete);
    return STATUS_SUCCESS;
}

static NTSTATUS T6031Stage3(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    ULONGLONG tableIova = (ULONGLONG)AppleIspRd32(s->Gpio, 0u * 4u) |
                          ((ULONGLONG)AppleIspRd32(s->Gpio, 1u * 4u) << 32);
    ULONGLONG tableSize = (ULONGLONG)Device->Telemetry.ChannelCount * NTASI_ISP_CHAN_DESC_SIZE;

    if (tableIova < Device->IpcSurface.Iova ||
        tableIova - Device->IpcSurface.Iova + tableSize > Device->IpcSurface.Size) {
        NTASI_ISP_ERR("T6031 Stage3 channel table 0x%I64x outside IPC", tableIova);
        AppleIspDirectLogStr(s, "STG3_BAD_TBL 0x"); AppleIspDirectLogHex(s, tableIova);
        AppleIspDirectLogStr(s, "\n");
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    ULONGLONG tableOff = tableIova - Device->IpcSurface.Iova;
    int parsed = ntasi_isp_channel_table_parse(
        (PUCHAR)Device->IpcSurface.Virtual + tableOff, (size_t)tableSize,
        Device->Telemetry.ChannelCount,
        Device->IpcSurface.Iova, Device->IpcSurface.Size,
        &Device->Channels);
    if (parsed != NTASI_ISP_IPC_OK) {
        NTASI_ISP_ERR("T6031 Stage3 channel table parse failed (%d)", parsed);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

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
    NTSTATUS st = AppleIspDirectPollGpio("T6031", s->Gpio, 3u, 0u, 2000u);
    if (!NT_SUCCESS(st)) {
        T6031DartCaptureErrors(s);
        AppleIspDirectLogStr(s, "STAGE3_TIMEOUT\n");
        return st;
    }

    /* Enable ISP15 T6031 mailbox IRQ at +0x08 */
    AppleIspWr32(s->Mbox, T6031_MBOX_IRQ_ENABLE, 0xfu);

    AppleIspAdvancePhase(Device, NtasiIspPhaseChannelsResolved);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Legacy CISP Startup & ID */

static NTSTATUS T6031StartAndIdentify(_Inout_ PNTASI_ISP_DEVICE Device)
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

    /* 2. SET_ISP_PMU_BASE (T6030: 0x350704000, T6031: 0x292284008, IN 0x10) */
    BOOLEAN isT6030 = (Device->Backend && Device->Backend->ChipId == 0x6030u) ? TRUE : FALSE;
    ULONGLONG pmuBase = isT6030 ? NTASI_ISP_T6030_PMU_BASE : NTASI_ISP_T6031_PMU_BASE;
    len = ntasi_isp_cmd_set_isp_pmu_base(blk, spc, pmuBase);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 3. SET_DSID_CLR_REG_BASE (0x200f14000, 0x1000, IN 0x14) */
    len = ntasi_isp_cmd_set_dsid_clr_req_base(blk, spc,
                                              NTASI_ISP_T6031_DSID_CLR_BASE0,
                                              NTASI_ISP_T6031_DSID_CLR_RANGE0);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* T6030 uses PMP clock/bandwidth scratch registers; skipped on T6031 (clock_scratch == 0). */
    if (isT6030) {
        len = ntasi_isp_cmd_pmp_ctrl_set(blk, spc,
                                         NTASI_ISP_T6030_CLOCK_SCRATCH, 0ULL, 0u, 8u,
                                         NTASI_ISP_T6030_BANDWIDTH_SCRATCH, 0ULL, 0u, 8u);
        st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* 4. START(0) (IN 0xc) */
    len = ntasi_isp_cmd_start(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    AppleIspAdvancePhase(Device, NtasiIspPhaseCommandChannelLive);

    /* 5. CONFIG_GET (INOUT 0x1c) */
    len = ntasi_isp_cmd_config_get(blk, spc);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;
    struct ntasi_isp_config_get_result cfg;
    if (ntasi_isp_cmd_config_get_decode(blk, spc, &cfg)) {
        Device->Telemetry.TimestampFrequency = cfg.timestamp_freq;
    }

    /* 6. CH_INFO_GET (legacy 0x118-byte INOUT form) */
    len = ntasi_isp_cmd_ch_info_get(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    struct ntasi_isp_ch_info_result info;
    if (!ntasi_isp_cmd_ch_info_decode(blk, NTASI_ISP_CMD_SIZE_CH_INFO, &info))
        return STATUS_DEVICE_PROTOCOL_ERROR;

    Device->Telemetry.SensorVersion = info.version;
    Device->Telemetry.PresetCount = info.num_presets;

    AppleIspDirectLogStr(&Device->Direct, "SENSOR ver=0x"); AppleIspDirectLogHex(&Device->Direct, info.version);
    AppleIspDirectLogStr(&Device->Direct, " presets="); AppleIspDirectLogHex(&Device->Direct, info.num_presets);
    AppleIspDirectLogStr(&Device->Direct, "\n");
    NTASI_ISP_INFO("T6031 sensor version=0x%04lx presets=%lu sn='%s'",
                   info.version, info.num_presets, info.module_sn);

    AppleIspAdvancePhase(Device, NtasiIspPhaseSensorIdentified);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleIspT6031Bring(_Inout_ PNTASI_ISP_DEVICE Device)
{
    NTSTATUS st;

    st = AppleIspDirectLoadAdtAndSnapshot(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    if (ntasi_isp_iova_init(&Device->Iova,
                            NTASI_ISP_T6031_IOVA_BASE + NTASI_ISP_T6031_HEAP_TOP,
                            NTASI_ISP_T6031_IOVA_BASE + NTASI_ISP_T6031_DART_VM_SIZE) !=
        NTASI_ISP_IOVA_OK) {
        st = STATUS_INVALID_PARAMETER;
        goto fail;
    }

    st = T6031ResetAndStage1(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T6031Stage2(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T6031Stage3(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T6031StartAndIdentify(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    return STATUS_SUCCESS;

fail:
    AppleIspRecordFailure(Device, st);
    return st;
}

/* ----------------------------------------------------- Legacy IMX558 Capture Config */

static NTSTATUS AppleIspT6031ConfigureCapture(_Inout_ PNTASI_ISP_DEVICE Device,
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

    /* Clean cold-restart if prior streams accumulated high SHAREDMALLOC, leaked
     * in-flight buffers on halt, or timed out (idle restarts normally happen
     * asynchronously after KSSTATE_STOP at >100 surfaces). */
    if (Device->Direct.NeedColdRestart ||
        Device->SharedSurfaceCount > 180u ||
        Device->Telemetry.CommandTimeouts > 0u) {
        st = AppleIspDirectColdRestart(Device);
        if (!NT_SUCCESS(st))
            return st;
    }

    blk = Device->CommandBlock;
    spc = (size_t)Device->Layout.cmd_space;

    /* 1. FLICKER_SENSOR_SET(0) (INOUT 0xc) */
    len = ntasi_isp_cmd_flicker_sensor_set(blk, spc, 0u);
    (VOID)AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);

    /* 2. Load optional IMX558 calibration setfile (isp_1921_01XX.dat, 64-bit IN-only) */
    if (Device->Telemetry.SensorVersion == NTASI_ISP_SENSOR_VERSION_IMX558 &&
        Device->DataSurface.Virtual &&
        Device->DataSurface.Size >= NTASI_ISP_SETFILE_MIN_SIZE) {
        ULONG setfileSize = 0u;
        st = AppleIspDirectReadSetfileFromDisk(Device, g_T6031Imx558SetfilePaths, RTL_NUMBER_OF(g_T6031Imx558SetfilePaths), T6031SetfileIsImx558, NULL, &setfileSize);
        if (NT_SUCCESS(st) && setfileSize >= NTASI_ISP_SETFILE_MIN_SIZE) {
            __dsb(_ARM64_BARRIER_SY);
            RtlZeroMemory(blk, NTASI_ISP_CMD_SIZE_CH_SET_FILE_LOAD64);
            AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_SET_FILE_LOAD));
            AppleIspPut32(blk + 0x08u, 0u);
            AppleIspPut64(blk + 0x0cu, Device->DataSurface.Iova);
            AppleIspPut32(blk + 0x14u, setfileSize);
            st = AppleIspDirectCommandSend(Device, NTASI_ISP_CMD_SIZE_CH_SET_FILE_LOAD64, 0u);
            if (NT_SUCCESS(st)) {
                Device->Telemetry.CalibrationLoaded = 1u;
                AppleIspDirectLogStr(&Device->Direct, "CALIB_OK sz=0x");
                AppleIspDirectLogHex(&Device->Direct, setfileSize);
                AppleIspDirectLogStr(&Device->Direct, "\n");
            } else {
                NTASI_ISP_ERR("T6031 setfile load failed 0x%08lx (continuing)", st);
            }
        } else {
            NTASI_ISP_ERR("T6031 optional setfile not found (0x%08lx)", st);
        }
    }

    /* Note: lpdp == false on T6031, power-line freq skipped on legacy ABI */

    /* 3. SBS_ENABLE(1) */
    len = ntasi_isp_cmd_ch_sbs_enable(blk, spc, 0u, 1u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 4. CAMERA_CONFIG_SELECT(0) — pinned to config 0 (higher configs invoke ANE MLVNR) */
    len = ntasi_isp_cmd_ch_camera_config_select(blk, spc, 0u, ntasi_isp_mode_config_index(ModeIndex));
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;
    AppleIspAdvancePhase(Device, NtasiIspPhaseConfigSelected);

    /* 5. Buffer recycle mode + start */
    len = ntasi_isp_cmd_ch_buffer_recycle_mode_set(blk, spc, 0u,
                                                   NTASI_ISP_BUFFER_RECYCLE_MODE_EMPTY_ONLY);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_buffer_recycle_start(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 6. CH_CROP_SCL1_SET (x, y, width, height — NOT x+w, y+h!) */
    len = ntasi_isp_cmd_ch_crop_set(blk, spc, true, 0u,
                                    mode->crop_x, mode->crop_y,
                                    mode->crop_width, mode->crop_height);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 7. CH_OUTPUT_CONFIG_SCL1_SET (NV12 2-plane Rec709) */
    uint32_t strides[3] = { geo.stride[0], geo.stride[1], 0u };
    len = ntasi_isp_cmd_ch_output_config_set(blk, spc, true, 0u,
                                             mode->output_width, mode->output_height,
                                             strides,
                                             NTASI_ISP_COLORSPACE_REC709,
                                             NTASI_ISP_OUTPUT_FORMAT_YUV_2PLANE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 8. PREVIEW_STREAM_SET(1), CNR, MBNR */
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

    /* 9. AE suite (legacy ABI includes AE_FD_SCENE_METERING_CONFIG_SET — INOUT!) */
    len = ntasi_isp_cmd_apple_ch_ae_fd_scene_metering_config_set(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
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

    /* 10. Frame rate limits (legacy ABI: after SIF_PIXEL_FORMAT_SET) */
    len = ntasi_isp_cmd_ch_ae_frame_rate_max_set(blk, spc, 0u, NTASI_ISP_FRAME_RATE_DEN_MAX);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_frame_rate_min_set(blk, spc, 0u, NTASI_ISP_FRAME_RATE_DEN_MIN);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 11. TNR OFF (ISP_TEMPORAL_FILTER_OFF for IMX558 on T6031) */
    RtlZeroMemory(blk, 0x0cu);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(T6031_CMD_TNR_DISABLE));
    AppleIspPut32(blk + 0x08u, 0u);
    st = AppleIspDirectCommandSend(Device, 0x0cu, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x0cu);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(T6031_CMD_MOTION_HIST_STOP));
    AppleIspPut32(blk + 0x08u, 0u);
    st = AppleIspDirectCommandSend(Device, 0x0cu, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x0cu);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(T6031_CMD_TNR_STOP));
    AppleIspPut32(blk + 0x08u, 0u);
    st = AppleIspDirectCommandSend(Device, 0x0cu, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 12. Legacy buffer pools: META (0x4a40) + META_CAPTURE (0x4a40) only (INOUT 0x9c) */
    len = ntasi_isp_cmd_ch_buffer_pool_config_set(blk, spc, 0u, T6031_POOL_META,
                                                  (USHORT)NTASI_ISP_META_BUFFERS,
                                                  NTASI_ISP_T6031_META_SIZE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_buffer_pool_config_set(blk, spc, 0u, T6031_POOL_META_CAPTURE,
                                                  (USHORT)NTASI_ISP_META_BUFFERS,
                                                  NTASI_ISP_T6031_META_SIZE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    Device->ActiveModeIndex = ModeIndex;
    AppleIspAdvancePhase(Device, NtasiIspPhaseCaptureConfigured);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Stream Pools & Submit */


static VOID AppleIspT6031Teardown(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    if (Device->Telemetry.Phase >= (ULONG)NtasiIspPhaseCommandChannelLive &&
        Device->Telemetry.CommandTimeouts == 0u &&
        Device->CommandBlock && s->Gpio && s->PmgrSubUp) {
        size_t len = ntasi_isp_cmd_stop(Device->CommandBlock, (size_t)Device->Layout.cmd_space, 0u);
        if (len)
            (VOID)AppleIspDirectCommandSend(Device, (ULONG)len, 0u);

        /* POWER_DOWN is posted and answered in GPIO[0] == 0x8042006.
         * Write the request marker AFTER CISP_CMD_STOP, right before POWER_DOWN. */
        AppleIspWr32(s->Gpio, 0u, NTASI_ISP_FW_MAGIC_REQUEST);
        len = ntasi_isp_cmd_power_down(Device->CommandBlock, (size_t)Device->Layout.cmd_space);
        if (len && ntasi_isp_channel_for_role(&Device->Channels, NTASI_ISP_CHAN_IO)) {
            struct ntasi_isp_channel *mut =
                &Device->Channels.channels[Device->Channels.role_index[NTASI_ISP_CHAN_IO]];
            struct ntasi_isp_message req;
            ntasi_isp_cisp_request(&req, Device->CommandIova, (ULONG)len, 0u);
            AppleIspDirectWriteMsg(Device, mut, mut->cursor, &req);
            AppleIspDirectRingDoorbell(Device, mut);
        }
        (VOID)AppleIspDirectPollGpio("T6031", s->Gpio, 0u, NTASI_ISP_FW_MAGIC_ALIVE, 500u);
    }

    /*
     * The mailbox, GPIO and coprocessor sit in the sub-domains.  Bring-up can
     * stop before it raised them, and then there is no firmware to quiet.
     */
    if (s->PmgrSubUp) {
        AppleIspWr32(s->Mbox, T6031_MBOX_IRQ_ENABLE, 0u);
        AppleIspWr32(s->Gpio, 4u, NTASI_ISP_FW_MARKER_IRQ_TEARDOWN);
    }

    if (s->CoprocStarted && s->PmgrSubUp) {
        for (ULONG i = 0; i < 200u; ++i) {
            if ((AppleIspRd32(s->Coproc, T6031_COPROC_STATUS) & T6031_COPROC_IN_WFI) != 0u)
                break;
            AppleIspDelayMs(1);
        }
    }
    s->CoprocStarted = FALSE;

    const ULONG *subDomains = (Device->Backend && Device->Backend->ChipId == 0x6030u)
                                  ? g_T6030SubDomains
                                  : g_T6031SubDomains;
    const CHAR *socTag = Device->Backend ? Device->Backend->Name : "T6031";
    AppleIspDirectSubDomainsDown(Device, socTag, s->PmgrSub, subDomains,
                                 RTL_NUMBER_OF(g_T6031SubDomains));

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

    T6031DartDeactivateAndFree(s);

    if (s->PmgrSysUp && s->PmgrSys) {
        (VOID)AppleIspDirectPmgrSet("T6031", s->PmgrSys, 0u, NTASI_ISP_PMGR_PS_PWRGATE);
        s->PmgrSysUp = FALSE;
    }
    if (s->PmgrSensUp && s->PmgrSens) {
        (VOID)AppleIspDirectPmgrSet("T6031", s->PmgrSens, 0u, NTASI_ISP_PMGR_PS_PWRGATE);
        s->PmgrSensUp = FALSE;
    }

    if (s->FwDataMap && s->PristineData) {
        RtlCopyMemory(s->FwDataMap, s->PristineData, s->PristineDataSize);
        __dsb(_ARM64_BARRIER_SY);
    }
}

/* ----------------------------------------------------- Backend Descriptor */

const NTASI_ISP_DIRECT_BACKEND g_AppleIspBackendT6030 = {
    .Name                    = "T6030",
    .ChipId                  = 0x6030u,
    .DefaultPlatformId       = NTASI_ISP_T6031_PLATFORM_ID,
    .FwIovaMask              = ~0ULL,
    .CoprocStatusOff         = T6031_COPROC_STATUS,
    .MboxIrqIntOff           = T6031_MBOX_IRQ_INT,
    .Mbox2DoorbellOff        = T6031_MBOX2_DOORBELL,
    .Mbox2AckOff             = T6031_MBOX2_ACK,
    .MetaPoolType            = T6031_POOL_META,
    .CapMetaPoolType         = 0u,
    .RenderedPoolType        = T6031_POOL_RENDERED_SCL1,
    .MetaStride              = NTASI_ISP_T6031_META_STRIDE,
    .CapMetaBuffers          = 0u,
    .CapMetaStride           = 0u,
    .HasCapMeta              = FALSE,
    .DeferFramesUntilStart   = FALSE,
    .Detect                  = AppleIspT6030Detect,
    .MapResources            = AppleIspT6031MapResources,
    .UnmapResources          = AppleIspT6031UnmapResources,
    .IsrAck                  = AppleIspT6031IsrAck,
    .WdtKick                 = NULL,
    .DartMapRange            = T6031DartMapRange,
    .DartUnmapRange          = T6031DartUnmapRange,
    .DartFlushSid0           = T6031DartFlushSid0,
    .DartCaptureErrors       = T6031DartCaptureErrors,
    .Bring                   = AppleIspT6031Bring,
    .Teardown                = AppleIspT6031Teardown,
    .ConfigureCapture        = AppleIspT6031ConfigureCapture,
};

const NTASI_ISP_DIRECT_BACKEND g_AppleIspBackendT6031 = {
    .Name                    = "T6031",
    .ChipId                  = 0x6031u,
    .DefaultPlatformId       = NTASI_ISP_T6031_PLATFORM_ID,
    .FwIovaMask              = ~0ULL,
    .CoprocStatusOff         = T6031_COPROC_STATUS,
    .MboxIrqIntOff           = T6031_MBOX_IRQ_INT,
    .Mbox2DoorbellOff        = T6031_MBOX2_DOORBELL,
    .Mbox2AckOff             = T6031_MBOX2_ACK,
    .MetaPoolType            = T6031_POOL_META,
    .CapMetaPoolType         = 0u,
    .RenderedPoolType        = T6031_POOL_RENDERED_SCL1,
    .MetaStride              = NTASI_ISP_T6031_META_STRIDE,
    .CapMetaBuffers          = 0u,
    .CapMetaStride           = 0u,
    .HasCapMeta              = FALSE,
    .DeferFramesUntilStart   = FALSE,
    .Detect                  = AppleIspT6031Detect,
    .MapResources            = AppleIspT6031MapResources,
    .UnmapResources          = AppleIspT6031UnmapResources,
    .IsrAck                  = AppleIspT6031IsrAck,
    .WdtKick                 = NULL,
    .DartMapRange            = T6031DartMapRange,
    .DartUnmapRange          = T6031DartUnmapRange,
    .DartFlushSid0           = T6031DartFlushSid0,
    .DartCaptureErrors       = T6031DartCaptureErrors,
    .Bring                   = AppleIspT6031Bring,
    .Teardown                = AppleIspT6031Teardown,
    .ConfigureCapture        = AppleIspT6031ConfigureCapture,
};

const NTASI_ISP_DIRECT_BACKEND g_AppleIspBackendT6034 = {
    .Name                    = "T6034",
    .ChipId                  = 0x6034u,
    .DefaultPlatformId       = NTASI_ISP_T6031_PLATFORM_ID,
    .FwIovaMask              = ~0ULL,
    .CoprocStatusOff         = T6031_COPROC_STATUS,
    .MboxIrqIntOff           = T6031_MBOX_IRQ_INT,
    .Mbox2DoorbellOff        = T6031_MBOX2_DOORBELL,
    .Mbox2AckOff             = T6031_MBOX2_ACK,
    .MetaPoolType            = T6031_POOL_META,
    .CapMetaPoolType         = 0u,
    .RenderedPoolType        = T6031_POOL_RENDERED_SCL1,
    .MetaStride              = NTASI_ISP_T6031_META_STRIDE,
    .CapMetaBuffers          = 0u,
    .CapMetaStride           = 0u,
    .HasCapMeta              = FALSE,
    .DeferFramesUntilStart   = FALSE,
    .Detect                  = AppleIspT6034Detect,
    .MapResources            = AppleIspT6031MapResources,
    .UnmapResources          = AppleIspT6031UnmapResources,
    .IsrAck                  = AppleIspT6031IsrAck,
    .WdtKick                 = NULL,
    .DartMapRange            = T6031DartMapRange,
    .DartUnmapRange          = T6031DartUnmapRange,
    .DartFlushSid0           = T6031DartFlushSid0,
    .DartCaptureErrors       = T6031DartCaptureErrors,
    .Bring                   = AppleIspT6031Bring,
    .Teardown                = AppleIspT6031Teardown,
    .ConfigureCapture        = AppleIspT6031ConfigureCapture,
};
