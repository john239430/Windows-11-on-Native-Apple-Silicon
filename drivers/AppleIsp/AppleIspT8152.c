/* SPDX-License-Identifier: MIT */
/*
 * AppleIspT8152.c -- Apple M6 (T8152 / J804) FaceTime HD Camera (ISP + IMX958)
 * native Windows 11 ARM64 backend.
 *
 * Implements the J804 T8152 RTKit ISP bring-up, native Exclave PIODMA
 * configuration (piostate=4), 3-fuse LPDP calibration, IMX958 config 7
 * (3040x2880) NV12 streaming, secure CIL privacy LED control, capture WDT
 * servicing, and safe teardown with __DATA restoration.
 */

#include "AppleIsp.h"

/* ----------------------------------------------------- Setfile Search Paths */

/*
 * Raw IMX958 ISP calibration setfile extracted from macOS.
 * CRITICAL: T8152 loads the raw isp_2224_01XX.dat WITHOUT ntasi_isp_setfile_fixup_h17().
 */
static const PCWSTR g_T8152Imx958SetfilePaths[3] = {
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2224_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple\\isp_2224_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple-isp-imx958-setfile.bin",
};

/* ----------------------------------------------------- Hardware Definitions */

/* ASC wrapper offsets (0x32D600000) */
#define T8152_ASC_QUIESCE          0x40u
#define T8152_ASC_CPU_CONTROL      0x44u
#define T8152_ASC_CPU_STATUS       0x48u
#define T8152_ASC_QUIESCED         (1u << 25)
#define T8152_ASC_CPU_RUN          (1u << 4)

/* Handshake words (0x32E9A1000, strictly 0x20 bytes; NEVER touch +0x20+) */
#define T8152_HS_SIZE              0x20u
#define T8152_HS_MAGIC             0x08042006u
#define T8152_HS_ARGS_SET          0xF7FBDFF9u
#define T8152_HS_H16_FLAG          (1u << 1)
#define T8152_HS_EXTRA_MAX         0x10000000u

/* Post-office mailbox #14 (0x316020E00, 0x80 bytes) */
#define T8152_MBOX_RECV0           0x00u
#define T8152_MBOX_RECV1           0x08u
#define T8152_MBOX_SEND0           0x10u
#define T8152_MBOX_SEND1           0x18u
#define T8152_MBOX_CTRL            0x20u
#define T8152_MBOX_RX_CNT_MASK     0x0000000Fu
#define T8152_MBOX_TX_FREE_SHIFT   8u
#define T8152_MBOX_TX_FREE_MASK    0x0000000Fu

/* PMGR2 PSD services 34..37 (0x303A12200, stride 0x100) */
#define T8152_PSD_STRIDE           0x100u
#define T8152_PSD_STATE            0x80u
#define T8152_PSD_REQ              0x90u
#define T8152_PSD_ACK              0xBCu
#define T8152_PSD_OFF_REQ          6u

/* Gen3 DART (T8110 layout, owned streams ONLY, NEVER reset) */
#define T8152_DART_LOCK            0x200u
#define T8152_DART_LOCK_BIT        (1u << 0)
#define T8152_DART_ENABLE_STREAMS  0xC00u
#define T8152_DART_DISABLE_STREAMS 0xC20u
#define T8152_DART_TCR_BASE        0x1000u
#define T8152_DART_TTBR_BASE       0x1400u
#define T8152_DART_ERR_SID_BASE    0x8000u
#define T8152_DART_TCR_TRANSLATE   (1u << 0)
#define T8152_DART_TCR_REMAP_EN    (1u << 7)
#define T8152_DART_TTBR_VALID      (1u << 0)

/* Owned streams: SID 0 + remaps {1, 6, 7, 8, 10, 11} -> 0 */
static const ULONG g_T8152RemapSids[] = { 1u, 6u, 7u, 8u, 10u, 11u };
static const ULONG g_T8152OwnedSids[] = { 0u, 1u, 6u, 7u, 8u, 10u, 11u };
#define T8152_DART_OWNED_MASK      0x0DC3u

/* DAPF slice layout (0x32E950000, 9 slices x 0x40 stride) */
#define T8152_DAPF_STRIDE          0x40u
#define T8152_DAPF_CTRL0           0x00u
#define T8152_DAPF_CTRL1           0x04u
#define T8152_DAPF_START           0x08u
#define T8152_DAPF_END             0x10u
#define T8152_DAPF_CTRL2           0x20u
#define T8152_DAPF_CTRL0_VAL       0x31u
#define T8152_DAPF_CTRL1_VAL       0u
#define T8152_DAPF_CTRL2_DEFAULT   0xCC3u
#define T8152_DAPF_ENABLE_BIT      (1u << 0)

/* Fallback J804 9 DAPF windows if handoff->dapf_count == 0 */
static const struct j804_isp_dapf_win g_T8152DefaultDapf[9] = {
    { 0x300704000ULL, 0x300704143ULL, 0xCC3u, 0u },
    { 0x300730000ULL, 0x300733FFFULL, 0xCC3u, 0u },
    { 0x300E1C000ULL, 0x300E1C003ULL, 0xCC3u, 0u },
    { 0x31060C000ULL, 0x310628003ULL, 0xCC3u, 0u },
    { 0x419618000ULL, 0x419618003ULL, 0xCC3u, 0u },
    { 0x220104000ULL, 0x2201162FCULL, 0xCC3u, 0u },
    { 0x3003C0000ULL, 0x3003E4000ULL, 0xCC3u, 0u },
    { 0x302824000ULL, 0x302824004ULL, 0xCC3u, 0u },
    { 0x3028D8000ULL, 0x3028DC000ULL, 0xCC3u, 0u },
};

/* Capture watchdog (0x36FB10000) */
#define T8152_WDT_KICK             0x00u
#define T8152_WDT_RELOAD           0x08u
#define T8152_WDT_CLEAR            0x0Cu
#define T8152_WDT_RELOAD_VAL       0x244140u

/* Secure CIL privacy LED GPIO (0x35A000340, 4 bytes) */
#define T8152_CIL_ON               0x00474203u /* output-high + input-enable */
#define T8152_CIL_OFF_LOW          0x00474202u /* output-low  + input-enable */
#define T8152_CIL_OFF_TERMINAL     0x00474002u /* terminal output-off        */
#define T8152_CIL_CHECK_MASK       0x0000000Fu

/* Native Exclave RT/BULK PIODMA + DescriptorFetch (piostate=4) */
static const ULONG g_T8152PioOffsets[8] = {
    0x24u, 0x28u, 0x2Cu, 0x30u, 0x100u, 0x104u, 0x108u, 0x10Cu
};
static const ULONG g_T8152PioValues[8] = {
    0x32D80000u, 0x32D80800u, 0x32E00000u, 0x32D60000u,
    0x10u, 0x10u, 0x10u, 0x10u
};
static const ULONG g_T8152PioPrecheckZero[4] = { 0x34u, 0x38u, 0x3Cu, 0x40u };
#define T8152_PIO_HWCMD_ENABLE     0x124u
#define T8152_DESC_BULK_OFF        0x400u
#define T8152_DESC_RT_OFF          0x420u
#define T8152_DESC_RT_CFG_BEFORE   0x01310000u
#define T8152_DESC_RT_CFG_AFTER    0x01310002u
#define T8152_DESC_BULK_CFG_BEFORE 0x01300000u
#define T8152_DESC_BFR_VAL         0x10u
#define T8152_DESC_RT_STT_VAL      0x01C00008u
#define T8152_DESC_BULK_STT_VAL    0x01FA0002u

/* RTKit v12 protocol */
#define T8152_RTK_EP_MGMT          0x00u
#define T8152_RTK_EP_CRASHLOG      0x01u
#define T8152_RTK_EP_SYSLOG        0x02u
#define T8152_RTK_EP_APP_BASE      0x20u
#define T8152_RTK_MGMT_SHIFT       52u
#define T8152_RTK_MGMT_HELLO       1u
#define T8152_RTK_MGMT_HELLO_ACK   2u
#define T8152_RTK_MGMT_START_EP    5u
#define T8152_RTK_MGMT_IOP_PWR     6u
#define T8152_RTK_MGMT_IOP_PWR_ACK 7u
#define T8152_RTK_MGMT_EPMAP       8u
#define T8152_RTK_MGMT_AP_PWR      0x0Bu
#define T8152_RTK_EPMAP_DONE       (1ULL << 51)
#define T8152_RTK_START_EP_FLAG    (1ULL << 1)
#define T8152_RTK_PWR_OFF          0x00u
#define T8152_RTK_PWR_ON           0x20u
#define T8152_RTK_BUF_REQ          1u
#define T8152_RTK_SYSLOG_LOG       5u
#define T8152_RTK_SYSLOG_INIT      8u
#define T8152_RTK_MIN_VER          11u
#define T8152_RTK_MAX_VER          12u

/* H16 bootargs & 0x28-byte RTKit IPC wire format */
#define T8152_ARGS_GAP             0x40u
#define T8152_ARGS_ZERO            0x280u
#define T8152_CMD_OFFSET           0x2C0u
#define T8152_CMD_MIN_SPACE        0x1000u
#define T8152_ENTRY_SIZE           0x28u
#define T8152_PREFILL_PITCH        0x40u
#define T8152_SRC_VALID            (1u << 8)

/* Bring-up CISP constants */
#define T8152_DSID_CLR_BASE0       0x220114000ULL
#define T8152_DSID_CLR_RANGE0      0x2FCu
#define T8152_PMP_CLOCK_SCRATCH    0x3028DC000ULL
#define T8152_PMP_BW_SCRATCH       0x302824000ULL

/* H17/T8152 CISP opcodes */
#define T8152_CMD_SET_DSID_MULTI_BC  0x3206u
#define T8152_CMD_LOCAL_RAW_ENABLE   0x0125u
#define T8152_CMD_MASTER_SLAVE_SYNC  0x0138u
#define T8152_CMD_AE_FLICKER_FREQ    0x8212u
#define T8152_CMD_TNR_BAND0_MOD      0xC11Cu
#define T8152_CMD_TNR_BAND0_THRESH   0xC11Du
#define T8152_CMD_TNR_HIGH_STRENGTH  0xC120u

#define T8152_POOL_META              0x0u
#define T8152_POOL_META_CAPTURE      0x8u
#define T8152_POOL_RENDERED_SCL1     0x9u
#define T8152_BUFLIST_POOL_CAPMETA   0x2u
#define T8152_CH_INFO_SIZE           0x190u

#define T8152_META_MIN               0x1000u
#define T8152_META_MAX               0x10000u
#define T8152_META_DEFAULT           0x4D00u
#define T8152_CAPMETA_MAX            0x80000u

/* ----------------------------------------------------- Low-Level Helpers */

static __forceinline VOID T8152Put16(_Out_writes_bytes_(2) PUCHAR P, _In_ USHORT V)
{
    P[0] = (UCHAR)(V & 0xFFu);
    P[1] = (UCHAR)((V >> 8) & 0xFFu);
}

static __forceinline VOID T8152Put32(_Out_writes_bytes_(4) PUCHAR P, _In_ ULONG V)
{
    P[0] = (UCHAR)(V & 0xFFu);
    P[1] = (UCHAR)((V >> 8) & 0xFFu);
    P[2] = (UCHAR)((V >> 16) & 0xFFu);
    P[3] = (UCHAR)((V >> 24) & 0xFFu);
}

static __forceinline VOID T8152Put64(_Out_writes_bytes_(8) PUCHAR P, _In_ ULONGLONG V)
{
    T8152Put32(P, (ULONG)(V & 0xFFFFFFFFULL));
    T8152Put32(P + 4, (ULONG)(V >> 32));
}

static __forceinline USHORT T8152Get16(_In_reads_bytes_(2) const UCHAR *P)
{
    return (USHORT)((USHORT)P[0] | ((USHORT)P[1] << 8));
}

static __forceinline ULONG T8152Get32(_In_reads_bytes_(4) const UCHAR *P)
{
    return (ULONG)P[0] |
           ((ULONG)P[1] << 8) |
           ((ULONG)P[2] << 16) |
           ((ULONG)P[3] << 24);
}

static __forceinline ULONGLONG T8152Get64(_In_reads_bytes_(8) const UCHAR *P)
{
    return (ULONGLONG)T8152Get32(P) |
           ((ULONGLONG)T8152Get32(P + 4) << 32);
}

static __forceinline ULONG T8152Rd32(_In_ PUCHAR Base, _In_ ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __forceinline VOID T8152Wr32(_In_ PUCHAR Base, _In_ ULONG Off, _In_ ULONG Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

static __forceinline ULONGLONG T8152Rd64(_In_ PUCHAR Base, _In_ ULONG Off)
{
    return READ_REGISTER_ULONG64((volatile ULONGLONG *)(Base + Off));
}

static __forceinline VOID T8152Wr64(_In_ PUCHAR Base, _In_ ULONG Off, _In_ ULONGLONG Val)
{
    WRITE_REGISTER_ULONG64((volatile ULONGLONG *)(Base + Off), Val);
}

static __forceinline ULONGLONG T8152AlignUp(_In_ ULONGLONG Val, _In_ ULONGLONG Align)
{
    return (Val + Align - 1ULL) & ~(Align - 1ULL);
}

static __forceinline ULONGLONG T8152AlignDown(_In_ ULONGLONG Val, _In_ ULONGLONG Align)
{
    return Val & ~(Align - 1ULL);
}

static __forceinline ULONGLONG T8152Dva36(_In_ ULONGLONG Raw)
{
    return Raw & NTASI_ISP_T8152_DVA_MASK;
}

static __forceinline ULONGLONG T8152WithVm(_In_ const APPLE_ISP_T8152_STATE *S,
                                           _In_ ULONGLONG Raw)
{
    if (S->VmBase != 0ULL && (Raw & ~NTASI_ISP_T8152_DVA_MASK) == 0ULL)
        return Raw | S->VmBase;
    return Raw;
}

static __forceinline ULONGLONG T8152RtkMgmtMsg(_In_ UCHAR Type)
{
    return ((ULONGLONG)Type) << T8152_RTK_MGMT_SHIFT;
}

static __forceinline UCHAR T8152RtkMgmtType(_In_ ULONGLONG Msg)
{
    return (UCHAR)((Msg >> T8152_RTK_MGMT_SHIFT) & 0xFFu);
}

/* ----------------------------------------------------- Rolling Diagnostic Log */

static VOID T8152AppendLog(_Inout_ APPLE_ISP_T8152_STATE *S,
                           _In_reads_bytes_(Len) const CHAR *Text,
                           _In_ ULONG Len)
{
    if (!Text || Len == 0u)
        return;
    for (ULONG i = 0; i < Len; ++i) {
        CHAR c = Text[i];
        if (c == '\0')
            continue;
        if (S->FwLogLen + 1u >= NTASI_ISP_T8152_FWLOG_MAX) {
            const ULONG keep = NTASI_ISP_T8152_FWLOG_MAX / 2u;
            RtlMoveMemory(S->FwLog, S->FwLog + (S->FwLogLen - keep), keep);
            S->FwLogLen = keep;
        }
        S->FwLog[S->FwLogLen++] = c;
    }
    S->FwLog[S->FwLogLen] = '\0';
}

static VOID T8152LogStr(_Inout_ APPLE_ISP_T8152_STATE *S, _In_z_ const CHAR *Str)
{
    ULONG len = 0;
    while (Str && Str[len])
        len++;
    T8152AppendLog(S, Str, len);
}

static VOID T8152LogHex(_Inout_ APPLE_ISP_T8152_STATE *S, _In_ ULONGLONG Val)
{
    static const CHAR hex[] = "0123456789abcdef";
    CHAR buf[20], rev[20];
    ULONG n = 0;
    do {
        buf[n++] = hex[Val & 0xFULL];
        Val >>= 4;
    } while (Val != 0ULL);
    for (ULONG i = 0; i < n; ++i)
        rev[i] = buf[n - 1u - i];
    T8152AppendLog(S, rev, n);
}

VOID AppleIspT8152LogTagHex(_Inout_ PNTASI_ISP_DEVICE Device,
                            _In_z_ const CHAR *Tag,
                            _In_ ULONGLONG Val)
{
    if (!Device)
        return;
    T8152LogStr(&Device->T8152, Tag);
    T8152LogHex(&Device->T8152, Val);
}

/* ----------------------------------------------------- Gen3 DART TLBI HVC */

static BOOLEAN T8152InvokeTlbiHvc(_In_ ULONGLONG Mode,
                                  _In_ ULONGLONG FirstIova,
                                  _In_ ULONGLONG LastIova,
                                  _Out_opt_ PULONGLONG OutX0,
                                  _Out_opt_ PULONGLONG OutX1)
{
    ULONGLONG r0 = 0ULL;
    ULONGLONG r1 = 0ULL;

    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

#if defined(_M_ARM64) && defined(__clang__)
    {
        register ULONGLONG x0 __asm__("x0") = NTASI_ISP_T8152_HVC_TLBI_CALL;
        register ULONGLONG x1 __asm__("x1") = Mode;
        register ULONGLONG x2 __asm__("x2") = FirstIova;
        register ULONGLONG x3 __asm__("x3") = LastIova;
        __asm__ __volatile__("hvc #0"
                             : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                             :
                             : "memory");
        r0 = x0;
        r1 = x1;
    }
#else
    UNREFERENCED_PARAMETER(Mode);
    UNREFERENCED_PARAMETER(FirstIova);
    UNREFERENCED_PARAMETER(LastIova);
#endif

    __dsb(_ARM64_BARRIER_SY);

    if (OutX0) *OutX0 = r0;
    if (OutX1) *OutX1 = r1;
    return (r0 == NTASI_ISP_T8152_HVC_TLBI_OK && r1 == 0ULL) ? TRUE : FALSE;
}

static BOOLEAN T8152DartTlbiWhole(_Inout_ APPLE_ISP_T8152_STATE *S)
{
    ULONGLONG r0 = 0ULL, r1 = 0ULL;
    BOOLEAN ok = T8152InvokeTlbiHvc(0ULL, 0ULL, 0ULL, &r0, &r1);
    if (!ok) {
        T8152LogStr(S, "TLBI0_FAIL x0=0x"); T8152LogHex(S, r0);
        T8152LogStr(S, " x1=0x"); T8152LogHex(S, r1);
        T8152LogStr(S, "\n");
        NTASI_ISP_ERR("T8152 Gen3 TLBI mode=0 failed (x0=0x%I64x x1=0x%I64x)", r0, r1);
    }
    return ok;
}

/*
 * Issue exact-range mode=1 HVC TLBI on every new mapping (SHAREDMALLOC,
 * IPC/Extra/Logbuf, Meta/CapMeta/Frame buffers) so in-flight STT state on
 * live camera streams is never flushed unnecessarily.
 */
static BOOLEAN T8152DartTlbiRange(_Inout_ APPLE_ISP_T8152_STATE *S,
                                  _In_ ULONGLONG Iova,
                                  _In_ ULONGLONG Size)
{
    if (Size == 0ULL)
        return TRUE;

    ULONGLONG dvaFirst = T8152AlignDown(T8152Dva36(Iova), NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG dvaLast  = T8152AlignDown(T8152Dva36(Iova + Size - 1ULL), NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG first = S->TlbiUsesVmBase ? (S->VmBase | dvaFirst) : dvaFirst;
    ULONGLONG last  = S->TlbiUsesVmBase ? (S->VmBase | dvaLast)  : dvaLast;
    ULONGLONG r0 = 0ULL, r1 = 0ULL;

    if (T8152InvokeTlbiHvc(1ULL, first, last, &r0, &r1))
        return TRUE;

    /* If EL2 expects full vm-base IOVAs (or vice versa), adapt once cleanly. */
    if (!S->TlbiUsesVmBase && S->VmBase != 0ULL) {
        if (T8152InvokeTlbiHvc(1ULL, S->VmBase | dvaFirst, S->VmBase | dvaLast, &r0, &r1)) {
            S->TlbiUsesVmBase = TRUE;
            return TRUE;
        }
    }

    T8152LogStr(S, "TLBI1_FAIL f=0x"); T8152LogHex(S, first);
    T8152LogStr(S, " l=0x"); T8152LogHex(S, last);
    T8152LogStr(S, " x0=0x"); T8152LogHex(S, r0);
    T8152LogStr(S, " x1=0x"); T8152LogHex(S, r1);
    T8152LogStr(S, "\n");
    NTASI_ISP_ERR("T8152 Gen3 TLBI mode=1 failed (f=0x%I64x l=0x%I64x x0=0x%I64x x1=0x%I64x); fallback mode=0",
                  first, last, r0, r1);
    return T8152DartTlbiWhole(S);
}

/* ----------------------------------------------------- Detection & Mapping */

BOOLEAN AppleIspT8152Detect(_In_opt_ PCM_RESOURCE_LIST Translated)
{
    if (Translated == NULL || Translated->Count == 0u)
        return FALSE;

    PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
    for (ULONG i = 0; i < partial->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
        if (d->Type == CmResourceTypeMemory || d->Type == CmResourceTypeMemoryLarge) {
            return ((ULONGLONG)d->u.Memory.Start.QuadPart == NTASI_ISP_T8152_ISP_PA)
                       ? TRUE
                       : FALSE;
        }
    }
    return FALSE;
}

NTSTATUS AppleIspT8152MapResources(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _In_opt_ PCM_RESOURCE_LIST Translated)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;

    if (Translated == NULL || Translated->Count == 0u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
    ULONG memIdx = 0u;

    for (ULONG i = 0; i < partial->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
        if (d->Type != CmResourceTypeMemory && d->Type != CmResourceTypeMemoryLarge)
            continue;
        if (memIdx >= NTASI_ISP_T8152_RES_COUNT)
            break;

        ULONGLONG start64 = 0ULL;
        ULONGLONG len64 = RtlCmDecodeMemIoResource(d, &start64);
        PHYSICAL_ADDRESS start;
        start.QuadPart = (LONGLONG)start64;
        if (len64 == 0ULL || len64 > 0x1000000ULL) {
            NTASI_ISP_ERR("T8152 _CRS[%lu] invalid length 0x%I64x", memIdx, len64);
            AppleIspT8152UnmapResources(Device);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }

        ULONG protect = (memIdx == NTASI_ISP_T8152_RES_HANDOFF)
                            ? PAGE_READONLY
                            : (PAGE_READWRITE | PAGE_NOCACHE);
        PUCHAR va = (PUCHAR)MmMapIoSpaceEx(start, (SIZE_T)len64, protect);
        if (va == NULL) {
            NTASI_ISP_ERR("T8152 _CRS[%lu] MmMapIoSpaceEx(0x%I64x, 0x%I64x) failed",
                          memIdx, (ULONGLONG)start.QuadPart, len64);
            AppleIspT8152UnmapResources(Device);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        s->Mapped[memIdx] = va;
        s->MappedLen[memIdx] = (SIZE_T)len64;
        memIdx++;
    }

    if (memIdx < NTASI_ISP_T8152_RES_COUNT) {
        NTASI_ISP_ERR("T8152 _CRS gave %lu memory resources, require %u",
                      memIdx, NTASI_ISP_T8152_RES_COUNT);
        AppleIspT8152UnmapResources(Device);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Enforce strict aperture size contracts for handshake (0x20) and CIL (4). */
    if (s->MappedLen[NTASI_ISP_T8152_RES_HS] != T8152_HS_SIZE ||
        s->MappedLen[NTASI_ISP_T8152_RES_CIL] != 4u ||
        s->MappedLen[NTASI_ISP_T8152_RES_HANDOFF] < sizeof(struct j804_isp_handoff)) {
        NTASI_ISP_ERR("T8152 _CRS size mismatch: hs=0x%Ix cil=0x%Ix handoff=0x%Ix",
                      s->MappedLen[NTASI_ISP_T8152_RES_HS],
                      s->MappedLen[NTASI_ISP_T8152_RES_CIL],
                      s->MappedLen[NTASI_ISP_T8152_RES_HANDOFF]);
        AppleIspT8152UnmapResources(Device);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    s->Isp        = s->Mapped[NTASI_ISP_T8152_RES_ISP];
    s->Asc        = s->Mapped[NTASI_ISP_T8152_RES_ASC];
    s->Vbar       = s->Mapped[NTASI_ISP_T8152_RES_VBAR];
    s->Hs         = s->Mapped[NTASI_ISP_T8152_RES_HS];
    s->Mbox       = s->Mapped[NTASI_ISP_T8152_RES_MBOX];
    s->Psd        = s->Mapped[NTASI_ISP_T8152_RES_PSD];
    s->Dart[0]    = s->Mapped[NTASI_ISP_T8152_RES_DART0];
    s->Dart[1]    = s->Mapped[NTASI_ISP_T8152_RES_DART1];
    s->Dart[2]    = s->Mapped[NTASI_ISP_T8152_RES_DART2];
    s->Dapf       = s->Mapped[NTASI_ISP_T8152_RES_DAPF];
    s->Wdt        = s->Mapped[NTASI_ISP_T8152_RES_WDT];
    s->Cil        = s->Mapped[NTASI_ISP_T8152_RES_CIL];
    s->PioRt      = s->Mapped[NTASI_ISP_T8152_RES_PIO_RT];
    s->PioBulk    = s->Mapped[NTASI_ISP_T8152_RES_PIO_BULK];
    s->DescFetch  = s->Mapped[NTASI_ISP_T8152_RES_DESC_FETCH];
    s->HandoffMap = (const struct j804_isp_handoff *)s->Mapped[NTASI_ISP_T8152_RES_HANDOFF];
    s->ResourcesMapped = TRUE;
    Device->ResourceCount = memIdx;

    return STATUS_SUCCESS;
}

VOID AppleIspT8152UnmapResources(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;

    if (s->Stuck) {
        NTASI_ISP_ERR("T8152: processor did not stop; retaining MMIO/memory until reboot");
        return;
    }

    for (ULONG i = 0; i < NTASI_ISP_T8152_RES_COUNT; ++i) {
        if (s->Mapped[i] != NULL) {
            MmUnmapIoSpace(s->Mapped[i], s->MappedLen[i]);
            s->Mapped[i] = NULL;
            s->MappedLen[i] = 0;
        }
    }

    s->Isp = NULL;
    s->Asc = NULL;
    s->Vbar = NULL;
    s->Hs = NULL;
    s->Mbox = NULL;
    s->Psd = NULL;
    s->Dart[0] = s->Dart[1] = s->Dart[2] = NULL;
    s->Dapf = NULL;
    s->Wdt = NULL;
    s->Cil = NULL;
    s->PioRt = NULL;
    s->PioBulk = NULL;
    s->DescFetch = NULL;
    s->HandoffMap = NULL;

    if (s->FwDataMap != NULL) {
        MmUnmapIoSpace(s->FwDataMap, s->FwDataMapSize);
        s->FwDataMap = NULL;
        s->FwDataMapSize = 0;
    }
    if (s->PristineData != NULL) {
        ExFreePoolWithTag(s->PristineData, NTASI_ISP_POOL_TAG);
        s->PristineData = NULL;
        s->PristineDataSize = 0;
    }
    s->ResourcesMapped = FALSE;
}

/* ----------------------------------------------------- WDT & CIL Helpers */

VOID AppleIspT8152WdtKick(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    if (s->Wdt == NULL)
        return;
    if (InterlockedCompareExchange(&s->CilAsserted, 0, 0) == 0)
        return;
    T8152Wr32(s->Wdt, T8152_WDT_CLEAR, 0u);
    T8152Wr32(s->Wdt, T8152_WDT_RELOAD, T8152_WDT_RELOAD_VAL);
    T8152Wr32(s->Wdt, T8152_WDT_KICK, 1u);
}

static NTSTATUS T8152CilAssert(_Inout_ APPLE_ISP_T8152_STATE *S)
{
    if (S->Cil == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (S->CilOwned) {
        NTASI_ISP_ERR("T8152 CIL still owned from previous attempt");
        return STATUS_DEVICE_BUSY;
    }

    S->CilSaved = T8152Rd32(S->Cil, 0u);
    S->CilStartAttempted = FALSE;
    S->CilStopAnswered = FALSE;
    S->CilReturnAnswered = FALSE;
    S->CilOwned = TRUE;
    S->CilTouched = TRUE;

    T8152Wr32(S->Cil, 0u, T8152_CIL_ON);
    KeStallExecutionProcessor(20u);
    ULONG val = T8152Rd32(S->Cil, 0u);
    if ((val & T8152_CIL_CHECK_MASK) != (T8152_CIL_ON & T8152_CIL_CHECK_MASK)) {
        NTASI_ISP_ERR("T8152 CIL assert readback 0x%08lx failed (want low nibble 3)", val);
        T8152Wr32(S->Cil, 0u, S->CilSaved);
        KeStallExecutionProcessor(20u);
        S->CilOwned = FALSE;
        return STATUS_IO_DEVICE_ERROR;
    }

    InterlockedExchange(&S->CilAsserted, 1);
    T8152LogStr(S, "CIL_ON saved=0x"); T8152LogHex(S, S->CilSaved);
    T8152LogStr(S, " rd=0x"); T8152LogHex(S, val);
    T8152LogStr(S, "\n");
    return STATUS_SUCCESS;
}

static VOID T8152CilDeassert(_Inout_ APPLE_ISP_T8152_STATE *S, _In_ BOOLEAN TerminalHalt)
{
    if (S->Cil == NULL)
        return;

    InterlockedExchange(&S->CilAsserted, 0);

    if (TerminalHalt) {
        if (!S->CilTouched)
            return;
        ULONG after = 0u;
        for (ULONG attempt = 0; attempt < 2u; ++attempt) {
            T8152Wr32(S->Cil, 0u, T8152_CIL_OFF_TERMINAL);
            KeStallExecutionProcessor(20u);
            after = T8152Rd32(S->Cil, 0u);
            if (after == T8152_CIL_OFF_TERMINAL) {
                S->CilOwned = FALSE;
                S->CilTouched = FALSE;
                S->CilStartAttempted = FALSE;
                S->CilStopAnswered = FALSE;
                S->CilReturnAnswered = FALSE;
                T8152LogStr(S, "CIL_TERM_OFF rd=0x"); T8152LogHex(S, after);
                T8152LogStr(S, "\n");
                return;
            }
        }
        NTASI_ISP_ERR("T8152 CIL terminal off readback 0x%08lx (want 0x%08x)",
                      after, T8152_CIL_OFF_TERMINAL);
        return;
    }

    if (!S->CilOwned)
        return;

    BOOLEAN stopped = (S->CilStartAttempted && S->CilStopAnswered && S->CilReturnAnswered)
                          ? TRUE
                          : FALSE;
    if (S->CilStartAttempted && !stopped) {
        /* Retain ownership until confirmed processor halt in teardown. */
        NTASI_ISP_ERR("T8152 CIL retained until halt (stop=%u ret=%u)",
                      S->CilStopAnswered, S->CilReturnAnswered);
        return;
    }

    ULONG target = stopped ? T8152_CIL_OFF_LOW : S->CilSaved;
    ULONG checkMask = 0xFFFFFFFFu;
    if (!stopped && (S->CilSaved & 0xEu) == 0u)
        checkMask &= ~1u;

    ULONG after = 0u;
    for (ULONG attempt = 0; attempt < 2u; ++attempt) {
        T8152Wr32(S->Cil, 0u, target);
        KeStallExecutionProcessor(20u);
        after = T8152Rd32(S->Cil, 0u);
        if ((after & checkMask) == (target & checkMask)) {
            S->CilOwned = FALSE;
            S->CilStartAttempted = FALSE;
            S->CilStopAnswered = FALSE;
            S->CilReturnAnswered = FALSE;
            T8152LogStr(S, "CIL_OFF rd=0x"); T8152LogHex(S, after);
            T8152LogStr(S, "\n");
            return;
        }
    }
    NTASI_ISP_ERR("T8152 CIL off write 0x%08lx readback 0x%08lx failed", target, after);
}

/* ----------------------------------------------------- PMGR2 PSD 34..37 */

static NTSTATUS T8152Psd34Set(_Inout_ APPLE_ISP_T8152_STATE *S, _In_ BOOLEAN On)
{
    PUCHAR base = S->Psd; /* svc 34 at +0x000 */
    if (!base)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    if (On) {
        ULONG st = T8152Rd32(base, T8152_PSD_STATE);
        if (st == 2u) {
            S->Psd34On = TRUE;
            return STATUS_SUCCESS;
        }
        T8152Wr32(base, T8152_PSD_REQ, 2u);
        BOOLEAN acked = FALSE;
        for (ULONG ms = 0; ms < 1000u; ++ms) {
            if ((T8152Rd32(base, T8152_PSD_ACK) & 1u) != 0u) {
                acked = TRUE;
                break;
            }
            if (ms < 5u)
                KeStallExecutionProcessor(200u);
            else
                AppleIspDelayMs(1);
        }
        st = T8152Rd32(base, T8152_PSD_STATE);
        if (!acked || st != 2u) {
            NTASI_ISP_ERR("T8152 PSD34 on failed (acked=%u state=%lu)", acked, st);
            return STATUS_DEVICE_POWER_FAILURE;
        }
        S->Psd34On = TRUE;
        return STATUS_SUCCESS;
    }

    if (!S->Psd34On)
        return STATUS_SUCCESS;

    T8152Wr32(base, T8152_PSD_REQ, T8152_PSD_OFF_REQ);
    BOOLEAN acked = FALSE;
    for (ULONG ms = 0; ms < 1000u; ++ms) {
        if ((T8152Rd32(base, T8152_PSD_ACK) & 1u) != 0u) {
            acked = TRUE;
            break;
        }
        if (ms < 5u)
            KeStallExecutionProcessor(200u);
        else
            AppleIspDelayMs(1);
    }
    ULONG st = T8152Rd32(base, T8152_PSD_STATE);
    if (!acked || st != T8152_PSD_OFF_REQ) {
        NTASI_ISP_ERR("T8152 PSD34 off failed (acked=%u state=%lu); restoring req=2",
                      acked, st);
        /* Avoid leaving a pending off request latched on PMGR PSD34. */
        T8152Wr32(base, T8152_PSD_REQ, 2u);
        for (ULONG ms = 0; ms < 200u; ++ms) {
            if ((T8152Rd32(base, T8152_PSD_ACK) & 1u) != 0u)
                break;
            AppleIspDelayMs(1);
        }
        return STATUS_DEVICE_POWER_FAILURE;
    }
    S->Psd34On = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS T8152PsdAuxSet(_Inout_ APPLE_ISP_T8152_STATE *S, _In_ BOOLEAN On)
{
    static const ULONG onOrder[3]  = { 35u, 36u, 37u };
    static const ULONG offOrder[3] = { 36u, 37u, 35u };

    if (!S->Psd)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    if (On) {
        if (S->PsdAuxOn)
            return STATUS_SUCCESS;
        for (ULONG i = 0; i < 3u; ++i) {
            ULONG svc = onOrder[i];
            PUCHAR base = S->Psd + (svc - 34u) * T8152_PSD_STRIDE;
            ULONG st = T8152Rd32(base, T8152_PSD_STATE);
            if (st == 0u)
                continue;
            T8152Wr32(base, T8152_PSD_REQ, 0u);
            BOOLEAN acked = FALSE;
            for (ULONG ms = 0; ms < 1000u; ++ms) {
                if ((T8152Rd32(base, T8152_PSD_ACK) & 1u) != 0u) {
                    acked = TRUE;
                    break;
                }
                if (ms < 5u)
                    KeStallExecutionProcessor(200u);
                else
                    AppleIspDelayMs(1);
            }
            st = T8152Rd32(base, T8152_PSD_STATE);
            if (!acked || st != 0u) {
                NTASI_ISP_ERR("T8152 PSD%lu on failed (acked=%u state=%lu)", svc, acked, st);
                /* Roll back already-started services in reverse order */
                while (i > 0u) {
                    --i;
                    PUCHAR rb = S->Psd + (onOrder[i] - 34u) * T8152_PSD_STRIDE;
                    T8152Wr32(rb, T8152_PSD_REQ, T8152_PSD_OFF_REQ);
                }
                return STATUS_DEVICE_POWER_FAILURE;
            }
        }
        S->PsdAuxOn = TRUE;
        return STATUS_SUCCESS;
    }

    if (!S->PsdAuxOn)
        return STATUS_SUCCESS;

    for (ULONG i = 0; i < 3u; ++i) {
        ULONG svc = offOrder[i];
        PUCHAR base = S->Psd + (svc - 34u) * T8152_PSD_STRIDE;
        T8152Wr32(base, T8152_PSD_REQ, T8152_PSD_OFF_REQ);
        ULONG st = 0u;
        for (ULONG ms = 0; ms < 100u; ++ms) {
            st = T8152Rd32(base, T8152_PSD_STATE);
            if (st == T8152_PSD_OFF_REQ)
                break;
            if (ms < 5u)
                KeStallExecutionProcessor(100u);
            else
                AppleIspDelayMs(1);
        }
        if (st != T8152_PSD_OFF_REQ) {
            NTASI_ISP_ERR("T8152 PSD%lu off state=%lu (want 6)", svc, st);
        }
    }
    S->PsdAuxOn = FALSE;
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Handoff & __DATA Snapshot */

static NTSTATUS T8152LoadHandoffAndSnapshot(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;

    if (s->HandoffValid && s->PristineData != NULL)
        return STATUS_SUCCESS;

    if (s->HandoffMap == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlCopyMemory(&s->Handoff, s->HandoffMap, sizeof(s->Handoff));

    if (s->Handoff.magic != J804_ISP_HANDOFF_MAGIC ||
        s->Handoff.version != J804_ISP_HANDOFF_VERSION) {
        NTASI_ISP_ERR("T8152 handoff invalid magic=0x%08x ver=%u",
                      s->Handoff.magic, s->Handoff.version);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (s->Handoff.text_phys == 0ULL || s->Handoff.text_size == 0ULL ||
        s->Handoff.data_phys == 0ULL || s->Handoff.data_size == 0ULL ||
        s->Handoff.dapf_count > J804_ISP_HANDOFF_MAX_DAPF) {
        NTASI_ISP_ERR("T8152 handoff invalid segments/dapf (text=%I64x+%I64x data=%I64x+%I64x dapf=%u)",
                      s->Handoff.text_phys, s->Handoff.text_size,
                      s->Handoff.data_phys, s->Handoff.data_size,
                      s->Handoff.dapf_count);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (s->Handoff.platform_id == 0u)
        s->Handoff.platform_id = NTASI_ISP_T8152_PLATFORM_ID;

    if (s->Handoff.dapf_count == 0u) {
        s->Handoff.dapf_count = RTL_NUMBER_OF(g_T8152DefaultDapf);
        RtlCopyMemory(s->Handoff.dapf, g_T8152DefaultDapf, sizeof(g_T8152DefaultDapf));
    }

    s->VmBase = s->Handoff.text_iova & ~NTASI_ISP_T8152_DVA_MASK;
    if (s->VmBase == 0ULL)
        s->VmBase = NTASI_ISP_T8152_VM_BASE_DEFAULT;

    ULONGLONG dataEndOff = T8152AlignUp(
        T8152Dva36(s->Handoff.data_iova) + s->Handoff.data_size,
        NTASI_ISP_DART_PAGE_SIZE);
    s->HeapTopOff = NTASI_ISP_T8152_HEAP_TOP_OFF;
    if (dataEndOff > s->HeapTopOff)
        s->HeapTopOff = T8152AlignUp(dataEndOff, 0x200000ULL);
    s->SharedLimit = s->VmBase + NTASI_ISP_T8152_SHARED_END;

    Device->Telemetry.FirmwareMappingChecked = 1u;
    Device->Telemetry.ExpectedIova0Physical = s->Handoff.text_phys;
    Device->Telemetry.InheritedIova0Physical = s->Handoff.text_phys;
    Device->Telemetry.FirmwareMappingIntact = 1u;

    /* Map and snapshot pristine __DATA before RUN so teardown can restore it. */
    if (s->FwDataMap == NULL) {
        PHYSICAL_ADDRESS dataPa;
        dataPa.QuadPart = (LONGLONG)s->Handoff.data_phys;
        s->FwDataMapSize = (SIZE_T)s->Handoff.data_size;
        s->FwDataMap = (PUCHAR)MmMapIoSpaceEx(dataPa, s->FwDataMapSize, PAGE_READWRITE);
        if (s->FwDataMap == NULL) {
            s->FwDataMap = (PUCHAR)MmMapIoSpaceEx(dataPa, s->FwDataMapSize,
                                                  PAGE_READWRITE | PAGE_NOCACHE);
        }
        if (s->FwDataMap == NULL) {
            NTASI_ISP_ERR("T8152 failed to map __DATA at 0x%I64x (+0x%Ix)",
                          s->Handoff.data_phys, s->FwDataMapSize);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    if (s->PristineData == NULL) {
        s->PristineDataSize = s->FwDataMapSize;
        s->PristineData = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  s->PristineDataSize,
                                                  NTASI_ISP_POOL_TAG);
        if (s->PristineData == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        RtlCopyMemory(s->PristineData, s->FwDataMap, s->PristineDataSize);
    }

    s->HandoffValid = TRUE;
    T8152LogStr(s, "HO plat=0x"); T8152LogHex(s, s->Handoff.platform_id);
    T8152LogStr(s, " fl=0x"); T8152LogHex(s, s->Handoff.flags);
    T8152LogStr(s, " txt=0x"); T8152LogHex(s, s->Handoff.text_phys);
    T8152LogStr(s, " dat=0x"); T8152LogHex(s, s->Handoff.data_phys);
    T8152LogStr(s, " dapf=0x"); T8152LogHex(s, s->Handoff.dapf_count);
    T8152LogStr(s, "\n");
    return STATUS_SUCCESS;
}

static VOID T8152RestoreDataSegment(_Inout_ APPLE_ISP_T8152_STATE *S)
{
    if (!S->FwDataMap || !S->PristineData || S->PristineDataSize == 0u)
        return;

    const SIZE_T pg = NTASI_ISP_DART_PAGE_SIZE;
    ULONG changed = 0u;
    for (SIZE_T off = 0; off < S->PristineDataSize; off += pg) {
        SIZE_T len = S->PristineDataSize - off;
        if (len > pg)
            len = pg;
        if (RtlCompareMemory(S->FwDataMap + off, S->PristineData + off, len) != len) {
            RtlCopyMemory(S->FwDataMap + off, S->PristineData + off, len);
            changed++;
        }
    }
    if (S->MainTailVirt && S->MainTailSize > 0ULL)
        RtlZeroMemory(S->MainTailVirt, (SIZE_T)S->MainTailSize);
    __dsb(_ARM64_BARRIER_SY);

    T8152LogStr(S, "DATA_RESTORE pg=0x"); T8152LogHex(S, changed);
    T8152LogStr(S, "\n");
}

/* ----------------------------------------------------- Gen3 DART & DAPF */

static NTSTATUS T8152DartAllocTable(_Out_ PVOID *OutAlloc,
                                    _Out_ volatile ULONGLONG **OutTable,
                                    _Out_ PULONGLONG OutPhys)
{
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    boundary.QuadPart = NTASI_ISP_DART_PAGE_SIZE;

    PVOID mem = MmAllocateContiguousMemorySpecifyCache(
        NTASI_ISP_DART_PAGE_SIZE, low, high, boundary, MmNonCached);
    if (!mem)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(mem, NTASI_ISP_DART_PAGE_SIZE);
    PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(mem);
    *OutAlloc = mem;
    *OutTable = (volatile ULONGLONG *)mem;
    *OutPhys = (ULONGLONG)pa.QuadPart;
    return STATUS_SUCCESS;
}

static NTSTATUS T8152DartGetL2(_Inout_ APPLE_ISP_T8152_STATE *S,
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
    if (S->L2Count >= NTASI_ISP_T8152_L2_MAX)
        return STATUS_INSUFFICIENT_RESOURCES;

    PVOID alloc = NULL;
    volatile ULONGLONG *tbl = NULL;
    ULONGLONG phys = 0ULL;
    NTSTATUS st = T8152DartAllocTable(&alloc, &tbl, &phys);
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
    __dsb(_ARM64_BARRIER_SY);
    *OutL2 = tbl;
    return STATUS_SUCCESS;
}

static NTSTATUS T8152DartMapRange(_Inout_ APPLE_ISP_T8152_STATE *S,
                                  _In_ ULONGLONG Iova,
                                  _In_ ULONGLONG Phys,
                                  _In_ ULONGLONG Size,
                                  _In_ BOOLEAN SyncTlbi)
{
    ULONGLONG dva = T8152Dva36(Iova);
    if (Size == 0ULL ||
        (dva & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Phys & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Size & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_INVALID_PARAMETER;

    ULONGLONG pages = Size >> 14;
    for (ULONGLONG i = 0; i < pages; ++i) {
        ULONGLONG curDva  = dva + (i << 14);
        ULONGLONG curPhys = Phys + (i << 14);
        ULONG l1Idx = (ULONG)((curDva >> 25) & 0x7FFu);
        ULONG l2Idx = (ULONG)((curDva >> 14) & 0x7FFu);
        volatile ULONGLONG *l2 = NULL;

        NTSTATUS st = T8152DartGetL2(S, l1Idx, TRUE, &l2);
        if (!NT_SUCCESS(st))
            return st;

        uint64_t pte = 0;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, curPhys, 0ULL, &pte) !=
            NTASI_DART_OK)
            return STATUS_INVALID_ADDRESS;
        l2[l2Idx] = pte;
    }

    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    if (SyncTlbi && S->DartActive)
        (VOID)T8152DartTlbiRange(S, Iova, Size);
    return STATUS_SUCCESS;
}

static VOID T8152DartUnmapRange(_Inout_ APPLE_ISP_T8152_STATE *S,
                                _In_ ULONGLONG Iova,
                                _In_ ULONGLONG Size)
{
    if (!S->L1 || Size == 0ULL)
        return;

    ULONGLONG dva = T8152Dva36(Iova);
    ULONGLONG pages = Size >> 14;
    for (ULONGLONG i = 0; i < pages; ++i) {
        ULONGLONG curDva = dva + (i << 14);
        ULONG l1Idx = (ULONG)((curDva >> 25) & 0x7FFu);
        ULONG l2Idx = (ULONG)((curDva >> 14) & 0x7FFu);
        volatile ULONGLONG *l2 = NULL;
        if (NT_SUCCESS(T8152DartGetL2(S, l1Idx, FALSE, &l2)))
            l2[l2Idx] = 0ULL;
    }

    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    if (S->DartActive)
        (VOID)T8152DartTlbiWhole(S);
}

static BOOLEAN T8152DapfSliceOk(_In_ const APPLE_ISP_T8152_STATE *S, _In_ ULONG N)
{
    const struct j804_isp_dapf_win *w = &S->Handoff.dapf[N];
    ULONG off = N * T8152_DAPF_STRIDE;
    ULONG wantR20 = w->r20 ? w->r20 : T8152_DAPF_CTRL2_DEFAULT;

    ULONG c0 = T8152Rd32(S->Dapf, off + T8152_DAPF_CTRL0);
    ULONG c1 = T8152Rd32(S->Dapf, off + T8152_DAPF_CTRL1);
    ULONGLONG st = T8152Rd64(S->Dapf, off + T8152_DAPF_START);
    ULONGLONG en = T8152Rd64(S->Dapf, off + T8152_DAPF_END);
    ULONG c2 = T8152Rd32(S->Dapf, off + T8152_DAPF_CTRL2);

    if (c1 == T8152_DAPF_CTRL1_VAL &&
        st == w->start &&
        (en | 3ULL) == (w->end | 3ULL) &&
        (c0 & 0xFFu) == T8152_DAPF_CTRL0_VAL &&
        c2 == wantR20)
        return TRUE;

    NTASI_ISP_ERR("T8152 DAPF[%lu] mismatch: c0=0x%lx c1=0x%lx st=0x%I64x en=0x%I64x c2=0x%lx",
                  N, c0, c1, st, en, c2);
    return FALSE;
}

static BOOLEAN T8152DapfCheck(_In_ const APPLE_ISP_T8152_STATE *S)
{
    if (!S->Dapf)
        return FALSE;
    for (ULONG n = 0; n < S->Handoff.dapf_count; ++n) {
        if (!T8152DapfSliceOk(S, n))
            return FALSE;
    }
    return TRUE;
}

static VOID T8152DapfDisable(_Inout_ APPLE_ISP_T8152_STATE *S)
{
    if (!S->Dapf || !S->DapfWritten)
        return;
    for (ULONG n = 0; n < S->Handoff.dapf_count; ++n)
        T8152Wr32(S->Dapf, n * T8152_DAPF_STRIDE + T8152_DAPF_CTRL0, 0u);
    __dsb(_ARM64_BARRIER_SY);
    for (ULONG n = 0; n < S->Handoff.dapf_count; ++n) {
        ULONG c0 = T8152Rd32(S->Dapf, n * T8152_DAPF_STRIDE + T8152_DAPF_CTRL0);
        if ((c0 & T8152_DAPF_ENABLE_BIT) != 0u)
            NTASI_ISP_ERR("T8152 DAPF[%lu] still enabled (0x%08lx)", n, c0);
    }
    S->DapfWritten = FALSE;
}

static NTSTATUS T8152DapfProgram(_Inout_ APPLE_ISP_T8152_STATE *S, _In_ BOOLEAN Again)
{
    if (!S->Dapf || S->Handoff.dapf_count == 0u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    S->DapfWritten = TRUE;
    for (ULONG n = 0; n < S->Handoff.dapf_count; ++n) {
        const struct j804_isp_dapf_win *w = &S->Handoff.dapf[n];
        ULONG off = n * T8152_DAPF_STRIDE;
        ULONG r20 = w->r20 ? w->r20 : T8152_DAPF_CTRL2_DEFAULT;

        /* Exact programming order: CTRL1, START, END, CTRL0 (enable), CTRL2 */
        T8152Wr32(S->Dapf, off + T8152_DAPF_CTRL1, T8152_DAPF_CTRL1_VAL);
        T8152Wr64(S->Dapf, off + T8152_DAPF_START, w->start);
        T8152Wr64(S->Dapf, off + T8152_DAPF_END,   w->end);
        T8152Wr32(S->Dapf, off + T8152_DAPF_CTRL0, T8152_DAPF_CTRL0_VAL);
        T8152Wr32(S->Dapf, off + T8152_DAPF_CTRL2, r20);
    }
    __dsb(_ARM64_BARRIER_SY);

    if (!T8152DapfCheck(S)) {
        if (!Again)
            T8152DapfDisable(S);
        return STATUS_IO_DEVICE_ERROR;
    }
    return STATUS_SUCCESS;
}

static VOID T8152DartCaptureErrors(_In_ const APPLE_ISP_T8152_STATE *S)
{
    if (!S->DartActive)
        return;
    for (ULONG d = 0; d < 3u; ++d) {
        if (!S->Dart[d])
            continue;
        /* Read SID 0 only; never read Exclave SIDs 4/5/9. */
        ULONG err = T8152Rd32(S->Dart[d], T8152_DART_ERR_SID_BASE);
        if (err != 0u) {
            ULONG lo = T8152Rd32(S->Dart[d], T8152_DART_ERR_SID_BASE + 8u);
            ULONG hi = T8152Rd32(S->Dart[d], T8152_DART_ERR_SID_BASE + 12u);
            NTASI_ISP_ERR("T8152 DART%lu FAULT sid0 status=0x%08lx addr=0x%08lx%08lx",
                          d, err, hi, lo);
        }
    }
}

static NTSTATUS T8152DartInitAndMap(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    NTSTATUS st;

    /* 1. Verify none of the three camera DARTs are locked, save owned TCRs. */
    for (ULONG d = 0; d < 3u; ++d) {
        if ((T8152Rd32(s->Dart[d], T8152_DART_LOCK) & T8152_DART_LOCK_BIT) != 0u) {
            NTASI_ISP_ERR("T8152 DART%lu is locked", d);
            return STATUS_ACCESS_DENIED;
        }
        if (!s->OwnedTcrSaved) {
            for (ULONG i = 0; i < RTL_NUMBER_OF(g_T8152OwnedSids); ++i) {
                ULONG sid = g_T8152OwnedSids[i];
                s->OwnedTcrFound[d][sid] = T8152Rd32(s->Dart[d], T8152_DART_TCR_BASE + sid * 4u);
            }
        }
    }
    s->OwnedTcrSaved = TRUE;

    /* 2. Allocate L1 root table (2-level walk under TCR=1, 36-bit IAS). */
    if (!s->L1) {
        st = T8152DartAllocTable(&s->L1Alloc, &s->L1, &s->L1Phys);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Restore pristine __DATA before mapping & booting. */
    if (s->StartCount > 0u)
        T8152RestoreDataSegment(s);

    /* 3. Map __TEXT, __DATA, heap tail [data_top, heap_top), and 9 DAPF windows. */
    st = T8152DartMapRange(s, s->Handoff.text_iova, s->Handoff.text_phys,
                           T8152AlignUp(s->Handoff.text_size, NTASI_ISP_DART_PAGE_SIZE),
                           FALSE);
    if (!NT_SUCCESS(st))
        return st;

    st = T8152DartMapRange(s, s->Handoff.data_iova, s->Handoff.data_phys,
                           T8152AlignUp(s->Handoff.data_size, NTASI_ISP_DART_PAGE_SIZE),
                           FALSE);
    if (!NT_SUCCESS(st))
        return st;

    ULONGLONG dataTopIova = T8152AlignUp(s->Handoff.data_iova + s->Handoff.data_size,
                                         NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG heapTopIova = s->VmBase | s->HeapTopOff;
    if (dataTopIova < heapTopIova) {
        ULONGLONG tailSize = heapTopIova - dataTopIova;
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
            ULONGLONG alignedPa = T8152AlignUp((ULONGLONG)rawPa.QuadPart, NTASI_ISP_DART_PAGE_SIZE);
            SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)rawPa.QuadPart);
            s->MainTailAlloc = raw;
            s->MainTailVirt = (PUCHAR)raw + delta;
            s->MainTailPhys.QuadPart = (LONGLONG)alignedPa;
            s->MainTailIova = dataTopIova;
            s->MainTailSize = tailSize;
        }
        RtlZeroMemory(s->MainTailVirt, (SIZE_T)s->MainTailSize);
        __dsb(_ARM64_BARRIER_SY);
        st = T8152DartMapRange(s, s->MainTailIova, (ULONGLONG)s->MainTailPhys.QuadPart,
                               s->MainTailSize, FALSE);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Map all 9 DAPF register windows 1:1 cacheable at 0x100_0000_0000 | page. */
    for (ULONG i = 0; i < s->Handoff.dapf_count; ++i) {
        const struct j804_isp_dapf_win *w = &s->Handoff.dapf[i];
        ULONGLONG page = T8152AlignDown(w->start, NTASI_ISP_DART_PAGE_SIZE);
        ULONGLONG size = T8152AlignUp(w->end + 1ULL, NTASI_ISP_DART_PAGE_SIZE) - page;
        st = T8152DartMapRange(s, s->VmBase | page, page, size, FALSE);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* 4. Attach SID 0 (TTBR + TCR=1), mode=0 HVC TLBI, remap {1,6,7,8,10,11}->0, enable 0x0DC3. */
    uint32_t ttbrVal = 0u;
    if (!ntasi_isp_dart_ttbr_encode(s->L1Phys, &ttbrVal))
        return STATUS_INVALID_ADDRESS;

    for (ULONG d = 0; d < 3u; ++d) {
        T8152Wr32(s->Dart[d], T8152_DART_TTBR_BASE + 0u, ttbrVal);
        T8152Wr32(s->Dart[d], T8152_DART_TCR_BASE  + 0u, T8152_DART_TCR_TRANSLATE);
    }

    if (!T8152DartTlbiWhole(s))
        return STATUS_IO_DEVICE_ERROR;

    for (ULONG d = 0; d < 3u; ++d) {
        for (ULONG r = 0; r < RTL_NUMBER_OF(g_T8152RemapSids); ++r) {
            ULONG sid = g_T8152RemapSids[r];
            T8152Wr32(s->Dart[d], T8152_DART_TCR_BASE + sid * 4u, T8152_DART_TCR_REMAP_EN);
            ULONG got = T8152Rd32(s->Dart[d], T8152_DART_TCR_BASE + sid * 4u);
            if (got != T8152_DART_TCR_REMAP_EN) {
                NTASI_ISP_ERR("T8152 DART%lu remap sid %lu readback 0x%08lx", d, sid, got);
                return STATUS_IO_DEVICE_ERROR;
            }
        }
        /* Write-one-to-set ONLY owned streams (0x0DC3); Exclave SIDs untouched. */
        T8152Wr32(s->Dart[d], T8152_DART_ENABLE_STREAMS, T8152_DART_OWNED_MASK);
        ULONG en = T8152Rd32(s->Dart[d], T8152_DART_ENABLE_STREAMS);
        if ((en & T8152_DART_OWNED_MASK) != T8152_DART_OWNED_MASK) {
            NTASI_ISP_ERR("T8152 DART%lu enable readback 0x%08lx", d, en);
            return STATUS_IO_DEVICE_ERROR;
        }
    }

    s->DartActive = TRUE;
    AppleIspAdvancePhase(Device, NtasiIspPhaseDartAdopted);
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareMappingVerified);
    return STATUS_SUCCESS;
}

static VOID T8152DartDeactivateAndFree(_Inout_ APPLE_ISP_T8152_STATE *S)
{
    if (S->DartActive && S->Psd34On) {
        for (ULONG d = 0; d < 3u; ++d) {
            PUCHAR dart = S->Dart[d];
            if (!dart)
                continue;
            /* Write-one-to-clear ONLY owned streams (0x0DC3). */
            T8152Wr32(dart, T8152_DART_DISABLE_STREAMS, T8152_DART_OWNED_MASK);
            for (ULONG r = 0; r < RTL_NUMBER_OF(g_T8152RemapSids); ++r) {
                ULONG sid = g_T8152RemapSids[r];
                ULONG saved = S->OwnedTcrSaved ? S->OwnedTcrFound[d][sid] : 0u;
                T8152Wr32(dart, T8152_DART_TCR_BASE + sid * 4u, saved);
            }
            T8152Wr32(dart, T8152_DART_TTBR_BASE + 0u, 0u);
            T8152Wr32(dart, T8152_DART_TCR_BASE  + 0u,
                      S->OwnedTcrSaved ? S->OwnedTcrFound[d][0] : 0u);
        }
        (VOID)T8152DartTlbiWhole(S);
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
        S->L1Phys = 0ULL;
    }

    if (S->MainTailAlloc) {
        MmFreeContiguousMemorySpecifyCache(
            S->MainTailAlloc, (SIZE_T)S->MainTailSize + NTASI_ISP_DART_PAGE_SIZE, MmCached);
        S->MainTailAlloc = NULL;
        S->MainTailVirt = NULL;
        S->MainTailSize = 0ULL;
    }
}

/* ----------------------------------------------------- Surface Allocators */

static VOID T8152FreeChunkList(_Inout_ APPLE_ISP_T8152_CHUNK_LIST *List)
{
    if (List->Alloc) {
        for (ULONG i = 0; i < List->Count; ++i) {
            if (List->Alloc[i]) {
                MmFreeContiguousMemorySpecifyCache(List->Alloc[i],
                                                   List->AllocSize[i],
                                                   MmCached);
            }
        }
        ExFreePoolWithTag(List->Alloc, NTASI_ISP_POOL_TAG);
    }
    if (List->AllocSize)
        ExFreePoolWithTag(List->AllocSize, NTASI_ISP_POOL_TAG);
    RtlZeroMemory(List, sizeof(*List));
}

static NTSTATUS T8152SurfaceCreate(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _In_ ULONGLONG Size,
                                   _Out_ PNTASI_ISP_SURFACE Surface)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    PHYSICAL_ADDRESS low, high, bound;
    ULONGLONG alignedSize = T8152AlignUp(Size, NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG off = 0ULL;
    NTSTATUS st;

    RtlZeroMemory(Surface, sizeof(*Surface));
    if (alignedSize == 0ULL)
        return STATUS_INVALID_PARAMETER;

    if (ntasi_isp_iova_alloc(&Device->Iova, alignedSize, &off) != NTASI_ISP_IOVA_OK)
        return STATUS_INSUFFICIENT_RESOURCES;

    ULONGLONG iova = s->VmBase | off;

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    bound.QuadPart = 0;

    SIZE_T allocSz = (SIZE_T)alignedSize + NTASI_ISP_DART_PAGE_SIZE;
    PVOID raw = MmAllocateContiguousMemorySpecifyCache(allocSz, low, high, bound, MmCached);
    if (!raw) {
        (VOID)ntasi_isp_iova_free(&Device->Iova, off);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
    ULONGLONG alignedPa = T8152AlignUp((ULONGLONG)rawPa.QuadPart, NTASI_ISP_DART_PAGE_SIZE);
    SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)rawPa.QuadPart);
    PVOID virt = (PUCHAR)raw + delta;
    RtlZeroMemory(virt, (SIZE_T)alignedSize);
    __dsb(_ARM64_BARRIER_SY);

    /* Exact-range mode=1 HVC TLBI on every new mapping! */
    st = T8152DartMapRange(s, iova, alignedPa, alignedSize, TRUE);
    if (!NT_SUCCESS(st)) {
        MmFreeContiguousMemorySpecifyCache(raw, allocSz, MmCached);
        (VOID)ntasi_isp_iova_free(&Device->Iova, off);
        return st;
    }

    Surface->Allocation = raw;
    Surface->AllocationSize = allocSz;
    Surface->Virtual = virt;
    Surface->Physical.QuadPart = (LONGLONG)alignedPa;
    Surface->Iova = iova;
    Surface->Size = alignedSize;
    Surface->Mapped = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS T8152SurfaceCreateChunked(_Inout_ PNTASI_ISP_DEVICE Device,
                                          _In_ ULONGLONG Size,
                                          _Out_ PNTASI_ISP_SURFACE Surface,
                                          _Inout_ APPLE_ISP_T8152_CHUNK_LIST *Chunks)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    PHYSICAL_ADDRESS low, high, bound;
    ULONGLONG alignedSize = T8152AlignUp(Size, NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG off = 0ULL;

    RtlZeroMemory(Surface, sizeof(*Surface));
    RtlZeroMemory(Chunks, sizeof(*Chunks));
    if (alignedSize == 0ULL)
        return STATUS_INVALID_PARAMETER;

    if (ntasi_isp_iova_alloc(&Device->Iova, alignedSize, &off) != NTASI_ISP_IOVA_OK)
        return STATUS_INSUFFICIENT_RESOURCES;

    ULONGLONG iova = s->VmBase | off;
    const ULONGLONG maxChunk = 4ULL * 1024ULL * 1024ULL;
    ULONG maxChunks = (ULONG)((alignedSize + NTASI_ISP_DART_PAGE_SIZE - 1ULL) /
                              NTASI_ISP_DART_PAGE_SIZE);
    if (maxChunks > NTASI_ISP_T8152_MAX_CHUNKS)
        maxChunks = NTASI_ISP_T8152_MAX_CHUNKS;

    Chunks->Alloc = (PVOID *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             maxChunks * sizeof(PVOID),
                                             NTASI_ISP_POOL_TAG);
    Chunks->AllocSize = (SIZE_T *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  maxChunks * sizeof(SIZE_T),
                                                  NTASI_ISP_POOL_TAG);
    if (!Chunks->Alloc || !Chunks->AllocSize) {
        T8152FreeChunkList(Chunks);
        (VOID)ntasi_isp_iova_free(&Device->Iova, off);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    bound.QuadPart = 0;

    ULONGLONG mapped = 0ULL;
    NTSTATUS st = STATUS_SUCCESS;
    while (mapped < alignedSize) {
        if (Chunks->Count >= maxChunks) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        ULONGLONG rem = alignedSize - mapped;
        ULONGLONG want = (rem > maxChunk) ? maxChunk : rem;
        PVOID raw = NULL;
        SIZE_T allocSz = 0;

        while (want >= NTASI_ISP_DART_PAGE_SIZE) {
            allocSz = (SIZE_T)want + NTASI_ISP_DART_PAGE_SIZE;
            raw = MmAllocateContiguousMemorySpecifyCache(allocSz, low, high, bound, MmCached);
            if (raw)
                break;
            want >>= 1;
            want &= ~(ULONGLONG)(NTASI_ISP_DART_PAGE_SIZE - 1ULL);
        }
        if (!raw) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }

        PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
        ULONGLONG alignedPa = T8152AlignUp((ULONGLONG)rawPa.QuadPart, NTASI_ISP_DART_PAGE_SIZE);
        SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)rawPa.QuadPart);
        RtlZeroMemory((PUCHAR)raw + delta, (SIZE_T)want);

        st = T8152DartMapRange(s, iova + mapped, alignedPa, want, FALSE);
        if (!NT_SUCCESS(st)) {
            MmFreeContiguousMemorySpecifyCache(raw, allocSz, MmCached);
            break;
        }

        Chunks->Alloc[Chunks->Count] = raw;
        Chunks->AllocSize[Chunks->Count] = allocSz;
        Chunks->Count++;
        mapped += want;
    }

    __dsb(_ARM64_BARRIER_SY);
    if (!NT_SUCCESS(st)) {
        if (mapped > 0ULL)
            T8152DartUnmapRange(s, iova, mapped);
        T8152FreeChunkList(Chunks);
        (VOID)ntasi_isp_iova_free(&Device->Iova, off);
        return st;
    }

    /* One exact-range mode=1 HVC TLBI over the whole chunked surface! */
    if (s->DartActive)
        (VOID)T8152DartTlbiRange(s, iova, alignedSize);

    Surface->Iova = iova;
    Surface->Size = alignedSize;
    Surface->Mapped = TRUE;
    return STATUS_SUCCESS;
}

static VOID T8152SurfaceDestroy(_Inout_ PNTASI_ISP_DEVICE Device,
                                _Inout_ PNTASI_ISP_SURFACE Surface)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    if (Surface->Mapped) {
        T8152DartUnmapRange(s, Surface->Iova, Surface->Size);
        (VOID)ntasi_isp_iova_free(&Device->Iova, T8152Dva36(Surface->Iova));
    }
    if (Surface->Allocation) {
        MmFreeContiguousMemorySpecifyCache(Surface->Allocation,
                                           Surface->AllocationSize,
                                           MmCached);
    }
    RtlZeroMemory(Surface, sizeof(*Surface));
}

static NTSTATUS T8152AuxSurfaceCreate(_Inout_ PNTASI_ISP_DEVICE Device,
                                      _In_ ULONGLONG Size,
                                      _Out_ APPLE_ISP_T8152_SURFACE *Out)
{
    NTASI_ISP_SURFACE tmp;
    NTSTATUS st = T8152SurfaceCreate(Device, Size, &tmp);
    if (!NT_SUCCESS(st)) {
        RtlZeroMemory(Out, sizeof(*Out));
        return st;
    }
    Out->Virtual = tmp.Virtual;
    Out->Allocation = tmp.Allocation;
    Out->AllocationSize = tmp.AllocationSize;
    Out->Physical = tmp.Physical;
    Out->Iova = tmp.Iova;
    Out->Size = tmp.Size;
    Out->Mapped = tmp.Mapped;
    return STATUS_SUCCESS;
}

static VOID T8152AuxSurfaceDestroy(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _Inout_ APPLE_ISP_T8152_SURFACE *Surf)
{
    NTASI_ISP_SURFACE tmp;
    tmp.Virtual = Surf->Virtual;
    tmp.Allocation = Surf->Allocation;
    tmp.AllocationSize = Surf->AllocationSize;
    tmp.Physical = Surf->Physical;
    tmp.Iova = Surf->Iova;
    tmp.Size = Surf->Size;
    tmp.Mapped = Surf->Mapped;
    T8152SurfaceDestroy(Device, &tmp);
    RtlZeroMemory(Surf, sizeof(*Surf));
}

/* ----------------------------------------------------- Post-Office Mailbox #14 */

static NTSTATUS T8152MboxSend(_In_ APPLE_ISP_T8152_STATE *S,
                              _In_ UCHAR Endpoint,
                              _In_ ULONGLONG Payload)
{
    if (!S->Mbox)
        return STATUS_DEVICE_NOT_READY;

    for (ULONG tries = 0; tries < 10000u; ++tries) {
        ULONG ctrl = T8152Rd32(S->Mbox, T8152_MBOX_CTRL);
        if (((ctrl >> T8152_MBOX_TX_FREE_SHIFT) & T8152_MBOX_TX_FREE_MASK) != 0u) {
            /* Split 64-bit low-then-high write */
            T8152Wr64(S->Mbox, T8152_MBOX_SEND0, Payload);
            __dsb(_ARM64_BARRIER_SY);
            T8152Wr64(S->Mbox, T8152_MBOX_SEND1, (ULONGLONG)Endpoint);
            __dsb(_ARM64_BARRIER_SY);
            return STATUS_SUCCESS;
        }
        if (tries < 50u)
            KeStallExecutionProcessor(20u);
        else
            AppleIspDelayMs(1);
    }

    NTASI_ISP_ERR("T8152 mbox TX full sending ep=0x%02x msg=0x%I64x", Endpoint, Payload);
    return STATUS_IO_TIMEOUT;
}

static BOOLEAN T8152MboxRecv(_In_ APPLE_ISP_T8152_STATE *S,
                             _Out_ PUCHAR Endpoint,
                             _Out_ PULONGLONG Payload)
{
    *Endpoint = 0u;
    *Payload = 0ULL;
    if (!S->Mbox)
        return FALSE;

    ULONG ctrl = T8152Rd32(S->Mbox, T8152_MBOX_CTRL);
    if ((ctrl & T8152_MBOX_RX_CNT_MASK) == 0u)
        return FALSE;

    /* Split 64-bit low-then-high read */
    ULONGLONG msg0 = T8152Rd64(S->Mbox, T8152_MBOX_RECV0);
    __dsb(_ARM64_BARRIER_SY);
    ULONGLONG msg1 = T8152Rd64(S->Mbox, T8152_MBOX_RECV1);
    __dsb(_ARM64_BARRIER_SY);

    *Payload = msg0;
    *Endpoint = (UCHAR)(msg1 & 0xFFu);
    return TRUE;
}

static BOOLEAN T8152RtkHasEp(_In_ const APPLE_ISP_T8152_STATE *S, _In_ UCHAR Ep)
{
    return (S->RtkEpBitmap[Ep / 32u] & (1u << (Ep % 32u))) != 0u ? TRUE : FALSE;
}

static NTSTATUS T8152RtkStartEp(_In_ APPLE_ISP_T8152_STATE *S, _In_ UCHAR Ep)
{
    ULONGLONG msg = T8152RtkMgmtMsg(T8152_RTK_MGMT_START_EP) |
                    ((ULONGLONG)Ep << 32) |
                    T8152_RTK_START_EP_FLAG;
    return T8152MboxSend(S, T8152_RTK_EP_MGMT, msg);
}

static NTSTATUS T8152RtkHandleSystemMsg(_Inout_ PNTASI_ISP_DEVICE Device,
                                        _In_ UCHAR Ep,
                                        _In_ ULONGLONG Msg)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    UCHAR type = T8152RtkMgmtType(Msg);

    if (Ep == T8152_RTK_EP_MGMT) {
        if (type == T8152_RTK_MGMT_IOP_PWR_ACK) {
            s->IopPwrState = (ULONG)(Msg & 0xFFFFu);
        } else if (type == T8152_RTK_MGMT_AP_PWR) {
            s->ApPwrState = (ULONG)(Msg & 0xFFFFu);
        }
        return STATUS_SUCCESS;
    }

    if (Ep == T8152_RTK_EP_CRASHLOG) {
        if (type == T8152_RTK_BUF_REQ) {
            ULONGLONG pages = (Msg >> 44) & 0xFFu;
            ULONGLONG size = pages << 12;
            ULONGLONG reqIova = Msg & ((1ULL << 44) - 1ULL);

            if (!s->CrashlogSet && reqIova != 0ULL && size != 0ULL) {
                if (reqIova < s->Handoff.data_iova ||
                    size > s->Handoff.data_size ||
                    (reqIova - s->Handoff.data_iova) > (s->Handoff.data_size - size)) {
                    NTASI_ISP_ERR("T8152 crashlog 0x%I64x+0x%I64x outside __DATA", reqIova, size);
                    return STATUS_INVALID_ADDRESS;
                }
                ULONGLONG off = reqIova - s->Handoff.data_iova;
                ULONGLONG physReply = s->Handoff.data_phys + off;
                ULONGLONG reply = T8152RtkMgmtMsg(T8152_RTK_BUF_REQ) |
                                  (pages << 44) |
                                  (physReply & ((1ULL << 44) - 1ULL));
                s->CrashlogSet = TRUE;
                T8152LogStr(s, "RTK_CL pa=0x"); T8152LogHex(s, physReply);
                T8152LogStr(s, "\n");
                return T8152MboxSend(s, T8152_RTK_EP_CRASHLOG, reply);
            }

            /* Second crashlog message means firmware crashed. */
            s->Crashed = TRUE;
            T8152LogStr(s, "RTK_CRASH msg=0x"); T8152LogHex(s, Msg);
            T8152LogStr(s, "\n");
            NTASI_ISP_ERR("T8152 ISP firmware CRASHED (crashlog msg=0x%I64x)", Msg);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        return STATUS_SUCCESS;
    }

    if (Ep == T8152_RTK_EP_SYSLOG) {
        if (type == T8152_RTK_BUF_REQ) {
            ULONGLONG pages = (Msg >> 44) & 0xFFu;
            ULONGLONG size = pages << 12;
            ULONGLONG reqIova = Msg & ((1ULL << 44) - 1ULL);
            if (reqIova == 0ULL && size > 0ULL && size <= 0x100000ULL) {
                if (!s->SyslogSurface.Mapped) {
                    NTSTATUS st = T8152AuxSurfaceCreate(Device, size, &s->SyslogSurface);
                    if (!NT_SUCCESS(st))
                        return st;
                }
                ULONGLONG reply = T8152RtkMgmtMsg(T8152_RTK_BUF_REQ) |
                                  (pages << 44) |
                                  (s->SyslogSurface.Iova & ((1ULL << 44) - 1ULL));
                T8152LogStr(s, "RTK_SL iova=0x"); T8152LogHex(s, s->SyslogSurface.Iova);
                T8152LogStr(s, "\n");
                return T8152MboxSend(s, T8152_RTK_EP_SYSLOG, reply);
            }
        } else if (type == T8152_RTK_SYSLOG_INIT || type == T8152_RTK_SYSLOG_LOG) {
            return T8152MboxSend(s, T8152_RTK_EP_SYSLOG, Msg);
        }
        return STATUS_SUCCESS;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS T8152RtkBoot(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    UCHAR ep = 0u;
    ULONGLONG msg = 0ULL;
    NTSTATUS st;

    RtlZeroMemory(s->RtkEpBitmap, sizeof(s->RtkEpBitmap));
    s->IopPwrState = T8152_RTK_PWR_OFF;
    s->ApPwrState  = T8152_RTK_PWR_OFF;
    s->CrashlogSet = FALSE;
    s->Crashed     = FALSE;

    /* 1. Wait for HELLO on EP 0 (up to 2000 ms). */
    BOOLEAN gotHello = FALSE;
    ULONGLONG deadline = KeQueryInterruptTime() + 2000ULL * 10000ULL;
    while (KeQueryInterruptTime() < deadline) {
        if (!T8152MboxRecv(s, &ep, &msg)) {
            AppleIspDelayMs(1);
            continue;
        }
        if (ep == T8152_RTK_EP_MGMT && T8152RtkMgmtType(msg) == T8152_RTK_MGMT_HELLO) {
            gotHello = TRUE;
            break;
        }
        st = T8152RtkHandleSystemMsg(Device, ep, msg);
        if (!NT_SUCCESS(st))
            return st;
    }
    if (!gotHello) {
        NTASI_ISP_ERR("T8152 RTKit HELLO timeout");
        return STATUS_IO_TIMEOUT;
    }

    USHORT minVer = (USHORT)(msg & 0xFFFFu);
    USHORT maxVer = (USHORT)((msg >> 16) & 0xFFFFu);
    if (minVer > T8152_RTK_MAX_VER || maxVer < T8152_RTK_MIN_VER) {
        NTASI_ISP_ERR("T8152 RTKit unsupported version [%u..%u]", minVer, maxVer);
        return STATUS_REVISION_MISMATCH;
    }
    USHORT wantVer = (maxVer < T8152_RTK_MAX_VER) ? maxVer : T8152_RTK_MAX_VER;

    ULONGLONG helloAck = T8152RtkMgmtMsg(T8152_RTK_MGMT_HELLO_ACK) |
                         (ULONGLONG)wantVer |
                         ((ULONGLONG)wantVer << 16);
    st = T8152MboxSend(s, T8152_RTK_EP_MGMT, helloAck);
    if (!NT_SUCCESS(st))
        return st;

    /* 2. Receive EPMAP rounds; start EP 1 (CRASHLOG) early before EPMAP reply. */
    BOOLEAN epmapDone = FALSE;
    BOOLEAN crashlogStarted = FALSE;
    deadline = KeQueryInterruptTime() + 2000ULL * 10000ULL;
    while (!epmapDone && KeQueryInterruptTime() < deadline) {
        if (!T8152MboxRecv(s, &ep, &msg)) {
            AppleIspDelayMs(1);
            continue;
        }
        if (ep != T8152_RTK_EP_MGMT || T8152RtkMgmtType(msg) != T8152_RTK_MGMT_EPMAP) {
            st = T8152RtkHandleSystemMsg(Device, ep, msg);
            if (!NT_SUCCESS(st))
                return st;
            continue;
        }

        ULONG base = (ULONG)((msg >> 32) & 0x7u);
        ULONG bitmap = (ULONG)(msg & 0xFFFFFFFFULL);
        epmapDone = (msg & T8152_RTK_EPMAP_DONE) != 0ULL ? TRUE : FALSE;
        s->RtkEpBitmap[base] |= bitmap;

        /* APPLE_RTKIT_EARLY_CRASHLOG: start EP 1 before replying to EPMAP! */
        if (!crashlogStarted && T8152RtkHasEp(s, T8152_RTK_EP_CRASHLOG)) {
            st = T8152RtkStartEp(s, T8152_RTK_EP_CRASHLOG);
            if (!NT_SUCCESS(st))
                return st;
            crashlogStarted = TRUE;
        }

        ULONGLONG reply = T8152RtkMgmtMsg(T8152_RTK_MGMT_EPMAP) |
                          ((ULONGLONG)base << 32) |
                          (epmapDone ? T8152_RTK_EPMAP_DONE : 1ULL);
        st = T8152MboxSend(s, T8152_RTK_EP_MGMT, reply);
        if (!NT_SUCCESS(st))
            return st;
    }
    if (!epmapDone) {
        NTASI_ISP_ERR("T8152 RTKit EPMAP timeout");
        return STATUS_IO_TIMEOUT;
    }

    /* 3. Start remaining system endpoints (EP 1 if needed, EP 2 SYSLOG). */
    if (!crashlogStarted && T8152RtkHasEp(s, T8152_RTK_EP_CRASHLOG)) {
        st = T8152RtkStartEp(s, T8152_RTK_EP_CRASHLOG);
        if (!NT_SUCCESS(st))
            return st;
    }
    if (T8152RtkHasEp(s, T8152_RTK_EP_SYSLOG)) {
        st = T8152RtkStartEp(s, T8152_RTK_EP_SYSLOG);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* 4. Wait for IOP_PWR == ON while handling crashlog/syslog buffer requests. */
    deadline = KeQueryInterruptTime() + 2000ULL * 10000ULL;
    while (s->IopPwrState != T8152_RTK_PWR_ON && KeQueryInterruptTime() < deadline) {
        if (!T8152MboxRecv(s, &ep, &msg)) {
            AppleIspDelayMs(1);
            continue;
        }
        st = T8152RtkHandleSystemMsg(Device, ep, msg);
        if (!NT_SUCCESS(st))
            return st;
    }
    if (s->IopPwrState != T8152_RTK_PWR_ON) {
        NTASI_ISP_ERR("T8152 RTKit IOP_PWR_ON timeout (state=0x%lx)", s->IopPwrState);
        return STATUS_IO_TIMEOUT;
    }

    /* 5. Request AP_PWR = ON and wait for ACK. */
    st = T8152MboxSend(s, T8152_RTK_EP_MGMT,
                       T8152RtkMgmtMsg(T8152_RTK_MGMT_AP_PWR) | T8152_RTK_PWR_ON);
    if (!NT_SUCCESS(st))
        return st;

    deadline = KeQueryInterruptTime() + 1000ULL * 10000ULL;
    while (s->ApPwrState != T8152_RTK_PWR_ON && KeQueryInterruptTime() < deadline) {
        if (!T8152MboxRecv(s, &ep, &msg)) {
            AppleIspDelayMs(1);
            continue;
        }
        st = T8152RtkHandleSystemMsg(Device, ep, msg);
        if (!NT_SUCCESS(st))
            return st;
    }
    if (s->ApPwrState != T8152_RTK_PWR_ON) {
        NTASI_ISP_ERR("T8152 RTKit AP_PWR_ON timeout (state=0x%lx)", s->ApPwrState);
        return STATUS_IO_TIMEOUT;
    }

    s->RtkBooted = TRUE;
    T8152LogStr(s, "RTK_BOOT v="); T8152LogHex(s, wantVer);
    T8152LogStr(s, " ep0=0x"); T8152LogHex(s, s->RtkEpBitmap[0]);
    T8152LogStr(s, " ep1=0x"); T8152LogHex(s, s->RtkEpBitmap[1]);
    T8152LogStr(s, "\n");
    return STATUS_SUCCESS;
}

static VOID T8152RtkPowerOff(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    UCHAR ep = 0u;
    ULONGLONG msg = 0ULL;

    if (!s->RtkBooted || s->Crashed)
        return;

    /* AP_PWR = OFF (0x00) */
    (VOID)T8152MboxSend(s, T8152_RTK_EP_MGMT,
                        T8152RtkMgmtMsg(T8152_RTK_MGMT_AP_PWR) | T8152_RTK_PWR_OFF);
    ULONGLONG deadline = KeQueryInterruptTime() + 1000ULL * 10000ULL;
    while (s->ApPwrState != T8152_RTK_PWR_OFF && KeQueryInterruptTime() < deadline) {
        if (!T8152MboxRecv(s, &ep, &msg)) {
            AppleIspDelayMs(1);
            continue;
        }
        if (ep < T8152_RTK_EP_APP_BASE)
            (VOID)T8152RtkHandleSystemMsg(Device, ep, msg);
    }

    /* IOP_PWR = OFF (0x00) */
    (VOID)T8152MboxSend(s, T8152_RTK_EP_MGMT,
                        T8152RtkMgmtMsg(T8152_RTK_MGMT_IOP_PWR) | T8152_RTK_PWR_OFF);
    deadline = KeQueryInterruptTime() + 1000ULL * 10000ULL;
    while (s->IopPwrState != T8152_RTK_PWR_OFF && KeQueryInterruptTime() < deadline) {
        if (!T8152MboxRecv(s, &ep, &msg)) {
            AppleIspDelayMs(1);
            continue;
        }
        if (ep < T8152_RTK_EP_APP_BASE)
            (VOID)T8152RtkHandleSystemMsg(Device, ep, msg);
    }

    T8152LogStr(s, "RTK_OFF ap=0x"); T8152LogHex(s, s->ApPwrState);
    T8152LogStr(s, " iop=0x"); T8152LogHex(s, s->IopPwrState);
    T8152LogStr(s, "\n");
}

/* ----------------------------------------------------- IOVA Resolution & IPC */

static PVOID T8152ResolveIova(_In_ PNTASI_ISP_DEVICE Device,
                              _In_ ULONGLONG RawIova,
                              _In_ ULONGLONG Size)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    ULONGLONG iova = T8152WithVm(s, RawIova);

    if (Size == 0ULL)
        return NULL;

    if (s->BtVirt && iova >= s->BtIova &&
        iova - s->BtIova < s->BtSize &&
        Size <= s->BtSize - (iova - s->BtIova))
        return (PUCHAR)s->BtVirt + (iova - s->BtIova);

    const NTASI_ISP_SURFACE *surfs[5] = {
        &Device->IpcSurface, &Device->DataSurface, &Device->ExtraSurface,
        &Device->MetaSurface, &Device->CapMetaSurface
    };
    for (ULONG i = 0; i < RTL_NUMBER_OF(surfs); ++i) {
        if (surfs[i]->Virtual && iova >= surfs[i]->Iova &&
            iova - surfs[i]->Iova < surfs[i]->Size &&
            Size <= surfs[i]->Size - (iova - surfs[i]->Iova))
            return (PUCHAR)surfs[i]->Virtual + (iova - surfs[i]->Iova);
    }
    if (s->LogbufSurface.Virtual && iova >= s->LogbufSurface.Iova &&
        iova - s->LogbufSurface.Iova < s->LogbufSurface.Size &&
        Size <= s->LogbufSurface.Size - (iova - s->LogbufSurface.Iova))
        return (PUCHAR)s->LogbufSurface.Virtual + (iova - s->LogbufSurface.Iova);

    for (ULONG i = 0; i < Device->SharedSurfaceCount; ++i) {
        const NTASI_ISP_SURFACE *sf = &Device->SharedSurface[i];
        if (sf->Virtual && iova >= sf->Iova &&
            iova - sf->Iova < sf->Size &&
            Size <= sf->Size - (iova - sf->Iova))
            return (PUCHAR)sf->Virtual + (iova - sf->Iova);
    }
    return NULL;
}

static PUCHAR T8152IpcPtr(_In_ PNTASI_ISP_DEVICE Device,
                          _In_ ULONGLONG Iova,
                          _In_ ULONGLONG Size)
{
    const NTASI_ISP_SURFACE *ipc = &Device->IpcSurface;
    if (!ipc->Virtual || Iova < ipc->Iova || Size > ipc->Size ||
        Iova - ipc->Iova > ipc->Size - Size)
        return NULL;
    return (PUCHAR)ipc->Virtual + (Iova - ipc->Iova);
}

static VOID T8152HandleSharedMalloc(_Inout_ PNTASI_ISP_DEVICE Device,
                                    _In_ UCHAR Ep,
                                    _In_ ULONGLONG Msg,
                                    _Inout_ PUCHAR Entry)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    ULONGLONG reqArg0 = T8152Get64(Entry + 8u);
    ULONGLONG reqSize = T8152Get64(Entry + 16u);
    ULONGLONG reqType = T8152Get64(Entry + 24u);

    if (reqArg0 != 0ULL) {
        /* Free notification: retain mapping in reuse pool until teardown, reply plain address (NO ACK bit). */
        for (ULONG i = 0; i < Device->SharedSurfaceCount; ++i) {
            if (!s->SharedFreed[i] &&
                (Device->SharedSurface[i].Iova == reqArg0 ||
                 T8152Dva36(Device->SharedSurface[i].Iova) == T8152Dva36(reqArg0))) {
                s->SharedFreed[i] = TRUE;
                if (s->SmTotal >= Device->SharedSurface[i].Size)
                    s->SmTotal -= Device->SharedSurface[i].Size;
                else
                    s->SmTotal = 0ULL;
                break;
            }
        }
        T8152Put64(Entry + 0u,  0ULL);
        T8152Put64(Entry + 16u, 0ULL);
        T8152Put64(Entry + 24u, 0ULL);
        T8152Put64(Entry + 8u,  reqArg0);
        __dsb(_ARM64_BARRIER_SY);
        (VOID)T8152MboxSend(s, Ep, Msg);
        return;
    }

    BOOLEAN mustHaveCpuVa = (reqType == 0x4C4F47ULL) ||
                            (reqType == 0x4D495343ULL && reqSize == 0xC000ULL);
    ULONGLONG alignedReq = T8152AlignUp(reqSize, NTASI_ISP_DART_PAGE_SIZE);

    /* Fast path: reuse an exact-size freed slot so 2nd+ start/stop cycles skip ~100 MiB reallocs. */
    if (reqSize > 0ULL && reqSize <= NTASI_ISP_T8152_SM_SINGLE_MAX &&
        s->SmTotal + alignedReq <= NTASI_ISP_T8152_SM_TOTAL_MAX) {
        for (ULONG i = 0; i < Device->SharedSurfaceCount; ++i) {
            if (s->SharedFreed[i] && Device->SharedSurface[i].Size == alignedReq &&
                (!mustHaveCpuVa || Device->SharedSurface[i].Virtual != NULL)) {
                s->SharedFreed[i] = FALSE;
                if (Device->SharedSurface[i].Virtual != NULL) {
                    RtlZeroMemory(Device->SharedSurface[i].Virtual,
                                  (SIZE_T)Device->SharedSurface[i].Size);
                } else {
                    APPLE_ISP_T8152_CHUNK_LIST *cl = &s->SharedChunks[i];
                    for (ULONG c = 0; c < cl->Count; ++c) {
                        if (cl->Alloc && cl->Alloc[c])
                            RtlZeroMemory(cl->Alloc[c], cl->AllocSize[c]);
                    }
                }
                __dsb(_ARM64_BARRIER_SY);
                s->SmTotal += Device->SharedSurface[i].Size;
                if (reqType == 0x4C4F47ULL) {
                    s->LogVirt = Device->SharedSurface[i].Virtual;
                    s->LogIova = Device->SharedSurface[i].Iova;
                    s->LogSize = Device->SharedSurface[i].Size;
                } else if (reqType == 0x4D495343ULL && Device->SharedSurface[i].Size == 0xC000ULL) {
                    s->BtVirt = Device->SharedSurface[i].Virtual;
                    s->BtIova = Device->SharedSurface[i].Iova;
                    s->BtSize = Device->SharedSurface[i].Size;
                }
                ULONG smIdx = s->SmIndex++;
                T8152Put64(Entry + 0u,  0ULL);
                T8152Put64(Entry + 16u, 0ULL);
                T8152Put64(Entry + 24u, (ULONGLONG)smIdx);
                T8152Put64(Entry + 8u,  Device->SharedSurface[i].Iova);
                __dsb(_ARM64_BARRIER_SY);
                (VOID)T8152MboxSend(s, Ep, Msg);
                return;
            }
        }
    }

    if (reqSize == 0ULL || reqSize > NTASI_ISP_T8152_SM_SINGLE_MAX ||
        s->SmTotal + reqSize > NTASI_ISP_T8152_SM_TOTAL_MAX ||
        Device->SharedSurfaceCount >= NTASI_ISP_T8152_SHARED_MAX) {
        T8152LogStr(s, "SM_REFUSE t=0x"); T8152LogHex(s, reqType);
        T8152LogStr(s, " sz=0x"); T8152LogHex(s, reqSize);
        T8152LogStr(s, "\n");
        NTASI_ISP_ERR("T8152 SHAREDMALLOC refused t=0x%I64x sz=0x%I64x tot=0x%I64x cnt=%lu",
                      reqType, reqSize, s->SmTotal, Device->SharedSurfaceCount);
        return;
    }

    ULONG idx = Device->SharedSurfaceCount;
    NTASI_ISP_SURFACE surf;
    NTSTATUS st;
    BOOLEAN tryContig = mustHaveCpuVa || (reqSize <= 0x100000ULL);
    if (tryContig) {
        st = T8152SurfaceCreate(Device, reqSize, &surf);
        if (!NT_SUCCESS(st) && !mustHaveCpuVa)
            st = T8152SurfaceCreateChunked(Device, reqSize, &surf, &s->SharedChunks[idx]);
    } else {
        st = T8152SurfaceCreateChunked(Device, reqSize, &surf, &s->SharedChunks[idx]);
    }

    if (!NT_SUCCESS(st)) {
        T8152LogStr(s, "SM_FAIL sz=0x"); T8152LogHex(s, reqSize);
        T8152LogStr(s, " st=0x"); T8152LogHex(s, (ULONG)st);
        T8152LogStr(s, "\n");
        NTASI_ISP_ERR("T8152 SHAREDMALLOC alloc 0x%I64x failed 0x%08lx", reqSize, st);
        return;
    }

    if (surf.Iova + surf.Size > s->SharedLimit) {
        NTASI_ISP_ERR("T8152 SHAREDMALLOC 0x%I64x+0x%I64x exceeds shared limit 0x%I64x",
                      surf.Iova, surf.Size, s->SharedLimit);
        T8152SurfaceDestroy(Device, &surf);
        T8152FreeChunkList(&s->SharedChunks[idx]);
        return;
    }

    Device->SharedSurface[idx] = surf;
    Device->SharedSurfaceCount++;
    s->SmTotal += surf.Size;

    if (reqType == 0x4C4F47ULL) {
        s->LogVirt = surf.Virtual;
        s->LogIova = surf.Iova;
        s->LogSize = surf.Size;
    } else if (reqType == 0x4D495343ULL && surf.Size == 0xC000ULL) {
        s->BtVirt = surf.Virtual;
        s->BtIova = surf.Iova;
        s->BtSize = surf.Size;
    }

    ULONG smIdx = s->SmIndex++;
    /* 0x28-byte reply: {0, plain_iova, 0, sm_index}, preserve word 4, echo msg! */
    T8152Put64(Entry + 0u,  0ULL);
    T8152Put64(Entry + 16u, 0ULL);
    T8152Put64(Entry + 24u, (ULONGLONG)smIdx);
    T8152Put64(Entry + 8u,  surf.Iova);
    __dsb(_ARM64_BARRIER_SY);
    (VOID)T8152MboxSend(s, Ep, Msg);

    T8152LogStr(s, "SM t=0x"); T8152LogHex(s, reqType);
    T8152LogStr(s, " sz=0x"); T8152LogHex(s, surf.Size);
    T8152LogStr(s, " ->0x"); T8152LogHex(s, surf.Iova);
    T8152LogStr(s, " #0x"); T8152LogHex(s, smIdx);
    T8152LogStr(s, "\n");
}

static VOID T8152HandleTerminal(_Inout_ PNTASI_ISP_DEVICE Device,
                                _In_ UCHAR Ep,
                                _In_ ULONGLONG Msg,
                                _Inout_ PUCHAR Entry)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    __dsb(_ARM64_BARRIER_SY);

    ULONGLONG w0 = T8152Get64(Entry + 0u);
    ULONGLONG logIova = T8152Get64(Entry + 8u) & ~3ULL;
    ULONGLONG logLen  = T8152Get64(Entry + 16u);
    if (w0 == 0ULL && logIova != 0ULL && logLen != 0ULL) {
        if (logLen > 512ULL)
            logLen = 512ULL;
        const CHAR *line = (const CHAR *)T8152ResolveIova(Device, logIova, logLen);
        if (line != NULL)
            T8152AppendLog(s, line, (ULONG)logLen);
    }

    /* TERMINAL reply: {0, 1, 0, 0} (preserve word 4) + echo msg */
    T8152Put64(Entry + 16u, 0ULL);
    T8152Put64(Entry + 24u, 0ULL);
    __dsb(_ARM64_BARRIER_SY);
    T8152Put64(Entry + 8u,  NTASI_ISP_IPC_FLAG_ACK);
    __dsb(_ARM64_BARRIER_SY);
    (VOID)T8152MboxSend(s, Ep, Msg);
}

static VOID T8152HandleBufReturn(_Inout_ PNTASI_ISP_DEVICE Device,
                                 _In_ UCHAR Ep,
                                 _In_ ULONGLONG Msg,
                                 _Inout_ PUCHAR Entry)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    __dsb(_ARM64_BARRIER_SY);

    ULONGLONG rawList = T8152Get64(Entry + 8u);
    ULONGLONG declared = T8152Get64(Entry + 16u);
    ULONGLONG flag = T8152Get64(Entry + 24u);
    ULONGLONG listIova = T8152WithVm(s, rawList);

    if (Device->SurfacesAllocated) {
        const uint8_t *list = (const uint8_t *)T8152ResolveIova(Device, listIova, declared);
        uint64_t type = 0, count = 0;

        if (!list ||
            !ntasi_isp_buflist_read_header(list, (size_t)declared, &type, &count) ||
            !ntasi_isp_buflist_return_is_sane(declared, count, declared)) {
            Device->Telemetry.ReturnsUnmatched++;
        } else {
            AppleIspAdvancePhase(Device, NtasiIspPhaseFirstBufferReturned);
            BOOLEAN rendered = ntasi_isp_stream_return_is_rendered(flag) ? TRUE : FALSE;
            if (rendered)
                AppleIspAdvancePhase(Device, NtasiIspPhaseFirstFrameRendered);

            BOOLEAN woke = FALSE;
            KIRQL irql;
            for (uint64_t i = 0; i < count; ++i) {
                struct ntasi_isp_buflist_entry entry;
                if (!ntasi_isp_buflist_read_entry(list, (size_t)declared, (uint32_t)i, &entry))
                    break;

                Device->Telemetry.BuffersReturned++;

                if (entry.pool_type == T8152_POOL_META) {
                    uint32_t idx = ntasi_isp_stream_find_slot(Device->MetaSlot,
                                                              NTASI_ISP_META_BUFFERS,
                                                              entry.iova[0]);
                    if (idx == NTASI_ISP_STREAM_NO_SLOT) {
                        Device->Telemetry.ReturnsUnmatched++;
                        continue;
                    }
                    KeAcquireSpinLock(&Device->StateLock, &irql);
                    Device->MetaSlot[idx].submitted = false;
                    KeReleaseSpinLock(&Device->StateLock, irql);
                    woke = TRUE;
                    continue;
                }

                if (entry.pool_type == T8152_BUFLIST_POOL_CAPMETA) {
                    uint32_t idx = ntasi_isp_stream_find_slot(Device->CapMetaSlot,
                                                              NTASI_ISP_T8152_CAPMETA_BUFFERS,
                                                              entry.iova[0]);
                    if (idx == NTASI_ISP_STREAM_NO_SLOT) {
                        Device->Telemetry.ReturnsUnmatched++;
                        continue;
                    }
                    KeAcquireSpinLock(&Device->StateLock, &irql);
                    Device->CapMetaSlot[idx].submitted = false;
                    KeReleaseSpinLock(&Device->StateLock, irql);
                    woke = TRUE;
                    continue;
                }

                uint32_t idx = ntasi_isp_stream_find_slot(Device->FrameSlot,
                                                          NTASI_ISP_FRAME_BUFFERS,
                                                          entry.iova[0]);
                if (idx == NTASI_ISP_STREAM_NO_SLOT) {
                    Device->Telemetry.ReturnsUnmatched++;
                    continue;
                }

                if (!rendered) {
                    KeAcquireSpinLock(&Device->StateLock, &irql);
                    Device->FrameSlot[idx].submitted = false;
                    Device->FrameSlot[idx].held = false;
                    KeReleaseSpinLock(&Device->StateLock, irql);
                    Device->Telemetry.FramesDropped++;
                    woke = TRUE;
                    continue;
                }

                Device->Telemetry.FramesRendered++;

                if (Device->Frame[idx].Virtual) {
                    struct ntasi_isp_luma_stats stats;
                    if (ntasi_isp_frame_luma_stats((const uint8_t *)Device->Frame[idx].Virtual,
                                                   (size_t)Device->Frame[idx].Size,
                                                   Device->Geometry.width,
                                                   Device->Geometry.height,
                                                   Device->Geometry.stride[0],
                                                   16u, &stats)) {
                        Device->Telemetry.LumaValid = 1u;
                        Device->Telemetry.LumaMean = stats.mean;
                        Device->Telemetry.LumaMin = stats.min;
                        Device->Telemetry.LumaMax = stats.max;
                    }
                }

                KeAcquireSpinLock(&Device->StateLock, &irql);
                Device->FrameSlot[idx].submitted = false;
                if (Device->ReadyCount < NTASI_ISP_FRAME_BUFFERS) {
                    Device->FrameSlot[idx].held = true;
                    Device->ReadyQueue[(Device->ReadyHead + Device->ReadyCount) %
                                       NTASI_ISP_FRAME_BUFFERS] = idx;
                    Device->ReadyCount++;
                    KeReleaseSpinLock(&Device->StateLock, irql);
                } else {
                    Device->FrameSlot[idx].held = false;
                    KeReleaseSpinLock(&Device->StateLock, irql);
                    Device->Telemetry.FramesDropped++;
                }
                woke = TRUE;
            }

            if (declared >= NTASI_ISP_BUFEXC_STAT_SIZE) {
                struct ntasi_isp_bufexc_stat stat;
                if (ntasi_isp_bufexc_stat_decode(list, (size_t)declared, &stat)) {
                    Device->Telemetry.BesWidth = stat.bes_width;
                    Device->Telemetry.BesHeight = stat.bes_height;
                }
            }

            if (woke) {
                InterlockedExchange(&Device->ResubmitPending, 1);
                if (Device->CapturePin != NULL)
                    (VOID)KsPinAttemptProcessing(Device->CapturePin, TRUE);
            }
        }
    }

    /* BUF_T2H reply: {0, w[1] as received, 0, 0x80000000} + echo original msg */
    T8152Put64(Entry + 0u,  0ULL);
    T8152Put64(Entry + 16u, 0ULL);
    T8152Put64(Entry + 24u, NTASI_ISP_BUFEXC_FLAG_ACK);
    T8152Put64(Entry + 8u,  rawList);
    __dsb(_ARM64_BARRIER_SY);
    (VOID)T8152MboxSend(s, Ep, Msg);
}

/* Caller holds Device->CommandLock (or is in single-threaded bring-up). */
static VOID T8152DrainMailboxLocked(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    UCHAR ep = 0u;
    ULONGLONG msg = 0ULL;

    for (ULONG guard = 0; guard < 128u; ++guard) {
        if (!T8152MboxRecv(s, &ep, &msg))
            break;

        if (ep < T8152_RTK_EP_APP_BASE) {
            (VOID)T8152RtkHandleSystemMsg(Device, ep, msg);
            continue;
        }
        if (ep >= T8152_RTK_EP_APP_BASE + NTASI_ISP_T8152_NUM_APP_EPS)
            continue;

        /* Check if this is the firmware echoing our outstanding TX entry. */
        if (s->TxPending && ep == s->TxEp && msg == s->TxAddr) {
            s->TxPending = FALSE;
            s->TxDone = TRUE;
            continue;
        }

        s->FirstAppMsgSeen = TRUE;
        if (!s->ChannelsReady)
            continue;

        UCHAR role = s->EpToRole[ep - T8152_RTK_EP_APP_BASE];
        ULONGLONG addr = (role == NTASI_ISP_CHAN_BUF_T2H) ? T8152WithVm(s, msg) : msg;
        if ((addr & 7ULL) != 0ULL)
            continue;

        PUCHAR entry = T8152IpcPtr(Device, addr, T8152_ENTRY_SIZE);
        if (!entry && role == NTASI_ISP_CHAN_BUF_T2H) {
            entry = (PUCHAR)T8152ResolveIova(Device, addr, T8152_ENTRY_SIZE);
        }
        if (!entry) {
            NTASI_ISP_ERR("T8152 ep=0x%02x msg=0x%I64x outside IPC/BT surface", ep, msg);
            continue;
        }

        if (role == NTASI_ISP_CHAN_SHAREDMALLOC) {
            T8152HandleSharedMalloc(Device, ep, msg, entry);
        } else if (role == NTASI_ISP_CHAN_TERMINAL) {
            T8152HandleTerminal(Device, ep, msg, entry);
        } else if (role == NTASI_ISP_CHAN_BUF_T2H) {
            T8152HandleBufReturn(Device, ep, msg, entry);
        }
    }
}

VOID AppleIspT8152ServiceChannels(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;

    PAGED_CODE();
    if (!s->Mbox || !s->RtkBooted || !s->ChannelsReady)
        return;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);
    T8152DrainMailboxLocked(Device);
    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
}

/* ----------------------------------------------------- Synchronous IO Command */

NTSTATUS AppleIspT8152CommandSend(_Inout_ PNTASI_ISP_DEVICE Device,
                                  _In_ ULONG InSize,
                                  _In_ ULONG OutSize)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    const APPLE_ISP_T8152_CHAN *io = &s->Chan[NTASI_ISP_CHAN_IO];

    if (!s->CmdReady || !io->Valid || io->Ep == 0u || !Device->CommandBlock)
        return STATUS_DEVICE_NOT_READY;
    if (InSize < 8u || InSize > Device->Layout.cmd_space || OutSize > Device->Layout.cmd_space)
        return STATUS_INVALID_PARAMETER;

    /* Native synchronous IO reply contract: publish status-bearing header. */
    ULONG effOut = (OutSize == 0u) ? InSize : OutSize;
    ULONG maxSz  = (InSize > effOut) ? InSize : effOut;
    ULONG entryOff = (ULONG)T8152AlignUp((ULONGLONG)maxSz, 0x40ULL);
    if ((ULONGLONG)entryOff + T8152_ENTRY_SIZE > Device->Layout.cmd_space)
        return STATUS_BUFFER_TOO_SMALL;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    USHORT sentOpcode = T8152Get16(Device->CommandBlock + 4u);
    s->LastCispOpcode = (ULONG)sentOpcode;

    PUCHAR entryVirt = Device->CommandBlock + entryOff;
    ULONGLONG entryIova = Device->CommandIova + (ULONGLONG)entryOff;

    /* 0x28-byte entry behind payload: {0, cmd_iova, insize, outsize} */
    T8152Put64(entryVirt + 0u,  0ULL);
    T8152Put64(entryVirt + 16u, (ULONGLONG)InSize);
    T8152Put64(entryVirt + 24u, (ULONGLONG)effOut);
    T8152Put64(entryVirt + 8u,  Device->CommandIova);
    __dsb(_ARM64_BARRIER_SY);

    s->TxEp = io->Ep;
    s->TxAddr = entryIova;
    s->TxPending = TRUE;
    s->TxDone = FALSE;

    NTSTATUS status = T8152MboxSend(s, io->Ep, entryIova);
    if (!NT_SUCCESS(status)) {
        s->TxPending = FALSE;
        (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
        return status;
    }

    status = STATUS_IO_TIMEOUT;
    ULONGLONG timeoutMs = (sentOpcode == NTASI_ISP_CMD_CH_START)
        ? 15000ULL : (ULONGLONG)NTASI_ISP_CISP_TIMEOUT_MS;
    ULONGLONG deadline = KeQueryInterruptTime() + timeoutMs * 10000ULL;
    ULONG lastSmIdx = s->SmIndex;
    ULONG spins = 0u;
    for (;;) {
        T8152DrainMailboxLocked(Device);
        if (s->SmIndex != lastSmIdx) {
            /* Firmware is actively allocating SHAREDMALLOC buffers (e.g. CH_START ~75 MiB). */
            ULONGLONG ext = KeQueryInterruptTime() + 5000ULL * 10000ULL;
            if (ext > deadline)
                deadline = ext;
            lastSmIdx = s->SmIndex;
        }
        if (s->TxDone) {
            status = STATUS_SUCCESS;
            break;
        }
        if (s->Crashed) {
            status = STATUS_DEVICE_HARDWARE_ERROR;
            break;
        }
        if (sentOpcode == NTASI_ISP_CMD_CH_START || Device->Streaming)
            AppleIspT8152WdtKick(Device);
        if (KeQueryInterruptTime() >= deadline)
            break;
        if (spins < 10u) {
            KeStallExecutionProcessor(200u);
            spins++;
        } else {
            AppleIspDelayMs(1);
        }
    }

    s->TxPending = FALSE;

    if (NT_SUCCESS(status)) {
        __dsb(_ARM64_BARRIER_SY);
        ULONGLONG rspLen = T8152Get64(entryVirt + 16u);
        USHORT rspOpcode = T8152Get16(Device->CommandBlock + 4u);
        USHORT rspStatus = T8152Get16(Device->CommandBlock + 6u);
        if (rspLen < 8ULL || rspLen > (ULONGLONG)effOut ||
            rspOpcode != sentOpcode || rspStatus != 0u) {
            T8152LogStr(s, "IO_ERR op=0x"); T8152LogHex(s, sentOpcode);
            T8152LogStr(s, " rop=0x"); T8152LogHex(s, rspOpcode);
            T8152LogStr(s, " st=0x"); T8152LogHex(s, rspStatus);
            T8152LogStr(s, " len=0x"); T8152LogHex(s, rspLen);
            T8152LogStr(s, "\n");
            NTASI_ISP_ERR("T8152 CISP op=0x%04x reply error (rop=0x%04x st=0x%04x len=0x%I64x)",
                          sentOpcode, rspOpcode, rspStatus, rspLen);
            status = STATUS_DEVICE_PROTOCOL_ERROR;
        }
    } else {
        Device->Telemetry.CommandTimeouts++;
        T8152DartCaptureErrors(s);
        T8152LogStr(s, "IO_TO op=0x"); T8152LogHex(s, sentOpcode);
        T8152LogStr(s, " ctrl=0x"); T8152LogHex(s, T8152Rd32(s->Asc, T8152_ASC_CPU_CONTROL));
        T8152LogStr(s, " st=0x"); T8152LogHex(s, T8152Rd32(s->Asc, T8152_ASC_CPU_STATUS));
        T8152LogStr(s, "\n");
        NTASI_ISP_ERR("T8152 CISP op=0x%04x timed out (in=%lu out=%lu)",
                      sentOpcode, InSize, effOut);
    }

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    return status;
}

/* ----------------------------------------------------- Handshake Stages 2 & 3 */

static NTSTATUS T8152PollHsWord(_In_ PUCHAR Hs, _In_ ULONG WordIdx,
                                _In_ ULONG Want, _In_ ULONG TimeoutMs)
{
    for (ULONG ms = 0; ms < TimeoutMs; ++ms) {
        if (T8152Rd32(Hs, WordIdx * 4u) == Want)
            return STATUS_SUCCESS;
        AppleIspDelayMs(1);
    }
    NTASI_ISP_ERR("T8152 hs[%lu]=0x%08lx want=0x%08lx",
                  WordIdx, T8152Rd32(Hs, WordIdx * 4u), Want);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS T8152BuildChannels(_Inout_ PNTASI_ISP_DEVICE Device, _In_ ULONGLONG TableIova)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    ULONGLONG tableSize = (ULONGLONG)NTASI_ISP_T8152_NUM_APP_EPS * NTASI_ISP_CHAN_DESC_SIZE;
    PUCHAR descs = T8152IpcPtr(Device, TableIova, tableSize);
    if (!descs || (TableIova & 7ULL) != 0ULL) {
        NTASI_ISP_ERR("T8152 channel table 0x%I64x outside IPC", TableIova);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    RtlZeroMemory(s->Chan, sizeof(s->Chan));
    RtlFillMemory(s->EpToRole, sizeof(s->EpToRole), (UCHAR)NTASI_ISP_CHAN_ROLE_COUNT);

    ULONGLONG ringsEnd = Device->IpcSurface.Iova + (ULONGLONG)s->HsWords[1];
    ULONG rolesFound = 0u;

    for (ULONG i = 0; i < NTASI_ISP_T8152_NUM_APP_EPS; ++i) {
        const UCHAR *desc = descs + i * NTASI_ISP_CHAN_DESC_SIZE;
        CHAR name[65];
        RtlCopyMemory(name, desc, 64u);
        name[64] = '\0';

        enum ntasi_isp_chan_role role = ntasi_isp_chan_role_from_name(name);
        if (role >= NTASI_ISP_CHAN_ROLE_COUNT || (rolesFound & (1u << role)) != 0u) {
            NTASI_ISP_ERR("T8152 unexpected/duplicate channel '%s'", name);
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }

        ULONG type = T8152Get32(desc + NTASI_ISP_CHAN_DESC_TYPE_OFFSET);
        ULONG src  = T8152Get32(desc + NTASI_ISP_CHAN_DESC_SRC_OFFSET);
        ULONG num  = T8152Get32(desc + NTASI_ISP_CHAN_DESC_NUM_OFFSET);
        ULONGLONG ringIova = T8152Get64(desc + NTASI_ISP_CHAN_DESC_IOVA_OFFSET);

        if (type > NTASI_ISP_IPC_CHAN_TYPE_REPORT || num == 0u || num > 4096u ||
            (ringIova & 7ULL) != 0ULL || (src & T8152_SRC_VALID) == 0u) {
            NTASI_ISP_ERR("T8152 invalid channel '%s' t=%lu src=0x%lx num=%lu iova=0x%I64x",
                          name, type, src, num, ringIova);
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }

        UCHAR ep = (UCHAR)(0x1Fu + ((src >> 4) & 0xFu));
        if (ep < T8152_RTK_EP_APP_BASE ||
            ep >= T8152_RTK_EP_APP_BASE + NTASI_ISP_T8152_NUM_APP_EPS) {
            NTASI_ISP_ERR("T8152 channel '%s' invalid ep 0x%02x (src=0x%lx)", name, ep, src);
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }

        ULONGLONG ringSize = (ULONGLONG)num * T8152_ENTRY_SIZE;
        PUCHAR ringVirt = T8152IpcPtr(Device, ringIova, ringSize);
        if (!ringVirt || ringIova + ringSize > ringsEnd) {
            NTASI_ISP_ERR("T8152 channel '%s' ring 0x%I64x+0x%I64x outside IPC",
                          name, ringIova, ringSize);
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }

        APPLE_ISP_T8152_CHAN *ch = &s->Chan[role];
        RtlCopyMemory(ch->Name, name, sizeof(ch->Name));
        ch->Type = type;
        ch->Src  = src;
        ch->Num  = num;
        ch->Ep   = ep;
        ch->Iova = ringIova;
        ch->Size = ringSize;
        ch->Virt = ringVirt;
        ch->Valid = TRUE;

        s->EpToRole[ep - T8152_RTK_EP_APP_BASE] = (UCHAR)role;
        rolesFound |= (1u << role);

        T8152LogStr(s, "CH "); T8152LogStr(s, ch->Name);
        T8152LogStr(s, " ep=0x"); T8152LogHex(s, ep);
        T8152LogStr(s, " n=0x"); T8152LogHex(s, num);
        T8152LogStr(s, "\n");
    }

    if (rolesFound != ((1u << NTASI_ISP_CHAN_ROLE_COUNT) - 1u))
        return STATUS_DEVICE_PROTOCOL_ERROR;

    s->ChannelsReady = TRUE;
    s->CmdReady = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS T8152Handshake(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    NTSTATUS st;

    /* 1. Poll handshake[7] == 0x08042006 */
    st = T8152PollHsWord(s->Hs, 7u, T8152_HS_MAGIC, 1000u);
    if (!NT_SUCCESS(st))
        return st;

    for (ULONG i = 0; i < 8u; ++i)
        s->HsWords[i] = T8152Rd32(s->Hs, i * 4u);

    ULONG numChans   = s->HsWords[0];
    ULONG argsOffset = s->HsWords[1];
    ULONG descFlags  = s->HsWords[2];
    ULONG extraSize  = s->HsWords[3];

    Device->Telemetry.Stage1Magic = T8152_HS_MAGIC;
    Device->Telemetry.ChannelCount = numChans;
    Device->Telemetry.ChannelCountExpected = (numChans == NTASI_ISP_T8152_NUM_APP_EPS) ? 1u : 0u;
    Device->Telemetry.ExtraHeapSize = extraSize;
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareAlive);

    if (numChans != NTASI_ISP_T8152_NUM_APP_EPS ||
        (descFlags & T8152_HS_H16_FLAG) == 0u ||
        (argsOffset & 7u) != 0u ||
        (ULONGLONG)argsOffset + T8152_ARGS_GAP + T8152_CMD_OFFSET + T8152_CMD_MIN_SPACE >
            Device->IpcSurface.Size ||
        extraSize == 0u ||
        (extraSize & (NTASI_ISP_DART_PAGE_SIZE - 1u)) != 0u ||
        extraSize > T8152_HS_EXTRA_MAX) {
        NTASI_ISP_ERR("T8152 HS gate failed: ch=%lu off=0x%lx fl=0x%lx extra=0x%lx",
                      numChans, argsOffset, descFlags, extraSize);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    /* 2. Allocate ExtraSurface (chunked) + LogbufSurface (0x120000). */
    st = T8152SurfaceCreateChunked(Device, (ULONGLONG)extraSize,
                                   &Device->ExtraSurface, &s->ExtraChunks);
    if (!NT_SUCCESS(st))
        return st;

    st = T8152AuxSurfaceCreate(Device, NTASI_ISP_T8152_LOGBUF_SIZE, &s->LogbufSurface);
    if (!NT_SUCCESS(st))
        return st;

    AppleIspAdvancePhase(Device, NtasiIspPhaseSurfacesMapped);

    /* Verify IPC, Extra, Logbuf fit inside [VmBase + 0x2200000, VmBase + 0x40000000]. */
    ULONGLONG winLo = s->VmBase + NTASI_ISP_T8152_SHARED_BASE;
    if (Device->IpcSurface.Iova < winLo ||
        Device->IpcSurface.Iova + Device->IpcSurface.Size > s->SharedLimit ||
        Device->ExtraSurface.Iova < winLo ||
        Device->ExtraSurface.Iova + Device->ExtraSurface.Size > s->SharedLimit ||
        s->LogbufSurface.Iova < winLo ||
        s->LogbufSurface.Iova + s->LogbufSurface.Size > s->SharedLimit) {
        NTASI_ISP_ERR("T8152 stage2 surfaces outside shared window");
        return STATUS_RANGE_NOT_FOUND;
    }

    /* 3. Write H16 bootargs at ipc_iova + w[1] + 0x40; cmd_iova = args_iova + 0x2C0. */
    ULONGLONG argsOffInSurf = (ULONGLONG)argsOffset + T8152_ARGS_GAP;
    ULONGLONG argsIova = Device->IpcSurface.Iova + argsOffInSurf;
    ULONGLONG cmdOffInSurf = argsOffInSurf + T8152_CMD_OFFSET;
    PUCHAR ba = (PUCHAR)Device->IpcSurface.Virtual + argsOffInSurf;

    RtlZeroMemory(ba, T8152_ARGS_ZERO);
    T8152Put64(ba + 0x08u, Device->IpcSurface.Iova);
    T8152Put64(ba + 0x10u, NTASI_ISP_T8152_SHARED_BASE);
    T8152Put64(ba + 0x18u, NTASI_ISP_T8152_SHARED_SIZE);
    T8152Put64(ba + 0x20u, Device->ExtraSurface.Iova);
    T8152Put64(ba + 0x28u, (ULONGLONG)extraSize);
    T8152Put32(ba + 0x30u, s->Handoff.platform_id);
    T8152Put64(ba + 0x38u, s->LogbufSurface.Iova);
    T8152Put64(ba + 0x40u, (ULONGLONG)NTASI_ISP_T8152_LOGBUF_SIZE);
    T8152Put64(ba + 0x48u, (ULONGLONG)NTASI_ISP_T8152_LOGBUF_ENTSIZE);
    T8152Put64(ba + 0x50u, (ULONGLONG)argsOffset + 1ULL);
    T8152Put32(ba + 0x68u, 0x40u);
    ba[0x70u + 0xB0u] = 1u; /* no_optical_card_id */
    __dsb(_ARM64_BARRIER_SY);

    Device->Layout.args_offset_in_surface = argsOffInSurf;
    Device->Layout.args_iova = argsIova;
    Device->Layout.cmd_offset_in_surface = cmdOffInSurf;
    Device->Layout.cmd_iova = argsIova + T8152_CMD_OFFSET;
    Device->Layout.cmd_space = Device->IpcSurface.Size - cmdOffInSurf;
    Device->CommandIova = Device->Layout.cmd_iova;
    Device->CommandBlock = (PUCHAR)Device->IpcSurface.Virtual + cmdOffInSurf;

    T8152Wr32(s->Hs, 0u * 4u, (ULONG)(argsIova & 0xFFFFFFFFULL));
    T8152Wr32(s->Hs, 1u * 4u, (ULONG)(argsIova >> 32));
    __dsb(_ARM64_BARRIER_SY);
    T8152Wr32(s->Hs, 7u * 4u, T8152_HS_ARGS_SET);

    st = T8152PollHsWord(s->Hs, 7u, T8152_HS_MAGIC, 1000u);
    if (!NT_SUCCESS(st))
        return st;
    AppleIspAdvancePhase(Device, NtasiIspPhaseStage2Complete);

    /* 4. Parse channel table at hs[0..1]. */
    ULONGLONG tableIova = (ULONGLONG)T8152Rd32(s->Hs, 0u) |
                          ((ULONGLONG)T8152Rd32(s->Hs, 4u) << 32);
    st = T8152BuildChannels(Device, tableIova);
    if (!NT_SUCCESS(st))
        return st;

    /* 5. Pre-fill type-0 rings at 0x40 pitch with {1, 0, ...} (matches macOS/isp-rtkit.c). */
    ULONGLONG ringsEnd = Device->IpcSurface.Iova + (ULONGLONG)argsOffset;
    for (ULONG r = 0; r < NTASI_ISP_CHAN_ROLE_COUNT; ++r) {
        const APPLE_ISP_T8152_CHAN *ch = &s->Chan[r];
        if (!ch->Valid || ch->Type != NTASI_ISP_IPC_CHAN_TYPE_COMMAND)
            continue;
        ULONGLONG span = (ULONGLONG)ch->Num * T8152_PREFILL_PITCH;
        PUCHAR ring = T8152IpcPtr(Device, ch->Iova, span);
        if (!ring || ch->Iova + span > ringsEnd) {
            NTASI_ISP_ERR("T8152 prefill of '%s' leaves ring area", ch->Name);
            return STATUS_RANGE_NOT_FOUND;
        }
        for (ULONG j = 0; j < ch->Num; ++j) {
            PUCHAR slot = ring + (SIZE_T)j * T8152_PREFILL_PITCH;
            RtlZeroMemory(slot, T8152_PREFILL_PITCH);
            T8152Put64(slot, NTASI_ISP_IPC_FLAG_ACK);
        }
    }
    __dsb(_ARM64_BARRIER_SY);

    /* 6. Third magic on hs[3] == 0x08042006, wait for hs[3] == 0 while servicing mailbox. */
    s->FirstAppMsgSeen = FALSE;
    T8152Wr32(s->Hs, 3u * 4u, T8152_HS_MAGIC);

    BOOLEAN hs3Cleared = FALSE;
    ULONGLONG deadline = KeQueryInterruptTime() + 1000ULL * 10000ULL;
    while (KeQueryInterruptTime() < deadline) {
        T8152DrainMailboxLocked(Device);
        if (T8152Rd32(s->Hs, 3u * 4u) == 0u) {
            hs3Cleared = TRUE;
            break;
        }
        AppleIspDelayMs(1);
    }
    if (!hs3Cleared) {
        NTASI_ISP_ERR("T8152 hs[3] did not clear (0x%08lx)", T8152Rd32(s->Hs, 3u * 4u));
        return STATUS_IO_TIMEOUT;
    }

    /* Wait for first application message (expected SHAREDMALLOC on EP 0x26). */
    deadline = KeQueryInterruptTime() + 1000ULL * 10000ULL;
    while (!s->FirstAppMsgSeen && !s->Crashed && KeQueryInterruptTime() < deadline) {
        T8152DrainMailboxLocked(Device);
        if (!s->FirstAppMsgSeen)
            AppleIspDelayMs(1);
    }
    if (s->Crashed)
        return STATUS_DEVICE_HARDWARE_ERROR;
    if (!s->FirstAppMsgSeen) {
        NTASI_ISP_ERR("T8152 no initial application message after stage3");
        return STATUS_IO_TIMEOUT;
    }

    AppleIspAdvancePhase(Device, NtasiIspPhaseChannelsResolved);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Native PIODMA (piostate=4) */

static NTSTATUS T8152PioStateConfigure(_Inout_ APPLE_ISP_T8152_STATE *S)
{
    PUCHAR banks[2] = { S->PioRt, S->PioBulk };
    PUCHAR fetchRt   = S->DescFetch + T8152_DESC_RT_OFF;
    PUCHAR fetchBulk = S->DescFetch + T8152_DESC_BULK_OFF;
    BOOLEAN valid = TRUE;

    if (!S->PioRt || !S->PioBulk || !S->DescFetch)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    /* 1. Precheck & save both PIODMA banks (RT, BULK). */
    for (ULONG b = 0; b < 2u; ++b) {
        for (ULONG i = 0; i < 8u; ++i) {
            ULONG val = T8152Rd32(banks[b], g_T8152PioOffsets[i]);
            S->PioSaved[b][i] = val;
            if (i < 4u) {
                if ((val & 0xFFFFFFFCu) != 0u)
                    valid = FALSE;
            } else {
                if (val != 0u)
                    valid = FALSE;
            }
        }
        if (T8152Rd32(banks[b], T8152_PIO_HWCMD_ENABLE) != 1u)
            valid = FALSE;
        for (ULONG i = 0; i < 4u; ++i) {
            if (T8152Rd32(banks[b], g_T8152PioPrecheckZero[i]) != 0u)
                valid = FALSE;
        }
    }

    /* 2. Precheck & save DescriptorFetch RT (+0x420) and BULK (+0x400). */
    S->PioFetchSaved  = T8152Rd32(fetchRt, 0u);
    ULONG bulkCfg     = T8152Rd32(fetchBulk, 0u);
    ULONG rtBfr       = T8152Rd32(fetchRt, 4u);
    ULONG bulkBfr     = T8152Rd32(fetchBulk, 4u);
    S->PioSttSaved[0] = T8152Rd32(fetchRt, 8u);
    S->PioSttSaved[1] = T8152Rd32(fetchBulk, 8u);

    if (S->PioFetchSaved != T8152_DESC_RT_CFG_BEFORE ||
        bulkCfg != T8152_DESC_BULK_CFG_BEFORE ||
        rtBfr != T8152_DESC_BFR_VAL ||
        bulkBfr != T8152_DESC_BFR_VAL ||
        S->PioSttSaved[0] != 0u ||
        S->PioSttSaved[1] != 0u) {
        valid = FALSE;
    }

    if (!valid) {
        NTASI_ISP_ERR("T8152 piostate=4 precheck failed (rtCfg=0x%08lx bulkCfg=0x%08lx bfr=%lx/%lx stt=%lx/%lx)",
                      S->PioFetchSaved, bulkCfg, rtBfr, bulkBfr,
                      S->PioSttSaved[0], S->PioSttSaved[1]);
        T8152LogStr(S, "PIO_PREFAIL rt=0x"); T8152LogHex(S, S->PioFetchSaved);
        T8152LogStr(S, " bk=0x"); T8152LogHex(S, bulkCfg);
        T8152LogStr(S, "\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* 3. Write RT & BULK PIODMA address fields + upper words and verify readback. */
    for (ULONG b = 0; b < 2u; ++b) {
        for (ULONG i = 0; i < 8u; ++i) {
            ULONG want = g_T8152PioValues[i];
            if (i < 4u)
                want |= (S->PioSaved[b][i] & 3u);
            S->PioChanged = TRUE;
            S->PioWritten[b] |= (UCHAR)(1u << i);
            T8152Wr32(banks[b], g_T8152PioOffsets[i], want);
            if (T8152Rd32(banks[b], g_T8152PioOffsets[i]) != want) {
                NTASI_ISP_ERR("T8152 piostate bank %lu off 0x%lx readback mismatch",
                              b, g_T8152PioOffsets[i]);
                return STATUS_IO_DEVICE_ERROR;
            }
        }
    }

    /* 4. Enable RT DescriptorFetch VC1 (0x01310002) and verify readback. */
    S->PioChanged = TRUE;
    S->PioFetchWritten = TRUE;
    T8152Wr32(fetchRt, 0u, T8152_DESC_RT_CFG_AFTER);
    if (T8152Rd32(fetchRt, 0u) != T8152_DESC_RT_CFG_AFTER) {
        NTASI_ISP_ERR("T8152 RT fetch VC1 readback mismatch");
        return STATUS_IO_DEVICE_ERROR;
    }

    /* 5. Re-verify preconditions, then write RT STT (0x01C00008) & BULK STT (0x01FA0002). */
    S->PioUsed = TRUE;
    S->PioStopOk = FALSE;
    S->PioReturnOk = FALSE;
    if (T8152Rd32(fetchRt, 0u) != T8152_DESC_RT_CFG_AFTER ||
        T8152Rd32(fetchBulk, 0u) != T8152_DESC_BULK_CFG_BEFORE ||
        T8152Rd32(fetchRt, 8u) != 0u ||
        T8152Rd32(fetchBulk, 8u) != 0u) {
        NTASI_ISP_ERR("T8152 fetch state changed before STT write");
        return STATUS_IO_DEVICE_ERROR;
    }

    static const ULONG sttVals[2] = { T8152_DESC_RT_STT_VAL, T8152_DESC_BULK_STT_VAL };
    PUCHAR sttRegs[2] = { fetchRt + 8u, fetchBulk + 8u };
    for (ULONG i = 0; i < 2u; ++i) {
        S->PioChanged = TRUE;
        S->PioSttWritten |= (UCHAR)(1u << i);
        T8152Wr32(sttRegs[i], 0u, sttVals[i]);
        if (T8152Rd32(sttRegs[i], 0u) != sttVals[i]) {
            NTASI_ISP_ERR("T8152 fetch STT[%lu] readback mismatch", i);
            return STATUS_IO_DEVICE_ERROR;
        }
    }

    T8152LogStr(S, "PIO4_OK\n");
    return STATUS_SUCCESS;
}

static NTSTATUS T8152PioStateRestore(_Inout_ APPLE_ISP_T8152_STATE *S)
{
    if (!S->PioChanged)
        return STATUS_SUCCESS;

    /* Must only restore after confirmed processor halt. */
    if (!S->Asc || T8152Rd32(S->Asc, T8152_ASC_CPU_CONTROL) != 0u)
        return STATUS_DEVICE_BUSY;

    PUCHAR banks[2] = { S->PioRt, S->PioBulk };
    PUCHAR fetchRt   = S->DescFetch + T8152_DESC_RT_OFF;
    PUCHAR fetchBulk = S->DescFetch + T8152_DESC_BULK_OFF;
    PUCHAR sttRegs[2] = { fetchRt + 8u, fetchBulk + 8u };

    for (ULONG i = 0; i < 2u; ++i) {
        if ((S->PioSttWritten & (1u << i)) == 0u)
            continue;
        T8152Wr32(sttRegs[i], 0u, S->PioSttSaved[i]);
        if (T8152Rd32(sttRegs[i], 0u) != S->PioSttSaved[i])
            return STATUS_IO_DEVICE_ERROR;
        S->PioSttWritten &= (UCHAR)~(1u << i);
    }

    if (S->PioFetchWritten) {
        ULONG want = (T8152Rd32(fetchRt, 0u) & ~(1u << 1)) | (S->PioFetchSaved & (1u << 1));
        T8152Wr32(fetchRt, 0u, want);
        if (T8152Rd32(fetchRt, 0u) != want)
            return STATUS_IO_DEVICE_ERROR;
        S->PioFetchWritten = FALSE;
    }

    for (ULONG b = 0; b < 2u; ++b) {
        for (ULONG i = 0; i < 8u; ++i) {
            if ((S->PioWritten[b] & (1u << i)) == 0u)
                continue;
            T8152Wr32(banks[b], g_T8152PioOffsets[i], S->PioSaved[b][i]);
            if (T8152Rd32(banks[b], g_T8152PioOffsets[i]) != S->PioSaved[b][i])
                return STATUS_IO_DEVICE_ERROR;
            S->PioWritten[b] &= (UCHAR)~(1u << i);
        }
    }

    S->PioChanged = FALSE;
    S->PioUsed = FALSE;
    T8152LogStr(S, "PIO4_RESTORED\n");
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Bring-Up Commands */

static NTSTATUS T8152StartAndIdentify(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    PUCHAR blk = Device->CommandBlock;
    size_t spc = (size_t)Device->Layout.cmd_space;
    NTSTATUS st;
    size_t len;

    /* 1. PRINT_ENABLE(1) */
    len = ntasi_isp_cmd_print_enable(blk, spc, 1u);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    /* 2. SET_DSID_CLR_MULTI_BC(count=1, range=0x2FC, base=0x220114000) */
    RtlZeroMemory(blk, 0x18u);
    T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(T8152_CMD_SET_DSID_MULTI_BC));
    blk[0x08u] = 1u;
    T8152Put32(blk + 0x0Cu, T8152_DSID_CLR_RANGE0);
    T8152Put64(blk + 0x10u, T8152_DSID_CLR_BASE0);
    st = AppleIspT8152CommandSend(Device, 0x18u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 3. PMP_CTRL_SET(clock=0x3028DC000, bw=0x302824000, base=0, bit=0, size=8) */
    len = ntasi_isp_cmd_pmp_ctrl_set(blk, spc,
                                     T8152_PMP_CLOCK_SCRATCH, 0ULL, 0u, 8u,
                                     T8152_PMP_BW_SCRATCH,    0ULL, 0u, 8u);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* Verify DAPF intact before START(0). */
    if (!T8152DapfCheck(s)) {
        NTASI_ISP_ERR("T8152 DAPF changed before START(0)");
        return STATUS_IO_DEVICE_ERROR;
    }

    /* 4. START(0) */
    len = ntasi_isp_cmd_start(blk, spc, 0u);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    s->StartAnswered = TRUE;
    AppleIspAdvancePhase(Device, NtasiIspPhaseCommandChannelLive);

    /* 5. Native Exclave RT/BULK PIODMA + DescriptorFetch + STT (piostate=4) */
    st = T8152PioStateConfigure(s);
    if (!NT_SUCCESS(st))
        return st;

    /* 6. CONFIG_GET */
    len = ntasi_isp_cmd_config_get(blk, spc);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    struct ntasi_isp_config_get_result cfg;
    if (ntasi_isp_cmd_config_get_decode(blk, spc, &cfg)) {
        Device->Telemetry.TimestampFrequency = cfg.timestamp_freq;
        if (cfg.num_channels == 0u) {
            NTASI_ISP_ERR("T8152 CONFIG_GET reported 0 channels");
            return STATUS_DEVICE_NOT_CONNECTED;
        }
    }

    /* 7. CH_INFO_GET(0) (H17 0x190-byte form; adopt meta_size=unk_68, capmeta_size=unk_78) */
    RtlZeroMemory(blk, T8152_CH_INFO_SIZE);
    T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_INFO_GET));
    T8152Put32(blk + 0x08u, 0u);
    st = AppleIspT8152CommandSend(Device, T8152_CH_INFO_SIZE, T8152_CH_INFO_SIZE);
    if (!NT_SUCCESS(st))
        return st;

    struct ntasi_isp_ch_info_result info;
    if (!ntasi_isp_cmd_ch_info_decode(blk, NTASI_ISP_CMD_SIZE_CH_INFO, &info))
        return STATUS_DEVICE_PROTOCOL_ERROR;

    ULONG metaSz    = T8152Get32(blk + 0x68u);
    ULONG capMetaSz = T8152Get32(blk + 0x78u);
    if (metaSz < T8152_META_MIN || metaSz > T8152_META_MAX)
        metaSz = T8152_META_DEFAULT;
    if (capMetaSz > T8152_CAPMETA_MAX)
        capMetaSz = 0u;

    s->MetaSize      = metaSz;
    s->MetaStride    = (ULONG)T8152AlignUp((ULONGLONG)metaSz, NTASI_ISP_DART_PAGE_SIZE);
    s->CapMetaSize   = capMetaSz;
    s->CapMetaStride = (capMetaSz > 0u)
                           ? (ULONG)T8152AlignUp((ULONGLONG)capMetaSz, NTASI_ISP_DART_PAGE_SIZE)
                           : 0u;

    Device->Telemetry.SensorVersion = info.version;
    Device->Telemetry.PresetCount   = info.num_presets;

    T8152LogStr(s, "SENSOR id=0x"); T8152LogHex(s, info.version);
    T8152LogStr(s, " pre=0x"); T8152LogHex(s, info.num_presets);
    T8152LogStr(s, " meta=0x"); T8152LogHex(s, s->MetaSize);
    T8152LogStr(s, " capm=0x"); T8152LogHex(s, s->CapMetaSize);
    T8152LogStr(s, "\n");

    if (info.version != NTASI_ISP_T8152_SENSOR_IMX958) {
        NTASI_ISP_ERR("T8152 unexpected sensor 0x%04x (expected IMX958 0x958)", info.version);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    /* 8. 3-fuse CH_LPDP_HS_RECEIVER_TUNING_SET(0, 3, fuses[0..2]) (0x1C bytes) */
    RtlZeroMemory(blk, 0x1Cu);
    T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_LPDP_HS_RECEIVER_TUNING_SET));
    T8152Put32(blk + 0x08u, 0u);
    T8152Put32(blk + 0x0Cu, 3u);
    T8152Put32(blk + 0x10u, s->Handoff.lpdprx_fuses[0]);
    T8152Put32(blk + 0x14u, s->Handoff.lpdprx_fuses[1]);
    T8152Put32(blk + 0x18u, s->Handoff.lpdprx_fuses[2]);
    st = AppleIspT8152CommandSend(Device, 0x1Cu, 0x1Cu);
    if (!NT_SUCCESS(st))
        return st;
    s->TuningAnswered = TRUE;

    AppleIspAdvancePhase(Device, NtasiIspPhaseSensorIdentified);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Top-Level Bring-Up */

NTSTATUS AppleIspT8152Bring(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    NTSTATUS st;

    if (s->Stuck) {
        st = STATUS_DEVICE_HARDWARE_ERROR;
        goto fail;
    }

    st = T8152LoadHandoffAndSnapshot(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    /* 1. Power on PSD 34 (required for DART + DAPF + ASC wrapper). */
    st = T8152Psd34Set(s, TRUE);
    if (!NT_SUCCESS(st))
        goto fail;

    /* 2. Init IOVA allocator over [HeapTopOff, 0x40000000) (offset from VmBase). */
    if (ntasi_isp_iova_init(&Device->Iova, s->HeapTopOff,
                            NTASI_ISP_T8152_SHARED_END) != NTASI_ISP_IOVA_OK) {
        st = STATUS_INVALID_PARAMETER;
        goto fail;
    }

    /* 3. Set up Gen3 DART (0x0DC3) + map firmware, heap tail, 9 DAPF windows. */
    st = T8152DartInitAndMap(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    /* 4. Allocate IPC (0x1C000) and Data (setfile) surfaces before RTKit boot. */
    st = T8152SurfaceCreate(Device, NTASI_ISP_FIRMWARE_IPC_SIZE, &Device->IpcSurface);
    if (!NT_SUCCESS(st))
        goto fail;
    st = T8152SurfaceCreate(Device, NTASI_ISP_T8152_DATA_SURF_SIZE, &Device->DataSurface);
    if (!NT_SUCCESS(st))
        goto fail;

    /* 5. Program DAPF 9 slices and verify readback BEFORE setting RUN bit. */
    st = T8152DapfProgram(s, FALSE);
    if (!NT_SUCCESS(st))
        goto fail;

    /* 6. Cold-boot precheck: NO reset, NO GPIO[6]=1; verify ASC+0x44==0 & vbar. */
    ULONG ctrl = T8152Rd32(s->Asc, T8152_ASC_CPU_CONTROL);
    ULONGLONG vbar = T8152Rd64(s->Vbar, 0u);
    if (ctrl != 0u) {
        NTASI_ISP_ERR("T8152 ASC CPU_CONTROL already non-zero (0x%08lx)", ctrl);
        st = STATUS_DEVICE_BUSY;
        goto fail;
    }
    if (vbar != (s->Handoff.text_iova | 1ULL)) {
        NTASI_ISP_ERR("T8152 iop-vbar=0x%I64x expected 0x%I64x",
                      vbar, s->Handoff.text_iova | 1ULL);
        st = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }

    /* On a resume restart (StartCount > 0), clear stale handshake words to 0 (never word 6=1). */
    if (s->StartCount > 0u) {
        for (ULONG i = 0; i < 8u; ++i)
            T8152Wr32(s->Hs, i * 4u, 0u);
        __dsb(_ARM64_BARRIER_SY);
    }

    s->SmIndex = NTASI_ISP_T8152_SM_INDEX0;
    s->SmTotal = 0ULL;
    s->StartAnswered = FALSE;
    s->TuningAnswered = FALSE;
    s->ChannelsReady = FALSE;
    s->CmdReady = FALSE;
    s->StartCount++;

    /* 7. Release ASC CPU (ASC+0x44 = 0x10). */
    s->RunBitSet = TRUE;
    T8152Wr32(s->Asc, T8152_ASC_CPU_CONTROL, T8152_ASC_CPU_RUN);
    __dsb(_ARM64_BARRIER_SY);
    AppleIspAdvancePhase(Device, NtasiIspPhaseCoprocReset);

    /* 8. RTKit v12 boot over post-office mailbox #14. */
    st = T8152RtkBoot(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    /* 9. Power on PSD 35..37, delay 50 ms, cycle 36/37/35 off->on, re-verify/re-program DAPF. */
    st = T8152PsdAuxSet(s, TRUE);
    if (!NT_SUCCESS(st))
        goto fail;
    AppleIspAdvancePhase(Device, NtasiIspPhasePowerDomainsUp);

    if (!T8152DapfCheck(s)) {
        st = T8152DapfProgram(s, TRUE);
        if (!NT_SUCCESS(st))
            goto fail;
    }

    AppleIspDelayMs(50u);

    st = T8152PsdAuxSet(s, FALSE);
    if (!NT_SUCCESS(st))
        goto fail;
    st = T8152PsdAuxSet(s, TRUE);
    if (!NT_SUCCESS(st))
        goto fail;

    if (!T8152DapfCheck(s)) {
        st = T8152DapfProgram(s, TRUE);
        if (!NT_SUCCESS(st))
            goto fail;
    }

    /* 10. Start RTKit application endpoints 0x20..0x26. */
    for (UCHAR ep = T8152_RTK_EP_APP_BASE;
         ep < T8152_RTK_EP_APP_BASE + NTASI_ISP_T8152_NUM_APP_EPS; ++ep) {
        if (!T8152RtkHasEp(s, ep)) {
            NTASI_ISP_ERR("T8152 RTKit missing app endpoint 0x%02x", ep);
            st = STATUS_DEVICE_PROTOCOL_ERROR;
            goto fail;
        }
        st = T8152RtkStartEp(s, ep);
        if (!NT_SUCCESS(st))
            goto fail;
    }

    /* 11. Handshake words & H16 bootargs + channel table + stage 3. */
    st = T8152Handshake(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    /* 12. CISP bring-up, piostate=4, CONFIG_GET, CH_INFO_GET, 3-fuse LPDP. */
    st = T8152StartAndIdentify(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    return STATUS_SUCCESS;

fail:
    AppleIspRecordFailure(Device, st);
    AppleIspT8152Teardown(Device);
    return st;
}

/* ----------------------------------------------------- Raw Setfile Loader */

static NTSTATUS T8152ReadRawSetfileFromDisk(_In_ PNTASI_ISP_DEVICE Device,
                                            _Out_ ULONG *OutSize)
{
    NTSTATUS lastStatus = STATUS_OBJECT_NAME_NOT_FOUND;

    *OutSize = 0u;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !Device->DataSurface.Virtual ||
        Device->DataSurface.Size < NTASI_ISP_SETFILE_MIN_SIZE)
        return STATUS_INVALID_DEVICE_STATE;

    for (ULONG i = 0u; i < RTL_NUMBER_OF(g_T8152Imx958SetfilePaths); ++i) {
        UNICODE_STRING path;
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        FILE_STANDARD_INFORMATION fsi;
        HANDLE hFile = NULL;
        NTSTATUS st;

        RtlInitUnicodeString(&path, g_T8152Imx958SetfilePaths[i]);
        InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

        st = ZwCreateFile(&hFile,
                          GENERIC_READ | SYNCHRONIZE,
                          &oa,
                          &iosb,
                          NULL,
                          FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ,
                          FILE_OPEN,
                          FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
                          NULL,
                          0u);
        if (!NT_SUCCESS(st)) {
            lastStatus = st;
            continue;
        }

        RtlZeroMemory(&fsi, sizeof(fsi));
        st = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
        if (!NT_SUCCESS(st)) {
            ZwClose(hFile);
            lastStatus = st;
            continue;
        }

        if (fsi.EndOfFile.QuadPart < (LONGLONG)NTASI_ISP_SETFILE_MIN_SIZE ||
            (ULONGLONG)fsi.EndOfFile.QuadPart > Device->DataSurface.Size) {
            ZwClose(hFile);
            lastStatus = STATUS_INVALID_BUFFER_SIZE;
            continue;
        }

        ULONG fileBytes = (ULONG)fsi.EndOfFile.QuadPart;
        RtlZeroMemory(Device->DataSurface.Virtual, (SIZE_T)Device->DataSurface.Size);
        st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb,
                        Device->DataSurface.Virtual, fileBytes, NULL, NULL);
        ZwClose(hFile);
        if (!NT_SUCCESS(st) || iosb.Information != fileBytes) {
            lastStatus = NT_SUCCESS(st) ? STATUS_END_OF_FILE : st;
            continue;
        }

        if (!ntasi_isp_setfile_is_imx958((const uint8_t *)Device->DataSurface.Virtual, fileBytes)) {
            NTASI_ISP_ERR("T8152 setfile candidate %lu rejected (bad IMX958 magic)", i);
            lastStatus = STATUS_INVALID_IMAGE_FORMAT;
            continue;
        }

        /* Linux isp-cam.c applies isp_setfile_fixup_h17() whenever gen == ISP_GEN_T6040
         * (which includes T8152 / apple_isp_hw_t8152) to zero LSC strides before 0x0111! */
        (VOID)ntasi_isp_setfile_fixup_h17((uint8_t *)Device->DataSurface.Virtual, fileBytes);
        *OutSize = fileBytes;
        return STATUS_SUCCESS;
    }

    return lastStatus;
}

/* ----------------------------------------------------- Capture Configuration */

NTSTATUS AppleIspT8152ConfigureCapture(_Inout_ PNTASI_ISP_DEVICE Device,
                                       _In_ ULONG ModeIndex)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    const struct ntasi_isp_mode *mode = &ntasi_isp_j414s_modes[ModeIndex];
    struct ntasi_isp_frame_geometry geo;
    PUCHAR blk = Device->CommandBlock;
    size_t spc = (size_t)Device->Layout.cmd_space;
    NTSTATUS st;
    size_t len;

    if (!ntasi_isp_mode_geometry(ModeIndex, &geo))
        return STATUS_INVALID_PARAMETER;
    if (!s->CmdReady || s->Crashed || s->Stuck)
        return STATUS_DEVICE_NOT_READY;

    /* Config 7 (3040x2880) crops matching aspect ratio */
    ULONG cropX, cropY, cropW, cropH;
    if ((ULONGLONG)mode->output_width * 9ULL == (ULONGLONG)mode->output_height * 16ULL) {
        /* 16:9 (1280x720, 1920x1080) */
        cropX = 0u;  cropY = 584u; cropW = 3040u; cropH = 1710u;
    } else {
        /* 4:3 (1920x1440, 1280x960, 640x480) */
        cropX = 80u; cropY = 360u; cropW = 2880u; cropH = 2160u;
    }

    /* 1. FLICKER_SENSOR_SET(0) */
    len = ntasi_isp_cmd_flicker_sensor_set(blk, spc, 0u);
    (VOID)AppleIspT8152CommandSend(Device, (ULONG)len, (ULONG)len);

    /* 2. Load raw IMX958 setfile from disk (WITHOUT H17 fixup on T8152!). */
    if (Device->Telemetry.SensorVersion == NTASI_ISP_T8152_SENSOR_IMX958 &&
        Device->DataSurface.Virtual &&
        Device->DataSurface.Size >= NTASI_ISP_SETFILE_MIN_SIZE) {
        ULONG setfileSize = 0u;
        st = T8152ReadRawSetfileFromDisk(Device, &setfileSize);
        if (NT_SUCCESS(st) && setfileSize >= NTASI_ISP_SETFILE_MIN_SIZE) {
            __dsb(_ARM64_BARRIER_SY);
            RtlZeroMemory(blk, 0x18u);
            T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_SET_FILE_LOAD));
            T8152Put32(blk + 0x08u, 0u);
            T8152Put64(blk + 0x0Cu, Device->DataSurface.Iova);
            T8152Put32(blk + 0x14u, setfileSize);
            st = AppleIspT8152CommandSend(Device, 0x18u, 0x18u);
            if (NT_SUCCESS(st))
                Device->Telemetry.CalibrationLoaded = 1u;
            else
                NTASI_ISP_ERR("T8152 setfile load failed 0x%08lx (continuing)", st);
        } else {
            NTASI_ISP_INFO("T8152 optional setfile not loaded (0x%08lx); continuing uncalibrated", st);
        }
    }

    /* 3. SKIP legacy count-1 LPDP tuning when 3-fuse calibration was already accepted! */
    if (!s->TuningAnswered) {
        len = ntasi_isp_cmd_ch_lpdp_hs_receiver_tuning_set(blk, spc, 0u, 1u, 15u);
        st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* 4. Power-line flicker frequency (60 Hz in 16.16 fixed point) */
    RtlZeroMemory(blk, 0x10u);
    T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(T8152_CMD_AE_FLICKER_FREQ));
    T8152Put32(blk + 0x08u, 0u);
    T8152Put32(blk + 0x0Cu, 60u << 16);
    st = AppleIspT8152CommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 5. SBS_ENABLE(1) */
    len = ntasi_isp_cmd_ch_sbs_enable(blk, spc, 0u, 1u);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 6. CAMERA_CONFIG_SELECT(7) (IMX958 3040x2880) */
    RtlZeroMemory(blk, 0x10u);
    T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_CAMERA_CONFIG_SELECT));
    T8152Put32(blk + 0x08u, 0u);
    T8152Put32(blk + 0x0Cu, NTASI_ISP_T8152_CONFIG_INDEX);
    st = AppleIspT8152CommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;
    AppleIspAdvancePhase(Device, NtasiIspPhaseConfigSelected);

    /* 7. Buffer recycle mode + start */
    len = ntasi_isp_cmd_ch_buffer_recycle_mode_set(blk, spc, 0u,
                                                   NTASI_ISP_BUFFER_RECYCLE_MODE_EMPTY_ONLY);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_buffer_recycle_start(blk, spc, 0u);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 8. CH_CROP_SCL1_SET (x, y, width, height) */
    len = ntasi_isp_cmd_ch_crop_set(blk, spc, true, 0u, cropX, cropY, cropW, cropH);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 9. CH_OUTPUT_CONFIG_SCL1_SET (NV12 2-plane Rec709) */
    uint32_t strides[3] = { geo.stride[0], geo.stride[1], 0u };
    len = ntasi_isp_cmd_ch_output_config_set(blk, spc, true, 0u,
                                             mode->output_width, mode->output_height,
                                             strides,
                                             NTASI_ISP_COLORSPACE_REC709,
                                             NTASI_ISP_OUTPUT_FORMAT_YUV_2PLANE);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 10. Frame rates + buffer pools + LOCAL_RAW_BUFFER_ENABLE */
    len = ntasi_isp_cmd_ch_ae_frame_rate_max_set(blk, spc, 0u, NTASI_ISP_FRAME_RATE_DEN_MAX);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_frame_rate_min_set(blk, spc, 0u, NTASI_ISP_FRAME_RATE_DEN_MIN);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* Pool 0: META (16 x s->MetaSize, INOUT 0x9C) */
    len = ntasi_isp_cmd_ch_buffer_pool_config_set(blk, spc, 0u, T8152_POOL_META,
                                                  (USHORT)NTASI_ISP_META_BUFFERS,
                                                  s->MetaSize);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    /* Pool 1: META_CAPTURE (if reported by CH_INFO_GET) */
    if (s->CapMetaSize > 0u) {
        len = ntasi_isp_cmd_ch_buffer_pool_config_set(blk, spc, 0u, T8152_POOL_META_CAPTURE,
                                                      (USHORT)NTASI_ISP_META_BUFFERS,
                                                      s->CapMetaSize);
        st = AppleIspT8152CommandSend(Device, (ULONG)len, (ULONG)len);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Pool 2: RENDERED_SCL1 (H17 2-plane geometry form, 0x9C INOUT) */
    RtlZeroMemory(blk, 0x9Cu);
    T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_BUFFER_POOL_CONFIG_SET));
    T8152Put32(blk + 0x08u, 0u);
    T8152Put16(blk + 0x0Cu, T8152_POOL_RENDERED_SCL1);
    T8152Put16(blk + 0x0Eu, (USHORT)NTASI_ISP_FRAME_BUFFERS);
    T8152Put32(blk + 0x10u, geo.plane_size[0]);
    T8152Put32(blk + 0x14u, geo.stride[0]);
    T8152Put32(blk + 0x30u, geo.plane_size[1]);
    T8152Put32(blk + 0x34u, geo.stride[1]);
    T8152Put32(blk + 0x94u, 2u); /* data_blocks = 2 */
    T8152Put32(blk + 0x98u, 0u); /* compress = 0 */
    st = AppleIspT8152CommandSend(Device, 0x9Cu, 0x9Cu);
    if (!NT_SUCCESS(st))
        return st;

    /* LOCAL_RAW_BUFFER_ENABLE(1) */
    RtlZeroMemory(blk, 0x10u);
    T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(T8152_CMD_LOCAL_RAW_ENABLE));
    T8152Put32(blk + 0x08u, 0u);
    T8152Put16(blk + 0x0Cu, 1u);
    st = AppleIspT8152CommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 11. PREVIEW_STREAM_SET(1), CNR, MBNR, AE, SIF */
    len = ntasi_isp_cmd_ch_preview_stream_set(blk, spc, 0u, 1u);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_cnr_start(blk, spc, 0u);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_mbnr_enable(blk, spc, 0u, 0u, NTASI_ISP_MBNR_MODE_ENABLE, 1u);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_ae_metering_mode_set(blk, spc, 0u, NTASI_ISP_AE_METERING_MODE);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_stability_set(blk, spc, 0u, NTASI_ISP_AE_STABILITY);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_stability_to_stable_set(blk, spc, 0u,
                                                      NTASI_ISP_AE_STABILITY_TO_STABLE);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_sif_pixel_format_set(blk, spc, 0u);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 12. H17 Band0 TNR (IMX958) */
    RtlZeroMemory(blk, 0x18u);
    T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_APPLE_CH_TEMPORAL_FILTER_START));
    T8152Put32(blk + 0x08u, 0u);
    T8152Put32(blk + 0x0Cu, 1u);
    st = AppleIspT8152CommandSend(Device, 0x18u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x10u);
    T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(T8152_CMD_TNR_HIGH_STRENGTH));
    T8152Put32(blk + 0x08u, 0u);
    T8152Put32(blk + 0x0Cu, 0u);
    st = AppleIspT8152CommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x10u);
    T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(T8152_CMD_TNR_BAND0_MOD));
    T8152Put32(blk + 0x08u, 0u);
    T8152Put32(blk + 0x0Cu, 0u);
    st = AppleIspT8152CommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x14u);
    T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(T8152_CMD_TNR_BAND0_THRESH));
    T8152Put32(blk + 0x08u, 0u);
    T8152Put32(blk + 0x0Cu, 120u << 8);
    T8152Put32(blk + 0x10u, 100u << 8);
    st = AppleIspT8152CommandSend(Device, 0x14u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_motion_history_start(blk, spc, 0u);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_temporal_filter_enable(blk, spc, 0u);
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    /* 13. MASTER_SLAVE_SYNC_MODE_SET(0) */
    RtlZeroMemory(blk, 0x10u);
    T8152Put64(blk + 0x00u, ntasi_isp_cisp_opcode(T8152_CMD_MASTER_SLAVE_SYNC));
    T8152Put32(blk + 0x08u, 0u);
    T8152Put32(blk + 0x0Cu, 0u);
    st = AppleIspT8152CommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    Device->ActiveModeIndex = ModeIndex;
    AppleIspAdvancePhase(Device, NtasiIspPhaseCaptureConfigured);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Stream Pools & Submit */

NTSTATUS AppleIspT8152StreamAllocate(_Inout_ PNTASI_ISP_DEVICE Device,
                                     _In_ const struct ntasi_isp_frame_geometry *Geometry)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    NTSTATUS st;

    if (Device->SurfacesAllocated)
        return STATUS_INVALID_DEVICE_STATE;
    if (s->MetaStride == 0u)
        return STATUS_DEVICE_NOT_READY;

    Device->Geometry = *Geometry;

    /* Allocate META pool (16 x MetaStride) with exact-range TLBI. */
    st = T8152SurfaceCreate(Device,
                            (ULONGLONG)NTASI_ISP_META_BUFFERS * (ULONGLONG)s->MetaStride,
                            &Device->MetaSurface);
    if (!NT_SUCCESS(st))
        goto fail;

    for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i) {
        Device->MetaSlot[i].iova = Device->MetaSurface.Iova +
                                   (ULONGLONG)i * (ULONGLONG)s->MetaStride;
        Device->MetaSlot[i].submitted = false;
        Device->MetaSlot[i].held = false;
    }

    /* Allocate CAPMETA pool (8 x CapMetaStride) if reported by CH_INFO_GET. */
    RtlZeroMemory(Device->CapMetaSlot, sizeof(Device->CapMetaSlot));
    if (s->CapMetaSize > 0u && s->CapMetaStride > 0u) {
        st = T8152SurfaceCreate(Device,
                                (ULONGLONG)NTASI_ISP_T8152_CAPMETA_BUFFERS *
                                    (ULONGLONG)s->CapMetaStride,
                                &Device->CapMetaSurface);
        if (!NT_SUCCESS(st))
            goto fail;

        for (ULONG i = 0; i < NTASI_ISP_T8152_CAPMETA_BUFFERS; ++i) {
            Device->CapMetaSlot[i].iova = Device->CapMetaSurface.Iova +
                                          (ULONGLONG)i * (ULONGLONG)s->CapMetaStride;
            Device->CapMetaSlot[i].submitted = false;
            Device->CapMetaSlot[i].held = false;
        }
    }

    /* Allocate 4 NV12 render frame buffers with exact-range TLBI. */
    for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i) {
        st = T8152SurfaceCreate(Device, Geometry->total_size, &Device->Frame[i]);
        if (!NT_SUCCESS(st))
            goto fail;
        Device->FrameSlot[i].iova = Device->Frame[i].Iova;
        Device->FrameSlot[i].submitted = false;
        Device->FrameSlot[i].held = false;
    }

    Device->ReadyHead = 0;
    Device->ReadyCount = 0;
    Device->SurfacesAllocated = TRUE;
    return STATUS_SUCCESS;

fail:
    AppleIspT8152StreamRelease(Device);
    return st;
}

VOID AppleIspT8152StreamRelease(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    KIRQL irql;

    if (s->Stuck)
        return;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    KeAcquireSpinLock(&Device->StateLock, &irql);
    RtlZeroMemory(Device->MetaSlot, sizeof(Device->MetaSlot));
    RtlZeroMemory(Device->CapMetaSlot, sizeof(Device->CapMetaSlot));
    RtlZeroMemory(Device->FrameSlot, sizeof(Device->FrameSlot));
    Device->ReadyHead = 0;
    Device->ReadyCount = 0;
    Device->SurfacesAllocated = FALSE;
    Device->CapturePin = NULL;
    KeReleaseSpinLock(&Device->StateLock, irql);

    for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i)
        T8152SurfaceDestroy(Device, &Device->Frame[i]);
    T8152SurfaceDestroy(Device, &Device->CapMetaSurface);
    T8152SurfaceDestroy(Device, &Device->MetaSurface);
    RtlZeroMemory(&Device->Geometry, sizeof(Device->Geometry));

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
}

NTSTATUS AppleIspT8152StreamSubmit(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _In_ BOOLEAN PreStart)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    const APPLE_ISP_T8152_CHAN *bh = &s->Chan[NTASI_ISP_CHAN_BUF_H2T];

    if (!Device->SurfacesAllocated)
        return STATUS_INVALID_DEVICE_STATE;
    if (!s->CmdReady || !bh->Valid || bh->Ep == 0u || !Device->CommandBlock)
        return STATUS_DEVICE_NOT_READY;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    struct ntasi_isp_stream_slot meta[NTASI_ISP_META_BUFFERS];
    struct ntasi_isp_stream_slot capmeta[NTASI_ISP_T8152_CAPMETA_BUFFERS];
    struct ntasi_isp_stream_slot frames[NTASI_ISP_FRAME_BUFFERS];
    KIRQL irql;

    KeAcquireSpinLock(&Device->StateLock, &irql);
    RtlCopyMemory(meta, Device->MetaSlot, sizeof(meta));
    RtlCopyMemory(capmeta, Device->CapMetaSlot, sizeof(capmeta));
    RtlCopyMemory(frames, Device->FrameSlot, sizeof(frames));
    KeReleaseSpinLock(&Device->StateLock, irql);

    PUCHAR raw = Device->CommandBlock;
    size_t rawLen = (size_t)Device->Layout.cmd_space;
    ULONG maxEntries = NTASI_ISP_META_BUFFERS + NTASI_ISP_T8152_CAPMETA_BUFFERS +
                       NTASI_ISP_FRAME_BUFFERS;
    size_t areaClear = NTASI_ISP_BUFLIST_HEADER_SIZE +
                       (size_t)maxEntries * NTASI_ISP_BUFLIST_ENTRY_SIZE;
    if (areaClear > rawLen)
        areaClear = rawLen;
    RtlZeroMemory(raw, areaClear);

    ULONG metaIdx[NTASI_ISP_META_BUFFERS];
    ULONG capIdx[NTASI_ISP_T8152_CAPMETA_BUFFERS];
    ULONG frameIdx[NTASI_ISP_FRAME_BUFFERS];
    ULONG nMeta = 0u, nCap = 0u, nFrame = 0u, written = 0u;

    for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i) {
        if (meta[i].submitted || meta[i].iova == 0ULL)
            continue;
        struct ntasi_isp_buflist_entry e;
        RtlZeroMemory(&e, sizeof(e));
        e.iova[0] = meta[i].iova;
        e.flags[0] = NTASI_ISP_BUFLIST_PLANE_FLAG;
        e.num_planes = 1u;
        e.pool_type = T8152_POOL_META;
        ntasi_isp_buflist_write_entry(raw, rawLen, written++, &e);
        metaIdx[nMeta++] = i;
    }

    if (!PreStart) {
        for (ULONG i = 0; i < NTASI_ISP_T8152_CAPMETA_BUFFERS; ++i) {
            if (capmeta[i].submitted || capmeta[i].iova == 0ULL)
                continue;
            struct ntasi_isp_buflist_entry e;
            RtlZeroMemory(&e, sizeof(e));
            e.iova[0] = capmeta[i].iova;
            e.flags[0] = NTASI_ISP_BUFLIST_PLANE_FLAG;
            e.num_planes = 1u;
            e.pool_type = T8152_BUFLIST_POOL_CAPMETA;
            ntasi_isp_buflist_write_entry(raw, rawLen, written++, &e);
            capIdx[nCap++] = i;
        }

        for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i) {
            if (frames[i].submitted || frames[i].held || frames[i].iova == 0ULL)
                continue;
            struct ntasi_isp_buflist_entry e;
            RtlZeroMemory(&e, sizeof(e));
            for (ULONG p = 0; p < Device->Geometry.plane_count; ++p) {
                e.iova[p] = frames[i].iova + Device->Geometry.plane_offset[p];
                e.flags[p] = NTASI_ISP_BUFLIST_PLANE_FLAG;
            }
            e.num_planes = Device->Geometry.plane_count;
            e.pool_type = T8152_POOL_RENDERED_SCL1;
            ntasi_isp_buflist_write_entry(raw, rawLen, written++, &e);
            frameIdx[nFrame++] = i;
        }
    }

    NTSTATUS status = STATUS_SUCCESS;
    if (written == 0u)
        goto done;

    ntasi_isp_buflist_write_header(raw, rawLen, written);
    ULONGLONG reqLen = ntasi_isp_buflist_request_length(written);
    ULONG entryOff = (ULONG)T8152AlignUp(reqLen, 0x40ULL);
    if ((ULONGLONG)entryOff + T8152_ENTRY_SIZE > Device->Layout.cmd_space) {
        status = STATUS_BUFFER_TOO_SMALL;
        goto done;
    }

    /* Commit before send (firmware can return on BUF_T2H before echoing BUF_H2T). */
    KeAcquireSpinLock(&Device->StateLock, &irql);
    for (ULONG i = 0; i < nMeta; ++i)  Device->MetaSlot[metaIdx[i]].submitted = true;
    for (ULONG i = 0; i < nCap; ++i)   Device->CapMetaSlot[capIdx[i]].submitted = true;
    for (ULONG i = 0; i < nFrame; ++i) Device->FrameSlot[frameIdx[i]].submitted = true;
    KeReleaseSpinLock(&Device->StateLock, irql);

    PUCHAR entryVirt = raw + entryOff;
    ULONGLONG entryIova = Device->CommandIova + (ULONGLONG)entryOff;

    /* 0x28-byte BUF_H2T entry behind batch: {0, cmd_iova, reqLen, 0x30000000} */
    T8152Put64(entryVirt + 0u,  0ULL);
    T8152Put64(entryVirt + 16u, reqLen);
    T8152Put64(entryVirt + 24u, NTASI_ISP_BUFEXC_FLAG_COMMAND);
    T8152Put64(entryVirt + 8u,  Device->CommandIova);
    __dsb(_ARM64_BARRIER_SY);

    s->TxEp = bh->Ep;
    s->TxAddr = entryIova;
    s->TxPending = TRUE;
    s->TxDone = FALSE;

    status = T8152MboxSend(s, bh->Ep, entryIova);
    if (!NT_SUCCESS(status)) {
        s->TxPending = FALSE;
        Device->Telemetry.SubmitFailures++;
        goto done;
    }

    status = STATUS_IO_TIMEOUT;
    ULONGLONG deadline = KeQueryInterruptTime() + (ULONGLONG)NTASI_ISP_BUFFER_TIMEOUT_MS * 10000ULL;
    ULONG spins = 0u;
    for (;;) {
        T8152DrainMailboxLocked(Device);
        if (s->TxDone) {
            status = STATUS_SUCCESS;
            break;
        }
        if (s->Crashed) {
            status = STATUS_DEVICE_HARDWARE_ERROR;
            break;
        }
        if (!PreStart)
            AppleIspT8152WdtKick(Device);
        if (KeQueryInterruptTime() >= deadline)
            break;
        if (spins < 10u) {
            KeStallExecutionProcessor(200u);
            spins++;
        } else {
            AppleIspDelayMs(1);
        }
    }

    s->TxPending = FALSE;
    if (NT_SUCCESS(status)) {
        Device->Telemetry.BuffersSubmitted += written;
    } else {
        Device->Telemetry.SubmitFailures++;
        T8152DartCaptureErrors(s);
    }

done:
    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    return status;
}

/* ----------------------------------------------------- Stream Start & Halt */

NTSTATUS AppleIspT8152StreamStart(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    PUCHAR blk = Device->CommandBlock;
    size_t len;
    NTSTATUS st;

    if (!s->CmdReady || s->Crashed || s->Stuck || !blk)
        return STATUS_DEVICE_NOT_READY;

    len = ntasi_isp_cmd_ch_start(blk, (size_t)Device->Layout.cmd_space, 0u);
    if (len == 0u)
        return STATUS_INVALID_PARAMETER;

    /* 1. Assert secure CIL privacy LED (0x474203) BEFORE first WDT kick & CH_START! */
    st = T8152CilAssert(s);
    if (!NT_SUCCESS(st))
        return st;

    /* 2. Kick WDT and arm 4 ms PollDpc before CH_START. */
    AppleIspT8152WdtKick(Device);
    AppleIspPollStart(Device);

    /* 3. Send CH_START(0). */
    s->CilStartAttempted = TRUE;
    s->PioUsed = TRUE;
    s->PioStopOk = FALSE;
    s->PioReturnOk = FALSE;
    st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st)) {
        AppleIspPollStop(Device);
        T8152CilDeassert(s, FALSE);
        return st;
    }

    /* 4. Kick WDT immediately and submit CapMeta + Frame buffers. */
    AppleIspT8152WdtKick(Device);
    st = AppleIspT8152StreamSubmit(Device, FALSE);
    if (!NT_SUCCESS(st)) {
        /* Stop channel cleanly so CIL/PIO state stays consistent. */
        size_t stopLen = ntasi_isp_cmd_ch_stop(blk, (size_t)Device->Layout.cmd_space, 0u);
        if (stopLen && NT_SUCCESS(AppleIspT8152CommandSend(Device, (ULONG)stopLen, 0u))) {
            s->CilStopAnswered = TRUE;
            s->PioStopOk = TRUE;
        }
        size_t retLen = ntasi_isp_cmd_ch_buffer_return(blk, (size_t)Device->Layout.cmd_space, 0u);
        if (retLen && NT_SUCCESS(AppleIspT8152CommandSend(Device, (ULONG)retLen, 0u))) {
            s->CilReturnAnswered = TRUE;
            s->PioReturnOk = TRUE;
        }
        AppleIspPollStop(Device);
        T8152CilDeassert(s, FALSE);
        return st;
    }

    return STATUS_SUCCESS;
}

VOID AppleIspT8152StreamHalt(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;
    BOOLEAN wasStreaming;
    ULONG submitted = 0u;
    KIRQL irql;

    AppleIspPollStop(Device);

    wasStreaming = Device->Streaming;
    Device->Streaming = FALSE;
    InterlockedExchange(&Device->ResubmitPending, 0);

    KeAcquireSpinLock(&Device->StateLock, &irql);
    for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i)
        submitted += Device->FrameSlot[i].submitted ? 1u : 0u;
    for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i)
        submitted += Device->MetaSlot[i].submitted ? 1u : 0u;
    for (ULONG i = 0; i < NTASI_ISP_T8152_CAPMETA_BUFFERS; ++i)
        submitted += Device->CapMetaSlot[i].submitted ? 1u : 0u;
    KeReleaseSpinLock(&Device->StateLock, irql);

    if (wasStreaming || submitted > 0u) {
        PUCHAR blk = Device->CommandBlock;
        size_t spc = (size_t)Device->Layout.cmd_space;
        if (blk && s->CmdReady && !s->Crashed) {
            size_t len;
            if (wasStreaming) {
                len = ntasi_isp_cmd_ch_stop(blk, spc, 0u);
                if (len && NT_SUCCESS(AppleIspT8152CommandSend(Device, (ULONG)len, 0u))) {
                    s->CilStopAnswered = TRUE;
                    s->PioStopOk = TRUE;
                }
            }

            len = ntasi_isp_cmd_ch_buffer_return(blk, spc, 0u);
            if (len && NT_SUCCESS(AppleIspT8152CommandSend(Device, (ULONG)len, 0u))) {
                s->CilReturnAnswered = TRUE;
                s->PioReturnOk = TRUE;
            }

            for (ULONG w = 0; w < NTASI_ISP_STREAM_DRAIN_MS; ++w) {
                ULONG out = 0u;
                AppleIspT8152ServiceChannels(Device);
                KeAcquireSpinLock(&Device->StateLock, &irql);
                for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i)
                    out += Device->FrameSlot[i].submitted ? 1u : 0u;
                for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i)
                    out += Device->MetaSlot[i].submitted ? 1u : 0u;
                for (ULONG i = 0; i < NTASI_ISP_T8152_CAPMETA_BUFFERS; ++i)
                    out += Device->CapMetaSlot[i].submitted ? 1u : 0u;
                KeReleaseSpinLock(&Device->StateLock, irql);
                if (out == 0u)
                    break;
                AppleIspDelayMs(1);
            }
        }
    }

    /* Deassert CIL (0x474202) after confirmed CH_STOP + CH_BUFFER_RETURN. */
    T8152CilDeassert(s, FALSE);
}

/* ----------------------------------------------------- Safe Teardown */

VOID AppleIspT8152Teardown(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_T8152_STATE *s = &Device->T8152;

    AppleIspT8152StreamHalt(Device);
    if (s->Stuck)
        return;

    /*
     * If PIODMA allocated STT without a capture having run CH_STOP +
     * CH_BUFFER_RETURN yet, send them now while the command path is live
     * before powering down the ISP.
     */
    if (s->PioChanged && s->PioUsed && !(s->PioStopOk && s->PioReturnOk) &&
        s->CmdReady && !s->Crashed && Device->CommandBlock) {
        size_t len = ntasi_isp_cmd_ch_stop(Device->CommandBlock,
                                           (size_t)Device->Layout.cmd_space, 0u);
        if (len && NT_SUCCESS(AppleIspT8152CommandSend(Device, (ULONG)len, 0u)))
            s->PioStopOk = TRUE;
        len = ntasi_isp_cmd_ch_buffer_return(Device->CommandBlock,
                                             (size_t)Device->Layout.cmd_space, 0u);
        if (len && NT_SUCCESS(AppleIspT8152CommandSend(Device, (ULONG)len, 0u)))
            s->PioReturnOk = TRUE;
    }

    /* 1. SUSPEND + 300 ms settle (secure coprocessor stop). */
    if (s->StartAnswered && s->CmdReady && !s->Crashed && Device->CommandBlock) {
        s->StartAnswered = FALSE;
        size_t len = ntasi_isp_cmd_suspend(Device->CommandBlock,
                                           (size_t)Device->Layout.cmd_space);
        if (len) {
            NTSTATUS st = AppleIspT8152CommandSend(Device, (ULONG)len, 0u);
            if (NT_SUCCESS(st)) {
                T8152LogStr(s, "SUSPEND_OK\n");
                AppleIspDelayMs(300u);
            } else {
                NTASI_ISP_ERR("T8152 SUSPEND failed 0x%08lx; continuing stop", st);
            }
        }
    }

    s->CmdReady = FALSE;
    s->ChannelsReady = FALSE;

    /* 2. ASC QUIESCE (BIT 25) -> RTKit poweroff -> ASC CPU_CONTROL = 0 & verify! */
    if (s->RunBitSet && s->Asc) {
        T8152Wr32(s->Asc, T8152_ASC_QUIESCE, T8152_ASC_QUIESCED);
        (VOID)T8152Rd32(s->Asc, T8152_ASC_QUIESCE);

        T8152RtkPowerOff(Device);

        T8152Wr32(s->Asc, T8152_ASC_CPU_CONTROL, 0u);
        __dsb(_ARM64_BARRIER_SY);
        ULONG after = T8152Rd32(s->Asc, T8152_ASC_CPU_CONTROL);
        s->RunBitSet = FALSE;
        s->RtkBooted = FALSE;

        if (after != 0u) {
            NTASI_ISP_ERR("T8152 processor did NOT stop (ASC+0x44=0x%08lx); pinning resources until reboot",
                          after);
            s->Stuck = TRUE;
            return;
        }
    }

    /* 3. Confirmed halt: CIL terminal off (0x474002). */
    T8152CilDeassert(s, TRUE);

    /* 4. Restore PIODMA / DescriptorFetch / STT. */
    if (!NT_SUCCESS(T8152PioStateRestore(s))) {
        NTASI_ISP_ERR("T8152 piostate restore failed; pinning resources until reboot");
        s->Stuck = TRUE;
        return;
    }

    /* 5. Power off PSD 36, 37, 35. */
    (VOID)T8152PsdAuxSet(s, FALSE);

    /* 6. Release all DMA surfaces while PSD 34 & DART are still active. */
    AppleIspT8152StreamRelease(Device);

    for (ULONG i = 0; i < Device->SharedSurfaceCount; ++i) {
        T8152SurfaceDestroy(Device, &Device->SharedSurface[i]);
        T8152FreeChunkList(&s->SharedChunks[i]);
        s->SharedFreed[i] = FALSE;
    }
    Device->SharedSurfaceCount = 0u;
    s->SmTotal = 0ULL;
    s->LogVirt = NULL; s->LogIova = 0ULL; s->LogSize = 0ULL;
    s->BtVirt  = NULL; s->BtIova  = 0ULL; s->BtSize  = 0ULL;

    T8152SurfaceDestroy(Device, &Device->ExtraSurface);
    T8152FreeChunkList(&s->ExtraChunks);
    T8152AuxSurfaceDestroy(Device, &s->LogbufSurface);
    T8152AuxSurfaceDestroy(Device, &s->SyslogSurface);
    T8152SurfaceDestroy(Device, &Device->DataSurface);
    T8152SurfaceDestroy(Device, &Device->IpcSurface);
    Device->CommandBlock = NULL;
    Device->CommandIova = 0ULL;

    /* 7. Restore pristine __DATA & clear MainTail. */
    T8152RestoreDataSegment(s);

    /* 8. Disable DAPF slices. */
    T8152DapfDisable(s);

    /* 9. Unmap DART & disable owned streams (0x0DC3). */
    T8152DartDeactivateAndFree(s);

    /* 10. Power off PSD 34. */
    (VOID)T8152Psd34Set(s, FALSE);
}
